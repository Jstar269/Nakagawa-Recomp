// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

#define _POSIX_C_SOURCE 200809L
#define SR_PERF_HUD_CLIENT 1

#include "recomp.h"
#include "debug.h"
#include "perf.h"

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Standalone runtime stubs for symbols referenced by uncalled paths in recomp.c and
 * guest_interp.c. GNU ld --gc-sections drops those sections before diagnosing references,
 * whereas lld resolves object-level symbols first. */
volatile int g_sr_vram_read_pending = 0;
void sr_ge_vram_read_prepare(uint32_t addr, uint32_t width) { (void)addr; (void)width; }
void sr_ge_vram_write_prepare(uint32_t addr, uint32_t width) { (void)addr; (void)width; }
void sr_ge_vram_write_commit(uint32_t addr, uint32_t width) { (void)addr; (void)width; }
uint32_t sr_get_ge_status(void) { return 0u; }
uint64_t SDL_GetTicksNS(void) { return 0u; }
uint32_t g_sr_debug = 0;
SrMemWatch g_sr_mem_watches[SR_MAX_MEM_WATCHES];
int g_sr_mem_watch_count_storage = 0;
atomic_uint_least32_t g_sr_store_armed;
int g_sr_metadata_watch = 0;
uint32_t g_sr_mem_watch_context_pc = 0;
unsigned g_sr_mem_watch_context_limit = 0;
unsigned g_sr_mem_watch_context_count = 0;
int g_sr_mem_watch_context_fpr = -1;
uint32_t g_sr_mem_watch_context_fpr_value = 0;
uint32_t g_sr_store_context_pc_storage = 0;
unsigned g_sr_store_context_count = 0;
unsigned g_sr_store_context_limit = 0;
int g_sr_store_context_mem_gpr = -1;
uint32_t g_sr_store_context_mem_offset = 0;
unsigned g_sr_store_context_mem_words = 0;
int g_sr_last_writer_enabled_storage = 0;
void sr_note_mem_write(uint32_t addr, uint32_t width, uint32_t val, uint32_t pc) {
    (void)addr; (void)width; (void)val; (void)pc;
}
CpuState *s_cpu = NULL;
int sr_sched_on = 0;
atomic_int_least32_t sr_timeslice;
atomic_int_least32_t sr_preempt_due;
uint32_t sched_current_uid(void) { return 0u; }
void sr_yield(CpuState *s) { (void)s; }
uint32_t sr_hle_resolve_late_import(uint32_t nid) { (void)nid; return 0u; }
uint32_t sr_syscall(CpuState *s, uint32_t nid) { (void)s; (void)nid; return 0u; }
int sr_vfpu_interp(CpuState *s, uint32_t op) { (void)s; (void)op; return 0; }

static int s_checks;
static int s_failures;

#define CHECK(cond, ...) do {                                                   \
    s_checks++;                                                                 \
    if (!(cond)) {                                                              \
        s_failures++;                                                           \
        fprintf(stderr, "FAIL: ");                                             \
        fprintf(stderr, __VA_ARGS__);                                           \
        fputc('\n', stderr);                                                    \
    }                                                                           \
} while (0)

/* Telemetry emission unit.  A PERF line is written from the guest thread, and guest time is
 * host time, so how many stdio calls a line costs is guest-visible latency: on the MinGW C
 * runtime a formatted fprintf() to the unbuffered stderr stopped the flagship for ~25-30 ms
 * per line (~55 ms every second under SR_PERF), which made a two-VBLANK-gated title run at 2.26
 * VBLANKs per frame instead of 2.02.  The contract pinned here is that each telemetry line
 * reaches the emitter as one finished, newline-terminated string, so the stream sees one write
 * per line.  The production report path is driven through the test sink; with the old direct
 * fprintf(stderr, ...) the sink is never reached and the line count below is 0. */
#define REPORT_LINES 8
static char s_report_lines[REPORT_LINES][2048];
static size_t s_report_lens[REPORT_LINES];
static int s_report_count;

static void capture_report_line(const char *line, size_t len) {
    if (s_report_count < REPORT_LINES && len < sizeof s_report_lines[0]) {
        memcpy(s_report_lines[s_report_count], line, len);
        s_report_lines[s_report_count][len] = '\0';
        s_report_lens[s_report_count] = len;
    }
    s_report_count++;
}

static int whole_line(int i, const char *prefix) {
    if (i >= s_report_count || i >= REPORT_LINES) return 0;
    const char *l = s_report_lines[i];
    size_t n = s_report_lens[i];
    return n > strlen(prefix) && strncmp(l, prefix, strlen(prefix)) == 0 &&
           n == strlen(l) && l[n - 1u] == '\n' && strchr(l, '\n') == l + n - 1u;
}

static void test_telemetry_lines_are_emitted_whole(void) {
#ifdef _WIN32
    putenv("SR_PERF=1");
#else
    setenv("SR_PERF", "1", 1);
#endif
    sr_perf_init();
    sr_perf_test_set_report_sink(capture_report_line);
    s_report_count = 0;
    sr_perf_ge_frontend_profile_config(8, 1);
    sr_perf_ge_frontend_profile(SR_PERF_GE_FRONTEND_COMMAND_DISPATCH, 240, 3, 3);
    sr_perf_ge_frontend_profile(SR_PERF_GE_FRONTEND_DRAW_SETUP, 100, 2, 8);
    sr_perf_test_force_report();
    sr_perf_test_set_report_sink(NULL);
    CHECK(s_report_count == 4,
          "one telemetry interval emitted %d line units (expected PERF, PERF_ATTRIB, GE frontend "
          "and PERF_PACING)",
          s_report_count);
    CHECK(whole_line(0, "PERF vblank_total="),
          "the PERF line was not delivered as one whole newline-terminated string");
    CHECK(whole_line(0, "PERF vblank_total=") && strstr(s_report_lines[0], " target30=") != NULL,
          "the PERF line lost its final field");
    CHECK(whole_line(1, "PERF_ATTRIB aot_ms="),
          "the PERF_ATTRIB line was not delivered as one whole newline-terminated string");
    CHECK(whole_line(1, "PERF_ATTRIB aot_ms=") && strstr(s_report_lines[1], " output_ms=") != NULL,
          "the PERF_ATTRIB line lost its final field");
    CHECK(whole_line(2, "PERF_GE_FRONTEND stride=8 calibration=1"),
          "the GE frontend profile was not delivered as one whole line");
    CHECK(whole_line(2, "PERF_GE_FRONTEND stride=8 calibration=1") &&
              strstr(s_report_lines[2],
                     "draw_setup_sample_ns=100 draw_setup_samples=2 draw_setup_eligible=8") != NULL,
          "the GE frontend profile lost sampled timing or eligibility counts");
}

/* PERF_AUDIO (#1296): the host-queue depth seen before each push and the silence of each
 * underrun, per channel, so an audio gap can be told apart from a guest that is merely slow.
 * Channel 8 gets a full queue, a nearly drained one, and an underrun after 20 ms of silence;
 * channel 0 gets one push; the other channels are silent and print nothing. */
static void test_audio_queue_line(void) {
    sr_perf_init();
    sr_perf_test_set_report_sink(capture_report_line);
    s_report_count = 0;
    sr_perf_audio_queue(8, 4410u, 0u, 0);
    sr_perf_audio_queue(8, 441u, 0u, 0);
    sr_perf_audio_queue(8, 0u, 20000000u, 1);
    sr_perf_audio_queue(0, 2205u, 0u, 0);
    sr_perf_audio_queue(SR_PERF_AUDIO_CHANNELS, 1u, 1u, 1);
    sr_perf_test_force_report();
    sr_perf_test_set_report_sink(NULL);
    CHECK(s_report_count == 5,
          "one interval with two pushed channels emitted %d line units (expected PERF, "
          "PERF_ATTRIB, two PERF_AUDIO and PERF_PACING)", s_report_count);
    CHECK(whole_line(2, "PERF_AUDIO ch=0 ") &&
              strcmp(s_report_lines[2], "PERF_AUDIO ch=0 pushes=1 q_min_ms=50.0 q_max_ms=50.0 "
                                        "underruns=0 starved_ms=0.000\n") == 0,
          "channel 0 audio line was '%s'", s_report_count > 2 ? s_report_lines[2] : "");
    CHECK(whole_line(3, "PERF_AUDIO ch=8 ") &&
              strcmp(s_report_lines[3], "PERF_AUDIO ch=8 pushes=3 q_min_ms=0.0 q_max_ms=100.0 "
                                        "underruns=1 starved_ms=20.000\n") == 0,
          "channel 8 audio line was '%s'", s_report_count > 3 ? s_report_lines[3] : "");

    /* The next interval starts empty: no push, no PERF_AUDIO line. */
    s_report_count = 0;
    sr_perf_test_set_report_sink(capture_report_line);
    sr_perf_test_force_report();
    sr_perf_test_set_report_sink(NULL);
    CHECK(s_report_count == 3, "an interval without pushes emitted %d line units (expected 3)",
          s_report_count);
}

/* Live profile view (#314). The history ring keeps the newest SR_PERF_HISTORY_LEN closed
 * intervals, ages from the newest, and drops the oldest when full. */
static void test_live_history_ring(void) {
    static SrPerfHistory history;
    SrPerfLiveInterval interval;
    sr_perf_history_reset(&history);
    CHECK(sr_perf_history_at(&history, 0) == NULL, "an empty ring has no newest interval");
    memset(&interval, 0, sizeof(interval));
    for (unsigned i = 1; i <= 3; i++) {
        interval.wall_ns = i;
        sr_perf_history_push(&history, &interval);
    }
    CHECK(history.count == 3, "three pushes hold three intervals (count=%u)", history.count);
    CHECK(sr_perf_history_at(&history, 0) && sr_perf_history_at(&history, 0)->wall_ns == 3,
          "age 0 is the newest push");
    CHECK(sr_perf_history_at(&history, 2) && sr_perf_history_at(&history, 2)->wall_ns == 1,
          "age 2 is the oldest of three");
    CHECK(sr_perf_history_at(&history, 3) == NULL, "no interval past the oldest held");
    for (unsigned i = 4; i <= SR_PERF_HISTORY_LEN + 5u; i++) {
        interval.wall_ns = i;
        sr_perf_history_push(&history, &interval);
    }
    CHECK(history.count == SR_PERF_HISTORY_LEN, "a full ring holds %u (count=%u)",
          SR_PERF_HISTORY_LEN, history.count);
    CHECK(sr_perf_history_at(&history, 0)->wall_ns == SR_PERF_HISTORY_LEN + 5u,
          "the newest survives a wrap");
    CHECK(sr_perf_history_at(&history, SR_PERF_HISTORY_LEN - 1u)->wall_ns == 6u,
          "the oldest held after a wrap is the first not dropped (wall_ns=%llu)",
          (unsigned long long)sr_perf_history_at(&history, SR_PERF_HISTORY_LEN - 1u)->wall_ns);
    CHECK(sr_perf_history_at(&history, SR_PERF_HISTORY_LEN) == NULL, "no age past the ring");
    history.head = SR_PERF_HISTORY_LEN;
    CHECK(sr_perf_history_at(&history, 0) == NULL, "a corrupt head reads nothing");
    sr_perf_history_push(&history, &interval);
    CHECK(history.head == SR_PERF_HISTORY_LEN, "a corrupt head is not written through");
    sr_perf_history_push(NULL, &interval);
    CHECK(sr_perf_history_at(NULL, 0) == NULL, "a NULL ring is empty");
}

/* The rows are the PERF line's definitions: shares of the interval's wall time for the
 * guest/host split and residency, shares of the recorded thread states for the scheduler. */
static void test_live_rows(void) {
    SrPerfLiveInterval iv;
    SrPerfLiveRow rows[SR_PERF_LIVE_ROWS];
    memset(&iv, 0, sizeof(iv));
    CHECK(sr_perf_live_rows(&iv, rows, SR_PERF_LIVE_ROWS) == 0, "an empty interval has no rows");
    iv.wall_ns = 1000000000ull;
    iv.cpu_ns = 600000000ull;
    iv.ge_wait_ns = 100000000ull;
    iv.present_ns = 50000000ull;
    iv.idle_ns = 250000000ull;
    iv.presents = 60;
    iv.new_frames = 30;
    iv.aot_ns = 550000000ull;
    iv.interp_ns = 25000000ull;
    iv.aot_to_interp = 12;
    iv.interp_to_aot = 11;
    iv.sched_ns[SR_PERF_SCHED_RUNNING] = 300;
    iv.sched_ns[SR_PERF_SCHED_RUNNABLE] = 100;
    iv.sched_ns[SR_PERF_SCHED_BLOCKED] = 500;
    iv.sched_ns[SR_PERF_SCHED_IDLE] = 100;
    iv.ge_cpu_ns = 3100000ull;
    iv.gpu_draws = 812;
    iv.vk_submit_ns = 400000ull;
    iv.vk_wait_ns = 5200000ull;
    iv.vk_readback_ns = 100000ull;
    iv.audio_underruns = 2;
    CHECK(sr_perf_live_rows(&iv, rows, SR_PERF_LIVE_ROWS - 1u) == 0, "a short row buffer is refused");
    CHECK(sr_perf_live_rows(&iv, rows, SR_PERF_LIVE_ROWS) == SR_PERF_LIVE_ROWS, "eight rows");
    static const char *const want[SR_PERF_LIVE_ROWS][2] = {
        {"Frame", "30.0 game fps  16.7 ms per present"},
        {"Guest/host", "cpu 60%  ge wait 10%  present 5%  idle 25%"},
        {"Residency", "aot 55%  interpreter 3%"},
        {"Transitions", "12 to interpreter  11 to aot"},
        {"Scheduler", "run 30%  ready 10%  blocked 50%  idle 10%"},
        {"GE CPU", "3.1 ms  812 gpu draws"},
        {"Vulkan", "submit 0.4 wait 5.2 pipeline 0.0 readback 0.1 ms"},
        {"Audio", "2 underruns"},
    };
    for (unsigned i = 0; i < SR_PERF_LIVE_ROWS; i++) {
        CHECK(strcmp(rows[i].label, want[i][0]) == 0 && strcmp(rows[i].value, want[i][1]) == 0,
              "row %u was '%s' '%s' (expected '%s' '%s')", i, rows[i].label, rows[i].value,
              want[i][0], want[i][1]);
    }
    memset(iv.sched_ns, 0, sizeof(iv.sched_ns));
    (void)sr_perf_live_rows(&iv, rows, SR_PERF_LIVE_ROWS);
    CHECK(strcmp(rows[4].value, "no thread states recorded") == 0,
          "no thread states reads as such, not as 0%% everywhere");
}

/* Each closed telemetry interval lands in the history the live view reads, carrying the
 * interval's counters, and the transition hot spots are the summary's top_pcs. */
/* Audit 2026-11-17: the tier hooks run on every dispatch of a profiled run. A nested AOT or
 * interpreter call crosses no tier boundary, so it reads no host clock; before, each begin and
 * end read it and threw the value away, adding clock cost to the AOT time being measured. */
static unsigned s_clock_reads;
static uint64_t counting_wall(void) { return 50000000000ull + 1000u * (uint64_t)++s_clock_reads; }

static void test_nested_tier_calls_read_no_clock(void) {
    sr_perf_init();
    sr_perf_test_set_clocks(counting_wall, NULL);
    sr_perf_aot_begin(0x08804000u);              /* outermost: the AOT tier starts here */
    unsigned before = s_clock_reads;
    sr_perf_aot_begin(0x08804100u);
    sr_perf_aot_end();
    CHECK(s_clock_reads == before, "a nested AOT call read the clock %u times",
          s_clock_reads - before);
    sr_perf_interp_begin(0x08804200u);           /* AOT -> interpreter: a boundary */
    before = s_clock_reads;
    sr_perf_interp_begin(0x08804300u);
    sr_perf_interp_end(0x08804310u, 0);
    CHECK(s_clock_reads == before, "a nested interpreter call read the clock %u times",
          s_clock_reads - before);
    before = s_clock_reads;
    sr_perf_interp_end(0x08804210u, 0);
    sr_perf_aot_end();
    CHECK(s_clock_reads > before, "the outermost ends still time their tiers");
    sr_perf_test_set_clocks(NULL, NULL);
}

static void test_live_history_follows_the_report(void) {
    SrPerfTopPc top[4];
    sr_perf_init();
    unsigned before = sr_perf_history()->count;
    sr_perf_test_set_report_sink(capture_report_line);
    s_report_count = 0;
    sr_perf_audio_queue(3, 0u, 1000000u, 1);
    sr_perf_audio_queue(5, 0u, 1000000u, 1);
    for (int i = 0; i < 3; i++) {
        sr_perf_aot_begin(0x08804000u);
        sr_perf_interp_set_reason(SR_PERF_INTERP_STALE_BLOCK);
        sr_perf_interp_begin(0x08804120u);
        sr_perf_interp_end(0x08804130u, 0);
        sr_perf_aot_end();
    }
    sr_perf_aot_begin(0x08805000u);
    sr_perf_interp_begin(0x08805200u);
    sr_perf_interp_end(0x08805210u, 0);
    sr_perf_aot_end();
    sr_perf_test_force_report();
    sr_perf_test_set_report_sink(NULL);
    const SrPerfLiveInterval *newest = sr_perf_history_at(sr_perf_history(), 0);
    CHECK(sr_perf_history()->count == before + 1u, "one report pushed one interval (%u -> %u)",
          before, sr_perf_history()->count);
    CHECK(newest && newest->wall_ns > 0 && newest->audio_underruns == 2 &&
              newest->aot_to_interp == 4,
          "the newest interval carries the report's counters (underruns=%llu aot_to_interp=%llu)",
          newest ? (unsigned long long)newest->audio_underruns : 0ull,
          newest ? (unsigned long long)newest->aot_to_interp : 0ull);
    unsigned n = sr_perf_top_transitions(0, top, 4);
    CHECK(n == 2 && top[0].pc == 0x08804120u && top[0].count == 3 &&
              strcmp(top[0].reason, "stale-block") == 0 && top[1].pc == 0x08805200u &&
              strcmp(top[1].reason, "dispatch-miss") == 0,
          "top AOT->interpreter PCs, most frequent first (n=%u)", n);
    CHECK(sr_perf_top_transitions(0, top, 1) == 1, "the top list stops at the caller's max");
    CHECK(sr_perf_top_transitions(2, top, 4) == 0, "an unknown direction has no entries");
}

/* Audit 2026-11-17: the top-transitions table keeps 16 hot spots. A newcomer that takes the
 * lowest slot inherits that slot's count (Space-Saving), so a hot PC first seen after the table
 * filled still climbs to the top while one-off PCs pass through; before, every newcomer restarted
 * at 1, and the hot PC and the one-offs evicted each other from the same slot for ever. The
 * inherited part is reported as the entry's overcount, so the true count is known to lie in
 * [count - overcount, count]. */
static void set_env(const char *name, const char *value);

static void aot_to_interp_at(uint32_t pc) {
    sr_perf_aot_begin(0x08900000u);
    sr_perf_interp_begin(pc);
    sr_perf_interp_end(pc + 0x10u, 0);
    sr_perf_aot_end();
}

static void test_top_transitions_keep_a_late_hot_pc(void) {
    SrPerfTopPc top[16];
    const uint32_t hot = 0x08a00000u;
    sr_perf_test_reinit();
    for (uint32_t i = 0; i < 16u; i++) {
        aot_to_interp_at(0x08810000u + i * 0x100u);
        aot_to_interp_at(0x08810000u + i * 0x100u);
    }
    for (uint32_t i = 0; i < 200u; i++) {
        aot_to_interp_at(hot);
        aot_to_interp_at(0x08b00000u + i * 0x100u);
    }
    unsigned n = sr_perf_top_transitions(0, top, 16);
    CHECK(n == 16 && top[0].pc == hot && top[0].count >= 200u &&
              top[0].count - top[0].overcount <= 200u && top[0].overcount < top[0].count,
          "a hot PC seen after the table filled leads it (n=%u pc=0x%08x count=%llu overcount=%llu)",
          n, n ? top[0].pc : 0u, n ? (unsigned long long)top[0].count : 0ull,
          n ? (unsigned long long)top[0].overcount : 0ull);
    sr_perf_test_reinit();
}

/* Audit 2026-11-17: the JSON summary sits beside SR_PERF_CSV with its extension replaced. Only a
 * dot in the file name is an extension: a dot in a folder name ("v1.2") is not, and on Windows the
 * backslash separates folders too, so C:\runs\v1.2\perf does not become C:\runs\v1.json. */
static void expect_summary_path(const char *csv, const char *want) {
    char out[256];
    sr_perf_test_summary_path(csv, out, sizeof out);
    CHECK(strcmp(out, want) == 0, "summary path for [%s]: [%s] (expected [%s])", csv, out, want);
}

static void test_summary_path_beside_the_csv(void) {
    expect_summary_path("runs/perf.csv", "runs/perf.json");
    expect_summary_path("runs/v1.2/perf", "runs/v1.2/perf.json");
    expect_summary_path("perf", "perf.json");
#ifdef _WIN32
    expect_summary_path("C:\\runs\\v1.2\\perf", "C:\\runs\\v1.2\\perf.json");
    expect_summary_path("C:\\runs\\v1.2\\perf.csv", "C:\\runs\\v1.2\\perf.json");
    expect_summary_path("C:/runs\\v1.2\\perf", "C:/runs\\v1.2\\perf.json");
    expect_summary_path("C:\\runs/v1.2/perf", "C:\\runs/v1.2/perf.json");
#endif
}

/* The content cadence (#314): a repeated picture, a changed one, a frame whose only difference is
 * its row stride, the words past the width or the top byte, and a frame with no host pixels, each
 * counted as what it is; presents and VBLANKs stay what the run fed. Then the observer's host time
 * per frame, off and on (printed, not bounded: a busy host may take any time). */
static void test_content_cadence(void) {
    enum { W = 480, H = 272, WIDE = 512 };
    static uint32_t tight[W * H], wide[WIDE * H];
    for (uint32_t y = 0; y < H; y++) {
        for (uint32_t x = 0; x < WIDE; x++) {
            const uint32_t rgb = (x * 0x010307u + y * 0x030501u) & 0x00FFFFFFu;
            if (x < W) tight[y * W + x] = rgb;
            wide[y * WIDE + x] = x < W ? rgb | 0xFF000000u : 0xDEADBEEFu;   /* other alpha, padding */
        }
    }
    set_env("SR_PERF", "1");
    set_env("SR_CONTENT_CADENCE", "1");
    sr_perf_test_reinit();
    sr_perf_test_set_report_sink(capture_report_line);
    s_report_count = 0;
    static const struct { int wide, change, missing; } frames[] = {
        {0, 0, 0},   /* the first picture: changed */
        {0, 0, 0},   /* the same: repeated */
        {1, 0, 0},   /* another stride, alpha and padding: repeated */
        {0, 1, 0},   /* one pixel, one step of blue: changed */
        {0, 0, 1},   /* on the GPU only: missing */
        {0, 0, 0},   /* as before the missing one: repeated */
    };
    for (unsigned i = 0; i < sizeof frames / sizeof frames[0]; i++) {
        sr_perf_vblank();
        sr_perf_present_done(0, 1);
        if (frames[i].change) tight[W * H - 1u] ^= 1u;
        if (frames[i].missing) sr_perf_content_frame(NULL, W, H, W);
        else if (frames[i].wide) sr_perf_content_frame(wide, W, H, WIDE);
        else sr_perf_content_frame(tight, W, H, W);
    }
    sr_perf_present_busy();
    sr_perf_present_skip();
    sr_perf_present_skip();
    sr_perf_test_force_report();
    static const char want[] = "PERF_CONTENT vblanks=6 presents=6 new_frames=0 present_busy=1 "
                               "present_skips=2 changed=2 repeated=3 missing=1\n";
    int found = 0;
    for (int i = 0; i < s_report_count && i < REPORT_LINES; i++)
        found += strcmp(s_report_lines[i], want) == 0;
    CHECK(found == 1, "PERF_CONTENT: %d lines read \"%.*s\"", found, (int)sizeof want - 2, want);
    const SrPerfLiveInterval *iv = sr_perf_history_at(sr_perf_history(), 0);
    CHECK(iv && iv->content_changed == 2u && iv->content_repeated == 3u && iv->content_missing == 1u,
          "the live interval holds the content counts");

    uint64_t ns[2];
    for (int on = 0; on < 2; on++) {
        sr_perf_content_on = on;
        const uint64_t start = sr_exec_now_ns();
        for (int i = 0; i < 200; i++) sr_perf_content_frame(tight, W, H, W);
        ns[on] = (sr_exec_now_ns() - start) / 200u;
    }
    printf("profiler selftest: content cadence costs %.3f us a frame off, %.3f us on (480x272)\n",
           (double)ns[0] / 1000.0, (double)ns[1] / 1000.0);

    /* Off (the default): no line and no count. */
    set_env("SR_CONTENT_CADENCE", NULL);
    sr_perf_test_reinit();
    s_report_count = 0;
    sr_perf_content_frame(tight, W, H, W);
    sr_perf_test_force_report();
    sr_perf_test_set_report_sink(NULL);
    for (int i = 0; i < s_report_count && i < REPORT_LINES; i++)
        CHECK(!strstr(s_report_lines[i], "PERF_CONTENT"), "PERF_CONTENT printed with the switch off");
    iv = sr_perf_history_at(sr_perf_history(), 0);
    CHECK(iv && !iv->content_changed && !iv->content_repeated && !iv->content_missing,
          "nothing is counted with the switch off");
}

/* Audit 2026-11-17: shutdown writes the run's final attribution totals. It marked the counters shut
 * down before its forced report, which then returned at once, so the totals a run ended with were
 * the last periodic report's (at most once a minute), or none. */
static void test_shutdown_writes_final_attribution(void) {
    int found = 0;
    set_env("SR_PERF", "1");
    sr_perf_test_reinit();
    sr_perf_vblank_latch(50000u, 3u, 0);
    sr_perf_test_set_report_sink(capture_report_line);
    s_report_count = 0;
    sr_perf_shutdown();
    sr_perf_test_set_report_sink(NULL);
    for (int i = 0; i < s_report_count && i < REPORT_LINES; i++)
        if (whole_line(i, "PERF_ATTRIB vblank_late total=")) found = 1;
    CHECK(found, "shutdown wrote no final PERF_ATTRIB vblank_late line (%d lines)", s_report_count);
}

/* Guest symbol labels (codegen --symbol-map). The registered table is what the crash report and
 * the dispatch trace name addresses with; without a table every label is empty, so a build with
 * no map prints exactly what it printed before. Address 0 is a real function start on a zero-based
 * image, like the profiler's PC zero above. */
static void expect_label(uint32_t pc, const char *want) {
    char buf[64];
    const char *got = sr_guest_symbol_label(pc, buf, sizeof buf);
    CHECK(strcmp(got, want) == 0, "label for 0x%08" PRIx32 " is \"%s\" (expected \"%s\")",
          pc, got, want);
}

static void test_guest_symbol_labels(void) {
    static const SrGuestSymbol table[] = {
        {0x00000000u, 0x00000010u, "entry_stub"},
        {0x00000100u, 0x00000040u, "ball_update"},
        {0x00000200u, 0x00000000u, "game_loop"},     /* no size: only the start is named */
    };
    expect_label(0x00000100u, "");                    /* nothing registered yet */
    sr_guest_symbols_register(table, 3u);
    expect_label(0x00000000u, "entry_stub");
    expect_label(0x0000000cu, "entry_stub+0xc");
    expect_label(0x00000010u, "");                    /* one past the size */
    expect_label(0x00000100u, "ball_update");
    expect_label(0x0000013cu, "ball_update+0x3c");
    expect_label(0x00000140u, "");
    expect_label(0x00000200u, "game_loop");
    expect_label(0x00000204u, "");
    expect_label(0xfffffffcu, "");
    CHECK(sr_guest_symbol_at(0x00000120u) == &table[1], "0x120 resolves to the wrong entry");
    char tiny[8];
    CHECK(strcmp(sr_guest_symbol_label(0x0000013cu, tiny, sizeof tiny), "ball_up") == 0,
          "a short buffer is not truncated to its size");
    CHECK(sr_guest_symbol_label(0x00000100u, tiny, 0u)[0] == '\0', "a zero-size buffer is written");
    sr_guest_symbols_register(NULL, 0u);
    expect_label(0x00000100u, "");
}

/* New game frames versus presents (#1296). Hot Shots Tennis hands each finished frame to the
 * window twice (the same buffer immediately and for the next frame), so presents ran about twice
 * its real frame rate and the HUD's FPS read 35-39 where the game drew 18. Here two buffers
 * alternate, each presented twice, a new frame every 3 VBLANKs: 7 presents, 4 new frames over
 * 3 intervals of 3 VBLANKs. The forced report closes a 2 s interval. The next interval re-presents
 * the last buffer (no new frame), then flips 5 VBLANKs after the previous new frame. */
static void test_new_frames_are_distinct_buffers(void) {
    sr_perf_init();
    static const uint32_t buffers[] = { 0x04000000u, 0x04000000u, 0x04044000u, 0x04044000u,
                                        0x04000000u, 0x04000000u, 0x04044000u };
    static const uint32_t vcounts[] = { 10u, 10u, 13u, 13u, 16u, 16u, 19u };
    for (unsigned i = 0; i < sizeof buffers / sizeof buffers[0]; i++) {
        sr_perf_present_done(0, 1);
        sr_perf_present_frame(buffers[i], 0x44000u, vcounts[i]);
    }
    sr_perf_test_force_report();
    double presents = 0.0, frame_ms = 0.0, vblank_hz = 0.0, game_fps = 0.0, per_frame = 0.0;
    sr_perf_get_hud_metrics(&presents, &frame_ms, &vblank_hz);
    sr_perf_get_hud_frames(&game_fps, &per_frame);
    CHECK(presents == 3.5, "presents per second %.3f (expected 3.5: 7 presents in 2 s)", presents);
    CHECK(game_fps == 2.0, "game frames per second %.3f (expected 2.0: 4 new frames in 2 s)",
          game_fps);
    CHECK(per_frame == 3.0, "VBLANKs per new frame %.3f (expected 3.0)", per_frame);

    sr_perf_present_done(0, 1);
    sr_perf_present_frame(0x04044000u, 0x44000u, 22u);
    sr_perf_present_done(0, 1);
    sr_perf_present_frame(0x04000000u, 0x44000u, 24u);
    sr_perf_test_force_report();
    sr_perf_get_hud_frames(&game_fps, &per_frame);
    CHECK(game_fps == 0.5, "game frames per second %.3f in the second interval (expected 0.5)",
          game_fps);
    CHECK(per_frame == 5.0, "VBLANKs per new frame %.3f in the second interval (expected 5.0)",
          per_frame);
}

/* A title that redraws one framebuffer address and presents it again (The Sims 2 Castaway,
 * Medal of Honor Heroes: 29-30 presents a second of an animating picture, #3289) makes a new
 * frame per present of rendered content. Drawing to the address between presents counts a new
 * frame each time; the same address with nothing drawn is a re-present; a flip between two
 * buffers still counts one per flip, and drawing into the buffer about to be flipped to (the
 * back buffer) adds nothing to the one on show. */
static void test_new_frames_follow_rendered_content(void) {
    /* The previous test left 0x04000000 on show, so `a` differs from it. */
    const uint32_t a = 0x04044000u, b = 0x04000000u, bytes = 0x44000u;
    double game_fps = 0.0, per_frame = 0.0;

    sr_perf_init();
    sr_perf_present_done(0, 1);
    sr_perf_present_frame(a, bytes, 26u);               /* first present: a new frame */
    for (uint32_t v = 28u; v <= 34u; v += 2u) {         /* redrawn in place, shown again: 4 frames */
        sr_perf_note_render(a, 1u);
        sr_perf_present_done(0, 1);
        sr_perf_present_frame(a, bytes, v);
    }
    sr_perf_test_force_report();
    sr_perf_get_hud_frames(&game_fps, &per_frame);
    CHECK(game_fps == 2.5, "redrawn in place: %.3f game frames per second (expected 2.5: 5 in 2 s)",
          game_fps);
    CHECK(per_frame == 2.0, "redrawn in place: %.3f VBLANKs per new frame (expected 2.0)", per_frame);

    sr_perf_present_done(0, 1);

    sr_perf_present_frame(a, bytes, 36u);               /* nothing drawn: a re-present */
    sr_perf_present_done(0, 1);
    sr_perf_present_frame(a, bytes, 38u);
    sr_perf_test_force_report();
    sr_perf_get_hud_frames(&game_fps, &per_frame);
    CHECK(game_fps == 0.0, "unchanged buffer: %.3f game frames per second (expected 0)", game_fps);

    /* Double buffering: the GE draws the back buffer, each present flips to it. One frame per
     * flip. */
    sr_perf_note_render(b, 1u);
    sr_perf_present_done(0, 1);
    sr_perf_present_frame(b, bytes, 40u);
    sr_perf_note_render(a, 1u);
    sr_perf_present_done(0, 1);
    sr_perf_present_frame(a, bytes, 42u);
    sr_perf_note_render(b, 1u);
    sr_perf_present_done(0, 1);
    sr_perf_present_frame(b, bytes, 44u);
    sr_perf_present_done(0, 1);
    sr_perf_present_frame(b, bytes, 45u);               /* b drawn once, shown twice: one frame */
    sr_perf_test_force_report();
    sr_perf_get_hud_frames(&game_fps, &per_frame);
    CHECK(game_fps == 1.5, "double buffered: %.3f game frames per second (expected 1.5: 3 in 2 s)",
          game_fps);

    /* A draw to the other buffer does not make the shown one new. */
    sr_perf_note_render(a, 1u);
    sr_perf_present_done(0, 1);
    sr_perf_present_frame(b, bytes, 47u);
    sr_perf_test_force_report();
    sr_perf_get_hud_frames(&game_fps, &per_frame);
    CHECK(game_fps == 0.0, "draw to the other buffer: %.3f game frames per second (expected 0)",
          game_fps);
}

/* Present `buffer` and say whether it counted as a new frame (2 s interval: fps * 2). */
static int present_is_new(uint32_t buffer, uint32_t bytes) {
    static uint32_t vcount = 300u;
    double game_fps = 0.0, per_frame = 0.0;
    vcount += 2u;
    sr_perf_present_done(0, 1);
    sr_perf_present_frame(buffer, bytes, vcount);
    sr_perf_test_force_report();
    sr_perf_get_hud_frames(&game_fps, &per_frame);
    return (int)(game_fps * 2.0 + 0.5);
}

/* Which blocks of a buffer a note reaches (#3289): a range of several blocks, one that begins
 * before the buffer and runs into it, a write into the middle or the last block of the buffer,
 * a buffer that starts inside a block, and marks on one buffer that a present of another must
 * not clear. Each case shows the same address presented again, so only the note can count it. */
static void test_new_frames_render_ranges(void) {
    const uint32_t bytes = 0x44000u;
    const uint32_t a = 0x04044000u, b = 0x04100000u, c = 0x04088100u;   /* c starts mid-block */
    CHECK(present_is_new(a, bytes) == 1, "a different buffer is a new frame");
    CHECK(present_is_new(a, bytes) == 0, "nothing drawn: a re-present");

    sr_perf_note_render(a + 0x1000u, 0x2000u);          /* a transfer into the middle of the buffer */
    CHECK(present_is_new(a, bytes) == 1, "a write into the middle of a buffer counts");
    CHECK(present_is_new(a, bytes) == 0, "and is taken by that present");

    sr_perf_note_render(a - 0x400u, 0x800u);            /* begins in the previous buffer */
    CHECK(present_is_new(a, bytes) == 1, "a range that begins before the buffer and runs into it counts");

    sr_perf_note_render(a + bytes - 1u, 1u);            /* the last byte of the buffer */
    CHECK(present_is_new(a, bytes) == 1, "a write to the last byte of a buffer counts");

    sr_perf_note_render(a + bytes, 0x100u);             /* just past it */
    CHECK(present_is_new(a, bytes) == 0, "a write just past the buffer does not");

    sr_perf_note_render(a, 3u * SR_PERF_RENDER_BLOCK);  /* several blocks, all taken at once */
    CHECK(present_is_new(a, bytes) == 1, "a range of several blocks counts");
    CHECK(present_is_new(a, bytes) == 0, "and all of its blocks are taken");

    CHECK(present_is_new(c, bytes) == 1, "the mid-block buffer is a new frame");
    sr_perf_note_render(c + 0x2000u, 0x10u);
    CHECK(present_is_new(c, bytes) == 1, "a write into a buffer that starts mid-block counts");
    sr_perf_note_render(c + bytes - 1u, 1u);
    CHECK(present_is_new(c, bytes) == 1, "its last byte counts");
    CHECK(present_is_new(c, bytes) == 0, "and is taken");

    /* Three buffers: a mark on one that is not presented survives a present of another. */
    CHECK(present_is_new(b, bytes) == 1, "third buffer, by address");
    sr_perf_note_render(a, 1u);
    sr_perf_note_render(c, 1u);
    CHECK(present_is_new(b, bytes) == 0, "a draw to other buffers adds nothing to the one on show");
    CHECK(present_is_new(a, bytes) == 1, "a, by address");
    CHECK(present_is_new(a, bytes) == 0, "a's mark was taken by its present");
    CHECK(present_is_new(c, bytes) == 1, "c, by address");
    CHECK(present_is_new(c, bytes) == 0, "c's mark was taken by the present that showed it");
}

/* ---- frame pacing and host work per game frame (#1296) ------------------------------------
 * The CSV and JSON outputs are read back by column name, so a value written under the wrong
 * header fails as surely as a wrong count. */
static char s_csv_path[512];

static void set_env(const char *name, const char *value) {
#ifdef _WIN32
    _putenv_s(name, value ? value : "");
#else
    if (value) setenv(name, value, 1);
    else unsetenv(name);
#endif
}

static size_t read_file(const char *path, char *buf, size_t size) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    size_t n = fread(buf, 1, size - 1u, f);
    fclose(f);
    buf[n] = '\0';
    return n;
}

/* The value under `name` in the CSV's last row, or -1 when the column or the row is missing. */
static double csv_last(const char *name) {
    static char text[65536];
    if (!read_file(s_csv_path, text, sizeof text)) return -1.0;
    char *header_end = strchr(text, '\n');
    if (!header_end) return -1.0;
    *header_end = '\0';
    if (header_end > text && header_end[-1] == '\r') header_end[-1] = '\0';   /* a text-mode CSV */
    char *last = NULL;
    for (char *line = header_end + 1; *line;) {
        char *end = strchr(line, '\n');
        if (end && end > line) last = line;
        if (!end) break;
        *end = '\0';
        line = end + 1;
    }
    if (!last) return -1.0;
    int column = -1, i = 0;
    for (char *h = text, *next; h; h = next, i++) {
        next = strchr(h, ',');
        size_t len = next ? (size_t)(next - h) : strlen(h);
        if (next) next++;
        if (len == strlen(name) && strncmp(h, name, len) == 0) column = i;
    }
    if (column < 0) return -1.0;
    char *v = last;
    for (i = 0; v && i < column; i++) {
        v = strchr(v, ',');
        if (v) v++;
    }
    return v ? strtod(v, NULL) : -1.0;
}

static int csv_rows(void) {
    static char text[65536];
    if (!read_file(s_csv_path, text, sizeof text)) return -1;
    int lines = 0;
    for (const char *p = text; *p; p++) lines += *p == '\n';
    return lines - 1;   /* without the header */
}

static uint64_t s_fake_wall_ns;
static uint64_t s_fake_cpu_ns;
static uint64_t fake_wall(void) { return s_fake_wall_ns; }
static uint64_t fake_cpu(void) { return s_fake_cpu_ns; }

static void flip(uint32_t buffer, uint32_t vcount, double cpu_ms) {
    const uint64_t cpu_ns = (uint64_t)(cpu_ms * 1000000.0 + 0.5);
    s_fake_cpu_ns += cpu_ns;
    s_fake_wall_ns += cpu_ns + 1000000u;         /* a thread never runs longer than the wall time */
    sr_perf_present_done(0, 1);
    sr_perf_present_frame(buffer, 0x44000u, vcount);
}

/* Ten new frames (A/B alternate) and one re-present. VBLANK intervals 2, 2, 3, 0, 1 (after an
 * on-time and a masked latch), 1 (after a late latch), 6, 2 (across the re-present), 1: by count iv0
 * 1, iv1 3, iv2 3, iv3 1, iv4+ 1, and only one of the one-VBLANK intervals follows a late latch.
 * The scheduler thread's CPU per interval, ms:
 * 10, 20, 30, 16.683333 (exactly one display period: bounds are inclusive), 22 (exactly the
 * target), 45, 80, 5 + 3 across the re-present, 12. */
static void test_frame_intervals_and_work(void) {
    const uint32_t a = 0x04000000u, b = 0x04044000u;
    s_fake_wall_ns = 10000000000ull;
    s_fake_cpu_ns = 1000000000ull;
    sr_perf_test_set_clocks(fake_wall, fake_cpu);
    sr_perf_test_reinit();
    flip(a, 100u, 0.0);
    flip(b, 102u, 10.0);
    flip(a, 104u, 20.0);
    flip(b, 107u, 30.0);
    flip(a, 107u, 16.683333);
    sr_perf_vblank_latch(16000u, 1u, 0);       /* on time */
    sr_perf_vblank_latch(50000u, 3u, 1);       /* masked by the guest: not a late latch */
    flip(b, 108u, 22.0);
    sr_perf_vblank_latch(40000u, 2u, 0);       /* a late latch: two periods owed at once */
    flip(a, 109u, 45.0);
    flip(b, 115u, 80.0);
    flip(b, 116u, 5.0);                       /* a re-present: no new frame, no interval */
    flip(a, 117u, 3.0);
    flip(b, 118u, 12.0);
    sr_perf_test_force_report();
    static const struct { const char *column; double want; } cells[] = {
        { "new_frames", 10.0 }, { "new_frame_intervals", 9.0 }, { "new_frame_vblanks", 18.0 },
        { "new_frame_iv0", 1.0 }, { "new_frame_iv1", 3.0 }, { "new_frame_iv2", 3.0 },
        { "new_frame_iv3", 1.0 }, { "new_frame_iv4p", 1.0 }, { "new_frame_iv1_late", 1.0 },
        { "frame_work_frames", 9.0 }, { "frame_work_ms", 243.683 }, { "frame_work_max_ms", 80.0 },
        { "frame_work_le16_7", 4.0 }, { "frame_work_le22", 2.0 }, { "frame_work_le33_4", 1.0 },
        { "frame_work_le50_1", 1.0 }, { "frame_work_gt50_1", 1.0 },
    };
    for (unsigned i = 0; i < sizeof cells / sizeof cells[0]; i++) {
        double got = csv_last(cells[i].column);
        CHECK(got > cells[i].want - 0.0015 && got < cells[i].want + 0.0015,
              "CSV %s = %.3f (expected %.3f)", cells[i].column, got, cells[i].want);
    }

    /* The run's totals in the JSON summary, written at shutdown. */
    sr_perf_shutdown();
    char json_path[600];
    snprintf(json_path, sizeof json_path, "%.*s.json", (int)(strlen(s_csv_path) - 4u), s_csv_path);
    static char json[16384];
    CHECK(read_file(json_path, json, sizeof json) > 0, "the JSON summary was written");
    CHECK(strstr(json, "\"frames\":{\"new\":10,\"intervals\":9,\"interval_vblanks\":18,"
                       "\"intervals_by_vblanks\":[1,3,3,1,1],\"one_vblank_after_late_latch\":1,"
                       "\"work\":{\"frames\":9,\"ns\":243683333,\"max_ns\":80000000,\"buckets\":"
                       "{\"le16_7\":4,\"le22\":2,\"le33_4\":1,\"le50_1\":1,\"gt50_1\":1}}}") != NULL,
          "JSON frames section: %s", strstr(json, "\"frames\"") ? strstr(json, "\"frames\"") : json);
    remove(json_path);
    sr_perf_test_set_clocks(NULL, NULL);
    sr_perf_test_reinit();
}

/* A thread clock that reads more CPU time than the wall time between two new frames is not a
 * thread CPU clock (Windows does not promise thread cycles at the TSC rate): host work per frame
 * is turned off for the rest of the run with one line, and on again when the counters restart. */
static void test_thread_clock_guard(void) {
    const uint32_t a = 0x04000000u, b = 0x04044000u;
    s_fake_wall_ns = 20000000000ull;
    s_fake_cpu_ns = 2000000000ull;
    sr_perf_test_set_clocks(fake_wall, fake_cpu);
    sr_perf_test_reinit();
    sr_perf_test_set_report_sink(capture_report_line);
    s_report_count = 0;
    flip(a, 100u, 0.0);
    flip(b, 102u, 10.0);                         /* counted */
    s_fake_cpu_ns += 32000000u;                  /* 32 ms of thread CPU in 30 ms of wall: past the slack */
    s_fake_wall_ns += 30000000u;
    sr_perf_present_done(0, 1);
    sr_perf_present_frame(a, 0x44000u, 104u);
    flip(b, 106u, 5.0);                          /* consistent again, but the clock stays off */
    flip(a, 108u, 7.0);
    sr_perf_test_set_report_sink(NULL);
    sr_perf_test_force_report();
    CHECK(csv_last("new_frames") == 5.0 && csv_last("frame_work_frames") == 1.0 &&
              csv_last("frame_work_ms") > 9.9985 && csv_last("frame_work_ms") < 10.0015,
          "a rejected thread clock: new_frames %.0f, frame_work_frames %.0f, frame_work_ms %.3f "
          "(expected 5, 1, 10)", csv_last("new_frames"), csv_last("frame_work_frames"),
          csv_last("frame_work_ms"));
    CHECK(s_report_count == 1 &&
              strcmp(s_report_lines[0], "PERF: thread CPU clock read 32.000 ms over 30.000 ms of wall time; "
                                        "host work per frame is off for the rest of the run\n") == 0,
          "the rejected thread clock is reported once: %d lines, [%s]", s_report_count,
          s_report_count ? s_report_lines[0] : "");

    sr_perf_test_reinit();                       /* the counters restart: the clock is on again */
    flip(a, 110u, 0.0);
    s_fake_cpu_ns += 30500000u;                  /* 30.5 ms in 30 ms: inside the slack */
    s_fake_wall_ns += 30000000u;
    sr_perf_present_done(0, 1);
    sr_perf_present_frame(b, 0x44000u, 112u);
    sr_perf_test_force_report();
    CHECK(csv_last("frame_work_frames") == 1.0, "the thread clock is on again after a restart, "
          "within the slack (frame_work_frames %.0f)", csv_last("frame_work_frames"));
    sr_perf_test_set_clocks(NULL, NULL);
    sr_perf_test_reinit();
}

static uint32_t fake_pc(void) { return 0x08804000u; }
static uint32_t fake_uid(void) { return 7u; }

/* SR_PERF_CSV alone turns the counters on and writes nothing to stderr, the start-up line and the
 * cumulative PERF_ATTRIB lines included; SR_PERF=0 keeps them off even with an output path (the
 * benchmark's profiler-off leg); with SR_PERF the start-up line and the attribution lines leave as
 * one write each. */
static void test_files_only_counters(void) {
    set_env("SR_PERF", NULL);
    sr_perf_test_set_report_sink(capture_report_line);
    s_report_count = 0;
    sr_perf_test_reinit();
    CHECK(sr_perf_enabled, "SR_PERF_CSV alone turns the counters on");
    int rows = csv_rows();
    sr_perf_present_done(0, 1);
    sr_perf_test_force_report();
    sr_perf_phase_report(1);
    sr_perf_test_set_report_sink(NULL);
    CHECK(s_report_count == 0, "files-only counters emitted %d stderr lines (expected 0)",
          s_report_count);
    CHECK(csv_rows() == rows + 1, "files-only counters wrote a CSV row (%d -> %d)", rows, csv_rows());

    set_env("SR_PERF", "0");
    s_fake_wall_ns = 10000000000ull;
    sr_perf_test_set_clocks(fake_wall, NULL);
    sr_perf_test_reinit();
    CHECK(!sr_perf_enabled, "SR_PERF=0 keeps the counters off with SR_PERF_CSV set");
    char updates[64];
    CHECK(!sr_perf_hud_updates_text(updates, sizeof updates), "no timing package at run start");
    s_fake_wall_ns += 2000000000ull;
    sr_perf_hud_publish_updates(1, 1234u);
    s_fake_wall_ns += 3456000000ull;
    sr_perf_enable_counters();                   /* the HUD toggled on still collects */
    CHECK(sr_perf_enabled, "the HUD toggle turns the counters on under SR_PERF=0");
    CHECK(sr_perf_hud_updates_text(updates, sizeof updates) &&
          !strcmp(updates, "Updates begun 1234  5.456 s"), "elapsed starts before registration and F3");
    s_fake_wall_ns += 2500000000ull;
    sr_perf_enable_counters();                   /* F3 on again, no updates in between */
    CHECK(sr_perf_hud_updates_text(updates, sizeof updates) &&
          !strcmp(updates, "Updates begun 1234  7.956 s"), "host time advances without an update");
    sr_perf_hud_publish_updates(1, UINT32_MAX);
    CHECK(sr_perf_hud_updates_text(updates, sizeof updates) &&
          !strcmp(updates, "Updates begun 4294967295  7.956 s"), "all counter bits, same host time");
    sr_perf_hud_publish_updates(1, 0u);
    CHECK(sr_perf_hud_updates_text(updates, sizeof updates) &&
          !strcmp(updates, "Updates begun 0  7.956 s"), "real wrap does not restart host time");
    sr_perf_hud_publish_updates(1, (uint64_t)UINT32_MAX + 1u);   /* the guest's wider count */
    CHECK(sr_perf_hud_updates_text(updates, sizeof updates) &&
          !strcmp(updates, "Updates begun 4294967296  7.956 s"), "a count past 32 bits keeps every bit");
    s_fake_wall_ns = 9999999999ull;
    CHECK(!sr_perf_hud_updates_text(updates, sizeof updates), "clock before run start cannot underflow");
    s_fake_wall_ns = 19000000000ull;
    sr_perf_hud_publish_updates(0, 0u);
    CHECK(!sr_perf_hud_updates_text(updates, sizeof updates), "unregistration hides the last count");
    sr_perf_test_set_clocks(NULL, NULL);

    /* The attribution lines' text is what tools/vblank_ledger.py parses: a late latch inside a
     * syscall carries its sampled thread, PC and NID, and a collapse drops owed episodes. */
    set_env("SR_PERF", "1");
    sr_perf_test_set_report_sink(capture_report_line);
    s_report_count = 0;
    sr_perf_test_reinit();
    sr_perf_test_set_report_sink(NULL);
    CHECK(s_report_count == 1 &&
              strcmp(s_report_lines[0], "PERF enabled: 1 Hz aggregate telemetry + CSV + JSON summary\n") == 0,
          "SR_PERF start-up line: %d lines, [%s]", s_report_count, s_report_count ? s_report_lines[0] : "");
    sr_rt_pc_fn = fake_pc;
    sr_rt_uid_fn = fake_uid;
    sr_rt_phase = SR_RT_PHASE_SYSCALL;
    sr_rt_nid = 0x12345678u;
    sr_perf_vblank_latch(50000u, 3u, 0);
    sr_rt_phase = SR_RT_PHASE_OTHER;
    sr_rt_nid = 0u;
    sr_rt_pc_fn = NULL;
    sr_rt_uid_fn = NULL;
    sr_perf_vblank_collapse(2u, 5u);
    sr_perf_test_set_report_sink(capture_report_line);
    s_report_count = 0;
    sr_perf_phase_report(1);
    sr_perf_test_set_report_sink(NULL);
    CHECK(s_report_count == 5, "the attribution report reached the emitter as %d lines (expected 5)",
          s_report_count);
    CHECK(whole_line(0, "PERF_ATTRIB vblank_late total=2 lost_ms=56 masked_periods=3 ") &&
              whole_line(1, "PERF_ATTRIB vblank_owed owed=6 coalesced=0 delivered=0 dropped=2 "),
          "attribution totals arrive whole: [%s] [%s]", s_report_lines[0], s_report_lines[1]);
    CHECK(s_report_count == 5 && strcmp(s_report_lines[2], "  PERF_ATTRIB_DROP phase=other episodes=2\n") == 0,
          "drop line: [%s]", s_report_lines[2]);
    CHECK(s_report_count == 5 &&
              strcmp(s_report_lines[3], "  PERF_ATTRIB_LATE phase=other n=1 lost_ms=23 max_gap_ms=40 "
                                        "periods=1\n") == 0,
          "late line without samples: [%s]", s_report_lines[3]);
    CHECK(s_report_count == 5 &&
              strcmp(s_report_lines[4], "  PERF_ATTRIB_LATE phase=syscall n=1 lost_ms=33 max_gap_ms=50 "
                                        "periods=2 [uid=0x7 pc=0x08804000 nid]=0x12345678\n") == 0,
          "late line with a sampled syscall: [%s]", s_report_lines[4]);
}

/* The real thread clock: a 30 ms spin on this thread between two new frames is read as at most
 * the wall time it took (a thread cannot run longer than the wall clock), and above zero. A clock
 * read in the wrong unit (TSC cycles as ns) is several times the wall time.
 * Windows counts the thread's own cycles: exact to 1 ms. Linux reads CLOCK_THREAD_CPUTIME_ID from
 * per-CPU scheduler clocks the kernel keeps within a tick or two of the wall clock
 * (kernel/sched/clock.c): a hosted runner read this spin as 32.4 ms over 30.0 ms. 20 ms is two
 * ticks at HZ=100, the coarsest tick. */
#ifdef _WIN32
#define THREAD_CLOCK_SLACK_MS 1.0
#else
#define THREAD_CLOCK_SLACK_MS 20.0
#endif
static void spin_ns(uint64_t ns);

/* Whether this host has a thread clock perf.c must read, decided here and not by the code under
 * test: POSIX has CLOCK_THREAD_CPUTIME_ID; Windows converts thread cycles at the TSC rate, which
 * holds only for an invariant TSC (CPUID 0x80000007, EDX bit 8), which a VM may not offer. */
#if (defined(_WIN32) || defined(_WIN64)) && (defined(__x86_64__) || defined(__i386__)) && \
    defined(__GNUC__)
#include <cpuid.h>
static int host_has_thread_clock(void) {
    unsigned eax = 0, ebx = 0, ecx = 0, edx = 0;
    return __get_cpuid(0x80000007u, &eax, &ebx, &ecx, &edx) && (edx & (1u << 8));
}
#elif defined(_WIN32) || defined(_WIN64)
static int host_has_thread_clock(void) { return 0; }
#elif defined(CLOCK_THREAD_CPUTIME_ID)
static int host_has_thread_clock(void) { return 1; }
#else
static int host_has_thread_clock(void) { return 0; }
#endif

static void test_thread_clock(void) {
    sr_perf_test_reinit();
    spin_ns(600000000u);                         /* the Windows TSC rate needs half a second */
    sr_perf_present_done(0, 1);
    sr_perf_present_frame(0x04000000u, 0x44000u, 200u);
    uint64_t t0 = sr_exec_now_ns();
    spin_ns(30000000u);
    sr_perf_present_done(0, 1);
    sr_perf_test_set_report_sink(capture_report_line);
    s_report_count = 0;
    sr_perf_present_frame(0x04044000u, 0x44000u, 202u);
    sr_perf_test_set_report_sink(NULL);
    double wall_ms = (double)(sr_exec_now_ns() - t0) / 1000000.0;
    CHECK(s_report_count == 0, "the thread clock was turned off: %s", s_report_count ? s_report_lines[0] : "");
    sr_perf_test_force_report();
    double frames = csv_last("frame_work_frames");
    double work = csv_last("frame_work_ms");
    if (frames == 0.0 && !host_has_thread_clock()) {
        printf("profiler selftest: SKIP thread clock (no precise thread CPU clock on this host; frame "
               "work not measured)\n");
        return;
    }
    /* A host with a thread clock that measured no frame work is a failure, not a skip. */
    printf("profiler selftest: the thread clock read a 30 ms spin (%.3f ms of wall) as %.3f ms\n", wall_ms,
           work);
    CHECK(frames == 1.0 && work > 0.0 && work <= wall_ms + THREAD_CLOCK_SLACK_MS,
          "a 30 ms spin read as %.3f ms of thread CPU over %.3f ms of wall (frames %.0f, slack %.0f ms)",
          work, wall_ms, frames, THREAD_CLOCK_SLACK_MS);
}

/* Execution share (perf.h): always on, so it is driven here with SR_PERF unset. */
static void spin_ns(uint64_t ns) {
    uint64_t until = sr_exec_now_ns() + ns;
    while (sr_exec_now_ns() < until) {
    }
}

static unsigned long long json_u64(const char *json, const char *key) {
    char needle[64];
    snprintf(needle, sizeof needle, "\"%s\": ", key);
    const char *at = strstr(json, needle);
    return at ? strtoull(at + strlen(needle), NULL, 10) : ~0ull;
}

static void test_exec_share(void) {
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !tmp[0]) tmp = getenv("TEMP");
    if (!tmp || !tmp[0]) tmp = "/tmp";
    char path[512];
    snprintf(path, sizeof path, "%s/nk_exec_share_selftest_%ld.json", tmp, (long)sr_exec_now_ns());
#ifdef _WIN32
    _putenv_s("SR_EXEC_SHARE_JSON", path);
#else
    setenv("SR_EXEC_SHARE_JSON", path, 1);
#endif
    /* Each tier switch is bracketed by readings of the clock the tiers are timed with
     * (sr_exec_now_ns), so the bounds below hold however long the host deschedules this thread
     * inside a span: a preempted spin is longer in both the tier time and the brackets. */
    uint64_t run_begin = sr_exec_now_ns();
    sr_exec_slice_begin(SR_EXEC_TIER_NONE);
    int outer = sr_exec_enter(SR_EXEC_TIER_AOT);
    CHECK(outer == SR_EXEC_TIER_NONE && sr_exec_tier == SR_EXEC_TIER_AOT, "enter AOT from none");
    int same = sr_exec_enter(SR_EXEC_TIER_AOT);   /* AOT to AOT: no switch */
    sr_exec_leave(same);
    CHECK(sr_exec_tier == SR_EXEC_TIER_AOT, "an AOT-to-AOT dispatch keeps the AOT tier");
    spin_ns(2000000u);
    uint64_t idle_started = sr_exec_now_ns();
    spin_ns(20000000u);
    uint64_t idle_seen = sr_exec_now_ns();        /* sr_exec_idle reads its end after this */
    sr_exec_idle(idle_started);                   /* 20 ms of host wait: not guest work */

    sr_perf_interp_set_reason(SR_PERF_INTERP_STALE_BLOCK);
    CHECK(strcmp(sr_exec_entry_reason(), "stale_block") == 0, "reason of the next entry: %s",
          sr_exec_entry_reason());
    uint64_t floor_0 = sr_exec_now_ns();
    int from_aot = sr_exec_enter(SR_EXEC_TIER_INTERP);
    uint64_t floor_1 = sr_exec_now_ns();
    unsigned outer_run = sr_exec_interp_entry(0x00001000u);
    CHECK(strcmp(sr_exec_entry_reason(), "dispatch_miss") == 0, "an entry uses its reason up: %s",
          sr_exec_entry_reason());
    sr_exec_interp_instructions += 5u;
    spin_ns(1000000u);
    uint64_t floor_2 = sr_exec_now_ns();
    int nested = sr_exec_enter(SR_EXEC_TIER_AOT);   /* a linked call from the floor */
    uint64_t floor_3 = sr_exec_now_ns();
    spin_ns(10000000u);
    uint64_t floor_4 = sr_exec_now_ns();
    sr_exec_leave(nested);
    uint64_t floor_5 = sr_exec_now_ns();
    CHECK(sr_exec_tier == SR_EXEC_TIER_INTERP, "leaving a nested AOT call restores the floor");
    sr_exec_interp_exit(1, 0, outer_run);
    uint64_t floor_6 = sr_exec_now_ns();
    sr_exec_leave(from_aot);
    uint64_t floor_7 = sr_exec_now_ns();
    CHECK(sr_exec_tier == SR_EXEC_TIER_AOT, "leaving the floor restores AOT");

    uint64_t misses_begin = sr_exec_now_ns();
    for (unsigned i = 0; i < 2u; i++) {           /* two dispatch misses, one target twice */
        int prev = sr_exec_enter(SR_EXEC_TIER_INTERP);
        unsigned miss_run = sr_exec_interp_entry(i ? 0x00002000u : 0x00001000u);
        if (i) {
            /* #2809: 0x2000 interprets 3, a run nested in it (0x1000) 1, then 0x2000 4 more. In
             * between, the thread is switched out while another thread interprets 100. */
            sr_exec_interp_instructions += 3u;
            unsigned nested_run = sr_exec_interp_entry(0x00001000u);
            sr_exec_interp_instructions += 1u;
            sr_exec_interp_exit(1, 1, nested_run);
            int suspended = sr_exec_slice_end();
            sr_exec_slice_begin(SR_EXEC_TIER_NONE);
            int other = sr_exec_enter(SR_EXEC_TIER_INTERP);
            unsigned other_run = sr_exec_interp_entry(0x00003000u);
            sr_exec_interp_instructions += 100u;
            sr_exec_interp_exit(1, 1, other_run);
            sr_exec_leave(other);
            /* It leaves guest code by a discarded frame, so no exit ends its second run of 2. What
             * is interpreted after that (50) counts to the total only. */
            (void)sr_exec_enter(SR_EXEC_TIER_INTERP);
            (void)sr_exec_interp_entry(0x00003000u);
            sr_exec_interp_instructions += 2u;
            sr_exec_tier_switch(SR_EXEC_TIER_NONE);
            sr_exec_interp_instructions += 50u;
            (void)sr_exec_slice_end();
            sr_exec_slice_begin(suspended);
            CHECK(sr_exec_tier == SR_EXEC_TIER_INTERP, "a resumed thread is back in the floor");
            sr_exec_interp_instructions += 4u;
        }
        sr_exec_interp_exit(1, 1, miss_run);
        sr_exec_leave(prev);
    }
    uint64_t misses_end = sr_exec_now_ns();
    sr_exec_leave(outer);
    uint64_t run_end = sr_exec_now_ns();
    /* The floor ran from a point in [floor_0, floor_1] to one in [floor_2, floor_3], and from
     * one in [floor_4, floor_5] to one in [floor_6, floor_7]; the misses ran inside their
     * bracket. The nested call's 10 ms spin, between floor_3 and floor_4, is in neither bound. */
    uint64_t interp_most = (floor_3 - floor_0) + (floor_7 - floor_4) + (misses_end - misses_begin);
    uint64_t interp_least = (floor_2 - floor_1) + (floor_6 - floor_5);
    uint64_t aot_most = (run_end - run_begin) - (idle_seen - idle_started) - interp_least;
    int saved = sr_exec_slice_end();
    CHECK(saved == SR_EXEC_TIER_NONE, "slice ends with the tier it began with");

    sr_exec_share_report();                       /* not armed: writes nothing */
    FILE *probe = fopen(path, "r");
    CHECK(probe == NULL, "an unarmed report writes no file");
    if (probe) fclose(probe);
    sr_exec_share_arm();
    sr_exec_share_report();
    char json[2048] = {0};
    FILE *in = fopen(path, "r");
    CHECK(in != NULL, "SR_EXEC_SHARE_JSON file written");
    if (!in) return;
    size_t got = fread(json, 1, sizeof json - 1u, in);
    fclose(in);
    remove(path);
    json[got] = '\0';
    CHECK(strstr(json, "\"schema\": \"nakagawa-exec-share-v1\"") != NULL, "schema: %s", json);
    CHECK(json_u64(json, "interp_entries") == 6u, "interp_entries: %s", json);
    CHECK(json_u64(json, "stale_block") == 1u && json_u64(json, "dispatch_miss") == 5u,
          "entries by reason: %s", json);
    CHECK(json_u64(json, "aot_handoff") == 1u && json_u64(json, "call_return") == 4u &&
          json_u64(json, "other") == 0u, "exits: %s", json);
    CHECK(json_u64(json, "interp_entry_points") == 3u, "distinct entry points: %s", json);
    CHECK(json_u64(json, "miss_targets") == 3u, "distinct miss targets: %s", json);
    CHECK(json_u64(json, "interp_instructions") == 165u, "interp instructions: %s", json);
    /* #2809: most interpreted instructions first, each counted to the run that executed it. */
    CHECK(strstr(json, "\"ranked_entries\": [\n"
                       "    {\"pc\": \"0x00003000\", \"instructions\": 102, \"entries\": 2, \"miss\": true},\n"
                       "    {\"pc\": \"0x00002000\", \"instructions\": 7, \"entries\": 1, \"miss\": true},\n"
                       "    {\"pc\": \"0x00001000\", \"instructions\": 6, \"entries\": 3, \"miss\": true}\n"
                       "  ]\n}\n") != NULL, "entries ranked by interpreted instructions: %s", json);
    unsigned long long aot_ns = json_u64(json, "aot_ns");
    unsigned long long interp_ns = json_u64(json, "interp_ns");
    unsigned long long idle_ns = json_u64(json, "idle_ns");
    /* Spins: AOT 2 ms + a 10 ms nested call, the floor 1 ms, idle 20 ms. The lower bounds are
     * the spins; the upper bounds are the brackets above, which leave out the nested call (for
     * the floor) and the idle wait (for AOT), so a busy host cannot fail them. */
    CHECK(interp_ns >= 1000000u && interp_ns >= interp_least && interp_ns <= interp_most,
          "floor time excludes its nested AOT call: interp_ns=%llu (bracketed %llu..%llu)", interp_ns,
          (unsigned long long)interp_least, (unsigned long long)interp_most);
    CHECK(aot_ns >= 12000000u && aot_ns <= aot_most,
          "AOT time includes the nested call and excludes the idle wait: aot_ns=%llu (at most %llu)",
          aot_ns, (unsigned long long)aot_most);
    CHECK(idle_ns >= 20000000u && idle_ns >= idle_seen - idle_started, "idle_ns=%llu", idle_ns);
    const char *share = strstr(json, "\"interp_time_share\": ");
    double value = share ? strtod(share + strlen("\"interp_time_share\": "), NULL) : -1.0;
    double expected_share = (double)interp_ns / (double)(interp_ns + aot_ns);
    CHECK(value > 0.0 && value - expected_share < 1e-5 && expected_share - value < 1e-5,
          "interp_time_share=%f (interp_ns over guest time: %f)", value, expected_share);
}

/* End-of-process reports (sr_at_process_end): sr_perf_shutdown() runs each registered report
 * once, in registration order, and a second shutdown (an ordinary exit after an _Exit-path
 * call, say) must not run them again. */
static int s_end_log[8];
static int s_end_count;
static void end_report_first(void) { if (s_end_count < 8) s_end_log[s_end_count++] = 1; }
static void end_report_second(void) { if (s_end_count < 8) s_end_log[s_end_count++] = 2; }

static void test_process_end_reports(void) {
    s_end_count = 0;
    sr_at_process_end(end_report_first);
    sr_at_process_end(end_report_second);
    CHECK(s_end_count == 0, "a report ran at registration (%d runs)", s_end_count);
    sr_perf_shutdown();
    CHECK(s_end_count == 2 && s_end_log[0] == 1 && s_end_log[1] == 2,
          "first shutdown ran %d reports, order %d,%d (expected 2 in registration order 1,2)",
          s_end_count, s_end_log[0], s_end_log[1]);
    sr_perf_shutdown();
    CHECK(s_end_count == 2, "second shutdown re-ran reports (%d runs in total, expected 2)",
          s_end_count);
}

/* Does the line that ends at `nl` (its '\n') end with `suffix`? A text-mode stream may write '\r'. */
static int line_ends_with(const char *start, const char *nl, const char *suffix) {
    if (!start || !nl) return 0;
    if (nl > start && nl[-1] == '\r') nl--;
    size_t n = strlen(suffix);
    return (size_t)(nl - start) >= n && strncmp(nl - n, suffix, n) == 0;
}

/* The number of comma-separated fields on the line from `start` to `nl` (its '\n'). */
static int line_fields(const char *start, const char *nl) {
    if (!start || !nl) return 0;
    int n = 1;
    for (const char *c = start; c < nl; c++) n += *c == ',';
    return n;
}

/* The SR_PERF_FRAMES header as it is with SR_GPU_TIMESTAMPS off: the same 25 columns as before the
 * switch existed. */
static const char k_frames_header_off[] =
    "vcount,vblanks,work_ms,wall_ms,guest_ms,aot_ms,interp_ms,ge_cpu_ms,ge_cpu_calls,ge_wait_ms,ge_waits,"
    "readback_waits,vk_submit_ms,vk_wait_ms,vk_readback_ms,vk_pipeline_ms,vk_pipeline_creations,"
    "texture_decode_ms,texture_decodes,storage_ms,atrac_ms,h264_ms,audio_mix_ms,present_ms,"
    "sched_switches";

/* SR_PERF_FRAMES: one row per new frame with what that frame cost. A re-present adds no row, the
 * first new frame has nothing to measure from, and GE CPU time lands in the frame it ran in. Run
 * with SR_GPU_TIMESTAMPS unset and set to 0: either way the file has no gpu_* columns. */
static void per_frame_rows_case(const char *timestamps) {
    const uint32_t a = 0x04000000u, b = 0x04044000u;
    char path[600];
    snprintf(path, sizeof path, "%.*s.frames.csv", (int)(strlen(s_csv_path) - 4u), s_csv_path);
    set_env("SR_GPU_TIMESTAMPS", timestamps);
    set_env("SR_PERF_FRAMES", path);
    s_fake_wall_ns = 30000000000ull;
    s_fake_cpu_ns = 3000000000ull;
    sr_perf_test_set_clocks(fake_wall, fake_cpu);
    sr_perf_test_reinit();
    flip(a, 200u, 0.0);                          /* the first new frame: no row */
    flip(b, 201u, 10.0);
    uint64_t ge_started = s_fake_wall_ns;
    s_fake_wall_ns += 4000000u;                  /* 4 ms of GE work in the next frame */
    sr_perf_ge_cpu(ge_started);
    flip(a, 203u, 20.0);
    flip(a, 204u, 1.0);                          /* a re-present: no row; its work joins the next frame */
    flip(b, 205u, 5.0);
    sr_perf_test_set_clocks(NULL, NULL);
    set_env("SR_PERF_FRAMES", NULL);
    set_env("SR_GPU_TIMESTAMPS", NULL);
    sr_perf_test_reinit();                       /* closes the file */
    static char text[4096];
    const char *ts = timestamps ? timestamps : "unset";
    CHECK(read_file(path, text, sizeof text) > 0, "SR_PERF_FRAMES wrote %s", path);
    const char *rows = strchr(text, '\n');
    const size_t header_len = rows ? (size_t)(rows - text) - (rows > text && rows[-1] == '\r') : 0u;
    CHECK(header_len == strlen(k_frames_header_off) &&
              strncmp(text, k_frames_header_off, header_len) == 0,
          "SR_GPU_TIMESTAMPS %s: the per-frame header is the 25 columns it had before the switch: %.500s",
          ts, text);
    int count = 0;
    for (const char *r = rows; r && r[1]; r = strchr(r + 1, '\n')) count++;
    CHECK(count == 3, "per-frame rows: %d (expected 3)\n%s", count, text);
    CHECK(rows && strncmp(rows + 1, "201,1,10.000,11.000,0.000,0.000,0.000,0.000,0,", 46) == 0,
          "first row: %.80s", rows ? rows + 1 : "");
    const char *second = rows ? strchr(rows + 1, '\n') : NULL;
    CHECK(second && strncmp(second + 1, "203,2,20.000,25.000,0.000,0.000,0.000,4.000,1,", 46) == 0,
          "second row (4 ms of GE CPU): %.80s", second ? second + 1 : "");
    const char *third = second ? strchr(second + 1, '\n') : NULL;
    CHECK(third && strncmp(third + 1, "205,2,6.000,8.000,", 18) == 0,
          "third row (across the re-present): %.80s", third ? third + 1 : "");
    /* No gpu_* fields either: every row has the header's 25. */
    const char *end = third ? strchr(third + 1, '\n') : NULL;
    const int f1 = rows && second ? line_fields(rows + 1, second) : 0;
    const int f2 = second && third ? line_fields(second + 1, third) : 0;
    const int f3 = third && end ? line_fields(third + 1, end) : 0;
    CHECK(f1 == 25 && f2 == 25 && f3 == 25,
          "SR_GPU_TIMESTAMPS %s: rows have %d, %d and %d fields (want 25 each)", ts, f1, f2, f3);
    remove(path);
}

static void test_per_frame_rows(void) {
    per_frame_rows_case(NULL);
    per_frame_rows_case("0");
}

/* SR_GPU_TIMESTAMPS=1 before the GPU has timestamp queries (sr_perf_gpu_timestamps_on not called):
 * the header has the seven gpu_* columns and every row has them empty, not zero. */
static void test_per_frame_gpu_columns_no_queries(void) {
    const uint32_t a = 0x04000000u, b = 0x04044000u;
    char path[600];
    snprintf(path, sizeof path, "%.*s.gpuq.csv", (int)(strlen(s_csv_path) - 4u), s_csv_path);
    set_env("SR_GPU_TIMESTAMPS", "1");
    set_env("SR_PERF_FRAMES", path);
    s_fake_wall_ns = 35000000000ull;
    s_fake_cpu_ns = 3500000000ull;
    sr_perf_test_set_clocks(fake_wall, fake_cpu);
    sr_perf_test_reinit();
    flip(a, 250u, 0.0);
    flip(b, 251u, 10.0);
    sr_perf_test_set_clocks(NULL, NULL);
    set_env("SR_PERF_FRAMES", NULL);
    set_env("SR_GPU_TIMESTAMPS", NULL);
    sr_perf_test_reinit();
    static char text[4096];
    CHECK(read_file(path, text, sizeof text) > 0, "SR_PERF_FRAMES wrote %s", path);
    const char *header_end = strchr(text, '\n');
    const char *row_end = header_end ? strchr(header_end + 1, '\n') : NULL;
    CHECK(line_fields(text, header_end) == 32 &&
              line_ends_with(text, header_end, ",sched_switches,gpu_ms,gpu_render_ms,gpu_snapshot_ms,"
                                               "gpu_upload_ms,gpu_readback_ms,gpu_other_ms,gpu_present_ms"),
          "switch set, no queries: header has the gpu_* columns: %.500s", text);
    CHECK(line_fields(header_end + 1, row_end) == 32 && line_ends_with(header_end, row_end, ",,,,,,,"),
          "switch set, no queries: the row ends with seven empty gpu_* fields: %.300s",
          header_end ? header_end + 1 : "");
    remove(path);
}

/* SR_GPU_TIMESTAMPS: GPU time credited in a frame lands in that frame's row, by kind, and the kinds
 * add up to gpu_ms. Runs last: the timestamps switch stays on for the process. */
static void test_per_frame_gpu_columns(void) {
    const uint32_t a = 0x04000000u, b = 0x04044000u;
    char path[600];
    snprintf(path, sizeof path, "%.*s.gpu.csv", (int)(strlen(s_csv_path) - 4u), s_csv_path);
    set_env("SR_GPU_TIMESTAMPS", "1");
    set_env("SR_PERF_FRAMES", path);
    s_fake_wall_ns = 40000000000ull;
    s_fake_cpu_ns = 4000000000ull;
    sr_perf_test_set_clocks(fake_wall, fake_cpu);
    sr_perf_test_reinit();
    sr_perf_gpu_timestamps_on();
    flip(a, 300u, 0.0);                          /* the first new frame: no row */
    sr_perf_gpu_time(SR_PERF_GE_RENDER_BATCH, 3000000u);
    sr_perf_gpu_time(SR_PERF_GE_SNAPSHOT_COPY, 1000000u);
    sr_perf_gpu_time(SR_PERF_GE_TEXTURE_UPLOAD, 250000u);
    sr_perf_gpu_time(SR_PERF_GE_TARGET_UPLOAD, 250000u);
    sr_perf_gpu_time(SR_PERF_GE_DEPTH_READBACK, 125000u);
    sr_perf_gpu_time(SR_PERF_GE_MIXED_DRAIN, 125000u);
    sr_perf_gpu_present_time(500000u);
    flip(b, 301u, 10.0);
    flip(a, 302u, 10.0);                         /* no GPU time in this one */
    sr_perf_test_set_clocks(NULL, NULL);
    set_env("SR_PERF_FRAMES", NULL);
    set_env("SR_GPU_TIMESTAMPS", NULL);
    sr_perf_test_reinit();                       /* closes the file */
    static char text[4096];
    CHECK(read_file(path, text, sizeof text) > 0, "SR_PERF_FRAMES wrote %s", path);
    const char *header_end = strchr(text, '\n');
    CHECK(line_ends_with(text, header_end, ",sched_switches,gpu_ms,gpu_render_ms,gpu_snapshot_ms,"
                                           "gpu_upload_ms,gpu_readback_ms,gpu_other_ms,gpu_present_ms"),
          "per-frame header ends with the gpu_* columns: %.400s", text);
    const char *first = header_end;
    const char *second = first ? strchr(first + 1, '\n') : NULL;
    const char *third = second ? strchr(second + 1, '\n') : NULL;
    CHECK(line_ends_with(first, second, ",4.750,3.000,1.000,0.500,0.125,0.125,0.500"),
          "first row carries its GPU time by kind: %.200s", first ? first + 1 : "");
    CHECK(line_ends_with(second, third, ",0.000,0.000,0.000,0.000,0.000,0.000,0.000"),
          "second row has no GPU time: %.200s", second ? second + 1 : "");
    remove(path);
}

/* ---- SR_TRACE_PC window over the production trace hooks ----
 * recomp.c's sr_begin_impl/sr_end_impl write the full trace unless an armed window gates
 * them. When SR_TRACE_LIMIT is spent the window must complete, not disarm: a disarmed gate
 * handed every later instruction back to the full trace, which grew without bound into the
 * 50M-step abort. Each record must also be on disk as soon as it is written, because a host
 * fault ends the process without flushing stdio buffers. */
static size_t count_text(const char *text, const char *needle) {
    size_t count = 0u;
    for (const char *at = strstr(text, needle); at; at = strstr(at + 1, needle)) count++;
    return count;
}

static void trace_window_step(CpuState *cpu, uint32_t pc, uint32_t value) {
    sr_begin_impl(cpu, pc, 0x24020000u | (value & 0xffffu)); /* addiu v0, zero, value */
    cpu->r[2] = value;
    sr_end_impl(cpu, 0u, 0);
}

static void test_trace_window_limit_completes_the_window(const char *tmp) {
    static CpuState cpu;
    static char text[65536];
    char trace_path[600], window_path[600];
    snprintf(trace_path, sizeof trace_path, "%s/nk_profiler_selftest_trace.txt", tmp);
    snprintf(window_path, sizeof window_path, "%s/nk_profiler_selftest_trace_window.txt", tmp);
    set_env("SR_TRACE_PC", "0x08804000:0x08804010");
    set_env("SR_TRACE", window_path);
    set_env("SR_TRACE_LIMIT", "2");
    set_env("SR_TRACE_V", NULL);
    set_env("SR_TRACE_F", "2");
    memset(&cpu, 0, sizeof cpu);
    CHECK(sr_trace_open(trace_path, "selftest", 0x08804000u) == 0, "trace window: trace opens");
    sr_trace_window_configure();
    CHECK(sr_trace_window_armed() == 1, "trace window: SR_TRACE_PC arms the window");

    trace_window_step(&cpu, 0x08803ffcu, 1u); /* below the window: no record */
    trace_window_step(&cpu, 0x08804000u, 2u);
    read_file(window_path, text, sizeof text);
    CHECK(count_text(text, " pc=0x08804000") == 1u && count_text(text, " abs f2=") == 1u,
          "trace window: the first record is on disk before the next instruction: %.300s", text);

    trace_window_step(&cpu, 0x08804004u, 3u); /* the second record spends the limit */
    for (uint32_t i = 0u; i < 8u; ++i) trace_window_step(&cpu, 0x08804008u, 4u + i);
    trace_window_step(&cpu, 0x08800000u, 99u);
    CHECK(sr_trace_window_armed() == 1 && sr_trace_window_begin_instruction(0x08804008u) == 0,
          "trace window: a spent limit keeps the gate armed and admits no instruction");
    read_file(window_path, text, sizeof text);
    CHECK(count_text(text, " pc=0x") == 2u && strstr(text, "# window complete records=2") != NULL,
          "trace window: exactly the two records the limit allows: %.400s", text);
    sr_trace_close();
    read_file(trace_path, text, sizeof text);
    CHECK(count_text(text, " pc=0x") == 0u,
          "trace window: no instruction reaches the full trace after the window completes: %.400s",
          text);
    set_env("SR_TRACE_PC", NULL);
    set_env("SR_TRACE", NULL);
    set_env("SR_TRACE_LIMIT", NULL);
    set_env("SR_TRACE_F", NULL);
    remove(trace_path);
    /* The window stream stays open for the rest of the process by design, so its fixed-name
     * file is overwritten by the next run rather than removed here. */
}

static void test_route_benchmark_windows(void) {
    const uint8_t digest[32] = {0x12u};
    char json_path[600], summary[16384];
    snprintf(json_path, sizeof json_path, "%.*s.json", (int)(strlen(s_csv_path) - 4u), s_csv_path);
    set_env("SR_PERF", NULL);
    set_env("SR_PERF_JSON", json_path);
    set_env("SR_PERF_WINDOWS", "2-5,7-9");
    set_env("SR_PERF_RUN_ID", "fixture-1");
    set_env("SR_PERF_AB", "ge.vertex_cache");
    set_env("SR_GE_VERTEX_CACHE_DISABLE", NULL);
    sr_perf_test_set_report_sink(capture_report_line);
    s_report_count = 0;
    sr_perf_test_set_clocks(fake_wall, fake_cpu);
    s_fake_wall_ns = 1000000u;
    sr_perf_test_reinit();
    CHECK(sr_perf_windows_enabled && !sr_perf_window_skips_vertex_cache(), "route plan is armed");
    sr_perf_window_route_loaded(digest, 9u);
    sr_perf_window_step(1u, 7u, 19000u, 11ul, 1, 0u);
    sr_perf_window_step(2u, 8u, 20000u, 11ul, 1, 0u);
    CHECK(sr_perf_window_skips_vertex_cache(), "reference arm bypasses the cache");
    sr_perf_window_note_ge_draw();
    sr_perf_window_note_ge_draw();
    sr_perf_storage_read(SR_PERF_STORAGE_ISO, 4096u, s_fake_wall_ns - 700u, 1);
    sr_perf_window_note_umd_us(100u, 1000u);
    s_fake_wall_ns += 2000000u;
    sr_perf_window_step(5u, 9u, 23000u, 11ul, 1, 0u);
    CHECK(!sr_perf_window_skips_vertex_cache(), "cache returns between windows");

    s_fake_wall_ns += 1000000u;
    sr_perf_window_step(7u, 10u, 24000u, 11ul, 1, 0u);
    CHECK(!sr_perf_window_skips_vertex_cache(), "optimized arm allows the cache");
    sr_perf_window_note_ge_draw();
    sr_perf_window_note_ge_draw();
    s_fake_wall_ns += 1000000u;
    sr_perf_window_step(9u, 11u, 25000u, 12ul, 1, 0u);
    sr_perf_window_route_done();
    CHECK(s_report_count == 8 && whole_line(0, "PERF_BENCH_BEGIN "), "benchmark emits eight complete records");
    CHECK(whole_line(1, "PERF_LOAD id=1 edge=begin step=2 ") &&
          strstr(s_report_lines[1], "iso_reads=0 iso_bytes=0 iso_ns=0") != NULL,
          "load start snapshots the counters");
    CHECK(whole_line(2, "PERF_LOAD id=1 edge=end step=5 wall_ns=2000000 ") &&
          strstr(s_report_lines[2], "iso_reads=1 iso_bytes=4096 iso_ns=700") != NULL &&
          strstr(s_report_lines[2], "umd_us=900 present_submits=0") != NULL,
          "end captures storage evidence without depending on a frame");
    CHECK(whole_line(3, "PERF_AB id=1 path=ge.vertex_cache arm=A eligible=2 hits=0"),
          "reference arm reports eligible draws and zero cache hits");
    CHECK(whole_line(6, "PERF_AB id=2 path=ge.vertex_cache arm=B eligible=2 hits=1"),
          "optimized arm counts the cache hit");
    CHECK(whole_line(7, "PERF_BENCH_END run_id=fixture-1 completed=2"),
          "completed route seals both planned arms");
    sr_perf_shutdown();
    CHECK(read_file(json_path, summary, sizeof summary) > 0 &&
          strstr(summary, "\"benchmark\":{\"run_id\":\"fixture-1\",\"origin_ns\":1000000,"
                          "\"planned\":2,\"completed\":2,\"mode\":\"ge.vertex_cache\","
                          "\"runtime_sha256\":\"") != NULL &&
          strstr(summary, "\"valid\":true}") != NULL &&
          strstr(s_report_lines[0], " runtime_sha256=") != NULL &&
          strstr(s_report_lines[0], " route_sha256=12000000") != NULL &&
          strstr(summary, "\"route_sha256\":\"12000000") != NULL,
          "the JSON binds successful arm totals to the run identity");

    s_report_count = 0;
    sr_perf_test_reinit();
    sr_perf_window_route_loaded(digest, 9u);
    sr_perf_window_step(2u, 8u, 20000u, 0ul, 1, 0u);
    sr_perf_window_route_done();
    CHECK(!sr_perf_windows_enabled && !sr_perf_window_skips_vertex_cache() &&
          whole_line(2, "PERF_BENCH_REFUSED reason=incomplete_windows"),
          "unfinished windows cannot be sealed and restore the normal cache");

    s_report_count = 0;
    sr_perf_test_reinit();
    sr_perf_window_route_loaded(digest, 8u);
    CHECK(!sr_perf_windows_enabled && whole_line(0, "PERF_BENCH_REFUSED reason=window_after_final_observable_step"),
          "a window may not use the terminal END ordinal");

    set_env("SR_PERF_WINDOWS", "2-5,5-9");
    s_report_count = 0;
    sr_perf_test_reinit();
    CHECK(!sr_perf_windows_enabled && whole_line(0, "PERF_BENCH_REFUSED reason=invalid_windows"),
          "overlapping windows are refused at initialization");

    set_env("SR_PERF_WINDOWS", NULL);
    set_env("SR_PERF_RUN_ID", NULL);
    set_env("SR_PERF_AB", NULL);
    set_env("SR_PERF_JSON", NULL);
    set_env("SR_PERF", "1");
    sr_perf_test_set_report_sink(NULL);
    sr_perf_test_set_clocks(NULL, NULL);
    sr_perf_test_reinit();
}

/* PERF_PACING (#4815, #4656): the present's parts (acquire, fence waits, queue) with the longest
 * single call of each, and the VBLANK waits that had a VBLANK owed first. Built from stamps on a
 * fake clock so the arithmetic is exact; the next interval starts from zero. */
static void advance_ms(uint64_t whole_ms) { s_fake_wall_ns += whole_ms * 1000000ull; }

static void test_pacing_line(void) {
    s_fake_wall_ns = 20000000000ull;
    s_fake_cpu_ns = 1000000000ull;
    sr_perf_test_set_clocks(fake_wall, fake_cpu);
    sr_perf_test_reinit();
    sr_perf_test_set_report_sink(capture_report_line);
    uint64_t t = sr_perf_now_ns();                 /* the whole present call: 20 ms */
    uint64_t part = sr_perf_now_ns();
    advance_ms(3); sr_perf_present_acquire(part);
    part = sr_perf_now_ns(); advance_ms(5); sr_perf_present_acquire(part);
    part = sr_perf_now_ns(); advance_ms(7); sr_perf_present_wait(part);
    part = sr_perf_now_ns(); advance_ms(2); sr_perf_present_wait(part);
    part = sr_perf_now_ns(); advance_ms(1); sr_perf_present_queue(part);
    part = sr_perf_now_ns(); advance_ms(4); sr_perf_present_queue(part);
    advance_ms(1);                                 /* 22 ms in the parts, 1 ms of its own */
    sr_perf_present_done(t, 1);
    sr_perf_vblank_wait(1u, 0u);                       /* a wait with nothing owed */
    sr_perf_vblank_wait(1u, 1u);                       /* one VBLANK owed first */
    sr_perf_vblank_wait(1u, 3u);                       /* the update overran by whole periods */
    s_report_count = 0;
    sr_perf_test_force_report();
    int at = -1;
    for (int i = 0; i < s_report_count && i < REPORT_LINES; i++)
        if (whole_line(i, "PERF_PACING ")) at = i;
    static const char first[] =
        "PERF_PACING presents=1 present_ms=23.000 max_present_ms=23.000 acquire_ms=8.000 "
        "max_acquire_ms=5.000 fence_ms=9.000 max_fence_ms=7.000 queue_ms=5.000 max_queue_ms=4.000 "
        "vblank_waits=3 owed_waits=2 owed_episodes=4 owed_multi=1 cpu=";
    CHECK(at >= 0 && strncmp(s_report_lines[at], first, sizeof first - 1u) == 0,
          "the PERF_PACING line was [%s]", at >= 0 ? s_report_lines[at] : "missing");
    s_report_count = 0;
    sr_perf_test_force_report();
    at = -1;
    for (int i = 0; i < s_report_count && i < REPORT_LINES; i++)
        if (whole_line(i, "PERF_PACING ")) at = i;
    static const char next[] =
        "PERF_PACING presents=0 present_ms=0.000 max_present_ms=0.000 acquire_ms=0.000 "
        "max_acquire_ms=0.000 fence_ms=0.000 max_fence_ms=0.000 queue_ms=0.000 max_queue_ms=0.000 "
        "vblank_waits=0 owed_waits=0 owed_episodes=0 owed_multi=0 cpu=";
    CHECK(at >= 0 && strncmp(s_report_lines[at], next, sizeof next - 1u) == 0,
          "the next interval's PERF_PACING line started from zero: [%s]",
          at >= 0 ? s_report_lines[at] : "missing");
    sr_perf_test_set_report_sink(NULL);
    sr_perf_test_set_clocks(NULL, NULL);
}

/* PERF_UPDATE_WAITS (#4656): each 60 FPS logic update is counted once, by the first VBLANK wait of
 * its own thread that blocked: nothing came before it, a VBLANK the guest had been handed (a plain
 * overrun), one the wait's own service point delivered (owed), both, or no such wait before the next
 * boundary. The line covers a second, a route window (a match) and the run.
 * MUTANT: test s_delivered_total against the boundary without taking the owed episodes off -- every
 *   owed update counts as both.
 * MUTANT: drop the uid test -- another thread's wait closes the update as on time.
 * MUTANT: leave the update open after its wait -- the second wait of one update counts again. */
static void update_waits_case(uint32_t delivered_in_work, uint32_t owed_at_wait) {
    sr_perf_update_begin(7u);
    if (delivered_in_work) sr_perf_vblank_service(delivered_in_work);
    sr_perf_vblank_wait(9u, 0u);                   /* another thread's wait is not this update's */
    if (owed_at_wait) sr_perf_vblank_service(owed_at_wait);
    sr_perf_vblank_wait(7u, owed_at_wait);
    sr_perf_vblank_service(1u);                    /* the VBLANK that ends the wait */
    sr_perf_vblank_wait(7u, 0u);                   /* a second wait in the same update */
    sr_perf_vblank_service(1u);
}

/* Whether a captured line starts with `want`; a `want` that ends its line is the whole line. */
static int update_waits_line(const char *want) {
    for (int i = 0; i < s_report_count && i < REPORT_LINES; i++)
        if (strncmp(s_report_lines[i], want, strlen(want)) == 0) return 1;
    return 0;
}

static void test_update_waits_line(void) {
    const uint8_t digest[32] = {0x34u};
    set_env("SR_PERF_WINDOWS", "2-5");
    set_env("SR_PERF_RUN_ID", "fixture-4656");
    s_fake_wall_ns = 30000000000ull;
    s_fake_cpu_ns = 1000000000ull;
    sr_perf_test_set_clocks(fake_wall, fake_cpu);
    sr_perf_test_set_report_sink(capture_report_line);
    sr_perf_test_reinit();
    s_report_count = 0;
    sr_perf_test_force_report();
    CHECK(!update_waits_line("PERF_UPDATE_WAITS "), "a run with no update boundary writes no such line");

    sr_perf_window_route_loaded(digest, 9u);
    update_waits_case(0u, 0u);                     /* before the match: in the run's total alone */
    s_fake_wall_ns += 1000000u;
    sr_perf_window_step(2u, 1u, 1000u, 0ul, 1, 0u);
    for (int i = 0; i < 4; i++) update_waits_case(0u, 0u);   /* on time */
    for (int i = 0; i < 3; i++) update_waits_case(1u, 0u);   /* the work crossed a delivered VBLANK */
    update_waits_case(2u, 0u);                     /* ... two of them: one update, one overrun */
    update_waits_case(0u, 1u);                     /* due, and delivered only by the wait */
    update_waits_case(0u, 3u);
    update_waits_case(1u, 1u);                     /* one of each */
    sr_perf_update_begin(7u);                      /* its wait was skipped: the next boundary comes */
    sr_perf_vblank_service(1u);
    sr_perf_update_begin(7u);                      /* still open at the match's end: not counted */
    s_fake_wall_ns += 1000000u;
    s_report_count = 0;
    sr_perf_window_step(5u, 40u, 2000u, 0ul, 1, 0u);
    CHECK(update_waits_line("PERF_UPDATE_WAITS scope=window-1 updates=12 on_time=4 overrun=4 owed=2 "
                            "both=1 no_wait=1 owed_multi=1\n"),
          "the match's line was [%s]", s_report_count > 1 ? s_report_lines[1] : "missing");
    sr_perf_window_route_done();

    s_report_count = 0;
    sr_perf_test_force_report();
    CHECK(update_waits_line("PERF_UPDATE_WAITS scope=second updates=13 on_time=5 overrun=4 owed=2 "
                            "both=1 no_wait=1 owed_multi=1\n"), "the second's line counts every closed update");
    s_report_count = 0;
    sr_perf_test_force_report();
    CHECK(!update_waits_line("PERF_UPDATE_WAITS "), "a second in which no update ended writes no line");
    s_report_count = 0;
    sr_perf_shutdown();
    CHECK(update_waits_line("PERF_UPDATE_WAITS scope=run updates=13 on_time=5 overrun=4 owed=2 "
                            "both=1 no_wait=1 owed_multi=1\n"), "the run's line is the total at its end");

    set_env("SR_PERF_WINDOWS", NULL);
    set_env("SR_PERF_RUN_ID", NULL);
    sr_perf_test_set_report_sink(NULL);
    sr_perf_test_set_clocks(NULL, NULL);
    sr_perf_test_reinit();
}

int main(void) {
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !tmp[0]) tmp = getenv("TEMP");
    if (!tmp || !tmp[0]) tmp = "/tmp";
    snprintf(s_csv_path, sizeof s_csv_path, "%s/nk_profiler_selftest_%ld.csv", tmp,
             (long)sr_exec_now_ns());
    set_env("SR_PERF_CSV", s_csv_path);
    set_env("SR_HUD", NULL);
    test_trace_window_limit_completes_the_window(tmp);
    test_exec_share();
    test_telemetry_lines_are_emitted_whole();
    test_audio_queue_line();
    test_pacing_line();
    test_live_history_ring();
    test_live_rows();
    test_live_history_follows_the_report();
    test_nested_tier_calls_read_no_clock();
    test_guest_symbol_labels();
    test_new_frames_are_distinct_buffers();
    test_new_frames_follow_rendered_content();
    test_new_frames_render_ranges();
    test_frame_intervals_and_work();
    test_thread_clock_guard();
    test_files_only_counters();
    test_route_benchmark_windows();
    test_thread_clock();
    test_per_frame_rows();
    test_per_frame_gpu_columns_no_queries();
    test_per_frame_gpu_columns();
    test_top_transitions_keep_a_late_hot_pc();
    test_summary_path_beside_the_csv();
    test_content_cadence();
    test_shutdown_writes_final_attribution();
    test_update_waits_line();
    sr_perf_shutdown();
    test_process_end_reports();
    {
        char json_path[600];
        snprintf(json_path, sizeof json_path, "%.*s.json", (int)(strlen(s_csv_path) - 4u), s_csv_path);
        remove(json_path);
        remove(s_csv_path);
    }
    sr_profile_test_reset();

    /* Disabled profiling must leave the table untouched and must not insert blocks. */
    const uint32_t disabled_pc = 0x1234u;
    uint32_t saved_debug = g_sr_debug;
    g_sr_debug = 0;
    g_prof_enabled = 1;
    sr_profile_block(disabled_pc);
    CHECK(sr_profile_test_block_count(disabled_pc) == 1,
          "enabled profiler records a block before the disabled checks");
    g_prof_enabled = 0;
    sr_profile_block(disabled_pc);
    CHECK(sr_profile_test_block_count(disabled_pc) == 0,
          "disabled profiler test reader does not inspect the table");
    g_prof_enabled = 1;
    CHECK(sr_profile_test_block_count(disabled_pc) == 1,
          "disabled sr_profile_block does not add a table entry");

    sr_profile_test_reset();
    g_prof_enabled = 1;
    sr_profile_block(disabled_pc);
    set_env("SR_PROFILE", "0");
    sr_profile_init();
    CHECK(g_prof_enabled == 0, "SR_PROFILE=0 disables profiling for the init check");
    CHECK(sr_profile_test_block_count(disabled_pc) == 0,
          "disabled init test reader does not inspect the table");
    g_prof_enabled = 1;
    CHECK(sr_profile_test_block_count(disabled_pc) == 1,
          "disabled sr_profile_init leaves the existing table untouched");
    sr_profile_test_reset();
    set_env("SR_PROFILE", NULL);
    g_sr_debug = saved_debug;
    g_prof_enabled = 1;

    /* HST and other zero-based PSP images can legitimately execute PC zero. It must be a
     * normal key, not the profiler table's empty-slot sentinel. */
    sr_profile_block(0);
    sr_profile_block(0);
    CHECK(sr_profile_test_block_count(0) == 2,
          "PC zero count=%" PRIu64 " (expected 2)", sr_profile_test_block_count(0));
    CHECK(sr_profile_test_lookup_drops() == 0,
          "unexpected lookup drop after PC-zero insert");

    sr_profile_block(4);
    CHECK(sr_profile_test_block_count(4) == 1,
          "ordinary PC count=%" PRIu64 " (expected 1)", sr_profile_test_block_count(4));

    /* The hottest blocks (#314): most entered first, equal counts by address, PC zero a block like
     * any other, the total over every block and not only the ones listed; nothing when off. */
    {
        SrProfBlock top[3];
        uint64_t total = 99u;
        for (int i = 0; i < 5; i++) sr_profile_block(0x08804100u);
        for (int i = 0; i < 2; i++) sr_profile_block(0x08804000u);
        CHECK(sr_profile_top_blocks(top, 3u, &total) == 3u && total == 10u,
              "hot blocks: total %" PRIu64 " (expected 10)", total);
        CHECK(top[0].pc == 0x08804100u && top[0].count == 5u, "hot blocks: the hottest is first");
        CHECK(top[1].pc == 0u && top[1].count == 2u && top[2].pc == 0x08804000u && top[2].count == 2u,
              "hot blocks: equal counts are in address order");
        CHECK(sr_profile_top_blocks(top, 1u, &total) == 1u && top[0].pc == 0x08804100u && total == 10u,
              "hot blocks: a short list holds the hottest and the whole total");
        g_prof_enabled = 0;
        CHECK(sr_profile_top_blocks(top, 3u, &total) == 0u && total == 0u,
              "hot blocks: none with the profiler off");
        g_prof_enabled = 1;
        sr_profile_test_reset();
        for (int i = 0; i < 2; i++) sr_profile_block(0u);
    }

    /* The hash table deliberately bounds a lookup to 64 probes. Multiples of the table size
     * have identical low hash bits, so this fills one probe window deterministically. */
    for (uint32_t i = 1; i < 64; i++) {
        sr_profile_block(i * 131072u);
    }
    CHECK(sr_profile_test_lookup_drops() == 0,
          "lookup dropped before the 64-probe window was full");

    sr_profile_block(64u * 131072u);
    CHECK(sr_profile_test_lookup_drops() == 1,
          "saturated lookup drops=%" PRIu64 " (expected 1)",
          sr_profile_test_lookup_drops());
    CHECK(sr_profile_test_block_count(64u * 131072u) == 0,
          "dropped key unexpectedly appeared in the table");
    CHECK(sr_profile_test_block_count(0) == 2,
          "collision pressure corrupted the PC-zero entry");

    printf("profiler selftest: %d checks, %d failures\n", s_checks, s_failures);
    return s_failures ? 1 : 0;
}
