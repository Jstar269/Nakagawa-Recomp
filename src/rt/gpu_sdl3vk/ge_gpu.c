// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors
// Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
// Modified by Nakagawa Recomp contributors, 2026-08-11.
// See NOTICE.md for upstream lineage and modification provenance.
//
/*
 * AI disclosure: original Vulkan backend (NOT a port of PPSSPP's GPU), written with
 * substantial assistance from an LLM (Anthropic Claude). It reproduces PSP/GE pixel rules
 * derived from PPSSPP's software renderer (via ge.c), so it is GPLv2+. See NOTICE.md.
 *
 * Architecture: ge.c keeps doing vertex decode + T&L + clipping + primitive acceptance
 * (the parts validated against PPSSPP), then hands SCREEN-SPACE primitives to this
 * backend through the GeGpuHooks seam. Primitives render on the GPU, except the states it
 * cannot draw exactly (gpu_state_unsupported_reason, lines and points textured
 * with mip levels, lines textured from the framebuffer they draw): those go to
 * ge.c's software rasterizer, counted by reason (GEGPU_FALLBACK_*); blend modes fixed function
 * cannot express run in the fragment shader (see build_state). GE framebuffers are PERSISTENT GPU
 * images (color RGBA8 + shared D16 depth keyed by zbp): no guest-VRAM upload/readback per flush. Guest VRAM is read only
 * when a target is first created (or invalidated by a CPU write: movie decode, DMA),
 * and written only on the rare paths that genuinely consume it (CLUT load from VRAM,
 * target eviction). Presentation blits the GPU image directly to the swapchain.
 *
 * Batches accumulate across GE lists and are submitted only when something consumes the
 * target: a retarget, a present, self-sampling (render-to-texture feedback), buffer
 * exhaustion. A submit is GPU-only (record + submit + fence); there is no pixel
 * conversion on the CPU in the steady state.
 *
 * Faithfulness notes (vs ge.c, the reference):
 *  - Coverage: x/y pre-snapped to the PSP 28.4 grid; Vulkan rasterizes at pixel centers
 *    with a top-left fill rule, matching raster_tri's integer edges.
 *  - Interpolation: all varyings noperspective; u*rw, v*rw, rw interpolate affinely and
 *    divide per pixel, exactly like the software inner loop.
 *  - Culling: draw_prim already reorders vertices for cull mode/strip parity; raster_tri
 *    keeps positive-cross (clockwise in Vulkan's framebuffer convention), so front face
 *    is CLOCKWISE with back-face culling.
 *  - Textures decode through ge.c's own sampler (ge_decode_tex_rgba); CLUT/swizzle is
 *    reference-correct by construction. Render-to-texture binds the target image
 *    directly when the address/stride match (a snapshot copy for feedback loops).
 *  - Mip levels (#1373): when ge_tex_mip_active() turns them on, a cached texture holds
 *    levels 0..TEXMODE's highest level as one Vulkan mip chain, each level decoded by ge.c
 *    (ge_decode_tex_level_rgba). TEXLEVEL constant mode (and the unused mode 3) is one level
 *    of detail per draw, the level and blend ge_tex_level_pick takes from the bias (minLod =
 *    maxLod); TEXFILTER bit 1 is the mipmap mode. The automatic and slope modes' level of
 *    detail is per fragment in the PSP's own arithmetic (ge.c tex_detail16, measured as
 *    PSP-GE-MIP-001), which the sampler's exact log2 does not reproduce, so psp.frag
 *    computes it (F_LODFRAG) and samples with an explicit level of detail, a triangle's one
 *    per 4-pixel span as ge.c does (tri_lod_box, #5779). A level list a
 *    halving chain cannot hold lies in one image, side by side (tex_sheet_upload, #6074).
 *    TEXMODE's multi-CLUT bit moves where each level reads CLUT RAM; the level decode
 *    applies it (ge.c clut_index, PSP-GE-MIP-002) and the chain key holds it (#2031).
 *  - 16-bit precision (5650/5551/4444 framebuffers): the fragment shader snaps its
 *    output to the native lattice (pack-by-truncation + expand-by-bit-replication,
 *    identical to ge.c pack_fb/unpack_color) and applies the GE's 4x4 ordered dither,
 *    so the RGBA8 target image round-trips guest VRAM bit-exactly — no color or
 *    depth drift across consecutive frames.
 *  - Blending: min/max map exactly to Vulkan because both ignore the factors.
 *    Ordinary 8888 sums and differences cut each product in the shader where
 *    blend_exact says so, and split overlapping primitives on the snapshot path.
 *    Elsewhere the pipeline blends them, within two steps. Everything fixed function cannot
 *    express — every doubled alpha factor, absdiff, equations 6 and 7, two distinct FIX
 *    constants, and any blend onto a 16-bit target
 *    (the hardware quantizes/dithers the blend RESULT on store) — runs as SHADER
 *    blending: the fragment shader reads a snapshot of the destination and evaluates
 *    ge.c's integer blend_chan()/factor_component() formulas verbatim. The snapshot is
 *    refreshed per state build (pending batches submit first), so the one remaining
 *    approximation is overlapping primitives INSIDE a single batch reading the
 *    pre-batch destination — the standard shader-blend hazard, same as PPSSPP. Points
 *    and lines avoid it: one on a pixel its batch drew opens the next batch
 *    (dst_batch_place).
 *  - Stencil (the PSP keeps it in destination alpha): the fragment shader runs ge.c's
 *    stencil test and ops against the destination snapshot, with pipeline blending off.
 *    Where the depth test runs, its fail op (unless it always passes) and the stencil-fail
 *    op must be KEEP, so the pipeline depth test and a discard give ge.c's order exactly
 *    (stencil_gpu_supported), unless the depth-fail and depth-pass ops agree: that draw is
 *    a colour batch and a stencil batch (append_depth_blind). Any other depth-tested state
 *    (a stencil-fail op that runs, or a depth-fail op that differs from the depth-pass op) is
 *    stencil passes and a colour batch over one snapshot (append_stencil_passes, #3282): each
 *    pass writes alpha alone on the pixels one op owns, picked by the inverted stencil test or
 *    the inverted depth test. A draw of more than one batch that textures from its own
 *    framebuffer with the alpha or colour test on takes the software rasterizer, unless its
 *    scissor leaves the texture out (tex_outside_scissor). A stencil
 *    state whose result depends on the stencil it overwrites (stencil_reads_own_writes), and
 *    every set of stencil passes, never shares a batch between primitives whose boxes meet on
 *    the snapshot path, so each reads a snapshot holding the ones before it. On the interlock
 *    path, which orders the fragments at each pixel, they share it (interlock_orders,
 *    Batch.ordered), except in a depth-blind pair; stencil passes keep the snapshot path.
 *    The exception is a write-once state (stencil_write_once): the first fragment to pass
 *    at a pixel stores a stencil that rejects every later one, so the pixel is that fragment
 *    over the destination from before the run. Its primitives share the batch and are drawn
 *    last to first against one snapshot, which leaves ge.c's first fragment on top.
 *    An 8888 state whose test always passes and whose stored stencil is the old one or a
 *    constant (stencil_fixed_alpha) reads no destination: the colour mask keeps the
 *    stencil, the shader writes the constant as alpha, or, blended, the alpha blend factors
 *    store 0, with no snapshot. The pipeline can round a blended colour up to two
 *    steps away from ge.c per channel.
 *  - Write masks: a channel whose native bits are all masked or all written maps to the
 *    colour write mask. Any other mask (and in clear mode an alpha mask that is not) is merged
 *    per bit in psp.frag from the destination it reads (BL_WMASK, #3294).
 *  - Lines: a line runs ge.c draw_line_vtx's DDA here and draws its pixels as one-pixel
 *    quads (hook_line), a textured one at the texel each pixel samples in ge.c. A point is a
 *    one-pixel quad with ge.c's values (hook_point). Lines textured from
 *    the framebuffer they draw and mip-textured lines and points fall back to ge.c.
 *  - Render scale (default 1): SR_RESOLUTION_SCALE carries the player's Settings >
 *    Internal Render Resolution choice (1, 2, 3, 4 or 8); SR_GPU_SCALE overrides it as an
 *    explicit diagnostic (sr_parse_render_scale in ge_gpu.h). Targets/depth/snapshot images are
 *    allocated at scale x the 512x272 canvas and the viewport/scissor scale with them;
 *    vertices map through the same NDC transform, so higher scales are pure
 *    magnification of the PSP raster grid, and every device pixel samples its texture at
 *    its own centre, clamped on an axis-aligned through-mode primitive to the range its 1x
 *    pixel centres sample (uv_edge_axis), so its edge pixels show the PSP's edge sample.
 *    Guest VRAM traffic stays at native resolution (readback keeps the
 *    top-left device pixel of each guest pixel; upload replicates), and the ordered-dither
 *    pattern stays keyed to GUEST pixels. Bit-exact VRAM round-trips hold at scale 1
 *    (readback(upload(x)) == x by construction); higher scales trade that for
 *    resolution, like any upscaler: a readback returns the PSP's value where the device
 *    image holds it (a nearest-filtered 1:1 sprite, hook_sprite) and the top-left device
 *    sample elsewhere (ENHANCEMENT_CONTRACT.md, section 10.3). An Enhanced or Ace run can
 *    change the scale from its pause menu, in a room while the game goes on
 *    (gegpu_set_render_scale, #3391, #5853).
 *  - Host twin (32-bit colour, #2050; the launch line's twin=on, with SR_GPU_TWIN_COLOR
 *    as the developer override): every target and depth surface gets a second,
 *    host-only image. The authentic chain (the images guest VRAM is read from and committed
 *    from) keeps the user's render scale, so guest VRAM is the twin-off run's, and the twin
 *    runs at that scale beside it (ENHANCEMENT_CONTRACT.md 10.11). Each render op is recorded a
 *    second time into the twin; uploads, VRAM patches, depth uploads and block transfers
 *    reach it as nearest-filtered blits of the authentic image; destination snapshots have
 *    twin snapshots. The twin's pass sets F_FULLC and clears the dither: the shader keeps
 *    the full 8-bit colour of a 16-bit target and still snaps its alpha (the stencil) to
 *    the target's format. Twin passes sample twins, so a render-to-texture chain stays full
 *    colour end to end. Sync fails closed: each image counts its authentic writes (wgen)
 *    and the twin records the count it mirrors (tgen). A twin that is behind is re-seeded
 *    from the authentic image before its next pass, and the presenter shows the authentic
 *    image until it is. Nothing reads a twin back, so nothing the guest reads changes
 *    (gpu-coherence-selftest twin-*). The software renderer has a twin of its own (ge.c,
 *    s_twin_mode). Off (the default), no twin is made and every path is the one above.
 *  - Host mip chains (Enhanced part mips=on, tex_mips.h; ENHANCEMENT_CONTRACT.md 10.16): a cache
 *    entry the game gives one level, filtered linearly when minified and not a render target, is
 *    made with a full chain whose levels 1.. are built on the host from the decoded level 0, at
 *    the first bind after each decode that the chain applies to (tex_hm_build). Its plain view
 *    and set still hold level 0 alone; a transformed draw whose texture alpha, if it has any, is
 *    used binds the chain (tex_hm_applies) and psp.frag samples it with gradients per device
 *    pixel (F_HOSTMIP). Off (the default, and always in an authentic run), every entry,
 *    sampler and set is the one above.
 */
#include "ge_gpu.h"
#include "sdl3vk.h"
#include "ace_hud.h"      /* Ace smooth motion: HUD boxes and depth per presented frame */

#define _CRT_SECURE_NO_WARNINGS
#include "../recomp.h"
#include "../ge_shared.h"
#include "../ge_capture.h"
#include "../perf.h"
#include "../ace.h"   /* Ace Mode: the 30 Hz detector counts draws per target (Ace on only) */
#include "tex_scale.h"   /* texture scaling (xBRZ) and the smart 2D filter (Ace on only) */
#include "glyph_recon.h"  /* sharp game text: glyph reconstruction (Ace on only, #2110) */
#include "pipeline_cache.h"   /* the pipeline cache's file on disk (#2149) */
#include "../texrepl.h"  /* texture replacement packs (#1880; Ace on only) */
#include "tex_mips.h"     /* host-built mip chains for single-level textures (Enhanced mips=on only) */
#include "../fbcap.h"    /* sr_png_encode_rgba, sr_file_publish_new: the texture dump's files */

#include <vulkan/vulkan.h>
#include <SDL3/SDL_mutex.h>
#include <SDL3/SDL_thread.h>
#include <SDL3/SDL_timer.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <float.h>
#include <math.h>
#include <time.h>

#define FB_W 512            /* full PSP framebuffer stride (guest units) */
#define FB_H 272
#define DRAW_W 480          /* visible display width (presentation crop only) */
#define MOVIE_COVER_WORDS ((DRAW_W + 63) / 64)
#define MOVIE_HALF_PIXELS (DRAW_W * FB_H / 2)
#define MAX_SCALE GEGPU_RENDER_SCALE_MAX
static int s_scale = 1;     /* integer render scale (SR_GPU_SCALE), 1..MAX_SCALE; only gegpu_set_render_scale changes it */
static uint32_t s_image_limit, s_storage_range;
static int s_scale_picked;  /* the scale it was last given in this run, for a graphics restart (#5857); 0: none */
#define PICKED_SCALE_TRIES (SDL3VK_RESTART_TRIES - 2u)   /* the tries that come back at it whatever happened */
#define SCL_W ((uint32_t)(FB_W * s_scale))   /* device-pixel canvas */
#define SCL_H ((uint32_t)(FB_H * s_scale))
/* The host twin's scale (#2050): the user's render scale, which the authentic chain keeps too
 * (s_tscale == s_scale), times the supersampling factor (s_ssaa). The twin code is written for
 * any whole ratio between the two. */
static int s_tscale = 1;
/* Supersampling (#2073, ENHANCEMENT_CONTRACT.md 10.21): the Ace line's ssaa=2|4 runs the host twin
 * at s_ssaa times the render scale per axis (s_tscale = s_scale * s_ssaa) and each present shows
 * the twin's box-filtered average at the render scale (ssaa_resolve, Target.rimg). The authentic
 * chain keeps s_scale, so guest VRAM, every readback and every GE decision are those of a run
 * without it. 1 is off. */
static int s_ssaa = 1;
static int s_ssaa4_kept = 0;   /* the launch requested 4x at a render scale of 3x or above */
#define TSCL_W ((uint32_t)(FB_W * s_tscale))
#define TSCL_H ((uint32_t)(FB_H * s_tscale))
#define MAX_VERTS  131072
#define MAX_BATCH  4096
#define PIPE_CACHE_INITIAL 192   /* growable: the state key space is not bounded by a constant */
#define MAX_TEX    1024
/* Colour targets held at once. A title that draws to more distinct buffers in a frame than this
 * evicts one per switch, round robin, and each eviction writes the target back, takes its slot for
 * the new one (target_rekey) and seeds it: LittleBigPlanet's levels draw a chain of eight 128x128 tiles
 * (four at 0x158000-0x158600, four at 0x198000-0x198600) besides its two display buffers, ten
 * in all, which a cache of eight turned into four evictions a frame. Slots are made only when a
 * title uses them, so the cost is only the memory of the targets a title really draws to. */
#define MAX_TGT    16
/* Ace smooth motion keeps its HUD boxes per target slot (ace_hud_note, ace_hud_forget). */
_Static_assert(MAX_TGT <= ACE_HUD_SLOTS, "every target slot has its Ace HUD list");
#define MAX_DEP    4
#define READBACK_FRAMES 3
#define SUBMIT_FRAMES 8
/* Recorded GE-ring ops (render batches, destination snapshot copies, ring uploads) that
 * share one vkQueueSubmit: a submission granularity, not an ordering boundary. All GE work
 * goes to one queue, and the GPU-side order between ops comes from what is recorded in the
 * stream (to_layout barriers, render-pass dependencies); a queue submission adds no
 * device-to-device memory dependency, so where a command buffer ends cannot have been
 * providing one. Nothing CPU-visible relies on the cap either: target and depth readback,
 * dirty-edge reads, block-transfer blits and the shared-staging upload fallback close the
 * open chain (cmd_begin) and wait on their own fence; capture materialization and every
 * destruction (texture eviction, target, depth image) drain all slots;
 * presentation closes the chain before its readback submit (target_prepare_present). The
 * per-slot vertex arena and upload ring flush on their own capacity checks and are
 * rewritten only after their slot's fence. The legacy cap of 8 cost a submit, and a fence
 * wait when the slot came round again, every eight ops: about 1,500 of each per second on
 * the windowed player route, 95-115 ms of every second in vulkan_submit + ge_wait (#827).
 * The cost of a larger cap is overlap: the GPU starts an op only once its command buffer is
 * submitted. SR_GPU_SUBMIT_BATCH=1..SUBMIT_BATCH_MAX overrides the limit (8 restores the
 * legacy schedule) and SR_GPU_SYNC_SUBMIT=1 forces one op per submit. The coherence
 * selftest's submit-batch fixture pins the frames against ge.c and the submit accounting. */
#define SUBMIT_BATCH_MAX 128
#define XFER_RING_DEFAULT_BYTES (8u << 20)
#define TEX_SHADOW_MAX_BYTES (64u << 20)
/* A slot can retain more than one recorded render before submission. Each render gets
 * a disjoint range; exhaustion submits early rather than overwriting vertices that an
 * earlier vkCmdDraw in the same command buffer still references. */
#define VERT_ARENA_VERTS (MAX_VERTS * 2u)
/* GPU transform and lighting (#318): staged vertex references and PRIM parameter records,
 * and their per-slot arenas, allocated the first time a PRIM arrives (SR_GPU_TNL is opt-in). */
#define MAX_TNL_VERTS  65536u
#define MAX_TNL_PARAMS 2048u
#define TNL_ARENA_VERTS (MAX_TNL_VERTS * 2u)
#define TNL_ARENA_PARAMS (MAX_TNL_PARAMS * 2u)
/* Light for every pixel (#6401): staged corners and lamp records, and their per-slot arenas, made only for a run
 * with the part on. Small beside the vertex arena: only lit triangles have such corners. */
#define MAX_LIGHT_VERTS 65536u
#define MAX_LIGHT_SETS  1024u
#define LIGHT_ARENA_VERTS (MAX_LIGHT_VERTS * 2u)
#define LIGHT_ARENA_SETS  (MAX_LIGHT_SETS * 2u)
#define LIGHT_NONE 0xFFFFFFFFu             /* a triangle of such a batch that keeps its corners' light (psp.vert) */

static const uint32_t k_vert_spv[] =
#include "psp_vert.inc"
;
static const uint32_t k_frag_spv[] =
#include "psp_frag.inc"
;
/* psp.frag built with -DSR_DST_INTERLOCK: the ordered destination-read variant (#2109). Made into
 * a module only on the interlock path. */
static const uint32_t k_frag_rmw_spv[] =
#include "psp_frag_rmw.inc"
;
static const uint32_t k_tnl_vert_spv[] =
#include "psp_tnl_vert.inc"
;
/* psp.vert and psp.frag built with -DSR_PIXEL_LIGHT (#6401). Made into modules only with the part on. */
static const uint32_t k_light_vert_spv[] =
#include "psp_light_vert.inc"
;
static const uint32_t k_light_frag_spv[] =
#include "psp_light_frag.inc"
;
/* psp_tnl.vert reads GeTnlParams as P_WORDS 32-bit words and GeTnlVtx as the vertex layout
 * pipe_create gives it. */
_Static_assert(sizeof(GeTnlParams) == 273u * 4u, "psp_tnl.vert P_WORDS");
_Static_assert(sizeof(GeTnlVtx) == 72u, "psp_tnl.vert vertex layout");
_Static_assert(sizeof(GePixelLamp) == 96u && sizeof(GePixelLight) == 480u && offsetof(GePixelLight, lamp) == 96u,
               "psp.frag LampSet");
_Static_assert(GEGPU_PRESENT_DISPLAY_BUSY == SDL3VK_PRESENT_DISPLAY_BUSY &&
               GEGPU_PRESENT_SHOWN == 1 && GEGPU_PRESENT_WINDOW_CLOSED == 0,
               "gegpu_present passes sdl3vk_present_image_ex results through");

/* ---- captured vertex (must match psp.vert input layout) ------------------------------ */
/* box: the texture coordinates (u0, v0, u1, v1) a primitive's 1x pixel centres sample, for the
 * edge clamp above 1x (uv_edge_box); an axis whose low end exceeds its high end is free. A triangle
 * under F_LODFRAG carries its level of detail there instead (tri_lod_box), so the shaders take the
 * 16 bytes as raw bits. */
typedef struct { float x, y, z, rw, u, v, fog; uint32_t rgba, highlight; float box[4]; uint32_t plane[4]; } GpuVert;
/* What a vertex of a PipeKey.light batch has besides (psp.vert, locations 9 to 14). `rw`: the corner's 1/w, which GpuVert.rw
 * is not for a projected texture (tri_project). */
typedef struct { GeLightVtx at; uint32_t lamps; float rw; } GpuLightVert;

/* fragment push constants (must match psp.frag PC block; 128 bytes = the guaranteed
 * VK minimum maxPushConstantsSize) */
typedef struct { int32_t cfg[4]; float texenv[4]; float fogcol[4]; float texsize[4];
                 int32_t dith[4]; int32_t bl[4]; float fixa[4]; float fixb[4]; } PushPC;
enum { F_TEX = 1, F_RGBA = 2, F_DBL = 4, F_FOG = 8, F_PERSP = 16, F_CLEAR = 32,
       F_NEAREST = 64, F_SA2X = 128, F_SA2XI = 256, F_DITHER = 512, F_SHBLEND = 4096,
       F_STENCIL = 8192, F_LODFRAG = 16384, F_SALPHA = 32768,
       F_FULLC = 65536,                    /* host twin only: no 16-bit colour snap (#2050) */
       F_HOSTMIP = 8388608 };              /* bit 23: a host-built mip chain is bound (tex_mips.h) */
#define F_FMT_SHIFT 10                     /* bits 10-11: framebuffer psm for quantization */
/* bits 17-19 (cfg[0] bits 25-27): the bound texture is a scaled copy (tex_scale.h), factor =
 * value + 1 (for a pack's image, the steps nk_texrepl_lattice gives a guest texel); 0 for every
 * guest texture and render target, so the shader samples exactly as before. Bit 16 is left for the
 * 32-bit colour chain's flag (#2050). */
#define F_TSCALE_SHIFT 17
/* bit 20 (cfg[0] bit 28): the GE color test, bits 21-22 its function; fixa[3] and fixb[3] carry
 * the masked reference and the mask (psp.frag). */
#define F_CTEST (1 << 20)
#define F_CTEST_FUNC_SHIFT 21
/* cfg.y bits 29 and 30 under F_LODFRAG: a sheet of levels (tex_sheet_upload), and TEXLEVEL's constant
 * mode, which only a sheet leaves to psp.frag. */
#define LODCFG_SHEET    32u
#define LODCFG_CONSTANT 64u

typedef struct {
    uint8_t blend_on, srcf, dstf, eq;      /* VkBlendFactor / VkBlendOp values */
    uint8_t cull;                          /* VkCullModeFlagBits */
    uint8_t ztest, zwrite, zfunc;          /* VkCompareOp */
    uint8_t cmask;                         /* VkColorComponentFlags */
    uint8_t tnl;                           /* 1: psp_tnl.vert over GeTnlVtx (#318) */
    uint8_t azero;                         /* 1: alpha blend factors ZERO, ZERO (stores 0) */
    uint8_t zbias;                         /* depth=32 only: a test that writes no depth leans toward
                                              passing, 1 up (GEQUAL), 2 down (LEQUAL); 0 otherwise */
    uint8_t nokill;                        /* 1: the fragment module without a discard (#2578); set as the
                                              batch is recorded (kill_variant_key), never in Batch.key */
    uint8_t light;                         /* 1: the light of every pixel (#6401), with psp.vert and psp.frag built for it */
    uint8_t dyn;                           /* what the pipeline leaves to the command buffer (#4076): 1 culling and depth, 2 blending
                                              and the write mask too; only in pipe_shared_key's keys */
} PipeKey;

typedef struct {
    PipeKey key;
    int32_t sx, sy, sw, sh;                /* scissor rect */
    float   bconst[4];                     /* blend constants (FIX factors) */
    PushPC  pc;
    VkDescriptorSet dset;
    /* What dset samples when it is not a cached texture: a render target's image (tsrc) or the
     * destination snapshot (tsnap), through filter variant tvar. The host twin's pass binds the
     * twin of the same image instead. */
    struct Target *tsrc;
    uint8_t tsnap, tvar;
    /* 1: a write-once stencil state (stencil_write_once). Primitives that overlap share the batch,
     * and the snapshot path draws its triangles last to first (submit_range). */
    uint8_t once;
    uint8_t ordered_blend;  /* keep primitive order when moving a pipeline blend into the shader */
    /* 1: primitives whose boxes meet, or the triangles of one T&L primitive, share this stencil batch
     * that reads its own writes, because the interlock orders its fragments (interlock_orders). Its
     * op must take the interlock (submit_list). */
    uint8_t ordered;
    /* With a scaled copy bound (tex_scale.h): the entry's unscaled set, which a draw that maps one
     * texel to one pixel binds instead (xs_onetoone_plain). VK_NULL_HANDLE otherwise. */
    VkDescriptorSet dset_plain;
    /* A render target read through a palette (pal_get, #3216): the palette's set, bound as set 3.
     * VK_NULL_HANDLE for every other batch, which never reads set 3. */
    VkDescriptorSet pset;
    uint32_t first, count;
    uint32_t light_first;   /* key.light: where its vertices' GpuLightVert start, one each */
    /* A run of points that read the destination (point_batch_place): batch_extends joins only equal
     * values, so a point that lands on a pixel the run drew starts a batch of its own. 0 for every
     * other batch. */
    uint8_t point;
    /* A batch of stencil_pass_set (append_stencil_passes, #3282): 1 for the first batch of a set,
     * 2 for a later one, which reads the destination snapshot the batch before it read, so
     * submit_list_ops copies none before it; 0 for every other batch. */
    uint8_t mp;
} Batch;

/* Everything besides level 0 that shapes a cached mip chain and its sampler (#1373). All
 * zero when mip levels are off, so a level-0-only entry compares equal to any other. */
typedef struct {
    uint32_t max_level;                    /* TEXMODE highest level; 0 = level 0 only */
    uint32_t mode;                         /* TEXLEVEL mode: 0 automatic, 2 slope, 1 or 3 constant */
    uint32_t linear;                       /* TEXFILTER bit 1: blend the two nearest levels */
    float bias;                            /* TEXLEVEL bias (0 in the per-fragment modes) */
    uint32_t addr[7], bufw[7];             /* levels 1..max_level (index = level - 1) */
    uint8_t wlog2[7], hlog2[7];
    uint8_t wlog2_0, hlog2_0;              /* level 0's declared size, which every level's scale is taken from */
    uint32_t multi_clut;                   /* TEXMODE bit 8 on a CLUT4/CLUT8 chain (#2031) */
} TexMipKey;

/* A replacement's image (texrepl.h, #2580): its own size, whatever the texture's. */
typedef struct {
    int w, h, levels;
    int cover_w, cover_h;                  /* the part of the texture it stands for, in guest texels */
    int chain;                             /* a one-level texture drawn with the image's own mip levels */
} XsRepl;

typedef struct {
    uint64_t key, hash;                    /* state key + content hash; 0,0 = empty */
    VkImage img; VkDeviceMemory mem; VkImageView view; VkSampler smp;
    VkImageView words;                     /* the same levels as words (psp.frag u_words); a sheet has none */
    VkDescriptorSet set;
    /* Ace Mode's texture filtering (ace.h): the same sampler with anisotropy, and its set,
     * made the first time a qualifying draw binds this entry. Never made in an authentic run. */
    VkSampler smp_af;
    VkDescriptorSet set_af;
    int w, h;
    uint8_t sheet;                         /* `img` holds the levels side by side (tex_sheet_upload, #6074) */
    uint32_t addr, bytes;                  /* guest source range for precise CPU-write invalidation */
    uint32_t bufw;                         /* level 0's buffer width: compared on lookup with addr */
    TexMipKey mip;                         /* compared exactly on lookup, with key */
    uint32_t mip_bytes[7];                 /* source range of each level 1..mip.max_level */
    uint64_t range_lo[8 * 5], range_hi[8 * 5];  /* tex_level_ranges, level 0 first */
    int range_n;
    int content_valid;
    uint64_t gen;                          /* content generation: new on every decode-upload (glyph tiles are keyed on it) */
    int pending;                           /* referenced by not-yet-submitted batches */
    uint8_t *shadow;
    uint32_t shadow_bytes;
    uint64_t shadow_gen;
    uint32_t shadow_fmt;
    int shadow_swizzle;
    uint8_t shadow_clut[2048];
    uint32_t shadow_clut_fmt;
    int shadow_clut_valid;
    /* The whole source's hash, for an entry whose bytes no shadow holds, and when the source was
     * last compared with what the image shows (tex_source_rewritten). */
    uint64_t full_hash;
    int full_hash_valid;
    uint32_t checked_run;                  /* ge_run_serial() */
    uint64_t lru;
    /* Texture scaling (tex_scale.h): a scaled copy of this entry's content beside the guest-
     * resolution image, never instead of it. `serial` names the content now in `img`; the
     * copy is bound only while it was made from that same content (xs_bindable). */
    struct {
        uint64_t serial;                   /* this entry's content generation */
        uint64_t made_serial, made_hash;   /* the content the scaled copy holds */
        int state;                         /* XS_NONE, XS_QUEUED, XS_READY */
        int factor;                        /* of the scaled image; 0 = none allocated */
        int repl_factor;                   /* a replacement pack's image of this content is queued or held,
                                            * sampled in this many steps a texel; 0 = the copy (if any) is
                                            * xBRZ's (#1880) */
        XsRepl repl;                       /* with repl_factor: the size of that image */
        int soft;                          /* with repl_factor: that image is a soft-shadow copy, not a pack's */
        /* Soft shadows (tex_scale.h): whether this content is a declared shadow texture, decided once
         * per content (serial and hash), so a texture is hashed once, never per draw. */
        uint64_t soft_serial, soft_hash;   /* the content soft_edge was decided for; serial 0 = none yet */
        int soft_edge;                     /* 0: not declared; else its edge width in texels */
        int retry;                         /* XS_RETRY_*: offer it again on a later hit */
        uint64_t retry_present;            /* XS_RETRY_BUDGET: the present it last tried in */
        uint64_t last_bound;               /* the present the copy was last bound or stored in */
        int min_linear, mag_linear, clamp_u, clamp_v;   /* the entry's sampler, for the copy's */
        uint64_t bytes;                    /* budget the scaled image holds */
        VkImage img; VkDeviceMemory mem; VkImageView view, words; VkSampler smp;
        VkDescriptorSet set;
        VkSampler smp_af; VkDescriptorSet set_af;
    } xs;
    /* Sharp game text (glyph_recon.h, glyph_gpu.inc): the rebuilt glyph rectangles of this page, in
     * a host-only image beside the guest-resolution one. NULL until a draw's rectangle is rebuilt. */
    struct GlSet *gl;
    /* The texture dump (gegpu_texdump_start): the dump stretch and the content this entry was last
     * looked at in, so each content is written at most once a stretch; dump_retry when it was
     * skipped for a reason that ends (a movie at its address, its address changing every frame), so
     * it is looked at again once that reason no longer holds. */
    uint64_t dump_serial, dump_hash;
    uint8_t dump_retry;
    /* Movie frames (#2111): the sequence number of the noted movie picture this entry's content was
     * uploaded from (tex_movie_match), 0 when it is not one. */
    uint64_t movie_seq;
    uint64_t movie_caption;
    uint64_t movie_clock;                  /* sr_movie_clock() when it was last matched */
    /* Host mip chain (tex_mips.h, Enhanced mips=on): `img` has hm_levels levels, 1.. built on the
     * host from level 0 by the first bind after a decode that the chain applies to, and hm_set
     * samples them all. `view` and `set` keep level 0 alone, so a draw the chain does not apply
     * to samples exactly as without it. 0: none. */
    uint32_t hm_levels;
    int hm_alpha;                          /* some level-0 texel has alpha below 255 */
    int hm_ready;                          /* levels 1.. hold the chain of level 0's content */
    uint8_t hm_mag, hm_clamp_u, hm_clamp_v; /* the entry's filter and wrap, for hm_smp */
    uint8_t hm_made;                       /* hm_view, hm_smp and hm_set were attempted */
    uint8_t hm_skip;                       /* streaming: these contents were new at a bind and kept level 0 */
    VkImageView hm_view; VkSampler hm_smp;
    VkDescriptorSet hm_set;
} TexEnt;

typedef struct { PipeKey key; VkPipeline pipe; int used; } PipeEnt;

#define TEX_FILTER_VARIANTS 4u
#define FIXED_FILTER_DESCRIPTOR_SETS (TEX_FILTER_VARIANTS * (MAX_TGT + 1u) + 1u)
#define PAL_SLOTS 16u                      /* palettes of render targets read as CLUT32 (pal_get) */

/* TFLT stores independent min and mag base filters in bits 0 and 8. */
static unsigned tex_filter_variant(uint32_t tflt) {
    return ((tflt & 1u) ? 2u : 0u) | ((tflt & 0x100u) ? 1u : 0u);
}

/* A set of rows of a depth buffer: row y is bit y % 64 of word y / 64. */
typedef struct { uint64_t w[(FB_H + 63) / 64]; } DepthRows;
typedef struct { int x0, y0, x1, y1; } SnapRect;   /* guest pixels, half-open; x0 >= x1: empty */

/* The depth draws one depth buffer remembers one by one (depth_drawn_over). */
#define DEPTH_BOXES 4

/* shared depth buffer, keyed by guest zbuf placement */
typedef struct {
    int used;
    uint32_t zba, zstride;
    int depth_8888;                        /* key: zbp & 0x1FFFFF, stride, picture layout */
    uint32_t first, end;                   /* the guest bytes it covers, [first, end), set with the key:
                                            * every CPU access to VRAM is compared with them (#4664) */
    VkImage img; VkDeviceMemory mem; VkImageView view;
    VkImageLayout layout;
    /* Each row's values are in the image, in guest VRAM, or in both (#3322). A flag set with its set
     * of rows empty means every row; with the flag clear the set is empty. */
    int cpu_dirty;                         /* the image is older than guest VRAM or s_zbuf (a CPU
                                            * store, the software fallback) in the rows not in: */
    DepthRows image_has;
    int guest_dirty;                       /* guest VRAM is older than the image in the rows not in: */
    DepthRows guest_has;
    int read_back;                         /* guest VRAM was accessed in the span since depth was last
                                            * drawn: what it is still owed is older than anything drawn
                                            * over it now, and goes in one piece (depth_finish_partial) */
    int guest_moved;                       /* the renderer wrote guest VRAM in the span and the image
                                            * was not told: a CPU store uploads every row */
    /* The host twin's depth (s_twin only), at the twin's scale, tested by the twin's pass.
     * wgen counts the authentic image's writes; tgen is the count the twin holds (in step when
     * equal; see twin_note_write). */
    VkImage timg; VkDeviceMemory tmem; VkImageView tview;
    VkImageLayout tlayout;
    uint64_t wgen, tgen;
    uint32_t hud_zgen;                     /* batches that wrote it (Ace smooth motion, ace_hud.h) */
    uint64_t zseq;                         /* s_write_seq of the last batch that wrote depth to it */
    /* The pixels of the batches that ever wrote depth to it. No register gives a depth buffer's height, so
     * the renderer keeps 272 rows; those the game never drew are not its depth, and may be another picture's
     * bytes (#5936). */
    SnapRect drew;
    struct { int16_t x0, x1; } owed[FB_H]; /* the columns drawn in each row since guest VRAM last had the row;
                                            * read only for rows it is owed (depth_row_owed) */
    struct { SnapRect box; uint64_t seq; } last[DEPTH_BOXES];   /* the newest boxes of `drew`, each with its zseq, */
    uint64_t last_lost;                    /* and the zseq of the newest one no longer kept (depth_drawn_over) */
} DepthEnt;

/* `width` bytes at the VRAM offset `lo` and at every further `pitch` before `hi`: a box of pixels. */
typedef struct { uint32_t lo, hi, pitch, width; } BoxSpan;
#define TARGET_BOX_SPANS 4

/* CPU writes into a resident target are held as up to this many byte spans and applied
 * together when the GE next uses the target; a write that would need one more span first
 * applies the held ones. */
#define TARGET_CPU_SPANS 32

/* Up to DRAW_BOXES boxes of drawn pixels (draw_boxes_add). */
#define DRAW_BOXES 4
typedef struct { SnapRect box[DRAW_BOXES]; int n; } DrawBoxes;

/* A box of pixels in guest VRAM, whichever target it belongs to: columns [x0, x1) of rows [y0, y1) of the
 * picture at VRAM offset `fba`, `row` bytes a row and `bpp` a pixel. */
typedef struct { uint64_t fba, row, bpp; int x0, y0, x1, y1; } VramBox;

/* The write-backs of other targets that one target remembers (target_note_took). */
#define TOOK_BOXES 4

/* persistent GE render target */
typedef struct Target {
    int used;
    uint32_t fba, stride, fmt;             /* key: framebuffer addr (masked), stride px, psm */
    VkImage img; VkDeviceMemory mem; VkImageView view;
    VkImageLayout layout;
    VkDescriptorSet set[TEX_FILTER_VARIANTS]; /* sampled by TFLT min/mag pair for RTT + blit src */
    DepthEnt *dep;
    /* A draw at this address has taken `dep`. An evicted slot keeps `dep`, for its framebuffers, but until
     * then it is the depth of the target it held before (gegpu_present). */
    int dep_drawn;
    VkFramebuffer fb;                      /* for (this color, this->dep) */
    /* The interlock path (#2109, s_dst_interlock only): the image as set 2 of the RMW pipelines
     * (a storage image in GENERAL), and a depth-only framebuffer for (this->dep). */
    VkDescriptorSet rmw_set;
    VkFramebuffer fb_rmw;
    int gpu_valid;                         /* GPU contents are the truth (newer than VRAM) */
    uint64_t lru;
    uint64_t render_gen;                   /* bumped per submit that rendered into this */
    uint64_t clean_gen;                    /* render_gen when guest VRAM last matched */
    /* CPU writes to this target's VRAM not yet in the image: merged, disjoint, sorted
     * [lo, hi) VRAM-offset byte spans (target_note_cpu_write, target_sync_cpu_writes). */
    uint32_t cpu_lo[TARGET_CPU_SPANS], cpu_hi[TARGET_CPU_SPANS];
    int cpu_n;
    /* Above 1x, another target's written-back boxes, held the same way (target_take_guest_bytes). */
    BoxSpan held_box[TARGET_BOX_SPANS];
    int held_box_n;
    /* The box [draw_x0, draw_x1) x [draw_y0, draw_y1) the GPU drew since guest VRAM last
     * matched. The GE has no buffer height: FB_H is the image's, and what a title keeps below its
     * target, vertices for one, is not the target's. Nor are the columns beside the box: a title
     * may keep palettes in the stride padding of the rows it draws, and targets less than a row
     * apart share their rows (LittleBigPlanet's 128-pixel tiles of one 512-pixel stride, #3758). A
     * write-back writes the box alone (write_guest_fb), so no pixel outside it reaches guest VRAM
     * from this image. Each one equals guest VRAM once the held CPU writes are applied: another
     * target's write-back over these bytes reaches this image as one
     * (target_write_back_reaches_others, #3972). */
    int draw_x0, draw_y0, draw_x1, draw_y1;
    /* The boxes in it that hold the drawn pixels, so the space between two draws is not the target's
     * (#5937). n is 0 when the whole box counts. */
    DrawBoxes drawn;
    SnapRect drew;                         /* the same since the image was seeded */
    /* The host twin (s_twin only): a host-only image at the twin's scale that every write to
     * `img` also reaches, drawn with the Enhanced picture options; the presenter shows it.
     * Guest VRAM is read from and written to `img` alone. wgen counts img's writes, tgen the
     * count the twin holds; tseed counts the twin's whole-image re-seeds (the twin snapshot's
     * dirty-box copies are valid only within one seed). */
    VkImage timg; VkDeviceMemory tmem; VkImageView tview;
    VkImageLayout tlayout;
    VkDescriptorSet tset[TEX_FILTER_VARIANTS];
    VkFramebuffer tfb;                     /* for (timg, dep->timg) */
    /* The twin's interlock objects (#2109): made where the image has its own (rmw_set, fb_rmw), so
     * the twin's pass of an interlock op loads and stores the twin as the op does the image. */
    VkDescriptorSet trmw_set;
    VkFramebuffer tfb_rmw;                 /* depth-only, for (dep->timg) */
    uint64_t wgen, tgen;
    uint64_t born;                         /* one number per target ever made: a slot's next target counts wgen anew */
    uint32_t tseed;
    int tshow;                             /* the coming present shows the twin */
    /* Supersampling (s_ssaa > 1): the twin's box-filtered average at the render scale, which the
     * presenter shows in the twin's place (ssaa_resolve). Made and freed with the twin. */
    VkImage rimg; VkDeviceMemory rmem;
    VkImageLayout rlayout;
    uint64_t cseq;                         /* s_write_seq when the image was last drawn, copied to or seeded.
                                            * A guest store or another target's write-back does not raise it:
                                            * the image then holds those bytes, and still not the depth that
                                            * was written over the rest since (#5936) */
    struct { VramBox box; uint64_t seq; } took[TOOK_BOXES];   /* the boxes of write-backs that reached the image,
                                            * each with the cseq of the target that drew it, and */
    uint64_t took_lost;                    /* the newest cseq of one no longer kept (target_age_in_texture) */
    /* The box of this frame's movie draws and their unique rectangle pixels, capped at half the
     * screen. The box still controls whether a later complete overwrite hides the movie.
     * mv_clock records the last GE write and mv_closed marks the start of a fresh frame. */
    int mv_x0, mv_y0, mv_x1, mv_y1;
    unsigned int mv_pixels;
    uint64_t mv_clock;
    uint64_t mv_caption;                  /* kept even if the decoder reuses its texture */
    int mv_closed;
} Target;

/* Ordered destination reads (#2109). On the interlock path (sdl3vk.h SDL3VK_DST_READ_INTERLOCK)
 * a render op whose destination-reading batches none sample their own target (op_rmw) records
 * those batches with the RMW variant of psp.frag: each fragment loads the target, blends and
 * stores it inside a pixel-ordered interlock, so the primitives of one batch see each other's
 * stores. Its other batches keep the fixed-function pass, and the op takes no snapshot copy. A run
 * of such batches that holds one whose shader may kill a fragment after an early depth write
 * (rmw_shader_depth) tests and writes depth in the shader instead, against s_rmw_zbuf. With the host
 * twin on, the twin's pass of such an op is recorded the same way into the twin, which it loads
 * and stores in place of the twin snapshot. None of these objects exists on the snapshot path. */
static int s_dst_interlock = 0;
/* The host depth buffer (#2051, ENHANCEMENT_CONTRACT.md 10.20). D16_UNORM holds the PSP's 16 bits.
 * The Ace line's depth=32 makes it D32_SFLOAT on the same 0..65535 -> 0..1 scale: the attachment then
 * keeps the unrounded depth a draw produces, so a depth test whose two values round to the same 16-bit
 * step is decided by their unrounded values, and where the steps differ it has the PSP's answer.
 * Everything the guest sees of depth crosses at 16 bits: an upload from guest memory stores step / 65535
 * exactly as a draw at that step does (depth_unorm), and a readback rounds to the nearest step, as the
 * D16 attachment's conversion does (depth_texel). A test that writes no depth with LEQUAL or GEQUAL leans
 * toward passing (PipeKey.zbias, depth_lean) by about a quarter of a step, and by what the surface's depth
 * changes over an eighth of a guest pixel, so a decal or shadow drawn on the surface it lies on passes as
 * it does at 16 bits instead of failing on rounding noise; it writes nothing, so no stored value moves. */
static VkFormat s_depth_fmt = VK_FORMAT_D16_UNORM;
static int s_depth32 = 0;
#define DEPTH_BPP (s_depth32 ? 4u : 2u)
#define DEPTH32_LEAN (0.25f / 65535.0f)    /* a quarter of a 16-bit step (depth_lean) */
#define DEPTH32_LEAN_UNITS_UP 32.0f        /* an eighth of a step at depths of a half and more */
#define DEPTH32_LEAN_UNITS_DOWN 8.0f
static VkShaderModule s_fs_rmw = VK_NULL_HANDLE;
static VkRenderPass s_rp_rmw = VK_NULL_HANDLE;            /* depth-only: the depth attachment */
static VkDescriptorSetLayout s_rmw_dlayout = VK_NULL_HANDLE;
static VkPipelineLayout s_playout_rmw = VK_NULL_HANDLE;
static VkDescriptorPool s_dpool_rmw = VK_NULL_HANDLE;
/* [0]: early depth in the pipeline; [1]: shader-owned depth (record_rmw_range) */
static PipeEnt *s_rmw_pipes[2] = { NULL, NULL };
static int s_rmw_pipe_n[2] = { 0, 0 }, s_rmw_pipe_cap[2] = { 0, 0 };
/* A shader-depth run's depth, the D16 values of the whole image two to a 32-bit word, row by row:
 * set 2 binding 1 of every RMW set. One buffer serves every target and twin (sized for the larger
 * scale), because the runs that use it are recorded one after another with a barrier between. */
static VkBuffer s_rmw_zbuf = VK_NULL_HANDLE;
static VkDeviceMemory s_rmw_zbuf_mem = VK_NULL_HANDLE;
static VkDeviceSize s_rmw_zbuf_size = 0;
static unsigned long long s_cnt_rmw_ops = 0, s_cnt_rmw_batches = 0, s_cnt_rmw_breaks = 0;
static unsigned long long s_cnt_rmw_zruns = 0;           /* runs that owned depth in the shader */
static unsigned long long s_cnt_twin_rmw_ops = 0;        /* interlock ops recorded into a twin too */
/* Write-once stencil batches drawn last to first, and their triangles (submit_range). */
static unsigned long long s_cnt_once_batches = 0, s_cnt_once_tris = 0;
/* Primitives that joined a stencil batch that reads its own writes over a box they meet, because
 * the interlock orders the batch's fragments (append, Batch.ordered). */
static unsigned long long s_cnt_ordered_merges = 0;
static VkImageUsageFlags s_target_usage = 0;              /* the last colour target's usage */

static int64_t snap_rect_area(const SnapRect *r) { return (int64_t)(r->x1 - r->x0) * (r->y1 - r->y0); }

/* Add `r` to `d`. Two boxes whose union is no larger than both together become one; with every place
 * taken, so do the two that `r` grows the least. */
static void draw_boxes_add(DrawBoxes *d, SnapRect r) {
    if (r.x0 >= r.x1 || r.y0 >= r.y1) return;
    for (;;) {
        int best = -1;
        int64_t least = 0;
        SnapRect joined = r;
        for (int i = 0; i < d->n; i++) {
            const SnapRect *b = &d->box[i];
            const SnapRect u = { b->x0 < r.x0 ? b->x0 : r.x0, b->y0 < r.y0 ? b->y0 : r.y0,
                                 b->x1 > r.x1 ? b->x1 : r.x1, b->y1 > r.y1 ? b->y1 : r.y1 };
            const int64_t extra = snap_rect_area(&u) - snap_rect_area(b) - snap_rect_area(&r);
            if (best < 0 || extra < least) { best = i; least = extra; joined = u; }
        }
        if (best < 0 || (least > 0 && d->n < DRAW_BOXES)) break;
        d->box[best] = d->box[--d->n];
        r = joined;
    }
    d->box[d->n++] = r;
}

/* The boxes that hold every pixel `t` drew since guest VRAM last matched. */
static DrawBoxes target_draw_boxes(const Target *t) {
    DrawBoxes d = t->drawn;
    if (!d.n) draw_boxes_add(&d, (SnapRect){ t->draw_x0, t->draw_y0, t->draw_x1, t->draw_y1 });
    return d;
}

/* target_draw_boxes once `t` has drawn `r` too. */
static DrawBoxes target_boxes_with(const Target *t, SnapRect r) {
    DrawBoxes d = target_draw_boxes(t);
    draw_boxes_add(&d, r);
    return d;
}

static void target_note_drawn(Target *t, int x0, int y0, int x1, int y1) {
    if (x0 >= x1 || y0 >= y1) return;
    t->drawn = target_boxes_with(t, (SnapRect){ x0, y0, x1, y1 });
    if (t->drew.x0 >= t->drew.x1) t->drew = (SnapRect){ x0, y0, x1, y1 };
    t->drew = (SnapRect){ t->drew.x0 < x0 ? t->drew.x0 : x0, t->drew.y0 < y0 ? t->drew.y0 : y0,
                          t->drew.x1 > x1 ? t->drew.x1 : x1, t->drew.y1 > y1 ? t->drew.y1 : y1 };
    if (t->draw_x0 >= t->draw_x1 || t->draw_y0 >= t->draw_y1) {
        t->draw_x0 = x0; t->draw_y0 = y0; t->draw_x1 = x1; t->draw_y1 = y1;
        return;
    }
    if (x0 < t->draw_x0) t->draw_x0 = x0;
    if (y0 < t->draw_y0) t->draw_y0 = y0;
    if (x1 > t->draw_x1) t->draw_x1 = x1;
    if (y1 > t->draw_y1) t->draw_y1 = y1;
}

static void target_note_clean(Target *t) {
    t->clean_gen = t->render_gen;
    t->draw_x0 = t->draw_y0 = t->draw_x1 = t->draw_y1 = 0;
    t->drawn.n = 0;
}

/* Whether `box` holds any byte of the VRAM-offset span [off0, off1). The span covers the rows ya to yb of
 * the box, and only the first and last partly. */
static int vram_box_hit(const VramBox *box, uint64_t off0, uint64_t off1) {
    const uint64_t row = box->row;
    if (box->x0 >= box->x1 || box->y0 >= box->y1 || off0 >= off1 || row == 0) return 0;
    const uint64_t c0 = (uint64_t)box->x0 * box->bpp, c1 = (uint64_t)box->x1 * box->bpp;
    const uint64_t top = box->fba + (uint64_t)box->y0 * row, rows = (uint64_t)(box->y1 - box->y0);
    if (off1 <= top + c0 || off0 >= top + (rows - 1u) * row + c1) return 0;
    const uint64_t a = off0 > top ? off0 - top : 0u, b = off1 - top;   /* from row y0's start */
    const uint64_t ya = a / row;
    uint64_t yb = (b - 1u) / row, end = b - yb * row;                  /* end: within row yb */
    if (yb >= rows) { yb = rows - 1u; end = row; }
    if (yb > ya + 1u) return 1;                          /* a whole box row lies in the span */
    const uint64_t start = a - ya * row;                 /* within row ya */
    if (ya == yb) return start < c1 && c0 < end;
    return start < c1 || c0 < end;
}

/* The pixels [x0, x1) x [y0, y1) of `t`. A row reaches guest VRAM only in its first min(stride, FB_W)
 * pixels (write_guest_fb), so the columns are clamped to those. */
static VramBox target_box(const Target *t, int x0, int y0, int x1, int y1) {
    const uint64_t bpp = t->fmt == 3u ? 4u : 2u;
    const int width = t->stride < FB_W ? (int)t->stride : FB_W;
    return (VramBox){ t->fba, (uint64_t)t->stride * bpp, bpp, x0 > 0 ? x0 : 0, y0, x1 < width ? x1 : width, y1 };
}

static int target_box_hit(const Target *t, int x0, int y0, int x1, int y1, uint64_t off0, uint64_t off1) {
    const VramBox box = target_box(t, x0, y0, x1, y1);
    return vram_box_hit(&box, off0, off1);
}

static int target_drawn_hit(const Target *t, uint64_t off0, uint64_t off1) {
    if (!target_box_hit(t, t->draw_x0, t->draw_y0, t->draw_x1, t->draw_y1, off0, off1)) return 0;
    for (int i = 0; i < t->drawn.n; i++) {
        const SnapRect *b = &t->drawn.box[i];
        if (target_box_hit(t, b->x0, b->y0, b->x1, b->y1, off0, off1)) return 1;
    }
    return !t->drawn.n;
}

/* The VRAM offsets [*lo, *hi) that hold the depth pixels `r` of `d`, empty for none. Both depth layouts
 * keep a word in the same 16 KiB block, so count rows by whole blocks. */
static void depth_guest_span(const DepthEnt *d, const SnapRect *r, uint64_t *lo, uint64_t *hi) {
    const uint64_t row = (uint64_t)d->zstride * 2u, block = 0x3FFFu;
    *lo = *hi = 0;
    if (r->x0 >= r->x1 || r->y0 >= r->y1) return;
    *lo = (d->zba + (uint64_t)r->y0 * row) & ~block;
    *hi = (d->zba + (uint64_t)r->y1 * row + block) & ~block;
}

/* Presentation readbacks use their own command buffer, fence, and persistently mapped
 * buffer.  This lets the guest-VRAM conversion complete on a later emulator tick while
 * the swapchain consumes the target image immediately. */
typedef struct {
    VkCommandBuffer cmd;
    VkFence fence;
    VkBuffer buf;
    VkDeviceMemory mem;
    uint32_t *map;
    Target *target;
    VkImage image;
    uint64_t gen;
    uint32_t fba, stride, fmt;
    int pending;
    int commit;
} ReadbackSlot;

typedef struct {
    VkCommandBuffer cmd;
    VkFence fence;
    VkBuffer vbuf;
    VkDeviceMemory vbuf_mem;
    GpuVert *vmap;
    VkBuffer xfer;
    VkDeviceMemory xfer_mem;
    uint8_t *xfer_map;
    VkDeviceSize xfer_used;
    SrPerfGeReason reason;
    uint32_t reason_mask;
    uint32_t recorded_ops;
    uint32_t vused;
    /* GPU T&L arenas (#318): vertex references, parameter records, and the set binding them. */
    VkBuffer tbuf, pbuf;
    VkDeviceMemory tbuf_mem, pbuf_mem;
    GeTnlVtx *tmap;
    GeTnlParams *pmap;
    VkDescriptorSet tset;
    uint32_t tused, pused;
    /* Light for every pixel: corners and lamp records, and the set binding the records. */
    VkBuffer lbuf, lsbuf;
    VkDeviceMemory lbuf_mem, lsbuf_mem;
    GpuLightVert *lmap;
    GePixelLight *lsmap;
    VkDescriptorSet lset;
    uint32_t lused, lsused;
    int in_flight;
    uint64_t serial;   /* this recording's place in submission order (s_submit_serial at its submit) */
    /* SR_GPU_TIMESTAMPS: timestamps written into this recording (its start, one after each
     * recorded op, its end; 0 when none), and the submit reason of the work between query i and
     * query i + 1. */
    uint32_t ts_n;
    uint8_t ts_kind[SUBMIT_BATCH_MAX + 1];
} SubmitSlot;

/* ---- backend state -------------------------------------------------------------------- */
static int s_ready = 0;
/* Ace Mode's anisotropy level (ace.h), read once at init: 0 in an authentic run, and when the
 * device gives none. Only then is any anisotropic sampler made. */
static int s_ace_af = 0;
static uint64_t s_cnt_af_samplers = 0;
/* Texture scaling and the smart 2D filter (tex_scale.h), read once at init: 0 in an authentic
 * run, and then no scaled image, job or thread is ever made and no draw's filter changes. */
static int s_xs_factor = 0;
static int s_xs_smart2d = 0;
/* The launch line's texscale key takes the factors the scaler does (ace.c cannot include tex_scale.h). */
_Static_assert(ACE_TEXSCALE_MAX == NK_TEX_SCALE_MAX, "ace.h texscale range is tex_scale.h's");
/* Host mip chains (tex_mips.h), read once at init: 0 in an authentic run and with the part off,
 * and then no entry has a chain, no chain sampler or set is made and no draw sets F_HOSTMIP. */
static int s_hm = 0;
static NkTexMipsCurve s_hm_curve;
static uint32_t *s_hm_out;                 /* levels 1.. of the chain being built */
static float *s_hm_work;
static int s_tex_bound_hm;                 /* the last tex_get bound a chain */
static struct {
    uint64_t entries, builds, reused, redecodes, texels, build_ns, bound, plain_alpha, plain_target,
             plain_alpha_test, plain_onetoone, plain_budget, plain_stream, sets, set_failures, bytes, bytes_peak, cache_peak,
             frame_peak_ns;
} s_hm_stats;
/* Built chains by the content of their level 0 (a full 64-bit hash of the decoded texels and the
 * size), so a texture whose contents come back, as when a game streams several textures through
 * one VRAM slot in turn, uploads its chain again instead of building it again. Bounded by
 * HM_CACHE_BYTES of host memory, least recently used out first. */
#define HM_CACHE_SLOTS 256
#define HM_CACHE_BYTES (32u << 20)          /* 96 full 512x512 chains, or about 2.5 times the
                                               chains Hot Shots Tennis keeps resident at 4x */
typedef struct { uint64_t hash, lru; uint32_t w, h; int alpha; size_t texels; uint32_t *chain; } HmCached;
static HmCached s_hm_cache[HM_CACHE_SLOTS];
static size_t s_hm_cache_bytes;
static uint64_t s_hm_cache_clock;
/* The texture-replacement pack in force (texrepl.h), opened once at init: NULL in an authentic run
 * and whenever SR_TEX_REPLACE is unset or names no readable pack. A replacement rides the scaled-
 * copy machinery: its image, of any size and with its mip levels, is held in the entry's xs copy. */
static NkTexRepl *s_repl = NULL;
static uint64_t s_cnt_repl_bound = 0, s_cnt_repl_queued = 0;
/* Soft shadows (Ace's shadow=soft, tex_scale.h), decided once at init: 0 in an authentic run, in an
 * Ace run without shadow=soft, and when the package declared nothing. A softened copy rides the
 * scaled-copy machinery the way a replacement does: an image NK_TEX_SOFT_FACTOR times the texture,
 * held in the entry's xs copy with xs.soft set. */
static int s_soft_on = 0;
static int s_soft_confirmed = 0;
static uint64_t s_cnt_soft_hashed = 0, s_cnt_soft_matched = 0, s_cnt_soft_queued = 0, s_cnt_soft_bound = 0;
/* SR_ACE_SHADOW_CANDIDATES=1 with the part on: each distinct content the matcher hashes is listed
 * once (nk_tex_soft_candidate_line), for a package author looking for a texture's digest. */
static int s_soft_candidates = 0, s_soft_candidates_full = 0;
static NkTexSoftCandidates s_soft_seen;
static uint32_t s_soft_px[(NK_TEX_SOFT_MAX_DIM * NK_TEX_SOFT_FACTOR) * (NK_TEX_SOFT_MAX_DIM * NK_TEX_SOFT_FACTOR)];
static uint64_t s_tex_gen = 0;             /* texture cache content generations handed out (TexEnt.gen) */
static uint64_t s_xs_serial = 0;          /* content generations handed out */
static int s_tex_bound_scale = 1;          /* factor of the set tex_get last returned */
static int s_tex_bound_cover[2];           /* the guest texels its image stands for; 0, 0: the texture's size */
static int s_tex_words[2];                 /* the size of the image a draw reads as words (psp.frag whole_level) when it binds
                                            * neither a scaled copy nor a host chain; 0, 0: none */
static TexEnt *s_tex_cur;                  /* the cache entry tex_bind_set last handled (glyph_apply checks its set) */
static int s_glyphs = 0;                   /* sharp game text is on and the render scale is above 1 (#2110) */
static int s_glyphs_asked = 0;             /* glyphs=on was on this Ace run's line: the exit lines print */
static int s_glyphs_made = 0;              /* init made its room: a render scale change may turn s_glyphs back on */
static VkDescriptorSet s_tex_plain_set;    /* with a copy returned: the entry's unscaled set */
/* A draw that maps one texel to one pixel binds the unscaled texture even when a copy is ready:
 * xBRZ adds no detail at that size, and a copy of an atlas (a font page) carries neighbouring
 * cells into a cell's edge. The self-test clears it to check copies through 1:1 sprites. */
static int s_xs_onetoone_plain = 1;
static uint64_t s_cnt_xs_plain = 0;
static int s_tex_noscale = 0;              /* tex_get for a render target read back: never scaled */
static uint64_t s_cnt_xs_bound = 0, s_cnt_xs_uploads = 0, s_cnt_xs_stale = 0, s_cnt_smart2d = 0;
static uint64_t s_cnt_xs_reclaimed = 0, s_cnt_xs_budget_short = 0, s_cnt_xs_upload_capped = 0;
static uint32_t s_tex_pool_sets = 0;
static GeState  *s_ge;
static uint16_t *s_zbuf;

static VkPhysicalDevice s_pdev;
static VkDevice   s_dev;
static VkQueue    s_queue;
static VkCommandPool s_pool;
static VkCommandBuffer s_cmd;
static SubmitSlot s_submit[SUBMIT_FRAMES];
static SubmitSlot *s_cmd_slot;
/* Submission order of the slots' recordings: s_submit_serial numbers the latest vkQueueSubmit,
 * and every recording numbered up to s_submit_done has finished on the GPU. All of them go to one
 * queue, where a fence's signal covers every earlier submission, so one finished recording proves
 * every lower number finished. Scaled copies retire behind these numbers (tex_xs_retire). */
static uint64_t s_submit_serial, s_submit_done;
static uint32_t s_submit_cursor;
static int s_async_submit;
static uint32_t s_submit_batch_ops;
static VkDeviceSize s_xfer_ring_bytes;
static VkDeviceSize s_xfer_align;
static ReadbackSlot s_readback[READBACK_FRAMES];
static uint32_t s_readback_cursor;
/* Background presentation readbacks have no synchronous caller to return an error to.
 * Keep failures sticky so the explicit snapshot boundary can refuse stale guest VRAM. */
static unsigned long long s_readback_commit_failures;
static int s_readback_full;                /* SR_GPU_READBACK_FULL: the reference copy (#323) */

static VkRenderPass s_rp;

static VkBuffer s_xfer;                    /* pixel transfer staging (at least 1MB) */
static VkDeviceMemory s_xfer_m;
static void    *s_xfer_map;
static GpuVert s_vcpu[MAX_VERTS];
/* The host twin's own copy of s_vcpu, index for index, while the twin draws above 1x and the render
 * scale is 1x (supersampling at render scale 1, contract 10.21). A primitive's fixes above 1x, the
 * edge range (uv_edge_axis) and a nearest 1:1 sprite's texel alignment (sprite_nearest_axis), go
 * into the twin's vertices only: the authentic ones stay exactly as at 1x, so guest memory does not
 * change. NULL otherwise, and both passes draw s_vcpu (at a render scale above 1x both get the fixes). */
static GpuVert *s_tvcpu;

static VkDescriptorSetLayout s_dlayout;
static VkDescriptorPool s_dpool_tex, s_dpool_fix;
static VkPipelineLayout s_playout;
static VkShaderModule s_vs, s_fs;
static VkShaderModule s_fs_nokill = VK_NULL_HANDLE;   /* SR_GPU_KILL_VARIANTS=1 only (kill_variants_init) */
static VkShaderModule s_vs_tnl;
static VkDescriptorSetLayout s_tnl_dlayout;   /* set 1: the slot's GeTnlParams arena */
static VkDescriptorPool s_tnl_dpool;
static int s_tnl_ready;                       /* arenas and sets allocated */
static GeTnlVtx *s_tnl_vcpu;                  /* staged references, three per triangle */
static GeTnlParams *s_tnl_pcpu;               /* staged parameter records */
static uint32_t s_ntnl, s_ntnlp;
/* Screen box of each staged T&L PRIM (from ge.c's clip-space bound), for batch_rect. */
typedef struct { uint32_t first, end; float x0, y0, x1, y1; } TnlBox;
static TnlBox *s_tnl_box;
static unsigned long s_cnt_tnl_prims, s_cnt_tnl_tris;

/* Light for every pixel (#6401, docs/ENHANCEMENT_CONTRACT.md 10.30). */
static int s_light = 0;                       /* on for this run: everything below exists */
static VkShaderModule s_vs_light, s_fs_light;
static VkDescriptorPool s_light_dpool;
static GpuLightVert *s_light_vcpu;            /* staged, three per lit triangle */
static GePixelLight *s_light_scpu;            /* staged lamp records */
static uint32_t s_nlight, s_nlights;          /* how many of each */
static unsigned long s_cnt_light_tris;        /* triangles lit for every pixel */

static TexEnt  s_tex[MAX_TEX];
static int     s_tex_n = 0;

/* CPU-store page index (#282). hook_vram_dirty used to run for every guest store into VRAM, and
 * comparing each store with every cache entry was the largest single host cost of titles whose
 * CPU writes VRAM. Two facts about 4 KiB pages of the canonical physical space SR_PHYS covers
 * let a store skip that scan:
 *   clean  no entry's source range (any level) touches the page. Entry ranges never change
 *          after tex_get creates the entry and eviction only removes ranges, so the bit stays
 *          true until a new entry covers the page; creating one clears exactly its pages.
 *   quiet  every entry touching the page is already invalid. Recorded with s_tex_valid_gen,
 *          which moves whenever an entry is created or becomes valid again, so a quiet page
 *          stays quiet only while no entry has been (re)validated anywhere.
 * A store wholly inside clean pages changes nothing. A store wholly inside quiet pages could
 * only re-invalidate invalid entries; it drops the state template, which a store overlapping
 * an invalid entry also does, so every later draw sees the same textures. */
#define TEX_CLEAN_PAGE_SHIFT 12u
#define TEX_CLEAN_PAGES (0x20000000u >> TEX_CLEAN_PAGE_SHIFT)
static uint64_t s_tex_clean[TEX_CLEAN_PAGES / 64u];
static uint32_t s_tex_quiet[TEX_CLEAN_PAGES];    /* s_tex_valid_gen when found quiet; 0 = unknown */
static uint32_t s_tex_valid_gen = 1;

/* CPU HLE calls may use any PSP address alias (KSEG mirrors for RAM or the mirrored
 * 0x04xxxxxx VRAM aperture); cache ranges are compared in one physical namespace. */
static uint32_t tex_canonical(uint32_t addr) {
    return sr_vram_cpu_aperture(addr) ? sr_vram_cpu_address(addr) : SR_PHYS(addr);
}

/* The 0x04200000 and 0x04600000 views of VRAM (address bit 21) read each offset elsewhere
 * (sr_vram_cpu_address, PSP-VRAM-MIRROR-001), changing only offset bits 5..9 and 13: the bytes
 * that `bytes` from VRAM offset `off` read through either view lie in the 16 KiB-aligned blocks
 * around them, [*lo, *lo + *len), clamped at the end of VRAM. */
static void vram_view_envelope(uint32_t off, uint32_t bytes, uint32_t *lo, uint32_t *len) {
    const uint64_t end = ((uint64_t)off + bytes + 0x3FFFu) & ~UINT64_C(0x3FFF);
    *lo = off & ~0x3FFFu;
    *len = (uint32_t)((end < 0x200000u ? end : 0x200000u) - *lo);
}

/* The canonical range a texture source at `addr` reads: through a reordering view, the
 * envelope of its plain offset, so a write to any byte the view reads overlaps it. */
static void tex_source_range(uint32_t addr, uint32_t bytes, uint64_t *lo, uint64_t *hi) {
    if (sr_vram_cpu_aperture(addr) && (SR_PHYS(addr) & 0x00200000u)) {
        uint32_t off, len;
        vram_view_envelope(SR_PHYS(addr) & 0x001FFFFFu, bytes, &off, &len);
        *lo = SR_VRAM_CPU_BASE + off;
        *hi = *lo + len;
        return;
    }
    *lo = tex_canonical(addr);
    *hi = *lo + bytes;
}

/* PSP-VRAM-MIRROR-001. A level can cross a 2 MiB view. In the reordered views
 * bit 13 swaps the two 8 KiB halves and the other changes stay within a page.
 * Keep whole 16 KiB blocks together and map each partial end a half at a time.
 * At most five ranges per level (two ends and a middle). */
static void tex_level_ranges(TexEnt *e, uint32_t addr, uint32_t bytes) {
    if (!sr_vram_cpu_aperture(addr)) {
        const int n = e->range_n++;
        tex_source_range(addr, bytes, &e->range_lo[n], &e->range_hi[n]);
        return;
    }
    addr = SR_PHYS(addr);
    const uint32_t tail = GEGPU_VRAM_BYTES - (addr & (GEGPU_VRAM_BYTES - 1u));
    if (bytes > SR_VRAM_CPU_END - addr || bytes >= tail + GEGPU_VRAM_BYTES) {
        addr = SR_VRAM_CPU_BASE;
        bytes = GEGPU_VRAM_BYTES;
    }
    while (bytes) {
        uint32_t len = GEGPU_VRAM_BYTES - (addr & (GEGPU_VRAM_BYTES - 1u));
        if (len > bytes) len = bytes;
        const int n = e->range_n++;
        const int reordered = (addr & 0x00200000u) != 0;
        if (reordered && ((addr & 0x3fffu) || len < 0x4000u)) {
            const uint32_t half = 0x2000u - (addr & 0x1fffu);
            if (len > half) len = half;
            e->range_lo[n] = tex_canonical(addr) & ~0xfffu;
            e->range_hi[n] = (tex_canonical(addr + len - 1u) | 0xfffu) + 1u;
        } else {
            if (reordered) len &= ~0x3fffu;
            tex_source_range(addr, len, &e->range_lo[n], &e->range_hi[n]);
        }
        addr += len;
        bytes -= len;
    }
}

static void tex_ent_set_ranges(TexEnt *e) {
    e->range_n = 0;
    tex_level_ranges(e, e->addr, e->bytes);
    for (uint32_t l = 0; l < e->mip.max_level && l < 7u; l++)
        tex_level_ranges(e, e->mip.addr[l], e->mip_bytes[l]);
}

static int tex_ent_overlaps(const TexEnt *e, uint64_t a0, uint64_t a1) {
    for (int i = 0; i < e->range_n; i++)
        if (a0 < e->range_hi[i] && e->range_lo[i] < a1) return 1;
    return 0;
}

/* Whether every page of [p0, p1] is known to hold no cached texture. */
static int tex_clean_pages(uint64_t p0, uint64_t p1) {
    for (uint64_t p = p0; p <= p1; p++) {
        uint64_t word = s_tex_clean[p >> 6];
        if ((p & 63u) == 0 && p + 63u <= p1) {
            if (word != UINT64_MAX) return 0;
            p += 63u;
            continue;
        }
        if (!(word & (UINT64_C(1) << (p & 63u)))) return 0;
    }
    return 1;
}

static void tex_clean_set(uint64_t p0, uint64_t p1, int clean) {
    for (uint64_t p = p0; p <= p1 && p < TEX_CLEAN_PAGES; p++) {
        if (clean) s_tex_clean[p >> 6] |= UINT64_C(1) << (p & 63u);
        else s_tex_clean[p >> 6] &= ~(UINT64_C(1) << (p & 63u));
    }
}

static int tex_quiet_pages(uint64_t p0, uint64_t p1) {
    for (uint64_t p = p0; p <= p1; p++)
        if (s_tex_quiet[p] != s_tex_valid_gen) return 0;
    return 1;
}

#ifdef SR_GPU_COHERENCE_SELFTEST
/* What the index said of the pages [p0, p1] (clean, else quiet) against every entry. */
static void tex_pages_check(uint64_t p0, uint64_t p1, int clean) {
    for (int i = 0; i < s_tex_n; i++) {
        const TexEnt *e = &s_tex[i];
        if (!(clean || e->content_valid) ||
            !tex_ent_overlaps(e, p0 << TEX_CLEAN_PAGE_SHIFT, (p1 + 1u) << TEX_CLEAN_PAGE_SHIFT)) continue;
        fprintf(stderr, "gpu coherence selftest: FAIL a CPU store: the texture index calls pages 0x%05llx to 0x%05llx "
                "%s, texture 0x%08x reads them\n", (unsigned long long)p0, (unsigned long long)p1,
                clean ? "clean" : "quiet", e->addr);
        exit(EXIT_FAILURE);
    }
}
#else
#define tex_pages_check(p0, p1, clean) ((void)0)
#endif

/* An entry became valid (created, revalidated or re-uploaded): no page is known quiet. */
static void tex_note_valid(void) {
    if (++s_tex_valid_gen == 0u) {          /* wrapped: no stale mark may match again */
        memset(s_tex_quiet, 0, sizeof(s_tex_quiet));
        s_tex_valid_gen = 1u;
    }
}

/* A new entry: its pages may hold a cached texture from now on. */
static void tex_clean_forget(const TexEnt *e) {
    for (int i = 0; i < e->range_n; i++)
        if (e->range_hi[i] > e->range_lo[i])
            tex_clean_set(e->range_lo[i] >> TEX_CLEAN_PAGE_SHIFT,
                          (e->range_hi[i] - 1u) >> TEX_CLEAN_PAGE_SHIFT, 0);
}
static VkImage s_white; static VkDeviceMemory s_white_mem;
static VkImageView s_white_view, s_white_words; static VkSampler s_white_smp;
static VkDescriptorSet s_white_set;

/* snapshot copy of a target for self-sampling (feedback) draws and the shader-blend dst read */
static VkImage s_snapimg; static VkDeviceMemory s_snapimg_mem;
static VkImageView s_snap_view; static VkImageLayout s_snap_layout;
static VkSampler s_smp[TEX_FILTER_VARIANTS]; /* shared clamp samplers indexed by TFLT pair */
static VkDescriptorSet s_snap_set[TEX_FILTER_VARIANTS];
/* Set 2 of every pipeline: the destination snapshot psp.frag's shader blend and stencil read
 * (u_dst). s_dst_set holds s_snapimg; the twin's pass binds s_tdst_set. */
static VkDescriptorSetLayout s_dst_dlayout;
static VkDescriptorSet s_dst_set, s_tdst_set;

/* ---- the host twin (Enhanced: 32-bit colour, #2050) ----------------------------------------
 * With the twin on (Ace Mode only), each render target and depth buffer has a host-only twin at
 * s_tscale (the user's render scale, which the authentic images keep too, times the supersampling
 * factor s_ssaa, 1 without it), and every write to the authentic image also reaches
 * its twin: each render op is recorded a second time into the twin at the twin's scale; each
 * upload from guest VRAM, CPU-write patch and depth upload reaches it as a nearest-filtered blit
 * of the rectangle the authentic image took (exact pixel replication); a block transfer is
 * repeated between the twins; each destination-snapshot copy has a twin snapshot copy of the
 * same guest rectangle, and the twin's pass of an interlock op (#2109), which takes no copy, loads
 * and stores the twin itself. The twin's pass differs only in its scale and picture options
 * (s_twin_color: no dither and no 16-bit colour snap), and it samples twins: a draw that samples
 * a render target or the snapshot samples that target's twin or the twin snapshot. The
 * presenter shows the twin when it is in step (wgen == tgen). Nothing reads a twin back: guest
 * VRAM, readbacks, block transfers into RAM, captures of guest memory and every GE decision come
 * from the authentic image exactly as in a twin-off run at the same scale. If any twin cannot be
 * allocated, the twin goes off for the rest of the run (twin_off_for_run): every twin is freed
 * and the run continues exactly as a twin-off run. With the twin off nothing here is allocated or
 * recorded. */
static int s_twin = 0;                     /* the run has twins (decided at init) */
static int s_twin_color = 0;               /* the twin's pass: no dither, no 16-bit colour snap */
static VkImage s_tsnapimg; static VkDeviceMemory s_tsnapimg_mem;
static VkImageView s_tsnap_view; static VkImageLayout s_tsnap_layout;
static VkDescriptorSet s_tsnap_set[TEX_FILTER_VARIANTS];
static VkDescriptorPool s_dpool_twin;      /* twin target sets, twin snapshot sets, s_tdst_set */
static const struct Target *s_tsnap_src = NULL;   /* the twin snapshot holds this twin... */
static uint32_t s_tsnap_seed = 0;          /* ...as of this seed of it */
static int s_twin_authentic_shown = 0;     /* SR_GPU_TWIN_CAPTURE=authentic: present img */
static unsigned long s_cnt_twin_ops = 0;   /* render ops recorded into a twin */
static unsigned long s_cnt_twin_copies = 0; /* uploads, patches and copies repeated on a twin */
/* Twins found behind their authentic image and re-seeded from it, and presents that showed the
 * authentic image because the twin was behind. Zero in a run where every write is mirrored. */
static unsigned long s_cnt_twin_reseed = 0;
static unsigned long s_cnt_twin_present_auth = 0;
static const char *s_twin_lag_cause = NULL;  /* the write that last left a twin behind */
static unsigned long s_cnt_twin_alloc_fail = 0;  /* twin allocations that failed (each turns it off) */
/* Supersampling's halving step at 4x (2 x the render scale), shared by every target's resolve,
 * and the resolves recorded. */
static VkImage s_ssmid; static VkDeviceMemory s_ssmid_mem; static VkImageLayout s_ssmid_layout;
static unsigned long s_cnt_ssaa_resolves = 0;
#ifdef SR_GPU_COHERENCE_SELFTEST
/* gegpu_selftest_ssaa_limits: the size check's GPU memory budget and largest image side, in
 * place of the device's (0 keeps the device's). */
static uint64_t s_ssaa_test_budget = 0;
static uint32_t s_ssaa_test_dim = 0;
/* gegpu_selftest_init_fail: gegpu_init fails at its last step that can fail. */
static int s_selftest_init_fail = 0;
static int s_selftest_pipeline_create_fail = 0;   /* fail the next pipeline creation */
static uint64_t s_selftest_pipeline_create_ns = 0;   /* not 0: how long the next creation took */
/* tex-make-fail, target-image-fail: this many of the next image memory allocations fail, as
 * vkAllocateMemory out of memory. */
static int s_selftest_alloc_fail = 0;
static int s_selftest_twin_refusal = 0;   /* 1: missing blit, 2: twin startup failure */
#endif
static int s_twin_unavailable = 0;         /* asked for and allowed, but this GPU refused it at init */
static int s_twin_from_key = 0;            /* the launch line asks for the twin (twin=on): its report names the outcome */
static NkTwinRefusal s_twin_refusal = NK_TWIN_REFUSAL_NONE;
static int s_twin_refusal_reported = 0;
#ifdef SR_GPU_COHERENCE_SELFTEST
static int s_twin_inject_fail = 0;         /* the selftest: fail the Nth twin allocation from now */
static int s_twin_inject_drain_fail = 0;   /* the selftest: twin_off_for_run's drain reports a failure */
#endif

static void gegpu_boot_event(const char *format, ...) {
    va_list args;
    va_start(args, format);
    nk_shared_boot_event_vwrite(stderr, sr_perf_now_ns(), format, args);
    va_end(args);
}

static void twin_refusal_emit(void) {
    const char *event = nk_twin_refusal_event(s_twin_refusal);
    if (!s_twin_from_key || s_twin_refusal_reported || !event) return;
    gegpu_boot_event("%s", event);
    s_twin_refusal_reported = 1;
}

/* Reported at once, whether or not this renderer then starts: every refusal site has already
 * marked the twin unavailable for the run (ace_feature_unavailable), so a software GE that
 * stands in after a failed start reads twin=off too and keeps native colour (#2150). Neither
 * the setting nor the requested launch line is rewritten. */
static void twin_refusal_record(NkTwinRefusal reason) {
    if (!s_twin_from_key || s_twin_refusal != NK_TWIN_REFUSAL_NONE) return;
    s_twin_refusal = reason;
    twin_refusal_emit();
}

/* SR_GPU_TWIN_COLOR: unset, empty, "0" or "off" is 0 (off); "1" is 1 (full colour); "native" is 2
 * (the twin with native colour). Any other value is -1: refused, and the twin stays off. */
static int twin_mode_parse(const char *v) {
    if (!v || !v[0] || strcmp(v, "0") == 0 || strcmp(v, "off") == 0) return 0;
    if (strcmp(v, "1") == 0) return 1;
    if (strcmp(v, "native") == 0) return 2;
    return -1;
}
static int twin_target_make(struct Target *t);
static int twin_depth_make(DepthEnt *d);
static void twin_note_write(uint64_t *wgen, uint64_t *tgen, int mirrored, const char *site);
static void twin_blit(VkImage src, VkImageLayout *src_layout, VkImage dst, VkImageLayout *dst_layout,
                      VkImageAspectFlags aspect, VkImageLayout rest, uint32_t n,
                      const VkOffset2D *off, const VkExtent2D *ext, int32_t k);
static int twin_seed_target(struct Target *t, int seeding);
static void ssaa_resolve(struct Target *t);
static int twin_seed_depth(DepthEnt *d, int seeding);
static void twin_depth_free(DepthEnt *d);
static VkDescriptorSet twin_dset(const Batch *b);
static void twin_pc(const Batch *b, PushPC *out);
static int twin_init(int color);
static void twin_release(void);
static Target *s_snap_src = NULL;          /* what the snapshot currently holds */
static uint64_t s_snap_srcgen = 0;

/* Deferred shader-blend snapshots. A shader-blend batch reads the destination snapshot only at
 * its own fragments (texelFetch(u_dst, gl_FragCoord.xy) in psp.frag), and every fragment a batch
 * writes or reads lies inside the box of its vertices clipped to its scissor (batch_rect).
 * s_snap_dirty is the union of the boxes of the render ops drawn into s_snap_src since its last
 * copy, valid while s_snap_src->render_gen == s_snap_dirty_gen: outside the box the snapshot
 * equals the target. A shader-blend batch whose box misses the box reads from the snapshot what
 * a fresh copy would hold, so submit_pending records a copy only when the boxes meet, when the
 * snapshot holds another target, or when the target changed by any other path (its render_gen
 * moved on without this bookkeeping). */
static SnapRect s_snap_dirty;
static uint64_t s_snap_dirty_gen;
static int s_snap_tracked;                 /* s_snap_dirty describes s_snap_src */

static PipeEnt *s_pipes = NULL;
static int s_pipe_n = 0, s_pipe_cap = 0;

static Target   s_tgts[MAX_TGT];
/* Kept out of Target so target creation and recycling do not clear it with tracking off. */
static uint64_t s_movie_coverage[MAX_TGT][FB_H][MOVIE_COVER_WORDS];
/* 1 for a target in s_tgts, 0 for a widescreen wing canvas's (WingEnt::t). Addresses compared as
 * integers: the two live in different arrays. */
static int target_in_slots(const Target *t) {
    uintptr_t a = (uintptr_t)t, lo = (uintptr_t)s_tgts, hi = (uintptr_t)(s_tgts + MAX_TGT);
    return a >= lo && a < hi;
}
static DepthEnt s_deps[MAX_DEP];
/* Which slots cover each 4 KiB page of VRAM (#4664): bit i a used slot of s_tgts, bit
 * VRAM_PAGE_DEP + i a used one of s_deps, whatever the state of its image. The hooks run for every CPU
 * access to VRAM and look only at the slots of the pages it touches, most often none. A slot's bytes
 * follow from its key alone, so vram_pages_update rebuilds the table wherever a slot is keyed, keyed
 * anew or cleared; the coherence selftest's build compares it with the slots in every hook call. */
#define VRAM_PAGE_SHIFT 12u
#define VRAM_PAGES (0x00200000u >> VRAM_PAGE_SHIFT)
#define VRAM_PAGE_DEP MAX_TGT
_Static_assert(MAX_TGT + MAX_DEP <= 32, "every slot has its bit in s_vram_page");
static uint32_t s_vram_page[VRAM_PAGES];
static uint32_t s_slots_used;              /* the bits of every used slot */
static Target  *s_cur = NULL;              /* target of the pending batches */
static uint64_t s_lru = 1;

static Batch    s_batch[MAX_BATCH];
static uint32_t s_nbatch = 0, s_nverts = 0;

/* Widescreen Fill's wing canvases (#1881, ge_shared.h ge_wide_*): one host-only colour and
 * depth image per display framebuffer, the size of a target. They are never in s_tgts or
 * s_deps, so no readback, upload, coherence or texture path reaches them. ge.c sends their
 * primitives through hook_wing_tri / hook_wing_sprite; those record into s_wbatch, which
 * submit_pending submits after the target's own batches, so every resource a pending batch
 * names is released at the same boundaries as before. */
#define MAX_WING 2
typedef struct {
    int used;
    uint32_t fb;                           /* ge.c's display framebuffer address */
    uint32_t epoch;                        /* ge_wide_epoch the contents belong to */
    uint64_t lru;
    Target t;                              /* t.dep = &dep; never in s_tgts */
    DepthEnt dep;                          /* never in s_deps */
} WingEnt;
static WingEnt  s_wings[MAX_WING];
static WingEnt *s_wing_dst = NULL;         /* set while a wing hook records a primitive */
static int      s_wing_x0, s_wing_x1;      /* its canvas columns, inclusive */
static Batch    s_wbatch[MAX_BATCH];
static WingEnt *s_wbatch_w[MAX_BATCH];
static uint32_t s_nwbatch = 0;
static unsigned long s_cnt_wing = 0, s_cnt_wing_drop = 0;

static int s_log = 0;
static int s_stats = 0;
static int s_fallback_stats = 0;
static int s_stats_texcache = 0;           /* SR_GPU_STATS=2: ge.c counts what the PSP's texture cache would hold */
static int s_tex_shadow_enabled = 1;
static size_t s_tex_shadow_bytes;
static unsigned long s_cnt_submit = 0, s_cnt_tri = 0, s_cnt_spr = 0, s_cnt_line = 0, s_cnt_point = 0;
static unsigned long long s_cnt_point_splits = 0;  /* points that opened a batch on a drawn pixel */
static unsigned long s_cnt_nonfinite = 0;
static uint64_t s_cnt_batches = 0, s_cnt_verts = 0;
unsigned long s_cnt_present_gpu = 0;

/* Public read-only accessor: number of GE list submissions since process start.
 * Unused by the recomp/runtime; kept available for downstream tools/diffing. */
unsigned long sr_submit_count(void) { return s_cnt_submit; }
static unsigned long s_cnt_present_cpu = 0, s_cnt_rtt = 0, s_cnt_rtt_direct = 0;
static unsigned long s_cnt_rtt_span = 0;     /* textures decoded for texels below a target's rows (#3311) */
static unsigned long s_cnt_span_bind = 0;    /* the same, put together from the targets' images on the GPU, */
static unsigned long s_cnt_span_copy = 0;    /* and the copies that took */
/* One count over every target image change and depth write, so a texture read whose address lies
 * in both a colour target and a depth buffer can tell which was written last (depth_containing). */
static uint64_t s_write_seq = 0;
static unsigned long s_cnt_readback = 0, s_cnt_upload = 0, s_cnt_dirty = 0;
static unsigned long s_cnt_snap = 0, s_cnt_texup = 0, s_cnt_xferblit = 0;
static unsigned long s_cnt_depth_commit = 0;   /* depth_readback_to_guest copies (rtt-1x-reads) */
/* What made a depth readback necessary (#3322). The access causes are also counted by the size of the
 * access; a CPU access is one outside a display list (sr_rt_phase). */
enum { DEPTH_RB_CPU_LOAD, DEPTH_RB_CPU_STORE, DEPTH_RB_GE_READ, DEPTH_RB_GE_WRITE, DEPTH_RB_ACCESSES,
       DEPTH_RB_EVICT = DEPTH_RB_ACCESSES,   /* its slot was taken */
       DEPTH_RB_FLUSH,                       /* a capture, or a selftest */
       DEPTH_RB_REST,                        /* the rest of one an access began (depth_finish_partial) */
       DEPTH_RB_FALLBACK,                    /* ge.c draws the next primitive (depth_to_cpu) */
       DEPTH_RB_CAUSES };
#define DEPTH_RB_SIZES 4                       /* to 4 bytes, to 64, to 1024, more */
static unsigned long s_cnt_depth_rb[DEPTH_RB_CAUSES];
static unsigned long s_cnt_depth_rb_size[DEPTH_RB_ACCESSES][DEPTH_RB_SIZES];
static unsigned long long s_cnt_depth_rb_bytes = 0;   /* copied out of the images */
static unsigned long s_cnt_depth_draws = 0;    /* render ops that wrote depth */
static unsigned long s_cnt_target_made = 0;    /* target images made (target_color_acquire) */
/* Of s_cnt_upload, the byte-span patches (target_patch_vram_dirty): a CPU write's, or another
 * target's write-back that a target takes (target_write_back_reaches_others). The rest are seeds. */
static unsigned long s_cnt_patch = 0;
static unsigned long s_cnt_target_rekeyed = 0; /* targets that took another stride or format in place */
static unsigned long s_cnt_target_evicted = 0; /* targets whose slot another address took in place */
static unsigned long s_cnt_tex_evict_failed = 0;   /* lookups a full cache could not evict for */
static unsigned long s_cnt_target_kept = 0;        /* targets kept: their GPU pixels could not be written back */
static unsigned long s_cnt_fallback_refused = 0;   /* software fallbacks the GPU's pixels could not be handed to */
static unsigned long s_cnt_target_failed = 0;      /* primitives handed to ge.c because begin_target failed */
/* Images that could not be made (make_image_quiet): every try, counted for the exit line (#3783).
 * Each primitive at a render target or depth surface without an image tries again, so each of
 * those is said once, by its VRAM offset (target_image_failed), and any other image's failure
 * once. */
static unsigned long s_cnt_image_failed = 0;
#define IMAGE_FAILED_SAID 32
static uint32_t s_image_failed_said[IMAGE_FAILED_SAID];   /* surfaces said: depth << 24 | VRAM offset */
static int s_image_failed_said_n = 0;
static int s_image_failed_said_other = 0;                 /* an image of another kind was said */
/* A render target or depth surface whose image could not be made for want of memory since
 * gegpu_init (#3783): the window then says so once (gui.c, the memory notice). Set on the GE's
 * thread, read on the presenter's; gegpu_release clears it. */
static atomic_int s_target_memory_failed;
/* Primitives handed to ge.c because their scissor reaches past the rows a target near the end of
 * VRAM holds (target_rows_cover_scissor): a choice, not a failure, so counted apart. */
static unsigned long s_cnt_past_vram_end = 0;
static int s_begin_past_vram_end;                  /* the last begin_target refused for that reason */
/* Movie pictures (#2111): texture uploads that were one, and presents handed to the movie
 * upscaler because a drawn (tex) or decoded-into (target) picture covered the frame. */
static unsigned long s_cnt_movie_tex, s_cnt_movie_present_tex, s_cnt_movie_present_target;
static unsigned long s_cnt_movie_present_ge;   /* presents while a note was held that stayed GE frames */
static uint64_t s_cnt_tex_invalidations = 0;
static int s_tmpl_ok;   /* the cached state template (state_get) is current; defined below */

/* A readback wrote guest VRAM [a0, a1) (canonical addresses) without hook_vram_dirty: mark every
 * cached texture that reads those bytes stale, as a notified write does. A source with a content
 * hash then revalidates against its shadow; one without (read through a reordering VRAM view, or
 * a mip level without a host pointer) decodes again. The state template may carry such a
 * texture's descriptor, so it goes too. */
static void tex_invalidate_span(uint64_t a0, uint64_t a1) {
    for (int i = 0; i < s_tex_n; i++) {
        TexEnt *e = &s_tex[i];
        if (e->content_valid && tex_ent_overlaps(e, a0, a1)) {
            s_cnt_tex_invalidations++;
            e->content_valid = 0;
            s_tmpl_ok = 0;
        }
    }
}
static uint64_t s_cnt_tex_clean_skips = 0;   /* CPU stores that skipped the texture scan (#282): */
static uint64_t s_cnt_tex_quiet_skips = 0;   /* clean pages, and quiet pages */
static uint64_t s_cnt_word_clean, s_cnt_word_quiet;   /* VRAM words that skipped both hooks */
static uint64_t s_cnt_shadow_checks = 0, s_cnt_shadow_hits = 0, s_cnt_shadow_misses = 0;
static uint64_t s_cnt_shadow_bytes = 0, s_cnt_shadow_avoided = 0, s_cnt_shadow_required = 0;
static GeGpuReplayStats s_replay_stats;
static GeGpuCpuProfileStats s_cpu_profile_stats;
static int s_cpu_profile;
static int s_cpu_profile_hook_depth;

/* A halving chain fits in 1 + 1/4 + 1/16 + ... times the largest level. */
static uint32_t s_texscratch[512 * 512 * 4 / 3];
static uint32_t s_pxscratch[FB_W * FB_H];
/* One guest row at device width (each pixel repeated s_scale times), in cached memory. The
 * s_scale device rows of an upload are each copied from here. The upload ring is TRANSFER_SRC
 * memory without HOST_CACHED (gegpu_pick_host_mem_type), write-combined on common GPUs, where
 * every CPU read goes to memory: copying each replicated row from the first row of its cell
 * in the mapped buffer was about half of a 2x frame's CPU time in a measured title (#1296). */
static uint32_t s_pxwide[FB_W * MAX_SCALE];
static uint16_t s_zwide[FB_W * MAX_SCALE];
static float s_zwidef[FB_W * MAX_SCALE];     /* the same for a D32 depth upload (s_depth32) */

/* A 16-bit depth step as the D32 attachment holds it: the value a draw at that step stores
   (psp.vert, psp_tnl.vert: z * (1.0 / 65535.0), correctly rounded in float). */
static float depth_unorm(uint16_t z) { return (float)z * (float)(1.0 / 65535.0); }

/* Texel i of a depth readback (cmd_copy_readback at DEPTH_BPP) as the PSP's 16 bits: the D16
   texel itself, or the D32 value rounded to the nearest step, as the D16 attachment rounds. */
static uint16_t depth_texel(const void *map, size_t i) {
    if (!s_depth32) return ((const uint16_t *)map)[i];
    float v;
    memcpy(&v, (const uint8_t *)map + i * 4u, sizeof v);
    if (!(v > 0.0f)) return 0u;              /* NaN included */
    if (v >= 1.0f) return 65535u;
    return (uint16_t)(v * 65535.0f + 0.5f);
}

/* Whether a Vulkan call failed. A lost device (#5857) is reported to the presenter, whose restart
 * ends in gegpu_shutdown and gegpu_init; until then nothing more is recorded, submitted or read
 * back (sdl3vk_device_lost), and nothing on the device counts as in use. */
static int ge_vk_failed(VkResult vr, const char *call) {
    if (vr == VK_ERROR_DEVICE_LOST) sdl3vk_device_lost_at(call);
    return vr != VK_SUCCESS;
}

#define VKC_AS(call, expr) do { VkResult vr_ = (expr); if (ge_vk_failed(vr_, "the GE's " call)) { \
    fprintf(stderr, "gegpu: %s failed: %d\n", call, (int)vr_); return 0; } } while (0)
#define VKC(expr) VKC_AS(#expr, expr)

/* The coherence selftest's device-lost cell: the next call at `at` is not made and reports a lost
 * device. GE_VK is the call itself in every other build. */
enum { LOSE_NOWHERE, LOSE_SUBMIT, LOSE_SLOT_WAIT, LOSE_DRAIN_WAIT, LOSE_PRESENT_SUBMIT,
       LOSE_READBACK_WAIT, LOSE_READBACK_POLL, LOSE_IMAGE_MEMORY };
#ifdef SR_GPU_COHERENCE_SELFTEST
static int s_selftest_lose = LOSE_NOWHERE, s_selftest_skip_submits;
static int selftest_loses(int at) {
    if (s_selftest_lose != at) return 0;
    if (at == LOSE_SUBMIT && s_selftest_skip_submits > 0) {
        s_selftest_skip_submits--;
        return 0;
    }
    s_selftest_lose = LOSE_NOWHERE;
    sdl3vk_device_lost_made_up();
    return 1;
}
#define GE_VK(at, expr) (selftest_loses(at) ? VK_ERROR_DEVICE_LOST : (expr))
/* A readback that must be waited for is one still running when it is looked at. */
#define READBACK_STATUS(fence) (s_selftest_lose == LOSE_READBACK_WAIT ? VK_NOT_READY \
                                                                      : vkGetFenceStatus(s_dev, (fence)))
#else
#define GE_VK(at, expr) (expr)
#define READBACK_STATUS(fence) vkGetFenceStatus(s_dev, (fence))
#endif

static inline uint64_t cpu_profile_now(void) {
    return s_cpu_profile ? SDL_GetTicksNS() : 0;
}

static inline void cpu_profile_add(GeGpuCpuPhase phase, uint64_t started) {
    if (!s_cpu_profile) return;
    uint64_t elapsed = SDL_GetTicksNS() - started;
    s_cpu_profile_stats.phase[phase].calls++;
    s_cpu_profile_stats.phase[phase].ns += elapsed;
    if (s_cpu_profile_hook_depth > 0) {
        s_cpu_profile_stats.hook_phase[phase].calls++;
        s_cpu_profile_stats.hook_phase[phase].ns += elapsed;
    }
}

static inline void cpu_profile_add_elapsed(GeGpuCpuPhase phase, uint64_t elapsed) {
    if (!s_cpu_profile) return;
    s_cpu_profile_stats.phase[phase].ns += elapsed;
    if (s_cpu_profile_hook_depth > 0)
        s_cpu_profile_stats.hook_phase[phase].ns += elapsed;
}

static inline void cpu_profile_hook_enter(void) {
    if (!s_cpu_profile) return;
    s_cpu_profile_hook_depth++;
    s_cpu_profile_stats.hook_calls++;
}

static inline int cpu_profile_hook_leave(int result) {
    if (s_cpu_profile) s_cpu_profile_hook_depth--;
    return result;
}

static inline void cpu_profile_vertex_done(uint64_t started, uint32_t vertices) {
    if (!s_cpu_profile) return;
    cpu_profile_add(GEGPU_CPU_VERTEX_PREP, started);
    s_cpu_profile_stats.vertex_bytes += (uint64_t)vertices * sizeof(GpuVert);
}

/* ---- small helpers -------------------------------------------------------------------- */

/* PSP VRAM is 2 MiB at 0x04000000, mirrored across the whole 0x04xxxxxx window.  The
 * 20-bit fold in vram_off() reproduces the hardware mirror — it must only ever be
 * applied to addresses is_vram() accepts.  GE color buffers can also legally live in
 * main RAM (render-to-RAM, #3286). A target's key (Target.fba) keeps the two apart: a VRAM
 * target's is its offset from the start of VRAM, below 2 MiB, and a RAM target's its physical
 * address, 0x08000000 and up, so every span comparison between targets works on either. An address
 * in neither (the scratchpad, whose offsets would read as VRAM's) gets a key past main RAM, where no
 * target lies. */
static inline int is_vram(uint32_t addr) { return (addr & 0x0F000000u) == 0x04000000u; }
static inline uint32_t vram_off(uint32_t addr) { return addr & 0x001FFFFFu; }
static inline uint32_t tgt_key(uint32_t addr) {
    if (is_vram(addr)) return vram_off(addr);
    const uint32_t phys = addr & 0x0FFFFFFFu;
    return phys >= SR_RAM_BASE ? phys : 0x10000000u | phys;
}
static inline int key_is_ram(uint32_t key) { return key >= GEGPU_VRAM_BYTES; }
static inline uint32_t key_addr(uint32_t key) { return key_is_ram(key) ? key : 0x04000000u | key; }

static uint32_t find_mem(uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(s_pdev, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want)
            return i;
    return UINT32_MAX;
}

/* Host-mapped buffers must be HOST_VISIBLE and HOST_COHERENT: nothing here flushes or
 * invalidates mapped ranges. A buffer the GPU copies into for the CPU to read (a readback)
 * also prefers HOST_CACHED. The first visible+coherent type is usually uncached
 * write-combined memory, where every CPU read goes to memory: on an RTX 3080 that made the
 * per-frame framebuffer readback the largest single CPU cost of a measured title (#1296).
 * Without a cached+coherent type the plain visible+coherent choice is kept. */
uint32_t gegpu_pick_host_mem_type(const uint32_t *type_flags, uint32_t type_count,
                                  uint32_t allowed_bits, int cpu_reads) {
    const uint32_t visible = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    const uint32_t cached = visible | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    uint32_t fallback = UINT32_MAX;
    for (uint32_t i = 0; i < type_count && i < 32u; i++) {
        if (!(allowed_bits & (1u << i))) continue;
        if (cpu_reads && (type_flags[i] & cached) == cached) return i;
        if ((type_flags[i] & visible) == visible && fallback == UINT32_MAX) {
            if (!cpu_reads) return i;
            fallback = i;
        }
    }
    return fallback;
}

static int make_buffer(VkDeviceSize size, VkBufferUsageFlags usage, VkBuffer *buf,
                       VkDeviceMemory *mem, void **map) {
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bci.size = size; bci.usage = usage;
    VkBuffer made;   /* a failed vkCreateBuffer's output is undefined: *buf is set only after success */
    VKC(vkCreateBuffer(s_dev, &bci, NULL, &made));
    *buf = made;
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(s_dev, *buf, &mr);
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    mai.allocationSize = mr.size;
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(s_pdev, &mp);
    uint32_t type_flags[VK_MAX_MEMORY_TYPES];
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) type_flags[i] = mp.memoryTypes[i].propertyFlags;
    mai.memoryTypeIndex = gegpu_pick_host_mem_type(type_flags, mp.memoryTypeCount,
        mr.memoryTypeBits, (usage & VK_BUFFER_USAGE_TRANSFER_DST_BIT) != 0);
    /* A failure after the buffer is made frees what was made, and leaves no handle behind (a
     * failed vkAllocateMemory's output is undefined, so it is never freed). */
    VkResult vr = vkAllocateMemory(s_dev, &mai, NULL, mem);
    const int allocated = vr == VK_SUCCESS;
    if (vr == VK_SUCCESS) vr = vkBindBufferMemory(s_dev, *buf, *mem, 0);
    if (vr == VK_SUCCESS && map) vr = vkMapMemory(s_dev, *mem, 0, VK_WHOLE_SIZE, 0, map);
    if (ge_vk_failed(vr, "a GE buffer's memory")) {
        fprintf(stderr, "gegpu: a buffer's memory could not be allocated, bound or mapped: %d\n", (int)vr);
        if (allocated) vkFreeMemory(s_dev, *mem, NULL);
        vkDestroyBuffer(s_dev, *buf, NULL);
        *buf = VK_NULL_HANDLE;
        *mem = VK_NULL_HANDLE;
        if (map) *map = NULL;
        return 0;
    }
    return 1;
}

/* Why make_image_quiet failed: the call that failed and its result. */
typedef struct { const char *call; VkResult vr; } ImageFail;

/* Can psp.frag read the image's texels as 32-bit words too (u_words)? One that is only uploaded and sampled: a texture. A render
 * target can't, because a second format costs some GPUs its colour compression. */
static int image_has_words(VkFormat fmt, VkImageUsageFlags usage) {
    return fmt == VK_FORMAT_R8G8B8A8_UNORM && usage == (VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
}

/* An image with memory of its own, bound. A failure frees what was made, leaves no handle behind
 * (a failed vkAllocateMemory's output is undefined, so it is never freed) and says nothing: its
 * caller says it from `fail` (make_image_levels, target_image_failed) and counts it. */
static int make_image_quiet(uint32_t w, uint32_t h, uint32_t levels, VkFormat fmt, VkImageUsageFlags usage,
                            VkImage *img, VkDeviceMemory *mem, ImageFail *fail) {
    VkImageCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    ici.imageType = VK_IMAGE_TYPE_2D; ici.format = fmt;
    ici.extent.width = w; ici.extent.height = h; ici.extent.depth = 1;
    ici.mipLevels = levels; ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT; ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = usage; ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (image_has_words(fmt, usage)) ici.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    const int too_large = w > s_image_limit || h > s_image_limit;
    const VkResult vr_create = too_large ? VK_ERROR_FORMAT_NOT_SUPPORTED : vkCreateImage(s_dev, &ici, NULL, img);
    if (vr_create != VK_SUCCESS) {
        *img = VK_NULL_HANDLE;
        *mem = VK_NULL_HANDLE;
        fail->call = too_large ? "maxImageDimension2D" : "vkCreateImage";
        fail->vr = vr_create;
        return 0;
    }
    VkMemoryRequirements mr; vkGetImageMemoryRequirements(s_dev, *img, &mr);
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = find_mem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
#ifdef SR_GPU_COHERENCE_SELFTEST
    const VkResult vr_alloc = s_selftest_alloc_fail > 0 ? (s_selftest_alloc_fail--, VK_ERROR_OUT_OF_DEVICE_MEMORY)
                            : GE_VK(LOSE_IMAGE_MEMORY, vkAllocateMemory(s_dev, &mai, NULL, mem));
#else
    const VkResult vr_alloc = vkAllocateMemory(s_dev, &mai, NULL, mem);
#endif
    VkResult vr = vr_alloc;
    if (vr == VK_SUCCESS) vr = vkBindImageMemory(s_dev, *img, *mem, 0);
    if (ge_vk_failed(vr, "a GE image's memory")) {
        fail->call = vr_alloc != VK_SUCCESS ? "vkAllocateMemory" : "vkBindImageMemory";
        fail->vr = vr;
        if (vr_alloc == VK_SUCCESS) vkFreeMemory(s_dev, *mem, NULL);
        vkDestroyImage(s_dev, *img, NULL);
        *img = VK_NULL_HANDLE;
        *mem = VK_NULL_HANDLE;
        return 0;
    }
    return 1;
}

/* Any image but a render target's or a depth surface's (target_image_failed): its first failure
 * is said, and every one is counted for the exit line (failures_line). */
static int make_image_levels(uint32_t w, uint32_t h, uint32_t levels, VkFormat fmt,
                             VkImageUsageFlags usage, VkImage *img, VkDeviceMemory *mem) {
    ImageFail fail;
    if (make_image_quiet(w, h, levels, fmt, usage, img, mem, &fail)) return 1;
    s_cnt_image_failed++;
    if (!s_image_failed_said_other) {
        s_image_failed_said_other = 1;
        fprintf(stderr, "gegpu: an image could not be made (%ux%u): %s failed: %d (later failures are "
                "counted)\n", w, h, fail.call, (int)fail.vr);
    }
    return 0;
}

/* The image of the render target (`depth` 0) or depth surface (`depth` 1) at VRAM offset `off`
 * could not be made. Every primitive drawn at it tries again, up to twice (state_get, then its
 * hook), each time it is handed to ge.c (target_failed_fallback): so each surface is said once,
 * and every try is counted for the exit line. Past IMAGE_FAILED_SAID surfaces, new ones are
 * counted only. */
static void target_image_failed(int depth, uint32_t off, const ImageFail *fail) {
    s_cnt_image_failed++;
    if (fail->vr == VK_ERROR_OUT_OF_DEVICE_MEMORY || fail->vr == VK_ERROR_OUT_OF_HOST_MEMORY)
        atomic_store_explicit(&s_target_memory_failed, 1, memory_order_release);
    const uint32_t key = (depth ? 1u << 24 : 0u) | off;
    for (int i = 0; i < s_image_failed_said_n; i++)
        if (s_image_failed_said[i] == key) return;
    if (s_image_failed_said_n == IMAGE_FAILED_SAID) return;
    s_image_failed_said[s_image_failed_said_n++] = key;
    fprintf(stderr, "gegpu: the %s at VRAM offset 0x%06x has no %ux%u image: %s failed: %d (later tries for it "
            "are counted)\n", depth ? "depth surface" : "render target", off, SCL_W, SCL_H, fail->call,
            (int)fail->vr);
}

static int make_image(uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage,
                      VkImage *img, VkDeviceMemory *mem) {
    return make_image_levels(w, h, 1u, fmt, usage, img, mem);
}

static int make_view_levels(VkImage img, VkFormat fmt, VkImageAspectFlags aspect,
                            uint32_t levels, VkImageView *view) {
    VkImageViewCreateInfo vci = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vci.image = img; vci.viewType = VK_IMAGE_VIEW_TYPE_2D; vci.format = fmt;
    vci.subresourceRange.aspectMask = aspect;
    vci.subresourceRange.levelCount = levels; vci.subresourceRange.layerCount = 1;
    VKC(vkCreateImageView(s_dev, &vci, NULL, view));
    return 1;
}

static int make_view(VkImage img, VkFormat fmt, VkImageAspectFlags aspect, VkImageView *view) {
    return make_view_levels(img, fmt, aspect, 1u, view);
}

/* Transition an image whose layout we track to `want` (full barrier; correctness over
 * fine-grained sync — these happen a handful of times per frame). Every mip level moves
 * together: a texture's chain (#1373) is uploaded and sampled as a whole. */
static void to_layout(VkCommandBuffer cmd, VkImage img, VkImageAspectFlags aspect,
                      VkImageLayout *cur, VkImageLayout want) {
    if (*cur == want) return;
    VkImageMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    mb.oldLayout = *cur; mb.newLayout = want;
    mb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    mb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    mb.image = img;
    mb.subresourceRange.aspectMask = aspect;
    mb.subresourceRange.levelCount = VK_REMAINING_MIP_LEVELS;
    mb.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         0, 0, NULL, 0, NULL, 1, &mb);
    *cur = want;
}

/* SR_GPU_SNAPBAR_MUTANT (gpu-coherence-selftest-snapbar-mutants only; never in a product build)
 * breaks one property of the snapshot-copy barriers that the submit-batch case checks:
 * 1 records one barrier command per image (the stream before the pair), 2 leaves the target
 * SHADER_READ_ONLY after a copy op instead of as the next pass's attachment, 3 drops the write
 * from the barriers' destination access. */
#ifndef SR_GPU_SNAPBAR_MUTANT
#define SR_GPU_SNAPBAR_MUTANT 0
#endif

/* SR_GPU_DSTREAD_MUTANT (gpu-dst-read-mutants only; never in a product build) breaks one property
 * of the interlock path (#2109): 1 merges every channel from the loaded destination (the store has
 * no effect), 2 swaps the source and destination blend factors of the RMW batches, 3 lets every
 * batch the rmwzfb rule names test depth early (rmw_shader_depth says no), 4 gives every colour
 * target STORAGE_BIT on the snapshot path too, 5 turns the depth test of the RMW pipelines off, 6
 * drops the rmwzfb rule's color-test line, 7 rmw_refuses's own-target line, 8 keeps every op of a
 * run with the host twin on the snapshot path, 9 records the twin's pass of an interlock op as one
 * fixed-function pass that reads the twin snapshot, 11 drops the rmwzfb rule's depth-range line,
 * 12 its stencil-fail line, 13 makes the shader's depth test always pass in a shader-depth run, and
 * 14 skips that run's copy of its depth back to the depth image, 15 restores the rule before
 * shader-owned depth: an op holding such a batch keeps the snapshot path (the failing-before state),
 * 16 copies the twin's pass of a shader-depth run back into the image's depth instead of the twin's,
 * and 17 lets a shader-depth run write depth for a batch whose depth writes are off. */
#ifndef SR_GPU_DSTREAD_MUTANT
#define SR_GPU_DSTREAD_MUTANT 0
#endif

/* SR_GPU_STENCIL_ONCE_MUTANT (gpu-stencil-once-mutants only; never in a product build) breaks one
 * property of the write-once stencil batch: 1 draws it first to last, as any other batch; 2 calls
 * every stencil state whose stencil-fail op is KEEP write-once; 3 calls a write-once state one
 * whatever its depth test and depth writes. */
#ifndef SR_GPU_STENCIL_ONCE_MUTANT
#define SR_GPU_STENCIL_ONCE_MUTANT 0
#endif

/* Selftest-only mutants of the GPU logic operation (#3285; mk/selftests.mk gpu-logic-op-mutants),
 * each killed by the logic-op case: 1 lets the primitives of a logic-op batch share it where they
 * meet on the snapshot path, so the second reads the destination from before the first; 2 keeps
 * the fixed-function blend for a blended logic-op state where it maps, so the blend runs after the
 * shader's logic op; 3 hands psp.frag the operation with its lowest bit flipped; 4 runs the logic op
 * in clear mode, which ge.c does not; 5 leaves a logic-op state out of batch_reads_dst, so its
 * batch reads a destination copy that does not hold what was drawn before it; 6 sends no logic-op
 * state that takes stencil passes or a depth-blind pair to ge.c; 7 leaves the logic op out of the
 * built-state template's key (StateSnap), so a state that differs only in it reuses the last one. */
#ifndef SR_GPU_LOGIC_MUTANT
#define SR_GPU_LOGIC_MUTANT 0
#endif

#ifdef SR_GPU_COHERENCE_SELFTEST
/* What snapshot copies left behind, read by the coherence selftest's submit-batch case: image
 * barriers weaker than to_layout's (source access, destination access, stages, mip range), copy
 * ops that did not leave the target as the next render op's colour attachment and the snapshot
 * samplable, and copies (the twin's included) of a region narrower than the image (#3552). */
typedef struct {
    unsigned long long image_barriers, weak_barriers;
    unsigned long long op_copies, op_target_not_attachment, op_snapshot_not_sampled;
    unsigned long long part_row_copies;
} SnapbarProbe;
static SnapbarProbe s_snapbar_probe;
#endif

/* to_layout for two colour images in one barrier command: each image whose tracked layout differs
 * from its target gets the barrier to_layout would record, with the same masks and stages, so the
 * pair orders exactly as two to_layout calls do. */
static int to_layout_pair(VkCommandBuffer cmd, VkImage a, VkImageLayout *acur, VkImageLayout awant,
                          VkImage b, VkImageLayout *bcur, VkImageLayout bwant) {
    const VkPipelineStageFlags src_stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    const VkPipelineStageFlags dst_stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkImageMemoryBarrier mb[2];
    uint32_t n = 0;
    VkImage img[2] = { a, b };
    VkImageLayout *cur[2] = { acur, bcur };
    const VkImageLayout want[2] = { awant, bwant };
    for (int i = 0; i < 2; i++) {
        if (*cur[i] == want[i]) continue;
        VkImageMemoryBarrier m = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        m.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
#if SR_GPU_SNAPBAR_MUTANT == 3
        m.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
#else
        m.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
#endif
        m.oldLayout = *cur[i]; m.newLayout = want[i];
        m.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        m.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        m.image = img[i];
        m.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        m.subresourceRange.levelCount = VK_REMAINING_MIP_LEVELS;
        m.subresourceRange.layerCount = 1;
        mb[n++] = m;
        *cur[i] = want[i];
    }
    if (!n) return 0;
#ifdef SR_GPU_COHERENCE_SELFTEST
    const VkAccessFlags rw = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    for (uint32_t i = 0; i < n; i++) {
        s_snapbar_probe.image_barriers++;
        if (!(mb[i].srcAccessMask & VK_ACCESS_MEMORY_WRITE_BIT) || (mb[i].dstAccessMask & rw) != rw ||
            src_stage != VK_PIPELINE_STAGE_ALL_COMMANDS_BIT || dst_stage != VK_PIPELINE_STAGE_ALL_COMMANDS_BIT ||
            mb[i].subresourceRange.levelCount != VK_REMAINING_MIP_LEVELS)
            s_snapbar_probe.weak_barriers++;
    }
#endif
#if SR_GPU_SNAPBAR_MUTANT == 1
    for (uint32_t i = 0; i < n; i++)
        vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, NULL, 0, NULL, 1, &mb[i]);
    return (int)n;
#else
    vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, NULL, 0, NULL, n, mb);
    return 1;                       /* barrier commands recorded */
#endif
}

static int cmd_batch_flush(void);
static int cmd_submit_wait(SrPerfGeReason reason);

static GeGpuReplayBoundaryKind boundary_for_reason(SrPerfGeReason reason) {
    switch (reason) {
        case SR_PERF_GE_RENDER_BATCH:
        case SR_PERF_GE_SNAPSHOT_COPY:
        case SR_PERF_GE_MIXED_DRAIN:
            return GEGPU_BOUNDARY_RENDER_SNAPSHOT;
        case SR_PERF_GE_TEXTURE_UPLOAD: return GEGPU_BOUNDARY_TEXTURE_UPLOAD;
        case SR_PERF_GE_TARGET_UPLOAD: return GEGPU_BOUNDARY_TARGET_UPLOAD;
        case SR_PERF_GE_DEPTH_UPLOAD: return GEGPU_BOUNDARY_DEPTH_UPLOAD;
        case SR_PERF_GE_DEPTH_READBACK:
        case SR_PERF_GE_TARGET_READBACK_TRANSITION:
            return GEGPU_BOUNDARY_READBACK;
        default: return GEGPU_BOUNDARY_OTHER;
    }
}

static void replay_note_submit(SrPerfGeReason reason, uint64_t elapsed) {
    GeGpuReplayBoundaryStats *b = &s_replay_stats.boundary[boundary_for_reason(reason)];
    b->submits++;
    b->submit_ns += elapsed;
    s_replay_stats.queue_submits++;
    if (s_cpu_profile_hook_depth > 0) s_cpu_profile_stats.hook_submit_ns += elapsed;
}

static void replay_note_wait(GeGpuReplayBoundaryKind boundary, uint64_t elapsed) {
    if ((unsigned)boundary >= GEGPU_BOUNDARY_COUNT) boundary = GEGPU_BOUNDARY_OTHER;
    s_replay_stats.boundary[boundary].waits++;
    s_replay_stats.boundary[boundary].wait_ns += elapsed;
    if (s_cpu_profile_hook_depth > 0) s_cpu_profile_stats.hook_wait_ns += elapsed;
}

/* SR_GPU_TIMESTAMPS=1: GPU execution time of the GE's command buffers, from timestamp queries.
 * Each recording gets one at its start (top of pipe), one after every op it records
 * (cmd_batch_record: a render batch, a snapshot copy, a ring upload) and one at its end, each at
 * the bottom of the pipe: the GPU writes it once all earlier work in the buffer has finished. The
 * time between two neighbouring queries is charged to the op that ends it, and the end segment to
 * the buffer's submit reason, so a buffer that mixes render batches and snapshot copies splits by
 * kind. Ops overlap on the GPU, so the split is an attribution; the sum is the buffer's whole
 * execution span. Times are collected when the slot's fence has signalled (cmd_wait_slot,
 * cmd_drain) and also reach the SR_PERF_FRAMES rows (sr_perf_gpu_time). A diagnostic: it adds
 * query writes to the command stream and changes no rendering, no guest memory and no wait.
 * Presentation's own blit is timed by sdl3vk (sr_perf_gpu_present_time). */
#define TS_PER_SLOT (SUBMIT_BATCH_MAX + 2u)
static int s_ts_on = 0;
static VkQueryPool s_ts_pool = VK_NULL_HANDLE;
static double s_ts_period_ns = 1.0;
static uint64_t s_ts_mask = ~0ull;
static uint64_t s_ts_ns[SR_PERF_GE_REASON_COUNT];
static uint64_t s_ts_total_ns[SR_PERF_GE_REASON_COUNT];
static uint64_t s_ts_buffers = 0;   /* recordings whose times were collected (selftest) */
static uint64_t s_ts_presents = 0, s_ts_total_presents = 0;
static int s_ts_unavailable = 0;    /* the switch was set but the queue has no timestamps */

static const char *const s_ts_reason_name[SR_PERF_GE_REASON_COUNT] = {
    "render", "snapshot", "tex_upload", "target_upload", "depth_upload", "depth_readback",
    "readback_transition", "transfer_blit", "init", "mixed",
};

/* What a submission holds, for the line that names a lost device's last work. */
static const char *const s_gpu_work_name[SR_PERF_GE_REASON_COUNT] = {
    "a batch of the game's draws", "a copy of a drawn picture", "a texture upload", "a picture upload",
    "a depth upload", "a depth readback", "a picture readback", "a block transfer", "the GE's set-up",
    "a batch of the game's draws and copies",
};

/* Creates the query pool; 0 when the queue has no timestamps. Called before any recording. */
static int ts_setup(uint32_t queue_family) {
    if (s_ts_on) return 1;
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(s_pdev, &props);
    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(s_pdev, &nq, NULL);
    VkQueueFamilyProperties qf[16];
    if (nq > 16u) nq = 16u;
    vkGetPhysicalDeviceQueueFamilyProperties(s_pdev, &nq, qf);
    uint32_t bits = queue_family < nq ? qf[queue_family].timestampValidBits : 0u;
    VkQueryPoolCreateInfo qpc = { .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
    qpc.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qpc.queryCount = SUBMIT_FRAMES * TS_PER_SLOT;
    if (!bits || !(props.limits.timestampPeriod > 0.0f) ||
        vkCreateQueryPool(s_dev, &qpc, NULL, &s_ts_pool) != VK_SUCCESS) {
        s_ts_pool = VK_NULL_HANDLE;
        s_ts_unavailable = 1;
        fprintf(stderr, "gegpu: SR_GPU_TIMESTAMPS: this queue has no timestamps\n");
        return 0;
    }
    s_ts_on = 1;
    s_ts_period_ns = (double)props.limits.timestampPeriod;
    s_ts_mask = bits >= 64u ? ~0ull : ((1ull << bits) - 1ull);
    sr_perf_gpu_timestamps_on();
    fprintf(stderr, "gegpu: GPU timestamps on (period %.3f ns, %u valid bits)\n", s_ts_period_ns, bits);
    return 1;
}

static uint32_t ts_base(const SubmitSlot *slot) { return (uint32_t)(slot - s_submit) * TS_PER_SLOT; }

static void ts_begin(SubmitSlot *slot) {
    slot->ts_n = 0;
    if (!s_ts_on) return;
    vkCmdResetQueryPool(slot->cmd, s_ts_pool, ts_base(slot), TS_PER_SLOT);
    vkCmdWriteTimestamp(slot->cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, s_ts_pool, ts_base(slot));
    slot->ts_n = 1;
}

/* After an op of kind `reason` is recorded. The last query of the slot is kept for ts_end. */
static void ts_mark(SubmitSlot *slot, SrPerfGeReason reason) {
    if (!s_ts_on || !slot->ts_n || slot->ts_n >= TS_PER_SLOT - 1u) return;
    vkCmdWriteTimestamp(slot->cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s_ts_pool,
                        ts_base(slot) + slot->ts_n);
    slot->ts_kind[slot->ts_n - 1u] = (uint8_t)reason;
    slot->ts_n++;
}

static void ts_end(SubmitSlot *slot, SrPerfGeReason reason) {
    if (!s_ts_on || !slot->ts_n) return;
    vkCmdWriteTimestamp(slot->cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s_ts_pool,
                        ts_base(slot) + slot->ts_n);
    slot->ts_kind[slot->ts_n - 1u] = (uint8_t)reason;
    slot->ts_n++;
}

/* After the slot's fence has signalled: every query it wrote is available. */
static void ts_collect(SubmitSlot *slot) {
    if (!s_ts_on || slot->ts_n < 2u) { slot->ts_n = 0; return; }
    uint64_t v[TS_PER_SLOT];
    const uint32_t n = slot->ts_n;
    slot->ts_n = 0;
    if (ge_vk_failed(vkGetQueryPoolResults(s_dev, s_ts_pool, ts_base(slot), n, sizeof(v[0]) * n, v,
                                           sizeof v[0], VK_QUERY_RESULT_64_BIT),
                     "the GE's vkGetQueryPoolResults")) return;
    for (uint32_t i = 1; i < n; i++) {
        uint64_t ticks = ((v[i] & s_ts_mask) - (v[i - 1u] & s_ts_mask)) & s_ts_mask;
        unsigned r = slot->ts_kind[i - 1u] < SR_PERF_GE_REASON_COUNT ? slot->ts_kind[i - 1u]
                                                                     : (unsigned)SR_PERF_GE_MIXED_DRAIN;
        uint64_t ns = (uint64_t)((double)ticks * s_ts_period_ns);
        s_ts_ns[r] += ns;
        sr_perf_gpu_time((SrPerfGeReason)r, ns);
    }
    s_ts_buffers++;
}

static void ts_report(int final) {
    if (!s_ts_on) return;
    uint64_t *ns = final ? s_ts_total_ns : s_ts_ns;
    uint64_t presents = final ? s_ts_total_presents : s_ts_presents;
    uint64_t sum = 0;
    for (int i = 0; i < SR_PERF_GE_REASON_COUNT; i++) sum += ns[i];
    double per = presents ? (double)presents : 1.0;
    fprintf(stderr, "GEGPU_TS%s presents=%llu scale=%d gpu_ms_per_present=%.3f", final ? "_TOTAL" : "",
            (unsigned long long)presents, s_scale, (double)sum / 1e6 / per);
    for (int i = 0; i < SR_PERF_GE_REASON_COUNT; i++)
        if (ns[i]) fprintf(stderr, " %s=%.3f", s_ts_reason_name[i], (double)ns[i] / 1e6 / per);
    if (final) fprintf(stderr, " gpu_ms_total=%.3f", (double)sum / 1e6);
    fprintf(stderr, "\n");
}

static void ts_note_present(void) {
    if (!s_ts_on) return;
    s_ts_presents++;
    s_ts_total_presents++;
    if (s_ts_presents < 60u) return;
    ts_report(0);
    for (int i = 0; i < SR_PERF_GE_REASON_COUNT; i++) {
        s_ts_total_ns[i] += s_ts_ns[i];
        s_ts_ns[i] = 0;
    }
    s_ts_presents = 0;
}

static int cmd_wait_slot(SubmitSlot *slot, GeGpuReplayBoundaryKind boundary) {
    if (!slot || !slot->in_flight) return 1;
    if (sdl3vk_device_lost()) return 0;   /* what it wrote is lost */
    uint64_t perf_started = sr_perf_now_ns();
    uint64_t wait_started = SDL_GetTicksNS();
    VKC_AS("vkWaitForFences",
           GE_VK(LOSE_SLOT_WAIT, vkWaitForFences(s_dev, 1, &slot->fence, VK_TRUE, UINT64_MAX)));
    uint64_t waited = SDL_GetTicksNS() - wait_started;
    if (g_ace_on) ace_note_gpu_wait(waited);   /* the speed readout's GPU LIMITED verdict */
    ts_collect(slot);
    replay_note_wait(boundary, waited);
    if (perf_started) {
        sr_perf_vulkan_wait(perf_started, slot->reason == SR_PERF_GE_DEPTH_READBACK ||
                                       slot->reason == SR_PERF_GE_TARGET_READBACK_TRANSITION);
        sr_perf_ge_wait(perf_started, slot->reason);
    }
    if (slot->reason == SR_PERF_GE_RENDER_BATCH) {
        s_replay_stats.render_waits++;
        s_replay_stats.render_wait_ns += waited;
    } else if (slot->reason == SR_PERF_GE_SNAPSHOT_COPY) {
        s_replay_stats.snapshot_waits++;
        s_replay_stats.snapshot_wait_ns += waited;
    }
    VKC(vkResetFences(s_dev, 1, &slot->fence));
    if (slot->serial > s_submit_done) s_submit_done = slot->serial;
    slot->in_flight = 0;
    slot->reason_mask = 0;
    slot->recorded_ops = 0;
    slot->vused = 0;
    slot->tused = slot->pused = slot->lused = slot->lsused = 0;
    slot->xfer_used = 0;
    return 1;
}

static int cmd_drain_slots(GeGpuReplayBoundaryKind boundary) {
    if (!cmd_batch_flush()) return 0;
    VkFence fences[SUBMIT_FRAMES];
    int slots[SUBMIT_FRAMES];
    uint32_t count = 0;
    SrPerfGeReason wait_reason = SR_PERF_GE_REASON_COUNT;
    for (int i = 0; i < SUBMIT_FRAMES; i++) {
        if (!s_submit[i].in_flight) continue;
        fences[count] = s_submit[i].fence;
        slots[count++] = i;
        if (wait_reason == SR_PERF_GE_REASON_COUNT) wait_reason = s_submit[i].reason;
        else if (wait_reason != s_submit[i].reason) wait_reason = SR_PERF_GE_MIXED_DRAIN;
    }
    if (!count) return 1;

    /* A single wait-all is sufficient at a CPU-visible boundary. All work is on
     * one queue, so it also preserves render -> copy -> next-render ordering. */
    uint64_t perf_started = sr_perf_now_ns();
    uint64_t wait_started = SDL_GetTicksNS();
    VKC_AS("vkWaitForFences of all submissions",
           GE_VK(LOSE_DRAIN_WAIT, vkWaitForFences(s_dev, count, fences, VK_TRUE, UINT64_MAX)));
    uint64_t waited = SDL_GetTicksNS() - wait_started;
    if (g_ace_on) ace_note_gpu_wait(waited);   /* the speed readout's GPU LIMITED verdict */
    replay_note_wait(boundary, waited);
    if (perf_started) {
        sr_perf_vulkan_wait(perf_started, wait_reason == SR_PERF_GE_DEPTH_READBACK ||
                                       wait_reason == SR_PERF_GE_TARGET_READBACK_TRANSITION);
        sr_perf_ge_wait(perf_started, wait_reason);
    }
    if (wait_reason == SR_PERF_GE_RENDER_BATCH) {
        s_replay_stats.render_waits++;
        s_replay_stats.render_wait_ns += waited;
    } else if (wait_reason == SR_PERF_GE_SNAPSHOT_COPY) {
        s_replay_stats.snapshot_waits++;
        s_replay_stats.snapshot_wait_ns += waited;
    } else {
        s_replay_stats.mixed_waits++;
        s_replay_stats.mixed_wait_ns += waited;
    }
    VKC(vkResetFences(s_dev, count, fences));
    for (uint32_t i = 0; i < count; i++) {
        SubmitSlot *slot = &s_submit[slots[i]];
        ts_collect(slot);
        if (slot->serial > s_submit_done) s_submit_done = slot->serial;
        slot->in_flight = 0;
        slot->reason_mask = 0;
        slot->recorded_ops = 0;
        slot->vused = 0;
        slot->tused = slot->pused = slot->lused = slot->lsused = 0;
        slot->xfer_used = 0;
    }
    return 1;
}

/* Submit the open recording and wait for everything. Nothing is open or in flight then, so every
 * number is over, one an abandoned recording took (cmd_abandon_recording) included. */
static int cmd_drain(GeGpuReplayBoundaryKind boundary) {
    if (sdl3vk_device_lost() || !cmd_drain_slots(boundary)) {
        if (!sdl3vk_device_lost()) return 0;
        /* A lost device uses nothing any more: every object may go, and no wait would end. What the
         * recordings wrote is lost, so a readback after this drain still fails (cmd_begin). */
        s_cmd_slot = NULL;
        s_cmd = VK_NULL_HANDLE;
        for (int i = 0; i < SUBMIT_FRAMES; i++) s_submit[i].in_flight = 0;
    }
    s_submit_done = s_submit_serial;
    return 1;
}

/* Note, without waiting, the recordings whose fences have signalled (s_submit_done). The slots
 * stay as they are: cmd_wait_slot and cmd_drain still reset them. */
static void submit_poll_done(void) {
    for (int i = 0; i < SUBMIT_FRAMES; i++) {
        const SubmitSlot *slot = &s_submit[i];
        if (!slot->in_flight || slot->serial <= s_submit_done || sdl3vk_device_lost()) continue;
        const VkResult vr = vkGetFenceStatus(s_dev, slot->fence);
        if (vr != VK_NOT_READY && !ge_vk_failed(vr, "the GE's vkGetFenceStatus")) s_submit_done = slot->serial;
    }
}

/* Set once a GE recording could not be ended or submitted (cmd_finish_submit). The buffer's
 * state is then unknown (after a lost device it may even be pending), so it is never reset or
 * recorded into again, and no new recording starts: every later GPU operation fails as a
 * cmd_begin failure does, and its caller takes its own failure path. */
static int s_cmd_failed = 0;
#ifdef SR_GPU_COHERENCE_SELFTEST
/* The coherence selftest's submit-fail cell: the next queue submit reports this result. */
static VkResult s_selftest_submit_result = VK_SUCCESS;
#endif

/* Start a fresh scoped command buffer. The selected slot cannot be reset until its fence
 * retires, which also protects every vertex-arena range previously submitted in it. */
static int cmd_begin_fresh(void) {
    if (s_cmd_failed || sdl3vk_device_lost()) return 0;
    SubmitSlot *slot = &s_submit[s_async_submit ? s_submit_cursor : 0];
    if (!cmd_wait_slot(slot, GEGPU_BOUNDARY_OTHER)) return 0;
    /* A synchronous boundary can retire earlier queue work without acquiring every
     * signaled GE slot. Starting a new recording always owns a fresh arena logically,
     * even when this particular fence was already marked retired. */
    slot->reason_mask = 0;
    slot->recorded_ops = 0;
    slot->vused = 0;
    slot->tused = slot->pused = slot->lused = slot->lsused = 0;
    slot->xfer_used = 0;
    s_cmd_slot = slot;
    s_cmd = slot->cmd;
    vkResetCommandBuffer(s_cmd, 0);
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VKC(vkBeginCommandBuffer(s_cmd, &bi));
    ts_begin(slot);
    return 1;
}

/* A recording that could not be ended or submitted is dropped: nothing in it reaches the GPU.
 * The open recording is closed (s_cmd_slot, s_cmd) so no caller records into it or ends it again,
 * and s_cmd_failed stops every later recording. It still takes the number it would have been
 * submitted under: objects retired behind it wait for that number (tex_evict_lru, tex_xs_retire). */
static int cmd_abandon_recording(const char *what, VkResult vr) {
    (void)ge_vk_failed(vr, what);
    if (!sdl3vk_device_lost())
        fprintf(stderr, "gegpu: %s failed: %d: the GE recording is dropped and no further GPU work is "
                "recorded this run\n", what, (int)vr);
    s_cmd_slot = NULL;
    s_cmd = VK_NULL_HANDLE;
    s_cmd_failed = 1;
    s_submit_serial++;
    return 0;
}

static int cmd_finish_submit(SrPerfGeReason reason, int defer) {
    SubmitSlot *slot = s_cmd_slot;
    if (!slot) return 0;
    if (sdl3vk_device_lost()) return cmd_abandon_recording("vkQueueSubmit", VK_ERROR_DEVICE_LOST);
    ts_end(slot, reason);
    VkResult vr = vkEndCommandBuffer(s_cmd);
    if (vr != VK_SUCCESS) return cmd_abandon_recording("vkEndCommandBuffer", vr);
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.commandBufferCount = 1; si.pCommandBuffers = &s_cmd;
    uint64_t submit_started = SDL_GetTicksNS();
    uint64_t perf_submit_started = sr_perf_now_ns();
    sdl3vk_note_gpu_work(s_gpu_work_name[reason < SR_PERF_GE_REASON_COUNT ? reason : SR_PERF_GE_MIXED_DRAIN],
                         slot->recorded_ops ? slot->recorded_ops : 1u);
#ifdef SR_GPU_COHERENCE_SELFTEST
    if (s_selftest_submit_result != VK_SUCCESS) {
        vr = s_selftest_submit_result;
        s_selftest_submit_result = VK_SUCCESS;
    } else
#endif
    vr = GE_VK(LOSE_SUBMIT, vkQueueSubmit(s_queue, 1, &si, slot->fence));
    if (vr != VK_SUCCESS) return cmd_abandon_recording("the GE's vkQueueSubmit", vr);
    if (perf_submit_started) sr_perf_vulkan_submit(perf_submit_started);
    replay_note_submit(reason, SDL_GetTicksNS() - submit_started);
    if (sr_perf_enabled) sr_perf_ge_submit(reason);
    slot->reason = reason;
    slot->in_flight = 1;
    slot->serial = ++s_submit_serial;
    if (reason == SR_PERF_GE_RENDER_BATCH) s_replay_stats.render_submits++;
    else if (reason == SR_PERF_GE_SNAPSHOT_COPY) s_replay_stats.snapshot_submits++;
    else if (reason == SR_PERF_GE_MIXED_DRAIN) s_replay_stats.mixed_submits++;
    if (defer) s_submit_cursor = (s_submit_cursor + 1u) % SUBMIT_FRAMES;
    s_cmd_slot = NULL;
    s_cmd = VK_NULL_HANDLE;
    if (!defer && !cmd_wait_slot(slot, boundary_for_reason(reason))) return 0;
    return 1;
}

/* Submit the currently recorded render/snapshot chain. A mixed command buffer has one
 * physical queue-submit reason; its eventual wait is likewise reported as mixed. */
static int cmd_batch_flush(void) {
    if (!s_cmd_slot) return 1;
    SrPerfGeReason reason = SR_PERF_GE_MIXED_DRAIN;
    for (unsigned i = 0; i < SR_PERF_GE_REASON_COUNT; i++)
        if (s_cmd_slot->reason_mask == (1u << i)) { reason = (SrPerfGeReason)i; break; }
    return cmd_finish_submit(reason, s_async_submit);
}

/* Wait until every recording numbered up to `serial` has finished, submitting the open one first
 * when it is among them. Later recordings stay in flight. Returns 0 when a submit or wait failed. */
static int cmd_wait_serial(uint64_t serial, GeGpuReplayBoundaryKind boundary) {
    if (serial > s_submit_serial && !cmd_batch_flush()) return 0;
    for (int i = 0; i < SUBMIT_FRAMES; i++)
        if (s_submit[i].in_flight && s_submit[i].serial <= serial && !cmd_wait_slot(&s_submit[i], boundary))
            return 0;
    if (s_submit_done < serial) s_submit_done = serial;   /* `serial` may be an abandoned number, in no slot */
    return 1;
}

/* CPU upload/readback operations and other callers of cmd_begin are boundaries. Submit
 * any open render/snapshot chain first; the boundary submission then waits on its own
 * fence, which also retires earlier work in the same queue. */
static int cmd_begin(void) {
    if (!cmd_batch_flush()) return 0;
    return cmd_begin_fresh();
}

/* `tverts` and `tparams` are the T&L arena space the op needs; tparams counts the records
 * from the start of the staged array, as submit_range may place them past the slot's cursor.
 * `lverts` and `lsets` are the corners and lamp records of light for every pixel. */
static int cmd_batch_begin_tnl(uint32_t vertices, uint32_t tverts, uint32_t tparams, uint32_t lverts, uint32_t lsets) {
    if (vertices > VERT_ARENA_VERTS || tverts > TNL_ARENA_VERTS || tparams > TNL_ARENA_PARAMS ||
        lverts > LIGHT_ARENA_VERTS || lsets > LIGHT_ARENA_SETS)
        return 0;
    if (s_cmd_slot && (s_cmd_slot->recorded_ops >= s_submit_batch_ops ||
                       s_cmd_slot->vused + vertices > VERT_ARENA_VERTS ||
                       s_cmd_slot->tused + tverts > TNL_ARENA_VERTS ||
                       s_cmd_slot->pused + tparams > TNL_ARENA_PARAMS ||
                       s_cmd_slot->lused + lverts > LIGHT_ARENA_VERTS ||
                       s_cmd_slot->lsused + lsets > LIGHT_ARENA_SETS)) {
        if (!cmd_batch_flush()) return 0;
    }
    if (!s_cmd_slot && !cmd_begin_fresh()) return 0;
    return 1;
}

static int cmd_batch_begin(uint32_t vertices) { return cmd_batch_begin_tnl(vertices, 0u, 0u, 0u, 0u); }

static int cmd_batch_record(SrPerfGeReason reason) {
    if (!s_cmd_slot) return 0;
    s_cmd_slot->reason_mask |= 1u << reason;
    s_cmd_slot->recorded_ops++;
    ts_mark(s_cmd_slot, reason);
    if (!s_async_submit || s_cmd_slot->recorded_ops >= s_submit_batch_ops)
        return cmd_batch_flush();
    return 1;
}

typedef struct UploadReservation {
    VkBuffer buffer;
    VkDeviceSize offset;
    uint8_t *map;
    int batched;
} UploadReservation;

static VkDeviceSize align_up(VkDeviceSize value, VkDeviceSize alignment) {
    if (alignment <= 1) return value;
    return ((value + alignment - 1) / alignment) * alignment;
}

/* Reserve staging bytes owned by the current submit slot. The mapped range cannot be
 * reused until that slot's fence retires. A too-small configured arena takes the exact
 * shared-s_xfer synchronous fallback; ordinary exhaustion submits the open chain and
 * advances to another fenced slot. */
static int upload_reserve(VkDeviceSize bytes, UploadReservation *out) {
    memset(out, 0, sizeof(*out));
    if (!s_async_submit || !s_xfer_ring_bytes || bytes > s_xfer_ring_bytes) {
        if (!cmd_begin()) return 0;
        out->buffer = s_xfer;
        out->map = (uint8_t *)s_xfer_map;
        s_replay_stats.upload_ring_fallbacks++;
        return 1;
    }

    if (!s_cmd_slot && !cmd_begin_fresh()) return 0;
    VkDeviceSize offset = align_up(s_cmd_slot->xfer_used, s_xfer_align);
    if (s_cmd_slot->recorded_ops >= s_submit_batch_ops || offset + bytes > s_xfer_ring_bytes) {
        s_replay_stats.upload_ring_wraps++;
        if (!cmd_batch_flush() || !cmd_begin_fresh()) return 0;
        offset = 0;
    }
    if (offset + bytes > s_xfer_ring_bytes) return 0;

    s_cmd_slot->xfer_used = offset + bytes;
    if (s_cmd_slot->xfer_used > s_replay_stats.upload_ring_high_water)
        s_replay_stats.upload_ring_high_water = s_cmd_slot->xfer_used;
    s_replay_stats.upload_ring_reservations++;
    s_replay_stats.upload_ring_bytes += bytes;
    out->buffer = s_cmd_slot->xfer;
    out->offset = offset;
    out->map = s_cmd_slot->xfer_map + offset;
    out->batched = 1;
    return 1;
}

static int upload_finish(const UploadReservation *upload, SrPerfGeReason reason) {
    return upload->batched ? cmd_batch_record(reason) : cmd_submit_wait(reason);
}

static int cmd_submit_wait(SrPerfGeReason reason) {
    return cmd_finish_submit(reason, 0);
}

/* ---- guest framebuffer <-> RGBA8 (must match ge.c unpack_color / pack_fb exactly) ----- */

static uint32_t fb_unpack(uint32_t raw, uint32_t fmt) {
    uint32_t r, g, b, a;
    switch (fmt & 3) {
        case 0:
            r=raw&0x1F; g=(raw>>5)&0x3F; b=(raw>>11)&0x1F;
            r=(r<<3)|(r>>2); g=(g<<2)|(g>>4); b=(b<<3)|(b>>2); a=255;
            break;
        case 1:
            r=raw&0x1F; g=(raw>>5)&0x1F; b=(raw>>10)&0x1F;
            r=(r<<3)|(r>>2); g=(g<<3)|(g>>2); b=(b<<3)|(b>>2);
            a=(raw&0x8000)?255:0;
            break;
        case 2: r=(raw&0xF)*17; g=((raw>>4)&0xF)*17; b=((raw>>8)&0xF)*17; a=((raw>>12)&0xF)*17; break;
        default: return raw;
    }
    return r | (g << 8) | (b << 16) | (a << 24);
}

static uint32_t fb_pack(uint32_t px, uint32_t fmt) {
    uint32_t r = px & 0xFF, g = (px >> 8) & 0xFF, b = (px >> 16) & 0xFF, a = px >> 24;
    switch (fmt & 3) {
        case 0: return ((r>>3)&0x1F) | (((g>>2)&0x3F)<<5) | (((b>>3)&0x1F)<<11);
        case 1: return ((r>>3)&0x1F) | (((g>>3)&0x1F)<<5) | (((b>>3)&0x1F)<<10) | (a>=128?0x8000u:0);
        case 2: return ((r>>4)&0xF) | (((g>>4)&0xF)<<4) | (((b>>4)&0xF)<<8) | (((a>>4)&0xF)<<12);
        default: return px;
    }
}

/* Validate a complete framebuffer descriptor before any row is touched. The old
 * readback path checked only the first byte, so an apparently valid base near the
 * end of guest VRAM could wrap row-by-row through the mirrored aperture. */
int gegpu_validate_guest_fb_descriptor(const GeGpuFbDescriptor *desc,
                                       GeGpuFbSpan *out_span, const char **why) {
    const char *ignored = NULL;
    if (!why) why = &ignored;
    *why = NULL;
    if (!desc) { *why = "null descriptor"; return 0; }
    if (desc->format > 3u) { *why = "unsupported pixel format"; return 0; }
    uint32_t bpp = desc->format == 3u ? 4u : 2u;
    if (desc->width == 0u || desc->height == 0u) {
        *why = "zero visible width or height"; return 0;
    }
    if (desc->width > GEGPU_FB_MAX_STRIDE || desc->height > GEGPU_FB_MAX_HEIGHT) {
        *why = "visible extent above maximum"; return 0;
    }
    if (desc->stride == 0u || desc->stride > GEGPU_FB_MAX_STRIDE) {
        *why = desc->stride == 0u ? "zero buffer width" : "buffer width above maximum";
        return 0;
    }
    if (desc->stride < desc->width) {
        *why = "buffer width narrower than visible width"; return 0;
    }
    SrGuestRectSpan rect;
    if (!sr_guest_rect_geometry(desc->addr, 0u, 0u, desc->stride,
                                desc->width, desc->height, bpp, &rect) ||
        rect.total_bytes == 0u) {
        *why = "visible span overflows"; return 0;
    }

    int in_vram = is_vram(desc->addr);
    uint32_t voff = 0u, base = desc->addr;
    if (in_vram) {
        voff = vram_off(desc->addr);
        if (voff >= GEGPU_VRAM_BYTES || rect.total_bytes > GEGPU_VRAM_BYTES - voff) {
            *why = "span crosses the end of the VRAM aperture"; return 0;
        }
        base = 0x04000000u | voff;
    }
    if (!sr_guest_span_readable(base, rect.total_bytes)) {
        *why = "span leaves guest memory"; return 0;
    }
    if (out_span) {
        out_span->base = base;
        out_span->bytes_per_pixel = bpp;
        out_span->row_pitch = rect.row_pitch;
        out_span->total_bytes = rect.total_bytes;
        out_span->in_vram = in_vram;
        out_span->vram_offset = voff;
    }
    return 1;
}

/* The guest rows of a colour target: FB_H, or, for a base too near the end of VRAM for FB_H rows
 * of `stride`, the whole rows that lie inside VRAM (0 when not one does). The GE has no buffer
 * height, and a title may draw a small surface there: LittleBigPlanet draws its tile atlas at
 * VRAM offsets 0x198000-0x198600 with a 512-pixel 8888 stride, 208 rows from the end. The target
 * holds those rows only; a draw whose scissor reaches a row past them stays on ge.c
 * (target_rows_cover_scissor), so the GPU never draws a pixel that has no place in guest VRAM, and
 * where ge.c puts such a pixel is unchanged. */
static uint32_t target_rows(uint32_t fba, uint32_t stride, uint32_t fmt) {
    const uint64_t row = (uint64_t)(stride ? stride : 512u) * ((fmt & 3u) == 3u ? 4u : 2u);
    const uint32_t end = key_is_ram(fba) ? SR_GUEST_RAM_END : GEGPU_VRAM_BYTES;
    if (fba >= end || !row) return 0u;
    const uint64_t fit = (end - fba) / row;
    return fit < FB_H ? (uint32_t)fit : FB_H;
}

static uint32_t tgt_rows(const Target *t) { return target_rows(t->fba, t->stride, t->fmt); }

/* Bytes of guest VRAM a target holds from its base: its rows times its stride. */
static uint64_t tgt_span_bytes(const Target *t) {
    return (uint64_t)t->stride * tgt_rows(t) * (t->fmt == 3u ? 4u : 2u);
}

/* The slot bits of the pages that hold VRAM offsets [off, off + bytes), `off` inside VRAM. */
static uint32_t vram_page_slots(uint32_t off, uint32_t bytes) {
    const uint64_t last = ((uint64_t)off + bytes - 1u) >> VRAM_PAGE_SHIFT;
    uint32_t slots = 0;
    for (uint32_t p = off >> VRAM_PAGE_SHIFT; p <= last && p < VRAM_PAGES; p++) slots |= s_vram_page[p];
    return slots;
}

static void vram_pages_put(uint32_t *page, uint64_t off0, uint64_t off1, uint32_t bit) {
    if (off0 >= off1) return;
    for (uint64_t p = off0 >> VRAM_PAGE_SHIFT; p <= (off1 - 1u) >> VRAM_PAGE_SHIFT && p < VRAM_PAGES; p++)
        page[p] |= bit;
}

/* Fill `page` from the slots; returns the bits of the used ones. */
static uint32_t vram_pages_build(uint32_t *page) {
    uint32_t used = 0;
    memset(page, 0, sizeof s_vram_page);
    for (uint32_t i = 0; i < MAX_TGT; i++) {
        const Target *t = &s_tgts[i];
        if (!t->used) continue;
        used |= 1u << i;
        vram_pages_put(page, t->fba, t->fba + tgt_span_bytes(t), 1u << i);
    }
    for (uint32_t i = 0; i < MAX_DEP; i++) {
        const DepthEnt *d = &s_deps[i];
        if (!d->used) continue;
        used |= 1u << (VRAM_PAGE_DEP + i);
        vram_pages_put(page, d->first - 0x04000000u, d->end - 0x04000000u, 1u << (VRAM_PAGE_DEP + i));
    }
    return used;
}

/* A slot of s_tgts or s_deps was keyed, keyed anew or cleared. */
static void vram_pages_update(void) { s_slots_used = vram_pages_build(s_vram_page); }

static uint32_t s_depth_shared;   /* slots whose bytes another depth surface may own */
static uint32_t depth_shared_build(void) {
    uint32_t shared = 0;
    for (int i = 0; i < MAX_DEP; i++) {
        const DepthEnt *d = &s_deps[i];
        if (!d->used) continue;
        for (int j = 0; j < i; j++) {
            const DepthEnt *other = &s_deps[j];
            if (other->used && d->first < other->end && other->first < d->end) shared |= (1u << i) | (1u << j);
        }
    }
    return shared;
}

/* A slot of s_deps was keyed or cleared. A colour target's change never comes here: it shares no depth. */
static void depth_slots_update(void) {
    vram_pages_update();
    s_depth_shared = depth_shared_build();
}

#ifdef SR_GPU_COHERENCE_SELFTEST
/* The table against every slot, at the call `where` names. */
static void vram_pages_check(const char *where) {
    static uint32_t want[VRAM_PAGES];
    const uint32_t used = vram_pages_build(want);
    uint32_t p = 0;
    while (p < VRAM_PAGES && want[p] == s_vram_page[p]) p++;
    const uint32_t shared = depth_shared_build();
    if (shared != s_depth_shared) {
        fprintf(stderr, "gpu coherence selftest: FAIL %s: a depth slot changed without depth_slots_update "
                "(shared slots %x, kept %x)\n", where, shared, s_depth_shared);
        exit(EXIT_FAILURE);
    }
    if (p == VRAM_PAGES && used == s_slots_used) return;
    fprintf(stderr, "gpu coherence selftest: FAIL %s: a slot changed its key without vram_pages_update "
            "(used slots %05x, the table has %05x", where, used, s_slots_used);
    if (p < VRAM_PAGES)
        fprintf(stderr, "; VRAM page 0x%06x: %05x, the table has %05x", p << VRAM_PAGE_SHIFT, want[p], s_vram_page[p]);
    fprintf(stderr, ")\n");
    exit(EXIT_FAILURE);
}
#else
#define vram_pages_check(where) ((void)0)
#endif

static GeGpuFbDescriptor target_descriptor(uint32_t fba, uint32_t stride, uint32_t fmt) {
    GeGpuFbDescriptor d;
    d.addr = key_addr(fba);
    d.format = fmt;
    d.stride = stride;
    d.width = stride < FB_W ? stride : FB_W;
    d.height = target_rows(fba, stride, fmt);
    return d;
}

/* Whether the GE's current scissor keeps every pixel the next primitive may draw inside the rows
 * of the colour target at `fba` (ge.c clips each pixel to the scissor and to row 271). */
static int target_rows_cover_scissor(uint32_t fba, uint32_t stride, uint32_t fmt) {
    const uint32_t rows = target_rows(fba, stride, fmt);
    if (rows >= FB_H) return 1;
    const int last = s_ge->scis_y2 < (int)FB_H - 1 ? s_ge->scis_y2 : (int)FB_H - 1;
    return last < (int)rows;
}

/* Whether the next primitive's depth test stays inside the rows the current depth buffer has: near
 * the end of VRAM they can be fewer than FB_H (ge_zbuf_rows, #5670). The depth image has FB_H, so a
 * test past them would pass or fail on values that have no place in guest VRAM, where ge.c drops
 * the pixel. A clear never reads depth, and depth it leaves in the image past the end of VRAM is
 * neither tested nor written back. When VRAM ends inside a row, though, ge.c keeps the words that
 * row has in guest VRAM and tests against them, and depth_readback_to_guest writes whole rows only:
 * a clear that writes depth and reaches that row is ge.c's too. */
static int depth_rows_cover_scissor(uint32_t zba, uint32_t zstride) {
    if (s_ge->clear ? !(s_ge->clear_mode & 0x400u) : !s_ge->ztest_enable) return 1;
    const int last = s_ge->scis_y2 < (int)FB_H - 1 ? s_ge->scis_y2 : (int)FB_H - 1;
    const uint32_t rows = ge_zbuf_rows(0x04000000u + zba, zstride);
    if (last < (int)rows) return 1;
    return s_ge->clear && rows && (GEGPU_VRAM_BYTES - zba) / 2u == rows * zstride;
}

static Target *target_containing(uint32_t a);
static int target_readback(Target *t);
static int target_claim_batches(Target *t, const Batch *arr, uint32_t n, DrawBoxes *claimed);
static void depth_note_drawn(DepthEnt *d, const SnapRect *box);
static void depth_guest_rewritten(const DepthEnt *by, uint32_t first, uint32_t bytes);
static int depth_finish_partial(uint32_t first, uint32_t bytes, const DepthEnt *except);
static int depth_finish_under_target(const Target *t);
static void tex_view_read(uint32_t addr, uint32_t bytes);
static int target_write_back_reaches_others(const Target *t);

/* Whether the GE's current texture, when it starts in a target near the end of VRAM, keeps its
 * rows inside the rows that target holds. A direct bind of the target's image would sample its
 * zero rows below them, where ge.c reads the texels from guest memory (through the VRAM mirror,
 * past the end of VRAM), and the VRAM decoder refuses a span into the mirror: ge.c draws such a
 * primitive. Only a base past VRAM's last 272 rows of 512 8888 pixels can lie in such a target. */
static int texture_rows_held(void) {
    /* A read through a reordering view of VRAM (address bit 21) never binds a target directly. */
    if (!s_ge->tex_enable || s_ge->clear || !s_ge->tex_addr || !is_vram(s_ge->tex_addr) ||
        (s_ge->tex_addr & 0x00200000u))
        return 1;
    const uint32_t off = vram_off(s_ge->tex_addr);
    if (off < GEGPU_VRAM_BYTES - FB_H * FB_W * 4u) return 1;
    const Target *src = target_containing(off);
    if (!src || !src->gpu_valid || tgt_rows(src) >= FB_H) return 1;
    const uint32_t bpp = src->fmt == 3u ? 4u : 2u;
    return (off - src->fba) / bpp / src->stride + (uint32_t)ge_tex_fetch_size(s_ge->tex_h) <= tgt_rows(src);
}

/* Guest memory keeps the top-left device pixel of each scale x scale cell, so a readback takes
 * only the rows y * scale, packed one after another in the buffer, and the bytes copied grow
 * with the scale, not with its square (#323). SR_GPU_READBACK_FULL=1 copies the whole scaled
 * target instead, the reference path. */
static uint32_t readback_row_step(void) {
    return s_readback_full ? (uint32_t)s_scale : 1u;
}

static VkDeviceSize readback_rows_bytes(uint32_t bpp, uint32_t rows) {
    return (VkDeviceSize)SCL_W * rows * readback_row_step() * bpp;
}

static VkDeviceSize readback_bytes(uint32_t bpp) { return readback_rows_bytes(bpp, FB_H); }

/* Guest rows [y0, y1) of `img`, row y0 at the start of the buffer. */
static void cmd_copy_readback_rows(VkCommandBuffer cmd, VkImage img, VkImageAspectFlags aspect,
                                   VkBuffer buf, uint32_t bpp, uint32_t y0, uint32_t y1) {
    VkBufferImageCopy c[FB_H];
    const uint32_t regions = s_readback_full || s_scale == 1 ? 1u : y1 - y0;
    memset(c, 0, regions * sizeof(c[0]));
    for (uint32_t i = 0; i < regions; i++) {
        c[i].bufferOffset = (VkDeviceSize)i * SCL_W * bpp;
        c[i].imageSubresource.aspectMask = aspect;
        c[i].imageSubresource.layerCount = 1;
        c[i].imageOffset.y = (int32_t)((y0 + i) * (uint32_t)s_scale);
        c[i].imageExtent.width = SCL_W;
        c[i].imageExtent.height = s_readback_full || s_scale == 1 ? (y1 - y0) * (uint32_t)s_scale : 1u;
        c[i].imageExtent.depth = 1;
    }
    vkCmdCopyImageToBuffer(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, regions, c);
}

static void cmd_copy_readback(VkCommandBuffer cmd, VkImage img, VkImageAspectFlags aspect,
                              VkBuffer buf, uint32_t bpp) {
    cmd_copy_readback_rows(cmd, img, aspect, buf, bpp, 0u, FB_H);
}

/* `src` is a readback (cmd_copy_readback); each guest pixel of the box [x0, x1) x [y0, y1) is written
 * from the top-left device subpixel of its scale x scale cell (identity at scale 1). Only the box:
 * the rest of its rows may be another target's newer pixels (Target.draw_x0, #3758). */
static int write_guest_fb(const uint32_t *src, uint32_t fba, uint32_t stride, uint32_t fmt,
                          int x0, int y0, int x1, int y1) {
    uint32_t srow = SCL_W;
    GeGpuFbDescriptor desc = target_descriptor(fba, stride, fmt);
    GeGpuFbSpan span;
    const char *why = NULL;
    if (!gegpu_validate_guest_fb_descriptor(&desc, &span, &why)) {
        fprintf(stderr, "gegpu: refusing framebuffer write fba=0x%08x stride=%u fmt=%u: %s\n",
                fba, stride, fmt, why ? why : "invalid descriptor");
        return 0;
    }
    uint32_t wb = desc.width;
    uint32_t rba = span.base;
    if (y1 > (int)desc.height) y1 = (int)desc.height;   /* the target's rows inside VRAM */
    if (y1 < y0) y1 = y0;
    if (x0 < 0) x0 = 0;
    if (x1 > (int)wb) x1 = (int)wb;                       /* a row's pixels inside its stride */
    if (x1 < x0) x1 = x0;
    const uint32_t xa = (uint32_t)x0, xb = (uint32_t)x1;
    for (uint32_t y = (uint32_t)y0; y < (uint32_t)y1; y++) {
        const uint32_t *sl = src + y * readback_row_step() * srow;
        if ((fmt & 3) == 3) {
            uint32_t *dst = (uint32_t *)SR_HOST(rba + y * stride * 4);
            if (s_scale == 1) memcpy(dst + xa, sl + xa, (size_t)(xb - xa) * 4u);
            else for (uint32_t x = xa; x < xb; x++) dst[x] = sl[x * s_scale];
        } else {
            uint16_t *dst = (uint16_t *)SR_HOST(rba + y * stride * 2);
            for (uint32_t x = xa; x < xb; x++)
                dst[x] = (uint16_t)fb_pack(sl[x * s_scale], fmt);
        }
    }
    const uint64_t row = (uint64_t)stride * ((fmt & 3) == 3 ? 4u : 2u), base = tex_canonical(rba);
    tex_invalidate_span(base + (uint64_t)y0 * row, base + (uint64_t)y1 * row);
    return 1;
}

/* Write the boxes `t` drew to guest VRAM from `map`, a readback of its image as it is now. */
static int target_write_boxes(const Target *t, const uint32_t *map) {
    const uint32_t row = t->stride * (t->fmt == 3u ? 4u : 2u);
    const DrawBoxes d = target_draw_boxes(t);
    for (int i = 0; i < d.n; i++) {
        const SnapRect *b = &d.box[i];
        if (!write_guest_fb(map, t->fba, t->stride, t->fmt, b->x0, b->y0, b->x1, b->y1)) return 0;
        /* ge.c's cached depth surface and the depth images over these rows are now stale. */
        depth_guest_rewritten(NULL, key_addr(t->fba) + (uint32_t)b->y0 * row, (uint32_t)(b->y1 - b->y0) * row);
    }
    return 1;
}

/* Returns 1 when retired, 0 while still in flight, and -1 on a Vulkan error. */
static int readback_finish(ReadbackSlot *r, int wait, int allow_commit) {
    if (!r->pending) return 1;
    if (sdl3vk_device_lost()) {   /* its bytes are lost, and nothing is waited for */
        r->pending = r->commit = 0;
        r->target = NULL;
        r->image = VK_NULL_HANDLE;
        s_readback_commit_failures++;
        return -1;
    }
    uint64_t wait_started = wait ? sr_perf_now_ns() : 0;
    const uint64_t ace_from = wait && g_ace_on ? SDL_GetTicksNS() : 0u;
    VkResult vr = wait ? GE_VK(LOSE_READBACK_WAIT, vkWaitForFences(s_dev, 1, &r->fence, VK_TRUE, UINT64_MAX))
                       : GE_VK(LOSE_READBACK_POLL, READBACK_STATUS(r->fence));
    if (wait && g_ace_on) ace_note_gpu_wait(SDL_GetTicksNS() - ace_from);
    if (wait && wait_started) {
        sr_perf_vulkan_wait(wait_started, 1);
        sr_perf_ge_wait(wait_started, SR_PERF_GE_TARGET_READBACK_TRANSITION);
    }
    if (vr == VK_NOT_READY) return 0;
    if (ge_vk_failed(vr, "a picture readback's fence")) {
        fprintf(stderr, "gegpu: readback fence failed: %d\n", (int)vr);
        s_readback_commit_failures++;
        return -1;
    }
    Target *t = r->target;
    int commit_failed = 0;
    if (allow_commit && r->commit && t && t->used && t->img == r->image &&
        t->gpu_valid && t->render_gen == r->gen) {
        /* The image is the one copied (render_gen), so its drawn boxes are the copy's. */
        if (target_write_boxes(t, r->map)) {
            if (!target_write_back_reaches_others(t)) commit_failed = 1;
            target_note_clean(t);
            if (sr_perf_enabled) sr_perf_vulkan_readback((uint32_t)readback_bytes(4u));
            s_cnt_readback++;
        } else {
            commit_failed = 1;
            s_readback_commit_failures++;
        }
    }
    r->pending = 0;
    r->commit = 0;
    r->target = NULL;
    r->image = VK_NULL_HANDLE;
    return commit_failed ? -1 : 1;
}

static void readback_poll(void) {
    for (int i = 0; i < READBACK_FRAMES; i++)
        (void)readback_finish(&s_readback[i], 0, 1);
}

static void readback_discard_target(Target *t) {
    for (int i = 0; i < READBACK_FRAMES; i++)
        if (s_readback[i].pending && s_readback[i].image == t->img)
            s_readback[i].commit = 0;
}

static int readback_wait_target(Target *t, int commit) {
    for (int i = 0; i < READBACK_FRAMES; i++) {
        ReadbackSlot *r = &s_readback[i];
        if (r->pending && r->image == t->img && readback_finish(r, 1, commit) < 0)
            return 0;
    }
    return 1;
}

static ReadbackSlot *readback_acquire(void) {
    readback_poll();
    for (int n = 0; n < READBACK_FRAMES; n++) {
        uint32_t i = (s_readback_cursor + (uint32_t)n) % READBACK_FRAMES;
        if (!s_readback[i].pending) {
            s_readback_cursor = (i + 1) % READBACK_FRAMES;
            return &s_readback[i];
        }
    }
    return NULL;
}

/* ---- the pipeline cache on disk (#2149) ------------------------------------------------
 *
 * Every pipeline is created through one VkPipelineCache. gegpu_init loads it from
 * <data root>/cache/gegpu (pipeline_cache.h checks the file first), and gegpu_shutdown writes
 * it back when the driver's data changed. It changes compile time only: the driver builds the
 * same pipeline from the same create info, so no rendered pixel depends on it.
 *
 *   SR_GPU_PIPELINE_CACHE  unset, empty, 1 or on: on. 0 or off: off. Anything else is
 *                          refused, and the run goes without it.
 *   SR_USER_DATA_ROOT      the data root the launcher passes (portable mode included); unset,
 *                          the platform's per-user cache folder holds gegpu/ instead.
 *
 * Stamps: one start line (loaded, ignored by the driver, none yet, discarded with its reason,
 * off, or unavailable) and one exit line (saved, unchanged, kept the file, or not saved, and
 * the time pipeline creation took). A file is never replaced by less data than it held.
 * A file that fails a check is never handed to the driver; a run never stops for the cache. */
static VkPipelineCache s_pcache = VK_NULL_HANDLE;
static NkPcacheKey s_pcache_key;
static char s_pcache_name[64];             /* the file name, for stamps (never the folder) */
static char s_pcache_path[4096];
static int s_pcache_loaded = 0;            /* the cache started from the file's data */
static size_t s_pcache_loaded_n = 0;
static size_t s_pcache_file_n = 0;         /* the driver data the file held (0: no file passed) */
static size_t s_pcache_held_n = 0;         /* the driver's data size right after the cache opened */
static uint64_t s_pcache_loaded_hash = 0;
static unsigned long s_pcache_discards = 0;     /* files refused at open (selftest) */
static unsigned long s_pcache_creates = 0;      /* pipelines created this run... */
static unsigned long s_pcache_through = 0;      /* ...of them, created with the open cache's handle */
static uint64_t s_pcache_create_ns = 0;         /* ...and the time vkCreateGraphicsPipelines took */
static unsigned long s_pcache_slow = 0;         /* in play, creations longer than a display period (#4076)... */
static uint64_t s_pcache_slowest_ns = 0;        /* ...and the longest creation */

/* SR_GPU_PIPELINE_CACHE: 1 on, 0 off, -1 refused. */
static int pcache_mode_parse(const char *v) {
    if (!v || !v[0] || strcmp(v, "1") == 0 || strcmp(v, "on") == 0) return 1;
    if (strcmp(v, "0") == 0 || strcmp(v, "off") == 0) return 0;
    return -1;
}

/* The shader set the cache was made for: every SPIR-V module a cached pipeline is made from, as
 * embedded. The RMW fragment module (pipe_create's interlock pipelines) goes through the same
 * cache, so it is in the set too. */
static uint64_t pcache_shader_set(void) {
    uint64_t h = 0;
    uint64_t n[6] = { sizeof(k_vert_spv), sizeof(k_frag_spv), sizeof(k_tnl_vert_spv), sizeof(k_frag_rmw_spv),
                      sizeof(k_light_vert_spv), sizeof(k_light_frag_spv) };
    h = nk_pcache_fnv1a64(h, n, sizeof n);
    h = nk_pcache_fnv1a64(h, k_vert_spv, sizeof(k_vert_spv));
    h = nk_pcache_fnv1a64(h, k_frag_spv, sizeof(k_frag_spv));
    h = nk_pcache_fnv1a64(h, k_tnl_vert_spv, sizeof(k_tnl_vert_spv));
    h = nk_pcache_fnv1a64(h, k_light_vert_spv, sizeof(k_light_vert_spv));
    h = nk_pcache_fnv1a64(h, k_light_frag_spv, sizeof(k_light_frag_spv));
    return nk_pcache_fnv1a64(h, k_frag_rmw_spv, sizeof(k_frag_rmw_spv));
}

/* How much data the driver's cache holds now (0 if it cannot say). */
static size_t pcache_data_size(void) {
    size_t sz = 0;
    if (!s_pcache || vkGetPipelineCacheData(s_dev, s_pcache, &sz, NULL) != VK_SUCCESS) return 0;
    return sz;
}

static void pcache_open(VkPhysicalDevice pdev) {
    s_pcache_loaded = 0;
    s_pcache_loaded_n = 0;
    s_pcache_file_n = 0;
    s_pcache_held_n = 0;
    s_pcache_loaded_hash = 0;
    s_pcache_creates = 0;
    s_pcache_through = 0;
    s_pcache_create_ns = 0;
    s_pcache_slow = 0;
    s_pcache_slowest_ns = 0;
    s_pcache_name[0] = s_pcache_path[0] = 0;
    const char *mv = getenv("SR_GPU_PIPELINE_CACHE");
    const int mode = pcache_mode_parse(mv);
    if (mode < 0) {
        fprintf(stderr, "gegpu: pipeline cache: refused (SR_GPU_PIPELINE_CACHE=%s: the values are on, 1, off "
                        "and 0): running without it\n", mv);
        return;
    }
    if (!mode) {
        fprintf(stderr, "gegpu: pipeline cache: off (SR_GPU_PIPELINE_CACHE=%s)\n", mv);
        return;
    }
    VkPhysicalDeviceProperties pp;
    vkGetPhysicalDeviceProperties(pdev, &pp);
    memset(&s_pcache_key, 0, sizeof s_pcache_key);
    s_pcache_key.vendor_id = pp.vendorID;
    s_pcache_key.device_id = pp.deviceID;
    s_pcache_key.driver_version = pp.driverVersion;
    memcpy(s_pcache_key.uuid, pp.pipelineCacheUUID, 16);
    s_pcache_key.shader_set = pcache_shader_set();

    /* The folder: <data root>/cache/gegpu, where the data root is SR_USER_DATA_ROOT (the
     * launcher's, so portable mode reaches the game process), or, unset, the platform's
     * per-user cache folder holds gegpu/. A data root that is set but unusable is never
     * replaced by another folder: the run goes without the cache. */
    char dir[4096] = "", root[4096];
    const char sep = nk_platform_path_separator();
    const char *dir_why = NULL;
    const int root_rc = nk_pcache_user_data_root(root, sizeof root);
    if (root_rc > 0) {
        if (snprintf(dir, sizeof dir, "%s%ccache%cgegpu", root, sep, sep) >= (int)sizeof dir)
            dir_why = "the folder's path is too long";
    } else if (root_rc == 0) {
        if (!nk_platform_get_path(NK_PATH_CACHE, root, sizeof root))
            dir_why = "the platform has no cache folder";
        else if (snprintf(dir, sizeof dir, "%s%cgegpu", root, sep) >= (int)sizeof dir)
            dir_why = "the folder's path is too long";
    } else {
        dir_why = "SR_USER_DATA_ROOT is set but is not an absolute folder";
    }
    if (!dir_why && !nk_platform_mkdir_p(dir)) dir_why = "its folder could not be made";
    if (!dir_why && !nk_pcache_file_name(&s_pcache_key, s_pcache_name, sizeof s_pcache_name))
        dir_why = "the file name could not be formed";
    if (!dir_why &&
        snprintf(s_pcache_path, sizeof s_pcache_path, "%s%c%s", dir, sep, s_pcache_name) >= (int)sizeof s_pcache_path)
        dir_why = "the file's path is too long";
    if (dir_why) {
        fprintf(stderr, "gegpu: pipeline cache: unavailable (%s): running without it\n", dir_why);
        s_pcache_name[0] = s_pcache_path[0] = 0;
        return;
    }

    uint8_t *buf = NULL;
    size_t n = 0, dn = 0;
    const uint8_t *data = NULL;
    const char *why = "unknown";
    int have = nk_pcache_read_file(s_pcache_path, &buf, &n, &why) &&
               nk_pcache_check(buf, n, &s_pcache_key, &data, &dn, &why);
    VkPipelineCacheCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
    if (have) { ci.initialDataSize = dn; ci.pInitialData = data; }
    VkResult r = vkCreatePipelineCache(s_dev, &ci, NULL, &s_pcache);
    if (r != VK_SUCCESS && have) {
        have = 0;
        why = "the driver refused its data";
        ci.initialDataSize = 0; ci.pInitialData = NULL;
        r = vkCreatePipelineCache(s_dev, &ci, NULL, &s_pcache);
    }
    if (r != VK_SUCCESS) {
        fprintf(stderr, "gegpu: pipeline cache: unavailable (vkCreatePipelineCache %d): running without it\n", (int)r);
        s_pcache = VK_NULL_HANDLE;
        free(buf);
        return;
    }
    /* A driver may ignore initial data it does not like and still succeed, so what it holds
     * now says whether it took the file: a cache that took it holds at least as much. */
    s_pcache_held_n = pcache_data_size();
    if (have) s_pcache_file_n = dn;
    if (have && s_pcache_held_n >= dn) {
        s_pcache_loaded = 1;
        s_pcache_loaded_n = dn;
        s_pcache_loaded_hash = nk_pcache_fnv1a64(0, data, dn);
        fprintf(stderr, "gegpu: pipeline cache: loaded %zu bytes (%s)\n", dn, s_pcache_name);
    } else if (have) {
        fprintf(stderr, "gegpu: pipeline cache: ignored by the driver (%s: it holds %zu of the file's %zu "
                        "bytes): starting empty; the file is kept unless this run's cache grows past it\n",
                s_pcache_name, s_pcache_held_n, dn);
    } else if (strcmp(why, "none yet") == 0) {
        fprintf(stderr, "gegpu: pipeline cache: none yet (%s): starting empty\n", s_pcache_name);
    } else {
        s_pcache_discards++;
        fprintf(stderr, "gegpu: pipeline cache: discarded %s (%s): starting empty\n", s_pcache_name, why);
    }
    free(buf);
}

/* How much of the driver's data the file at `path` holds now, when it passes every check of this run; else 0. Two runs may end one after the
 * other, and the shorter one must not replace what the longer one wrote. */
static size_t pcache_file_holds(const char *path) {
    uint8_t *buf = NULL;
    const uint8_t *data = NULL;
    size_t n = 0, dn = 0;
    const char *why = NULL;
    if (!nk_pcache_read_file(path, &buf, &n, &why) || !nk_pcache_check(buf, n, &s_pcache_key, &data, &dn, &why)) dn = 0;
    free(buf);
    return dn;
}

/* Writes the cache back when `save` and the driver's data changed, prints the exit line and
 * destroys the cache. The device must be idle. */
static void pcache_close(int save) {
    if (!s_pcache) return;
    char result[160];
    snprintf(result, sizeof result, "not saved");
    size_t sz = 0;
    void *data = NULL;
    if (save) {
        VkResult r = vkGetPipelineCacheData(s_dev, s_pcache, &sz, NULL);
        if (r == VK_SUCCESS && sz) {
            data = malloc(sz);
            r = data ? vkGetPipelineCacheData(s_dev, s_pcache, &sz, data) : VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        const char *why = NULL;
        size_t there = 0;
        if (r != VK_SUCCESS || !data) {
            snprintf(result, sizeof result, "not saved: the driver returned no data (%d)", (int)r);
        } else if (s_pcache_loaded && sz == s_pcache_loaded_n &&
                   nk_pcache_fnv1a64(0, data, sz) == s_pcache_loaded_hash) {
            snprintf(result, sizeof result, "unchanged, %zu bytes", sz);
        } else if (sz <= s_pcache_file_n) {
            /* Never replace a file with less data than it held: the driver ignored the file, or
             * this run made no more than it had, and a short run must not shrink a good cache. */
            snprintf(result, sizeof result, "kept the file's %zu bytes over this run's %zu", s_pcache_file_n, sz);
        } else if ((there = pcache_file_holds(s_pcache_path)) > sz) {
            snprintf(result, sizeof result, "kept another run's %zu bytes over this run's %zu", there, sz);
        } else {
            size_t fn = 0;
            uint8_t *file = nk_pcache_pack(&s_pcache_key, data, sz, &fn);
            if (!file) why = "out of memory or too large";
            if (file && nk_pcache_write_file(s_pcache_path, file, fn, &why))
                snprintf(result, sizeof result, "saved %zu bytes", sz);
            else
                snprintf(result, sizeof result, "not saved: %s", why ? why : "unknown");
            free(file);
        }
    }
    fprintf(stderr, "gegpu: pipeline cache: exit (%s, %s; %lu pipelines created in %.1f ms, the longest %.1f ms, "
            "%lu in play longer than a display period)\n",
            s_pcache_loaded ? "started from the file" : "started empty", result, s_pcache_creates,
            (double)s_pcache_create_ns / 1e6, (double)s_pcache_slowest_ns / 1e6, s_pcache_slow);
    free(data);
    vkDestroyPipelineCache(s_dev, s_pcache, NULL);
    s_pcache = VK_NULL_HANDLE;
}

/* ---- pipelines ------------------------------------------------------------------------ */

static PipeKey pipe_clear_key(uint32_t clear_mode, uint32_t rgb_bits, int write_alpha) {
    /* CLEAR bit 10 alone decides depth writes for every primitive (#3249). */
    const uint8_t depth = (clear_mode & 0x400u) != 0;
    return (PipeKey) {
        .ztest = depth, .zwrite = depth, .zfunc = VK_COMPARE_OP_ALWAYS,
        .cmask = ((clear_mode & 0x100u) ? rgb_bits : 0u)
               | ((clear_mode & 0x200u) && write_alpha ? VK_COLOR_COMPONENT_A_BIT : 0u),
    };
}

/* One vkCreateGraphicsPipelines call took `ns`. The guest's thread waits for it, so one longer than
 * a display period is a late frame, and it is said by name (#4076): a run's log then shows the cause
 * of the stall without SR_PERF_FRAMES. Each pipeline is created once, but a cold cache on a slow driver
 * can still be slow for many: the first PIPE_SLOW_LINES are said, and the exit line counts them all. One
 * gegpu_init makes is waited for before the game starts, and is no late frame. */
#define PIPE_SLOW_LINES 32u
static void pipe_note_create(const PipeKey *k, int rmw, uint64_t ns) {
    s_pcache_create_ns += ns;
    if (ns > s_pcache_slowest_ns) s_pcache_slowest_ns = ns;
    if (!s_ready || ns <= (uint64_t)SR_DISPLAY_PERIOD_US * 1000u) return;
    if (++s_pcache_slow > PIPE_SLOW_LINES) return;
    char key[2u * sizeof(*k) + 1u];
    for (size_t i = 0; i < sizeof(*k); i++) snprintf(key + 2u * i, 3u, "%02x", ((const uint8_t *)k)[i]);
    fprintf(stderr, "gegpu: creating a pipeline took %.1f ms, longer than a display period (%.1f ms): the game "
            "waited for it (key %s, interlock %d)%s\n", (double)ns / 1e6, (double)SR_DISPLAY_PERIOD_US / 1e3, key, rmw,
            s_pcache_slow == PIPE_SLOW_LINES ? "; later ones are only counted" : "");
}

/* ---- discard-free pipelines (SR_GPU_KILL_VARIANTS=1, #2578) ----------------------------------
 *
 * Every pipeline's fragment module holds psp.frag's five discards, and a module that may discard
 * keeps many GPUs from finishing the depth test and write before the shader, also for the draws
 * whose state can never take one. With the switch on, such a draw (frag_may_kill says which) uses a
 * second module with no discard in it. Any other value of the switch, and none, keeps every
 * pipeline as it was: nothing here is made.
 *
 * The second module is the embedded one with each OpKill replaced by OpUnreachable, which tells the
 * driver's compiler that the branch is never taken, so the test in front of it can go too. Both are
 * one-word block terminators, so nothing else in the module moves. A specialization constant would
 * leave the discard in the module and rely on each driver to remove it. The interlock variant
 * (psp_frag_rmw) orders its tests in its own way and has no such module.
 *
 * Stamps: one start line and one exit line, printed only with the switch on. */
enum { SPV_OP_KILL = 252, SPV_OP_UNREACHABLE = 255, SPV_OP_TERMINATE_INVOCATION = 4416,
       SPV_OP_DEMOTE_TO_HELPER = 5380, SPV_HEADER_WORDS = 5 };
static int s_kill_variants = 0;
static unsigned long s_cnt_nokill_pipes = 0;   /* pipelines made without a discard */
static unsigned long long s_cnt_nokill_draws = 0, s_cnt_kill_draws = 0;   /* recorded with and without one */

/* The instructions of module `w` (`n` words) that end a fragment; -1 when it is not well formed. */
static int spv_count_kills(const uint32_t *w, size_t n) {
    int kills = 0;
    if (n < SPV_HEADER_WORDS || w[0] != 0x07230203u) return -1;
    for (size_t i = SPV_HEADER_WORDS; i < n; ) {
        const uint32_t op = w[i] & 0xFFFFu, words = w[i] >> 16;
        if (!words || words > n - i) return -1;
        kills += op == SPV_OP_KILL || op == SPV_OP_TERMINATE_INVOCATION || op == SPV_OP_DEMOTE_TO_HELPER;
        i += words;
    }
    return kills;
}

/* Replaces every OpKill of the well-formed module `w` with OpUnreachable; how many it replaced. */
static int spv_drop_kills(uint32_t *w, size_t n) {
    int dropped = 0;
    for (size_t i = SPV_HEADER_WORDS; i < n; i += w[i] >> 16)
        if (w[i] == ((1u << 16) | SPV_OP_KILL)) {
            w[i] = (1u << 16) | SPV_OP_UNREACHABLE;
            dropped++;
        }
    return dropped;
}

/* Makes the module when the switch asks for it. A module that cannot be made is said once, and the
 * run keeps the ordinary pipelines. */
static void kill_variants_init(void) {
    const char *v = getenv("SR_GPU_KILL_VARIANTS");
    s_kill_variants = 0;
    s_cnt_nokill_pipes = 0;
    s_cnt_nokill_draws = s_cnt_kill_draws = 0;
    if (!v || strcmp(v, "1") != 0) return;
    const size_t n = sizeof(k_frag_spv) / sizeof(k_frag_spv[0]);
    const char *why = NULL;
    uint32_t *w = (uint32_t *)malloc(sizeof(k_frag_spv));
    int dropped = 0;
    if (!w) {
        why = "out of memory";
    } else {
        memcpy(w, k_frag_spv, sizeof(k_frag_spv));
        if (spv_count_kills(w, n) <= 0) why = "the fragment shader has no discard to leave out";
        else if ((dropped = spv_drop_kills(w, n)) == 0 || spv_count_kills(w, n) != 0)
            why = "the fragment shader ends fragments in a way this build does not know";
    }
    if (!why) {
        VkShaderModuleCreateInfo smc = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
        smc.codeSize = sizeof(k_frag_spv); smc.pCode = w;
        if (vkCreateShaderModule(s_dev, &smc, NULL, &s_fs_nokill) != VK_SUCCESS) {
            s_fs_nokill = VK_NULL_HANDLE;
            why = "the driver refused the shader";
        }
    }
    free(w);
    s_kill_variants = why == NULL;
    if (why) fprintf(stderr, "gegpu: discard-free pipelines: unavailable (%s): running without them\n", why);
    else fprintf(stderr, "gegpu: discard-free pipelines: on (SR_GPU_KILL_VARIANTS=1, %d discards left out)\n", dropped);
}

static void kill_variants_release(void) {
    if (s_kill_variants)
        fprintf(stderr, "gegpu: discard-free pipelines: exit (%lu pipelines, %llu batches without a discard, "
                "%llu with one)\n", s_cnt_nokill_pipes, s_cnt_nokill_draws, s_cnt_kill_draws);
    if (s_fs_nokill) vkDestroyShaderModule(s_dev, s_fs_nokill, NULL);
    s_fs_nokill = VK_NULL_HANDLE;
    s_kill_variants = 0;
}

/* Can ge.c's alpha test `atest` (ge_alpha_test_compare: value OP reference, both under the mask)
 * reject some alpha 0-255? It cannot for ALWAYS, for GEQUAL against 0, for LEQUAL against the mask
 * itself (the largest masked value), and for EQUAL under an empty mask. */
static int alpha_test_may_fail(uint32_t atest) {
    const uint32_t mask = (atest >> 16) & 0xFFu, ref = (atest >> 8) & mask;
    switch (atest & 7u) {
        case 1u: return 0;
        case 2u: return mask != 0u;
        case 7u: return ref != 0u;
        case 5u: return ref != mask;
        default: return 1;
    }
}

/* The GpuVert at `at` of `buf`, for a pipe_make pipeline without T&L. One texture plane per vertex (tri_uvq): the first
 * vertex reads all three as flat attributes. The other two fetch unused words up to two vertices past the draw, so
 * every such buffer has two to spare. */
static void bind_vertices(VkCommandBuffer cmd, VkBuffer buf, VkDeviceSize at) {
    const VkDeviceSize offsets[3] = { at, at + sizeof(GpuVert), at + 2 * sizeof(GpuVert) };
    const VkBuffer buffers[3] = { buf, buf, buf };
    vkCmdBindVertexBuffers(cmd, 0, 3, buffers, offsets);
}

/* Can the fragment shader discard a fragment of a draw with these constants, whatever its vertices
 * and texels are? Decided from the PSP state alone, test by test in ge.c's order; anything not
 * proven harmless answers 1.
 *  - Depth range (ge.c zrange_ok, transform mode, clear mode too): harmless only over the whole
 *    0-65535. With depth=32 a leaning depth test (PipeKey.zbias) may carry the depth past the ends.
 *  - Alpha test (alpha_test), outside clear mode: alpha_test_may_fail.
 *  - Color test (color_test), outside clear mode: F_CTEST is set for every function but ALWAYS.
 *  - Stencil test (stencil_test_pass): a fragment that fails it is dropped only when the
 *    stencil-fail op keeps the stencil (op 0); any other op stores.
 *  - Logic operations never drop a fragment, but such a batch reads its destination in a way of its
 *    own and keeps the ordinary module.
 *  - A level of detail per fragment, transform mode: lod_span_q drops what clipping adds to a triangle.
 * The depth test is the pipeline's in both modules. */
static int frag_may_kill(const PushPC *pc, const PipeKey *k) {
    const uint32_t flags = (uint32_t)pc->cfg[0] >> 8;
    if ((flags & F_PERSP) && (pc->cfg[2] > 0 || pc->cfg[3] < 65535 || k->zbias)) return 1;
    if (!(flags & F_CLEAR)) {
        if (alpha_test_may_fail((uint32_t)pc->cfg[1])) return 1;
        if (flags & F_CTEST) return 1;
    }
    if ((flags & F_STENCIL) && ((uint32_t)pc->bl[2] & 7u) != 1u && ((uint32_t)pc->bl[3] & 7u) == 0u) return 1;
    if (((uint32_t)pc->bl[0] >> 28) & 1u) return 1;   /* BL_LOGIC */
    if ((flags & (F_PERSP | F_LODFRAG)) == (F_PERSP | F_LODFRAG)) return 1;
    return 0;
}

/* The key batch state (`key`, `pc`) is recorded with, and the count of the choice. */
static PipeKey kill_variant_key(const PipeKey *key, const PushPC *pc) {
    PipeKey k = *key;
    if (!s_kill_variants || key->light) return k;   /* the light's shader has no discard-free form */
    k.nokill = (uint8_t)!frag_may_kill(pc, key);
    if (k.nokill) s_cnt_nokill_draws++;
    else s_cnt_kill_draws++;
    return k;
}

/* What the interlock's shader takes from the batch's key with the push constants, in the half of cfg.z the depth
 * range leaves free (psp.frag): the write mask, since its pass has no colour attachment, and for a shader-depth
 * run the depth function and write, since that run's pipeline tests no depth. */
static void rmw_pc(PushPC *pc, const PipeKey *k) {
    uint32_t cmask = k->cmask, zfunc = k->zfunc, zwrite = k->zwrite != 0;
#if SR_GPU_DSTREAD_MUTANT == 1
    cmask = 0;
#elif SR_GPU_DSTREAD_MUTANT == 13
    zfunc = VK_COMPARE_OP_ALWAYS;
#elif SR_GPU_DSTREAD_MUTANT == 17
    zwrite = 1;
#endif
    pc->cfg[2] = (int32_t)(((uint32_t)pc->cfg[2] & 0xFFFFu) | cmask << 16 | zfunc << 20 | zwrite << 23);
}

/* A key's depth and blend state. The pipeline is made with it, or the command buffer gets it
 * (dyn_state_record): one place, so both ways draw the same. */
static VkPipelineDepthStencilStateCreateInfo key_depth(const PipeKey *k, int rmw) {
    VkPipelineDepthStencilStateCreateInfo ds = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    ds.depthTestEnable = k->ztest && rmw != 2;
#if SR_GPU_DSTREAD_MUTANT == 5
    if (rmw) ds.depthTestEnable = VK_FALSE;
#endif
    ds.depthWriteEnable = k->zwrite && rmw != 2;
    ds.depthCompareOp = (VkCompareOp)k->zfunc;
    return ds;
}

static VkPipelineColorBlendAttachmentState key_blend(const PipeKey *k) {
    VkPipelineColorBlendAttachmentState ba = {0};
    ba.blendEnable = k->blend_on;
    ba.srcColorBlendFactor = (VkBlendFactor)k->srcf;
    ba.dstColorBlendFactor = (VkBlendFactor)k->dstf;
    ba.colorBlendOp = (VkBlendOp)k->eq;
    /* PSP: dst alpha = clamp(sa + da); a constant stencil of 0 (stencil_fixed_alpha) stores 0 */
    ba.srcAlphaBlendFactor = k->azero ? VK_BLEND_FACTOR_ZERO : VK_BLEND_FACTOR_ONE;
    ba.dstAlphaBlendFactor = k->azero ? VK_BLEND_FACTOR_ZERO : VK_BLEND_FACTOR_ONE;
    ba.alphaBlendOp = VK_BLEND_OP_ADD;
    ba.colorWriteMask = k->cmask;
    return ba;
}

/* ---- blend, culling and depth set while recording (#4076) ----------------------------------------
 *
 * A pipeline that no cache holds takes the driver a few hundred milliseconds, and the guest waits for
 * it at the first draw that needs it. With VK_EXT_extended_dynamic_state and _state3 (sdl3vk.c says when
 * the device has them on) most of a key is no part of the pipeline: every batch that takes one shader pair
 * shares one pipeline, gegpu_init makes the ones a game can need before it starts, and dyn_state_record
 * gives each batch its state. What stays in the key: the shader modules (tnl, nokill, light) and whether depth is
 * biased. A device with the first extension alone (s_dyn_state 1) keeps the blending and the write mask in the key too, and what
 * such a pipeline costs at a state's first draw is special_first's business. SR_GPU_DYNAMIC_STATE=0 keeps a pipeline per state. */
static int s_dyn_state = 0;
static PFN_vkCmdSetCullModeEXT s_set_cull;
static PFN_vkCmdSetDepthTestEnableEXT s_set_ztest;
static PFN_vkCmdSetDepthWriteEnableEXT s_set_zwrite;
static PFN_vkCmdSetDepthCompareOpEXT s_set_zfunc;
static PFN_vkCmdSetColorBlendEnableEXT s_set_blend_on;
static PFN_vkCmdSetColorBlendEquationEXT s_set_blend;
static PFN_vkCmdSetColorWriteMaskEXT s_set_cmask;

static void dyn_state_init(int device_sets) {
    s_set_cull     = (PFN_vkCmdSetCullModeEXT)vkGetDeviceProcAddr(s_dev, "vkCmdSetCullModeEXT");
    s_set_ztest    = (PFN_vkCmdSetDepthTestEnableEXT)vkGetDeviceProcAddr(s_dev, "vkCmdSetDepthTestEnableEXT");
    s_set_zwrite   = (PFN_vkCmdSetDepthWriteEnableEXT)vkGetDeviceProcAddr(s_dev, "vkCmdSetDepthWriteEnableEXT");
    s_set_zfunc    = (PFN_vkCmdSetDepthCompareOpEXT)vkGetDeviceProcAddr(s_dev, "vkCmdSetDepthCompareOpEXT");
    s_set_blend_on = (PFN_vkCmdSetColorBlendEnableEXT)vkGetDeviceProcAddr(s_dev, "vkCmdSetColorBlendEnableEXT");
    s_set_blend    = (PFN_vkCmdSetColorBlendEquationEXT)vkGetDeviceProcAddr(s_dev, "vkCmdSetColorBlendEquationEXT");
    s_set_cmask    = (PFN_vkCmdSetColorWriteMaskEXT)vkGetDeviceProcAddr(s_dev, "vkCmdSetColorWriteMaskEXT");
    s_dyn_state = !(s_set_cull && s_set_ztest && s_set_zwrite && s_set_zfunc) ? 0
                  : device_sets == 2 && !(s_set_blend_on && s_set_blend && s_set_cmask) ? 1 : device_sets;
    fprintf(stderr, "gegpu: pipelines: %s\n", s_dyn_state == 2 ? "one per shader (blend, culling and depth are set while recording)"
                    : s_dyn_state ? "one per way to blend (culling and depth are set while recording)" : "one per PSP state");
}

/* The key of the pipeline that draws `k`. `rmw` is pipe_make's. What rmw_pc hands over is in none of them. Fixed-function
 * MIN and MAX ignore both RGB factors, so those draws share a pipeline; alpha still uses the separate ADD state. */
static PipeKey pipe_shared_key(const PipeKey *k, int rmw) {
    /* The interlock's shader has no discard-free form (kill_variant_key never sets it for one). */
    if (s_dyn_state == 2) return (PipeKey){ .tnl = k->tnl, .light = k->light, .zbias = k->zbias != 0, .nokill = rmw ? 0 : k->nokill, .dyn = 2 };
    PipeKey d = *k;
    if (rmw) d.nokill = 0;
    if (d.blend_on && (d.eq == VK_BLEND_OP_MIN || d.eq == VK_BLEND_OP_MAX)) d.srcf = d.dstf = VK_BLEND_FACTOR_ONE;
    if (rmw) d.cmask = 0;
    if (rmw == 2 || s_dyn_state) d.ztest = d.zwrite = d.zfunc = 0;
    if (s_dyn_state) {
        if (!d.blend_on) d.srcf = d.dstf = d.eq = 0;
        d.cull = 0;
        d.zbias = k->zbias != 0;
        d.dyn = 1;
    }
    return d;
}

/* What the command buffer holds of it. A new render pass starts unknown, as BatchCommandState does. */
typedef struct { PipeKey key; int known; } DynState;

/* Sets what batch state `k` needs and `s` doesn't hold yet, after the pipeline is bound. The passes never mix the
 * three kinds of `rmw`, so no bind takes a value back that was set here. */
static void dyn_state_record(VkCommandBuffer cmd, DynState *s, const PipeKey *k, int rmw) {
    const PipeKey *o = &s->key;
    const int all = !s->known;
    if (all || o->cull != k->cull) s_set_cull(cmd, k->cull);
    if (rmw != 2) {
        const VkPipelineDepthStencilStateCreateInfo ds = key_depth(k, rmw);
        if (all || o->ztest != k->ztest) s_set_ztest(cmd, ds.depthTestEnable);
        if (all || o->zwrite != k->zwrite) s_set_zwrite(cmd, ds.depthWriteEnable);
        if (all || o->zfunc != k->zfunc) s_set_zfunc(cmd, ds.depthCompareOp);
    }
    if (!rmw && s_dyn_state == 2) {
        const VkPipelineColorBlendAttachmentState ba = key_blend(k);
        if (all || o->blend_on != k->blend_on) s_set_blend_on(cmd, 0, 1, &ba.blendEnable);
        if (all || o->srcf != k->srcf || o->dstf != k->dstf || o->eq != k->eq || o->azero != k->azero) {
            const VkColorBlendEquationEXT eq = { ba.srcColorBlendFactor, ba.dstColorBlendFactor, ba.colorBlendOp,
                                                 ba.srcAlphaBlendFactor, ba.dstAlphaBlendFactor, ba.alphaBlendOp };
            s_set_blend(cmd, 0, 1, &eq);
        }
        if (all || o->cmask != k->cmask) s_set_cmask(cmd, 0, 1, &ba.colorWriteMask);
    }
    s->key = *k;
    s->known = 1;
}

/* The words a special pipeline holds as constants, in the order of psp.frag's constant_id 4 to 11 (special_key). */
enum { SPW_CFG_X, SPW_CFG_Y, SPW_BL_X, SPW_BL_Y, SPW_BL_Z, SPW_BL_W, SPW_NEED, SPW_CFG_Z, SPECIAL_WORDS };

#ifdef SR_GPU_COHERENCE_SELFTEST
static unsigned s_selftest_pipe_flagged;   /* how often the driver was told not to compile (pipe_from_caches) */
#endif

/* `rmw`: the RMW variant (#2109): psp_frag_rmw, no colour attachment, the depth-only pass and the
 * storage-image set 2. 1 tests depth in the pipeline, early; 2 (a shader-depth run) leaves the pipeline's
 * depth test off and has the shader test it (k_ztest, its specialization constant). `special`: the SPECIAL_WORDS
 * of a special pipeline, NULL for a general one. This one only calls the
 * driver: it reads objects gegpu_init made and writes no renderer state, so the start-up check may use
 * it beside the renderer's caches and counters. */
static VkResult pipe_make(const PipeKey *k, int rmw, const int32_t *special, VkPipelineCache cache, int ask, VkPipeline *out) {
    VkPipelineShaderStageCreateInfo st[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO },
    };
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;   st[0].module = k->tnl ? s_vs_tnl : k->light ? s_vs_light : s_vs; st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = rmw ? s_fs_rmw : k->light ? s_fs_light : k->nokill ? s_fs_nokill : s_fs; st[1].pName = "main";
    int32_t consts[2 + SPECIAL_WORDS] = { rmw == 2, special != NULL };   /* psp.frag constant_id 0 k_ztest, 3 k_special, ... */
    VkSpecializationMapEntry entries[2 + SPECIAL_WORDS];
    for (uint32_t i = 0; i < 2u + SPECIAL_WORDS; i++)
        entries[i] = (VkSpecializationMapEntry){ i ? i + 2u : 0u, i * (uint32_t)sizeof consts[0], sizeof consts[0] };
    if (special) memcpy(consts + 2, special, SPECIAL_WORDS * sizeof consts[0]);
    const VkSpecializationInfo spec = { special ? 2u + SPECIAL_WORDS : 1u, entries, sizeof consts, consts };
    if (rmw || special) st[1].pSpecializationInfo = &spec;

    VkVertexInputBindingDescription bind[4];
    for (uint32_t i = 0; i < 3; i++)
        bind[i] = (VkVertexInputBindingDescription){ i, sizeof(GpuVert), VK_VERTEX_INPUT_RATE_VERTEX };
    bind[3] = (VkVertexInputBindingDescription){ 3, sizeof(GpuLightVert), VK_VERTEX_INPUT_RATE_VERTEX };   /* k->light */
    VkVertexInputAttributeDescription at[15] = {
        { 0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0 },
        { 1, 0, VK_FORMAT_R32G32_SFLOAT,       16 },
        { 2, 0, VK_FORMAT_R32_SFLOAT,          24 },
        { 3, 0, VK_FORMAT_R8G8B8A8_UNORM,      28 },
        { 4, 0, VK_FORMAT_R32G32B32A32_UINT, (uint32_t)offsetof(GpuVert, box) },
        { 5, 0, VK_FORMAT_R8G8B8A8_UNORM,      (uint32_t)offsetof(GpuVert, highlight) },
        { 6, 0, VK_FORMAT_R32G32B32A32_UINT, (uint32_t)offsetof(GpuVert, plane) },
        { 7, 1, VK_FORMAT_R32G32B32A32_UINT, (uint32_t)offsetof(GpuVert, plane) },
        { 8, 2, VK_FORMAT_R32G32B32A32_UINT, (uint32_t)offsetof(GpuVert, plane) },
        { 9, 3, VK_FORMAT_R32G32B32_SFLOAT,  (uint32_t)offsetof(GpuLightVert, at.pos) },
        { 10, 3, VK_FORMAT_R32G32B32_SFLOAT, (uint32_t)offsetof(GpuLightVert, at.nrm) },
        { 11, 3, VK_FORMAT_R8G8B8A8_UNORM,   (uint32_t)offsetof(GpuLightVert, at.rgba) },
        { 12, 3, VK_FORMAT_R8G8B8A8_UNORM,   (uint32_t)offsetof(GpuLightVert, at.face) },
        { 13, 3, VK_FORMAT_R32_UINT,         (uint32_t)offsetof(GpuLightVert, lamps) },
        { 14, 3, VK_FORMAT_R32_SFLOAT,       (uint32_t)offsetof(GpuLightVert, rw) },
    };
    /* GeTnlVtx for psp_tnl.vert */
    VkVertexInputBindingDescription tbind = { 0, sizeof(GeTnlVtx), VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription tat[7] = {
        { 0, 0, VK_FORMAT_R32G32B32_SFLOAT,    (uint32_t)offsetof(GeTnlVtx, x) },
        { 1, 0, VK_FORMAT_R32G32B32_SFLOAT,    (uint32_t)offsetof(GeTnlVtx, nx) },
        { 2, 0, VK_FORMAT_R32G32_SFLOAT,       (uint32_t)offsetof(GeTnlVtx, u) },
        { 3, 0, VK_FORMAT_R8G8B8A8_UINT,       (uint32_t)offsetof(GeTnlVtx, rgba) },
        { 4, 0, VK_FORMAT_R32G32B32A32_SFLOAT, (uint32_t)offsetof(GeTnlVtx, w) },
        { 5, 0, VK_FORMAT_R32G32B32A32_SFLOAT, (uint32_t)offsetof(GeTnlVtx, w) + 16u },
        { 6, 0, VK_FORMAT_R32_UINT,            (uint32_t)offsetof(GeTnlVtx, param) },
    };
    VkPipelineVertexInputStateCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    vi.vertexBindingDescriptionCount = k->tnl ? 1u : k->light ? 4u : 3u;
    vi.pVertexBindingDescriptions = k->tnl ? &tbind : bind;
    vi.vertexAttributeDescriptionCount = k->tnl ? 7u : k->light ? 15u : 9u;
    vi.pVertexAttributeDescriptions = k->tnl ? tat : at;

    VkPipelineInputAssemblyStateCreateInfo ia = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkPipelineViewportStateCreateInfo vp = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    vp.viewportCount = 1; vp.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo rs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = k->cull;
    /* raster_tri keeps POSITIVE cross product in y-down screen coords; Vulkan's signed
     * area has the opposite sign convention, so those triangles are Vulkan-"clockwise". */
    rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
    rs.lineWidth = 1.0f;
    if (k->zbias) rs.depthBiasEnable = VK_TRUE;   /* depth=32 (s_depth32): depth_lean sets it, never with depth writes */

    VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    const VkPipelineDepthStencilStateCreateInfo ds = key_depth(k, rmw);
    const VkPipelineColorBlendAttachmentState ba = key_blend(k);
    VkPipelineColorBlendStateCreateInfo cb = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    cb.attachmentCount = rmw ? 0u : 1u; cb.pAttachments = rmw ? NULL : &ba;

    VkDynamicState dyn[11] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS };
    VkPipelineDynamicStateCreateInfo dn = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    dn.dynamicStateCount = 3; dn.pDynamicStates = dyn;
    if (k->zbias) dyn[dn.dynamicStateCount++] = VK_DYNAMIC_STATE_DEPTH_BIAS;
    if (k->dyn) dyn[dn.dynamicStateCount++] = VK_DYNAMIC_STATE_CULL_MODE_EXT;   /* what dyn_state_record sets */
    if (k->dyn && rmw != 2) {
        dyn[dn.dynamicStateCount++] = VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE_EXT;
        dyn[dn.dynamicStateCount++] = VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE_EXT;
        dyn[dn.dynamicStateCount++] = VK_DYNAMIC_STATE_DEPTH_COMPARE_OP_EXT;
    }
    if (k->dyn == 2 && !rmw) {
        dyn[dn.dynamicStateCount++] = VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT;
        dyn[dn.dynamicStateCount++] = VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT;
        dyn[dn.dynamicStateCount++] = VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT;
    }

    VkGraphicsPipelineCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    pci.stageCount = 2; pci.pStages = st;
    pci.pVertexInputState = &vi; pci.pInputAssemblyState = &ia;
    pci.pViewportState = &vp; pci.pRasterizationState = &rs;
    pci.pMultisampleState = &ms; pci.pDepthStencilState = &ds;
    pci.pColorBlendState = &cb; pci.pDynamicState = &dn;
    pci.layout = rmw ? s_playout_rmw : s_playout; pci.renderPass = rmw ? s_rp_rmw : s_rp;
    if (ask) pci.flags = VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT_EXT;
#ifdef SR_GPU_COHERENCE_SELFTEST
    if (pci.flags & VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT_EXT) s_selftest_pipe_flagged++;
#endif

    return vkCreateGraphicsPipelines(s_dev, cache, 1, &pci, NULL, out);
}

/* What one more general pipeline costs this driver, when it has compiled the shader before. Qualcomm's keeps the compiled shader: a
 * millisecond. Intel's compiles the whole shader again, about a second (s_general_dear): then a new state starts with a pipeline of its own
 * (special_first). A quick creation proves nothing, because a cache may have answered; a slow one does, unless a worker was inside the
 * driver, which may let the two take turns, or the system let the game wait. Two slow ones in a row settle it, and a file beside the pipeline
 * cache keeps that for later starts, whose caches would hide it. A new driver or another shader makes the file void, as it does the caches. */
static int s_general_dear = 0;
static int s_general_known = 0;            /* an earlier start found that out */
static atomic_int s_general_quick;         /* quick ones in a row that the worker had to compile (general_made) */
static int s_cache_control = 0;            /* the driver can be asked for a pipeline that needs no compiling (sdl3vk.h cache_control) */
static uint64_t s_general_ns = 0;          /* how long one takes, when dear */
static uint64_t s_general_slow_ns = 0;     /* the last one, if it was slow */
static atomic_int s_pipe_workers;          /* workers inside the driver now, */
static atomic_uint s_pipe_worker_jobs;     /* and how often one went in */
static int s_special_due = 0;              /* entries the worker has not been told of (special_wake) */
#define GENERAL_DEAR_NS 50000000u
#ifdef SR_GPU_COHERENCE_SELFTEST
static int s_selftest_general_still;       /* the times settle nothing: a busy computer must not change what a case has set */
#endif

static void pipe_worker_enters(void) { atomic_fetch_add(&s_pipe_worker_jobs, 1u); atomic_fetch_add(&s_pipe_workers, 1); }
static void pipe_worker_leaves(void) { atomic_fetch_sub(&s_pipe_workers, 1); }

static int pipe_shader_known(const PipeKey *k, int rmw) {
    if (rmw) return s_rmw_pipe_n[rmw - 1] > 0;
    for (int i = 0; i < s_pipe_n; i++)
        if (s_pipes[i].key.tnl == k->tnl && s_pipes[i].key.nokill == k->nokill && s_pipes[i].key.light == k->light) return 1;
    return 0;
}

static int general_file(char *path, size_t n) {
    const size_t dir = strlen(s_pcache_path) - strlen(s_pcache_name);
    return s_pcache && snprintf(path, n, "%.*sgegpu-%08x-%08x.vkpd", (int)dir, s_pcache_path, (unsigned)s_pcache_key.vendor_id,
                                (unsigned)s_pcache_key.device_id) < (int)n;
}

/* What an earlier start found out. Before gegpu_init makes its first pipeline. */
static void general_load(void) {
    char path[4200];
    uint8_t *buf = NULL;
    size_t n = 0;
    const char *why = NULL;
    s_general_dear = 0;
    s_general_ns = s_general_slow_ns = 0;
    atomic_store(&s_general_quick, 0);
    if (general_file(path, sizeof path) && nk_pcache_read_file_max(path, &buf, &n, &why, NK_PCACHE_HEADER + 4u))
        s_general_ns = (uint64_t)nk_pdear_check(buf, n, &s_pcache_key) * 1000000u;
    s_general_dear = s_general_known = s_general_ns != 0;
    free(buf);
}

static void general_save(void) {   /* where this fails, a later start finds out again */
    char path[4200];
    size_t n = 0;
    const char *why = NULL;
    uint8_t *file = nk_pdear_pack(&s_pcache_key, (uint32_t)(s_general_ns / 1000000u), &n);
    if (file && general_file(path, sizeof path)) (void)nk_pcache_write_file(path, file, n, &why);
    free(file);
}

/* A general pipeline took `ns`. `known`: the driver had compiled its shader before. `alone`: no worker was in the driver when it began, and
 * `jobs` had gone in until then. Nobody asks where one pipeline serves all states. */
static void general_timed(uint64_t ns, int known, int alone, unsigned jobs) {
#ifdef SR_GPU_COHERENCE_SELFTEST
    if (s_selftest_general_still) return;
#endif
    if (s_general_dear || s_dyn_state == 2 || !known || !alone || jobs != atomic_load(&s_pipe_worker_jobs)) return;
    const uint64_t last = s_general_slow_ns;
    s_general_slow_ns = ns > GENERAL_DEAR_NS ? ns : 0;
    if (!last || !s_general_slow_ns) return;
    s_general_dear = 1;
    s_general_ns = ns < last ? ns : last;
    general_save();
}

/* The worker made a general pipeline in `ns`. special_general_awaited had asked the driver, and no cache held it, so its time does prove
 * something: two quick ones in a row show that the slow ones were the system's doing. general_dear, on the game's thread, then takes the
 * verdict back, in the file too. */
static void general_made(uint64_t ns) {
    if (ns >= GENERAL_DEAR_NS) atomic_store(&s_general_quick, 0);
    else if (s_cache_control) atomic_fetch_add(&s_general_quick, 1);
}
static int general_dear(void) {
    if (!s_general_dear || atomic_load(&s_general_quick) < 2) return s_general_dear;
    atomic_store(&s_general_quick, 0);
    s_general_dear = 0;
    s_general_ns = s_general_slow_ns = 0;
    general_save();
    return 0;
}

static int s_pipe_ask = 0;                 /* pipe_from_caches is asking */
#ifdef SR_GPU_COHERENCE_SELFTEST
static int s_selftest_pipe_ask;            /* what the caches answer: 0 the driver says, 1 they hold every pipeline, -1 none */
static unsigned s_selftest_pipe_asked, s_selftest_pipe_had;   /* how often they were asked, and had it */
static int s_selftest_create_due;          /* entries held back from the worker while the last pipeline was made (special_wake) */
#endif

/* pipe_make through the open cache, counted and timed. VK_NULL_HANDLE without a word where pipe_from_caches asks and the driver would
 * have to compile. */
static VkPipeline pipe_create(const PipeKey *k, int rmw) {
    uint64_t profile_started = cpu_profile_now();
    VkPipeline p = VK_NULL_HANDLE;
    uint64_t perf_started = sr_perf_now_ns();
    const unsigned jobs = atomic_load(&s_pipe_worker_jobs);
    const int alone = !atomic_load(&s_pipe_workers);
    const uint64_t create_started = SDL_GetTicksNS();
#ifdef SR_PCACHE_SELFTEST_NULL_MUTANT
    /* gpu-coherence-pcache-mutant: pipelines bypass the cache; pipeline-cache-cold must fail. */
    const VkPipelineCache cache = VK_NULL_HANDLE;
#else
    const VkPipelineCache cache = s_pcache;
#endif
    int ask = s_pipe_ask;
#ifdef SR_GPU_COHERENCE_SELFTEST
    s_selftest_pipe_asked += ask != 0;
    if (ask && s_selftest_pipe_ask < 0) return VK_NULL_HANDLE;
    if (s_selftest_pipe_ask > 0) ask = 0;
    s_selftest_create_due = s_special_due;
#endif
    VkResult r =
#ifdef SR_GPU_COHERENCE_SELFTEST
        !s_pipe_ask && s_selftest_pipeline_create_fail ? (s_selftest_pipeline_create_fail = 0, VK_ERROR_OUT_OF_HOST_MEMORY) :
#endif
        pipe_make(k, rmw, NULL, cache, ask, &p);
    if (r == VK_PIPELINE_COMPILE_REQUIRED_EXT) return VK_NULL_HANDLE;
    uint64_t create_ns = SDL_GetTicksNS() - create_started;
#ifdef SR_GPU_COHERENCE_SELFTEST
    if (s_selftest_pipeline_create_ns && !s_pipe_ask) { create_ns = s_selftest_pipeline_create_ns; s_selftest_pipeline_create_ns = 0; }
    s_selftest_pipe_had += s_pipe_ask != 0 && r == VK_SUCCESS;
#endif
    pipe_note_create(k, rmw, create_ns);
    if (r == VK_SUCCESS) general_timed(create_ns, pipe_shader_known(k, rmw), alone, jobs);
    if (r == VK_SUCCESS) {
        s_pcache_creates++;
        if (cache != VK_NULL_HANDLE && cache == s_pcache) s_pcache_through++;   /* the handle the call took */
    }
    if (perf_started) sr_perf_vulkan_pipeline(perf_started);
    if (ge_vk_failed(r, "vkCreateGraphicsPipelines"))
        fprintf(stderr, "gegpu: pipeline create failed: %d\n", (int)r);
    if (s_cpu_profile) {
        cpu_profile_add(GEGPU_CPU_PIPELINE_CREATE, profile_started);
        if (r == VK_SUCCESS) s_cpu_profile_stats.pipeline_creations++;
    }
    return p;
}

/* A pipeline cache's index: open addressing over FNV-1a of the key, each slot an entry number + 1
 * (0: empty), its capacity a power of two at least twice the slots it holds, so a lookup costs a
 * few key compares however many pipelines the run has made. A slot names an entry by number and
 * a hit compares that entry's key, so a slot left by entries dropped from the cache only costs a
 * probe; the next growth rebuilds the index from the entries alone. */
typedef struct { int *slot; uint32_t cap, used; } PipeIndex;
static PipeIndex s_pipe_idx, s_rmw_pipe_idx[2];

static uint32_t pipe_key_hash(const PipeKey *k) {
    const uint64_t h = nk_pcache_fnv1a64(0, k, sizeof(*k));
    return (uint32_t)(h ^ (h >> 32));
}

static int pipe_index_find(const PipeIndex *ix, const PipeEnt *ents, int n, const PipeKey *k) {
    if (!ix->cap) return -1;
    const uint32_t mask = ix->cap - 1u;
    for (uint32_t i = pipe_key_hash(k) & mask, probes = 0; probes < ix->cap; i = (i + 1u) & mask, probes++) {
        const int s = ix->slot[i];
        if (!s) return -1;
        if (s <= n && !memcmp(&ents[s - 1].key, k, sizeof(*k))) return s - 1;
    }
    return -1;
}

static void pipe_index_put(PipeIndex *ix, const PipeKey *k, int entry) {
    const uint32_t mask = ix->cap - 1u;
    uint32_t i = pipe_key_hash(k) & mask;
    while (ix->slot[i]) i = (i + 1u) & mask;
    ix->slot[i] = entry + 1;
    ix->used++;
}

/* Room for one more slot; 0 when the index cannot grow (the caller makes no pipeline). */
static int pipe_index_reserve(PipeIndex *ix, const PipeEnt *ents, int n) {
    if (ix->cap && (ix->used + 1u) * 2u <= ix->cap) return 1;
    uint32_t cap = 64u;
    while (cap < ((uint32_t)n + 1u) * 2u) cap *= 2u;
    int *slot = (int *)calloc(cap, sizeof(*slot));
    if (!slot) return 0;
    free(ix->slot);
    ix->slot = slot; ix->cap = cap; ix->used = 0;
    for (int i = 0; i < n; i++) pipe_index_put(ix, &ents[i].key, i);
    return 1;
}

static void pipe_index_free(PipeIndex *ix) {
    free(ix->slot);
    ix->slot = NULL; ix->cap = ix->used = 0;
}

/* ---- pipelines made ahead (SR_GPU_PREWARM=1, #2578) -------------------------------------------
 *
 * The pipeline cache makes a pipeline quick to build again, but the first draw that needs one still
 * waits for that build. With the switch on, the keys of the pipelines this title used are kept beside
 * the cache (nk_pkeys_*, one list per device and SR_DISC_ID), and at the next start one worker thread
 * makes them while the game loads.
 *
 *   SR_GPU_PREWARM     1: on. Anything else, or unset: off, and no list is read or written.
 *   SR_GPU_NO_PREWARM  1: off, whatever SR_GPU_PREWARM says.
 *
 * The hand-over: each job has one atomic state. The worker claims a queued job (QUEUED to MAKING),
 * makes its pipeline and publishes it (DONE, release). A draw that misses the pipeline table looks for
 * its key here: a DONE pipeline is taken into the table, a QUEUED job is claimed away from the worker,
 * and for one still MAKING the draw makes its own, as without the switch. Neither side ever waits; the
 * worker's late pipeline is destroyed at shutdown, after the join.
 *
 * Vulkan's rules (the registry's externsync marks, 1.3.275): vkCreateGraphicsPipelines may run on two
 * threads with one VkPipelineCache unless the cache was made with EXTERNALLY_SYNCHRONIZED
 * (VUID-vkCreateGraphicsPipelines-pipelineCache-02876); this one is not. Destroying the cache needs
 * external synchronization, and so do the modules, layouts and render passes the worker reads:
 * gegpu_shutdown joins it first. A run that ends by exit() joins it in prewarm_open's atexit handler.
 *
 * The list is data from a file. After the header's checks (pipeline_cache.h) every field of every key
 * is checked (prewarm_rec_valid), and one bad key refuses the list. A refused list is one line, never
 * an error; the run then writes its own. A key this run has no use for (another destination-read path,
 * no GPU T&L, no discard-free module, no light for every pixel, 16-bit depth) is not made, and stays in the list. */
enum { PREWARM_QUEUED, PREWARM_MAKING, PREWARM_DONE, PREWARM_FAILED, PREWARM_TAKEN };
/* One record of the list. `rmw` is pipe_make's: 0 the ordinary pipeline, 1 and 2 the interlock's. */
typedef struct { PipeKey key; uint8_t rmw; } PrewarmRec;
_Static_assert(sizeof(PrewarmRec) == sizeof(PipeKey) + 1u, "a record has no padding: it is written as bytes");
_Static_assert(sizeof(PipeKey) == 15u, "a new PipeKey field needs its range in prewarm_rec_valid");
typedef struct { PrewarmRec rec; atomic_int state; VkPipeline pipe; } PrewarmJob;
static int s_prewarm = 0;                      /* on: the list is written at shutdown */
static PrewarmJob *s_prewarm_jobs = NULL;      /* the loaded list, in its order */
static int s_prewarm_n = 0;
static SDL_Thread *s_prewarm_thread = NULL;
static atomic_int s_prewarm_stop;              /* the worker leaves before its next job */
static uint64_t s_prewarm_ns = 0;              /* the worker's: read after the join */
static int s_prewarm_made = 0;
static unsigned long s_prewarm_used = 0;       /* pipelines draws took */
static unsigned long s_prewarm_late = 0;       /* draws that came first and made their own */
static unsigned long s_prewarm_discards = 0;   /* lists refused (selftest) */
static char s_prewarm_path[4096];
#ifdef SR_GPU_COHERENCE_SELFTEST
static atomic_int s_selftest_prewarm_hold;     /* 1: the worker stands in MAKING; it answers with 2 */
#endif

static int prewarm_rec_valid(const PrewarmRec *r) {
    const PipeKey *k = &r->key;
    if (k->blend_on > 1u || k->ztest > 1u || k->zwrite > 1u || k->tnl > 1u || k->azero > 1u || k->nokill > 1u ||
        k->light > 1u || (k->light && (k->tnl || k->nokill || r->rmw))) return 0;
    if (k->srcf > VK_BLEND_FACTOR_SRC_ALPHA_SATURATE || k->dstf > VK_BLEND_FACTOR_SRC_ALPHA_SATURATE) return 0;
    if (k->eq > VK_BLEND_OP_MAX || k->zfunc > VK_COMPARE_OP_ALWAYS || k->cull > VK_CULL_MODE_FRONT_AND_BACK) return 0;
    if (k->cmask > 15u || k->zbias > 2u || (k->zbias && k->zwrite) || r->rmw > 2u || k->dyn > 2u) return 0;
    if (k->dyn && (k->cull || k->ztest || k->zwrite || k->zfunc || k->zbias > 1u)) return 0;        /* pipe_shared_key */
    if (k->dyn == 2u && (k->blend_on || k->srcf || k->dstf || k->eq || k->cmask || k->azero)) return 0;
    if (r->rmw && (k->cmask || (r->rmw == 2u && (k->ztest || k->zwrite || k->zfunc)))) return 0;    /* the same */
    return !r->rmw || (!k->blend_on && !k->nokill);     /* rmw_refuses, kill_variant_key */
}

/* Can this run draw with the pipeline? What pipe_make would need is there, and a draw may ask for it. */
static int prewarm_rec_useful(const PrewarmRec *r) {
    if (r->key.dyn != s_dyn_state) return 0;
    if (r->rmw && (!s_dst_interlock || (r->rmw == 2 && s_depth32))) return 0;
    if (r->key.tnl && !s_vs_tnl) return 0;
    if (r->key.nokill && !s_kill_variants) return 0;
    if (r->key.light && !s_light) return 0;
    return !r->key.zbias || s_depth32;
}

static int SDLCALL prewarm_worker(void *unused) {
    (void)unused;
    (void)SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_LOW);
    const uint64_t started = SDL_GetTicksNS();
    for (int i = 0; i < s_prewarm_n && !atomic_load_explicit(&s_prewarm_stop, memory_order_acquire); i++) {
        PrewarmJob *j = &s_prewarm_jobs[i];
        int want = PREWARM_QUEUED;
        if (!atomic_compare_exchange_strong(&j->state, &want, PREWARM_MAKING)) continue;
#ifdef SR_GPU_COHERENCE_SELFTEST
        if (atomic_load(&s_selftest_prewarm_hold) == 1) {
            atomic_store(&s_selftest_prewarm_hold, 2);
            while (atomic_load(&s_selftest_prewarm_hold) == 2) SDL_Delay(1);
        }
#endif
        pipe_worker_enters();
        const int ok = pipe_make(&j->rec.key, j->rec.rmw, NULL, s_pcache, 0, &j->pipe) == VK_SUCCESS;
        pipe_worker_leaves();
        if (!ok) j->pipe = VK_NULL_HANDLE;
        s_prewarm_made += ok;
        atomic_store_explicit(&j->state, ok ? PREWARM_DONE : PREWARM_FAILED, memory_order_release);
    }
    s_prewarm_ns = SDL_GetTicksNS() - started;
    return 0;
}

/* The pipeline made ahead for this key, now the caller's, or VK_NULL_HANDLE: the caller makes it. */
static VkPipeline prewarm_take(const PipeKey *k, int rmw) {
    for (int i = 0; i < s_prewarm_n; i++) {
        PrewarmJob *j = &s_prewarm_jobs[i];
        if (j->rec.rmw != rmw || memcmp(&j->rec.key, k, sizeof *k) != 0) continue;
        int want = PREWARM_QUEUED;
        if (atomic_compare_exchange_strong_explicit(&j->state, &want, PREWARM_TAKEN, memory_order_acquire,
                                                    memory_order_acquire) || want == PREWARM_MAKING) {
            s_prewarm_late++;
            return VK_NULL_HANDLE;
        }
        if (want != PREWARM_DONE) return VK_NULL_HANDLE;   /* only this thread leaves DONE */
        const VkPipeline p = j->pipe;
        j->pipe = VK_NULL_HANDLE;
        atomic_store_explicit(&j->state, PREWARM_TAKEN, memory_order_relaxed);
        s_prewarm_used++;
        return p;
    }
    return VK_NULL_HANDLE;
}

/* Is the pipeline for this key made ahead and not taken yet? */
static int prewarm_ready(const PipeKey *k, int rmw) {
    for (int i = 0; i < s_prewarm_n; i++)
        if (s_prewarm_jobs[i].rec.rmw == rmw && !memcmp(&s_prewarm_jobs[i].rec.key, k, sizeof *k))
            return atomic_load_explicit(&s_prewarm_jobs[i].state, memory_order_acquire) == PREWARM_DONE;
    return 0;
}

/* Joins the worker: at most the one pipeline it is making is waited for. Also an atexit handler
 * (prewarm_open), so it does nothing without a worker. */
static void prewarm_stop(void) {
    if (!s_prewarm_thread) return;
    atomic_store_explicit(&s_prewarm_stop, 1, memory_order_release);
#ifdef SR_GPU_COHERENCE_SELFTEST
    atomic_store(&s_selftest_prewarm_hold, 0);
#endif
    SDL_WaitThread(s_prewarm_thread, NULL);
    s_prewarm_thread = NULL;
}

/* Reads the list and starts the worker. After pcache_open, whose key and folder it shares, and after
 * the last step of gegpu_init that can fail. */
static void prewarm_open(void) {
    const char *on = getenv("SR_GPU_PREWARM"), *no = getenv("SR_GPU_NO_PREWARM");
    s_prewarm = 0;
    s_prewarm_n = s_prewarm_made = 0;
    s_prewarm_ns = 0;
    s_prewarm_used = s_prewarm_late = 0;
    if (!on || strcmp(on, "1") != 0 || (no && strcmp(no, "1") == 0)) return;
    char name[96];
    if (!s_pcache) {
        fprintf(stderr, "gegpu: pipeline prewarm: unavailable (the pipeline cache is off): running without it\n");
        return;
    }
    const size_t dir = strlen(s_pcache_path) - strlen(s_pcache_name);
    if (!nk_pkeys_file_name(&s_pcache_key, getenv("SR_DISC_ID"), name, sizeof name) ||
        snprintf(s_prewarm_path, sizeof s_prewarm_path, "%.*s%s", (int)dir, s_pcache_path, name) >=
            (int)sizeof s_prewarm_path) {
        fprintf(stderr, "gegpu: pipeline prewarm: unavailable (the list's path is too long): running without it\n");
        return;
    }
    s_prewarm = 1;
    uint8_t *buf = NULL;
    const uint8_t *recs = NULL;
    size_t n = 0;
    uint32_t count = 0;
    const char *why = "unknown";
    int have = nk_pcache_read_file_max(s_prewarm_path, &buf, &n, &why, (size_t)NK_PCACHE_HEADER + NK_PKEYS_MAX_DATA) &&
               nk_pkeys_check(buf, n, &s_pcache_key, (uint32_t)sizeof(PrewarmRec), &recs, &count, &why);
    if (have && count) {
        s_prewarm_jobs = (PrewarmJob *)calloc(count, sizeof *s_prewarm_jobs);
        if (!s_prewarm_jobs) { have = 0; why = "out of memory"; }
    }
    int useful = 0;
    for (uint32_t i = 0; have && i < count; i++) {
        PrewarmJob *j = &s_prewarm_jobs[i];
        memcpy(&j->rec, recs + (size_t)i * sizeof(PrewarmRec), sizeof(PrewarmRec));
        if (!prewarm_rec_valid(&j->rec)) { have = 0; why = "a key in it is out of range"; break; }
        /* The clear pipeline gegpu_init made is there already. */
        const int make = prewarm_rec_useful(&j->rec) &&
                         (j->rec.rmw || pipe_index_find(&s_pipe_idx, s_pipes, s_pipe_n, &j->rec.key) < 0);
        atomic_init(&j->state, make ? PREWARM_QUEUED : PREWARM_TAKEN);
        useful += make;
    }
    free(buf);
    if (!have) {
        free(s_prewarm_jobs);
        s_prewarm_jobs = NULL;
        if (strcmp(why, "none yet") == 0) {
            fprintf(stderr, "gegpu: pipeline prewarm: none yet (%s): this run writes it\n", name);
        } else {
            s_prewarm_discards++;
            fprintf(stderr, "gegpu: pipeline prewarm: discarded %s (%s): this run writes a new one\n", name, why);
        }
        return;
    }
    s_prewarm_n = (int)count;
    /* A stop that calls exit() (a refused replay does) runs the exit code of the graphics driver's
     * libraries before gui_shutdown, which was registered first, and the worker must be out of the
     * driver by then. The driver is loaded here, so this handler runs before that code. */
    static int s_exit_joins;
    if (useful && !s_exit_joins) s_exit_joins = atexit(prewarm_stop) == 0;
    if (useful && s_exit_joins) {
        atomic_store(&s_prewarm_stop, 0);
        s_prewarm_thread = SDL_CreateThread(prewarm_worker, "nk-prewarm", NULL);
    }
    fprintf(stderr, "gegpu: pipeline prewarm: %u keys (%s), %d pipelines %s\n", count, name, useful,
            !useful || s_prewarm_thread ? "to make ahead" : "not made ahead: no thread");
}

/* Adds a record to the list being written; its new length. */
static uint32_t prewarm_put(PrewarmRec *out, uint32_t n, const PipeKey *k, int rmw) {
    if (n >= NK_PKEYS_MAX) return n;
    out[n].key = *k;
    out[n].rmw = (uint8_t)rmw;
    return n + 1u;
}

/* Stops the worker, writes the list back when `save` and this run used a key it did not hold, prints
 * the exit line and frees what no draw took. The device must be idle; the pipeline tables must still
 * hold this run's pipelines. */
static void prewarm_close(int save) {
    prewarm_stop();
    if (!s_prewarm) return;
    char result[96] = "list not saved";
    PrewarmRec *recs = save ? (PrewarmRec *)malloc(NK_PKEYS_MAX * sizeof *recs) : NULL;
    if (recs) {
        /* This run's keys first, then the loaded ones it did not use: a short run forgets nothing. */
        uint32_t n = 0;
        for (int i = 0; i < s_pipe_n; i++) n = prewarm_put(recs, n, &s_pipes[i].key, 0);
        for (int m = 0; m < 2; m++)
            for (int i = 0; i < s_rmw_pipe_n[m]; i++) n = prewarm_put(recs, n, &s_rmw_pipes[m][i].key, 1 + m);
        const uint32_t used = n;
        int known = 0;
        for (int i = 0; i < s_prewarm_n; i++) {
            const PrewarmRec *r = &s_prewarm_jobs[i].rec;
            uint32_t u = 0;
            while (u < used && memcmp(&recs[u], r, sizeof *r) != 0) u++;
            if (u < used) known++;
            else n = prewarm_put(recs, n, &r->key, r->rmw);
        }
        const char *why = "out of memory";
        size_t fn = 0;
        if ((uint32_t)known == used) {
            snprintf(result, sizeof result, "list unchanged, %d keys", s_prewarm_n);
        } else {
            uint8_t *file = nk_pkeys_pack(&s_pcache_key, recs, (uint32_t)sizeof(PrewarmRec), n, &fn);
            if (file && nk_pcache_write_file(s_prewarm_path, file, fn, &why))
                snprintf(result, sizeof result, "list saved, %u keys", n);
            else
                snprintf(result, sizeof result, "list not saved: %s", why);
            free(file);
        }
    }
    free(recs);
    fprintf(stderr, "gegpu: pipeline prewarm: exit (%d pipelines made ahead in %.1f ms, %lu used, %lu wanted before "
            "they were made; %s)\n", s_prewarm_made, (double)s_prewarm_ns / 1e6, s_prewarm_used, s_prewarm_late, result);
    for (int i = 0; i < s_prewarm_n; i++)
        if (s_prewarm_jobs[i].pipe) vkDestroyPipeline(s_dev, s_prewarm_jobs[i].pipe, NULL);
    free(s_prewarm_jobs);
    s_prewarm_jobs = NULL;
    s_prewarm_n = 0;
    s_prewarm = 0;
}

/* ---- special pipelines: psp.frag for one draw state ------------------------------------------------
 *
 * psp.frag chooses between everything a PSP can draw while it draws, and every pixel pays for that, most of all on a phone
 * or a chip inside the processor. A special pipeline gets the words those choices read as constants, with a word that says what
 * the batch's primitives use (psp.frag k_special and need), so the driver leaves out what the state never runs. The
 * pixels are the general pipeline's.
 *
 * Nothing waits for one. The first draw of a state enters it here and goes on with the general pipeline. A worker makes the
 * special one, the most drawn state first, and the draws after that take it.
 *
 * Where the device doesn't set the blending while recording, a state may have no general pipeline yet, and then the game has to wait for one,
 * whichever (#4076). Where a general one is quick to make, the game makes it, as always, and the worker the special one. Where it is dear
 * (s_general_dear) the game makes the state's own pipeline first (special_first), which takes about a fifth of the time, and the worker the
 * general one, which later states that blend alike start with.
 *
 *   SR_GPU_SPECIAL_PIPELINES  0: none. Unset or 1: as above. 2: the first draw makes it and waits (the self-tests, so that a
 *                             run doesn't depend on the worker's speed).
 *
 * They have a pipeline cache of their own, one file for each title (vkps, beside the renderer's file and in its format): a title
 * uses a few hundred, at up to 50 KB each, and the one file that all titles share would carry every title's through every start.
 *
 * The hand-over: the recording thread fills an entry, publishes it by the count (release) and posts the semaphore once for it. Whoever
 * takes the entry from QUEUED to MAKING makes its pipeline, writes it and then the state (release). A state whose pipeline cannot be
 * made keeps the general one. What the worker reads of the driver's objects, and why it is joined before they go: prewarm_worker. */
typedef struct {
    PipeKey key;                           /* pipe_shared_key's */
    uint8_t rmw;                           /* pipe_make's rmw */
    uint8_t general;                       /* 1: the general pipeline for `key`; its words are 0 */
    uint8_t unused[3];                     /* 0 */
    int32_t word[SPECIAL_WORDS];
} SpecialKey;
_Static_assert(sizeof(SpecialKey) == 20u + SPECIAL_WORDS * 4u, "no padding: keys are compared and hashed as bytes");
enum { SPECIAL_QUEUED, SPECIAL_MAKING, SPECIAL_READY, SPECIAL_FAILED, SPECIAL_TAKEN };   /* TAKEN: a general one, now in s_pipes */
typedef struct {
    SpecialKey key;
    atomic_uint draws;
    atomic_int state;
    VkPipeline pipe;
    atomic_uint began_ms;                  /* when somebody began to make it, SDL_GetTicks + 1; 0 before */
} SpecialPipe;
#define SPECIAL_MAX 1024                   /* states in one run; the ones after them keep the general pipeline */
static SpecialPipe s_special[SPECIAL_MAX];
static atomic_int s_special_n;
static uint16_t s_special_slot[2 * SPECIAL_MAX];   /* open addressing over special_hash: entry number + 1, 0 empty */
static int s_special_mode = 0;             /* SR_GPU_SPECIAL_PIPELINES */
static int s_special_last = 0;             /* the entry of the batch before */
static int s_special_full = 0;
static int s_special_states = 0, s_special_made = 0;   /* what the table has held, for the exit line (special_drop) */
static SDL_Thread *s_special_thread = NULL;
static SDL_Semaphore *s_special_wake = NULL;   /* one post for each queued entry, and one to stop */
static atomic_int s_special_stop;
static uint64_t s_special_ns = 0;          /* the worker's: read after the join */
static unsigned long s_special_draws = 0, s_special_early = 0;   /* batches that took theirs, and that came before it */
static VkPipelineCache s_special_cache = VK_NULL_HANDLE;
static char s_special_path[4096];          /* its file; "" without one */
static size_t s_special_loaded_n = 0;      /* the data it started from */
static unsigned long s_special_waits = 0;  /* states the game waited for (special_first), */
static uint64_t s_special_wait_ns = 0;     /* and how long */
#ifdef SR_GPU_COHERENCE_SELFTEST
static atomic_int s_selftest_special_hold; /* 1: the worker stands before its next pipeline and answers with 2. 3: it stands while it makes a
                                              general one, and answers with 4. For half a minute at most, so that a lost wake-up shows as a failure */
static int s_selftest_special_fail;        /* the next one cannot be made */
static int s_selftest_special_fault;       /* a planted fault (special-mixed, gpu-special-mutants, special-cache): 1 to 10 leaves that NEED_ bit out of every key,
                                              12 to 19 a word (SPW_CFG_X first), 20 takes the state from the authentic image's
                                              constants in the twin's pass too, 21 asks the batch's first triangle alone, 22 gives the
                                              driver no cache */
static atomic_uint s_selftest_special_through;   /* pipelines made with the title's cache */
static unsigned s_selftest_special_shared;       /* first draws whose wait ended with the general pipeline */
#endif

/* psp.frag's NEED_ bits, the same values. The three that say where a texel's place comes from are NEED_SPRITE << the kind tri_uvq
 * writes into a triangle's third vertex. */
enum { NEED_BIND = 1, NEED_ZRANGE = 2, NEED_LIGHT = 4, NEED_CLAMP = 8, NEED_SPAN = 16, NEED_FOOT = 32, NEED_CUT_OFF = 64,
       NEED_SPRITE = 128, NEED_CUT = 256, NEED_PLANES = 512 };

/* What the primitives of `b` use, from their vertices (`verts`: the array the pass reads). `spans`: a triangle's level of detail may
 * stand in the box (tri_lod_box). psp_tnl.vert leaves the box free and makes no planes. */
static uint32_t special_primitives(const Batch *b, const GpuVert *verts, int spans) {
    if (b->key.tnl) return NEED_LIGHT | NEED_FOOT | NEED_CUT;
    uint32_t need = 0, light = 0, count = b->count;
#ifdef SR_GPU_COHERENCE_SELFTEST
    if (s_selftest_special_fault == 21) count = 3u;
#endif
    for (const GpuVert *v = verts + b->first, *end = v + count; v < end; v += 3) {
        uint32_t mark = 0;
        light |= v[0].highlight | v[1].highlight | v[2].highlight;
        need |= (uint32_t)NEED_SPRITE << v[2].plane[3];
        if (spans) memcpy(&mark, &v[0].box[1], sizeof mark);
        if (mark >> 31) need |= NEED_SPAN | (mark >> 30 & 1u ? NEED_CUT_OFF : 0u);
        else need |= NEED_FOOT | (v[0].box[0] <= v[0].box[2] || v[0].box[1] <= v[0].box[3] ? NEED_CLAMP : 0u);
    }
    return need | (light & 0xFFFFFFu ? NEED_LIGHT : 0u);
}

/* The key of the special pipeline for `b` drawn with the constants `pc` and the pipeline state `key`. It holds what psp.frag reads as a
 * choice. What the shader reads as data (references, masks, colours) comes from the push constants there too, and a word this state
 * never reads is 0 here, so that one pipeline serves all the states that draw alike. */
static void special_key(SpecialKey *k, const Batch *b, const PushPC *pc, const PipeKey *key, int rmw, const GpuVert *verts) {
#ifdef SR_GPU_COHERENCE_SELFTEST
    if (s_selftest_special_fault == 20 && !rmw) pc = &b->pc;
#endif
    const uint32_t x = (uint32_t)pc->cfg[0], y = (uint32_t)pc->cfg[1], z = (uint32_t)pc->cfg[2], flags = x >> 8;
    const uint32_t bl = (uint32_t)pc->bl[0], scale = (uint32_t)pc->bl[1] & 0xFFu;
    const int shade = !(flags & F_CLEAR), tex = shade && (flags & F_TEX), lod = tex && (flags & F_LODFRAG);
    const int spans = lod && (flags & F_PERSP), bind = tex && !lod && pc->texenv[3] > 0.0f, finer = (bl >> 30 & 1u) != 0u;
    const uint32_t used = special_primitives(b, verts, spans);
    uint32_t need = (shade ? used & NEED_LIGHT : 0u) | (tex ? used & NEED_CLAMP : 0u) | (bind ? NEED_BIND : 0u);
    if ((flags & F_PERSP) && ((z & 0xFFFFu) > 0u || pc->cfg[3] < 65535 || b->key.zbias)) need |= NEED_ZRANGE;
    if (spans) need |= used & (NEED_SPAN | NEED_FOOT | (scale <= 1u ? NEED_CUT_OFF : 0u));
    /* Above 1x every triangle's place comes from its interpolated coordinate, and a finer picture gives all of them to the sampler. */
    const uint32_t planes = used & (NEED_CUT | NEED_PLANES);
    if (tex && !finer) need |= (used & NEED_SPRITE) | (scale <= 1u ? planes : planes ? NEED_CUT : 0u);

    memset(k, 0, sizeof *k);
    k->key = pipe_shared_key(key, rmw);
    k->rmw = (uint8_t)rmw;
    k->word[SPW_NEED] = (int32_t)need;
    k->word[SPW_CFG_X] = (int32_t)(tex ? x : x & ~(0xFFu | (uint32_t)(F_RGBA | F_DBL | F_NEAREST | F_LODFRAG | F_HOSTMIP |
                                                                     7 << F_TSCALE_SHIFT) << 8));
    k->word[SPW_CFG_Y] = (int32_t)((shade ? y & 7u : 0u) | (tex && (lod || bind || (flags & F_CTEST)) ? y & 0xFF000000u : 0u));
    k->word[SPW_CFG_Z] = (int32_t)(rmw ? z >> 16 & (rmw == 2 ? 0xFFu : 0xFu) : 0u);
    k->word[SPW_BL_X] = (int32_t)((bl & 0x60000000u) | (flags & F_SHBLEND ? bl & 0x7FFFFu : 0u) |
                                  (bl >> 28 & 1u ? bl & 0x1F000000u : 0u));
    k->word[SPW_BL_Y] = (int32_t)scale;
    if (flags & F_STENCIL) {
        k->word[SPW_BL_Z] = pc->bl[2] & 7;
        k->word[SPW_BL_W] = pc->bl[3] & 0x70007;
    }
#ifdef SR_GPU_COHERENCE_SELFTEST
    const int fault = s_selftest_special_fault;
    if (fault >= 1 && fault <= 10) k->word[SPW_NEED] &= ~(1 << (fault - 1));
    if (fault >= 12 && fault < 12 + SPECIAL_WORDS) k->word[fault - 12] = 0;
#endif
}

static uint32_t special_hash(const SpecialKey *k) {
    uint32_t w[sizeof *k / sizeof(uint32_t)];
    memcpy(w, k, sizeof w);
    uint64_t h = 0;
    for (size_t i = 0; i < sizeof w / sizeof w[0]; i++) {
        h = (h ^ w[i]) * 0x9E3779B97F4A7C15ull;
        h ^= h >> 32;
    }
    return (uint32_t)h;
}

#ifdef SR_GPU_COHERENCE_SELFTEST
static void special_stand(int answer) {
    for (int ms = 0; atomic_load(&s_selftest_special_hold) == answer && ms < 30000; ms++) SDL_Delay(1);
}
#endif

/* Makes the pipeline of entry `s` and hands it over, unless somebody else has. Returns the time it took. */
static uint64_t special_make(SpecialPipe *s) {
    int want = SPECIAL_QUEUED;
    if (!atomic_compare_exchange_strong(&s->state, &want, SPECIAL_MAKING)) return 0;
    atomic_store(&s->began_ms, (unsigned)SDL_GetTicks() + 1u);
    const uint64_t started = SDL_GetTicksNS();
    VkPipelineCache cache = s->key.general ? s_pcache : s_special_cache;
    VkPipeline p = VK_NULL_HANDLE;
    int ok = 1;
#ifdef SR_GPU_COHERENCE_SELFTEST
    if (s->key.general && atomic_load(&s_selftest_special_hold) == 3) {
        atomic_store(&s_selftest_special_hold, 4);
        special_stand(4);
    }
    if (s_selftest_special_fail) ok = s_selftest_special_fail = 0;
    if (s_selftest_special_fault == 22) cache = VK_NULL_HANDLE;
    if (ok && cache != VK_NULL_HANDLE && cache == s_special_cache) s_selftest_special_through++;
#endif
    ok = ok && pipe_make(&s->key.key, s->key.rmw, s->key.general ? NULL : s->key.word, cache, 0, &p) == VK_SUCCESS;
    s->pipe = ok ? p : VK_NULL_HANDLE;
    atomic_store_explicit(&s->state, ok ? SPECIAL_READY : SPECIAL_FAILED, memory_order_release);
    return SDL_GetTicksNS() - started;
}

static int SDLCALL special_worker(void *unused) {
    (void)unused;
    (void)SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_LOW);
    for (;;) {
        SDL_WaitSemaphore(s_special_wake);
#ifdef SR_GPU_COHERENCE_SELFTEST
        if (atomic_load(&s_selftest_special_hold) == 1) {
            atomic_store(&s_selftest_special_hold, 2);
            special_stand(2);
        }
#endif
        if (atomic_load_explicit(&s_special_stop, memory_order_acquire)) return 0;
        SpecialPipe *most = NULL;
        unsigned most_draws = 0;
        for (int i = 0, n = atomic_load_explicit(&s_special_n, memory_order_acquire); i < n; i++) {
            const unsigned draws = atomic_load_explicit(&s_special[i].draws, memory_order_relaxed);
            if (atomic_load_explicit(&s_special[i].state, memory_order_relaxed) != SPECIAL_QUEUED) continue;
            if (!most || draws > most_draws) { most = &s_special[i]; most_draws = draws; }
        }
        if (!most) continue;
        pipe_worker_enters();
        const uint64_t ns = special_make(most);
        pipe_worker_leaves();
        s_special_ns += ns;
        /* One that failed says nothing of the time. Nor does one beside SR_GPU_PREWARM's worker, which may have put the same one into the
         * cache since the driver was asked. */
        if (ns && most->key.general && !s_prewarm_n && atomic_load_explicit(&most->state, memory_order_relaxed) != SPECIAL_FAILED)
            general_made(ns);
    }
}

/* The slot that names the entry of `k`, or the free one where it belongs. */
static uint32_t special_slot(const SpecialKey *k) {
    uint32_t at = special_hash(k) % (2u * SPECIAL_MAX);
    while (s_special_slot[at] && memcmp(&s_special[s_special_slot[at] - 1].key, k, sizeof *k) != 0) at = (at + 1u) % (2u * SPECIAL_MAX);
    return at;
}

/* The entry of `k`, entered when it is new; NULL when the table is full. */
static SpecialPipe *special_entry(const SpecialKey *k) {
    const int n = atomic_load_explicit(&s_special_n, memory_order_relaxed);   /* this thread's own count */
    if (s_special_last < n && !memcmp(&s_special[s_special_last].key, k, sizeof *k)) return &s_special[s_special_last];
    const uint32_t at = special_slot(k);
    if (s_special_slot[at]) return &s_special[s_special_last = s_special_slot[at] - 1];
    if (n == SPECIAL_MAX) {
        if (!s_special_full++)
            fprintf(stderr, "gegpu: special pipelines: %d states have one, the states after them keep the general pipeline\n", n);
        return NULL;
    }
    SpecialPipe *s = &s_special[s_special_last = n];
    s->key = *k;
    s->pipe = VK_NULL_HANDLE;
    atomic_store_explicit(&s->began_ms, 0u, memory_order_relaxed);
    atomic_store_explicit(&s->draws, 0u, memory_order_relaxed);
    atomic_store_explicit(&s->state, SPECIAL_QUEUED, memory_order_relaxed);
    s_special_slot[at] = (uint16_t)(n + 1);
    atomic_store_explicit(&s_special_n, n + 1, memory_order_release);
    if (s_special_mode == 2) s_special_ns += special_make(s);
    else s_special_due++;
    return s;
}

/* Tells the worker of the entries made since the last call. A new state's draw does it when its general pipeline is there: with a worker in
 * the driver beside it, that creation's time would say nothing (general_timed). */
static void special_wake(void) {
    for (; s_special_due; s_special_due--) SDL_SignalSemaphore(s_special_wake);
}

static int special_state(const SpecialPipe *s) { return atomic_load_explicit(&s->state, memory_order_acquire); }
static void special_drawn(SpecialPipe *s, unsigned weight) {
    atomic_store_explicit(&s->draws, atomic_load_explicit(&s->draws, memory_order_relaxed) + weight, memory_order_relaxed);
}
static SpecialKey special_general_key(const PipeKey *key, int rmw) {
    SpecialKey k;
    memset(&k, 0, sizeof k);
    k.key = *key;
    k.rmw = (uint8_t)rmw;
    k.general = 1;
    return k;
}

/* The general pipeline that the worker made for `key` (pipe_shared_key's), now the caller's, or VK_NULL_HANDLE. */
static VkPipeline special_take_general(const PipeKey *key, int rmw) {
    const SpecialKey k = special_general_key(key, rmw);
    const uint32_t at = special_slot(&k);
    SpecialPipe *s = s_special_slot[at] ? &s_special[s_special_slot[at] - 1] : NULL;
    if (!s || special_state(s) != SPECIAL_READY) return VK_NULL_HANDLE;
    const VkPipeline p = s->pipe;
    s->pipe = VK_NULL_HANDLE;
    atomic_store_explicit(&s->state, SPECIAL_TAKEN, memory_order_relaxed);
    return p;
}

static VkPipeline pipe_get(const PipeKey *k);
static VkPipeline pipe_get_rmw(const PipeKey *k, int zshader);

/* Takes the general pipeline for `key` (pipe_shared_key's) from a cache, the renderer's or the driver's own, if one of them holds it: 1, and
 * pipe_get has it from now on. Never compiles. */
static int pipe_from_caches(const PipeKey *key, int rmw) {
    s_pipe_ask = 1;
    const VkPipeline p = rmw ? pipe_get_rmw(key, rmw - 1) : pipe_get(key);
    s_pipe_ask = 0;
    return p != VK_NULL_HANDLE;
}

/* The general pipeline that a draw with `key` would have to wait for, asked for from the worker ahead of all special ones. NULL where
 * the draw can go on: this driver makes one at once, one is there or in a cache, or the table is full and pipe_get makes it. */
static SpecialPipe *special_general_awaited(const PipeKey *key, int rmw) {
    if (!general_dear()) return NULL;
    if (rmw ? pipe_index_find(&s_rmw_pipe_idx[rmw - 1], s_rmw_pipes[rmw - 1], s_rmw_pipe_n[rmw - 1], key) >= 0
            : pipe_index_find(&s_pipe_idx, s_pipes, s_pipe_n, key) >= 0) return NULL;
    if (prewarm_ready(key, rmw)) return NULL;
    const SpecialKey k = special_general_key(key, rmw);
    int asks = s_cache_control;
#ifdef SR_GPU_COHERENCE_SELFTEST
    asks |= s_selftest_pipe_ask;
#endif
    if (asks && !s_special_slot[special_slot(&k)] && pipe_from_caches(key, rmw)) return NULL;   /* asked once: then it or the entry is there */
    SpecialPipe *g = special_entry(&k);
    if (!g || special_state(g) > SPECIAL_MAKING) return NULL;
    special_drawn(g, 1u << 20);
    return g;
}

/* No pipeline draws this state yet, so the game waits for the state's own, which it makes here unless the worker is at it. Once the worker
 * has been at this one general pipeline `g` for the time that one takes, the game makes nothing more itself and goes on with whichever is
 * ready first. For a `g` that stands in the queue behind others it doesn't wait: the state's own takes a fifth of the time.
 * Returns the state of `s`. */
static int special_first(SpecialPipe *s, SpecialPipe *g) {
    const uint64_t started = SDL_GetTicksNS();
    special_wake();
    const unsigned began = atomic_load(&g->began_ms);
    const uint64_t at_it = (uint64_t)((unsigned)SDL_GetTicks() + 1u - began) * 1000000u;
    if (!s_special_thread || !began || at_it < s_general_ns) (void)special_make(s);
#ifdef SR_GPU_COHERENCE_SELFTEST
    else if (atomic_load(&s_selftest_special_hold) == 4) atomic_store(&s_selftest_special_hold, 1);   /* the worker finishes `g`, and stands again */
#endif
    while (s_special_thread && special_state(s) <= SPECIAL_MAKING && special_state(g) <= SPECIAL_MAKING) SDL_Delay(1);
    const uint64_t ns = SDL_GetTicksNS() - started;
#ifdef SR_GPU_COHERENCE_SELFTEST
    s_selftest_special_shared += special_state(s) <= SPECIAL_MAKING;
#endif
    s_special_waits++;
    s_special_wait_ns += ns;
    pipe_note_create(&s->key.key, s->key.rmw, ns);
    return special_state(s);
}

/* The special pipeline for a batch, or VK_NULL_HANDLE where it has none (yet): the general one draws it then. The arguments
 * are special_key's. */
static VkPipeline special_get(const Batch *b, const PushPC *pc, const PipeKey *key, int rmw, const GpuVert *verts) {
    if (!s_special_mode) return VK_NULL_HANDLE;
    SpecialKey k;
    special_key(&k, b, pc, key, rmw, verts);
    SpecialPipe *s = special_entry(&k);
    if (!s) return VK_NULL_HANDLE;
    special_drawn(s, 1u);
    int state = special_state(s);
    SpecialPipe *g = state <= SPECIAL_MAKING ? special_general_awaited(&k.key, rmw) : NULL;
    if (g) state = special_first(s, g);
    if (state != SPECIAL_READY) {
        s_special_early++;
        return VK_NULL_HANDLE;
    }
    s_special_draws++;
    return s->pipe;
}

/* Joins the worker: at most the one pipeline it is making is waited for. */
static void special_stop(void) {
    if (!s_special_thread) return;
    atomic_store_explicit(&s_special_stop, 1, memory_order_release);
#ifdef SR_GPU_COHERENCE_SELFTEST
    atomic_store(&s_selftest_special_hold, 0);
#endif
    SDL_SignalSemaphore(s_special_wake);
    SDL_WaitThread(s_special_thread, NULL);
    s_special_thread = NULL;
}

/* Opens the title's cache, from its file where that passes the checks of the renderer's own (pcache_open). */
static void special_cache_open(void) {
    char name[96];
    s_special_path[0] = 0;
    s_special_loaded_n = 0;
    if (!s_pcache) return;   /* the switch is off, or there is no folder */
    const size_t dir = strlen(s_pcache_path) - strlen(s_pcache_name);
    if (!nk_pcache_title_file_name(&s_pcache_key, getenv("SR_DISC_ID"), "vkps", name, sizeof name) ||
        snprintf(s_special_path, sizeof s_special_path, "%.*s%s", (int)dir, s_pcache_path, name) >= (int)sizeof s_special_path)
        s_special_path[0] = 0;
    uint8_t *buf = NULL;
    const uint8_t *data = NULL;
    size_t n = 0, dn = 0;
    const char *why = "its path is too long";
    int have = s_special_path[0] && nk_pcache_read_file(s_special_path, &buf, &n, &why) &&
               nk_pcache_check(buf, n, &s_pcache_key, &data, &dn, &why);
    VkPipelineCacheCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, .initialDataSize = dn, .pInitialData = data };
    if (have && vkCreatePipelineCache(s_dev, &ci, NULL, &s_special_cache) != VK_SUCCESS) {
        s_special_cache = VK_NULL_HANDLE;
        have = 0;
        why = "the driver refused its data";
    }
    if (have) {
        s_special_loaded_n = dn;
        fprintf(stderr, "gegpu: special pipelines: loaded %zu bytes (%s)\n", dn, name);
    } else {
        ci.initialDataSize = 0; ci.pInitialData = NULL;
        if (vkCreatePipelineCache(s_dev, &ci, NULL, &s_special_cache) != VK_SUCCESS) s_special_cache = VK_NULL_HANDLE;
        if (strcmp(why, "none yet") == 0) fprintf(stderr, "gegpu: special pipelines: none yet (%s): starting empty\n", name);
        else fprintf(stderr, "gegpu: special pipelines: discarded %s (%s): starting empty\n", name, why);
    }
    free(buf);
}

/* Writes the cache back when `save` and it holds more than its file, and destroys it. `said` gets the exit line's words. */
static void special_cache_close(int save, char *said, size_t said_n) {
    snprintf(said, said_n, "%s", s_special_cache ? "cache not saved" : "no cache");
    if (!s_special_cache) return;
    size_t sz = 0, fn = 0;
    void *data = NULL;
    if (save && s_special_path[0] && vkGetPipelineCacheData(s_dev, s_special_cache, &sz, NULL) == VK_SUCCESS && sz) data = malloc(sz);
    if (data && vkGetPipelineCacheData(s_dev, s_special_cache, &sz, data) == VK_SUCCESS) {
        const char *why = "out of memory or too large";
        uint8_t *file = NULL;
        if (sz <= s_special_loaded_n)   /* nothing new; Intel's driver gives the same pipelines in another order each time */
            snprintf(said, said_n, "cache unchanged, %zu bytes", s_special_loaded_n);
        else if ((fn = pcache_file_holds(s_special_path)) > sz)
            snprintf(said, said_n, "cache kept: another run's %zu bytes over this run's %zu", fn, sz);
        else if ((file = nk_pcache_pack(&s_pcache_key, data, sz, &fn)) != NULL && nk_pcache_write_file(s_special_path, file, fn, &why))
            snprintf(said, said_n, "cache saved, %zu bytes", sz);
        else
            snprintf(said, said_n, "cache not saved: %s", why);
        free(file);
    }
    free(data);
    vkDestroyPipelineCache(s_dev, s_special_cache, NULL);
    s_special_cache = VK_NULL_HANDLE;
}

static void special_open(void) {
    const char *mode = getenv("SR_GPU_SPECIAL_PIPELINES");
    s_special_mode = mode && strcmp(mode, "0") == 0 ? 0 : mode && strcmp(mode, "2") == 0 ? 2 : 1;
    s_special_last = s_special_full = 0;
    s_special_states = s_special_made = 0;
    s_special_ns = s_special_wait_ns = 0;
    s_special_draws = s_special_early = s_special_waits = 0;
    if (s_special_mode) special_cache_open();
    if (s_special_mode != 1) return;
    if (s_dyn_state != 2) {
        /* A second pipeline with gegpu_init's shader, for a state that nearly every game draws with; and a third when that was slow. */
        const uint64_t started = SDL_GetTicksNS();
        PipeKey blend = { .blend_on = 1, .srcf = VK_BLEND_FACTOR_SRC_ALPHA, .dstf = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, .eq = VK_BLEND_OP_ADD,
                          .zfunc = VK_COMPARE_OP_ALWAYS, .cmask = 7, .nokill = (uint8_t)s_kill_variants };
        if (!s_general_dear) (void)pipe_get(&blend);
        const uint64_t ns = SDL_GetTicksNS() - started;
        blend.dstf = VK_BLEND_FACTOR_ONE;
        if (!s_general_dear && s_general_slow_ns) (void)pipe_get(&blend);
        fprintf(stderr, "gegpu: special pipelines: another general one takes %.1f ms%s, so a new state starts with %s\n",
                (double)(s_general_dear ? s_general_ns : ns) / 1e6, s_general_known ? " (measured at an earlier start)" : "",
                s_general_dear ? "its own" : "a general one");
    }
    /* exit() without gegpu_shutdown: see prewarm_open. */
    static int s_exit_joins;
    if (!s_exit_joins) s_exit_joins = atexit(special_stop) == 0;
    atomic_store(&s_special_stop, 0);
    s_special_wake = s_exit_joins ? SDL_CreateSemaphore(0) : NULL;
    if (s_special_wake) s_special_thread = SDL_CreateThread(special_worker, "nk-special", NULL);
    if (s_special_thread) return;
    fprintf(stderr, "gegpu: special pipelines: none (no thread to make them)\n");
    s_special_mode = 0;
}

/* Empties the table and counts what it held. The device must be idle, and no worker at work. */
static void special_drop(void) {
    for (int i = 0, n = atomic_load(&s_special_n); i < n; i++) {
        s_special_states += !s_special[i].key.general;
        s_special_made += !s_special[i].key.general && s_special[i].pipe;
        if (s_special[i].pipe) vkDestroyPipeline(s_dev, s_special[i].pipe, NULL);
        s_special[i].pipe = VK_NULL_HANDLE;
    }
    atomic_store(&s_special_n, 0);
    s_special_last = s_special_due = 0;
    memset(s_special_slot, 0, sizeof s_special_slot);
}

/* Joins the worker, writes the cache back when `save`, prints the exit line and frees the pipelines. The device must be idle. */
static void special_close(int save) {
    char cache[160];
    special_stop();
    special_cache_close(save, cache, sizeof cache);
    if (s_special_wake) SDL_DestroySemaphore(s_special_wake);
    s_special_wake = NULL;
    special_drop();
    if (s_special_mode)
        fprintf(stderr, "gegpu: special pipelines: exit (%d of %d states got one; %.1f ms of making beside the game, which waited %.1f ms "
                "for %lu first ones; %lu batches took theirs, %lu came before it; %s)\n", s_special_made, s_special_states, (double)s_special_ns / 1e6,
                (double)s_special_wait_ns / 1e6, s_special_waits, s_special_draws, s_special_early, cache);
    s_special_mode = 0;
}

static VkPipeline pipe_get(const PipeKey *k) {
    uint64_t profile_started = cpu_profile_now();
    const PipeKey shared = pipe_shared_key(k, 0);
    k = &shared;
    const int hit = pipe_index_find(&s_pipe_idx, s_pipes, s_pipe_n, k);
    if (hit >= 0) {
        if (s_cpu_profile) {
            s_cpu_profile_stats.pipeline_hits++;
            cpu_profile_add(GEGPU_CPU_PIPELINE_LOOKUP, profile_started);
        }
        return s_pipes[hit].pipe;
    }
    if (s_cpu_profile) {
        s_cpu_profile_stats.pipeline_misses++;
        cpu_profile_add(GEGPU_CPU_PIPELINE_LOOKUP, profile_started);
    }
    /* A full cache grows instead of refusing the state: a refused pipeline used to drop
     * its whole batch silently once the cache held 192 distinct keys. */
    if (s_pipe_n == s_pipe_cap) {
        int cap = s_pipe_cap ? s_pipe_cap * 2 : PIPE_CACHE_INITIAL;
        PipeEnt *grown = (PipeEnt *)realloc(s_pipes, (size_t)cap * sizeof(*grown));
        if (!grown) return VK_NULL_HANDLE;
        s_pipes = grown;
        s_pipe_cap = cap;
    }
    if (!pipe_index_reserve(&s_pipe_idx, s_pipes, s_pipe_n)) return VK_NULL_HANDLE;
    VkPipeline p = prewarm_take(k, 0);
    if (!p) p = special_take_general(k, 0);
    if (!p) p = pipe_create(k, 0);
    if (!p) return VK_NULL_HANDLE;
    s_cnt_nokill_pipes += k->nokill;
    s_pipes[s_pipe_n].key = *k; s_pipes[s_pipe_n].pipe = p;
    pipe_index_put(&s_pipe_idx, k, s_pipe_n);
    s_pipe_n++;
    return p;
}

/* The RMW pipelines (#2109): their own caches under the same key, one per depth mode (`zshader`:
 * the shader tests and writes depth, record_rmw_range). */
static VkPipeline pipe_get_rmw(const PipeKey *k, int zshader) {
    const int m = zshader ? 1 : 0;
    const PipeKey shared = pipe_shared_key(k, 1 + m);
    k = &shared;
    const int hit = pipe_index_find(&s_rmw_pipe_idx[m], s_rmw_pipes[m], s_rmw_pipe_n[m], k);
    if (hit >= 0) return s_rmw_pipes[m][hit].pipe;
    if (s_rmw_pipe_n[m] == s_rmw_pipe_cap[m]) {
        int cap = s_rmw_pipe_cap[m] ? s_rmw_pipe_cap[m] * 2 : 16;
        PipeEnt *grown = (PipeEnt *)realloc(s_rmw_pipes[m], (size_t)cap * sizeof(*grown));
        if (!grown) return VK_NULL_HANDLE;
        s_rmw_pipes[m] = grown;
        s_rmw_pipe_cap[m] = cap;
    }
    if (!pipe_index_reserve(&s_rmw_pipe_idx[m], s_rmw_pipes[m], s_rmw_pipe_n[m])) return VK_NULL_HANDLE;
    VkPipeline p = prewarm_take(k, 1 + m);
    if (!p) p = special_take_general(k, 1 + m);
    if (!p) p = pipe_create(k, 1 + m);
    if (!p) return VK_NULL_HANDLE;
    s_rmw_pipes[m][s_rmw_pipe_n[m]].key = *k; s_rmw_pipes[m][s_rmw_pipe_n[m]].pipe = p;
    pipe_index_put(&s_rmw_pipe_idx[m], k, s_rmw_pipe_n[m]);
    s_rmw_pipe_n[m]++;
    return p;
}

/* ---- descriptors ------------------------------------------------------------------------ */

/* Point a set's sampled binding `at` at `view` through `smp`. Nothing the GPU has yet to run names the set. */
static void descriptor_point(VkDescriptorSet set, uint32_t at, VkImageView view, VkSampler smp) {
    VkDescriptorImageInfo dii = { smp, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkWriteDescriptorSet wr = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
    wr.dstSet = set; wr.dstBinding = at; wr.descriptorCount = 1;
    wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    wr.pImageInfo = &dii;
    vkUpdateDescriptorSets(s_dev, 1, &wr, 0, NULL);
}

/* The words' samplers (psp.frag whole_quad), by wrap mode: bit 0 clamps U, bit 1 V. */
static VkSampler s_words_smp[4];
static VkSampler words_sampler(int clamp_u, int clamp_v) { return s_words_smp[(clamp_u ? 1 : 0) | (clamp_v ? 2 : 0)]; }

/* A set 0 (or 3, a palette): binding 0 is the image, binding 1 its texels as words for psp.frag's whole-number filter. No draw
 * reads the words of any other image (build_state), so there the white texture's stand in: s_white_words is made before the first
 * such set (gegpu_init). */
static VkDescriptorSet make_texture_descriptor(VkImageView view, VkSampler smp, VkImageView words, VkSampler words_smp,
                                               VkDescriptorPool pool) {
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    dai.descriptorPool = pool; dai.descriptorSetCount = 1; dai.pSetLayouts = &s_dlayout;
    VkDescriptorSet set = VK_NULL_HANDLE;
    uint64_t alloc_started = cpu_profile_now();
    VkResult alloc_result = vkAllocateDescriptorSets(s_dev, &dai, &set);
    if (s_cpu_profile) {
        cpu_profile_add(GEGPU_CPU_DESCRIPTOR_ALLOC, alloc_started);
        if (alloc_result == VK_SUCCESS) s_cpu_profile_stats.descriptor_allocations++;
    }
    if (alloc_result != VK_SUCCESS) return VK_NULL_HANDLE;
    uint64_t update_started = cpu_profile_now();
    descriptor_point(set, 0u, view, smp);
    descriptor_point(set, 1u, words, words_smp);
    if (s_cpu_profile) {
        cpu_profile_add(GEGPU_CPU_DESCRIPTOR_UPDATE, update_started);
        s_cpu_profile_stats.descriptor_updates += 1;
    }
    return set;
}
static VkDescriptorSet make_descriptor(VkImageView view, VkSampler smp, VkDescriptorPool pool) {
    return make_texture_descriptor(view, smp, s_white_words, s_words_smp[3], pool);
}

/* A set-2 (u_dst) set holding `view`. */
static VkDescriptorSet make_dst_descriptor(VkImageView view, VkDescriptorPool pool) {
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    dai.descriptorPool = pool; dai.descriptorSetCount = 1; dai.pSetLayouts = &s_dst_dlayout;
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(s_dev, &dai, &set) != VK_SUCCESS) return VK_NULL_HANDLE;
    descriptor_point(set, 0u, view, s_smp[0]);
    return set;
}

/* Point a target's RMW set at its image `view` and at the shader-depth buffer s_rmw_zbuf. */
static void rmw_descriptor_point(VkDescriptorSet set, VkImageView view) {
    VkDescriptorImageInfo dii = { VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL };
    VkDescriptorBufferInfo dbi = { s_rmw_zbuf, 0, VK_WHOLE_SIZE };
    VkWriteDescriptorSet wr[2] = { { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET },
                                   { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET } };
    wr[0].dstSet = set; wr[0].dstBinding = 0; wr[0].descriptorCount = 1;
    wr[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    wr[0].pImageInfo = &dii;
    wr[1].dstSet = set; wr[1].dstBinding = 1; wr[1].descriptorCount = 1;
    wr[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    wr[1].pBufferInfo = &dbi;
    vkUpdateDescriptorSets(s_dev, 2, wr, 0, NULL);
}

/* A target's RMW set 2 (#2109): its own image as a storage image in GENERAL, and the shared
 * shader-depth buffer s_rmw_zbuf. */
static VkDescriptorSet make_rmw_descriptor(VkImageView view) {
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    dai.descriptorPool = s_dpool_rmw; dai.descriptorSetCount = 1; dai.pSetLayouts = &s_rmw_dlayout;
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(s_dev, &dai, &set) != VK_SUCCESS) return VK_NULL_HANDLE;
    rmw_descriptor_point(set, view);
    return set;
}

/* ---- batch submission (GPU only, no VRAM I/O) ------------------------------------------- */

static uint32_t s_flushgen = 1;            /* bumped per submit: invalidates state template */

static const SnapRect k_snap_rect_empty = { 0, 0, 0, 0 };

/* What pending_rows has covered of the queued batches: the box, how many batches, and how much
 * of the last of them. */
static SnapRect s_pend_box;
static uint32_t s_pend_batches, s_pend_count;

static void batches_reset(void) {
    s_nbatch = 0; s_nverts = 0;
    s_nwbatch = 0;
    s_ntnl = 0; s_ntnlp = 0;
    s_nlight = 0; s_nlights = 0;
    s_pend_box = k_snap_rect_empty;
    s_pend_batches = s_pend_count = 0;
    s_flushgen++;
    for (int i = 0; i < s_tex_n; i++) s_tex[i].pending = 0;
}


static int snap_rect_empty(const SnapRect *r) { return r->x0 >= r->x1 || r->y0 >= r->y1; }

static void snap_rect_union(SnapRect *a, const SnapRect *b) {
    if (snap_rect_empty(b)) return;
    if (snap_rect_empty(a)) { *a = *b; return; }
    if (b->x0 < a->x0) a->x0 = b->x0;
    if (b->y0 < a->y0) a->y0 = b->y0;
    if (b->x1 > a->x1) a->x1 = b->x1;
    if (b->y1 > a->y1) a->y1 = b->y1;
}

static int snap_rect_overlap(const SnapRect *a, const SnapRect *b) {
    if (snap_rect_empty(a) || snap_rect_empty(b)) return 0;
    return a->x0 < b->x1 && b->x0 < a->x1 && a->y0 < b->y1 && b->y0 < a->y1;
}

/* The guest pixels [*g0, *g1) of one axis that can hold a fragment of a primitive whose vertices
 * span [lo, hi] guest pixels, within [lim0, lim1). Vertices are guest pixels (psp.vert maps
 * x/256 - 1, y/136 - 1, onto a viewport of the image's device pixels), every primitive is a
 * triangle, and Vulkan covers a device pixel d only when its centre d + 0.5 lies inside the
 * triangle, so inside [lo x s, hi x s] at render scale s. Device pixel d lies in guest pixel
 * floor(d / s). The bound takes both edges as covered and widens them by 1/16 of a device pixel
 * for the rasteriser's vertex snapping (4 sub-pixel bits at the least) and float rounding,
 * which never reaches a further pixel centre. No wider: a target's drawn box is built from it
 * (batch_drawn_rect), a write-back writes that box, and a pixel of margin past the draw would
 * carry this image's copy of another target's pixels (#3969). */
static void verts_span(float lo, float hi, int lim0, int lim1, int *g0, int *g1) {
    const double s = (double)s_scale, eps = 1.0 / 16.0;
    /* Clamp in double before converting: a guard-band vertex may lie far outside int range. */
    const double m0 = (double)lim0 - 1.0, m1 = (double)lim1 + 1.0;
    double a = (double)lo, z = (double)hi;
    if (!(a >= m0)) a = m0;                /* NaN too */
    if (a > m1) a = m1;
    if (!(z <= m1)) z = m1;
    if (z < m0) z = m0;
    const double d0 = ceil(a * s - 0.5 - eps), d1 = floor(z * s - 0.5 + eps);
    int x0 = (int)floor(d0 / s), x1 = (int)floor(d1 / s) + 1;
    if (d1 < d0) x1 = x0;                  /* no pixel centre inside: nothing drawn */
    if (x0 < lim0) x0 = lim0;
    if (x0 > lim1) x0 = lim1;
    if (x1 > lim1) x1 = lim1;
    if (x1 < x0) x1 = x0;
    *g0 = x0;
    *g1 = x1;
}

/* A batch's projected extent clipped to its scissor and the framebuffer. Write-backs use
 * the pixels the extent can cover. Hazards between batches keep the extra overlap margin. */
static SnapRect raster_rect(const Batch *b, float x0, float y0, float x1, float y1, int exact) {
    SnapRect r = k_snap_rect_empty;
    int sx0 = b->sx, sy0 = b->sy, sx1 = b->sx + b->sw, sy1 = b->sy + b->sh;
    if (sx0 < 0) sx0 = 0;
    if (sy0 < 0) sy0 = 0;
    if (sx1 > FB_W) sx1 = FB_W;
    if (sy1 > FB_H) sy1 = FB_H;
    if (exact) {
        if (sx1 < sx0) sx1 = sx0;
        if (sy1 < sy0) sy1 = sy0;
        verts_span(x0, x1, sx0, sx1, &r.x0, &r.x1);
        verts_span(y0, y1, sy0, sy1, &r.y0, &r.y1);
        return r;
    }
    /* Clamp in float before converting: a guard-band vertex may lie far outside int range. */
    float fx0 = floorf(x0) - 1.0f, fy0 = floorf(y0) - 1.0f;
    float fx1 = ceilf(x1) + 2.0f, fy1 = ceilf(y1) + 2.0f;
    r.x0 = fx0 <= (float)sx0 ? sx0 : (fx0 >= (float)sx1 ? sx1 : (int)fx0);
    r.y0 = fy0 <= (float)sy0 ? sy0 : (fy0 >= (float)sy1 ? sy1 : (int)fy0);
    r.x1 = fx1 >= (float)sx1 ? sx1 : (fx1 <= (float)sx0 ? sx0 : (int)fx1);
    r.y1 = fy1 >= (float)sy1 ? sy1 : (fy1 <= (float)sy0 ? sy0 : (int)fy1);
    return r;
}

static SnapRect verts_rect_box(const Batch *b, uint32_t first, uint32_t count, int exact) {
    if (!count) return k_snap_rect_empty;
    const GpuVert *v = &s_vcpu[first];
    float x0 = v[0].x, x1 = v[0].x, y0 = v[0].y, y1 = v[0].y;
    for (uint32_t i = 1; i < count; i++) {
        if (v[i].x < x0) x0 = v[i].x;
        if (v[i].x > x1) x1 = v[i].x;
        if (v[i].y < y0) y0 = v[i].y;
        if (v[i].y > y1) y1 = v[i].y;
    }
    return raster_rect(b, x0, y0, x1, y1, exact);
}

static SnapRect verts_rect(const Batch *b, uint32_t first, uint32_t count) {
    return verts_rect_box(b, first, count, 0);
}

/* ge.c's projected PRIM bounds already include a pixel for shader rounding. */
static SnapRect tnl_rect(const Batch *b, uint32_t first, uint32_t count, int exact) {
    if (!count) return k_snap_rect_empty;
    float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
    /* The boxes are in staging order, so by first reference: find the first PRIM that ends
     * past `first`, then walk while PRIMs start before the range's end. */
    uint32_t lo = 0, hi = s_ntnlp;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        if (s_tnl_box[mid].end <= first) lo = mid + 1u; else hi = mid;
    }
    for (uint32_t i = lo; i < s_ntnlp && s_tnl_box[i].first < first + count; i++) {
        const TnlBox *t = &s_tnl_box[i];
        if (t->x0 < x0) x0 = t->x0;
        if (t->y0 < y0) y0 = t->y0;
        if (t->x1 > x1) x1 = t->x1;
        if (t->y1 > y1) y1 = t->y1;
    }
    if (x0 > x1) return k_snap_rect_empty;
    return raster_rect(b, x0, y0, x1, y1, exact);
}

static SnapRect batch_rect(const Batch *b) {
    return b->key.tnl ? tnl_rect(b, b->first, b->count, 0) : verts_rect(b, b->first, b->count);
}

/* Whether the batch can change a value of the depth buffer: EQUAL passes only where the value it
 * writes is there already, NEVER nowhere. */
static int batch_moves_depth(const Batch *b) {
    return b->key.zwrite && b->key.zfunc != VK_COMPARE_OP_NEVER && b->key.zfunc != VK_COMPARE_OP_EQUAL;
}

/* The drawn box the batches arr[i, j) add to their target (target_note_drawn): a through-mode
 * batch's exact box (verts_rect_box); a T&L batch's tnl_rect, from ge.c's corner bound without the
 * overlap margin (#3969). `depth`, or NULL, takes the box of those that write depth. */
static SnapRect batches_drawn_rect(const Batch *arr, uint32_t i, uint32_t j, SnapRect *depth) {
    SnapRect r = k_snap_rect_empty;
    if (depth) *depth = k_snap_rect_empty;
    for (uint32_t k = i; k < j; k++) {
        const Batch *b = &arr[k];
        SnapRect box = b->key.tnl ? tnl_rect(b, b->first, b->count, 1) : verts_rect_box(b, b->first, b->count, 1);
        snap_rect_union(&r, &box);
        if (depth && b->key.zwrite) snap_rect_union(depth, &box);
    }
    return r;
}

/* The box the queued batches draw. A title reading its VRAM between draws asks once per vertex,
 * so each call covers only what was queued since the last one. */
static SnapRect pending_box(void) {
    for (uint32_t i = s_pend_batches ? s_pend_batches - 1u : 0u; i < s_nbatch; i++) {
        const Batch *b = &s_batch[i];
        const uint32_t done = i + 1u == s_pend_batches ? s_pend_count : 0u;
        if (b->count <= done) continue;
        SnapRect r = b->key.tnl ? tnl_rect(b, b->first + done, b->count - done, 0)
                                : verts_rect(b, b->first + done, b->count - done);
        snap_rect_union(&s_pend_box, &r);
    }
    if (s_nbatch) {
        s_pend_batches = s_nbatch;
        s_pend_count = s_batch[s_nbatch - 1u].count;
    }
    return s_pend_box;
}

/* The GE logic operation (#3285), which ge.c compose_px_rgba applies to the colour it stores: after
 * the blend and the dither, on the 8-bit channels against the destination's, before the 16-bit
 * store snap; the stencil (alpha) and clear mode take none. psp.frag runs it in the same place, so a
 * state with one blends in the shader (build_state) and, where the operation reads the destination,
 * reads it as a shader blend does. Every operation is bitwise, and a 5650, 5551 or 4444 channel is
 * stored by truncation and read back by bit replication, which copies each kept bit: an operation on
 * the snapped channels gives the snapped result of ge.c's 8-bit operation, bit for bit. COPY (3)
 * stores the colour unchanged, so it is no operation. The op rides in bl[0] bits 24-27 under
 * BL_LOGIC (psp.frag reads pc.bl.x >> 24). */
#define BL_LOGIC (1u << 28)
#define BL_LOGIC_SHIFT 24
#define BL_FINER (1u << 30)   /* psp.frag may be finer than a PSP: not psp_exact (bit 29 is BL_WMASK) */

/* Are a picture's texels to be a PSP's own, step for step, at render scale `scale`? The one place that decides it. Authentic is as
 * close to a PSP as it can be, at every scale. Enhanced is the same game looking better: exact at 1x, where the pixels are
 * a PSP's, and above it as fine as the card filters. */
static int psp_exact(int scale) { return !g_ace_on || scale <= 1; }
/* Are ordinary 8888 sums and differences a PSP's own, which cuts each product before it adds (PSP-GE-EXACT-001)? The shader
 * needs the pixel below for that, one overlapping primitive after another. Authentic does it where the card orders those reads
 * by itself. On any other card every overlap would cost a copy of the picture, for one or two steps of a colour. */
static int s_exact_blend = -1;   /* -1: that rule. 0 or 1: a selftest's choice */
static int blend_exact(void) {
    return s_exact_blend >= 0 ? s_exact_blend : !g_ace_on && !g_timing_package_on && s_dst_interlock;
}
/* psp.frag's own texel reads (whole_index, ct_place) wrap at a power of two, as every side of a texture is. An image a
 * texture pack draws over part of a texture (s_tex_bound_cover) can have any side: such a draw keeps the sampler. */
static int pc_tex_wraps(const PushPC *pc) {
    const int w = (int)pc->texsize[0], h = (int)pc->texsize[1];
    return !(w & (w - 1)) && !(h & (h - 1));
}
static void pc_set_scale(PushPC *pc, int scale) {
    /* The low byte: guest-pixel dither keying at higher scales. The rest is the write mask (BL_WMASK_RGB_SHIFT). */
    pc->bl[1] = (int32_t)(((uint32_t)pc->bl[1] & ~0xFFu) | (uint32_t)scale);
    pc->bl[0] = (int32_t)(((uint32_t)pc->bl[0] & ~BL_FINER) | (psp_exact(scale) ? 0u : BL_FINER));
}
static int ge_logic_active(const GeState *g) {
#if SR_GPU_LOGIC_MUTANT == 4
    return g->logic_op_enable && (g->logic_op & 15u) != 3u;    /* clear mode too */
#else
    return !g->clear && g->logic_op_enable && (g->logic_op & 15u) != 3u;
#endif
}

/* A write mask that keeps some bits of a channel and writes others (#3294): the colour write mask
 * is per channel, so psp.frag merges the kept bits from the destination (bl[0] BL_WMASK), as the
 * last step of the pixel. bl[1] bits 8-31 carry the RGB mask on the framebuffer's native lattice, above the
 * render scale; a clear's alpha mask rides in bl[3] bits 24-31. */
#define BL_WMASK (1u << 29)
#define BL_WMASK_RGB_SHIFT 8

/* Does logic operation `op` read the destination? CLEAR (0), COPY_INVERTED (12) and SET (15)
 * store a value of the source colour alone. */
static int logic_op_reads_dst(uint32_t op) {
    op &= 15u;
    return op != 0u && op != 12u && op != 15u;
}

/* A logic-op batch (BL_LOGIC) whose operation reads the destination. */
static int batch_logic_reads_dst(const Batch *b) {
#if SR_GPU_LOGIC_MUTANT == 5
    (void)b;
    return 0;
#else
    const uint32_t bl = (uint32_t)b->pc.bl[0];
    return (bl & BL_LOGIC) && logic_op_reads_dst(bl >> BL_LOGIC_SHIFT);
#endif
}

static int batch_reads_dst(const Batch *b) {
    return (((uint32_t)b->pc.cfg[0] >> 8) & (F_SHBLEND | F_STENCIL)) != 0 || batch_logic_reads_dst(b) ||
           ((uint32_t)b->pc.bl[0] & BL_WMASK) != 0u;
}

/* Which destination-reading batches keep their op on the snapshot path (#2109). A batch that
 * textures from its own target (tsnap) samples the destination copy, and submit_list takes that
 * copy afresh before a destination-reading batch whose box meets what the op has drawn; an
 * interlock op takes no copy, so its texels would be older than the primitives before it. A batch
 * that also blends in fixed function would have no colour attachment to blend into; build_state
 * makes none (a stencil test, a 16-bit target or dithering routes the blend to the shader, which
 * is what makes a batch read the destination), so that line only keeps the rule closed. A batch
 * that needs shader-owned depth (rmw_shader_depth) keeps the snapshot path while the host depth
 * buffer is D32 (depth=32, s_depth32): zrun_copy and psp.frag hold depth as packed 16-bit values.
 * Light for every pixel (PipeKey.light) has no interlock shader: psp.frag is long, and the snapshot path draws the
 * same pixels. A batch of a set of stencil passes (Batch.mp) reads the stencil from before the set, which the
 * interlock's live destination no longer holds once an earlier pass of the set has drawn. */
static int rmw_shader_depth(const Batch *b);
static int rmw_refuses(const Batch *b) {
    if (b->key.blend_on || b->mp || b->key.light) return 1;
#if SR_GPU_DSTREAD_MUTANT != 7
    if (b->tsnap) return 1;
#endif
#if SR_GPU_DSTREAD_MUTANT == 15
    if (rmw_shader_depth(b)) return 1;
#else
    if (s_depth32 && rmw_shader_depth(b)) return 1;
#endif
    return 0;
}

/* EQUAL under a mask of 0 (batch_exact_texel, or a title's own): the color test turns no pixel away. */
static int ctest_passes_all(const Batch *b) {
    const uint32_t flags = (uint32_t)b->pc.cfg[0] >> 8;
    return ((flags >> F_CTEST_FUNC_SHIFT) & 3u) == 2u && b->pc.fixb[3] == 0.0f;
}

/* The rmwzfb rule (#2109): the early depth test of the RMW variant writes depth before the
 * shader runs, so a batch whose shader may kill a fragment that the depth test already wrote
 * needs the depth test and write in the shader, after its kills (record_rmw_range): with depth
 * writes on, the alpha test (anything but ALWAYS), the color test (F_CTEST, set for every function
 * but ALWAYS), the transform-mode depth range when it is narrower than 0-65535, or a stencil-fail
 * KEEP that can run. */
static int rmw_shader_depth(const Batch *b) {
#if SR_GPU_DSTREAD_MUTANT == 3
    (void)b;
    return 0;
#else
    const uint32_t flags = (uint32_t)b->pc.cfg[0] >> 8;
    if (!b->key.zwrite) return 0;
    if (((uint32_t)b->pc.cfg[1] & 7u) != 1u) return 1;
    /* lod_span_q rejects fragments outside the original triangle after clipping. */
    if ((flags & (F_PERSP | F_LODFRAG)) == (F_PERSP | F_LODFRAG)) return 1;
#if SR_GPU_DSTREAD_MUTANT != 6
    if ((flags & F_CTEST) && !ctest_passes_all(b)) return 1;
#endif
#if SR_GPU_DSTREAD_MUTANT != 11
    if ((flags & F_PERSP) && (b->pc.cfg[2] > 0 || b->pc.cfg[3] < 65535)) return 1;
#endif
#if SR_GPU_DSTREAD_MUTANT != 12
    if ((flags & F_STENCIL) && ((uint32_t)b->pc.bl[3] & 7u) == 0u && ((uint32_t)b->pc.bl[2] & 7u) != 1u)
        return 1;
#endif
    return 0;
#endif
}

/* A target whose RMW objects could not be made keeps the snapshot path for its ops; the first
 * such target in a run says so once, so the fallback stays visible. */
static void rmw_target_fallback(const char *what) {
    static int said;
    if (said) return;
    said = 1;
    fprintf(stderr, "gegpu: a target could not make %s; its ops keep the destination snapshot\n", what);
}

/* Can an op into `t` take the interlock at all? The device must have it, and the target its RMW
 * objects (a target in s_tgts; a wing canvas has none). The one test op_rmw, which routes an op, and
 * interlock_orders, which predicts it when a batch is built, share. */
static int target_has_rmw(const Target *t) { return s_dst_interlock && t && t->rmw_set && t->fb_rmw; }

/* Does the op [0, n) of `arr` into `t` take the interlock? It must read the destination, no batch
 * that does may be one rmw_refuses names, and the target must have its RMW objects
 * (target_has_rmw). The host twin does not enter the decision: the image is drawn
 * as in a twin-off run, and the twin's pass follows the op (submit_range). */
static int op_rmw(const Target *t, const Batch *arr, uint32_t n) {
    if (!target_has_rmw(t)) return 0;
#if SR_GPU_DSTREAD_MUTANT == 8
    if (s_twin) return 0;
#endif
    int reads = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (!batch_reads_dst(&arr[i])) continue;
        if (rmw_refuses(&arr[i])) return 0;
        reads = 1;
    }
    return reads;
}

/* Copy target `t` into the snapshot image in the open command buffer: the one copy recipe of
 * snapshot_refresh and submit_pending.
 *
 * When the snapshot already holds `t` and the dirty box accounts for everything drawn into it
 * since (s_snap_dirty_gen is t's current render_gen), only the box's rows are copied: outside the
 * box the snapshot already equals the target, so the result is the same image a full copy gives.
 * Any other state copies the whole target. A full copy moves scale^2 times the guest frame; a
 * title that blends against the destination a hundred times a frame spent its frame time on
 * those copies at 3x and 4x.
 *
 * The box's rows are copied whole (#3552). The validation layer's synchronization validation
 * tracks a region narrower than the image as one range per row, which a later whole-image access
 * does not merge, and carries every range into each later render pass of the command buffer. The
 * points case's stencil list at 4x, 466 copies of boxes with 240 different left and right edges,
 * grew past 10 GB under it; with whole rows the run peaks at about 240 MB. Whole rows moved 1.5
 * times the box's pixels there, and 0.7 times what full copies move.
 *
 * The copy records two barrier commands: one moves the target and the snapshot to their transfer
 * layouts, one moves them on. The snapshot goes back to SHADER_READ_ONLY. The target goes to
 * `t_after`: SHADER_READ_ONLY where it may be sampled next, or COLOR_ATTACHMENT_OPTIMAL when
 * submit_pending records the target's next render pass right after the copy, which saves that
 * pass a transition of its own. A shader-blend title records one copy for most of its blended
 * batches, so these barriers were most of the copy's cost. */
static void snapshot_copy_record(Target *t, VkImageLayout t_after) {
    SnapRect r = { 0, 0, FB_W, FB_H };
    if (s_snap_src == t && s_snap_tracked && s_snap_dirty_gen == t->render_gen &&
        !snap_rect_empty(&s_snap_dirty)) {
        r = s_snap_dirty;
        if (r.x0 < 0) r.x0 = 0;
        if (r.y0 < 0) r.y0 = 0;
        if (r.x1 > FB_W) r.x1 = FB_W;
        if (r.y1 > FB_H) r.y1 = FB_H;
        if (snap_rect_empty(&r)) r = (SnapRect){ 0, 0, FB_W, FB_H };
        r.x0 = 0;
        r.x1 = FB_W;
    }
    s_replay_stats.snapshot_barriers +=
        to_layout_pair(s_cmd, t->img, &t->layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       s_snapimg, &s_snap_layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy ic = {0};
    ic.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ic.srcSubresource.layerCount = 1;
    ic.dstSubresource = ic.srcSubresource;
    ic.srcOffset.x = r.x0 * s_scale; ic.srcOffset.y = r.y0 * s_scale;
    ic.dstOffset = ic.srcOffset;
    ic.extent.width = (uint32_t)((r.x1 - r.x0) * s_scale);
    ic.extent.height = (uint32_t)((r.y1 - r.y0) * s_scale);
    ic.extent.depth = 1;
    vkCmdCopyImage(s_cmd, t->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   s_snapimg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
    s_replay_stats.snapshot_copy_px += (unsigned long long)ic.extent.width * ic.extent.height;
#ifdef SR_GPU_COHERENCE_SELFTEST
    if (ic.srcOffset.x != 0 || ic.extent.width != (uint32_t)(FB_W * s_scale))
        s_snapbar_probe.part_row_copies++;
#endif
    s_replay_stats.snapshot_barriers +=
        to_layout_pair(s_cmd, s_snapimg, &s_snap_layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                       t->img, &t->layout, t_after);
#ifndef SR_TWIN_SELFTEST_SKIP_SITE_SNAPSHOT
    if (s_twin && t->timg) {
        /* The twin snapshot takes the same guest rectangle of the twin, so it holds the twin of
         * what s_snapimg holds: the same dirty-box reasoning applies to the pair, within one seed
         * of the twin. After a re-seed, or for another target's twin, it takes the whole image. */
        if (t->tgen != t->wgen) twin_seed_target(t, 0);   /* never snapshot a twin that is behind */
        SnapRect tr = r;
        if (s_tsnap_src != t || s_tsnap_seed != t->tseed) tr = (SnapRect){ 0, 0, FB_W, FB_H };
        s_tsnap_src = t;
        s_tsnap_seed = t->tseed;
        VkImageCopy tic = ic;
        tic.srcOffset.x = tr.x0 * s_tscale; tic.srcOffset.y = tr.y0 * s_tscale;
        tic.dstOffset = tic.srcOffset;
        tic.extent.width = (uint32_t)((tr.x1 - tr.x0) * s_tscale);
        tic.extent.height = (uint32_t)((tr.y1 - tr.y0) * s_tscale);
        to_layout(s_cmd, t->timg, VK_IMAGE_ASPECT_COLOR_BIT, &t->tlayout,
                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        to_layout(s_cmd, s_tsnapimg, VK_IMAGE_ASPECT_COLOR_BIT, &s_tsnap_layout,
                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdCopyImage(s_cmd, t->timg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       s_tsnapimg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &tic);
#ifdef SR_GPU_COHERENCE_SELFTEST
        if (tic.srcOffset.x != 0 || tic.extent.width != (uint32_t)(FB_W * s_tscale))
            s_snapbar_probe.part_row_copies++;
#endif
        to_layout(s_cmd, s_tsnapimg, VK_IMAGE_ASPECT_COLOR_BIT, &s_tsnap_layout,
                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        to_layout(s_cmd, t->timg, VK_IMAGE_ASPECT_COLOR_BIT, &t->tlayout,
                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        s_cnt_twin_copies++;
    }
#endif
}

/* The snapshot now holds exactly `t`. */
static void snapshot_note_copied(Target *t) {
    s_snap_src = t;
    s_snap_srcgen = t->render_gen;
    s_snap_dirty = k_snap_rect_empty;
    s_snap_dirty_gen = t->render_gen;
    s_snap_tracked = 1;
}

/* Would a shader-blend batch with box `box`, drawn after the not yet recorded `before`, read
 * anything from the snapshot that a fresh copy of `t` would not hold? */
static int snapshot_stale_for(const Target *t, const SnapRect *box, const SnapRect *before) {
    if (s_snap_src != t || !s_snap_tracked || s_snap_dirty_gen != t->render_gen) return 1;
    SnapRect dirty = s_snap_dirty;
    snap_rect_union(&dirty, before);
    return snap_rect_overlap(box, &dirty);
}

/* One destination-snapshot copy op, recorded on the GE chain like snapshot_refresh's. Only
 * submit_pending calls it, and it records `t`'s next render pass straight after, so the target is
 * left as that pass's colour attachment. */
static int snapshot_copy_op(Target *t) {
    if (!cmd_batch_begin(0)) return 0;
    uint64_t region_started = cpu_profile_now();
#if SR_GPU_SNAPBAR_MUTANT == 2
    snapshot_copy_record(t, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
#else
    snapshot_copy_record(t, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
#endif
#ifdef SR_GPU_COHERENCE_SELFTEST
    s_snapbar_probe.op_copies++;
    if (t->layout != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) s_snapbar_probe.op_target_not_attachment++;
    if (s_snap_layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) s_snapbar_probe.op_snapshot_not_sampled++;
#endif
    cpu_profile_add(GEGPU_CPU_SNAPSHOT_REGION, region_started);
    if (!cmd_batch_record(SR_PERF_GE_SNAPSHOT_COPY)) return 0;
    s_replay_stats.snapshot_copies++;
    if (s_cpu_profile) s_cpu_profile_stats.snapshot_copies++;
    if (sr_perf_enabled) sr_perf_ge_event(SR_PERF_GE_SNAPSHOT_COPIED, 1);
    snapshot_note_copied(t);
    s_cnt_snap++;
    return 1;
}

/* One render op's batches, as submit_range gathered them: [b0, b1) of `arr` (s_batch, or a wing
 * canvas's run of s_wbatch). */
typedef struct {
    const Batch *arr;
    uint32_t b0, b1, v0, tv0, p0, param_base, ntverts;
    /* twin_vertex_offset: where the twin's pass reads its vertices (s_tvcpu's copy, else vertex_offset) */
    VkDeviceSize vertex_offset, tvertex_offset, twin_vertex_offset;
    /* Light for every pixel: the staged corner that lies first in the slot, its place there, and what the draws
     * add to a corner's record number (firstInstance). */
    uint32_t l0, light_instance;
    VkDeviceSize light_offset;
    /* rmw_op: an interlock op, recorded by record_rmw_range as runs of one kind; rmw: this run
     * holds destination-reading batches, recorded in the depth-only pass with the RMW variant;
     * zshader: that run tests and writes depth in the shader, against s_rmw_zbuf. */
    int rmw_op, rmw, zshader;
} RangeRec;

static void record_range(Target *t, const RangeRec *r, int twin);

/* The dependency between two passes of an interlock op: depth and colour written by one (as an
 * attachment or a storage image) before the next tests, loads or stores them. The colour layout
 * changes in record_range (to_layout). s_cnt_rmw_breaks counts the image's, not its twin's. */
static void rmw_break(void) {
    VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER };
    mb.srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                       VK_ACCESS_SHADER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                       VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                       VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(s_cmd,
                         VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         0, 1, &mb, 0, NULL, 0, NULL);
}

/* A shader-depth run's depth (#2109): copy the guest box `g` of `t`'s depth image (or its twin's)
 * into s_rmw_zbuf before the run (`out` 0), at the offsets psp.frag addresses (row y at y times the
 * image's width, two D16 values to a word), and back after it (`out` 1). Both copies move the
 * values bit for bit. The box covers every fragment of the run (batch_rect holds its primitives
 * within the scissor); its left edge is taken down to an even column, because a depth copy's
 * buffer offset must be a multiple of 4. Every run, the image's and the twin's, shares the one
 * buffer: the barriers below order them because all of them are recorded for the one graphics
 * queue, which runs its submissions in order. */
static void zrun_copy(Target *t, int twin, const SnapRect *g, int out) {
    if (snap_rect_empty(g)) return;
    DepthEnt *d = t->dep;
    const VkImage img = twin ? d->timg : d->img;
    VkImageLayout *const layout = twin ? &d->tlayout : &d->layout;
    const uint32_t sc = (uint32_t)(twin ? s_tscale : s_scale), w = FB_W * sc, h = FB_H * sc;
    uint32_t x0 = (uint32_t)(g->x0 > 0 ? g->x0 : 0) * sc, y0 = (uint32_t)(g->y0 > 0 ? g->y0 : 0) * sc;
    uint32_t x1 = (uint32_t)g->x1 * sc, y1 = (uint32_t)g->y1 * sc;
    if (x1 > w) x1 = w;
    if (y1 > h) y1 = h;
    x0 &= ~1u;
    if (x0 >= x1 || y0 >= y1) return;
    VkBufferMemoryBarrier bb = { .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER };
    bb.srcQueueFamilyIndex = bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bb.buffer = s_rmw_zbuf; bb.offset = 0; bb.size = VK_WHOLE_SIZE;
    /* Earlier runs' shader accesses and copies of the buffer before this copy uses it. */
    bb.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                       VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    bb.dstAccessMask = out ? VK_ACCESS_TRANSFER_READ_BIT : VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(s_cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 1, &bb, 0, NULL);
    to_layout(s_cmd, img, VK_IMAGE_ASPECT_DEPTH_BIT, layout,
              out ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy c = {0};
    c.bufferOffset = ((VkDeviceSize)y0 * w + x0) * 2u;
    c.bufferRowLength = w;
    c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    c.imageSubresource.layerCount = 1;
    c.imageOffset.x = (int32_t)x0; c.imageOffset.y = (int32_t)y0;
    c.imageExtent.width = x1 - x0; c.imageExtent.height = y1 - y0; c.imageExtent.depth = 1;
    if (out) {
        vkCmdCopyBufferToImage(s_cmd, s_rmw_zbuf, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
        return;
    }
    vkCmdCopyImageToBuffer(s_cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s_rmw_zbuf, 1, &c);
    bb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    bb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(s_cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         0, 0, NULL, 1, &bb, 0, NULL);
}

/* An interlock op: runs of fixed-function batches in today's pass and runs of destination-reading
 * batches in the depth-only pass with the colour image in GENERAL, a dependency at every break.
 * A destination-reading run that holds a rmw_shader_depth batch owns depth in the shader for all
 * its batches: its depth goes into s_rmw_zbuf before the pass and back after it (zrun_copy), and its
 * pipelines test none. Color ends SHADER_READ_ONLY, as after record_range. `twin`: the same runs
 * into the host twin. */
static void record_rmw_range(Target *t, const RangeRec *r, int twin) {
    const Batch *arr = r->arr;
    VkImageLayout *const layout = twin ? &t->tlayout : &t->layout;
#if SR_GPU_DSTREAD_MUTANT == 2
    static Batch mutant[MAX_BATCH];
    memcpy(mutant + r->b0, arr + r->b0, (size_t)(r->b1 - r->b0) * sizeof(Batch));
    for (uint32_t i = r->b0; i < r->b1; i++) {
        if (!batch_reads_dst(&mutant[i])) continue;
        uint32_t bl = (uint32_t)mutant[i].pc.bl[0];
        mutant[i].pc.bl[0] = (int32_t)((bl & ~0xFFFFu) | ((bl & 0xFFu) << 8) | ((bl >> 8) & 0xFFu));
    }
    arr = mutant;
#endif
    for (uint32_t i = r->b0; i < r->b1;) {
        const int rmw = batch_reads_dst(&arr[i]);
        uint32_t j = i + 1u;
        while (j < r->b1 && batch_reads_dst(&arr[j]) == rmw) j++;
        int zshader = 0;
        for (uint32_t k = i; rmw && k < j && !zshader; k++) zshader = rmw_shader_depth(&arr[k]);
        SnapRect zbox = k_snap_rect_empty;
        for (uint32_t k = i; zshader && k < j; k++) {
            SnapRect box = batch_rect(&arr[k]);
            snap_rect_union(&zbox, &box);
        }
        rmw_break();
        if (!twin) s_cnt_rmw_breaks++;
        if (zshader && !twin) s_cnt_rmw_zruns++;
        RangeRec run = *r;
        run.arr = arr; run.b0 = i; run.b1 = j; run.rmw_op = 0; run.rmw = rmw; run.zshader = zshader;
        if (zshader) zrun_copy(t, twin, &zbox, 0);
        record_range(t, &run, twin);
#if SR_GPU_DSTREAD_MUTANT != 14
        if (zshader) zrun_copy(t, SR_GPU_DSTREAD_MUTANT == 16 ? 0 : twin, &zbox, 1);
#endif
        /* the fixed-function pass's final colour layout; the depth-only pass leaves it alone */
        *layout = rmw ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        if (rmw && !twin) s_cnt_rmw_batches += j - i;
        i = j;
    }
    to_layout(s_cmd, twin ? t->timg : t->img, VK_IMAGE_ASPECT_COLOR_BIT, layout,
              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

/* Record batches [r->b0, r->b1) as one render pass into `t`'s image, or (twin) into its host
 * twin with the twin's picture options, descriptor sets and snapshot. Color ends
 * SHADER_READ_ONLY (the render pass's final layout); an RMW run (r->rmw) leaves it GENERAL. */
typedef struct {
    VkDescriptorSet descriptor;
    VkRect2D scissor;
    float blend[4];
    int have_descriptor, have_scissor, have_blend;
} BatchCommandState;

typedef struct {
    int descriptor, scissor, blend;
} BatchCommandEmit;

#ifdef SR_GPU_COHERENCE_SELFTEST
typedef struct {
    unsigned descriptor_binds, scissors, blend_constants;
    unsigned render_pass_begins;
    unsigned dst_set_binds, dst_read_draws;
} GegpuSelftestRecordCommands;
static GegpuSelftestRecordCommands s_selftest_record_commands;
/* Sampled render targets (Batch.tsrc), counted over the whole run: the transitions
 * batch_source_readable recorded, and the draws recorded while the image they sample was tracked in
 * another layout than the one their set names (the coherence selftest wants none, in every case). */
static unsigned long long s_selftest_src_transitions, s_selftest_src_unreadable_draws;
/* The draws recorded so far in the render pass of an interlock run (RangeRec.rmw) that is being
 * recorded, -1 outside one and on any other thread. Inside such a pass every draw loads and stores
 * the pass's target in the interlock, so from its second draw on, the layer's WRITE_AFTER_WRITE on
 * that image is between two draws the interlock orders (#6076, tests/native/gpu_coherence_selftest.c). */
static _Thread_local int s_selftest_rmw_pass_draws = -1;
int gegpu_selftest_interlock_pass_draws(void) { return s_selftest_rmw_pass_draws; }
#endif

static BatchCommandEmit batch_command_state_update(BatchCommandState *state, VkDescriptorSet descriptor,
                                                    const VkRect2D *scissor, const float blend[4]) {
    BatchCommandEmit emit = {
        !state->have_descriptor || state->descriptor != descriptor,
        !state->have_scissor || state->scissor.offset.x != scissor->offset.x ||
            state->scissor.offset.y != scissor->offset.y ||
            state->scissor.extent.width != scissor->extent.width ||
            state->scissor.extent.height != scissor->extent.height,
        !state->have_blend || memcmp(state->blend, blend, sizeof(state->blend)) != 0,
    };
    if (emit.descriptor) state->descriptor = descriptor;
    if (emit.scissor) state->scissor = *scissor;
    if (emit.blend) memcpy(state->blend, blend, sizeof(state->blend));
    state->have_descriptor = 1;
    state->have_scissor = 1;
    state->have_blend = 1;
    return emit;
}

/* The image batch `b` samples when its texture is another render target's (Batch.tsrc): that
 * target's image, or in the twin's pass its twin where it has one (twin_dset); NULL for any other
 * batch. `layout` gets the image's tracked layout. `t` is the target the pass draws: a batch never
 * samples it directly (build_state gives a feedback read the snapshot). */
static VkImage batch_source_image(const Target *t, const Batch *b, int twin, VkImageLayout **layout) {
    Target *s = b->tsrc;
    if (!s || !s->used || s == t) return VK_NULL_HANDLE;
    if (twin && s->tset[b->tvar]) { *layout = &s->tlayout; return s->timg; }
    *layout = &s->layout;
    return s->img;
}

/* A batch that samples another render target binds a set that names the image SHADER_READ_ONLY.
 * build_state leaves the image so when it queues the batch, but the batch is recorded later, and
 * until then the image may move: a readback of that target (a texture read through another view of
 * VRAM, a depth read, a CPU read) or its present leaves it TRANSFER_SRC, and neither submits the
 * batches queued for another target, because the pixels they sample do not change (#3479). The
 * layout is this pass's requirement, so the transition back is recorded here, ahead of the pass and
 * in the command buffer that holds it: from the tracked layout, which keeps the pixels, and nothing
 * at all while the image is still readable. */
static void batch_source_readable(const Target *t, const Batch *b, int twin) {
    VkImageLayout *layout = NULL;
    const VkImage img = batch_source_image(t, b, twin, &layout);
    if (!img || *layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) return;
    to_layout(s_cmd, img, VK_IMAGE_ASPECT_COLOR_BIT, layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
#ifdef SR_GPU_COHERENCE_SELFTEST
    s_selftest_src_transitions++;
#endif
}

/* The lean of a batch's depth (PipeKey.zbias, depth=32 only; 0: none), for a chain that draws at
 * `scale`. Three parts, each for one way two draws of one plane come to differ:
 *   - the viewport's depth range, a quarter of a 16-bit step in depth itself: up, DEPTH32_LEAN at depth
 *     0 falling to none at 1; down, the other way round. It covers the vertex transform, whose sums near
 *     65535 round to hundredths of a step however small the depth they leave (a far surface's);
 *   - a constant bias, in units of the primitive's float exponent, for the end the range leaves out;
 *   - a slope bias: vertices are snapped to the PSP's 1/16 pixel, so two triangles of one tilted plane lie
 *     up to 1/16 guest pixel apart in x and in y, which is at most 1/8 guest pixel along the steeper. */
static void depth_lean(int zbias, int scale, float w, float h) {
    VkViewport vp = { 0, 0, w, h, zbias == 1 ? DEPTH32_LEAN : 0.0f, zbias == 2 ? 1.0f - DEPTH32_LEAN : 1.0f };
    vkCmdSetViewport(s_cmd, 0, 1, &vp);
    if (zbias == 1) vkCmdSetDepthBias(s_cmd, DEPTH32_LEAN_UNITS_UP, 0.0f, 0.125f * (float)scale);
    if (zbias == 2) vkCmdSetDepthBias(s_cmd, -DEPTH32_LEAN_UNITS_DOWN, 0.0f, -0.125f * (float)scale);
}

static void record_range(Target *t, const RangeRec *r, int twin) {
#if SR_GPU_DSTREAD_MUTANT == 9
    if (!twin)
#endif
    if (r->rmw_op) { record_rmw_range(t, r, twin); return; }
    const int rmw = r->rmw;
    VkPipelineLayout playout = rmw ? s_playout_rmw : s_playout;
    if (twin) {
        to_layout(s_cmd, t->timg, VK_IMAGE_ASPECT_COLOR_BIT, &t->tlayout,
                  rmw ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        to_layout(s_cmd, t->dep->timg, VK_IMAGE_ASPECT_DEPTH_BIT, &t->dep->tlayout,
                  VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    } else {
        to_layout(s_cmd, t->img, VK_IMAGE_ASPECT_COLOR_BIT, &t->layout,
                  rmw ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        to_layout(s_cmd, t->dep->img, VK_IMAGE_ASPECT_DEPTH_BIT, &t->dep->layout,
                  VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    }
    for (uint32_t i = r->b0; i < r->b1; i++) batch_source_readable(t, &r->arr[i], twin);

    /* each chain draws at its own scale */
    const int scale = twin ? s_tscale : s_scale;
    const uint32_t cw = (uint32_t)(FB_W * scale), ch = (uint32_t)(FB_H * scale);
    VkRenderPassBeginInfo rbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
    rbi.renderPass = rmw ? s_rp_rmw : s_rp;
    rbi.framebuffer = rmw ? (twin ? t->tfb_rmw : t->fb_rmw) : (twin ? t->tfb : t->fb);
    rbi.renderArea.extent.width = cw; rbi.renderArea.extent.height = ch;
    vkCmdBeginRenderPass(s_cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
#ifdef SR_GPU_COHERENCE_SELFTEST
    s_selftest_record_commands.render_pass_begins++;
    s_selftest_rmw_pass_draws = rmw ? 0 : -1;
#endif

    /* the vertex NDC transform is resolution-independent: scaling the viewport IS the
     * internal-resolution upscale */
    int lean = 0;                          /* the depth lean in force (depth_lean) */
    depth_lean(lean, scale, (float)cw, (float)ch);
    const uint32_t b0 = r->b0, b1 = r->b1, v0 = r->v0, tv0 = r->tv0, p0 = r->p0;
    const uint32_t param_base = r->param_base;
    int bound_tnl = -1;
    VkDescriptorSet cur_params = VK_NULL_HANDLE;   /* set 1: the T&L records, or light for every pixel's */
    if (r->ntverts) {
        cur_params = s_cmd_slot->tset;
        vkCmdBindDescriptorSets(s_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, playout, 1, 1, &cur_params, 0, NULL);
    }
    /* set 2: the destination snapshot (the twin's pass reads the twin snapshot), or for an RMW
     * run the image the pass draws, the target or its twin, as a storage image */
    vkCmdBindDescriptorSets(s_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, playout, 2, 1,
                            rmw ? (twin ? &t->trmw_set : &t->rmw_set) : (twin ? &s_tdst_set : &s_dst_set),
                            0, NULL);
#ifdef SR_GPU_COHERENCE_SELFTEST
    s_selftest_record_commands.dst_set_binds++;
#endif
    /* set 3: the palette of a render target read as CLUT32 (psp.frag u_pal). Every pipeline's
     * fragment shader names the set, so each pass binds one: white until a batch brings its own. */
    VkDescriptorSet cur_pal = s_white_set;
    vkCmdBindDescriptorSets(s_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, playout, 3, 1, &cur_pal, 0, NULL);

    const int zmode = rmw ? 1 + (r->zshader != 0) : 0;   /* pipe_make's rmw */
    const GpuVert *verts = twin && s_tvcpu ? s_tvcpu : s_vcpu;
    VkPipeline cur = VK_NULL_HANDLE;
    /* Dynamic state and set 0 belong to this command buffer and this compatible layout. A fresh
     * render pass starts unknown; no remembered values cross a pass or command-buffer begin. */
    BatchCommandState batch_state = {0};
    DynState dyn_state = {0};
    for (uint32_t i = b0; i < b1; i++) {
        const Batch *b = &r->arr[i];
        const PipeKey pkey = rmw ? b->key : kill_variant_key(&b->key, &b->pc);
        PushPC pc = b->pc;
        if (twin) twin_pc(b, &pc);
        if (rmw) rmw_pc(&pc, &b->key);
        VkPipeline p = special_get(b, &pc, &pkey, zmode, verts);
        if (!p) p = rmw ? pipe_get_rmw(&pkey, r->zshader) : pipe_get(&pkey);
        if (s_special_due) special_wake();
        if (!p) {
            /* Not expected once the cache grows; say so rather than dropping silently. */
            static int pipe_drop_reported = 0;
            if (!pipe_drop_reported) {
                pipe_drop_reported = 1;
                fprintf(stderr, "gegpu: pipeline creation failed; a batch was dropped\n");
            }
            continue;
        }
        if (p != cur) {
            uint64_t bind_started = cpu_profile_now();
            vkCmdBindPipeline(s_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
            if (s_cpu_profile) {
                cpu_profile_add(GEGPU_CPU_BIND_RECORD, bind_started);
                s_cpu_profile_stats.pipeline_binds++;
            }
            cur = p;
        } else if (s_cpu_profile) {
            s_cpu_profile_stats.pipeline_bind_redundant++;
        }
        if (s_dyn_state) dyn_state_record(s_cmd, &dyn_state, &b->key, zmode);
        if (lean != (int)b->key.zbias) depth_lean(lean = (int)b->key.zbias, scale, (float)cw, (float)ch);
        VkRect2D sc = { { b->sx * scale, b->sy * scale },
                        { (uint32_t)(b->sw * scale), (uint32_t)(b->sh * scale) } };
        VkDescriptorSet dset = twin ? twin_dset(b) : b->dset;
        if (b->pset && b->pset != cur_pal) {
            cur_pal = b->pset;
            vkCmdBindDescriptorSets(s_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, playout, 3, 1, &cur_pal, 0, NULL);
        }
        BatchCommandEmit emit = batch_command_state_update(&batch_state, dset, &sc, b->bconst);
        if (emit.scissor) {
            vkCmdSetScissor(s_cmd, 0, 1, &sc);
#ifdef SR_GPU_COHERENCE_SELFTEST
            s_selftest_record_commands.scissors++;
#endif
        }
        if (emit.blend) {
            vkCmdSetBlendConstants(s_cmd, b->bconst);
#ifdef SR_GPU_COHERENCE_SELFTEST
            s_selftest_record_commands.blend_constants++;
#endif
        }
        vkCmdPushConstants(s_cmd, playout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, &pc);
        uint64_t bind_started = cpu_profile_now();
        if (emit.descriptor) {
            vkCmdBindDescriptorSets(s_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, playout, 0, 1, &dset, 0, NULL);
#ifdef SR_GPU_COHERENCE_SELFTEST
            s_selftest_record_commands.descriptor_binds++;
#endif
        }
        if (s_cpu_profile) {
            cpu_profile_add(GEGPU_CPU_BIND_RECORD, bind_started);
            if (emit.descriptor) s_cpu_profile_stats.descriptor_binds++;
            else s_cpu_profile_stats.descriptor_bind_redundant++;
        }
        if (b->key.light) {
            /* Each such batch starts both streams at its own first vertex: the lit corners are a shorter array. */
            const VkDeviceSize verts_at = (twin ? r->twin_vertex_offset : r->vertex_offset) +
                                          (VkDeviceSize)(b->first - v0) * sizeof(GpuVert);
            const VkDeviceSize light_at = r->light_offset + (VkDeviceSize)(b->light_first - r->l0) * sizeof(GpuLightVert);
            bind_vertices(s_cmd, s_cmd_slot->vbuf, verts_at);
            vkCmdBindVertexBuffers(s_cmd, 3, 1, &s_cmd_slot->lbuf, &light_at);
            bound_tnl = -1;
        } else if (bound_tnl != (int)b->key.tnl) {
            if (b->key.tnl) vkCmdBindVertexBuffers(s_cmd, 0, 1, &s_cmd_slot->tbuf, &r->tvertex_offset);
            else bind_vertices(s_cmd, s_cmd_slot->vbuf, twin ? r->twin_vertex_offset : r->vertex_offset);
            bound_tnl = (int)b->key.tnl;
        }
        const VkDescriptorSet params = b->key.light ? s_cmd_slot->lset : b->key.tnl ? s_cmd_slot->tset : cur_params;
        if (params != cur_params) {
            cur_params = params;
            vkCmdBindDescriptorSets(s_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, playout, 1, 1, &cur_params, 0, NULL);
        }
        const uint32_t first = b->key.light ? 0u : b->first - (b->key.tnl ? tv0 : v0);
        const uint32_t instance = b->key.light ? r->light_instance : b->key.tnl ? param_base - p0 : 0;
        vkCmdDraw(s_cmd, b->count, 1, first, instance);
#ifdef SR_GPU_COHERENCE_SELFTEST
        if (batch_reads_dst(b)) s_selftest_record_commands.dst_read_draws++;
        if (rmw) s_selftest_rmw_pass_draws++;
        {
            VkImageLayout *src_layout = NULL;
            if (batch_source_image(t, b, twin, &src_layout) && *src_layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
                s_selftest_src_unreadable_draws++;
        }
#endif
    }
    vkCmdEndRenderPass(s_cmd);
#ifdef SR_GPU_COHERENCE_SELFTEST
    s_selftest_rmw_pass_draws = -1;
#endif
    if (twin && !rmw) t->tlayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
}

/* Record batches [b0, b1) as one render op into `t`. Leaves the color image SHADER_READ_ONLY. */
static int submit_range(Target *t, const Batch *arr, uint32_t b0, uint32_t b1, int rmw_op) {
    /* Captured vertices and T&L references are two arrays; batches of each kind are in
     * order within it. */
    uint32_t v0 = UINT32_MAX, v1 = 0, tv0 = UINT32_MAX, tv1 = 0;
    for (uint32_t i = b0; i < b1; i++) {
        const Batch *b = &arr[i];
        uint32_t *lo = b->key.tnl ? &tv0 : &v0, *hi = b->key.tnl ? &tv1 : &v1;
        if (b->first < *lo) *lo = b->first;
        if (b->first + b->count > *hi) *hi = b->first + b->count;
    }
    if (v0 == UINT32_MAX) v0 = v1 = 0;
    if (tv0 == UINT32_MAX) tv0 = tv1 = 0;
    const uint32_t nverts = v1 - v0, ntverts = tv1 - tv0;
    uint32_t l0 = UINT32_MAX, l1 = 0, set0 = UINT32_MAX, set1 = 0;   /* light for every pixel: corners and records */
    for (uint32_t i = b0; s_nlight && i < b1; i++) {
        const Batch *b = &arr[i];
        if (!b->key.light) continue;
        if (b->light_first < l0) l0 = b->light_first;
        if (b->light_first + b->count > l1) l1 = b->light_first + b->count;
        for (uint32_t v = b->light_first; v < b->light_first + b->count; v += 3u) {
            const uint32_t set = s_light_vcpu[v].lamps;
            if (set == LIGHT_NONE) continue;
            if (set < set0) set0 = set;
            if (set >= set1) set1 = set + 1u;
        }
    }
    if (l0 == UINT32_MAX) l0 = l1 = 0;
    if (set0 == UINT32_MAX) set0 = set1 = 0;
    /* The parameter records the range's references name: those of the PRIMs it holds. */
    uint32_t p0 = UINT32_MAX, p1 = 0;
    for (uint32_t i = 0; ntverts && i < s_ntnlp; i++) {
        if (s_tnl_box[i].end <= tv0 || s_tnl_box[i].first >= tv1) continue;
        if (i < p0) p0 = i;
        p1 = i + 1u;
    }
    if (p0 == UINT32_MAX) p0 = p1 = 0;
    /* With s_tvcpu the twin's vertices follow the authentic ones in the ring, in the same order. */
    const uint32_t nstaged = s_tvcpu ? 2u * nverts : nverts;
    if (!cmd_batch_begin_tnl(nstaged, ntverts, p1, l1 - l0, set1)) return 0;
    uint32_t vertex_base = s_cmd_slot->vused;
    uint32_t tvertex_base = s_cmd_slot->tused;
    /* Records go where their staged index plus a non-negative delta lands, and the delta is
     * the draws' firstInstance, which psp_tnl.vert adds to each reference's index. */
    uint32_t param_base = s_cmd_slot->pused > p0 ? s_cmd_slot->pused : p0;
    const uint32_t light_base = s_cmd_slot->lused, set_base = s_cmd_slot->lsused > set0 ? s_cmd_slot->lsused : set0;
    uint64_t memcpy_started = cpu_profile_now();
    if (l1 > l0) {
        memcpy(s_cmd_slot->lmap + light_base, s_light_vcpu + l0, (size_t)(l1 - l0) * sizeof(GpuLightVert));
        memcpy(s_cmd_slot->lsmap + set_base, s_light_scpu + set0, (size_t)(set1 - set0) * sizeof(GePixelLight));
    }
    for (int copy = 0; copy < (s_tvcpu ? 2 : 1); copy++) {
        const GpuVert *src = copy ? s_tvcpu : s_vcpu;
        GpuVert *base = s_cmd_slot->vmap + vertex_base + (copy ? nverts : 0u);
        memcpy(base, src + v0, (size_t)nverts * sizeof(GpuVert));
        /* A write-once stencil batch (Batch.once) reads one snapshot, and Vulkan keeps the last
         * fragment at a pixel where ge.c keeps the first one that passes: its triangles go into the
         * ring last to first, each with its own vertex order (winding and the flat colour stay). The
         * host twin's pass draws the same ring (or its own copy, staged alike). An interlock op
         * (rmw_op) orders the fragments itself and keeps the staged order. */
#if SR_GPU_STENCIL_ONCE_MUTANT != 1
        for (uint32_t i = b0; i < b1 && !rmw_op; i++) {
            const Batch *b = &arr[i];
            if (!b->once || b->key.tnl) continue;
            const uint32_t ntri = b->count / 3u;
            GpuVert *dst = base + (b->first - v0);
            for (uint32_t tri = 0; tri < ntri; tri++)
                memcpy(dst + (size_t)3u * tri, src + b->first + (size_t)3u * (ntri - 1u - tri), 3u * sizeof(GpuVert));
            if (copy) continue;
            for (uint32_t tri = 0; b->key.light && tri < ntri; tri++)
                memcpy(s_cmd_slot->lmap + light_base + (b->light_first - l0) + (size_t)3u * tri,
                       s_light_vcpu + b->light_first + (size_t)3u * (ntri - 1u - tri), 3u * sizeof(GpuLightVert));
            s_cnt_once_batches++;
            s_cnt_once_tris += ntri;
        }
#endif
    }
    if (ntverts) {
        memcpy(s_cmd_slot->tmap + tvertex_base, s_tnl_vcpu + tv0, (size_t)ntverts * sizeof(GeTnlVtx));
        memcpy(s_cmd_slot->pmap + param_base, s_tnl_pcpu + p0, (size_t)(p1 - p0) * sizeof(GeTnlParams));
    }
    if (s_cpu_profile) {
        cpu_profile_add(GEGPU_CPU_MEMCPY, memcpy_started);
        s_cpu_profile_stats.memcpy_bytes += (uint64_t)nstaged * sizeof(GpuVert);
    }

    uint64_t command_started = cpu_profile_now();
    uint64_t nested_before = 0;
    if (s_cpu_profile)
        nested_before = s_cpu_profile_stats.phase[GEGPU_CPU_PIPELINE_LOOKUP].ns +
                        s_cpu_profile_stats.phase[GEGPU_CPU_PIPELINE_CREATE].ns +
                        s_cpu_profile_stats.phase[GEGPU_CPU_BIND_RECORD].ns;

    VkDeviceSize vertex_offset = (VkDeviceSize)vertex_base * sizeof(GpuVert);
    VkDeviceSize tvertex_offset = (VkDeviceSize)tvertex_base * sizeof(GeTnlVtx);
    VkDeviceSize twin_vertex_offset = s_tvcpu ? (VkDeviceSize)(vertex_base + nverts) * sizeof(GpuVert)
                                              : vertex_offset;
    RangeRec rr = { arr, b0, b1, v0, tv0, p0, param_base, ntverts, vertex_offset, tvertex_offset,
                    twin_vertex_offset, l0, set_base - set0, (VkDeviceSize)light_base * sizeof(GpuLightVert), rmw_op, 0, 0 };
    /* The host twin's pass draws on the twin's copy of what this op starts from: a twin that
     * is behind (some write did not reach it) is first re-seeded from the authentic image. */
    int twin_pass = s_twin && t->tfb && t->dep && t->dep->timg;
    /* The twin's pass of an interlock op needs the twin's own interlock objects, which a twin has
     * wherever its image does (twin_target_make, target_acquire). A twin without them would fall
     * behind here and be re-seeded; it is never drawn from the twin snapshot, which an interlock
     * op does not refresh. */
#if SR_GPU_DSTREAD_MUTANT != 9
    if (rmw_op && (!t->trmw_set || !t->tfb_rmw)) twin_pass = 0;
#endif
    if (twin_pass && t->tgen != t->wgen) twin_seed_target(t, 0);
    if (twin_pass && t->dep->tgen != t->dep->wgen) twin_seed_depth(t->dep, 0);
    record_range(t, &rr, 0);
#ifdef SR_TWIN_SELFTEST_SKIP_SITE_RENDER
    twin_pass = 0;
#else
    /* The host twin's pass: the same batches, vertices and order, into the twin (s_twin). */
    if (twin_pass) {
        record_range(t, &rr, 1);
        s_cnt_twin_ops++;
        if (rmw_op) s_cnt_twin_rmw_ops++;
    }
    /* A widescreen wing canvas (WingEnt: never in s_tgts, its depth never in s_deps) has no twin,
     * by design: the presenter shows it as it is, so its writes leave no twin behind. */
    if (target_in_slots(t)) {
        twin_note_write(&t->wgen, &t->tgen, twin_pass, "a render op without its twin pass");
        if (t->dep) twin_note_write(&t->dep->wgen, &t->dep->tgen, twin_pass, "a render op without its twin pass");
    }
#endif
    if (s_cpu_profile) {
        uint64_t total = SDL_GetTicksNS() - command_started;
        uint64_t nested_after = s_cpu_profile_stats.phase[GEGPU_CPU_PIPELINE_LOOKUP].ns +
                                s_cpu_profile_stats.phase[GEGPU_CPU_PIPELINE_CREATE].ns +
                                s_cpu_profile_stats.phase[GEGPU_CPU_BIND_RECORD].ns;
        uint64_t nested = nested_after - nested_before;
        s_cpu_profile_stats.phase[GEGPU_CPU_COMMAND_RECORD].calls++;
        if (s_cpu_profile_hook_depth > 0)
            s_cpu_profile_stats.hook_phase[GEGPU_CPU_COMMAND_RECORD].calls++;
        cpu_profile_add_elapsed(GEGPU_CPU_COMMAND_RECORD, total > nested ? total - nested : 0);
    }
    /* render pass final layouts (see init): color -> SHADER_READ_ONLY, depth stays */
    t->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    s_replay_stats.batches += b1 - b0;
    s_replay_stats.draws += b1 - b0;
    s_cmd_slot->vused += nstaged;
    s_cmd_slot->tused += ntverts;
    if (ntverts) s_cmd_slot->pused = param_base + (p1 - p0);
    s_cmd_slot->lused += l1 - l0;
    if (set1 > set0) s_cmd_slot->lsused = set_base + (set1 - set0);
    int ok = cmd_batch_record(SR_PERF_GE_RENDER_BATCH);
    t->gpu_valid = 1;
    t->render_gen++; t->cseq = ++s_write_seq;
    /* Only a batch that writes depth (a depth test with writes on, or a clear that fills depth)
     * makes the depth surface newer than guest VRAM, in the rows it can draw. A title that writes no depth may leave zbp on
     * a colour buffer, and writing the untouched surface back would overwrite those pixels. */
    int zwrite = 0;
    SnapRect zrect = k_snap_rect_empty;
    for (uint32_t i = b0; t->dep && i < b1; i++) {
        if (!arr[i].key.zwrite || arr[i].key.zfunc == VK_COMPARE_OP_NEVER) continue;
        zwrite = 1;
        if (!batch_moves_depth(&arr[i])) continue;
        const SnapRect box = batches_drawn_rect(arr, i, i + 1u, NULL);
        snap_rect_union(&zrect, &box);
    }
    if (zwrite) {
        t->dep->hud_zgen++;
        t->dep->zseq = t->cseq;
        depth_note_drawn(t->dep, &zrect);
    }
    sr_vram_mark_renderer_pending();
    s_cnt_submit++;
    if (s_stats) {
        s_cnt_batches += b1 - b0;
        s_cnt_verts += nverts;
    }
    for (uint32_t i = b0; i < b1; i++) {
        if (batch_reads_dst(&arr[i]) && sr_perf_enabled)
            sr_perf_ge_event(SR_PERF_GE_SHBLEND_BATCH, 1);
    }
    if (s_log)
        fprintf(stderr, "GEGPU submit #%lu batches=%u verts=%u tgt=0x%08x/%u fmt=%u\n",
                s_cnt_submit, b1 - b0, nverts, t->fba, t->stride, t->fmt);
    /* NOTE: prior revisions wrote MEM[0x331b80]=1 here to fake the GE
     * list-end interrupt and shared a state with mn_replay or sched.c to
     * drive the engine frame-counter. That was a side-effect of a missing
     * GE list-complete-callback path in the recomp; solving it there is
     * the proper fix, so we no longer poke the flag from submit_pending.
     * The engine's is-frame-ready latch (0x331b80) must now be flipped
     * by the recomp's list-complete CB walk (ge.c::GE_FINISH_CB -> func 0x599c).
     * Until that lands, the worker's inner spin on the counter stays --
     * intended, so the next debug session sees the real gap instead of a
     * worked-around symptom. */
    return ok;
}

/* Remember the box `drew` of depth just drawn into `d` (its zseq). A full list gives up its oldest box. */
static void depth_note_box(DepthEnt *d, const SnapRect *drew) {
    int at = 0;
    if (snap_rect_empty(drew)) return;
    for (int i = 1; i < DEPTH_BOXES; i++)
        if (d->last[i].seq < d->last[at].seq) at = i;
    if (d->last[at].seq > d->last_lost) d->last_lost = d->last[at].seq;
    d->last[at].box = *drew;
    d->last[at].seq = d->zseq;
}

/* Note what the batches arr[i, j) drew into `t`: the boxes the list claimed (target_claim_batches),
 * which hold t's earlier ones, or one box when it claimed none; and the box of their depth into its
 * depth buffer. */
static void target_note_batches(Target *t, const Batch *arr, uint32_t i, uint32_t j, const DrawBoxes *claimed) {
    SnapRect depth;
    const SnapRect r = batches_drawn_rect(arr, i, j, &depth);
    if (t->dep) {
        snap_rect_union(&t->dep->drew, &depth);
        depth_note_box(t->dep, &depth);
    }
    if (!claimed->n) { target_note_drawn(t, r.x0, r.y0, r.x1, r.y1); return; }
    t->drawn.n = 0;
    for (int k = 0; k < claimed->n; k++) {
        const SnapRect *b = &claimed->box[k];
        target_note_drawn(t, b->x0, b->y0, b->x1, b->y1);
    }
    t->drawn = *claimed;
}

/* Render all pending batches into s_cur, as render ops split only where a shader-blend batch
 * needs a fresh destination snapshot (snapshot_stale_for). The copy is recorded between the
 * batches before that batch and the batch itself, which is what a copy taken when its state was
 * built held; every other shader-blend batch reads the snapshot unchanged, because nothing drawn
 * since its copy touches the pixels it reads. Leaves the color image SHADER_READ_ONLY. */
static int submit_list_ops(Target *t, const Batch *arr, uint32_t n) {
    DrawBoxes claimed;
    if (!depth_finish_under_target(t) || !target_claim_batches(t, arr, n, &claimed)) return 0;
    if (n && op_rmw(t, arr, n)) {
        /* An interlock op (#2109): the whole list in one recording, no snapshot copy. */
        SnapRect drawn = batch_rect(&arr[0]);
        for (uint32_t j = 1; j < n; j++) {
            SnapRect box = batch_rect(&arr[j]);
            snap_rect_union(&drawn, &box);
        }
        const int tracked = s_snap_src == t && s_snap_tracked && s_snap_dirty_gen == t->render_gen;
        int ok = submit_range(t, arr, 0, n, 1);
        target_note_batches(t, arr, 0, n, &claimed);
        if (ok && tracked) {
            snap_rect_union(&s_snap_dirty, &drawn);
            s_snap_dirty_gen = t->render_gen;
            s_snap_srcgen = snap_rect_empty(&s_snap_dirty) ? t->render_gen : 0;
        }
        if (ok) s_cnt_rmw_ops++;
        return ok;
    }
    for (uint32_t j = 0; j < n; j++) {
        /* interlock_orders promised this batch an interlock op, and submit_list keeps the promise. */
        static int said;
        if (!arr[j].ordered || said) continue;
        said = 1;
        fprintf(stderr, "gegpu: a batch built for the interlock is drawn from the destination snapshot; its "
                "overlapping primitives miss each other's pixels\n");
    }
    int ok = 1;
    uint32_t i = 0;
    while (ok && i < n) {
        SnapRect box = batch_rect(&arr[i]);
        if (batch_reads_dst(&arr[i])) {
            if (snapshot_stale_for(t, &box, &k_snap_rect_empty)) {
                if (!snapshot_copy_op(t)) { ok = 0; break; }
            } else if (sr_perf_enabled) {
                sr_perf_ge_event(SR_PERF_GE_SNAPSHOT_CACHE_HIT, 1);
            }
        }
        SnapRect drawn = box;
        uint32_t j = i + 1u;
        for (; j < n; j++) {
            box = batch_rect(&arr[j]);
            /* A later batch of a set of stencil passes reads the snapshot the batch before it read:
             * the set's batches draw disjoint pixels, each chosen from the stencil and depth that
             * were there before the set (append_stencil_passes). */
            if (batch_reads_dst(&arr[j]) && arr[j].mp != 2u) {
                if (snapshot_stale_for(t, &box, &drawn)) break;
                if (sr_perf_enabled) sr_perf_ge_event(SR_PERF_GE_SNAPSHOT_CACHE_HIT, 1);
            }
            snap_rect_union(&drawn, &box);
        }
        const int tracked = s_snap_src == t && s_snap_tracked && s_snap_dirty_gen == t->render_gen;
        ok = submit_range(t, arr, i, j, 0);
        target_note_batches(t, arr, i, j, &claimed);
        if (ok && tracked) {
            /* Outside what this op drew, the snapshot still holds the target. */
            snap_rect_union(&s_snap_dirty, &drawn);
            s_snap_dirty_gen = t->render_gen;
            s_snap_srcgen = snap_rect_empty(&s_snap_dirty) ? t->render_gen : 0;
        }
        i = j;
    }
    return ok;
}

/* Does batch `b` keep a whole list off the interlock (op_rmw)? */
static int batch_refuses_rmw(const Batch *b) {
    return batch_reads_dst(b) && rmw_refuses(b);
}

/* Render all pending batches into s_cur (submit_list_ops). A batch whose primitives share it
 * because the interlock orders its fragments (Batch.ordered) must take the interlock, so a list
 * that holds one and a batch rmw_refuses names is recorded as runs: each run of batches the
 * interlock accepts is one op, and each run of batches it refuses keeps the snapshot path. The
 * runs are recorded in list order, and each op leaves the snapshot's dirty box as one op of the
 * whole list does, so the result is the list's. */
static int submit_list(Target *t, const Batch *arr, uint32_t n) {
    int ordered = 0;
    for (uint32_t i = 0; i < n && !ordered; i++) ordered = arr[i].ordered;
    if (!ordered || op_rmw(t, arr, n)) return submit_list_ops(t, arr, n);
    int ok = 1;
    for (uint32_t i = 0; ok && i < n;) {
        const int refuses = batch_refuses_rmw(&arr[i]);
        uint32_t j = i + 1u;
        while (j < n && batch_refuses_rmw(&arr[j]) == refuses) j++;
        ok = submit_list_ops(t, arr + i, j - i);
        i = j;
    }
    return ok;
}

/* The wing batches, each run of one canvas submitted like a target's own (snapshots for
 * destination reads included: the snapshot then holds the canvas, and s_snap_src says so). */
static int submit_wings(void) {
    int ok = 1;
    uint32_t i = 0;
    while (ok && i < s_nwbatch) {
        uint32_t j = i + 1u;
        while (j < s_nwbatch && s_wbatch_w[j] == s_wbatch_w[i]) j++;
        ok = submit_list(&s_wbatch_w[i]->t, s_wbatch + i, j - i);
        i = j;
    }
    s_nwbatch = 0;
    return ok;
}

static int submit_pending(void) {
    if (__builtin_expect(s_nwbatch != 0, 0)) {
        int ok = 1;
        if (s_nbatch && s_cur) ok = submit_list(s_cur, s_batch, s_nbatch);
        if (!submit_wings()) ok = 0;
        if (!s_nbatch || s_cur) batches_reset();
        return ok;
    }
    if (!s_nbatch || !s_cur) { if (s_nbatch == 0) batches_reset(); return 1; }
    int ok = submit_list(s_cur, s_batch, s_nbatch);
    batches_reset();
    return ok;
}

/* The depth readbacks by cause (#3322), written to `buf`. Returns 0, `buf` empty, when there were none. */
static int depth_readbacks_line(char *buf, size_t cap) {
    static const char *const k_name[DEPTH_RB_CAUSES] = { "cpu-load", "cpu-store", "ge-read", "ge-write",
                                                         "evict", "flush", "rest", "fallback" };
    unsigned long total = 0;
    buf[0] = '\0';
    for (int c = 0; c < DEPTH_RB_CAUSES; c++) total += s_cnt_depth_rb[c];
    if (!total) return 0;
    int n = snprintf(buf, cap, "GEGPU depth readbacks: total=%lu bytes=%llu depth_draws=%lu", total,
                     s_cnt_depth_rb_bytes, s_cnt_depth_draws);
    for (int c = 0; c < DEPTH_RB_CAUSES && n > 0 && (size_t)n < cap; c++) {
        n += snprintf(buf + n, cap - (size_t)n, " %s=%lu", k_name[c], s_cnt_depth_rb[c]);
        if (c < DEPTH_RB_ACCESSES && s_cnt_depth_rb[c] && (size_t)n < cap)
            n += snprintf(buf + n, cap - (size_t)n, "[to4=%lu to64=%lu to1024=%lu more=%lu]", s_cnt_depth_rb_size[c][0],
                          s_cnt_depth_rb_size[c][1], s_cnt_depth_rb_size[c][2], s_cnt_depth_rb_size[c][3]);
    }
    return 1;
}

static unsigned long long s_cnt_tex_compared;
static uint64_t xs_now(void);

static void stats_emit(int final) {
    static unsigned long last_ms = 0;
    if (!s_stats) return;
    unsigned long now = (unsigned long)(clock() * 1000ull / CLOCKS_PER_SEC);
    if (!final && now - last_ms < 5000) return;
    last_ms = now;
    fprintf(stderr, "GEGPU stats: submits=%lu batches=%llu verts=%llu avg_batches=%.2f "
            "tris=%lu spr=%lu lines=%lu points=%lu point_splits=%llu nonfinite=%lu tnl[prims=%lu tris=%lu] rtt=%lu rtt_span=%lu span_image=%lu/%lu snap=%lu "
            "present[gpu=%lu cpu=%lu] upload=%lu readback=%lu texup=%lu dirty=%lu xferblit=%lu "
            "targets[made=%lu rekeyed=%lu evicted=%lu] pipes=%d texs=%d "
            "shadow[invalidations=%llu checks=%llu hits=%llu misses=%llu bytes=%llu avoided=%llu required=%llu] "
            "movie[tex=%lu present_tex=%lu present_target=%lu present_ge_held=%lu dropped=%llu] final=%d\n",
            s_cnt_submit, (unsigned long long)s_cnt_batches, (unsigned long long)s_cnt_verts,
            s_cnt_submit ? (double)s_cnt_batches / (double)s_cnt_submit : 0.0,
            s_cnt_tri, s_cnt_spr, s_cnt_line, s_cnt_point, s_cnt_point_splits, s_cnt_nonfinite, s_cnt_tnl_prims, s_cnt_tnl_tris,
            s_cnt_rtt, s_cnt_rtt_span, s_cnt_span_bind, s_cnt_span_copy, s_cnt_snap,
            s_cnt_present_gpu, s_cnt_present_cpu, s_cnt_upload, s_cnt_readback, s_cnt_texup,
            s_cnt_dirty, s_cnt_xferblit, s_cnt_target_made, s_cnt_target_rekeyed,
            s_cnt_target_evicted, s_pipe_n, s_tex_n,
            (unsigned long long)s_cnt_tex_invalidations,
            (unsigned long long)s_cnt_shadow_checks, (unsigned long long)s_cnt_shadow_hits,
            (unsigned long long)s_cnt_shadow_misses, (unsigned long long)s_cnt_shadow_bytes,
            (unsigned long long)s_cnt_shadow_avoided, (unsigned long long)s_cnt_shadow_required,
            s_cnt_movie_tex, s_cnt_movie_present_tex, s_cnt_movie_present_target, s_cnt_movie_present_ge,
            (unsigned long long)sr_movie_dropped(), final);
    fprintf(stderr, "GEGPU stores: scan_skipped[clean=%llu quiet=%llu] direct_words[clean=%llu quiet=%llu] final=%d\n",
            (unsigned long long)s_cnt_tex_clean_skips, (unsigned long long)s_cnt_tex_quiet_skips,
            (unsigned long long)s_cnt_word_clean, (unsigned long long)s_cnt_word_quiet, final);
    char depth[512];
    if (depth_readbacks_line(depth, sizeof depth)) fprintf(stderr, "%s final=%d\n", depth, final);
    if (s_stats_texcache) {
        GeTexcacheCounts n;
        ge_texcache_counts(&n);
        fprintf(stderr, "GEGPU texcache: frames=%llu prims=%llu held=%llu old_ram=%llu old_vram=%llu unsure=%llu texflush=%llu "
                "compared_bytes=%llu final=%d\n", (unsigned long long)xs_now(), n.prims, n.held, n.old_ram, n.old_vram, n.unsure,
                n.flushes, s_cnt_tex_compared, final);
    }
}

static void fallback_summary_rows(const char *kind, int count, const uint64_t *sw,
                                  const uint64_t *readbacks, const char *(*token)(int)) {
    uint64_t cost[GEGPU_FALLBACK_REASONS + GEGPU_CTEST_CAUSES];
    for (int i = 0; i < count; i++) cost[i] = nk_render_fallback_cost_us(sw[i], readbacks[i]);
    for (;;) {
        int top = 0;
        for (int i = 1; i < count; i++) {
            if (cost[i] > cost[top]) top = i;
        }
        if (!cost[top]) break;
        fprintf(stderr, "GEGPU_FALLBACK_SUMMARY %s=%s sw_prims=%" PRIu64
                        " readbacks=%" PRIu64 " estimated_us=%" PRIu64 "\n",
                kind, token(top), sw[top], readbacks[top], cost[top]);
        cost[top] = 0;
    }
}

/* A restart in the same process keeps the counts behind the rows; gegpu_release clears only the
 * last line's. */
static void fallback_summary(void) {
    GeGpuFallbackCounts reasons;
    GeGpuColorTestCounts causes;
    gegpu_fallback_counts(&reasons);
    gegpu_color_test_counts(&causes);
    fallback_summary_rows("reason", GEGPU_FALLBACK_REASONS, reasons.sw_prims, reasons.readbacks,
                          gegpu_fallback_token);
    fallback_summary_rows("color_test_cause", GEGPU_CTEST_CAUSES, causes.sw_prims, causes.readbacks,
                          gegpu_ctest_token);
    fprintf(stderr, "GEGPU_FALLBACK_SUMMARY refused=%lu target_failed=%lu past_vram_end=%lu\n",
            s_cnt_fallback_refused, s_cnt_target_failed, s_cnt_past_vram_end);
}

static void stats_tick(void) { stats_emit(0); }

/* The exit line of the failures each said once and then counted (tex_get's full cache,
 * target_kept_unsynced, software_fallback_refused, target_failed_fallback, an image that could not
 * be made), written to `buf`. Returns 0, `buf` empty, when none happened. gegpu_shutdown prints
 * it; gegpu_release clears the counts, so a later gegpu_init says each first one again. */
static int failures_line(char *buf, size_t cap) {
    buf[0] = '\0';
    if (!s_cnt_tex_evict_failed && !s_cnt_target_kept && !s_cnt_fallback_refused && !s_cnt_target_failed &&
        !s_cnt_past_vram_end && !s_cnt_image_failed)
        return 0;
    snprintf(buf, cap, "gegpu: failures: tex-evict=%lu target-kept=%lu fallback-refused=%lu target-failed=%lu "
             "past-vram-end=%lu image-failed=%lu\n", s_cnt_tex_evict_failed, s_cnt_target_kept,
             s_cnt_fallback_refused, s_cnt_target_failed, s_cnt_past_vram_end, s_cnt_image_failed);
    return 1;
}

/* ---- targets ----------------------------------------------------------------------------- */

/* Write the target's GPU contents back to guest VRAM (eviction, CLUT-from-VRAM). */
static int target_sync_cpu_writes(Target *t);

static int target_readback(Target *t) {
    if (!t->gpu_valid) return 1;
    if (!target_sync_cpu_writes(t)) return 0;
    if (!t->gpu_valid) return 1;
    /* The pending batch holds the pixels we are about to materialize. Treat a failed
     * submit as a hard readback failure instead of blessing the previous generation. */
    if (t == s_cur && s_nbatch && !submit_pending()) {
        fprintf(stderr, "gegpu: target readback abandoned: pending batch did not submit\n");
        return 0;
    }
    readback_poll();
    if (t->clean_gen == t->render_gen) return 1;   /* VRAM already current */
    if (t->draw_y0 >= t->draw_y1) {
        target_note_clean(t);                      /* nothing it drew reached a row */
        return 1;
    }
    /* A presentation copy of this exact generation may already be in flight.  Waiting
     * for that target-local fence avoids issuing a duplicate copy. */
    for (int i = 0; i < READBACK_FRAMES; i++) {
        ReadbackSlot *r = &s_readback[i];
        if (r->pending && r->image == t->img && r->gen == t->render_gen) {
            if (readback_finish(r, 1, 1) < 0) return 0;
            if (t->clean_gen == t->render_gen) return 1;
        }
    }
    if (!cmd_begin()) return 0;
    to_layout(s_cmd, t->img, VK_IMAGE_ASPECT_COLOR_BIT, &t->layout,
              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    cmd_copy_readback(s_cmd, t->img, VK_IMAGE_ASPECT_COLOR_BIT, s_xfer, 4u);
    if (!cmd_submit_wait(SR_PERF_GE_TARGET_READBACK_TRANSITION)) return 0;
    if (!target_write_boxes(t, (const uint32_t *)s_xfer_map)) return 0;
    const int reached = target_write_back_reaches_others(t);
    target_note_clean(t);
    if (sr_perf_enabled) sr_perf_vulkan_readback((uint32_t)readback_bytes(4u));
    s_cnt_readback++;
    return reached;
}

/* Write back what `t` holds of the VRAM-offset span [off, off + bytes), which is nothing unless
 * the GPU drew a pixel whose bytes the span holds. */
static int target_readback_span(Target *t, uint32_t off, uint32_t bytes) {
    if (t == s_cur && s_nbatch) {
        const SnapRect q = pending_box();
        if (target_box_hit(t, q.x0, q.y0, q.x1, q.y1, off, (uint64_t)off + bytes) &&
            !submit_pending()) return 0;
    }
    if (!target_drawn_hit(t, off, (uint64_t)off + bytes)) return 1;
    return target_readback(t);
}

/* Queue the image transition and optional guest-VRAM copy needed by presentation.
 * Nothing waits here: sdl3vk submits the blit to the same queue, so queue order makes
 * TRANSFER_SRC visible before it is consumed. */
static int target_prepare_present(Target *t) {
    if (!t || !t->gpu_valid) return 0;
    if (t == s_cur && s_nbatch && !submit_pending()) return 0;
    /* The presenter shows the twin (s_twin) when it is in step with the image: ready it for the
     * blit on the GE chain, which the flush below submits ahead of the presenter's own work. A
     * twin that is behind is re-seeded here, and this present shows the authentic image. */
    t->tshow = 0;
    if (s_twin && t->timg && !s_twin_authentic_shown) {
        int in_step = t->tgen == t->wgen;
        /* With supersampling every present of the twin resolves it again: the resolve image is
         * what the presenter shows. */
        if (!in_step || t->tlayout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL || s_ssaa > 1) {
            if (!cmd_batch_begin(0)) return 0;
            if (in_step) {
                to_layout(s_cmd, t->timg, VK_IMAGE_ASPECT_COLOR_BIT, &t->tlayout,
                          VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                if (s_ssaa > 1) ssaa_resolve(t);
            } else {
                (void)twin_seed_target(t, 0);
                s_cnt_twin_present_auth++;
            }
            if (!cmd_batch_record(SR_PERF_GE_TARGET_READBACK_TRANSITION)) return 0;
        }
        t->tshow = in_step;
    }
    /* Presentation/readback command buffers are submitted outside the GE slot ring.
     * Close the GE chain first so their same-queue order reflects program order. */
    if (!cmd_batch_flush()) return 0;
    readback_poll();

    int copy = t->clean_gen != t->render_gen;
    if (t->layout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL && !copy) return 1;
    if (copy) {
        for (int i = 0; i < READBACK_FRAMES; i++) {
            ReadbackSlot *r = &s_readback[i];
            if (r->pending && r->image == t->img && r->gen == t->render_gen &&
                t->layout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL)
                return 1;
        }
    }

    ReadbackSlot *r = readback_acquire();
    if (sdl3vk_device_lost()) return 0;
    if (!r) {
        /* The ring being full is exceptional.  Preserve correctness with a scoped
         * target readback/transition instead of a device-wide drain. */
        if (copy) return target_readback(t);
        if (!cmd_begin()) return 0;
        to_layout(s_cmd, t->img, VK_IMAGE_ASPECT_COLOR_BIT, &t->layout,
                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        return cmd_submit_wait(SR_PERF_GE_TARGET_READBACK_TRANSITION);
    }

    VkImageLayout old_layout = t->layout;
    if (vkResetCommandBuffer(r->cmd, 0) != VK_SUCCESS) return 0;
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(r->cmd, &bi) != VK_SUCCESS) return 0;
    to_layout(r->cmd, t->img, VK_IMAGE_ASPECT_COLOR_BIT, &t->layout,
              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    if (copy) cmd_copy_readback(r->cmd, t->img, VK_IMAGE_ASPECT_COLOR_BIT, r->buf, 4u);
    if (vkEndCommandBuffer(r->cmd) != VK_SUCCESS ||
        vkResetFences(s_dev, 1, &r->fence) != VK_SUCCESS) {
        t->layout = old_layout;
        return 0;
    }
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.commandBufferCount = 1; si.pCommandBuffers = &r->cmd;
    uint64_t submit_started = SDL_GetTicksNS();
    uint64_t perf_submit_started = sr_perf_now_ns();
    sdl3vk_note_gpu_work("the shown picture's readback", 1u);
    if (ge_vk_failed(GE_VK(LOSE_PRESENT_SUBMIT, vkQueueSubmit(s_queue, 1, &si, r->fence)),
                     "the shown picture's vkQueueSubmit")) {
        t->layout = old_layout;
        return 0;
    }
    if (perf_submit_started) sr_perf_vulkan_submit(perf_submit_started);
    replay_note_submit(SR_PERF_GE_TARGET_READBACK_TRANSITION,
                       SDL_GetTicksNS() - submit_started);
    if (sr_perf_enabled) sr_perf_ge_submit(SR_PERF_GE_TARGET_READBACK_TRANSITION);
    r->target = t;
    r->image = t->img;
    r->gen = t->render_gen;
    r->fba = t->fba; r->stride = t->stride; r->fmt = t->fmt;
    r->commit = copy;
    r->pending = 1;
    return 1;
}

/* Fill the target's color image from guest VRAM (creation / CPU-dirty reacquire).
 * At scale > 1 each guest pixel is replicated into its scale x scale device cell. */
static int target_upload(Target *t) {
    GeGpuFbDescriptor desc = target_descriptor(t->fba, t->stride, t->fmt);
    GeGpuFbSpan guest_span;
    const char *why = NULL;
    if (!gegpu_validate_guest_fb_descriptor(&desc, &guest_span, &why)) {
        fprintf(stderr, "target_upload: invalid target fba=0x%08x stride=%u fmt=%u: %s\n",
                t->fba, t->stride, t->fmt, why ? why : "invalid descriptor");
        return 0;
    }
    uint32_t base = guest_span.base;
    if (!sr_guest_span_readable_current(base, guest_span.total_bytes)) return 0;
    /* CPU VRAM is authoritative on this path.  Never let an older asynchronous copy
     * overwrite it after the upload has begun. */
    readback_discard_target(t);
    VkDeviceSize upload_bytes = (VkDeviceSize)SCL_W * SCL_H * 4u;
    UploadReservation upload;
    if (!upload_reserve(upload_bytes, &upload)) return 0;
    uint32_t *row = s_pxscratch;               /* one guest row of decode scratch */
    uint32_t *dst = (uint32_t *)upload.map;
    uint32_t drow = SCL_W;
    const uint32_t cols = desc.width;          /* the row's pixels the image holds */
    for (uint32_t y = 0; y < FB_H; y++) {
        if (y >= desc.height) {
            /* below the rows inside VRAM (target_rows): no guest pixel, and nothing draws there */
            memset(row, 0, FB_W * sizeof(*row));
        } else if (t->fmt == 3) {
            memcpy(row, (const uint32_t *)SR_HOST(base + y * guest_span.row_pitch), cols * 4u);
        } else {
            const uint16_t *src = (const uint16_t *)SR_HOST(
                base + y * guest_span.row_pitch);
            for (uint32_t x = 0; x < cols; x++) row[x] = fb_unpack(src[x], t->fmt);
        }
        for (uint32_t x = cols; x < FB_W; x++) row[x] = 0;
        const uint32_t *wide = row;
        if (s_scale > 1) {
            for (uint32_t x = 0; x < FB_W; x++)
                for (int i = 0; i < s_scale; i++) s_pxwide[x * s_scale + i] = row[x];
            wide = s_pxwide;
        }
        uint32_t *dl = dst + (uint32_t)(y * s_scale) * drow;
        for (int j = 0; j < s_scale; j++) memcpy(dl + (uint32_t)j * drow, wide, drow * 4);
    }
    to_layout(s_cmd, t->img, VK_IMAGE_ASPECT_COLOR_BIT, &t->layout,
              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy c = {0};
    c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    c.imageSubresource.layerCount = 1;
    c.imageExtent.width = SCL_W; c.imageExtent.height = SCL_H; c.imageExtent.depth = 1;
    c.bufferOffset = upload.offset;
    vkCmdCopyBufferToImage(s_cmd, upload.buffer, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    to_layout(s_cmd, t->img, VK_IMAGE_ASPECT_COLOR_BIT, &t->layout,
              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    /* The whole image now holds guest VRAM: so does the twin, replicated. */
#ifndef SR_TWIN_SELFTEST_SKIP_SITE_UPLOAD
    t->wgen++;
    if (!twin_seed_target(t, 1) && s_twin) s_twin_lag_cause = "an upload without a twin";
#endif
    if (!upload_finish(&upload, SR_PERF_GE_TARGET_UPLOAD)) return 0;
    t->gpu_valid = 1;
    t->cpu_n = t->held_box_n = 0;          /* the whole image now holds guest VRAM */
    t->drew = k_snap_rect_empty;
    t->render_gen++; t->cseq = ++s_write_seq;                       /* image content changed (snapshot reuse check) */
    target_note_clean(t);                  /* VRAM is the source: in sync by definition */
    s_cnt_upload++;
    return 1;
}

typedef struct DirtyEdgePixel {
    uint32_t x, y;
    uint32_t rgba;
} DirtyEdgePixel;

/* A byte-granular CPU write can cover only part of a packed framebuffer pixel. Guest
 * VRAM cannot supply the untouched bytes in that pixel when the target is GPU-newer, so
 * read back only the one or two boundary pixels. The copy is target-scoped and ordered
 * on the GE queue; ordinary pixel-aligned writes never take this wait. */
static int target_read_dirty_edges(Target *t, DirtyEdgePixel *edges, uint32_t count) {
    if (!count) return 1;
    if (!cmd_begin()) return 0;
    to_layout(s_cmd, t->img, VK_IMAGE_ASPECT_COLOR_BIT, &t->layout,
              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy copies[2] = {{0}};
    for (uint32_t i = 0; i < count; i++) {
        copies[i].bufferOffset = (VkDeviceSize)i * sizeof(uint32_t);
        copies[i].imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        copies[i].imageSubresource.layerCount = 1;
        copies[i].imageOffset.x = (int32_t)(edges[i].x * (uint32_t)s_scale);
        copies[i].imageOffset.y = (int32_t)(edges[i].y * (uint32_t)s_scale);
        copies[i].imageExtent.width = 1;
        copies[i].imageExtent.height = 1;
        copies[i].imageExtent.depth = 1;
    }
    vkCmdCopyImageToBuffer(s_cmd, t->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           s_xfer, count, copies);
    if (!cmd_submit_wait(SR_PERF_GE_TARGET_READBACK_TRANSITION)) return 0;
    for (uint32_t i = 0; i < count; i++)
        edges[i].rgba = ((const uint32_t *)s_xfer_map)[i];
    return 1;
}

static uint32_t target_dirty_edge_rgba(const DirtyEdgePixel *edges, uint32_t count,
                                       uint32_t x, uint32_t y) {
    for (uint32_t i = 0; i < count; i++)
        if (edges[i].x == x && edges[i].y == y) return edges[i].rgba;
    return 0;
}

/* The most parts of image rows one patch copies (target_patch_vram_dirty). */
#define PATCH_PARTS (2u * FB_H)

/* Patch the post-write guest bytes into an overlapping resident target. Pixels outside
 * the dirty byte span remain in the image, so GPU generation G1 survives; covered bytes
 * are decoded from guest generation G2. At scale > 1, each patched guest pixel updates
 * its complete scale x scale device cell, matching target_upload(). A plain span is one piece (its
 * pitch is its length); the pieces of a box hold whole pixels of `t`. */
static int target_patch_vram_dirty(Target *t, const BoxSpan *dirty) {
    GeGpuFbDescriptor desc = target_descriptor(t->fba, t->stride, t->fmt);
    GeGpuFbSpan guest_span;
    const char *why = NULL;
    if (!gegpu_validate_guest_fb_descriptor(&desc, &guest_span, &why)) return 0;
    uint32_t bpp = t->fmt == 3 ? 4u : 2u;
    uint64_t target0 = t->fba;
    uint64_t target1 = target0 + tgt_span_bytes(t);
    uint64_t dirty0 = dirty->lo;
    uint64_t dirty1 = dirty->hi;
    uint64_t overlap0 = dirty0 > target0 ? dirty0 : target0;
    uint64_t overlap1 = dirty1 < target1 ? dirty1 : target1;
    if (overlap0 >= overlap1) return 1;

    readback_discard_target(t);
    int was_clean = t->clean_gen == t->render_gen;
    uint32_t row_bytes = t->stride * bpp;
    /* The parts of image rows to copy. A piece adds one, and one more for each row end it runs over. */
    uint32_t part_x0[PATCH_PARTS], part_x1[PATCH_PARTS], part_y[PATCH_PARTS];
    VkDeviceSize upload_bytes = 0;
    uint32_t copy_count = 0;
    for (uint64_t piece = dirty0; piece < overlap1; piece += dirty->pitch) {
        uint64_t at = piece > overlap0 ? piece : overlap0;
        const uint64_t end = piece + dirty->width < overlap1 ? piece + dirty->width : overlap1;
        while (at < end && copy_count < PATCH_PARTS) {
            const uint64_t y = (at - target0) / row_bytes, row0 = target0 + y * row_bytes;
            const uint64_t stop = end < row0 + row_bytes ? end : row0 + row_bytes;
            const uint32_t x0 = (uint32_t)(at - row0) / bpp, x1 = ((uint32_t)(stop - row0) + bpp - 1u) / bpp;
            at = stop;
            if (x0 >= desc.width) continue;   /* a wide row's far part is in guest VRAM alone (#3287) */
            part_x0[copy_count] = x0;
            part_x1[copy_count] = x1 < desc.width ? x1 : desc.width;
            part_y[copy_count] = (uint32_t)y;
            upload_bytes += (VkDeviceSize)(part_x1[copy_count] - part_x0[copy_count]) * (uint32_t)s_scale *
                            (uint32_t)s_scale * sizeof(uint32_t);
            copy_count++;
        }
        if (at < end) return 0;   /* not reached: a box has at most FB_H pieces, over at most FB_H rows */
    }
    if (!copy_count || upload_bytes == 0) return 1;

    DirtyEdgePixel edges[2];
    uint32_t edge_count = 0;
    if (!was_clean) {
        uint64_t relative0 = overlap0 - target0;
        uint64_t relative1 = overlap1 - target0;
        if (relative0 % bpp) {
            uint64_t pixel = relative0 / bpp;
            edges[edge_count].y = (uint32_t)(pixel / t->stride);
            edges[edge_count].x = (uint32_t)(pixel % t->stride);
            if (edges[edge_count].x < desc.width) edge_count++;
        }
        if (relative1 % bpp) {
            uint64_t pixel = (relative1 - 1u) / bpp;
            uint32_t y = (uint32_t)(pixel / t->stride);
            uint32_t x = (uint32_t)(pixel % t->stride);
            if (x < desc.width && (!edge_count || edges[0].x != x || edges[0].y != y)) {
                edges[edge_count].x = x;
                edges[edge_count].y = y;
                edge_count++;
            }
        }
        if (!target_read_dirty_edges(t, edges, edge_count)) return 0;
    }

    UploadReservation upload;
    if (!upload_reserve(upload_bytes, &upload)) return 0;
    VkBufferImageCopy copies[PATCH_PARTS];
    memset(copies, 0, copy_count * sizeof(copies[0]));
    VkDeviceSize used = 0;
    uint32_t ci = 0;
    uint32_t base = guest_span.base;
    while (ci < copy_count) {
        const uint32_t y = part_y[ci], x0 = part_x0[ci], x1 = part_x1[ci];
        uint32_t scaled_width = (x1 - x0) * (uint32_t)s_scale;
        uint32_t *dst = (uint32_t *)(upload.map + used);
        uint64_t row0 = target0 + (uint64_t)y * row_bytes;
        const uint8_t *guest_row = (const uint8_t *)SR_HOST(
            base + y * guest_span.row_pitch);
        for (uint32_t x = x0; x < x1; x++) {
            uint64_t pixel0 = row0 + (uint64_t)x * bpp;
            uint64_t pixel1 = pixel0 + bpp;
            uint32_t raw;
            if (was_clean || (overlap0 <= pixel0 && pixel1 <= overlap1)) {
                raw = 0;
                memcpy(&raw, guest_row + x * bpp, bpp);
            } else {
                uint32_t rgba = target_dirty_edge_rgba(edges, edge_count, x, y);
                raw = t->fmt == 3 ? rgba : fb_pack(rgba, t->fmt);
                uint64_t byte0 = overlap0 > pixel0 ? overlap0 : pixel0;
                uint64_t byte1 = overlap1 < pixel1 ? overlap1 : pixel1;
                memcpy((uint8_t *)&raw + (size_t)(byte0 - pixel0),
                       guest_row + x * bpp + (size_t)(byte0 - pixel0),
                       (size_t)(byte1 - byte0));
            }
            uint32_t rgba = fb_unpack(raw, t->fmt);
            uint32_t dx = (x - x0) * (uint32_t)s_scale;
            for (int sx = 0; sx < s_scale; sx++) s_pxwide[dx + (uint32_t)sx] = rgba;
        }
        for (int sy = 0; sy < s_scale; sy++)
            memcpy(dst + (uint32_t)sy * scaled_width, s_pxwide,
                   (size_t)scaled_width * sizeof(uint32_t));

        copies[ci].bufferOffset = upload.offset + used;
        copies[ci].imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        copies[ci].imageSubresource.layerCount = 1;
        copies[ci].imageOffset.x = (int32_t)(x0 * (uint32_t)s_scale);
        copies[ci].imageOffset.y = (int32_t)(y * (uint32_t)s_scale);
        copies[ci].imageExtent.width = scaled_width;
        copies[ci].imageExtent.height = (uint32_t)s_scale;
        copies[ci].imageExtent.depth = 1;
        used += (VkDeviceSize)scaled_width * (uint32_t)s_scale * sizeof(uint32_t);
        ci++;
    }

    to_layout(s_cmd, t->img, VK_IMAGE_ASPECT_COLOR_BIT, &t->layout,
              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(s_cmd, upload.buffer, t->img,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, ci, copies);
    to_layout(s_cmd, t->img, VK_IMAGE_ASPECT_COLOR_BIT, &t->layout,
              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
#ifndef SR_TWIN_SELFTEST_SKIP_SITE_PATCH
    {
        /* the patched rows reach the twin, replicated */
        int mirrored = s_twin && t->timg;
        if (mirrored) {
            static VkOffset2D off[PATCH_PARTS];
            static VkExtent2D ext[PATCH_PARTS];
            for (uint32_t i = 0; i < ci; i++) {
                off[i] = (VkOffset2D){ copies[i].imageOffset.x, copies[i].imageOffset.y };
                ext[i] = (VkExtent2D){ copies[i].imageExtent.width, copies[i].imageExtent.height };
            }
            twin_blit(t->img, &t->layout, t->timg, &t->tlayout, VK_IMAGE_ASPECT_COLOR_BIT,
                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, ci, off, ext, s_ssaa);
        }
        twin_note_write(&t->wgen, &t->tgen, mirrored, "a CPU-write patch");
    }
#endif
    if (!upload_finish(&upload, SR_PERF_GE_TARGET_UPLOAD)) return 0;

    t->gpu_valid = 1;
    t->render_gen++;
    if (was_clean || (overlap0 == target0 && overlap1 == target1 && dirty->width == dirty->pitch))
        target_note_clean(t);
    s_cnt_upload++;
    s_cnt_patch++;
    return 1;
}

/* Apply the CPU writes held for `t` to its image, in guest order relative to the GE: no GE
 * operation has used the target since they were held, so the image still holds what it held
 * when each write happened, and guest VRAM holds the bytes the writes left. Batches already
 * queued for the current target were drawn before the writes, so they go first. So does depth that a
 * VRAM access left owed there (depth_finish_partial): the bytes are not the writes' without it. */
static int target_sync_cpu_writes(Target *t) {
    if (!t || (!t->cpu_n && !t->held_box_n)) return 1;
    if (!depth_finish_partial(key_addr(t->fba), (uint32_t)tgt_span_bytes(t), NULL)) {
        fprintf(stderr, "gegpu: failed to write back depth before CPU VRAM patch\n");
        t->gpu_valid = 0;
        t->cpu_n = t->held_box_n = 0;
        return 0;
    }
    if (t == s_cur && s_nbatch && !submit_pending()) {
        fprintf(stderr, "gegpu: failed to submit target before CPU VRAM patch\n");
        t->gpu_valid = 0;
        t->cpu_n = t->held_box_n = 0;
        return 0;
    }
    const int n = t->cpu_n, boxes = t->held_box_n;
    t->cpu_n = t->held_box_n = 0;
    s_replay_stats.cpu_write_syncs++;
    for (int i = 0; i < n + boxes; i++) {
        if (!t->gpu_valid) break;
        const uint32_t bytes = i < n ? t->cpu_hi[i] - t->cpu_lo[i] : 0u;
        const BoxSpan b = i < n ? (BoxSpan){ t->cpu_lo[i], t->cpu_hi[i], bytes, bytes } : t->held_box[i - n];
        if (!target_patch_vram_dirty(t, &b)) {
            fprintf(stderr, "gegpu: failed to preserve target across CPU VRAM patch\n");
            t->gpu_valid = 0;
            return 0;
        }
    }
    return 1;
}

/* Hold one CPU write [lo, hi) for `t` (VRAM offsets), merging it with every span it overlaps
 * or touches. A write needing a span beyond TARGET_CPU_SPANS applies the held ones first. */
static void target_note_cpu_write(Target *t, uint32_t lo, uint32_t hi) {
    s_replay_stats.cpu_write_notes++;
    int i = 0;
    while (i < t->cpu_n && t->cpu_hi[i] < lo) i++;
    int j = i;
    while (j < t->cpu_n && t->cpu_lo[j] <= hi) {
        if (t->cpu_lo[j] < lo) lo = t->cpu_lo[j];
        if (t->cpu_hi[j] > hi) hi = t->cpu_hi[j];
        j++;
    }
    if (j == i && t->cpu_n == TARGET_CPU_SPANS) {
        if (!target_sync_cpu_writes(t) || !t->gpu_valid) return;
        i = j = 0;
    }
    const int keep = t->cpu_n - j;
    memmove(&t->cpu_lo[i + 1], &t->cpu_lo[j], (size_t)keep * sizeof(t->cpu_lo[0]));
    memmove(&t->cpu_hi[i + 1], &t->cpu_hi[j], (size_t)keep * sizeof(t->cpu_hi[0]));
    t->cpu_lo[i] = lo;
    t->cpu_hi[i] = hi;
    t->cpu_n = i + 1 + keep;
}

/* ---- targets that share guest bytes (#3972) ------------------------------------------------
 * The rule: for any guest byte that more than one target holds, guest memory must end with the
 * bytes of the most recent draw that touched that byte. Each target's drawn boxes (Target.drawn) are
 * rectangles that may hold pixels it never drew, so no order of whole-target write-backs keeps the
 * rule. Two invariants keep it instead, whatever order the write-backs come in:
 *   1. No guest byte lies in the drawn boxes of two targets: before a target's drawn box grows over
 *      a byte another target's drawn box holds, that target is written back (target_claim_box).
 *   2. Every pixel of a target's image outside its drawn box equals guest VRAM: a write-back
 *      reaches every other target that holds its bytes, as a CPU write does
 *      (target_write_back_reaches_others).
 * So each byte has at most one target that owes it to guest VRAM, and that target's copy is the
 * newest: any other target's later draw over it would have written this one back first. */

/* Make `o` take the guest bytes `b` that a write-back of another target has just changed.
 * `now`: `o` is the current target with batches queued, which were drawn after that target's pixels
 * (invariant 1), so the bytes go into its image before they are recorded; a held CPU write would go
 * after them (target_sync_cpu_writes). Otherwise the bytes are held as a CPU write is. */
static int target_take_guest_bytes(Target *o, const BoxSpan *b, int now) {
    const uint64_t o0 = o->fba, o1 = o0 + tgt_span_bytes(o);
    if (b->hi <= o0 || b->lo >= o1) return 1;
    if (!now) {
        /* A readback of `o` in flight holds its image from before these bytes changed. */
        readback_discard_target(o);
        if (b->width == b->pitch) {
            target_note_cpu_write(o, b->lo > o0 ? b->lo : (uint32_t)o0, b->hi < o1 ? b->hi : (uint32_t)o1);
            return o->gpu_valid;
        }
        for (int i = 0; i < o->held_box_n; i++)
            if (!memcmp(&o->held_box[i], b, sizeof *b)) return 1;   /* the same box again: read when it is applied */
        if (o->held_box_n == TARGET_BOX_SPANS && (!target_sync_cpu_writes(o) || !o->gpu_valid)) return o->gpu_valid;
        o->held_box[o->held_box_n++] = *b;
        return 1;
    }
    if (target_patch_vram_dirty(o, b)) return 1;
    fprintf(stderr, "gegpu: target 0x%06x could not take another target's write-back of 0x%06x..0x%06x: "
            "it is dropped and seeded again from guest VRAM\n", o->fba, b->lo, b->hi);
    o->gpu_valid = 0;
    return 0;
}

/* The rows [lo, hi) of a written-back box, for `o`: the span as it is, or, with `apart`, only the box's
 * pieces, `row` bytes apart: `whole` bytes each, from `before` bytes ahead of it. */
static int target_take_guest_rows(Target *o, uint64_t lo, uint64_t hi, int apart, uint64_t before, uint64_t whole,
                                  uint64_t row, int now) {
    BoxSpan b = { (uint32_t)lo, (uint32_t)hi, (uint32_t)(hi - lo), (uint32_t)(hi - lo) };
    if (apart) {
        b.lo -= (uint32_t)before;
        b.hi = b.lo + (uint32_t)((hi - lo) / row * row + whole);
        b.pitch = (uint32_t)row;
        b.width = (uint32_t)whole;
    }
    return target_take_guest_bytes(o, &b, now);
}

/* Remember that a write-back of box `wrote`, of a target last drawn at write `seq`, reached `o`. A full list
 * gives up its oldest box and keeps its age alone. */
static void target_note_took(Target *o, const VramBox *wrote, uint64_t seq) {
    int at = 0;
    for (int i = 1; i < TOOK_BOXES; i++)
        if (o->took[i].seq < o->took[at].seq) at = i;
    if (o->took[at].seq > o->took_lost) o->took_lost = o->took[at].seq;
    o->took[at].box = *wrote;
    o->took[at].seq = seq;
}

/* Invariant 2 after `t` wrote `box`, one it drew, back to guest VRAM (call before
 * target_note_clean). Only the box's bytes changed: outside it, the rows a write-back writes equal
 * guest VRAM already. Each other target takes the box's rows as spans, joined where the bytes between
 * two rows hold none of its own drawn pixels, which are newer than guest VRAM. Invariant 1 keeps those
 * out of the box itself; a row of the box that does hold one is left to that target, whose own
 * write-back has the pixels (as before #3972, when no write-back reached another target). Returns 0
 * when a target could not take them (it is dropped, said by name).
 * Above 1x the bytes between two rows stay out of it (#5937): the other image may hold them in more
 * detail than guest VRAM does. The box is then one BoxSpan, whatever the two row lengths, copied in one
 * command. Where its edge cuts a pixel of the other target it takes the whole pixel: that target drew
 * none of it, or the row would be left to it. */
static int target_box_reaches_others(const Target *t, const SnapRect *box) {
    const uint64_t bpp = t->fmt == 3u ? 4u : 2u, row = (uint64_t)t->stride * bpp;
    const int width = t->stride < FB_W ? (int)t->stride : FB_W, rows = (int)tgt_rows(t);
    const int x0 = box->x0 > 0 ? box->x0 : 0, x1 = box->x1 < width ? box->x1 : width;
    const int y0 = box->y0 > 0 ? box->y0 : 0, y1 = box->y1 < rows ? box->y1 : rows;
    if (x0 >= x1 || y0 >= y1) return 1;
    const uint64_t first = t->fba + (uint64_t)y0 * row + (uint64_t)x0 * bpp;
    const uint64_t last = t->fba + (uint64_t)(y1 - 1) * row + (uint64_t)x1 * bpp;
    const VramBox wrote = { t->fba, row, bpp, x0, y0, x1, y1 };
    int ok = 1;
    for (int i = 0; i < MAX_TGT; i++) {
        Target *o = &s_tgts[i];
        if (o == t || !o->used || !o->gpu_valid) continue;
        if (last <= o->fba || first >= o->fba + tgt_span_bytes(o)) continue;
        target_note_took(o, &wrote, t->cseq);
        const int now = o == s_cur && s_nbatch;
        /* Offsets into VRAM and target bases are whole pixels of 2 or 4 bytes, so masks round them. */
        const uint64_t cut = (o->fmt == 3u ? 4u : 2u) - 1u, width_bytes = (uint64_t)(x1 - x0) * bpp;
        const uint64_t before = (first - o->fba) & cut;
        const uint64_t whole = (before + width_bytes + cut) & ~cut;
        const int apart = s_tscale > 1 && whole < row && !(row & cut);
        uint64_t lo = 0, hi = 0;
        int open = 0;
        for (int y = y0; y < y1 && o->gpu_valid; y++) {
            const uint64_t a = t->fba + (uint64_t)y * row + (uint64_t)x0 * bpp, b = a + width_bytes;
            const int left = target_drawn_hit(o, a, b);
            if (open && !left && (apart || !target_drawn_hit(o, hi, a))) { hi = b; continue; }
            if (open && !target_take_guest_rows(o, lo, hi, apart, before, whole, row, now)) ok = 0;
            open = !left;
            lo = a; hi = b;
        }
        if (open && o->gpu_valid && !target_take_guest_rows(o, lo, hi, apart, before, whole, row, now)) ok = 0;
    }
    return ok;
}

/* Invariant 2 for every box `t` drew (target_box_reaches_others). */
static int target_write_back_reaches_others(const Target *t) {
    if (!target_in_slots(t)) return 1;
    const DrawBoxes d = target_draw_boxes(t);
    int ok = 1;
    for (int i = 0; i < d.n; i++)
        if (!target_box_reaches_others(t, &d.box[i])) ok = 0;
    return ok;
}

static VramBox vram_box(uint32_t fba, uint32_t stride, uint32_t fmt, int x0, int y0, int x1, int y1) {
    const uint64_t bpp = (fmt & 3u) == 3u ? 4u : 2u;
    const int width = stride < FB_W ? (int)stride : FB_W, rows = (int)target_rows(fba, stride, fmt);
    return (VramBox){ fba, (uint64_t)stride * bpp, bpp, x0 > 0 ? x0 : 0, y0 > 0 ? y0 : 0,
                      x1 < width ? x1 : width, y1 < rows ? y1 : rows };
}

/* Whether two boxes share a byte, row by row: pictures whose rows only interleave share none. */
static int vram_boxes_meet(const VramBox *a, const VramBox *b) {
    if (b->x0 >= b->x1 || b->y0 >= b->y1) return 0;
    const uint64_t c0 = (uint64_t)b->x0 * b->bpp, c1 = (uint64_t)b->x1 * b->bpp;
    if (!vram_box_hit(a, b->fba + (uint64_t)b->y0 * b->row + c0, b->fba + (uint64_t)(b->y1 - 1) * b->row + c1))
        return 0;
    for (int y = b->y0; y < b->y1; y++) {
        const uint64_t at = b->fba + (uint64_t)y * b->row;
        if (vram_box_hit(a, at + c0, at + c1)) return 1;
    }
    return 0;
}

/* Whether the pixels [x0, x1) x [y0, y1) of `o` hold a byte of `b`. */
static int target_box_meets(const Target *o, int x0, int y0, int x1, int y1, const VramBox *b) {
    const VramBox box = target_box(o, x0, y0, x1, y1);
    return vram_boxes_meet(&box, b);
}

/* Whether the boxes that hold `o`'s drawn pixels hold a byte of `b`. */
static int target_drawn_meets(const Target *o, const VramBox *b) {
    const DrawBoxes d = target_draw_boxes(o);
    for (int i = 0; i < d.n; i++)
        if (target_box_meets(o, d.box[i].x0, d.box[i].y0, d.box[i].x1, d.box[i].y1, b)) return 1;
    return 0;
}

/* Who holds the newest pixels of box `b`? By invariant 1 a target whose drawn boxes hold a byte of it,
 * or else guest VRAM. This makes guest VRAM hold them all: each such target but `except`, the
 * picture the caller is about to use, is written back, and invariant 2 then brings its pixels to `except`
 * and to every other target. Asked before a box is drawn over (target_claim_boxes), copied from (hook_xfer)
 * or shown (gegpu_present); batches queued for the box are the caller's to submit first
 * (queued_draws_meet). Costs nothing when no other target holds a pixel of the box. Returns 0 when
 * a write-back failed. */
static int vram_box_settle(const VramBox *b, const Target *except) {
    for (int i = 0; i < MAX_TGT; i++) {
        Target *o = &s_tgts[i];
        if (o == except || !o->used || !o->gpu_valid || o->clean_gen == o->render_gen) continue;
        if (!target_drawn_meets(o, b)) continue;
        if (!target_readback(o)) {
            fprintf(stderr, "gegpu: target 0x%06x could not be written back before the picture at 0x%06llx, which "
                    "shares its bytes, was used\n", o->fba, (unsigned long long)b->fba);
            return 0;
        }
    }
    return 1;
}

/* Whether a queued batch draws a pixel of box `b`. */
static int queued_draws_meet(const VramBox *b) {
    if (!s_nbatch || !s_cur) return 0;
    const SnapRect q = pending_box();
    if (!target_box_meets(s_cur, q.x0, q.y0, q.x1, q.y1, b)) return 0;
    /* pending_box may reach a pixel past the draws: a picture beside the box is not in it. */
    const SnapRect d = batches_drawn_rect(s_batch, 0, s_nbatch, NULL);
    return target_box_meets(s_cur, d.x0, d.y0, d.x1, d.y1, b);
}

/* Whether a queued batch samples the image of a target that holds a byte of box `b`. */
static int queued_samples_meet(const VramBox *b) {
    const Target *last = NULL;
    for (uint32_t i = 0; i < s_nbatch + s_nwbatch; i++) {
        const Target *t = i < s_nbatch ? s_batch[i].tsrc : s_wbatch[i - s_nbatch].tsrc;
        if (!t || t == last) continue;
        if (target_box_meets(t, 0, 0, FB_W, (int)tgt_rows(t), b)) return 1;
        last = t;
    }
    return 0;
}

/* Invariant 1 before `t` draws into the boxes `want`, which hold its drawn ones: every other target
 * whose drawn boxes hold a byte of them is written back, and invariant 2 then puts its pixels in
 * `t`'s image ahead of the draw. The boxes, not the draw's pixels, because a write-back writes whole
 * boxes: they then hold every byte in them. Returns 0, said by name, when a write-back failed: the
 * draw is not recorded. */
static int target_claim_boxes(Target *t, const DrawBoxes *want) {
    for (int k = 0; k < want->n; k++) {
        const SnapRect *w = &want->box[k];
        const VramBox b = vram_box(t->fba, t->stride, t->fmt, w->x0, w->y0, w->x1, w->y1);
        if (vram_box_settle(&b, t)) continue;
        fprintf(stderr, "gegpu: the draw into target 0x%06x is not recorded\n", t->fba);
        return 0;
    }
    return 1;
}

/* target_claim_boxes before `t` draws the box (x0, y0)-(x1, y1). */
static int target_claim_box(Target *t, int x0, int y0, int x1, int y1) {
    if (!target_in_slots(t) || x0 >= x1 || y0 >= y1) return 1;
    const DrawBoxes want = target_boxes_with(t, (SnapRect){ x0, y0, x1, y1 });
    return target_claim_boxes(t, &want);
}

/* A batch of more vertices than this is one box: its triangles are not looked at one by one. */
#define CLAIM_BATCH_VERTS 1536u

/* target_claim_boxes for what the batches arr[0, n) can draw into `t`, when another target shares
 * bytes with it: the pixels the draws cover (verts_rect_box), a sprite or two triangles at a time, in
 * up to DRAW_BOXES boxes, so that neither the space between two draws nor the margin of batch_rect
 * writes a neighbour back in every frame (#5937). `claimed` gets those boxes, for
 * target_note_batches; none when no target shares bytes. */
static int target_claim_batches(Target *t, const Batch *arr, uint32_t n, DrawBoxes *claimed) {
    claimed->n = 0;
    if (!n || !target_in_slots(t)) return 1;
    const uint64_t t0 = t->fba, t1 = t0 + tgt_span_bytes(t);
    int shared = 0;
    for (int i = 0; i < MAX_TGT && !shared; i++) {
        const Target *o = &s_tgts[i];
        if (o == t || !o->used || !o->gpu_valid) continue;
        shared = o->fba < t1 && t0 < o->fba + tgt_span_bytes(o);
    }
    if (!shared) return 1;
    *claimed = target_draw_boxes(t);
    for (uint32_t j = 0; j < n; j++) {
        const Batch *b = &arr[j];
        const uint32_t step = b->key.tnl || b->count > CLAIM_BATCH_VERTS ? b->count : 6u;
        for (uint32_t k = 0; k < b->count; k += step) {
            const uint32_t left = b->count - k, c = left < step ? left : step;
            draw_boxes_add(claimed, b->key.tnl ? tnl_rect(b, b->first, b->count, 1)
                                               : verts_rect_box(b, b->first + k, c, 1));
        }
    }
    return target_claim_boxes(t, claimed);
}

/* ---- the host twin (see s_twin) ---------------------------------------------------------- */

static void twin_target_free(Target *t) {
    if (!t->timg && !t->tview && !t->tmem && !t->rimg && !t->rmem) return;
    (void)sdl3vk_wait_image((void *)t->timg);
    (void)sdl3vk_wait_image((void *)t->rimg);
    if (t->rimg) vkDestroyImage(s_dev, t->rimg, NULL);
    if (t->rmem) vkFreeMemory(s_dev, t->rmem, NULL);
    t->rimg = VK_NULL_HANDLE; t->rmem = VK_NULL_HANDLE;
    t->rlayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (t->tfb) vkDestroyFramebuffer(s_dev, t->tfb, NULL);
    if (t->tfb_rmw) vkDestroyFramebuffer(s_dev, t->tfb_rmw, NULL);
    if (t->trmw_set) vkFreeDescriptorSets(s_dev, s_dpool_rmw, 1, &t->trmw_set);
    for (unsigned i = 0; i < TEX_FILTER_VARIANTS; i++)
        if (t->tset[i]) vkFreeDescriptorSets(s_dev, s_dpool_twin, 1, &t->tset[i]);
    if (t->tview) vkDestroyImageView(s_dev, t->tview, NULL);
    if (t->timg) vkDestroyImage(s_dev, t->timg, NULL);
    if (t->tmem) vkFreeMemory(s_dev, t->tmem, NULL);
    t->tfb = t->tfb_rmw = VK_NULL_HANDLE;
    t->trmw_set = VK_NULL_HANDLE;
    memset(t->tset, 0, sizeof(t->tset));
    t->tview = VK_NULL_HANDLE; t->timg = VK_NULL_HANDLE; t->tmem = VK_NULL_HANDLE;
    t->tlayout = VK_IMAGE_LAYOUT_UNDEFINED;
}

static void twin_depth_free(DepthEnt *d) {
    if (d->tview) vkDestroyImageView(s_dev, d->tview, NULL);
    if (d->timg) vkDestroyImage(s_dev, d->timg, NULL);
    if (d->tmem) vkFreeMemory(s_dev, d->tmem, NULL);
    d->tview = VK_NULL_HANDLE; d->timg = VK_NULL_HANDLE; d->tmem = VK_NULL_HANDLE;
    d->tlayout = VK_IMAGE_LAYOUT_UNDEFINED;
}

/* A twin allocation failed (`what`): the twin goes off for the rest of the run. Every twin is
 * freed after the GPU is idle and the twin's resources are released, so each target shows its
 * authentic image at the user's scale, exactly as with the twin off. Reported once. */
static void twin_off_for_run(const char *what) {
    s_cnt_twin_alloc_fail++;
    if (!s_twin) return;
    fprintf(stderr, "TWIN: off for the rest of the run (%s could not be allocated): the authentic image "
            "is shown at %dx, as with the twin off\n", what, s_scale);
    if (s_ssaa > 1) {
        fprintf(stderr, "SSAA: off for the rest of the run with the twin (it renders the samples)\n");
        /* The report, stamps and pause-menu words follow: supersampling is unavailable from here. */
        ace_set_ssaa_effective(1, "the host twin, which renders its samples, was turned off for the rest of the run");
    }
    if (ace_effective()->twin) {   /* the line asked for it, or SR_GPU_TWIN_COLOR ran it (ace_set_twin_running) */
        char why[96];
        snprintf(why, sizeof(why), "%s could not be allocated", what);
        ace_feature_unavailable(ACE_FEATURE_TWIN, why);
        twin_refusal_record(NK_TWIN_REFUSAL_ALLOCATION);
    }
    int drained = cmd_drain(GEGPU_BOUNDARY_LIFETIME);
#ifdef SR_GPU_COHERENCE_SELFTEST
    if (s_twin_inject_drain_fail) drained = 0;   /* the drain ran; the selftest says it failed */
#endif
    if (!drained) {
        /* Work may still be in flight (a lost device): record no more twin passes and show no
         * twin, but free nothing here; gegpu_shutdown waits for the device before it frees the
         * twins and their pool. */
        s_twin = s_twin_color = 0;
        for (int i = 0; i < MAX_TGT; i++) s_tgts[i].tshow = 0;
        s_tsnap_src = NULL;
        return;
    }
    for (int i = 0; i < MAX_TGT; i++) { twin_target_free(&s_tgts[i]); s_tgts[i].tshow = 0; }
    for (int i = 0; i < MAX_DEP; i++) twin_depth_free(&s_deps[i]);
    s_tsnap_src = NULL;
    twin_release();
}

#ifdef SR_GPU_COHERENCE_SELFTEST
#define TWIN_INJECTED_FAIL() (s_twin_inject_fail > 0 && --s_twin_inject_fail == 0)
#else
#define TWIN_INJECTED_FAIL() 0
#endif

/* The twin of a new target: the same format at the twin's scale. Its first content comes with
 * the target's (target_upload seeds it), and until then it is behind (wgen > tgen). Where the
 * target has its storage set (the interlock path, #2109), the twin gets one too, and STORAGE_BIT
 * with it: the twin's pass of an interlock op stores into the twin. */
static int twin_target_make(Target *t) {
    t->wgen = 1; t->tgen = 0;
    if (TWIN_INJECTED_FAIL()) return 0;
    if (!make_image(TSCL_W, TSCL_H, VK_FORMAT_R8G8B8A8_UNORM,
                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                    (t->rmw_set ? VK_IMAGE_USAGE_STORAGE_BIT : 0u),
                    &t->timg, &t->tmem)) return 0;
    if (!make_view(t->timg, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, &t->tview)) return 0;
    t->tlayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (s_ssaa > 1) {
        if (!make_image(SCL_W, SCL_H, VK_FORMAT_R8G8B8A8_UNORM,
                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                        VK_IMAGE_USAGE_SAMPLED_BIT, &t->rimg, &t->rmem)) return 0;
        t->rlayout = VK_IMAGE_LAYOUT_UNDEFINED;
    }
    for (unsigned i = 0; i < TEX_FILTER_VARIANTS; i++) {
        t->tset[i] = make_descriptor(t->tview, s_smp[i], s_dpool_twin);
        if (!t->tset[i]) return 0;
    }
    if (t->rmw_set) {
        t->trmw_set = make_rmw_descriptor(t->tview);
        if (!t->trmw_set) return 0;
    }
    return 1;
}

static int twin_depth_make(DepthEnt *d) {
    d->wgen = 1; d->tgen = 0;
    if (TWIN_INJECTED_FAIL()) return 0;
    /* TRANSFER_SRC on every path, as the depth image itself has it (depth_acquire): a shader-depth
     * run copies the twin's depth out on the interlock path (zrun_copy), and on both paths the
     * coherence selftest reads it to compare the twin with its image (twin_identity_check). A copy
     * out of an image made without the usage is not valid, whatever a driver does with it (#3479). */
    if (!make_image(TSCL_W, TSCL_H, s_depth_fmt,
                    VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                    &d->timg, &d->tmem)) return 0;
    if (!make_view(d->timg, s_depth_fmt, VK_IMAGE_ASPECT_DEPTH_BIT, &d->tview)) return 0;
    d->tlayout = VK_IMAGE_LAYOUT_UNDEFINED;
    return 1;
}

/* One authentic write to an image whose twin counts are (*wgen, *tgen): the twin stays in step
 * only if the write was mirrored and it was in step before. `site` names the write for the
 * re-seed message. Every write to an authentic image calls this, twin on or off. */
static void twin_note_write(uint64_t *wgen, uint64_t *tgen, int mirrored, const char *site) {
    int in_step = *tgen == *wgen;
    (*wgen)++;
    if (mirrored && in_step) *tgen = *wgen;
    else if (s_twin) s_twin_lag_cause = site;
}

/* Blit rectangles of an authentic image (authentic device pixels) into its twin with nearest
 * filtering, so each authentic pixel becomes an exact (s_tscale / s_scale)-square of the twin.
 * Records into the open command buffer. Both images end in `rest`. */
static void twin_blit(VkImage src, VkImageLayout *src_layout, VkImage dst, VkImageLayout *dst_layout,
                      VkImageAspectFlags aspect, VkImageLayout rest, uint32_t n,
                      const VkOffset2D *off, const VkExtent2D *ext, int32_t k) {
    static VkImageBlit blits[PATCH_PARTS];
    if (n > PATCH_PARTS) n = PATCH_PARTS;
    for (uint32_t i = 0; i < n; i++) {
        VkImageBlit *b = &blits[i];
        memset(b, 0, sizeof(*b));
        b->srcSubresource.aspectMask = aspect;
        b->srcSubresource.layerCount = 1;
        b->dstSubresource = b->srcSubresource;
        b->srcOffsets[0] = (VkOffset3D){ off[i].x, off[i].y, 0 };
        b->srcOffsets[1] = (VkOffset3D){ off[i].x + (int32_t)ext[i].width,
                                         off[i].y + (int32_t)ext[i].height, 1 };
        b->dstOffsets[0] = (VkOffset3D){ off[i].x * k, off[i].y * k, 0 };
        b->dstOffsets[1] = (VkOffset3D){ (off[i].x + (int32_t)ext[i].width) * k,
                                         (off[i].y + (int32_t)ext[i].height) * k, 1 };
    }
    to_layout(s_cmd, src, aspect, src_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    to_layout(s_cmd, dst, aspect, dst_layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdBlitImage(s_cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, n, blits, VK_FILTER_NEAREST);
    to_layout(s_cmd, dst, aspect, dst_layout, rest);
    to_layout(s_cmd, src, aspect, src_layout, rest);
    s_cnt_twin_copies++;
}

/* One 2:1 step of the supersampling resolve (open command buffer): a linear blit of `src` (sw x sh)
 * into the top-left (sw / 2) x (sh / 2) of `dst`. Each destination pixel's centre falls on the
 * corner shared by its four source pixels, so linear filtering weighs them equally: a 2x2 box. */
static void ssaa_half(VkImage src, VkImageLayout *src_layout, uint32_t sw, uint32_t sh, VkImage dst,
                      VkImageLayout *dst_layout) {
    VkImageBlit b;
    memset(&b, 0, sizeof(b));
    b.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.srcSubresource.layerCount = 1;
    b.dstSubresource = b.srcSubresource;
    b.srcOffsets[1] = (VkOffset3D){ (int32_t)sw, (int32_t)sh, 1 };
    b.dstOffsets[1] = (VkOffset3D){ (int32_t)(sw / 2u), (int32_t)(sh / 2u), 1 };
    to_layout(s_cmd, src, VK_IMAGE_ASPECT_COLOR_BIT, src_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    to_layout(s_cmd, dst, VK_IMAGE_ASPECT_COLOR_BIT, dst_layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdBlitImage(s_cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   1, &b, VK_FILTER_LINEAR);
}

/* Supersampling's resolve of target `t` (open command buffer; s_ssaa > 1, the twin in step): its
 * twin, at s_ssaa times the render scale, averaged into its resolve image at the render scale by
 * 2:1 box steps (one at 2x, two through s_ssmid at 4x), so each resolved pixel is the plain mean of
 * the s_ssaa x s_ssaa samples it covers. Both end ready for the presenter's blit. */
static void ssaa_resolve(Target *t) {
    if (s_ssaa == 4) {
        ssaa_half(t->timg, &t->tlayout, TSCL_W, TSCL_H, s_ssmid, &s_ssmid_layout);
        ssaa_half(s_ssmid, &s_ssmid_layout, TSCL_W / 2u, TSCL_H / 2u, t->rimg, &t->rlayout);
        to_layout(s_cmd, s_ssmid, VK_IMAGE_ASPECT_COLOR_BIT, &s_ssmid_layout,
                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    } else {
        ssaa_half(t->timg, &t->tlayout, TSCL_W, TSCL_H, t->rimg, &t->rlayout);
    }
    to_layout(s_cmd, t->rimg, VK_IMAGE_ASPECT_COLOR_BIT, &t->rlayout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    s_cnt_ssaa_resolves++;
}

/* Re-seed the whole twin of `t` from its authentic image (open command buffer): it is then in
 * step, at native quality. `seeding` is 0 when the twin was found behind (a lag: counted and,
 * the first time, reported) and 1 for an expected whole-image write (an upload from VRAM). */
static int twin_seed_target(Target *t, int seeding) {
    if (!s_twin || !t->timg) return 0;
    VkOffset2D o = { 0, 0 };
    VkExtent2D e = { SCL_W, SCL_H };
    twin_blit(t->img, &t->layout, t->timg, &t->tlayout, VK_IMAGE_ASPECT_COLOR_BIT,
              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 1u, &o, &e, s_ssaa);
    t->tgen = t->wgen;
    t->tseed++;
    if (!seeding) {
        if (!s_cnt_twin_reseed++)
            fprintf(stderr, "gegpu: host twin of target 0x%06x was behind its image (%s): re-seeded "
                    "from it\n", t->fba, s_twin_lag_cause ? s_twin_lag_cause : "unknown write");
    }
    return 1;
}

static int twin_seed_depth(DepthEnt *d, int seeding) {
    if (!s_twin || !d->timg) return 0;
    VkOffset2D o = { 0, 0 };
    VkExtent2D e = { SCL_W, SCL_H };
    twin_blit(d->img, &d->layout, d->timg, &d->tlayout, VK_IMAGE_ASPECT_DEPTH_BIT,
              VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, 1u, &o, &e, s_ssaa);
    d->tgen = d->wgen;
    if (!seeding) {
        if (!s_cnt_twin_reseed++)
            fprintf(stderr, "gegpu: host twin of depth 0x%06x was behind its image (%s): re-seeded "
                    "from it\n", d->zba, s_twin_lag_cause ? s_twin_lag_cause : "unknown write");
    }
    return 1;
}

/* The descriptor set the twin's pass binds for batch `b`: the twin of the render target or of
 * the snapshot it samples, else the batch's own (a cached texture or white). */
static VkDescriptorSet twin_dset(const Batch *b) {
    if (b->tsnap) return s_tsnap_set[b->tvar];
    if (b->tsrc && b->tsrc->used && b->tsrc->tset[b->tvar]) return b->tsrc->tset[b->tvar];
    return b->dset;
}

/* The twin pass's push constants for batch `b`: the authentic ones with the picture options. */
static void twin_pc(const Batch *b, PushPC *out) {
    *out = b->pc;
    pc_set_scale(out, s_tscale);           /* the bits above the scale are the write mask */
    if (s_twin_color) {
        uint32_t cfg = (uint32_t)out->cfg[0];
        cfg &= ~((uint32_t)F_DITHER << 8);
#ifndef SR_TWIN_SELFTEST_NATIVE_MUTANT   /* the selftest's failing-before twin: colour snapped */
        cfg |= (uint32_t)F_FULLC << 8;
#endif
        out->cfg[0] = (int32_t)cfg;
    }
}

static void target_destroy(Target *t) {
    if (!t->used) return;
    /* Ace smooth motion's HUD boxes are per slot: a target made later in this one starts with none. */
    ace_hud_forget((int)(t - s_tgts));
    (void)cmd_drain(GEGPU_BOUNDARY_LIFETIME);
    /* Retire only submissions that actually reference this image. */
    (void)readback_wait_target(t, 0);
    (void)sdl3vk_wait_image((void *)t->img);
    twin_target_free(t);
    if (s_snap_src == t) s_snap_src = NULL;
    if (s_tsnap_src == t) s_tsnap_src = NULL;
    if (t->fb) vkDestroyFramebuffer(s_dev, t->fb, NULL);
    if (t->fb_rmw) vkDestroyFramebuffer(s_dev, t->fb_rmw, NULL);
    if (t->rmw_set) vkFreeDescriptorSets(s_dev, s_dpool_rmw, 1, &t->rmw_set);
    for (unsigned i = 0; i < TEX_FILTER_VARIANTS; i++)
        if (t->set[i]) vkFreeDescriptorSets(s_dev, s_dpool_fix, 1, &t->set[i]);
    if (t->view) vkDestroyImageView(s_dev, t->view, NULL);
    if (t->img) vkDestroyImage(s_dev, t->img, NULL);
    if (t->mem) vkFreeMemory(s_dev, t->mem, NULL);
    memset(t, 0, sizeof(*t));
    vram_pages_update();
}

static Target *target_find_by_fba(uint32_t fba) {
    for (int i = 0; i < MAX_TGT; i++)
        if (s_tgts[i].used && s_tgts[i].fba == fba) return &s_tgts[i];
    return NULL;
}

/* Queued batches may sample `t` (a render-to-texture read binds its descriptor set and image):
 * they are recorded before its slot holds another target's pixels. submit_pending drops them even
 * when it fails, so no batch is left that would sample those. */
static void target_submit_before_rekey(Target *t) {
    if (!s_nbatch && !s_nwbatch) return;
    if (!submit_pending())
        fprintf(stderr, "gegpu: the queued batches did not submit before target 0x%06x was "
                "replaced: they are dropped\n", t->fba);
}

/* `t`'s slot is about to be re-keyed, but its GPU pixels, newer than guest VRAM, could not be
 * written back (target_readback failed): it is kept as it is, its pixels still the only copy, and
 * the caller makes no new target. Said once, then counted. */
static Target *target_kept_unsynced(const Target *t, const char *why) {
    if (!s_cnt_target_kept++)
        fprintf(stderr, "gegpu: target 0x%06x could not be written back to guest VRAM before %s: it is kept "
                "and no new target is made (later ones are counted)\n", t->fba, why);
    return NULL;
}

/* The slot for a new target: an empty one, or the least recently used target's once its pixels are in
 * guest VRAM and the batches that sample it are recorded. That slot stays used, for target_rekey. */
static Target *target_slot_acquire(void) {
    for (int i = 0; i < MAX_TGT; i++)
        if (!s_tgts[i].used) return &s_tgts[i];

    Target *old = NULL;
    for (int i = 0; i < MAX_TGT; i++)
        if (s_tgts[i].used && (!old || s_tgts[i].lru < old->lru) && &s_tgts[i] != s_cur)
            old = &s_tgts[i];
    if (!old && s_cur) {
        submit_pending();
        old = s_cur;
        s_cur = NULL;
    }
    if (!old) return NULL;
    target_submit_before_rekey(old);
    if (!target_readback(old)) return target_kept_unsynced(old, "its slot was taken");
    return old;
}

/* `t`'s slot becomes the target at (fba, stride, fmt): the GE draws at its address with another stride
 * or format (#3288: a glow pass draws its smaller 8888 copies over the 5650 back buffer before the
 * frame), or the slot was evicted for another address (#3752). The caller has brought guest VRAM up to
 * date with `t`'s pixels and recorded the batches that sample it. Every target image is the same size
 * and format, so the slot keeps its image, views, descriptor sets, framebuffers and twin, and only what
 * describes its pixels starts again, as for a new target: it is seeded from guest VRAM at the new key by
 * the caller (target_upload). Nothing waits: the seed is recorded on the queue after all earlier work
 * that samples or presents the image. Freeing the target and making another drained the device and made
 * every one of those Vulkan objects again, several times a frame. */
static void target_rekey(Target *t, uint32_t fba, uint32_t stride, uint32_t fmt) {
    /* Ace smooth motion's HUD boxes are per slot: the re-keyed target starts with none. */
    ace_hud_forget((int)(t - s_tgts));
    /* A presentation copy still in flight holds pixels of the old format: it must not commit. */
    readback_discard_target(t);
    if (s_snap_src == t) s_snap_src = NULL;
    if (s_tsnap_src == t) s_tsnap_src = NULL;
    s_flushgen++;                          /* the state template may name the image as its texture */
    if (t->fba != fba) t->dep_drawn = 0;   /* `dep` holds another picture's depth until a draw takes one */
    t->fba = fba;
    t->stride = stride;
    t->fmt = fmt;
    vram_pages_update();
    t->gpu_valid = 0;
    t->cpu_n = t->held_box_n = 0;
    t->draw_x0 = t->draw_y0 = t->draw_x1 = t->draw_y1 = 0;
    t->drawn.n = 0;
    t->tshow = 0;
    t->mv_x0 = t->mv_y0 = t->mv_x1 = t->mv_y1 = 0;
    t->mv_pixels = 0;
    t->mv_clock = 0;
    t->mv_closed = 0;
}

static Target *target_color_acquire(uint32_t fba, uint32_t stride, uint32_t fmt, int seed_from_vram) {
    if (stride == 0) stride = 512;
    /* A row wider than the image (#3287): the image holds its first FB_W pixels, every one the
     * rasteriser may draw (ge.c raster_columns), and the rest of the row stays in guest VRAM
     * alone. Rows are addressed by the whole stride. A stride above GEGPU_FB_MAX_STRIDE is refused by
     * the descriptor check, and the caller falls back to ge.c or the CPU present. */
    fmt &= 3;
    GeGpuFbDescriptor desc = target_descriptor(fba, stride, fmt);
    if (!gegpu_validate_guest_fb_descriptor(&desc, NULL, NULL)) return NULL;

    Target *t = target_find_by_fba(fba);
    if (t && (t->stride != stride || t->fmt != fmt)) {
        if (!target_readback(t)) return target_kept_unsynced(t, "it was re-made at another stride or format");
        if (t == s_cur) { submit_pending(); s_cur = NULL; }
        else target_submit_before_rekey(t);
        target_rekey(t, fba, stride, fmt);
        s_cnt_target_rekeyed++;
    }

    if (!t) {
        t = target_slot_acquire();
        if (!t) return NULL;
    }
    if (t->used && t->fba != fba) {
        target_rekey(t, fba, stride, fmt);
        s_cnt_target_evicted++;
    } else if (!t->used) {
        memset(t, 0, sizeof(*t));
        t->born = ++s_cnt_target_made;
        t->fba = fba; t->stride = stride; t->fmt = fmt; t->used = 1;
        vram_pages_update();
        t->layout = VK_IMAGE_LAYOUT_UNDEFINED;
        /* STORAGE_BIT only on the interlock path (#2109): the RMW batches store into the image. */
        s_target_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                         VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                         (s_dst_interlock || SR_GPU_DSTREAD_MUTANT == 4 ? VK_IMAGE_USAGE_STORAGE_BIT : 0u);
        ImageFail fail;
        if (!make_image_quiet(SCL_W, SCL_H, 1u, VK_FORMAT_R8G8B8A8_UNORM, s_target_usage, &t->img, &t->mem, &fail)) {
            target_image_failed(0, fba, &fail);
            target_destroy(t);
            return NULL;
        }
        if (!make_view(t->img, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, &t->view)) {
            target_destroy(t); return NULL;
        }
        for (unsigned i = 0; i < TEX_FILTER_VARIANTS; i++) {
            t->set[i] = make_descriptor(t->view, s_smp[i], s_dpool_fix);
            if (!t->set[i]) { target_destroy(t); return NULL; }
        }
        /* without its storage set the target's ops keep the snapshot path (op_rmw) */
        if (s_dst_interlock) {
            t->rmw_set = make_rmw_descriptor(t->view);
            if (!t->rmw_set) rmw_target_fallback("its storage descriptor set");
        }
        /* a twin that cannot be made turns the twin off for the run */
        if (s_twin && !twin_target_make(t)) { twin_target_free(t); twin_off_for_run("a target's twin"); }
    }

    if (seed_from_vram && !t->gpu_valid) {
        if (!target_upload(t)) return NULL;
    }
    if (!target_sync_cpu_writes(t)) return NULL;
    t->lru = s_lru++;
    if (key_is_ram(fba)) {
        const uint32_t end = fba + (uint32_t)tgt_span_bytes(t);
        if (!g_ge_ram_hi || fba < g_ge_ram_lo) g_ge_ram_lo = fba;
        if (end > g_ge_ram_hi) g_ge_ram_hi = end;
    }
    return t;
}

/* ---- colour targets in main RAM (#3286; GeGpuHooks.ram_prepare and ram_release) ------------
 * The guest's loads and stores of main RAM call no hook, so the renderer cannot learn that the CPU
 * reads such a target or writes under it. It holds one only inside a GE run, where no guest code
 * runs: the run's end writes every RAM target back and drops its image (hook_ram_release), and the
 * next run that draws there seeds it from guest memory again. Inside a run it is a target like any
 * other: a draw may sample it, and whatever else reads its bytes has them written back first
 * (hook_ram_prepare: a texture the cache decodes, vertices, indices, palettes, list words). */
static int ram_targets_write_back(const Target *except, uint32_t addr, uint32_t bytes) {
    if (!s_ready || !bytes) return 1;
    int ok = 1;
    for (int i = 0; i < MAX_TGT; i++) {
        Target *t = &s_tgts[i];
        if (t == except || !t->used || !t->gpu_valid || !key_is_ram(t->fba)) continue;
        if (!target_readback_span(t, tgt_key(addr), bytes)) ok = 0;
    }
    return ok;
}

static int hook_ram_prepare(uint32_t addr, uint32_t bytes) {
    return ram_targets_write_back(NULL, addr, bytes);
}

static int hook_ram_release(void) {
    int ok = 1;
    if (!s_ready) { g_ge_ram_lo = g_ge_ram_hi = 0u; return 1; }
    for (int i = 0; i < MAX_TGT; i++) {
        Target *t = &s_tgts[i];
        if (!t->used || !key_is_ram(t->fba) || !t->gpu_valid) continue;
        if (!target_readback(t)) { ok = 0; continue; }
        readback_discard_target(t);
        t->gpu_valid = 0;
        s_tmpl_ok = 0;                 /* the built state may bind its image */
        if (s_cur == t) s_cur = NULL;
    }
    if (ok) g_ge_ram_lo = g_ge_ram_hi = 0u;
    return ok;
}

/* A framebuffer the target model can hold: in VRAM, or in main RAM with room for every row. */
static int target_place_supported(uint32_t fbp, uint32_t stride, uint32_t fmt) {
    return is_vram(fbp) || target_rows(tgt_key(fbp), stride, fmt) == FB_H;
}

static int depth_span_overlaps(const DepthEnt *d, uint32_t addr, uint32_t bytes) {
    if (!d || !bytes) return 0;
    uint64_t dirty0 = SR_PHYS(addr);
    uint64_t dirty1 = dirty0 + bytes;
    return dirty0 < d->end && d->first < dirty1;
}

static void depth_rows_put(DepthRows *r, int y0, int y1, int in) {
    for (int k = y0 / 64; k * 64 < y1; k++) {
        const int a = y0 > k * 64 ? y0 - k * 64 : 0, b = y1 < k * 64 + 64 ? y1 - k * 64 : 64;
        const uint64_t bits = (~UINT64_C(0) >> (64 - (b - a))) << a;
        if (in) r->w[k] |= bits;
        else r->w[k] &= ~bits;
    }
}

static int depth_rows_all(const DepthRows *r) {
    DepthRows all = {0};
    depth_rows_put(&all, 0, FB_H, 1);
    for (size_t k = 0; k < sizeof all.w / sizeof all.w[0]; k++)
        if ((r->w[k] & all.w[k]) != all.w[k]) return 0;
    return 1;
}

static int depth_rows_has(const DepthRows *r, int y) { return (int)(r->w[y / 64] >> (y % 64)) & 1; }

/* Row y of the image is newer than guest VRAM. */
static int depth_row_owed(const DepthEnt *d, int y) { return d->guest_dirty && !depth_rows_has(&d->guest_has, y); }
/* Row y of the image is older than guest VRAM (or s_zbuf). */
static int depth_row_stale(const DepthEnt *d, int y) { return d->cpu_dirty && !depth_rows_has(&d->image_has, y); }

static int depth_rows_owed(const DepthEnt *d, int y0, int y1) {
    while (y0 < y1 && !depth_row_owed(d, y0)) y0++;
    return y0 < y1;
}

/* Every row of the image is stale: s_zbuf holds, or ge_zbuf_prepare_current loads, all of it. */
static int depth_all_stale(const DepthEnt *d) {
    int y = 0;
    while (y < FB_H && depth_row_stale(d, y)) y++;
    return y == FB_H;
}

/* The pixels `drawn` of the image were drawn. Rows past the end of VRAM (ge_zbuf_rows, #5670), which only a
 * clear reaches, have no place there: guest VRAM is never owed them. */
static void depth_note_drawn(DepthEnt *d, const SnapRect *drawn) {
    SnapRect r = *drawn;
    const int rows = (int)ge_zbuf_rows(0x04000000u + d->zba, d->zstride);
    if (r.y1 > rows) r.y1 = rows;
    const SnapRect *const box = &r;
    if (snap_rect_empty(box)) return;
    if (!d->guest_dirty) {
        d->guest_dirty = 1;
        depth_rows_put(&d->guest_has, 0, FB_H, 1);
    }
    for (int y = box->y0; y < box->y1; y++) {
        const int owed = depth_row_owed(d, y);
        if (!owed || box->x0 < d->owed[y].x0) d->owed[y].x0 = (int16_t)box->x0;
        if (!owed || box->x1 > d->owed[y].x1) d->owed[y].x1 = (int16_t)box->x1;
    }
    depth_rows_put(&d->guest_has, box->y0, box->y1, 0);
    d->read_back = 0;
    s_cnt_depth_draws++;
}

/* Guest VRAM holds the rows [y0, y1) now. */
static void depth_note_guest_has(DepthEnt *d, int y0, int y1) {
    if (!d->guest_dirty || y0 >= y1) return;
    depth_rows_put(&d->guest_has, y0, y1, 1);
    if (!depth_rows_all(&d->guest_has)) return;
    d->guest_dirty = 0;
    memset(&d->guest_has, 0, sizeof d->guest_has);
}

/* Every row that is not newer in the image is taken from guest VRAM again. */
static void depth_stale_but_owed(DepthEnt *d) {
    d->cpu_dirty = 1;
    for (size_t k = 0; k < sizeof d->image_has.w / sizeof d->image_has.w[0]; k++)
        d->image_has.w[k] = d->guest_dirty ? ~d->guest_has.w[k] : 0u;
}

/* The CPU stored into the rows [y0, y1) of guest VRAM. A row narrower than the image shares its
 * words with the columns past the stride of the rows above it, so those surfaces go whole. */
static void depth_note_stored(DepthEnt *d, int y0, int y1) {
    depth_note_guest_has(d, y0, y1);
    if (d->zstride != FB_W || d->guest_moved) {
        depth_stale_but_owed(d);
        return;
    }
    if (!d->cpu_dirty) {
        d->cpu_dirty = 1;
        depth_rows_put(&d->image_has, 0, FB_H, 1);
    }
    depth_rows_put(&d->image_has, y0, y1, 0);
}

/* The guest bytes [first, first + bytes) changed without a CPU store, and `d` does not hold them. */
static void depth_note_moved(DepthEnt *d, uint32_t first, uint32_t bytes) {
    if (!d->used || !depth_span_overlaps(d, first, bytes)) return;
    d->guest_moved = 1;
    if (d->cpu_dirty) depth_stale_but_owed(d);
}

/* The renderer wrote the guest bytes [first, first + bytes) from an image, `by`'s if a depth buffer's:
 * ge.c's copy of depth there goes, and every other depth image over them no longer matches. */
static void depth_guest_rewritten(const DepthEnt *by, uint32_t first, uint32_t bytes) {
    ge_zbuf_invalidate_guest_span(first, bytes);
    for (int i = 0; i < MAX_DEP; i++)
        if (&s_deps[i] != by) depth_note_moved(&s_deps[i], first, bytes);
}

static int depth_matches(const DepthEnt *d, uint32_t zba, uint32_t stride, int depth_8888) {
    return d && d->used && d->zba == zba && d->zstride == stride && d->depth_8888 == depth_8888;
}

/* ge.c wrote its depth to VRAM. Every other depth image over those bytes may now be stale. */
static void hook_depth_written(uint32_t base, uint32_t stride, int depth_8888, uint32_t first, uint32_t bytes) {
    for (int i = 0; s_ready && i < MAX_DEP; i++)
        if (!depth_matches(&s_deps[i], vram_off(base), stride, depth_8888))
            depth_note_moved(&s_deps[i], first, bytes);
}

/* Bring the image's stale rows up to date from s_zbuf: every row for a surface just made, whose
 * cpu_dirty is not set. Rows drawn since they were last written back are newer and stay. */
static int depth_from_cpu(DepthEnt *d) {
    VkBufferImageCopy c[FB_H];
    uint32_t regions = 0, rows = 0;
    for (int y = 0; y < FB_H; y++) rows += !d->cpu_dirty || depth_row_stale(d, y);
    const uint32_t drow = SCL_W;
    const VkDeviceSize row_bytes = (VkDeviceSize)drow * (VkDeviceSize)s_scale * DEPTH_BPP;
    UploadReservation upload;
    if (!upload_reserve(row_bytes * rows, &upload)) return 0;
    uint32_t source_stride = d->zstride, at = 0;
    for (uint32_t y = 0, open = 0; y < FB_H; y++) {
        if (d->cpu_dirty && !depth_row_stale(d, (int)y)) {
            open = 0;
            continue;
        }
        const uint16_t *src = s_zbuf + y * source_stride;
        uint8_t *dl = upload.map + at * row_bytes;
        const void *wide = src;
        if (s_depth32) {   /* depth=32: each step as a draw at it stores it, built in cached memory */
            for (uint32_t x = 0; x < FB_W; x++)
                for (int i = 0; i < s_scale; i++) s_zwidef[(size_t)x * (size_t)s_scale + (size_t)i] = depth_unorm(src[x]);
            wide = s_zwidef;
        } else if (s_scale > 1) {   /* replicate from cached memory, never the mapped upload (s_zwide) */
            for (uint32_t x = 0; x < FB_W; x++)
                for (int i = 0; i < s_scale; i++) s_zwide[x * s_scale + i] = src[x];
            wide = s_zwide;
        }
        for (int j = 0; j < s_scale; j++)
            memcpy(dl + (size_t)j * drow * DEPTH_BPP, wide, (size_t)drow * DEPTH_BPP);
        if (!open) {
            VkBufferImageCopy *r = &c[regions++];
            memset(r, 0, sizeof *r);
            r->bufferOffset = upload.offset + at * row_bytes;
            r->imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
            r->imageSubresource.layerCount = 1;
            r->imageOffset.y = (int32_t)(y * (uint32_t)s_scale);
            r->imageExtent.width = SCL_W;
            r->imageExtent.depth = 1;
            open = 1;
        }
        c[regions - 1u].imageExtent.height += (uint32_t)s_scale;
        at++;
    }
    to_layout(s_cmd, d->img, VK_IMAGE_ASPECT_DEPTH_BIT, &d->layout,
              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    if (regions)
        vkCmdCopyBufferToImage(s_cmd, upload.buffer, d->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, regions, c);
    to_layout(s_cmd, d->img, VK_IMAGE_ASPECT_DEPTH_BIT, &d->layout,
              VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    /* the twin's depth holds the same values, replicated */
#ifndef SR_TWIN_SELFTEST_SKIP_SITE_DEPTH_UPLOAD
    d->wgen++;
    if (!twin_seed_depth(d, 1) && s_twin) s_twin_lag_cause = "a depth upload without a twin";
#endif
    if (!upload_finish(&upload, SR_PERF_GE_DEPTH_UPLOAD)) return 0;
    if (rows == FB_H) {
        d->guest_dirty = 0;
        memset(&d->guest_has, 0, sizeof d->guest_has);
    }
    d->cpu_dirty = 0;
    memset(&d->image_has, 0, sizeof d->image_has);
    d->guest_moved = 0;
    return 1;
}

/* One depth readback of `copied` bytes, for `cause`; `access` is the access's size, for an access cause. */
static void depth_readback_note(int cause, uint32_t access, uint32_t copied) {
    s_cnt_depth_rb[cause]++;
    s_cnt_depth_rb_bytes += copied;
    if (cause < DEPTH_RB_ACCESSES)
        s_cnt_depth_rb_size[cause][access <= 4u ? 0 : access <= 64u ? 1 : access <= 1024u ? 2 : 3]++;
    if (sr_perf_enabled) sr_perf_vulkan_readback(copied);
}

static int depth_to_cpu(DepthEnt *d) {
    if (!d || depth_all_stale(d)) return 1;
    if (!cmd_begin()) return 0;
    to_layout(s_cmd, d->img, VK_IMAGE_ASPECT_DEPTH_BIT, &d->layout,
              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    cmd_copy_readback(s_cmd, d->img, VK_IMAGE_ASPECT_DEPTH_BIT, s_xfer, DEPTH_BPP);
    to_layout(s_cmd, d->img, VK_IMAGE_ASPECT_DEPTH_BIT, &d->layout,
              VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    if (!cmd_submit_wait(SR_PERF_GE_DEPTH_READBACK)) return 0;
    for (uint32_t y = 0; y < FB_H; y++)
        for (uint32_t x = 0; !depth_row_stale(d, (int)y) && x < d->zstride; x++)   /* a stale row: s_zbuf has it */
            s_zbuf[y * d->zstride + x] =
                depth_texel(s_xfer_map, (size_t)y * readback_row_step() * SCL_W + (size_t)x * (size_t)s_scale);
    depth_readback_note(DEPTH_RB_FALLBACK, 0u, (uint32_t)readback_bytes(DEPTH_BPP));
    d->cpu_dirty = 1;
    memset(&d->image_has, 0, sizeof d->image_has);
    d->guest_dirty = 0;
    memset(&d->guest_has, 0, sizeof d->guest_has);
    ge_zbuf_note_external_write();
    return 1;
}

static int vram_read_meets_drawn(const Target *t, uint64_t off0, uint64_t off1);

/* Whether depth newer than everything `t` drew was drawn over the pixels `t` drew. For aligned
 * 1024-byte rows the 16-bit layout moves pixels within 64 columns and 16 rows. The 8888
 * rotation can reach any column, so count whole blocks. A lost box counts as drawn over. */
static int depth_drawn_over(const DepthEnt *d, const Target *t) {
    const uint64_t row = (uint64_t)d->zstride * 2u;
    if (d->last_lost > t->cseq) return 1;
    for (int i = 0; i < DEPTH_BOXES; i++) {
        const SnapRect *b = &d->last[i].box;
        if (d->last[i].seq <= t->cseq) continue;
        if (d->depth_8888 || row != 1024u || (d->zba & 0x3FFFu)) {
            uint64_t lo, hi;
            depth_guest_span(d, b, &lo, &hi);
            if (vram_read_meets_drawn(t, lo, hi)) return 1;
            continue;
        }
        const VramBox swapped = { d->zba, row, 2u, b->x0 & ~63, b->y0 & ~15, (b->x1 + 63) & ~63, (b->y1 + 15) & ~15 };
        if (target_drawn_meets(t, &swapped)) return 1;
    }
    return 0;
}

/* The depth buffer whose write-back waits for older colour to go first (depth_readback_rows), or NULL. */
static const DepthEnt *s_depth_after_colour = NULL;

/* Write the rows of [y0, y1) that guest VRAM is owed there. `cause` is a DEPTH_RB_*, `access` the size
 * of the access for one of the access causes. Batches still queued are not in the image yet: a caller
 * that needs them submits them first. */
static int depth_readback_rows(DepthEnt *d, int y0, int y1, int cause, uint32_t access) {
    while (y0 < y1 && !depth_row_owed(d, y0)) y0++;
    while (y0 < y1 && !depth_row_owed(d, y1 - 1)) y1--;
    if (y0 >= y1) return 1;
    if ((d->zba & 0x40u) != 0u) {
        fprintf(stderr,
                "SEMANTIC_BOUNDARY: VRAM_DEPTH_BIT6_UNRESOLVED; depth buffers with bit 6 set are not supported yet: the PSP wrote no depth for zbp 0x0cc040 (2026-10-21).\n");
        return 0;
    }
    const uint32_t depth_first = d->first, depth_end = d->end;
    if (d->zba >= GEGPU_VRAM_BYTES || depth_first >= depth_end ||
        depth_first < 0x04000000u || depth_end > 0x04200000u)
        return 0;
    /* Depth ge.c drew and has not written to guest VRAM is older than these rows, and its copy goes
     * below: the rows not written here must have it first. */
    if (!ge_zbuf_materialize_current()) return 0;
    /* Colour that the depth was drawn over goes first: its own write-back would come after this one. What is
     * queued for that target is newer, so it is drawn before the two are compared. The colour's own
     * write-back can ask for depth owed under it, and must not ask for this one again (depth_finish_partial). */
    if (!s_depth_after_colour) {
        SnapRect owed = k_snap_rect_empty;
        uint64_t lo, hi;
        int ok = 1;
        for (int y = 0; y < FB_H; y++) {
            const SnapRect row = { d->owed[y].x0, y, d->owed[y].x1, y + 1 };
            if (depth_row_owed(d, y)) snap_rect_union(&owed, &row);
        }
        depth_guest_span(d, &owed, &lo, &hi);
        s_depth_after_colour = d;
        for (int i = 0; i < MAX_TGT && ok; i++) {
            Target *t = &s_tgts[i];
            if (t->cseq >= d->zseq || !vram_read_meets_drawn(t, lo, hi)) continue;
            if (t == s_cur && s_nbatch) {
                ok = submit_pending();
                if (!ok || t->cseq >= d->zseq) continue;
            }
            if (!depth_drawn_over(d, t)) continue;   /* its pixels are the newest, and come after this */
            ok = target_readback(t);
        }
        s_depth_after_colour = NULL;
        if (!ok) return 0;
    }
    if (!cmd_begin()) return 0;
    to_layout(s_cmd, d->img, VK_IMAGE_ASPECT_DEPTH_BIT, &d->layout,
              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    cmd_copy_readback_rows(s_cmd, d->img, VK_IMAGE_ASPECT_DEPTH_BIT, s_xfer, DEPTH_BPP, (uint32_t)y0, (uint32_t)y1);
    to_layout(s_cmd, d->img, VK_IMAGE_ASPECT_DEPTH_BIT, &d->layout,
              VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    if (!cmd_submit_wait(SR_PERF_GE_DEPTH_READBACK)) return 0;

    /* Only what was drawn: the rest of a row is what guest VRAM held when the image was loaded, and colour
     * drawn there since is newer. */
    const uint32_t width = d->zstride < FB_W ? d->zstride : FB_W;
    for (int y = y0; y < y1; y++) {
        if (!depth_row_owed(d, y)) continue;
        const uint32_t x1 = (uint32_t)d->owed[y].x1 < width ? (uint32_t)d->owed[y].x1 : width;
        for (uint32_t x = (uint32_t)d->owed[y].x0; x < x1; x++) {
            uint32_t linear = ((uint32_t)y * d->zstride + x) * 2u;
            uint32_t addr = ge_zbuf_guest_address(0x04000000u + d->zba + linear, d->depth_8888);
            uint16_t value = depth_texel(s_xfer_map, (size_t)(y - y0) * readback_row_step() * SCL_W +
                                                     (size_t)x * (size_t)s_scale);
            if (!sr_inrange_n(addr, 2u)) return 0;
            memcpy(SR_HOST_LINEAR(addr), &value, sizeof value);
        }
    }
    const DepthRows previous = d->guest_has;
    depth_note_guest_has(d, y0, y1);
    d->read_back = 1;
    s_cnt_depth_commit++;
    depth_guest_rewritten(d, depth_first, depth_end - depth_first);
    tex_invalidate_span(tex_canonical(depth_first), tex_canonical(depth_first) + (depth_end - depth_first));
    depth_readback_note(cause, access, (uint32_t)readback_rows_bytes(DEPTH_BPP, (uint32_t)(y1 - y0)));
    /* Give each picture the blocks just written. A gap between two runs of
     * rows can hold a newer copy that has yet to reach guest VRAM. */
    for (int y = y0; y < y1;) {
        if (depth_rows_has(&previous, y)) { y++; continue; }
        const int start = y++;
        while (y < y1 && !depth_rows_has(&previous, y)) y++;
        uint64_t lo, hi;
        depth_guest_span(d, &(SnapRect){ 0, start, (int)width, y }, &lo, &hi);
        if (lo < vram_off(depth_first)) lo = vram_off(depth_first);
        if (hi > depth_end - 0x04000000u) hi = depth_end - 0x04000000u;
        const BoxSpan span = { (uint32_t)lo, (uint32_t)hi, (uint32_t)(hi - lo), (uint32_t)(hi - lo) };
        for (int i = 0; i < MAX_TGT; i++) {
            Target *t = &s_tgts[i];
            if (t->used && t->gpu_valid && !target_take_guest_bytes(t, &span, 0)) return 0;
        }
    }
    return 1;
}

/* Everything guest VRAM is owed, with the queued batches' depth. */
static int depth_readback_for(DepthEnt *d, int cause) {
    if (!d || !d->guest_dirty) return 1;
    if (s_nbatch && !submit_pending()) return 0;
    return depth_readback_rows(d, 0, FB_H, cause, 0u);
}

/* The rows of `d` that a VRAM access inside its span can touch. Each depth layout keeps every
 * 16 KiB-aligned block of VRAM in itself, so they are the rows in the blocks around the access. */
static void depth_access_rows(const DepthEnt *d, uint32_t addr, uint32_t bytes, int *y0, int *y1) {
    const uint64_t base = 0x04000000u + (uint64_t)d->zba, row = (uint64_t)d->zstride * 2u;
    const uint64_t lo = SR_PHYS(addr) & ~UINT64_C(0x3FFF);
    const uint64_t hi = ((uint64_t)SR_PHYS(addr) + bytes + 0x3FFFu) & ~UINT64_C(0x3FFF);
    const uint64_t r0 = lo > base ? (lo - base) / row : 0u, r1 = hi > base ? (hi - base + row - 1u) / row : 0u;
    *y1 = r1 < FB_H ? (int)r1 : FB_H;
    *y0 = r0 < (uint64_t)*y1 ? (int)r0 : *y1;
}

/* Guest VRAM is owed rows of `d` that [addr, addr + bytes) can touch. */
static int depth_owes_span(const DepthEnt *d, uint32_t addr, uint32_t bytes) {
    if (!d->used || !d->guest_dirty || !depth_span_overlaps(d, addr, bytes)) return 0;
    int y0, y1;
    depth_access_rows(d, addr, bytes, &y0, &y1);
    return depth_rows_owed(d, y0, y1);
}

/* Before anything but a depth buffer's own draws and the VRAM hooks uses the guest bytes [first,
 * first + bytes), or draws over them. An access may have read back only its own rows of a depth buffer
 * that covers them, or none: if any of these bytes is still owed, and no depth was drawn since, its
 * rows follow, and the bytes are what a readback of the whole buffer would have left. Queued batches
 * stay queued: their depth is drawn after this. */
static int depth_finish_partial(uint32_t first, uint32_t bytes, const DepthEnt *except) {
    for (int i = 0; i < MAX_DEP; i++) {
        DepthEnt *d = &s_deps[i];
        if (d == except || d == s_depth_after_colour || !d->used || !d->read_back || !depth_owes_span(d, first, bytes)) continue;
        if (!depth_readback_rows(d, 0, FB_H, DEPTH_RB_REST, 0u)) return 0;
    }
    return 1;
}

/* Before ge.c takes the current depth surface, whose image is `own`'s or nobody's. ge.c's depth reaches guest
 * VRAM later and as a whole, and two things there can be missing in that image: what another depth buffer
 * owes in the span, whether an access came since its last draw or not, and what was written there from
 * elsewhere since it was loaded (guest_moved), ge.c's previous surface included. Then every buffer that owes
 * bytes in the span, `own` too, is written to guest VRAM, the one drawn last on top, and ge.c loads the
 * surface from there. */
static int depth_finish_under_software(DepthEnt *own) {
    const uint32_t stride = s_ge->zbw ? s_ge->zbw : (s_ge->fbw ? s_ge->fbw : 512u);
    uint32_t first, end;
    DepthEnt *order[MAX_DEP];
    int n = 0, others = 0;
    if (!ge_zbuf_guest_span_bounds(0x04000000u + vram_off(s_ge->zbp), stride, s_ge->fbfmt == 3u, &first, &end)) return 1;
    if (own && !depth_all_stale(own) && !ge_zbuf_materialize_current()) return 0;
    for (int i = 0; i < MAX_DEP; i++) {
        DepthEnt *d = &s_deps[i];
        if (!depth_owes_span(d, first, end - first)) continue;
        others += d != own;
        int at = n++;
        for (; at > 0 && order[at - 1]->zseq > d->zseq; at--) order[at] = order[at - 1];
        order[at] = d;
    }
    if (!others && !(own && own->guest_moved)) return 1;
    for (int i = 0; i < n; i++)
        if (!depth_readback_rows(order[i], 0, FB_H, DEPTH_RB_REST, 0u)) return 0;
    if (own) depth_stale_but_owed(own);
    return 1;
}

/* depth_finish_partial before a render op or a copy into `t`: for the bytes of its colour, and for
 * those of its depth buffer that another one shares. */
static int depth_finish_under_target(const Target *t) {
    if (!target_in_slots(t)) return 1;
    return depth_finish_partial(key_addr(t->fba), (uint32_t)tgt_span_bytes(t), NULL) &&
           (!t->dep || depth_finish_partial(t->dep->first, t->dep->end - t->dep->first, t->dep));
}

static int depth_readback_to_guest(DepthEnt *d) { return depth_readback_for(d, DEPTH_RB_FLUSH); }

#ifdef SR_GPU_COHERENCE_SELFTEST
/* The coherence selftest's depth-init-fail and tex-make-fail cells: the next slot_drain reports a
 * failure. */
static int s_selftest_slot_drain_fail = 0;
#endif

/* The drain before a depth or texture slot's objects are freed (depth_slot_free, tex_slot_unmake,
 * tex_left_retire): 0 when the GPU's work, which may still use them, could not be retired. */
static int slot_drain(void) {
    int drained = cmd_drain(GEGPU_BOUNDARY_LIFETIME);
#ifdef SR_GPU_COHERENCE_SELFTEST
    if (s_selftest_slot_drain_fail) { s_selftest_slot_drain_fail = 0; drained = 0; }
#endif
    return drained;
}

/* Free depth slot `d`'s images and its twin, and the framebuffers every target made over them,
 * and clear the slot. Returns 0, the slot keeping its images, when the GPU's work (which may still
 * use them) could not be retired: a slot not used then still holds them, and depth_acquire (when
 * it takes the slot) or depth_slots_release (at shutdown) frees them. */
static int depth_slot_free(DepthEnt *d) {
    if ((d->img || d->timg) && !slot_drain()) return 0;
    if (d->view) vkDestroyImageView(s_dev, d->view, NULL);
    if (d->img) vkDestroyImage(s_dev, d->img, NULL);
    if (d->mem) vkFreeMemory(s_dev, d->mem, NULL);
    twin_depth_free(d);
    /* targets holding this depth must drop their framebuffers: every one made over its views,
     * the interlock path's depth-only ones included (target_acquire destroys only what it
     * finds beside fb or tfb, so one left here would be made again over itself) */
    for (int i = 0; i < MAX_TGT; i++)
        if (s_tgts[i].used && s_tgts[i].dep == d) {
            Target *h = &s_tgts[i];
            vkDestroyFramebuffer(s_dev, h->fb, NULL);
            if (h->tfb) vkDestroyFramebuffer(s_dev, h->tfb, NULL);
            if (h->fb_rmw) vkDestroyFramebuffer(s_dev, h->fb_rmw, NULL);
            if (h->tfb_rmw) vkDestroyFramebuffer(s_dev, h->tfb_rmw, NULL);
            h->fb = h->tfb = h->fb_rmw = h->tfb_rmw = VK_NULL_HANDLE;
            h->dep = NULL;
        }
    memset(d, 0, sizeof(*d));
    depth_slots_update();
    return 1;
}

/* Every depth slot's objects, once the device has retired its work (no drain): at shutdown and
 * after a failed init. A slot not used is included: depth_slot_free leaves its images there when
 * its drain fails, and every other free clears the slot. The targets' framebuffers are already
 * gone (target_destroy). */
static void depth_slots_release(void) {
    for (int i = 0; i < MAX_DEP; i++) {
        DepthEnt *d = &s_deps[i];
        if (d->view) vkDestroyImageView(s_dev, d->view, NULL);
        if (d->img) vkDestroyImage(s_dev, d->img, NULL);
        if (d->mem) vkFreeMemory(s_dev, d->mem, NULL);
        twin_depth_free(d);
        memset(d, 0, sizeof(*d));
    }
    depth_slots_update();
}

/* Whether the next primitive tests or writes depth. */
static int draw_uses_depth(void) {
    return s_ge->clear ? (s_ge->clear_mode & 0x400u) != 0 : s_ge->ztest_enable != 0;
}

/* The image in the other picture layout, for a draw that leaves depth alone. It only fills the attachment:
 * changing its layout would write the whole buffer to guest VRAM and load it again at 1x, each time a game
 * draws an effect into a 16-bit picture between two 8888 ones. */
static int depth_only_attached(const DepthEnt *d, uint32_t zba, uint32_t zstride) {
    return !draw_uses_depth() && depth_matches(d, zba, zstride, s_ge->fbfmt != 3u);
}

static DepthEnt *depth_find_attached(uint32_t zba, uint32_t zstride) {
    for (int i = 0; i < MAX_DEP; i++)
        if (depth_only_attached(&s_deps[i], zba, zstride)) return &s_deps[i];
    return NULL;
}

static DepthEnt *depth_acquire(uint32_t zba, uint32_t zstride) {
    const int depth_8888 = s_ge->fbfmt == 3u;
    for (int i = 0; i < MAX_DEP; i++) {
        DepthEnt *d = &s_deps[i];
        if (!d->used || d->zba != zba || d->zstride != zstride) continue;
        if (d->depth_8888 != depth_8888) {
            /* Write the old layout before loading these same bytes in the new order. */
            if (!submit_pending() || !depth_readback_for(d, DEPTH_RB_REST) || !depth_slot_free(d)) return NULL;
            break;
        }
        if (d->cpu_dirty && !depth_from_cpu(d)) return NULL;
        return d;
    }
    DepthEnt *d = NULL;
    for (int i = 0; i < MAX_DEP; i++) if (!s_deps[i].used) { d = &s_deps[i]; break; }
    if (!d) {   /* evict slot 0 */
        /* Render submissions are fenced by cmd_submit_wait; flush only batches that
         * can still reference this depth attachment. */
        if (!submit_pending()) return NULL;
        d = &s_deps[0];
        /* Depth a draw wrote since the surface was loaded is newer than guest VRAM (#1967):
         * commit it before the image goes, or a CPU read and the surface's next use (seeded
         * from VRAM) would see the older values. */
        if (!depth_readback_for(d, DEPTH_RB_EVICT)) return NULL;
        if (!depth_slot_free(d)) return NULL;
    }
    /* A slot an earlier attempt left its images in (their GPU work was not retired then). */
    if ((d->img || d->view || d->mem || d->timg) && !depth_slot_free(d)) return NULL;
    /* The slot is keyed and used only once its image holds the surface: until then a failure
     * frees what was made, and no later lookup finds an unseeded image. The stride is set first,
     * as depth_from_cpu reads it. */
    d->zstride = zstride;
    d->depth_8888 = depth_8888;
    ImageFail made;
    if (!make_image_quiet(SCL_W, SCL_H, 1u, s_depth_fmt,
                          VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                          VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                          &d->img, &d->mem, &made)) {
        target_image_failed(1, zba, &made);
        goto fail;
    }
    if (!make_view(d->img, s_depth_fmt, VK_IMAGE_ASPECT_DEPTH_BIT, &d->view)) goto fail;
    d->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (s_twin && !twin_depth_make(d)) { twin_depth_free(d); twin_off_for_run("a depth buffer's twin"); }
    uint32_t first, end;
    if (!ge_zbuf_guest_span_bounds(0x04000000u + zba, zstride, depth_8888, &first, &end)) goto fail;
    if (__builtin_expect(g_sr_vram_read_pending, 0)) {
        sr_ge_vram_read_prepare(first, end - first);
    }
    if (!(s_zbuf = ge_zbuf_ptr())) goto fail;
    /* initialize from the (CPU) software z-buffer once — games clear depth before use,
     * this just avoids garbage on the very first frame */
    if (!depth_from_cpu(d)) goto fail;
    d->zba = zba; d->first = first; d->end = end; d->used = 1;
    depth_slots_update();
    return d;
fail:
    (void)depth_slot_free(d);   /* else its images stay, freed before the slot is next made */
    return NULL;
}

/* Framebuffers a target gave up for another depth surface, each kept until every recording that may
 * use it has finished on the GPU, as evicted textures are (s_tex_retired). A frame that moves its
 * targets between depth surfaces, or evicts targets that do not share one, does it at every switch. */
#define FB_RETIRE_MAX 64
typedef struct { uint64_t after; VkFramebuffer fb; } FbRetired;
static FbRetired s_fb_retired[FB_RETIRE_MAX];      /* oldest first: `after` never falls */
static int s_fb_retired_n;

static void fb_retire_collect(void) {
    int n = 0;
    while (n < s_fb_retired_n && s_fb_retired[n].after <= s_submit_done)
        vkDestroyFramebuffer(s_dev, s_fb_retired[n++].fb, NULL);
    s_fb_retired_n -= n;
    if (n) memmove(s_fb_retired, s_fb_retired + n, (size_t)s_fb_retired_n * sizeof(s_fb_retired[0]));
}

/* Retire `t`'s framebuffers. Only a full list waits, and only for the recordings its older half
 * needs. Returns 0, `t` unchanged, when that wait failed. */
static int target_framebuffers_retire(Target *t) {
    VkFramebuffer *const fbs[4] = { &t->fb, &t->tfb, &t->fb_rmw, &t->tfb_rmw };
    submit_poll_done();
    fb_retire_collect();
    if (s_fb_retired_n > FB_RETIRE_MAX - 4) {
        if (!cmd_wait_serial(s_fb_retired[FB_RETIRE_MAX / 2 - 1].after, GEGPU_BOUNDARY_LIFETIME)) return 0;
        fb_retire_collect();
    }
    for (int i = 0; i < 4; i++) {
        if (!*fbs[i]) continue;
        s_fb_retired[s_fb_retired_n].after = s_submit_serial + (s_cmd_slot ? 1u : 0u);
        s_fb_retired[s_fb_retired_n++].fb = *fbs[i];
        *fbs[i] = VK_NULL_HANDLE;
    }
    return 1;
}

static Target *target_acquire(void) {
    uint32_t fba = tgt_key(s_ge->fbp);
    uint32_t stride = s_ge->fbw ? s_ge->fbw : 512;
    uint32_t fmt = s_ge->fbfmt & 3;
    if (!target_place_supported(s_ge->fbp, stride, fmt)) return NULL;
    uint32_t zba = vram_off(s_ge->zbp);      /* depth is VRAM-only on the GE */
    uint32_t zstride = s_ge->zbw ? s_ge->zbw : stride;
    if (zstride > 512u) return NULL;
    if (!depth_find_attached(zba, zstride) && (s_zbuf = ge_zbuf_ptr()) == NULL) return NULL;

    Target *t = target_color_acquire(fba, stride, fmt, 1);
    if (!t) return NULL;

    /* Taking the colour from guest VRAM can write another picture back over the depth surface, and ge.c's
     * copy of it, loaded above, is then no longer valid. */
    DepthEnt *d = depth_find_attached(zba, zstride);
    if (!d && ((s_zbuf = ge_zbuf_ptr()) == NULL || (d = depth_acquire(zba, zstride)) == NULL)) return NULL;
    if (t->dep != d || !t->fb || (s_twin && !t->tfb && t->timg && d->timg)) {
        if (!target_framebuffers_retire(t)) return NULL;
        VkImageView views[2] = { t->view, d->view };
        VkFramebufferCreateInfo fbc = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
        fbc.renderPass = s_rp; fbc.attachmentCount = 2; fbc.pAttachments = views;
        fbc.width = SCL_W; fbc.height = SCL_H; fbc.layers = 1;
        if (vkCreateFramebuffer(s_dev, &fbc, NULL, &t->fb) != VK_SUCCESS) return NULL;
        t->dep = d;
        /* The interlock path's depth-only pass (#2109). Without it the target's ops keep the
         * snapshot path (op_rmw). */
        if (s_dst_interlock) {
            VkFramebufferCreateInfo zfc = fbc;
            zfc.renderPass = s_rp_rmw; zfc.attachmentCount = 1; zfc.pAttachments = &d->view;
            if (vkCreateFramebuffer(s_dev, &zfc, NULL, &t->fb_rmw) != VK_SUCCESS) {
                t->fb_rmw = VK_NULL_HANDLE;
                rmw_target_fallback("its depth-only framebuffer");
            }
        }
        /* The twin's (colour, depth) pair, for the twin's pass, and its depth-only pair where the
         * image has one (the twin's pass of an interlock op). Without them the twin goes off for
         * the run: the authentic chain never depends on the twin. */
        if (s_twin && t->timg && d->timg) {
            VkImageView tviews[2] = { t->tview, d->tview };
            fbc.pAttachments = tviews;
            fbc.width = TSCL_W; fbc.height = TSCL_H;
            int made = !TWIN_INJECTED_FAIL() &&
                       vkCreateFramebuffer(s_dev, &fbc, NULL, &t->tfb) == VK_SUCCESS;
            if (!made) t->tfb = VK_NULL_HANDLE;
            if (made && t->fb_rmw) {
                VkFramebufferCreateInfo tzfc = fbc;
                tzfc.renderPass = s_rp_rmw; tzfc.attachmentCount = 1; tzfc.pAttachments = &d->tview;
                if (vkCreateFramebuffer(s_dev, &tzfc, NULL, &t->tfb_rmw) != VK_SUCCESS) {
                    t->tfb_rmw = VK_NULL_HANDLE;
                    made = 0;
                }
            }
            if (!made) twin_off_for_run("a twin framebuffer");
        }
    }
    t->dep_drawn = 1;
    t->lru = s_lru++;
    return t;
}

/* Write older depth before colour or another depth surface takes these bytes. */
#ifdef SR_GPU_COHERENCE_SELFTEST
static unsigned s_depth_walks;
#endif
static int depth_before_span(uint32_t first, uint32_t bytes, const DepthEnt *own) {
#ifdef SR_GPU_COHERENCE_SELFTEST
    if (own) s_depth_walks++;
#endif
    if (s_nbatch && s_cur && s_cur->dep != own && depth_span_overlaps(s_cur->dep, first, bytes)) {
        for (uint32_t i = 0; i < s_nbatch; i++)
            if (batch_moves_depth(&s_batch[i])) {
                if (!submit_pending()) return 0;
                break;
            }
    }
    for (int i = 0; i < MAX_DEP; i++) {
        DepthEnt *d = &s_deps[i];
        if (d != own && depth_owes_span(d, first, bytes) && !depth_readback_rows(d, 0, FB_H, DEPTH_RB_REST, 0u)) return 0;
    }
    return 1;
}

static int depth_before_colour(const VramBox *b) {
    if (b->x0 >= b->x1 || b->y0 >= b->y1 || key_is_ram(b->fba)) return 1;
    const uint32_t first = key_addr((uint32_t)b->fba) + (uint32_t)(b->y0 * b->row + b->x0 * b->bpp);
    const uint32_t bytes = (uint32_t)((b->y1 - b->y0 - 1) * b->row + (b->x1 - b->x0) * b->bpp);
    return depth_before_span(first, bytes, NULL);
}

/* A new depth image reads guest VRAM in depth_acquire. A reused one also
 * needs any intervening colour, including gaps between two depth draws. */
static int colour_before_depth(uint32_t zba, uint32_t stride) {
    for (int i = 0; i < MAX_DEP; i++) {
        DepthEnt *d = &s_deps[i];
        if (!depth_matches(d, zba, stride, s_ge->fbfmt == 3u)) continue;
        const uint32_t lo = d->first - 0x04000000u, hi = d->end - 0x04000000u;
        if ((s_depth_shared & (1u << i)) && !depth_before_span(d->first, hi - lo, d)) return 0;
        if (s_nbatch && s_cur && s_cur->fba < hi && lo < s_cur->fba + tgt_span_bytes(s_cur) &&
            !submit_pending()) return 0;
        for (int j = 0; j < MAX_TGT; j++)
            if (vram_read_meets_drawn(&s_tgts[j], lo, hi) && !target_readback(&s_tgts[j])) return 0;
        if (d->guest_moved) {
            if (!depth_readback_for(d, DEPTH_RB_REST)) return 0;
            depth_stale_but_owed(d);
        }
        break;
    }
    return 1;
}

/* Ensure s_cur points at the GE's current target, submitting pending work on a switch. */
static int begin_target(void) {
    if (s_cpu_profile) s_cpu_profile_stats.target_calls++;
    s_begin_past_vram_end = 0;
    uint32_t fba = tgt_key(s_ge->fbp);
    uint32_t stride = s_ge->fbw ? s_ge->fbw : 512;
    if (!target_place_supported(s_ge->fbp, stride, s_ge->fbfmt & 3u)) return 0;
    /* A target near the end of VRAM holds only its rows inside VRAM: a draw whose scissor reaches
     * past them, or whose texture's rows do in a target there (texture_rows_held), stays on ge.c,
     * which places and reads those pixels as it always has. */
    if (!target_rows_cover_scissor(fba, stride, s_ge->fbfmt & 3u) || !texture_rows_held()) {
        s_begin_past_vram_end = 1;
        return 0;
    }
    /* The depth surface is part of the key: a title may move zbp (or zbw) and keep the colour
     * target, and its next draws then test and write the other depth buffer. */
    uint32_t zba = vram_off(s_ge->zbp);
    uint32_t zstride = s_ge->zbw ? s_ge->zbw : stride;
    if (!depth_rows_cover_scissor(zba, zstride)) {
        s_begin_past_vram_end = 1;
        return 0;
    }
    const VramBox colour = vram_box(fba, stride, s_ge->fbfmt, 0, 0, FB_W, FB_H);
    if (!depth_before_colour(&colour)) return 0;
    if (draw_uses_depth()) {
        if (!colour_before_depth(zba, zstride)) return 0;
    } else {
        /* Even an unused attachment can need a reload. */
        for (int i = 0; i < MAX_DEP; i++)
            if (s_deps[i].cpu_dirty && depth_matches(&s_deps[i], zba, zstride, s_ge->fbfmt == 3u) &&
                !depth_finish_partial(s_deps[i].first, s_deps[i].end - s_deps[i].first, &s_deps[i])) return 0;
    }
    const int attached = s_cur && depth_only_attached(s_cur->dep, zba, zstride);
    if (s_cur && s_cur->used && s_cur->fba == fba &&
        s_cur->fmt == (s_ge->fbfmt & 3) && s_cur->stride == stride && s_cur->gpu_valid &&
        (attached || depth_matches(s_cur->dep, zba, zstride, s_ge->fbfmt == 3u))) {
        if (!target_sync_cpu_writes(s_cur)) return 0;
        if (!attached && ((s_zbuf = ge_zbuf_ptr()) == NULL ||
                          (s_cur->dep->cpu_dirty && !depth_from_cpu(s_cur->dep)))) return 0;
        s_cur->lru = s_lru++;
        if (s_cpu_profile) s_cpu_profile_stats.target_fast_hits++;
        return 1;
    }
    if (s_cpu_profile) s_cpu_profile_stats.target_acquires++;
    if (s_nbatch) submit_pending();
    s_cur = target_acquire();
    return s_cur != NULL;
}

/* ---- texture cache (RAM textures, decoded by ge.c's reference sampler) ------------------- */

/* Source bytes of one texture level (level 0, or a mip level: same format and swizzle) of the
 * declared size tw x th, of which the GE reads at most 512 x 512 texels (ge_tex_fetch_size). */
static uint32_t tex_span_size(uint32_t bufw, int tw, int th) {
    uint32_t bpp_num;
    switch (s_ge->tex_fmt) {
        case 3: case 7: bpp_num = 32; break;   /* 8888 / CLUT32 */
        case 4: case 8: bpp_num = 4;  break;   /* CLUT4 / DXT1 */
        case 5: case 9: case 10: bpp_num = 8; break; /* CLUT8 / DXT3 / DXT5 */
        default: bpp_num = 16; break;
    }
    uint32_t stride = bufw ? bufw : (uint32_t)tw;
    uint32_t w = tw > 0 ? (uint32_t)ge_tex_fetch_size(tw) : 1u;
    uint32_t h = th > 0 ? (uint32_t)ge_tex_fetch_size(th) : 1u;
    uint64_t bytes;
    if (s_ge->tex_fmt >= 8 && s_ge->tex_fmt <= 10) {
        uint32_t blocks_per_row = stride / 4u ? stride / 4u : 1u;
        uint64_t last_block = ((uint64_t)(h - 1u) / 4u) * blocks_per_row +
                              ((uint64_t)(w - 1u) / 4u);
        bytes = (last_block + 1u) * (s_ge->tex_fmt == 8 ? 8u : 16u);
    } else if (s_ge->tex_swizzle) {
        /* Match ge.c::texel_offset for the last accessed texel. Swizzled storage is
         * padded in 8-row tiles, so stride*height can undercount short textures. */
        uint32_t texels_per_tile = 32u / bpp_num;
        uint32_t u = w - 1u, v = h - 1u;
        uint32_t tile_u = u / texels_per_tile;
        uint64_t tile_idx = (uint64_t)(v % 8u) * 4u
            + (uint64_t)(v / 8u) * ((stride * bpp_num / 32u) * 8u)
            + (tile_u % 4u) + (uint64_t)(tile_u / 4u) * 32u;
        bytes = tile_idx * 4u + (((u % texels_per_tile) * bpp_num) >> 3) +
                (bpp_num < 8u ? 1u : bpp_num >> 3);
    } else {
        /* The decoder advances by the aligned pitch and samples the full visible row.
         * Retain the trailing padding for a wide pitch and the visible tail for a narrow one. */
        const uint32_t pitch = ge_tex_row_bytes(stride, bpp_num);
        const uint64_t visible = ((uint64_t)w * bpp_num + 7u) / 8u;
        bytes = (uint64_t)(h - 1u) * pitch + (visible > pitch ? visible : pitch);
    }
    if (bytes > 4u << 20) bytes = 4u << 20;
    return (uint32_t)bytes;
}

static uint32_t tex_source_size(void) {
    return tex_span_size(s_ge->tex_bufw, s_ge->tex_w, s_ge->tex_h);
}

/* Source bytes of mip level `level` (1-7) of the current texture. */
static uint32_t tex_level_source_size(uint32_t level) {
    return tex_span_size(s_ge->tex_mip_bufw[level - 1u], 1 << s_ge->tex_mip_wlog2[level - 1u],
                         1 << s_ge->tex_mip_hlog2[level - 1u]);
}

static const uint8_t *tex_source_ptr(uint32_t addr, uint32_t bytes) {
    /* A source through a swizzled VRAM mirror has no single host pointer (#1049). It is
     * decoded through ge_decode_tex_rgba's piecewise copy, and its cache entry is kept
     * current by hook_vram_dirty, like any source this function cannot read. That is an
     * answered shape, not a boundary, so it is not reported as one. */
    if (sr_guest_span_hits_swizzled_vram_mirror(addr, bytes)) return NULL;
    if (!bytes || !sr_guest_span_readable_current(addr, bytes)) return NULL;
    /* SR_HOST maps VRAM mirrors, but a direct memcmp/copy may not cross the physical
     * 2 MiB wrap. Fall back to the exact decoder on that rare shape. */
    if (is_vram(addr) && (uint64_t)vram_off(addr) + bytes > 0x200000u) return NULL;
    return (const uint8_t *)SR_HOST(addr);
}

static uint64_t fnv64(uint64_t h, const void *data, size_t n) {
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

/* The FNV-1a step taken a 64-bit word at a time over `n` bytes, a multiple of 8: an eighth
 * of fnv64's dependent multiplies. Each step is a bijection of the running hash and, for a
 * given hash, of the word, so a change confined to any one word always changes the result. */
static uint64_t fnv64_words(uint64_t h, const void *data, size_t n) {
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i + 8u <= n; i += 8u) {
        uint64_t w;
        memcpy(&w, p + i, 8u);
        h ^= w;
        h *= 1099511628211ull;
    }
    return h;
}

static uint32_t tex_level_bytes(const TexEnt *e, uint32_t l) {
    return l ? e->mip_bytes[l - 1u] : e->bytes;
}

/* A shadow holds the source bytes of every level of an entry, level 0 first, so a notified
 * write that left the bytes as they were (a whole-cache writeback, say) revalidates a mip
 * chain as it does a single level. Fills `src` with each level's host pointer; returns the
 * shadow's size, or 0 when a level has no direct host view (tex_source_ptr). */
static uint32_t tex_shadow_sources(const TexEnt *e, const uint8_t **src) {
    uint32_t total = 0;
    for (uint32_t l = 0; l <= e->mip.max_level; l++) {
        if (!(src[l] = tex_source_ptr(l ? e->mip.addr[l - 1u] : e->addr, tex_level_bytes(e, l))))
            return 0;
        total += tex_level_bytes(e, l);
    }
    return total;
}

static uint64_t xs_now(void);

/* The hash of every source byte of an entry (tex_hash samples them). */
static uint64_t tex_full_hash(const TexEnt *e, const uint8_t *const *src) {
    uint64_t h = 1469598103934665603ull;
    for (uint32_t l = 0; l <= e->mip.max_level; l++) {
        const size_t n = tex_level_bytes(e, l), words = n & ~(size_t)7u;
        h = fnv64_words(h, src[l], words);
        h = fnv64(h, src[l] + words, n - words);
    }
    return h;
}

/* Whether every source byte of an entry lies in VRAM, where each guest store is notified. */
static int tex_ent_in_vram(const TexEnt *e) {
    for (int i = 0; i < e->range_n; i++)
        if (!is_vram((uint32_t)e->range_lo[i])) return 0;
    return 1;
}

static void tex_note_checked(TexEnt *e) { e->checked_run = ge_run_serial(); }

/* Whether an entry in main RAM is due to be compared with its source: the guest ran since the last
 * comparison, so it may have written it. This alone decides when a rewrite that came with no cache call
 * shows: at the next run of the GE that draws the texture, in every mode. What a PSP does while its texture cache
 * holds the old texels is not measured; a change of that rule belongs here. */
static int tex_check_due(const TexEnt *e) { return e->checked_run != ge_run_serial(); }

static int tex_shadow_matches(TexEnt *e) {
    const uint8_t *src[8];
    if (!s_tex_shadow_enabled || !e->shadow) return 0;
    uint32_t total = tex_shadow_sources(e, src);
    if (!total || total != e->shadow_bytes) return 0;
    uint64_t started = cpu_profile_now();
    s_cnt_shadow_checks++;
    if (s_cpu_profile) s_cpu_profile_stats.texture_shadow_checks++;
    int match = 1;
    for (uint32_t l = 0, off = 0; match && l <= e->mip.max_level; off += tex_level_bytes(e, l++))
        match = memcmp(e->shadow + off, src[l], tex_level_bytes(e, l)) == 0;
    uint64_t compared = total;
    if (match && s_ge->tex_fmt >= 4 && s_ge->tex_fmt <= 7) {
        compared += sizeof(e->shadow_clut);
        match = e->shadow_clut_valid && e->shadow_clut_fmt == s_ge->clut_fmt &&
                memcmp(e->shadow_clut, s_ge->clutram, sizeof(e->shadow_clut)) == 0;
    }
    s_cnt_shadow_bytes += compared;
    if (match) s_cnt_shadow_hits++; else s_cnt_shadow_misses++;
    if (s_cpu_profile) {
        s_cpu_profile_stats.texture_shadow_bytes += total;
        if (match) s_cpu_profile_stats.texture_shadow_hits++;
        cpu_profile_add(GEGPU_CPU_TEXTURE_SHADOW, started);
    }
    return match;
}

static unsigned long long s_cnt_tex_compared;   /* source bytes compared by tex_source_rewritten */

/* Whether the guest rewrote the source of a valid entry in main RAM with no notice (#5676): a store
 * through the uncached address needs no cache call on a PSP, and tex_hash sees only the bytes it
 * samples. The whole source is compared whenever that is due (tex_check_due), with no bound on the bytes: a bound
 * makes what is drawn last, the text and the menus, late, or on a still screen wrong for good. An entry
 * with no shadow compares its full hash. A source with no host pointer has nothing to compare and is
 * left as it is. */
static int tex_source_rewritten(TexEnt *e) {
    if (!tex_check_due(e) || tex_ent_in_vram(e)) return 0;
    const int shadowed = s_tex_shadow_enabled && e->shadow && e->shadow_gen == e->gen;
    if (!shadowed && !e->full_hash_valid) return 0;
    const uint8_t *src[8];
    const uint32_t bytes = tex_shadow_sources(e, src);
    if (!bytes) return 0;
    s_cnt_tex_compared += bytes;
    tex_note_checked(e);
    if (shadowed) return !tex_shadow_matches(e);
    const uint64_t started = cpu_profile_now();
    const int same = tex_full_hash(e, src) == e->full_hash;
    cpu_profile_add(GEGPU_CPU_TEXTURE_SHADOW, started);
    return !same;
}

static void tex_shadow_release(TexEnt *e) {
    if (!e->shadow) return;
    uint64_t heap_started = cpu_profile_now();
    free(e->shadow);
    if (s_cpu_profile) cpu_profile_add(GEGPU_CPU_HEAP, heap_started);
    s_tex_shadow_bytes -= e->shadow_bytes;
    e->shadow = NULL;
    e->shadow_bytes = 0;
    e->shadow_clut_valid = 0;
}

/* The entry's bytes were just decoded: keep a copy of them, or, with no copy (shadows off, the
 * bound reached, no memory), their hash. */
static void tex_shadow_store(TexEnt *e) {
    const uint8_t *src[8];
    e->full_hash_valid = 0;
    tex_note_checked(e);
    if (!e->bytes) return;
    uint32_t total = tex_shadow_sources(e, src);
    if (!total) {
        tex_shadow_release(e);          /* it holds an older content's bytes */
        return;
    }
    int keep = s_tex_shadow_enabled;
    if (keep && (!e->shadow || e->shadow_bytes != total)) {
        size_t retained = s_tex_shadow_bytes - e->shadow_bytes;
        uint8_t *replacement = NULL;
        if (retained + total <= TEX_SHADOW_MAX_BYTES) {
            uint64_t heap_started = cpu_profile_now();
            replacement = (uint8_t *)malloc(total);
            if (s_cpu_profile) cpu_profile_add(GEGPU_CPU_HEAP, heap_started);
        }
        if (replacement) {
            free(e->shadow);
            s_tex_shadow_bytes = retained + total;
            e->shadow = replacement;
            e->shadow_bytes = total;
        } else keep = 0;
    }
    if (!keep) {
        if (!tex_ent_in_vram(e)) { e->full_hash = tex_full_hash(e, src); e->full_hash_valid = 1; }
        return;
    }
    uint64_t memcpy_started = cpu_profile_now();
    for (uint32_t l = 0, off = 0; l <= e->mip.max_level; off += tex_level_bytes(e, l++))
        memcpy(e->shadow + off, src[l], tex_level_bytes(e, l));
    e->shadow_gen = e->gen;
    e->shadow_fmt = s_ge->tex_fmt;
    e->shadow_swizzle = s_ge->tex_swizzle;
    if (s_ge->tex_fmt >= 4 && s_ge->tex_fmt <= 7) {
        memcpy(e->shadow_clut, s_ge->clutram, sizeof(e->shadow_clut));
        e->shadow_clut_fmt = s_ge->clut_fmt;
        e->shadow_clut_valid = 1;
    } else {
        e->shadow_clut_valid = 0;
    }
    if (s_cpu_profile) {
        cpu_profile_add(GEGPU_CPU_MEMCPY, memcpy_started);
        s_cpu_profile_stats.memcpy_bytes += total +
            (e->shadow_clut_valid ? sizeof(e->shadow_clut) : 0u);
    }
}

static uint64_t tex_hash(void) {
    uint64_t profile_started = cpu_profile_now();
    uint32_t source_bytes = tex_source_size();
    uint64_t bytes = source_bytes;
    const uint8_t *p = tex_source_ptr(s_ge->tex_addr, source_bytes);
    if (!p) {
        cpu_profile_add(GEGPU_CPU_OBJECT_LOOKUP, profile_started);
        return 0;
    }
    uint64_t h = 1469598103934665603ull;
    h = fnv64_words(h, &bytes, sizeof(bytes));
    uint64_t step = bytes / 64; if (step < 16) step = 16;
    for (uint64_t off = 0; off + 16 <= bytes; off += step) h = fnv64_words(h, p + off, 16);
    if (bytes >= 16) h = fnv64_words(h, p + bytes - 16, 16);
    cpu_profile_add(GEGPU_CPU_OBJECT_LOOKUP, profile_started);
    return h;
}

/* Fold mip levels 1..max_level into a chain's content hash with tex_hash's sampling. A level
 * whose source the hash cannot read (tex_source_ptr) adds its size only; like level 0 it is
 * then kept current by hook_vram_dirty alone. */
static uint64_t tex_mip_hash(uint64_t h, const TexMipKey *mip, const uint32_t *level_bytes) {
    uint64_t profile_started = cpu_profile_now();
    for (uint32_t i = 0; i < mip->max_level; i++) {
        uint64_t bytes = level_bytes[i];
        h = fnv64_words(h, &bytes, sizeof(bytes));
        const uint8_t *p = tex_source_ptr(mip->addr[i], level_bytes[i]);
        if (!p) continue;
        uint64_t step = bytes / 64; if (step < 16) step = 16;
        for (uint64_t off = 0; off + 16 <= bytes; off += step) h = fnv64_words(h, p + off, 16);
        if (bytes >= 16) h = fnv64_words(h, p + bytes - 16, 16);
        else h = fnv64(h, p, (size_t)bytes);
    }
    cpu_profile_add(GEGPU_CPU_OBJECT_LOOKUP, profile_started);
    return h;
}

/* Palette identity for CLUT textures. This must be part of the cache KEY, not just the
 * content hash: particle systems (explosions, fire) draw one greyscale texture through
 * many palettes in a single frame. Keyed without the CLUT those draws alias one cache
 * entry and ping-pong it — a full CPU decode + GPU upload + queue wait on EVERY draw. */
static uint64_t clut_hash(void) {
    uint64_t profile_started = cpu_profile_now();
    uint64_t h = 1469598103934665603ull;
    h = fnv64_words(h, s_ge->clutram, sizeof(s_ge->clutram));
    h = fnv64(h, &s_ge->clut_fmt, sizeof(s_ge->clut_fmt));
    cpu_profile_add(GEGPU_CPU_OBJECT_LOOKUP, profile_started);
    return h;
}

static uint64_t s_texlru = 1;

/* ---- texture scaling: the scaled copy of a cache entry (tex_scale.h) --------------------- */

enum { XS_NONE = 0, XS_QUEUED, XS_READY };
/* Why an entry is offered again on a later hit: the job queue was full, or the copy did not fit
 * the budget (tried again at most once per present, and only when it could fit). */
enum { XS_RETRY_NONE = 0, XS_RETRY_QUEUE, XS_RETRY_BUDGET };
/* A copy no draw has bound for this many presents (one to two seconds) may be freed for another. */
#define XS_IDLE_PRESENTS 60u
/* Scaled copies stored per present: once this many bytes went up, the rest wait for the next
 * present (the first copy of a present is always stored, so a 16 MiB copy lands). This bounds
 * the renderer-thread cost of storing copies, which the guest's frame pacing sees. */
#define XS_UPLOAD_BYTES_PER_PRESENT (8u << 20)

/* The frame clock the copies age by: every present, GPU or CPU. */
static uint64_t xs_now(void) { return (uint64_t)s_cnt_present_gpu + (uint64_t)s_cnt_present_cpu; }

/* Free an entry's scaled image and give back its budget. The caller has drained every
 * command that could reference it (eviction, shutdown). */
static void tex_xs_free(TexEnt *e) {
    if (e->xs.set_af) vkFreeDescriptorSets(s_dev, s_dpool_tex, 1, &e->xs.set_af);
    if (e->xs.smp_af) vkDestroySampler(s_dev, e->xs.smp_af, NULL);
    if (e->xs.set) vkFreeDescriptorSets(s_dev, s_dpool_tex, 1, &e->xs.set);
    if (e->xs.smp) vkDestroySampler(s_dev, e->xs.smp, NULL);
    if (e->xs.words) vkDestroyImageView(s_dev, e->xs.words, NULL);
    if (e->xs.view) vkDestroyImageView(s_dev, e->xs.view, NULL);
    if (e->xs.img) vkDestroyImage(s_dev, e->xs.img, NULL);
    if (e->xs.mem) vkFreeMemory(s_dev, e->xs.mem, NULL);
    if (e->xs.bytes) nk_tex_scale_budget_give(e->xs.bytes);
    memset(&e->xs, 0, sizeof(e->xs));
}

/* Retired scaled copies (#2623): a copy reclaim takes from its entry, whose Vulkan objects a
 * recording already submitted, or the one still open, may sample. They are destroyed once every
 * recording up to `after` has finished (s_submit_done), which the renderer notes at its own fence
 * waits and polls at each present, so reclaiming never waits for the GPU. The budget is given back
 * when a copy retires: the budget counts the copies entries hold, and the retired ones' memory
 * (s_xs_retired_bytes) is gone a few submissions later. */
typedef struct {
    uint64_t after, bytes;
    VkImage img; VkDeviceMemory mem; VkImageView view, words;
    VkSampler smp, smp_af;
    VkDescriptorSet set, set_af;
} XsRetired;
/* At most one retired copy per cache entry at a time in practice: a copy retires only after 60
 * idle presents, and a retired one is gone a few submissions later. The texture descriptor pool
 * holds sets for this many besides the entries' own (gegpu_init). */
#define XS_RETIRE_MAX MAX_TEX
static XsRetired s_xs_retired[XS_RETIRE_MAX];
static int s_xs_retired_n;
static uint64_t s_xs_retired_bytes, s_xs_retired_peak, s_cnt_xs_retire_waits;

static void xs_retired_destroy(const XsRetired *r) {
    if (r->set_af) vkFreeDescriptorSets(s_dev, s_dpool_tex, 1, &r->set_af);
    if (r->smp_af) vkDestroySampler(s_dev, r->smp_af, NULL);
    if (r->set) vkFreeDescriptorSets(s_dev, s_dpool_tex, 1, &r->set);
    if (r->smp) vkDestroySampler(s_dev, r->smp, NULL);
    if (r->words) vkDestroyImageView(s_dev, r->words, NULL);
    if (r->view) vkDestroyImageView(s_dev, r->view, NULL);
    if (r->img) vkDestroyImage(s_dev, r->img, NULL);
    if (r->mem) vkFreeMemory(s_dev, r->mem, NULL);
}

/* Destroy the retired copies no recording can still sample. Nothing waits. */
static void tex_xs_retire_collect(void) {
    if (!s_xs_retired_n) return;
    submit_poll_done();
    int kept = 0;
    for (int i = 0; i < s_xs_retired_n; i++) {
        const XsRetired *r = &s_xs_retired[i];
        if (r->after <= s_submit_done) {
            xs_retired_destroy(r);
            s_xs_retired_bytes -= r->bytes;
        } else {
            s_xs_retired[kept++] = *r;
        }
    }
    s_xs_retired_n = kept;
}

/* Take entry `e`'s scaled copy off it and retire it behind every recording submitted or open now,
 * giving its budget back. Batches not yet recorded never sample it: tex_xs_reclaim submits them
 * first. With every retire slot taken by copies still in use on the GPU, the GE is drained once
 * (counted in retire_waits) so the oldest go. Returns 0, with `e` unchanged, only when that drain
 * fails. */
static int tex_xs_retire(TexEnt *e) {
    if (s_xs_retired_n == XS_RETIRE_MAX) tex_xs_retire_collect();
    if (s_xs_retired_n == XS_RETIRE_MAX) {
        if (!cmd_drain(GEGPU_BOUNDARY_LIFETIME)) return 0;
        s_cnt_xs_retire_waits++;
        tex_xs_retire_collect();
    }
    XsRetired *r = &s_xs_retired[s_xs_retired_n++];
    r->after = s_submit_serial + (s_cmd_slot ? 1u : 0u);   /* the open recording is submitted next */
    r->bytes = e->xs.bytes;
    r->img = e->xs.img; r->mem = e->xs.mem; r->view = e->xs.view; r->words = e->xs.words;
    r->smp = e->xs.smp; r->smp_af = e->xs.smp_af;
    r->set = e->xs.set; r->set_af = e->xs.set_af;
    s_xs_retired_bytes += r->bytes;
    if (s_xs_retired_bytes > s_xs_retired_peak) s_xs_retired_peak = s_xs_retired_bytes;
    if (e->xs.bytes) nk_tex_scale_budget_give(e->xs.bytes);
    memset(&e->xs, 0, sizeof(e->xs));
    return 1;
}

/* Retire entry `e`'s idle copy but keep its content generation; a later hit offers it again.
 * Returns 0, with `e` unchanged, when the copy could not be retired (tex_xs_retire). */
static int tex_xs_release(TexEnt *e) {
    const uint64_t serial = e->xs.serial;
    const int repl_factor = e->xs.repl_factor;   /* a retry sizes its room by them */
    const XsRepl repl = e->xs.repl;
    const uint64_t soft_serial = e->xs.soft_serial, soft_hash = e->xs.soft_hash;   /* not hashed again */
    const int soft_edge = e->xs.soft_edge;
    if (!tex_xs_retire(e)) return 0;
    e->xs.serial = serial;
    e->xs.repl_factor = repl_factor;
    e->xs.repl = repl;
    e->xs.soft_serial = soft_serial;
    e->xs.soft_hash = soft_hash;
    e->xs.soft_edge = soft_edge;
    e->xs.retry = XS_RETRY_BUDGET;
    return 1;
}

static int tex_xs_idle(const TexEnt *e, uint64_t now) {
    return e->xs.factor && e->xs.state != XS_QUEUED && now - e->xs.last_bound >= XS_IDLE_PRESENTS;
}

/* Bytes the idle copies hold, an upper bound counted once per present: a copy bound later in
 * the present stays counted, and tex_xs_reclaim checks again before it frees anything. */
static uint64_t s_xs_idle_present = UINT64_MAX, s_xs_idle_bytes;
static uint64_t tex_xs_idle_bytes(uint64_t now) {
    if (s_xs_idle_present != now) {
        s_xs_idle_bytes = 0;
        for (int i = 0; i < s_tex_n; i++)
            if (tex_xs_idle(&s_tex[i], now)) s_xs_idle_bytes += s_tex[i].xs.bytes;
        s_xs_idle_present = now;
    }
    return s_xs_idle_bytes;
}

static uint64_t tex_retire_copy_bytes(void);
static int tex_retire_collect(void);

/* Whether `need` more bytes fit the budget and `spare` beside it. A texture evicted from the cache
 * still counts its copy until it is destroyed (tex_entry_free), and a present destroys one step of
 * them. So when the budget is short, the oldest step goes now (#5937), if those the GPU has finished
 * with hold enough in all. Never more than one step: destroying textures blocks this thread
 * (TEX_EVICT_STEP), and the next draw or present takes the next one. Nothing waits: one a recording
 * can still sample keeps counting. */
static int tex_xs_fits(uint64_t need, uint64_t spare) {
    const uint64_t room = nk_tex_scale_config()->budget_bytes + spare;
    if (nk_tex_scale_budget_used() + need <= room) return 1;
    if (nk_tex_scale_budget_used() + need > room + tex_retire_copy_bytes()) return 0;
    return tex_retire_collect() && nk_tex_scale_budget_used() + need <= room;
}

/* The budget is short of `need` bytes for entry `keep`'s copy: free idle copies, the longest
 * idle first, until it fits with a quarter of the budget spare, so a change of scene frees many
 * copies at once. A copy bound in the last XS_IDLE_PRESENTS presents is never freed: when the
 * copies in use fill the budget, the new texture stays unscaled. Runs only inside tex_get, where
 * the state template is being rebuilt. It submits the batches recorded so far and retires each
 * freed copy behind them (tex_xs_retire): it never waits for the GPU, which before #2623 cost a
 * drain of 100 to 200 ms after a scene load at a high render scale. Returns 1 when `need` fits. */
static int tex_xs_reclaim(const TexEnt *keep, uint64_t need) {
    const uint64_t budget = nk_tex_scale_config()->budget_bytes;
    if (need > budget) return 0;
    if (tex_xs_fits(need, 0u)) return 1;
    const uint64_t now = xs_now();
    uint64_t idle = 0;
    for (int i = 0; i < s_tex_n; i++)
        if (&s_tex[i] != keep && tex_xs_idle(&s_tex[i], now)) idle += s_tex[i].xs.bytes;
    if (nk_tex_scale_budget_used() + need > budget + idle) return 0;
    if (!submit_pending()) return 0;
    const uint64_t spare = budget / 4u, goal = budget - spare > need ? budget - spare - need : 0;
    while (nk_tex_scale_budget_used() > goal) {
        TexEnt *v = NULL;
        for (int i = 0; i < s_tex_n; i++) {
            TexEnt *e = &s_tex[i];
            if (e != keep && tex_xs_idle(e, now) && (!v || e->xs.last_bound < v->xs.last_bound)) v = e;
        }
        if (!v || !tex_xs_release(v)) break;
        s_cnt_xs_reclaimed++;
    }
    s_xs_idle_present = UINT64_MAX;
    return nk_tex_scale_budget_used() + need <= budget;
}

/* Whether any scaled image can be made at all: xBRZ is on, a replacement pack is open, or soft
 * shadows are on. */
static int xs_enabled(void) { return s_xs_factor || s_repl != NULL || s_soft_on; }

/* The factor entry `e`'s copy has now: a replacement's, else the configured xBRZ factor
 * (0 when neither applies). */
static int tex_xs_factor(const TexEnt *e) {
    if (e->xs.repl_factor) return e->xs.repl_factor;
    return nk_tex_scale_factor_for(s_xs_factor, e->w, e->h);
}

/* Bytes entry `e`'s copy takes: a replacement's own size, else the texture's at its factor. */
static uint64_t tex_xs_need(const TexEnt *e) {
    if (e->xs.repl_factor) return nk_tex_scale_image_bytes(e->xs.repl.w, e->xs.repl.h, e->xs.repl.levels);
    const int f = tex_xs_factor(e);
    return 4u * nk_tex_scale_texels(e->w * f, e->h * f, e->mip.max_level + 1u);
}

/* The copy did not fit: draw unscaled, and try again on a hit in a later present. */
static void tex_xs_budget_wait(TexEnt *e) {
    e->xs.retry = XS_RETRY_BUDGET;
    e->xs.retry_present = xs_now();
    s_cnt_xs_budget_short++;
}

static void tex_gl_free(TexEnt *e);   /* glyph_gpu.inc */

/* GPU memory of an entry's levels 1.. (the chain beside level 0). */
static uint64_t tex_hm_bytes(const TexEnt *e) {
    return e->hm_levels > 1u ? 4u * (uint64_t)nk_tex_mips_chain_texels((uint32_t)e->w, (uint32_t)e->h) : 0u;
}

static void tex_hm_free(TexEnt *e) {
    if (e->hm_set) vkFreeDescriptorSets(s_dev, s_dpool_tex, 1, &e->hm_set);
    if (e->hm_smp) vkDestroySampler(s_dev, e->hm_smp, NULL);
    if (e->hm_view) vkDestroyImageView(s_dev, e->hm_view, NULL);
    s_hm_stats.bytes -= tex_hm_bytes(e);
    e->hm_set = VK_NULL_HANDLE; e->hm_smp = VK_NULL_HANDLE; e->hm_view = VK_NULL_HANDLE;
    e->hm_levels = 0u;
}

/* tex_get's index over the cache: open addressing on the entry key, each slot an entry number + 1
 * (0: empty), at most half full, so a lookup costs a few compares however full the cache is. A
 * slot names an entry by number and a hit compares that entry's whole identity, so a slot left
 * by an entry that went only costs a probe; eviction, which moves entries, rebuilds the index. */
#define TEX_IDX_BITS 11
#define TEX_IDX_CAP (1u << TEX_IDX_BITS)
_Static_assert(TEX_IDX_CAP >= 2u * MAX_TEX, "the texture index stays at most half full");
static int s_tex_idx[TEX_IDX_CAP];
static uint32_t s_tex_idx_used;

static uint32_t tex_index_home(uint64_t key) {
    return (uint32_t)((key * 0x9E3779B97F4A7C15ull) >> (64 - TEX_IDX_BITS));
}

static void tex_index_put_raw(int entry) {
    uint32_t i = tex_index_home(s_tex[entry].key);
    while (s_tex_idx[i]) i = (i + 1u) & (TEX_IDX_CAP - 1u);
    s_tex_idx[i] = entry + 1;
    s_tex_idx_used++;
}

static void tex_index_rebuild(void) {
    memset(s_tex_idx, 0, sizeof s_tex_idx);
    s_tex_idx_used = 0;
    for (int i = 0; i < s_tex_n; i++) tex_index_put_raw(i);
}

/* Index s_tex[entry], the entry tex_get is adding at s_tex_n. */
static void tex_index_put(int entry) {
    if (s_tex_idx_used + 1u > TEX_IDX_CAP / 2u) tex_index_rebuild();   /* drops the slots left behind */
    tex_index_put_raw(entry);
}

/* The entry for the current texture state: its key, level 0's address and buffer width (the key
 * folds the width into the address bits, so two textures can share it), and the mip key. */
static TexEnt *tex_index_find(uint64_t key, const TexMipKey *mip) {
    uint32_t i = tex_index_home(key);
    for (uint32_t probes = 0; probes < TEX_IDX_CAP; probes++, i = (i + 1u) & (TEX_IDX_CAP - 1u)) {
        const int s = s_tex_idx[i];
        if (!s) return NULL;
        if (s > s_tex_n) continue;
        TexEnt *e = &s_tex[s - 1];
        if (e->key == key && e->addr == s_ge->tex_addr && e->bufw == s_ge->tex_bufw &&
            memcmp(&e->mip, mip, sizeof(*mip)) == 0)
            return e;
    }
    return NULL;
}

/* Every object a cache entry holds, released once the GPU's work is retired (eviction, shutdown).
 * A handle the entry never made is skipped. */
#ifdef SR_GPU_COHERENCE_SELFTEST
static unsigned long s_selftest_tex_freed = 0;   /* tex_entry_free calls: the tex-evict cells' bound */
#endif
static void tex_entry_free(TexEnt *e) {
#ifdef SR_GPU_COHERENCE_SELFTEST
    s_selftest_tex_freed++;
#endif
    tex_shadow_release(e);
    if (e->set) vkFreeDescriptorSets(s_dev, s_dpool_tex, 1, &e->set);
    if (e->smp) vkDestroySampler(s_dev, e->smp, NULL);
    if (e->set_af) vkFreeDescriptorSets(s_dev, s_dpool_tex, 1, &e->set_af);
    if (e->smp_af) vkDestroySampler(s_dev, e->smp_af, NULL);
    tex_hm_free(e);
    if (e->words) vkDestroyImageView(s_dev, e->words, NULL);
    if (e->view) vkDestroyImageView(s_dev, e->view, NULL);
    if (e->img) vkDestroyImage(s_dev, e->img, NULL);
    if (e->mem) vkFreeMemory(s_dev, e->mem, NULL);
    tex_xs_free(e);
    tex_gl_free(e);
}

#ifdef SR_GPU_COHERENCE_SELFTEST
/* The coherence selftest's tex-evict-fail cell: the next eviction finds the retired list full and
 * the wait for the GPU fails. */
static int s_selftest_tex_evict_drain_fail = 0;
#endif

/* Eviction in small steps (#1296). A texture has a device allocation of its own, and destroying
 * one blocks this thread in the driver. A list runs on the scheduler thread and can stop for a
 * stronger guest thread only between two commands, so freeing a quarter of the full cache at one
 * draw, behind a wait for the GPU, held the game's sound thread past its queued audio.
 *
 * So a miss that finds the cache full takes the TEX_EVICT_STEP least recently used entries out of
 * it, and their objects wait here until every recording that may sample them has finished on the
 * GPU, as the retired scaled copies do. The list takes and gives back whole steps, so one eviction
 * destroys at most one. */
#define TEX_EVICT_STEP 8
#define TEX_RETIRE_MAX (8 * TEX_EVICT_STEP)
typedef struct { uint64_t after; TexEnt e; } TexRetired;
static TexRetired s_tex_retired[TEX_RETIRE_MAX];   /* oldest first: `after` never falls */
static int s_tex_retired_n;

/* Budget bytes the scaled copies of the retired textures hold that no recording can still sample. */
static uint64_t tex_retire_copy_bytes(void) {
    if (!s_tex_retired_n) return 0;
    submit_poll_done();
    uint64_t bytes = 0;
    for (int i = 0; i < s_tex_retired_n && s_tex_retired[i].after <= s_submit_done; i++)
        bytes += s_tex_retired[i].e.xs.bytes;
    return bytes;
}

/* Destroy the oldest retired step, if no recording can still sample it, and return how many
 * textures went. Nothing waits. */
static int tex_retire_collect(void) {
    if (!s_tex_retired_n) return 0;
    submit_poll_done();
    int n = 0;
    while (n < TEX_EVICT_STEP && n < s_tex_retired_n && s_tex_retired[n].after <= s_submit_done)
        tex_entry_free(&s_tex_retired[n++].e);
    s_tex_retired_n -= n;
    if (n) memmove(s_tex_retired, s_tex_retired + n, (size_t)s_tex_retired_n * sizeof(s_tex_retired[0]));
    return n;
}

/* Room in the retired list for one more step, or 0. Only a list the GPU has not caught up with
 * waits, and only for the recordings its oldest step needs. */
static int tex_retire_room(void) {
    (void)tex_retire_collect();
#ifdef SR_GPU_COHERENCE_SELFTEST
    if (s_selftest_tex_evict_drain_fail) { s_selftest_tex_evict_drain_fail = 0; return 0; }
#endif
    if (s_tex_retired_n <= TEX_RETIRE_MAX - TEX_EVICT_STEP) return 1;
    return cmd_wait_serial(s_tex_retired[TEX_EVICT_STEP - 1].after, GEGPU_BOUNDARY_LIFETIME) &&
           tex_retire_collect() == TEX_EVICT_STEP;
}

/* Take the TEX_EVICT_STEP least recently used entries out of the cache. The caller submits the
 * batches first, so the recordings submitted or open now are the last that can name them. Returns
 * 0, having evicted nothing, when the retired list is full and the GPU's work could not be
 * retired. */
static int tex_evict_lru(void) {
    if (!tex_retire_room()) return 0;
    /* The oldest entries, oldest first (the use stamps are unique), each swap-removed: the last
     * entry moves into its slot. */
    int victim[TEX_EVICT_STEP], k = 0;
    for (int i = 0; i < s_tex_n; i++) {
        const uint64_t lru = s_tex[i].lru;
        if (k == TEX_EVICT_STEP && lru > s_tex[victim[k - 1]].lru) continue;
        int at = k < TEX_EVICT_STEP ? k++ : k - 1;
        for (; at > 0 && s_tex[victim[at - 1]].lru > lru; at--) victim[at] = victim[at - 1];
        victim[at] = i;
    }
    for (int r = 0; r < k; r++) {
        const int v = victim[r], last = s_tex_n - 1;
        tex_shadow_release(&s_tex[v]);   /* host memory: no recording reads it */
        TexRetired *t = &s_tex_retired[s_tex_retired_n++];
        t->after = s_submit_serial + (s_cmd_slot ? 1u : 0u);   /* the open recording is submitted next */
        t->e = s_tex[v];
        s_tex[v] = s_tex[last];
        for (int q = r + 1; q < k; q++)
            if (victim[q] == last) victim[q] = v;   /* a later victim moved into the slot */
        s_tex_n--;
    }
    tex_index_rebuild();
    /* A recording that holds back half the list goes to the GPU now, without a wait, so that it is
     * finished by the time its step is wanted. */
    if (s_tex_retired_n >= TEX_RETIRE_MAX / 2 &&
        s_tex_retired[s_tex_retired_n - TEX_RETIRE_MAX / 2].after > s_submit_serial)
        (void)cmd_batch_flush();   /* a failure is reported there, and the upload that follows fails */
    return 1;
}

/* Copy one decoded level into mip level `level` of `img`. `lay` tracks the image layout
 * across the levels of one chain: level 0 moves every level to TRANSFER_DST (the old
 * contents are discarded) and the last level moves them all to SHADER_READ_ONLY. Each level
 * has its own staging reservation; a reservation that submits the open chain between two
 * levels leaves the barriers and copies in submission order on the one GE queue. */
static int tex_upload_at(VkImage img, VkImageLayout *lay, uint32_t level, int x, int y, int last,
                         const uint32_t *px, int w, int h) {
    VkDeviceSize upload_bytes = (VkDeviceSize)(uint32_t)w * (uint32_t)h * 4u;
    UploadReservation upload;
    if (!upload_reserve(upload_bytes, &upload)) return 0;
    uint64_t memcpy_started = cpu_profile_now();
    memcpy(upload.map, px, (size_t)upload_bytes);
    if (s_cpu_profile) {
        cpu_profile_add(GEGPU_CPU_MEMCPY, memcpy_started);
        s_cpu_profile_stats.memcpy_bytes += (uint64_t)upload_bytes;
    }
    /* After the reservation, which may begin the command buffer: the first level of an upload
     * moves the image out of the layout it was in (UNDEFINED for a decode, SHADER_READ_ONLY for a
     * host chain added to a decoded level 0). */
    to_layout(s_cmd, img, VK_IMAGE_ASPECT_COLOR_BIT, lay, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy bic = {0};
    bic.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    bic.imageSubresource.mipLevel = level;
    bic.imageSubresource.layerCount = 1;
    bic.imageOffset.x = x; bic.imageOffset.y = y;
    bic.imageExtent.width = (uint32_t)w; bic.imageExtent.height = (uint32_t)h; bic.imageExtent.depth = 1;
    bic.bufferOffset = upload.offset;
    vkCmdCopyBufferToImage(s_cmd, upload.buffer, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
    if (last)
        to_layout(s_cmd, img, VK_IMAGE_ASPECT_COLOR_BIT, lay, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    return upload_finish(&upload, SR_PERF_GE_TEXTURE_UPLOAD);
}

static int tex_upload_level(VkImage img, VkImageLayout *lay, uint32_t level, int last,
                            const uint32_t *px, int w, int h) {
    return tex_upload_at(img, lay, level, 0, 0, last, px, w, h);
}

#ifdef SR_GPU_COHERENCE_SELFTEST
/* The coherence selftest's texture-upload-failure cells: fail the upload once, right after
 * this level has been copied. UINT32_MAX = never; reset to it when the failure is taken. */
static uint32_t s_selftest_upload_fail_after = UINT32_MAX;
#endif

static int tex_mip_chain_supported(void);

static uint32_t log2_pow2(uint32_t v) {
    uint32_t l = 0;
    while (v > 1u) { v >>= 1; l++; }
    return l;
}

/* The texels level `level` of the current texture holds: its declared size, up to 512 a side. */
static void tex_level_size(uint32_t level, int *w, int *h) {
    *w = ge_tex_fetch_size(level ? 1 << s_ge->tex_mip_wlog2[level - 1u] : s_ge->tex_w);
    *h = ge_tex_fetch_size(level ? 1 << s_ge->tex_mip_hlog2[level - 1u] : s_ge->tex_h);
}

/* The image of a sheet (tex_sheet_upload): at most 8 levels of 512 columns, the 4096 that every
 * Vulkan device can hold, and a first row of 8 texels. */
static void tex_sheet_size(uint32_t levels, int *w, int *h) {
    int sum = 0, top = 0;
    for (uint32_t level = 0; level < levels; level++) {
        int lw, lh;
        tex_level_size(level, &lw, &lh);
        sum += lw;
        if (lh > top) top = lh;
    }
    *w = sum > 8 ? sum : 8;
    *h = top + 1;
}

/* The levels of a texture that no mip chain holds, side by side from row 1 on, each decoded through
 * ge.c's sampler (#6074). Row 0 says where each one is, as psp.frag sheet_level reads it. */
static int tex_sheet_upload(VkImage img, uint32_t levels) {
    VkImageLayout lay = VK_IMAGE_LAYOUT_UNDEFINED;
    uint32_t head[8] = {0};
    int x = 0;
    if (sr_perf_enabled) sr_perf_texture_cache(0);
    for (uint32_t level = 0; level < levels; level++) {
        int lw, lh;
        tex_level_size(level, &lw, &lh);
        const uint32_t wl = level ? s_ge->tex_mip_wlog2[level - 1u] : log2_pow2((uint32_t)s_ge->tex_w);
        const uint32_t hl = level ? s_ge->tex_mip_hlog2[level - 1u] : log2_pow2((uint32_t)s_ge->tex_h);
        head[level] = wl | (hl << 4) | ((uint32_t)x << 8);
        uint64_t decode_started = cpu_profile_now();
        uint64_t perf_decode_started = sr_perf_now_ns();
        if (level == 0u) ge_decode_tex_rgba(s_texscratch);
        else ge_decode_tex_level_rgba(level, s_texscratch);
        if (perf_decode_started)
            sr_perf_texture_decode(perf_decode_started,
                                   level ? tex_level_source_size(level) : tex_source_size());
        cpu_profile_add(GEGPU_CPU_TEXTURE_DECODE, decode_started);
        if (!tex_upload_at(img, &lay, 0u, x, 1, 0, s_texscratch, lw, lh)) return 0;
#ifdef SR_GPU_COHERENCE_SELFTEST
        if (level == s_selftest_upload_fail_after) {
            s_selftest_upload_fail_after = UINT32_MAX;
            return 0;
        }
#endif
        x += lw;
    }
    return tex_upload_at(img, &lay, 0u, 0, 0, 1, head, 8, 1);
}

/* A 64-bit hash of every decoded texel and the size: the chain cache's key. */
static uint64_t tex_hm_content_hash(const uint32_t *t, uint32_t w, uint32_t h) {
    const size_t n = (size_t)w * h;
    uint64_t x = 0x9E3779B97F4A7C15ull ^ (((uint64_t)w << 32) | h);
    size_t i = 0;
    for (; i + 2u <= n; i += 2u) {
        uint64_t v;
        memcpy(&v, t + i, sizeof(v));
        x = (x ^ v) * 0xFF51AFD7ED558CCDull;
        x ^= x >> 32;
    }
    if (i < n) { x = (x ^ t[i]) * 0xC4CEB9FE1A85EC53ull; x ^= x >> 29; }
    return x;
}

static void tex_hm_cache_clear(void) {
    for (int i = 0; i < HM_CACHE_SLOTS; i++) free(s_hm_cache[i].chain);
    memset(s_hm_cache, 0, sizeof(s_hm_cache));
    s_hm_cache_bytes = 0;
    s_hm_cache_clock = 0;
}

/* Keeps a copy of the chain just built (`texels` in s_hm_out), dropping the least recently used
   chains until it fits. A chain that cannot be kept is simply built again next time. */
static void tex_hm_cache_put(uint64_t hash, uint32_t w, uint32_t h, int alpha, size_t texels) {
    const size_t need = texels * sizeof(uint32_t);
    if (need > HM_CACHE_BYTES) return;
    int slot = -1;
    for (;;) {
        int free_slot = -1, old = -1;
        for (int i = 0; i < HM_CACHE_SLOTS; i++) {
            if (!s_hm_cache[i].chain) { if (free_slot < 0) free_slot = i; continue; }
            if (old < 0 || s_hm_cache[i].lru < s_hm_cache[old].lru) old = i;
        }
        if (free_slot >= 0 && s_hm_cache_bytes + need <= HM_CACHE_BYTES) { slot = free_slot; break; }
        if (old < 0) return;
        s_hm_cache_bytes -= s_hm_cache[old].texels * sizeof(uint32_t);
        free(s_hm_cache[old].chain);
        memset(&s_hm_cache[old], 0, sizeof(s_hm_cache[old]));
    }
    uint32_t *copy = (uint32_t *)malloc(need);
    if (!copy) return;
    memcpy(copy, s_hm_out, need);
    s_hm_cache[slot] = (HmCached){ hash, ++s_hm_cache_clock, w, h, alpha, texels, copy };
    s_hm_cache_bytes += need;
    if (s_hm_cache_bytes > s_hm_stats.cache_peak) s_hm_stats.cache_peak = s_hm_cache_bytes;
}

/* The entry whose level 0 s_texscratch holds: set by the decode in this tex_get call, cleared at
 * the start of each call, so a bind straight after a decode builds the chain from the texels just
 * decoded and any other bind decodes level 0 again. */
static const TexEnt *s_hm_scratch;

#ifndef SR_GPU_MIPS_MUTANT
#define SR_GPU_MIPS_MUTANT 0      /* gpu-mips-mutant only; never in a product build */
#endif

/* The build budget: chain builds run on the GE thread, the guest's, so the builds started in one
 * guest frame (between two guest flips, hm_now) stop once they have read HM_BUILD_BUDGET_TEXELS
 * level-0 texels. A draw past it binds level 0, as with the part off, and a later bind builds the
 * chain. The budget counts texels and guest frames, not time or host presents, because a chain
 * changes the frame the guest keeps: which draws bind one must be the same on every host and in
 * every deterministic run. Two 256x256 textures a frame took about 1.6 ms
 * on the measured host (82 million level-0 texels a second); one build may run past the budget
 * by its own size, and a kept chain or a hash alone is charged a sixteenth.
 * s_hm_budget_texels is a variable for gpu-mips-selftest's budget cell. */
#define HM_BUILD_BUDGET_TEXELS (2u * 256u * 256u)
static uint64_t s_hm_budget_texels = HM_BUILD_BUDGET_TEXELS;
static uint64_t s_hm_budget_frame = UINT64_MAX, s_hm_budget_used, s_hm_frame_ns;
static int tex_hm_objects(TexEnt *e);

/* The budget's and the streaming table's clock: guest flips (gegpu_note_guest_flip, from the
 * display's flip before the presenter's slot rule), not host presents, which a frame cap drops on
 * a wall-clock grid. The same guest run then opens the same windows on every host. */
static uint64_t s_hm_flips;

void gegpu_note_guest_flip(void) {
    ge_thread_gate(GE_THREAD_WAIT_PRESENT);
    s_hm_flips++;
}

static uint64_t hm_now(void) {
#if SR_GPU_MIPS_MUTANT == 4
    return xs_now();      /* gpu-mips-mutant 4: host presents, which the budget-tx cell refuses */
#else
    return s_hm_flips;
#endif
}

static int tex_hm_budget_left(void) {
    const uint64_t now = hm_now();
    if (now != s_hm_budget_frame) { s_hm_budget_frame = now; s_hm_budget_used = 0; s_hm_frame_ns = 0; }
    return s_hm_budget_used < s_hm_budget_texels;
}

/* Host time a build call spent since `t0`: the run's total, and this guest frame's, whose peak
 * the exit stamp reports (the most one frame's builds held the GE thread). */
static void tex_hm_spent(uint64_t t0) {
    const uint64_t d = SDL_GetTicksNS() - t0;
    s_hm_stats.build_ns += d;
    s_hm_frame_ns += d;
    if (s_hm_frame_ns > s_hm_stats.frame_peak_ns) s_hm_stats.frame_peak_ns = s_hm_frame_ns;
}

/* Streaming textures: a texture address whose contents are decoded anew in HM_STREAM_PRESENTS
 * guest frames in a row, each within HM_STREAM_GAP frames of the last (a movie drawn on a surface,
 * a palette fade, which makes a new entry at each step, a texture the game rewrites each frame),
 * would build a chain that is replaced before it is seen again. While it streams, contents bind
 * a chain only if the chain cache has theirs or they have been at a streaming address before
 * (s_hm_seen: a slot several textures share in turn is built as each comes back); contents new
 * to both keep level 0. A small table by address, the least recently decoded dropped first, and
 * a ring of the content hashes that were refused. */
#define HM_STREAM_SLOTS 64
#define HM_STREAM_PRESENTS 3u
#define HM_STREAM_GAP 2u
#define HM_SEEN_SLOTS 1024u
static struct { uint32_t addr; uint32_t streak; uint64_t last; } s_hm_stream[HM_STREAM_SLOTS];
static uint64_t s_hm_seen[HM_SEEN_SLOTS];
static uint32_t s_hm_seen_n;

static int tex_hm_seen(uint64_t hash) {
    const uint32_t n = s_hm_seen_n < HM_SEEN_SLOTS ? s_hm_seen_n : HM_SEEN_SLOTS;
    for (uint32_t i = 0; i < n; i++)
        if (s_hm_seen[i] == hash) return 1;
    return 0;
}

static void tex_hm_note_decode(uint32_t addr) {
    const uint64_t now = hm_now();
    int victim = 0;
    for (int i = 0; i < HM_STREAM_SLOTS; i++) {
        if (s_hm_stream[i].streak && s_hm_stream[i].addr == addr) {
            if (s_hm_stream[i].last == now) return;
            s_hm_stream[i].streak = now - s_hm_stream[i].last <= HM_STREAM_GAP ? s_hm_stream[i].streak + 1u : 1u;
            s_hm_stream[i].last = now;
            return;
        }
        if (!s_hm_stream[victim].streak) continue;
        if (!s_hm_stream[i].streak || s_hm_stream[i].last < s_hm_stream[victim].last) victim = i;
    }
    s_hm_stream[victim].addr = addr;
    s_hm_stream[victim].streak = 1u;
    s_hm_stream[victim].last = now;
}

static int tex_hm_streaming(uint32_t addr) {
    const uint64_t now = hm_now();
    for (int i = 0; i < HM_STREAM_SLOTS; i++)
        if (s_hm_stream[i].streak && s_hm_stream[i].addr == addr)
            return s_hm_stream[i].streak >= HM_STREAM_PRESENTS && now - s_hm_stream[i].last <= HM_STREAM_GAP;
    return 0;
}

/* Whether any of the `n` texels has alpha below 255 (a decode's cheap scan: the draw rule needs it
 * before the chain is built). */
static int tex_hm_any_alpha(const uint32_t *t, size_t n) {
    for (size_t i = 0; i < n; i++)
        if ((t[i] >> 24) != 0xFFu) return 1;
    return 0;
}

/* Entry `e`'s host chain, at the first bind after a decode that it applies to: level 0 from
 * s_texscratch (decoded again when this tex_get call's decode was not this entry's), then the
 * cached chain of the same contents, or one built now and kept. Uploads levels 1..hm_levels-1
 * and leaves the image in SHADER_READ_ONLY, as the decode did. A texture only through-mode
 * draws, unused alpha or a render target ever meets costs no build. `streaming`: the address is
 * streaming, so contents the cache does not hold and no streaming address has shown before are
 * noted and refused (returns 0 with e->hm_skip set).
 *
 * The uploads need no submit first: level 0's texels do not change, draws already recorded ran
 * before the transfer, and batches still pending are recorded after it, when the image is back
 * in SHADER_READ_ONLY. */
static int tex_hm_build(TexEnt *e, int streaming) {
    const uint64_t t0 = SDL_GetTicksNS();
    const uint32_t w = (uint32_t)e->w, h = (uint32_t)e->h;
    const uint64_t level0 = (uint64_t)w * h, light = level0 / 16u + 1u;
    if (s_hm_scratch != e) {
        ge_decode_tex_rgba(s_texscratch);
        s_hm_scratch = e;
        s_hm_stats.redecodes++;
    }
    const size_t texels = nk_tex_mips_chain_texels(w, h);
    const uint64_t hash = tex_hm_content_hash(s_texscratch, w, h);
    const uint32_t *chain = NULL;
    for (int i = 0; i < HM_CACHE_SLOTS; i++) {
        HmCached *c = &s_hm_cache[i];
        if (c->chain && c->hash == hash && c->w == w && c->h == h && c->texels == texels) {
            c->lru = ++s_hm_cache_clock;
            e->hm_alpha = c->alpha;
            chain = c->chain;
            s_hm_stats.reused++;
            s_hm_budget_used += light;
            break;
        }
    }
    if (!chain && streaming && !tex_hm_seen(hash)) {
        s_hm_seen[s_hm_seen_n++ % HM_SEEN_SLOTS] = hash;
        if (s_hm_seen_n >= 2u * HM_SEEN_SLOTS) s_hm_seen_n -= HM_SEEN_SLOTS;
        e->hm_skip = 1;
        s_hm_budget_used += light;
        tex_hm_spent(t0);
        return 0;
    }
    if (!chain) {
        s_hm_budget_used += level0;
        const uint32_t built = nk_tex_mips_build(&s_hm_curve, s_texscratch, w, h, s_hm_work, s_hm_out,
                                                 &e->hm_alpha);
        if (built + 1u != e->hm_levels) {
            tex_hm_spent(t0);
            return 0;
        }
        s_hm_stats.builds++;
        s_hm_stats.texels += texels;
        tex_hm_cache_put(hash, w, h, e->hm_alpha, texels);
        chain = s_hm_out;
    }
    VkImageLayout lay = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
#if SR_GPU_MIPS_MUTANT == 1
    /* gpu-mips-mutant 1: the first late build's order, a barrier before any reservation began a
     * command buffer (the deferred cell submits first, so it finds s_cmd closed). */
    to_layout(s_cmd, e->img, VK_IMAGE_ASPECT_COLOR_BIT, &lay, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
#endif
    size_t off = 0;
    for (uint32_t l = 1; l < e->hm_levels; l++) {
        const uint32_t lw = nk_tex_mips_dim(w, l), lh = nk_tex_mips_dim(h, l);
        if (!tex_upload_level(e->img, &lay, l, l + 1u == e->hm_levels, chain + off, (int)lw, (int)lh)) {
            /* Level 0 is intact; draws go on sampling it, and the next bind tries again. A failed
             * reservation records nothing, so only a level copied before it left the image in
             * TRANSFER_DST, in a command buffer that is still open. */
            if (lay != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL && s_cmd != VK_NULL_HANDLE)
                to_layout(s_cmd, e->img, VK_IMAGE_ASPECT_COLOR_BIT, &lay, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            tex_hm_spent(t0);
            return 0;
        }
        off += (size_t)lw * lh;
    }
    tex_hm_spent(t0);
    e->hm_ready = 1;
    return 1;
}

/* Decode the current texture's levels 0..levels-1 through ge.c's sampler and upload them. Chain
 * level L is max(1, w >> L) x max(1, h >> L), which tex_mip_chain_supported() checks is the level's
 * own TEXSIZE; any other levels make a sheet.
 * `hm`: the entry whose host chain (tex_mips.h) follows level 0, or NULL. The decode uploads
 * level 0 alone and marks the chain stale; tex_hm_build makes it at the first bind it applies to. */
static int tex_decode_upload(VkImage img, int w, int h, uint32_t levels, TexEnt *hm) {
    VkImageLayout lay = VK_IMAGE_LAYOUT_UNDEFINED;
    const int chain = hm && hm->hm_levels > 1u && levels == 1u;
    if (!tex_mip_chain_supported()) return tex_sheet_upload(img, levels);
    uint32_t *px = s_texscratch;
    if (sr_perf_enabled) sr_perf_texture_cache(0);
    for (uint32_t level = 0; level < levels; level++) {
        int lw = w >> level, lh = h >> level;
        if (lw < 1) lw = 1;
        if (lh < 1) lh = 1;
        uint64_t decode_started = cpu_profile_now();
        uint64_t perf_decode_started = sr_perf_now_ns();
        if (level == 0u) ge_decode_tex_rgba(px);
        else ge_decode_tex_level_rgba(level, px);
        if (perf_decode_started)
            sr_perf_texture_decode(perf_decode_started,
                                   level ? tex_level_source_size(level) : tex_source_size());
        cpu_profile_add(GEGPU_CPU_TEXTURE_DECODE, decode_started);
        if (!tex_upload_level(img, &lay, level, level + 1u == levels, px, lw, lh))
            return 0;
        px += lw * lh;
#ifdef SR_GPU_COHERENCE_SELFTEST
        if (level == s_selftest_upload_fail_after) {
            s_selftest_upload_fail_after = UINT32_MAX;
            return 0;
        }
#endif
    }
    if (chain) {
        hm->hm_ready = 0;
        hm->hm_skip = 0;
        hm->hm_alpha = tex_hm_any_alpha(s_texscratch, (size_t)w * (size_t)h);
        s_hm_scratch = hm;
        tex_hm_note_decode(s_ge->tex_addr);
#if SR_GPU_MIPS_MUTANT == 2
        /* gpu-mips-mutant 2: the eager build at every decode, which the deferred cell refuses. */
        if (!hm->hm_made) (void)tex_hm_objects(hm);
        if (hm->hm_set) (void)tex_hm_build(hm, 0);
#endif
    }
    return 1;
}

/* Whether TEXLEVEL mode `mode` picks the level of detail per fragment (automatic 0, slope 2):
 * psp.frag computes it (F_LODFRAG), and the sampler spans every level (#1373). */
static int tex_lod_per_fragment(uint32_t mode) {
    return mode == 0u || mode == 2u;
}

/* Sampler level of detail of one cache entry. With a mip chain (#1373) in a per-fragment
 * mode the shader passes the level of detail (textureLod), so the sampler spans levels 0 to
 * the highest. In constant mode the level of detail is fixed: ge_tex_level_pick's level, plus its blend
 * weight in 1/16 under TEXFILTER bit 1 (VK_SAMPLER_MIPMAP_MODE_LINEAR; the blend may differ
 * from ge.c's truncated sixteenths by one U8 step). Vulkan filters within a level by
 * minFilter above level of detail 0 and by magFilter otherwise, and ge.c shade() picks the
 * minification field for any level of detail above 0: a positive bias that still selects
 * level 0 samples at 0.25, which keeps nearest mipmap mode on level 0 and the minification
 * filter on. */
static void tex_sampler_lod(const TexMipKey *mip, VkSamplerCreateInfo *sci) {
    sci->mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    if (!mip->max_level) {
        /* maxLod=0 forces Vulkan's magnification filter even while minifying. Keep lambda
         * nonzero for minFilter selection while nearest mipmap mode remains at base level 0. */
        sci->maxLod = 0.25f;
        return;
    }
    if (mip->linear) sci->mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    if (tex_lod_per_fragment(mip->mode)) {
        sci->minLod = 0.0f;
        sci->maxLod = (float)mip->max_level;
        return;
    }
    int detail16 = (int)(mip->bias * 16.0f);
    uint32_t level = 0u;
    int frac = 0;
    ge_tex_level_pick(detail16, mip->linear ? 2u : 0u, mip->max_level, &level, &frac);
    float lod = (float)level + (float)frac / 16.0f;
    if (detail16 > 0 && lod == 0.0f) lod = 0.25f;
    sci->minLod = lod;
    sci->maxLod = lod;
}

/* The sampler of a cache entry with these filters, wrap modes and mip state. */
static void tex_sampler_info(int min_linear, int mag_linear, int clamp_u, int clamp_v,
                             const TexMipKey *mip, VkSamplerCreateInfo *sci) {
    memset(sci, 0, sizeof(*sci));
    sci->sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sci->magFilter = mag_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    sci->minFilter = min_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    tex_sampler_lod(mip, sci);
    sci->addressModeU = clamp_u ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_REPEAT;
    sci->addressModeV = clamp_v ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_REPEAT;
    sci->addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
}

/* `img_levels`: the image's levels, above `levels` (the view's) only for a host chain. `words` gets the view of the same levels
 * as words, or is NULL. */
static int tex_make(int w, int h, uint32_t levels, uint32_t img_levels, int min_linear, int mag_linear,
                    int clamp_u, int clamp_v, const TexMipKey *mip,
                    VkImage *img, VkDeviceMemory *mem, VkImageView *view, VkImageView *words, VkSampler *smp) {
    if (!make_image_levels((uint32_t)w, (uint32_t)h, img_levels > levels ? img_levels : levels,
                           VK_FORMAT_R8G8B8A8_UNORM,
                           VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, img, mem))
        return 0;
    /* Nothing the GPU uses yet: a failure frees what was made, and leaves no handle behind. */
    VkSamplerCreateInfo sci;
    tex_sampler_info(min_linear, mag_linear, clamp_u, clamp_v, mip, &sci);
    VkImageView worded = VK_NULL_HANDLE;
    const int viewed = make_view_levels(*img, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, levels, view);
    const int both = viewed && (!words || make_view_levels(*img, VK_FORMAT_R32_UINT, VK_IMAGE_ASPECT_COLOR_BIT, levels, &worded));
    if (words) *words = VK_NULL_HANDLE;
    if (both && vkCreateSampler(s_dev, &sci, NULL, smp) == VK_SUCCESS) {
        if (words) *words = worded;
        return 1;
    }
    fprintf(stderr, "gegpu: a texture's %s could not be made\n", both ? "sampler" : "view");
    if (both && words) vkDestroyImageView(s_dev, worded, NULL);
    if (viewed) vkDestroyImageView(s_dev, *view, NULL);
    vkDestroyImage(s_dev, *img, NULL);
    vkFreeMemory(s_dev, *mem, NULL);
    *img = VK_NULL_HANDLE; *mem = VK_NULL_HANDLE; *view = VK_NULL_HANDLE; *smp = VK_NULL_HANDLE;
    return 0;
}

/* Whether Texture filtering (ace.h) applies to a draw of the current state: tex_entry_set. */
static int tex_af_applies(void) {
    return s_ace_af && (tex_filter_variant(s_ge->tex_filter) & 2u) && !(s_ge->vtype & (1u << 23));
}
/* The set a draw binds for cache entry `e`. Ace Mode's texture filtering (ace.h) applies to a
 * draw that minifies linearly and is transformed: through-mode draws (HUDs, menus, text) and
 * nearest-filtered textures keep the guest's sampling exactly, and render targets and the
 * snapshot never come here. The anisotropic pair is made the first time it is needed; if it
 * cannot be, the draw keeps the plain set. */
static VkDescriptorSet tex_entry_set(TexEnt *e) {
    if (e->sheet || !tex_af_applies()) return e->set;   /* a sheet is read texel by texel, past any sampler */
    if (!e->set_af) {
        VkSamplerCreateInfo sci;
        tex_sampler_info(1, (tex_filter_variant(s_ge->tex_filter) & 1u) != 0,
                         s_ge->tex_wrap & 1, (s_ge->tex_wrap >> 8) & 1, &e->mip, &sci);
        sci.anisotropyEnable = VK_TRUE;
        sci.maxAnisotropy = (float)s_ace_af;
        if (vkCreateSampler(s_dev, &sci, NULL, &e->smp_af) != VK_SUCCESS) {
            e->smp_af = VK_NULL_HANDLE;
            ace_note_af_failure();
            return e->set;
        }
        e->set_af = make_descriptor(e->view, e->smp_af, s_dpool_tex);
        if (!e->set_af) {
            vkDestroySampler(s_dev, e->smp_af, NULL);
            e->smp_af = VK_NULL_HANDLE;
            ace_note_af_failure();
            return e->set;
        }
        s_cnt_af_samplers++;
    }
    return e->set_af;
}

/* The current texture's mip state; all zero unless ge_tex_mip_active(). */
static void tex_mip_key(TexMipKey *k) {
    const GeState *g = s_ge;
    memset(k, 0, sizeof(*k));
    if (!ge_tex_mip_active(g)) return;
    k->max_level = g->tex_max_level;
    k->mode = g->tex_level_mode;
    k->linear = (g->tex_filter >> 1) & 1u;
    /* The per-fragment modes take the bias from the push constants: one chain and sampler
     * serve every bias. */
    k->bias = tex_lod_per_fragment(k->mode) ? 0.0f : g->tex_lod_bias;
    /* ge.c's clut_index moves the levels of a CLUT4 or CLUT8 chain by the bit. */
    k->multi_clut = (g->tex_fmt == 4u || g->tex_fmt == 5u) ? g->tex_multi_clut & 1u : 0u;
    k->wlog2_0 = (uint8_t)log2_pow2((uint32_t)g->tex_w);
    k->hlog2_0 = (uint8_t)log2_pow2((uint32_t)g->tex_h);
    for (uint32_t i = 0; i < k->max_level; i++) {
        k->addr[i] = g->tex_mip_addr[i];
        k->bufw[i] = g->tex_mip_bufw[i];
        k->wlog2[i] = g->tex_mip_wlog2[i];
        k->hlog2[i] = g->tex_mip_hlog2[i];
    }
}

/* Whether the current state's mip levels fit one Vulkan mip chain and sampler (#1373). In
 * the automatic and slope modes psp.frag picks the level per fragment in the PSP's 1/16-level
 * arithmetic (ge.c tex_detail16, F_LODFRAG), so every mode fits. A chain halves every level
 * down to 1x1, while the GE takes each level's size from its own TEXSIZE: a level whose
 * size is not max(1, level-0 size >> level) on both axes, or more levels than a halving
 * chain of level 0 has, cannot be sampled from one mip chain. The levels of such a texture lie
 * side by side in one image instead (tex_sheet_upload, #6074). A state without mip levels, or one
 * drawn untextured, always fits. */
static int tex_mip_chain_supported(void) {
    const GeState *g = s_ge;
    if (!g->tex_enable || g->clear || !g->tex_addr || !ge_tex_mip_active(g)) return 1;
    if (g->tex_w <= 0 || g->tex_h <= 0) return 1;
    /* The image holds level 0's first 512 texels a side (ge_tex_fetch_size): no halving chain. */
    if (g->tex_w > GE_TEX_FETCH_MAX || g->tex_h > GE_TEX_FETCH_MAX) return 0;
    uint32_t wl = log2_pow2((uint32_t)g->tex_w), hl = log2_pow2((uint32_t)g->tex_h);
    if (g->tex_max_level > (wl > hl ? wl : hl)) return 0;
    for (uint32_t level = 1; level <= g->tex_max_level; level++) {
        if (g->tex_mip_wlog2[level - 1u] != (wl > level ? wl - level : 0u) ||
            g->tex_mip_hlog2[level - 1u] != (hl > level ? hl - level : 0u))
            return 0;
    }
    return 1;
}

/* A mip level inside a render target the GPU drew after its last readback would decode stale
 * guest VRAM: read that target back first, as build_state does for a level 0 it cannot bind. */
static void tex_mip_targets_readback(const TexMipKey *mip, const uint32_t *level_bytes) {
    for (uint32_t i = 0; i < mip->max_level; i++) {
        if (!is_vram(mip->addr[i])) {
            if (g_ge_ram_hi) (void)hook_ram_prepare(mip->addr[i], level_bytes[i]);
            continue;
        }
        uint32_t off = vram_off(mip->addr[i]), bytes = level_bytes[i];
        if (mip->addr[i] & 0x00200000u) vram_view_envelope(off, bytes, &off, &bytes);   /* a reordering view */
        for (int t = 0; t < MAX_TGT; t++) {
            Target *tg = &s_tgts[t];
            if (tg->used && tg->gpu_valid) (void)target_readback_span(tg, off, bytes);
        }
    }
}

/* Whether entry `e` (with `levels` mip levels) may be drawn from a scaled copy: texture
 * scaling is on, it is not a render target read back through the cache (s_tex_noscale), and no byte of
 * any level lies inside a render target, whose contents stay exactly as the GE drew them. An entry whose
 * levels do not halve is a sheet (tex_sheet_upload), which psp.frag reads by its own table: no copy
 * has one. A softened copy has one level. Checked when a copy is offered and again whenever one would be bound. */
static int tex_vram_meets_target(uint32_t addr, uint32_t bytes);

static int tex_xs_eligible(const TexEnt *e, uint32_t levels) {
    if (!xs_enabled() || s_tex_noscale || (levels != 1u && e->xs.soft)) return 0;
    if (e->sheet || !tex_xs_factor(e)) return 0;
    if (tex_vram_meets_target(e->addr, e->bytes)) return 0;
    for (uint32_t l = 1; l < levels; l++)
        if (tex_vram_meets_target(e->mip.addr[l - 1u], e->mip_bytes[l - 1u])) return 0;
    return 1;
}

/* The scaled copy is drawn only while it was made from the entry's current content: the same
 * content generation and the same guest content hash. A texture the guest rewrote, or that a
 * CPU write invalidated and a decode replaced, is drawn unscaled until its own copy lands. */
static int tex_xs_bindable(const TexEnt *e) {
#if defined(SR_GPU_COHERENCE_SELFTEST) && defined(NK_TEX_SCALE_MUTANT_SKIP_CONTENT_CHECK)
    /* the selftest's mutant: no state, serial or hash check, so any copy that exists, stale or not */
    return e->xs.factor != 0;
#else
    return e->xs.state == XS_READY && e->xs.made_serial == e->xs.serial &&
           e->xs.made_hash == e->hash;
#endif
}

static void tex_xs_collect(void);

static int log2_exact(int v) {
    int n = 0;
    if (v <= 0 || (v & (v - 1))) return -1;
    while ((1 << n) < v) n++;
    return n;
}

/* Print the pack's notes not yet shown, as they appear: a missing file or a PNG that will not
 * decode is found at its first use, long after the pack opened, and is named here rather than only
 * counted at exit. */
static void tex_repl_flush_notes(void) {
    char line[420];
    while (s_repl && nk_texrepl_diag_take(s_repl, line, sizeof(line)))
        fprintf(stderr, "TEX_REPLACE: note: %s\n", line);
}

/* The identity a pack names entry `e`'s current content by, hashed with `pack`'s hash kind and
 * ranges (texrepl.h): the GE state is the one the entry was just looked up with. 0 when the
 * texture has none: a size that is not a power of two, a format above 10, or a source
 * tex_source_ptr cannot read directly. */
static int tex_repl_identify(const NkTexRepl *pack, const TexEnt *e, NkTexReplId *id) {
    const int wl = log2_exact(e->w), hl = log2_exact(e->h);
    if (!pack || wl < 0 || hl < 0 || s_ge->tex_fmt > 10u) return 0;
    const uint32_t bytes = tex_source_size();
    const uint8_t *p = tex_source_ptr(e->addr, bytes);
    if (!p) return 0;
    memset(id, 0, sizeof(*id));
    id->addr = e->addr;
    id->format = s_ge->tex_fmt;
    id->dim = (uint32_t)wl | ((uint32_t)hl << 8);
    if (s_ge->tex_fmt & 4u) {
        /* PPSSPP's palette identity: the loaded palette bytes and the CLUTFORMAT word (texrepl.h). */
        uint32_t last = 0, max = 0;
        ge_clut_load_extent(&last, &max);
        id->clut_hash = nk_texrepl_clut_identity(s_ge->clutram, (uint32_t)sizeof(s_ge->clutram),
                                                 s_ge->clut_fmt, s_ge->tex_fmt, last, max);
    }
    id->hash = nk_texrepl_hash_texture(pack, p, bytes, e->addr, (int)s_ge->tex_bufw, e->w, e->h,
                                       s_ge->tex_fmt, 0);
    return 1;
}

/* The pack reader's limits are the scaler's: every image it decodes fits a copy. */
_Static_assert(NK_TEXREPL_MAX_DIM == NK_TEX_SCALE_MAX_DIM && NK_TEXREPL_MAX_LEVELS == NK_TEX_SCALE_MAX_LEVELS,
               "a texture pack's image limits are tex_scale.h's");
_Static_assert(NK_TEXREPL_LATTICE_MAX == 8, "psp.frag's scaled-copy factor has three bits");

/* The replacement pack's image for the current content of entry `e`, which has `levels` mip levels:
 * hashes the guest texture as the pack's own tools do (texrepl.h) and looks it up. On 1, `chain` is
 * pinned (give it back with nk_texrepl_unpin_chain), and `img` and `repl` say how the image is
 * stored and drawn, at any size:
 *   - for a texture the game gives mip levels (#3397), the copy gets as many, so the level of detail
 *     the game selects picks the same level of the copy. Level 0's name finds the image, and the
 *     levels it does not bring are made from its last one;
 *   - for a texture with one level that the game filters linearly when minified, an image that brings
 *     mip levels is drawn with them, as host mip chains are; otherwise with its level 0 alone.
 * Reads guest memory only through tex_source_ptr, so a source it cannot read directly is never
 * replaced. */
static int tex_repl_find(const TexEnt *e, uint32_t levels, NkTexReplChain *chain, NkTexScaleImage *img, XsRepl *repl) {
#ifdef NK_TEXREPL_MUTANT_NO_LOOKUP   /* the selftests' stub: no texture is ever found in the pack */
    (void)e; (void)levels; (void)chain; (void)img; (void)repl;
    return 0;
#endif
    NkTexReplId id;
    if (!tex_repl_identify(s_repl, e, &id)) return 0;
    const int minified = (tex_filter_variant(s_ge->tex_filter) & 2u) != 0;
    const int found = nk_texrepl_lookup_chain(s_repl, &id, levels > 1u ? (int)levels : minified ? NK_TEXREPL_MAX_LEVELS : 1,
                                              chain);
    tex_repl_flush_notes();
    if (!found) return 0;
    memset(img, 0, sizeof(*img));
    img->w = chain->level[0].w;
    img->h = chain->level[0].h;
    img->given = img->levels = chain->levels;
    for (int l = 0; l < chain->levels; l++) img->px[l] = chain->level[l].rgba;
    /* chain->levels is never more than the image's size has (nk_texrepl_lookup_chain), or no copy could be
     * made of it. An image smaller than the texture has fewer levels; the sampler then stays on its last. */
    while (img->levels < (int)levels && (img->w > img->h ? img->w : img->h) >> img->levels) img->levels++;
    img->factor = nk_texrepl_lattice(img->w, img->h, chain->cover_w, chain->cover_h);
    *repl = (XsRepl){ img->w, img->h, img->levels, chain->cover_w, chain->cover_h, levels == 1u && img->levels > 1 };
    return 1;
}

/* Texture replacement (#1880), read once when the renderer starts. The launch line's texpack=on
 * (src/rt/ace.h) turns it on and SR_TEX_REPLACE names the pack's folder or ZIP; the launcher exports
 * both, and SR_TEX_REPLACE empty unless the line carries texpack=on, so an inherited value cannot opt
 * a launch in. SR_TEX_REPLACE_BUDGET_MB (1 to 8192, default 256) bounds the decoded images kept. An
 * authentic run, or an Enhanced or Ace run without texpack=on, names the request and reads no pack.
 * Replacement changes the committed frame, so it is guest-visible (docs/ENHANCEMENT_CONTRACT.md,
 * section 11.3.4) and says so at start. A pack that cannot be read (gone, unreadable, not a regular
 * file), whose textures.ini or ZIP is malformed, or whose [games] list names other games only, is
 * refused whole: one TEX_REPLACE: refused line names why (the pack by its last path component only),
 * the report names texpack unavailable, and the run goes on unreplaced, never waiting on the pack.
 * An image that cannot be used later is skipped on its own, noted, and counted in the exit line's
 * skipped=. */
static void tex_repl_init(int enhanced) {
    s_repl = NULL;
    /* Read through the wide environment on Windows: the player names the folder in UTF-8 and the
     * launcher passes it as UTF-16, which the narrow getenv would turn into code-page bytes. */
    static char dir[4096];
    const int named = nk_platform_env_utf8("SR_TEX_REPLACE", dir, sizeof(dir));
    const int wanted = enhanced && ace_requested()->texpack;
    if (named == 0 || (named > 0 && !dir[0])) {
        if (wanted) {
            fprintf(stderr, "TEX_REPLACE: refused (texpack=on, but SR_TEX_REPLACE names no pack)\n");
            ace_feature_unavailable(ACE_FEATURE_TEXPACK, "no pack folder was named");
        }
        return;
    }
    if (!enhanced) {
        fprintf(stderr, "TEX_REPLACE: off (texture replacement needs Enhanced or Ace)\n");
        return;
    }
    if (!wanted) {
        fprintf(stderr, "TEX_REPLACE: off (the launch line does not carry texpack=on)\n");
        return;
    }
    if (named < 0) {
        fprintf(stderr, "TEX_REPLACE: refused (SR_TEX_REPLACE is longer than %u bytes or not valid text); "
                        "the game runs without the pack\n", (unsigned)(sizeof(dir) - 1u));
        ace_feature_unavailable(ACE_FEATURE_TEXPACK, "the pack folder's name could not be read");
        return;
    }
    uint64_t budget = 0;
    const char *mb = getenv("SR_TEX_REPLACE_BUDGET_MB");
    if (mb && mb[0]) {
        char *end = NULL;
        const unsigned long v = strtoul(mb, &end, 10);
        if (!end || *end || mb[0] < '0' || mb[0] > '9' || v < 1ul || v > 8192ul) {
            fprintf(stderr, "TEX_REPLACE: refused (SR_TEX_REPLACE_BUDGET_MB takes 1 to 8192); "
                            "the game runs without the pack\n");
            ace_feature_unavailable(ACE_FEATURE_TEXPACK, "SR_TEX_REPLACE_BUDGET_MB takes 1 to 8192");
            return;
        }
        budget = (uint64_t)v << 20;
    }
    char err[200];
    s_repl = nk_texrepl_open(dir, budget, err, sizeof(err));
    if (!s_repl) {
        fprintf(stderr, "TEX_REPLACE: refused (%s); the game runs without the pack\n", err);
        ace_feature_unavailable(ACE_FEATURE_TEXPACK, "the texture pack was refused");
        return;
    }
    /* The player checks the pack's [games] list when it is chosen and before the launch; the
     * runtime checks it again against the run's own disc, so a textures.ini swapped in between is
     * not used for a game it does not name. A pack that names no game does not say, and is read. */
    const char *disc = getenv("SR_DISC_ID");
    if (nk_texrepl_names_game(s_repl, disc) == 0) {
        fprintf(stderr, "TEX_REPLACE: refused (its textures.ini [games] names other games only, not %s); "
                        "the game runs without the pack\n",
                disc && disc[0] ? disc : "this run, which has no SR_DISC_ID");
        ace_feature_unavailable(ACE_FEATURE_TEXPACK, "the texture pack is for other games");
        nk_texrepl_close(s_repl);
        s_repl = NULL;
        return;
    }
    ace_confirm(ACE_FEATURE_TEXPACK);
    /* The copies' VRAM is the scaled-copy budget, which a refused texture-scaling request leaves at 0. */
    if (!nk_tex_scale_config()->budget_bytes) {
        NkTexScaleConfig c = *nk_tex_scale_config();
        c.budget_bytes = nk_tex_scale_default_budget_bytes();
        nk_tex_scale_configure(&c);
    }
    static const char *const kind[] = { "quick", "xxh32", "xxh64" };
    fprintf(stderr, "TEX_REPLACE: on (hash=%s, entries=%llu, notes=%llu, budget_mb=%llu)\n",
            kind[nk_texrepl_hash_kind(s_repl)], (unsigned long long)nk_texrepl_entry_count(s_repl),
            (unsigned long long)nk_texrepl_diag_count(s_repl),
            (unsigned long long)((budget ? budget : (uint64_t)NK_TEXREPL_DEFAULT_BUDGET_MB << 20) >> 20));
    fprintf(stderr, "TEX_REPLACE: guest-visible (contract section 11.3.4): each present commits the frame, "
                    "with the pack's images in it, to guest VRAM\n");
    tex_repl_flush_notes();
}

static void tex_repl_shutdown(void) {
    if (!s_repl) return;
    tex_repl_flush_notes();
    NkTexReplStats st;
    nk_texrepl_stats(s_repl, &st);
    fprintf(stderr, "TEX_REPLACE: exit (lookups=%llu, hits=%llu, misses=%llu, left_alone=%llu, "
                    "queued=%llu, bound_draws=%llu, loaded=%llu, load_failed=%llu, skipped=%llu, over_budget=%llu, "
                    "evicted=%llu, cache_peak_mb=%llu, decode_ms=%llu)\n",
            (unsigned long long)st.lookups, (unsigned long long)st.hits, (unsigned long long)st.misses,
            (unsigned long long)st.left_alone, (unsigned long long)s_cnt_repl_queued,
            (unsigned long long)s_cnt_repl_bound, (unsigned long long)st.loaded,
            (unsigned long long)st.load_failed, (unsigned long long)st.skipped, (unsigned long long)st.over_budget,
            (unsigned long long)st.evicted,
            (unsigned long long)(st.cache_peak >> 20), (unsigned long long)(st.decode_ns / 1000000ull));
    nk_texrepl_close(s_repl);
    s_repl = NULL;
}

/* ---- Texture dump (#1880) ---------------------------------------------------------------------
 * A dump the player starts and stops from the pause menu (Settings > Dump textures, gui.c), in an
 * Enhanced or Ace run: every texture the game draws while it is on is written, each level once,
 * as a PNG named the way the folder's own pack names it (nk_texrepl_file_key: "<16 hex cache
 * key><8 hex hash>.png", the address dropped under ignoreAddress, and "..._<level>.png" for mip
 * levels), into the folder gui.c names (<user data>/texdump/<disc ID>). A textures.ini that the
 * folder did not have is written first ("hash = quick"), and the folder is then read as a pack
 * (nk_texrepl_open) whose hash kind, ranges and ignoreAddress name the files, so the folder, with
 * its images enlarged, loads as a pack that lists what was dumped. Nothing the guest can observe
 * changes: a texture is decoded from guest memory into a host buffer of its own and written to
 * disk. Skipped and counted: render targets sampled as textures and movie pictures
 * (sr_video_frame_recent), which are frames, not loaded textures, and textures with no pack
 * identity. Files are compressed PNGs (sr_png_encode_rgba) published without ever replacing a
 * file (sr_file_publish_new_tagged), so an image the player is enlarging in place is kept. The one
 * exception is a mip level's file the dump wrote itself that holds an outdated level: a mip
 * level's file is named for level 0's content, so it is checked and replaced
 * (tex_dump_refresh_level); any file the player made or changed is still kept.
 *
 * Threads: the guest thread decides (skips, names, bounds) and decodes each level from guest
 * memory into a host buffer of the job's own; the encode and the write run on the texture
 * scaler's workers as work jobs (tex_scale.h, nk_tex_scale_submit_work), so the guest thread never
 * waits for either. Their results are taken back on the guest thread (tex_dump_collect: at each
 * look, at each present, and when the row is read) and only then counted. A job reads only its
 * own buffer and path and writes only its own file (and reads that file, for a mip level's
 * check). A level is offered to the workers only when nk_tex_scale_can_submit_work says the
 * queue has room; when it has none the level is not
 * dropped: it is counted (queue_full), said once a stretch, and the texture is looked at again
 * on its next draw. A file that is being written is not offered twice.
 *
 * Bounds, each saying so in the log and on the row when it stops the dump:
 * SR_TEX_DUMP_BUDGET_MB (1 to 65536, default 4096) for the bytes a run writes and
 * SR_TEX_DUMP_MAX_FILES (1 to 1000000, default 20000) for its files; the first file that cannot
 * be written (a full disk included) stops it too. A file still being written holds its largest
 * possible size (sr_png_encode_bound) of the budget, and a place under the file limit, until it is
 * taken back; a level that does not fit beside those waits for its next draw while any file is
 * being written, and stops the dump when none is. An address whose content is new in
 * TEX_DUMP_CHURN_RUN presents in a row (a gap of at most TEX_DUMP_CHURN_GAP presents between
 * them) is a movie or an animation drawn as a texture: it is no longer dumped, with one note,
 * while every other address goes on, until its content has held still for TEX_DUMP_CHURN_QUIET
 * presents (a font cache that has finished typing, a streaming slot that settled). A texture
 * skipped as a movie picture or for its changing address is looked at again once that ends. */
#define TEX_DUMP_DEFAULT_BUDGET_MB 4096u
#define TEX_DUMP_EXIT_WAIT_MS 10000u   /* the end of a run waits this long for the files being written */
#define TEX_DUMP_DEFAULT_MAX_FILES 20000u
#define TEX_DUMP_MAX_FILES_LIMIT 1000000u
#define TEX_DUMP_CHURN_RUN 30u
#define TEX_DUMP_CHURN_GAP 4u
#define TEX_DUMP_CHURN_QUIET 300u
#define TEX_DUMP_CHURN_SLOTS 256

typedef enum {
    TEX_DUMP_GOING = 0,
    TEX_DUMP_STOP_BUDGET,   /* the run's: stays stopped when the dump is turned on again */
    TEX_DUMP_STOP_COUNT,    /* the run's, likewise */
    TEX_DUMP_STOP_WRITE     /* turning the dump on again tries again */
} TexDumpStop;
static const char *const s_dump_stop_why[] = {
    "",
    "the run's dump budget is used up",
    "the run's file limit is reached",
    "a file could not be written",
};
static const char *const s_dump_stop_knob[] = { "", ", SR_TEX_DUMP_BUDGET_MB", ", SR_TEX_DUMP_MAX_FILES", "" };

/* One address the dump has written new content for: in how many presents in a row, and when last. */
typedef struct {
    uint32_t addr, run;
    uint64_t last;
    int used, off;
} TexDumpChurn;

/* One level handed to the workers: the guest thread fills it, a worker encodes and writes it
 * (tex_dump_job_run), and the guest thread takes the result back (tex_dump_collect). */
typedef struct TexDumpJob {
    uint32_t *rgba;                /* lw x lh, R in the low byte; freed by the worker */
    uint32_t w, h;
    uint64_t bound;                /* sr_png_encode_bound: the budget it holds until taken back */
    unsigned long tag;             /* unique among the jobs: its temp file names */
    int put;                       /* SR_PUBLISH_* (SR_PUBLISH_FAILED also when the encode failed) */
    int refresh;                   /* a mip level whose file is there: tex_dump_refresh_level */
    int stale_kept;                /* its outdated file could not be replaced and is kept */
    size_t len;                    /* the PNG's bytes */
    char path[SR_TEXDUMP_DIR_MAX + 64u];
} TexDumpJob;

typedef struct {
    NkTexRepl *names;              /* the folder read as a pack: its hash kind and ranges name files */
    char dir[SR_TEXDUMP_DIR_MAX];
    uint64_t serial;               /* new on every start */
    uint64_t budget, written_bytes;
    uint64_t reserved;             /* the bound of every file still being written */
    unsigned long long max_files;
    unsigned long long written, present, failed, skipped, changing, starts;
    unsigned long long queue_full; /* levels the workers' queue had no room for (looked at again) */
    unsigned long long churn_addrs;   /* addresses no longer dumped in this stretch */
    int on;
    int queue_noted;               /* the queue_full note was said in this stretch */
    int stale_noted;               /* the stale_kept note was said in this stretch */
    TexDumpStop stop;
    unsigned long tag;             /* the last job's tag */
    unsigned inflight;             /* jobs in flight[] */
    SDL_ThreadID owner;            /* the thread that draws (tex_dump_note): the one that may wait */
    TexDumpJob *flight[NK_TEX_SCALE_QUEUE];
    TexDumpChurn churn[TEX_DUMP_CHURN_SLOTS];
} TexDump;
static TexDump s_dump;
/* The decoded level being written: 512x512 texels at most (the GE's largest texture), allocated
 * when a dump first starts and freed at shutdown, so a run that never dumps holds none of it. */
#define TEX_DUMP_SCRATCH_TEXELS (512u * 512u)
static uint32_t *s_dumpscratch;

static void tex_dump_line(const char *what) {
    fprintf(stderr, "TEX_DUMP: %s (written=%llu, already_there=%llu, skipped=%llu, changing=%llu, failed=%llu, "
            "queue_full=%llu, writing=%u, mb=%llu)\n", what, s_dump.written, s_dump.present, s_dump.skipped,
            s_dump.changing, s_dump.failed, s_dump.queue_full, s_dump.inflight,
            (unsigned long long)(s_dump.written_bytes >> 20));
}

static void tex_dump_halt(TexDumpStop why) {
    s_dump.stop = why;
    char line[160];
    snprintf(line, sizeof(line), "stopped (%s%s)", s_dump_stop_why[why], s_dump_stop_knob[why]);
    tex_dump_line(line);
}

/* A worker, for a mip level (level 1 up) whose file is in the folder already: `png` (`len` bytes)
 * is the level as drawn now. A level's file is named for level 0's content, not its own, so the
 * game can change a level under the same name, and the file then holds an outdated level. It is
 * replaced only when it is the dump's own: a PNG at the level's size that, decoded and encoded
 * again, gives its own bytes back, as every file the dump wrote does (sr_png_encode_rgba is
 * deterministic). Any other file at the name is the player's (an enlarged image, or one another
 * program saved, at any size) and is kept as it is, as a file already there is. Returns
 * SR_PUBLISH_EXISTS when the file is kept (up to date, or not the dump's), SR_PUBLISH_WRITTEN when
 * it was replaced. The replacement is written whole to a temp file of its own and renamed over the
 * file, so the file is never seen half written. A replacement that cannot be made (the temp file
 * cannot be written, or the host refuses the rename, as Win32 does over a file the player marked
 * read-only or holds open) removes its temp file and keeps the old file, as it was before the
 * dump looked: SR_PUBLISH_EXISTS with `stale_kept` set, said once a stretch, never a stop of the
 * dump. A file the player saves between the check and the rename is replaced: the check and the
 * move are not one step. Touches only `j` and the file. */
static int s_dump_refuse_replace;   /* the selftest's stand-in for a rename the host refuses */
static int tex_dump_refresh_level(TexDumpJob *j, const uint8_t *png, size_t len) {
    FILE *fp = nk_fopen_utf8(j->path, "rb");
    if (!fp) return sr_file_publish_new_tagged(j->path, png, len, j->tag);   /* gone since the look: new again */
    /* Read one byte more than the dump can write for this size: a longer file is not the dump's. */
    const size_t cap = (size_t)j->bound + 1u;
    uint8_t *old = (uint8_t *)malloc(cap);
    const size_t n = old ? fread(old, 1, cap, fp) : 0u;
    fclose(fp);
    int put = SR_PUBLISH_EXISTS;
    uint32_t *px = NULL;
    uint8_t *again = NULL;
    size_t again_len = 0;
    int w = 0, h = 0;
    char why[96];
    if (!old) {
        put = SR_PUBLISH_FAILED;
    } else if ((n == len && memcmp(old, png, len) == 0) || n > (size_t)j->bound) {
        put = SR_PUBLISH_EXISTS;   /* up to date, or larger than the dump writes: kept */
    } else if (nk_texrepl_decode_png(old, n, 0, &px, &w, &h, why, sizeof(why)) && (uint32_t)w == j->w &&
               (uint32_t)h == j->h && sr_png_encode_rgba(px, j->w, j->h, &again, &again_len) && again_len == n &&
               memcmp(again, old, n) == 0) {
        /* The dump's own file, holding another level than the one drawn now: replaced. */
        char tmp[sizeof(j->path) + 48u];
        FILE *out = NULL;
        put = SR_PUBLISH_EXISTS;
        j->stale_kept = 1;
        if (snprintf(tmp, sizeof(tmp), "%s.tmp%lu.t%lu.r", j->path, nk_platform_process_id(), j->tag) <
            (int)sizeof(tmp))
            out = nk_fopen_utf8(tmp, "wbx");   /* only where no file is, as the publish's temp files are */
        if (out) {
            int ok = fwrite(png, 1, len, out) == len;
            if (fflush(out) != 0) ok = 0;
            if (fclose(out) != 0) ok = 0;
            if (ok && !s_dump_refuse_replace && nk_rename_utf8(tmp, j->path) == 0) {
                put = SR_PUBLISH_WRITTEN;
                j->stale_kept = 0;
            } else {
                nk_remove_utf8(tmp);
            }
        }
    }
    free(again);
    free(px);
    free(old);
    return put;
}

/* A worker: encode one level and publish it, never over a file that is there, except a mip
 * level's outdated file the dump wrote itself (tex_dump_refresh_level). Touches only `ctx`. */
static void tex_dump_job_run(void *ctx) {
    TexDumpJob *j = (TexDumpJob *)ctx;
    uint8_t *png = NULL;
    size_t len = 0;
    j->put = SR_PUBLISH_FAILED;
    j->len = 0;
    if (sr_png_encode_rgba(j->rgba, j->w, j->h, &png, &len) && len <= j->bound) {
        j->len = len;
        j->put = j->refresh ? tex_dump_refresh_level(j, png, len) : sr_file_publish_new_tagged(j->path, png, len, j->tag);
    }
    free(png);
    free(j->rgba);
    j->rgba = NULL;
}

/* Take back every job the workers have finished, on the guest thread, and count it: a file
 * written, one that was there already (kept as it is), or a failure, which stops the dump. */
static void tex_dump_collect(void) {
    void *ctx;
    while (s_dump.inflight && nk_tex_scale_take_work(tex_dump_job_run, &ctx)) {
        TexDumpJob *j = (TexDumpJob *)ctx;
        for (unsigned i = 0; i < s_dump.inflight; i++) {
            if (s_dump.flight[i] != j) continue;
            s_dump.flight[i] = s_dump.flight[--s_dump.inflight];
            s_dump.flight[s_dump.inflight] = NULL;
            break;
        }
        s_dump.reserved = j->bound > s_dump.reserved ? 0u : s_dump.reserved - j->bound;
        if (j->put == SR_PUBLISH_WRITTEN) {
            s_dump.written++;
            s_dump.written_bytes += j->len;
        } else if (j->put == SR_PUBLISH_EXISTS) {
            s_dump.present++;   /* made by someone else since the check, or a mip level's file kept: as it is */
            if (j->stale_kept && !s_dump.stale_noted) {
                s_dump.stale_noted = 1;
                fprintf(stderr, "TEX_DUMP: note: an outdated mip level file the dump wrote could not be replaced "
                                "(read-only or in use); it is kept as it is (already_there= counts it)\n");
            }
        } else {
            s_dump.failed++;
            if (s_dump.stop == TEX_DUMP_GOING) tex_dump_halt(TEX_DUMP_STOP_WRITE);
        }
        free(j->rgba);
        free(j);
    }
}

/* Whether a file at `path` is being written now. */
static int tex_dump_in_flight(const char *path) {
    for (unsigned i = 0; i < s_dump.inflight; i++)
        if (strcmp(s_dump.flight[i]->path, path) == 0) return 1;
    return 0;
}

/* A whole decimal number lo..hi from environment variable `name` into *out; unset or empty gives
 * `def`. Anything else (a sign, a space, another character, a value out of range) returns 0. */
static int tex_dump_env_number(const char *name, unsigned long long lo, unsigned long long hi,
                               unsigned long long def, unsigned long long *out) {
    const char *v = getenv(name);
    *out = def;
    if (!v || !v[0]) return 1;
    unsigned long long n = 0;
    for (const char *p = v; *p; p++) {
        if (*p < '0' || *p > '9') return 0;
        n = n * 10u + (unsigned long long)(*p - '0');
        if (n > hi) return 0;
    }
    if (n < lo) return 0;
    *out = n;
    return 1;
}

/* Replace every copy of folder `dir` in `text` with the folder's last component, so a refusal the
 * log and the row show names no user name and no full path. */
static void tex_dump_redact(char *text, size_t cap, const char *dir) {
    if (!text || !cap || !dir || !dir[0]) return;
    const char *leaf = dir;
    for (const char *p = dir; *p; p++)
        if ((*p == '/' || *p == '\\') && p[1] && p[1] != '/' && p[1] != '\\') leaf = p + 1;
    size_t leaf_n = strlen(leaf);
    while (leaf_n && (leaf[leaf_n - 1u] == '/' || leaf[leaf_n - 1u] == '\\')) leaf_n--;
    const size_t dir_n = strlen(dir);
    char out[512];
    size_t o = 0;
    const char *s = text, *hit;
    while ((hit = strstr(s, dir)) != NULL) {
        const size_t pre = (size_t)(hit - s);
        for (size_t i = 0; i < pre && o + 1u < sizeof(out); i++) out[o++] = s[i];
        for (size_t i = 0; i < leaf_n && o + 1u < sizeof(out); i++) out[o++] = leaf[i];
        s = hit + dir_n;
    }
    for (; *s && o + 1u < sizeof(out); s++) out[o++] = *s;
    out[o] = '\0';
    snprintf(text, cap, "%s", out);
}

static void tex_dump_shutdown(void);

const char *gegpu_texdump_unavailable(void) {
    return s_ready && g_ace_on ? NULL : "a texture dump needs Enhanced or Ace and the Vulkan renderer";
}

int gegpu_texdump_start(const char *dir, char *err, size_t err_cap) {
    char ebuf[200];
    if (!err || !err_cap) { err = ebuf; err_cap = sizeof(ebuf); }
    err[0] = '\0';
    ge_thread_gate(GE_THREAD_WAIT_STATE);
    if (s_dump.on) return 1;
    const char *unavailable = gegpu_texdump_unavailable();
    if (unavailable) {
        snprintf(err, err_cap, "%s", unavailable);
        return 0;
    }
    /* Checked as a texture pack folder is: strict UTF-8, a full path, shorter than a pack folder
       may be, and no device path. The reason names no part of the path. */
    const char *problem = sr_texdump_folder_problem(dir);
    if (problem) {
        snprintf(err, err_cap, "%s", problem);
        return 0;
    }
    unsigned long long mb = 0, files = 0;
    if (!tex_dump_env_number("SR_TEX_DUMP_BUDGET_MB", 1u, 65536u, TEX_DUMP_DEFAULT_BUDGET_MB, &mb)) {
        snprintf(err, err_cap, "SR_TEX_DUMP_BUDGET_MB takes a whole number from 1 to 65536");
        return 0;
    }
    if (!tex_dump_env_number("SR_TEX_DUMP_MAX_FILES", 1u, TEX_DUMP_MAX_FILES_LIMIT, TEX_DUMP_DEFAULT_MAX_FILES,
                             &files)) {
        snprintf(err, err_cap, "SR_TEX_DUMP_MAX_FILES takes a whole number from 1 to 1000000");
        return 0;
    }
    if (!s_dumpscratch && !(s_dumpscratch = (uint32_t *)malloc(sizeof(uint32_t) * TEX_DUMP_SCRATCH_TEXELS))) {
        snprintf(err, err_cap, "no memory for the dump");
        return 0;
    }
    if (!nk_platform_mkdir_p(dir)) {
        snprintf(err, err_cap, "the dump folder could not be made");
        return 0;
    }
    char ini[900];
    if (snprintf(ini, sizeof(ini), "%s/textures.ini", dir) >= (int)sizeof(ini)) {
        snprintf(err, err_cap, "the dump folder's path is too long");
        return 0;
    }
    if (!nk_platform_file_exists(ini)) {
        /* [games] names the game the launcher exports (SR_DISC_ID), when it reads as a disc ID, so
           the player knows the pack is this game's and refuses it for another. */
        char game[16] = "";
        const char *disc = getenv("SR_DISC_ID");
        size_t gn = 0;
        for (; disc && disc[gn] && gn + 1u < sizeof(game); gn++) {
            const char c = disc[gn];
            if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                  c == '-' || c == '_'))
                break;
            game[gn] = c;
        }
        if (!disc || disc[gn]) gn = 0;   /* another character, or longer than a disc ID */
        game[gn] = '\0';
        char text[512];
        int n = snprintf(text, sizeof(text),
                         "; Made by Nakagawa's texture dump. Each PNG is named after its texture. You can enlarge\n"
                         "; them up to %d pixels a side. Keep the names, then choose this folder as the game's\n"
                         "; texture pack.\n"
                         "[options]\nversion = 1\nhash = quick\n", NK_TEXREPL_MAX_DIM);
        if (n > 0 && n < (int)sizeof(text) && game[0]) n += snprintf(text + n, sizeof(text) - (size_t)n, "[games]\n%s = textures.ini\n", game);
        /* Published whole and never over an ini the player has made meanwhile (read below). */
        if (n <= 0 || n >= (int)sizeof(text) || sr_file_publish_new(ini, text, (size_t)n) == SR_PUBLISH_FAILED) {
            snprintf(err, err_cap, "the dump folder's textures.ini could not be written");
            return 0;
        }
    }
    char why[200];
    NkTexRepl *names = nk_texrepl_open(dir, 0, why, sizeof(why));
    if (!names) {
        tex_dump_redact(why, sizeof(why), dir);
        snprintf(err, err_cap, "the dump folder does not read as a pack (%s)", why);
        return 0;
    }
    snprintf(s_dump.dir, sizeof(s_dump.dir), "%s", dir);
    s_dump.names = names;
    s_dump.budget = (uint64_t)mb << 20;
    s_dump.max_files = files;
    s_dump.serial++;
    s_dump.starts++;
    s_dump.churn_addrs = 0;
    s_dump.queue_noted = 0;
    s_dump.stale_noted = 0;
    memset(s_dump.churn, 0, sizeof(s_dump.churn));
    if (s_dump.stop == TEX_DUMP_STOP_WRITE) s_dump.stop = TEX_DUMP_GOING;   /* the budget and file limit stay spent */
    s_dump.on = 1;
    /* A run that ends at SR_EXIT_AT_VBLANK skips atexit (and gegpu_shutdown): it finishes the dump
       through this hook, so the files still with the workers land and the exit line is printed. */
    sr_texdump_exit_hook(tex_dump_shutdown);
    static const char *const kind[] = { "quick", "xxh32", "xxh64" };
    fprintf(stderr, "TEX_DUMP: on (hash=%s, budget_mb=%llu, max_files=%llu; each texture drawn from now is written once)\n",
            kind[nk_texrepl_hash_kind(names)], mb, files);
    if (s_dump.stop) tex_dump_halt(s_dump.stop);
    return 1;
}

void gegpu_texdump_stop(void) {
    ge_thread_gate(GE_THREAD_WAIT_STATE);
    tex_dump_collect();   /* what is finished is counted in the line; the rest still lands, counted later */
    if (!s_dump.on) return;
    s_dump.on = 0;
    nk_texrepl_close(s_dump.names);
    s_dump.names = NULL;
    tex_dump_line("off");
}

int gegpu_texdump_row(void) {
    if (!s_ready || !g_ace_on) return 0;
    return s_dump.on ? 2 : 1;
}

/* Addresses cut off now: changing within the last TEX_DUMP_CHURN_QUIET presents. One that has held
 * still since is not counted, whether or not the game has drawn it again. */
static unsigned long long tex_dump_churn_live(void) {
    unsigned long long n = 0;
    for (int i = 0; i < TEX_DUMP_CHURN_SLOTS; i++) {
        const TexDumpChurn *c = &s_dump.churn[i];
        if (c->used && c->off && xs_now() - c->last <= TEX_DUMP_CHURN_QUIET) n++;
    }
    return n;
}

void gegpu_texdump_status(unsigned long long *saved, unsigned long long *changing, const char **stopped) {
    ge_thread_gate(GE_THREAD_WAIT_STATE);
    tex_dump_collect();
    if (saved) *saved = s_dump.written;
    if (changing) *changing = s_dump.on ? tex_dump_churn_live() : 0u;
    if (stopped) *stopped = s_dump.on && s_dump.stop ? s_dump_stop_why[s_dump.stop] : NULL;
}

/* Whether slot `c` is a better one to reuse than `pick`: a free slot first, then the address seen
 * longest ago that is still dumped (an address no longer dumped is kept while another can go). */
static int tex_dump_churn_victim(const TexDumpChurn *c, const TexDumpChurn *pick) {
    if (!pick) return 1;
    if (!pick->used) return 0;
    if (!c->used) return 1;
    if (pick->off != c->off) return pick->off;
    return c->last < pick->last;
}

/* Whether `addr` is no longer dumped: it was cut off, and its content was new within the last
 * TEX_DUMP_CHURN_QUIET presents. Changes nothing. */
static int tex_dump_churn_holds(uint32_t addr) {
    for (int i = 0; i < TEX_DUMP_CHURN_SLOTS; i++) {
        const TexDumpChurn *c = &s_dump.churn[i];
        if (c->used && c->addr == addr) return c->off && xs_now() - c->last <= TEX_DUMP_CHURN_QUIET;
    }
    return 0;
}

/* Whether `addr`, about to get a file for content new to the folder, is a movie or an animation
 * drawn as a texture: its content has been new in TEX_DUMP_CHURN_RUN presents in a row. New
 * contents in one present count once, so an address the game streams many textures through in
 * one frame is dumped whole. Returns 1 (skip) from the present that makes the run, and from then
 * on while its content keeps being new; once it has held still for TEX_DUMP_CHURN_QUIET presents
 * the address is dumped again, its run starting over. The table holds the TEX_DUMP_CHURN_SLOTS
 * addresses seen most recently. */
static int tex_dump_churning(uint32_t addr) {
    const uint64_t now = xs_now();
    TexDumpChurn *slot = NULL, *pick = NULL;
    for (int i = 0; i < TEX_DUMP_CHURN_SLOTS && !slot; i++) {
        TexDumpChurn *c = &s_dump.churn[i];
        if (c->used && c->addr == addr) { slot = c; break; }
        if (tex_dump_churn_victim(c, pick)) pick = c;
    }
    if (!slot) {
        if (pick->used && pick->off) s_dump.churn_addrs--;   /* a cut-off address gives way: no longer counted */
        memset(pick, 0, sizeof(*pick));
        pick->used = 1;
        pick->addr = addr;
        pick->run = 1u;
        pick->last = now;
        return 0;
    }
    if (slot->off) {
        if (now - slot->last <= TEX_DUMP_CHURN_QUIET) {
            slot->last = now;   /* new content again: still cut off */
            return 1;
        }
        slot->off = 0;
        slot->run = 1u;
        slot->last = now;
        s_dump.churn_addrs--;
        fprintf(stderr, "TEX_DUMP: note: the texture at 0x%08x has held still; it is dumped again\n", addr);
        return 0;
    }
    if (now == slot->last) return 0;
    slot->run = now - slot->last <= TEX_DUMP_CHURN_GAP ? slot->run + 1u : 1u;
    slot->last = now;
    if (slot->run < TEX_DUMP_CHURN_RUN) return 0;
    slot->off = 1;
    s_dump.churn_addrs++;
    fprintf(stderr, "TEX_DUMP: note: the texture at 0x%08x changes every frame (a movie or an animation); "
            "it is not dumped while it keeps changing\n", addr);
    return 1;
}

/* Entry `e` was just looked up and is about to be bound with the GE state it was looked up with:
 * write each of its `levels` levels that the folder does not hold yet. */
static void tex_dump_note(TexEnt *e, uint32_t levels) {
    if (!s_dump.on) return;
    /* The GE thread draws only while the runtime thread keeps off the GE, and it has stopped by
     * the time the end of the run gets here (sr_texdump_exit_finish), so it names no owner. */
    s_dump.owner = ge_thread_is_current() ? 0 : SDL_GetCurrentThreadID();
    tex_dump_collect();
    const int relook = e->dump_serial == s_dump.serial && e->dump_hash == e->hash;   /* counted once already */
    if (relook) {
        /* Looked at in this stretch. A skip for a reason that ends lasts only while it holds, so a
         * texture the game loads where a movie played, or into a slot that has settled, is not
         * lost for as long as the entry lives. */
        if (!e->dump_retry || sr_video_frame_recent(e->addr, e->bytes) || tex_dump_churn_holds(e->addr)) return;
    } else if (sr_video_frame_recent(e->addr, e->bytes)) {
        /* A movie picture is a frame, not a texture the game loaded. */
        e->dump_serial = s_dump.serial;
        e->dump_hash = e->hash;
        e->dump_retry = 1u;
        s_dump.skipped++;
        return;
    }
    e->dump_serial = s_dump.serial;
    e->dump_hash = e->hash;
    e->dump_retry = 0u;
    if (s_dump.stop) return;
    NkTexReplId id;
    /* A render target read back (s_tex_noscale) or sampled in place is a frame, not a texture the
     * game loaded. A zero hash is the name a pack gives every content at an address ("no data
     * hash"); a file by that name would replace whatever the game puts there, so such a texture is
     * skipped too. */
    if (s_tex_noscale || tex_vram_meets_target(e->addr, e->bytes) || !tex_repl_identify(s_dump.names, e, &id) || id.hash == 0u) {
        if (!relook) s_dump.skipped++;
        return;
    }
    const unsigned long long key = (unsigned long long)nk_texrepl_file_key(s_dump.names, &id);
    int churn_checked = 0;
    for (uint32_t level = 0; level < levels; level++) {
        char path[900];
        const int n = level ? snprintf(path, sizeof(path), "%s/%016llx%08x_%u.png", s_dump.dir, key, id.hash, level)
                            : snprintf(path, sizeof(path), "%s/%016llx%08x.png", s_dump.dir, key, id.hash);
        if (n <= 0 || n >= (int)sizeof(path)) {
            s_dump.failed++;
            tex_dump_halt(TEX_DUMP_STOP_WRITE);
            return;
        }
        if (tex_dump_in_flight(path)) continue;   /* being written or checked: counted when taken back */
        /* Level 0's file is named for its own content, so one there already holds it: kept and
         * counted. A mip level's is named for level 0's content, so it can hold an outdated level:
         * a worker checks it (tex_dump_refresh_level), under the same file limit and disk budget
         * as a new file. */
        const int refresh = nk_platform_file_exists(path);
        if (refresh && level == 0u) { s_dump.present++; continue; }
        const int lw = level ? ge_tex_fetch_size(1 << e->mip.wlog2[level - 1]) : e->w;
        const int lh = level ? ge_tex_fetch_size(1 << e->mip.hlog2[level - 1]) : e->h;
        const uint64_t bound = sr_png_encode_bound((uint32_t)lw, (uint32_t)lh);
        const uint64_t texels = (uint64_t)lw * (uint64_t)lh;
        if (!bound || texels > TEX_DUMP_SCRATCH_TEXELS) {
            s_dump.failed++;
            tex_dump_halt(TEX_DUMP_STOP_WRITE);
            return;
        }
        /* The file limit and the budget count the files still being written at their largest.
         * While one is, a level that does not fit waits for its next draw (they may come in
         * smaller); with none, the limit is reached and the dump stops. */
        if (s_dump.written + s_dump.inflight >= s_dump.max_files) {
            if (s_dump.inflight) { e->dump_retry = 1u; return; }
            tex_dump_halt(TEX_DUMP_STOP_COUNT);
            return;
        }
        if (s_dump.written_bytes + s_dump.reserved + bound > s_dump.budget) {
            if (s_dump.inflight) { e->dump_retry = 1u; return; }
            tex_dump_halt(TEX_DUMP_STOP_BUDGET);
            return;
        }
        /* Room on the workers' queue, asked before anything is changed, so a level that finds
         * none is not lost and does not count toward its address's run of new contents. */
        const uint64_t host = texels * 4u + bound + sizeof(TexDumpJob);
        if (s_dump.inflight >= NK_TEX_SCALE_QUEUE || !nk_tex_scale_can_submit_work(host)) {
            s_dump.queue_full++;
            e->dump_retry = 1u;   /* looked at again on its next draw */
            if (!s_dump.queue_noted) {
                s_dump.queue_noted = 1;
                fprintf(stderr, "TEX_DUMP: note: the workers' queue is full; a texture that finds it full is "
                                "written on a later draw (queue_full= counts each such level)\n");
            }
            return;
        }
        if (!churn_checked && !refresh) {   /* a level already in the folder is not new content */
            churn_checked = 1;
            if (tex_dump_churning(id.addr)) {
                e->dump_retry = 1u;   /* looked at again once the address holds still */
                s_dump.changing++;
                return;
            }
        }
        TexDumpJob *job = (TexDumpJob *)calloc(1, sizeof(*job));
        uint32_t *px = (uint32_t *)malloc((size_t)texels * sizeof(uint32_t));
        if (!job || !px) {
            free(job);
            free(px);
            s_dump.failed++;
            tex_dump_halt(TEX_DUMP_STOP_WRITE);
            return;
        }
        /* Decoded here, on the guest thread, from guest memory as it is now; the job holds its
         * own copy, so nothing a worker reads is guest memory or shared. */
        if (level == 0u) ge_decode_tex_rgba(s_dumpscratch);
        else ge_decode_tex_level_rgba(level, s_dumpscratch);
        memcpy(px, s_dumpscratch, (size_t)texels * sizeof(uint32_t));
        job->rgba = px;
        job->w = (uint32_t)lw;
        job->h = (uint32_t)lh;
        job->bound = bound;
        job->refresh = refresh;
        job->tag = ++s_dump.tag;
        if ((size_t)n >= sizeof(job->path)) {   /* the folder is under SR_TEXDUMP_DIR_MAX: not expected */
            free(job);
            free(px);
            s_dump.failed++;
            tex_dump_halt(TEX_DUMP_STOP_WRITE);
            return;
        }
        memcpy(job->path, path, (size_t)n + 1u);
        s_dump.flight[s_dump.inflight++] = job;
        s_dump.reserved += bound;
        if (!nk_tex_scale_submit_work(tex_dump_job_run, job, host)) {
            /* can_submit said there was room and only this thread submits: not expected, but
             * never silent. The level is looked at again on its next draw. */
            s_dump.flight[--s_dump.inflight] = NULL;
            s_dump.reserved -= bound;
            free(px);
            free(job);
            s_dump.queue_full++;
            e->dump_retry = 1u;
            return;
        }
        tex_dump_collect();   /* with sync on (or no worker), the job has run already */
    }
}

/* How long the end of a run waits for the files the workers are writing, and what the last end
 * could not wait for (a test shortens the one and reads the other). */
static uint32_t s_dump_exit_wait_ms = TEX_DUMP_EXIT_WAIT_MS;
static unsigned s_dump_exit_dropped;

static void tex_dump_shutdown(void) {
    /* The end of the run: gegpu_shutdown, or a stop that ends it with _Exit (which skips atexit)
     * through sr_texdump_exit_finish, which every such stop calls beside the recorder's finish;
     * whichever comes second finds nothing. Every file handed to the workers lands (or fails) and
     * is counted before the exit line: a test's hold is let go, and nothing new is queued once
     * the run is ending. The wait is bounded, so a worker that never finishes cannot hold the
     * exit: what is still being written then is said and counted in writing=, and a temp file
     * may be left beside it. A stop reached on a worker thread (none is: a job only encodes and
     * writes) or on a thread other than the one that draws must not wait for the workers or
     * touch the dump's state, so it says what it leaves and prints the line as it stands. The
     * stops come from HLE and display code, never from inside tex_scale.c, so none holds the
     * queue's lock here. */
    sr_texdump_exit_hook(NULL);
    /* The thread is tested whatever is in flight: with no file being written, the drawing thread
     * may still be inside tex_dump_note, using the names and the scratch. */
    if (nk_tex_scale_on_worker() || (s_dump.owner && s_dump.owner != SDL_GetCurrentThreadID())) {
        s_dump_exit_dropped = s_dump.inflight;
        if (s_dump.inflight)
            fprintf(stderr, "TEX_DUMP: note: the run ended on another thread; %u files being written are not "
                            "waited for\n", s_dump.inflight);
        if (s_dump.starts) tex_dump_line("exit");
        return;
    }
    if (s_dump.inflight) {
        nk_tex_scale_set_hold(0);
        if (!nk_tex_scale_wait_work(tex_dump_job_run, s_dump_exit_wait_ms))
            fprintf(stderr, "TEX_DUMP: note: the texture workers did not finish within %u ms of the end; the "
                            "files still being written are not waited for (writing= counts them)\n",
                    (unsigned)s_dump_exit_wait_ms);
        tex_dump_collect();
    }
    s_dump_exit_dropped = s_dump.inflight;
    gegpu_texdump_stop();
    if (s_dump.starts) tex_dump_line("exit");
    /* A job a worker still holds keeps its own memory (it is not freed here), so clearing the
     * dump's state cannot pull anything from under a worker. */
    memset(&s_dump, 0, sizeof(s_dump));
    free(s_dumpscratch);
    s_dumpscratch = NULL;
}

/* Soft shadows (Ace's shadow=soft, contract section 10.23), read once when the renderer starts, after the
 * replacement pack: on only in an Ace run whose line asks for shadow=soft and whose package
 * declared its shadow textures (nk_ace_soft_shadows_declare, called by generated code at start).
 * Otherwise the part says why it is unavailable and nothing below runs. Like a replacement, a
 * softened copy changes the committed frame, so it is guest-visible (section 11.3.13). */
static void tex_soft_init(void) {
    s_soft_on = 0;
    s_soft_confirmed = 0;
    s_cnt_soft_hashed = s_cnt_soft_matched = s_cnt_soft_queued = s_cnt_soft_bound = 0;
    if (!g_ace_on || ace_effective()->shadow != ACE_SHADOW_SOFT) return;
    if (!nk_ace_soft_shadows()->count) {
        ace_feature_unavailable(ACE_FEATURE_SHADOW, ACE_SOFT_SHADOW_NONE_DECLARED);
        return;
    }
    /* The copies' VRAM is the scaled-copy budget, which a refused texture-scaling request leaves at 0. */
    if (!nk_tex_scale_config()->budget_bytes) {
        NkTexScaleConfig c = *nk_tex_scale_config();
        c.budget_bytes = nk_tex_scale_default_budget_bytes();
        nk_tex_scale_configure(&c);
    }
    s_soft_on = 1;
    fprintf(stderr, "SOFT_SHADOWS: on (declared=%u, factor=%d, budget_mb=%llu)\n",
            (unsigned)nk_ace_soft_shadows()->count, NK_TEX_SOFT_FACTOR,
            (unsigned long long)(nk_tex_scale_config()->budget_bytes >> 20));
    const char *cv = getenv("SR_ACE_SHADOW_CANDIDATES");
    s_soft_candidates = cv && cv[0] == '1' && cv[1] == '\0';
    s_soft_candidates_full = 0;
    s_soft_seen.count = 0;
    if (s_soft_candidates)
        fprintf(stderr, "SOFT_SHADOWS: listing candidates (SR_ACE_SHADOW_CANDIDATES=1): one SOFT_SHADOW line "
                        "per distinct texture hashed\n");
}

/* One SOFT_SHADOW: candidate line for a content hashed for the first time in this run. */
static void tex_soft_candidate(uint32_t w, uint32_t h, const uint8_t digest[32]) {
    char line[128];
    const int first = nk_tex_soft_candidate_first(&s_soft_seen, digest);
    if (first < 0 && !s_soft_candidates_full) {
        s_soft_candidates_full = 1;
        fprintf(stderr, "SOFT_SHADOWS: candidates past %u distinct textures are not listed\n",
                (unsigned)NK_TEX_SOFT_CANDIDATES_MAX);
    }
    if (first > 0 && nk_tex_soft_candidate_line(line, sizeof(line), w, h, digest))
        fprintf(stderr, "%s\n", line);
}

static void tex_soft_shutdown(void) {
    if (!s_soft_on) return;
    fprintf(stderr, "SOFT_SHADOWS: exit (hashed=%llu, matched=%llu, queued=%llu, bound_draws=%llu)\n",
            (unsigned long long)s_cnt_soft_hashed, (unsigned long long)s_cnt_soft_matched,
            (unsigned long long)s_cnt_soft_queued, (unsigned long long)s_cnt_soft_bound);
    s_soft_on = 0;
}

/* The edge width the package declared for entry `e`'s current content (decoded into s_texscratch,
 * hash `hash`), or 0 when it declared none. Only a one-level texture of at most NK_TEX_SOFT_MAX_DIM
 * on a side is hashed, and each content once: the answer is kept on the entry for its serial and
 * hash, and a retry or a later offer of the same content reads it back. */
static int tex_soft_match(TexEnt *e, uint64_t hash, uint32_t levels) {
    if (!s_soft_on || levels != 1u || s_tex_noscale) return 0;
    if (e->xs.soft_serial == e->xs.serial && e->xs.soft_hash == hash) return e->xs.soft_edge;
    e->xs.soft_serial = e->xs.serial;
    e->xs.soft_hash = hash;
    e->xs.soft_edge = 0;
    if (e->w < 1 || e->h < 1 || e->w > NK_TEX_SOFT_MAX_DIM || e->h > NK_TEX_SOFT_MAX_DIM) return 0;
    const AceSoftShadows *d = nk_ace_soft_shadows();
    uint8_t digest[32];
    if (!d->count || !nk_tex_soft_shadow_digest(d->key, s_texscratch, (uint32_t)e->w, (uint32_t)e->h, digest))
        return 0;
    s_cnt_soft_hashed++;
    if (s_soft_candidates) tex_soft_candidate((uint32_t)e->w, (uint32_t)e->h, digest);
    for (uint32_t i = 0; i < d->count; i++)
        if (memcmp(digest, d->digest[i], sizeof(digest)) == 0) {
            e->xs.soft_edge = d->edge[i];
            s_cnt_soft_matched++;
            break;
        }
    return e->xs.soft_edge;
}

/* Offer the packed levels just decoded into s_texscratch (entry `e`, hash `hash`) for
 * scaling. A full queue leaves the entry unscaled and marks it to be offered again on a later
 * hit. A copy that would not fit the budget first frees idle copies (tex_xs_reclaim); if it still
 * does not fit, the entry is drawn unscaled and offered again in a later present. */
static void tex_xs_offer(TexEnt *e, uint64_t hash, uint32_t levels) {
    e->xs.retry = XS_RETRY_NONE;
    /* A replacement pack's image for this content comes first (#1880); xBRZ scales what the pack
     * leaves. The lookup decodes the file the first time, so it runs only for a texture that could
     * be drawn from a copy at all. */
    NkTexReplChain chain;
    NkTexScaleImage img;
    XsRepl repl;
    memset(&repl, 0, sizeof(repl));
    int have_hit = 0, repl_f = 0;
    if (s_repl && !s_tex_noscale && !e->sheet) have_hit = tex_repl_find(e, levels, &chain, &img, &repl);
    if (have_hit) repl_f = img.factor;
    /* Without a replacement, a texture the package declares as a shadow takes a softened copy,
     * made here and queued finished, exactly as a replacement is; xBRZ scales what is left. */
    const int soft_edge = have_hit ? 0 : tex_soft_match(e, hash, levels);
    if (soft_edge) {
        repl_f = NK_TEX_SOFT_FACTOR;
        repl = (XsRepl){ e->w * repl_f, e->h * repl_f, 1, e->w, e->h, 0 };
    }
    if (e->xs.repl_factor != repl_f || memcmp(&e->xs.repl, &repl, sizeof(repl)) != 0) {
        /* The content's replacement changed (or went away): the held copy is the wrong size. It retires
         * behind the recordings that may sample it, so a texture that takes images of several sizes in
         * turn never waits for the GPU. */
        if (e->xs.factor) {
            const uint64_t serial = e->xs.serial;
            const uint64_t soft_serial = e->xs.soft_serial, soft_hash = e->xs.soft_hash;
            if (!submit_pending() || !tex_xs_retire(e)) {
                if (have_hit) nk_texrepl_unpin_chain(s_repl, &chain);
                e->xs.retry = XS_RETRY_BUDGET;
                e->xs.retry_present = xs_now();
                return;
            }
            e->xs.serial = serial;
            e->xs.soft_serial = soft_serial;   /* the match just made stays made */
            e->xs.soft_hash = soft_hash;
            e->xs.soft_edge = soft_edge;
        }
        e->xs.repl_factor = repl_f;
        e->xs.repl = repl;
    }
    e->xs.soft = 0;
    if (!tex_xs_eligible(e, levels)) {
        if (have_hit) nk_texrepl_unpin_chain(s_repl, &chain);
        return;
    }
    const int f = tex_xs_factor(e);
    if (!e->xs.factor && !tex_xs_reclaim(e, tex_xs_need(e))) {
        if (have_hit) nk_texrepl_unpin_chain(s_repl, &chain);
        tex_xs_budget_wait(e);
        return;
    }
    const unsigned filter = tex_filter_variant(s_ge->tex_filter);
    e->xs.min_linear = (filter & 2u) != 0;
    e->xs.mag_linear = (filter & 1u) != 0;
    e->xs.clamp_u = s_ge->tex_wrap & 1;
    e->xs.clamp_v = (s_ge->tex_wrap >> 8) & 1;
    int queued;
    if (have_hit) {
        queued = nk_tex_scale_submit_image(e->xs.serial, hash, e->w, e->h, &img);
        nk_texrepl_unpin_chain(s_repl, &chain);
        if (queued) s_cnt_repl_queued++;
    } else if (soft_edge) {
        /* The texture's own filter and wrap state (e->xs above) stay the copy's sampler. */
        queued = nk_tex_soften_alpha_edge(s_texscratch, (uint32_t)e->w, (uint32_t)e->h, (uint32_t)f,
                                          (uint32_t)soft_edge, s_soft_px) &&
                 nk_tex_scale_submit_ready(e->xs.serial, hash, s_soft_px, e->w, e->h, f);
        if (queued) {
            e->xs.soft = 1;
            s_cnt_soft_queued++;
        }
    } else {
        queued = nk_tex_scale_submit_chain(e->xs.serial, hash, s_texscratch, e->w, e->h, f,
                                           e->xs.clamp_u, e->xs.clamp_v, levels);
    }
    if (!queued) {
        e->xs.retry = XS_RETRY_QUEUE;
        return;
    }
    e->xs.state = XS_QUEUED;
    /* A replacement or a softened copy is finished work: store it now, so the draw that found it is
     * the first to show it rather than the next. Scaled copies, and a replacement whose missing mip
     * levels a worker makes, arrive on a later draw. */
    if (have_hit || soft_edge) tex_xs_collect();
}

/* Entry `e`'s guest-resolution image now holds new content (a decode just filled it from
 * s_texscratch): any scaled copy is stale from here on, and the new content is offered. */
static void tex_xs_note_upload(TexEnt *e, uint32_t levels) {
    if (!xs_enabled()) return;
    if (e->xs.state != XS_NONE) s_cnt_xs_stale++;
    e->xs.serial = ++s_xs_serial;
    e->xs.state = XS_NONE;
    tex_xs_offer(e, e->hash, levels);
}

/* A scaled copy reaches 2048x2048 (16 MiB), more than one staging reservation holds: the upload
 * ring slot (8 MiB by default) and, when a reservation falls back to it, the shared staging
 * buffer, which is sized for one render target (1 MiB at least). The copy goes up in bands of
 * rows no larger than that minimum, in order on the one GE queue: the first band moves the image
 * to TRANSFER_DST and the last to SHADER_READ_ONLY, as tex_upload_level does for a mip chain. */
#define TEX_XS_BAND_BYTES (1u << 20)
static int tex_xs_upload_bands(VkImage img, VkImageLayout *lay, uint32_t level, int last, const uint32_t *px,
                               uint32_t w, uint32_t h) {
    uint32_t rows = TEX_XS_BAND_BYTES / (w * 4u);
    if (rows < 1u) rows = 1u;
    for (uint32_t y = 0; y < h; y += rows) {
        const uint32_t n = h - y < rows ? h - y : rows;
        const VkDeviceSize bytes = (VkDeviceSize)w * n * 4u;
        UploadReservation upload;
        if (!upload_reserve(bytes, &upload)) return 0;
        memcpy(upload.map, px + (size_t)y * w, (size_t)bytes);
        to_layout(s_cmd, img, VK_IMAGE_ASPECT_COLOR_BIT, lay, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkBufferImageCopy bic = {0};
        bic.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        bic.imageSubresource.mipLevel = level;
        bic.imageSubresource.layerCount = 1;
        bic.imageOffset.y = (int32_t)y;
        bic.imageExtent.width = w; bic.imageExtent.height = n; bic.imageExtent.depth = 1;
        bic.bufferOffset = upload.offset;
        vkCmdCopyBufferToImage(s_cmd, upload.buffer, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
        if (last && y + n >= h)
            to_layout(s_cmd, img, VK_IMAGE_ASPECT_COLOR_BIT, lay, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        if (!upload_finish(&upload, SR_PERF_GE_TEXTURE_UPLOAD)) return 0;
    }
    return 1;
}

/* The sampler of entry `e`'s copy: the entry's filters and wrap, and the level of detail the game
 * selects among a copy's levels as among the texture's own. An image's own mip levels on a one-level
 * texture are blended by the draw's gradients (F_HOSTMIP), as a host chain's are (tex_hm_objects). */
static void tex_xs_sampler_info(const TexEnt *e, VkSamplerCreateInfo *sci) {
    tex_sampler_info(e->xs.min_linear, e->xs.mag_linear, e->xs.clamp_u, e->xs.clamp_v, &e->mip, sci);
    if (e->xs.repl_factor && e->xs.repl.chain) {
        sci->mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
        sci->minLod = 0.0f;
        sci->maxLod = (float)(e->xs.repl.levels - 1);
    }
}

/* Upload a finished scale or image into entry `e`'s scaled image, made the first time. */
static int tex_xs_store(TexEnt *e, const NkTexScaleResult *r) {
    const uint32_t sw = (uint32_t)r->image_w, sh = (uint32_t)r->image_h, levels = (uint32_t)r->levels;
    const uint64_t bytes = nk_tex_scale_image_bytes(r->image_w, r->image_h, r->levels);
    if (e->xs.factor && (e->xs.factor != r->factor || e->xs.bytes != bytes)) return 0;
    if (e->xs.repl_factor &&
        (e->xs.repl.w != r->image_w || e->xs.repl.h != r->image_h || e->xs.repl.levels != r->levels))
        return 0;
    if (!e->xs.factor) {
        /* Other copies may have taken the budget since the offer: free idle ones, or wait. */
        if (!tex_xs_reclaim(e, bytes) || !nk_tex_scale_budget_take(bytes)) {
            tex_xs_budget_wait(e);
            return 0;
        }
        e->xs.bytes = bytes;
        VkSamplerCreateInfo sci;
        tex_xs_sampler_info(e, &sci);
        if (!make_image_levels(sw, sh, levels, VK_FORMAT_R8G8B8A8_UNORM,
                               VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                               &e->xs.img, &e->xs.mem) ||
            !make_view_levels(e->xs.img, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, levels,
                              &e->xs.view) ||
            !make_view_levels(e->xs.img, VK_FORMAT_R32_UINT, VK_IMAGE_ASPECT_COLOR_BIT, levels, &e->xs.words) ||
            vkCreateSampler(s_dev, &sci, NULL, &e->xs.smp) != VK_SUCCESS ||
            !(e->xs.set = make_texture_descriptor(e->xs.view, e->xs.smp, e->xs.words,
                                                  words_sampler(e->xs.clamp_u, e->xs.clamp_v), s_dpool_tex))) {
            /* Nothing recorded references the half-made image yet. */
            tex_xs_free(e);
            return 0;
        }
        e->xs.factor = r->factor;
    }
    if (e->pending) submit_pending();   /* recorded batches may sample the copy being replaced */
    VkImageLayout lay = VK_IMAGE_LAYOUT_UNDEFINED;
    const uint32_t *px = r->rgba;
    for (uint32_t l = 0; l < levels; l++) {
        const uint32_t lw = nk_tex_mips_dim(sw, l), lh = nk_tex_mips_dim(sh, l);
        if (!tex_xs_upload_bands(e->xs.img, &lay, l, l + 1u == levels, px, lw, lh)) {
            e->xs.state = XS_NONE;
            return 0;
        }
        px += (size_t)lw * lh;
    }
    e->xs.made_serial = r->serial;
    e->xs.made_hash = r->hash;
    e->xs.state = XS_READY;
    e->xs.last_bound = xs_now();
    s_cnt_xs_uploads++;
    return 1;
}

/* Take finished scales (a few per call, and at most XS_UPLOAD_BYTES_PER_PRESENT per present, so
 * a burst of new textures spreads its uploads) and store each in the entry whose content it was
 * made from. A result for content an entry no longer holds, or for an evicted entry, is dropped.
 * Results past the present's bytes wait in the job table, under its host-memory cap. */
static uint64_t s_xs_upload_present = UINT64_MAX, s_xs_upload_bytes;
static void tex_xs_collect(void) {
    if (!xs_enabled()) return;
    const uint64_t now = xs_now();
    if (s_xs_upload_present != now) {
        s_xs_upload_present = now;
        s_xs_upload_bytes = 0;
    }
    NkTexScaleResult r;
    for (int n = 0; n < 4 && s_xs_upload_bytes != UINT64_MAX; n++) {
        const uint64_t room = !s_xs_upload_bytes ? UINT64_MAX   /* a present's first copy, whatever its size */
            : s_xs_upload_bytes < XS_UPLOAD_BYTES_PER_PRESENT ? XS_UPLOAD_BYTES_PER_PRESENT - s_xs_upload_bytes : 0u;
        const int took = nk_tex_scale_take_fit(&r, room);
        if (took < 0) {   /* the next one waits: counted once per present */
            s_cnt_xs_upload_capped++;
            s_xs_upload_bytes = UINT64_MAX;
        }
        if (took <= 0) break;
        TexEnt *e = NULL;
        for (int i = 0; i < s_tex_n && !e; i++)
            if (s_tex[i].xs.state == XS_QUEUED && s_tex[i].xs.serial == r.serial) e = &s_tex[i];
        if (e && e->w == r.w && e->h == r.h && e->hash == r.hash &&
            (e->xs.repl_factor || e->mip.max_level + 1u == (uint32_t)r.levels)) {   /* a pack's image has levels of its own */
            if (tex_xs_store(e, &r))
                s_xs_upload_bytes += nk_tex_scale_image_bytes(r.image_w, r.image_h, r.levels);
            else
                e->xs.state = XS_NONE;
        }
        nk_tex_scale_release(&r);
    }
}

/* Whether the GE color test decides a draw's pixels: as ge.c shade() runs it, never in clear
 * mode, and ALWAYS tests nothing. */
static int color_test_active(const GeState *g) {
    return g->color_test_enable && !g->clear && (g->color_test & 3u) != 1u;
}

/* The set a draw binds for entry `e`: its scaled copy while that is current and allowed
 * (tex_xs_bindable, tex_xs_eligible), else tex_entry_set's. s_tex_bound_scale reports which.
 * A color-test draw binds the guest-resolution set: ge.c keys on the guest's texels, and an xBRZ
 * or replacement copy's texels are other colours, with the key blended into their edges. */
/* ---- host mip chains (tex_mips.h; Enhanced part mips=on, ENHANCEMENT_CONTRACT.md 10.16) ------
 * Which textures: one the game gives one level (no TEXMODE levels), that it filters linearly when
 * minified (the cache key holds the filter), that is not a render target read back through the
 * cache (s_tex_noscale) and none of whose bytes lie in a live render target: those stay exactly
 * as the GE drew them, as for texture scaling. The chain is built from the decoded level 0 at
 * every decode-upload of the entry, so it holds the content and the palette (the key holds the
 * palette's hash) that level 0 holds, and it is never stale. */

/* Whether any byte of guest range [addr, addr + bytes) lies inside a live render target. */
static int tex_vram_meets_target(uint32_t addr, uint32_t bytes) {
    const uint64_t a0 = tgt_key(addr), a1 = a0 + (bytes ? bytes : 1u);
    for (int t = 0; t < MAX_TGT; t++) {
        const Target *tg = &s_tgts[t];
        if (!tg->used) continue;
        const uint64_t t0 = tg->fba, t1 = t0 + tgt_span_bytes(tg);
        if (a0 < t1 && t0 < a1) return 1;
    }
    return 0;
}

/* The image levels a new entry gets: a full chain, or 0 for none. */
static uint32_t tex_hm_levels_for(int w, int h, uint32_t levels, int min_linear) {
#if SR_GPU_MIPS_MUTANT == 3
    /* gpu-mips-mutant 3: chain levels with the key off, which the key-off cell refuses. */
    if (levels != 1u || !min_linear || s_tex_noscale) return 0u;
#else
    if (!s_hm || levels != 1u || !min_linear || s_tex_noscale) return 0u;
#endif
    if (tex_vram_meets_target(s_ge->tex_addr, tex_source_size())) return 0u;
    const uint32_t n = nk_tex_mips_levels((uint32_t)w, (uint32_t)h);
    return n > 1u ? n : 0u;
}

/* A new entry with a chain: its image already holds every level (tex_make), so its bytes count
 * from here; the view, sampler and set wait for the first bind the chain applies to. */
static void tex_hm_note(TexEnt *e, int mag_linear, int clamp_u, int clamp_v) {
    e->hm_mag = (uint8_t)(mag_linear != 0);
    e->hm_clamp_u = (uint8_t)(clamp_u != 0);
    e->hm_clamp_v = (uint8_t)(clamp_v != 0);
    s_hm_stats.entries++;
    s_hm_stats.bytes += tex_hm_bytes(e);
    if (s_hm_stats.bytes > s_hm_stats.bytes_peak) s_hm_stats.bytes_peak = s_hm_stats.bytes;
}

/* The chain's view (every level) and its sampler, made at the first bind the chain applies to:
 * the entry's own filters and wrap, linear between levels, the level of detail from the draw's
 * own gradients with no bias (psp.frag passes them per device pixel, so the render scale is in
 * them), and texture filtering's anisotropy when that part is on. A failure leaves the entry
 * without a chain set, once: every draw then binds level 0, as without the part. */
static int tex_hm_objects(TexEnt *e) {
    e->hm_made = 1;
    TexMipKey none;
    memset(&none, 0, sizeof(none));
    VkSamplerCreateInfo sci;
    tex_sampler_info(1, e->hm_mag, e->hm_clamp_u, e->hm_clamp_v, &none, &sci);
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    sci.minLod = 0.0f;
    sci.maxLod = (float)(e->hm_levels - 1u);
    if (s_ace_af) {
        sci.anisotropyEnable = VK_TRUE;
        sci.maxAnisotropy = (float)s_ace_af;
    }
    if (make_view_levels(e->img, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, e->hm_levels, &e->hm_view) &&
        vkCreateSampler(s_dev, &sci, NULL, &e->hm_smp) == VK_SUCCESS &&
        (e->hm_set = make_descriptor(e->hm_view, e->hm_smp, s_dpool_tex)) != VK_NULL_HANDLE) {
        s_hm_stats.sets++;
        return 1;
    }
    if (e->hm_smp) vkDestroySampler(s_dev, e->hm_smp, NULL);
    if (e->hm_view) vkDestroyImageView(s_dev, e->hm_view, NULL);
    e->hm_smp = VK_NULL_HANDLE; e->hm_view = VK_NULL_HANDLE; e->hm_set = VK_NULL_HANDLE;
    s_hm_stats.set_failures++;
    return 0;
}

/* Whether the draw's colour depends on the texture's alpha: the texture function takes it
 * (TEXFUNC RGBA) and the alpha test or a blend factor reads the source alpha. Then the chain's
 * alpha-weighted colour is what level 0 shows from a distance; otherwise a texel with low alpha
 * shows its colour fully, and a texture that has such texels keeps level 0. */
static int tex_alpha_used(const GeState *g) {
    if (!(g->tex_func & 0x100u)) return 0;
    if (g->atest_enable) return 1;
    if (!g->blend_enable) return 0;
    const uint32_t sf = g->blend_mode & 0xFu, df = (g->blend_mode >> 4) & 0xFu;
    return sf == 2u || sf == 3u || sf == 6u || sf == 7u || df == 2u || df == 3u || df == 6u || df == 7u;
}

/* Whether this draw binds entry `e`'s chain: a transformed draw (through-mode HUDs, menus and
 * text keep level 0, as texture filtering's rule has it) that filters linearly when minified,
 * without the color test, and whose texture alpha, if it has any, is used. A color-tested draw
 * with a linear filter is drawn on the GPU (#3283) and keys on the guest's own texels, the ones
 * ge.c reads at level 0 (psp.frag ct_bilinear): a smoothed chain's texels would pass or fail the
 * test at other pixels, so such a draw keeps level 0 (gpu-mips-mutant 5). Rechecked at each bind
 * for a render target that has since met the texture. */
static int tex_hm_applies(const TexEnt *e) {
    if (e->hm_levels < 2u || (e->hm_made && !e->hm_set) || s_tex_noscale || (s_ge->vtype & (1u << 23)) ||
        !(tex_filter_variant(s_ge->tex_filter) & 2u))
        return 0;
#if SR_GPU_MIPS_MUTANT != 5
    if (color_test_active(s_ge)) return 0;
#endif
    /* The alpha test keeps or drops each fragment by the sampled alpha, and the chain's alpha is a
     * plain mean: a far cut-out (foliage, a fence) would thin out or fill in, and the depth and
     * stencil it writes with it. Such a draw keeps level 0, so coverage is the game's own. */
    if (e->hm_alpha && s_ge->atest_enable && (s_ge->tex_func & 0x100u)) { s_hm_stats.plain_alpha_test++; return 0; }
    if (e->hm_alpha && !tex_alpha_used(s_ge)) { s_hm_stats.plain_alpha++; return 0; }
    if (tex_vram_meets_target(e->addr, e->bytes)) { s_hm_stats.plain_target++; return 0; }
    return 1;
}

/* The chain for a draw it applies to, when it is ready or can be made now: new contents at a
 * streaming address, or a build past this present's budget, bind level 0 for this draw instead. */
static VkDescriptorSet tex_hm_or_entry_set(TexEnt *e) {
    if (s_hm && tex_hm_applies(e)) {
        int ready = e->hm_ready;
        if (!ready) {
            const int streaming = tex_hm_streaming(e->addr);
            if (streaming && e->hm_skip) s_hm_stats.plain_stream++;
            else if (!tex_hm_budget_left()) s_hm_stats.plain_budget++;
            else if (tex_hm_build(e, streaming)) ready = e->hm_set || (!e->hm_made && tex_hm_objects(e));
            else if (streaming && e->hm_skip) s_hm_stats.plain_stream++;
        }
        if (ready) {
            s_tex_bound_hm = 1;
            s_hm_stats.bound++;
            return e->hm_set;
        }
    }
    return tex_entry_set(e);
}

/* A draw that bound a chain but maps its texels 1:1 onto guest pixels, or magnifies them (a
 * sprite), is never minified at any render scale: it binds the entry's level-0 set, so sharp
 * game text and the smart 2D filter take it as they do with the part off. */
static int hm_level0_candidate(const Batch *b) {
    return ((((uint32_t)b->pc.cfg[0] >> 8) & F_HOSTMIP) != 0u) && s_tex_cur && b->dset == s_tex_cur->hm_set;
}

static void hm_level0_apply(Batch *b) {
    b->dset = tex_entry_set(s_tex_cur);
    b->pc.cfg[0] = (int32_t)((uint32_t)b->pc.cfg[0] & ~((uint32_t)F_HOSTMIP << 8));
    s_tex_bound_hm = 0;
    s_hm_stats.plain_onetoone++;
}

static int s_hm_reported;

/* The exit stamp, once a run: from the renderer's shutdown, or from ace_finish on the
   SR_EXIT_AT_VBLANK path, which ends with _Exit and never reaches the shutdown. */
static void tex_hm_report(void) {
    if (!s_hm || s_hm_reported) return;
    s_hm_reported = 1;
    fprintf(stderr, "HOST_MIPS: exit (entries=%llu, sets=%llu, builds=%llu, reused=%llu, redecodes=%llu, texels=%llu, "
                    "build_ms=%.1f, bound=%llu, plain_alpha_unused=%llu, plain_alpha_test=%llu, plain_onetoone=%llu, "
                    "plain_budget=%llu, plain_stream=%llu, plain_target=%llu, set_failures=%llu, "
                    "chain_peak_kib=%llu, cache_peak_kib=%llu, frame_peak_ms=%.2f)\n",
            (unsigned long long)s_hm_stats.entries, (unsigned long long)s_hm_stats.sets,
            (unsigned long long)s_hm_stats.builds,
            (unsigned long long)s_hm_stats.reused, (unsigned long long)s_hm_stats.redecodes,
            (unsigned long long)s_hm_stats.texels, (double)s_hm_stats.build_ns / 1e6,
            (unsigned long long)s_hm_stats.bound, (unsigned long long)s_hm_stats.plain_alpha,
            (unsigned long long)s_hm_stats.plain_alpha_test, (unsigned long long)s_hm_stats.plain_onetoone,
            (unsigned long long)s_hm_stats.plain_budget, (unsigned long long)s_hm_stats.plain_stream,
            (unsigned long long)s_hm_stats.plain_target,
            (unsigned long long)s_hm_stats.set_failures,
            (unsigned long long)(s_hm_stats.bytes_peak >> 10),
            (unsigned long long)(s_hm_stats.cache_peak >> 10), (double)s_hm_stats.frame_peak_ns / 1e6);
}

static void tex_hm_init(void) {
    s_hm = 0;
    s_hm_reported = 0;
    memset(&s_hm_stats, 0, sizeof(s_hm_stats));
    memset(s_hm_stream, 0, sizeof(s_hm_stream));
    s_hm_seen_n = 0;
    s_hm_budget_frame = UINT64_MAX;
    s_hm_budget_used = 0;
    s_hm_frame_ns = 0;
    if (!g_ace_on || !ace_effective()->mips) return;
    const size_t texels = nk_tex_mips_chain_texels(NK_TEX_MIPS_MAX_DIM, NK_TEX_MIPS_MAX_DIM);
    s_hm_out = (uint32_t *)malloc(texels * sizeof(uint32_t));
    s_hm_work = (float *)malloc(nk_tex_mips_work_floats(NK_TEX_MIPS_MAX_DIM, NK_TEX_MIPS_MAX_DIM) * sizeof(float));
    if (!s_hm_out || !s_hm_work) {
        free(s_hm_out); free(s_hm_work);
        s_hm_out = NULL; s_hm_work = NULL;
        ace_feature_unavailable(ACE_FEATURE_MIPS, "no memory for the chain builder");
        return;
    }
    nk_tex_mips_curve_init(&s_hm_curve);
    s_hm = 1;
    ace_confirm(ACE_FEATURE_MIPS);
    ace_set_exit_report(ACE_FEATURE_MIPS, tex_hm_report);
    fprintf(stderr, "HOST_MIPS: on (filter=box in linear light, alpha-weighted, key fill; bias=0 at %dx; "
                    "anisotropy=%d)\n", s_scale, s_ace_af);
    fprintf(stderr, "HOST_MIPS: guest-visible: every present commits the smoothed frame to guest VRAM "
                    "(ENHANCEMENT_CONTRACT.md 11.3.8)\n");
}

static void tex_hm_shutdown(void) {
    tex_hm_report();
    if (s_hm) ace_set_exit_report(ACE_FEATURE_MIPS, NULL);
    tex_hm_cache_clear();
    free(s_hm_out); free(s_hm_work);
    s_hm_out = NULL; s_hm_work = NULL;
    s_hm = 0;
}

static VkDescriptorSet tex_bind_set(TexEnt *e, uint32_t levels) {
    s_tex_bound_scale = 1;
    s_tex_bound_cover[0] = s_tex_bound_cover[1] = 0;
    s_tex_bound_hm = 0;
    s_tex_cur = e;
    s_tex_words[0] = e->words ? e->w : 0; s_tex_words[1] = e->words ? e->h : 0;
    if (!xs_enabled() || color_test_active(s_ge) || !tex_xs_bindable(e) || !tex_xs_eligible(e, levels))
        return tex_hm_or_entry_set(e);
    VkDescriptorSet set = e->xs.set;
    if (tex_af_applies()) {
        /* Ace Mode's texture filtering applies to the copy as tex_entry_set applies it. */
        if (!e->xs.set_af) {
            VkSamplerCreateInfo sci;
            tex_xs_sampler_info(e, &sci);
            sci.anisotropyEnable = VK_TRUE;
            sci.maxAnisotropy = (float)s_ace_af;
            if (vkCreateSampler(s_dev, &sci, NULL, &e->xs.smp_af) == VK_SUCCESS) {
                e->xs.set_af = make_descriptor(e->xs.view, e->xs.smp_af, s_dpool_tex);
                if (!e->xs.set_af) {
                    vkDestroySampler(s_dev, e->xs.smp_af, NULL);
                    e->xs.smp_af = VK_NULL_HANDLE;
                }
            } else {
                e->xs.smp_af = VK_NULL_HANDLE;
            }
        }
        if (e->xs.set_af) set = e->xs.set_af;
    }
    /* A replacement is the texture a pack's author drew, not xBRZ's guess at more detail: the
     * 1:1 draw rule (xs_onetoone_plain, which binds the guest-resolution texture instead) never
     * applies to it, so no plain set is handed on. */
    s_tex_plain_set = e->xs.repl_factor ? VK_NULL_HANDLE : tex_entry_set(e);
    s_tex_bound_scale = e->xs.factor;
    if (e->xs.repl_factor) {
        s_tex_bound_cover[0] = e->xs.repl.cover_w;
        s_tex_bound_cover[1] = e->xs.repl.cover_h;
        s_tex_bound_hm = e->xs.repl.chain;
        s_tex_words[0] = e->xs.repl.w; s_tex_words[1] = e->xs.repl.h;
    }
    e->xs.last_bound = xs_now();
    s_cnt_xs_bound++;
    if (e->xs.repl_factor && e->xs.soft) {
        s_cnt_soft_bound++;
        if (!s_soft_confirmed) {
            s_soft_confirmed = 1;
            ace_confirm(ACE_FEATURE_SHADOW);   /* a softened copy reached a draw */
        }
    } else if (e->xs.repl_factor) {
        s_cnt_repl_bound++;
    }
    return set;
}

/* A hit on an entry whose offer found the queue full, or the budget short, or whose idle copy
 * was freed: offer it again once there is room. Its content is unchanged (the hit checked it),
 * so a fresh decode is that content. A budget wait tries at most once per present, and decodes
 * only when the copy could fit with the idle copies freed. */
static void tex_xs_retry(TexEnt *e, uint32_t levels) {
    if (e->xs.retry == XS_RETRY_NONE ||
        !(e->xs.repl_factor ? nk_tex_scale_can_submit_image(tex_xs_need(e))
                            : nk_tex_scale_can_submit_chain(e->w, e->h, tex_xs_factor(e), levels)))
        return;
    if (e->xs.retry == XS_RETRY_BUDGET) {
        const uint64_t now = xs_now();
        if (e->xs.retry_present == now) return;
        e->xs.retry_present = now;
        if (!e->xs.factor && !tex_xs_fits(tex_xs_need(e), tex_xs_idle_bytes(now))) return;
    }
    ge_decode_tex_rgba(s_texscratch);
    for (uint32_t l = 1; l < levels; l++)
        ge_decode_tex_level_rgba(l, s_texscratch + nk_tex_scale_texels(e->w, e->h, l));
    tex_xs_offer(e, e->hash, levels);
}

/* ---- Movie frames (#2111) ---------------------------------------------------------------------
 * The renderer's half of movie provenance (ge_shared.h). With SR_MOVIE_UPSCALE on (gui.c turns
 * tracking on), presenting a GE target is a movie frame, which the movie upscaler enlarges as it
 * does a CPU-presented one, when movie coverage reaches at least half of the shown 480 x 272:
 *   texture  draws since the target was last presented sampled a cache entry whose upload matched
 *            a noted picture (tex_movie_match). Count the union of their draw rectangles, clipped
 *            to the scissor and the shown area. A triangle contributes its bounds. A later GE draw,
 *            line, point or block transfer that covers the whole movie box clears the coverage; one over
 *            part of it (subtitles, a prompt) does not, nor does a software-drawn primitive,
 *            whose box is not known.
 *   target   the target holds a whole noted picture, written after the GE's last write to the image
 *            (any draw, block transfer or software-drawn primitive) and unchanged since; a GE write
 *            after it, even one pixel of UI, leaves the frame to the GE.
 * The decision only picks the upscaler that enlarges the shown picture, in the window and in a
 * recording: no pixel of the target, guest VRAM, a readback or a capture changes. */

/* The noted picture the texture being uploaded shows (its sequence number), or 0: a direct-colour,
 * unswizzled single level whose first texel is a pixel of a noted picture with the same stride and
 * format, or that starts with a byte-exact copy of one (a game that copies the decoded picture into
 * VRAM itself, as Hot Shots Tennis does for its opening movie), the picture unchanged since it was
 * noted. A render target read back through the cache is not one. */
static uint64_t tex_movie_match(TexEnt *e, uint32_t levels) {
    if (!sr_movie_tracking() || s_tex_noscale || levels != 1u || s_ge->tex_fmt > 3u || s_ge->tex_swizzle)
        return 0;
#ifdef NK_MOVIE_MUTANT_NO_MATCH   /* the selftest's mutant: no texture is ever a movie picture */
    return 0;
#else
    SrMoviePicture pic;
    const uint32_t at = sr_movie_address(s_ge->tex_addr);
    if (!sr_movie_find_pixel(at, s_ge->tex_bufw, s_ge->tex_fmt, &pic, NULL, NULL) &&
        !sr_movie_find_copy(at, s_ge->tex_bufw, s_ge->tex_fmt, (uint32_t)ge_tex_fetch_size(s_ge->tex_w),
                            (uint32_t)ge_tex_fetch_size(s_ge->tex_h), &pic))
        return 0;
    s_cnt_movie_tex++;
    e->movie_caption = pic.caption;
    return pic.seq;
#endif
}

/* A cache hit on entry `e`: its content is unchanged, but a picture noted since it was matched
 * (the decoder wrote the same bytes again), or the end of the note it matched, changes whether it
 * is a movie picture. Matching again hashes the picture once per note. */
static void tex_movie_refresh(TexEnt *e, uint32_t levels) {
    if (!sr_movie_tracking()) { e->movie_seq = 0; return; }
    if (e->movie_clock == sr_movie_clock() && (!e->movie_seq || sr_movie_alive(e->movie_seq))) return;
    e->movie_seq = tex_movie_match(e, levels);
    e->movie_clock = sr_movie_clock();
}

/* Whether draw `b` samples the cache entry tex_get last bound, and that entry was uploaded from a
 * noted picture that is still held. */
static const TexEnt *movie_draw_samples(const Batch *b) {
    const uint32_t flags = (uint32_t)b->pc.cfg[0] >> 8;
    const TexEnt *e = s_tex_cur;
    if (!(flags & F_TEX) || (flags & F_CLEAR) || b->tsrc || b->tsnap || !e || !e->movie_seq) return 0;
    /* Any of the entry's own sets: level 0, anisotropic, the scaled image, or the host mip chain
     * (Enhanced mips=on binds hm_set for a transformed, linearly minified draw). */
    if (!b->dset || (b->dset != e->set && b->dset != e->set_af && b->dset != e->xs.set &&
                     b->dset != e->xs.set_af && !(e->hm_set && b->dset == e->hm_set)))
        return 0;
    return sr_movie_alive(e->movie_seq) ? e : NULL;
}

/* Count each pixel of the clipped draw rectangles once. After half the screen is covered only
 * the outer box matters, until a complete overwrite or the next frame resets mv_pixels. */
static void movie_add_coverage(Target *t, int x0, int y0, int x1, int y1) {
    if (t->mv_pixels >= MOVIE_HALF_PIXELS) return;
    if ((x1 - x0) * (y1 - y0) >= MOVIE_HALF_PIXELS) {
        t->mv_pixels = MOVIE_HALF_PIXELS;
        return;
    }
    uint64_t (*coverage)[MOVIE_COVER_WORDS] = s_movie_coverage[t - s_tgts];
    if (!t->mv_pixels) memset(coverage, 0, sizeof(s_movie_coverage[0]));
    const int first = x0 / 64, last = (x1 - 1) / 64;
    const uint64_t left = UINT64_MAX << (x0 % 64);
    const uint64_t right = UINT64_MAX >> (63 - ((x1 - 1) % 64));
    for (int y = y0; y < y1; y++) {
        for (int word = first; word <= last; word++) {
            uint64_t mask = UINT64_MAX;
            if (word == first) mask &= left;
            if (word == last) mask &= right;
            uint64_t *covered = &coverage[y][word];
            t->mv_pixels += (unsigned int)__builtin_popcountll(mask & ~*covered);
            *covered |= mask;
        }
        if (t->mv_pixels >= MOVIE_HALF_PIXELS) {
            t->mv_pixels = MOVIE_HALF_PIXELS;
            break;
        }
    }
}

/* A GE write to target `t`: a draw (movie = movie_draw_samples), a block transfer (scissored = 0:
 * the scissor does not limit it) or a software-drawn primitive, over [x0, x1) x [y0, y1) in guest
 * pixels (an empty box when it is not known). Nothing happens with tracking off. */
static void movie_note_write(Target *t, const TexEnt *movie, int scissored, float x0, float y0, float x1,
                             float y1) {
    if (!t || !sr_movie_tracking() || !target_in_slots(t)) return;
    if (t->mv_closed) {
        t->mv_x0 = t->mv_y0 = t->mv_x1 = t->mv_y1 = 0;
        t->mv_pixels = 0;
        t->mv_closed = 0;
    }
    t->mv_clock = sr_movie_clock();
    const float cx0 = scissored ? fmaxf(0.0f, (float)s_ge->scis_x1) : 0.0f;
    const float cy0 = scissored ? fmaxf(0.0f, (float)s_ge->scis_y1) : 0.0f;
    const float cx1 = scissored ? fminf((float)DRAW_W, (float)s_ge->scis_x2 + 1.0f) : (float)DRAW_W;
    const float cy1 = scissored ? fminf((float)FB_H, (float)s_ge->scis_y2 + 1.0f) : (float)FB_H;
    x0 = fmaxf(x0, cx0); y0 = fmaxf(y0, cy0); x1 = fminf(x1, cx1); y1 = fminf(y1, cy1);
    if (!(x0 < x1) || !(y0 < y1)) return;
    const int ix0 = (int)floorf(x0), iy0 = (int)floorf(y0), ix1 = (int)ceilf(x1), iy1 = (int)ceilf(y1);
    const int have = t->mv_x0 < t->mv_x1 && t->mv_y0 < t->mv_y1;
    if (movie) {
        if (!have || (ix0 <= t->mv_x0 && iy0 <= t->mv_y0 && ix1 >= t->mv_x1 && iy1 >= t->mv_y1))
            t->mv_caption = movie->movie_caption;
        else if (t->mv_caption != movie->movie_caption)
            t->mv_caption = 0;
        movie_add_coverage(t, ix0, iy0, ix1, iy1);
        if (!have) {
            t->mv_x0 = ix0; t->mv_y0 = iy0; t->mv_x1 = ix1; t->mv_y1 = iy1;
        } else {
            if (ix0 < t->mv_x0) t->mv_x0 = ix0;
            if (iy0 < t->mv_y0) t->mv_y0 = iy0;
            if (ix1 > t->mv_x1) t->mv_x1 = ix1;
            if (iy1 > t->mv_y1) t->mv_y1 = iy1;
        }
    } else if (have && x0 <= (float)t->mv_x0 && y0 <= (float)t->mv_y0 && x1 >= (float)t->mv_x1 &&
               y1 >= (float)t->mv_y1) {
        t->mv_x0 = t->mv_y0 = t->mv_x1 = t->mv_y1 = 0;
        t->mv_pixels = 0;
    }
}

/* Whether the present of `t` about to happen shows a movie frame (1 texture, 2 target, 0 none). It
 * closes the frame: the target's next write starts a new movie box, and presenting it again before
 * then decides the same way. */
static int movie_frame(Target *t) {
    g_ace_frame_caption = 0;
    if (!sr_movie_tracking()) return 0;
    int kind = t->mv_pixels >= MOVIE_HALF_PIXELS ? 1 : 0;
    SrMoviePicture pic;
    const uint32_t bpp = t->fmt == 3u ? 4u : 2u, lo = SR_VRAM_CPU_BASE + t->fba;
#ifdef NK_MOVIE_MUTANT_NO_MATCH   /* the selftest's mutant: no target holds a movie picture */
    const int mutant = 1;
#else
    const int mutant = 0;
#endif
    if (!kind && !mutant && t->stride &&
        sr_movie_find_in(lo, lo + t->stride * FB_H * bpp, t->stride, t->fmt, t->mv_clock, &pic)) {
        const uint32_t off = (pic.addr - lo) / bpp;
        const int64_t px = off % t->stride, py = off / t->stride;
        const int64_t x1 = px + pic.width < DRAW_W ? px + pic.width : DRAW_W;
        const int64_t y1 = py + pic.height < FB_H ? py + pic.height : FB_H;
        if (px < x1 && py < y1 && (x1 - px) * (y1 - py) >= MOVIE_HALF_PIXELS) kind = 2;
    }
    t->mv_closed = 1;
    if (kind) g_ace_frame_caption = kind == 1 ? t->mv_caption : pic.caption;
    if (!kind && sr_movie_held()) s_cnt_movie_present_ge++;
    if (kind == 1) s_cnt_movie_present_tex++;
    if (kind == 2) s_cnt_movie_present_target++;
    return kind;
}

void gegpu_movie_counts(unsigned long *tex_matches, unsigned long *tex_frames, unsigned long *target_frames) {
    if (tex_matches) *tex_matches = s_cnt_movie_tex;
    if (tex_frames) *tex_frames = s_cnt_movie_present_tex;
    if (target_frames) *target_frames = s_cnt_movie_present_target;
}

/* The objects of a failed texture that tex_slot_unmake could not free (its drain failed: the GPU's
 * work may still use them). They are held here, not in the cache slot, which the next miss
 * clears and eviction overwrites, until a drain succeeds (tex_left_retire, at the next miss) or
 * the device is idle (gegpu_release). tex_get retires them before it makes a texture, so this
 * holds one texture's objects at most. */
static struct { VkSampler smp; VkImageView view, words; VkImage img; VkDeviceMemory mem; } s_tex_left;

static int tex_left_held(void) {
    return s_tex_left.smp || s_tex_left.view || s_tex_left.words || s_tex_left.img || s_tex_left.mem;
}

/* Frees what s_tex_left holds, with no drain: the caller has retired the GPU's work. */
static void tex_left_destroy(void) {
    if (s_tex_left.smp) vkDestroySampler(s_dev, s_tex_left.smp, NULL);
    if (s_tex_left.words) vkDestroyImageView(s_dev, s_tex_left.words, NULL);
    if (s_tex_left.view) vkDestroyImageView(s_dev, s_tex_left.view, NULL);
    if (s_tex_left.img) vkDestroyImage(s_dev, s_tex_left.img, NULL);
    if (s_tex_left.mem) vkFreeMemory(s_dev, s_tex_left.mem, NULL);
    memset(&s_tex_left, 0, sizeof s_tex_left);
}

/* 1 once nothing is held (freed now if the GPU's work can be retired); 0 while the drain fails. */
static int tex_left_retire(void) {
    if (!tex_left_held()) return 1;
    if (!slot_drain()) return 0;
    tex_left_destroy();
    return 1;
}

/* A cache slot whose texture failed after tex_make (its first upload, or its descriptor set): the
 * slot is not counted, and the next miss clears it, so its objects go now, once the GPU's work
 * (an upload recorded before the failure) is retired. When the drain fails they move to
 * s_tex_left, empty here (tex_get retired it before tex_make), so the slot's reset loses none. */
static void tex_slot_unmake(TexEnt *e) {
    if (slot_drain()) {
        if (e->smp) vkDestroySampler(s_dev, e->smp, NULL);
        if (e->words) vkDestroyImageView(s_dev, e->words, NULL);
        if (e->view) vkDestroyImageView(s_dev, e->view, NULL);
        if (e->img) vkDestroyImage(s_dev, e->img, NULL);
        if (e->mem) vkFreeMemory(s_dev, e->mem, NULL);
    } else {
        s_tex_left.smp = e->smp; s_tex_left.words = e->words; s_tex_left.view = e->view; s_tex_left.img = e->img;
        s_tex_left.mem = e->mem;
    }
    e->smp = VK_NULL_HANDLE; e->words = VK_NULL_HANDLE; e->view = VK_NULL_HANDLE; e->img = VK_NULL_HANDLE; e->mem = VK_NULL_HANDLE;
}

static const char *tex_capture_cached_source(const TexEnt *e) {
    int sparse = 0, vram = 0;
    for (uint32_t level = 0; level <= e->mip.max_level; ++level) {
        switch (ge_capture_texture_storage(level)) {
        case GE_CAPTURE_TEXTURE_SPARSE: sparse = 1; break;
        case GE_CAPTURE_TEXTURE_VRAM: vram = 1; break;
        default: return "texture source footprint is outside captured memory";
        }
    }
    if (!sparse) return NULL; /* Every active byte is covered by the eager VRAM copy. */
    if (vram) return "mixed sparse memory and VRAM mip chain";
    if (!e->shadow || e->shadow_gen != e->gen) return "missing current resident source";
    if (e->addr != s_ge->tex_addr || e->w != ge_tex_fetch_size(s_ge->tex_w) || e->h != ge_tex_fetch_size(s_ge->tex_h) ||
        e->bufw != s_ge->tex_bufw || e->shadow_fmt != s_ge->tex_fmt ||
        e->shadow_swizzle != s_ge->tex_swizzle)
        return "resident texture layout differs";
    if (s_ge->tex_fmt >= 4u && s_ge->tex_fmt <= 7u &&
        (!e->shadow_clut_valid || e->shadow_clut_fmt != s_ge->clut_fmt ||
         memcmp(e->shadow_clut, s_ge->clutram, sizeof(e->shadow_clut)) != 0))
        return "resident CLUT differs from GE state";
    uint32_t offset = 0;
    for (uint32_t level = 0; level <= e->mip.max_level; level++) {
        const uint32_t bytes = tex_level_bytes(e, level);
        if (bytes > e->shadow_bytes - offset ||
            !ge_capture_note_texture_level(level, e->shadow + offset, bytes))
            return "resident texture read is unrepresentable";
        offset += bytes;
    }
    return NULL;
}

static void tex_capture_cached_read(const TexEnt *e) {
    const char *reason = tex_capture_cached_source(e);
    if (reason && g_ge_capture_active) {
        fprintf(stderr, "GE_CAPTURE: cached texture at 0x%08x cannot be captured: %s\n",
                e->addr, reason);
        ge_capture_abort();
    }
}

static VkDescriptorSet tex_get(void) {
    s_tex_bound_scale = 1;
    s_tex_bound_cover[0] = s_tex_bound_cover[1] = 0;
    s_tex_bound_hm = 0;
    s_tex_cur = NULL;
    s_tex_words[0] = s_tex_words[1] = 0;
    s_hm_scratch = NULL;
    tex_xs_collect();
    /* A side declared above 512 holds its first 512 texels, sampled with the declared size's
     * coordinates (ge_tex_fetch_size, #5675). */
    int w = ge_tex_fetch_size(s_ge->tex_w), h = ge_tex_fetch_size(s_ge->tex_h);
    if (w <= 0 || h <= 0) return s_white_set;
    unsigned filter = tex_filter_variant(s_ge->tex_filter);
    int min_linear = (filter & 2u) != 0, mag_linear = (filter & 1u) != 0;
    int clamp_u = s_ge->tex_wrap & 1, clamp_v = (s_ge->tex_wrap >> 8) & 1;
    uint64_t key = (uint64_t)s_ge->tex_addr | ((uint64_t)s_ge->tex_fmt << 32)
                 | ((uint64_t)(uint32_t)w << 36) | ((uint64_t)(uint32_t)h << 46)
                 | ((uint64_t)s_ge->tex_swizzle << 56) | ((uint64_t)filter << 57)
                 | ((uint64_t)(unsigned)clamp_u << 59) | ((uint64_t)(unsigned)clamp_v << 60);
    key ^= (uint64_t)(s_ge->tex_bufw ? s_ge->tex_bufw : (uint32_t)s_ge->tex_w) << 16;   /* the pitch */
    if (s_ge->tex_fmt >= 4 && s_ge->tex_fmt <= 7)
        key ^= clut_hash() | 1;        /* distinct entry per (texture, palette) pair */
    /* Mip levels (#1373): every field that shapes the chain or its sampler is compared
     * exactly with the key. Every level reads the one CLUT RAM, so the key's palette hash
     * covers the levels too; the multi-CLUT bit, which moves where a level reads it, is in
     * the mip key (#2031). */
    TexMipKey mip;
    uint32_t mip_bytes[7] = {0};
    tex_mip_key(&mip);
    if (mip.max_level) {
        for (uint32_t i = 0; i < mip.max_level; i++) mip_bytes[i] = tex_level_source_size(i + 1u);
        tex_mip_targets_readback(&mip, mip_bytes);
    }
    uint32_t levels = mip.max_level + 1u;
    for (uint32_t i = 0; i < levels; i++)
        tex_view_read(i ? mip.addr[i - 1u] : s_ge->tex_addr, i ? mip_bytes[i - 1u] : tex_source_size());
    uint64_t hash = tex_hash();
    if (mip.max_level) hash = tex_mip_hash(hash, &mip, mip_bytes);
    uint64_t lookup_started = cpu_profile_now();
    TexEnt *const hit = tex_index_find(key, &mip);
    if (hit) {
        TexEnt *e = hit;
        cpu_profile_add(GEGPU_CPU_OBJECT_LOOKUP, lookup_started);
        if (s_cpu_profile) s_cpu_profile_stats.texture_hits++;
        e->lru = s_texlru++;
        const int rewritten = e->content_valid && e->hash == hash && tex_source_rewritten(e);
        if (e->content_valid && e->hash == hash && !rewritten) {
            if (sr_perf_enabled) sr_perf_texture_cache(1);
            e->pending = 1;
            if (xs_enabled()) tex_xs_retry(e, levels);
            tex_movie_refresh(e, levels);   /* #2111 */
            tex_dump_note(e, levels);
            if (g_ge_capture_active) tex_capture_cached_read(e);
            return tex_bind_set(e, levels);
        }
        if (!e->content_valid && e->hash == hash && tex_shadow_matches(e)) {
            e->content_valid = 1;
            /* A notified write left these bytes as they were; the picture may still have changed. */
            e->movie_clock = ~sr_movie_clock();
            tex_movie_refresh(e, levels);   /* #2111 */
            tex_note_valid();
            e->pending = 1;
            s_cnt_shadow_avoided++;
            if (sr_perf_enabled) sr_perf_texture_cache(1);
            if (xs_enabled()) tex_xs_retry(e, levels);
            tex_dump_note(e, levels);
            if (g_ge_capture_active) tex_capture_cached_read(e);
            return tex_bind_set(e, levels);
        }
        /* same texture state, new contents: update in place (cache stays bounded) */
        if (e->pending) submit_pending();
        if (!e->content_valid) s_cnt_shadow_required++;
        if (!tex_decode_upload(e->img, e->w, e->h, levels, e)) {
            /* The image may be partly undefined now: with no valid mark and no shadow, the next
             * lookup decodes again, whatever the content hash says. */
            e->content_valid = 0;
            tex_shadow_release(e);
            return s_white_set;
        }
        e->hash = hash;
        e->gen = ++s_tex_gen;
        e->content_valid = 1;
        e->movie_seq = tex_movie_match(e, levels);
        e->movie_clock = sr_movie_clock();
        tex_note_valid();
        tex_shadow_store(e);
        e->pending = 1;
        s_cnt_texup++;
        tex_xs_note_upload(e, levels);   /* s_texscratch still holds its levels, one after another */
        tex_dump_note(e, levels);
        return tex_bind_set(e, levels);
    }

    cpu_profile_add(GEGPU_CPU_OBJECT_LOOKUP, lookup_started);
    if (s_cpu_profile) s_cpu_profile_stats.texture_misses++;

    if (s_tex_n >= MAX_TEX) {
        submit_pending();   /* batches reference sets about to be freed */
        if (!tex_evict_lru() || s_tex_n >= MAX_TEX) {
            /* No free entry: the draw samples white rather than an entry past the cache. */
            if (!s_cnt_tex_evict_failed++)
                fprintf(stderr, "gegpu: texture cache full (%d entries) and its eviction could not retire "
                        "the GPU's work: textures are drawn white until it can\n", s_tex_n);
            return s_white_set;
        }
    }
    /* An earlier failed texture's objects go first; while the GPU's work still cannot be retired,
     * none is made (tex_slot_unmake has room for one failure's objects only). */
    if (!tex_left_retire()) return s_white_set;
    TexEnt *e = &s_tex[s_tex_n];
    memset(e, 0, sizeof(*e));
    e->hm_levels = tex_hm_levels_for(w, h, levels, min_linear);
    e->sheet = !tex_mip_chain_supported();
    int iw = w, ih = h;
    if (e->sheet) tex_sheet_size(levels, &iw, &ih);
    if (!tex_make(iw, ih, e->sheet ? 1u : levels, e->hm_levels, min_linear, mag_linear, clamp_u, clamp_v, &mip,
                  &e->img, &e->mem, &e->view, e->sheet ? NULL : &e->words, &e->smp))
        return s_white_set;
    e->w = w; e->h = h;
    if (e->hm_levels > 1u) tex_hm_note(e, mag_linear, clamp_u, clamp_v);
    if (!tex_decode_upload(e->img, w, h, levels, e)) { tex_hm_free(e); tex_slot_unmake(e); return s_white_set; }
    e->set = e->words ? make_texture_descriptor(e->view, e->smp, e->words, words_sampler(clamp_u, clamp_v), s_dpool_tex)
                      : make_descriptor(e->view, e->smp, s_dpool_tex);
    if (!e->set) { tex_hm_free(e); tex_slot_unmake(e); return s_white_set; }
    e->key = key; e->hash = hash;
    e->gen = ++s_tex_gen;
    e->w = w; e->h = h;
    e->addr = s_ge->tex_addr;
    e->bufw = s_ge->tex_bufw;
    e->bytes = tex_source_size();
    e->mip = mip;
    memcpy(e->mip_bytes, mip_bytes, sizeof(e->mip_bytes));
    tex_ent_set_ranges(e);
    tex_clean_forget(e);
    e->content_valid = 1;
    e->movie_seq = tex_movie_match(e, levels);
    e->movie_clock = sr_movie_clock();
    tex_note_valid();
    tex_shadow_store(e);
    e->pending = 1;
    e->lru = s_texlru++;
    s_cnt_texup++;
    tex_index_put(s_tex_n);
    s_tex_n++;
    tex_xs_note_upload(e, levels);   /* s_texscratch still holds its levels, one after another */
    tex_dump_note(e, levels);
    return tex_bind_set(e, levels);
}

#include "glyph_gpu.inc"   /* sharp game text (#2110): the rebuilt glyph rectangles of a cache entry */

/* ---- capture --------------------------------------------------------------------------- */

/* ---- edge clamp above 1x -------------------------------------------------------------------
 * The PSP samples a primitive's texture coordinate at the centre of each pixel it covers
 * (PSP-GE-SAMPLE-001). Above 1x each device pixel samples at its own centre, so the outer half of
 * an edge pixel samples past that pixel's centre: at 4x the first device row of a rectangle lies
 * 0.375 of a pixel further out than the PSP's sample. With linear filtering and repeat wrapping
 * that reaches texels the PSP never reads there, such as the opposite edge of the texture, and
 * draws a line along the edge that the PSP image does not have (LittleBigPlanet's loading screen).
 * A through-mode primitive whose u depends on x alone and v on y alone (sprites, and the
 * triangles of a screen-aligned rectangle) therefore carries the range its 1x pixel centres
 * sample, and psp.frag clamps each device sample to it: the outer band shows the edge pixel's own
 * sample, as the PSP's edge pixel does, and every sample inside the range is unchanged. At 1x the
 * device samples are those centres, so no primitive carries a range there and the picture stays
 * exactly as before. Rotated and transform-mode primitives carry none. */
static const float k_uv_box_free[4] = { 1.0f, 1.0f, 0.0f, 0.0f };
static float s_uv_box[4] = { 1.0f, 1.0f, 0.0f, 0.0f };

/* One axis: an edge from e0 to e1 (guest pixels, e0 < e1) with coordinate c0 at e0 and c1 at e1.
 * The pixel centres k + 0.5 it covers follow the rasteriser's top-left rule: a centre on the
 * left or top edge is covered, one on the right or bottom edge is not. *lo > *hi: none covered. */
static void uv_edge_axis(double e0, double e1, double c0, double c1, float *lo, float *hi) {
    const double first = ceil(e0 - 0.5) + 0.5, last = ceil(e1 - 0.5) - 0.5;
    if (!(e1 > e0) || last < first) { *lo = 1.0f; *hi = 0.0f; return; }
    const double slope = (c1 - c0) / (e1 - e0);
    const double a = c0 + (first - e0) * slope, b = c0 + (last - e0) * slope;
    *lo = (float)(a < b ? a : b);
    *hi = (float)(a < b ? b : a);
}

/* Whether a primitive drawn at `scale` gets a range: textured, through mode, above 1x. */
static int uv_edge_applies_at(int scale, int persp) {
    return scale > 1 && !persp && s_ge->tex_enable && !s_ge->clear;
}

static int uv_edge_applies(int persp) { return uv_edge_applies_at(s_scale, persp); }

/* A triangle with a horizontal and a vertical leg (at its snapped, rasterised positions) whose u
 * is constant along the vertical leg and v along the horizontal one has u a function of x alone
 * and v of y alone, as each half of a screen-aligned rectangle does, flipped or not. Its range
 * comes from its bounding box, which is the rectangle's, so both halves get the same range and a
 * device sample by their shared diagonal is clamped alike whichever half covers it. Any other
 * triangle keeps the free box. Sets s_uv_box for the next put_vert calls. */
static void tri_uv_edge_box(const GeVtx *A, const GeVtx *B, const GeVtx *C) {
    const GeVtx *p[3] = { A, B, C };
    float x[3], y[3];
    for (int i = 0; i < 3; i++) { x[i] = ge_corner_snap(p[i]->x, p[i]->rw); y[i] = ge_corner_snap(p[i]->y, p[i]->rw); }
    int hz = -1, vt = -1;   /* the legs, as edges i -> i + 1 */
    for (int i = 0; i < 3; i++) {
        const int j = (i + 1) % 3;
        if (y[i] == y[j] && x[i] != x[j] && p[i]->v == p[j]->v) hz = i;
        if (x[i] == x[j] && y[i] != y[j] && p[i]->u == p[j]->u) vt = i;
    }
    if (hz < 0 || vt < 0) return;
    const int h1 = (hz + 1) % 3, v1 = (vt + 1) % 3;
    const double xmin = fminf(x[0], fminf(x[1], x[2])), xmax = fmaxf(x[0], fmaxf(x[1], x[2]));
    const double ymin = fminf(y[0], fminf(y[1], y[2])), ymax = fmaxf(y[0], fmaxf(y[1], y[2]));
    const double du = ((double)p[h1]->u - p[hz]->u) / ((double)x[h1] - x[hz]);
    const double dv = ((double)p[v1]->v - p[vt]->v) / ((double)y[v1] - y[vt]);
    uv_edge_axis(xmin, xmax, p[hz]->u + (xmin - x[hz]) * du, p[hz]->u + (xmax - x[hz]) * du,
                 &s_uv_box[0], &s_uv_box[2]);
    uv_edge_axis(ymin, ymax, p[vt]->v + (ymin - y[vt]) * dv, p[vt]->v + (ymax - y[vt]) * dv,
                 &s_uv_box[1], &s_uv_box[3]);
}

/* The level of detail of a triangle whose level psp.frag picks per fragment (F_LODFRAG, #5779), put
 * into its box for the next put_vert calls. ge.c holds one value per span of 4 pixels of a row and
 * triangle, read at the span's reference pixel (raster_tri_lod_span, PSP-GE-MIP-001), so the shader
 * needs the triangle and not the fragment's own derivatives.
 *
 * Transform mode draws no edge clamp, so the whole box is free. It holds, as integers:
 *   box[0]  B.x (17 bits, 1/16 pixel) | the numerator's logarithm << 17 (12 bits, ge_lod_log16 + 2032)
 *   box[1]  B.y (17 bits) | the scissor's first column << 17 (9 bits) | C.y's top 2 bits << 26 | past the target << 30 | 1 << 31
 *   box[2]  C.x (17 bits) | C.y's low 15 bits << 17
 *   box[3]  the change of 1/w per pixel along a row, a float
 * Bit 31 of box[1] marks it: a free box has that bit clear. A is the provoking vertex, whose position
 * psp.vert passes on; B and C are swapped where that makes the area positive. ge.c keeps transform-mode
 * vertices inside the GE's 4096-pixel grid, so 17 bits hold every position less the drawing offset. A
 * triangle outside it, or one that fills half of the whole grid (the shader's edge functions need the
 * doubled area below 2^32 - 2^24), keeps the free box and takes its level from its own footprint.
 *
 * In through mode 1/w is 1 everywhere, so the numerator is the whole level of detail: it rides as the
 * high end of a free axis, below a larger low end that keeps the axis free. A triangle clamped on both
 * axes has u along x and v along y alone, where the fragment's own footprint is the same value. */
static void tri_lod_box(const GeVtx *A, const GeVtx *B, const GeVtx *C, int persp, int scissor_x) {
    long long ax = (long long)floorf(A->x * 16.0f + 0.375f), ay = (long long)floorf(A->y * 16.0f + 0.375f);
    long long bx = (long long)floorf(B->x * 16.0f + 0.375f), by = (long long)floorf(B->y * 16.0f + 0.375f);
    long long cx = (long long)floorf(C->x * 16.0f + 0.375f), cy = (long long)floorf(C->y * 16.0f + 0.375f);
    long long area2 = (bx - ax) * (cy - ay) - (cx - ax) * (by - ay);
    if (area2 == 0) return;   /* covers no pixel */
    /* The weights' steps with raster_tri's own operations and winding, so both round alike. */
    if (area2 < 0) {
        const GeVtx *t = B; B = C; C = t;
        long long s;
        s = bx; bx = cx; cx = s;
        s = by; by = cy; cy = s;
        area2 = -area2;
    }
    const float inv = 1.0f / (float)area2;
    const float w0_dx = -(float)(cy - by) * 16.0f * inv, w1_dx = -(float)(ay - cy) * 16.0f * inv;
    const float w0_dy = (float)(cx - bx) * 16.0f * inv, w1_dy = (float)(ax - cx) * 16.0f * inv;
    const float rho = ge_tri_lod_rho(w0_dx, w1_dx, w0_dy, w1_dy, A->u - C->u, B->u - C->u,
                                     A->v - C->v, B->v - C->v);
    if (!persp) {
        const int axis = s_uv_box[0] > s_uv_box[2] ? 0 : s_uv_box[1] > s_uv_box[3] ? 1 : -1;
        if (axis >= 0 && rho < FLT_MAX) { s_uv_box[axis] = FLT_MAX; s_uv_box[axis + 2] = rho; }
        return;
    }
    if (llabs(ax) >= 65536 || llabs(ay) >= 65536 || llabs(bx) >= 65536 || llabs(by) >= 65536 ||
        llabs(cx) >= 65536 || llabs(cy) >= 65536 || area2 >= 0xFF000000LL)
        return;
    const uint32_t pbx = (uint32_t)bx & 0x1FFFFu, pby = (uint32_t)by & 0x1FFFFu;
    const uint32_t pcx = (uint32_t)cx & 0x1FFFFu, pcy = (uint32_t)cy & 0x1FFFFu;
    const float q_dx = w0_dx * (A->rw - C->rw) + w1_dx * (B->rw - C->rw);
    uint32_t w[4];
    w[0] = pbx | (uint32_t)(ge_lod_log16(rho) + 127 * 16) << 17;
    /* A GPU may clip one that reaches past the target or the depth range, and round the corners that makes. psp.frag checks such a
     * triangle's pixels against its own edges. */
    const long long right = 16ll * FB_W, low = 16ll * FB_H;
    const int past = ax < 0 || bx < 0 || cx < 0 || ay < 0 || by < 0 || cy < 0 || ax > right || bx > right || cx > right ||
                     ay > low || by > low || cy > low || !(A->z >= 0.0f && A->z <= 65535.0f) ||
                     !(B->z >= 0.0f && B->z <= 65535.0f) || !(C->z >= 0.0f && C->z <= 65535.0f);
    w[1] = pby | (uint32_t)(scissor_x & 0x1FF) << 17 | (pcy >> 15) << 26 | (uint32_t)past << 30 | 1u << 31;
    w[2] = pcx | (pcy & 0x7FFFu) << 17;
    memcpy(&w[3], &q_dx, 4);
    memcpy(s_uv_box, w, sizeof w);
}

static void put_vert(float x, float y, float z, float rw, float u, float v, float fog,
                     int r, int g, int b, int a, uint32_t highlight) {
    GpuVert *o = &s_vcpu[s_nverts++];
    o->x = ge_corner_snap(x, rw); o->y = ge_corner_snap(y, rw); o->z = z; o->rw = rw;
    o->u = u; o->v = v; o->fog = fog;
    memcpy(o->box, s_uv_box, sizeof o->box);
    o->plane[3] = 0;
    uint32_t cr = (uint32_t)(r < 0 ? 0 : r > 255 ? 255 : r);
    uint32_t cg = (uint32_t)(g < 0 ? 0 : g > 255 ? 255 : g);
    uint32_t cb = (uint32_t)(b < 0 ? 0 : b > 255 ? 255 : b);
    uint32_t ca = (uint32_t)(a < 0 ? 0 : a > 255 ? 255 : a);
    o->rgba = cr | (cg << 8) | (cb << 16) | (ca << 24);
    o->highlight = highlight;
    if (s_tvcpu) s_tvcpu[s_nverts - 1u] = *o;
}

/* Ensure s_snapimg holds the CURRENT contents of `src`: pending batches submit first,
 * then the image is copied unless the previous snapshot already matches. Serves both
 * self-sampling (feedback) textures and the shader-blend destination read. */
static int snapshot_refresh(Target *src) {
    uint64_t target_started = cpu_profile_now();
    if (!src) {
        cpu_profile_add(GEGPU_CPU_SNAPSHOT_TARGET, target_started);
        return 0;
    }
    cpu_profile_add(GEGPU_CPU_SNAPSHOT_TARGET, target_started);
    s_replay_stats.snapshot_requests++;
    if (s_cpu_profile) s_cpu_profile_stats.snapshot_requests++;
    if (sr_perf_enabled) sr_perf_ge_event(SR_PERF_GE_SNAPSHOT_REQUEST, 1);
    if (s_nbatch) submit_pending();
    uint64_t decision_started = cpu_profile_now();
    if (s_snap_src == src && s_snap_srcgen == src->render_gen) {
        cpu_profile_add(GEGPU_CPU_SNAPSHOT_DECISION, decision_started);
        if (sr_perf_enabled) sr_perf_ge_event(SR_PERF_GE_SNAPSHOT_CACHE_HIT, 1);
        return 1;
    }
    cpu_profile_add(GEGPU_CPU_SNAPSHOT_DECISION, decision_started);
    if (cmd_batch_begin(0)) {
        /* Slot recycling/fence retirement happens inside cmd_batch_begin(). Start the
         * CPU-only region timer afterwards so GPU waits stay in boundary telemetry. */
        uint64_t region_started = cpu_profile_now();
        snapshot_copy_record(src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        cpu_profile_add(GEGPU_CPU_SNAPSHOT_REGION, region_started);
        if (!cmd_batch_record(SR_PERF_GE_SNAPSHOT_COPY)) return 0;
        s_replay_stats.snapshot_copies++;
        if (s_cpu_profile) s_cpu_profile_stats.snapshot_copies++;
        if (sr_perf_enabled) sr_perf_ge_event(SR_PERF_GE_SNAPSHOT_COPIED, 1);
    }
    uint64_t metadata_started = cpu_profile_now();
    snapshot_note_copied(src);
    s_cnt_snap++;
    cpu_profile_add(GEGPU_CPU_SNAPSHOT_METADATA, metadata_started);
    return 1;
}

/* PSP blend factor -> VkBlendFactor + shader premultiply flags. Never fails: factors
 * with no VK equivalent are approximated (see file header). */
static int map_factor(uint32_t f, int src_side, uint32_t fixed, int *need_const, int *premul) {
    switch (f & 0xF) {
        case 0: return src_side ? VK_BLEND_FACTOR_DST_COLOR : VK_BLEND_FACTOR_SRC_COLOR;
        case 1: return src_side ? VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR : VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case 2: return VK_BLEND_FACTOR_SRC_ALPHA;
        case 3: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case 4: return VK_BLEND_FACTOR_DST_ALPHA;
        case 5: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        /* 6-9: blend_needs_shader routes every doubled alpha factor to the shader blend;
         * these mappings remain only as the fallback approximation. */
        case 6:   /* 2*src alpha: the shader premultiplies rgb on the src side */
            if (src_side) { *premul = F_SA2X; return VK_BLEND_FACTOR_ONE; }
            return VK_BLEND_FACTOR_SRC_ALPHA;                  /* dst side: halved approx */
        case 7:
            if (src_side) { *premul = F_SA2XI; return VK_BLEND_FACTOR_ONE; }
            return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case 8: return VK_BLEND_FACTOR_DST_ALPHA;              /* 2*dst alpha approx */
        case 9: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        default:
            if ((fixed & 0xFFFFFF) == 0)        return VK_BLEND_FACTOR_ZERO;
            if ((fixed & 0xFFFFFF) == 0xFFFFFF) return VK_BLEND_FACTOR_ONE;
            *need_const = 1;
            return VK_BLEND_FACTOR_CONSTANT_COLOR;
    }
}

/* Two DISTINCT FIX constants: VK has a single blend-constant register. */
static int blend_dual_fix(uint32_t sfp, uint32_t dfp, uint32_t fixa, uint32_t fixb) {
    return sfp >= 10 && dfp >= 10 && ((fixa ^ fixb) & 0xFFFFFFu) != 0;
}

/* The blend states fixed-function Vulkan cannot express exactly for ANY framebuffer
 * (build_state adds the per-frame conditions: a 16-bit framebuffer and dither+blend, where
 * the PSP quantizes/dithers the blend RESULT on store, so the shader must see the final
 * colour). Shared with the blend parity matrix so both classify a state the same way.
 *  - absdiff (eq 5): |src - dst| needs both subtraction orders
 *  - equations 6 and 7, which pass the source colour through (PSP-GE-RASTER-001)
 *  - every doubled alpha factor (6-9): on the PSP 2a runs to 510 and 255 - 2a goes
 *    negative (PSP-GE-RASTER-001), which no VK factor or clamped premultiply reproduces
 *  - two DISTINCT FIX constants
 * min/max (eq 3/4) are exact in fixed function: both PSP and VK ignore the factors. */
static int blend_needs_shader(uint32_t sfp, uint32_t dfp, uint32_t eq, uint32_t fixa, uint32_t fixb) {
    if (eq == 3 || eq == 4) return 0;
    return eq >= 5 || (sfp >= 6 && sfp <= 9) || (dfp >= 6 && dfp <= 9) ||
           blend_dual_fix(sfp, dfp, fixa, fixb);
}

/* Stencil states that never read the destination, for an 8888 target outside clear mode. A
 * test that always passes never runs the stencil-fail op, and the depth-fail op must be KEEP
 * wherever the depth test can fail (any other depth-fail op stores its value on the pixels the
 * pipeline depth test drops, so that state keeps the shader's stencil and append_depth_blind's
 * two batches or append_stencil_passes' set), so a written pixel stores the depth-pass op's
 * value under the alpha write mask (ge.c put_px_rgba_tested):
 *  - KEEP, or a mask that keeps all eight bits: the old stencil, which the colour write mask
 *    preserves (SFIX_KEEP), as for a draw without the stencil test;
 *  - ZERO or REPLACE under a mask of 0: a constant, 0 or the unmasked reference. Unblended,
 *    the shader stores it as its alpha (F_SALPHA). Blended, the alpha blend factors ZERO and
 *    ZERO store 0 (PipeKey.azero), while the colour factors still read the source alpha; no
 *    blend factor stores another constant, so those keep the shader.
 * This path can use the pipeline blend, within two steps of ge.c per channel. A blend that needs
 * the shader, dither, the stencil-reading ops (INVERT, INCR, DECR), a test that compares, a
 * partial alpha mask and a 16-bit target keep the shader's stencil (SFIX_NONE), which reads a
 * destination snapshot and splits overlapping primitives. In a title that tags its blended
 * sprites with REPLACE 0, those splits and copies are most of the GPU replay's CPU cost
 * (#1931). */
enum { SFIX_NONE = -1, SFIX_KEEP = -2 };
static int stencil_fixed_alpha(const GeState *g) {
    if ((g->fbfmt & 3u) != 3u || (g->stencil_test & 7u) != 1u) return SFIX_NONE;
    const int blended = g->blend_enable != 0;
    if (blended && (g->dither_enable ||
                    blend_needs_shader(g->blend_mode & 0xFu, (g->blend_mode >> 4) & 0xFu,
                                       (g->blend_mode >> 8) & 7u, g->blend_fixa, g->blend_fixb)))
        return SFIX_NONE;
    const uint32_t amask = (uint32_t)g->mask_alpha & 0xFFu, zpass = (g->stencil_op >> 16) & 7u;
    if (amask == 0xFFu) return SFIX_KEEP;
    /* A depth-fail op that can run is not the depth-pass op's value (stencil passes) or is drawn
     * by a stencil batch (agreeing ops): the shader's stencil either way. */
    if (g->ztest_enable && (g->ztest & 7u) != 1u && ((g->stencil_op >> 8) & 7u) != 0u) return SFIX_NONE;
    if (zpass == 0u) return SFIX_KEEP;
    if (amask != 0u) return SFIX_NONE;
    const int value = zpass == 1u ? 0 : zpass == 2u ? (int)((g->stencil_test >> 8) & 0xFFu) : -1;
    if (value < 0 || (blended && value != 0)) return SFIX_NONE;
    return value;
}

/* psp.frag's stencil arithmetic, on the 8-bit values the shader reads and stores: quant_alpha,
 * stencil_op, and the comparison of its stencil test. */
static uint32_t sh_quant_alpha(uint32_t a, uint32_t fmt) {
    if (fmt == 1u) return a >= 128u ? 255u : 0u;
    if (fmt == 2u) return ((a >> 4) << 4) | (a >> 4);
    if (fmt == 0u) return 255u;
    return a;
}

static uint32_t sh_stencil_op(uint32_t op, uint32_t old, uint32_t ref, uint32_t fmt) {
    switch (op & 7u) {
        case 1: return 0u;
        case 2: return ref;
        case 3: return ~old & 0xFFu;
        case 4:
            if (fmt == 3u) return old < 255u ? old + 1u : old;
            if (fmt == 1u) return 255u;
            if (fmt == 2u) return old < 0xF0u ? old + 0x10u : old;
            return old;
        case 5:
            if (fmt == 2u) return old >= 0x10u ? old - 0x10u : old;
            if (fmt == 1u) return 0u;
            return old > 0u ? old - 1u : old;
        default: return old;
    }
}

static int sh_stencil_pass(uint32_t func, uint32_t ref, uint32_t val) {
    switch (func & 7u) {
        case 0: return 0;
        case 1: return 1;
        case 2: return ref == val;
        case 3: return ref != val;
        case 4: return ref < val;
        case 5: return ref <= val;
        case 6: return ref > val;
        default: return ref >= val;
    }
}

/* A write-once stencil state: at a pixel, the first fragment that passes the stencil and depth
 * tests stores a stencil that fails the same test, so every later fragment of the state leaves the
 * pixel alone (the title's draw-once mask: NOTEQUAL against a bit, REPLACE with that bit set).
 * `test` and `ops` are the batch's bl[2] and bl[3]: GE_STENCILTEST, and GE_STENCILOP with the alpha
 * write mask in bits 24-31. It holds when
 *  - the stencil-fail op is KEEP, so a fragment that fails the test changes nothing (the
 *    depth-fail op is KEEP wherever the depth test can fail: stencil_gpu_supported); and
 *  - for every stencil the format can hold that passes the test, the stencil the depth-pass op
 *    stores over it, under the alpha write mask and on the format's lattice, fails the test. A
 *    565 target reads every stencil as 0, so there a passing test passes again.
 * Such a pixel ends as one fragment over the destination from before the run, whichever
 * primitives overlap there: what one snapshot gives every fragment. Vulkan keeps the last
 * fragment where ge.c keeps the first, so submit_range draws the batch last triangle first.
 * build_state adds the depth condition and leaves out a batch that textures from its own
 * target. */
static int stencil_write_once(uint32_t fmt, uint32_t test, uint32_t ops) {
    const uint32_t func = test & 7u, sref = (test >> 8) & 0xFFu, smask = (test >> 16) & 0xFFu;
    const uint32_t zpass = (ops >> 16) & 7u;
    if ((ops & 7u) != 0u) return 0;
#if SR_GPU_STENCIL_ONCE_MUTANT == 2
    return 1;
#endif
    const uint32_t ref = sref & smask, amask = sh_quant_alpha((ops >> 24) & 0xFFu, fmt);
    for (uint32_t old = 0; old < 256u; old++) {
        if (fmt == 0u ? old != 0u : sh_quant_alpha(old, fmt) != old) continue;   /* not a stored value */
        if (!sh_stencil_pass(func, ref, old & smask)) continue;
        const uint32_t stored = (sh_quant_alpha(sh_stencil_op(zpass, old, sref, fmt), fmt) & ~amask) | (old & amask);
        if (sh_stencil_pass(func, ref, (fmt == 0u ? 0u : stored) & smask)) return 0;
    }
    return 1;
}

/* Whether a stencil state under the depth test takes append_depth_blind's two batches: its
 * depth-fail and depth-pass ops agree and are not KEEP, and the single batch cannot draw it. One
 * batch is exact when the depth test always passes (the depth-fail op never runs) and the
 * stencil-fail op is KEEP or never runs (stencil_gpu_supported's rule). `func` is the stencil test
 * function, `ops` the packed ops (sfail | zfail << 8 | zpass << 16). */
static int stencil_split_needed(int ztest_on, int zalways, uint32_t func, uint32_t ops) {
    const uint32_t sfail = ops & 7u, zfail = (ops >> 8) & 7u;
    if (!ztest_on || zfail == 0u || zfail != ((ops >> 16) & 7u)) return 0;
    return !(zalways && (sfail == 0u || (func & 7u) == 1u));
}

/* Whether a stencil state under the depth test takes append_stencil_passes' set (#3282): neither
 * the single batch nor append_depth_blind's pair draws it, because a stencil-fail op that is not
 * KEEP runs (the stencil test can fail), or a depth-fail op that is not KEEP runs (the stencil test
 * can pass and the depth test fail) and differs from the depth-pass op. Arguments as for
 * stencil_split_needed. */
static int stencil_passes_needed(int ztest_on, int zalways, uint32_t func, uint32_t ops) {
    const uint32_t sfail = ops & 7u, zfail = (ops >> 8) & 7u;
    func &= 7u;
    if (!ztest_on || stencil_split_needed(ztest_on, zalways, func, ops)) return 0;
    return (sfail != 0u && func != 1u) || (zfail != 0u && !zalways && func != 0u);
}

/* The PSP stencil test that passes exactly where `func` (GE_STENCILTEST bits 0-2) fails:
 * NEVER/ALWAYS, EQUAL/NOTEQUAL, LESS/GEQUAL and LEQUAL/GREATER swap (ge.c stencil_test_pass). */
static uint32_t stencil_func_inverse(uint32_t func) {
    static const uint8_t inv[8] = { 1u, 0u, 3u, 2u, 7u, 6u, 5u, 4u };
    return inv[func & 7u];
}

/* The Vulkan compare op that passes exactly where `op` fails: VkCompareOp numbers NEVER 0 to
 * ALWAYS 7 so that each op's complement is 7 - op. */
_Static_assert(VK_COMPARE_OP_NEVER + VK_COMPARE_OP_ALWAYS == 7 && VK_COMPARE_OP_LESS + VK_COMPARE_OP_GREATER_OR_EQUAL == 7 &&
               VK_COMPARE_OP_EQUAL + VK_COMPARE_OP_NOT_EQUAL == 7 && VK_COMPARE_OP_LESS_OR_EQUAL + VK_COMPARE_OP_GREATER == 7,
               "VkCompareOp complements sum to 7");
static uint8_t zfunc_inverse(uint8_t op) { return (uint8_t)(7u - (op & 7u)); }

/* Find the target that holds VRAM offset `a` (gpu_valid not required). The GE has no buffer height
 * register, so a target's span below is its widest case, 272 rows (or the rows inside VRAM,
 * target_rows): a title that stacks short targets puts the next target's base inside that span.
 * The nearest base at or below `a` owns the address. */
static Target *target_containing(uint32_t a) {
    Target *best = NULL;
    for (int i = 0; i < MAX_TGT; i++) {
        Target *t = &s_tgts[i];
        if (!t->used) continue;
        if (a < t->fba || a >= t->fba + tgt_span_bytes(t)) continue;
        /* The far part of a row wider than the image is not the target's (#3287): another buffer of
         * the same stride may stand there, beside it. */
        if (t->stride > FB_W && (a - t->fba) / (t->fmt == 3u ? 4u : 2u) % t->stride >= FB_W) continue;
        if (!best || t->fba > best->fba || (t->fba == best->fba && t->gpu_valid && !best->gpu_valid))
            best = t;
    }
    return best;
}

/* The depth buffer the renderer holds whose span (its stride times its rows of 16-bit values from
 * its base, ge_zbuf_rows) holds VRAM offset `a`, or NULL. A texture that starts there and inside a colour target
 * reads whichever of the two was written last (build_state). */
static DepthEnt *depth_containing(uint32_t a) {
    for (int i = 0; i < MAX_DEP; i++) {
        DepthEnt *d = &s_deps[i];
        if (d->used && a >= d->zba &&
            a < d->zba + d->zstride * ge_zbuf_rows(0x04000000u + d->zba, d->zstride) * 2u) return d;
    }
    return NULL;
}

/* When the pixels that `src`'s image holds of the bound texture were last drawn (cseq): by `src`, if it ever
 * drew there, or by a target whose write-back brought them; 0 when they are guest VRAM's (#5936). The texture's texels
 * are taken for pixels of `src`, as in the direct bind that this decides on. A box that the list of
 * write-backs no longer holds counts: where it lay is not known. */
static uint64_t target_age_in_texture(const Target *src) {
    const uint64_t bpp = src->fmt == 3u ? 4u : 2u;
    const VramBox tex = { vram_off(s_ge->tex_addr), (uint64_t)src->stride * bpp, bpp, 0, 0, s_ge->tex_w, s_ge->tex_h };
    uint64_t age = src->took_lost;
    if (src->cseq > age && target_box_meets(src, src->drew.x0, src->drew.y0, src->drew.x1, src->drew.y1, &tex))
        age = src->cseq;
    for (int i = 0; i < TOOK_BOXES; i++)
        if (src->took[i].seq > age && vram_boxes_meet(&src->took[i].box, &tex)) age = src->took[i].seq;
    return age;
}

/* Whether the depth that was ever drawn into `d` reaches the bound texture. */
static int depth_drawn_in_texture(const DepthEnt *d) {
    const GeState *g = s_ge;
    const uint64_t t0 = vram_off(g->tex_addr);
    uint64_t z0, z1;
    depth_guest_span(d, &d->drew, &z0, &z1);
    return t0 < z1 && z0 < t0 + tex_span_size(g->tex_bufw, g->tex_w, g->tex_h);
}

static int hook_vram_read(uint32_t addr, uint32_t bytes);
static int target_sync_cpu_writes(Target *t);
static int vram_read_meets_queued(uint64_t off0, uint64_t off1, uint32_t addr, uint32_t bytes);

/* The box of guest VRAM that the box `b` of depth takes, as the CPU sees it (depth_drawn_over). */
static VramBox depth_vram_box(const DepthEnt *d, const SnapRect *b) {
    const uint64_t row = (uint64_t)d->zstride * 2u;
    if (!d->depth_8888 && row == 1024u && !(d->zba & 0x3FFFu))
        return (VramBox){ d->zba, row, 2u, b->x0 & ~63, b->y0 & ~15, (b->x1 + 63) & ~63, (b->y1 + 15) & ~15 };
    uint64_t lo, hi;
    depth_guest_span(d, b, &lo, &hi);
    return (VramBox){ lo, hi - lo, 1u, 0, 0, (int)(hi - lo), 1 };
}

/* May the image of `src` be bound as it is for the bound texture, as far as depth goes? Returns 0 when depth newer
 * than the image lies on the texture's rows in it, or when queued draws that the answer
 * depends on did not submit: the texture is then decoded from guest VRAM. Queued draws count when the current depth
 * buffer shares the texture's bytes: their depth, and their colour, which makes the image newer. Another picture's
 * newer pixels there are not asked for here: rtt_sync_shared_rows brings them into the image, for the texels that
 * each primitive reads and not for the texture's declared size (#5361). The texture's stride is the target's. No
 * depth buffer lies in main RAM (#3286). */
static int target_image_settle(Target *src) {
    if (key_is_ram(src->fba)) return 1;
    const uint64_t bpp = src->fmt == 3u ? 4u : 2u, row = (uint64_t)src->stride * bpp;
    const uint32_t off = vram_off(s_ge->tex_addr);
    const int left = (int)tgt_rows(src) - (int)((off - src->fba) / row), h = s_ge->tex_h < left ? s_ge->tex_h : left;
    const VramBox tex = { off, row, bpp, 0, 0, s_ge->tex_w, h };
    const uint32_t bytes = h > 0 ? (uint32_t)((uint64_t)h * row) : 0u;
    if (!bytes) return 1;
    if (s_nbatch && s_cur && s_cur->dep && depth_span_overlaps(s_cur->dep, 0x04000000u + off, bytes) &&
        vram_read_meets_queued(off, (uint64_t)off + bytes, 0x04000000u + off, bytes) && !submit_pending()) return 0;
    for (int i = 0; i < MAX_DEP; i++) {
        const DepthEnt *d = &s_deps[i];
        if (!d->used || snap_rect_empty(&d->drew)) continue;
        const VramBox z = depth_vram_box(d, &d->drew);
        if (vram_boxes_meet(&z, &tex) && d->zseq > target_age_in_texture(src)) return 0;
    }
    return 1;
}

/* Whether the texture, `toff` bytes into a target of `stride` pixels in format `fmt`, is that
 * target's image as it is: the same pixel format (or an 8888 target read as CLUT32 with nearest
 * filtering both ways, #3216), pixel-aligned, with its stride, not swizzled, without mip levels and not
 * through a reordering view of VRAM, inside the columns the image holds of a wide row (#3287), and with
 * a stride of whole 16-byte lines, which is how a texture's rows are read. Any other read decodes guest
 * memory. */
static int tex_is_target_image(uint32_t stride, uint32_t fmt, uint32_t toff) {
    const GeState *g = s_ge;
    const int palette = g->tex_fmt == 7u && fmt == 3u && (g->clut_fmt & 3u) == 3u &&
                        tex_filter_variant(g->tex_filter) == 0u && (g->tex_filter & 0x101u) == 0u;
    const uint32_t bpp = fmt == 3u ? 4u : 2u;
    return (g->tex_fmt == fmt || palette) && !(is_vram(g->tex_addr) && (g->tex_addr & 0x00200000u)) &&
           !ge_tex_mip_active(g) && !g->tex_swizzle && (g->tex_bufw == stride || g->tex_bufw == 0) && toff % bpp == 0 &&
           (stride <= FB_W || toff / bpp % stride + (uint32_t)ge_tex_fetch_size(g->tex_w) <= FB_W) &&
           ge_tex_row_bytes(stride, bpp * 8u) == stride * bpp;
}

/* 1 while build_state binds a texture whose texels the primitive reads below the rows of the render
 * target it starts in (tex_bind_span), and the texel rows [s_span_r0, s_span_r1) it reads; build_state
 * widens them to the rows that the bound texture holds. */
static int s_tex_span, s_span_r0, s_span_r1;
/* 1 while the whole of such a texture is decoded after only its sampled rows were written back: the decode
 * asks for no more. What a picture owes in the other rows is old in the decoded texture, which no primitive reads
 * there: its write-back, which any use of those rows brings, drops the texture from the cache. */
static int s_span_decoding;

/* ---- a texture put together from the pictures below each other (#3311) ----------------------
 * Texel rows past the 272 of the target a texture starts in are often the next picture's, drawn by the
 * GPU too. Such a texture is copied together on the GPU, each row from the image of the target that
 * holds it, instead of reading the pictures back to guest VRAM and decoding them. Every target has the
 * same render scale, so the copy is exact at every scale, and the texture is then bound as a target's
 * own image is. An image here holds the rows from VRAM offset `base` on, one per `stride` pixels, and
 * knows for each row which write of which target it shows, so an unchanged picture is copied once. */
#define SPAN_IMAGES 4
typedef struct {
    uint32_t base, stride, fmt;
    VkImage img; VkDeviceMemory mem; VkImageView view; VkImageLayout layout;
    VkDescriptorSet set[TEX_FILTER_VARIANTS];
    uint64_t lru;
    struct { uint64_t born, wgen; } row[GE_TEX_FETCH_MAX];
} SpanImage;
static SpanImage s_span[SPAN_IMAGES];
static uint64_t s_span_lru;
static int s_span_failed;                  /* an image could not be made: read back until the scale changes */

static int vram_read_meets_drawn(const Target *t, uint64_t off0, uint64_t off1);
static int depth_owes_span(const DepthEnt *d, uint32_t first, uint32_t bytes);

static void span_image_free(SpanImage *p) {
    for (unsigned v = 0; v < TEX_FILTER_VARIANTS; v++)
        if (p->set[v]) vkFreeDescriptorSets(s_dev, s_dpool_fix, 1, &p->set[v]);
    if (p->view) vkDestroyImageView(s_dev, p->view, NULL);
    if (p->img) vkDestroyImage(s_dev, p->img, NULL);
    if (p->mem) vkFreeMemory(s_dev, p->mem, NULL);
    memset(p, 0, sizeof *p);
}

/* The GPU is idle: the scale changes, or the renderer ends. */
static void span_images_release(void) {
    for (int i = 0; i < SPAN_IMAGES; i++) span_image_free(&s_span[i]);
    s_span_failed = 0;
    s_flushgen++;                          /* no kept state binds one any more */
}

/* The image for rows from `base` on, with nothing in it that is known if it is new; NULL when none can be
 * made. An image taken over may still be read by batches that wait: the copy submits them first. */
static SpanImage *span_image_for(uint32_t base, uint32_t stride, uint32_t fmt) {
    const int most = s_scale <= 2 ? SPAN_IMAGES : s_scale <= 4 ? 2 : 1;   /* 16 MiB each at 4x */
    SpanImage *p = &s_span[0];
    for (int i = 0; i < most; i++) {
        SpanImage *e = &s_span[i];
        if (e->img && e->base == base && e->stride == stride && e->fmt == fmt) { e->lru = ++s_span_lru; return e; }
        if (e->lru < p->lru) p = e;
    }
    if (!p->img) {
        ImageFail fail;
        if (s_span_failed) return NULL;
        p->layout = VK_IMAGE_LAYOUT_UNDEFINED;
        int ok = make_image_quiet((uint32_t)SCL_W, (uint32_t)(GE_TEX_FETCH_MAX * s_scale), 1u, VK_FORMAT_R8G8B8A8_UNORM,
                                  VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, &p->img, &p->mem, &fail) &&
                 make_view(p->img, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, &p->view);
        for (unsigned v = 0; ok && v < TEX_FILTER_VARIANTS; v++)
            ok = (p->set[v] = make_descriptor(p->view, s_smp[v], s_dpool_fix)) != VK_NULL_HANDLE;
        if (!ok) {
            span_image_free(p);
            s_span_failed = 1;
            fprintf(stderr, "gegpu: no image for a texture that spans pictures: they are read back instead\n");
            return NULL;
        }
    }
    memset(p->row, 0, sizeof p->row);
    p->base = base; p->stride = stride; p->fmt = fmt;
    p->lru = ++s_span_lru;
    return p;
}

/* The rows [*y0, *y1) of a texture from `base` on that target `t`'s image holds as they are: its stride and
 * format, and its rows on the texture's. Empty for any other target. */
static void span_target_rows(const Target *t, uint32_t base, uint32_t stride, uint32_t fmt, int h, int *y0, int *y1) {
    const int row = (int)(stride * (fmt == 3u ? 4u : 2u)), at = (int)t->fba - (int)base;
    *y0 = *y1 = 0;
    if (!t->used || !t->gpu_valid || t->stride != stride || t->fmt != fmt || at % row) return;
    const int first = at / row, end = first + (int)tgt_rows(t);
    *y0 = first > 0 ? first : 0;
    *y1 = end < h ? end : h;
    if (*y1 < *y0) *y1 = *y0;
}

/* Which target's image holds each of the rows [r0, r1), into `own`. Returns 0 when one is held by none, when
 * another target's pixels there wait to be written to guest VRAM, or when depth was ever drawn there.
 * The texture then takes the guest words at 1x. */
static int span_owners(uint32_t base, uint32_t stride, uint32_t fmt, int h, int r0, int r1, int8_t *own) {
    const uint32_t row = stride * (fmt == 3u ? 4u : 2u);
    memset(own + r0, -1, (size_t)(r1 - r0));
    for (int i = 0; i < MAX_TGT; i++) {
        int y0, y1;
        span_target_rows(&s_tgts[i], base, stride, fmt, h, &y0, &y1);
        if (y0 < r0) y0 = r0;
        if (y1 > r1) y1 = r1;
        /* Of two images with a row, the one that drew there since guest VRAM last had it. */
        for (int y = y0; y < y1; y++)
            if (own[y] < 0 || vram_read_meets_drawn(&s_tgts[i], base + (uint64_t)y * row, base + (uint64_t)(y + 1) * row))
                own[y] = (int8_t)i;
    }
    for (int y = r0, end; y < r1; y = end) {
        if (own[y] < 0) return 0;
        for (end = y + 1; end < r1 && own[end] == own[y]; end++) {}
        const uint64_t o0 = base + (uint64_t)y * row, o1 = base + (uint64_t)end * row;
        for (int i = 0; i < MAX_TGT; i++)
            if (i != own[y] && vram_read_meets_drawn(&s_tgts[i], o0, o1)) return 0;
        for (int i = 0; i < MAX_DEP; i++) {
            const DepthEnt *d = &s_deps[i];
            uint64_t z0, z1;
            if (!d->used) continue;
            if (d->guest_dirty && depth_owes_span(d, 0x04000000u + (uint32_t)o0, (uint32_t)(o1 - o0))) return 0;
            depth_guest_span(d, &d->drew, &z0, &z1);
            if (o0 < z1 && z0 < o1) return 0;
        }
    }
    return 1;
}

/* Copy the rows [r0, r1) whose image row is not what `own`'s target holds now. */
static int span_copy(SpanImage *p, int r0, int r1, const int8_t *own) {
    const uint32_t row = p->stride * (p->fmt == 3u ? 4u : 2u);
#define SPAN_CURRENT(y) (p->row[y].born == s_tgts[own[y]].born && p->row[y].wgen == s_tgts[own[y]].wgen)
    int y = r0;
    while (y < r1 && SPAN_CURRENT(y)) y++;
    if (y == r1) return 1;
    if (s_nbatch && !submit_pending()) return 0;   /* they read the image as it is */
    if (!cmd_batch_begin(0)) return 0;
    to_layout(s_cmd, p->img, VK_IMAGE_ASPECT_COLOR_BIT, &p->layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    for (int end; y < r1; y = end) {
        end = y + 1;
        if (SPAN_CURRENT(y)) continue;
        Target *t = &s_tgts[own[y]];
        while (end < r1 && own[end] == own[y] && !SPAN_CURRENT(end)) end++;
        to_layout(s_cmd, t->img, VK_IMAGE_ASPECT_COLOR_BIT, &t->layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkImageCopy ic = {0};
        ic.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ic.srcSubresource.layerCount = 1;
        ic.dstSubresource = ic.srcSubresource;
        ic.srcOffset.y = (y - ((int)t->fba - (int)p->base) / (int)row) * s_scale;
        ic.dstOffset.y = y * s_scale;
        ic.extent.width = (uint32_t)((p->stride < FB_W ? (int)p->stride : FB_W) * s_scale);
        ic.extent.height = (uint32_t)((end - y) * s_scale);
        ic.extent.depth = 1;
        vkCmdCopyImage(s_cmd, t->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       p->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
        to_layout(s_cmd, t->img, VK_IMAGE_ASPECT_COLOR_BIT, &t->layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        for (int k = y; k < end; k++) { p->row[k].born = t->born; p->row[k].wgen = t->wgen; }
        s_cnt_span_copy++;
    }
#undef SPAN_CURRENT
    to_layout(s_cmd, p->img, VK_IMAGE_ASPECT_COLOR_BIT, &p->layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (cmd_batch_record(SR_PERF_GE_SNAPSHOT_COPY)) return 1;
    memset(p->row, 0, sizeof p->row);
    return 0;
}

/* The current texture, whose texel rows [s_span_r0, s_span_r1) a primitive reads and which starts in
 * target `src`, put together from the targets' images; its first column goes to `*col`. NULL when a row is
 * in no image of the texture's stride and format, or newer elsewhere: the caller decodes guest VRAM. The
 * rows widen to all that the pictures read hold, so the triangles of a list copy each picture once. */
static SpanImage *span_texture(const Target *src, uint32_t *col) {
    const uint32_t bpp = src->fmt == 3u ? 4u : 2u, row = src->stride * bpp;
    const uint32_t toff = vram_off(s_ge->tex_addr) - src->fba, base = src->fba + toff / row * row;
    const int h = ge_tex_fetch_size(s_ge->tex_h);
    *col = toff % row / bpp;
    if (s_ge->tex_bufw != src->stride || g_ge_capture_active ||
        *col + (uint32_t)ge_tex_fetch_size(s_ge->tex_w) > (src->stride < FB_W ? src->stride : (uint32_t)FB_W)) return NULL;
    int r0 = s_scale > 1 ? 0 : s_span_r0, r1 = s_scale > 1 ? h : s_span_r1;   /* above 1x samples lie between centres */
    const uint64_t o0 = base + (uint64_t)r0 * row, o1 = base + (uint64_t)r1 * row;
    if (vram_read_meets_queued(o0, o1, 0x04000000u + (uint32_t)o0, (uint32_t)(o1 - o0)) && !submit_pending()) return NULL;
    for (int i = 0; i < MAX_TGT; i++) {
        int y0, y1;
        span_target_rows(&s_tgts[i], base, src->stride, src->fmt, h, &y0, &y1);
        if (y0 < y1 && !target_sync_cpu_writes(&s_tgts[i])) return NULL;
    }
    int8_t own[GE_TEX_FETCH_MAX];
    if (!span_owners(base, src->stride, src->fmt, h, r0, r1, own)) return NULL;
    int w0 = r0, w1 = r1;
    for (int y = r0; y < r1; y++) {
        int y0, y1;
        if (y > r0 && own[y] == own[y - 1]) continue;
        span_target_rows(&s_tgts[own[y]], base, src->stride, src->fmt, h, &y0, &y1);
        if (y0 < w0) w0 = y0;
        if (y1 > w1) w1 = y1;
    }
    if ((w0 < r0 || w1 > r1) && span_owners(base, src->stride, src->fmt, h, w0, w1, own)) { r0 = w0; r1 = w1; }
    else if (!span_owners(base, src->stride, src->fmt, h, r0, r1, own)) return NULL;
    SpanImage *p = span_image_for(base, src->stride, src->fmt);
    if (!p || !span_copy(p, r0, r1, own)) return NULL;
    s_span_r0 = r0; s_span_r1 = r1;
    s_cnt_span_bind++;
    return p;
}

/* The GE write mask (PMSKC, PMSKA) in the framebuffer format's native bits, each channel expanded
 * back to eight by bit replication (ge.c fb_write_mask_native): 0 writes the whole channel, 0xFF
 * keeps it, anything else is partial. Mask bits below the stored ones never count: 0x070307 on a
 * 5650 target masks nothing. A 5650 pixel has no alpha bits, so its alpha is never masked. */
typedef struct { uint32_t c[4]; } NativeMask;   /* R, G, B, A */
static NativeMask native_write_mask(const GeState *g) {
    static const uint8_t bits[4][4] = { { 5, 6, 5, 0 }, { 5, 5, 5, 1 }, { 4, 4, 4, 4 }, { 8, 8, 8, 8 } };
    const uint32_t mask = (g->mask_rgb & 0x00FFFFFFu) | (((uint32_t)g->mask_alpha & 0xFFu) << 24);
    NativeMask m;
    for (int i = 0; i < 4; i++) {
        const uint32_t n = bits[g->fbfmt & 3u][i];
        uint32_t v = n ? ((mask >> (8 * i)) & 0xFFu) >> (8u - n) << (8u - n) : 0u;
        for (uint32_t have = n; n && have < 8u; have *= 2u) v |= v >> have;
        m.c[i] = v;
    }
    return m;
}

/* Does the state need psp.frag's write mask merge (BL_WMASK)? It does when a channel it writes has a
 * partial mask: colour outside clear mode, and in clear mode the planes the clear writes. A draw's
 * alpha is the stencil, which the shader stores under its own mask. */
static int write_mask_partial(const GeState *g, const NativeMask *m) {
    const int color = !g->clear || (g->clear_mode & 0x100u), alpha = g->clear && (g->clear_mode & 0x200u);
    for (int i = 0; i < 4; i++)
        if ((i < 3 ? color : alpha) && m->c[i] != 0u && m->c[i] != 0xFFu) return 1;
    return 0;
}

/* ---- palettes of render targets read as CLUT32 (#3216) -----------------------------------
 * A title may draw into an 8888 target and then sample it as a CLUT32 texture: each texel's four
 * bytes are one index, and CLUTFORMAT's shift and mask pick the byte that reads the palette (a
 * colour ramp applied one channel per pass). The target's image is bound directly and psp.frag
 * does the lookup, so nothing is read back or decoded. The shader shifts the texel and keeps the
 * low eight bits; the table here already holds, for each of those 256 values, the entry ge.c's
 * clut_index picks ((value & mask) | start, inside CLUT RAM), which is the same entry because the
 * mask has eight bits. Only an 8888 CLUT is handled: its entries are the image's bytes as they
 * are. Other reads keep the VRAM decoder. */
typedef struct {
    int used;
    uint64_t key;
    uint32_t lru;
    VkImage img; VkDeviceMemory mem; VkImageView view; VkSampler smp;
    VkImageLayout layout;
    VkDescriptorSet set;
} PalEnt;
static PalEnt s_pal[PAL_SLOTS];
static uint32_t s_pal_clock;

static void pal_release(void) {
    for (unsigned i = 0; i < PAL_SLOTS; i++) {
        PalEnt *e = &s_pal[i];
        if (e->set) vkFreeDescriptorSets(s_dev, s_dpool_fix, 1, &e->set);
        if (e->smp) vkDestroySampler(s_dev, e->smp, NULL);
        if (e->view) vkDestroyImageView(s_dev, e->view, NULL);
        if (e->img) vkDestroyImage(s_dev, e->img, NULL);
        if (e->mem) vkFreeMemory(s_dev, e->mem, NULL);
    }
    memset(s_pal, 0, sizeof(s_pal));
    s_pal_clock = 0;
}

/* The set of the loaded CLUT under the current CLUTFORMAT, or VK_NULL_HANDLE when it cannot be
 * made (the caller then decodes from VRAM). */
static VkDescriptorSet pal_get(const GeState *g) {
    if ((g->clut_fmt & 3u) != 3u) return VK_NULL_HANDLE;
    const uint64_t key = clut_hash();          /* the CLUT RAM and the whole CLUTFORMAT word */
    PalEnt *e = NULL;
    for (unsigned i = 0; i < PAL_SLOTS; i++) {
        if (s_pal[i].used && s_pal[i].key == key) { s_pal[i].lru = ++s_pal_clock; return s_pal[i].set; }
        if (!e || (e->used && (!s_pal[i].used || s_pal[i].lru < e->lru))) e = &s_pal[i];
    }
    uint32_t table[256];
    const uint32_t mask = (g->clut_fmt >> 8) & 0xFFu, start = ((g->clut_fmt >> 16) & 0x1Fu) << 4;
    for (uint32_t v = 0; v < 256u; v++)
        memcpy(&table[v], &g->clutram[(((v & mask) | start) & 0xFFu) * 4u], 4);
    if (!e->img) {
        static const TexMipKey no_mip;
        if (!tex_make(256, 1, 1u, 0u, 0, 0, 1, 1, &no_mip, &e->img, &e->mem, &e->view, NULL, &e->smp)) return VK_NULL_HANDLE;
        e->layout = VK_IMAGE_LAYOUT_UNDEFINED;
        e->set = make_descriptor(e->view, e->smp, s_dpool_fix);
        if (!e->set) {
            vkDestroySampler(s_dev, e->smp, NULL); vkDestroyImageView(s_dev, e->view, NULL);
            vkDestroyImage(s_dev, e->img, NULL); vkFreeMemory(s_dev, e->mem, NULL);
            memset(e, 0, sizeof(*e));
            return VK_NULL_HANDLE;
        }
    } else if ((s_nbatch || s_nwbatch) && !submit_pending()) {
        /* The slot's image is another palette's, which queued batches (wing batches too) still
         * read: they are recorded before the new entries are uploaded. */
        return VK_NULL_HANDLE;
    }
    e->used = 0;
    if (!tex_upload_level(e->img, &e->layout, 0u, 1, table, 256, 1)) return VK_NULL_HANDLE;
    e->used = 1; e->key = key; e->lru = ++s_pal_clock;
    return e->set;
}

static void batch_exact_texel(Batch *b);

/* The vertices of the primitive a state is asked for: its corners for a sprite. A hook that has no
 * such vertices at hand (T&L, lines, points) passes NULL, which stands for the whole texture. */
typedef struct {
    const GeVtx *v[3];
    int n, persp;
} TexPrim;

/* psp.frag's rounding of a texel coordinate: for linear to 1/4096 and down to a 1/16 step, for nearest onto a
 * step it almost reaches (snap_within). */
static double tex_coord_snap(double c, int linear) {
    const double step = floor(c * 16.0 + 0.5) / 16.0;
    if (!linear) return fabs(c - step) <= fmax(fabs(c) / 8388608.0, 1.0 / 16384.0) ? step : c;
    return floor((floor(c * 4096.0 + 0.5) / 4096.0 - 0.5) * 16.0) / 16.0 + 0.5;
}

/* The texels a primitive can read from a target bound directly, as a box inside the texture. A
 * coordinate linear in x and y is taken at the pixel centres inside the primitive's bounding box,
 * and never beyond its vertices' own coordinates; one with perspective is bounded by those alone.
 * 1x counts at every scale (sprite_nearest_axis, and uv_edge_axis on each axis of its own), and the
 * twin draws at its own. The color test reads whole guest texels at a coordinate that keeps the
 * interpolation's rounding (psp.frag ct_bilinear, ct_snap). The box lies inside the texels the GE
 * reads of a side declared above 512 (ge_tex_fetch_size, #5675), where psp.frag clamps and wraps. */
static SnapRect tex_prim_box(const TexPrim *p) {
    const int size[2] = { ge_tex_fetch_size(s_ge->tex_w), ge_tex_fetch_size(s_ge->tex_h) };
    const SnapRect whole = { 0, 0, size[0], size[1] };
    if (!p) return whole;
    double pos[3][2], c[3][2], lo[2], hi[2], grad[2][2] = { { 0.0, 0.0 }, { 0.0, 0.0 } };
    int linear_xy = 1;
    for (int i = 0; i < p->n; i++) {
        const GeVtx *v = p->v[i];
        /* A sprite is divided at its corners, a projected one by q (ge_vtx_corner_div); a triangle's
         * projected coordinate is over q already (tri_project). */
        const double q = !p->persp ? 1.0 : p->n == 2 ? ge_vtx_corner_div(v) : v->rw;
        if (!(q > 0.0)) return whole;
        pos[i][0] = ge_corner_snap(v->x, (float)q);   /* as put_vert */
        pos[i][1] = ge_corner_snap(v->y, (float)q);
        c[i][0] = v->u / q;
        c[i][1] = v->v / q;
        if (!(fabs(c[i][0]) < 1e6 && fabs(c[i][1]) < 1e6)) return whole;
        if (p->n == 3 && p->persp && v->rw != p->v[0]->rw) linear_xy = 0;
        for (int a = 0; a < 2; a++) {
            lo[a] = i && lo[a] < c[i][a] ? lo[a] : c[i][a];
            hi[a] = i && hi[a] > c[i][a] ? hi[a] : c[i][a];
        }
    }
    /* On a turned sprite u runs down it and v across it (ge_sprite_turned, #5668): `across` is the
     * coordinate that runs along x, and the other one runs along y. */
    const int across = p->n == 2 && ge_sprite_turned(p->v[0], p->v[1]) ? 1 : 0;
    if (p->n == 2) {   /* the covered pixels' edges and the coordinates there, as hook_sprite */
        const GeVtx *v0 = p->v[0], *v1 = p->v[1];
        for (int a = 0; a < 2; a++) {
            const int t = a ? !across : across;
            int first, end;
            float cf, ce;
            ge_sprite_span(a ? v0->y : v0->x, v0->rw, a ? v1->y : v1->x, v1->rw, p->persp, !a,
                           (float)c[0][t], (float)c[1][t], &first, &end, &cf, &ce);
            pos[0][a] = first;
            pos[1][a] = end;
            c[0][t] = cf;
            c[1][t] = ce;
            lo[t] = fmin(lo[t], fmin(cf, ce));
            hi[t] = fmax(hi[t], fmax(cf, ce));
        }
    }
    const double x1 = pos[1][0] - pos[0][0], y1 = pos[1][1] - pos[0][1];
    if (p->n == 2) {
        if (x1 == 0.0 || y1 == 0.0) return whole;
        grad[across][0] = (c[1][across] - c[0][across]) / x1;
        grad[!across][1] = (c[1][!across] - c[0][!across]) / y1;
    } else {
        const double x2 = pos[2][0] - pos[0][0], y2 = pos[2][1] - pos[0][1], det = x1 * y2 - x2 * y1;
        if (det == 0.0) return whole;
        for (int a = 0; a < 2; a++) {
            const double c1 = c[1][a] - c[0][a], c2 = c[2][a] - c[0][a];
            grad[a][0] = (c1 * y2 - c2 * y1) / det;
            grad[a][1] = (c2 * x1 - c1 * x2) / det;
        }
    }
    const int scales[3] = { 1, s_scale, s_tscale };
    const int filters = (int)((s_ge->tex_filter & 1u) | ((s_ge->tex_filter >> 7) & 2u));   /* bit 0 min, 1 mag */
    const int ctest = color_test_active(s_ge);
    const double slack = ctest ? 1.0 / 1024.0 : 0.0;
    double t0[2] = { 1e9, 1e9 }, t1[2] = { -1e9, -1e9 };
    for (int k = 0; k < 3; k++) {
        const double sc = scales[k];
        double first[2], span[2];
        for (int a = 0; a < 2; a++) {
            const double e = pos[1][a], f = p->n == 3 ? pos[2][a] : e;
            const double e0 = fmin(pos[0][a], fmin(e, f)), e1 = fmax(pos[0][a], fmax(e, f));
            first[a] = (ceil(e0 * sc - 0.5) + 0.5) / sc;
            span[a] = (ceil(e1 * sc - 0.5) - 0.5) / sc - first[a];
            if (span[a] < 0.0 && k == 0) { first[a] = e0; span[a] = e1 - e0; }   /* 1x holds the other axis alone */
        }
        if (span[0] < 0.0 || span[1] < 0.0) continue;   /* no pixel centre at this scale */
        for (int a = 0; a < 2; a++) {
            double l = lo[a], h = hi[a];
            if (linear_xy) {
                const double gx = grad[a][0] * span[0], gy = grad[a][1] * span[1];
                const double at = c[0][a] + grad[a][0] * (first[0] - pos[0][0]) + grad[a][1] * (first[1] - pos[0][1]);
                l = fmax(l, at + fmin(gx, 0.0) + fmin(gy, 0.0));
                h = fmin(h, at + fmax(gx, 0.0) + fmax(gy, 0.0));
            }
            l -= slack;
            h += slack;
            if (filters != 3) {
                t0[a] = fmin(t0[a], floor(tex_coord_snap(l, 0)));
                t1[a] = fmax(t1[a], floor(tex_coord_snap(h, 0)) + 1.0);
            }
            if (filters) {   /* half a texel of the image to each side: a guest texel under the color test */
                const double half = ctest ? 0.5 : 0.5 / sc;
                /* sprite_nearest_axis moves a sprite with a nearest magnifying filter by up to half a texel */
                const double moved = p->n == 2 && filters == 1 && sc > 1.0 ? 0.5 : 0.0;
                t0[a] = fmin(t0[a], floor(tex_coord_snap(l - moved, 1) - half + 1.0 / 8192.0));
                t1[a] = fmax(t1[a], ceil(tex_coord_snap(h + moved, 1) + half - 1.0 / 8192.0));
            }
        }
    }
    int r[2][2];
    for (int a = 0; a < 2; a++) {
        const int n = size[a], b0 = (int)t0[a], b1 = (int)t1[a] - 1;
        if (b1 < b0) return whole;
        if ((s_ge->tex_wrap >> (8 * a)) & 1u) {
            r[a][0] = b0 < 0 ? 0 : b0 >= n ? n - 1 : b0;
            r[a][1] = b1 < 0 ? 0 : b1 >= n ? n - 1 : b1;
        } else {
            r[a][0] = (b0 % n + n) % n;
            r[a][1] = (b1 % n + n) % n;
            if (b1 - b0 >= n || r[a][0] > r[a][1]) { r[a][0] = 0; r[a][1] = n - 1; }   /* across the seam */
        }
    }
    return (SnapRect){ r[0][0], r[1][0], r[0][1] + 1, r[1][1] + 1 };
}

/* Does `box` of target `other` share a byte with the texels `tex` of the texture bound directly
 * inside `src`? Only the rows' own bytes count: the columns between them are often other targets. */
static int rtt_box_overlaps(const Target *src, const Target *other, SnapRect box, const SnapRect *tex) {
    const uint32_t bpp = src->fmt == 3u ? 4u : 2u;
    const uint32_t pixel = (tgt_key(s_ge->tex_addr) - src->fba) / bpp;   /* a key, as src->fba is (#3286) */
    const uint32_t rows = tgt_rows(src);
    if (pixel / src->stride >= rows) return 0;
    /* psp.frag stops at the image's last column and row. */
    uint32_t x0 = pixel % src->stride + (uint32_t)tex->x0, x1 = pixel % src->stride + (uint32_t)tex->x1;
    uint32_t y0 = pixel / src->stride + (uint32_t)tex->y0, y1 = pixel / src->stride + (uint32_t)tex->y1;
    if (x0 >= src->stride) x0 = src->stride - 1u;
    if (x1 > src->stride) x1 = src->stride;
    if (y0 >= rows) y0 = rows - 1u;
    if (y1 > rows) y1 = rows;
    const uint64_t pitch = (uint64_t)src->stride * bpp, bytes = (uint64_t)(x1 - x0) * bpp;
    const uint64_t first = src->fba + y0 * pitch + (uint64_t)x0 * bpp, last = first + (y1 - y0 - 1u) * pitch + bytes;
    const uint32_t obpp = other->fmt == 3u ? 4u : 2u;
    if ((uint64_t)other->stride * obpp == pitch) {
        /* With one pitch the two rectangles' rows meet the same way everywhere, so no loop: a row of
         * the texture starts `at` bytes into some row of the box's, or `pitch - at` before it, and
         * `k` rows further down than in its own rectangle. */
        const int width = other->stride < FB_W ? (int)other->stride : FB_W;
        const int bx0 = box.x0 < 0 ? 0 : box.x0, bx1 = box.x1 < width ? box.x1 : width;
        const int64_t p = (int64_t)pitch, rows_box = box.y1 - box.y0, rows_tex = (int64_t)y1 - y0;
        if (bx0 >= bx1 || rows_box <= 0) return 0;
        const int64_t d = (int64_t)first - ((int64_t)other->fba + box.y0 * p + (int64_t)bx0 * obpp);
        const int64_t at = (d % p + p) % p, k = (d - at) / p;
        return (at < (int64_t)(bx1 - bx0) * obpp && k < rows_box && k + rows_tex > 0) ||
               (p - at < (int64_t)bytes && k + 1 < rows_box && k + 1 + rows_tex > 0);
    }
    if (!target_box_hit(other, box.x0, box.y0, box.x1, box.y1, first, last)) return 0;
    for (uint64_t off = first; off < last; off += pitch)
        if (target_box_hit(other, box.x0, box.y0, box.x1, box.y1, off, off + bytes)) return 1;
    return 0;
}

/* Does `other` own newer pixels than `src`'s image in the texels the primitive reads: 2 when a
 * queued batch draws them, 1 when they are drawn but not written back, else 0. */
static int rtt_newer(const Target *src, const Target *other, const TexPrim *prim) {
    if (other == src || !other->used || s_ge->tex_w <= 0 || s_ge->tex_h <= 0) return 0;
    const int queued = other == s_cur && s_nbatch;
    const int drawn = other->gpu_valid && other->clean_gen != other->render_gen;
    if (!queued && !drawn) return 0;
    if (src->fba >= other->fba + tgt_span_bytes(other) || other->fba >= src->fba + tgt_span_bytes(src)) return 0;
    const SnapRect whole = { 0, 0, ge_tex_fetch_size(s_ge->tex_w), ge_tex_fetch_size(s_ge->tex_h) };
    const SnapRect queue = queued ? pending_box() : k_snap_rect_empty;
    const SnapRect box = { other->draw_x0, other->draw_y0, other->draw_x1, other->draw_y1 };
    const int hit_queue = queued && rtt_box_overlaps(src, other, queue, &whole);
    const int hit_drawn = drawn && rtt_box_overlaps(src, other, box, &whole);
    if (!hit_queue && !hit_drawn) return 0;   /* most siblings: nothing of the primitive is looked at */
    const SnapRect tex = tex_prim_box(prim);
    if (hit_queue && rtt_box_overlaps(src, other, queue, &tex)) return 2;
    return hit_drawn && rtt_box_overlaps(src, other, box, &tex);
}

/* Must a cached state be built again before `prim` draws with it, because a sibling of the target
 * it samples owns newer pixels there, or has had them written back since: the sampled image then
 * still holds that write (cpu_n, held_box_n), or was patched after its snapshot was taken? The state was made
 * current for the texels of its first primitive alone. */
static int rtt_stale(const Batch *b, const TexPrim *prim) {
    const Target *src = b->tsnap ? s_cur : b->tsrc;
    if (!src) return 0;
    if (src->cpu_n || src->held_box_n || (b->tsnap && s_snap_srcgen != src->render_gen)) return 1;
    for (int i = 0; i < MAX_TGT; i++)
        if (rtt_newer(src, &s_tgts[i], prim)) return 1;
    return 0;
}

/* A sibling's newer pixels reach the source image through the regular VRAM coherence path: its
 * write-back, then the patch of the source. */
static int rtt_sync_shared_rows(Target *src, const TexPrim *prim) {
    for (int i = 0; i < MAX_TGT; i++) {
        int newer = rtt_newer(src, &s_tgts[i], prim);
        if (newer == 2) {
            if (!submit_pending()) return 0;
            newer = rtt_newer(src, &s_tgts[i], prim);
        }
        if (newer && !target_readback(&s_tgts[i])) return 0;
    }
    return target_sync_cpu_writes(src) && src->gpu_valid;
}

/* Build pipeline key + push constants for the current GE state. 0: the target the texture lies in
 * could not be brought up to date for `prim` (rtt_sync_shared_rows). */
static int build_state(int persp, int sprite, const TexPrim *prim, Batch *b) {
    uint64_t key_started = cpu_profile_now();
    if (s_cpu_profile) s_cpu_profile_stats.state_key_builds++;
    GeState *g = s_ge;
    PipeKey *k = &b->key;
    memset(b, 0, sizeof(*b));

    int clear = g->clear;
    int premul = 0;

    /* The hooks hand a draw past either active stride to ge.c. A depth-only
     * clear can use the full depth image even when the colour stride is smaller. */
    const int last_col = FB_W - 1;
    int sx1 = g->scis_x1 > 0 ? g->scis_x1 : 0, sy1 = g->scis_y1 > 0 ? g->scis_y1 : 0;
    int sx2 = (int)g->scis_x2 < last_col ? (int)g->scis_x2 : last_col;
    int sy2 = g->scis_y2 < FB_H - 1 ? g->scis_y2 : FB_H - 1;
    if (sx1 > sx2 || sy1 > sy2) { b->sw = 0; return 1; }   /* nothing drawable */
    b->sx = sx1; b->sy = sy1; b->sw = sx2 - sx1 + 1; b->sh = sy2 - sy1 + 1;

    /* Color write mask: a channel whose native bits are all masked is left out of it, and one with
     * some of them masked is written whole, with the kept bits merged in by psp.frag (BL_WMASK).
     * Clear mode honours PMSKC/PMSKA as a draw does (ge.c clear sprites; PSP-GE-RASTER-001
     * clr-ca-msk). */
    const NativeMask nm = native_write_mask(g);
    const int wmask = write_mask_partial(g, &nm);
    const uint32_t rgb_bits = (nm.c[0] == 0xFFu ? 0 : VK_COLOR_COMPONENT_R_BIT) |
                              (nm.c[1] == 0xFFu ? 0 : VK_COLOR_COMPONENT_G_BIT) |
                              (nm.c[2] == 0xFFu ? 0 : VK_COLOR_COMPONENT_B_BIT);
    if (clear) {
        *k = pipe_clear_key(g->clear_mode, rgb_bits, nm.c[3] != 0xFFu);
    } else {
        /* Outside clear mode PSP alpha is the stencil plane: a draw without the stencil
         * test preserves destination alpha, and one with it stores the shader's stencil
         * value, which already carries the alpha write mask. */
        k->cmask = rgb_bits;
        if (g->stencil_enable && stencil_fixed_alpha(g) != SFIX_KEEP) k->cmask |= VK_COLOR_COMPONENT_A_BIT;
    }
    /* A stencil state that cannot read the destination (stencil_fixed_alpha) needs no shader
     * stencil test. The pipeline can blend the colour, and the stored stencil is
     * the write mask above, F_SALPHA's value or, blended, PipeKey.azero's 0. */
    const int sfix = !clear && g->stencil_enable ? stencil_fixed_alpha(g) : SFIX_NONE;
    const int stencil = !clear && g->stencil_enable && sfix == SFIX_NONE;
    /* The logic op (ge_logic_active) runs in psp.frag after the blend, so a blended state with one
     * blends there too. */
    const int logic = ge_logic_active(g);

    /* Blending: the integer products for add and subtract where blend_exact asks for them. */
    int shblend = 0;
    b->bconst[3] = 1.0f;
    if (!clear && g->blend_enable) {
        uint32_t sfp = g->blend_mode & 0xF, dfp = (g->blend_mode >> 4) & 0xF;
        uint32_t eq = (g->blend_mode >> 8) & 7;
        /* blend_needs_shader() names the states fixed-function Vulkan cannot express for
         * any framebuffer; a 16-bit framebuffer and dither+blend route to the shader too
         * (the PSP quantizes/dithers the blend RESULT on store) */
        int dual_fix = blend_dual_fix(sfp, dfp, g->blend_fixa, g->blend_fixb);
        /* A stencil-fail pixel keeps its colour, and the stored alpha is the stencil, not a
         * blend result: with the stencil test on, the shader blends too. */
        shblend = stencil || (g->fbfmt & 3) != 3 || (g->dither_enable != 0) ||
#if SR_GPU_LOGIC_MUTANT != 2
                  logic ||
#endif
                  wmask ||
                  blend_needs_shader(sfp, dfp, eq, g->blend_fixa, g->blend_fixb);
        /* PSP-GE-EXACT-001 cuts both products before add or subtract. Keep the
         * fixed stencil path above and preserve primitive order for the blends
         * that move from the pipeline to the shader. */
        if (!shblend && sfix == SFIX_NONE && eq <= 2u && blend_exact()) {
            b->ordered_blend = 1;
            shblend = 1;
        }
        if (shblend) {
            if (sr_perf_enabled) sr_perf_ge_event(SR_PERF_GE_SHBLEND_STATE, 1);
            if ((g->fbfmt & 3) != 3) {
                if (sr_perf_enabled) sr_perf_ge_event(SR_PERF_GE_SHBLEND_FB16, 1);
            }
            if (g->dither_enable != 0) {
                if (sr_perf_enabled) sr_perf_ge_event(SR_PERF_GE_SHBLEND_DITHER, 1);
            }
            if (eq == 5) {
                if (sr_perf_enabled) sr_perf_ge_event(SR_PERF_GE_SHBLEND_ABSDIFF, 1);
            }
            if (sfp == 8 || sfp == 9) {
                if (sr_perf_enabled) sr_perf_ge_event(SR_PERF_GE_SHBLEND_DOUBLE_DST_ALPHA, 1);
            }
            if (dfp >= 6 && dfp <= 9) {
                if (sr_perf_enabled) sr_perf_ge_event(SR_PERF_GE_SHBLEND_DOUBLE_SRC_ALPHA_DST, 1);
            }
            if (dual_fix) {
                if (sr_perf_enabled) sr_perf_ge_event(SR_PERF_GE_SHBLEND_DUAL_FIX, 1);
            }
            /* pipeline blending stays OFF; psp.frag evaluates ge.c blend_chan() against
             * the destination snapshot (refreshed below, after texture binding) */
            b->pc.bl[0] = (int32_t)(sfp | (dfp << 8) | (eq << 16));
            b->pc.fixa[0] = (float)(g->blend_fixa & 0xFF) / 255.0f;
            b->pc.fixa[1] = (float)((g->blend_fixa >> 8) & 0xFF) / 255.0f;
            b->pc.fixa[2] = (float)((g->blend_fixa >> 16) & 0xFF) / 255.0f;
            b->pc.fixb[0] = (float)(g->blend_fixb & 0xFF) / 255.0f;
            b->pc.fixb[1] = (float)((g->blend_fixb >> 8) & 0xFF) / 255.0f;
            b->pc.fixb[2] = (float)((g->blend_fixb >> 16) & 0xFF) / 255.0f;
        } else {
            int nc_a = 0, nc_b = 0;
            int sf = map_factor(sfp, 1, g->blend_fixa, &nc_a, &premul);
            int df = map_factor(dfp, 0, g->blend_fixb, &nc_b, &premul);
            /* min/max ignore the blend factors (fixed function and ge.c alike), so the
             * source premultiply, which exists only to emulate a factor, must not scale
             * the colour that min/max compare */
            if (eq == 3 || eq == 4) premul = 0;
            uint32_t fixed = nc_a ? g->blend_fixa : g->blend_fixb;
            b->bconst[0] = (float)(fixed & 0xFF) / 255.0f;
            b->bconst[1] = (float)((fixed >> 8) & 0xFF) / 255.0f;
            b->bconst[2] = (float)((fixed >> 16) & 0xFF) / 255.0f;
            k->blend_on = 1;
            k->srcf = (uint8_t)sf; k->dstf = (uint8_t)df;
            switch (eq) {
                case 1:  k->eq = VK_BLEND_OP_SUBTRACT; break;
                case 2:  k->eq = VK_BLEND_OP_REVERSE_SUBTRACT; break;
                case 3:  k->eq = VK_BLEND_OP_MIN; break;      /* exact: factors ignored */
                case 4:  k->eq = VK_BLEND_OP_MAX; break;      /* on the PSP and in VK  */
                default: k->eq = VK_BLEND_OP_ADD; break;
            }
        }
    }

    /* depth */
    static const uint8_t zmap[8] = {
        VK_COMPARE_OP_NEVER, VK_COMPARE_OP_ALWAYS, VK_COMPARE_OP_EQUAL, VK_COMPARE_OP_NOT_EQUAL,
        VK_COMPARE_OP_LESS, VK_COMPARE_OP_LESS_OR_EQUAL, VK_COMPARE_OP_GREATER, VK_COMPARE_OP_GREATER_OR_EQUAL,
    };
    if (!clear) {
        k->ztest = g->ztest_enable ? 1 : 0;
        k->zwrite = (k->ztest && !g->zwrite_disable) ? 1 : 0;
        k->zfunc = k->ztest ? zmap[g->ztest & 7] : VK_COMPARE_OP_ALWAYS;
        if (s_depth32 && k->ztest && !k->zwrite)
            k->zbias = k->zfunc == VK_COMPARE_OP_GREATER_OR_EQUAL ? 1u
                     : k->zfunc == VK_COMPARE_OP_LESS_OR_EQUAL ? 2u : 0u;
    }

    /* culling: draw_prim already reordered vertices; rasterizer keeps positive winding */
    k->cull = (!sprite && g->cull_enable && !clear) ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;

    /* fragment config */
    int textured = g->tex_enable && !clear && g->tex_addr;
    unsigned filter_variant = tex_filter_variant(g->tex_filter);
    int flags = premul;
    uint32_t lodcfg = 0u;                  /* cfg.y bits 24-31 under F_LODFRAG */
    uint32_t cfgx_mid = 0u;                /* cfg.x bits 3-7: a palette read's shift, or a sheet's wrap and filters */
    if (clear) flags |= F_CLEAR;
    if (persp && !(clear && sprite)) flags |= F_PERSP;   /* minz/maxz discard */
    if (persp && g->fog_enable && !clear) flags |= F_FOG;
    b->pc.texsize[0] = b->pc.texsize[1] = 1.0f;
    if (textured) {
        flags |= F_TEX;
        if (g->tex_func & 0x100)   flags |= F_RGBA;
        if (g->tex_func & 0x10000) flags |= F_DBL;
        if (filter_variant == 0u) flags |= F_NEAREST;
        b->pc.texsize[0] = (float)ge_tex_fetch_size(g->tex_w);
        b->pc.texsize[1] = (float)ge_tex_fetch_size(g->tex_h);
        /* The level of detail, in psp.frag for every mode (#1373), which filters the levels itself. Such a state
         * always samples a cached chain: a render target bound directly has no levels. With Texture filtering the
         * constant mode stays on the sampler, which holds its level: an explicit level takes no anisotropy. So it does where
         * the picture may be finer than a PSP's (psp_exact), and there the smart 2D filter and sharp game text take it. A sheet
         * has no sampler that could. */
        const int sheet = !tex_mip_chain_supported();
        if (ge_tex_mip_active(g) && (sheet || tex_lod_per_fragment(g->tex_level_mode) || (psp_exact(s_scale) && !tex_af_applies()))) {
            flags |= F_LODFRAG;
            lodcfg = (g->tex_level_mode == 2u ? 1u : 0u) | (tex_lod_per_fragment(g->tex_level_mode) ? 0u : LODCFG_CONSTANT) | (((g->tex_filter >> 1) & 1u) << 1) |
                     ((g->tex_max_level & 7u) << 2);
            if (sheet) {
                lodcfg |= LODCFG_SHEET;
                cfgx_mid = (g->tex_wrap & 1u) | (((g->tex_wrap >> 8) & 1u) << 1) |
                           ((g->tex_filter & 1u) << 2) | (((g->tex_filter >> 8) & 1u) << 3);
            }
            b->pc.texenv[3] = g->tex_lod_slope;
            b->pc.fogcol[3] = (float)(int)(g->tex_lod_bias * 16.0f);
        }
    }
    /* Native 16-bit precision emulation: dither offset + lattice snap in the shader.
     * The dither matrix rides in the push constants (one packed row per int). */
    if (g->dither_enable) {
        flags |= F_DITHER;
        for (int row = 0; row < 4; row++)
            b->pc.dith[row] = (int32_t)((uint32_t)(uint8_t)g->dith[row][0]
                            | ((uint32_t)(uint8_t)g->dith[row][1] << 8)
                            | ((uint32_t)(uint8_t)g->dith[row][2] << 16)
                            | ((uint32_t)(uint8_t)g->dith[row][3] << 24));
    }
    flags |= (int)(g->fbfmt & 3) << F_FMT_SHIFT;
    if (shblend) flags |= F_SHBLEND;
    if (logic) {
#if SR_GPU_LOGIC_MUTANT == 3
        const uint32_t op = (g->logic_op & 15u) ^ 1u;
#else
        const uint32_t op = g->logic_op & 15u;
#endif
        b->pc.bl[0] = (int32_t)((uint32_t)b->pc.bl[0] | BL_LOGIC | (op << BL_LOGIC_SHIFT));
    }
    pc_set_scale(&b->pc, s_scale);
    if (wmask) {
        const uint32_t rgb = nm.c[0] | (nm.c[1] << 8) | (nm.c[2] << 16);
        b->pc.bl[0] = (int32_t)((uint32_t)b->pc.bl[0] | BL_WMASK);
        b->pc.bl[1] = (int32_t)((uint32_t)b->pc.bl[1] | (rgb << BL_WMASK_RGB_SHIFT));
        if (clear) b->pc.bl[3] = (int32_t)(nm.c[3] << 24);
    }
    if (stencil) {
        flags |= F_STENCIL;
        b->pc.bl[2] = (int32_t)(g->stencil_test & 0xFFFFFFu);
        b->pc.bl[3] = (int32_t)((g->stencil_op & 0x070707u) | ((uint32_t)(g->mask_alpha & 0xFF) << 24));
        /* Write-once (stencil_write_once), and the depth every fragment tests against is the
         * depth from before the run: the batch writes none, or its depth test passes always, in
         * which case the first fragment to pass the stencil test is also the last one drawn and
         * its depth the one kept. Under another depth test with depth writes on, a fragment drawn
         * earlier in the reversed order would hide the one ge.c keeps. */
#if SR_GPU_STENCIL_ONCE_MUTANT == 3
        const int depth_fixed = 1;
#else
        const int depth_fixed = !k->zwrite || k->zfunc == VK_COMPARE_OP_ALWAYS;
#endif
        /* A depth-blind state (append_depth_blind) draws its colour in a batch that writes no
         * stencil, so a later primitive of the run does not see an earlier one's stencil there:
         * drawn last to first, it would keep a colour ge.c rejects. Such a state is not
         * write-once; its primitives split where they meet (stencil_reads_own_writes). */
        const int depth_blind = stencil_split_needed(k->ztest, k->zfunc == VK_COMPARE_OP_ALWAYS,
                                                     g->stencil_test, (uint32_t)b->pc.bl[3]);
        /* Stencil passes (append_stencil_passes) split primitives that meet: not write-once. */
        const int passes = stencil_passes_needed(k->ztest, k->zfunc == VK_COMPARE_OP_ALWAYS,
                                                 g->stencil_test, (uint32_t)b->pc.bl[3]);
        b->once = (uint8_t)(depth_fixed && !depth_blind && !passes &&
                            stencil_write_once(g->fbfmt & 3u, (uint32_t)b->pc.bl[2], (uint32_t)b->pc.bl[3]));
    } else if (sfix >= 0 && k->blend_on) {
        k->azero = 1;                     /* stencil_fixed_alpha: blended, the constant is 0 */
    } else if (sfix >= 0) {
        flags |= F_SALPHA;
        b->pc.bl[2] = sfix;
    }
    if (sfix != SFIX_NONE) s_replay_stats.stencil_fixed++;

    /* Color test (ge.c color_test): off in clear mode, as shade() skips it there, and for the
     * function that always passes. The reference and mask are whole numbers below 2^24, so the
     * floats hold them exactly. */
    if (!clear && g->color_test_enable && (g->color_test & 3u) != 1u) {
        const uint32_t cmask = g->color_test_mask & 0x00FFFFFFu;
        flags |= F_CTEST | (int)((g->color_test & 3u) << F_CTEST_FUNC_SHIFT);
        b->pc.fixa[3] = (float)(g->color_ref & cmask);
        b->pc.fixb[3] = (float)cmask;
    }
    b->pc.cfg[1] = (int32_t)(((!clear && g->atest_enable) ? (g->atest & 0xFFFFFFu) : 1u /* ALWAYS */) |
                             (lodcfg << 24));
    /* The color test's exact filter (psp.frag ct_bilinear) clamps or wraps each texel index as
     * ge.c does: the U and V clamp bits ride in cfg.y bits 24-25, which only F_LODFRAG (never on
     * under the color test, as mip levels keep it on ge.c) and a direct bind (below, the same
     * bits) otherwise use. */
    if ((flags & F_CTEST) && textured && !(flags & F_LODFRAG))
        b->pc.cfg[1] |= (int32_t)(((g->tex_wrap & 1u) | (((g->tex_wrap >> 8) & 1u) << 1)) << 24);
    b->pc.cfg[2] = (int32_t)g->minz;
    b->pc.cfg[3] = (int32_t)g->maxz;
    b->pc.texenv[0] = (float)(g->tex_env & 0xFF) / 255.0f;
    b->pc.texenv[1] = (float)((g->tex_env >> 8) & 0xFF) / 255.0f;
    b->pc.texenv[2] = (float)((g->tex_env >> 16) & 0xFF) / 255.0f;
    b->pc.fogcol[0] = (float)(g->fog_color & 0xFF) / 255.0f;
    b->pc.fogcol[1] = (float)((g->fog_color >> 8) & 0xFF) / 255.0f;
    b->pc.fogcol[2] = (float)((g->fog_color >> 16) & 0xFF) / 255.0f;
    cpu_profile_add(GEGPU_CPU_STATE_KEY, key_started);

    /* texture binding: a render target sampled directly (render-to-texture), or the
     * RAM-texture cache, or white for untextured */
    b->dset = s_white_set;
    b->tsrc = NULL; b->tsnap = 0; b->tvar = (uint8_t)filter_variant;
    b->pset = VK_NULL_HANDLE;
    if (textured) {
        uint64_t lookup_started = cpu_profile_now();
        const uint32_t tex_key = tgt_key(g->tex_addr);
        Target *src = target_containing(tex_key);
        if (src && !src->gpu_valid) src = NULL;
        cpu_profile_add(GEGPU_CPU_OBJECT_LOOKUP, lookup_started);
        if (src) {
            static int nortt = -1;
            if (nortt < 0) { const char *nv = getenv("SR_GPU_NORTT");
                             nortt = (nv && nv[0] && strcmp(nv, "0") != 0) ? 1 : 0; }
            uint32_t bpp_s = src->fmt == 3 ? 4 : 2;
            uint32_t toff = tex_key - src->fba;
            s_cnt_rtt++;
            /* A target in main RAM is bound only where its image holds every texel (#3286): ge.c reads
             * on past the last column into the next row, and past the last row into the bytes below. A
             * row of the texture another RAM target drew is written back first, which also puts it
             * in src's image (target_write_back_reaches_others). A buffer width of 0 means the texture's own
             * width there, as ge.c reads it: such a texture is bound only where that is the stride. */
            const int ram_read = !is_vram(g->tex_addr);
            const uint32_t width_s = src->stride < FB_W ? src->stride : FB_W;
            const int ram_held = !ram_read ||
                ((toff / bpp_s) % src->stride + (uint32_t)ge_tex_fetch_size(g->tex_w) <= width_s &&
                 (toff / bpp_s) / src->stride + (uint32_t)ge_tex_fetch_size(g->tex_h) <= FB_H);
            if (ram_read && ram_held)
                (void)ram_targets_write_back(src, g->tex_addr, tex_span_size(g->tex_bufw, g->tex_w, g->tex_h));
            /* GPU-direct: bind the target image, addressing any pixel-aligned sub-rect
             * through the texel offset in texsize.zw — no readback, no CPU decode.
             * tex_fmt must EQUAL the target's psm: reinterpreting one 16-bit format as
             * another scrambles channels/alpha and must go through VRAM pack/unpack.
             * SR_GPU_NORTT=1 forces the readback path for all draws (debug bisect). A target
             * image has no mip levels, so a draw with mip levels on (#1373) reads the target
             * back and samples its chain from the texture cache. */
            (void)target_sync_cpu_writes(src);   /* a failure leaves it invalid: decoded from VRAM */
            /* Depth aliasing (#2052): the texture also starts inside a depth buffer the renderer
             * holds. Depth written after the target's image last changed makes it a depth read,
             * decoded from guest VRAM at 1x once the depth is committed there; otherwise the
             * target's colour is the newer content and the rules below apply. Queued batches are
             * submitted first, so both write counts include them. */
            DepthEnt *zsrc = is_vram(g->tex_addr) ? depth_containing(tex_key) : NULL;
            if (zsrc && s_nbatch && !submit_pending())
                fprintf(stderr, "gegpu: a texture read inside depth buffer 0x%06x: the queued batches did not "
                        "submit, so the newer of colour and depth is judged without them\n", zsrc->zba);
            const int depth_read = zsrc && depth_drawn_in_texture(zsrc) &&
                zsrc->zseq > target_age_in_texture(src);
            /* A texture address in the 0x04200000 or 0x04600000 view of VRAM (address bit 21; the
             * uncached 0x44xxxxxx aliases too) reads each byte at another physical offset
             * (sr_vram_cpu_address, PSP-VRAM-MIRROR-001). That record measured CPU accesses; that
             * the GE's texel fetch goes through the same mapping is inferred, not measured. Its
             * texels are then not the target's pixels in the image's order: never a direct bind.
             * It decodes guest VRAM through the view, as ge.c does, once every target's pixels the
             * view can reach are there. */
            const int view_read = is_vram(g->tex_addr) && (g->tex_addr & 0x00200000u) != 0u;
            const int image_read = src->gpu_valid && ram_held && !depth_read && !nortt &&
                (g->tex_bufw || !ram_read || (uint32_t)g->tex_w == src->stride) &&
                tex_is_target_image(src->stride, src->fmt, toff);
            /* Newer depth on the texture's rows makes it a decode. A texture put together from several images
             * asks for each row itself (span_owners). */
            const int outdated = image_read && !s_tex_span && !target_image_settle(src);
            const int as_image = image_read && !outdated;
            uint32_t span_col = 0u;
            SpanImage *const span_img = s_tex_span && as_image ? span_texture(src, &span_col) : NULL;
            const int plain_read = as_image && (!s_tex_span || span_img);
            /* An 8888 target read as CLUT32 with nearest filtering both ways (#3216): the same
             * direct bind, with the palette as set 3 (pal_get). A filtered read would blend
             * palette entries, which the shader does not do: it decodes from VRAM. */
            VkDescriptorSet pset = plain_read && g->tex_fmt == 7u ? pal_get(g) : VK_NULL_HANDLE;
            if (plain_read && (g->tex_fmt == src->fmt || pset)) {
                /* The image put together holds each row from the picture that is newest there (span_owners),
                 * or is not made: only the target's own image is brought up to date here. */
                if (!span_img && !rtt_sync_shared_rows(src, prim)) {
                    fprintf(stderr, "gegpu: could not synchronize shared texture rows at 0x%06x\n", src->fba);
                    return 0;
                }
                uint32_t pix = span_img ? span_col : toff / bpp_s;
                /* The texture's own size and clamp bits (#2052): psp.frag clamps or wraps each texel
                 * index at them, as ge.c does, not at the image's edge. A direct bind never has mip
                 * levels, so these per-fragment LOD lanes are free (F_LODFRAG is off). */
                b->pc.texenv[3] = (float)ge_tex_fetch_size(g->tex_w);
                b->pc.fogcol[3] = (float)ge_tex_fetch_size(g->tex_h);
                b->pc.cfg[1] |= (int32_t)(((g->tex_wrap & 1u) | (((g->tex_wrap >> 8) & 1u) << 1) |
                                           ((g->tex_filter & 1u) << 2) | (((g->tex_filter >> 8) & 1u) << 3)) << 24);
                s_cnt_rtt_direct++;
                if (pset) {
                    b->pset = pset;
                    b->pc.cfg[1] |= (int32_t)(1u << 28);
                    cfgx_mid = (g->clut_fmt >> 2) & 0x1Fu;
                }
                if (span_img) {
                    b->dset = span_img->set[filter_variant];
                } else if (src == s_cur) {
                    /* feedback loop: sample a snapshot copy; reuse the previous snapshot
                     * while nothing new has rendered into the target */
                    snapshot_refresh(src);
                    b->dset = s_snap_set[filter_variant];
                    b->tsnap = 1;
                    /* Its texels are the destination, so a primitive may sample what an earlier
                     * one of the run drew: not one fragment over the pre-run destination. */
                    b->once = 0;
                } else {
                    if (s_nbatch && src->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
                        submit_pending();
                    if (src->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL && cmd_begin()) {
                        to_layout(s_cmd, src->img, VK_IMAGE_ASPECT_COLOR_BIT, &src->layout,
                                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                        cmd_submit_wait(SR_PERF_GE_TARGET_READBACK_TRANSITION);
                    }
                    /* The twin's pass samples the source's twin (twin_dset). These conditions
                     * are the twin sampling rule too (same psm, or the palette read; no swizzle; no
                     * mips; bufw == stride; pixel-aligned; no reordering view): any other read
                     * goes through VRAM in both passes. The source's twin may still be the
                     * presenter's blit source, and one that is behind its image is re-seeded
                     * first. */
                    if (s_twin && src->timg && (src->tlayout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL ||
                                                src->tgen != src->wgen)) {
                        if (s_nbatch) submit_pending();
                        if (cmd_begin()) {
                            if (src->tgen != src->wgen) (void)twin_seed_target(src, 0);
                            to_layout(s_cmd, src->timg, VK_IMAGE_ASPECT_COLOR_BIT, &src->tlayout,
                                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                            cmd_submit_wait(SR_PERF_GE_TARGET_READBACK_TRANSITION);
                        }
                    }
                    b->dset = src->set[filter_variant];
                    b->tsrc = src;
                }
                /* texel coords map 1:1 onto the 512x272 image, shifted by the sub-rect */
                b->pc.texsize[0] = (float)FB_W;
                b->pc.texsize[1] = (float)(span_img ? GE_TEX_FETCH_MAX : FB_H);
                b->pc.texsize[2] = (float)(pix % src->stride);
                b->pc.texsize[3] = (float)(pix / src->stride);
            } else {
                /* incompatible stride/format reinterpretation, mip levels, a reordering view or
                 * texels below the target's rows: VRAM + decoder. A render target is drawn as the
                 * GE drew it: never from a scaled copy. A depth read, and one below the rows, where
                 * another target or a depth buffer may lie, commit what a CPU read would (the
                 * targets' pixels, then the depth). */
                uint32_t off = tex_key, span = tex_span_size(g->tex_bufw, g->tex_w, g->tex_h);
                if (view_read) vram_view_envelope(off, span, &off, &span);
                if (s_tex_span) {
                    /* Only what the sampled rows need. A picture that owes rows beside them writes them back
                     * later, which drops the decoded texture. Above 1x samples lie between pixel centres. */
                    const uint32_t row = g->tex_bufw * bpp_s;
                    if (as_image && row && s_scale == 1 && !depth_read && !g_ge_capture_active) {
                        s_span_decoding = 1;
                        off += (uint32_t)s_span_r0 * row;
                        span = (uint32_t)(s_span_r1 - s_span_r0) * row;
                    } else {
                        s_span_r0 = 0; s_span_r1 = ge_tex_fetch_size(g->tex_h);
                    }
                    s_cnt_rtt_span++;
                }
                if (depth_read || outdated || s_tex_span) {
                    const int part = s_span_decoding;
                    s_span_decoding = 0;
                    if (!hook_vram_read(0x04000000u + off, span))
                        fprintf(stderr, "gegpu: a texture read at 0x%06x could not commit the GPU's pixels or depth to "
                                "guest VRAM: it decodes what guest VRAM holds\n", vram_off(g->tex_addr));
                    s_span_decoding = part;
                } else if (view_read) {
                    for (int i = 0; i < MAX_TGT; i++)
                        if (s_tgts[i].used && s_tgts[i].gpu_valid) (void)target_readback_span(&s_tgts[i], off, span);
                } else if (ram_read) {
                    (void)hook_ram_prepare(g->tex_addr, span);   /* every RAM target it runs into */
                } else {
                    (void)target_readback_span(src, off, span);
                }
                s_tex_noscale = 1;
                b->dset = tex_get();
                s_tex_noscale = 0;
                s_span_decoding = 0;
            }
        } else {
            if (is_vram(g->tex_addr) && (g->tex_addr & 0x00200000u)) {
                /* Through a reordering view, a texture that starts in no target may still read
                 * bytes of one (vram_view_envelope): those target pixels are read back first. */
                uint32_t off, span;
                vram_view_envelope(vram_off(g->tex_addr), tex_span_size(g->tex_bufw, g->tex_w, g->tex_h),
                                   &off, &span);
                for (int i = 0; i < MAX_TGT; i++)
                    if (s_tgts[i].used && s_tgts[i].gpu_valid) (void)target_readback_span(&s_tgts[i], off, span);
            }
            /* A texture that starts in no target but runs into one in main RAM (#3286). */
            if (g_ge_ram_hi && !is_vram(g->tex_addr))
                (void)hook_ram_prepare(g->tex_addr, tex_span_size(g->tex_bufw, g->tex_w, g->tex_h));
            b->dset = tex_get();
            /* A host chain (tex_mips.h), or a pack image's own levels: psp.frag samples it with
             * gradients per device pixel. */
            if (s_tex_bound_hm) flags |= F_HOSTMIP;
            /* An image drawn for part of the texture ([hashranges]) spans that part alone. */
            if (s_tex_bound_cover[0]) {
                b->pc.texsize[0] = (float)s_tex_bound_cover[0];
                b->pc.texsize[1] = (float)s_tex_bound_cover[1];
            }
            /* A scaled copy (tex_scale.h) samples on its own texel lattice in psp.frag. */
            if (s_tex_bound_scale > 1) {
                flags |= (s_tex_bound_scale - 1) << F_TSCALE_SHIFT;
                b->dset_plain = s_tex_plain_set;
            }
        }
    }
    /* Shader blend reads the destination through the snapshot. submit_pending copies it right
     * before this state's batch when the batch reads anything drawn since the last copy, so
     * the batch reads what a copy taken here would have held. Draws batched under this one
     * state blend against that snapshot (intra-batch overlap reads the pre-batch destination,
     * the documented shader-blend hazard). */
    if (shblend || stencil || wmask || (logic && logic_op_reads_dst(g->logic_op))) {
        s_replay_stats.snapshot_requests++;
        if (s_cpu_profile) s_cpu_profile_stats.snapshot_requests++;
        if (sr_perf_enabled) sr_perf_ge_event(SR_PERF_GE_SNAPSHOT_REQUEST, 1);
    }
    /* A texture from the cache whose image has the size psp.frag addresses: it is read and filtered in whole numbers there, which wraps
     * or clamps and picks the filter itself (whole_level). A direct bind has its texture's size in texenv.a, and its bits elsewhere.
     * Texture filtering (tex_entry_set) is the sampler's work, so such a draw keeps the sampler. A sheet has the same bits
     * (cfgx_mid) and a filter of its own. */
    uint32_t exact = 0u;
    if (textured && !(lodcfg & LODCFG_SHEET) && !tex_af_applies() && ((flags & F_LODFRAG) || b->pc.texenv[3] == 0.0f) &&
        s_tex_words[0] == (int)fminf(b->pc.texsize[0], 512.0f) && s_tex_words[1] == (int)fminf(b->pc.texsize[1], 512.0f) &&
        pc_tex_wraps(&b->pc))
        exact = 1u << 7 | (g->tex_wrap & 1u) << 3 | ((g->tex_wrap >> 8) & 1u) << 4 | (g->tex_filter & 1u) << 5 |
                ((g->tex_filter >> 8) & 1u) << 6;
    b->pc.cfg[0] = (int32_t)((g->tex_func & 7) | (cfgx_mid << 3) | exact | ((uint32_t)flags << 8));
    /* PSP-GE-FAMILY-001 sp-two: truncate MODULATE before adding the highlight. Use the
     * integer path for nearest base-level textures without changing a direct bind. */
    if (textured && g->lighting_enable && g->light_mode && !(g->tex_func & 7u) &&
        (flags & F_NEAREST) && !(flags & F_HOSTMIP) && !ge_tex_mip_active(g) && !b->tsrc && !b->tsnap)
        batch_exact_texel(b);
    return 1;
}

/* ---- built-state template (state rebuilt per CHANGE, not per primitive) ------------------ */

typedef struct {
    uint32_t clear, clear_mode;
    int blend_enable; uint32_t blend_mode, fixa, fixb;
    uint32_t mask_rgb; int mask_alpha;
    int scis[4];
    int ztest_enable, zwrite_disable; uint32_t ztest, minz, maxz;
    int cull_enable; uint32_t cull;
    int tex_enable; uint32_t tex_addr, tex_bufw, tex_fmt, tex_wrap, tex_func, tex_env, tex_filter;
    int tex_w, tex_h; int tex_swizzle, separate_highlight;
    /* Mip levels (#1373): every field tex_get keys a chain or its sampler by. */
    uint32_t tex_max_level, tex_level_mode, tex_multi_clut; float tex_lod_bias, tex_lod_slope;
    uint32_t tex_mip_addr[7], tex_mip_bufw[7]; uint8_t tex_mip_wlog2[7], tex_mip_hlog2[7];
    uint32_t clut_fmt, clut_gen;
    uint32_t tex_run;   /* textured: ge_run_serial(), as the guest may rewrite the texels between runs (#5676) */
    int atest_enable; uint32_t atest;
    int color_test_enable; uint32_t color_test, color_ref, color_test_mask;
    int stencil_enable; uint32_t stencil_test, stencil_op;
    int fog_enable; uint32_t fog_color;
    /* The texture read depends on it: build_state binds a texture inside the target it draws into as a
     * snapshot (#5677, #3752). */
    uint32_t fbp;
    uint32_t fbfmt;
    uint32_t fbw;   /* build_state bounds the scissor by the stride (#2193) */
    int dither_enable; int8_t dith[4][4];
    int logic_op_enable; uint32_t logic_op;   /* BL_LOGIC (#3285) */
    int persp, sprite;
    uint32_t flushgen;
} StateSnap;
static StateSnap s_snapst;
static Batch     s_tmpl;
static int       s_tmpl_ok = 0;

static void snap_fill(StateSnap *o, int persp, int sprite) {
    GeState *g = s_ge;
    memset(o, 0, sizeof(*o));
    o->clear = (uint32_t)g->clear; o->clear_mode = g->clear_mode;
    o->blend_enable = g->blend_enable; o->blend_mode = g->blend_mode;
    o->fixa = g->blend_fixa; o->fixb = g->blend_fixb;
    o->mask_rgb = g->mask_rgb; o->mask_alpha = g->mask_alpha;
    o->scis[0] = g->scis_x1; o->scis[1] = g->scis_y1; o->scis[2] = g->scis_x2; o->scis[3] = g->scis_y2;
    o->ztest_enable = g->ztest_enable; o->zwrite_disable = g->zwrite_disable;
    o->ztest = g->ztest; o->minz = g->minz; o->maxz = g->maxz;
    o->cull_enable = g->cull_enable; o->cull = g->cull;
    o->tex_enable = g->tex_enable; o->tex_addr = g->tex_addr; o->tex_bufw = g->tex_bufw;
    o->tex_fmt = g->tex_fmt; o->tex_wrap = g->tex_wrap; o->tex_func = g->tex_func;
    o->tex_env = g->tex_env; o->tex_filter = g->tex_filter;
    o->separate_highlight = g->lighting_enable && g->light_mode;
    o->tex_w = g->tex_w; o->tex_h = g->tex_h; o->tex_swizzle = g->tex_swizzle;
    o->tex_max_level = g->tex_max_level; o->tex_level_mode = g->tex_level_mode;
    o->tex_multi_clut = g->tex_multi_clut;
    o->tex_lod_bias = g->tex_lod_bias; o->tex_lod_slope = g->tex_lod_slope;
    memcpy(o->tex_mip_addr, g->tex_mip_addr, sizeof(o->tex_mip_addr));
    memcpy(o->tex_mip_bufw, g->tex_mip_bufw, sizeof(o->tex_mip_bufw));
    memcpy(o->tex_mip_wlog2, g->tex_mip_wlog2, sizeof(o->tex_mip_wlog2));
    memcpy(o->tex_mip_hlog2, g->tex_mip_hlog2, sizeof(o->tex_mip_hlog2));
    o->clut_fmt = g->clut_fmt; o->clut_gen = g->clut_gen;
    o->tex_run = g->tex_enable ? ge_run_serial() : 0u;
    o->atest_enable = g->atest_enable; o->atest = g->atest;
    o->color_test_enable = g->color_test_enable; o->color_test = g->color_test;
    o->color_ref = g->color_ref; o->color_test_mask = g->color_test_mask;
    o->stencil_enable = g->stencil_enable;
    o->stencil_test = g->stencil_test; o->stencil_op = g->stencil_op;
    o->fog_enable = g->fog_enable; o->fog_color = g->fog_color;
    o->fbp = g->fbp;
    o->fbfmt = g->fbfmt;
    o->fbw = g->fbw;
    o->dither_enable = g->dither_enable;
    memcpy(o->dith, g->dith, sizeof(o->dith));
#if SR_GPU_LOGIC_MUTANT != 7
    o->logic_op_enable = g->logic_op_enable; o->logic_op = g->logic_op;
#endif
    o->persp = persp; o->sprite = sprite;
    o->flushgen = s_flushgen;
}

/* ge_state_serial() when s_snapst was last filled or matched.  snap_fill reads only GE state,
 * persp, sprite and s_flushgen, so while none of them moved it would reproduce s_snapst exactly
 * and the template still applies: the primitives of one draw skip the fill and compare. */
static uint32_t s_snapst_serial;

static int state_get(int persp, int sprite, const TexPrim *prim, Batch *out) {
    uint64_t prep_started = cpu_profile_now();
    uint32_t serial = ge_state_serial();
    if (s_tmpl_ok && serial == s_snapst_serial && s_snapst.persp == persp &&
        s_snapst.sprite == sprite && s_snapst.flushgen == s_flushgen && !rtt_stale(&s_tmpl, prim)) {
        *out = s_tmpl;
        if (s_cpu_profile) s_cpu_profile_stats.state_cache_hits++;
        cpu_profile_add(GEGPU_CPU_STATE_PREP, prep_started);
        return 1;
    }
    StateSnap sn; snap_fill(&sn, persp, sprite);
    if (s_tmpl_ok && !memcmp(&sn, &s_snapst, sizeof(sn)) && !rtt_stale(&s_tmpl, prim)) {
        s_snapst_serial = serial;
        *out = s_tmpl;
        if (s_cpu_profile) s_cpu_profile_stats.state_cache_hits++;
        cpu_profile_add(GEGPU_CPU_STATE_PREP, prep_started);
        return 1;
    }
    if (s_cpu_profile) {
        s_cpu_profile_stats.state_cache_misses++;
        cpu_profile_add(GEGPU_CPU_STATE_PREP, prep_started);
    }
    begin_target();                       /* build_state may bind sibling targets */
    if (!build_state(persp, sprite, prim, &s_tmpl)) {
        s_tmpl_ok = 0;
        return 0;
    }
    prep_started = cpu_profile_now();
    snap_fill(&s_snapst, persp, sprite);  /* re-fill: build_state may have submitted */
    s_snapst_serial = serial;             /* build_state runs no GE command */
    s_tmpl_ok = 1;
    *out = s_tmpl;
    if (s_cpu_profile) {
        /* Count one state-preparation operation per state_get(), not one per timed
         * segment on the cache-miss path. */
        cpu_profile_add_elapsed(GEGPU_CPU_STATE_PREP, SDL_GetTicksNS() - prep_started);
    }
    return 1;
}

/* Does a stencil batch write a value that depends on the destination, so that a primitive
 * drawn over an earlier one in the same batch would read what was there before both? It
 * does when it blends (the shader blends every stencil state), or when the stencil it
 * stores depends on the old one through the test or the op. Only the ops that can run
 * count: the stencil-fail op unless the test always passes, the depth-fail op only under
 * the depth test, and the depth-pass op unless the test never passes. Ordered blends
 * need the same split without stencil. A logic-op state that reads the
 * destination, through its operation or its blend, reads its own writes too (#3285): its primitives
 * split where they meet on the snapshot path, as a stencil state's do, so each one's operation sees
 * the pixels the one before it stored, as in ge.c. So does a blended state with a partial write
 * mask (BL_WMASK, #3294). An unblended one does not: every primitive of the batch keeps the same
 * bits, which none of them changes, so the bits from before the batch are the ones ge.c keeps. */
static int stencil_reads_own_writes(const Batch *b) {
    const uint32_t flags = (uint32_t)b->pc.cfg[0] >> 8;
    if (((uint32_t)b->pc.bl[0] & BL_WMASK) && (flags & F_SHBLEND)) return 1;
#if SR_GPU_LOGIC_MUTANT != 1
    if (((uint32_t)b->pc.bl[0] & BL_LOGIC) && batch_reads_dst(b)) return 1;
#endif
    /* A later add or subtract must see the previous primitive's result. */
    if (b->ordered_blend) return 1;
    if (!(flags & F_STENCIL)) return 0;
    if (flags & F_SHBLEND) return 1;
    const uint32_t func = (uint32_t)b->pc.bl[2] & 7u, ops = (uint32_t)b->pc.bl[3];
    const uint32_t op[3] = { ops & 7u, (ops >> 8) & 7u, (ops >> 16) & 7u };
    const int runs[3] = { func != 1u, b->key.ztest != 0, func != 0u };
    const int test_reads = func != 0u && func != 1u;
    for (int i = 0; i < 3; i++) {
        if (!runs[i] || op[i] == 0u) continue;
        if (test_reads || op[i] >= 3u) return 1;   /* invert, incr, decr read the old value */
    }
    return 0;
}

/* Box of the primitives in the last batch, kept while that batch's stencil reads its own
 * writes (append). */
static SnapRect s_tail_prims;

/* A wing primitive's batch: the wing list, merged with the previous one when it continues
 * it on the same canvas. A stencil batch that reads its own writes is never merged. */
static int stencil_depth_blind(const Batch *b);
static void depth_blind_pair(const Batch *b, Batch *colour, Batch *stencil);
static int batch_extends(const Batch *last, const Batch *b, uint32_t first);
static int stencil_passes(const Batch *b);
static uint32_t stencil_pass_set(const Batch *b, Batch out[3]);

static void append_wing(Batch *b, uint32_t first, uint32_t count) {
    if (b->sw <= 0 || count == 0) return;
    s_cnt_wing++;
    if (stencil_passes(b)) {                       /* a set of stencil passes, never joined */
        Batch set[3];
        const uint32_t n = stencil_pass_set(b, set);
        for (uint32_t i = 0; i < n; i++) {
            set[i].first = first; set[i].count = count;
            s_wbatch_w[s_nwbatch] = s_wing_dst;
            s_wbatch[s_nwbatch++] = set[i];
        }
        return;
    }
    if (stencil_depth_blind(b)) {                  /* the two batches of append_depth_blind */
        Batch pair[2];
        depth_blind_pair(b, &pair[0], &pair[1]);
        for (int i = 0; i < 2; i++) {
            pair[i].first = first; pair[i].count = count;
            s_wbatch_w[s_nwbatch] = s_wing_dst;
            s_wbatch[s_nwbatch++] = pair[i];
        }
        return;
    }
    if (s_nwbatch && s_wbatch_w[s_nwbatch - 1] == s_wing_dst && !stencil_reads_own_writes(b)) {
        Batch *last = &s_wbatch[s_nwbatch - 1];
        if (batch_extends(last, b, first)) {
            last->count += count;
            return;
        }
    }
    b->first = first; b->count = count;
    s_wbatch_w[s_nwbatch] = s_wing_dst;
    s_wbatch[s_nwbatch++] = *b;
}

/* A depth-tested stencil state whose depth-fail and depth-pass ops agree (and are not KEEP)
 * leaves the same stencil on every covered pixel the stencil test passes, whatever the depth
 * test says: only the colour and depth depend on it. ge.c's order is then two batches over
 * the same vertices. The colour batch runs the pipeline depth test with the stencil (alpha)
 * channel masked and a stencil-fail op of KEEP, so a pixel failing the stencil test is
 * discarded before it can write colour or depth. The stencil batch runs the stencil test and
 * ops on every covered pixel, with the depth test always passing and no depth write, and
 * writes alpha alone. The colour batch goes first, so both read the stencil as it was before
 * the draw; primitives join a pair only where the state does not read its own writes or
 * their boxes do not meet, as in append. */
static int stencil_depth_blind(const Batch *b) {
    const uint32_t flags = (uint32_t)b->pc.cfg[0] >> 8;
    return (flags & F_STENCIL) && stencil_split_needed(b->key.ztest, b->key.zfunc == VK_COMPARE_OP_ALWAYS,
                                                       (uint32_t)b->pc.bl[2], (uint32_t)b->pc.bl[3]);
}

static int batch_extends(const Batch *last, const Batch *b, uint32_t first) {
    return last->first + last->count == first && !memcmp(&last->key, &b->key, sizeof(b->key)) &&
           last->sx == b->sx && last->sy == b->sy && last->sw == b->sw && last->sh == b->sh &&
           !memcmp(last->bconst, b->bconst, sizeof(b->bconst)) &&
           !memcmp(&last->pc, &b->pc, sizeof(b->pc)) && last->dset == b->dset && last->pset == b->pset &&
           last->point == b->point && last->mp == b->mp &&
           (!b->key.light || last->light_first + last->count == b->light_first);
}

/* A depth-tested stencil state whose stencil-fail op runs, or whose depth-fail op runs and is
 * not the depth-pass op (stencil_passes_needed, #3282). ge.c gives each covered fragment one of
 * three ops (put_px_rgba_tested): the stencil-fail op where the stencil test fails, the
 * depth-fail op where it passes and the depth test fails, and the depth-pass op, with the
 * colour and depth, where both pass. The single batch can only discard where the pipeline depth
 * test or the shader's stencil test fails, so the draw is a set of batches over the same
 * vertices, each of which writes the pixels of one op:
 *  - the stencil-fail pass, where that op runs: the inverted stencil test (stencil_func_inverse)
 *    with the stencil-fail op as its depth-pass op, the depth test always passing;
 *  - the depth-fail pass, where that op runs: the stencil test with a stencil-fail op of KEEP,
 *    the depth-fail op as its depth-pass op, and the inverted depth test (zfunc_inverse) against
 *    the same fragment depth (the same lean); a fragment the colour batch's depth test
 *    rejects is one this test passes, and the other way round. With depth=32 the shared lean
 *    (PipeKey.zbias) keeps that partition exact, but no picture depends on it: a pass without it
 *    differs only where the leaning colour batch passes too, and there the colour batch, drawn
 *    after it from the same snapshot, stores the depth-pass stencil over it (host-depth's
 *    stencil decal checks those pixels);
 *  - the colour batch, the draw's own batch with stencil-fail and depth-fail ops of KEEP.
 * The passes write alpha (the stencil) alone, under the draw's alpha write mask, with no depth
 * write and no blend; the colour batch is last, after which the depth it writes is no longer the
 * one the depth-fail pass tested. Every batch of the set reads one destination snapshot, the one
 * taken for its first batch (Batch.mp, submit_list_ops), so each tests the stencil from before
 * the draw: the three write disjoint pixels, and the shader blend of the colour batch reads the
 * colour from before it as the single batch would. The set keeps the snapshot path (rmw_refuses):
 * the interlock's live destination would hold an earlier pass's stencil. Its primitives share the
 * set only where their boxes do not meet (append_stencil_passes): where they meet, ge.c's later
 * primitive sees the stencil and depth the earlier one left, whatever the ops. Returns how many
 * batches `out` holds, 2 or 3. */
static uint32_t stencil_pass_set(const Batch *b, Batch out[3]) {
    const uint32_t test = (uint32_t)b->pc.bl[2], ops = (uint32_t)b->pc.bl[3];
    const uint32_t func = test & 7u, sfail = ops & 7u, zfail = (ops >> 8) & 7u, amask = ops & 0xFF000000u;
    uint32_t n = 0;
    for (int pass = 0; pass < 2; pass++) {
        const int runs = pass == 0 ? sfail != 0u && func != 1u
                                   : zfail != 0u && b->key.zfunc != VK_COMPARE_OP_ALWAYS && func != 0u;
        if (!runs) continue;
        Batch *p = &out[n++];
        *p = *b;
        p->key.zwrite = 0;
        p->key.cmask = VK_COLOR_COMPONENT_A_BIT;
        p->key.blend_on = 0;
        p->key.srcf = p->key.dstf = p->key.eq = 0;
        if (pass == 0) {
            p->key.zfunc = VK_COMPARE_OP_ALWAYS;
            p->key.zbias = 0;
            p->pc.bl[2] = (int32_t)((test & ~7u) | stencil_func_inverse(func));
            p->pc.bl[3] = (int32_t)(amask | (sfail << 16));
        } else {
            p->key.zfunc = zfunc_inverse(b->key.zfunc);
            p->pc.bl[3] = (int32_t)(amask | (zfail << 16));
        }
    }
    Batch *colour = &out[n++];
    *colour = *b;
    colour->pc.bl[3] = (int32_t)(ops & ~0x0707u);
#if SR_GPU_LOGIC_MUTANT == 6
    colour->pc.bl[0] = (int32_t)((uint32_t)colour->pc.bl[0] & ~BL_LOGIC);
#endif
    for (uint32_t i = 0; i < n; i++) out[i].mp = i ? 2u : 1u;
    return n;
}

static int stencil_passes(const Batch *b) {
    const uint32_t flags = (uint32_t)b->pc.cfg[0] >> 8;
    return (flags & F_STENCIL) && stencil_passes_needed(b->key.ztest, b->key.zfunc == VK_COMPARE_OP_ALWAYS,
                                                        (uint32_t)b->pc.bl[2], (uint32_t)b->pc.bl[3]);
}

/* Queue a stencil pass set (stencil_pass_set) for the primitives [first, first + count) in box
 * `prim`, joining the set before it when that set is the same state's and its primitives' box does
 * not meet `prim`. */
static void append_stencil_passes(const Batch *b, uint32_t first, uint32_t count, const SnapRect *prim) {
    Batch set[3];
    const uint32_t n = stencil_pass_set(b, set);
    if (s_nbatch >= n) {
        Batch *last = &s_batch[s_nbatch - n];
        uint32_t i = 0;
        while (i < n && batch_extends(&last[i], &set[i], first)) i++;
        if (i == n) {
            if (!snap_rect_overlap(&s_tail_prims, prim)) {
                for (i = 0; i < n; i++) last[i].count += count;
                snap_rect_union(&s_tail_prims, prim);
                return;
            }
            s_replay_stats.stencil_splits++;
        }
    }
    for (uint32_t i = 0; i < n; i++) {
        set[i].first = first; set[i].count = count;
        s_batch[s_nbatch++] = set[i];
    }
    s_tail_prims = *prim;
}

static void depth_blind_pair(const Batch *b, Batch *colour, Batch *stencil) {
    *colour = *b;
    *stencil = *b;
    colour->key.cmask = (uint8_t)(colour->key.cmask & ~VK_COLOR_COMPONENT_A_BIT);
    colour->pc.bl[3] = (int32_t)((uint32_t)b->pc.bl[3] & ~7u);
#if SR_GPU_LOGIC_MUTANT == 8
    colour->pc.bl[0] = (int32_t)((uint32_t)colour->pc.bl[0] & ~BL_LOGIC);
#endif
    stencil->key.zfunc = VK_COMPARE_OP_ALWAYS;
    stencil->key.zwrite = 0;
    stencil->key.zbias = 0;
    stencil->key.cmask = VK_COLOR_COMPONENT_A_BIT;
    stencil->key.blend_on = 0;
    stencil->key.srcf = stencil->key.dstf = stencil->key.eq = 0;
}

static void append_depth_blind(const Batch *b, uint32_t first, uint32_t count, int self_dep,
                               const SnapRect *prim) {
    Batch colour, stencil;
    depth_blind_pair(b, &colour, &stencil);
    if (s_nbatch >= 2) {
        Batch *last_colour = &s_batch[s_nbatch - 2], *last_stencil = &s_batch[s_nbatch - 1];
        if (batch_extends(last_colour, &colour, first) && batch_extends(last_stencil, &stencil, first)) {
            if (!self_dep || !snap_rect_overlap(&s_tail_prims, prim)) {
                last_colour->count += count;
                last_stencil->count += count;
                if (self_dep) snap_rect_union(&s_tail_prims, prim);
                return;
            }
            s_replay_stats.stencil_splits++;
        }
    }
    colour.first = stencil.first = first;
    colour.count = stencil.count = count;
    s_batch[s_nbatch++] = colour;
    s_batch[s_nbatch++] = stencil;
    s_tail_prims = *prim;
}

/* Will the interlock order the fragments of batch `b` into s_cur? Its op then takes the interlock
 * (op_rmw: the target has its RMW objects, made with it and its depth binding, which a pending
 * list never outlives, and rmw_refuses does not name the batch; submit_list records a batch the
 * interlock accepts apart from one it refuses). psp.frag reads and writes each pixel inside
 * the ordered interlock, in primitive order, and the depth test runs in the pipeline in the same
 * order, or in the shader inside the interlock (rmw_shader_depth), so a primitive reads the
 * colour, stencil and depth that the primitives before it in the batch left, as in ge.c. */
static int interlock_orders(const Batch *b) {
    return target_has_rmw(s_cur) && !rmw_refuses(b);
}

/* Set when ge.c is handed a primitive (software_fallback_handover), cleared when the GPU queues
 * one (append): ge.c drew the last primitive, into the colour buffer at `fbp`. */
static struct {
    int on;
    uint32_t fbp;
} s_soft_last;

static void append(Batch *b, uint32_t first, uint32_t count) {
    if (__builtin_expect(s_wing_dst != NULL, 0)) { append_wing(b, first, count); return; }
    if (s_cpu_profile) s_cpu_profile_stats.append_calls++;
    if (b->sw <= 0 || count == 0) return;
    s_soft_last.on = 0;
    sr_vram_mark_renderer_pending();
    if (g_ace_on && s_cur && !key_is_ram(s_cur->fba)) ace_note_target_draw(s_cur->fba);
    if ((((uint32_t)b->pc.cfg[0] >> 8) & F_SHBLEND) && sr_perf_enabled)
        sr_perf_ge_event(SR_PERF_GE_SHBLEND_DRAW, 1);
    /* A write-once state reads its own writes, but only to reject every fragment after the first:
     * its primitives share the batch wherever they lie. T&L batches keep the split. */
    const int passes = stencil_passes(b);
    const int self_dep = passes || (!(b->once && !b->key.tnl) && stencil_reads_own_writes(b));
    SnapRect prim = !self_dep ? k_snap_rect_empty
                  : b->key.tnl ? tnl_rect(b, first, count, 0) : verts_rect(b, first, count);
    /* A T&L primitive of several triangles that reads its own writes is here only because the
     * interlock orders them (tnl_prim_declined), so its batch must take it, whatever it meets. */
    b->ordered = (uint8_t)(self_dep && b->key.tnl && count > 3u);
    if (passes) {
        append_stencil_passes(b, first, count, &prim);
        return;
    }
    if (stencil_depth_blind(b)) {
        append_depth_blind(b, first, count, self_dep, &prim);
        return;
    }
    if (s_nbatch) {
        Batch *last = &s_batch[s_nbatch - 1];
        if (s_cpu_profile) s_cpu_profile_stats.append_compare_calls++;
        if (batch_extends(last, b, first)) {
            /* Where the boxes meet, the primitive shares the batch only when the interlock orders
             * its fragments; on the snapshot path it would read the destination from before the
             * batch. A depth-blind pair (above) splits on either path: its colour batch draws every
             * primitive before its stencil batch writes the stencil they test. */
            const int meets = self_dep && snap_rect_overlap(&s_tail_prims, &prim);
            if (!meets || interlock_orders(b)) {
                last->count += count;
                if (self_dep) snap_rect_union(&s_tail_prims, &prim);
                last->ordered |= b->ordered;
                if (meets) { last->ordered = 1; s_cnt_ordered_merges++; }
                if (s_cpu_profile) s_cpu_profile_stats.append_merges++;
                return;
            }
            s_replay_stats.stencil_splits++;
        }
    }
    b->first = first; b->count = count;
    s_batch[s_nbatch++] = *b;
    s_tail_prims = prim;
}

static void ensure_room(uint32_t verts) {
    if (s_cpu_profile) s_cpu_profile_stats.ensure_room_calls++;
    if (s_nverts + verts > MAX_VERTS || s_nbatch >= MAX_BATCH - 2 ||   /* room for three */
        s_nwbatch >= MAX_BATCH - 2 ||
        s_nlight + verts > MAX_LIGHT_VERTS || s_nlights >= MAX_LIGHT_SETS) {
        if (s_cpu_profile) s_cpu_profile_stats.ensure_room_flushes++;
        submit_pending();
    }
}

/* Vulkan now carries EVERY blend state: exact fixed function where it maps, shader
 * blending against a destination snapshot everywhere else (including post-blend 16-bit
 * quantization and post-blend dither, which run in the shader in hardware order — see
 * build_state). Only states the batch model cannot express at all remain on ge.c, the
 * behavioral arbiter: the stencil states below, which read-modify-write destination bits per
 * pixel. The color test reads no destination: psp.frag runs it (F_CTEST). psp.frag also runs every
 * logic op (BL_LOGIC) in every batch that writes colour, and per-bit write masks (BL_WMASK), against
 * the destination it reads. A partial mask can amplify a rounding difference in an interpolated
 * highlight, so hook_tri leaves that combination to ge.c. */

/* Whether a texture level's bytes meet rows [row0, row1) of the framebuffer the draw writes. */
static int tex_level_meets_own_fb(uint32_t addr, uint32_t bufw, int w, int h, uint32_t row0, uint32_t row1) {
    const GeState *g = s_ge;
    const uint64_t row = (uint64_t)(g->fbw ? g->fbw : 512u) * ((g->fbfmt & 3u) == 3u ? 4u : 2u);
    const uint64_t fb = tgt_key(g->fbp), t0 = tgt_key(addr);
    return t0 < fb + row * row1 && fb + row * row0 < t0 + tex_span_size(bufw, w, h);
}

/* The shader runs the stencil test before the pipeline depth test, so a stencil-fail
 * pixel the depth test would also reject, or a depth-fail pixel, can only be dropped: the
 * ops for them must be KEEP while the depth test is on. A test that always passes never
 * runs its fail op: a stencil test the stencil-fail op, a depth test the depth-fail op.
 * Agreeing depth-fail and depth-pass ops take two batches instead (append_depth_blind), and
 * every other state whose ops can run there a set of stencil passes (append_stencil_passes),
 * except for a draw that textures from the framebuffer it draws with the alpha or colour test
 * on: a later batch of the draw would test texels an earlier one may have drawn, so that draw
 * stays on ge.c, unless its scissor keeps it off the texture (tex_outside_scissor, #3282). Clear
 * mode ignores the stencil test (ge.c put_px_rgba). */

/* Does the scissor keep every pixel this state can draw off its texture, a rectangle of the same
 * framebuffer (an off-screen part of the buffer used as a texture)? Then no batch of the draw, and
 * no primitive before it in the same state, changes a texel. Answered only where the texture's
 * texels are the framebuffer's pixels: the same format and stride, a whole pixel offset from the base, no
 * swizzle, no mip level and no reordering view of VRAM. The texture unit clamps or wraps each texel index
 * inside the texture's size (ge.c tex_coord), so it reads nothing outside the rectangle. */
static int tex_outside_scissor(void) {
    const GeState *g = s_ge;
    const uint32_t stride = g->fbw ? g->fbw : 512u, bpp = (g->fbfmt & 3u) == 3u ? 4u : 2u;
    if (g->tex_fmt != (g->fbfmt & 3u) || g->tex_bufw != stride || g->tex_swizzle || ge_tex_mip_active(g) ||
        (is_vram(g->tex_addr) && (g->tex_addr & 0x00200000u)) || (is_vram(g->fbp) && (g->fbp & 0x00200000u)) ||
        g->tex_w <= 0 || g->tex_h <= 0)
        return 0;
    const uint32_t fb0 = tgt_key(g->fbp), t0 = tgt_key(g->tex_addr);
    if (t0 < fb0 || (t0 - fb0) % bpp != 0u) return 0;
    const int x0 = (int)((t0 - fb0) / bpp % stride), y0 = (int)((t0 - fb0) / bpp / stride);
    const int x1 = x0 + g->tex_w, y1 = y0 + g->tex_h;
    if (x1 > (int)stride || y1 > FB_H) return 0;
    return x1 <= (int)g->scis_x1 || (int)g->scis_x2 < x0 || y1 <= (int)g->scis_y1 || (int)g->scis_y2 < y0;
}

static int tex_reads_own_fb_tested(void) {
    const GeState *g = s_ge;
    if (!g->tex_enable || !g->tex_addr) return 0;
    if (!(g->atest_enable && (g->atest & 7u) != 1u) && !color_test_active(g)) return 0;
    return tex_level_meets_own_fb(g->tex_addr, g->tex_bufw, g->tex_w, g->tex_h, 0u, FB_H) && !tex_outside_scissor();
}

/* A draw into a framebuffer in main RAM that textures, at any level, from the scissor's rows of it (a
 * texture may stand right after a small framebuffer's last row). ge.c samples each pixel the draw has already
 * stored; the GPU samples a copy from before the batch, the limit a framebuffer in VRAM has. One in main RAM
 * stays on ge.c for such a draw (#3286). */
static int ram_fb_feedback(void) {
    const GeState *g = s_ge;
    if (is_vram(g->fbp) || g->clear || !g->tex_enable || !g->tex_addr) return 0;
    const uint32_t row0 = (uint32_t)g->scis_y1;
    const uint32_t row1 = (uint32_t)g->scis_y2 < FB_H ? (uint32_t)g->scis_y2 + 1u : FB_H;
    if (tex_level_meets_own_fb(g->tex_addr, g->tex_bufw, g->tex_w, g->tex_h, row0, row1)) return 1;
    for (uint32_t i = 0; ge_tex_mip_active(g) && i < g->tex_max_level; i++)
        if (tex_level_meets_own_fb(g->tex_mip_addr[i], g->tex_mip_bufw[i], 1 << g->tex_mip_wlog2[i],
                                   1 << g->tex_mip_hlog2[i], row0, row1))
            return 1;
    return 0;
}

static int stencil_gpu_supported(void) {
    if (!s_ge->stencil_enable || s_ge->clear || !s_ge->ztest_enable) return 1;
    const uint32_t func = s_ge->stencil_test & 7u;
    const int zalways = (s_ge->ztest & 7u) == 1u;
    if (stencil_split_needed(1, zalways, func, s_ge->stencil_op) ||
        stencil_passes_needed(1, zalways, func, s_ge->stencil_op))
        return !tex_reads_own_fb_tested();
    return 1;
}

static int gpu_state_unsupported_reason(void) {
    if (!stencil_gpu_supported()) return GEGPU_FALLBACK_STENCIL;
    /* Framebuffer placements the persistent-target model cannot represent: a color buffer whose
     * rows leave main RAM or that lies in no memory, one in main RAM the draw also textures from
     * (ram_fb_feedback), a stride above the largest a target takes, and a depth stride (zbw, or with
     * zbw 0 the colour stride) above the 512 pixels a depth surface holds. */
    if (!target_place_supported(s_ge->fbp, s_ge->fbw, s_ge->fbfmt & 3u) || ram_fb_feedback())
        return GEGPU_FALLBACK_RAM_FB;
    if (s_ge->fbw > GEGPU_FB_MAX_STRIDE || (s_ge->zbw ? s_ge->zbw : s_ge->fbw) > FB_W)
        return GEGPU_FALLBACK_WIDE_STRIDE;
    /* A drawing region that does not start at 0 moves each pixel on its own, some past the end of their
     * row (ge.c region_move, #5717). No game is known to use one. */
    if (s_ge->region_start) return GEGPU_FALLBACK_WIDE_STRIDE;
    /* Mip levels one Vulkan mip chain cannot hold (#1373). */
    return -1;
}

/* psp.frag runs the color test on the colour ge.c's would be: under the test it computes the
 * texture function in integers as ge.c shade() does, and, where TEXFILTER is linear both ways,
 * filters the texel as ge.c sample_level_f does, in integers from the four texels (#3283). With one
 * TEXFILTER field linear and the other nearest, ge.c picks between them by the texel footprint: where
 * every pixel of a primitive has one footprint, the hook takes ge.c's pick and gives psp.frag that
 * filter (ctest_filter_pick). Inputs it cannot reproduce exactly stay on ge.c: a Gouraud-interpolated
 * triangle colour (ge.c steps it in whole numbers as a PSP does, ge_shared.h GePlane), a fog factor
 * that changes across the primitive (ge.c interpolates it in its own float arithmetic and truncates),
 * mip levels, and a mixed filter on a primitive whose footprint changes from pixel to pixel. The colour
 * key turns a colour 1 away into a pixel kept or dropped, so those draws stay on ge.c.
 * `interp`: the primitive's vertex colours differ, so Gouraud shading interpolates them (a
 * triangle: tri_colours_vary; T&L, whose colours the vertex shader computes: always);
 * `fog_varies`: transform mode, and the vertices' fog factors differ (a sprite, a line pixel and a
 * point have one factor); `footprint_varies`: transform mode, and the vertices' 1/w differ (a
 * sprite's texel step is one for all its pixels). Returns the first cause that applies
 * (GEGPU_CTEST_*, in their order), or -1 when psp.frag draws the colour exactly. */
static int color_test_colour_inexact(int interp, int fog_varies, int footprint_varies) {
    const GeState *g = s_ge;
    if (!color_test_active(g)) return -1;
    if (interp && g->shade_gouraud) return GEGPU_CTEST_GOURAUD;
    if (fog_varies && g->fog_enable) return GEGPU_CTEST_FOG;
    if (g->tex_enable && g->tex_addr) {
        if (ge_tex_mip_active(g)) return GEGPU_CTEST_MIPS;
        const unsigned filter = tex_filter_variant(g->tex_filter);
        if (footprint_varies && (filter == 1u || filter == 2u)) return GEGPU_CTEST_FILTER;
    }
    return -1;
}

/* Under the color test a primitive with one TEXFILTER field linear and the other nearest, and one
 * footprint for all its pixels, takes the filter ge.c shade() picks for it: `minified` is ge.c's
 * tex_footprint_rho2 above 1. psp.frag's exact texel then reads that filter alone (F_NEAREST). */
static int ctest_filter_mixed(void) {
    const GeState *g = s_ge;
    const unsigned filter = tex_filter_variant(g->tex_filter);
    return color_test_active(g) && g->tex_enable && g->tex_addr && (filter == 1u || filter == 2u);
}

static void ctest_filter_pick(Batch *b, int minified) {
    const int linear = (int)((s_ge->tex_filter >> (minified ? 0 : 8)) & 1u);
    const uint32_t bit = (uint32_t)F_NEAREST << 8;
    b->pc.cfg[0] = (int32_t)(linear ? (uint32_t)b->pc.cfg[0] & ~bit : (uint32_t)b->pc.cfg[0] | bit);
}

/* ge.c raster_tri's footprint verdict for a triangle whose vertices share one 1/w (1 in through
 * mode), which is one for all its pixels: its float expressions, on its 28.4 vertices, in its order. */
static int tri_minified(const GeVtx *A, const GeVtx *B, const GeVtx *C, int persp) {
    long long ax = (long long)ge_corner16(A->x, A->rw), ay = (long long)ge_corner16(A->y, A->rw);
    long long bx = (long long)ge_corner16(B->x, B->rw), by = (long long)ge_corner16(B->y, B->rw);
    long long cx = (long long)ge_corner16(C->x, C->rw), cy = (long long)ge_corner16(C->y, C->rw);
    long long area2 = (bx - ax) * (cy - ay) - (cx - ax) * (by - ay);
    if (area2 == 0) return 0;                            /* it covers no pixel */
    if (area2 < 0) {
        const GeVtx *v = B; B = C; C = v;
        long long s = bx; bx = cx; cx = s;
        s = by; by = cy; cy = s;
        area2 = -area2;
    }
    const float inv = 1.0f / (float)area2;
    const float u_ac = A->u - C->u, u_bc = B->u - C->u, v_ac = A->v - C->v, v_bc = B->v - C->v;
    const float w0_dx = -(float)(cy - by) * 16.0f * inv, w1_dx = -(float)(ay - cy) * 16.0f * inv;
    const float w0_dy = (float)(cx - bx) * 16.0f * inv, w1_dy = (float)(ax - cx) * 16.0f * inv;
    float u_dx = w0_dx * u_ac + w1_dx * u_bc, v_dx = w0_dx * v_ac + w1_dx * v_bc;
    float u_dy = w0_dy * u_ac + w1_dy * u_bc, v_dy = w0_dy * v_ac + w1_dy * v_bc;
    if (persp) {
        const float inv_rw = C->rw != 0.0f ? 1.0f / C->rw : 1.0f;
        u_dx *= inv_rw; v_dx *= inv_rw; u_dy *= inv_rw; v_dy *= inv_rw;
    }
    return fmaxf(u_dx * u_dx + v_dx * v_dx, u_dy * u_dy + v_dy * v_dy) > 1.0f;
}

/* Whether a primitive under the color test goes to ge.c: one whose colour psp.frag cannot
 * reproduce (color_test_colour_inexact), and also one it can while ge.c drew the last primitive
 * into the same colour buffer. ge.c draws that one exactly too, and handing the target back to
 * the GPU for it would cost a readback at the next inexact one: a mesh whose flat triangles
 * (exact) and Gouraud ones (not) alternate, or exact sprites between inexact draws, would
 * otherwise hand the target back and forth, one readback per switch. A primitive the GPU draws
 * ends the run, so a run of exact draws stays on the GPU. Returns the cause (GEGPU_CTEST_*, RUN
 * for the run), or -1 when the GPU draws the primitive. */
static int color_test_soft(int interp, int fog_varies, int footprint_varies) {
    if (!color_test_active(s_ge)) return -1;
    const int cause = color_test_colour_inexact(interp, fog_varies, footprint_varies);
    if (cause >= 0) return cause;
    return s_soft_last.on && s_soft_last.fbp == s_ge->fbp ? GEGPU_CTEST_RUN : -1;
}

/* Do a triangle's vertex colours differ? One whose three vertices carry one colour is flat under
 * either shading model: ge.c raster_tri interpolates VC + w0 (VA - VC) + w1 (VB - VC), both
 * differences are 0, and every pixel gets the vertex colour itself. hook_tri then captures the
 * three equal colours it captures for a flat-shaded triangle, so the GPU draws it the same way.
 * Alpha counts too: an interpolated alpha would reach the blend rounded where ge.c truncates it. */
static int tri_colours_vary(const GeVtx *A, const GeVtx *B, const GeVtx *C) {
    return A->r != C->r || B->r != C->r || A->g != C->g || B->g != C->g ||
           A->b != C->b || B->b != C->b || A->a != C->a || B->a != C->a ||
           A->highlight != C->highlight || B->highlight != C->highlight;
}

/* Software primitives by reason, always counted (gegpu_fallback_counts, #2151), and the
 * color-test ones by cause (gegpu_color_test_counts, #3283). */
static unsigned long long s_fallback_sw_prims[GEGPU_FALLBACK_REASONS];
static unsigned long long s_ctest_sw_prims[GEGPU_CTEST_CAUSES];

/* `forced` is the reason a primitive falls back whatever its fragment state (a textured line, a
 * mip-textured point, a colour test the GPU cannot match), or -1 for one that falls
 * back only under an unsupported state. `counted` 0 leaves the primitive out of the
 * per-reason count: a T&L primitive declined here reaches hook_tri as triangles, and hook_tri counts
 * those it hands to ge.c (it may draw some on the GPU instead). The readback, if any, is counted
 * either way.
 * Returns 1 when ge.c draws the primitive, 0 when the GPU does, and -1 when neither can: the
 * GPU's pixels or depth, newer than guest VRAM, could not be handed to ge.c (a failed submit or
 * readback). The GPU's copy then stays valid, and the caller drops the primitive rather than
 * have ge.c draw it over stale VRAM; said once, then counted. */
static int software_fallback_refused(const char *why) {
    if (!s_cnt_fallback_refused++)
        fprintf(stderr, "gegpu: a software-fallback primitive is not drawn: %s, so ge.c would draw it over "
                "stale guest VRAM (later ones are counted)\n", why);
    return -1;
}

/* Hand the current colour target and depth surface to ge.c, which draws the next primitive:
 * the target's GPU pixels are written back to guest VRAM, and the depth surface the GE state
 * names now (zbp, and zbw or the colour stride, as ge.c's zbuf_stride) is read into ge.c's depth
 * buffer when the GPU holds it. The target's last depth surface is that one only when its key
 * matches: after a zbp or zbw change it is another surface, which stays GPU-resident as it is.
 * `reason` (GEGPU_FALLBACK_*, or -1 for none) counts the readback, and for
 * GEGPU_FALLBACK_COLOR_TEST `cause` (GEGPU_CTEST_*) too. Returns 1, or -1 as
 * software_fallback_begin_counted does. */
static int software_fallback_handover(int reason, int cause) {
    if (s_nbatch && !submit_pending()) return software_fallback_refused("the queued GPU batches did not submit");

    Target *t=target_find_by_fba(tgt_key(s_ge->fbp));
    movie_note_write(t, 0, 1, 0.0f, 0.0f, 0.0f, 0.0f);   /* a GE write the GPU does not draw (#2111) */
    if (t&&t->gpu_valid) {
        if (reason >= 0) s_replay_stats.fallback_readbacks[reason]++;
        if (reason == GEGPU_FALLBACK_COLOR_TEST && cause >= 0 && cause < GEGPU_CTEST_CAUSES)
            s_replay_stats.color_test_readbacks[cause]++;
        if (!target_readback(t))
            return software_fallback_refused("the target's GPU pixels could not be written back to guest VRAM");
        readback_discard_target(t);
        t->gpu_valid=0;
    }
    /* ge.c's stores to main RAM call no hook: no RAM target may stay resident under them. */
    if (g_ge_ram_hi && !is_vram(s_ge->fbp) && !hook_ram_release())
        return software_fallback_refused("a target in main RAM could not be written back to guest memory");
    const uint32_t zba=vram_off(s_ge->zbp);
    const uint32_t zs=s_ge->zbw?s_ge->zbw:(s_ge->fbw?s_ge->fbw:512);
    DepthEnt *d = NULL;
    for (int i = 0; !d && i < MAX_DEP; i++)
        if (depth_matches(&s_deps[i], zba, zs, s_ge->fbfmt == 3u)) d = &s_deps[i];
    if (s_cur==t) s_cur=NULL;
    s_tmpl_ok=0;
    /* depth_to_cpu fills ge.c's buffer for the current surface: one it held for another is
     * written to guest VRAM first (ge_zbuf_prepare_current), not overwritten. */
    if (!depth_finish_partial(0x04000000u, GEGPU_VRAM_BYTES, d) || !depth_finish_under_software(d))
        return software_fallback_refused("another depth buffer could not be written back to guest VRAM");
    if (d && !depth_all_stale(d) && (!ge_zbuf_prepare_current() || (s_zbuf = ge_zbuf_ptr()) == NULL))
        return software_fallback_refused("ge.c's depth buffer could not take the current depth surface");
    if (d && !depth_to_cpu(d))
        return software_fallback_refused("the GPU's depth could not be read back into ge.c's depth buffer");
    s_soft_last.fbp = s_ge->fbp;
    s_soft_last.on = 1;
    return 1;
}

/* `cause` is the GEGPU_CTEST_* cause when `forced` is GEGPU_FALLBACK_COLOR_TEST (each caller that
 * forces it passes one), else -1. */
static int software_fallback_begin_counted(int forced, int cause, int counted) {
    const int reason = forced >= 0 ? forced : gpu_state_unsupported_reason();
    if (reason < 0) return 0;
    if (reason != GEGPU_FALLBACK_COLOR_TEST) cause = -1;
    s_replay_stats.fallback_prims++;
    if (counted) {
        if (!s_fallback_sw_prims[reason]++ && !g_ace_on && !g_timing_package_on)
            fprintf(stderr, "AUTHENTIC: software fallback: %s\n", gegpu_fallback_token(reason));
        if (cause >= 0 && cause < GEGPU_CTEST_CAUSES) s_ctest_sw_prims[cause]++;
    }
    return software_fallback_handover(reason, cause);
}

/* A primitive the GPU would draw but has no target for: begin_target failed (a colour target or
 * depth surface could not be made). It is handed to ge.c through the software fallback's handover, so
 * ge.c draws it over current guest VRAM; said once, then counted. A draw past the
 * rows of a target near the end of VRAM takes the same path, counted apart (s_cnt_past_vram_end). The
 * hook's result, as fallback_hook_result gives it (0, or 1 when refused). */
static int target_failed_fallback(void) {
    if (s_begin_past_vram_end) {
        if (!s_cnt_past_vram_end++)
            fprintf(stderr, "gegpu: a primitive's scissor reaches past the end of VRAM; ge.c draws it "
                    "(later ones are counted)\n");
    } else if (!s_cnt_target_failed++)
        fprintf(stderr, "gegpu: a primitive has no GPU target (its colour target or depth surface could "
                "not be made); ge.c draws it (later ones are counted)\n");
    return software_fallback_handover(-1, -1) > 0 ? 0 : 1;
}

/* A primitive hook's result for software_fallback_begin's: 0 hands the primitive to ge.c, 1 drops
 * it (refused), and -1 (go on) leaves the GPU to draw it. */
static int fallback_hook_result(int fallback) {
    return fallback > 0 ? 0 : fallback < 0 ? 1 : -1;
}

static int software_fallback_begin(int forced) {
    return software_fallback_begin_counted(forced, -1, 1);
}

/* A primitive under the color test: `cause` (GEGPU_CTEST_*) sends it to ge.c, and -1 leaves it to
 * `forced`, another reason or -1, and to the GPU unless its state is one the GPU path cannot draw. */
static int software_fallback_begin_ctest(int cause, int forced) {
    return software_fallback_begin_counted(cause >= 0 ? GEGPU_FALLBACK_COLOR_TEST : forced, cause, 1);
}

/* ---- primitive hooks ---------------------------------------------------------------------- */

/* Fail closed on a non-finite vertex, with the SAME rule the software rasterizer applies
 * (ge_vtx_finite in ge_shared.h, applied in ge.c before the capture seam). A NaN screen
 * position or clip-w becomes a NaN gl_Position here, and a NaN gl_Position has an
 * UNDEFINED fixed-function clipper verdict on Vulkan: the primitive is not reliably
 * clipped away, so the rasterizer can cover an unbounded area - the spikes/garbage a
 * non-finite skinned vertex produces. ge.c normally drops such a vertex before the seam
 * (its CVtx::nf verdict is stronger: it also sees the clip position and the lit colour);
 * this is the same verdict enforced on the Vulkan side, so the two GE paths cannot
 * disagree and a future caller that reaches the seam unchecked still fails closed.
 * The drop is counted like ge.c's GESTAT nonfinite= and the primitive is reported as
 * TAKEN (return 1), so the software rasterizer does not then draw what we just rejected. */
/* Two different 1s: hook_finite() returns 1 when every vertex is finite (accept); a
 * hook returns 1 when it TOOK the primitive, which includes rejecting a non-finite one
 * so the software rasterizer does not draw it either. */
static int hook_finite(const GeVtx *const *v, int n) {
    for (int i = 0; i < n; i++)
        if (!ge_vtx_finite(v[i])) { s_cnt_nonfinite++; return 0; }
    return 1;
}

/* PSP-GE-RASTER-002 and -004: x at or past a stride belongs to a later row.
 * The images cannot alias those pixels. Only check coverage when the scissor
 * reaches such a column in a buffer the draw uses, including read-only depth. */
#ifdef SR_GPU_COHERENCE_SELFTEST
static unsigned s_spill_checks, s_spill_steps;
#endif
static inline int spill_column(void) {
#ifdef SR_GPU_COHERENCE_SELFTEST
    s_spill_checks++;
#endif
    const GeState *g = s_ge;
    if (g->fbw >= FB_W && g->zbw >= FB_W) return FB_W;
    const uint32_t fbw = g->fbw ? g->fbw : FB_W;
    const uint32_t zbw = g->zbw ? g->zbw : fbw;
    uint32_t x = g->clear && !(g->clear_mode & 0x300u) ? FB_W : fbw;
    if (zbw < x && (g->clear ? (g->clear_mode & 0x400u) != 0 : g->ztest_enable)) x = zbw;
    if (x >= FB_W || (int)x > g->scis_x2) return FB_W;
    return (int)x > g->scis_x1 ? (int)x : g->scis_x1;
}

static int spill_pixel(int x, int y, int first) {
    return x >= first && x < FB_W && x <= s_ge->scis_x2 &&
           y >= 0 && y < FB_H && y >= s_ge->scis_y1 && y <= s_ge->scis_y2;
}

/* How many pixel centres from column `first` to `right` lie left of an edge that runs down from (x0, y0) to (x1, y1),
 * in its rows from `start` to `end`. The corners are in sixteenths. A centre on the edge is not left of it, and the
 * edge has the row of a centre level with its upper end, not with its lower one: raster_tri's top-left rule. The sum
 * over the rows is exact and takes Euclid's few steps, not a look at each row. */
static int64_t edge_centres(int64_t x0, int64_t y0, int64_t x1, int64_t y1, int first, int right, int start, int end) {
    int64_t row = ge_line_floordiv(y0 + 7, 16), past = ge_line_floordiv(y1 + 7, 16);
    if (row < start) row = start;
    if (past > end + 1) past = end + 1;
    if (row >= past) return 0;
    /* The i-th of these rows has (a * i + b) / m of the centres, rounded down, kept within 0 and `all`. */
    int64_t rows = past - row, m = 16 * (y1 - y0), a = 16 * (x1 - x0), sum = 0;
    int64_t b = (x0 - 8) * (y1 - y0) + (x1 - x0) * (16 * row + 8 - y0) + m - 1 - first * m;
    const int64_t all = right + 1 - first;
    if (a < 0) {   /* from the last row up: the sum is the same */
        b += a * (rows - 1);
        a = -a;
    }
    if (b + a * (rows - 1) < m) return 0;
    if (b >= all * m) return all * rows;
    if (b < m) {
        const int64_t none = (m - b + a - 1) / a;
        b += a * none;
        rows -= none;
    }
    if (b + a * (rows - 1) >= all * m) {
        const int64_t some = b >= all * m ? 0 : (all * m - b + a - 1) / a;
        sum = all * (rows - some);
        rows = some;
    }
    while (rows > 0) {
#ifdef SR_GPU_COHERENCE_SELFTEST
        s_spill_steps++;
#endif
        sum += rows * (rows - 1) / 2 * (a / m) + rows * (b / m);
        a %= m;
        const int64_t rest = a * rows + b % m;
        rows = rest / m;
        b = rest % m;
        const int64_t swap = a;
        a = m;
        m = swap;
    }
    return sum;
}

/* A corner outside the stride is not enough: count the covered centres there. In every row they lie left of the
 * triangle's right edge and not left of its left one, and of those two one runs down and the other one up. */
static int tri_spills(const GeVtx *a, const GeVtx *b, const GeVtx *c, int first) {
    if (a->x <= first && b->x <= first && c->x <= first) return 0;
    const GeVtx *v[3] = { a, b, c };
    int64_t x[3], y[3];
    for (int i = 0; i < 3; i++) {
        x[i] = (int64_t)ge_corner16(v[i]->x, v[i]->rw);
        y[i] = (int64_t)ge_corner16(v[i]->y, v[i]->rw);
    }
    /* The centres of the first and the last column asked for. A triangle's rightmost edge and corner are
     * never covered, so one that ends on the first centre stays outside. */
    const int right = s_ge->scis_x2 < FB_W ? s_ge->scis_x2 : FB_W - 1;
    const int64_t side[2] = { first * 16 + 8, right * 16 + 8 };
    if (first > right) return 0;   /* the scissor leaves no column */
    if (x[0] <= side[0] && x[1] <= side[0] && x[2] <= side[0]) return 0;
    if (x[0] > side[1] && x[1] > side[1] && x[2] > side[1]) return 0;
    int64_t top = y[0], bottom = y[0];
    for (int i = 1; i < 3; i++) {
        if (y[i] < top) top = y[i];
        if (y[i] > bottom) bottom = y[i];
    }
    int start = s_ge->scis_y1 > 0 ? s_ge->scis_y1 : 0;
    int end = s_ge->scis_y2 < FB_H ? s_ge->scis_y2 : FB_H - 1;
    if (top > end * 16 + 8 || bottom <= start * 16 + 8) return 0;
    /* raster_tri culls by the corners as the game gave them: rounding can turn a sliver around. */
    const float given = (b->x - a->x) * (c->y - a->y) - (c->x - a->x) * (b->y - a->y);
    if (given == 0.0f || (given < 0.0f && s_ge->cull_enable && !s_ge->clear && !getenv("SR_NOCULL"))) return 0;
    const int64_t area = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);
    if (!area) return 0;
    int64_t covered = 0;
    for (int i = 0; i < 3; i++) {
        const int j = (i + 1) % 3;
        if (y[i] < y[j]) covered += edge_centres(x[i], y[i], x[j], y[j], first, right, start, end);
        if (y[i] > y[j]) covered -= edge_centres(x[j], y[j], x[i], y[i], first, right, start, end);
    }
    return covered != 0;
}

/* The triangles of one PRIM share its state: the fallback verdict, the batch state and the
 * bound target depend only on GE state, which a GE command changes (the state serial), and
 * on the backend's own submissions and target changes. hook_tri keeps the verdict of the
 * PRIM's first accepted triangle and reuses it until one of those moves. */
static struct {
    int valid;
    int persp;
    uint32_t serial;
    uint32_t flushgen;
    const Target *target;
    Batch batch;
    int spill;
} s_tri_state;

/* ---- a texture over the pixels the draw writes (#5780) -----------------------------------------
 * ge.c samples guest VRAM while it draws, so a texture that shares bytes with the pixels of its own
 * primitive changes under it. The GPU path decodes such a texture once, before the draw, unless it is
 * the target's image as it is (tex_is_target_image), which it binds. A primitive whose texels share a
 * byte with its own pixels, or with those of earlier primitives drawn since that decode, therefore goes
 * to ge.c. Both sides are counted in bytes, each row by its own stride. */

/* The texels a primitive samples: texel coordinates of its first and last pixel centres. */
typedef struct TexelBox { double u0, u1, v0, v1; } TexelBox;

/* The first and last texel [*first, *last] that coordinates `lo` to `hi` read on an axis of `size`
 * texels, as ge.c picks, clamps and repeats them; the whole axis when they cannot be told. */
static void texel_axis(double lo, double hi, int size, int clamp, int linear, uint32_t *first, uint32_t *last) {
    if (size > 512) size = 512;
    *first = 0;
    *last = (uint32_t)size - 1u;
    if (!(lo <= hi) || !isfinite(lo) || !isfinite(hi)) return;
    double a = floor(lo), z = floor(hi);
    if (linear) {                          /* the second tap, unless its weight truncates to 0 */
        a = floor(lo - 0.5);
        z = floor(hi - 0.5);
        if (hi - 0.5 - z >= 1.0 / 16.0) z += 1.0;
    }
    if (clamp) {
        a = fmin(fmax(a, 0.0), size - 1.0);
        z = fmin(fmax(z, 0.0), size - 1.0);
    } else {
        const double turn = (double)size * floor(a / (double)size);
        a -= turn;
        z -= turn;
        if (z >= (double)size) return;     /* across the seam */
    }
    *first = (uint32_t)a;
    *last = (uint32_t)z;
}

/* Whether texels `s` (NULL: all of them) of one texture level share a byte with the pixels `px` of the
 * framebuffer. The texture is taken in lines: a row, 8 rows of a swizzled texture (blocks of 16
 * bytes by 8 rows, stored one after the other) or 4 rows of a DXT one (blocks of 4 x 4 texels). */
static int tex_level_meets_pixels(uint32_t addr, uint32_t bufw, int w, int h, const TexelBox *s, const SnapRect *px) {
    static const uint8_t bits_of[11] = { 16, 16, 16, 32, 4, 8, 16, 32, 4, 8, 8 };
    const GeState *g = s_ge;
    if (w <= 0 || h <= 0 || !is_vram(addr) || snap_rect_empty(px)) return 0;
    const uint32_t bits = g->tex_fmt < 11u ? bits_of[g->tex_fmt] : 16u, stride = bufw ? bufw : (uint32_t)w;
    const int linear = (g->tex_filter & 0x101u) != 0u;
    uint32_t u0, u1, v0, v1;
    /* Of a side declared above 512 the GE reads 512 texels (ge_tex_fetch_size). */
    texel_axis(s ? s->u0 : 1.0, s ? s->u1 : 0.0, ge_tex_fetch_size(w), (int)(g->tex_wrap & 1u), linear, &u0, &u1);
    texel_axis(s ? s->v0 : 1.0, s ? s->v1 : 0.0, ge_tex_fetch_size(h), (int)((g->tex_wrap >> 8) & 1u), linear, &v0, &v1);
    uint32_t rows = 1u, pitch = ge_tex_row_bytes(stride, bits), c0 = u0 * bits / 8u, c1 = (u1 * bits + bits + 7u) / 8u;
    if (g->tex_fmt >= 8u) {
        const uint32_t block = g->tex_fmt == 8u ? 8u : 16u;
        rows = 4u;
        pitch = (stride / 4u ? stride / 4u : 1u) * block;
        c0 = u0 / 4u * block;
        c1 = (u1 / 4u + 1u) * block;
    } else if (g->tex_swizzle) {
        rows = 8u;
        pitch = stride * bits / 32u * 4u * 8u;
        c0 = c0 / 16u * 128u;
        c1 = (c1 + 15u) / 16u * 128u;
    }
    const uint32_t bpp = (g->fbfmt & 3u) == 3u ? 4u : 2u;
    const int64_t row = (int64_t)(g->fbw ? g->fbw : 512u) * bpp;
    const int64_t p0 = (int64_t)vram_off(g->fbp) + px->x0 * (int64_t)bpp, wide = (px->x1 - px->x0) * (int64_t)bpp;
    const uint32_t l0 = v0 / rows, l1 = v1 / rows;
    const int view = (addr & 0x00200000u) != 0u;
    /* Most textures in VRAM lie clear of the framebuffer: their whole span says so at once. */
    uint32_t first = vram_off(addr) + l0 * pitch + c0, span = (l1 - l0) * pitch + c1 - c0;
    if (view) vram_view_envelope(first & 0x001FFFFFu, span, &first, &span);
    if (p0 + (px->y1 - 1) * row + wide <= (int64_t)first || (int64_t)first + span <= p0 + px->y0 * row) return 0;
    for (uint32_t line = l0; line <= l1; line++) {
        uint32_t off = vram_off(addr) + line * pitch + c0, bytes = c1 - c0;
        if (view) vram_view_envelope(off & 0x001FFFFFu, bytes, &off, &bytes);
        /* the first drawn row that ends past the line's first byte, if it starts before its last */
        const int64_t before = (int64_t)off - p0 - wide;
        const int64_t y = before < 0 ? 0 : before / row + 1;
        const int64_t at = y > px->y0 ? y : px->y0;
        if (at < px->y1 && p0 + at * row < (int64_t)off + bytes) return 1;
    }
    return 0;
}

/* The pixels the GPU drew into the framebuffer at s_own_fba with the texture state_get holds. */
static SnapRect s_own_drawn;
static uint32_t s_own_fba;

/* Whether state_get would hand out the state it holds: no new decode of the texture. */
static int state_is_current(int persp, int sprite) {
    StateSnap sn;
    if (!s_tmpl_ok) return 0;
    snap_fill(&sn, persp, sprite);
    return !memcmp(&sn, &s_snapst, sizeof(sn));
}

/* Whether the texture lies over the framebuffer (its 272 rows) and the GPU path would decode it from
 * guest VRAM: the states tex_own_forced judges by each primitive. Most draws stop at the first line. */
static int tex_decoded_over_own_fb(void) {
    const GeState *g = s_ge;
    if (!g->tex_enable || g->clear || !is_vram(g->tex_addr) || !is_vram(g->fbp)) return 0;
    const SnapRect all = { 0, 0, (int)(g->fbw && g->fbw < (uint32_t)FB_W ? g->fbw : (uint32_t)FB_W), FB_H };
    int over = tex_level_meets_pixels(g->tex_addr, g->tex_bufw, g->tex_w, g->tex_h, NULL, &all);
    for (uint32_t i = 0; !over && ge_tex_mip_active(g) && i < g->tex_max_level && i < 7u; i++)
        over = tex_level_meets_pixels(g->tex_mip_addr[i], g->tex_mip_bufw[i], 1 << g->tex_mip_wlog2[i],
                                      1 << g->tex_mip_hlog2[i], NULL, &all);
    if (!over) return 0;
    /* The target the texture starts in: this one, or one at a nearer base (target_containing). */
    const uint32_t off = vram_off(g->tex_addr), fba = vram_off(g->fbp);
    const Target *src = target_containing(off);
    if (src && src->fba != fba && src->fba <= off && (src->fba > fba || off < fba))
        return !(src->gpu_valid && tex_is_target_image(src->stride, src->fmt, off - src->fba));
    return !(off >= fba && tex_is_target_image(g->fbw ? g->fbw : 512u, g->fbfmt & 3u, off - fba));
}

/* The one rule: GEGPU_FALLBACK_TEXTURE when a primitive that may cover x0 to x1 and y0 to y1 and samples
 * the texels `s` reads bytes it or an earlier primitive of the same texture decode writes, else -1. The
 * callers have asked tex_decoded_over_own_fb. */
static int tex_own_forced(int persp, int sprite, float x0, float y0, float x1, float y1, const TexelBox *s) {
    const GeState *g = s_ge;
    if (gpu_state_unsupported_reason() >= 0) return -1;
    const uint32_t fba = vram_off(g->fbp);
    const int last_col = FB_W - 1;
    SnapRect px;
    verts_span(x0, x1, g->scis_x1 > 0 ? (int)g->scis_x1 : 0,
               ((int)g->scis_x2 < last_col ? (int)g->scis_x2 : last_col) + 1, &px.x0, &px.x1);
    verts_span(y0, y1, g->scis_y1 > 0 ? (int)g->scis_y1 : 0,
               ((int)g->scis_y2 < FB_H - 1 ? (int)g->scis_y2 : FB_H - 1) + 1, &px.y0, &px.y1);
    if (snap_rect_empty(&px)) return -1;
    s_tri_state.valid = 0;                 /* each of these primitives asks state_get */
    if (s_own_fba != fba || !state_is_current(persp, sprite)) {
        s_tmpl_ok = 0;                     /* a new decode, of what the target holds now */
        s_own_fba = fba;
        s_own_drawn = k_snap_rect_empty;
    }
    const SnapRect *drawn[2] = { &px, &s_own_drawn };
    for (int i = 0; i < 2; i++) {
        const int mips = ge_tex_mip_active(g);
        if (tex_level_meets_pixels(g->tex_addr, g->tex_bufw, g->tex_w, g->tex_h, mips ? NULL : s, drawn[i]))
            return GEGPU_FALLBACK_TEXTURE;
        for (uint32_t l = 0; mips && l < g->tex_max_level && l < 7u; l++)
            if (tex_level_meets_pixels(g->tex_mip_addr[l], g->tex_mip_bufw[l], 1 << g->tex_mip_wlog2[l],
                                       1 << g->tex_mip_hlog2[l], NULL, drawn[i]))
                return GEGPU_FALLBACK_TEXTURE;
    }
    snap_rect_union(&s_own_drawn, &px);
    return -1;
}

/* tex_own_forced for a triangle. u / rw and v / rw are monotone along every line where rw > 0, so over the
 * triangle's pixel centres they lie between their values at its vertices, and between those at the
 * corners of the box of those centres. */
static int tri_own_forced(const GeVtx *A, const GeVtx *B, const GeVtx *C, int persp) {
    if (!tex_decoded_over_own_fb()) return -1;
    const GeVtx *p[3] = { A, B, C };
    double x[3], y[3], q[3];
    TexelBox s = { HUGE_VAL, -HUGE_VAL, HUGE_VAL, -HUGE_VAL };
    for (int i = 0; i < 3; i++) {
        x[i] = ge_corner_snap(p[i]->x, p[i]->rw); y[i] = ge_corner_snap(p[i]->y, p[i]->rw);
        q[i] = p[i]->rw != 0.0f ? p[i]->rw : 1.0;
        s.u0 = fmin(s.u0, p[i]->u / q[i]); s.u1 = fmax(s.u1, p[i]->u / q[i]);
        s.v0 = fmin(s.v0, p[i]->v / q[i]); s.v1 = fmax(s.v1, p[i]->v / q[i]);
    }
    const double bx0 = fmin(x[0], fmin(x[1], x[2])), bx1 = fmax(x[0], fmax(x[1], x[2]));
    const double by0 = fmin(y[0], fmin(y[1], y[2])), by1 = fmax(y[0], fmax(y[1], y[2]));
    const double det = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);
    const double cx[2] = { ceil(bx0 - 0.5) + 0.5, floor(bx1 - 0.5) + 0.5 };
    const double cy[2] = { ceil(by0 - 0.5) + 0.5, floor(by1 - 0.5) + 0.5 };
    if (!(q[0] > 0.0 && q[1] > 0.0 && q[2] > 0.0)) {
        s = (TexelBox){ 1.0, 0.0, 1.0, 0.0 };              /* past the horizon: any texel */
    } else if (det != 0.0) {
        TexelBox c = { HUGE_VAL, -HUGE_VAL, HUGE_VAL, -HUGE_VAL };
        int k = 0;
        for (; k < 4; k++) {
            const double ex = cx[k & 1] - x[0], ey = cy[k >> 1] - y[0];
            const double w1 = (ex * (y[2] - y[0]) - (x[2] - x[0]) * ey) / det;
            const double w2 = ((x[1] - x[0]) * ey - ex * (y[1] - y[0])) / det;
            const double r = q[0] + w1 * (q[1] - q[0]) + w2 * (q[2] - q[0]);
            if (!(r > 0.0)) break;                         /* a corner past it: the vertices' range */
            const double u = (A->u + w1 * ((double)B->u - A->u) + w2 * ((double)C->u - A->u)) / r;
            const double v = (A->v + w1 * ((double)B->v - A->v) + w2 * ((double)C->v - A->v)) / r;
            c.u0 = fmin(c.u0, u); c.u1 = fmax(c.u1, u);
            c.v0 = fmin(c.v0, v); c.v1 = fmax(c.v1, v);
        }
        if (k == 4) {
            s.u0 = fmax(s.u0, c.u0); s.u1 = fmin(s.u1, c.u1);
            s.v0 = fmax(s.v0, c.v0); s.v1 = fmin(s.v1, c.v1);
        }
    }
    return tex_own_forced(persp, 0, (float)bx0, (float)by0, (float)bx1, (float)by1, &s);
}

/* The pixels [*first, *end) that a sprite covers on an axis (ge_sprite_span), and the coordinates `*c0` to `*c1`
 * that the first and the last of them sample at their centres, as ge.c's fill_sprite and hook_sprite do. */
static void sprite_sampled_axis(float a, float rwa, float b, float rwb, int persp, int columns, float ca, float cb,
                                int *first, int *end, double *c0, double *c1) {
    float lo, hi;
    ge_sprite_span(a, rwa, b, rwb, persp, columns, ca, cb, first, end, &lo, &hi);
    const double half = *end > *first ? ((double)hi - lo) / (*end - *first) * 0.5 : 0.0;
    *c0 = fmin(lo + half, hi - half);
    *c1 = fmax(lo + half, hi - half);
}

/* tex_own_forced for a sprite. */
static int sprite_own_forced(const GeVtx *a, const GeVtx *b, int persp) {
    if (!tex_decoded_over_own_fb()) return -1;
    const float qa = persp ? ge_vtx_corner_div(a) : 1.0f, qb = persp ? ge_vtx_corner_div(b) : 1.0f;
    int x0, x1, y0, y1;
    TexelBox s;
    if (ge_sprite_turned(a, b)) {   /* u runs down it and v across it (#5668) */
        sprite_sampled_axis(a->x, a->rw, b->x, b->rw, persp, 1, a->v / qa, b->v / qb, &x0, &x1, &s.v0, &s.v1);
        sprite_sampled_axis(a->y, a->rw, b->y, b->rw, persp, 0, a->u / qa, b->u / qb, &y0, &y1, &s.u0, &s.u1);
    } else {
        sprite_sampled_axis(a->x, a->rw, b->x, b->rw, persp, 1, a->u / qa, b->u / qb, &x0, &x1, &s.u0, &s.u1);
        sprite_sampled_axis(a->y, a->rw, b->y, b->rw, persp, 0, a->v / qa, b->v / qb, &y0, &y1, &s.v0, &s.v1);
    }
    return tex_own_forced(persp, 1, (float)x0, (float)y0, (float)x1, (float)y1, &s);
}

/* tex_own_forced for a point: one pixel, one texel. */
static int point_own_forced(const GeVtx *a, int persp) {
    if (!tex_decoded_over_own_fb()) return -1;
    float u = a->u, v = a->v;
    if (persp) ge_tex_divide(a->proj, a->proj ? a->rq : a->rw, s_ge->tex_w, s_ge->tex_h, &u, &v);
    const TexelBox s = { u, u, v, v };
    const float x = truncf(a->x), y = truncf(a->y);
    return tex_own_forced(persp, 1, x, y, x + 1.0f, y + 1.0f, &s);
}

/* The smart 2D filter (tex_scale.h): a textured draw the guest filters linearly, whose texels
 * map 1:1 onto guest pixels (nk_smart2d_*), samples nearest instead. At the PSP's resolution
 * both filters read the same texel at every pixel centre; at a higher render scale nearest
 * keeps each texel (or each texel of a scaled copy) sharp where linear blurs it. */
static int smart2d_candidate(const Batch *b) {
    const uint32_t flags = (uint32_t)b->pc.cfg[0] >> 8;
    return s_xs_smart2d && (flags & F_TEX) && !(flags & (F_NEAREST | F_LODFRAG | F_HOSTMIP | F_CLEAR));
}

static void smart2d_apply(Batch *b) {
    b->pc.cfg[0] = (int32_t)((uint32_t)b->pc.cfg[0] | ((uint32_t)F_NEAREST << 8));
    s_cnt_smart2d++;
}

/* A draw with a scaled copy bound that maps one texel to one pixel (the smart 2D test, whatever
 * the filter) binds the entry's unscaled set and drops the copy's factor (s_xs_onetoone_plain). */
static int xs_onetoone_candidate(const Batch *b) {
    return s_xs_onetoone_plain && b->dset_plain != VK_NULL_HANDLE;
}

static void xs_onetoone_plain(Batch *b) {
    b->dset = b->dset_plain;
    b->dset_plain = VK_NULL_HANDLE;
    b->pc.cfg[0] = (int32_t)((uint32_t)b->pc.cfg[0] & ~((uint32_t)7u << (F_TSCALE_SHIFT + 8)));
    s_cnt_xs_plain++;
}

/* Ace smooth motion's HUD mask (ace_hud.h): a through-mode draw's box on the target it draws
 * into, and whether it samples a render target (then it is a post effect, not HUD). Reads only. */
static int batch_samples_target(VkDescriptorSet set) {
    for (unsigned k = 0; k < TEX_FILTER_VARIANTS; k++)
        if (set == s_snap_set[k]) return 1;
    for (int i = 0; i < MAX_TGT; i++)
        if (s_tgts[i].used)
            for (unsigned k = 0; k < TEX_FILTER_VARIANTS; k++)
                if (set == s_tgts[i].set[k]) return 1;
    return 0;
}

static void ace_hud_draw(const Batch *b, float xa, float ya, float xb, float yb) {
    if (!(s_ge->vtype & (1u << 23)) || s_ge->clear || !s_cur) return;
    ace_hud_note((int)(s_cur - s_tgts), xa, ya, xb, yb, batch_samples_target(b->dset));
}

/* ---- widescreen Fill: wing canvases (#1881) ------------------------------------------------ */

static void wing_release(WingEnt *w) {
    if (!w->used) return;
    (void)cmd_drain(GEGPU_BOUNDARY_LIFETIME);
    if (s_snap_src == &w->t) s_snap_src = NULL;
    if (w->t.fb) vkDestroyFramebuffer(s_dev, w->t.fb, NULL);
    if (w->t.view) vkDestroyImageView(s_dev, w->t.view, NULL);
    if (w->t.img) vkDestroyImage(s_dev, w->t.img, NULL);
    if (w->t.mem) vkFreeMemory(s_dev, w->t.mem, NULL);
    if (w->dep.view) vkDestroyImageView(s_dev, w->dep.view, NULL);
    if (w->dep.img) vkDestroyImage(s_dev, w->dep.img, NULL);
    if (w->dep.mem) vkFreeMemory(s_dev, w->dep.mem, NULL);
    memset(w, 0, sizeof *w);
}

/* Black, alpha 0 and depth 0: what ge.c's software canvas holds after its own clear. */
static int wing_clear(WingEnt *w) {
    if (!cmd_begin()) return 0;
    to_layout(s_cmd, w->t.img, VK_IMAGE_ASPECT_COLOR_BIT, &w->t.layout,
              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkClearColorValue black = {{0.0f, 0.0f, 0.0f, 0.0f}};
    VkImageSubresourceRange crng = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    vkCmdClearColorImage(s_cmd, w->t.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &crng);
    to_layout(s_cmd, w->dep.img, VK_IMAGE_ASPECT_DEPTH_BIT, &w->dep.layout,
              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkClearDepthStencilValue zero = { 0.0f, 0u };
    VkImageSubresourceRange zrng = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 };
    vkCmdClearDepthStencilImage(s_cmd, w->dep.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &zrng);
    to_layout(s_cmd, w->dep.img, VK_IMAGE_ASPECT_DEPTH_BIT, &w->dep.layout,
              VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    return cmd_submit_wait(SR_PERF_GE_INIT);
}

static int wing_create(WingEnt *w, uint32_t fb) {
    memset(w, 0, sizeof *w);
    w->used = 1;
    w->fb = fb;
    w->t.used = 1;
    w->t.stride = FB_W;
    w->t.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    w->t.dep = &w->dep;
    w->dep.used = 1;
    w->dep.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (!make_image(SCL_W, SCL_H, VK_FORMAT_R8G8B8A8_UNORM,
                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                    &w->t.img, &w->t.mem) ||
        !make_view(w->t.img, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, &w->t.view) ||
        !make_image(SCL_W, SCL_H, s_depth_fmt,
                    VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                    &w->dep.img, &w->dep.mem) ||
        !make_view(w->dep.img, s_depth_fmt, VK_IMAGE_ASPECT_DEPTH_BIT, &w->dep.view))
        return 0;
    VkImageView views[2] = { w->t.view, w->dep.view };
    VkFramebufferCreateInfo fbc = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
    fbc.renderPass = s_rp; fbc.attachmentCount = 2; fbc.pAttachments = views;
    fbc.width = SCL_W; fbc.height = SCL_H; fbc.layers = 1;
    return vkCreateFramebuffer(s_dev, &fbc, NULL, &w->t.fb) == VK_SUCCESS;
}

/* The canvas of display framebuffer `fb`, made on first use and cleared whenever ge.c cleared
 * its own (ge_wide_epoch), so both renderers start a canvas from the same state. */
static WingEnt *wing_get(uint32_t fb) {
    const uint32_t epoch = ge_wide_epoch(fb);
    if (!epoch) return NULL;
    WingEnt *w = NULL;
    for (int i = 0; i < MAX_WING; i++)
        if (s_wings[i].used && s_wings[i].fb == fb) { w = &s_wings[i]; break; }
    if (!w) {
        for (int i = 0; i < MAX_WING && !w; i++) if (!s_wings[i].used) w = &s_wings[i];
        if (!w) {
            for (int i = 0; i < MAX_WING; i++)
                if (!w || s_wings[i].lru < w->lru) w = &s_wings[i];
            if (!submit_pending()) return NULL;   /* pending wing batches may name it */
            wing_release(w);
        }
        if (!wing_create(w, fb)) {
            static int reported = 0;
            if (!reported) {
                reported = 1;
                fprintf(stderr, "gegpu: no wing canvas for 0x%08x; Fill draws no wings there\n", fb);
            }
            wing_release(w);
            return NULL;
        }
    }
    if (w->epoch != epoch) {
        if (s_nwbatch && !submit_pending()) return NULL;
        if (!wing_clear(w)) return NULL;
        w->epoch = epoch;
    }
    w->lru = s_lru++;
    return w;
}

/* A wing primitive this backend did not draw: count it (gegpu_wide_counts has the totals)
 * and say once per cause that Fill is missing geometry there. */
static void wing_drop(int cause) {
    static unsigned reported = 0;
    s_cnt_wing_drop++;
    const unsigned bit = cause >= 0 ? 1u << (cause < 29 ? cause : 29) : cause == -1 ? 1u << 30 : 1u << 31;
    if (reported & bit) return;
    reported |= bit;
    if (cause >= 0)
        fprintf(stderr, "gegpu: Fill dropped a wing primitive: GE state drawn in software here (fallback "
                        "reason %d); that wing has no geometry from it\n", cause);
    else
        fprintf(stderr, "gegpu: Fill dropped a wing primitive: no %s; that wing has no geometry from it\n",
                cause == -1 ? "target" : "wing canvas");
}

/* The state of a wing primitive: the one its own draw used, with the canvas columns for the
 * scissor's and the scissor's rows. A state this backend would hand to the software
 * rasterizer, or a primitive it would (`forced`, a GEGPU_FALLBACK_* reason or -1), is dropped here
 * instead, with no flush or readback: the wings lack that draw. */
static int wing_state(int persp, int sprite, int forced, const TexPrim *prim, Batch *b) {
    const int reason = forced >= 0 ? forced : gpu_state_unsupported_reason();
    if (reason >= 0) { wing_drop(reason); return 0; }
    if (!state_get(persp, sprite, prim, b)) { wing_drop(-1); return 0; }
    if (!begin_target()) { wing_drop(-1); return 0; }
    if (!sprite) {
        static int nocull = -1;
        if (nocull < 0) nocull = getenv("SR_NOCULL") ? 1 : 0;
        if (nocull) b->key.cull = VK_CULL_MODE_NONE;
    }
    if (b->sw <= 0 || b->sh <= 0) { b->sw = 0; return 1; }   /* no scissor rows: nothing */
    b->sx = s_wing_x0;
    b->sw = s_wing_x1 - s_wing_x0 + 1;
    return 1;
}

/* ---- texels below a render target's rows (#3311) --------------------------------------------
 * The GE has no buffer height, so a texture that starts in a render target may declare rows past the
 * 272 (FB_H) the target's image holds: Dead or Alive Paradise reads a 512 x 512 texture at one 5551
 * frame buffer, whose rows 272 to 511 are the other's first. ge.c reads guest VRAM there; the image
 * bound directly clamps to its last row. Many titles declare 512 rows and read only the 272 they
 * drew, so each primitive is judged by the coordinates its pixel centres sample: one that stays on
 * the target's rows keeps the direct bind, and one that reads below them gets the texture put together
 * from the pictures there (span_texture), or, where they are no such pictures, decoded from guest VRAM
 * (at 1x) after the pixels and depth the GPU holds in the sampled rows are written back. */

/* Whether batch `b` binds a render target directly and texel rows `lo` to `hi` (the coordinates at a
 * primitive's first and last pixel centres) reach a row the target does not hold, once clamped or
 * repeated at the texture's height as ge.c does. Those rows go to [*r0, *r1). */
static int tex_reads_below(const Batch *b, double lo, double hi, int *r0, int *r1) {
    if (!b->tsrc && !b->tsnap) return 0;
    const int h = ge_tex_fetch_size(s_ge->tex_h), rows = (int)FB_H - (int)b->pc.texsize[3];
    if (h <= rows || !isfinite(lo) || !isfinite(hi) || !(lo <= hi)) return 0;
    double first = floor(lo), last = floor(hi);
    if (s_ge->tex_filter & 0x101u) {   /* the second tap, unless its weight truncates to 0 */
        first = floor(lo - 0.5);
        last = floor(hi - 0.5);
        if (hi - 0.5 - last >= 1.0 / 16.0) last += 1.0;
    }
    if ((s_ge->tex_wrap >> 8) & 1u) {
        *r0 = (int)fmin(fmax(first, 0.0), h - 1.0);
        *r1 = (int)fmin(fmax(last, 0.0), h - 1.0) + 1;
        return last >= (double)rows;
    }
    const double from = first - (double)h * floor(first / (double)h), to = from + (last - first);
    *r0 = to < (double)h ? (int)from : 0;  /* past the seam: every row */
    *r1 = to < (double)h ? (int)to + 1 : h;
    return to >= (double)rows;
}

/* The v coordinates a triangle's covered pixel centres can sample: v / rw is monotone along every
 * line where rw > 0, so it lies between its values at the vertices, and between those at the corners
 * of the box of pixel centres the triangle and the scissor allow. Empty (lo > hi) for no pixel. */
static void tri_v_range(const GeVtx *A, const GeVtx *B, const GeVtx *C, const Batch *b, double *lo, double *hi) {
    const GeVtx *p[3] = { A, B, C };
    double x[3], y[3], c0 = HUGE_VAL, c1 = -HUGE_VAL;
    double bx0 = HUGE_VAL, bx1 = -HUGE_VAL, by0 = HUGE_VAL, by1 = -HUGE_VAL;
    *lo = HUGE_VAL; *hi = -HUGE_VAL;
    for (int i = 0; i < 3; i++) {
        x[i] = ge_corner_snap(p[i]->x, p[i]->rw); y[i] = ge_corner_snap(p[i]->y, p[i]->rw);
        bx0 = fmin(bx0, x[i]); bx1 = fmax(bx1, x[i]);
        by0 = fmin(by0, y[i]); by1 = fmax(by1, y[i]);
        const double v = (double)p[i]->v / (p[i]->rw != 0.0f ? (double)p[i]->rw : 1.0);
        *lo = fmin(*lo, v); *hi = fmax(*hi, v);
    }
    const double det = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);
    bx0 = fmax(ceil(bx0 - 0.5), b->sx) + 0.5; bx1 = fmin(floor(bx1 - 0.5), b->sx + b->sw - 1) + 0.5;
    by0 = fmax(ceil(by0 - 0.5), b->sy) + 0.5; by1 = fmin(floor(by1 - 0.5), b->sy + b->sh - 1) + 0.5;
    if (det == 0.0 || bx0 > bx1 || by0 > by1) { *lo = 1.0; *hi = 0.0; return; }
    for (int k = 0; k < 4; k++) {
        const double ex = ((k & 1) ? bx1 : bx0) - x[0], ey = ((k & 2) ? by1 : by0) - y[0];
        const double w1 = (ex * (y[2] - y[0]) - (x[2] - x[0]) * ey) / det;
        const double w2 = ((x[1] - x[0]) * ey - ex * (y[1] - y[0])) / det;
        const double q = A->rw + w1 * ((double)B->rw - A->rw) + w2 * ((double)C->rw - A->rw);
        const double v = A->v + w1 * ((double)B->v - A->v) + w2 * ((double)C->v - A->v);
        if (!(q > 0.0)) return;   /* past the horizon: the vertices' range stands */
        c0 = fmin(c0, v / q); c1 = fmax(c1, v / q);
    }
    *lo = fmax(*lo, c0); *hi = fmin(*hi, c1);
}

static int line_tex_reads_own_fb(void);

/* Bind the texture, rows below the render target included, to `b`, the state of a primitive that reads
 * the rows [r0, r1) (tex_reads_below): the scissor and culling of `b` stay. The primitives of one PRIM
 * share the bind, as they share s_tri_state. Returns -1, or GEGPU_FALLBACK_TEXTURE when ge.c has to
 * draw the primitive: the texture overlaps the colour target or the depth buffer it writes, whose
 * bytes its own PRIM may change between two reads, or it runs past the end of VRAM. */
static int tex_bind_span(int persp, int sprite, int r0, int r1, Batch *b) {
    static struct {
        int valid, persp, sprite, r0, r1;   /* the texel rows the bound texture holds */
        uint32_t serial, flushgen;
        const Target *target;
        Batch batch;
    } last;
    const uint64_t t0 = vram_off(s_ge->tex_addr), t1 = t0 + tex_source_size();
    if (t1 > GEGPU_VRAM_BYTES || line_tex_reads_own_fb()) return GEGPU_FALLBACK_TEXTURE;
    if (s_ge->ztest_enable && !s_ge->zwrite_disable) {
        /* The GE stores a depth value inside the 16 KiB block of its linear address. */
        const uint64_t zs = s_ge->zbw ? s_ge->zbw : s_ge->fbw ? s_ge->fbw : 512u;
        const uint64_t z0 = vram_off(s_ge->zbp) & ~(uint64_t)0x3FFFu;
        const uint64_t z1 = (vram_off(s_ge->zbp) + zs * FB_H * 2u + 0x3FFFu) & ~(uint64_t)0x3FFFu;
        if (t0 < z1 && z0 < t1) return GEGPU_FALLBACK_TEXTURE;
    }
    const Batch was = *b;
    if (last.valid && last.persp == persp && last.sprite == sprite && s_cur && last.target == s_cur &&
        last.serial == ge_state_serial() && last.flushgen == s_flushgen && last.r0 <= r0 && last.r1 >= r1) {
        *b = last.batch;
    } else {
        last.valid = 0;
        s_tri_state.valid = 0;   /* a copy or a readback may move the target its batch samples to another layout */
        s_tex_span = 1;
        s_span_r0 = r0; s_span_r1 = r1;
        s_tmpl_ok = 0;
        /* No primitive: the texture is put together from the pictures row by row (span_owners) or decoded
         * whole, and in neither is a target's own image bound, which rtt_sync_shared_rows is for. */
        const int built = state_get(persp, sprite, NULL, b);
        s_tmpl_ok = 0;
        s_tex_span = 0;
        if (!built) { *b = was; return GEGPU_FALLBACK_TEXTURE; }
        if (!begin_target()) return GEGPU_FALLBACK_TEXTURE;
        last.valid = 1;
        last.r0 = s_span_r0; last.r1 = s_span_r1;
        last.persp = persp;
        last.sprite = sprite;
        last.serial = ge_state_serial();
        last.flushgen = s_flushgen;
        last.target = s_cur;
        last.batch = *b;
    }
    b->sx = was.sx; b->sy = was.sy; b->sw = was.sw; b->sh = was.sh;
    b->key.cull = was.key.cull;
    b->key.tnl = was.key.tnl;
    return -1;
}

/* tex_bind_span for a primitive whose pixel centres sample v from `lo` to `hi`, when it reads below
 * the target's rows. Returns the hook's result when the GPU does not draw it (ge.c does, or a wing
 * canvas drops it), else -1. */
static int tex_span_hook(int persp, int sprite, double lo, double hi, Batch *b) {
    int r0, r1;
    if (!tex_reads_below(b, lo, hi, &r0, &r1)) return -1;
    const int reason = tex_bind_span(persp, sprite, r0, r1, b);
    if (reason < 0) return -1;
    if (s_wing_dst) { wing_drop(reason); return 1; }
    s_tri_state.valid = 0;
    return fallback_hook_result(software_fallback_begin_counted(reason, -1, 1));
}

/* nk_smart2d_triangle on a screen-space triangle: its texels map one to one onto pixel centres. */
static int tri_onetoone(const GeVtx *A, const GeVtx *B, const GeVtx *C) {
    const float x[3] = { A->x, B->x, C->x }, y[3] = { A->y, B->y, C->y };
    const float u[3] = { A->u, B->u, C->u }, v[3] = { A->v, B->v, C->v };
    const float rw[3] = { A->proj ? A->rq : A->rw, B->proj ? B->rq : B->rw, C->proj ? C->rq : C->rw };
    return nk_smart2d_triangle(x, y, u, v, rw);
}

/* A projected texture coordinate (GeVtx.proj, texture map mode 1, #5673). psp.frag divides the
 * interpolated u and v by the interpolated v_rw at each pixel and reads v_rw nowhere else than for
 * the texture, so q over w in its place gives ge.c's per-pixel division: `in` is replaced by `out`
 * with rw = rq. Behind the projection, where q <= 0, ge.c takes the texture's last texel: a
 * triangle all behind it gets that coordinate at its vertices, and one that q = 0 crosses stays on
 * ge.c, as does a slope level of detail, which reads 1/w (tex_detail16) and not q/w. Returns the
 * GEGPU_FALLBACK_* reason of a triangle ge.c draws, or -1. */
static int tri_project(const GeVtx *in[3], GeVtx out[3]) {
    int front = 0, behind = 0, plain = 1;
    for (int i = 0; i < 3; i++) {
        if (in[i]->rq > 0.0f) front++;
        else behind++;
        plain = plain && in[i]->rq == in[i]->rw;
    }
    if (plain) return -1;
    if (front && behind) return GEGPU_FALLBACK_TEXTURE;
    if (ge_tex_mip_active(s_ge) && s_ge->tex_level_mode == 2u) return GEGPU_FALLBACK_TEXTURE;
    for (int i = 0; i < 3; i++) {
        out[i] = *in[i];
        out[i].proj = 0;
        /* A corner goes on the grid by its own 1/w (ge_corner_snap), which rw no longer holds below. */
        out[i].x = ge_corner_snap(in[i]->x, in[i]->rw);
        out[i].y = ge_corner_snap(in[i]->y, in[i]->rw);
        if (front) {
            out[i].rw = in[i]->rq;
        } else {
            ge_tex_divide(1, in[i]->rq, s_ge->tex_w, s_ge->tex_h, &out[i].u, &out[i].v);
            out[i].rw = 1.0f;
        }
        in[i] = &out[i];
    }
    return -1;
}

static int highlight_mask_partial(void) {
    if (!s_ge->mask_rgb || !s_ge->shade_gouraud || s_ge->clear) return 0;
    const NativeMask m = native_write_mask(s_ge);
    return write_mask_partial(s_ge, &m);
}

/* Flat attributes come from the first vertex. Inside the triangle the signed 15-bit values
 * plus 15 fractional bits fit in a word, so the shader can do the plane arithmetic modulo 2^32. */
static void tri_uvq(GpuVert *out, const GeVtx *a, const GeVtx *b, const GeVtx *c, int persp, int scaled) {
    out[2].plane[3] = 1u;   /* cut to sixteenths, even in through mode */
    if (s_scale != 1 && !(s_tvcpu && s_tscale == 1)) return;   /* only a picture at 1x reads the planes (texel_place) */
    const int use_planes = persp || (s_scale == 1 && !scaled && ge_picture_triangle(s_ge, a, b, c));
    if (!use_planes || !ge_uvq_measured(a, b, c, (float)s_ge->tex_w, (float)s_ge->tex_h)) return;
    const long long ax = (long long)(out[0].x * 16), ay = (long long)(out[0].y * 16);
    const long long bx = (long long)(out[1].x * 16), by = (long long)(out[1].y * 16);
    const long long cx = (long long)(out[2].x * 16), cy = (long long)(out[2].y * 16);
    const long long area = (bx - ax) * (cy - ay) - (cx - ax) * (by - ay);
    if (!area) return;
    const GeTriGrid grid = area > 0 ? ge_tri_grid(ax, ay, bx, by, cx, cy, area)
                                    : ge_tri_grid(ax, ay, cx, cy, bx, by, -area);
    const GeUvq p = area > 0 ? ge_uvq(&grid, a, b, c) : ge_uvq(&grid, a, c, b);
    const GePlane planes[] = { p.u, p.v, p.q };
    for (int i = 0; i < 3; i++) {
        out[i].plane[0] = (uint32_t)planes[i].at;
        out[i].plane[1] = (uint32_t)planes[i].dx;
        out[i].plane[2] = (uint32_t)planes[i].dy;
    }
    out[0].plane[3] = (uint32_t)-ilogb(p.su);
    out[1].plane[3] = (uint32_t)-ilogb(p.sv);
    out[2].plane[3] = 2u;
}

/* #6175. Only the sprite can move: another triangle can share any vertex.
 * Reach out to a matching edge on the far side of a gap. Never cut into the
 * sprite's 1x pixels (#5937), and require the edge to span the whole side,
 * from corner to corner. The 1x pixels can reach up to half a pixel past a
 * corner, and the added strip then does so with them. */
typedef struct {
    uint32_t first;
    float x[2], y[2];
} SpriteCorners;

static void sprite_join_axis(GpuVert *v, int x, float edge, float tip, float lo, float hi,
                             const float side[2], const float span[2]) {
    const int high = tip > edge;
    if (edge != side[high] || tip == edge || lo > span[0] || hi < span[1]) return;
    const float from = x ? v[0].x : v[0].y, to = x ? v[4].x : v[4].y;
    const float old = high ? to : from;
    if (high ? edge <= old : edge >= old) return;
    /* If a sprite starting at the tip could still own this pixel, leave
     * the strip alone. Its left edge gets an extra 1/16 (ge_sprite_columns). */
    if (high ? tip <= old + (x ? 0.5625f : 0.5f) : tip > old - 0.5f) return;
    /* Keep the texture slope, including on turned sprites. Vertex 1 is
     * across from 0, vertex 2 below it. The edge clamp still uses 1x. */
    const GpuVert *end = &v[x ? 1 : 2];
    const float t = (edge - old) / (to - from);
    const float du = (end->u - v->u) * t, dv = (end->v - v->v) * t;
    for (int i = 0; i < 6; i++) {
        float *p = x ? &v[i].x : &v[i].y;
        if (*p != old) continue;
        *p = edge;
        v[i].u += du;
        v[i].v += dv;
    }
}

static void sprite_join(const SpriteCorners *s, const GpuVert *tri) {
    GpuVert *v = &s_vcpu[s->first];
    for (int i = 0; i < 3; i++) {
        const GpuVert *a = &tri[i], *b = &tri[(i + 1) % 3], *c = &tri[(i + 2) % 3];
        if (a->x == b->x)
            sprite_join_axis(v, 1, a->x, c->x, fminf(a->y, b->y), fmaxf(a->y, b->y), s->x, s->y);
        if (a->y == b->y)
            sprite_join_axis(v, 0, a->y, c->y, fminf(a->x, b->x), fmaxf(a->x, b->x), s->y, s->x);
    }
}

/* A through-mode hook sees one primitive. Match a fractional sprite to
 * the consecutive triangles on either side in the same pending batch.
 * Each triangle is visited at most twice. A new batch starts a new run. */
static void sprite_neighbours(uint32_t first, const float *x, const float *y) {
    static uint32_t start, next, generation;
    static SpriteCorners sprite;
    if (!s_nbatch) return;
    const Batch *b = &s_batch[s_nbatch - 1];
    if (b->first + b->count != s_nverts || b->key.cull || b->mp) return;
    if (first != next || first == b->first || generation != s_flushgen) {
        generation = s_flushgen;
        start = first;
        sprite.first = UINT32_MAX;
    }
    next = s_nverts;
    if (x) {
        sprite = (SpriteCorners){ first, { x[0], x[1] }, { y[0], y[1] } };
        for (uint32_t i = start; i < first; i += 3) sprite_join(&sprite, &s_vcpu[i]);
        start = next;
    } else if (sprite.first != UINT32_MAX) {
        sprite_join(&sprite, &s_vcpu[first]);
    }
}

/* ---- light for every pixel (#6401, docs/ENHANCEMENT_CONTRACT.md 10.30) ------------------------- */

/* Whether the light can differ between this triangle's pixels from what blending its corners' gives. It can't on a flat
 * surface under lamps without a place: each corner has the same light. A corner behind the eye (ge.c tri_projectable)
 * leaves no place to work it out for, and one further away than light_word_ok's bound could overflow. */
static int tri_light_varies(const GePixelLight *p, const GeVtx *A, const GeVtx *B, const GeVtx *C, const float rw[3]) {
    const GeVtx *const v[3] = { A, B, C };
    for (int i = 0; i < 3; i++) {
        if (!(rw[i] > 0.0f)) return 0;
        for (int k = 0; k < 3; k++)
            if (!(fabsf(v[i]->light.pos[k]) < 0x1p40f)) return 0;
    }
    return p->placed || memcmp(A->light.nrm, B->light.nrm, sizeof A->light.nrm) != 0 ||
           memcmp(A->light.nrm, C->light.nrm, sizeof A->light.nrm) != 0;
}

/* The triangle whose vertices were just put: gives batch `b` the light for every pixel, if its draw has it. `rw` is the
 * corners' 1/w, as GeVtx.rw holds it before tri_project. A
 * triangle that needs none goes into such a batch too when one is open, marked to keep its corners' light, so that a
 * mesh of both kinds stays one batch. After ensure_room, which leaves room for both. */
static void tri_light(Batch *b, const GeVtx *A, const GeVtx *B, const GeVtx *C, const float rw[3]) {
    const GePixelLight *p = ge_pixel_light();
    if (!p) return;
    const int varies = tri_light_varies(p, A, B, C, rw);
    if (!varies) {
        const Batch *last = s_wing_dst ? (s_nwbatch ? &s_wbatch[s_nwbatch - 1] : NULL) : s_nbatch ? &s_batch[s_nbatch - 1] : NULL;
        if (!last || !last->key.light) return;
    }
    uint32_t set = LIGHT_NONE;
    if (varies) {
        if (!s_nlights || memcmp(&s_light_scpu[s_nlights - 1], p, sizeof *p) != 0) s_light_scpu[s_nlights++] = *p;
        set = s_nlights - 1;
        s_cnt_light_tris++;
    }
    b->key.light = 1;
    b->light_first = s_nlight;
    s_light_vcpu[s_nlight++] = (GpuLightVert){ A->light, set, rw[0] };
    s_light_vcpu[s_nlight++] = (GpuLightVert){ B->light, set, rw[1] };
    s_light_vcpu[s_nlight++] = (GpuLightVert){ C->light, set, rw[2] };
}

static int hook_tri(const GeVtx *A, const GeVtx *B, const GeVtx *C, int persp) {
    if (!s_ready) return 0;
    cpu_profile_hook_enter();
    { const GeVtx *vv[3] = { A, B, C };
      if (!hook_finite(vv, 3)) return cpu_profile_hook_leave(1); }
    const int projected = persp && C->proj;
    const float rw[3] = { A->rw, B->rw, C->rw };   /* tri_project below puts q in its place */
    int proj_reason = -1;
    GeVtx proj[3];
    if (__builtin_expect(C->proj, 0) && persp && s_ge->tex_enable && !s_ge->clear && s_ge->tex_addr) {
        const GeVtx *in[3] = { A, B, C };
        proj_reason = tri_project(in, proj);
        A = in[0]; B = in[1]; C = in[2];
    }
    Batch b;
    const TexPrim prim = { { A, B, C }, 3, persp };
    /* Under the color test the verdict depends on this triangle's vertex colours (and on where the
     * last primitive went: color_test_soft), so the cached state serves only a triangle the test
     * can take on the GPU. A wing primitive is dropped rather than handed to ge.c (wing_state), so
     * it is judged by exactness alone. */
    const int ctest_on = __builtin_expect(s_ge->color_test_enable != 0, 0);
    const int vary = ctest_on && tri_colours_vary(A, B, C);
    const int fog_varies = ctest_on && persp && (A->fog != C->fog || B->fog != C->fog);
    const int rw_varies = ctest_on && persp && (A->rw != C->rw || B->rw != C->rw);
    const int ctest_cause = !ctest_on ? -1 : s_wing_dst ? color_test_colour_inexact(vary, fog_varies, rw_varies)
                                                        : color_test_soft(vary, fog_varies, rw_varies);
    const int soft_ctest = ctest_cause >= 0;
    int own = -1, spill = FB_W;
    if (!soft_ctest && proj_reason < 0 && !s_wing_dst) {
        const int varying = A->highlight != C->highlight || B->highlight != C->highlight;
        spill = s_tri_state.valid && s_tri_state.serial == ge_state_serial() ? s_tri_state.spill : spill_column();
        if (spill < FB_W && tri_spills(A, B, C, spill)) own = GEGPU_FALLBACK_WIDE_STRIDE;
        else own = varying && highlight_mask_partial() ? GEGPU_FALLBACK_WRITE_MASK : tri_own_forced(A, B, C, persp);
    }
    if (__builtin_expect(s_wing_dst != NULL, 0)) {
        if (!wing_state(persp, 0, soft_ctest ? GEGPU_FALLBACK_COLOR_TEST : proj_reason, &prim, &b)) return cpu_profile_hook_leave(1);
    } else if (!soft_ctest && proj_reason < 0 && own < 0 && s_tri_state.valid && s_tri_state.persp == persp && s_cur &&
        s_tri_state.target == s_cur && s_tri_state.serial == ge_state_serial() &&
        s_tri_state.flushgen == s_flushgen && !rtt_stale(&s_tri_state.batch, &prim)) {
        b = s_tri_state.batch;
    } else {
        s_tri_state.valid = 0;
        const int fb = fallback_hook_result(software_fallback_begin_ctest(ctest_cause, proj_reason >= 0 ? proj_reason : own));
        if (fb >= 0) return cpu_profile_hook_leave(fb);
        static int nocull = -1;
        if (nocull < 0) nocull = getenv("SR_NOCULL") ? 1 : 0;
        if (!state_get(persp, 0, &prim, &b)) return cpu_profile_hook_leave(target_failed_fallback());
        if (nocull) b.key.cull = VK_CULL_MODE_NONE;
        if (!begin_target()) return cpu_profile_hook_leave(target_failed_fallback());
        s_tri_state.valid = 1;
        s_tri_state.persp = persp;
        s_tri_state.serial = ge_state_serial();
        s_tri_state.flushgen = s_flushgen;
        s_tri_state.target = s_cur;
        s_tri_state.batch = b;
        s_tri_state.spill = spill;
    }
    if (b.tsrc || b.tsnap) {   /* a render target bound directly */
        double lo, hi;
        tri_v_range(A, B, C, &b, &lo, &hi);
        const int spanned = tex_span_hook(persp, 0, lo, hi, &b);
        if (spanned >= 0) return cpu_profile_hook_leave(spanned);
    }
    /* After a rebind above, which starts from the state's own filter. */
    if (ctest_on && ctest_filter_mixed()) ctest_filter_pick(&b, tri_minified(A, B, C, persp));
    const TexEnt *movie = movie_draw_samples(&b);   /* before smart 2D or a 1:1 draw rebinds the set */
    int onetoone = -1;   /* tri_onetoone's verdict, taken once: unknown until a candidate needs it */
    if (hm_level0_candidate(&b)) {
        onetoone = tri_onetoone(A, B, C);
        if (onetoone) hm_level0_apply(&b);
    }
    const int s2d = smart2d_candidate(&b), xs1 = xs_onetoone_candidate(&b);   /* after hm_level0_apply */
    if (s2d || xs1) {
        if (onetoone < 0) onetoone = tri_onetoone(A, B, C);
        if (onetoone) {
            if (s2d) smart2d_apply(&b);
            if (xs1) xs_onetoone_plain(&b);
        }
    }
    ensure_room(3);
    uint64_t vertex_started = cpu_profile_now();
    uint32_t first = s_nverts;
    /* Flat shading takes the last vertex, including in clear mode (#3249). */
    int flat = !s_ge->shade_gouraud;
    const GeVtx *ca = flat ? C : A;
    const GeVtx *cb = flat ? C : B;
    const int lod_box = (((uint32_t)b.pc.cfg[0] >> 8) & F_LODFRAG) != 0;
    if (uv_edge_applies(persp)) tri_uv_edge_box(A, B, C);
    if (lod_box) tri_lod_box(A, B, C, persp, b.sx);
    put_vert(A->x, A->y, A->z, A->rw, A->u, A->v, A->fog, ca->r, ca->g, ca->b, ca->a, ca->highlight);
    put_vert(B->x, B->y, B->z, B->rw, B->u, B->v, B->fog, cb->r, cb->g, cb->b, cb->a, cb->highlight);
    put_vert(C->x, C->y, C->z, C->rw, C->u, C->v, C->fog, C->r, C->g, C->b, C->a, C->highlight);
    memcpy(s_uv_box, k_uv_box_free, sizeof s_uv_box);
    if (s_tvcpu && uv_edge_applies_at(s_tscale, persp)) {   /* the twin's range, above 1x */
        tri_uv_edge_box(A, B, C);
        if (lod_box) tri_lod_box(A, B, C, persp, b.sx);
        for (uint32_t i = first; i < first + 3u; i++) memcpy(s_tvcpu[i].box, s_uv_box, sizeof s_uv_box);
        memcpy(s_uv_box, k_uv_box_free, sizeof s_uv_box);
    }
    if (!projected && (((uint32_t)b.pc.cfg[0] >> 8) & F_TEX)) {
        const int scaled = ((uint32_t)b.pc.cfg[0] >> (8 + F_TSCALE_SHIFT)) & 7u;
        tri_uvq(&s_vcpu[first], A, B, C, persp, scaled);
        if (s_tvcpu)
            for (uint32_t i = first; i < first + 3u; i++)
                memcpy(s_tvcpu[i].plane, s_vcpu[i].plane, sizeof s_vcpu[i].plane);
    }
    if (__builtin_expect(s_light != 0, 0)) tri_light(&b, A, B, C, rw);
    cpu_profile_vertex_done(vertex_started, 3);
    append(&b, first, 3);
    if (s_scale > 1 && !s_wing_dst && !persp && A->rw == 1 && B->rw == 1 && C->rw == 1)
        sprite_neighbours(first, NULL, NULL);
    if (!s_wing_dst) {   /* a wing canvas draw is not the target's: no count, no HUD box */
        movie_note_write(s_cur, movie, 1, fminf(A->x, fminf(B->x, C->x)), fminf(A->y, fminf(B->y, C->y)),
                         fmaxf(A->x, fmaxf(B->x, C->x)), fmaxf(A->y, fmaxf(B->y, C->y)));
        s_cnt_tri++;
        if (g_ace_hud_on)
            ace_hud_draw(&b, fminf(A->x, fminf(B->x, C->x)), fminf(A->y, fminf(B->y, C->y)),
                         fmaxf(A->x, fmaxf(B->x, C->x)), fmaxf(A->y, fmaxf(B->y, C->y)));
    }
    return cpu_profile_hook_leave(1);
}

/* GPU transform and lighting (#318). The arenas exist only once a PRIM has arrived: the
 * route is opt-in, and a default run allocates nothing for it. */
static int tnl_alloc(void) {
    s_tnl_vcpu = (GeTnlVtx *)malloc((size_t)MAX_TNL_VERTS * sizeof(GeTnlVtx));
    s_tnl_pcpu = (GeTnlParams *)malloc((size_t)MAX_TNL_PARAMS * sizeof(GeTnlParams));
    s_tnl_box = (TnlBox *)malloc((size_t)MAX_TNL_PARAMS * sizeof(TnlBox));
    if (!s_tnl_vcpu || !s_tnl_pcpu || !s_tnl_box) return 0;
    for (int i = 0; i < SUBMIT_FRAMES; i++) {
        SubmitSlot *slot = &s_submit[i];
        if (!make_buffer((VkDeviceSize)TNL_ARENA_VERTS * sizeof(GeTnlVtx),
                         VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &slot->tbuf, &slot->tbuf_mem,
                         (void **)&slot->tmap)) return 0;
        if (!make_buffer((VkDeviceSize)TNL_ARENA_PARAMS * sizeof(GeTnlParams),
                         VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, &slot->pbuf, &slot->pbuf_mem,
                         (void **)&slot->pmap)) return 0;
        VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
        dai.descriptorPool = s_tnl_dpool; dai.descriptorSetCount = 1; dai.pSetLayouts = &s_tnl_dlayout;
        if (vkAllocateDescriptorSets(s_dev, &dai, &slot->tset) != VK_SUCCESS) return 0;
        VkDescriptorBufferInfo bi = { slot->pbuf, 0, VK_WHOLE_SIZE };
        VkWriteDescriptorSet w = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
        w.dstSet = slot->tset; w.dstBinding = 0; w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; w.pBufferInfo = &bi;
        vkUpdateDescriptorSets(s_dev, 1, &w, 0, NULL);
    }
    s_tnl_ready = 1;
    return 1;
}

/* What light for every pixel needs (#6401). 0: the GPU or the host could not make it, and light_release drops the
 * rest; the corners' light, which ge.c always works out, is drawn then. */
static int light_init(void) {
    VkShaderModuleCreateInfo smc = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    smc.codeSize = sizeof(k_light_vert_spv); smc.pCode = k_light_vert_spv;
    if (vkCreateShaderModule(s_dev, &smc, NULL, &s_vs_light) != VK_SUCCESS) return 0;
    smc.codeSize = sizeof(k_light_frag_spv); smc.pCode = k_light_frag_spv;
    if (vkCreateShaderModule(s_dev, &smc, NULL, &s_fs_light) != VK_SUCCESS) return 0;
    s_light_vcpu = (GpuLightVert *)malloc((size_t)MAX_LIGHT_VERTS * sizeof(GpuLightVert));
    s_light_scpu = (GePixelLight *)malloc((size_t)MAX_LIGHT_SETS * sizeof(GePixelLight));
    if (!s_light_vcpu || !s_light_scpu) return 0;
    VkDescriptorPoolSize dps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, SUBMIT_FRAMES };
    VkDescriptorPoolCreateInfo dpc = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    dpc.maxSets = SUBMIT_FRAMES; dpc.poolSizeCount = 1; dpc.pPoolSizes = &dps;
    if (vkCreateDescriptorPool(s_dev, &dpc, NULL, &s_light_dpool) != VK_SUCCESS) return 0;
    for (int i = 0; i < SUBMIT_FRAMES; i++) {
        SubmitSlot *slot = &s_submit[i];
        if (!make_buffer((VkDeviceSize)LIGHT_ARENA_VERTS * sizeof(GpuLightVert), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                         &slot->lbuf, &slot->lbuf_mem, (void **)&slot->lmap) ||
            !make_buffer((VkDeviceSize)LIGHT_ARENA_SETS * sizeof(GePixelLight), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                         &slot->lsbuf, &slot->lsbuf_mem, (void **)&slot->lsmap)) return 0;
        VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
        dai.descriptorPool = s_light_dpool; dai.descriptorSetCount = 1; dai.pSetLayouts = &s_tnl_dlayout;
        if (vkAllocateDescriptorSets(s_dev, &dai, &slot->lset) != VK_SUCCESS) return 0;
        VkDescriptorBufferInfo bi = { slot->lsbuf, 0, VK_WHOLE_SIZE };
        VkWriteDescriptorSet w = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
        w.dstSet = slot->lset; w.dstBinding = 0; w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; w.pBufferInfo = &bi;
        vkUpdateDescriptorSets(s_dev, 1, &w, 0, NULL);
    }
    return 1;
}

/* Shutdown, with the device idle, or a light_init that failed. */
static void light_release(void) {
    ge_pixel_light_enable(0);
    s_light = 0;
    for (int i = 0; i < SUBMIT_FRAMES; i++) {
        SubmitSlot *slot = &s_submit[i];
        if (slot->lmap) vkUnmapMemory(s_dev, slot->lbuf_mem);
        if (slot->lbuf) vkDestroyBuffer(s_dev, slot->lbuf, NULL);
        if (slot->lbuf_mem) vkFreeMemory(s_dev, slot->lbuf_mem, NULL);
        if (slot->lsmap) vkUnmapMemory(s_dev, slot->lsbuf_mem);
        if (slot->lsbuf) vkDestroyBuffer(s_dev, slot->lsbuf, NULL);
        if (slot->lsbuf_mem) vkFreeMemory(s_dev, slot->lsbuf_mem, NULL);
        slot->lmap = NULL; slot->lbuf = VK_NULL_HANDLE; slot->lbuf_mem = VK_NULL_HANDLE;
        slot->lsmap = NULL; slot->lsbuf = VK_NULL_HANDLE; slot->lsbuf_mem = VK_NULL_HANDLE;
        slot->lset = VK_NULL_HANDLE;   /* freed with its pool */
        slot->lused = slot->lsused = 0;
    }
    if (s_light_dpool) vkDestroyDescriptorPool(s_dev, s_light_dpool, NULL);
    if (s_vs_light) vkDestroyShaderModule(s_dev, s_vs_light, NULL);
    if (s_fs_light) vkDestroyShaderModule(s_dev, s_fs_light, NULL);
    s_light_dpool = VK_NULL_HANDLE; s_vs_light = s_fs_light = VK_NULL_HANDLE;
    free(s_light_vcpu); free(s_light_scpu);
    s_light_vcpu = NULL; s_light_scpu = NULL;
    s_nlight = s_nlights = 0;
}

/* Does hook_tnl_prim decline a GPU T&L primitive of `ntri` triangles in state `b`, for the target
 * begin_target made current? A T&L primitive is one append, and append splits only between appends:
 * where the state reads its own writes (stencil_reads_own_writes), each triangle would read the
 * destination from before the primitive, not what an earlier triangle of it stored (#3297). Only
 * the interlock orders the triangles inside one batch (interlock_orders), and not in a depth-blind
 * pair, whose colour batch draws every triangle before the stencil batch writes, nor in a set of
 * stencil passes, which splits every pair of primitives that meet. Declined, ge.c's T&L sends each
 * triangle to hook_tri, which splits them. */
static int tnl_prim_declined(const Batch *b, uint32_t ntri) {
    if (ntri <= 1u) return 0;
    return stencil_passes(b) ||
           (stencil_reads_own_writes(b) && (stencil_depth_blind(b) || !interlock_orders(b)));
}

/* ge.c proved the PRIM's triangles reach the rasterizer from psp_tnl.vert with the bits its
 * own T&L and hook_tri would give them; the fragment state and batching are hook_tri's. */
static int hook_tnl_prim(const GeTnlPrim *p) {
    if (!s_ready) return 0;
    const int spill = spill_column();
    if (spill < FB_W && p->box[2] > spill) return 0;   /* let hook_tri check each projected triangle */
    if (!s_vs_tnl) {
        static int device_reported;
        if (!device_reported) {
            device_reported = 1;
            fprintf(stderr, "gegpu: SR_GPU_TNL: this device does not keep fp32 subnormals in shaders "
                            "(shaderDenormPreserveFloat32), which GPU T&L needs to match ge.c bit for "
                            "bit; ge.c keeps T&L (#318)\n");
        }
        return 0;
    }
    /* Let hook_tri see which triangles interpolate different highlights. */
    if (p->params->separate && highlight_mask_partial()) return 0;
    /* At 1x a textured triangle takes ge.c's whole-number planes, made from its three corners (tri_uvq). A vertex stage
     * sees one corner at a time. */
    if (s_scale == 1 && s_ge->tex_enable) return 0;
    const uint32_t nv = p->ntri * 3u;
    if (!nv || nv > MAX_TNL_VERTS) return 0;
    if (!s_tnl_ready && !tnl_alloc()) {
        static int alloc_reported;
        if (!alloc_reported) {
            alloc_reported = 1;
            fprintf(stderr, "gegpu: GPU T&L arenas could not be allocated; ge.c keeps T&L\n");
        }
        return 0;
    }
    cpu_profile_hook_enter();
    if (tex_decoded_over_own_fb()) return cpu_profile_hook_leave(0);   /* judged by the triangle (hook_tri) */
    const int ctest_cause = color_test_soft(1, 1, 1);
    const int fb = fallback_hook_result(software_fallback_begin_counted(
        ctest_cause >= 0 ? GEGPU_FALLBACK_COLOR_TEST : -1, ctest_cause, 0));
    if (fb >= 0) return cpu_profile_hook_leave(fb);
    static int nocull = -1;
    if (nocull < 0) nocull = getenv("SR_NOCULL") ? 1 : 0;
    Batch b;
    if (!state_get(1, 0, NULL, &b)) return cpu_profile_hook_leave(0);
    if (nocull) b.key.cull = VK_CULL_MODE_NONE;
    b.key.tnl = 1;
    /* A level of detail picked per fragment needs its triangle's three positions (tri_lod_box),
     * which psp_tnl.vert, one vertex at a time, does not have: ge.c's T&L sends each to hook_tri. The
     * constant mode needs none. */
    if ((((uint32_t)b.pc.cfg[0] >> 8) & F_LODFRAG) && !((uint32_t)b.pc.cfg[1] >> 24 & LODCFG_CONSTANT))
        return cpu_profile_hook_leave(0);
    /* A render target bound directly whose texture has rows below it: ge.c's T&L sends each triangle
     * to hook_tri, which knows the rows it reads (tex_reads_below). */
    if ((b.tsrc || b.tsnap) && ge_tex_fetch_size(s_ge->tex_h) > (int)FB_H - (int)b.pc.texsize[3])
        return cpu_profile_hook_leave(0);
    /* Without a target, decline: ge.c's own T&L then reaches hook_tri, which decides the
     * draw exactly as it does when GPU T&L is off. */
    if (!begin_target()) return cpu_profile_hook_leave(0);
    if (tnl_prim_declined(&b, p->ntri)) return cpu_profile_hook_leave(0);
    /* Room for the batches one append adds: three for a set of stencil passes. */
    if (s_ntnl + nv > MAX_TNL_VERTS || s_ntnlp >= MAX_TNL_PARAMS || s_nbatch >= MAX_BATCH - 2)
        submit_pending();
    const uint32_t pi = s_ntnlp++;
    s_tnl_pcpu[pi] = *p->params;
    const uint32_t first = s_ntnl;
    for (uint32_t k = 0; k < nv; k++) {
        GeTnlVtx *o = &s_tnl_vcpu[s_ntnl++];
        *o = p->refs[p->tri[k]];
        o->param = pi;
    }
    s_tnl_box[pi] = (TnlBox){ first, s_ntnl, p->box[0], p->box[1], p->box[2], p->box[3] };
    append(&b, first, nv);
    movie_note_write(s_cur, 0, 1, p->box[0], p->box[1], p->box[2], p->box[3]);   /* #2111 */
    s_cnt_tnl_prims++;
    s_cnt_tnl_tris += p->ntri;
    return cpu_profile_hook_leave(1);
}

static float line_clamp01(float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; }

/* One axis of a nearest-filtered sprite above 1x, from coordinate *a at its first pixel edge to
 * *b at its last, over `span` pixels. At one texel per pixel, either direction, the PSP samples
 * texel T = floor(a + 0.5 * w) at the first pixel's centre and T + k * w at pixel k
 * (PSP-GE-SAMPLE-001). Moving the origin to T + 0.5 - 0.5 * w puts every device sample of
 * pixel k inside that texel, so each guest pixel shows its PSP texel as a whole block and the
 * readback (the top-left device sample) returns it. An origin already on a texel edge does not
 * move. Any other mapping keeps its coordinates: its device samples fall where they are.
 * A transform-mode corner lies on the sixteenth the PSP cuts it to (ge_corner_axis), so with a w other than 1 the sprite can be
 * an eighth of a pixel wider or narrower than its texels. It counts as one texel per pixel when its last pixel shows it too. */
static void sprite_nearest_axis(float *a, float *b, float span) {
    const float w = (*b - *a) / span, one = w < 0.0f ? -1.0f : 1.0f, texel = floorf(*a + 0.5f * w);
    if (fabsf(w - one) * span <= 0.125f && floorf(*b - 0.5f * w) == texel + one * (span - 1.0f)) {
        *a = w < 0.0f ? texel + 1.0f : texel;
        *b = *a + one * span;
        return;
    }
    if (fabsf(fabsf(w) - 1.0f) > 1.0f / 1024.0f) return;
    const float origin = floorf(*a + 0.5f * w) + 0.5f - 0.5f * w;
    *b = origin + (*b - *a);
    *a = origin;
}

/* One corner of hook_sprite's quad: `across` and `down` are the coordinates at its column and row,
 * v and u on a turned sprite (ge_sprite_turned) and u and v on any other. */
static void put_sprite_vert(float x, float y, float z, float across, float down, int turned, float fog,
                            int r, int g, int b, int a, uint32_t highlight) {
    put_vert(x, y, z, 1.0f, turned ? down : across, turned ? across : down, fog, r, g, b, a, highlight);
}

/* The extra column's centre is on the quad's edge. Keep the original slope. */
static void sprite_left(const GeSprite *s, float *x, float *u) {
    const float centre = (float)s->x.first + 0.5f;
    if (s->x.end > s->x.first && *x > centre) {
        *u -= (s->x.to - *u) * (*x - centre) / (s->x.hi - *x);
        *x = centre;
    }
}

/* A sprite has no triangle planes. Use the same slots for its two steps at 1x.
 * put_vert leaves the denominator zero on the ordinary path. */
static void sprite_planes(GpuVert *out, const GeSprite *s, int persp) {
    GeSpriteStep step[2];
    if (!ge_sprite_steps(s_ge, s, persp, step)) return;
    for (int i = 0; i < 2; i++) {
        uint32_t *plane = out[i].plane;
        plane[0] = (uint32_t)step[i].first;
        plane[1] = (uint32_t)step[i].delta;
        plane[2] = (uint32_t)(i ? s->y.first : s->x.first);
        plane[3] = (uint32_t)step[i].span;
    }
    out[2].plane[0] = (uint32_t)s->turned;
    out[2].plane[1] = (uint32_t)step[0].unit;
}

static int hook_sprite(const GeVtx *p0, const GeVtx *p1, int persp) {
    if (!s_ready) return 0;
    cpu_profile_hook_enter();
    { const GeVtx *vv[2] = { p0, p1 };
      if (!hook_finite(vv, 2)) return cpu_profile_hook_leave(1); }
    Batch b;
    const TexPrim prim = { { p0, p1, NULL }, 2, persp };
    const GeSprite s = ge_sprite_prepare(p0, p1, persp);
    const int turned = s.turned, ixa = s.x.first, ixb = s.x.end, iya = s.y.first, iyb = s.y.end;
    const float ul = s.x.left, ur = s.x.right, vt = s.y.left, vbm = s.y.right;
    if (__builtin_expect(s_wing_dst != NULL, 0)) {
        if (!wing_state(persp, 1, color_test_colour_inexact(0, 0, 0) >= 0 ? GEGPU_FALLBACK_COLOR_TEST : -1, &prim, &b)) return cpu_profile_hook_leave(1);
    } else {
        const int ctest_cause = color_test_soft(0, 0, 0);
        const int first = spill_column();
        int own = -1;
        if (first < FB_W && ixb > first && ixb > ixa && iyb > iya && iyb > s_ge->scis_y1 &&
            spill_pixel(ixa > first ? ixa : first, iya > s_ge->scis_y1 ? iya : s_ge->scis_y1, first))
            own = GEGPU_FALLBACK_WIDE_STRIDE;
        else if (ctest_cause < 0) own = sprite_own_forced(prim.v[0], prim.v[1], persp);
        const int fb = fallback_hook_result(software_fallback_begin_ctest(ctest_cause, own));
        if (fb >= 0) return cpu_profile_hook_leave(fb);
        if (!state_get(persp, 1, &prim, &b)) return cpu_profile_hook_leave(target_failed_fallback());
        if (!begin_target()) return cpu_profile_hook_leave(target_failed_fallback());
    }
    const float xa = (float)ixa, xb = (float)ixb, ya = (float)iya, yb = (float)iyb;
    float qx[2] = { s.x.lo, s.x.hi }, qu[2] = { s.x.from, s.x.to };
    const float qy[2] = { s.y.lo, s.y.hi }, qv[2] = { s.y.from, s.y.to };
    sprite_left(&s, &qx[0], &qu[0]);
    const int frac = !(persp && s.grid) &&
                     (qx[0] != xa || qx[1] != xb || qy[0] != ya || qy[1] != yb);
    if (xb <= xa || yb <= ya) return cpu_profile_hook_leave(1);   /* no pixel centre inside: nothing drawn */
    const int corners = frac && s_scale == 1;                     /* the quad lies on the snapped corners */
    const float sx0 = corners ? qx[0] : xa, sx1 = corners ? qx[1] : xb;
    const float sy0 = corners ? qy[0] : ya, sy1 = corners ? qy[1] : yb;

    /* The coordinate is linear across the rectangle, from the u of the vertex on the left
     * edge to the u of the one on the right (likewise v), and the PSP samples it at each
     * pixel's centre (PSP-GE-SAMPLE-001), which is where Vulkan samples a fragment at 1x.
     * Above 1x each device pixel samples at its own centre, as a triangle's do (sprite-scaled).
     * Shifting the endpoints so that readback's top-left device sample saw the guest
     * pixel-centre value moved every other device sample too: by 0.375 of a texel at 4x,
     * which split each texel's block and read the neighbouring atlas texels at a sprite's far
     * edges. A nearest-filtered 1:1 axis instead shows the PSP's own texel in every device
     * pixel (sprite_nearest_axis), so its readback stays exact whatever its origin. */
    if (b.tsrc || b.tsnap) {   /* a render target bound directly: the texture's rows it samples, */
        const float c0 = turned ? ul : vt, c1 = turned ? ur : vbm;      /* across a turned sprite */
        const double from = turned ? xa : ya, to = turned ? xb : yb;
        const double s0 = turned ? b.sx : b.sy, s1 = s0 + (turned ? b.sw : b.sh);
        const double dv = ((double)c1 - c0) / (to - from);
        const double r0 = fmax(from, s0) + 0.5 - from, r1 = fmin(to, s1) - 0.5 - from;
        const double va0 = c0 + r0 * dv, va1 = c0 + r1 * dv;
        const int spanned = r0 > r1 ? -1 : tex_span_hook(persp, 1, fmin(va0, va1), fmax(va0, va1), &b);
        if (spanned >= 0) return cpu_profile_hook_leave(spanned);
    }
    if (ctest_filter_mixed()) {       /* ge.c fill_sprite's texel step, squared */
        const float u_dir = (ur - ul) / (xb - xa), v_dir = (vbm - vt) / (yb - ya);
        ctest_filter_pick(&b, fmaxf(u_dir * u_dir, v_dir * v_dir) > 1.0f);
    }
    const TexEnt *movie = movie_draw_samples(&b);   /* before smart 2D, a 1:1 draw or a glyph rebinds the set */
    if (hm_level0_candidate(&b) &&
        (nk_smart2d_sprite(xa, ya, xb, yb, ul, vt, ur, vbm) ||
         (fabsf(ur - ul) <= fabsf(xb - xa) && fabsf(vbm - vt) <= fabsf(yb - ya))))
        hm_level0_apply(&b);
    {
        const int s2d = smart2d_candidate(&b), xs1 = xs_onetoone_candidate(&b);
        if ((s2d || xs1) && nk_smart2d_sprite(xa, ya, xb, yb, ul, vt, ur, vbm)) {
            if (s2d) smart2d_apply(&b);
            if (xs1) xs_onetoone_plain(&b);
        }
    }
    /* Sharp game text (glyph_recon.h): a sprite that maps one texel to one pixel over a page of
     * anti-aliased coverage draws from the rebuilt glyph image when its tile is ready. A
     * color-test draw keeps the guest's texels, which the test keys on (tex_bind_set). */
    int glyph_bound = 0;
    if (s_glyphs && !color_test_active(s_ge) && (((uint32_t)b.pc.cfg[0] >> 8) & F_TEX) && !b.tsrc && !b.tsnap && s_tex_cur &&
        b.dset == s_tex_cur->set && !(((uint32_t)b.pc.cfg[0] >> 8) & (F_LODFRAG | F_CLEAR)) &&
        nk_smart2d_sprite(xa, ya, xb, yb, ul, vt, ur, vbm))
        glyph_bound = turned ? glyph_apply(&b, s_tex_cur, vt, vbm, ul, ur)
                             : glyph_apply(&b, s_tex_cur, ul, ur, vt, vbm);
    float ua = ul, ub = ur, va = vt, vb = vbm;
    const int nearest = s_ge->tex_enable && !s_ge->clear && !(s_ge->tex_filter & 0x100u);   /* nearest mag */
    if (nearest && s_scale > 1) {
        sprite_nearest_axis(&ua, &ub, xb - xa);
        sprite_nearest_axis(&va, &vb, yb - ya);
    }

    /* pspautotests gpu/depth/precision: a sprite compares the whole part
     * of its depth. D16 would round a half up. Keep the optional full depth. */
    float z = s_depth32 ? p1->z : truncf(p1->z), fog = p1->fog;
    /* One factor for the whole sprite: under the color test, the middle of its 1/256 step, which
     * psp.frag truncates back whatever the interpolation adds (as a line's pixels carry it). */
    if (persp && s_ge->fog_enable && color_test_active(s_ge))
        fog = ((float)(int)(line_clamp01(fog) * 256.0f) + 0.5f) / 256.0f;
    int r = p1->r, g = p1->g, bb_ = p1->b, a = p1->a;

    ensure_room(6);
    uint64_t vertex_started = cpu_profile_now();
    uint32_t first = s_nverts;
    /* A rebuilt glyph tile holds only its own rectangle, so no neighbouring cell can reach an edge sample and
     * the range (uv_edge_axis) is not needed: every device pixel samples its own rebuilt texel. */
    const int bx = turned ? 1 : 0, by = 1 - bx;   /* the box holds u in 0 and 2, v in 1 and 3 */
    if (!glyph_bound && uv_edge_applies(persp)) {   /* the centres xa + 0.5 .. xb - 0.5 and ya + 0.5 .. yb - 0.5 */
        uv_edge_axis(xa, xb, ua, ub, &s_uv_box[bx], &s_uv_box[bx + 2]);
        uv_edge_axis(ya, yb, va, vb, &s_uv_box[by], &s_uv_box[by + 2]);
    }
    if (corners) { ua = qu[0]; ub = qu[1]; va = qv[0]; vb = qv[1]; }
    put_sprite_vert(sx0, sy0, z, ua, va, turned, fog, r, g, bb_, a, p1->highlight);
    put_sprite_vert(sx1, sy0, z, ub, va, turned, fog, r, g, bb_, a, p1->highlight);
    put_sprite_vert(sx0, sy1, z, ua, vb, turned, fog, r, g, bb_, a, p1->highlight);
    put_sprite_vert(sx1, sy0, z, ub, va, turned, fog, r, g, bb_, a, p1->highlight);
    put_sprite_vert(sx1, sy1, z, ub, vb, turned, fog, r, g, bb_, a, p1->highlight);
    put_sprite_vert(sx0, sy1, z, ua, vb, turned, fog, r, g, bb_, a, p1->highlight);
    if (s_scale == 1 && !glyph_bound && !(((uint32_t)b.pc.cfg[0] >> (8 + F_TSCALE_SHIFT)) & 7u)) {
        sprite_planes(&s_vcpu[first], &s, persp);
        if (s_vcpu[first].plane[3])
            for (int i = 0; i < 3; i++)
                memcpy(s_vcpu[first + 3 + i].plane, s_vcpu[first + i].plane, sizeof s_vcpu[first].plane);
    }
    memcpy(s_uv_box, k_uv_box_free, sizeof s_uv_box);
    if (s_tvcpu) {   /* the twin's vertices draw above 1x: its rectangle, alignment and range */
        float tua = ul, tub = ur, tva = vt, tvb = vbm, box[4];
        if (nearest) {
            sprite_nearest_axis(&tua, &tub, xb - xa);
            sprite_nearest_axis(&tva, &tvb, yb - ya);
        }
        memcpy(box, k_uv_box_free, sizeof box);
        if (!glyph_bound && uv_edge_applies_at(s_tscale, persp)) {
            uv_edge_axis(xa, xb, tua, tub, &box[bx], &box[bx + 2]);
            uv_edge_axis(ya, yb, tva, tvb, &box[by], &box[by + 2]);
        }
        const float tu[6] = { tua, tub, tua, tub, tub, tua }, tv[6] = { tva, tva, tvb, tva, tvb, tvb };
        const float tx[6] = { xa, xb, xa, xb, xb, xa }, ty[6] = { ya, ya, yb, ya, yb, yb };
        for (uint32_t i = 0; i < 6u; i++) {
            GpuVert *o = &s_tvcpu[first + i];
            o->u = turned ? tv[i] : tu[i];
            o->v = turned ? tu[i] : tv[i];
            o->x = tx[i];
            o->y = ty[i];
            memcpy(o->box, box, sizeof box);
        }
    }
    cpu_profile_vertex_done(vertex_started, 6);
    append(&b, first, 6);
    if (s_scale > 1 && frac && !s_wing_dst && !persp && !glyph_bound && ge_sprite_on_grid(p0, p1))
        sprite_neighbours(first, qx, qy);
    if (!s_wing_dst) {
        movie_note_write(s_cur, movie, 1, sx0, sy0, sx1, sy1);
        s_cnt_spr++;
        if (g_ace_hud_on) ace_hud_draw(&b, sx0, sy0, sx1, sy1);
    }
    return cpu_profile_hook_leave(1);
}

/* Lines draw ge.c draw_line_vtx's pixels exactly: its DDA runs here, and each pixel becomes a
 * one-pixel quad carrying the values ge.c gives that pixel, constant across it (a run of pixels
 * on one row or column with equal values shares one quad). The PSP steps the major axis one
 * pixel at a time over the pixels whose diamond the segment leaves (ge_line_span, fitted to the
 * measurements on #3340), and takes the minor coordinate at the centre of each major-axis pixel,
 * truncated (PSP-GE-RASTER-001 e-line0..3); colour, depth and fog are interpolated at that centre with the
 * parameter clamped to the segment and truncated; a pixel outside the depth range is dropped.
 * psp.frag then runs the same fragment stage as for any primitive.
 *
 * A textured line (#3284) samples each pixel at the texel coordinate ge.c gives it: interpolated at
 * the same clamped parameter and, in transform mode, divided by the interpolated rw. ge.c picks the
 * filter from the line's footprint (the coordinate's change per major-axis pixel; above one texel
 * squared it minifies), so the CPU makes the same pick per pixel. The quad carries the coordinate
 * ge.c's sample comes from, constant across it (point_texel_axis): the centre of texel floor(u)
 * where the pick is nearest, else the tap pair and 1/16 weight ge.c truncates. psp.frag then
 * filters the four taps and runs the texture function in integers, as ge.c does, which is what its
 * color test's path computes: batch_exact_texel turns that path on, with a test that passes every
 * pixel where the title has none. A nearest pick on a line that also filters is that sum with a
 * weight of 1 on its own texel.
 *
 * An antialiased line (ANTIALIASENABLE outside clear mode, PSP-GE-AALINE-001, #3325) replaces each
 * pixel's alpha with its coverage and samples the texel point ge.c gives it (ge_line_aa_alpha,
 * ge_line_aa_texel), magnified, whatever the vertices' coordinates.
 *
 * Two kinds stay on ge.c (line_forced, GEGPU_FALLBACK_LINE): a texture with mip levels, whose level
 * comes from ge.c's level of detail and a texture that overlaps the framebuffer the line draws
 * (line_tex_reads_own_fb), which ge.c samples in guest VRAM as the primitive's earlier lines left it
 * and, past the target's last row, as whatever VRAM holds there, where the GPU path samples a
 * snapshot of the target image. The color test keeps none: the colour it
 * sees, fog included, is ge.c's integer one.
 *
 * A line whose state reads the destination opens a new batch when it lands on a
 * pixel an earlier line of its batch drew (dst_batch_place), as a point does. These claims are
 * parity with ge.c, not PSP measurements: the PSP's texture coordinate along a line is unmeasured. */

/* SR_GPU_LINE_MUTANT (gpu-line-mutants in mk/selftests.mk) breaks the line path one way per value,
 * each of which the lines or fallback-reasons case must catch; 0, the default, is the real code. */
#ifndef SR_GPU_LINE_MUTANT
#define SR_GPU_LINE_MUTANT 0
#endif

static int dst_batch_place(Batch *b, const uint32_t *px, int n);
static void point_batch_note(const Batch *b);

typedef struct LinePx { int x, y, r, g, b, a; uint32_t highlight; float z, fog, u, v; } LinePx;

static void line_put_run(const LinePx *p, int xmajor, int len, int dir) {
    float x0 = (float)p->x, y0 = (float)p->y, x1 = x0 + 1.0f, y1 = y0 + 1.0f;
    if (xmajor) { if (dir < 0) x0 -= (float)(len - 1); else x1 += (float)(len - 1); }
    else        { if (dir < 0) y0 -= (float)(len - 1); else y1 += (float)(len - 1); }
    put_vert(x0, y0, p->z, 1.0f, p->u, p->v, p->fog, p->r, p->g, p->b, p->a, p->highlight);
    put_vert(x1, y0, p->z, 1.0f, p->u, p->v, p->fog, p->r, p->g, p->b, p->a, p->highlight);
    put_vert(x1, y1, p->z, 1.0f, p->u, p->v, p->fog, p->r, p->g, p->b, p->a, p->highlight);
    put_vert(x0, y0, p->z, 1.0f, p->u, p->v, p->fog, p->r, p->g, p->b, p->a, p->highlight);
    put_vert(x1, y1, p->z, 1.0f, p->u, p->v, p->fog, p->r, p->g, p->b, p->a, p->highlight);
    put_vert(x0, y1, p->z, 1.0f, p->u, p->v, p->fog, p->r, p->g, p->b, p->a, p->highlight);
}

static int line_same(const LinePx *a, const LinePx *b) {
    return a->r == b->r && a->g == b->g && a->b == b->b && a->a == b->a && a->z == b->z &&
           a->fog == b->fog && a->u == b->u && a->v == b->v && a->highlight == b->highlight;
}

/* ge.c draw_line_vtx's DDA for one line: the major axis, its first pixel and direction, and the
 * pixel count, which ge_line_span (ge_shared.h) takes from the PSP's diamond-exit rule (#3340): the
 * first and the last major-axis pixel can be left out, and a segment can draw no pixel. Of those only
 * the pixels inside the scissor and the target are kept (ge_line_clip_span, #5674), so there are at
 * most FB_W. */
typedef struct LineDda { float len, a_major, d_major, a_minor, d_minor; int steps, xmajor, p0, dir; } LineDda;

static void line_dda(const GeVtx *A, const GeVtx *B, LineDda *d) {
    const float dx = B->x - A->x, dy = B->y - A->y;
    d->len = fmaxf(fabsf(dx), fabsf(dy));
#if SR_GPU_LINE_MUTANT == 4
    d->xmajor = s_ge->tex_enable ? fabsf(dx) > fabsf(dy) * 1.5f : ge_line_xmajor(A->x, A->y, B->x, B->y);
#else
    d->xmajor = ge_line_xmajor(A->x, A->y, B->x, B->y);
#endif
    d->a_major = d->xmajor ? A->x : A->y; d->d_major = d->xmajor ? dx : dy;
    d->a_minor = d->xmajor ? A->y : A->x; d->d_minor = d->xmajor ? dy : dx;
    d->dir = d->d_major < 0.0f ? -1 : 1;
    ge_line_span(A->x, A->y, B->x, B->y, d->xmajor, &d->p0, &d->steps);
    const int far = d->xmajor ? (int)FB_W - 1 : (int)FB_H - 1;
    const int s1 = d->xmajor ? s_ge->scis_x1 : s_ge->scis_y1, s2 = d->xmajor ? s_ge->scis_x2 : s_ge->scis_y2;
    ge_line_clip_span(d->dir, s1 > 0 ? s1 : 0, s2 < far ? s2 : far, &d->p0, &d->steps);
}

/* The unclamped parameter of the centre of major-axis pixel `p`. */
static float line_param(const LineDda *d, int p) {
    return d->d_major != 0.0f ? ((float)p + 0.5f - d->a_major) / d->d_major : 0.0f;
}

/* ---- smooth lines (the Ace line's lines=smooth, ENHANCEMENT_CONTRACT.md 10.29) ------------------
 *
 * Above 1x the squares above are PSP pixels scale device pixels wide, so a sloped line is a stair.
 * With the part on, a sloped line is one strip instead: two triangles around the segment between its
 * two ends (on the PSP's 1/16 grid), one PSP pixel wide across it, its values interpolated from end to
 * end and constant across it. At 1x and with the part off nothing here runs.
 *
 * Every device pixel of a chain (a segment that starts where the one before it ended) is drawn once.
 * The two triangles share an edge, and so do two joined strips: the later segment moves the earlier
 * one's end corners, still queued in s_vcpu, to the corner's mitre and takes the same two points as
 * its own start, and the rasteriser gives a pixel on a shared edge to one side. Past a right angle a
 * mitre would become a spike, so the strips share the inner point alone and a triangle fills the outer
 * side. A chain that returns to its first point is joined there too. A horizontal or vertical line
 * keeps its squares, and a strip that meets one leaves out what they cover. Where a corner is sharper than
 * its segments are long, both ends stay square and overlap, as the segments themselves do. */
static int s_smooth_lines = 0;             /* the part is on for this run (gegpu_init) */
static unsigned long s_cnt_line_strips = 0;
static uint32_t s_strip_id = 0u;           /* the last strip's number, never 0 once one was drawn */
/* For dst_batch_place: the strip it places, and the one that strip is joined to without an overlap. The
 * two may share a batch: they touch the same guest pixels at the corner, but no device pixel. 0: none. */
static uint32_t s_strip_placed = 0u, s_strip_joined = 0u;

enum { LINE_CHAIN_NONE, LINE_CHAIN_EMPTY /* drew no pixel */, LINE_CHAIN_CELLS, LINE_CHAIN_STRIP };
typedef struct LineSeg {
    int kind;
    float ax, ay, bx, by;                  /* the ends, on the 1/16 grid */
    float len, dx, dy;                     /* the length; STRIP: the unit direction */
    float inset[2][2];                     /* STRIP: how far corner [end][side] sits inside its end; side 0 is
                                              along (-dy, dx) */
    uint32_t id;                           /* STRIP: s_strip_id when it was placed */
    uint32_t first;                        /* STRIP: its six vertices in s_vcpu; CELLS: its last square's */
    GeVtx A, B;                            /* the values at its ends; STRIP: as strip_vert interpolates them */
    float cell[4];                         /* CELLS: the squares' box, x0 y0 x1 y1 */
} LineSeg;

/* The open chain: its first segment, its last (the same one while last is 0) and the state both were
 * drawn in. It is open while its last vertex is the last one queued. */
static struct { LineSeg seg[2]; int last; uint32_t flushgen, nverts; Batch state; } s_line_chain;

/* The segment a line in state `b` from (ax, ay) goes on from, or NULL. */
static LineSeg *line_chain_tail(const Batch *b, float ax, float ay) {
    if (s_line_chain.flushgen != s_flushgen || s_line_chain.nverts != s_nverts) return NULL;
    s_line_chain.state.point = b->point;   /* not state: which run of dst_batch_place it is in */
    if (!batch_extends(&s_line_chain.state, b, 0u)) return NULL;
    LineSeg *p = &s_line_chain.seg[s_line_chain.last];
    return p->kind != LINE_CHAIN_NONE && p->bx == ax && p->by == ay ? p : NULL;
}

/* The chain's first segment, when a segment that continues the chain ends where that one starts. */
static LineSeg *line_chain_head(const LineSeg *tail, float bx, float by) {
    LineSeg *h = &s_line_chain.seg[0];
    return tail && h->kind != LINE_CHAIN_NONE && h->ax == bx && h->ay == by ? h : NULL;
}

/* `s` was queued in state `b`; it continued the chain (`tail`) or starts one, and `closed` it or not. */
static void line_chain_note(const Batch *b, const LineSeg *s, const LineSeg *tail, int closed) {
    s_line_chain.last = tail != NULL;
    s_line_chain.seg[s_line_chain.last] = *s;
    if (closed) s_line_chain.seg[0].kind = s_line_chain.seg[1].kind = LINE_CHAIN_NONE;
    s_line_chain.flushgen = s_flushgen;
    s_line_chain.nverts = s_nverts;
    s_line_chain.state = *b;
    s_line_chain.state.first = s_line_chain.state.count = 0u;
}

static float line_grid(float v) { return (float)ge_line_grid32(v) / 32.0f; }

/* A corner's place before any joint: square across the end. */
static void strip_square_corner(const LineSeg *s, int end, int side, float *x, float *y) {
    const float h = side ? -0.5f : 0.5f;
    *x = (end ? s->bx : s->ax) - s->dy * h;
    *y = (end ? s->by : s->ay) + s->dx * h;
}

/* Vertex `i` at (x, y) with the strip's values there: they run along it and hold past its ends. The
 * twin has no vertices of its own above 1x (s_tvcpu). */
static void strip_vert(const LineSeg *s, uint32_t i, float x, float y) {
    const GeVtx *A = &s->A, *B = &s->B;
    const float t = line_clamp01(((x - s->ax) * s->dx + (y - s->ay) * s->dy) / s->len);
    GpuVert *o = &s_vcpu[i];
    o->x = x; o->y = y;
    o->z = A->z + (B->z - A->z) * t;
    o->rw = A->rw + (B->rw - A->rw) * t;
    o->u = A->u + (B->u - A->u) * t;
    o->v = A->v + (B->v - A->v) * t;
    o->fog = A->fog + (B->fog - A->fog) * t;
    o->rgba = (uint32_t)(int)((float)A->r + (float)(B->r - A->r) * t) |
              (uint32_t)(int)((float)A->g + (float)(B->g - A->g) * t) << 8 |
              (uint32_t)(int)((float)A->b + (float)(B->b - A->b) * t) << 16 |
              (uint32_t)(int)((float)A->a + (float)(B->a - A->a) * t) << 24;
}

static float strip_inset(const LineSeg *s, int end, float x, float y) {
    const float along = (x - s->ax) * s->dx + (y - s->ay) * s->dy;
    return end ? s->len - along : along;
}

static void strip_corner(LineSeg *s, int end, int side, float x, float y) {
    /* Triangles (A0, B0, B1) and (A0, B1, A1): the first and, where it has two, the second vertex. */
    static const uint8_t at[2][2][2] = { { { 0, 3 }, { 5, 5 } }, { { 1, 1 }, { 2, 4 } } };
    strip_vert(s, s->first + at[end][side][0], x, y);
    if (at[end][side][1] != at[end][side][0]) strip_vert(s, s->first + at[end][side][1], x, y);
    s->inset[end][side] = strip_inset(s, end, x, y);
}

static int strip_has_room(const LineSeg *s, int end, int side, float inset) {
    return inset <= s->len - s->inset[!end][side];
}

/* Join `p`'s end to `n`'s start; 0 when they overlap there instead. The caller has room for three more
 * vertices. */
static int strip_join(LineSeg *p, LineSeg *n) {
    const float c = p->dx * n->dx + p->dy * n->dy, k = p->dx * n->dy - p->dy * n->dx;
    if (c < -0.999f) return 0;                                 /* straight back */
    const int inner = k > 0.0f ? 0 : 1, outer = !inner;
    const float reach = 0.5f * fabsf(k) / (1.0f + c);          /* the inner point's distance from both ends */
    if (!strip_has_room(p, 1, inner, reach) || !strip_has_room(n, 0, inner, reach)) return 0;
    /* The mitre: where the two strips' edges on one side cross. */
    const float m = (inner ? -0.5f : 0.5f) / (1.0f + c);
    const float mx = -(p->dy + n->dy) * m, my = (p->dx + n->dx) * m;
    const float ix = n->ax + mx, iy = n->ay + my;
    float px, py, nx, ny;
    strip_square_corner(p, 1, outer, &px, &py);
    strip_square_corner(n, 0, outer, &nx, &ny);
    strip_corner(p, 1, inner, ix, iy);
    strip_corner(n, 0, inner, ix, iy);
    if (c >= 0.0f) {
        strip_corner(p, 1, outer, n->ax - mx, n->ay - my);
        strip_corner(n, 0, outer, n->ax - mx, n->ay - my);
        return 1;
    }
    const uint32_t w = s_nverts;
    for (int i = 0; i < 3; i++) put_vert(0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0, 0, 0, 0, 0u);
    strip_vert(n, w, ix, iy);
    strip_vert(n, w + 1u, px, py);
    strip_vert(n, w + 2u, nx, ny);
    return 1;
}

#define POLY_MAX 9                         /* a quad cut four times, and room for one more */
/* Keep the part of the convex polygon (x, y)[0, n) where axis `k` is above `edge` (sign 1) or below it
 * (sign -1); returns its points. */
static int poly_keep(float v[][2], int n, int k, float edge, float sign) {
    float out[POLY_MAX][2];
    int m = 0;
    for (int i = 0; i < n && m < POLY_MAX - 1; i++) {
        const float *a = v[i], *b = v[(i + 1) % n];
        const float da = (a[k] - edge) * sign, db = (b[k] - edge) * sign;
        if (da >= 0.0f) { out[m][0] = a[0]; out[m++][1] = a[1]; }
        if ((da > 0.0f && db < 0.0f) || (da < 0.0f && db > 0.0f)) {
            out[m][!k] = a[!k] + (b[!k] - a[!k]) * (da / (da - db));
            out[m++][k] = edge;
        }
    }
    memcpy(v, out, (size_t)m * sizeof out[0]);
    return m;
}

/* Take the squares the strip meets at its `end` out of it. Their edges lie between device pixels, so
 * the pieces need no shared points. The strip is cut along the edge that moves its corners least, and what it
 * loses beside the squares is queued as triangles: the caller has room for STRIP_CUT_VERTS. */
#define STRIP_CUT_VERTS 39u               /* two pieces of at most six corners and one of seven */
#define STRIP_REACH 2.0f                   /* a joint moves no corner farther than this past its end */
static void strip_cut_at_cells(LineSeg *s, int end, const float cell[4]) {
    const float dir[2] = { s->dx, s->dy };
    float best[2][2] = { { 0.0f, 0.0f }, { 0.0f, 0.0f } }, quad[4][2], least = 1e9f;
    int axis = -1;
    for (int k = 0; k < 2; k++) {
        const float edge = cell[k + ((dir[k] > 0.0f) == (end == 0) ? 2 : 0)];   /* the side it leaves them by */
        float c[2][2], most = 0.0f;
        if (dir[k] == 0.0f) continue;
        for (int side = 0; side < 2; side++) {
            strip_square_corner(s, end, side, &c[side][0], &c[side][1]);
            const float along = (edge - c[side][k]) / dir[k];
            c[side][!k] += dir[!k] * along;
            c[side][k] = edge;
            const float inset = strip_inset(s, end, c[side][0], c[side][1]);
            if (!strip_has_room(s, end, side, inset) || inset < -STRIP_REACH) { most = 1e9f; break; }
            most = fmaxf(most, fabsf(inset));
        }
        if (most < least) { least = most; axis = k; memcpy(best, c, sizeof best); }
    }
    if (axis < 0) return;                  /* it lies on the squares: they overlap, as the segments do */
    static const uint8_t at[4] = { 0, 1, 2, 5 };                       /* corners A0, B0, B1, A1 */
    for (int i = 0; i < 4; i++) { quad[i][0] = s_vcpu[s->first + at[i]].x; quad[i][1] = s_vcpu[s->first + at[i]].y; }
    for (int side = 0; side < 2; side++) strip_corner(s, end, side, best[side][0], best[side][1]);
    /* Short of the cut and not on the squares: past either of their sides, or level with them on the
     * side away from the strip. */
    const int other = !axis;
    const float before = (dir[axis] > 0.0f) == (end == 0) ? -1.0f : 1.0f;
    const float away = cell[axis + (before < 0.0f ? 0 : 2)];
    for (int piece = 0; piece < 3; piece++) {
        float v[POLY_MAX][2];
        memcpy(v, quad, sizeof quad);
        int n = poly_keep(v, 4, axis, piece == 2 ? away : best[0][axis], before);
        if (piece != 1) n = poly_keep(v, n, other, cell[other + 2], piece == 0 ? 1.0f : -1.0f);
        if (piece != 0) n = poly_keep(v, n, other, cell[other], piece == 1 ? -1.0f : 1.0f);
        for (int i = 1; i + 1 < n; i++) {
            const uint32_t t = s_nverts;
            for (int q = 0; q < 3; q++) put_vert(0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0, 0, 0, 0, 0u);
            strip_vert(s, t, v[0][0], v[0][1]);
            strip_vert(s, t + 1u, v[i][0], v[i][1]);
            strip_vert(s, t + 2u, v[i + 1][0], v[i + 1][1]);
        }
    }
}

/* The guest pixels a strip can touch, joints included, for dst_batch_place: y * FB_W + x. */
#define STRIP_PX_MAX (FB_W * 5u)
static int strip_pixels(const LineSeg *s, uint32_t *at) {
    const float dx = (s->bx - s->ax) / s->len, dy = (s->by - s->ay) / s->len;
    const int ymajor = fabsf(dy) > fabsf(dx);
    const float d = ymajor ? dy : dx, slope = (ymajor ? dx : dy) / d, half = 0.5f / fabsf(d);
    const float a0 = ymajor ? s->ay : s->ax, a1 = ymajor ? s->by : s->bx, n0 = ymajor ? s->ax : s->ay;
    const int major_n = (int)(ymajor ? FB_H : FB_W), minor_n = (int)(ymajor ? FB_W : FB_H);
    int p0 = (int)floorf(fminf(a0, a1) - 0.5f - STRIP_REACH), p1 = (int)floorf(fmaxf(a0, a1) + 0.5f + STRIP_REACH), n = 0;
    if (p0 < 0) p0 = 0;
    if (p1 > major_n - 1) p1 = major_n - 1;
    for (int p = p0; p <= p1; p++) {
        const float e0 = n0 + slope * ((float)p - a0), e1 = e0 + slope;
        int q0 = (int)floorf(fminf(e0, e1) - half), q1 = (int)floorf(fmaxf(e0, e1) + half);
        if (q0 < 0) q0 = 0;
        if (q1 > minor_n - 1) q1 = minor_n - 1;
        for (int q = q0; q <= q1 && n < (int)STRIP_PX_MAX; q++)
            at[n++] = ymajor ? (uint32_t)p * FB_W + (uint32_t)q : (uint32_t)q * FB_W + (uint32_t)p;
    }
    return n;
}

/* Does the state use the line for something other than its picture? Then it keeps the PSP's pixels: a
 * line that masks colour (into the depth buffer or some channels only, or a blend that keeps the
 * destination), one that marks or tests a stencil or passes a colour key, and one that copies texels
 * out of VRAM. A clear-mode or antialiased line keeps them too. */
static int line_state_exact(int textured) {
    const GeState *g = s_ge;
    if (g->clear || g->line_aa || (g->mask_rgb & 0x00FFFFFFu) || g->stencil_enable || color_test_active(g)) return 1;
    if (g->blend_enable && (g->blend_mode & 0x7FFu) == 0xAAu && !(g->blend_fixa & 0x00FFFFFFu) &&
        (g->blend_fixb & 0x00FFFFFFu) == 0x00FFFFFFu) return 1;
    /* Mixed filters: the pick depends on the footprint, which ge.c takes along the line alone. */
    return textured && (is_vram(g->tex_addr) || ((g->tex_filter ^ (g->tex_filter >> 8)) & 1u));
}

static void line_seg_ends(LineSeg *s, const GeVtx *A, const GeVtx *B) {
    memset(s, 0, sizeof *s);
    s->ax = line_grid(A->x); s->ay = line_grid(A->y); s->bx = line_grid(B->x); s->by = line_grid(B->y);
    s->len = hypotf(s->bx - s->ax, s->by - s->ay);
    s->A = *A; s->B = *B;
}

/* Make `s` a strip. */
static void strip_shape(LineSeg *s, int persp, int textured) {
    s->kind = LINE_CHAIN_STRIP;
    s->dx = (s->bx - s->ax) / s->len; s->dy = (s->by - s->ay) / s->len;
    if (!s_ge->shade_gouraud) { s->A.r = s->B.r; s->A.g = s->B.g; s->A.b = s->B.b; s->A.a = s->B.a; }
    GeVtx *ends[2] = { &s->A, &s->B };
    for (int e = 0; e < 2; e++) {
        GeVtx *v = ends[e];
        v->r = v->r < 0 ? 0 : v->r > 255 ? 255 : v->r; v->g = v->g < 0 ? 0 : v->g > 255 ? 255 : v->g;
        v->b = v->b < 0 ? 0 : v->b > 255 ? 255 : v->b; v->a = v->a < 0 ? 0 : v->a > 255 ? 255 : v->a;
        v->z = (float)(uint16_t)v->z;      /* the depth ge.c stores at the end */
        v->fog = persp && s_ge->fog_enable ? line_clamp01(v->fog) : 1.0f;
        if (!textured) v->u = v->v = 0.0f;
        if (!textured || !persp) v->rw = 1.0f;
    }
}

/* Queue its two triangles, square across both ends. */
static void strip_put(LineSeg *s) {
    s->first = s_nverts;
    for (int i = 0; i < 6; i++) put_vert(0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0, 0, 0, 0, 0u);
    for (int end = 0; end < 2; end++)
        for (int side = 0; side < 2; side++) {
            float x, y;
            strip_square_corner(s, end, side, &x, &y);
            strip_corner(s, end, side, x, y);
        }
}

/* A strip's ends lie within 4096 pixels of the origin, past which a float's step nears a device pixel,
 * and their depths in 16 bits, to which ge.c clamps each pixel's. */
static int strip_fits(const LineSeg *s, int perspective) {
    const float far = 4096.0f;
    return fabsf(s->ax) <= far && fabsf(s->ay) <= far && fabsf(s->bx) <= far && fabsf(s->by) <= far &&
           fminf(s->A.z, s->B.z) >= 0.0f && fmaxf(s->A.z, s->B.z) <= 65535.0f &&
           (!perspective || s->A.rw * s->B.rw > 0.0f);
}

/* A horizontal or vertical line of a pixel or more: it keeps its squares. A shorter one is a step of a
 * curve where one goes on. */
static int line_seg_straight(const LineSeg *s) { return (s->ax == s->bx || s->ay == s->by) && s->len >= 1.0f; }

/* The chain's first segment, when it is its only one and drew one pixel or none. Alone it is a plotted
 * pixel, or nothing, as on the PSP; a segment that goes on from it shows that it begins a curve, and it is
 * drawn as a strip then. */
static LineSeg *line_seg_late(LineSeg *tail) {
    if (!tail || s_line_chain.last || tail->len == 0.0f || line_seg_straight(tail)) return NULL;
    const float *c = tail->cell;
    return tail->kind == LINE_CHAIN_EMPTY ||
           (tail->kind == LINE_CHAIN_CELLS && c[2] - c[0] == 1.0f && c[3] - c[1] == 1.0f) ? tail : NULL;
}

/* Draw the line as a strip, or return 0: it keeps its squares. `steps` is how many it has. */
static int line_strip(Batch *b, const GeVtx *A, const GeVtx *B, int persp, int textured, int steps) {
    if (!s_smooth_lines || s_scale < 2 || line_state_exact(textured)) return 0;
    LineSeg s;
    line_seg_ends(&s, A, B);
    if (s.len == 0.0f || !strip_fits(&s, textured && persp)) return 0;
    const uint64_t vertex_started = cpu_profile_now();
    ensure_room(12u + 2u * STRIP_CUT_VERTS);   /* two strips and what their joints add */
    LineSeg *tail = line_chain_tail(b, s.ax, s.ay);
    LineSeg *late = line_seg_late(tail);
    if (late && !strip_fits(late, textured && persp)) late = NULL;
    if (line_seg_straight(&s) && (!tail || (tail->kind != LINE_CHAIN_STRIP && !late))) return 0;
    if (!tail && steps < 2) return 0;
    if (tail && !late && tail->kind == LINE_CHAIN_CELLS && s.len < 1.5f && s.bx >= tail->cell[0] && s.bx <= tail->cell[2] &&
        s.by >= tail->cell[1] && s.by <= tail->cell[3]) {
        tail->bx = s.bx; tail->by = s.by;  /* it ends inside the squares before it, which show it */
        s_cnt_line++;
        return 1;
    }
    LineSeg *head = line_chain_head(tail, s.bx, s.by);
    strip_shape(&s, persp, textured);
    memcpy(s_uv_box, k_uv_box_free, sizeof s_uv_box);
    const uint32_t first = s_nverts;
    if (late) {                            /* its one square gives way to its strip */
        for (uint32_t i = 0; late->kind == LINE_CHAIN_CELLS && i < 6u; i++) s_vcpu[late->first + i] = s_vcpu[late->first];
        strip_shape(late, persp, textured);
        strip_put(late);
    }
    strip_put(&s);
    const int joined = tail && tail->kind == LINE_CHAIN_STRIP && strip_join(tail, &s);
    if (tail && tail->kind == LINE_CHAIN_CELLS) strip_cut_at_cells(&s, 0, tail->cell);
    if (head && head->kind == LINE_CHAIN_STRIP) (void)strip_join(&s, head);
    else if (head && head->kind == LINE_CHAIN_CELLS) strip_cut_at_cells(&s, 1, head->cell);
    const uint32_t verts = s_nverts - first;
    if (++s_strip_id == 0u) s_strip_id = 1u;
    s.id = s_strip_id;
    if (batch_reads_dst(b)) {
        static uint32_t s_strip_at[2u * STRIP_PX_MAX];
        int n = strip_pixels(&s, s_strip_at);
        if (late) n += strip_pixels(late, s_strip_at + n);
        s_strip_placed = s.id;
        s_strip_joined = joined && !late ? tail->id : 0u;
        dst_batch_place(b, s_strip_at, n);
        s_strip_placed = s_strip_joined = 0u;
    } else {
        b->point = 0;
    }
    append(b, first, verts);
    point_batch_note(b);
    line_chain_note(b, &s, tail, head != NULL);
    cpu_profile_vertex_done(vertex_started, verts);
    movie_note_write(s_cur, 0, 1, floorf(fminf(s.ax, s.bx)) - 3.0f, floorf(fminf(s.ay, s.by)) - 3.0f,
                     floorf(fmaxf(s.ax, s.bx)) + 4.0f, floorf(fmaxf(s.ay, s.by)) + 4.0f);
    s_cnt_line++;
    s_cnt_line_strips++;
    return 1;
}

/* A line that keeps its squares, px[0, n), and is not queued yet: a strip that leads to it, or that it
 * leads back to, leaves out what they cover. Returns whether it closes the chain, and in `tail` whether
 * it continues it. */
static int line_cells_join(LineSeg *s, Batch *b, const GeVtx *A, const GeVtx *B, const LinePx *px, int n, LineSeg **tail) {
    s->kind = LINE_CHAIN_NONE;
    *tail = NULL;
    if (!s_smooth_lines || s_scale < 2) return 0;
    line_seg_ends(s, A, B);
    s->kind = LINE_CHAIN_EMPTY;
    ensure_room(2u * STRIP_CUT_VERTS);
    *tail = line_chain_tail(b, s->ax, s->ay);
    LineSeg *head = line_chain_head(*tail, s->bx, s->by);
    if (n) {
        const uint32_t first = s_nverts;
        const LinePx *q = &px[n - 1];
        s->cell[0] = (float)(px->x < q->x ? px->x : q->x); s->cell[2] = (float)(px->x > q->x ? px->x : q->x) + 1.0f;
        s->cell[1] = (float)(px->y < q->y ? px->y : q->y); s->cell[3] = (float)(px->y > q->y ? px->y : q->y) + 1.0f;
        s->kind = LINE_CHAIN_CELLS;
        if (px->x != q->x && px->y != q->y) { s->kind = LINE_CHAIN_NONE; return 0; }   /* a stair has no one edge */
        if (*tail && (*tail)->kind == LINE_CHAIN_STRIP) strip_cut_at_cells(*tail, 1, s->cell);
        if (head && head->kind == LINE_CHAIN_STRIP) strip_cut_at_cells(head, 0, s->cell);
        if (s_nverts != first) append(b, first, s_nverts - first);
    }
    return head != NULL;
}

/* ge.c draw_line_vtx's texel coordinate at clamped parameter `t`, and its footprint verdict
 * (tex_footprint_rho2 above 1: minified). */
static int line_texel(const GeVtx *A, const GeVtx *B, int persp, float t, float len, float *pu, float *pv) {
    float du_dt = B->u - A->u;
    float dv_dt = B->v - A->v;
    float u = A->u + du_dt * t;
    float v = A->v + dv_dt * t;
    if (persp) {
        const float da = A->proj ? A->rq : A->rw, db = A->proj ? B->rq : B->rw;
        const float d = da + (db - da) * t;
        ge_tex_divide(A->proj, d, s_ge->tex_w, s_ge->tex_h, &u, &v);
        if (A->proj && !(d > 0.0f)) {
            du_dt = dv_dt = 0.0f;
        } else if (d != 0.0f) {
            du_dt = (du_dt - u * (db - da)) / d;
            dv_dt = (dv_dt - v * (db - da)) / d;
        }
    }
    const float inv_len = 1.0f / (len > 0.0f ? len : 1.0f);
    const float su = du_dt * inv_len, sv = dv_dt * inv_len;
    *pu = u; *pv = v;
#if SR_GPU_LINE_MUTANT == 5
    (void)su; (void)sv;
    return 0;
#elif SR_GPU_LINE_MUTANT == 12
    return fmaxf(su * su + sv * sv, 0.0f) >= 1.0f;
#else
    return fmaxf(su * su + sv * sv, 0.0f) > 1.0f;
#endif
}

/* Does the texture overlap the framebuffer the line draws? ge.c then samples guest VRAM as the
 * primitive's earlier lines leave it, and a texel past the target's last row reads whatever VRAM
 * holds there; the GPU path samples a snapshot of the target image (Batch.tsnap). */
static int line_tex_reads_own_fb(void) {
    const GeState *g = s_ge;
    const uint64_t fb0 = tgt_key(g->fbp), t0 = tgt_key(g->tex_addr);
#if SR_GPU_LINE_MUTANT == 9
    const uint64_t fb1 = fb0 + (uint64_t)(g->fbw ? g->fbw : 512u) * FB_H * 2u;
#else
    const uint64_t fb1 = fb0 + (uint64_t)(g->fbw ? g->fbw : 512u) * FB_H * ((g->fbfmt & 3u) == 3u ? 4u : 2u);
#endif
    const uint64_t t1 = t0 + tex_span_size(g->tex_bufw, g->tex_w, g->tex_h);
#if SR_GPU_LINE_MUTANT == 10
    (void)t1;
    return t0 >= fb0 && t0 < fb1;
#else
    return t0 < fb1 && fb0 < t1;
#endif
}

/* Only mip levels and framebuffer feedback force a line onto ge.c. Clear samples no texture. */
static int line_forced(void) {
    const GeState *g = s_ge;
#if SR_GPU_LINE_MUTANT == 15
    if (g->clear) return GEGPU_FALLBACK_LINE;
#endif
    if (!g->tex_enable || g->clear || !g->tex_addr) return -1;
    if (ge_tex_mip_active(g)) return GEGPU_FALLBACK_LINE;
#if SR_GPU_LINE_MUTANT != 8
    if (line_tex_reads_own_fb()) return GEGPU_FALLBACK_LINE;
#endif
    return -1;
}

/* Make a textured batch take psp.frag's color-test texel path (F_CTEST): the texel read or filtered
 * and the texture function run in integers, as ge.c's (#3284). Where the title has no color test
 * the test is EQUAL under a mask of 0, which every colour passes. */
static void batch_exact_texel(Batch *b) {
#if SR_GPU_LINE_MUTANT != 11
    uint32_t flags = (uint32_t)b->pc.cfg[0] >> 8;
    if (!(flags & F_TEX) || (flags & (F_CTEST | F_LODFRAG))) return;
    if (b->pc.texenv[3] == 0.0f && !pc_tex_wraps(&b->pc)) return;   /* a direct bind has its size in texenv.a */
    flags |= F_CTEST | (2u << F_CTEST_FUNC_SHIFT);
    b->pc.cfg[0] = (int32_t)(((uint32_t)b->pc.cfg[0] & 0xFFu) | (flags << 8));
    b->pc.cfg[1] |= (int32_t)(((s_ge->tex_wrap & 1u) | (((s_ge->tex_wrap >> 8) & 1u) << 1)) << 24);
    b->pc.fixa[3] = b->pc.fixb[3] = 0.0f;
#else
    (void)b;
#endif
}

static float point_texel_axis(float u, int linear);

static int hook_line(const GeVtx *A, const GeVtx *B, int persp) {
    if (!s_ready) return 0;
    cpu_profile_hook_enter();
    { const GeVtx *vv[2] = { A, B };
      if (!hook_finite(vv, 2)) return cpu_profile_hook_leave(1); }
    const int textured = s_ge->tex_enable && !s_ge->clear && s_ge->tex_addr;
    LineDda d;
    line_dda(A, B, &d);
    const int spill = spill_column();
    int forced = line_forced();
    if (forced < 0 && spill < FB_W && (A->x >= spill - 0.5f || B->x >= spill - 0.5f)) {
        for (int i = 0; i < d.steps; i++) {
            const int p = d.p0 + i * d.dir;
            const int q = ge_line_row(A->x, A->y, B->x, B->y, d.xmajor, p);
            if (spill_pixel(d.xmajor ? p : q, d.xmajor ? q : p, spill)) {
                forced = GEGPU_FALLBACK_WIDE_STRIDE;
                break;
            }
        }
    }
    const int fb = fallback_hook_result(software_fallback_begin(forced));
    if (fb >= 0) return cpu_profile_hook_leave(fb);
    Batch b;
    if (!state_get(persp, 1, NULL, &b)) return cpu_profile_hook_leave(target_failed_fallback());
    if (!begin_target()) return cpu_profile_hook_leave(target_failed_fallback());

    if (textured && (b.tsrc || b.tsnap)) {   /* a render target bound directly: the rows between the ends */
        float u, va, vb;
        (void)line_texel(A, B, persp, 0.0f, d.len, &u, &va);
        (void)line_texel(A, B, persp, 1.0f, d.len, &u, &vb);
        const int spanned = tex_span_hook(persp, 1, fminf(va, vb), fmaxf(va, vb), &b);
        if (spanned >= 0) return cpu_profile_hook_leave(spanned);
    }
    if (textured) batch_exact_texel(&b);   /* after a rebind above, whose state has no such path */
    if (line_strip(&b, A, B, persp, textured, d.steps)) return cpu_profile_hook_leave(1);
    int steps = d.steps;
#if SR_GPU_LINE_MUTANT == 1
    if (textured) steps++;
#endif
    const int use_fog = persp && s_ge->fog_enable && !s_ge->clear;
    const int flat = !s_ge->shade_gouraud;
    const int min_lin = (int)(s_ge->tex_filter & 1u), mag_lin = (int)((s_ge->tex_filter >> 8) & 1u);
    const int aa = s_ge->line_aa && !s_ge->clear;
    const long long g_amaj = ge_line_aa_grid(d.a_major), g_amin = ge_line_aa_grid(d.a_minor);
    const long long g_dmaj = ge_line_aa_grid(d.xmajor ? B->x : B->y) - g_amaj;
    const long long g_dmin = ge_line_aa_grid(d.xmajor ? B->y : B->x) - g_amin;

    /* Every pixel first, so that a state reading the destination can place the line's batch by
     * the pixels it draws (dst_batch_place) before any of them is queued. */
    uint64_t vertex_started = cpu_profile_now();
    static LinePx s_px[FB_W + 1];   /* line_dda's most, and the one SR_GPU_LINE_MUTANT 1 adds */
    static int s_major[FB_W + 1], s_minor[FB_W + 1];
    static uint32_t s_at[FB_W + 1];
    int n = 0, nat = 0;
    memcpy(s_uv_box, k_uv_box_free, sizeof s_uv_box);
    for (int i = 0; i < steps; i++) {
        LinePx *px = &s_px[n];
        const int p = d.p0 + i * d.dir;
        float t = line_param(&d, p);
        const int q = ge_line_row(A->x, A->y, B->x, B->y, d.xmajor, p);
        t = line_clamp01(t);
        px->x = d.xmajor ? p : q; px->y = d.xmajor ? q : p;
        const long long along = d.dir * (p * 16ll + 8 - g_amaj);
        px->r = ge_line_colour(A->r, B->r, along, llabs(g_dmaj)); px->g = ge_line_colour(A->g, B->g, along, llabs(g_dmaj));
        px->b = ge_line_colour(A->b, B->b, along, llabs(g_dmaj)); px->a = ge_line_colour(A->a, B->a, along, llabs(g_dmaj));
        if (flat) { px->r = B->r; px->g = B->g; px->b = B->b; px->a = B->a; }
        const float aa_dist = aa ? ge_line_aa_dist(g_amaj, g_amin, g_dmaj, g_dmin, p, q) : 0.0f;
#if SR_GPU_LINE_MUTANT != 13
        if (aa) px->a = ge_line_aa_alpha(aa_dist);
#endif
        px->highlight = flat ? B->highlight : ge_highlight_lerp(A->highlight, B->highlight, t);
#if SR_GPU_LINE_MUTANT == 3
        const float lz = A->z + (B->z - A->z) * (textured ? line_clamp01(t + 0.5f / d.len) : t);
#else
        const float lz = A->z + (B->z - A->z) * t;
#endif
        /* ge.c zrange_ok: a transform-mode pixel outside [minz, maxz] is dropped. */
        if (persp && ((int)lz < (int)s_ge->minz || (int)lz > (int)s_ge->maxz)) continue;
        /* The depth ge.c stores (clamp_z) and its fog factor, which psp.frag truncates
         * back from the middle of the factor's 1/256 step. */
        px->z = lz < 0.0f ? 0.0f : lz > 65535.0f ? 65535.0f : (float)(uint16_t)lz;
        const int fog = use_fog ? (int)(line_clamp01(A->fog + (B->fog - A->fog) * t) * 256.0f) : 256;
        px->fog = ((float)fog + 0.5f) / 256.0f;
        px->u = px->v = 0.0f;
        if (textured) {
            float u, v;
            int minified = 0;                      /* an antialiased line is magnified */
#if SR_GPU_LINE_MUTANT == 14
            const int aa_texel = 0;
#else
            const int aa_texel = aa;
#endif
            if (aa_texel) ge_line_aa_texel(px->x, px->y, d.xmajor, aa_dist, s_ge->tex_w, s_ge->tex_h, &u, &v);
#if SR_GPU_LINE_MUTANT == 2
            else minified = line_texel(A, B, persp, line_clamp01(((float)p - d.a_major) / (d.d_major != 0.0f ? d.d_major : 1.0f)), d.len, &u, &v);
#else
            else minified = line_texel(A, B, persp, t, d.len, &u, &v);
#endif
#if SR_GPU_LINE_MUTANT == 6
            (void)minified; (void)min_lin; (void)mag_lin;
            px->u = u; px->v = v;
#else
            const int linear = minified ? min_lin : mag_lin;
            px->u = point_texel_axis(u, linear); px->v = point_texel_axis(v, linear);
#endif
        }
        s_major[n] = p; s_minor[n] = q;
        if (px->x >= 0 && px->y >= 0 && px->x < FB_W && px->y < FB_H)
            s_at[nat++] = (uint32_t)px->y * FB_W + (uint32_t)px->x;
        n++;
    }
#if SR_GPU_LINE_MUTANT != 7
    dst_batch_place(&b, s_at, nat);
#endif
    LineSeg seg, *chain;
    const int chain_closed = line_cells_join(&seg, &b, A, B, s_px, n, &chain);
    /* A run of pixels on one row or column, adjacent along the major axis, with equal values shares
     * one quad. A dropped pixel ends a run: the pixels after it are not adjacent to it. */
    unsigned verts = 0;
    for (int i = 0; i < n;) {
        int len = 1;
        while (i + len < n && s_minor[i + len] == s_minor[i] && s_major[i + len] == s_major[i] + len * d.dir &&
               line_same(&s_px[i], &s_px[i + len]))
            len++;
        ensure_room(6);
        const uint32_t first = s_nverts;
        line_put_run(&s_px[i], d.xmajor, len, d.dir);
        append(&b, first, 6);
        verts += 6u;
        i += len;
    }
    point_batch_note(&b);
    seg.first = s_nverts - 6u;
    if (seg.kind != LINE_CHAIN_NONE) line_chain_note(&b, &seg, chain, chain_closed);
    cpu_profile_vertex_done(vertex_started, verts);
    movie_note_write(s_cur, 0, 1, floorf(fminf(A->x, B->x)), floorf(fminf(A->y, B->y)),   /* #2111 */
                     floorf(fmaxf(A->x, B->x)) + 1.0f, floorf(fmaxf(A->y, B->y)) + 1.0f);
    s_cnt_line++;
    return cpu_profile_hook_leave(1);
}

/* A point's or a line pixel's texel coordinate on one axis, moved to where psp.frag's own rounding and filter
 * rule return ge.c sample_level_f's sample unchanged: the centre of texel floor(u) for nearest,
 * and for linear the tap pair and 1/16 weight ge.c truncates from u - 0.5. Both are multiples of
 * 1/32, which psp.frag's rounding keeps, so a coordinate just below a texel edge samples ge.c's texel
 * instead of the next one. */
static float point_texel_axis(float u, int linear) {
    if (!linear) return floorf(u) + 0.5f;
    const float su = u - 0.5f, u0 = floorf(su);
    int fx = (int)((su - u0) * 16.0f);
    if (fx < 0) fx = 0;
    if (fx > 15) fx = 15;
    return u0 + (float)fx / 16.0f + 0.5f;
}

/* Points whose state reads the destination in the shader (F_SHBLEND, which state_get sets for a
 * blend on a 16-bit target, under dithering, under the stencil test or in a mode fixed-function
 * blending cannot express, and F_STENCIL). On the snapshot path every primitive of a batch reads
 * the destination from before the batch, so two such points of one batch on one pixel would not
 * see each other, where ge.c blends the second over the first. They share a batch until one lands
 * on a guest pixel an earlier point of the batch drew; that point opens the next batch (Batch.point
 * differs, so batch_extends keeps them apart), and submit_list copies the destination for it where
 * the copy is stale. A point's quad covers one guest pixel at every render scale. s_point_stamp
 * marks the pixels of the open batch; s_point_open says which batch that is, and any other batch
 * last in the list (another primitive, a flush) opens a new one. Points and lines draw only on the
 * main canvas (the wing hooks record triangles and sprites), so the open batch is always in s_batch.
 * Lines follow the same rule by the pixels they draw (dst_batch_place): a line
 * never draws one pixel twice, and one that lands on a pixel an earlier line of the batch drew
 * opens the next batch. */
static uint32_t s_point_stamp[FB_W * FB_H], s_point_stamp_now = 1u;
/* The strip that drew a stamped pixel (line_strip's id), 0 for any other primitive or for two strips. */
static uint32_t s_point_strip[FB_W * FB_H];
static struct { uint32_t flushgen, nbatch, first, count; } s_point_open;
static uint8_t s_point_gen = 1u;

/* The same rule for a primitive drawing the guest pixels px[0, n) (y * FB_W + x, each inside the
 * frame): a line's pixels (hook_line, line_strip), or a point's one. Returns 1 when one of them
 * is a pixel the open batch drew, so the primitive opened the next batch. */
static int dst_batch_place(Batch *b, const uint32_t *px, int n) {
    if (!batch_reads_dst(b)) { b->point = 0; return 0; }
    const Batch *last = s_nbatch ? &s_batch[s_nbatch - 1u] : NULL;
    const int open = !s_wing_dst && last && last->point == s_point_gen && s_point_open.flushgen == s_flushgen &&
                     s_point_open.nbatch == s_nbatch && s_point_open.first == last->first &&
                     s_point_open.count == last->count;
    int hit = 0;
    for (int i = 0; open && !hit && i < n; i++)
        hit = s_point_stamp[px[i]] == s_point_stamp_now && !(s_strip_joined && s_point_strip[px[i]] == s_strip_joined);
    if (!open || hit) {
        /* The new value never equals the last batch's, which batch_extends would join. */
        do s_point_gen = (uint8_t)(s_point_gen == 255u ? 1u : s_point_gen + 1u);
        while (last && last->point == s_point_gen);
        if (++s_point_stamp_now == 0u) {
            memset(s_point_stamp, 0, sizeof s_point_stamp);
            s_point_stamp_now = 1u;
        }
    }
    b->point = s_point_gen;
    for (int i = 0; i < n; i++) {
        s_point_strip[px[i]] = s_point_stamp[px[i]] == s_point_stamp_now ? 0u : s_strip_placed;
        s_point_stamp[px[i]] = s_point_stamp_now;
    }
    return hit;
}

static void point_batch_place(Batch *b, float x, float y) {
    const int inside = x >= 0.0f && y >= 0.0f && x < (float)FB_W && y < (float)FB_H;
    const uint32_t px = inside ? (uint32_t)y * FB_W + (uint32_t)x : 0u;
    if (dst_batch_place(b, &px, inside)) s_cnt_point_splits++;
}

/* After append: the batch a point that reads the destination went into is the open one. */
static void point_batch_note(const Batch *b) {
    if (!b->point || s_wing_dst || !s_nbatch || s_batch[s_nbatch - 1u].point != b->point) return;
    s_point_open.flushgen = s_flushgen;
    s_point_open.nbatch = s_nbatch;
    s_point_open.first = s_batch[s_nbatch - 1u].first;
    s_point_open.count = s_batch[s_nbatch - 1u].count;
}

/* Points draw ge.c draw_point_vtx's pixel: a one-pixel quad at the vertex's position truncated
 * toward zero, carrying the values ge.c gives it, constant across the quad. A transform-mode
 * point outside [minz, maxz] is dropped before anything else, as ge.c drops it whatever its state;
 * its depth is the one ge.c stores (clamp_z) and its fog factor ge.c's, as for lines. A point has
 * no footprint (ge.c samples it with rho2 0), so its texture is sampled at one coordinate with the
 * magnification filter at level 0, which psp.frag gets from a constant coordinate: the CPU divides
 * it by rw as ge.c does and places it with point_texel_axis, and batch_exact_texel has psp.frag
 * filter it and run the texture function in integers, as for a line. The color test keeps no point:
 * its colour, fog included, is ge.c's. A mip-textured point stays on ge.c for its level of
 * detail, which for a slope level reads the point's q. Other unsupported states fall back as for a sprite. */
static int hook_point(const GeVtx *A, int persp) {
    if (!s_ready) return 0;
    cpu_profile_hook_enter();
    { const GeVtx *vv[1] = { A };
      if (!hook_finite(vv, 1)) return cpu_profile_hook_leave(1); }
    /* ge.c zrange_ok, checked after a declining hook: the point draws nothing on either side. */
    if (persp && ((int)A->z < (int)s_ge->minz || (int)A->z > (int)s_ge->maxz)) return cpu_profile_hook_leave(1);
    const int textured = s_ge->tex_enable && !s_ge->clear && s_ge->tex_addr;
    const int spill = spill_column();
    const int forced = spill < FB_W && spill_pixel((int)A->x, (int)A->y, spill) ? GEGPU_FALLBACK_WIDE_STRIDE :
                       textured && ge_tex_mip_active(s_ge) ? GEGPU_FALLBACK_POINT : point_own_forced(A, persp);
    const int fb = fallback_hook_result(software_fallback_begin(forced));
    if (fb >= 0) return cpu_profile_hook_leave(fb);
    Batch b;
    if (!state_get(persp, 1, NULL, &b)) return cpu_profile_hook_leave(target_failed_fallback());
    if (!begin_target()) return cpu_profile_hook_leave(target_failed_fallback());
    const float x0 = truncf(A->x), y0 = truncf(A->y);   /* ge.c: (int)A->x, (int)A->y */
    const float z = A->z < 0.0f ? 0.0f : A->z > 65535.0f ? 65535.0f : (float)(uint16_t)A->z;
    const int use_fog = persp && s_ge->fog_enable && !s_ge->clear;
    const float fog = ((float)(use_fog ? (int)(line_clamp01(A->fog) * 256.0f) : 256) + 0.5f) / 256.0f;
    float u = 0.0f, v = 0.0f;
    if (textured) {
        u = A->u; v = A->v;
        if (persp) ge_tex_divide(A->proj, A->proj ? A->rq : A->rw, s_ge->tex_w, s_ge->tex_h, &u, &v);
        const int spanned = tex_span_hook(persp, 1, v, v, &b);
        if (spanned >= 0) return cpu_profile_hook_leave(spanned);
        batch_exact_texel(&b);
        const int linear = (s_ge->tex_filter >> 8) & 1u;   /* no footprint: magnification */
        u = point_texel_axis(u, linear);
        v = point_texel_axis(v, linear);
    }
    ensure_room(6);
    point_batch_place(&b, x0, y0);
    uint64_t vertex_started = cpu_profile_now();
    uint32_t first = s_nverts;
    memcpy(s_uv_box, k_uv_box_free, sizeof s_uv_box);
    put_vert(x0,        y0,        z, 1.0f, u, v, fog, A->r, A->g, A->b, A->a, A->highlight);
    put_vert(x0 + 1.0f, y0,        z, 1.0f, u, v, fog, A->r, A->g, A->b, A->a, A->highlight);
    put_vert(x0,        y0 + 1.0f, z, 1.0f, u, v, fog, A->r, A->g, A->b, A->a, A->highlight);
    put_vert(x0 + 1.0f, y0,        z, 1.0f, u, v, fog, A->r, A->g, A->b, A->a, A->highlight);
    put_vert(x0 + 1.0f, y0 + 1.0f, z, 1.0f, u, v, fog, A->r, A->g, A->b, A->a, A->highlight);
    put_vert(x0,        y0 + 1.0f, z, 1.0f, u, v, fog, A->r, A->g, A->b, A->a, A->highlight);
    cpu_profile_vertex_done(vertex_started, 6);
    append(&b, first, 6);
    point_batch_note(&b);
    movie_note_write(s_cur, movie_draw_samples(&b), 1, x0, y0, x0 + 1.0f, y0 + 1.0f);   /* #2111 */
    s_cnt_point++;
    return cpu_profile_hook_leave(1);
}

/* ---- CPU writes: invalidate overlapping textures; merge bytes into overlapping targets ---- */

/* Use the live indices. A new slot, upload or revalidation must affect the very next word. */
static int hook_vram_word_direct(uint32_t addr) {
    if (!s_ready || s_nbatch || g_ace_on) return 0;
    vram_pages_check("a word store");
    if (s_vram_page[vram_off(addr) >> VRAM_PAGE_SHIFT]) return 0;
    const uint32_t page = addr >> TEX_CLEAN_PAGE_SHIFT;
    if (tex_clean_pages(page, page)) {
        tex_pages_check(page, page, 1);
        s_cnt_word_clean++;
    } else if (s_tex_quiet[page] == s_tex_valid_gen) {
        tex_pages_check(page, page, 0);
        s_tmpl_ok = 0;
        s_cnt_word_quiet++;
    } else return 0;
    return 1;
}

static void hook_vram_dirty(uint32_t addr, uint32_t bytes) {
    if (!s_ready || !bytes) return;
    /* CPU HLE calls may use any PSP address alias (KSEG mirrors for RAM or the
     * mirrored 0x04xxxxxx VRAM aperture). Compare cache ranges in the same
     * physical namespace before deciding whether a texture is stale. The
     * target path below still uses vram_off(), because framebuffer targets are
     * indexed by their 2 MiB-local VRAM offset; depth surfaces and Ace's write
     * note take the canonical address too, so a store through the 0x04200000,
     * 0x04400000 or 0x04600000 view lands where a plain-view store would. */
    uint32_t canonical_addr = tex_canonical(addr);
    if (g_ace_on && is_vram(canonical_addr)) ace_note_vram_write(vram_off(canonical_addr), bytes);
    uint64_t dirty0 = canonical_addr, dirty1 = dirty0 + bytes;
    uint64_t page0 = dirty0 >> TEX_CLEAN_PAGE_SHIFT, page1 = (dirty1 - 1u) >> TEX_CLEAN_PAGE_SHIFT;
    int indexed = page1 < TEX_CLEAN_PAGES;
    int scan = 1;
    if (indexed && tex_clean_pages(page0, page1)) {
        tex_pages_check(page0, page1, 1);
        scan = 0;                          /* no entry reads these pages */
        s_cnt_tex_clean_skips++;
    } else if (indexed && tex_quiet_pages(page0, page1)) {
        tex_pages_check(page0, page1, 0);
        scan = 0;                          /* every entry reading them is already invalid */
        s_tmpl_ok = 0;
        s_cnt_tex_quiet_skips++;
    }
    uint64_t span0 = page0 << TEX_CLEAN_PAGE_SHIFT, span1 = (page1 + 1u) << TEX_CLEAN_PAGE_SHIFT;
    int span_touched = 0, span_valid = 0;
    for (int i = 0; scan && i < s_tex_n; i++) {
        TexEnt *e = &s_tex[i];
        if (!tex_ent_overlaps(e, span0, span1)) continue;
        span_touched = 1;
        /* A mip chain (#1373) is stale when any of its levels is written: the same
         * canonical comparison against each level's own source range. */
        if (tex_ent_overlaps(e, dirty0, dirty1)) {
            if (e->content_valid) {
                s_cnt_tex_invalidations++;
                e->content_valid = 0;
            }
            /* The cached state template carries this texture's descriptor, and a draw
             * with unchanged GE registers takes the template fast path in state_get
             * without consulting tex_get. The notified write therefore invalidates the
             * template as well as the entry (coherence selftest texture-dirty-same-state). */
            s_tmpl_ok = 0;
        }
        if (e->content_valid) span_valid = 1;
    }
    if (scan && indexed) {
        if (!span_touched) tex_clean_set(page0, page1, 1);
        else if (!span_valid)
            for (uint64_t p = page0; p <= page1; p++) s_tex_quiet[p] = s_tex_valid_gen;
    }
    if (!is_vram(canonical_addr)) return;
    uint32_t a0 = vram_off(canonical_addr);
    vram_pages_check("a CPU store");
    const uint32_t slots = vram_page_slots(a0, bytes);
    for (uint32_t i = 0, left = slots >> VRAM_PAGE_DEP; left; i++, left >>= 1) {
        DepthEnt *d = &s_deps[i];
        if (!(left & 1u) || !depth_span_overlaps(d, canonical_addr, bytes)) continue;
        int y0, y1;
        depth_access_rows(d, canonical_addr, bytes, &y0, &y1);
        depth_note_stored(d, y0, y1);
    }
    for (uint32_t i = 0, left = slots & ((1u << VRAM_PAGE_DEP) - 1u); left; i++, left >>= 1) {
        Target *t = &s_tgts[i];
        if (!(left & 1u) || !t->gpu_valid) continue;
        uint32_t flen = (uint32_t)tgt_span_bytes(t);
        if (a0 < t->fba + flen && t->fba < a0 + bytes) {
            /* Held until the GE next uses the target (target_sync_cpu_writes). A readback
             * already in flight holds the image from before this write: it must not copy
             * over the bytes the CPU has just written. */
            readback_discard_target(t);
            uint32_t lo = a0 > t->fba ? a0 : t->fba;
            uint32_t hi = a0 + bytes < t->fba + flen ? a0 + bytes : t->fba + flen;
            target_note_cpu_write(t, lo, hi);
            s_cnt_dirty++;
        }
    }
}

/* What a CPU read of the canonical VRAM span [addr, addr + bytes) must collect first (`off0` and
 * `off1` are its offsets from the start of VRAM). Each is an overlap of the span with a region,
 * so a span inside one that overlaps nothing overlaps nothing either (hook_vram_read_quiet). */
static int vram_read_meets_queued(uint64_t off0, uint64_t off1, uint32_t addr, uint32_t bytes) {
    if (!s_nbatch || !s_cur) return 0;
    const SnapRect q = pending_box();
    if (s_cur->used && s_cur->gpu_valid && target_box_hit(s_cur, q.x0, q.y0, q.x1, q.y1, off0, off1)) return 1;
    if (!s_cur->dep || !depth_span_overlaps(s_cur->dep, addr, bytes)) return 0;
    /* In any row: queued depth was drawn before the access, which depth_readback_access notes. */
    int moves = 0;
    for (uint32_t i = 0; i < s_nbatch && !moves; i++) moves = batch_moves_depth(&s_batch[i]);
    return moves;
}

static int vram_read_meets_drawn(const Target *t, uint64_t off0, uint64_t off1) {
    return t->used && t->gpu_valid && t->clean_gen != t->render_gen && target_drawn_hit(t, off0, off1);
}

/* An access inside the span of `d` has something to do: rows to read back, or read_back to set. */
static int vram_read_meets_depth(const DepthEnt *d, uint32_t addr, uint32_t bytes) {
    if (!d->used || !d->guest_dirty || !depth_span_overlaps(d, addr, bytes)) return 0;
    return !d->read_back || depth_owes_span(d, addr, bytes);
}

/* Another surface holds pixels or depth newer than guest VRAM in the span of `d`. */
static int depth_span_contested(const DepthEnt *d) {
    for (int i = 0; i < MAX_TGT; i++)
        if (vram_read_meets_drawn(&s_tgts[i], d->first - 0x04000000u, d->end - 0x04000000u)) return 1;
    for (int i = 0; i < MAX_DEP; i++)
        if (&s_deps[i] != d && depth_owes_span(&s_deps[i], d->first, d->end - d->first)) return 1;
    return 0;
}

/* Read back what a VRAM access inside the span of `d` needs: its rows. The rest is written before
 * anything is drawn over it (read_back), so every row goes now if another surface already holds
 * newer bytes there: its own write-back, which can come at any time, must land on top. A store into
 * a surface that is uploaded whole afterwards (depth_note_stored) needs every row. A second access
 * that finds rows owed with no depth drawn since the first takes the rest, so a scan of the buffer
 * costs two readbacks. */
static int depth_readback_access(DepthEnt *d, uint32_t addr, uint32_t bytes, int store) {
    int y0, y1;
    depth_access_rows(d, addr, bytes, &y0, &y1);
    const int whole = (store && (d->zstride != FB_W || d->guest_moved)) || (!d->read_back && depth_span_contested(d));
    if (!depth_rows_owed(d, whole ? 0 : y0, whole ? FB_H : y1)) {
        d->read_back = 1;
        return 1;
    }
    if (whole || d->read_back) { y0 = 0; y1 = FB_H; }
    const int ge = sr_rt_phase == SR_RT_PHASE_GE;   /* the display list's own access */
    return depth_readback_rows(d, y0, y1, store ? (ge ? DEPTH_RB_GE_WRITE : DEPTH_RB_CPU_STORE)
                                                : (ge ? DEPTH_RB_GE_READ : DEPTH_RB_CPU_LOAD), bytes);
}

/* A CPU access to VRAM needs pixels or depth only the lost device had (#5857). They are gone, so
 * the access goes on with the bytes guest VRAM holds, and the game's next frame draws them anew. A
 * refusal here would end the run (ge_vram_coherence_failure) before the graphics could be made
 * again. Said once for each loss. */
static int vram_access_after_loss(uint32_t addr, uint32_t bytes) {
    static unsigned s_said_loss;
    if (!sdl3vk_device_lost()) return 0;
    if (s_said_loss != sdl3vk_device_losses()) {
        s_said_loss = sdl3vk_device_losses();
        fprintf(stderr, "gegpu: the game reached for a picture that was lost with the graphics device "
                "(0x%08x, %u bytes); it gets what the PSP's own video memory holds\n", addr, bytes);
    }
    return 1;
}

static int hook_vram_read_current(uint32_t addr, uint32_t bytes);
static int hook_vram_read(uint32_t addr, uint32_t bytes) {
    return hook_vram_read_current(addr, bytes) || vram_access_after_loss(addr, bytes);
}

static int hook_vram_read_current(uint32_t addr, uint32_t bytes) {
    if (!s_ready || !bytes || s_span_decoding) return 1;
    uint64_t read0 = SR_PHYS(addr);
    uint64_t read1 = read0 + bytes;
    /* Offsets from the start of VRAM; a read below it wraps to where no target lies. */
    const uint64_t off0 = read0 - UINT64_C(0x04000000), off1 = read1 - UINT64_C(0x04000000);
    vram_pages_check("a CPU read");
    if (off0 < GEGPU_VRAM_BYTES && !vram_page_slots((uint32_t)off0, bytes)) return 1;
    if (vram_read_meets_queued(off0, off1, addr, bytes) && !submit_pending()) return 0;
    for (int i = 0; i < MAX_TGT; i++) {
        Target *t = &s_tgts[i];
        if (vram_read_meets_drawn(t, off0, off1) && !target_readback(t)) return 0;
    }
    for (int i = 0; i < MAX_DEP; i++) {
        DepthEnt *d = &s_deps[i];
        if (vram_read_meets_depth(d, addr, bytes) &&
            !depth_readback_access(d, addr, bytes, 0)) return 0;
    }
    return 1;
}

/* A texture read through a reordering view of VRAM is decoded in pieces of up to 64 bytes, each a CPU
 * read of its own. Where a depth buffer lies, its whole range is read once first: one depth readback. */
static void tex_view_read(uint32_t addr, uint32_t bytes) {
    if (!sr_vram_cpu_aperture(addr) || !(SR_PHYS(addr) & 0x00200000u)) return;
    uint64_t lo, hi;
    tex_source_range(addr, bytes, &lo, &hi);
    if (vram_page_slots(vram_off((uint32_t)lo), (uint32_t)(hi - lo)) >> VRAM_PAGE_DEP)
        (void)hook_vram_read((uint32_t)lo, (uint32_t)(hi - lo));   /* a failure stops the run at the decode's read */
}

/* Whether hook_vram_read(addr, bytes) would return at once: it submits nothing and reads nothing
 * back. Its tests are the same overlaps, on a state this function does not change. */
static int hook_vram_read_quiet(uint32_t addr, uint32_t bytes) {
    if (!s_ready || !bytes) return 1;
    const uint64_t off0 = SR_PHYS(addr) - UINT64_C(0x04000000), off1 = off0 + bytes;
    if (off0 < GEGPU_VRAM_BYTES && !vram_page_slots((uint32_t)off0, bytes)) return 1;
    if (vram_read_meets_queued(off0, off1, addr, bytes)) return 0;
    for (int i = 0; i < MAX_TGT; i++)
        if (vram_read_meets_drawn(&s_tgts[i], off0, off1)) return 0;
    for (int i = 0; i < MAX_DEP; i++)
        if (vram_read_meets_depth(&s_deps[i], addr, bytes)) return 0;
    return 1;
}

static int hook_vram_write_prepare_current(uint32_t addr, uint32_t bytes);
static int hook_vram_write_prepare(uint32_t addr, uint32_t bytes) {
    return hook_vram_write_prepare_current(addr, bytes) || vram_access_after_loss(addr, bytes);
}

static int hook_vram_write_prepare_current(uint32_t addr, uint32_t bytes) {
    if (!s_ready || !is_vram(addr)) return 1;
    if (s_nbatch && !submit_pending()) return 0;
    vram_pages_check("the preparation of a CPU store");
    if (!(vram_page_slots(vram_off(addr), bytes) >> VRAM_PAGE_DEP)) return 1;
    for (int i = 0; i < MAX_DEP; i++) {
        DepthEnt *d = &s_deps[i];
        if (d->used && d->guest_dirty && depth_span_overlaps(d, addr, bytes) &&
            !depth_readback_access(d, addr, bytes, 1)) return 0;
    }
    return 1;
}

static int hook_vram_pending(void) {
    if (s_nbatch) return 1;
    vram_pages_check("the pending query");
    for (uint32_t i = 0, left = s_slots_used; left; i++, left >>= 1) {
        if (!(left & 1u)) continue;
        if (i >= VRAM_PAGE_DEP) {
            if (s_deps[i - VRAM_PAGE_DEP].guest_dirty) return 1;
        } else if (s_tgts[i].gpu_valid && s_tgts[i].clean_gen != s_tgts[i].render_gen) return 1;
    }
    return 0;
}

/* ---- GE block transfer: GPU-side image blit ------------------------------------------------ */

/* Perform the block transfer as a vkCmdCopyImage between two framebuffer targets. Returns 1
 * on success (guest VRAM left stale for the destination, like any rendered-to target); 0
 * falls back to the CPU copy in ge.c (readback + memmove + dirty-invalidate). */
static int hook_xfer(uint32_t startdata) {
    if (!s_ready) return 0;
    uint32_t srcBase = (s_ge->xf_src & 0xFFFFF0u) | ((s_ge->xf_srcw & 0xFF0000u) << 8);
    uint32_t dstBase = (s_ge->xf_dst & 0xFFFFF0u) | ((s_ge->xf_dstw & 0xFF0000u) << 8);
    if (!is_vram(srcBase) || !is_vram(dstBase))
        return 0;                                       /* RAM endpoint: CPU path */
    uint32_t srcStride = s_ge->xf_srcw & 0x7F8u;
    uint32_t dstStride = s_ge->xf_dstw & 0x7F8u;
    uint32_t bpp = (startdata & 1) ? 4 : 2;
    Target *src = target_containing(vram_off(srcBase));
    Target *dst = target_containing(vram_off(dstBase));
    if (!src || !dst || src == dst || !src->gpu_valid) return 0;
    uint32_t bpp_s = src->fmt == 3 ? 4 : 2;
    /* raw-byte copy must match the converted RGBA images texel-for-texel */
    if (src->fmt != dst->fmt || bpp_s != bpp) return 0;
    if (src->stride != srcStride || dst->stride != dstStride) return 0;
    uint32_t soff = (vram_off(srcBase) - src->fba) / bpp;
    uint32_t doff = (vram_off(dstBase) - dst->fba) / bpp;
    uint32_t sx = (s_ge->xf_spos & 0x3FFu) + soff % src->stride;
    uint32_t sy = ((s_ge->xf_spos >> 10) & 0x3FFu) + soff / src->stride;
    uint32_t dx = (s_ge->xf_dpos & 0x3FFu) + doff % dst->stride;
    uint32_t dy = ((s_ge->xf_dpos >> 10) & 0x3FFu) + doff / dst->stride;
    uint32_t w = (s_ge->xf_size & 0x3FFu) + 1, h = ((s_ge->xf_size >> 10) & 0x3FFu) + 1;
    /* A row past either stride wraps into the next guest row (ge.c's copy, as the GE allows a
     * width above the stride), which the images do not hold beside it: the CPU path copies it. */
    if (sx + w > src->stride || dx + w > dst->stride || sx + w > FB_W || dx + w > FB_W ||
        sy + h > tgt_rows(src) || dy + h > tgt_rows(dst)) return 0;
    /* ge.c copies row after row, so a source that shares bytes with the destination is read partly
     * rewritten; the image copy would read it whole. */
    const VramBox from = vram_box(src->fba, src->stride, src->fmt, (int)sx, (int)sy, (int)(sx + w), (int)(sy + h));
    const VramBox to = vram_box(dst->fba, dst->stride, dst->fmt, (int)dx, (int)dy, (int)(dx + w), (int)(dy + h));
    if (target_box_meets(src, (int)sx, (int)sy, (int)(sx + w), (int)(sy + h), &to)) return 0;
    /* The transfer is the GE's next use of both targets: the CPU writes held for them come first,
     * so the copy reads the source's newer bytes and no held span is later patched from guest VRAM
     * over what it wrote. A failure leaves the target invalid: the CPU path copies guest VRAM. */
    if (!target_sync_cpu_writes(src) || !src->gpu_valid) return 0;
    if (!target_sync_cpu_writes(dst)) return 0;
    if (!dst->gpu_valid && !target_upload(dst)) return 0;   /* seed rows we don't overwrite */
    /* Queued batches were drawn before the copy. They go first when they draw to either target or over the
     * copied pixels, when they draw to a target that shares dst's bytes (they claim their box before the
     * copy does), or when they sample what the copy writes. */
    if ((s_nbatch && s_cur && (s_cur == src || s_cur == dst ||
                               (s_cur->fba < dst->fba + tgt_span_bytes(dst) &&
                                dst->fba < s_cur->fba + tgt_span_bytes(s_cur)))) ||
        queued_draws_meet(&from) || queued_samples_meet(&to)) {
        if (!submit_pending()) return 0;
    }
    /* The copy reads the newest pixels of its source box, and grows dst's drawn box as a draw does. The
     * write-backs reach the two images as held CPU writes, which they take before the copy. */
    if (!depth_before_colour(&from) || !depth_before_colour(&to) || !vram_box_settle(&from, src)) return 0;
    if (!depth_finish_under_target(dst)) return 0;
    if (!target_claim_box(dst, (int)dx, (int)dy, (int)(dx + w), (int)(dy + h))) return 0;
    if (!target_sync_cpu_writes(src) || !src->gpu_valid) return 0;
    if (!target_sync_cpu_writes(dst) || !dst->gpu_valid) return 0;
    if (!cmd_begin()) return 0;
    to_layout(s_cmd, src->img, VK_IMAGE_ASPECT_COLOR_BIT, &src->layout,
              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    to_layout(s_cmd, dst->img, VK_IMAGE_ASPECT_COLOR_BIT, &dst->layout,
              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy ic = {0};
    ic.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ic.srcSubresource.layerCount = 1;
    ic.dstSubresource = ic.srcSubresource;
    ic.srcOffset.x = (int32_t)(sx * (uint32_t)s_scale); ic.srcOffset.y = (int32_t)(sy * (uint32_t)s_scale);
    ic.dstOffset.x = (int32_t)(dx * (uint32_t)s_scale); ic.dstOffset.y = (int32_t)(dy * (uint32_t)s_scale);
    ic.extent.width = w * (uint32_t)s_scale; ic.extent.height = h * (uint32_t)s_scale; ic.extent.depth = 1;
    vkCmdCopyImage(s_cmd, src->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   dst->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
    to_layout(s_cmd, dst->img, VK_IMAGE_ASPECT_COLOR_BIT, &dst->layout,
              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    /* The same copy between the twins, at the twin's scale, when the source twin is in step. */
    int twin_copy = s_twin && src->timg && dst->timg && src->tgen == src->wgen;
#ifdef SR_TWIN_SELFTEST_SKIP_SITE_XFER
    (void)twin_copy;
#else
    if (twin_copy) {
        VkImageCopy tic = ic;
        tic.srcOffset.x = (int32_t)(sx * (uint32_t)s_tscale); tic.srcOffset.y = (int32_t)(sy * (uint32_t)s_tscale);
        tic.dstOffset.x = (int32_t)(dx * (uint32_t)s_tscale); tic.dstOffset.y = (int32_t)(dy * (uint32_t)s_tscale);
        tic.extent.width = w * (uint32_t)s_tscale; tic.extent.height = h * (uint32_t)s_tscale;
        to_layout(s_cmd, src->timg, VK_IMAGE_ASPECT_COLOR_BIT, &src->tlayout,
                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        to_layout(s_cmd, dst->timg, VK_IMAGE_ASPECT_COLOR_BIT, &dst->tlayout,
                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdCopyImage(s_cmd, src->timg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       dst->timg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &tic);
        to_layout(s_cmd, dst->timg, VK_IMAGE_ASPECT_COLOR_BIT, &dst->tlayout,
                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        to_layout(s_cmd, src->timg, VK_IMAGE_ASPECT_COLOR_BIT, &src->tlayout,
                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        s_cnt_twin_copies++;
    }
    twin_note_write(&dst->wgen, &dst->tgen, twin_copy, "a block transfer the twins could not repeat");
#endif
    if (!cmd_submit_wait(SR_PERF_GE_TRANSFER_BLIT)) return 0;
    dst->render_gen++; dst->cseq = ++s_write_seq;                       /* content changed (snapshot/present tracking) */
    target_note_drawn(dst, (int)dx, (int)dy, (int)(dx + w), (int)(dy + h));
    movie_note_write(dst, 0, 0, (float)dx, (float)dy, (float)(dx + w), (float)(dy + h));
    if (g_ace_on) ace_note_target_draw(dst->fba);
    sr_vram_mark_renderer_pending();
    dst->lru = s_lru++;
    s_cnt_xferblit++;
    return 1;
}

int gegpu_capture_materialize(void) {
    ge_thread_gate(GE_THREAD_WAIT_PRESENT);
    if (!s_ready) return 1;
    if (!submit_pending()) return 0;
    if (!cmd_drain(GEGPU_BOUNDARY_READBACK)) return 0;
    for (int i = 0; i < MAX_TGT; i++)
        if (s_tgts[i].used && s_tgts[i].gpu_valid && !target_readback(&s_tgts[i])) return 0;
    for (int i = 0; i < MAX_DEP; i++)
        if (s_deps[i].used && !depth_readback_to_guest(&s_deps[i])) return 0;
    return 1;
}

int gegpu_replay_reset(void) {
    ge_thread_gate(GE_THREAD_WAIT_STATE);
    if (!s_ready) return 1;
    if (!submit_pending()) return 0;
    if (!cmd_drain(GEGPU_BOUNDARY_LIFETIME)) return 0;
    readback_poll();
    for (int i = 0; i < READBACK_FRAMES; i++)
        if (s_readback[i].pending && readback_finish(&s_readback[i], 1, 0) < 0) return 0;
    for (int i = 0; i < MAX_TGT; i++) {
        s_tgts[i].gpu_valid = 0;
        s_tgts[i].clean_gen = 0;
        s_tgts[i].draw_x0 = s_tgts[i].draw_y0 = s_tgts[i].draw_x1 = s_tgts[i].draw_y1 = 0;
        s_tgts[i].drawn.n = 0;
    }
    for (int i = 0; i < MAX_DEP; i++) {
        s_deps[i].cpu_dirty = 1;
        memset(&s_deps[i].image_has, 0, sizeof s_deps[i].image_has);
    }
    for (int i = 0; i < s_tex_n; i++) s_tex[i].content_valid = 0;
    s_cur = NULL;
    s_snap_src = NULL;
    s_snap_srcgen = 0;
    s_tsnap_src = NULL;
    s_tmpl_ok = 0;
    return 1;
}

void gegpu_replay_stats_reset(void) {
    memset(&s_replay_stats, 0, sizeof(s_replay_stats));
    memset(&s_cpu_profile_stats, 0, sizeof(s_cpu_profile_stats));
    s_cpu_profile_hook_depth = 0;
    s_cpu_profile_stats.enabled = s_cpu_profile;
}

void gegpu_replay_stats_get(GeGpuReplayStats *out) {
    if (out) *out = s_replay_stats;
}

void gegpu_fallback_counts(GeGpuFallbackCounts *out) {
    if (!out) return;
    ge_thread_gate(GE_THREAD_WAIT_PRESENT);
    memset(out, 0, sizeof(*out));
    if (!s_ready) return;
    out->ready = 1;
    out->gpu_prims = (uint32_t)(s_cnt_tri + s_cnt_spr + s_cnt_line + s_cnt_point + s_cnt_tnl_tris);
    for (int i = 0; i < GEGPU_FALLBACK_REASONS; i++) {
        out->sw_prims[i] = s_fallback_sw_prims[i];
        out->readbacks[i] = s_replay_stats.fallback_readbacks[i];
    }
}

int gegpu_target_memory_failed(void) {
    return atomic_load_explicit(&s_target_memory_failed, memory_order_acquire);
}

void gegpu_color_test_counts(GeGpuColorTestCounts *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!s_ready) return;
    for (int i = 0; i < GEGPU_CTEST_CAUSES; i++) {
        out->sw_prims[i] = s_ctest_sw_prims[i];
        out->readbacks[i] = s_replay_stats.color_test_readbacks[i];
    }
}

/* Cumulative SR_GPU_STATS replay counters for the perf CSV (perf.c samples this once per
 * interval).  Only the per-interval counts are exported; see SrPerfGpuReplayCounter. */
static void gpu_replay_snapshot(uint64_t out[SR_PERF_GPU_REPLAY_COUNT]) {
    GeGpuReplayStats s;
    gegpu_replay_stats_get(&s);
    out[SR_PERF_GPU_QUEUE_SUBMITS] = s.queue_submits;
    out[SR_PERF_GPU_BATCHES] = s.batches;
    out[SR_PERF_GPU_DRAWS] = s.draws;
    out[SR_PERF_GPU_SNAPSHOT_REQUESTS] = s.snapshot_requests;
    out[SR_PERF_GPU_SNAPSHOT_COPIES] = s.snapshot_copies;
    out[SR_PERF_GPU_UPLOAD_RING_RESERVATIONS] = s.upload_ring_reservations;
    out[SR_PERF_GPU_UPLOAD_RING_BYTES] = s.upload_ring_bytes;
    out[SR_PERF_GPU_UPLOAD_RING_WRAPS] = s.upload_ring_wraps;
    out[SR_PERF_GPU_UPLOAD_RING_FALLBACKS] = s.upload_ring_fallbacks;
    out[SR_PERF_GPU_SNAPSHOT_COPY_PX] = s.snapshot_copy_px;
    out[SR_PERF_GPU_FALLBACK_PRIMS] = s.fallback_prims;
    out[SR_PERF_GPU_STENCIL_SPLITS] = s.stencil_splits;
    for (int i = 0; i < GEGPU_FALLBACK_REASONS; i++)
        out[SR_PERF_GPU_FALLBACK_STENCIL + i] = s.fallback_readbacks[i];
}

void gegpu_cpu_profile_stats_get(GeGpuCpuProfileStats *out) {
    if (out) *out = s_cpu_profile_stats;
}

/* ---- GE sync points ------------------------------------------------------------------------ */

void gegpu_flush(const char *reason) {
    if (!s_ready) return;
    readback_poll();
    if (reason && strcmp(reason, "listend") == 0) { stats_tick(); return; }
    if (reason && strcmp(reason, "xfersrc") == 0) {
        /* GE block transfer is about to READ guest memory: materialize any GPU-resident
         * target overlapping the source rows into guest VRAM (the transfer itself runs on
         * the CPU in ge.c; the destination range is invalidated via vram_dirty after). */
        submit_pending();
        uint32_t srcBase = (s_ge->xf_src & 0xFFFFF0u) | ((s_ge->xf_srcw & 0xFF0000u) << 8);
        if (!is_vram(srcBase)) return;
        uint32_t srcStride = s_ge->xf_srcw & 0x7F8u;
        uint32_t srcY = (s_ge->xf_spos >> 10) & 0x3FFu;
        uint32_t h = ((s_ge->xf_size >> 10) & 0x3FFu) + 1;
        uint32_t a0 = vram_off(srcBase);
        uint32_t bytes = (srcY + h) * (srcStride ? srcStride : 512u) * 4u;  /* conservative */
        for (int i = 0; i < MAX_TGT; i++) {
            Target *t = &s_tgts[i];
            if (t->used && t->gpu_valid) (void)target_readback_span(t, a0, bytes);
        }
        return;
    }
    submit_pending();
}

/* Present: hand the GPU image straight to the swapchain. Returns 0 if this address is
 * not GPU-resident (CPU-written movie frames, pre-GPU content) — caller uses the
 * guest-VRAM path. */
/* The image the presenter shows for a target, as target_prepare_present chose it: the host twin
 * when it is on and in step (with supersampling, its resolve at the render scale), otherwise the
 * authentic image guest VRAM is committed from. */
static VkImage present_image(const Target *t) {
    return t->tshow ? (s_ssaa > 1 ? t->rimg : t->timg) : t->img;
}

static int present_scale(const Target *t) {
    return t->tshow && s_ssaa == 1 ? s_tscale : s_scale;
}

#ifdef SR_GPU_COHERENCE_SELFTEST
/* The layout field of present_image(t) (the selftest reads the shown image through it). */
static VkImageLayout *present_layout(Target *t) {
    return t->tshow ? (s_ssaa > 1 ? &t->rlayout : &t->tlayout) : &t->layout;
}
#endif

/* ---- widescreen Fill: the presented picture (#1881) -------------------------------------------
 * With Fill on, gegpu_present shows one (480 + 2D) x 272 image at the shown image's scale: the
 * left wing (canvas columns [0, D)), the frame's 480 columns, then the right wing (canvas columns
 * [D, 2D)). The presenter, its upscaler and captures treat it as one picture, so the wings are
 * scaled and filtered exactly as the frame is. Wings the shown frame did not draw
 * (ge_wide_drawn) are black, never an earlier frame's. Host-only: guest VRAM, the target and the
 * canvases are only read. Blits copy 1:1 with nearest filtering, so a twin in another colour
 * format than the canvases' RGBA8 still converts exactly. */
static VkImage        s_wide_img;
static VkDeviceMemory s_wide_mem;
static VkImageLayout  s_wide_layout;
static uint32_t       s_wide_w, s_wide_h;
static int            s_wide_limited;

/* Both wings have the same width, in groups of four guest pixels (ge_wide_set_wing). */
static int wide_wing_limit(int scale) {
    const uint32_t cols = s_image_limit / (uint32_t)scale;
    return cols > DRAW_W ? (int)((cols - DRAW_W) / 2u & ~3u) : 0;
}
static unsigned long  s_cnt_wide_present = 0, s_cnt_wide_black = 0;

static void wide_image_free(int wait_presents) {
    if (s_wide_img || s_wide_mem) (void)cmd_drain(GEGPU_BOUNDARY_LIFETIME);
    if (s_wide_img && wait_presents) (void)sdl3vk_wait_image((void *)s_wide_img);
    if (s_wide_img) vkDestroyImage(s_dev, s_wide_img, NULL);
    if (s_wide_mem) vkFreeMemory(s_dev, s_wide_mem, NULL);
    s_wide_img = VK_NULL_HANDLE;
    s_wide_mem = VK_NULL_HANDLE;
    s_wide_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    s_wide_w = s_wide_h = 0;
}

static void wide_blit(VkImage src, int32_t sx0, int32_t sx1, int32_t dx0, int32_t h) {
    VkImageBlit b;
    memset(&b, 0, sizeof b);
    b.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.srcSubresource.layerCount = 1;
    b.dstSubresource = b.srcSubresource;
    b.srcOffsets[0].x = sx0;               b.srcOffsets[1].x = sx1;
    b.srcOffsets[1].y = h;                 b.srcOffsets[1].z = 1;
    b.dstOffsets[0].x = dx0;               b.dstOffsets[1].x = dx0 + (sx1 - sx0);
    b.dstOffsets[1].y = h;                 b.dstOffsets[1].z = 1;
    vkCmdBlitImage(s_cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s_wide_img,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_NEAREST);
}

/* The Fill picture for target t shown as display framebuffer fbaddr, ready in
 * TRANSFER_SRC_OPTIMAL on the GE chain (submitted ahead of the presenter's work), or NULL when
 * Fill is off or the picture cannot be made: the frame is then presented alone. */
static VkImage wide_compose(Target *t, uint32_t fbaddr, int *out_w, int *out_h) {
    const int wing = ge_wide_wing();
    if (wing <= 0) return VK_NULL_HANDLE;
    const int sc = present_scale(t), limit = wide_wing_limit(sc);
    const int d = wing < limit ? wing : limit;
    if (d < wing && !s_wide_limited) {
        fprintf(stderr, "gegpu: Fill width limited to %d pixels (device limit %u)\n", (DRAW_W + 2 * d) * sc,
                s_image_limit);
        s_wide_limited = 1;
    }
    if (!d) return VK_NULL_HANDLE;
    const uint32_t w = (uint32_t)(DRAW_W + 2 * d) * (uint32_t)sc, h = (uint32_t)FB_H * (uint32_t)sc;
    if (!s_wide_img || s_wide_w != w || s_wide_h != h) {
        wide_image_free(1);
        if (!make_image(w, h, VK_FORMAT_R8G8B8A8_UNORM,
                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                        VK_IMAGE_USAGE_SAMPLED_BIT,
                        &s_wide_img, &s_wide_mem)) {
            static int reported = 0;
            if (!reported) {
                reported = 1;
                fprintf(stderr, "gegpu: no %ux%u Fill picture; the frame is presented without wings\n",
                        w, h);
            }
            wide_image_free(0);
            return VK_NULL_HANDLE;
        }
        s_wide_w = w;
        s_wide_h = h;
    }
    /* The canvas of this frame: ge.c drew wings since its last clear, and this backend's canvas
     * holds that clear's epoch. Canvases are at s_scale; a shown image at another scale gets
     * black wings. */
    const uint32_t fb = 0x04000000u | (fbaddr & 0x001FFFFFu);
    WingEnt *wg = NULL;
    if (ge_wide_drawn(fb) && sc == s_scale) {
        const uint32_t epoch = ge_wide_epoch(fb);
        for (int i = 0; i < MAX_WING; i++)
            if (s_wings[i].used && s_wings[i].fb == fb && s_wings[i].epoch == epoch) wg = &s_wings[i];
    }
    if (wg && s_nwbatch && !submit_pending()) return VK_NULL_HANDLE;
    if (!cmd_batch_begin(0)) return VK_NULL_HANDLE;
    to_layout(s_cmd, s_wide_img, VK_IMAGE_ASPECT_COLOR_BIT, &s_wide_layout,
              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    const int32_t dw = (int32_t)(d * sc), cw = (int32_t)(DRAW_W * sc);
    if (wg) {
        to_layout(s_cmd, wg->t.img, VK_IMAGE_ASPECT_COLOR_BIT, &wg->t.layout,
                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        /* The two wings meet at the original width. Keep the columns nearest the frame. */
        const int32_t mid = wing * sc;
        wide_blit(wg->t.img, mid - dw, mid, 0, (int32_t)h);
        wide_blit(wg->t.img, mid, mid + dw, dw + cw, (int32_t)h);
    } else {
        /* The centre is blitted after the clear: order the two writes. */
        VkClearColorValue black = {{0.0f, 0.0f, 0.0f, 1.0f}};
        VkImageSubresourceRange rng = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdClearColorImage(s_cmd, s_wide_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &rng);
        VkImageMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        mb.oldLayout = mb.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        mb.srcQueueFamilyIndex = mb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        mb.image = s_wide_img;
        mb.subresourceRange = rng;
        vkCmdPipelineBarrier(s_cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, NULL, 0, NULL, 1, &mb);
        s_cnt_wide_black++;
    }
    wide_blit(present_image(t), 0, cw, dw, (int32_t)h);
    to_layout(s_cmd, s_wide_img, VK_IMAGE_ASPECT_COLOR_BIT, &s_wide_layout,
              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    if (!cmd_batch_record(SR_PERF_GE_TARGET_READBACK_TRANSITION) || !cmd_batch_flush())
        return VK_NULL_HANDLE;
    s_cnt_wide_present++;
    *out_w = (int)w;
    *out_h = (int)h;
    return s_wide_img;
}

#ifdef SR_GPU_COHERENCE_SELFTEST
/* The Fill picture gegpu_present would show for fbaddr, at guest resolution (the top-left
 * device pixel of each guest pixel), (480 + 2D) x 272 RGBA8 words; 0 when Fill is off or no
 * picture was made. Read in two row halves so the staging buffer always holds them. */
static int gegpu_wide_present_read(uint32_t fbaddr, int fmt, uint32_t stride, uint32_t *rgba, int *cols) {
    if (!s_ready || !rgba || !is_vram(fbaddr)) return 0;
    ge_wide_note_display(fbaddr);
    Target *t = target_color_acquire(vram_off(fbaddr), stride ? stride : 512u, (uint32_t)fmt, 1);
    if (!t || !t->gpu_valid || !target_prepare_present(t)) return 0;
    int w = 0, h = 0;
    if (!wide_compose(t, fbaddr, &w, &h)) return 0;
    const int sc = present_scale(t);
    const uint32_t gw = (uint32_t)(w / sc);
    for (uint32_t y0 = 0; y0 < FB_H; y0 += FB_H / 2) {
        if (!cmd_begin()) return 0;
        VkBufferImageCopy c[FB_H / 2];
        memset(c, 0, sizeof c);
        for (uint32_t i = 0; i < FB_H / 2; i++) {
            c[i].bufferOffset = (VkDeviceSize)i * (uint32_t)w * 4u;
            c[i].imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            c[i].imageSubresource.layerCount = 1;
            c[i].imageOffset.y = (int32_t)((y0 + i) * (uint32_t)sc);
            c[i].imageExtent.width = (uint32_t)w;
            c[i].imageExtent.height = 1;
            c[i].imageExtent.depth = 1;
        }
        vkCmdCopyImageToBuffer(s_cmd, s_wide_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s_xfer,
                               FB_H / 2, c);
        if (!cmd_submit_wait(SR_PERF_GE_TARGET_READBACK_TRANSITION)) return 0;
        const uint32_t *src = (const uint32_t *)s_xfer_map;
        for (uint32_t i = 0; i < FB_H / 2; i++)
            for (uint32_t x = 0; x < gw; x++)
                rgba[(y0 + i) * gw + x] = src[i * (uint32_t)w + x * (uint32_t)sc];
    }
    *cols = (int)gw;
    return 1;
}
#endif

int gegpu_present(uint32_t fbaddr, int fmt, uint32_t stride) {
    ge_thread_gate(GE_THREAD_WAIT_PRESENT);
    {
        static int dbg = -1;
        if (dbg < 0) dbg = getenv("SR_GPU_PRESENT_DBG") ? 1 : 0;
        if (dbg) fprintf(stderr, "GEGPU_PRESENT[%llu]: fbaddr=0x%08x fmt=%d stride=%u s_ready=%d\n",
            (unsigned long long)s_cnt_present_gpu + s_cnt_present_cpu, fbaddr, fmt, stride, s_ready);
    }
    if (!s_ready) return GEGPU_PRESENT_NOT_RESIDENT;
    readback_poll();
    tex_dump_collect();   /* the texture dump's finished files, counted (no wait; nothing when none is out) */
    tex_xs_retire_collect();   /* retired scaled copies the GPU is done with (no wait; nothing when none) */
    (void)tex_retire_collect();   /* and a step of the textures evicted from the cache */
    /* Fill keeps a canvas for each of the last two display buffers (no effect while it is off). */
    ge_wide_note_display(fbaddr);
    /* Display buffers in main RAM (movie frames, CPU-composed screens) are never
     * GPU-resident; folding them into the VRAM window could alias a real target. */
    if (!is_vram(fbaddr)) { s_cnt_present_cpu++; return GEGPU_PRESENT_NOT_RESIDENT; }
    uint32_t fba = vram_off(fbaddr);
    /* The display shows guest bytes, so the pixels that a target at another address holds of them are
     * written back, which also brings them to this address's target. */
    const VramBox screen = vram_box(fba, stride ? stride : 512u, (uint32_t)fmt, 0, 0, DRAW_W, FB_H);
    if ((queued_draws_meet(&screen) && !submit_pending()) ||
        !depth_before_colour(&screen) || !vram_box_settle(&screen, target_find_by_fba(fba)))
        return GEGPU_PRESENT_TARGET_FAILED;
    /* A display buffer too near the end of VRAM for 272 rows shows rows the target does not hold
     * (target_rows): the CPU presents it from guest VRAM, as before targets there were made, once
     * what the GPU drew there is written back. */
    if (target_rows(fba, stride ? stride : 512u, (uint32_t)fmt) < FB_H) {
        Target *near_end = target_find_by_fba(fba);
        if (near_end && near_end->gpu_valid && !target_readback(near_end)) return GEGPU_PRESENT_TARGET_FAILED;
        s_cnt_present_cpu++;
        return GEGPU_PRESENT_NOT_RESIDENT;
    }
    Target *t = target_color_acquire(fba, stride ? stride : 512u, (uint32_t)fmt, 1);
    if (!t || !t->gpu_valid || (int)t->fmt != (fmt & 3)) {
        { static int n = 0; if (n < 3 || getenv("SR_GPU_PRESENT_DBG"))
            fprintf(stderr, "GEGPU_PRESENT[%llu]: EARLY-EXIT t=%p gpu_valid=%d fmt=%d/%d\n",
                (unsigned long long)s_cnt_present_gpu + s_cnt_present_cpu, (void*)t, t ? t->gpu_valid : -1,
                t ? (int)t->fmt : -1, fmt & 3); n++; }
        s_cnt_present_cpu++; return GEGPU_PRESENT_NOT_RESIDENT; }
    /* A GPU-valid target that cannot be prepared may hold the frame's newest pixels, which
     * then exist only in its image. Report it apart from the NOT_RESIDENT declines, where no
     * target owns a newer frame, so gui_present syncs guest VRAM only for this code (issue #827). */
    if (!target_prepare_present(t)) return GEGPU_PRESENT_TARGET_FAILED;
    /* A movie frame (#2111) goes to the movie upscaler, as a CPU-presented frame does. */
    sdl3vk_set_present_movie(movie_frame(t) != 0);
    s_cnt_present_gpu++;
    ts_note_present();
    stats_tick();
    VkImage shown = present_image(t);
    /* Keyed by the shown image: gui.c takes the HUD mask by the image it shows, which is the
     * twin (or its supersampling resolve) while the twin is shown. The authentic depth matches it:
     * the shown image is at the render scale (s_tscale == s_scale without supersampling). */
    if (g_ace_hud_on) {
        const DepthEnt *dep = t->dep_drawn ? t->dep : NULL;
        ace_hud_present((int)(t - s_tgts), shown, dep ? dep->img : VK_NULL_HANDLE,
                        dep ? dep->layout : VK_IMAGE_LAYOUT_UNDEFINED, (int)SCL_W, (int)SCL_H,
                        dep ? dep->hud_zgen : 0u);
    }
    int show_w = DRAW_W * present_scale(t), show_h = FB_H * present_scale(t);
    VkImage wide = wide_compose(t, fbaddr, &show_w, &show_h);
    int pr = sdl3vk_present_image_ex((void *)(wide ? wide : shown), show_w, show_h);
    /* The frame was shown: its next draw begins a new frame, which clears its canvas first.
     * Presenting it again before then keeps its wings. */
    if (pr == GEGPU_PRESENT_SHOWN) ge_wide_shown(fbaddr);
    if (pr == GEGPU_PRESENT_SHOWN && t->tshow && s_ssaa > 1) ace_confirm(ACE_FEATURE_SSAA);
    /* Only SDL's -1 is remapped: it is a present that failed after the target was prepared, so
     * the target's newest pixels may exist only in its image. SDL's 0 (user close), 1 (shown)
     * and 2 (display busy) are GEGPU_PRESENT_WINDOW_CLOSED, GEGPU_PRESENT_SHOWN and
     * GEGPU_PRESENT_DISPLAY_BUSY and pass through unchanged. */
    if (pr == -1) return GEGPU_PRESENT_TARGET_FAILED;
    return pr;
}

/* Explicit snapshot boundary. Ordinary presentation remains asynchronous; callers that
 * are about to publish a guest-VRAM dump use this target-scoped operation to settle only
 * the framebuffer described by the display controller. */
int gegpu_sync_guest_fb(const GeGpuFbDescriptor *desc) {
    ge_thread_gate(GE_THREAD_WAIT_PRESENT);
    GeGpuFbSpan span;
    const char *why = NULL;
    if (!gegpu_validate_guest_fb_descriptor(desc, &span, &why)) {
        fprintf(stderr, "gegpu: snapshot sync refused: %s (addr=0x%08x fmt=%u stride=%u %ux%u)\n",
                why ? why : "invalid descriptor",
                desc ? desc->addr : 0u, desc ? desc->format : 0u,
                desc ? desc->stride : 0u, desc ? desc->width : 0u,
                desc ? desc->height : 0u);
        return GEGPU_SYNC_FAILED;
    }
    if (!s_ready) return GEGPU_SYNC_NO_TARGET;
    if (!span.in_vram) return GEGPU_SYNC_NO_TARGET;

    Target *t = NULL;
    for (int i = 0; i < MAX_TGT; i++) {
        if (s_tgts[i].used && s_tgts[i].fba == span.vram_offset) {
            t = &s_tgts[i];
            break;
        }
    }
    if (!t) return GEGPU_SYNC_NO_TARGET;
    if (t->stride != desc->stride || t->fmt != desc->format) {
        fprintf(stderr,
                "gegpu: snapshot sync refused: target at 0x%08x has stride=%u fmt=%u "
                "but caller described stride=%u fmt=%u\n",
                desc->addr, t->stride, t->fmt, desc->stride, desc->format);
        return GEGPU_SYNC_FAILED;
    }

    unsigned long long failures_before = s_readback_commit_failures;
    readback_poll();
    if (!t->gpu_valid) {
        if (t->clean_gen == t->render_gen &&
            s_readback_commit_failures == failures_before)
            return GEGPU_SYNC_NO_TARGET;
        fprintf(stderr,
                "gegpu: snapshot sync refused: target at 0x%08x has uncommitted content "
                "(clean_gen=%llu render_gen=%llu)\n",
                desc->addr, (unsigned long long)t->clean_gen,
                (unsigned long long)t->render_gen);
        return GEGPU_SYNC_FAILED;
    }

    uint64_t want = t->render_gen;
    if (!target_readback(t)) return GEGPU_SYNC_FAILED;
    if (t->render_gen > want) want = t->render_gen;
    if (t->clean_gen != want || s_readback_commit_failures != failures_before) {
        fprintf(stderr,
                "gegpu: snapshot sync incomplete for 0x%08x clean_gen=%llu want=%llu failures=%llu\n",
                desc->addr, (unsigned long long)t->clean_gen,
                (unsigned long long)want,
                s_readback_commit_failures - failures_before);
        return GEGPU_SYNC_FAILED;
    }
    return GEGPU_SYNC_OK;
}

/* ---- init ----------------------------------------------------------------------------------- */

/* ge.c's wing hooks (ge_shared.h): hook_tri and hook_sprite record the primitive into the
 * canvas while s_wing_dst is set. */
static int wing_begin(uint32_t fb, int x0, int x1) {
    if (!s_ready || x0 < 0 || x1 < x0 || x1 >= (int)FB_W) return 0;
    WingEnt *w = wing_get(fb);
    if (!w) { wing_drop(-2); return 0; }
    s_wing_dst = w; s_wing_x0 = x0; s_wing_x1 = x1;
    return 1;
}

/* Each returns 1 only when the primitive was recorded into the canvas (s_cnt_wing counts
 * recordings), so ge.c marks a canvas drawn only for a real draw. */
static int hook_wing_tri(uint32_t fb, int x0, int x1,
                         const GeVtx *a, const GeVtx *b, const GeVtx *c, int persp) {
    if (!wing_begin(fb, x0, x1)) return 0;
    const unsigned long recorded = s_cnt_wing;
    (void)hook_tri(a, b, c, persp);
    s_wing_dst = NULL;
    return s_cnt_wing != recorded;
}

static int hook_wing_sprite(uint32_t fb, int x0, int x1,
                            const GeVtx *p0, const GeVtx *p1, int persp) {
    if (!wing_begin(fb, x0, x1)) return 0;
    const unsigned long recorded = s_cnt_wing;
    (void)hook_sprite(p0, p1, persp);
    s_wing_dst = NULL;
    return s_cnt_wing != recorded;
}

int gegpu_wide_read(uint32_t fb, uint32_t *rgba) {
    if (!s_ready || !rgba) return 0;
    WingEnt *w = NULL;
    for (int i = 0; i < MAX_WING; i++)
        if (s_wings[i].used && s_wings[i].fb == fb) { w = &s_wings[i]; break; }
    if (!w || !submit_pending() || !cmd_begin()) return 0;
    to_layout(s_cmd, w->t.img, VK_IMAGE_ASPECT_COLOR_BIT, &w->t.layout,
              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    cmd_copy_readback(s_cmd, w->t.img, VK_IMAGE_ASPECT_COLOR_BIT, s_xfer, 4u);
    if (!cmd_submit_wait(SR_PERF_GE_TARGET_READBACK_TRANSITION)) return 0;
    const uint32_t *src = (const uint32_t *)s_xfer_map;
    for (uint32_t y = 0; y < FB_H; y++)
        for (uint32_t x = 0; x < FB_W; x++)
            rgba[y * FB_W + x] = src[y * readback_row_step() * SCL_W + x * (uint32_t)s_scale];
    return 1;
}

void gegpu_wide_counts(unsigned long *drawn, unsigned long *dropped) {
    if (drawn) *drawn = s_cnt_wing;
    if (dropped) *dropped = s_cnt_wing_drop;
}

static const GeGpuHooks k_hooks = {
    hook_tri, hook_sprite, hook_line, hook_point, gegpu_flush, hook_vram_dirty, hook_xfer,
    gegpu_capture_materialize, hook_vram_read, hook_vram_write_prepare, hook_vram_pending,
    hook_tnl_prim, hook_wing_tri, hook_wing_sprite, hook_vram_read_quiet,
    hook_depth_written,
    hook_ram_prepare, hook_ram_release, hook_vram_word_direct,
};

/* Supersampling's size check (ENHANCEMENT_CONTRACT.md 10.21). SSAA_EST_TARGETS is the render
 * targets the estimate counts: a title's two display buffers and two others. The bytes a factor
 * holds: those targets' twins with their depth twins, the twin snapshot, their resolve images at
 * the render scale and, at 4x, the halving step. An estimate: a title with more live targets uses
 * more, and a twin that later cannot be allocated turns the twin off with its own message. */
#define SSAA_EST_TARGETS 4u
static uint64_t ssaa_bytes(int scale, int f, unsigned depth_bpp) {
    const uint64_t base = (uint64_t)FB_W * (uint64_t)scale * (uint64_t)FB_H * (uint64_t)scale;
    const uint64_t px = base * (uint64_t)f * (uint64_t)f;
    uint64_t bytes = px * ((uint64_t)SSAA_EST_TARGETS * (4u + depth_bpp) + 4u) + base * 4u * SSAA_EST_TARGETS;
    if (f == 4) bytes += base * 4u * 4u;
    return bytes;
}

/* The largest factor of `want` (4, then 2) whose twin fits: sides within `max_dim`, shader depth
 * within `range`, ssaa_bytes within `budget`. 1 when neither fits. `why` gets the reason it did not fit
 * (empty when it did) and, when nothing fits, the reason the last factor tried did not. */
static int ssaa_choose(int want, int scale, uint32_t max_dim, uint64_t budget, unsigned depth_bpp,
                       uint64_t range, char *why, size_t cap) {
    if (cap) why[0] = '\0';
    char last[160] = "";
    for (int f = want; f > 1; f /= 2) {
        const uint32_t w = (uint32_t)FB_W * (uint32_t)(scale * f), h = (uint32_t)FB_H * (uint32_t)(scale * f);
        const uint64_t need = ssaa_bytes(scale, f, depth_bpp);
        const char *no = NULL;
        char buf[160];
        if (w > max_dim || h > max_dim) {
            snprintf(buf, sizeof(buf), "%dx at render scale %dx needs %ux%u images, and this GPU's "
                     "largest is %u", f, scale, w, h, max_dim);
            no = buf;
        } else if ((uint64_t)w * h * 2u > range) {
            snprintf(buf, sizeof(buf), "%dx at render scale %dx needs %llu bytes for shader depth, "
                     "over the %llu byte range", f, scale, (unsigned long long)w * h * 2u,
                     (unsigned long long)range);
            no = buf;
        } else if (need > budget) {
            snprintf(buf, sizeof(buf), "%dx at render scale %dx needs about %llu MB of GPU memory, "
                     "over the %llu MB budget", f, scale, (unsigned long long)(need >> 20),
                     (unsigned long long)(budget >> 20));
            no = buf;
        }
        if (!no) return f;
        if (f == want && cap) snprintf(why, cap, "%s", no);
        else snprintf(last, sizeof(last), "%s", no);
    }
    /* Nothing fits: the reason names every factor tried, the request's first. */
    if (cap && last[0]) {
        const size_t n = strlen(why);
        if (n + 2u < cap) snprintf(why + n, cap - n, "; %s", last);
    }
    return 1;
}

/* The device's largest device-local heap, in bytes (0 when it reports none). */
static uint64_t device_local_heap(void) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(s_pdev, &mp);
    uint64_t best = 0;
    for (uint32_t i = 0; i < mp.memoryHeapCount; i++)
        if ((mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && mp.memoryHeaps[i].size > best)
            best = mp.memoryHeaps[i].size;
    return best;
}

/* The size check's GPU memory budget: half the largest device-local heap (the rest stays for
 * textures, the authentic chain and the presenter). */
static uint64_t ssaa_budget(void) { return device_local_heap() / 2u; }

/* The largest factor of `want` whose twin fits this device at render scale `scale` (ssaa_choose):
 * the smallest of the image, framebuffer and viewport limits bounds each side, as the twin is all
 * three, and half the device's memory bounds the bytes. */
static int ssaa_fit(int want, int scale, char *why, size_t cap) {
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(s_pdev, &props);
    uint64_t budget = ssaa_budget();
    uint32_t max_dim = props.limits.maxImageDimension2D;
    const uint32_t lims[4] = { props.limits.maxFramebufferWidth, props.limits.maxFramebufferHeight,
                               props.limits.maxViewportDimensions[0], props.limits.maxViewportDimensions[1] };
    for (int i = 0; i < 4; i++)
        if (lims[i] < max_dim) max_dim = lims[i];
#ifdef SR_GPU_COHERENCE_SELFTEST
    if (s_ssaa_test_budget) budget = s_ssaa_test_budget;
    if (s_ssaa_test_dim) max_dim = s_ssaa_test_dim;
#endif
    return ssaa_choose(want, scale, max_dim, budget, DEPTH_BPP,
                       s_dst_interlock ? s_storage_range : UINT64_MAX, why, cap);
}

/* ---- the render scale, changed while the game runs (#3391) -------------------------------------
 * gegpu_set_render_scale, called while no guest code runs (the pause menu). ENHANCEMENT_CONTRACT.md
 * 10.25 is its contract. Every object whose size follows the render scale is in one ScaleSet. The
 * order is: record and finish everything queued; make a whole new set beside the one in use; copy
 * each surface's pixels into it; and only then exchange the two and free the old one. Whatever can
 * fail comes before the exchange, so a refusal leaves the renderer exactly as it was, at the old
 * scale, and after the exchange nothing is left that can fail.
 *
 * The targets keep their slots, keys, generations, drawn boxes and held CPU writes, and their
 * descriptor sets: those are pointed at the new views, so no pool needs room for two of each. The
 * copy (scale_resample) keeps the top-left device pixel of every guest pixel, the one guest memory
 * reads, so the guest reads the same bytes after a change as before it, and nothing is written to
 * guest memory for the change. Textures, pipelines and samplers do not depend on the scale. */
typedef struct { VkImage img; VkDeviceMemory mem; VkImageView view; VkImageLayout layout; } ScaleImage;
typedef struct { VkBuffer buf; VkDeviceMemory mem; void *map; } ScaleBuffer;
typedef struct {
    int scale, tscale, ssaa;
    ScaleImage color[MAX_TGT + MAX_WING], depth[MAX_DEP + MAX_WING];   /* the wing canvases' last */
    ScaleImage tcolor[MAX_TGT], resolve[MAX_TGT], tdepth[MAX_DEP];     /* the host twin's */
    ScaleImage snap, tsnap, ssmid;
    ScaleBuffer xfer, readback[READBACK_FRAMES], zbuf;
    VkFramebuffer wing_fb[MAX_WING];
    GpuVert *tvcpu;
} ScaleSet;

#ifdef SR_GPU_COHERENCE_SELFTEST
/* live-scale's refusal cells: the Nth step of a change that can fail fails (0: none), and how many
 * such steps the last change had. */
static int s_selftest_rescale_fail = 0, s_selftest_rescale_steps = 0;
static int rescale_step(void) {
    s_selftest_rescale_steps++;
    return !(s_selftest_rescale_fail && s_selftest_rescale_steps == s_selftest_rescale_fail);
}
#else
static int rescale_step(void) { return 1; }
#endif

/* An image as `like` is used, `w` x `h`. `aspect` 0: no view. */
static int scale_image_make(ScaleImage *o, uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage,
                            VkImageAspectFlags aspect) {
    ImageFail fail;
    o->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (!rescale_step() || !make_image_quiet(w, h, 1u, fmt, usage, &o->img, &o->mem, &fail)) return 0;
    if (!aspect) return 1;
    if (!rescale_step() || !make_view(o->img, fmt, aspect, &o->view)) { o->view = VK_NULL_HANDLE; return 0; }
    return 1;
}

static void scale_image_free(ScaleImage *o) {
    if (o->view) vkDestroyImageView(s_dev, o->view, NULL);
    if (o->img) vkDestroyImage(s_dev, o->img, NULL);
    if (o->mem) vkFreeMemory(s_dev, o->mem, NULL);
    memset(o, 0, sizeof *o);
}

static void scale_buffer_free(ScaleBuffer *b) {
    if (b->map) vkUnmapMemory(s_dev, b->mem);
    if (b->buf) vkDestroyBuffer(s_dev, b->buf, NULL);
    if (b->mem) vkFreeMemory(s_dev, b->mem, NULL);
    memset(b, 0, sizeof *b);
}

/* Free a set nothing uses: a new one that could not be finished, or the old one after the exchange. */
static void scale_set_free(ScaleSet *n) {
    for (int i = 0; i < MAX_WING; i++)
        if (n->wing_fb[i]) vkDestroyFramebuffer(s_dev, n->wing_fb[i], NULL);
    for (int i = 0; i < MAX_TGT + MAX_WING; i++) scale_image_free(&n->color[i]);
    for (int i = 0; i < MAX_DEP + MAX_WING; i++) scale_image_free(&n->depth[i]);
    for (int i = 0; i < MAX_TGT; i++) { scale_image_free(&n->tcolor[i]); scale_image_free(&n->resolve[i]); }
    for (int i = 0; i < MAX_DEP; i++) scale_image_free(&n->tdepth[i]);
    scale_image_free(&n->snap);
    scale_image_free(&n->tsnap);
    scale_image_free(&n->ssmid);
    scale_buffer_free(&n->xfer);
    scale_buffer_free(&n->zbuf);
    for (int i = 0; i < READBACK_FRAMES; i++) scale_buffer_free(&n->readback[i]);
    free(n->tvcpu);
    memset(n, 0, sizeof *n);
}

/* s_rmw_zbuf: the depth of the larger of the image's and the twin's canvases, 2 bytes a pixel, in
 * device memory (only the GPU reads and writes it). A failure leaves no handle behind. */
static int rmw_zbuf_make(int scale, VkBuffer *buf, VkDeviceMemory *mem, VkDeviceSize *size) {
    *size = (VkDeviceSize)FB_W * (uint32_t)scale * FB_H * (uint32_t)scale * 2u;
    VkBufferCreateInfo zbci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    zbci.size = *size;
    zbci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                 VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer made;   /* set only after success, as in make_buffer */
    VKC(vkCreateBuffer(s_dev, &zbci, NULL, &made));
    *buf = made;
    VkMemoryRequirements zmr; vkGetBufferMemoryRequirements(s_dev, *buf, &zmr);
    VkMemoryAllocateInfo zmai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    zmai.allocationSize = zmr.size;
    zmai.memoryTypeIndex = find_mem(zmr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkResult vr = vkAllocateMemory(s_dev, &zmai, NULL, mem);
    const int allocated = vr == VK_SUCCESS;
    if (allocated) vr = vkBindBufferMemory(s_dev, *buf, *mem, 0);
    if (!ge_vk_failed(vr, "the shader-depth buffer's memory")) return 1;
    fprintf(stderr, "gegpu: the shader-depth buffer's memory could not be allocated or bound: %d\n", (int)vr);
    if (allocated) vkFreeMemory(s_dev, *mem, NULL);
    vkDestroyBuffer(s_dev, *buf, NULL);
    *buf = VK_NULL_HANDLE;
    *mem = VK_NULL_HANDLE;
    return 0;
}

/* The staging buffer holds one whole colour image at the render scale, and at least 1 MiB. */
static VkDeviceSize xfer_buffer_bytes(int scale) {
    const VkDeviceSize bytes = (VkDeviceSize)FB_W * (uint32_t)scale * FB_H * (uint32_t)scale * 4u;
    return bytes < (1u << 20) ? (VkDeviceSize)(1u << 20) : bytes;
}

/* Every object of `n` for its scales, one beside each object in use (0, `n` part made, when one
 * could not be made). The usages are the ones the code that first makes each object gives it. */
static int scale_set_make(ScaleSet *n) {
    const uint32_t w = (uint32_t)(FB_W * n->scale), h = (uint32_t)(FB_H * n->scale);
    const uint32_t tw = (uint32_t)(FB_W * n->tscale), th = (uint32_t)(FB_H * n->tscale);
    const VkFormat rgba = VK_FORMAT_R8G8B8A8_UNORM;
    const VkImageAspectFlags ca = VK_IMAGE_ASPECT_COLOR_BIT, za = VK_IMAGE_ASPECT_DEPTH_BIT;
    const VkImageUsageFlags xfer = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    const VkImageUsageFlags cu = xfer | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    const VkImageUsageFlags zu = xfer | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    const VkImageUsageFlags su = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    for (int i = 0; i < MAX_TGT; i++) {
        const Target *t = &s_tgts[i];
        if (!t->used) continue;
        if (!scale_image_make(&n->color[i], w, h, rgba,
                              cu | (s_dst_interlock || SR_GPU_DSTREAD_MUTANT == 4 ? VK_IMAGE_USAGE_STORAGE_BIT : 0u),
                              ca)) return 0;
        if (!t->timg) continue;
        if (!scale_image_make(&n->tcolor[i], tw, th, rgba, cu | (t->rmw_set ? VK_IMAGE_USAGE_STORAGE_BIT : 0u), ca))
            return 0;
        if (n->ssaa > 1 && !scale_image_make(&n->resolve[i], w, h, rgba, xfer | VK_IMAGE_USAGE_SAMPLED_BIT, 0u))
            return 0;
    }
    for (int i = 0; i < MAX_DEP; i++) {
        const DepthEnt *d = &s_deps[i];
        if (!d->used) continue;
        if (!scale_image_make(&n->depth[i], w, h, s_depth_fmt, zu, za)) return 0;
        if (d->timg && !scale_image_make(&n->tdepth[i], tw, th, s_depth_fmt, zu, za)) return 0;
    }
    for (int i = 0; i < MAX_WING; i++) {
        if (!s_wings[i].used) continue;
        ScaleImage *c = &n->color[MAX_TGT + i], *z = &n->depth[MAX_DEP + i];
        if (!scale_image_make(c, w, h, rgba, cu, ca) || !scale_image_make(z, w, h, s_depth_fmt, zu, za)) return 0;
        VkImageView views[2] = { c->view, z->view };
        VkFramebufferCreateInfo fbc = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
        fbc.renderPass = s_rp; fbc.attachmentCount = 2; fbc.pAttachments = views;
        fbc.width = w; fbc.height = h; fbc.layers = 1;
        if (!rescale_step()) return 0;
        VkFramebuffer made;   /* set only after success: scale_set_free frees what the set names */
        VKC(vkCreateFramebuffer(s_dev, &fbc, NULL, &made));
        n->wing_fb[i] = made;
    }
    if (!scale_image_make(&n->snap, w, h, rgba, su, ca)) return 0;
    if (s_twin) {
        if (!scale_image_make(&n->tsnap, tw, th, rgba, su, ca)) return 0;
        if (n->ssaa == 4 && !scale_image_make(&n->ssmid, tw / 2u, th / 2u, rgba, xfer, 0u)) return 0;
        /* Supersampling at render scale 1: the twin draws from its own vertices (s_tvcpu). */
        if (n->ssaa > 1 && n->scale == 1 &&
            (!rescale_step() || !(n->tvcpu = (GpuVert *)malloc((size_t)MAX_VERTS * sizeof(GpuVert))))) return 0;
    }
    if (!rescale_step() ||
        !make_buffer(xfer_buffer_bytes(n->scale), VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                     &n->xfer.buf, &n->xfer.mem, &n->xfer.map)) return 0;
    const VkDeviceSize rb = (VkDeviceSize)w * (s_readback_full ? h : FB_H) * 4u;   /* readback_bytes(4) */
    for (int i = 0; i < READBACK_FRAMES; i++)
        if (!rescale_step() || !make_buffer(rb, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &n->readback[i].buf,
                                            &n->readback[i].mem, &n->readback[i].map)) return 0;
    if (s_dst_interlock) {
        VkDeviceSize size;
        if (!rescale_step() || !rmw_zbuf_make(n->tscale, &n->zbuf.buf, &n->zbuf.mem, &size)) return 0;
    }
    return 1;
}

/* A device image at scale `a` as one at scale `b`, `bpp` 2 or 4 bytes a pixel: pixel (i, j) of a
 * guest pixel's b x b cell takes pixel (i * a / b, j * a / b) of its a x a cell. Pixel (0, 0), the one
 * guest memory keeps, stays exactly itself, a whole-number enlargement replicates, and a reduction
 * drops pixels without mixing any, so a 16-bit target's colours stay on its lattice and its alpha
 * stays a stencil value. Each row is built in cached memory, never read back from `dst`. */
static void scale_resample(const void *src, int a, void *dst, int b, uint32_t bpp) {
    static uint32_t col[FB_W * MAX_SCALE], row[FB_W * MAX_SCALE];
    const uint32_t ua = (uint32_t)a, ub = (uint32_t)b, sw = FB_W * ua, dw = FB_W * ub;
    for (uint32_t x = 0; x < dw; x++) col[x] = x / ub * ua + x % ub * ua / ub;
    for (uint32_t y = 0; y < FB_H * ub; y++) {
        const uint8_t *from = (const uint8_t *)src + (size_t)(y / ub * ua + y % ub * ua / ub) * sw * bpp;
        if (bpp == 4u) {
            const uint32_t *s = (const uint32_t *)from;
            for (uint32_t x = 0; x < dw; x++) row[x] = s[col[x]];
        } else {
            const uint16_t *s = (const uint16_t *)from;
            uint16_t *r = (uint16_t *)row;
            for (uint32_t x = 0; x < dw; x++) r[x] = s[col[x]];
        }
        memcpy((uint8_t *)dst + (size_t)y * dw * bpp, row, (size_t)dw * bpp);
    }
}

/* Copy one surface's pixels from the image in use (`img`, whose tracked layout follows) into its new
 * one, which ends in `rest`. An image nothing was ever written to has none to copy. */
static int scale_copy(const ScaleSet *n, VkImage img, VkImageLayout *layout, ScaleImage *to, VkImageAspectFlags aspect,
                      uint32_t bpp, VkImageLayout rest) {
    if (*layout == VK_IMAGE_LAYOUT_UNDEFINED) return 1;
    VkBufferImageCopy c = {0};
    c.imageSubresource.aspectMask = aspect;
    c.imageSubresource.layerCount = 1;
    c.imageExtent.width = SCL_W; c.imageExtent.height = SCL_H; c.imageExtent.depth = 1;
    if (!rescale_step() || !cmd_begin()) return 0;
    to_layout(s_cmd, img, aspect, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    vkCmdCopyImageToBuffer(s_cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s_xfer, 1, &c);
    to_layout(s_cmd, img, aspect, layout, rest);
    if (!cmd_submit_wait(SR_PERF_GE_TARGET_READBACK_TRANSITION)) return 0;
    scale_resample(s_xfer_map, s_scale, n->xfer.map, n->scale, bpp);
    c.imageExtent.width = (uint32_t)(FB_W * n->scale);
    c.imageExtent.height = (uint32_t)(FB_H * n->scale);
    if (!rescale_step() || !cmd_begin()) return 0;
    to_layout(s_cmd, to->img, aspect, &to->layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(s_cmd, n->xfer.buf, to->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    to_layout(s_cmd, to->img, aspect, &to->layout, rest);
    return cmd_submit_wait(SR_PERF_GE_TARGET_UPLOAD);
}

static int scale_set_copy(ScaleSet *n) {
    const VkImageLayout cr = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    const VkImageLayout zr = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    for (int i = 0; i < MAX_TGT + MAX_WING; i++) {
        Target *t = i < MAX_TGT ? &s_tgts[i] : &s_wings[i - MAX_TGT].t;
        if (t->used && (t->gpu_valid || i >= MAX_TGT) &&
            !scale_copy(n, t->img, &t->layout, &n->color[i], VK_IMAGE_ASPECT_COLOR_BIT, 4u, cr)) return 0;
    }
    for (int i = 0; i < MAX_DEP + MAX_WING; i++) {
        DepthEnt *d = i < MAX_DEP ? &s_deps[i] : &s_wings[i - MAX_DEP].dep;
        if (d->used && !scale_copy(n, d->img, &d->layout, &n->depth[i], VK_IMAGE_ASPECT_DEPTH_BIT, DEPTH_BPP, zr))
            return 0;
    }
    /* The snapshots start in the layout their sets name, as at init. */
    if (!rescale_step() || !cmd_begin()) return 0;
    to_layout(s_cmd, n->snap.img, VK_IMAGE_ASPECT_COLOR_BIT, &n->snap.layout, cr);
    if (n->tsnap.img) to_layout(s_cmd, n->tsnap.img, VK_IMAGE_ASPECT_COLOR_BIT, &n->tsnap.layout, cr);
    if (!cmd_submit_wait(SR_PERF_GE_INIT)) return 0;
    if (!s_twin) return 1;

    /* Seed the new twins before touching the live views or their generations. */
    if (!rescale_step() || !cmd_begin()) return 0;
    const VkOffset2D origin = { 0, 0 };
    const VkExtent2D extent = { (uint32_t)(FB_W * n->scale), (uint32_t)(FB_H * n->scale) };
    for (int i = 0; i < MAX_TGT; i++) {
        ScaleImage *src = &n->color[i], *dst = &n->tcolor[i];
        if (dst->img && src->layout != VK_IMAGE_LAYOUT_UNDEFINED)
            twin_blit(src->img, &src->layout, dst->img, &dst->layout, VK_IMAGE_ASPECT_COLOR_BIT,
                      cr, 1u, &origin, &extent, n->ssaa);
    }
    for (int i = 0; i < MAX_DEP; i++) {
        ScaleImage *src = &n->depth[i], *dst = &n->tdepth[i];
        if (dst->img && src->layout != VK_IMAGE_LAYOUT_UNDEFINED)
            twin_blit(src->img, &src->layout, dst->img, &dst->layout, VK_IMAGE_ASPECT_DEPTH_BIT,
                      zr, 1u, &origin, &extent, n->ssaa);
    }
    return cmd_submit_wait(SR_PERF_GE_INIT);
}

#define SCALE_SWAP(type, a, b) do { type swap_ = (a); (a) = (b); (b) = swap_; } while (0)
#define SCALE_SWAP_IMAGE(o, image, memory, vw, lay) do { SCALE_SWAP(VkImage, (o).img, image); \
    SCALE_SWAP(VkDeviceMemory, (o).mem, memory); SCALE_SWAP(VkImageView, (o).view, vw); \
    SCALE_SWAP(VkImageLayout, (o).layout, lay); } while (0)

/* Exchange the renderer's objects for `n`'s, which then holds the old ones, and point the
 * descriptor sets at the new views. The device is idle, and nothing here can fail. The targets'
 * framebuffers go: target_acquire makes them again for the next draw, as after a depth buffer's
 * eviction (depth_slot_free). */
static void scale_set_exchange(ScaleSet *n) {
    VkImageView no_view = VK_NULL_HANDLE;   /* resolve and halving images have none */
    span_images_release();                 /* made again at the new scale by the next read */
    SCALE_SWAP(int, s_scale, n->scale);
    SCALE_SWAP(int, s_tscale, n->tscale);
    SCALE_SWAP(int, s_ssaa, n->ssaa);
    SCALE_SWAP(GpuVert *, s_tvcpu, n->tvcpu);
    SCALE_SWAP(VkBuffer, s_xfer, n->xfer.buf);
    SCALE_SWAP(VkDeviceMemory, s_xfer_m, n->xfer.mem);
    SCALE_SWAP(void *, s_xfer_map, n->xfer.map);
    SCALE_SWAP(VkBuffer, s_rmw_zbuf, n->zbuf.buf);
    SCALE_SWAP(VkDeviceMemory, s_rmw_zbuf_mem, n->zbuf.mem);
    if (s_rmw_zbuf) s_rmw_zbuf_size = (VkDeviceSize)TSCL_W * TSCL_H * 2u;
    for (int i = 0; i < READBACK_FRAMES; i++) {
        ReadbackSlot *r = &s_readback[i];
        void *map = r->map;
        SCALE_SWAP(VkBuffer, r->buf, n->readback[i].buf);
        SCALE_SWAP(VkDeviceMemory, r->mem, n->readback[i].mem);
        SCALE_SWAP(void *, map, n->readback[i].map);
        r->map = (uint32_t *)map;
    }
    SCALE_SWAP_IMAGE(n->snap, s_snapimg, s_snapimg_mem, s_snap_view, s_snap_layout);
    for (unsigned v = 0; v < TEX_FILTER_VARIANTS; v++) descriptor_point(s_snap_set[v], 0u, s_snap_view, s_smp[v]);
    descriptor_point(s_dst_set, 0u, s_snap_view, s_smp[0]);
    if (s_twin) {
        SCALE_SWAP_IMAGE(n->tsnap, s_tsnapimg, s_tsnapimg_mem, s_tsnap_view, s_tsnap_layout);
        for (unsigned v = 0; v < TEX_FILTER_VARIANTS; v++) descriptor_point(s_tsnap_set[v], 0u, s_tsnap_view, s_smp[v]);
        descriptor_point(s_tdst_set, 0u, s_tsnap_view, s_smp[0]);
        SCALE_SWAP_IMAGE(n->ssmid, s_ssmid, s_ssmid_mem, no_view, s_ssmid_layout);
    }
    for (int i = 0; i < MAX_DEP; i++) {
        DepthEnt *d = &s_deps[i];
        if (!d->used) continue;
        SCALE_SWAP_IMAGE(n->depth[i], d->img, d->mem, d->view, d->layout);
        if (d->timg) {
            SCALE_SWAP_IMAGE(n->tdepth[i], d->timg, d->tmem, d->tview, d->tlayout);
            d->wgen++;
            if (d->tlayout != VK_IMAGE_LAYOUT_UNDEFINED) d->tgen = d->wgen;
        }
    }
    for (int i = 0; i < MAX_TGT; i++) {
        Target *t = &s_tgts[i];
        if (!t->used) continue;
        if (t->fb) vkDestroyFramebuffer(s_dev, t->fb, NULL);
        if (t->tfb) vkDestroyFramebuffer(s_dev, t->tfb, NULL);
        if (t->fb_rmw) vkDestroyFramebuffer(s_dev, t->fb_rmw, NULL);
        if (t->tfb_rmw) vkDestroyFramebuffer(s_dev, t->tfb_rmw, NULL);
        t->fb = t->tfb = t->fb_rmw = t->tfb_rmw = VK_NULL_HANDLE;
        t->tshow = 0;
        SCALE_SWAP_IMAGE(n->color[i], t->img, t->mem, t->view, t->layout);
        for (unsigned v = 0; v < TEX_FILTER_VARIANTS; v++) descriptor_point(t->set[v], 0u, t->view, s_smp[v]);
        if (t->rmw_set) rmw_descriptor_point(t->rmw_set, t->view);
        if (!t->timg) continue;
        SCALE_SWAP_IMAGE(n->tcolor[i], t->timg, t->tmem, t->tview, t->tlayout);
        t->wgen++;
        if (t->tlayout != VK_IMAGE_LAYOUT_UNDEFINED) {
            t->tgen = t->wgen;
            t->tseed++;
        }
        SCALE_SWAP_IMAGE(n->resolve[i], t->rimg, t->rmem, no_view, t->rlayout);
        for (unsigned v = 0; v < TEX_FILTER_VARIANTS; v++) descriptor_point(t->tset[v], 0u, t->tview, s_smp[v]);
        if (t->trmw_set) rmw_descriptor_point(t->trmw_set, t->tview);
    }
    for (int i = 0; i < MAX_WING; i++) {
        WingEnt *w = &s_wings[i];
        if (!w->used) continue;
        SCALE_SWAP_IMAGE(n->color[MAX_TGT + i], w->t.img, w->t.mem, w->t.view, w->t.layout);
        SCALE_SWAP_IMAGE(n->depth[MAX_DEP + i], w->dep.img, w->dep.mem, w->dep.view, w->dep.layout);
        SCALE_SWAP(VkFramebuffer, w->t.fb, n->wing_fb[i]);
    }
}
#undef SCALE_SWAP_IMAGE
#undef SCALE_SWAP

/* Nothing recorded, queued or in flight, and no presenter work that reads a target: what a change
 * needs before it makes, copies or frees anything. A presentation copy still in flight commits to
 * guest memory, as the next present's poll would have it. */
static int scale_quiesce(void) {
    if (!submit_pending()) return 0;
    for (int i = 0; i < READBACK_FRAMES; i++)
        if (readback_finish(&s_readback[i], 1, 1) < 0) return 0;
    if (!cmd_drain(GEGPU_BOUNDARY_LIFETIME)) return 0;
    for (int i = 0; i < MAX_TGT; i++) {
        const Target *t = &s_tgts[i];
        if (t->used && (!sdl3vk_wait_image((void *)t->img) || !sdl3vk_wait_image((void *)t->timg) ||
                        !sdl3vk_wait_image((void *)t->rimg))) return 0;
    }
    if (!sdl3vk_wait_image((void *)s_wide_img)) return 0;
    if (ge_vk_failed(vkDeviceWaitIdle(s_dev), "the GE's vkDeviceWaitIdle")) return 0;
    /* A depth slot whose images an earlier failed drain left (depth_slot_free). */
    for (int i = 0; i < MAX_DEP; i++)
        if (!s_deps[i].used && (s_deps[i].img || s_deps[i].timg) && !depth_slot_free(&s_deps[i])) return 0;
    return 1;
}

int gegpu_render_scale_row(void) { return s_ready && g_ace_on ? s_scale : 0; }

static int rescale_refused(char *err, size_t cap, const char *why) {
    if (err && cap) snprintf(err, cap, "%s", why);
    fprintf(stderr, "gegpu: render scale stays %dx (%s)\n", s_scale, why);
    return 0;
}

int gegpu_set_render_scale(int scale, char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    ge_thread_gate(GE_THREAD_WAIT_STATE);
    if (!s_ready) return rescale_refused(err, err_cap, GEGPU_RESCALE_NOT_RUNNING);
    if (!g_ace_on) return rescale_refused(err, err_cap, GEGPU_RESCALE_AUTHENTIC);
    if (scale < 1 || scale > MAX_SCALE) return rescale_refused(err, err_cap, "the scales are 1x to 8x");
    if (scale == s_scale) { s_scale_picked = scale; return 1; }
    if (ge_wide_wing() > wide_wing_limit(scale))
        return rescale_refused(err, err_cap, "the Fill picture exceeds this GPU's image limit");
#ifdef SR_GPU_COHERENCE_SELFTEST
    s_selftest_rescale_steps = 0;
#endif
    /* Supersampling keeps what the run asked for where it fits at the new scale, else the largest
     * factor that does. 4x at 3x and above is what the launcher itself lowers to 2x (its
     * PLAYER_SSAA_GUARD_SCALE) unless the player chose "4x anyway". The launch line has only the
     * factor, so a run started below 3x is lowered with either choice. Where not even 2x fits, the
     * change is refused: it would turn a part of the run off for good. */
    char why[320] = "";
    int ssaa = 1;
    if (s_twin && s_ssaa > 1) {
        int want = ace_requested()->ssaa;
        const int guarded = want == 4 && scale >= 3 && !s_ssaa4_kept;
        if (guarded) want = 2;
        ssaa = ssaa_fit(want, scale, why, sizeof why);
        if (ssaa <= 1) return rescale_refused(err, err_cap, "this GPU cannot draw supersampling at that scale");
        if (guarded && ssaa == 2) snprintf(why, sizeof why, "4x at render scale %dx takes too much GPU work", scale);
    }
    if (!scale_quiesce()) return rescale_refused(err, err_cap, "the GPU did not finish its work");
    const uint64_t started = SDL_GetTicksNS();
    static ScaleSet set;                    /* large, and only the guest's thread is here */
    memset(&set, 0, sizeof set);
    set.scale = scale;
    set.ssaa = ssaa;
    set.tscale = s_twin ? scale * ssaa : scale;
    if (!scale_set_make(&set) || !scale_set_copy(&set)) {
        (void)cmd_drain(GEGPU_BOUNDARY_LIFETIME);
        (void)vkDeviceWaitIdle(s_dev);
        scale_set_free(&set);
        s_tmpl_ok = 0;
        return rescale_refused(err, err_cap, "the GPU could not make the pictures for it");
    }
    const int from = s_scale;
    scale_set_exchange(&set);
    s_scale_picked = scale;
    scale_set_free(&set);                   /* the old scale's */
    /* What named the old objects or the old scale: the current target and its framebuffers, the
     * state template (it carries the scale), and what the snapshots held. */
    s_cur = NULL;
    s_tmpl_ok = 0;
    s_snap_src = NULL;
    s_snap_srcgen = 0;
    s_snap_tracked = 0;
    s_tsnap_src = NULL;
    /* Sharp game text is built at the render scale: the pages' tiles go, and draws build new ones.
     * At 1x there is nothing to sharpen, and it waits for the next change. */
    if (s_glyphs_made) {
        for (int i = 0; i < s_tex_n; i++) tex_gl_free(&s_tex[i]);
        s_glyphs = s_scale >= NK_GLYPH_MIN_FACTOR;
    }
    if (s_ssaa > 1) ace_set_ssaa_effective(s_ssaa, why);
    if (s_smooth_lines) ace_set_lines_scale(s_scale);
    fprintf(stderr, "gegpu: render scale %dx -> %dx (%ux%u internal) in %.1f ms\n", from, s_scale, SCL_W, SCL_H,
            (double)(SDL_GetTicksNS() - started) / 1e6);
    return 1;
}

/* ---- the start-up check (SR_GPU_STARTUP_CHECK, #2578) ----------------------------------------
 *
 * Six small draws into images of its own, before the first frame, each compared with what ge.c's
 * arithmetic gives for the same state: a texture, the dither onto a 5650 target, the alpha test, the
 * depth test, a fixed-function blend, and a stencil test with a blend that read the destination the way
 * this run does (the interlock or the snapshot). They use the renderer's own shaders, layouts and
 * pipe_make. A picture that differs is a GPU or driver that draws games wrongly: gegpu_init then fails,
 * which gui.c answers with the software renderer and its notice over the picture.
 *
 *   SR_GPU_STARTUP_CHECK  1: check. fail: check, and treat a good result as a wrong one (the test of
 *                         the way back). Unset, empty or 0: no check. Anything else is refused.
 *
 * It reads and writes no guest memory, takes no pipeline from the cache and puts none in it, and
 * leaves every counter as it was. A check that cannot run (no memory, a failed submit) says so and
 * decides nothing: the run goes on with the GPU. gpu-coherence-selftest's startup-check case draws the
 * same states through ge.c and holds startup_expect to its result. */
enum { START_TEXTURE, START_DITHER, START_ALPHA, START_DEPTH, START_BLEND, START_STENCIL, START_CELLS };
enum { START_W = 16, START_H = 4, START_ROWS = START_H * START_CELLS, START_PX = START_W * START_ROWS };
#define START_ATEST (7u | (0x80u << 8) | (0xFFu << 16))      /* GEQUAL 0x80 */
#define START_STEST (7u | (0x80u << 8) | (0xFFu << 16))      /* reference 0x80 GEQUAL the stencil */
#define START_SOP   (3u << 16)                               /* keep on a fail, invert on a pass */
#define START_Z     32768.0f
#define START_BLEND_BOUND 2   /* fixed-function blending rounds, ge.c truncates */
static const char *const k_start_names[START_CELLS] = {
    "texture", "dither", "alpha test", "depth test", "blend", "stencil test"
};
/* The PSP SDK's default dither matrix. */
static const int8_t k_start_dith[4][4] = { { -4, 0, -3, 1 }, { 2, -2, 3, -1 }, { -3, 1, -4, 0 }, { 3, -1, 2, -2 } };
#ifdef SR_GPU_COHERENCE_SELFTEST
static int s_selftest_start_corrupt = 0;       /* pixel + 1 of the read picture to change; 0: none */
static char s_selftest_start_line[256];        /* the check's last line */
#endif

static uint32_t start_fmt(int cell) { return cell == START_DITHER ? 0u : 3u; }

static uint32_t start_hash(uint32_t i) {
    i = (i ^ 61u) ^ (i >> 16); i *= 9u; i ^= i >> 4; i *= 0x27d4eb2du;
    return i ^ (i >> 15);
}
/* Texel i of the 16x4 texture. No colour plus its dither is a multiple of 4: psp.frag truncates to the
 * 5650 lattice, and a value a rounding error below such a step would fall one step, which is no fault. */
static uint32_t start_texel(uint32_t i) {
    uint32_t t = start_hash(0x5A00u + i);
    for (int c = 0; c < 3; c++)
        if ((((t >> (8 * c)) + (uint32_t)(int)k_start_dith[(i / START_W) & 3u][i & 3u]) & 3u) == 0u) t ^= 1u << (8 * c);
    return t;
}
/* What pixel i of the whole picture holds before the draws, in the target's format. */
static uint32_t start_dst(uint32_t i) {
    const uint32_t fmt = start_fmt((int)(i / (START_W * START_H)));
    return fb_unpack(fb_pack(start_hash(0xD500u + i), fmt), fmt);
}

/* ge.c's result for pixel i: shade(), then put_px_rgba_tested() and compose_px_rgba(). The target
 * keeps its alpha, the stencil, except under the stencil test. */
static uint32_t start_expect(uint32_t i) {
    const int cell = (int)(i / (START_W * START_H));
    const uint32_t x = i % START_W, y = i / START_W, fmt = start_fmt(cell);
    const uint32_t t = start_texel(i % (START_W * START_H)), d = start_dst(i);
    const int a = (int)(t >> 24);
    int stencil = (int)(d >> 24);
    if (cell == START_ALPHA && !ge_alpha_test_compare(START_ATEST, a)) return d;
    if (cell == START_DEPTH && x < START_W / 2) return d;    /* 32768 GEQUAL 65535 fails */
    if (cell == START_STENCIL) {
        if (stencil > 0x80) return d;
        stencil = ~stencil & 0xFF;
    }
    uint32_t out = (uint32_t)stencil << 24;
    for (int c = 0; c < 3; c++) {
        const int sc = (int)((t >> (8 * c)) & 0xFFu), dc = (int)((d >> (8 * c)) & 0xFFu);
        int v = sc;
        if (cell == START_BLEND || cell == START_STENCIL)   /* source alpha, 1 - source alpha */
            v = ge_clamp8((((2 * sc + 1) * (2 * a + 1)) >> 10) + (((2 * dc + 1) * (2 * (255 - a) + 1)) >> 10));
        if (cell == START_DITHER) v = ge_clamp8(v + k_start_dith[y & 3u][x & 3u]);
        out |= (uint32_t)v << (8 * c);
    }
    return fmt == 3u ? out : fb_unpack(fb_pack(out, fmt), fmt);
}

/* What build_state makes of the cell's PSP state: the pipeline key and the push constants. */
static void start_state(int cell, PipeKey *k, PushPC *pc) {
    const uint32_t rgb = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
    uint32_t flags = F_TEX | F_RGBA | F_NEAREST | (start_fmt(cell) << F_FMT_SHIFT);
    memset(k, 0, sizeof *k);
    memset(pc, 0, sizeof *pc);
    k->cmask = (uint8_t)rgb;
    k->zfunc = VK_COMPARE_OP_ALWAYS;
    pc->cfg[1] = cell == START_ALPHA ? (int32_t)START_ATEST : 1;
    pc->cfg[3] = 65535;
    pc->texsize[0] = START_W; pc->texsize[1] = START_H;
    pc->bl[1] = 1;
    if (cell == START_DITHER) {
        flags |= F_DITHER;
        for (int row = 0; row < 4; row++)
            for (int c = 0; c < 4; c++)
                pc->dith[row] = (int32_t)((uint32_t)pc->dith[row] | (uint32_t)(uint8_t)k_start_dith[row][c] << (8 * c));
    } else if (cell == START_DEPTH) {
        k->ztest = k->zwrite = 1;
        k->zfunc = VK_COMPARE_OP_GREATER_OR_EQUAL;
    } else if (cell == START_BLEND) {
        k->blend_on = 1;
        k->srcf = VK_BLEND_FACTOR_SRC_ALPHA; k->dstf = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        k->eq = VK_BLEND_OP_ADD;
    } else if (cell == START_STENCIL) {
        flags |= F_STENCIL | F_SHBLEND;
        k->cmask = (uint8_t)(rgb | VK_COLOR_COMPONENT_A_BIT);
        pc->bl[0] = 2 | (3 << 8);
        pc->bl[2] = (int32_t)START_STEST;
        pc->bl[3] = (int32_t)START_SOP;
    }
    pc->cfg[0] = (int32_t)(3u | (flags << 8));              /* REPLACE */
    /* With SR_GPU_KILL_VARIANTS=1 the check covers the discard-free module too. */
    k->nokill = (uint8_t)(s_kill_variants && cell != START_STENCIL && !frag_may_kill(pc, k));
}

typedef struct {
    VkImage tex, col, dep, snap; VkDeviceMemory tex_m, col_m, dep_m, snap_m;
    VkImageView tex_v, col_v, dep_v, snap_v;
    VkBuffer up, vb, back; VkDeviceMemory up_m, vb_m, back_m;
    void *up_p, *vb_p, *back_p;
    VkFramebuffer fb, fb_rmw;
    VkDescriptorSet tex_set, snap_set, rmw_set;
    VkPipeline pipe[START_CELLS];
    VkCommandBuffer cmd; VkFence fence;
} StartObjs;

/* The interlock's pipeline draws the cell that reads the destination (pipe_make's `rmw`). */
static int start_rmw(int cell) { return cell == START_STENCIL && s_dst_interlock; }

static void start_draw(const StartObjs *o, int cell, VkPipelineLayout layout) {
    PipeKey k; PushPC pc;
    start_state(cell, &k, &pc);
    vkCmdBindPipeline(o->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, o->pipe[cell]);
    DynState unknown = {0};
    if (s_dyn_state) dyn_state_record(o->cmd, &unknown, &k, start_rmw(cell));
    if (start_rmw(cell)) rmw_pc(&pc, &k);
    vkCmdPushConstants(o->cmd, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, &pc);
    vkCmdDraw(o->cmd, 6, 1, (uint32_t)cell * 6u, 0);
}

/* What both passes set: the PSP canvas as the viewport, the picture as the scissor, the vertices and
 * the sets. Sets 0 and 3 (texture, palette) have one layout, which holds a texture's words too. */
static void start_pass(const StartObjs *o, int rmw) {
    const VkPipelineLayout layout = rmw ? s_playout_rmw : s_playout;
    VkRenderPassBeginInfo rbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
    rbi.renderPass = rmw ? s_rp_rmw : s_rp;
    rbi.framebuffer = rmw ? o->fb_rmw : o->fb;
    rbi.renderArea.extent.width = START_W; rbi.renderArea.extent.height = START_ROWS;
    vkCmdBeginRenderPass(o->cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    const VkViewport vp = { 0, 0, (float)FB_W, (float)FB_H, 0.0f, 1.0f };
    const float zero[4] = { 0 };
    vkCmdSetViewport(o->cmd, 0, 1, &vp);
    vkCmdSetScissor(o->cmd, 0, 1, &rbi.renderArea);
    vkCmdSetBlendConstants(o->cmd, zero);
    bind_vertices(o->cmd, o->vb, 0);
    vkCmdBindDescriptorSets(o->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &o->tex_set, 0, NULL);
    vkCmdBindDescriptorSets(o->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 2, 1,
                            rmw ? &o->rmw_set : &o->snap_set, 0, NULL);
    vkCmdBindDescriptorSets(o->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 3, 1, &o->tex_set, 0, NULL);
}

/* Draws the picture; 1 with its pixels in o->back_p, 0 when something could not be made or run. */
static int start_render(StartObjs *o) {
    const VkImageUsageFlags dst = VK_IMAGE_USAGE_TRANSFER_DST_BIT, smp = VK_IMAGE_USAGE_SAMPLED_BIT;
    const VkFormat rgba = VK_FORMAT_R8G8B8A8_UNORM;
    if (!make_image(START_W, START_H, rgba, dst | smp, &o->tex, &o->tex_m) ||
        !make_image(START_W, START_ROWS, rgba, dst | smp, &o->snap, &o->snap_m) ||
        !make_image(START_W, START_ROWS, rgba, dst | smp | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT | (s_dst_interlock ? VK_IMAGE_USAGE_STORAGE_BIT : 0u),
                    &o->col, &o->col_m) ||
        !make_image(START_W, START_ROWS, s_depth_fmt, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, &o->dep,
                    &o->dep_m) ||
        !make_view(o->tex, rgba, VK_IMAGE_ASPECT_COLOR_BIT, &o->tex_v) ||
        !make_view(o->snap, rgba, VK_IMAGE_ASPECT_COLOR_BIT, &o->snap_v) ||
        !make_view(o->col, rgba, VK_IMAGE_ASPECT_COLOR_BIT, &o->col_v) ||
        !make_view(o->dep, s_depth_fmt, VK_IMAGE_ASPECT_DEPTH_BIT, &o->dep_v) ||
        !make_buffer((START_W * START_H + START_PX) * 4u, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &o->up, &o->up_m, &o->up_p) ||
        !make_buffer((6u * START_CELLS + 2u) * sizeof(GpuVert), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &o->vb, &o->vb_m, &o->vb_p) ||
        !make_buffer(START_PX * 4u, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &o->back, &o->back_m, &o->back_p))
        return 0;
    /* These sets go back to their pools before a target or a palette asks for one. */
    o->tex_set = make_descriptor(o->tex_v, s_smp[0], s_dpool_fix);   /* a nearest, clamping sampler */
    o->snap_set = make_dst_descriptor(o->snap_v, s_dpool_fix);
    if (s_dst_interlock) o->rmw_set = make_rmw_descriptor(o->col_v);
    if (!o->tex_set || !o->snap_set || (s_dst_interlock && !o->rmw_set)) return 0;
    VkFramebufferCreateInfo fbc = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
    const VkImageView views[2] = { o->col_v, o->dep_v };
    fbc.renderPass = s_rp; fbc.attachmentCount = 2; fbc.pAttachments = views;
    fbc.width = START_W; fbc.height = START_ROWS; fbc.layers = 1;
    VKC(vkCreateFramebuffer(s_dev, &fbc, NULL, &o->fb));
    if (s_dst_interlock) {
        fbc.renderPass = s_rp_rmw; fbc.attachmentCount = 1; fbc.pAttachments = &views[1];
        VKC(vkCreateFramebuffer(s_dev, &fbc, NULL, &o->fb_rmw));
    }
    GpuVert *v = (GpuVert *)o->vb_p;
    for (int cell = 0; cell < START_CELLS; cell++) {
        PipeKey k; PushPC pc;
        start_state(cell, &k, &pc);
        k = pipe_shared_key(&k, start_rmw(cell));
        for (int c = 0; c < cell && !o->pipe[cell]; c++) {   /* cells of one key share a pipeline */
            PipeKey kc;
            start_state(c, &kc, &pc);
            kc = pipe_shared_key(&kc, start_rmw(c));
            if (start_rmw(c) == start_rmw(cell) && !memcmp(&k, &kc, sizeof k)) o->pipe[cell] = o->pipe[c];
        }
        if (!o->pipe[cell]) VKC(pipe_make(&k, start_rmw(cell), NULL, VK_NULL_HANDLE, 0, &o->pipe[cell]));
        static const uint8_t corner[6][2] = { { 0, 0 }, { 1, 0 }, { 0, 1 }, { 1, 0 }, { 1, 1 }, { 0, 1 } };
        for (int i = 0; i < 6; i++) {
            const float u = (float)(corner[i][0] * START_W), w = (float)(corner[i][1] * START_H);
            *v++ = (GpuVert){ .x = u, .y = w + (float)(cell * START_H), .z = START_Z, .rw = 1.0f, .u = u, .v = w,
                              .fog = 1.0f, .rgba = 0xFFFFFFFFu, .box = { 1.0f, 1.0f, 0.0f, 0.0f } };
        }
    }
    uint32_t *px = (uint32_t *)o->up_p;
    for (uint32_t i = 0; i < START_W * START_H; i++) *px++ = start_texel(i);
    for (uint32_t i = 0; i < START_PX; i++) *px++ = start_dst(i);

    VkCommandBufferAllocateInfo cbi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    cbi.commandPool = s_pool; cbi.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cbi.commandBufferCount = 1;
    VKC(vkAllocateCommandBuffers(s_dev, &cbi, &o->cmd));
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VKC(vkCreateFence(s_dev, &fci, NULL, &o->fence));
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VKC(vkBeginCommandBuffer(o->cmd, &bi));

    const VkImageAspectFlags ca = VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageLayout tl = VK_IMAGE_LAYOUT_UNDEFINED, sl = tl, cl = tl, dl = tl;
    VkBufferImageCopy cp = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                             .imageExtent = { START_W, START_H, 1 } };
    to_layout(o->cmd, o->tex, ca, &tl, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    to_layout(o->cmd, o->snap, ca, &sl, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    to_layout(o->cmd, o->col, ca, &cl, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(o->cmd, o->up, o->tex, tl, 1, &cp);
    cp.bufferOffset = START_W * START_H * 4u;
    cp.imageExtent.height = START_ROWS;
    vkCmdCopyBufferToImage(o->cmd, o->up, o->snap, sl, 1, &cp);   /* no cell overlaps another: one snapshot */
    vkCmdCopyBufferToImage(o->cmd, o->up, o->col, cl, 1, &cp);
    to_layout(o->cmd, o->tex, ca, &tl, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    to_layout(o->cmd, o->snap, ca, &sl, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    to_layout(o->cmd, o->col, ca, &cl, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    to_layout(o->cmd, o->dep, VK_IMAGE_ASPECT_DEPTH_BIT, &dl, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    start_pass(o, 0);
    /* The depth cell's left half lies nearer than the draw, its right half farther. */
    for (uint32_t half = 0; half < 2u; half++) {
        const VkClearAttachment clr = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, { .depthStencil = { half ? 0.0f : 1.0f, 0 } } };
        const VkClearRect rect = { { { (int32_t)(half * START_W / 2u), 0 }, { START_W / 2u, START_ROWS } }, 0, 1 };
        vkCmdClearAttachments(o->cmd, 1, &clr, 1, &rect);
    }
    for (int cell = 0; cell < START_CELLS; cell++)
        if (cell != START_STENCIL || !s_dst_interlock) start_draw(o, cell, s_playout);
    vkCmdEndRenderPass(o->cmd);
    cl = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;   /* s_rp's final layout */
    if (s_dst_interlock) {
        to_layout(o->cmd, o->col, ca, &cl, VK_IMAGE_LAYOUT_GENERAL);
        start_pass(o, 1);
        start_draw(o, START_STENCIL, s_playout_rmw);
        vkCmdEndRenderPass(o->cmd);
    }
    to_layout(o->cmd, o->col, ca, &cl, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    cp.bufferOffset = 0;
    vkCmdCopyImageToBuffer(o->cmd, o->col, cl, o->back, 1, &cp);
    VkMemoryBarrier host = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER };
    host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(o->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &host, 0, NULL, 0, NULL);
    VKC(vkEndCommandBuffer(o->cmd));
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.commandBufferCount = 1; si.pCommandBuffers = &o->cmd;
    VKC(vkQueueSubmit(s_queue, 1, &si, o->fence));
    VKC(vkWaitForFences(s_dev, 1, &o->fence, VK_TRUE, UINT64_MAX));
    return 1;
}

static void start_free(StartObjs *o) {
    (void)vkDeviceWaitIdle(s_dev);
    for (int c = 0; c < START_CELLS; c++) {
        int shared = 0;
        for (int e = 0; e < c; e++) shared |= o->pipe[e] == o->pipe[c];
        if (!shared && o->pipe[c]) vkDestroyPipeline(s_dev, o->pipe[c], NULL);
    }
    if (o->fence) vkDestroyFence(s_dev, o->fence, NULL);
    if (o->cmd) vkFreeCommandBuffers(s_dev, s_pool, 1, &o->cmd);
    if (o->fb) vkDestroyFramebuffer(s_dev, o->fb, NULL);
    if (o->fb_rmw) vkDestroyFramebuffer(s_dev, o->fb_rmw, NULL);
    if (o->tex_set) vkFreeDescriptorSets(s_dev, s_dpool_fix, 1, &o->tex_set);
    if (o->snap_set) vkFreeDescriptorSets(s_dev, s_dpool_fix, 1, &o->snap_set);
    if (o->rmw_set) vkFreeDescriptorSets(s_dev, s_dpool_rmw, 1, &o->rmw_set);
    const VkImageView views[4] = { o->tex_v, o->col_v, o->dep_v, o->snap_v };
    const VkImage imgs[4] = { o->tex, o->col, o->dep, o->snap };
    const VkBuffer bufs[3] = { o->up, o->vb, o->back };
    const VkDeviceMemory mems[7] = { o->tex_m, o->col_m, o->dep_m, o->snap_m, o->up_m, o->vb_m, o->back_m };
    for (int i = 0; i < 4; i++) if (views[i]) vkDestroyImageView(s_dev, views[i], NULL);
    for (int i = 0; i < 4; i++) if (imgs[i]) vkDestroyImage(s_dev, imgs[i], NULL);
    for (int i = 0; i < 3; i++) if (bufs[i]) vkDestroyBuffer(s_dev, bufs[i], NULL);
    for (int i = 0; i < 7; i++) if (mems[i]) vkFreeMemory(s_dev, mems[i], NULL);
}

/* Runs the check SR_GPU_STARTUP_CHECK asks for. 0: the GPU draws wrongly, and gegpu_init must fail. */
static int startup_check(void) {
    const char *v = getenv("SR_GPU_STARTUP_CHECK");
    if (!v || !v[0] || strcmp(v, "0") == 0) return 1;
    const int pretend = strcmp(v, "fail") == 0;
    char line[256];
    int good = 1;
    if (!pretend && strcmp(v, "1") != 0) {
        snprintf(line, sizeof line, "gegpu: start-up check: refused (SR_GPU_STARTUP_CHECK=%s: the values are 1, 0 "
                 "and fail): not run\n", v);
    } else {
        const uint64_t started = SDL_GetTicksNS();
        StartObjs o;
        memset(&o, 0, sizeof o);
        const int ran = start_render(&o);
        unsigned wrong[START_CELLS] = { 0 };
        int first = -1;
        for (uint32_t i = 0; ran && i < START_PX; i++) {
            const int cell = (int)(i / (START_W * START_H));
            uint32_t got = ((const uint32_t *)o.back_p)[i];
#ifdef SR_GPU_COHERENCE_SELFTEST
            if (s_selftest_start_corrupt == (int)i + 1) got ^= 0x00001000u;
#endif
            const uint32_t want = start_expect(i);
            int off = (got >> 24) != (want >> 24);
            for (int c = 0; c < 3; c++)
                off |= abs((int)((got >> (8 * c)) & 0xFFu) - (int)((want >> (8 * c)) & 0xFFu)) >
                       (cell == START_BLEND ? START_BLEND_BOUND : 0);
            wrong[cell] += (unsigned)off;
            if (off && first < 0) first = cell;
        }
        start_free(&o);
        const double ms = (double)(SDL_GetTicksNS() - started) / 1e6;
        good = !ran || (first < 0 && !pretend);
        if (!ran)
            snprintf(line, sizeof line, "gegpu: start-up check: could not run: going on with the GPU, unchecked\n");
        else if (first >= 0)
            snprintf(line, sizeof line, "gegpu: start-up check: this GPU draws wrongly (%s: %u of %d pixels): the game "
                     "is drawn in software\n", k_start_names[first], wrong[first], START_W * START_H);
        else if (pretend)
            snprintf(line, sizeof line, "gegpu: start-up check: a wrong picture is pretended (SR_GPU_STARTUP_CHECK=fail): "
                     "the game is drawn in software\n");
        else
            snprintf(line, sizeof line, "gegpu: start-up check: %d pictures are right (%.1f ms)\n", START_CELLS, ms);
    }
    fputs(line, stderr);
#ifdef SR_GPU_COHERENCE_SELFTEST
    memcpy(s_selftest_start_line, line, sizeof line);
#endif
    return good;
}

#ifdef SR_GPU_COHERENCE_SELFTEST
#include "ge_gpu_selftest.inc"
#endif
#ifdef SR_GPU_TEXSCALE_SELFTEST
#include "tex_scale_gpu_selftest.inc"
#endif
#ifdef SR_GPU_GLYPH_SELFTEST
#include "glyph_gpu_selftest.inc"
#endif
#ifdef SR_GPU_MIPS_SELFTEST
#include "tex_mips_gpu_selftest.inc"
#endif

void gegpu_ace_stats(GeGpuAceStats *out) {
    if (!out) return;
    out->af = s_ace_af;
    out->af_samplers = (unsigned long long)s_cnt_af_samplers;
    out->tex_pool_sets = s_tex_pool_sets;
    out->mips_entries = (unsigned long long)s_hm_stats.entries;
}

/* Make the run's twin resources (s_twin). Called by gegpu_init before any target exists; a
 * failure leaves the twin off. `color`: the twin's pass skips dither and the 16-bit colour snap. */
static int twin_init(int color) {
#ifdef SR_GPU_COHERENCE_SELFTEST
    if (s_selftest_twin_refusal == 2) return 0;
#endif
    const uint32_t twin_sets = TEX_FILTER_VARIANTS * (MAX_TGT + 1u) + 1u;
    VkDescriptorPoolSize dpst = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, twin_sets * 2u };
    VkDescriptorPoolCreateInfo dpc = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    dpc.maxSets = twin_sets; dpc.poolSizeCount = 1; dpc.pPoolSizes = &dpst;
    dpc.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    if (vkCreateDescriptorPool(s_dev, &dpc, NULL, &s_dpool_twin) != VK_SUCCESS) return 0;
    if (!make_image(TSCL_W, TSCL_H, VK_FORMAT_R8G8B8A8_UNORM,
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                    &s_tsnapimg, &s_tsnapimg_mem) ||
        !make_view(s_tsnapimg, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, &s_tsnap_view))
        return 0;
    s_tsnap_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (!cmd_begin()) return 0;
    to_layout(s_cmd, s_tsnapimg, VK_IMAGE_ASPECT_COLOR_BIT, &s_tsnap_layout,
              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (!cmd_submit_wait(SR_PERF_GE_INIT)) return 0;
    for (unsigned i = 0; i < TEX_FILTER_VARIANTS; i++) {
        s_tsnap_set[i] = make_descriptor(s_tsnap_view, s_smp[i], s_dpool_twin);
        if (!s_tsnap_set[i]) return 0;
    }
    s_tdst_set = make_dst_descriptor(s_tsnap_view, s_dpool_twin);
    if (!s_tdst_set) return 0;
    if (s_ssaa == 4) {
        if (!make_image(TSCL_W / 2u, TSCL_H / 2u, VK_FORMAT_R8G8B8A8_UNORM,
                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                        &s_ssmid, &s_ssmid_mem)) return 0;
        s_ssmid_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    }
    s_twin = 1;
    s_twin_color = color ? 1 : 0;
    fprintf(stderr, "TWIN: on (colour=%s, scale=%dx): the presenter shows the twin; guest VRAM keeps "
            "the authentic image\n", s_twin_color ? "full" : "native", s_tscale);
    if (s_ssaa > 1)
        fprintf(stderr, "SSAA: on (%dx: the twin renders %ux%u, and each present shows its box-filtered "
                "average at %ux%u)\n", s_ssaa, TSCL_W, TSCL_H, SCL_W, SCL_H);
    return 1;
}

/* Release the twin snapshot and pool (twin_init's failure path and shutdown). Targets' and depth
 * buffers' twins are freed with them. */
static void twin_release(void) {
    s_twin = s_twin_color = 0;
    free(s_tvcpu);
    s_tvcpu = NULL;
    if (s_dpool_twin) vkDestroyDescriptorPool(s_dev, s_dpool_twin, NULL);   /* frees its sets */
    s_dpool_twin = VK_NULL_HANDLE;
    memset(s_tsnap_set, 0, sizeof(s_tsnap_set));
    s_tdst_set = VK_NULL_HANDLE;
    if (s_tsnap_view) vkDestroyImageView(s_dev, s_tsnap_view, NULL);
    if (s_tsnapimg) vkDestroyImage(s_dev, s_tsnapimg, NULL);
    if (s_tsnapimg_mem) vkFreeMemory(s_dev, s_tsnapimg_mem, NULL);
    s_tsnap_view = VK_NULL_HANDLE; s_tsnapimg = VK_NULL_HANDLE; s_tsnapimg_mem = VK_NULL_HANDLE;
    if (s_ssmid) vkDestroyImage(s_dev, s_ssmid, NULL);
    if (s_ssmid_mem) vkFreeMemory(s_dev, s_ssmid_mem, NULL);
    s_ssmid = VK_NULL_HANDLE; s_ssmid_mem = VK_NULL_HANDLE;
    s_ssmid_layout = VK_IMAGE_LAYOUT_UNDEFINED;
}

/* The two TEX_SCALE exit lines, once a run: from the renderer's shutdown, or from ace_finish on the
   SR_EXIT_AT_VBLANK path, which ends with _Exit and never reaches the shutdown (as tex_hm_report). */
static int s_xs_reported;
static void tex_xs_report(void) {
    if ((!s_xs_factor && !s_xs_smart2d) || s_xs_reported) return;
    s_xs_reported = 1;
    fprintf(stderr, "TEX_SCALE: draws (scaled_binds=%llu, onetoone_unscaled=%llu, scaled_uploads=%llu, "
                    "stale=%llu, smart2d=%llu, reclaimed=%llu, budget_short=%llu, upload_capped=%llu, "
                    "retired_peak_mb=%llu, retire_waits=%llu)\n",
            (unsigned long long)s_cnt_xs_bound, (unsigned long long)s_cnt_xs_plain,
            (unsigned long long)s_cnt_xs_uploads, (unsigned long long)s_cnt_xs_stale,
            (unsigned long long)s_cnt_smart2d, (unsigned long long)s_cnt_xs_reclaimed,
            (unsigned long long)s_cnt_xs_budget_short, (unsigned long long)s_cnt_xs_upload_capped,
            (unsigned long long)(s_xs_retired_peak >> 20), (unsigned long long)s_cnt_xs_retire_waits);
    nk_tex_scale_report();
}

static void gegpu_release(void);

/* Every step of gegpu_init; 0 at the first that fails, with what the steps before it made still
 * held (gegpu_init releases it). */
static int gegpu_init_parts(void) {
    Sdl3VkInfo vi;
    if (!sdl3vk_get_vk(&vi)) { fprintf(stderr, "gegpu: sdl3vk not initialized\n"); return 0; }
    s_pdev  = (VkPhysicalDevice)vi.physical;
    s_dev   = (VkDevice)vi.device;
    s_queue = (VkQueue)vi.queue;
    s_ge    = ge_state_ptr();
    s_zbuf  = ge_zbuf_ptr();
    {
        const char *lg = getenv("SR_GPU_LOG");
        s_log = (lg && lg[0] && strcmp(lg, "0") != 0) ? 1 : 0;
        const char *st = getenv("SR_GPU_STATS");
        s_fallback_stats = st && st[0] && strcmp(st, "0") != 0;
        s_stats = s_log || s_fallback_stats;
        s_stats_texcache = st && strcmp(st, "2") == 0;
        if (s_stats_texcache) ge_texcache_count_enable(1);
        const char *cpu_profile = getenv("SR_GPU_CPU_PROFILE");
        s_cpu_profile = cpu_profile && cpu_profile[0] && strcmp(cpu_profile, "0") != 0;
        const char *shadow_disable = getenv("SR_GPU_TEX_SHADOW_DISABLE");
        s_tex_shadow_enabled = !(shadow_disable && shadow_disable[0] &&
                                 strcmp(shadow_disable, "0") != 0);
        const char *readback_full = getenv("SR_GPU_READBACK_FULL");
        s_readback_full = readback_full && readback_full[0] && strcmp(readback_full, "0") != 0;
        const char *sync = getenv("SR_GPU_SYNC_SUBMIT");
        s_async_submit = !(sync && sync[0] && strcmp(sync, "0") != 0);
        s_submit_batch_ops = SUBMIT_BATCH_MAX;
        const char *batch = getenv("SR_GPU_SUBMIT_BATCH");
        if (batch && batch[0]) {
            long value = strtol(batch, NULL, 10);
            if (value >= 1 && value <= SUBMIT_BATCH_MAX) s_submit_batch_ops = (uint32_t)value;
        }
        if (!s_async_submit) s_submit_batch_ops = 1;
        s_xfer_ring_bytes = XFER_RING_DEFAULT_BYTES;
        const char *ring_kb = getenv("SR_GPU_XFER_RING_KB");
        if (ring_kb && ring_kb[0]) {
            unsigned long long value = strtoull(ring_kb, NULL, 10);
            if (value == 0) s_xfer_ring_bytes = 0;
            else if (value <= 65536) s_xfer_ring_bytes = (VkDeviceSize)value << 10;
        }
        s_scale = sr_parse_render_scale(getenv("SR_GPU_SCALE"),
                                        getenv("SR_RESOLUTION_SCALE"), MAX_SCALE);
        if (s_scale > 1)
            fprintf(stderr, "gegpu: render scale %dx (%ux%u internal)\n", s_scale, SCL_W, SCL_H);
    }

    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(s_pdev, &props);
    s_image_limit = props.limits.maxImageDimension2D;
    s_storage_range = props.limits.maxStorageBufferRange;
    s_dst_interlock = vi.dst_read == SDL3VK_DST_READ_INTERLOCK;
    s_wide_limited = 0;
    /* The host depth buffer (s_depth_fmt): D32_SFLOAT for an Enhanced or Ace run whose line carries
     * depth=32 on a device that can render to it and copy it, else the PSP's D16. */
    s_depth_fmt = VK_FORMAT_D16_UNORM;
    s_depth32 = 0;
    if (g_ace_on && ace_effective()->depth == 32) {
        const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT |
                                          VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
                                          VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        VkFormatProperties zf;
        vkGetPhysicalDeviceFormatProperties(s_pdev, VK_FORMAT_D32_SFLOAT, &zf);
        if ((zf.optimalTilingFeatures & need) == need) {
            s_depth_fmt = VK_FORMAT_D32_SFLOAT;
            s_depth32 = 1;
            fprintf(stderr, "HOST_DEPTH: on (D32_SFLOAT; depth tests compare unrounded depth, guest depth "
                            "reads and uploads stay 16-bit)\n");
        } else {
            ace_feature_unavailable(ACE_FEATURE_DEPTH, "this GPU cannot render to and copy a 32-bit float depth buffer");
        }
    }
    ace_hud_set_depth_float(s_depth32);
    g_ge_whole_depth = s_depth32;
    /* The host twin (#2050): the launch line's twin=on asks for full colour. SR_GPU_TWIN_COLOR is
     * the developer override and wins when it is set: =1 full colour, =native the twin with
     * native colour (the identity selftests), =off or =0 no twin. It is an Ace Mode feature: in
     * an authentic run it stays off whatever the environment says. The twin runs at the user's
     * render scale (times the supersampling factor, s_tscale) beside the authentic chain, which
     * keeps the render scale, so guest VRAM and every readback are the twin-off run's
     * (ENHANCEMENT_CONTRACT.md 10.11). It needs nearest blits of the colour and depth formats
     * (seeding). */
    int twin_req = 0, twin_asked = 0;
    s_tscale = s_scale;                    /* set after the render scale is read */
    s_twin_from_key = 0;
    {
        const char *tc = getenv("SR_GPU_TWIN_COLOR");
        twin_req = twin_mode_parse(tc);
        s_twin_from_key = g_ace_on && ace_effective()->twin;
#ifdef SR_TWIN_SELFTEST_GPU_KEY_REQUEST   /* the selftest's failing-before: the line's twin=on is not read */
        s_twin_from_key = 0;
#endif
        if (!(tc && tc[0]) && s_twin_from_key) twin_req = 1;
        if (twin_req < 0) {
            fprintf(stderr, "TWIN: refused (SR_GPU_TWIN_COLOR=%s: the values are 1, native, off and 0)\n", tc);
            twin_req = 0;
        } else if (twin_req && !g_ace_on) {
            fprintf(stderr, "TWIN: off (the host twin needs Ace Mode)\n");
            twin_req = 0;
        }
        if (s_twin_from_key && !twin_req)
            ace_feature_unavailable(ACE_FEATURE_TWIN, "SR_GPU_TWIN_COLOR overrides it");
        const char *cap = getenv("SR_GPU_TWIN_CAPTURE");
        s_twin_authentic_shown = cap && strcmp(cap, "authentic") == 0;
    }
    twin_asked = twin_req;   /* the line or SR_GPU_TWIN_COLOR, before supersampling adds its own */
    /* Supersampling (#2073, 10.21): the Ace line's ssaa=2|4 runs the twin at that many times the
     * render scale, with native colour unless the twin was asked for in full colour. The largest
     * factor up to the request whose images fit the device (ssaa_choose) is used, and a lower one
     * is reported; it needs linear blits of RGBA8 for its resolve. */
    s_ssaa = 1;
    if (g_ace_on && ace_effective()->ssaa > 1) {
        const int want = ace_requested()->ssaa;   /* a change of scale may have lowered the effective one */
        const VkFormatFeatureFlags lin = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT |
                                         VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
        VkFormatProperties cf;
        vkGetPhysicalDeviceFormatProperties(s_pdev, VK_FORMAT_R8G8B8A8_UNORM, &cf);
        char why[320] = "";
        int f = 1;
        if ((cf.optimalTilingFeatures & lin) != lin)
            snprintf(why, sizeof(why), "this GPU cannot average RGBA8 images with a linear blit");
        else
            f = ssaa_fit(want, s_scale, why, sizeof(why));
        ace_set_ssaa_effective(f, why);
        if (f > 1) {
            s_ssaa = f;
            if (!twin_req) twin_req = 2;
        } else {
            fprintf(stderr, "SSAA: unavailable (%s): the picture is drawn at render scale %dx\n", why,
                    s_scale);
        }
    }
    s_tscale = s_scale * s_ssaa;
    s_ssaa4_kept = ace_requested()->ssaa == 4 && s_scale >= 3;
    if (twin_req) {
        const VkFormatFeatureFlags blit = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
        VkFormatProperties cf, df;
        vkGetPhysicalDeviceFormatProperties(s_pdev, VK_FORMAT_R8G8B8A8_UNORM, &cf);
        vkGetPhysicalDeviceFormatProperties(s_pdev, s_depth_fmt, &df);
#ifdef SR_GPU_COHERENCE_SELFTEST
        if (s_selftest_twin_refusal == 1) df.optimalTilingFeatures &= ~blit;
#endif
        if ((cf.optimalTilingFeatures & blit) != blit || (df.optimalTilingFeatures & blit) != blit) {
            fprintf(stderr, "TWIN: unavailable (no nearest blit of RGBA8 and %s on this GPU): native "
                    "colour at render scale %dx\n", s_depth32 ? "D32" : "D16", s_scale);
            if (s_twin_from_key)
                ace_feature_unavailable(ACE_FEATURE_TWIN, s_depth32 ? "no nearest blit of RGBA8 and D32 on this GPU"
                                                                    : "no nearest blit of RGBA8 and D16 on this GPU");
            twin_refusal_record(NK_TWIN_REFUSAL_FORMAT_BLIT);
            twin_req = 0;
            s_twin_unavailable = 1;
            if (s_ssaa > 1) ace_set_ssaa_effective(1, "the host twin, which renders its samples, is unavailable");
            s_ssaa = 1;
            s_tscale = s_scale;
        }
    }
    s_xfer_align = props.limits.optimalBufferCopyOffsetAlignment;
    if (s_xfer_align < 4) s_xfer_align = 4;

    VkCommandPoolCreateInfo cpi = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpi.queueFamilyIndex = vi.queue_family;
    VKC(vkCreateCommandPool(s_dev, &cpi, NULL, &s_pool));
    VkCommandBufferAllocateInfo cbi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    cbi.commandPool = s_pool; cbi.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cbi.commandBufferCount = 1;
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    for (int i = 0; i < SUBMIT_FRAMES; i++) {
        SubmitSlot *slot = &s_submit[i];
        VKC(vkAllocateCommandBuffers(s_dev, &cbi, &slot->cmd));
        VKC(vkCreateFence(s_dev, &fci, NULL, &slot->fence));
        /* Two spare vertices at the end of the ring (bind_vertices). */
        if (!make_buffer((VkDeviceSize)(VERT_ARENA_VERTS + 2u) * sizeof(GpuVert), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                         &slot->vbuf, &slot->vbuf_mem, (void **)&slot->vmap)) return 0;
        if (s_xfer_ring_bytes &&
            !make_buffer(s_xfer_ring_bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                         &slot->xfer, &slot->xfer_mem, (void **)&slot->xfer_map)) return 0;
    }

    /* render pass: LOAD/STORE both attachments; color ends SHADER_READ_ONLY so finished
     * targets are always samplable/presentable, depth stays an attachment */
    VkAttachmentDescription at[2] = {0};
    at[0].format = VK_FORMAT_R8G8B8A8_UNORM;
    at[0].samples = VK_SAMPLE_COUNT_1_BIT;
    at[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; at[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    at[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    at[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    at[0].initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    at[0].finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    at[1] = at[0];
    at[1].format = s_depth_fmt;
    at[1].initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    at[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    VkAttachmentReference cref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkAttachmentReference zref = { 1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sub = {0};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1; sub.pColorAttachments = &cref;
    sub.pDepthStencilAttachment = &zref;
    VkRenderPassCreateInfo rpc = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
    rpc.attachmentCount = 2; rpc.pAttachments = at;
    rpc.subpassCount = 1; rpc.pSubpasses = &sub;
    /* The final colour layout transition must be visible to a later pass sampling
     * this target, even when it already has the descriptor's read-only layout. */
    VkSubpassDependency sampled = {
        .srcSubpass = 0, .dstSubpass = VK_SUBPASS_EXTERNAL,
        .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
    };
    rpc.dependencyCount = 1; rpc.pDependencies = &sampled;
    VKC(vkCreateRenderPass(s_dev, &rpc, NULL, &s_rp));
    /* The interlock path (#2109, sdl3vk.h): the depth-only pass of the RMW runs, the same depth
     * attachment and no colour. The snapshot path creates nothing here. */
    if (s_dst_interlock) {
        VkAttachmentReference zref0 = { 0, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
        VkSubpassDescription zsub = sub;
        zsub.colorAttachmentCount = 0; zsub.pColorAttachments = NULL;
        zsub.pDepthStencilAttachment = &zref0;
        VkRenderPassCreateInfo zrpc = rpc;
        zrpc.dependencyCount = 0; zrpc.pDependencies = NULL;
        zrpc.attachmentCount = 1; zrpc.pAttachments = &at[1]; zrpc.pSubpasses = &zsub;
        VKC(vkCreateRenderPass(s_dev, &zrpc, NULL, &s_rp_rmw));
    }

    /* the transfer staging buffer must hold one full SCALED color image */
    if (!make_buffer(xfer_buffer_bytes(s_scale), VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                     &s_xfer, &s_xfer_m, &s_xfer_map)) return 0;
    for (int i = 0; i < READBACK_FRAMES; i++) {
        ReadbackSlot *r = &s_readback[i];
        cbi.commandBufferCount = 1;
        VKC(vkAllocateCommandBuffers(s_dev, &cbi, &r->cmd));
        VKC(vkCreateFence(s_dev, &fci, NULL, &r->fence));
        if (!make_buffer(readback_bytes(4u), VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                         &r->buf, &r->mem, (void **)&r->map)) return 0;
    }

    /* Set 0: the draw's own texture. Set 2: the destination snapshot (shader blending and the
     * stencil read), bound once per render op, so that the host twin's pass can bind its own. */
    VkDescriptorSetLayoutBinding db[2] = { {0}, {0} };
    for (uint32_t i = 0; i < 2u; i++) {
        db[i].binding = i; db[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        db[i].descriptorCount = 1; db[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dlc = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    dlc.bindingCount = 2; dlc.pBindings = db;   /* the image, and its texels as words */
    VKC(vkCreateDescriptorSetLayout(s_dev, &dlc, NULL, &s_dlayout));
    dlc.bindingCount = 1;
    VKC(vkCreateDescriptorSetLayout(s_dev, &dlc, NULL, &s_dst_dlayout));

    /* Ace Mode's texture filtering (ace.h) can give every entry a second, anisotropic set; the
     * pool doubles for it then, and only then. */
    s_ace_af = g_ace_on ? ace_effective()->af : 0;
    /* Texture scaling and the smart 2D filter (tex_scale.h): Ace runs only. A scaled copy
     * brings its own set (and anisotropic set), so the pool doubles again for it. */
    {
        /* The launch line's texscale and smart2d keys (ace.h): all zero in an authentic run. A
         * request the scaler refuses (a budget outside its range) is unavailable for the run, and
         * one that took is confirmed, so the report never claims a part that did not run. */
        const int want_factor = g_ace_on ? ace_effective()->texscale : 0;
        const int want_smart2d = g_ace_on ? ace_effective()->smart2d : 0;
        char refused[96];
        nk_tex_scale_set_device_vram(device_local_heap());   /* the default budget follows the device */
        const NkTexScaleConfig *xs = nk_tex_scale_init(g_ace_on, want_factor, want_smart2d, refused,
                                                       sizeof(refused));
        s_xs_factor = xs->factor;
        s_xs_smart2d = xs->smart2d;
        if (refused[0] && want_factor) ace_feature_unavailable(ACE_FEATURE_TEXSCALE, refused);
        if (refused[0] && want_smart2d) ace_feature_unavailable(ACE_FEATURE_SMART2D, refused);
        s_xs_reported = 0;   /* confirmed, and its exit report set, once the renderer is up (below) */
    }
    /* Smooth lines (line_strip): Ace runs only, and nothing to smooth at the PSP's own resolution. The request decides:
     * a renderer start at 1x switches the part off, and a later start above 1x has to bring it back. */
    s_smooth_lines = g_ace_on && ace_requested()->lines;
    if (s_smooth_lines && s_scale < 2) ace_set_lines_scale(s_scale);   /* above 1x: once the renderer is up */
    s_light = g_ace_on && ace_requested()->light;   /* what it needs is made below (light_init) */
    tex_repl_init(g_ace_on);
    tex_soft_init();
    {
        /* Sharp game text (glyph_recon.h): Ace runs only. Its image lives in the scaled-copy budget
         * and takes one more descriptor set per entry that has one. */
#ifdef NK_GLYPH_GPU_MUTANT_IGNORE_KEY
        const NkGlyphConfig *gl = nk_glyph_init(g_ace_on, 1);   /* gpu-glyph-mutant: the key ignored; key-off must fail */
#else
        const NkGlyphConfig *gl = nk_glyph_init(g_ace_on, ace_effective()->glyphs);
#endif
        s_glyphs_asked = gl->on;
        s_glyphs = s_glyphs_made = gl->on && s_scale >= NK_GLYPH_MIN_FACTOR && s_scale <= MAX_SCALE;
        if (gl->on && !s_glyphs) {
            char why[96];
            snprintf(why, sizeof why, "render scale %d leaves nothing to sharpen; it takes %d to %d", s_scale,
                     NK_GLYPH_MIN_FACTOR, MAX_SCALE);
            fprintf(stderr, "GLYPHS: idle (%s)\n", why);
            ace_feature_unavailable(ACE_FEATURE_GLYPHS, why);
        }
        if (s_glyphs && !nk_tex_scale_config()->budget_bytes) {
            NkTexScaleConfig c = *nk_tex_scale_config();
            c.budget_bytes = nk_tex_scale_default_budget_bytes();
            nk_tex_scale_configure(&c);
        }
    }
    tex_hm_init();
    /* Per entry: its set (and the anisotropic one), a scaled copy's set (and its anisotropic one), a glyph
     * image's, and a host chain's. Entries evicted but not yet destroyed (tex_evict_lru) keep theirs;
     * with scaled copies, so do the retired ones the GPU may still read (tex_xs_retire). */
    const uint32_t per_entry = (s_ace_af ? 2u : 1u) + (xs_enabled() ? (s_ace_af ? 2u : 1u) : 0u) + (s_glyphs ? 1u : 0u) +
                               (s_hm ? 1u : 0u);
    const uint32_t tex_sets = (MAX_TEX + TEX_RETIRE_MAX) * per_entry + (xs_enabled() ? XS_RETIRE_MAX * (s_ace_af ? 2u : 1u) : 0u);
    s_tex_pool_sets = tex_sets;
    VkDescriptorPoolSize dps = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, tex_sets * 2u };   /* a set has two */
    VkDescriptorPoolCreateInfo dpc = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    dpc.maxSets = tex_sets; dpc.poolSizeCount = 1; dpc.pPoolSizes = &dps;
    dpc.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;   /* LRU eviction */
    VKC(vkCreateDescriptorPool(s_dev, &dpc, NULL, &s_dpool_tex));
    /* the targets' and snapshot's sets, the white set, s_dst_set, and the palettes' sets */
    const uint32_t fixed_sets = FIXED_FILTER_DESCRIPTOR_SETS + 1u + PAL_SLOTS + SPAN_IMAGES * TEX_FILTER_VARIANTS;
    VkDescriptorPoolSize dpsf = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, fixed_sets * 2u };
    dpc.maxSets = fixed_sets; dpc.pPoolSizes = &dpsf;
    dpc.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    VKC(vkCreateDescriptorPool(s_dev, &dpc, NULL, &s_dpool_fix));

    /* Set 1: the GPU T&L parameter arena (#318), or the lamps of light for every pixel (#6401). Every pipeline
     * shares the one layout; only psp_tnl.vert and the light's psp.frag read set 1, and only their draws bind it. */
    VkDescriptorSetLayoutBinding tdb = {0};
    tdb.binding = 0; tdb.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    tdb.descriptorCount = 1;
    tdb.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | (s_light ? VK_SHADER_STAGE_FRAGMENT_BIT : 0u);
    VkDescriptorSetLayoutCreateInfo tdlc = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    tdlc.bindingCount = 1; tdlc.pBindings = &tdb;
    VKC(vkCreateDescriptorSetLayout(s_dev, &tdlc, NULL, &s_tnl_dlayout));
    VkDescriptorPoolSize tdps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, SUBMIT_FRAMES };
    VkDescriptorPoolCreateInfo tdpc = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    tdpc.maxSets = SUBMIT_FRAMES; tdpc.poolSizeCount = 1; tdpc.pPoolSizes = &tdps;
    VKC(vkCreateDescriptorPool(s_dev, &tdpc, NULL, &s_tnl_dpool));

    VkPushConstantRange pcr = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(PushPC) };
    /* Set 3 is a palette (pal_get): one sampled image, so it shares set 0's layout. */
    VkDescriptorSetLayout set_layouts[4] = { s_dlayout, s_tnl_dlayout, s_dst_dlayout, s_dlayout };
    VkPipelineLayoutCreateInfo plc = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    plc.setLayoutCount = 4; plc.pSetLayouts = set_layouts;
    plc.pushConstantRangeCount = 1; plc.pPushConstantRanges = &pcr;
    VKC(vkCreatePipelineLayout(s_dev, &plc, NULL, &s_playout));
    if (s_dst_interlock) {
        /* RMW set 2: the target as a storage image, one set per target slot and one for its
         * host twin, and the shader-depth buffer */
        VkDescriptorSetLayoutBinding rb[2] = { {0}, {0} };
        rb[0].binding = 0; rb[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        rb[0].descriptorCount = 1; rb[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        rb[1].binding = 1; rb[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        rb[1].descriptorCount = 1; rb[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        VkDescriptorSetLayoutCreateInfo rlc = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
        rlc.bindingCount = 2; rlc.pBindings = rb;
        VKC(vkCreateDescriptorSetLayout(s_dev, &rlc, NULL, &s_rmw_dlayout));
        VkDescriptorSetLayout rmw_layouts[4] = { s_dlayout, s_tnl_dlayout, s_rmw_dlayout, s_dlayout };
        plc.pSetLayouts = rmw_layouts;
        VKC(vkCreatePipelineLayout(s_dev, &plc, NULL, &s_playout_rmw));
        VkDescriptorPoolSize rps[2] = { { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2u * MAX_TGT },
                                        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2u * MAX_TGT } };
        VkDescriptorPoolCreateInfo rpci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
        rpci.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        rpci.maxSets = 2u * MAX_TGT; rpci.poolSizeCount = 2; rpci.pPoolSizes = rps;
        VKC(vkCreateDescriptorPool(s_dev, &rpci, NULL, &s_dpool_rmw));
        if (!rmw_zbuf_make(s_tscale, &s_rmw_zbuf, &s_rmw_zbuf_mem, &s_rmw_zbuf_size)) return 0;
    }

    VkShaderModuleCreateInfo smc = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    smc.codeSize = sizeof(k_vert_spv); smc.pCode = k_vert_spv;
    VKC(vkCreateShaderModule(s_dev, &smc, NULL, &s_vs));
    smc.codeSize = sizeof(k_frag_spv); smc.pCode = k_frag_spv;
    VKC(vkCreateShaderModule(s_dev, &smc, NULL, &s_fs));
    kill_variants_init();
    dyn_state_init(vi.dynamic_state);
    s_cache_control = vi.cache_control;
    if (s_dst_interlock) {
        smc.codeSize = sizeof(k_frag_rmw_spv); smc.pCode = k_frag_rmw_spv;
        VKC(vkCreateShaderModule(s_dev, &smc, NULL, &s_fs_rmw));
    }
    /* psp_tnl.vert declares DenormPreserve (it must keep fp32 subnormals to match ge.c bit for
     * bit), which a device may run only with VK_KHR_shader_float_controls and
     * shaderDenormPreserveFloat32. Without them there is no T&L stage: hook_tnl_prim declines
     * and ge.c keeps T&L. */
    s_vs_tnl = VK_NULL_HANDLE;
    if (vi.denorm_preserve_f32) {
        smc.codeSize = sizeof(k_tnl_vert_spv); smc.pCode = k_tnl_vert_spv;
        VKC(vkCreateShaderModule(s_dev, &smc, NULL, &s_vs_tnl));
    }
    if (s_light && !light_init()) {
        ace_feature_unavailable(ACE_FEATURE_LIGHT, "the GPU could not make what it needs");
        light_release();
    }

    /* Shared clamp samplers for render-target and snapshot sampling. The min and mag
     * fields stay independent so Vulkan selects the PSP TFLT field from the footprint. */
    {
        VkSamplerCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
        sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        /* Preserve minification selection without exposing any mip level beyond level 0. */
        sci.maxLod = 0.25f;
        sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        for (unsigned i = 0; i < TEX_FILTER_VARIANTS; i++) {
            sci.magFilter = (i & 1u) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
            sci.minFilter = (i & 2u) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
            VKC(vkCreateSampler(s_dev, &sci, NULL, &s_smp[i]));
        }
    }

    /* 1x1 white texture for untextured draws. Its words stand in every set whose image is not read as words, so it comes before the
     * first of them. */
    {
        VkSamplerCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };   /* nearest: a whole number has no other filter */
        sci.maxLod = VK_LOD_CLAMP_NONE;
        sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        for (unsigned i = 0; i < 4u; i++) {
            sci.addressModeU = (i & 1u) ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_REPEAT;
            sci.addressModeV = (i & 2u) ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_REPEAT;
            VKC(vkCreateSampler(s_dev, &sci, NULL, &s_words_smp[i]));
        }
        uint32_t white = 0xFFFFFFFFu;
        static const TexMipKey no_mip;
        VkImageLayout white_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (!tex_make(1, 1, 1u, 0u, 0, 0, 1, 1, &no_mip,
                      &s_white, &s_white_mem, &s_white_view, &s_white_words, &s_white_smp) ||
            !tex_upload_level(s_white, &white_layout, 0u, 1, &white, 1, 1))
            return 0;
        s_white_set = make_descriptor(s_white_view, s_white_smp, s_dpool_fix);
        if (!s_white_set) return 0;
    }

    /* snapshot image for feedback (self-sampling) draws and the shader-blend dst read (set 2,
     * s_dst_set) */
    if (!make_image(SCL_W, SCL_H, VK_FORMAT_R8G8B8A8_UNORM,
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                    &s_snapimg, &s_snapimg_mem)) return 0;
    if (!make_view(s_snapimg, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, &s_snap_view)) return 0;
    s_snap_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    /* the image sits in every set's binding 1 from the first draw on; move it out of
     * UNDEFINED now so early draws (before the first snapshot copy) are valid */
    if (!cmd_begin()) return 0;
    to_layout(s_cmd, s_snapimg, VK_IMAGE_ASPECT_COLOR_BIT, &s_snap_layout,
              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (!cmd_submit_wait(SR_PERF_GE_INIT)) return 0;
    for (unsigned i = 0; i < TEX_FILTER_VARIANTS; i++) {
        s_snap_set[i] = make_descriptor(s_snap_view, s_smp[i], s_dpool_fix);
        if (!s_snap_set[i]) return 0;
    }
    s_dst_set = make_dst_descriptor(s_snap_view, s_dpool_fix);
    if (!s_dst_set) return 0;
    /* The host twin (32-bit colour, #2050), decided above. */
    if (twin_req && !twin_init(twin_req == 1)) {
        fprintf(stderr, "TWIN: unavailable (the GPU could not make it): native colour at render "
                "scale %dx\n", s_scale);
        if (s_twin_from_key) ace_feature_unavailable(ACE_FEATURE_TWIN, "the GPU could not make it");
        twin_refusal_record(NK_TWIN_REFUSAL_STARTUP);
        twin_release();
        s_twin_unavailable = 1;
        if (s_ssaa > 1) ace_set_ssaa_effective(1, "the host twin, which renders its samples, could not be made");
        s_ssaa = 1;
        s_tscale = s_scale;
    }
    /* Supersampling at render scale 1: the twin draws above 1x from its own vertices (s_tvcpu). */
    if (s_twin && s_ssaa > 1 && s_scale == 1) {
        s_tvcpu = (GpuVert *)malloc((size_t)MAX_VERTS * sizeof(GpuVert));
        if (!s_tvcpu) {
            fprintf(stderr, "TWIN: unavailable (no memory for its vertices): native colour at render scale "
                    "%dx\n", s_scale);
            if (s_twin_from_key) ace_feature_unavailable(ACE_FEATURE_TWIN, "no memory for its vertices");
            twin_refusal_record(NK_TWIN_REFUSAL_ALLOCATION);
            twin_release();
            s_twin_unavailable = 1;
            ace_set_ssaa_effective(1, "no memory for the host twin's vertices");
            s_ssaa = 1;
            s_tscale = s_scale;
        }
    }
    /* A twin the line or SR_GPU_TWIN_COLOR asked for runs: the report says so. A twin that runs only
     * for supersampling (twin_asked 0) is its machinery, not full colour, and is not reported.
     * The selftest's failing-befores: a running twin is never confirmed (KEY_CONFIRM, the line asked
     * for it), a twin the line did not ask for is not reported (TWIN_REPORT, SR_GPU_TWIN_COLOR), or
     * supersampling's own twin is reported as full colour (SSAA_REPORT). */
#ifdef SR_TWIN_SELFTEST_GPU_SSAA_REPORT
    twin_asked = 1;
#endif
    if (s_twin && twin_asked) {
#if !defined(SR_TWIN_SELFTEST_GPU_KEY_CONFIRM) && !defined(SR_TWIN_SELFTEST_GPU_TWIN_REPORT)
        ace_set_twin_running();
#endif
    }

#ifdef SR_GPU_COHERENCE_SELFTEST
    if (s_selftest_init_fail) {   /* init-fail: a failure after every part's set-up */
        fprintf(stderr, "gegpu: init failure injected (selftest)\n");
        return 0;
    }
#endif
    /* The last step that can fail (#2578), before the pipeline cache opens. */
    if (!startup_check()) return 0;
    /* Last, so a failed init leaves no query pool and the switch off. */
    if (sr_perf_gpu_timestamps_requested()) (void)ts_setup(vi.queue_family);
    /* Open the driver cache before creating any pipelines. */
    pcache_open((VkPhysicalDevice)vi.physical);
    general_load();
    /* The unmasked color, alpha and depth clear uses this regular pipeline (#2361).
     * Create it before guest lists run so their first clear need not compile it. */
    PipeKey clear_key = pipe_clear_key(0x701u,
        VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT, 1);
    clear_key.nokill = (uint8_t)s_kill_variants;   /* a clear sprite passes no test (kill_variant_key) */
    if (!pipe_get(&clear_key))
        fprintf(stderr, "gegpu: clear pipeline warmup failed; first use will retry\n");
    /* Where that one serves every ordinary draw, the interlock's two are the only others a game can ask for (#4076). They hold no
     * blending, so they serve a device that sets culling and depth alone as well. Light for every pixel (#6401) has shaders of its own, so
     * one more. With depth=32 a leaning depth test (PipeKey.zbias) is a second kind of each. */
    for (int lean = 0; s_dyn_state && lean <= s_depth32; lean++) {
        PipeKey key = clear_key;
        key.zbias = (uint8_t)lean;
        int made = !lean || s_dyn_state != 2 || pipe_get(&key);
        if (s_light && s_dyn_state == 2) {
            PipeKey lit = key;
            lit.nokill = 0;
            lit.light = 1;
            made = pipe_get(&lit) && made;
        }
        for (int zshader = 0; s_dst_interlock && zshader < (s_depth32 ? 1 : 2); zshader++) made = pipe_get_rmw(&key, zshader) && made;
        if (!made) fprintf(stderr, "gegpu: pipeline warmup failed; first use will retry\n");
    }
    s_readback_commit_failures = 0;
    /* Registered only now, after the last step that can fail: a failed init registers nothing
     * (ge_gpu.h), so the Ace report never confirms a part the software rasterizer stood in for. */
    sr_perf_set_gpu_replay_source(gpu_replay_snapshot);
    if (s_xs_factor) ace_confirm(ACE_FEATURE_TEXSCALE);
    if (s_xs_smart2d) ace_confirm(ACE_FEATURE_SMART2D);
    if (s_xs_factor || s_xs_smart2d) ace_set_exit_report(ACE_FEATURE_TEXSCALE, tex_xs_report);
    if (s_smooth_lines && s_scale > 1) ace_set_lines_scale(s_scale);
    if (s_glyphs) ace_confirm(ACE_FEATURE_GLYPHS);   /* the renderer that rebuilds is up */
    if (s_ace_af) ace_confirm(ACE_FEATURE_AF);       /* ... the one that filters */
    if (s_depth32) ace_confirm(ACE_FEATURE_DEPTH);   /* ... and the one that tests at 32 bits */
    if (s_light) ace_confirm(ACE_FEATURE_LIGHT);     /* ... and the one that lights every pixel */
    ge_pixel_light_enable(s_light);
    s_ready = 1;
    prewarm_open();
    special_open();
    ge_set_gpu_hooks(&k_hooks);
    fprintf(stderr, "gegpu: full GPU GE active (persistent targets, %s, states it cannot draw go to the "
                    "software rasterizer, counted by reason)\n",
            s_async_submit ? "8-slot async render/snapshot batching" : "exact synchronous submits");
    if (s_cpu_profile)
        fprintf(stderr, "gegpu: aggregate CPU profiling enabled\n");
    fprintf(stderr, "gegpu: exact texture byte-shadow reuse %s (bounded at %u MiB)\n",
            s_tex_shadow_enabled ? "enabled" : "disabled", TEX_SHADOW_MAX_BYTES >> 20);
    if (s_async_submit) {
        if (s_xfer_ring_bytes)
            fprintf(stderr, "gegpu: command-buffer batch limit=%u upload-ring=%llu KiB/slot alignment=%llu\n",
                    s_submit_batch_ops, (unsigned long long)(s_xfer_ring_bytes >> 10),
                    (unsigned long long)s_xfer_align);
        else
            fprintf(stderr, "gegpu: command-buffer batch limit=%u upload-ring=disabled (exact shared-xfer boundaries)\n",
                    s_submit_batch_ops);
    }
    return 1;
}

int gegpu_init(void) {
    s_dev = VK_NULL_HANDLE;   /* set by the first step, once sdl3vk lends its device */
    s_twin_refusal = NK_TWIN_REFUSAL_NONE;
    s_twin_refusal_reported = 0;
    s_twin_unavailable = 0;   /* another graphics card than before may have it (#5857) */
    if (gegpu_init_parts()) {
        /* A graphics restart starts as the launch did, then takes the scale the player picked since
         * (#3391), by the same steps: supersampling is fitted to it again. A new graphics card that
         * can't have it stays at the launch's scale and says so. A higher picked scale may itself be what
         * loses the device, so it is given up before the restart is: in the last two tries when a new device was
         * lost before in this count, and in the last one anyway, since no other try comes after it. A
         * driver that was only slow to come back keeps it in the ninth. A lower one always stays: the
         * launch's scale would only ask for more. */
        const unsigned tries = sdl3vk_restart_tries();
        if (s_scale_picked > s_scale && tries > PICKED_SCALE_TRIES &&
            (sdl3vk_restart_devices() > 1u || tries >= SDL3VK_RESTART_TRIES)) {
            fprintf(stderr, "gegpu: render scale %dx is given up in try %u of %u: going on at %dx\n", s_scale_picked,
                    tries, SDL3VK_RESTART_TRIES, s_scale);
            s_scale_picked = 0;
        }
        if (s_scale_picked && s_scale_picked != s_scale) (void)gegpu_set_render_scale(s_scale_picked, NULL, 0);
        return 1;
    }
    /* A failed init leaves nothing behind (the host falls back to the software renderer and
     * sdl3vk later destroys the device): what its steps made goes once the device is idle. */
    if (s_dev) {
        if (!sdl3vk_device_lost()) (void)vkDeviceWaitIdle(s_dev);
        gegpu_release();
    }
    return 0;
}

void gegpu_shutdown(void) {
    ge_thread_gate(GE_THREAD_WAIT_END);
    if (!s_ready) return;
    submit_pending();
    (void)cmd_drain(GEGPU_BOUNDARY_LIFETIME);
    for (int i = 0; i < READBACK_FRAMES; i++)
        (void)readback_finish(&s_readback[i], 1, 0);
    /* Presentation uses the same device but owns separate fences/semaphores. Shutdown is
     * a real resource-lifetime boundary, so retire all device work before destroying any
     * object that a recorded command or descriptor can reference. A lost device has none left. */
    const int lost = sdl3vk_device_lost();
    if (!lost) {
        (void)vkDeviceWaitIdle(s_dev);
        s_scale_picked = 0;   /* the run ends: the next start has the launch's scale */
    }
    stats_emit(1);
    if (s_fallback_stats) fallback_summary();
    {
        char failures[256];
        if (failures_line(failures, sizeof failures)) fputs(failures, stderr);
    }
    if (s_cnt_movie_tex || s_cnt_movie_present_tex || s_cnt_movie_present_target || s_cnt_movie_present_ge)
        fprintf(stderr, "gegpu: movie frames (#2111): %lu presents of a drawn movie picture, %lu of one "
                        "decoded into the target; %lu texture uploads were movie pictures; %lu presents "
                        "while a picture was held stayed GE frames; %llu notes dropped\n",
                s_cnt_movie_present_tex, s_cnt_movie_present_target, s_cnt_movie_tex, s_cnt_movie_present_ge,
                (unsigned long long)sr_movie_dropped());
    /* The device is idle: every pipeline this run made is in the cache. A lost device's cache and key
     * list are not kept, as the pipelines that lost it may be in them; the files stay as they were. */
    special_close(!lost);  /* first: the workers use the caches */
    prewarm_close(!lost);
    pcache_close(!lost);
    if (s_ts_on) {
        /* The device is idle: the recordings still marked in flight have their times too. */
        for (uint32_t i = 0; i < SUBMIT_FRAMES && !lost; i++)
            if (s_submit[i].in_flight) ts_collect(&s_submit[i]);
        for (int i = 0; i < SR_PERF_GE_REASON_COUNT; i++) s_ts_total_ns[i] += s_ts_ns[i];
        ts_report(1);
        vkDestroyQueryPool(s_dev, s_ts_pool, NULL);
        s_ts_pool = VK_NULL_HANDLE;
        s_ts_on = 0;
    }
    /* A later gegpu_init starts its totals from zero. */
    memset(s_ts_ns, 0, sizeof s_ts_ns);
    memset(s_ts_total_ns, 0, sizeof s_ts_total_ns);
    s_ts_buffers = s_ts_presents = s_ts_total_presents = 0;
    s_ts_unavailable = 0;
    ge_set_gpu_hooks(NULL);
    s_ready = 0;
    gegpu_release();
}

/* Releases every object gegpu_init's steps make, once the device has retired its work: at
 * shutdown, and after an init that failed part way (a handle never made is skipped). */
static void gegpu_release(void) {
    g_ge_whole_depth = 0;   /* ge.c draws alone from here: the PSP's depth */
    for (int i = 0; i < MAX_WING; i++) wing_release(&s_wings[i]);
    if (s_cnt_wide_present)
        fprintf(stderr, "gegpu: Fill presented %lu pictures, %lu of them with black wings\n",
                s_cnt_wide_present, s_cnt_wide_black);
    s_cnt_wide_present = s_cnt_wide_black = 0;
    /* gegpu_shutdown printed their exit line: a later gegpu_init says each first failure again. */
    s_cnt_tex_evict_failed = s_cnt_target_kept = s_cnt_fallback_refused = s_cnt_target_failed = 0;
    s_cnt_past_vram_end = s_cnt_image_failed = 0;
    s_image_failed_said_n = s_image_failed_said_other = 0;
    atomic_store_explicit(&s_target_memory_failed, 0, memory_order_release);
    wide_image_free(0);
    for (int i = 0; i < MAX_TGT; i++) target_destroy(&s_tgts[i]);
    depth_slots_release();
    for (int i = 0; i < s_tex_n; i++) tex_entry_free(&s_tex[i]);
    s_tex_n = 0;
    tex_left_destroy();
    tex_index_rebuild();
    for (int i = 0; i < s_tex_retired_n; i++) tex_entry_free(&s_tex_retired[i].e);
    s_tex_retired_n = 0;
    s_submit_done = s_submit_serial;   /* the device is idle: every retired copy can go */
    fb_retire_collect();
    tex_xs_retire_collect();
    tex_hm_shutdown();
    if (s_glyphs_asked) {
        glyph_report();
        s_glyphs_asked = s_glyphs = s_glyphs_made = 0;
    }
    s_smooth_lines = 0;
    if (s_light)
        fprintf(stderr, "ACE_MODE: light pixel (%lu triangles had their light worked out for every pixel)\n", s_cnt_light_tris);
    s_cnt_light_tris = 0;
    light_release();
    tex_dump_shutdown();   /* its exit line; nothing else depends on it */
    tex_repl_shutdown();   /* the exit line, the pack closed; the scaled-copy machinery it used goes next */
    tex_soft_shutdown();
    if (s_xs_factor || s_xs_smart2d) {
        nk_tex_scale_shutdown();
        tex_xs_report();
        ace_set_exit_report(ACE_FEATURE_TEXSCALE, NULL);
        s_xs_factor = s_xs_smart2d = 0;
    }
    nk_tex_scale_shutdown();   /* the workers a texture dump alone started (a no-op once stopped above) */
    for (int i = 0; i < s_pipe_n; i++)
        if (s_pipes[i].pipe) vkDestroyPipeline(s_dev, s_pipes[i].pipe, NULL);
    s_pipe_n = 0;
    free(s_pipes);
    s_pipes = NULL;
    s_pipe_cap = 0;
    pipe_index_free(&s_pipe_idx);
    for (int m = 0; m < 2; m++) {
        for (int i = 0; i < s_rmw_pipe_n[m]; i++)
            if (s_rmw_pipes[m][i].pipe) vkDestroyPipeline(s_dev, s_rmw_pipes[m][i].pipe, NULL);
        free(s_rmw_pipes[m]);
        s_rmw_pipes[m] = NULL;
        s_rmw_pipe_n[m] = s_rmw_pipe_cap[m] = 0;
        pipe_index_free(&s_rmw_pipe_idx[m]);
    }
    kill_variants_release();
    if (s_fs_rmw) vkDestroyShaderModule(s_dev, s_fs_rmw, NULL);
    s_fs_rmw = VK_NULL_HANDLE;

    if (s_white_set) vkFreeDescriptorSets(s_dev, s_dpool_fix, 1, &s_white_set);
    for (unsigned i = 0; i < TEX_FILTER_VARIANTS; i++)
        if (s_snap_set[i]) vkFreeDescriptorSets(s_dev, s_dpool_fix, 1, &s_snap_set[i]);
    if (s_dst_set) vkFreeDescriptorSets(s_dev, s_dpool_fix, 1, &s_dst_set);
    s_dst_set = VK_NULL_HANDLE;
    pal_release();
    span_images_release();
    if (s_dpool_tex) vkDestroyDescriptorPool(s_dev, s_dpool_tex, NULL);
    if (s_dpool_fix) vkDestroyDescriptorPool(s_dev, s_dpool_fix, NULL);
    if (s_twin || s_cnt_twin_alloc_fail)
        fprintf(stderr, "TWIN: exit (ops=%lu, copies=%lu, reseeds=%lu, authentic_presents=%lu, "
                "alloc_failures=%lu%s)\n", s_cnt_twin_ops, s_cnt_twin_copies, s_cnt_twin_reseed,
                s_cnt_twin_present_auth, s_cnt_twin_alloc_fail, s_twin ? "" : ", off since the failure");
    twin_release();

    if (s_white_smp) vkDestroySampler(s_dev, s_white_smp, NULL);
    for (unsigned i = 0; i < 4u; i++)
        if (s_words_smp[i]) vkDestroySampler(s_dev, s_words_smp[i], NULL);
    if (s_white_words) vkDestroyImageView(s_dev, s_white_words, NULL);
    if (s_white_view) vkDestroyImageView(s_dev, s_white_view, NULL);
    if (s_white) vkDestroyImage(s_dev, s_white, NULL);
    if (s_white_mem) vkFreeMemory(s_dev, s_white_mem, NULL);
    if (s_snap_view) vkDestroyImageView(s_dev, s_snap_view, NULL);
    if (s_snapimg) vkDestroyImage(s_dev, s_snapimg, NULL);
    if (s_snapimg_mem) vkFreeMemory(s_dev, s_snapimg_mem, NULL);
    for (unsigned i = 0; i < TEX_FILTER_VARIANTS; i++)
        if (s_smp[i]) vkDestroySampler(s_dev, s_smp[i], NULL);

    if (s_xfer_map) vkUnmapMemory(s_dev, s_xfer_m);
    if (s_xfer) vkDestroyBuffer(s_dev, s_xfer, NULL);
    if (s_xfer_m) vkFreeMemory(s_dev, s_xfer_m, NULL);
    for (int i = 0; i < SUBMIT_FRAMES; i++) {
        SubmitSlot *slot = &s_submit[i];
        if (slot->vmap) vkUnmapMemory(s_dev, slot->vbuf_mem);
        if (slot->vbuf) vkDestroyBuffer(s_dev, slot->vbuf, NULL);
        if (slot->vbuf_mem) vkFreeMemory(s_dev, slot->vbuf_mem, NULL);
        if (slot->xfer_map) vkUnmapMemory(s_dev, slot->xfer_mem);
        if (slot->xfer) vkDestroyBuffer(s_dev, slot->xfer, NULL);
        if (slot->xfer_mem) vkFreeMemory(s_dev, slot->xfer_mem, NULL);
        if (slot->tmap) vkUnmapMemory(s_dev, slot->tbuf_mem);
        if (slot->tbuf) vkDestroyBuffer(s_dev, slot->tbuf, NULL);
        if (slot->tbuf_mem) vkFreeMemory(s_dev, slot->tbuf_mem, NULL);
        if (slot->pmap) vkUnmapMemory(s_dev, slot->pbuf_mem);
        if (slot->pbuf) vkDestroyBuffer(s_dev, slot->pbuf, NULL);
        if (slot->pbuf_mem) vkFreeMemory(s_dev, slot->pbuf_mem, NULL);
        if (slot->fence) vkDestroyFence(s_dev, slot->fence, NULL);
        memset(slot, 0, sizeof(*slot));
    }
    for (int i = 0; i < READBACK_FRAMES; i++) {
        ReadbackSlot *r = &s_readback[i];
        if (r->map) vkUnmapMemory(s_dev, r->mem);
        if (r->buf) vkDestroyBuffer(s_dev, r->buf, NULL);
        if (r->mem) vkFreeMemory(s_dev, r->mem, NULL);
        if (r->fence) vkDestroyFence(s_dev, r->fence, NULL);
        memset(r, 0, sizeof(*r));
    }

    if (s_vs) vkDestroyShaderModule(s_dev, s_vs, NULL);
    if (s_fs) vkDestroyShaderModule(s_dev, s_fs, NULL);
    if (s_vs_tnl) vkDestroyShaderModule(s_dev, s_vs_tnl, NULL);
    if (s_tnl_dpool) vkDestroyDescriptorPool(s_dev, s_tnl_dpool, NULL);
    if (s_tnl_dlayout) vkDestroyDescriptorSetLayout(s_dev, s_tnl_dlayout, NULL);
    s_vs_tnl = VK_NULL_HANDLE; s_tnl_dpool = VK_NULL_HANDLE; s_tnl_dlayout = VK_NULL_HANDLE;
    free(s_tnl_vcpu); free(s_tnl_pcpu); free(s_tnl_box);
    s_tnl_vcpu = NULL; s_tnl_pcpu = NULL; s_tnl_box = NULL;
    s_tnl_ready = 0; s_ntnl = s_ntnlp = 0;
    if (s_playout) vkDestroyPipelineLayout(s_dev, s_playout, NULL);
    if (s_rp) vkDestroyRenderPass(s_dev, s_rp, NULL);
    if (s_dlayout) vkDestroyDescriptorSetLayout(s_dev, s_dlayout, NULL);
    if (s_dst_dlayout) vkDestroyDescriptorSetLayout(s_dev, s_dst_dlayout, NULL);
    s_dst_dlayout = VK_NULL_HANDLE;
    if (s_playout_rmw) vkDestroyPipelineLayout(s_dev, s_playout_rmw, NULL);
    if (s_rp_rmw) vkDestroyRenderPass(s_dev, s_rp_rmw, NULL);
    if (s_rmw_dlayout) vkDestroyDescriptorSetLayout(s_dev, s_rmw_dlayout, NULL);
    if (s_dpool_rmw) vkDestroyDescriptorPool(s_dev, s_dpool_rmw, NULL);
    if (s_rmw_zbuf) vkDestroyBuffer(s_dev, s_rmw_zbuf, NULL);
    if (s_rmw_zbuf_mem) vkFreeMemory(s_dev, s_rmw_zbuf_mem, NULL);
    s_playout_rmw = VK_NULL_HANDLE; s_rp_rmw = VK_NULL_HANDLE;
    s_rmw_dlayout = VK_NULL_HANDLE; s_dpool_rmw = VK_NULL_HANDLE;
    s_rmw_zbuf = VK_NULL_HANDLE; s_rmw_zbuf_mem = VK_NULL_HANDLE; s_rmw_zbuf_size = 0;
    s_dst_interlock = 0;
    if (s_pool) vkDestroyCommandPool(s_dev, s_pool, NULL);
    /* Nothing names a released object any more: a later init (or its failure) starts clean. */
    s_pool = VK_NULL_HANDLE; s_rp = VK_NULL_HANDLE; s_playout = VK_NULL_HANDLE; s_dlayout = VK_NULL_HANDLE;
    s_dpool_tex = VK_NULL_HANDLE; s_dpool_fix = VK_NULL_HANDLE; s_white_set = VK_NULL_HANDLE;
    memset(s_snap_set, 0, sizeof s_snap_set);
    s_vs = VK_NULL_HANDLE; s_fs = VK_NULL_HANDLE;
    memset(s_words_smp, 0, sizeof s_words_smp);
    s_white_smp = VK_NULL_HANDLE; s_white_view = VK_NULL_HANDLE; s_white_words = VK_NULL_HANDLE; s_white = VK_NULL_HANDLE;
    s_white_mem = VK_NULL_HANDLE;
    s_snap_view = VK_NULL_HANDLE; s_snapimg = VK_NULL_HANDLE; s_snapimg_mem = VK_NULL_HANDLE;
    memset(s_smp, 0, sizeof s_smp);
    s_xfer_map = NULL; s_xfer = VK_NULL_HANDLE; s_xfer_m = VK_NULL_HANDLE;

    s_cmd = VK_NULL_HANDLE;
    s_cmd_slot = NULL;
    s_cmd_failed = 0;   /* its command pool is gone: the next init records afresh */
    s_snap_src = NULL;
    s_snap_srcgen = 0;
    s_tsnap_src = NULL;
    s_cur = NULL;
    s_nbatch = s_nwbatch = s_nverts = 0;
    s_wing_dst = NULL;
    s_tmpl_ok = 0;   /* the state template names a descriptor set and a pipeline */
    s_flushgen++;
    s_tex_cur = NULL;
    s_tex_plain_set = VK_NULL_HANDLE;
}
