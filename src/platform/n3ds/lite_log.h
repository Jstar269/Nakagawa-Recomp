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
    uint64_t frames, last_present, present_ticks;
    uint64_t interval_ticks, worst_ticks, intervals;
    uint64_t ge_calls_entered, ge_calls_returned, ge_total_ticks;
    uint64_t ge_calls_at_present, ge_ticks_at_present;
    uint64_t ge_calls_at_report, ge_ticks_at_report;
    uint32_t ge_first_addr, ge_last_addr;
} NkLiteFrameLog;

static inline double nk_lite_ms(uint64_t ticks, uint32_t hz) {
    return (double)ticks * 1000.0 / (double)hz;
}

static inline void nk_lite_ge_enter(NkLiteFrameLog *log, FILE *out, uint32_t addr, int resume) {
    log->ge_last_addr = addr;
    if (++log->ge_calls_entered == 1u) {
        log->ge_first_addr = addr;
        fprintf(out, "LITE_GE_FIRST_ENTER addr=0x%08" PRIx32 " resume=%d\n", addr, resume);
        fflush(out);
    }
}

static inline void nk_lite_ge_return(NkLiteFrameLog *log, FILE *out, uint32_t hz,
                                    uint32_t next, uint64_t elapsed) {
    log->ge_total_ticks += elapsed;
    if (++log->ge_calls_returned == 1u) {
        fprintf(out, "LITE_GE_FIRST_RETURN next=0x%08" PRIx32 " ge_ms=%.3f\n",
                next, nk_lite_ms(elapsed, hz));
        fflush(out);
    }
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
    log->ge_calls_at_present = log->ge_calls_returned;
    log->ge_ticks_at_present = log->ge_total_ticks;
    if (log->frames == 1u) {
        fprintf(out, "LITE_FIRST_PRESENT frames=1 ge_calls=%" PRIu64
                " ge_ms=%.3f present_ms=%.3f\n", log->ge_calls_at_present,
                nk_lite_ms(log->ge_ticks_at_present, hz), nk_lite_ms(log->present_ticks, hz));
        fflush(out);
    }
    if (log->frames % 60u == 0u) {
        fprintf(out, "LITE_FRAME frames=%" PRIu64 " intervals=%" PRIu64
                " avg_ms=%.3f worst_ms=%.3f ge_avg_ms=%.3f present_avg_ms=%.3f"
                " guest_aot_ms=NOT_MEASURED\n",
                log->frames, log->intervals, nk_lite_ms(log->interval_ticks, hz) / log->intervals,
                nk_lite_ms(log->worst_ticks, hz),
                nk_lite_ms(log->ge_ticks_at_present - log->ge_ticks_at_report, hz) / 60.0,
                nk_lite_ms(log->present_ticks, hz) / 60.0);
        log->interval_ticks = log->worst_ticks = log->intervals = 0;
        log->present_ticks = 0;
        log->ge_calls_at_report = log->ge_calls_at_present;
        log->ge_ticks_at_report = log->ge_ticks_at_present;
    }
}

static inline void nk_lite_log_tail(const NkLiteFrameLog *log, FILE *out, uint32_t hz) {
    const uint64_t window_frames = log->frames % 60u;
    if (window_frames) {
        fprintf(out, "LITE_FRAME_TAIL frames=%" PRIu64 " window_frames=%" PRIu64
                " intervals=%" PRIu64 " interval_ms=%.3f worst_ms=%.3f ge_calls=%" PRIu64
                " ge_ms=%.3f present_ms=%.3f\n",
                log->frames, window_frames, log->intervals, nk_lite_ms(log->interval_ticks, hz),
                nk_lite_ms(log->worst_ticks, hz), log->ge_calls_at_present - log->ge_calls_at_report,
                nk_lite_ms(log->ge_ticks_at_present - log->ge_ticks_at_report, hz),
                nk_lite_ms(log->present_ticks, hz));
    }
    fprintf(out, "LITE_GE_SUMMARY calls_entered=%" PRIu64 " calls_returned=%" PRIu64
            " first_addr=0x%08" PRIx32 " last_addr=0x%08" PRIx32
            " calls_returned_after_last_present=%" PRIu64 " ge_ms_after_last_present=%.3f\n",
            log->ge_calls_entered, log->ge_calls_returned, log->ge_first_addr, log->ge_last_addr,
            log->ge_calls_returned - log->ge_calls_at_present,
            nk_lite_ms(log->ge_total_ticks - log->ge_ticks_at_present, hz));
}
#endif
