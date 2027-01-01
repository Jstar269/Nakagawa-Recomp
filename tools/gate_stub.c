// SPDX-License-Identifier: GPL-3.0-or-later
// Headless link stub for the codegen_gate / microtest driver.
//
// The microtest driver (driver.c) and recomp.c reference scheduler, GUI, GE, HLE,
// VFPU, debug, and perf symbols that live in separate translation units. On a
// host without SDL3/Vulkan or Windows headers (e.g. the Linux CI runner compiling
// only the headless runtime subset) those translation units cannot be compiled, so
// this TU provides just enough definitions to satisfy the linker.
//
// NONE of these alter an instruction-under-test result on the microtest path:
//   - The Allegrex integer/FPU test bodies never call HLE, scheduler, GE, GUI,
//     audio, VFPU fallback, or debug-watch functions. They run straight-line C
//     that terminates at the explicit `syscall` (funct 0x0C) in exit_stub().
//   - sr_sched_on stays 0, so the SR_YIELD macro in generated code is a cheap
//     no-op that never calls sr_yield or consults sr_timeslice.
//   - If a supposedly dead stub is ever reached, it returns a safe value
//     (0 / false / no-op) rather than crashing or silently skipping CPU state.
//   - sr_syscall is the only stub reached on the intended exit path: the explicit
//     syscall at the end of exit_stub(). It marks the HLE boundary, flushes the
//     trace and exits the process.
//
// This is NOT a silent workaround: it does not mask or skip any instruction under
// test. It only provides dead symbols so the host executable links headlessly.
//
// The TD-27 stale-block query (sr_stale_block_is_stale, src/rt/stale_code.c)
// is deliberately NOT stubbed here: both dispatch tiers call it, and the
// headless link carries the real detector TU exactly as production does
// (see tools/codegen_gate.py). Gate off it costs one cached branch, so the
// microtest path is unaffected; do not add stub definitions of the sr_stale_*
// symbols here, they would collide with the real TU at link time.

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "perf.h"
#ifdef __cplusplus
#include <atomic>
typedef std::atomic_int_least32_t atomic_int_least32_t;
#else
#include <stdatomic.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

extern uint8_t *g_mem;
#define SR_PHYS(a)  ((a) & 0x1FFFFFFF)
#define SR_HOST(a)  (g_mem + (int32_t)(SR_PHYS(a) - 0x08000000))
static uint32_t mem_r32(uint32_t a) {
    uint32_t v;
    memcpy(&v, SR_HOST(a), 4);
    return v;
}

/* Minimal CpuState forward-declaration sufficient for the dead stubs below.
 * The gate never calls sr_hle_call; this TU is only linked, not executed on
 * the microtest path except for the explicit syscall exit. */
typedef struct CpuState CpuState;

CpuState *s_cpu = NULL;
volatile int g_sr_vram_read_pending = 0;
void sr_ge_vram_read_prepare(uint32_t address, uint32_t bytes) {
    (void)address; (void)bytes;
}
void sr_ge_vram_write_prepare(uint32_t address, uint32_t bytes) {
    (void)address; (void)bytes;
}
void sr_ge_vram_write_commit(uint32_t address, uint32_t bytes) {
    (void)address; (void)bytes;
}

/* --- Scheduler stubs (sched.c / sr_coro.c) --- */
int     sr_sched_on = 0;
atomic_int_least32_t sr_timeslice = 0;
atomic_int_least32_t sr_preempt_due;
void    sr_yield(CpuState *s) { (void)s; }
uint32_t sched_current_uid(void) { return 0u; }
// driver.c's main() hands this to the run recorder (videorec.c, linked for its run-end report),
// so the recorder has a clock here. No scheduler runs, so it reports the paced clock, and a
// requested recording is refused for needing SR_DETERMINISTIC_CLOCK=1.
int      sched_clock_deterministic(void) { return 0; }
/* driver.c's stop check asks whether a parked SAVE holds a stop, at the guest time (#1296). The
 * gate runs no guest thread and no savedata, so guest time stays 0 and nothing holds a stop. */
uint64_t sched_vtime_us(void) { return 0u; }
int      sr_savedata_stop_deferred(uint64_t now_us) { (void)now_us; return 0; }
/* The headless gate has no scheduler, so no thread role is ever captured. Reporting the
 * historical HST UIDs here would hand the gate a role identity it cannot have earned.
 * This file deliberately declares its own symbols instead of including recomp.h, so the
 * marker is restated here; tools/test_title_runtime_config.py asserts the two agree. */
#ifndef SR_ROLE_UID_NONE
#define SR_ROLE_UID_NONE 0xFFFFFFFFu
#endif
uint32_t sched_root_uid(void)     { return SR_ROLE_UID_NONE; }
uint32_t sched_worker_uid(void)   { return SR_ROLE_UID_NONE; }
uint32_t sched_launcher_uid(void) { return SR_ROLE_UID_NONE; }
int      sched_role_uid_captured(uint32_t role_uid) { (void)role_uid; return 0; }
int      sched_uid_is_root(uint32_t uid)     { (void)uid; return 0; }
int      sched_uid_is_worker(uint32_t uid)   { (void)uid; return 0; }
int      sched_uid_is_launcher(uint32_t uid) { (void)uid; return 0; }
int      sched_current_is_worker(void)   { return 0; }
int      sched_current_is_launcher(void) { return 0; }
void    sched_init(CpuState *cpu) { (void)cpu; }
void    sched_preempt_timer_start(void) {}
void    sched_host_thread_end(void) {}
void    sched_preempt_timer_stop(void) {}
void    sched_host_work_stop(void) {}
uint32_t sched_terminate_thread(uint32_t uid) { (void)uid; return 0; }
void    sched_exit_current(int32_t status) { (void)status; }
void    sched_exit_current_delete(int32_t status) { (void)status; }
uint32_t sched_suspend_interrupts(void) { return 1u; }
void    sched_resume_interrupts(uint32_t state) { (void)state; }
int     sched_interrupts_enabled(void) { return 1; }
void    sched_delay_current(uint32_t usec) { (void)usec; }
void    sched_preempt(void) {}
void    sched_block_on(uint32_t obj) { (void)obj; }
void    sched_wait_vblank_start(void) {}
int     sched_wait_vblank(void) { return 0; }
int     sched_block_on_timeout(uint32_t obj, uint32_t usec) { (void)obj; (void)usec; return 0; }
void    sched_wake(uint32_t obj) { (void)obj; }
void    sched_thread_sleep(void) {}
uint32_t sched_thread_wakeup(uint32_t uid) { (void)uid; return 0; }
void    sched_set_priority(uint32_t uid, int priority) { (void)uid; (void)priority; }
int     sched_thread_cancel_wakeup(uint32_t uid) { (void)uid; return 0; }
int     sched_thread_run_status(uint32_t uid, void *out) { (void)uid; (void)out; return 0; }
uint32_t sched_thread_exit_status(uint32_t uid) { (void)uid; return 0u; }
uint32_t sched_start_thread(uint32_t uid, uint32_t arglen, uint32_t argp) { (void)uid; (void)arglen; (void)argp; return 0; }
uint32_t sched_delete_thread(uint32_t uid) { (void)uid; return 0; }
void    sched_set_current_join_target(uint32_t uid) { (void)uid; }
void    sched_clear_current_join_target(void) {}
int     sched_take_current_join_result(uint32_t uid, uint32_t *result_out) { (void)uid; (void)result_out; return 0; }
int     sched_current_priority(void) { return 32; }
int     sched_is_dormant(uint32_t uid) { (void)uid; return 1; }
int     sched_run(uint32_t entry, uint32_t arglen, uint32_t argp) { (void)entry; (void)arglen; (void)argp; return 0; }
/* sceKernelLoadExec restart seam (driver.c --sched loop). The headless gate never runs
 * sched_run, so no guest thread can queue a LoadExec request: take reports "none" and the
 * loop breaks. The remaining entries are reachable only after a request was taken, so they
 * refuse (0 = failure) rather than pretend a replacement program booted. The request
 * pointer is opaque here (SrLoadExecRequest lives in recomp.h, which this TU avoids). */
int     sr_hle_loadexec_take(void *out) { (void)out; return 0; }
void    sr_hle_loadexec_release(void *request) { (void)request; }
void    sr_hle_loadexec_reset_guest_state(void) {}
int     sr_hle_loadexec_boot_module(const char *guest_path, uint32_t *entry_out, uint32_t *gp_out) {
    (void)guest_path; (void)entry_out; (void)gp_out; return 0;
}
void    sr_hle_loadexec_finish(void) {}
int     sched_reset_for_loadexec(void) { return 0; }
void    sched_set_guest_process_gp(uint32_t gp) { (void)gp; }
/* The headless gate runs no scheduler, so the main module's record has no consumer here. */
struct SrMainModuleRecord;
void    sr_main_module_register(const struct SrMainModuleRecord *record) { (void)record; }
int (*sr_sched_stop_requested)(void) = NULL;
struct SrPauseHost;
const struct SrPauseHost *sr_sched_pause_host = NULL;
void sr_audio_pause_enter(void) {}
void sr_audio_pause_leave(void) {}
int sr_audio_pause_script_ready(void) { return 1; }
/* A held window pump stops and restarts the device (#4335); the gate has none. */
int sr_audio_host_hold(void) { return 0; }
void sr_audio_set_rate(double rate) { (void)rate; }
int sr_audio_host_release(void) { return 1; }
/* No network code (hle_network.c), so a paused run has nothing to leave. */
void sr_net_paused_look(void) {}
/* driver.c opens the host audio device before the scheduler starts (#2361); the microtest never
 * enters the scheduler, and this link has no audio backend: no device. */
int sr_audio_init(void) { return -1; }
/* No audio backend: Ace Mode's peak=limit is refused, so driver.c never confirms it. */
int sr_audio_set_true_peak_limiter(int on) { (void)on; return 0; }
int sr_audio_true_peak_stats(uint64_t *pushes_wide, uint64_t *frames_wide, uint64_t *frames_limited,
                             double *min_gain) {
    (void)pushes_wide; (void)frames_wide; (void)frames_limited; (void)min_gain;
    return 0;
}
CpuState *sr_cpu_for_callbacks(void) { return NULL; }
int     sr_vblank_quantum_due(void) { return 0; }
void    sr_hle_advance_time(uint32_t us) { (void)us; }


/* --- Coroutine stubs (sr_coro.c) --- */
typedef struct SrCoro SrCoro;
SrCoro *sr_coro_main(void) { return NULL; }
SrCoro *sr_coro_create(void (*fn)(void *), void *arg, size_t stack_size) { (void)fn; (void)arg; (void)stack_size; return NULL; }
void    sr_coro_switch(SrCoro *to) { (void)to; }
void    sr_coro_destroy(SrCoro *c) { (void)c; }
SrCoro *sr_coro_current(void) { return NULL; }

/* --- HLE stubs (hle.c) --- */
void sr_trace_close(void);
uint32_t sr_syscall(CpuState *s, uint32_t nid) {
    (void)s;
    (void)nid;
    sr_trace_close();

    const char *ppm_path = getenv("SR_PPM_DUMP");
    if (ppm_path) {
        uint32_t fb_addr = 0x09000000;
        FILE *pf = fopen(ppm_path, "wb");
        if (pf) {
            fprintf(pf, "P6\n64 64\n255\n");
            for (int i = 0; i < 64 * 64; i++) {
                uint32_t pixel = mem_r32(fb_addr + i * 4);
                uint8_t r = pixel & 0xFF;
                uint8_t g = (pixel >> 8) & 0xFF;
                uint8_t b = (pixel >> 16) & 0xFF;
                fputc(r, pf);
                fputc(g, pf);
                fputc(b, pf);
            }
            fclose(pf);
            fprintf(stderr, "[driver/gate] Framebuffer PPM dumped to %s\n", ppm_path);
        }
    }

    fflush(stdout);
    fflush(stderr);
    _Exit(0);
}

uint32_t sr_last_nid = 0;
void     sr_hle_register(uint32_t nid, const char *name, void *fn) { (void)nid; (void)name; (void)fn; }
void     sr_hle_init(void) {}
uint32_t sr_hle_resolve_late_import(uint32_t nid) { (void)nid; return 0u; }
uint32_t sr_alloc_uid(void) { return 0u; }
int      sr_hle_register_late_import(uint32_t nid, uint32_t target) { (void)nid; (void)target; return 0; }

/* --- GE stubs (ge.c / gpu_sdl3vk) --- */
uint32_t sr_get_ge_status(void) { return 0u; }
uint32_t ge_run_list(uint32_t addr, int resume) { (void)addr; (void)resume; return 0u; }
uint32_t ge_last_finish_id(void) { return 0u; }
uint32_t ge_framebuffer(void) { return 0u; }
uint32_t g_ge_stall_addr = 0;
/* No GE thread (ge_shared.h): the driver's gates at the end of a run find nothing in flight. */
int g_ge_thread_busy = 0;
void ge_thread_gate_slow(int why) { (void)why; }
typedef struct GeGpuHooks GeGpuHooks;
GeGpuHooks *ge_hooks = NULL;
int ge_loaded = 0;

/* --- GUI stubs (gui.c) --- */
void     gui_init(const char *title) { (void)title; }
int      gui_on(void) { return 0; }
/* The gate opens no window, so gui_init never refuses a display (#4545). */
int      gui_display_refused(void) { return 0; }
/* Nor does it need a window, so none is refused (#5083). */
int      gui_window_refused(void) { return 0; }
void     sr_mods_start(void) {}
/* driver.c's crash report on Windows names lost graphics; the gate has none. */
unsigned gui_graphics_losses(const char **last) { if (last) *last = ""; return 0u; }
void     gui_pump(void) {}
uint32_t gui_buttons(void) { return 0u; }
uint32_t gui_consume_button_pulses(void) { return 0u; }
void     gui_analog(uint8_t *lx, uint8_t *ly) { if (lx) *lx = 128; if (ly) *ly = 128; }
int      gui_stick_dead_zone(void) { return 0; }
int      gui_pad_present(void) { return 0; }
void     gui_ace_vblank(uint32_t vcount) { (void)vcount; }
int      gui_present(uint32_t fbaddr, int fmt, uint32_t stride) { (void)fbaddr; (void)fmt; (void)stride; return 1; }
int      gui_present_again(uint32_t fbaddr, int fmt, uint32_t stride) { (void)fbaddr; (void)fmt; (void)stride; return 0; }
/* The gate never runs a headless acceptance launch. */
int      gui_headless_acceptance_requested(void) { return 0; }
int      gui_headless_acceptance_ready(void) { return 0; }
int      gui_headless_acceptance_complete(void) { return 0; }
uint32_t gui_headless_acceptance_presented_frames(void) { return 0u; }
/* The gate has no window, so no pause presenter: the scheduler refuses a pause request. */
int      gui_pause_presenter(void) { return 0; }
int      gui_pause_busy_reason(void) { return 0; }
void     gui_pause_enter(void) {}
int      gui_pause_frame(void) { return 1; /* SR_PAUSE_FRAME_RESUME (SrPauseFrame, recomp.h) */ }
void     gui_pause_leave(void) {}
/* Nor a menu over a running game (recomp.h). */
int      gui_running_menu_open(int source) { (void)source; return 0; }
void     gui_running_menu_frame(void) {}
/* No network code, so never in a room or an online session (hle_network.c). */
int      sr_net_in_room(void) { return 0; }
int      sr_net_rooms_over(void) { return 1; }
/* No window to quit and no GE capture to finish: nothing stops a scheduler run (driver.c). */
int      gui_stop_requested(void) { return 0; }
int      gui_quit_requested(void) { return 0; }
void     gui_shutdown(void) {}
int      ge_capture_exit_due(void) { return 0; }
void     ge_capture_exit_set_deferred(int deferred) { (void)deferred; }
/* No GPU, so no texture dump to finish where the run ends (ge.c, ge_shared.h). */
void     sr_texdump_exit_finish(void) {}
/* No Memory Stick and no utility dialog, so no install to end with the run (savedata.c). */
void     sr_savedata_install_cancel(void) {}
/* The gate never loads a cheat file (sr_cheats_init lives in gui.c, which it does not link), so
 * no patch waits for the start and the run's end has no hold counts to give; cheats.c says the
 * same with no cheat set. */
bool     sr_cheats_patch_ready(void) { return true; }
void     sr_cheats_run_end(void) {}
/* The gate has no patch drawing: driver.c asks for tess=2..4, the stub keeps the PSP's division (1)
 * and ace_finish reports the feature as never run. */
int      ge_patch_tess_init(int factor) { (void)factor; return 1; }
/* The gate has no software renderer, so no twin allocation for driver.c's refusal report (#2150)
 * to hear about: the registration is kept and never called. */
void     ge_set_twin_refusal_report(void (*report)(void)) { (void)report; }

/* --- Extracted-data preparation stub (hle.c seam; the gate never scans) --- */
int sr_host_data_prepare(void) { return 4; /* SR_DATA_STATE_DISABLED */ }
size_t sr_host_data_entry_count(void) { return 0u; }
/* The launcher's game title (hle.c reads it as UTF-8): the gate opens no window, so it is unset. */
int sr_utf8_env_alloc(const wchar_t *name, char **value_out, int *present_out) {
    (void)name;
    *value_out = NULL;
    *present_out = 0;
    return 1;
}
/* No disc here, so no file patches: files=patch is reported as never run. */
int sr_file_patches_start(int wanted) { (void)wanted; return 0; }

/* --- Perf stubs (perf.c) --- */
void     sr_perf_init(void) {}
int      sr_perf_enabled;
uint64_t sr_perf_now_ns_impl(void) { return 0; }
int      sr_perf_aot_active;
void     sr_perf_aot_begin(uint32_t pc) { (void)pc; }
void     sr_perf_aot_end(void) {}
void     sr_perf_aot_instruction(uint32_t pc, uint32_t opcode) { (void)pc; (void)opcode; }
void     sr_perf_guest_begin(void) {}
void     sr_perf_guest_end(void) {}
void     sr_perf_shutdown(void) {}
/* Execution-share counters (perf.c owns the real ones; only the symbols are needed here). */
int sr_exec_tier;
uint64_t sr_exec_interp_instructions;
uint64_t sr_exec_aot_instructions;
void sr_exec_tier_switch(int tier) { sr_exec_tier = tier; }
const char *sr_exec_entry_reason(void) { return "not-measured"; }
unsigned sr_exec_interp_entry(uint32_t entry_pc) { (void)entry_pc; return 0u; }
void sr_exec_interp_exit(int returned_to_aot, int call_return, unsigned previous_run) {
    (void)returned_to_aot; (void)call_return; (void)previous_run;
}
void sr_exec_slice_begin(int tier) { sr_exec_tier = tier; }
int sr_exec_slice_end(void) { int tier = sr_exec_tier; sr_exec_tier = 0; return tier; }
uint64_t sr_exec_now_ns(void) { return 0; }
void sr_exec_idle(uint64_t started_ns) { (void)started_ns; }
void sr_exec_share_arm(void) {}
void sr_exec_share_report(void) {}
void     sr_perf_interp_set_reason(SrPerfInterpReason reason) { (void)reason; }
void     sr_perf_interp_begin(uint32_t pc) { (void)pc; }
void     sr_perf_interp_instruction(void) {}
void     sr_perf_interp_end(uint32_t pc, int result) { (void)pc; (void)result; }
void     sr_perf_vfpu(uint32_t opcode, uint64_t started_ns, int result) { (void)opcode; (void)started_ns; (void)result; }
void     sr_perf_sched_state(SrPerfSchedState state, uint32_t uid) { (void)state; (void)uid; }
void     sr_perf_sched_switch(uint32_t from_uid, uint32_t to_uid) { (void)from_uid; (void)to_uid; }

/* --- Debug / watch stubs (debug.c) --- */
uint32_t g_sr_debug = 0;
int      g_sr_metadata_watch = 0;
#define SR_MAX_MEM_WATCHES 16
typedef struct {
    uint32_t start;
    uint32_t end;
    uint32_t value;
    const char *label;
    int match_value;
} SrMemWatch;
SrMemWatch g_sr_mem_watches[SR_MAX_MEM_WATCHES];
int      g_sr_mem_watch_count_storage = 0;
atomic_uint_least32_t g_sr_store_armed;
uint32_t g_sr_mem_watch_context_pc = 0;
unsigned g_sr_mem_watch_context_limit = 0;
unsigned g_sr_mem_watch_context_count = 0;
int      g_sr_mem_watch_context_fpr = -1;
uint32_t g_sr_mem_watch_context_fpr_value = 0;
uint32_t g_sr_store_context_pc_storage = 0;
unsigned g_sr_store_context_limit = 0;
unsigned g_sr_store_context_count = 0;
int      g_sr_store_context_mem_gpr = -1;
uint32_t g_sr_store_context_mem_offset = 0;
unsigned g_sr_store_context_mem_words = 0;
int      g_sr_last_writer_enabled_storage = 0;
void     sr_debug_init_watches(void) {}
int      sr_debug_streams_init(void) { return 0; }   /* the gate keeps the C runtime's streams */
int      sr_check_mem_watch(uint32_t addr, uint32_t val, int write, uint32_t pc) {
    (void)addr; (void)val; (void)write; (void)pc;
    return 0;
}
void     sr_last_writer_reset(void) {}
void     sr_note_mem_write(uint32_t addr, uint32_t width, uint32_t value, uint32_t pc) {
    (void)addr; (void)width; (void)value; (void)pc;
}
int      sr_find_last_writer(uint32_t addr, uint32_t width,
                             uint32_t *write_addr, uint32_t *write_width,
                             uint32_t *value, uint32_t *pc) {
    (void)addr; (void)width; (void)write_addr; (void)write_width; (void)value; (void)pc;
    return 0;
}

/* --- VFPU interp stub (vfpu_interp.c) --- */
#define SR_VFPU_OTHER   0
#define SR_VFPU_COMPUTE 1
#define SR_VFPU_STATE   2
int      sr_vfpu_interp(CpuState *s, uint32_t op) { (void)s; (void)op; return SR_VFPU_OTHER; }



/* --- SDL timer stubs (sched.c references) --- */
uint64_t SDL_GetTicksNS(void) { return 0u; }
void     SDL_DelayPrecise(uint64_t ns) { (void)ns; }

/* --- HLE / OSK stubs (dead on microtest path) --- */
/* No SAS mixer here: Ace Mode's sas=sinc is refused, so driver.c never confirms it. */
int      sr_hle_sas_set_band_limited(int on) { (void)on; return 0; }
int      sr_hle_sas_set_wide_mix(int on) { (void)on; return 0; }

#ifdef SR_GATE_BUILD
void sr_raw_syscall(CpuState *s, uint32_t code, uint32_t pc) {
    if (code == 0x210cu) {
        sr_syscall(s, 0u);
        return;
    }
    fprintf(stderr, "Fatal error: unsupported raw MIPS syscall 0x%x in gate build at pc=0x%08x\n", code, pc);
    abort();
}
#endif

/* --- GE / vblank stubs (dead on microtest path) --- */
uint32_t g_frame_prims = 0u;
int      sr_vblank_subintr(uint32_t no, uint32_t *handler, uint32_t *arg) { (void)no; (void)handler; (void)arg; return -1; }
int      sr_vblank_dispatch_registered(void) { return 0; }
void     sr_vblank_tick(void) {}

#ifdef __cplusplus
}
#endif
