// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors
// Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
// Modified by Nakagawa Recomp contributors, 2026-08-11.
// See NOTICE.md for upstream lineage and modification provenance.
// Derived from PPSSPP (https://github.com/hrydgard/ppsspp), GPL-2.0-or-later
// Copyright (c) 2012- PPSSPP Project and contributors

/* The graphics engine's kernel interface: sceGe display lists, callbacks and EDRAM. Extracted
 * from hle.c on 2026-10-31 (#307). */

#include "hle_internal.h"
#include "ge_thread.h"
#include "state_direct.h" /* direct save states: the list queue (#2146) */

/* Bounded provenance trace for issue #143.  The missing post-match/menu panels
 * reproduce in both renderers, so the next useful split is whether the guest
 * submitted a display list at all.  Keep this separate from SR_GEDUMP: that
 * stream is intentionally broad and too noisy for a 35k-vblank route.
 *
 * SR_GE_ENQUEUE_TRACE=1 enables the trace.  Optional
 * SR_GE_ENQUEUE_TRACE_WINDOWS=a-b[,c-d...] restricts output to up to eight
 * inclusive vblank ranges.  An invalid, non-empty window string fails closed
 * (no trace records) instead of accidentally flooding stderr. */
#define GE_ENQUEUE_TRACE_MAX_WINDOWS 8

static int ge_enqueue_trace_in_window(void) {
    static int initialized;
    static int configured;
    static int valid;
    static uint32_t lo[GE_ENQUEUE_TRACE_MAX_WINDOWS];
    static uint32_t hi[GE_ENQUEUE_TRACE_MAX_WINDOWS];
    static int count;

    if (!ge_enqueue_trace_enabled()) return 0;
    if (!initialized) {
        initialized = 1;
        const char *windows = getenv("SR_GE_ENQUEUE_TRACE_WINDOWS");
        configured = windows != NULL && windows[0] != '\0';
        valid = !configured;
        if (configured) {
            const char *p = windows;
            valid = 1;
            while (*p && count < GE_ENQUEUE_TRACE_MAX_WINDOWS) {
                char *end = NULL;
                unsigned long first = strtoul(p, &end, 10);
                if (end == p || *end != '-' || first > UINT32_MAX) { valid = 0; break; }
                p = end + 1;
                unsigned long last = strtoul(p, &end, 10);
                if (end == p || last > UINT32_MAX || first > last) { valid = 0; break; }
                lo[count] = (uint32_t)first;
                hi[count] = (uint32_t)last;
                count++;
                p = end;
                if (*p == ',') p++;
                else if (*p != '\0') { valid = 0; break; }
            }
            if (*p != '\0' || count == 0) valid = 0;
            if (!valid) {
                fprintf(stderr,
                        "GE_ENQUEUE_TRACE: invalid SR_GE_ENQUEUE_TRACE_WINDOWS='%s' -- trace disabled\n",
                        windows);
            } else {
                for (int i = 0; i < count; i++)
                    fprintf(stderr, "GE_ENQUEUE_TRACE_WINDOW[%d]=%u-%u\n", i, lo[i], hi[i]);
            }
        }
    }
    if (!valid) return 0;
    if (!configured) return 1;
    for (int i = 0; i < count; i++)
        if (s_vcount >= lo[i] && s_vcount <= hi[i]) return 1;
    return 0;
}

static void ge_enqueue_trace_emit(CpuState *s, const char *op,
                                  uint32_t list_id, uint32_t list,
                                  uint32_t stall, uint32_t cbid) {
    if (!ge_enqueue_trace_in_window()) return;
    uint32_t uid = sched_current_uid();
    GeEnqueueTraceHle *prev_hle = ge_enqueue_trace_hle_slot(uid);
    GeEnqueueTraceCallback *prev_cb = ge_enqueue_trace_callback_slot(uid);
    fprintf(stderr,
            "GE_ENQUEUE_TRACE frame=%u op=%s thread=0x%x call_pc=0x%08x ra=0x%08x "
            "list_id=0x%08x list=0x%08x stall=0x%08x cbid=0x%08x "
            "prev_hle=%s/0x%08x@0x%08x,ra=0x%08x,frame=%u,seq=%llu "
            "prev_cb=0x%08x@0x%08x,frame=%u,seq=%llu\n",
            s_vcount, op, uid, ge_enqueue_trace_call_pc(s), s->r[31],
            list_id, list, stall, cbid,
            prev_hle->seq && prev_hle->name ? prev_hle->name : "none",
            prev_hle->seq ? prev_hle->nid : 0u,
            prev_hle->seq ? prev_hle->call_pc : 0u,
            prev_hle->seq ? prev_hle->ra : 0u,
            prev_hle->seq ? prev_hle->frame : 0u,
            (unsigned long long)prev_hle->seq,
            prev_cb->seq ? prev_cb->callback_uid : 0u,
            prev_cb->seq ? prev_cb->entry : 0u,
            prev_cb->seq ? prev_cb->frame : 0u,
            (unsigned long long)prev_cb->seq);
}

static void ge_enqueue_trace_result(CpuState *s, const char *op,
                                    uint32_t list_id, const char *outcome,
                                    uint32_t next_pc, int list_completed) {
    if (!ge_enqueue_trace_in_window()) return;
    fprintf(stderr,
            "GE_ENQUEUE_RESULT frame=%u op=%s thread=0x%x call_pc=0x%08x "
            "list_id=0x%08x outcome=%s next_pc=0x%08x "
            "complete=%d sig=0x%08lx prims=%lu "
            "through=%lu/%lu/%lu transform=%lu/%lu/%lu "
            "writes=%lu nonblack=%lu clearpx=%lu\n",
            s_vcount, op, sched_current_uid(), ge_enqueue_trace_call_pc(s),
            list_id, outcome, next_pc, list_completed,
            list_completed ? g_ge_list_sig : 0ul,
            list_completed ? g_ge_prim_count : 0ul,
            list_completed ? g_ge_list_through_cmds : 0ul,
            list_completed ? g_ge_list_through_vertices : 0ul,
            list_completed ? g_ge_list_through_sprites : 0ul,
            list_completed ? g_ge_list_transform_cmds : 0ul,
            list_completed ? g_ge_list_transform_vertices : 0ul,
            list_completed ? g_ge_list_transform_sprites : 0ul,
            list_completed ? g_list_writes : 0ul,
            list_completed ? g_list_nonblack : 0ul,
            list_completed ? g_list_clearpx : 0ul);
}

/* GE list-control values.  Every value below is PSP-measured on a PSP-3000 (6.61): the
 * acceptance-eligible 2026-10-15 re-run of the revised ge-break-continue probe (commit
 * c642039a, PSP-GE-CONTROL-001).  Each comment names the list state the cell measured;
 * a state the probe did not reach is marked UNMEASURED where the value is applied. */
#define GE_LIST_SYNC_STALLED 3u     /* sceGeListSync(qid, 1) on a list stalled at its start address, read after a BUSY dequeue; PSP-GE-CONTROL-001, PSP-measured 2026-10-15 (eligible re-run, probe c642039a). A list stalled partway through is UNMEASURED and reads the same value */
#define GE_LIST_SYNC_PAUSED 4u      /* sceGeListSync(qid, 1) on a list sceGeBreak(0) paused mid-draw; PSP-GE-CONTROL-001, PSP-measured 2026-10-15 (eligible re-run, probe c642039a). A list paused out of a stall, the only pause the runtime produces, is UNMEASURED and reads the same value */
#define GE_DRAW_SYNC_STALLED 3u     /* sceGeDrawSync(1) with one list stalled at its start address, read after a BUSY dequeue; PSP-GE-CONTROL-001, PSP-measured 2026-10-15 (eligible re-run, probe c642039a). A list stalled partway through is UNMEASURED */
#define GE_SYNC_DRAWING 2u          /* sceGeDrawSync(1) and sceGeListSync(qid, 1) on a list the GE is drawing, until its finish interrupt has been handled, then 0; PSP-3000 CASE=ge-timing C3, measured 2026-10-25 (issue #1296). Used by the opt-in SR_GE_TIMING model */
#define GE_DRAW_SYNC_PAUSED 2u      /* sceGeDrawSync(1) with a list sceGeBreak(0) paused mid-draw; PSP-GE-CONTROL-001, PSP-measured 2026-10-15 (eligible re-run, probe c642039a). A list paused out of a stall is UNMEASURED */
#define GE_ERROR_NO_ACTIVE_LIST 0x80000020u /* sceGeBreak(0) with no active list; PSP-GE-CONTROL-001, PSP-measured 2026-10-15 (eligible re-run, probe c642039a) */
#define GE_ERROR_INVALID_BREAK_MODE 0x80000107u /* sceGeBreak(-1), parameter untouched; PSP-GE-CONTROL-001, PSP-measured 2026-10-15 (eligible re-run, probe c642039a) */
#define GE_ERROR_INVALID_LIST_ID 0x80000100u /* sceGeListSync(qid, 1) on a list a sceGeBreak(1) reset removed; PSP-GE-CONTROL-001, PSP-measured 2026-10-15 (eligible re-run, probe c642039a) */
#define GE_ERROR_LIST_BUSY 0x80000021u /* sceGeListDeQueue on a stalled list; PSP-GE-CONTROL-001, PSP-measured 2026-10-15 (eligible re-run, probe c642039a). On a completed list too: PSP-GE-SYNC-001 ge-list-sync-completed-poll, captured */
#define GE_ERROR_INVALID_MODE 0x80000107u /* sceGeListSync(qid, 2), sceGeDrawSync(2) and sceGeDrawSync(-1); PSP-GE-SYNC-001 ge-sync-invalid-mode, captured 2026-10-31 */
#define GE_ERROR_OUT_OF_MEMORY 0x80000022u /* sceGeListEnQueue with all 64 lists in use, sceGeSetCallback with all 16 callbacks set; uofw src/kd/ge/ge.c _sceGeListEnQueue and sceGeSetCallback, UNMEASURED */
#define GE_ERROR_INVALID_INDEX 0x80000102u /* sceGeGetMtx(12); PSP-HLE-HPRM-002 hk-matrix-12, PSP-measured 2026-12-23 */
#define GE_ERROR_INVALID_CALLBACK_ID 0x80000100u /* sceGeUnsetCallback with an id outside the 16-entry table; uofw src/kd/ge/ge.c sceGeUnsetCallback, UNMEASURED */

/* Park the calling thread until the next GE list transition. Returns 1 to re-read the
 * list table; 0 with *result set when the wait ended without one (a released or
 * deleted wait) or cannot happen. A blocking sync that has no waitable guest thread can
 * never be completed by a producer thread; this runtime has no result for it, so the run
 * stops by name rather than report it complete. Interrupts or dispatch suspended by a
 * thread are refused before this (ge_sync_wait_error). */
static int ge_sync_block(const char *api, uint32_t *result) {
    if (!sched_guest_thread_running() || !sched_wait_permitted()) {
        *result = hle_unmodelled_stop(
            api, "blocking wait outside a waitable guest thread has no measured result");
        return 0;
    }
    sched_block_on(GE_SYNC_WAIT_OBJ);
    uint32_t woken = 0;
    if (sched_take_wake_result(&woken)) {
        *result = woken;
        return 0;
    }
    return 1;
}
/* pspautotests tests/gpu/ge/intrsuspend and tests/intr/waits.expected: a finish callback
 * or interrupt handler gets ILLEGAL_CONTEXT even if the GE has finished drawing. */
static uint32_t ge_sync_wait_error(void) {
    if (hle_in_interrupt_handler()) return SCE_KERNEL_ERROR_ILLEGAL_CONTEXT;
    return sched_wait_permitted() ? 0u : SCE_KERNEL_ERROR_CAN_NOT_WAIT;
}
static int s_ge_free_ready;                      /* the FIFO has been built */
uint64_t s_ge_list_order;

/* Queue ids: GE_LIST_ID_BASE with the slot in bits 6-11. The driver's ids are the list's
 * address XOR a per-boot mask (uofw sceGeInit); these keep their 0x35 prefix and name the
 * slot the same way, so ids repeat when slots do. */
#define GE_LIST_ID_BASE 0x35000000u
#define GE_LIST_ID_SLOT_SHIFT 6u

static uint32_t ge_list_id(int slot) { return GE_LIST_ID_BASE | ((uint32_t)slot << GE_LIST_ID_SLOT_SHIFT); }

/* The slot an id names, or -1 for an id no enqueue can return: 0x0badf00d and -1 read
 * 0x80000100 in both sync forms (PSP-GE-SYNC-001 ge-list-sync-unknown-poll and -wait). */
static int ge_list_slot(uint32_t id) {
    if ((id & ~((uint32_t)(GE_LIST_MAX - 1) << GE_LIST_ID_SLOT_SHIFT)) != GE_LIST_ID_BASE) return -1;
    return (int)((id >> GE_LIST_ID_SLOT_SHIFT) & (GE_LIST_MAX - 1u));
}

/* Every slot free, in slot order: the driver's queue at boot and after sceGeBreak(1). */
void ge_free_rebuild(void) {
    for (int i = 0; i < GE_LIST_MAX; i++) s_ge_free_slots[i] = (uint8_t)i;
    s_ge_free_head = 0;
    s_ge_free_count = GE_LIST_MAX;
    s_ge_free_ready = 1;
}

/* Only the head can owe a signal. It waits for the mask or the current handler to end. */
static GeListInfo *s_ge_masked_list;
static GeSignalDispatch s_ge_masked_signal;
static uint32_t s_ge_masked_gp;

/* Reset the list queue to its boot state and return the number of live slots. */
static void ge_async_drop(void);
unsigned ge_lists_reset(void) {
    ge_async_drop();
    s_ge_masked_list = NULL;
    const unsigned live = s_ge_free_ready ? GE_LIST_MAX - s_ge_free_count : 0u;
    memset(s_ge_lists, 0, sizeof(s_ge_lists));
    s_ge_list_done_bits = UINT64_MAX;
    s_ge_list_order = 0;
    s_ge_timing_drawing = 0;
    ge_free_rebuild();
    return live;
}

static int ge_free_pop(void) {
    if (!s_ge_free_ready) ge_free_rebuild();
    if (s_ge_free_count == 0u) return -1;
    int slot = s_ge_free_slots[s_ge_free_head];
    s_ge_free_head = (s_ge_free_head + 1u) % GE_LIST_MAX;
    s_ge_free_count--;
    return slot;
}

/* The active queue's head: the oldest list that is queued, stalled or paused, else -1. A list
 * that is drawing in the timing model has run its commands and does not hold the queue. */
static int ge_queue_head(void) {
    int head = -1;
    for (int i = 0; i < GE_LIST_MAX; i++) {
        int st = s_ge_lists[i].status;
        if ((st == GE_LIST_QUEUED || st == GE_LIST_STALLED || st == GE_LIST_PAUSED) &&
            (head < 0 || s_ge_lists[i].order < s_ge_lists[head].order))
            head = i;
    }
    return head;
}
uint64_t s_ge_busy_until_ns;       /* the modelled GE is busy until this guest time */
static uint64_t s_ge_timing_seq;          /* completion order between equal times */

static uint64_t ge_timing_now_ns(void) {
    sched_vtime_refresh();
    return sched_vtime_us() * 1000u;
}

/* Put `clk` GE clocks of work on the timeline, at the current bus clock. */
static void ge_timing_add_clk(double clk) {
    /* scePowerSetClockFrequency refuses a zero bus clock, so this is never 0. */
    uint32_t mhz = sr_power_bus_clock_mhz();
    uint64_t now = ge_timing_now_ns();
    if (s_ge_busy_until_ns < now) s_ge_busy_until_ns = now;
    if (clk > 0.0) s_ge_busy_until_ns += (uint64_t)(clk * 1000.0 / (double)mhz + 0.5);  /* nearest ns */
}

/* Charge the chunk the last ge_run_list call executed. */
static void ge_timing_charge_run(void) {
    ge_timing_add_clk(ge_timing_run_clk());
}

/* ---- lists on the GE thread (#4276, SR_GE_THREAD=1; ge_thread.h, ge_shared.h) ---------------
 *
 * A list's commands run on the GE thread while the guest goes on. Everything the guest is told
 * about the list is still decided here, on the runtime thread, from what the run left behind:
 *   - One list is in flight at a time, and stands in the table as a stalled one, the queue's
 *     head. A new stall address for it joins the thread's queue without waiting: the thread runs
 *     to each address in turn, as the synchronous calls would. A title that streams its list
 *     moves the stall address after every draw, so waiting there would leave no overlap.
 *   - Its result is collected (ge_async_collect) by the next sceGe call that can tell the
 *     difference, another enqueue included, or by the scheduler as a GE interrupt, the source
 *     SR_GE_TIMING's completions already use. Only then does the list complete, wake its waiters,
 *     run its signal and finish callbacks and start the next one, in the order the synchronous
 *     path does all of it.
 *   - Memory: every CPU access to VRAM waits for the thread first (ge_thread_gate), as do cache
 *     maintenance, a VBLANK's host work and a present. Main RAM has no such check: a guest that
 *     rewrites vertices, texels or list words of a list it has not synced with races the GE here,
 *     as it presumably does on a PSP (inferred, UNMEASURED). A list held at a SIGNAL for its handler has drawn only up to there
 *     when such a wait ends.
 * What differs from the synchronous path is when a finish callback runs: after the call that
 * enqueued the list, not inside it. So only a paced run uses the thread; the turbo and
 * deterministic clocks keep the synchronous path, and with it their replays. */
static struct {
    int active;            /* a list is in flight, or stopped on the GE thread at a stall address */
    int slot;
    uint64_t order;        /* its enqueue, which outlives a reused slot */
    uint32_t gp;           /* $gp of the context that ran it: its callbacks get it, as inline */
    uint32_t import_nid;   /* the import that ran it, which a named stop names */
    int interrupt;         /* the scheduler is collecting: its callbacks are the GE interrupt's */
    uint32_t collector;    /* the thread inside a collection, 0 none: see ge_async_collecting */
} s_ge_async;

/* Whether this thread is inside a collection. The list may still have to be told stall addresses
 * that the guest gave long ago (ge_async_collect), so no other thread runs before the end: one could
 * give the list a later address first. The thread's uid says it, not a flag: a finish callback may
 * end its thread inside the collection. */
static int ge_async_collecting(void) {
    const uint32_t uid = sched_current_uid();
    return uid != 0u && s_ge_async.collector == uid;
}

/* How the thread is used: off, by a paced run, or by the selftest (see sr_hle_test_ge_thread). */
enum { GE_ASYNC_OFF = 0, GE_ASYNC_PACED, GE_ASYNC_TEST_EAGER, GE_ASYNC_TEST_BOUNDARY };
static int s_ge_async_mode = -1;

static void ge_async_report(void) { ge_thread_report(stderr); }

static int ge_async_mode(void) {
    extern int sched_vbl_paced(void);
    if (s_ge_async_mode >= 0) return s_ge_async_mode;
    s_ge_async_mode = GE_ASYNC_OFF;
    const char *on = getenv("SR_GE_THREAD");
    if (!on || strcmp(on, "1") != 0) return s_ge_async_mode;
#ifdef SR_VERIFY
    fprintf(stderr, "GE_THREAD: off, a verify build replays the guest's memory\n");
#else
    if (!sched_vbl_paced()) {
        fprintf(stderr, "GE_THREAD: off, the turbo and deterministic clocks run display lists "
                        "inside the call\n");
    } else if (ge_thread_start()) {
        s_ge_async_mode = GE_ASYNC_PACED;
        sr_at_process_end(ge_async_report);
        fprintf(stderr, "GE_THREAD: on, display lists run on a host thread of their own "
                        "(developer switch SR_GE_THREAD=1, issue #4276)\n");
    }
#endif
    return s_ge_async_mode;
}

/* Whether the next run may leave this thread. What it may not leave for reads or records GE work
 * as it happens, on the runtime thread's own state. */
static int ge_async_allowed(void) {
    if (ge_async_mode() == GE_ASYNC_OFF || s_ge_async.active) return 0;
    const char *why = ge_thread_refusal();
    if (!why && sr_store_armed()) why = "a store watch";
    if (!why && sr_flight_class_enabled(SR_FLIGHT_CLASS_GE)) why = "the flight recorder's GE events";
    if (!why && ge_enqueue_trace_enabled()) why = "the enqueue trace";
    if (!why) return 1;
    static int said;
    if (!said) {
        said = 1;
        fprintf(stderr, "GE_THREAD: display lists run inside the call while %s is on "
                        "(said once)\n", why);
    }
    return 0;
}

static uint32_t ge_list_signal_func(uint32_t cbid);

static GeThreadFence ge_async_fence(uint32_t stall) {
    GeThreadFence f = { stall, 0u, 0u };
    if (ge_timing_on()) {
        f.bus_mhz = sr_power_bus_clock_mhz();
        f.now_ns = ge_timing_now_ns();
    }
    return f;
}

/* Hand the list in `slot` to the GE thread from `pc`, to its stall address. 0: run it here. */
static int ge_async_open(CpuState *s, int slot, uint32_t pc, int resume) {
    if (!ge_async_allowed()) return 0;
    GeListInfo *l = &s_ge_lists[slot];
    l->preempted = 0;
    l->current_pc = pc;
    const GeThreadList list = {
        .pc = pc, .resume = resume,
        .signal_stacks = l->signal_stacks,
        .signal = l->signal,
        .signal_handler = ge_list_signal_func(l->cbid),
        .timing = ge_timing_on(),
        .busy_until_ns = s_ge_busy_until_ns,
        .first = ge_async_fence(l->stall_addr),
    };
    s_ge_async.active = 1;
    s_ge_async.slot = slot;
    s_ge_async.order = l->order;
    s_ge_async.gp = s->r[28];
    s_ge_async.import_nid = sr_last_nid;
    ge_thread_open(&list);
    return 1;
}

static void ge_async_collect(CpuState *s, int interrupt);

/* Waiting for room and waiting for a result have the same switch boundary.
 * Preserve a pending timer through the whole handoff, including nested waits. */
static void ge_async_wait_preempt(void) {
    if (atomic_load_explicit(&sr_preempt_due, memory_order_relaxed) &&
        !s_ge_async.interrupt && !ge_async_collecting())
        sched_preempt_point();
}

/* Bring the table up to date: wait for the GE thread and collect, until nothing is in flight. A
 * stronger thread whose deadline comes meanwhile runs first, as it does during a list run here
 * (ge_list_run); it may collect the list itself, or start another. Inside a collection (the stall
 * addresses it hands on, ge_async_collect) this one belongs to it: what the scheduler collects is
 * the GE interrupt's to the last handler. Returns 0 when a handler stopped the run: the caller
 * then starts nothing more. */
static int ge_async_settle(CpuState *s, GeThreadWait why) {
    while (s_ge_async.active) {
        if (s->flow_kind != SR_FLOW_FATAL && !ge_thread_wait_step(why)) {
            ge_async_wait_preempt();
            continue;
        }
        ge_async_collect(s, s_ge_async.interrupt);
    }
    return s->flow_kind != SR_FLOW_FATAL;
}

/* The selftest's eager mode: the list is collected before the call that ran it returns, so every
 * test written for the synchronous path checks the thread as well. */
static void ge_async_call_done(CpuState *s) {
    if (s_ge_async_mode == GE_ASYNC_TEST_EAGER && !ge_signal_handler_running())
        ge_async_settle(s, GE_THREAD_WAIT_SCHED);
}

#ifdef SR_HLE_THREAD_SELFTEST
void (*sr_hle_test_ge_between_reads)(void);
void sr_hle_test_ge_wait_preempt(void) { ge_async_wait_preempt(); }
int sr_hle_test_ge_collecting(void) { return ge_async_collecting(); }
uint32_t sr_hle_test_ge_collector(void) { return s_ge_async.collector; }
#endif

/* The scheduler's side (hle.c ge_timing_next_deadline_us, ge_timing_service_due). A closed list is
 * a GE interrupt that is due now. While one still runs, an idle scheduler looks again after
 * GE_ASYNC_POLL_US; one stopped at its stall address waits for the guest and is no event. On a
 * clock that does not follow the host's (the selftest's boundary mode), a scheduler boundary waits
 * for the thread instead, so what the guest sees does not depend on the host's speed. */
#define GE_ASYNC_POLL_US 500u
uint64_t ge_async_next_deadline_us(void) {
    if (!s_ge_async.active) return UINT64_MAX;
    if (s_ge_async_mode == GE_ASYNC_TEST_BOUNDARY) ge_thread_wait(GE_THREAD_WAIT_SCHED);
    /* The worker publishes closed before quiet. Acquire quiet first so a concurrent
     * completion cannot look like a stall with no interrupt due. */
    const int quiet = ge_thread_quiet();
#ifdef SR_HLE_THREAD_SELFTEST
    if (sr_hle_test_ge_between_reads) sr_hle_test_ge_between_reads();
#endif
    if (ge_thread_closed()) return 0u;
    return quiet ? UINT64_MAX : sched_vtime_us() + GE_ASYNC_POLL_US;
}

void ge_async_service_due(CpuState *s) {
    if (s_ge_async.active && (s->flow_kind == SR_FLOW_FATAL || ge_thread_closed()))
        ge_async_collect(s, 1);
}

/* The GE ran the list in `slot` to its END.  By default it completes now and its finish
 * callback runs in this call, unless the CPU's interrupts are suspended or a handler runs,
 * when it waits until one can be taken (hle_route.c ge_finish_callback); with the model on it
 * draws until the GE timeline reaches the end of its work. */
static void ge_list_reached_end(CpuState *s, int slot) {
    GeListInfo *l = &s_ge_lists[slot];
    l->executed = 1;
    l->finish_id = ge_last_finish_id();
    if (ge_timing_on()) {
        l->status = GE_LIST_DRAWING;
        l->done_us = (s_ge_busy_until_ns + 999u) / 1000u;
        l->finish_seq = ++s_ge_timing_seq;
        s_ge_timing_drawing++;
        if (ge_log_on())
            fprintf(stderr, "GE_TIMING: list_id=0x%08x drawing until %llu us\n",
                    l->uid, (unsigned long long)l->done_us);
        return;
    }
    ge_list_completed(slot);
    if (s_ge_async.interrupt) ge_finish_from_ge_interrupt();
    ge_finish_callback(s, l->cbid, l->finish_id, l->signal.after_end);
}

/* The latest completion time still ahead of the guest clock among drawing lists (`slot` < 0:
 * every list), else 0. */
static uint64_t ge_timing_drawing_until(int slot) {
    uint64_t now = ge_timing_now_ns() / 1000u;
    uint64_t until = 0;
    for (int i = 0; i < GE_LIST_MAX; i++) {
        if (slot >= 0 && i != slot) continue;
        if (s_ge_lists[i].status == GE_LIST_DRAWING && s_ge_lists[i].done_us > now &&
            s_ge_lists[i].done_us > until)
            until = s_ge_lists[i].done_us;
    }
    return until;
}

/* Delay the calling thread until no list (`slot` < 0) or the list in `slot` is still drawing.
 * A caller with no thread (interrupt context) cannot be delayed and returns at once. A list whose
 * time has passed draws until its finish interrupt runs, at a scheduler boundary: the shortest
 * delay reaches one. With the CPU's interrupts suspended none will run it, so the wait ends. */
static void ge_timing_wait(int slot) {
    while (sched_current_uid() != 0u) {
        const uint64_t until = ge_timing_drawing_until(slot);
        if (until == 0u) {
            const int drawing = slot < 0 ? s_ge_timing_drawing != 0u
                                         : s_ge_lists[slot].status == GE_LIST_DRAWING;
            if (!drawing || !sched_interrupts_enabled()) return;
        }
        sched_delay_current(until ? until - sched_vtime_us() : 1u);
    }
}

/* pspautotests gpu/ge/get and uOFW src/kd/ge/ge.c, sceGeGetStack.
 * The saved hardware registers in a full frame are not all available. */
static uint32_t h_GeGetStack(CpuState *s) {
    if (!ge_async_settle(s, GE_THREAD_WAIT_STATE)) return 0;
    if (ge_queue_head() < 0 && !ge_signal_handler_running()) return 0;
    const uint32_t depth = ge_signal_stack_depth();
    if ((int32_t)A0 < 0) return depth;
    if (A0 >= depth) return 0x80000102u;
    if (A1 & 0x80000000u) return 0x80000023u;
    if (A1) return hle_unmodelled_stop("sceGeGetStack", "the saved hardware registers are unavailable");
    return depth;
}

/* sceGeGetCmd(cmd): the last word of a GE command, its command byte included. pspautotests
 * tests/gpu/ge/get.expected (recorded on a PSP, rev 49ed32cd5890d3817d18d253fa7ea95b7faa8279;
 * corroborative, not measured by this project) reads back whole words for the state commands and
 * refuses -1 and 256 with 0x80000102. A command no list has run yet reads as its command byte and
 * data 0, UNMEASURED. */
static uint32_t h_GeGetCmd(CpuState *s) {
    if (A0 > 0xffu) return 0x80000102u; /* SCE_KERNEL_ERROR_INVALID_INDEX */
    if (!ge_async_settle(s, GE_THREAD_WAIT_STATE)) return 0;
    return (A0 << 24) | ge_get_cmd(A0);
}

/* sceGeGetMtx(type, matrix): copies a GE matrix to guest memory as 24-bit float words (PSPSDK
 * pspge.h). MEASURED on a PSP-3000 with an idle GE (PSP-HLE-HPRM-002, 2026-12-23): types 0 to 11
 * return 0 and write 12 words, 16 for the projection, each with a zero top byte; type 12 returns
 * 0x80000102 and writes nothing. PSPAutotests tests/gpu/ge/get.expected at
 * 49ed32cd5890d3817d18d253fa7ea95b7faa8279 (recorded on a PSP) gives the values, the same refusal
 * for -1, and projection data past the 16th word wrapped to the first. Its source notes that a NULL
 * pointer crashes the PSP, so an output that cannot be written has no answer and stops by name. */
static uint32_t h_GeGetMtx(CpuState *s) {
    uint32_t words[16];
    if (A0 > GE_MTX_TEXGEN) return GE_ERROR_INVALID_INDEX;
    if (!ge_async_settle(s, GE_THREAD_WAIT_STATE)) return 0;
    const uint32_t bytes = ge_get_matrix(A0, words) * 4u;
    if (!bytes) return GE_ERROR_INVALID_INDEX;
    if (!A1 || !sr_guest_span_writable(A1, bytes))
        return hle_unmodelled_stop("sceGeGetMtx", "with an output that cannot be written, 0x%08x", A1);
    for (uint32_t i = 0; i < bytes; i += 4u) MEM_W32(A1 + i, words[i / 4u]);
    return 0u;
}

/* Stall addresses that arrived after the GE already consumed the list. Counted
 * for the selftest and for SR_GELOG triage: a ring-buffer guest that flushes more
 * chunks than the list has commands is normal traffic, not an error. */
static unsigned s_ge_late_stall_ignored;

#ifdef SR_HLE_THREAD_SELFTEST
/* What another thread does while a list is stopped for it: runs between the chunks of a list. */
static void (*s_ge_test_preempt_hook)(uint32_t list_id);
void sr_hle_test_ge_preempt_hook(void (*hook)(uint32_t list_id)) { s_ge_test_preempt_hook = hook; }
/* Runs before each stall address a collection hands on: a test that waits for the thread here has
 * the list closed again by then, which otherwise only a fast thread does. */
static void (*s_ge_test_left_hook)(void);
void sr_hle_test_ge_left_hook(void (*hook)(void)) { s_ge_test_left_hook = hook; }
/* Use the GE thread on the selftest's virtual clock (#4276). 0: off. 1, eager: each list is
 * collected before the call that ran it returns, so a test written for the synchronous path must
 * pass unchanged. 2, boundary: a list stays in flight until a call collects it or the scheduler
 * reaches a boundary, which waits for the thread. 3: as a paced run, where a boundary does not
 * wait. Returns 0 when there is no thread. */
int sr_hle_test_ge_thread(int mode) {
    if (mode && !ge_thread_start()) return 0;
    ge_async_drop();
    s_ge_async_mode = mode == 1 ? GE_ASYNC_TEST_EAGER : mode == 2 ? GE_ASYNC_TEST_BOUNDARY
                    : mode == 3 ? GE_ASYNC_PACED : GE_ASYNC_OFF;
    return 1;
}
int sr_hle_test_ge_in_flight(void) { return s_ge_async.active; }
#endif

/* What follows a run, decided from what it left (GeRunOutcome). */
enum {
    GE_RUN_AS_RETURNED,   /* nothing more: the list stands where the run returned */
    GE_RUN_GOES_ON,       /* it goes on from there at once, to the list's stall address */
    GE_RUN_GIVEN_UP       /* a handler stopped the run, or the list is no longer this caller's:
                           * nothing more is done with it */
};

/* Both kinds of occupied slot take part in delivery. Only sceGeSetCallback reserves an ID. */
enum { GE_CB_ALLOCATED = 1, GE_CB_DIRECT };

/* pspautotests intr/registersub and releasesub record success on line 25, slot 0.
 * PPSSPP-derived, not PSP-measured: hrydgard/ppsspp 22ceb12c0afa96a801a48feb4f9f69bcbb986d19
 * Core/HLE/sceKernelInterrupt.cpp sceKernelRegisterSubIntrHandler and sceKernelReleaseSubIntrHandler,
 * sceGe.cpp GeIntrHandler::run, sceGeSetCallback and sceGeUnsetCallback. The list selects
 * the pair. The GE calls the handler directly, without the VBLANK enable check.
 * uofw/uofw f7b0623168842f02cddbdbf9437ac0c2380c51c8 src/kd/ge/ge.c also pairs them,
 * but marks only 0..15 for user access. Leave the disputed half and changes during
 * delivery for a PSP measurement. */
uint32_t ge_subintr(CpuState *s, int release) {
    const char *api = release ? "sceKernelReleaseSubIntrHandler" : "sceKernelRegisterSubIntrHandler";
    const uint32_t no = A1;
    static int noted;
    if (!noted) {
        noted = 1;
        fprintf(stderr, "HLE: PPSSPP-derived, not PSP-measured: GE sub-interrupts share the "
                        "signal and finish handlers. Order against other interrupts is unknown.\n");
    }
    if (no >= 32u) return SCE_KERNEL_ERROR_ILLEGAL_INTRCODE;
    if (no >= 16u)
        return hle_unmodelled_stop(api, "on GE sub-interrupt %u has no measured user access", no);
    if (hle_in_interrupt_handler() || !hle_ge_finish_state_quiet() || s_ge_async.active || s_ge_timing_drawing)
        return hle_unmodelled_stop(api, "on GE sub-interrupt %u during interrupt or GE work is unmeasured", no);

    GeCallback *cb = &s_ge_cb[no / 2u];
    uint32_t *fn = (no & 1u) ? &cb->finish_func : &cb->signal_func;
    uint32_t *arg = (no & 1u) ? &cb->finish_arg : &cb->signal_arg;
    if (release) {
        if (!cb->used || !*fn) return SCE_KERNEL_ERROR_NOTFOUND_HANDLER;
        *fn = *arg = 0;
        if (cb->used == GE_CB_DIRECT && !cb->signal_func && !cb->finish_func) cb->used = 0;
    } else {
        if (cb->used && *fn) return SCE_KERNEL_ERROR_FOUND_HANDLER;
        if (!A2) return 0;
        if (!cb->used) *cb = (GeCallback){ .used = GE_CB_DIRECT };
        *fn = A2;
        *arg = A3;
    }
    return 0;
}

/* The signal function of the callback `cbid` names, or 0 when it names none. */
static uint32_t ge_list_signal_func(uint32_t cbid) {
    if ((int32_t)cbid < 0 || cbid >= (uint32_t)(sizeof(s_ge_cb) / sizeof(s_ge_cb[0]))) return 0;
    return s_ge_cb[cbid].used ? s_ge_cb[cbid].signal_func : 0u;
}

/* Unmeasured calls from a signal handler still stop by name. */
static uint32_t ge_signal_reentry_stop(const char *api) {
    return hle_unmodelled_stop(api, "called while a GE signal handler runs has no measured result");
}

/* A signal handler returned, and the switch to a stronger thread it may have readied is still owed.
 * On a PSP that switch comes as the interrupt returns; here it waits until the list table stands as
 * another thread may find it: behind a SUSPEND the list is stopped with work left, as at a
 * preemption (ge_list_run), and otherwise it has stalled or completed. A collection from the GE
 * thread makes it at its end (ge_async_collect). */
static int s_ge_signal_switch_owed;
static void ge_signal_take_switch(CpuState *s) {
    if (!s_ge_signal_switch_owed || ge_async_collecting()) return;
    s_ge_signal_switch_owed = 0;
    if (s->flow_kind != SR_FLOW_FATAL) sched_preempt();
}

/* What a caller's trace says of a run ge_list_run gave up: a handler stopped the run, or another
 * caller took the list over. */
static const char *ge_list_given_up(const CpuState *s) {
    return s->flow_kind == SR_FLOW_FATAL ? "run_stopped" : "taken_over";
}

/* Do what the run that left `run` asks of the runtime thread: stop by name, or make the signal
 * handler calls it queued. Shared by a run made here (ge_list_run) and one the GE thread made
 * (ge_async_collect). */
static int ge_list_after_run(CpuState *s, GeListInfo *l, uint64_t order, uint32_t import_nid,
                             const GeRunOutcome *run) {
    const uint32_t stall = l->stall_addr;
    l->signal = run->signal;
    if (run->faulted) {
        /* The list stopped at a SIGNAL JUMP, CALL or RET the GE driver refuses, at a
         * SIGNAL behaviour that is not modelled (ge.c ge_signal_end), or at a
         * RET with an empty call stack (ge_list_fail): the run stops by name, and the list
         * stays at that command. Handler calls queued before it are not made. */
        (void)hle_unmodelled_stop(hle_import_name(import_nid), "%s (queued at 0x%08x)",
                                  run->fault, l->start_pc);
        return GE_RUN_AS_RETURNED;
    }
    if (run->dispatches) {
        /* PSP-GE-SIGNAL-002: the next SIGNAL or FINISH waits for this call. */
        const GeSignalDispatch *d = &run->dispatch[0];
        l->current_pc = run->next;
        if (d->behaviour == 3u) {
            l->status = GE_LIST_PAUSED;
            if (!ge_list_signal_func(l->cbid)) return GE_RUN_GIVEN_UP;
        }
        /* PSP-GE-SIGNAL-002: signals wait under the CPU mask. Infer the same delay
         * during another interrupt (PSP-HLE-INTR-002). The GE's own service can deliver. */
        const int in_handler = sched_servicing_interrupts() && !s_ge_async.interrupt &&
                               d->behaviour != 3u;
        if (!sched_interrupts_enabled() || in_handler) {
            static int noted;
            if (in_handler && !noted) {
                noted = 1;
                fprintf(stderr, "GE SIGNAL: callback waits for the interrupt handler to return "
                                "(order unmeasured, #6341)\n");
            }
            s_ge_masked_list = l;
            s_ge_masked_signal = *d;
            s_ge_masked_gp = s->r[28];
            return GE_RUN_GIVEN_UP;
        }
        if (s_ge_async.interrupt) ge_signal_from_ge_interrupt();
        if (!ge_signal_callback_run(s, l->cbid, d->behaviour, d->id, d->after_end))
            return GE_RUN_GIVEN_UP;
        s_ge_signal_switch_owed = 1;
        if (l->order != order || l->status != GE_LIST_STALLED) {
            ge_signal_take_switch(s);
            return GE_RUN_GIVEN_UP;
        }
    }
    /* A CONTINUE's list may already stand at its stall address: a new one from the handler moves it on. */
    return run->suspended || run->stopped || l->stall_addr != stall ? GE_RUN_GOES_ON : GE_RUN_AS_RETURNED;
}

/* Run the list in `slot` from `pc` until it stalls or reaches its END, and give *next_pc what
 * ge_run_list returned; or return 0 when another caller took the list over, or a signal handler
 * stopped the run: the caller then does nothing more with the list.
 *
 * On the PSP the GE draws beside the CPU, so a stronger thread whose deadline comes during a list
 * does not wait for it. Here the list runs on its caller's host thread, and a long one kept that
 * thread for tens of milliseconds at a time (#1296). When the deadline comes the run stops at a
 * command boundary, which is a stall the guest did not ask for: no frame of the run stays on the
 * stack, and the list is stalled at current_pc with work left, a state every entry point already
 * handles. The other thread's enqueue queues behind it.
 *
 * The stronger thread may also drive this list: advance its stall address or run it on, pause it,
 * or reset the GE and reuse the slot. So the state is read again after the switch; whoever ran the
 * list to its END has done everything that follows the END.
 *
 * Signal handlers. A run that met a SIGNAL HANDLER_SUSPEND or HANDLER_CONTINUE on a list with a
 * signal function queued the calls (ge.c ge_signal_end); they are made here, in list order, after
 * the run returned, so nothing of the run's own state is live across the guest call and the
 * resume reads it all again. After a SUSPEND the run stopped at the word after its END and the
 * list resumes there once the handler returns; a CONTINUE's list ran on, and its handler runs
 * before the list's finish callback (ge_list_reached_end runs after this returns). No other thread
 * runs while a handler does (ge_signal_callback_run); a stronger one it readied runs after it
 * (ge_signal_take_switch) and may take the list over then, as at a preemption. A handler that
 * stopped the run ends the list where it is: it does not go on, and it does not complete. */
static int ge_list_run(CpuState *s, int slot, uint32_t pc, int resume, uint32_t *next_pc) {
    GeListInfo *l = &s_ge_lists[slot];
    const uint64_t order = l->order;
    /* The import that ran the list: a signal handler's own imports must not rename a stop. */
    const uint32_t import_nid = sr_last_nid;
    for (;;) {
        int stopped = 0;
        l->preempted = 0;
        g_ge_stall_addr = l->stall_addr;
        g_ge_signal_stack_limit = l->signal_stacks;
        g_ge_signal_state = l->signal;
        g_ge_signal_handler = ge_list_signal_func(l->cbid);
        uint32_t next = ge_run_list_until(pc, resume, &sr_preempt_due, &stopped);
        g_ge_stall_addr = 0;
        g_ge_signal_handler = 0;
        if (ge_timing_on()) ge_timing_charge_run();
        GeRunOutcome run;
        ge_run_outcome_take(&run, next, stopped);
        const int after = ge_list_after_run(s, l, order, import_nid, &run);
        if (after == GE_RUN_GIVEN_UP) return 0;
        if (after == GE_RUN_GOES_ON && !stopped) {
            l->preempted = 1;
            /* Finish the pending pair before yielding to a thread the handler woke. */
            if (run.suspended != GE_SIGNAL_BEFORE_FINISH) ge_signal_take_switch(s);
            if (l->order != order || l->status != GE_LIST_STALLED) return 0;
            pc = l->current_pc;
            resume = 1;
            continue;
        }
        if (after == GE_RUN_AS_RETURNED) {
            *next_pc = next;
            return 1;
        }
        l->current_pc = next;
        l->preempted = 1;
        s_ge_signal_switch_owed = 0;   /* made here */
        sched_preempt_point();
#ifdef SR_HLE_THREAD_SELFTEST
        if (s_ge_test_preempt_hook) s_ge_test_preempt_hook(l->uid);
#endif
        if (l->order != order || l->status != GE_LIST_STALLED) return 0;
        pc = l->current_pc;
        resume = 1;
    }
}

/* Start the list in `slot`: it becomes the head and the GE runs it until it stalls or reaches
 * its END. stall == list is an empty ring: running it now would read uninitialised eDRAM, so it
 * stays stalled for sceGeListUpdateStallAddr to drive. A stall address of 0 runs it to its END. */
static void ge_list_start(CpuState *s, int slot) {
    GeListInfo *l = &s_ge_lists[slot];
    l->status = GE_LIST_STALLED;
    l->busy = 1;
    if (ge_timing_on()) ge_timing_add_clk(ge_timing_list_clk());
    if (l->stall_addr != 0 && l->stall_addr == l->start_pc) {
        ge_enqueue_trace_result(s, "enqueue", l->uid, "deferred", l->start_pc, 0);
        if (ge_log_on())
            fprintf(stderr, "GE_ENQ: list_id=0x%08x list=0x%08x stall=0x%08x cbid=%u -> DEFERRED (stall==list)\n",
                    l->uid, l->start_pc, l->stall_addr, l->cbid);
        return;
    }
    if (ge_async_open(s, slot, l->start_pc, 0)) return;
    uint32_t next_pc = 0;
    if (!ge_list_run(s, slot, l->start_pc, 0, &next_pc)) {
        ge_enqueue_trace_result(s, "enqueue", l->uid, ge_list_given_up(s), l->current_pc, 0);
        return;
    }

    ge_enqueue_trace_result(s, "enqueue", l->uid, next_pc == 0 ? "done" : "stalled", next_pc, next_pc == 0);
    if (ge_log_on())
        fprintf(stderr, "GE_ENQ: list_id=0x%08x list=0x%08x stall=0x%08x cbid=%u -> next_pc=0x%08x %s\n",
                l->uid, l->start_pc, l->stall_addr, l->cbid, next_pc, next_pc == 0 ? "(DONE)" : "(stalled)");
    if (next_pc == 0) {
        SR_FLIGHT_RECORD_CLASS(SR_FLIGHT_CLASS_GE, SR_FLIGHT_KIND_GE_LIST_FINISH,
                               l->uid, l->start_pc, l->stall_addr, next_pc);
        ge_list_reached_end(s, slot);
    } else {
        /* Stalled short of its END: the guest advances it with sceGeListUpdateStallAddr. Do NOT
         * drain here: that runs past the game's write head into uninitialised eDRAM. */
        l->current_pc = next_pc;
    }
}

/* Run the queue: while the head is a list that has not started, start it. A head that stalls or
 * is paused holds the lists behind it, as the GE runs one list at a time (uofw
 * _sceGeFinishInterrupt starts the next active list once one completes). Nothing starts once a
 * signal handler or a finish callback stopped the run. The table is settled at the end, so a
 * switch a signal handler left owed is made there. */
static void ge_queue_run(CpuState *s) {
    while (s->flow_kind != SR_FLOW_FATAL) {
        int head = ge_queue_head();
        if (head < 0 || s_ge_lists[head].status != GE_LIST_QUEUED) break;
        ge_list_start(s, head);
    }
    ge_signal_take_switch(s);
}

/* Run on every list that was stopped for a stronger thread. Nothing else moves such a list if the
 * thread running it never comes back (it was terminated or suspended, or a stronger thread spins
 * on a peek), and the GE does not wait for that thread on the PSP. So a call that asks about the
 * lists runs them first, on its own thread, and answers as if the stop had not happened. */
static void ge_lists_finish_stopped(CpuState *s) {
    ge_async_settle(s, GE_THREAD_WAIT_SYNC);
    for (int i = 0; i < GE_LIST_MAX && s->flow_kind != SR_FLOW_FATAL; i++) {
        if (s_ge_lists[i].status != GE_LIST_STALLED || !s_ge_lists[i].preempted) continue;
        uint32_t next_pc = 0;
        if (!ge_list_run(s, i, s_ge_lists[i].current_pc, 1, &next_pc)) continue;
        if (next_pc == 0) {
            ge_list_reached_end(s, i);
            ge_queue_run(s);
        } else {
            s_ge_lists[i].current_pc = next_pc;
            ge_signal_take_switch(s);
        }
    }
}

/* What follows a run of the list in `slot` that returned `next_pc`. */
static void ge_list_ran(CpuState *s, int slot, uint32_t next_pc) {
    if (next_pc != 0u) {
        s_ge_lists[slot].current_pc = next_pc;
        return;
    }
    SR_FLIGHT_RECORD_CLASS(SR_FLIGHT_CLASS_GE, SR_FLIGHT_KIND_GE_LIST_FINISH,
                           s_ge_lists[slot].uid, s_ge_lists[slot].start_pc,
                           s_ge_lists[slot].stall_addr, next_pc);
    ge_list_reached_end(s, slot);
    ge_queue_run(s);
}

static uint32_t ge_stall_update(CpuState *s, uint32_t list_id, uint32_t new_stall);

/* Take the GE thread's result and do everything the synchronous path does after a run. Nothing is
 * in flight while it does, so a callback may call sceGe as it may there. The switch a signal
 * handler owes comes last, once the list goes on and has the stall addresses left over: a stronger
 * thread that ran before could give the list a later one first. In the GE interrupt there is no
 * switch to make: the scheduler picks the next thread itself. */
static void ge_async_collect(CpuState *s, int interrupt) {
    /* A masked finish callback may have stopped the run before scheduler service. */
    if (s->flow_kind == SR_FLOW_FATAL) {
        ge_async_drop();
        return;
    }
    GeThreadResult r;
    const int slot = s_ge_async.slot;
    const uint64_t order = s_ge_async.order;
    const uint32_t import_nid = s_ge_async.import_nid;
    GeListInfo *l = &s_ge_lists[slot];
    const uint32_t uid = l->uid;
    ge_thread_take(&r);
    s_ge_async.active = 0;
    if (ge_timing_on()) s_ge_busy_until_ns = r.busy_until_ns;
    l->stall_addr = r.stall;     /* the addresses after it are applied below, in order */

    const uint32_t gp_saved = s->r[28], thread = sched_current_uid();   /* 0: the scheduler */
    const int interrupt_saved = s_ge_async.interrupt;
    const int outermost = thread != 0u && s_ge_async.collector != thread;
    s_ge_async.interrupt = interrupt;
    if (outermost) s_ge_async.collector = thread;
    s->r[28] = s_ge_async.gp;
    const int after = ge_list_after_run(s, l, order, import_nid, &r.run);
    if (l->stall_addr != r.stall) r.left = 0u;   /* the handler gave a newer one */
    if (after == GE_RUN_GOES_ON) {
        uint32_t next_pc = 0;
        if (ge_async_open(s, slot, r.run.next, 1)) s_ge_async.import_nid = import_nid;
        else if (ge_list_run(s, slot, r.run.next, 1, &next_pc)) ge_list_ran(s, slot, next_pc);
    } else if (after == GE_RUN_AS_RETURNED) {
        ge_list_ran(s, slot, r.run.next);
    }
    for (unsigned i = 0; i < r.left && l->order == order && s->flow_kind != SR_FLOW_FATAL; i++) {
#ifdef SR_HLE_THREAD_SELFTEST
        if (s_ge_test_left_hook) s_ge_test_left_hook();
#endif
        (void)ge_stall_update(s, uid, r.left_stall[i]);
    }
    /* A finish callback can enqueue another list and then fault, even in scheduler service. */
    if (s->flow_kind == SR_FLOW_FATAL && s_ge_async.active) ge_async_drop();
    s->r[28] = gp_saved;
    s_ge_async.interrupt = interrupt_saved;
    if (outermost) s_ge_async.collector = 0u;
    if (!s_ge_async.active || r.run.suspended != GE_SIGNAL_BEFORE_FINISH) ge_signal_take_switch(s);
}

/* A fatal stop, LoadExec or a test reset discards the result without running guest code. */
static void ge_async_drop(void) {
    if (s_ge_async.active) {
        GeThreadResult r;
        ge_thread_take(&r);
    }
    s_ge_async.active = s_ge_async.interrupt = 0;
    s_ge_async.collector = 0u;
}

static uint32_t h_GeListEnQueue(CpuState *s) {
    if (!ge_async_settle(s, GE_THREAD_WAIT_QUEUE)) return 0;
    uint32_t list = A0;
    uint32_t stall = A1;
    uint32_t cbid = A2;
    /* A list or stall address that is not word-aligned is SCE_ERROR_INVALID_POINTER and
     * queues nothing (uofw src/kd/ge/ge.c _sceGeListEnQueue; PPSSPP GPUCommon::EnqueueList
     * agrees; UNMEASURED on a PSP). The walker steps a word at a time from the list address
     * and stops where it equals the stall address, so a misaligned stall is never reached
     * and the list would run past the fence the guest set. */
    if (((list | stall) & 3u) != 0u) return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    /* The SIGNAL CALL stack (ge.c ge_signal_end): 32 entries for a title compiled before SDK
     * 2.00, none after, unless the optional SceGeListArgs (A3, size >= 16) names numStacks,
     * which must be below 256 (uofw src/kd/ge/ge.c _sceGeListEnQueue, behaviour only). */
    uint32_t signal_stacks = g_sdk_version > 0x01FFFFFFu ? 0u : 32u;
    if (A3 != 0u && sr_guest_span_readable(A3, 16u) && MEM_R32(A3) >= 16u) {
        signal_stacks = MEM_R32(A3 + 8u);
        if (signal_stacks >= 256u) return 0x80000104u;   /* SCE_ERROR_INVALID_SIZE */
    }
    /* A title compiled with SDK 2.00 or later may not enqueue a list whose address is already
     * on the driver's active queue, whichever mirror names it: the driver returns
     * SCE_ERROR_BUSY before it takes a slot. An older title's duplicate is queued. Behaviour
     * from uofw src/kd/ge/ge.c (28306bb5bd4fcdcc0c1d469bf1f3bdb885dde3e9) _sceGeListEnQueue,
     * which walks g_AwQueue.active_first and compares UCACHED(curDl->list); UNMEASURED on a PSP.
     * - Which lists: every list on the active queue: queued, stalled, paused, and one that ran to
     *   its END but whose completion the timing model has not delivered yet (DRAWING). The driver
     *   removes a list from the queue only when its END interrupt completes it.
     * - Which address: curDl->list (driver_addr here), the enqueue address until sceGeBreak(0)
     *   pauses the list and saves its resume address there (uofw sceGeBreak); after that the
     *   original enqueue address no longer matches. PPSSPP GPUCommon::EnqueueList compares the
     *   list's current pc in every state instead; this follows the driver reconstruction. */
    if (g_sdk_version > 0x01FFFFFFu) {
        for (int i = 0; i < GE_LIST_MAX; i++) {
            int st = s_ge_lists[i].status;
            if ((st == GE_LIST_QUEUED || st == GE_LIST_STALLED || st == GE_LIST_PAUSED ||
                 st == GE_LIST_DRAWING) &&
                ((s_ge_lists[i].driver_addr ^ list) & 0x0FFFFFFFu) == 0u)
                return GE_ERROR_LIST_BUSY;
        }
    }
    int slot = ge_free_pop();
    uint32_t list_id = slot >= 0 ? ge_list_id(slot) : GE_ERROR_OUT_OF_MEMORY;
    SR_FLIGHT_RECORD_CLASS(SR_FLIGHT_CLASS_GE, SR_FLIGHT_KIND_GE_LIST_ENQUEUE,
                           list, stall, list_id, cbid);

    ge_enqueue_trace_emit(s, "enqueue", list_id, list, stall, cbid);
    if (slot < 0) {
        if (ge_log_on())
            fprintf(stderr, "GE_ENQ: list=0x%08x refused: all %d lists in use\n", list, GE_LIST_MAX);
        return GE_ERROR_OUT_OF_MEMORY;
    }

    GeListInfo *l = &s_ge_lists[slot];
    memset(l, 0, sizeof(*l));
    l->uid = list_id;
    l->start_pc = list;
    l->current_pc = list;
    l->driver_addr = list;
    l->stall_addr = stall;
    l->cbid = cbid;
    l->signal_stacks = signal_stacks;
    l->order = ++s_ge_list_order;
    s_ge_list_done_bits &= ~ge_slot_bit(slot);

    if (ge_queue_head() >= 0) {
        /* Another list holds the GE: this one waits its turn. */
        l->status = GE_LIST_QUEUED;
        ge_enqueue_trace_result(s, "enqueue", list_id, "queued", list, 0);
        if (ge_log_on())
            fprintf(stderr, "GE_ENQ: list_id=0x%08x list=0x%08x stall=0x%08x cbid=%u -> QUEUED\n",
                    list_id, list, stall, cbid);
        return list_id;
    }
    ge_list_start(s, slot);
    ge_queue_run(s);
    ge_async_call_done(s);
    return list_id;
}

/* PSP-GE-SIGNAL-002: a busy head refuses insertion. Ordering
 * ahead of a paused list remains unmeasured. */
static uint32_t h_GeListEnQueueHead(CpuState *s) {
    ge_lists_finish_stopped(s);
    if (s->flow_kind == SR_FLOW_FATAL) return 0;
    for (int i = 0; i < GE_LIST_MAX; i++) {
        if (s_ge_lists[i].status == GE_LIST_STALLED) return 0x800001feu;
        if (s_ge_lists[i].status == GE_LIST_PAUSED) {
            return hle_unmodelled_stop("sceGeListEnQueueHead",
                                       "queue ordering is not supported yet");
        }
    }
    return h_GeListEnQueue(s);
}

static uint32_t h_GeListUpdateStallAddr(CpuState *s) {
    const uint32_t result = ge_stall_update(s, A0, A1);
    ge_async_call_done(s);
    return result;
}

static uint32_t ge_stall_update(CpuState *s, uint32_t list_id, uint32_t new_stall) {
    if (s_ge_async.active && s_ge_lists[s_ge_async.slot].uid == list_id) {
        const GeListInfo *l = &s_ge_lists[s_ge_async.slot];
        const uint64_t order = s_ge_async.order;
        const GeThreadFence fence = ge_async_fence(new_stall);
        while (s_ge_async.active && s_ge_async.order == order) {
            const int joined = ge_thread_fence(&fence);
            if (joined > 0) {
                s_ge_lists[s_ge_async.slot].stall_addr = new_stall;
                return 0;
            }
            if (joined == 0) break;
            /* The thread's queue is full: a stronger thread runs meanwhile, as in ge_async_settle. */
            if (!ge_thread_wait_room_step(GE_THREAD_WAIT_QUEUE)) ge_async_wait_preempt();
        }
        /* The list ended, or a signal handler comes first: the table decides below, unless a new
         * list has the slot and with it the id. */
        if (!ge_async_settle(s, GE_THREAD_WAIT_QUEUE) || l->order != order) return 0;
    }

    /* A list the GE already ran to its END is found too: the stall address that follows its
     * consumption is a defined no-op, not an unknown list. */
    int slot = ge_list_slot(list_id);
    if (slot >= 0 && s_ge_lists[slot].status == GE_LIST_FREE) slot = -1;

    ge_enqueue_trace_emit(s, "update_stall", list_id,
                          slot >= 0 ? s_ge_lists[slot].start_pc : 0u,
                          new_stall,
                          slot >= 0 ? s_ge_lists[slot].cbid : 0u);
    SR_FLIGHT_RECORD_CLASS(SR_FLIGHT_CLASS_GE, SR_FLIGHT_KIND_GE_LIST_STALL_UPDATE,
                           list_id, slot >= 0 ? s_ge_lists[slot].start_pc : 0u,
                           new_stall, slot >= 0 ? s_ge_lists[slot].stall_addr : 0u);

    if (slot == -1) {
        ge_enqueue_trace_result(s, "update_stall", list_id, "not_found", 0u, 0);
        if (ge_log_on())
            fprintf(stderr, "GE_UPDATE_STALL: list_id=0x%08x NOT FOUND or not stalled\n", list_id);
        /* PSPAutotests tests/gpu/ge/queue.expected (recorded on a PSP): an id that names no list
         * (0, or one already dequeued) returns 0x80000100. */
        return 0x80000100u; /* SCE_KERNEL_ERROR_INVALID_ID */
    }

    if (s_ge_lists[slot].executed) {
        /* The GE already ran this list to its END, so the list is consumed. A stall
         * address that arrives after that is a no-op on hardware: running the list
         * again would execute the same frame once per chunk the guest flushed, which
         * is what a GU ring buffer that issues one sceGeListUpdateStallAddr per chunk
         * does to every chunk after the one carrying the END. */
        s_ge_late_stall_ignored++;
        ge_enqueue_trace_result(s, "update_stall", list_id, "already_executed", 0u, 0);
        if (ge_log_on())
            fprintf(stderr, "GE_UPDATE_STALL: list_id=0x%08x already executed; stall=0x%08x ignored\n",
                    list_id, new_stall);
        return 0;
    }

    if (s_ge_lists[slot].status == GE_LIST_PAUSED || s_ge_lists[slot].status == GE_LIST_QUEUED) {
        /* A paused list keeps the new stall address until it is continued, a queued one
         * until its turn comes. */
        s_ge_lists[slot].stall_addr = new_stall;
        ge_enqueue_trace_result(s, "update_stall", list_id,
                                s_ge_lists[slot].status == GE_LIST_PAUSED ? "paused" : "queued",
                                s_ge_lists[slot].current_pc, 0);
        if (ge_log_on())
            fprintf(stderr, "GE_UPDATE_STALL: list_id=0x%08x is %s; updated stall=0x%08x without running it\n",
                    list_id, s_ge_lists[slot].status == GE_LIST_PAUSED ? "paused" : "queued", new_stall);
        return 0;
    }

    if (ge_log_on())
        fprintf(stderr, "GE_UPDATE_STALL: list_id=0x%08x stall=0x%08x cur_pc=0x%08x -> new_stall=0x%08x\n",
                list_id, s_ge_lists[slot].stall_addr, s_ge_lists[slot].current_pc, new_stall);

    s_ge_lists[slot].stall_addr = new_stall;
    if (ge_signal_handler_running() || s_ge_masked_list == &s_ge_lists[slot] ||
        s_ge_lists[slot].signal.standing) return 0;
    if (ge_async_open(s, slot, s_ge_lists[slot].current_pc, 1)) return 0;

    uint32_t next_pc = 0;
    if (!ge_list_run(s, slot, s_ge_lists[slot].current_pc, 1, &next_pc)) { // 1 = resume
        ge_enqueue_trace_result(s, "update_stall", list_id, ge_list_given_up(s), s_ge_lists[slot].current_pc, 0);
        return 0;
    }

    ge_enqueue_trace_result(s, "update_stall", list_id,
                            next_pc == 0 ? "done" : "stalled",
                            next_pc, next_pc == 0);

    if (ge_log_on())
        fprintf(stderr, "GE_UPDATE_STALL: ge_run_list returned 0x%08x %s\n",
                next_pc, next_pc == 0 ? "(COMPLETED)" : "(stalled)");

    if (next_pc == 0) {
        SR_FLIGHT_RECORD_CLASS(SR_FLIGHT_CLASS_GE, SR_FLIGHT_KIND_GE_LIST_FINISH,
                               list_id, s_ge_lists[slot].start_pc,
                               s_ge_lists[slot].stall_addr, next_pc);
        if (ge_log_on())
            fprintf(stderr, "GE_UPDATE_STALL: list DONE, firing finish callback cbid=%u\n", s_ge_lists[slot].cbid);
        ge_list_reached_end(s, slot);
        ge_queue_run(s);
    } else {
        s_ge_lists[slot].current_pc = next_pc;
        ge_signal_take_switch(s);
    }

    return 0;
}

int ge_signal_masked_pending(void) { return s_ge_masked_list != NULL; }

void ge_signal_deliver_masked(CpuState *s) {
    GeListInfo *l = s_ge_masked_list;
    if (!l || !sched_interrupts_enabled()) return;
    s_ge_masked_list = NULL;
    if (s->flow_kind == SR_FLOW_FATAL) return;
    const uint32_t gp = s->r[28];
    const int interrupt = s_ge_async.interrupt;
    s_ge_async.interrupt = 1;
    s->r[28] = s_ge_masked_gp;
    ge_signal_from_ge_interrupt();
    if (ge_signal_callback_run(s, l->cbid, s_ge_masked_signal.behaviour,
                               s_ge_masked_signal.id, s_ge_masked_signal.after_end) &&
        l->status == GE_LIST_STALLED)
        (void)ge_stall_update(s, l->uid, l->stall_addr);
    ge_async_call_done(s);
    s->r[28] = gp;
    s_ge_async.interrupt = interrupt;
}

/* Selftest accessor: how many stall addresses arrived for a list the GE had
 * already run to its END. */
unsigned sr_hle_test_ge_late_stall_ignored(void) { return s_ge_late_stall_ignored; }

static int ge_at_stall(const GeListInfo *l) {
    return l->stall_addr && !((l->current_pc ^ l->stall_addr) & 0x0fffffffu);
}

/* sceGeListSync(qid, syncType). An id that names no slot is 0x80000100 in both forms, and a
 * sync type other than 0 or 1 is 0x80000107 (PSP-GE-SYNC-001 ge-list-sync-unknown-poll,
 * ge-list-sync-unknown-wait, ge-sync-invalid-mode; the id is checked first, as in uofw).
 *   1, the peek: the list's state. Completed 0, queued behind the head 1 (uofw, UNMEASURED),
 *      drawing in the timing model 2 (CASE=ge-timing C3), stalled 3 and paused 4
 *      (PSP-GE-CONTROL-001), and 0x80000100 once the slot holds no list: after a
 *      sceGeBreak(1) reset (PSP-GE-CONTROL-001, PSP-GE-SYNC-001 ge-list-sync-cancelled-poll)
 *      or a sceGeDrawSync(0) (uofw, UNMEASURED). Known divergence: the PSP also
 *      read some lists as 0x80000100 within 1 ms of their completion, with no
 *      sceGeDrawSync(0) in between, and others as 0 (ge-list-sync-after-reenqueue,
 *      ge-list-sync-stale-1..3); the driver's list lifecycle has no transition that frees
 *      a slot there, so this keeps 0 until a sceGeDrawSync(0).
 *   0, the wait: ge_sync_wait_error checks the caller before the completion bit;
 *      otherwise returns 0 once the slot's completion bit is set, as the driver waits on the
 *      list's event flag bit (see GE_LIST_FREE above). A caller with no guest thread to park
 *      stops the run by name instead. */
static uint32_t h_GeListSync(CpuState *s) {
    if (ge_signal_handler_running() && A1 != 1u) return ge_signal_reentry_stop("sceGeListSync");
    uint32_t qid = A0;
    uint32_t syncType = A1;
    int slot = ge_list_slot(qid);
    SR_FLIGHT_RECORD_CLASS(SR_FLIGHT_CLASS_GE, SR_FLIGHT_KIND_GE_LIST_SYNC,
                           qid, slot >= 0 ? s_ge_lists[slot].start_pc : 0u,
                           slot >= 0 ? s_ge_lists[slot].stall_addr : 0u, syncType);
    if (slot < 0) {
        if (ge_log_on())
            fprintf(stderr, "GE_SYNC: qid=0x%08x names no list slot\n", qid);
        return GE_ERROR_INVALID_LIST_ID;
    }
    GeListInfo *l = &s_ge_lists[slot];
    if (ge_log_on())
        fprintf(stderr, "GE_SYNC: qid=0x%08x syncType=%u status=%d (cur_pc=0x%08x)\n",
                qid, syncType, l->status, l->current_pc);
    if (syncType == 0u) {
        uint32_t error = ge_sync_wait_error();
        if (error) return error;
        for (;;) {
            ge_lists_finish_stopped(s);
            if (s->flow_kind == SR_FLOW_FATAL) return 0;   /* a handler stopped the run: no wait */
            if (l->status == GE_LIST_DRAWING) {
                /* Opt-in timing model: delay until the modelled completion has been delivered.
                 * A caller that cannot be delayed (interrupt context) would otherwise be told the
                 * list is done before its finish callback ran; this runtime has no result for
                 * that, so the run stops by name. */
                ge_timing_wait(slot);
                if (l->status == GE_LIST_DRAWING)
                    return hle_unmodelled_stop(
                        "sceGeListSync",
                        "blocking wait for a drawing list whose completion cannot be delivered here "
                        "has no measured result");
                continue;
            }
            if (s_ge_list_done_bits & ge_slot_bit(slot)) break;
            /* probe.c records that a blocking sync on a paused list did not return on PSP-3000;
             * a stalled or queued list returns once a producer thread lets it complete. */
            uint32_t result = 0;
            if (!ge_sync_block("sceGeListSync", &result)) return result;
        }
        ge_transition_trace_check("listsync", s_vcount);
        return 0;
    }
    if (syncType != 1u) return GE_ERROR_INVALID_MODE;
    ge_lists_finish_stopped(s);
    if (s->flow_kind == SR_FLOW_FATAL) return 0;
    switch (l->status) {
    case GE_LIST_QUEUED: return 1u; /* uofw SCE_GE_LIST_QUEUED */
    case GE_LIST_STALLED:
        if (l->signal.standing) return GE_SYNC_DRAWING;
        if (ge_signal_handler_running() || s_ge_masked_list == l) {
            if (ge_signal_old_suspend()) return GE_LIST_SYNC_PAUSED;
            if (!ge_at_stall(l)) return GE_SYNC_DRAWING;
        }
        return GE_LIST_SYNC_STALLED;
    case GE_LIST_PAUSED: return GE_LIST_SYNC_PAUSED;
    case GE_LIST_DRAWING: return GE_SYNC_DRAWING;
    case GE_LIST_COMPLETED:
        ge_transition_trace_check("listsync", s_vcount);
        return 0;
    default: return GE_ERROR_INVALID_LIST_ID;
    }
}

/* sceGeUnsetCallback(cbid): an id outside the 16-entry table, negative ones included, is
 * refused with 0x80000100 before the table is touched, and an id inside it is cleared and
 * returns 0 whether or not it was registered (uofw f7b06231 src/kd/ge/ge.c, UNMEASURED).
 * Unsetting a registered id returning 0 is captured on the PSP-3000 (PSP-NULLCODE-001). */
static uint32_t h_GeUnsetCallback(CpuState *s) {
    if (ge_signal_handler_running()) return ge_signal_reentry_stop("sceGeUnsetCallback");
    if (!ge_async_settle(s, GE_THREAD_WAIT_QUEUE)) return 0;
    uint32_t cbid = A0;
    if (cbid >= (uint32_t)(sizeof(s_ge_cb) / sizeof(s_ge_cb[0]))) {
        if (ge_log_on()) {
            fprintf(stderr, "sceGeUnsetCallback: cbid=%d refused, 0x%08x\n", (int32_t)cbid,
                    GE_ERROR_INVALID_CALLBACK_ID);
        }
        return GE_ERROR_INVALID_CALLBACK_ID;
    }
    s_ge_cb[cbid] = (GeCallback){0};
    if (ge_log_on()) {
        fprintf(stderr, "sceGeUnsetCallback: cbid=%u\n", cbid);
    }
    return 0;
}

static uint32_t h_GeEdramGetSize(CpuState *s) {
    (void)s;
    return 0x00200000u;
}

/* sceGeEdramSetAddrTranslation(int width) (PSPSDK pspge.h): width 0 leaves the translation width
 * unset, and 512, 1024, 2048 and 4096 set it. The return is the previous width when one was set,
 * Captured on the PSP-3000 oracle (2026-10-10, hle-ge-edram; CAPTURED, not acceptance-eligible, see
 * tools/psp_oracle/manifest.json): every call sets the given width and
 * returns the width that was set before it, width 0 included, so there is no pure query; the boot
 * value is 1024. The retained width is reported back, but this runtime does not apply address
 * translation to GE memory accesses, so the setting changes no rendering. The error code for an
 * unsupported width is not documented: 0x80000107 (the GE invalid-mode code measured on PSP-3000
 * for sceGeBreak) is a project choice, UNMEASURED here. */
#define GE_EDRAM_WIDTH_BOOT 1024u
static uint32_t s_ge_edram_width = GE_EDRAM_WIDTH_BOOT;
static uint32_t h_GeEdramSetAddrTranslation(CpuState *s) {
    uint32_t width = A0;
    uint32_t previous = s_ge_edram_width;
    if (width != 0u && width != 512u && width != 1024u && width != 2048u && width != 4096u) return 0x80000107u;
    s_ge_edram_width = width;
    return previous;
}

#ifdef SR_HLE_THREAD_SELFTEST
/* Test-build-only reset to the measured boot width. */
void sr_hle_test_ge_edram_reset(void) { s_ge_edram_width = GE_EDRAM_WIDTH_BOOT; }
#endif
/* Direct save states (state_direct.h). A list that has not reached its END keeps its place in the
 * walk (ge.c's call stacks and pending SIGNAL), and one the timing model draws still owes its
 * interrupt, so a state waits until no list is in flight. */
const char *hle_ge_worker_mode(void) { return ge_async_mode() == GE_ASYNC_OFF ? "off" : "on"; }

int hle_ge_state_quiet(char *why, size_t cap) {
    for (int i = 0; i < GE_LIST_MAX; i++) {
        const int st = s_ge_lists[i].status;
        if (st != GE_LIST_QUEUED && st != GE_LIST_STALLED && st != GE_LIST_PAUSED && st != GE_LIST_DRAWING)
            continue;
        snprintf(why, cap, "GE: display list 0x%08x is in flight", s_ge_lists[i].uid);
        return 0;
    }
    if (hle_ge_finish_state_quiet()) return 1;
    snprintf(why, cap, "GE: a finish or signal callback runs or waits");
    return 0;
}

void hle_ge_state_walk(SrStateIo *io) {
    SR_STATE_FIELD(io, s_ge_lists);
    SR_STATE_FIELD(io, s_ge_list_done_bits);
    SR_STATE_FIELD(io, s_ge_free_slots);
    SR_STATE_FIELD(io, s_ge_free_head);
    SR_STATE_FIELD(io, s_ge_free_count);
    SR_STATE_FIELD(io, s_ge_free_ready);
    SR_STATE_FIELD(io, s_ge_list_order);
    SR_STATE_FIELD(io, s_ge_busy_until_ns);
    SR_STATE_FIELD(io, s_ge_timing_seq);
    SR_STATE_FIELD(io, s_ge_cb);
    SR_STATE_FIELD(io, s_ge_edram_width);
    int in_range = s_ge_free_head < GE_LIST_MAX && s_ge_free_count <= GE_LIST_MAX;
    for (int i = 0; i < GE_LIST_MAX; i++) in_range &= s_ge_free_slots[i] < GE_LIST_MAX;
    if (!io->failed && (s_ge_free_ready == 1 ? s_ge_free_count != GE_LIST_MAX :
                        s_ge_free_ready || s_ge_free_head || s_ge_free_count))
        sr_state_fail(io, "inconsistent GE free-list count");
    for (int i = 0; !io->failed && i < GE_LIST_MAX; ++i)
        if (s_ge_lists[i].status != GE_LIST_FREE && (s_ge_lists[i].status != GE_LIST_COMPLETED ||
            !s_ge_free_ready || !(s_ge_list_done_bits & ge_slot_bit(i))))
            sr_state_fail(io, "GE list %d is not idle", i);
    uint8_t seen[GE_LIST_MAX] = {0};
    for (unsigned i = 0; in_range && i < s_ge_free_count; ++i) {
        unsigned slot = s_ge_free_slots[(s_ge_free_head + i) % GE_LIST_MAX];
        if (seen[slot]) sr_state_fail(io, "duplicate GE free slot %u", slot);
        seen[slot] = 1;
    }
    if (!io->failed && !in_range) sr_state_fail(io, "a GE free-list index is out of range");
    char why[96];
    if (io->loading && !io->failed && !hle_ge_state_quiet(why, sizeof why)) sr_state_fail(io, "%s", why);
}

static uint32_t h_GeDrawSync(CpuState *s) {
    if (ge_signal_handler_running()) {
        if (A0 != 1u) return ge_signal_reentry_stop("sceGeDrawSync");
        return GE_SYNC_DRAWING;
    }
    /* sceGeDrawSync(mode): wait for (mode 0) or peek at (mode 1) the end of every queued GE
     * list. Any other mode is 0x80000107 (PSP-GE-SYNC-001 ge-sync-invalid-mode: 2 and -1).
     * The peek reads the active queue's head, as the driver does (uofw sceGeDrawSync): 0 with
     * no active list, 2 for a paused head and 3 for a stalled one (PSP-GE-CONTROL-001), 2
     * while the timing model has a list drawing (CASE=ge-timing C3). The wait parks the caller
     * until no list is active (#1374): a stalled list advances only when a guest thread calls
     * sceGeListUpdateStallAddr, so the waiter blocks through the scheduler and lets that
     * producer run. It returns 0 with every completed list's slot freed, so their peeks then
     * read 0x80000100 (uofw, UNMEASURED). Known divergence:
     * after a sceGeBreak(1) reset of a stalled list the PSP's wait returned in one run and did
     * not return in another (ge-draw-sync-after-reset-wait); with no list active this returns. */
    uint32_t mode = A0;
    if (mode > 1u) return GE_ERROR_INVALID_MODE;
    if (mode == 0u) {
        uint32_t error = ge_sync_wait_error();
        if (error) return error;
    }
    int recorded = 0;
    for (;;) {
        ge_lists_finish_stopped(s);
        if (s->flow_kind == SR_FLOW_FATAL) return 0;       /* a handler stopped the run: no wait */
        /* Opt-in timing model: wait for every drawing list first. A list a producer released
         * while this call waited can be drawing on the next pass. */
        if (s_ge_timing_drawing) {
            if (mode == 1u) return GE_SYNC_DRAWING;
            ge_timing_wait(-1);
            /* As sceGeListSync: a completion this caller cannot wait for is never reported. */
            if (s_ge_timing_drawing)
                return hle_unmodelled_stop(
                    "sceGeDrawSync",
                    "blocking wait for drawing lists whose completion cannot be delivered here "
                    "has no measured result");
        }
        int head = ge_queue_head();
        if (!recorded) {
            SR_FLIGHT_RECORD_CLASS(SR_FLIGHT_CLASS_GE, SR_FLIGHT_KIND_GE_DRAW_SYNC,
                                   mode, (uint32_t)(head >= 0), 0u, 0u);
            recorded = 1;
        }
        if (mode == 1u) {
            if (head < 0) return 0u;
            if (s_ge_masked_list == &s_ge_lists[head] && !ge_at_stall(s_ge_masked_list))
                return GE_SYNC_DRAWING;
            return s_ge_lists[head].status == GE_LIST_PAUSED ? GE_DRAW_SYNC_PAUSED : GE_DRAW_SYNC_STALLED;
        }
        if (head < 0) break;
        uint32_t result = 0;
        if (!ge_sync_block("sceGeDrawSync", &result)) return result;
    }
    for (int i = 0; i < GE_LIST_MAX; i++) {
        if (s_ge_lists[i].status == GE_LIST_COMPLETED) {
            s_ge_lists[i].status = GE_LIST_FREE;
            s_ge_lists[i].busy = 0;
        }
    }
    ge_transition_trace_check("drawsync", s_vcount);
    return 0;
}

/* sceGeBreak(0) saves where the stopped list resumes into the driver's list address (uofw
 * src/kd/ge/ge.c 28306bb5bd4fcdcc0c1d469bf1f3bdb885dde3e9 sceGeBreak: HW_GE_LISTADDR, one word
 * back when the command before it is a SIGNAL or FINISH, two when it is an END; UNMEASURED on a
 * PSP). The only active list here is stalled, so the GE stopped at current_pc. The driver's
 * further two-word step for a pending SYNC signal cannot arise: a SIGNAL behaviour this model
 * does not run stops the run by name before the list can stall behind it. */
static void ge_break_save_driver_addr(GeListInfo *l) {
    uint32_t addr = l->current_pc;
    if (addr >= 4u && sr_guest_span_readable(addr - 4u, 4u)) {
        const uint32_t op = MEM_R32(addr - 4u) >> 24;
        if (op == 0x0eu || op == 0x0fu) addr -= 4u;        /* SIGNAL, FINISH */
        else if (op == 0x0cu) addr -= 8u;                  /* END */
    }
    l->driver_addr = addr;
}

static uint32_t h_GeBreak(CpuState *s) {
    if (ge_signal_handler_running()) return ge_signal_reentry_stop("sceGeBreak");
    if (!ge_async_settle(s, GE_THREAD_WAIT_QUEUE)) return 0;
    uint32_t mode = A0;
    uint32_t pparam = A1;

    if (mode > 1u) {
        /* 0x80000107 is measured for mode -1 (GE_ERROR_INVALID_BREAK_MODE); the same code is
         * applied to any mode above 1, which is UNMEASURED. */
        return GE_ERROR_INVALID_BREAK_MODE;
    }
    if (pparam != 0u && (!sr_guest_span_readable(pparam, 16u) || (pparam & 3u) != 0u)) {
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    }

    int active_slot = -1;
    for (int i = 0; i < GE_LIST_MAX; i++) {
        if (s_ge_lists[i].status == GE_LIST_STALLED) {
            active_slot = i;
            break;
        }
    }

    if (mode == 0u) {
        /* Mode 0: pause current drawing list at command boundary */
        if (active_slot == -1) {
            return GE_ERROR_NO_ACTIVE_LIST;
        }
        s_ge_lists[active_slot].status = GE_LIST_PAUSED;
        ge_break_save_driver_addr(&s_ge_lists[active_slot]);
        SR_FLIGHT_RECORD_CLASS(SR_FLIGHT_CLASS_GE, SR_FLIGHT_KIND_GE_LIST_SYNC,
                               s_ge_lists[active_slot].uid, s_ge_lists[active_slot].start_pc,
                               s_ge_lists[active_slot].stall_addr, mode);
        if (ge_log_on())
            fprintf(stderr, "GE_BREAK: paused list_id=0x%08x cur_pc=0x%08x\n",
                    s_ge_lists[active_slot].uid, s_ge_lists[active_slot].current_pc);
        /* PSP-measured (PSP-GE-CONTROL-001, eligible 2026-10-15 re-run): a mode 0 break of a list
         * running mid-draw returned that list's queue id. Breaking a stalled list, the only active
         * list the runtime has, is UNMEASURED and returns its queue id by the same rule. Known
         * divergence: a list enqueued with no stall address runs to completion inside
         * sceGeListEnQueue, so on the measured sequence the runtime has no active list and returns
         * 0x80000020, and the following ListSync and DrawSync peeks read 0 where the PSP read the
         * queue id, 4 and 2. */
        return s_ge_lists[active_slot].uid;
    } else {
        /* Mode 1: reset every queue and return 0. PSP-measured (PSP-GE-CONTROL-001, eligible
         * 2026-10-15 re-run): a reset with one list stalled at its stall address returned 0,
         * not that list's queue id. A reset with a paused list is UNMEASURED and returns 0 by
         * the same rule. */
        /* The driver frees every slot and rebuilds its free list; it sets no list's event flag
         * bit, so a blocking sync on a removed list stays parked (PSP-GE-SYNC-001
         * ge-list-sync-cancelled-wait: no return). */
        for (int i = 0; i < GE_LIST_MAX; i++) {
            if (ge_log_on() && s_ge_lists[i].status != GE_LIST_FREE &&
                s_ge_lists[i].status != GE_LIST_COMPLETED)
                fprintf(stderr, "GE_BREAK: cancelled queue list_id=0x%08x\n", s_ge_lists[i].uid);
            s_ge_lists[i].status = GE_LIST_FREE;
            s_ge_lists[i].busy = 0;
        }
        s_ge_masked_list = NULL;
        s_ge_timing_drawing = 0;
        ge_free_rebuild();
        ge_sync_wake();
        return 0u;
    }
}

static uint32_t h_GeContinue(CpuState *s) {
    if (!ge_async_settle(s, GE_THREAD_WAIT_QUEUE)) return 0;
    int paused_slot = -1;
    for (int i = 0; i < GE_LIST_MAX; i++) {
        if (s_ge_lists[i].status == GE_LIST_PAUSED) {
            paused_slot = i;
            break;
        }
    }
    if (paused_slot == -1) {
        /* PSP-GE-CONTROL-001: idle. PSP-GE-SIGNAL-002: still busy. */
        return ge_queue_head() < 0 && !s_ge_timing_drawing ? 0u : GE_ERROR_NO_ACTIVE_LIST;
    }

    s_ge_lists[paused_slot].status = GE_LIST_STALLED;
    if (ge_signal_handler_running() || s_ge_masked_list) return 0;
    if (ge_log_on())
        fprintf(stderr, "GE_CONTINUE: resuming list_id=0x%08x cur_pc=0x%08x stall=0x%08x\n",
                s_ge_lists[paused_slot].uid, s_ge_lists[paused_slot].current_pc,
                s_ge_lists[paused_slot].stall_addr);

    if (s_ge_lists[paused_slot].stall_addr == 0 ||
        s_ge_lists[paused_slot].current_pc != s_ge_lists[paused_slot].stall_addr) {
        if (ge_async_open(s, paused_slot, s_ge_lists[paused_slot].current_pc, 1)) {
            ge_async_call_done(s);
            return 0;
        }
        uint32_t next_pc = 0;
        if (!ge_list_run(s, paused_slot, s_ge_lists[paused_slot].current_pc, 1, &next_pc)) /* 1 = resume */
            return 0;

        if (next_pc == 0) {
            SR_FLIGHT_RECORD_CLASS(SR_FLIGHT_CLASS_GE, SR_FLIGHT_KIND_GE_LIST_FINISH,
                                   s_ge_lists[paused_slot].uid, s_ge_lists[paused_slot].start_pc,
                                   s_ge_lists[paused_slot].stall_addr, next_pc);
            ge_list_reached_end(s, paused_slot);
            ge_queue_run(s);
        } else {
            s_ge_lists[paused_slot].current_pc = next_pc;
            s_ge_lists[paused_slot].status = GE_LIST_STALLED;
            ge_signal_take_switch(s);
        }
    }

    return 0;
}

/* sceGeListDeQueue(qid): an id that names no list is 0x80000100 (PSP-GE-SYNC-001
 * ge-list-dequeue-unknown). A list that has started is BUSY (0x80000021) and stays where it
 * is, whether stalled (PSP-GE-CONTROL-001: the next peeks still read 3) or completed and not
 * yet freed by a sceGeDrawSync(0) (PSP-GE-SYNC-001 ge-list-sync-completed-poll). A queued
 * list that has not started leaves the queue, its slot is freed and its waiters return 0
 * (uofw sceGeListDeQueue, UNMEASURED). */
static uint32_t h_GeListDeQueue(CpuState *s) {
    if (!ge_async_settle(s, GE_THREAD_WAIT_QUEUE)) return 0;
    uint32_t qid = A0;
    int slot = ge_list_slot(qid);
    if (slot < 0 || s_ge_lists[slot].status == GE_LIST_FREE) return GE_ERROR_INVALID_LIST_ID;
    if (s_ge_lists[slot].busy) return GE_ERROR_LIST_BUSY;
    s_ge_lists[slot].status = GE_LIST_FREE;
    ge_free_push(slot);
    s_ge_list_done_bits |= ge_slot_bit(slot);
    ge_sync_wake();
    return 0;
}

static uint32_t h_GeEdramGetAddr(CpuState *s) { (void)s; return 0x04000000; }

#ifdef SR_HLE_THREAD_SELFTEST
/* Test-build-only read of a callback slot: its signal function, or 0 when the slot is free. */
uint32_t sr_hle_test_ge_callback_signal_func(uint32_t cbid) { return ge_list_signal_func(cbid); }
#endif

/* sceGeSetCallback(info): the lowest free id of the 16-entry table. With all 16 set, it returns
 * 0x80000022 and leaves the table as it was (uofw f7b06231 src/kd/ge/ge.c sceGeSetCallback,
 * UNMEASURED). Modelled, not PSP-measured: said once per run, and on each refusal under the GE log. */
static uint32_t h_GeSetCallback(CpuState *s) {
    if (ge_signal_handler_running()) return ge_signal_reentry_stop("sceGeSetCallback");
    uint32_t info = A0;
    if (!info || !sr_guest_span_readable(info, 16u))
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    for (uint32_t i = 0; i < (uint32_t)(sizeof(s_ge_cb) / sizeof(s_ge_cb[0])); i++) {
        GeCallback *cb = &s_ge_cb[i];
        if (cb->used != GE_CB_ALLOCATED) {
            if (!cb->used || !cb->signal_func) {
                cb->signal_func = MEM_R32(info + 0);
                cb->signal_arg  = MEM_R32(info + 4);
            }
            if (!cb->used || !cb->finish_func) {
                cb->finish_func = MEM_R32(info + 8);
                cb->finish_arg  = MEM_R32(info + 12);
            }
            cb->used = GE_CB_ALLOCATED;
            if (ge_log_on())
                fprintf(stderr, "GE_SET_CB: cbid=%u sig=0x%08x/0x%08x fin=0x%08x/0x%08x\n",
                        i, s_ge_cb[i].signal_func, s_ge_cb[i].signal_arg,
                        s_ge_cb[i].finish_func, s_ge_cb[i].finish_arg);
            return i;
        }
    }
    static int s_ge_cb_full_reported;
    if (!s_ge_cb_full_reported || ge_log_on()) {
        s_ge_cb_full_reported = 1;
        fprintf(stderr, "HLE: modelled, not PSP-measured: sceGeSetCallback with all 16 callback ids "
                        "set answers 0x%08x and registers nothing (uofw sceGeSetCallback)\n",
                GE_ERROR_OUT_OF_MEMORY);
    }
    return GE_ERROR_OUT_OF_MEMORY;
}

void hle_register_ge_handlers(void) {
    /* sceGe_user */
    sr_hle_register(0xab49e76a, "sceGeListEnQueue", h_GeListEnQueue);
    sr_hle_register(0xb287bd61, "sceGeDrawSync", h_GeDrawSync);
    sr_hle_register(0xe47e40e4, "sceGeEdramGetAddr", h_GeEdramGetAddr);
    sr_hle_register(0xa4fc06a4, "sceGeSetCallback", h_GeSetCallback);
    sr_hle_register(0x03444eb4, "sceGeListSync", h_GeListSync);
    sr_hle_register(0x05db22ce, "sceGeUnsetCallback", h_GeUnsetCallback);
    sr_hle_register(0x1f6752ad, "sceGeEdramGetSize", h_GeEdramGetSize);
    sr_hle_register(0xb77905ea, "sceGeEdramSetAddrTranslation", h_GeEdramSetAddrTranslation);
    sr_hle_register(0xe0d68148, "sceGeListUpdateStallAddr", h_GeListUpdateStallAddr);
    sr_hle_register(0xe66cb92eu, "sceGeGetStack", h_GeGetStack);
    sr_hle_register(0xdc93cfef, "sceGeGetCmd", h_GeGetCmd);
    sr_hle_register(0x57c8945b, "sceGeGetMtx", h_GeGetMtx);
}

/* Registration runs of the shared helpers in hle.c (#307). Each holds one run of this file's
 * registrations, in their order, and is called from the helper where the run stood. */

/* From hle_register_kernel_import_sweep_handlers(). */
void hle_register_kernel_import_sweep_ge(void) {
    sr_hle_register(0x1c0d95a6, "sceGeListEnQueueHead", h_GeListEnQueueHead);
    sr_hle_register(0x4c06e472, "sceGeContinue", h_GeContinue);
    sr_hle_register(0xb448ec0d, "sceGeBreak", h_GeBreak);
    sr_hle_register(0x5fb86ab0, "sceGeListDeQueue", h_GeListDeQueue);
    /* sceGeSaveContext / sceGeRestoreContext are refused, not faked. The modeled GE state
     * (GeState in ge_shared.h) carries 2048 bytes of CLUT RAM plus matrix banks
     * and derived fields, so it cannot fit a 2048-byte PspGeContext, and the 256-entry
     * command register file alone does not capture matrices or CLUT contents. A restore
     * therefore cannot reinstate what a save would need, so both refuse with the GE
     * controlled-refusal code and write nothing to the guest buffer. */
    sr_hle_register_unsupported(0x438a385au, "sceGeSaveContext", 0x80020002u);
    sr_hle_register_unsupported(0x0bf608fbu, "sceGeRestoreContext", 0x80020002u);
}
