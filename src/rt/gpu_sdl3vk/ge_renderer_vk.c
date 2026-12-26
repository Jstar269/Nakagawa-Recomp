// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

#include "../ge_renderer.h"
#include "../ge_shared.h"
#include "ge_gpu.h"

_Static_assert(GE_RENDERER_PRESENT_TARGET_FAILED == GEGPU_PRESENT_TARGET_FAILED &&
               GE_RENDERER_PRESENT_NOT_RESIDENT == GEGPU_PRESENT_NOT_RESIDENT &&
               GE_RENDERER_PRESENT_WINDOW_CLOSED == GEGPU_PRESENT_WINDOW_CLOSED &&
               GE_RENDERER_PRESENT_SHOWN == GEGPU_PRESENT_SHOWN &&
               GE_RENDERER_PRESENT_DISPLAY_BUSY == GEGPU_PRESENT_DISPLAY_BUSY,
               "the Vulkan adapter passes through present results");
_Static_assert((int)GE_RENDERER_SYNC_FAILED == (int)GEGPU_SYNC_FAILED &&
               (int)GE_RENDERER_SYNC_OK == (int)GEGPU_SYNC_OK &&
               (int)GE_RENDERER_SYNC_NO_TARGET == (int)GEGPU_SYNC_NO_TARGET,
               "the Vulkan adapter passes through framebuffer sync results");

static const GeRendererOps s_vulkan = {
    .init = gegpu_init,
    .shutdown = gegpu_shutdown,
    .hooks = ge_get_gpu_hooks,
    .flush = gegpu_flush,
    .present = gegpu_present,
    .sync_guest_fb = gegpu_sync_guest_fb,
    .note_guest_flip = gegpu_note_guest_flip,
    .fallback_counts = gegpu_fallback_counts,
    .capture_materialize = gegpu_capture_materialize,
    .replay_reset = gegpu_replay_reset,
    .replay_stats_reset = gegpu_replay_stats_reset,
    .replay_stats_get = gegpu_replay_stats_get,
    .cpu_profile_stats_get = gegpu_cpu_profile_stats_get,
    .render_scale_row = gegpu_render_scale_row,
    .set_render_scale = gegpu_set_render_scale,
    .texdump_start = gegpu_texdump_start,
    .texdump_unavailable = gegpu_texdump_unavailable,
    .texdump_stop = gegpu_texdump_stop,
    .texdump_row = gegpu_texdump_row,
    .texdump_status = gegpu_texdump_status,
};

const GeRendererOps *ge_renderer_get(void) {
    return &s_vulkan;
}
