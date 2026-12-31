// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors
// Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
// Modified by Nakagawa Recomp contributors, 2026-08-10.
// See NOTICE.md for upstream lineage and modification provenance.

#ifndef GE_GPU_H
#define GE_GPU_H

#include <stdint.h>
#include <stdlib.h>

#include "../../core/nk_shared_helpers.h"

/* Pure parser for the render-scale environment (Settings > Internal Render
 * Resolution). The explicit diagnostic SR_GPU_SCALE wins when present; otherwise
 * the player-facing SR_RESOLUTION_SCALE is used. Values clamp to
 * [1, max_scale]; missing or non-numeric input yields 1 (native). */
static inline int sr_parse_render_scale(const char *gpu_scale,
                                        const char *res_scale,
                                        int max_scale) {
    const char *raw = (gpu_scale && gpu_scale[0]) ? gpu_scale : res_scale;
    if (!raw || !raw[0]) return 1;
    long parsed = strtol(raw, NULL, 10);
    if (parsed < 1) return 1;
    if (max_scale >= 1 && parsed > (long)max_scale) return max_scale;
    return (int)parsed;
}

/* The largest render scale; the smallest is 1, the PSP's own 480x272. */
#define GEGPU_RENDER_SCALE_MAX 4

#ifdef __cplusplus
extern "C" {
#endif

/* Create the Vulkan objects (shares the sdl3vk device; sdl3vk_init() must have
 * succeeded) and register the capture hooks with ge.c. Returns 1 on success; on
 * failure nothing is registered and the software rasterizer runs unchanged. */
int  gegpu_init(void);

/* GE sync points ("listend", "xfersrc"); the backend decides what each requires.
 * Safe to call when idle/uninitialized. */
void gegpu_flush(const char *reason);

/* Present the framebuffer at fbaddr straight from its GPU image. The result is one of:
 * GEGPU_PRESENT_SHOWN: the frame is on screen.
 * GEGPU_PRESENT_WINDOW_CLOSED: the user closed the window.
 * GEGPU_PRESENT_NOT_RESIDENT: no GPU-valid target owns the address (e.g. CPU-written movie
 *   frames); the caller should convert guest VRAM instead.
 * GEGPU_PRESENT_TARGET_FAILED: a GPU-valid target exists, but preparing or presenting it failed,
 *   so its newest pixels may exist only in the GPU image. The caller must make guest VRAM current
 *   with gegpu_sync_guest_fb() before converting it, or decline the frame.
 * GEGPU_PRESENT_DISPLAY_BUSY: the display still holds every image and the present did not wait
 *   (SDL3VK_PRESENT_DISPLAY_BUSY); the frame is not shown and nothing failed.
 * SHOWN, WINDOW_CLOSED and DISPLAY_BUSY keep the values sdl3vk_present_image_ex() returns for
 * them. */
#define GEGPU_PRESENT_DISPLAY_BUSY 2
#define GEGPU_PRESENT_SHOWN 1
#define GEGPU_PRESENT_WINDOW_CLOSED 0
#define GEGPU_PRESENT_NOT_RESIDENT (-1)
#define GEGPU_PRESENT_TARGET_FAILED (-2)
int  gegpu_present(unsigned int fbaddr, int fmt, unsigned int stride);
int  gegpu_capture_materialize(void);
int  gegpu_replay_reset(void);

/* Complete guest-framebuffer geometry used by the explicit snapshot boundary. The
 * visible extent is separate from stride because PSP display buffers commonly have
 * padding columns that are not part of the published image. */
typedef struct GeGpuFbDescriptor {
    uint32_t addr;
    uint32_t format;
    uint32_t stride;
    uint32_t width;
    uint32_t height;
} GeGpuFbDescriptor;

typedef struct GeGpuFbSpan {
    uint32_t base;
    uint32_t bytes_per_pixel;
    uint32_t row_pitch;
    uint32_t total_bytes;
    int in_vram;
    uint32_t vram_offset;
} GeGpuFbSpan;

#define GEGPU_FB_MAX_STRIDE 1024u
#define GEGPU_FB_MAX_HEIGHT 1024u
#define GEGPU_VRAM_BYTES    0x00200000u

int gegpu_validate_guest_fb_descriptor(const GeGpuFbDescriptor *desc,
                                       GeGpuFbSpan *out_span, const char **why);

/* Memory type for a host-mapped buffer: `type_flags` are the device's per-type Vulkan
 * property flags, `allowed_bits` the buffer's memoryTypeBits, and `cpu_reads` nonzero for a
 * buffer the GPU copies into for the CPU to read. Returns UINT32_MAX when no allowed type is
 * host-visible and host-coherent. */
uint32_t gegpu_pick_host_mem_type(const uint32_t *type_flags, uint32_t type_count,
                                  uint32_t allowed_bits, int cpu_reads);

typedef enum GeGpuSyncResult {
    GEGPU_SYNC_FAILED = -1,
    GEGPU_SYNC_OK = 1,
    GEGPU_SYNC_NO_TARGET = 2,
} GeGpuSyncResult;

/* Materialize a live GPU target into guest memory, or prove that no target owns the
 * validated span. This is target-scoped and does not make ordinary presentation wait. */
int gegpu_sync_guest_fb(const GeGpuFbDescriptor *desc);

/* One guest flip (the display's frame swap), counted before the presenter's slot rule or the
 * on-screen keyboard can drop it: the clock of the host mip chain's build budget and streaming
 * windows (ENHANCEMENT_CONTRACT.md 10.16), which must not depend on how fast the host presents. */
void gegpu_note_guest_flip(void);

typedef enum GeGpuReplayBoundaryKind {
    GEGPU_BOUNDARY_RENDER_SNAPSHOT = 0,
    GEGPU_BOUNDARY_TEXTURE_UPLOAD,
    GEGPU_BOUNDARY_TARGET_UPLOAD,
    GEGPU_BOUNDARY_DEPTH_UPLOAD,
    GEGPU_BOUNDARY_READBACK,
    GEGPU_BOUNDARY_PRESENT,
    GEGPU_BOUNDARY_LIFETIME,
    GEGPU_BOUNDARY_OTHER,
    GEGPU_BOUNDARY_COUNT,
} GeGpuReplayBoundaryKind;

typedef struct GeGpuReplayBoundaryStats {
    unsigned long long submits;
    unsigned long long submit_ns;
    unsigned long long waits;
    unsigned long long wait_ns;
} GeGpuReplayBoundaryStats;

typedef enum GeGpuCpuPhase {
    GEGPU_CPU_STATE_PREP = 0,
    GEGPU_CPU_STATE_KEY,
    GEGPU_CPU_PIPELINE_LOOKUP,
    GEGPU_CPU_PIPELINE_CREATE,
    GEGPU_CPU_DESCRIPTOR_ALLOC,
    GEGPU_CPU_DESCRIPTOR_UPDATE,
    GEGPU_CPU_BIND_RECORD,
    GEGPU_CPU_OBJECT_LOOKUP,
    GEGPU_CPU_TEXTURE_DECODE,
    GEGPU_CPU_TEXTURE_SHADOW,
    GEGPU_CPU_VERTEX_PREP,
    GEGPU_CPU_SNAPSHOT_TARGET,
    GEGPU_CPU_SNAPSHOT_DECISION,
    GEGPU_CPU_SNAPSHOT_REGION,
    GEGPU_CPU_SNAPSHOT_METADATA,
    GEGPU_CPU_COMMAND_RECORD,
    GEGPU_CPU_MEMCPY,
    GEGPU_CPU_HEAP,
    GEGPU_CPU_PHASE_COUNT,
} GeGpuCpuPhase;

typedef struct GeGpuCpuPhaseStats {
    unsigned long long calls;
    unsigned long long ns;
} GeGpuCpuPhaseStats;

typedef struct GeGpuCpuProfileStats {
    int enabled;
    GeGpuCpuPhaseStats phase[GEGPU_CPU_PHASE_COUNT];
    GeGpuCpuPhaseStats hook_phase[GEGPU_CPU_PHASE_COUNT];
    unsigned long long hook_calls;
    unsigned long long hook_submit_ns;
    unsigned long long hook_wait_ns;
    unsigned long long state_key_builds;
    unsigned long long state_cache_hits;
    unsigned long long state_cache_misses;
    unsigned long long pipeline_hits;
    unsigned long long pipeline_misses;
    unsigned long long pipeline_creations;
    unsigned long long descriptor_allocations;
    unsigned long long descriptor_updates;
    unsigned long long pipeline_binds;
    unsigned long long pipeline_bind_redundant;
    unsigned long long descriptor_binds;
    unsigned long long descriptor_bind_redundant;
    unsigned long long texture_hits;
    unsigned long long texture_misses;
    unsigned long long texture_shadow_checks;
    unsigned long long texture_shadow_hits;
    unsigned long long texture_shadow_bytes;
    unsigned long long snapshot_requests;
    unsigned long long snapshot_copies;
    unsigned long long vertex_bytes;
    unsigned long long memcpy_bytes;
    unsigned long long target_calls;
    unsigned long long target_fast_hits;
    unsigned long long target_acquires;
    unsigned long long ensure_room_calls;
    unsigned long long ensure_room_flushes;
    unsigned long long append_calls;
    unsigned long long append_compare_calls;
    unsigned long long append_merges;
} GeGpuCpuProfileStats;

/* The PSP windows for which the Vulkan tests allow a difference in a native colour field.
 * Shared with the Authentic start log (#6092). All other windows in these tests must match. */
#define GR_VK_DIVERGENT_MAX_DELTA 2u
static const char *const k_gr_vk_divergent[] = {
    "b-sa-isa", "b-dc-sc", "b-idc-isc", "b-da-ida", "b-sub-sa-fix", "b-rsub-sa-isa",
    "tf-mod-rgb", "tf-mod-rgb-x2", "tf-mod-rgba", "tf-mod-rgba-x2", "tf-dec-rgba",
    "tf-dec-rgba-x2", "tf-bld-rgb", "tf-bld-rgb-x2", "tf-bld-rgba", "tf-bld-rgba-x2",
    "tf-mod-rgba-1", "tfa-mod-rgba", "tfa-bld-rgba", "tfa-add-rgba",
};
static const char *const k_gf_vk_near[] = {
    "sp-one",      /* the highlight times the texture: 1 off */
};
static const char *const k_dxt_vk_near[] = {
    "al-dxt1", "al-dxt3", "al-dxt5-a", "al-dxt5-b",
};

/* Why a primitive left the Vulkan batch model for ge.c's software rasterizer. psp.frag runs the
 * color test; COLOR_TEST names only the color-test draws whose colour psp.frag cannot reproduce exactly
 * (ge_gpu.c color_test_colour_inexact), and the exact ones ge.c draws after them in the same
 * colour buffer (color_test_soft); GEGPU_CTEST_* below splits it by cause. WRITE_MASK covers partial
 * masks with varying highlights. MIPS stays in the counters for compatibility (#6074). */
enum {
    GEGPU_FALLBACK_STENCIL, GEGPU_FALLBACK_COLOR_TEST, GEGPU_FALLBACK_LOGIC_OP,
    GEGPU_FALLBACK_WRITE_MASK, GEGPU_FALLBACK_RAM_FB, GEGPU_FALLBACK_WIDE_STRIDE,
    GEGPU_FALLBACK_MIPS, GEGPU_FALLBACK_LINE, GEGPU_FALLBACK_POINT,
    GEGPU_FALLBACK_TEXTURE, GEGPU_FALLBACK_REASONS
};

/* Each reason's token in the render_fallback boot event and the player (#2151); NULL out of range. */
static inline const char *gegpu_fallback_token(int reason) {
    static const char *const tokens[GEGPU_FALLBACK_REASONS] = {
        "stencil", "color_test", "logic_op", "write_mask", "ram_fb", "wide_stride", "mips",
        "line", "point", "texture",
    };
    return reason >= 0 && reason < GEGPU_FALLBACK_REASONS ? tokens[reason] : NULL;
}

/* The render_fallback boot event and the player name these reasons as nk_shared_helpers.h's
 * NkRenderEffect, in this order (#2151); the rule that decides when one is reported is there
 * too (NK_RENDER_FALLBACK_*). */
_Static_assert(GEGPU_FALLBACK_REASONS == (int)NK_RENDER_EFFECT_COUNT &&
               GEGPU_FALLBACK_STENCIL == (int)NK_RENDER_EFFECT_STENCIL &&
               GEGPU_FALLBACK_COLOR_TEST == (int)NK_RENDER_EFFECT_COLOR_TEST &&
               GEGPU_FALLBACK_LOGIC_OP == (int)NK_RENDER_EFFECT_LOGIC_OP &&
               GEGPU_FALLBACK_WRITE_MASK == (int)NK_RENDER_EFFECT_WRITE_MASK &&
               GEGPU_FALLBACK_RAM_FB == (int)NK_RENDER_EFFECT_RAM_FB &&
               GEGPU_FALLBACK_WIDE_STRIDE == (int)NK_RENDER_EFFECT_WIDE_STRIDE &&
               GEGPU_FALLBACK_MIPS == (int)NK_RENDER_EFFECT_MIPS &&
               GEGPU_FALLBACK_LINE == (int)NK_RENDER_EFFECT_LINE &&
               GEGPU_FALLBACK_POINT == (int)NK_RENDER_EFFECT_POINT &&
               GEGPU_FALLBACK_TEXTURE == (int)NK_RENDER_EFFECT_TEXTURE,
               "the render_fallback event names the GE's fallback reasons in their order");

/* Why a color-test primitive went to ge.c: GEGPU_FALLBACK_COLOR_TEST split by cause (#3283). The
 * first that applies names it, in this order: GOURAUD, Gouraud shading of vertex colours that
 * differ (T&L: always); FOG, a transform-mode triangle whose vertices' fog factors differ (T&L:
 * always); MIPS, mip levels; FILTER, one TEXFILTER field linear and the other nearest on a
 * transform-mode triangle whose vertices' 1/w differ (T&L: always); LINE_FUNC, a textured line's texture function (no state gives it since
 * #3284; it keeps its place in the counts); RUN, a primitive psp.frag could draw exactly, after ge.c drew
 * the last one into the same colour buffer (ge_gpu.c color_test_soft). */
enum {
    GEGPU_CTEST_GOURAUD, GEGPU_CTEST_FOG, GEGPU_CTEST_MIPS, GEGPU_CTEST_FILTER,
    GEGPU_CTEST_LINE_FUNC, GEGPU_CTEST_RUN, GEGPU_CTEST_CAUSES
};

/* Each cause's name in the GEGPU_FALLBACK line's color_test_cause token; NULL out of range. */
static inline const char *gegpu_ctest_token(int cause) {
    static const char *const tokens[GEGPU_CTEST_CAUSES] = {
        "gouraud", "fog", "mip_levels", "filter", "line_func", "run",
    };
    return cause >= 0 && cause < GEGPU_CTEST_CAUSES ? tokens[cause] : NULL;
}

/* The color-test share of the fallback counts by cause, cumulative as gegpu_fallback_counts'
 * own: the primitives (summing to its sw_prims[GEGPU_FALLBACK_COLOR_TEST]) and the readbacks
 * (summing to its readbacks[GEGPU_FALLBACK_COLOR_TEST]). */
typedef struct GeGpuColorTestCounts {
    uint64_t sw_prims[GEGPU_CTEST_CAUSES];
    uint64_t readbacks[GEGPU_CTEST_CAUSES];
} GeGpuColorTestCounts;

typedef struct GeGpuReplayStats {
    unsigned long long queue_submits;
    unsigned long long render_submits;
    unsigned long long render_waits;
    unsigned long long render_wait_ns;
    unsigned long long snapshot_requests;
    unsigned long long snapshot_copies;
    unsigned long long snapshot_copy_px;   /* device pixels those copies moved */
    unsigned long long snapshot_barriers;  /* pipeline-barrier commands those copies recorded */
    /* Primitives drawn by ge.c's software rasterizer inside the GPU path, and the
     * fallbacks that took a GPU-valid colour target back to guest VRAM (a synchronous
     * colour and depth readback each), by reason: GEGPU_FALLBACK_*. */
    unsigned long long fallback_prims;
    unsigned long long fallback_readbacks[GEGPU_FALLBACK_REASONS];
    /* fallback_readbacks[GEGPU_FALLBACK_COLOR_TEST] by cause: GEGPU_CTEST_*. */
    unsigned long long color_test_readbacks[GEGPU_CTEST_CAUSES];
    /* Stencil primitives that started a new batch because their box met the batch's
     * earlier primitives and the state reads what it writes (a snapshot copy between). */
    unsigned long long stencil_splits;
    /* Stencil state builds that need no destination read (stencil_fixed_alpha in ge_gpu.c):
     * the colour takes the fixed-function path and the stencil is a constant or kept. */
    unsigned long long stencil_fixed;
    /* CPU writes into resident targets: each one noted, and the groups applied to an image
     * when the GE next used the target (one or more patch uploads per group). */
    unsigned long long cpu_write_notes;
    unsigned long long cpu_write_syncs;
    unsigned long long snapshot_submits;
    unsigned long long snapshot_waits;
    unsigned long long snapshot_wait_ns;
    unsigned long long mixed_waits;
    unsigned long long mixed_wait_ns;
    unsigned long long mixed_submits;
    unsigned long long batches;
    unsigned long long draws;
    unsigned long long upload_ring_reservations;
    unsigned long long upload_ring_bytes;
    unsigned long long upload_ring_wraps;
    unsigned long long upload_ring_fallbacks;
    unsigned long long upload_ring_high_water;
    GeGpuReplayBoundaryStats boundary[GEGPU_BOUNDARY_COUNT];
} GeGpuReplayStats;

void gegpu_replay_stats_reset(void);
void gegpu_replay_stats_get(GeGpuReplayStats *out);
void gegpu_cpu_profile_stats_get(GeGpuCpuProfileStats *out);
/* Movie frames (#2111, ge_shared.h's movie provenance): texture uploads that matched a noted movie
 * picture, and presents decided to be movie frames, drawn as a texture or decoded into the target. */
void gegpu_movie_counts(unsigned long *tex_matches, unsigned long *tex_frames, unsigned long *target_frames);

/* The always-on counts the render fallback status reads once per accepted present (gui.c,
 * #2151), indexed by GEGPU_FALLBACK_*: cumulative for the run, never reset, so a reader takes
 * deltas. All zero, with ready 0, while the GPU GE is not running. gpu_prims counts the
 * triangles, sprites and lines drawn on the GPU (a T&L primitive by its triangles), mod 2^32;
 * sw_prims each primitive drawn by ge.c instead; readbacks is fallback_readbacks above. */
typedef NkRenderFallbackCounts GeGpuFallbackCounts;
void gegpu_fallback_counts(GeGpuFallbackCounts *out);
/* Its color_test share by cause (GeGpuColorTestCounts above), read with it: SR_GPU_STATS's
 * GEGPU_FALLBACK line prints it. All zero while the GPU GE is not running. */
void gegpu_color_test_counts(GeGpuColorTestCounts *out);
/* 1 once a render target's or depth surface's image could not be made for want of GPU or host
 * memory since gegpu_init (#3783; its primitives then go to ge.c, said and counted as before):
 * the window says so once (gui.c, the memory notice). 0 while the GPU GE is not running. */
int gegpu_target_memory_failed(void);

/* Selftest entry points: defined only in selftest builds (see ge_gpu.c), but
 * declared unconditionally so no translation unit ever sees an implicit
 * declaration under any flag combination. */
int gegpu_coherence_selftest(void);
/* Supersampling's size check in the coherence selftest (--ssaa-budget-mb, --ssaa-max-dim,
 * --ssaa-expect): the GPU memory budget and largest image side gegpu_init uses in place of the
 * device's (0 keeps the device's), and the factor ssaa-limit expects init to choose (0: none).
 * Call before gegpu_init. */
void gegpu_selftest_ssaa_limits(unsigned long long budget_bytes, unsigned max_dim, int expect);
/* The coherence selftest's init-fail run (--init-fail): with `on`, gegpu_init fails at its last
 * step that can fail, after every part has been set up. Call before gegpu_init. */
void gegpu_selftest_init_fail(int on);
/* `--special-fault N`: plants fault N in the special pipelines' keys (ge_gpu.c s_selftest_special_fault). */
void gegpu_selftest_special_fault(int fault);
/* `--startup-check fail` (#2578): checks what gegpu_init, which returned `started`, left behind after a
 * start-up check that pretended a wrong picture. Returns 1 when the run is the software renderer's. */
int gegpu_selftest_startup_fail(int started);
/* Preset-refusal regression: 1 missing depth blit, 2 twin startup failure, 3 allocation
 * during a synthetic draw, 4 supported, 5 Authentic, 6 twin off, 7 missing depth blit and
 * then the renderer fails to start, 8 the renderer fails to start and the software GE cannot
 * allocate its twin, 9 the renderer fails to start and the software GE runs the twin. 7 to 9
 * draw with the software GE after the failed init. Prepare before init; check the emitted
 * production boot file after init. */
void gegpu_selftest_twin_refusal_prepare(int mode);
int gegpu_selftest_twin_refusal_check(int mode, const char *event_path);
/* After gegpu_shutdown, or the init-fail run's gegpu_init: how many of the objects the init's steps
 * made, and of the cached and retired textures, are still held (0: all were released). */
int gegpu_selftest_init_left(void);
/* While a draw is being recorded: how many draws the render pass of its interlock run (#2109)
 * already holds, -1 when the pass is not one. The coherence selftest asks from the validation
 * layer's callback, which runs inside the call that records the draw (#6076). */
int gegpu_selftest_interlock_pass_draws(void);
/* Ace Mode's texture filtering (src/rt/ace.h): the anisotropy level the renderer uses (0 in an
 * authentic run), the anisotropic samplers it has made, and its texture descriptor pool's
 * size. Invariant A2: an authentic run makes none and keeps one set per cache entry, the
 * evicted ones not yet destroyed included. mips_entries: the
 * cache entries given a host mip chain (tex_mips.h, mips=on); none in an authentic run. */
typedef struct {
    int af;
    unsigned long long af_samplers;
    unsigned tex_pool_sets;
    unsigned long long mips_entries;
} GeGpuAceStats;
void gegpu_ace_stats(GeGpuAceStats *out);

/* Widescreen Fill (#1881): the wing canvas of display framebuffer `fb` (ge.c's 0x04xxxxxx form)
 * as 512x272 RGBA8 words at guest resolution (the top-left device pixel of each guest pixel).
 * 0 when the canvas does not exist. For selftests and the presenter's checks. */
int  gegpu_wide_read(uint32_t fb, uint32_t *rgba);
/* Wing primitives recorded, and wing primitives dropped (a state this backend draws in
 * software, or no canvas). */
void gegpu_wide_counts(unsigned long *drawn, unsigned long *dropped);
/* The render scale, changed while the game runs (#3391; the pause menu's Settings > Render scale).
 * gegpu_render_scale_row is the menu's row: 0 none (an authentic run, or the renderer is not
 * running), else the scale in force, 1 to GEGPU_RENDER_SCALE_MAX. gegpu_set_render_scale makes
 * every object of that size again and keeps the picture; call it on the guest's thread while no guest
 * code runs: in a pause, or from the scheduler's window pump, where the menu over a running game
 * (#5853) carries out its choices. Returns 1 (also when `scale` is already in force), or 0 with `err` filled (a
 * phrase, also logged): the old scale is then in force and nothing of it changed. Guest memory never
 * changes. The menu has a sentence of its own for the two named phrases (gui.c). */
#define GEGPU_RESCALE_NOT_RUNNING "the Vulkan renderer is not running"
#define GEGPU_RESCALE_AUTHENTIC "only Enhanced and Ace runs can change it"
int gegpu_render_scale_row(void);
int gegpu_set_render_scale(int scale, char *err, size_t err_cap);
/* The texture dump (#1880; ge_gpu.c, "Texture dump"): the pause menu's Settings > Dump textures.
 * gegpu_texdump_start writes every texture drawn from then on, each level once, as a PNG named the
 * way a pack names it into `dir` (made when missing; a textures.ini is written when it has none),
 * in an Enhanced or Ace run only; `dir` must pass sr_texdump_folder_problem (fbcap.h). The encode
 * and the write run on the texture scaler's workers; a file counts once taken back on the guest
 * thread. Returns 1 (also when already on), or 0 with `err` filled.
 * gegpu_texdump_row is the menu's row: 0 none (an authentic run, or the renderer is not running),
 * 1 off, 2 on. gegpu_texdump_status (which first takes back finished files) fills what the row
 * says: the files this run has written,
 * how many addresses that change every frame this stretch no longer dumps (0 while off), and,
 * while on but stopped (the run's budget or file limit, or a write that failed), why (else NULL).
 * A refusal names the dump folder by its last component only, never the full path. */
int gegpu_texdump_start(const char *dir, char *err, size_t err_cap);
/* Why no dump can start in this run (no Enhanced or Ace, or the Vulkan renderer is not running),
 * or NULL when one can: asked before anything else, so a refused start resolves and makes no
 * folder. */
const char *gegpu_texdump_unavailable(void);
void gegpu_texdump_stop(void);
int gegpu_texdump_row(void);
void gegpu_texdump_status(unsigned long long *saved, unsigned long long *changing, const char **stopped);
int gegpu_snapshot_sync_selftest(void);
int gegpu_ace_af_selftest(void);   /* 1 pass, 0 fail, 77 no anisotropic filtering */
int gegpu_texscale_selftest(void); /* texture scaling and the smart 2D filter (tex_scale.h) */
int gegpu_texrepl_only_prepare(const char *build_root); /* --repl-only: write the pack, set SR_TEX_REPLACE, before gegpu_init */
int gegpu_texrepl_only_selftest(void); /* --repl-only: SR_TEX_REPLACE with no texture scaling */
int gegpu_glyph_selftest(void);         /* sharp game text (glyph_recon.h) */
int gegpu_glyph_scene_selftest(void);   /* --scene-hash, --authentic: the scene and a hash of the picture */
int gegpu_mips_selftest(void);          /* host-built mip chains (tex_mips.h) */
/* --soft-shadow on|off|undeclared: the soft-shadow case's declaration, before gegpu_init. */
int gegpu_soft_shadow_prepare(const char *mode);

void gegpu_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif
