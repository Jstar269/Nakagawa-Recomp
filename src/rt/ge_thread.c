// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

/* The GE thread (#4276). ge_thread.h has the contract. */

#include "ge_thread.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "perf.h"

void ge_run_outcome_take(GeRunOutcome *out, uint32_t next, int stopped) {
    memset(out, 0, sizeof(*out));
    out->next = next;
    out->signal = g_ge_signal_state;
    out->stopped = stopped;
    out->dispatches = ge_take_signal_dispatches(out->dispatch, GE_SIGNAL_DISPATCH_MAX, &out->suspended);
    out->faulted = ge_take_signal_fault(out->fault, sizeof(out->fault));
}

/* The runtimes with SDL3, as sched.c's SCHED_HOST_SDL3 tells them: the others have no host thread
 * to give the GE, and say so by name. */
#if defined(SR_SDL3VK) || defined(__3DS__)

#include <SDL3/SDL_error.h>
#include <SDL3/SDL_mutex.h>
#include <SDL3/SDL_thread.h>
#include <SDL3/SDL_timer.h>

/* Everything below is guarded by the mutex, except the two atomics (written under it, read without)
 * and s_stats.lists and its waits (the runtime thread's alone). */
static SDL_Mutex *s_mutex;
static SDL_Condition *s_work;        /* the thread has something to do */
static SDL_Condition *s_change;      /* a run ended, or a queued stall address was taken */
static int s_state;                  /* 0 not started, 1 running, -1 unavailable */

static int s_open;                   /* a list is open */
static int s_fresh;                  /* ... and its first run has not started */
static int s_running;                /* inside a run */
static int s_fatal;                  /* the process must end; the thread stays where it is */
static GeThreadList s_list;
static GeThreadFence s_fence[GE_THREAD_FENCES];
static unsigned s_fence_head, s_fence_count;
static GeThreadResult s_result;
static atomic_int_least32_t s_closed;   /* the open list closed */
static atomic_int_least32_t s_quiet = 1;
static GeThreadStats s_stats;
static int s_stepping;               /* the last wait step ended early: the next goes on with it */

/* No one asks a run on this thread to stop early: the guest's stronger threads run beside it. The
 * flag still lets a run past ge.c's slice of commands stop and go on (ge_run_list_until). */
static atomic_int_least32_t s_never_stop;

static int thread_quiet_locked(void) {
    return !s_open || atomic_load_explicit(&s_closed, memory_order_relaxed) ||
           (!s_running && !s_fresh && s_fence_count == 0u);
}

static void thread_publish_locked(void) {
    atomic_store_explicit(&s_quiet, thread_quiet_locked(), memory_order_release);
}

/* Charge a run to the SR_GE_TIMING timeline, as hle_ge.c's ge_timing_add_clk does. */
static uint64_t thread_charge(uint64_t busy_ns, const GeThreadFence *fence, double clk) {
    if (busy_ns < fence->now_ns) busy_ns = fence->now_ns;
    if (clk > 0.0) busy_ns += (uint64_t)(clk * 1000.0 / (double)fence->bus_mhz + 0.5);
    return busy_ns;
}

static int SDLCALL ge_thread_main(void *unused) {
    (void)unused;
    ge_thread_adopt_current();
    sr_perf_exclude_thread();   /* the perf counters are the runtime thread's alone */
    /* The runtime thread asks for the same (sched.c sched_host_thread_raise): it waits for this
     * one at every gate, so on a busy host a lower priority here would hold it back there. A host
     * that refuses said so for that thread. */
    (void)SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_HIGH);
    SDL_LockMutex(s_mutex);
    for (;;) {
        if (thread_quiet_locked()) {
            SDL_WaitCondition(s_work, s_mutex);
            continue;
        }
        uint32_t pc = s_result.run.next;
        int resume = 1;
        GeThreadFence fence;
        if (s_fresh) {
            s_fresh = 0;
            pc = s_list.pc;
            resume = s_list.resume;
            g_ge_signal_state = s_list.signal;
            fence = s_list.first;
        } else {
            fence = s_fence[s_fence_head];
            s_fence_head = (s_fence_head + 1u) % GE_THREAD_FENCES;
            s_fence_count--;
        }
        const GeThreadList list = s_list;
        uint64_t busy_ns = s_result.busy_until_ns;
        s_running = 1;
        SDL_BroadcastCondition(s_change);
        SDL_UnlockMutex(s_mutex);

        GeRunOutcome run;
        unsigned long long runs = 0;
        const uint64_t from = SDL_GetTicksNS();
        for (;;) {
            int stopped = 0;
            g_ge_stall_addr = fence.stall;
            g_ge_signal_stack_limit = list.signal_stacks;
            g_ge_signal_handler = list.signal_handler;
            const uint32_t next = ge_run_list_until(pc, resume, &s_never_stop, &stopped);
            g_ge_stall_addr = 0;
            g_ge_signal_handler = 0;
            runs++;
            if (list.timing) busy_ns = thread_charge(busy_ns, &fence, ge_timing_run_clk());
            ge_run_outcome_take(&run, next, stopped);
            if (!stopped || run.faulted || run.dispatches) break;
            pc = next;           /* the slice ran out: go on to the same stall address */
            resume = 1;
        }
        const uint64_t ran_ns = SDL_GetTicksNS() - from;

        SDL_LockMutex(s_mutex);
        s_running = 0;
        s_result.run = run;
        s_result.stall = fence.stall;
        s_result.busy_until_ns = busy_ns;
        s_stats.runs += runs;
        s_stats.run_ns += ran_ns;
        if (run.next == 0u || run.faulted || run.dispatches)
            atomic_store_explicit(&s_closed, 1, memory_order_release);
        thread_publish_locked();
        SDL_BroadcastCondition(s_change);
    }
    return 0;
}

/* A process that ends with a list in flight waits for it before its exit handlers take the GE,
 * the renderer and guest memory apart. */
static void thread_at_exit(void) { ge_thread_gate(GE_THREAD_WAIT_END); }

/* A fatal end reached on the GE thread. The runtime thread ends the process, as it would have in
 * the synchronous call; this one keeps still until then. */
static void thread_fatal(void) {
    SDL_LockMutex(s_mutex);
    s_fatal = 1;
    atomic_store_explicit(&s_closed, 1, memory_order_release);
    atomic_store_explicit(&s_quiet, 1, memory_order_release);
    SDL_BroadcastCondition(s_change);
    SDL_UnlockMutex(s_mutex);
    for (;;) SDL_Delay(1000u);
}

int ge_thread_start(void) {
    if (s_state) return s_state > 0;
    s_mutex = SDL_CreateMutex();
    s_work = SDL_CreateCondition();
    s_change = SDL_CreateCondition();
    ge_thread_set_owner_hooks(ge_thread_wait, thread_fatal);
    SDL_Thread *thread = s_mutex && s_work && s_change
        ? SDL_CreateThread(ge_thread_main, "nk-ge", NULL) : NULL;
    if (!thread) {
        fprintf(stderr, "GE_THREAD: unavailable (%s); display lists run on the guest's thread\n",
                SDL_GetError());
        ge_thread_set_owner_hooks(NULL, NULL);
        if (s_change) SDL_DestroyCondition(s_change);
        if (s_work) SDL_DestroyCondition(s_work);
        if (s_mutex) SDL_DestroyMutex(s_mutex);
        s_change = s_work = NULL;
        s_mutex = NULL;
        s_state = -1;
        return 0;
    }
    SDL_DetachThread(thread);
    atexit(thread_at_exit);
    s_state = 1;
    return 1;
}

void ge_thread_open(const GeThreadList *list) {
    if (!g_ge_thread_busy) ge_thread_set_busy(1);   /* before the thread can run */
    s_stats.lists++;
    SDL_LockMutex(s_mutex);
    s_list = *list;
    s_open = 1;
    s_fresh = 1;
    s_fence_head = s_fence_count = 0u;
    memset(&s_result, 0, sizeof(s_result));
    s_result.busy_until_ns = list->busy_until_ns;
    atomic_store_explicit(&s_closed, 0, memory_order_relaxed);
    thread_publish_locked();
    SDL_SignalCondition(s_work);
    SDL_UnlockMutex(s_mutex);
}

/* On the runtime thread, once the GE thread has stopped. */
static void thread_took_back(int fatal) {
    if (fatal) {
        fprintf(stderr, "GE_THREAD: the GE thread stopped the run (see the line above)\n");
        fflush(stderr);
        exit(EXIT_FAILURE);
    }
    if (g_ge_thread_busy) ge_thread_set_busy(0);
}

static int thread_room_locked(void) {
    return thread_quiet_locked() || s_fence_count < GE_THREAD_FENCES;
}

int ge_thread_fence(const GeThreadFence *fence) {
    /* The flag may only change while the thread is stopped, so it is taken back and handed over
     * again only when the thread had nothing left to do. */
    if (atomic_load_explicit(&s_closed, memory_order_acquire)) return 0;
    if (!g_ge_thread_busy) ge_thread_set_busy(1);
    SDL_LockMutex(s_mutex);
    const int joined = atomic_load_explicit(&s_closed, memory_order_relaxed) ? 0
                     : s_fence_count == GE_THREAD_FENCES ? -1 : 1;
    if (joined > 0) {
        s_fence[(s_fence_head + s_fence_count) % GE_THREAD_FENCES] = *fence;
        s_fence_count++;
        thread_publish_locked();
        SDL_SignalCondition(s_work);
    }
    SDL_UnlockMutex(s_mutex);
    return joined;
}

int ge_thread_closed(void) { return atomic_load_explicit(&s_closed, memory_order_acquire) != 0; }
int ge_thread_quiet(void) { return atomic_load_explicit(&s_quiet, memory_order_acquire) != 0; }

/* Wait until `done`; a step gives up after about a millisecond, however often the thread reports a
 * change meanwhile. The steps of one wait count as one. */
static int thread_wait(GeThreadWait why, int step, int (*done)(void)) {
    if (s_state <= 0) return 1;
    SDL_LockMutex(s_mutex);
    int is_done = done();
    if (!is_done) {
        const uint64_t from = SDL_GetTicksNS();
        do {
            if (!step) SDL_WaitCondition(s_change, s_mutex);
            else if (SDL_GetTicksNS() - from >= 1000000u ||
                     !SDL_WaitConditionTimeout(s_change, s_mutex, 1)) break;
        } while (!done());
        is_done = done();
        if (!s_stepping) s_stats.waits[why]++;
        s_stats.wait_ns[why] += SDL_GetTicksNS() - from;
    }
    s_stepping = !is_done;
    const int quiet = thread_quiet_locked();
    const int fatal = s_fatal;
    s_fatal = 0;   /* reported once: the exit handlers pass gates of their own */
    SDL_UnlockMutex(s_mutex);
    if (quiet) thread_took_back(fatal);
    return is_done;
}

void ge_thread_wait(GeThreadWait why) { (void)thread_wait(why, 0, thread_quiet_locked); }
int ge_thread_wait_step(GeThreadWait why) { return thread_wait(why, 1, thread_quiet_locked); }
int ge_thread_wait_room_step(GeThreadWait why) { return thread_wait(why, 1, thread_room_locked); }

void ge_thread_take(GeThreadResult *out) {
    ge_thread_wait(GE_THREAD_WAIT_QUEUE);
    SDL_LockMutex(s_mutex);
    *out = s_result;
    out->left = s_fence_count;
    for (unsigned i = 0; i < s_fence_count; i++)
        out->left_stall[i] = s_fence[(s_fence_head + i) % GE_THREAD_FENCES].stall;
    s_open = 0;
    s_fence_head = s_fence_count = 0u;
    atomic_store_explicit(&s_closed, 0, memory_order_relaxed);
    thread_publish_locked();
    SDL_UnlockMutex(s_mutex);
}

void ge_thread_stats(GeThreadStats *out) {
    if (s_state <= 0) {
        memset(out, 0, sizeof(*out));
        return;
    }
    SDL_LockMutex(s_mutex);
    *out = s_stats;
    SDL_UnlockMutex(s_mutex);
}

#else

int ge_thread_start(void) {
    static int said;
    if (!said) {
        said = 1;
        fprintf(stderr, "GE_THREAD: unavailable (this build has no SDL3, so no host thread); "
                        "display lists run on the guest's thread\n");
    }
    return 0;
}
void ge_thread_open(const GeThreadList *list) { (void)list; }
int  ge_thread_fence(const GeThreadFence *fence) { (void)fence; return 0; }
int  ge_thread_closed(void) { return 0; }
int  ge_thread_quiet(void) { return 1; }
void ge_thread_wait(GeThreadWait why) { (void)why; }
int  ge_thread_wait_step(GeThreadWait why) { (void)why; return 1; }
int  ge_thread_wait_room_step(GeThreadWait why) { (void)why; return 1; }
void ge_thread_take(GeThreadResult *out) { memset(out, 0, sizeof(*out)); }
void ge_thread_stats(GeThreadStats *out) { memset(out, 0, sizeof(*out)); }

#endif

void ge_thread_report(FILE *out) {
    static const char *const names[GE_THREAD_WAIT_COUNT] = {
        "sync", "queue", "vram_read", "vram_write", "cache", "vblank", "present", "state", "sched", "end",
    };
    GeThreadStats s;
    ge_thread_stats(&s);
    if (!s.lists) return;
    fprintf(out, "GE_THREAD: lists=%llu runs=%llu run_ms=%.1f waits", s.lists, s.runs,
            (double)s.run_ns / 1e6);
    for (int i = 0; i < GE_THREAD_WAIT_COUNT; i++)
        if (s.waits[i]) fprintf(out, " %s=%llu/%.1fms", names[i], s.waits[i], (double)s.wait_ns[i] / 1e6);
    fputc('\n', out);
}
