// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

#define _POSIX_C_SOURCE 200809L   /* setenv under -std=c11 */

#include "ace.h"
#include "gpu_sdl3vk/ge_gpu.h"
#include "gpu_sdl3vk/sdl3vk.h"
#include "recomp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <unistd.h>
#endif
#include <vulkan/vulkan.h>

/* `--twin-refusal software-allocation` (#2150): while armed, the software renderer's twin slots
 * (ge.c ge_twin_alloc: 0x100000 slots of 8 bytes) are refused as out of memory, so the
 * production allocation-failure path runs. The link wraps calloc (Make's
 * GPU_COHERENCE_WRAP_CALLOC_*); a linker without --wrap gets -1, and the leg prints a SKIP. */
int coherence_twin_calloc_fail(int arm);
#ifdef NK_TEST_WRAP_CALLOC
void *__real_calloc(size_t count, size_t size);
void *__wrap_calloc(size_t count, size_t size);
static int s_twin_calloc_armed = 0, s_twin_calloc_refused = 0;
void *__wrap_calloc(size_t count, size_t size) {
    if (s_twin_calloc_armed && count == 0x00100000u && size == 8u) {
        s_twin_calloc_refused++;
        return NULL;
    }
    return __real_calloc(count, size);
}
int coherence_twin_calloc_fail(int arm) {
    const int refused = s_twin_calloc_refused;
    s_twin_calloc_armed = arm;
    s_twin_calloc_refused = 0;
    return refused;
}
#else
int coherence_twin_calloc_fail(int arm) {
    (void)arm;
    return -1;
}
#endif

/* Standalone support required by recomp.h and the production GE object. The test owns a
 * synthetic guest arena and never consumes game binaries, captures, or private inputs. */
uint8_t *g_mem;
uint32_t g_sr_debug;
SrMemWatch g_sr_mem_watches[SR_MAX_MEM_WATCHES];
int g_sr_mem_watch_count_storage;
atomic_uint_least32_t g_sr_store_armed;
int g_sr_metadata_watch;
int g_sr_heap_watch_storage;
int g_hle_depth;
CpuState *s_cpu;
int g_sr_last_writer_enabled_storage;
uint32_t g_sr_store_context_pc_storage;
unsigned g_sr_store_context_count;
unsigned g_sr_store_context_limit;
uint32_t g_sr_mem_watch_context_pc;
unsigned g_sr_mem_watch_context_limit;
unsigned g_sr_mem_watch_context_count;
int g_sr_mem_watch_context_fpr = -1;
uint32_t g_sr_mem_watch_context_fpr_value;
int g_sr_store_context_mem_gpr;
uint32_t g_sr_store_context_mem_offset;
unsigned g_sr_store_context_mem_words;

void sr_note_mem_write(uint32_t addr, uint32_t width, uint32_t value, uint32_t pc) {
    (void)addr; (void)width; (void)value; (void)pc;
}
void sr_add_mem_watch(uint32_t start, uint32_t end, const char *label) {
    (void)start; (void)end; (void)label;
}
void sr_add_value_watch(uint32_t value, const char *label) {
    (void)value; (void)label;
}
void sr_debug_init_watches(void) {}
void sr_last_writer_reset(void) {}
int sr_find_last_writer(uint32_t addr, uint32_t width,
                        uint32_t *write_addr, uint32_t *write_width,
                        uint32_t *value, uint32_t *pc) {
    (void)addr; (void)width; (void)write_addr; (void)write_width;
    (void)value; (void)pc;
    return 0;
}

void sr_oor(uint32_t addr, uint32_t value, int store) {
    fprintf(stderr, "gpu coherence selftest: out-of-range %s addr=0x%08x value=0x%08x\n",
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

/* Host-mapped buffer memory selection (#1296), pure and device-free so it runs where Vulkan
 * does not. The table is an RTX 3080's: type 3 is visible+coherent but uncached, type 4 adds
 * HOST_CACHED. A readback must take type 4; an upload keeps the first visible+coherent type;
 * a readback with no cached+coherent type keeps the old choice. */
static int host_mem_type_selection_ok(void) {
    const uint32_t vis = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    const uint32_t rtx3080[6] = {
        0u, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, vis,
        vis | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | vis,
    };
    const uint32_t cached_noncoherent[3] = {
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, vis, 0u,
    };
    int ok = 1;
    ok &= gegpu_pick_host_mem_type(rtx3080, 6u, 0x3fu, 1) == 4u;
    ok &= gegpu_pick_host_mem_type(rtx3080, 6u, 0x3fu, 0) == 3u;
    ok &= gegpu_pick_host_mem_type(rtx3080, 6u, 0x2fu, 1) == 3u;   /* type 4 not allowed */
    ok &= gegpu_pick_host_mem_type(rtx3080, 6u, 0x07u, 1) == UINT32_MAX;
    ok &= gegpu_pick_host_mem_type(cached_noncoherent, 3u, 0x7u, 1) == 1u;
    if (!ok) fprintf(stderr, "gpu coherence selftest: FAIL host buffer memory type selection\n");
    return ok;
}

/* `path` made absolute against the current folder (the folder need not exist yet). */
static int absolute_path(const char *path, char *out, size_t n) {
#ifdef _WIN32
    return _fullpath(out, path, n) != NULL;
#else
    if (path[0] == '/') return snprintf(out, n, "%s", path) < (int)n;
    char cwd[3072];
    return getcwd(cwd, sizeof cwd) && snprintf(out, n, "%s/%s", cwd, path) < (int)n;
#endif
}

/* `value` "unset" removes the variable. */
static int set_env(const char *name, const char *value) {
    const int unset = strcmp(value, "unset") == 0;
#ifdef _WIN32
    return _putenv_s(name, unset ? "" : value) == 0;
#else
    return (unset ? unsetenv(name) : setenv(name, value, 1)) == 0;
#endif
}

/* Is the Khronos validation layer installed? `--validation` asks before it turns the layer on,
 * because sdl3vk_init refuses to start when the layer was asked for and is missing. */
static int validation_layer_installed(void) {
    uint32_t n = 0;
    if (vkEnumerateInstanceLayerProperties(&n, NULL) != VK_SUCCESS || n == 0u) return 0;
    VkLayerProperties *lp = (VkLayerProperties *)calloc(n, sizeof *lp);
    if (!lp) return 0;
    int have = 0;
    const VkResult vr = vkEnumerateInstanceLayerProperties(&n, lp);
    for (uint32_t i = 0; (vr == VK_SUCCESS || vr == VK_INCOMPLETE) && i < n && !have; i++)
        have = strcmp(lp[i].layerName, "VK_LAYER_KHRONOS_validation") == 0;
    free(lp);
    return have;
}

/* The one message of the validation layer that this selftest knows (#6076). On the interlock
 * destination-read path every draw of a run's render pass (ge_gpu.c record_rmw_range) loads and
 * stores the pass's target, the storage image at set 2, binding 0 (psp.frag u_dsti), inside a
 * pixel_interlock_ordered critical section. Vulkan runs those sections in rasterization order for
 * the fragments of one pixel within a subpass
 * (https://docs.vulkan.org/spec/latest/chapters/fragops.html#fragops-shader-interlock), so two
 * draws of one render pass cannot race on a pixel. The layer's shader-access heuristic does not
 * model the interlock and reports WRITE_AFTER_WRITE for every draw after the pass's first
 * (https://github.com/KhronosGroup/Vulkan-ValidationLayers/issues/4387). The interlock orders
 * nothing between two render passes; there the barrier of ge_gpu.c rmw_break does. So the same
 * text for the first draw of a pass, or outside one, is an error like any other message.
 * `pass_draws` is gegpu_selftest_interlock_pass_draws() in the callback, which the layer calls
 * inside vkCmdDraw. The text is the Vulkan SDK 1.4.363 layer's; layer 1.3.275 reports no write
 * after a write through descriptors at all. */
static int validation_known_at(int pass_draws, const char *id_name, const char *message) {
    static const char *const parts[] = {   /* all of them, in this order */
        "vkCmdDraw(): WRITE_AFTER_WRITE hazard detected. Shader stage VK_SHADER_STAGE_FRAGMENT_BIT writes to "
        "VkImageView ",
        ", which was previously written by another vkCmdDraw command.",
        "The image is referenced by descriptor binding 0 (VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) from descriptor set 2 (",
        ", image layout VK_IMAGE_LAYOUT_GENERAL.",
    };
    if (pass_draws < 1 || !id_name || !message || strcmp(id_name, "SYNC-HAZARD-WRITE-AFTER-WRITE") != 0) return 0;
    for (size_t i = 0; i < sizeof parts / sizeof parts[0]; i++) {
        message = strstr(message, parts[i]);
        if (!message) return 0;
        message += strlen(parts[i]);
    }
    return 1;
}

static int validation_known(const char *id_name, const char *message) {
    return validation_known_at(gegpu_selftest_interlock_pass_draws(), id_name, message);
}

/* validation_known_at names that message and no other. Each row is a message as the SDK layer
 * words it, with the handles shortened; the rows that are not known differ from the first in one
 * thing. Needs no Vulkan device, and a wrong row fails every run of this program. */
static int validation_known_ok(void) {
#define NK_WAW(stage, target, prior, kind, binding, type, set, tail) \
    "vkCmdDraw(): WRITE_AFTER_WRITE hazard detected. Shader stage " stage " writes to " target \
    ", which was previously written by " prior ". \nThe " kind " is referenced by descriptor binding " binding \
    " (" type ") from descriptor set " set " (VkDescriptorSet 0x2), VkPipeline 0x3" tail \
    "\nNo sufficient synchronization is present to ensure that a write (VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT) at " \
    "VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT does not conflict with a prior write of the same type at the same stage."
#define NK_WAW_IMAGE(stage, prior, binding, set, layout) \
    NK_WAW(stage, "VkImageView 0x1", prior, "image", binding, "VK_DESCRIPTOR_TYPE_STORAGE_IMAGE", set, \
           ", image layout " layout ".")
    static const char waw[] = "SYNC-HAZARD-WRITE-AFTER-WRITE";
    static const char known[] = NK_WAW_IMAGE("VK_SHADER_STAGE_FRAGMENT_BIT", "another vkCmdDraw command", "0", "2",
                                             "VK_IMAGE_LAYOUT_GENERAL");
    static const struct { int pass_draws; const char *id_name, *message; int known; const char *what; } rows[] = {
        { 1, waw, known, 1, "the second draw of an interlock pass" },
        { 400, waw, known, 1, "a later draw of an interlock pass" },
        { 0, waw, known, 0, "the first draw of an interlock pass: the write before it is another pass's" },
        { -1, waw, known, 0, "no interlock pass is being recorded" },
        { 1, "SYNC-HAZARD-READ-AFTER-WRITE", known, 0, "another hazard's ID" },
        { 1, "VUID-vkCmdDraw-None-09600", known, 0, "another check's ID" },
        { 1, NULL, known, 0, "no ID" },
        { 1, waw, NULL, 0, "no text" },
        { 1, waw, "", 0, "an empty text" },
        { 1, waw, NK_WAW_IMAGE("VK_SHADER_STAGE_FRAGMENT_BIT", "another vkCmdDraw command", "1", "2",
                               "VK_IMAGE_LAYOUT_GENERAL"), 0, "another binding" },
        { 1, waw, NK_WAW_IMAGE("VK_SHADER_STAGE_FRAGMENT_BIT", "another vkCmdDraw command", "0", "0",
                               "VK_IMAGE_LAYOUT_GENERAL"), 0, "another set" },
        { 1, waw, NK_WAW_IMAGE("VK_SHADER_STAGE_FRAGMENT_BIT", "another vkCmdDraw command", "0", "2",
                               "VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL"), 0, "another image layout" },
        { 1, waw, NK_WAW_IMAGE("VK_SHADER_STAGE_VERTEX_BIT", "another vkCmdDraw command", "0", "2",
                               "VK_IMAGE_LAYOUT_GENERAL"), 0, "another shader stage" },
        { 1, waw, NK_WAW_IMAGE("VK_SHADER_STAGE_FRAGMENT_BIT", "vkCmdCopyBufferToImage", "0", "2",
                               "VK_IMAGE_LAYOUT_GENERAL"), 0, "a copy wrote it before" },
        { 1, waw, NK_WAW_IMAGE("VK_SHADER_STAGE_FRAGMENT_BIT", "vkCmdDispatch", "0", "2",
                               "VK_IMAGE_LAYOUT_GENERAL"), 0, "a dispatch wrote it before" },
        { 1, waw, NK_WAW("VK_SHADER_STAGE_FRAGMENT_BIT", "VkBuffer 0x1", "another vkCmdDraw command", "buffer", "1",
                         "VK_DESCRIPTOR_TYPE_STORAGE_BUFFER", "2", "."), 0, "the shader-depth buffer" },
        { 1, waw, NK_WAW("VK_SHADER_STAGE_FRAGMENT_BIT", "VkBuffer 0x1", "another vkCmdDraw command", "buffer", "0",
                         "VK_DESCRIPTOR_TYPE_STORAGE_BUFFER", "2", "."), 0, "a buffer at the same binding" },
        { 1, waw, "vkCmdCopyImage(): WRITE_AFTER_WRITE hazard detected. vkCmdCopyImage writes to VkImage 0x1, which "
                  "was previously written by another vkCmdCopyImage command.", 0, "a copy after a copy" },
        { 1, waw, "vkQueueSubmit(): WRITE_AFTER_WRITE hazard detected. Shader stage VK_SHADER_STAGE_FRAGMENT_BIT in "
                  "vkCmdDraw (from VkCommandBuffer 0x4 submitted on the current VkQueue 0x5) writes to VkImageView "
                  "0x1, which was previously written by another vkCmdDraw command (from VkCommandBuffer 0x6 "
                  "submitted on VkQueue 0x5). \nThe image is referenced by descriptor binding 0 "
                  "(VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) from descriptor set 2 (VkDescriptorSet 0x2), VkPipeline 0x3, "
                  "image layout VK_IMAGE_LAYOUT_GENERAL.", 0, "two command buffers at submit" },
    };
#undef NK_WAW_IMAGE
#undef NK_WAW
    int ok = 1;
    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        if (validation_known_at(rows[i].pass_draws, rows[i].id_name, rows[i].message) == rows[i].known) continue;
        fprintf(stderr, "gpu coherence selftest: FAIL validation-known row %u (%s) %s\n", (unsigned)i, rows[i].what,
                rows[i].known ? "is not known" : "is known");
        ok = 0;
    }
    return ok;
}

/* A run under the validation layer (SR_VULKAN_VALIDATION, which `--validation` sets) fails when the
 * layer reported an error: a message that only prints leaves a run "green" with undefined behaviour
 * in it, and standing messages hide new ones (#3479). The count is the process's, so it is read
 * after the renderer and the instance are gone and includes what their teardown reported. With the
 * layer off the count is 0 and nothing is printed. The message validation_known names is counted
 * apart and said in the PASS line; every other message is an error. */
static int validation_clean(void) {
    const char *on = getenv("SR_VULKAN_VALIDATION");
    if (!on || !on[0] || atoi(on) == 0) return 1;
    const int errors = sdl3vk_validation_error_count(), known = sdl3vk_validation_known_count();
    if (errors != 0) {
        fprintf(stderr, "gpu coherence selftest: FAIL the Vulkan validation layer reported %d error(s) "
                "(the [VulkanValidation] lines above)\n", errors);
        return 0;
    }
    if (known != 0)
        printf("gpu coherence selftest: PASS validation: the Vulkan validation layer reported no error (%d known: "
               "WRITE_AFTER_WRITE between two draws of one interlock render pass, which the fragment shader "
               "interlock orders, #6076)\n", known);
    else
        puts("gpu coherence selftest: PASS validation: the Vulkan validation layer reported no error");
    return 1;
}

/* `--scale N`, `--case NAME`, `--readback-full 1` and `--gpu-timestamps VALUE|unset` set SR_GPU_SCALE,
 * SR_GPU_COHERENCE_CASE, SR_GPU_READBACK_FULL and SR_GPU_TIMESTAMPS before the backend starts;
 * `--twin 1|native` and `--twin-ref PATH` set SR_GPU_TWIN_COLOR (the host twin, #2050) and
 * SR_GPU_TWIN_REF (a file the twin cases write in a twin-off run and compare against in a
 * twin-on run). The twin is an Ace Mode feature, so `--twin` also turns Ace Mode on (with no
 * Ace item of its own), unless `--authentic` keeps it off to show that an authentic run
 * ignores the switch. `--twin-key on` makes that Ace line carry `twin=on` and sets no variable:
 * the twin-key case then checks the launch line's own request, in both renderers (with
 * `--twin 0|off|native` the variable overrides the line and the case checks that).
 * `--twin-key off` keeps the line at `twin=off`; with `--twin 1|native` the twin-key case then checks
 * that a twin the variable turned on is reported as running. `--pipeline-cache DIR` turns the pipeline cache (#2149) on and makes DIR,
 * as an absolute path, the data root (SR_USER_DATA_ROOT), so the cache lives in DIR/cache/gegpu
 * as it would under a launcher's root; without it the harness turns the cache off, so a
 * selftest never reads or writes the user's cache folder.
 * `--dst-read snapshot|interlock` sets SR_GPU_DST_READ (#2109), which sdl3vk_init reads before it
 * makes the device. `--kill-variants 1` sets SR_GPU_KILL_VARIANTS (the discard-free pipelines, #2578).
 * `--dynamic-state 0|1|depth` sets SR_GPU_DYNAMIC_STATE: with 0 a pipeline per PSP state, as on a device without the
 * extensions of the shared ones (#4076), with depth culling and depth alone, as on one that has only the first of them.
 * `--special 0|1|2` sets SR_GPU_SPECIAL_PIPELINES: 2 draws every state with a pipeline of psp.frag made for it at once,
 * 1 has a worker make them, as a game does. Without it the harness turns them off, so that no picture depends on when
 * the worker was done. With `--special 2`, `--special-fault N` plants a fault in what such a pipeline is made for (gpu-special-mutants).
 * `--startup-check 1|fail` sets SR_GPU_STARTUP_CHECK; with fail the run checks only that the failed
 * check left it to the software renderer.
 * `--prewarm 1`, with `--pipeline-cache DIR`, sets SR_GPU_PREWARM (pipelines made ahead from DIR's list).
 * `--depth 32` turns Ace Mode on with the line's depth=32 (the 32-bit host depth
 * buffer, #2051), and `--depth-ref PATH` sets SR_GPU_DEPTH_REF, the file host-depth writes in a
 * key-off run and compares against with the key on.
 * `--ssaa 2|4` turns Ace Mode on with that supersampling factor (#2073; it runs the host twin), and
 * `--ssaa-ref PATH` sets SR_GPU_SSAA_REF (ssaa-edge's reference: a run without supersampling writes
 * it, a supersampled run at the same scale checks it). `--ssaa-budget-mb N`, `--ssaa-max-dim N` and
 * `--ssaa-expect F` force the size check's limits and name the factor ssaa-limit expects.
 * `--live-scale-ref PATH` sets SR_GPU_LIVE_SCALE_REF: the case live-scale-ref writes PATH.sN at each fixed
 * `--scale N`, and the case live-scale (like live-scale-lost, -heavy, -slow, -last, -lower and -same) compares its changes of
 * scale with them; all of these are always Enhanced runs.
 * `--init-fail` (with `--depth 32`) makes gegpu_init fail after every part is set up, runs no
 * cell, and checks that the Ace report found 32-bit depth never confirmed.
 * In the sharp game text build (SR_GPU_GLYPH_SELFTEST), `--glyphs on|off|absent` picks the Ace line's
 * glyphs key (on by default; absent writes no key), and `--scene-hash` draws one scene and prints its
 * hash instead of running the cells; `--authentic` (no Ace line) implies it.
 * `--soft-shadow on|off|undeclared` turns Ace Mode on as an Ace run, with shadow=soft for on and
 * undeclared, and makes the soft-shadow case's declaration (none for undeclared) before the
 * renderer starts; `--soft-ref PATH` sets SR_GPU_SOFT_SHADOW_REF, the file the off run writes its
 * stock frames' hashes to and the others compare against; `--shadow-candidates V` sets
 * SR_ACE_SHADOW_CANDIDATES.
 * `--smooth-lines on|off` turns Ace Mode on as an Ace run, with lines=smooth for on (smooth-lines).
 * `--contact on|off` turns Ace Mode on, with contact=on for on (contact), and `--contact-pictures FOLDER`
 * has that case write its scenes there as PNG files.
 * `--tex-scale N` (2 to 6) puts texscale=N on the Ace line the run makes: texture scaling is the
 * launch line's key, and no variable turns it on. In the texture scaling build the line always
 * carries texscale (2 unless `--tex-scale` names another) and smart2d=on; in the coherence build
 * the soft-shadow, twin, depth and supersampling lines carry texscale=N when it is given.
 * `--validation` runs the leg under the Khronos validation layer with synchronization validation on
 * (SR_VULKAN_VALIDATION=1 and the layer's own VK_KHRONOS_VALIDATION_VALIDATE_SYNC=true), where a
 * reported error fails the run (validation_clean); a machine without the layer prints a SKIP line
 * and runs nothing; it also turns on the layer's shader-access heuristic unless the shell set
 * VK_KHRONOS_VALIDATION_SYNCVAL_SHADER_ACCESSES_HEURISTIC. SR_VULKAN_VALIDATION from the shell is
 * held to the same rule, with the layer settings the shell chose. Either way the layer's limit on
 * repeated messages is lifted unless the shell set VK_KHRONOS_VALIDATION_ENABLE_MESSAGE_LIMIT, and
 * the one message validation_known names (#6076) is counted apart and is no error.
 * Recipes pass arguments, not a `VAR=value` prefix, which cmd.exe does not accept. */
int main(int argc, char **argv) {
    int twin_arg = 0, twin_key = 0, twin_key_on = 0, authentic = 0, repl_only = 0, pcache_arg = 0, depth_arg = 0;
    int ssaa_arg = 0, ssaa_expect = 0, scene_hash = 0, tex_scale_arg = 0, init_fail = 0, validation_arg = 0;
    int twin_refusal = 0, special_fault = 0;
    const char *twin_event_path = NULL;
    char tex_scale_key[24] = "";   /* ";texscale=N" for the Ace line, or "" */
    unsigned long long ssaa_budget_mb = 0;
    unsigned ssaa_dim = 0;
    const char *glyphs_key = "on";
    const char *soft_mode = NULL, *lines_mode = NULL, *contact_mode = NULL;
    /* Only `--ace LINE` names an Ace line here: one inherited from the shell (the player's
     * SR_ACE) must not change the configuration a cell expects. */
    if (!set_env("SR_ACE", "unset") || !set_env("SR_GPU_SPECIAL_PIPELINES", "0")) return 2;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--twin-refusal") == 0) {
#ifdef SR_GPU_COHERENCE_SELFTEST
            if (i + 2 >= argc) return 2;
            const char *mode = argv[++i];
            twin_refusal = strcmp(mode, "format") == 0 ? 1 : strcmp(mode, "startup") == 0 ? 2
                           : strcmp(mode, "allocation") == 0 ? 3 : strcmp(mode, "supported") == 0 ? 4
                           : strcmp(mode, "authentic") == 0 ? 5 : strcmp(mode, "off") == 0 ? 6
                           : strcmp(mode, "renderer-failed") == 0 ? 7
                           : strcmp(mode, "software-allocation") == 0 ? 8
                           : strcmp(mode, "software-fallback") == 0 ? 9 : 0;
            if (!twin_refusal) return 2;
            twin_event_path = argv[++i];
            twin_key = 1;
            twin_key_on = twin_refusal != 6;
            authentic = twin_refusal == 5;
            if (!set_env("SR_GPU_TWIN_COLOR", "unset") ||
                !set_env("SR_BOOT_EVENT_FILE", twin_event_path)) return 2;
            FILE *f = fopen(twin_event_path, "wb");
            if (!f) return 2;
            if (fclose(f) != 0) return 2;
            gegpu_selftest_twin_refusal_prepare(twin_refusal);
            continue;
#else
            fprintf(stderr, "twin-refusal requires the coherence selftest build\n");
            return 2;
#endif
        }
        if (strcmp(argv[i], "--soft-shadow") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "gpu coherence selftest: --soft-shadow takes on, off or undeclared\n");
                return 2;
            }
            soft_mode = argv[++i];
            continue;
        }
        if (strcmp(argv[i], "--smooth-lines") == 0) {
            if (i + 1 >= argc || (strcmp(argv[++i], "on") != 0 && strcmp(argv[i], "off") != 0)) {
                fprintf(stderr, "gpu coherence selftest: --smooth-lines takes on or off\n");
                return 2;
            }
            lines_mode = argv[i];
            continue;
        }
        if (strcmp(argv[i], "--contact") == 0) {
            if (i + 1 >= argc || (strcmp(argv[++i], "on") != 0 && strcmp(argv[i], "off") != 0)) {
                fprintf(stderr, "gpu coherence selftest: --contact takes on or off\n");
                return 2;
            }
            contact_mode = argv[i];
            continue;
        }
        if (strcmp(argv[i], "--contact-pictures") == 0 && i + 1 < argc) {
#ifdef SR_GPU_COHERENCE_SELFTEST
            gegpu_selftest_contact_pictures(argv[i + 1]);
#endif
            i++;
            continue;
        }
        if (strcmp(argv[i], "--authentic") == 0) { authentic = 1; continue; }
        if (strcmp(argv[i], "--validation") == 0) { validation_arg = 1; continue; }
        if (strcmp(argv[i], "--init-fail") == 0) { init_fail = 1; continue; }
        if (strcmp(argv[i], "--special-fault") == 0 && i + 1 < argc) { special_fault = atoi(argv[++i]); continue; }
        if (strcmp(argv[i], "--scene-hash") == 0) { scene_hash = 1; continue; }
        if (strcmp(argv[i], "--glyphs") == 0) {
            if (i + 1 >= argc || (strcmp(argv[i + 1], "on") != 0 && strcmp(argv[i + 1], "off") != 0 &&
                                  strcmp(argv[i + 1], "absent") != 0)) {
                fprintf(stderr, "gpu coherence selftest: --glyphs takes on, off or absent\n");
                return 2;
            }
            glyphs_key = argv[++i];
            continue;
        }
        if (strcmp(argv[i], "--twin-key") == 0) {
            if (i + 1 >= argc || (strcmp(argv[++i], "on") != 0 && strcmp(argv[i], "off") != 0)) {
                fprintf(stderr, "gpu coherence selftest: --twin-key takes on or off\n");
                return 2;
            }
            twin_key = 1;
            twin_key_on = strcmp(argv[i], "on") == 0;
            continue;
        }
        if (strcmp(argv[i], "--repl-only") == 0) { repl_only = 1; continue; }
        if (strcmp(argv[i], "--tex-scale") == 0) {
            if (i + 1 >= argc || argv[i + 1][0] < '2' || argv[i + 1][0] > '0' + ACE_TEXSCALE_MAX || argv[i + 1][1]) {
                fprintf(stderr, "gpu coherence selftest: --tex-scale takes a factor from 2 to %d\n", ACE_TEXSCALE_MAX);
                return 2;
            }
            tex_scale_arg = argv[++i][0] - '0';
            snprintf(tex_scale_key, sizeof tex_scale_key, ";texscale=%d", tex_scale_arg);
            continue;
        }
        if (strcmp(argv[i], "--twin") == 0) twin_arg = 1;
        if (strcmp(argv[i], "--depth") == 0) {
            if (i + 1 >= argc || strcmp(argv[++i], "32") != 0) {
                fprintf(stderr, "gpu coherence selftest: --depth takes 32\n");
                return 2;
            }
            depth_arg = 1;
            continue;
        }
        if (strcmp(argv[i], "--ssaa") == 0 || strcmp(argv[i], "--ssaa-budget-mb") == 0 ||
            strcmp(argv[i], "--ssaa-max-dim") == 0 || strcmp(argv[i], "--ssaa-expect") == 0) {
            char *end = NULL;
            const unsigned long long v = i + 1 < argc ? strtoull(argv[i + 1], &end, 10) : 0;
            if (i + 1 >= argc || !end || *end || end == argv[i + 1]) {
                fprintf(stderr, "gpu coherence selftest: %s needs a number\n", argv[i]);
                return 2;
            }
            if (strcmp(argv[i], "--ssaa") == 0) {
                if (v != 0u && v != 2u && v != 4u) {
                    fprintf(stderr, "gpu coherence selftest: --ssaa takes 2 or 4\n");
                    return 2;
                }
                ssaa_arg = (int)v;
            }
            else if (strcmp(argv[i], "--ssaa-budget-mb") == 0) ssaa_budget_mb = v;
            else if (strcmp(argv[i], "--ssaa-max-dim") == 0) ssaa_dim = (unsigned)v;
            else ssaa_expect = (int)v;
            i++;
            continue;
        }
        if (strcmp(argv[i], "--pipeline-cache") == 0) {
            char root[4096];
            if (i + 1 >= argc || !absolute_path(argv[++i], root, sizeof root) || !set_env("SR_USER_DATA_ROOT", root)) {
                fprintf(stderr, "gpu coherence selftest: --pipeline-cache needs a folder it can name absolutely\n");
                return 2;
            }
            pcache_arg = 1;
            continue;
        }
        const char *name = strcmp(argv[i], "--scale") == 0 ? "SR_GPU_SCALE"
                         : strcmp(argv[i], "--case") == 0  ? "SR_GPU_COHERENCE_CASE"
                         : strcmp(argv[i], "--readback-full") == 0 ? "SR_GPU_READBACK_FULL"
                         : strcmp(argv[i], "--gpu-timestamps") == 0 ? "SR_GPU_TIMESTAMPS"
                         : strcmp(argv[i], "--twin") == 0 ? "SR_GPU_TWIN_COLOR"
                         : strcmp(argv[i], "--twin-ref") == 0 ? "SR_GPU_TWIN_REF"
                         : strcmp(argv[i], "--soft-ref") == 0 ? "SR_GPU_SOFT_SHADOW_REF"
                         : strcmp(argv[i], "--shadow-candidates") == 0 ? "SR_ACE_SHADOW_CANDIDATES"
                         : strcmp(argv[i], "--depth-ref") == 0 ? "SR_GPU_DEPTH_REF"
                         : strcmp(argv[i], "--ssaa-ref") == 0 ? "SR_GPU_SSAA_REF"
                         : strcmp(argv[i], "--live-scale-ref") == 0 ? "SR_GPU_LIVE_SCALE_REF"
                         : strcmp(argv[i], "--dst-read") == 0 ? "SR_GPU_DST_READ"
                         : strcmp(argv[i], "--kill-variants") == 0 ? "SR_GPU_KILL_VARIANTS"
                         : strcmp(argv[i], "--dynamic-state") == 0 ? "SR_GPU_DYNAMIC_STATE"
                         : strcmp(argv[i], "--special") == 0 ? "SR_GPU_SPECIAL_PIPELINES"
                         : strcmp(argv[i], "--startup-check") == 0 ? "SR_GPU_STARTUP_CHECK"
                         : strcmp(argv[i], "--prewarm") == 0 ? "SR_GPU_PREWARM"
                         : strcmp(argv[i], "--ace") == 0 ? "SR_ACE" : NULL;
        if (!name || i + 1 >= argc || !set_env(name, argv[++i])) {
            fprintf(stderr, "usage: gpu_coherence_selftest [--scale N] [--case scaled-upload|mip-lod]\n");
            return 2;
        }
    }
    if (!set_env("SR_GPU_PIPELINE_CACHE", pcache_arg ? "on" : "off")) return 2;
    if (validation_arg) {
        if (!validation_layer_installed()) {
            puts("gpu coherence selftest: SKIP --validation: VK_LAYER_KHRONOS_validation is not installed, so "
                 "this leg checked nothing");
            return 0;
        }
        if (!set_env("SR_VULKAN_VALIDATION", "1") || !set_env("VK_KHRONOS_VALIDATION_VALIDATE_SYNC", "true")) return 2;
        /* The layer's newer releases (SDK 1.4.363) check what a draw reads through its descriptors,
         * the sampled render targets of #3479 among them, only with the shader-access heuristic,
         * which the FSR 3 selftests turn on too (fsr3_pass_selftest.c); 1.3.275 checks those reads
         * by default and has no such setting. So a `--validation` leg turns it on, unless the shell
         * set it (false compares with the layer's default). A run under SR_VULKAN_VALIDATION from
         * the shell keeps what the shell chose: on the SDK layer the heuristic also reports the
         * interlock path's draws writing the target's storage image, which the fragment shader
         * interlock orders and validation_known names (docs/DEBUGGING.md). */
        static const char heuristic[] = "VK_KHRONOS_VALIDATION_SYNCVAL_SHADER_ACCESSES_HEURISTIC";
        const char *set = getenv(heuristic);
        if ((!set || !set[0]) && !set_env(heuristic, "true")) return 2;
    }
    {
        /* The layer reports one message ID ten times and then no more. The known message would use
         * those ten up, and a real WRITE_AFTER_WRITE after them would never arrive. So a run under
         * the layer, by `--validation` or from the shell, lifts that limit unless the shell set it. */
        static const char limit[] = "VK_KHRONOS_VALIDATION_ENABLE_MESSAGE_LIMIT";
        const char *on = getenv("SR_VULKAN_VALIDATION"), *set = getenv(limit);
        if (on && on[0] && atoi(on) != 0 && (!set || !set[0]) && !set_env(limit, "false")) return 2;
        sdl3vk_validation_set_known(validation_known);
    }
    (void)repl_only;   /* read only in the texture scaling build */
    (void)scene_hash;  /* read only in the sharp game text build */
    (void)glyphs_key;
    (void)soft_mode;   /* read only in the coherence build, not the mips or Ace filtering build */
    (void)lines_mode;
    (void)contact_mode;
    (void)twin_refusal;
    (void)twin_event_path;
    if (!host_mem_type_selection_ok() || !validation_known_ok()) return 1;
    uint8_t *arena = (uint8_t *)calloc(0x0c000000u, 1);
    if (!arena) return 2;
    g_mem = arena + 0x08000000u;
    sr_perf_init();
#if defined(SR_GPU_MIPS_SELFTEST)
    /* Host mip chains (tex_mips.h): an Enhanced line with mips=on unless `--ace LINE` names another
     * (one without mips checks that nothing changes with the part off). */
    {
        const char *line = getenv("SR_ACE");
        if (!ace_init_spec(line ? line : "v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;"
                                         "tess=off;twin=off;mips=on", NULL)) {
            fprintf(stderr, "gpu mips selftest: FAIL the Ace line was refused\n");
            free(arena);
            return 1;
        }
    }
#elif defined(SR_GPU_ACE_SELFTEST)
    /* Ace Mode with 16x texture filtering, read before the device is made (src/rt/ace.h). */
    if (!ace_init_spec("v1;af=16;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off", NULL)) {
        fprintf(stderr, "gpu ace selftest: FAIL the Ace line was refused\n");
        free(arena);
        return 1;
    }
#else
    if (soft_mode) {
        /* An Ace run (shadow=soft needs tier=ace) with or without the key, and the declaration. */
        const int key = strcmp(soft_mode, "off") != 0;
        char soft_line[ACE_SPEC_MAX];
        snprintf(soft_line, sizeof soft_line,
                 "v1;tier=ace;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off%s%s",
                 key ? ";shadow=soft" : "", tex_scale_key);
        if (!ace_init_spec(soft_line, NULL) ||
            !gegpu_soft_shadow_prepare(soft_mode)) {
            fprintf(stderr, "gpu coherence selftest: FAIL --soft-shadow %s: the Ace line or the declaration was refused\n",
                    soft_mode);
            free(arena);
            return 1;
        }
    } else {
        char spec[208];
        snprintf(spec, sizeof spec, "v1%s%s;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=%s%s%s%s%s",
                 lines_mode ? ";tier=ace" : "", lines_mode && strcmp(lines_mode, "on") == 0 ? ";lines=smooth" : "",
                 twin_key && twin_key_on ? "on" : "off", depth_arg ? ";depth=32" : "",
                 ssaa_arg == 4 ? ";ssaa=4" : ssaa_arg == 2 ? ";ssaa=2" : "", tex_scale_key,
                 contact_mode && strcmp(contact_mode, "on") == 0 ? ";contact=on" : "");
        const char *only = getenv("SR_GPU_COHERENCE_CASE");
        /* Every live-scale cell uses an Enhanced run, including the owed-frame and restart cells. So do the fixed runs that
         * live-scale is compared with, as an Enhanced run filters finer above 1x (psp_exact). */
        const int live_scale = only && (strcmp(only, "live-scale") == 0 ||
                                        strcmp(only, "live-scale-ref") == 0 ||
                                        strcmp(only, "live-scale-fill") == 0 ||
                                        strcmp(only, "live-scale-submit") == 0 ||
                                        strcmp(only, "live-scale-owed") == 0 ||
                                        strcmp(only, "live-scale-heavy") == 0 ||
                                        strcmp(only, "live-scale-slow") == 0 ||
                                        strcmp(only, "live-scale-last") == 0 ||
                                        strcmp(only, "live-scale-lower") == 0 ||
                                        strcmp(only, "live-scale-same") == 0 ||
                                        strcmp(only, "live-scale-lost") == 0);
        if ((twin_arg || twin_key || depth_arg || ssaa_arg || lines_mode || contact_mode || live_scale) && !authentic && !ace_init_spec(spec, NULL)) {
            fprintf(stderr, "gpu coherence selftest: FAIL the Ace line for the host twin, depth=32, "
                    "supersampling, smooth lines, contact shadows or live-scale was refused\n");
            free(arena);
            return 1;
        }
    }
#endif
#ifdef SR_GPU_TEXSCALE_SELFTEST
    /* Texture scaling and the smart 2D filter take effect only in Ace Mode, from the line's texscale
     * and smart2d keys (tex_scale.h). The factor defaults to 2; `--tex-scale N` picks another. */
#ifdef SR_GPU_GLYPH_SELFTEST
    /* Sharp game text (glyph_recon.h) alone: Ace Mode with no texture scaling, and the line's glyphs key
     * on unless `--glyphs off|absent` says otherwise. `--authentic` leaves Ace Mode off. */
    char glyph_line[ACE_SPEC_MAX];
    snprintf(glyph_line, sizeof glyph_line,
             "v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off%s",
             strcmp(glyphs_key, "on") == 0 ? ";glyphs=on" : strcmp(glyphs_key, "off") == 0 ? ";glyphs=off" : "");
    if (!authentic && !ace_init_spec(glyph_line, NULL)) {
        fprintf(stderr, "gpu glyph selftest: FAIL the Ace line was refused\n");
        free(arena);
        return 1;
    }
#else
    if (repl_only) {
        /* SR_TEX_REPLACE alone (the documented default use): a line with neither texscale nor
         * smart2d, so no texture scaling and no smart 2D, and the pack written and named before the
         * renderer reads it. */
        /* The retired SR_TEX_SCALE and SR_SMART_2D are set as they once were used: the renderer
         * must start with both features off (gegpu_texrepl_only_selftest checks it). The harness
         * starts Ace Mode from its own line, so the run's start-up refusal of them does not apply. */
        if (!ace_init_spec("v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off;texpack=on", NULL) ||
            !set_env("SR_TEX_SCALE", "4") || !set_env("SR_SMART_2D", "on") ||
            !gegpu_texrepl_only_prepare(SR_SELFTEST_BUILD_ROOT)) {
            fprintf(stderr, "gpu texscale selftest: FAIL the Ace line, the settings or the synthetic pack were refused\n");
            free(arena);
            return 1;
        }
    } else {
        /* The production wiring: the line's texscale and smart2d keys, which gegpu_init hands to
         * nk_tex_scale_init. Nothing else in this harness turns either on. */
        char xs_line[ACE_SPEC_MAX];
        snprintf(xs_line, sizeof xs_line,
                 "v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off;texscale=%d;smart2d=on",
                 tex_scale_arg ? tex_scale_arg : 2);
        if (!ace_init_spec(xs_line, NULL)) {
            fprintf(stderr, "gpu texscale selftest: FAIL the Ace line was refused\n");
            free(arena);
            return 1;
        }
    }
#endif
#endif

    gegpu_selftest_ssaa_limits(ssaa_budget_mb << 20, ssaa_dim, ssaa_expect);
    gegpu_selftest_special_fault(special_fault);
    if (init_fail) {
        /* --init-fail (with --depth 32): gegpu_init fails after every part is set up, and a failed
         * init registers nothing (ge_gpu.h), so the Ace report's settle finds 32-bit depth never
         * confirmed and reports it unavailable. It also leaves no object behind: everything its
         * steps made is released before it returns. */
        gegpu_selftest_init_fail(1);
        if (!sdl3vk_init("Nakagawa GPU coherence selftest")) {
            fprintf(stderr, "gpu coherence selftest: SKIP (Vulkan initialization unavailable)\n");
            free(arena);
            return 77;
        }
        const int asked = g_ace_on && ace_effective()->depth;
        const int made = gegpu_init();
        const int held = gegpu_selftest_init_left();
        ace_finish();
        const int left = ace_effective()->depth;
        free(arena);
        if (!asked || made || left || held) {
            fprintf(stderr, "gpu coherence selftest: FAIL init-fail depth=32 asked=%d init made=%d, depth left "
                    "on after the report=%d%s, objects still held=%d%s\n", asked, made, left,
                    left ? " -- the failed init confirmed a part the software rasterizer stood in for" : "", held,
                    held ? " -- the failed init leaked what its steps made" : "");
            return 1;
        }
        puts("gpu coherence selftest: PASS init-fail a failed init confirmed no Ace part and released every object");
        return validation_clean() ? 0 : 1;
    }
    if (!sdl3vk_init("Nakagawa GPU coherence selftest")) {
        fprintf(stderr, "gpu coherence selftest: SKIP (Vulkan initialization unavailable)\n");
        sdl3vk_shutdown();
        free(arena);
        return 77;
    }
    /* Vulkan is present from here on: a renderer that cannot set itself up (its buffers,
     * pipelines or Ace Mode resources) is the project's failure, not an environment skip. */
    const int gpu_started = gegpu_init();
#ifdef SR_GPU_COHERENCE_SELFTEST
    {
        const char *check = getenv("SR_GPU_STARTUP_CHECK");
        if (check && strcmp(check, "fail") == 0) {
            const int ok = gegpu_selftest_startup_fail(gpu_started);
            sdl3vk_shutdown();
            free(arena);
            return ok && validation_clean() ? 0 : 1;
        }
    }
    if (twin_refusal) {
        const int ok = gpu_started == (twin_refusal < 7) &&
                       gegpu_selftest_twin_refusal_check(twin_refusal, twin_event_path);
        gegpu_shutdown();
        sdl3vk_shutdown();
        free(arena);
        return ok && validation_clean() ? 0 : 1;
    }
#endif
    if (!gpu_started) {
        fprintf(stderr, "gpu coherence selftest: FAIL gegpu_init failed with Vulkan present\n");
        sdl3vk_shutdown();
        free(arena);
        return 1;
    }

    int ok;
#if defined(SR_GPU_ACE_SELFTEST)
    ok = gegpu_ace_af_selftest();
    if (ok == 77) {
        gegpu_shutdown();
        sdl3vk_shutdown();
        free(arena);
        return 77;
    }
#elif defined(SR_GPU_MIPS_SELFTEST)
    ok = gegpu_mips_selftest();
#elif defined(SR_GPU_SNAPSHOT_SYNC_SELFTEST)
    ok = gegpu_snapshot_sync_selftest();
#elif defined(SR_GPU_GLYPH_SELFTEST)
    ok = authentic || scene_hash ? gegpu_glyph_scene_selftest() : gegpu_glyph_selftest();
#elif defined(SR_GPU_TEXSCALE_SELFTEST)
    ok = repl_only ? gegpu_texrepl_only_selftest() : gegpu_texscale_selftest();
#else
    ok = gegpu_coherence_selftest();
    if (ok == 77) {   /* --case gpu-timestamps on a queue without timestamp queries */
        gegpu_shutdown();
        sdl3vk_shutdown();
        free(arena);
        return 77;
    }
#endif
#if !defined(SR_GPU_ACE_SELFTEST) && !defined(SR_GPU_TEXSCALE_SELFTEST) && !defined(SR_GPU_MIPS_SELFTEST)
    /* Ace Mode off (A2, src/rt/ace.h): every cell above ran with no anisotropic sampler,
     * and the texture pool kept one set per cache entry. */
    {
        GeGpuAceStats ace;
        gegpu_ace_stats(&ace);
        if (ace.af != 0 || ace.af_samplers != 0u || ace.tex_pool_sets == 0u || ace.mips_entries != 0u) {
            fprintf(stderr, "gpu coherence selftest: FAIL ace-off af=%d af_samplers=%llu pool=%u mips=%llu\n",
                    ace.af, ace.af_samplers, ace.tex_pool_sets, ace.mips_entries);
            ok = 0;
        } else {
            printf("gpu coherence selftest: PASS ace-off af=0 af_samplers=0 pool=%u\n",
                   ace.tex_pool_sets);
        }
    }
#endif
    gegpu_shutdown();
#ifdef SR_GPU_COHERENCE_SELFTEST
    {
        const int held = gegpu_selftest_init_left();
        if (held) {
            fprintf(stderr, "gpu coherence selftest: FAIL %d objects are still held after gegpu_shutdown\n", held);
            ok = 0;
        }
    }
#endif
    sdl3vk_shutdown();
    free(arena);
    if (!validation_clean()) ok = 0;
    if (!ok) return 1;
#if defined(SR_GPU_MIPS_SELFTEST)
    puts("gpu mips selftest: OK");
#elif defined(SR_GPU_ACE_SELFTEST)
    puts("gpu ace selftest: OK");
#elif defined(SR_GPU_SNAPSHOT_SYNC_SELFTEST)
    puts("gpu snapshot sync selftest: OK");
#elif defined(SR_GPU_GLYPH_SELFTEST)
    puts("gpu glyph selftest: OK");
#elif defined(SR_GPU_TEXSCALE_SELFTEST)
    puts("gpu texscale selftest: OK");
#else
    puts("gpu coherence selftest: OK");
#endif
    return 0;
}
