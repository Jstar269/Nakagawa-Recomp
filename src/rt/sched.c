// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors
// Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
// Modified by Nakagawa Recomp contributors, 2026-08-11.
// See NOTICE.md for upstream lineage and modification provenance.

/* *
 * PSP threads run by priority. The recompiled code is straight C, so to suspend a thread mid-call-
 * stack we run each guest thread on its own coroutine (sr_coro: Win32 fibers on Windows,
 * ucontext on POSIX) and switch between them. All threads
 * share one CpuState; on a switch its contents are saved into the outgoing thread's control
 * block and the incoming thread's are loaded, so the single register file follows whichever
 * thread is running. SR_YIELD (emitted by codegen at function entry and loop back-edges) burns
 * the timeslice and checks for events when it reaches zero.
 *
 * The highest-priority ready thread runs; ready threads of one priority run in the order they
 * became ready (pick_next). A stronger thread can interrupt the runner, which resumes first
 * among its equals.
 */

/* Without a thread adapter the host clock and sleep are POSIX clock_gettime and
 * nanosleep, which strict -std=c99/c11 builds hide unless the feature macro is set. */
#if !defined(SR_SDL3VK) && !defined(__3DS__) && !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "recomp.h"
#if defined(__ANDROID__) && defined(SR_SDL3VK)
#include "gpu_sdl3vk/sdl3vk.h"
#endif
#include "../core/nk_shared_helpers.h"
#include "sce_kernel_errors.h"
#include "sr_coro.h"     /* portable cooperative-coroutine primitive (replaces Win32 fibers) */
#include "perf.h"
#include "title_config.h"   /* optional, validated title bindings (roles + counter words) */
#include "state_direct.h"   /* direct save states: the walk and its hooks (#2146) */
#include "nested_frames.h"  /* reserved region for nested host->guest call frames */
#include "flight_recorder.h"
#include "ace.h"            /* Ace Mode observation counters (Ace on only) */
#include "replay_checkpoint.h" /* sched_for_each_thread_cpu (#2147) */
#include "cpu_lle.h"          /* sr_guest_lane_hold: the COSIM guest lane (#2201) */
#if defined(__linux__)   /* the nice value a raised host thread was granted (#4578, #4668) */
#include <errno.h>
#include <sys/resource.h>
#endif

/* Test-only scheduler liveness instrumentation (#290). Declared here, not in recomp.h, so the
 * CPU-state ABI header (and every title's generated-code build profile) stays unchanged. */

#ifdef SR_SCHED_LIVENESS_TEST
#define SR_SCHED_LIVENESS_MAX_OWNERS 256u
#define SR_SCHED_LIVENESS_TRACE_CAP 4096u

enum {
    SR_SCHED_LIVENESS_PICK = 1,
    SR_SCHED_LIVENESS_PREEMPT = 2,
    SR_SCHED_LIVENESS_BLOCK = 3,
    SR_SCHED_LIVENESS_WAKE = 4,
    SR_SCHED_LIVENESS_INTERRUPT = 5
};

typedef struct SrSchedLivenessSnapshot {
    uint64_t decisions;
    uint64_t picks;
    uint64_t preempt_checks;
    uint64_t block_transitions;
    uint64_t wake_transitions;
    uint64_t waiters_readied;
    uint64_t interrupt_transitions;
    uint64_t starvation_violations;
    uint64_t max_starvation_age;
    uint32_t last_owner_uid;
    uint32_t last_selected_uid;
    uint32_t trace_count;
} SrSchedLivenessSnapshot;

typedef struct SrSchedLivenessEvent {
    uint64_t sequence;
    uint32_t reason;
    uint32_t owner_uid;
    uint32_t selected_uid;
    uint32_t object_uid;
} SrSchedLivenessEvent;

void sched_liveness_reset(void);
void sched_liveness_snapshot(SrSchedLivenessSnapshot *out);
int sched_liveness_event(unsigned index, SrSchedLivenessEvent *out);
int sched_liveness_owner_counts(uint32_t uid, uint64_t *decisions,
                                uint64_t *selections, uint64_t *idle);
void sched_liveness_set_starvation_limit(unsigned limit);
#endif

/* The scheduler's host services: a monotonic clock, a precise sleep, the video driver's name and
 * two helper threads (the preemption timer and the host worker). Every runtime that has SDL3
 * takes them from SDL3: the SDL3/Vulkan runtime (SR_SDL3VK) and the 3DS Lite build, which
 * compiles SDL3 for the 3DS without the desktop presenter. A port without SDL3 names a header,
 * NK_SCHED_HOST_HEADER, that gives the names below the arguments and the ownership rules of the
 * SDL3 operations (#3406). The host-neutral objects (PORTABLE_CORE_SRCS, the runtime's no-SDL3
 * configuration) have neither, so they read the host's monotonic clock and sleep on it directly,
 * report no video driver, and start no helper thread: the preemption timer and the host worker
 * say by name that they are unavailable, as they do when SDL3 cannot make the thread (#3734). */
#ifdef NK_SCHED_HOST_HEADER
#define NK_HOST_THREADS 1
#include NK_SCHED_HOST_HEADER
#elif defined(SR_SDL3VK) || defined(__3DS__)
#define NK_HOST_THREADS 1
#include <SDL3/SDL_mutex.h>
#include <SDL3/SDL_thread.h>
#include <SDL3/SDL_timer.h>
#include <SDL3/SDL_video.h>
#ifdef _WIN32
#include <SDL3/SDL_loadso.h>   /* avrt.dll, for the MMCSS task (#4275) */
#endif
#define NK_THREAD_CALL SDLCALL
#define nk_high_priority() SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_HIGH)
#define nk_thread_join(t) SDL_WaitThread(t, NULL)
#define NkHostThreadID SDL_ThreadID
#define NkHostThread SDL_Thread
#define NkHostMutex SDL_Mutex
#define NkHostCondition SDL_Condition
#define nk_mutex_create SDL_CreateMutex
#define nk_condition_create SDL_CreateCondition
#define nk_mutex_destroy SDL_DestroyMutex
#define nk_condition_destroy SDL_DestroyCondition
#define nk_thread_create SDL_CreateThread
#define nk_thread_id SDL_GetCurrentThreadID
#define nk_lock SDL_LockMutex
#define nk_unlock SDL_UnlockMutex
#define nk_wait_ms SDL_WaitConditionTimeout
#define nk_wait SDL_WaitCondition
#define nk_signal SDL_SignalCondition
#define nk_broadcast SDL_BroadcastCondition
#define nk_thread_error SDL_GetError
#define nk_delay_ns SDL_DelayNS
#define nk_delay_precise SDL_DelayPrecise
#define nk_video_driver SDL_GetCurrentVideoDriver
#else
#define NK_HOST_THREADS 0
#endif
#if NK_HOST_THREADS
#if defined(__3DS__)
#include <3ds/result.h>   /* the preemption timer's thread priority */
#include <3ds/svc.h>
#endif
#else
#include <errno.h>
#include <time.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif
#endif
#include <stdio.h>
#include <string.h>
#include <setjmp.h>

int     sr_sched_on = 0;
atomic_int_least32_t sr_timeslice = 0;
atomic_int_least32_t sr_preempt_due = 0;

/* Guest time a scheduler boundary charges in the deterministic clock: TIMESLICE yield points at
 * 10 million yield points per second of PSP time. A yield point is a function entry or a loop
 * back-edge, roughly every 33 Allegrex cycles on a 333 MHz core. That is an estimate, not a
 * measurement. What matters to a run is that it is a fixed number: a guest that does more work
 * sees more time pass, and one that does the same work sees the same time, whatever the host
 * did. It decides guest results, so a picture-gate reference records it. */
#define SCHED_DET_SLICE_US_DEFAULT 100u
#define TIMESLICE 1000           /* yield points between scheduler checks, including VBLANK during UMD init */
#define MAXTHREADS 128

enum { TH_DORMANT = 0, TH_READY, TH_RUNNING, TH_WAIT_DELAY, TH_WAIT_OBJ };
/* Status bits as documented by the public PSPSDK pspthreadman.h (PSP_THREAD_SUSPEND = 8).
 * A suspended thread reports its underlying state ORed with the suspend bit. */
enum { PSP_THREAD_RUNNING = 1, PSP_THREAD_READY = 2, PSP_THREAD_WAITING = 4,
       PSP_THREAD_SUSPEND = 8, PSP_THREAD_STOPPED = 16 };
enum { SCHED_WAKE_NONE = 0, SCHED_WAKE_TIMEOUT, SCHED_WAKE_SIGNAL };
enum { PSP_WAIT_NONE = 0, PSP_WAIT_SLEEP = 1, PSP_WAIT_DELAY = 2, PSP_WAIT_OBJECT = 3 };

/* PSP hardware treats a signed-negative status as an error-shaped non-delete
 * exit and latches SCE_KERNEL_ERROR_ILLEGAL_ARGUMENT.  The boundary probe
 * measured both ThreadMan errors (0x800201a8/0x800201ac) and ordinary -17;
 * positive values propagate.  Delete/self-unload paths do not call this seam. */
static int sched_status_is_negative(int32_t status) {
    return status < 0;
}

/* Thread stacks come out of the user partition [0x08800000, SR_USER_RAM_END),
 * descending from its top. The runtime's own guest-visible stacks (the VBLANK interrupt
 * stack below and the nested host->guest frames, nested_frames.h) live in kernel RAM below
 * the volatile partition, so none of the user partition is withheld from the game: a
 * fixed 21 MB request that fits on a PSP fits here too; an arena ending 1.06 MiB early, at
 * 0x09ef0000, would refuse it. */
#define SR_STACK_ARENA_FLOOR 0x08800000u
#define SR_STACK_ARENA_CEIL  SR_USER_RAM_END
/* Dedicated VBLANK interrupt stack reservation (Issue #98 / PORTING.md Section C-6).
 * 64 KiB region [0x082f0000, 0x08300000) in kernel RAM, directly below the nested
 * host->guest frame region and outside the thread-stack arena, so thread stack
 * allocation can never hand out or collide with the VBLANK interrupt stack. */
#define SR_VBLANK_STACK_SIZE 0x00010000u
#define SR_VBLANK_STACK_TOP  SR_NESTED_FRAME_BASE
#define SR_VBLANK_STACK_BASE (SR_VBLANK_STACK_TOP - SR_VBLANK_STACK_SIZE)

_Static_assert(SR_STACK_ARENA_FLOOR < SR_STACK_ARENA_CEIL,
               "the thread-stack arena must be non-empty");
_Static_assert(SR_VBLANK_STACK_BASE >= 0x08000000u && SR_NESTED_FRAME_END <= 0x08400000u,
               "the runtime's VBLANK stack and nested frames must stay in kernel RAM, "
               "below the volatile partition");
_Static_assert(SR_NESTED_FRAME_END <= SR_STACK_ARENA_FLOOR,
               "the runtime's stacks must lie below the thread-stack arena");
_Static_assert(SR_VBLANK_STACK_TOP == SR_NESTED_FRAME_BASE,
               "the VBLANK reservation must end exactly at the nested-frame region base");
/* The arena's free ranges are disjoint and coalesced, so a live extent separates any two of them:
 * there is at most one more range than live extents. The extents are the thread stacks (one per
 * TCB, MAXTHREADS, and up to SCHED_STACK_EXTEND_MAX extensions of each) and the user partition's
 * High blocks (sched_partition_alloc_high, at most SR_SCHED_ARENA_HIGH_BLOCK_MAX live, recomp.h), so
 * neither a release nor a split finds it full. */
#define SCHED_STACK_EXTEND_MAX 4
#define SR_STACK_RANGE_MAX   (MAXTHREADS * (1 + SCHED_STACK_EXTEND_MAX) + SR_SCHED_ARENA_HIGH_BLOCK_MAX + 1)

/* One guest stack: its user-visible range, the bytes taken for it and where they came from. */
typedef struct {
    uint32_t base;
    uint32_t size;
    uint32_t reservation;
    int      in_partition;
} SchedStack;

typedef struct {
    uint32_t base;
    uint32_t size;
} StackRange;

typedef struct {
    uint32_t uid;
    int      state;
    int      priority;
    int      init_priority;
    uint32_t attr;
    char     name[32];
    uint32_t entry, arglen, argp;
    SrCoro  *coro;               /* this thread's coroutine (sr_coro); NULL until first started */
    int      started;            /* coroutine has begun running its body */
    uint64_t wake;               /* scheduler tick to wake at (TH_WAIT_DELAY) */
    uint32_t wait_obj;           /* object uid this thread waits on (TH_WAIT_OBJ) */
    int      wait_kind;           /* PSP waitType while in TH_WAIT_OBJ (3=sema,4=evf,13=lwmutex) */
    int      pending_wait_kind;   /* latched by sched_set_current_wait_kind for the next block */
    uint32_t wake_result;         /* cancel/delete/release code for this waiter */
    int      wake_result_valid;   /* wake_result is pending for this thread */
    int      wakeups;            /* pending sceKernelWakeupThread count (sleep/wakeup semantics) */
    int      sleeping;           /* 1 while blocked in sceKernelSleepThread[CB] */
    int32_t  exit_status;        /* value passed to sceKernelExitThread */
    uint32_t sp_init, k0_init;   /* initial sp/k0 (to re-seed registers on a restart) */
    uint32_t gp_init;            /* initial $gp; module entry threads override the creator's */
    CpuState saved;              /* register file while not running */
    int      hle_depth;          /* HLE execution depth when suspended */
    int      is_cb_wait;         /* 1 when thread is in callback-aware wait */
    int      callback_depth;     /* callback bodies this thread is inside */
    int      guest_delay;        /* 1 while blocked in sceKernelDelayThread[CB]'s own delay
                                  * (sched_delay_thread_current); 0 for a runtime-internal delay */
    int      deleted;             /* kernel object has been removed; slot may be recycled */
    int      suspended;           /* sceKernelSuspendThread is in effect.  Orthogonal to `state`:
                                   * a suspended thread keeps its READY/WAIT state (a wait still
                                   * completes and records its outcome) but is never selected to
                                   * run, and is never TH_RUNNING because only s_cur is on the CPU. */
    int      wake_cause;          /* why the last timed object wait was released: SCHED_WAKE_NONE
                                   * (callback wake or other), _TIMEOUT (deadline promotion) or
                                   * _SIGNAL (signal, cancel, delete, release).  Recorded at the
                                   * moment of release so a delayed resume cannot change it. */
    int64_t  ready_place;         /* place among the ready threads of its priority, lowest first
                                   * (sched_ready_at_back, sched_ready_at_front) */
    uint64_t wait_order;          /* when its current wait began, among all waits */
    int      to_back;             /* the running thread went behind its equals (a rotation or a
                                   * change of its priority) while it could not be switched out:
                                   * it queues there, not at the front, at its next interruption */
    SrWaitHandle active_wait;    /* only the currently attached semantic block */
    int      resources_released;  /* libc/reent/callback ownership released exactly once */
    int      stack_released;      /* guest stack reservation returned exactly once */
    int      module_start;        /* sched_run's module_start thread: deleted when its entry
                                   * returns (PSP-MODULE-START-001) */
    int      entry_code_pointer;  /* entry came from the guest (sceKernelCreateThread), not from
                                   * the loader: an entry of 0 is a null code pointer (#1375) */
    int      join_waiting;        /* current syscall is waiting for join_target */
    int      join_result_valid;  /* target ended while this waiter was blocked */
    uint32_t join_target;
    uint32_t join_result;
    uint32_t stack_base;          /* user-visible stack range, excluding synthetic TLS */
    uint32_t stack_size;          /* aligned user-visible stack bytes */
    uint32_t stack_reservation;   /* user stack plus synthetic TLS reservation */
    int      stack_in_partition;  /* the stack is a block taken from the user partition's free
                                   * list below its bump pointer, not from the arena above it */
    /* sceKernelExtendThreadStack: the stacks under the current one, outermost first. While a
     * function runs on an extension the four fields above describe that extension. */
    SchedStack under[SCHED_STACK_EXTEND_MAX];
    int      extensions;
    /* Flight-recorder thread snapshot (schema 6). import_active/import_nid hold this
     * thread's sr_import_active/sr_import_nid while it is switched out, so a block records
     * the import the thread itself is inside, never another thread's. */
    int      import_active;
    uint32_t import_nid;
    SrServiceCall service_call;   /* sr_service_call, saved the same way (#5330) */
    int      pc_stale;            /* switched out inside a call: saved.pc is its last yield */
    int      yield_switched;      /* switched out by sr_yield's own switch and not resumed since:
                                   * the one state in which the thread is parked (#2172) */
    int      has_block_nid;       /* the last block happened inside an import */
    uint32_t block_nid;           /* NID of that import */
    int      block_start_valid;   /* block_start_us is the start of the current wait */
    uint64_t block_start_us;      /* virtual time the current wait began */
    /* The last import this thread finished, its return value, and how many times in a row
     * it returned that value: what names a thread that polls a call forever. */
    int      last_import_valid;
    uint32_t last_import_nid;
    uint32_t last_import_ret;
    uint32_t last_import_repeats;
    /* An HLE service thread (sched_create_service_thread, #1139) runs this host function as its
     * body instead of guest code at `entry`. NULL for every guest thread. */
    SrSchedServiceBody service_body;
    void    *service_arg;
    int      service_waiting;     /* parked in sched_service_wait's delay, which a kick ends */
    int      service_kicked;      /* kicked while not waiting: the next wait returns at once */
    int      vblank_waited;       /* a VBLANK wait of this thread has ended (vblank_wait_vcount) */
    uint32_t vblank_wait_vcount;  /* VCOUNT when its last one ended: sceDisplayWaitVblankStartMulti
                                   * counts its periods from there (sched_wait_vblank_periods) */
    int      park_wait;           /* SrParkWait: the block this thread is in whose continuation is
                                   * data (sched_finish_parked_wait), else SR_PARK_NONE */
    int      park_next;           /* SrParkWait: what the next block is (sched_park_next_block) */
    uint64_t park_words[SR_PARK_WORDS]; /* the handler's locals, or sched_preempt_answer's answer */
    uint64_t park_deadline;       /* the deadline of a timed block */
    /* From here on the host's own, which no save state holds. */
    jmp_buf  unwind_jmp;         /* unwind point for clean fiber exit */
    int      has_unwind_jmp;     /* 1 when jump buffer is valid */
    SrAotReturnBoundaryStack aot_return_boundary_stack; /* native return frames owned by this fiber */
    /* A thread a direct state restored (state_direct.h): where its host frames start again. */
    SrResumeFrame *resume_frames; /* owned; freed with the coroutine */
    uint32_t resume_count;
    int      resume_pending;      /* its coroutine has not run since the load */
    int      rt_phase;           /* runtime phase (perf.h) when suspended: attribution
                                  * must follow the RUNNING context, not the last one
                                  * to touch the global, or a blocking syscall's tag
                                  * would be blamed for the code that ran next */
    int      exec_tier;          /* execution-share state (perf.h sr_exec_slice_end) when suspended */
} TCB;
/* How many bytes that is: the comparison of a loaded process with the one that saved reads it from here
 * (display_smoke/generate.py). */
extern uint32_t sched_state_thread_host_bytes;
uint32_t sched_state_thread_host_bytes = (uint32_t)(sizeof(TCB) - offsetof(TCB, unwind_jmp));

static TCB      s_tcb[MAXTHREADS];

/* The import the running guest thread is inside (recomp.h). sr_syscall sets the pair around
 * its handler and restores the outer pair on return; sched_run swaps it per thread. */
uint32_t sr_import_nid;
int      sr_import_active;
SrServiceCall sr_service_call;

static int sched_flight_thread_source(uint32_t index, SrFlightThread *out);

int (*sr_sched_stop_requested)(void) = NULL;
const SrPauseHost *sr_sched_pause_host = NULL;
void (*sr_sched_pause_keep_alive)(void) = NULL;

static int sched_backgrounded(void) {
    return sr_sched_pause_host && sr_sched_pause_host->backgrounded &&
           sr_sched_pause_host->drain && sr_sched_pause_host->backgrounded();
}

typedef struct {
    uint32_t vcount;
    uint64_t host_ms;
    SrPauseSource source;
} SrPauseScriptStep;

static int s_pause_requested;
static int s_guest_reset_requested;
static int s_pause_active;
static SrPauseSource s_pause_source;
static uint64_t s_pause_request_ns;
static uint64_t s_pause_requested_duration_ms;
/* The pause came from a scripted step: it ends at its own host-time deadline even while a
 * presenter frame draws the overlay. */
static int s_pause_script_timed;
static uint64_t s_pause_total_ns;
static uint64_t s_pause_count;
/* #4515, #5929: an away period that no pause covered: its background and
 * foreground edges came in one host poll, so the scheduler never saw the
 * background level, or the level showed and the guest could not be switched
 * out (dispatch suspended) before a poll that SDL held until the return. Every
 * clock read leaves the period out until the next scheduler boundary turns it
 * into one ordinary hold. */
static uint64_t s_away_pending_ns;
/* The away periods the presenter reported while a host event pump was open
 * (s_host_pump_depth). Whether the pump was held, and when it began and ended, decide how
 * much of them is still owed, so they wait here until the outermost pump returns
 * (sched_host_pump_leave). The batch size limits one callback only. Keep every endpoint until
 * the union is measured, so neither a batch boundary nor a nested poll can fill a gap. */
#define SCHED_AWAY_BATCH 32u
static SrAwayPeriod *s_pump_away;
static size_t s_pump_away_n, s_pump_away_cap;
static void sched_away_clear(void) {
    free(s_pump_away);
    s_pump_away = NULL;
    s_pump_away_n = s_pump_away_cap = 0u;
}
/* Host time before this has already been excluded, reported or seen by the guest: the end of the
 * last pause, held pump and away period taken, and the last guest clock read
 * (vtime_take_host_sample). A period never counts anything before it again. */
static uint64_t s_away_floor_ns;
/* A host event pump the window system held (#4335, sched_host_pump_leave): how deep the pump
 * calls are nested, and the holds counted so far. */
static unsigned s_host_pump_depth;
static int s_host_pump_held;         /* the window system reported a hold in the outermost pump */
static int s_host_pump_audio_held;   /* audio_hold ran during the outermost pump */
static uint64_t s_host_block_count;
static int s_pause_exit_reason;
static int s_pause_refusal_reported[SR_PAUSE_REFUSED_STOPPING + 1];
static int s_pause_clock_regression_reported;
static SrPauseScriptStep *s_pause_script_steps;
static size_t s_pause_script_count;
static size_t s_pause_script_index;
static int s_pause_script_loaded;
static int s_pause_script_deferred;
static SrPauseSource s_pause_script_deferred_source;
static uint32_t s_pause_script_deferred_vcount;
static uint32_t s_pause_script_deferred_target_vcount;
static uint64_t s_pause_script_deferred_ns;
static uint64_t s_pause_script_deferred_duration_ms;
static int s_pause_script_deferred_audio_required;
static int s_pause_script_audio_wait_started;
static uint64_t s_pause_script_audio_wait_ns;
static int s_pause_switch_from_yield;

enum {
    SR_PAUSE_EXIT_NONE = 0,
    SR_PAUSE_EXIT_RESUME,
    SR_PAUSE_EXIT_STOP
};

static void sched_pause_script_maybe_request(void);
static void sched_pause_script_load(void);
static void sched_pause_script_dispatch_pending(void);
extern int sr_pause_script_input_pending(uint32_t target_vcount);
static int sched_pause_assert_no_guest(const char *function);

static int sched_pause_assert_no_guest(const char *function) {
#ifdef SR_SCHED_LIVENESS_TEST
    if (s_pause_active) {
        fprintf(stderr, "sched pause invariant: %s ran while the guest was paused\n", function);
        fflush(stderr);
        abort();
    }
#else
    (void)function;
#endif
    return 0;
}

/* A fiber switch or the loss of the lane's thread inside a held COSIM guest lane (#2201).
 * The lane's import refusal and memory rollback would then reach another thread, or never
 * run, so the run stops by name instead. */
#define SCHED_GUEST_LANE_YIELD_LIMIT 200000u   /* "200000" in the stop's text */
static void sched_guest_lane_fatal(const char *what, uint32_t uid) {
    fprintf(stderr,
            "SR_COSIM_FATAL: %s inside the COSIM guest lane (lane thread uid 0x%x, thread uid "
            "0x%x); the lane cannot be rolled back alone, stopping\n",
            what, sr_guest_lane_hold.uid, uid);
    sr_flight_fatal(SR_FLIGHT_KIND_FATAL_HOST, sr_guest_lane_hold.uid, uid, 0u);
    fflush(stderr);
    exit(1);
}

static void sched_destroy_thread_coro(TCB *t) {
    if (!t) return;
    /* Held, the lane's fiber never parks, so nothing destroys it; if anything ever does, the
     * lane's state would outlive it and refuse every later import (#2201). */
    if (sr_guest_lane_hold.held && sr_guest_lane_hold.uid != 0u && t->uid == sr_guest_lane_hold.uid)
        sched_guest_lane_fatal("the lane's thread was destroyed", t->uid);
    if (t->coro) {
        sr_coro_destroy(t->coro);
        t->coro = NULL;
    }
    sr_aot_return_boundary_stack_destroy(&t->aot_return_boundary_stack);
    free(t->resume_frames);
    t->resume_frames = NULL;
    t->resume_count = 0u;
    t->resume_pending = 0;
}

/* Heap-owned semantic records survive nonlocal C-frame abandonment. TCB slots
 * cannot be reused until owner teardown drains these records; numeric handles
 * never recycle, including across thread restarts and fixture resets. */
typedef struct WaitInvocation {
    SrWaitHandle handle;
    TCB *owner;
    uint32_t owner_uid, object;
    uint64_t deadline;
    int callback_enabled, result_valid, thread_join;
    int callback_woke;            /* a callback notification ended the current block */
    int released;                 /* a block has ended, at released_us of virtual time */
    uint64_t released_us;
    uint32_t result;
    SrWaitState state;
    SrWaitDetach detach;
    struct WaitInvocation *next;
} WaitInvocation;
static WaitInvocation *s_wait_invocations;
static SrWaitHandle s_wait_sequence;
static void sched_wait_abandon_owner(TCB *owner);
static void sched_wait_record_wake(TCB *owner, int terminal, uint32_t result);

static int      s_ntcb = 0;
static int      s_interrupted = -1; /* running thread while a handler owns the CPU */
static int      s_cur = -1;      /* index of running thread, -1 = scheduler */
/* The ready queue. PSP-recorded, pspautotests at 49ed32c, tests/threads/scheduling/
 * readyqueue.expected and vblankwake.expected: ready threads of one priority run first in, first
 * out. A thread that becomes ready (woken, started, resumed after a suspension, or given a
 * priority) goes to the back; one that a better thread interrupted goes on first afterwards. */
static int64_t  s_ready_back, s_ready_front;   /* last places given at either end */
static uint64_t s_wait_order;
/* The thread whose delay wait may not expire in the next scheduling decision
 * (sched_delay_current_dispatching); -1 when none. pick_next clears it once it has promoted. */
static int      s_hold_expiry = -1;
static uint32_t s_watchdog_spin_observations;
/* CPU-wide PSP interrupt state.  Because scheduling is suppressed while this is
 * false, an interrupt-disabled state cannot migrate to another guest thread. */
static int      s_interrupts_enabled = 1;
static int      s_dispatch_enabled = 1;
static uint32_t s_dispatch_suspender;      /* UID that last turned dispatch off; 0 outside a thread */
/* At least one display source period elapsed while the CPU interrupt bit was
 * clear, and its single coalesced delivery has not been credited yet.  This is
 * a flag rather than a count on purpose: the measured resume credit is one
 * whether one period or several elapsed under the mask, so ten masked periods
 * and one masked period are indistinguishable to the guest.  See
 * sched_resume_interrupts(). */
static int      s_vblank_masked_pending;
static int      s_vblank_resume_anchor_pending;
/* Interrupt state is a gate on delivery, not a gate on the scheduler clock.  A
 * source bit remains latched until the eligible handler consumes it. */
static uint32_t s_pending_interrupts;
static int      s_servicing_interrupts;
static SrCoro  *s_sched_coro = NULL;
CpuState *s_cpu = NULL;
static SrSchedThreadExitHook s_thread_exit_hook;
static SrSchedWaitExpiredHook s_wait_expired_hook;
/* Read by tools/mem_debug.py: a live debugger refuses CpuState access unless the
 * attached image reports the ABI it was compiled against. */
const uint32_t sr_cpustate_abi_version __attribute__((used)) = SR_CPUSTATE_ABI_VERSION;
const uint32_t sr_guest_ram_end __attribute__((used)) = SR_GUEST_RAM_END;
static uint64_t s_tick = 0;
static uint32_t s_gp = 0x002d0000;        /* module global pointer, inherited by created threads */
static uint32_t s_stack_top = SR_STACK_ARENA_CEIL;  /* sibling thread stacks grow down from here */
static StackRange s_stack_free[SR_STACK_RANGE_MAX];
static int s_stack_free_count;
static int s_stack_allocator_ready;

#ifdef SR_SCHED_LIVENESS_TEST
typedef struct {
    uint32_t uid;
    uint64_t decisions;
    uint64_t selections;
    uint64_t idle;
} SrSchedLivenessOwner;

static SrSchedLivenessOwner s_sched_liveness_owners[SR_SCHED_LIVENESS_MAX_OWNERS];
static unsigned s_sched_liveness_owner_count;
static SrSchedLivenessEvent s_sched_liveness_events[SR_SCHED_LIVENESS_TRACE_CAP];
static uint64_t s_sched_liveness_event_total;
static uint64_t s_sched_liveness_starvation_limit = 64u;
static uint64_t s_sched_liveness_starvation_ages[MAXTHREADS];
static uint32_t s_sched_liveness_owner_uid;
static SrSchedLivenessSnapshot s_sched_liveness;

static int sched_liveness_owner_slot(uint32_t uid) {
    for (unsigned i = 0; i < s_sched_liveness_owner_count; i++)
        if (s_sched_liveness_owners[i].uid == uid) return (int)i;
    if (s_sched_liveness_owner_count >= SR_SCHED_LIVENESS_MAX_OWNERS) return -1;
    unsigned slot = s_sched_liveness_owner_count++;
    s_sched_liveness_owners[slot].uid = uid;
    return (int)slot;
}

static void sched_liveness_sync_owner(void) {
    if (s_cur >= 0 && s_cur < s_ntcb && !s_tcb[s_cur].deleted)
        s_sched_liveness_owner_uid = s_tcb[s_cur].uid;
}

static uint32_t sched_liveness_uid_at(int index) {
    return index >= 0 && index < s_ntcb && !s_tcb[index].deleted
               ? s_tcb[index].uid : 0u;
}

static void sched_liveness_observe_pick(int selected) {
    if (selected < 0 || selected >= s_ntcb) return;
    int selected_priority = s_tcb[selected].priority;
    for (int i = 0; i < s_ntcb; i++) {
        if (s_tcb[i].state != TH_READY || s_tcb[i].suspended || i == selected ||
            s_tcb[i].priority >= selected_priority) {
            s_sched_liveness_starvation_ages[i] = 0;
            continue;
        }
        s_sched_liveness_starvation_ages[i]++;
        if (s_sched_liveness_starvation_ages[i] > s_sched_liveness.max_starvation_age)
            s_sched_liveness.max_starvation_age = s_sched_liveness_starvation_ages[i];
        if (s_sched_liveness_starvation_ages[i] > s_sched_liveness_starvation_limit)
            s_sched_liveness.starvation_violations++;
    }
}

static void sched_liveness_note(uint32_t reason, int selected, uint32_t object_uid) {
    sched_liveness_sync_owner();
    uint32_t owner_uid = s_sched_liveness_owner_uid;
    uint32_t selected_uid = sched_liveness_uid_at(selected);
    uint64_t sequence = s_sched_liveness_event_total++;
    unsigned slot = sequence < SR_SCHED_LIVENESS_TRACE_CAP
                        ? (unsigned)sequence
                        : (unsigned)((sequence - SR_SCHED_LIVENESS_TRACE_CAP) %
                                     SR_SCHED_LIVENESS_TRACE_CAP);
    s_sched_liveness_events[slot] = (SrSchedLivenessEvent){
        sequence, reason, owner_uid, selected_uid, object_uid
    };
    s_sched_liveness.last_owner_uid = owner_uid;
    s_sched_liveness.last_selected_uid = selected_uid;

    if (reason == SR_SCHED_LIVENESS_PICK || reason == SR_SCHED_LIVENESS_PREEMPT) {
        int owner_slot = sched_liveness_owner_slot(owner_uid);
        if (owner_slot >= 0) s_sched_liveness_owners[owner_slot].decisions++;
        s_sched_liveness.decisions++;
        if (selected_uid) {
            int selected_slot = sched_liveness_owner_slot(selected_uid);
            if (selected_slot >= 0) s_sched_liveness_owners[selected_slot].selections++;
        } else {
            int owner_slot_idle = sched_liveness_owner_slot(owner_uid);
            if (owner_slot_idle >= 0) s_sched_liveness_owners[owner_slot_idle].idle++;
        }
        if (reason == SR_SCHED_LIVENESS_PICK) {
            s_sched_liveness.picks++;
            sched_liveness_observe_pick(selected);
        } else {
            s_sched_liveness.preempt_checks++;
        }
    } else if (reason == SR_SCHED_LIVENESS_BLOCK) {
        s_sched_liveness.block_transitions++;
    } else if (reason == SR_SCHED_LIVENESS_WAKE) {
        s_sched_liveness.wake_transitions++;
    } else if (reason == SR_SCHED_LIVENESS_INTERRUPT) {
        s_sched_liveness.interrupt_transitions++;
    }
}

static void sched_liveness_record_wake(uint32_t object_uid, uint64_t count) {
    if (!count) return;
    s_sched_liveness.waiters_readied += count;
    sched_liveness_note(SR_SCHED_LIVENESS_WAKE, -1, object_uid);
}

static void sched_liveness_set_owner(uint32_t uid) {
    s_sched_liveness_owner_uid = uid;
}

void sched_liveness_reset(void) {
    memset(s_sched_liveness_owners, 0, sizeof(s_sched_liveness_owners));
    memset(s_sched_liveness_events, 0, sizeof(s_sched_liveness_events));
    memset(s_sched_liveness_starvation_ages, 0, sizeof(s_sched_liveness_starvation_ages));
    memset(&s_sched_liveness, 0, sizeof(s_sched_liveness));
    s_sched_liveness_owner_count = 0;
    s_sched_liveness_event_total = 0;
    s_sched_liveness_owner_uid = 0;
    s_sched_liveness_starvation_limit = 64u;
}

void sched_liveness_snapshot(SrSchedLivenessSnapshot *out) {
    if (!out) return;
    *out = s_sched_liveness;
    uint64_t total = s_sched_liveness_event_total;
    out->trace_count = (uint32_t)(total < SR_SCHED_LIVENESS_TRACE_CAP
                                      ? total : SR_SCHED_LIVENESS_TRACE_CAP);
}

int sched_liveness_event(unsigned index, SrSchedLivenessEvent *out) {
    if (!out || index >= SR_SCHED_LIVENESS_TRACE_CAP) return 0;
    uint64_t total = s_sched_liveness_event_total;
    uint64_t count = total < SR_SCHED_LIVENESS_TRACE_CAP
                         ? total : SR_SCHED_LIVENESS_TRACE_CAP;
    if (index >= count) return 0;
    uint64_t first = total > SR_SCHED_LIVENESS_TRACE_CAP
                         ? total - SR_SCHED_LIVENESS_TRACE_CAP : 0;
    uint64_t physical = (first + index) % SR_SCHED_LIVENESS_TRACE_CAP;
    *out = s_sched_liveness_events[physical];
    return 1;
}

int sched_liveness_owner_counts(uint32_t uid, uint64_t *decisions,
                                uint64_t *selections, uint64_t *idle) {
    for (unsigned i = 0; i < s_sched_liveness_owner_count; i++) {
        if (s_sched_liveness_owners[i].uid != uid) continue;
        if (decisions) *decisions = s_sched_liveness_owners[i].decisions;
        if (selections) *selections = s_sched_liveness_owners[i].selections;
        if (idle) *idle = s_sched_liveness_owners[i].idle;
        return 1;
    }
    return 0;
}

void sched_liveness_set_starvation_limit(unsigned limit) {
    s_sched_liveness_starvation_limit = limit ? limit : 1u;
}

#define SCHED_LIVENESS_NOTE(reason, selected, object_uid) \
    sched_liveness_note((reason), (selected), (object_uid))
#define SCHED_LIVENESS_OWNER(uid) sched_liveness_set_owner(uid)
#else
#define SCHED_LIVENESS_NOTE(reason, selected, object_uid) ((void)0)
#define SCHED_LIVENESS_OWNER(uid) ((void)0)
#endif

/* Dynamic role-UID capture. Populated by sched_create_thread: the ROOT thread is the
 * first thread ever created (sched_run's module_start thread); the WORKER and LAUNCHER
 * are the threads whose entry matches the build's configured worker/launcher binding
 * (see title_config.h). With no title configuration neither role is ever claimed.
 *
 * All three start UNCAPTURED, not at the HST allocation (0x110 / 0x114 / 0x111):
 * starting there would make them live comparison values before any capture.
 * UIDs are handed out from 0x110 upward, so an ordinary thread in a build with no
 * launcher binding could be allocated 0x111 and then inherit launcher-only treatment
 * (master-reent seeding, skipped guest reent registration) purely by its number. A role
 * UID is an outcome of allocation, never title configuration, so "absent" is represented
 * structurally instead -- SR_ROLE_UID_NONE, a value sr_alloc_uid() never returns.
 *
 * Read them via sched_root_uid() / sched_worker_uid() / sched_launcher_uid() when the
 * number itself is wanted; ask sched_uid_is_*() when the question is "does this thread
 * hold the role", because those fail closed while the role is uncaptured. */
uint32_t g_root_uid     = SR_ROLE_UID_NONE;
uint32_t g_worker_uid   = SR_ROLE_UID_NONE;
uint32_t g_launcher_uid = SR_ROLE_UID_NONE;
static int s_root_seen  = 0;      /* first-created-thread latch (file-scope for the selftest) */

/* Nested host->guest call frames still held when a thread's resources are
 * released.  This should always be zero: it counts release paths that were
 * missed, not frames that were expected to survive. */
static unsigned s_stranded_nested_frames;

/* Defined below, after the virtual-time service and VBLANK frame are declared. */
static void scheduler_progress_time(void);
static void scheduler_latch_due_events(void);
static void vtime_refresh(void);

/* VBLANK episodes the display source has raised that no eligible service point
 * has delivered yet.  This is the runtime's model of the PSP's IF bit for the
 * VBLANK source, and it is a COUNT, not a flag: the hardware re-asserts an
 * interrupt source for every edge that arrives while the previous one is still
 * pending, so a guest that spends two display periods inside one stretch with
 * no service point is owed two handler episodes, not one.  A single pending bit
 * made the guest observe fewer VBLANK episodes than display periods while guest
 * VCOUNT (which has always advanced by the full elapsed count) said otherwise. */
static uint32_t s_pending_vblanks;
/* Undelivered episodes in the batch detached by scheduler_service_pending. */
static uint32_t s_vblank_batch_remaining;
/* In a VBLANK episode: another one follows before any guest thread runs. */
int sched_vblank_more_owed(void) { return s_vblank_batch_remaining != 0u; }
#if defined(__3DS__) || defined(SR_HLE_THREAD_SELFTEST)
/* The software scanout snapshot is repeated within a detached VBLANK batch.
 * Reuse its exact observation until a guest interrupt or a host writer can
 * run. Reset at the batch boundary before resuming any guest thread. */
static int s_scanout_batch_clean;

int sched_scanout_batch_clean(void) { return s_scanout_batch_clean; }

void sched_scanout_mark_clean(void) {
    s_scanout_batch_clean = s_vblank_batch_remaining != 0u;
}

void sched_scanout_invalidate(void) { s_scanout_batch_clean = 0; }
#endif
/* Readout-only prefix of service episodes owed under a previous pace.
 * It can include episodes in the batch currently being serviced. */
static uint64_t s_readout_old_vblanks;
static uint64_t s_readout_old_clock_us;

static void scheduler_service_pending(void);
/* VBLANK episodes scheduler_service_pending has handed to the guest, ever. Read only by
 * sched_vblank_block, which counts how many a wait's own service point delivered (#4656). */
static uint64_t s_vblank_episodes_served;
static void sched_auto_load_reset(void);
static void sched_preempt_timer_arm(void);
static void sched_preempt_timer_rearm(void);
static void sched_alarm_reset(void);
static void scheduler_service_window_timers(void);
static void scheduler_add_time(uint64_t delta);
static uint64_t scheduler_deadline_after(uint64_t delta);

static void sched_ready_at_back(TCB *t) {
    t->state = TH_READY;
    t->ready_place = ++s_ready_back;
    t->to_back = 0;
}
static void sched_ready_at_front(TCB *t) {
    t->state = TH_READY;
    if (!t->to_back) t->ready_place = --s_ready_front;
    t->to_back = 0;
}
/* The thread blocked on obj whose wait began next after `after`'s (NULL: the first). A wake of
 * all of them readies them in this order. Waits that began together go by slot. */
static TCB *sched_next_waiter(uint32_t obj, const TCB *after) {
    TCB *next = NULL;
    for (int i = 0; i < s_ntcb; i++) {
        TCB *t = &s_tcb[i];
        if (t->deleted || t->state != TH_WAIT_OBJ || t->wait_obj != obj) continue;
        if (after && (t->wait_order < after->wait_order ||
                      (t->wait_order == after->wait_order && t <= after))) continue;
        if (!next || t->wait_order < next->wait_order) next = t;
    }
    return next;
}

static TCB *tcb_by_uid(uint32_t uid) {
    for (int i = 0; i < s_ntcb; i++)
        if (!s_tcb[i].deleted && s_tcb[i].uid == uid) return &s_tcb[i];
    return NULL;
}

static uint32_t resolve_thread_uid(uint32_t uid) {
    return uid ? uid : (s_cur >= 0 ? s_tcb[s_cur].uid : 0);
}

/* Guest stacks live in a descending arena, but deletion must return the exact
 * range rather than permanently consuming the high-water mark.  A small
 * first-fit range list is sufficient here: there are at most MAXTHREADS thread
 * stacks and SR_SCHED_ARENA_HIGH_BLOCK_MAX High blocks live (SR_STACK_RANGE_MAX),
 * and every release coalesces adjacent ranges before another allocation can
 * split them.  The allocator owns only the synthetic PSP stack
 * plus TLS reservation; the host coroutine stack is released by sr_coro_destroy. */
static void stack_ranges_update_top(void) {
    uint32_t top = SR_STACK_ARENA_FLOOR;
    for (int i = 0; i < s_stack_free_count; i++) {
        uint32_t end = s_stack_free[i].base + s_stack_free[i].size;
        if (end > top) top = end;
    }
    s_stack_top = top;
}

static void stack_ranges_reset(void) {
    s_stack_free_count = 1;
    s_stack_free[0].base = SR_STACK_ARENA_FLOOR;
    s_stack_free[0].size = SR_STACK_ARENA_CEIL - SR_STACK_ARENA_FLOOR;
    s_stack_allocator_ready = 1;
    stack_ranges_update_top();
}

/* Live thread-stack reservations, as the HLE user partition sees them (hle.c): the
 * lowest live reservation at or above addr (the arena ceiling when none). */
uint32_t sched_guest_stack_floor_above(uint32_t addr) {
    uint32_t floor = SR_STACK_ARENA_CEIL;
    for (int i = 0; i < s_ntcb; i++) {
        const TCB *t = &s_tcb[i];
        /* A stack in a free block below the bump pointer is not the partition's top. */
        if (t->stack_reservation == 0u || t->stack_released || t->stack_in_partition) continue;
        if (t->stack_base >= addr && t->stack_base < floor) floor = t->stack_base;
    }
    for (int i = 0; i < s_ntcb; i++) {
        const TCB *t = &s_tcb[i];
        for (int k = 0; k < t->extensions; k++)
            if (!t->under[k].in_partition && t->under[k].base >= addr && t->under[k].base < floor)
                floor = t->under[k].base;
    }
    return floor;
}

uint32_t sched_guest_stack_floor(void) { return sched_guest_stack_floor_above(0u); }

/* 1 when a live thread stack, from either source, touches [base, end). */
int sched_guest_stack_overlaps(uint32_t base, uint32_t end) {
    for (int i = 0; i < s_ntcb; i++) {
        const TCB *t = &s_tcb[i];
        if (t->stack_reservation == 0u || t->stack_released) continue;
        if (t->stack_base < end && t->stack_base + t->stack_reservation > base) return 1;
        for (int k = 0; k < t->extensions; k++)
            if (t->under[k].base < end && t->under[k].base + t->under[k].reservation > base) return 1;
    }
    return 0;
}

/* The HLE user partition (hle.c) installs a check that refuses a stack range it has
 * handed out. A callback rather than a link-time reference: several fixtures link
 * sched.c without hle.c, and with no check installed every range is accepted. */
static SrSchedStackRangeRefusal s_stack_range_refusal;
void sched_set_stack_range_refusal(SrSchedStackRangeRefusal refusal) { s_stack_range_refusal = refusal; }

/* The same partition's free blocks below its bump pointer (hle.c), for a stack no range above it
 * holds. Unset in fixtures that link sched.c without hle.c: there every stack is an arena range. */
static SrSchedPartitionHoleAlloc s_partition_hole_alloc;
static SrSchedPartitionHoleRelease s_partition_hole_release;
void sched_set_partition_hole_allocator(SrSchedPartitionHoleAlloc alloc,
                                        SrSchedPartitionHoleRelease release) {
    s_partition_hole_alloc = alloc;
    s_partition_hole_release = release;
}

/* A PSP allocates a thread stack from the high end of the user partition: the highest free
 * block that holds the request, carved from that block's top. Measured on a PSP-3000
 * (PSP-THREAD-K0-001, docs/HARDWARE_ORACLE.md): the probe's main thread, created by its
 * module_start, holds [0x09f80000, 0x09fc0000); the module-start thread's own 256 KiB stack
 * above it was released when module_start returned, and a new 0x4000-byte thread got
 * [0x09ffc000, 0x0a000000), the top of that released block, not the space directly below
 * the main thread. The free list is sorted by address, so the search runs from its end. */
static int stack_range_alloc(uint32_t size, uint32_t *base_out) {
    if (!s_stack_allocator_ready) stack_ranges_reset();
    if (!base_out || size == 0u) return 0;
    for (int i = s_stack_free_count - 1; i >= 0; i--) {
        StackRange *range = &s_stack_free[i];
        if (range->size < size) continue;
        uint32_t base = range->base + range->size - size;
#if defined(SR_LITE_COMPACT_MEMORY) || SR_GAME_RAM_MIB > 32
        /* The ELF can fill the stack arena before the HLE partition exists. */
        if ((base & ~0xfffu) < sr_loaded_end()) return 0;
#endif
        range->size -= size;
        if (range->size == 0u) {
            for (int j = i + 1; j < s_stack_free_count; j++)
                s_stack_free[j - 1] = s_stack_free[j];
            s_stack_free_count--;
        }
        *base_out = base;
        stack_ranges_update_top();
        return 1;
    }
    return 0;
}

/* hle.c: told after a thread stack or High block's owner gives it back to the arena, so the user
 * partition can take back the part of it that lies below its bump pointer
 * (partition_arena_released). NULL: not told. */
static SrSchedArenaRelease s_arena_release_hook;

void sched_set_arena_release_hook(SrSchedArenaRelease release) { s_arena_release_hook = release; }

/* The program's own work at each delivered VBLANK (recomp.h). NULL: none. */
static void (*s_vblank_host)(void);

void sched_set_vblank_host(void (*host)(void)) { s_vblank_host = host; }

/* Put [base, base+size) back among the arena's free ranges. stack_range_release() below is the
 * owner's release; a create that took a range and then refused it calls this one directly: the
 * range never had an owner, and the partition is not told. */
static void stack_range_return(uint32_t base, uint32_t size) {
    if (!s_stack_allocator_ready || base == 0u || size == 0u) return;
    if (base < SR_STACK_ARENA_FLOOR || base > SR_STACK_ARENA_CEIL ||
        size > SR_STACK_ARENA_CEIL - base) {
        fprintf(stderr, "FATAL: refusing to release invalid guest stack range [0x%08x,0x%08x)\n",
                base, base + size);
        abort();
    }
    int pos = 0;
    while (pos < s_stack_free_count && s_stack_free[pos].base < base) pos++;
    /* Coalesce first: a release that touches a free neighbour never needs a new slot. */
    const int joins_prev = pos > 0 &&
                           s_stack_free[pos - 1].base + s_stack_free[pos - 1].size == base;
    const int joins_next = pos < s_stack_free_count && base + size == s_stack_free[pos].base;
    if (joins_prev && joins_next) {
        s_stack_free[pos - 1].size += size + s_stack_free[pos].size;
        for (int j = pos + 1; j < s_stack_free_count; j++)
            s_stack_free[j - 1] = s_stack_free[j];
        s_stack_free_count--;
    } else if (joins_prev) {
        s_stack_free[pos - 1].size += size;
    } else if (joins_next) {
        s_stack_free[pos].base = base;
        s_stack_free[pos].size += size;
    } else {
        /* Unreachable while SR_STACK_RANGE_MAX bounds the live extents: a broken invariant. */
        if (s_stack_free_count >= SR_STACK_RANGE_MAX) {
            fprintf(stderr, "FATAL: guest stack range table exhausted while releasing "
                            "[0x%08x,0x%08x)\n", base, base + size);
            abort();
        }
        for (int j = s_stack_free_count; j > pos; j--)
            s_stack_free[j] = s_stack_free[j - 1];
        s_stack_free[pos] = (StackRange){base, size};
        s_stack_free_count++;
    }
    stack_ranges_update_top();
}

static void stack_range_release(uint32_t base, uint32_t size) {
    if (!s_stack_allocator_ready || base == 0u || size == 0u) return;
    stack_range_return(base, size);
    if (s_arena_release_hook) s_arena_release_hook(base, size);
}

/* For the HLE user partition (hle.c): whether the arena holds `addr`. Outside the arena it holds
 * nothing: 1, with *end_out the arena's floor (an address below it) or UINT32_MAX (above it).
 * Inside it: 1 when a free range holds it, with *end_out the end of that range; 0 when a live
 * thread stack or High block holds it, with *end_out the start of the next free range above it
 * (the arena ceiling when none). */
int sched_stack_arena_free_at(uint32_t addr, uint32_t *end_out) {
    if (!s_stack_allocator_ready) stack_ranges_reset();
    if (addr < SR_STACK_ARENA_FLOOR) { *end_out = SR_STACK_ARENA_FLOOR; return 1; }
    if (addr >= SR_STACK_ARENA_CEIL) { *end_out = UINT32_MAX; return 1; }
    uint32_t next = SR_STACK_ARENA_CEIL;
    for (int i = 0; i < s_stack_free_count; i++) {
        const uint32_t base = s_stack_free[i].base, end = base + s_stack_free[i].size;
        if (addr >= base && addr < end) {
            *end_out = end;
            return 1;
        }
        if (base > addr && base < next) next = base;
    }
    *end_out = next;
    return 0;
}

/* A High block of the user partition (sceKernelAllocMemoryBlock placement 1). A PSP takes High
 * blocks and thread stacks from the top of the same user partition, so a High block is carved from
 * this descending arena: the highest address at which a free range holds it below `ceiling` (the
 * partition's top), which is the PSP_SMEM_High rule. The partition's refusal applies as for a
 * stack, so a block never reaches memory the partition has handed out. Returns 1 with the block's
 * low address in *base_out, 0 when no range fits. */
int sched_partition_alloc_high(uint32_t size, uint32_t ceiling, uint32_t *base_out) {
    return sched_partition_alloc_high_aligned(size, 1u, ceiling, base_out);
}

/* The same with the block's low address rounded down to `align` (a power of two; 1 for none), the
 * HighAligned (4) rule measured by PSP-KERNEL-PARTITION-001: (top - size) rounded down. A range
 * that holds the block only unaligned is passed over for the next lower one, and of several ranges
 * that hold it the highest is taken, not the best fit (PSP-KERNEL-PARTITION-003, measured). The
 * block never starts below its range, which would put it over memory in use. */
int sched_partition_alloc_high_aligned(uint32_t size, uint32_t align, uint32_t ceiling,
                                       uint32_t *base_out) {
    if (!s_stack_allocator_ready) stack_ranges_reset();
    if (!base_out || size == 0u || align == 0u || (align & (align - 1u)) != 0u) return 0;
    for (int i = s_stack_free_count - 1; i >= 0; i--) {
        StackRange *range = &s_stack_free[i];
        uint32_t end = range->base + range->size;
        if (end > ceiling) end = ceiling;
        if (end <= range->base || end - range->base < size) continue;
        uint32_t base = (end - size) & ~(align - 1u);
        if (base < range->base) continue;
#if defined(SR_LITE_COMPACT_MEMORY) || SR_GAME_RAM_MIB > 32
        if ((base & ~0xfffu) < sr_loaded_end()) return 0;
#endif
        if (s_stack_range_refusal && s_stack_range_refusal(base, base + size)) return 0;
        uint32_t range_end = range->base + range->size;
        if (base + size < range_end) {
            /* The block sits below the range's top: keep the part above it as its own range. */
            if (s_stack_free_count >= SR_STACK_RANGE_MAX) return 0;
            for (int j = s_stack_free_count; j > i + 1; j--) s_stack_free[j] = s_stack_free[j - 1];
            s_stack_free[i + 1] = (StackRange){base + size, range_end - (base + size)};
            s_stack_free_count++;
            range = &s_stack_free[i];
        }
        range->size = base - range->base;
        if (range->size == 0u) {
            for (int j = i + 1; j < s_stack_free_count; j++)
                s_stack_free[j - 1] = s_stack_free[j];
            s_stack_free_count--;
        }
        *base_out = base;
        stack_ranges_update_top();
        return 1;
    }
    return 0;
}

/* Return a High block to the arena it came from. */
void sched_partition_release_high(uint32_t base, uint32_t size) { stack_range_release(base, size); }

/* Live High blocks are not thread stacks, so sched_guest_stack_floor_above does not see them; the
 * partition adds its own (hle.c user_partition_top). */

/* sched_init: one-shot initializer for the cooperative scheduler.
 *
 * SEMANTICS: This function is called ONCE at process startup, before any guest
 * threads are created.  Calling it a second time after live coroutines/TCBs
 * exist would:
 *   - discard coroutine pointers without destroying them (fiber/stack leak);
 *   - zero the TCB table while coroutines reference it (use-after-free);
 *   - lose all role-UID captures (g_root/worker/launcher_uid) and libc records.
 *
 * It is NOT a safe runtime reset.  Tests that need a clean scheduler world
 * must use the white-box reset_sched() helper in sched_selftest.c, which
 * is NOT compiled into the production binary.
 *
 * What sched_init resets: TCB array, scheduling
 *   counters (s_ntcb, s_cur, the ready and wait order, s_tick), s_root_seen, interrupt
 *   state, and the sr_timeslice.
 * What sched_init intentionally does NOT reset (they must persist after init
 *   or are owned by the caller):
 *   - g_root/worker/launcher_uid (populated dynamically at create time);
 *   - none of the stack ranges survive this one-shot initialization; later
 *     deletion returns ranges through the allocator below;
 *   - s_gp (global pointer seeded by the driver from the module header);
 *   - virtual-time and pacing state (populated lazily on first vblank);
 *   - sr_sched_on (set here, never reset after init). */
static uint32_t sr_rt_current_pc(void);
static uint32_t sr_rt_current_uid(void);
static void sched_transfer_reset(void);
static uint64_t sched_transfer_wake_deadline(void);

void sched_init(CpuState *cpu) {
    sr_flight_init();
    sr_flight_set_thread_source(sched_flight_thread_source);
    sr_watch_set_thread_source(sched_current_uid);
    sr_aot_return_boundaries_reset();
    for (int i = 0; i < MAXTHREADS; i++)
        sr_aot_return_boundary_stack_destroy(&s_tcb[i].aot_return_boundary_stack);
    s_cpu = cpu;
    sr_rt_pc_fn = sr_rt_current_pc;
    sr_rt_uid_fn = sr_rt_current_uid;
    if (cpu->r[28] != 0u) s_gp = cpu->r[28];           /* the driver seeded gp from the module's # init */
    s_sched_coro = sr_coro_main();
    sr_dispatch_host_stack_remaining = sr_coro_stack_remaining;
    sr_dispatch_host_stack_top = sr_coro_stack_top;
    sr_sched_on = 1;
    s_interrupts_enabled = 1;
    s_dispatch_enabled = 1;
    s_pending_interrupts = 0;
    s_servicing_interrupts = 0;
    s_vblank_masked_pending = 0;
    atomic_store_explicit(&sr_timeslice, TIMESLICE, memory_order_relaxed);

    memset(s_tcb, 0, sizeof(s_tcb));
    s_ntcb = 0;
    s_cur = s_interrupted = -1;
    s_ready_back = s_ready_front = 0;
    s_wait_order = 0;
    s_hold_expiry = -1;
    s_watchdog_spin_observations = 0;
    s_root_seen = 0;
    s_tick = 0;
    s_guest_reset_requested = 0;
    sched_transfer_reset();
    sched_auto_load_reset();
    s_pause_requested = 0;
    s_pause_active = 0;
    s_pause_source = SR_PAUSE_SRC_USER;
    s_pause_request_ns = 0;
    s_pause_requested_duration_ms = 0;
    s_pause_script_timed = 0;
    s_pause_total_ns = 0;
    s_pause_count = 0;
    s_away_pending_ns = 0;
    sched_away_clear();
    s_away_floor_ns = 0u;
    s_pause_exit_reason = SR_PAUSE_EXIT_NONE;
    memset(s_pause_refusal_reported, 0, sizeof(s_pause_refusal_reported));
    s_pause_clock_regression_reported = 0;
#ifdef SR_SCHED_LIVENESS_TEST
    sched_liveness_reset();
#endif
    stack_ranges_reset();
    sched_alarm_reset();
}

uint32_t sched_current_uid(void) { return s_cur >= 0 ? s_tcb[s_cur].uid : 0; }

/* Replay checkpoints (#2147, replay_checkpoint.h): a read-only visit of every live thread in
 * table order. The running thread's registers are the live s_cpu, not its last save. */
void sched_for_each_thread_cpu(SrSchedThreadVisit visit, void *ctx) {
    for (int i = 0; i < s_ntcb; i++) {
        const TCB *t = &s_tcb[i];
        if (t->deleted) continue;
        const CpuState *cpu = (i == s_cur && s_cpu) ? s_cpu : &t->saved;
        visit(ctx, t->uid, t->state, t->priority, t->wait_obj, cpu);
    }
}

int sched_guest_thread_running(void) {
    return s_cur >= 0 && s_sched_coro && sr_coro_current() != s_sched_coro;
}

void sched_request_guest_reset(void) {
    s_guest_reset_requested = 1;
}

void sched_set_thread_exit_hook(SrSchedThreadExitHook hook) {
    s_thread_exit_hook = hook;
}

void sched_set_wait_expired_hook(SrSchedWaitExpiredHook hook) {
    s_wait_expired_hook = hook;
}

int sched_thread_set_gp(uint32_t uid, uint32_t gp) {
    if (uid == 0u) return -1;
    TCB *t = tcb_by_uid(resolve_thread_uid(uid));
    if (!t || t->deleted || t->state != TH_DORMANT || t->started) return -1;
    t->gp_init = gp;
    t->saved.r[28] = gp;
    return 0;
}
uint32_t sched_root_uid(void)     { return g_root_uid; }
uint32_t sched_worker_uid(void)    { return g_worker_uid; }
uint32_t sched_launcher_uid(void) { return g_launcher_uid; }

int sched_role_uid_captured(uint32_t role_uid) { return role_uid != SR_ROLE_UID_NONE; }

/* The one place a role question is answered. Both halves fail closed:
 *   - an uncaptured role matches no thread at all, so a build with no worker/launcher
 *     binding can never grant role treatment to an ordinary thread by its number;
 *   - UID 0 is PSP's "current thread" / "no current thread" value and is never a real
 *     thread identity, so it can never satisfy a captured-role test either. Without
 *     that guard, sched_current_is_worker() with no current thread would compare 0
 *     against 0 the moment any sentinel scheme used zero for "absent". */
static int role_uid_matches(uint32_t role_uid, uint32_t uid) {
    if (role_uid == SR_ROLE_UID_NONE) return 0;
    if (uid == SR_ROLE_UID_NONE || uid == 0u) return 0;
    return role_uid == uid;
}

int sched_uid_is_root(uint32_t uid)     { return role_uid_matches(g_root_uid, uid); }
int sched_uid_is_worker(uint32_t uid)   { return role_uid_matches(g_worker_uid, uid); }
int sched_uid_is_launcher(uint32_t uid) { return role_uid_matches(g_launcher_uid, uid); }
int sched_current_is_worker(void)       { return sched_uid_is_worker(sched_current_uid()); }
int sched_current_is_launcher(void)     { return sched_uid_is_launcher(sched_current_uid()); }
uint32_t sr_thread_k0(void)        { return s_cur >= 0 ? s_tcb[s_cur].k0_init : 0; }

/* Clearing the interrupt bit is a point on the display timeline, and every
 * period before that point asserted its interrupt with delivery still enabled.
 * Consume them here, while the bit is still set, so they are credited to the
 * regime they actually elapsed in.
 *
 * Without this the periods stay undiscovered until some later latch, and the
 * most frequent later latch is the one sched_resume_interrupts() performs
 * before restoring the bit -- which classifies them as masked and drops them.
 * A title that brackets its allocator with CpuSuspendIntr/CpuResumeIntr
 * thousands of times a second therefore loses most of its VCOUNT to a
 * discovery-time artifact, with the mask itself held for a negligible
 * fraction of wall time.
 *
 * vtime_refresh() rather than scheduler_progress_time(): the latter injects a
 * fixed deterministic quantum in turbo mode, which at this call frequency
 * would run the virtual clock away from the run.  This samples the clock (in
 * paced mode) and latches what is already due, and never services or
 * schedules -- no guest handler may run from inside CpuSuspendIntr. */
/* Entering a masked window.
 *
 * No clamp here may "keep exactly one owed episode": such a clamp destroys
 * periods that elapsed with the I-bit SET, and that is the wrong half of the
 * level to collapse.  Two different things are being modelled and only one of them
 * is a level:
 *
 *   - Edges that arrive while IE is CLEAR collapse.  HARDWARE_MEASURED
 *     (display-mask-vcount, PSP-3001 / 6.61-ARK, 12/12 trials at 4/16.7/30/50 ms):
 *     however many source periods the window covered, resume produces exactly ONE
 *     coalesced delivery and credits VCOUNT exactly one.  That is
 *     s_vblank_masked_pending, a flag, and it is the rule this file implements.
 *
 *   - Edges that arrived while IE was SET do NOT collapse.  That is the runtime's own
 *     documented model rather than a guess: with the I-bit set the source latch advances
 *     guest VCOUNT by every elapsed period (docs/ARCHITECTURE.md, display domain), so
 *     those periods are counted as owed, and a clamp that destroys the delivery leaves the
 *     guest with a VCOUNT claiming periods the VBLANK handler never saw.  It also matches
 *     the qualified record: the coalesced delivery in PSP-DISPLAY-001 was observed across
 *     a MASKED window, so the collapse it measured is the window's, not the backlog's.
 *     The runtime only recognises an interrupt at a service point, so a period that came
 *     due inside a long syscall is still owed when the guest masks -- and such a clamp's
 *     only caller is sceKernelCpuSuspendIntr, so a title that masks around every allocation
 *     pays the whole cost.  A/B on the flagship (one build, 480 s runs, machine otherwise
 *     idle): with the clamp, 1,337 episodes owed and never delivered over 419 presenting
 *     seconds -- 3.19 Hz -- and a delivered rate of 56.73 Hz against the 59.94 Hz source,
 *     so the two agree to 0.02 Hz and the clamp is the entire residual; without it, three
 *     runs measured 59.86, 59.93 and 59.94 Hz with dropped=0.
 *
 * So the backlog is left intact here and delivered at the next eligible service point,
 * which is the resume.  No guest handler may run from inside sceKernelCpuSuspendIntr, so
 * deferring is the only option -- and it is a latency artifact of the runtime, not a
 * semantic one. */
static void sched_enter_masked(void) {
    vtime_refresh();
    s_vblank_masked_pending = 0;
}

uint32_t sched_suspend_interrupts(void) {
    uint32_t previous = s_interrupts_enabled ? 1u : 0u;
    if (previous) sched_enter_masked();
    s_interrupts_enabled = 0;
    return previous;
}

void sched_resume_interrupts(uint32_t state) {
    /* SuspendIntr returns exactly the prior I-bit (0 or 1).  Do not treat an
     * arbitrary guest value as an enable request: the hardware probe leaves
     * the CPU disabled for an invalid token such as 0xDEADBEEF, and ignoring
     * that malformed restore avoids manufacturing an interrupt transition. */
    if (state > 1u) return;
    if (!state) {
        if (s_interrupts_enabled) sched_enter_masked();
        s_interrupts_enabled = 0;
        return;
    }
    if (s_servicing_interrupts) {
        s_interrupts_enabled = 1;
        return;
    }

    /* Resume is a scheduler boundary: host time is sampled, elapsed source
     * events are latched, eligible handlers run in priority order, and a
     * higher-priority waiter may preempt the interrupted thread.  When this is
     * the disabled->enabled transition, account the elapsed interval before
     * restoring the I-bit.  Otherwise a period first discovered by ResumeIntr
     * would be misclassified as enabled time and spuriously advance VCOUNT even
     * though the complete interval elapsed under the mask. */
    int was_enabled = s_interrupts_enabled;
    int timers_first = 0;
    if (!was_enabled)
        scheduler_progress_time();
    s_interrupts_enabled = 1;
    if (!was_enabled && s_vblank_masked_pending) {
        /* The window's own VBLANK runs after the timers that came due with it. An episode owed
         * from before the window is older than both and keeps its place in front. */
        timers_first = s_pending_vblanks == 0u;
        /* HARDWARE_MEASURED (PSP-3001 / 6.61-ARK, 12/12 trials at each of
         * 4/16.7/30/50 ms): however many source periods elapsed under the mask,
         * resume credits VCOUNT exactly ONE -- +1 when one period crossed, +1
         * when multiple crossed, and +0 at 4 ms where none did.  Never N, and
         * never zero when a period did become pending. */
        sr_display_advance_vcount(1u);
        if (g_ace_on) ace_note_display_masked();
        /* ... and the measured interrupt-conformance record is one coalesced
         * VBLANK handler delivery on resume, not a VCOUNT credit with no event.
         * Owe that episode explicitly instead of leaving it to the source bit:
         * with a pre-mask backlog still owed, the delivery loop takes its count
         * from the backlog and the bit is consumed by the same batch, so the
         * window's own edge would otherwise never be delivered at all. */
        if (s_pending_vblanks < UINT32_MAX) {
            s_pending_vblanks++;
            sr_perf_vblank_coalesced();
        }
        s_vblank_resume_anchor_pending = 1;
        s_vblank_masked_pending = 0;
    }
    if (was_enabled)
        scheduler_progress_time();
    if (timers_first) scheduler_service_window_timers();
    scheduler_latch_due_events();
    scheduler_service_pending();
    (void)sched_preempt_answer(0u);   /* the call's last act, and its answer */
}

int sched_interrupts_enabled(void) {
    return s_interrupts_enabled;
}

/* An interrupt episode is running (scheduler_service_pending): on a PSP its handler runs with the
 * CPU's interrupts off, so no other interrupt is taken until it returns. */
int sched_servicing_interrupts(void) {
    return s_servicing_interrupts;
}

int sched_is_intr_context(void) {
    return s_cur < 0;
}

/* A guest handler that a PSP runs in an interrupt, called from a thread's own import (a GE signal
 * handler, hle_route.c): between the two calls it is an interrupt episode like the scheduler's own.
 * No thread switch and no other interrupt comes before the handler returns. The caller makes the
 * switch the handler owes (sched_preempt) once its own state allows one. */
SrSchedHandlerFrame sched_interrupt_handler_enter(void) {
    const SrSchedHandlerFrame frame = { s_cur, s_servicing_interrupts };
    if (s_cur >= 0) s_interrupted = s_cur;
    s_cur = -1;
    s_servicing_interrupts = 1;
    return frame;
}

void sched_interrupt_handler_leave(SrSchedHandlerFrame frame) {
    s_cur = frame.cur;
    if (s_cur >= 0) s_interrupted = -1;
    s_servicing_interrupts = frame.servicing;
}

uint32_t sched_suspend_dispatch(void) {
    if (!s_interrupts_enabled) return 0x80020066u; /* SCE_KERNEL_ERROR_CPUDI */
    uint32_t previous = s_dispatch_enabled ? 1u : 0u;
    s_dispatch_enabled = 0;
    s_dispatch_suspender = sched_current_uid();
    return previous;
}

uint32_t sched_resume_dispatch(uint32_t state) {
    if (!s_interrupts_enabled) return 0x80020066u; /* SCE_KERNEL_ERROR_CPUDI */
    s_dispatch_enabled = state ? 1 : 0;
    if (s_dispatch_enabled) return sched_preempt_answer(0u);
    s_dispatch_suspender = sched_current_uid();
    return 0u;
}

int sched_dispatch_enabled(void) {
    return s_dispatch_enabled;
}

int sched_current_suspended_dispatch(void) {
    return s_cur >= 0 && !s_dispatch_enabled && s_dispatch_suspender == s_tcb[s_cur].uid;
}

/* Is the CPU in a state where a thread is allowed to enter a genuine wait?
 *
 * PSPAutotests tests/intr/waits.expected records that a blocking ThreadMan call
 * returns SCE_KERNEL_ERROR_CAN_NOT_WAIT (0x800201a7) both with CPU interrupts
 * disabled and with thread dispatch disabled -- two independent states that the
 * same oracle proves are NOT aliases of each other (sceIoWaitAsyncCB L278/L279
 * and sceAudioOutputBlocking L230/L231 differ between the two columns).
 *
 * This is deliberately a STATE QUERY and nothing more. It carries no policy: it
 * does not know which APIs block, and it must never be lifted into a universal
 * pre-handler gate. waits.expected rules that out directly -- sceKernelWaitEventFlag
 * with mode 0xFF returns ILLEGAL_MODE ahead of the context error (L72/L73), and
 * sceKernelWaitThreadEnd(0) returns ILLEGAL_THID ahead of it (L204/L205). Error
 * precedence is per-API, so each handler asks this question at its own point,
 * after its own validation and only once it has established that this particular
 * invocation would genuinely block. */
int sched_wait_permitted(void) {
    return s_interrupts_enabled && s_dispatch_enabled;
}

/* Does the running thread already hold a banked sceKernelWakeupThread count?
 * sceKernelSleepThread[CB] consumes one instead of blocking, so a sleep that will
 * be satisfied from the wakeup count is not a genuine wait and is not subject to
 * the context restriction. Pure read: the count is consumed by sched_thread_sleep,
 * never here. */
int sched_current_has_pending_wakeup(void) {
    if (s_cur < 0) return 0;
    return s_tcb[s_cur].wakeups > 0;
}

/* Non-consuming counterpart to sched_take_current_join_result(). A handler that is
 * about to REJECT a join must not take the banked result on its way out, so the
 * "would this block?" question has to be answerable without side effects. */
int sched_current_join_result_pending(uint32_t uid) {
    if (s_cur < 0) return 0;
    TCB *t = &s_tcb[s_cur];
    return t->join_result_valid && t->join_target == uid;
}

void sched_raise_interrupt(uint32_t source) {
    s_pending_interrupts |= source;
    SCHED_LIVENESS_NOTE(SR_SCHED_LIVENESS_INTERRUPT, -1, source);
}

uint32_t sched_pending_interrupts(void) {
    return s_pending_interrupts;
}

/* Accessor for the HLE callback dispatcher: the callback code in hle.c (a separate
 * translation unit) needs to mutate CpuState in interrupt context, so we expose the
 * live CpuState pointer. $gp is not exposed separately: callbacks inherit it
 * from the interrupted thread's context rather than a callback-global value. */
CpuState *sr_cpu_for_callbacks(void) { return s_cpu; }

/* If `addr` points at a short NUL-terminated printable string in guest RAM, copy it
 * into `out` and return 1; otherwise return 0 and leave `out` untouched.  A stalled
 * RUNNING thread is almost always looping on a name/path/id lookup, and its argument
 * registers are the only handle on WHICH name -- the pointers themselves cannot be
 * resolved once the process is gone.  Deliberately conservative: bounded length,
 * printable ASCII only, and span-validated, so a register holding an integer or a
 * struct pointer is simply not reported rather than dumping arbitrary memory. */
static int sched_guest_cstr(uint32_t addr, char *out, size_t out_sz) {
    if (addr == 0u || out_sz < 2u) return 0;
    size_t max = out_sz - 1u;
    for (size_t i = 0; i < max; i++) {
        uint32_t current;
        if (i > UINT32_MAX || !sr_size_add_ok(addr, (uint32_t)i, &current) ||
            !sr_inrange(current)) return 0;
        unsigned char c = sr_r8(current);
        if (c == 0u) { out[i] = 0; return i > 0u; }   /* empty string is not informative */
        if (c < 0x20u || c > 0x7eu) return 0;
        out[i] = (char)c;
    }
    return 0;   /* no terminator within the window: not a short string */
}

/* Fallback for a register that points into guest RAM but does not hold a clean
 * short string: show the leading bytes so a truncated, non-ASCII, or structured
 * buffer is still identifiable instead of vanishing from the dump. */
static int sched_guest_hexdump(uint32_t addr, char *out, size_t out_sz) {
    enum { N = 16 };
    if (addr == 0u || out_sz < (size_t)(N * 3 + 1)) return 0;
    for (int i = 0; i < N; i++) {
        uint32_t current;
        if (!sr_size_add_ok(addr, (uint32_t)i, &current) || !sr_inrange(current)) return 0;
        snprintf(out + i * 3, 4, "%02x ", sr_r8(current));
    }
    out[N * 3 - 1] = 0;
    return 1;
}

/* Threads blocked in sceDisplayWaitVblankStart wait on this object; deliver_vblank readies
 * them, so the render loop draws exactly once per delivered vblank instead of spinning. */
#define VBLANK_WAIT_OBJ 0x56424c4bu   /* "VBLK" */
/* sceCtrl's blocking reads park on CTRL_WAIT_OBJ (shared via recomp.h), so a thread dump
 * can name the wait instead of printing a bare cookie. */

/* Diagnostic: dump every thread's state, entry, saved PC, and what it waits on. Reveals a thread
 * blocked on a sema/event that is never signalled (a likely scene-transition gate). */
/* The watchdog dumps name what a stalled thread is doing. The kernel objects and the NID
 * names live in hle.c, which installs these when it initializes; without them (the white-box
 * scheduler selftest) the dumps keep only the scheduler's own fields. */
static SrSchedWaitDescriber s_wait_describer;
static SrSchedNidNamer s_nid_namer;

void sched_set_watchdog_describers(SrSchedWaitDescriber describe, SrSchedNidNamer name) {
    s_wait_describer = describe;
    s_nid_namer = name;
}

/* Called by sr_syscall when an import returns on the current thread. */
void sched_note_import_return(uint32_t nid, uint32_t ret) {
    if (s_cur < 0 || s_cur >= s_ntcb) return;
    TCB *t = &s_tcb[s_cur];
    if (t->last_import_valid && t->last_import_nid == nid && t->last_import_ret == ret) {
        if (t->last_import_repeats != UINT32_MAX) t->last_import_repeats++;
    } else {
        t->last_import_valid = 1;
        t->last_import_nid = nid;
        t->last_import_ret = ret;
        t->last_import_repeats = 1u;
    }
}

static const char *sched_nid_label(uint32_t nid, char *buf, size_t cap) {
    const char *name = s_nid_namer ? s_nid_namer(nid) : NULL;
    if (name) return name;
    snprintf(buf, cap, "nid 0x%08x", nid);
    return buf;
}

/* One indented line under a thread's dump row: the object an object wait is on, the import
 * the thread blocked in, and the last import it finished. Printed only when there is
 * something to say, so the row itself keeps its format. */
static void sched_dump_thread_detail(const TCB *t) {
    char obj[160] = "", blocked[96] = "", last[128] = "", nb[24], nl[24];
    if (t->state == TH_WAIT_OBJ && !t->join_waiting && !t->sleeping &&
        t->wait_obj != CTRL_WAIT_OBJ && t->wait_obj != VBLANK_WAIT_OBJ) {
        char what[128];
        if (s_wait_describer && s_wait_describer(t->uid, t->wait_obj, what, sizeof what))
            snprintf(obj, sizeof obj, " on %s", what);
        else
            snprintf(obj, sizeof obj, " on uid 0x%x (no kernel object has this uid)", t->wait_obj);
    }
    if ((t->state == TH_WAIT_OBJ || t->state == TH_WAIT_DELAY) && t->has_block_nid)
        snprintf(blocked, sizeof blocked, " in %s", sched_nid_label(t->block_nid, nb, sizeof nb));
    if (t->last_import_valid)
        snprintf(last, sizeof last, " last import %s -> 0x%08x (x%u)",
                 sched_nid_label(t->last_import_nid, nl, sizeof nl), t->last_import_ret,
                 t->last_import_repeats);
    if (obj[0] || blocked[0] || last[0])
        nk_guest_log("    uid=0x%x waits%s%s%s;%s\n", t->uid, obj[0] || blocked[0] ? "" : " -",
                obj, blocked, last[0] ? last : " no import returned yet");
    (void)nb; (void)nl;
}

void sched_dump_threads(void) {
    static const char *st[] = { "DORMANT", "READY", "RUNNING", "WAIT_DELAY", "WAIT_OBJ" };
    fprintf(stderr, "--- threads (%d) cur=%d tick=%llu ---\n", s_ntcb, s_cur, (unsigned long long)s_tick);
    if (s_cpu && s_cur >= 0) {
        fprintf(stderr,
                "  live uid=0x%x pc=0x%08x ra=0x%08x sp=0x%08x a0=0x%08x a1=0x%08x a2=0x%08x a3=0x%08x\n",
                s_tcb[s_cur].uid, s_cpu->pc, s_cpu->r[31], s_cpu->r[29],
                s_cpu->r[4], s_cpu->r[5], s_cpu->r[6], s_cpu->r[7]);
        fprintf(stderr,
                "  live s0=0x%08x s1=0x%08x s2=0x%08x s3=0x%08x s4=0x%08x s5=0x%08x s6=0x%08x s7=0x%08x\n",
                s_cpu->r[16], s_cpu->r[17], s_cpu->r[18], s_cpu->r[19],
                s_cpu->r[20], s_cpu->r[21], s_cpu->r[22], s_cpu->r[23]);
        /* Resolve whichever of those registers actually point at strings. */
        {
            static const struct { const char *name; int reg; } kRegs[] = {
                { "a0", 4 }, { "a1", 5 }, { "a2", 6 }, { "a3", 7 },
                { "s0", 16 }, { "s1", 17 }, { "s2", 18 }, { "s3", 19 },
                { "s4", 20 }, { "s5", 21 }, { "s6", 22 }, { "s7", 23 },
            };
            char buf[128];
            int printed = 0;
            for (size_t i = 0; i < sizeof kRegs / sizeof kRegs[0]; i++) {
                uint32_t v = s_cpu->r[kRegs[i].reg];
                if (sched_guest_cstr(v, buf, sizeof buf)) {
                    if (!printed) { fprintf(stderr, "  live strings:\n"); printed = 1; }
                    fprintf(stderr, "    %s=0x%08x \"%s\"\n", kRegs[i].name, v, buf);
                } else if (sched_guest_hexdump(v, buf, sizeof buf)) {
                    if (!printed) { fprintf(stderr, "  live strings:\n"); printed = 1; }
                    fprintf(stderr, "    %s=0x%08x [%s]\n", kRegs[i].name, v, buf);
                }
            }
            (void)printed;
        }
    }
    for (int i = 0; i < s_ntcb; i++) {
        TCB *t = &s_tcb[i];
        /* State alone does not say WHY a thread is parked, and "wait_obj" is a stale
         * field on a thread that is not actually in an object wait -- reading it as a
         * live wait reason has already misdirected one investigation. Report the
         * distinguishing flags, and print the deadline as a remaining duration
         * (INF for an untimed wait) so a wait that will never expire is obvious. */
        const char *why = "-";
        if (t->state == TH_WAIT_OBJ) {
            if (t->join_waiting)      why = "thread-end";
            else if (t->sleeping)     why = "sleep";
            else if (t->wait_obj == CTRL_WAIT_OBJ) why = "ctrl";
            else if (t->wait_obj == VBLANK_WAIT_OBJ) why = "vblank";
            else                      why = "object";
        } else if (t->state == TH_WAIT_DELAY) {
            why = "delay";
        }
        char deadline[32];
        uint64_t now = sched_vtime_us();
        if (t->state != TH_WAIT_OBJ && t->state != TH_WAIT_DELAY)
            snprintf(deadline, sizeof deadline, "-");
        else if (t->wake == (uint64_t)-1)
            snprintf(deadline, sizeof deadline, "INF");
        else if (t->wake > now)
            snprintf(deadline, sizeof deadline, "%lluus",
                     (unsigned long long)(t->wake - now));
        else
            snprintf(deadline, sizeof deadline, "DUE");
        fprintf(stderr,
                "  uid=0x%x entry=0x%08x pc=0x%08x %-10s pri=%d wait_obj=0x%x wake=%llu"
                " why=%s in=%s cb=%d wakeups=%d join=0x%x susp=%d deleted=%d\n",
                t->uid, t->entry, t->saved.pc, st[t->state < 5 ? t->state : 0], t->priority,
                t->wait_obj, (unsigned long long)t->wake,
                why, deadline, t->is_cb_wait, t->wakeups,
                t->join_waiting ? t->join_target : 0u, t->suspended, t->deleted);
        sched_dump_thread_detail(t);
    }
}

/* Snapshot scheduler states for the player-facing stall events. `spin` is the
 * number of scheduler spin-watchdog observations since the last snapshot; it is
 * evidence of busy looping, not a count of PSP threads. A thread that never
 * blocks (a decode loop at a better priority than the thread that presents, #2875)
 * is RUNNING when the event is raised, so it is counted and named on its own:
 * without it the event shows only the threads it starves. */
void sched_watchdog_summary(SrSchedWatchdogSummary *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->spin = s_watchdog_spin_observations;
    const TCB *busy = NULL;
    for (int i = 0; i < s_ntcb; i++) {
        const TCB *t = &s_tcb[i];
        switch (t->state) {
            case TH_READY:      out->ready++; break;
            case TH_WAIT_DELAY: out->delay++; break;
            case TH_WAIT_OBJ:   out->wait++; break;
            case TH_RUNNING:
                out->running++;
                /* Only s_cur is ever on the CPU; prefer it if another entry claims RUNNING. */
                if (!busy || i == s_cur) busy = t;
                break;
            default: break;
        }
    }
    if (busy) {
        out->busy_valid = 1;
        out->busy_uid = busy->uid;
        out->busy_priority = busy->priority;
        if (busy->last_import_valid) {
            char nl[24];
            const char *name = sched_nid_label(busy->last_import_nid, nl, sizeof nl);
            size_t n = 0;
            /* One token: the event is space-separated key=value pairs. */
            for (; name[n] && n + 1u < sizeof out->busy_import; n++) {
                const char c = name[n];
                out->busy_import[n] = ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                                       (c >= '0' && c <= '9') || c == '_') ? c : '_';
            }
            out->busy_import[n] = '\0';
            out->busy_import_valid = 1;
            out->busy_import_ret = busy->last_import_ret;
            out->busy_import_repeats = busy->last_import_repeats;
        }
    }
    s_watchdog_spin_observations = 0;
}

int sched_watchdog_summary_format(const SrSchedWatchdogSummary *s, char *out, size_t cap) {
    if (!s || !out || cap == 0u) return -1;
    int n = snprintf(out, cap, "ready=%u delay=%u wait=%u spin=%u running=%u",
                     s->ready, s->delay, s->wait, s->spin, s->running);
    if (n < 0 || !s->busy_valid || (size_t)n >= cap) return n;
    int m = snprintf(out + n, cap - (size_t)n,
                     " busy_uid=0x%x busy_pri=%d busy_import=%s busy_import_ret=0x%08x"
                     " busy_repeats=%u",
                     s->busy_uid, s->busy_priority,
                     s->busy_import_valid ? s->busy_import : "-",
                     s->busy_import_valid ? s->busy_import_ret : 0u,
                     s->busy_import_valid ? s->busy_import_repeats : 0u);
    return m < 0 ? m : n + m;
}

/* Run the game's VBLANK interrupt handler (a guest function) on a dedicated interrupt context.
 * It usually calls sceKernelWakeupThread, readying the game thread. Called by the scheduler
 * when no thread is runnable (i.e. once per simulated frame). */
int sr_vblank_subintr(uint32_t no, uint32_t *handler, uint32_t *arg);
/* The deadline a thread carries when nothing but a signal can release it.
 * Named so the "infinite waits never expire" rule in
 * sched_promote_expired_waits() is checkable rather than a bare -1. */
#define SCHED_WAIT_FOREVER ((uint64_t)-1)

/* Consecutive idle scheduler iterations that may deliver no VBLANK and ready no
 * thread before the runtime declares no-progress. The unit is scheduler
 * iterations over a source that is supposed to fire once per iteration, so this
 * is a delivered-event contract rather than a wall-clock timeout: a healthy
 * paced idle loop resets it every iteration and can never approach it. */
#define SCHED_IDLE_NO_PROGRESS_LIMIT 64

/* A guest VBLANK handler may ready a thread, so while one is enabled an idle run with no other wake
 * source goes on, for this many guest VBLANKs on which a handler ran and no thread became ready
 * (#5926). They count from the last moment a thread ran or another wake source was still ahead: that
 * source's own handler may have told the VBLANK handler to wake somebody. Then the run ends under the
 * same name as without a handler: a handler that wakes nobody must not turn a deadlock into an endless
 * wait. The exception is a handler that itself sets an alarm at least once every 64 VBLANKs: each alarm
 * starts the count again, so a game stuck like that goes on without the name GUEST_DEADLOCK, as with a
 * timer that repeats. A pass can deliver a VBLANK before the alarm in it, so the limit can be up to two
 * VBLANKs short. The count is of guest VBLANKs, never of host time.
 * The bound is this runtime's, not the PSP's, where such a program would wait for ever. */
#define SCHED_IDLE_HANDLER_VBLANK_LIMIT SCHED_IDLE_NO_PROGRESS_LIMIT

static uint64_t s_vbl_count = 0;     /* vblanks delivered so far */
static uint32_t s_vbl_handler_count; /* ...of them, those on which a guest VBLANK handler ran */
static uint32_t s_vbl_handler_mark;  /* ...and how many of those there were when a thread last ran or more
                                      * than a handler was ahead */
/* Guest-time stamp of the most recent delivered VBLANK. Retained separately from
 * the scheduled source edge for diagnostics and the interrupt-masked scope rule. */
static uint64_t s_vbl_last_us = 0;
/* The newest scheduled edge latched while interrupts were enabled. Catch-up service
 * can happen well after this edge, but must not move the measured interval to now. */
static uint64_t s_vbl_edge_us;
static int s_vbl_edge_valid;
/* Delivery time is an alternate interval anchor only when the edge woke a blocked
 * waiter or was the coalesced edge released when interrupt masking ended. */
static uint64_t s_vbl_delivery_anchor_us;
static int s_vbl_delivery_anchor_valid;
/* Host stamp of the previous display-source latch.  The gap between consecutive
 * latches IS the service-point granularity: a gap wider than one display period
 * means periods came due with no eligible point to service them. */
static uint64_t s_vbl_latch_ns;

/* The live guest PC, for service-cadence attribution.  Read only when a period
 * came due late, so it never sits on the instruction path. */
static uint32_t sr_rt_current_pc(void) {
    return s_cpu ? s_cpu->pc : 0u;
}
static uint32_t sr_rt_current_uid(void) {
    return (s_cur >= 0 && s_cur < s_ntcb) ? s_tcb[s_cur].uid : 0u;
}
/* PSP display waits, as measured on PSP-3001/6.61-ARK (probe cases
 * `display-wait-late`, `display-vblank-window`; records PSP-DISPLAY-002 and
 * PSP-DISPLAY-004).
 *
 * There is no per-thread missed-edge memory, such as a per-thread `vbl_seen`
 * latch under which, if a VBLANK had been delivered since this thread last
 * completed a display wait, the wait would return immediately and consume the
 * missed edge, on the theory that blocking would hard-quantize a frame whose
 * work crossed the period. Hardware says otherwise, and says it without
 * ambiguity. With 0.25, 0.75, 1.25, 1.75 and 2.5 periods of un-yielded CPU spin
 * since the last edge, sceDisplayWaitVblankStart blocked on all 240 trials,
 * waited exactly the remainder of the period in progress, and advanced VCOUNT by
 * exactly 1 -- never 0, and never 2 even when two whole edges had been missed.
 * A late caller is not owed the edges it slept through. So there is no such
 * latch. (sceDisplayWaitVblankStartMulti does remember where the thread's last
 * VBLANK wait ended; that never lets it return without blocking either. See
 * sched_wait_vblank_periods.)
 *
 * The source itself is not memoryless, though. Edges are latched at a service
 * point, so an edge that falls due during a stretch with no service point stays
 * owed until the scheduler next runs one. If the caller registered first, the
 * idle path would deliver that owed edge after registration and release the
 * caller about one period early, which is the behaviour the hardware rules out.
 * sched_vblank_block() closes that window: it samples the clock and delivers the
 * owed edges before the caller registers, so they wake only threads that were
 * already waiting.
 *
 * The two NIDs differ in exactly one place. At every phase OUTSIDE the vblank
 * interval the two calls are indistinguishable (240/240 trials each: blocked,
 * VCOUNT +1, returned 0). Called from INSIDE the interval, sceDisplayWaitVblank
 * returns immediately -- 3..5 us, i.e. syscall overhead -- and returns 1, while
 * sceDisplayWaitVblankStart waits a full period (16.669..16.693 ms) and returns
 * 0. That single cell is the whole difference between them.
 *
 * Neither call consults any other thread's state. Making the block/return
 * decision depend on whether some unrelated thread is TH_READY is not a PSP
 * semantic and is not expressible on hardware; see the D2 record
 * (PSP-DISPLAY-003) quoted above sched_run's idle handling. */
static void sched_vblank_block(void) {
    /* A 60 FPS logic update ends its work here (late pad sampling, ace.h): only the thread that
     * passed the update boundary is counted, and only with Ace on. Reads the host clock only. */
    sr_enhancement_update_waits();
    /* Sample the clock, latch any edge that has fallen due, and deliver the edges owed
     * from before this call. All of it runs before the caller registers, so the owed
     * edges wake only threads already waiting and this caller is not released by an
     * edge that passed before it called (PSP-DISPLAY-002). vtime_refresh() rather than
     * scheduler_progress_time(): in turbo the latter injects its fixed quantum, and an
     * observation point must not move the turbo clock. In paced mode the two are the
     * same host-clock sample and latch. */
    const uint64_t served_before = s_vblank_episodes_served;
    vtime_refresh();
    scheduler_service_pending();
    /* Counters only (#4656): a service point that delivered a VBLANK here found it due and not yet
     * delivered, so the caller waits for the next edge, a period more than it would have if that
     * edge had been delivered when it came due. The count reads no state the wait uses. */
    if (sr_perf_enabled)
        sr_perf_vblank_wait(sched_current_uid(), (uint32_t)(s_vblank_episodes_served - served_before));
    sched_block_on(VBLANK_WAIT_OBJ);
}

/* A VBLANK wait of the running thread ends: the next multi-period wait counts from this VCOUNT.
 * VCOUNT, not s_vbl_count: a caller already inside the VBLANK interval returns when the edge was
 * latched, which can be before the episode is delivered. */
static void sched_vblank_wait_ended(void) {
    if (s_cur < 0 || s_cur >= s_ntcb) return;
    s_tcb[s_cur].vblank_waited = 1;
    s_tcb[s_cur].vblank_wait_vcount = sr_display_vcount();
}

/* sceDisplayWaitVblankStart: block until the NEXT vblank start edge, always. */
void sched_wait_vblank_start(void) {
    sched_vblank_block();
    sched_vblank_wait_ended();
}

/* sceDisplayWaitVblank: identical, except that a caller already inside the
 * vblank interval returns without blocking. Returns 1 in that case (the value
 * hardware returns), 0 when it blocked to the next edge. */
int sched_wait_vblank(void) {
    if (sched_display_is_vblank()) {
        /* The caller reached its display wait: its 60 FPS logic update ends here as at a wait
         * that blocks (sched_vblank_block), or late pad sampling would drop it unmeasured. */
        sr_enhancement_update_waits();
        sched_vblank_wait_ended();
        return 1;
    }
    sched_vblank_block();
    sched_vblank_wait_ended();
    return 0;
}

/* Callback-aware display waits return only after the vblank condition was met.
 * A queued callback can ready the thread before the display source does, so the
 * CB path compares the delivered-edge counter and re-enters the same wait until
 * the next start edge is observed. WaitVblank keeps its measured in-window fast
 * return, but services a callback already pending for the caller first. */
int sched_wait_vblank_cb(int wait_start) {
    if (s_cur < 0 || s_cur >= s_ntcb) {
        /* No current thread means no waiter exists; report it instead of a
         * synthesized "waited and returned 0". Callers map this to CAN_NOT_WAIT. */
        fprintf(stderr, "SCHED: display CB wait without a current thread (s_cur=%d); "
                        "refusing instead of reporting a completed wait\n", s_cur);
        return -1;
    }

    uint32_t uid = s_tcb[s_cur].uid;
    uint64_t target_vblank = s_vbl_count + 1u;
    int waited = 0;
    for (;;) {
        if (sr_thread_has_pending_callbacks(uid))
            sr_thread_dispatch_callbacks();
        if (s_vbl_count >= target_vblank) {
            /* Met by a callback that ran across a VBLANK before any wait here: the caller's update
             * ends at this display wait all the same (sched_vblank_block ends it otherwise). */
            if (!waited) sr_enhancement_update_waits();
            sched_vblank_wait_ended();
            return 0;
        }

        waited = 1;
        sched_set_current_cb_wait(1);
        int returned_in_vblank = wait_start ? 0 : sched_wait_vblank();
        if (wait_start) sched_wait_vblank_start();
        sched_set_current_cb_wait(0);
        if (returned_in_vblank) return 1;
    }
}

/* sceDisplayWaitVblankStartMulti[CB](periods): return at the VBLANK start `periods` after the one
 * the thread's last VBLANK wait ended in, whatever that wait was, and after at least one VBLANK.
 * A frame that took 1.3 periods of work is therefore still shown after 2. A thread that has not
 * waited for a VBLANK yet returns at the next one. pspautotests tests/display/multiphase.expected
 * (recorded on a PSP). The caller has checked the count and the wait context. Returns 0, or -1
 * when there is no current thread. */
int sched_wait_vblank_periods(uint32_t periods, int callbacks) {
    if (s_cur < 0 || s_cur >= s_ntcb) return -1;
    /* VCOUNT then counts every period that began before this call, its episode delivered or not. */
    vtime_refresh();
    const TCB *t = &s_tcb[s_cur];
    const uint32_t from = t->vblank_wait_vcount;
    const uint32_t passed = sr_display_vcount() - from;
    const uint32_t target = sr_display_vcount() +
                            (t->vblank_waited && passed < periods ? periods - passed : 1u);
    /* VCOUNT decides, not the number of waits: the thread can resume after more than one VBLANK,
     * behind a stronger one, and a callback-aware wait can return without blocking, when a callback
     * ran across the delivery of an edge that VCOUNT had counted before this call. */
    do {
        if (!callbacks) sched_wait_vblank_start();
        else if (sched_wait_vblank_cb(1) < 0) return -1;
    } while ((int32_t)(sr_display_vcount() - target) < 0);
    return 0;
}

/* ---- virtual time ------------------------------------------------------------------------
 * The scheduler keeps a microsecond clock (s_vtime_us) that all timed waits compare against.
 * With vblank pacing ON (default) it tracks SDL's monotonic clock, so sceKernelDelayThread and
 * timed sema/event waits elapse in REAL time -- the same timebase the paced vblanks run on.
 * (Counting them in scheduler "ticks" -- one tick per yield -- gives an elastic unit that
 * passes in microseconds while threads are busy and is jumped over when idle. Game speed
 * then depends on incidental scheduling; measured: menus pacing via DelayThread ran 2x, and
 * mission logic threads ran a random number of iterations per frame.)
 * With SR_NOVBPACE=1 (turbo) it advances 1/59.94 s per delivered vblank and jumps over idle
 * delay waits, so everything runs as fast as the host allows. */
static uint64_t s_vtime_us = 0;
static int s_pace_on = -1;
/* Deterministic clock (#2037): guest time is a function of the work the guest did and the events
 * it waited for, never of the host clock. It is the turbo virtual clock with two differences: a
 * scheduler boundary is charged a slice of the PSP's time for the yield points just executed
 * (see sched_det_slice_us), and the RTC starts at a fixed date (sched_clock_deterministic). */
static int s_det_clock;
static uint64_t s_det_slice_us = SCHED_DET_SLICE_US_DEFAULT;
static uint64_t s_clock_epoch_ns;
static uint64_t s_vbl_next_ns;       /* absolute SDL monotonic deadline */
static uint32_t s_vbl_period_rem;    /* rational-period remainder, denominator 60000 */
static uint64_t s_vbl_next_us = 0;   /* guest-time deadline for the next VBLANK source event */
static uint32_t s_vbl_event_period_rem; /* 59.94 Hz event period carry, denominator 60000 */

/* The host's monotonic clock and precise sleep (NK_HOST_THREADS at the includes says which). */
#if NK_HOST_THREADS || defined(SR_HOST_DELAY_NS)
extern uint64_t SR_HOST_CLOCK(void);
#endif
#if NK_HOST_THREADS
static uint64_t sched_host_clock_ns(void) { return SR_HOST_CLOCK(); }

/* SDL_DelayPrecise sleeps in 1 ms steps, learns from them how late this host wakes, and spins for
 * the last part: about 15 sleeps for a VBLANK period, each a system call and a timer interrupt
 * (#4668). Where s_host_long_sleep is set, one sleep covers all but the last SCHED_DELAY_END_NS and
 * nk_delay_precise does the rest: 3 sleeps.
 *
 * It is set on Linux and Android, once the scheduler's thread has the nice value SDL asks for at
 * high priority, SCHED_LONG_SLEEP_NICE, read back from the host: on Android SDL reports success
 * whatever the thread was granted (#4578).
 * Measured on Linux 6.18 (x86-64), the 99th percentile of how late a wait ended: with every core
 * busy at nice -10, 47 us against 25 us for the steps (5 ms waits), and on an idle host 114 us
 * against 41 us (16.7 ms waits). At nice 0 with every core busy a long sleep ended over 1 ms late
 * in 9 % of the waits, the steps in under 1 %, so without the priority the steps stay. Neither a
 * nice value between the two nor another host is measured, so those keep them too. */
enum { SCHED_DELAY_END_NS = 2000000, SCHED_LONG_SLEEP_NICE = -10 };
static int s_host_long_sleep;

static void sched_host_delay_ns(uint64_t ns) {
    if (s_host_long_sleep && ns > SCHED_DELAY_END_NS + 1000000u) {
        const uint64_t until = sched_host_clock_ns() + ns;
        nk_delay_ns(ns - SCHED_DELAY_END_NS);
        const uint64_t now = sched_host_clock_ns();
        if (now >= until) return;
        ns = until - now;
    }
    nk_delay_precise(ns);
}
#elif defined(SR_HOST_DELAY_NS)
extern void SR_HOST_DELAY_NS(uint64_t ns);
static uint64_t sched_host_clock_ns(void) { return SR_HOST_CLOCK(); }
static void sched_host_delay_ns(uint64_t ns) { SR_HOST_DELAY_NS(ns); }
#elif defined(_WIN32)
/* No SDL3 on Windows: the performance counter, and Sleep, which counts whole milliseconds and
 * wakes on the system timer's tick, so the last millisecond yields the core until the deadline. */
static uint64_t sched_host_clock_ns(void) {
    static LARGE_INTEGER frequency;
    LARGE_INTEGER counter;
    if (!frequency.QuadPart) QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&counter);
    return (uint64_t)(counter.QuadPart / frequency.QuadPart) * 1000000000u +
           (uint64_t)(counter.QuadPart % frequency.QuadPart) * 1000000000u /
               (uint64_t)frequency.QuadPart;
}
static void sched_host_delay_ns(uint64_t ns) {
    const uint64_t until = sched_host_clock_ns() + ns;
    for (uint64_t now = sched_host_clock_ns(); now < until; now = sched_host_clock_ns()) {
        const uint64_t ms = (until - now) / 1000000u;
        const uint64_t whole = ms < 2u ? 0u : ms - 1u;   /* Sleep(0) yields the core */
        Sleep(whole > 0xFFFFFFFEu ? 0xFFFFFFFEu : (DWORD)whole);
    }
}
#else
/* No SDL3 on a POSIX host: CLOCK_MONOTONIC, and nanosleep, resumed after a signal. */
static uint64_t sched_host_clock_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        fprintf(stderr, "sched: the host's monotonic clock cannot be read (%s); guest time has "
                        "nothing to follow\n", strerror(errno));
        exit(2);
    }
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}
static void sched_host_delay_ns(uint64_t ns) {
    struct timespec left;
    left.tv_sec = (time_t)(ns / 1000000000u);
    left.tv_nsec = (long)(ns % 1000000000u);
    while (nanosleep(&left, &left) != 0 && errno == EINTR) { }
}
#endif

/* Host monotonic-clock seam.  Every host-time read in this file goes through
 * host_now_ns() so the paced-mode contract (guest virtual time is a SAMPLE of
 * host monotonic time, never a jump ahead of it) can be asserted deterministically
 * by the white-box scheduler selftest, which #includes this file and installs a
 * controlled source.  Deliberately file-static with no exported setter: nothing
 * outside this translation unit can redirect the runtime clock, and the production
 * path is the NULL branch (a plain sched_host_clock_ns call). */
static uint64_t (*s_host_ns_fn)(void) = NULL;

static uint64_t sat_add_u64(uint64_t a, uint64_t b) { return b > UINT64_MAX - a ? UINT64_MAX : a + b; }

static int sched_away_by_start(const void *a, const void *b) {
    const SrAwayPeriod *x = a, *y = b;
    return (x->start_ns > y->start_ns) - (x->start_ns < y->start_ns);
}

/* The host time in `list` that is owed: the measure of the union of its intervals, cut at
 * `floor`, minus what lies inside the hold [hold_lo, hold_hi) when has_hold (a held pump took
 * that whole interval out already). Nothing is counted twice and nothing outside the list is
 * counted. The list is sorted by start in place. */
static uint64_t sched_away_owed_ns(SrAwayPeriod *list, size_t n, uint64_t floor_ns,
                                   int has_hold, uint64_t hold_lo, uint64_t hold_hi) {
    if (n > 1u) qsort(list, n, sizeof(*list), sched_away_by_start);
    uint64_t owed = 0u, cur_lo = 0u, cur_hi = 0u;
    int open = 0;
    for (size_t i = 0u; i <= n; i++) {
        uint64_t lo = 0u, hi = 0u;
        if (i < n) {
            lo = list[i].start_ns > floor_ns ? list[i].start_ns : floor_ns;
            hi = list[i].end_ns;
            if (hi <= lo) continue;
        }
        if (open && (i == n || lo > cur_hi)) {
            uint64_t len = cur_hi - cur_lo;
            if (has_hold) {
                const uint64_t ol = cur_lo > hold_lo ? cur_lo : hold_lo;
                const uint64_t oh = cur_hi < hold_hi ? cur_hi : hold_hi;
                if (oh > ol) len -= oh - ol;
            }
            owed = sat_add_u64(owed, len);
            open = 0;
        }
        if (i == n) break;
        if (!open) { cur_lo = lo; cur_hi = hi; open = 1; }
        else if (hi > cur_hi) cur_hi = hi;
    }
    return owed;
}

static void sched_away_settle(int held, uint64_t entry, uint64_t leave) {
    if (!s_pause_active) {
        const uint64_t owed = sched_away_owed_ns(s_pump_away, s_pump_away_n, s_away_floor_ns,
                                                 held, entry, leave);
        s_away_pending_ns = sat_add_u64(s_away_pending_ns, owed);
        if (leave > s_away_floor_ns) s_away_floor_ns = leave;
        for (size_t i = 0; i < s_pump_away_n; i++)
            if (s_pump_away[i].end_ns > s_away_floor_ns) s_away_floor_ns = s_pump_away[i].end_ns;
    }
    s_pump_away_n = 0u;
}

/* Drain the presenter's reports. An active pause already covers them. Otherwise settle the
 * full union at once outside a pump, or after the outermost pump's hold is known. */
static void sched_away_take(void) {
    if (!sr_sched_pause_host || !sr_sched_pause_host->take_away_periods) return;
    SrAwayPeriod got[SCHED_AWAY_BATCH];
    unsigned n;
    do {
        n = sr_sched_pause_host->take_away_periods(got, SCHED_AWAY_BATCH);
        if (!n || s_pause_active) continue;
        if (n > SCHED_AWAY_BATCH) {
            fprintf(stderr, "SR_PAUSE: presenter returned more away periods than requested\n");
            exit(EXIT_FAILURE);
        }
        if (s_pump_away_cap - s_pump_away_n < n) {
            const size_t cap = s_pump_away_cap ? 2u * s_pump_away_cap : SCHED_AWAY_BATCH;
            SrAwayPeriod *more = cap <= SIZE_MAX / sizeof(*more)
                ? realloc(s_pump_away, cap * sizeof(*more)) : NULL;
            if (!more) {
                fprintf(stderr, "SR_PAUSE: cannot store the pump's away periods\n");
                exit(EXIT_FAILURE);
            }
            s_pump_away = more;
            s_pump_away_cap = cap;
        }
        memcpy(s_pump_away + s_pump_away_n, got, n * sizeof(*got));
        s_pump_away_n += n;
    } while (n == SCHED_AWAY_BATCH);
    if (!s_host_pump_depth && s_pump_away_n) sched_away_settle(0, 0u, 0u);
}

static int sched_away_pending(void) {
    sched_away_take();
    return s_away_pending_ns != 0u;
}

/* The host clock before any away time is taken out of it. */
static uint64_t host_raw_ns(void) { return s_host_ns_fn ? s_host_ns_fn() : sched_host_clock_ns(); }

static uint64_t host_adjusted_ns(uint64_t now) {
    return now > s_away_pending_ns ? now - s_away_pending_ns : 0u;
}

/* The PC slept (#5658). On Windows the host clock counts on through a sleep, so the first read
 * after a night finds hours that nobody played, a VBLANK owed for each 1/60 second of them, and
 * every alarm and timer call. Host time this long since the last guest clock read, with no pause,
 * held pump or reported away period to explain it, is taken out like an away period: the guest
 * goes on where it stood, after one hold. Every read outside a pump and the pause looks for it
 * first, so no anchor ever moves with the jump. A run stopped for as long in any other way (a
 * debugger, a host thread that got no CPU) looks the same and is treated the same. A shorter gap
 * stays guest time and is caught up, as always: ten seconds are 600 VBLANKs, soon delivered.
 * Only the paced clock has anything to take out: the turbo and the deterministic clock never read
 * the host's, so a sleep adds nothing to them, and nothing moves the floor while they play. */
#define SCHED_HOST_SLEEP_NS 10000000000u

static void sched_host_sleep_take(uint64_t raw) {
    if (s_pace_on <= 0) return;
    if (!s_away_floor_ns || raw <= s_away_floor_ns) return;   /* no guest read yet, or none since */
    const uint64_t gap_ns = raw - s_away_floor_ns;
    if (gap_ns < SCHED_HOST_SLEEP_NS) return;
    s_away_pending_ns = sat_add_u64(s_away_pending_ns, gap_ns);
    s_away_floor_ns = raw;
    fprintf(stderr, "SR_PAUSE: the host clock went on by %llu s with no guest running (the PC slept, or "
                    "the run was stopped); the guest is paused for it\n",
            (unsigned long long)(gap_ns / 1000000000u));
    fflush(stderr);
}

static uint64_t host_now_ns(void) {
    const uint64_t now = host_raw_ns();
    sched_away_take();
    if (!s_host_pump_depth && !s_pause_active) sched_host_sleep_take(now);
    return host_adjusted_ns(now);
}

/* ---- fast forward (recomp.h) -----------------------------------------------------------
 * The paced clock samples guest time from pace_ns(): the host monotonic clock, run at
 * s_ff_speed since the last speed change. Until fast forward first starts both anchors are 0
 * and pace_ns() is host_now_ns() exactly, so a run that never uses it paces as before. A
 * speed change re-anchors at the current paced time, so guest time stays continuous and only
 * its rate changes. The pause runs at speed 1, so its host-interval anchor shifts stay exact.
 * Waits convert a paced interval back to host time with pace_to_host_ns().
 *
 * One VBLANK period of guest time takes s_pace_period3 of host time, in thirds of a nanosecond,
 * so the PSP's own 1001/60 ms is a whole number. It is the PSP's except while the pace follows
 * the screen (pace_follow_screen, #5856); guest time counts 60000/1001 VBLANKs a second always. */
#define PACE_PSP_PERIOD3 50050000u
static uint32_t s_pace_period3 = PACE_PSP_PERIOD3;
static int      s_pace_follows;   /* the period is the screen's, whatever `lean` makes of it */
static uint32_t s_ff_speed = 1u;
static uint32_t s_ff_setting = SCHED_FAST_FORWARD_SPEED;   /* what the keys turn on (pace_setup) */
static uint64_t s_ff_host_anchor_ns;
static uint64_t s_ff_pace_anchor_ns;
static uint32_t s_ff_epoch;

static uint64_t pace_ns_at(uint64_t host_ns) {
    if (s_ff_speed == 1u && s_pace_period3 == PACE_PSP_PERIOD3 &&
        s_ff_pace_anchor_ns == s_ff_host_anchor_ns) return host_ns;
    uint64_t since = host_ns > s_ff_host_anchor_ns ? host_ns - s_ff_host_anchor_ns : 0u;
    if (s_pace_period3 != PACE_PSP_PERIOD3)
        since = since / s_pace_period3 * PACE_PSP_PERIOD3 +
                since % s_pace_period3 * PACE_PSP_PERIOD3 / s_pace_period3;
    return s_ff_pace_anchor_ns + since * s_ff_speed;
}

static uint64_t pace_ns(void) { return pace_ns_at(host_now_ns()); }

/* Rounded up while the pace follows the screen: a wait that ended a nanosecond short of a VBLANK
 * would find it not due and wait out the next period too. */
static uint64_t pace_to_host_ns(uint64_t pace_interval_ns) {
    const uint64_t ns = pace_interval_ns / s_ff_speed;
    if (s_pace_period3 == PACE_PSP_PERIOD3) return ns;
    const uint64_t whole = ns / PACE_PSP_PERIOD3;
    if (whole >= UINT64_MAX / s_pace_period3) return UINT64_MAX;
    return whole * s_pace_period3 +
           (ns % PACE_PSP_PERIOD3 * s_pace_period3 + PACE_PSP_PERIOD3 - 1u) / PACE_PSP_PERIOD3;
}

/* Before the rate changes: guest time goes on from where it stands. */
static void pace_rebase(void) {
    const uint64_t host = host_now_ns();
    s_ff_pace_anchor_ns = pace_ns_at(host);
    s_ff_host_anchor_ns = host;
}

static void pace_set_speed(uint32_t speed) {
    if (speed == s_ff_speed) return;
    /* Input read by an event pump can change the speed before the pump returns. A sleep inside
     * that pump is taken out here, or the anchor below would keep it as guest time. A held pump
     * takes its whole interval out itself. */
    if (s_host_pump_depth && !s_host_pump_held && !s_pause_active) sched_host_sleep_take(host_raw_ns());
    pace_rebase();
    if (g_ace_on && speed == 1u) {
        /* Owed episodes and any as-yet unlatched edges through this
         * virtual time came from the old pace. Delivery still runs normally. */
        s_readout_old_vblanks = (uint64_t)s_pending_vblanks + s_vblank_batch_remaining;
        s_readout_old_clock_us = s_ff_pace_anchor_ns >= s_clock_epoch_ns
            ? (s_ff_pace_anchor_ns - s_clock_epoch_ns) / 1000u : 0u;
    }
    if (speed > 1u && s_ff_speed == 1u) s_ff_epoch++;
    s_ff_speed = speed;
    /* The preemption timer's deadline is a host time converted at the old speed. */
    sched_preempt_timer_rearm();
    ace_note_fast_forward(speed > 1u);
    if (speed > 1u) fprintf(stderr, "FAST_FORWARD: on %ux\n", (unsigned)speed);
    else fprintf(stderr, "FAST_FORWARD: off\n");
}

/* SR_FAST_FORWARD_SPEED: a whole number, taken to the nearest of SCHED_FAST_FORWARD_MIN to _MAX;
 * unset or empty is the default. Returns 0 for a text that is not a number, which keeps it too. */
static int sched_ff_speed_parse(const char *text, uint32_t *speed) {
    *speed = SCHED_FAST_FORWARD_SPEED;
    if (!text || !text[0]) return 1;
    char *end = NULL;
    const long v = strtol(text, &end, 10);
    if (end == text || *end != '\0') return 0;
    *speed = v < (long)SCHED_FAST_FORWARD_MIN ? SCHED_FAST_FORWARD_MIN
           : v > (long)SCHED_FAST_FORWARD_MAX ? SCHED_FAST_FORWARD_MAX : (uint32_t)v;
    return 1;
}

static void sched_ff_setup(void) {
    const char *text = getenv("SR_FAST_FORWARD_SPEED");
    const int number = sched_ff_speed_parse(text, &s_ff_setting);
    char used[16];
    snprintf(used, sizeof used, "%u", (unsigned)s_ff_setting);
    if (text && text[0] && strcmp(text, used) != 0)
        fprintf(stderr, "SR_FAST_FORWARD_SPEED: '%.16s' is not %s; %sx is used\n", text,
                number ? "2 to 8" : "a number from 2 to 8", used);
}

/* ---- one step of the game on one refresh of the screen (#5856) -------------------------------
 * A PSP shows 60000/1001 pictures a second and most screens 60, so about every 17 seconds one
 * picture stays on the screen for two refreshes. In an Enhanced or Ace run one VBLANK period then
 * takes the screen's own period times a whole number, when that is within 0.6 % of the PSP's. Only
 * the host time of guest time changes; the sound goes with it (audio_rate).
 *
 * The screen is measured, because the rate its mode names can be rounded. The presenter reports
 * when each picture was handed over and when it reached the screen (SrPauseHost.take_shown). The
 * second lies on the screen's refreshes whatever the game's pace is; the first only repeats that
 * pace. The mode's rate serves to count the refreshes between two pictures, and a line through
 * (refreshes, time) gives the period. It counts once it covers SCREEN_SPAN_NS and the pictures lie
 * on it, and it is fitted again each time that much more has passed.
 *
 * An equal rate alone would hold the pictures wherever they were against the refreshes, and just
 * before one a little jitter shows every few pictures late, for good. So the pace also leans
 * towards handing them over two thirds of a period ahead of a refresh (`lean`, at most 0.1 %).
 *
 * With one refresh a VBLANK the pictures that wait for the screen never get fewer by themselves: one
 * late picture, or an unlucky start, would leave every later one a whole refresh longer in the queue.
 * So the lean counts the whole wait, and works a refresh too many off in about half a minute; no
 * picture stays longer for it, since the next one is always waiting. Some screens hold every picture
 * longer (a compositor, or a GPU that needs most of a refresh). There the wait does not get shorter:
 * a picture handed over on time misses its refresh. Two such misses at the same wait within a minute,
 * with no picture shown sooner, make that wait the least this screen has (`least`), and the pace
 * keeps two thirds of a period above it, or half of the room the queue has left. That is no fact for
 * good: a heavy scene ends. A picture shown sooner disproves it, and after ten minutes the pace tries
 * without it. Where the screen still holds pictures, that try costs a missed refresh, so each one
 * that fails doubles the time to the next. Pictures that come less often than the refreshes empty
 * the queue themselves; for them only the place between two refreshes counts.
 *
 * A screen with a variable rate shows a picture when it comes, so it measures as the pace itself:
 * a period within SCREEN_SAME of the PSP's is not followed. Pictures off the line, a period that
 * moves by more than SCREEN_MOVED while it is followed, and another screen, mode or swapchain all
 * put the PSP's period back in force, and the measurement starts over. */
#define SCREEN_SPAN_NS 4000000000ull
#define SCREEN_GAP_NS   500000000ull   /* without a picture for longer, the count starts over */
#define SCREEN_FOLLOW 0.006
#define SCREEN_SAME   0.0001
#define SCREEN_MOVED  0.0002
#define SCREEN_LEAN_MAX 0.001
#define SCREEN_LEAN_NS 8e9             /* a phase error is worked off at this rate */
#define SCREEN_AHEAD (2.0 / 3.0)       /* refreshes a picture should wait, above the least */
#define SCREEN_NOISE (1.0 / 32.0)      /* refreshes by which two equal waits may measure apart */
#define SCREEN_SAME_WAIT 0.15          /* two misses this near each other are at the same wait */
#define SCREEN_MISS_NS   60000000000ull   /* a miss this long ago says nothing any more */
#define SCREEN_RETRY_NS 600000000000ull   /* the first try without a least wait comes after this */
enum { SCREEN_PICTURES = 2048, SCREEN_MIN_PICTURES = 50, SCREEN_NEWEST = 8, SCREEN_STRAYS_IN_A_ROW = 8 };

typedef struct {
    SrScreen screen;
    SrShown  pic[SCREEN_PICTURES];
    uint64_t refresh[SCREEN_PICTURES];   /* the refresh each was shown on, counted from the first */
    unsigned n, fitted, strays, strays_in_a_row;   /* fitted: pictures the last fit saw */
    uint64_t next_fit_ns;
    double   period_ns;                  /* what the pace follows; 0: nothing */
    double   first_ns;                   /* the period it began to follow */
    double   lean;                       /* the share the pace is slower by, to move the phase */
    double   missed;                     /* the wait at which one last missed its refresh; 0: none */
    uint64_t missed_ns;                  /* when that was */
    double   least;                      /* the shortest wait this screen has, in refreshes; 0: none known */
    uint64_t retry_ns, retry_after_ns;   /* when to try without it; how long after the next */
} ScreenMeter;
static ScreenMeter s_screen;

static void screen_restart(ScreenMeter *m) {
    m->n = m->fitted = m->strays = m->strays_in_a_row = 0u;
    m->lean = 0.0;
}

static void screen_forget(ScreenMeter *m) {
    screen_restart(m);
    m->period_ns = 0.0;
}

/* The refreshes of the screen in one VBLANK period. */
static double screen_refreshes(double period_ns) {
    return (double)(unsigned)((double)PACE_PSP_PERIOD3 / 3.0 / period_ns + 0.5);
}

/* Least squares over the pictures. Returns the period, or 0 when they do not lie on one, and in
 * *wait how long the pictures now wait for the screen, in periods: the place between two refreshes
 * from all since the last fit. */
static double screen_fit(const ScreenMeter *m, double *wait) {
    const double n = (double)m->n, named = (double)m->screen.period_ns;
    const uint64_t t0 = m->pic[0].shown_ns, r0 = m->refresh[0];
    double mx = 0.0, my = 0.0, sxx = 0.0, sxy = 0.0, off = 0.0;
    for (unsigned i = 0; i < m->n; i++) {
        mx += (double)(m->refresh[i] - r0) / n;
        my += (double)(m->pic[i].shown_ns - t0) / n;
    }
    for (unsigned i = 0; i < m->n; i++) {
        const double x = (double)(m->refresh[i] - r0) - mx;
        sxx += x * x;
        sxy += x * ((double)(m->pic[i].shown_ns - t0) - my);
    }
    const double period = sxy / sxx;
    for (unsigned i = 0; i < m->n; i++) {
        const double y = (double)(m->pic[i].shown_ns - t0) - my -
                         period * ((double)(m->refresh[i] - r0) - mx);
        off += y * y;
    }
    /* The pictures' distance from the line: 1 ms, or an eighth of a short period. */
    const double limit = named / 8.0 < 1e6 ? named / 8.0 : 1e6;
    if (off / n > limit * limit || period < named * 0.98 || period > named * 1.02) return 0.0;

    /* The phase is a position on a circle: each picture's is taken as near the first one's as it
     * goes, so that pictures on both sides of a refresh do not average out to the middle. */
    double base = 0.0, sum = 0.0, waits = 0.0;
    for (unsigned i = m->fitted; i < m->n; i++) {
        double p = ((double)(int64_t)(m->pic[i].queued_ns - t0) - my) / period + mx;
        if (i + SCREEN_NEWEST >= m->n) waits += (double)(m->refresh[i] - r0) - p;
        if (i == m->fitted) base = p;
        p -= base;
        p -= (double)(int64_t)p;
        sum += p > 0.5 ? p - 1.0 : p < -0.5 ? p + 1.0 : p;
    }
    double at = base + sum / (double)(m->n - m->fitted);
    at -= (double)(int64_t)at;
    const double ahead = at > 0.0 ? 1.0 - at : -at;
    /* The whole refreshes before that one, as the newest pictures have them: a missed refresh or a
     * dropped picture changes their number, and a mean over both sides of that is neither. */
    const double whole = waits / (double)SCREEN_NEWEST - ahead;
    *wait = ahead + (whole > 0.0 ? (double)(unsigned)(whole + 0.5) : 0.0);
    return period;
}

/* How long the pictures should wait, in refreshes. Where the queue has no room for two thirds of a
 * refresh above the least wait, half of the room there is: a full queue drops pictures. */
static double screen_target(const ScreenMeter *m) {
    double ahead = SCREEN_AHEAD;
    const double half = ((double)m->screen.room - m->least) / 2.0;
    if (m->screen.room && half < ahead) ahead = half > 0.0 ? half : 0.0;
    return m->least + ahead;
}

/* Too long a wait: a longer period brings the next pictures nearer to their refresh. */
static void screen_set_lean(ScreenMeter *m, double excess) {
    m->lean = excess * m->period_ns / SCREEN_LEAN_NS;
    if (m->lean > SCREEN_LEAN_MAX) m->lean = SCREEN_LEAN_MAX;
    if (m->lean < -SCREEN_LEAN_MAX) m->lean = -SCREEN_LEAN_MAX;
}

static void screen_measure(ScreenMeter *m) {
    double wait = 0.0;
    const double period = m->n - m->fitted >= SCREEN_MIN_PICTURES && m->strays * 10u <= m->n
                              ? screen_fit(m, &wait) : 0.0;
    const double pace = screen_refreshes(period > 0.0 ? period : 1e9) * period * 3.0 / PACE_PSP_PERIOD3 - 1.0;
    const double moved = m->period_ns > 0.0 ? period / m->first_ns - 1.0 : 0.0;
    m->strays = 0u;
    if (period <= 0.0 || pace < -SCREEN_FOLLOW || pace > SCREEN_FOLLOW ||
        moved < -SCREEN_MOVED || moved > SCREEN_MOVED ||
        (m->period_ns <= 0.0 && pace > -SCREEN_SAME && pace < SCREEN_SAME)) {
        screen_forget(m);
        return;
    }
    if (m->period_ns <= 0.0) m->first_ns = period;
    m->period_ns = period;
    /* The load may have gone that held the pictures. Where it has not, one more miss at the same wait
     * brings the least wait back. */
    if (m->least > 0.0 && m->pic[m->n - 1u].shown_ns >= m->retry_ns) {
        m->missed = m->least;
        m->missed_ns = m->pic[m->n - 1u].shown_ns;
        m->least = 0.0;
    }
    /* Below the least wait there is only the way up: the short way across a refresh is the uneven
     * picture this is here to avoid. */
    double above = wait - m->least;
    const int every = (m->refresh[m->n - 1u] - m->refresh[m->fitted]) * 2u < (m->n - m->fitted) * 3u;
    if (!every) {
        above -= (double)(int64_t)above;
        if (above < 0.0) above += 1.0;
    }
    m->fitted = m->n;
    screen_set_lean(m, above + m->least - screen_target(m));
}

static double screen_wait(const ScreenMeter *m, SrShown pic) {
    return (double)(int64_t)(pic.shown_ns - pic.queued_ns) / m->period_ns;
}

/* What the wait of `pic`, shown `refreshes` after the one before it, says of the least wait. */
static void screen_watch_wait(ScreenMeter *m, SrShown pic, uint64_t refreshes) {
    if (m->period_ns <= 0.0) return;
    const double wait = screen_wait(m, pic);
    /* Shown sooner than a wait that was missed, or was taken for the least: that one was wrong. */
    if (wait < m->missed - SCREEN_NOISE || pic.shown_ns - m->missed_ns > SCREEN_MISS_NS) m->missed = 0.0;
    if (wait < m->least - SCREEN_NOISE) m->least = m->missed = 0.0;
    if (m->missed <= 0.0 && m->least <= 0.0) m->retry_after_ns = SCREEN_RETRY_NS;
    if (refreshes < 2u) return;
    /* The wait at which it missed the refresh after the last picture's. A screen that needs longer
     * showed none sooner than that lately; a single slow picture mostly had sooner ones before it, and
     * one that came late itself is far below them. */
    const double missed = wait - (double)(refreshes - 1u);
    double soonest = wait;
    for (unsigned i = m->n; i-- && pic.shown_ns - m->pic[i].shown_ns < SCREEN_SPAN_NS;) {
        const double w = screen_wait(m, m->pic[i]);
        if (w < soonest) soonest = w;
    }
    if (missed > soonest + SCREEN_NOISE || missed < soonest - SCREEN_SAME_WAIT) return;
    const double apart = missed - m->missed;
    if (m->missed > 0.0 && apart > -SCREEN_SAME_WAIT && apart < SCREEN_SAME_WAIT) {
        if (m->least <= 0.0) {
            m->retry_ns = pic.shown_ns + m->retry_after_ns;
            m->retry_after_ns *= 2u;
        }
        m->least = soonest;
        /* A wait the queue has no room for ends in a dropped picture, and the next waits as before. */
        screen_set_lean(m, (m->screen.room && wait > m->screen.room ? missed : wait) - screen_target(m));
    }
    m->missed = missed;
    m->missed_ns = pic.shown_ns;
}

static void screen_shown(ScreenMeter *m, SrShown pic) {
    const uint64_t named = m->screen.period_ns;
    uint64_t refreshes = 0u;
    if (m->n) {
        const uint64_t last = m->pic[m->n - 1u].shown_ns;
        const uint64_t gap = pic.shown_ns > last ? pic.shown_ns - last : 0u;
        refreshes = (gap + named / 2u) / named;
        if (!refreshes) return;   /* one of the two was noticed late */
        const uint64_t at = refreshes * named;
        if (gap > SCREEN_GAP_NS) {
            screen_restart(m);
        } else if ((gap > at ? gap - at : at - gap) > named / 4u) {
            m->strays++;
            if (++m->strays_in_a_row >= SCREEN_STRAYS_IN_A_ROW) screen_forget(m);
            return;
        }
    }
    m->strays_in_a_row = 0u;
    if (m->n) screen_watch_wait(m, pic, refreshes);
    if (m->n == SCREEN_PICTURES) {   /* the older half goes */
        const unsigned half = SCREEN_PICTURES / 2u;
        memmove(m->pic, m->pic + half, half * sizeof(m->pic[0]));
        memmove(m->refresh, m->refresh + half, half * sizeof(m->refresh[0]));
        m->n = half;
        m->fitted = m->fitted > half ? m->fitted - half : 0u;
    }
    m->refresh[m->n] = m->n ? m->refresh[m->n - 1u] + refreshes : 0u;
    m->pic[m->n] = pic;
    if (!m->n++) m->next_fit_ns = pic.shown_ns + SCREEN_SPAN_NS;
    if (pic.shown_ns < m->next_fit_ns) return;
    m->next_fit_ns = pic.shown_ns + SCREEN_SPAN_NS;
    screen_measure(m);
}

/* The host time one VBLANK period takes on the measured screen; the PSP's while none is followed. */
static uint32_t screen_pace_period3(const ScreenMeter *m) {
    if (m->period_ns <= 0.0) return PACE_PSP_PERIOD3;
    return (uint32_t)(3.0 * screen_refreshes(m->period_ns) * m->period_ns * (1.0 + m->lean) + 0.5);
}

static void pace_set_period(uint32_t period3, int follows) {
    if (follows != s_pace_follows) {
        s_pace_follows = follows;
        if (follows) fprintf(stderr, "PACE: follows the screen, measured at %.3f Hz\n", 1e9 / s_screen.period_ns);
        else         fprintf(stderr, "PACE: the PSP's own rate\n");
    }
    if (period3 == s_pace_period3) return;
    pace_rebase();
    s_pace_period3 = period3;
    sched_preempt_timer_rearm();   /* its deadline is a host time converted at the old rate */
    if (sr_sched_pause_host && sr_sched_pause_host->audio_rate)
        sr_sched_pause_host->audio_rate((double)PACE_PSP_PERIOD3 / (double)period3);
}

/* Online play and Local play are set for a whole run. */
static int sched_room_play(void) {
    const char *on = getenv("SR_ADHOC_ENABLED");
    return on && strcmp(on, "1") == 0;
}

/* At each paced VBLANK, once the speed is settled. Fast forward and a room (where both sides run
 * at the same speed) keep the PSP's period; the presenter reports no screen without VSync or while
 * a video is recorded; the deterministic and turbo clocks never come here. */
static void pace_follow_screen(void) {
    int follows = 0;
    if (g_ace_on && sr_sched_pause_host && sr_sched_pause_host->take_shown) {
        SrShown shown[32];
        SrScreen screen;
        unsigned n;
        do {
            n = sr_sched_pause_host->take_shown(shown, 32u, &screen);
            if (screen.period_ns != s_screen.screen.period_ns || screen.epoch != s_screen.screen.epoch) {
                s_screen.screen = screen;
                s_screen.missed = s_screen.least = 0.0;
                screen_forget(&s_screen);
            }
            for (unsigned i = 0; screen.period_ns && i < n; i++) screen_shown(&s_screen, shown[i]);
        } while (n == 32u);
        follows = s_screen.period_ns > 0.0 && s_ff_speed == 1u && !s_det_clock && !s_pause_active &&
                  !sched_room_play();
    }
    pace_set_period(follows ? screen_pace_period3(&s_screen) : PACE_PSP_PERIOD3, follows);
}

int sched_fast_forward_on(void) { return s_ff_speed > 1u; }
uint32_t sched_fast_forward_speed(void) { return s_ff_speed; }
uint32_t sched_fast_forward_epoch(void) { return s_ff_epoch; }

/* A completed disc read stays recent for eight serviced guest VBLANKs. The
 * same window after audible output gives its host-device tail time to drain.
 * The audio backend also checks queued samples before each entry. */
enum { AUTO_LOAD_RECENT_VBLANKS = 8 };
static unsigned s_auto_load_disc_ticks;
static unsigned s_auto_load_audio_ticks;
static int s_auto_load_input;
static int s_auto_load_quitting;
static int s_auto_load_checked;
static int s_auto_load_running;
static int (*s_auto_load_silent)(void);
static void (*s_auto_load_audio_transition)(int active);

void sched_auto_load_audio_hooks(int (*silent)(void), void (*transition)(int active)) {
    s_auto_load_silent = silent;
    s_auto_load_audio_transition = transition;
}

int sched_auto_load_enabled(void) {
    return g_ace_on && ace_effective()->load == ACE_LOAD_AUTO;
}

int sched_auto_load_active(void) { return s_auto_load_running; }

static void sched_auto_load_set(int active) {
    if (s_auto_load_running == active) return;
    s_auto_load_running = active;
    pace_set_speed(active ? SCHED_AUTO_LOAD_SPEED : 1u);
    if (s_auto_load_audio_transition) s_auto_load_audio_transition(active);
    if (active) ace_confirm(ACE_FEATURE_LOAD);
    fprintf(stderr, "AUTO_LOAD: %s\n", active ? "on" : "off");
}

static void sched_auto_load_reset(void) {
    sched_auto_load_set(0);
    s_auto_load_disc_ticks = 0u;
    s_auto_load_audio_ticks = 0u;
    s_auto_load_input = 0;
    s_auto_load_quitting = 0;
    s_auto_load_checked = 0;
}

void sched_auto_load_disc_read(void) {
    if (sched_auto_load_enabled()) s_auto_load_disc_ticks = AUTO_LOAD_RECENT_VBLANKS;
}

void sched_auto_load_input(int active) {
    if (!sched_auto_load_enabled()) return;
    s_auto_load_input = active;
    if (active) {
        s_auto_load_disc_ticks = 0u;
        sched_auto_load_set(0);
    }
}

void sched_auto_load_host_input(uint32_t buttons, uint8_t lx, uint8_t ly) {
    if (buttons || lx != 128u || ly != 128u) sched_auto_load_input(1);
}

void sched_auto_load_audible(void) {
    if (!sched_auto_load_enabled()) return;
    s_auto_load_audio_ticks = AUTO_LOAD_RECENT_VBLANKS;
    sched_auto_load_set(0);
}

void sched_auto_load_quit(void) {
    if (!sched_auto_load_enabled()) return;
    s_auto_load_quitting = 1;
    sched_auto_load_set(0);
}

/* SR_DETERMINISTIC_CLOCK: unset, empty or '0' = off; '1' = on. There is no automatic choice: a
 * scripted run keeps the clock it always had unless its caller names this one (#2037).
 * SR_DETERMINISTIC_SLICE_US (1..100000, default SCHED_DET_SLICE_US_DEFAULT) is read only when the
 * clock is on. `novbpace` is the SR_NOVBPACE text, already known to be valid.
 * Returns SCHED_DET_OK, or the reason the request is refused. */
enum { SCHED_DET_OK = 0, SCHED_DET_BAD_CLOCK, SCHED_DET_CONTRADICTS_PACED, SCHED_DET_BAD_SLICE };

static int sched_det_parse(const char *novbpace, const char *det, const char *slice,
                           int *det_on, uint64_t *slice_us) {
    *det_on = 0;
    if (!det || det[0] == '\0' || strcmp(det, "0") == 0) return SCHED_DET_OK;
    if (strcmp(det, "1") != 0) return SCHED_DET_BAD_CLOCK;
    if (novbpace && strcmp(novbpace, "0") == 0) return SCHED_DET_CONTRADICTS_PACED;
    if (slice && slice[0]) {
        char *end = NULL;
        unsigned long v = strtoul(slice, &end, 10);
        if (*end != '\0' || v < 1ul || v > 100000ul) return SCHED_DET_BAD_SLICE;
        *slice_us = (uint64_t)v;
    }
    *det_on = 1;
    return SCHED_DET_OK;
}

static void pace_setup(void) {
    if (s_pace_on >= 0) return;
    const char *e = getenv("SR_NOVBPACE");
    int paced;
    if (!e || e[0] == '\0' || strcmp(e, "0") == 0) {
        paced = 1;
    } else if (strcmp(e, "1") == 0) {
        paced = 0;
    } else {
        fprintf(stderr, "SR_NOVBPACE: invalid value '%s'; must be unset, empty, '0' (paced), or '1' (turbo)\n", e);
        fflush(stderr);
        exit(1);
    }
    const char *d = getenv("SR_DETERMINISTIC_CLOCK");
    const char *slice = getenv("SR_DETERMINISTIC_SLICE_US");
    int det = 0;
    switch (sched_det_parse(e, d, slice, &det, &s_det_slice_us)) {
    case SCHED_DET_BAD_CLOCK:
        fprintf(stderr, "SR_DETERMINISTIC_CLOCK: invalid value '%s'; must be unset, empty, '0' or '1'\n", d);
        fflush(stderr);
        exit(1);
    case SCHED_DET_CONTRADICTS_PACED:
        fprintf(stderr, "SR_DETERMINISTIC_CLOCK=1 contradicts SR_NOVBPACE=0 (paced): pick one\n");
        fflush(stderr);
        exit(1);
    case SCHED_DET_BAD_SLICE:
        fprintf(stderr, "SR_DETERMINISTIC_SLICE_US: invalid value '%s'; must be 1..100000\n", slice);
        fflush(stderr);
        exit(1);
    default:
        break;
    }
    s_det_clock = det;
    s_pace_on = det ? 0 : paced;
    sched_ff_setup();
    if (det)
        fprintf(stderr, "pace_setup: s_pace_on = %d (SR_NOVBPACE = %s) deterministic_clock = 1 slice_us = %llu\n",
                s_pace_on, e ? e : "<unset>", (unsigned long long)s_det_slice_us);
    else
        fprintf(stderr, "pace_setup: s_pace_on = %d (SR_NOVBPACE = %s) deterministic_clock = 0\n",
                s_pace_on, e ? e : "<unset>");
    fflush(stderr);
    s_clock_epoch_ns = pace_ns();
    /* Guest time begins here, so a player who left while the game was still starting and comes
     * back later loses no host time from before it: the clock would run backwards (#5929). */
    const uint64_t epoch_raw_ns = host_raw_ns();
    if (epoch_raw_ns > s_away_floor_ns) s_away_floor_ns = epoch_raw_ns;
    s_vbl_next_ns = s_clock_epoch_ns;
    s_vbl_period_rem = 0;
    s_vbl_next_us = 0;
    s_vbl_event_period_rem = 0;
}

/* True when the scheduler paces vblanks to real time (the default). gui_present uses this to
 * skip its own legacy 60 Hz sleep: two independent pacers stack and push frames past the
 * vblank period (the second one then costs a whole extra frame). */
int sched_vbl_paced(void) { pace_setup(); return s_pace_on > 0; }

/* True when guest time is deterministic (#2037): the RTC then starts at a fixed date instead of
 * the host's calendar, so two identical runs see the same time of day. */
int sched_clock_deterministic(void) { pace_setup(); return s_det_clock; }

/* Manual input can be published by host polling even while guest VBLANKs are
 * masked. Restore the silent queue before handing the paced clock to manual. */
static int sched_auto_load_manual_requested(void) {
    if (!ace_ff_requested()) return 0;
    sched_auto_load_set(0);
    if (!s_pause_requested && !s_pause_active && !s_auto_load_quitting)
        pace_set_speed(s_ff_setting);
    return 1;
}

static void sched_auto_load_vblank(void) {
    if (!sched_auto_load_enabled()) return;
#if defined(__3DS__) || defined(SR_HLE_THREAD_SELFTEST)
    sched_scanout_invalidate();
#endif
    if (!s_auto_load_checked) {
        s_auto_load_checked = 1;
        pace_setup();
        if (s_det_clock || !s_pace_on || sched_room_play()) {
            ace_feature_unavailable(ACE_FEATURE_LOAD, s_det_clock ? "deterministic clock"
                : !s_pace_on ? "turbo clock" : "online play enabled");
            return;
        }
    }
    const int can_run = !s_pause_requested && !s_pause_active && !s_auto_load_quitting;
    const int recent_disc = s_auto_load_disc_ticks != 0u;
    const int quiet = s_auto_load_audio_ticks == 0u;
    if (s_auto_load_disc_ticks) --s_auto_load_disc_ticks;
    if (s_auto_load_audio_ticks) --s_auto_load_audio_ticks;
    if (sched_auto_load_manual_requested()) return;
    if (s_ff_speed == s_ff_setting) pace_set_speed(1u);
    const int allowed = recent_disc && quiet && !s_auto_load_input && can_run;
    if (!allowed) {
        sched_auto_load_set(0);
    } else if (!s_auto_load_running && s_ff_speed == 1u &&
               s_auto_load_silent && s_auto_load_silent()) {
        sched_auto_load_set(1);
    }
}

/* Late pad sampling (ace.h, contract 11.3.9) plans on the host clock: this clock, one VBLANK
 * period on it, and the host time at which the next VBLANK source event falls due, 0 when
 * VBLANKs are not paced to it or no VBLANK has been latched yet.
 *
 * The source deadline, s_clock_epoch_ns plus s_vbl_next_us, is a time on the paced clock
 * (pace_ns), which runs ahead of the host clock by every fast-forward span so far. It is moved
 * to the host clock as the paced time left until it, converted at the current speed, from now:
 * exact at any speed and after any fast forward. s_vbl_latch_ns is a reading of the host clock
 * itself at the last VBLANK latch (shifted only by a pause, which stops guest time too), and
 * one period after it caps the deadline, so no deadline is ever more than a period out. */
uint64_t sched_host_now_ns(void) { return host_now_ns(); }
uint64_t sched_vblank_period_ns(void) { return s_pace_period3 / 3u; }   /* 1001/60 ms, or the screen's */
uint64_t sched_vblank_deadline_ns(void) {
    pace_setup();
    if (s_pace_on <= 0 || !s_vbl_latch_ns || s_vbl_next_us == UINT64_MAX ||
        s_vbl_next_us > (UINT64_MAX - s_clock_epoch_ns) / 1000u)
        return 0u;
    const uint64_t paced = s_clock_epoch_ns + s_vbl_next_us * 1000u;
    const uint64_t host = host_now_ns();
    const uint64_t pace_now = pace_ns_at(host);
    const uint64_t left = paced > pace_now ? pace_to_host_ns(paced - pace_now) : 0u;
    const uint64_t source = left > UINT64_MAX - host ? UINT64_MAX : host + left;
    const uint64_t period = sched_vblank_period_ns();
    const uint64_t bound = s_vbl_latch_ns > UINT64_MAX - period ? UINT64_MAX : s_vbl_latch_ns + period;
    return source < bound ? source : bound;
}

static uint64_t host_us(void) {
    return (pace_ns() - s_clock_epoch_ns) / 1000u;
}

/* A paced run's guest clock follows the host clock and never steps back. The guest has then seen
 * the host clock up to this reading, so an away period reported after it is cut there (#4719): it
 * takes out no host time from before the reading, as no period takes out again what a hold already
 * did (s_away_floor_ns). The presenter starts a period at the background event, and the game ran on
 * from there until the poll that reports it; without the cut, the next reading would come back
 * earlier by as long as the game ran, and guest time and alarms would wait for the host clock to
 * catch up. A reading inside a host pump or the pause is not the guest's and leaves the floor. */
static void vtime_take_host_sample(void) {
    const uint64_t raw = host_raw_ns();
    sched_away_take();
    if (!s_host_pump_depth && !s_pause_active) sched_host_sleep_take(raw);
    const uint64_t t = (pace_ns_at(host_adjusted_ns(raw)) - s_clock_epoch_ns) / 1000u;
    if (t > s_vtime_us) s_vtime_us = t;
    if (!s_host_pump_depth && !s_pause_active && raw > s_away_floor_ns) s_away_floor_ns = raw;
}

/* Observe host time without manufacturing guest time in deterministic mode.  All
 * turbo-mode advancement happens at explicit scheduler/event boundaries below. */
static void vtime_refresh(void) {
    sched_pause_assert_no_guest("vtime_refresh");
    pace_setup();
    if (s_pace_on) vtime_take_host_sample();
    scheduler_latch_due_events();
}

/* Advance guest time at a scheduler boundary, then latch every elapsed source
 * event.  The VBLANK source is intentionally coalescing on the delivery side: a
 * long suspension advances all deadlines but leaves one pending bit for the
 * interrupt/service path.  Display-period accounting (guest-visible VCOUNT) is
 * separate and tracks the total elapsed periods, not the delivered episodes. */
static void scheduler_progress_time(void) {
    pace_setup();
    if (s_pace_on) {
        vtime_take_host_sample();
    } else {
        /* A deterministic scheduler quantum, never a clock-read side effect. Turbo charges a
         * fixed 10 ms; the deterministic clock charges the slice of PSP time its yield points
         * stand for, so guest time keeps pace with the work the guest does. */
        scheduler_add_time(s_det_clock ? s_det_slice_us : 10000u);
    }
    scheduler_latch_due_events();
}

/* Time also passes for threads that hand the CPU to one another. sr_yield's slow path runs only
 * when a slice reaches its count, and a dispatch grants a fresh count, so threads that block and
 * wake each other within their slices, with one always ready, reach neither that path nor the
 * idle loop. Then the clock stood still and no VBLANK came due: a title's own PSMF player, its
 * threads passing a picture around while the game waited for the display, never saw another
 * VBLANK (#286). So each pass of the scheduler keeps time and serves what came due. Turbo has no
 * host clock to read, and scheduler_progress_time charges it a whole quantum, so it charges one
 * per TIMESLICE dispatches, the rate at which a dispatch counts as a yield. */
static uint32_t s_dispatches_since_time;

static void scheduler_keep_time_at_dispatch(void) {
    pace_setup();
    if (!s_pace_on && ++s_dispatches_since_time < TIMESLICE) return;
    s_dispatches_since_time = 0;
    scheduler_progress_time();
    scheduler_service_pending();
}

static void scheduler_add_time(uint64_t delta) {
    sched_pause_assert_no_guest("scheduler_add_time");
    if (delta > UINT64_MAX - s_vtime_us) s_vtime_us = UINT64_MAX;
    else s_vtime_us += delta;
}

static uint64_t scheduler_deadline_after(uint64_t delta) {
    return delta > UINT64_MAX - s_vtime_us ? UINT64_MAX : s_vtime_us + delta;
}

#if defined(__3DS__) || defined(SR_SCHED_TEST_DISPLAY_MATH)
/* Three periods are exactly 50050 us. Split the phase before multiplication so
 * even UINT64_MAX periods advance the remainder correctly at a saturated clock. */
static uint64_t scheduler_vblank_delta_64(uint64_t count, uint32_t rem,
                                         uint32_t *new_rem) {
    uint64_t phase = (uint64_t)rem + (count % 3u) * 20000u;
    uint64_t carry = count / 3u + phase / 60000u;
    if (new_rem) *new_rem = (uint32_t)(phase % 60000u);
    if (count > (UINT64_MAX - carry) / SR_DISPLAY_PERIOD_US) return UINT64_MAX;
    return count * SR_DISPLAY_PERIOD_US + carry;
}

/* For a normalized phase, delta(n) = floor((50050*n + rem/20000)/3).
 * Count the edges through distance by solving delta(n) > distance for the
 * first n. Divide distance first so 3*distance never overflows. */
static uint64_t scheduler_vblank_count_64(uint64_t distance, uint32_t rem) {
    const uint32_t three_periods = 3u * SR_DISPLAY_PERIOD_US + 1u;
    uint32_t tail = (uint32_t)(distance % three_periods) * 3u + 2u - rem / 20000u;
    return (distance / three_periods) * 3u + tail / three_periods + 1u;
}
#endif

#ifdef __3DS__
typedef uint64_t SchedulerVblankDelta;
#define scheduler_vblank_delta scheduler_vblank_delta_64
#else
typedef __uint128_t SchedulerVblankDelta;
/* Return the exact rational 59.94-Hz guest-time increment for `count` source
 * periods, preserving the carry phase used by the one-period path.  The 128-bit
 * intermediate is available in the supported GCC/Clang builds and keeps a
 * long host pause from turning the monotonic clock into an O(number-of-frames)
 * catch-up loop. */
static __uint128_t scheduler_vblank_delta(uint64_t count, uint32_t rem,
                                          uint32_t *new_rem) {
    __uint128_t phase = (__uint128_t)rem + (__uint128_t)count * 20000u;
    if (new_rem) *new_rem = (uint32_t)(phase % 60000u);
    return (__uint128_t)count * SR_DISPLAY_PERIOD_US + phase / 60000u;
}
#endif

static void scheduler_advance_vblank_deadlines(uint64_t count) {
    if (!count || s_vbl_next_us == UINT64_MAX) return;
    uint32_t new_rem;
    SchedulerVblankDelta delta = scheduler_vblank_delta(count, s_vbl_event_period_rem, &new_rem);
    if (delta >= (UINT64_MAX - s_vbl_next_us))
        s_vbl_next_us = UINT64_MAX;
    else
        s_vbl_next_us += (uint64_t)delta;
    s_vbl_event_period_rem = new_rem;
}

static void scheduler_latch_due_events(void) {
    /* The host clock is read only when a period is actually due, so the common
     * "nothing due yet" service point stays a single guest-time comparison. */
    if (!(s_vtime_us >= s_vbl_next_us && s_vbl_next_us != UINT64_MAX)) return;
    uint32_t due = 0;
    uint32_t masked = 0;
    /* A single latch can straddle the speed transition. Its delivery
     * count cannot supply a speed sample for that mixed window. */
    int old_clock = s_readout_old_clock_us && s_vbl_next_us <= s_readout_old_clock_us;
    uint64_t latch_ns = host_now_ns();
    while (s_vtime_us >= s_vbl_next_us && s_vbl_next_us != UINT64_MAX) {
        sched_raise_interrupt(SCHED_INTR_VBLANK);
        uint64_t distance = s_vtime_us - s_vbl_next_us;
#ifdef __3DS__
        uint64_t count = scheduler_vblank_count_64(distance, s_vbl_event_period_rem);
#else
        const __uint128_t period_numerator = (__uint128_t)1001000000u;
        __uint128_t numerator = ((__uint128_t)distance + 1u) * 60000u;
        uint64_t count = (uint64_t)((numerator + period_numerator - 1u) /
                                    period_numerator);
        if (!count) count = 1u;
        /* The ceiling above ignores the carry phase by less than one period.
         * Correct that exact candidate, without an arbitrary catch-up cap. */
        while (count < UINT64_MAX &&
               scheduler_vblank_delta(count, s_vbl_event_period_rem, NULL) <= distance)
            count++;
        while (count > 1u &&
               scheduler_vblank_delta(count - 1u, s_vbl_event_period_rem, NULL) > distance)
            count--;
#endif
        /* Separate the two concepts the source owns: the elapsed display period
         * count (guest-visible VCOUNT, advanced at source-latch boundaries)
         * advances by `count`, and the serviced VBLANK event is a COUNT of
         * `count` episodes rather than one coalesced bit.  Both halves advance
         * by the elapsed period count; a VBLANK side that stopped at one would
         * make a title whose frame work crossed a period see a whole
         * period disappear while VCOUNT kept counting.
         *
         * CPU interrupt masking is a third, distinct state, and it gates this
         * accounting.  Qualified PSP measurements show that system time advances
         * across a CpuSuspendIntr window while guest VCOUNT and VBLANK handler
         * calls remain frozen.  Guest-visible VCOUNT therefore is not modelled as
         * a raw free-running display register: with interrupts enabled it advances
         * by elapsed source periods even when service is starved, and while the
         * CPU interrupt bit is clear it stops.
         *
         * Deadlines still advance below, so the periods that elapse under a mask
         * are consumed rather than replayed: on resume the coalesced pending bit
         * delivers exactly one episode and credits VCOUNT exactly one, which is
         * what the hardware probe measured at every mask length it tested, from
         * a quarter of a display period up to three.  No N-period catch-up is
         * applied, and no increment at all when no period became pending. */
        if (s_interrupts_enabled) {
            SchedulerVblankDelta last_edge_offset = scheduler_vblank_delta(
                count - 1u, s_vbl_event_period_rem, NULL);
            s_vbl_edge_us = last_edge_offset >
                                    (UINT64_MAX - s_vbl_next_us)
                                ? UINT64_MAX
                                : s_vbl_next_us + (uint64_t)last_edge_offset;
            s_vbl_edge_valid = 1;
            sr_display_advance_vcount((uint32_t)count);
            /* count is 64-bit and the tallies are 32-bit: compare against the
             * headroom, because a 64-bit sum can never wrap and a truncating
             * add would. Saturate, never wrap. */
            if (count > (uint64_t)(UINT32_MAX - due)) due = UINT32_MAX;
            else due += (uint32_t)count;
        } else {
            s_vblank_masked_pending = 1;   /* coalesced; credited once at resume */
            if (count > (uint64_t)(UINT32_MAX - masked)) masked = UINT32_MAX;
            else masked += (uint32_t)count;
        }
        scheduler_advance_vblank_deadlines(count);
        /* A source timeline that saturates cannot express the periods it just
         * crossed, and the owed-episode count has to stay a count the runtime can
         * actually deliver: this is the same "a saturated source deadline raises
         * nothing further" boundary the idle path already reports, seen from the
         * latch side.  The elapsed periods collapse into the ONE episode the
         * overflow can name, the queue is emptied, and both facts are counted --
         * a silent queue here would run four billion handler episodes -- before the
         * loop ends because the deadline is now saturated. */
        if (s_vbl_next_us == UINT64_MAX) {
            if (due > 1u) {
                sr_perf_vblank_collapse(s_pending_vblanks, due - 1u);
                due = 1u;
                s_pending_vblanks = 0;
                if (s_readout_old_vblanks > s_vblank_batch_remaining)
                    s_readout_old_vblanks = s_vblank_batch_remaining;
                old_clock = 1;
            }
            break;
        }
    }
    if (masked) {
        sr_perf_vblank_latch(0u, masked, 1);
        if (g_ace_on) ace_note_display_masked();
    }
    if (old_clock && s_vbl_next_us > s_readout_old_clock_us)
        s_readout_old_clock_us = 0;
    if (!due) return;
    /* Accumulate across latches: each elapsed period is owed its own episode, and
     * an undelivered episode is never dropped to make room for a later one. */
    const uint32_t before = s_pending_vblanks;
    s_pending_vblanks = due > UINT32_MAX - before ? UINT32_MAX : before + due;
    if (old_clock && g_ace_on) s_readout_old_vblanks += s_pending_vblanks - before;
    uint64_t gap_us = latch_ns > s_vbl_latch_ns
                        ? (latch_ns - s_vbl_latch_ns) / 1000u : 0u;
    s_vbl_latch_ns = latch_ns;
    sr_perf_vblank_latch(gap_us, due, 0);
}

/* Charge a sync wait-cycle's worth of virtual time to a thread waiting in a real HLE handler.
 * Real PSP syscalls cost ~1-50 us of dispatch each; charging this lets clock-driven HLE wait
 * (timed delaythread, sema/ef waits, UMD callbacks) elapse correctly even when the calling
 * recomp thread is between SR_YIELD points. In paced mode this just refreshes from the monotonic
 * clock (no-op, sub-microsecond); in turbo mode it advances the virtual clock so timers
 * fire on the next yield. */
void sr_hle_advance_time(uint32_t us) {
    pace_setup();
    if (s_pace_on) {
        /* real-time mode: nothing to do, hle handlers will sleep_until_us() on demand */
        (void)us;
    } else {
        scheduler_add_time(us);
        scheduler_latch_due_events();
    }
}

/* Public: refresh the virtual clock right before an HLE handler runs. In paced mode this is
 * a cheap monotonic-clock read; in turbo mode it would let turbo callers accelerate virtual time, but the
 * sched.c sr_yield path already handles that, so a no-op is fine. */
void sr_hle_refresh(void) {
    pace_setup();
    if (s_pace_on) vtime_take_host_sample();
    scheduler_latch_due_events();
}

/* Keep one host deadline. Recomputing a timed wait in whole microseconds
 * after each refresh would change the guest's wake time. */
static void pace_wait_ns(uint64_t ns) {
    if (!ace_match_pump) {
        sched_host_delay_ns(ns);
        return;
    }
    uint64_t now = host_now_ns();
    const uint64_t end = now + ns;
    while (now < end) {
        uint64_t next = ace_match_pump ? ace_match_pump(now) : 0;
        if (!next || next >= end) next = end;
        now = host_now_ns();
        if (now < next) sched_host_delay_ns(next - now);
        if (next == end) break;
        now = host_now_ns();
    }
}

static int sched_delaylog_on(void);

/* Sleep (host) until the virtual clock reaches target_us. Real-time mode only. */
static void sleep_until_us(uint64_t target_us) {
    sr_rt_phase = SR_RT_PHASE_HOST_WAIT;
    for (;;) {
        uint64_t now = host_us();
        if (now >= target_us) break;
        const uint64_t ns = pace_to_host_ns((target_us - now) * 1000u);
        const int log = sched_delaylog_on();
        const uint64_t start = log ? host_now_ns() : 0u;
        pace_wait_ns(ns);
        if (log) {
            const uint64_t elapsed = host_now_ns() - start;
            fprintf(stderr, "HOST_WAIT requested_ns=%llu elapsed_ns=%llu\n",
                    (unsigned long long)ns, (unsigned long long)elapsed);
        }
    }
    sr_rt_phase = SR_RT_PHASE_SCHED;
    vtime_refresh();
}

/* Pace vblank delivery to the PSP's real ~59.94 Hz. Without this, vblanks fire whenever
 * the scheduler goes idle, so game speed becomes "however fast the GE renders": apps that
 * flip once per vblank were rescued by gui_present's 60 Hz sleep, but apps that wait 2
 * vblanks per flip (30 fps games, some menus) ran at double speed once the GPU rasterizer
 * made the GE fast. Pacing the vblank itself makes every wait ratio correct.
 * SR_NOVBPACE=1 disables (turbo / old behaviour). */
static void vblank_pace(void) {
    pace_setup();
    if (!s_pace_on) {
        /* The source owns the fractional carry. A partial period may already
         * have elapsed while the guest computed or waited for another event. */
        if (s_vbl_next_us != UINT64_MAX && s_vbl_next_us > s_vtime_us)
            s_vtime_us = s_vbl_next_us;
        return;
    }
    /* Fast forward (recomp.h): an Enhanced or Ace run on this paced clock, outside the pause. */
    if (s_auto_load_running)
        (void)sched_auto_load_manual_requested();
    else
        pace_set_speed(g_ace_on && !s_det_clock && !s_pause_active && ace_ff_requested()
                           ? s_ff_setting : 1u);
    pace_follow_screen();
    uint64_t now = pace_ns();
    if (s_vbl_next_ns > now) {
        uint64_t wait_started = sr_perf_now_ns();
        uint64_t exec_wait_started = sr_exec_now_ns();
        sr_rt_phase = SR_RT_PHASE_HOST_WAIT;
        /* Round up: at 3x, one nanosecond short on the host can leave
         * the source unlatched while the pacer advances a whole frame. */
        const uint64_t left = s_vbl_next_ns - now;
        pace_wait_ns(1u + pace_to_host_ns(left - 1u));
        sr_perf_guest_idle_wait(wait_started);
        sr_exec_idle(exec_wait_started);
        sr_rt_phase = SR_RT_PHASE_SCHED;
        now = pace_ns();
        if (now < s_vbl_next_ns) {
            vtime_refresh();
            return;
        }
    }
    /* 59.94 Hz is 60000/1001 Hz. Carry the fractional nanoseconds so the
     * accumulated deadline has no floating-point or per-frame rounding drift. */
    do {
        s_vbl_next_ns += 16683333u;
        s_vbl_period_rem += 20000u;
        if (s_vbl_period_rem >= 60000u) {
            s_vbl_next_ns++;
            s_vbl_period_rem -= 60000u;
        }
        /* Advance the idle deadline while retaining the rational phase/carry. */
    } while (now > s_vbl_next_ns);
    vtime_refresh();
}

/* Host-clock-anchored vblank watchdog. Recomp emits SR_YIELD only at function entries and
 * loop back-edges, so the worker's busy-wait on 0x310a034 fires sr_yield() extremely sparsely
 * (once every few host seconds). That causes the vblank source latch for engine_Init's callback
 * chain (cb#2) to never flip in time. We track host wall-time since the last vblank delivery
 * and compare it against s_vblank_q_us inside sr_yield.
 *
 * What that comparison DOES depends on the profile, and the split is the #70 slice B contract:
 *
 *   turbo (SR_NOVBPACE=1): the quantum is not consulted (#2037). Latching an out-of-band
 *     VBLANK source from the host wall clock would make two identical runs see VBLANKs at
 *     different guest times; every sr_yield charges turbo a quantum of guest time, which
 *     is its only VBLANK source.
 *
 *   paced (default): the quantum produces NOTHING. scheduler_progress_time() at the top of the
 *     same sr_yield already sampled the host clock and scheduler_latch_due_events() already
 *     latched every elapsed rational deadline from that sample, so the scheduler's rational
 *     60000/1001 source is the single producer. Raising here as well would insert a second
 *     guest VBLANK per period at the ~16.000 ms quantum boundary, 683 us ahead of the
 *     ~16.683 ms rational one. The quantum is read only as a diagnostic.
 *
 * Either way the pending source is serviced at the normal eligible-delivery phase, without
 * bypassing interrupt-disable state; pacing on the host-clock deadline still happens inside
 * vblank_pace() when pace_mode=1. */
static int s_vblank_q_us = -1;          /* pacing quantum us; <0 lazy-init from env */
static uint64_t s_last_vblank_ns;       /* when deliver_vblank() last ran (host clock) */
/* Paced-mode diagnostic only, and a RATE rather than an event count: it counts sr_yield calls
 * at which the host quantum had elapsed since the last delivery even though the rational source
 * had already been latched from the same host sample. That can only mean VBLANK SERVICE is
 * behind (interrupts suspended, or service re-entered), never that production is, so a long
 * suspension increments it once per yield for its whole duration. Never used to create an
 * event; see the #70 slice B note in sr_yield. */
static uint64_t s_vblank_late_service_yields;
static void vblank_pace_quantum_init(void) {
    if (s_vblank_q_us >= 0) return;
    const char *e = getenv("SR_VBLANK_Q_US");
    /* Default 16000us (16 ms = paced vblank rate): keeps PSP pacing intact for normal code paths
     * while still firing approximately once per vblank cycle. Tunable downward via env if boot-path
     * vblank-callback chain needs higher density. */
    s_vblank_q_us = e ? atoi(e) : 16000;
    s_last_vblank_ns = host_now_ns();
}
/* Returns 1 if the host wall-clock has crossed s_vblank_q_us since the last delivery. This is
 * the raw observation only; what sr_yield does with it differs by profile (see the block above
 * -- an out-of-band source in turbo, a diagnostic in paced mode).
 * Exported (recomp.h) so the SR_YIELD macro in sched.c-side callers can poll it on every
 * emit without going through sr_yield()'s slice countdown. */
int sr_vblank_quantum_due(void) {
    pace_setup();
    vblank_pace_quantum_init();
    uint64_t since_us = (host_now_ns() - s_last_vblank_ns) / 1000u;
    return since_us >= (uint64_t)s_vblank_q_us;
}
static void vblank_clock_reset(void) { s_last_vblank_ns = host_now_ns(); }

/* The host window's event pump runs on host time, at most one display period apart, from
 * both the scheduler loop and sr_yield. Counting guest yields was not enough: a thread that
 * waits in short delays (a title's GE-lock poll calls DelayThreadCB(50) in a loop) blocks
 * before its slice ends, so sr_yield rarely ran, the window went unpumped for seconds and
 * Windows marked it "Not responding" while the guest was stalled. */
#define SCHED_HOST_PUMP_PERIOD_NS 16683333u
static uint64_t s_host_pump_ns;
static int s_host_pump_valid;
static void sched_pump_host_window(void) {
    if (!gui_on()) return;
    uint64_t now = host_now_ns();
    if (ace_match_pump) ace_match_pump(now);
    if (s_host_pump_valid && now - s_host_pump_ns < SCHED_HOST_PUMP_PERIOD_NS) {
#if defined(__ANDROID__) && defined(SR_SDL3VK)
        if (!sdl3vk_touch_pending()) return;
#else
        return;
#endif
    }
    s_host_pump_ns = now;
    s_host_pump_valid = 1;
    sched_host_pump_enter();
    gui_pump();
    sched_host_pump_leave();
    if (sr_sched_pause_host && sr_sched_pause_host->menu_frame && !sched_backgrounded())
        sr_sched_pause_host->menu_frame();
}

/* Interrupt handlers run guest code on the fiber that was interrupted. Give
 * that nested entry its own return-boundary floor so it cannot consume the
 * interrupted thread's direct-call frames. */
static int sched_dispatch_interrupt_guest(CpuState *cpu, uint32_t entry,
                                          uint32_t interrupted_sp,
                                          const char *owner,
                                          uint32_t *fatal_target) {
    SrAotReturnBoundaryScope scope;
    sr_aot_return_boundary_scope_begin(&scope, interrupted_sp, cpu->r[29]);
    dispatch_from_host(cpu, entry);
    const uint32_t flow_kind = cpu->flow_kind;
    const uint32_t flow_target = cpu->flow_target;
    const int scope_failed = sr_aot_return_boundary_scope_end(cpu, &scope, owner);
    if (scope_failed || flow_kind == SR_FLOW_FATAL || cpu->flow_kind == SR_FLOW_FATAL) {
        if (fatal_target)
            *fatal_target = cpu->flow_kind == SR_FLOW_FATAL ? cpu->flow_target : flow_target;
        return 1;
    }
    return 0;
}

static int sched_env_switch(int *cached, const char *name);

/* Diagnostic switches read on every delivered VBLANK, once per process like the per-call
 * ones below (sched_env_switch, #1296). */
static int sched_vblog_on(void) {
    static int enabled = -1;
    return sched_env_switch(&enabled, "SR_VBLOG");
}

static int sched_pcsample_on(void) {
    static int enabled = -1;
    return sched_env_switch(&enabled, "SR_PCSAMPLE");
}

static int sched_cbsnap_on(void) {
    static int enabled = -1;
    return sched_env_switch(&enabled, "SR_CBSNAP");
}

/* Save states (#2146 stage 1, replay_checkpoint.h): a run that keeps a save-state recording plays
 * on the deterministic clock, which runs as fast as the host can. While it is live, each delivered
 * VBLANK waits until the host has spent a PSP display period (60000/1001 Hz) on every VBLANK the
 * count advanced by, so the game plays at its own speed; the replay that loads a state does not
 * wait. It is a host wait and nothing else: under SR_DETERMINISTIC_CLOCK=1 no value the guest reads
 * comes from the host clock. A host more than four periods behind (a pause, a slow stretch) starts
 * the grid again from now rather than hurrying to catch up. */
static int s_savestate_host_paced; /* set by replay_checkpoint.c (sched_set_savestate_host_paced) */
static uint64_t s_det_pace_next_ns;
static uint32_t s_det_pace_rem;
static uint32_t s_det_pace_vcount;

void sched_set_savestate_host_paced(int on) { s_savestate_host_paced = on != 0; }

static void det_host_pace(void) {
    const uint32_t vcount = sr_display_vcount();
    uint32_t periods = vcount - s_det_pace_vcount;
    const uint64_t now = host_now_ns();
    s_det_pace_vcount = vcount;
    if (!s_det_pace_next_ns || periods > 4u || now > s_det_pace_next_ns + 4u * 16683333u) {
        s_det_pace_next_ns = now;
        s_det_pace_rem = 0u;
        periods = 1u;
    } else if (s_det_pace_next_ns > now) {
        const uint64_t wait_started = sr_perf_now_ns();
        sr_rt_phase = SR_RT_PHASE_HOST_WAIT;
        sched_host_delay_ns(s_det_pace_next_ns - now);
        sr_perf_guest_idle_wait(wait_started);
        sr_rt_phase = SR_RT_PHASE_SCHED;
    }
    for (; periods; periods--) {
        s_det_pace_next_ns += 16683333u;
        s_det_pace_rem += 20000u;
        if (s_det_pace_rem >= 60000u) {
            s_det_pace_next_ns++;
            s_det_pace_rem -= 60000u;
        }
    }
}

static void sched_mmcss_look(uint64_t now);

static void deliver_vblank(void) {
    sched_pause_assert_no_guest("deliver_vblank");
    /* Reset the host-clock quantum so the OOB source check in sr_yield won't double-fire. */
    vblank_pace_quantum_init();
    vblank_clock_reset();
    s_vbl_count++;
    sched_mmcss_look(s_last_vblank_ns);
    if (g_ace_on) {
        const int normal_epoch = s_readout_old_vblanks == 0;
        if (!normal_epoch) s_readout_old_vblanks--;
        ace_note_display_vblank(s_pace_on > 0, normal_epoch);
    }
    s_vbl_last_us = s_vtime_us;   /* start edge: the vblank interval runs from here */
    sr_perf_vblank();

    /* A delivered VBLANK writes NO guest memory. The guest's own VBLANK sub-interrupt
     * handler (dispatched below) advances its frame/vsync words; the runtime has no
     * evidence that PSP firmware writes title memory at VBLANK (assumed from the
     * documented sub-interrupt model, not measured). An earlier build also added one to
     * a title-named pair of words here, so a guest whose handler maintains the same words
     * saw every VBLANK counted twice and a loop gated on "two VBLANKs elapsed" passed after
     * one. Measured on the flagship title screen against PPSSPP: 55.16 vs 30.0 game
     * frames/s before (1.84x), 27.75 after. */

    static unsigned long long vb = 0;
    if (sched_vblog_on() && (++vb % 1) == 0) {
        uint32_t h0 = 0u, a0 = 0u;
        int first = sr_vblank_subintr(0u, &h0, &a0);
        fprintf(stderr, "vblank #%llu (handler0=0x%x) prims=%u\n", vb, first > 0 ? h0 : 0u,
                g_frame_prims);
    }
    g_frame_prims = 0;

    int wakes_display_waiter = 0;
    for (int i = 0; i < s_ntcb; i++) {
        TCB *t = &s_tcb[i];
        if (!t->deleted && t->state == TH_WAIT_OBJ && t->wait_obj == VBLANK_WAIT_OBJ) {
            wakes_display_waiter = 1;
            break;
        }
    }
    if (wakes_display_waiter || s_vblank_resume_anchor_pending) {
        s_vbl_delivery_anchor_us = s_vtime_us;
        s_vbl_delivery_anchor_valid = 1;
    }
    s_vblank_resume_anchor_pending = 0;
    sched_wake(VBLANK_WAIT_OBJ);
    if (sched_pcsample_on()) {
        static unsigned long n = 0;
        if ((n++ % 30) == 0) fprintf(stderr, "PCSAMPLE frame=%lu interrupted_pc=0x%08x ra=0x%08x\n",
                                     n, s_cpu->pc, s_cpu->r[31]);
    }
    CpuState save;
    memcpy(&save, s_cpu, sizeof(CpuState));
    const SrSchedHandlerFrame interrupt_frame = sched_interrupt_handler_enter();
    uint32_t interrupt_fatal_target = 0u;
    int interrupt_fatal = 0;
    int handler_ran = 0;
    /* Every registered and enabled VBLANK sub-interrupt handler runs on this VBLANK, in
     * sub-interrupt number order whatever order they were registered in: handlers registered
     * on 3, 0, 2 and 1 run as 0, 1, 2, 3 on every VBLANK, each with its own (no, arg)
     * (PSP-3000 6.61, PSP-KERNEL-SEM-001 subintr-order, 2026-10-31). A title can keep several
     * at once, for example its frame counter on 0 and a video player's on 1. */
    for (uint32_t no = 0u; !interrupt_fatal; no++) {
        uint32_t h = 0u, arg = 0u;
        int sub = sr_vblank_subintr(no, &h, &arg);
        if (sub < 0) break;
        if (sub == 0) continue;
        handler_ran = 1;
#if defined(__3DS__) || defined(SR_HLE_THREAD_SELFTEST)
        sched_scanout_invalidate();
#endif
        /* An interrupt frame is a nested call on the interrupted register file,
         * not a zeroed synthetic process. Set only the ABI fields owned by the
         * handler; the complete frame is restored after the last handler returns. */
        memcpy(s_cpu, &save, sizeof(CpuState));
        s_cpu->r[29] = SR_VBLANK_STACK_TOP; /* dedicated interrupt stack (above thread stacks, below nested frames) */
        s_cpu->r[28] = s_gp;
        /* A sub-interrupt handler is called as handler(no, arg): a0 is the sub-interrupt number
         * the guest registered and a1 is its arg (PSPSDK pspintrman.h; the SDK vsync sample
         * declares `void on_vblank(int sub, void *data)`). A retail title's handler reads its
         * event-flag id from 4(a1) and ignores a0; with the arg in a0 it set event flag 0 every
         * vblank (UNKNOWN_EVFID) and its movie threads waited forever. */
        s_cpu->r[4] = no;
        s_cpu->r[5] = arg;
        s_cpu->r[31] = SR_HOST_RETURN_PC;
        s_cpu->vfpuCtrl[0] = 0xe4; s_cpu->vfpuCtrl[1] = 0xe4;
        s_cpu->pc = h;
        if (sched_cbsnap_on()) {
            /* VBLANK sub-interrupt pre-snapshot. The entry here is an InterruptManager
             * sub-interrupt handler (interrupt 30), not a s_callbacks[] slot. */
            fprintf(stderr, "CBSNAP: legacy-pre entry=0x%08x a0=0x%08x (cpu pc=0x%08x sp=0x%08x)\n",
                    h, s_cpu->r[4], save.pc, save.r[29]);
            fprintf(stderr, "  insn[entry  ]=0x%08x insn[entry+4]=0x%08x insn[entry+8]=0x%08x\n",
                    MEM_R32(h), MEM_R32(h + 4), MEM_R32(h + 8));
            fflush(stderr);
        }
        interrupt_fatal = sched_dispatch_interrupt_guest(s_cpu, h, save.r[29], "VBLANK sub-interrupt",
                                                         &interrupt_fatal_target);
        if (sched_cbsnap_on()) {
            fprintf(stderr, "CBSNAP: legacy-post entry=0x%08x v0=0x%08x a0=0x%08x sp=0x%08x ra=0x%08x\n",
                    h, s_cpu->r[2], s_cpu->r[4], s_cpu->r[29], s_cpu->r[31]);
            fflush(stderr);
        }
    }
    if (handler_ran) s_vbl_handler_count++;
    /* The VBLANK callback hook. sr_vblank_dispatch_registered() is a deliberate no-op (the
     * vblank interrupt dispatches no callbacks); its return-boundary scope stays so that a
     * future hook running guest code is bounded the same way as the handlers above. */
    SrAotReturnBoundaryScope callback_scope;
    sr_aot_return_boundary_scope_begin(&callback_scope, save.r[29], s_cpu->r[29]);
    sr_vblank_dispatch_registered();
    int callback_scope_failed = sr_aot_return_boundary_scope_end(
        s_cpu, &callback_scope, "VBLANK callback pump");
    if (callback_scope_failed || s_cpu->flow_kind == SR_FLOW_FATAL) {
        interrupt_fatal = 1;
        interrupt_fatal_target = s_cpu->flow_target;
    }

    sched_interrupt_handler_leave(interrupt_frame);
    memcpy(s_cpu, &save, sizeof(CpuState));
    if (interrupt_fatal) {
        s_cpu->flow_kind = SR_FLOW_FATAL;
        s_cpu->flow_target = interrupt_fatal_target;
    }
    /* Interrupt return: the interrupted ll..sc window, if any, is over. */
    sr_cpu_link_clear(s_cpu);
    /* HLE advances the scripted input segment before it latches this VBLANK's
     * pad sample. Check the pause script after that work so a same-VBLANK press
     * can be deferred until the guest reads it and queues its audio stimulus. */
    sr_vblank_tick();
    if (s_det_clock && s_savestate_host_paced) det_host_pace();
    if (s_vblank_host) {
#if defined(__3DS__) || defined(SR_HLE_THREAD_SELFTEST)
        sched_scanout_invalidate();
#endif
        s_vblank_host();
    }
    sched_pause_script_maybe_request();
}

/* Service only sources whose delivery semantics are implemented. Unknown
 * source bits deliberately remain pending rather than being silently dropped;
 * adding a source handler later cannot lose an event raised today. */
/* Can the runtime still produce AND deliver a VBLANK?
 *
 * A thread parked on VBLANK_WAIT_OBJ carries no finite deadline, so no guest
 * timer can wake it -- but the runtime itself is the event source, and
 * deliver_vblank() wakes every VBLANK waiter unconditionally. "No guest timer
 * can wake this" is therefore not the same claim as "nothing can wake this",
 * and the idle path has to test the second one.
 *
 * Both halves of the chain are required:
 *   - production: scheduler_latch_due_events() raises nothing once the source
 *     deadline has saturated, so a saturated deadline means no further edges;
 *   - delivery: scheduler_service_pending() is a no-op while interrupts are
 *     disabled, so a raised source is never turned into a wake either.
 *
 * With either half missing the wait is genuinely unsatisfiable and must be
 * reported, not waited on. Dispatch state is deliberately NOT part of this:
 * suspended dispatch stops thread switching, not interrupt service, and VBLANK
 * delivery continues across it. */
static int vblank_event_producible(void) {
    return s_interrupts_enabled && s_vbl_next_us != UINT64_MAX;
}

/* ---- kernel alarms: sceKernelSetAlarm / sceKernelCancelAlarm ----------------------------
 *
 * An alarm is a one-shot guest-time timer whose handler is guest code that runs in
 * interrupt context (s_cur == -1, the same dedicated interrupt stack and register frame
 * the VBLANK source uses).  The model, in the order the scheduler applies it:
 *
 *   - Set: the deadline is the guest clock (vtime_refresh) plus the requested
 *     microseconds.  A zero request is due at the next service point.
 *   - Delivery is an interrupt-service step, so it happens exactly where VBLANK
 *     delivery does: scheduler_service_pending(), which only runs while CPU interrupts
 *     are enabled and never re-enters itself.  An alarm that comes due under a
 *     CpuSuspendIntr window therefore runs at the matching resume, and a handler runs
 *     to completion before any other interrupt source or thread, as on a PSP
 *     (PSP-HLE-INTR-002, hold-*).  Due alarms run in deadline order, oldest set first
 *     (mask-alarms-*; the tie is unmeasured).  VBLANK episodes are delivered ahead of
 *     alarms, except when both came due inside one CpuSuspendIntr window: a PSP runs the
 *     alarm first then, whichever was due first (mask-vbl-alarm, mask-alarm-vbl;
 *     scheduler_service_window_timers).  Its handler already reads the VCOUNT that the resume
 *     credits for the window; what a PSP shows there is unmeasured.
 *   - The handler gets the `common` word in $a0.  Its $v0 is the re-arm period in
 *     microseconds: non-zero re-arms the SAME alarm UID that many microseconds after
 *     the call's SCHEDULED time, not the time it was delivered (docs/HARDWARE_ORACLE.md:
 *     "An alarm handler's non-zero return reschedules it"; PSP-HLE-INTR-001 put the calls
 *     on the scheduled grid), zero ends it and releases the UID.  A late call therefore
 *     owes the calls it fell behind on, SCHED_ALARM_LATE_GAP_US apart (scheduler_alarm_rearm).
 *   - Cancel releases a pending alarm.  A cancel from inside the alarm's own handler
 *     also works and suppresses the re-arm.  A UID that was cancelled, or whose
 *     one-shot already ran, is unknown: SCE_KERNEL_ERROR_UNKNOWN_ALMID.
 *   - The idle scheduler treats the earliest armed alarm as a wake source (see
 *     sched_classify_idle), so a thread waiting for its handler cannot be reported as
 *     a deadlock, and alarms never keep a run alive once no thread is waiting.
 *
 * Handlers run with s_cur == -1, so sched_is_intr_context() is true and every API that
 * refuses a blocking wait from interrupt context refuses it here too. */
/* A PSP has no small alarm table: PSP-ALARM-001 (alarm-table-exhaustion) set 4289 and 4286 alarms
 * before NO_MEMORY, and pspautotests tests/threads/alarm/set (issue #5681) over 1000. The console's count follows
 * its free kernel memory, which is not modelled; this is the smaller of the two. */
#define SCHED_ALARM_MAX 4286u
#define SCHED_ALARM_LATE_GAP_US 215u   /* between two calls that are both late (scheduler_alarm_rearm) */
/* Unknown alarm id.  Measured on hardware (docs/HARDWARE_ORACLE.md, kernel-object table:
 * Alarm 0x8002019F) and named SCE_KERNEL_ERROR_UNKNOWN_ALMID in the public PSPSDK
 * pspkerror.h. */
#define SCHED_ERROR_UNKNOWN_ALMID 0x8002019fu
/* The alarm table is exhausted: SCE_KERNEL_ERROR_NO_MEMORY, measured (PSP-ALARM-001). */
#define SCHED_ERROR_ALARM_NO_MEMORY 0x80020190u

typedef struct {
    uint32_t uid;        /* 0 marks a free slot */
    uint32_t handler;    /* guest entry */
    uint32_t common;     /* guest word handed to the handler in $a0 */
    uint64_t deadline;   /* guest time of the next delivery; SCHED_WAIT_FOREVER from its handler's call to
                          * the end of that interrupt service (scheduler_alarm_rearm) */
    uint64_t schedule;   /* the scheduled time: what sceKernelReferAlarmStatus reports and a re-arm counts from */
    uint64_t seq;        /* set order, the tie-break between equal deadlines */
} SchedAlarm;

static SchedAlarm s_alarms[SCHED_ALARM_MAX];
static unsigned s_alarm_live;     /* slots in use: a scan ends at the last live one, not at the table's end */
static uint64_t s_alarm_seq;

static void sched_alarm_reset(void) {
    memset(s_alarms, 0, sizeof(s_alarms));
    s_alarm_live = 0;
    s_alarm_seq = 0;
}

uint32_t sched_alarm_info(uint32_t uid, uint32_t words[5]) {
    for (unsigned i = 0; uid && i < SCHED_ALARM_MAX; ++i) {
        const SchedAlarm *a = &s_alarms[i];
        if (a->uid != uid) continue;
        words[0] = 20;
        words[1] = (uint32_t)a->schedule;
        words[2] = (uint32_t)(a->schedule >> 32);
        words[3] = a->handler;
        words[4] = a->common;
        return 0;
    }
    return SCHED_ERROR_UNKNOWN_ALMID;
}

uint32_t sched_alarm_set(uint64_t clock_us, uint32_t handler, uint32_t common) {
    int slot = -1;
    for (unsigned i = 0; i < SCHED_ALARM_MAX; i++)
        if (s_alarms[i].uid == 0u) { slot = (int)i; break; }
    if (slot < 0) return SCHED_ERROR_ALARM_NO_MEMORY;
    uint32_t uid = sr_alloc_uid();
    if (uid == 0u) return SCHED_ERROR_ALARM_NO_MEMORY;
    vtime_refresh();
    SchedAlarm *a = &s_alarms[slot];
    a->uid = uid;
    a->handler = handler;
    a->common = common;
    /* threads/alarm/set records a near-zero interval for UINT64_MAX - 1. */
    a->deadline = a->schedule = s_vtime_us + clock_us;
    a->seq = ++s_alarm_seq;
    s_alarm_live++;
    return uid;
}

uint32_t sched_alarm_cancel(uint32_t uid) {
    if (uid == 0u) return SCHED_ERROR_UNKNOWN_ALMID;
    for (unsigned i = 0; i < SCHED_ALARM_MAX; i++) {
        if (s_alarms[i].uid != uid) continue;
        memset(&s_alarms[i], 0, sizeof(s_alarms[i]));
        s_alarm_live--;
        return 0u;
    }
    return SCHED_ERROR_UNKNOWN_ALMID;
}

/* SCHED_WAIT_FOREVER is never due, also not on a clock that has run to its end. */
static int sched_deadline_due(uint64_t deadline) {
    return deadline != SCHED_WAIT_FOREVER && deadline <= s_vtime_us;
}

/* Earliest guest-time deadline of an alarm that is waiting to fire, else
 * SCHED_WAIT_FOREVER.  An alarm whose handler is running is not waiting. */
static uint64_t sched_alarm_next_deadline(void) {
    uint64_t next = SCHED_WAIT_FOREVER;
    if (!s_alarm_live) return next;
    for (unsigned i = 0, left = s_alarm_live; left && i < SCHED_ALARM_MAX; i++) {
        if (!s_alarms[i].uid) continue;
        left--;
        if (s_alarms[i].deadline < next) next = s_alarms[i].deadline;
    }
    return next;
}

/* The deadline the idle scheduler can actually wait for: an alarm is only a wake source
 * while CPU interrupts are enabled, because that is the only time it can be delivered. */
static uint64_t sched_alarm_wake_deadline(void) {
    return s_interrupts_enabled ? sched_alarm_next_deadline() : SCHED_WAIT_FOREVER;
}

static int scheduler_alarm_due_slot(void) {
    if (!s_alarm_live) return -1;
    int best = -1;
    for (unsigned i = 0, left = s_alarm_live; left && i < SCHED_ALARM_MAX; i++) {
        const SchedAlarm *a = &s_alarms[i];
        if (!a->uid) continue;
        left--;
        if (!sched_deadline_due(a->deadline)) continue;
        if (best < 0 || a->deadline < s_alarms[best].deadline ||
            (a->deadline == s_alarms[best].deadline && a->seq < s_alarms[best].seq))
            best = (int)i;
    }
    return best;
}

/* Run the handler of the due alarm in `slot` as one interrupt episode on the interrupted
 * register file, then apply its return value.  Called only from the interrupt-service
 * loop, so CPU interrupts are enabled and no other interrupt handler is active.
 *
 * A non-zero return is the delay to the next call counted from this call's SCHEDULED
 * time, not from when it ran (PSP-HLE-INTR-001, alarm-ret-20ms: 20000 us returns gave calls
 * at 10046, 30049, 50053, 70046, 90047 and 110048 us, on the scheduled grid with no drift).
 * When the next call comes is settled as the interrupt service ends (scheduler_alarm_rearm).
 * Whether a return below 100 us is raised to 100 us, as the VTimer handler return is, cannot be
 * seen in alarm call times and is not measured: the return is used as returned. */
static void scheduler_alarm_deliver(int slot) {
    SchedAlarm *a = &s_alarms[slot];
    const uint32_t uid = a->uid, handler = a->handler, common = a->common;
    a->deadline = SCHED_WAIT_FOREVER;     /* not pending while its own handler runs */

    CpuState save;
    memcpy(&save, s_cpu, sizeof(CpuState));
    s_cpu->r[29] = SR_VBLANK_STACK_TOP;   /* the dedicated interrupt stack */
    s_cpu->r[28] = s_gp;
    s_cpu->r[4] = common;
    s_cpu->r[31] = SR_HOST_RETURN_PC;
    s_cpu->vfpuCtrl[0] = 0xe4; s_cpu->vfpuCtrl[1] = 0xe4;
    s_cpu->pc = handler;
    const SrSchedHandlerFrame interrupt_frame = sched_interrupt_handler_enter();
    uint32_t interrupt_fatal_target = 0u;
    int interrupt_fatal = sched_dispatch_interrupt_guest(
        s_cpu, handler, save.r[29], "scheduler alarm handler", &interrupt_fatal_target);
    const uint32_t period = s_cpu->r[2];
    sched_interrupt_handler_leave(interrupt_frame);
    memcpy(s_cpu, &save, sizeof(CpuState));
    if (interrupt_fatal) {
        s_cpu->flow_kind = SR_FLOW_FATAL;
        s_cpu->flow_target = interrupt_fatal_target;
    }
    /* Interrupt return: the interrupted ll..sc window, if any, is over. */
    sr_cpu_link_clear(s_cpu);

    /* The handler may have cancelled this very alarm, and the slot may even have been
     * reused: only the UID says whether the alarm is still the one that was delivered. */
    a = &s_alarms[slot];
    if (a->uid != uid) return;
    if (period == 0u) {
        memset(a, 0, sizeof(*a));
        s_alarm_live--;
        return;
    }
    a->schedule = sat_add_u64(a->schedule, period);
}

/* The end of an interrupt service: every alarm that asked for another call in it gets its time. A
 * late call owes the calls whose scheduled times it fell behind. A PSP makes them about 215 us apart,
 * each behind its schedule, when the interrupted thread has gone on past the resume (PSP-HLE-INTR-001,
 * alarm-ret-1us; PSP-HLE-INTR-002, mask-alarm-again). So no alarm gets a second call in one service,
 * however long the handlers in it take, and the gap starts here, after the last of them. When the next
 * service finds the gap over, because other work filled it, the second call can still come before a
 * thread has run; no cell measures that (#6438). Only the delivery moves, not the schedule. A next call
 * that is not late keeps its scheduled time, also when that is less than the gap away, which is not
 * measured. */
static void scheduler_alarm_rearm(void) {
    int clock_read = 0;
    for (unsigned i = 0, left = s_alarm_live; left && i < SCHED_ALARM_MAX; i++) {
        SchedAlarm *a = &s_alarms[i];
        if (!a->uid) continue;
        left--;
        if (a->deadline != SCHED_WAIT_FOREVER) continue;
        if (!clock_read++) vtime_refresh();   /* the handlers took time that none of them may have read */
        a->deadline = a->schedule > s_vtime_us ? a->schedule
                                               : scheduler_deadline_after(SCHED_ALARM_LATE_GAP_US);
    }
}

/* The interrupt-service loop's alarm step: deliver the most overdue alarm, if one is due. */
static void scheduler_alarm_service_one(void) {
    int slot = scheduler_alarm_due_slot();
    if (slot >= 0) scheduler_alarm_deliver(slot);
}

/* ---- opt-in GE completion timing (hle.c, SR_GE_TIMING) ---------------------------------
 *
 * With the model on, a GE list that reached its END is not complete until the guest clock
 * passes its modelled completion time; hle.c owns the model and the list table.  Completion
 * is an interrupt source like an alarm: it is delivered only from
 * scheduler_service_pending(), after any owed VBLANK episode and ahead of alarms, in
 * interrupt context (s_cur == -1), and while somebody waits its deadline is an idle wake
 * source.  The exception is the resume of a masked window that owes a VBLANK: the timers due
 * there run first, then the VBLANK, then the completion (scheduler_service_window_timers).
 * A completion's order against either is an unmeasured choice.  hle.c registers the hooks; a build without it keeps them NULL. */
static SrSchedGeNextDeadline s_ge_timing_next;
static SrSchedGeServiceDue s_ge_timing_service;

void sched_set_ge_timing_hooks(SrSchedGeNextDeadline next_deadline, SrSchedGeServiceDue service_due) {
    s_ge_timing_next = next_deadline;
    s_ge_timing_service = service_due;
}

/* Every waiting GE finish callback (hle_route.c ge_finish_callback: one a VBLANK episode's
 * handlers raised waits while the handler runs, and one a thread raised under the mask waits for
 * the resume) runs when each owed VBLANK episode returns, before the next one, so a backlog of
 * episodes cannot pile completions up behind one another. */
static SrSchedGeServiceDue s_ge_waiting_deliver;

void sched_set_ge_waiting_hook(SrSchedGeServiceDue deliver_waiting) {
    s_ge_waiting_deliver = deliver_waiting;
}

static uint64_t sched_ge_next_deadline(void) {
    return s_ge_timing_next ? s_ge_timing_next() : SCHED_WAIT_FOREVER;
}

/* Like an alarm, a GE completion is only a wake source while it can be delivered. */
static uint64_t sched_ge_wake_deadline(void) {
    return s_interrupts_enabled ? sched_ge_next_deadline() : SCHED_WAIT_FOREVER;
}

static int scheduler_ge_due(void) {
    return s_ge_timing_service && sched_deadline_due(sched_ge_next_deadline());
}

/* One interrupt episode: complete every due list.  The completion path saves and restores
 * the interrupted register file around each guest finish callback itself. */
static void scheduler_ge_service(void) {
    const SrSchedHandlerFrame interrupt_frame = sched_interrupt_handler_enter();
    s_ge_timing_service();
    sched_interrupt_handler_leave(interrupt_frame);
    sr_cpu_link_clear(s_cpu);
}

/* ---- VTimer handlers (hle.c, sceKernelSetVTimerHandler) ---------------------------------
 *
 * A VTimer handler is a timer interrupt like an alarm: hle.c owns the timers and reports the
 * earliest guest-time deadline of a running timer with a handler; the scheduler delivers it
 * from scheduler_service_pending(), in interrupt context, at the alarms' priority, and while
 * somebody waits its deadline is an idle wake source. */
static SrSchedVtimerNextDeadline s_vtimer_next;
static SrSchedVtimerListDue s_vtimer_list_due;
static SrSchedVtimerServiceOne s_vtimer_service;

void sched_set_vtimer_hooks(SrSchedVtimerNextDeadline next_deadline,
                            SrSchedVtimerListDue list_due,
                            SrSchedVtimerServiceOne service_one) {
    s_vtimer_next = next_deadline;
    s_vtimer_list_due = list_due;
    s_vtimer_service = service_one;
}

static uint64_t sched_vtimer_next_deadline(void) {
    return s_vtimer_next ? s_vtimer_next() : SCHED_WAIT_FOREVER;
}

static uint64_t sched_vtimer_wake_deadline(void) {
    return s_interrupts_enabled ? sched_vtimer_next_deadline() : SCHED_WAIT_FOREVER;
}

static int scheduler_vtimer_due(void) {
    return s_vtimer_service && sched_deadline_due(sched_vtimer_next_deadline());
}

/* One interrupt episode: the handler of VTimer `uid` if it is due, or the most overdue one for
 * uid 0.  hle.c saves and restores the interrupted register file around the guest handler. */
static void scheduler_vtimer_service(uint32_t uid) {
    const SrSchedHandlerFrame interrupt_frame = sched_interrupt_handler_enter();
    s_vtimer_service(uid);
    sched_interrupt_handler_leave(interrupt_frame);
    sr_cpu_link_clear(s_cpu);
}

/* The timed sources that ready a waiter without being a thread's own wait: an alarm, a GE
 * list's modelled completion, a VTimer and a transfer window's end, each SCHED_WAIT_FOREVER
 * when it has nothing pending. Every scan that bounds an idle wait or a turbo jump reads
 * this one list, so no copy can leave a source out. */
enum { SCHED_TIMED_SOURCES = 4 };
static void sched_timed_source_deadlines(uint64_t out[SCHED_TIMED_SOURCES]) {
    out[0] = sched_alarm_wake_deadline();
    out[1] = sched_ge_wake_deadline();
    out[2] = sched_vtimer_wake_deadline();
    out[3] = sched_transfer_wake_deadline();
}

/* The earliest of them, SCHED_WAIT_FOREVER when none is pending. */
static uint64_t sched_timed_source_soonest(void) {
    uint64_t d[SCHED_TIMED_SOURCES];
    sched_timed_source_deadlines(d);
    uint64_t soonest = SCHED_WAIT_FOREVER;
    for (int i = 0; i < SCHED_TIMED_SOURCES; i++)
        if (d[i] < soonest) soonest = d[i];
    return soonest;
}

/* The scheduler's idle classification, as a pure read of scheduler state.
 *
 * Factored out of sched_run so the policy is directly testable: the loop it used
 * to live in is only reachable from driver.c, which is why the previous version
 * of this decision shipped with no executable coverage at all. */
typedef struct {
    uint64_t soonest;        /* earliest finite wake deadline, else SCHED_WAIT_FOREVER */
    int waiting_on_vblank;   /* a live thread waits for the next VBLANK: parked on
                              * VBLANK_WAIT_OBJ, or on CTRL_WAIT_OBJ, which the sample
                              * taken at each VBLANK wakes (sr_ctrl_sample) */
    int vblank_can_wake;     /* ...and the source can still fire AND be serviced */
    int handler_can_wake;    /* a thread waits and an enabled guest VBLANK handler will still run:
                              * it may ready the thread (sched_run bounds how long it may take) */
    int unwakeable;          /* nothing the runtime can do will ready anyone */
} SchedIdleState;

/* A guest VBLANK handler is registered and enabled. */
static int sched_vblank_handler_enabled(void) {
    uint32_t handler = 0u, arg = 0u;
    int sub;
    for (uint32_t no = 0u; (sub = sr_vblank_subintr(no, &handler, &arg)) >= 0; no++)
        if (sub > 0) return 1;
    return 0;
}

static SchedIdleState sched_classify_idle(void) {
    SchedIdleState st;
    st.soonest = SCHED_WAIT_FOREVER;
    st.waiting_on_vblank = 0;
    int any_waiting = 0;
    for (int i = 0; i < s_ntcb; i++) {
        /* Ready but suspended waits for a resume, which a handler may still make: a wake source for
         * it is one for the run (#4083, #5926). It has no deadline of its own. */
        if (s_tcb[i].state == TH_READY && s_tcb[i].suspended) any_waiting = 1;
        if (s_tcb[i].state != TH_WAIT_DELAY && s_tcb[i].state != TH_WAIT_OBJ) continue;
        any_waiting = 1;
        if (s_tcb[i].wake < st.soonest) st.soonest = s_tcb[i].wake;
        if (!s_tcb[i].deleted && s_tcb[i].state == TH_WAIT_OBJ &&
            (s_tcb[i].wait_obj == VBLANK_WAIT_OBJ || s_tcb[i].wait_obj == CTRL_WAIT_OBJ))
            st.waiting_on_vblank = 1;
    }
    /* A pending alarm is a guest timer like any other deadline, but only while somebody is
     * waiting: its handler can release a waiter, whereas with nobody waiting there is
     * nothing left for it to wake and it must not keep a finished run alive. */
    if (any_waiting) {
        const uint64_t source = sched_timed_source_soonest();
        if (source < st.soonest) st.soonest = source;
    }
    /* Object identity alone is not a licence to keep spinning: the source has to
     * still be able to fire and to be serviced. */
    st.vblank_can_wake = st.waiting_on_vblank && vblank_event_producible();
    /* A handler that stopped the run wakes nobody any more. */
    st.handler_can_wake = any_waiting && vblank_event_producible() &&
                          s_cpu->flow_kind != SR_FLOW_FATAL && sched_vblank_handler_enabled();
    st.unwakeable = (st.soonest == SCHED_WAIT_FOREVER) && !st.vblank_can_wake &&
                    !st.handler_can_wake;
    return st;
}

/* How a run ends once nothing can be woken (#3382), as a pure read of the thread table, the
 * same threads sched_classify_idle counts as waiting:
 *   - every guest thread has ended: nothing is left to run;
 *   - every waiting thread sleeps (sceKernelSleepThread[CB]), which only an explicit wakeup
 *     ends: the PSP idiom for a thread whose work is done, such as a callback thread waiting
 *     for an exit request that no one will send in this run;
 *   - otherwise a thread waits on a kernel object, another thread's end, the pad or the
 *     VBLANK, or is ready but suspended and so waits for a resume (#4083), and nothing left can
 *     deliver it: a deadlock, which ends the run as a failure.
 * The first two end the run as before, with status 0, under their own names. */
typedef enum {
    SCHED_END_THREADS_ENDED,
    SCHED_END_THREADS_ASLEEP,
    SCHED_END_DEADLOCK,
} SchedEndKind;

typedef struct {
    SchedEndKind kind;
    int waiting;   /* threads in a wait, or ready but suspended */
    int asleep;    /* ...of them, asleep in sceKernelSleepThread[CB] */
} SchedEndState;

/* The player names a run's stop from the semantic-boundary line in its boot-event file
 * (player_read_semantic_stop), as it does the dispatcher's boundaries. The path comes from the
 * player in a Unicode environment, so on Windows it is read and opened wide. */
#define SCHED_GUEST_DEADLOCK_BOUNDARY "guest-deadlock"
static void sched_record_deadlock_stop(void) {
    /* When the launcher relays this process's output (#3750), the line goes to stderr, in
       order with the rest, and the launcher writes the file. */
    if (nk_shared_output_relayed_env()) {
        nk_shared_relayed_stop(SCHED_GUEST_DEADLOCK_BOUNDARY, 0u);
        return;
    }
#if defined(_WIN32)
    const wchar_t *path = _wgetenv(L"SR_BOOT_EVENT_FILE");
    FILE *events = path && *path ? _wfopen(path, L"ab") : NULL;
#else
    const char *path = getenv("SR_BOOT_EVENT_FILE");
    FILE *events = path && *path ? fopen(path, "ab") : NULL;
#endif
    if (!events) return;
    fprintf(events, "BOOT_EVENT phase=stop reason=semantic-boundary boundary=%s\n",
            SCHED_GUEST_DEADLOCK_BOUNDARY);
    fclose(events);
}

static SchedEndState sched_classify_end(void) {
    SchedEndState end = { SCHED_END_THREADS_ENDED, 0, 0 };
    for (int i = 0; i < s_ntcb; i++) {
        const TCB *t = &s_tcb[i];
        if (t->state != TH_WAIT_DELAY && t->state != TH_WAIT_OBJ &&
            !(t->state == TH_READY && t->suspended)) continue;
        end.waiting++;
        if (t->state == TH_WAIT_OBJ && t->sleeping && t->wait_obj == t->uid) end.asleep++;
    }
    if (end.waiting > 0)
        end.kind = end.asleep == end.waiting ? SCHED_END_THREADS_ASLEEP : SCHED_END_DEADLOCK;
    return end;
}

/* Run the most overdue timer, an alarm or a VTimer handler; the earlier deadline goes first
 * (PSP-HLE-INTR-002, mask-vtimer-alarm and mask-alarm-vtimer). */
static void scheduler_timer_service_one(void) {
    const int alarm = scheduler_alarm_due_slot();
    if (scheduler_vtimer_due() &&
        (alarm < 0 || sched_vtimer_next_deadline() < s_alarms[alarm].deadline)) {
        scheduler_vtimer_service(0u);
    } else {
        scheduler_alarm_service_one();
    }
}

/* A timer that is due when a masked window ends. */
typedef struct {
    uint64_t deadline;
    uint64_t order;      /* the tie-break within a kind: an alarm's set order, a VTimer's slot order */
    uint32_t uid;
    int is_vtimer;       /* an alarm goes first at equal deadlines, as in the service loop */
} SchedWindowTimer;

static int sched_window_timer_before(const SchedWindowTimer *a, const SchedWindowTimer *b) {
    if (a->deadline != b->deadline) return a->deadline < b->deadline;
    if (a->is_vtimer != b->is_vtimer) return a->is_vtimer < b->is_vtimer;
    return a->order < b->order;
}

/* Run the handler of alarm `uid` if it is still armed and due. */
static void scheduler_alarm_service_uid(uint32_t uid) {
    for (unsigned i = 0, left = s_alarm_live; left && i < SCHED_ALARM_MAX; i++) {
        if (!s_alarms[i].uid) continue;
        left--;
        if (s_alarms[i].uid != uid) continue;
        if (sched_deadline_due(s_alarms[i].deadline)) scheduler_alarm_deliver((int)i);
        return;
    }
}

/* The resume of a CpuSuspendIntr window that owes a VBLANK: every alarm and VTimer due at the resume
 * runs before it, by due time (PSP-HLE-INTR-002: 18 of 18 windows with one alarm, due before or after
 * the VBLANK). Each gets one call, by UID, so a timer that reschedules itself into the past neither
 * takes another one's turn nor holds the VBLANK back. Its later calls are left to the service loop that
 * follows: a VTimer's run there, an alarm's once that loop has ended (scheduler_alarm_rearm). A timer
 * that an earlier handler cancelled or moved past now is not called. */
static void scheduler_service_window_timers(void) {
    if (!s_interrupts_enabled || s_servicing_interrupts) return;
    /* About 100 KB with the alarm table, too much for a guest thread's host stack. One list is enough:
     * s_servicing_interrupts keeps a handler from coming back here. */
    static SchedWindowTimer due[SCHED_ALARM_MAX + SR_SCHED_VTIMER_DUE_MAX];
    unsigned n = 0;
    for (unsigned i = 0, left = s_alarm_live; left && i < SCHED_ALARM_MAX; i++) {
        const SchedAlarm *a = &s_alarms[i];
        if (!a->uid) continue;
        left--;
        if (sched_deadline_due(a->deadline))
            due[n++] = (SchedWindowTimer){ .deadline = a->deadline, .order = a->seq, .uid = a->uid };
    }
    if (scheduler_vtimer_due()) {
        SrSchedVtimerDue vtimers[SR_SCHED_VTIMER_DUE_MAX];
        const unsigned count = s_vtimer_list_due(vtimers, SR_SCHED_VTIMER_DUE_MAX);
        for (unsigned i = 0; i < count; i++)
            due[n++] = (SchedWindowTimer){ .deadline = vtimers[i].deadline, .order = i,
                                           .uid = vtimers[i].uid, .is_vtimer = 1 };
    }
    s_servicing_interrupts = 1;
    while (n && s_interrupts_enabled) {   /* a handler may return with interrupts suspended */
        unsigned first = 0;
        for (unsigned i = 1; i < n; i++)
            if (sched_window_timer_before(&due[i], &due[first])) first = i;
        const SchedWindowTimer next = due[first];
        due[first] = due[--n];
        if (next.is_vtimer) scheduler_vtimer_service(next.uid);
        else scheduler_alarm_service_uid(next.uid);
    }
    s_servicing_interrupts = 0;
}

/* Deliver every VBLANK episode the display source has raised.
 *
 * The source raises a COUNT (s_pending_vblanks), one per elapsed display period,
 * because a hardware interrupt is recognized for every edge that arrives while
 * the CPU is still busy with the previous one: the IF bit stays set, the handler
 * runs, and it runs again immediately for each further edge.  A single pending
 * flag turned N elapsed periods into one episode, so a guest whose frame work
 * crossed a period silently lost one -- which is what made a vblank-paced title
 * run at 55 Hz with an exactly-correct VCOUNT.
 *
 * Interrupt masking is deliberately NOT replayed here: an episode the guest chose not
 * to service inside a masked window is not owed again, exactly as the hardware loses
 * it (one pending edge, one handler call).  Masking does not, however, discard what
 * the source owed before the window opened -- see sched_enter_masked(). */
static void scheduler_service_pending(void) {
    if (s_servicing_interrupts) return;
    s_servicing_interrupts = 1;
    while (s_interrupts_enabled &&
           ((s_pending_interrupts & SCHED_INTR_VBLANK) || s_pending_vblanks ||
            scheduler_ge_due() || scheduler_alarm_due_slot() >= 0 || scheduler_vtimer_due())) {
        /* Timers are the lowest-priority source here: only once no VBLANK episode is owed.
         * A due GE completion (opt-in model) sits between the two. A late repeat of an alarm
         * has no place of its own, which is not measured against a later VBLANK. */
        if (!(s_pending_interrupts & SCHED_INTR_VBLANK) && !s_pending_vblanks) {
            if (scheduler_ge_due()) scheduler_ge_service();
            else scheduler_timer_service_one();
            continue;
        }
        s_pending_interrupts &= ~SCHED_INTR_VBLANK;
        /* A bare pending bit with no count is an out-of-band source (turbo mode's
         * quantum): exactly one episode, never zero. */
        uint32_t episodes = s_pending_vblanks ? s_pending_vblanks : 1u;
        s_pending_vblanks = 0;
        for (uint32_t i = 0; i < episodes; i++) {
            /* The handler itself can mask interrupts.  The episodes it never took
             * stay owed -- they elapsed with the I-bit set -- and the next resume
             * delivers them. */
            if (!s_interrupts_enabled) {
                /* episodes - i were not delivered. The latch already credited VCOUNT for each
                 * of them, so they are owed as episodes, not as a masked-window period: the
                 * coalesced flag (one more episode and one more VCOUNT at resume) is left to a
                 * period that comes due under the mask. */
                s_pending_vblanks = episodes - i;
                if (s_readout_old_vblanks > s_pending_vblanks)
                    s_readout_old_vblanks = s_pending_vblanks;
                episodes = i;      /* what the guest actually received */
                break;
            }
            s_vblank_batch_remaining = episodes - i - 1u;
            deliver_vblank();
            sched_auto_load_vblank();
            /* The waiting GE finish callbacks run at this episode's return, before the next
             * owed episode, in interrupt context: the ones its handlers raised, and any a thread
             * raised under the mask before this batch.  Whether a PSP takes a GE finish
             * interrupt raised in a VBLANK handler before the next VBLANK edge it still owes
             * is UNMEASURED; this keeps each callback next to the handler that raised it, as
             * when it ran inside that handler. */
            if (s_ge_waiting_deliver && s_interrupts_enabled) {
                const SrSchedHandlerFrame interrupt_frame = sched_interrupt_handler_enter();
                s_ge_waiting_deliver();
                sched_interrupt_handler_leave(interrupt_frame);
                sr_cpu_link_clear(s_cpu);
            }
        }
        s_vblank_batch_remaining = 0u;
#if defined(__3DS__) || defined(SR_HLE_THREAD_SELFTEST)
        sched_scanout_invalidate();
#endif
        sr_perf_vblank_service(episodes);
        s_vblank_episodes_served += episodes;
    }
    s_servicing_interrupts = 0;
    scheduler_alarm_rearm();   /* with interrupts suspended too: a handler may have left them so */
}

/* Turbo (SR_NOVBPACE=1): jump the virtual clock to the VBLANK source boundary
 * and then actually RUN the source.
 *
 * Moving the clock alone is not enough and is the specific shape of a defect
 * worth naming: a thread parked on VBLANK_WAIT_OBJ carries SCHED_WAIT_FOREVER,
 * so no amount of elapsed virtual time can promote it -- only a delivered edge
 * releases it. Latching and servicing here is what turns the time jump into an
 * event. */
/* A thread switch is deliberately NOT an interrupt-recognition point.
 *
 * The obvious place to service the display source is the switch back into a
 * runnable thread: a period that came due inside the previous thread's syscall
 * (`syscall` class in the delivered-rate attribution) could be delivered there
 * instead of at the next recomp yield.  It was built and measured, and it is not
 * shipped: delivering the backlog at a switch boundary rather than at the guest's
 * own yield point moved the flagship from 27.5 to 24.1-26.0 mean fps and raised the
 * per-second vblank spread from sd 0.57 to sd 2.2, because the vblank handler and
 * its callback walker then run mid-frame-switch instead of where the guest expects
 * them.  Recognition points stay where the guest can observe them: a recomp yield,
 * sceKernelCpuResumeIntr, and the scheduler's idle path.
 *
 * With the masked-window clamp gone (sched_enter_masked) the delivered rate is
 * 59.9 Hz without any of that: the `syscall` class is LATENCY, not loss -- the
 * periods it latches are owed and the next service point delivers them, which the
 * PERF_ATTRIB vblank_owed ledger shows as late_owed == late_delivered with
 * dropped=0.  Closing that latency needs a real interrupt-recognition point inside
 * a long guest stretch, which is a codegen change, not a scheduler-boundary one. */

static void sched_turbo_advance_to_vblank(void) {
    if (s_vbl_next_us > s_vtime_us) s_vtime_us = s_vbl_next_us;
    scheduler_latch_due_events();
    scheduler_service_pending();
}

void (*sr_sched_resume_thread)(CpuState *s, uint32_t uid, const SrResumeFrame *frames, uint32_t count);

/* The body of a thread a direct state restored: its host frames are made again from its resume
 * frames and it goes on from there, until the thread's entry returns as in dispatch_from_host. */
static void sched_run_restored(TCB *t) {
    t->resume_pending = 0;
    if (t->yield_switched) {
        /* What sr_yield does when its own switch returns. */
        t->yield_switched = 0;
        s_pause_switch_from_yield = 0;
    }
    sr_sched_resume_thread(s_cpu, t->uid, t->resume_frames, t->resume_count);
}

static void coro_body(void *param) {
    TCB *t = (TCB *)param;
    for (;;) {
        /* Entry into the thread body: set up args and the host return address. A guest
         * thread whose entry is 0 faults on the PSP at its first fetch (#1375); a loader
         * entry of 0 is a zero-based image's offset-0 function and runs. */
        if (!t->resume_pending) {
            s_cpu->r[4] = t->arglen;
            s_cpu->r[5] = t->argp;
            s_cpu->r[31] = SR_HOST_RETURN_PC;
            if (t->entry == 0u && t->entry_code_pointer) sr_null_code_entry(s_cpu, "thread");
        }
        if (sched_uid_is_worker(t->uid)) fprintf(stderr, "DISPATCH uid=0x%x entry=0x%08x\n", t->uid, t->entry);
        t->has_unwind_jmp = 1;
        if (sr_setjmp(t->unwind_jmp) == 0) {
            if (t->service_body) {
                t->service_body(s_cpu, t->service_arg);   /* a host body: until it returns */
                s_cpu->r[2] = 0u;
            } else if (t->resume_pending) {
                sched_run_restored(t);
            } else {
                dispatch_from_host(s_cpu, t->entry);  /* runs until the thread returns or exits */
            }
        } else {
            /* longjmp path: sched_unwind_current() was called from recomp.c.
             * The C frames of any in-flight nested host->guest call were
             * discarded by that jump, so their guest frames must be reclaimed
             * here: leaving them held would retire pool slots permanently and
             * make this thread's later nested calls fail closed for no reason. */
            unsigned reclaimed = sr_nested_frame_release_owner(t->uid);
            /* A recorded tail transfer is consumed before guest code runs, so none can
             * be live when guest code unwinds the thread (#855). */
            sr_tail_assert_empty("tail-transfer-live-at-unwind");
            /* setjmp discarded the native frames that owned these guest return
             * boundaries. Drop this fiber's abandoned stack before it exits or
             * the thread is restarted. */
            sr_aot_return_boundaries_reset();
            /* The discarded frames also held the tiers sr_exec_leave would have restored. */
            sr_exec_tier_switch(SR_EXEC_TIER_NONE);
            if (sched_uid_is_worker(t->uid)) fprintf(stderr, "FIBER_UNWIND: uid=0x%x cleanly unwound\n", t->uid);
            if (reclaimed)
                fprintf(stderr,
                        "FIBER_UNWIND: uid=0x%x reclaimed %u nested guest-call frame(s)\n",
                        t->uid, reclaimed);
        }
        t->has_unwind_jmp = 0;
        if (sched_uid_is_worker(t->uid)) fprintf(stderr, "DISPATCH uid=0x%x returned pc=0x%08x\n", t->uid, s_cpu->pc);
        /* The entry returned (or was longjmp-unwound) without calling sceKernelExitThread.
         * sched_exit_current applies the measured non-delete ThreadMan exit rule: a positive
         * thread-body return is recorded unchanged, while a signed-negative return is latched
         * as ILLEGAL_ARGUMENT. It then releases sceKernelWaitThreadEnd
         * joiners, unregisters the libc thread state, and marks the TCB
         * DORMANT, and switches to the scheduler. (The old tail only flipped the state
         * flag: joiners blocked on this uid were stranded forever and exit_status kept the
         * NOT_DORMANT sentinel.) If this parked coroutine is ever resumed again, the loop
         * re-enters the body -- but a restart recreates the coroutine, so that resume path
         * is defensive only. */
        if (s_cur >= 0 && &s_tcb[s_cur] == t) {
            /* The kernel runs a module's module_start in a thread of its own and deletes
             * that thread, freeing its stack, once module_start returns: measured on a
             * PSP-3000 (6.61, PSP-MODULE-START-001), where the returned thread's UID answers
             * UNKNOWN_THID and the user partition gains exactly its 256 KiB stack. A service
             * thread is deleted the same way when its body returns (sched_create_service_thread). */
            if (t->module_start || t->service_body) sched_exit_current_delete((int32_t)s_cpu->r[2]);
            else sched_exit_current((int32_t)s_cpu->r[2]);
        } else {
            fprintf(stderr, "coro_body: uid=0x%x returned outside its own schedule slot "
                    "(s_cur=%d) -- parking DORMANT without exit bookkeeping\n", t->uid, s_cur);
            t->state = TH_DORMANT;
            sr_coro_switch(s_sched_coro);
        }
    }
}

extern void sr_callback_unregister_owner(uint32_t thread_uid);
extern void sr_hle_release_thread_resources(uint32_t thread_uid);

static TCB *tcb_by_uid(uint32_t uid);
static uint32_t sched_create_thread_finish(TCB *t, uint32_t entry, int priority, uint32_t stack_size);

/* The recorded service calls `t` is inside end now, because it ends or its frames are discarded:
 * none of them returns (#5330). Those frames hold the outer calls, so this comes before the
 * thread's coroutine is destroyed or unwound. */
static void sched_end_service_calls(TCB *t) {
    SrServiceCall *call = s_cur >= 0 && t == &s_tcb[s_cur] ? &sr_service_call : &t->service_call;
    sr_flight_service_thread_end(call, sched_current_uid());
    *call = (SrServiceCall){0u, 0u, 0u, NULL};
}

/* Thread-owned host resources have one owner and one release point.  Exit and
 * termination release the callback and wait state, while DeleteThread also
 * returns the guest stack range.  The flags live on the TCB so a repeated
 * lifecycle call is an observable no-op instead of a second teardown. */
static void sched_transfer_forget(uint32_t uid);

static void sched_release_thread_resources(TCB *t) {
    unsigned stranded;
    if (!t || t->resources_released) return;
    sched_end_service_calls(t);
    sr_callback_unregister_owner(t->uid);
    sched_wait_abandon_owner(t);
    sched_transfer_forget(t->uid);
    sr_hle_release_thread_resources(t->uid);
    /* Last net under this thread's nested host->guest call frames.  Every normal
     * and error return releases its own frame, and the coro_body unwind path
     * reclaims the chain after a longjmp, so a non-zero count here means a
     * release path was missed -- report and COUNT it instead of absorbing it.
     * The counter is what makes the unwind hook testable: without it a removed
     * reclaim in coro_body is invisible, because this net silently repairs it
     * a few instructions later. */
    stranded = sr_nested_frame_release_owner(t->uid);
    s_stranded_nested_frames += stranded;
    if (stranded)
        fprintf(stderr,
                "sched_release_thread_resources: uid=0x%x still held %u nested guest-call "
                "frame(s) at teardown -- reclaimed, but a release path was missed\n",
                t->uid, stranded);
    t->resources_released = 1;
}

static void stack_reservation_release(uint32_t base, uint32_t size, int in_partition) {
    if (!in_partition) {
        stack_range_release(base, size);
        return;
    }
    if (!s_partition_hole_release) {
        fprintf(stderr, "FATAL: guest stack [0x%08x,0x%08x) came from the user partition, "
                "which has no release installed\n", base, base + size);
        abort();
    }
    s_partition_hole_release(base, size);
}

/* Give the extension the thread's code ran on back and make the stack under it current. */
static void sched_pop_stack_extension(TCB *t) {
    stack_reservation_release(t->stack_base, t->stack_reservation, t->stack_in_partition);
    const SchedStack *under = &t->under[--t->extensions];
    t->stack_base = under->base;
    t->stack_size = under->size;
    t->stack_reservation = under->reservation;
    t->stack_in_partition = under->in_partition;
}

static void sched_release_thread_stack(TCB *t) {
    if (!t || t->stack_released) return;
    while (t->extensions > 0) sched_pop_stack_extension(t);
    stack_reservation_release(t->stack_base, t->stack_reservation, t->stack_in_partition);
    t->stack_released = 1;
}

/* Public PSPSDK pspthreadman.h: PSP_THREAD_ATTR_NO_FILLSTACK "Disables filling the stack
 * with 0xFF on creation". */
#define SCHED_THREAD_ATTR_NO_FILLSTACK 0x00100000u
#define SCHED_STACK_FILL_BYTE          0xffu
/* A thread's k0 block (PSP-THREAD-K0-001): the top 0x100 bytes of its stack. */
#define SCHED_K0_BLOCK_SIZE            0x100u
#define SCHED_K0_UID                   0xc0u
#define SCHED_K0_STACK_BASE            0xc8u
#define SCHED_K0_ONES_0                0xf8u
#define SCHED_K0_ONES_1                0xfcu
/* sceKernelGetThreadStackFreeSize starts counting this many bytes above the low end. */
#define SCHED_STACK_FREE_SKIP          0x10u

/* sceKernelGetThreadStackFreeSize(thid): the run of untouched fill bytes in the selected
 * thread's own stack, counted upward from SCHED_STACK_FREE_SKIP bytes above its low end;
 * thid 0 selects the calling thread.  Public PSPAutotests tests/threads/threads/stackfree.c
 * and stackfree.expected (hrydgard/pspautotests e821a1ba):
 *  - a new stack is filled with 0xFF: a thread that writes 1 KiB of 0xFF into its frame
 *    answers the free size of a thread that writes nothing (0xea0), and one that writes
 *    1 KiB of 0x00 answers 0x400 less (0xaa0);
 *  - in each of those cells the free size is 0x10 below the same thread's
 *    sceKernelCheckThreadStack value, read here as its SP's distance from the low end, so
 *    the lowest 0x10 bytes are not counted.  What the PSP keeps there is not measured;
 *  - a thread created with NO_FILLSTACK answers 0.  The capture's three no-fill cells pass
 *    it together with 0x00400000, which this runtime does not model;
 *  - -1, 0xDEADBEEF and a deleted thread answer UNKNOWN_THID; a created, ready, finished
 *    or suspended thread and the caller answer a size.
 * A NO_FILLSTACK stack holds no fill bytes, so it answers 0 from the attribute recorded at
 * creation.  Two cases are not measured: a no-fill stack placed over memory that still
 * holds 0xFF, and whether restarting a finished thread fills its stack again (the fill
 * here happens only at creation).  Byte reads go through the range-checked accessor, so
 * no bulk host pointer is formed. */
uint32_t sched_thread_stack_free_size(uint32_t uid) {
    TCB *t = tcb_by_uid(resolve_thread_uid(uid));
    if (!t) return SCE_KERNEL_ERROR_UNKNOWN_THID;
    if ((t->attr & SCHED_THREAD_ATTR_NO_FILLSTACK) || t->stack_size <= SCHED_STACK_FREE_SKIP)
        return 0;
    const uint32_t first = t->stack_base + SCHED_STACK_FREE_SKIP;
    const uint32_t span = t->stack_size - SCHED_STACK_FREE_SKIP;
    uint32_t free_bytes = 0;
    while (free_bytes < span && MEM_R8(first + free_bytes) == SCHED_STACK_FILL_BYTE) free_bytes++;
    return free_bytes;
}

/* The calling thread's user-visible stack: its low end and size, the same range
 * sched_thread_stack_free_size counts in. Returns 0 when no guest thread is current. */
int sched_current_thread_stack_range(uint32_t *base_out, uint32_t *size_out) {
    TCB *t = tcb_by_uid(resolve_thread_uid(0u));
    if (!t || !t->stack_size) return 0;
    if (base_out) *base_out = t->stack_base;
    if (size_out) *size_out = t->stack_size;
    return 1;
}

uint32_t sched_create_thread_ex(uint32_t entry, int priority, uint32_t stack_size,
                                uint32_t attr, const char *name) {
    if (s_ntcb >= MAXTHREADS) {
        /* TCB-slot reclaim: terminated (DORMANT) threads never released their slot,
         * so a long session that repeatedly starts/exits short-lived threads (callback
         * service threads, transient game state workers) exhausted MAXTHREADS=128.
         * Walk the table for a DORMANT slot, recycle its TCB (its fiber was already
         * freed by sched_exit_current / sched_terminate_thread), and reuse it
         * instead of declining the create. */
        int reused = -1;
        for (int i = 0; i < s_ntcb; i++) {
            if (s_tcb[i].deleted && s_tcb[i].state == TH_DORMANT) {
                /* Confirm no thread is still blocked on this uid (would otherwise
                 * strand a WaitThreadEnd waiter forever). Cheap scan because this is
                 * a rare path under pressure. */
                int someone_waits = 0;
                for (int j = 0; j < s_ntcb; j++) {
                    if (j == i) continue;
                    if ((s_tcb[j].state == TH_WAIT_OBJ) && s_tcb[j].wait_obj == s_tcb[i].uid) {
                        someone_waits = 1; break;
                    }
                }
                if (someone_waits) continue;
                reused = i;
                break;
            }
        }
        if (reused < 0) {
            fprintf(stderr, "sched_create_thread: MAXTHREADS(%d) exhausted (entry=0x%08x)\n", MAXTHREADS, entry);
            return 0;
        }
        /* Free the stale coroutine (defensive: a test fixture may have left it attached).
         * We re-seed the whole TCB below, so this is the only side effect that has to survive
         * the memset. */
        sched_destroy_thread_coro(&s_tcb[reused]);
        TCB *t = &s_tcb[reused];
        memset(t, 0, sizeof(*t));
        t->uid = sr_alloc_uid();
        t->state = TH_DORMANT;
        t->priority = priority;
        t->init_priority = priority;
        t->attr = attr;
        memset(t->name, 0, sizeof(t->name));
        if (name) strncpy(t->name, name, sizeof(t->name) - 1u);
        t->entry = entry;
        t->started = 0;
        t->coro = NULL;
        return sched_create_thread_finish(t, entry, priority, stack_size);
    }
    if (getenv("SR_THLOG")) fprintf(stderr, "create thread #%d entry=0x%08x pri=%d stack=%u\n", s_ntcb, entry, priority, stack_size);
    TCB *t = &s_tcb[s_ntcb++];
    memset(t, 0, sizeof(*t));
    t->uid = sr_alloc_uid();
    t->state = TH_DORMANT;
    t->priority = priority;
    t->init_priority = priority;
    t->attr = attr;
    memset(t->name, 0, sizeof(t->name));
    if (name) strncpy(t->name, name, sizeof(t->name) - 1u);
    t->entry = entry;
    t->started = 0;
    t->coro = NULL;
    return sched_create_thread_finish(t, entry, priority, stack_size);
}

uint32_t sched_create_thread(uint32_t entry, int priority, uint32_t stack_size) {
    return sched_create_thread_ex(entry, priority, stack_size, 0u, NULL);
}

void sched_mark_code_pointer_entry(uint32_t uid) {
    TCB *t = tcb_by_uid(uid);
    if (t) t->entry_code_pointer = 1;
}

/* ---- HLE service threads (#1139) --------------------------------------------------------
 * A firmware library that runs a thread of its own, such as sceNetAdhocctl's, which calls the
 * game's handlers, is modelled by a kernel thread whose body is a host function. It is a thread
 * like any other: a TCB with a stack from the arena, a name, a priority, the creator's $gp, a
 * place in the thread listings, and the CPU only when the scheduler picks it. Its body waits in
 * sched_service_wait and calls guest code through hle.c's scoped dispatch on its own CpuState.
 * When the body returns, the thread exits and is deleted. */
uint32_t sched_create_service_thread(const char *name, int priority, uint32_t stack_size,
                                     SrSchedServiceBody body, void *arg) {
    if (!body) return 0x80020192u;                 /* SCE_KERNEL_ERROR_ILLEGAL_ENTRY */
    /* The kernel's checks for a user thread, in h_CreateThread's order (hle_kernel_thread.c):
     * a priority of 8..0x77, then a stack of at least 0x200 bytes. The thread runs user code
     * (the game's handlers), so the user-thread rules apply. */
    if (priority < 8 || priority > 0x77) return SCE_KERNEL_ERROR_ILLEGAL_PRIORITY;
    if (stack_size < 0x200u) return 0x80020194u;  /* SCE_KERNEL_ERROR_ILLEGAL_STACK_SIZE */
    const uint32_t uid = sched_create_thread_ex(0u, priority, stack_size, 0u, name);
    if (!uid) return SCE_KERNEL_ERROR_NO_MEMORY;
    TCB *t = tcb_by_uid(uid);
    t->service_body = body;
    t->service_arg = arg;
    const uint32_t started = sched_start_thread(uid, 0u, 0u);   /* a new thread is DORMANT: 0 */
    return started == 0u ? uid : started;
}

/* On a service thread: wait until guest time reaches deadline_us (SCHED_WAIT_FOREVER: no
 * deadline) or another thread kicks it. The wait is a delay, so the thread lists as delayed. */
void sched_service_wait(uint64_t deadline_us) {
    if (s_cur < 0 || !s_tcb[s_cur].service_body) return;
    TCB *t = &s_tcb[s_cur];
    if (t->service_kicked) {
        t->service_kicked = 0;
        return;
    }
    vtime_refresh();
    if (deadline_us != SCHED_WAIT_FOREVER && s_vtime_us >= deadline_us) return;
    t->service_waiting = 1;
    sched_delay_current(deadline_us == SCHED_WAIT_FOREVER ? SCHED_WAIT_FOREVER
                                                          : deadline_us - s_vtime_us);
    t->service_waiting = 0;
    t->service_kicked = 0;   /* the body re-reads its state after every wait */
}

/* Ends a service thread's wait now, or, when it is not in one (running, ready, or inside a
 * guest call that blocked), makes its next wait return at once. A guest delay inside a handler
 * is never cut short. */
void sched_service_kick(uint32_t uid) {
    TCB *t = tcb_by_uid(uid);
    if (!t || !t->service_body || t->state == TH_DORMANT) return;
    if (t->service_waiting && t->state == TH_WAIT_DELAY) {
        vtime_refresh();
        t->wake = s_vtime_us;   /* due now: the next scheduling decision promotes it */
    } else {
        t->service_kicked = 1;
    }
}

/* Continuation of sched_create_thread: stack/UID seeding + libc/reent registration.
 * Split out from the main function so the MAXTHREADS-reclaim path can share it
 * without a goto-forward-over-init. Returns the new thread's uid. */
/* Take `reservation` bytes for a guest stack where a PSP does: the highest free range of the user
 * partition that holds them, a block the guest freed included. 1 with the low end and its source;
 * 0 when nothing holds it, said once on stderr for each refused range. */
static int sched_carve_stack(const char *who, uint32_t reservation, uint32_t *base_out,
                             int *in_partition_out) {
    uint32_t user_base = 0;
    int in_partition = 0;
    int overlapped = 0;
    uint32_t overlap_base = 0;
    int stack_ok = stack_range_alloc(reservation, &user_base);
    if (stack_ok && s_stack_range_refusal &&
        s_stack_range_refusal(user_base, user_base + reservation)) {
        /* The descending arena reached memory the user partition has handed out: no range
         * above the partition's bump pointer holds the stack. The range never had an owner, so it
         * goes back to the arena without telling the partition (stack_range_return): the hook
         * would hand the partition pieces a live stack in a freed block holds. */
        overlapped = 1;
        overlap_base = user_base;
        stack_range_return(user_base, reservation);
        stack_ok = 0;
    }
    if (!stack_ok && s_partition_hole_alloc && s_partition_hole_alloc(reservation, &user_base)) {
        /* The PSP's rule (stack_range_alloc) is the highest free block that holds the stack,
         * and a block the guest freed below the bump pointer is one. */
        in_partition = 1;
        stack_ok = 1;
    }
    if (!stack_ok && overlapped)
        fprintf(stderr, "%s: stack [0x%08x,0x%08x) would overlap live "
                "user-partition memory and no free partition block holds it -- failing "
                "(maps to SCE_KERNEL_ERROR_NO_MEMORY)\n",
                who, overlap_base, overlap_base + reservation);
    /* The 0xFF fill and the k0/TLS seeding below write through host pointers over the
     * whole reservation, so the span is checked before anything is written. */
    if (stack_ok && !sr_guest_span_writable(user_base, reservation)) {
        fprintf(stderr, "%s: stack [0x%08x,0x%08x) is not writable guest "
                "memory -- failing (maps to SCE_KERNEL_ERROR_NO_MEMORY)\n",
                who, user_base, user_base + reservation);
        /* Nobody owned it yet: a freed partition block goes back to the partition, an arena
         * range to the arena without the release hook. */
        if (in_partition) stack_reservation_release(user_base, reservation, 1);
        else stack_range_return(user_base, reservation);
        stack_ok = 0;
    }
    *base_out = user_base;
    *in_partition_out = in_partition;
    return stack_ok;
}

/* What a new stack holds: evidence at sched_thread_stack_free_size and PSP-THREAD-K0-001. */
static void sched_fill_stack(const TCB *t, uint32_t base, uint32_t size) {
    if (t->attr & SCHED_THREAD_ATTR_NO_FILLSTACK) return;
    memset(SR_HOST(base), SCHED_STACK_FILL_BYTE, size);
    MEM_W32(base, t->uid);
}

/* sceKernelExtendThreadStack's stack (hle_kernel_thread.c has the evidence). The calling thread's
 * stack becomes a new one of `size` bytes, taken, rounded and filled as at creation; its k0 block stays
 * in the first stack. 1 with the function's first $sp: 16 bytes under the top, the o32 argument area.
 * 0 when no free memory holds it; -1 when the thread is already SCHED_STACK_EXTEND_MAX deep. */
int sched_extend_stack(uint32_t size, uint32_t *sp_out) {
    TCB *t = tcb_by_uid(resolve_thread_uid(0u));
    if (!t || t->stack_reservation == 0u || size > UINT32_MAX - 0xffu) return 0;
    if (t->extensions >= SCHED_STACK_EXTEND_MAX) return -1;
    const uint32_t rounded = (size + 0xffu) & ~0xffu;
    uint32_t base = 0;
    int in_partition = 0;
    if (!sched_carve_stack("sceKernelExtendThreadStack", rounded, &base, &in_partition)) return 0;
    t->under[t->extensions++] =
        (SchedStack){ t->stack_base, t->stack_size, t->stack_reservation, t->stack_in_partition };
    t->stack_base = base;
    t->stack_size = t->stack_reservation = rounded;
    t->stack_in_partition = in_partition;
    sched_fill_stack(t, base, rounded);
    *sp_out = base + rounded - 0x10u;
    return 1;
}

/* The function returned: its stack goes back and the one under it is current again. */
void sched_end_stack_extension(void) {
    TCB *t = tcb_by_uid(resolve_thread_uid(0u));
    if (t && t->extensions > 0) sched_pop_stack_extension(t);
}

static uint32_t sched_create_thread_finish(TCB *t, uint32_t entry, int priority, uint32_t stack_size) {
    (void)priority;
    /* Stack fit check FIRST: a create whose stack cannot be carved out of the descending
     * arena (s_stack_top, floor 0x05000000 above VRAM/eDRAM) must FAIL, before any role
     * capture or registration side effect. Real PSP sceKernelCreateThread returns
     * SCE_KERNEL_ERROR_NO_MEMORY when the stack cannot be allocated; silently handing the
     * thread a smaller stack than requested (the old behavior clamped, e.g. 64 KiB
     * requested -> 4 KiB granted) guarantees a later, far-harder-to-diagnose stack
     * overflow into foreign allocations. The 0 return maps to NO_MEMORY in h_CreateThread.
     *
     * Stack ranges are returned only by DeleteThread/ExitDeleteThread after the
     * thread is no longer runnable.  Interleaved live stacks remain untouched;
     * the range allocator coalesces only exact adjacent free extents. */
    uint32_t sz = stack_size ? stack_size : 0x40000;
    if (sz > UINT32_MAX - 0xffu) {
        fprintf(stderr, "sched_create_thread: stack_size=0x%08x overflows alignment\n", sz);
        t->state = TH_DORMANT;
        t->entry = 0;
        t->started = 0;
        t->deleted = 1;   /* a reused slot below the tail: nobody holds its UID, reclaim it */
        if (t == &s_tcb[s_ntcb - 1]) s_ntcb--;
        return 0;
    }
    uint32_t user_sz = (sz + 0xffu) & ~0xffu;
    /* The k0 block takes the top SCHED_K0_BLOCK_SIZE bytes of the stack and the thread's
     * first frame sits below it. Requests under 0x200 bytes are not measured on hardware;
     * they get 0x200 so the initial sp stays inside the thread's own stack. */
    if (user_sz < 0x200u) user_sz = 0x200u;
    uint32_t reservation = user_sz;
    uint32_t user_base = 0;
    int in_partition = 0;
    int stack_ok = sched_carve_stack("sched_create_thread", reservation, &user_base, &in_partition);
    if (!stack_ok) {
        fprintf(stderr, "sched_create_thread: stack_size=0x%08x exceeds available "
                "free guest stack ranges below s_stack_top=0x%08x (entry=0x%08x) -- failing create "
                "(maps to SCE_KERNEL_ERROR_NO_MEMORY)\n",
                sz, s_stack_top, entry);
        t->state = TH_DORMANT;
        t->entry = 0;
        t->started = 0;
        /* No UID was handed out. A reused slot below the tail (the MAXTHREADS reclaim) stays a
         * deleted, reclaimable slot no lookup or id list sees; the tail slot is released. */
        t->deleted = 1;
        if (t == &s_tcb[s_ntcb - 1]) s_ntcb--;   /* tail slot: fully release it */
        return 0;
    }
    /* Capture the role UIDs dynamically. The root is the first thread ever created
     * (sched_run's module_start thread); the worker and launcher are the threads whose
     * entry matches the build's configured worker/launcher binding, and neither role is
     * claimed at all when the build has no title configuration.
     * UID allocation has drifted once already (worker moved from 0x115 to 0x114) and
     * silently broke every hardcoded check in hle.c/recomp.c — recording the actual
     * assigned UIDs here lets those checks use sched_root_uid()/sched_worker_uid()/
     * sched_launcher_uid() instead of literals. */
    if (!s_root_seen) {
        s_root_seen = 1;
        g_root_uid = t->uid;
        if (getenv("SR_THLOG")) fprintf(stderr, "ROOT_UID_CAPTURE: root uid=0x%x\n", t->uid);
    }
    if (sr_title_config_is_worker_entry(entry)) {
        g_worker_uid = t->uid;
        if (getenv("SR_THLOG")) fprintf(stderr, "WORKER_UID_CAPTURE: worker uid=0x%x\n", t->uid);
    } else if (sr_title_config_is_launcher_entry(entry)) {
        g_launcher_uid = t->uid;
        if (getenv("SR_THLOG")) fprintf(stderr, "LAUNCHER_UID_CAPTURE: launcher uid=0x%x\n", t->uid);
    }
    /* A captured role never changes the priority its creator passed. The launcher is not
     * demoted to 50 here (#363), a guard against a launcher that out-prioritizes the worker
     * and never blocks: under strict priority (pick_next) a launcher that blocks, for example
     * in sceKernelSleepThread after starting its worker, lets that worker run on its own. */
    /* Give the thread a stack, the module gp, and its k0 (r26) block. Measured on a PSP-3000
     * (6.61, docs/HARDWARE_ORACLE.md PSP-THREAD-K0-001): k0 points at the top 0x100 bytes of
     * the thread's own stack, for the root thread and for new threads alike, and the reported
     * stack size includes the block. (The entry thread's saved state is overwritten with the
     * driver's seed in sched_run.) sz/user_sz were validated by the fit check above. */
    uint32_t k0 = user_base + user_sz - SCHED_K0_BLOCK_SIZE;
    t->stack_base = user_base;
    t->stack_size = user_sz;
    t->stack_reservation = reservation;
    t->stack_in_partition = in_partition;
    t->extensions = 0;
    t->stack_released = 0;
    /* A new stack is filled with 0xFF unless the creation attribute has NO_FILLSTACK
     * (evidence at sched_thread_stack_free_size). On a filled stack the lowest word holds the
     * thread's UID (PSP-THREAD-K0-001, default attribute; the next word reads 0xFFFFFFFF, the
     * fill). Whether a NO_FILLSTACK stack gets that word is not measured, so it is not written. */
    sched_fill_stack(t, user_base, user_sz);
    /* The kernel writes the whole block for every attribute, also over a reused stack that a
     * previous thread dirtied (PSP-THREAD-K0-001 K0-REUSE-*): zero except the UID, the stack
     * base and two all-ones words. In particular k0+4 starts at 0: a title's libc stores its
     * own per-thread pointer there, and a thread that never stores one reads 0. */
    memset(SR_HOST(k0), 0, SCHED_K0_BLOCK_SIZE);
    MEM_W32(k0 + SCHED_K0_UID, t->uid);
    MEM_W32(k0 + SCHED_K0_STACK_BASE, user_base);
    MEM_W32(k0 + SCHED_K0_ONES_0, 0xffffffffu);
    MEM_W32(k0 + SCHED_K0_ONES_1, 0xffffffffu);
    t->resources_released = 0;
    t->k0_init = k0;
    t->sp_init = (k0 - 0x10) & ~0xFu;              /* sp grows down below the k0 block (not measured) */
    t->saved.r[26] = t->k0_init;
    t->saved.r[29] = t->sp_init;
    t->saved.r[28] = s_cpu && s_cpu->r[28] ? s_cpu->r[28] : s_gp;
    t->gp_init = t->saved.r[28];
    t->saved.pc = entry;                         /* the thread's first pc is its entry */
    sr_thread_ctrl_init(&t->saved);

    if (getenv("SR_THLOG"))
        fprintf(stderr, "DEBUG: sched_create_thread uid=0x%x entry=0x%x k0=0x%x stack=[0x%x,0x%x)\n",
                t->uid, entry, k0, user_base, user_base + user_sz);

    return t->uid;
}

uint32_t sched_start_thread(uint32_t uid, uint32_t arglen, uint32_t argp) {
    if (uid == 0) return SCE_KERNEL_ERROR_ILLEGAL_THID;
    uid = resolve_thread_uid(uid);
    TCB *t = tcb_by_uid(uid);
    if (!t) return SCE_KERNEL_ERROR_UNKNOWN_THID;
    if (t->state != TH_DORMANT)
        return SCE_KERNEL_ERROR_NOT_DORMANT;
    if (getenv("SR_THLOG")) fprintf(stderr, "start thread uid=0x%x entry=0x%08x pri=%d arglen=%u%s\n",
                                    t->uid, t->entry, t->priority, arglen, t->started ? " (restart)" : "");
    /* PSP semantics: starting a DORMANT thread that ran before restarts it from its entry.
     * The old fiber is parked wherever the thread last gave up the CPU -- for a thread that
     * exited via sceKernelExitThread that is deep inside the exit syscall, so resuming it
     * would fall through past the exit into garbage (this stranded the BGM streamer thread
     * and with it the mission scene-switch fade). Throw the old fiber away and re-seed the
     * register file so the scheduler re-enters the body fresh. */
    if (t->started && t->state == TH_DORMANT) {
        sched_destroy_thread_coro(t);
        /* A thread that ended inside sceKernelExtendThreadStack starts again on its own stack. */
        while (t->extensions > 0) sched_pop_stack_extension(t);
        t->started = 0;
        t->wakeups = 0; t->sleeping = 0; t->wait_obj = 0; t->wake = 0; t->guest_delay = 0;
        t->park_wait = t->park_next = SR_PARK_NONE;
        /* The re-seeded pc is the entry, where the thread really resumes: the "switched out
         * inside a call" mark from its last run must not hide it from unload safety (#286). */
        t->pc_stale = 0;
        t->yield_switched = 0;
        /* The fresh entry is inside no call: the HLE depth, runtime phase and execution tier
         * saved at the last switch-out (an exit from inside sr_hle_call keeps a depth of 1)
         * go back to their creation values, or sched_run would load them for the new body. */
        t->hle_depth = 0;
        t->callback_depth = 0;   /* a thread that ended inside a callback never left it */
        t->rt_phase = SR_RT_PHASE_OTHER;
        t->exec_tier = SR_EXEC_TIER_NONE;
        memset(&t->saved, 0, sizeof(t->saved));
        t->saved.r[26] = t->k0_init;
        t->saved.r[29] = t->sp_init;
        t->saved.r[28] = t->gp_init;
        sr_thread_ctrl_init(&t->saved);
        t->saved.pc = t->entry;
    }
    /* sceKernelStartThread copies the caller-supplied argument block onto the new
     * thread's stack.  Passing argp through verbatim leaves a worker pointing at
     * the creator's live stack; by the time the worker is scheduled that stack
     * may contain unrelated return addresses or locals.  HST's character-loader
     * exposed exactly that lifetime bug: its four-byte resource-manager argument
     * had become a text/code address before the loader thread dereferenced it.
     *
     * The copy sits directly under the k0 block, where a PSP puts it (start.expected:
     * argv = stack + size - 0x100 - round16(len)), and the entry's sp is 0x40 below the copy
     * (docs/HARDWARE_ORACLE.md PSP-NULLCODE-001: argv 0x0b7eecf0, sp 0x0b7eecb0 for a four-byte
     * block; the 0x40 is measured only at that one length), so an ordinary downward-growing
     * prologue cannot overwrite the argument. Without an argument the sp is the thread's initial
     * sp, 0x10 under k0 (unmeasured). Sixteen-byte rounding preserves the PSP ABI stack alignment. */
    t->arglen = arglen;
    t->argp = 0;
    t->exit_status = (int32_t)0x800201a4u; /* SCE_KERNEL_ERROR_NOT_DORMANT */
    t->saved.r[29] = t->sp_init;
    if (arglen != 0u) {
        uint32_t rounded = (arglen + 15u) & ~15u;
        uint32_t stack_base = t->stack_base;
        /* The block sits directly under the k0 block: argv = stack + size - 0x100 - round16(len)
         * (the "Argument length" cells: stack+0x6f0 for 1..8 bytes on a 0x800 stack, +0x6b0 for 80,
         * +0x100 for 0x600). */
        uint32_t dst = t->k0_init - rounded;
        int size_ok = rounded >= arglen && rounded <= t->sp_init;
        int src_ok = size_ok && sr_inrange_n(argp, arglen);
        int dst_ok = size_ok && dst >= stack_base && sr_inrange_n(dst, rounded);
        /* sr_guest_memmove copies the bytes scalar loads at argp return, through a swizzled
         * VRAM view as well, after a pending GE write to VRAM lands, and handles the uncommon
         * case where a restarted thread passes an argument block already on its own stack. */
        if (argp != 0u && src_ok && dst_ok && sr_guest_memmove(dst, argp, arglen)) {
            if (rounded > arglen)
                memset(SR_HOST(dst + arglen), 0, rounded - arglen);
            t->argp = dst;
            /* sp = argv - 0x40 (PSP-NULLCODE-001); a block that fills the stack to its base keeps sp = argv. */
            t->saved.r[29] = dst - 0x40u >= stack_base ? dst - 0x40u : dst;
            if (getenv("SR_THLOG") || getenv("SR_ARGLOG"))
                fprintf(stderr,
                        "THREAD_ARG_COPY: uid=0x%x len=%u src=0x%08x dst=0x%08x sp=0x%08x\n",
                        t->uid, arglen, argp, dst, t->saved.r[29]);
        } else if (argp == 0u) {
            /* A NULL block with a length starts the thread with no argument (start.expected "With NULL ptr"). */
            t->arglen = 0;
        } else {
            fprintf(stderr,
                    "sched_start_thread: invalid argument block uid=0x%x len=%u "
                    "src=0x%08x stack=[0x%08x,0x%08x)\n",
                    t->uid, arglen, argp, stack_base, t->sp_init);
            t->arglen = 0;
        }
    }
    t->resources_released = 0;
    t->join_waiting = 0;
    t->join_result_valid = 0;
    t->join_target = 0;
    t->join_result = 0;
    t->suspended = 0;
    t->import_active = 0;
    t->import_nid = 0;
    t->has_block_nid = 0;
    t->block_nid = 0;
    t->block_start_valid = 0;
    t->block_start_us = 0;
    sched_ready_at_back(t);
    return 0;
}

/* ---- device transfer channel (#303) -------------------------------------------------
 * sceDmacMemcpy and sceDmacTryMemcpy share one DMA channel. Measured on a PSP-3000 /
 * 6.6.1 (tools/psp_oracle/manifest.json PSP-DMAC-001 and PSP-DMAC-002):
 *
 *   - the caller of a channel transfer stays blocked for the transfer's duration, which
 *     the device HLE computes from the measured timing table and passes to begin;
 *   - while it is pending another thread's Try is refused (the HLE returns BUSY) and its
 *     blocking call waits;
 *   - callers waiting for the channel are served in arrival order, not by priority (two
 *     queued callers, 16/16 in both priority orders);
 *   - the window ends after its duration in guest time, not at a scheduling decision: a
 *     weaker thread polling Try saw the channel busy until the first call returned.
 *
 * Model: one window at a time. begin opens it for the current thread with a guest-time
 * deadline. At the deadline (checked at every scheduling decision, and a wake source
 * while it is open) the owner is woken and the channel passes to the oldest queued
 * waiter that is still alive, which holds it RESERVED until it begins its own transfer;
 * a reservation also counts as pending, so a Try in that gap is refused too. The
 * scheduler owns who and until when; the device HLE owns the transfer itself. */
static uint32_t s_xfer_obj;          /* the channel's wait object; 0 = idle */
static uint32_t s_xfer_owner_uid;    /* the thread that holds the channel; 0 = queue only */
static int      s_xfer_reserved;     /* handed to owner, which has not begun its transfer */
static uint64_t s_xfer_deadline;     /* guest us at which an open window ends */
static uint32_t s_xfer_queue[MAXTHREADS];   /* waiting threads, oldest first */
static int      s_xfer_queued;

static void sched_transfer_reset(void) {
    s_xfer_obj = 0u;
    s_xfer_owner_uid = 0u;
    s_xfer_reserved = 0;
    s_xfer_deadline = SCHED_WAIT_FOREVER;
    s_xfer_queued = 0;
}

static int sched_transfer_thread_live(uint32_t uid) {
    TCB *t = tcb_by_uid(uid);
    return t && t->state != TH_DORMANT;
}

int sched_transfer_begin(uint32_t obj, uint32_t duration_us) {
    if (obj == 0u || s_cur < 0) return 0;
    const uint32_t self = s_tcb[s_cur].uid;
    const int mine = s_xfer_obj == obj && s_xfer_reserved && s_xfer_owner_uid == self;
    if (!mine && (s_xfer_obj != 0u || s_xfer_queued != 0)) return 0;
    vtime_refresh();
    s_xfer_obj = obj;
    s_xfer_owner_uid = self;
    s_xfer_reserved = 0;
    s_xfer_deadline = scheduler_deadline_after(duration_us);
    return 1;
}

int sched_transfer_pending(uint32_t obj, uint32_t *owner_uid) {
    if (obj == 0u || s_xfer_obj != obj) return 0;
    if (owner_uid) *owner_uid = s_xfer_owner_uid;
    return 1;
}

int sched_transfer_granted(uint32_t obj) {
    return obj != 0u && s_xfer_obj == obj && s_xfer_reserved && s_cur >= 0 &&
           s_xfer_owner_uid == s_tcb[s_cur].uid;
}

int sched_transfer_enqueue(uint32_t obj) {
    if (obj == 0u || s_cur < 0 || (s_xfer_obj != 0u && s_xfer_obj != obj)) return 0;
    const uint32_t self = s_tcb[s_cur].uid;
    for (int i = 0; i < s_xfer_queued; i++)
        if (s_xfer_queue[i] == self) return 1;
    if (s_xfer_queued >= MAXTHREADS) return 0;
    if (s_xfer_obj == 0u) {          /* nothing holds the channel: hand it over at once */
        s_xfer_obj = obj;
        s_xfer_owner_uid = self;
        s_xfer_reserved = 1;
        s_xfer_deadline = SCHED_WAIT_FOREVER;
        return 1;
    }
    s_xfer_queue[s_xfer_queued++] = self;
    return 1;
}

/* The guest-us deadline of the open window, a wake source while one is open. */
static uint64_t sched_transfer_wake_deadline(void) {
    return (s_xfer_obj != 0u && !s_xfer_reserved) ? s_xfer_deadline : SCHED_WAIT_FOREVER;
}

/* Hand the channel to the oldest queued waiter still alive, or release it. */
static void sched_transfer_hand_off(void) {
    const uint32_t obj = s_xfer_obj;
    while (s_xfer_queued > 0) {
        const uint32_t next = s_xfer_queue[0];
        memmove(&s_xfer_queue[0], &s_xfer_queue[1],
                (size_t)(s_xfer_queued - 1) * sizeof(s_xfer_queue[0]));
        s_xfer_queued--;
        if (!sched_transfer_thread_live(next)) continue;
        s_xfer_owner_uid = next;
        s_xfer_reserved = 1;
        s_xfer_deadline = SCHED_WAIT_FOREVER;
        (void)sched_wake_one_object_waiter(obj, next);
        return;
    }
    sched_transfer_reset();
}

/* A thread that exits, is terminated or is deleted gives up its place in the channel: it leaves
 * the queue, and a reservation it holds passes on. A restart reuses the UID, so a stale entry would
 * otherwise hand the channel to a thread that no longer waits for it, and the reservation would
 * never end. A window it opened runs to its deadline (sched_transfer_window_step). */
static void sched_transfer_forget(uint32_t uid) {
    int kept = 0;
    for (int i = 0; i < s_xfer_queued; i++)
        if (s_xfer_queue[i] != uid) s_xfer_queue[kept++] = s_xfer_queue[i];
    s_xfer_queued = kept;
    if (s_xfer_obj != 0u && s_xfer_reserved && s_xfer_owner_uid == uid) sched_transfer_hand_off();
}

/* Part of every scheduling decision, like an expired deadline: an open window whose
 * deadline has passed ends (its owner is woken) and the channel passes on; a reservation
 * whose holder is gone passes on too. Restores who is runnable; decides nothing about who
 * runs. */
static void sched_transfer_window_step(void) {
    if (s_xfer_obj == 0u) return;
    if (s_xfer_reserved) {
        if (!sched_transfer_thread_live(s_xfer_owner_uid)) sched_transfer_hand_off();
        return;
    }
    if (s_vtime_us < s_xfer_deadline) return;
    (void)sched_wake_one_object_waiter(s_xfer_obj, s_xfer_owner_uid);
    sched_transfer_hand_off();
}

/* A timed wait whose deadline has passed -- an elapsed sceKernelDelayThread, or a timed
 * sema/event wait that timed out -- describes a thread the kernel owes the CPU to, not a
 * blocked one. Promoting it is therefore part of EVERY scheduling decision, not a private
 * step of thread selection: sched_preempt() has to see it too, or an expired thread with a
 * numerically stronger priority sits behind a running weaker one until that thread happens
 * to yield or block (#70 slice C). Idempotent, and deliberately state-only: it decides
 * nothing about who runs next, it only restores the truth about who is runnable.
 *
 * Several waits can have expired since the last look. Each ends at its own deadline, so they
 * are taken in that order: when the first one's end lets a thread queued behind it have the
 * object (s_wait_expired_hook), that thread is served even if its own deadline has passed too. */
static void sched_promote_expired_waits(void) {
    for (;;) {
        int next = -1;
        for (int i = 0; i < s_ntcb; i++) {
            if (i == s_hold_expiry) continue;   /* until the next pick (sched_delay_current_dispatching) */
            if ((s_tcb[i].state == TH_WAIT_DELAY || s_tcb[i].state == TH_WAIT_OBJ) &&
                /* An infinite wait has no deadline and can only be released by a
                 * signal. Without this guard a virtual clock that reached the
                 * sentinel would "expire" every untimed wait at once -- a thread
                 * parked in a display wait could resume having been delivered no
                 * VBLANK at all. The clock must never satisfy a wait nothing
                 * signalled. */
                s_tcb[i].wake != SCHED_WAIT_FOREVER &&
                s_vtime_us >= s_tcb[i].wake &&
                (next < 0 || s_tcb[i].wake < s_tcb[next].wake ||
                 (s_tcb[i].wake == s_tcb[next].wake && s_tcb[i].wait_order < s_tcb[next].wait_order)))
                next = i;
        }
        if (next < 0) return;
        TCB *t = &s_tcb[next];
        const uint32_t object = t->state == TH_WAIT_OBJ ? t->wait_obj : 0u;
        sched_wait_record_wake(t, 0, 0u);
        t->wake_cause = SCHED_WAKE_TIMEOUT;
        sched_ready_at_back(t);   /* delay expired, or a timed wait timed out */
        SR_FLIGHT_RECORD_CLASS(SR_FLIGHT_CLASS_SCHED, SR_FLIGHT_KIND_SCHED_WAKE, t->uid, t->uid, t->wait_obj, 1u);
#ifdef SR_SCHED_LIVENESS_TEST
        sched_liveness_record_wake(t->wait_obj, 1u);
#endif
        if (object && s_wait_expired_hook) s_wait_expired_hook(object);
    }
}

/* No thread is ready: wait on the host for the next thing that can make one ready. If a timed
 * wait expires before the next vblank is due, sleep precisely to it (sub-frame delays keep
 * their real duration); otherwise advance the display source timeline and service its eligible
 * pending interrupt. Vblank delivery can't starve: the source is latched whenever due.
 *
 * A thread's deadline can pass between the pick that found nobody ready and the clock sample
 * here. That thread is owed the CPU now, so there is no host wait at all: the caller's next
 * pick promotes it. Sending it to the vblank branch instead held it until the next vblank,
 * up to a whole period late (#1296: the audio thread's release from a blocking output, its
 * host queue running dry meanwhile). Only a non-suspended thread counts, since the pick
 * then always runs it. A due timer also returns immediately for service. */
static void sched_idle_wait(void) {
    if (s_auto_load_running) (void)sched_auto_load_manual_requested();
    /* A virtual idle pass executes no guest slice. Charging one here can
     * cross both an edge and a deadline before the first pick (#6101). */
    s_dispatches_since_time = 0;   /* end the uninterrupted run of dispatches */
    vtime_refresh();
    if (s_interrupts_enabled && s_pending_vblanks) return;
    uint64_t soonest = SCHED_WAIT_FOREVER;
    int any_waiting = 0;
    for (int i = 0; i < s_ntcb; i++) {
        const TCB *t = &s_tcb[i];
        if (t->state == TH_READY && t->suspended) any_waiting = 1;
        if (t->state != TH_WAIT_DELAY && t->state != TH_WAIT_OBJ) continue;
        any_waiting = 1;
        if (t->suspended && t->wake <= s_vtime_us) continue;
        if (t->wake < soonest) soonest = t->wake;
    }
    if (!any_waiting) return;
    const uint64_t source = sched_timed_source_soonest();
    if (source < soonest) soonest = source;
    if (soonest != SCHED_WAIT_FOREVER && soonest <= s_vtime_us) return;
    /* At equality latch the edge. sched_run services it before picking
     * threads, then re-reads deadlines a handler may have changed. */
    if (soonest < s_vbl_next_us) {
        if (s_pace_on) sleep_until_us(soonest);
        else s_vtime_us = soonest;
    } else {
        vblank_pace();
        scheduler_latch_due_events();
    }
}

/* The next ready thread to run at `priority`, or at the best priority when it is negative; -1
 * when there is none. A suspended thread is not in the queue. Equal places (never given out by
 * the two functions above) go by slot. */
static int sched_ready_head(int priority) {
    int head = -1;
    for (int i = 0; i < s_ntcb; i++) {
        const TCB *t = &s_tcb[i];
        if (t->state != TH_READY || t->suspended || (priority >= 0 && t->priority != priority)) continue;
        if (head < 0 || t->priority < s_tcb[head].priority ||
            (t->priority == s_tcb[head].priority && t->ready_place < s_tcb[head].ready_place))
            head = i;
    }
    return head;
}

/* Pick the highest-priority runnable thread (lowest PSP priority number). Wakes delayed
 * threads whose deadline has passed.
 *
 * PSP scheduling is STRICT priority: a READY thread never runs while a READY thread with a
 * numerically lower priority exists. There is no aging/anti-starvation on hardware -- a
 * busy higher-priority thread legitimately starves lower-priority threads. (An earlier
 * "anti-starvation" rotation here forced the first OTHER ready thread -- of any priority --
 * every third decision, which let a priority-50 launcher preempt the priority-3x
 * worker; that violated the model and is gone. Do not reintroduce it: if a route livelocks
 * on a busy-wait that hardware would satisfy, fix the subsystem that fails to produce the
 * awaited state.)
 *
 * A timed wait whose deadline has passed is a RUNNABLE thread, so promoting it is part
 * of every scheduling decision -- not just this one. See sched_promote_expired_waits().
 *
 * Equal-priority threads go by their place in the ready queue (sched_ready_head).  Selection
 * depends only on TCB states -- identical state yields an identical decision, and asking again
 * gives the same answer.  Returns an index or -1 if nothing is runnable. */
static int pick_next(void) {
    sched_promote_expired_waits();
    /* A held delay (sched_delay_current_dispatching) sits out exactly this decision's promotion.
     * When nobody else is ready this returns -1, the idle path finds the held deadline already
     * due, and the next pick promotes it: a lone thread resumes one decision later. */
    s_hold_expiry = -1;
    sched_transfer_window_step();
    const int head = sched_ready_head(-1);
    SCHED_LIVENESS_NOTE(SR_SCHED_LIVENESS_PICK, head, 0u);
    SR_FLIGHT_RECORD_CLASS(SR_FLIGHT_CLASS_SCHED, SR_FLIGHT_KIND_SCHED_PICK,
                            s_cur >= 0 && s_cur < s_ntcb ? s_tcb[s_cur].uid : 0u,
                            head >= 0 ? s_tcb[head].uid : 0u, 0u, 0u);
    return head;
}

static SrPerfSchedState sched_perf_state(void) {
    if (s_cur < 0 || s_cur >= s_ntcb) return SR_PERF_SCHED_IDLE;
    if (s_tcb[s_cur].state == TH_READY) return SR_PERF_SCHED_RUNNABLE;
    if (s_tcb[s_cur].state == TH_WAIT_DELAY || s_tcb[s_cur].state == TH_WAIT_OBJ)
        return SR_PERF_SCHED_BLOCKED;
    if (s_tcb[s_cur].state == TH_DORMANT) return SR_PERF_SCHED_IDLE;
    return SR_PERF_SCHED_RUNNING;
}

static uint32_t sched_perf_uid(void) {
    return s_cur >= 0 && s_cur < s_ntcb ? s_tcb[s_cur].uid : 0u;
}

/* Switch thread t in: load its saved registers into the live CpuState. This is the only
 * place sched_run() resumes a guest thread, so it is where a context switch takes effect.
 *
 * A context switch ends the incoming thread's ll..sc window: on the PSP a thread is only
 * ever switched through an exception (a syscall that blocks or yields, or an interrupt
 * that preempts), and the exception return clears LLbit (MIPS32 ERET). Clearing here --
 * rather than when the outgoing thread is saved -- covers every path that parks a thread
 * (sr_yield, a blocking HLE wait, preemption) without each having to remember it. */
static void sched_load_thread_context(TCB *t) {
    memcpy(s_cpu, &t->saved, sizeof(CpuState));
    /* FRONTIER: r26/k0 is the PSP per-thread kernel-context pointer; libc's _getmodreent
     * reads it via the recompiled f_0000fe3c. The codegen treats r26 as caller-saved
     * scratch, so it may end as 0xDEADBEEF or 0 in the saved state. Real PSP thread
     * bodies don't use r26 as scratch -- it's preserved per-thread. Restore it on every
     * resume so the libc main-thread check never sees r26=0. */
    if (t->k0_init) {
        s_cpu->r[26] = t->k0_init;
        t->saved.r[26] = t->k0_init;
    }
    sr_cpu_link_clear(s_cpu);
}

/* Save the running thread's registers, return to the scheduler, which selects and resumes the
 * next thread. Called from a thread fiber. */
static void switch_to_scheduler(void) {
    if (!s_pause_switch_from_yield) sched_pause_script_dispatch_pending();
#ifdef SR_SCHED_LIVENESS_TEST
    if (s_cur >= 0 && s_cur < s_ntcb)
        SCHED_LIVENESS_OWNER(s_tcb[s_cur].uid);
#endif
    if (!s_sched_coro || sr_coro_current() == s_sched_coro) return;
    /* The COSIM guest lane cannot block: every import it reaches, through its stub or the
     * late-import bridge, is refused before a handler could wait, and sr_yield does not
     * switch while it is held. Any other switch is a stop (#2201). */
    if (sr_guest_lane_hold.held)
        sched_guest_lane_fatal("a fiber switch", s_cur >= 0 ? s_tcb[s_cur].uid : 0u);
    if (sr_perf_enabled) sr_perf_sched_state(sched_perf_state(), sched_perf_uid());
    sr_coro_switch(s_sched_coro);
}

/* ---- preemption timer (#1296) --------------------------------------------------------
 * The PSP's thread scheduler is preemptive: when the delay or timed wait of a thread
 * stronger than the running one runs out, the timer interrupt hands it the CPU at once,
 * whatever the running thread is doing. Here a guest thread gives up the CPU only at its
 * SR_YIELD points, and a yield point enters sr_yield only once every TIMESLICE of them,
 * so a weaker thread busy in compiled code kept a stronger due thread waiting for that
 * whole stretch: Hot Shots Tennis's priority-16 sound thread waited tens of milliseconds
 * behind its priority-40 game thread, and the sound queue ran dry.
 *
 * The timer stands in for that interrupt. While a guest thread runs, the scheduler
 * publishes the earliest deadline among the waiting threads stronger than it. A host
 * thread sleeps until that moment and then ends the running slice, so the next SR_YIELD
 * enters sr_yield, which promotes the expired wait and switches under the unchanged
 * strict-priority rule. Equal and weaker waiters are left out: on the PSP their expiry
 * does not take the CPU from the running thread either. Only paced runs have the timer
 * (turbo time does not follow the host clock), and only the driver starts it, so the
 * deterministic selftests see the same yields as before. */
enum { SCHED_PREEMPT_TIMER_OFF = 0, SCHED_PREEMPT_TIMER_THREAD, SCHED_PREEMPT_TIMER_MANUAL };
static int s_preempt_timer_mode;
#if NK_HOST_THREADS   /* THREAD mode */
static NkHostMutex *s_preempt_timer_mutex;
static NkHostCondition *s_preempt_timer_cond;
/* The deadline the timer thread is asleep for, under the mutex: UINT64_MAX while it waits for one,
 * 0 while it is awake, when it reads the published deadline again before it sleeps. */
static uint64_t s_preempt_timer_asleep_for_ns;
static NkHostThread *s_preempt_timer_thread;
static int s_preempt_timer_quit;   /* under the mutex: the thread returns at its next look */
#endif
static uint64_t s_preempt_timer_at_ns = UINT64_MAX;   /* host ns; under the mutex in THREAD mode */
static uint64_t s_preempt_timer_published = UINT64_MAX;   /* the guest thread's last published value */
/* The running slice ended (sched_preempt_timer_spend): whatever the timer still holds belongs
 * to that slice, so the next publish writes even a value equal to the published copy. Without
 * this a slice that ended by its count, followed by a switch into a thread with no stronger
 * waiter, left the old deadline armed: both values read "none", and the timer ended the new
 * thread's slices at the old thread's deadline. */
static int s_preempt_timer_spent;

/* The earliest wake deadline (guest us) of a waiting thread stronger than the running one. */
static uint64_t sched_preempt_timer_target_us(void) {
    if (s_cur < 0 || s_cur >= s_ntcb) return SCHED_WAIT_FOREVER;
    const int priority = s_tcb[s_cur].priority;
    uint64_t at = SCHED_WAIT_FOREVER;
    for (int i = 0; i < s_ntcb; i++) {
        const TCB *t = &s_tcb[i];
        if (i == s_cur || t->suspended || t->priority >= priority) continue;
        if ((t->state == TH_WAIT_DELAY || t->state == TH_WAIT_OBJ) && t->wake < at) at = t->wake;
    }
    return at;
}

/* End the running slice when the published deadline has come: the interrupt edge. The timer
 * thread calls it, and so does the scheduler selftest's MANUAL mode, which builds with SDL3. */
#if NK_HOST_THREADS
static void sched_preempt_timer_check(uint64_t now_ns) {
    if (s_preempt_timer_at_ns == UINT64_MAX || now_ns < s_preempt_timer_at_ns) return;
    s_preempt_timer_at_ns = UINT64_MAX;
    atomic_store_explicit(&sr_timeslice, 1, memory_order_relaxed);
    atomic_store_explicit(&sr_preempt_due, 1, memory_order_relaxed);
}
#endif

/* A guest-time deadline as the host time the timer thread compares with its own clock.
 * Guest time is the paced clock (pace_ns), which runs ahead of the host clock by every
 * fast-forward span so far and faster than it while fast forward is on, so the deadline is
 * the paced time left until it, converted at the current speed, from now: the conversion
 * sched_vblank_deadline_ns uses. UINT64_MAX: no deadline. */
static uint64_t sched_preempt_timer_host_ns(uint64_t at_us) {
    if (at_us == SCHED_WAIT_FOREVER || at_us > (UINT64_MAX - s_clock_epoch_ns) / 1000u)
        return UINT64_MAX;
    const uint64_t paced = s_clock_epoch_ns + at_us * 1000u;
    const uint64_t host = host_now_ns();
    const uint64_t pace_now = pace_ns_at(host);
    const uint64_t left = paced > pace_now ? pace_to_host_ns(paced - pace_now) : 0u;
    return left >= UINT64_MAX - host ? UINT64_MAX : host + left;
}

/* Publish the deadline for the thread that is running now. Called on the guest's host
 * thread wherever the running thread or its stronger waiters can have changed: a switch
 * into a thread, a yield that kept it, a change of its priority. `force` publishes even an
 * unchanged value, for a clock change that moved the host time of the same deadline. */
static void sched_preempt_timer_publish(int force) {
    if (s_preempt_timer_mode == SCHED_PREEMPT_TIMER_OFF) return;
    const uint64_t at_ns = sched_preempt_timer_host_ns(sched_preempt_timer_target_us());
    if (!force && !s_preempt_timer_spent && at_ns == s_preempt_timer_published) return;
    s_preempt_timer_spent = 0;
    s_preempt_timer_published = at_ns;
    if (s_preempt_timer_mode == SCHED_PREEMPT_TIMER_MANUAL) {
        s_preempt_timer_at_ns = at_ns;
        return;
    }
#if NK_HOST_THREADS
    nk_lock(s_preempt_timer_mutex);
    s_preempt_timer_at_ns = at_ns;
    /* Only a deadline before the one the timer thread is asleep for needs a wake: it finds a later
     * one when its current wait ends, and goes back to sleep without ending a slice. The last
     * published value does not say that. Each switch into a thread with no stronger waiter, and each
     * slice that ends, takes it to "none", so the next switch published the same deadline again as
     * an earlier one and woke the timer thread for nothing (#4665). */
    if (at_ns < s_preempt_timer_asleep_for_ns) nk_signal(s_preempt_timer_cond);
    nk_unlock(s_preempt_timer_mutex);
#endif
}

static void sched_preempt_timer_arm(void) { sched_preempt_timer_publish(0); }

/* The running slice ended, by its count or by the timer: the next arm publishes afresh. */
static void sched_preempt_timer_spend(void) {
    s_preempt_timer_published = UINT64_MAX;
    s_preempt_timer_spent = 1;
}

/* A fast-forward speed change: the same guest deadline now falls at another host time. */
static void sched_preempt_timer_rearm(void) { sched_preempt_timer_publish(1); }

/* ---- MMCSS: the "Games" task for the scheduler's thread (#4275) ----------------------------
 * On Windows the paced scheduler's thread also registers with the Multimedia Class Scheduler
 * Service under the task "Games" (AvSetMmThreadCharacteristicsW, avrt.dll), the standard way for a
 * game's main thread to keep its timing on a busy PC. MMCSS raises the thread while its window is
 * in the foreground and lowers it when the thread has used its share of the CPU (the
 * SystemResponsiveness reserve), so other programs keep running. Nothing persistent changes, the
 * process's priority class is left alone and no privilege is needed; a refusal is logged once
 * and the thread keeps the priority sched_host_thread_raise gave it. A pause leaves the task and
 * the resume joins it again, unless the run is stopping; the end of the run leaves it on the same
 * thread (sched_host_thread_end). When the system refuses to take the thread out, the handle is
 * kept: the thread is still in the task, so nothing joins it a second time and the next leave
 * tries again. A thread that was in the task and is refused later asks again five seconds after,
 * while it needs no more than three quarters of a core. One refused at the start doesn't ask again.
 * SR_MMCSS=0 turns it off (unset, empty or 1: on; any other value is logged once and leaves it
 * off). Linux is unchanged.
 *
 * The lowering costs a heavy game more than the task gives it. With a load on every core, frames of
 * 6 and 13 ms of work kept their length in the task, and frames of 15.5 ms took 19 ms instead of 15.
 * So the thread's own CPU time is read twice a second: a thread that used more than three quarters
 * of a core leaves the task, and it joins again no sooner than five seconds later, once it needs
 * less than two thirds. CPU time, not elapsed time: a thread that waits for its core is not busy.
 * A half second counts only between two readings with no pause and no missing time in it.
 *
 * The selftests replace SCHED_MMCSS_SET, SCHED_MMCSS_REVERT and SCHED_MMCSS_CPU_NS before they
 * include this file. */
#if NK_HOST_THREADS && !defined(NK_SCHED_HOST_HEADER) && (defined(_WIN32) || defined(SR_SCHED_MMCSS_TEST))
#ifndef SCHED_MMCSS_SET
typedef void *(__stdcall *SchedAvSetFn)(const wchar_t *task, unsigned long *index);
typedef int (__stdcall *SchedAvRevertFn)(void *handle);
typedef unsigned long (__stdcall *SchedLastErrorFn)(void);
typedef int (__stdcall *SchedThreadTimesFn)(void *thread, uint64_t *made, uint64_t *ended,
                                            uint64_t *kernel, uint64_t *user);
static SchedAvSetFn s_av_set;
static SchedAvRevertFn s_av_revert;
static SchedLastErrorFn s_last_error;
static SchedThreadTimesFn s_thread_times;

static int sched_mmcss_load(void) {
    static int loaded = -1;
    if (loaded >= 0) return loaded;
    SDL_SharedObject *avrt = SDL_LoadObject("avrt.dll");
    SDL_SharedObject *kernel = SDL_LoadObject("kernel32.dll");
    if (avrt) {
        s_av_set = (SchedAvSetFn)SDL_LoadFunction(avrt, "AvSetMmThreadCharacteristicsW");
        s_av_revert = (SchedAvRevertFn)SDL_LoadFunction(avrt, "AvRevertMmThreadCharacteristics");
    }
    if (kernel) {
        s_last_error = (SchedLastErrorFn)SDL_LoadFunction(kernel, "GetLastError");
        s_thread_times = (SchedThreadTimesFn)SDL_LoadFunction(kernel, "GetThreadTimes");
    }
    loaded = s_av_set && s_av_revert;
    return loaded;
}

/* The task handle, or NULL with the system's error code (0 when avrt.dll is missing). */
static void *sched_mmcss_system_set(unsigned long *error) {
    *error = 0;
    if (!sched_mmcss_load()) return NULL;
    unsigned long index = 0;   /* 0 on the first call, as the API asks */
    void *handle = s_av_set(L"Games", &index);
    if (!handle && s_last_error) *error = s_last_error();
    return handle;
}

/* 1 when the thread left the task; 0 with the system's error code when it did not. */
static int sched_mmcss_system_revert(void *handle, unsigned long *error) {
    *error = 0;
    if (s_av_revert(handle)) return 1;
    if (s_last_error) *error = s_last_error();
    return 0;
}

/* The CPU time this thread has used; 0 when the system does not say. */
static uint64_t sched_mmcss_system_cpu_ns(void) {
    uint64_t made, ended, kernel = 0, user = 0;   /* FILETIMEs: 100 ns units, in steps of a tick */
    if (!s_thread_times || !s_thread_times((void *)(intptr_t)-2, &made, &ended, &kernel, &user))
        return 0;   /* -2 is GetCurrentThread() */
    return (kernel + user) * 100u;
}
#define SCHED_MMCSS_SET sched_mmcss_system_set
#define SCHED_MMCSS_REVERT sched_mmcss_system_revert
#define SCHED_MMCSS_CPU_NS sched_mmcss_system_cpu_ns
#endif

#define SCHED_MMCSS_LOOK_NS 500000000u
#define SCHED_MMCSS_LOOKS_OUT 10
static void *s_mmcss_handle;
static int s_mmcss_wanted = -1;   /* -1 until the scheduler's thread first asks */
static int s_mmcss_was_in;        /* it has been in the task in this run */
static int s_mmcss_out;           /* out for its load or a later refusal; the looks left before it may join */
static int s_mmcss_heavy;         /* out for its load: back only under two thirds of a core */
static uint64_t s_mmcss_look_ns, s_mmcss_look_cpu_ns;   /* the last look; no CPU time: nothing to compare with */

static void sched_mmcss_join(void) {
    if (s_mmcss_wanted < 0) {
        const char *v = getenv("SR_MMCSS");
        s_mmcss_wanted = !v || !v[0] || strcmp(v, "1") == 0;
        if (v && strcmp(v, "0") != 0 && !s_mmcss_wanted)
            fprintf(stderr, "sched: SR_MMCSS=%s is neither 0 nor 1; the scheduler's thread does not "
                            "join MMCSS\n", v);
        fflush(stderr);
    }
    if (!s_mmcss_wanted || s_mmcss_handle || s_mmcss_out) return;
    static int s_said[2];
    unsigned long error = 0;
    s_mmcss_handle = SCHED_MMCSS_SET(&error);
    const int in = s_mmcss_handle != NULL;
    s_mmcss_heavy = 0;
    if (in) s_mmcss_was_in = 1;
    else if (s_mmcss_was_in) s_mmcss_out = SCHED_MMCSS_LOOKS_OUT;
    else s_mmcss_wanted = 0;
    if (s_said[in]) return;
    s_said[in] = 1;
    if (in)
        fprintf(stderr, "sched: the scheduler's thread joined the MMCSS task Games (SR_MMCSS=0 turns "
                        "this off)\n");
    else
        fprintf(stderr, "sched: MMCSS refused the task Games for the scheduler's thread (error %lu); "
                        "it keeps the priority it has\n", error);
    fflush(stderr);
}

static int sched_mmcss_run_is_ending(void) {
    return sr_sched_stop_requested && sr_sched_stop_requested();
}

static void sched_mmcss_leave(void) {
    if (!s_mmcss_handle) return;
    unsigned long error = 0;
    if (SCHED_MMCSS_REVERT(s_mmcss_handle, &error)) {
        s_mmcss_handle = NULL;
        return;
    }
    static int s_said;
    if (s_said) return;
    s_said = 1;
    fprintf(stderr, "sched: MMCSS did not take the scheduler's thread out of the task Games (error "
                    "%lu); the thread stays in it and does not join again\n", error);
    fflush(stderr);
}

/* After a pause: only a thread that asked before asks again. A pause that ends the run does not,
 * and neither does one the player resumed in the same frame that asked for the stop. */
static void sched_mmcss_rejoin(int pause_exit_reason) {
    if (s_mmcss_wanted <= 0 || pause_exit_reason != SR_PAUSE_EXIT_RESUME) return;
    if (sched_mmcss_run_is_ending()) return;
    sched_mmcss_join();
}

/* An interval in which no guest ran says nothing about the game's load. */
static void sched_mmcss_forget_look(void) { s_mmcss_look_cpu_ns = 0; }

/* At every VBLANK, on the scheduler's thread. */
static void sched_mmcss_look(uint64_t now) {
    if (s_mmcss_wanted <= 0 || now - s_mmcss_look_ns < SCHED_MMCSS_LOOK_NS) return;
    const uint64_t before = s_mmcss_look_cpu_ns, cpu = SCHED_MMCSS_CPU_NS();
    const uint64_t span = now - s_mmcss_look_ns, used = cpu - before;
    s_mmcss_look_ns = now;
    s_mmcss_look_cpu_ns = cpu;
    if (!before || cpu < before || span > 2u * SCHED_MMCSS_LOOK_NS) return;
    if (s_mmcss_handle && used * 4u > span * 3u) {
        sched_mmcss_leave();
        if (s_mmcss_handle) return;   /* still in the task: the next look tries again */
        s_mmcss_heavy = 1;
        s_mmcss_out = SCHED_MMCSS_LOOKS_OUT;
        static int s_said;
        if (s_said) return;
        s_said = 1;
        fprintf(stderr, "sched: this game needs most of a core; the scheduler's thread is out of "
                        "the MMCSS task Games while it does\n");
        fflush(stderr);
    } else if (s_mmcss_out > 1) {
        s_mmcss_out--;
    } else if (s_mmcss_out && (s_mmcss_heavy ? used * 3u < span * 2u : used * 4u <= span * 3u) &&
               !sched_mmcss_run_is_ending()) {
        s_mmcss_out = 0;
        sched_mmcss_join();
    }
}
#else
static void sched_mmcss_look(uint64_t now) { (void)now; }
static inline void sched_mmcss_forget_look(void) {}
static inline void sched_mmcss_join(void) {}
static inline void sched_mmcss_leave(void) {}
static inline void sched_mmcss_rejoin(int pause_exit_reason) { (void)pause_exit_reason; }
#endif

/* The run has ended; called on the scheduler's thread, by the driver once its last sched_run has
 * returned and by sr_run_end before its _Exit. Does nothing when the thread is in no task. */
void sched_host_thread_end(void) { sched_mmcss_leave(); }

/* The two host threads that keep guest time (#1296): the scheduler's, which runs every guest
 * thread and sleeps until the next deadline when none is ready, and the preemption timer's. At
 * normal priority a busy host keeps either one from its core after its sleep ends: with every
 * core busy, a 1-16 ms nk_delay_precise on the reference PC ended a median 20 ms and up to 52 ms
 * late, against under 1 ms at high priority or on an idle host. Each late wake makes the guest
 * thread due then late, and the priority-16 sound threads of Hot Shots Tennis let the host queue
 * run dry. Each thread raises itself once. What HIGH means depends on the host: on Windows a
 * thread priority within the process's class, which needs no privilege; on Linux nice -10,
 * which an ordinary session refuses ("setpriority() failed" on Ubuntu 24.04 with RLIMIT_NICE 0
 * and no rtkit), and which threads the raised thread creates later inherit. A host that
 * refuses keeps normal priority, and the first refusal is reported once, with its cause. */
#if NK_HOST_THREADS
/* Returns 1 when the host granted it and one long sleep then ends a paced wait on time
 * (s_host_long_sleep). */
static int sched_host_thread_raise(const char *which) {
    static atomic_flag s_said = ATOMIC_FLAG_INIT;
    if (nk_high_priority()) {
#if defined(__linux__)
        /* What Android granted is not in SDL's return value (#4578), so the thread's own nice value
         * decides. On Linux and Android PRIO_PROCESS with 0 names the calling thread. */
        errno = 0;
        const int nice_now = getpriority(PRIO_PROCESS, 0);
        const int nice_error = errno;
#if defined(__ANDROID__)
        /* Each thread says it once, as it raises itself, so a log shows whether the raise took
         * effect. */
        fprintf(stderr, "sched: the host granted high priority to the %s thread (nice %d%s)\n",
                which, nice_now, nice_error ? ", read back failed" : "");
        fflush(stderr);
#endif
        return !nice_error && nice_now <= SCHED_LONG_SLEEP_NICE;
#else
        return 0;   /* not measured on this host */
#endif
    }
    if (atomic_flag_test_and_set(&s_said)) return 0;
    fprintf(stderr, "sched: the host refused high priority for the %s thread (%s); on a busy host "
                    "a timed wake can come late\n", which, nk_thread_error());
    fflush(stderr);
    return 0;
}

#if defined(__3DS__)
/* On the 3DS, SDL gives both threads the same priority, and threads of equal priority on one core
 * never interrupt each other there: the timer ran only once the scheduler's thread slept, so a
 * stronger guest thread waited for the running one. The timer therefore gets the priority one
 * step above the scheduler's (a smaller number is stronger). It sleeps until a deadline, raises
 * its flags and sleeps again. */
static int32_t s_sched_thread_priority;
static void sched_preempt_timer_above_scheduler(void) {
    const Result set = svcSetThreadPriority(CUR_THREAD_HANDLE, s_sched_thread_priority - 1);
    if (R_FAILED(set))
        fprintf(stderr, "sched: the 3DS refused the preemption timer a priority above the scheduler's "
                        "(0x%08lx); a stronger due thread can wait for the running one\n", (unsigned long)set);
}
#endif

static int NK_THREAD_CALL sched_preempt_timer_main(void *unused) {
    (void)unused;
    (void)sched_host_thread_raise("preemption timer");
#if defined(__3DS__)
    sched_preempt_timer_above_scheduler();
#endif
    nk_lock(s_preempt_timer_mutex);
    while (!s_preempt_timer_quit) {
        const uint64_t at = s_preempt_timer_at_ns;
        if (at == UINT64_MAX) {
            s_preempt_timer_asleep_for_ns = UINT64_MAX;
            nk_wait(s_preempt_timer_cond, s_preempt_timer_mutex);
            s_preempt_timer_asleep_for_ns = 0u;
            continue;
        }
        const uint64_t now = SR_HOST_CLOCK();
        if (now >= at) {
            sched_preempt_timer_check(now);
            continue;
        }
        const uint64_t wait = at - now;
        if (wait > 4000000u) {
            /* A far deadline: a condition wait that an earlier one can cut short. Its
             * millisecond timeout is coarse, so stop short and finish below. */
            const uint64_t ms = (wait - 3000000u) / 1000000u;
            s_preempt_timer_asleep_for_ns = at;
            nk_wait_ms(s_preempt_timer_cond, s_preempt_timer_mutex,
                                     ms > INT32_MAX ? INT32_MAX : (int32_t)ms);
            s_preempt_timer_asleep_for_ns = 0u;
        } else {
            /* A near deadline: a precise host sleep, in steps short enough that a still
             * earlier deadline published meanwhile is seen within one step. */
            nk_unlock(s_preempt_timer_mutex);
            nk_delay_ns(wait < 1000000u ? wait : 1000000u);
            nk_lock(s_preempt_timer_mutex);
        }
    }
    nk_unlock(s_preempt_timer_mutex);
    return 0;
}
#endif

/* End the timer's thread and wait for it. The driver's teardown calls this before the host window
 * goes away, and every exit() does (sched_preempt_timer_start registers it). No SDL_Quit may run
 * before it: after one, SDL_WaitThread returns without waiting. The 3DS needs
 * it most: there the program gives its memory back before the process ends, and a timer still
 * running then writes to a stack that is gone. The thread wakes within a millisecond. The mutex and
 * the condition stay: an exit() from another host thread may find the scheduler publishing. */
void sched_preempt_timer_stop(void) {
#if NK_HOST_THREADS
    if (!s_preempt_timer_thread) return;
    nk_lock(s_preempt_timer_mutex);
    s_preempt_timer_quit = 1;
    nk_signal(s_preempt_timer_cond);
    nk_unlock(s_preempt_timer_mutex);
    nk_thread_join(s_preempt_timer_thread);
    s_preempt_timer_thread = NULL;
#endif
}

void sched_preempt_timer_start(void) {
    pace_setup();
    if (!s_pace_on || s_preempt_timer_mode != SCHED_PREEMPT_TIMER_OFF) return;
#if NK_HOST_THREADS
    s_host_long_sleep = sched_host_thread_raise("scheduler");   /* the driver calls this on the scheduler's thread */
    sched_mmcss_join();
#if defined(__3DS__)
    s32 own = 0x30;   /* the main thread's usual priority, if the call below fails */
    (void)svcGetThreadPriority(&own, CUR_THREAD_HANDLE);
    s_sched_thread_priority = own;
#endif
    s_preempt_timer_mutex = nk_mutex_create();
    s_preempt_timer_cond = nk_condition_create();
    NkHostThread *thread = s_preempt_timer_mutex && s_preempt_timer_cond
        ? nk_thread_create(sched_preempt_timer_main, "nk-preempt-timer", NULL) : NULL;
    if (!thread) {
        fprintf(stderr, "sched: preemption timer unavailable (no host thread); a stronger due thread "
                        "waits for the running thread's next scheduler boundary\n");
        return;
    }
    s_preempt_timer_thread = thread;
    s_preempt_timer_mode = SCHED_PREEMPT_TIMER_THREAD;
    if (atexit(sched_preempt_timer_stop) != 0)
        fprintf(stderr, "sched: no exit handler for the preemption timer; an exit() leaves its thread running\n");
#else
    fprintf(stderr, "sched: preemption timer unavailable (this build has no SDL3, so no host "
                    "thread); a stronger due thread waits for the running thread's next scheduler "
                    "boundary, and the scheduler's thread keeps normal priority\n");
#endif
}

/* ---- host work a guest thread waits for (#2361) ----------------------------------------
 * Every guest thread runs on the scheduler's one host thread, so a host call that blocks
 * there stops sound and picture together: a first read of a disc image on a USB hard disk
 * held it 341 to 604 ms. One worker thread takes such a call instead. The guest thread that
 * asked for it waits in the scheduler like any other waiter, and looks again each time its
 * wait ends (the caller chooses how long: sched_delay_current), so the other threads run
 * meanwhile, as they do on a PSP while a device transfers.
 *
 * Only a paced run uses it (sched_host_work_usable): there guest time is the host's already.
 * Under the turbo and deterministic clocks the caller keeps its synchronous call, so guest
 * time stays a function of the guest's work.
 *
 * One mutex guards the queue and every item's state. An item belongs to its submitter until
 * it is finished or abandoned. The worker drops an abandoned item when it finishes or
 * cancels the call. If that happened first, the submitter drops it on abandonment.
 * Both callbacks run outside the mutex. Only the scheduler's thread may touch guest state. */
struct SrHostWork {
    SrHostWorkFn run, drop;
    void *ctx;
    int done, abandoned, cancelled;
    uint64_t host_ns;   /* how long run took */
    struct SrHostWork *next;
};
/* An exit handler may stop the worker from another host thread. */
static atomic_int_least32_t s_host_work_state;   /* 0 not started, 1 running, -1 unavailable or stopped */
#ifdef SR_HLE_THREAD_SELFTEST
static int s_host_work_test_force;   /* a fixture on a virtual clock asks for the worker anyway */
#endif

#if NK_HOST_THREADS
static NkHostThread *s_host_work_thread;   /* the handle and the id below belong to the mutex once it exists */
static NkHostThreadID s_host_work_id;
static NkHostMutex *s_host_work_mutex;
static NkHostCondition *s_host_work_cond;
static SrHostWork *s_host_work_head, *s_host_work_tail;

static int NK_THREAD_CALL sched_host_work_main(void *unused) {
    (void)unused;
    sr_perf_exclude_thread();   /* the perf counters are the scheduler thread's alone */
    nk_lock(s_host_work_mutex);
    s_host_work_id = nk_thread_id();
    while (s_host_work_state >= 0 || s_host_work_head) {
        SrHostWork *w = s_host_work_head;
        if (!w) {
            nk_wait(s_host_work_cond, s_host_work_mutex);
            continue;
        }
        s_host_work_head = w->next;
        if (!s_host_work_head) s_host_work_tail = NULL;
        if (s_host_work_state < 0) {
            /* The GUI may still hold the item until gui_shutdown abandons it. */
            w->cancelled = 1;
        } else {
            nk_unlock(s_host_work_mutex);
            const uint64_t from = SR_HOST_CLOCK();
            w->run(w->ctx);
            const uint64_t host_ns = SR_HOST_CLOCK() - from;
            nk_lock(s_host_work_mutex);
            w->host_ns = host_ns;
            w->done = 1;
        }
        if (w->abandoned) {
            nk_unlock(s_host_work_mutex);
            if (w->drop) w->drop(w->ctx);
            free(w);
            nk_lock(s_host_work_mutex);
        }
    }
    nk_unlock(s_host_work_mutex);
    return 0;
}

static int sched_host_work_start(void) {
    if (s_host_work_state) return s_host_work_state > 0;
    s_host_work_mutex = nk_mutex_create();
    s_host_work_cond = nk_condition_create();
    NkHostThread *thread = s_host_work_mutex && s_host_work_cond
        ? nk_thread_create(sched_host_work_main, "nk-host-work", NULL) : NULL;
    if (!thread) {
        fprintf(stderr, "sched: host worker unavailable (%s); a blocking host read runs on the "
                        "scheduler's thread, as before\n", nk_thread_error());
        if (s_host_work_cond) nk_condition_destroy(s_host_work_cond);
        if (s_host_work_mutex) nk_mutex_destroy(s_host_work_mutex);
        s_host_work_cond = NULL;
        s_host_work_mutex = NULL;
        s_host_work_state = -1;
        return 0;
    }
    s_host_work_thread = thread;
    s_host_work_state = 1;
    if (atexit(sched_host_work_stop) != 0) {
        fprintf(stderr, "sched: no exit handler for the host worker; using synchronous calls\n");
        sched_host_work_stop();
        return 0;
    }
    return 1;
}
#else
/* Without SDL3 there is no host thread for the worker, so no item is ever queued and no
 * SrHostWork exists: every caller keeps its blocking host call on the scheduler's thread. */
static int sched_host_work_start(void) {
    if (s_host_work_state) return 0;
    fprintf(stderr, "sched: host worker unavailable (this build has no SDL3, so no host thread); "
                    "a blocking host read runs on the scheduler's thread, as before\n");
    s_host_work_state = -1;
    return 0;
}
#endif

/* Stop before SDL_Quit. Only the call already taken off the queue may finish.
 * Keep the mutex for submitters that abandon their items during teardown.
 * One caller joins the thread and the others wait for it, so each returns only once the worker
 * has ended. A call on the worker itself closes the queue and returns: it cannot join itself. */
void sched_host_work_stop(void) {
#if NK_HOST_THREADS
    static int joining;
    if (!s_host_work_state || !s_host_work_mutex) return;
    nk_lock(s_host_work_mutex);
    s_host_work_state = -1;
    nk_broadcast(s_host_work_cond);
    if (s_host_work_id != nk_thread_id()) {
        while (joining) nk_wait(s_host_work_cond, s_host_work_mutex);
        if (s_host_work_thread) {
            joining = 1;
            nk_unlock(s_host_work_mutex);
            nk_thread_join(s_host_work_thread);
            nk_lock(s_host_work_mutex);
            s_host_work_thread = NULL;
            s_host_work_id = 0;   /* the host may give the id to another thread */
            joining = 0;
            nk_broadcast(s_host_work_cond);
        }
    }
    nk_unlock(s_host_work_mutex);
#endif
}

int sched_host_work_usable(void) {
    pace_setup();
    int wanted = s_pace_on > 0;
#ifdef SR_HLE_THREAD_SELFTEST
    if (s_host_work_test_force) wanted = 1;
#endif
    return wanted && sched_guest_thread_running() && sched_wait_permitted() &&
           sched_host_work_start();
}

SrHostWork *sched_host_work_submit(SrHostWorkFn run, SrHostWorkFn drop, void *ctx) {
    if (!run || !sched_host_work_start()) return NULL;
#if NK_HOST_THREADS
    SrHostWork *w = (SrHostWork *)calloc(1, sizeof(*w));
    if (!w) return NULL;
    w->run = run;
    w->drop = drop;
    w->ctx = ctx;
    nk_lock(s_host_work_mutex);
    if (s_host_work_state < 0) {
        nk_unlock(s_host_work_mutex);
        free(w);
        return NULL;
    }
    if (s_host_work_tail) s_host_work_tail->next = w;
    else s_host_work_head = w;
    s_host_work_tail = w;
    nk_signal(s_host_work_cond);
    nk_unlock(s_host_work_mutex);
    return w;
#else
    (void)drop;
    (void)ctx;
    return NULL;   /* not reached: sched_host_work_start has no thread to start here */
#endif
}

int sched_host_work_done(SrHostWork *w) {
    if (!w) return 1;
#if NK_HOST_THREADS
    nk_lock(s_host_work_mutex);
#endif
    const int done = w->done;
#if NK_HOST_THREADS
    nk_unlock(s_host_work_mutex);
#endif
    return done;
}

uint64_t sched_host_work_finish(SrHostWork *w) {
    if (!w) return 0u;
    const uint64_t host_ns = w->host_ns;   /* done, and never abandoned: the worker no longer holds it */
    free(w);
    return host_ns;
}

void sched_host_work_abandon(SrHostWork *w) {
    if (!w) return;
#if NK_HOST_THREADS
    nk_lock(s_host_work_mutex);
#endif
    const int release = w->done || w->cancelled;
    w->abandoned = 1;
#if NK_HOST_THREADS
    nk_unlock(s_host_work_mutex);
#endif
    if (!release) return;   /* the worker still owns the call */
    if (w->drop) w->drop(w->ctx);
    free(w);
}

void sr_yield(CpuState *s) {
    /* A fiber switch with a recorded tail transfer would let another thread's drain run
     * it on the wrong guest state (#855). */
    sr_tail_assert_empty("tail-transfer-live-at-yield");
    /* The slice ended, by its count or by the preemption timer: whatever the timer
     * held is spent, so the next arm publishes afresh. */
    sched_preempt_timer_spend();
    atomic_store_explicit(&sr_preempt_due, 0, memory_order_relaxed);
    if (s->r[28] != 0u) {
        s_gp = s->r[28];
    }
    sched_pause_script_dispatch_pending();
    /* Time and source latches advance at every scheduler boundary, even when
     * the CPU's interrupt-enable bit currently suppresses delivery. */
    scheduler_progress_time();
    /* The COSIM guest lane holds the scheduler (#2201): no fiber switch and no interrupt
     * delivery until it ends, so no other thread or handler runs under its import refusal or
     * is rolled back with it. Time has advanced above, and with it the sources it latched;
     * the first yield after the lane delivers what was latched. This is a dedicated hold, not
     * the guest-visible interrupt state below, which the lane must leave untouched.
     *
     * A lane that waits for another thread or an interrupt (a spin on a word a peer or a
     * handler writes) can never finish while held, so past a bound of held yields it stops
     * by name rather than hang. The bound is the stuck-suspension figure below; a lane is one
     * export call, which reaches sr_yield once per TIMESLICE yield points. */
    if (sr_guest_lane_hold.held) {
        if (++sr_guest_lane_hold.yields >= SCHED_GUEST_LANE_YIELD_LIMIT)
            sched_guest_lane_fatal("200000 held yields without finishing (a wait on another "
                                   "thread or an interrupt, which the hold defers)",
                                   s_cur >= 0 ? s_tcb[s_cur].uid : 0u);
        atomic_store_explicit(&sr_timeslice, TIMESLICE, memory_order_relaxed);
        return;
    }
    /* sceKernelCpuSuspendIntr is also a scheduler lock on a real single-core
     * PSP.  Defer both fiber switches and vblank interrupts until ResumeIntr
     * restores the saved state.  A suspension that never resumes freezes the
     * cooperative scheduler and silences every yield-path diagnostic below this
     * return, so surface a long-lived one exactly once per stuck episode. */
    static uint64_t s_suspended_yields = 0;
    if (!s_interrupts_enabled) {
        if (++s_suspended_yields == 200000ull) {
            fprintf(stderr,
                "sr_yield: 200k consecutive yields with interrupts suspended "
                "(uid=0x%x pc=0x%08x ra=0x%08x) -- suspension appears stuck\n",
                s_cur >= 0 ? s_tcb[s_cur].uid : 0, s->pc, s->r[31]);
            fflush(stderr);
        }
        atomic_store_explicit(&sr_timeslice, TIMESLICE, memory_order_relaxed);
        return;
    }
    s_suspended_yields = 0;

    static int s_yieldlog = -1;
    if (s_yieldlog < 0) s_yieldlog = getenv("SR_YIELDLOG") ? 1 : 0;
    if (s_cur >= 0 && sched_uid_is_worker(s_tcb[s_cur].uid) && s_yieldlog) {
        static int yield_count = 0;
        if (yield_count < 200) {
            uint32_t k0 = s->r[26];
            fprintf(stderr, "YIELD uid=0x%x pc=0x%08x ra=0x%08x tick=%llu k0=0x%08x k0+4=0x%08x\n",
                    g_worker_uid, s->pc, s->r[31], (unsigned long long)s_tick,
                    k0, MEM_R32(k0 + 4));
            yield_count++;
        } else if ((yield_count % 5000) == 0) {
            fprintf(stderr, "PCSAMPLE uid=0x%x pc=0x%08x ra=0x%08x tick=%llu\n",
                    g_worker_uid, s->pc, s->r[31], (unsigned long long)s_tick);
        }
        yield_count++;
    }
    atomic_store_explicit(&sr_timeslice, TIMESLICE, memory_order_relaxed);
    if (s_cur < 0) {
        scheduler_service_pending();
        return;                            /* not in a thread */
    }
    s_tick++;
    /* Once Home has arrived, the next poll belongs inside the timed hold. */
    if (!sched_backgrounded()) sched_pump_host_window();
    /* The PSP VBLANK is an interrupt source: time crossing its deadline latches
     * the bit, and only the eligible-delivery phase runs the handler. */
    scheduler_latch_due_events();
    /* The SR_YIELD macro does not call sr_vblank_quantum_due() (perf: there it would invoke
     * SDL_GetTicksNS on 99.9% of all yield points). Instead, check it here inside
     * sr_yield(), which fires once per TIMESLICE (1000 yields). This keeps the
     * safety net for sparse yield cadences without millions of clock queries.
     *
     * #70 slice B -- VBLANK production has exactly one owner. The quantum is a
     * host-wall-clock watchdog on the interval since the last DELIVERY; it never
     * advanced s_vbl_next_us, so in paced mode raising the source here inserted an
     * extra guest VBLANK at the ~16.000 ms quantum boundary 683 us ahead of the
     * ~16.683 ms rational one, and the rational deadline then fired anyway: two
     * events per period, with vcount, the wait latch and waiter wakeups all landing
     * off the display timeline. In paced mode the watchdog has nothing left to add
     * either -- scheduler_progress_time() at the top of this same function already
     * sampled the host clock and scheduler_latch_due_events() just latched every
     * elapsed rational deadline from it. A quantum still due at this point therefore
     * means DELIVERY is behind (interrupts suspended, or service re-entered), which
     * is worth counting but must not manufacture an event; scheduler_service_pending()
     * immediately below is the thing that catches up.
     *
     * Turbo (SR_NOVBPACE=1) has no host-anchored clock and no host-clock watchdog either (#2037):
     * every sr_yield charges it a quantum of guest time, which is its VBLANK source. */
    if (s_pace_on && sr_vblank_quantum_due()) s_vblank_late_service_yields++;
    /* A virtual clock (turbo) never reads the host clock here (#2037). scheduler_progress_time()
     * above charged this boundary a whole quantum, so guest time always advances with execution
     * and the rational source latches from it; a watchdog on host wall time could only add a
     * VBLANK whose position depended on how fast the host happened to run, so two identical runs
     * saw different timelines. */
    scheduler_service_pending();
    TCB *t = &s_tcb[s_cur];
    /* Only switch if someone else could run; otherwise keep going (avoids pointless churn). */
    int other = 0;
    for (int i = 0; i < s_ntcb; i++)
        if (i != s_cur && !s_tcb[i].suspended && (s_tcb[i].state == TH_READY ||
            ((s_tcb[i].state == TH_WAIT_DELAY || s_tcb[i].state == TH_WAIT_OBJ) &&
             s_vtime_us >= s_tcb[i].wake))) { other = 1; break; }
    /* A pending player pause is a scheduler rendezvous even when this is the only
     * runnable guest. It uses the same legal switch path as an ordinary peer; the
     * interrupt, handler-context and dispatch-suspended gates above still defer it. */
    if (sched_pause_pending()) other = 1;
    if (sr_sched_state_due && sr_sched_state_due()) other = 1;   /* so is a save state asked for */
    /* So is a stop request (the player quit, #1377): the scheduler loop sees it and returns
     * before resuming anyone, where a lone runner would otherwise keep the CPU. */
    const int stopping = sr_sched_stop_requested && sr_sched_stop_requested();
    if (stopping) other = 1;
    /* If no other thread is runnable AND nothing is sleeping on a small timer, TURBO mode
     * advances virtual time so PSP timers (UMD-Ready, callback-drive, etc.) fire. uid 0x115
     * spinning in critically-fast SuspendIntr/ResumeIntr would otherwise burn CPU without
     * ever waking the UMD-callback waker. Cap each spur by the lowest wake-time across
     * waiters so we never skip past a scheduled event.
     *
     * #70 slice A -- clock ownership. This spur is a TURBO-mode construct and must not run
     * in paced mode. With pacing on, guest virtual time is a SAMPLE of the host monotonic
     * clock (scheduler_progress_time() above already took it); jumping s_vtime_us to a
     * waiter's deadline puts guest time AHEAD of host time, and since every delay, timed
     * wait and the rational VBLANK deadline are expressed in that same clock, the whole
     * guest timeline then runs fast by however much this branch manufactured. A busy-wait
     * loop beside one sleeper (exactly the HST boot/worker shape) hits this branch
     * continuously, which is the guest-runs-fast half of the measured #70 drift.
     *
     * Paced mode needs no spur: real time reaches the waiter's deadline on its own, and
     * scheduler_progress_time() at the top of every sr_yield samples it. */
    if (!other) {
        /* Phase 2.1-follow v3: BOUND vtime advancement tightly to real wake deadlines.
         * Recomp-emitted SR_YIELD on every backward branch (codegen.py lines 832/837)
         * means tight recomp loops (e.g. cache-flush emulator f_00025a18 yielding once
         * per 2-byte pair, ~130k yields for a 262 KB flush) traverse this !other branch
         * many times.
         *
         * Unconditional 1 ms-per-yield vtime advance + immediate deliver_vblank on
         * crossing s_vbl_next_us was catastrophic: each yield that crossed the
         * boundary triggered vblank_pace() -> a 16 ms host delay inside the worker coroutine
         * stack. Accumulated ~10s of Sleep; watchdog (600 vblanks no frame) fired
         * before the cache emulator returned. The user saw "black screen" -- the
         * SDL window showed only the initial frame 1 (8 black-sprite overdraw).
         *
         * Fix: drive vtime only forward enough to wake any imminent, finite-deadline
         * waiter (so timer-driven threads still get promoted by pick_next). Skip direct
         * VBLANK delivery here -- cadence is preserved by:
         *   - scheduler_progress_time() at the top of every sr_yield, which in turbo
         *     charges the deterministic quantum and in paced mode samples the host clock
         *   - scheduler_latch_due_events(), which raises the source for every elapsed
         *     rational deadline and coalesces the missed ones into the pending bit
         *   - the eligible-delivery phase (scheduler_service_pending) invoking
         *     deliver_vblank
         *   - the sched_run idle loop driving the vblank chain when nothing is runnable
         * With no imminent wait, adv stays at 0 -- the recomp-fast-loop Sleep
         * cascade is broken, the worker exits f_00025a18 in ms, frame 2 presents.
         *
         * Important: wake==(uint64_t)-1 means "wait on object" (infinite), not a
         * finite timed wait -- must skip it or the initial wait check below would
         * set adv=(uint64_t)-1 and create an invalid deadline.
         */
        /* Not under the deterministic clock (#2037): there guest time passes with the work, one
         * slice per scheduler boundary, and a sleeper's deadline is reached by running, as on a
         * PSP. This jump charges the running thread a whole wait for every slice it runs (the
         * title's audio thread wakes every 23 ms, so a main thread doing 0.1 ms of work per
         * slice saw 23 ms pass per slice), which is why a computing title never finished. */
        if (!s_pace_on && !s_det_clock) {
            uint64_t adv = 0;
            for (int i = 0; i < s_ntcb; i++) {
                if (i == s_cur) continue;
                if ((s_tcb[i].state == TH_WAIT_DELAY || s_tcb[i].state == TH_WAIT_OBJ) &&
                    s_tcb[i].wake != (uint64_t)-1 && s_tcb[i].wake > s_vtime_us) {
                    uint64_t delta = s_tcb[i].wake - s_vtime_us;
                    if (adv == 0 || delta < adv) adv = delta;
                }
            }
            /* A timed source's deadline (an alarm, a GE completion, a VTimer, a transfer
             * window's end) is a scheduled event too: never skip past it. */
            uint64_t sources[SCHED_TIMED_SOURCES];
            sched_timed_source_deadlines(sources);
            for (int i = 0; i < SCHED_TIMED_SOURCES; i++) {
                if (sources[i] != SCHED_WAIT_FOREVER && sources[i] > s_vtime_us) {
                    uint64_t delta = sources[i] - s_vtime_us;
                    if (adv == 0 || delta < adv) adv = delta;
                }
            }
            scheduler_add_time(adv);
        }
        scheduler_latch_due_events();
        scheduler_service_pending();
        /* Diagnostic: spin watchdog. */
        static unsigned long long spun = 0;
        static int dumps = 0;
        if (++spun % 100000ull == 2001) {
            if (s_watchdog_spin_observations != UINT32_MAX)
                s_watchdog_spin_observations++;
            if (dumps < 6) {
                dumps++;
            static const char *stn[] = {"DORMANT", "READY", "RUNNING", "WAIT_DELAY", "WAIT_OBJ"};
            int ready = 0, delay = 0, dormant = 0, run = 0, waitobj = 0;
            for (int i = 0; i < s_ntcb; i++) {
                switch (s_tcb[i].state) {
                    case TH_READY:      ready++;   break;
                    case TH_WAIT_DELAY: delay++;   break;
                    case TH_WAIT_OBJ:   waitobj++; break;
                    case TH_DORMANT:    dormant++; break;
                    default:            run++;     break;  /* TH_RUNNING only */
                }
            }
            /* running counts only TH_RUNNING. wait_obj threads are broken out
             * separately -- folding them into "running" (as this once did) makes a
             * fully-blocked scheduler look busy and reads as a false stall. */
            fprintf(stderr, "sched: spin on uid 0x%x at pc=0x%08x ra=0x%08x; threads=%d ready=%d delay=%d wait_obj=%d dormant=%d running=%d vbl_late_service_yields=%llu\n",
                    t->uid, s->pc, s->r[31], s_ntcb, ready, delay, waitobj, dormant, run,
                    (unsigned long long)s_vblank_late_service_yields);
            for (int i = 0; i < s_ntcb; i++)
                fprintf(stderr, "  uid 0x%x entry 0x%08x %-10s prio %d pc=0x%08x ra=0x%08x s3=0x%08x v0=0x%08x wait_obj=0x%x wakeups=%d\n",
                        s_tcb[i].uid, s_tcb[i].entry, stn[s_tcb[i].state < 5 ? s_tcb[i].state : 0],
                        s_tcb[i].priority, s_tcb[i].saved.pc, s_tcb[i].saved.r[31],
                        s_tcb[i].saved.r[19], s_tcb[i].saved.r[2],
                        s_tcb[i].wait_obj, s_tcb[i].wakeups);
            for (int i = 0; i < s_ntcb; i++) sched_dump_thread_detail(&s_tcb[i]);
            fflush(stderr);
            }
        }
        sched_preempt_timer_arm();
        return;
    }
    /* A stop is terminal: the scheduler returns without resuming anyone, so it is honoured with
     * dispatch suspended too, and a guest spinning in sceKernelSuspendDispatchThread can still be
     * closed. */
    if (!s_dispatch_enabled && !stopping) { sched_preempt_timer_arm(); return; }
    memcpy(&t->saved, s, sizeof(CpuState));
    /* A scheduler check leaves the runner first among equals, as in sched_preempt.
     * sched_ready_at_front also honours a deferred rotation. */
    if (t->state == TH_RUNNING) sched_ready_at_front(t);
    s_pause_switch_from_yield = 1;
    t->yield_switched = 1;
    switch_to_scheduler();
    t->yield_switched = 0;
    s_pause_switch_from_yield = 0;
    /* resumed later: the scheduler restored our registers into *s before switching back to this coroutine */
}

/* Whether thread `uid` is parked, and its switched-out call records (#2172; "Resume at a PC"
 * in docs/ARCHITECTURE.md). sr_yield names the point it continues at before it does its own
 * work: it advances time, latches and services interrupts and callbacks, and only then, if
 * another thread should run, switches. Until that switch the thread is running, so a frame
 * list taken inside the yield would skip the rest of it. The switch above marks the thread
 * (yield_switched) for as long as it is out; no other switch does. pc_stale is not that mark:
 * it is derived from a flag only the yielding thread clears, so a thread resumed in between
 * and switched out inside a call can read clear. A thread at the yield's switch is in no
 * import; that is checked too. */
SrResumeStatus sched_resume_switched_out(uint32_t uid, const SrAotReturnBoundaryStack **stack_out,
                                         const char **why_out) {
    TCB *t = tcb_by_uid(uid);
    *stack_out = NULL;
    *why_out = "";
    if (t == NULL || !t->started || t->coro == NULL || t->state == TH_DORMANT) {
        *why_out = "has not started or has ended";
        return SR_RESUME_NO_FRAMES;
    }
    if ((int)(t - s_tcb) == s_cur || t->state == TH_RUNNING)
        *why_out = "is running";
    else if (!t->yield_switched)
        *why_out = "was switched out inside a call, not by sr_yield's own switch";
    else if (t->hle_depth != 0 || t->import_active)
        *why_out = "is inside an import";
    if ((*why_out)[0] != '\0') return SR_RESUME_NOT_PARKED;
    *stack_out = &t->aot_return_boundary_stack;
    return SR_RESUME_OK;
}

/* ---- direct save states (#2146, state_direct.h) ------------------------------------------ */

void (*sr_sched_state_point)(void);
int (*sr_sched_state_due)(void);
int (*sr_sched_state_restore)(void);

static uint32_t sched_thread_sleep_result(void);
static uint32_t sched_thread_sleep_cb_loop(TCB *t);
static int sched_block_timed_out(TCB *t);
static WaitInvocation *sched_wait_find(SrWaitHandle handle);
static void sched_wait_block_ended(WaitInvocation *w);

uint32_t sched_finish_parked_wait(void) {
    if (s_cur < 0) return 0u;
    TCB *t = &s_tcb[s_cur];
    const int wait = t->park_wait;
    t->park_wait = SR_PARK_NONE;
    if (wait == SR_PARK_ANSWER) return (uint32_t)t->park_words[0];
    if (wait == SR_PARK_SLEEP) return sched_thread_sleep_result();
    if (wait == SR_PARK_SLEEP_CB) {
        t->is_cb_wait = 0;
        return sched_thread_sleep_cb_loop(t);
    }
    if (wait == SR_PARK_DELAY) {
        uint32_t released = 0u;
        t->guest_delay = 0;
        return sched_take_wake_result(&released) ? released : 0u;
    }
    if (wait == SR_PARK_VBLANK) sched_vblank_wait_ended();
    return 0u;   /* a display wait answers 0 however it ended */
}

void sched_park_next_block(SrParkWait kind, uint64_t word0, uint64_t word1) {
    if (s_cur < 0) return;
    TCB *t = &s_tcb[s_cur];
    t->park_next = kind;
    t->park_words[0] = word0;
    t->park_words[1] = word1;
    t->park_words[2] = 0u;
}

void sched_park_next_third(uint64_t word2) {
    if (s_cur >= 0) s_tcb[s_cur].park_words[2] = word2;
}

int sched_finish_parked_block(int timed, uint64_t words[SR_PARK_WORDS]) {
    TCB *t = &s_tcb[s_cur];
    t->park_wait = SR_PARK_NONE;
    for (uint32_t i = 0; i < SR_PARK_WORDS; i++) words[i] = t->park_words[i];
    return timed ? sched_block_timed_out(t) : 0;
}

int sched_finish_parked_wait_block(int timed, uint64_t words[SR_PARK_WORDS], SrWaitHandle *handle) {
    *handle = s_tcb[s_cur].active_wait;
    const int expired = sched_finish_parked_block(timed, words);
    WaitInvocation *w = sched_wait_find(*handle);
    if (!w) abort();   /* sched_state_walk checked it */
    sched_wait_block_ended(w);
    return expired;
}

int sched_finish_parked_delay(uint64_t *word0, uint32_t *released) {
    TCB *t = &s_tcb[s_cur];
    t->park_wait = SR_PARK_NONE;
    t->guest_delay = 0;
    *word0 = t->park_words[0];
    return sched_take_wake_result(released);
}

SrParkWait sched_parked_wait(void) { return s_cur >= 0 ? (SrParkWait)s_tcb[s_cur].park_wait : SR_PARK_NONE; }

void sched_parked_words(uint64_t words[SR_PARK_WORDS]) {
    for (uint32_t i = 0; i < SR_PARK_WORDS; i++) words[i] = s_cur >= 0 ? s_tcb[s_cur].park_words[i] : 0u;
}

uint32_t sched_preempt_answer(uint32_t answer) {
    if (s_cur < 0) return answer;   /* sched_preempt does nothing either */
    sched_preempt_parked(SR_PARK_ANSWER, answer, 0u);
    return answer;
}

void sched_preempt_parked(SrParkWait kind, uint64_t word0, uint64_t word1) {
    if (s_cur < 0) return;
    TCB *t = &s_tcb[s_cur];
    t->park_wait = kind;
    t->park_words[0] = word0;
    t->park_words[1] = word1;
    t->park_words[2] = 0u;
    sched_preempt();
    t->park_wait = SR_PARK_NONE;
}

void sched_delay_parked(uint64_t usec, SrParkWait kind, uint64_t word0, uint64_t word1) {
    if (s_cur < 0) return;
    TCB *t = &s_tcb[s_cur];
    t->park_wait = kind;
    t->park_words[0] = word0;
    t->park_words[1] = word1;
    t->park_words[2] = 0u;
    sched_delay_current(usec);
    t->park_wait = SR_PARK_NONE;
}

const SrWaitDetach *sr_sched_state_detach;

/* A wait record's object policy as a number: 0 none, then its place in sr_sched_state_detach, -1 for one
 * whose table no segment holds. */
static int sched_wait_policy(const WaitInvocation *w) {
    if (!w->detach) return 0;
    for (int i = 0; sr_sched_state_detach && sr_sched_state_detach[i]; i++)
        if (sr_sched_state_detach[i] == w->detach) return i + 1;
    return -1;
}
static SrWaitDetach sched_wait_policy_of(int number) {
    for (int i = 0; number > 0 && sr_sched_state_detach && sr_sched_state_detach[i]; i++)
        if (i + 1 == number) return sr_sched_state_detach[i];
    return NULL;
}
static int sched_wait_object_policy(void) {
    for (WaitInvocation *w = s_wait_invocations; w; w = w->next)
        if (sched_wait_policy(w) < 0) return 1;
    return 0;
}

int sched_state_quiet(char *why, size_t cap) {
    const char *what = NULL;
    if (s_cur >= 0) what = "a guest thread is running";
    else if (s_servicing_interrupts) what = "an interrupt is being served";
    else if (s_guest_reset_requested) what = "the program is being replaced (sceKernelLoadExec)";
    else if (s_xfer_obj != 0u || s_xfer_queued) what = "a DMA transfer is pending";
    else if (sched_wait_object_policy()) what = "a wait on an object that no state holds is open";
    else if (sr_nested_frame_live()) what = "a nested guest call is live";
    else if (sr_guest_lane_hold.held) what = "the comparison lane holds the scheduler";
    for (int i = 0; what == NULL && i < s_ntcb; i++) {
        const TCB *t = &s_tcb[i];
        if (t->deleted) continue;
        if (t->service_body) what = "a runtime service thread exists";
        else if (t->state != TH_DORMANT && t->callback_depth > 0) what = "a callback is running";
    }
    if (what == NULL) return 1;
    snprintf(why, cap, "scheduler: %s", what);
    return 0;
}

/* One thread. Left out, because a load makes them again: the coroutine, its unwind buffer and
 * call records (the FRMS segment), the registers (the CPU segment), the performance counters'
 * phase and tier. Left out for good: the recorded service call it is inside (#5330), which is the
 * flight recorder's and points into a host frame; a restored thread is inside none, so the rest
 * of its call is not recorded. sched_state_quiet refuses a service thread. */
static void sched_state_walk_thread(SrStateIo *io, TCB *t) {
    SR_STATE_FIELD(io, t->uid);
    SR_STATE_FIELD(io, t->state);
    SR_STATE_FIELD(io, t->priority);
    SR_STATE_FIELD(io, t->init_priority);
    SR_STATE_FIELD(io, t->attr);
    SR_STATE_FIELD(io, t->name);
    if (!io->failed && memchr(t->name, 0, sizeof t->name) == NULL)
        sr_state_fail(io, "a thread's name does not end");
    SR_STATE_FIELD(io, t->entry);
    SR_STATE_FIELD(io, t->arglen);
    SR_STATE_FIELD(io, t->argp);
    SR_STATE_FIELD(io, t->started);
    SR_STATE_FIELD(io, t->wake);
    SR_STATE_FIELD(io, t->wait_obj);
    SR_STATE_FIELD(io, t->wait_kind);
    SR_STATE_FIELD(io, t->pending_wait_kind);
    SR_STATE_FIELD(io, t->wake_result);
    SR_STATE_FIELD(io, t->wake_result_valid);
    SR_STATE_FIELD(io, t->wakeups);
    SR_STATE_FIELD(io, t->sleeping);
    SR_STATE_FIELD(io, t->exit_status);
    SR_STATE_FIELD(io, t->sp_init);
    SR_STATE_FIELD(io, t->k0_init);
    SR_STATE_FIELD(io, t->gp_init);
    SR_STATE_FIELD(io, t->hle_depth);
    SR_STATE_FIELD(io, t->is_cb_wait);
    SR_STATE_FIELD(io, t->callback_depth);
    SR_STATE_FIELD(io, t->guest_delay);
    SR_STATE_FIELD(io, t->deleted);
    SR_STATE_FIELD(io, t->suspended);
    SR_STATE_FIELD(io, t->wake_cause);
    SR_STATE_FIELD(io, t->ready_place);
    SR_STATE_FIELD(io, t->wait_order);
    SR_STATE_FIELD(io, t->to_back);
    SR_STATE_FIELD(io, t->resources_released);
    SR_STATE_FIELD(io, t->stack_released);
    SR_STATE_FIELD(io, t->module_start);
    SR_STATE_FIELD(io, t->entry_code_pointer);
    SR_STATE_FIELD(io, t->join_waiting);
    SR_STATE_FIELD(io, t->join_result_valid);
    SR_STATE_FIELD(io, t->join_target);
    SR_STATE_FIELD(io, t->join_result);
    SR_STATE_FIELD(io, t->stack_base);
    SR_STATE_FIELD(io, t->stack_size);
    SR_STATE_FIELD(io, t->stack_reservation);
    SR_STATE_FIELD(io, t->stack_in_partition);
    SR_STATE_FIELD(io, t->under);
    SR_STATE_FIELD(io, t->extensions);
    if (!io->failed && (t->extensions < 0 || t->extensions > SCHED_STACK_EXTEND_MAX))
        sr_state_fail(io, "a thread's stack extensions are out of range");
    SR_STATE_FIELD(io, t->import_active);
    SR_STATE_FIELD(io, t->import_nid);
    SR_STATE_FIELD(io, t->pc_stale);
    SR_STATE_FIELD(io, t->yield_switched);
    SR_STATE_FIELD(io, t->has_block_nid);
    SR_STATE_FIELD(io, t->block_nid);
    SR_STATE_FIELD(io, t->block_start_valid);
    SR_STATE_FIELD(io, t->block_start_us);
    SR_STATE_FIELD(io, t->last_import_valid);
    SR_STATE_FIELD(io, t->last_import_nid);
    SR_STATE_FIELD(io, t->last_import_ret);
    SR_STATE_FIELD(io, t->last_import_repeats);
    SR_STATE_FIELD(io, t->vblank_waited);
    SR_STATE_FIELD(io, t->vblank_wait_vcount);
    SR_STATE_FIELD(io, t->park_wait);
    SR_STATE_FIELD(io, t->park_next);
    SR_STATE_FIELD(io, t->park_words);
    SR_STATE_FIELD(io, t->park_deadline);
    SR_STATE_FIELD(io, t->active_wait);
}

/* The record that a thread's call goes on with, once it runs again, is there and its own
 * (sched_finish_parked_wait_block; of a call that is in no block, SR_PARK_VPL_GRANTED, its words name it). */
static int sched_state_wait_ok(const TCB *t) {
    SrWaitHandle handle = t->active_wait;
    if (t->started && t->state != TH_DORMANT) {   /* one that was ended in its wait keeps park_wait */
        const int wait = t->park_wait;
        if (wait == SR_PARK_VPL_GRANTED) {
            if (handle) return 0;
            handle = t->park_words[1];
        }
        if (!handle && (wait == SR_PARK_JOIN || wait == SR_PARK_PIPE || wait == SR_PARK_VPL || wait == SR_PARK_VPL_GRANTED ||
                        wait == SR_PARK_VOLATILE || wait == SR_PARK_MUTEX || wait == SR_PARK_TLSPL))
            return 0;
    }
    const WaitInvocation *w = handle ? sched_wait_find(handle) : NULL;
    return !handle || (w && w->owner == t);
}

/* The wait records, in list order: a thread that ends completes its waiters in that order. */
static void sched_state_walk_waits(SrStateIo *io) {
    uint32_t count = 0u;
    for (WaitInvocation *w = s_wait_invocations; w; w = w->next) count++;
    SR_STATE_FIELD(io, count);
    if (!io->failed && count > MAXTHREADS) sr_state_fail(io, "%u wait records", count);
    if (io->failed) return;
    if (io->loading) {
        while (s_wait_invocations) {
            WaitInvocation *w = s_wait_invocations;
            s_wait_invocations = w->next;
            free(w);
        }
    }
    WaitInvocation **link = &s_wait_invocations;
    for (uint32_t i = 0; i < count && !io->failed; i++) {
        if (io->loading) *link = (WaitInvocation *)calloc(1, sizeof **link);
        WaitInvocation *w = *link;
        if (!w) { sr_state_fail(io, "out of memory"); return; }
        SR_STATE_FIELD(io, w->handle);
        SR_STATE_FIELD(io, w->owner_uid);
        SR_STATE_FIELD(io, w->object);
        SR_STATE_FIELD(io, w->deadline);
        SR_STATE_FIELD(io, w->callback_enabled);
        SR_STATE_FIELD(io, w->result_valid);
        SR_STATE_FIELD(io, w->thread_join);
        SR_STATE_FIELD(io, w->callback_woke);
        SR_STATE_FIELD(io, w->released);
        SR_STATE_FIELD(io, w->released_us);
        SR_STATE_FIELD(io, w->result);
        SR_STATE_FIELD(io, w->state);
        int policy = sched_wait_policy(w);
        SR_STATE_FIELD(io, policy);
        if (io->failed) return;
        if (io->loading) {
            w->owner = tcb_by_uid(w->owner_uid);
            w->detach = sched_wait_policy_of(policy);
        }
        /* No callback runs at a save point, so every record is one its owner is blocked in, or one it is
         * about to block in and holds as a word (SR_PARK_VPL_GRANTED). */
        if (!w->owner || !w->handle || (uint32_t)w->state > SR_WAIT_TERMINAL || (policy != 0) != (w->detach != NULL) ||
            (w->owner->active_wait != w->handle &&
             (w->owner->park_wait != SR_PARK_VPL_GRANTED || w->owner->park_words[1] != w->handle)))
            sr_state_fail(io, "a wait record belongs to no blocked thread");
        link = &w->next;
    }
    for (int i = 0; i < s_ntcb && !io->failed; i++)
        if (!sched_state_wait_ok(&s_tcb[i])) sr_state_fail(io, "a thread waits in a record that is not there");
}

void sched_state_walk(SrStateIo *io) {
    /* The clock's own setting decides guest results: a state goes on under the one it was made
     * with. The host clock's samples and the pacing grid are the host's and start anew. */
    uint64_t slice_us = s_det_slice_us;
    SR_STATE_FIELD(io, slice_us);
    if (!io->failed && slice_us != s_det_slice_us)
        sr_state_fail(io, "SR_DETERMINISTIC_SLICE_US is %llu, the state's is %llu",
                      (unsigned long long)s_det_slice_us, (unsigned long long)slice_us);
    int count = s_ntcb;
    SR_STATE_FIELD(io, count);
    if (!io->failed && (count < 0 || count > MAXTHREADS)) sr_state_fail(io, "%d threads", count);
    if (io->failed) return;
    if (io->loading) {
        for (int i = 0; i < s_ntcb; i++) sched_destroy_thread_coro(&s_tcb[i]);
        memset(s_tcb, 0, sizeof s_tcb);
        s_ntcb = count;
        s_cur = -1;
    }
    for (int i = 0; i < count; i++) sched_state_walk_thread(io, &s_tcb[i]);
    sched_state_walk_waits(io);
    SR_STATE_FIELD(io, s_ready_back);
    SR_STATE_FIELD(io, s_ready_front);
    SR_STATE_FIELD(io, s_wait_order);
    SR_STATE_FIELD(io, s_hold_expiry);
    SR_STATE_FIELD(io, s_interrupts_enabled);
    SR_STATE_FIELD(io, s_dispatch_enabled);
    SR_STATE_FIELD(io, s_dispatch_suspender);
    SR_STATE_FIELD(io, s_vblank_masked_pending);
    SR_STATE_FIELD(io, s_vblank_resume_anchor_pending);
    SR_STATE_FIELD(io, s_pending_interrupts);
    SR_STATE_FIELD(io, s_pending_vblanks);
    SR_STATE_FIELD(io, s_vblank_episodes_served);
    SR_STATE_FIELD(io, s_tick);
    SR_STATE_FIELD(io, s_gp);
    SR_STATE_FIELD(io, s_stack_top);
    SR_STATE_FIELD(io, s_stack_free);
    SR_STATE_FIELD(io, s_stack_free_count);
    SR_STATE_FIELD(io, s_stack_allocator_ready);
    SR_STATE_FIELD(io, g_root_uid);
    SR_STATE_FIELD(io, g_worker_uid);
    SR_STATE_FIELD(io, g_launcher_uid);
    SR_STATE_FIELD(io, s_root_seen);
    SR_STATE_FIELD(io, s_vbl_count);
    SR_STATE_FIELD(io, s_vbl_handler_count);
    SR_STATE_FIELD(io, s_vbl_handler_mark);
    SR_STATE_FIELD(io, s_vbl_last_us);
    SR_STATE_FIELD(io, s_vbl_edge_us);
    SR_STATE_FIELD(io, s_vbl_edge_valid);
    SR_STATE_FIELD(io, s_vbl_delivery_anchor_us);
    SR_STATE_FIELD(io, s_vbl_delivery_anchor_valid);
    SR_STATE_FIELD(io, s_vtime_us);
    SR_STATE_FIELD(io, s_vbl_next_us);
    SR_STATE_FIELD(io, s_vbl_event_period_rem);
    SR_STATE_FIELD(io, s_dispatches_since_time);
    SR_STATE_FIELD(io, s_alarms);
    SR_STATE_FIELD(io, s_alarm_live);
    SR_STATE_FIELD(io, s_alarm_seq);
    if (!io->failed && s_alarm_live > SCHED_ALARM_MAX) sr_state_fail(io, "%u kernel alarms", s_alarm_live);
    SR_STATE_FIELD(io, s_wait_sequence);
    for (const WaitInvocation *w = s_wait_invocations; w && !io->failed; w = w->next)
        if (w->handle > s_wait_sequence) sr_state_fail(io, "a wait record has a handle that a later wait gets too");
    SR_STATE_FIELD(io, s_pause_switch_from_yield);
    if (!io->failed && (s_stack_free_count < 0 || s_stack_free_count > SR_STACK_RANGE_MAX ||
                        s_hold_expiry < -1 || s_hold_expiry >= MAXTHREADS))
        sr_state_fail(io, "a scheduler index is out of range");
}

uint32_t sched_state_threads(SrStateThreadRef *out) {
    _Static_assert(SR_STATE_MAX_THREADS >= MAXTHREADS, "every thread must fit a direct state");
    uint32_t n = 0u;
    for (int i = 0; i < s_ntcb; i++) {
        TCB *t = &s_tcb[i];
        if (t->deleted) continue;
        out[n].uid = t->uid;
        out[n].cpu = &t->saved;
        out[n].has_frames = t->started && t->state != TH_DORMANT;
        out[n].in_import = t->import_active != 0;
        out[n].nid = t->import_nid;
        out[n].wait = (SrParkWait)t->park_wait;
        n++;
    }
    return n;
}

SrResumeStatus sched_state_park(uint32_t uid, SrStateThreadPark *out, const char **why_out) {
    TCB *t = tcb_by_uid(uid);
    memset(out, 0, sizeof *out);
    *why_out = "";
    if (t != NULL && t->resume_pending) {
        /* Restored and not run yet: its frames are still the ones it was given. */
        out->pending = t->resume_frames;
        out->pending_count = t->resume_count;
        return SR_RESUME_OK;
    }
    if (t == NULL || !t->started || t->coro == NULL || t->state == TH_DORMANT ||
        (int)(t - s_tcb) == s_cur || !t->import_active)
        return sched_resume_switched_out(uid, &out->stack, why_out);
    out->stack = &t->aot_return_boundary_stack;
    out->in_import = 1;
    out->nid = t->import_nid;
    out->wait = (SrParkWait)t->park_wait;
    return SR_RESUME_OK;
}

int sched_state_attach(uint32_t uid, const SrResumeFrame *frames, uint32_t count) {
    TCB *t = tcb_by_uid(uid);
    if (t == NULL || !t->started || t->state == TH_DORMANT || t->coro != NULL || count == 0u) return 0;
    t->resume_frames = (SrResumeFrame *)malloc(count * sizeof *frames);
    t->coro = t->resume_frames ? sr_coro_create(coro_body, t, SR_GUEST_CORO_STACK_SIZE) : NULL;
    if (t->coro == NULL) return 0;
    memcpy(t->resume_frames, frames, count * sizeof *frames);
    t->resume_count = count;
    t->resume_pending = 1;
    sr_host_stack_window_clear();   /* as sched_run does for a stack it makes */
    return 1;
}

/* PSP scheduling is strict-priority preemptive: the moment a higher-priority thread becomes
 * ready (e.g. sceKernelStartThread starts one), it runs instead of the current thread. Without
 * this, a low-priority boot thread that starts a high-priority worker and busy-waits on its
 * output would never let the worker run. Call after any op that readies a thread.
 *
 * #70 slice C: a thread also becomes ready when its own deadline passes, with nobody calling
 * anything. Noticed only inside pick_next(), which runs on the scheduler coroutine, that
 * expiry would be invisible to the scan below -- the check that actually takes the CPU away --
 * and a stronger-priority thread whose delay came due would wait for the weaker runner to
 * yield or block. Promote first, then apply the unchanged strict-priority rule.
 *
 * This stays a boundary-triggered check, not continuous preemption: the caller decides when
 * a scheduler/interrupt boundary is reached, and the interrupt-disabled / dispatch-disabled
 * gate above still defers the whole thing to the next eligible one. */
void sched_preempt(void) {
    if (s_cur < 0 || !s_interrupts_enabled || !s_dispatch_enabled) {
#ifdef SR_SCHED_LIVENESS_TEST
        SCHED_LIVENESS_NOTE(SR_SCHED_LIVENESS_PREEMPT, s_cur, 0u);
#endif
        return;
    }
    sched_promote_expired_waits();
    TCB *cur = &s_tcb[s_cur];
    const int best = sched_ready_head(-1);
    if (best >= 0 && (s_tcb[best].priority < cur->priority ||
        (cur->to_back && s_tcb[best].priority == cur->priority && s_tcb[best].ready_place < cur->ready_place))) {
#ifdef SR_SCHED_LIVENESS_TEST
        SCHED_LIVENESS_NOTE(SR_SCHED_LIVENESS_PREEMPT, best, 0u);
#endif
        memcpy(&cur->saved, s_cpu, sizeof(CpuState));
        sched_ready_at_front(cur);
        switch_to_scheduler();
    }
#ifdef SR_SCHED_LIVENESS_TEST
    else {
        SCHED_LIVENESS_NOTE(SR_SCHED_LIVENESS_PREEMPT, s_cur, 0u);
    }
#endif
}

/* The timer's interrupt edge inside a long HLE call (#1296). Guest code reaches sr_yield at its
 * SR_YIELD points, but a call into the runtime has none, so the deadline the timer met would wait
 * for the call to return: a GE list ran its priority-40 caller for up to 120 ms with the
 * priority-16 sound thread due. The call polls sr_preempt_due between units of work and comes
 * here, and the stronger thread runs under the strict-priority rule. The caller keeps its host
 * stack, as in any HLE wait, so it only has to leave what it owns as another thread may find it.
 * Interrupts stay latched until a scheduler boundary, as they do during the call.
 *
 * With interrupts or dispatch disabled, or no thread running, the switch stays deferred like any
 * other. The deadline is then left spent, not re-published: it would fire again at once, on every
 * command of the call, and the next boundary publishes it anyway. */
void sched_preempt_point(void) {
    atomic_store_explicit(&sr_preempt_due, 0, memory_order_relaxed);
    if (s_cur < 0 || !s_interrupts_enabled || !s_dispatch_enabled) return;
    sched_preempt_timer_spend();
    scheduler_progress_time();
    sched_preempt();
    sched_preempt_timer_arm();
}

/* Diagnostic switches read on every block, delay or scheduler pass. The environment is
 * fixed once the process starts, and an uncached getenv takes the C runtime's environment
 * lock and compares the name against every variable (#1296), so each is read once. */
static int sched_env_switch(int *cached, const char *name) {
    if (*cached < 0) *cached = getenv(name) != NULL;
    return *cached;
}

static int sched_delaylog_on(void) {
    static int enabled = -1;
    return sched_env_switch(&enabled, "SR_DELAYLOG");
}

/* Thread sleep and wakeup lines (DEBUG_SLEEP, DEBUG_SLEEP_CB, DEBUG_WAKEUP): a guest can make
 * those calls every frame, so they report under SR_WAKELOG like the HLE sleep and wakeup calls
 * (hle_wakelog_on). */
static int sched_wakelog_on(void) {
    static int enabled = -1;
    return sched_env_switch(&enabled, "SR_WAKELOG");
}

static int sched_blocklog_on(void) {
    static int enabled = -1;
    return sched_env_switch(&enabled, "SR_BLOCKLOG");
}

/* Every path that parks a thread in TH_WAIT_DELAY or TH_WAIT_OBJ notes the block here, for
 * the flight recorder's thread snapshot: the import the thread is inside (none when it
 * blocks outside any import, never a stale NID) and the virtual time its wait began. A wait
 * inside a recorded service call (#5330) is a record of that call; obj is what it waits on, 0
 * for a delay. */
static void sched_note_block(TCB *t, uint32_t obj) {
    t->wait_order = ++s_wait_order;
    t->to_back = 0;
    t->has_block_nid = sr_import_active != 0;
    t->block_nid = sr_import_active ? sr_import_nid : 0u;
    t->block_start_us = s_vtime_us;
    t->block_start_valid = 1;
    t->wake_cause = SCHED_WAKE_NONE;   /* the cause of an earlier wait is not this one's */
    if (sr_service_call.id != 0u) sr_flight_service_wait(&sr_service_call, obj);
}

/* The other end of sched_note_block, on the thread itself once it runs again: its wait inside a
 * recorded service call is over. With no coroutine to switch to (a white-box fixture) the
 * thread is still parked here, and nothing has ended. */
static void sched_note_unblock(TCB *t) {
    if (sr_service_call.id == 0u || t->state != TH_RUNNING) return;
    sr_flight_service_wait_end(&sr_service_call,
                               t->wake_cause == SCHED_WAKE_SIGNAL    ? SR_FLIGHT_SERVICE_SIGNALLED
                               : t->wake_cause == SCHED_WAKE_TIMEOUT ? SR_FLIGHT_SERVICE_DEADLINE
                                                                     : SR_FLIGHT_SERVICE_RESUMED,
                               s_vtime_us - t->block_start_us);
}

void sched_delay_current(uint64_t usec) {
    if (s_cur < 0) return;
    TCB *t = &s_tcb[s_cur];
    uint64_t duration = usec ? usec : 1u;
    vtime_refresh();
    uint64_t wake = scheduler_deadline_after(duration);
    if (sched_delaylog_on())
        fprintf(stderr, "DELAY uid=0x%x entry=0x%08x usec=%llu (%.1fs) wake=%llu\n",
                t->uid, t->entry, (unsigned long long)usec,
                (double)usec / 1e6, (unsigned long long)wake);
    if (usec > 2000000u && sched_delaylog_on())   /* > 2s: catch a bogus huge delay */
        fprintf(stderr, "BIG DELAY uid=0x%x entry=0x%08x usec=%llu (%.1fs)\n",
                t->uid, t->entry, (unsigned long long)usec, (double)usec / 1e6);
    memcpy(&t->saved, s_cpu, sizeof(CpuState));
    SCHED_LIVENESS_NOTE(SR_SCHED_LIVENESS_BLOCK, s_cur, 0u);
    SR_FLIGHT_RECORD_CLASS(SR_FLIGHT_CLASS_SCHED, SR_FLIGHT_KIND_SCHED_BLOCK, t->uid, t->uid, 0u, 0u);
    sched_note_block(t, 0u);
    t->state = TH_WAIT_DELAY;
    /* Real microseconds of virtual time; any positive delay yields at least once. */
    t->wake = wake;
    switch_to_scheduler();
    sched_note_unblock(t);
}

/* A delay wait whose block always hands the CPU to another ready thread, of any priority, before
 * the waiter can resume. A 1 us deadline can be over already at the decision the block causes:
 * on the virtual clock when that dispatch is charged a quantum (scheduler_keep_time_at_dispatch),
 * on the paced clock when the host microsecond turns over before the scheduler samples it. The
 * waiter, promoted in that same decision, would win it again at its own priority, so a
 * lower-priority thread the caller waits for would not run. The hold covers that one decision's
 * promotion only; from the next one on the wait ends at its deadline as sched_delay_current's.
 * With no other thread ready, the waiter resumes at the next decision, after the idle path has
 * found its deadline due or gone to it. Ace's load skip
 * (nk_ace_load_skip_wait, ENHANCEMENT_CONTRACT.md section 11.3.10) promises that ready threads of
 * any priority run while it blocks; sceKernelDelayThread keeps sched_delay_current. */
void sched_delay_current_dispatching(uint64_t usec) {
    if (s_cur < 0) return;
    s_hold_expiry = s_cur;
    sched_delay_current(usec);
}

/* The delay of sceKernelDelayThread[CB] itself, which sceKernelReleaseWaitThread may end early
 * (sched_release_thread_delay). A delay the runtime takes inside another call (a GE, audio or
 * codec wait) uses sched_delay_current and is not released. Returns 1 with the release result
 * when the delay was ended that way, 0 when it ran its course. */
int sched_delay_thread_current(uint64_t usec, uint32_t *result_out) {
    if (s_cur < 0) return 0;
    s_tcb[s_cur].wake_result_valid = 0;   /* only a release of this delay is answered */
    s_tcb[s_cur].guest_delay = 1;
    /* The rest is sched_finish_parked_wait's too, or the handler's own (sched_park_next_block). */
    s_tcb[s_cur].park_wait = s_tcb[s_cur].park_next ? s_tcb[s_cur].park_next : SR_PARK_DELAY;
    s_tcb[s_cur].park_next = SR_PARK_NONE;
    sched_delay_current(usec);
    if (s_cur < 0) return 0;
    s_tcb[s_cur].park_wait = SR_PARK_NONE;
    s_tcb[s_cur].guest_delay = 0;
    return sched_take_wake_result(result_out);
}

/* sceKernelReleaseWaitThread on a thread in sceKernelDelayThread[CB]: the delay ends now and the
 * thread's call returns `result`. PPSSPP-derived, not PSP-measured: hrydgard/ppsspp
 * 3bc60270eae3069f13dfbfdb7292a7e1375de6f6, Core/HLE/sceKernelThread.cpp,
 * sceKernelReleaseWaitThread resumes a WAITTYPE_DELAY wait with SCE_KERNEL_ERROR_RELEASE_WAIT
 * (it refuses only its own HLE-internal delays and the start_module wait). Returns 1 when such a
 * delay was ended. */
int sched_release_thread_delay(uint32_t thread_uid, uint32_t result) {
    TCB *t = tcb_by_uid(thread_uid);
    if (!t || t->deleted || t->state != TH_WAIT_DELAY || !t->guest_delay) return 0;
    t->wake_result = result;
    t->wake_result_valid = 1;
    t->wake_cause = SCHED_WAKE_SIGNAL;
    sched_ready_at_back(t);
    SR_FLIGHT_RECORD_CLASS(SR_FLIGHT_CLASS_SCHED, SR_FLIGHT_KIND_SCHED_WAKE,
                           s_cur >= 0 && s_cur < s_ntcb ? s_tcb[s_cur].uid : 0u, t->uid, 0u, 1u);
    return 1;
}

void sched_block_on(uint32_t obj) {
    if (s_cur < 0) return;
    TCB *t = &s_tcb[s_cur];
    if (sched_blocklog_on()) fprintf(stderr, "BLOCK: uid 0x%x on obj 0x%x (pc=0x%x ra=0x%x)\n", t->uid, obj, s_cpu->pc, s_cpu->r[31]);
    memcpy(&t->saved, s_cpu, sizeof(CpuState));
    SCHED_LIVENESS_NOTE(SR_SCHED_LIVENESS_BLOCK, s_cur, obj);
    SR_FLIGHT_RECORD_CLASS(SR_FLIGHT_CLASS_SCHED, SR_FLIGHT_KIND_SCHED_BLOCK, t->uid, t->uid, obj, 0u);
    sched_note_block(t, obj);
    t->state = TH_WAIT_OBJ;
    t->wait_obj = obj;
    t->wait_kind = t->pending_wait_kind;
    t->pending_wait_kind = 0;
    t->wake_result_valid = 0;
    t->wake = SCHED_WAIT_FOREVER;     /* infinite: only sched_wake releases it */
    /* A display wait has only its VCOUNT to note after this block and to answer 0, so a direct
     * save state can finish it from data (sched_finish_parked_wait). */
    t->park_wait = obj == VBLANK_WAIT_OBJ ? SR_PARK_VBLANK : t->park_next;
    t->park_next = SR_PARK_NONE;
    switch_to_scheduler();
    t->park_wait = SR_PARK_NONE;
    sched_note_unblock(t);
}

/* What a timed block answers once the thread is back. */
static int sched_block_timed_out(TCB *t) {
    vtime_refresh();
    sched_note_unblock(t);
    /* The outcome was recorded when the wait was released: a deadline promotion is a
     * timeout, a signal/cancel/delete/release is not, however late this thread resumes
     * (it may sit READY behind a stronger thread, or suspended).  A release the scheduler
     * did not classify (a callback wake) keeps the clock test. */
    int cause = t->wake_cause;
    t->wake_cause = SCHED_WAKE_NONE;
    if (cause == SCHED_WAKE_TIMEOUT) return 1;
    if (cause == SCHED_WAKE_SIGNAL) return 0;
    return s_vtime_us >= t->park_deadline;
}

/* Block on obj, but also wake after usec of virtual time (a timed sema/event wait). Returns 1
 * if it timed out (the deadline passed), 0 if it was woken by a signal. */
int sched_block_on_timeout(uint32_t obj, uint32_t usec) {
    if (s_cur < 0) return 1;
    TCB *t = &s_tcb[s_cur];
    vtime_refresh();
    uint64_t deadline = scheduler_deadline_after(usec ? usec : 1u);
    memcpy(&t->saved, s_cpu, sizeof(CpuState));
    SCHED_LIVENESS_NOTE(SR_SCHED_LIVENESS_BLOCK, s_cur, obj);
    SR_FLIGHT_RECORD_CLASS(SR_FLIGHT_CLASS_SCHED, SR_FLIGHT_KIND_SCHED_BLOCK, t->uid, t->uid, obj, 0u);
    sched_note_block(t, obj);
    t->state = TH_WAIT_OBJ;
    t->wait_obj = obj;
    t->wait_kind = t->pending_wait_kind;
    t->pending_wait_kind = 0;
    t->wake_result_valid = 0;
    t->wake = t->park_deadline = deadline;
    t->wake_cause = SCHED_WAKE_NONE;
    t->park_wait = t->park_next;
    t->park_next = SR_PARK_NONE;
    switch_to_scheduler();
    t->park_wait = SR_PARK_NONE;
    return sched_block_timed_out(t);
}

static WaitInvocation *sched_wait_find(SrWaitHandle handle) {
    for (WaitInvocation *w = s_wait_invocations; w; w = w->next)
        if (w->handle == handle) return w;
    return NULL;
}

SrWaitHandle sched_wait_begin(uint32_t object, uint64_t deadline,
                              int callback_enabled, SrWaitDetach detach) {
    if (s_cur < 0 || s_tcb[s_cur].deleted || s_wait_sequence == UINT64_MAX)
        return 0u;
    WaitInvocation *w = (WaitInvocation *)calloc(1, sizeof(*w));
    if (!w) return 0u;
    w->handle = ++s_wait_sequence;
    w->owner = &s_tcb[s_cur];
    w->owner_uid = w->owner->uid;
    w->object = object;
    w->deadline = deadline;
    w->callback_enabled = callback_enabled;
    w->state = SR_WAIT_EXECUTING;
    w->detach = detach;
    w->next = s_wait_invocations;
    s_wait_invocations = w;
    return w->handle;
}

SrWaitHandle sched_wait_begin_join(uint32_t target, uint64_t deadline,
                                    int callback_enabled) {
    SrWaitHandle handle = sched_wait_begin(target, deadline, callback_enabled, NULL);
    WaitInvocation *w = sched_wait_find(handle);
    if (w) w->thread_join = 1;
    return handle;
}

int sched_wait_complete(SrWaitHandle handle, uint32_t result) {
    WaitInvocation *w = sched_wait_find(handle);
    if (!w || w->result_valid || w->state == SR_WAIT_TERMINAL ||
        w->owner->deleted || w->owner->uid != w->owner_uid) return 0;
    w->result = result;
    w->result_valid = 1;
    w->state = SR_WAIT_TERMINAL;
    /* A completed callback parent retains its result without waking a child. */
    if (w->owner->active_wait == handle)
        (void)sched_wake_one_object_waiter(w->object, w->owner_uid);
    return 1;
}

int sched_wait_state(SrWaitHandle handle, SrWaitState *state, uint32_t *owner) {
    WaitInvocation *w = sched_wait_find(handle);
    if (!w || w->owner->deleted || w->owner->uid != w->owner_uid) return 0;
    if (state) *state = w->state;
    if (owner) *owner = w->owner_uid;
    return 1;
}

static void sched_wait_record_wake(TCB *owner, int terminal, uint32_t result) {
    WaitInvocation *w = sched_wait_find(owner->active_wait);
    if (!w || w->owner != owner) return;
    w->released = 1;
    w->released_us = s_vtime_us;
    if (terminal && !w->result_valid) {
        w->result = result;
        w->result_valid = 1;
    }
    w->state = w->result_valid ? SR_WAIT_TERMINAL : SR_WAIT_NOTIFIED;
}

int sched_wait_notify(SrWaitHandle handle) {
    WaitInvocation *w = sched_wait_find(handle);
    if (!w || w->state != SR_WAIT_BLOCKED || w->owner->active_wait != handle ||
        w->owner->uid != w->owner_uid || w->owner->deleted) return 0;
    return sched_wake_one_object_waiter(w->object, w->owner_uid);
}

int sched_wait_block(SrWaitHandle handle, uint32_t remaining, int timed) {
    WaitInvocation *w = sched_wait_find(handle);
    if (!w || s_cur < 0 || w->owner != &s_tcb[s_cur] ||
        w->owner->active_wait || w->owner->uid != w->owner_uid) abort();
    if (w->result_valid) {
        s_tcb[s_cur].park_next = SR_PARK_NONE;   /* the block it named does not happen */
        return 0;
    }
    TCB *owner = w->owner;
    owner->active_wait = handle;
    owner->is_cb_wait = w->callback_enabled;
    w->callback_woke = 0;
    w->state = SR_WAIT_BLOCKED;
    int expired = 0;
    if (timed) expired = sched_block_on_timeout(w->object, remaining);
    else sched_block_on(w->object);
    sched_wait_block_ended(w);
    return expired;
}

/* No callbacks execute between block return and outcome capture. The
 * existing thread result slot is transport, not durable invocation storage. */
static void sched_wait_block_ended(WaitInvocation *w) {
    TCB *owner = w->owner;
    uint32_t result = 0;
    if (sched_take_wake_result(&result) && !w->result_valid) {
        w->result = result;
        w->result_valid = 1;
    }
    owner->active_wait = 0u;
    owner->is_cb_wait = 0;
    w->state = w->result_valid ? SR_WAIT_TERMINAL : SR_WAIT_EXECUTING;
    /* A callback ended the block and the wait was completed before this thread ran again: the
     * callback was due first, so it runs before the caller sees the result. A PSP does so for
     * sceKernelWaitSemaCB (pspautotests tests/threads/callbacks/combos.expected, "Notify, then
     * signal"); the calls that wait here have no recording of that order. */
    if (w->callback_woke && w->result_valid && sr_thread_has_pending_callbacks(owner->uid))
        sr_thread_dispatch_callbacks();
}

void sched_wait_callback(SrWaitHandle handle, int active) {
    WaitInvocation *w = sched_wait_find(handle);
    if (!w || s_cur < 0 || w->owner != &s_tcb[s_cur] || w->owner->active_wait)
        abort();
    if (!w->result_valid) w->state = active ? SR_WAIT_CALLBACK : SR_WAIT_EXECUTING;
}

/* What was left of a timed wait when its last block ended: for a callback, the object or the timeout. A
 * callback that then runs, or the time until this thread runs again, costs nothing of it. Before any
 * block, what is left now. */
uint32_t sched_wait_time_left(SrWaitHandle handle) {
    const WaitInvocation *w = sched_wait_find(handle);
    if (!w) return 0u;
    const uint64_t at = w->released ? w->released_us : s_vtime_us;
    return at < w->deadline ? (uint32_t)(w->deadline - at) : 0u;
}

/* Whether the thread waits in the callback form of sceKernelWaitThreadEnd. */
int sched_thread_waits_cb_join(uint32_t uid) {
    const TCB *t = tcb_by_uid(resolve_thread_uid(uid));
    const WaitInvocation *w = t && t->state == TH_WAIT_OBJ ? sched_wait_find(t->active_wait) : NULL;
    return w && w->thread_join && w->callback_enabled;
}

int sched_wait_take_result(SrWaitHandle handle, uint32_t *result) {
    WaitInvocation *w = sched_wait_find(handle);
    if (!w || s_cur < 0 || w->owner != &s_tcb[s_cur] || !w->result_valid) return 0;
    if (result) *result = w->result;
    w->result_valid = 0;
    w->state = SR_WAIT_EXECUTING;
    return 1;
}

int sched_wait_finish(SrWaitHandle handle) {
    WaitInvocation **link = &s_wait_invocations;
    while (*link && (*link)->handle != handle) link = &(*link)->next;
    if (!*link) return 0;
    WaitInvocation *w = *link;
    *link = w->next; /* nonconsumable before calling object policy */
    if (w->owner->active_wait == handle) w->owner->active_wait = 0u;
    int notified = w->detach ? w->detach(handle, w->object) : 0;
    free(w);
    return notified;
}

static void sched_wait_abandon_owner(TCB *owner) {
    /* Invalidate every nesting level before any detach hook selects successors. */
    for (WaitInvocation *w = s_wait_invocations; w; w = w->next)
        if (w->owner == owner) w->state = SR_WAIT_TERMINAL;
    for (;;) {
        WaitInvocation *w = s_wait_invocations;
        while (w && w->owner != owner) w = w->next;
        if (!w) break;
        sched_wait_finish(w->handle);
    }
    owner->active_wait = 0u;
}

/* LoadExec ends one guest scheduler world while the host process and its outer
 * coroutine continue. Unlike sched_init (which is process-start-only), this
 * path first releases every TCB-owned resource and host fiber, then rebuilds
 * only the scheduler state that belongs to the guest program. Call it after
 * sched_run has returned to the scheduler's host coroutine. */
int sched_reset_for_loadexec(void) {
    if (!s_sched_coro || sr_coro_current() != s_sched_coro) {
        fprintf(stderr, "SCHED_LOAD_EXEC_RESET_CONTEXT_REFUSED: scheduler reset requested "
                        "while a guest coroutine is current\n");
        return 0;
    }

    for (int i = 0; i < s_ntcb; i++) {
        TCB *t = &s_tcb[i];
        sched_release_thread_resources(t);
        sched_destroy_thread_coro(t);
        sr_aot_return_boundary_stack_destroy(&t->aot_return_boundary_stack);
    }
    /* Every wait is owned by one of the TCBs above. Keep teardown fail-closed
     * if an invariant violation left an orphaned invocation behind. */
    while (s_wait_invocations) {
        fprintf(stderr, "SCHED_LOAD_EXEC_ORPHAN_WAIT_SYNTHETIC: retiring wait handle=%llu "
                        "during process reset\n",
                (unsigned long long)s_wait_invocations->handle);
        (void)sched_wait_finish(s_wait_invocations->handle);
    }

    sr_aot_return_boundaries_reset();
    memset(s_tcb, 0, sizeof(s_tcb));
    s_ntcb = 0;
    s_cur = s_interrupted = -1;
    s_ready_back = s_ready_front = 0;
    s_wait_order = 0;
    s_hold_expiry = -1;
    s_watchdog_spin_observations = 0;
    s_root_seen = 0;
    g_root_uid = SR_ROLE_UID_NONE;
    g_worker_uid = SR_ROLE_UID_NONE;
    g_launcher_uid = SR_ROLE_UID_NONE;
    s_tick = 0;
    s_gp = 0u;
    s_guest_reset_requested = 0;
    sched_transfer_reset();
    sched_auto_load_reset();
    s_sched_coro = sr_coro_main();
    sr_dispatch_host_stack_remaining = sr_coro_stack_remaining;
    sr_dispatch_host_stack_top = sr_coro_stack_top;
    sr_sched_on = 1;
    s_interrupts_enabled = 1;
    s_dispatch_enabled = 1;
    s_pending_interrupts = 0;
    s_servicing_interrupts = 0;
    s_vblank_masked_pending = 0;
    atomic_store_explicit(&sr_timeslice, TIMESLICE, memory_order_relaxed);
    s_pause_requested = 0;
    s_pause_active = 0;
    s_pause_source = SR_PAUSE_SRC_USER;
    s_pause_request_ns = 0u;
    s_pause_requested_duration_ms = 0u;
    s_pause_script_timed = 0;
    s_pause_total_ns = 0u;
    s_pause_count = 0u;
    sched_away_clear();
    /* The guest clock (s_vtime_us, s_clock_epoch_ns) goes on in the next program, so s_away_floor_ns
     * does too: a period reported after the reset takes back no clock read before it (#4719).
     * s_away_pending_ns stays as well: the next program's first pause boundary takes out the time
     * still owed, which the next clock read would otherwise count as guest time (#5426). */
    s_pause_exit_reason = SR_PAUSE_EXIT_NONE;
    memset(s_pause_refusal_reported, 0, sizeof(s_pause_refusal_reported));
    s_pause_clock_regression_reported = 0;
#ifdef SR_SCHED_LIVENESS_TEST
    sched_liveness_reset();
#endif
    stack_ranges_reset();
    sched_alarm_reset();
    return 1;
}

void sched_set_guest_process_gp(uint32_t gp) {
    s_gp = gp;
    if (s_cpu) s_cpu->r[28] = gp;
}

/* The module-start thread's parameters. Until a module record says otherwise they are the
 * runtime's historical root-thread values: priority 32, the default stack, attribute 0, no name
 * and the driver-seeded $gp. */
static int s_module_start_priority = 32;
static uint32_t s_module_start_stack_size = 0u;
static uint32_t s_module_start_attr = 0u;
static const char *s_module_start_name = NULL;
static uint32_t s_module_start_gp = 0u;

void sched_set_module_start_thread(int priority, uint32_t stack_size, uint32_t attr,
                                   const char *name, uint32_t gp) {
    s_module_start_priority = priority;
    s_module_start_stack_size = stack_size;
    s_module_start_attr = attr;
    s_module_start_name = name;
    s_module_start_gp = gp;
}

void sched_wait_cancel_object(uint32_t object, uint32_t result) {
    for (WaitInvocation *w = s_wait_invocations; w; w = w->next) {
        if (w->object != object) continue;
        if (!w->result_valid) { w->result = result; w->result_valid = 1; }
        w->state = SR_WAIT_TERMINAL;
    }
    /* A callback-parked parent cannot wake its unrelated inner wait. */
    for (TCB *t = NULL; (t = sched_next_waiter(object, t)) != NULL; ) {
        const WaitInvocation *w = sched_wait_find(t->active_wait);
        if (w && w->object == object) (void)sched_wake_one_object_waiter(object, t->uid);
    }
}

/* WaitThreadEnd uses the same scheduler object-wait primitive as semaphores
 * and event flags.  Marking a waiter explicitly lets a target that is deleted
 * before the waiter resumes deliver its exit result without keeping the kernel
 * object queryable after deletion. */
void sched_set_current_join_target(uint32_t uid) {
    if (s_cur < 0) return;
    TCB *t = &s_tcb[s_cur];
    t->join_target = uid;
    t->join_waiting = 1;
    t->join_result_valid = 0;
}

void sched_clear_current_join_target(void) {
    if (s_cur < 0) return;
    TCB *t = &s_tcb[s_cur];
    t->join_waiting = 0;
    t->join_target = 0;
    t->join_result_valid = 0;
}

int sched_take_current_join_result(uint32_t uid, uint32_t *result_out) {
    if (s_cur < 0 || !result_out) return 0;
    TCB *t = &s_tcb[s_cur];
    if (!t->join_result_valid || t->join_target != uid) return 0;
    *result_out = t->join_result;
    t->join_result_valid = 0;
    t->join_target = 0;
    t->join_waiting = 0;
    return 1;
}

static void sched_wake_thread_joiners(uint32_t uid, uint32_t result) {
    /* In the order the joins began; a handle is never reused, and grows. */
    for (SrWaitHandle after = 0u;;) {
        WaitInvocation *w = NULL;
        for (WaitInvocation *k = s_wait_invocations; k; k = k->next)
            if (k->thread_join && k->object == uid && k->handle > after &&
                (!w || k->handle < w->handle)) w = k;
        if (!w) break;
        after = w->handle;
        if (sched_wait_complete(w->handle, result) &&
            w->owner->active_wait == w->handle) {
            TCB *waiter = w->owner;
            waiter->wait_obj = 0u;
            waiter->wake = 0u;
            waiter->wait_kind = waiter->pending_wait_kind = 0;
            waiter->wake_result_valid = waiter->is_cb_wait = 0;
        }
    }
    /* Legacy scheduler fixtures use the thread latch; production joins above
     * have one durable result per invocation, not per TCB. */
    for (int i = 0; i < s_ntcb; i++) {
        TCB *waiter = &s_tcb[i];
        if (waiter->deleted || waiter->state != TH_WAIT_OBJ ||
            !waiter->join_waiting || waiter->join_target != uid)
            continue;
        waiter->join_result = result;
        waiter->join_result_valid = 1;
        waiter->join_waiting = 0;
        waiter->wake_cause = SCHED_WAKE_SIGNAL;
        sched_ready_at_back(waiter);
#ifdef SR_SCHED_LIVENESS_TEST
        sched_liveness_record_wake(uid, 1u);
#endif
        waiter->wait_obj = 0;
        waiter->wake = 0;
        waiter->wait_kind = 0;
        waiter->pending_wait_kind = 0;
        waiter->wake_result_valid = 0;
        waiter->is_cb_wait = 0;
    }
}

void sched_wake(uint32_t obj) {
#ifdef SR_SCHED_LIVENESS_TEST
    int readied = 0;
#endif
    for (TCB *t = NULL; (t = sched_next_waiter(obj, t)) != NULL; ) {
        sched_wait_record_wake(t, 0, 0u);
        t->wake_cause = SCHED_WAKE_SIGNAL;
        sched_ready_at_back(t);
        SR_FLIGHT_RECORD_CLASS(SR_FLIGHT_CLASS_SCHED, SR_FLIGHT_KIND_SCHED_WAKE,
                                s_cur >= 0 && s_cur < s_ntcb ? s_tcb[s_cur].uid : 0u,
                                t->uid, obj, 1u);
#ifdef SR_SCHED_LIVENESS_TEST
        readied++;
#endif
    }
#ifdef SR_SCHED_LIVENESS_TEST
    sched_liveness_record_wake(obj, (uint64_t)readied);
#endif
}

/* Measured on a PSP-3000, firmware 6.61 (PSP-B2-01, docs/HARDWARE_ORACLE.md): a
 * cancelled waiter leaves its wait with a kernel
 * result instead of the object being satisfied -- WAIT_CANCEL (0x800201A9) from
 * CancelSema/CancelEventFlag/CancelReceiveMbx, WAIT_DELETE (0x800201B5) from
 * deleting the waited object, WAIT_RELEASE (0x800201AA) from ReleaseWaitThread.
 * The waiters themselves poll this after sched_block_on(); an untimed block has
 * no other way to distinguish "woken" from "cancelled". The result is stored
 * on each readied waiter, so several waiters all observe it and no other
 * thread can consume it. */
void sched_wake_with_result(uint32_t obj, uint32_t result) {
#ifdef SR_SCHED_LIVENESS_TEST
    int readied = 0;
#endif
    for (TCB *w = NULL; (w = sched_next_waiter(obj, w)) != NULL; ) {
        sched_wait_record_wake(w, 1, result);
        w->wake_result = result;
        w->wake_result_valid = 1;
        w->wake_cause = SCHED_WAKE_SIGNAL;
        sched_ready_at_back(w);
#ifdef SR_SCHED_LIVENESS_TEST
        readied++;
#endif
    }
#ifdef SR_SCHED_LIVENESS_TEST
    sched_liveness_record_wake(obj, (uint64_t)readied);
#endif
}

int sched_take_wake_result(uint32_t *result_out) {
    /* Measured (PSP-B2-01 / PSP-B3-01): wake results are kernel error
     * codes (0x800201A9/0x800201AA/0x800201B5) whose high bit is set, so they
     * are negative as a signed int. Returning the code directly with a -1
     * sentinel misclassifies every real wake as "none". Report presence
     * separately and hand the code out-of-band. */
    if (s_cur < 0) return 0;
    TCB *self = &s_tcb[s_cur];
    int valid = self->wake_result_valid;
    self->wake_result_valid = 0;
    if (valid && result_out) *result_out = self->wake_result;
    return valid;
}

int sched_wake_one_object_waiter(uint32_t obj, uint32_t thread_uid) {
    TCB *t = tcb_by_uid(thread_uid);
    if (t && !t->deleted && t->state == TH_WAIT_OBJ && t->wait_obj == obj) {
        sched_wait_record_wake(t, 0, 0u);
        t->wake_cause = SCHED_WAKE_SIGNAL;
        sched_ready_at_back(t);
#ifdef SR_SCHED_LIVENESS_TEST
        sched_liveness_record_wake(obj, 1u);
#endif
        return 1;
    }
    return 0;
}

/* Number of threads currently blocked on obj. Measured (PSP-B2-01):
 * CancelSema / CancelEventFlag report this count to the caller. */
int sched_count_waiters(uint32_t obj) {
    int n = 0;
    for (int i = 0; i < s_ntcb; i++)
        if (!s_tcb[i].deleted && s_tcb[i].state == TH_WAIT_OBJ && s_tcb[i].wait_obj == obj)
            n++;
    return n;
}

/* Measured (PSP-B3-01): ReleaseWaitThread readies one blocked thread and
 * hands it WAIT_RELEASE as its wait result. The target must be in an object
 * wait; anything else (running, dormant, deleted, delay) reports no waiter.
 * A thread in SleepThread[CB] waits on its own uid: the release ends its sleep
 * too, so it leaves the sleep loop and returns the result (sched_thread_sleep).
 * The measured cell is a semaphore waiter; a sleeper takes the same result. */
int sched_wake_one_object_waiter_with_result(uint32_t thread_uid, uint32_t result) {
    TCB *t = tcb_by_uid(thread_uid);
    if (t && !t->deleted && t->state == TH_WAIT_OBJ) {
        sched_wait_record_wake(t, 1, result);
        t->wake_result = result;
        t->wake_result_valid = 1;
        t->wake_cause = SCHED_WAKE_SIGNAL;
        if (t->sleeping && t->wait_obj == t->uid) t->sleeping = 0;
        sched_ready_at_back(t);
#ifdef SR_SCHED_LIVENESS_TEST
        sched_liveness_record_wake(t->wait_obj, 1u);
#endif
        return 1;
    }
    return 0;
}

/* The same, but only for a thread parked on `obj` itself: a CB waiter that is still queued on a pool can
 * be parked on another object from inside its callback, and that wait is not the pool's to end. */
int sched_wake_waiter_of_object_with_result(uint32_t obj, uint32_t thread_uid, uint32_t result) {
    const TCB *t = tcb_by_uid(thread_uid);
    return t && t->wait_obj == obj && sched_wake_one_object_waiter_with_result(thread_uid, result);
}

uint64_t sched_vtime_us(void) {
    return s_vtime_us;
}

uint64_t sched_vtime_deadline_after(uint64_t delta) {
    return scheduler_deadline_after(delta);
}

void sched_vtime_refresh(void) {
    vtime_refresh();
}

/* The display controller has 286 horizontal sync positions per 59.94-Hz frame.
 * Keep its phase in the scheduler's microsecond domain instead of incrementing a
 * counter when sceDisplayGetCurrentHcount happens to be called.  Multiplication
 * is widened before the rational conversion so a long-running guest cannot wrap
 * the intermediate or make the display clock query-dependent. */
#define SCHED_DISPLAY_HCOUNT_PER_FRAME 286u
#define SCHED_DISPLAY_FRAME_NUMERATOR 1001000ull /* 1001/60000 s, expressed with denominator 60 */
/* Measured vblank interval width, not a guess: 721..734 us (mean 728) over 48
 * trials on PSP-3001/6.61-ARK (record PSP-DISPLAY-004). 729 sits inside the
 * measured band. See sched_display_is_vblank(). */
#define SCHED_DISPLAY_VBLANK_WINDOW_US 729u

#if defined(__3DS__) || defined(SR_SCHED_TEST_DISPLAY_MATH)
static uint64_t scheduler_hcount_total_64(uint64_t time_us) {
    const uint32_t scale = 60u * SCHED_DISPLAY_HCOUNT_PER_FRAME;
    /* scale < denominator, so the full result fits, as does the scaled remainder. */
    return (time_us / SCHED_DISPLAY_FRAME_NUMERATOR) * scale +
           (time_us % SCHED_DISPLAY_FRAME_NUMERATOR) * scale / SCHED_DISPLAY_FRAME_NUMERATOR;
}
#endif

static uint64_t scheduler_display_hcount_total(void) {
#ifdef __3DS__
    return scheduler_hcount_total_64(s_vtime_us);
#else
    __uint128_t numerator = (__uint128_t)s_vtime_us * 60u *
                            SCHED_DISPLAY_HCOUNT_PER_FRAME;
    __uint128_t total = numerator / SCHED_DISPLAY_FRAME_NUMERATOR;
    return total > UINT64_MAX ? UINT64_MAX : (uint64_t)total;
#endif
}

uint32_t sched_display_current_hcount(void) {
    return (uint32_t)(scheduler_display_hcount_total() %
                      SCHED_DISPLAY_HCOUNT_PER_FRAME);
}

uint32_t sched_display_accumulated_hcount(void) {
    return (uint32_t)scheduler_display_hcount_total();
}

/* The vblank interval begins at the scheduled start edge and lasts 721..734 us
 * (mean 729; PSP-3001/6.61-ARK, PSP-DISPLAY-004). Observations sample and latch
 * due edges before this comparison, so an unserviced edge has a live VCOUNT and
 * pending source without running its handler. The scheduled time of the newest
 * such edge anchors ordinary observations and late catch-up deliveries. A delivery
 * stamp extends the interval only when that edge woke an already-blocked display
 * waiter, preserving IsVblank immediately after a wait despite host wake latency.
 * While interrupts are masked, retain delivery anchoring until service resumes;
 * the coalesced masked edge also keeps its resume delivery stamp. This preserves
 * the existing interrupt-masked scope: hardware scanout continues there, while
 * this predicate holds its prior value until the interrupt source can be serviced.
 * Before any edge has been latched or delivered, there is no interval to observe. */
static int display_blank_after(uint32_t start_us) {
    vtime_refresh();
    if (!s_vbl_count && !s_vbl_edge_valid) return 0;

    uint64_t anchor;
    if (!s_interrupts_enabled || !s_vbl_edge_valid) {
        anchor = s_vbl_last_us;
    } else {
        anchor = s_vbl_edge_us;
        if (s_vbl_delivery_anchor_valid && s_vbl_delivery_anchor_us > anchor)
            anchor = s_vbl_delivery_anchor_us;
    }
    if (s_vtime_us < anchor) return 0;
    const uint64_t elapsed = s_vtime_us - anchor;
    return elapsed >= start_us && elapsed < SCHED_DISPLAY_VBLANK_WINDOW_US;
}

int sched_display_is_vblank(void) { return display_blank_after(0); }

/* pspautotests display/isstate.cpp places sync about 631.5 us into blank.
 * Its exact end is not measured. Use the end of the measured blank interval. */
int sched_display_is_vsync(void) {
    return display_blank_after(632);
}

void sched_set_current_cb_wait(int cb_wait) {
    if (s_cur >= 0) {
        s_tcb[s_cur].is_cb_wait = cb_wait;
    }
}

void sched_current_callback_enter(void) {
    if (s_cur >= 0) s_tcb[s_cur].callback_depth++;
}

void sched_current_callback_leave(void) {
    if (s_cur >= 0 && s_tcb[s_cur].callback_depth > 0) s_tcb[s_cur].callback_depth--;
}

int sched_current_in_callback(void) {
    return s_cur >= 0 && s_tcb[s_cur].callback_depth > 0;
}

void sched_wake_callbacks(uint32_t thread_uid) {
    TCB *t = tcb_by_uid(thread_uid);
    if (t && (t->state == TH_WAIT_OBJ || t->state == TH_WAIT_DELAY) && t->is_cb_wait) {
        WaitInvocation *w = sched_wait_find(t->active_wait);
        if (w) w->callback_woke = 1;
        sched_wait_record_wake(t, 0, 0u);
        sched_ready_at_back(t);
        t->wake = s_vtime_us;
#ifdef SR_SCHED_LIVENESS_TEST
        sched_liveness_record_wake(t->wait_obj, 1u);
#endif
    }
}

/* sceKernelSleepThread[CB]: PSP wakeup-count semantics. If a wakeup is already pending, consume it
 * and return without blocking; otherwise block until sceKernelWakeupThread targets this thread.
 * This is distinct from sceKernelDelayThread (a timed sleep) -- conflating the two left the main
 * thread sleeping ~forever on a poisoned (0xDEADBEEF) delay argument.
 *
 * Both return the call's result: 0 for a wakeup, or the result a ReleaseWaitThread handed
 * the sleeper (sched_wake_one_object_waiter_with_result), which also ends the sleep. */
static uint32_t sched_thread_sleep_result(void) {
    uint32_t result = 0u;
    return sched_take_wake_result(&result) ? result : 0u;
}

uint32_t sched_thread_sleep(void) {
    if (s_cur < 0) return 0u;
    TCB *t = &s_tcb[s_cur];
    if (sched_wakelog_on()) {
        fprintf(stderr, "DEBUG_SLEEP: thread=0x%x wakeups=%d state=%d\n", t->uid, t->wakeups, t->state);
    }
    if (t->wakeups > 0) { t->wakeups--; return 0u; }   /* pending wakeup: don't block */
    t->sleeping = 1;
    memcpy(&t->saved, s_cpu, sizeof(CpuState));
    sched_note_block(t, t->uid);
    t->state = TH_WAIT_OBJ;
    t->wait_obj = t->uid;       /* sleep marker: woken by sched_thread_wakeup(uid) or a release */
    t->wake = SCHED_WAIT_FOREVER;
    t->wake_result_valid = 0;
    t->park_wait = SR_PARK_SLEEP;   /* the rest is sched_finish_parked_wait's too */
    switch_to_scheduler();
    t->park_wait = SR_PARK_NONE;
    sched_note_unblock(t);
    return sched_thread_sleep_result();
}

uint32_t sched_thread_sleep_cb(void) {
    if (s_cur < 0) return 0u;
    TCB *t = &s_tcb[s_cur];
    if (sched_wakelog_on()) {
        fprintf(stderr, "DEBUG_SLEEP_CB: thread=0x%x wakeups=%d state=%d\n", t->uid, t->wakeups, t->state);
    }
    if (t->wakeups > 0) {
        /* A pending callback runs before a stored wakeup is used: pspautotests
         * tests/threads/callbacks/afterwait.expected, "After sceKernelSleepThreadCB with a
         * pending callback" (PSP-recorded). It may cancel the wakeup, and the call then sleeps.
         * With waits not permitted that sleep could not be, and what a PSP does there is not
         * recorded: the wakeup is used and the callback stays pending. */
        if (sched_wait_permitted() && sr_thread_has_pending_callbacks(t->uid))
            sr_thread_dispatch_callbacks();
        if (t->wakeups > 0) {
            t->wakeups--;
            return 0u;
        }
    }
    t->sleeping = 1;
    t->wake_result_valid = 0;
    return sched_thread_sleep_cb_loop(t);
}

static uint32_t sched_thread_sleep_cb_loop(TCB *t) {
    while (t->sleeping) {
        /* First, also when a wakeup came after the callback that ended the sleep: the order
         * recorded for a stored wakeup above. */
        if (sr_thread_has_pending_callbacks(t->uid)) {
            sr_thread_dispatch_callbacks();
            continue;
        }
        /* A wakeup delivered while this thread was dispatching callbacks (above)
         * cannot take the sched_thread_wakeup fast path -- state is not yet
         * TH_WAIT_OBJ during dispatch -- so it banks into t->wakeups. Consume a
         * banked wakeup here instead of blocking on it, matching the entry check
         * and sceKernelSleepThreadCB's wakeup-count semantics; otherwise the
         * pending wakeup is stranded and the thread sleeps until the next one. */
        if (t->wakeups > 0) {
            t->wakeups--;
            t->sleeping = 0;
            break;
        }
        memcpy(&t->saved, s_cpu, sizeof(CpuState));
        sched_note_block(t, t->uid);
        t->state = TH_WAIT_OBJ;
        t->wait_obj = t->uid;
        t->wake = SCHED_WAIT_FOREVER;
        t->is_cb_wait = 1;
        t->park_wait = SR_PARK_SLEEP_CB;
        switch_to_scheduler();
        t->park_wait = SR_PARK_NONE;
        sched_note_unblock(t);
        t->is_cb_wait = 0;
    }
    return sched_thread_sleep_result();
}

/* sceKernelWakeupThread(uid): wake a sleeping thread, or bank a pending wakeup if it is not
 * currently asleep (so a wakeup issued before the sleep is not lost). */
uint32_t sched_thread_wakeup(uint32_t uid) {
    uid = resolve_thread_uid(uid);
    TCB *t = tcb_by_uid(uid);
    if (!t) return SCE_KERNEL_ERROR_UNKNOWN_THID;
    /* Measured (PSP-B3-01): a dormant (never-started or terminated)
     * target answers DORMANT (0x800201A2), it does not bank a wakeup. */
    if (t->state == TH_DORMANT) return SCE_KERNEL_ERROR_DORMANT;
    {
        if (sched_wakelog_on()) {
            fprintf(stderr, "DEBUG_WAKEUP: target=0x%x sleeping=%d state=%d wait_obj=0x%x wakeups=%d\n",
                    uid, t->sleeping, t->state, t->wait_obj, t->wakeups);
        }
#ifdef SR_SCHED_LIVENESS_TEST
        int readied = 0;
#endif
        if (t->sleeping && t->state == TH_WAIT_OBJ && t->wait_obj == uid) {
            t->sleeping = 0;
            t->wake_cause = SCHED_WAKE_SIGNAL;
            sched_ready_at_back(t);
            t->wait_obj = 0;
            t->wake = 0;
#ifdef SR_SCHED_LIVENESS_TEST
            readied = 1;
#endif
        } else {
            t->wakeups++;
        }
#ifdef SR_SCHED_LIVENESS_TEST
        if (readied)
            sched_liveness_record_wake(uid, 1u);
        else
            SCHED_LIVENESS_NOTE(SR_SCHED_LIVENESS_WAKE, -1, uid);
#endif
    }
    return 0;
}

/* sceKernelCancelWakeupThread(uid): returns the number of pending wakeups and clears them.
 * Passing uid 0 targets the current thread; ACX does this once per frame before sleeping. */
int sched_thread_cancel_wakeup(uint32_t uid) {
    uid = resolve_thread_uid(uid);
    TCB *t = tcb_by_uid(uid);
    if (!t) return -1;
    int old = t->wakeups;
    t->wakeups = 0;
    return old;
}

static uint32_t psp_thread_status(const TCB *t) {
    uint32_t status;
    switch (t->state) {
        case TH_RUNNING: status = PSP_THREAD_RUNNING; break;
        case TH_READY: status = PSP_THREAD_READY; break;
        case TH_WAIT_DELAY:
        case TH_WAIT_OBJ: status = PSP_THREAD_WAITING; break;
        case TH_DORMANT:
        default: return PSP_THREAD_STOPPED;
    }
    return t->suspended ? (status | PSP_THREAD_SUSPEND) : status;
}

static uint32_t psp_wait_type(const TCB *t) {
    if (t->state == TH_WAIT_DELAY) return PSP_WAIT_DELAY;
    if (t->state == TH_WAIT_OBJ && t->sleeping && t->wait_obj == t->uid) return PSP_WAIT_SLEEP;
    /* Measured (PSP-B2-01 / PSP-B3-01): ReferThreadStatus distinguishes
     * object waits (sema 3, evf 4, lwmutex 13); the kind is latched at block
     * time because the waited UID alone does not identify its type. */
    if (t->state == TH_WAIT_OBJ) return t->wait_kind ? (uint32_t)t->wait_kind : PSP_WAIT_OBJECT;
    return PSP_WAIT_NONE;
}

/* Flight-recorder thread source (registered by sched_init). The index-th thread that exists
 * (deleted slots skipped) as scalars only: state, the wait reason sched_dump_threads()
 * prints, the waitType ReferThreadStatus reports, the import the thread last blocked in, and
 * how long its current wait has run in virtual time. A running thread reports the live CPU
 * pc and ra; every other thread its saved ones. */
static int sched_flight_thread_source(uint32_t index, SrFlightThread *out) {
    uint32_t seen = 0u;
    for (int i = 0; i < s_ntcb; i++) {
        const TCB *t = &s_tcb[i];
        if (t->deleted) continue;
        if (seen++ != index) continue;
        const int waiting = t->state == TH_WAIT_DELAY || t->state == TH_WAIT_OBJ;
        const uint64_t now = s_vtime_us;
        memset(out, 0, sizeof(*out));
        out->uid = t->uid;
        out->priority = (int32_t)t->priority;
        switch (t->state) {
            case TH_READY:      out->state = SR_FLIGHT_THREAD_READY; break;
            case TH_RUNNING:    out->state = SR_FLIGHT_THREAD_RUNNING; break;
            case TH_WAIT_DELAY: out->state = SR_FLIGHT_THREAD_WAIT_DELAY; break;
            case TH_WAIT_OBJ:   out->state = SR_FLIGHT_THREAD_WAIT_OBJECT; break;
            case TH_DORMANT:
            default:            out->state = SR_FLIGHT_THREAD_DORMANT; break;
        }
        out->suspended = t->suspended ? 1u : 0u;
        if (t->state == TH_WAIT_OBJ) {
            if (t->join_waiting)                     out->why = SR_FLIGHT_WHY_THREAD_END;
            else if (t->sleeping)                    out->why = SR_FLIGHT_WHY_SLEEP;
            else if (t->wait_obj == CTRL_WAIT_OBJ)   out->why = SR_FLIGHT_WHY_CTRL;
            else if (t->wait_obj == VBLANK_WAIT_OBJ) out->why = SR_FLIGHT_WHY_VBLANK;
            else                                     out->why = SR_FLIGHT_WHY_OBJECT;
            out->wait_object = t->wait_obj;
        } else if (t->state == TH_WAIT_DELAY) {
            out->why = SR_FLIGHT_WHY_DELAY;
        } else {
            out->why = SR_FLIGHT_WHY_NONE;
        }
        out->wait_type = psp_wait_type(t);
        out->has_block_nid = t->has_block_nid ? 1u : 0u;
        out->block_nid = t->has_block_nid ? t->block_nid : 0u;
        if (i == s_cur && t->state == TH_RUNNING && s_cpu) {
            out->pc = s_cpu->pc;
            out->ra = s_cpu->r[31];
        } else {
            out->pc = t->saved.pc;
            out->ra = t->saved.r[31];
        }
        if (waiting && t->block_start_valid && now >= t->block_start_us) {
            out->has_waited = 1u;
            out->waited_us = now - t->block_start_us;
        }
        if (waiting && t->wake != SCHED_WAIT_FOREVER) {
            out->has_deadline = 1u;
            out->deadline_us = t->wake > now ? t->wake - now : 0u;
        }
        return 1;
    }
    return 0;
}

/* Latch the PSP waitType for the current thread's next object block; the
 * block consumes it, so a later wait of another kind never reports it. */
void sched_set_current_wait_kind(int kind) {
    if (s_cur >= 0) s_tcb[s_cur].pending_wait_kind = kind;
}

int sched_thread_run_status(uint32_t uid, SrThreadRunStatus *out) {
    uid = resolve_thread_uid(uid);
    TCB *t = tcb_by_uid(uid);
    if (!t || !out) return -1;
    memset(out, 0, sizeof(*out));
    out->size = 0x2c;
    out->status = psp_thread_status(t);
    out->currentPriority = (uint32_t)t->priority;
    out->waitType = psp_wait_type(t);
    /* waitId is only meaningful while the thread is actually waiting. t->wait_obj is
     * not cleared when a thread is resumed (e.g. sched_thread_wakeup sets TH_READY
     * without zeroing it), so reading it unconditionally would leak a stale object id
     * into a RUNNING/READY thread's status. PSP reports 0 when the thread is not
     * waiting; gate it on waitType to stay consistent with that and with waitType.
     * A sleep waits on no object: its wait_obj is the scheduler's own marker (the thread's
     * uid), and a PSP reports waitId 0 for it (PSPAutotests tests/threads/threads/
     * refer.expected, recorded on a PSP: "slumber after start: ... wait=1 for 0"). */
    out->waitId = (out->waitType == PSP_WAIT_NONE ||
                   out->waitType == PSP_WAIT_SLEEP) ? 0u
                : (t->state == TH_WAIT_DELAY)       ? uid
                                                    : t->wait_obj;
    out->wakeupCount = (uint32_t)t->wakeups;
    out->runClocksLow = (uint32_t)s_tick;
    out->runClocksHigh = (uint32_t)(s_tick >> 32);
    return 0;
}

int sched_thread_info(uint32_t uid, SrThreadInfo *out) {
    uid = resolve_thread_uid(uid);
    TCB *t = tcb_by_uid(uid);
    if (!t || !out) return -1;
    memset(out, 0, sizeof(*out));
    SrThreadRunStatus status;
    if (sched_thread_run_status(uid, &status) != 0) return -1;
    out->size = (uint32_t)sizeof(*out);
    memcpy(out->name, t->name, sizeof(out->name));
    out->attr = t->attr;
    out->status = status.status;
    out->entry = t->entry;
    out->stack = t->stack_base;
    out->stackSize = t->stack_size;
    out->gpReg = s_cur >= 0 && t == &s_tcb[s_cur] && s_cpu
               ? s_cpu->r[28] : t->saved.r[28];
    out->initPriority = (uint32_t)t->init_priority;
    out->currentPriority = status.currentPriority;
    out->waitType = status.waitType;
    out->waitId = status.waitId;
    out->wakeupCount = status.wakeupCount;
    out->exitStatus = (uint32_t)t->exit_status;
    out->runClocksLow = status.runClocksLow;
    out->runClocksHigh = status.runClocksHigh;
    out->intrPreemptCount = status.intrPreemptCount;
    out->threadPreemptCount = status.threadPreemptCount;
    out->releaseCount = status.releaseCount;
    return 0;
}

/* sceKernelGetThreadmanIdList's scheduler-owned classes. A deleted thread is no longer a
 * kernel object, so no list names it. The order is TCB slot order; the PSP's own order is
 * UNMEASURED. */
int sched_visit_threadman_ids(int tmid, SrUidVisitor visit, void *ctx) {
    if (tmid == SR_TMID_ALARM) {
        for (unsigned i = 0; i < SCHED_ALARM_MAX; i++)
            if (s_alarms[i].uid) visit(s_alarms[i].uid, ctx);
        return 1;
    }
    if (tmid != SR_TMID_THREAD && (tmid < SR_TMID_SLEEP_THREAD || tmid > SR_TMID_DORMANT_THREAD))
        return 0;
    for (int i = 0; i < s_ntcb; i++) {
        const TCB *t = &s_tcb[i];
        if (t->deleted) continue;
        int listed;
        switch (tmid) {
            case SR_TMID_SLEEP_THREAD:   listed = psp_wait_type(t) == PSP_WAIT_SLEEP; break;
            case SR_TMID_DELAY_THREAD:   listed = psp_wait_type(t) == PSP_WAIT_DELAY; break;
            case SR_TMID_SUSPEND_THREAD: listed = (psp_thread_status(t) & PSP_THREAD_SUSPEND) != 0; break;
            case SR_TMID_DORMANT_THREAD: listed = t->state == TH_DORMANT; break;
            default:                     listed = 1; break;
        }
        if (listed) visit(t->uid, ctx);
    }
    return 1;
}

static int sched_pc_in_module(uint32_t pc, uint32_t start, uint32_t end) {
    return pc >= start && pc < end;
}

/* A ready or currently running continuation may execute or return into the
 * module image being retired. Refuse that synthetic safety case. Threads in
 * object/timer waits are deliberately excluded: PSP-3000 measurement #1106
 * showed that such waiters and their kernel objects survive late-module unload.
 *
 * Generated code writes pc only at a yield that ends a slice, so a thread inside a call, the
 * caller of this check among them, still shows where its last slice ended. That can be the
 * image: a title that deletes its player and unloads the module from its own code was refused
 * for a pc it had left, and its next load of the player failed for good (#286). Such a thread
 * goes on at $ra, the check that stays. The callers further out are in its live calls: a thread
 * that went from this image into another, and there called on, names the image only there (#3974).
 * This includes the return PCs of calls the interpreter runs inline.
 */
int sched_module_range_busy(uint32_t start, uint32_t end, uint32_t ignored_uid) {
    if (start >= end) return 0;
    for (int i = 0; i < s_ntcb; i++) {
        TCB *t = &s_tcb[i];
        if (t->deleted || t->uid == ignored_uid) continue;
        if (t->state != TH_READY && t->state != TH_RUNNING) continue;
        const CpuState *state = (t->state == TH_RUNNING && i == s_cur && s_cpu)
                              ? s_cpu : &t->saved;
        int pc_stale = i == s_cur || t->pc_stale;
        if ((!pc_stale && sched_pc_in_module(state->pc, start, end)) ||
            sched_pc_in_module(state->r[31], start, end) ||
            sr_aot_return_boundary_returns_into(
                i == s_cur ? NULL : &t->aot_return_boundary_stack, start, end))
            return 1;
    }
    return 0;
}

uint32_t sched_thread_exit_status(uint32_t uid) {
    /* pspautotests tests/threads/threads/exitstatus.expected "Zero: 80020198": uid 0 is not the
     * current thread for this call. */
    if (uid == 0u) return SCE_KERNEL_ERROR_UNKNOWN_THID;
    uid = resolve_thread_uid(uid);
    TCB *t = tcb_by_uid(uid);
    if (!t) return SCE_KERNEL_ERROR_UNKNOWN_THID;
    if (t->state != TH_DORMANT) return SCE_KERNEL_ERROR_NOT_DORMANT;
    if (!t->started) return SCE_KERNEL_ERROR_DORMANT;
    return (uint32_t)t->exit_status;
}

static void sched_exit_current_impl(int32_t status, int delete_object) {
    if (s_cur < 0) return;
    TCB *t = &s_tcb[s_cur];
    uint32_t uid = t->uid;
    t->exit_status = status;
    sched_release_thread_resources(t);
    if (getenv("SR_SYSLOG")) fprintf(stderr, "thr 0x%x EXIT (entry 0x%08x)\n", uid, s_tcb[s_cur].entry);
    /* A coroutine cannot destroy itself while it runs, so the exiting thread only marks
     * itself DORMANT here and switches to the scheduler. The scheduler destroys the
     * coroutine and its host stack (sched_destroy_thread_coro) when the slot is reused,
     * the thread is restarted or deleted, or the scheduler resets. Without that, every
     * finished thread would keep its 64 MB stack reservation for the whole session. */
    t->state = TH_DORMANT;
    t->suspended = 0;
    t->to_back = 0;
    t->sleeping = 0;
    t->wait_obj = 0;
    t->wake = 0;
    t->wakeups = 0;
    t->join_waiting = 0;
    t->join_result_valid = 0;
    if (delete_object) {
        t->deleted = 1;
        t->entry = 0;
        sched_release_thread_stack(t);
    }
    if (s_thread_exit_hook) s_thread_exit_hook(uid);
    sched_wake_thread_joiners(uid, (uint32_t)status);
    sched_wake(uid);             /* release threads in sceKernelWaitThreadEnd on this thread */
    switch_to_scheduler();
    /* switch_to_scheduler() is not expected to return here: a restart of this DORMANT
     * thread recreates its coroutine instead of resuming this one. If it does return,
     * we fall back into coro_body's loop, which is the defensive path coro_body
     * describes. */
}

void sched_exit_current(int32_t status) {
    if (sched_status_is_negative(status))
        status = (int32_t)SCE_KERNEL_ERROR_ILLEGAL_ARGUMENT;
    sched_exit_current_impl(status, 0);
}

void sched_exit_current_unchecked(int32_t status) {
    sched_exit_current_impl(status, 0);
}

void sched_exit_current_delete(int32_t status) {
    sched_exit_current_impl(status, 1);
}

/* Clean coroutine unwind: longjmp back to coro_body's setjmp point.
 * Used by recomp.c exit handlers to avoid corrupt spin loops. */
void sched_unwind_current(void) {
    if (s_cur >= 0) {
        TCB *t = &s_tcb[s_cur];
        if (t->has_unwind_jmp) {
            sched_end_service_calls(t);
            longjmp(t->unwind_jmp, 1);
        }
    }
    /* Fallback: no jump buffer — just return normally */
}

int sched_current_priority(void) { return s_cur >= 0 ? s_tcb[s_cur].priority : 32; }

/* sceKernelChangeThreadPriority(thid, priority); thid 0 = the calling thread.
 *
 * Results follow the PSPAutotests threads/threads/change.expected cells (#1388):
 *   - an unknown, -1 or deleted UID answers UNKNOWN_THID;
 *   - a dormant (never-started or finished) target answers DORMANT, as PSP-B3-01
 *     also measured;
 *   - user priorities 0x08..0x77 are accepted; -2, -1, 0x01..0x07, 0x78 and 0x79 answer
 *     ILLEGAL_PRIORITY (0x80020193, the code the thread-rotate-range cell measured for an
 *     out-of-range ready-queue priority) and leave the priority unchanged;
 *   - priority 0 gives the target the CALLER's current priority, not the target's.
 * The precedence of DORMANT over ILLEGAL_PRIORITY for a dormant target with an illegal
 * priority is not covered by that evidence; the existing DORMANT check stays first.
 * Without a calling thread, priority 0 names no priority and fails closed with
 * ILLEGAL_PRIORITY.
 *
 * A successful change is a scheduling boundary:
 *   - when the target is the caller, the caller goes to the back of its new priority's
 *     queue and yields to a ready peer of that priority or stronger, even when the value
 *     is unchanged: in change.expected the common harness's resched thread, created at
 *     the caller's priority, runs inside ChangeThreadPriority(0, 0x20) ("[r] Zero") and
 *     the equal-priority test thread runs inside ChangeThreadPriority(self, 0x20) (its
 *     line comes before "Current");
 *   - otherwise a ready thread now strictly stronger than the caller takes the CPU
 *     (the 0x08, 0x09 and 0x17 cells); an equal one does not ("Ready", the 0x00 cell).
 *     A ready target goes to the back of the queue, even when the value is unchanged
 *     (readyqueue.expected, "A, B ready, A changed to its own priority: MBA" and "A 0x30,
 *     B 0x28, A raised to 0x28: MBA").
 * Either switch is deferred, like every other one, while interrupts or dispatch are
 * disabled. */
#define SCHED_USER_PRIORITY_MIN 0x08
#define SCHED_USER_PRIORITY_MAX 0x77
static TCB *sched_queue_runner(void) {
    const int i = s_cur >= 0 ? s_cur : s_interrupted;
    return i >= 0 && s_tcb[i].state == TH_RUNNING ? &s_tcb[i] : NULL;
}
static void sched_yield_current_behind_peers(void);
uint32_t sched_set_priority(uint32_t uid, int priority) {
    uid = resolve_thread_uid(uid);
    TCB *t = tcb_by_uid(uid);
    if (!t) return SCE_KERNEL_ERROR_UNKNOWN_THID;
    if (t->state == TH_DORMANT) return SCE_KERNEL_ERROR_DORMANT;
    if (priority == 0) {
        if (s_cur < 0) return SCE_KERNEL_ERROR_ILLEGAL_PRIORITY;
        priority = s_tcb[s_cur].priority;
    }
    if (priority < SCHED_USER_PRIORITY_MIN || priority > SCHED_USER_PRIORITY_MAX)
        return SCE_KERNEL_ERROR_ILLEGAL_PRIORITY;
    t->priority = priority;
    if (t == sched_queue_runner()) {
        sched_promote_expired_waits();
        sched_yield_current_behind_peers();
        sched_preempt_timer_arm();   /* which waiters are stronger than it has changed */
    } else {
        if (t->state == TH_READY) sched_ready_at_back(t);
        (void)sched_preempt_answer(0u);
        sched_preempt_timer_arm();   /* a waiter may now be stronger than the running thread */
    }
    return 0;
}

/* sceKernelChangeCurrentThreadAttr: changes the current thread's attribute bits.
 * clear_mask: bits to clear from the thread's attribute word
 * set_mask: bits to set in the thread's attribute word
 * Returns 0 on success, or an error code.
 * Only PSP_THREAD_ATTR_VFPU (0x00004000) is accepted; any other bit fails closed
 * with ILLEGAL_ATTR (0x80020191, the code measured for an invalid semaphore attr,
 * docs/HARDWARE_ORACLE.md) until hardware evidence covers it. */
uint32_t sched_change_current_thread_attr(uint32_t clear_mask, uint32_t set_mask) {
    if (s_cur < 0) return SCE_KERNEL_ERROR_ILLEGAL_CONTEXT;
    TCB *t = &s_tcb[s_cur];
    const uint32_t USER_MODIFIABLE_ATTR = 0x00004000u; /* PSP_THREAD_ATTR_VFPU */

    if ((clear_mask & ~USER_MODIFIABLE_ATTR) != 0 || (set_mask & ~USER_MODIFIABLE_ATTR) != 0)
        return SCE_KERNEL_ERROR_ILLEGAL_ATTR;

    t->attr &= ~clear_mask;
    t->attr |= set_mask;
    return 0;
}

/* Termination and deletion are separate scheduler operations.  The HLE
 * TerminateDeleteThread handler composes them so a target is first reported as
 * terminated to existing joiners, then disappears as a kernel object. */
uint32_t sched_terminate_thread(uint32_t uid) {
    uid = resolve_thread_uid(uid);
    TCB *t = tcb_by_uid(uid);
    if (!t) return SCE_KERNEL_ERROR_UNKNOWN_THID;
    /* An interrupt handler (VBLANK, alarm, VTimer, GE finish) runs on the
     * interrupted thread's own host coroutine with s_cur forced to -1, so the
     * s_cur self check below cannot see that it would destroy the coroutine that
     * is executing.  The scheduler refuses exactly that target from interrupt
     * context with ILLEGAL_CONTEXT as its own guard, which the HLE handlers turn
     * into a named stop.  Any other target is parked off the CPU and is stopped as
     * from a thread. */
    if (s_servicing_interrupts && t->coro && t->coro == sr_coro_current())
        return 0x80020064u; /* SCE_KERNEL_ERROR_ILLEGAL_CONTEXT */
    if (s_cur >= 0 && s_tcb[s_cur].uid == uid) {
        return SCE_KERNEL_ERROR_ILLEGAL_THID;
    }
    /* Whatever the context, a thread whose host coroutine is the one running
     * now is the caller itself and cannot be torn down from inside. */
    if (t->coro && t->coro == sr_coro_current()) {
        return SCE_KERNEL_ERROR_ILLEGAL_THID;
    }
    /* CONFLICT (PSP-B3-01 vs sched_selftest lifecycle contract): hardware
     * reports DORMANT (0x800201A2) for Terminate on a never-started or
     * terminated target, but test_delete_and_terminate_delete_contract pins
     * terminate-then-delete on a synthetic DORMANT target as success (0) so
     * TerminateDelete can proceed. Keep the contract; report HW as conflicting.
     * See FINAL REPORT. */
    sched_release_thread_resources(t);
    if (getenv("SR_SYSLOG")) fprintf(stderr, "thr 0x%x TERMINATED (entry 0x%08x)\n", uid, t->entry);
    /* A target stopped by another thread is no longer running, so its host
     * coroutine can be destroyed immediately. The guest stack remains owned by
     * the dormant object until the corresponding DeleteThread operation. */
    sched_destroy_thread_coro(t);
    t->state = TH_DORMANT;
    t->suspended = 0; t->to_back = 0;   /* termination ends a suspension */
    t->exit_status = (int32_t)SCE_KERNEL_ERROR_THREAD_TERMINATED;
    t->sleeping = 0; t->wait_obj = 0; t->wake = 0;
    t->wait_kind = 0; t->pending_wait_kind = 0;
    t->wake_result = 0; t->wake_result_valid = 0;
    t->wakeups = 0; t->is_cb_wait = 0; t->guest_delay = 0;
    t->join_waiting = 0; t->join_target = 0; t->join_result = 0;
    t->join_result_valid = 0;
    sched_wake_thread_joiners(uid, SCE_KERNEL_ERROR_THREAD_TERMINATED);
    sched_wake(uid);
    return 0;
}

/* sceKernelDeleteThread removes a dormant object and returns its guest stack
 * range.  A deleted UID never resolves through tcb_by_uid, so every later
 * status/wait/start/wakeup operation gets UNKNOWN_THID. */
uint32_t sched_delete_thread(uint32_t uid) {
    uid = resolve_thread_uid(uid);
    TCB *t = tcb_by_uid(uid);
    if (!t) return SCE_KERNEL_ERROR_UNKNOWN_THID;
    if (s_cur >= 0 && &s_tcb[s_cur] == t) return SCE_KERNEL_ERROR_NOT_DORMANT;
    if (t->state != TH_DORMANT) return SCE_KERNEL_ERROR_NOT_DORMANT;
    /* PSP reports the terminated status to waiters even when a dormant object
     * is deleted directly; a prior TerminateDeleteThread already delivered the
     * same result and leaves those waiters' latched value untouched. */
    sched_wake_thread_joiners(uid, SCE_KERNEL_ERROR_THREAD_TERMINATED);
    sched_release_thread_resources(t);
    sched_destroy_thread_coro(t);
    sched_release_thread_stack(t);
    t->started = 0;
    t->entry = 0;
    t->arglen = 0;
    t->argp = 0;
    t->exit_status = (int32_t)SCE_KERNEL_ERROR_DORMANT;
    t->suspended = 0;
    t->to_back = 0;
    t->sleeping = 0;
    t->wait_obj = 0;
    t->wake = 0;
    t->wakeups = 0;
    t->is_cb_wait = 0;
    t->guest_delay = 0;
    t->join_waiting = 0;
    t->join_result_valid = 0;
    t->deleted = 1;
    return 0;
}

/* sceKernelSuspendThread(thid).
 *
 * Model: suspension is a flag orthogonal to the thread's scheduling state.  A suspended
 * thread is never selected to run (pick_next), never takes the CPU by preemption
 * (sched_preempt) and does not count as a switch candidate (sr_yield).  Its wait is
 * unaffected: a delay or timed wait still expires on the shared virtual clock and a
 * signal still readies it, recording the outcome exactly as for any waiter -- the thread
 * simply stays READY-but-suspended until sceKernelResumeThread, and then observes that
 * recorded outcome.  Only s_cur is ever TH_RUNNING, and the running thread cannot be
 * suspended, so no thread is left RUNNING while off the CPU.
 *
 * Errors: UNKNOWN_THID for a UID that names no thread (project-defined, as for every
 * other thread call); DORMANT for a stopped thread and SUSPEND for a double suspend
 * (both measured, docs/HARDWARE_ORACLE.md "Threads / Status codes"); ILLEGAL_THID for
 * UID 0 or the calling thread, the code the project already returns for the same
 * "operate on yourself" refusal in TerminateThread and WaitThreadEnd (not separately
 * measured for suspend). */
uint32_t sched_suspend_thread(uint32_t uid) {
    if (uid == 0) return SCE_KERNEL_ERROR_ILLEGAL_THID;
    TCB *t = tcb_by_uid(uid);
    if (!t) return SCE_KERNEL_ERROR_UNKNOWN_THID;
    if (s_cur >= 0 && t == &s_tcb[s_cur]) return SCE_KERNEL_ERROR_ILLEGAL_THID;
    if (t->state == TH_DORMANT) return SCE_KERNEL_ERROR_DORMANT;
    if (t->suspended) return SCE_KERNEL_ERROR_SUSPEND;
    t->suspended = 1;
    /* Defensive: only s_cur may be RUNNING.  A thread that is not on the CPU is READY. */
    if (t->state == TH_RUNNING) t->state = TH_READY;
    return 0;
}

/* sceKernelResumeThread(thid).  Clears the suspension; the thread's own state (READY, or
 * still waiting) is untouched, so a waiter whose wait has not completed keeps waiting and
 * one whose wait completed meanwhile is runnable now.  The caller applies strict-priority
 * preemption (sched_preempt) after a successful resume.
 *
 * Errors: UNKNOWN_THID; ILLEGAL_THID for UID 0 (measured, PSP-THREAD-003
 * thread-resume-idle) and for the calling thread; and NOT_SUSPEND for a thread that is not
 * suspended (measured, docs/HARDWARE_ORACLE.md "Threads / Status codes"), one that never
 * started or has ended included (PSP-THREAD-003 thread-suspend-idle out2 for an ended one).
 * pspautotests tests/threads/threads/suspend, as read in issue #5681, records all of them. */
uint32_t sched_resume_thread(uint32_t uid) {
    if (uid == 0) return SCE_KERNEL_ERROR_ILLEGAL_THID;
    TCB *t = tcb_by_uid(uid);
    if (!t) return SCE_KERNEL_ERROR_UNKNOWN_THID;
    if (s_cur >= 0 && t == &s_tcb[s_cur]) return SCE_KERNEL_ERROR_ILLEGAL_THID;
    if (!t->suspended) return SCE_KERNEL_ERROR_NOT_SUSPEND;
    t->suspended = 0;
    /* It enters the ready queue now: readyqueue.expected, "A, B ready, A suspended and
     * resumed: MBA". */
    if (t->state == TH_READY) sched_ready_at_back(t);
    return 0;
}

/* sceKernelRotateThreadReadyQueue(priority); priority 0 means the calling thread's
 * priority (the public PSPSDK convention for this call).
 *
 * Rotating moves the head of that priority's ready queue (sched_ready_head) to the back:
 *   - the runner leads its queue unless a deferred rotation or priority
 *     change already placed it behind a peer;
 *   - otherwise the head is the first ready, non-suspended thread of that priority.
 * PSP-recorded: readyqueue.expected, "sceKernelRotateThreadReadyQueue" (ABM, ABM, MBA).
 * Suspended threads are not in the ready queue and are never rotated.  The yield is
 * deferred, like every other switch, while interrupts or dispatch are disabled; the
 * rotation itself still takes effect.  A priority with no ready thread is a successful
 * no-op.  A named priority outside the user range answers ILLEGAL_PRIORITY: the PSP
 * returns 0x80020193 for 0xff (PSP-THREAD-003 thread-rotate-range); only 0xff is measured,
 * and the 0x08..0x77 bounds are the ones thread creation and ChangeThreadPriority check. */
uint32_t sched_rotate_thread_ready_queue(int priority) {
    if (priority == 0) {
        if (s_cur < 0) return 0;   /* no calling thread, so no queue to rotate */
        priority = s_tcb[s_cur].priority;
    } else if (priority < SCHED_USER_PRIORITY_MIN || priority > SCHED_USER_PRIORITY_MAX) {
        return SCE_KERNEL_ERROR_ILLEGAL_PRIORITY;
    }
    sched_promote_expired_waits();
    TCB *runner = sched_queue_runner();
    const int head = sched_ready_head(priority);
    if (runner && runner->priority == priority &&
        (!runner->to_back || head < 0 || runner->ready_place < s_tcb[head].ready_place)) {
        sched_yield_current_behind_peers();
        return 0;
    }
    if (head >= 0) sched_ready_at_back(&s_tcb[head]);
    (void)sched_preempt_answer(0u);   /* a wait that just ended may owe a stronger thread the CPU */
    return 0;
}

/* The running caller goes to the back of its priority's queue: it gives the CPU to the scheduler
 * when a ready, non-suspended peer of that priority or a stronger one exists; with no such peer
 * the queue is just the caller and it keeps running.  The switch is deferred, like every other
 * one, while a handler runs or interrupts or dispatch are disabled. */
static void sched_yield_current_behind_peers(void) {
    TCB *cur = sched_queue_runner();
    if (!cur) return;
    /* Reserve the place now. A second rotation or a wake can follow in the handler. */
    if (s_cur < 0 || !s_interrupts_enabled || !s_dispatch_enabled) {
        cur->ready_place = ++s_ready_back;
        cur->to_back = 1;
        return;
    }
    const int head = sched_ready_head(-1);
    if (head < 0 || s_tcb[head].priority > cur->priority) return;
    memcpy(&cur->saved, s_cpu, sizeof(CpuState));
    sched_ready_at_back(cur);
    cur->park_wait = SR_PARK_ANSWER;   /* as sched_preempt_answer: both callers have only to answer 0 */
    cur->park_words[0] = 0u;
    switch_to_scheduler();
    cur->park_wait = SR_PARK_NONE;
}

int sched_is_dormant(uint32_t uid) {
    uid = resolve_thread_uid(uid);
    TCB *t = tcb_by_uid(uid);
    return t && t->state == TH_DORMANT;
}

static int sched_pause_env_present(const char *name) {
    return getenv(name) != NULL;
}

static int sched_pause_env_nonzero(const char *name) {
    const char *value = getenv(name);
    return value && value[0] && strcmp(value, "0") != 0;
}

static const char *sched_pause_source_name(SrPauseSource source) {
    switch (source) {
        case SR_PAUSE_SRC_USER: return "user";
        case SR_PAUSE_SRC_PAD_LOST: return "pad_lost";
        case SR_PAUSE_SRC_SCRIPT: return "script";
        case SR_PAUSE_SRC_BACKGROUND: return "background";
        case SR_PAUSE_SRC_FOCUS_LOST: return "focus_lost";
        default: return "unknown";
    }
}

static const char *sched_pause_reason_name(SrPauseVerdict verdict) {
    switch (verdict) {
        case SR_PAUSE_REFUSED_NO_PRESENTER: return "no_presenter";
        case SR_PAUSE_REFUSED_AUTOMATION: return "automation";
        case SR_PAUSE_REFUSED_KEYBOARD: return "keyboard";
        case SR_PAUSE_REFUSED_DIALOG: return "dialog";
        case SR_PAUSE_REFUSED_STOPPING: return "stopping";
        case SR_PAUSE_ALREADY: return "already";
        default: return "none";
    }
}

static int sched_pause_stopping(void) {
    if (sr_sched_stop_requested && sr_sched_stop_requested()) return 1;
    if (s_cpu && s_cpu->flow_kind == SR_FLOW_FATAL) return 1;
    if (sr_sched_pause_host && sr_sched_pause_host->busy_reason &&
        sr_sched_pause_host->busy_reason() == SR_PAUSE_REFUSED_STOPPING) return 1;
    return 0;
}

static int sched_pause_automation_on(void) {
    return sched_pause_env_present("SR_PADSCRIPT") ||
           sched_pause_env_present("SR_EXIT_AT_VBLANK") ||
           sched_pause_env_present("SR_HEADLESS_ACCEPT_PRESENTED_FRAMES") ||
           sched_pause_env_present("SR_PAUSE_SCRIPT");
}

static int sched_pause_presenter_available(void) {
    const char *video = getenv("SR_VIDEO");
    const char *driver;
    if (!sr_sched_pause_host || !sr_sched_pause_host->frame || !gui_on()) return 0;
    if (sched_pause_env_nonzero("SR_HEADLESS")) return 0;
    if (video && (!strcmp(video, "offscreen") || !strcmp(video, "gdi"))) return 0;
#if NK_HOST_THREADS
    driver = nk_video_driver();
#else
    driver = NULL;   /* no SDL3, so no video driver to name */
#endif
    if (driver && (!strcmp(driver, "dummy") || !strcmp(driver, "offscreen"))) return 0;
    return 1;
}

static SrPauseVerdict sched_pause_check(SrPauseSource source) {
    if (sched_pause_stopping()) return SR_PAUSE_REFUSED_STOPPING;
    if (source != SR_PAUSE_SRC_SCRIPT && sched_pause_automation_on())
        return SR_PAUSE_REFUSED_AUTOMATION;
    if (sr_sched_pause_host && sr_sched_pause_host->busy_reason) {
        int reason = sr_sched_pause_host->busy_reason();
        if (reason == SR_PAUSE_REFUSED_KEYBOARD) return SR_PAUSE_REFUSED_KEYBOARD;
        if (reason == SR_PAUSE_REFUSED_DIALOG) return SR_PAUSE_REFUSED_DIALOG;
        if (reason == SR_PAUSE_REFUSED_STOPPING) return SR_PAUSE_REFUSED_STOPPING;
        if (reason != 0) return SR_PAUSE_REFUSED_STOPPING;
    }
    if (source != SR_PAUSE_SRC_SCRIPT && !sched_pause_presenter_available())
        return SR_PAUSE_REFUSED_NO_PRESENTER;
    return SR_PAUSE_ACCEPTED;
}

static void sched_pause_log_refusal(SrPauseSource source, SrPauseVerdict verdict) {
    if (verdict <= SR_PAUSE_ACCEPTED || verdict > SR_PAUSE_REFUSED_STOPPING ||
        s_pause_refusal_reported[verdict]) return;
    s_pause_refusal_reported[verdict] = 1;
    fprintf(stderr, "SR_PAUSE: refused reason=%s source=%s vcount=%u\n",
            sched_pause_reason_name(verdict), sched_pause_source_name(source),
            (unsigned)sr_display_vcount());
    fflush(stderr);
}

/* Whether this request must leave the game running (SrPauseHost.game_goes_on, #5853). */
static int sched_pause_game_goes_on(SrPauseSource source) {
    return (source == SR_PAUSE_SRC_USER || source == SR_PAUSE_SRC_PAD_LOST) &&
           sr_sched_pause_host && sr_sched_pause_host->game_goes_on &&
           sr_sched_pause_host->menu_open && sr_sched_pause_host->game_goes_on();
}

/* The menu without a pause: no clock anchor, slice, sound or guest state changes. */
static SrPauseVerdict sched_pause_open_menu_over_game(SrPauseSource source) {
    if (!sr_sched_pause_host->menu_open(source)) {
        sched_pause_log_refusal(source, SR_PAUSE_REFUSED_NO_PRESENTER);
        return SR_PAUSE_REFUSED_NO_PRESENTER;
    }
    fprintf(stderr, "SR_PAUSE: the menu is open over the running game source=%s vcount=%u\n",
            sched_pause_source_name(source), (unsigned)sr_display_vcount());
    fflush(stderr);
    return SR_PAUSE_MENU_OVER_GAME;
}

static SrPauseVerdict sched_pause_latch_request(SrPauseSource source,
                                                uint64_t request_ns,
                                                uint32_t request_vcount,
                                                int log_request) {
    if (s_pause_requested || s_pause_active) return SR_PAUSE_ALREADY;
    if (source != SR_PAUSE_SRC_USER && source != SR_PAUSE_SRC_PAD_LOST &&
        source != SR_PAUSE_SRC_SCRIPT && source != SR_PAUSE_SRC_FOCUS_LOST) {
        sched_pause_log_refusal(source, SR_PAUSE_REFUSED_STOPPING);
        return SR_PAUSE_REFUSED_STOPPING;
    }
    SrPauseVerdict verdict = sched_pause_check(source);
    if (verdict != SR_PAUSE_ACCEPTED) {
        sched_pause_log_refusal(source, verdict);
        return verdict;
    }
    if (sched_pause_game_goes_on(source)) return sched_pause_open_menu_over_game(source);
    s_pause_source = source;
    s_pause_request_ns = request_ns;
    s_pause_requested = 1;
    s_auto_load_disc_ticks = 0u;
    sched_auto_load_set(0);
    atomic_store_explicit(&sr_timeslice, 1, memory_order_relaxed);
    if (log_request) {
        fprintf(stderr, "SR_PAUSE: requested source=%s vcount=%u\n",
                sched_pause_source_name(source), (unsigned)request_vcount);
        fflush(stderr);
    }
    return SR_PAUSE_ACCEPTED;
}

SrPauseVerdict sched_pause_request(SrPauseSource source) {
    /* The edge only shortens the current slice. The host state itself asks
     * for the hold, even when a menu owns input and there was no edge. */
    if (source == SR_PAUSE_SRC_BACKGROUND) {
        if (!sched_backgrounded() && !sched_away_pending()) return SR_PAUSE_REFUSED_NO_PRESENTER;
        atomic_store_explicit(&sr_timeslice, 1, memory_order_relaxed);
        return SR_PAUSE_ACCEPTED;
    }
    return sched_pause_latch_request(source, host_now_ns(), sr_display_vcount(), 1);
}

int sched_pause_active(void) { return s_pause_active; }
SrPauseSource sched_pause_source(void) {
    return !s_pause_requested && !s_pause_active && (sched_backgrounded() || sched_away_pending())
        ? SR_PAUSE_SRC_BACKGROUND : s_pause_source;
}
int sched_pause_pending(void) {
    return s_pause_requested || s_pause_active || sched_backgrounded() || sched_away_pending();
}
uint64_t sched_pause_total_ns(void) { return s_pause_total_ns; }
uint64_t sched_pause_count(void) { return s_pause_count; }

static int sched_pause_parse_decimal(const char *begin, const char *end,
                                     uint64_t maximum, uint64_t *value_out) {
    uint64_t value = 0;
    if (!begin || begin == end || !value_out) return 0;
    for (const char *p = begin; p < end; p++) {
        if (*p < '0' || *p > '9') return 0;
        const uint64_t digit = (uint64_t)(*p - '0');
        if (value > (maximum - digit) / 10u) return 0;
        value = value * 10u + digit;
    }
    *value_out = value;
    return 1;
}

static int sched_pause_script_parse(const char *text) {
    if (!text || !text[0]) return 0;
    size_t count = 1;
    for (const char *p = text; *p; p++) if (*p == ',') count++;
    if (count > SIZE_MAX / sizeof(*s_pause_script_steps)) return 0;
    SrPauseScriptStep *steps = (SrPauseScriptStep *)calloc(count, sizeof(*steps));
    if (!steps) return 0;
    const char *segment = text;
    for (size_t i = 0; i < count; i++) {
        const char *comma = strchr(segment, ',');
        const char *end = comma ? comma : segment + strlen(segment);
        const char *colon1 = (const char *)memchr(segment, ':', (size_t)(end - segment));
        const char *colon2 = colon1
            ? (const char *)memchr(colon1 + 1, ':', (size_t)(end - colon1 - 1)) : NULL;
        uint64_t vcount, host_ms;
        const char *host_end = colon2 ? colon2 : end;
        if (!colon1 ||
            !sched_pause_parse_decimal(segment, colon1, UINT32_MAX, &vcount) ||
            !sched_pause_parse_decimal(colon1 + 1, host_end, UINT64_MAX / 1000000u, &host_ms) ||
            (colon2 && ((size_t)(end - colon2 - 1) != 4u ||
                        memcmp(colon2 + 1, "user", 4u) != 0)) ||
            (i && vcount < steps[i - 1].vcount)) {
            free(steps);
            return 0;
        }
        steps[i].vcount = (uint32_t)vcount;
        steps[i].host_ms = host_ms;
        steps[i].source = colon2 ? SR_PAUSE_SRC_USER : SR_PAUSE_SRC_SCRIPT;
        if (comma) {
            if (i + 1 == count || comma[1] == '\0') {
                free(steps);
                return 0;
            }
            segment = comma + 1;
        } else if (i + 1 != count) {
            free(steps);
            return 0;
        }
    }
    free(s_pause_script_steps);
    s_pause_script_steps = steps;
    s_pause_script_count = count;
    s_pause_script_index = 0;
    return 1;
}

static void sched_pause_script_load(void) {
    if (s_pause_script_loaded) return;
    s_pause_script_loaded = 1;
    const char *text = getenv("SR_PAUSE_SCRIPT");
    if (text && !sched_pause_script_parse(text)) {
        fprintf(stderr, "SR_PAUSE_SCRIPT: invalid value; expected <vcount>:<host_ms>[:user][,...]\n");
        fflush(stderr);
        exit(1);
    }
}

static void sched_pause_script_maybe_request(void) {
    if (!s_pause_script_loaded || s_pause_requested || s_pause_active || s_pause_script_deferred ||
        s_pause_script_index >= s_pause_script_count) return;
    SrPauseScriptStep *step = &s_pause_script_steps[s_pause_script_index];
    if (sr_display_vcount() < step->vcount) return;
    s_pause_script_index++;
    const int input_pending = sr_pause_script_input_pending(step->vcount);
    /* A vblank can be delivered on the idle scheduler with s_cur == -1. Defer
     * only a pending Cross press (the audio fixture's trigger) until the guest
     * consumes it and queues its tone; other scripted inputs need no audio wait. */
    if (step->source == SR_PAUSE_SRC_SCRIPT && input_pending == 2) {
        const SrPauseVerdict verdict = sched_pause_check(step->source);
        if (verdict != SR_PAUSE_ACCEPTED) {
            sched_pause_log_refusal(step->source, verdict);
            return;
        }
        s_pause_script_deferred = 1;
        s_pause_script_deferred_source = step->source;
        s_pause_script_deferred_vcount = sr_display_vcount();
        s_pause_script_deferred_target_vcount = step->vcount;
        s_pause_script_deferred_ns = host_now_ns();
        s_pause_script_deferred_duration_ms = step->host_ms;
        s_pause_script_deferred_audio_required = input_pending == 2;
        s_pause_script_audio_wait_started = 0;
        s_pause_script_audio_wait_ns = 0;
        fprintf(stderr, "SR_PAUSE: requested source=%s vcount=%u\n",
                sched_pause_source_name(step->source), (unsigned)s_pause_script_deferred_vcount);
        fflush(stderr);
        return;
    }
    s_pause_requested_duration_ms = step->host_ms;
    const SrPauseVerdict verdict = sched_pause_request(step->source);
    s_pause_script_timed = verdict == SR_PAUSE_ACCEPTED;
    if (verdict != SR_PAUSE_ACCEPTED) s_pause_requested_duration_ms = 0;
}

static void sched_pause_script_dispatch_pending(void) {
    if (!s_pause_script_deferred || s_pause_requested || s_pause_active) return;
    if (s_pause_script_deferred_source == SR_PAUSE_SRC_SCRIPT &&
        sr_pause_script_input_pending(s_pause_script_deferred_target_vcount)) return;
    if (s_pause_script_deferred_audio_required && sr_sched_pause_host &&
        sr_sched_pause_host->script_ready && !sr_sched_pause_host->script_ready()) {
        const uint64_t now = host_now_ns();
        if (!s_pause_script_audio_wait_started) {
            s_pause_script_audio_wait_started = 1;
            s_pause_script_audio_wait_ns = now;
            return;
        }
        if (now < s_pause_script_audio_wait_ns ||
            now - s_pause_script_audio_wait_ns < 33366666u) return;
    }
    const SrPauseSource source = s_pause_script_deferred_source;
    const uint64_t request_ns = s_pause_script_deferred_ns;
    const uint32_t request_vcount = s_pause_script_deferred_vcount;
    const uint64_t duration_ms = s_pause_script_deferred_duration_ms;
    s_pause_script_deferred = 0;
    s_pause_script_deferred_ns = 0;
    s_pause_script_deferred_vcount = 0;
    s_pause_script_deferred_duration_ms = 0;
    s_pause_script_deferred_audio_required = 0;
    s_pause_script_audio_wait_started = 0;
    s_pause_script_audio_wait_ns = 0;
    s_pause_requested_duration_ms = duration_ms;
    s_pause_script_timed = 1;
    if (sched_pause_latch_request(source, request_ns, request_vcount, 0) != SR_PAUSE_ACCEPTED) {
        s_pause_requested_duration_ms = 0;
        s_pause_script_timed = 0;
    }
}

extern int sr_savedata_pause_busy(void);

static uint64_t sched_pause_begin(void) {
    pace_setup();
    s_auto_load_disc_ticks = 0u;
    sched_auto_load_set(0);
    pace_set_speed(1u);
    /* A missed away period is still left out of this reading, so the hold
     * starts where that period did and its end shifts every anchor past it. */
    const uint64_t t0 = host_now_ns();
    const uint64_t latency_us = t0 >= s_pause_request_ns
        ? (t0 - s_pause_request_ns) / 1000u : 0u;
    s_pause_active = 1;
    sched_mmcss_leave();
    s_away_pending_ns = 0u;
    if (g_ace_on) ace_pause_readout();
    s_pause_exit_reason = SR_PAUSE_EXIT_NONE;
    sr_rt_phase = SR_RT_PHASE_HOST_WAIT;
    if (sr_sched_pause_host && sr_sched_pause_host->audio_enter)
        sr_sched_pause_host->audio_enter();
    if (s_pause_requested && sr_sched_pause_host && sr_sched_pause_host->enter)
        sr_sched_pause_host->enter();
    const int saving = sr_savedata_pause_busy();
    fprintf(stderr, "SR_PAUSE: entered source=%s vcount=%u vbl=%llu vtime_us=%llu latency_us=%llu quit_allowed=%d reason=%s\n",
            sched_pause_source_name(s_pause_source), (unsigned)sr_display_vcount(),
            (unsigned long long)s_vbl_count, (unsigned long long)s_vtime_us,
            (unsigned long long)latency_us, saving ? 0 : 1, saving ? "savedata" : "none");
    fflush(stderr);
    return t0;
}

static void sched_pause_shift_anchor(uint64_t *anchor, uint64_t delta_ns,
                                     int initialized) {
    if (!initialized || !delta_ns) return;
    if (delta_ns > UINT64_MAX - *anchor) {
        fprintf(stderr, "SR_PAUSE: host-clock anchor overflow; refusing to corrupt the guest timeline\n");
        fflush(stderr);
        abort();
    }
    *anchor += delta_ns;
}

/* The pause accounting: an interval in which no guest ran is taken out of the guest timeline.
 * The clock epoch and the next paced VBLANK are paced-clock anchors (pace_ns) and move by the
 * interval on the paced clock; the last-delivery and latch stamps are host-clock stamps and move
 * by the host interval. Guest time, display counts, waits and timers then stand where they stood
 * when the interval began, and nothing is owed for it. */
static void sched_pause_exclude(uint64_t host_delta_ns, uint64_t pace_delta_ns) {
    /* pace_setup initializes the first two anchors even when the monotonic
     * source's valid origin is exactly zero. The delivery/latch stamps retain
     * their zero-as-uninitialized sentinel. */
    sched_pause_shift_anchor(&s_clock_epoch_ns, pace_delta_ns, s_pace_on >= 0);
    sched_pause_shift_anchor(&s_vbl_next_ns, pace_delta_ns, s_pace_on >= 0);
    sched_pause_shift_anchor(&s_last_vblank_ns, host_delta_ns, s_last_vblank_ns != 0);
    sched_pause_shift_anchor(&s_vbl_latch_ns, host_delta_ns, s_vbl_latch_ns != 0);
    if (host_delta_ns > UINT64_MAX - s_pause_total_ns) {
        fprintf(stderr, "SR_PAUSE: pause diagnostics overflow\n");
        fflush(stderr);
        abort();
    }
    s_pause_total_ns += host_delta_ns;
    sched_mmcss_forget_look();
}

static void sched_pause_end(uint64_t t0, int reason) {
    if (s_pause_requested && sr_sched_pause_host && sr_sched_pause_host->leave)
        sr_sched_pause_host->leave();
    if (sr_sched_pause_host && sr_sched_pause_host->audio_leave)
        sr_sched_pause_host->audio_leave();
    const uint64_t raw_ns = host_raw_ns();
    sched_away_take();
    const uint64_t t1 = host_adjusted_ns(raw_ns);
    /* The pause took out everything up to here, so none of it is a sleep of the PC too. */
    if (raw_ns > s_away_floor_ns) s_away_floor_ns = raw_ns;
    uint64_t delta_ns = 0;
    if (t1 >= t0) {
        delta_ns = t1 - t0;
    } else if (!s_pause_clock_regression_reported) {
        fprintf(stderr, "SR_PAUSE: monotonic clock regressed; treating the paused interval as zero\n");
        fflush(stderr);
        s_pause_clock_regression_reported = 1;
    }
    /* The rate does not change while paused (sched_pause_begin), so the paced clock gives the
     * paced interval: the host one, but for a pace that follows the screen. */
    sched_pause_exclude(delta_ns, delta_ns ? pace_ns_at(t1) - pace_ns_at(t0) : 0u);
    if (s_pause_count == UINT64_MAX) {
        fprintf(stderr, "SR_PAUSE: pause diagnostics overflow\n");
        fflush(stderr);
        abort();
    }
    s_pause_count++;
    s_pause_exit_reason = reason;
    s_pause_active = 0;
    sched_mmcss_rejoin(reason);
    s_pause_requested = 0;
    s_pause_requested_duration_ms = 0;
    s_pause_script_timed = 0;
    atomic_store_explicit(&sr_timeslice, TIMESLICE, memory_order_relaxed);
    sr_rt_phase = SR_RT_PHASE_SCHED;
    const int saving = sr_savedata_pause_busy();
    fprintf(stderr, "SR_PAUSE: resumed vcount=%u vbl=%llu vtime_us=%llu paused_ms=%llu count=%llu quit_allowed=%d reason=%s\n",
            (unsigned)sr_display_vcount(), (unsigned long long)s_vbl_count,
            (unsigned long long)s_vtime_us, (unsigned long long)(delta_ns / 1000000u),
            (unsigned long long)s_pause_count, saving ? 0 : 1, saving ? "savedata" : "none");
    fflush(stderr);
}

/* A host event pump the window system held (#4335). On Windows, moving or resizing the window,
 * or holding its title bar, keeps the thread inside the system's move/size loop for as long as
 * the button is down, and the pump returns only on release. The game's guest threads are fibers
 * of that thread, so nothing ran for the hold. Only a hold the window system reports from inside
 * the pump counts (sched_host_pump_held); a pump that is merely slow (a driver stall, a fullscreen
 * sync) and reports nothing stays guest time, as it always was, unless the paced clock finds ten
 * seconds or more gone: that is a sleep of the PC (sched_host_sleep_take).
 * A pump that reports a hold was held from its entry: the system's loop took the thread inside
 * that call, and a report from a live-resize expose can arrive after the loop has started. So
 * the clocks are read when the outermost pump is entered and again when it returns, and the
 * pause accounting (sched_pause_exclude) takes that whole interval out of the guest timeline:
 * guest time, display counts, waits and timers resume where they stood, and no display-timing
 * notification is owed. The audio device can only stop at the report and stands still from there
 * until the pump returns. Each clock is subtracted in its own units, so an interval the paced
 * clock ran through at one speed is taken out at that speed even when input as the pump returns
 * changes the speed (auto-load fast forward, sync_sdl_input) before the outermost leave. A hold
 * counts as a pause (sched_pause_count), so what plans around pauses sees it. A pump nested
 * inside another is the outermost's. Inside an open pause the pause already accounts for the
 * time. Runs on whatever fiber called the pump: it moves clock anchors only, runs no guest code,
 * and logs one line per hold. */
static uint64_t s_host_pump_entry_host_ns;
static uint64_t s_host_pump_entry_pace_ns;
static uint64_t s_host_pump_entry_raw_ns;   /* the pump's entry on the raw host clock */
static int s_host_pump_audio_stopped;     /* the device stopped for the last hold (the log's audio=) */
static int s_host_audio_restart_owed;     /* a restart failed; it is tried once more */

void sched_host_pump_enter(void) {
    if (s_host_pump_depth++ == 0u) {
        s_host_pump_held = 0;
        s_host_pump_audio_held = 0;
        /* Duration and overlap must use the same instant even if the thread is preempted. */
        s_host_pump_entry_raw_ns = host_raw_ns();
        sched_away_take();
        if (!s_pause_active) sched_host_sleep_take(s_host_pump_entry_raw_ns);
        s_host_pump_entry_host_ns = host_adjusted_ns(s_host_pump_entry_raw_ns);
        s_host_pump_entry_pace_ns = pace_ns_at(s_host_pump_entry_host_ns);
    }
}

/* Called from inside the held pump (by the presenter on the pumping thread), once per
 * outermost pump. It marks the pump held and stops the audio device so the queue does not drain
 * into silence. The device's own lock is the only lock that takes, and the device thread's pull
 * callback takes no runtime lock (audio_sdl3.c sr_audio_pull_callback), so it cannot wait on the
 * pumping thread. A host that supplies one audio hook without the other gets neither: a stop that
 * is never restarted would leave the device silent. */
void sched_host_pump_held(void) {
    if (!s_host_pump_depth || s_host_pump_held) return;
    s_host_pump_held = 1;
    s_host_pump_audio_stopped = 0;
    if (!sr_sched_pause_host || !sr_sched_pause_host->audio_hold || !sr_sched_pause_host->audio_release)
        return;
    s_host_pump_audio_held = 1;
    s_host_pump_audio_stopped = sr_sched_pause_host->audio_hold() ? 1 : 0;
}

/* Restarts the device after a hold. A failed restart is tried once more at the next pump's
 * leave, and reported by name each time; a second failure leaves it stopped, reported. */
static void sched_host_audio_restart(void) {
    if (!sr_sched_pause_host || !sr_sched_pause_host->audio_release) return;
    if (sr_sched_pause_host->audio_release()) {
        s_host_audio_restart_owed = 0;
        return;
    }
    if (!s_host_audio_restart_owed) {
        s_host_audio_restart_owed = 1;
        fprintf(stderr, "SR_PAUSE: the audio output did not restart after the window hold; it is "
                        "tried again at the next event pump\n");
    } else {
        s_host_audio_restart_owed = 0;
        fprintf(stderr, "SR_PAUSE: the audio output did not restart after the window hold, twice; "
                        "sound stays stopped\n");
    }
    fflush(stderr);
}

void sched_host_pump_leave(void) {
    if (s_host_pump_depth == 0u) {
        fprintf(stderr, "SR_PAUSE: host pump leave without enter; the held interval is not measured\n");
        fflush(stderr);
        return;
    }
    /* What the pump's own poll reported is taken while the pump is still open, then settled
     * below once it is known whether the pump was held. */
    if (s_host_pump_depth > 1u) {
        s_host_pump_depth--;
        return;
    }
    sched_away_take();
    /* A clock read during audio restart must still defer the pump's reports. */
    if (s_host_pump_audio_held) {
        s_host_pump_audio_held = 0;
        if (s_host_pump_audio_stopped || s_host_audio_restart_owed) sched_host_audio_restart();
    } else if (s_host_audio_restart_owed) {
        sched_host_audio_restart();
    }
    s_host_pump_depth--;
    if (!s_host_pump_held || s_pause_active) {
        s_host_pump_held = 0;
        sched_away_settle(0, 0u, 0u);
        return;
    }
    s_host_pump_held = 0;
    const uint64_t leave_raw_ns = host_raw_ns();
    const uint64_t t1 = host_adjusted_ns(leave_raw_ns);
    const uint64_t p1 = pace_ns_at(t1);
    const uint64_t held_ns = t1 >= s_host_pump_entry_host_ns ? t1 - s_host_pump_entry_host_ns : 0u;
    const uint64_t held_pace_ns = p1 >= s_host_pump_entry_pace_ns ? p1 - s_host_pump_entry_pace_ns : 0u;
    /* A fast-forward end inside the hold (input read as the held pump returns) recorded the
     * readout's previous-speed cutoff at a guest time inside the interval taken out below. Every
     * guest time in the hold maps to the guest time at its entry, so the cutoff moves there. */
    const uint64_t entry_us = s_host_pump_entry_pace_ns >= s_clock_epoch_ns
        ? (s_host_pump_entry_pace_ns - s_clock_epoch_ns) / 1000u : 0u;
    if (s_readout_old_clock_us > entry_us) s_readout_old_clock_us = entry_us;
    sched_pause_exclude(held_ns, held_pace_ns);
    /* The hold took out the pump's whole interval [entry, leave) on the raw host clock. What is
     * still owed of the away periods is their union outside that interval: a period that began
     * before the pump, or ran past it, loses only the part the hold covers, however many
     * periods or nested pumps there were. */
    sched_away_settle(1, s_host_pump_entry_raw_ns, leave_raw_ns);
    if (s_pause_count == UINT64_MAX) {
        fprintf(stderr, "SR_PAUSE: pause diagnostics overflow\n");
        fflush(stderr);
        abort();
    }
    s_pause_count++;
    if (s_host_block_count < UINT64_MAX) s_host_block_count++;
    /* A hold is a pause for the speed readout too: the window open across it is discarded. */
    if (g_ace_on) ace_pause_readout();
    fprintf(stderr, "SR_PAUSE: the window system held the event pump for %llu ms; the guest was "
                    "paused for it (vcount=%u vtime_us=%llu holds=%llu audio=%s)\n",
            (unsigned long long)(held_ns / 1000000u), (unsigned)sr_display_vcount(),
            (unsigned long long)s_vtime_us, (unsigned long long)s_host_block_count,
            s_host_pump_audio_stopped ? "stopped" : "not stopped");
    fflush(stderr);
}

static SrPauseFrame sched_pause_script_frame(uint64_t deadline_ns) {
    const uint64_t now = host_now_ns();
    if (now >= deadline_ns) return SR_PAUSE_FRAME_RESUME;
    uint64_t delay_ns = deadline_ns - now;
    if (delay_ns > 16683333u) delay_ns = 16683333u;
    sched_host_delay_ns(delay_ns);
    return host_now_ns() >= deadline_ns ? SR_PAUSE_FRAME_RESUME : SR_PAUSE_FRAME_CONTINUE;
}

/* The request opens no pause after all: the running thread gets its slice back. */
static void sched_pause_drop_request(void) {
    s_pause_requested = 0;
    s_pause_requested_duration_ms = 0;
    s_pause_script_timed = 0;
    atomic_store_explicit(&sr_timeslice, TIMESLICE, memory_order_relaxed);
}

/* Going to another window never stops an online session (#5865). The window asks when it makes the
 * request; one may have opened since. */
static int sched_pause_not_in_session(SrPauseSource source) {
    return source == SR_PAUSE_SRC_FOCUS_LOST && sr_sched_pause_host &&
           sr_sched_pause_host->online_session && sr_sched_pause_host->online_session();
}

static int sched_pause_run(void) {
    if (s_pause_requested && sched_pause_not_in_session(s_pause_source)) {
        sched_pause_drop_request();
        fprintf(stderr, "SR_PAUSE: dropped reason=online_session source=%s vcount=%u\n",
                sched_pause_source_name(s_pause_source), (unsigned)sr_display_vcount());
        fflush(stderr);
    }
    /* A pause asked for before the game went into its room: the menu opens over the game. */
    if (s_pause_requested && sched_pause_check(s_pause_source) == SR_PAUSE_ACCEPTED &&
        sched_pause_game_goes_on(s_pause_source)) {
        sched_pause_drop_request();
        (void)sched_pause_open_menu_over_game(s_pause_source);
    }
    const SrPauseVerdict verdict = s_pause_requested ? sched_pause_check(s_pause_source)
                                                    : SR_PAUSE_ACCEPTED;
    if (verdict != SR_PAUSE_ACCEPTED) {
        sched_pause_log_refusal(s_pause_source, verdict);
        sched_pause_drop_request();
        s_pause_exit_reason = verdict == SR_PAUSE_REFUSED_STOPPING
            ? SR_PAUSE_EXIT_STOP : SR_PAUSE_EXIT_NONE;
        if (s_pause_exit_reason == SR_PAUSE_EXIT_STOP) return s_pause_exit_reason;
    }
    if (!s_pause_requested) {
        if (!sched_backgrounded() && !sched_away_pending()) return SR_PAUSE_EXIT_NONE;
        s_pause_source = SR_PAUSE_SRC_BACKGROUND;
        s_pause_request_ns = host_now_ns();
    }

    const uint64_t t0 = sched_pause_begin();
    const uint64_t duration_ns = s_pause_requested_duration_ms * 1000000u;
    const uint64_t deadline_ns = duration_ns > UINT64_MAX - t0 ? UINT64_MAX : t0 + duration_ns;
    int reason = SR_PAUSE_EXIT_RESUME;
    int resume = !s_pause_requested;
    for (;;) {
        const int away = sched_backgrounded();
        if (resume && !away) break;
        if (sr_sched_stop_requested && sr_sched_stop_requested()) {
            reason = SR_PAUSE_EXIT_STOP;
            break;
        }
        if (sr_sched_pause_host && sr_sched_pause_host->paused_pass) sr_sched_pause_host->paused_pass();
        if (sr_sched_pause_keep_alive) sr_sched_pause_keep_alive();
        /* Neither the menu nor the guest gets input while away. Keep the
         * same audio hold and time interval even if Resume was just chosen. */
        if (away) {
            sr_sched_pause_host->drain();
            continue;
        }
        SrPauseFrame frame = (sr_sched_pause_host && sr_sched_pause_host->frame)
            ? sr_sched_pause_host->frame()
            : sched_pause_script_frame(deadline_ns);
        /* A presenter frame paces and pumps the window; a scripted step still decides
         * when its pause ends. */
        if (frame != SR_PAUSE_FRAME_RESUME && s_pause_script_timed && host_now_ns() >= deadline_ns)
            frame = SR_PAUSE_FRAME_RESUME;
        if (frame == SR_PAUSE_FRAME_RESUME) {
            resume = 1;
            if (sr_sched_pause_host && sr_sched_pause_host->drain)
                sr_sched_pause_host->drain();
        }
    }
    sched_pause_end(t0, reason);
    return reason;
}

/* The program's start arguments wait on the host until its first thread exists, so they take no
 * guest memory from that thread's stack. */
static uint8_t *s_root_args;
static uint32_t s_root_args_size;

int sched_set_root_arguments(const void *bytes, uint32_t size) {
    free(s_root_args);
    s_root_args = NULL;
    s_root_args_size = 0;
    if (!bytes || !size || size > SR_USER_RAM_END - SR_STACK_ARENA_FLOOR) return 0;
    s_root_args = (uint8_t *)malloc(size);
    if (!s_root_args) return 0;
    memcpy(s_root_args, bytes, size);
    s_root_args_size = size;
    return 1;
}

/* Writes the waiting arguments where sched_start_thread puts a thread's block, directly under k0,
 * and lets the host copy go. 0 without a thread or when its stack is too small for them. */
static uint32_t sched_place_root_arguments(const TCB *t) {
    const uint32_t rounded = (s_root_args_size + 15u) & ~15u;
    uint32_t at = 0;
    if (t && s_root_args && rounded <= t->k0_init - t->stack_base) {
        at = t->k0_init - rounded;
        memcpy(SR_HOST(at), s_root_args, s_root_args_size);
    }
    free(s_root_args);
    s_root_args = NULL;
    s_root_args_size = 0;
    return at;
}

/* The scheduler loop. Runs on the main (converted) fiber. Creates the entry thread, then keeps
 * resuming the highest-priority ready thread until none remain runnable. Returns 0 once the
 * loop ends, SCHED_RUN_NO_ENTRY_THREAD when the entry thread could not be created, and
 * SCHED_RUN_GUEST_DEADLOCK when it ended in a GUEST_DEADLOCK (sched_classify_end), so the
 * driver ends those runs with a failure status instead of a clean exit. */
int sched_run(uint32_t entry, uint32_t arglen, uint32_t argp) {
#ifdef __3DS__
    if (!s_sched_coro) {
        fprintf(stderr, "LITE_SCHEDULER_STACK_UNAVAILABLE\n");
        return SCHED_RUN_NO_ENTRY_THREAD;
    }
#endif
    sched_pause_script_load();
    const int restored = sr_sched_state_restore && sr_sched_state_restore();
    /* A restored run (state_direct.h) already has its threads, the module_start one included. */
    uint32_t uid = restored ? 0u : sched_create_thread_ex(entry, s_module_start_priority,
                                          s_module_start_stack_size, s_module_start_attr,
                                          s_module_start_name);
    TCB *t0 = uid ? tcb_by_uid(uid) : NULL;
    const uint32_t root_args_size = s_root_args_size;
    const uint32_t root_args = sched_place_root_arguments(t0);
    if (!restored && !t0) {
        /* The module record's thread parameters (sched_set_module_start_thread) are the
         * title's: a stack no free range holds, or a priority creation refuses, stops here by
         * name instead of running nothing. */
        fprintf(stderr, "SCHED: module_start thread create failed (entry=0x%08x priority=%d "
                        "stack=0x%x attr=0x%x); no guest thread runs\n",
                entry, s_module_start_priority, s_module_start_stack_size, s_module_start_attr);
        fflush(stderr);
        return SCHED_RUN_NO_ENTRY_THREAD;
    }
    if (t0) {
        t0->module_start = 1;
        /* The entry (module_start) keeps the driver-seeded state -- real sp, gp, and module args
         * -- rather than the synthetic thread stack. With no seeded $gp it starts with the
         * module's own, as the module manager sets it before creating the thread. */
        memcpy(&t0->saved, s_cpu, sizeof(CpuState));
        if (!t0->saved.r[28] && s_module_start_gp) t0->saved.r[28] = t0->gp_init = s_module_start_gp;
        arglen = s_cpu->r[4]; argp = s_cpu->r[5];
        if (root_args_size) {
            if (!root_args) {
                fprintf(stderr, "SCHED_ROOT_ARGUMENTS_TOO_LARGE: %u bytes\n", root_args_size);
                return SCHED_RUN_NO_ENTRY_THREAD;
            }
            arglen = root_args_size;
            argp = root_args;
        }
        sched_start_thread(uid, arglen, argp);
    }

    static const char *stn[] = {"DORMANT", "READY", "RUNNING", "WAIT_DELAY", "WAIT_OBJ"};
    unsigned long long iters = 0;
    int run_status = 0;   /* SCHED_RUN_GUEST_DEADLOCK when the run ends in a deadlock (#3382) */
    const int sched_dump = getenv("SCHED_DUMP") != NULL;   /* once, not per pass (#1296) */
    /* Idle no-progress accounting; see the guard in the idle path below. */
    uint64_t idle_vbl_mark = s_vbl_count;
    int idle_no_progress = 0;
    /* a thread ran, or more than a handler was ahead */
    if (!restored) s_vbl_handler_mark = s_vbl_handler_count;
    if (sr_perf_enabled) sr_perf_sched_state(SR_PERF_SCHED_IDLE, 0u);
    for (;;) {
        if (s_guest_reset_requested) break;
        /* An opt-in player acceptance run stops after its requested number of
         * successful window presentations. The guest is not resumed again. */
        if (sr_sched_stop_requested && sr_sched_stop_requested()) break;
        if (sched_pause_pending() && sched_pause_run() == SR_PAUSE_EXIT_STOP) break;
        sched_pump_host_window();   /* every pass, so a guest that only waits still pumps */
        if (sched_backgrounded() || sched_away_pending()) continue;
        if (sr_sched_state_point) sr_sched_state_point();   /* no guest thread runs here */
        if (sched_dump && (++iters % 400000) == 0) {
            fprintf(stderr, "--- sched dump (tick=%llu) ---\n", (unsigned long long)s_tick);
            for (int i = 0; i < s_ntcb; i++)
                fprintf(stderr, "  uid 0x%x entry 0x%08x %s prio %d wait_obj 0x%x\n",
                        s_tcb[i].uid, s_tcb[i].entry, stn[s_tcb[i].state], s_tcb[i].priority, s_tcb[i].wait_obj);
        }
        scheduler_keep_time_at_dispatch();
        int idx = pick_next();
        if (idx < 0) {
            if (sr_perf_enabled) sr_perf_sched_state(SR_PERF_SCHED_IDLE, 0u);
            sr_rt_phase = SR_RT_PHASE_SCHED;
            sched_idle_wait();
            scheduler_service_pending();
            idx = pick_next();
        }
        if (idx < 0) {
            /* Still nothing. Stop only when nothing can be woken at all -- by a
             * deadline, or by the runtime's own VBLANK source. */
            const SchedIdleState idle = sched_classify_idle();
            const uint64_t soonest = idle.soonest;

            /* Only a guest VBLANK handler can still ready a thread (#5926). */
            const int handler_only = soonest == SCHED_WAIT_FOREVER && !idle.vblank_can_wake;
            const uint32_t handler_vblanks = s_vbl_handler_count - s_vbl_handler_mark;

            if (idle.unwakeable ||
                (handler_only && handler_vblanks >= SCHED_IDLE_HANDLER_VBLANK_LIMIT)) {
                char handler_note[80] = "";
                if (handler_vblanks)
                    snprintf(handler_note, sizeof(handler_note),
                             " (a VBLANK handler ran on %u VBLANKs and woke none)", handler_vblanks);
                /* Nothing the runtime can still wake: name how the run ends (#3382), then
                 * the thread table. Only a deadlock ends it as a failure. */
                const SchedEndState end = sched_classify_end();
                if (end.kind == SCHED_END_THREADS_ENDED)
                    fprintf(stderr, "GUEST_THREADS_ENDED: every guest thread has ended; nothing "
                                    "is left to run\n");
                else if (end.kind == SCHED_END_THREADS_ASLEEP)
                    fprintf(stderr, "GUEST_THREADS_ASLEEP: %d guest thread(s) sleep and nothing "
                                    "left can wake one%s; nothing is left to run\n",
                            end.asleep, handler_note);
                else if (idle.waiting_on_vblank)
                    fprintf(stderr, "GUEST_DEADLOCK: %d guest thread(s) wait and nothing the "
                                    "runtime runs can wake one (a wait on VBLANK, whose source "
                                    "cannot fire: interrupts_enabled=%d vbl_next_us=%s); the "
                                    "run stops here\n",
                            end.waiting, s_interrupts_enabled,
                            s_vbl_next_us == UINT64_MAX ? "saturated" : "live");
                else
                    fprintf(stderr, "GUEST_DEADLOCK: %d guest thread(s) wait and nothing the "
                                    "runtime runs can wake one%s; the run stops here\n",
                            end.waiting, handler_note);
                sched_dump_threads();
                if (end.kind == SCHED_END_DEADLOCK) {
                    sched_record_deadlock_stop();
                    run_status = SCHED_RUN_GUEST_DEADLOCK;
                }
                break;   /* nothing the runtime can still wake */
            }

            /* Bounded final guard. Not a timeout: the unit is delivered VBLANKs.
             * A healthy idle iteration delivers exactly one edge and wakes its
             * waiters, so a run of iterations that delivers none and readies
             * nobody means the source stopped for a reason not enumerated
             * above. Report it with the same dump rather than looping forever. */
            /* A finite deadline is its own progress source.  It may be longer than
             * the VBLANK watchdog window when the display source is masked or
             * saturated, but the scheduler must still advance to and honor it. */
            if (soonest == SCHED_WAIT_FOREVER &&
                s_vbl_count == idle_vbl_mark) {
                if (++idle_no_progress >= SCHED_IDLE_NO_PROGRESS_LIMIT) {
                    fprintf(stderr, "GUEST_DEADLOCK: %d idle iterations delivered no VBLANK and "
                                    "readied no thread; the run stops here\n",
                            SCHED_IDLE_NO_PROGRESS_LIMIT);
                    sched_dump_threads();
                    sched_record_deadlock_stop();
                    run_status = SCHED_RUN_GUEST_DEADLOCK;
                    break;
                }
            } else {
                idle_vbl_mark = s_vbl_count;
                idle_no_progress = 0;
            }

            /* The next pass steps the clock to the next VBLANK (sched_idle_wait) on every clock. */
            if (handler_only) continue;
            s_vbl_handler_mark = s_vbl_handler_count;   /* its limit starts once nothing else is ahead */

            if (!s_pace_on) {                     /* turbo: jump the clock over the wait */
                if (soonest == SCHED_WAIT_FOREVER && idle.vblank_can_wake) {
                    sched_turbo_advance_to_vblank();
                } else if (soonest > s_vtime_us) {
                    /* A long wait may span more edges. Let the next idle
                     * pass deliver each one before advancing past it. */
                    if (soonest >= s_vbl_next_us) continue;
                    s_vtime_us = soonest;
                }
                /* The jump may have reached an alarm, GE or VTimer deadline (the timer sources
                 * sched_classify_idle counted): its handler is what readies the waiter, and it
                 * only runs from an interrupt-service step. */
                if (s_alarm_live || sched_ge_next_deadline() != SCHED_WAIT_FOREVER ||
                    scheduler_vtimer_due())
                    scheduler_service_pending();
                /* A deadline reached need not ready anyone: a timer's handler that only counts,
                 * or a wait of a suspended thread (#4083). The next pass waits for what is still
                 * ahead, gives an enabled VBLANK handler its limit (#5926), or
                 * names the end when nothing is. */
                idx = pick_next();
                if (idx < 0) continue;
            } else {
                continue;   /* paced: keep delivering vblanks; real time reaches the deadline */
            }
        } else {
            idle_no_progress = 0;
            idle_vbl_mark = s_vbl_count;
        }
        s_vbl_handler_mark = s_vbl_handler_count;   /* a thread is ready, also when the jump made it so */
        /* The idle path above can deliver the VBLANK that latches a pause request
         * (the pause script, a presenter request) and ready that edge's waiter in
         * the same iteration. Rendezvous at the loop top before resuming anyone:
         * the switch-in below grants a fresh slice, which would let the woken
         * thread run a whole frame past the request boundary. */
        if (sched_pause_pending()) continue;
        /* So is a stop raised in this pass (by the window pumped above, a pause that ended on
         * a quit, a GE capture finished in an idle VBLANK): no thread gets a fresh slice after
         * it (#1377). */
        if (sr_sched_stop_requested && sr_sched_stop_requested()) break;
        TCB *t = &s_tcb[idx];
        uint32_t previous_uid = 0;
        if (sr_perf_enabled && s_cur >= 0 && s_cur < s_ntcb)
            previous_uid = s_tcb[s_cur].uid;
        s_cur = idx;
        SCHED_LIVENESS_OWNER(t->uid);
        t->state = TH_RUNNING;
        sched_load_thread_context(t);      /* load this thread's registers */
        atomic_store_explicit(&sr_timeslice, TIMESLICE, memory_order_relaxed);          /* a fresh slice for this run (the counter is global) */
        sched_preempt_timer_arm();          /* this thread's stronger waiters, for the timer */
        if (!t->started) {
            t->started = 1;
            /* Guest calls become native C calls, so a deep guest call chain needs a deep host
             * stack. Reserve a large coroutine stack (committed on demand) to match.
             *
             * The reservation is lazy, but 64 MB for each of many threads can still fail on a
             * host whose page file or address space is constrained, so sr_coro_create may
             * return NULL. Switching to a NULL coroutine would crash, so a failure is reported
             * and the run aborts: a thread that never started cannot be recovered. */
            t->coro = sr_coro_create(coro_body, t, SR_GUEST_CORO_STACK_SIZE);
            if (!t->coro) {
                fprintf(stderr, "sched_run: sr_coro_create failed for uid=0x%x entry=0x%08x "
                        "-- cannot continue\n",
                        t->uid, t->entry);
                fflush(stderr);
#ifdef __3DS__
                fprintf(stderr, "LITE_GUEST_STACK_UNAVAILABLE uid=0x%x bytes=%zu\n",
                        t->uid, SR_GUEST_CORO_STACK_SIZE);
                exit(EXIT_FAILURE);
#elif defined(SR_CORO_HOST_STACK)
                exit(EXIT_FAILURE);
#else
                abort();
#endif
            }
            /* The new stack may reuse the range of one released earlier, which a cached
             * direct-call host-stack window could still describe (#855, recomp.h). */
            sr_host_stack_window_clear();
        }
        g_hle_depth = t->hle_depth;
        sr_rt_phase = t->rt_phase;
        sr_import_active = t->import_active;
        sr_import_nid = t->import_nid;
        sr_service_call = t->service_call;
        if (sr_perf_enabled) {
            sr_perf_sched_state(SR_PERF_SCHED_RUNNING, t->uid);
            sr_perf_sched_switch(previous_uid, t->uid);
            sr_perf_guest_begin();
        }
        t->aot_return_boundary_stack.guest_top = t->stack_base + t->stack_size;
        sr_aot_return_boundary_stack_swap(&t->aot_return_boundary_stack);
        sr_exec_slice_begin(t->exec_tier);
        sr_coro_switch(t->coro);           /* run until it yields/blocks/exits */
        t->exec_tier = sr_exec_slice_end();
        t->pc_stale = !s_pause_switch_from_yield;
        sr_aot_return_boundary_stack_swap(&t->aot_return_boundary_stack);
        if (sr_perf_enabled) sr_perf_guest_end();
        t->hle_depth = g_hle_depth;
        t->rt_phase = sr_rt_phase;
        t->import_active = sr_import_active;
        t->import_nid = sr_import_nid;
        t->service_call = sr_service_call;
        sr_import_active = 0;
        sr_import_nid = 0;
        sr_service_call = (SrServiceCall){0u, 0u, 0u, NULL};
        g_hle_depth = 0;
        /* A coroutine cannot destroy itself from inside sched_exit_current;
         * reap it as soon as control is back on the scheduler coroutine. This
         * covers both ordinary ExitThread and ExitDeleteThread. */
        if (t->state == TH_DORMANT && t->coro)
            sched_destroy_thread_coro(t);
        s_cur = -1;
        s_tick++;
        sr_rt_phase = SR_RT_PHASE_SCHED;
    }
    return run_status;
}
