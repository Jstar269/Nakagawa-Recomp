// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

#ifndef NK_LITE_LOG_H
#define NK_LITE_LOG_H

#include <inttypes.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

void nk_lite_exit_reason(const char *reason, int failure);
void nk_lite_frame_queued(uint64_t start, uint64_t end);
void nk_lite_frame_retired(void);
#ifdef SR_LITE_TITLE_DISC_ID
void nk_lite_log_checkpoint(void);
#endif
void nk_lite_display_waited(uint64_t ticks);
void nk_lite_hid_report(void);
/* 1 while the presenter owns libctru's gfx (lite_present.c). */
int nk_lite_gfx_active(void);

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

/* A stop is shown on the bottom screen by its code. The sentence is for the
 * person holding the console; the code is what the log and the docs name. */
static inline const char *nk_lite_stop_sentence(const char *code) {
    static const struct { const char *code, *sentence; } known[] = {
        { "LITE_NEW_3DS_REQUIRED",
          "This build runs only on a New Nintendo 3DS, New 3DS XL or New 2DS XL." },
        { "LITE_SD_LOG_UNAVAILABLE", "The SD card log could not be opened for writing." },
        { "LITE_TITLE_DISC_UNAVAILABLE", "The game's disc.iso is missing from its SD folder." },
        { "LITE_TITLE_IMAGE_UNAVAILABLE", "The game's program.bin is missing from its SD folder." },
        { "LITE_TITLE_IMAGE_SIZE_MISMATCH",
          "program.bin on the SD card is not the one this build was made from." },
        { "LITE_METADATA_UNREADABLE",
          "The disc's PARAM.SFO is unreadable or names another disc than this build." },
        { "LITE_64M_RAM_REQUIRED", "This game needs the PSP's extended 64 MB RAM, which Lite does not have." },
        { "LITE_ROMFS_UNAVAILABLE", "The build's own data (RomFS) could not be opened." },
        { "LITE_BUILD_RECORD_INVALID", "The build record in RomFS is damaged." },
    };
    if (!code) return NULL;
    for (size_t i = 0; i < sizeof known / sizeof known[0]; ++i) {
        size_t n = strlen(known[i].code);
        if (strncmp(code, known[i].code, n) == 0 && (code[n] == '\0' || code[n] == ':' || code[n] == ' '))
            return known[i].sentence;
    }
    return NULL;
}

/* The last complete stderr line that starts with a named code (an upper-case
 * word of at least four characters with an underscore, then ':', ' ' or the
 * end). A runtime stop names itself this way, so the stop screen can show it
 * even when the code came from a layer that does not know about the screen. */
typedef struct {
    char line[160];
    size_t length;
    int overflow;
    char named[160];
} NkLiteNamedLine;

static inline int nk_lite_line_is_named(const char *line, size_t length) {
    size_t i = 0;
    int underscore = 0;
    while (i < length && ((line[i] >= 'A' && line[i] <= 'Z') || (line[i] >= '0' && line[i] <= '9') ||
                          line[i] == '_')) {
        underscore |= line[i] == '_';
        ++i;
    }
    if (i < 4 || !underscore || !(line[0] >= 'A' && line[0] <= 'Z')) return 0;
    return i == length || line[i] == ':' || line[i] == ' ';
}

static inline void nk_lite_track_named(NkLiteNamedLine *t, const char *bytes, size_t size) {
    for (size_t i = 0; i < size; ++i) {
        const char c = bytes[i];
        if (c == '\n') {
            if (!t->overflow && nk_lite_line_is_named(t->line, t->length)) {
                memcpy(t->named, t->line, t->length);
                t->named[t->length] = '\0';
            }
            t->length = 0;
            t->overflow = 0;
        } else if (t->length + 1u < sizeof t->line) {
            t->line[t->length++] = c == '\r' ? ' ' : c;
        } else {
            /* Keep the first part of a long line; a code is always at its start. */
            if (!t->overflow && nk_lite_line_is_named(t->line, t->length)) {
                memcpy(t->named, t->line, t->length);
                t->named[t->length] = '\0';
            }
            t->overflow = 1;
        }
    }
}

enum { NK_LITE_WINDOW_FRAMES = 60, NK_LITE_LOG_WINDOWS = 1024 };

typedef struct {
    uint64_t present_wait_ticks;
} NkLiteFrameTotals;

typedef struct {
    uint64_t present_ticks, ge_calls, ge_ticks;
    NkLiteFrameTotals time;
} NkLiteQueuedFrame;

typedef struct {
    uint64_t end_frame, intervals, interval_ticks, worst_ticks, ge_ticks, present_ticks;
    uint32_t blanks[5]; /* 0, 1, 2, 3, or more than 3 delivered host events */
    uint32_t suspend_intervals;
    NkLiteFrameTotals time;
} NkLiteFrameWindow;

typedef struct {
    uint64_t frames, last_present;
    uint64_t ge_calls_entered, ge_calls_returned, ge_total_ticks;
    uint64_t ge_calls_at_present, ge_ticks_at_present;
    uint64_t ge_calls_at_report, ge_ticks_at_report;
    uint32_t ge_first_addr, ge_last_addr, last_blank, last_suspend;
    unsigned saved;
    NkLiteFrameTotals last;
    NkLiteFrameWindow current, windows[NK_LITE_LOG_WINDOWS];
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

/* The first observed retirement starts the clock. Use submission-time work
 * counters so later guest work cannot be attributed to this frame. */
static inline void nk_lite_log_present(NkLiteFrameLog *log, FILE *out, uint32_t hz,
                                       uint64_t end, uint32_t blank, uint32_t suspend,
                                       const NkLiteQueuedFrame *frame) {
    NkLiteFrameWindow *w = &log->current;
    if (log->frames) {
        const uint64_t interval = end - log->last_present;
        uint32_t blanks = blank - log->last_blank;
        if (suspend != log->last_suspend) ++w->suspend_intervals;
        else ++w->blanks[blanks > 3 ? 4 : blanks];
        w->interval_ticks += interval;
        if (interval > w->worst_ticks) w->worst_ticks = interval;
        ++w->intervals;
    }
    w->end_frame = ++log->frames;
    log->last_present = end;
    log->last_blank = blank;
    log->last_suspend = suspend;
    w->present_ticks += frame->present_ticks;
    log->ge_calls_at_present = frame->ge_calls;
    log->ge_ticks_at_present = frame->ge_ticks;
    w->ge_ticks = log->ge_ticks_at_present - log->ge_ticks_at_report;
    w->time = (NkLiteFrameTotals){
        .present_wait_ticks = frame->time.present_wait_ticks - log->last.present_wait_ticks,
    };
    if (log->frames == 1u) {
        fprintf(out, "LITE_FIRST_PRESENT frames=1 ge_calls=%" PRIu64
                " ge_ms=%.3f present_ms=%.3f\n", log->ge_calls_at_present,
                nk_lite_ms(w->ge_ticks, hz), nk_lite_ms(w->present_ticks, hz));
    }
    if (log->frames % NK_LITE_WINDOW_FRAMES == 0) {
        if (log->saved < NK_LITE_LOG_WINDOWS) log->windows[log->saved++] = *w;
        *w = (NkLiteFrameWindow){0};
        log->last = frame->time;
        log->ge_calls_at_report = log->ge_calls_at_present;
        log->ge_ticks_at_report = log->ge_ticks_at_present;
    }
}

static inline void nk_lite_dump_window(const NkLiteFrameWindow *w, FILE *out, uint32_t hz) {
    const unsigned frames = (unsigned)((w->end_frame - 1u) % NK_LITE_WINDOW_FRAMES + 1u);
    const double interval = nk_lite_ms(w->interval_ticks, hz);
    const double ge = nk_lite_ms(w->ge_ticks, hz);
    const double display_wait = nk_lite_ms(w->time.present_wait_ticks, hz);
    const double present = nk_lite_ms(w->present_ticks, hz) - display_wait;
    fprintf(out, "LITE_FRAME frames=%" PRIu64 " window_frames=%u intervals=%" PRIu64
            " avg_ms=%.3f worst_ms=%.3f ge_avg_ms=%.3f present_avg_ms=%.3f"
            " wait_avg_ms=%.3f guest_aot_ms=NOT_MEASURED"
            " vb0=%" PRIu32 " vb1=%" PRIu32 " vb2=%" PRIu32 " vb3=%" PRIu32
            " vb_more=%" PRIu32 " vb_suspend=%" PRIu32 "\n",
            w->end_frame, frames, w->intervals, w->intervals ? interval / w->intervals : 0.0,
            nk_lite_ms(w->worst_ticks, hz), ge / frames, present / frames,
            display_wait / frames,
            w->blanks[0], w->blanks[1], w->blanks[2], w->blanks[3], w->blanks[4],
            w->suspend_intervals);
}

static inline void nk_lite_log_tail(const NkLiteFrameLog *log, FILE *out, uint32_t hz) {
    for (unsigned i = 0; i < log->saved; ++i) nk_lite_dump_window(&log->windows[i], out, hz);
    if (log->current.end_frame) nk_lite_dump_window(&log->current, out, hz);
    const uint64_t lost = log->frames / NK_LITE_WINDOW_FRAMES - log->saved;
    if (lost) fprintf(out, "LITE_FRAME_OVERFLOW windows=%" PRIu64 "\n", lost);
    fprintf(out, "LITE_GE_SUMMARY calls_entered=%" PRIu64 " calls_returned=%" PRIu64
            " first_addr=0x%08" PRIx32 " last_addr=0x%08" PRIx32
            " calls_returned_after_last_present=%" PRIu64 " ge_ms_after_last_present=%.3f\n",
            log->ge_calls_entered, log->ge_calls_returned, log->ge_first_addr, log->ge_last_addr,
            log->ge_calls_returned - log->ge_calls_at_present,
            nk_lite_ms(log->ge_total_ticks - log->ge_ticks_at_present, hz));
}
#endif
