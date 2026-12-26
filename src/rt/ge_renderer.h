// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

#ifndef GE_RENDERER_H
#define GE_RENDERER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct GeGpuHooks;
struct GeGpuReplayStats;
struct GeGpuCpuProfileStats;
struct NkRenderFallbackCounts;

/* The existing framebuffer descriptor carries both visible extent and row stride. */
typedef struct GeGpuFbDescriptor GeRendererFbDescriptor;

enum {
    GE_RENDERER_PRESENT_TARGET_FAILED = -2,
    GE_RENDERER_PRESENT_NOT_RESIDENT = -1,
    GE_RENDERER_PRESENT_WINDOW_CLOSED = 0,
    GE_RENDERER_PRESENT_SHOWN = 1,
    GE_RENDERER_PRESENT_DISPLAY_BUSY = 2,
};

enum {
    GE_RENDERER_SYNC_FAILED = -1,
    GE_RENDERER_SYNC_OK = 1,
    GE_RENDERER_SYNC_NO_TARGET = 2,
};

typedef struct GeRendererOps {
    /* The host is ready before init. Init success installs GE hooks; shutdown clears them. */
    int (*init)(void);
    void (*shutdown)(void);
    const struct GeGpuHooks *(*hooks)(void);
    void (*flush)(const char *reason);

    /* TARGET_FAILED can leave the latest pixels on the device. Call sync_guest_fb before
     * attempting to present guest bytes. NOT_RESIDENT already permits a guest-memory present. */
    int (*present)(uint32_t fbaddr, int fmt, uint32_t stride);
    /* NO_TARGET also validates the descriptor. In that case guest memory is authoritative. */
    int (*sync_guest_fb)(const GeRendererFbDescriptor *desc);
    void (*note_guest_flip)(void);
    void (*fallback_counts)(struct NkRenderFallbackCounts *out);

    int (*capture_materialize)(void);
    int (*replay_reset)(void);
    void (*replay_stats_reset)(void);
    void (*replay_stats_get)(struct GeGpuReplayStats *out);
    void (*cpu_profile_stats_get)(struct GeGpuCpuProfileStats *out);

    /* The render scale's row and its live change (ge_gpu.h, #3391). */
    int (*render_scale_row)(void);
    int (*set_render_scale)(int scale, char *err, size_t err_cap);

    int (*texdump_start)(const char *dir, char *err, size_t err_cap);
    const char *(*texdump_unavailable)(void);
    void (*texdump_stop)(void);
    int (*texdump_row)(void);
    void (*texdump_status)(unsigned long long *saved, unsigned long long *changing,
                           const char **stopped);
} GeRendererOps;

/* Renderer selected by the runtime build. Lookup does not initialize it. */
const GeRendererOps *ge_renderer_get(void);

#ifdef __cplusplus
}
#endif

#endif
