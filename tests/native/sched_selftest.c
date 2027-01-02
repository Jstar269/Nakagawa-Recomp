// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors

/*
 * White-box unit tests for the cooperative scheduler's decision logic and guest-thread
 * lifecycle invariants. Standalone host executable, no game inputs required:
 *
 *   mingw32-make GAME_NAME=hst GAME_ELF=eboot.elf GAME_BASE=0 GAME_ENTRY=0 sched-selftest
 *
 * The harness #includes sched.c so the TCB table, pick_next(), and the rotation cursor
 * are directly inspectable; sr_coro.c is linked normally (its public API is under test).
 *
 * The assertions encode the PSP scheduling MODEL, not the current implementation:
 *   - strict priority: a READY thread never wins while a READY thread with a numerically
 *     lower priority value exists (no anti-starvation override -- hardware has none);
 *   - ready threads of equal priority run first in, first out;
 *   - DORMANT, sleeping, and object/delay-blocked threads are never selected;
 *   - identical scheduler state produces identical decisions;
 *   - a thread entry that RETURNS is terminated through the PSP implicit-return path:
 *     positive exit status is recorded unchanged, signed-negative returns normalize to
 *     ILLEGAL_ARGUMENT, WaitThreadEnd joiners are released, and the TCB becomes DORMANT;
 *   - sr_coro: switching to the current coroutine is a defined no-op, and a coroutine
 *     whose body returns parks by transferring to the main coroutine (no fiber
 *     self-switch, no busy spin);
 *   - role UIDs (root / worker / launcher) are captured dynamically at create time;
 *   - a stack request that does not fit the arena FAILS the create (no silent clamp).
 */

#if !defined(_WIN32) && !defined(_WIN64)
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include <assert.h>
#include <SDL3/SDL.h>
#include <stdlib.h>   /* before the atexit macro below, which only sched.c's own call may meet */
static uint64_t g_test_host_ns;
static uint64_t test_host_ns(void);
static void sched_selftest_delay_precise(uint64_t ns);
static bool sched_selftest_set_priority(SDL_ThreadPriority priority);
static int sched_selftest_atexit(void (*handler)(void));
#define SDL_DelayPrecise sched_selftest_delay_precise
#define SDL_SetCurrentThreadPriority sched_selftest_set_priority
#define SDL_CreateMutex sched_selftest_create_mutex
static SDL_Mutex *sched_selftest_create_mutex(void);
#if defined(__linux__)
#include <errno.h>
#include <sys/resource.h>   /* before the macro below, which renames only sched.c's call */
static int sched_selftest_nice(void);
#define getpriority(which, who) sched_selftest_nice()
#endif
static void sched_selftest_signal(SDL_Condition *cond);
#define SDL_SignalCondition sched_selftest_signal
#define atexit sched_selftest_atexit
#define SR_SCHED_TEST_DISPLAY_MATH
/* #4275: the MMCSS calls are recorded here, on every host, and never reach the system. */
#define SR_SCHED_MMCSS_TEST
static void *sched_selftest_mmcss_set(unsigned long *error);
static int sched_selftest_mmcss_revert(void *handle, unsigned long *error);
#define SCHED_MMCSS_SET sched_selftest_mmcss_set
#define SCHED_MMCSS_REVERT sched_selftest_mmcss_revert
static uint64_t g_mmcss_cpu_ns;
#define SCHED_MMCSS_CPU_NS() g_mmcss_cpu_ns
#include "sched.c"   /* white-box: statics (s_tcb, s_ntcb, s_ready_back, ...) visible */
#undef SDL_DelayPrecise
#undef SDL_SetCurrentThreadPriority
#undef SDL_CreateMutex
#undef getpriority

/* A start of the preemption timer without its host thread: only the priority request is made. */
static int g_no_mutex;
static SDL_Mutex *sched_selftest_create_mutex(void) { return g_no_mutex ? NULL : SDL_CreateMutex(); }

#if defined(__linux__)
/* The nice value sched.c reads back after a raise. */
static SDL_AtomicInt g_nice_now;
static SDL_AtomicInt g_nice_errno;
static int sched_selftest_nice(void) {
    const int error = SDL_GetAtomicInt(&g_nice_errno);
    if (!error) return SDL_GetAtomicInt(&g_nice_now);
    errno = error;
    return -1;
}
#endif
#undef SDL_SignalCondition
#undef atexit

/* Every wake sched.c sends the preemption timer's thread. */
static SDL_AtomicInt g_timer_signals;
static void sched_selftest_signal(SDL_Condition *cond) {
    if (cond == s_preempt_timer_cond) SDL_AddAtomicInt(&g_timer_signals, 1);
    SDL_SignalCondition(cond);
}

/* The exit handler sched.c registers; recorded, not run at this program's end. */
static void (*g_exit_handler)(void);
static int g_exit_handlers;
static int sched_selftest_atexit(void (*handler)(void)) {
    g_exit_handler = handler;
    g_exit_handlers++;
    return 0;
}

/* Every MMCSS join and leave sched.c makes (#4275): the joining thread, and the handle left. */
static SDL_AtomicInt g_mmcss_sets;
static SDL_ThreadID g_mmcss_set_thread;
static int g_mmcss_refuse;
static int g_mmcss_reverts;
static int g_mmcss_revert_fails;
static SDL_ThreadID g_mmcss_revert_thread;
static void *g_mmcss_reverted;
static char g_mmcss_token;
static void *sched_selftest_mmcss_set(unsigned long *error) {
    SDL_AddAtomicInt(&g_mmcss_sets, 1);
    g_mmcss_set_thread = SDL_GetCurrentThreadID();
    *error = g_mmcss_refuse ? 5ul : 0ul;
    return g_mmcss_refuse ? NULL : &g_mmcss_token;
}
static int sched_selftest_mmcss_revert(void *handle, unsigned long *error) {
    g_mmcss_reverts++;
    g_mmcss_reverted = handle;
    g_mmcss_revert_thread = SDL_GetCurrentThreadID();
    *error = g_mmcss_revert_fails ? 6ul : 0ul;
    return !g_mmcss_revert_fails;
}

/* Every priority request sched.c makes, by thread; the request itself is not passed on. */
static SDL_AtomicInt g_prio_high_calls;
static SDL_AtomicInt g_prio_other_calls;
static SDL_AtomicInt g_prio_recorded;
static SDL_ThreadID g_prio_first_thread, g_prio_second_thread;
static int g_prio_refuse;   /* the host refuses every request, recorded all the same */
/* SDL runs a thread's TLS destructors as the thread ends: the one way to see a thread go. This one
 * takes its time, so a caller that did not wait for the thread reads the count too early. */
static SDL_TLSID g_prio_thread_tls;
static SDL_AtomicInt g_prio_threads_ending;   /* counted at once */
static SDL_AtomicInt g_prio_threads_ended;    /* counted after the delay */
static void SDLCALL prio_thread_ended(void *unused) {
    (void)unused;
    SDL_AddAtomicInt(&g_prio_threads_ending, 1);
    SDL_Delay(100);
    SDL_AddAtomicInt(&g_prio_threads_ended, 1);
}
static bool sched_selftest_set_priority(SDL_ThreadPriority priority) {
    if (priority != SDL_THREAD_PRIORITY_HIGH) {
        SDL_AddAtomicInt(&g_prio_other_calls, 1);
        return true;
    }
    const int n = SDL_AddAtomicInt(&g_prio_high_calls, 1);
    if (n == 0) g_prio_first_thread = SDL_GetCurrentThreadID();
    else if (n == 1) g_prio_second_thread = SDL_GetCurrentThreadID();
    /* Only the first timer thread is watched: in the one the taking-turns case starts, the
     * SDL_Delay of prio_thread_ended crashed inside SDL (seen on Windows). */
    if (n < 2 && !SDL_IsMainThread()) (void)SDL_SetTLS(&g_prio_thread_tls, &g_prio_threads_ended, prio_thread_ended);
    SDL_AddAtomicInt(&g_prio_recorded, 1);   /* after the ID: a reader that sees it sees the ID */
    return !g_prio_refuse;
}

#include <errno.h>
#include <stdlib.h>
#include <time.h>
#ifndef _WIN32
#include <sys/wait.h>
#endif

/* The frame pacing bench (below) models a host sleep that can wake late. Every other test
 * leaves the overshoot 0, so its sleeps land exactly on the requested deadline. */
static uint64_t g_test_delay_overshoot_ns;
static uint64_t g_test_delay_seed;
/* The selftest's own pseudo-random source (the PCG32 output step), so a run is reproducible. */
static uint32_t sched_selftest_random(void) {
    const uint64_t old = g_test_delay_seed;
    g_test_delay_seed = old * 6364136223846793005ull + 1442695040888963407ull;
    const uint32_t xorshifted = (uint32_t)(((old >> 18u) ^ old) >> 27u);
    const uint32_t rot = (uint32_t)(old >> 59u);
    return (xorshifted >> rot) | (xorshifted << ((32u - rot) & 31u));
}

/* The PC sleeps for this long inside the next host delay, on a clock that counts on (S21). */
static uint64_t g_test_delay_sleep_ns;
static void sched_selftest_delay_precise(uint64_t ns) {
    if (s_host_ns_fn == test_host_ns) {
        ns += g_test_delay_sleep_ns;
        g_test_delay_sleep_ns = 0u;
        uint64_t extra = 0;
        if (g_test_delay_overshoot_ns)
            extra = (uint64_t)sched_selftest_random() % (g_test_delay_overshoot_ns + 1u);
        g_test_host_ns = ns > UINT64_MAX - g_test_host_ns
            ? UINT64_MAX : g_test_host_ns + ns;
        g_test_host_ns = extra > UINT64_MAX - g_test_host_ns
            ? UINT64_MAX : g_test_host_ns + extra;
    } else {
        SDL_DelayPrecise(ns);
    }
}

/* ---- stubs for runtime symbols sched.c references ---------------------------------- */

uint8_t *g_mem;
static uint8_t *g_mem_base;
volatile int g_sr_vram_read_pending;
void sr_ge_vram_read_prepare(uint32_t addr, uint32_t width) { (void)addr; (void)width; }
void sr_ge_vram_write_prepare(uint32_t addr, uint32_t width) { (void)addr; (void)width; }
void sr_ge_vram_write_commit(uint32_t addr, uint32_t width) { (void)addr; (void)width; }

uint32_t g_sr_debug = 0;
int g_prof_enabled;   /* SR_YIELD in the flight equivalence body */
void sr_profile_block(uint32_t target_pc) { (void)target_pc; }
SrMemWatch g_sr_mem_watches[SR_MAX_MEM_WATCHES];
int g_sr_mem_watch_count_storage = 0;
atomic_uint_least32_t g_sr_store_armed;
int g_sr_heap_watch_storage = 0;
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
void sr_heap_note_write(uint32_t addr, uint32_t width, uint32_t value, uint32_t pc) {
    (void)addr; (void)width; (void)value; (void)pc;
}
void sr_oor(uint32_t a, uint32_t v, int store) { (void)a; (void)v; (void)store; }
uint32_t sr_get_ge_status(void) { return 0; }
/* The user-partition span hle.c reports to the stack allocator; a test sets it. */
static int g_test_partition_live;
static uint32_t g_test_partition_base, g_test_partition_high;
static int test_partition_overlaps(uint32_t base, uint32_t end) {
    return g_test_partition_live && base < g_test_partition_high && end > g_test_partition_base;
}
uint32_t g_frame_prims = 0;

/* This scheduler-only harness does not link recomp.c or execute generated
 * return capture; the production-path boundary regression lives in the HLE
 * thread harness built with real recomp.c. */
SrAotReturnBoundary *sr_aot_return_boundary_top;
int sr_aot_return_boundary_begin(CpuState *s, uint32_t resume_pc,
                                 uint32_t call_pc, uint32_t has_resume_pc) {
    (void)s; (void)resume_pc; (void)call_pc; (void)has_resume_pc;
    return 0;
}
int sr_aot_return_boundary_end(CpuState *s) { (void)s; return 0; }
void sr_aot_return_boundaries_reset(void) { sr_aot_return_boundary_top = NULL; }
void sr_aot_return_boundary_stack_swap(SrAotReturnBoundaryStack *stack) { (void)stack; }
void sr_aot_return_boundary_stack_destroy(SrAotReturnBoundaryStack *stack) {
    if (stack) memset(stack, 0, sizeof(*stack));
}
int sr_aot_return_boundary_returns_into(const SrAotReturnBoundaryStack *stack, uint32_t start,
                                        uint32_t end) {
    (void)stack; (void)start; (void)end;
    return 0;
}
void sr_aot_return_boundary_scope_begin(SrAotReturnBoundaryScope *scope) {
    if (scope) memset(scope, 0, sizeof(*scope));
}
int sr_aot_return_boundary_scope_end(CpuState *s,
                                     const SrAotReturnBoundaryScope *scope,
                                     const char *owner) {
    (void)s; (void)scope; (void)owner;
    return 0;
}

/* The window seam: off unless a test turns it on; each pump records the host time and the
 * longest gap since the previous pump (or since the test's start mark). */
static int g_test_gui_on;
static unsigned g_test_pumps;
static uint64_t g_test_pump_last_ns, g_test_pump_max_gap_ns;
/* #4515: a pump that blocks while the app is away, as SDL's pump does on Android, then
 * returns with both lifecycle edges. The presenter reports the time away (S17). */
static uint64_t g_test_pump_away_ns;
/* The away periods the presenter has reported and the scheduler has not taken yet. */
static SrAwayPeriod g_test_away_q[32];
static unsigned g_test_away_n;
static void test_report_away(uint64_t start_ns, uint64_t end_ns) {
    if (g_test_away_n < sizeof(g_test_away_q) / sizeof(g_test_away_q[0])) {
        g_test_away_q[g_test_away_n].start_ns = start_ns;
        g_test_away_q[g_test_away_n].end_ns = end_ns;
        g_test_away_n++;
    }
}
/* The held-pump seam (#4335): the next pump "blocks" for g_test_pump_block_ns of host time, as
 * Windows' move/size loop holds the pumping thread, once. With g_test_pump_block_held the window
 * system also reports the hold from inside the pump, as SDL's live-resize expose does. */
static uint64_t g_test_pump_block_ns;
static int g_test_pump_block_held;
static void (*g_test_pump_after_fn)(void);
/* How far into the held pump SDL's first report comes (about 11 ms on Windows); 0: at entry. */
static uint64_t g_test_pump_marker_after_ns;
int gui_on(void) { return g_test_gui_on; }
void gui_pump(void) {
    uint64_t gap = g_test_host_ns - g_test_pump_last_ns;
    if (gap > g_test_pump_max_gap_ns) g_test_pump_max_gap_ns = gap;
    if (g_test_pump_block_ns) {
        const uint64_t before_marker = g_test_pump_marker_after_ns < g_test_pump_block_ns
            ? g_test_pump_marker_after_ns : 0u;
        g_test_host_ns += before_marker;
        if (g_test_pump_block_held) sched_host_pump_held();
        g_test_host_ns += g_test_pump_block_ns - before_marker;
        g_test_pump_block_ns = 0;
        /* What runs after the poll inside the same gui_pump (sync_sdl_input). */
        if (g_test_pump_after_fn) g_test_pump_after_fn();
    }
    g_test_pump_last_ns = g_test_host_ns;
    g_test_pumps++;
    if (g_test_pump_away_ns) {
        const uint64_t away_from = g_test_host_ns;
        g_test_host_ns += g_test_pump_away_ns;
        test_report_away(away_from, g_test_host_ns);
        g_test_pump_away_ns = 0;
    }
}
int gui_headless_acceptance_complete(void) { return 0; }
static uint32_t g_test_vblank_handler;
static unsigned g_test_handler_calls;
static int g_test_handler_raise_ge;
static uint32_t g_test_handler_wake_obj;
static unsigned g_test_handler_mask_at;   /* the handler call that masks interrupts; 0 = none */
static uint64_t g_test_handler_takes_us;  /* how long the handler keeps the paced clock */
static uint64_t g_test_handler_unread_us; /* the same, and it does not read the clock */
static CpuState g_test_handler_seen;
static uint32_t g_test_vblank_no, g_test_vblank_arg;
/* An optional second sub-interrupt, for a title that keeps two VBLANK handlers at once. */
static uint32_t g_test_vblank2_handler, g_test_vblank2_no, g_test_vblank2_arg;
static CpuState g_test_handler2_seen;
static uint32_t g_test_handler_order[4];
static unsigned g_test_handler_order_n;
/* Test sub-interrupts: g_test_vblank_no carries g_test_vblank_handler and its arg, and
 * g_test_vblank2_no carries the second handler when one is set. */
int sr_vblank_subintr(uint32_t no, uint32_t *handler, uint32_t *arg) {
    if (no >= 16u) return -1;
    if (g_test_vblank2_handler && no == g_test_vblank2_no) {
        *handler = g_test_vblank2_handler;
        *arg = g_test_vblank2_arg;
        return 1;
    }
    if (no != g_test_vblank_no || !g_test_vblank_handler) return 0;
    *handler = g_test_vblank_handler;
    *arg = g_test_vblank_arg;
    return 1;
}
int sr_vblank_dispatch_registered(void) { return 0; }
/* Late pad sampling's display-wait hook (hle_route.c owns it): counted, with the calling
 * thread and whether it was already registered as a VBLANK waiter, so a test can see that every
 * display wait reaches it before the caller blocks. */
static unsigned g_test_update_waits;
static uint32_t g_test_update_waits_uid;
static int g_test_update_waits_blocked;
void sr_enhancement_update_waits(void) {
    g_test_update_waits++;
    g_test_update_waits_uid = s_cur >= 0 ? s_tcb[s_cur].uid : 0u;
    g_test_update_waits_blocked = s_cur >= 0 && s_tcb[s_cur].wait_obj == VBLANK_WAIT_OBJ;
}
static unsigned g_test_vblank_delivered;
static int g_test_readout_flip_on_vblank;
/* Synthetic pad at the sample point in hle_display.c:sr_vblank_tick. */
static uint64_t (*match_trace)[6];
void sr_vblank_tick(void) {
    if (match_trace) {
        unsigned i = g_test_vblank_delivered;
        assert(i < 12);
        match_trace[i][0] = s_vtime_us;
        match_trace[i][1] = sr_display_vcount();
        match_trace[i][2] = (g_test_host_ns / 7000000u) & 1u;
    }
    g_test_vblank_delivered++;
    if (g_test_readout_flip_on_vblank) {
        g_test_readout_flip_on_vblank = 0;
        ace_note_target_draw(0u);
        (void)ace_flip(0u, 0x22000u, sr_display_vcount(), g_test_host_ns);
    }
}
/* Guest VCOUNT is advanced only through this seam (hle.c owns the real counter), so
 * the harness counts it to observe what a display wait does to VCOUNT. */
static uint64_t g_test_vcount;
void sr_display_advance_vcount(uint32_t elapsed_periods) { g_test_vcount += elapsed_periods; }
uint32_t sr_display_vcount(void) { return (uint32_t)g_test_vcount; }
int sr_pause_script_input_pending(uint32_t target_vcount) { (void)target_vcount; return 0; }
static int g_test_savedata_busy;
int sr_savedata_pause_busy(void) { return g_test_savedata_busy; }
void sr_callback_unregister_owner(uint32_t thread_uid) { (void)thread_uid; }
void sr_hle_release_thread_resources(uint32_t thread_uid) { (void)thread_uid; }

int sr_perf_enabled;
/* sched.c installs the dispatcher's stack probe at scheduler start; this harness links
 * neither the dispatcher nor the interpreter, so it carries the variable itself. */
int (*sr_dispatch_host_stack_remaining)(size_t *remaining_out) = NULL;
int (*sr_dispatch_host_stack_top)(uintptr_t *top_out) = NULL;
/* sched.c clears the direct-call host-stack window when it creates a guest stack (#855). */
SrHostStackWindow sr_host_stack_window;
/* sched.c refuses a live TAIL transfer at every yield and unwind (#855); without the
 * interpreter this harness carries the slot, and a fault here is a harness defect. */
SrTailTransfer sr_tail_transfer;
void sr_tail_fatal(const char *what, uint32_t target) {
    fprintf(stderr, "sched-selftest: unexpected tail-transfer fault %s target=0x%08x\n",
            what, (unsigned)target);
    abort();
}
uint64_t sr_perf_now_ns_impl(void) { return 0; }
void sr_perf_exclude_thread(void) {}
void sr_perf_guest_begin(void) {}
void sr_perf_guest_end(void) {}
void sr_perf_guest_idle_wait(uint64_t started_ns) { (void)started_ns; }
/* Execution-share counters (perf.c owns the real ones; only the symbols are needed here). */
int sr_exec_tier;
uint64_t sr_exec_interp_instructions;
void sr_exec_tier_switch(int tier) { sr_exec_tier = tier; }
unsigned sr_exec_interp_entry(uint32_t entry_pc) { (void)entry_pc; return 0u; }
void sr_exec_interp_exit(int returned_to_aot, int call_return, unsigned previous_run) {
    (void)returned_to_aot; (void)call_return; (void)previous_run;
}
void sr_exec_slice_begin(int tier) { sr_exec_tier = tier; }
int sr_exec_slice_end(void) { int tier = sr_exec_tier; sr_exec_tier = 0; return tier; }
uint64_t sr_exec_now_ns(void) { return 0; }
/* cpu_lle.c owns the COSIM guest lane's hold (#2201); the cells below set it as
 * domain_mode.c does around a cosim call's guest lane. */
SrGuestLaneHold sr_guest_lane_hold;
void sr_exec_idle(uint64_t started_ns) { (void)started_ns; }
void sr_exec_share_arm(void) {}
void sr_exec_share_report(void) {}
void sr_perf_vblank(void) {}
/* Display-source service-cadence attribution (perf.c owns the real counters). */
void sr_perf_vblank_latch(uint64_t gap_us, uint32_t periods, int masked) { (void)gap_us; (void)periods; (void)masked; }
void sr_perf_vblank_collapse(uint32_t owed, uint32_t periods) { (void)owed; (void)periods; }
void sr_perf_vblank_coalesced(void) {}
void sr_perf_vblank_service(uint32_t delivered) { (void)delivered; }
void sr_perf_vblank_wait(uint32_t uid, uint32_t owed_episodes) { (void)uid; (void)owed_episodes; }
void sr_perf_phase_report(int force) { (void)force; }
int sr_rt_phase;
uint32_t sr_rt_nid;
uint32_t (*sr_rt_pc_fn)(void);
uint32_t (*sr_rt_uid_fn)(void);
const char *const sr_rt_phase_name[SR_RT_PHASE_COUNT] = {
    "other", "aot", "interp", "syscall", "ge", "host_wait", "sched", "present",
};
void sr_perf_sched_state(SrPerfSchedState state, uint32_t uid) { (void)state; (void)uid; }
void sr_perf_sched_switch(uint32_t from_uid, uint32_t to_uid) { (void)from_uid; (void)to_uid; }

/* sr_newlib_malloc / g_hle_depth are referenced by sched.c but live in the full
 * runtime (recomp.c). The selftest does not exercise the real allocator, so we
 * provide a tiny static arena stub and a plain global here. */
int g_hle_depth = 0;
static uint8_t s_selftest_arena[1 << 20];
static size_t s_selftest_arena_off;
uint32_t sr_newlib_malloc(uint32_t size, uint32_t guest_ra) {
    (void)guest_ra;
    size = (size + 15u) & ~(uint32_t)15u;
    if (s_selftest_arena_off + size > sizeof(s_selftest_arena)) return 0u;
    uint32_t p = (uint32_t)(uintptr_t)(s_selftest_arena + s_selftest_arena_off);
    s_selftest_arena_off += size;
    return p;
}

static uint32_t s_test_uid_next = 0x110u;
/* The VBLANK handler readies g_test_handler_wake_at_obj's waiters on every wake_at-th call. */
static int g_test_handler_wake_at;
static uint32_t g_test_handler_wake_at_obj;
/* ...and on the resume_at-th call it resumes g_irt_uid. */
static int g_test_handler_resume_at;
static uint32_t g_irt_uid;
uint32_t sr_alloc_uid(void) {
    while (s_test_uid_next == 0u || s_test_uid_next == SR_ROLE_UID_NONE) s_test_uid_next++;
    return s_test_uid_next++;
}

/* A guest handler that runs for `us` on the paced clock. */
static void test_handler_takes(uint64_t us) {
    if (!us) return;
    g_test_host_ns += us * 1000ull;
    vtime_refresh();
}

/* dispatch() stand-in: run the configured C body as "the guest thread". */
typedef void (*TestBody)(CpuState *);
static TestBody g_test_body;
void dispatch(CpuState *s, uint32_t target) {
    if (target == g_test_vblank2_handler && target != 0u) {
        if (g_test_handler_order_n < 4u) g_test_handler_order[g_test_handler_order_n++] = target;
        memcpy(&g_test_handler2_seen, s, sizeof(g_test_handler2_seen));
        s->r[16] = 0xdeadbee2u;
        s->r[29] = 0x12121212u;
        s->pc = 0xfeedfac2u;
    } else if (target == g_test_vblank_handler && target != 0u) {
        if (g_test_handler_order_n < 4u) g_test_handler_order[g_test_handler_order_n++] = target;
        g_test_handler_calls++;
        memcpy(&g_test_handler_seen, s, sizeof(g_test_handler_seen));
        if (g_test_handler_raise_ge) {
            sched_raise_interrupt(SCHED_INTR_GE);
            g_test_handler_raise_ge = 0;
        }
        if (g_test_handler_wake_obj) {
            sched_wake(g_test_handler_wake_obj);
            g_test_handler_wake_obj = 0;
        }
        if (g_test_handler_wake_at && g_test_handler_calls % g_test_handler_wake_at == 0)
            sched_wake(g_test_handler_wake_at_obj);
        if (g_test_handler_resume_at && (int)g_test_handler_calls == g_test_handler_resume_at)
            (void)sched_resume_thread(g_irt_uid);
        /* A handler that returns with the I-bit clear (CpuSuspendIntr, no resume). */
        if (g_test_handler_mask_at && g_test_handler_calls == g_test_handler_mask_at)
            (void)sched_suspend_interrupts();
        test_handler_takes(g_test_handler_takes_us);
        g_test_host_ns += g_test_handler_unread_us * 1000ull;
        /* Prove that a handler's register mutations are discarded with its frame. */
        s->r[16] = 0xdeadbeefu;
        s->pc = 0xfeedfaceu;
    } else if (g_test_body) {
        g_test_body(s);
    }
}
/* The host entry (#1375) runs through the same stand-in. */
void dispatch_from_host(CpuState *s, uint32_t entry) {
    dispatch(s, entry);
}
/* recomp.c's null-entry stop, which this harness does not link: end the run the same way. */
void sr_null_code_entry(CpuState *s, const char *owner) {
    fprintf(stderr, "NULL_CODE_POINTER: %s entry 0x00000000 sp=0x%08x\n", owner, s->r[29]);
    exit(1);
}

/* ---- tiny check framework ---------------------------------------------------------- */

static int g_checks, g_fails;
static void expect(int cond, const char *what) {
    g_checks++;
    if (!cond) {
        g_fails++;
        fprintf(stderr, "FAIL: %s\n", what);
    }
}

/* ---- helpers ----------------------------------------------------------------------- */

static CpuState g_cpu_store;

/* The host time already accounted for belongs to the clock that was read. A test that installs
 * another clock, or goes back to the real one, starts with none: a reading left by the test before
 * looks like a sleep of the PC (#5658) as soon as the new clock is ten seconds past it. */
static void forget_host_clock_readings(void) {
    s_away_floor_ns = 0u;
    s_away_pending_ns = 0u;
    s_pump_away_n = 0u;
}

/* Full state reset so every test starts from an identical scheduler world. */
static void reset_sched(void) {
    memset(g_mem_base, 0, 0x0c000000u);
    memset(s_tcb, 0, sizeof(s_tcb));
    s_ntcb = 0;
    s_cur = -1;
    s_ready_back = s_ready_front = 0;
    s_wait_order = 0;
    s_root_seen = 0;
    g_root_uid = SR_ROLE_UID_NONE;
    g_worker_uid = SR_ROLE_UID_NONE;
    g_launcher_uid = SR_ROLE_UID_NONE;
    s_stack_top = SR_STACK_ARENA_CEIL;
    stack_ranges_reset();
    s_vtime_us = 0;
    s_tick = 0;
    s_interrupts_enabled = 1;
    s_pending_interrupts = 0;
    s_servicing_interrupts = 0;
    s_guest_reset_requested = 0;
    s_pending_vblanks = 0;          /* owed VBLANK episodes, since the count change */
    s_readout_old_vblanks = 0;
    s_readout_old_clock_us = 0;
    s_vblank_masked_pending = 0;
    s_vbl_event_period_rem = 0;
    s_vbl_next_us = 0;
    s_vbl_count = 0;
    s_vbl_last_us = 0;
    s_vbl_edge_us = 0;
    s_vbl_edge_valid = 0;
    s_vbl_delivery_anchor_us = 0;
    s_vbl_delivery_anchor_valid = 0;
    s_vblank_resume_anchor_pending = 0;
    s_vblank_q_us = -1;
    s_last_vblank_ns = 0;
    s_vbl_latch_ns = 0;
    s_dispatches_since_time = 0;
    g_test_vblank_delivered = 0;
    g_test_readout_flip_on_vblank = 0;
    g_test_vcount = 0;
    g_test_savedata_busy = 0;
    g_test_gui_on = 0;
    g_test_pumps = 0;
    g_test_pump_last_ns = 0;
    g_test_pump_max_gap_ns = 0;
    s_host_pump_ns = 0;
    s_host_pump_valid = 0;
    g_test_vblank_handler = 0;
    g_test_vblank_no = 0;
    g_test_vblank2_handler = 0;
    memset(&g_test_handler2_seen, 0, sizeof(g_test_handler2_seen));
    g_test_handler_order_n = 0;
    g_test_handler_calls = 0;
    g_test_handler_raise_ge = 0;
    g_test_handler_wake_obj = 0;
    g_test_handler_mask_at = 0;
    g_test_handler_takes_us = g_test_handler_unread_us = 0;
    memset(&g_test_handler_seen, 0, sizeof(g_test_handler_seen));
    s_test_uid_next = 0x110u;
    g_test_body = NULL;
    sched_alarm_reset();
    sched_transfer_reset();
    memset(&g_cpu_store, 0, sizeof(g_cpu_store));
    s_cpu = &g_cpu_store;
    s_pace_on = 0;   /* turbo: no host-clock sleeps if a vblank path ever fires */
    s_host_long_sleep = 0;
    s_host_ns_fn = NULL;
    forget_host_clock_readings();
    sr_sched_stop_requested = NULL;
    sr_sched_pause_host = NULL;
    s_pause_requested = 0;
    s_pause_active = 0;
    s_pause_source = SR_PAUSE_SRC_USER;
    s_pause_request_ns = 0;
    s_pause_requested_duration_ms = 0;
    s_pause_script_timed = 0;
    s_pause_total_ns = 0;
    s_pause_count = 0;
    s_pause_exit_reason = SR_PAUSE_EXIT_NONE;
    memset(s_pause_refusal_reported, 0, sizeof(s_pause_refusal_reported));
    s_pause_clock_regression_reported = 0;
    free(s_pause_script_steps);
    s_pause_script_steps = NULL;
    s_pause_script_count = 0;
    s_pause_script_index = 0;
    s_pause_script_loaded = 0;
    s_pause_script_deferred = 0;
    s_pause_script_deferred_source = SR_PAUSE_SRC_SCRIPT;
    s_pause_script_deferred_vcount = 0;
    s_pause_script_deferred_target_vcount = 0;
    s_pause_script_deferred_ns = 0;
    s_pause_script_deferred_duration_ms = 0;
    s_pause_script_deferred_audio_required = 0;
    s_pause_script_audio_wait_started = 0;
    s_pause_script_audio_wait_ns = 0;
    s_pause_switch_from_yield = 0;
    s_clock_epoch_ns = 0;
    s_vbl_next_ns = 0;
    s_vbl_period_rem = 0;
#ifdef SR_SCHED_LIVENESS_TEST
    sched_liveness_reset();
#endif
}

/* ---- controlled host monotonic clock ------------------------------------------------
 * Paced mode anchors guest virtual time to the host monotonic clock, so asserting a
 * paced timing contract against the real clock would be a race. sched.c routes every
 * host-time read through its host_now_ns() seam; these tests install a source they
 * move explicitly, so nothing but the test advances host time. */
static uint64_t test_host_ns(void) { return g_test_host_ns; }
static void set_host_us(uint64_t us) { g_test_host_ns = us * 1000ull; }

/* Install the controlled source and put every host-anchored timing variable at a
 * known common origin. `paced` selects the production profile (host-anchored) or
 * turbo (SR_NOVBPACE=1, virtual clock advanced explicitly). */
static void begin_clock_fixture(int paced, uint64_t host_us_now) {
    s_host_ns_fn = test_host_ns;
    forget_host_clock_readings();
    set_host_us(host_us_now);
    s_pace_on = paced ? 1 : 0;
    s_clock_epoch_ns = 0;
    s_vbl_next_ns = 0;
    s_vbl_period_rem = 0;
    s_vbl_event_period_rem = 0;
    s_vbl_next_us = 0;
    s_vtime_us = 0;
    s_pending_interrupts = 0;
    s_vblank_q_us = 16000;
    s_last_vblank_ns = g_test_host_ns;
}

static unsigned g_pause_test_frame_calls;
static unsigned g_pause_test_resume_after;
static unsigned g_pause_test_stop_after_frame;
static uint64_t g_pause_test_frame_advance_ns;
static uint64_t g_pause_test_audio_enter_ns;
static uint64_t g_pause_test_audio_leave_ns;
static unsigned g_pause_test_audio_enters;
static unsigned g_pause_test_audio_leaves;
static unsigned g_pause_test_enters;
static unsigned g_pause_test_leaves;
static int g_pause_test_busy_reason;
static int g_pause_test_stop;
static unsigned g_pause_test_alarm_calls;

static void pause_test_audio_enter(void) {
    g_pause_test_audio_enters++;
    g_test_host_ns += g_pause_test_audio_enter_ns;
}

static void pause_test_audio_leave(void) {
    g_pause_test_audio_leaves++;
    g_test_host_ns += g_pause_test_audio_leave_ns;
}

/* A synthetic audio device for held pumps (#4335): its play position is the host time it spent
 * running, and audio_hold/audio_release stop and restart it. */
static unsigned g_hold_test_audio_holds, g_hold_test_audio_releases;
static uint64_t g_hold_test_audio_stopped_at, g_hold_test_audio_stopped_ns;
static int g_hold_test_audio_stopped;

/* A stop or restart SDL refuses: g_hold_test_audio_hold_fails refuses every stop,
 * g_hold_test_audio_release_fails the next that many restarts. */
static int g_hold_test_audio_hold_fails;
static unsigned g_hold_test_audio_release_fails;

static int hold_test_audio_hold(void) {
    g_hold_test_audio_holds++;
    if (g_hold_test_audio_hold_fails) return 0;
    if (!g_hold_test_audio_stopped) g_hold_test_audio_stopped_at = g_test_host_ns;
    g_hold_test_audio_stopped = 1;
    return 1;
}

static int hold_test_audio_release(void) {
    g_hold_test_audio_releases++;
    if (g_hold_test_audio_release_fails) {
        g_hold_test_audio_release_fails--;
        return 0;
    }
    if (g_hold_test_audio_stopped) g_hold_test_audio_stopped_ns += g_test_host_ns - g_hold_test_audio_stopped_at;
    g_hold_test_audio_stopped = 0;
    return 1;
}

static int pause_test_busy_reason(void) { return g_pause_test_busy_reason; }

static void pause_test_enter(void) { g_pause_test_enters++; }
static void pause_test_leave(void) { g_pause_test_leaves++; }

static SrPauseFrame pause_test_frame(void) {
    g_pause_test_frame_calls++;
    g_test_host_ns += g_pause_test_frame_advance_ns;
    if (g_pause_test_stop_after_frame &&
        g_pause_test_frame_calls >= g_pause_test_stop_after_frame)
        g_pause_test_stop = 1;
    return g_pause_test_frame_calls >= g_pause_test_resume_after
        ? SR_PAUSE_FRAME_RESUME : SR_PAUSE_FRAME_CONTINUE;
}

static SrPauseFrame pause_test_forbidden_time_frame(void) {
    vtime_refresh();
    return SR_PAUSE_FRAME_RESUME;
}

static const SrPauseHost s_pause_test_host = {
    .audio_enter = pause_test_audio_enter,
    .audio_leave = pause_test_audio_leave,
    .busy_reason = pause_test_busy_reason,
    .enter = pause_test_enter,
    .frame = pause_test_frame,
    .leave = pause_test_leave,
    .audio_hold = hold_test_audio_hold,
    .audio_release = hold_test_audio_release,
};

static const SrPauseHost s_pause_test_forbidden_time_host = {
    .frame = pause_test_forbidden_time_frame,
};

static int pause_test_stop_requested(void) { return g_pause_test_stop; }

static void pause_test_reset(int paced, uint64_t host_us_now) {
    reset_sched();
    begin_clock_fixture(paced, host_us_now);
    sr_sched_pause_host = &s_pause_test_host;
    sr_sched_stop_requested = NULL;
    g_pause_test_frame_calls = 0;
    g_pause_test_resume_after = 1;
    g_pause_test_stop_after_frame = 0;
    g_pause_test_frame_advance_ns = 0;
    g_pause_test_audio_enter_ns = 0;
    g_pause_test_audio_leave_ns = 0;
    g_pause_test_audio_enters = 0;
    g_pause_test_audio_leaves = 0;
    g_pause_test_enters = 0;
    g_pause_test_leaves = 0;
    g_pause_test_busy_reason = 0;
    g_pause_test_stop = 0;
    g_pause_test_alarm_calls = 0;
}

/* NULL unsets NAME; any other value, the empty string included, sets it. The Windows C runtime
 * cannot hold an empty value (_putenv("NAME=") deletes it), so there "" also unsets; the
 * empty-value cells are checked on the POSIX legs (pause_test_env_holds_empty). */
static void pause_test_set_env(const char *name, const char *value) {
#if defined(_WIN32) || defined(_WIN64)
    char assignment[160];
    snprintf(assignment, sizeof(assignment), "%s=%s", name, value ? value : "");
    _putenv(assignment);
#else
    if (value) setenv(name, value, 1);
    else unsetenv(name);
#endif
}

/* Whether a "" given to pause_test_set_env reaches the environment as a set, empty value. */
static int pause_test_env_holds_empty(void) {
#if defined(_WIN32) || defined(_WIN64)
    return 0;
#else
    return 1;
#endif
}

static void pause_test_alarm_body(CpuState *s) {
    g_pause_test_alarm_calls++;
    s->r[2] = 0;
}

/* Silence both VBLANK paths so a timing test can isolate one contract. */
static void disable_vblank_sources(void) {
    s_vbl_next_us = (uint64_t)-1;
    s_vblank_q_us = 0x7fffffff;
}

/* Fabricate a bare TCB for pure pick_next() decision tests (no stack, no coroutine). */
static int mk(uint32_t uid, int state, int pri) {
    TCB *t = &s_tcb[s_ntcb];
    memset(t, 0, sizeof(*t));
    t->uid = uid;
    t->state = state;
    t->priority = pri;
    t->wake = (uint64_t)-1;
    return s_ntcb++;
}

static int index_of_uid(uint32_t uid) {
    for (int i = 0; i < s_ntcb; i++)
        if (s_tcb[i].uid == uid) return i;
    return -1;
}

/* Mirror of sched_run's resume block: run one slice of thread s_tcb[idx] until it
 * yields, blocks, or exits. The register load is the production switch-in itself. */
static void run_one_slice(int idx) {
    TCB *t = &s_tcb[idx];
    s_cur = idx;
    t->state = TH_RUNNING;
    sched_load_thread_context(t);
    atomic_store_explicit(&sr_timeslice, TIMESLICE, memory_order_relaxed);
    if (!t->started) {
        t->started = 1;
        t->coro = sr_coro_create(coro_body, t, (size_t)4 << 20);
    }
    sr_coro_switch(t->coro);
    s_cur = -1;
}

enum {
    LIVENESS_SEMA_OBJ = 0x53000001u,
    LIVENESS_EVF_OBJ = 0x45000001u,
    LIVENESS_REBLOCK_OBJ = 0x52000001u,
    LIVENESS_REBLOCK_OBJ_2 = 0x52000002u,
    LIVENESS_CB_OBJ = 0x43000001u,
    LIVENESS_CB_REBLOCK_OBJ = 0x43000002u,
    LIVENESS_QUEUE_NOT_FULL = 0x51000001u,
    LIVENESS_QUEUE_NOT_EMPTY = 0x51000002u
};

static int g_liveness_reblock_phase;
static int g_liveness_callback_phase;

static void liveness_reblock_body(CpuState *s) {
    (void)s;
    if (g_liveness_reblock_phase++ == 0)
        sched_block_on(LIVENESS_REBLOCK_OBJ);
    sched_block_on(LIVENESS_REBLOCK_OBJ_2);
}

static void liveness_callback_body(CpuState *s) {
    (void)s;
    if (g_liveness_callback_phase++ == 0) {
        sched_set_current_cb_wait(1);
        sched_block_on(LIVENESS_CB_OBJ);
        sched_set_current_cb_wait(0);
    }
    sched_set_current_cb_wait(1);
    sched_block_on(LIVENESS_CB_REBLOCK_OBJ);
    sched_set_current_cb_wait(0);
}

/* ---- pick_next() decision tests ---------------------------------------------------- */

/* The chosen thread runs and goes behind its equals, as at the end of a slice or a rotation. */
static int pick_and_requeue(void) {
    const int idx = pick_next();
    if (idx >= 0) sched_ready_at_back(&s_tcb[idx]);
    return idx;
}

static void test_single_ready(void) {
    reset_sched();
    int a = mk(0x200, TH_READY, 32);
    for (int i = 0; i < 5; i++)
        expect(pick_next() == a, "single READY thread is always selected");
}

static void test_priority_wins_and_never_inverts(void) {
    reset_sched();
    int hi = mk(0x200, TH_READY, 20);   /* lower number = higher priority */
    int lo = mk(0x201, TH_READY, 50);
    (void)lo;
    /* Scenario of the removed anti-starvation bug: the same high-priority thread keeps
     * winning while a lower-priority thread stays READY. Strict priority: the
     * lower-priority thread must NEVER be selected, no matter how many decisions pass. */
    for (int i = 0; i < 1000; i++)
        expect(pick_next() == hi,
               "lower-priority READY thread never preempts a higher-priority READY thread");
}

/* PSP-recorded, pspautotests tests/threads/scheduling/readyqueue.expected: ready threads of one
 * priority run in the order they became ready, whatever their slots, and one that a better
 * thread interrupted goes on first ("FIFO, mixed (0x18, 0x30, 0x20): AMCB").
 * MUTANT: ready the interrupted thread at the back -- C runs before it. MUTANT: wake in slot
 * order -- the waits below that began last run first. */
static void test_ready_queue_is_first_in_first_out(void) {
    reset_sched();
    int main_i = mk(0x200, TH_RUNNING, 32);
    int c = mk(0x201, TH_WAIT_OBJ, 32), b = mk(0x202, TH_WAIT_OBJ, 32), a = mk(0x203, TH_WAIT_OBJ, 32);
    int better = mk(0x204, TH_WAIT_OBJ, 24);
    TCB *const waits[] = { &s_tcb[a], &s_tcb[b], &s_tcb[better], &s_tcb[c] };
    for (int i = 0; i < 4; i++) {
        waits[i]->wait_obj = 0x7777u;
        sched_note_block(waits[i], 0x7777u);
    }
    s_cur = main_i;
    sched_wake(0x7777u);
    sched_preempt();
    expect(s_tcb[main_i].state == TH_READY && pick_next() == better, "the better thread interrupts");
    s_tcb[better].state = TH_DORMANT;
    expect(pick_next() == main_i && pick_next() == main_i,
           "the interrupted thread goes on before its ready equals, however often it is asked");
    s_tcb[main_i].state = TH_WAIT_OBJ;
    expect(pick_and_requeue() == a && pick_and_requeue() == b && pick_and_requeue() == c &&
               pick_and_requeue() == a,
           "equals run in the order their waits began, not in slot order");
    s_cur = -1;
}

static void test_equal_priority_round_robin(void) {
    reset_sched();
    int a = mk(0x200, TH_READY, 30);
    int b = mk(0x201, TH_READY, 30);
    int first = pick_and_requeue();
    int second = pick_and_requeue();
    int third = pick_and_requeue();
    int fourth = pick_and_requeue();
    expect(first != second, "equal-priority peers that requeue alternate");
    expect(first == third && second == fourth, "two-peer rotation has period 2");
    expect((first == a && second == b) || (first == b && second == a),
           "both equal-priority peers are selected");
}

static void test_three_equal_priority_rotation(void) {
    reset_sched();
    int a = mk(0x200, TH_READY, 40);
    int b = mk(0x201, TH_READY, 40);
    int c = mk(0x202, TH_READY, 40);
    int seen[3] = {0, 0, 0};
    int seq[6];
    for (int i = 0; i < 6; i++) {
        seq[i] = pick_and_requeue();
        if (seq[i] == a) seen[0]++;
        if (seq[i] == b) seen[1]++;
        if (seq[i] == c) seen[2]++;
    }
    expect(seen[0] == 2 && seen[1] == 2 && seen[2] == 2,
           "three equal-priority peers each run twice in six decisions");
    expect(seq[0] == seq[3] && seq[1] == seq[4] && seq[2] == seq[5],
           "three-peer rotation has period 3");
}

/* ---- suspend / resume / rotate (scheduler model) --------------------------------------
 *
 * A suspended thread keeps its READY/WAIT state but is never selected; its wait still
 * completes on the shared clock.  Rotation moves the head of one priority's queue behind
 * its peers; priority 0 means the caller's priority.  Error codes: DORMANT, SUSPEND and
 * NOT_SUSPEND are the measured cells in docs/HARDWARE_ORACLE.md; ILLEGAL_THID and
 * UNKNOWN_THID are the project's existing thread-object codes. */
static void test_suspended_thread_is_never_selected(void) {
    reset_sched();
    int a = mk(0x300, TH_READY, 40);
    int b = mk(0x301, TH_READY, 40);
    int c = mk(0x302, TH_READY, 40);
    expect(sched_suspend_thread(0x300) == 0u, "suspend of a ready thread succeeds");
    expect(s_tcb[a].state == TH_READY && s_tcb[a].suspended,
           "suspension is a flag on the ready thread, not a new scheduling state");
    int picked_a = 0, picked_b = 0, picked_c = 0;
    for (int i = 0; i < 12; i++) {
        int got = pick_and_requeue();
        if (got == a) picked_a++;
        if (got == b) picked_b++;
        if (got == c) picked_c++;
    }
    expect(picked_a == 0, "a suspended thread is never selected, even with the best priority");
    expect(picked_b == 6 && picked_c == 6,
           "the remaining peers keep strict round-robin while one is suspended");

    s_tcb[a].priority = 10;   /* now strictly the best priority, still suspended */
    expect(pick_next() != a, "a suspended best-priority thread does not win selection");

    expect(sched_resume_thread(0x300) == 0u, "resume succeeds");
    expect(pick_next() == a, "a resumed best-priority thread wins selection again");

    expect(sched_suspend_thread(0x300) == 0u && sched_suspend_thread(0x301) == 0u &&
           sched_suspend_thread(0x302) == 0u, "suspend every ready thread");
    expect(pick_next() == -1, "when every ready thread is suspended nothing is selected");
}

static void test_suspend_resume_error_codes(void) {
    reset_sched();
    int cur = mk(0x310, TH_RUNNING, 40);
    int ready = mk(0x311, TH_READY, 40);
    int stopped = mk(0x312, TH_DORMANT, 40);
    s_cur = cur;
    expect(sched_suspend_thread(0xdead) == 0x80020198u, "suspend of an unknown UID is UNKNOWN_THID");
    expect(sched_suspend_thread(0) == 0x80020197u, "suspend of UID 0 is ILLEGAL_THID");
    expect(sched_suspend_thread(0x310) == 0x80020197u, "suspend of the calling thread is ILLEGAL_THID");
    expect(!s_tcb[cur].suspended && s_tcb[cur].state == TH_RUNNING,
           "a refused self-suspend changes nothing");
    expect(sched_suspend_thread(0x312) == 0x800201a2u, "suspend of a dormant thread is DORMANT");
    expect(!s_tcb[stopped].suspended, "a refused dormant suspend sets no flag");

    expect(sched_resume_thread(0xdead) == 0x80020198u, "resume of an unknown UID is UNKNOWN_THID");
    expect(sched_resume_thread(0x312) == 0x800201a5u, "resume of a dormant thread is NOT_SUSPEND");
    expect(sched_resume_thread(0x311) == 0x800201a5u,
           "resume of a thread that is not suspended is NOT_SUSPEND");
    expect(sched_resume_thread(0x310) == 0x80020197u && sched_resume_thread(0) == 0x80020197u,
           "resume of the running caller and of UID 0 is ILLEGAL_THID");

    expect(sched_suspend_thread(0x311) == 0u, "suspend");
    expect(sched_suspend_thread(0x311) == 0x800201a3u, "double suspend is the measured SUSPEND code");
    expect(s_tcb[ready].suspended, "a refused double suspend keeps the thread suspended");
    expect(sched_resume_thread(0x311) == 0u, "resume");
    expect(sched_resume_thread(0x311) == 0x800201a5u, "double resume is NOT_SUSPEND");

    SrThreadRunStatus st;
    expect(sched_suspend_thread(0x311) == 0u, "suspend for status");
    expect(sched_thread_run_status(0x311, &st) == 0 && st.status == (PSP_THREAD_READY | PSP_THREAD_SUSPEND),
           "status of a suspended ready thread has the SUSPEND bit");
    expect(sched_resume_thread(0x311) == 0u, "resume after status");
    expect(sched_thread_run_status(0x311, &st) == 0 && st.status == PSP_THREAD_READY,
           "status loses the SUSPEND bit after resume");

    /* Only the thread on the CPU is RUNNING. */
    int running_off_cpu = 0;
    for (int i = 0; i < s_ntcb; i++)
        if (s_tcb[i].state == TH_RUNNING && i != s_cur) running_off_cpu = 1;
    expect(!running_off_cpu, "no thread is marked RUNNING while off the CPU");
    s_cur = -1;
}

static void test_suspended_wait_still_completes(void) {
    reset_sched();
    int runner = mk(0x320, TH_READY, 40);
    int sleeper = mk(0x321, TH_WAIT_DELAY, 16);
    int waiter = mk(0x322, TH_WAIT_OBJ, 16);
    s_tcb[sleeper].wake = 500u;
    s_tcb[waiter].wait_obj = 0x7777u;
    s_tcb[waiter].wake = (uint64_t)-1;
    expect(sched_suspend_thread(0x321) == 0u && sched_suspend_thread(0x322) == 0u,
           "suspend a delayed thread and a signal-waiter");
    expect(s_tcb[sleeper].state == TH_WAIT_DELAY && s_tcb[waiter].state == TH_WAIT_OBJ,
           "suspension leaves both waits in place");

    /* The delay deadline is not frozen by the suspension. */
    SchedIdleState idle = sched_classify_idle();
    expect(idle.soonest == 500u, "idle classification still sees a suspended delay deadline");

    s_vtime_us = 499u;
    expect(pick_next() == runner && s_tcb[sleeper].state == TH_WAIT_DELAY,
           "before its deadline a suspended delay is still waiting");
    s_vtime_us = 500u;
    expect(pick_next() == runner, "the weaker runnable thread wins over a suspended stronger one");
    expect(s_tcb[sleeper].state == TH_READY && s_tcb[sleeper].suspended,
           "the suspended delay completed at its deadline and stays suspended");

    /* A signal still readies a suspended waiter, but it cannot run. */
    sched_wake(0x7777u);
    expect(s_tcb[waiter].state == TH_READY && s_tcb[waiter].suspended,
           "a signal readies a suspended waiter without un-suspending it");
    s_tcb[runner].state = TH_WAIT_OBJ;
    s_tcb[runner].wake = (uint64_t)-1;
    expect(pick_next() == -1, "completed-but-suspended waiters are not runnable");

    expect(sched_resume_thread(0x321) == 0u, "resume the delayed thread");
    expect(pick_next() == sleeper, "the resumed completed delay is selected");
    s_tcb[sleeper].state = TH_WAIT_OBJ;       /* it blocks again, with no deadline */
    s_tcb[sleeper].wake = (uint64_t)-1;
    expect(pick_next() == -1, "the other completed waiter is still suspended");
    expect(sched_resume_thread(0x322) == 0u, "resume the signalled waiter");
    expect(pick_next() == waiter, "the resumed signalled waiter is selected");

    /* A suspended thread whose wait is still pending keeps waiting after resume. */
    reset_sched();
    int pending = mk(0x323, TH_WAIT_DELAY, 16);
    s_tcb[pending].wake = 900u;
    expect(sched_suspend_thread(0x323) == 0u, "suspend a pending delay");
    expect(sched_resume_thread(0x323) == 0u, "resume it before the deadline");
    expect(s_tcb[pending].state == TH_WAIT_DELAY && !s_tcb[pending].suspended,
           "resume does not cut a pending wait short");
}

static void test_termination_ends_a_suspension(void) {
    reset_sched();
    mk(0x330, TH_RUNNING, 40);
    int victim = mk(0x331, TH_READY, 40);
    s_cur = 0;
    expect(sched_suspend_thread(0x331) == 0u, "suspend the victim");
    expect(sched_terminate_thread(0x331) == 0u, "terminate the suspended victim");
    expect(s_tcb[victim].state == TH_DORMANT && !s_tcb[victim].suspended,
           "termination clears the suspension");
    s_cur = -1;
}

static void test_rotate_ready_queue_moves_head_behind_peers(void) {
    reset_sched();
    int runner = mk(0x340, TH_RUNNING, 10);   /* strongest; holds the CPU */
    int a = mk(0x341, TH_READY, 40);
    int b = mk(0x342, TH_READY, 40);
    int c = mk(0x343, TH_READY, 40);
    s_cur = runner;

    expect(pick_and_requeue() == a && pick_and_requeue() == b && pick_and_requeue() == c,
           "control: peers are selected in turn");

    expect(sched_rotate_thread_ready_queue(40) == 0u, "rotate priority 40 succeeds");
    expect(s_tcb[runner].state == TH_RUNNING, "rotating a weaker queue does not preempt the runner");
    expect(pick_and_requeue() == b && pick_and_requeue() == c && pick_and_requeue() == a,
           "the head of the rotated queue is selected last");

    /* Two rotations of the queue [B,C,A] leave [A,B,C]. */
    expect(sched_rotate_thread_ready_queue(40) == 0u, "first rotation");
    expect(sched_rotate_thread_ready_queue(40) == 0u, "second rotation");
    expect(pick_and_requeue() == a && pick_and_requeue() == b && pick_and_requeue() == c,
           "two rotations move two threads behind their peers");

    /* Priority 0 is the caller's priority (10): the priority-40 queue is untouched. */
    expect(sched_rotate_thread_ready_queue(0) == 0u, "rotate priority 0 succeeds");
    expect(s_tcb[runner].state == TH_RUNNING, "a caller alone at its priority keeps the CPU");
    expect(pick_and_requeue() == a && pick_and_requeue() == b && pick_and_requeue() == c,
           "priority 0 rotated the caller's own queue and left priority 40 alone");

    /* A queue with no ready thread, and no caller at all, are successful no-ops. */
    expect(sched_rotate_thread_ready_queue(99) == 0u, "rotating an empty priority succeeds");
    /* A named priority outside the user range is refused (PSP-THREAD-003 thread-rotate-range).
     * MUTANT: drop the range check in sched_rotate_thread_ready_queue -- 0xff answers 0. */
    expect(sched_rotate_thread_ready_queue(0xff) == SCE_KERNEL_ERROR_ILLEGAL_PRIORITY,
           "PSP-THREAD-003 thread-rotate-range: RotateThreadReadyQueue(0xff) answers 0x80020193");
    expect(sched_rotate_thread_ready_queue(-1) == SCE_KERNEL_ERROR_ILLEGAL_PRIORITY &&
               sched_rotate_thread_ready_queue(7) == SCE_KERNEL_ERROR_ILLEGAL_PRIORITY &&
               sched_rotate_thread_ready_queue(0x78) == SCE_KERNEL_ERROR_ILLEGAL_PRIORITY,
           "RotateThreadReadyQueue refuses -1, 7 and 0x78 as thread creation does");
    expect(sched_rotate_thread_ready_queue(8) == 0u && sched_rotate_thread_ready_queue(0x77) == 0u,
           "RotateThreadReadyQueue accepts the user range's ends");
    s_cur = -1;
    expect(sched_rotate_thread_ready_queue(0) == 0u, "priority 0 with no calling thread is a no-op");

    /* A suspended thread is not in the ready queue, so it is never the one rotated. */
    reset_sched();
    runner = mk(0x344, TH_RUNNING, 10);
    a = mk(0x345, TH_READY, 40);
    b = mk(0x346, TH_READY, 40);
    c = mk(0x347, TH_READY, 40);
    s_cur = runner;
    expect(sched_suspend_thread(0x345) == 0u, "suspend the first slot");
    expect(sched_rotate_thread_ready_queue(40) == 0u, "rotate");
    expect(pick_next() == c, "the first READY thread (B) was rotated; C follows");
    s_cur = -1;
}

/* The caller rotates its own priority while interrupts or dispatch are disabled: the switch waits,
 * and the caller goes behind its equals when a better thread interrupts it later (this runtime's
 * rule, not PSP-measured). MUTANT: do not note the rotation (to_back) -- the caller goes on first. */
static void test_rotation_while_switching_is_disabled_is_kept(void) {
    for (int dispatch = 0; dispatch <= 1; dispatch++) {
        reset_sched();
        int peer = mk(0x34a, TH_READY, 32), better = mk(0x34b, TH_WAIT_OBJ, 24);
        int caller = mk(0x34c, TH_RUNNING, 32);
        s_cur = caller;
        if (dispatch) s_dispatch_enabled = 0; else s_interrupts_enabled = 0;
        expect(sched_rotate_thread_ready_queue(0) == 0u && s_tcb[caller].state == TH_RUNNING,
               "a rotation while switching is disabled keeps the caller running");
        s_dispatch_enabled = s_interrupts_enabled = 1;
        sched_ready_at_back(&s_tcb[better]);
        sched_preempt();
        expect(s_tcb[caller].state == TH_READY && pick_next() == better, "a better thread interrupts later");
        s_tcb[better].state = TH_DORMANT;
        expect(pick_next() == peer, "the caller that rotated is behind its equal then");
        s_cur = -1;
    }
}

static void test_mixed_priorities(void) {
    reset_sched();
    int mid  = mk(0x200, TH_READY, 40);
    int p1   = mk(0x201, TH_READY, 20);
    int p2   = mk(0x202, TH_READY, 20);
    int low  = mk(0x203, TH_READY, 90);
    int blk  = mk(0x204, TH_WAIT_OBJ, 20);   /* best priority but blocked */
    for (int i = 0; i < 100; i++) {
        int got = pick_next();
        expect(got == p1 || got == p2,
               "only READY threads at the best priority are ever selected");
        expect(got != mid && got != low && got != blk,
               "worse-priority and blocked threads are never selected");
    }
}

static void test_sleeping_excluded(void) {
    reset_sched();
    int sleeper = mk(0x200, TH_WAIT_OBJ, 10);
    s_tcb[sleeper].sleeping = 1;
    s_tcb[sleeper].wait_obj = 0x200;   /* sceKernelSleepThread marker: waits on own uid */
    int other = mk(0x201, TH_READY, 60);
    for (int i = 0; i < 10; i++)
        expect(pick_next() == other, "sleeping thread is excluded despite best priority");
    sched_thread_wakeup(0x200);
    expect(s_tcb[sleeper].state == TH_READY, "wakeup readies the sleeping thread");
    expect(pick_next() == sleeper, "woken thread wins on priority");
}

static void test_blocked_excluded_until_wake(void) {
    reset_sched();
    int waiter = mk(0x200, TH_WAIT_OBJ, 10);
    s_tcb[waiter].wait_obj = 0xABCu;
    int other = mk(0x201, TH_READY, 60);
    for (int i = 0; i < 10; i++)
        expect(pick_next() == other, "object-blocked thread is excluded despite best priority");
    sched_wake(0xABCu);
    expect(pick_next() == waiter, "sched_wake readies the blocked thread and it wins on priority");
}

/* #303 device transfer channel (PSP-DMAC-002): the window lasts its guest-time
 * duration, not a scheduling decision. The owner, parked on the channel object, stays
 * parked while other threads run and the clock is short of the deadline, and is woken
 * at the first decision at or after it; with nobody else runnable the deadline is a wake
 * source of the idle scheduler. */
static void test_transfer_window_lasts_its_duration(void) {
    reset_sched();
    s_vtime_us = 1000u;
    int owner = mk(0x200, TH_RUNNING, 16);
    int other = mk(0x201, TH_READY, 32);
    s_cur = owner;
    expect(sched_transfer_begin(0xD0Au, 500u), "the running thread opens a 500 us transfer window");
    expect(!sched_transfer_begin(0xD0Bu, 1u), "only one transfer window is open at a time");
    s_tcb[owner].state = TH_WAIT_OBJ;   /* as sched_block_on leaves the owner */
    s_tcb[owner].wait_obj = 0xD0Au;
    s_cur = -1;
    uint32_t who = 0;
    expect(pick_next() == other, "a weaker ready thread gets the CPU while the transfer is pending");
    s_vtime_us = 1499u;
    expect(pick_next() == other && s_tcb[owner].state == TH_WAIT_OBJ,
           "one microsecond short of the deadline the owner is still blocked, however many decisions ran");
    expect(sched_transfer_pending(0xD0Au, &who) && who == 0x200u,
           "the window stays open and names its owner");
    s_vtime_us = 1500u;
    expect(pick_next() == owner, "at the deadline the window ends; the woken owner wins on priority");
    expect(!sched_transfer_pending(0xD0Au, NULL), "the ended window is no longer pending");

    reset_sched();
    s_vtime_us = 0u;
    int lone = mk(0x210, TH_RUNNING, 32);
    int parked = mk(0x211, TH_WAIT_OBJ, 16);
    s_tcb[parked].wait_obj = 0xABCu;
    s_cur = lone;
    expect(sched_transfer_begin(0xD0Au, 700u), "a lone thread opens a transfer window");
    s_tcb[lone].state = TH_WAIT_OBJ;
    s_tcb[lone].wait_obj = 0xD0Au;
    s_cur = -1;
    expect(pick_next() == -1, "with nobody else runnable the window does not end before its deadline");
    SchedIdleState idle = sched_classify_idle();
    expect(idle.soonest == 700u && !idle.unwakeable,
           "the open window's deadline is the idle scheduler's next wake");
    s_vtime_us = 700u;
    expect(pick_next() == lone, "at the deadline the lone owner is woken");
    expect(s_tcb[parked].state == TH_WAIT_OBJ, "ending the window wakes only its owner");
}

/* #303 (PSP-DMAC-002 b3): callers queued behind a pending transfer get the channel in
 * arrival order, whatever their priorities. At the deadline the oldest live waiter is
 * woken holding the channel reserved; the others stay blocked, and a reservation keeps
 * the channel pending until its holder begins. */
static void test_transfer_queue_is_arrival_order(void) {
    reset_sched();
    s_vtime_us = 0u;
    int owner = mk(0x200, TH_RUNNING, 16);
    int first = mk(0x201, TH_RUNNING, 28);   /* queued first, weaker */
    int second = mk(0x202, TH_RUNNING, 24);  /* queued second, stronger */
    int gone = mk(0x203, TH_RUNNING, 20);    /* queued before both, then terminated */
    s_cur = owner;
    expect(sched_transfer_begin(0xD0Au, 100u), "the owner opens the window");
    s_tcb[owner].state = TH_WAIT_OBJ;
    s_tcb[owner].wait_obj = 0xD0Au;
    const int order[3] = {gone, first, second};
    for (int k = 0; k < 3; k++) {
        s_cur = order[k];
        expect(sched_transfer_enqueue(0xD0Au), "a blocking caller joins the channel queue");
        expect(!sched_transfer_granted(0xD0Au), "a queued caller does not hold the channel");
        s_tcb[order[k]].state = TH_WAIT_OBJ;
        s_tcb[order[k]].wait_obj = 0xD0Au;
    }
    s_tcb[gone].state = TH_DORMANT;          /* terminated while it waited */
    s_cur = -1;
    s_vtime_us = 100u;
    expect(pick_next() == owner, "at the deadline the owner is woken");
    uint32_t who = 0;
    expect(sched_transfer_pending(0xD0Au, &who) && who == 0x201u,
           "the channel passes to the oldest live waiter, not the strongest");
    expect(s_tcb[first].state == TH_READY && s_tcb[second].state == TH_WAIT_OBJ,
           "only the waiter that now holds the channel is woken");
    s_tcb[owner].state = TH_DORMANT;
    expect(pick_next() == first, "the woken holder runs");
    s_cur = first;
    expect(sched_transfer_granted(0xD0Au), "the holder sees the channel reserved for it");
    s_cur = second;
    expect(!sched_transfer_begin(0xD0Au, 1u), "nobody else can begin while it is reserved");
    s_cur = first;
    expect(sched_transfer_begin(0xD0Au, 50u), "the holder begins its own transfer");
    s_tcb[first].state = TH_WAIT_OBJ;
    s_tcb[first].wait_obj = 0xD0Au;
    s_cur = -1;
    s_vtime_us = 150u;
    expect(pick_next() == second && s_tcb[first].state == TH_READY,
           "its window ends after its own duration and the next waiter is woken too");
    expect(sched_transfer_pending(0xD0Au, &who) && who == 0x202u,
           "the next queued waiter now holds the channel");
}

/* A thread terminated and restarted while it waited for the channel gives up its place: a
 * queued entry or a reservation under its UID would hand the channel to a thread, restarted at its
 * entry, that no longer waits for it, and the reservation would never end.
 * MUTANT: drop sched_transfer_forget from sched_release_thread_resources -- the channel passes to
 * the restarted thread and the later blocking caller is never granted it. */
static void test_transfer_forgets_a_terminated_waiter(void) {
    /* Queued behind an open window. */
    reset_sched();
    s_vtime_us = 0u;
    int owner = mk(0x200, TH_RUNNING, 16);
    uint32_t a_uid = sched_create_thread(0x9300u, 20, 0x1000u);
    expect(a_uid != 0u && sched_start_thread(a_uid, 0u, 0u) == 0u, "the waiter thread is started");
    int a = index_of_uid(a_uid);
    int b = mk(0x202, TH_RUNNING, 24);
    s_cur = owner;
    expect(sched_transfer_begin(0xD0Au, 100u), "the owner opens the window");
    s_tcb[owner].state = TH_WAIT_OBJ;
    s_tcb[owner].wait_obj = 0xD0Au;
    s_tcb[a].state = TH_RUNNING;
    s_cur = a;
    expect(sched_transfer_enqueue(0xD0Au), "the first blocking caller joins the queue");
    s_tcb[a].state = TH_WAIT_OBJ;
    s_tcb[a].wait_obj = 0xD0Au;
    s_cur = -1;
    expect(sched_terminate_thread(a_uid) == 0u, "another thread terminates the queued caller");
    expect(sched_start_thread(a_uid, 0u, 0u) == 0u, "and starts it again at its entry");
    s_cur = b;
    expect(sched_transfer_enqueue(0xD0Au), "a second blocking caller joins the queue");
    s_tcb[b].state = TH_WAIT_OBJ;
    s_tcb[b].wait_obj = 0xD0Au;
    s_cur = -1;
    s_vtime_us = 100u;
    (void)pick_next();
    uint32_t who = 0u;
    expect(sched_transfer_pending(0xD0Au, &who) && who == 0x202u,
           "at the deadline the channel passes to the caller still waiting, not the restarted one");
    expect(s_tcb[b].state == TH_READY, "the caller that now holds the channel is woken");

    /* Holding the reservation. */
    reset_sched();
    s_vtime_us = 0u;
    a_uid = sched_create_thread(0x9304u, 20, 0x1000u);
    expect(a_uid != 0u && sched_start_thread(a_uid, 0u, 0u) == 0u, "the holder thread is started");
    a = index_of_uid(a_uid);
    b = mk(0x212, TH_RUNNING, 24);
    s_tcb[a].state = TH_RUNNING;
    s_cur = a;
    expect(sched_transfer_enqueue(0xD0Au) && sched_transfer_granted(0xD0Au),
           "an idle channel is reserved for its first caller at once");
    s_cur = -1;
    expect(sched_terminate_thread(a_uid) == 0u, "another thread terminates the holder");
    expect(sched_start_thread(a_uid, 0u, 0u) == 0u, "and starts it again at its entry");
    (void)pick_next();
    s_cur = b;
    expect(sched_transfer_enqueue(0xD0Au) && sched_transfer_granted(0xD0Au),
           "the terminated holder's reservation ended: the next caller is granted the channel");
    expect(sched_transfer_begin(0xD0Au, 10u), "and begins its transfer");
    s_cur = -1;
}

static void test_dormant_excluded(void) {
    reset_sched();
    int dead = mk(0x200, TH_DORMANT, 1);
    (void)dead;
    int live = mk(0x201, TH_READY, 99);
    expect(pick_next() == live, "DORMANT thread is never selected even at best priority");
    s_tcb[live].state = TH_DORMANT;
    expect(pick_next() == -1, "no runnable threads yields -1");
}

static void test_current_becomes_nonrunnable(void) {
    reset_sched();
    int a = mk(0x200, TH_READY, 30);
    int b = mk(0x201, TH_READY, 30);
    int first = pick_next();
    s_tcb[first].state = TH_WAIT_OBJ;      /* previous winner blocks */
    int second = pick_next();
    expect(second == (first == a ? b : a), "selection moves off a thread that blocked");
    s_tcb[second].state = TH_WAIT_OBJ;
    expect(pick_next() == -1, "all blocked yields -1");
}

static void test_timed_wait_promotion(void) {
    reset_sched();
    int d = mk(0x200, TH_WAIT_DELAY, 30);
    s_tcb[d].wake = 100;
    s_vtime_us = 50;
    expect(pick_next() == -1, "delay not yet expired: nothing runnable");
    s_vtime_us = 100;
    expect(pick_next() == d, "expired delay promotes the thread to READY and selects it");
    expect(s_tcb[d].state == TH_RUNNING || s_tcb[d].state == TH_READY,
           "promoted thread is runnable");
}

/* Waits that expired since the last look are readied in the order of their deadlines.
 * MUTANT: take them in slot order -- the later deadline runs first. */
static void test_expired_waits_are_readied_by_deadline(void) {
    reset_sched();
    int late = mk(0x201, TH_WAIT_DELAY, 30), early = mk(0x202, TH_WAIT_DELAY, 30);
    s_tcb[late].wake = 200;
    s_tcb[early].wake = 100;
    s_vtime_us = 300;
    expect(pick_next() == early && s_tcb[late].state == TH_READY,
           "the wait with the earlier deadline is readied first, whatever its slot");
}

static void test_determinism(void) {
    reset_sched();
    mk(0x200, TH_READY, 30);
    mk(0x201, TH_READY, 30);
    mk(0x202, TH_READY, 45);
    mk(0x203, TH_WAIT_OBJ, 10);
    int seq1[8], seq2[8];
    for (int i = 0; i < 8; i++) seq1[i] = pick_and_requeue();
    for (int i = 0; i < 3; i++) s_tcb[i].ready_place = 0;   /* the same state again */
    s_ready_back = s_ready_front = 0;
    for (int i = 0; i < 8; i++) seq2[i] = pick_and_requeue();
    int same = 1;
    for (int i = 0; i < 8; i++) same &= (seq1[i] == seq2[i]);
    expect(same, "identical scheduler state produces identical decision sequences");
}

/* ---- preemption timer (#1296) -------------------------------------------------------
 * A weak thread busy in compiled code reaches sr_yield only once per TIMESLICE yield
 * points. When a stronger thread's delay runs out in between, the preemption timer ends
 * the slice, so the stronger thread runs at the next yield point, as the PSP's timer
 * interrupt would let it. The test drives the timer by hand: the clock is moved past the
 * deadline and the timer's check runs at that moment, which is what its host thread does.
 *
 * MUTANT: drop the sched_preempt_timer_arm() call at the switch-in in sched_run -- nothing
 *   is published, the slice runs to its count, and the stronger thread runs TIMESLICE
 *   yields late. MUTANT: compare priorities with <= in sched_preempt_timer_target_us() --
 *   the equal-priority waiter takes the CPU early and the second cell fails. */
enum {
    PT_WEAK_ENTRY = 0x09300000u,
    PT_WAITER_ENTRY = 0x09300100u,
    PT_YIELD_PC = 0x09300040u,
    PT_START_US = 1000u,
    PT_DELAY_US = 5000u,
    PT_DUE_AT_YIELD = 10u,
    PT_YIELDS = 3u * TIMESLICE
};
static int g_pt_waiter_priority, g_pt_by_count, g_pt_raced;
static unsigned g_pt_yield, g_pt_waiter_ran_at, g_pt_done;
static uint64_t g_pt_waiter_armed_ns;

static void preempt_timer_body(CpuState *s) {
    if (s_tcb[s_cur].entry == PT_WAITER_ENTRY) {
        sched_delay_current(PT_DELAY_US);
        g_pt_waiter_ran_at = g_pt_yield;
        g_pt_waiter_armed_ns = s_preempt_timer_at_ns;   /* what the timer holds for it */
        return;
    }
    uint32_t waiter = sched_create_thread(PT_WAITER_ENTRY, g_pt_waiter_priority, 0);
    sched_start_thread(waiter, 0, 0);
    sched_yield_current_behind_peers();    /* the waiter runs first and parks in its delay */
    for (g_pt_yield = 0; g_pt_yield < PT_YIELDS; g_pt_yield++) {
        if (g_pt_yield == PT_DUE_AT_YIELD) {
            set_host_us(PT_START_US + PT_DELAY_US + 1u);   /* the delay has run out */
            /* by_count: the slice reaches its count before the timer thread wakes */
            if (!g_pt_by_count) sched_preempt_timer_check(host_now_ns());
            /* raced: the runtime thread's own count, loaded before the timer's store of 1,
             * lands after it and overwrites it (#3983) */
            if (g_pt_raced)
                atomic_store_explicit(&sr_timeslice, TIMESLICE - (int32_t)g_pt_yield - 1,
                                      memory_order_relaxed);
        }
        SR_YIELD(s, PT_YIELD_PC);
    }
    g_pt_done = 1;
}

static int preempt_timer_stop(void) { return (int)g_pt_done; }

static unsigned preempt_timer_run(int waiter_priority, int by_count, int raced) {
    reset_sched();
    begin_clock_fixture(1, PT_START_US);
    s_preempt_timer_mode = SCHED_PREEMPT_TIMER_MANUAL;
    s_preempt_timer_at_ns = UINT64_MAX;
    s_preempt_timer_published = UINT64_MAX;
    g_pt_waiter_priority = waiter_priority;
    g_pt_by_count = by_count;
    g_pt_raced = raced;
    g_pt_yield = 0;
    g_pt_waiter_ran_at = UINT32_MAX;
    g_pt_waiter_armed_ns = 0u;
    g_pt_done = 0;
    g_test_body = preempt_timer_body;
    sr_sched_stop_requested = preempt_timer_stop;
    sched_run(PT_WEAK_ENTRY, 0u, 0u);   /* the weak thread runs at priority 32 */
    sr_sched_stop_requested = NULL;
    s_preempt_timer_mode = SCHED_PREEMPT_TIMER_OFF;
    s_preempt_timer_at_ns = UINT64_MAX;
    s_preempt_timer_published = UINT64_MAX;
    s_host_ns_fn = NULL;
    return g_pt_waiter_ran_at;
}

/* The same deadline during a long HLE call, which has no SR_YIELD: the timer sets sr_preempt_due
 * as well, the call polls it, and sched_preempt_point is the switch.
 *
 * MUTANT: drop the sr_preempt_due store in sched_preempt_timer_check -- the first cell's flag
 *   stays clear. MUTANT: drop scheduler_progress_time() in sched_preempt_point -- the expired wait
 *   is not promoted and the stronger thread runs after the call. MUTANT: drop the gate in
 *   sched_preempt_point -- the suspended cell re-publishes the spent deadline. MUTANT: drop the
 *   sched_preempt_timer_arm() call there -- the early-fire cell publishes nothing. */
enum { PP_CALL_START = 1u, PP_CALL_END = 2u };
static int g_pp_due_flag, g_pp_suspend, g_pp_early;
static uint64_t g_pp_republished_ns;

static void preempt_point_body(CpuState *s) {
    (void)s;
    if (s_tcb[s_cur].entry == PT_WAITER_ENTRY) {
        sched_delay_current(PT_DELAY_US);
        g_pt_waiter_ran_at = g_pt_yield;
        return;
    }
    uint32_t waiter = sched_create_thread(PT_WAITER_ENTRY, g_pt_waiter_priority, 0);
    sched_start_thread(waiter, 0, 0);
    sched_yield_current_behind_peers();
    uint32_t state = 0u;
    if (g_pp_suspend) state = sched_suspend_interrupts();
    g_pt_yield = PP_CALL_START;
    if (g_pp_early) {
        /* The timer ran out a moment before the guest clock reaches the deadline. */
        set_host_us(PT_START_US + PT_DELAY_US - 1u);
        s_preempt_timer_at_ns = UINT64_MAX;
    } else {
        set_host_us(PT_START_US + PT_DELAY_US + 1u);
        sched_preempt_timer_check(host_now_ns());
    }
    g_pp_due_flag = (int)atomic_load_explicit(&sr_preempt_due, memory_order_relaxed);
    sched_preempt_point();
    g_pp_republished_ns = s_preempt_timer_at_ns;
    g_pt_yield = PP_CALL_END;
    if (g_pp_suspend) sched_resume_interrupts(state);
    if (g_pp_early) set_host_us(PT_START_US + PT_DELAY_US + 1u);
    sched_delay_current(PT_DELAY_US * 2u);   /* the waiter gets its turn at the latest here */
    g_pt_done = 1;
}

static unsigned preempt_point_run(int waiter_priority, int suspend, int early) {
    reset_sched();
    begin_clock_fixture(1, PT_START_US);
    s_preempt_timer_mode = SCHED_PREEMPT_TIMER_MANUAL;
    s_preempt_timer_at_ns = UINT64_MAX;
    s_preempt_timer_published = UINT64_MAX;
    atomic_store_explicit(&sr_preempt_due, 0, memory_order_relaxed);
    g_pt_waiter_priority = waiter_priority;
    g_pp_suspend = suspend;
    g_pp_early = early;
    g_pp_due_flag = 0;
    g_pp_republished_ns = 0u;
    g_pt_yield = 0;
    g_pt_waiter_ran_at = UINT32_MAX;
    g_pt_done = 0;
    g_test_body = preempt_point_body;
    sr_sched_stop_requested = preempt_timer_stop;
    sched_run(PT_WEAK_ENTRY, 0u, 0u);
    sr_sched_stop_requested = NULL;
    s_preempt_timer_mode = SCHED_PREEMPT_TIMER_OFF;
    s_preempt_timer_at_ns = UINT64_MAX;
    s_preempt_timer_published = UINT64_MAX;
    s_host_ns_fn = NULL;
    return g_pt_waiter_ran_at;
}

/* A stalled guest must not stall the host window. The only thread polls in 50 us delays,
 * as a title's GE-lock wait does, for two host seconds: it blocks before its slice ends, so
 * sr_yield never runs. The scheduler loop still pumps the window at least once per display
 * period of host time.
 *
 * MUTANT: drop sched_pump_host_window() from the sched_run loop -- the window is pumped
 *   only from sr_yield, which this thread never reaches, and no pump happens at all. */
enum { HP_ENTRY = 0x09310000u, HP_START_US = 1000u, HP_DELAY_US = 50u, HP_RUN_US = 2000000u };
static int g_hp_done;
static void host_pump_body(CpuState *s) {
    (void)s;
    while (g_test_host_ns < (uint64_t)(HP_START_US + HP_RUN_US) * 1000u)
        sched_delay_current(HP_DELAY_US);
    g_hp_done = 1;
}
static int host_pump_stop(void) { return g_hp_done; }

static void test_waiting_guest_keeps_host_window_pumped(void) {
    reset_sched();
    begin_clock_fixture(1, HP_START_US);
    g_test_gui_on = 1;
    g_test_pump_last_ns = g_test_host_ns;
    g_hp_done = 0;
    g_test_body = host_pump_body;
    sr_sched_stop_requested = host_pump_stop;
    sched_run(HP_ENTRY, 0u, 0u);
    sr_sched_stop_requested = NULL;
    uint64_t tail = g_test_host_ns - g_test_pump_last_ns;
    if (tail > g_test_pump_max_gap_ns) g_test_pump_max_gap_ns = tail;
    const unsigned pumps = g_test_pumps;
    const uint64_t max_gap = g_test_pump_max_gap_ns;
    g_test_gui_on = 0;
    s_host_ns_fn = NULL;
    expect(g_hp_done == 1, "the polling thread ran its two host seconds");
    expect(pumps >= HP_RUN_US / 16684u,
           "a thread that only waits in short delays still gets the window pumped every display period");
    expect(max_gap <= SCHED_HOST_PUMP_PERIOD_NS + 2u * HP_DELAY_US * 1000u,
           "no gap between window pumps exceeds one display period plus one poll");
}

/* A quit seen while the only runnable thread holds the CPU (#1377): the window is pumped from
 * that thread's sr_yield, and the stop it raises is a scheduler rendezvous there, as a pause is.
 * sr_yield returns the lone runner to the scheduler, whose loop sees the stop and returns
 * without resuming it, so the driver's teardown runs at a scheduler boundary. The second run
 * suspends thread dispatch first, as a guest stuck in sceKernelSuspendDispatchThread does: the
 * stop is terminal and is honoured anyway.
 *
 * MUTANT: drop the stop check from sr_yield's switch decision -- with no other thread ready,
 *   sr_yield keeps the runner on the CPU and it runs on past the stop.
 * MUTANT: check s_dispatch_enabled before the stop again -- the second run never stops. */
enum { QS_ENTRY = 0x09320000u, QS_STOP_AT = 3, QS_CAP = 64 };
static int g_qs_yields, g_qs_stop, g_qs_ran_past_stop, g_qs_suspend_dispatch;
static void quit_stop_body(CpuState *s) {
    if (g_qs_suspend_dispatch) s_dispatch_enabled = 0;
    for (g_qs_yields = 0; g_qs_yields < QS_CAP; g_qs_yields++) {
        if (g_qs_stop) g_qs_ran_past_stop++;
        if (g_qs_yields == QS_STOP_AT) g_qs_stop = 1;   /* the close, seen before this yield */
        sr_yield(s);
    }
}
static int quit_stop_requested(void) { return g_qs_stop; }

static void test_stop_request_returns_a_lone_runner_to_the_scheduler(void) {
    for (int suspended = 0; suspended <= 1; suspended++) {
        reset_sched();
        begin_clock_fixture(1, 1000u);
        g_qs_yields = 0;
        g_qs_stop = 0;
        g_qs_ran_past_stop = 0;
        g_qs_suspend_dispatch = suspended;
        g_test_body = quit_stop_body;
        sr_sched_stop_requested = quit_stop_requested;
        sched_run(QS_ENTRY, 0u, 0u);
        sr_sched_stop_requested = NULL;
        s_dispatch_enabled = 1;
        s_host_ns_fn = NULL;
        expect(g_qs_stop == 1 && g_qs_yields == QS_STOP_AT,
               suspended ? "stop: with dispatch suspended the yield that saw the stop still "
                           "returned the runner to the scheduler for good"
                         : "stop: the lone runner's yield that saw the stop returned it to the "
                           "scheduler for good");
        expect(g_qs_ran_past_stop == 0,
               suspended ? "stop: with dispatch suspended no guest code ran after the stop"
                         : "stop: no guest code ran after the stop was raised");
    }
    g_qs_suspend_dispatch = 0;
}


/* The COSIM guest lane holds the scheduler (#2201). A cosim call's guest lane runs the game's
 * own export and refuses any import it reaches; its refusal and memory rollback are
 * process-wide, so no other thread or interrupt handler may run inside it. Here the lane's
 * thread has an equal-priority peer ready and VBLANK periods elapse at each yield. While held,
 * sr_yield switches to no other fiber and delivers no VBLANK, but guest time still follows the
 * host clock; the first yield after the lane switches to the peer and delivers what came due.
 *
 * MUTANT: drop the hold's early return in sr_yield -- the peer runs and VBLANKs are delivered
 *   inside the held lane. */
enum { GL_ENTRY = 0x09370000u, GL_PEER = 0x09370100u, GL_START_US = 1000u, GL_HELD_YIELDS = 6,
       GL_STEP_US = 20000u };
static int g_gl_peer_ran, g_gl_done;
static int g_gl_peer_ran_held, g_gl_peer_ran_after;
static unsigned g_gl_vblank_held, g_gl_vblank_after;
static uint64_t g_gl_vtime_before, g_gl_vtime_held;

static void guest_lane_body(CpuState *s) {
    if (s_tcb[s_cur].entry == GL_PEER) {
        g_gl_peer_ran++;
        return;
    }
    const uint32_t peer = sched_create_thread(GL_PEER, 32, 0x4000u);
    sched_start_thread(peer, 0u, 0u);
    const unsigned vblank_before = g_test_vblank_delivered;
    uint64_t host_us = GL_START_US;
    g_gl_vtime_before = s_vtime_us;
    sr_guest_lane_hold.uid = s_tcb[s_cur].uid;
    sr_guest_lane_hold.held = 1;
    for (int i = 0; i < GL_HELD_YIELDS; i++) {
        host_us += GL_STEP_US;            /* more than one display period per yield */
        set_host_us(host_us);
        sr_yield(s);
    }
    g_gl_peer_ran_held = g_gl_peer_ran;
    g_gl_vblank_held = g_test_vblank_delivered - vblank_before;
    g_gl_vtime_held = s_vtime_us;
    sr_guest_lane_hold.held = 0;
    sr_guest_lane_hold.uid = 0u;
    host_us += GL_STEP_US;
    set_host_us(host_us);
    sr_yield(s);
    g_gl_peer_ran_after = g_gl_peer_ran;
    g_gl_vblank_after = g_test_vblank_delivered - vblank_before;
    g_gl_done = 1;
}
static int guest_lane_stop(void) { return g_gl_done; }

static void test_guest_lane_hold_defers_switches_and_interrupts(void) {
    reset_sched();
    begin_clock_fixture(1, GL_START_US);
    g_gl_peer_ran = g_gl_done = 0;
    g_test_body = guest_lane_body;
    sr_sched_stop_requested = guest_lane_stop;
    sched_run(GL_ENTRY, 0u, 0u);
    sr_sched_stop_requested = NULL;
    sr_guest_lane_hold.held = 0;
    sr_guest_lane_hold.uid = 0u;
    s_host_ns_fn = NULL;
    expect(g_gl_done == 1, "guest lane: the lane's thread ran to the end");
    expect(g_gl_peer_ran_held == 0,
           "guest lane: no other thread runs while the lane holds the scheduler");
    expect(g_gl_vblank_held == 0u,
           "guest lane: no VBLANK is delivered while the lane holds the scheduler");
    expect(g_gl_vtime_held > g_gl_vtime_before,
           "guest lane: guest time still follows the host clock while held");
    expect(g_gl_peer_ran_after == 1,
           "guest lane: the first yield after the lane switches to the ready peer");
    expect(g_gl_vblank_after > 0u,
           "guest lane: the first yield after the lane delivers the VBLANKs that came due");
}

/* The three named stops (#2201), each in a child process because each ends the run: a fiber
 * switch inside a held lane (here the lane's thread blocks in a delay, which a lane cannot
 * reach since its imports are refused), a held lane that spins on a word only a ready peer
 * writes (it can never finish), and destroying the lane's thread while the lane is held (its
 * fiber never parks, so nothing can; the backstop covers anything that ever does).
 * Without the stops the switch would run another thread under the lane's refusal, and a
 * destroyed lane would leave its state set for every later import.
 *
 * MUTANT: drop the stop in switch_to_scheduler -- the child's lane blocks and runs on.
 * MUTANT: drop the backstop in sched_destroy_thread_coro -- the child destroys the lane's
 *   thread and runs on.
 * MUTANT: drop the held-yield bound in sr_yield -- the spinning child's lane never finishes;
 *   the child gives up at twice the bound and runs on. */
static const char *g_self_path;
static int g_glc_ran_on;
static void guest_lane_switch_body(CpuState *s) {
    (void)s;
    sr_guest_lane_hold.uid = s_tcb[s_cur].uid;
    sr_guest_lane_hold.held = 1;
    sched_delay_current(100u);
    sr_guest_lane_hold.held = 0;
    g_glc_ran_on = 1;
}
static int guest_lane_switch_stop(void) { return g_glc_ran_on; }

/* A held lane that waits for a ready peer: the flag it spins on is set only by the peer,
 * which the hold never runs. The child spins to twice the bound, so a missing bound shows as
 * the child running on rather than as a hang. */
enum { GL_SPIN_PEER = 0x09370200u };
static volatile int g_glc_peer_flag;
static unsigned g_glc_spins;
static void guest_lane_spin_body(CpuState *s) {
    if (s_tcb[s_cur].entry == GL_SPIN_PEER) {
        g_glc_peer_flag = 1;
        return;
    }
    const uint32_t peer = sched_create_thread(GL_SPIN_PEER, 32, 0x4000u);
    sched_start_thread(peer, 0u, 0u);
    sr_guest_lane_hold.uid = s_tcb[s_cur].uid;
    sr_guest_lane_hold.yields = 0u;
    sr_guest_lane_hold.held = 1;
    for (g_glc_spins = 0; !g_glc_peer_flag && g_glc_spins < 2u * SCHED_GUEST_LANE_YIELD_LIMIT;
         g_glc_spins++)
        sr_yield(s);
    sr_guest_lane_hold.held = 0;
    g_glc_ran_on = 1;
}
static int guest_lane_spin_stop(void) { return g_glc_ran_on; }

static void non_cb_sleep_test_body(CpuState *s);
static int guest_lane_child(const char *mode) {
    if (strcmp(mode, "switch") == 0) {
        reset_sched();
        begin_clock_fixture(0, 0u);
        g_test_body = guest_lane_switch_body;
        sr_sched_stop_requested = guest_lane_switch_stop;
        sched_run(GL_ENTRY, 0u, 0u);
        fprintf(stderr, "guest lane child: the held lane switched fibers and ran on\n");
        return 0;
    }
    if (strcmp(mode, "spin") == 0) {
        reset_sched();
        begin_clock_fixture(0, 0u);
        g_test_body = guest_lane_spin_body;
        sr_sched_stop_requested = guest_lane_spin_stop;
        sched_run(GL_ENTRY, 0u, 0u);
        fprintf(stderr, "guest lane child: the held lane spun %u yields and ran on\n",
                g_glc_spins);
        return 0;
    }
    if (strcmp(mode, "destroy") == 0) {
        reset_sched();
        const int lane = mk(0x240u, TH_RUNNING, 32);
        s_cur = lane;
        sr_guest_lane_hold.uid = s_tcb[lane].uid;
        sr_guest_lane_hold.held = 1;
        sched_destroy_thread_coro(&s_tcb[lane]);
        sr_guest_lane_hold.held = 0;
        fprintf(stderr, "guest lane child: the lane's thread was destroyed and the run went on\n");
        return 0;
    }
    if (strcmp(mode, "sleepwake") == 0) {
        /* One guest sleep and its wakeup, for test_sleep_and_wakeup_log_only_under_wakelog. */
        reset_sched();
        s_test_uid_next = 0x400u;
        const uint32_t tid = sched_create_thread(0x3000u, 16, 0x10000u);
        TCB *t = tcb_by_uid(tid);
        if (!t) return 2;
        sched_start_thread(tid, 0, 0);
        g_test_body = non_cb_sleep_test_body;
        const int idx = index_of_uid(tid);
        run_one_slice(idx);
        if (t->state != TH_WAIT_OBJ) return 3;
        sched_thread_wakeup(tid);
        run_one_slice(idx);
        if (t->state != TH_DORMANT) return 4;
        sched_terminate_thread(tid);
        return 0;
    }
    fprintf(stderr, "guest lane child: unknown mode %s\n", mode);
    return 2;
}

/* Runs this executable as `--guest-lane-child <mode>`; returns its exit code and its stderr. */
static int run_guest_lane_child(const char *mode, char *log, size_t log_size) {
    char out_path[512], command[2048];
    const char *tmp = getenv("TEMP") ? getenv("TEMP") : getenv("TMPDIR");
    snprintf(out_path, sizeof out_path, "%s/nk_sched_guest_lane_%s_%lu.txt", tmp ? tmp : ".",
             mode, (unsigned long)time(NULL));
    log[0] = '\0';
#ifdef _WIN32
    snprintf(command, sizeof command, "\"\"%s\" --guest-lane-child %s 2>\"%s\"\"", g_self_path,
             mode, out_path);
    const int code = system(command);
#else
    snprintf(command, sizeof command, "'%s' --guest-lane-child %s 2>'%s'", g_self_path, mode,
             out_path);
    const int status = system(command);
    const int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
    FILE *f = fopen(out_path, "rb");
    if (f) {
        const size_t n = fread(log, 1, log_size - 1u, f);
        log[n] = '\0';
        fclose(f);
    }
    remove(out_path);
    return code;
}

static void test_guest_lane_stops_by_name(void) {
    char log[8192];
    /* A lane entered with no current thread records uid 0, which every never-used TCB slot
     * also has: destroying such a slot (sched_create_thread's reuse path) is not the lane's
     * thread and must not stop the run. */
    reset_sched();
    sr_guest_lane_hold.uid = 0u;
    sr_guest_lane_hold.held = 1;
    TCB unused_slot;
    memset(&unused_slot, 0, sizeof unused_slot);
    sched_destroy_thread_coro(&unused_slot);
    sr_guest_lane_hold.held = 0;
    expect(1, "guest lane: destroying a never-used slot under a threadless lane is no stop");
    int code = run_guest_lane_child("switch", log, sizeof log);
    expect(code == 1 && strstr(log, "SR_COSIM_FATAL: a fiber switch inside the COSIM guest lane"),
           "guest lane: a fiber switch inside the held lane stops the run by name");
    code = run_guest_lane_child("spin", log, sizeof log);
    expect(code == 1 &&
               strstr(log, "SR_COSIM_FATAL: 200000 held yields without finishing (a wait on "
                           "another thread or an interrupt, which the hold defers) inside the "
                           "COSIM guest lane"),
           "guest lane: a held lane that waits on a peer stops by name instead of hanging");
    code = run_guest_lane_child("destroy", log, sizeof log);
    expect(code == 1 &&
               strstr(log, "SR_COSIM_FATAL: the lane's thread was destroyed inside the COSIM "
                           "guest lane"),
           "guest lane: destroying the held lane's thread stops the run by name");
}

/* A guest can sleep and wake threads every frame, so sched_thread_sleep and sched_thread_wakeup
 * write their DEBUG_SLEEP and DEBUG_WAKEUP lines only under SR_WAKELOG, as the sibling
 * sceKernelSleepThread logging does (hle_wakelog_on) and as sched_thread_sleep_cb already did.
 * Each run is a fresh child because the switch is read once per process.
 *
 * MUTANT: drop the sched_wakelog_on() test around either fprintf in sched.c -- the quiet run's
 *   stderr then holds the line. */
static void test_sleep_and_wakeup_log_only_under_wakelog(void) {
    char log[8192];
    pause_test_set_env("SR_WAKELOG", NULL);
    int code = run_guest_lane_child("sleepwake", log, sizeof log);
    expect(code == 0, "sleep and wake log: the child's sleep and wakeup complete");
    expect(strstr(log, "DEBUG_SLEEP") == NULL && strstr(log, "DEBUG_WAKEUP") == NULL,
           "sleep and wake log: no DEBUG_SLEEP or DEBUG_WAKEUP line without SR_WAKELOG");
    pause_test_set_env("SR_WAKELOG", "1");
    code = run_guest_lane_child("sleepwake", log, sizeof log);
    pause_test_set_env("SR_WAKELOG", NULL);
    expect(code == 0, "sleep and wake log: the child's sleep and wakeup complete under SR_WAKELOG");
    expect(strstr(log, "DEBUG_SLEEP: thread=0x") != NULL &&
               strstr(log, "DEBUG_WAKEUP: target=0x") != NULL,
           "sleep and wake log: SR_WAKELOG prints the DEBUG_SLEEP and DEBUG_WAKEUP lines");
}

/* Turbo guest time is a function of what the guest did, never of the host clock (#2037): two
 * identical runs must see the same timeline however fast the host ran them. The runner here
 * burns the same number of yields in every run while the host clock behind the seam moves by
 * a different amount per yield: frozen, a millisecond, and forty milliseconds (more than a
 * whole safety quantum).
 *
 * MUTANT: restore the out-of-band raise in sr_yield (sched_raise_interrupt(SCHED_INTR_VBLANK)
 *   when sr_vblank_quantum_due()) -- the forty-millisecond run delivers a VBLANK at every yield
 *   and its VBLANK count differs from the frozen run's. */
enum { HC_ENTRY = 0x09350000u, HC_YIELDS = 240, HC_RUNS = 3 };
static uint64_t g_hc_step_ns;
static void host_clock_body(CpuState *s) {
    for (int i = 0; i < HC_YIELDS; i++) {
        g_test_host_ns += g_hc_step_ns;   /* the host runs faster or slower; the guest does not */
        sr_yield(s);
    }
}

static void test_turbo_timeline_does_not_depend_on_the_host_clock(void) {
    static const uint64_t steps_ns[HC_RUNS] = { 0u, 1000000u, 40000000u };
    uint64_t vblanks[HC_RUNS], vtime[HC_RUNS];
    for (int run = 0; run < HC_RUNS; run++) {
        reset_sched();
        begin_clock_fixture(0, 1000u);
        g_hc_step_ns = steps_ns[run];
        g_test_body = host_clock_body;
        const uint64_t vbl0 = s_vbl_count;
        sched_run(HC_ENTRY, 0u, 0u);
        s_host_ns_fn = NULL;
        vblanks[run] = s_vbl_count - vbl0;
        vtime[run] = s_vtime_us;
    }
    expect(vblanks[0] > 0u, "host clock: the frozen run still delivered VBLANKs from guest time");
    for (int run = 1; run < HC_RUNS; run++) {
        expect(vblanks[run] == vblanks[0],
               "host clock: a run whose host clock moved delivered the same VBLANK count");
        expect(vtime[run] == vtime[0],
               "host clock: a run whose host clock moved ended at the same guest time");
    }
}

/* The deterministic clock (#2037) is the turbo virtual clock charged at the rate of the guest's
 * work: the same yields give the same guest time whatever the host did, and a slice stands for
 * SCHED_DET_SLICE_US of PSP time rather than turbo's flat 10 ms, so a guest that computes between
 * VBLANKs is not outrun by the display.
 *
 * MUTANT: charge the deterministic clock the turbo 10 ms in scheduler_progress_time -- the guest
 *   time is 100 times the work's and the "tracks the work" check fails.
 * MUTANT: read the host clock in the deterministic charge -- the three runs end at different
 *   guest times. */
static void test_deterministic_clock_charges_the_work_not_the_host(void) {
    static const uint64_t steps_ns[HC_RUNS] = { 0u, 1000000u, 40000000u };
    uint64_t vtime[HC_RUNS];
    uint64_t turbo_vtime = 0;
    for (int run = 0; run <= HC_RUNS; run++) {
        const int det = run < HC_RUNS;
        reset_sched();
        begin_clock_fixture(0, 1000u);
        s_det_clock = det;
        s_det_slice_us = SCHED_DET_SLICE_US_DEFAULT;
        g_hc_step_ns = det ? steps_ns[run] : 0u;
        g_test_body = host_clock_body;
        sched_run(HC_ENTRY, 0u, 0u);
        s_host_ns_fn = NULL;
        s_det_clock = 0;
        if (det) vtime[run] = s_vtime_us;
        else turbo_vtime = s_vtime_us;
    }
    for (int run = 1; run < HC_RUNS; run++)
        expect(vtime[run] == vtime[0],
               "deterministic clock: a run whose host clock moved ended at the same guest time");
    expect(vtime[0] >= (uint64_t)HC_YIELDS * SCHED_DET_SLICE_US_DEFAULT,
           "deterministic clock: guest time covers the slices the guest ran");
    expect(vtime[0] * 10u < turbo_vtime,
           "deterministic clock: a slice is charged far less than turbo's flat 10 ms");
}

/* Under the deterministic clock a running thread's slices are the only thing that moves guest
 * time while it runs (#2037): a thread that is asleep for 50 ms is not reached by jumping the
 * clock to its deadline at the runner's first yield, as turbo does, but by the runner's work.
 *
 * MUTANT: take the turbo jump to the nearest sleeper's deadline in sr_yield under the
 *   deterministic clock too -- the sleeper is woken by the jump, so "the sleeper is in its 50 ms
 *   delay before the measured yields" fails. (The span checks alone do not kill it: the jump
 *   happens in the warm-up yields, before the measurement starts.) */
enum { DJ_ROOT = 0x09360000u, DJ_SLEEPER = 0x09360100u, DJ_YIELDS = 40 };
static uint64_t g_dj_vtime_at_end;
static int g_dj_sleeper_asleep;
static void deterministic_jump_body(CpuState *s) {
    uint32_t entry = s_tcb[s_cur].entry;
    if (entry == DJ_SLEEPER) {
        sched_delay_current(50000u);
        return;
    }
    /* A sleeper STRONGER than the root (a lower number): it runs at the root's first yield and goes
     * to sleep, so the root is the only runnable thread and its yields reach the jump. */
    uint32_t sleeper = sched_create_thread(DJ_SLEEPER, 20, 0);
    sched_start_thread(sleeper, 0, 0);
    for (int i = 0; i < 4; i++) sr_yield(s);
    int idx = index_of_uid(sleeper);
    g_dj_sleeper_asleep = idx >= 0 && s_tcb[idx].state == TH_WAIT_DELAY;
    const uint64_t t0 = s_vtime_us;
    for (int i = 0; i < DJ_YIELDS; i++) sr_yield(s);
    g_dj_vtime_at_end = s_vtime_us - t0;
}

static void test_deterministic_clock_does_not_jump_to_a_sleepers_deadline(void) {
    uint64_t span[2];
    for (int det = 0; det <= 1; det++) {
        reset_sched();
        begin_clock_fixture(0, 1000u);
        s_det_clock = det;
        s_det_slice_us = SCHED_DET_SLICE_US_DEFAULT;
        g_test_body = deterministic_jump_body;
        g_dj_vtime_at_end = 0;
        g_dj_sleeper_asleep = 0;
        sched_run(DJ_ROOT, 0u, 0u);
        s_host_ns_fn = NULL;
        s_det_clock = 0;
        span[det] = g_dj_vtime_at_end;
        /* turbo has already jumped past the sleeper by now; only the deterministic clock leaves it asleep */
        if (det) expect(g_dj_sleeper_asleep, "the sleeper is in its 50 ms delay before the measured yields");
    }
    expect(span[0] >= 50000u, "turbo: the runner's yields jump to the sleeper's deadline (the old behaviour)");
    expect(span[1] > 0u && span[1] <= (uint64_t)DJ_YIELDS * SCHED_DET_SLICE_US_DEFAULT * 2u,
           "deterministic clock: the runner's slices move guest time by the work, not to the sleeper's deadline");
}

/* SR_DETERMINISTIC_CLOCK and SR_NOVBPACE choose the clock once, at the first read of either.
 * The deterministic clock is opt-in (#2037): a pad script or a frame-capture window alone keeps a
 * run on the clock it always had, because a recorded route, the showcase smoke and the oracle
 * recording are qualified under paced timing.
 *
 * MUTANT: switch the clock on for SR_PADSCRIPT or SR_FBSNAP_WINDOWS again -- the "alone" cells
 *   report a deterministic, unpaced run. */
static void test_clock_mode_follows_the_environment(void) {
    static const struct {
        const char *novbpace, *det, *padscript, *fbsnap, *slice;
        int paced, det_on;
        uint64_t slice_us;
        const char *what;
    } cases[] = {
        { NULL, NULL, NULL, NULL, NULL, 1, 0, 100, "play is paced" },
        { NULL, NULL, "route.pad", NULL, NULL, 1, 0, 100, "a pad script alone keeps the run paced" },
        { NULL, NULL, NULL, "100-107", NULL, 1, 0, 100, "a frame-capture window alone keeps the run paced" },
        { NULL, NULL, "route.pad", "100-107", NULL, 1, 0, 100, "a pad script and a capture window together stay paced" },
        { "", "", "route.pad", NULL, NULL, 1, 0, 100, "empty values count as unset" },
        { "0", NULL, "route.pad", NULL, NULL, 1, 0, 100, "an explicit paced mode stays paced" },
        { "1", NULL, "route.pad", NULL, NULL, 0, 0, 100, "an explicit turbo mode is turbo, not deterministic" },
        { NULL, "0", "route.pad", NULL, NULL, 1, 0, 100, "an explicit off stays paced" },
        { NULL, "1", NULL, NULL, NULL, 0, 1, 100, "an explicit on needs no script" },
        { NULL, "1", "route.pad", "100-107", NULL, 0, 1, 100, "an explicit on with a script is deterministic" },
        { "1", "1", NULL, NULL, NULL, 0, 1, 100, "on over turbo is the deterministic clock" },
        { NULL, "1", NULL, NULL, "250", 0, 1, 250, "the slice from the environment is the one charged" },
        { NULL, "0", NULL, NULL, "250", 1, 0, 100, "a slice with the clock off is ignored" },
    };
    const char *names[] = { "SR_NOVBPACE", "SR_DETERMINISTIC_CLOCK", "SR_PADSCRIPT", "SR_FBSNAP_WINDOWS",
                            "SR_DETERMINISTIC_SLICE_US" };
    char keep[5][256];
    int had[5];
    for (int i = 0; i < 5; i++) {
        const char *v = getenv(names[i]);
        had[i] = v != NULL;
        keep[i][0] = '\0';
        if (v) snprintf(keep[i], sizeof(keep[i]), "%s", v);
    }
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        pause_test_set_env("SR_NOVBPACE", cases[i].novbpace);
        pause_test_set_env("SR_DETERMINISTIC_CLOCK", cases[i].det);
        pause_test_set_env("SR_PADSCRIPT", cases[i].padscript);
        pause_test_set_env("SR_FBSNAP_WINDOWS", cases[i].fbsnap);
        pause_test_set_env("SR_DETERMINISTIC_SLICE_US", cases[i].slice);
        /* An empty cell must reach pace_setup as a set, empty value, not as an unset one:
         * otherwise "empty values count as unset" only repeats the unset cell.
         * MUTANT: treat an empty SR_DETERMINISTIC_CLOCK as on in sched_det_parse -- the empty
         *   cell reports a deterministic run (POSIX legs; the Windows CRT cannot hold ""). */
        if (pause_test_env_holds_empty()) {
            const char *const values[2] = { cases[i].novbpace, cases[i].det };
            const char *const keys[2] = { "SR_NOVBPACE", "SR_DETERMINISTIC_CLOCK" };
            for (int k = 0; k < 2; k++) {
                if (!values[k] || values[k][0]) continue;
                const char *seen = getenv(keys[k]);
                expect(seen != NULL && seen[0] == '\0',
                       "an empty environment cell is set to the empty string, not unset");
            }
        }
        s_pace_on = -1;
        s_det_clock = 0;
        s_det_slice_us = SCHED_DET_SLICE_US_DEFAULT;
        pace_setup();
        expect((s_pace_on > 0) == cases[i].paced && s_det_clock == cases[i].det_on &&
               s_det_slice_us == cases[i].slice_us, cases[i].what);
    }
    for (int i = 0; i < 5; i++) pause_test_set_env(names[i], had[i] ? keep[i] : NULL);
    s_pace_on = 0;
    s_det_clock = 0;
    s_det_slice_us = SCHED_DET_SLICE_US_DEFAULT;
}

/* The refusals: pace_setup exits on them, so the parser it calls is checked in-process.
 *
 * MUTANT: raise the slice bound (100000 -> 1000000), ignore the slice value, drop the
 *   SR_NOVBPACE=0 contradiction, or accept any SR_DETERMINISTIC_CLOCK text -- each makes one of
 *   the cells below fail. */
static void test_deterministic_clock_environment_is_validated(void) {
    static const struct {
        const char *novbpace, *det, *slice;
        int result, det_on;
        uint64_t slice_us;
        const char *what;
    } cases[] = {
        { NULL, NULL, NULL, SCHED_DET_OK, 0, 100, "unset is off" },
        { NULL, "", NULL, SCHED_DET_OK, 0, 100, "empty is off" },
        { NULL, "0", NULL, SCHED_DET_OK, 0, 100, "0 is off" },
        { NULL, "1", NULL, SCHED_DET_OK, 1, 100, "1 is on with the default slice" },
        { NULL, "1", "", SCHED_DET_OK, 1, 100, "an empty slice keeps the default" },
        { NULL, "1", "250", SCHED_DET_OK, 1, 250, "the slice value is used" },
        { NULL, "1", "1", SCHED_DET_OK, 1, 1, "the smallest slice is accepted" },
        { NULL, "1", "100000", SCHED_DET_OK, 1, 100000, "the largest slice is accepted" },
        { NULL, "1", "100001", SCHED_DET_BAD_SLICE, 0, 100, "a slice above the bound is refused" },
        { NULL, "1", "1000000", SCHED_DET_BAD_SLICE, 0, 100, "a slice far above the bound is refused" },
        { NULL, "1", "0", SCHED_DET_BAD_SLICE, 0, 100, "a zero slice is refused" },
        { NULL, "1", "-5", SCHED_DET_BAD_SLICE, 0, 100, "a negative slice is refused" },
        { NULL, "1", "12x", SCHED_DET_BAD_SLICE, 0, 100, "a slice with trailing text is refused" },
        { NULL, "1", "abc", SCHED_DET_BAD_SLICE, 0, 100, "a slice that is not a number is refused" },
        { NULL, "0", "abc", SCHED_DET_OK, 0, 100, "a slice is not read while the clock is off" },
        { "0", "1", NULL, SCHED_DET_CONTRADICTS_PACED, 0, 100, "on with SR_NOVBPACE=0 is refused" },
        { "1", "1", NULL, SCHED_DET_OK, 1, 100, "on with SR_NOVBPACE=1 is accepted" },
        { "", "1", NULL, SCHED_DET_OK, 1, 100, "on with SR_NOVBPACE empty is accepted" },
        { "0", "0", NULL, SCHED_DET_OK, 0, 100, "off with SR_NOVBPACE=0 is accepted" },
        { NULL, "2", NULL, SCHED_DET_BAD_CLOCK, 0, 100, "2 is refused" },
        { NULL, "yes", NULL, SCHED_DET_BAD_CLOCK, 0, 100, "yes is refused" },
        { NULL, "true", NULL, SCHED_DET_BAD_CLOCK, 0, 100, "true is refused" },
        { NULL, "1 ", NULL, SCHED_DET_BAD_CLOCK, 0, 100, "1 with a trailing space is refused" },
        { NULL, "01", NULL, SCHED_DET_BAD_CLOCK, 0, 100, "01 is refused" },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        int det_on = -1;
        uint64_t slice_us = SCHED_DET_SLICE_US_DEFAULT;
        int result = sched_det_parse(cases[i].novbpace, cases[i].det, cases[i].slice, &det_on, &slice_us);
        expect(result == cases[i].result && det_on == cases[i].det_on && slice_us == cases[i].slice_us,
               cases[i].what);
    }
}

/* Two threads that block and wake each other within their slices keep one thread always ready,
 * so neither sr_yield's slow path nor the idle loop runs. A third thread waits for the display.
 * Time still passes and the VBLANK arrives, paced and in turbo: a title's own PSMF player
 * stopped every VBLANK this way, for good (#286).
 *
 * MUTANT: drop scheduler_keep_time_at_dispatch() from sched_run -- the clock stands still, the
 *   display waiter never returns and the run reaches its cap. */
enum {
    PP_FIRST_ENTRY = 0x09340000u, PP_SECOND_ENTRY = 0x09340100u, PP_DISPLAY_ENTRY = 0x09340200u,
    PP_FIRST_OBJ = 0x09340300u, PP_SECOND_OBJ = 0x09340304u,
    PP_HOST_STEP_US = 1000u, PP_TURBO_ROUNDS = 8u * TIMESLICE, PP_PACED_ROUNDS = 200u
};
static unsigned g_pp_rounds, g_pp_cap;
static int g_pp_display_returned;
static uint32_t g_pp_display_uid;
static void ping_pong_body(CpuState *s) {
    (void)s;
    uint32_t entry = s_tcb[s_cur].entry;
    if (entry == PP_DISPLAY_ENTRY) {
        g_pp_display_uid = s_tcb[s_cur].uid;
        sched_wait_vblank_start();
        g_pp_display_returned = 1;
        return;
    }
    if (entry != PP_FIRST_ENTRY && entry != PP_SECOND_ENTRY) {   /* the root starts the three */
        static const uint32_t entries[] = { PP_DISPLAY_ENTRY, PP_FIRST_ENTRY, PP_SECOND_ENTRY };
        for (size_t i = 0; i < sizeof(entries) / sizeof(entries[0]); i++)
            sched_start_thread(sched_create_thread(entries[i], 32, 0), 0, 0);
        return;
    }
    uint32_t mine = entry == PP_FIRST_ENTRY ? PP_FIRST_OBJ : PP_SECOND_OBJ;
    uint32_t theirs = entry == PP_FIRST_ENTRY ? PP_SECOND_OBJ : PP_FIRST_OBJ;
    for (;;) {
        g_pp_rounds++;
        set_host_us(g_test_host_ns / 1000ull + PP_HOST_STEP_US);
        sched_wake(theirs);
        sched_block_on(mine);
    }
}
static int ping_pong_stop(void) { return g_pp_display_returned || g_pp_rounds >= g_pp_cap; }

static void test_threads_that_never_idle_still_reach_the_next_vblank(void) {
    for (int paced = 0; paced <= 1; paced++) {
        reset_sched();
        begin_clock_fixture(paced, 1000u);
        g_pp_rounds = 0;
        g_pp_cap = paced ? PP_PACED_ROUNDS : PP_TURBO_ROUNDS;
        g_pp_display_returned = 0;
        g_pp_display_uid = 0u;
        g_test_update_waits = 0u;
        g_test_update_waits_uid = 0u;
        g_test_update_waits_blocked = -1;
        g_test_body = ping_pong_body;
        sr_sched_stop_requested = ping_pong_stop;
        sched_run(0x09340400u, 0u, 0u);
        sr_sched_stop_requested = NULL;
        s_host_ns_fn = NULL;
        expect(g_pp_rounds > 1u, "ping-pong: the two threads ran each other");
        /* The display wait tells late pad sampling's hook (sr_enhancement_update_waits) that the
         * waiting thread's update is done: once, from that thread, before it is registered as a
         * VBLANK waiter. The ping-pong threads never wait for the display and never reach it. */
        expect(g_test_update_waits == 1u && g_pp_display_uid != 0u &&
                   g_test_update_waits_uid == g_pp_display_uid && g_test_update_waits_blocked == 0,
               "ping-pong: the display wait reached the update-waits hook once, from its thread, "
               "before it blocked");
        expect(g_pp_display_returned,
               paced ? "ping-pong: paced, the display waiter got its VBLANK with a thread always "
                       "ready"
                     : "ping-pong: turbo, the display waiter got its VBLANK with a thread always "
                       "ready");
    }
}

/* A stop raised in the scheduler's own pass is honoured before any thread gets a fresh slice
 * (#1377): here a pause whose presenter takes the quit and ends the pause (a quit while paused
 * when the guest has an exit callback to run would do the same, but this run's stop is due at
 * once). The guest thread must not run.
 *
 * MUTANT: drop the stop check before the switch-in in sched_run -- the entry thread runs one
 *   slice after the stop. */
enum { QP_ENTRY = 0x09330000u };
static int g_qp_runs;
static void quit_pause_body(CpuState *s) {
    (void)s;
    g_qp_runs++;
}

static void test_stop_raised_in_a_pause_resumes_no_thread(void) {
    pause_test_reset(1, 2000u);
    g_qp_runs = 0;
    g_pause_test_resume_after = 1;      /* the presenter ends the pause on its first frame */
    g_pause_test_stop_after_frame = 1;  /* and raises the stop in that same frame */
    sr_sched_stop_requested = pause_test_stop_requested;
    expect(sched_pause_request(SR_PAUSE_SRC_SCRIPT) == SR_PAUSE_ACCEPTED,
           "stop in pause: the pause request is accepted before the quit");
    g_test_body = quit_pause_body;
    sched_run(QP_ENTRY, 0u, 0u);
    sr_sched_stop_requested = NULL;
    sr_sched_pause_host = NULL;
    s_host_ns_fn = NULL;
    expect(g_pause_test_frame_calls == 1 && g_pause_test_stop == 1,
           "stop in pause: the presenter ran one frame and raised the stop");
    expect(g_qp_runs == 0,
           "stop in pause: no thread got a slice after a pause that ended with the stop due");
}

/* The module-start thread sched_run creates takes the module's declared
 * module_start_thread_parameter (uOFW modulemgr.c _StartModule), here {0x20, 0x400,
 * 0x80000000} as a retail main module declares it, and the module's gp when the driver seeded
 * none. Without a record it keeps the 256 KiB default stack.
 *
 * MUTANT: create the root as sched_create_thread(entry, 32, 0) again -- the thread reports a
 *   0x40000 stack, attribute 0 and no name, and the 0x400 assertions fail. */
enum { MST_ENTRY = 0x09320000u };
static SrThreadInfo g_mst_info;
static uint32_t g_mst_gp;
static int g_mst_done;
static void module_start_param_body(CpuState *s) {
    g_mst_gp = s->r[28];
    expect(sched_thread_info(0u, &g_mst_info) == 0, "the module-start thread reports its status");
    g_mst_done = 1;
}
static int module_start_param_stop(void) { return g_mst_done; }

static int run_module_start_thread(void) {
    reset_sched();
    memset(&g_mst_info, 0, sizeof(g_mst_info));
    g_mst_gp = 0u;
    g_mst_done = 0;
    if (s_cpu) s_cpu->r[28] = 0u;
    g_test_body = module_start_param_body;
    sr_sched_stop_requested = module_start_param_stop;
    const int rc = sched_run(MST_ENTRY, 0u, 0u);
    sr_sched_stop_requested = NULL;
    return rc;
}

static void test_module_start_thread_uses_declared_parameters(void) {
    sched_set_module_start_thread(0x20, 0x400u, 0x80000000u, "SceModmgrStart", 0x08c98d00u);
    run_module_start_thread();
    expect(g_mst_done == 1, "the module-start thread ran");
    expect(g_mst_info.stackSize == 0x400u,
           "the module-start thread's stack is the declared 0x400 bytes, not 0x40000");
    expect(g_mst_info.initPriority == 0x20u, "the module-start thread has the declared priority");
    expect(g_mst_info.attr == 0x80000000u, "the module-start thread has the declared attribute");
    expect(strcmp(g_mst_info.name, "SceModmgrStart") == 0, "the module-start thread is named");
    expect(g_mst_gp == 0x08c98d00u && g_mst_info.gpReg == 0x08c98d00u,
           "the module-start thread starts with the module's gp when the driver seeded none");
    expect(g_mst_info.stack >= SR_STACK_ARENA_CEIL - 0x400u,
           "the 0x400-byte stack takes only the top of the arena");

    sched_set_module_start_thread(32, 0u, 0u, NULL, 0u);
    run_module_start_thread();
    expect(g_mst_done == 1 && g_mst_info.stackSize == 0x40000u && g_mst_info.initPriority == 32u &&
               g_mst_info.attr == 0u && g_mst_gp == 0u,
           "with no module record the module-start thread keeps priority 32 and the 256 KiB stack");
}

/* A module record whose start thread cannot be created (a stack no free range holds) stops the
 * run by name before any thread runs, and sched_run reports it so the driver exits nonzero.
 * MUTANT: drop the t0 check in sched_run -- the NULL TCB is written and the selftest crashes.
 * MUTANT: return 0 from the failed create -- the driver would end the run as a clean exit. */
static void test_module_start_thread_create_failure_stops_by_name(void) {
    sched_set_module_start_thread(32, 0x10000000u, 0u, NULL, 0u);   /* 256 MiB */
    const int rc = run_module_start_thread();
    expect(g_mst_done == 0 && s_ntcb == 0 && s_cur == -1,
           "a module-start thread that cannot be created stops the run with no thread");
    expect(rc == SCHED_RUN_NO_ENTRY_THREAD,
           "sched_run reports the module-start thread it could not create (nonzero)");
    sched_set_module_start_thread(32, 0u, 0u, NULL, 0u);
}

/* #3382: a run that ends because nothing can be woken says how. Every thread ended and every
 * waiting thread asleep both end it as before (sched_run returns 0); a thread waiting on an
 * object nothing can signal is a GUEST_DEADLOCK, which sched_run reports so the driver ends
 * the run with a failure status instead of a clean exit.
 * MUTANT: return 0 instead of run_status from sched_run -- the deadlock run looks clean.
 * MUTANT: count a sleeping thread as a deadlock in sched_classify_end -- the asleep run fails.
 * MUTANT: count a join wait as asleep -- the mixed table reads asleep. */
enum { END_ENTRY = 0x09330000u, END_OBJECT = 0x00777001u };
static void end_returns_body(CpuState *s) { (void)s; }
static void end_sleeps_body(CpuState *s) { (void)s; (void)sched_thread_sleep(); }
static void end_blocks_body(CpuState *s) { (void)s; sched_block_on(END_OBJECT); }

static int run_to_end(TestBody body) {
    reset_sched();
    g_test_body = body;
    return sched_run(END_ENTRY, 0u, 0u);
}

static void test_a_run_nothing_can_wake_names_how_it_ends(void) {
    int rc = run_to_end(end_returns_body);
    SchedEndState end = sched_classify_end();
    expect(rc == 0 && end.kind == SCHED_END_THREADS_ENDED && end.waiting == 0,
           "a run whose every thread ended is GUEST_THREADS_ENDED and returns 0");

    rc = run_to_end(end_sleeps_body);
    end = sched_classify_end();
    expect(rc == 0 && end.kind == SCHED_END_THREADS_ASLEEP && end.waiting == 1 && end.asleep == 1,
           "a run whose last thread sleeps forever is GUEST_THREADS_ASLEEP and returns 0");

    rc = run_to_end(end_blocks_body);
    end = sched_classify_end();
    expect(end.kind == SCHED_END_DEADLOCK && end.waiting == 1 && end.asleep == 0,
           "a thread waiting on an object nothing can signal is a GUEST_DEADLOCK");
    expect(rc == SCHED_RUN_GUEST_DEADLOCK,
           "sched_run reports the deadlock, so the driver ends the run with a failure status");

    /* The table alone decides: one sleeper beside an object wait, or beside a thread waiting
     * for another's end, is a deadlock; sleepers alone are asleep; nothing waiting has ended. */
    reset_sched();
    s_ntcb = 3;
    s_tcb[0].state = TH_WAIT_OBJ; s_tcb[0].sleeping = 1;
    s_tcb[0].uid = s_tcb[0].wait_obj = 1u;
    s_tcb[1].state = TH_WAIT_OBJ; s_tcb[1].wait_obj = END_OBJECT; s_tcb[1].uid = 2u;
    s_tcb[2].state = TH_DORMANT;
    end = sched_classify_end();
    expect(end.kind == SCHED_END_DEADLOCK && end.waiting == 2 && end.asleep == 1,
           "a sleeper beside an object wait is a deadlock");
    s_tcb[1].sleeping = 1; s_tcb[1].join_waiting = 1;
    end = sched_classify_end();
    expect(end.kind == SCHED_END_DEADLOCK && end.asleep == 1,
           "a wait for another thread's end is not a sleep");
    s_tcb[1].join_waiting = 0;
    end = sched_classify_end();
    expect(end.kind == SCHED_END_DEADLOCK && end.asleep == 1,
           "a sleeping callback blocked on another object is not a sleep");
    s_tcb[1].wait_obj = s_tcb[1].uid;
    end = sched_classify_end();
    expect(end.kind == SCHED_END_THREADS_ASLEEP && end.asleep == 2, "two sleepers are asleep");
    s_tcb[0].state = TH_DORMANT; s_tcb[1].state = TH_DORMANT;
    end = sched_classify_end();
    expect(end.kind == SCHED_END_THREADS_ENDED && end.waiting == 0, "nothing waiting has ended");
    reset_sched();
}

/* #5926: when every thread has an untimed wait, an enabled VBLANK handler of the game can still
 * ready one, so the run goes on for a fixed number of guest VBLANKs on which a handler ran and no
 * thread became ready; then it ends by name as before. The count starts when nothing else is ahead,
 * and again each time a thread runs. The same on the turbo, the deterministic and the paced clock.
 * MUTANT: leave handler_can_wake out of unwakeable -- the first case ends as a deadlock.
 * MUTANT: drop the limit -- the case with a handler that does nothing never ends.
 * MUTANT: let the count run while an alarm is ahead -- the alarm more than a second away ends its run
 *   on the paced clock, and the handler gets fewer VBLANKs after the alarm on every clock.
 * MUTANT: do not start the count again for a thread that the clock's jump made ready -- the handler
 *   gets one VBLANK too few after a VBLANK wait on the turbo and the deterministic clock; with the
 *   mutant above as well, the thread that slept 70 times ends in a deadlock there. */
enum { VHW_TURBO, VHW_DETERMINISTIC, VHW_PACED, VHW_CLOCKS };
enum { VHW_HANDLER = 0x09331000u, VHW_VBLANK_US = 16684u, VHW_SLEEPS = 70, VHW_SLEEP_US = 30000u };
static unsigned g_vhw_woken, g_vhw_calls_at_alarm, g_vhw_calls_at_wait;
static uint32_t g_vhw_alarm_us;
static int g_vhw_alarm_tells_handler, g_vhw_sleeps, g_vhw_wait_vblank;
static void vhw_body(CpuState *s) {
    if (s_cur < 0) {   /* the alarm's handler: wakes nobody itself, no re-arm */
        g_vhw_calls_at_alarm = g_test_handler_calls;
        if (g_vhw_alarm_tells_handler) g_test_handler_wake_obj = END_OBJECT;
        s->r[2] = 0u;
        return;
    }
    if (g_vhw_alarm_us) (void)sched_alarm_set(g_vhw_alarm_us, VHW_HANDLER + 0x10u, 0u);
    for (int i = 0; i < g_vhw_sleeps; i++) sched_delay_current(VHW_SLEEP_US);
    if (g_vhw_wait_vblank) (void)sched_wait_vblank_cb(1);
    g_vhw_calls_at_wait = g_test_handler_calls;
    for (int i = 0; i < 3; i++) {
        sched_block_on(END_OBJECT);
        g_vhw_woken++;
    }
}

static int vhw_run(int clock, uint32_t handler, int wake_at) {
    reset_sched();
    if (clock == VHW_PACED) begin_clock_fixture(1, 0u);
    s_det_clock = clock == VHW_DETERMINISTIC;
    g_test_body = vhw_body;
    g_vhw_woken = g_vhw_calls_at_alarm = 0u;
    g_test_vblank_handler = handler;
    g_test_handler_wake_at = wake_at;
    g_test_handler_wake_at_obj = END_OBJECT;
    const int rc = sched_run(END_ENTRY, 0u, 0u);
    g_test_handler_wake_at = 0;
    s_det_clock = 0;
    return rc;
}

static void test_a_vblank_handler_may_still_wake_a_waiting_thread(void) {
    for (int clock = 0; clock < VHW_CLOCKS; clock++) {
        int rc = vhw_run(clock, VHW_HANDLER, 1);
        expect(rc == 0 && g_vhw_woken == 3u && sched_classify_end().kind == SCHED_END_THREADS_ENDED,
               "a thread only a VBLANK handler signals runs on each time, and the run ends clean");
        rc = vhw_run(clock, VHW_HANDLER, SCHED_IDLE_HANDLER_VBLANK_LIMIT - 1);
        expect(rc == 0 && g_vhw_woken == 3u,
               "a handler that signals just inside the limit wakes its thread, and each wake "
               "starts the count again");

        rc = vhw_run(clock, VHW_HANDLER, 0);
        const uint64_t end_us = s_vtime_us;
        const unsigned calls = g_test_handler_calls;   /* paced: one pass at the start delivers two */
        expect(rc == SCHED_RUN_GUEST_DEADLOCK && g_vhw_woken == 0u &&
                   (calls == SCHED_IDLE_HANDLER_VBLANK_LIMIT ||
                    (clock == VHW_PACED && calls == SCHED_IDLE_HANDLER_VBLANK_LIMIT + 1u)),
               "a VBLANK handler that wakes nobody: a deadlock by name, after the limit");
        rc = vhw_run(clock, VHW_HANDLER, 0);
        expect(rc == SCHED_RUN_GUEST_DEADLOCK && s_vtime_us == end_us && g_test_handler_calls == calls,
               "a second run ends at the same guest time, after the same VBLANKs");

        /* An alarm that readies nobody passes on the way: the handler still gets its VBLANKs, and
         * the run still ends when it wakes nobody either. */
        g_vhw_alarm_us = 10u * VHW_VBLANK_US;
        rc = vhw_run(clock, VHW_HANDLER, SCHED_IDLE_HANDLER_VBLANK_LIMIT - 1);
        expect(rc == 0 && g_vhw_woken == 3u,
               "an alarm that wakes nobody does not end the run ahead of the VBLANK handler");
        rc = vhw_run(clock, VHW_HANDLER, 0);
        const unsigned after_alarm = g_test_handler_calls - g_vhw_calls_at_alarm;
        expect(rc == SCHED_RUN_GUEST_DEADLOCK && g_vhw_woken == 0u &&
                   after_alarm >= SCHED_IDLE_HANDLER_VBLANK_LIMIT &&
                   after_alarm <= SCHED_IDLE_HANDLER_VBLANK_LIMIT + 1u,
               "the handler's limit starts when the alarm is over (a pass can deliver two VBLANKs)");

        /* An alarm further away than the limit, which only tells the VBLANK handler to signal. */
        g_vhw_alarm_us = 1500000u;
        g_vhw_alarm_tells_handler = 1;
        rc = vhw_run(clock, VHW_HANDLER, 1000);
        expect(g_vhw_woken == 1u && s_vtime_us > g_vhw_alarm_us,
               "a VBLANK handler still wakes a thread after an alarm more than a second away");
        expect(rc == SCHED_RUN_GUEST_DEADLOCK, "and the run ends by name when it signals no more");
        g_vhw_alarm_tells_handler = 0;
        g_vhw_alarm_us = 0u;

        /* The clock's jump over a sleep makes the thread ready too: it ran, so the count is new. */
        g_vhw_sleeps = VHW_SLEEPS;
        rc = vhw_run(clock, VHW_HANDLER, 10);
        expect(rc == 0 && g_vhw_woken == 3u,
               "a thread that slept often still waits for the VBLANK handler with the whole limit");
        g_vhw_sleeps = 0;

        /* The jump to the VBLANK a thread waits for delivers it to the handler as well, before the
         * thread runs: it is not one of the handler's limit. */
        g_vhw_wait_vblank = 1;
        g_vhw_alarm_us = 2000u;
        rc = vhw_run(clock, VHW_HANDLER, 0);
        expect(rc == SCHED_RUN_GUEST_DEADLOCK &&
                   g_test_handler_calls - g_vhw_calls_at_wait >= SCHED_IDLE_HANDLER_VBLANK_LIMIT,
               "a VBLANK that readied a thread is not one of the handler's limit");
        g_vhw_alarm_us = 0u;
        g_vhw_wait_vblank = 0;

        rc = vhw_run(clock, 0u, 0);
        expect(rc == SCHED_RUN_GUEST_DEADLOCK && s_vbl_count <= 2u,
               "with no enabled handler the deadlock ends the run at once, as before");
    }

    reset_sched();
    s_tcb[mk(0x3480u, TH_WAIT_OBJ, 32)].wait_obj = END_OBJECT;
    s_tcb[0].wake = SCHED_WAIT_FOREVER;
    expect(sched_classify_idle().unwakeable, "an untimed object wait alone is unwakeable");
    g_test_vblank_handler = VHW_HANDLER;
    expect(!sched_classify_idle().unwakeable, "an enabled VBLANK handler may still wake it");
    s_interrupts_enabled = 0;
    expect(sched_classify_idle().unwakeable, "not with the CPU's interrupts off");
    s_interrupts_enabled = 1;
    s_cpu->flow_kind = SR_FLOW_FATAL;
    expect(sched_classify_idle().unwakeable, "not after a handler stopped the run");
    s_cpu->flow_kind = 0u;
    s_tcb[0].state = TH_DORMANT;
    expect(sched_classify_idle().unwakeable, "a handler keeps no run alive once no thread waits");
    reset_sched();
}

/* A virtual clock's jump that ends a suspended thread's delay leaves it ready and still suspended
 * (#4083). Nothing can resume it, so the run is a GUEST_DEADLOCK with a failure status, whether or
 * not another thread waits for it, on the turbo and the deterministic clock alike.
 * MUTANT: count only the wait states in sched_classify_end -- the run with no other thread reads
 * as ended and returns 0. */
enum { SUSPENDED_ENTRY = 0x09330100u };
static int g_susp_join;
static void end_suspended_body(CpuState *s) {
    (void)s;
    if (s_tcb[s_cur].entry == SUSPENDED_ENTRY) {
        sched_delay_current(19005u);
        return;
    }
    const uint32_t uid = sched_create_thread(SUSPENDED_ENTRY, 16, 0);
    sched_start_thread(uid, 0, 0);
    sched_preempt();                       /* the stronger thread runs and starts its delay */
    (void)sched_suspend_thread(uid);
    if (g_susp_join) sched_block_on(uid);
}

static void test_a_suspended_thread_nothing_resumes_is_a_deadlock(void) {
    const int saved_det = s_det_clock;
    for (int i = 0; i < 4; i++) {
        reset_sched();
        begin_clock_fixture(0, 0u);
        s_det_clock = i & 1;
        g_susp_join = i >> 1;
        g_test_body = end_suspended_body;
        const int rc = sched_run(END_ENTRY, 0u, 0u);
        const SchedEndState end = sched_classify_end();
        s_host_ns_fn = NULL;
        const int idx = index_of_uid(0x111u);
        expect(idx >= 0 && s_tcb[idx].state == TH_READY && s_tcb[idx].suspended,
               "the jump ends the suspended thread's delay");
        expect(rc == SCHED_RUN_GUEST_DEADLOCK && end.kind == SCHED_END_DEADLOCK &&
                   end.waiting == 1 + g_susp_join,
               g_susp_join ? "a thread waiting for a suspended thread's end is a GUEST_DEADLOCK"
                           : "a suspended thread nothing can resume is a GUEST_DEADLOCK");
    }
    s_det_clock = saved_det;
}

/* The idle rules of #4083 and #5926 together: a thread that is ready but suspended waits for a
 * resume, which a VBLANK or an alarm handler may make, the first within its limit.
 * MUTANT: count only the wait states in sched_classify_idle -- the suspended thread's run ends as a
 *   deadlock before a handler resumes it.
 * MUTANT: count only the wait states in sched_idle_wait -- the alarm runs at the next VBLANK, up to a
 *   display period late. */
enum { IRT_ROOT = 0x09350000u, IRT_SUSPENDED = 0x09350100u, IRT_ALARM = 0x09350200u,
       IRT_VBLANK_US = 16684u };
static int g_irt_done, g_irt_alarms, g_irt_alarm_resumes;
static uint32_t g_irt_alarm_us = 5u * IRT_VBLANK_US;
static uint64_t g_irt_alarm_due, g_irt_alarm_ran;
static void irt_suspended_body(CpuState *s) {
    if (s_cur < 0) {
        g_irt_alarms++;
        g_irt_alarm_ran = s_vtime_us;
        if (g_irt_alarm_resumes) (void)sched_resume_thread(g_irt_uid);
        s->r[2] = 0u;
        return;
    }
    if (s_tcb[s_cur].entry == IRT_SUSPENDED) { g_irt_done = 1; return; }
    g_irt_uid = sched_create_thread(IRT_SUSPENDED, 60, 0);
    sched_start_thread(g_irt_uid, 0, 0);
    (void)sched_suspend_thread(g_irt_uid);
    g_irt_alarm_due = s_vtime_us + g_irt_alarm_us;
    if (g_irt_alarm_resumes) (void)sched_alarm_set(g_irt_alarm_us, IRT_ALARM, 0u);
}
static int irt_run(int clock, uint32_t handler, int resume_at) {
    reset_sched();
    if (clock == VHW_PACED) begin_clock_fixture(1, 0u);
    s_det_clock = clock == VHW_DETERMINISTIC;
    g_test_body = irt_suspended_body;
    g_irt_done = g_irt_alarms = 0;
    g_test_vblank_handler = handler;
    g_test_handler_resume_at = resume_at;
    const int rc = sched_run(IRT_ROOT, 0u, 0u);
    g_test_handler_resume_at = 0;
    s_det_clock = 0;
    return rc;
}

static void test_a_handler_may_resume_a_suspended_thread(void) {
    for (int clock = 0; clock < VHW_CLOCKS; clock++) {
        g_irt_alarm_resumes = 0;
        int rc = irt_run(clock, VHW_HANDLER, 3);
        expect(rc == 0 && g_irt_done, "a VBLANK handler may still resume the only thread left");
        rc = irt_run(clock, VHW_HANDLER, 0);
        expect(rc == SCHED_RUN_GUEST_DEADLOCK && !g_irt_done &&
                   g_test_handler_calls >= SCHED_IDLE_HANDLER_VBLANK_LIMIT &&
                   g_test_handler_calls <= SCHED_IDLE_HANDLER_VBLANK_LIMIT + 1u,
               "a handler that resumes nobody: a deadlock by name, after the limit");
        g_irt_alarm_resumes = 1;
        rc = irt_run(clock, 0u, 0);
        expect(rc == 0 && g_irt_alarms == 1 && g_irt_done, "and so may an alarm's handler");
        g_irt_alarm_us = 5000u;   /* before the next VBLANK */
        rc = irt_run(clock, 0u, 0);
        expect(rc == 0 && g_irt_done && g_irt_alarm_ran >= g_irt_alarm_due &&
                   g_irt_alarm_ran - g_irt_alarm_due <= (clock == VHW_TURBO ? 10000u : 1000u),
               "which runs when it is due, within the turbo clock's slice, not at the next VBLANK");
        g_irt_alarm_us = 5u * IRT_VBLANK_US;
        g_irt_alarm_resumes = 0;
    }
    reset_sched();
}

static void test_deadlock_records_the_boot_event(void) {
    const char *path = "sched_selftest_deadlock.events";
    const char *prior = getenv("SR_BOOT_EVENT_FILE");
    char *saved = NULL;
    if (prior) {
        saved = malloc(strlen(prior) + 1u);
        expect(saved != NULL, "save the boot-event environment for the scheduler test");
        if (!saved) return;
        strcpy(saved, prior);
    }
    remove(path);
    pause_test_set_env("SR_BOOT_EVENT_FILE", path);
    const int rc = run_to_end(end_blocks_body);
    pause_test_set_env("SR_BOOT_EVENT_FILE", saved);
    free(saved);

    char line[128] = {0};
    FILE *events = fopen(path, "rb");
    if (events) {
        (void)fgets(line, sizeof(line), events);
        fclose(events);
    }
    expect(rc == SCHED_RUN_GUEST_DEADLOCK &&
               strcmp(line, "BOOT_EVENT phase=stop reason=semantic-boundary boundary=guest-deadlock\n") == 0,
           "the scheduler deadlock records the semantic-boundary boot event");
    remove(path);
}

/* #3983: a yield point enters sr_yield at the count the locked decrement entered it at (its old
 * value <= 1), and while the timer's flag is raised, whatever the count. MUTANT: return
 * left < 0 -- the third tick of a slice of 3 does not end it. */
static void test_slice_tick_ends_the_slice_at_its_count(void) {
    atomic_store_explicit(&sr_preempt_due, 0, memory_order_relaxed);
    atomic_store_explicit(&sr_timeslice, 3, memory_order_relaxed);
    const int t1 = sr_slice_tick(), t2 = sr_slice_tick(), t3 = sr_slice_tick();
    expect(!t1 && !t2 && t3 && atomic_load_explicit(&sr_timeslice, memory_order_relaxed) == 0,
           "a slice of 3 ends at its third yield point and leaves the count at 0");
    atomic_store_explicit(&sr_timeslice, TIMESLICE, memory_order_relaxed);
    atomic_store_explicit(&sr_preempt_due, 1, memory_order_relaxed);
    const int due = sr_slice_tick();
    atomic_store_explicit(&sr_preempt_due, 0, memory_order_relaxed);
    expect(due && atomic_load_explicit(&sr_timeslice, memory_order_relaxed) == TIMESLICE - 1 &&
               !sr_slice_tick(),
           "the timer's raised flag ends the slice at once, and only while it is raised");
}

static void test_preempt_timer_hands_cpu_to_stronger_due_thread(void) {
    expect(preempt_timer_run(16, 0, 0) == PT_DUE_AT_YIELD,
           "a stronger thread whose delay ran out runs at the weak thread's next yield point");
    const unsigned equal = preempt_timer_run(32, 0, 0);
    expect(equal != UINT32_MAX && equal > PT_DUE_AT_YIELD,
           "an equal-priority waiter whose delay ran out does not take the CPU early");
    /* The weak thread's slice ends by its count before the timer fires, and the stronger
     * thread it switches to has no stronger waiter of its own: the weak thread's deadline is
     * spent with the slice and must not stay armed to end the new thread's slices.
     * MUTANT: drop the s_preempt_timer_spent test in sched_preempt_timer_publish -- the switch
     * into the waiter publishes nothing and the timer still holds the weak thread's deadline. */
    const unsigned by_count = preempt_timer_run(16, 1, 0);
    expect(by_count != UINT32_MAX && by_count > PT_DUE_AT_YIELD &&
               g_pt_waiter_armed_ns == UINT64_MAX,
           "a slice that ends by its count leaves no stale deadline for the next thread");
    /* #3983: the yield point counts with a plain load and store, so a count racing the timer
     * can overwrite its store of 1; the sr_preempt_due it raises with it still ends the slice.
     * MUTANT: drop the sr_preempt_due test in sr_slice_tick -- the waiter runs a slice late. */
    expect(preempt_timer_run(16, 0, 1) == PT_DUE_AT_YIELD,
           "a timer edge whose slice store a racing count overwrote still reaches the next yield point");
}

/* VBLANKs over this many milliseconds, a quarter of a second apart, in which the thread used this share
 * of a core. The numbers are written out: a changed limit in sched.c has to fail here. */
static void mmcss_play(unsigned ms, unsigned percent) {
    for (; ms >= 250u; ms -= 250u) {
        g_test_host_ns += 250000000u;
        g_mmcss_cpu_ns += 2500000u * percent;
        deliver_vblank();
    }
}

/* A pause of half a second and its resume, which the system refuses to join or not. */
static void mmcss_pause(int refuse) {
    const uint64_t t0 = sched_pause_begin();
    g_test_host_ns += 500000000u;
    g_mmcss_refuse = refuse;
    sched_pause_end(t0, SR_PAUSE_EXIT_RESUME);
    g_mmcss_refuse = 0;
}

static void mmcss_test_begin(void) {
    pause_test_reset(1, 100000u);   /* the clock's first look comes half a second after it starts */
    pause_test_set_env("SR_MMCSS", NULL);
    s_mmcss_wanted = -1;
    s_mmcss_handle = NULL;
    s_mmcss_look_ns = s_mmcss_look_cpu_ns = 0;
    s_mmcss_out = s_mmcss_was_in = s_mmcss_heavy = 0;
    g_mmcss_refuse = g_mmcss_revert_fails = g_mmcss_reverts = 0;
    g_mmcss_reverted = NULL;
    SDL_SetAtomicInt(&g_mmcss_sets, 0);
    g_mmcss_cpu_ns = 420000000u;
    sched_mmcss_join();
}

static void mmcss_test_end(void) {
    mmcss_test_begin();
    sched_mmcss_leave();
    g_mmcss_reverts = 0;
    g_mmcss_reverted = NULL;
    SDL_SetAtomicInt(&g_mmcss_sets, 0);
    s_mmcss_wanted = -1;
    s_mmcss_was_in = 0;
    g_mmcss_cpu_ns = 0;
    sr_sched_stop_requested = NULL;
    sr_sched_pause_host = NULL;
    s_host_ns_fn = NULL;
    reset_sched();
}

/* A heavy game leaves the task that would slow it down, and comes back when it is light again.
 * MUTANT: drop the call in deliver_vblank -- the heavy thread stays.
 * MUTANT: drop the s_mmcss_out test in sched_mmcss_join -- a resume joins a heavy thread.
 * MUTANT: count elapsed time as CPU time -- the light thread leaves. */
static void test_mmcss_heavy_game_stays_out(void) {
    mmcss_test_begin();
    mmcss_play(20000u, 74u);
    mmcss_play(500u, 75u);
    expect(s_mmcss_handle != NULL && g_mmcss_reverts == 0, "a thread at 75 % of a core stays in the task");
    mmcss_play(250u, 100u);
    expect(s_mmcss_handle != NULL, "a quarter of a second decides nothing");
    mmcss_play(250u, 0u);
    expect(s_mmcss_handle != NULL, "and half a second at 50 % is no load");
    mmcss_play(500u, 76u);
    expect(!s_mmcss_handle && g_mmcss_reverts == 1, "a thread at 76 % leaves the task");
    sched_mmcss_rejoin(SR_PAUSE_EXIT_RESUME);
    expect(!s_mmcss_handle, "a resume does not bring a heavy thread back");
    mmcss_play(20000u, 67u);
    expect(!s_mmcss_handle, "67 % is not light enough to join again");
    mmcss_play(500u, 66u);
    expect(s_mmcss_handle != NULL && SDL_GetAtomicInt(&g_mmcss_sets) == 2, "at 66 % the thread joins again");
    mmcss_play(500u, 93u);
    mmcss_play(4500u, 40u);
    expect(!s_mmcss_handle, "a thread that left stays out for five seconds");
    mmcss_play(500u, 40u);
    expect(s_mmcss_handle != NULL, "and joins after them");
    mmcss_test_end();
}

/* What is no measurement of the load. MUTANT: drop the !before test in sched_mmcss_look -- the time the
 * start took counts as load. MUTANT: drop cpu < before -- a time that runs back does. MUTANT: drop
 * sched_mmcss_forget_look from sched_pause_exclude -- the pause's own work does. */
static void test_mmcss_reads_the_load_of_play_only(void) {
    mmcss_test_begin();
    g_test_host_ns = 500000000u;
    deliver_vblank();
    expect(s_mmcss_handle != NULL, "the CPU time of the start is not the game's load");
    g_test_host_ns += 500000000u;
    g_mmcss_cpu_ns -= 100000000u;
    deliver_vblank();
    expect(s_mmcss_handle != NULL, "a CPU time that runs back says nothing");
    const uint64_t cpu = g_mmcss_cpu_ns;
    g_mmcss_cpu_ns = 0u;
    g_test_host_ns += 500000000u;
    deliver_vblank();
    expect(s_mmcss_handle != NULL, "without a CPU time the thread keeps its place");
    g_mmcss_cpu_ns = cpu + 3000000000u;
    g_test_host_ns += 500000000u;
    deliver_vblank();
    expect(s_mmcss_handle != NULL, "and the first time after it is only a start");
    g_mmcss_cpu_ns += 3000000000u;
    g_test_host_ns += 3000000000u;
    deliver_vblank();
    expect(s_mmcss_handle != NULL, "a long gap says nothing about the load");
    mmcss_play(1000u, 40u);

    const uint64_t t0 = sched_pause_begin();
    g_test_host_ns += 500000000u;
    g_mmcss_cpu_ns += 420000000u;   /* the presenter draws the pause menu */
    sched_pause_end(t0, SR_PAUSE_EXIT_RESUME);
    deliver_vblank();
    expect(s_mmcss_handle != NULL && g_mmcss_reverts == 1, "the work of a pause is not the game's load");
    mmcss_play(1000u, 76u);
    expect(!s_mmcss_handle, "the load after it counts");
    mmcss_test_end();
}

/* The way back in. MUTANT: drop s_mmcss_was_in from sched_mmcss_join -- one refusal keeps the thread out
 * for good. MUTANT: drop the stop test in sched_mmcss_look -- a run that ends registers again.
 * MUTANT: ask for two thirds of a core after a refusal too -- the thread at 70 % stays out. MUTANT: set
 * s_mmcss_out before the leave -- after a refused revert the resume doesn't join. MUTANT: keep
 * s_mmcss_wanted after the first refusal -- the resume asks a second time. */
static void test_mmcss_joins_again_only_in_a_running_game(void) {
    mmcss_test_begin();
    mmcss_play(1000u, 93u);
    expect(!s_mmcss_handle, "the heavy thread is out");
    g_mmcss_refuse = 1;
    mmcss_play(5000u, 40u);
    expect(!s_mmcss_handle && SDL_GetAtomicInt(&g_mmcss_sets) == 2, "the system refuses it once");
    g_mmcss_refuse = 0;
    mmcss_play(4500u, 40u);
    expect(SDL_GetAtomicInt(&g_mmcss_sets) == 2, "it does not ask at every look");
    mmcss_play(500u, 70u);
    expect(s_mmcss_handle != NULL && SDL_GetAtomicInt(&g_mmcss_sets) == 3, "and asks again five seconds later");

    mmcss_play(500u, 93u);
    mmcss_play(4500u, 40u);
    sr_sched_stop_requested = pause_test_stop_requested;
    g_pause_test_stop = 1;
    mmcss_play(1000u, 40u);
    expect(!s_mmcss_handle && SDL_GetAtomicInt(&g_mmcss_sets) == 3, "a run that ends does not join again");

    /* A refused resume: the game was never too heavy, so 75 % is light enough. */
    mmcss_test_begin();
    mmcss_play(1000u, 70u);
    mmcss_pause(1);
    expect(!s_mmcss_handle && SDL_GetAtomicInt(&g_mmcss_sets) == 2, "the system refuses the resume");
    mmcss_play(250u, 70u);    /* the first look after the pause only starts the clock */
    mmcss_play(4500u, 70u);
    expect(!s_mmcss_handle && SDL_GetAtomicInt(&g_mmcss_sets) == 2, "nothing is asked for five seconds");
    mmcss_play(500u, 76u);
    expect(SDL_GetAtomicInt(&g_mmcss_sets) == 2, "nor while the game needs more than three quarters of a core");
    mmcss_play(500u, 75u);
    expect(s_mmcss_handle != NULL && SDL_GetAtomicInt(&g_mmcss_sets) == 3, "then the thread at 75 % is back");

    /* A refused leave: the thread is still in the task, so nothing waits. */
    mmcss_test_begin();
    g_mmcss_revert_fails = 1;
    mmcss_play(1000u, 93u);
    expect(s_mmcss_handle != NULL && SDL_GetAtomicInt(&g_mmcss_sets) == 1, "the system keeps the heavy thread in");
    g_mmcss_revert_fails = 0;
    mmcss_play(1000u, 70u);
    mmcss_pause(0);
    expect(s_mmcss_handle != NULL && SDL_GetAtomicInt(&g_mmcss_sets) == 2, "a pause leaves and the resume joins");

    /* Refused at the start: never asked again, not even by a resume. */
    mmcss_test_begin();
    sched_mmcss_leave();
    s_mmcss_wanted = -1;
    s_mmcss_was_in = 0;
    SDL_SetAtomicInt(&g_mmcss_sets, 0);
    g_mmcss_refuse = 1;
    sched_mmcss_join();
    mmcss_pause(0);
    mmcss_play(20000u, 40u);
    expect(!s_mmcss_handle && SDL_GetAtomicInt(&g_mmcss_sets) == 1,
           "a thread that was never in the task asks only at the start");
    mmcss_test_end();
}

/* #4275: MMCSS "Games" for the scheduler's thread. SR_MMCSS=0 or any value other than 1 keeps it
 * out; otherwise it joins once, a pause leaves the task with the handle it got and the resume
 * joins again, and a refused join leaves nothing to revert. MUTANT: drop the leave in
 * sched_pause_begin -- no revert. MUTANT: join whatever SR_MMCSS says -- a call under 0. The paced
 * start's own join is checked in test_paced_host_threads_ask_for_high_priority. */
static void test_mmcss_games_task_policy(void) {
    s_mmcss_wanted = -1;
    s_mmcss_handle = NULL;
    pause_test_set_env("SR_MMCSS", "0");
    sched_mmcss_join();
    expect(SDL_GetAtomicInt(&g_mmcss_sets) == 0 && s_mmcss_wanted == 0, "SR_MMCSS=0 makes no MMCSS call");
    sched_mmcss_rejoin(SR_PAUSE_EXIT_RESUME);
    expect(SDL_GetAtomicInt(&g_mmcss_sets) == 0, "SR_MMCSS=0: a resume makes none either");
    s_mmcss_wanted = -1;
    pause_test_set_env("SR_MMCSS", "2");
    sched_mmcss_join();
    expect(SDL_GetAtomicInt(&g_mmcss_sets) == 0 && s_mmcss_wanted == 0, "an unknown SR_MMCSS value makes no call");

    s_mmcss_wanted = -1;
    pause_test_set_env("SR_MMCSS", NULL);
    sched_mmcss_join();
    sched_mmcss_join();
    expect(SDL_GetAtomicInt(&g_mmcss_sets) == 1 && s_mmcss_handle == &g_mmcss_token,
           "unset, the thread joins once and keeps the handle");
    const uint64_t t0 = sched_pause_begin();
    expect(g_mmcss_reverts == 1 && g_mmcss_reverted == &g_mmcss_token && s_mmcss_handle == NULL,
           "a pause leaves the task with the handle it got");
    sched_pause_end(t0, SR_PAUSE_EXIT_RESUME);
    expect(SDL_GetAtomicInt(&g_mmcss_sets) == 2 && s_mmcss_handle == &g_mmcss_token, "the resume joins again");

    sched_mmcss_leave();
    g_mmcss_refuse = 1;
    sched_mmcss_join();
    expect(SDL_GetAtomicInt(&g_mmcss_sets) == 3 && s_mmcss_handle == NULL, "a refused join keeps no handle");
    sched_mmcss_leave();
    expect(g_mmcss_reverts == 2, "and leaves nothing to revert");

    g_mmcss_refuse = 0;
    g_mmcss_reverts = 0;
    g_mmcss_reverted = NULL;
    SDL_SetAtomicInt(&g_mmcss_sets, 0);
    s_mmcss_wanted = -1;
    s_mmcss_handle = NULL;
    s_mmcss_out = s_mmcss_was_in = s_mmcss_heavy = 0;
}

/* Runs one pause through sched_pause_run with the thread in the task; the stop hook answers from
 * the frame `stop_frame` on (0 = never), and the presenter resumes on the frame `resume_frame`. */
static int mmcss_pause_run(int resume_frame, int stop_frame) {
    pause_test_reset(1, 2000u);
    g_pause_test_resume_after = resume_frame;
    g_pause_test_stop_after_frame = stop_frame;
    g_pause_test_frame_advance_ns = 1000000u;
    sr_sched_stop_requested = pause_test_stop_requested;
    SDL_SetAtomicInt(&g_mmcss_sets, 0);
    g_mmcss_reverts = 0;
    s_mmcss_wanted = -1;
    s_mmcss_handle = NULL;
    sched_mmcss_join();
    expect(sched_pause_request(SR_PAUSE_SRC_SCRIPT) == SR_PAUSE_ACCEPTED, "mmcss: the pause is accepted");
    return sched_pause_run();
}

/* #4275: how the thread leaves the task when the run ends. MUTANT: rejoin whatever the reason --
 * a second set after a stop. MUTANT: drop the stop hook from sched_mmcss_rejoin -- a second set
 * when the frame that resumes also stops. MUTANT: clear the handle when the revert fails -- a
 * second registration. MUTANT: empty sched_host_thread_end -- no revert at the run's end. */
static void test_mmcss_leaves_at_the_end_of_a_run(void) {
    pause_test_set_env("SR_MMCSS", NULL);
    const SDL_ThreadID self = SDL_GetCurrentThreadID();

    expect(mmcss_pause_run(1, 0) == SR_PAUSE_EXIT_RESUME && g_mmcss_reverts == 1 &&
               SDL_GetAtomicInt(&g_mmcss_sets) == 2 && s_mmcss_handle == &g_mmcss_token,
           "a resumed pause leaves the task once and joins it once more");
    g_mmcss_revert_thread = 0;
    sched_host_thread_end();
    expect(g_mmcss_reverts == 2 && s_mmcss_handle == NULL && g_mmcss_set_thread == self &&
               g_mmcss_revert_thread == self,
           "the end of the run leaves the task on the thread that joined it");
    sched_host_thread_end();
    expect(g_mmcss_reverts == 2, "a second end has nothing to leave");

    expect(mmcss_pause_run(100, 3) == SR_PAUSE_EXIT_STOP && g_mmcss_reverts == 1 &&
               SDL_GetAtomicInt(&g_mmcss_sets) == 1 && s_mmcss_handle == NULL,
           "a pause that a stop ends does not join again");
    expect(mmcss_pause_run(1, 1) == SR_PAUSE_EXIT_RESUME && g_mmcss_reverts == 1 &&
               SDL_GetAtomicInt(&g_mmcss_sets) == 1 && s_mmcss_handle == NULL,
           "nor does one resumed in the frame that asked for the stop");
    sr_sched_stop_requested = NULL;   /* the reason alone decides, whatever the hook answers later */
    sched_mmcss_join();
    sched_pause_end(sched_pause_begin(), SR_PAUSE_EXIT_STOP);
    expect(SDL_GetAtomicInt(&g_mmcss_sets) == 2 && g_mmcss_reverts == 2 && s_mmcss_handle == NULL,
           "a pause whose end is a stop does not join again once the hook is quiet");

    g_mmcss_revert_fails = 1;
    expect(mmcss_pause_run(1, 0) == SR_PAUSE_EXIT_RESUME && g_mmcss_reverts == 1 &&
               SDL_GetAtomicInt(&g_mmcss_sets) == 1 && s_mmcss_handle == &g_mmcss_token,
           "a failed revert keeps the handle, so the resume does not register a second time");
    g_mmcss_revert_fails = 0;
    sched_host_thread_end();
    expect(g_mmcss_reverts == 2 && s_mmcss_handle == NULL, "and the end of the run tries again");

    sr_sched_stop_requested = NULL;
    sr_sched_pause_host = NULL;
    s_host_ns_fn = NULL;
    SDL_SetAtomicInt(&g_mmcss_sets, 0);
    g_mmcss_reverts = 0;
    g_mmcss_reverted = NULL;
    s_mmcss_wanted = -1;
}

/* A paced wait's host sleeps (#4668), counted at the system call: every nanosleep in the process,
 * the ones inside SDL3 too, reaches this definition. One long sleep and SDL_DelayPrecise's end
 * take at most 4; SDL_DelayPrecise alone takes about 15 for one VBLANK period. No wait may end
 * early, and without the switch the wait is SDL_DelayPrecise's as before.
 *
 * MUTANT: call SDL_DelayPrecise(ns) alone in sched_host_delay_ns -- over 4 sleeps a wait (with
 *   SDL3; the headless stand-in's own SDL_DelayPrecise already sleeps once). */
#if defined(__linux__)
static SDL_AtomicInt g_host_sleeps;
int nanosleep(const struct timespec *request, struct timespec *left) {
    SDL_AddAtomicInt(&g_host_sleeps, 1);
    const int error = clock_nanosleep(CLOCK_MONOTONIC, 0, request, left);
    if (!error) return 0;
    errno = error;
    return -1;
}

static void test_paced_wait_takes_few_host_sleeps(void) {
    enum { WAITS = 30, WAIT_NS = 16683333 };
    int sleeps[2], early = 0;
    uint64_t late_ns[2] = { 0u, 0u };
    reset_sched();   /* no fake clock: these waits are real */
    for (int on = 0; on < 2; on++) {
        s_host_long_sleep = on;
        SDL_SetAtomicInt(&g_host_sleeps, 0);
        for (int i = 0; i < WAITS; i++) {
            const uint64_t until = SDL_GetTicksNS() + WAIT_NS;
            sched_host_delay_ns(WAIT_NS);
            const uint64_t now = SDL_GetTicksNS();
            if (now < until) early++;
            else late_ns[on] += now - until;
        }
        sleeps[on] = SDL_GetAtomicInt(&g_host_sleeps);
    }
    s_host_long_sleep = 0;
    printf("paced wait: %d waits of one VBLANK period took %d host sleeps in SDL's steps and %d with one "
           "long sleep; mean end %.1f us and %.1f us late\n", WAITS, sleeps[0], sleeps[1],
           (double)late_ns[0] / WAITS / 1000.0, (double)late_ns[1] / WAITS / 1000.0);
    expect(sleeps[1] > 0 && sleeps[1] <= 4 * WAITS, "a paced wait of one VBLANK period takes at most 4 host sleeps");
    expect(early == 0, "no paced wait ends before its time");
}
#endif

/* One long sleep a wait only where it was measured to end on time: on Linux and Android, with the
 * scheduler's thread at the nice value high priority asks for (#4668). SDL's answer alone does not
 * say so: on Android it reports success and may change nothing.
 *
 * MUTANT: set s_host_long_sleep whatever the host answered -- the refused row.
 * MUTANT: return 1 for SDL's success alone -- the rows at nice 0 and -4 and the failed read. */
static void test_long_sleep_needs_the_granted_priority(void) {
#if defined(__linux__)
    enum { MEASURED_HOST = 1 };
#else
    enum { MEASURED_HOST = 0 };
#endif
    static const struct { const char *what; int refused, nice, read_error, long_sleep; } k_rows[] = {
        { "granted, nice -10", 0, -10, 0, 1 },
        { "reported as granted, still nice 0", 0, 0, 0, 0 },
        { "reported as granted, nice -4, not measured", 0, -4, 0, 0 },
        { "reported as granted, the nice value cannot be read", 0, -10, ESRCH, 0 },
        { "refused", 1, 0, 0, 0 },
        { "refused, the thread already at nice -10", 1, -10, 0, 0 },
    };
    const int saved_pace = s_pace_on;
    s_pace_on = 1;
    g_no_mutex = 1;
    for (size_t i = 0; i < sizeof(k_rows) / sizeof(k_rows[0]); i++) {
        char buf[160];
        const int want = MEASURED_HOST && k_rows[i].long_sleep;
        g_prio_refuse = k_rows[i].refused;
#if defined(__linux__)
        SDL_SetAtomicInt(&g_nice_now, k_rows[i].nice);
        SDL_SetAtomicInt(&g_nice_errno, k_rows[i].read_error);
#endif
        s_host_long_sleep = !want;
        sched_preempt_timer_start();
        snprintf(buf, sizeof buf, "high priority %s: a paced wait takes %s", k_rows[i].what,
                 want ? "one long sleep" : "SDL's steps");
        expect(s_host_long_sleep == want && s_preempt_timer_mode == SCHED_PREEMPT_TIMER_OFF, buf);
        SDL_DestroyCondition(s_preempt_timer_cond);
        s_preempt_timer_cond = NULL;
    }
    expect(SDL_GetAtomicInt(&g_prio_high_calls) == (int)(sizeof(k_rows) / sizeof(k_rows[0])),
           "every start asked for high priority once");
    g_no_mutex = 0;
    g_prio_refuse = 0;
#if defined(__linux__)
    SDL_SetAtomicInt(&g_nice_now, 0);
    SDL_SetAtomicInt(&g_nice_errno, 0);
#endif
    SDL_SetAtomicInt(&g_prio_high_calls, 0);   /* the next test counts its own requests */
    SDL_SetAtomicInt(&g_prio_recorded, 0);
    SDL_SetAtomicInt(&g_mmcss_sets, 0);        /* and its own join of the MMCSS task (#4275) */
    s_mmcss_handle = NULL;
    s_host_long_sleep = 0;
    s_pace_on = saved_pace;
}

/* #1296: the paced scheduler's thread and the preemption timer's thread each ask for high host
 * priority; a turbo run asks for none. MUTANT: drop the raise in sched_preempt_timer_start --
 * no request from this thread. MUTANT: drop it in sched_preempt_timer_main -- no second thread
 * asks. The timer's thread ends before the program does, also while a deadline is far away; on the
 * 3DS a timer left running writes to memory the program has given back. MUTANT: drop the
 * SDL_WaitThread in sched_preempt_timer_stop, or the atexit in sched_preempt_timer_start, or let
 * the thread's loop end at once. */
static void test_paced_host_threads_ask_for_high_priority(void) {
    const int saved_pace = s_pace_on;
    const int handlers = g_exit_handlers;
    s_pace_on = 0;
    sched_preempt_timer_start();
    expect(SDL_GetAtomicInt(&g_prio_high_calls) == 0 && s_preempt_timer_mode == SCHED_PREEMPT_TIMER_OFF,
           "a turbo run starts no timer and asks for no host priority");
    s_pace_on = 1;
    sched_preempt_timer_start();
    const uint64_t give_up = SDL_GetTicksNS() + 5000000000ull;
    while (SDL_GetAtomicInt(&g_prio_recorded) < 2 && SDL_GetTicksNS() < give_up) SDL_Delay(1);
    expect(SDL_GetAtomicInt(&g_prio_recorded) == 2 && SDL_GetAtomicInt(&g_prio_high_calls) == 2 &&
           SDL_GetAtomicInt(&g_prio_other_calls) == 0,
           "a paced start asks for high priority twice, and for nothing else");
    const SDL_ThreadID self = SDL_GetCurrentThreadID();
    expect(g_prio_first_thread == self || g_prio_second_thread == self,
           "the scheduler's own thread asks for high priority");
    expect(g_prio_first_thread != g_prio_second_thread,
           "the preemption timer's thread asks for itself");
    expect(SDL_GetAtomicInt(&g_mmcss_sets) == 1 && g_mmcss_set_thread == self && s_mmcss_handle == &g_mmcss_token,
           "#4275: the paced scheduler's own thread joins MMCSS once; the timer's thread does not");
    expect(g_exit_handlers == handlers + 1 && g_exit_handler == sched_preempt_timer_stop,
           "a started timer registers its own end with atexit");
    SDL_LockMutex(s_preempt_timer_mutex);
    s_preempt_timer_at_ns = SDL_GetTicksNS() + 60000000000ull;   /* a minute away */
    SDL_SignalCondition(s_preempt_timer_cond);
    SDL_UnlockMutex(s_preempt_timer_mutex);
    SDL_Delay(20);   /* most likely inside its timed wait now; every other place ends the same way */
    expect(SDL_GetAtomicInt(&g_prio_threads_ending) == 0, "the timer's thread runs until it is stopped");
    const uint64_t stop_at = SDL_GetTicksNS();
    sched_preempt_timer_stop();
    expect(SDL_GetAtomicInt(&g_prio_threads_ended) == 1,
           "the timer's thread has ended when sched_preempt_timer_stop returns");
    expect(SDL_GetTicksNS() - stop_at < 5000000000ull, "the stop does not wait for a far deadline");
    sched_preempt_timer_stop();
    expect(SDL_GetAtomicInt(&g_prio_threads_ended) == 1, "a second stop does nothing");
    s_preempt_timer_at_ns = UINT64_MAX;
    s_preempt_timer_published = UINT64_MAX;
    s_preempt_timer_mode = SCHED_PREEMPT_TIMER_OFF;
    g_prio_refuse = 1;
    expect(sched_host_thread_raise("selftest") == 0, "a refused priority request is reported as refused");
    g_prio_refuse = 0;
    s_host_long_sleep = 0;
    s_pace_on = saved_pace;
}

/* Wait, at most 5 s, until the timer thread sleeps for `at_ns`. */
static int timer_thread_sleeps_for(uint64_t at_ns) {
    const uint64_t give_up = SDL_GetTicksNS() + 5000000000ull;
    for (;;) {
        SDL_LockMutex(s_preempt_timer_mutex);
        const int asleep = s_preempt_timer_asleep_for_ns == at_ns;
        SDL_UnlockMutex(s_preempt_timer_mutex);
        if (asleep || SDL_GetTicksNS() >= give_up) return asleep;
        SDL_Delay(1);
    }
}

/* #4665: the timer thread is woken for a deadline before the one it
 * sleeps for, and not each time two threads take turns, one of them with a stronger waiter.
 * MUTANT: compare with the last published deadline -- every turn back to the weak thread wakes it.
 * MUTANT: never signal -- the first deadline is not taken up, nor is the earlier one. */
static void test_taking_turns_does_not_wake_the_timer_thread(void) {
    reset_sched();
    s_pace_on = 1;
    s_clock_epoch_ns = 0;
    s_host_ns_fn = NULL;
    const int waiter = mk(0x311u, TH_WAIT_DELAY, 16);
    const int weak = mk(0x312u, TH_READY, 32), strong = mk(0x313u, TH_READY, 10);
    const uint64_t far_us = SDL_GetTicksNS() / 1000u + 3600000000ull;   /* an hour ahead */
    s_tcb[waiter].wake = far_us;
    s_preempt_timer_spent = 0;
    s_preempt_timer_quit = 0;   /* the case above ended its timer thread: start another */
    sched_preempt_timer_start();
    expect(s_preempt_timer_mode == SCHED_PREEMPT_TIMER_THREAD && timer_thread_sleeps_for(UINT64_MAX),
           "the timer thread is parked with no deadline");
    s_cur = weak;
    sched_preempt_timer_arm();
    const uint64_t far_ns = s_preempt_timer_published;
    expect(far_ns != UINT64_MAX && timer_thread_sleeps_for(far_ns),
           "the first deadline wakes the parked timer thread, which sleeps for it");
    const int before = SDL_GetAtomicInt(&g_timer_signals);
    for (int i = 0; i < 100; i++) {
        s_cur = strong;
        sched_preempt_timer_arm();
        s_cur = weak;
        sched_preempt_timer_arm();
        sched_preempt_timer_spend();
        sched_preempt_timer_arm();
    }
    expect(SDL_GetAtomicInt(&g_timer_signals) == before && s_preempt_timer_at_ns == far_ns,
           "100 turns and slice ends keep the deadline without waking the timer thread");
    atomic_store_explicit(&sr_preempt_due, 0, memory_order_relaxed);
    s_tcb[waiter].wake = SDL_GetTicksNS() / 1000u + 20000u;
    sched_preempt_timer_arm();
    const uint64_t give_up = SDL_GetTicksNS() + 5000000000ull;
    while (!atomic_load_explicit(&sr_preempt_due, memory_order_relaxed) && SDL_GetTicksNS() < give_up)
        SDL_Delay(1);
    expect(SDL_GetAtomicInt(&g_timer_signals) == before + 1 &&
               atomic_load_explicit(&sr_preempt_due, memory_order_relaxed) == 1,
           "an earlier deadline wakes it, and it ends the slice then");
    expect(timer_thread_sleeps_for(UINT64_MAX), "the timer thread parks again");
    sched_preempt_timer_stop();
    s_preempt_timer_mode = SCHED_PREEMPT_TIMER_OFF;
    s_preempt_timer_published = UINT64_MAX;
    atomic_store_explicit(&sr_preempt_due, 0, memory_order_relaxed);
    reset_sched();
}

static void test_preempt_point_hands_cpu_over_inside_an_hle_call(void) {
    expect(preempt_point_run(16, 0, 0) == PP_CALL_START,
           "a stronger thread whose delay ran out runs inside the long HLE call");
    expect(g_pp_due_flag == 1 && atomic_load_explicit(&sr_preempt_due, memory_order_relaxed) == 0,
           "the timer's edge sets sr_preempt_due and the point consumes it");

    expect(preempt_point_run(32, 0, 0) == PP_CALL_END && g_pp_due_flag == 0,
           "an equal-priority waiter sets nothing and stays behind the call");

    expect(preempt_point_run(16, 1, 0) == PP_CALL_END,
           "with interrupts suspended the switch waits for the resume");
    expect(g_pp_republished_ns == UINT64_MAX,
           "with interrupts suspended the spent deadline is not published again, or the timer "
           "would fire once per command of the call");

    expect(preempt_point_run(16, 0, 1) == PP_CALL_END,
           "a waiter whose deadline the guest clock has not reached keeps waiting");
    expect(g_pp_republished_ns != UINT64_MAX,
           "the point publishes the deadline it did not meet");
}

/* ---- lifecycle tests (real coroutines) --------------------------------------------- */

static void body_returns_42(CpuState *s) {
    s->r[2] = 42;   /* v0: the entry's return value */
}

static void body_returns_thread_error(CpuState *s) {
    s->r[2] = 0x800201acu;   /* signed-negative entry return observed on PSP */
}

static void body_returns_wait_timeout(CpuState *s) {
    s->r[2] = 0x800201a8u;   /* second PSP kernel-error boundary control */
}

static int32_t g_explicit_exit_status;
static void body_explicit_exit(CpuState *s) {
    (void)s;
    sched_exit_current(g_explicit_exit_status);
}

/* The thread sched_run starts at the module entry is the kernel's module_start thread. A
 * PSP-3000 (6.61, PSP-MODULE-START-001) deletes it once module_start returns: its UID then
 * answers UNKNOWN_THID and the user partition gets its 256 KiB stack back. Here module_start
 * starts a lower-priority thread and returns; that thread finds the entry thread deleted and
 * its stack range released.
 *
 * MUTANT: exit the module_start thread without deleting it in coro_body -- it stays DORMANT
 *   with its stack held. */
enum { MS_ENTRY = 0x09320000u, MS_SECOND = 0x09320100u };
static uint32_t g_ms_root;
static int g_ms_root_deleted, g_ms_done;
static void module_start_return_body(CpuState *s) {
    const TCB *cur = &s_tcb[s_cur];
    if (cur->entry == MS_ENTRY) {
        g_ms_root = cur->uid;
        const uint32_t second = sched_create_thread(MS_SECOND, 40, 0x4000u);
        sched_start_thread(second, 0u, 0u);
        s->r[2] = 0u;                      /* module_start returns 0 (resident) */
        return;
    }
    if (!g_ms_done && cur->entry == MS_SECOND) {
        for (int i = 0; i < s_ntcb; i++)
            if (s_tcb[i].uid == g_ms_root)
                g_ms_root_deleted = s_tcb[i].deleted && s_tcb[i].stack_released;
        g_ms_done = 1;
    }
    s->r[2] = 0u;
}
static int module_start_return_stop(void) { return g_ms_done; }

static void test_module_start_thread_is_deleted_on_return(void) {
    reset_sched();
    g_ms_root = 0u;
    g_ms_root_deleted = g_ms_done = 0;
    g_test_body = module_start_return_body;
    sr_sched_stop_requested = module_start_return_stop;
    sched_run(MS_ENTRY, 0u, 0u);
    sr_sched_stop_requested = NULL;
    expect(g_ms_done, "the thread module_start started ran after module_start returned");
    expect(g_ms_root_deleted,
           "the module_start thread is deleted, its stack released, once module_start returns");
}

static void test_entry_return_is_thread_exit(void) {
    reset_sched();
    uint32_t uid = sched_create_thread(0x1000u, 32, 0x2000u);
    expect(uid != 0, "create succeeds");
    int j = mk(0x300, TH_WAIT_OBJ, 40);
    s_tcb[j].wait_obj = uid;               /* a sceKernelWaitThreadEnd joiner */
    sched_start_thread(uid, 0, 0);
    g_test_body = body_returns_42;
    int idx = index_of_uid(uid);
    expect(idx >= 0, "created thread present");
    run_one_slice(idx);
    expect(s_tcb[idx].state == TH_DORMANT, "entry return leaves the thread DORMANT");
    expect(s_tcb[idx].exit_status == 42,
           "entry return records v0 as the exit status (implicit sceKernelExitThread)");
    expect(s_tcb[j].state == TH_READY, "entry return releases WaitThreadEnd joiners");
    expect(sched_thread_exit_status(uid) == 42, "GetThreadExitStatus sees the return value");
}

static void test_negative_entry_return_normalizes_to_illegal_argument(void) {
    reset_sched();
    uint32_t uid = sched_create_thread(0x1001u, 32, 0x2000u);
    expect(uid != 0, "negative-return thread creates");
    sched_start_thread(uid, 0, 0);
    g_test_body = body_returns_thread_error;
    int idx = index_of_uid(uid);
    expect(idx >= 0, "negative-return thread is present");
    run_one_slice(idx);
    expect(s_tcb[idx].state == TH_DORMANT,
           "negative entry return leaves the thread DORMANT");
    expect((uint32_t)s_tcb[idx].exit_status == 0x800200d2u,
           "negative entry return latches ILLEGAL_ARGUMENT");
    expect(sched_thread_exit_status(uid) == 0x800200d2u,
           "GetThreadExitStatus exposes the normalized negative return");
}

static void test_wait_timeout_entry_return_normalizes_to_illegal_argument(void) {
    reset_sched();
    uint32_t uid = sched_create_thread(0x1003u, 32, 0x2000u);
    expect(uid != 0, "wait-timeout-return thread creates");
    expect(sched_start_thread(uid, 0, 0) == 0, "wait-timeout-return thread starts");
    g_test_body = body_returns_wait_timeout;
    int idx = index_of_uid(uid);
    expect(idx >= 0, "wait-timeout-return thread is present");
    run_one_slice(idx);
    expect(s_tcb[idx].state == TH_DORMANT,
           "wait-timeout entry return leaves the thread DORMANT");
    expect((uint32_t)s_tcb[idx].exit_status == 0x800200d2u,
           "wait-timeout entry return latches ILLEGAL_ARGUMENT");
    expect(sched_thread_exit_status(uid) == 0x800200d2u,
           "GetThreadExitStatus exposes the normalized wait-timeout return");
}

static void test_explicit_exit_status(uint32_t supplied, uint32_t expected) {
    reset_sched();
    uint32_t uid = sched_create_thread(0x1002u, 32, 0x2000u);
    expect(uid != 0, "explicit-status thread creates");
    int j = mk(0x301, TH_WAIT_OBJ, 40);
    s_tcb[j].wait_obj = uid;
    s_tcb[j].join_target = uid;
    s_tcb[j].join_waiting = 1;
    expect(sched_start_thread(uid, 0, 0) == 0, "explicit-status thread starts");
    g_explicit_exit_status = (int32_t)supplied;
    g_test_body = body_explicit_exit;
    int idx = index_of_uid(uid);
    expect(idx >= 0, "explicit-status thread is present");
    run_one_slice(idx);
    expect(s_tcb[idx].state == TH_DORMANT,
           "explicit ExitThread leaves the thread DORMANT");
    expect((uint32_t)s_tcb[idx].exit_status == expected,
           "explicit ExitThread applies the signed-negative rule or preserves a positive status");
    expect(s_tcb[j].state == TH_READY && s_tcb[j].join_result == expected,
           "explicit ExitThread releases WaitThreadEnd with the latched status");
    expect(sched_thread_exit_status(uid) == expected,
           "GetThreadExitStatus exposes the explicit status observed by the scheduler");
}

static void test_terminate_thread_excluded_after(void) {
    reset_sched();
    uint32_t uid = sched_create_thread(0x1000u, 5, 0x2000u);
    sched_start_thread(uid, 0, 0);
    int idx = index_of_uid(uid);
    int other = mk(0x300, TH_READY, 90);
    expect(pick_next() == idx, "started thread wins on priority");
    sched_terminate_thread(uid);
    expect(s_tcb[idx].state == TH_DORMANT, "terminated thread is DORMANT");
    expect(pick_next() == other, "terminated thread is never selected again");
    expect((uint32_t)s_tcb[idx].exit_status == 0x800201acu,
           "terminated thread reports SCE_KERNEL_ERROR_THREAD_TERMINATED");
}

/* An interrupt handler runs on the interrupted thread's coroutine with s_cur forced
 * to -1 (deliver_vblank, the alarm/VTimer services).  TerminateThread from there
 * must not destroy that live coroutine: it answers ILLEGAL_CONTEXT for that one
 * thread, and the running coroutine's own thread is refused as the caller in any
 * context.  A thread parked off the CPU is stopped from interrupt context as from a
 * thread (the HLE handlers decide which guest calls get there). */
static SrCoro  *g_term_intr_main;
static uint32_t g_term_intr_uid;
static uint32_t g_term_intr_rc;
static uint32_t g_term_intr_self_rc;
static void term_intr_body(void *arg) {
    (void)arg;
    int save_cur = s_cur; s_cur = -1;       /* as deliver_vblank does */
    s_servicing_interrupts = 1;             /* as scheduler_service_pending does */
    g_term_intr_rc = sched_terminate_thread(g_term_intr_uid);
    s_servicing_interrupts = 0;
    g_term_intr_self_rc = sched_terminate_thread(g_term_intr_uid);
    s_cur = save_cur;
    sr_coro_switch(g_term_intr_main);
}

static void test_terminate_thread_refused_in_interrupt_context(void) {
    reset_sched();
    int other = mk(0x3b0u, TH_READY, 30);
    s_servicing_interrupts = 1;
    expect(sched_terminate_thread(s_tcb[other].uid) == 0u,
           "TerminateThread inside an interrupt episode stops a thread it did not interrupt");
    s_servicing_interrupts = 0;
    expect(s_tcb[other].state == TH_DORMANT &&
               (uint32_t)s_tcb[other].exit_status == 0x800201acu,
           "the stopped thread is DORMANT with THREAD_TERMINATED");

    int idx = mk(0x3a0u, TH_RUNNING, 20);
    TCB *t = &s_tcb[idx];
    g_term_intr_main = sr_coro_current();
    g_term_intr_uid = t->uid;
    g_term_intr_rc = g_term_intr_self_rc = 0xffffffffu;
    t->coro = sr_coro_create(term_intr_body, NULL, (size_t)1 << 20);
    expect(t->coro != NULL, "interrupt-terminate fixture coroutine created");
    if (!t->coro) return;
    SrCoro *coro = t->coro;
    s_cur = idx;
    sr_coro_switch(coro);
    s_cur = -1;
    expect(g_term_intr_rc == 0x80020064u,
           "a handler terminating the thread it interrupted answers ILLEGAL_CONTEXT");
    expect(g_term_intr_self_rc == SCE_KERNEL_ERROR_ILLEGAL_THID,
           "terminating the thread whose coroutine is running answers ILLEGAL_THID");
    expect(t->coro == coro && t->state == TH_RUNNING,
           "the interrupted thread keeps its live coroutine and state");
    sr_coro_destroy(coro);
    t->coro = NULL;
}

static void test_delete_and_terminate_delete_contract(void) {
    reset_sched();
    uint32_t target_uid = sched_create_thread(0x2400u, 40, 0x2000u);
    TCB *target = tcb_by_uid(target_uid);
    expect(target_uid != 0 && target != NULL, "lifecycle contract target creates");
    uint32_t target_stack = target ? target->stack_base : 0u;
    expect(sched_start_thread(target_uid, 0, 0) == 0,
           "lifecycle contract target starts once");
    expect(sched_start_thread(target_uid, 0, 0) == 0x800201a4u,
           "duplicate StartThread is rejected with NOT_DORMANT");
    expect(sched_start_thread(0, 0, 0) == 0x80020197u,
           "null UID StartThread is rejected with ILLEGAL_THID");
    if (target) target->state = TH_DORMANT;

    int waiter = mk(0x241u, TH_WAIT_OBJ, 41);
    s_tcb[waiter].wait_obj = target_uid;
    s_tcb[waiter].join_target = target_uid;
    s_tcb[waiter].join_waiting = 1;
    expect(sched_terminate_thread(target_uid) == 0,
           "TerminateDelete accepts a valid dormant target before deletion");
    expect(sched_delete_thread(target_uid) == 0,
           "dormant target deletes successfully");
    expect(sched_thread_exit_status(target_uid) == 0x80020198u &&
           sched_start_thread(target_uid, 0, 0) == 0x80020198u &&
           sched_thread_wakeup(target_uid) == 0x80020198u,
           "deleted target rejects status/start/wakeup operations");
    expect(s_tcb[waiter].state == TH_READY && s_tcb[waiter].join_result_valid &&
           s_tcb[waiter].join_result == 0x800201acu,
           "direct DeleteThread releases a waiting joiner with THREAD_TERMINATED");

    uint32_t replacement_uid = sched_create_thread(0x2401u, 40, 0x2000u);
    TCB *replacement = tcb_by_uid(replacement_uid);
    expect(replacement_uid != 0 && replacement && replacement->stack_base == target_stack,
           "DeleteThread returns its stack range to the allocator");
    if (replacement) expect(sched_delete_thread(replacement_uid) == 0,
                            "replacement object deletes after range reuse");
}

/* ---- title-configuration binding tests ----------------------------------------------
 * The scheduler owns every PSP semantic here; a validated title configuration owns only
 * WHICH guest addresses those semantics apply to (src/rt/title_config.h). The Makefile
 * builds this one source once per configuration -- generic (no bindings), fixture A, and
 * fixture B -- so a binding that leaked back into generic code fails at least one build.
 *
 * The two address sets below are the source-owned values carried by the checked-in public
 * synthetic manifests (assets/titles/pspdev-phase5.json and assets/titles/synthetic.json).
 * Neither set is any title's real address.
 */
#define FIXTURE_A_WORKER    0x08804200u
#define FIXTURE_A_LAUNCHER  0x08804300u
#define FIXTURE_A_FRAME     0x08820000u
#define FIXTURE_A_VSYNC     0x08820004u
#define FIXTURE_B_WORKER    0x08802000u
#define FIXTURE_B_LAUNCHER  0x08803000u
#define FIXTURE_B_FRAME     0x08810000u
#define FIXTURE_B_VSYNC     0x08810040u

/* Values this scheduler hardcoded before title configuration existed. They are asserted
 * inert in every build that does not configure them, so a reintroduced literal fails. */
#define RETIRED_WORKER      0x000468c8u
#define RETIRED_LAUNCHER    0x0029a174u
#define RETIRED_FRAME       0x0031101cu
#define RETIRED_VSYNC       0x0031105cu

static int cfg_has(unsigned bit) { return (sr_title_config()->valid & bit) != 0u; }
static uint32_t cfg_worker_entry(void) { return sr_title_config()->worker_thread_entry; }
static uint32_t cfg_launcher_entry(void) { return sr_title_config()->launcher_thread_entry; }

/* The configured entry for a role, or a neutral unconfigured entry when this build has
 * no such binding. Tests that only need *a* thread use this so they stay meaningful in
 * the generic build without asserting a role that cannot exist there. */
static uint32_t cfg_role_entry(unsigned bit, uint32_t unconfigured) {
    if (!cfg_has(bit)) return unconfigured;
    return (bit == SR_TITLE_CFG_WORKER_ENTRY) ? cfg_worker_entry() : cfg_launcher_entry();
}

/* Every candidate entry, so each build can check the ones it does NOT configure. */
static const uint32_t k_candidate_entries[] = {
    FIXTURE_A_WORKER, FIXTURE_A_LAUNCHER, FIXTURE_B_WORKER, FIXTURE_B_LAUNCHER,
    RETIRED_WORKER, RETIRED_LAUNCHER,
};
static const uint32_t k_candidate_counters[] = {
    FIXTURE_A_FRAME, FIXTURE_A_VSYNC, FIXTURE_B_FRAME, FIXTURE_B_VSYNC,
    RETIRED_FRAME, RETIRED_VSYNC,
};

/* An entry that carries no role in THIS build must behave like any other entry: it
 * claims neither role uid, is never reused, and is never priority-demoted. */
static void test_title_config_foreign_entries_are_inert(void) {
    for (size_t i = 0; i < sizeof(k_candidate_entries) / sizeof(k_candidate_entries[0]); i++) {
        uint32_t entry = k_candidate_entries[i];
        /* The role this build's configuration gives the address, decided from the
         * configuration itself rather than from the predicates checked here. */
        const int worker = cfg_has(SR_TITLE_CFG_WORKER_ENTRY) && entry == cfg_worker_entry();
        const int launcher = cfg_has(SR_TITLE_CFG_LAUNCHER_ENTRY) && entry == cfg_launcher_entry();
        expect(!sr_title_config_is_worker_entry(entry) == !worker,
               "a candidate entry is the worker entry exactly when this build configures it");
        expect(!sr_title_config_is_launcher_entry(entry) == !launcher,
               "a candidate entry is the launcher entry exactly when this build configures it");
        if (worker || launcher) {
            continue;   /* this build configures the address; covered by the tests below */
        }
        reset_sched();
        uint32_t root = sched_create_thread(0x00001000u, 32, 0x1000u);
        expect(root != 0, "root create succeeds");
        uint32_t first = sched_create_thread(entry, 32, 0x1000u);
        expect(first != 0, "unconfigured-entry create succeeds");
        expect(g_worker_uid == SR_ROLE_UID_NONE,
               "unconfigured entry leaves the worker role uncaptured");
        expect(g_launcher_uid == SR_ROLE_UID_NONE,
               "unconfigured entry leaves the launcher role uncaptured");
        expect(!sched_uid_is_worker(first) && !sched_uid_is_launcher(first),
               "unconfigured entry holds no role");
        TCB *t = tcb_by_uid(first);
        expect(t && t->priority == 32, "unconfigured entry is not priority-demoted");
        uint32_t second = sched_create_thread(entry, 32, 0x1000u);
        expect(second != 0 && second != first,
               "unconfigured entry creates a second thread instead of reusing the first");
    }
}

/* A configured role acts, and acts only at its own address. */
static void test_title_config_configured_roles_act(void) {
    if (cfg_has(SR_TITLE_CFG_WORKER_ENTRY)) {
        reset_sched();
        uint32_t root = sched_create_thread(0x00001000u, 32, 0x1000u);
        expect(root != 0, "root create succeeds");
        uint32_t worker = sched_create_thread(cfg_worker_entry(), 36, 0x1000u);
        expect(worker != 0 && g_worker_uid == worker,
               "the configured worker entry claims the worker uid");
        uint32_t second = sched_create_thread(cfg_worker_entry(), 36, 0x1000u);
        expect(second != 0 && second != worker,
               "a repeat create at the configured worker entry creates a second thread");
    }
    if (cfg_has(SR_TITLE_CFG_LAUNCHER_ENTRY)) {
        reset_sched();
        uint32_t root = sched_create_thread(0x00001000u, 32, 0x1000u);
        expect(root != 0, "root create succeeds");
        uint32_t launcher = sched_create_thread(cfg_launcher_entry(), 32, 0x1000u);
        expect(launcher != 0 && g_launcher_uid == launcher,
               "the configured launcher entry claims the launcher uid");
        TCB *lt = tcb_by_uid(launcher);
        expect(lt && lt->priority == 32,
               "the configured launcher keeps the priority its creator passed (#363)");
    }
    if (!cfg_has(SR_TITLE_CFG_WORKER_ENTRY) && !cfg_has(SR_TITLE_CFG_LAUNCHER_ENTRY)) {
        /* Generic build: no address anywhere can claim a role. */
        reset_sched();
        uint32_t root = sched_create_thread(0x00001000u, 32, 0x1000u);
        expect(root != 0 && g_root_uid == root,
               "the generic build still captures the root thread");
        for (size_t i = 0; i < sizeof(k_candidate_entries) / sizeof(k_candidate_entries[0]); i++) {
            expect(!sr_title_config_is_worker_entry(k_candidate_entries[i]) &&
                   !sr_title_config_is_launcher_entry(k_candidate_entries[i]),
                   "the generic build recognizes no worker or launcher entry");
        }
        expect(sr_title_config_fallback_entry() == 0u,
               "the generic build offers no fallback entry");
    }
}

/* #363: a launcher thread created at a higher priority than the worker it starts keeps
 * that priority, and strict priority alone decides who runs. While the launcher is READY
 * the lower-priority worker never runs; once the launcher blocks (a game's main thread
 * sleeps in sceKernelSleepThread after starting its worker) the worker runs. The launcher
 * is the configured entry when this build has one, so the creation path that used to
 * demote it to 50 is the one under test; before the retirement the worker won while the
 * launcher was still READY. */
static void test_launcher_keeps_priority_and_worker_runs_after_it_blocks(void) {
    reset_sched();
    uint32_t root = sched_create_thread(0x00001000u, 32, 0x1000u);
    expect(root != 0, "root create succeeds");
    uint32_t launcher_entry = cfg_role_entry(SR_TITLE_CFG_LAUNCHER_ENTRY, 0x00007000u);
    uint32_t launcher = sched_create_thread(launcher_entry, 32, 0x1000u);
    uint32_t worker = sched_create_thread(0x00007100u, 38, 0x1000u);
    expect(launcher != 0 && worker != 0, "launcher and worker creates succeed");
    TCB *rt = tcb_by_uid(root);
    TCB *lt = tcb_by_uid(launcher);
    TCB *wt = tcb_by_uid(worker);
    expect(rt && lt && wt, "all three threads exist");
    if (!rt || !lt || !wt) return;
    expect(lt->priority == 32 && wt->priority == 38,
           "each thread keeps the priority its creator passed");
    rt->state = TH_DORMANT;
    lt->state = TH_READY;
    wt->state = TH_READY;
    for (int i = 0; i < 100; i++)
        expect(pick_next() == index_of_uid(launcher),
               "the READY higher-priority launcher always wins over its worker");
    lt->state = TH_WAIT_OBJ;          /* an untimed sleep: only a wakeup releases it */
    lt->wake = SCHED_WAIT_FOREVER;
    expect(pick_next() == index_of_uid(worker),
           "the worker runs once the launcher blocks");
}

/* Hits recorded so far for one census id in the fired-patch report, 0 when absent. */
static unsigned long long compat_hits(const char *id) {
    char got[160];
    unsigned long long hits;
    for (unsigned i = 0; sr_compat_fired_at(i, got, sizeof got, &hits); i++)
        if (strcmp(got, id) == 0) return hits;
    return 0;
}

/* #1274: a configured scheduler patch that applies is named in the fired-patch report
 * by its census id and counted once per application; a build that configures neither
 * role drives the same create paths at every candidate entry and reports nothing. */
static void test_compat_fired_report_names_applied_patches(void) {
    char id[160];
    if (cfg_has(SR_TITLE_CFG_WORKER_ENTRY)) {
        /* The worker reuse hook is retired (#363): a repeat create at the worker entry
         * records no firing any more. */
        reset_sched();
        expect(sched_create_thread(0x00001000u, 32, 0x1000u) != 0, "root create succeeds");
        (void)sched_create_thread(cfg_worker_entry(), 36, 0x1000u);
        (void)sched_create_thread(cfg_worker_entry(), 36, 0x1000u);
        snprintf(id, sizeof id, "SCHEDULER_HOOKS:0x%08x:worker thread reuse", (unsigned)cfg_worker_entry());
        expect(compat_hits(id) == 0u, "a repeat worker create records no reuse firing");
    }
    if (cfg_has(SR_TITLE_CFG_LAUNCHER_ENTRY)) {
        /* The retired demotion (#363) must not come back under its old census id. */
        snprintf(id, sizeof id, "SCHEDULER_HOOKS:0x%08x:launcher priority demotion",
                 (unsigned)cfg_launcher_entry());
        reset_sched();
        expect(sched_create_thread(0x00001000u, 32, 0x1000u) != 0, "root create succeeds");
        expect(sched_create_thread(cfg_launcher_entry(), 32, 0x1000u) != 0 &&
               compat_hits(id) == 0u,
               "a launcher create fires no priority-demotion patch");
    }
    if (!cfg_has(SR_TITLE_CFG_WORKER_ENTRY) && !cfg_has(SR_TITLE_CFG_LAUNCHER_ENTRY)) {
        for (size_t i = 0; i < sizeof(k_candidate_entries) / sizeof(k_candidate_entries[0]); i++) {
            reset_sched();
            expect(sched_create_thread(0x00001000u, 32, 0x1000u) != 0, "root create succeeds");
            (void)sched_create_thread(k_candidate_entries[i], 32, 0x1000u);
            (void)sched_create_thread(k_candidate_entries[i], 32, 0x1000u);
        }
        expect(sr_compat_fired_count() == 0u,
               "a build that configures no compatibility binding reports no fired patch");
    }
}

/* A delivered VBLANK writes no guest memory of its own. The only code that may advance a
 * guest's frame or vsync words is the guest's own VBLANK handler; a runtime that also
 * incremented a title-named pair counted every VBLANK twice for a guest whose handler
 * maintains the same words, so a frame loop gated on "two VBLANKs elapsed" passed after
 * one and the guest ran at twice its intended rate. No candidate word may change
 * (#643 regression guard). */
static void test_delivered_vblank_writes_no_guest_memory(void) {
    reset_sched();
    for (size_t i = 0; i < sizeof(k_candidate_counters) / sizeof(k_candidate_counters[0]); i++) {
        MEM_W32(k_candidate_counters[i], 0u);
    }
    deliver_vblank();
    deliver_vblank();
    for (size_t i = 0; i < sizeof(k_candidate_counters) / sizeof(k_candidate_counters[0]); i++) {
        expect(MEM_R32(k_candidate_counters[i]) == 0u,
               "a candidate counter word is untouched by a delivered VBLANK");
    }
}

/* #363: a dormant worker stays dormant. The runtime must not restart a DORMANT thread
 * holding the worker role on the next VBLANK as a surrogate for a callback that re-arms
 * the guest's frame loop: nothing on the PSP restarts an exited thread, so a delivered
 * VBLANK must leave it DORMANT and record no firing. */
static void test_dormant_worker_is_not_relaunched_at_vblank(void) {
    if (!cfg_has(SR_TITLE_CFG_WORKER_ENTRY)) return;
    char id[160];
    snprintf(id, sizeof id, "SCHEDULER_HOOKS:0x%08x:worker relaunch trampoline",
             (unsigned)cfg_worker_entry());
    reset_sched();
    expect(sched_create_thread(0x00001000u, 32, 0x1000u) != 0, "root create succeeds");
    uint32_t worker = sched_create_thread(cfg_worker_entry(), 36, 0x1000u);
    TCB *w = tcb_by_uid(worker);
    expect(w != NULL && g_worker_uid == worker, "the configured worker entry claims the worker uid");
    if (!w) return;
    w->state = TH_DORMANT;
    deliver_vblank();
    deliver_vblank();
    expect(w->state == TH_DORMANT, "a delivered VBLANK leaves a dormant worker dormant");
    expect(compat_hits(id) == 0u, "a dormant worker at VBLANK records no relaunch firing");
}

/* A created thread's k0 block as a PSP-3000 builds it (docs/HARDWARE_ORACLE.md
 * PSP-THREAD-K0-001): the top 0x100 bytes of its own stack, zero except the UID, the stack
 * base and two all-ones words, with k0+4 == 0 whatever role the thread holds. */
static void expect_k0_block(const TCB *t, const char *who) {
    char what[160];
    if (!t) {
        snprintf(what, sizeof what, "%s: thread exists", who);
        expect(0, what);
        return;
    }
    const uint32_t k0 = t->k0_init;
    snprintf(what, sizeof what, "%s: k0 is the top 0x100 bytes of its stack", who);
    expect(k0 == t->stack_base + t->stack_size - 0x100u, what);
    snprintf(what, sizeof what, "%s: k0+4 starts at 0", who);
    expect(MEM_R32(k0 + 4u) == 0u, what);
    snprintf(what, sizeof what, "%s: k0+0xc0 is the UID and k0+0xc8 the stack base", who);
    expect(MEM_R32(k0 + 0xc0u) == t->uid && MEM_R32(k0 + 0xc8u) == t->stack_base, what);
    snprintf(what, sizeof what, "%s: k0+0xf8 and k0+0xfc are all ones", who);
    expect(MEM_R32(k0 + 0xf8u) == 0xffffffffu && MEM_R32(k0 + 0xfcu) == 0xffffffffu, what);
    unsigned other = 0;
    for (uint32_t off = 0; off < 0x100u; off += 4u) {
        if (off == 0xc0u || off == 0xc8u || off == 0xf8u || off == 0xfcu) continue;
        if (MEM_R32(k0 + off) != 0u) other++;
    }
    snprintf(what, sizeof what, "%s: every other k0 block word is zero", who);
    expect(other == 0u, what);
}

/* ---- role-UID capture tests -------------------------------------------------------- */

static void test_role_uid_capture(void) {
    if (!cfg_has(SR_TITLE_CFG_LAUNCHER_ENTRY) || !cfg_has(SR_TITLE_CFG_WORKER_ENTRY)) {
        /* Without configured role bindings there is no entry that can claim a role, so
         * this contract does not exist for this build. The unconfigured build asserts the
         * complementary property in test_title_config_foreign_entries_are_inert(). */
        return;
    }
    reset_sched();
    uint32_t root = sched_create_thread(0x00001000u, 32, 0x1000u);
    expect(root != 0 && g_root_uid == root, "first created thread is captured as root");
    uint32_t launcher = sched_create_thread(cfg_launcher_entry(), 32, 0x1000u);
    expect(launcher != 0 && g_launcher_uid == launcher,
           "the configured launcher entry captures the launcher uid");
    /* Roles change no k0 block: the launcher and worker get the block every thread gets. */
    expect_k0_block(tcb_by_uid(launcher), "launcher");
    uint32_t worker = sched_create_thread(cfg_worker_entry(), 36, 0x1000u);
    expect(worker != 0 && g_worker_uid == worker,
           "the configured worker entry captures the worker uid");
    expect_k0_block(tcb_by_uid(worker), "worker");
    expect(sched_root_uid() == root && sched_launcher_uid() == launcher &&
           sched_worker_uid() == worker, "role accessors report the captured uids");
}

/* ---- role-UID identity tests --------------------------------------------------------
 * A role UID is an OUTCOME of allocation, never title configuration. Before this change
 * the three role globals were initialized to the historical HST allocation
 * (0x110 / 0x114 / 0x111), which made them live comparison values: UIDs are handed out
 * from 0x110 upward, so an ordinary thread in a build with NO launcher binding could be
 * allocated 0x111 and then inherit launcher-only treatment -- master-reent seeding and a
 * skipped guest reent registration -- purely by its number.
 *
 * These tests pin the replacement invariant: absence of a role is structural
 * (SR_ROLE_UID_NONE), and every role question is answered by role validity rather than by
 * a numeric default. The historical numbers appear below only as the values that must NOT
 * be special any more.
 */
#define HISTORICAL_ROOT_UID     0x110u
#define HISTORICAL_LAUNCHER_UID 0x111u
#define HISTORICAL_WORKER_UID   0x114u

/* Create ordinary threads until one is allocated `wanted`, and return it (0 on failure).
 * Deliberately allocation-driven: the point is that the UID arrives through the normal
 * pool, exactly as it would in a real session. */
static uint32_t create_until_uid(uint32_t wanted, int priority) {
    for (int i = 0; i < 64; i++) {
        uint32_t uid = sched_create_thread(0x00005000u + (uint32_t)i * 4u, priority, 0x1000u);
        if (uid == 0) return 0;
        if (uid == wanted) return uid;
    }
    return 0;
}

/* Regression A: in every build, the historical launcher UID allocated to an entry that is not
 * the configured launcher is an ordinary thread: the UID alone confers no role, the launcher
 * role stays uncaptured, and the thread gets an ordinary k0 block. */
static void test_historical_launcher_uid_is_ordinary_when_unconfigured(void) {
    reset_sched();
    uint32_t uid = create_until_uid(HISTORICAL_LAUNCHER_UID, 32);
    expect(uid == HISTORICAL_LAUNCHER_UID, "the allocator can still produce UID 0x111");
    if (uid != HISTORICAL_LAUNCHER_UID) return;

    expect(!sched_uid_is_launcher(uid),
           "UID 0x111 alone does not confer the launcher role");
    expect(g_launcher_uid == SR_ROLE_UID_NONE,
           "the launcher role stays uncaptured when no launcher entry was created");
    expect(sched_launcher_uid() == SR_ROLE_UID_NONE &&
           !sched_role_uid_captured(sched_launcher_uid()),
           "the launcher accessor reports uncaptured");
    expect_k0_block(tcb_by_uid(uid), "UID 0x111");
}

/* Regression B: same, for the historical worker UID. */
static void test_historical_worker_uid_is_ordinary_when_unconfigured(void) {
    reset_sched();
    uint32_t uid = create_until_uid(HISTORICAL_WORKER_UID, 36);
    expect(uid == HISTORICAL_WORKER_UID, "the allocator can still produce UID 0x114");
    if (uid != HISTORICAL_WORKER_UID) return;
    expect(!sched_uid_is_worker(uid),
           "UID 0x114 alone does not confer the worker role");
    expect(g_worker_uid == SR_ROLE_UID_NONE,
           "the worker role stays uncaptured when no worker entry was created");
    /* No entry reuses a thread: another create at the same entry gets a second TCB. */
    TCB *t = tcb_by_uid(uid);
    expect(t != NULL, "the 0x114 thread exists");
    if (!t) return;
    uint32_t again = sched_create_thread(t->entry, 36, 0x1000u);
    expect(again != 0 && again != uid,
           "UID 0x114 is not reused as a worker by its number alone");
}

/* Regressions C and D: whatever UID the allocator gives the CONFIGURED entry is the one
 * -- and the only one -- that receives role treatment. Runs in both fixture builds, each
 * with a different configured entry, so neither address is privileged in the source. */
static void test_configured_entry_captures_whatever_uid_it_gets(void) {
    if (!cfg_has(SR_TITLE_CFG_LAUNCHER_ENTRY)) return;
    reset_sched();

    /* Push the pool along first so the launcher cannot land on a historical number by
     * coincidence: the capture below must be caused by the ENTRY, not by the UID. */
    uint32_t filler[3];
    for (int i = 0; i < 3; i++) {
        filler[i] = sched_create_thread(0x00006000u + (uint32_t)i * 4u, 32, 0x1000u);
        expect(filler[i] != 0, "filler create succeeds");
    }
    uint32_t launcher = sched_create_thread(cfg_launcher_entry(), 32, 0x1000u);
    expect(launcher != 0, "configured launcher create succeeds");
    expect(launcher != HISTORICAL_LAUNCHER_UID,
           "the configured launcher was deliberately not allocated the historical UID");
    expect(g_launcher_uid == launcher && sched_uid_is_launcher(launcher),
           "the configured launcher entry captures whatever UID it was allocated");
    for (int i = 0; i < 3; i++) {
        expect(!sched_uid_is_launcher(filler[i]),
               "only the configured launcher's UID holds the launcher role");
    }
    TCB *lt = tcb_by_uid(launcher);
    expect_k0_block(lt, "captured launcher");
    expect(lt && lt->priority == 32, "the captured launcher keeps its declared priority");
}

/* Regression E: root capture is first-created-thread, with no historical default to fall
 * back on -- uncaptured before the first create, and the actual allocated UID after. */
static void test_root_capture_without_a_historical_default(void) {
    reset_sched();
    expect(g_root_uid == SR_ROLE_UID_NONE && !sched_role_uid_captured(sched_root_uid()),
           "the root role is uncaptured before any thread exists");
    expect(!sched_uid_is_root(HISTORICAL_ROOT_UID),
           "no UID is the root before a first thread is created");
    uint32_t root = sched_create_thread(0x00001000u, 32, 0x1000u);
    expect(root != 0 && g_root_uid == root && sched_uid_is_root(root),
           "the first created thread becomes the root, whatever UID it received");
    uint32_t second = sched_create_thread(0x00001004u, 32, 0x1000u);
    expect(second != 0 && !sched_uid_is_root(second),
           "a later thread does not become the root");
    expect(g_root_uid == root, "the root capture latches");
}

/* UID 0 is PSP's "current thread" / "no thread" value and must never satisfy a captured
 * role test -- otherwise a role question asked with no thread running answers yes. */
static void test_uid_zero_is_never_a_role(void) {
    reset_sched();
    expect(!sched_uid_is_root(0u) && !sched_uid_is_worker(0u) && !sched_uid_is_launcher(0u),
           "UID 0 holds no role while every role is uncaptured");
    expect(sched_current_uid() == 0u, "no thread is current outside a slice");
    expect(!sched_current_is_worker() && !sched_current_is_launcher(),
           "with no current thread, no role question answers yes");
    uint32_t root = sched_create_thread(0x00001000u, 32, 0x1000u);
    expect(root != 0, "root create succeeds");
    expect(!sched_uid_is_root(0u), "UID 0 is not the root even after root is captured");
    expect(!sched_current_is_worker() && !sched_current_is_launcher(),
           "no current thread still answers no after a capture");
}

/* ---- stack-arena exhaustion tests -------------------------------------------------- */

static void test_stack_exhaustion_fails_create(void) {
    reset_sched();
    int n0 = s_ntcb;
    uint32_t top0 = s_stack_top;
    /* 256 MiB cannot fit under s_stack_top (arena floor 0x05000000): the create must
     * FAIL, not silently grant a clamped smaller stack. */
    uint32_t uid = sched_create_thread(0x2000u, 32, 0x10000000u);
    expect(uid == 0, "oversized stack request fails the create");
    expect(s_ntcb == n0, "failed create leaks no TCB slot");
    expect(s_stack_top == top0, "failed create consumes no stack arena");
    uint32_t ok = sched_create_thread(0x2000u, 32, 0x4000u);
    expect(ok != 0, "a fitting request still succeeds after a failed one");
    expect(s_stack_top < top0, "successful create consumes arena");
}

/* A thread that exited inside an HLE call (sr_hle_call raises g_hle_depth) and is started again
 * begins its new body inside no call: its saved HLE depth, runtime phase and execution tier are
 * the creation values, not the ones its exit left.
 * MUTANT: drop the hle_depth reset in sched_start_thread's restart block -- the restarted body
 *   runs with g_hle_depth 1. */
enum { RH_ROOT = 0x09380000u, RH_WORKER = 0x09380100u };
static int g_rh_runs, g_rh_done, g_rh_depth_at_entry;
static int g_rh_saved_depth, g_rh_saved_phase, g_rh_saved_tier;
static uint32_t g_rh_fcr31[2], g_rh_vfpu_ctrl[2][16];
static void restart_hle_depth_body(CpuState *s) {
    if (s_tcb[s_cur].entry == RH_WORKER) {
        if (g_rh_runs < 2) {
            g_rh_fcr31[g_rh_runs] = s->fcr31;
            memcpy(g_rh_vfpu_ctrl[g_rh_runs], s->vfpuCtrl, sizeof(s->vfpuCtrl));
        }
        s->fcr31 = 0x01000003u;                 /* the next run must not see this */
        for (int i = 0; i < 16; i++) s->vfpuCtrl[i] = 0x7000u + (uint32_t)i;
        if (g_rh_runs++ == 0) {
            g_hle_depth = 1;                    /* inside a late-import call */
            sr_rt_phase = SR_RT_PHASE_SYSCALL;
            sr_exec_tier = 1;
            sched_exit_current(0);
            return;
        }
        g_rh_depth_at_entry = g_hle_depth;
        return;
    }
    uint32_t worker = sched_create_thread(RH_WORKER, 20, 0);
    sched_start_thread(worker, 0, 0);
    sched_delay_current(100u);                  /* the stronger worker runs and exits */
    expect(sched_start_thread(worker, 0, 0) == 0u, "restart: the exited worker starts again");
    const TCB *t = tcb_by_uid(worker);
    g_rh_saved_depth = t ? t->hle_depth : -1;
    g_rh_saved_phase = t ? t->rt_phase : -1;
    g_rh_saved_tier = t ? t->exec_tier : -1;
    sched_delay_current(100u);                  /* the restarted worker runs */
    g_rh_done = 1;
}
static int restart_hle_depth_stop(void) { return g_rh_done; }

static void test_restart_resets_the_saved_call_state(void) {
    reset_sched();
    begin_clock_fixture(0, 0u);
    disable_vblank_sources();
    g_rh_runs = 0;
    g_rh_done = 0;
    g_rh_depth_at_entry = -1;
    g_rh_saved_depth = g_rh_saved_phase = g_rh_saved_tier = -1;
    memset(g_rh_fcr31, 0xff, sizeof(g_rh_fcr31));
    memset(g_rh_vfpu_ctrl, 0xff, sizeof(g_rh_vfpu_ctrl));
    g_test_body = restart_hle_depth_body;
    sr_sched_stop_requested = restart_hle_depth_stop;
    sched_run(RH_ROOT, 0u, 0u);
    sr_sched_stop_requested = NULL;
    s_host_ns_fn = NULL;
    g_hle_depth = 0;
    sr_exec_tier = 0;
    expect(g_rh_runs == 2, "restart: the worker ran twice");
    expect(g_rh_saved_depth == 0 && g_rh_saved_phase == SR_RT_PHASE_OTHER &&
               g_rh_saved_tier == SR_EXEC_TIER_NONE,
           "restart: the saved HLE depth, phase and tier are the creation values");
    expect(g_rh_depth_at_entry == 0, "restart: the new body runs inside no HLE call");
    /* FCR31 0x00000e00: PSP-FPU-001 fpu-boot-fcr31. The VFPU words: #326, 2026-10-24.
     * MUTANT: drop the FCR31 line of sr_thread_ctrl_init -- both runs read 0. */
    static const uint32_t ctrl[16] = {0xe4u, 0xe4u, 0u, 0u, 0u, 0u, 0u, 0u,
                                      0x3f800001u, 0x3f800002u, 0x3f800004u, 0x3f800008u,
                                      0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u};
    for (int run = 0; run < 2; run++) {
        expect(g_rh_fcr31[run] == 0x00000e00u, "thread entry: FCR31 is the PSP's, on a restart too");
        expect(memcmp(g_rh_vfpu_ctrl[run], ctrl, sizeof(ctrl)) == 0,
               "thread entry: the VFPU control registers are the PSP's, on a restart too");
    }
}

/* The argument block is copied as scalar loads at argp see it: through the swizzled 0x042 VRAM
 * view, a block that crosses a 64-byte swizzle block takes its second half from another place in
 * physical VRAM than a linear copy from the first byte would.
 * MUTANT: copy with one memmove from SR_HOST(argp) again -- the bytes past 0x04200040 differ. */
static void test_start_thread_copies_arguments_through_a_vram_mirror(void) {
    reset_sched();
    for (uint32_t i = 0; i < 0x4000u; i++) *SR_HOST(0x04000000u + i) = (uint8_t)(i ^ (i >> 8));
    const uint32_t argp = 0x04200030u, len = 0x20u;
    uint32_t uid = sched_create_thread(0x2000u, 32, 0x4000u);
    expect(uid != 0u && sched_start_thread(uid, len, argp) == 0u,
           "argument copy: the thread starts with a VRAM-mirror argument block");
    const TCB *t = tcb_by_uid(uid);
    int same = t && t->argp != 0u && t->arglen == len;
    for (uint32_t i = 0; same && i < len; i++)
        same = *SR_HOST(t->argp + i) == *SR_HOST(argp + i);
    expect(same, "argument copy: the thread's block holds the bytes scalar loads at argp return");
}

/* The arena's free-range table holds a range per live extent, High blocks included: threads and
 * High blocks freed out of order leave more holes than MAXTHREADS + 1, and every one of those frees
 * succeeds on a PSP. A split that needs a slot in the fragmented table still fits, and a release
 * that touches a free neighbour coalesces without one.
 * MUTANT: size SR_STACK_RANGE_MAX as MAXTHREADS + 1 -- the 129th isolated free aborts the run. */
static void test_arena_range_table_holds_high_blocks_and_stacks(void) {
    enum { HB_N = 256, HB_SIZE = 0x100 };
    static uint32_t high[HB_N], stack[MAXTHREADS];
    reset_sched();
    int ok = 1;
    for (int i = 0; i < HB_N; i++) {   /* from the top: H S H S ... (MAXTHREADS pairs), then H H ... */
        ok &= sched_partition_alloc_high(HB_SIZE, SR_STACK_ARENA_CEIL, &high[i]);
        if (i < MAXTHREADS) ok &= stack_range_alloc(HB_SIZE, &stack[i]);
    }
    expect(ok && s_stack_free_count == 1, "256 High blocks and 128 stacks are carved from one range");
    for (int i = 0; i < MAXTHREADS; i++) sched_partition_release_high(high[i], HB_SIZE);
    for (int i = MAXTHREADS; i < HB_N; i += 2) sched_partition_release_high(high[i], HB_SIZE);
    expect(s_stack_free_count == 1 + MAXTHREADS + (HB_N - MAXTHREADS) / 2,
           "every isolated free is a range of its own: 193, more than MAXTHREADS + 1");
    uint32_t mid = 0u;
    expect(sched_partition_alloc_high(HB_SIZE, SR_STACK_ARENA_FLOOR + 0x10000u, &mid) &&
               mid == SR_STACK_ARENA_FLOOR + 0x10000u - HB_SIZE,
           "a High block that splits a range still gets a slot in the fragmented table");
    const int count_split = s_stack_free_count;
    sched_partition_release_high(mid, HB_SIZE);
    expect(s_stack_free_count == count_split - 1, "a release between two free ranges joins both");
    for (int i = 0; i < MAXTHREADS; i++) stack_range_return(stack[i], HB_SIZE);
    for (int i = MAXTHREADS + 1; i < HB_N; i += 2) sched_partition_release_high(high[i], HB_SIZE);
    expect(s_stack_free_count == 1 && s_stack_free[0].base == SR_STACK_ARENA_FLOOR &&
               s_stack_free[0].size == SR_STACK_ARENA_CEIL - SR_STACK_ARENA_FLOOR,
           "with every extent back the arena is one range again");
}

/* A create that fails on the MAXTHREADS reclaim path leaves the reused slot reclaimable: no UID
 * was handed out, so no lookup may find it and the next create can take it again.
 * MUTANT: drop `t->deleted = 1` from the stack-failure path of sched_create_thread_finish -- the
 * slot stays a live DORMANT thread and the next create finds no slot. */
static void test_failed_create_on_a_reused_slot_frees_it(void) {
    reset_sched();
    for (int i = 0; i < MAXTHREADS; i++) (void)mk(0x400u + (uint32_t)i, TH_READY, 32);
    s_tcb[5].deleted = 1;
    s_tcb[5].state = TH_DORMANT;
    fprintf(stderr, "(expected: one 'exceeds available free guest stack ranges' line follows)\n");
    expect(sched_create_thread(0x9400u, 32, 0x10000000u) == 0u,
           "an oversized stack fails the create on the reuse path");
    expect(s_tcb[5].deleted && s_ntcb == MAXTHREADS,
           "the reused slot is deleted again, not a phantom DORMANT thread");
    uint32_t again = sched_create_thread(0x9404u, 32, 0x1000u);
    expect(again != 0u && index_of_uid(again) == 5, "the next create reclaims the same slot");
}

/* Thread stacks and the user partition share PSP user RAM. The partition ends at the
 * lowest live stack (sched_guest_stack_floor), and a stack the arena would place over
 * live partition memory fails the create instead of overlapping it. */
static void test_stack_floor_and_partition_overlap(void) {
    reset_sched();
    g_test_partition_live = 0;
    sched_set_stack_range_refusal(test_partition_overlaps);
    expect(sched_guest_stack_floor() == SR_STACK_ARENA_CEIL,
           "with no thread the stack floor is the arena ceiling");
    uint32_t first = sched_create_thread(0x2000u, 32, 0x4000u);
    expect(first != 0, "a first thread gets a stack");
    uint32_t floor1 = sched_guest_stack_floor();
    expect(floor1 < SR_STACK_ARENA_CEIL && floor1 + 0x4000u == SR_STACK_ARENA_CEIL,
           "the stack floor is the new thread's reservation base");

    /* The partition reaches just below the current floor: the next stack would land on it. */
    g_test_partition_live = 1;
    g_test_partition_base = 0x08804000u;
    g_test_partition_high = floor1 - 0x1000u;
    int n0 = s_ntcb;
    uint32_t top0 = s_stack_top;
    fprintf(stderr, "(expected: one 'would overlap user-partition memory' line follows)\n");
    uint32_t blocked = sched_create_thread(0x2004u, 32, 0x4000u);
    expect(blocked == 0, "a stack over live partition memory fails the create");
    expect(s_ntcb == n0 && s_stack_top == top0,
           "the refused create leaks no TCB slot and returns its stack range");
    expect(sched_guest_stack_floor() == floor1, "the refused create leaves the floor unchanged");

    /* Room above the partition: the same request fits. */
    g_test_partition_high = floor1 - 0x10000u;
    uint32_t fits = sched_create_thread(0x2008u, 32, 0x4000u);
    expect(fits != 0, "a stack that clears the partition is still created");
    expect(sched_guest_stack_floor() < floor1, "the floor follows the lowest live stack");
    g_test_partition_live = 0;
    sched_set_stack_range_refusal(NULL);
}

/* With several free blocks the highest one that holds the request is used, carved from its
 * top, even when a lower block would also hold it. */
static void test_stack_placement_prefers_the_highest_free_block(void) {
    reset_sched();
    uint32_t a = sched_create_thread(0x9200u, 32, 0x1000u);
    uint32_t b = sched_create_thread(0x9204u, 32, 0x1000u);
    uint32_t c = sched_create_thread(0x9208u, 32, 0x1000u);
    TCB *ta = tcb_by_uid(a), *tb = tcb_by_uid(b), *tc = tcb_by_uid(c);
    expect(ta && tb && tc && ta->stack_base == SR_STACK_ARENA_CEIL - 0x1000u &&
               tb->stack_base == SR_STACK_ARENA_CEIL - 0x2000u &&
               tc->stack_base == SR_STACK_ARENA_CEIL - 0x3000u,
           "successive stacks descend from the partition top");
    if (!ta || !tb || !tc) return;
    const uint32_t a_base = ta->stack_base, c_base = tc->stack_base;
    expect(sched_delete_thread(a) == 0u && sched_delete_thread(c) == 0u,
           "the top and bottom threads are deleted");
    uint32_t d = sched_create_thread(0x920cu, 32, 0x1000u);
    TCB *td = tcb_by_uid(d);
    expect(td != NULL && td->stack_base == a_base,
           "a new stack takes the highest free block, not the lower one below the live stack");
    uint32_t e = sched_create_thread(0x9210u, 32, 0x1000u);
    TCB *te = tcb_by_uid(e);
    expect(te != NULL && te->stack_base == c_base,
           "with the top block used, the next stack comes from the top of the block below");
}

/* ---- sr_coro primitive tests ------------------------------------------------------- */

static int g_dead_body_ran;
static void dead_body(void *arg) {
    (void)arg;
    g_dead_body_ran++;
    /* returns: the trampoline must park this coroutine, not self-switch or spin */
}

static void test_coro_self_switch_and_park(void) {
    SrCoro *self = sr_coro_current();
    expect(self != NULL, "main coroutine adopted");
    sr_coro_switch(self);   /* must be a defined no-op, not a fiber self-switch */
    expect(1, "self-switch returned control to the caller");

    fprintf(stderr, "(expected: one 'sr_coro: FATAL: coroutine body returned' line follows)\n");
    g_dead_body_ran = 0;
    SrCoro *c = sr_coro_create(dead_body, NULL, (size_t)1 << 20);
    expect(c != NULL, "coroutine created");
    sr_coro_switch(c);      /* body runs, returns; trampoline parks and bounces back */
    expect(g_dead_body_ran == 1, "returned body ran exactly once");
    sr_coro_switch(c);      /* resuming the dead coroutine must bounce straight back */
    expect(g_dead_body_ran == 1, "resuming a dead coroutine does not re-run the body");
    sr_coro_destroy(c);
}

static void test_libc_thread_relocation(void) {
    reset_sched();
    
    // Seed guest RAM in the 0x0030a040..0x0030a0bf range with sentinel values
    uint32_t base = 0x0030a040u;
    for (int i = 0; i < 16; i++) {
        MEM_W32(base + i * 8, 0x11111111u * (i + 1));
        MEM_W32(base + i * 8 + 4, 0x22222222u * (i + 1));
    }

    // 1. Create threads (which triggers registration)
    // The first thread created is captured as root
    uint32_t root_uid = sched_create_thread(0x00001000u, 32, 0x1000u);
    expect(root_uid != 0, "root create succeeds");

    // The second thread is launcher
    uint32_t launcher_uid = sched_create_thread(cfg_role_entry(SR_TITLE_CFG_LAUNCHER_ENTRY, 0x00002000u), 32, 0x1000u);
    expect(launcher_uid != 0, "launcher create succeeds");

    // The third thread is worker
    uint32_t worker_uid = sched_create_thread(cfg_role_entry(SR_TITLE_CFG_WORKER_ENTRY, 0x00003000u), 36, 0x1000u);
    expect(worker_uid != 0, "worker create succeeds");

    // Proves: thread creation does not modify 0x0030a040..0x0030a0bf
    for (int i = 0; i < 16; i++) {
        expect(MEM_R32(base + i * 8) == 0x11111111u * (i + 1), "metadata range field0 unmodified by registration");
        expect(MEM_R32(base + i * 8 + 4) == 0x22222222u * (i + 1), "metadata range field1 unmodified by registration");
    }

    // Proves: every new thread gets the measured k0 block whatever its role
    expect_k0_block(tcb_by_uid(root_uid), "root");
    expect_k0_block(tcb_by_uid(launcher_uid), "launcher");
    expect_k0_block(tcb_by_uid(worker_uid), "worker");
}

static struct {
    uint32_t entry;
    uint32_t common_arg;
    uint32_t notify_arg;
    int notify_count;
    int pending;
    uint32_t owner;
    int executed;       /* dispatch count, not just a flag -- proves same-pass re-dispatch */
    int used;            /* mirrors hle.c's s_callbacks[i].used; cleared on auto-delete */
    uint32_t ret_v0;      /* $v0 the stand-in dispatch body "returns" */
    int renotify_once;    /* if set, marks itself pending again the first time it runs
                            * (simulates a callback that calls NotifyCallback on itself) */
    int wake_owner_once;  /* if set, calls sched_thread_wakeup(owner) the first time it
                            * runs (simulates a wakeup delivered while the sleeping thread
                            * is dispatching callbacks -- state is not TH_WAIT_OBJ yet, so
                            * the wakeup banks into t->wakeups instead of taking the fast
                            * path). Exercises the banked-wakeup re-check in sleep_cb. */
    int vblank_once;      /* if set, a VBLANK is delivered the first time it runs (a callback
                            * that blocked across an edge before it returned) */
    int service_once;     /* if set, a scheduler boundary the first time it runs: it delivers the
                            * edges owed so far */
} s_test_callbacks[2];

int sr_thread_has_pending_callbacks(uint32_t thread_uid) {
    for (int i = 0; i < 2; i++) {
        if (s_test_callbacks[i].used && s_test_callbacks[i].pending && s_test_callbacks[i].owner == thread_uid) {
            return 1;
        }
    }
    return 0;
}

/* Captures what a dispatched callback body actually observed, since sr_callback_dispatch_one
 * (recomp.h, shared with production hle.c) restores the interrupted thread's full context
 * once the callback returns -- inspecting the CpuState afterward can no longer show what
 * the callback itself saw. */
static struct {
    int captured;
    uint32_t a0, a1, a2, ra, pc;
} s_last_cb_seen;

/* Set by sr_thread_dispatch_callbacks right before each dispatch so capture_dispatch_fn can
 * look up that slot's configured $v0 / self-renotify behavior. Single-threaded/synchronous,
 * so there is never more than one dispatch in flight. */
static int s_dispatching_index = -1;

static void capture_dispatch_fn(CpuState *s, uint32_t target) {
    (void)target;
    s_last_cb_seen.captured = 1;
    s_last_cb_seen.a0 = s->r[4];
    s_last_cb_seen.a1 = s->r[5];
    s_last_cb_seen.a2 = s->r[6];
    s_last_cb_seen.ra = s->r[31];
    s_last_cb_seen.pc = s->pc;
    if (s_dispatching_index >= 0) {
        s->r[2] = s_test_callbacks[s_dispatching_index].ret_v0;
        if (s_test_callbacks[s_dispatching_index].renotify_once) {
            s_test_callbacks[s_dispatching_index].renotify_once = 0;
            s_test_callbacks[s_dispatching_index].pending = 1;
        }
        if (s_test_callbacks[s_dispatching_index].wake_owner_once) {
            s_test_callbacks[s_dispatching_index].wake_owner_once = 0;
            sched_thread_wakeup(s_test_callbacks[s_dispatching_index].owner);
        }
        if (s_test_callbacks[s_dispatching_index].vblank_once) {
            s_test_callbacks[s_dispatching_index].vblank_once = 0;
            s_vbl_count++;
        }
        if (s_test_callbacks[s_dispatching_index].service_once) {
            s_test_callbacks[s_dispatching_index].service_once = 0;
            scheduler_service_pending();
        }
    }
}

/* Mirrors hle.c's sr_thread_dispatch_callbacks: re-scans the table until a full pass
 * dispatches nothing new (so self/earlier-slot re-notification is picked up in the same
 * pump, not deferred), and auto-deletes ("used = 0") any callback that returns non-zero,
 * per the PSP kernel rule. Same call-frame helper (sr_callback_dispatch_one) the production
 * dispatcher uses, so the ABI order and register-preservation contract asserted elsewhere
 * are the ones guest callbacks really see -- not a hand-copied re-implementation. */
int sr_thread_dispatch_callbacks(void) {
    uint32_t thread_uid = sched_current_uid();
    int total_dispatched = 0;
    for (;;) {
        int dispatched_any = 0;
        for (int i = 0; i < 2; i++) {
            if (!(s_test_callbacks[i].used && s_test_callbacks[i].pending && s_test_callbacks[i].owner == thread_uid)) {
                continue;
            }
            dispatched_any = 1;
            total_dispatched++;
            s_test_callbacks[i].pending = 0;
            s_test_callbacks[i].executed++;
            s_dispatching_index = i;
            uint32_t ret = sr_callback_dispatch_one(s_cpu, s_test_callbacks[i].entry,
                                     s_test_callbacks[i].notify_count,
                                     s_test_callbacks[i].notify_arg,
                                     s_test_callbacks[i].common_arg,
                                     capture_dispatch_fn);
            s_dispatching_index = -1;
            if (ret != 0) {
                s_test_callbacks[i].used = 0;
            }
        }
        if (!dispatched_any) break;
    }
    return total_dispatched;
}

static void cb_sleep_test_body(CpuState *s) {
    (void)s;
    sched_thread_sleep_cb();
}

/* Direct regression guard on the production argument-packing helper (recomp.h),
 * independent of the scheduler plumbing above. */
static void test_callback_abi_packing(void) {
    CpuState cpu;
    memset(&cpu, 0xff, sizeof(cpu));
    sr_callback_pack_args(&cpu, 3, 0x12345678u, 0x9abcdef0u);
    expect(cpu.r[4] == 3u, "pack_args: $a0 is notify_count");
    expect(cpu.r[5] == 0x12345678u, "pack_args: $a1 is notify_arg");
    expect(cpu.r[6] == 0x9abcdef0u, "pack_args: $a2 is common_arg");
}

static struct {
    int invoked;
    CpuState seen;
    uint32_t target_arg;
} s_ctx_test_dispatch;

/* Stand-in "guest callback body": records the full context it was invoked with, then
 * clobbers a representative sample of callee-saved/HI-LO/FPU/VFPU state and returns a
 * nonzero $v0 -- exactly what a (possibly buggy) real callback might do -- so the test
 * below can prove sr_callback_dispatch_one restores the interrupted thread's context
 * regardless of what the callback did. */
static void context_check_dispatch_fn(CpuState *s, uint32_t target) {
    s_ctx_test_dispatch.invoked = 1;
    s_ctx_test_dispatch.seen = *s;
    s_ctx_test_dispatch.target_arg = target;
    s->r[2] = 1u;             /* $v0 return value */
    s->r[16] = 0xdeadbeefu;   /* $s0 */
    s->hi = 0u; s->lo = 0u;
    s->f[0] = 0.0f;
    s->vi[0] = 0u;
}

/* Production-facing regression for sr_callback_dispatch_one (recomp.h) -- the exact
 * function hle.c's sr_thread_dispatch_callbacks() calls, not a re-implementation. Proves
 * the fix for the "callback dispatch zeroes the entire CpuState" bug: a callback must run
 * as a nested call on the owning thread's LIVE register file (only args/$ra/$pc set), and
 * the interrupted context must be fully restored once the callback returns. */
static void test_callback_dispatch_one_preserves_context(void) {
    CpuState cpu;
    for (int i = 0; i < 32; i++) cpu.r[i] = 0x1000u + (uint32_t)i;
    cpu.hi = 0x2001u; cpu.lo = 0x2002u;
    cpu.pc = 0x3000u;
    for (int i = 0; i < 32; i++) cpu.fi[i] = 0x4000u + (uint32_t)i;
    cpu.fcr31 = 0x5001u; cpu.fpcond = 0x5002u;
    for (int i = 0; i < 128; i++) cpu.vi[i] = 0x6000u + (uint32_t)i;
    for (int i = 0; i < 16; i++) cpu.vfpuCtrl[i] = 0x7000u + (uint32_t)i;
    cpu.cop0[SR_CP0_STATUS] = 0x8001u;
    cpu.next_pc = 0x8002u; cpu.in_delay_slot = 0x8003u;
    cpu.flow_kind = 0x8004u; cpu.flow_target = 0x8005u;
    cpu.llbit = 1u;   /* an ll..sc window open in the interrupted thread */

    CpuState pre = cpu;
    memset(&s_ctx_test_dispatch, 0, sizeof(s_ctx_test_dispatch));

    sr_callback_dispatch_one(&cpu, 0x08900000u, 7, 0xaabbccddu, 0x11223344u,
                             context_check_dispatch_fn);

    expect(s_ctx_test_dispatch.invoked, "dispatch_fn was invoked");
    expect(s_ctx_test_dispatch.target_arg == 0x08900000u, "dispatch_fn received the callback entry as target");

    /* What the callback body saw while running: args packed per the PSP ABI, $ra is the
     * return sentinel, $pc is the entry -- and every non-argument register is exactly
     * what the interrupted thread had, proving the call frame is NOT zeroed. */
    CpuState *seen = &s_ctx_test_dispatch.seen;
    expect(seen->r[4] == 7u, "callback saw $a0 = notify_count");
    expect(seen->r[5] == 0xaabbccddu, "callback saw $a1 = notify_arg");
    expect(seen->r[6] == 0x11223344u, "callback saw $a2 = common_arg");
    expect(seen->r[31] == SR_HOST_RETURN_PC, "callback saw the host return address");
    expect(seen->pc == 0x08900000u, "callback saw $pc = entry");
    expect(seen->r[28] == pre.r[28], "callback inherited the interrupted thread's live $gp ($28)");
    expect(seen->r[26] == pre.r[26], "callback saw the interrupted thread's live k0 ($26)");
    expect(seen->r[16] == pre.r[16], "callback saw the interrupted thread's live $s0 ($16)");
    expect(seen->r[23] == pre.r[23], "callback saw the interrupted thread's live $s7 ($23)");
    expect(seen->r[30] == pre.r[30], "callback saw the interrupted thread's live $fp/$s8 ($30)");
    expect(seen->hi == pre.hi && seen->lo == pre.lo, "callback saw the interrupted thread's live HI/LO");
    expect(seen->fi[0] == pre.fi[0], "callback saw the interrupted thread's live FPU register file");
    expect(seen->fcr31 == pre.fcr31, "callback saw the interrupted thread's live FCR31");
    expect(seen->vi[0] == pre.vi[0], "callback saw the interrupted thread's live VFPU register file");
    expect(seen->vfpuCtrl[0] == pre.vfpuCtrl[0], "callback saw the interrupted thread's live VFPU control state");

    /* Once the callback returns, the interrupted thread's full context is restored --
     * including the return value ($v0), $s0, HI/LO, FPU and VFPU state the callback body
     * (intentionally, in this test) clobbered. */
    /* The single intended difference: returning from the callback ends the
     * interrupted thread's ll..sc window (MIPS32 LLbit is cleared by eret). */
    expect(cpu.llbit == 0u, "callback return clears the interrupted thread's LLbit");
    pre.llbit = 0u;
    expect(memcmp(&cpu, &pre, sizeof(CpuState)) == 0,
           "cpu context after sr_callback_dispatch_one matches the pre-call snapshot exactly");
}

static void test_callbacks_behavioral(void) {
    memset(s_test_callbacks, 0, sizeof(s_test_callbacks));
    s_test_callbacks[0].entry = 0x8888u;
    s_test_callbacks[0].common_arg = 0xaaaa1111u;
    
    s_test_uid_next = 0x200u;
    uint32_t tid = sched_create_thread(0x1000u, 16, 0x10000u);
    TCB *t = tcb_by_uid(tid);
    expect(t != NULL, "created callback sleep test thread");
    
    sched_start_thread(tid, 0, 0);
    g_test_body = cb_sleep_test_body;
    int idx = index_of_uid(tid);
    run_one_slice(idx);
    
    expect(t->state == TH_WAIT_OBJ, "thread is blocked on SleepCB");
    expect(t->sleeping == 1, "thread is marked sleeping");
    expect(t->is_cb_wait == 1, "thread has is_cb_wait set while in SleepCB");

    /* Snapshot of the thread's context before any callback ever ran, so we can prove
     * sr_callback_dispatch_one restores it exactly once the callback returns. */
    CpuState pre_cb_saved = t->saved;

    s_test_callbacks[0].owner = tid;
    s_test_callbacks[0].used = 1;
    s_test_callbacks[0].pending = 1;
    s_test_callbacks[0].notify_arg = 0xbbbb2222u;
    s_test_callbacks[0].notify_count = 1;
    memset(&s_last_cb_seen, 0, sizeof(s_last_cb_seen));

    sched_wake_callbacks(tid);
    expect(t->state == TH_READY, "thread is READY after wake_callbacks");
    expect(t->wake == s_vtime_us, "thread wake timer reset to current virtual time");

    run_one_slice(idx);
    expect(s_test_callbacks[0].executed == 1, "callback function executed");
    expect(t->state == TH_WAIT_OBJ, "thread goes back to sleep after callback dispatch");

    /* What the callback body itself observed while running (captured inside
     * capture_dispatch_fn, before sr_callback_dispatch_one restores the context). */
    expect(s_last_cb_seen.captured, "callback dispatch_fn was invoked");
    expect(s_last_cb_seen.a0 == 1u, "callback saw $a0 = notify_count");
    expect(s_last_cb_seen.a1 == 0xbbbb2222u, "callback saw $a1 = notify_arg");
    expect(s_last_cb_seen.a2 == 0xaaaa1111u, "callback saw $a2 = common_arg");
    expect(s_last_cb_seen.ra == SR_HOST_RETURN_PC, "callback saw the host return address");
    expect(s_last_cb_seen.pc == s_test_callbacks[0].entry, "callback saw $pc = entry");

    /* Once the callback returns, the interrupted thread's context is restored exactly --
     * the notify/common args do NOT leak into the resumed thread's register state. */
    expect(memcmp(&t->saved, &pre_cb_saved, sizeof(CpuState)) == 0,
           "thread context after callback dispatch matches pre-dispatch snapshot exactly");

    sched_thread_wakeup(tid);
    expect(t->state == TH_READY, "thread is ready after wakeup");
    
    run_one_slice(idx);
    expect(t->state == TH_DORMANT, "thread finished cleanly");
    
    sched_terminate_thread(tid);
}

static void test_callback_renotifies_itself_dispatched_same_pass(void) {
    memset(s_test_callbacks, 0, sizeof(s_test_callbacks));
    s_test_callbacks[0].entry = 0x9999u;
    s_test_callbacks[0].renotify_once = 1;

    s_test_uid_next = 0x400u;
    uint32_t tid = sched_create_thread(0x1000u, 16, 0x10000u);
    TCB *t = tcb_by_uid(tid);
    expect(t != NULL, "created renotify test thread");

    sched_start_thread(tid, 0, 0);
    g_test_body = cb_sleep_test_body;
    int idx = index_of_uid(tid);
    run_one_slice(idx);
    expect(t->state == TH_WAIT_OBJ, "thread is blocked on SleepCB");

    s_test_callbacks[0].owner = tid;
    s_test_callbacks[0].used = 1;
    s_test_callbacks[0].pending = 1;

    sched_wake_callbacks(tid);
    run_one_slice(idx);

    /* A single external wake pumped BOTH the original notification and the callback's
     * own self-renotification, within the same sr_thread_dispatch_callbacks() pass loop --
     * proving re-notification during dispatch isn't deferred to a later external check. */
    expect(s_test_callbacks[0].executed == 2,
           "self-renotifying callback is dispatched twice within one dispatch pump");
    expect(t->state == TH_WAIT_OBJ, "thread goes back to sleep once no callback remains pending");

    sched_thread_wakeup(tid);
    run_one_slice(idx);
    expect(t->state == TH_DORMANT, "thread finished cleanly");
    sched_terminate_thread(tid);
}

static void test_callback_auto_deletes_on_nonzero_return(void) {
    memset(s_test_callbacks, 0, sizeof(s_test_callbacks));
    s_test_callbacks[0].entry = 0xaaaa0u;
    s_test_callbacks[0].ret_v0 = 1u;   /* nonzero return -> auto-delete */
    s_test_callbacks[1].entry = 0xbbbb0u;
    s_test_callbacks[1].ret_v0 = 0u;   /* zero return -> stays registered */

    s_test_uid_next = 0x500u;
    uint32_t tid = sched_create_thread(0x1000u, 16, 0x10000u);
    TCB *t = tcb_by_uid(tid);
    expect(t != NULL, "created auto-delete test thread");

    sched_start_thread(tid, 0, 0);
    g_test_body = cb_sleep_test_body;
    int idx = index_of_uid(tid);
    run_one_slice(idx);
    expect(t->state == TH_WAIT_OBJ, "thread is blocked on SleepCB");

    s_test_callbacks[0].owner = tid;
    s_test_callbacks[0].used = 1;
    s_test_callbacks[0].pending = 1;
    s_test_callbacks[1].owner = tid;
    s_test_callbacks[1].used = 1;
    s_test_callbacks[1].pending = 1;

    sched_wake_callbacks(tid);
    run_one_slice(idx);

    expect(s_test_callbacks[0].executed == 1, "nonzero-return callback ran once");
    expect(s_test_callbacks[0].used == 0,
           "callback that returned non-zero is auto-deleted (used cleared)");
    expect(s_test_callbacks[1].executed == 1, "zero-return callback ran once");
    expect(s_test_callbacks[1].used == 1,
           "callback that returned zero stays registered (not deleted)");

    sched_thread_wakeup(tid);
    run_one_slice(idx);
    expect(t->state == TH_DORMANT, "thread finished cleanly");
    sched_terminate_thread(tid);
}

/* The internal callback pump returns an invocation count so wait implementations can
 * tell whether work ran. sceKernelCheckCallback itself deliberately collapses this to
 * the PSP hardware's Boolean 0/1 ABI. Exercise the internal count directly: two pending
 * callbacks, one self-renotifying once, must report 3 total dispatches, then 0. */
static void test_dispatch_callbacks_returns_total_count(void) {
    reset_sched();
    memset(s_test_callbacks, 0, sizeof(s_test_callbacks));
    int idx = mk(0x600u, TH_RUNNING, 20);
    s_cur = idx;

    s_test_callbacks[0].entry = 0x1111u;
    s_test_callbacks[0].owner = s_tcb[idx].uid;
    s_test_callbacks[0].used = 1;
    s_test_callbacks[0].pending = 1;
    s_test_callbacks[0].renotify_once = 1;   /* dispatched twice within the pump */

    s_test_callbacks[1].entry = 0x2222u;
    s_test_callbacks[1].owner = s_tcb[idx].uid;
    s_test_callbacks[1].used = 1;
    s_test_callbacks[1].pending = 1;

    int total = sr_thread_dispatch_callbacks();
    expect(total == 3,
           "dispatch pump returns the TOTAL invocation count (cb0 fires twice via "
           "self-renotify, cb1 once), not a 0/1 boolean");
    expect(sr_thread_dispatch_callbacks() == 0, "a pump with nothing pending returns 0");

    s_cur = -1;
}

/* Regression: a wakeup delivered while a SleepCB thread is dispatching callbacks
 * must not be lost. During dispatch the thread has sleeping=1 but state!=TH_WAIT_OBJ,
 * so sched_thread_wakeup banks it (wakeups++) rather than readying the thread. The
 * SleepCB loop must consume that banked wakeup on its next iteration instead of
 * blocking on it forever. */
static void test_sleepcb_consumes_wakeup_banked_during_dispatch(void) {
    memset(s_test_callbacks, 0, sizeof(s_test_callbacks));
    s_test_callbacks[0].entry = 0x9999u;

    s_test_uid_next = 0x200u;
    uint32_t tid = sched_create_thread(0x1000u, 16, 0x10000u);
    TCB *t = tcb_by_uid(tid);
    expect(t != NULL, "created banked-wakeup test thread");

    sched_start_thread(tid, 0, 0);
    g_test_body = cb_sleep_test_body;
    int idx = index_of_uid(tid);
    run_one_slice(idx);
    expect(t->state == TH_WAIT_OBJ, "thread blocked on SleepCB before any callback");

    /* A callback that wakes its own owner while being dispatched. */
    s_test_callbacks[0].owner = tid;
    s_test_callbacks[0].used = 1;
    s_test_callbacks[0].pending = 1;
    s_test_callbacks[0].notify_count = 1;
    s_test_callbacks[0].wake_owner_once = 1;

    sched_wake_callbacks(tid);
    expect(t->state == TH_READY, "thread READY to run its pending callback");

    run_one_slice(idx);
    expect(s_test_callbacks[0].executed == 1, "callback ran");
    /* The wakeup the callback banked mid-dispatch must have been consumed, so the
     * thread ran to completion in this slice rather than re-blocking on SleepCB. */
    expect(t->wakeups == 0, "banked wakeup was consumed, not stranded");
    expect(t->state == TH_DORMANT,
           "thread finished after consuming the banked wakeup (not stuck in SleepCB)");

    sched_terminate_thread(tid);
}

static void non_cb_sleep_test_body(CpuState *s) {
    (void)s;
    sched_thread_sleep();
}

static void test_wake_callbacks_no_op_on_non_cb_wait(void) {
    s_test_uid_next = 0x300u;
    uint32_t tid = sched_create_thread(0x2000u, 16, 0x10000u);
    TCB *t = tcb_by_uid(tid);
    expect(t != NULL, "created non-callback sleep test thread");
    
    sched_start_thread(tid, 0, 0);
    g_test_body = non_cb_sleep_test_body;
    int idx = index_of_uid(tid);
    run_one_slice(idx);
    
    expect(t->state == TH_WAIT_OBJ, "thread is blocked on normal Sleep");
    expect(t->is_cb_wait == 0, "thread does not have is_cb_wait set");
    
    sched_wake_callbacks(tid);
    expect(t->state == TH_WAIT_OBJ, "thread remains blocked since it is not in CB-wait");
    
    sched_thread_wakeup(tid);
    expect(t->state == TH_READY, "thread is ready after normal wakeup");
    
    run_one_slice(idx);
    expect(t->state == TH_DORMANT, "thread finished cleanly");
    
    sched_terminate_thread(tid);
}

/* PSP clock reads are observations of scheduler time, not scheduler turns.  In
 * particular, polling a clock from a busy loop must not manufacture elapsed
 * guest time just because the host made another HLE call. */
static void test_clock_reads_are_observational(void) {
    reset_sched();
    s_pace_on = 0;                 /* deterministic/turbo fixture, no host clock */
    s_vtime_us = 424242u;
    uint64_t before = s_vtime_us;
    for (int i = 0; i < 32; i++) {
        (void)sched_vtime_us();
        sched_vtime_refresh();
    }
    expect(s_vtime_us == before,
           "repeated scheduler clock reads do not advance guest time");

    s_pending_interrupts = 0;
    s_vbl_next_us = 0;
    s_vtime_us = UINT64_MAX - 2u;
    expect(sched_vtime_deadline_after(3u) == UINT64_MAX,
           "scheduler deadline arithmetic saturates instead of wrapping");
    s_vtime_us = UINT64_MAX;
    scheduler_latch_due_events();
    expect((s_pending_interrupts & SCHED_INTR_VBLANK) != 0u &&
           s_vbl_next_us == UINT64_MAX,
           "monotonic timeline saturates and coalesces a long overdue VBLANK");
}

/* Interrupt suspension freezes dispatch, not the monotonic timeline.  Missed
 * VBLANKs coalesce into one source bit; an unrelated pending source remains
 * latched until its own handler is implemented.  Restoring the outer token
 * services the eligible work and leaves the interrupted low-priority thread
 * ready for the normal post-interrupt selection. */
static void test_pending_interrupts_progress_and_resume(void) {
    reset_sched();
    s_pace_on = 0;
    int low = mk(0x210u, TH_RUNNING, 40);
    int waiter = mk(0x211u, TH_WAIT_OBJ, 10);
    s_tcb[waiter].wait_obj = VBLANK_WAIT_OBJ;
    s_tcb[waiter].wake = (uint64_t)-1;
    s_cur = low;
    memset(&g_cpu_store, 0, sizeof(g_cpu_store));

    uint32_t outer = sched_suspend_interrupts();
    expect(outer == 1u, "outer SuspendIntr returns the enabled token");
    uint64_t before = s_vtime_us;
    sr_yield(&g_cpu_store);
    expect(s_vtime_us > before,
           "scheduler time advances while interrupts are disabled");
    expect((sched_pending_interrupts() & SCHED_INTR_VBLANK) != 0u,
           "elapsed VBLANK becomes pending while interrupts are disabled");
    expect(g_test_vblank_delivered == 0u,
           "disabled interrupts defer VBLANK delivery");
    expect(s_tcb[waiter].state == TH_WAIT_OBJ,
           "a VBLANK waiter remains blocked until delivery");

    uint32_t inner = sched_suspend_interrupts();
    expect(inner == 0u, "nested SuspendIntr returns the disabled token");
    sched_raise_interrupt(SCHED_INTR_GE);
    sched_resume_interrupts(inner);
    expect(!sched_interrupts_enabled(),
           "restoring token 0 keeps interrupts disabled");
    expect((sched_pending_interrupts() & SCHED_INTR_GE) != 0u,
           "an unrelated pending source survives a disabled restore");
    expect(g_test_vblank_delivered == 0u,
           "token-0 restore does not deliver pending work");

    sched_resume_interrupts(0xDEADBEEFu);
    expect(!sched_interrupts_enabled(),
           "an invalid resume token cannot re-enable suspended interrupts");

    sched_resume_interrupts(outer);
    expect(sched_interrupts_enabled(),
           "restoring the outer token re-enables interrupts");
    /* Two episodes, and the count is the whole point.  The period whose deadline
     * was already due when the fixture started elapsed with the I-bit SET, so the
     * PSP would have taken it before the mask: the mask must not destroy it.  The
     * one period the mask itself covered collapses to the single coalesced
     * delivery the hardware probe measured.  The old expectation was 1, which is
     * the flagship's delivered-rate defect in miniature: a title that masks around
     * every allocation paid one period per mask. */
    expect(g_test_vblank_delivered == 2u,
           "resume delivers the pre-mask backlog plus one coalesced masked episode");
    expect((sched_pending_interrupts() & SCHED_INTR_VBLANK) == 0u,
           "delivered VBLANK is removed from the pending set");
    expect((sched_pending_interrupts() & SCHED_INTR_GE) != 0u,
           "unhandled interrupt source remains pending after VBLANK service");
    expect(s_tcb[waiter].state == TH_READY,
           "resume delivery readies the VBLANK waiter");
    expect(s_tcb[low].state == TH_READY,
           "resume requests a post-interrupt reschedule for a higher-priority waiter");

    sched_resume_interrupts(inner);
    expect(!sched_interrupts_enabled(),
           "a later inner token can disable interrupts again");
    expect(g_test_vblank_delivered == 2u,
           "re-disabling after service does not redeliver the same VBLANK");
}

/* The VBLANK entry is a nested interrupt frame.  The handler receives only the
 * hardware-owned entry state, while the interrupted CpuState is restored even
 * when the handler mutates registers or raises another source. */
static void test_interrupt_frame_is_restored(void) {
    reset_sched();
    s_pace_on = 0;
    s_vbl_next_us = UINT64_MAX;
    int running = mk(0x220u, TH_RUNNING, 20);
    s_cur = running;
    g_test_vblank_handler = 0x00001234u;
    g_test_vblank_no = 7u;
    g_test_vblank_arg = 0x0abcd000u;
    g_test_handler_raise_ge = 1;
    g_cpu_store.pc = 0x11112222u;
    g_cpu_store.r[4] = 0xdead0004u;   /* the interrupted frame's own a0/a1 must not leak in */
    g_cpu_store.r[5] = 0xdead0005u;
    g_cpu_store.r[16] = 0x33334444u;
    g_cpu_store.r[28] = 0x55556666u;
    g_cpu_store.r[29] = 0x77778888u;
    s_gp = 0x00abc000u;   /* the module-GP latch, deliberately != the interrupted $gp */
    g_cpu_store.r[31] = 0x9999aaaau;
    g_cpu_store.vfpuCtrl[0] = 0x12345678u;
    CpuState interrupted;
    memcpy(&interrupted, &g_cpu_store, sizeof(interrupted));

    sched_raise_interrupt(SCHED_INTR_VBLANK);
    sched_resume_interrupts(1u);
    expect(g_test_handler_calls == 1u,
           "eligible VBLANK invokes the registered handler once");
    expect(g_test_handler_seen.pc == g_test_vblank_handler &&
           g_test_handler_seen.r[16] == interrupted.r[16] &&
           g_test_handler_seen.r[29] == SR_VBLANK_STACK_TOP &&
           g_test_handler_seen.r[31] == SR_HOST_RETURN_PC,
           "handler sees the preserved interrupted frame plus kernel entry state");
    expect(memcmp(&g_cpu_store, &interrupted, sizeof(interrupted)) == 0,
           "handler register mutations do not leak into the interrupted thread");
    /* handler(no, arg): the PSP sub-interrupt handler signature (PSPSDK pspintrman.h). A
     * retail handler reads its event-flag id from 4(a1); with the arg in a0 it set flag 0. */
    expect(g_test_handler_seen.r[4] == 7u && g_test_handler_seen.r[5] == 0x0abcd000u,
           "handler receives (sub-interrupt number, arg) in (a0, a1)");
    expect((sched_pending_interrupts() & SCHED_INTR_GE) != 0u,
           "a source raised by the handler remains pending for its own service path");

    /* SEPARATE BOUNDARY, MEASURED NOT FIXED: the VBLANK interrupt frame is the one
     * nested-call shape in this runtime that does NOT inherit $gp from the context it
     * interrupted.  deliver_vblank() restores the interrupted register file and then
     * overwrites $28 from the file-scope s_gp latch, which sr_yield() updates from
     * whichever guest context most recently yielded with a non-zero $gp -- any thread,
     * including a nested GE/MPEG callee.  Every other nested call inherits $gp from its
     * own caller: sr_callback_dispatch_one() says so explicitly, and the GE/MPEG
     * marshalling copies save.r[28].  With a single loaded module the two agree, so this
     * is latent rather than observed; it stops agreeing the moment a second module with
     * its own GP exists.  Recorded so the provenance is stated instead of assumed, and
     * so a deliberate change to it fails here rather than drifting. */
    expect(g_test_handler_seen.r[28] == s_gp,
           "MEASURED: the VBLANK handler's $gp is the s_gp latch");
    expect(g_test_handler_seen.r[28] != interrupted.r[28],
           "MEASURED, NOT FIXED: the VBLANK handler does NOT inherit the interrupted "
           "thread's own $gp, unlike every other nested call in this runtime");
}

/* A title can keep two VBLANK sub-interrupt handlers at once (a frame counter on 0 and a
 * video player's on 1). One VBLANK runs both, in number order, each from the interrupted
 * frame with its own (no, arg); the first handler's register writes do not reach the second,
 * and the interrupted thread gets its frame back after the last one. */
static void test_vblank_runs_every_enabled_subintr(void) {
    reset_sched();
    s_pace_on = 0;
    s_vbl_next_us = UINT64_MAX;
    int running = mk(0x221u, TH_RUNNING, 20);
    s_cur = running;
    g_test_vblank_handler = 0x00001234u;
    g_test_vblank_no = 0u;
    g_test_vblank_arg = 0x0000a000u;
    g_test_vblank2_handler = 0x00005678u;
    g_test_vblank2_no = 1u;
    g_test_vblank2_arg = 0x0000b000u;
    g_cpu_store.pc = 0x11112222u;
    g_cpu_store.r[16] = 0x33334444u;
    g_cpu_store.r[29] = 0x77778888u;
    CpuState interrupted;
    memcpy(&interrupted, &g_cpu_store, sizeof(interrupted));

    sched_raise_interrupt(SCHED_INTR_VBLANK);
    sched_resume_interrupts(1u);
    expect(g_test_handler_order_n == 2u && g_test_handler_order[0] == 0x00001234u &&
               g_test_handler_order[1] == 0x00005678u,
           "one VBLANK runs both enabled sub-interrupt handlers, in number order");
    expect(g_test_handler_seen.r[4] == 0u && g_test_handler_seen.r[5] == 0x0000a000u &&
               g_test_handler2_seen.r[4] == 1u && g_test_handler2_seen.r[5] == 0x0000b000u,
           "each handler receives its own (sub-interrupt number, arg)");
    expect(g_test_handler2_seen.r[16] == interrupted.r[16] &&
               g_test_handler2_seen.r[29] == SR_VBLANK_STACK_TOP &&
               g_test_handler2_seen.r[31] == SR_HOST_RETURN_PC && g_test_handler2_seen.pc == 0x00005678u,
           "the second handler starts from the interrupted frame, not the first handler's");
    expect(memcmp(&g_cpu_store, &interrupted, sizeof(interrupted)) == 0,
           "the interrupted thread gets its frame back after the last handler");
}

/* #70 slice A -- paced mode owns its clock, and the owner is the host.
 *
 * With vblank pacing ON (the production profile) guest virtual time is a SAMPLE of the
 * host monotonic clock: s_vtime_us may catch up to host time, never overtake it. The
 * yield path's "nobody else is runnable" branch used to advance the virtual clock to
 * the soonest future waiter deadline in BOTH modes. In paced mode that manufactures
 * guest time out of nothing -- a busy-waiting thread with a distant sleeper beside it
 * pushes s_vtime_us (and every delay, timed wait and VBLANK deadline derived from it)
 * ahead of real time, which is the guest-runs-fast half of the measured #70 drift.
 *
 * Fixture: host monotonic time is pinned well below a future waiter's deadline, the
 * waiter exists, and the scheduler is driven repeatedly. The asserted invariant is
 * ownership, not a rate: virtual time never exceeds the sampled host time merely
 * because a waiter would like it to. */
/* #1296: a timed wait that comes due between the idle pick and the idle wait's clock sample
 * runs at once. It used to fall into the vblank branch and wait up to a whole period on the
 * host. MUTANT: without the due-thread return, the first check reads 16683 us (the next
 * vblank) instead of 1200 us. */
static void test_idle_wait_runs_a_wait_that_came_due(void) {
    reset_sched();
    begin_clock_fixture(1, 0u);
    s_vbl_next_us = 16683u;
    s_vbl_next_ns = 16683333u;                /* the next vblank, 16.7 ms out */
    int waiter = mk(0x234u, TH_WAIT_DELAY, 16);
    s_tcb[waiter].wake = 1000u;
    s_cur = -1;
    set_host_us(1200u);                       /* its deadline passed after the idle pick */
    sched_idle_wait();
    expect(g_test_host_ns == 1200000u,
           "idle wait: a timed wait already due costs no host wait");
    expect(pick_next() == waiter && s_tcb[waiter].state == TH_READY,
           "idle wait: the next pick runs the thread whose wait came due");

    /* A suspended thread's due deadline cannot be run, so the idle wait still waits. */
    reset_sched();
    begin_clock_fixture(1, 0u);
    s_vbl_next_us = 16683u;
    s_vbl_next_ns = 16683333u;
    int held = mk(0x235u, TH_WAIT_DELAY, 16);
    s_tcb[held].wake = 1000u;
    s_tcb[held].suspended = 1;
    s_cur = -1;
    set_host_us(1200u);
    sched_idle_wait();
    expect(g_test_host_ns >= 16683333u,
           "idle wait: a suspended thread's due deadline still waits for the vblank");

    /* A deadline ahead of the vblank keeps its precise sleep. */
    reset_sched();
    begin_clock_fixture(1, 0u);
    s_vbl_next_us = 16683u;
    s_vbl_next_ns = 16683333u;
    int sleeper = mk(0x236u, TH_WAIT_DELAY, 16);
    s_tcb[sleeper].wake = 5000u;
    s_cur = -1;
    set_host_us(1200u);
    sched_idle_wait();
    expect(g_test_host_ns == 5000000u,
           "idle wait: a future deadline before the vblank is slept to exactly");
    s_host_ns_fn = NULL;
}

/* #1296: a virtual clock with nothing to run goes to a deadline that comes before the next
 * VBLANK, as the paced clock sleeps to it. It used to add a whole display period, so a thread
 * that waited 100 us for the UMD drive woke up to 16.7 ms late whenever it was the only one.
 * A later deadline stops first at the VBLANK. */
static void test_idle_virtual_clock_stops_at_a_deadline_before_the_vblank(void) {
    reset_sched();
    begin_clock_fixture(0, 0u);
    s_det_clock = 1;
    s_det_slice_us = 100u;
    s_vbl_next_us = 16683u;
    int waiter = mk(0x237u, TH_WAIT_DELAY, 16);
    s_tcb[waiter].wake = 300u;
    s_cur = -1;
    sched_idle_wait();
    expect(s_vtime_us == 300u,
           "idle wait, deterministic clock: a deadline before the vblank is reached exactly");
    expect(s_pending_vblanks == 0u && !(s_pending_interrupts & SCHED_INTR_VBLANK),
           "idle wait, deterministic clock: no vblank is raised on the way to that deadline");
    expect(pick_next() == waiter && s_tcb[waiter].state == TH_READY,
           "idle wait, deterministic clock: the thread whose wait ended runs next");

    /* No idle slice, even when the running quantum would cover the wait. */
    reset_sched();
    begin_clock_fixture(0, 0u);
    s_det_clock = 1;
    s_det_slice_us = 100u;
    s_vbl_next_us = 16683u;
    int brief = mk(0x23au, TH_WAIT_DELAY, 16);
    s_tcb[brief].wake = 100u;
    s_cur = -1;
    sched_idle_wait();
    expect(s_vtime_us == 100u && s_pending_vblanks == 0u && pick_next() == brief,
           "idle wait, deterministic clock: a wait due before the VBLANK runs with no display-period step");
    reset_sched();
    begin_clock_fixture(0, 0u);
    s_det_clock = 0;
    s_vbl_next_us = 16683u;
    int turbo_brief = mk(0x23bu, TH_WAIT_DELAY, 16);
    s_tcb[turbo_brief].wake = 5000u;
    s_cur = -1;
    sched_idle_wait();
    expect(s_vtime_us == 5000u && pick_next() == turbo_brief,
           "idle wait, turbo clock: a 5 ms wait costs no 10 ms running slice");

    /* The transfer window ends first. Stand in for pick_next by retiring it. */
    reset_sched();
    begin_clock_fixture(0, 0u);
    s_det_clock = 1;
    s_det_slice_us = 100u;
    s_vbl_next_us = 16683u;
    int behind = mk(0x23cu, TH_WAIT_DELAY, 16);
    s_tcb[behind].wake = 300u;
    s_xfer_obj = 0x5a5a0001u;
    s_xfer_owner_uid = 0u;
    s_xfer_reserved = 0;
    s_xfer_deadline = 50u;
    s_cur = -1;
    sched_idle_wait();
    expect(s_vtime_us == 50u && s_pending_vblanks == 0u,
           "idle wait, deterministic clock: a due source that is not a thread's is left to the caller, with no step");
    sched_transfer_reset();
    sched_idle_wait();
    expect(s_vtime_us == 300u && pick_next() == behind,
           "idle wait, deterministic clock: the thread still waiting is then reached exactly");

    /* A deadline after the next vblank: stop at the edge. */
    reset_sched();
    begin_clock_fixture(0, 0u);
    s_det_clock = 1;
    s_det_slice_us = 100u;
    s_vbl_next_us = 16683u;
    int late = mk(0x238u, TH_WAIT_DELAY, 16);
    s_tcb[late].wake = 20000u;
    s_cur = -1;
    sched_idle_wait();
    expect(s_vtime_us == 16683u && s_tcb[late].state == TH_WAIT_DELAY,
           "idle wait, deterministic clock: a deadline past the vblank stops at its edge");

    /* A deadline already behind the clock (its thread is suspended) does not hold it. */
    reset_sched();
    begin_clock_fixture(0, 0u);
    s_det_clock = 1;
    s_det_slice_us = 100u;
    s_vbl_next_us = 16683u;
    int held = mk(0x239u, TH_WAIT_DELAY, 16);
    s_vtime_us = 100u;
    s_tcb[held].wake = 50u;
    s_tcb[held].suspended = 1;
    s_cur = -1;
    sched_idle_wait();
    expect(s_vtime_us == 16683u,
           "idle wait, deterministic clock: a past deadline permits the step to the edge");

    /* The same suspended thread does not hide a later deadline: that one is reached exactly. */
    reset_sched();
    begin_clock_fixture(0, 0u);
    s_det_clock = 1;
    s_det_slice_us = 100u;
    s_vbl_next_us = 16683u;
    int stale = mk(0x23du, TH_WAIT_DELAY, 16);
    s_vtime_us = 100u;
    s_tcb[stale].wake = 50u;
    s_tcb[stale].suspended = 1;
    int next = mk(0x23eu, TH_WAIT_DELAY, 16);
    s_tcb[next].wake = 700u;
    s_cur = -1;
    sched_idle_wait();
    expect(s_vtime_us == 700u && pick_next() == next,
           "idle wait, deterministic clock: a deadline behind the clock does not hide the next one");
    s_det_clock = 0;
    s_det_slice_us = SCHED_DET_SLICE_US_DEFAULT;
    s_host_ns_fn = NULL;
}

/* #2361: host work runs on the worker's thread, never the caller's; an item is done only when
 * its call has returned; finishing reports how long the call took; and an abandoned item's
 * context is dropped exactly once, by the worker when the call was still running and by the
 * abandoning thread when it had finished.
 * MUTANT: sched_host_work_abandon drops at once whatever the state -- the blocked call's
 *   context is dropped while the call still uses it (dropped-while-running reads 1).
 * MUTANT: the worker never drops an abandoned item -- its drop count stays 0.
 * MUTANT: sched_host_work_done reads done before the call returns -- the first check fails. */
typedef struct {
    SDL_Semaphore *gate;       /* the call blocks on it; NULL = returns at once */
    SDL_AtomicInt ran, running, dropped, dropped_while_running;
    SDL_ThreadID thread;
} HostWorkProbe;

static SDL_TLSID g_worker_tls;
static SDL_AtomicInt g_workers_ended;
static void SDLCALL host_worker_ended(void *unused) {
    (void)unused;
    SDL_AddAtomicInt(&g_workers_ended, 1);
}

static void host_work_probe_run(void *ctx) {
    HostWorkProbe *p = (HostWorkProbe *)ctx;
    (void)SDL_SetTLS(&g_worker_tls, &g_workers_ended, host_worker_ended);
    p->thread = SDL_GetCurrentThreadID();
    SDL_SetAtomicInt(&p->running, 1);
    if (p->gate) SDL_WaitSemaphore(p->gate);
    SDL_AddAtomicInt(&p->ran, 1);
    SDL_SetAtomicInt(&p->running, 0);
}

static void host_work_probe_drop(void *ctx) {
    HostWorkProbe *p = (HostWorkProbe *)ctx;
    if (SDL_GetAtomicInt(&p->running)) SDL_AddAtomicInt(&p->dropped_while_running, 1);
    SDL_AddAtomicInt(&p->dropped, 1);
}

/* Wait (host time, 5 s at most) until *value reaches `want`. */
static int host_work_probe_reaches(SDL_AtomicInt *value, int want) {
    const uint64_t give_up = SDL_GetTicksNS() + 5000000000ull;
    while (SDL_GetAtomicInt(value) < want && SDL_GetTicksNS() < give_up) SDL_Delay(1);
    return SDL_GetAtomicInt(value) >= want;
}

static void test_host_work_runs_off_the_scheduler_thread(void) {
    reset_sched();
    const int handlers = g_exit_handlers;
    begin_clock_fixture(0, 0u);
    s_host_ns_fn = NULL;
    expect(!sched_host_work_usable(),
           "host work: a virtual clock, or no guest thread, keeps the caller's own call");

    /* A call that blocks: not done until it returns, and it runs on another thread. */
    static HostWorkProbe blocked;
    memset(&blocked, 0, sizeof(blocked));
    blocked.gate = SDL_CreateSemaphore(0);
    SrHostWork *work = sched_host_work_submit(host_work_probe_run, host_work_probe_drop, &blocked);
    expect(work != NULL && blocked.gate != NULL, "host work: an item is accepted");
    if (!work || !blocked.gate) return;
    expect(host_work_probe_reaches(&blocked.running, 1) && !sched_host_work_done(work),
           "host work: the call is running and the item is not done while it blocks");
    SDL_SignalSemaphore(blocked.gate);
    expect(host_work_probe_reaches(&blocked.ran, 1), "host work: the released call returns");
    const uint64_t give_up = SDL_GetTicksNS() + 5000000000ull;
    while (!sched_host_work_done(work) && SDL_GetTicksNS() < give_up) SDL_Delay(1);
    expect(sched_host_work_done(work) && blocked.thread != SDL_GetCurrentThreadID(),
           "host work: the item is done once the call returned, on the worker's thread");
    (void)sched_host_work_finish(work);
    expect(SDL_GetAtomicInt(&blocked.dropped) == 0 && SDL_GetAtomicInt(&blocked.ran) == 1,
           "host work: a finished item is not dropped: its context stays the submitter's");

    /* Abandoned while the call still runs: the worker drops it after the call returns. */
    static HostWorkProbe orphan;
    memset(&orphan, 0, sizeof(orphan));
    orphan.gate = blocked.gate;
    work = sched_host_work_submit(host_work_probe_run, host_work_probe_drop, &orphan);
    expect(work != NULL && host_work_probe_reaches(&orphan.running, 1), "host work: a second call is running");
    sched_host_work_abandon(work);
    expect(SDL_GetAtomicInt(&orphan.dropped) == 0,
           "host work: an item abandoned while its call runs is not dropped yet");
    SDL_SignalSemaphore(orphan.gate);
    expect(host_work_probe_reaches(&orphan.dropped, 1) && SDL_GetAtomicInt(&orphan.dropped) == 1 &&
               SDL_GetAtomicInt(&orphan.dropped_while_running) == 0 && SDL_GetAtomicInt(&orphan.ran) == 1,
           "host work: the worker drops an abandoned item once, after its call returned");

    /* Abandoned after the call returned: dropped at once, by the abandoning thread. */
    static HostWorkProbe late;
    memset(&late, 0, sizeof(late));
    work = sched_host_work_submit(host_work_probe_run, host_work_probe_drop, &late);
    expect(work != NULL && host_work_probe_reaches(&late.ran, 1), "host work: a third call returns");
    const uint64_t give_up_late = SDL_GetTicksNS() + 5000000000ull;
    while (!sched_host_work_done(work) && SDL_GetTicksNS() < give_up_late) SDL_Delay(1);
    sched_host_work_abandon(work);
    expect(SDL_GetAtomicInt(&late.dropped) == 1 && SDL_GetAtomicInt(&late.ran) == 1,
           "host work: an item abandoned after its call returned is dropped at once, once");
    SDL_DestroySemaphore(blocked.gate);

    expect(g_exit_handlers == handlers + 1 && g_exit_handler == sched_host_work_stop,
           "host work: a started worker registers its stop once");
    sched_host_work_stop();
    expect(SDL_GetAtomicInt(&g_workers_ended) == 1, "host work: stop joins an idle worker");
}

/* Hold the first call until stop has closed the queue. A timeout fails the test even if the
 * worker eventually ends. The TLS destructor records thread exit, after the call returns. */
static void host_work_wait_for_stop(void *ctx) {
    HostWorkProbe *p = (HostWorkProbe *)ctx;
    (void)SDL_SetTLS(&g_worker_tls, &g_workers_ended, host_worker_ended);
    SDL_SetAtomicInt(&p->running, 1);
    const uint64_t give_up = SDL_GetTicksNS() + 5000000000ull;
    while (s_host_work_state >= 0 && SDL_GetTicksNS() < give_up) SDL_Delay(1);
    if (s_host_work_state < 0) SDL_AddAtomicInt(&p->ran, 1);
    SDL_SetAtomicInt(&p->running, 0);
}

/* #6079: losing the join returns before the TLS destructor. Draining the queue runs a
 * second call. Freeing every queued item leaves the GUI with a dangling handle. */
static void test_host_work_stop_with_pending_calls(void) {
    if (SDL_GetAtomicInt(&g_workers_ended) != 1) return;   /* the idle stop above failed */
    SDL_DestroyCondition(s_host_work_cond);
    SDL_DestroyMutex(s_host_work_mutex);
    s_host_work_state = 0;   /* a fresh worker for this case */
    static HostWorkProbe active, queued, orphan;
    SrHostWork *first = sched_host_work_submit(host_work_wait_for_stop, host_work_probe_drop, &active);
    expect(first && host_work_probe_reaches(&active.running, 1), "host work: first call is in progress");
    SrHostWork *next = sched_host_work_submit(host_work_probe_run, host_work_probe_drop, &queued);
    SrHostWork *last = sched_host_work_submit(host_work_probe_run, host_work_probe_drop, &orphan);
    expect(next && last, "host work: two calls queued behind it");
    sched_host_work_abandon(last);
    sched_host_work_stop();
    expect(SDL_GetAtomicInt(&g_workers_ended) == 2, "host work: the worker ended before stop returned");
    if (SDL_GetAtomicInt(&g_workers_ended) != 2) return;   /* the worker may still use first */
    expect(SDL_GetAtomicInt(&active.ran) == 1 && sched_host_work_done(first),
           "host work: the call in progress finished during stop");
    (void)sched_host_work_finish(first);
    expect(!SDL_GetAtomicInt(&orphan.ran) && SDL_GetAtomicInt(&orphan.dropped) == 1,
           "host work: stop dropped abandoned work without running it");
    expect(!SDL_GetAtomicInt(&queued.ran) && !SDL_GetAtomicInt(&queued.dropped) && !sched_host_work_done(next),
           "host work: a cancelled item still belongs to its submitter and has no result");
    sched_host_work_abandon(next);
    sched_host_work_stop();
    expect(SDL_GetAtomicInt(&queued.dropped) == 1 && SDL_GetAtomicInt(&g_workers_ended) == 2,
           "host work: late abandon drops once and another stop does nothing");
    expect(!sched_host_work_submit(host_work_probe_run, NULL, &queued),
           "host work: a stopped worker takes no more calls");
}

static void host_work_stop_from_the_worker(void *ctx) {
    sched_host_work_stop();
    host_work_probe_run(ctx);   /* says it is running only once that stop has returned, then waits at the gate */
}

typedef struct {
    SDL_AtomicInt entered, returned, early;   /* early: stop returned while the worker still ran */
    int ended_before;
} HostWorkStopper;

static int SDLCALL host_work_stopper(void *ctx) {
    HostWorkStopper *s = (HostWorkStopper *)ctx;
    SDL_AddAtomicInt(&s->entered, 1);
    sched_host_work_stop();
    if (SDL_GetAtomicInt(&g_workers_ended) == s->ended_before) SDL_AddAtomicInt(&s->early, 1);
    SDL_AddAtomicInt(&s->returned, 1);
    return 0;
}

/* #6079: stop called on the worker itself, then by two other threads at once while the worker's
 * call still waits. The worker cannot join itself, only one caller may join it, and neither may
 * return before it has ended.
 * MUTANT: the worker's own stop joins and forgets the handle -- the callers return early.
 * MUTANT: both callers join the same handle -- one may never return, and the wait below ends. */
static void test_host_work_stop_from_the_worker_and_two_callers(void) {
    const int ended = SDL_GetAtomicInt(&g_workers_ended);
    if (ended != 2) return;   /* an earlier stop failed */
    SDL_DestroyCondition(s_host_work_cond);
    SDL_DestroyMutex(s_host_work_mutex);
    s_host_work_state = 0;   /* a fresh worker for this case */
    static HostWorkProbe busy;
    static HostWorkStopper stoppers;
    stoppers.ended_before = ended;
    busy.gate = SDL_CreateSemaphore(0);
    SrHostWork *work = sched_host_work_submit(host_work_stop_from_the_worker, NULL, &busy);
    expect(busy.gate && work && host_work_probe_reaches(&busy.running, 1),
           "host work: stop on the worker itself returns");
    SDL_Thread *callers[2];
    for (int i = 0; i < 2; ++i) callers[i] = SDL_CreateThread(host_work_stopper, "stopper", &stoppers);
    expect(callers[0] && callers[1] && host_work_probe_reaches(&stoppers.entered, 2),
           "host work: two threads call stop");
    SDL_Delay(50);   /* time for a wrong stop to return while the worker still waits */
    expect(!SDL_GetAtomicInt(&stoppers.returned), "host work: no caller returns while the worker still runs");
    SDL_SignalSemaphore(busy.gate);
    const int both = host_work_probe_reaches(&stoppers.returned, 2);
    expect(both, "host work: both callers return once the worker has ended");
    expect(!SDL_GetAtomicInt(&stoppers.early) && SDL_GetAtomicInt(&g_workers_ended) == ended + 1,
           "host work: the worker ended once, before either caller returned");
    if (!both) return;   /* a caller may still use the stopped worker */
    for (int i = 0; i < 2; ++i) SDL_WaitThread(callers[i], NULL);
    expect(sched_host_work_done(work), "host work: the call that asked for the stop finished");
    (void)sched_host_work_finish(work);
    SDL_DestroySemaphore(busy.gate);
}

static void test_paced_vtime_is_host_anchored(void) {
    reset_sched();
    begin_clock_fixture(1, 0u);
    disable_vblank_sources();     /* slice A is about the clock, not VBLANK production */

    int spinner = mk(0x230u, TH_RUNNING, 40);
    int sleeper = mk(0x231u, TH_WAIT_DELAY, 40);
    s_tcb[sleeper].wake = 5000000u;          /* 5 s of guest time in the future */
    s_cur = spinner;
    memset(&g_cpu_store, 0, sizeof(g_cpu_store));

    set_host_us(1000u);                      /* host has elapsed 1 ms, nothing like 5 s */
    int outran = 0;
    for (int i = 0; i < 8; i++) {
        s_tcb[spinner].state = TH_RUNNING;   /* the spinner keeps being re-scheduled */
        s_cur = spinner;
        sr_yield(&g_cpu_store);
        if (s_vtime_us > 1000u) outran = 1;
    }
    expect(!outran,
           "paced guest virtual time never advances beyond the sampled host clock");
    expect(s_vtime_us == 1000u,
           "paced guest virtual time tracks the sampled host clock exactly");
    expect(s_tcb[sleeper].state == TH_WAIT_DELAY,
           "a future timed waiter is not woken early by manufactured guest time");

    /* Host time advancing is what moves the guest clock -- and it still reaches the
     * deadline, so the waiter is not starved, just no longer early. */
    set_host_us(5000000u);
    s_tcb[spinner].state = TH_RUNNING;
    s_cur = spinner;
    sr_yield(&g_cpu_store);
    expect(s_vtime_us == 5000000u,
           "paced guest virtual time follows the host clock forward");
    (void)pick_next();
    expect(s_tcb[sleeper].state == TH_READY,
           "the timed waiter becomes runnable once host time reaches its deadline");

    /* Turbo (SR_NOVBPACE=1) has no host anchor: jumping the virtual clock over an idle
     * wait is its architecturally intended behaviour and must survive the fix. */
    reset_sched();
    begin_clock_fixture(0, 0u);
    disable_vblank_sources();
    int tspin = mk(0x232u, TH_RUNNING, 40);
    int tsleep = mk(0x233u, TH_WAIT_DELAY, 40);
    s_tcb[tsleep].wake = 5000000u;
    s_cur = tspin;
    memset(&g_cpu_store, 0, sizeof(g_cpu_store));
    sr_yield(&g_cpu_store);
    expect(s_vtime_us >= 5000000u,
           "turbo mode still jumps virtual time over an idle wait");
    s_host_ns_fn = NULL;
}

/* Independent restatement of the PSP display rate. 59.94 Hz is exactly 60000/1001 Hz,
 * so the k-th VBLANK deadline after an origin delivery is floor(k * 1001000 / 60) us.
 * Derived from the rate itself rather than from sched.c's carry loop, so a drift in
 * that loop shows up here as a mismatch instead of agreeing with itself. */
static uint64_t rational_vblanks_through(uint64_t host_us_now) {
    uint64_t n = 0;
    for (uint64_t k = 0; (k * 1001000ull) / 60ull <= host_us_now; k++) n++;
    return n;
}

/* #70 slice B -- exactly one VBLANK authority in paced mode.
 *
 * Paced mode had two independent producers of a guest VBLANK:
 *
 *   1. the scheduler's exact rational source -- s_vbl_next_us, advanced in
 *      60000/1001 Hz steps by scheduler_latch_due_events();
 *   2. sr_vblank_quantum_due(), a host-wall-clock watchdog that raised
 *      SCHED_INTR_VBLANK directly once SR_VBLANK_Q_US (default 16000 us) had passed
 *      since the last DELIVERY -- without advancing the source deadline.
 *
 * The two boundaries are 683 us apart, so producer 2 fires first every frame and
 * producer 1 then fires anyway: two guest VBLANKs per 16.683 ms period, i.e. structural
 * over-delivery, and vcount/latch/waiter wakeups landing at a cadence the display
 * timeline never agreed to.
 *
 * The fixture walks the host clock across both boundaries with a VBLANK waiter parked,
 * then sweeps 200 ms and compares the delivered sequence against the rate restated
 * independently above. */
static void test_paced_vblank_has_one_authority(void) {
    reset_sched();
    begin_clock_fixture(1, 0u);
    uint64_t vbl0 = s_vbl_count;

    int spinner = mk(0x240u, TH_RUNNING, 40);
    int waiter  = mk(0x241u, TH_WAIT_OBJ, 40);
    s_tcb[waiter].wait_obj = VBLANK_WAIT_OBJ;
    s_tcb[waiter].wake = (uint64_t)-1;
    s_cur = spinner;
    memset(&g_cpu_store, 0, sizeof(g_cpu_store));

    /* Host t = 0: the source deadline sits on the origin, so the first yield
     * establishes the phase and resets the watchdog's reference point. */
    sr_yield(&g_cpu_store);
    expect(s_vbl_count - vbl0 == 1u, "the rational source delivers the origin VBLANK");
    expect(s_vbl_next_us == 16683u,
           "the source deadline advances one exact rational period");
    s_tcb[waiter].state = TH_WAIT_OBJ;      /* re-park for the boundary comparison */
    s_tcb[waiter].wait_obj = VBLANK_WAIT_OBJ;
    s_tcb[waiter].wake = (uint64_t)-1;

    /* Host t = 16.000 ms: the safety quantum is due, the rational deadline is not. */
    set_host_us(16000u);
    s_tcb[spinner].state = TH_RUNNING; s_cur = spinner;
    expect(sr_vblank_quantum_due(),
           "the host safety quantum is due at the 16.000 ms boundary");
    uint64_t late0 = s_vblank_late_service_yields;
    sr_yield(&g_cpu_store);
    expect(s_vblank_late_service_yields > late0,
           "a still-due paced quantum is counted as late service, not raised as a source");
    expect(s_vbl_count - vbl0 == 1u,
           "the safety quantum does not produce a VBLANK ahead of the rational deadline");
    expect(g_test_vblank_delivered == 1u,
           "GetVcount does not tick at the safety boundary");
    expect(s_tcb[waiter].state == TH_WAIT_OBJ,
           "a VBLANK waiter is not woken at the safety boundary");
    expect(s_vbl_next_us == 16683u,
           "the source deadline is unchanged by the safety quantum");

    /* Host t = 16.683 ms: the rational boundary. Exactly one more event. */
    set_host_us(16683u);
    s_tcb[spinner].state = TH_RUNNING; s_cur = spinner;
    sr_yield(&g_cpu_store);
    expect(s_vbl_count - vbl0 == 2u,
           "the rational deadline delivers exactly one VBLANK");
    expect(g_test_vblank_delivered == 2u, "GetVcount ticks once per delivered VBLANK");
    expect(s_tcb[waiter].state == TH_READY,
           "the VBLANK waiter wakes on the rational boundary");
    expect(s_vbl_next_us == 33366u,
           "the source deadline advances to the next exact rational period");

    /* Sweep 200 ms in 1 ms host steps and compare the delivered sequence with the
     * 60000/1001 schedule restated independently of sched.c. */
    reset_sched();
    begin_clock_fixture(1, 0u);
    vbl0 = s_vbl_count;
    spinner = mk(0x242u, TH_RUNNING, 40);
    s_cur = spinner;
    memset(&g_cpu_store, 0, sizeof(g_cpu_store));
    int sequence_ok = 1;
    for (uint64_t t_us = 0; t_us <= 200000u; t_us += 1000u) {
        set_host_us(t_us);
        s_tcb[spinner].state = TH_RUNNING; s_cur = spinner;
        sr_yield(&g_cpu_store);
        if (s_vbl_count - vbl0 != rational_vblanks_through(t_us)) sequence_ok = 0;
    }
    expect(sequence_ok,
           "paced VBLANK delivery follows the 60000/1001 schedule at every step");
    expect(s_vbl_count - vbl0 == 12u,
           "200 ms of host time delivers exactly 12 paced VBLANKs (origin + 11)");

    /* A host jump across many periods delivers ONE EPISODE PER PERIOD, not one
     * episode for the whole burst.  The PSP's IF/IE pair is a level that is
     * re-asserted for every edge that arrives while the CPU is still inside the
     * previous handler, so a guest that spends N periods without a service point
     * is owed N handler calls; the source timeline still advances past all of
     * them.  Coalescing to one was the delivered-rate defect (55.0 Hz against a
     * 59.94 Hz source on a vblank-paced title). */
    reset_sched();
    begin_clock_fixture(1, 0u);
    vbl0 = s_vbl_count;
    spinner = mk(0x243u, TH_RUNNING, 40);
    s_cur = spinner;
    memset(&g_cpu_store, 0, sizeof(g_cpu_store));
    sr_yield(&g_cpu_store);                 /* origin delivery */
    set_host_us(1000000u);                  /* one host second later, no service between */
    s_tcb[spinner].state = TH_RUNNING; s_cur = spinner;
    sr_yield(&g_cpu_store);
    expect(s_vbl_count - vbl0 == rational_vblanks_through(1000000u),
           "a multi-period host jump delivers one episode per elapsed period");
    expect(s_vbl_next_us > 1000000u && s_vbl_next_us <= 1016683u,
           "the source timeline still advances past every period the jump covered");
    s_host_ns_fn = NULL;
}

/* A busy guest must observe EVERY display period, at the full 60000/1001 rate,
 * however long it holds the CPU between service points.
 *
 * This is the public failing-before regression for the delivered-rate defect: a
 * title whose frame work ran longer than one display period was served one
 * VBLANK episode for the whole burst (measured 55.0 Hz against a 59.94 Hz
 * source, with guest VCOUNT exactly right throughout, so nothing else showed
 * it).  A hardware interrupt is recognized for every edge that arrives while the
 * CPU is still busy with the previous one, so the owed episode count grows with
 * the elapsed periods and every one of them is delivered.
 *
 * Driven with the controlled host clock the selftest already owns, so the
 * expectation is an exact period count over a fixed host-time window rather
 * than a wall-clock rate.  The guest is a RUNNING thread that yields only once
 * per step and is stepped far more coarsely than a display period (37 ms = 2.2
 * periods), which is the shape of the defect: the service-point spacing, not the
 * guest's intent, decided how many periods the guest heard about. */
static void test_busy_guest_observes_every_display_period(void) {
    enum { WINDOW_US = 2000000, STEP_US = 37000 };
    reset_sched();
    begin_clock_fixture(1, 0u);
    g_test_vblank_delivered = 0;
    const uint64_t vbl0 = s_vbl_count;
    int spinner = mk(0x30au, TH_RUNNING, 40);
    s_cur = spinner;
    memset(&g_cpu_store, 0, sizeof(g_cpu_store));

    int sequence_ok = 1;
    int first_bad = 0;
    for (uint64_t t_us = STEP_US; t_us <= (uint64_t)WINDOW_US; t_us += STEP_US) {
        set_host_us(t_us);
        s_tcb[spinner].state = TH_RUNNING;
        s_cur = spinner;
        sr_yield(&g_cpu_store);            /* the guest's only service point in this step */
        if (s_vbl_count - vbl0 != rational_vblanks_through(t_us)) {
            sequence_ok = 0;
            if (!first_bad) first_bad = (int)(t_us / 1000u);
        }
    }
    expect(sequence_ok,
           "a busy guest is served every display period it spent CPU without a service point");
    if (!sequence_ok)
        fprintf(stderr, "  first divergence at %d ms\n", first_bad);
    expect(g_test_vblank_delivered == s_vbl_count - vbl0,
           "the guest handler ran once per delivered period");
    /* 2 s at 60000/1001 Hz is 119.88 edges, so 120 including the origin.  A
     * coalescing delivery loses at least one per step and lands far below it. */
    expect(s_vbl_count - vbl0 == 120u,
           "the delivered count is 120 periods in 2 s (the 60000/1001 schedule), not fewer");
    s_host_ns_fn = NULL;
}

/* A masked window must not destroy the periods that elapsed with the I-bit SET.
 *
 * This is the flagship's delivered-rate defect in miniature.  Two display periods
 * pass inside one guest stretch with interrupts ENABLED and no service point (the
 * shape a long syscall or a long frame has), the guest then brackets an allocation
 * with sceKernelCpuSuspendIntr/sceKernelCpuResumeIntr, and one more period elapses
 * while the bit is clear.  The PSP owes the guest three handler episodes: the two
 * enabled ones are taken before the mask, and the masked window collapses to the
 * single coalesced delivery the display-mask-vcount probe measured (12/12 trials at
 * 4/16.7/30/50 ms: +1 however many periods the window covered, never N).
 *
 * The old sched_enter_masked() clamped the owed count to one at the mask, so the two
 * enabled periods were destroyed and the guest heard two episodes instead of three.  A/B
 * on the flagship, one build and 480 s runs: with the clamp 1,337 episodes owed and never
 * delivered over 419 presenting seconds (3.19 Hz) and a delivered rate of 56.73 Hz
 * against the 59.94 Hz source; without it, 59.86/59.93/59.94 Hz over three runs with
 * dropped=0.  sceKernelCpuSuspendIntr is the clamp's only caller, so masking around every
 * allocation paid the whole cost.
 *
 * MUTANT: restore `if (s_pending_vblanks) s_pending_vblanks = 1;` in
 * sched_enter_masked(): the backlog assertion fails (1 != 2) and the delivery count
 * is 2, not 3. */
static void test_masked_window_keeps_the_enabled_backlog(void) {
    reset_sched();
    begin_clock_fixture(1, 0u);
    int owner = mk(0x41au, TH_RUNNING, 40);
    s_cur = owner;
    memset(&g_cpu_store, 0, sizeof(g_cpu_store));

    /* Two periods with the I-bit set and no service point in between (the
     * fixture's origin deadline is due at t=0, so 25 ms covers exactly two). */
    set_host_us(25000u);
    vtime_refresh();
    expect(s_pending_vblanks == 2u,
           "two periods elapsed with the I-bit set are owed two episodes");
    expect(g_test_vblank_delivered == 0u,
           "nothing is delivered without a service point");

    uint32_t token = sched_suspend_interrupts();
    expect(token == 1u, "the mask returns the enabled token");
    expect(s_pending_vblanks == 2u,
           "a masked window does not destroy the periods that elapsed enabled");

    /* One more period, this time entirely inside the window. */
    set_host_us(45000u);
    vtime_refresh();
    expect(s_vblank_masked_pending,
           "a period that elapses under the mask raises the coalesced pending level");
    expect(s_pending_vblanks == 2u,
           "a period under the mask adds no episode of its own");
    expect(!sched_display_is_vblank(),
           "IsVblank keeps its prior delivery anchor while interrupts are masked");

    sched_resume_interrupts(token);
    expect(g_test_vblank_delivered == 3u,
           "resume delivers the enabled backlog plus the one coalesced masked episode");
    expect(s_pending_vblanks == 0u, "the batch is fully delivered at resume");
    expect(sched_display_is_vblank(),
           "the coalesced masked edge keeps its resume delivery anchor");
    s_host_ns_fn = NULL;
}

/* A VBLANK handler that returns with interrupts masked cuts its batch short. The episodes it did
 * not take were each credited to VCOUNT when they were latched, so they stay owed as episodes and
 * resume delivers every one of them, with no second VCOUNT credit.
 * MUTANT: restore `s_pending_vblanks = episodes - i - 1u` with the masked flag for a zero rest --
 * N=3 delivers two episodes, N=2 credits VCOUNT three. */
static void test_handler_mask_mid_batch_keeps_the_rest_owed(void) {
    for (uint32_t n = 2u; n <= 3u; n++) {
        reset_sched();
        s_pace_on = 0;
        disable_vblank_sources();
        s_cur = mk(0x41cu, TH_RUNNING, 40);
        g_test_vblank_handler = 0x00001234u;
        g_test_vblank_no = 0u;
        s_pending_vblanks = n;          /* as the latch leaves n elapsed periods... */
        g_test_vcount = n;              /* ...each one credited to VCOUNT */
        g_test_handler_mask_at = 1u;    /* the first episode's handler masks */
        scheduler_service_pending();
        expect(g_test_handler_calls == 1u && !s_interrupts_enabled,
               "mid-batch mask: the batch stops after the handler that masked");
        expect(s_pending_vblanks == n - 1u && !s_vblank_masked_pending,
               "mid-batch mask: the episodes not taken stay owed as episodes");
        sched_resume_interrupts(1u);
        expect(g_test_handler_calls == n, "mid-batch mask: resume delivers every owed episode");
        expect(g_test_vcount == n, "mid-batch mask: VCOUNT is not credited twice for a period");
    }
}

/* An unrepresentable elapsed-period count is a named collapse, not a replay storm.
 *
 * The owed count has to stay a count the runtime can deliver.  A saturated guest
 * timeline (the state test_clock_reads_are_observational asserts for the SOURCE
 * deadline) makes the elapsed-period computation meaningless -- it asks for 1.1e15
 * periods -- and the owed count then saturates to UINT32_MAX, so the delivery loop
 * would run four billion handler episodes.  The saturated timeline cannot name the
 * periods it crossed, so it collapses them into the one episode the overflow can
 * name, and both halves of the loss are counted (sr_perf_vblank_collapse) rather than
 * queued.
 *
 * MUTANT: delete the saturation branch in scheduler_latch_due_events: the owed count
 * saturates to UINT32_MAX, this assertion fails, and the delivery below runs four
 * billion handler episodes instead of one. */
static void test_saturated_source_owes_one_deliverable_episode(void) {
    reset_sched();
    begin_clock_fixture(0, 0u);
    s_vbl_next_us = 0;
    s_vtime_us = UINT64_MAX;                 /* a timeline that can no longer count */
    scheduler_latch_due_events();
    expect(s_vbl_next_us == UINT64_MAX, "the source deadline saturates");
    expect(s_pending_vblanks == 1u,
           "a saturated source owes one coalesced episode, not an unrepresentable count");
    scheduler_service_pending();
    expect(g_test_vblank_delivered == 1u,
           "the collapsed episode is deliverable, so the source cannot wedge the loop");
    s_host_ns_fn = NULL;
}

/* #70 slice C -- an expired timed wait enters strict-priority scheduling.
 *
 * PSP scheduling is strict-priority preemptive, and a timed wait whose deadline has
 * passed is a RUNNABLE thread. Expiry was only ever noticed inside pick_next(), which
 * runs on the scheduler coroutine; sched_preempt() -- the check that actually takes the
 * CPU away from a running thread at an eligible boundary -- scanned only threads
 * already marked TH_READY. A priority-16 thread whose delay came due therefore did not
 * displace a priority-40 runner: it waited for that runner to yield or block, which for
 * a busy-wait loop can be an unbounded amount of real time. Waking late is the same
 * defect class as the clock drift in slices A and B, one level up.
 *
 * "Immediate" here means the next eligible scheduler/interrupt boundary, not
 * asynchronous mid-instruction switching, and interrupt-disabled / dispatch-disabled
 * deferral still holds. Both are asserted below. */
static void test_expired_timed_wait_enters_strict_priority(void) {
    reset_sched();
    begin_clock_fixture(1, 0u);
    disable_vblank_sources();

    int runner = mk(0x250u, TH_RUNNING, 40);
    int waiter = mk(0x251u, TH_WAIT_DELAY, 16);
    s_tcb[waiter].wake = 1000u;
    s_cur = runner;
    memset(&g_cpu_store, 0, sizeof(g_cpu_store));

    /* Before the deadline the boundary changes nothing. */
    set_host_us(500u);
    sched_resume_interrupts(1u);
    expect(s_tcb[waiter].state == TH_WAIT_DELAY,
           "a timed wait that is not yet due is not promoted");
    expect(s_tcb[runner].state == TH_RUNNING,
           "the running thread keeps the CPU before the waiter's deadline");

    /* The deadline comes due; the next eligible boundary hands the CPU over. */
    set_host_us(1000u);
    sched_resume_interrupts(1u);
    expect(s_tcb[waiter].state == TH_READY,
           "an expired timed wait becomes runnable at an eligible scheduler boundary");
    expect(s_tcb[runner].state == TH_READY,
           "the lower-priority runner is preempted rather than left RUNNING");
    expect(pick_next() == waiter,
           "the expired higher-priority waiter wins strict-priority selection");

    /* Deferral: an ineligible boundary promotes nothing and switches nothing, and the
     * work happens at the next eligible one instead. */
    reset_sched();
    begin_clock_fixture(1, 2000u);
    disable_vblank_sources();
    runner = mk(0x252u, TH_RUNNING, 40);
    waiter = mk(0x253u, TH_WAIT_DELAY, 16);
    s_tcb[waiter].wake = 1000u;
    s_vtime_us = 2000u;                       /* already past the deadline */
    s_cur = runner;
    memset(&g_cpu_store, 0, sizeof(g_cpu_store));

    (void)sched_suspend_interrupts();
    sched_preempt();
    expect(s_tcb[waiter].state == TH_WAIT_DELAY,
           "an interrupt-disabled context defers the expired waiter");
    expect(s_tcb[runner].state == TH_RUNNING,
           "an interrupt-disabled context does not switch away from the runner");

    s_interrupts_enabled = 1;
    (void)sched_suspend_dispatch();
    sched_preempt();
    expect(s_tcb[waiter].state == TH_WAIT_DELAY,
           "a dispatch-disabled context defers the expired waiter");
    expect(s_tcb[runner].state == TH_RUNNING,
           "a dispatch-disabled context does not switch away from the runner");

    (void)sched_resume_dispatch(1u);          /* the next eligible boundary */
    expect(s_tcb[waiter].state == TH_READY,
           "restoring dispatch runs the deferred promotion");
    expect(s_tcb[runner].state == TH_READY,
           "restoring dispatch runs the deferred preemption");

    /* Strict priority is not weakened in the other direction: an expired waiter that is
     * numerically weaker, or equal, does not take the CPU from the running thread. */
    reset_sched();
    begin_clock_fixture(1, 2000u);
    disable_vblank_sources();
    runner = mk(0x254u, TH_RUNNING, 16);
    int weaker = mk(0x255u, TH_WAIT_DELAY, 40);
    int equal  = mk(0x256u, TH_WAIT_DELAY, 16);
    s_tcb[weaker].wake = 1000u;
    s_tcb[equal].wake = 1000u;
    s_vtime_us = 2000u;
    s_cur = runner;
    memset(&g_cpu_store, 0, sizeof(g_cpu_store));
    sched_preempt();
    expect(s_tcb[runner].state == TH_RUNNING,
           "an expired weaker- or equal-priority waiter does not preempt the runner");
    expect(s_tcb[weaker].state == TH_READY && s_tcb[equal].state == TH_READY,
           "both expired waiters are still promoted to runnable");
    s_host_ns_fn = NULL;
}

static void test_liveness_semaphore_handoff(void) {
    reset_sched();
    int producer = mk(0x360u, TH_RUNNING, 40);
    int consumer = mk(0x361u, TH_WAIT_OBJ, 20);
    s_tcb[consumer].wait_obj = LIVENESS_SEMA_OBJ;
    s_tcb[consumer].wait_kind = 3;
    s_cur = producer;
    memset(&g_cpu_store, 0, sizeof(g_cpu_store));

    sched_wake(LIVENESS_SEMA_OBJ);
    expect(s_tcb[consumer].state == TH_READY,
           "semaphore handoff readies exactly the blocked consumer");
    expect(sched_count_waiters(LIVENESS_SEMA_OBJ) == 0,
           "semaphore handoff removes the consumer from the wait set");
    expect(pick_next() == consumer,
           "semaphore handoff selects the higher-priority consumer next");
    SrSchedLivenessSnapshot snap;
    sched_liveness_snapshot(&snap);
    expect(snap.wake_transitions == 1 && snap.waiters_readied == 1,
           "semaphore handoff records one wake and one readied waiter");
    expect(snap.last_owner_uid == 0x360u && snap.last_selected_uid == 0x361u,
           "semaphore decision records producer ownership and consumer selection");
    uint64_t owner_decisions = 0;
    uint64_t owner_selections = 0;
    uint64_t owner_idle = 0;
    expect(sched_liveness_owner_counts(0x360u, &owner_decisions,
                                       &owner_selections, &owner_idle) &&
           owner_decisions == 1u && owner_selections == 0u && owner_idle == 0u,
           "semaphore handoff exposes exact producer ownership aggregates");
    expect(sched_liveness_owner_counts(0x361u, &owner_decisions,
                                       &owner_selections, &owner_idle) &&
           owner_decisions == 0u && owner_selections == 1u && owner_idle == 0u,
           "semaphore handoff exposes exact consumer selection aggregates");
}

static void test_liveness_event_flag_handoff(void) {
    reset_sched();
    int producer = mk(0x362u, TH_RUNNING, 40);
    int consumer = mk(0x363u, TH_WAIT_OBJ, 20);
    s_tcb[consumer].wait_obj = LIVENESS_EVF_OBJ;
    s_tcb[consumer].wait_kind = 4;
    s_cur = producer;
    memset(&g_cpu_store, 0, sizeof(g_cpu_store));

    sched_wake(LIVENESS_EVF_OBJ);
    expect(s_tcb[consumer].state == TH_READY,
           "event-flag handoff readies the blocked consumer");
    expect(sched_count_waiters(LIVENESS_EVF_OBJ) == 0,
           "event-flag handoff removes the consumer from the wait set");
    expect(pick_next() == consumer,
           "event-flag handoff selects the consumer after the producer boundary");
    SrSchedLivenessSnapshot snap;
    sched_liveness_snapshot(&snap);
    expect(snap.last_owner_uid == 0x362u && snap.last_selected_uid == 0x363u,
           "event-flag decision preserves producer ownership and consumer selection");
}

static void test_liveness_higher_priority_waiter_becomes_runnable(void) {
    reset_sched();
    int low = mk(0x364u, TH_RUNNING, 40);
    int high = mk(0x365u, TH_READY, 20);
    int peer = mk(0x366u, TH_READY, 40);
    s_cur = low;
    memset(&g_cpu_store, 0, sizeof(g_cpu_store));

    sched_preempt();
    expect(s_tcb[low].state == TH_READY,
           "a newly runnable higher-priority waiter preempts the current thread");
    expect(s_tcb[high].state == TH_READY && s_tcb[peer].state == TH_READY,
           "preemption leaves every runnable peer visible to the next decision");
    expect(pick_next() == high,
           "the newly runnable higher-priority waiter wins the next selection");
    SrSchedLivenessSnapshot snap;
    sched_liveness_snapshot(&snap);
    expect(snap.preempt_checks == 1 && snap.last_selected_uid == 0x365u,
           "the preemption trace identifies the old owner and the selected waiter");
}

static void test_liveness_equal_priority_rotation_trace(void) {
    reset_sched();
    int a = mk(0x367u, TH_READY, 30);
    int b = mk(0x368u, TH_READY, 30);
    uint32_t trace[6];
    for (unsigned i = 0; i < 6; i++) {
        int selected = pick_and_requeue();
        trace[i] = s_tcb[selected].uid;
        s_cur = selected;
    }
    int alternating = trace[0] == trace[2] && trace[1] == trace[3] &&
                      trace[2] == trace[4] && trace[3] == trace[5] &&
                      trace[0] != trace[1];
    expect(alternating && ((trace[0] == 0x367u && trace[1] == 0x368u) ||
                           (trace[0] == 0x368u && trace[1] == 0x367u)),
           "equal-priority workload has a deterministic alternating ownership trace");
    SrSchedLivenessSnapshot snap;
    sched_liveness_snapshot(&snap);
    expect(snap.picks == 6 && snap.starvation_violations == 0,
           "equal-priority rotation records six decisions without priority starvation");
    (void)a;
    (void)b;
}

static void test_liveness_wake_then_immediate_reblock(void) {
    reset_sched();
    uint32_t uid = sched_create_thread(0x9000u, 20, 0x10000u);
    TCB *waiter = tcb_by_uid(uid);
    expect(waiter != NULL, "reblock workload creates its waiter");
    if (!waiter) return;
    sched_start_thread(uid, 0, 0);
    g_test_body = liveness_reblock_body;
    g_liveness_reblock_phase = 0;
    int idx = index_of_uid(uid);
    run_one_slice(idx);
    expect(waiter->state == TH_WAIT_OBJ && waiter->wait_obj == LIVENESS_REBLOCK_OBJ,
           "the first wait enters the expected object exactly once");
    expect(sched_count_waiters(LIVENESS_REBLOCK_OBJ) == 1 &&
           sched_count_waiters(LIVENESS_REBLOCK_OBJ_2) == 0,
           "the first wait has one membership and no speculative second membership");
    sched_wake(LIVENESS_REBLOCK_OBJ);
    expect(waiter->state == TH_READY && sched_count_waiters(LIVENESS_REBLOCK_OBJ) == 0,
           "waking the first wait removes its old membership");
    run_one_slice(idx);
    expect(waiter->state == TH_WAIT_OBJ && waiter->wait_obj == LIVENESS_REBLOCK_OBJ_2,
           "the woken waiter immediately re-blocks on the second object");
    expect(sched_count_waiters(LIVENESS_REBLOCK_OBJ) == 0 &&
           sched_count_waiters(LIVENESS_REBLOCK_OBJ_2) == 1,
           "immediate re-block neither duplicates nor loses wait membership");
    sched_wake(LIVENESS_REBLOCK_OBJ_2);
    run_one_slice(idx);
    expect(waiter->state == TH_DORMANT && g_liveness_reblock_phase == 1,
           "the second wake completes the re-block workload");
    sched_terminate_thread(uid);
}

static void test_liveness_callback_wait_wake_and_reblock(void) {
    reset_sched();
    uint32_t uid = sched_create_thread(0x9004u, 20, 0x10000u);
    TCB *waiter = tcb_by_uid(uid);
    expect(waiter != NULL, "callback workload creates its waiter");
    if (!waiter) return;
    sched_start_thread(uid, 0, 0);
    g_test_body = liveness_callback_body;
    g_liveness_callback_phase = 0;
    int idx = index_of_uid(uid);
    run_one_slice(idx);
    expect(waiter->state == TH_WAIT_OBJ && waiter->wait_obj == LIVENESS_CB_OBJ &&
           waiter->is_cb_wait == 1,
           "callback wait preserves its object and callback state while blocked");
    sched_wake_callbacks(uid);
    expect(waiter->state == TH_READY,
           "callback wake readies the callback-capable waiter");
    run_one_slice(idx);
    expect(waiter->state == TH_WAIT_OBJ && waiter->wait_obj == LIVENESS_CB_REBLOCK_OBJ &&
           waiter->is_cb_wait == 1,
           "callback waiter re-blocks on the new object without losing callback state");
    expect(sched_count_waiters(LIVENESS_CB_OBJ) == 0 &&
           sched_count_waiters(LIVENESS_CB_REBLOCK_OBJ) == 1,
           "callback re-block has exactly one current wait membership");
    sched_wake_callbacks(uid);
    run_one_slice(idx);
    expect(waiter->state == TH_DORMANT && g_liveness_callback_phase == 1,
           "callback wake and re-block reach a bounded completion");
    sched_terminate_thread(uid);
}

static void test_liveness_timeout_cancel_delete_races(void) {
    reset_sched();
    int a = mk(0x368u, TH_WAIT_OBJ, 32);
    int b = mk(0x369u, TH_WAIT_OBJ, 32);
    s_tcb[a].wait_obj = LIVENESS_SEMA_OBJ;
    s_tcb[b].wait_obj = LIVENESS_SEMA_OBJ;
    s_cur = a;
    sched_wake_with_result(LIVENESS_SEMA_OBJ, 0x800201a9u);
    expect(s_tcb[a].state == TH_READY && s_tcb[b].state == TH_READY,
           "cancel wakes every waiter on the object");
    expect(sched_count_waiters(LIVENESS_SEMA_OBJ) == 0,
           "cancel removes all object memberships atomically");
    uint32_t result = 0;
    s_cur = a;
    expect(sched_take_wake_result(&result) && result == 0x800201a9u,
           "first cancelled waiter receives its own cancel result");
    s_cur = b;
    expect(sched_take_wake_result(&result) && result == 0x800201a9u,
           "second cancelled waiter receives its own cancel result");
    s_cur = a;
    expect(!sched_take_wake_result(&result),
           "a cancel result is consumed once per waiter");
    sched_wake(LIVENESS_SEMA_OBJ);
    SrSchedLivenessSnapshot snap;
    sched_liveness_snapshot(&snap);
    expect(snap.wake_transitions == 1 && snap.waiters_readied == 2,
           "a repeated wake cannot duplicate a wait-queue membership");

    reset_sched();
    int timed = mk(0x36au, TH_WAIT_OBJ, 16);
    s_tcb[timed].wait_obj = LIVENESS_EVF_OBJ;
    s_tcb[timed].wake = 100u;
    s_cur = -1;
    s_vtime_us = 50u;
    expect(pick_next() < 0, "a timed waiter is not promoted before its deadline");
    s_vtime_us = 100u;
    expect(pick_next() == timed && s_tcb[timed].state == TH_READY,
           "a timed waiter becomes runnable exactly at its deadline");
    expect(sched_count_waiters(LIVENESS_EVF_OBJ) == 0,
           "timeout promotion removes the finite wait membership");

    int target = mk(0x36bu, TH_DORMANT, 32);
    int joiner = mk(0x36cu, TH_WAIT_OBJ, 32);
    s_tcb[target].started = 1;
    s_tcb[joiner].wait_obj = 0x36bu;
    s_tcb[joiner].join_waiting = 1;
    s_tcb[joiner].join_target = 0x36bu;
    s_cur = -1;
    expect(sched_delete_thread(0x36bu) == 0,
           "delete completes while a join waiter is blocked");
    expect(s_tcb[joiner].state == TH_READY && s_tcb[joiner].join_result_valid,
           "delete readies the join waiter with a terminal result");
    s_cur = joiner;
    expect(sched_take_current_join_result(0x36bu, &result) &&
           result == 0x800201acu,
           "delete race delivers the terminal join result");
}

static void test_liveness_interrupt_wake_enters_scheduler(void) {
    reset_sched();
    int low = mk(0x36du, TH_RUNNING, 40);
    int waiter = mk(0x36eu, TH_WAIT_OBJ, 10);
    s_tcb[waiter].wait_obj = LIVENESS_SEMA_OBJ;
    s_cur = low;
    memset(&g_cpu_store, 0, sizeof(g_cpu_store));
    g_test_vblank_handler = 0x00001234u;
    g_test_handler_wake_obj = LIVENESS_SEMA_OBJ;
    s_vbl_next_us = UINT64_MAX;

    sched_raise_interrupt(SCHED_INTR_VBLANK);
    deliver_vblank();
    expect(g_test_handler_calls == 1 && s_tcb[waiter].state == TH_READY,
           "interrupt-context wake readies the blocked waiter");
    sched_preempt();
    expect(s_tcb[low].state == TH_READY && pick_next() == waiter,
           "interrupt wake enters strict-priority scheduling at the next boundary");
    SrSchedLivenessSnapshot snap;
    sched_liveness_snapshot(&snap);
    int saw_interrupt = 0;
    int saw_wake = 0;
    for (unsigned i = 0; i < snap.trace_count; i++) {
        SrSchedLivenessEvent event;
        if (!sched_liveness_event(i, &event)) continue;
        if (event.reason == SR_SCHED_LIVENESS_INTERRUPT &&
            event.object_uid == SCHED_INTR_VBLANK) saw_interrupt = 1;
        if (event.reason == SR_SCHED_LIVENESS_WAKE &&
            event.object_uid == LIVENESS_SEMA_OBJ) saw_wake = 1;
    }
    expect(saw_interrupt && saw_wake,
           "the liveness trace records both interrupt entry and object wake ownership");
}

/* A two-slot queue whose producer parks on NOT_FULL and whose consumer parks on NOT_EMPTY.
 * The test only parks a thread (the state a blocking call leaves); every release is the
 * scheduler's own sched_wake, and the wait set is read back through sched_count_waiters
 * right after each wake, so the membership checks see production bookkeeping.
 * MUTANT: make sched_wake a no-op -- the parked peer stays in its wait set and the
 *   "wake readies" and "no membership left behind" checks fail. */
static void test_liveness_queue_full_and_empty_without_spin(void) {
    reset_sched();
    int producer = mk(0x36fu, TH_READY, 32);
    int consumer = mk(0x370u, TH_READY, 32);
    int count = 0;
    int producer_attempts = 0;
    int consumer_attempts = 0;
    int producer_waited = 0;
    int consumer_waited = 0;
    int wakes_ok = 1;
    for (int step = 0; step < 12; step++) {
        if (s_tcb[producer].state != TH_WAIT_OBJ) {
            if (count == 2) {
                s_tcb[producer].state = TH_WAIT_OBJ;
                s_tcb[producer].wait_obj = LIVENESS_QUEUE_NOT_FULL;
                producer_waited++;
            } else {
                producer_attempts++;
                count++;
                const int consumer_parked = s_tcb[consumer].state == TH_WAIT_OBJ;
                sched_wake(LIVENESS_QUEUE_NOT_EMPTY);
                wakes_ok &= sched_count_waiters(LIVENESS_QUEUE_NOT_EMPTY) == 0;
                if (consumer_parked) wakes_ok &= s_tcb[consumer].state == TH_READY;
            }
        }
        if ((step & 1) != 0 && count > 0 && s_tcb[consumer].state != TH_WAIT_OBJ) {
            consumer_attempts++;
            count--;
            if (step >= 7 && count > 0) {
                consumer_attempts++;
                count--;
            }
            const int producer_parked = s_tcb[producer].state == TH_WAIT_OBJ;
            sched_wake(LIVENESS_QUEUE_NOT_FULL);
            wakes_ok &= sched_count_waiters(LIVENESS_QUEUE_NOT_FULL) == 0;
            if (producer_parked) wakes_ok &= s_tcb[producer].state == TH_READY;
        }
        if (count == 0 && s_tcb[consumer].state != TH_WAIT_OBJ) {
            s_tcb[consumer].state = TH_WAIT_OBJ;
            s_tcb[consumer].wait_obj = LIVENESS_QUEUE_NOT_EMPTY;
            consumer_waited++;
        }
    }
    /* Drain: a parked consumer is released by one more item, through sched_wake alone. */
    if (s_tcb[consumer].state == TH_WAIT_OBJ) {
        producer_attempts++;
        count++;
        sched_wake(LIVENESS_QUEUE_NOT_EMPTY);
        wakes_ok &= s_tcb[consumer].state == TH_READY;
    }
    expect(wakes_ok,
           "each sched_wake readies the parked peer and empties that object's wait set");
    expect(s_tcb[producer].state == TH_READY && s_tcb[consumer].state == TH_READY,
           "queue workload ends with both threads released by the scheduler");
    expect(producer_attempts > 0 && consumer_attempts > 0,
           "queue workload performs bounded producer and consumer progress");
    expect(producer_waited > 0 && consumer_waited > 0,
           "queue workload exercises both full and empty backpressure paths");
    expect(sched_count_waiters(LIVENESS_QUEUE_NOT_FULL) == 0 &&
           sched_count_waiters(LIVENESS_QUEUE_NOT_EMPTY) == 0,
           "queue workload leaves no producer or consumer wait membership behind");
    (void)producer;
    (void)consumer;
}

static void test_liveness_sole_runnable_becomes_nonsole(void) {
    reset_sched();
    int current = mk(0x371u, TH_READY, 40);
    int newcomer = mk(0x372u, TH_WAIT_OBJ, 20);
    s_tcb[newcomer].wait_obj = LIVENESS_SEMA_OBJ;
    s_cur = current;
    expect(pick_next() == current,
           "the sole runnable thread owns the first scheduling decision");
    s_tcb[current].state = TH_RUNNING;
    sched_wake(LIVENESS_SEMA_OBJ);
    SrSchedLivenessSnapshot snap;
    sched_liveness_snapshot(&snap);
    expect(s_tcb[newcomer].state == TH_READY && sched_count_waiters(LIVENESS_SEMA_OBJ) == 0 &&
               snap.wake_transitions == 1 && snap.waiters_readied == 1,
           "the wake readies the parked newcomer and records one wake");
    sched_preempt();
    expect(s_tcb[current].state == TH_READY && pick_next() == newcomer,
           "a sole runnable thread yields when a higher-priority peer becomes runnable");
}

static void test_liveness_bounded_long_run_starvation(void) {
    reset_sched();
    int high = mk(0x373u, TH_READY, 10);
    int low = mk(0x374u, TH_READY, 50);
    sched_liveness_set_starvation_limit(4u);
    for (int i = 0; i < 5; i++)
        sched_liveness_observe_pick(low);
    SrSchedLivenessSnapshot negative;
    sched_liveness_snapshot(&negative);
    expect(negative.starvation_violations > 0,
           "the bounded starvation detector fails when a higher-priority waiter is skipped");

    reset_sched();
    high = mk(0x375u, TH_READY, 10);
    low = mk(0x376u, TH_READY, 50);
    s_cur = high;
    sched_liveness_set_starvation_limit(4u);
    int skipped = 0;
    for (int i = 0; i < 512; i++) {
        int selected = pick_next();
        if (selected != high) {
            skipped++;
            break;
        }
        s_cur = selected;
        s_tcb[high].state = TH_READY;
    }
    SrSchedLivenessSnapshot healthy;
    sched_liveness_snapshot(&healthy);
    expect(skipped == 0 && healthy.picks == 512,
           "the long-run workload fails on starvation rather than merely completing");
    expect(healthy.starvation_violations == 0 && healthy.max_starvation_age == 0,
           "the long-run high-priority waiter never reaches the starvation bound");
    uint64_t high_decisions = 0;
    uint64_t high_selections = 0;
    uint64_t high_idle = 0;
    expect(sched_liveness_owner_counts(0x375u, &high_decisions,
                                       &high_selections, &high_idle) &&
           high_decisions == 512u && high_selections == 512u && high_idle == 0u,
           "long-run ownership aggregates account for every deterministic decision");
    (void)low;
}

/* ---- flight recorder equivalence (#320, acceptance 5) --------------------------------
 *
 * Recording must not change what the guest sees. The same three-thread workload runs
 * with the recorder disabled and then with every class enabled at the maximum limit;
 * the scheduler pick order, the guest memory the threads write, each thread's final
 * state and exit status, the restored callee-saved register and the scheduler counters
 * must be identical, and the enabled run must have recorded the scheduling it observed
 * (so the comparison is not of two unrecorded runs).
 *
 * MUTANT: make record_locked() force a slice expiry
 *   (`atomic_store_explicit(&sr_timeslice, 0, memory_order_relaxed);`)
 *   -- the wake each body records before its SR_YIELD then switches to the woken
 *   thread early, and the pick order and guest log diverge. A host sleep or yield in the recorder is caught statically instead, by
 *   tools/test_flight_diff.py (RecorderTimingTests). */
enum {
    FLIGHT_EQ_OBJ = 0x46000001u,
    FLIGHT_EQ_LOG = 0x08800000u,   /* guest word 0: entry count; then one word per entry */
    FLIGHT_EQ_THREADS = 3,
    FLIGHT_EQ_MAX_PICKS = 32,
    FLIGHT_EQ_LOG_WORDS = 1 + 2 * FLIGHT_EQ_THREADS,
    FLIGHT_EQ_STATE_WORDS = FLIGHT_EQ_LOG_WORDS + 5 * FLIGHT_EQ_THREADS + 6
};

typedef struct {
    uint32_t picks[FLIGHT_EQ_MAX_PICKS];
    uint32_t pick_count;
    uint32_t drained;              /* 1 when the run ended with nothing runnable */
    uint32_t words[FLIGHT_EQ_STATE_WORDS];
} FlightEqTrace;

static void flight_eq_log(uint32_t word) {
    uint32_t n = MEM_R32(FLIGHT_EQ_LOG);
    MEM_W32(FLIGHT_EQ_LOG + 4u + 4u * n, word);
    MEM_W32(FLIGHT_EQ_LOG, n + 1u);
}

/* Log entry, release the previous waiter (a recorded wake), take a yield point, block,
 * then log the restored s0 and return. */
static void flight_eq_body(CpuState *s) {
    uint32_t uid = s_tcb[s_cur].uid;
    flight_eq_log(uid);
    s->r[16] = 0x5a5a0000u | uid;
    sched_wake(FLIGHT_EQ_OBJ);
    SR_YIELD(s, 0x09100000u);
    sched_block_on(FLIGHT_EQ_OBJ);
    flight_eq_log(s->r[16] ^ 0x80000000u);
    s->r[2] = MEM_R32(FLIGHT_EQ_LOG);
}

static void flight_eq_run(FlightEqTrace *out) {
    static const int priorities[FLIGHT_EQ_THREADS] = {30, 30, 20};
    uint32_t uids[FLIGHT_EQ_THREADS];
    int woken = 0;
    memset(out, 0, sizeof(*out));
    reset_sched();
    g_test_body = flight_eq_body;
    for (int i = 0; i < FLIGHT_EQ_THREADS; i++) {
        uids[i] = sched_create_thread(0x09100000u + 0x10u * (uint32_t)i, priorities[i], 0x10000u);
        sched_start_thread(uids[i], 0, 0);
    }
    while (out->pick_count < FLIGHT_EQ_MAX_PICKS) {
        int next = pick_next();
        if (next < 0) {
            if (woken) {
                out->drained = 1u;
                break;
            }
            sched_wake(FLIGHT_EQ_OBJ);
            woken = 1;
            continue;
        }
        out->picks[out->pick_count++] = s_tcb[next].uid;
        run_one_slice(next);
    }
    unsigned w = 0;
    for (unsigned i = 0; i < FLIGHT_EQ_LOG_WORDS; i++)
        out->words[w++] = MEM_R32(FLIGHT_EQ_LOG + 4u * i);
    for (int i = 0; i < FLIGHT_EQ_THREADS; i++) {
        TCB *t = tcb_by_uid(uids[i]);
        out->words[w++] = uids[i];
        out->words[w++] = t ? (uint32_t)t->state : 0xffffffffu;
        out->words[w++] = t ? t->wait_obj : 0xffffffffu;
        out->words[w++] = t ? (uint32_t)t->exit_status : 0xffffffffu;
        out->words[w++] = t ? t->saved.r[16] : 0xffffffffu;
    }
    SrSchedLivenessSnapshot snap;
    sched_liveness_snapshot(&snap);
    out->words[w++] = (uint32_t)s_ready_back;
    out->words[w++] = (uint32_t)s_tick;
    out->words[w++] = (uint32_t)s_vtime_us;
    out->words[w++] = (uint32_t)snap.picks;
    out->words[w++] = (uint32_t)snap.wake_transitions;
    out->words[w++] = (uint32_t)snap.waiters_readied;
    for (int i = 0; i < FLIGHT_EQ_THREADS; i++) sched_terminate_thread(uids[i]);
    g_test_body = NULL;
}

static void test_flight_recorder_does_not_perturb_scheduling(void) {
    FlightEqTrace off, on;
    SrFlightSnapshot snapshot;
    SrFlightEvent event;

    sr_flight_test_disable();
    flight_eq_run(&off);
    sr_flight_snapshot(&snapshot);
    expect(snapshot.recorded == 0u, "flight equivalence: the disabled recorder records nothing");
    expect(off.drained == 1u && off.pick_count == 6u,
           "flight equivalence: the workload drains in six picks (three entries, three resumes)");
    expect(off.picks[0] == off.picks[2] && off.words[0] == 6u,
           "flight equivalence: the first peer's wake resumes the priority-20 thread next");

    sr_flight_test_reset(SR_FLIGHT_CLASS_ALL, SR_FLIGHT_MAX_EVENTS);
    flight_eq_run(&on);
    sr_flight_snapshot(&snapshot);
    unsigned picks = 0, blocks = 0, wakes = 0;
    for (int i = 0; i < sr_flight_event_count(); i++) {
        if (!sr_flight_event_at((uint32_t)i, &event) || event.event_class != SR_FLIGHT_CLASS_SCHED)
            continue;
        if (event.kind == SR_FLIGHT_KIND_SCHED_PICK && event.arg1 != 0u) picks++;
        if (event.kind == SR_FLIGHT_KIND_SCHED_BLOCK) blocks++;
        if (event.kind == SR_FLIGHT_KIND_SCHED_WAKE) wakes++;
    }
    sr_flight_test_disable();
    expect(snapshot.dropped == 0u && picks == 6u && blocks == 3u && wakes == 3u,
           "flight equivalence: the enabled recorder saw every pick, block and wake");

    expect(on.drained == off.drained && on.pick_count == off.pick_count,
           "flight equivalence: recording does not change how many picks the workload takes");
    expect(memcmp(on.picks, off.picks, sizeof(off.picks)) == 0,
           "flight equivalence: recording does not change the scheduler pick order");
    expect(memcmp(on.words, off.words, sizeof(off.words)) == 0,
           "flight equivalence: recording does not change guest memory, thread state or counters");
}

/* ---- flight recorder terminal thread snapshot (#320, schema 6) ----------------------
 *
 * A thread that blocked long before the retained event window must still show what it
 * waits on. Real scheduler threads park through the production block paths (an untimed
 * object wait and a timed delay), a third is the live running thread, a fourth was never
 * started and a fifth is deleted; the bundle the recorder writes at exit lists the four
 * that exist with the values the scheduler holds. Both blocks here happen outside any
 * import, so each records a null block_nid, never a stale one.
 *
 * MUTANT: drop sched_note_block(t, obj) from sched_block_on -- the object waiter loses its
 *   waited_us (and keeps no block record), and the exact entry below no longer matches. */
enum {
    FLIGHT_THREADS_OBJ = 0x46000002u,
    FLIGHT_THREADS_OBJ_PC = 0x09100104u,
    FLIGHT_THREADS_OBJ_RA = 0x09100208u,
    FLIGHT_THREADS_DELAY_PC = 0x09100304u,
    FLIGHT_THREADS_DELAY_RA = 0x09100408u,
    FLIGHT_THREADS_LIVE_PC = 0x09100504u,
    FLIGHT_THREADS_LIVE_RA = 0x09100608u
};

static uint32_t g_flight_threads_delay_uid;

static void flight_threads_body(CpuState *s) {
    if (s_tcb[s_cur].uid == g_flight_threads_delay_uid) {
        s->pc = FLIGHT_THREADS_DELAY_PC;
        s->r[31] = FLIGHT_THREADS_DELAY_RA;
        sched_delay_current(5000u);
    } else {
        s->pc = FLIGHT_THREADS_OBJ_PC;
        s->r[31] = FLIGHT_THREADS_OBJ_RA;
        sched_block_on(FLIGHT_THREADS_OBJ);
    }
}

static void test_flight_recorder_thread_snapshot(void) {
    const char *output = "flight_recorder_sched_threads_selftest.json";
    static char bundle[16384];
    char needle[512];
    FILE *file;
    size_t size;

    reset_sched();
    s_vbl_next_us = UINT64_MAX;   /* keep the display source out of the clock */
    g_test_body = flight_threads_body;
    remove(output);
    pause_test_set_env("SR_FLIGHT_OUTPUT", output);
    sr_flight_test_reset(SR_FLIGHT_CLASS_SCHED, 64u);

    uint32_t waiter = sched_create_thread(0x09100100u, 20, 0x10000u);
    uint32_t delayer = sched_create_thread(0x09100300u, 30, 0x10000u);
    uint32_t live = sched_create_thread(0x09100500u, 40, 0x10000u);
    uint32_t dormant = sched_create_thread(0x09100700u, 50, 0x10000u);
    uint32_t deleted = sched_create_thread(0x09100900u, 60, 0x10000u);
    g_flight_threads_delay_uid = delayer;
    sched_start_thread(waiter, 0, 0);
    sched_start_thread(delayer, 0, 0);
    sched_start_thread(live, 0, 0);
    expect(sched_delete_thread(deleted) == 0u, "thread snapshot: the fifth thread is deleted");

    s_vtime_us = 1000u;
    run_one_slice((int)(tcb_by_uid(waiter) - s_tcb));
    s_vtime_us = 1500u;
    run_one_slice((int)(tcb_by_uid(delayer) - s_tcb));
    expect(tcb_by_uid(waiter)->state == TH_WAIT_OBJ && tcb_by_uid(delayer)->state == TH_WAIT_DELAY,
           "thread snapshot: one thread waits on an object and one on a delay");

    /* The third thread is on the CPU when the bundle is written: its live registers count. */
    TCB *running = tcb_by_uid(live);
    s_vtime_us = 4000u;
    s_cur = (int)(running - s_tcb);
    running->state = TH_RUNNING;
    s_cpu->pc = FLIGHT_THREADS_LIVE_PC;
    s_cpu->r[31] = FLIGHT_THREADS_LIVE_RA;
    sr_flight_exit(0u);
    s_cur = -1;
    running->state = TH_READY;

    file = fopen(output, "rb");
    size = file ? fread(bundle, 1u, sizeof(bundle) - 1u, file) : 0u;
    if (file) fclose(file);
    bundle[size] = '\0';
    expect(size > 0u && strstr(bundle, "\"schema_version\": 7") != NULL,
           "thread snapshot: the bundle is schema 7");
    expect(strstr(bundle, "\"threads\": [") != NULL, "thread snapshot: the bundle has a threads block");

    snprintf(needle, sizeof(needle),
             "{\"uid\": %" PRIu32 ", \"priority\": 20, \"state\": \"wait-object\", \"suspended\": false, "
             "\"why\": \"object\", \"wait_type\": 3, \"wait_object\": %" PRIu32 ", \"block_nid\": null, "
             "\"pc\": %" PRIu32 ", \"ra\": %" PRIu32 ", \"waited_us\": 3000, \"deadline_us\": null}",
             waiter, (uint32_t)FLIGHT_THREADS_OBJ, (uint32_t)FLIGHT_THREADS_OBJ_PC,
             (uint32_t)FLIGHT_THREADS_OBJ_RA);
    expect(strstr(bundle, needle) != NULL,
           "thread snapshot: the object waiter names its object, a null import and 3000 us waited");
    snprintf(needle, sizeof(needle),
             "{\"uid\": %" PRIu32 ", \"priority\": 30, \"state\": \"wait-delay\", \"suspended\": false, "
             "\"why\": \"delay\", \"wait_type\": 2, \"wait_object\": 0, \"block_nid\": null, "
             "\"pc\": %" PRIu32 ", \"ra\": %" PRIu32 ", \"waited_us\": 2500, \"deadline_us\": 2500}",
             delayer, (uint32_t)FLIGHT_THREADS_DELAY_PC, (uint32_t)FLIGHT_THREADS_DELAY_RA);
    expect(strstr(bundle, needle) != NULL,
           "thread snapshot: the delayed thread has waited 2500 us with 2500 us left");
    snprintf(needle, sizeof(needle),
             "{\"uid\": %" PRIu32 ", \"priority\": 40, \"state\": \"running\", \"suspended\": false, "
             "\"why\": \"none\", \"wait_type\": 0, \"wait_object\": 0, \"block_nid\": null, "
             "\"pc\": %" PRIu32 ", \"ra\": %" PRIu32 ", \"waited_us\": null, \"deadline_us\": null}",
             live, (uint32_t)FLIGHT_THREADS_LIVE_PC, (uint32_t)FLIGHT_THREADS_LIVE_RA);
    expect(strstr(bundle, needle) != NULL,
           "thread snapshot: the running thread reports the live pc and ra");
    snprintf(needle, sizeof(needle), "{\"uid\": %" PRIu32 ", \"priority\": 50, \"state\": \"dormant\"",
             dormant);
    expect(strstr(bundle, needle) != NULL, "thread snapshot: a created, unstarted thread is dormant");
    snprintf(needle, sizeof(needle), "{\"uid\": %" PRIu32 ",", deleted);
    expect(strstr(bundle, needle) == NULL, "thread snapshot: a deleted thread is not listed");

    sr_flight_test_disable();
    pause_test_set_env("SR_FLIGHT_OUTPUT", NULL);
    remove(output);
    sched_terminate_thread(waiter);
    sched_terminate_thread(delayer);
    sched_terminate_thread(live);
    g_test_body = NULL;
}

/* ---- main -------------------------------------------------------------------------- */

/* ---- PSP display-wait semantics -----------------------------------------------------
 *
 * Every assertion below is pinned to a hardware record measured on
 * PSP-3001/6.61-ARK by tests/fixtures/psp_oracle/probe.c:
 *
 *   PSP-DISPLAY-002 `display-wait-late`      -- late-call behaviour, both NIDs
 *   PSP-DISPLAY-003 `display-wait-priority`  -- readiness dependence, strict priority
 *   PSP-DISPLAY-004 `display-vblank-window`  -- where the interval sits and how wide
 *
 * These execute the production functions. The superseded design shipped with a
 * scheduler change that all three suites passed identically when fully reverted;
 * each test here is written so that restoring a specific piece of that design
 * makes it fail. The mutants are listed in the block comment above each test. */

/* Guest body: performs exactly one sceDisplayWaitVblankStart-shaped wait. */
static int g_dw_body_calls;
static int g_dw_body_returned;
static void dw_body_wait_start(CpuState *s) {
    (void)s;
    g_dw_body_calls++;
    sched_wait_vblank_start();
    g_dw_body_returned++;
    /* Returning is the thread's clean exit; coro_body does the bookkeeping. */
}

/* A) sceDisplayWaitVblankStart always blocks -- there is no missed-edge latch.
 *
 * Hardware (PSP-DISPLAY-002): at 2/8, 6/8, 10/8, 14/8 and 20/8 of a period after
 * the last edge, 240/240 trials blocked and advanced VCOUNT by exactly 1. A late
 * caller is never handed a remembered edge, not even when two whole edges passed.
 *
 * MUTANT: restore the vbl_seen fast return
 *   (`if (t->vbl_seen != s_vbl_count) { t->vbl_seen = s_vbl_count; return; }`)
 *   -- the thread returns RUNNING instead of parking, and this fails. */
static void test_waitvblankstart_always_blocks(void) {
    reset_sched();
    g_dw_body_calls = g_dw_body_returned = 0;
    g_test_body = dw_body_wait_start;

    /* Arrange the exact state the old latch treated as "an edge is owed me":
     * edges have been delivered and this thread has consumed none of them --
     * and place the caller well OUTSIDE the vblank interval so this is a pure
     * late-call, with no in-vblank fast return available to either NID. */
    s_vbl_count = 9;
    s_vbl_last_us = 1000u;
    s_vtime_us = 1000u + 4u * SCHED_DISPLAY_VBLANK_WINDOW_US;
    expect(!sched_display_is_vblank(), "the late caller is outside the vblank interval");

    uint32_t uid = sched_create_thread(0x3000u, 32, 0);
    int idx = index_of_uid(uid);
    expect(idx >= 0, "display-wait fixture thread created");
    sched_start_thread(uid, 0, 0);
    run_one_slice(idx);

    expect(g_dw_body_calls == 1, "the fixture body issued exactly one display wait");
    expect(g_dw_body_returned == 0,
           "sceDisplayWaitVblankStart did not return without an edge");
    expect(s_tcb[idx].state == TH_WAIT_OBJ,
           "a late sceDisplayWaitVblankStart blocks rather than consuming a missed edge");
    expect(s_tcb[idx].wait_obj == VBLANK_WAIT_OBJ,
           "the blocked caller is parked on the VBLANK object");
    expect(s_tcb[idx].wake == SCHED_WAIT_FOREVER,
           "a display wait carries no deadline: only a delivered edge releases it");

    /* And a delivered edge is what releases it. */
    deliver_vblank();
    expect(s_tcb[idx].state == TH_READY,
           "the delivered VBLANK readies the waiter");
    run_one_slice(idx);
    expect(g_dw_body_returned == 1, "the waiter resumed after the edge");
}

/* B) The in-vblank fast return belongs to sceDisplayWaitVblank alone.
 *
 * Hardware (PSP-DISPLAY-002 `invblank-*`): inside the interval,
 * sceDisplayWaitVblank returned in 3..5 us with value 1 on 48/48 trials, while
 * sceDisplayWaitVblankStart waited a full 16.669..16.693 ms period and returned 0.
 * Outside the interval the two are indistinguishable.
 *
 * MUTANT: give WaitVblankStart the same fast return, or take it away from
 *   WaitVblank -- either direction fails a cell here. */
static void test_display_wait_nid_split(void) {
    reset_sched();
    /* Inside the interval. */
    s_vbl_count = 1;
    s_vbl_last_us = 1000u;
    s_vbl_edge_us = 1000u;
    s_vbl_edge_valid = 1;
    s_vbl_next_us = UINT64_MAX;
    s_vtime_us = 1000u;
    expect(sched_display_is_vblank(), "fixture is inside the vblank interval");

    TCB *t = &s_tcb[mk(0x300u, TH_RUNNING, 32)];
    s_cur = (int)(t - s_tcb);
    g_test_update_waits = 0u;
    g_test_update_waits_uid = 0u;
    expect(sched_wait_vblank() == 1,
           "sceDisplayWaitVblank returns 1 without blocking inside the interval");
    expect(t->state == TH_RUNNING,
           "the in-vblank fast return does not park the caller");
    expect(t->wait_obj == 0u, "the in-vblank fast return touches no wait object");
    /* The caller reached its display wait: late pad sampling's hook ends its update there, as at
     * a wait that blocks (ace.h), or the next boundary would drop the update unmeasured.
     * MUTANT: drop the hook from the fast return. */
    expect(g_test_update_waits == 1u && g_test_update_waits_uid == 0x300u,
           "the in-vblank fast return reached the update-waits hook once, from its caller");

    /* The same interval, the other NID: hardware waited a FULL period here
     * (PSP-DISPLAY-002 `invblank-waitvblankstart`, 48/48 blocked). The fast
     * return belongs to sceDisplayWaitVblank alone. */
    t->state = TH_RUNNING;
    t->wait_obj = 0u;
    t->wake = SCHED_WAIT_FOREVER;
    expect(sched_display_is_vblank(), "still inside the vblank interval");
    sched_wait_vblank_start();
    expect(t->state == TH_WAIT_OBJ && t->wait_obj == VBLANK_WAIT_OBJ,
           "sceDisplayWaitVblankStart blocks even from inside the vblank interval");

    /* Outside the interval sceDisplayWaitVblank must block like Start does. */
    reset_sched();
    s_vbl_count = 1;
    s_vbl_last_us = 1000u;
    s_vbl_edge_us = 1000u;
    s_vbl_edge_valid = 1;
    s_vbl_next_us = UINT64_MAX;
    s_vtime_us = 1000u + SCHED_DISPLAY_VBLANK_WINDOW_US;
    expect(!sched_display_is_vblank(), "fixture has left the vblank interval");
    TCB *o = &s_tcb[mk(0x301u, TH_RUNNING, 32)];
    s_cur = (int)(o - s_tcb);
    expect(sched_wait_vblank() == 0,
           "sceDisplayWaitVblank blocks and returns 0 outside the interval");
    expect(o->state == TH_WAIT_OBJ && o->wait_obj == VBLANK_WAIT_OBJ,
           "the blocked sceDisplayWaitVblank parked on the VBLANK object");
}

/* A CB display wait whose caller's pending callback ran across a VBLANK returns 0 without
 * blocking (the condition was met). Its caller reached its display wait all the same, so late
 * pad sampling's hook ends the update there, once, as sched_vblank_block does for a CB wait that
 * blocks (test_threads_that_never_idle_still_reach_the_next_vblank pins that path).
 *
 * MUTANT: drop the hook from the early return -- the first half counts 0. */
static void test_display_cb_wait_met_by_a_callback_ends_the_update(void) {
    reset_sched();
    memset(s_test_callbacks, 0, sizeof(s_test_callbacks));
    s_vbl_count = 1;
    s_vbl_next_us = UINT64_MAX;
    TCB *t = &s_tcb[mk(0x310u, TH_RUNNING, 32)];
    s_cur = (int)(t - s_tcb);
    s_test_callbacks[0].entry = 0x8888u;
    s_test_callbacks[0].owner = 0x310u;
    s_test_callbacks[0].used = 1;
    s_test_callbacks[0].pending = 1;
    s_test_callbacks[0].vblank_once = 1;
    g_test_update_waits = 0u;
    g_test_update_waits_uid = 0u;
    expect(sched_wait_vblank_cb(1) == 0, "CB wait met by its callback: returns 0");
    expect(s_test_callbacks[0].executed == 1 && t->state == TH_RUNNING && t->wait_obj == 0u,
           "CB wait met by its callback: the callback ran and the caller never blocked");
    expect(g_test_update_waits == 1u && g_test_update_waits_uid == 0x310u,
           "CB wait met by its callback: the update-waits hook ran once, from its caller");
}

/* C) READY-thread independence -- the assertion that kills the rejected design.
 *
 * Hardware (PSP-DISPLAY-003): control vs experiment differed by 2 us of wall time
 * over 2.006 s and by 220 us of summed wait over 120 waits, with identical
 * VCOUNT progression (120 both) and identical maximum wait. The syscall does not
 * consult the ready queue.
 *
 * MUTANT: restore
 *   `for (i) if (i != s_cur && s_tcb[i].state == TH_READY) any_other_ready = 1;`
 *   and gate the return on it -- the two halves of this test diverge and it fails. */
static void test_display_wait_ignores_other_ready_threads(void) {
    /* Identical caller, identical display state, run twice: once alone, once
     * with an unrelated READY peer of each relative priority. */
    int state_alone, obj_alone, ret_alone;
    int state_peer,  obj_peer,  ret_peer;

    reset_sched();
    g_dw_body_calls = g_dw_body_returned = 0;
    g_test_body = dw_body_wait_start;
    s_vbl_count = 9;
    uint32_t a = sched_create_thread(0x3100u, 32, 0);
    int ia = index_of_uid(a);
    sched_start_thread(a, 0, 0);
    run_one_slice(ia);
    state_alone = s_tcb[ia].state;
    obj_alone   = (int)s_tcb[ia].wait_obj;
    ret_alone   = g_dw_body_returned;

    reset_sched();
    g_dw_body_calls = g_dw_body_returned = 0;
    g_test_body = dw_body_wait_start;
    s_vbl_count = 9;
    uint32_t b = sched_create_thread(0x3100u, 32, 0);
    int ib = index_of_uid(b);
    /* Unrelated always-READY peers, one weaker and one stronger than the caller.
     * Neither is anything the display syscall is entitled to notice. */
    mk(0x3101u, TH_READY, 80);
    mk(0x3102u, TH_READY, 16);
    sched_start_thread(b, 0, 0);
    run_one_slice(ib);
    state_peer = s_tcb[ib].state;
    obj_peer   = (int)s_tcb[ib].wait_obj;
    ret_peer   = g_dw_body_returned;

    expect(state_alone == state_peer,
           "display wait reaches the same thread state whether or not other threads are READY");
    expect(obj_alone == obj_peer,
           "display wait parks on the same object whether or not other threads are READY");
    expect(ret_alone == ret_peer,
           "display wait returns the same way whether or not other threads are READY");
    expect(state_peer == TH_WAIT_OBJ,
           "the caller blocked because the syscall blocks, not because a peer was READY");
}

/* B') Strict priority is preserved: the weaker thread runs because the stronger
 * one is genuinely blocked in the syscall, never because of a fairness rule.
 *
 * Hardware (PSP-DISPLAY-003): the low-priority peer accumulated 23,472,701 of its
 * 23,650,375 increments (99.25%) inside the display-wait window, and EXACTLY ZERO
 * during the high-priority thread's pure-CPU spin segments (0 of 120 iterations
 * showed any progress there). Blocked hands over; runnable never does.
 *
 * MUTANT: reintroduce any aging/rotation in pick_next -- the "never selected
 *   while the stronger thread is runnable" half fails. */
static void test_display_wait_hands_over_only_while_blocked(void) {
    reset_sched();
    g_dw_body_calls = g_dw_body_returned = 0;
    g_test_body = dw_body_wait_start;
    s_vbl_count = 9;

    uint32_t hi = sched_create_thread(0x3200u, 32, 0);
    int ihi = index_of_uid(hi);
    int ilo = mk(0x3201u, TH_READY, 80);   /* weaker, always runnable */
    sched_start_thread(hi, 0, 0);

    /* While the stronger thread is merely READY, the weaker one is never chosen. */
    for (int i = 0; i < 200; i++)
        expect(pick_next() == ihi,
               "a runnable stronger thread starves the weaker one -- no aging");

    /* Once it actually blocks in the display wait, the weaker thread is next. */
    run_one_slice(ihi);
    expect(s_tcb[ihi].state == TH_WAIT_OBJ, "the stronger thread blocked in the display wait");
    expect(pick_next() == ilo,
           "the weaker thread runs only because the display wait genuinely blocked");
}

/* G) A late display wait is owed none of the edges it slept through.
 *
 * Hardware (PSP-DISPLAY-002, probe cases `late-waitvblankstart-*` and
 * `late-waitvblank-*`): after an un-yielded spin of 1.25, 1.75 or 2.5 periods past
 * an edge, both NIDs blocked to the first edge strictly after the call, waited the
 * remainder of the period in progress (12.49..12.53 ms after 1.25 periods, 8.31..
 * 8.34 ms after 2.5), and advanced VCOUNT by exactly 1. The edges that passed during
 * the spin count toward VCOUNT but are not handed to the caller.
 *
 * Timeline: the source runs at 60000/1001 Hz, so edge k after the origin is at
 * floor(k * 1001000 / 60) us, the same schedule rational_vblanks_through() asserts.
 * The origin edge is delivered at 0. A service point at 1000 us delivers nothing and
 * stamps the last service. The thread then spins with no service point until the
 * call, so the edges due before the call are only latched by it.
 *
 * MUTANT: remove scheduler_service_pending() from sched_vblank_block -- the owed edges
 *   are latched but not delivered before the caller registers, so the service point
 *   at the call time wakes the caller at once and the cells fail.
 * MUTANT: remove the latch (vtime_refresh) from sched_vblank_block -- the caller
 *   registers with nothing owed, the next service point wakes it early, and the cells
 *   fail the VCOUNT check at the call and the release check. */
static uint64_t dw_edge_us(uint64_t k) { return (k * 1001000ull) / 60ull; }

static int g_dw_body_start_nid;   /* 1: sceDisplayWaitVblankStart shape, 0: sceDisplayWaitVblank */
static int g_dw_body_ret;
static int g_dw_body_vblank;
static void dw_body_wait_either(CpuState *s) {
    (void)s;
    g_dw_body_calls++;
    if (g_dw_body_start_nid) sched_wait_vblank_start();
    else g_dw_body_ret = sched_wait_vblank();
    g_dw_body_returned++;
}

static void dw_body_wait_start_then_check_vblank(CpuState *s) {
    (void)s;
    g_dw_body_calls++;
    sched_wait_vblank_start();
    g_dw_body_vblank = sched_display_is_vblank();
    g_dw_body_returned++;
}

static void expect_late_cell(int cond, int start_nid, unsigned phase8, const char *what) {
    char buf[256];
    snprintf(buf, sizeof buf, "%s at %u/8 of a period: %s",
             start_nid ? "sceDisplayWaitVblankStart" : "sceDisplayWaitVblank", phase8, what);
    expect(cond, buf);
}

static void test_display_wait_late_owes_no_edges(void) {
    static const unsigned phase8_cells[3] = { 10u, 14u, 20u };
    for (int nid = 0; nid < 2; nid++) {
        for (int c = 0; c < 3; c++) {
            const unsigned phase8 = phase8_cells[c];
            reset_sched();
            begin_clock_fixture(1, 0);          /* paced: guest time follows host time */
            g_dw_body_calls = g_dw_body_returned = 0;
            g_dw_body_ret = -1;
            g_dw_body_start_nid = nid;
            g_test_body = dw_body_wait_either;

            scheduler_progress_time();          /* the origin edge, delivered at 0 */
            scheduler_service_pending();
            expect_late_cell(s_vbl_count == 1u && s_vbl_next_us == dw_edge_us(1), nid, phase8,
                             "the origin edge is delivered and the next edge is on the 60000/1001 Hz schedule");
            set_host_us(1000u);                 /* a service point that delivers nothing */
            scheduler_progress_time();
            scheduler_service_pending();

            uint32_t uid = sched_create_thread(0x3600u, 32, 0);
            int idx = index_of_uid(uid);
            expect_late_cell(idx >= 0, nid, phase8, "late display-wait fixture thread created");
            sched_start_thread(uid, 0, 0);

            /* The un-yielded spin: the call arrives phase8/8 of a period after the origin. */
            const uint64_t call_us = ((uint64_t)phase8 * 1001000ull) / 480ull;
            set_host_us(call_us);
            uint64_t owed = 0;                  /* edges that passed before the call */
            while (dw_edge_us(owed + 1u) <= call_us) owed++;
            const uint64_t release_us = dw_edge_us(owed + 1u);

            run_one_slice(idx);
            expect_late_cell(g_dw_body_calls == 1 && g_dw_body_returned == 0, nid, phase8,
                             "the late call does not return without an edge");
            expect_late_cell(s_tcb[idx].state == TH_WAIT_OBJ && s_tcb[idx].wait_obj == VBLANK_WAIT_OBJ,
                             nid, phase8, "the late call parks on the VBLANK object");
            expect_late_cell(g_test_vcount == 1u + owed, nid, phase8,
                             "VCOUNT already counts the edges that passed during the spin");

            scheduler_progress_time();          /* the service point at the call time */
            scheduler_service_pending();
            expect_late_cell(s_tcb[idx].state == TH_WAIT_OBJ, nid, phase8,
                             "the edges that passed during the spin do not release the caller");

            set_host_us(release_us - 1u);
            scheduler_progress_time();
            scheduler_service_pending();
            expect_late_cell(s_tcb[idx].state == TH_WAIT_OBJ, nid, phase8,
                             "the caller stays blocked until the first edge after the call");

            set_host_us(release_us);
            scheduler_progress_time();
            scheduler_service_pending();
            expect_late_cell(s_tcb[idx].state == TH_READY, nid, phase8,
                             "the first edge after the call releases the caller");
            expect_late_cell(g_test_vcount == 2u + owed, nid, phase8,
                             "VCOUNT advances by exactly 1 across the call, from the serviced value");

            run_one_slice(idx);
            expect_late_cell(g_dw_body_returned == 1 && (nid == 1 || g_dw_body_ret == 0), nid, phase8,
                             "the released call returns, and sceDisplayWaitVblank reports 0 because it blocked");
        }
    }
}

/* Which VBLANK sceDisplayWaitVblankStartMulti[CB](n) returns at (#5654): the n periods count from
 * the end of the thread's last VBLANK wait, whichever call that was, and at least one VBLANK is
 * waited for. The cells are pspautotests tests/display/multiphase.expected, recorded on a PSP.
 * A guest thread runs them on the paced clock: a wait, work for a time without a service point,
 * then the call, with VCOUNT read before and after it.
 *
 * MUTANT: count n from the call -- the 1.3, 2.3 and 10.3 period cells return late.
 * MUTANT: no sched_vblank_wait_ended() in sched_wait_vblank's fast return -- the cell after a
 *   wait inside the VBLANK returns too early.
 * MUTANT: count the waits in sched_wait_vblank_periods, not VCOUNT -- the caller that resumes late
 *   waits for one VBLANK more, and the one whose callback delivers an owed VBLANK for one less.
 * MUTANT: no sched_vblank_wait_ended() in sched_wait_vblank_cb's return without a wait -- the cell
 *   after such a return returns too early. */
enum { MW_ENTRY = 0x09320000u, MW_STRONG_ENTRY = 0x09320100u, MW_PERIOD_US = 16683 };
static const struct {
    const char *what;
    uint32_t work_us, n, called, returned;
} k_multi_wait[] = {
    { "0.3 periods of work, n=2", 5000u, 2u, 0u, 2u },
    { "1.3 periods of work, n=1", 21700u, 1u, 1u, 2u },
    { "1.3 periods of work, n=2", 21700u, 2u, 1u, 2u },
    { "1.3 periods of work, n=3", 21700u, 3u, 1u, 3u },
    { "2.3 periods of work, n=2", 38400u, 2u, 2u, 3u },
    { "2.3 periods of work, n=3", 38400u, 3u, 2u, 3u },
    { "called just before a VBLANK, n=2", MW_PERIOD_US - 120u, 2u, 0u, 2u },
    { "called just before a VBLANK, n=3", MW_PERIOD_US - 120u, 3u, 0u, 3u },
    { "10.3 periods of work, n=3", 10u * MW_PERIOD_US + 5000u, 3u, 10u, 11u },
};
static unsigned g_mw_cells;
static int g_mw_done;

static uint32_t mw_vcount(void) {
    sched_vtime_refresh();
    return sr_display_vcount();
}

static void mw_work(uint32_t us) { g_test_host_ns += (uint64_t)us * 1000u; }

static void mw_cell(const char *what, int cb, uint32_t base, uint32_t n, uint32_t want_called,
                    uint32_t want_returned) {
    char buf[200];
    const uint32_t called = mw_vcount() - base;
    const int ret = sched_wait_vblank_periods(n, cb);
    const uint32_t returned = mw_vcount() - base;
    snprintf(buf, sizeof buf, "multi VBLANK wait%s, %s: called at +%u, returned %d at +%u (PSP: +%u, 0 at +%u)",
             cb ? " (CB)" : "", what, (unsigned)called, ret, (unsigned)returned, (unsigned)want_called,
             (unsigned)want_returned);
    expect(ret == 0 && called == want_called && returned == want_returned, buf);
    g_mw_cells++;
}

/* A pending callback of the running thread that delivers the VBLANKs owed when it runs. */
static void mw_notify_servicing_callback(void) {
    memset(s_test_callbacks, 0, sizeof(s_test_callbacks));
    s_test_callbacks[0].entry = 0x8888u;
    s_test_callbacks[0].owner = sched_current_uid();
    s_test_callbacks[0].used = 1;
    s_test_callbacks[0].pending = 1;
    s_test_callbacks[0].service_once = 1;
}

static void multi_wait_body(CpuState *s) {
    (void)s;
    if (s_tcb[s_cur].entry == MW_STRONG_ENTRY) {
        /* Wakes with the caller at its first VBLANK, and keeps the CPU past the second. */
        sched_wait_vblank_start();
        mw_work(MW_PERIOD_US + 5000u);
        return;
    }
    uint32_t base = mw_vcount();
    mw_work(5000u);
    mw_cell("the first wait of a thread, n=3", 0, base, 3u, 0u, 1u);
    base = mw_vcount();
    mw_work(21700u);
    mw_cell("its second wait, n=3", 0, base, 3u, 1u, 3u);

    for (int cb = 0; cb < 2; cb++)
        for (size_t i = 0; i < sizeof(k_multi_wait) / sizeof(k_multi_wait[0]); i++) {
            sched_wait_vblank_start();
            base = mw_vcount();
            mw_work(k_multi_wait[i].work_us);
            mw_cell(k_multi_wait[i].what, cb, base, k_multi_wait[i].n, k_multi_wait[i].called,
                    k_multi_wait[i].returned);
        }

    /* sceDisplayWaitVblank sets the starting point too: when it waits, and when it returns 1 at
     * once inside the VBLANK, here two periods after the last wait that blocked. */
    sched_wait_vblank_start();
    mw_work(2000u);
    expect(sched_wait_vblank() == 0, "multi VBLANK wait: sceDisplayWaitVblank outside the VBLANK waits");
    base = mw_vcount();
    mw_work(21700u);
    mw_cell("after a sceDisplayWaitVblank that waited, n=3", 0, base, 3u, 1u, 3u);
    sched_wait_vblank_start();
    base = mw_vcount();
    mw_work(2u * MW_PERIOD_US + 200u);
    expect(mw_vcount() - base == 2u && sched_wait_vblank() == 1,
           "multi VBLANK wait: sceDisplayWaitVblank inside the VBLANK returns 1 at once");
    mw_work(21500u);
    mw_cell("after a sceDisplayWaitVblank inside the VBLANK, n=3", 0, base, 3u, 3u, 5u);

    /* Not PSP cells: a callback runs before the CB wait blocks and delivers the VBLANK that came
     * due during the work. VCOUNT had counted it before the call, so it is not one of the periods
     * still to wait for. */
    static const struct { uint32_t n, returned; } k_owed[] = { { 1u, 2u }, { 2u, 2u }, { 3u, 3u } };
    for (size_t i = 0; i < sizeof(k_owed) / sizeof(k_owed[0]); i++) {
        char what[64];
        sched_wait_vblank_start();
        base = mw_vcount();
        mw_work(21700u);
        mw_notify_servicing_callback();
        snprintf(what, sizeof what, "a callback delivers the owed VBLANK, n=%u", (unsigned)k_owed[i].n);
        mw_cell(what, 1, base, k_owed[i].n, 1u, k_owed[i].returned);
        expect(s_test_callbacks[0].executed == 1, "multi VBLANK wait (CB): the callback ran once");
    }

    /* A single CB wait that such a callback ends without blocking sets the starting point too. */
    sched_wait_vblank_start();
    base = mw_vcount();
    mw_work(2u * MW_PERIOD_US + 5000u);
    expect(mw_vcount() - base == 2u, "multi VBLANK wait: two VBLANKs are owed");
    mw_notify_servicing_callback();
    expect(sched_wait_vblank_cb(1) == 0 && mw_vcount() - base == 2u,
           "multi VBLANK wait: a callback ends the single CB wait without blocking");
    memset(s_test_callbacks, 0, sizeof(s_test_callbacks));
    mw_cell("after a CB wait a callback ended, n=2", 0, base, 2u, 2u, 4u);

    /* Not a PSP cell: a stronger thread keeps the caller off the CPU past its last VBLANK. The
     * wait is over then, and the caller does not wait for one VBLANK more. */
    sched_wait_vblank_start();
    base = mw_vcount();
    uint32_t strong = sched_create_thread(MW_STRONG_ENTRY, 16, 0);
    expect(sched_start_thread(strong, 0u, 0u) == 0u, "multi VBLANK wait: the stronger thread is started");
    sched_yield_current_behind_peers();   /* it runs first and parks in its own wait */
    mw_cell("resumed 0.3 periods after its last VBLANK, n=2", 0, base, 2u, 0u, 2u);
    g_mw_done = 1;
}

static int multi_wait_stop(void) { return g_mw_done; }

static void test_multi_vblank_wait_counts_from_the_last_wait(void) {
    reset_sched();
    begin_clock_fixture(1, 0u);
    g_mw_cells = 0u;
    g_mw_done = 0;
    g_test_body = multi_wait_body;
    sr_sched_stop_requested = multi_wait_stop;
    sched_run(MW_ENTRY, 0u, 0u);
    sr_sched_stop_requested = NULL;
    s_host_ns_fn = NULL;
    expect(g_mw_cells == 2u * sizeof(k_multi_wait) / sizeof(k_multi_wait[0]) + 9u,
           "multi VBLANK wait: every cell ran");
    reset_sched();
    s_cur = -1;
    expect(sched_wait_vblank_periods(2u, 0) < 0 && sched_wait_vblank_periods(2u, 1) < 0,
           "multi VBLANK wait: no current thread, no completed wait");
}

/* Live display observations latch elapsed edges without delivering their handlers.
 * GetVcount uses sched_vtime_refresh() directly; IsVblank uses the same refresh
 * before comparing the scheduled edge with the measured 729-us window. */
static void test_display_vcount_observation_latches_due_edge(void) {
    reset_sched();
    begin_clock_fixture(1, 0u);
    scheduler_progress_time();
    scheduler_service_pending();
    expect(g_test_vcount == 1u && s_vbl_count == 1u,
           "the origin edge is latched and delivered before the observation");

    const uint64_t phase10_us = (10u * 1001000ull) / 480ull;
    set_host_us(phase10_us);
    sched_vtime_refresh();
    expect(g_test_vcount == 2u,
           "sceDisplayGetVcount observes the edge crossed during un-yielded work");
    expect(s_pending_vblanks == 1u && s_vbl_count == 1u && g_test_vblank_delivered == 1u,
           "a VCOUNT observation latches the edge without delivering its handler");
}

static void test_display_isvblank_uses_live_edge_time(void) {
    reset_sched();
    begin_clock_fixture(1, 0u);
    scheduler_progress_time();
    scheduler_service_pending();

    const uint64_t phase10_us = (10u * 1001000ull) / 480ull;
    set_host_us(phase10_us);
    expect(!sched_display_is_vblank(),
           "IsVblank is false at 10/8 of a period after the aligned edge");
    expect(g_test_vcount == 2u && s_pending_vblanks == 1u && s_vbl_count == 1u,
           "the late IsVblank read latches VCOUNT without delivering the edge");

    reset_sched();
    begin_clock_fixture(1, 0u);
    scheduler_progress_time();
    scheduler_service_pending();
    set_host_us(dw_edge_us(1u) + 500u);
    expect(sched_display_is_vblank(),
           "IsVblank is true just after an un-serviced edge within the measured window");
    expect(g_test_vcount == 2u && s_vbl_count == 1u,
           "the in-window IsVblank read observes VCOUNT without running handlers");
}

static void test_display_wait_uses_live_window_before_blocking(void) {
    reset_sched();
    begin_clock_fixture(1, 0u);
    scheduler_progress_time();
    scheduler_service_pending();

    TCB *t = &s_tcb[mk(0x341u, TH_RUNNING, 32)];
    s_cur = (int)(t - s_tcb);
    set_host_us(dw_edge_us(1u) + 500u);
    expect(sched_wait_vblank() == 1,
           "WaitVblank returns 1 when its live observation is inside the interval");
    expect(t->state == TH_RUNNING && t->wait_obj == 0u,
           "the true in-window WaitVblank result does not block");
    expect(g_test_vcount == 2u && s_pending_vblanks == 1u && s_vbl_count == 1u,
           "the WaitVblank fast return latches but does not deliver the edge");
}

static void test_display_wait_ignores_late_delivery_anchor(void) {
    reset_sched();
    begin_clock_fixture(1, 0u);
    scheduler_progress_time();
    scheduler_service_pending();
    g_dw_body_calls = g_dw_body_returned = 0;
    g_dw_body_ret = -1;
    g_dw_body_start_nid = 0;
    g_test_body = dw_body_wait_either;

    uint32_t uid = sched_create_thread(0x3410u, 32, 0);
    int idx = index_of_uid(uid);
    expect(idx >= 0, "late WaitVblank fixture thread created");
    sched_start_thread(uid, 0, 0);

    const uint64_t phase10_us = (10u * 1001000ull) / 480ull;
    set_host_us(phase10_us);
    scheduler_progress_time();
    scheduler_service_pending();
    expect(s_vbl_last_us == phase10_us,
           "the catch-up delivery retains its actual delivery stamp for diagnostics");
    expect(!sched_display_is_vblank(),
           "catch-up delivery remains outside the in-window interval at its late stamp");

    run_one_slice(idx);
    expect(g_dw_body_returned == 0 && s_tcb[idx].state == TH_WAIT_OBJ &&
               s_tcb[idx].wait_obj == VBLANK_WAIT_OBJ,
           "WaitVblank blocks instead of using the stale in-window delivery stamp");

    set_host_us(dw_edge_us(2u));
    scheduler_progress_time();
    scheduler_service_pending();
    expect(s_tcb[idx].state == TH_READY,
           "the next scheduled edge wakes the caller that blocked late");
    run_one_slice(idx);
    expect(g_dw_body_returned == 1 && g_dw_body_ret == 0,
           "the blocked WaitVblank resumes with return value 0");
}

static void test_display_waiter_keeps_delivery_anchor(void) {
    reset_sched();
    begin_clock_fixture(1, 0u);
    scheduler_progress_time();
    scheduler_service_pending();
    g_dw_body_calls = g_dw_body_returned = 0;
    g_dw_body_vblank = 0;
    g_test_body = dw_body_wait_start_then_check_vblank;

    uint32_t uid = sched_create_thread(0x3411u, 32, 0);
    int idx = index_of_uid(uid);
    expect(idx >= 0, "WaitVblankStart waiter fixture thread created");
    sched_start_thread(uid, 0, 0);
    run_one_slice(idx);
    expect(s_tcb[idx].state == TH_WAIT_OBJ && s_tcb[idx].wait_obj == VBLANK_WAIT_OBJ,
           "WaitVblankStart registers before the next edge");

    const uint64_t wake_us = 20000u;
    expect(wake_us - dw_edge_us(1u) > SCHED_DISPLAY_VBLANK_WINDOW_US,
           "the simulated host wake latency exceeds the measured interval");
    set_host_us(wake_us);
    scheduler_progress_time();
    scheduler_service_pending();
    expect(s_tcb[idx].state == TH_READY,
           "the late delivered edge wakes the existing waiter");
    run_one_slice(idx);
    expect(g_dw_body_returned == 1 && g_dw_body_vblank,
           "a woken waiter still observes IsVblank at once despite host wake latency");
}

/* D) A VBLANK-only wait set is not a deadlock: the source is runtime-owned.
 *
 * MUTANT: restore `if (soonest == (uint64_t)-1) { report; break; }` -- the
 *   unwakeable verdict becomes true here and this fails. */
static void test_vblank_only_wait_is_not_deadlock(void) {
    reset_sched();
    begin_clock_fixture(0, 0);
    TCB *t = &s_tcb[mk(0x3300u, TH_WAIT_OBJ, 32)];
    t->wait_obj = VBLANK_WAIT_OBJ;
    t->wake = SCHED_WAIT_FOREVER;

    SchedIdleState st = sched_classify_idle();
    expect(st.waiting_on_vblank, "the VBLANK waiter is seen");
    expect(st.soonest == SCHED_WAIT_FOREVER, "no finite deadline exists");
    expect(st.vblank_can_wake, "the runtime can still produce and deliver the edge");
    expect(!st.unwakeable,
           "a VBLANK-only wait set is not classified as deadlocked");
}

/* D2) A blocking sceCtrlReadBuffer parks on CTRL_WAIT_OBJ with no deadline, and the sample
 * taken at the next VBLANK wakes it. With every other thread in an untimed wait, that reader
 * is still waiting on the display source, so the run goes on.
 *
 * MUTANT: count only VBLANK_WAIT_OBJ here -- this fails, and the run ends with "no runnable
 *   threads left" and a clean exit while the title is polling its pad. */
static void test_ctrl_read_wait_is_not_deadlock(void) {
    reset_sched();
    begin_clock_fixture(0, 0);
    TCB *t = &s_tcb[mk(0x3380u, TH_WAIT_OBJ, 32)];
    t->wait_obj = CTRL_WAIT_OBJ;
    t->wake = SCHED_WAIT_FOREVER;

    SchedIdleState st = sched_classify_idle();
    expect(st.waiting_on_vblank, "the blocking pad read waits on the VBLANK sample");
    expect(st.soonest == SCHED_WAIT_FOREVER, "the pad read has no finite deadline");
    expect(st.vblank_can_wake, "the runtime can still produce the sample that wakes it");
    expect(!st.unwakeable, "a blocking pad read is not classified as deadlocked");

    /* With the source masked no sample is taken either, so it is reported like a VBLANK wait. */
    s_interrupts_enabled = 0;
    st = sched_classify_idle();
    expect(!st.vblank_can_wake && st.unwakeable,
           "a pad read with interrupts disabled is reported, not spun on");
    s_interrupts_enabled = 1;
}

/* E) ...but only while the event is actually producible AND serviceable.
 *
 * MUTANT: restore 7a4fafc's `waiting_on_vblank` test, which asked only whether a
 *   thread was parked on the object -- both halves here fail, and the runtime
 *   spins at ~60 Hz forever instead of reporting. */
static void test_unwakeable_vblank_states_are_reported(void) {
    reset_sched();
    begin_clock_fixture(0, 0);
    TCB *t = &s_tcb[mk(0x3400u, TH_WAIT_OBJ, 32)];
    t->wait_obj = VBLANK_WAIT_OBJ;
    t->wake = SCHED_WAIT_FOREVER;

    /* Delivery half: interrupts disabled means scheduler_service_pending is a
     * no-op, so a raised source is never turned into a wake. */
    s_interrupts_enabled = 0;
    SchedIdleState st = sched_classify_idle();
    expect(!st.vblank_can_wake, "a masked VBLANK cannot wake its waiter");
    expect(st.unwakeable,
           "interrupts disabled with only VBLANK waiters is reported, not spun on");
    s_interrupts_enabled = 1;

    /* Production half: a saturated source deadline raises nothing further. */
    s_vbl_next_us = UINT64_MAX;
    st = sched_classify_idle();
    expect(!st.vblank_can_wake, "a saturated source deadline produces no further edges");
    expect(st.unwakeable,
           "a saturated VBLANK source with only VBLANK waiters is reported, not spun on");

    /* Restoring both halves makes it wakeable again. */
    s_vbl_next_us = 0;
    st = sched_classify_idle();
    expect(st.vblank_can_wake && !st.unwakeable,
           "a live source with interrupts enabled is wakeable again");

    /* A finite deadline elsewhere keeps the set wakeable regardless. */
    s_interrupts_enabled = 0;
    s_vbl_next_us = UINT64_MAX;
    TCB *d = &s_tcb[mk(0x3401u, TH_WAIT_DELAY, 32)];
    d->wake = 5000u;
    st = sched_classify_idle();
    expect(!st.unwakeable, "a finite deadline still makes the set wakeable");
    s_interrupts_enabled = 1;
}

/* F) Turbo: advancing virtual time to the source boundary must LATCH and SERVICE
 * the event, and the saturation sentinel must never satisfy a display wait.
 *
 * MUTANT: restore 7a4fafc's `if (soonest == -1 && waiting_on_vblank) soonest =
 *   s_vbl_next_us;` -- it moves the clock and nothing else, so the waiter stays
 *   parked and the first half fails. Remove the SCHED_WAIT_FOREVER guard from
 *   sched_promote_expired_waits and the second half fails. */
static void test_turbo_vblank_latches_and_services(void) {
    reset_sched();
    begin_clock_fixture(0, 0);          /* turbo */
    g_test_vblank_handler = 0;
    TCB *t = &s_tcb[mk(0x3500u, TH_WAIT_OBJ, 32)];
    t->wait_obj = VBLANK_WAIT_OBJ;
    t->wake = SCHED_WAIT_FOREVER;

    s_vbl_next_us = 20000u;
    s_vtime_us = 0;
    expect(pick_next() < 0, "nothing is runnable before the source fires");

    /* Drive the production helper, not a local re-implementation of it. */
    sched_turbo_advance_to_vblank();
    expect(g_test_vblank_delivered >= 1u,
           "advancing virtual time to the boundary actually delivers the VBLANK");
    expect(t->state == TH_READY,
           "the delivered VBLANK readies the waiter in turbo mode");

    /* The clock alone must never do it. An infinite wait has no deadline, so even
     * a saturated clock cannot expire it. */
    reset_sched();
    TCB *u = &s_tcb[mk(0x3501u, TH_WAIT_OBJ, 32)];
    u->wait_obj = VBLANK_WAIT_OBJ;
    u->wake = SCHED_WAIT_FOREVER;
    s_vtime_us = UINT64_MAX;
    sched_promote_expired_waits();
    expect(u->state == TH_WAIT_OBJ,
           "a saturated virtual clock never satisfies a display wait");
    expect(pick_next() < 0,
           "a saturated virtual clock readies no thread");
}

static void test_novbpace_value_semantics(void) {
    /* Unset -> paced (1) */
#if defined(_WIN32) || defined(_WIN64)
    _putenv_s("SR_NOVBPACE", "");
#else
    unsetenv("SR_NOVBPACE");
#endif
    s_pace_on = -1;
    pace_setup();
    expect(s_pace_on == 1, "SR_NOVBPACE unset selects paced mode (1)");

    /* Empty string -> paced (1) */
#if defined(_WIN32) || defined(_WIN64)
    _putenv_s("SR_NOVBPACE", "");
#else
    setenv("SR_NOVBPACE", "", 1);
#endif
    s_pace_on = -1;
    pace_setup();
    expect(s_pace_on == 1, "SR_NOVBPACE empty selects paced mode (1)");

    /* "0" -> paced (1) */
#if defined(_WIN32) || defined(_WIN64)
    _putenv_s("SR_NOVBPACE", "0");
#else
    setenv("SR_NOVBPACE", "0", 1);
#endif
    s_pace_on = -1;
    pace_setup();
    expect(s_pace_on == 1, "SR_NOVBPACE=0 selects paced mode (1)");

    /* "1" -> turbo (0) */
#if defined(_WIN32) || defined(_WIN64)
    _putenv_s("SR_NOVBPACE", "1");
#else
    setenv("SR_NOVBPACE", "1", 1);
#endif
    s_pace_on = -1;
    pace_setup();
    expect(s_pace_on == 0, "SR_NOVBPACE=1 selects turbo mode (0)");

    /* Clean up to empty/unset */
#if defined(_WIN32) || defined(_WIN64)
    _putenv_s("SR_NOVBPACE", "");
#else
    unsetenv("SR_NOVBPACE");
#endif
    s_pace_on = 0;
}

/* ---- kernel alarms (sceKernelSetAlarm / sceKernelCancelAlarm) -------------------------
 * The alarm timer model lives in the scheduler.  These drive the real
 * scheduler_service_pending(), sr_yield() and sched_classify_idle() with the stand-in
 * dispatch() running the handler body, so delivery context, ordering, masking and the
 * idle classification are the production paths. */
#define ALARM_HANDLER 0x00005000u

static unsigned g_alarm_calls;
static uint32_t g_alarm_seen_common;
static uint64_t g_alarm_seen_time;
static int g_alarm_seen_intr_ctx;
static int g_alarm_seen_cur;
static unsigned g_alarm_seen_vblanks;
static CpuState g_alarm_seen_frame;
static uint32_t g_alarm_ret;
static uint32_t g_alarm_order[8];

static void alarm_body(CpuState *s) {
    g_alarm_calls++;
    if (g_alarm_calls <= 8u) g_alarm_order[g_alarm_calls - 1u] = s->r[4];
    g_alarm_seen_common = s->r[4];
    g_alarm_seen_time = s_vtime_us;
    g_alarm_seen_intr_ctx = sched_is_intr_context();
    g_alarm_seen_cur = s_cur;
    g_alarm_seen_vblanks = g_test_handler_calls;
    memcpy(&g_alarm_seen_frame, s, sizeof(g_alarm_seen_frame));
    s->r[16] = 0xdeadbeefu;     /* the interrupted thread must never see this */
    s->r[2] = g_alarm_ret;
}

static void alarm_fixture(void) {
    reset_sched();
    begin_clock_fixture(0, 0);          /* turbo: virtual time moves only when the test says */
    disable_vblank_sources();
    g_test_body = alarm_body;
    g_alarm_calls = 0;
    g_alarm_ret = 0;
    g_alarm_seen_common = 0;
    g_alarm_seen_time = 0;
    g_alarm_seen_intr_ctx = 0;
    g_alarm_seen_cur = 0;
    g_alarm_seen_vblanks = 0;
    memset(g_alarm_order, 0, sizeof(g_alarm_order));
    memset(&g_alarm_seen_frame, 0, sizeof(g_alarm_seen_frame));
}

static void test_alarm_runs_at_its_deadline_in_interrupt_context(void) {
    alarm_fixture();
    int running = mk(0x240u, TH_RUNNING, 20);
    s_cur = running;
    g_cpu_store.pc = 0x11112222u;
    g_cpu_store.r[16] = 0x33334444u;
    g_cpu_store.r[29] = 0x77778888u;
    s_gp = 0x00abc000u;
    CpuState interrupted;
    memcpy(&interrupted, &g_cpu_store, sizeof(interrupted));

    s_vtime_us = 1000u;
    uint32_t uid = sched_alarm_set(1500u, ALARM_HANDLER, 0x2468u);
    expect(uid != 0u && uid < 0x80000000u, "SetAlarm returns a UID, not an error code");
    expect(sched_alarm_next_deadline() == 2500u, "the deadline is now plus the request");

    s_vtime_us = 2499u;
    scheduler_service_pending();
    expect(g_alarm_calls == 0u, "the handler does not run before its deadline");
    s_vtime_us = 2500u;
    scheduler_service_pending();
    expect(g_alarm_calls == 1u, "the handler runs once the deadline is reached");
    expect(g_alarm_seen_time == 2500u, "the handler ran at the deadline");
    expect(g_alarm_seen_common == 0x2468u, "the common word reaches the handler in $a0");
    expect(g_alarm_seen_intr_ctx && g_alarm_seen_cur == -1,
           "the handler runs in interrupt context (no current thread)");
    expect(g_alarm_seen_frame.pc == ALARM_HANDLER &&
           g_alarm_seen_frame.r[29] == SR_VBLANK_STACK_TOP &&
           g_alarm_seen_frame.r[28] == s_gp &&
           g_alarm_seen_frame.r[31] == SR_HOST_RETURN_PC &&
           g_alarm_seen_frame.r[16] == interrupted.r[16],
           "the handler gets the interrupt stack, kernel entry state and the live callee-saved file");
    expect(s_cur == running && !sched_is_intr_context(),
           "the interrupted thread is current again after the handler");
    expect(memcmp(&g_cpu_store, &interrupted, sizeof(interrupted)) == 0,
           "the handler's register writes do not leak into the interrupted thread");
    s_vtime_us = 900000u;
    scheduler_service_pending();
    expect(g_alarm_calls == 1u, "a one-shot alarm fires exactly once");
    expect(sched_alarm_cancel(uid) == SCHED_ERROR_UNKNOWN_ALMID,
           "the UID of a one-shot that already ran is unknown");

    /* The yield path is an interrupt-service point as well, and a zero request is due at
     * the next one. */
    g_alarm_calls = 0;
    uid = sched_alarm_set(0u, ALARM_HANDLER, 0x1357u);
    expect(uid != 0u && g_alarm_calls == 0u,
           "a zero-microsecond request is accepted and not run inline");
    sr_yield(&g_cpu_store);
    expect(g_alarm_calls == 1u && g_alarm_seen_common == 0x1357u,
           "a due alarm is delivered from the yield path");
}

/* PSP-HLE-INTR-001, alarm-ret-20ms (PSP-3000 6.6.1, 2026-10-29): an alarm set 10000 us ahead
 * whose handler returned 20000 five times and then 0 ran at 10046, 30049, 50053, 70046, 90047
 * and 110048 us. A non-zero return counts from the call's scheduled time, so a late service
 * point never pushes the grid back; a call that falls behind owes the scheduled points it
 * missed (the record of late timers, below). */
static void test_alarm_rearm_counts_from_the_scheduled_time(void) {
    static const uint64_t measured_calls[6] = {10046u, 30049u, 50053u, 70046u, 90047u, 110048u};
    alarm_fixture();
    s_cur = mk(0x241u, TH_RUNNING, 20);
    s_vtime_us = 0u;
    uint32_t uid = sched_alarm_set(10000u, ALARM_HANDLER, 7u);
    for (unsigned i = 0; i < 6u; i++) {
        const uint64_t scheduled = 10000u + 20000u * (uint64_t)i;
        s_vtime_us = scheduled - 1u;
        scheduler_service_pending();
        expect(g_alarm_calls == i, "each call waits for its scheduled time");
        g_alarm_ret = i < 5u ? 20000u : 0u;
        s_vtime_us = measured_calls[i];
        scheduler_service_pending();
        expect(g_alarm_calls == i + 1u && g_alarm_seen_time == measured_calls[i],
               "each call runs at its measured service point");
        if (i < 5u)
            expect(sched_alarm_next_deadline() == scheduled + 20000u,
                   "the next deadline is the call's scheduled time plus the return, not its "
                   "delivery time plus the return");
    }
    expect(sched_alarm_next_deadline() == SCHED_WAIT_FOREVER, "a zero return ends the alarm");
    s_vtime_us = 400000u;
    scheduler_service_pending();
    expect(g_alarm_calls == 6u, "an ended alarm never fires again");
    expect(sched_alarm_cancel(uid) == SCHED_ERROR_UNKNOWN_ALMID,
           "an alarm that ended through its return value is released");

    /* Ten missed calls, 210 us apart: the period is long enough to catch up with them. */
    alarm_fixture();
    s_cur = mk(0x242u, TH_RUNNING, 20);
    sched_alarm_set(2000u, ALARM_HANDLER, 1u);
    g_alarm_ret = 2000u;
    for (unsigned i = 0; i < 10u; i++) {
        s_vtime_us = 20050u + i * 210u;
        scheduler_service_pending();
        expect(g_alarm_calls == i + 1u && sched_alarm_next_deadline() == 4000u + 2000u * i,
               "each missed call keeps its own scheduled time");
    }
    s_vtime_us = 22149u;
    scheduler_service_pending();
    expect(g_alarm_calls == 10u, "the next one is due at 22000, 60 us after the last, and waits for the pause");
    s_vtime_us = 22150u;
    scheduler_service_pending();
    expect(g_alarm_calls == 11u, "it comes 210 us after the last");
}

/* PSP-HLE-INTR-002, mask-alarm-again: an alarm due at 5 ms whose handler asks for 2 ms five times, and a
 * CpuSuspendIntr window that ends at 12 ms. A PSP calls it once at the resume. The calls due at 7, 9 and
 * 11 ms follow 215, 210 and 210 us apart (#6438), when the interrupted thread has gone on past the resume,
 * and those due at 13 and 15 ms are in time. */
static void test_late_alarm_calls_follow_the_psp_record(void) {
    static const uint64_t called[6] = {12000u, 12215u, 12425u, 12635u, 13000u, 15000u};
    alarm_fixture();
    begin_clock_fixture(1, 0u);
    disable_vblank_sources();
    s_cur = mk(0x242u, TH_RUNNING, 20);
    const uint32_t token = sched_suspend_interrupts();
    sched_alarm_set(5000u, ALARM_HANDLER, 1u);
    g_alarm_ret = 2000u;
    set_host_us(12000u);
    sched_resume_interrupts(token);
    unsigned seen = 0;
    for (uint64_t us = 12000u; us <= 20000u; us += 5u) {
        if (us > 12000u) {
            g_cpu_store.r[16]++;      /* the interrupted thread's progress */
            set_host_us(us);
            g_alarm_ret = g_alarm_calls < 5u ? 2000u : 0u;
            sr_yield(&g_cpu_store);
        }
        if (g_alarm_calls == seen) continue;
        expect(seen < 6u && g_alarm_calls == seen + 1u && g_alarm_seen_time == called[seen] &&
                   g_alarm_seen_frame.r[16] == (uint32_t)((us - 12000u) / 5u),
               "one call at its recorded place, after the thread has run");
        seen = g_alarm_calls;
    }
    expect(seen == 6u && sched_alarm_next_deadline() == SCHED_WAIT_FOREVER, "six calls and no more");
    s_host_ns_fn = NULL;
}

/* #6367: a state saved between two late calls, with a thread waiting. The next call comes when it was
 * due, and the schedule that sceKernelReferAlarmStatus reports is the missed one. */
static void test_late_alarm_across_save(void) {
    alarm_fixture();
    begin_clock_fixture(1, 0u);
    disable_vblank_sources();
    s_tcb[mk(0x242u, TH_WAIT_DELAY, 20)].wake = 30000u;
    const uint32_t token = sched_suspend_interrupts();
    const uint32_t uid = sched_alarm_set(5000u, ALARM_HANDLER, 1u);
    g_alarm_ret = 2000u;
    set_host_us(12000u);
    sched_resume_interrupts(token);
    expect(g_alarm_calls == 1u && g_alarm_seen_time == 12000u, "one call at resume even without a VBLANK");
    set_host_us(12100u);
    vtime_refresh();
    SrStateIo saved = {0};
    sched_state_walk(&saved);
    expect(!saved.failed && sched_alarm_cancel(uid) == 0u, "save then cancel the late alarm");
    s_vtime_us = 30000u;
    s_timer_gate_us = 0u;
    SrStateIo loaded = {.loading = 1, .in = saved.out, .in_len = saved.out_len};
    sched_state_walk(&loaded);
    free(saved.out);
    expect(!loaded.failed && s_vtime_us == 12100u && sched_classify_idle().soonest == 12215u,
           "the idle scheduler has 115 us left to wait after load");
    uint32_t info[5];
    expect(!sched_alarm_info(uid, info) && info[1] == 7000u && !info[2],
           "alarm status still reports the missed schedule");
    set_host_us(12214u);
    vtime_refresh();
    scheduler_service_pending();
    expect(g_alarm_calls == 1u, "no early call after load");
    set_host_us(12215u);
    vtime_refresh();
    scheduler_service_pending();
    expect(g_alarm_calls == 2u && !sched_alarm_info(uid, info) && info[1] == 9000u &&
               sched_timer_wake_deadline() == 12425u,
           "the restored call advances the schedule and sets the next pause");
    s_host_ns_fn = NULL;
}

static void test_alarm_cancel_and_ordering(void) {
    alarm_fixture();
    s_cur = mk(0x243u, TH_RUNNING, 20);
    uint32_t a = sched_alarm_set(1000u, ALARM_HANDLER, 0xa1u);
    uint32_t b = sched_alarm_set(2000u, ALARM_HANDLER, 0xb2u);
    expect(a != 0u && b != 0u && a != b, "each alarm gets its own UID");
    expect(sched_alarm_cancel(a) == 0u, "cancelling a pending alarm succeeds");
    expect(sched_alarm_cancel(a) == SCHED_ERROR_UNKNOWN_ALMID, "a cancelled UID is unknown");
    expect(sched_alarm_cancel(0u) == SCHED_ERROR_UNKNOWN_ALMID, "UID 0 is unknown");
    expect(sched_alarm_cancel(0x7fffffffu) == SCHED_ERROR_UNKNOWN_ALMID,
           "a never-issued UID is unknown");
    s_vtime_us = 1500u;
    scheduler_service_pending();
    expect(g_alarm_calls == 0u, "a cancelled alarm never runs");
    s_vtime_us = 2500u;
    scheduler_service_pending();
    expect(g_alarm_calls == 1u && g_alarm_seen_common == 0xb2u,
           "cancelling one alarm leaves the others armed");

    /* Several due at once run oldest deadline first, then in the order they were set. */
    alarm_fixture();
    s_cur = mk(0x244u, TH_RUNNING, 20);
    sched_alarm_set(3000u, ALARM_HANDLER, 0x31u);
    sched_alarm_set(2000u, ALARM_HANDLER, 0x32u);
    sched_alarm_set(3000u, ALARM_HANDLER, 0x33u);
    s_vtime_us = 3000u;
    scheduler_service_pending();
    expect(g_alarm_calls == 3u && g_alarm_order[0] == 0x32u &&
           g_alarm_order[1] == 0x31u && g_alarm_order[2] == 0x33u,
           "due alarms run by deadline, ties in the order they were set");

    /* Two alarms that are both behind take turns. At an equal deadline the one set first goes first, as
     * for any two alarms: no tie is measured. */
    alarm_fixture();
    s_cur = mk(0x244u, TH_RUNNING, 20);
    sched_alarm_set(400u, ALARM_HANDLER, 'a');
    sched_alarm_set(300u, ALARM_HANDLER, 'b');
    g_alarm_ret = 100u;
    s_vtime_us = 1250u;
    scheduler_service_pending();
    static const uint32_t turns[8] = {'b', 'a', 'b', 'a', 'b', 'a', 'b', 'a'};
    expect(g_alarm_calls == 19u && !memcmp(g_alarm_order, turns, sizeof turns),
           "two overdue alarms take turns until both have caught up");
}

static void test_alarm_waits_for_enabled_interrupts_and_follows_vblank(void) {
    alarm_fixture();
    s_cur = mk(0x245u, TH_RUNNING, 20);
    sched_alarm_set(1000u, ALARM_HANDLER, 0x44u);
    uint32_t token = sched_suspend_interrupts();
    expect(token == 1u, "interrupts were enabled");
    s_vtime_us = 5000u;
    scheduler_service_pending();
    expect(g_alarm_calls == 0u,
           "an alarm that comes due under a CpuSuspendIntr window is not delivered");
    expect(sched_timer_wake_deadline() == SCHED_WAIT_FOREVER,
           "the idle scheduler cannot wait for an alarm it is not allowed to deliver");
    sched_resume_interrupts(token);
    expect(g_alarm_calls == 1u && g_alarm_seen_common == 0x44u,
           "the alarm is delivered when interrupts are re-enabled");

    /* A VBLANK episode and a due alarm: the display episode is delivered first. */
    alarm_fixture();
    s_cur = mk(0x246u, TH_RUNNING, 20);
    g_test_vblank_handler = 0x00001234u;
    sched_alarm_set(300u, ALARM_HANDLER, 0x55u);
    s_vtime_us = 320u;
    sched_raise_interrupt(SCHED_INTR_VBLANK);
    scheduler_service_pending();
    expect(g_test_handler_calls == 1u && g_alarm_calls == 1u,
           "both interrupt sources were delivered");
    expect(g_alarm_seen_vblanks == 1u, "the VBLANK episode ran before the alarm handler");
}

/* PSP-HLE-INTR-002 (mask-vbl-alarm, mask-alarm-vbl): a VBLANK and an alarm that both came due inside
 * a CpuSuspendIntr window run at the resume, the alarm first, whichever was due first. An episode
 * owed from before the window stays in front of both. */
static void test_alarms_of_a_masked_window_run_before_its_vblank(void) {
    static const uint32_t due[2] = {4000u, 18000u};    /* the period ends in between */
    for (unsigned i = 0; i < 2u; i++) {
        alarm_fixture();
        begin_clock_fixture(1, 0u);
        g_test_body = alarm_body;
        s_cur = mk(0x247u + i, TH_RUNNING, 20);
        g_test_vblank_handler = 0x00001234u;
        set_host_us(100u);
        vtime_refresh();
        scheduler_service_pending();                   /* the fixture's period due at 0 */
        g_test_handler_calls = 0u;
        s_vbl_next_us = 16683u;
        const uint32_t token = sched_suspend_interrupts();
        sched_alarm_set(due[i], ALARM_HANDLER, 0x60u + i);
        sched_alarm_set(2000u, ALARM_HANDLER, 0x70u);
        set_host_us(20000u);
        vtime_refresh();
        expect(s_vblank_masked_pending && g_alarm_calls == 0u && g_test_handler_calls == 0u,
               "the window holds back a VBLANK and two alarms");
        sched_resume_interrupts(token);
        expect(g_alarm_calls == 2u && g_test_handler_calls == 1u, "the resume delivers all three");
        expect(g_alarm_order[0] == 0x70u && g_alarm_order[1] == 0x60u + i,
               "the window's alarms run by deadline");
        expect(g_alarm_seen_vblanks == 0u, "both alarms ran before the window's VBLANK");
    }

    /* Two periods owed from before the mask: they are older than the window's alarm. */
    alarm_fixture();
    begin_clock_fixture(1, 0u);
    g_test_body = alarm_body;
    s_cur = mk(0x249u, TH_RUNNING, 20);
    g_test_vblank_handler = 0x00001234u;
    set_host_us(25000u);
    vtime_refresh();
    const uint32_t token = sched_suspend_interrupts();
    sched_alarm_set(1000u, ALARM_HANDLER, 0x80u);
    set_host_us(45000u);
    vtime_refresh();
    sched_resume_interrupts(token);
    expect(g_alarm_calls == 1u && g_test_handler_calls == 3u && g_alarm_seen_vblanks == 3u,
           "a VBLANK owed from before the window keeps the backlog ahead of its alarm");

    /* An alarm that falls behind gets one call before the VBLANK. Its other late calls come after
     * pauses, in which the interrupted thread runs (mask-alarm-again; #6438). */
    alarm_fixture();
    begin_clock_fixture(1, 0u);
    g_test_body = alarm_body;
    s_cur = mk(0x24au, TH_RUNNING, 20);
    g_test_vblank_handler = 0x00001234u;
    set_host_us(100u);
    vtime_refresh();
    scheduler_service_pending();
    g_test_handler_calls = 0u;
    s_vbl_next_us = 16683u;
    const uint32_t again = sched_suspend_interrupts();
    g_alarm_ret = 6000u;
    sched_alarm_set(6000u, ALARM_HANDLER, 0x90u);
    set_host_us(20000u);
    vtime_refresh();
    sched_resume_interrupts(again);
    expect(g_alarm_calls == 1u && !g_alarm_seen_vblanks && g_test_handler_calls == 1u,
           "only the first call runs at resume, before the window's VBLANK");
    for (unsigned i = 1; i <= 2u; i++) {
        const uint64_t due = 20005u + i * 210u;
        set_host_us(due - 1u);
        sr_yield(&g_cpu_store);
        expect(g_alarm_calls == i && sched_current_uid() == 0x24au && !sched_is_intr_context(),
               "the interrupted thread runs until the next late call");
        g_cpu_store.r[16] = i;
        set_host_us(due);
        sr_yield(&g_cpu_store);
        expect(g_alarm_calls == i + 1u && g_alarm_seen_time == due &&
                   g_alarm_seen_frame.r[16] == i && g_alarm_seen_vblanks == 1u,
               "each late call sees the thread's progress and follows the VBLANK");
    }
    expect(sched_alarm_next_deadline() == 24100u, "the next call keeps its original time");
    s_host_ns_fn = NULL;
}

static void test_alarm_is_a_wake_source_for_the_idle_scheduler(void) {
    alarm_fixture();
    uint32_t uid = sched_alarm_set(5000u, ALARM_HANDLER, 1u);

    /* Nobody is waiting: the alarm cannot ready anyone, so it must not keep a run alive. */
    SchedIdleState st = sched_classify_idle();
    expect(st.soonest == SCHED_WAIT_FOREVER && st.unwakeable,
           "a pending alarm with no waiting thread does not make an idle run wakeable");

    /* A thread asleep with no deadline of its own is released only by the handler. */
    TCB *sleeper = &s_tcb[mk(0x250u, TH_WAIT_OBJ, 32)];
    sleeper->wait_obj = 0x53000009u;
    sleeper->wake = SCHED_WAIT_FOREVER;
    st = sched_classify_idle();
    expect(st.soonest == 5000u, "the idle scheduler sees the alarm deadline as its next wake");
    expect(!st.unwakeable, "a sleeper waiting on an alarm is not a deadlock");

    /* The earlier of a thread's deadline and the alarm wins. */
    TCB *delayed = &s_tcb[mk(0x251u, TH_WAIT_DELAY, 32)];
    delayed->wake = 3000u;
    st = sched_classify_idle();
    expect(st.soonest == 3000u, "an earlier thread deadline still wins");
    delayed->wake = 9000u;
    st = sched_classify_idle();
    expect(st.soonest == 5000u, "an earlier alarm deadline wins over a later thread deadline");

    /* Interrupts disabled: the alarm cannot be delivered, so it cannot be waited for. */
    delayed->wake = SCHED_WAIT_FOREVER;
    delayed->state = TH_DORMANT;
    s_interrupts_enabled = 0;
    st = sched_classify_idle();
    expect(st.soonest == SCHED_WAIT_FOREVER && st.unwakeable,
           "with interrupts disabled the alarm is not a wake source");
    s_interrupts_enabled = 1;
    expect(sched_classify_idle().soonest == 5000u, "enabled again, the alarm is the next wake");

    expect(sched_alarm_cancel(uid) == 0u, "cancel the pending alarm");
    st = sched_classify_idle();
    expect(st.unwakeable, "with the alarm cancelled the same sleeper is a deadlock again");
}

/* Opt-in GE completion timing (hle.c, SR_GE_TIMING): the scheduler side is a registered
 * deadline plus a service step.  These fakes stand in for hle.c's list table. */
static uint64_t g_ge_fake_deadline = SCHED_WAIT_FOREVER;
static unsigned g_ge_fake_calls;
static int g_ge_fake_seen_cur;
static unsigned g_ge_fake_seen_vblanks;
static unsigned g_ge_fake_seen_alarms;
static uint64_t g_ge_fake_seen_time;

static uint64_t ge_fake_next_deadline(void) { return g_ge_fake_deadline; }
static void ge_fake_service_due(void) {
    g_ge_fake_calls++;
    g_ge_fake_seen_cur = s_cur;
    g_ge_fake_seen_vblanks = g_test_handler_calls;
    g_ge_fake_seen_alarms = g_alarm_calls;
    g_ge_fake_seen_time = s_vtime_us;
    g_ge_fake_deadline = SCHED_WAIT_FOREVER;   /* the due list completed */
}

static void ge_timing_fixture(void) {
    alarm_fixture();
    g_ge_fake_deadline = SCHED_WAIT_FOREVER;
    g_ge_fake_calls = 0;
    g_ge_fake_seen_cur = 0;
    g_ge_fake_seen_vblanks = 0;
    g_ge_fake_seen_alarms = 0;
    g_ge_fake_seen_time = 0;
    sched_set_ge_timing_hooks(ge_fake_next_deadline, ge_fake_service_due);
}

/* MUTANT: drop scheduler_ge_due() from scheduler_service_pending -- the completion is never
 *   delivered; service it ahead of the VBLANK batch or after alarms -- the ordering checks fail;
 *   leave s_cur alone around the hook -- the interrupt-context check fails. */
static void test_ge_timing_completion_is_an_interrupt_source(void) {
    ge_timing_fixture();
    int running = mk(0x260u, TH_RUNNING, 20);
    s_cur = running;

    g_ge_fake_deadline = 2500u;
    s_vtime_us = 2499u;
    scheduler_service_pending();
    expect(g_ge_fake_calls == 0u, "GE timing: no completion before the modelled time");
    s_vtime_us = 2500u;
    scheduler_service_pending();
    expect(g_ge_fake_calls == 1u && g_ge_fake_seen_time == 2500u,
           "GE timing: the completion is delivered once the modelled time is reached");
    expect(g_ge_fake_seen_cur == -1 && s_cur == running,
           "GE timing: completion runs in interrupt context and the thread is current again");
    scheduler_service_pending();
    expect(g_ge_fake_calls == 1u, "GE timing: a delivered completion is not delivered again");

    /* Under a CpuSuspendIntr window it waits for the resume, like an alarm. */
    g_ge_fake_deadline = 3000u;
    s_vtime_us = 4000u;
    uint32_t token = sched_suspend_interrupts();
    scheduler_service_pending();
    expect(g_ge_fake_calls == 1u, "GE timing: no completion while interrupts are suspended");
    expect(sched_ge_wake_deadline() == SCHED_WAIT_FOREVER,
           "GE timing: an undeliverable completion is not an idle wake source");
    sched_resume_interrupts(token);
    expect(g_ge_fake_calls == 2u, "GE timing: the completion is delivered at the resume");

    /* A VBLANK episode, a GE completion and an alarm all due: VBLANK, GE, then the alarm. */
    ge_timing_fixture();
    s_cur = mk(0x261u, TH_RUNNING, 20);
    g_test_vblank_handler = 0x00001234u;
    sched_alarm_set(300u, ALARM_HANDLER, 0x66u);
    g_ge_fake_deadline = 300u;
    s_vtime_us = 320u;
    sched_raise_interrupt(SCHED_INTR_VBLANK);
    scheduler_service_pending();
    expect(g_test_handler_calls == 1u && g_ge_fake_calls == 1u && g_alarm_calls == 1u,
           "GE timing: all three sources were delivered");
    expect(g_ge_fake_seen_vblanks == 1u && g_ge_fake_seen_alarms == 0u,
           "GE timing: the completion runs after the VBLANK episode and before the alarm");

    sched_set_ge_timing_hooks(NULL, NULL);
}

/* MUTANT: drop the GE deadline from sched_classify_idle -- a thread delayed only by a
 *   DrawSync whose list is drawing would rely on its own delay; a waiter released by the
 *   finish callback alone is then reported as a deadlock. */
static void test_ge_timing_completion_is_an_idle_wake_source(void) {
    ge_timing_fixture();
    g_ge_fake_deadline = 7000u;
    SchedIdleState st = sched_classify_idle();
    expect(st.soonest == SCHED_WAIT_FOREVER && st.unwakeable,
           "GE timing: a drawing list with no waiting thread does not keep an idle run alive");

    TCB *sleeper = &s_tcb[mk(0x262u, TH_WAIT_OBJ, 32)];
    sleeper->wait_obj = 0x53000010u;
    sleeper->wake = SCHED_WAIT_FOREVER;
    st = sched_classify_idle();
    expect(st.soonest == 7000u && !st.unwakeable,
           "GE timing: a thread waiting on a finish callback sees the completion as its next wake");

    sched_set_ge_timing_hooks(NULL, NULL);
    st = sched_classify_idle();
    expect(st.soonest == SCHED_WAIT_FOREVER && st.unwakeable,
           "GE timing: with no hooks registered the scheduler is unchanged");
}

/* The alarm table holds thousands (PSP-ALARM-001, #5681), so a window can owe far more than a few: each
 * of 300 runs once, by deadline, before the VBLANK. */
enum { WIN_MANY_ALARMS = 300 };
static unsigned g_many_calls, g_many_wrong;
static void many_alarms_body(CpuState *s) {
    if (s->r[4] != WIN_MANY_ALARMS - 1u - g_many_calls || g_test_handler_calls) g_many_wrong++;
    g_many_calls++;
    s->r[2] = 0u;
}
static void test_a_masked_window_runs_hundreds_of_alarms(void) {
    alarm_fixture();
    begin_clock_fixture(1, 0u);
    g_test_body = many_alarms_body;
    g_many_calls = g_many_wrong = 0u;
    s_cur = mk(0x24cu, TH_RUNNING, 20);
    g_test_vblank_handler = 0x00001234u;
    set_host_us(100u);
    vtime_refresh();
    scheduler_service_pending();
    g_test_handler_calls = 0u;
    s_vbl_next_us = 16683u;
    const uint32_t token = sched_suspend_interrupts();
    unsigned set = 0;
    for (uint32_t i = 0; i < WIN_MANY_ALARMS; i++)       /* the last one set is due first */
        set += (int32_t)sched_alarm_set(15000u - 10u * i, ALARM_HANDLER, i) > 0;
    set_host_us(20000u);
    vtime_refresh();
    sched_resume_interrupts(token);
    expect(set == WIN_MANY_ALARMS && g_many_calls == WIN_MANY_ALARMS && g_many_wrong == 0u &&
               g_test_handler_calls == 1u,
           "300 alarms due in one window run once each, by deadline, before its VBLANK");
    s_host_ns_fn = NULL;
}

/* The resume of a window that owes a VBLANK, with several timers due (#325). The log has one letter per
 * handler call: an alarm's common word, a VTimer's id, 'G' a GE completion, 'V' a VBLANK. */
enum { WIN_VTIMERS = 3 };
typedef struct {
    uint32_t uid, period;     /* the uid is the log letter; a zero period ends the timer */
    uint64_t deadline;
} WinVtimer;
static WinVtimer g_win_vt[WIN_VTIMERS];
static char g_win_log[32];
static unsigned g_win_len, g_win_vblanks, g_win_depth, g_win_nested;
static char g_win_repeats;                 /* the alarm that returns 2000 us; every other one ends */
static char g_win_masks;                   /* the handler that returns with interrupts suspended */
static uint32_t g_win_cancels;             /* the alarm the first handler cancels */
static uint64_t g_win_moves;               /* the time at which the first handler puts the second VTimer */

static void win_put(char c) {
    if (g_win_len + 1u < sizeof g_win_log) g_win_log[g_win_len++] = c;
}
static void win_put_vblanks(void) {
    for (; g_win_vblanks < g_test_handler_calls; g_win_vblanks++) win_put('V');
}
/* What every timer handler does. It brackets itself with a suspend and a resume, as guest handlers
 * may: that resume must not start another source inside the handler. */
static void win_handler(char c) {
    if (g_win_depth++) g_win_nested++;
    win_put_vblanks();
    win_put(c);
    sched_resume_interrupts(sched_suspend_interrupts());
    if (g_win_cancels) (void)sched_alarm_cancel(g_win_cancels);
    g_win_cancels = 0u;
    if (g_win_moves) g_win_vt[1].deadline = g_win_moves;
    g_win_moves = 0u;
    if (g_win_masks == c) (void)sched_suspend_interrupts();
    g_win_depth--;
}
static void win_alarm_body(CpuState *s) {
    const char c = (char)s->r[4];
    win_handler(c);
    s->r[2] = g_win_repeats == c ? 2000u : 0u;
}
static uint64_t win_vt_next(void) {
    uint64_t next = SCHED_WAIT_FOREVER;
    for (unsigned i = 0; i < WIN_VTIMERS; i++)
        if (g_win_vt[i].uid && g_win_vt[i].deadline < next) next = g_win_vt[i].deadline;
    return next;
}
static unsigned win_vt_list(SrSchedVtimerDue *out, unsigned max) {
    unsigned n = 0;
    for (unsigned i = 0; i < WIN_VTIMERS && n < max; i++)
        if (g_win_vt[i].uid && g_win_vt[i].deadline <= s_vtime_us)
            out[n++] = (SrSchedVtimerDue){ .deadline = g_win_vt[i].deadline, .uid = g_win_vt[i].uid };
    return n;
}
static void win_vt_service(uint32_t uid) {
    WinVtimer *t = NULL;
    for (unsigned i = 0; i < WIN_VTIMERS && !t; i++)
        if (g_win_vt[i].uid == uid && g_win_vt[i].deadline <= s_vtime_us) t = &g_win_vt[i];
    if (!t) return;
    const uint64_t scheduled = t->deadline;
    t->deadline = SCHED_WAIT_FOREVER;
    win_handler((char)t->uid);
    if (t->period) t->deadline = scheduled + t->period;
    else t->uid = 0u;
}
static void win_ge_service(void) {
    win_put_vblanks();
    win_put('G');
    g_ge_fake_deadline = SCHED_WAIT_FOREVER;
}

/* Interrupts suspended at 100 us, a VBLANK due at 16683 us. */
static uint32_t win_open(void) {
    alarm_fixture();
    begin_clock_fixture(1, 0u);
    g_test_body = win_alarm_body;
    s_cur = mk(0x24bu, TH_RUNNING, 20);
    g_test_vblank_handler = 0x00001234u;
    set_host_us(100u);
    vtime_refresh();
    scheduler_service_pending();                   /* the fixture's period due at 0 */
    g_test_handler_calls = 0u;
    s_vbl_next_us = 16683u;
    memset(g_win_vt, 0, sizeof g_win_vt);
    memset(g_win_log, 0, sizeof g_win_log);
    g_win_len = g_win_vblanks = g_win_depth = g_win_nested = 0u;
    g_win_repeats = g_win_masks = 0;
    g_win_cancels = 0u;
    g_win_moves = 0u;
    g_ge_fake_deadline = SCHED_WAIT_FOREVER;
    sched_set_vtimer_hooks(win_vt_next, win_vt_list, win_vt_service);
    sched_set_ge_timing_hooks(ge_fake_next_deadline, win_ge_service);
    return sched_suspend_interrupts();
}
static void win_vtimer(unsigned slot, char id, uint64_t deadline, uint32_t period) {
    g_win_vt[slot] = (WinVtimer){ .uid = (uint32_t)id, .period = period, .deadline = deadline };
}
/* Resume at 20000 us and compare the calls. */
static void win_close(uint32_t token, const char *calls, const char *what) {
    set_host_us(20000u);
    vtime_refresh();
    expect(s_vblank_masked_pending && g_win_len == 0u, "the window holds every source back");
    sched_resume_interrupts(token);
    win_put_vblanks();
    if (strcmp(g_win_log, calls) != 0)
        fprintf(stderr, "window calls: got %s, want %s\n", g_win_log, calls);
    expect(strcmp(g_win_log, calls) == 0, what);
    expect(g_win_nested == 0u, "no handler of the window runs inside another");
}

/* MUTANT: swap the alarm and the VTimer, or their tie -- the order cases fail; leave
 *   s_servicing_interrupts clear in scheduler_timer_interrupt -- handlers nest; drop its
 *   s_interrupts_enabled test -- the masking case fails; let the VBLANK in before the window's timers, or
 *   give them two interrupts before it -- the first three cases fail. */
static void test_each_due_timer_of_a_masked_window_runs_once_before_its_vblank(void) {
    uint32_t token = win_open();
    win_vtimer(0, 'x', 4000u, 0u);
    win_vtimer(1, 'y', 8000u, 0u);
    win_close(token, "xyV", "two VTimers of one window both run before its VBLANK");

    token = win_open();
    g_win_repeats = 'a';
    sched_alarm_set(3900u, ALARM_HANDLER, 'a');    /* due at 4000, then every 2000 */
    sched_alarm_set(17900u, ALARM_HANDLER, 'b');
    win_close(token, "abV", "a rescheduling alarm does not take a later alarm's turn");
    for (unsigned i = 1; i <= 8u; i++) {
        set_host_us(20005u + i * 210u);
        sr_yield(&g_cpu_store);
        expect(g_win_len == 3u + i, "one more late call after each pause");
    }
    expect(!strcmp(g_win_log, "abVaaaaaaaa") && !g_win_nested, "all eight missed calls run in order");

    token = win_open();
    win_vtimer(0, 'x', 4000u, 8000u);              /* 4000, 12000, 20000 */
    win_vtimer(1, 'y', 18000u, 0u);
    win_close(token, "xyV", "nor does a rescheduling VTimer take a later VTimer's turn");
    for (unsigned i = 1; i <= 2u; i++) {
        set_host_us(20005u + i * 210u);
        sr_yield(&g_cpu_store);
        expect(g_win_len == 3u + i, "its late calls come after pauses, like an alarm's");
    }
    expect(!strcmp(g_win_log, "xyVxx") && !g_win_nested, "two late calls of the VTimer");

    /* mask-vtimer-alarm and mask-alarm-vtimer: by due time, either way round. */
    token = win_open();
    win_vtimer(0, 'x', 4000u, 0u);
    sched_alarm_set(7900u, ALARM_HANDLER, 'a');
    win_close(token, "xaV", "an earlier VTimer runs before the alarm");
    token = win_open();
    win_vtimer(0, 'x', 8000u, 0u);
    sched_alarm_set(3900u, ALARM_HANDLER, 'a');
    win_close(token, "axV", "an earlier alarm runs before the VTimer");
    token = win_open();
    win_vtimer(0, 'x', 4000u, 0u);
    sched_alarm_set(3900u, ALARM_HANDLER, 'a');
    sched_alarm_set(3900u, ALARM_HANDLER, 'b');
    win_close(token, "abxV", "equal due times keep the service loop's order");

    token = win_open();
    sched_alarm_set(3900u, ALARM_HANDLER, 'a');
    g_win_cancels = sched_alarm_set(7900u, ALARM_HANDLER, 'b');
    sched_alarm_set(8900u, ALARM_HANDLER, 'c');
    win_close(token, "acV", "an alarm that an earlier handler cancelled is not called");

    token = win_open();
    g_win_repeats = 'a';
    g_win_cancels = sched_alarm_set(3900u, ALARM_HANDLER, 'a');
    sched_alarm_set(7900u, ALARM_HANDLER, 'b');
    win_close(token, "abV", "an alarm that cancels itself in its handler asks for nothing any more");
    expect(sched_alarm_next_deadline() == SCHED_WAIT_FOREVER && !s_alarm_live, "and its slot is free");

    /* The runtime's choice, unmeasured on a PSP: a handler that moves another timer. Behind the one that
     * runs, it is called in the same interrupt, in front of it after the next pause. */
    token = win_open();
    win_vtimer(0, 'x', 4000u, 0u);
    win_vtimer(1, 'y', 90000u, 0u);
    g_win_moves = 5000u;
    win_close(token, "xyV", "a VTimer that a handler moves behind itself is called after it");
    token = win_open();
    win_vtimer(0, 'x', 4000u, 0u);
    win_vtimer(1, 'y', 8000u, 0u);
    g_win_moves = 3000u;
    win_close(token, "xV", "one that a handler moves in front of itself waits for the next interrupt");
    set_host_us(20215u);
    sr_yield(&g_cpu_store);
    expect(!strcmp(g_win_log, "xVy"), "and is called then");

    /* A handler that returns with interrupts suspended ends the interrupt; the rest stays in the list. The
     * next resume has no window of its own timers left to put first, so the VBLANK comes at once. */
    token = win_open();
    g_win_masks = 'a';
    sched_alarm_set(3900u, ALARM_HANDLER, 'a');
    sched_alarm_set(7900u, ALARM_HANDLER, 'b');
    win_close(token, "a", "nothing runs after a handler that leaves interrupts suspended");
    sched_resume_interrupts(1u);
    win_put_vblanks();
    expect(!strcmp(g_win_log, "aV"), "the next resume delivers the VBLANK");
    set_host_us(20214u);
    sr_yield(&g_cpu_store);
    expect(!strcmp(g_win_log, "aV"), "the other alarm waits for the pause, which the first one's return began");
    set_host_us(20215u);
    sr_yield(&g_cpu_store);
    expect(!strcmp(g_win_log, "aVb") && !g_win_nested, "and comes as it ends");

    /* The runtime's choice, unmeasured on a PSP: a GE completion runs after the window's VBLANK. */
    token = win_open();
    g_ge_fake_deadline = 2000u;
    sched_alarm_set(3900u, ALARM_HANDLER, 'a');
    win_close(token, "aVG", "a GE completion due in the window follows its VBLANK");

    sched_set_vtimer_hooks(NULL, NULL, NULL);
    sched_set_ge_timing_hooks(NULL, NULL);
    s_host_ns_fn = NULL;
}

/* ---- late timers against the PSP's record (#6438) ---------------------------------------
 *
 * intr-late-timers ran on three boots of a PSP-3000 (6.61) on 1 January 2027, intr-late-turns on two. At 222 MHz
 * every boot gave the same order of calls. docs/HARDWARE_ORACLE.md, "Late timers", has the results.
 *
 * A log has one letter per handler call: A and B are alarms, U and V VTimers, 'v' the VBLANK handler.
 * "|215 " says that the interrupted thread ran on, and that the next call came 215 us after the
 * return of the last one; letters side by side follow one another before any thread. `psp` is one pass at 222 MHz
 * (the second one of boot 658), or for intr-late-turns the order of every pass, its bars without a number. `here` is
 * what this runtime must do to the microsecond. The two have the same letters and bars, and the pauses agree to
 * 25 us: a PSP enters a handler 5 to 15 us after its interrupt, which is not modelled. Two things have no
 * explanation yet: the pause of 234 us in the VBLANK row, which every pass has, and single pauses of 353 to 376 us,
 * up to two in a hundred, which this pass does not have.
 *
 * MUTANT, each fails here: no pause, a pause for alarms only, or one pause per timer; a pause counted from the
 *   handler's entry; each late timer called once per interrupt; the timer that has just run called
 *   again at once; the clock read again before each handler; the following timer looked for from the
 *   front of the list. */
enum { LT_TIMERS = 3 };
typedef struct {
    char id;
    uint32_t due, every, calls;      /* us */
    uint32_t hold, first_hold;       /* how long the handler takes, and the first call when that differs */
} LtTimer;
typedef struct {
    const char *name;
    uint32_t resume_us;              /* a masked window from 100 us to here; 0 for none */
    LtTimer timers[LT_TIMERS];
    const char *psp, *here;
} LtCell;
static const LtCell k_late_cells[] = {
    {"an alarm that is never late", 0u, {{'A', 4533, 500, 8, 0, 0}},
     "A|491 A|499 A|501 A|498 A|499 A|499 A|499 A", "A|500 A|500 A|500 A|500 A|500 A|500 A|500 A"},
    {"a VTimer that is never late", 0u, {{'V', 4533, 500, 8, 0, 0}},
     "V|490 V|499 V|499 V|499 V|499 V|499 V|499 V", "V|500 V|500 V|500 V|500 V|500 V|500 V|500 V"},
    {"one late alarm", 12000u, {{'A', 4533, 500, 8, 0, 0}},
     "A|215 A|212 A|210 A|209 A|209 A|210 A|213 A", "A|215 A|210 A|210 A|210 A|210 A|210 A|210 A"},
    {"a late alarm that catches up", 12000u, {{'A', 5033, 2000, 6, 0, 0}},
     "A|215 A|213 A|209 A|381 A|2000 A", "A|215 A|210 A|210 A|398 A|2000 A"},
    {"a handler of 100 us", 12000u, {{'A', 4533, 500, 8, 100, 0}},
     "A|220 A|211 A|209 A|209 A|210 A|209 A|212 A", "A|215 A|210 A|210 A|210 A|210 A|210 A|210 A"},
    {"a handler of 300 us", 12000u, {{'A', 4533, 500, 8, 300, 0}},
     "A|216 A|212 A|210 A|210 A|211 A|211 A|211 A", "A|215 A|210 A|210 A|210 A|210 A|210 A|210 A"},
    {"one late VTimer", 12000u, {{'V', 4533, 500, 8, 0, 0}},
     "V|215 V|214 V|210 V|210 V|210 V|212 V|211 V", "V|215 V|210 V|210 V|210 V|210 V|210 V|210 V"},
    {"a VTimer's handler of 300 us", 12000u, {{'V', 4533, 500, 8, 300, 0}},
     "V|216 V|213 V|210 V|210 V|210 V|211 V|211 V", "V|215 V|210 V|210 V|210 V|210 V|210 V|210 V"},
    {"a second late alarm with one call", 12000u, {{'A', 4533, 500, 8, 0, 0}, {'B', 5233, 0, 1, 300, 0}},
     "AB|219 A|214 A|209 A|209 A|211 A|210 A|209 A", "AB|215 A|210 A|210 A|210 A|210 A|210 A|210 A"},
    {"a late VTimer and a late alarm with one call", 12000u, {{'V', 4533, 500, 8, 0, 0}, {'B', 5233, 0, 1, 300, 0}},
     "VB|218 V|213 V|210 V|210 V|210 V|211 V|211 V", "VB|215 V|210 V|210 V|210 V|210 V|210 V|210 V"},
    {"an alarm that falls due in the first one's handler", 12000u,
     {{'A', 4533, 500, 8, 0, 150}, {'B', 12113, 0, 1, 0, 0}},
     "A|221 AB|224 A|211 A|209 A|213 A|210 A|210 A", "A|215 AB|210 A|210 A|210 A|210 A|210 A|210 A"},
    {"the same, and its own handler takes 300 us", 12000u,
     {{'A', 4533, 500, 8, 0, 150}, {'B', 12113, 0, 1, 300, 0}},
     "A|216 AB|222 A|211 A|209 A|211 A|210 A|211 A", "A|215 AB|210 A|210 A|210 A|210 A|210 A|210 A"},
    {"two late alarms take turns", 12000u, {{'A', 4533, 500, 8, 0, 0}, {'B', 4733, 500, 8, 0, 0}},
     "ABABABABABABABAB", "ABABABABABABABAB"},
    {"two late VTimers take turns", 12000u, {{'V', 4533, 500, 8, 0, 0}, {'U', 4733, 500, 8, 0, 0}},
     "VUVUVUVUVUVUVUVU", "VUVUVUVUVUVUVUVU"},
    {"a late VTimer and a VBLANK handler of 300 us", 20000u, {{'V', 4533, 500, 8, 0, 0}},
     "VvV|221 V|213 V|234 V|214 V|210 V|210 V", "VvV|215 V|210 V|210 V|210 V|210 V|210 V"},
    {"a late alarm and a late VTimer", 12000u, {{'A', 4500, 500, 5, 0, 0}, {'V', 4700, 500, 5, 0, 0}},
     "AVAVAVAVAV", "AVAVAVAVAV"},
    {"a late VTimer and a late alarm", 12000u, {{'V', 4500, 500, 5, 0, 0}, {'A', 4700, 500, 5, 0, 0}},
     "VAVAVAVAVA", "VAVAVAVAVA"},
    {"two late alarms and a late VTimer", 12000u,
     {{'A', 4500, 500, 5, 0, 0}, {'B', 4700, 500, 5, 0, 0}, {'V', 4850, 500, 5, 0, 0}},
     "ABVABVABVABVABV", "ABVABVABVABVABV"},
    {"a late alarm and two late VTimers", 12000u,
     {{'A', 4500, 500, 5, 0, 0}, {'V', 4700, 500, 5, 0, 0}, {'U', 4850, 500, 5, 0, 0}},
     "AVUAVUAVUAVUAVU", "AVUAVUAVUAVUAVU"},
    {"a fast alarm that stays in front", 12000u, {{'A', 4500, 100, 5, 0, 0}, {'B', 5500, 500, 5, 0, 0}},
     "AB|AB|AB|AB|AB", "AB|215 AB|210 AB|210 AB|210 AB"},
    {"two fast alarms in front of a VTimer", 12000u,
     {{'A', 4500, 100, 5, 0, 0}, {'B', 5500, 100, 5, 0, 0}, {'V', 6520, 500, 5, 0, 0}},
     "ABV|ABV|ABV|ABV|ABV", "ABV|215 ABV|210 ABV|210 ABV|210 ABV"},
    {"three late timers with three periods", 12000u,
     {{'A', 4500, 1000, 5, 0, 0}, {'B', 5200, 100, 5, 0, 0}, {'V', 6050, 500, 5, 0, 0}},
     "ABAVAVA|BVA|BV|BV|B", "ABAVAVA|215 BVA|210 BV|210 BV|210 B"},
    {"a VTimer that falls due in the first of two late handlers", 12000u,
     {{'A', 4500, 0, 1, 300, 0}, {'B', 5200, 0, 1, 0, 0}, {'V', 12150, 500, 5, 0, 0}},
     "AB|V|V|V|V|V", "AB|215 V|210 V|425 V|500 V|500 V"},
};

typedef struct { LtTimer t; uint64_t deadline; unsigned done; } LtRun;
static LtRun g_lt[LT_TIMERS];
static char g_lt_log[256];
static size_t g_lt_len;
static int g_lt_ran;                 /* the interrupted thread has run since the last handler returned */
static uint64_t g_lt_exit;
static unsigned g_lt_vblanks;

static uint64_t lt_now(void) { return g_test_host_ns / 1000u; }
static void lt_enter(char c) {
    if (g_lt_ran && g_lt_len)
        g_lt_len += (size_t)snprintf(g_lt_log + g_lt_len, sizeof g_lt_log - g_lt_len, "|%u ",
                                     (unsigned)(lt_now() - g_lt_exit));
    if (g_lt_len + 2u < sizeof g_lt_log) g_lt_log[g_lt_len++] = c;
    g_lt_log[g_lt_len] = 0;
    g_lt_ran = 0;
}
static void lt_put_vblanks(void) {
    for (; g_lt_vblanks < g_test_handler_calls; g_lt_vblanks++) lt_enter('v');
}
static LtRun *lt_find(uint32_t id) {
    for (unsigned i = 0; i < LT_TIMERS; i++)
        if ((uint32_t)g_lt[i].t.id == id) return &g_lt[i];
    return NULL;
}
static int lt_is_vtimer(const LtRun *r) { return r->t.id == 'U' || r->t.id == 'V'; }
/* No handler reads the clock: the scheduler has to find out itself how long one took. */
static uint32_t lt_handler(uint32_t id) {
    LtRun *r = lt_find(id);
    lt_put_vblanks();
    lt_enter((char)id);
    g_test_host_ns += 1000ull * (r->done == 0u && r->t.first_hold ? r->t.first_hold : r->t.hold);
    g_lt_exit = lt_now();
    return ++r->done < r->t.calls ? r->t.every : 0u;
}
static void lt_alarm_body(CpuState *s) { s->r[2] = lt_handler(s->r[4]); }
static uint64_t lt_vt_next(void) {
    uint64_t next = SCHED_WAIT_FOREVER;
    for (unsigned i = 0; i < LT_TIMERS; i++)
        if (lt_is_vtimer(&g_lt[i]) && g_lt[i].deadline < next) next = g_lt[i].deadline;
    return next;
}
static unsigned lt_vt_list(SrSchedVtimerDue *out, unsigned max) {
    unsigned n = 0;
    for (unsigned i = 0; i < LT_TIMERS && n < max; i++)
        if (lt_is_vtimer(&g_lt[i]) && g_lt[i].deadline <= s_vtime_us)
            out[n++] = (SrSchedVtimerDue){.deadline = g_lt[i].deadline, .uid = (uint32_t)g_lt[i].t.id};
    return n;
}
static void lt_vt_service(uint32_t uid) {
    LtRun *r = lt_find(uid);
    const uint64_t scheduled = r->deadline;
    r->deadline = SCHED_WAIT_FOREVER;
    const uint32_t ret = lt_handler(uid);
    if (ret) r->deadline = scheduled + ret;
}
/* The timers set and a masked window open at 100 us. No VBLANK comes unless a cell turns one on. */
static uint32_t lt_open(const LtTimer timers[LT_TIMERS]) {
    alarm_fixture();
    begin_clock_fixture(1, 100u);
    disable_vblank_sources();
    vtime_refresh();
    g_test_body = lt_alarm_body;
    s_cur = mk(0x24eu, TH_RUNNING, 20);
    memset(g_lt, 0, sizeof g_lt);
    memset(g_lt_log, 0, sizeof g_lt_log);
    g_lt_len = 0u;
    g_lt_ran = 0;
    g_lt_exit = 0u;
    g_lt_vblanks = 0u;
    sched_set_vtimer_hooks(lt_vt_next, lt_vt_list, lt_vt_service);
    const uint32_t token = sched_suspend_interrupts();
    for (unsigned i = 0; i < LT_TIMERS && timers[i].id; i++) {
        g_lt[i].t = timers[i];
        if (lt_is_vtimer(&g_lt[i])) g_lt[i].deadline = timers[i].due;
        else sched_alarm_set(timers[i].due - 100u, ALARM_HANDLER, (uint32_t)timers[i].id);
    }
    return token;
}
static void lt_thread_runs(uint64_t us) {      /* the interrupted thread, with a service point every microsecond */
    while (us--) {
        g_test_host_ns += 1000ull;
        g_lt_ran = 1;
        sr_yield(&g_cpu_store);
    }
}
static void lt_close(void) {
    sched_set_vtimer_hooks(NULL, NULL, NULL);
    s_host_ns_fn = NULL;
}
/* The same letters and bars, and every recorded pause within 25 us; a bar alone is one of 205 us or more. */
static int lt_like_the_psp(const char *psp, const char *here) {
    while (*psp && *here) {
        if (*psp == ' ') { psp++; continue; }
        if (*here == ' ') { here++; continue; }
        if (*psp++ != *here) return 0;
        if (*here++ != '|') continue;
        const long got = strtol(here, (char **)&here, 10);
        if (*psp < '0' || *psp > '9') {
            if (got < 205) return 0;
        } else {
            const long want = strtol(psp, (char **)&psp, 10);
            if (labs(got - want) > 25) return 0;
        }
    }
    return !*psp && !*here;
}
static void test_late_timers_follow_the_psp_record(void) {
    char msg[160];
    for (size_t i = 0; i < sizeof k_late_cells / sizeof k_late_cells[0]; i++) {
        const LtCell *cell = &k_late_cells[i];
        const uint32_t token = lt_open(cell->timers);
        unsigned calls = 0;
        for (unsigned t = 0; t < LT_TIMERS; t++) calls += cell->timers[t].calls;
        if (strchr(cell->psp, 'v')) {
            g_test_vblank_handler = 0x00001234u;
            g_test_handler_unread_us = 300u;
            s_vbl_next_us = 16683u;
        }
        if (cell->resume_us) set_host_us(cell->resume_us);
        sched_resume_interrupts(token);
        lt_put_vblanks();
        s_vbl_next_us = SCHED_WAIT_FOREVER;
        for (unsigned us = 0; us < 20000u && calls > g_lt[0].done + g_lt[1].done + g_lt[2].done; us++)
            lt_thread_runs(1u);
        lt_thread_runs(3000u);
        snprintf(msg, sizeof msg, "late timers, %s: the calls and the pauses of this runtime", cell->name);
        expect(!strcmp(g_lt_log, cell->here), msg);
        snprintf(msg, sizeof msg, "late timers, %s: the PSP's order and pauses", cell->name);
        expect(lt_like_the_psp(cell->psp, g_lt_log), msg);
        if (strcmp(g_lt_log, cell->here))
            fprintf(stderr, "late timers, %s:\n  got  %s\n  want %s\n  PSP  %s\n", cell->name, g_lt_log,
                    cell->here, cell->psp);
        lt_close();
    }
}

/* One late alarm whose handler takes 120 us and asks for its next call at a chosen distance from its own
 * return. The PSP's distances are its handler entries, 5 to 15 us after the interrupt's time.
 * MUTANT: keep a near call's own time -- the rows below 205 fail; wait for the pause at 205 us too -- that
 *   row fails; move the later ones -- the rest. */
static const struct { int due; unsigned psp, here; } k_near[4][7] = {
    {{-400, 215, 215}, {-200, 212, 210}, {-100, 209, 210}, {-50, 209, 210}, {-20, 210, 210}, {-1, 210, 210}, {0, 209, 210}},
    {{25, 215, 215}, {50, 212, 210}, {75, 209, 210}, {100, 209, 210}, {125, 209, 210}, {150, 210, 210}, {175, 209, 210}},
    {{200, 215, 215}, {205, 211, 205}, {210, 216, 210}, {215, 221, 215}, {220, 226, 220}, {225, 231, 225}, {230, 236, 230}},
    {{240, 255, 240}, {260, 266, 260}, {280, 286, 280}, {300, 308, 300}, {350, 356, 350}, {400, 407, 400}, {500, 510, 500}},
};
static unsigned g_near_row, g_near_calls;
static uint64_t g_near_schedule, g_near_exit;
static unsigned g_near_gap[7];
static void near_body(CpuState *s) {
    if (g_near_calls) g_near_gap[g_near_calls - 1u] = (unsigned)(lt_now() - g_near_exit);
    g_test_host_ns += 120000ull;
    g_near_exit = lt_now();
    if (g_near_calls == 7u) { s->r[2] = 0u; g_near_calls++; return; }
    const uint64_t next = g_near_exit + (uint64_t)(int64_t)k_near[g_near_row][g_near_calls].due;
    s->r[2] = (uint32_t)(next - g_near_schedule);
    g_near_schedule = next;
    g_near_calls++;
}
static void test_a_next_call_waits_for_the_pause_or_keeps_its_time(void) {
    static const LtTimer none[LT_TIMERS] = {{0}};
    char msg[160];
    for (g_near_row = 0; g_near_row < 4u; g_near_row++) {
        const uint32_t token = lt_open(none);
        g_test_body = near_body;
        g_near_calls = 0u;
        g_near_schedule = 4533u;
        sched_alarm_set(4433u, ALARM_HANDLER, 1u);
        set_host_us(12000u);
        sched_resume_interrupts(token);
        lt_thread_runs(4000u);
        expect(g_near_calls == 8u, "a near next call: eight calls");
        for (unsigned i = 0; i < 7u; i++) {
            const int want = (int)k_near[g_near_row][i].here, psp = (int)k_near[g_near_row][i].psp;
            snprintf(msg, sizeof msg, "a next call due %d us after the handler comes after %u us, not %d (PSP: %d)",
                     k_near[g_near_row][i].due, g_near_gap[i], want, psp);
            expect((int)g_near_gap[i] == want && abs(want - psp) <= 15, msg);
        }
        lt_close();
    }

    /* The edges, and two timers of which only one waits for the pause: the interrupt is one, so the clock has
     * one time to wake for, and at that time something is due. */
    static const struct { uint32_t alarm, vtimer, next; } edges[] = {
        {204u, 900u, 210u}, {205u, 900u, 205u}, {209u, 900u, 209u}, {900u, 204u, 210u}, {900u, 205u, 205u},
        {204u, 206u, 210u}, {206u, 204u, 210u},
    };
    for (size_t i = 0; i < sizeof edges / sizeof edges[0]; i++) {
        static const LtTimer one[LT_TIMERS] = {{'A', 1000, 0, 1, 0, 0}};
        sched_resume_interrupts(lt_open(one));
        g_lt[1].t = (LtTimer){'V', 0, 0, 1, 0, 0};
        g_lt[1].deadline = 1000u + edges[i].vtimer;
        g_lt[2].t = (LtTimer){'B', 0, 0, 1, 0, 0};
        sched_alarm_set(900u + edges[i].alarm, ALARM_HANDLER, 'B');
        set_host_us(1000u);
        vtime_refresh();
        scheduler_service_pending();
        s_tcb[mk(0x24fu, TH_WAIT_DELAY, 20)].wake = 90000u;
        const uint64_t wake = sched_classify_idle().soonest;
        set_host_us(wake - 1u);
        vtime_refresh();
        scheduler_service_pending();
        const unsigned before = g_lt[1].done + g_lt[2].done;
        set_host_us(wake);
        vtime_refresh();
        scheduler_service_pending();
        snprintf(msg, sizeof msg, "timers due %u and %u us after a call: the idle clock wakes at +%u, and there is work",
                 (unsigned)edges[i].alarm, (unsigned)edges[i].vtimer, (unsigned)edges[i].next);
        expect(wake == 1000u + edges[i].next && !before && g_lt[1].done + g_lt[2].done > 0u, msg);
        lt_close();
    }
}

/* Returns of 1, 20, 50, 80 and 99 us move an alarm's schedule by 100 us, 100 by 100 and 101 by 101: after
 * seven of them and one of 30000 the PSP's schedule stood 30700 us on, and 30707 for 101. */
static uint32_t g_raise_ret;
static void raise_body(CpuState *s) {
    lt_enter('A');
    g_lt_exit = lt_now();
    s->r[2] = ++g_alarm_calls < 8u ? g_raise_ret : 30000u;
}
static void test_an_alarm_return_below_100us_counts_as_100us(void) {
    static const uint32_t returns[7] = {1u, 20u, 50u, 80u, 99u, 100u, 101u};
    static const LtTimer none[LT_TIMERS] = {{0}};
    char msg[120];
    for (unsigned i = 0; i < 7u; i++) {
        sched_resume_interrupts(lt_open(none));
        g_test_body = raise_body;
        g_raise_ret = returns[i];
        const uint32_t uid = sched_alarm_set(4433u, ALARM_HANDLER, 1u);
        lt_thread_runs(7000u);
        uint32_t info[5] = {0};
        expect(!sched_alarm_info(uid, info) && !info[2] && g_alarm_calls == 8u, "eight calls, and the alarm stands");
        snprintf(msg, sizeof msg, "a return of %u us: the schedule is %u us on", (unsigned)returns[i],
                 (unsigned)(info[1] - 4533u));
        expect(info[1] == 4533u + 30000u + 7u * (returns[i] < 100u ? 100u : returns[i]), msg);
        expect(!strcmp(g_lt_log, "A|210 A|210 A|210 A|210 A|210 A|210 A|210 A"),
               "its calls come 210 us apart, not 100 (PSP: 209 to 212)");
        lt_close();
    }
}

/* A program that puts a timer into the list sets the timer interrupt again, never nearer than the pause. The
 * PSP: an alarm set 20 ms ahead 117 us after a late alarm's call moved its next one to 328 us after it
 * instead of 215. An alarm set for 10 us and a VTimer's handler began 269 and 259 us after the start of that call, with
 * a delay begun in between (PSP-WAIT-KINDS-001).
 * MUTANT: leave sched_timer_list_add() out of sched_alarm_set -- the first and the third part fail; move an
 *   interrupt that is up already -- the last. */
static void test_a_timer_set_by_a_thread_starts_the_pause_anew(void) {
    static const LtTimer late[LT_TIMERS] = {{'A', 4533, 500, 3, 0, 0}};
    static const LtTimer none[LT_TIMERS] = {{0}};
    for (unsigned vtimer = 0; vtimer < 2u; vtimer++) {
        const uint32_t token = lt_open(late);
        set_host_us(12000u);
        sched_resume_interrupts(token);
        lt_thread_runs(117u);
        if (vtimer) sched_timer_list_add();          /* what hle.c calls for a VTimer */
        else sched_alarm_set(20000u, ALARM_HANDLER, 'A');
        lt_thread_runs(1000u);
        expect(!strcmp(g_lt_log, "A|327 A|210 A"),
               "a timer set 117 us into the pause: the late alarm comes 210 us after that (PSP: 211), 327 after its last call");
        lt_close();
    }

    static const uint32_t asked[6] = {0u, 10u, 100u, 204u, 205u, 300u};
    static const uint32_t came[6] = {210u, 210u, 210u, 210u, 205u, 300u};
    for (unsigned i = 0; i < 6u; i++) {
        sched_resume_interrupts(lt_open(none));
        g_lt[0].t = (LtTimer){'A', 0, 0, 1, 0, 0};
        const uint32_t uid = sched_alarm_set(asked[i], ALARM_HANDLER, 'A');
        uint32_t info[5] = {0};
        expect(!sched_alarm_info(uid, info) && info[1] == 100u + asked[i], "the schedule is the one asked for");
        lt_thread_runs(came[i] - 1u);
        expect(!g_lt[0].done, "an alarm set for a near time does not come before the pause is over");
        lt_thread_runs(1u);
        expect(g_lt[0].done == 1u, "and comes as it ends, or at its own time from 205 us on");
        lt_close();
    }

    /* The thread comes late to its service point: the first alarm's interrupt is up already. */
    sched_resume_interrupts(lt_open(late));
    set_host_us(4540u);
    sched_alarm_set(20000u, ALARM_HANDLER, 'A');
    sr_yield(&g_cpu_store);
    expect(g_lt[0].done == 1u, "a timer set after another one's time does not hold that one's call back");
    /* The same in a masked window, as far as it is known: no row sets a timer in a window. */
    const uint32_t token = lt_open(late);
    set_host_us(12000u);
    sched_alarm_set(20000u, ALARM_HANDLER, 'A');
    sched_resume_interrupts(token);
    expect(g_lt[0].done == 1u, "nor does one set in the window that holds it back");
    lt_close();
}

/* A thread that the late alarm's first call readies runs before the interrupted one, the alarm's next call
 * interrupts it, and a second late alarm comes before it. The PSP: 1,800 of 1,800 repeats at 222 MHz for a
 * wakeup, a resume, a raised priority and a rotation. The rotation needs #6366 and is not here: without it a
 * handler's sceKernelRotateThreadReadyQueue leaves the interrupted thread at the front.
 * MUTANT: service the next late call at the resume -- "AWA" becomes "AA"; end the round before the second
 *   alarm -- "ABWA" becomes "AWB". */
enum { LW_MAIN = 0x093a0000u, LW_THREAD = 0x093a0100u, LW_OBJ = 0x5300b001u };
static unsigned g_lw_how;
static int g_lw_second;
static uint32_t g_lw_thread;
static char g_lw_log[16];
static void lw_put(char c) {
    const size_t n = strlen(g_lw_log);
    if (n + 1u < sizeof g_lw_log) g_lw_log[n] = c;
}
static void lw_count(CpuState *s, unsigned us) {
    while (us--) {
        g_test_host_ns += 1000ull;
        sr_yield(s);
    }
}
static void lw_body(CpuState *s) {
    if (s_cur < 0) {                       /* an alarm's handler */
        const char c = (char)s->r[4];
        lw_put(c);
        if (c == 'B') {
            g_test_host_ns += 300000ull;
            s->r[2] = 0u;
            return;
        }
        if (!strchr(g_lw_log, 'W')) {
            if (g_lw_how == 0u) sched_wake(LW_OBJ);
            else if (g_lw_how == 1u) (void)sched_resume_thread(g_lw_thread);
            else (void)sched_set_priority(g_lw_thread, 16);
        }
        g_test_host_ns += 30000ull;
        s->r[2] = 500u;
        return;
    }
    if (s_tcb[s_cur].entry == LW_THREAD) {
        if (g_lw_how == 0u) sched_block_on(LW_OBJ);
        lw_put('W');
        lw_count(s, 1000u);
        lw_put('w');
        return;
    }
    g_lw_thread = sched_create_thread(LW_THREAD, g_lw_how == 2u ? 40 : 16, 0);
    sched_start_thread(g_lw_thread, 0, 0);
    if (g_lw_how == 0u) sched_delay_current(100u);     /* it runs to its wait */
    if (g_lw_how == 1u) (void)sched_suspend_thread(g_lw_thread);
    vtime_refresh();
    const uint64_t from = s_vtime_us;
    const uint32_t token = sched_suspend_interrupts();
    sched_alarm_set(4533u, ALARM_HANDLER, 'A');
    if (g_lw_second) sched_alarm_set(5033u + 200u, ALARM_HANDLER, 'B');
    set_host_us(from + 12000u);
    sched_resume_interrupts(token);
    lw_put('m');
}
static void test_a_woken_thread_runs_between_two_late_calls(void) {
    static const char *const how[3] = {"wakes", "resumes", "raises"};
    char msg[160];
    for (g_lw_how = 0; g_lw_how < 3u; g_lw_how++)
        for (g_lw_second = 0; g_lw_second < 2; g_lw_second++) {
            reset_sched();
            begin_clock_fixture(1, 100u);
            disable_vblank_sources();
            memset(g_lw_log, 0, sizeof g_lw_log);
            g_test_body = lw_body;
            sched_run(LW_MAIN, 0u, 0u);
            s_host_ns_fn = NULL;
            const char *want = g_lw_second ? "ABWAAAAwm" : "AWAAAAwm";
            snprintf(msg, sizeof msg, "a thread that the late call %s%s: got %s, want %s", how[g_lw_how],
                     g_lw_second ? ", and a second late alarm" : "", g_lw_log, want);
            expect(!strcmp(g_lw_log, want), msg);
        }
}

/* What no row shows but must hold: every interrupt ends, also on a virtual clock that stands still while
 * handlers run, and the pause is the same one for everything that waits for it.
 * MUTANT: read the clock after a VBLANK handler only, not after a GE completion's -- "gA" becomes "g|1 A". */
static unsigned g_le_calls;
static void le_ge_service(void) {             /* a finish callback of 300 us that does not read the clock */
    lt_enter('g');
    g_ge_fake_deadline = SCHED_WAIT_FOREVER;
    g_test_host_ns += 300000ull;
    g_lt_exit = lt_now();
}
static void endless_body(CpuState *s) {
    const uint32_t kind = s->r[4];
    if (++g_le_calls > 1000u) { s->r[2] = 0u; return; }        /* a scheduler without an end fails, it does not hang */
    if (kind == 1u) sched_alarm_set(0u, ALARM_HANDLER, 1u);    /* one call, and a new alarm that is due now */
    s->r[2] = kind == 1u ? 0u : 1u;
}
static uint32_t g_reuse_uid;
static void reuse_body(CpuState *s) {
    alarm_body(s);
    s->r[2] = 0u;
    if (g_alarm_seen_common != 'a') return;
    (void)sched_alarm_cancel(g_reuse_uid);
    sched_alarm_set(0u, ALARM_HANDLER, 'c');
    s->r[2] = 700u;
}
static void test_late_timers_end_their_interrupt(void) {
    /* Two one-call alarms, each of which sets a new one for now. */
    alarm_fixture();
    g_test_body = endless_body;
    g_le_calls = 0u;
    s_cur = mk(0x24eu, TH_RUNNING, 20);
    sched_alarm_set(1000u, ALARM_HANDLER, 1u);
    sched_alarm_set(1000u, ALARM_HANDLER, 1u);
    s_vtime_us = 1000u;
    scheduler_service_pending();
    expect(g_le_calls == 2u, "an alarm that a handler sets for now waits for the next interrupt");
    s_vtime_us = 1209u;
    scheduler_service_pending();
    expect(g_le_calls == 2u, "which comes no sooner than the pause allows");
    s_vtime_us = 1210u;
    scheduler_service_pending();
    expect(g_le_calls == 4u, "and then calls both");

    /* Alarms that always return 1 us, far behind: alone one call per interrupt, two take turns up to now. */
    for (unsigned two = 0; two < 2u; two++) {
        alarm_fixture();
        g_test_body = endless_body;
        g_le_calls = 0u;
        s_cur = mk(0x24eu, TH_RUNNING, 20);
        sched_alarm_set(1000u, ALARM_HANDLER, 2u);
        if (two) sched_alarm_set(1050u, ALARM_HANDLER, 2u);
        s_vtime_us = 2049u;
        scheduler_service_pending();
        expect(g_le_calls == (two ? 21u : 1u), "a timer that always returns 1 us lets the interrupt end");
        scheduler_service_pending();
        expect(g_le_calls == (two ? 21u : 1u) && sched_timer_next_interrupt() == 2259u,
               "and the thread gets its 210 us");
    }

    /* A slot used again inside one interrupt: 'a' cancels itself and sets 'c' for now, which gets the slot and
     * is neither called in this interrupt nor given the period that 'a' returns. */
    alarm_fixture();
    g_test_body = reuse_body;
    s_cur = mk(0x24eu, TH_RUNNING, 20);
    g_reuse_uid = sched_alarm_set(500u, ALARM_HANDLER, 'a');
    sched_alarm_set(600u, ALARM_HANDLER, 'b');
    s_vtime_us = 1000u;
    scheduler_service_pending();
    expect(g_alarm_calls == 2u && g_alarm_order[0] == 'a' && g_alarm_order[1] == 'b' &&
               s_alarms[0].common == 'c' && s_alarms[0].schedule == 1000u,
           "a slot used again holds only the new alarm");
    s_vtime_us = 1210u;
    scheduler_service_pending();
    expect(g_alarm_calls == 3u && g_alarm_order[2] == 'c' && !s_alarm_live, "which the next interrupt calls");

    /* A GE completion is no timer: it comes at its time inside the pause and does not start the pause anew. */
    static const LtTimer late[LT_TIMERS] = {{'A', 4533, 500, 2, 0, 0}};
    const uint32_t token = lt_open(late);
    g_ge_fake_deadline = SCHED_WAIT_FOREVER;
    g_ge_fake_calls = 0u;
    sched_set_ge_timing_hooks(ge_fake_next_deadline, ge_fake_service_due);
    set_host_us(12000u);
    sched_resume_interrupts(token);
    g_ge_fake_deadline = 12100u;
    lt_thread_runs(100u);
    expect(g_ge_fake_calls == 1u && g_ge_fake_seen_time == 12100u, "a GE completion does not wait for the timers' pause");
    lt_thread_runs(500u);
    expect(!strcmp(g_lt_log, "A|215 A"), "nor does it move the late alarm");

    /* One that outlasts the pause is followed by the late alarm before the thread, like a VBLANK handler (the
     * runtime's choice: no row has one). */
    lt_close();
    const uint32_t long_one = lt_open(late);
    g_ge_fake_deadline = SCHED_WAIT_FOREVER;
    sched_set_ge_timing_hooks(ge_fake_next_deadline, le_ge_service);
    set_host_us(12000u);
    sched_resume_interrupts(long_one);
    g_ge_fake_deadline = 12050u;
    lt_thread_runs(1000u);
    expect(!strcmp(g_lt_log, "A|50 gA"), "a GE completion that outlasts the pause: the late alarm, then the thread");
    sched_set_ge_timing_hooks(NULL, NULL);

    /* A VBLANK inside the pause: one handler shorter than the rest of the pause leaves it standing. */
    lt_close();
    const uint32_t again = lt_open(late);
    g_test_vblank_handler = 0x00001234u;
    s_vbl_next_us = 11000u;
    set_host_us(12000u);
    sched_resume_interrupts(again);
    lt_put_vblanks();
    s_vbl_next_us = SCHED_WAIT_FOREVER;
    lt_thread_runs(1000u);
    expect(!strcmp(g_lt_log, "Av|215 A"), "a short VBLANK handler: the thread runs, and the pause counts from the alarm's return");
    lt_close();
}

/* A clock that has run to its end: a time past it means never. The handler stops after three calls so
 * that a scheduler without that rule fails here and does not hang. */
static void clock_end_body(CpuState *s) {
    g_alarm_calls++;
    s->r[2] = g_alarm_calls < 3u ? g_alarm_ret : 0u;
}
static void test_no_timer_is_due_past_the_end_of_the_clock(void) {
    static const struct { uint32_t period; uint64_t schedule; } cases[2] = {
        {500u, UINT64_MAX - 400u},    /* late again, and the pause reaches past the end */
        {2000u, UINT64_MAX},          /* the schedule itself does */
    };
    for (unsigned i = 0; i < 2u; i++) {
        alarm_fixture();
        g_test_body = clock_end_body;
        s_cur = mk(0x24cu + i, TH_RUNNING, 20);
        s_vbl_next_us = SCHED_WAIT_FOREVER;
        s_vtime_us = UINT64_MAX - 1000u;
        const uint32_t uid = sched_alarm_set(100u, ALARM_HANDLER, 1u);
        g_alarm_ret = cases[i].period;
        s_vtime_us = UINT64_MAX - 100u;
        scheduler_service_pending();
        uint32_t info[5];
        expect(g_alarm_calls == 1u && !sched_alarm_info(uid, info) &&
                   info[1] == (uint32_t)cases[i].schedule && info[2] == (uint32_t)(cases[i].schedule >> 32),
               "one call near the end of the clock, and its schedule stays below the end or at it");
        s_vtime_us = UINT64_MAX;
        scheduler_service_pending();
        const uint32_t token = sched_suspend_interrupts();
        s_vblank_masked_pending = 1;
        sched_resume_interrupts(token);
        expect(g_alarm_calls == 1u && sched_alarm_cancel(uid) == 0u,
               "the alarm stays armed and is not called again, at a resume neither");
    }
}

/* Turbo idle jump to a VTimer deadline: the jump reaches it and the handler, which releases the
 * only waiter, runs from the service step; the run does not end as a deadlock. The deadline lies
 * beyond the next VBLANK, so the idle wait steps a display period first and the jump in sched_run
 * is what reaches it.
 * MUTANT: drop scheduler_timer_due() from the service guard after the turbo jump in sched_run --
 * the run stops with 'no runnable threads left after time jump' and the waiter never resumes. */
enum { VTJ_ENTRY = 0x09360000u, VTJ_OBJ = 0x5300a001u };
static uint64_t g_vtj_deadline = SCHED_WAIT_FOREVER;
static unsigned g_vtj_calls;
static int g_vtj_resumed;
static uint64_t vtj_next_deadline(void) { return g_vtj_deadline; }
static unsigned vtj_list_due(SrSchedVtimerDue *out, unsigned max) {
    if (!max || g_vtj_deadline > s_vtime_us) return 0u;
    out[0] = (SrSchedVtimerDue){ .deadline = g_vtj_deadline, .uid = 1u };
    return 1u;
}
static void vtj_service_one(uint32_t uid) {
    (void)uid;
    g_vtj_calls++;
    g_vtj_deadline = SCHED_WAIT_FOREVER;
    sched_wake(VTJ_OBJ);
}
static void vtimer_jump_body(CpuState *s) {
    (void)s;
    g_vtj_deadline = s_vtime_us + 50000u;   /* three display periods ahead */
    sched_block_on(VTJ_OBJ);
    g_vtj_resumed = 1;
}

static void test_turbo_jump_services_a_vtimer_deadline(void) {
    reset_sched();
    begin_clock_fixture(0, 0u);   /* turbo, with the VBLANK source live */
    g_vtj_deadline = SCHED_WAIT_FOREVER;
    g_vtj_calls = 0;
    g_vtj_resumed = 0;
    sched_set_vtimer_hooks(vtj_next_deadline, vtj_list_due, vtj_service_one);
    g_test_body = vtimer_jump_body;
    sched_run(VTJ_ENTRY, 0u, 0u);
    sched_set_vtimer_hooks(NULL, NULL, NULL);
    s_host_ns_fn = NULL;
    expect(g_vtj_calls == 1u, "turbo jump: the VTimer handler runs at its deadline");
    expect(g_vtj_resumed, "turbo jump: the waiter it released resumes instead of a deadlock stop");
}

/* The virtual clock's idle jump can land on a timer whose handler readies nobody (#4083): a VTimer
 * that ticks every 3 ms while one thread is in a 19,005 us delay, one waits for that thread's end,
 * one sleeps with callbacks and one waits for a VBLANK with callbacks. The delay and the VBLANK are
 * still ahead, so the scheduler goes round again and both waits end at their own time.
 * MUTANT: end the run when the pick after the jump finds nobody -- the second tick ends it, with
 * the delay unfinished and no VBLANK seen by its waiter. */
enum { TJ_ROOT = 0x09380000u, TJ_DELAY = 0x09380100u, TJ_SLEEP = 0x09380200u,
       TJ_VBLANK = 0x09380300u, TJ_TICK_US = 3000u, TJ_DELAY_US = 19005u };
static uint32_t g_tj_delay_uid;
static uint64_t g_tj_from, g_tj_delay_end;
static unsigned g_tj_vblanks;
static int g_tj_joined;
static void tj_tick(uint32_t uid) {
    (void)uid;
    g_vtj_calls++;
    g_vtj_deadline += TJ_TICK_US;
}
static void time_jump_body(CpuState *s) {
    (void)s;
    switch (s_tcb[s_cur].entry) {
    case TJ_DELAY:
        g_tj_from = s_vtime_us;
        sched_delay_current(TJ_DELAY_US);
        g_tj_delay_end = s_vtime_us;
        return;
    case TJ_SLEEP:
        (void)sched_thread_sleep_cb();
        return;
    case TJ_VBLANK:
        while (!g_tj_joined && sched_wait_vblank_cb(1) == 0) g_tj_vblanks++;
        return;
    default:
        break;
    }
    static const uint32_t entries[] = { TJ_DELAY, TJ_SLEEP, TJ_VBLANK };
    for (int i = 0; i < 3; i++) {
        const uint32_t uid = sched_create_thread(entries[i], 30, 0);
        if (i == 0) g_tj_delay_uid = uid;
        sched_start_thread(uid, 0, 0);
    }
    g_vtj_deadline = s_vtime_us + TJ_TICK_US;
    sched_block_on(g_tj_delay_uid);
    g_tj_joined = 1;
}
static int time_jump_stop(void) { return g_tj_joined; }

static void test_time_jump_to_a_tick_that_wakes_nobody_goes_on(void) {
    const int saved_det = s_det_clock;
    for (int det = 0; det <= 1; det++) {
        reset_sched();
        begin_clock_fixture(0, 0u);
        s_det_clock = det;
        g_vtj_calls = g_tj_vblanks = 0;
        g_tj_joined = 0;
        g_tj_delay_end = 0;
        g_vtj_deadline = SCHED_WAIT_FOREVER;
        sched_set_vtimer_hooks(vtj_next_deadline, vtj_list_due, tj_tick);
        g_test_body = time_jump_body;
        sr_sched_stop_requested = time_jump_stop;
        const int rc = sched_run(TJ_ROOT, 0u, 0u);
        sr_sched_stop_requested = NULL;
        sched_set_vtimer_hooks(NULL, NULL, NULL);
        s_host_ns_fn = NULL;
        expect(rc == 0 && g_tj_joined && g_tj_delay_end >= g_tj_from + TJ_DELAY_US,
               det ? "deterministic jump: a tick that wakes nobody does not end the run before a delay"
                   : "turbo jump: a tick that wakes nobody does not end the run before a delay");
        expect(g_vtj_calls >= 5u && g_tj_vblanks >= 1u,
               det ? "deterministic jump: the ticks go on and the VBLANK reaches its waiter"
                   : "turbo jump: the ticks go on and the VBLANK reaches its waiter");
    }
    s_det_clock = saved_det;
}

/* sr_yield's turbo jump for a lone runner stops at a GE completion as it does at an alarm, a
 * VTimer or a transfer: with a sleeper 100 ms out and a list finishing 15 ms out, guest time goes
 * to the completion, not past it.
 * MUTANT: leave the GE deadline out of the jump in sr_yield -- the completion is delivered at the
 *   sleeper's deadline, about 85 ms late. */
enum { GJ_ROOT = 0x09370000u, GJ_SLEEPER = 0x09370100u, GJ_GE_AHEAD_US = 15000u };
static int g_gj_done;
static uint64_t g_gj_from;
static void ge_yield_jump_body(CpuState *s) {
    if (s_tcb[s_cur].entry == GJ_SLEEPER) {
        while (!g_gj_done) sched_delay_current(100000u);
        return;
    }
    uint32_t sleeper = sched_create_thread(GJ_SLEEPER, 20, 0);
    sched_start_thread(sleeper, 0, 0);
    sr_yield(s);                                /* the stronger sleeper runs and parks */
    g_gj_from = s_vtime_us;
    g_ge_fake_deadline = s_vtime_us + GJ_GE_AHEAD_US;
    sr_yield(s);                                /* alone: the turbo jump */
    g_gj_done = 1;
}
static int ge_yield_jump_stop(void) { return g_gj_done; }

static void test_turbo_yield_jump_stops_at_a_ge_completion(void) {
    ge_timing_fixture();                        /* turbo, VBLANK sources off */
    g_gj_done = 0;
    g_gj_from = 0;
    g_test_body = ge_yield_jump_body;
    sr_sched_stop_requested = ge_yield_jump_stop;
    sched_run(GJ_ROOT, 0u, 0u);
    sr_sched_stop_requested = NULL;
    sched_set_ge_timing_hooks(NULL, NULL);
    s_host_ns_fn = NULL;
    expect(g_ge_fake_calls == 1u && g_ge_fake_seen_time == g_gj_from + GJ_GE_AHEAD_US,
           "turbo jump: a lone runner's yield takes guest time to the GE completion, not past it");
}

static void test_alarm_table_capacity_and_reset(void) {
    alarm_fixture();
    uint32_t uids[SCHED_ALARM_MAX];
    for (unsigned i = 0; i < SCHED_ALARM_MAX; i++) {
        uids[i] = sched_alarm_set(1000u + i, ALARM_HANDLER, i);
        expect(uids[i] != 0u && uids[i] < 0x80000000u, "alarm slot allocates");
    }
    expect(sched_alarm_set(1u, ALARM_HANDLER, 0u) == SCHED_ERROR_ALARM_NO_MEMORY,
           "a full table answers the out-of-resources code");
    expect(sched_alarm_cancel(uids[10]) == 0u, "free one slot");
    expect(sched_alarm_set(1u, ALARM_HANDLER, 0u) != SCHED_ERROR_ALARM_NO_MEMORY,
           "a released slot is reusable");
    sched_alarm_reset();
    expect(sched_alarm_cancel(uids[0]) == SCHED_ERROR_UNKNOWN_ALMID &&
           sched_alarm_next_deadline() == SCHED_WAIT_FOREVER,
           "reset drops every alarm");
}

/* ---- ll/sc link state across scheduler events ----------------------------------------
 *
 * The guest-side statements below are the shapes tools/codegen.py emits for
 * `ll rt, 0(base)` and `sc rt, 0(base)` (pinned there by
 * tools/test_codegen_madd_msub.py and run as real generated code against the
 * interpreter by cpu-lle-selftest). What is under test here is the runtime: which
 * scheduler events end an ll..sc window and which must not.
 *
 * Failing-before evidence: on the base tree there is no llbit, and with the field but
 * without the switch-in clear in sched_load_thread_context(), thread A's stale sc in
 * test_llsc_context_switch_breaks_the_window succeeds and the lock word ends at 1
 * (thread B's update is lost) instead of 101. */

#define LLSC_LOCK 0x08900000u

static void guest_ll(CpuState *s, unsigned rt, uint32_t ea) {
    s->r[rt] = MEM_R32(ea);
    s->llbit = 1u;
}

static uint32_t guest_sc(CpuState *s, unsigned rt, uint32_t ea) {
    uint32_t sc = s->llbit != 0u ? 1u : 0u;
    if (sc) MEM_W32(ea, s->r[rt]);
    s->r[rt] = sc;
    return sc;
}

static uint32_t g_llsc_a_uid, g_llsc_b_uid;
static int g_llsc_yield_in_window;   /* attempt number whose window contains a yield */
static unsigned g_llsc_a_attempts;
static uint32_t g_llsc_a_results[8];

/* Thread A: an atomic increment as a retry loop, `L: ll; addiu 1; sc; beqz L`. */
static void llsc_thread_a(CpuState *s) {
    for (;;) {
        unsigned attempt = ++g_llsc_a_attempts;
        guest_ll(s, 8u, LLSC_LOCK);
        s->r[8] += 1u;
        if ((int)attempt == g_llsc_yield_in_window)
            sr_yield(s);                     /* the timeslice expires inside the window */
        uint32_t ok = guest_sc(s, 8u, LLSC_LOCK);
        if (attempt <= 8u) g_llsc_a_results[attempt - 1u] = ok;
        if (ok || attempt >= 8u) return;     /* 8 is a test bound, never reached */
    }
}

/* Thread B: one uncontended atomic add of 100. */
static void llsc_thread_b(CpuState *s) {
    guest_ll(s, 9u, LLSC_LOCK);
    s->r[9] += 100u;
    (void)guest_sc(s, 9u, LLSC_LOCK);
}

static void llsc_body(CpuState *s) {
    if (sched_current_uid() == g_llsc_a_uid) llsc_thread_a(s);
    else if (sched_current_uid() == g_llsc_b_uid) llsc_thread_b(s);
}

static void llsc_reset(void) {
    reset_sched();
    disable_vblank_sources();   /* isolate the switch: no interrupt may clear the link */
    g_llsc_a_attempts = 0;
    memset(g_llsc_a_results, 0, sizeof(g_llsc_a_results));
    MEM_W32(LLSC_LOCK, 0u);
    g_test_body = llsc_body;
}

/* A context switch between ll and sc makes the sc fail, the loser's stale value never
 * reaches memory, and the retry completes on its next pass. */
static void test_llsc_context_switch_breaks_the_window(void) {
    llsc_reset();
    g_llsc_yield_in_window = 1;
    g_llsc_a_uid = sched_create_thread(0x4000u, 32, 0);
    g_llsc_b_uid = sched_create_thread(0x4100u, 32, 0);
    int ia = index_of_uid(g_llsc_a_uid), ib = index_of_uid(g_llsc_b_uid);
    sched_start_thread(g_llsc_a_uid, 0, 0);
    sched_start_thread(g_llsc_b_uid, 0, 0);

    run_one_slice(ia);                       /* A: ll, then yields inside its window */
    expect(s_tcb[ia].state == TH_READY && g_llsc_a_attempts == 1u,
           "thread A was switched out between its ll and sc");
    expect(s_tcb[ia].saved.llbit == 1u,
           "the switched-out thread's saved context still holds its own link");
    run_one_slice(ib);                       /* B: a complete ll/sc while A is parked */
    expect(MEM_R32(LLSC_LOCK) == 100u, "the other thread's ll/sc committed");
    run_one_slice(ia);                       /* A resumes after the yield, at its sc */
    expect(g_llsc_a_results[0] == 0u,
           "an sc after a context switch inside the ll..sc window fails");
    expect(g_llsc_a_attempts == 2u && g_llsc_a_results[1] == 1u,
           "the retry loop completes on its next pass (forward progress)");
    expect(MEM_R32(LLSC_LOCK) == 101u,
           "no update is lost: both increments land (101), not A's stale 1");
}

/* Not clearing too often: a yield that switches nothing and delivers nothing is not an
 * exception on the PSP, so the window survives it and the first sc succeeds. */
static void test_llsc_yield_without_switch_keeps_the_window(void) {
    llsc_reset();
    g_llsc_yield_in_window = 1;
    g_llsc_a_uid = sched_create_thread(0x4000u, 32, 0);
    g_llsc_b_uid = 0xFFFFFFFFu;
    int ia = index_of_uid(g_llsc_a_uid);
    sched_start_thread(g_llsc_a_uid, 0, 0);
    run_one_slice(ia);
    expect(g_llsc_a_attempts == 1u && g_llsc_a_results[0] == 1u,
           "a yield with no other runnable thread and no interrupt leaves the link set");
    expect(MEM_R32(LLSC_LOCK) == 1u, "the uncontended increment committed once");
}

/* Interrupt delivery between ll and sc ends the window even without a thread switch:
 * the handler runs on the interrupted register file and returns as from an exception. */
static void test_llsc_interrupt_breaks_the_window(void) {
    reset_sched();
    s_pace_on = 0;
    s_vbl_next_us = UINT64_MAX;
    int running = mk(0x240u, TH_RUNNING, 20);
    s_cur = running;
    g_test_vblank_handler = 0x00001234u;
    MEM_W32(LLSC_LOCK, 7u);

    guest_ll(&g_cpu_store, 8u, LLSC_LOCK);
    sched_raise_interrupt(SCHED_INTR_VBLANK);
    sched_resume_interrupts(1u);             /* eligible: the handler runs here */
    expect(g_test_handler_calls == 1u, "the VBLANK handler ran inside the window");
    expect(g_cpu_store.llbit == 0u, "interrupt return clears the interrupted link");
    g_cpu_store.r[8] = 99u;
    expect(guest_sc(&g_cpu_store, 8u, LLSC_LOCK) == 0u && MEM_R32(LLSC_LOCK) == 7u,
           "the sc after an interrupt fails and stores nothing");
}

/* The alarm handler is the other interrupt episode sched.c delivers itself. */
static void test_llsc_alarm_breaks_the_window(void) {
    reset_sched();
    disable_vblank_sources();
    int running = mk(0x241u, TH_RUNNING, 20);
    s_cur = running;
    guest_ll(&g_cpu_store, 8u, LLSC_LOCK);
    int slot = 0;
    memset(&s_alarms[slot], 0, sizeof(s_alarms[slot]));
    s_alarms[slot].uid = 0x77u;
    s_alarms[slot].handler = 0x00005678u;
    s_alarms[slot].deadline = s_vtime_us;
    s_alarm_live++;
    scheduler_alarm_deliver(slot);
    expect(g_cpu_store.llbit == 0u, "an alarm handler's return clears the interrupted link");
    sched_alarm_reset();
}

/* A callback run as a nested call on the thread returns like an exception return. */
static unsigned g_llsc_cb_calls;
static void llsc_cb_dispatch(CpuState *s, uint32_t entry) {
    (void)entry;
    g_llsc_cb_calls++;
    s->r[2] = 0u;
}

static void test_llsc_callback_breaks_the_window(void) {
    CpuState cpu;
    memset(&cpu, 0, sizeof(cpu));
    cpu.llbit = 1u;
    g_llsc_cb_calls = 0;
    (void)sr_callback_dispatch_one(&cpu, 0x08900100u, 1, 0u, 0u, llsc_cb_dispatch);
    expect(g_llsc_cb_calls == 1u, "the callback ran");
    expect(cpu.llbit == 0u, "callback return clears the interrupted link");
}

static void test_pause_s1_frozen_system_time(void) {
    pause_test_reset(1, 1000u);
    s_clock_epoch_ns = 0u; /* zero is a valid pace_setup origin, not an uninitialized anchor */
    s_vbl_next_ns = 0u;
    s_vbl_latch_ns = 0u;
    s_vbl_next_us = UINT64_MAX;
    s_vtime_us = 1000u;
    g_pause_test_frame_advance_ns = 10000000000ull;
    expect(sched_pause_request(SR_PAUSE_SRC_SCRIPT) == SR_PAUSE_ACCEPTED,
           "S1 accepts the scripted test pause");
    expect(sched_pause_run() == SR_PAUSE_EXIT_RESUME, "S1 script resumes normally");
    expect(s_vtime_us == 1000u && host_us() == 1000u,
           "S1 guest system time and a zero-origin host_us are bit-identical on resume");
    g_test_host_ns += 1000000u;
    sr_yield(&g_cpu_store);
    expect(s_vtime_us == 2000u, "S1 the next paced sample advances only outside-pause time");
}

static void test_pause_s2_frozen_vblank_without_catchup(void) {
    pause_test_reset(1, 2000u);
    s_clock_epoch_ns = 1000000u;
    s_vbl_next_ns = 18000000u;
    s_vbl_latch_ns = 2000000u;
    s_vtime_us = 1000u;
    s_vbl_next_us = s_vtime_us + 16683u;
    s_vbl_event_period_rem = 0;
    s_vblank_q_us = 0x7fffffff;
    int waiter = mk(0x1172u, TH_WAIT_OBJ, 20);
    s_tcb[waiter].wait_obj = VBLANK_WAIT_OBJ;
    s_tcb[waiter].wake = SCHED_WAIT_FOREVER;
    g_pause_test_frame_advance_ns = 10000000000ull;
    expect(sched_pause_request(SR_PAUSE_SRC_SCRIPT) == SR_PAUSE_ACCEPTED,
           "S2 test request is accepted");
    (void)sched_pause_run();
    expect(g_test_vblank_delivered == 0 && s_vbl_count == 0 && g_test_vcount == 0,
           "S2 no VBLANK delivery or VCOUNT change occurs during the pause");
    expect(s_pending_vblanks == 0 && s_tcb[waiter].state == TH_WAIT_OBJ,
           "S2 no VBLANK episode or waiter wake is created during the pause");
    g_test_host_ns += 16683333u;
    scheduler_progress_time();
    scheduler_service_pending();
    expect(g_test_vblank_delivered == 1 && s_vbl_count == 1 && g_test_vcount == 1,
           "S2 one post-resume display period produces exactly one serviced edge");
    expect(s_tcb[waiter].state == TH_READY,
           "S2 the original VBLANK waiter wakes on the first post-resume edge");
}

static void test_pause_s3_vblank_phase_kept(void) {
    pause_test_reset(1, 2000u);
    s_clock_epoch_ns = 1000000u;
    s_vbl_next_ns = 10000000u;
    s_vbl_latch_ns = 2000000u;
    s_vbl_next_us = UINT64_MAX;
    const uint64_t phase = s_vbl_next_ns - s_clock_epoch_ns;
    const uint64_t expected_sleep = s_vbl_next_ns - g_test_host_ns;
    g_pause_test_frame_advance_ns = 100000000u;
    expect(sched_pause_request(SR_PAUSE_SRC_SCRIPT) == SR_PAUSE_ACCEPTED,
           "S3 test request is accepted");
    (void)sched_pause_run();
    expect(s_vbl_next_ns - s_clock_epoch_ns == phase,
           "S3 s_vbl_next_ns minus s_clock_epoch_ns is unchanged");
    const uint64_t before = g_test_host_ns;
    vblank_pace();
    expect(g_test_host_ns - before == expected_sleep,
           "S3 the next idle vblank sleep lands on the same host phase");
}

static void test_pause_s4_turbo_quantum_is_shifted(void) {
    pause_test_reset(0, 2000u);
    s_clock_epoch_ns = 1000000u;
    s_vbl_next_ns = 18000000u;
    s_vbl_latch_ns = 2000000u;
    s_vbl_next_us = UINT64_MAX;
    s_vtime_us = 0;
    s_vblank_q_us = 16000;
    const unsigned delivered = g_test_vblank_delivered;
    g_pause_test_frame_advance_ns = 10000000000ull;
    expect(sched_pause_request(SR_PAUSE_SRC_SCRIPT) == SR_PAUSE_ACCEPTED,
           "S4 turbo pause request is accepted");
    (void)sched_pause_run();
    int running = mk(0x1174u, TH_RUNNING, 20);
    s_cur = running;
    sr_yield(&g_cpu_store);
    expect(s_vtime_us == 10000u,
           "S4 turbo advances only its deterministic scheduler quantum after resume");
    expect(g_test_vblank_delivered == delivered &&
           !(s_pending_interrupts & SCHED_INTR_VBLANK) && s_pending_vblanks == 0,
           "S4 shifting s_last_vblank_ns prevents an out-of-band VBLANK");
    s_cur = -1;
}

static void test_pause_s5_waits_and_alarms_keep_remaining_time(void) {
    pause_test_reset(1, 2000u);
    s_clock_epoch_ns = 1000000u;
    s_vbl_next_ns = 18000000u;
    s_vbl_latch_ns = 2000000u;
    s_vtime_us = 1000u;
    s_vbl_next_us = UINT64_MAX;
    s_vblank_q_us = 0x7fffffff;
    int sleeper = mk(0x1175u, TH_WAIT_DELAY, 20);
    s_tcb[sleeper].wake = s_vtime_us + 5000u;
    s_alarms[0].uid = 0x77u;
    s_alarms[0].handler = 0x6600u;
    s_alarms[0].deadline = s_vtime_us + 8000u;
    s_alarms[0].seq = 1u;
    s_alarm_live = 1;
    s_alarm_seq = 1u;
    g_test_body = pause_test_alarm_body;
    g_pause_test_frame_advance_ns = 10000000000ull;
    expect(sched_pause_request(SR_PAUSE_SRC_SCRIPT) == SR_PAUSE_ACCEPTED,
           "S5 test request is accepted");
    (void)sched_pause_run();
    expect(s_tcb[sleeper].state == TH_WAIT_DELAY && g_pause_test_alarm_calls == 0,
           "S5 neither the delay nor the alarm expires during the host stall");
    g_test_host_ns += 5000000u;
    vtime_refresh();
    sched_promote_expired_waits();
    scheduler_service_pending();
    expect(s_tcb[sleeper].state == TH_READY && g_pause_test_alarm_calls == 0,
           "S5 the sleeper wakes after exactly its five millisecond remainder");
    g_test_host_ns += 3000000u;
    vtime_refresh();
    scheduler_service_pending();
    expect(g_pause_test_alarm_calls == 1,
           "S5 the alarm handler runs once at its original eight millisecond remainder");
}

static void test_pause_s6_entry_and_exit_work_are_excluded(void) {
    pause_test_reset(1, 2000u);
    s_clock_epoch_ns = 1000000u;
    s_vbl_next_ns = 18000000u;
    s_vbl_latch_ns = 2000000u;
    s_vbl_next_us = UINT64_MAX;
    s_vtime_us = 1000u;
    g_pause_test_audio_enter_ns = 20000000u;
    g_pause_test_audio_leave_ns = 20000000u;
    expect(sched_pause_request(SR_PAUSE_SRC_SCRIPT) == SR_PAUSE_ACCEPTED,
           "S6 test request is accepted");
    (void)sched_pause_run();
    expect(s_vtime_us == 1000u && host_us() == 1000u,
           "S6 the 40 milliseconds spent in audio entry and exit work are excluded");
}

/* ---- a pump the window system held (#4335) ------------------------------------------------
 * The held-pump seam (gui_pump above) stands in for Windows' move/size loop: the scheduler's own
 * pump call, sched_pump_host_window, returns only after the hold. */
static void hold_test_reset(void) {
    g_test_pump_marker_after_ns = 0u;
    g_hold_test_audio_hold_fails = 0;
    g_hold_test_audio_release_fails = 0u;
    s_ff_speed = 1u;
    s_ff_host_anchor_ns = 0u;
    s_ff_pace_anchor_ns = 0u;
    g_test_pump_after_fn = NULL;
    pause_test_reset(1, 2000u);
    s_clock_epoch_ns = 1000000u;
    s_vbl_next_ns = 18000000u;
    s_vbl_latch_ns = 2000000u;
    s_vtime_us = 1000u;
    s_vbl_next_us = s_vtime_us + 16683u;
    s_vbl_event_period_rem = 0;
    s_vblank_q_us = 0x7fffffff;
    s_host_pump_depth = 0u;
    s_host_pump_audio_held = 0;
    s_host_block_count = 0u;
    s_host_pump_valid = 0;
    g_test_gui_on = 1;
    g_test_pump_block_ns = 0u;
    g_test_pump_block_held = 0;
    g_hold_test_audio_holds = g_hold_test_audio_releases = 0u;
    g_hold_test_audio_stopped_at = g_hold_test_audio_stopped_ns = 0u;
    g_hold_test_audio_stopped = 0;
}

static void hold_test_done(void) {
    s_ff_speed = 1u;
    s_ff_host_anchor_ns = 0u;
    s_ff_pace_anchor_ns = 0u;
    g_test_pump_after_fn = NULL;
    g_test_gui_on = 0;
    g_test_pump_block_ns = 0u;
    g_test_pump_block_held = 0;
    s_cur = -1;
}

static void test_hold_h1_time_display_waits_and_timers(void) {
    hold_test_reset();
    const uint64_t pauses0 = sched_pause_count();
    int waiter = mk(0x1181u, TH_WAIT_OBJ, 20);
    s_tcb[waiter].wait_obj = VBLANK_WAIT_OBJ;
    s_tcb[waiter].wake = SCHED_WAIT_FOREVER;
    int sleeper = mk(0x1182u, TH_WAIT_DELAY, 20);
    s_tcb[sleeper].wake = s_vtime_us + 5000u;
    s_alarms[0].uid = 0x78u;
    s_alarms[0].handler = 0x6600u;
    s_alarms[0].deadline = s_vtime_us + 8000u;
    s_alarms[0].seq = 1u;
    s_alarm_live = 1;
    s_alarm_seq = 1u;
    g_test_body = pause_test_alarm_body;
    g_test_pump_block_ns = 2000000000ull;
    g_test_pump_block_held = 1;
    sched_pump_host_window();
    vtime_refresh();
    sched_promote_expired_waits();
    scheduler_service_pending();
    expect(s_vtime_us == 1000u && host_us() == 1000u,
           "H1 guest time stands where it stood before a two-second hold of the pump");
    expect(g_test_vblank_delivered == 0 && s_vbl_count == 0 && g_test_vcount == 0 &&
               s_pending_vblanks == 0 && s_tcb[waiter].state == TH_WAIT_OBJ,
           "H1 no display period and no VBLANK episode is owed for the hold");
    expect(s_tcb[sleeper].state == TH_WAIT_DELAY && g_pause_test_alarm_calls == 0,
           "H1 neither a delay nor an alarm expires across the hold");
    expect(s_host_block_count == 1u, "H1 the hold is counted once");
    expect(sched_pause_count() == pauses0 + 1u,
           "H1 the hold counts as a pause for what plans around pauses (Ace pad=late)");
    g_test_host_ns += 5000000u;
    vtime_refresh();
    sched_promote_expired_waits();
    scheduler_service_pending();
    expect(s_tcb[sleeper].state == TH_READY && g_pause_test_alarm_calls == 0,
           "H1 the sleeper wakes after exactly its five millisecond remainder");
    g_test_host_ns += 3000000u;
    vtime_refresh();
    scheduler_service_pending();
    expect(g_pause_test_alarm_calls == 1,
           "H1 the alarm runs once at its original eight millisecond remainder");
    g_test_host_ns += 8700000u;
    scheduler_progress_time();
    scheduler_service_pending();
    expect(g_test_vblank_delivered == 1 && s_vbl_count == 1 && g_test_vcount == 1 &&
               s_tcb[waiter].state == TH_READY,
           "H1 the first display period after the hold gives exactly one edge and wakes its waiter");
    sched_alarm_reset();
    hold_test_done();
}

static void test_hold_h2_audio_stops_with_the_guest(void) {
    hold_test_reset();
    const uint64_t host0 = g_test_host_ns;
    const uint64_t vtime0 = s_vtime_us;
    g_test_pump_block_ns = 2000000000ull;
    g_test_pump_block_held = 1;
    sched_host_pump_enter();   /* a present's pump around the scheduler's: measured once */
    sched_pump_host_window();
    sched_host_pump_leave();
    g_test_host_ns += 10000000u;
    vtime_refresh();
    expect(g_hold_test_audio_holds == 1u && g_hold_test_audio_releases == 1u &&
               !g_hold_test_audio_stopped,
           "H2 the audio device stops once inside the held pump and restarts once after it");
    const uint64_t played_us = (g_test_host_ns - host0 - g_hold_test_audio_stopped_ns) / 1000u;
    expect(g_hold_test_audio_stopped_ns == 2000000000ull && played_us == s_vtime_us - vtime0,
           "H2 the device stands still for the whole hold and plays exactly the guest time that "
           "passed: no drain and no drift");
    expect(s_host_block_count == 1u, "H2 a pump nested in another is measured once");
    hold_test_done();
}

static void test_hold_h3_repeated_holds_accumulate_nothing(void) {
    hold_test_reset();
    const uint64_t total0 = s_pause_total_ns;
    for (int i = 0; i < 5; i++) {
        g_test_pump_block_ns = 1000000000ull;
        g_test_pump_block_held = 1;
        sched_pump_host_window();
        g_test_host_ns += 1000000u;
        vtime_refresh();
        sched_promote_expired_waits();
        scheduler_service_pending();
    }
    expect(s_vtime_us == 6000u,
           "H3 five one-second holds leave only the five milliseconds played between them");
    expect(g_test_vblank_delivered == 0 && g_test_vcount == 0 && s_pending_vblanks == 0,
           "H3 no display period is owed for any of them");
    expect(s_host_block_count == 5u && s_pause_total_ns - total0 == 5000000000ull,
           "H3 each hold is counted and accounted as paused time once");
    hold_test_done();
}

static void test_hold_h4_ordinary_pump_is_ordinary_time(void) {
    hold_test_reset();
    g_test_pump_block_ns = 10000000u;   /* a slow pump, not a hold */
    sched_pump_host_window();
    vtime_refresh();
    expect(s_vtime_us == 11000u && s_host_block_count == 0u,
           "H4 a ten millisecond pump stays guest time, as before");
    /* A slow pump the window system did not report (a 60 ms driver stall, a fullscreen sync)
     * is guest time too, as on main: no pause, no audio stop. */
    const uint64_t total0 = s_pause_total_ns;
    const uint64_t pauses0 = sched_pause_count();
    g_test_pump_block_ns = 60000000u;
    s_host_pump_valid = 0;
    sched_pump_host_window();
    vtime_refresh();
    expect(s_vtime_us == 71000u && s_host_block_count == 0u && s_pause_total_ns == total0 &&
               sched_pause_count() == pauses0 && g_hold_test_audio_holds == 0u,
           "H4 a 60 ms pump with no reported hold stays guest time and stops no audio");
    /* A reported hold shorter than that is a pause, and the audio stands still for exactly the
     * interval the guest does. */
    const uint64_t host0 = g_test_host_ns;
    g_test_pump_block_ns = 10000000u;
    g_test_pump_block_held = 1;
    s_host_pump_valid = 0;
    sched_pump_host_window();
    vtime_refresh();
    expect(s_vtime_us == 71000u && s_host_block_count == 1u &&
               s_pause_total_ns - total0 == 10000000u && sched_pause_count() == pauses0 + 1u,
           "H4 a reported 10 ms hold is a pause counted once, however short");
    expect(g_hold_test_audio_holds == 1u && g_hold_test_audio_releases == 1u &&
               g_hold_test_audio_stopped_ns == g_test_host_ns - host0,
           "H4 the audio stands still for exactly the interval taken out of guest time");
    hold_test_done();
}

/* Auto-load fast forward ends on input read as the held pump returns (sync_sdl_input inside
 * gui_pump), before the scheduler's own leave: the hold ran on the paced clock at the old speed
 * and is taken out at that speed. */
static void hold_test_end_fast_forward(void) { pace_set_speed(1u); }

static void test_hold_h9_speed_change_as_the_hold_ends(void) {
    hold_test_reset();
    s_vbl_next_us = s_vtime_us + 16683u;
    int sleeper = mk(0x1189u, TH_WAIT_DELAY, 20);
    s_tcb[sleeper].wake = s_vtime_us + 5000u;
    pace_set_speed(4u);
    g_test_pump_block_ns = 3000000000ull;
    g_test_pump_block_held = 1;
    g_test_pump_after_fn = hold_test_end_fast_forward;
    sched_pump_host_window();
    g_test_pump_after_fn = NULL;
    vtime_refresh();
    sched_promote_expired_waits();
    scheduler_service_pending();
    expect(s_ff_speed == 1u, "H9 the input as the hold ended turned fast forward off");
    expect(s_vtime_us == 1000u && host_us() == 1000u,
           "H9 a three-second hold at speed 4 leaves guest time where it stood");
    expect(g_test_vblank_delivered == 0 && g_test_vcount == 0 && s_tcb[sleeper].state == TH_WAIT_DELAY,
           "H9 no display period and no deadline comes due for the hold");
    hold_test_done();
}

static void test_hold_h5_inflight_save_completes_once(void) {
    hold_test_reset();
    s_vbl_next_us = UINT64_MAX;
    /* A synthetic save in flight: its writer sleeps the 30 ms of guest time the write has left. */
    int saver = mk(0x1185u, TH_WAIT_DELAY, 20);
    s_tcb[saver].wake = s_vtime_us + 30000u;
    g_test_pump_block_ns = 2000000000ull;
    g_test_pump_block_held = 1;
    sched_pump_host_window();
    vtime_refresh();
    sched_promote_expired_waits();
    expect(s_tcb[saver].state == TH_WAIT_DELAY, "H5 the in-flight save does not complete inside the hold");
    g_test_host_ns += 29000000u;
    vtime_refresh();
    sched_promote_expired_waits();
    expect(s_tcb[saver].state == TH_WAIT_DELAY, "H5 nor before its own remaining time");
    g_test_host_ns += 1000000u;
    vtime_refresh();
    sched_promote_expired_waits();
    expect(s_tcb[saver].state == TH_READY, "H5 it completes at its remaining 30 ms");
    s_tcb[saver].state = TH_RUNNING;   /* it ran and finished; nothing wakes it a second time */
    g_test_host_ns += 20000000u;
    vtime_refresh();
    sched_promote_expired_waits();
    expect(s_tcb[saver].state == TH_RUNNING, "H5 the save completes exactly once");
    hold_test_done();
}

static void test_hold_h6_open_pause_is_not_counted_twice(void) {
    hold_test_reset();
    const uint64_t epoch0 = s_clock_epoch_ns;
    s_pause_active = 1;   /* the pause's own frame pumps; the pause accounts for its time */
    g_test_pump_block_ns = 1000000000ull;
    g_test_pump_block_held = 1;
    sched_pump_host_window();
    s_pause_active = 0;
    expect(s_clock_epoch_ns == epoch0 && s_host_block_count == 0u,
           "H6 a hold inside an open pause is the pause's time, not shifted twice");
    hold_test_done();
}

/* SDL's first report comes some milliseconds into the held pump (about 11 ms on Windows). The pump
 * was held from its entry, so the hold counts from there: a delay with 3 ms left when the pump is
 * entered is not due when the guest resumes. */
static void test_hold_h10_hold_counts_from_the_pump_entry(void) {
    hold_test_reset();
    s_vbl_next_us = UINT64_MAX;
    int sleeper = mk(0x118au, TH_WAIT_DELAY, 20);
    s_tcb[sleeper].wake = s_vtime_us + 3000u;
    const uint64_t total0 = s_pause_total_ns;
    g_test_pump_marker_after_ns = 11000000u;
    g_test_pump_block_ns = 2000000000ull;
    g_test_pump_block_held = 1;
    sched_pump_host_window();
    vtime_refresh();
    sched_promote_expired_waits();
    expect(s_vtime_us == 1000u && s_tcb[sleeper].state == TH_WAIT_DELAY,
           "H10 a delay with 3 ms left at the held pump's entry is not due at resume");
    expect(s_pause_total_ns - total0 == 2000000000ull,
           "H10 the whole held pump, from its entry, is paused time");
    g_test_host_ns += 3000000u;
    vtime_refresh();
    sched_promote_expired_waits();
    expect(s_tcb[sleeper].state == TH_READY, "H10 the delay comes due after its own 3 ms");
    hold_test_done();
}

/* The log's audio= says what the device did; a refused restart is tried once more at the next
 * pump, and a second refusal is the last try. */
static void test_hold_h11_audio_summary_and_restart(void) {
    hold_test_reset();
    g_hold_test_audio_hold_fails = 1;
    g_test_pump_block_ns = 1000000000ull;
    g_test_pump_block_held = 1;
    sched_pump_host_window();
    expect(!s_host_pump_audio_stopped && g_hold_test_audio_holds == 1u && g_hold_test_audio_releases == 0u,
           "H11 a stop SDL refused is reported as not stopped, and nothing is restarted");
    hold_test_done();

    hold_test_reset();
    g_hold_test_audio_release_fails = 1u;
    g_test_pump_block_ns = 1000000000ull;
    g_test_pump_block_held = 1;
    sched_pump_host_window();
    expect(s_host_pump_audio_stopped && g_hold_test_audio_releases == 1u && g_hold_test_audio_stopped &&
               s_host_audio_restart_owed,
           "H11 a refused restart leaves the device stopped and owes one more try");
    g_test_host_ns += 20000000u;
    sched_pump_host_window();   /* an ordinary pump: the second try */
    expect(g_hold_test_audio_releases == 2u && !g_hold_test_audio_stopped && !s_host_audio_restart_owed,
           "H11 the next pump restarts the device");
    hold_test_done();

    hold_test_reset();
    g_hold_test_audio_release_fails = 2u;
    g_test_pump_block_ns = 1000000000ull;
    g_test_pump_block_held = 1;
    sched_pump_host_window();
    g_test_host_ns += 20000000u;
    sched_pump_host_window();
    g_test_host_ns += 20000000u;
    sched_pump_host_window();
    expect(g_hold_test_audio_releases == 2u && !s_host_audio_restart_owed,
           "H11 a second refusal is the last try, reported, and not retried at every pump");
    hold_test_done();
}
/* The two SrPauseHost members are optional: an initializer that names neither leaves both NULL,
 * and a held pump with them NULL, or with no pause host at all, still pauses the guest. */
static void test_hold_h7_audio_members_are_optional(void) {
    static const SrPauseHost frame_only = { .frame = pause_test_frame };
    expect(s_pause_test_forbidden_time_host.audio_hold == NULL &&
               s_pause_test_forbidden_time_host.audio_release == NULL &&
               frame_only.audio_hold == NULL && frame_only.audio_release == NULL,
           "H7 an initializer that does not name the audio hold members leaves them NULL");
    const SrPauseHost *hosts[2] = { &frame_only, NULL };
    for (int i = 0; i < 2; i++) {
        hold_test_reset();
        sr_sched_pause_host = hosts[i];
        g_test_pump_block_ns = 2000000000ull;
        g_test_pump_block_held = 1;
        sched_pump_host_window();
        vtime_refresh();
        expect(s_vtime_us == 1000u && s_host_block_count == 1u && !s_host_pump_audio_held &&
                   g_hold_test_audio_holds == 0u && g_hold_test_audio_releases == 0u,
               i == 0 ? "H7 NULL audio members are skipped and the hold still pauses the guest"
                      : "H7 with no pause host the hold still pauses the guest");
        hold_test_done();
    }
    /* One audio hook without the other: neither runs, so the device is never left stopped. */
    static const SrPauseHost hold_only = { .frame = pause_test_frame, .audio_hold = hold_test_audio_hold };
    hold_test_reset();
    sr_sched_pause_host = &hold_only;
    g_test_pump_block_ns = 2000000000ull;
    g_test_pump_block_held = 1;
    sched_pump_host_window();
    vtime_refresh();
    expect(g_hold_test_audio_holds == 0u && !g_hold_test_audio_stopped && s_vtime_us == 1000u,
           "H7 audio_hold without audio_release is not called, and the hold still pauses the guest");
    hold_test_done();
    sr_sched_pause_host = &s_pause_test_host;
}

/* The pause overlay's own pump is held while the pause is open: the pause accounts for that time
 * once, and the hold adds nothing. */
static SrPauseFrame hold_test_held_pause_frame(void) {
    sched_host_pump_enter();
    sched_host_pump_held();
    g_test_host_ns += 1000000000ull;
    sched_host_pump_leave();
    return SR_PAUSE_FRAME_RESUME;
}

static void test_hold_h8_hold_inside_open_pause_counts_once(void) {
    static const SrPauseHost held_pause_host = {
        .frame = hold_test_held_pause_frame,
        .audio_hold = hold_test_audio_hold,
        .audio_release = hold_test_audio_release,
    };
    hold_test_reset();
    sr_sched_pause_host = &held_pause_host;
    const uint64_t epoch0 = s_clock_epoch_ns;
    const uint64_t total0 = s_pause_total_ns;
    const uint64_t count0 = s_pause_count;
    expect(sched_pause_request(SR_PAUSE_SRC_SCRIPT) == SR_PAUSE_ACCEPTED,
           "H8 the scripted pause is accepted");
    expect(sched_pause_run() == SR_PAUSE_EXIT_RESUME, "H8 the pause resumes");
    expect(s_pause_total_ns - total0 == 1000000000ull && s_clock_epoch_ns - epoch0 == 1000000000ull &&
               s_pause_count - count0 == 1u && s_host_block_count == 0u,
           "H8 a hold inside an open pause is counted once, as the pause's own time");
    expect(s_vtime_us == 1000u && host_us() == 1000u, "H8 guest time resumes where it stood");
    sr_sched_pause_host = &s_pause_test_host;
    hold_test_done();
}

static void pause_force_switch_body(CpuState *s) {
    s->r[16] = 0x11770016u;
    (void)sched_pause_request(SR_PAUSE_SRC_SCRIPT);
    sr_yield(s);
}

static void test_pause_s7_forces_lone_busy_thread_switch(void) {
    pause_test_reset(0, 2000u);
    disable_vblank_sources();
    g_test_body = pause_force_switch_body;
    int spinner = mk(0x1177u, TH_DORMANT, 20);
    sched_start_thread(s_tcb[spinner].uid, 0, 0);
    run_one_slice(spinner);
    expect(s_pause_requested && s_tcb[spinner].state == TH_READY,
           "S7 the pending pause forces the lone busy guest back to the scheduler");
    expect(s_tcb[spinner].saved.r[16] == 0x11770016u,
           "S7 the forced switch preserves the spinner register file");
    const int selected = pick_next();
    expect(selected == spinner, "S7 resume selection is the same lone spinner");
    sched_load_thread_context(&s_tcb[spinner]);
    expect(g_cpu_store.r[16] == 0x11770016u,
           "S7 the scheduler restores the preserved spinner register file");
    sched_destroy_thread_coro(&s_tcb[spinner]);
    s_tcb[spinner].coro = NULL;
}

/* #5661: an open pause calls sr_sched_pause_keep_alive on every turn, with the menu open and with the
 * app in the background, and a game that runs never does. */
static unsigned g_keep_alive_calls, g_keep_alive_away_turns;
static void keep_alive_count(void) {
    g_keep_alive_calls++;
    expect(sched_pause_active() && s_vtime_us == 1000u, "S21 the keep-alive runs only while the guest stands still");
}
static int keep_alive_backgrounded(void) { return g_keep_alive_away_turns != 0u; }
static void keep_alive_drain(void) {
    if (g_keep_alive_away_turns) g_keep_alive_away_turns--;
}

static void test_pause_s21_keep_alive_on_every_turn(void) {
    pause_test_reset(1, 1000u);
    SrPauseHost host = s_pause_test_host;
    host.backgrounded = keep_alive_backgrounded;
    host.drain = keep_alive_drain;
    sr_sched_pause_host = &host;
    s_clock_epoch_ns = 0u;
    s_vbl_next_ns = 0u;
    s_vbl_next_us = UINT64_MAX;
    s_vtime_us = 1000u;
    g_keep_alive_calls = 0u;
    g_keep_alive_away_turns = 0u;
    g_pause_test_resume_after = 5u;
    sr_sched_pause_keep_alive = keep_alive_count;
    expect(sched_pause_request(SR_PAUSE_SRC_SCRIPT) == SR_PAUSE_ACCEPTED && g_keep_alive_calls == 0u,
           "S21 a pause that has not begun calls nothing");
    expect(sched_pause_run() == SR_PAUSE_EXIT_RESUME && g_keep_alive_calls == 5u,
           "S21 five turns of the pause menu, five calls");
    g_keep_alive_away_turns = 3u;
    expect(sched_pause_run() == SR_PAUSE_EXIT_RESUME && g_keep_alive_calls == 8u,
           "S21 three turns in the background, three more");
    sr_sched_pause_keep_alive = NULL;
    sr_sched_pause_host = &s_pause_test_host;
}

static int g_pause_defer_kind;
static int g_pause_defer_seen;
static void pause_defer_body(CpuState *s) {
    (void)sched_pause_request(SR_PAUSE_SRC_SCRIPT);
    if (g_pause_defer_kind == 0) {
        sr_yield(s);
        g_pause_defer_seen = s_pause_requested && !s_interrupts_enabled;
        s_interrupts_enabled = 1;
    } else if (g_pause_defer_kind == 1) {
        sr_yield(s);
        g_pause_defer_seen = s_pause_requested && !s_dispatch_enabled;
        s_dispatch_enabled = 1;
    } else {
        const int running = s_cur;
        s_cur = -1;
        sr_yield(s);
        s_cur = running;
        g_pause_defer_seen = s_pause_requested;
    }
    sr_yield(s);
}

static void test_pause_s8_defers_illegal_switch_windows(void) {
    for (int kind = 0; kind < 3; kind++) {
        pause_test_reset(0, 2000u);
        disable_vblank_sources();
        g_pause_defer_kind = kind;
        g_pause_defer_seen = 0;
        g_test_body = pause_defer_body;
        if (kind == 0) s_interrupts_enabled = 0;
        if (kind == 1) s_dispatch_enabled = 0;
        int thread = mk(0x1180u + (uint32_t)kind, TH_DORMANT, 20);
        sched_start_thread(s_tcb[thread].uid, 0, 0);
        run_one_slice(thread);
        expect(g_pause_defer_seen && s_pause_requested && s_tcb[thread].state == TH_READY,
               kind == 0 ? "S8 masked interrupts defer the request until ResumeIntr" :
               kind == 1 ? "S8 suspended dispatch defers the request until resumed" :
                           "S8 interrupt-handler context defers the request until return");
        sched_destroy_thread_coro(&s_tcb[thread]);
        s_tcb[thread].coro = NULL;
    }
}

static void test_pause_s9_loop_does_no_guest_work(void) {
    pause_test_reset(1, 2000u);
    s_clock_epoch_ns = 1000000u;
    s_vbl_next_ns = 18000000u;
    s_vbl_latch_ns = 2000000u;
    s_vtime_us = 1000u;
    s_vbl_next_us = UINT64_MAX;
    int waiter = mk(0x1179u, TH_WAIT_OBJ, 20);
    s_tcb[waiter].wait_obj = VBLANK_WAIT_OBJ;
    s_tcb[waiter].wake = SCHED_WAIT_FOREVER;
    s_alarms[0].uid = 0x79u;
    s_alarms[0].handler = 0x6679u;
    s_alarms[0].deadline = s_vtime_us;
    s_alarm_live = 1;
    s_alarm_seq = 1;
    g_test_body = pause_test_alarm_body;
    s_pending_vblanks = 1;
    s_pending_interrupts |= SCHED_INTR_VBLANK;
    g_pause_test_resume_after = 100;
    g_pause_test_frame_advance_ns = 1000000u;
    expect(sched_pause_request(SR_PAUSE_SRC_SCRIPT) == SR_PAUSE_ACCEPTED,
           "S9 test request is accepted");
    (void)sched_pause_run();
    expect(g_pause_test_frame_calls == 100 && s_vtime_us == 1000u,
           "S9 one hundred host frames run without advancing guest time");
    expect(g_test_vblank_delivered == 0 && s_vbl_count == 0 && g_test_vcount == 0 &&
           s_pending_vblanks == 1 && s_pending_interrupts == SCHED_INTR_VBLANK,
           "S9 pending VBLANK and guest counters are untouched");
    expect(s_tcb[waiter].state == TH_WAIT_OBJ && g_pause_test_alarm_calls == 0 && s_cur == -1,
           "S9 no waiter wake, alarm handler or coroutine switch runs in the pause loop");
}

static void test_pause_s10_stop_hook_wins(void) {
    pause_test_reset(1, 2000u);
    s_clock_epoch_ns = 1000000u;
    s_vbl_next_ns = 18000000u;
    s_vbl_latch_ns = 2000000u;
    s_vbl_next_us = UINT64_MAX;
    g_pause_test_resume_after = 100;
    g_pause_test_stop_after_frame = 3;
    g_pause_test_frame_advance_ns = 1000000u;
    sr_sched_stop_requested = pause_test_stop_requested;
    expect(sched_pause_request(SR_PAUSE_SRC_SCRIPT) == SR_PAUSE_ACCEPTED,
           "S10 test request is accepted before stop");
    expect(sched_pause_run() == SR_PAUSE_EXIT_STOP,
           "S10 stop is checked and wins inside the pause loop");
    expect(g_pause_test_frame_calls == 3 && g_pause_test_enters == 1 &&
           g_pause_test_leaves == 1 && g_pause_test_audio_enters == 1 &&
           g_pause_test_audio_leaves == 1 && !s_pause_active && !s_pause_requested,
           "S10 stop still performs presenter/audio cleanup and time-base restoration");
}

static void test_pause_s11_refusal_verdicts(void) {
    static const char *const automation[] = {
        "SR_PADSCRIPT", "SR_EXIT_AT_VBLANK", "SR_HEADLESS_ACCEPT_PRESENTED_FRAMES",
        "SR_PAUSE_SCRIPT"
    };
    enum { AUTOMATION_COUNT = sizeof(automation) / sizeof(automation[0]) };
    char keep[AUTOMATION_COUNT][256];
    int had[AUTOMATION_COUNT];
    for (size_t i = 0; i < AUTOMATION_COUNT; i++) {
        const char *v = getenv(automation[i]);
        had[i] = v != NULL;
        keep[i][0] = '\0';
        if (v) snprintf(keep[i], sizeof(keep[i]), "%s", v);
    }
    pause_test_reset(1, 2000u);
    const uint64_t host_before = g_test_host_ns;
    s_vtime_us = 1234u;
    const uint64_t time_before = s_vtime_us;
    for (size_t i = 0; i < sizeof(automation) / sizeof(automation[0]); i++) {
        pause_test_set_env(automation[i], NULL);
    }
    SrPauseHost with_frame = s_pause_test_host;
    sr_sched_pause_host = &with_frame;
    for (size_t i = 0; i < sizeof(automation) / sizeof(automation[0]); i++) {
        pause_test_set_env(automation[i], "1");
        expect(sched_pause_request(SR_PAUSE_SRC_USER) == SR_PAUSE_REFUSED_AUTOMATION,
               "S11 each automation selector refuses a user request");
        pause_test_set_env(automation[i], NULL);
    }
    expect(sched_pause_request(SR_PAUSE_SRC_USER) == SR_PAUSE_REFUSED_NO_PRESENTER,
           "S11 a user request without a presenter is refused");
    /* The player in another window (#5865) is refused as the player's own request is. */
    pause_test_set_env(automation[0], "1");
    expect(sched_pause_request(SR_PAUSE_SRC_FOCUS_LOST) == SR_PAUSE_REFUSED_AUTOMATION,
           "S11 an automated run refuses the pause for another window");
    pause_test_set_env(automation[0], NULL);
    expect(sched_pause_request(SR_PAUSE_SRC_FOCUS_LOST) == SR_PAUSE_REFUSED_NO_PRESENTER &&
           strcmp(sched_pause_source_name(SR_PAUSE_SRC_FOCUS_LOST), "focus_lost") == 0,
           "S11 the pause for another window needs a presenter and is named focus_lost");
    expect(strcmp(sched_pause_source_name(SR_PAUSE_SRC_BACKGROUND), "background") == 0,
           "S11 background pause source is named background");
    expect(sched_pause_request(SR_PAUSE_SRC_BACKGROUND) == SR_PAUSE_REFUSED_NO_PRESENTER,
           "S11 a background request without a presenter is refused as no_presenter, not unknown");
    g_pause_test_busy_reason = SR_PAUSE_REFUSED_KEYBOARD;
    expect(sched_pause_request(SR_PAUSE_SRC_SCRIPT) == SR_PAUSE_REFUSED_KEYBOARD,
           "S11 the OSK busy reason refuses even a scripted request");
    g_pause_test_busy_reason = SR_PAUSE_REFUSED_DIALOG;
    expect(sched_pause_request(SR_PAUSE_SRC_SCRIPT) == SR_PAUSE_REFUSED_DIALOG,
           "S11 an open message dialog or save list refuses even a scripted request");
    g_pause_test_busy_reason = 0;
    expect(sched_pause_request(SR_PAUSE_SRC_SCRIPT) == SR_PAUSE_ACCEPTED,
           "S11 scripted tests are allowed without a presenter");
    expect(sched_pause_request(SR_PAUSE_SRC_SCRIPT) == SR_PAUSE_ALREADY,
           "S11 a second pending request is ignored");
    s_pause_requested = 0;
    g_pause_test_stop = 1;
    sr_sched_stop_requested = pause_test_stop_requested;
    expect(sched_pause_request(SR_PAUSE_SRC_SCRIPT) == SR_PAUSE_REFUSED_STOPPING,
           "S11 a stopping runtime refuses the request");
    expect(s_vtime_us == time_before && g_test_host_ns == host_before &&
           g_pause_test_audio_enters == 0 && g_pause_test_audio_leaves == 0,
           "S11 refusal paths do not change guest time, host time or audio state");
    for (size_t i = 0; i < AUTOMATION_COUNT; i++)
        pause_test_set_env(automation[i], had[i] ? keep[i] : NULL);
}

/* S11b (#5853): in a room (game_goes_on) a person's request and a lost controller open the menu and
 * stop nothing: no clock anchor moves, guest time goes on, the sound is never held. Outside a room the
 * same request pauses as ever. The background and a script still pause in a room.
 *
 * MUTANT: drop the sched_pause_game_goes_on check in sched_pause_latch_request -- the request
 *   latches a pause and guest time stands.
 * MUTANT: drop the one at the top of sched_pause_run -- a request from before the room still pauses. */
static int g_room_test_in_room, g_room_test_menu_fails, g_room_test_away;
static unsigned g_room_test_opens, g_room_test_menu_frames;
static SrPauseSource g_room_test_source;

static int room_test_goes_on(void) { return g_room_test_in_room; }
static int room_test_menu_open(SrPauseSource source) {
    g_room_test_opens++;
    g_room_test_source = source;
    return !g_room_test_menu_fails;
}
static void room_test_menu_frame(void) { g_room_test_menu_frames++; }
static int room_test_away(void) { return g_room_test_away; }
static void room_test_drain(void) {
    if (g_room_test_away) g_test_host_ns += 5000000u;
    g_room_test_away = 0;
}

static void test_pause_s11b_menu_over_a_running_game(void) {
    static const SrPauseSource sources[] = { SR_PAUSE_SRC_USER, SR_PAUSE_SRC_PAD_LOST };
    SrPauseHost host = s_pause_test_host;
    host.game_goes_on = room_test_goes_on;
    host.menu_open = room_test_menu_open;
    host.menu_frame = room_test_menu_frame;
    host.backgrounded = room_test_away;
    host.drain = room_test_drain;
    g_room_test_menu_fails = g_room_test_away = 0;
    for (size_t i = 0; i < 2u; i++) {
        for (int in_room = 0; in_room < 2; in_room++) {
            pause_test_reset(1, 2000u);
            s_clock_epoch_ns = 1000000u;
            s_vbl_next_ns = 18000000u;
            s_vbl_next_us = UINT64_MAX;
            sr_sched_pause_host = &host;
            g_test_gui_on = 1;   /* a window: the reset closed it */
            g_room_test_in_room = in_room;
            g_room_test_opens = 0;
            g_pause_test_frame_advance_ns = 7000000u;
            const uint64_t before = host_us();
            const uint64_t epoch = s_clock_epoch_ns;
            const SrPauseVerdict verdict = sched_pause_request(sources[i]);
            if (in_room) {
                expect(verdict == SR_PAUSE_MENU_OVER_GAME && g_room_test_opens == 1u &&
                           g_room_test_source == sources[i],
                       "S11b in a room the request opens the menu over the game");
                expect(!sched_pause_pending() && !sched_pause_active() &&
                           atomic_load_explicit(&sr_timeslice, memory_order_relaxed) == TIMESLICE,
                       "S11b no pause is pending and the thread keeps its slice");
                g_test_host_ns += 7000000u;
                expect(host_us() == before + 7000u && s_clock_epoch_ns == epoch,
                       "S11b guest time goes on behind the menu");
                expect(g_pause_test_audio_enters == 0 && g_hold_test_audio_stopped == 0 &&
                           g_pause_test_enters == 0 && s_pause_count == 0u,
                       "S11b the sound is never held and no pause is counted");
            } else {
                expect(verdict == SR_PAUSE_ACCEPTED && sched_pause_pending() && g_room_test_opens == 0,
                       "S11b outside a room the request latches a pause");
                expect(sched_pause_run() == SR_PAUSE_EXIT_RESUME && g_pause_test_frame_calls == 1u,
                       "S11b the pause runs its own loop");
                expect(host_us() == before && s_clock_epoch_ns == epoch + 7000000u,
                       "S11b guest time stands still behind that menu");
                expect(g_pause_test_audio_enters == 1u && g_pause_test_enters == 1u, "S11b the pause holds the sound");
            }
        }
    }
    /* Asked for alone, in a room by the time the pause would open: the menu opens over the game. */
    pause_test_reset(1, 2000u);
    s_vbl_next_us = UINT64_MAX;
    sr_sched_pause_host = &host;
    g_test_gui_on = 1;
    g_room_test_in_room = 0;
    g_room_test_opens = 0;
    expect(sched_pause_request(SR_PAUSE_SRC_USER) == SR_PAUSE_ACCEPTED, "S11b asked for before the room");
    g_room_test_in_room = 1;
    expect(sched_pause_run() == SR_PAUSE_EXIT_NONE && g_room_test_opens == 1u && !sched_pause_pending() &&
               g_pause_test_enters == 0 && g_pause_test_audio_enters == 0,
           "S11b a room joined before the pause opened leaves the game running");
    /* The app in the background holds the game in a room too, and a script's pause is the script's. */
    g_room_test_away = 1;
    expect(sched_pause_pending() && sched_pause_run() == SR_PAUSE_EXIT_RESUME && s_pause_count == 1u &&
               g_pause_test_audio_enters == 1u && g_pause_test_enters == 0,
           "S11b the background holds a game in a room");
    expect(sched_pause_request(SR_PAUSE_SRC_SCRIPT) == SR_PAUSE_ACCEPTED && g_room_test_opens == 1u,
           "S11b a scripted pause is a pause in a room");
    (void)sched_pause_run();
    /* A menu that cannot be shown refuses the request; it never falls back to stopping the game. */
    g_room_test_menu_fails = 1;
    expect(sched_pause_request(SR_PAUSE_SRC_USER) == SR_PAUSE_REFUSED_NO_PRESENTER && !sched_pause_pending(),
           "S11b a menu that cannot open is refused, not a pause");
    /* The keyboard and a game's dialog refuse in a room as they do outside. */
    g_pause_test_busy_reason = SR_PAUSE_REFUSED_KEYBOARD;
    expect(sched_pause_request(SR_PAUSE_SRC_USER) == SR_PAUSE_REFUSED_KEYBOARD && g_room_test_opens == 2u,
           "S11b the open keyboard refuses the menu");
    g_pause_test_busy_reason = 0;
    /* The menu's frames follow the window's pumps, and stop while the app is away. */
    g_room_test_menu_frames = 0;
    s_host_pump_valid = 0;
    sched_pump_host_window();
    sched_pump_host_window();
    expect(g_room_test_menu_frames == 1u, "S11b one menu frame per pump period");
    g_test_host_ns += SCHED_HOST_PUMP_PERIOD_NS;
    g_room_test_away = 1;
    sched_pump_host_window();
    expect(g_room_test_menu_frames == 1u, "S11b no menu frame while the app is away");
    g_room_test_away = 0;
    s_host_pump_valid = 0;
    g_test_gui_on = 0;
    sr_sched_pause_host = NULL;
}

/* S11c (#5865): Pause in background asks while no online session is open, and one opens before the
 * pause does. The request is dropped: no pause, and no menu over the game either, in a room or not.
 * The player's request and a lost controller stay as S11b has them, and a pause for another reason
 * still opens afterwards.
 *
 * MUTANT: drop sched_pause_not_in_session from sched_pause_run -- the game stops in the session.
 * MUTANT: ask it for every source -- the player's request is lost. */
static int g_session_test_open;
static int session_test_open(void) { return g_session_test_open; }

static void test_pause_s11c_another_window_in_an_online_session(void) {
    static const SrPauseSource sources[] = { SR_PAUSE_SRC_FOCUS_LOST, SR_PAUSE_SRC_USER, SR_PAUSE_SRC_PAD_LOST };
    SrPauseHost host = s_pause_test_host;
    host.game_goes_on = room_test_goes_on;
    host.menu_open = room_test_menu_open;
    host.menu_frame = room_test_menu_frame;
    host.backgrounded = room_test_away;
    host.drain = room_test_drain;
    host.online_session = session_test_open;
    g_room_test_menu_fails = 0;
    for (size_t i = 0; i < 3u; i++) {
        for (int where = 0; where < 4; where++) {   /* no session, a session, a room in it, and away in that */
            pause_test_reset(1, 2000u);
            s_vbl_next_us = UINT64_MAX;
            sr_sched_pause_host = &host;
            g_test_gui_on = 1;
            g_session_test_open = g_room_test_in_room = g_room_test_away = 0;
            g_room_test_opens = 0;
            expect(sched_pause_request(sources[i]) == SR_PAUSE_ACCEPTED && sched_pause_pending(),
                   "S11c asked for before the session");
            g_session_test_open = where > 0;
            g_room_test_in_room = where > 1;
            g_room_test_away = where > 2;
            const int focus = sources[i] == SR_PAUSE_SRC_FOCUS_LOST;
            const int stops = where == 3 || (focus ? where == 0 : where < 2);
            const int menu = !focus && where > 1;
            expect(sched_pause_run() == (stops ? SR_PAUSE_EXIT_RESUME : SR_PAUSE_EXIT_NONE) &&
                       s_pause_count == (unsigned)stops && g_pause_test_audio_enters == (unsigned)stops,
                   focus ? "S11c another window never stops an online session"
                         : "S11c the player's request and a lost controller pause outside a room alone");
            expect(g_pause_test_enters == (unsigned)(stops && where < 3) && g_room_test_opens == (unsigned)menu,
                   focus ? "S11c and opens no menu over it" : "S11c in a room they open the menu over the game");
            expect(!sched_pause_pending() &&
                       atomic_load_explicit(&sr_timeslice, memory_order_relaxed) == TIMESLICE,
                   "S11c nothing is pending and the thread has its slice back");
        }
    }
    /* A dropped request leaves the next one alone. */
    g_session_test_open = g_room_test_in_room = 0;
    expect(sched_pause_request(SR_PAUSE_SRC_FOCUS_LOST) == SR_PAUSE_ACCEPTED &&
               sched_pause_run() == SR_PAUSE_EXIT_RESUME && s_pause_count == 2u,
           "S11c after the session another window pauses again");
    g_test_gui_on = 0;
    sr_sched_pause_host = NULL;
}

static void pause_collect_turbo_sequence(int include_pause, uint64_t times[50], uint64_t vblanks[50]) {
    pause_test_reset(0, 2000u);
    s_clock_epoch_ns = 1000000u;
    s_vbl_next_ns = 18000000u;
    s_vbl_latch_ns = 2000000u;
    s_vbl_next_us = 0;
    s_vbl_event_period_rem = 0;
    s_vblank_q_us = 16000;
    for (unsigned i = 0; i < 50; i++) {
        if (include_pause && i == 20) {
            g_pause_test_frame_advance_ns = 10000000000ull;
            (void)sched_pause_request(SR_PAUSE_SRC_SCRIPT);
            (void)sched_pause_run();
        }
        scheduler_progress_time();
        scheduler_service_pending();
        times[i] = s_vtime_us;
        vblanks[i] = s_vbl_count;
    }
}

static void test_pause_s12_turbo_sequence_is_unchanged(void) {
    uint64_t baseline_time[50], paused_time[50];
    uint64_t baseline_vbl[50], paused_vbl[50];
    pause_collect_turbo_sequence(0, baseline_time, baseline_vbl);
    pause_collect_turbo_sequence(1, paused_time, paused_vbl);
    expect(memcmp(baseline_time, paused_time, sizeof(baseline_time)) == 0,
           "S12 a turbo pause adds no quantum to guest time");
    expect(memcmp(baseline_vbl, paused_vbl, sizeof(baseline_vbl)) == 0,
           "S12 the turbo VBLANK sequence is identical with and without a pause");
}

static void test_pause_s13_repeated_pauses_accumulate(void) {
    static const uint64_t pauses_ns[] = { 1000000000ull, 0u, 3000000000ull };
    pause_test_reset(1, 2000u);
    s_clock_epoch_ns = 1000000u;
    s_vbl_next_ns = 18000000u;
    s_vbl_latch_ns = 2000000u;
    s_vtime_us = 1000u;
    s_vbl_next_us = UINT64_MAX;
    for (size_t i = 0; i < sizeof(pauses_ns) / sizeof(pauses_ns[0]); i++) {
        g_pause_test_frame_advance_ns = pauses_ns[i];
        g_pause_test_frame_calls = 0;
        expect(sched_pause_request(SR_PAUSE_SRC_SCRIPT) == SR_PAUSE_ACCEPTED,
               "S13 every repeated pause request is accepted");
        expect(sched_pause_run() == SR_PAUSE_EXIT_RESUME,
               "S13 every repeated pause resumes normally");
    }
    expect(sched_pause_total_ns() == 4000000000ull && s_pause_count == 3u,
           "S13 repeated pause durations accumulate exactly");
    expect(host_us() == 1000u && s_vtime_us == 1000u,
           "S13 the host clock continues from its initial value after cumulative shifts");
}

/* S14: a scripted pause latched by the VBLANK the idle scheduler delivers is
 * entered before the guest that edge woke runs again. The switch-in gives that
 * thread a fresh slice, so without the rendezvous it ran one more frame past the
 * request and, on a slow host, past the next VBLANK too (the TEST00008
 * showcase-smoke pause, PR #1259).
 *
 * MUTANT: drop the `sched_pause_pending()` check before the switch-in in sched_run
 *   -- the woken waiter resumes with s_pause_count == 0, and this fails. */
static uint64_t g_pause_idle_count_at_resume;
static uint64_t g_pause_idle_vcount_at_resume;
static uint32_t g_pause_idle_request_vcount;
static int g_pause_idle_resumed;
static void pause_idle_wait_body(CpuState *s) {
    (void)s;
    /* Arm the script for the edge that will release this wait, so the request is
     * latched by the VBLANK the idle scheduler delivers to a parked waiter. Settle
     * the edge the wait's own observation point would latch first. */
    vtime_refresh();
    scheduler_service_pending();
    g_pause_idle_request_vcount = (uint32_t)g_test_vcount + 1u;
    s_pause_script_steps[0].vcount = g_pause_idle_request_vcount;
    s_pause_script_index = 0;
    sched_wait_vblank_start();
    g_pause_idle_resumed = 1;
    g_pause_idle_count_at_resume = s_pause_count;
    g_pause_idle_vcount_at_resume = g_test_vcount;
    g_pause_test_stop = 1;
}

static void test_pause_s14_idle_vblank_request_enters_before_guest_resumes(void) {
    pause_test_reset(0, 2000u);
    s_pause_script_steps = calloc(1, sizeof(*s_pause_script_steps));
    expect(s_pause_script_steps != NULL, "S14 script step allocated");
    if (!s_pause_script_steps) return;
    s_pause_script_steps[0].host_ms = 0u;
    s_pause_script_steps[0].source = SR_PAUSE_SRC_SCRIPT;
    s_pause_script_count = 1;
    s_pause_script_index = 1;   /* disarmed until the guest parks */
    s_pause_script_loaded = 1;
    g_pause_idle_count_at_resume = UINT64_MAX;
    g_pause_idle_vcount_at_resume = UINT64_MAX;
    g_pause_idle_resumed = 0;
    sr_sched_stop_requested = pause_test_stop_requested;
    g_test_body = pause_idle_wait_body;
    sched_run(0x08ffdf00u, 0u, 0u);
    expect(g_pause_idle_resumed, "S14 the display waiter resumed after the edge");
    expect(g_pause_idle_count_at_resume == 1u,
           "S14 the idle-VBLANK pause request is entered before the woken guest runs");
    expect(g_pause_idle_vcount_at_resume == g_pause_idle_request_vcount && s_pause_count == 1u,
           "S14 exactly one pause, entered at the requested VCOUNT");
    sr_sched_stop_requested = NULL;
}

/* S15: a scripted step keeps its host-time length while a presenter frame draws the
 * overlay (#1159 C9b). The frame paces and pumps the window but never asks to resume;
 * the step's deadline ends the pause.
 *
 * MUTANT: drop the scripted-deadline check in sched_pause_run -- the frame never
 *   resumes, the stop guard ends the pause after 100 frames, and this fails. */
static void test_pause_s15_scripted_length_with_presenter_frame(void) {
    pause_test_reset(1, 2000u);
    s_clock_epoch_ns = 1000000u;
    s_vbl_next_ns = 18000000u;
    s_pause_script_steps = calloc(1, sizeof(*s_pause_script_steps));
    expect(s_pause_script_steps != NULL, "S15 script step allocated");
    if (!s_pause_script_steps) return;
    s_pause_script_steps[0].vcount = 0u;
    s_pause_script_steps[0].host_ms = 5u;
    s_pause_script_steps[0].source = SR_PAUSE_SRC_SCRIPT;
    s_pause_script_count = 1;
    s_pause_script_index = 0;
    s_pause_script_loaded = 1;
    g_pause_test_resume_after = ~0u;
    g_pause_test_frame_advance_ns = 1000000u;
    g_pause_test_stop_after_frame = 100u;
    sr_sched_stop_requested = pause_test_stop_requested;
    sched_pause_script_maybe_request();
    expect(s_pause_requested && s_pause_script_timed, "S15 the scripted step latches a timed pause");
    expect(sched_pause_run() == SR_PAUSE_EXIT_RESUME, "S15 the step's deadline resumes the pause");
    expect(g_pause_test_frame_calls == 5u && g_pause_test_enters == 1u && g_pause_test_leaves == 1u,
           "S15 the presenter ran one frame per millisecond until the five millisecond deadline");
    expect(sched_pause_total_ns() == 5000000u && !s_pause_script_timed,
           "S15 exactly the scripted length is excluded from guest time");
    sr_sched_stop_requested = NULL;
}

/* #4515: Home can arrive during a game dialog, in a menu frame, or in the
 * last poll after Resume. Only the host callbacks move the app and clock. */
static int g_app_away, g_home_on_drain;
static unsigned g_away_polls;

static int pause_test_backgrounded(void) { return g_app_away; }

static void pause_test_drain(void) {
    if (!g_app_away) {
        if (g_home_on_drain) g_app_away = 1;
        return;
    }
    expect(sched_pause_active() && g_pause_test_audio_enters == 1 &&
           g_pause_test_audio_leaves == 0 && g_pause_test_leaves == 0,
           "S16 audio and input ownership remain held before foreground");
    expect(s_vtime_us == 1000u && !s_vbl_count && !g_pause_test_alarm_calls,
           "S16 the clock, VBLANK and alarm stay frozen while away");
    g_test_host_ns += 1000000000ull;
    if (++g_away_polls == 2) g_app_away = 0;
}

static SrPauseFrame pause_test_home_in_menu(void) {
    expect(!g_app_away, "S16 no menu input is processed in the background");
    if (++g_pause_test_frame_calls == 1 && !g_home_on_drain) {
        g_app_away = 1;
        return SR_PAUSE_FRAME_CONTINUE;
    }
    return SR_PAUSE_FRAME_RESUME;
}

static void pause_test_home_in_play(CpuState *s) {
    g_test_body = pause_test_alarm_body;   /* the next guest call is the alarm */
    g_app_away = 1;   /* No request edge. The level alone must stop the lone runner. */
    sr_yield(s);
    expect(!g_app_away && g_away_polls == 2, "S16 the guest gets no slice before foreground");
    g_pause_test_stop = 1;
}

/* The pause loop gives the host a pass each time round, in front of the menu and while the app is
 * away: a paused game leaves online play without its own threads (#4959).
 * MUTANT: drop the paused_pass call in sched_pause_run -- no pass is counted. */
static unsigned g_paused_passes, g_paused_passes_away;
static void pause_test_paused_pass(void) {
    g_paused_passes++;
    g_paused_passes_away += g_app_away ? 1u : 0u;
}

static void test_pause_passes_while_paused(void) {
    for (int away = 0; away < 2; away++) {
        pause_test_reset(1, 2000u);
        SrPauseHost host = s_pause_test_host;
        host.backgrounded = pause_test_backgrounded;
        host.drain = pause_test_drain;
        host.paused_pass = pause_test_paused_pass;
        sr_sched_pause_host = &host;
        g_test_gui_on = 1;
        g_away_polls = 0;
        g_home_on_drain = 0;
        g_app_away = away;
        g_paused_passes = g_paused_passes_away = 0u;
        s_clock_epoch_ns = 1000000u;
        s_vtime_us = 1000u;   /* as pause_test_drain expects it to stay */
        s_vbl_next_us = UINT64_MAX;
        const uint64_t before = s_vtime_us;
        expect(sched_pause_request(SR_PAUSE_SRC_USER) == SR_PAUSE_ACCEPTED && g_paused_passes == 0u,
               "paused pass: none before the pause");
        expect(sched_pause_run() == SR_PAUSE_EXIT_RESUME, "paused pass: the pause runs");
        expect(g_paused_passes >= 1u && (g_paused_passes_away != 0u) == (away != 0),
               "paused pass: one each time round, also while the app is away");
        expect(s_vtime_us == before, "paused pass: guest time stands still");
    }
    g_app_away = 0;
}

static void test_pause_s16_background_ownership(void) {
    enum { KEYBOARD, DIALOG, PLAYING, MENU, RESUMING };
    for (int mode = KEYBOARD; mode <= RESUMING; mode++) {
        pause_test_reset(1, 2000u);
        SrPauseHost host = s_pause_test_host;
        host.backgrounded = pause_test_backgrounded;
        host.drain = pause_test_drain;
        host.frame = pause_test_home_in_menu;
        sr_sched_pause_host = &host;
        g_test_gui_on = 1;
        g_away_polls = 0;
        g_app_away = mode == KEYBOARD || mode == DIALOG;
        g_home_on_drain = mode == RESUMING;
        s_clock_epoch_ns = 1000000u;
        s_vtime_us = 1000u;
        s_vbl_next_ns = 18000000u;
        s_vbl_latch_ns = 2000000u;
        s_vbl_next_us = s_vtime_us + 16683u;
        s_alarms[0].uid = 0x77u;
        s_alarms[0].handler = 0x6600u;
        s_alarms[0].deadline = s_vtime_us + 8000u;
        s_alarms[0].seq = 1u;
        s_alarm_seq = 1u;
        s_alarm_live = 1;
        g_test_body = pause_test_alarm_body;
        if (mode == KEYBOARD || mode == DIALOG) {
            g_pause_test_busy_reason = mode == KEYBOARD ? SR_PAUSE_REFUSED_KEYBOARD
                                                       : SR_PAUSE_REFUSED_DIALOG;
            expect(sched_pause_request(SR_PAUSE_SRC_BACKGROUND) == SR_PAUSE_ACCEPTED,
                   "S16 a busy screen cannot refuse the background hold");
        } else if (mode >= MENU) {
            expect(sched_pause_request(SR_PAUSE_SRC_USER) == SR_PAUSE_ACCEPTED,
                   "S16 the player opens the menu");
        }
        if (mode == PLAYING) {
            g_test_body = pause_test_home_in_play;
            sr_sched_stop_requested = pause_test_stop_requested;
            expect(sched_run(QP_ENTRY, 0u, 0u) == 0 && g_pause_test_stop,
                   "S16 the lone runner finishes after the hold");
            sr_sched_stop_requested = NULL;
        } else {
            expect(sched_pause_source() == (mode >= MENU ? SR_PAUSE_SRC_USER : SR_PAUSE_SRC_BACKGROUND),
                   "S16 the pause source identifies the input owner");
            expect(sched_pause_pending() && sched_pause_run() == SR_PAUSE_EXIT_RESUME,
                   "S16 a pending hold runs at the scheduler boundary");
        }
        expect(!g_app_away && g_away_polls == 2 && !sched_pause_pending(),
               mode == RESUMING ? "S16 Resume waits for foreground after the last drain"
                                : "S16 only foreground releases the background hold");
        expect(g_pause_test_enters == (unsigned)(mode >= MENU) &&
               g_pause_test_leaves == g_pause_test_enters &&
               g_pause_test_frame_calls == (mode == MENU ? 2u : mode == RESUMING ? 1u : 0u),
               "S16 the original menu stays open until Resume and no other menu opens");
        expect(g_pause_test_audio_enters == 1 && g_pause_test_audio_leaves == 1 &&
               sched_pause_total_ns() == 2000000000ull && sched_pause_count() == 1,
               "S16 one audio hold excludes exactly two host seconds");
        scheduler_progress_time();
        scheduler_service_pending();
        expect(s_vtime_us == 1000u && !g_test_vblank_delivered && !s_vbl_count &&
               !g_test_vcount && !s_pending_vblanks && !g_pause_test_alarm_calls,
               "S16 no time, VBLANK or alarm catches up after foreground");
        g_test_host_ns += 8000000u;
        scheduler_progress_time();
        scheduler_service_pending();
        expect(g_pause_test_alarm_calls == 1 && !s_vbl_count,
               "S16 the alarm still fires at its original remainder");
        sr_sched_pause_host = NULL;
        g_test_gui_on = 0;
    }
}

/* #4515 W1: on Android SDL blocks in its event pump while the app is paused, so the
 * background and foreground edges arrive in one poll and the background state never shows.
 * The presenter reports the time away instead. Whether that poll is a present's (in the guest's
 * slice), the scheduler's own pump, or a pause-menu frame, the time away is one hold: no guest
 * time, VBLANK or alarm across it, one audio hold, and never counted twice.
 *
 * MUTANT: drop the s_away_pending_ns subtraction in host_now_ns -- the guest clock read
 *   before the boundary takes the two seconds, and this fails.
 * MUTANT: drop the sched_away_pending() term in sched_pause_pending -- no hold runs, and
 *   this fails. */
static unsigned pause_test_take_away(SrAwayPeriod *out, unsigned cap) {
    unsigned n = 0;
    for (; n < g_test_away_n && n < cap; n++) out[n] = g_test_away_q[n];
    g_test_away_n = 0;
    return n;
}

static void pause_test_away_in_present(CpuState *s) {
    g_test_body = pause_test_alarm_body;   /* the next guest call is the alarm */
    g_test_pump_away_ns = 2000000000ull;
    gui_pump();   /* a present's poll inside the slice returns two seconds later */
    vtime_refresh();   /* the guest reads the clock before any scheduler boundary */
    expect(s_vtime_us == 1000u && !s_vbl_count && !g_pause_test_alarm_calls &&
           sched_pause_count() == 0,
           "S17 a clock read in the same slice leaves the time away out");
    sr_yield(s);
    expect(sched_pause_count() == 1, "S17 the slice ends in the hold");
    g_pause_test_stop = 1;
}

static void pause_test_away_in_sched_pump(CpuState *s) {
    g_test_body = pause_test_alarm_body;
    g_test_pump_away_ns = 2000000000ull;
    s_host_pump_valid = 0;   /* sr_yield's own pump is due */
    sr_yield(s);
    expect(sched_pause_count() == 1 && !g_test_pump_away_ns,
           "S17 the scheduler's pump returned with the time away and the guest got no slice "
           "before the hold");
    g_pause_test_stop = 1;
}

static SrPauseFrame pause_test_away_in_menu_frame(void) {
    g_pause_test_frame_calls++;
    const uint64_t away_from = g_test_host_ns;
    g_test_host_ns += 2000000000ull;   /* the menu frame's poll blocked while away */
    test_report_away(away_from, g_test_host_ns);
    return SR_PAUSE_FRAME_RESUME;
}

static void test_pause_s17_both_edges_in_one_poll(void) {
    enum { IN_PRESENT, IN_SCHED_PUMP, IN_MENU };
    for (int mode = IN_PRESENT; mode <= IN_MENU; mode++) {
        pause_test_reset(1, 2000u);
        SrPauseHost host = s_pause_test_host;
        host.take_away_periods = pause_test_take_away;   /* backgrounded() never reports it */
        if (mode == IN_MENU) host.frame = pause_test_away_in_menu_frame;
        sr_sched_pause_host = &host;
        g_test_gui_on = 1;
        g_test_pump_away_ns = 0;
        g_test_away_n = 0;
        s_clock_epoch_ns = 1000000u;
        s_vtime_us = 1000u;
        s_vbl_next_ns = 18000000u;
        s_vbl_latch_ns = 2000000u;
        s_vbl_next_us = s_vtime_us + 16683u;
        s_alarms[0].uid = 0x77u;
        s_alarms[0].handler = 0x6600u;
        s_alarms[0].deadline = s_vtime_us + 8000u;
        s_alarms[0].seq = 1u;
        s_alarm_seq = 1u;
        s_alarm_live = 1;
        g_test_body = pause_test_alarm_body;
        if (mode == IN_MENU) {
            /* #5865: the menu opens for a player in another window too, the same way. */
            expect(sched_pause_request(SR_PAUSE_SRC_FOCUS_LOST) == SR_PAUSE_ACCEPTED &&
                   sched_pause_source() == SR_PAUSE_SRC_FOCUS_LOST,
                   "S17 the player goes to another window and the menu opens");
            expect(sched_pause_run() == SR_PAUSE_EXIT_RESUME, "S17 the menu hold ends on Resume");
        } else {
            g_test_body = mode == IN_PRESENT ? pause_test_away_in_present
                                             : pause_test_away_in_sched_pump;
            sr_sched_stop_requested = pause_test_stop_requested;
            expect(sched_run(QP_ENTRY, 0u, 0u) == 0 && g_pause_test_stop,
                   "S17 the lone runner finishes after the hold");
            sr_sched_stop_requested = NULL;
        }
        expect(!sched_pause_pending() && !g_test_away_n,
               "S17 the reported time away was taken and no hold is left pending");
        expect(g_pause_test_audio_enters == 1 && g_pause_test_audio_leaves == 1 &&
               sched_pause_total_ns() == 2000000000ull && sched_pause_count() == 1,
               mode == IN_MENU ? "S17 the menu hold already covers the time away; not counted twice"
                               : "S17 one audio hold excludes exactly the two seconds away");
        expect(g_pause_test_enters == (unsigned)(mode == IN_MENU) &&
               g_pause_test_leaves == g_pause_test_enters,
               "S17 only the player's own menu opens");
        scheduler_progress_time();
        scheduler_service_pending();
        expect(s_vtime_us == 1000u && !g_test_vblank_delivered && !s_vbl_count &&
               !g_test_vcount && !s_pending_vblanks && !g_pause_test_alarm_calls,
               "S17 no time, VBLANK or alarm catches up after the return");
        g_test_host_ns += 8000000u;
        scheduler_progress_time();
        scheduler_service_pending();
        expect(g_pause_test_alarm_calls == 1 && !s_vbl_count,
               "S17 the alarm still fires at its original remainder");
        sr_sched_pause_host = NULL;
        g_test_gui_on = 0;
    }
}

/* S18 (#4515 with #4335): the app was away and the window system held the event pump. Each is
 * an interval of host time taken out of the guest's timeline, so what is taken out is the
 * measure of their union: the pump's [entry, exit) and every reported away period, cut so no
 * instant counts twice and nothing outside either is taken. The presenter reports each period
 * as two timestamps on the host clock the scheduler reads, so where a poll began inside the
 * pump does not matter. The expectation here is worked out independently, by marking each
 * millisecond of host time that either interval covers; the assertions are the guest's: its
 * clock after the boundary is the host time outside the union, and the next 7 ms advance it
 * 7 ms.
 *
 * MUTANT: add the whole time away after a held pump -- the coincident case excludes it twice.
 * MUTANT: a held pump adds none of it (the hold alone) -- the straddling case excludes 10 ms
 *   instead of 12.
 * MUTANT: measure the prefix from the poll's start instead of the pump's entry (the duration
 *   before the inner poll began is added on top of the whole hold) -- s18_inner_poll_case and
 *   s18_boundary_samples exclude more than their 12 ms.
 * Where the poll that reads the edges begins inside the pump is varied on its own, with the
 * period's timestamps fixed, by s18_inner_poll_case (#5007). */
typedef struct { unsigned from_ms, to_ms; } S18Span;
static const S18Span *g_s18_away;
static unsigned g_s18_away_n;
static uint64_t g_s18_t0;
/* What the poll inside the pump does once it has read the edges: report every period. */
static void s18_report_away(void) {
    for (unsigned i = 0u; i < g_s18_away_n; i++) {
        if (g_test_away_n == 32u) sched_away_take();  /* another drain in the same pump */
        test_report_away(g_s18_t0 + g_s18_away[i].from_ms * 1000000ull,
                         g_s18_t0 + g_s18_away[i].to_ms * 1000000ull);
    }
}

static void s18_case(const char *name, unsigned pre_ms, unsigned pump_ms, int held, int nested,
                     const S18Span *away, unsigned away_n) {
    const uint64_t MS = 1000000ull;
    hold_test_reset();
    SrPauseHost host = s_pause_test_host;
    host.take_away_periods = pause_test_take_away;
    sr_sched_pause_host = &host;
    g_test_away_n = 0u;
    s_pump_away_n = 0u;
    s_away_floor_ns = 0u;
    disable_vblank_sources();
    g_test_host_ns += 3000u * MS;   /* room before the epoch for any backwards sample */
    vtime_refresh();
    const uint64_t start_us = s_vtime_us;
    const uint64_t epoch0 = s_clock_epoch_ns;
    const uint64_t t0 = g_test_host_ns;   /* the previous poll ended here */
    /* The expectation: which milliseconds of [t0, t0 + pre + pump) the union covers. */
    unsigned excluded_ms = 0u;
    for (unsigned ms = 0u; ms < pre_ms + pump_ms; ms++) {
        int covered = held && ms >= pre_ms;
        for (unsigned i = 0u; i < away_n; i++)
            if (ms >= away[i].from_ms && ms < away[i].to_ms) covered = 1;
        excluded_ms += (unsigned)covered;
    }
    const uint64_t want_us = start_us + (uint64_t)(pre_ms + pump_ms - excluded_ms) * 1000u;
    char message[200];
    g_test_host_ns += pre_ms * MS;   /* the game ran, then the pump began */
    g_test_pump_block_ns = pump_ms * MS;
    g_test_pump_marker_after_ns = 1u * MS;
    g_test_pump_block_held = held;
    /* The poll inside the pump reads the edges and reports every period at its end. */
    g_s18_away = away;
    g_s18_away_n = away_n;
    g_s18_t0 = t0;
    g_test_pump_after_fn = s18_report_away;
    if (nested) sched_host_pump_enter();
    sched_pump_host_window();
    if (nested) sched_host_pump_leave();
    vtime_refresh();
    (void)snprintf(message, sizeof(message), "S18 %s: the clock before the boundary excludes the union (%u ms)", name, excluded_ms);
    expect(host_us() == want_us && s_vtime_us == want_us, message);
    if (sched_pause_pending()) expect(sched_pause_run() == SR_PAUSE_EXIT_RESUME, "S18 the hold ends");
    vtime_refresh();
    (void)snprintf(message, sizeof(message), "S18 %s: the guest advanced by the host time outside the union", name);
    expect(g_test_host_ns - t0 == (uint64_t)(pre_ms + pump_ms) * MS &&
           s_vtime_us == want_us && host_us() == want_us &&
           s_clock_epoch_ns - epoch0 == (uint64_t)excluded_ms * MS, message);
    (void)snprintf(message, sizeof(message), "S18 %s: the reports were consumed", name);
    expect(!sched_pause_pending() && !g_test_away_n && !s_pump_away_n && !s_away_pending_ns, message);
    g_test_host_ns += 7u * MS;
    vtime_refresh();
    (void)snprintf(message, sizeof(message), "S18 %s: the next 7 ms advance exactly 7 ms", name);
    expect(s_vtime_us == want_us + 7000u && host_us() == want_us + 7000u, message);
    hold_test_done();
    sr_sched_pause_host = NULL;
}

/* Two held pumps in a row: the second pump's away period began inside the first one's tail, which
 * the first hold already took out, so the floor keeps it from counting again. */
static void s18_second_pump_case(void) {
    const uint64_t MS = 1000000ull;
    hold_test_reset();
    SrPauseHost host = s_pause_test_host;
    host.take_away_periods = pause_test_take_away;
    sr_sched_pause_host = &host;
    g_test_away_n = 0u;
    s_pump_away_n = 0u;
    s_away_floor_ns = 0u;
    disable_vblank_sources();
    g_test_host_ns += 3000u * MS;
    vtime_refresh();
    const uint64_t start_us = s_vtime_us, t0 = g_test_host_ns, epoch0 = s_clock_epoch_ns;
    g_test_pump_block_ns = 10u * MS;   /* first held pump [0, 10) */
    g_test_pump_marker_after_ns = 1u * MS;
    g_test_pump_block_held = 1;
    sched_pump_host_window();
    /* #5007: each pump's own exclusion, not only the guest time at the end. */
    expect(s_clock_epoch_ns - epoch0 == 10u * MS && !s_away_pending_ns,
           "S18 the first hold moves the epoch by its 10 ms and owes nothing");
    g_test_host_ns += 4u * MS;         /* the game ran [10, 14) */
    g_test_pump_block_ns = 10u * MS;   /* second held pump [14, 24) */
    g_test_pump_block_held = 1;
    static const S18Span began_inside[] = { {8, 18} };   /* began inside the first hold */
    g_s18_away = began_inside;
    g_s18_away_n = 1u;
    g_s18_t0 = t0;
    g_test_pump_after_fn = s18_report_away;
    s_host_pump_valid = 0;
    sched_pump_host_window();
    vtime_refresh();
    /* Host time is 24 ms on. The first hold took out [0,10); the second pump [14,24); the period
     * [8,18) reaches back into the first hold, which is cut off at its end (10), so it adds
     * [10,14) and nothing else: the union is all 24 ms and the guest has not moved. */
    expect(s_vtime_us == start_us && host_us() == start_us,
           "S18 a period that began inside an earlier hold excludes nothing twice");
    expect(s_clock_epoch_ns - epoch0 == 20u * MS && s_away_pending_ns == 4u * MS,
           "S18 the second hold moves the epoch by its own 10 ms; [10,14) is owed to the next boundary");
    if (sched_pause_pending()) (void)sched_pause_run();
    expect(s_clock_epoch_ns - epoch0 == 24u * MS && !s_away_pending_ns,
           "S18 the boundary takes out the 4 ms owed: 24 ms in all");
    g_test_host_ns += 7u * MS;
    vtime_refresh();
    expect(s_vtime_us == start_us + 7000u, "S18 after two holds the next 7 ms advance exactly 7 ms");
    hold_test_done();
    sr_sched_pause_host = NULL;
}

/* Simulate preemption immediately after the boundary sample. A second clock read
 * would see the later time, even though the held duration uses the first one. */
static uint64_t g_s18_step_ns;
static uint64_t s18_step_clock(void) {
    const uint64_t now = g_test_host_ns;
    g_test_host_ns += g_s18_step_ns;
    g_s18_step_ns = 0u;
    return now;
}

static void s18_boundary_samples(unsigned step_ms) {
    const uint64_t ms = 1000000ull;
    hold_test_reset();
    SrPauseHost host = s_pause_test_host;
    host.take_away_periods = pause_test_take_away;
    sr_sched_pause_host = &host;
    disable_vblank_sources();
    g_test_host_ns += 3000u * ms;
    vtime_refresh();
    const uint64_t t0 = g_test_host_ns, epoch = s_clock_epoch_ns, start_us = host_us();
    g_test_host_ns = t0 + 5u * ms;
    s_host_ns_fn = s18_step_clock;
    g_s18_step_ns = step_ms * ms;
    sched_host_pump_enter();
    expect(g_test_host_ns == t0 + (5u + step_ms) * ms, "S18 entry clock stepped");
    g_test_host_ns = t0 + 9u * ms;
    sched_host_pump_enter();
    sched_host_pump_held();
    test_report_away(t0 + 3u * ms, t0 + 10u * ms);
    g_test_host_ns = t0 + 15u * ms;
    sched_host_pump_leave();
    g_s18_step_ns = 2u * ms;
    sched_host_pump_leave();
    s_host_ns_fn = test_host_ns;
    expect(s_away_floor_ns == t0 + 15u * ms, "S18 the floor uses the held pump's exit sample");
    const uint64_t excluded = s_clock_epoch_ns - epoch + s_away_pending_ns;
    const int64_t advance = (int64_t)host_us() - (int64_t)start_us - 2000;  /* remove post-exit step */
    if (excluded != 12u * ms || advance != 3000)
        fprintf(stderr, "S18 entry 5 -> %u ms: excluded %llu ns, guest %+lld us at exit\n",
                5u + step_ms, (unsigned long long)excluded, (long long)advance);
    expect(excluded == 12u * ms && advance == 3000, "S18 [3,10) and [5,15) exclude exactly 12 ms");
    expect(sched_pause_run() == SR_PAUSE_EXIT_RESUME, "S18 settle the time before entry");
    vtime_refresh();
    expect(s_clock_epoch_ns - epoch == 12u * ms && s_vtime_us == start_us + 5000u,
           "S18 guest keeps the 3 ms before background and 2 ms after exit");
    hold_test_done();
    sr_sched_pause_host = NULL;
}

/* #5007: where the poll that reads the edges begins inside a held pump changes nothing taken out.
 * The away period's timestamps are fixed, [3,10), and the pump runs [5,15); the poll (a nested
 * pump, as SDL's poll inside a window sync is) begins at `inner_ms`, from the pump's entry to after
 * the foreground event. The union is 12 ms every time, and the guest keeps the 3 ms before the
 * background.
 * MUTANT: take the hold's entry clocks at every pump entry, not only the outermost one's -- a poll
 *   that begins after the foreground event (12, 14) excludes 10 or 8 ms instead of 12. */
static void s18_inner_poll_case(unsigned inner_ms) {
    const uint64_t ms = 1000000ull;
    hold_test_reset();
    SrPauseHost host = s_pause_test_host;
    host.take_away_periods = pause_test_take_away;
    sr_sched_pause_host = &host;
    g_test_away_n = 0u;
    s_pump_away_n = 0u;
    s_away_floor_ns = 0u;
    disable_vblank_sources();
    g_test_host_ns += 3000u * ms;
    vtime_refresh();
    const uint64_t t0 = g_test_host_ns, epoch = s_clock_epoch_ns, start_us = host_us();
    g_test_host_ns = t0 + 5u * ms;
    sched_host_pump_enter();                  /* the pump */
    g_test_host_ns = t0 + inner_ms * ms;
    sched_host_pump_enter();                  /* the poll that reads both edges */
    sched_host_pump_held();
    test_report_away(t0 + 3u * ms, t0 + 10u * ms);
    sched_host_pump_leave();
    g_test_host_ns = t0 + 15u * ms;
    sched_host_pump_leave();
    char message[160];
    const uint64_t excluded = s_clock_epoch_ns - epoch + s_away_pending_ns;
    (void)snprintf(message, sizeof(message),
                   "S18 a poll that begins %u ms in: [3,10) and the pump [5,15) exclude 12 ms (got %llu us)",
                   inner_ms, (unsigned long long)(excluded / 1000u));
    expect(excluded == 12u * ms, message);
    if (sched_pause_pending()) expect(sched_pause_run() == SR_PAUSE_EXIT_RESUME, "S18 the hold ends");
    vtime_refresh();
    (void)snprintf(message, sizeof(message),
                   "S18 a poll that begins %u ms in: the guest keeps the 3 ms before the background", inner_ms);
    expect(s_clock_epoch_ns - epoch == 12u * ms && s_vtime_us == start_us + 3000u &&
           host_us() == start_us + 3000u && !s_away_pending_ns, message);
    hold_test_done();
    sr_sched_pause_host = NULL;
}

static void test_pause_s18_away_and_held_pump_overlap(void) {
    /* Times are ms after the previous poll ended; the pump begins at `pre` and runs `pump`. */
    static const S18Span straddle[] = { {3, 10} };
    s18_case("straddle, away [3,10) in pump [5,15)", 5, 10, 1, 0, straddle, 1);
    static const S18Span late_poll1[] = { {5, 10} };
    s18_case("away begins at pump entry", 5, 10, 1, 0, late_poll1, 1);
    static const S18Span late_poll2[] = { {6, 10} };
    s18_case("away begins 1 ms into the pump", 5, 10, 1, 0, late_poll2, 1);
    static const S18Span late_poll3[] = { {7, 10} };
    s18_case("away begins 2 ms into the pump", 5, 10, 1, 0, late_poll3, 1);
    static const S18Span late_poll4[] = { {9, 10} };
    s18_case("away begins 4 ms into the pump", 5, 10, 1, 0, late_poll4, 1);
    static const S18Span before[] = { {1, 4} };
    s18_case("away wholly before the pump", 5, 10, 1, 0, before, 1);
    static const S18Span ends_at_exit[] = { {3, 15} };
    s18_case("away ends where the pump ends", 5, 10, 1, 0, ends_at_exit, 1);
    static const S18Span same[] = { {0, 2000} };
    s18_case("coincident", 0, 2000, 1, 0, same, 1);
    static const S18Span contained[] = { {5, 2000} };
    s18_case("away contained in the pump", 0, 2010, 1, 0, contained, 1);
    static const S18Span two[] = { {1, 3}, {8, 12} };
    s18_case("two periods, one before and one inside", 5, 10, 1, 0, two, 2);
    static const S18Span two_in[] = { {6, 8}, {9, 12} };
    s18_case("two periods inside the pump", 5, 10, 1, 0, two_in, 2);
    static const S18Span overlap2[] = { {2, 9}, {6, 12} };
    s18_case("two overlapping periods", 5, 10, 1, 0, overlap2, 2);
    s18_case("nested pump, away straddles", 5, 10, 1, 1, straddle, 1);
    s18_case("nested pump, away begins 2 ms into the pump", 5, 10, 1, 1, late_poll3, 1);
    s18_case("no hold: the away period alone", 5, 10, 0, 0, straddle, 1);
    s18_case("no hold, two periods", 5, 10, 0, 0, two, 2);
    s18_case("held pump, no away period", 0, 10, 1, 0, NULL, 0);
    s18_second_pump_case();
    s18_boundary_samples(0);
    s18_boundary_samples(2);
    s18_boundary_samples(4);
    static const unsigned inner_poll_ms[] = { 5, 6, 7, 9, 10, 12, 14 };
    for (unsigned i = 0; i < sizeof inner_poll_ms / sizeof inner_poll_ms[0]; i++)
        s18_inner_poll_case(inner_poll_ms[i]);
    S18Span pairs[33];
    for (unsigned i = 0; i < 33; i++) pairs[i] = (S18Span){2u*i + 1u, 2u*i + 2u};
    s18_case("16 separate pairs", 0, 35, 0, 0, pairs, 16);
    s18_case("17 separate pairs", 0, 35, 0, 0, pairs, 17);
    s18_case("32 separate pairs", 0, 67, 0, 0, pairs, 32);
    s18_case("33 separate pairs", 0, 67, 0, 0, pairs, 33);
    s18_case("33 pairs across a hold", 34, 33, 1, 0, pairs, 33);
}

/* S20 (#4719): the presenter starts an away period at the background event, and the game runs on
 * from there until the poll that reports it. A clock read in between is guest time the game saw,
 * so the report never takes it back: the next read is the same time, the hold takes out only the
 * host time after the read, and an alarm the guest set at the read fires its 8 ms later, not
 * 8 ms plus the time the game ran.
 * MUTANT: drop the floor update in vtime_take_host_sample -- the read after the report is 5 ms
 *   earlier, the hold takes out 2006 ms, and the alarm is 5 ms late. */
static void test_pause_s20_away_never_takes_back_a_read_clock(void) {
    const uint64_t MS = 1000000ull;
    pause_test_reset(1, 2000u);
    SrPauseHost host = s_pause_test_host;
    host.take_away_periods = pause_test_take_away;
    sr_sched_pause_host = &host;
    g_test_gui_on = 0;
    g_test_away_n = 0;
    s_clock_epoch_ns = 1000000u;
    s_vtime_us = 1000u;
    s_vbl_next_ns = 18000000u;
    s_vbl_latch_ns = 2000000u;
    s_vbl_next_us = s_vtime_us + 16683u;
    const uint64_t background_ns = g_test_host_ns;   /* the background event's time */
    g_test_host_ns += 5u * MS;                       /* the game ran on and read the clock */
    vtime_refresh();
    const uint64_t seen_us = s_vtime_us;
    expect(seen_us == 6000u && host_us() == seen_us, "S20 the game read 5 ms past the background event");
    s_alarms[0].uid = 0x77u;
    s_alarms[0].handler = 0x6600u;
    s_alarms[0].deadline = seen_us + 8000u;
    s_alarms[0].seq = 1u;
    s_alarm_seq = 1u;
    s_alarm_live = 1;
    g_test_body = pause_test_alarm_body;
    g_test_host_ns += 1u * MS;                       /* then its poll began, and blocked */
    g_test_host_ns += 2000u * MS;                    /* until the app came back */
    test_report_away(background_ns, g_test_host_ns);
    vtime_refresh();
    expect(host_us() == seen_us && s_vtime_us == seen_us,
           "S20 the read after the report is the read before it, not earlier");
    expect(sched_pause_pending() && sched_pause_run() == SR_PAUSE_EXIT_RESUME, "S20 the time away is one hold");
    vtime_refresh();
    expect(host_us() == seen_us && s_vtime_us == seen_us && sched_pause_total_ns() == 2001u * MS,
           "S20 the hold takes out the host time after the read: 2001 ms, not 2006");
    scheduler_progress_time();
    scheduler_service_pending();
    expect(!g_pause_test_alarm_calls, "S20 no alarm catches up after the return");
    g_test_host_ns += 7999000u;
    scheduler_progress_time();
    scheduler_service_pending();
    expect(!g_pause_test_alarm_calls, "S20 the alarm has not fired 7.999 ms after the return");
    g_test_host_ns += 1000u;
    scheduler_progress_time();
    scheduler_service_pending();
    expect(g_pause_test_alarm_calls == 1, "S20 the alarm fires 8 ms after the return, its remainder at the read");
    sr_sched_pause_host = NULL;
}

/* S20 (#4719): which clock reads cut a later period, and where. Times are ms after a guest read.
 * MUTANT: drop !s_host_pump_depth in vtime_take_host_sample -- the sample inside the pump cuts the
 *   period there, and 10 ms are taken out instead of 13.
 * MUTANT: raise the floor to the adjusted host time, or only while nothing is owed -- the second
 *   period is cut at 6 ms, not at the read at 10, and the clock comes back a millisecond early.
 * MUTANT: clear s_away_floor_ns in sched_reset_for_loadexec -- the read after the report is 5 ms
 *   earlier than the last one of the program before.
 * MUTANT: clear s_away_pending_ns there -- the next program's first read is 2 s later, with no hold. */
static uint64_t s20_begin(SrPauseHost *host) {
    hold_test_reset();
    *host = s_pause_test_host;
    host->take_away_periods = pause_test_take_away;
    sr_sched_pause_host = host;
    g_test_away_n = 0u;
    disable_vblank_sources();
    g_test_host_ns += 3000000000ull;
    vtime_refresh();
    return g_test_host_ns;
}

/* Takes out what the case still owes, so the next one starts with nothing owed. */
static void s20_end(void) {
    if (sched_pause_pending()) expect(sched_pause_run() == SR_PAUSE_EXIT_RESUME, "S20 the hold ends");
    hold_test_done();
    sr_sched_pause_host = NULL;
}

static void test_pause_s20_reads_that_move_the_floor(void) {
    const uint64_t MS = 1000000ull;
    SrPauseHost host;

    /* Away [2,12), and a pump held [5,15) in which something samples the clock at 9. */
    uint64_t t0 = s20_begin(&host);
    const uint64_t epoch = s_clock_epoch_ns;
    g_test_host_ns = t0 + 5u * MS;
    sched_host_pump_enter();
    g_test_host_ns = t0 + 9u * MS;
    vtime_take_host_sample();
    expect(s_away_floor_ns == t0, "S20 a sample inside a pump leaves the floor at the guest's last read");
    sched_host_pump_held();
    test_report_away(t0 + 2u * MS, t0 + 12u * MS);
    g_test_host_ns = t0 + 15u * MS;
    sched_host_pump_leave();
    expect(s_clock_epoch_ns - epoch + s_away_pending_ns == 13u * MS,
           "S20 a sample inside a pump cuts no period: [2,12) and the pump [5,15) exclude 13 ms");
    s20_end();

    t0 = s20_begin(&host);
    g_test_host_ns = t0 + 4u * MS;
    s_pause_active = 1;
    vtime_take_host_sample();
    s_pause_active = 0;
    expect(s_away_floor_ns == t0, "S20 a sample inside the pause leaves the floor at the guest's last read");
    s20_end();

    /* Away [2,6), a read at 10 while its 4 ms are still owed, then away [8,14). */
    t0 = s20_begin(&host);
    uint64_t start_us = s_vtime_us;
    g_test_host_ns = t0 + 10u * MS;
    test_report_away(t0 + 2u * MS, t0 + 6u * MS);
    vtime_refresh();
    expect(host_us() == start_us + 6000u && s_vtime_us == start_us + 6000u && s_away_pending_ns == 4u * MS,
           "S20 the read at 10 leaves out the 4 ms owed");
    g_test_host_ns = t0 + 15u * MS;
    test_report_away(t0 + 8u * MS, t0 + 14u * MS);
    vtime_refresh();
    expect(host_us() == start_us + 7000u && s_vtime_us == start_us + 7000u && s_away_pending_ns == 8u * MS,
           "S20 a second period is cut at the host time of that read: [10,14) of [8,14)");
    s20_end();

    /* The background event, a read 5 ms later, LoadExec, and the next program's first poll. */
    t0 = s20_begin(&host);
    g_test_host_ns = t0 + 5u * MS;
    vtime_refresh();
    const uint64_t seen_us = s_vtime_us;
    expect(sched_reset_for_loadexec(), "S20 LoadExec resets the scheduler");
    g_test_host_ns = t0 + 2005u * MS;
    test_report_away(t0, g_test_host_ns);
    vtime_refresh();
    expect(host_us() == seen_us && s_vtime_us == seen_us,
           "S20 after LoadExec the read after the report is the last program's last read, not earlier");
    g_test_host_ns += 4u * MS;
    vtime_refresh();
    expect(host_us() == seen_us + 4000u && s_vtime_us == seen_us + 4000u,
           "S20 after LoadExec the next 4 ms advance exactly 4 ms");
    s20_end();

    /* A poll reports 2 s away, and LoadExec comes before the boundary that takes them out (#5426). */
    t0 = s20_begin(&host);
    start_us = s_vtime_us;
    g_test_host_ns = t0 + 2000u * MS;
    test_report_away(t0, g_test_host_ns);
    vtime_refresh();
    expect(s_vtime_us == start_us && s_away_pending_ns == 2000u * MS,
           "S20 the time away is owed when LoadExec comes");
    expect(sched_reset_for_loadexec(), "S20 LoadExec resets the scheduler with time owed");
    vtime_refresh();
    expect(host_us() == start_us && s_vtime_us == start_us,
           "S20 the next program's first clock read does not hold the time away");
    expect(sched_pause_pending() && sched_pause_run() == SR_PAUSE_EXIT_RESUME &&
           s_pause_count == 1u && sched_pause_total_ns() == 2000u * MS && !s_away_pending_ns,
           "S20 the next program's first pause boundary takes the time away out as one hold");
    g_test_host_ns += 4u * MS;
    vtime_refresh();
    expect(host_us() == start_us + 4000u && s_vtime_us == start_us + 4000u,
           "S20 after that hold the next 4 ms advance exactly 4 ms");
    s20_end();
}

/* S21 (#5658): the PC sleeps for eight hours with a game running, on a host clock that counts on
 * through a sleep, as Windows' does. Wherever the sleep falls, the guest goes on where it stood:
 * no time passes, no VBLANK is owed, no delay or alarm comes due, and there is one hold.
 *
 * MUTANT: drop the sched_host_sleep_take call in host_now_ns -- vblank_pace moves the next paced
 *   VBLANK over the sleep, the hold moves it again, and the IN_IDLE_WAIT case finds it eight
 *   hours ahead.
 * MUTANT: drop sched_host_sleep_take altogether -- 1.7 million VBLANKs are owed.
 * MUTANT: drop the call in sched_host_pump_enter -- a held pump's exit hides the sleep before it,
 *   and the BEFORE_HELD_PUMP case owes the night.
 * MUTANT: leave the floor alone in sched_pause_end -- a long pause is taken out twice, and the
 *   guest clock stands still for the first minute after it. */
static void test_pause_s21_pc_sleep_is_a_pause(void) {
    enum { BETWEEN_SLICES, IN_IDLE_WAIT, IN_SLOW_PUMP, BEFORE_HELD_PUMP, CASES };
    static const char *const names[CASES] = { "between two guest slices", "in the idle wait",
                                             "in an event pump", "before a held pump" };
    const uint64_t MS = 1000000ull, NIGHT = 8ull * 3600ull * 1000ull * MS;
    char message[160];
    for (int c = 0; c < CASES; c++) {
        hold_test_reset();
        sr_sched_pause_host = &s_pause_test_host;
        s_host_pump_valid = 0;
        s_away_floor_ns = 0u;
        vtime_refresh();
        const uint64_t start_us = s_vtime_us, vcount = g_test_vcount, epoch = s_clock_epoch_ns;
        s_vbl_next_ns = g_test_host_ns + 10u * MS;
        s_vbl_next_us = start_us + 16683u;
        int sleeper = mk(0x1191u, TH_WAIT_DELAY, 20);
        s_tcb[sleeper].wake = start_us + 30000u;
        s_alarms[0].uid = 0x79u;
        s_alarms[0].handler = 0x6600u;
        s_alarms[0].deadline = start_us + 20000u;
        s_alarms[0].seq = 1u;
        s_alarm_live = 1;
        s_alarm_seq = 1u;
        g_test_body = pause_test_alarm_body;
        switch (c) {
        case BETWEEN_SLICES: g_test_host_ns += NIGHT; break;
        case IN_IDLE_WAIT:
            g_test_delay_sleep_ns = NIGHT;
            vblank_pace();
            break;
        case IN_SLOW_PUMP:
            g_test_pump_block_ns = NIGHT;
            sched_pump_host_window();
            break;
        default:
            g_test_host_ns += NIGHT;
            sched_host_pump_enter();
            sched_host_pump_held();
            g_test_host_ns += 2000u * MS;
            sched_host_pump_leave();
            break;
        }
        vtime_refresh();
        scheduler_service_pending();
        (void)snprintf(message, sizeof message, "S21 a sleep %s owes no VBLANK and runs no alarm", names[c]);
        expect(s_vtime_us == start_us && g_test_vcount == vcount && !s_pending_vblanks &&
               !g_pause_test_alarm_calls, message);
        const uint64_t count = sched_pause_count();
        (void)snprintf(message, sizeof message, "S21 a sleep %s is one hold", names[c]);
        expect(sched_pause_pending() && sched_pause_run() == SR_PAUSE_EXIT_RESUME &&
               sched_pause_count() == count + 1u && !sched_pause_pending() &&
               s_clock_epoch_ns - epoch >= NIGHT, message);
        (void)snprintf(message, sizeof message,
                       "S21 after a sleep %s the next paced VBLANK is close", names[c]);
        /* The rest of the wait the sleep cut short, and a period. */
        expect(s_vbl_next_ns <= g_test_host_ns + 10u * MS + 16683334u, message);
        vtime_refresh();
        scheduler_service_pending();
        const uint64_t resumed_us = s_vtime_us;
        g_test_host_ns += 17u * MS;
        vtime_refresh();
        scheduler_service_pending();
        (void)snprintf(message, sizeof message, "S21 after a sleep %s one period gives one VBLANK", names[c]);
        expect(resumed_us == start_us && s_vtime_us == start_us + 17000u && g_test_vcount == vcount + 1u &&
               !g_pause_test_alarm_calls, message);
        g_test_host_ns += 3u * MS;
        vtime_refresh();
        scheduler_service_pending();
        (void)snprintf(message, sizeof message, "S21 after a sleep %s the alarm keeps its remainder", names[c]);
        expect(g_pause_test_alarm_calls == 1 && s_tcb[sleeper].state == TH_WAIT_DELAY, message);
        hold_test_done();
        sr_sched_pause_host = NULL;
    }

    /* Nine seconds without a guest read is a slow PC, not a sleep: caught up as before. */
    hold_test_reset();
    s_away_floor_ns = 0u;
    disable_vblank_sources();
    vtime_refresh();
    uint64_t before_us = s_vtime_us;
    g_test_host_ns += 9000u * MS;
    vtime_refresh();
    expect(s_vtime_us == before_us + 9000000u && !sched_pause_pending(), "S21 nine seconds stay guest time");
    hold_test_done();

    /* A minute in the pause menu is the pause's own time and is not taken out again. */
    hold_test_reset();
    sr_sched_pause_host = &s_pause_test_host;
    s_away_floor_ns = 0u;
    disable_vblank_sources();
    vtime_refresh();
    before_us = s_vtime_us;
    g_pause_test_frame_advance_ns = 60000u * MS;
    g_pause_test_resume_after = 1u;
    expect(sched_pause_request(SR_PAUSE_SRC_USER) == SR_PAUSE_ACCEPTED &&
           sched_pause_run() == SR_PAUSE_EXIT_RESUME, "S21 a one-minute pause runs");
    g_test_host_ns += 5u * MS;
    vtime_refresh();
    expect(!sched_pause_pending() && s_vtime_us == before_us + 5000u,
           "S21 a long pause is not taken for a sleep");
    hold_test_done();
    sr_sched_pause_host = NULL;
}

/* S22 (#5658): the turbo and the deterministic clock do not follow the host's, so there is no
 * sleep to take out of them: a minute of play after a pause or a held pump brings no further hold.
 *
 * MUTANT: drop the s_pace_on check in sched_host_sleep_take -- nothing moves the floor after the
 *   pause, so every ten seconds of play are a hold and stop the sound. */
static void test_pause_s22_no_sleep_without_the_paced_clock(void) {
    const uint64_t MS = 1000000ull;
    const int saved_det = s_det_clock;
    char message[160];
    for (int c = 0; c < 4; c++) {
        const int det = c & 1, by_pump = c >> 1;
        hold_test_reset();
        sr_sched_pause_host = &s_pause_test_host;
        s_pace_on = 0;
        s_det_clock = det;
        disable_vblank_sources();
        if (by_pump) {
            g_test_pump_block_ns = 2000u * MS;
            g_test_pump_block_held = 1;
            sched_pump_host_window();
        } else {
            g_pause_test_frame_advance_ns = 2000u * MS;
            g_pause_test_resume_after = 1u;
            expect(sched_pause_request(SR_PAUSE_SRC_USER) == SR_PAUSE_ACCEPTED &&
                   sched_pause_run() == SR_PAUSE_EXIT_RESUME, "S22 the pause runs");
        }
        const uint64_t count = sched_pause_count(), total = s_pause_total_ns;
        const uint64_t audio = g_pause_test_audio_enters;
        unsigned pending = 0u;
        for (int i = 0; i < 3600; i++) {
            g_test_host_ns += 16683333u;
            s_host_pump_valid = 0;
            sched_pump_host_window();
            vtime_refresh();
            if (sched_pause_pending()) {
                pending++;
                (void)sched_pause_run();
            }
        }
        (void)snprintf(message, sizeof message, "S22 a minute of play on the %s clock after a %s is no sleep",
                       det ? "deterministic" : "turbo", by_pump ? "held pump" : "pause");
        expect(count == 1u && !pending && sched_pause_count() == count && s_pause_total_ns == total &&
               g_pause_test_audio_enters == audio, message);
        hold_test_done();
        s_det_clock = saved_det;
        sr_sched_pause_host = NULL;
    }
}

/* S23 (#5658): the PC sleeps inside an event pump, and the input the pump then reads changes the
 * speed before it returns (automatic fast forward ends, or the player's starts). The new speed
 * begins at the guest time the sleep began.
 *
 * MUTANT: drop the sleep check in pace_set_speed -- the anchor keeps the night, and the guest
 *   clock moves by it.
 * MUTANT: drop its s_host_pump_held condition -- a long window hold is a second pause. */
static uint32_t s_s23_speed;
static void s23_set_speed(void) { pace_set_speed(s_s23_speed); }

static void test_pause_s23_speed_change_in_the_pump_that_slept(void) {
    const uint64_t MS = 1000000ull, NIGHT = 8ull * 3600ull * 1000ull * MS;
    char message[160];
    for (int c = 0; c < 4; c++) {
        const uint32_t from = (c & 1) ? 4u : 1u;
        const int held = c >> 1;
        s_s23_speed = 5u - from;
        hold_test_reset();
        sr_sched_pause_host = &s_pause_test_host;
        disable_vblank_sources();
        vtime_refresh();
        pace_set_speed(from);
        g_test_host_ns += 5u * MS;
        vtime_refresh();
        const uint64_t before_us = s_vtime_us, count = sched_pause_count();
        s_host_pump_valid = 0;
        g_test_pump_block_ns = NIGHT;
        g_test_pump_block_held = held;
        g_test_pump_after_fn = s23_set_speed;
        sched_pump_host_window();
        g_test_pump_after_fn = NULL;
        expect(s_ff_speed == s_s23_speed, "S23 the pump changed the speed");
        vtime_refresh();
        const char *const what = held ? "a held pump" : "a pump the PC slept in";
        (void)snprintf(message, sizeof message, "S23 %s that goes from speed %u to %u moves no guest time",
                       what, (unsigned)from, (unsigned)s_s23_speed);
        expect(s_vtime_us == before_us, message);
        g_test_host_ns += 5u * MS;
        vtime_refresh();
        (void)snprintf(message, sizeof message, "S23 after %s the clock runs on at speed %u", what,
                       (unsigned)s_s23_speed);
        expect(s_vtime_us == before_us + 5000u * s_s23_speed, message);
        if (sched_pause_pending()) (void)sched_pause_run();
        (void)snprintf(message, sizeof message, "S23 %s to speed %u is one pause", what, (unsigned)s_s23_speed);
        expect(sched_pause_count() == count + 1u && !sched_pause_pending(), message);
        hold_test_done();
        sr_sched_pause_host = NULL;
    }
}

/* A fixture starts without the last one's clock: its reading, an hour or a second old, is no sleep
 * of the clock installed next (forget_host_clock_readings). */
static void test_fixture_forgets_the_last_host_clock(void) {
    for (int by_reset = 0; by_reset < 2; by_reset++) {
        reset_sched();
        s_away_floor_ns = 1u;
        s_away_pending_ns = 3600000000000ull;
        if (by_reset) reset_sched();
        else begin_clock_fixture(1, 20000000u);
        expect(!s_away_floor_ns && !s_away_pending_ns, by_reset
            ? "reset_sched forgets the last host clock's readings"
            : "begin_clock_fixture forgets the last host clock's readings");
    }
    reset_sched();
}

/* #5007: a presenter that reports fewer periods than the scheduler's buffer holds. The scheduler
 * reads only the periods the callback says it wrote; the rest of the buffer, which this callback
 * fills with periods it does not report, takes nothing out.
 * MUTANT: copy the whole batch in sched_away_take instead of the n reported -- the unreported
 *   periods, [5,9) ms, take out 4 ms more. */
static uint64_t g_undersized_t0;
static int g_undersized_given;
static unsigned undersized_take_away(SrAwayPeriod *out, unsigned cap) {
    if (g_undersized_given) return 0u;
    g_undersized_given = 1;
    for (unsigned i = 0u; i < cap; i++)
        out[i] = (SrAwayPeriod){ g_undersized_t0 + 5000000ull, g_undersized_t0 + 9000000ull };
    out[0] = (SrAwayPeriod){ g_undersized_t0 + 1000000ull, g_undersized_t0 + 4000000ull };
    return 1u;
}

static void test_pause_away_reads_only_the_reported_periods(void) {
    const uint64_t MS = 1000000ull;
    pause_test_reset(1, 2000u);
    SrPauseHost host = s_pause_test_host;
    host.take_away_periods = undersized_take_away;
    sr_sched_pause_host = &host;
    g_test_gui_on = 0;
    disable_vblank_sources();
    g_undersized_given = 1;                          /* nothing to report while the clock is set */
    vtime_refresh();
    const uint64_t start_us = host_us();
    g_undersized_t0 = g_test_host_ns;
    g_test_host_ns += 10u * MS;
    g_undersized_given = 0;
    vtime_refresh();
    expect(g_undersized_given && host_us() == start_us + 7000u && s_away_pending_ns == 3u * MS,
           "away periods: one period reported in a 32-period buffer takes out its 3 ms and nothing else");
    if (sched_pause_pending()) expect(sched_pause_run() == SR_PAUSE_EXIT_RESUME, "away periods: the hold ends");
    expect(sched_pause_total_ns() == 3u * MS, "away periods: the hold is the reported 3 ms");
    sr_sched_pause_host = NULL;
}

#define LOAD_EXEC_RESET_PARENT_ENTRY 0x08ffde00u
#define LOAD_EXEC_RESET_CHILD_ENTRY 0x08ffde10u
#define LOAD_EXEC_RESET_NEXT_ENTRY 0x08ffde20u
static uint32_t s_loadexec_reset_child_uid;
static uint32_t s_loadexec_reset_next_gp;

static void loadexec_reset_parent_body(CpuState *s) {
    (void)s;
    s_loadexec_reset_child_uid = sched_create_thread(LOAD_EXEC_RESET_CHILD_ENTRY, 127, 0u);
    expect(s_loadexec_reset_child_uid != 0u &&
           sched_start_thread(s_loadexec_reset_child_uid, 0u, 0u) == 0u,
           "LoadExec fixture leaves a ready sibling for process teardown");
    sched_request_guest_reset();
    sched_exit_current_delete(0);
}

static void loadexec_reset_next_body(CpuState *s) {
    s_loadexec_reset_next_gp = s->r[28];
    sched_exit_current_delete(0);
}

static void test_loadexec_retires_scheduler_world(void) {
    reset_sched();
    g_test_body = loadexec_reset_parent_body;
    sched_run(LOAD_EXEC_RESET_PARENT_ENTRY, 0u, 0u);
    expect(s_guest_reset_requested && !sched_guest_thread_running(),
           "LoadExec request returns to the host scheduler before program state is reset");
    expect(sched_reset_for_loadexec(),
           "LoadExec scheduler reset is accepted from the host scheduler coroutine");
    expect(s_ntcb == 0 && s_cur == -1 && !sched_guest_thread_running(),
           "LoadExec reset destroys old TCBs and leaves no current guest thread");
    expect(tcb_by_uid(s_loadexec_reset_child_uid) == NULL &&
           g_root_uid == SR_ROLE_UID_NONE && g_worker_uid == SR_ROLE_UID_NONE &&
           g_launcher_uid == SR_ROLE_UID_NONE,
           "LoadExec reset retires sibling threads and per-program role state");

    memset(&g_cpu_store, 0, sizeof(g_cpu_store));
    g_cpu_store.r[28] = 0x1234abc0u;
    sched_set_guest_process_gp(g_cpu_store.r[28]);
    s_loadexec_reset_next_gp = 0u;
    g_test_body = loadexec_reset_next_body;
    sched_run(LOAD_EXEC_RESET_NEXT_ENTRY, 0u, 0u);
    expect(s_loadexec_reset_next_gp == 0x1234abc0u,
           "replacement root starts with its own module $gp");
}

/* An HLE service thread (#1139): a kernel thread whose body is a host function. It is created
 * with the kernel's user-thread checks and listed like any thread; it waits untimed in a delay,
 * a kick hands it a guest-time deadline, it calls a guest function on its own thread, stack and
 * $gp exactly at that deadline, and a kick to stop ends its body, after which the thread is gone.
 *
 * MUTANT: drop the priority check in sched_create_service_thread -- priority 0 is accepted.
 * MUTANT: make sched_service_kick a no-op for a waiting thread -- the untimed wait never ends, no
 *   call is made. MUTANT: wait with SCHED_WAIT_FOREVER whatever the deadline -- no call at the
 *   deadline. MUTANT: exit a service thread with sched_exit_current -- its TCB stays listed. */
enum {
    SVC_MAIN_ENTRY = 0x09310000u,
    SVC_GUEST_FN = 0x09310100u,
    SVC_DEADLINE_US = 5000u
};
static struct {
    uint32_t uid;
    uint64_t deadline;
    int stop, done, body_returned, listed, listed_delayed;
    unsigned calls;
    uint32_t body_sp, body_gp, call_uid, call_a0, call_a1, call_a2, call_sp, call_gp, call_ra;
    uint64_t call_us;
} g_svc;

static void svc_guest_fn(CpuState *s) {
    g_svc.calls++;
    g_svc.call_uid = sched_current_uid();
    g_svc.call_a0 = s->r[4];
    g_svc.call_a1 = s->r[5];
    g_svc.call_a2 = s->r[6];
    g_svc.call_sp = s->r[29];
    g_svc.call_gp = s->r[28];
    g_svc.call_ra = s->r[31];
    g_svc.call_us = sched_vtime_us();
}

static void svc_body(CpuState *cpu, void *arg) {
    (void)arg;
    g_svc.body_sp = cpu->r[29];
    g_svc.body_gp = cpu->r[28];
    while (!g_svc.stop) {
        if (g_svc.deadline != SCHED_WAIT_FOREVER && sched_vtime_us() >= g_svc.deadline) {
            g_svc.deadline = SCHED_WAIT_FOREVER;
            cpu->r[4] = 1u;
            cpu->r[5] = 0x80410b02u;
            cpu->r[6] = 0xabcu;
            cpu->r[29] = g_svc.body_sp;
            cpu->r[31] = SR_HOST_RETURN_PC;
            cpu->pc = SVC_GUEST_FN;
            TestBody main_body = g_test_body;   /* the dispatch stand-in runs g_test_body */
            g_test_body = svc_guest_fn;
            dispatch_from_host(cpu, SVC_GUEST_FN);
            g_test_body = main_body;
            continue;
        }
        sched_service_wait(g_svc.deadline);
    }
    g_svc.body_returned = 1;
}

static void svc_visit(uint32_t uid, void *ctx) {
    if (uid == g_svc.uid) (*(int *)ctx)++;
}

static void svc_main_body(CpuState *s) {
    expect(sched_create_service_thread("SvcBad", 0, 0x1000u, svc_body, NULL) == 0x80020193u &&
           sched_create_service_thread("SvcBad", 0x80, 0x1000u, svc_body, NULL) == 0x80020193u &&
           sched_create_service_thread("SvcBad", 0x30, 0x1ffu, svc_body, NULL) == 0x80020194u &&
           s_ntcb == 1,
           "service thread: the kernel's priority and stack checks refuse and create nothing");
    g_svc.deadline = SCHED_WAIT_FOREVER;
    g_svc.uid = sched_create_service_thread("SvcTest", 0x30, 0x1000u, svc_body, NULL);
    TCB *t = tcb_by_uid(g_svc.uid);
    expect(g_svc.uid < 0x80000000u && t && strcmp(t->name, "SvcTest") == 0 &&
           t->priority == 0x30 && t->stack_size >= 0x1000u && t->state == TH_READY,
           "service thread: created and started with its name, priority and stack");
    sched_visit_threadman_ids(SR_TMID_THREAD, svc_visit, &g_svc.listed);
    expect(g_svc.listed == 1, "service thread: listed among the threads");

    sched_delay_current(1000u);   /* the service thread runs and parks with no deadline */
    sched_visit_threadman_ids(SR_TMID_DELAY_THREAD, svc_visit, &g_svc.listed_delayed);
    expect(t->state == TH_WAIT_DELAY && t->wake == SCHED_WAIT_FOREVER && g_svc.calls == 0 &&
           g_svc.listed_delayed == 1 && g_svc.body_sp == t->sp_init && g_svc.body_gp == t->gp_init &&
           t->gp_init == (s->r[28] ? s->r[28] : s_gp),
           "service thread: an untimed wait is a delay with no deadline, on its own stack and $gp");

    const uint64_t t0 = sched_vtime_us();
    g_svc.deadline = t0 + SVC_DEADLINE_US;
    sched_service_kick(g_svc.uid);
    sched_delay_current(1000u);
    expect(g_svc.calls == 0 && t->state == TH_WAIT_DELAY && t->wake == g_svc.deadline,
           "service thread: a kick ends the untimed wait; it then waits for its deadline");
    sched_delay_current(SVC_DEADLINE_US);
    expect(g_svc.calls == 1 && g_svc.call_uid == g_svc.uid && g_svc.call_us == t0 + SVC_DEADLINE_US &&
           g_svc.call_a0 == 1u && g_svc.call_a1 == 0x80410b02u && g_svc.call_a2 == 0xabcu &&
           g_svc.call_sp == t->sp_init && g_svc.call_gp == t->gp_init &&
           g_svc.call_ra == SR_HOST_RETURN_PC,
           "service thread: at the deadline it calls the guest function on its own thread");

    g_svc.stop = 1;
    sched_service_kick(g_svc.uid);
    sched_delay_current(1000u);
    g_svc.listed = 0;
    sched_visit_threadman_ids(SR_TMID_THREAD, svc_visit, &g_svc.listed);
    expect(g_svc.body_returned && tcb_by_uid(g_svc.uid) == NULL && g_svc.listed == 0 &&
           g_svc.calls == 1,
           "service thread: when its body returns the thread exits and is deleted");
    g_svc.done = 1;
}

static int svc_stop(void) { return g_svc.done; }

static void test_service_thread_waits_calls_and_ends(void) {
    reset_sched();
    begin_clock_fixture(1, 1000u);   /* paced on the test clock: a wait ends exactly at its deadline */
    memset(&g_svc, 0, sizeof(g_svc));
    g_cpu_store.r[28] = 0x002d8000u;
    g_test_body = svc_main_body;
    sr_sched_stop_requested = svc_stop;
    sched_run(SVC_MAIN_ENTRY, 0u, 0u);
    sr_sched_stop_requested = NULL;
    s_host_ns_fn = NULL;
    expect(g_svc.done, "service thread: the cell ran to its end");
}

/* ---- fast forward (recomp.h) ----------------------------------------------------------- */

static void ff_reset(void) {
    s_ff_speed = 1u;
    s_ff_host_anchor_ns = 0u;
    s_ff_pace_anchor_ns = 0u;
    s_ff_epoch = 0u;
    ace_ff_hold(0);
    if (ace_ff_requested()) ace_ff_toggle();
}

/* The second thread has higher priority. It must not steal the first wake
 * when the two deadlines straddle the edge by less than a dispatch slice. */
static void test_idle_edge_order(void) {
    for (int det = 0; det <= 1; det++) {
        reset_sched();
        begin_clock_fixture(0, 0);
        s_det_clock = det;
        s_det_slice_us = 100u;
        s_vtime_us = 16600u;
        s_vbl_next_us = 16683u;
        int early = mk(0x234u, TH_WAIT_DELAY, 32);
        int late = mk(0x235u, TH_WAIT_DELAY, 16);
        s_tcb[early].wake = 16682u;
        s_tcb[late].wake = 16684u;
        s_cur = -1;
        sched_idle_wait();
        scheduler_service_pending();
        expect(pick_next() == early && s_vtime_us == 16682u && !s_vbl_count,
               "#6101 weaker thread alone is due one us before the edge");
        s_tcb[early].state = TH_DORMANT;
        sched_idle_wait();
        scheduler_service_pending();
        expect(pick_next() < 0 && s_vtime_us == 16683u && s_vbl_count == 1u,
               "#6101 edge runs before the stronger thread");
        sched_idle_wait();
        scheduler_service_pending();
        expect(pick_next() == late && s_vtime_us == 16684u && s_vbl_count == 1u,
               "#6101 stronger thread runs one us later");
    }
    s_det_clock = 0;
    s_host_ns_fn = NULL;
}

static void edge_guest(CpuState *cpu) {
    sched_delay_current(16683u);
    expect(s_vtime_us == 16683u && s_vbl_count == 1u && g_test_vcount == 1u,
           "#6101 VBLANK delivered once before an equal deadline resumes");
    /* Some work before the two-period wait. The paced clock samples
     * the controlled host, even in fast forward. */
    g_test_host_ns += 1000000u;
    sr_yield(cpu);
    expect(s_vtime_us > 16683u && s_vtime_us < 33366u, "#6101 work consumes part of a period");
    sched_delay_current(50051u - s_vtime_us);
    expect(s_vtime_us == 50051u && s_vbl_count == 3u && g_test_vcount == 3u &&
           s_vbl_next_us == 66733u && !s_pending_vblanks,
           "#6101 two more periods including carry, then one us to the deadline");
}

static void test_idle_edge_cadence(void) {
    for (int mode = 0; mode < 4; mode++) {
        reset_sched();
        ff_reset();
        begin_clock_fixture(mode >= 2, 0u);
        s_det_clock = mode == 1;
        s_vbl_next_ns = 16683333u;
        s_vbl_next_us = 16683u;
        s_vbl_event_period_rem = s_vbl_period_rem = 20000u;
        int saved = g_ace_on;
        g_ace_on = mode == 3;
        ace_ff_hold(g_ace_on);
        g_test_body = edge_guest;
        expect(sched_run(END_ENTRY, 0u, 0u) == 0 && s_vbl_count >= 3u,
               "#6101 edge guest completed");
        if (mode == 3) expect(sched_fast_forward_on(), "#6101 paced fast forward active");
        g_ace_on = saved;
    }
    ff_reset();
    s_det_clock = 0;
    s_host_ns_fn = NULL;
}

/* The keys change nothing in an Authentic run or on the turbo clock. In an Enhanced or Ace run
 * on the paced clock, guest time runs SCHED_FAST_FORWARD_SPEED times the host clock from the
 * VBLANK that applies it, continuous across each change, VBLANK waits take that share of host
 * time, and the pause and a released key bring it back to the host rate. */
static void test_fast_forward_paces_the_guest_clock(void) {
    const int ace_was = g_ace_on;
    reset_sched();
    ff_reset();
    begin_clock_fixture(1, 0u);
    disable_vblank_sources();
    s_det_clock = 0;
    s_pause_active = 0;

    g_ace_on = 0;
    ace_ff_hold(1);
    ace_ff_toggle();
    set_host_us(1000u);
    vblank_pace();
    expect(!sched_fast_forward_on() && sched_fast_forward_epoch() == 0u,
           "fast forward: an Authentic run ignores the hold and the toggle");
    expect(pace_ns() == g_test_host_ns,
           "fast forward: never used, the paced clock is the host clock exactly");
    ace_ff_toggle();
    ace_ff_hold(0);

    g_ace_on = 1;
    vblank_pace();
    expect(!sched_fast_forward_on(), "fast forward: no key, no fast forward in an Ace run");

    /* Hold: applied at the next VBLANK, which then waits a third of the host time. */
    const uint64_t deadline = s_vbl_next_ns;
    const uint64_t host_at_switch = g_test_host_ns;
    ace_ff_hold(1);
    vblank_pace();
    expect(sched_fast_forward_on() && sched_fast_forward_epoch() == 1u,
           "fast forward: the hold starts it at the next VBLANK");
    expect(s_ff_pace_anchor_ns == host_at_switch,
           "fast forward: guest time is continuous where it starts");
    expect(g_test_host_ns - host_at_switch ==
               1u + (deadline - host_at_switch - 1u) / SCHED_FAST_FORWARD_SPEED,
           "fast forward: the VBLANK wait takes the fast-forward share of host time");
    const uint64_t p0 = pace_ns();
    const uint64_t h0 = g_test_host_ns;
    g_test_host_ns = h0 + 3000000u;
    expect(pace_ns() - p0 == 3000000u * SCHED_FAST_FORWARD_SPEED,
           "fast forward: 3 ms of host time is SCHED_FAST_FORWARD_SPEED times that of guest time");
    vtime_refresh();
    expect(s_vtime_us == (pace_ns() - s_clock_epoch_ns) / 1000u,
           "fast forward: guest virtual time samples the paced clock");

    /* The pause runs at the host rate: its entry drops to speed 1 where guest time stands, and
     * its exit shifts the anchors by the host interval, so no guest time passes while paused. */
    const uint64_t p_pause = pace_ns();
    const uint64_t vtime_pause = host_us();
    const uint64_t t0 = sched_pause_begin();
    expect(!sched_fast_forward_on(), "fast forward: off while paused");
    expect(s_ff_pace_anchor_ns == p_pause, "fast forward: guest time is continuous into the pause");
    g_test_host_ns += 2000000u;
    sched_pause_end(t0, SR_PAUSE_EXIT_RESUME);
    expect(host_us() == vtime_pause, "fast forward: no guest time passes while paused");

    /* Released, then the toggle: a second start counts. */
    ace_ff_hold(0);
    vblank_pace();
    expect(!sched_fast_forward_on(), "fast forward: releasing the hold stops it");
    ace_ff_toggle();
    vblank_pace();
    expect(sched_fast_forward_on() && sched_fast_forward_epoch() == 2u,
           "fast forward: the toggle starts it again");
    /* In an online room the game runs at a PSP's speed (#5841). */
    ace_online_room(1);
    vblank_pace();
    expect(!sched_fast_forward_on(), "fast forward: joining an online room stops it");
    ace_online_room(0);
    vblank_pace();
    expect(sched_fast_forward_on() && sched_fast_forward_epoch() == 3u,
           "fast forward: the toggle that was on works again after the room");
    ace_ff_toggle();
    vblank_pace();
    expect(!sched_fast_forward_on(), "fast forward: the toggle stops it");

    /* A run on the deterministic clock has no paced clock, so its VBLANK returns where the turbo
     * clock's does (below); the gate's own deterministic term refuses it even on a paced clock. */
    reset_sched();
    ff_reset();
    begin_clock_fixture(1, 0u);
    disable_vblank_sources();
    s_det_clock = 1;
    ace_ff_hold(1);
    vblank_pace();
    expect(!sched_fast_forward_on() && sched_fast_forward_epoch() == 0u,
           "fast forward: the deterministic clock ignores the hold");
    s_det_clock = 0;

    /* The turbo clock never fast forwards: the VBLANK returns before the paced clock. */
    reset_sched();
    ff_reset();
    begin_clock_fixture(0, 0u);
    disable_vblank_sources();
    ace_ff_hold(1);
    vblank_pace();
    expect(!sched_fast_forward_on(), "fast forward: the turbo clock ignores the hold");

    ff_reset();
    s_host_ns_fn = NULL;
    g_ace_on = ace_was;
}

/* #2579: SR_FAST_FORWARD_SPEED chooses the speed the keys turn on, 2 to 8, and 3 without it. Guest
 * time is continuous where it starts and stops, whatever the speed; an Authentic run and the
 * deterministic and turbo clocks have none; automatic loading speed keeps its own.
 * MUTANT: use SCHED_FAST_FORWARD_SPEED in vblank_pace -- every speed but 3 fails.
 * MUTANT: do not clamp -- 1, 9 and -4 run at those speeds. */
static void test_fast_forward_speed_is_a_setting(void) {
    static const struct { const char *text; int number; uint32_t speed; } cells[] = {
        {NULL, 1, 3u}, {"", 1, 3u}, {"2", 1, 2u}, {"5", 1, 5u}, {"8", 1, 8u}, {"1", 1, 2u},
        {"0", 1, 2u}, {"-4", 1, 2u}, {"9", 1, 8u}, {"99999999999999999999", 1, 8u},
        {"fast", 0, 3u}, {"4x", 0, 3u},
    };
    const int ace_was = g_ace_on;
    for (size_t i = 0; i < sizeof cells / sizeof cells[0]; i++) {
        uint32_t speed = 0u;
        expect(sched_ff_speed_parse(cells[i].text, &speed) == cells[i].number &&
                   speed == cells[i].speed,
               "fast-forward speed: a number goes to the nearest of 2 to 8, anything else to 3");
        pause_test_set_env("SR_FAST_FORWARD_SPEED", cells[i].text);
        sched_ff_setup();
        pause_test_set_env("SR_FAST_FORWARD_SPEED", NULL);
        expect(s_ff_setting == cells[i].speed, "fast-forward speed: read from the environment");

        reset_sched();
        ff_reset();
        begin_clock_fixture(1, 0u);
        disable_vblank_sources();
        s_det_clock = 0;
        g_ace_on = 1;
        set_host_us(1000u);
        ace_ff_hold(1);
        const uint64_t before = pace_ns();
        s_vbl_next_ns = 0u;                 /* overdue: no wait at the switch */
        vblank_pace();
        expect(sched_fast_forward_speed() == speed && pace_ns() == before,
               "fast-forward speed: guest time is continuous where it starts");
        g_test_host_ns += 7000000u;
        expect(pace_ns() == before + 7000000ull * speed,
               "fast-forward speed: guest time runs that many times the host clock");
        const uint64_t at_stop = pace_ns();
        ace_ff_hold(0);
        s_vbl_next_ns = 0u;
        vblank_pace();
        expect(sched_fast_forward_speed() == 1u && pace_ns() == at_stop,
               "fast-forward speed: guest time is continuous where it stops");
    }

    s_ff_setting = 5u;
    for (int i = 0; i < 3; i++) {           /* Authentic, the deterministic clock, the turbo clock */
        reset_sched();
        ff_reset();
        begin_clock_fixture(i != 2, 0u);
        disable_vblank_sources();
        g_ace_on = i != 0;
        s_det_clock = i == 1;
        ace_ff_hold(1);
        vblank_pace();
        expect(sched_fast_forward_speed() == 1u,
               "fast-forward speed: none in Authentic or on the deterministic or turbo clock");
        s_det_clock = 0;
    }
    ff_reset();
    s_ff_setting = SCHED_FAST_FORWARD_SPEED;
    s_host_ns_fn = NULL;
    g_ace_on = ace_was;
}

/* ---- the pace on a screen near 60 Hz (#5856, #4298) ------------------------------------------
 * A made-up screen on the test clock: it refreshes every period_ns, shows the next picture of a
 * FIFO queue at each refresh and has room for two waiting ones, or as many as screen.room says. It can
 * hold each picture for hold_ns first (a compositor, or a GPU still at work); a held picture keeps
 * its place in the queue. One that finds no room is dropped, as a present that never waits is. The game hands a picture over up to 1.5 ms after each
 * VBLANK, and each one's time on the screen is noticed up to 0.3 ms late. */
typedef struct {
    double   period_ns, next_ns;
    double   variable_min_ns;       /* above 0: a picture is shown when it comes, this far apart */
    double   hold_ns;               /* a picture is ready for a refresh this long after it came */
    uint64_t queue[4];              /* when each waiting picture was handed over */
    unsigned waiting, steps;        /* steps: refreshes one picture should stay */
    unsigned stayed;                /* refreshes of the picture on the screen so far */
    unsigned uneven, dropped;       /* pictures that stayed longer or shorter; not shown */
    int      counting;
    SrScreen screen;
    SrShown  shown[32];
    unsigned shown_n;
    uint32_t rng;
    double   audio_rate;
    double   slow_ns;               /* the next picture shown is ready this much later, once */
    uint64_t late_ns;               /* the next picture comes this much later, once */
    unsigned every, vblank;         /* every above 1: a new picture at every so many VBLANKs */
    double   waited_ns;             /* from hand-over to screen, summed over waited_n pictures */
    unsigned waited_n;
} FakeScreen;
static FakeScreen g_screen;

static uint64_t screen_random(uint64_t below) {
    g_screen.rng = g_screen.rng * 1664525u + 1013904223u;
    return (uint64_t)(g_screen.rng >> 8) % below;
}

static void screen_put(uint64_t queued, double shown) {
    if (g_screen.shown_n < 32u)
        g_screen.shown[g_screen.shown_n++] = (SrShown){ queued, (uint64_t)shown + screen_random(300000u) };
}

static void screen_run_to(uint64_t now) {
    if (g_screen.variable_min_ns > 0.0) return;
    for (; g_screen.next_ns <= (double)now; g_screen.next_ns += g_screen.period_ns) {
        if (!g_screen.waiting || (double)g_screen.queue[0] + g_screen.hold_ns + g_screen.slow_ns > g_screen.next_ns) {
            g_screen.stayed++;
            continue;
        }
        if (g_screen.counting && g_screen.stayed != g_screen.steps) g_screen.uneven++;
        g_screen.stayed = 1u;
        screen_put(g_screen.queue[0], g_screen.next_ns);
        g_screen.waited_ns += g_screen.next_ns - (double)g_screen.queue[0];
        g_screen.waited_n++;
        g_screen.slow_ns = 0.0;
        g_screen.waiting--;
        memmove(g_screen.queue, g_screen.queue + 1, g_screen.waiting * sizeof(g_screen.queue[0]));
    }
}

static void screen_present(uint64_t now) {
    screen_run_to(now);
    if (g_screen.variable_min_ns > 0.0) {
        const double at = (double)now > g_screen.next_ns ? (double)now : g_screen.next_ns;
        screen_put(now, at);
        g_screen.next_ns = at + g_screen.variable_min_ns;
    } else if (g_screen.waiting < g_screen.screen.room) {
        g_screen.queue[g_screen.waiting++] = now;
    } else if (g_screen.counting) {
        g_screen.dropped++;
    }
}

static unsigned screen_take(SrShown *out, unsigned cap, SrScreen *screen) {
    const unsigned n = g_screen.shown_n < cap ? g_screen.shown_n : cap;
    memcpy(out, g_screen.shown, n * sizeof(*out));
    g_screen.shown_n -= n;
    memmove(g_screen.shown, g_screen.shown + n, g_screen.shown_n * sizeof(*out));
    *screen = g_screen.screen;
    return n;
}

static void screen_audio_rate(double rate) { g_screen.audio_rate = rate; }

static double g_queue_frames, g_queue_min, g_queue_max;   /* a sound queue in and out by the clocks */

/* `seconds` of guest time, one VBLANK and one picture at a time. */
static void screen_play(unsigned seconds) {
    const uint64_t end = s_vtime_us + (uint64_t)seconds * 1000000u;
    while (s_vtime_us < end) {
        const uint64_t host = g_test_host_ns, guest = s_vtime_us;
        const uint64_t due = s_vbl_next_us;
        vblank_pace();
        /* After a picture that is late by more than a period the pacer catches up without a wait. */
        if (s_ff_speed == 1u && g_test_host_ns != host && s_vtime_us < due) expect(0, "screen: every wait reaches its VBLANK");
        s_pending_vblanks = 0u;
        g_test_host_ns += screen_random(1500000u) + g_screen.late_ns;
        g_screen.late_ns = 0u;
        if (g_screen.every < 2u || g_screen.vblank++ % g_screen.every == 0u) screen_present(g_test_host_ns);
        vtime_refresh();
        /* The rate as the output keeps it, in whole Hz (audio_sdl3.c). */
        const double hz = (double)(int)(g_screen.audio_rate * 44100.0 + 0.5);
        g_queue_frames += (double)(s_vtime_us - guest) * 44100.0 / 1e6 -
                          (double)(g_test_host_ns - host) * hz / 1e9;
        if (g_queue_frames < g_queue_min) g_queue_min = g_queue_frames;
        if (g_queue_frames > g_queue_max) g_queue_max = g_queue_frames;
    }
}

static SrPauseHost g_screen_host;

static void screen_begin(double hz, double named_hz, unsigned steps, double phase, int ace) {
    reset_sched();
    ff_reset();
    begin_clock_fixture(1, 1000000u);
    s_clock_epoch_ns = s_vbl_next_ns = g_test_host_ns;
    s_det_clock = 0;
    s_pace_period3 = PACE_PSP_PERIOD3;
    s_pace_follows = 0;
    memset(&s_screen, 0, sizeof(s_screen));
    memset(&g_screen, 0, sizeof(g_screen));
    g_screen.period_ns = 1e9 / hz;
    g_screen.next_ns = (double)g_test_host_ns + phase * g_screen.period_ns;
    g_screen.steps = steps;
    g_screen.rng = 0x5856u;
    g_screen.audio_rate = 1.0;
    g_screen.screen = (SrScreen){ (uint64_t)(1e9 / named_hz), 1u, 2u };
    g_screen_host = (SrPauseHost){ .take_shown = screen_take, .audio_rate = screen_audio_rate };
    sr_sched_pause_host = &g_screen_host;
    g_queue_frames = g_queue_min = g_queue_max = 0.0;
    g_ace_on = ace;
}

static void screen_end(int ace_was) {
    sr_sched_pause_host = NULL;
    s_pace_period3 = PACE_PSP_PERIOD3;
    s_pace_follows = 0;
    memset(&s_screen, 0, sizeof(s_screen));
    ff_reset();
    s_host_ns_fn = NULL;
    g_ace_on = ace_was;
}

/* Ten minutes on each screen, the first 20 seconds of them not counted, wherever the first refresh
 * falls. A followed screen shows every picture for the same number of refreshes and the sound queue
 * stays level; at the PSP's rate, as in an Authentic run, about 35 pictures of a 60 Hz screen stay
 * twice as long.
 * MUTANT: return PACE_PSP_PERIOD3 from screen_pace_period3 -- 35 uneven pictures at 60 Hz.
 * MUTANT: leave m->lean at 0 -- thousands of uneven pictures at 120 Hz in one phase of the four. */
static void test_pace_follows_a_screen_near_the_psps_rate(void) {
    static const struct { double hz, named; unsigned steps; int ace, follows; } cases[] = {
        { 60.0, 60.0, 1, 1, 1 },     { 120.0, 120.0, 2, 1, 1 },   { 240.0, 240.0, 4, 1, 1 },
        { 59.99, 60.0, 1, 1, 1 },    { 60.0, 59.94, 1, 1, 1 },    { 119.95, 120.0, 2, 1, 1 },
        { 59.0, 59.0, 1, 1, 0 },     { 61.0, 61.0, 1, 1, 0 },     { 144.0, 144.0, 2, 1, 0 },
        { 60000.0 / 1001.0, 60.0, 1, 1, 0 }, { 60.0, 60.0, 1, 0, 0 },
    };
    const int ace_was = g_ace_on;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        for (unsigned p = 0; p < 4u; p++) {
            char what[160];
            screen_begin(cases[i].hz, cases[i].named, cases[i].steps, (double)p / 4.0 + 0.01, cases[i].ace);
            screen_play(20u);
            g_screen.counting = 1;
            const uint64_t host = g_test_host_ns, guest = s_vtime_us;
            g_queue_min = g_queue_max = g_queue_frames;
            screen_play(600u);
            const double rate = (double)(s_vtime_us - guest) * 1000.0 / (double)(g_test_host_ns - host);
            const double want = cases[i].follows
                ? cases[i].hz / cases[i].steps / (60000.0 / 1001.0) : 1.0;
            snprintf(what, sizeof what, "screen %.2f Hz (ace %d, phase %u): %u uneven, %u dropped, rate %.7f "
                     "(want %.7f), sound queue %.0f to %.0f", cases[i].hz, cases[i].ace, p, g_screen.uneven,
                     g_screen.dropped, rate, want, g_queue_min, g_queue_max);
            printf("%s\n", what);
            expect(rate > want - 0.00002 && rate < want + 0.00002, what);
            expect(g_queue_max - g_queue_min < 1000.0, what);
            if (cases[i].follows) expect(g_screen.uneven == 0u && g_screen.dropped == 0u, what);
            else expect(s_pace_period3 == PACE_PSP_PERIOD3 && !s_pace_follows && pace_ns() == g_test_host_ns, what);
            if (!cases[i].ace) expect(g_screen.uneven >= 33u, what);
        }
    }
    screen_end(ace_was);
}

/* What ends the pace that follows the screen, each without a jump of guest time: another screen, no
 * screen to pace by (VSync off, a recording), fast forward, a room, a rate that turns variable. A
 * pause and the host times other code asks for stay exact while it is followed. */
static void test_pace_leaves_the_screen_without_a_jump(void) {
    const int ace_was = g_ace_on;
    pause_test_set_env("SR_ADHOC_ENABLED", NULL);
    screen_begin(60.0, 60.0, 1u, 0.3, 1);
    screen_play(3u);
    expect(!s_pace_follows, "screen: the PSP's rate until the screen is measured");
    screen_play(60u);
    expect(s_pace_follows && g_screen.audio_rate > 1.0005,
           "screen: a 60 Hz screen is followed, and the sound with it");
    expect(sched_vblank_period_ns() == s_pace_period3 / 3u, "screen: the presenter's and the pad's period");

    /* A wait for guest time ends at it, not before and not a microsecond of guest time later. */
    for (unsigned us = 1u; us < 40000u; us += 777u) {
        const uint64_t target = host_us() + us;
        sleep_until_us(target);
        if (host_us() != target) expect(0, "screen: a wait ends at its guest time");
    }
    s_vbl_latch_ns = g_test_host_ns;
    const uint64_t deadline = sched_vblank_deadline_ns(), before_ns = g_test_host_ns;
    g_test_host_ns = deadline;
    expect(deadline > before_ns && host_us() >= s_vbl_next_us, "screen: the next VBLANK's host time");

    /* The preemption timer's deadline is a host time, and it moves with the rate.
     * MUTANT: drop sched_preempt_timer_rearm() from pace_set_period -- it keeps the old rate's. */
    s_preempt_timer_mode = SCHED_PREEMPT_TIMER_MANUAL;
    s_preempt_timer_at_ns = s_preempt_timer_published = UINT64_MAX;
    s_cur = mk(0x3a0u, TH_RUNNING, 32);
    const int waiter = mk(0x3a1u, TH_WAIT_DELAY, 16);
    s_tcb[waiter].wake = host_us() + 1000000u;
    sched_preempt_timer_arm();
    const uint64_t at_screens_rate = s_preempt_timer_at_ns;
    const uint32_t screens = s_pace_period3;
    pace_set_period(PACE_PSP_PERIOD3, 0);
    expect(s_preempt_timer_at_ns > at_screens_rate + 400000u &&
               s_preempt_timer_at_ns == sched_preempt_timer_host_ns(s_tcb[waiter].wake),
           "screen: the preemption timer's deadline moves with the rate");
    pace_set_period(screens, 1);
    s_preempt_timer_mode = SCHED_PREEMPT_TIMER_OFF;
    s_preempt_timer_at_ns = s_preempt_timer_published = UINT64_MAX;
    s_cur = -1;
    s_ntcb = 0;

    /* A pause takes no guest time, however long. */
    const uint64_t paused_at = pace_ns() - s_clock_epoch_ns;
    const uint64_t t0 = sched_pause_begin();
    g_test_host_ns += 7777777777ull;
    sched_pause_end(t0, SR_PAUSE_EXIT_RESUME);
    expect(pace_ns() - s_clock_epoch_ns == paused_at, "screen: no guest time passes while paused");
    screen_run_to(g_test_host_ns);

    /* Fast forward runs from the PSP's rate; the screen is followed again after it. */
    ace_ff_hold(1);
    screen_play(1u);
    expect(sched_fast_forward_on() && s_pace_period3 == PACE_PSP_PERIOD3 && g_screen.audio_rate == 1.0,
           "screen: fast forward keeps the PSP's period");
    ace_ff_hold(0);
    screen_play(10u);
    expect(s_pace_follows, "screen: followed again after fast forward");

    pause_test_set_env("SR_ADHOC_ENABLED", "1");
    screen_play(1u);
    expect(s_pace_period3 == PACE_PSP_PERIOD3 && g_screen.audio_rate == 1.0,
           "screen: a room keeps the PSP's rate on both sides");
    pause_test_set_env("SR_ADHOC_ENABLED", NULL);
    screen_play(1u);
    expect(s_pace_follows, "screen: followed without a room");

    /* The window moves to another screen: measured anew, guest time where it stood. */
    g_screen.screen.epoch++;
    const uint64_t at_change = pace_ns();
    pace_follow_screen();
    expect(!s_pace_follows && pace_ns() == at_change,
           "screen: another screen starts from the PSP's rate, without a jump");
    screen_play(3u);
    expect(!s_pace_follows, "screen: and is measured before it is followed");
    screen_play(3u);
    expect(s_pace_follows, "screen: then followed");

    const SrScreen screen = g_screen.screen;
    g_screen.screen.period_ns = 0u;
    pace_follow_screen();
    expect(!s_pace_follows, "screen: none to pace by, the PSP's rate");
    g_screen.screen = screen;

    /* The followed screen turns variable: it now shows what the pace gives it. */
    screen_play(6u);
    expect(s_pace_follows, "screen: followed before it turns variable");
    g_screen.variable_min_ns = 1e9 / 120.0;
    g_screen.next_ns = (double)g_test_host_ns;
    unsigned left = 0u;
    for (unsigned s = 0u; s < 120u; s++) {
        screen_play(1u);
        if (s >= 12u && s_pace_follows) left++;
    }
    expect(left == 0u, "screen: a variable rate is left for the PSP's");

    /* The same behind a pause, so that no picture off the line gives it away: the screen then seems
     * to run at the pace, which leans on after itself.
     * MUTANT: drop the SCREEN_MOVED test in screen_measure
     * -- followed for one fit, four seconds, longer. */
    screen_begin(60.0, 60.0, 1u, 0.3, 1);
    screen_play(60u);
    expect(s_pace_follows, "screen: followed before the pause it turns variable in");
    const uint64_t t1 = sched_pause_begin();
    g_test_host_ns += 1000000000ull;
    sched_pause_end(t1, SR_PAUSE_EXIT_RESUME);
    screen_run_to(g_test_host_ns);
    g_screen.variable_min_ns = 1e9 / 120.0;
    g_screen.next_ns = (double)g_test_host_ns;
    unsigned until = 0u;
    for (unsigned s = 1u; s <= 60u; s++) {
        screen_play(1u);
        if (s_pace_follows) until = s;
    }
    printf("screen: a rate that turns variable in a pause is followed for %u s more\n", until);
    expect(until <= 10u, "screen: a rate that turns variable in a pause is left for the PSP's");

    /* A variable screen from the start, whichever rate its mode names. */
    static const double named[] = { 60.0, 120.0, 144.0, 165.0, 240.0 };
    for (size_t i = 0; i < sizeof named / sizeof named[0]; i++) {
        screen_begin(named[i], named[i], 1u, 0.3, 1);
        g_screen.variable_min_ns = 1e9 / (named[i] > 60.0 ? named[i] : 75.0);
        for (unsigned s = 0u; s < 60u; s++) {
            screen_play(1u);
            expect(!s_pace_follows, "screen: a variable rate is never followed");
        }
    }
    screen_end(ace_was);
}

/* The mean time from hand-over to screen over the next ten seconds, in milliseconds. */
static double screen_mean_wait_ms(void) {
    g_screen.waited_ns = 0.0;
    g_screen.waited_n = 0u;
    screen_play(10u);
    return g_screen.waited_n ? g_screen.waited_ns / 1e6 / (double)g_screen.waited_n : 1e9;
}

/* How long pictures wait for the screen: two thirds of a refresh, and a refresh too many, from an
 * unlucky start or one late picture, is worked off without another uneven picture.
 * MUTANT: take `whole` out of screen_fit -- 27.6 ms on a 60 Hz screen to the end of the run. */
static void test_pace_works_off_a_refresh_too_many(void) {
    static const struct { double hz, named; unsigned steps; double most_ms; } cases[] = {
        { 60.0, 60.0, 1u, 13.0 }, { 59.99, 60.0, 1u, 13.0 }, { 120.0, 120.0, 2u, 6.5 },
    };
    static const uint64_t late[] = { 0u, 12000000u, 25000000u, 40000000u };
    const int ace_was = g_ace_on;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        for (unsigned p = 0; p < 4u; p++) {
            for (size_t l = 0; l < sizeof late / sizeof late[0]; l++) {
                char what[200];
                screen_begin(cases[i].hz, cases[i].named, cases[i].steps, (double)p / 4.0 + 0.01, 1);
                screen_play(50u);
                const double before = screen_mean_wait_ms();
                g_screen.counting = 1;
                g_screen.late_ns = late[l];
                const double hit = screen_mean_wait_ms();
                screen_play(40u);
                const double after = screen_mean_wait_ms();
                snprintf(what, sizeof what, "screen %.2f Hz (phase %u, one picture %.0f ms late): waits %.1f ms, "
                         "then %.1f, then %.1f; %u uneven, %u dropped", cases[i].hz, p, (double)late[l] / 1e6,
                         before, hit, after, g_screen.uneven, g_screen.dropped);
                printf("%s\n", what);
                expect(before < cases[i].most_ms && after < cases[i].most_ms, what);
                expect(late[l] ? g_screen.uneven + g_screen.dropped <= 4u
                               : g_screen.uneven == 0u && g_screen.dropped == 0u, what);
            }
        }
    }
    screen_end(ace_was);
}

/* A screen that holds every picture for most of a refresh or longer: its shortest wait is learned
 * with two missed refreshes and kept for ten minutes. The pace does not try again every half minute, a
 * late picture later is still worked off, and a game with a picture every second VBLANK never
 * misses. Where a missed refresh needs more room than the queue has, pictures are dropped until the
 * pace is off that wait again, but never after it.
 * MUTANT: never set m->least -- an uneven picture about every 20 seconds.
 * MUTANT: drop the `every` case in screen_measure -- uneven pictures in the 30 a second game.
 * MUTANT: always aim SCREEN_AHEAD above m->least -- thousands dropped at 1.3 refreshes, room for 2.
 * MUTANT: count the whole refreshes in screen_fit from all pictures since the last fit -- pictures
 * dropped for good at 0.8 refreshes with room for 2. */
static void test_pace_learns_how_long_a_screen_holds_a_picture(void) {
    static const struct { double hold; unsigned room, every, learned; } cases[] = {
        { 0.6, 2u, 1u, 3u }, { 0.8, 2u, 1u, 2u }, { 1.0, 2u, 1u, 10u }, { 1.3, 2u, 1u, 10u }, { 1.0, 2u, 2u, 0u },
        { 0.8, 3u, 1u, 2u }, { 1.0, 3u, 1u, 2u }, { 1.3, 3u, 1u, 2u }, { 2.0, 3u, 1u, 10u }, { 2.0, 4u, 1u, 2u },
    };
    const int ace_was = g_ace_on;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        for (unsigned p = 0; p < 4u; p++) {
            char what[240];
            screen_begin(60.0, 60.0, cases[i].every, (double)p / 4.0 + 0.01, 1);
            g_screen.hold_ns = cases[i].hold * g_screen.period_ns;
            g_screen.screen.room = cases[i].room;
            g_screen.every = cases[i].every;
            screen_play(20u);
            g_screen.counting = 1;
            screen_play(100u);
            const unsigned learned = g_screen.uneven, dropped = g_screen.dropped;
            screen_play(480u);
            const unsigned later = g_screen.uneven - learned + g_screen.dropped - dropped;
            /* The first try without the least wait falls in here. */
            g_screen.uneven = g_screen.dropped = 0u;
            screen_play(90u);
            const unsigned tried = g_screen.uneven;
            const double before = screen_mean_wait_ms();
            g_screen.uneven = g_screen.dropped = 0u;
            g_screen.late_ns = cases[i].every == 1u ? 14000000u : 0u;
            screen_play(60u);
            const double after = screen_mean_wait_ms();
            snprintf(what, sizeof what, "screen that holds a picture %.1f refreshes, room for %u (phase %u, every %u): "
                     "%u uneven, %u dropped, then %u in 8 minutes, %u at a new try, waits %.1f ms, after a late one %.1f; "
                     "%u uneven, %u dropped for it",
                     cases[i].hold, cases[i].room, p, cases[i].every, learned, dropped, later, tried, before,
                     after, g_screen.uneven, g_screen.dropped);
            printf("%s\n", what);
            expect(later == 0u && learned <= cases[i].learned && dropped <= learned, what);
            if (cases[i].learned <= 3u) expect(dropped == 0u, what);
            expect(tried <= (cases[i].learned > 3u ? 40u : cases[i].every == 1u ? 1u : 0u), what);
            expect(before < (cases[i].hold + 0.85) * 1000.0 / 60.0 && after < before + 1.5, what);
            /* A refresh more than the queue has room for ends in a dropped picture as well. */
            expect(g_screen.uneven <= (cases[i].learned > 3u ? 5u : cases[i].every == 1u ? 2u : 0u) &&
                       g_screen.dropped <= (cases[i].learned > 3u ? 5u : 1u), what);
        }
    }
    screen_end(ace_was);
}

/* The next `minutes` have no uneven or dropped picture, and then pictures wait as on a fast screen. */
static void screen_expect_as_new(unsigned minutes, const char *after) {
    char what[200];
    g_screen.uneven = g_screen.dropped = 0u;
    screen_play(minutes * 60u);
    const double wait = screen_mean_wait_ms();
    snprintf(what, sizeof what, "screen with room for %u, %u minutes after %s: waits %.1f ms, %u uneven, %u dropped",
             g_screen.screen.room, minutes, after, wait, g_screen.uneven, g_screen.dropped);
    printf("%s\n", what);
    expect(wait < 13.0 && !g_screen.uneven && !g_screen.dropped, what);
}

/* Two pictures the GPU was slow with while one refresh too many is worked off say nothing of the
 * screen either, and the wait comes down as before. */
static void test_pace_takes_no_slow_picture_for_the_screen(void) {
    const int ace_was = g_ace_on;
    screen_begin(60.0, 60.0, 1u, 0.3, 1);
    screen_play(60u);
    g_screen.late_ns = 12000000u;
    screen_play(5u);
    g_screen.slow_ns = 2.0 * g_screen.period_ns;
    screen_play(9u);
    g_screen.slow_ns = 2.5 * g_screen.period_ns;
    screen_play(62u);
    const double wait = screen_mean_wait_ms();
    expect(s_screen.least == 0.0 && wait < 13.0, "screen: two slow pictures while a refresh is worked off");
    screen_end(ace_was);
}

/* A picture that waited `wait` refreshes, shown `refreshes` after the one before it. */
static void screen_watch(ScreenMeter *m, double wait, uint64_t refreshes) {
    const uint64_t shown = m->pic[m->n - 1u].shown_ns + refreshes * 16666667u;
    const SrShown pic = { shown - (uint64_t)(wait * 16666667.0), shown };
    screen_watch_wait(m, pic, refreshes);
    m->pic[m->n++] = pic;
}

/* Pictures shown one to a refresh, their waits getting shorter from `from` to `to`: 0.7 of a refresh
 * takes longer than SCREEN_SPAN_NS, so what was shown before that no longer counts. */
static void screen_watch_down(ScreenMeter *m, double from, double to) {
    for (double wait = from; wait > to; wait -= 0.0025) screen_watch(m, wait, 1u);
}

/* What counts as a missed refresh, and which two of them make a least wait.
 * MUTANT: drop the SCREEN_NOISE test of a missed wait, the SCREEN_SAME_WAIT test of two, the
 * SCREEN_MISS_NS test, or either of the two tests for a picture shown sooner -- one line each. */
static void test_pace_what_a_missed_refresh_says(void) {
    static ScreenMeter m;
    for (unsigned c = 0u; c < 5u; c++) {
        memset(&m, 0, sizeof(m));
        m.period_ns = 16666667.0;
        m.screen.room = 4u;
        m.pic[m.n++] = (SrShown){ 1000000000000ull, 1000000000000ull + 26666667ull };
        screen_watch_down(&m, 1.60, 1.505);
        if (c == 0u) {
            screen_watch(&m, 2.58, 2u);   /* 1.51 was shown in time just before: this one was slow */
            expect(m.missed == 0.0, "screen: sooner pictures before a slow one tell it from a missed refresh");
            continue;
        }
        screen_watch(&m, 2.50, 2u);
        expect(m.missed > 1.49 && m.missed < 1.51 && m.least == 0.0, "screen: one missed refresh is no least wait");
        if (c == 1u) {
            screen_watch_down(&m, 2.49, 1.805);
            screen_watch(&m, 2.80, 2u);
            expect(m.least == 0.0 && m.missed > 1.79, "screen: nor are two at different waits");
        } else if (c == 2u) {
            screen_watch_down(&m, 2.49, 1.505);
            m.missed_ns -= SCREEN_MISS_NS;
            screen_watch(&m, 2.50, 2u);
            expect(m.least == 0.0, "screen: nor two more than a minute apart");
        } else if (c == 3u) {
            screen_watch_down(&m, 2.49, 1.405);
            expect(m.missed == 0.0, "screen: a picture shown sooner disproves the missed wait");
        } else {
            screen_watch_down(&m, 2.49, 1.505);
            screen_watch(&m, 2.50, 2u);
            expect(m.least > 1.49 && m.least < 1.52, "screen: two at the same wait are the least wait");
            screen_watch(&m, 1.49, 1u);
            expect(m.least > 1.49, "screen: which a picture as soon as that does not change");
            screen_watch(&m, 1.40, 1u);
            expect(m.least == 0.0, "screen: and one shown sooner disproves");
        }
    }
}

/* What was slow for a while is not taken for the screen's own for good: pictures the GPU was slow
 * with, a scene too heavy for it, pictures the game handed over late, and another screen.
 * MUTANT: drop the retry in screen_measure -- a heavy scene's wait stays to the end of the run.
 * MUTANT: drop the test for a picture far below the soonest in screen_watch_wait
 * -- a late picture every five seconds is taken for the screen. */
static void test_pace_forgets_what_was_slow_for_a_while(void) {
    static const unsigned gaps[] = { 60u, 960u };
    static const double heavy[] = { 0.8, 1.3 };
    const int ace_was = g_ace_on;
    for (unsigned room = 2u; room <= 3u; room++) {
        for (size_t i = 0; i < 2u; i++) {
            /* A refresh too many, and while it is worked off a picture two refreshes late; twice. */
            screen_begin(60.0, 60.0, 1u, 0.26, 1);
            g_screen.screen.room = room;
            g_screen.counting = 1;
            screen_play(60u);
            for (unsigned pair = 0u; pair < 2u; pair++) {
                g_screen.late_ns = 12000000u;
                screen_play(5u);
                g_screen.slow_ns = 2.0 * g_screen.period_ns;
                screen_play(gaps[i]);
            }
            expect(s_screen.least == 0.0, "screen: two slow pictures are not the screen's least wait");
            screen_expect_as_new(1u, "two pairs of slow pictures");

            screen_begin(60.0, 60.0, 1u, 0.26, 1);
            g_screen.screen.room = room;
            g_screen.counting = 1;
            screen_play(60u);
            /* The second scene is over as soon as the first: only a try that fails puts the next off.
             * MUTANT: never set m->retry_after_ns back -- twenty minutes after the second. */
            for (unsigned scene = 0u; scene < 2u; scene++) {
                g_screen.hold_ns = heavy[i] * g_screen.period_ns;
                screen_play(90u);
                expect(s_screen.least > heavy[i] - 0.02 && s_screen.least < heavy[i] + 0.1,
                       "screen: a heavy scene's wait is learned");
                g_screen.hold_ns = 0.0;
                screen_expect_as_new(11u, "a heavy scene");
            }
        }
    }

    screen_begin(60.0, 60.0, 1u, 0.26, 1);
    screen_play(60u);
    for (unsigned n = 0u; n < 20u; n++) {
        g_screen.late_ns = 12000000u + screen_random(4000000u);
        screen_play(5u);
        expect(s_screen.least == 0.0, "screen: pictures that came late say nothing of the screen");
    }
    screen_play(50u);
    g_screen.counting = 1;
    screen_expect_as_new(1u, "a late picture every five seconds");

    /* MUTANT: keep m->missed or m->least in pace_follow_screen -- the old screen's wait goes along. */
    screen_begin(60.0, 60.0, 1u, 0.26, 1);
    g_screen.screen.room = 3u;
    g_screen.hold_ns = 1.3 * g_screen.period_ns;
    screen_play(120u);
    expect(s_screen.least > 1.2, "screen: the first screen's wait is learned");
    s_screen.missed = 1.3;
    g_screen.hold_ns = 0.0;
    g_screen.screen.epoch++;
    screen_play(1u);
    expect(s_screen.least == 0.0 && s_screen.missed == 0.0, "screen: another screen starts without it");
    screen_play(60u);
    g_screen.counting = 1;
    screen_expect_as_new(1u, "another screen");
    screen_end(ace_was);
}

/* A screen that holds every picture for good pays one missed refresh for each try without its least
 * wait, and the tries get rarer: after 10, 30 and 70 minutes.
 * MUTANT: leave m->retry_after_ns at ten minutes -- five tries in the hour. */
static void test_pace_tries_a_slow_screen_ever_less_often(void) {
    const int ace_was = g_ace_on;
    screen_begin(60.0, 60.0, 1u, 0.26, 1);
    g_screen.screen.room = 3u;
    g_screen.hold_ns = g_screen.period_ns;
    screen_play(120u);
    g_screen.counting = 1;
    screen_play(3600u);
    char what[120];
    snprintf(what, sizeof what, "screen that holds a picture for good: %u uneven, %u dropped in an hour",
             g_screen.uneven, g_screen.dropped);
    printf("%s\n", what);
    expect(g_screen.uneven == 2u && g_screen.dropped == 0u && s_screen.least > 0.9, what);
    screen_end(ace_was);
}

/* The lean can bring the followed period to exactly the PSP's. The log goes by whether the screen is
 * followed, not by the period.
 * MUTANT: take `period3 != PACE_PSP_PERIOD3` for `follows` in pace_set_period. */
static void test_pace_log_goes_by_the_screen_not_the_rate(void) {
    const int ace_was = g_ace_on;
    screen_begin(60.0, 60.0, 1u, 0.26, 1);
    screen_play(20u);
    expect(s_pace_follows, "screen: followed");
    pace_set_period(PACE_PSP_PERIOD3, 1);
    expect(s_pace_follows, "screen: still followed at a period that equals the PSP's");
    pace_set_period(PACE_PSP_PERIOD3, 0);
    expect(!s_pace_follows, "screen: not followed, at the same period");
    screen_end(ace_was);
}

/* The rate a mode names is 0.1 % off the screen's own here, so the refreshes of a long time without
 * pictures are miscounted: 16.7 s of it hide one. The count starts over, and the pace goes on.
 * MUTANT: drop the SCREEN_GAP_NS restart in screen_shown -- the next fit gives the screen up. */
static void test_pace_follows_on_after_a_long_gap(void) {
    const int ace_was = g_ace_on;
    screen_begin(60.0, 59.94, 1u, 0.3, 1);
    screen_play(30u);
    expect(s_pace_follows, "screen: followed before the gap");
    const uint64_t t0 = sched_pause_begin();
    g_test_host_ns += 16700000000ull;
    sched_pause_end(t0, SR_PAUSE_EXIT_RESUME);
    screen_run_to(g_test_host_ns);
    unsigned lost = 0u;
    for (unsigned s = 0u; s < 30u; s++) {
        screen_play(1u);
        if (!s_pace_follows) lost++;
    }
    expect(lost == 0u, "screen: and all the time after it");
    screen_end(ace_was);
}

/* S19 (#4657): the away hold of #4515 with fast forward on. Both lifecycle edges come in one poll
 * while guest time runs SCHED_FAST_FORWARD_SPEED times the host clock. The guest clock stands where
 * the game left it, not the time away times the speed on: the read before the boundary leaves the
 * time away out, and the hold, which runs at the host rate, takes out exactly the two seconds. Fast
 * forward is still on, so the first VBLANK after the hold runs guest time at that speed again,
 * continuous from where it stood.
 * MUTANT: drop pace_set_speed(1u) from sched_pause_begin -- the hold runs at the fast-forward speed
 *   and the guest comes back four seconds on. */
static void test_pause_s19_away_hold_at_fast_forward_speed(void) {
    const uint64_t MS = 1000000ull;
    const int ace_was = g_ace_on;
    pause_test_reset(1, 2000u);
    ff_reset();
    disable_vblank_sources();
    s_det_clock = 0;
    SrPauseHost host = s_pause_test_host;
    host.take_away_periods = pause_test_take_away;
    sr_sched_pause_host = &host;
    g_test_gui_on = 0;
    g_test_away_n = 0;
    g_ace_on = 1;
    ace_ff_toggle();
    vblank_pace();
    expect(sched_fast_forward_speed() == SCHED_FAST_FORWARD_SPEED, "S19 fast forward is on when the app leaves");
    vtime_refresh();
    const uint64_t left_us = host_us();
    const uint64_t left_ns = g_test_host_ns;
    g_test_host_ns += 2000u * MS;                    /* the poll blocked while the app was away */
    test_report_away(left_ns, g_test_host_ns);
    vtime_refresh();
    expect(host_us() == left_us && s_vtime_us == left_us,
           "S19 the read before the boundary leaves the time away out at the fast-forward speed");
    expect(sched_pause_pending() && sched_pause_run() == SR_PAUSE_EXIT_RESUME, "S19 the time away is one hold");
    vtime_refresh();
    expect(host_us() == left_us && s_vtime_us == left_us && sched_pause_total_ns() == 2000u * MS &&
           sched_pause_count() == 1, "S19 the game stays held: the hold takes out the two seconds at the host rate");
    expect(!sched_fast_forward_on(), "S19 the hold leaves guest time at the host rate until the next VBLANK");
    vblank_pace();
    expect(sched_fast_forward_speed() == SCHED_FAST_FORWARD_SPEED,
           "S19 fast forward is still on: the first VBLANK after the hold applies it again");
    const uint64_t resume_us = host_us();
    g_test_host_ns += 3u * MS;
    expect(host_us() - resume_us == 3000u * SCHED_FAST_FORWARD_SPEED,
           "S19 after the hold, 3 ms of host time are SCHED_FAST_FORWARD_SPEED times that of guest time");
    ff_reset();
    sr_sched_pause_host = NULL;
    s_host_ns_fn = NULL;
    g_ace_on = ace_was;
}

/* S24 (#5929): leaving the app as Android's presenter tells it. The poll that sees the app leave
 * returns, so backgrounded() shows it; SDL holds the next poll until the app is back or closed; and
 * that poll reports the whole trip, whether or not a pause was open for it. In each case the guest
 * clock after the trip is the clock before it, and the trip is one hold.
 *
 * MUTANT: count a period reported inside an open pause (drop the s_pause_active checks in
 *   sched_away_take and sched_away_settle) -- the hold is taken out twice.
 * MUTANT: drop the floor in pace_setup -- the START_LATE clock runs from before its own epoch.
 * MUTANT: report no trip whose background showed between two polls (the presenter before #5929) --
 *   the DISPATCH_OFF game gets the two seconds. */
#define S24_AWAY_NS 2000000000ull
static int g_s24_away, g_s24_closes, g_s24_quit;
static uint64_t g_s24_left_ns, g_s24_quit_deadline_us;
static unsigned g_s24_held_polls;

static int s24_backgrounded(void) { return g_s24_away && !g_s24_quit; }
static int s24_stop_requested(void) {
    /* A quit gives the guest a window of its own time for its exit callback (hle.c). */
    return g_pause_test_stop || (g_s24_quit && s_vtime_us >= g_s24_quit_deadline_us);
}
static void s24_leave(void) {
    g_s24_away = 1;
    g_s24_left_ns = g_test_host_ns;
}
/* The poll SDL holds. One that no return or close ends would run for ever, so the count is kept. */
static void s24_held_poll(void) {
    if (!s24_backgrounded()) return;
    g_s24_held_polls++;
    g_test_host_ns += S24_AWAY_NS;
    if (g_s24_closes) {
        g_s24_quit = 1;
        g_s24_quit_deadline_us = s_vtime_us + 5000000u;
    } else {
        g_s24_away = 0;
    }
    test_report_away(g_s24_left_ns, g_test_host_ns);
}

static SrPauseHost g_s24_host;
static void s24_begin(void) {
    hold_test_reset();
    ff_reset();
    disable_vblank_sources();
    g_s24_host = s_pause_test_host;
    g_s24_host.backgrounded = s24_backgrounded;
    g_s24_host.drain = s24_held_poll;
    g_s24_host.take_away_periods = pause_test_take_away;
    sr_sched_pause_host = &g_s24_host;
    g_test_away_n = 0u;
    g_s24_away = g_s24_closes = g_s24_quit = 0;
    g_s24_held_polls = 0u;
    vtime_refresh();
}
static void s24_end(void) {
    hold_test_done();
    ff_reset();
    sr_sched_pause_host = NULL;
    sr_sched_stop_requested = NULL;
    s_host_ns_fn = NULL;
}

static uint64_t g_s24_seen_us;
static void s24_read_and_stop(CpuState *s) {
    (void)s;
    vtime_refresh();
    g_s24_seen_us = s_vtime_us;
    g_pause_test_stop = 1;
}

static void s24_dispatch_off_body(CpuState *s) {
    const uint64_t MS = 1000000ull;
    s_dispatch_enabled = 0;
    s24_leave();                                     /* a present's poll sees the app leave */
    sr_yield(s);
    expect(sched_pause_count() == 0u, "S24 a game with thread switching off is not paused there");
    g_test_host_ns += 3u * MS;                       /* it goes on, and reads the clock */
    vtime_refresh();
    const uint64_t seen_us = s_vtime_us;
    s24_held_poll();                                 /* its next present is held until the return */
    vtime_refresh();
    expect(s_vtime_us == seen_us && host_us() == seen_us,
           "S24 with thread switching off the held poll is no guest time");
    sr_yield(s);
    expect(sched_pause_count() == 0u, "S24 the hold still waits for thread switching");
    s_dispatch_enabled = 1;
    sr_yield(s);
    vtime_refresh();
    expect(sched_pause_count() == 1u && s_vtime_us == seen_us &&
           sched_pause_total_ns() == S24_AWAY_NS,
           "S24 once switching is on, one hold takes out the time after the last read");
    g_s24_seen_us = s_vtime_us;
    g_pause_test_stop = 1;
}

static void test_pause_s24_leaving_the_app(void) {
    enum { START, START_LATE, FAST_FORWARD, LOADEXEC, DISPATCH_OFF, CLOSED, CASES };
    static const char *const names[CASES] = {
        "before the game's first instruction", "before the game's clock starts",
        "during fast forward", "just before the next program", "with thread switching off",
        "and closing it" };
    const uint64_t MS = 1000000ull;
    const int ace_was = g_ace_on;
    char message[160];
    for (int c = 0; c < CASES; c++) {
        s24_begin();
        uint64_t want_us = s_vtime_us;
        sr_sched_stop_requested = s24_stop_requested;
        g_test_body = s24_read_and_stop;
        g_s24_seen_us = UINT64_MAX;
        switch (c) {
        case START:
            s24_leave();
            (void)sched_run(QP_ENTRY, 0u, 0u);
            break;
        case START_LATE:
            /* The first pump of the run sees the app leave, and only then is the clock set up. */
            pause_test_set_env("SR_NOVBPACE", NULL);
            s_away_floor_ns = 0u;
            s24_leave();
            g_test_host_ns += 7u * MS;
            s_pace_on = -1;
            pace_setup();
            s_vtime_us = 0u;
            disable_vblank_sources();
            s24_held_poll();
            want_us = 0u;
            (void)sched_run(QP_ENTRY, 0u, 0u);
            break;
        case FAST_FORWARD:
            g_ace_on = 1;
            ace_ff_toggle();
            vblank_pace();
            vtime_refresh();
            want_us = s_vtime_us;
            expect(sched_fast_forward_speed() == SCHED_FAST_FORWARD_SPEED, "S24 fast forward is on");
            s24_leave();
            (void)sched_run(QP_ENTRY, 0u, 0u);
            expect(ace_ff_requested(), "S24 fast forward is still asked for after the return");
            break;
        case LOADEXEC:
            s24_leave();
            expect(sched_reset_for_loadexec(), "S24 LoadExec resets the scheduler while the app is away");
            (void)sched_run(LOAD_EXEC_RESET_NEXT_ENTRY, 0u, 0u);
            break;
        case DISPATCH_OFF:
            g_test_body = s24_dispatch_off_body;
            want_us += 3000u;
            (void)sched_run(QP_ENTRY, 0u, 0u);
            break;
        default:
            g_s24_closes = 1;
            s24_leave();
            (void)sched_run(QP_ENTRY, 0u, 0u);
            expect(g_s24_quit && s_vtime_us < g_s24_quit_deadline_us,
                   "S24 a closed game gets its own time to finish");
            g_pause_test_stop = 0;
            g_test_host_ns += 5000u * MS;
            vtime_refresh();
            expect(!sched_pause_pending() && s24_stop_requested(),
                   "S24 a closed game that does not finish is stopped after that time");
            break;
        }
        (void)snprintf(message, sizeof message, "S24 leaving %s moves no guest time", names[c]);
        expect(g_s24_seen_us == want_us, message);
        (void)snprintf(message, sizeof message, "S24 leaving %s is one hold", names[c]);
        expect(sched_pause_count() == 1u && sched_pause_total_ns() == S24_AWAY_NS &&
               g_s24_held_polls == 1u && !sched_pause_pending() && !g_test_away_n, message);
        s24_end();
        g_ace_on = ace_was;
    }
}

static int g_auto_load_silent = 1;
static int auto_load_silent_fixture(void) { return g_auto_load_silent; }

static const char k_auto_load[] =
    "v1;tier=enhanced;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;"
    "sas=off;tess=off;twin=off;load=auto";

static void auto_load_clock_fixture(int paced, int det) {
    reset_sched();
    ff_reset();
    sched_auto_load_reset();
    begin_clock_fixture(paced, 1000u);
    disable_vblank_sources();
    s_det_clock = det;
    sched_auto_load_audio_hooks(auto_load_silent_fixture, NULL);
}

static void test_auto_load_clock_gates_and_stops(void) {
    auto_load_clock_fixture(1, 0);
    (void)ace_init_spec("off", NULL);
    sched_auto_load_disc_read();
    sched_auto_load_vblank();
    expect(sched_fast_forward_speed() == 1u, "automatic load: Authentic remains at 1x");

    expect(ace_init_spec(k_auto_load, NULL) == 1, "automatic load: the launch line is accepted");
    sched_auto_load_vblank();
    expect(sched_fast_forward_speed() == 1u, "automatic load: silence alone is not a disc load");
    g_auto_load_silent = 0;
    sched_auto_load_disc_read();
    expect(sched_fast_forward_speed() == 1u, "automatic load: disc completion only records activity");
    sched_auto_load_vblank();
    expect(sched_fast_forward_speed() == 1u, "automatic load: queued audible tail vetoes entry");
    g_auto_load_silent = 1;
    const uint64_t before = pace_ns();
    sched_auto_load_vblank();
    expect(sched_auto_load_active() && sched_fast_forward_speed() == SCHED_AUTO_LOAD_SPEED,
           "automatic load: recent disc completion and silence turn on the 16x clock at VBLANK");
    expect(pace_ns() == before, "automatic load: acceleration keeps guest time continuous");
    g_test_host_ns += 1000000u;
    expect(pace_ns() == before + SCHED_AUTO_LOAD_SPEED * 1000000u,
           "automatic load: real guest clock accrues the configured speed");
    const uint64_t at_input = pace_ns();
    sched_auto_load_host_input(0u, 190u, 128u);
    expect(!sched_auto_load_active() && sched_fast_forward_speed() == 1u && pace_ns() == at_input,
           "automatic load: input stops acceleration immediately without changing guest time");
    sched_auto_load_disc_read();
    sched_auto_load_vblank();
    expect(!sched_auto_load_active(), "automatic load: held input prevents re-entry");
    sched_auto_load_input(0);
    sched_auto_load_disc_read();
    sched_auto_load_vblank();
    expect(sched_auto_load_active(), "automatic load: a later silent read can start it again");
    const int waiter = mk(0x2579u, TH_WAIT_DELAY, 16);
    s_tcb[waiter].wake = host_us() + 3000u;
    s_vbl_next_ns = pace_ns() + 16683333u;
    const uint64_t manual_start = g_test_host_ns;
    ace_ff_hold(1);
    sched_idle_wait();
    expect(!sched_auto_load_active() && sched_fast_forward_speed() == SCHED_FAST_FORWARD_SPEED,
           "automatic load: a manual request takes over before a subframe wait without VBLANK delivery");
    expect(g_test_host_ns - manual_start == 1000000u && s_pending_vblanks == 0u,
           "automatic load: a still-pending guest delay sleeps at manual speed before the next VBLANK");
    for (unsigned i = 0u; i < AUTO_LOAD_RECENT_VBLANKS; ++i) sched_auto_load_vblank();
    ace_ff_hold(0);
    sched_auto_load_vblank();
    expect(!sched_auto_load_active() && sched_fast_forward_speed() == 1u,
           "automatic load: releasing manual speed does not restore an expired read");
    sched_auto_load_disc_read();
    sched_auto_load_vblank();
    expect(sched_auto_load_active(), "automatic load: a new read can restart after manual speed");
    sched_auto_load_audible();
    expect(sched_fast_forward_speed() == 1u, "automatic load: audible output stops acceleration at once");
    sched_auto_load_disc_read();
    sched_auto_load_vblank();
    expect(!sched_auto_load_active(), "automatic load: a recent audible block vetoes re-entry");
    for (unsigned i = 0u; i < AUTO_LOAD_RECENT_VBLANKS; ++i) {
        sched_auto_load_disc_read();
        sched_auto_load_vblank();
    }
    expect(sched_auto_load_active(), "automatic load: sustained silent reads start after audio drains");
    for (unsigned i = 0u; i < AUTO_LOAD_RECENT_VBLANKS; ++i) sched_auto_load_vblank();
    expect(!sched_auto_load_active(), "automatic load: expires without continued disc reads");
    sched_auto_load_disc_read();
    sched_auto_load_vblank();
    const uint64_t paused = sched_pause_begin();
    expect(!sched_auto_load_active() && sched_fast_forward_speed() == 1u,
           "automatic load: pausing restores normal clock speed");
    sched_pause_end(paused, SR_PAUSE_EXIT_RESUME);
    sched_auto_load_disc_read();
    sched_auto_load_vblank();
    sched_auto_load_quit();
    sched_auto_load_disc_read();
    sched_auto_load_vblank();
    expect(!sched_auto_load_active() && sched_fast_forward_speed() == 1u,
           "automatic load: quit stops and prevents re-entry");

    for (unsigned mode = 0u; mode < 3u; ++mode) {
        auto_load_clock_fixture(mode == 2u, mode == 1u);
        pause_test_set_env("SR_ADHOC_ENABLED", mode == 2u ? "1" : NULL);
        (void)ace_init_spec(k_auto_load, NULL);
        sched_auto_load_disc_read();
        sched_auto_load_vblank();
        expect(sched_fast_forward_speed() == 1u && !sched_auto_load_active() &&
                   ace_effective()->load == ACE_LOAD_OFF,
               "automatic load: turbo, deterministic clock and online play each refuse it");
    }
    pause_test_set_env("SR_ADHOC_ENABLED", NULL);
    sched_auto_load_reset();
    sched_auto_load_audio_hooks(NULL, NULL);
    (void)ace_init_spec("off", NULL);
    s_host_ns_fn = NULL;
}

/* The preemption timer compares its deadline with the host clock, so what it is handed is the
 * host time of the stronger waiter's guest deadline. After a fast-forward span the paced clock
 * runs ahead of the host clock, and while fast forward is on a paced interval takes a share of
 * host time.
 * MUTANT: publish s_clock_epoch_ns + wake_us * 1000 again -- after 10 ms of fast forward the
 *   deadline is 20 ms of host time late. MUTANT: drop sched_preempt_timer_rearm() from
 *   pace_set_speed -- at the speed change the deadline keeps its host time at the old speed. */
static void test_preempt_timer_deadline_is_a_host_time_after_fast_forward(void) {
    reset_sched();
    ff_reset();
    begin_clock_fixture(1, 1000u);
    disable_vblank_sources();
    s_preempt_timer_mode = SCHED_PREEMPT_TIMER_MANUAL;
    s_preempt_timer_at_ns = UINT64_MAX;
    s_preempt_timer_published = UINT64_MAX;
    pace_set_speed(SCHED_FAST_FORWARD_SPEED);   /* 10 ms of host time in fast forward */
    set_host_us(11000u);
    pace_set_speed(1u);
    expect(pace_ns() - g_test_host_ns == 10000000ull * (SCHED_FAST_FORWARD_SPEED - 1u),
           "preempt timer: after the span the paced clock is ahead of the host clock");
    const int runner = mk(0x3a0u, TH_RUNNING, 32);
    const int waiter = mk(0x3a1u, TH_WAIT_DELAY, 16);
    s_cur = runner;
    s_tcb[waiter].wake = host_us() + 5000u;
    sched_preempt_timer_arm();
    expect(s_preempt_timer_at_ns == g_test_host_ns + 5000000u,
           "preempt timer: a deadline 5 ms of guest time away is 5 ms of host time away");
    pace_set_speed(SCHED_FAST_FORWARD_SPEED);
    expect(s_preempt_timer_at_ns == g_test_host_ns + 5000000u / SCHED_FAST_FORWARD_SPEED,
           "preempt timer: in fast forward the same deadline is re-armed at its share of host time");
    pace_set_speed(1u);
    s_preempt_timer_mode = SCHED_PREEMPT_TIMER_OFF;
    s_preempt_timer_at_ns = UINT64_MAX;
    s_preempt_timer_published = UINT64_MAX;
    s_cur = -1;
    ff_reset();
    s_host_ns_fn = NULL;
}

/* #2960: the idle pacer's deadline is separate from the display source. The
 * serviced callbacks give the readout its clock even when every third edge
 * is the only one that changes the displayed buffer. */
typedef enum { READOUT_STALE_IDLE, READOUT_HELD_SERVICE, READOUT_GUEST_MASK } ReadoutCase;

static void test_ace_readout_display_service(ReadoutCase scenario) {
    const int hold_service = scenario == READOUT_HELD_SERVICE;
    const int guest_mask = scenario == READOUT_GUEST_MASK;
    static const char line[] =
        "v1;tier=enhanced;af=16;text=on;readout=on;notice=on;wide=off;"
        "smooth=off;sas=off;tess=off;twin=off";
    AceReadoutView view = {0};
    AceCounters before = {0}, after = {0};
    unsigned callbacks = 0;
    uint64_t idle_deadline = 0;

    reset_sched();
    begin_clock_fixture(1, 0u);
    (void)ace_init_spec(line, NULL);
    g_test_vblank_handler = 0x00001234u;
    g_test_vblank_no = 0u;

    for (unsigned edge = 0; edge <= 300u; ++edge) {
        if (guest_mask && edge == 283u)
            expect(sched_suspend_interrupts() == 1u, "#2960 guest masks the source after 42 episodes");
        g_test_host_ns = (uint64_t)edge * 1001000000ull / 60u;
        /* A positive control holds the last 18 real service episodes. The
         * other case omits only two visits to the idle pacer. */
        if (hold_service && edge > 282u && edge < 300u) continue;
        scheduler_progress_time();
        if (!hold_service || edge != 300u) scheduler_service_pending();
        if (edge < 298u) {
            vblank_pace();
        } else if (edge == 300u) {
            idle_deadline = s_vbl_next_ns;
            vblank_pace();
        }
        if (edge % 3u == 0 && (!(hold_service || guest_mask) || edge <= 282u))
            ace_note_target_draw(0u);
        (void)ace_flip(0u, 0x22000u, g_test_vcount, host_now_ns());
        if (edge == 240u) {
            expect(ace_readout_view(&view) && strcmp(view.text, "100%  20 FPS") == 0,
                   "#2960 on-time 20 FPS baseline");
            ace_counters(&before);
            callbacks = g_test_handler_calls;
        }
    }
    ace_counters(&after);
    expect(ace_readout_view(&view), "#2960 final window judged");
    expect(idle_deadline < host_now_ns(), "#2960 replay exercised an expired idle deadline");
    if (hold_service) {
        expect(g_test_handler_calls - callbacks == 42u && s_pending_vblanks == 18u &&
               after.new_frames - before.new_frames == 14u,
               "#2960 held-service control really is behind");
        expect(view.pc_limited && !view.gpu_limited &&
               strcmp(view.text, "\xE2\x96\xB2 70%  14 FPS  DEVICE LIMITED") == 0,
               "#2960 real service shortfall is DEVICE LIMITED");
        scheduler_service_pending();
        expect(g_test_handler_calls - callbacks == 60u && s_pending_vblanks == 0u,
               "#2960 held episodes are delivered normally at recovery");
    } else if (guest_mask) {
        expect(g_test_handler_calls - callbacks == 42u && s_pending_vblanks == 0u &&
               s_vblank_masked_pending && after.new_frames - before.new_frames == 14u,
               "#2960 masked source does not owe 18 unserviced interrupts");
        expect(!view.pc_limited && strcmp(view.text, "\xE2\x80\x94 14 FPS") == 0,
               "#2960 guest masking has no host-shortfall verdict");
        sched_resume_interrupts(1u);
        expect(g_test_handler_calls - callbacks == 43u && s_pending_vblanks == 0u,
               "#2960 resume still delivers one coalesced masked episode");
    } else {
        expect(g_test_handler_calls - callbacks == 60u && s_pending_vblanks == 0u &&
               after.new_frames - before.new_frames == 20u,
               "#2960 all 60 episodes serviced over 20 new frames");
        if (view.pc_limited) fprintf(stderr, "#2960 stale idle deadline readout: %s\n", view.text);
        expect(!view.pc_limited && strcmp(view.text, "100%  20 FPS") == 0,
               "#2960 a stale idle deadline cannot qualify as a host shortfall");
    }
    (void)ace_init_spec("off", NULL);
}


/* A NEXTFRAME flip can open the new readout window within a batch
 * whose earlier deadlines passed before returning to 1x. */
static void test_ace_readout_fast_forward_backlog(int mixed_latch) {
    static const char line[] =
        "v1;tier=enhanced;af=16;text=on;readout=on;notice=on;wide=off;"
        "smooth=off;sas=off;tess=off;twin=off";
    AceReadoutView view = {0};
    const uint32_t prev_speed = s_ff_speed;
    const uint32_t prev_epoch = s_ff_epoch;
    const uint64_t prev_host_anchor = s_ff_host_anchor_ns;
    const uint64_t prev_pace_anchor = s_ff_pace_anchor_ns;
    reset_sched();
    begin_clock_fixture(1, 0u);
    s_ff_speed = 1u;
    s_ff_epoch = 0u;
    s_ff_pace_anchor_ns = 0;
    s_ff_host_anchor_ns = 0;
    (void)ace_init_spec(line, NULL);
    pace_set_speed(SCHED_FAST_FORWARD_SPEED);
    g_test_host_ns = 21u * 1001000000ull / (60u * SCHED_FAST_FORWARD_SPEED) + 5000u;
    scheduler_progress_time();
    const uint32_t queued = s_pending_vblanks;
    expect(queued >= 20u && queued <= 22u, "#2960 accelerated source accrued real owed episodes");

    if (mixed_latch) {
        /* Let a few more source edges pass at 3x before the next clock
         * refresh. That refresh happens after 1x has accrued a new edge. */
        g_test_host_ns += 3u * 1001000000ull / (60u * SCHED_FAST_FORWARD_SPEED);
        pace_set_speed(1u);
        g_test_host_ns += 1001000000ull / 60u;
        scheduler_progress_time();
        expect(s_pending_vblanks > queued + 3u,
               "#2960 one latch includes unsampled accelerated edges and a new 1x edge");
    } else {
        vblank_pace();
    }
    expect(!sched_fast_forward_on(), "#2960 the production transition restored normal speed");
    g_test_readout_flip_on_vblank = 1;
    const unsigned before = g_test_vblank_delivered;
    scheduler_service_pending();
    const unsigned start = g_test_vblank_delivered;
    expect(start - before >= queued && s_pending_vblanks == 0u,
           "#2960 restoring 1x still delivers the old batch");
    const uint64_t first_ns = g_test_host_ns;
    for (unsigned edge = 1u; edge <= 60u; ++edge) {
        g_test_host_ns = first_ns + (uint64_t)edge * 1001000000ull / 60u;
        scheduler_progress_time();
        if (edge <= 40u) scheduler_service_pending();
        if (edge % 3u == 0) {
            if (edge <= 40u) ace_note_target_draw(0u);
            (void)ace_flip(0u, 0x22000u, sr_display_vcount(), g_test_host_ns);
        }
    }
    expect(g_test_vblank_delivered - start == 40u && s_pending_vblanks == 20u,
           "#2960 normal-speed service actually fell 20 episodes short");
    expect(ace_readout_view(&view) && strcmp(view.text, "\xE2\x80\x94 13 FPS") == 0,
           "#2960 accelerated debt cannot qualify the overlapping window's speed");
    scheduler_service_pending();
    for (unsigned edge = 61u; edge <= 120u; ++edge) {
        g_test_host_ns = first_ns + (uint64_t)edge * 1001000000ull / 60u;
        scheduler_progress_time();
        scheduler_service_pending();
        if (edge % 3u == 0) {
            ace_note_target_draw(0u);
            (void)ace_flip(0u, 0x22000u, sr_display_vcount(), g_test_host_ns);
        }
    }
    expect(s_pending_vblanks == 0u && g_test_vblank_delivered - start == 120u,
           "#2960 the receiver still gets every normal-speed episode");
    expect(ace_readout_view(&view) && strcmp(view.text, "100%  20 FPS") == 0,
           "#2960 a full normal-speed window requalifies after old debt");
    (void)ace_init_spec("off", NULL);
    s_ff_speed = prev_speed;
    s_ff_epoch = prev_epoch;
    s_ff_host_anchor_ns = prev_host_anchor;
    s_ff_pace_anchor_ns = prev_pace_anchor;
}

static void auto_load_readout_flip_after_exit(int active) {
    if (!active) g_test_readout_flip_on_vblank = 1;
}

static void test_ace_readout_auto_load_detached_backlog(void) {
    static const char line[] =
        "v1;tier=enhanced;af=0;text=off;readout=on;notice=off;wide=off;"
        "smooth=off;sas=off;tess=off;twin=off;load=auto";
    auto_load_clock_fixture(1, 0);
    s_vbl_next_us = 0u;
    g_auto_load_silent = 1;
    (void)ace_init_spec(line, NULL);
    sched_auto_load_audio_hooks(auto_load_silent_fixture, auto_load_readout_flip_after_exit);
    sched_auto_load_disc_read();
    scheduler_progress_time();
    scheduler_service_pending();
    expect(sched_auto_load_active(), "automatic load starts on a real delivered VBLANK");

    g_test_host_ns += 31u * 1001000000ull / (60u * SCHED_AUTO_LOAD_SPEED);
    scheduler_progress_time();
    const uint32_t queued = s_pending_vblanks;
    expect(queued == 31u, "automatic load accrues 31 accelerated source episodes");
    const unsigned before = g_test_vblank_delivered;
    scheduler_service_pending();
    const unsigned start = g_test_vblank_delivered;
    expect(!sched_auto_load_active() && !sched_fast_forward_on() &&
               !g_test_readout_flip_on_vblank && start - before == queued,
           "automatic load expires mid-batch with an overlapping flip and all episodes delivered");

    const uint64_t first_ns = g_test_host_ns;
    for (unsigned edge = 1u; edge <= 60u; ++edge) {
        g_test_host_ns = first_ns + (uint64_t)edge * 1001000000ull / 60u;
        scheduler_progress_time();
        if (edge <= 40u) scheduler_service_pending();
        if (edge % 3u == 0u) {
            if (edge <= 40u) ace_note_target_draw(0u);
            (void)ace_flip(0u, 0x22000u, sr_display_vcount(), g_test_host_ns);
        }
    }
    expect(g_test_vblank_delivered - start == 40u && s_pending_vblanks == 20u,
           "automatic load witness delivers only 40 normal-speed episodes in one second");
    AceReadoutView view = {0};
    expect(ace_readout_view(&view) && strcmp(view.text, "\xE2\x80\x94 13 FPS") == 0,
           "automatic load detached debt leaves FPS visible with unqualified speed");
    fprintf(stderr, "auto-load detached debt readout: %s\n", view.text);
    sched_auto_load_reset();
    sched_auto_load_audio_hooks(NULL, NULL);
    (void)ace_init_spec("off", NULL);
    ff_reset();
    reset_sched();
}

/* The report's pc_limited_seconds: the count of judged windows the readout warned about. */
static unsigned long long hold_test_pc_limited_seconds(void) {
    static char report[16384];
    if (!ace_report_json(report, sizeof(report))) return ~0ull;
    const char *at = strstr(report, "\"pc_limited_seconds\": ");
    return at ? strtoull(at + strlen("\"pc_limited_seconds\": "), NULL, 10) : ~0ull;
}

/* A window hold is a pause for the speed readout too (docs/ENHANCEMENT_CONTRACT.md, "A pause
 * resets the readout window"): the readout window open when the hold began is discarded, and the
 * first flip after it starts a fresh one. Judged across the hold, the window would set three
 * seconds of wall time against half a second of display periods and warn DEVICE LIMITED. */
static void test_hold_h12_hold_resets_the_readout_window(void) {
    static const char line[] =
        "v1;tier=enhanced;af=16;text=on;readout=on;notice=on;wide=off;"
        "smooth=off;sas=off;tess=off;twin=off";
    AceReadoutView view = {0};
    AceCounters before = {0}, after = {0};
    hold_test_reset();
    begin_clock_fixture(1, 0u);
    (void)ace_init_spec(line, NULL);
    g_test_vblank_handler = 0x00001234u;
    g_test_vblank_no = 0u;
    uint64_t edge_ns = 0u;
    for (unsigned edge = 0; edge <= 30u; ++edge) {
        edge_ns = (uint64_t)edge * 1001000000ull / 60u;
        g_test_host_ns = edge_ns;
        scheduler_progress_time();
        scheduler_service_pending();
        vblank_pace();
        ace_note_target_draw(0u);
        (void)ace_flip(0u, 0x22000u, g_test_vcount, host_now_ns());
    }
    expect(!ace_readout_view(&view), "H12 half a second of display periods judges no window yet");
    ace_counters(&before);
    const unsigned long long limited0 = hold_test_pc_limited_seconds();
    g_test_pump_block_ns = 3000000000ull;
    g_test_pump_block_held = 1;
    s_host_pump_valid = 0;
    sched_pump_host_window();
    expect(s_host_block_count == 1u, "H12 the three-second hold is counted");
    const uint64_t resume_ns = g_test_host_ns;
    g_test_host_ns = resume_ns + 1001000000ull / 60u;
    scheduler_progress_time();
    scheduler_service_pending();
    vblank_pace();
    ace_note_target_draw(0u);
    (void)ace_flip(0u, 0x22000u, g_test_vcount, host_now_ns());
    ace_counters(&after);
    const int judged = ace_readout_view(&view);
    fprintf(stderr, "H12 the first flip after the hold: %s\n", judged ? view.text : "no window judged");
    expect(!judged && after.windows == before.windows,
           "H12 the first flip after a hold starts a fresh readout window and judges nothing");
    expect(!(judged && view.pc_limited) && hold_test_pc_limited_seconds() == limited0,
           "H12 a window hold gives no DEVICE LIMITED warning and adds no limited second to the report");
    for (unsigned edge = 2u; edge <= 62u; ++edge) {
        g_test_host_ns = resume_ns + (uint64_t)edge * 1001000000ull / 60u;
        scheduler_progress_time();
        scheduler_service_pending();
        vblank_pace();
        ace_note_target_draw(0u);
        (void)ace_flip(0u, 0x22000u, g_test_vcount, host_now_ns());
    }
    expect(ace_readout_view(&view) && !view.pc_limited && hold_test_pc_limited_seconds() == limited0,
           "H12 the first full window after the hold is judged at full speed");
    (void)ace_init_spec("off", NULL);
    g_test_vblank_handler = 0u;
    hold_test_done();
}

/* Automatic fast forward ended by live input inside the held pump (sync_sdl_input, before the
 * outermost leave). The readout's previous-speed cutoff is a guest time on the clock the hold is
 * then taken out of; the next normal-speed VBLANK is a 1x edge and qualifies for the readout. */
static void hold_test_live_input(void) { sched_auto_load_host_input(0u, 190u, 128u); }

static void test_hold_h13_auto_load_ended_inside_a_hold(void) {
    static const char line[] =
        "v1;tier=enhanced;af=0;text=off;readout=on;notice=off;wide=off;"
        "smooth=off;sas=off;tess=off;twin=off;load=auto";
    hold_test_reset();
    auto_load_clock_fixture(1, 0);
    s_vbl_next_us = 0u;
    g_auto_load_silent = 1;
    (void)ace_init_spec(line, NULL);
    sched_auto_load_disc_read();
    scheduler_progress_time();
    scheduler_service_pending();
    expect(sched_auto_load_active() && sched_fast_forward_speed() == SCHED_AUTO_LOAD_SPEED &&
               s_pending_vblanks == 0u && s_readout_old_vblanks == 0u,
           "H13 automatic load runs at its speed with nothing owed");
    const uint64_t vtime_entry = host_us();
    g_test_gui_on = 1;
    g_test_pump_block_ns = 3000000000ull;
    g_test_pump_block_held = 1;
    g_test_pump_after_fn = hold_test_live_input;
    s_host_pump_valid = 0;
    sched_pump_host_window();
    g_test_pump_after_fn = NULL;
    expect(!sched_auto_load_active() && sched_fast_forward_speed() == 1u &&
               s_host_block_count == 1u && host_us() == vtime_entry,
           "H13 input inside the hold ended automatic load and the hold left guest time standing");
    expect(s_readout_old_clock_us <= vtime_entry,
           "H13 the previous-speed cutoff is not ahead of the resumed guest clock");
    g_test_host_ns += 1001000000ull / 60u;
    scheduler_progress_time();
    expect(s_pending_vblanks == 1u && s_readout_old_vblanks == 0u,
           "H13 the next normal latch is a 1x edge, not one of the old speed");
    scheduler_service_pending();
    expect(s_readout_old_vblanks == 0u && s_readout_old_clock_us < s_vbl_next_us,
           "H13 no previous-speed debt remains, and no later edge falls under the cutoff");
    sched_auto_load_reset();
    sched_auto_load_audio_hooks(NULL, NULL);
    (void)ace_init_spec("off", NULL);
    ff_reset();
    hold_test_done();
}

static void test_compact_display_math(void) {
    const uint64_t boundary[] = {
        0, 1, 16682, 16683, 16684, 50049, 50050, 50051,
        1000999, 1001000, 1001001, UINT32_MAX, (uint64_t)UINT32_MAX + 1u,
        UINT64_MAX / 50050u * 3u, UINT64_MAX / 50050u * 3u + 1u,
        UINT64_MAX - 1u, UINT64_MAX
    };
    const uint32_t phase[] = { 0, 1, 19999, 20000, 20001, 39999, 40000, 40001, 59999 };
    const size_t boundaries = sizeof(boundary) / sizeof(boundary[0]);
    uint64_t saved_time = s_vtime_us;
    uint64_t random = 1;
    for (size_t i = 0; i < boundaries + 4096; ++i) {
        random = random * UINT64_C(6364136223846793005) + 1u;
        uint64_t value = i < boundaries ? boundary[i] : random;
        s_vtime_us = value;
        if (scheduler_hcount_total_64(value) != scheduler_display_hcount_total()) {
            expect(0, "compact horizontal count matches the full-width scheduler calculation");
            s_vtime_us = saved_time;
            return;
        }
        for (size_t p = 0; p < sizeof(phase) / sizeof(phase[0]); ++p) {
            uint32_t rem = phase[p], actual_rem, expected_rem;
            __uint128_t wide = scheduler_vblank_delta(value, rem, &expected_rem);
            uint64_t clipped = wide >= UINT64_MAX ? UINT64_MAX : (uint64_t)wide;
            uint64_t elapsed = scheduler_vblank_delta_64(value, rem, &actual_rem);
            uint64_t due = scheduler_vblank_count_64(value, rem);
            /* Bound the returned count by its two adjacent wide deadlines, even
             * at UINT64_MAX, where a saturating comparison alone is ambiguous. */
            if (elapsed != clipped || actual_rem != expected_rem || !due ||
                scheduler_vblank_delta(due - 1u, rem, NULL) > value ||
                scheduler_vblank_delta(due, rem, NULL) <= value) {
                fprintf(stderr, "compact display mismatch at value=%" PRIu64 " phase=%u\n",
                        value, rem);
                expect(0, "compact elapsed time, phase and due count match wide deadlines");
                s_vtime_us = saved_time;
                return;
            }
        }
    }
    s_vtime_us = saved_time;
    expect(1, "compact display arithmetic matches wide time, deadlines and phase");
}

static uint64_t match_test_due;
static unsigned match_test_pictures;

static uint64_t match_test_pump(uint64_t now) {
    if (now >= match_test_due) {
        match_test_pictures++;
        match_test_due += 1000000000u / 360u;
        g_test_host_ns += 500000u;  /* half a millisecond to present */
    }
    return match_test_due;
}

static void match_guest(CpuState *cpu) {
    (void)cpu;
    for (unsigned i = 0; i < 12; i++) {
        g_test_readout_flip_on_vblank = 1;
        sched_wait_vblank_start();
        AceCounters c;
        ace_counters(&c);
        match_trace[i][3] = c.new_frames;
        sched_delay_current(5000u);
        match_trace[i][4] = s_vtime_us;
        match_trace[i][5] = g_test_host_ns;
    }
}

/* Replay the same waits on sched.c's 60000/1001 clock with and without 360 Hz presents. */
static void test_match_pacing(void) {
    uint64_t trace[2][12][6] = {0};
    for (int on = 0; on <= 1; on++) {
        reset_sched();
        ff_reset();
        begin_clock_fixture(1, 0);
        s_vbl_next_ns = 16683333u;
        s_vbl_next_us = 16683u;
        s_vbl_event_period_rem = s_vbl_period_rem = 20000u;
        expect(ace_init_spec(on ?
            "v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=match;sas=off;tess=off;twin=off" :
            "v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off", NULL),
            "match clock setup");
        ace_note_display_vblank(1, 1);
        match_test_due = 1000000u;
        match_test_pictures = g_test_update_waits = 0;
        ace_match_pump = on ? match_test_pump : NULL;
        match_trace = trace[on];
        g_test_body = match_guest;
        expect(sched_run(END_ENTRY, 0, 0) == 0 && g_test_vblank_delivered == 12 &&
               g_test_update_waits == 12 && trace[on][11][3] == 12,
               "twelve guest waits, input samples and frames");
        expect(match_test_pictures == (on ? 74u : 0u), "only Match display runs host refreshes");
        match_trace = NULL;
    }
    expect(!memcmp(trace[0], trace[1], sizeof trace[0]), "host refreshes leave every guest event unchanged");
    ace_init_spec("off", NULL);
    s_host_ns_fn = NULL;
}

/* ---- frame pacing bench (the player's frame limiter) ------------------------------------
 * vblank_pace() is the limiter: it sleeps the guest to the next 60000/1001 Hz edge and
 * advances the grid by exactly one period, skipping the edges a stall covered. The host clock
 * and the sleep are the bench's: g_test_host_ns stands still except when the fake delay moves
 * it, and a sleep can wake up to `overshoot_ns` late, which is how a 1 ms and a 15.6 ms host
 * timer differ. One loop iteration is one frame update, the fake present.
 *
 * The stall cases add `late_ns` to one update before it is recorded, as a slow frame or a host
 * stall would. The gap across it is reported apart from the worst gap, and the first gap after
 * it as the recovery gap: the first is the stall itself, the second answers whether the pacer
 * resumed on the grid (one edge away) or fell a whole edge behind. */
typedef struct {
    const char *name;
    unsigned frames;
    unsigned late_frame;    /* 1-based; 0 = none */
    uint64_t late_ns;
    uint64_t overshoot_ns;  /* host timer granularity; 0 = an exact wake */
} PacingFrameCase;

static void pacing_frame_case(const PacingFrameCase *c) {
    const uint64_t period = sched_vblank_period_ns();
    const double cap = 1e9 / (double)period;
    const int ace_was = g_ace_on;
    uint64_t first = 0, last = 0, prev = 0, worst = 0, stall_gap = 0, recovery = 0;
    uint64_t post_first = 0, post_last = 0;
    unsigned updates = 0, post_updates = 0;
    int state = 0;   /* 0 before the late frame, 1 at it, 2 at the gap after it, 3 after */
    reset_sched();
    begin_clock_fixture(1, 0u);   /* the first frame sits on the grid's origin */
    sched_auto_load_reset();
    g_ace_on = 0;
    s_ff_speed = 1u;
    s_ff_pace_anchor_ns = 0;
    s_ff_host_anchor_ns = 0;
    g_test_delay_seed = 0x9e3779b97f4a7c15ull;
    g_test_delay_overshoot_ns = c->overshoot_ns;
    for (unsigned k = 1; k <= c->frames; k++) {
        if (c->late_frame && k == c->late_frame) {
            g_test_host_ns += c->late_ns;
            state = 1;
        }
        vblank_pace();   /* wait for the next edge; a stall skips the edges it covered */
        const uint64_t now = g_test_host_ns;
        if (!updates) {
            first = now;
        } else {
            const uint64_t gap = now - prev;
            if (state == 1) {
                stall_gap = gap;
                state = 2;
            } else if (state == 2) {
                /* The rate after the stall starts at the first frame back on the grid. */
                recovery = gap;
                state = 3;
                post_first = now;
                post_last = now;
                post_updates = 1u;
            } else {
                if (gap > worst) worst = gap;
                if (state == 3) {
                    post_updates++;
                    post_last = now;
                }
            }
        }
        prev = now;
        last = now;
        updates++;
    }
    g_test_delay_overshoot_ns = 0;
    g_ace_on = ace_was;

    const double rate = (double)(updates - 1u) * 1e9 / (double)(last - first);
    const double rate_after = post_updates > 1u
        ? (double)(post_updates - 1u) * 1e9 / (double)(post_last - post_first) : 0.0;
    printf("PACING_FRAME case=%s frames=%u rate=%.4f rate_after_stall=%.4f worst_gap_ms=%.3f "
           "stall_gap_ms=%.3f recovery_gap_ms=%.3f cap_hz=%.4f\n",
           c->name, c->frames, rate, rate_after, (double)worst / 1e6,
           (double)stall_gap / 1e6, (double)recovery / 1e6, cap);

    char what[256];
    if (c->late_frame) {
        snprintf(what, sizeof what, "frame pacing %s: %.4f updates/s after the stall", c->name,
                 rate_after);
        expect(rate_after > cap - 0.02 && rate_after < cap + 0.02, what);
        snprintf(what, sizeof what, "frame pacing %s: the stall is in the record (%.3f ms)",
                 c->name, (double)stall_gap / 1e6);
        expect(stall_gap >= c->late_ns, what);
        snprintf(what, sizeof what, "frame pacing %s: back on the grid within one edge (%.3f ms)",
                 c->name, (double)recovery / 1e6);
        expect(recovery > 0u && recovery <= period, what);
    } else {
        snprintf(what, sizeof what, "frame pacing %s: %.4f updates/s", c->name, rate);
        expect(rate > cap - 0.02 && rate < cap + 0.02, what);
        expect(stall_gap == 0u && recovery == 0u && post_updates == 0u,
               "frame pacing: a run without a stall records no stall or recovery gap");
    }
    snprintf(what, sizeof what, "frame pacing %s: worst gap %.3f ms is within one edge plus the "
             "host's lateness", c->name, (double)worst / 1e6);
    expect(worst <= period + c->overshoot_ns + 1000000u, what);
}

static void pacing_frame_bench(void) {
    static const PacingFrameCase cases[] = {
        { "steady",      3596u, 0u,   0u,          0u },
        { "late_40ms",   3596u, 300u, 40000000ull, 0u },
        { "stall_500ms", 3596u, 300u, 500000000ull, 0u },
        { "wake_1ms",    3596u, 0u,   0u,          1000000ull },
        { "wake_15_6ms", 3596u, 0u,   0u,          15600000ull },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) pacing_frame_case(&cases[i]);
}

int main(int argc, char **argv) {
    g_self_path = argv[0];
    test_compact_display_math();
    if (argc > 1 && strcmp(argv[1], "--test-pace-setup") == 0) {
        s_pace_on = -1;
        pace_setup();
        printf("s_pace_on=%d\n", s_pace_on);
        return 0;
    }

    g_mem_base = (uint8_t *)calloc(1, 0x0c000000u);
    if (!g_mem_base) {
        fprintf(stderr, "sched_selftest: cannot allocate guest arena\n");
        return 2;
    }
    g_mem = g_mem_base + 0x08000000u;
    s_cpu = &g_cpu_store;

    SrCoro *m1 = sr_coro_main();
    expect(m1 != NULL, "initial sr_coro_main adoption");
    /* sched_init calls sr_coro_main again on the SAME thread: the documented
     * ERROR_ALREADY_FIBER path (Windows) / repeat adoption (POSIX) must succeed. */
    sched_init(&g_cpu_store);
    expect(s_sched_coro != NULL, "repeat sr_coro_main adoption (ERROR_ALREADY_FIBER path)");

    if (argc > 2 && strcmp(argv[1], "--guest-lane-child") == 0) {
        return guest_lane_child(argv[2]);
    }
    if (argc > 1 && strcmp(argv[1], "--pause-forbidden-vtime") == 0) {
        pause_test_reset(1, 2000u);
        sr_sched_pause_host = &s_pause_test_forbidden_time_host;
        (void)sched_pause_request(SR_PAUSE_SRC_SCRIPT);
        (void)sched_pause_run();
        fprintf(stderr, "sched_selftest: forbidden vtime mutation unexpectedly survived pause\n");
        return 3;
    }

    test_single_ready();
    test_priority_wins_and_never_inverts();
    test_ready_queue_is_first_in_first_out();
    test_equal_priority_round_robin();
    test_three_equal_priority_rotation();
    test_suspended_thread_is_never_selected();
    test_suspend_resume_error_codes();
    test_suspended_wait_still_completes();
    test_termination_ends_a_suspension();
    test_rotate_ready_queue_moves_head_behind_peers();
    test_rotation_while_switching_is_disabled_is_kept();
    test_mixed_priorities();
    test_sleeping_excluded();
    test_blocked_excluded_until_wake();
    test_transfer_window_lasts_its_duration();
    test_transfer_queue_is_arrival_order();
    test_transfer_forgets_a_terminated_waiter();
    test_dormant_excluded();
    test_current_becomes_nonrunnable();
    test_timed_wait_promotion();
    test_expired_waits_are_readied_by_deadline();
    test_determinism();
    test_slice_tick_ends_the_slice_at_its_count();
    test_preempt_timer_hands_cpu_to_stronger_due_thread();
#if defined(__linux__)
    test_paced_wait_takes_few_host_sleeps();
#endif
    test_preempt_point_hands_cpu_over_inside_an_hle_call();
    test_entry_return_is_thread_exit();
    test_negative_entry_return_normalizes_to_illegal_argument();
    test_wait_timeout_entry_return_normalizes_to_illegal_argument();
    test_explicit_exit_status(0x800201acu, 0x800200d2u);
    test_explicit_exit_status(0x800201a8u, 0x800200d2u);
    test_explicit_exit_status((uint32_t)-17, 0x800200d2u);
    test_explicit_exit_status(0x78u, 0x78u);
    test_terminate_thread_excluded_after();
    test_terminate_thread_refused_in_interrupt_context();
    test_delete_and_terminate_delete_contract();
    test_role_uid_capture();
    test_title_config_foreign_entries_are_inert();
    test_title_config_configured_roles_act();
    test_launcher_keeps_priority_and_worker_runs_after_it_blocks();
    test_compat_fired_report_names_applied_patches();
    test_delivered_vblank_writes_no_guest_memory();
    test_dormant_worker_is_not_relaunched_at_vblank();
    test_historical_launcher_uid_is_ordinary_when_unconfigured();
    test_historical_worker_uid_is_ordinary_when_unconfigured();
    test_configured_entry_captures_whatever_uid_it_gets();
    test_root_capture_without_a_historical_default();
    test_uid_zero_is_never_a_role();
    test_stack_exhaustion_fails_create();
    test_restart_resets_the_saved_call_state();
    test_start_thread_copies_arguments_through_a_vram_mirror();
    test_stack_floor_and_partition_overlap();
    test_stack_placement_prefers_the_highest_free_block();
    test_arena_range_table_holds_high_blocks_and_stacks();
    test_failed_create_on_a_reused_slot_frees_it();
    test_libc_thread_relocation();
    test_coro_self_switch_and_park();
    test_service_thread_waits_calls_and_ends();
    test_callback_abi_packing();
    test_llsc_context_switch_breaks_the_window();
    test_llsc_yield_without_switch_keeps_the_window();
    test_llsc_interrupt_breaks_the_window();
    test_llsc_alarm_breaks_the_window();
    test_llsc_callback_breaks_the_window();
    test_callback_dispatch_one_preserves_context();
    test_callbacks_behavioral();
    test_callback_renotifies_itself_dispatched_same_pass();
    test_callback_auto_deletes_on_nonzero_return();
    test_dispatch_callbacks_returns_total_count();
    test_sleepcb_consumes_wakeup_banked_during_dispatch();
    test_wake_callbacks_no_op_on_non_cb_wait();
    test_clock_reads_are_observational();
    test_pending_interrupts_progress_and_resume();
    test_interrupt_frame_is_restored();
    test_vblank_runs_every_enabled_subintr();
    test_waiting_guest_keeps_host_window_pumped();
    test_stop_request_returns_a_lone_runner_to_the_scheduler();
    test_guest_lane_hold_defers_switches_and_interrupts();
    test_guest_lane_stops_by_name();
    test_sleep_and_wakeup_log_only_under_wakelog();
    test_turbo_timeline_does_not_depend_on_the_host_clock();
    test_deterministic_clock_charges_the_work_not_the_host();
    test_deterministic_clock_does_not_jump_to_a_sleepers_deadline();
    test_clock_mode_follows_the_environment();
    test_deterministic_clock_environment_is_validated();
    test_stop_raised_in_a_pause_resumes_no_thread();
    test_module_start_thread_uses_declared_parameters();
    test_a_run_nothing_can_wake_names_how_it_ends();
    test_a_vblank_handler_may_still_wake_a_waiting_thread();
    test_a_suspended_thread_nothing_resumes_is_a_deadlock();
    test_a_handler_may_resume_a_suspended_thread();
    test_deadlock_records_the_boot_event();
    test_module_start_thread_create_failure_stops_by_name();
    test_module_start_thread_is_deleted_on_return();
    test_match_pacing();
    test_paced_vtime_is_host_anchored();
    test_idle_edge_order();
    test_idle_edge_cadence();
    test_fast_forward_paces_the_guest_clock();
    test_fast_forward_speed_is_a_setting();
    test_pace_follows_a_screen_near_the_psps_rate();
    test_pace_leaves_the_screen_without_a_jump();
    test_pace_works_off_a_refresh_too_many();
    test_pace_learns_how_long_a_screen_holds_a_picture();
    test_pace_takes_no_slow_picture_for_the_screen();
    test_pace_what_a_missed_refresh_says();
    test_pace_forgets_what_was_slow_for_a_while();
    test_pace_tries_a_slow_screen_ever_less_often();
    test_pace_log_goes_by_the_screen_not_the_rate();
    test_pace_follows_on_after_a_long_gap();
    test_pause_s19_away_hold_at_fast_forward_speed();
    test_auto_load_clock_gates_and_stops();
    test_preempt_timer_deadline_is_a_host_time_after_fast_forward();
    test_idle_wait_runs_a_wait_that_came_due();
    test_idle_virtual_clock_stops_at_a_deadline_before_the_vblank();
    test_host_work_runs_off_the_scheduler_thread();
    test_host_work_stop_with_pending_calls();
    test_host_work_stop_from_the_worker_and_two_callers();
    test_paced_vblank_has_one_authority();
    pacing_frame_bench();
    test_busy_guest_observes_every_display_period();
    test_masked_window_keeps_the_enabled_backlog();
    test_handler_mask_mid_batch_keeps_the_rest_owed();
    test_threads_that_never_idle_still_reach_the_next_vblank();
    test_saturated_source_owes_one_deliverable_episode();
    test_expired_timed_wait_enters_strict_priority();
    test_liveness_semaphore_handoff();
    test_liveness_event_flag_handoff();
    test_liveness_higher_priority_waiter_becomes_runnable();
    test_liveness_equal_priority_rotation_trace();
    test_liveness_wake_then_immediate_reblock();
    test_liveness_callback_wait_wake_and_reblock();
    test_liveness_timeout_cancel_delete_races();
    test_liveness_interrupt_wake_enters_scheduler();
    test_liveness_queue_full_and_empty_without_spin();
    test_liveness_sole_runnable_becomes_nonsole();
    test_liveness_bounded_long_run_starvation();
    test_flight_recorder_does_not_perturb_scheduling();
    test_flight_recorder_thread_snapshot();

    /* PSP display-wait semantics (hardware-pinned; see the block above these). */
    test_waitvblankstart_always_blocks();
    test_display_wait_nid_split();
    test_display_cb_wait_met_by_a_callback_ends_the_update();
    test_display_wait_late_owes_no_edges();
    test_multi_vblank_wait_counts_from_the_last_wait();
    test_display_vcount_observation_latches_due_edge();
    test_ace_readout_display_service(READOUT_STALE_IDLE);
    test_ace_readout_display_service(READOUT_HELD_SERVICE);
    test_ace_readout_display_service(READOUT_GUEST_MASK);
    test_ace_readout_fast_forward_backlog(0);
    test_ace_readout_fast_forward_backlog(1);
    test_ace_readout_auto_load_detached_backlog();
    test_display_isvblank_uses_live_edge_time();
    test_display_wait_uses_live_window_before_blocking();
    test_display_wait_ignores_late_delivery_anchor();
    test_display_waiter_keeps_delivery_anchor();
    test_display_wait_ignores_other_ready_threads();
    test_display_wait_hands_over_only_while_blocked();
    test_vblank_only_wait_is_not_deadlock();
    test_ctrl_read_wait_is_not_deadlock();
    test_unwakeable_vblank_states_are_reported();
    test_turbo_vblank_latches_and_services();
    test_novbpace_value_semantics();

    /* Kernel alarms. */
    test_alarm_runs_at_its_deadline_in_interrupt_context();
    test_alarm_rearm_counts_from_the_scheduled_time();
    test_late_alarm_calls_follow_the_psp_record();
    test_late_alarm_across_save();
    test_alarm_cancel_and_ordering();
    test_alarm_waits_for_enabled_interrupts_and_follows_vblank();
    test_alarms_of_a_masked_window_run_before_its_vblank();
    test_a_masked_window_runs_hundreds_of_alarms();
    test_each_due_timer_of_a_masked_window_runs_once_before_its_vblank();
    test_late_timers_follow_the_psp_record();
    test_a_next_call_waits_for_the_pause_or_keeps_its_time();
    test_an_alarm_return_below_100us_counts_as_100us();
    test_a_timer_set_by_a_thread_starts_the_pause_anew();
    test_a_woken_thread_runs_between_two_late_calls();
    test_late_timers_end_their_interrupt();
    test_no_timer_is_due_past_the_end_of_the_clock();
    test_alarm_is_a_wake_source_for_the_idle_scheduler();
    test_ge_timing_completion_is_an_interrupt_source();
    test_ge_timing_completion_is_an_idle_wake_source();
    test_alarm_table_capacity_and_reset();
    test_turbo_jump_services_a_vtimer_deadline();
    test_time_jump_to_a_tick_that_wakes_nobody_goes_on();
    test_turbo_yield_jump_stops_at_a_ge_completion();

    /* Player pause: each case maps to the mutation in the reviewed contract. */
    test_pause_s1_frozen_system_time();
    test_pause_s2_frozen_vblank_without_catchup();
    test_pause_s3_vblank_phase_kept();
    test_pause_s4_turbo_quantum_is_shifted();
    test_pause_s5_waits_and_alarms_keep_remaining_time();
    test_pause_s6_entry_and_exit_work_are_excluded();
    test_hold_h1_time_display_waits_and_timers();
    test_hold_h2_audio_stops_with_the_guest();
    test_hold_h3_repeated_holds_accumulate_nothing();
    test_hold_h4_ordinary_pump_is_ordinary_time();
    test_hold_h5_inflight_save_completes_once();
    test_hold_h6_open_pause_is_not_counted_twice();
    test_hold_h7_audio_members_are_optional();
    test_hold_h8_hold_inside_open_pause_counts_once();
    test_hold_h9_speed_change_as_the_hold_ends();
    test_hold_h10_hold_counts_from_the_pump_entry();
    test_hold_h11_audio_summary_and_restart();
    test_hold_h12_hold_resets_the_readout_window();
    test_hold_h13_auto_load_ended_inside_a_hold();
    test_pause_s21_keep_alive_on_every_turn();
    test_pause_s7_forces_lone_busy_thread_switch();
    test_pause_s8_defers_illegal_switch_windows();
    test_pause_s9_loop_does_no_guest_work();
    test_pause_s10_stop_hook_wins();
    test_pause_s11_refusal_verdicts();
    test_pause_s11b_menu_over_a_running_game();
    test_pause_s11c_another_window_in_an_online_session();
    test_pause_s12_turbo_sequence_is_unchanged();
    test_pause_s13_repeated_pauses_accumulate();
    test_pause_s14_idle_vblank_request_enters_before_guest_resumes();
    test_pause_s15_scripted_length_with_presenter_frame();
    test_pause_s16_background_ownership();
    test_pause_passes_while_paused();
    test_pause_s24_leaving_the_app();
    test_pause_s17_both_edges_in_one_poll();
    test_pause_s18_away_and_held_pump_overlap();
    test_pause_s20_away_never_takes_back_a_read_clock();
    test_pause_s20_reads_that_move_the_floor();
    test_pause_s21_pc_sleep_is_a_pause();
    test_pause_s22_no_sleep_without_the_paced_clock();
    test_pause_s23_speed_change_in_the_pump_that_slept();
    test_fixture_forgets_the_last_host_clock();
    test_pause_away_reads_only_the_reported_periods();
    test_loadexec_retires_scheduler_world();
    test_mmcss_games_task_policy();
    test_mmcss_heavy_game_stays_out();
    test_mmcss_reads_the_load_of_play_only();
    test_mmcss_joins_again_only_in_a_running_game();
    test_mmcss_leaves_at_the_end_of_a_run();
    test_long_sleep_needs_the_granted_priority();
    test_paced_host_threads_ask_for_high_priority();
    test_taking_turns_does_not_wake_the_timer_thread();   /* starts the timer thread again */

    fprintf(stderr, "sched_selftest: title config \"%s\" (valid=0x%x)\n",
            sr_title_config()->source_id, sr_title_config()->valid);
    sr_compat_report();   /* the end-of-run report a real run prints (#1274) */
    fprintf(stderr, "sched_selftest: %d checks, %d failures\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
}
