// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

#ifndef NK_LITE_LOG_H
#define NK_LITE_LOG_H

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>

void nk_lite_exit_reason(const char *reason, int failure);
void nk_lite_frame_presented(uint64_t start, uint64_t end);

typedef struct {
    char reason[128];
    int failed;
} NkLiteExit;

static inline void nk_lite_remember_exit(NkLiteExit *state, const char *reason, int failure) {
    if (reason && *reason && (!state->reason[0] || (failure && !state->failed)))
        snprintf(state->reason, sizeof state->reason, "%s", reason);
    if (failure) state->failed = 1;
}

static inline int nk_lite_status(const NkLiteExit *state, int status) {
    return state->failed && status == 0 ? 1 : status;
}

typedef struct {
    uint64_t frames, last_present, ge_ticks, present_ticks;
    uint64_t interval_ticks, worst_ticks, intervals;
} NkLiteFrameLog;

static inline double nk_lite_ms(uint64_t ticks, uint32_t hz) {
    return (double)ticks * 1000.0 / (double)hz;
}

/* A frame interval runs from one completed present to the next. The first
 * frame starts the clock, so the first 60-frame report has 59 intervals. */
static inline void nk_lite_log_present(NkLiteFrameLog *log, FILE *out, uint32_t hz,
                                       uint64_t start, uint64_t end) {
    if (log->frames) {
        uint64_t interval = end - log->last_present;
        log->interval_ticks += interval;
        if (interval > log->worst_ticks) log->worst_ticks = interval;
        ++log->intervals;
    }
    ++log->frames;
    log->last_present = end;
    log->present_ticks += end - start;
    if (log->frames % 60u == 0u) {
        fprintf(out, "LITE_FRAME frames=%" PRIu64 " intervals=%" PRIu64
                " avg_ms=%.3f worst_ms=%.3f ge_avg_ms=%.3f present_avg_ms=%.3f"
                " guest_aot_ms=NOT_MEASURED\n",
                log->frames, log->intervals, nk_lite_ms(log->interval_ticks, hz) / log->intervals,
                nk_lite_ms(log->worst_ticks, hz), nk_lite_ms(log->ge_ticks, hz) / 60.0,
                nk_lite_ms(log->present_ticks, hz) / 60.0);
        log->interval_ticks = log->worst_ticks = log->intervals = 0;
        log->ge_ticks = log->present_ticks = 0;
    }
}
#endif
