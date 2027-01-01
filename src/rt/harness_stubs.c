// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

#ifdef SR_NULL_HOST
#include "recomp.h"
#include <stdio.h>
#include <stdlib.h>

/* No device or acceptance evidence. A requested window is refused. */
void gui_init(const char *title) { (void)title; fputs("WINDOW_UNAVAILABLE: no presenter\n", stderr); }
void gui_shutdown(void) {}
int gui_on(void) { return 0; }
int gui_interactive(void) { return 0; }
int gui_display_refused(void) { return 0; }
int gui_window_refused(void) { return 1; }
int gui_dialog_host(void) { return 0; }
void gui_toast(const char *head, const char *text) {
    fprintf(stderr, "%s %s\n", head ? head : "", text ? text : "");
}
int gui_guest_memory_channel_install(void) { return 0; }
void gui_pump(void) {}
int gui_present(uint32_t addr, int fmt, uint32_t stride) {
    (void)addr; (void)fmt; (void)stride;
    return 0;
}
int gui_present_again(uint32_t addr, int fmt, uint32_t stride) {
    (void)addr; (void)fmt; (void)stride;
    return 0;
}
void gui_ace_vblank(uint32_t vcount) { (void)vcount; }
int gui_quit_requested(void) { return 0; }
int gui_stop_requested(void) { return 0; }
int gui_pad_present(void) { return 0; }
uint32_t gui_buttons(void) { return 0; }
uint32_t gui_consume_button_pulses(void) { return 0; }
uint32_t gui_pad_pulses_take(void) { return 0; }
uint64_t gui_input_poll_ns(void) { return 0; }
int gui_stick_dead_zone(void) { return 0; }
void gui_analog(uint8_t *x, uint8_t *y) { *x = *y = 128; }
int gui_headless_acceptance_requested(void) {
    const char *value = getenv("SR_HEADLESS_ACCEPT_PRESENTED_FRAMES");
    return value && *value;
}
int gui_headless_acceptance_ready(void) { return 0; }
int gui_headless_acceptance_complete(void) { return 0; }
uint32_t gui_headless_acceptance_presented_frames(void) { return 0; }
int gui_pause_presenter(void) { return 0; }
int gui_pause_busy_reason(void) { return SR_PAUSE_REFUSED_NO_PRESENTER; }
void gui_pause_enter(void) {}
SrPauseFrame gui_pause_frame(void) { return SR_PAUSE_FRAME_RESUME; }
void gui_pause_leave(void) {}
int gui_running_menu_open(SrPauseSource source) { (void)source; return 0; }
void gui_running_menu_frame(void) {}

/* The HLE paces a virtual queue when the device reports -1. */
int sr_audio_init(void) { fputs("audio: no host device\n", stderr); return -1; }
int sr_audio_is_active(void) { return 0; }
int  sr_audio_discard_channel(int ch) { (void)ch; return 1; }
int sr_audio_queued(int ch) { (void)ch; return -1; }
int sr_audio_host_pull_frames(void) { return 0; }
int sr_audio_played_dry(int ch) { (void)ch; return 0; }
void sr_audio_push(int ch, const int16_t *lr, int n, int l, int r) {
    (void)ch; (void)lr; (void)n; (void)l; (void)r;
}
void sr_audio_push_wide(int ch, const int16_t *lr, const int32_t *wide, int n, int l, int r) {
    (void)wide; sr_audio_push(ch, lr, n, l, r);
}
void sr_audio_push_silence(int ch, int n) { (void)ch; (void)n; }
int sr_audio_load_silent(void) { return 1; }
int sr_audio_load_pending_sound(int ch) { (void)ch; return 0; }
void sr_audio_replace_silent_queue(int ch, int n, int hold) { (void)ch; (void)n; (void)hold; }
int sr_audio_set_true_peak_limiter(int on) { (void)on; return 0; }
int sr_audio_true_peak_stats(uint64_t *p, uint64_t *f, uint64_t *l, double *gain) {
    (void)p; (void)f; (void)l; (void)gain;
    return 0;
}
void sr_audio_set_rate(double rate) { (void)rate; }
void sr_audio_pause_enter(void) {}
void sr_audio_pause_leave(void) {}
int sr_audio_pause_script_ready(void) { return 1; }
int sr_audio_host_hold(void) { return 0; }
int sr_audio_host_release(void) { return 0; }
void sr_audio_dump_stats(void) {}
void sr_audio_dump_finish(void) {}
void sr_audio_cleanup(void) {}

#else
/*
 * The runtime symbols a module and recomp.c reference, for an isolated run, and the input
 * helpers of the harnesses that make one (see harness_stubs.h). Moved here from
 * src/rt/snapshot_runner.c and src/rt/verify_harness.c, which each carried a copy.
 *
 * A harness links the generated module, recomp.c and the dispatch and interpreter units,
 * but no scheduler, HLE, GE or host platform. These definitions stand in for those units.
 * None of them can change a compared result silently: the scheduler flag starts off
 * (sr_sched_on is 0, so SR_YIELD never calls sr_yield, until a harness turns it on), and
 * the GE and debug hooks are inert because nothing arms them. The calls that leave guest
 * code, sr_yield, sr_syscall and sr_raw_syscall, are each harness's own.
 */

#include "harness_stubs.h"
#include "recomp.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

volatile int g_sr_vram_read_pending;
void sr_ge_vram_read_prepare(uint32_t addr, uint32_t width) { (void)addr; (void)width; }
void sr_ge_vram_write_prepare(uint32_t addr, uint32_t width) { (void)addr; (void)width; }
void sr_ge_vram_write_commit(uint32_t addr, uint32_t width) { (void)addr; (void)width; }
/* A translated data-cache writeback tells the GPU renderer; no harness links one. */
void sr_dcache_line_notify_gpu(uint32_t addr) { (void)addr; }
void sr_dcache_all_notify_gpu(void) {}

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
CpuState *s_cpu = NULL;
int sr_sched_on = 0;
atomic_int_least32_t sr_timeslice;
atomic_int_least32_t sr_preempt_due;

uint32_t sched_current_uid(void) { return 0u; }
void sched_exit_current(int32_t status) { (void)status; }
void sched_exit_current_delete(int32_t status) { (void)status; }
uint32_t sched_start_thread(uint32_t uid, uint32_t arglen, uint32_t argp) { (void)uid; (void)arglen; (void)argp; return 0; }
uint32_t sched_terminate_thread(uint32_t uid) { (void)uid; return 0; }
uint32_t sched_delete_thread(uint32_t uid) { (void)uid; return 0; }
uint32_t sched_thread_wakeup(uint32_t uid) { (void)uid; return 0; }
void sched_set_current_join_target(uint32_t uid) { (void)uid; }
void sched_clear_current_join_target(void) {}
int sched_take_current_join_result(uint32_t uid, uint32_t *result_out) { (void)uid; (void)result_out; return 0; }
uint32_t sr_get_ge_status(void) { return 0u; }
uint32_t sr_hle_resolve_late_import(uint32_t nid) { (void)nid; return 0u; }
void sr_main_module_register(const SrMainModuleRecord *record) { (void)record; }
/* recomp.c reads the SDL clock for diagnostics only; the Makefile builds each harness's
 * copy of recomp.c with SDL_GetTicksNS renamed to this, so no SDL symbol is defined here. */
uint64_t snapshot_runner_ticks_ns(void) { return 0u; }
/* g_sr_last_writer_enabled stays 0, so the guest accessors never call this. */
void sr_note_mem_write(uint32_t addr, uint32_t width, uint32_t val, uint32_t pc) {
    (void)addr; (void)width; (void)val; (void)pc;
}

uint8_t *sr_harness_read_image(const char *path, uint32_t *len_out) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    uint8_t *data = NULL;
    long n = -1;
    if (fseek(f, 0, SEEK_END) == 0) n = ftell(f);
    if (n < 0 || (unsigned long long)n > UINT32_MAX || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    data = (uint8_t *)malloc(n ? (size_t)n : 1u);
    if (data && n && fread(data, 1, (size_t)n, f) != (size_t)n) {
        free(data);
        data = NULL;
    }
    fclose(f);
    *len_out = (uint32_t)n;
    return data;
}

int sr_harness_parse_hex32(const char *text, uint32_t *out) {
    char *end = NULL;
    errno = 0;
    unsigned long long v = strtoull(text, &end, 16);
    if (errno || !end || end == text || *end != '\0' || v > UINT32_MAX) return 0;
    *out = (uint32_t)v;
    return 1;
}
#endif /* SR_NULL_HOST */
