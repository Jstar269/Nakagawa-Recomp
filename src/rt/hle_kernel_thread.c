// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors
// Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
// Modified by Nakagawa Recomp contributors, 2026-08-11.
// See NOTICE.md for upstream lineage and modification provenance.
// Derived from PPSSPP (https://github.com/hrydgard/ppsspp), GPL-2.0-or-later
// Copyright (c) 2012- PPSSPP Project and contributors

/* Threads and callbacks: thread lifecycle, waits and wakeups, priorities and callbacks.
 * Extracted from hle.c on 2026-10-31 (#307). */

#include "hle_internal.h"
#include "ge_scene.h"
#include "state_direct.h" /* direct save states: the waits whose rest is data (#2146) */

extern int sr_libc_death_wish;    /* defined with h_ExitGame below */
static int sr_thread_dispatch_callbacks_once(uint32_t thread_uid);
#define HLE_KERNEL_ERROR_ILLEGAL_SIZE 0x800201bcu   /* SCE_KERNEL_ERROR_ILLEGAL_SIZE */

/* AllocateVpl / AllocateVplCB blocking forms integrated with fiber wait queues (PR-G). */

/* ThreadManForUser, backed by the fiber scheduler (src/rt/sched.c). */
/* sceKernelCreateThread argument checks, each from a PSPAutotests
 * tests/threads/threads/create.expected cell recorded on a PSP (2ed7c9c5): a NULL name returns
 * 0x80020001; an attribute bit outside the user mask 0xf8f060ff returns ILLEGAL_ATTR; a priority
 * outside 8..0x77 returns ILLEGAL_PRIORITY; a stack size under 0x200 (zero included) returns
 * ILLEGAL_STACK_SIZE; an entry that is not guest memory returns 0x800200d3, while a NULL entry
 * creates. Which error wins when several arguments are wrong is not measured. This HLE serves user
 * code only, so the KERNEL attribute (0x1000) is refused, which PPSSPP allows for kernel callers. */
#define HLE_KERNEL_ERROR_ERROR 0x80020001u          /* SCE_KERNEL_ERROR_ERROR */
#define HLE_KERNEL_ERROR_ILLEGAL_STACK_SIZE 0x80020194u
#define HLE_THREAD_USER_ATTR_MASK 0xf8f060ffu
#define HLE_THREAD_USER_PRIORITY_MIN 8
#define HLE_THREAD_USER_PRIORITY_MAX 0x77
static uint32_t h_CreateThread(CpuState *s) {
    /* a0=name, a1=entry, a2=priority, a3=stackSize, t0=attr (stack_arg 0). Returns a UID bound
     * to the entry. sched_create_thread returns 0 when the TCB table or the stack arena is
     * exhausted; real PSP fails such a create instead of granting a smaller stack. */
    char name[32] = {0};
    if (!A0) return HLE_KERNEL_ERROR_ERROR;
    /* A name longer than 31 characters is cut to 31, not refused (the "Long name" cell). */
    for (uint32_t i = 0; i < sizeof(name) - 1u; i++) {
        if (!sr_guest_span_readable(A0 + i, 1u)) return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
        name[i] = (char)MEM_R8(A0 + i);
        if (!name[i]) break;
    }
    if (A1 != 0u && !sr_guest_span_readable(A1, 4u)) return SCE_KERNEL_ERROR_KERNEL_ILLEGAL_ADDR;
    const uint32_t attr = stack_arg(s, 0);
    if (attr & ~HLE_THREAD_USER_ATTR_MASK) return SCE_KERNEL_ERROR_ILLEGAL_ATTR;
    if ((int)A2 < HLE_THREAD_USER_PRIORITY_MIN || (int)A2 > HLE_THREAD_USER_PRIORITY_MAX)
        return SCE_KERNEL_ERROR_ILLEGAL_PRIORITY;
    if (A3 < 0x200u) return HLE_KERNEL_ERROR_ILLEGAL_STACK_SIZE;
    uint32_t uid = sched_create_thread_ex(A1, (int)A2, A3, attr, name);
    if (uid) sched_mark_code_pointer_entry(uid);   /* the entry is a guest code pointer (#1375) */
    /* pspautotests tests/threads/scheduling/dispatch, as read in issue #5681: a create from a thread
     * that suspended dispatch turns it back on. Not in the record, so they change nothing: a refused
     * create, one with the CPU's interrupts off, one inside an interrupt or GE handler, and one
     * from a thread that runs while another thread's suspension is in force. */
    if (uid && sched_current_suspended_dispatch() && !hle_in_interrupt_handler())
        (void)sched_resume_dispatch(1u);
    return uid ? uid : 0x80020190u;   /* SCE_KERNEL_ERROR_NO_MEMORY */
}
static uint32_t h_StartThread(CpuState *s) {
    /* a0=thid, a1=arglen, a2=argp. Mark ready, then preempt if it is higher priority -- PSP
     * runs a higher-priority started thread immediately. */
    uint32_t thid = A0;
    /* PSPAutotests tests/threads/threads/start.expected (recorded on a PSP, 2ed7c9c5): an argument
     * length that is negative as a signed int, or a non-NULL block at 0xDEADBEEF or 0x80000000,
     * refuses with 0x800200d3 and leaves the thread dormant. A NULL block starts the thread with no
     * argument. Those are the only block addresses the cells measure. The runtime refuses a block
     * that is not readable guest memory, plus any block whose physical address is under the
     * scratchpad (0x00010000), which is what makes 0x80000000 (physical 0) refuse. Scratchpad and
     * kernel-segment blocks (0x88800000) are unmeasured: the first is accepted, the second is accepted
     * here too although a PSP's user-pointer check may refuse it. Only a dormant thread reaches this
     * check, so the id and state errors keep their results. */
    if (sched_is_dormant(thid) &&
        ((int32_t)A1 < 0 ||
         (A1 != 0u && A2 != 0u && (SR_PHYS(A2) < 0x00010000u || !sr_guest_span_readable(A2, A1)))))
        return SCE_KERNEL_ERROR_KERNEL_ILLEGAL_ADDR;
    uint32_t result = sched_start_thread(thid, A1, A2);
    /* Historical "libc_main_thid" re-seed -- REMOVED. Statically and dynamically proven
     * to be part of the guest module/EH-metadata registry, not a thread ID scalar. */
    return result == 0 ? sched_preempt_answer(0u) : result;
}
extern void sr_exitsnap_capture(CpuState *s);
extern void sr_exitsnap_dump_latest(const char *tag);
static int s_exit_delete_request;
static uint32_t h_ExitThread(CpuState *s) {
    /* sceKernelExitThread(status): TERMINAL for the calling thread, unconditionally --
     * sched_exit_current() at the bottom records the status, releases WaitThreadEnd
     * joiners, unregisters the libc thread state, marks the TCB DORMANT, and switches
     * away; control never returns to the guest caller. Historical builds carried
     * launcher/worker "survive their own exit" bypasses here (return 0 and keep the
     * caller running); those are GONE -- the earlier comments describing them were stale.
     * Do not reintroduce a survival path: a route that deadlocks with no runnable
     * threads after a legitimate exit has a bug in whatever failed to keep its awaited
     * state alive, not in the exit itself.
     *
     * death_wish: if h_KernelPrintf just saw the libc reentrancy guard fire ("should be
     * called from main thread" / "no reent structure"), the dying thread's libc state is
     * already corrupt and its _exit() path is unwinding -- exit the host process instead
     * of scheduling into a broken world. The root and launcher threads are exempt: their
     * exit is part of normal boot teardown, not a libc failure. The exemption is a ROLE
     * test, not a UID-number test: a build with no launcher binding exempts nothing, so
     * an ordinary thread cannot inherit the exemption by its allocated number. */
    /* A GE signal handler runs in interrupt context (hle_route.c): there is no thread to end. */
    if (ge_signal_handler_running()) {
        const char *name = s_exit_delete_request ? "sceKernelExitDeleteThread" : "sceKernelExitThread";
        s_exit_delete_request = 0;
        return hle_unmodelled_stop(name, "called while a GE signal handler runs has no measured result");
    }
    int death_wish = sr_libc_death_wish;
    uint32_t uid = sched_current_uid();
    if (sched_uid_is_root(uid) || sched_uid_is_launcher(uid)) {
        death_wish = 0;
    }
    /* Trace call stack via RA chain */
    fprintf(stderr, "TRACE_EXIT: uid=0x%x pc=0x%08x ra=0x%08x ra2=0x%08x ra3=0x%08x\n",
            uid, s->pc, s->r[31],
            s->r[29] ? MEM_R32(s->r[29] + 0x0c) : 0,
            s->r[29] ? MEM_R32(s->r[29] + 0x10) : 0);
    fflush(stderr);
    /* ExitThread terminates only the caller. Joiners are released by
     * sched_exit_current(); waking an unrelated sleeping thread here fabricates a
     * sceKernelWakeupThread that the guest never issued. In HST that compatibility
     * shortcut let a short-lived character-resource worker wake the launcher, whose
     * teardown then destroyed the singleton beneath a sibling worker (issue #126).
     * Keep the env-gated primary-worker diagnostics independent of guest scheduling. */
    if (sched_uid_is_worker(uid)) {
        sr_exitsnap_capture(s);
        sr_exitsnap_dump_latest("worker-exit-pre");
    }
    fprintf(stderr, "HLE: ExitThread cur_uid=0x%x ra=0x%08x (death_wish=%d)\n",
            uid, s->r[31], death_wish);
    fprintf(stderr,
            "  regs uid=0x%x: pc=0x%08x sp=0x%08x gp=0x%08x k0=0x%08x k0+4=0x%08x k0+0x38c=0x%08x "
            "v0=0x%08x a0=0x%08x t0..t3=0x%08x/0x%08x/0x%08x/0x%08x s0..s3=0x%08x/0x%08x/0x%08x/0x%08x\n",
            uid, s->pc, s->r[29], s->r[28], s->r[26], s->r[26] ? MEM_R32(s->r[26] + 4) : 0, s->r[26] ? MEM_R32(s->r[26] + 0x38c) : 0,
            s->r[2], s->r[4], s->r[8], s->r[9], s->r[10], s->r[11],
            s->r[16], s->r[17], s->r[18], s->r[19]);
    if (death_wish) {
        /* The run end skips the host atexit handlers (libc has already burned -- the death
         * wish is unconditional at this point) and runs the end-of-process reports itself. */
        fprintf(stderr, "GAMELOG: Guest requested exit (libc guard chain)\n");
        fflush(stderr);
        sr_flight_fatal(SR_FLIGHT_KIND_FATAL_HOST, s->pc, uid, 1u);
        sr_run_end(1, "guest_exit_failed", "the guest's own exit path failed");
    }
    int delete_request = s_exit_delete_request;
    s_exit_delete_request = 0;
    if (delete_request)
        sched_exit_current_delete((int32_t)A0);
    else
        sched_exit_current((int32_t)A0);
    return 0;
}
static uint32_t h_ExitDeleteThread(CpuState *s) {
    /* Share the terminal diagnostics and death-wish handling with ExitThread,
     * but select the delete-at-exit lifecycle operation at its final handoff. */
    s_exit_delete_request = 1;
    return h_ExitThread(s);
}
/* SR_WAIT_TIMING=1 (#6101). Fit max(request, 200 + settle/MHz) + back/MHz
 * to PSP-WAIT-KINDS-001 (PSP-3000 median, 10 and 500 us at 222 and 333 MHz).
 * These are fitted cycle counts. PSP-THREAD-COSTS-001 corroborates the shape
 * only (CAPTURED). Other inputs are extrapolations, including 1 and 2 us,
 * for which the PSP sometimes returned immediately. Only the two plain
 * syscalls below use the fit. Runtime delays keep their own deadlines. */
#define WAIT_TIMING_FLOOR_US 200u
#define WAIT_TIMING_DELAY_SETTLE 1200u     /* CPU cycles */
#define WAIT_TIMING_DELAY_BACK 5600u
#define WAIT_TIMING_TIMEOUT_SETTLE 1300u
#define WAIT_TIMING_TIMEOUT_BACK 8700u

static int s_wait_timing = -1;              /* -1 until SR_WAIT_TIMING is read */
int wait_timing_on(void) {
    if (s_wait_timing < 0) {
        const char *on = getenv("SR_WAIT_TIMING");
        s_wait_timing = on && strcmp(on, "1") == 0;
        if (s_wait_timing)
            fprintf(stderr, "WAIT_TIMING: on, fitted DelayThread and WaitSema deadlines "
                            "(PSP-WAIT-KINDS-001), CPU clock %u MHz\n",
                    (unsigned)sr_power_cpu_clock_mhz());
    }
    return s_wait_timing;
}
#ifdef SR_HLE_THREAD_SELFTEST
/* 1 or 0, or -1 to read SR_WAIT_TIMING again. */
void sr_hle_test_wait_timing(int on) { s_wait_timing = on; }
#endif

static uint64_t wait_timing_us(uint64_t usec, uint32_t settle, uint32_t back) {
    if (usec == 0u || !wait_timing_on()) return usec;
    uint32_t mhz = sr_power_cpu_clock_mhz();
    if (mhz == 0u) mhz = SR_POWER_BOOT_CPU_MHZ;
    /* In cycles, so that the two fractions are rounded once, together. */
    const uint64_t floor_cycles = (uint64_t)WAIT_TIMING_FLOOR_US * mhz + settle;
    if (usec > floor_cycles / mhz) {
        const uint64_t way_back = ((uint64_t)back + mhz / 2u) / mhz;
        return usec > UINT64_MAX - way_back ? UINT64_MAX : usec + way_back;
    }
    return (floor_cycles + back + mhz / 2u) / mhz;
}
uint64_t wait_timing_delay_us(uint64_t usec) {
    return wait_timing_us(usec, WAIT_TIMING_DELAY_SETTLE, WAIT_TIMING_DELAY_BACK);
}
uint64_t wait_timing_timeout_us(uint64_t usec) {
    return wait_timing_us(usec, WAIT_TIMING_TIMEOUT_SETTLE, WAIT_TIMING_TIMEOUT_BACK);
}

/* The delay of DelayThread and DelaySysClockThread: 0 when it runs its course, or the result a
 * sceKernelReleaseWaitThread ended it with (sched_release_thread_delay). */
static uint32_t delay_thread_for_usec(uint64_t usec) {
    uint32_t released = 0u;
    return sched_delay_thread_current(usec, &released) ? released : 0u;
}
/* sceKernelDelayThread: delays the calling thread by usec microseconds.
 * PSP-3001 6.6.1 hardware measurement (#340): sceKernelDelayThread(0) returns 0
 * without yielding to an equal-priority ready thread and without dispatching
 * pending callbacks. Context check (CAN_NOT_WAIT) still precedes. (L2/L3) */
static uint32_t h_DelayThread(CpuState *s) {
    const uint32_t refused = hle_wait_refused();
    if (refused) return refused;
    if (A0 == 0) return 0;
    return delay_thread_for_usec(wait_timing_delay_us(A0));
}
/* The delay of DelayThreadCB and DelaySysClockThreadCB until `end_time`. `restored`: a direct save
 * state put the thread back inside its delay, which has just ended; the deadline is with it. */
static uint32_t delay_thread_cb_until(uint64_t end_time, int restored) {
    const uint32_t thread_uid = sched_current_uid();
    while (restored || sched_vtime_us() < end_time) {
        uint32_t released = 0u;
        int was_released;
        if (restored) {
            was_released = sched_finish_parked_delay(&end_time, &released);
            restored = 0;
        } else {
            if (sr_thread_has_pending_callbacks(thread_uid)) {
                sr_thread_dispatch_callbacks();
                sched_vtime_refresh();
                continue;
            }
            uint64_t remaining = end_time - sched_vtime_us();
            sched_set_current_cb_wait(1);
            sched_park_next_block(SR_PARK_DELAY_CB, end_time, 0u);
            was_released = sched_delay_thread_current(remaining, &released);
        }
        sched_set_current_cb_wait(0);
        if (was_released) return released;
        sched_vtime_refresh();
    }
    return 0;
}
/* sceKernelDelayThreadCB: delays the calling thread while servicing callbacks.
 * PSP-3001 6.6.1 hardware measurement (#340): sceKernelDelayThreadCB(0) returns 0
 * without yielding to an equal-priority ready thread, and dispatches pending
 * callbacks (exactly once). Context check (CAN_NOT_WAIT) still precedes. (L6/L7) */
static uint32_t h_DelayThreadCBForUsec(uint64_t usec) {
    const uint32_t refused = hle_wait_refused();   /* L6/L7, L318 */
    if (refused) return refused;
    uint32_t thread_uid = sched_current_uid();
    if (usec == 0) {
        /* Zero delay stays non-blocking: visit each callback slot present at entry at most
         * once, so a callback that re-notifies itself remains pending for a later pump.
         * CheckCallback is the explicit pump and keeps dispatching until the queue is empty. */
        if (sr_thread_has_pending_callbacks(thread_uid)) {
            (void)sr_thread_dispatch_callbacks_once(thread_uid);
        }
        return 0;
    }
    sched_vtime_refresh();
    return delay_thread_cb_until(sched_vtime_deadline_after(usec), 0);
}
uint32_t hle_delay_cb_restored(void) { return delay_thread_cb_until(0u, 1); }
static uint32_t h_DelayThreadCB(CpuState *s) {
    return h_DelayThreadCBForUsec(A0);
}

static uint32_t h_ReadSysClockDelay(uint32_t addr, uint64_t *usec_out) {
    if (!addr || !usec_out || !sr_guest_span_readable(addr, 8u))
        return SCE_KERNEL_ERROR_KERNEL_ILLEGAL_ADDR;
    uint64_t low = MEM_R32(addr);
    uint64_t high = MEM_R32(addr + 4u);
    *usec_out = low | (high << 32);
    return 0;
}

/* Public PSPSDK pspthreadman.h: int sceKernelDelaySysClockThread(SceKernelSysClock *delay)
 * and int sceKernelDelaySysClockThreadCB(SceKernelSysClock *delay). The only argument is
 * the pointer in $a0; the SceKernelSysClock it names (low word, high word) is the delay in
 * microseconds, so $a1 is not an argument of either call. */
static uint32_t h_DelaySysClockThread(CpuState *s) {
    (void)s;
    const uint32_t refused = hle_wait_refused();
    if (refused) return refused;
    uint64_t usec;
    uint32_t result = h_ReadSysClockDelay(A0, &usec);
    if (result != 0u) return result;
    return delay_thread_for_usec(usec);
}

static uint32_t h_DelaySysClockThreadCB(CpuState *s) {
    (void)s;
    const uint32_t refused = hle_wait_refused();
    if (refused) return refused;
    uint64_t usec;
    uint32_t result = h_ReadSysClockDelay(A0, &usec);
    if (result != 0u) return result;
    return h_DelayThreadCBForUsec(usec);
}
/* sceKernelChangeThreadPriority(thid, priority).  Validation, the stored value and the
 * scheduling boundary at the call (the PSPAutotests threads/threads/change.expected
 * cells) are sched_set_priority's. */
static uint32_t h_ChangeThreadPriority(CpuState *s) {
    return sched_set_priority(A0, (int)A1);
}

/* sceKernelChangeCurrentThreadAttr: changes the current thread's attribute bits.
 * PSPSDK signature: int sceKernelChangeCurrentThreadAttr(int unknown, SceUInt attr)
 * First argument (A0): mask of bits to clear
 * Second argument (A1): mask of bits to set
 * Returns 0 on success, or an error code.
 * Only the VFPU bit (0x00004000, the common call with set mask PSP_THREAD_ATTR_VFPU)
 * is accepted and recorded; any other bit fails closed with ILLEGAL_ATTR until its
 * semantics are evidenced. The runtime does not gate VFPU use on this bit. */
static uint32_t h_ChangeCurrentThreadAttr(CpuState *s) {
    (void)s;
    return sched_change_current_thread_attr(A0, A1);
}

/* sceKernelSuspendThread(thid) / sceKernelResumeThread(thid) /
 * sceKernelRotateThreadReadyQueue(priority).  Public PSPSDK pspthreadman.h prototypes;
 * semantics and error codes are documented at the sched_*_thread functions in sched.c.
 * Resume applies strict-priority preemption once the thread is runnable again, like
 * WakeupThread. */
static uint32_t h_SuspendThread(CpuState *s) {
    (void)s;
    return sched_suspend_thread(A0);
}
static uint32_t h_ResumeThread(CpuState *s) {
    (void)s;
    uint32_t result = sched_resume_thread(A0);
    return result == 0 ? sched_preempt_answer(0u) : result;
}
static uint32_t h_RotateThreadReadyQueue(CpuState *s) {
    (void)s;
    return sched_rotate_thread_ready_queue((int)A0);
}

/* TerminateThread and TerminateDeleteThread from an interrupt handler (VBLANK, alarm, VTimer,
 * GE finish). No PSP measurement covers either: PSPAutotests calls TerminateThread only from a
 * thread. PPSSPP-derived, not PSP-measured: hrydgard/ppsspp
 * 3bc60270eae3069f13dfbfdb7292a7e1375de6f6, Core/HLE/sceKernelThread.cpp:
 * - sceKernelTerminateThread answers ILLEGAL_CONTEXT (0x80020064) there when the compiled SDK
 *   version is 3.08 or later. With an earlier SDK it refuses thread 0 with ILLEGAL_THID and a
 *   stopped thread with DORMANT, and otherwise stops the target and returns 0.
 * - sceKernelTerminateDeleteThread has no interrupt check: it refuses thread 0 with ILLEGAL_THID,
 *   answers CAN_NOT_WAIT with dispatch disabled and SDK 3.08 or later, and otherwise stops and
 *   deletes the target.
 * The first answer of each call from an interrupt handler, an error included, is logged with
 * the import, the thread and the result (terminate_intr_answer); later ones are not. Two cells
 * stay named stops. The handler runs on the interrupted thread's own host coroutine, so that
 * thread cannot be torn down from inside it:
 * the scheduler refuses it (sched_terminate_thread answers ILLEGAL_CONTEXT for exactly that
 * target in interrupt context), and PPSSPP, which switches the thread off the CPU before a
 * handler runs, is no reference for it. TerminateDeleteThread with SDK 3.08 or later and
 * dispatch disabled stops too: the thread-context handlers do not model that check either. */
#define TERMINATE_IN_INTERRUPT_MIN_SDK 0x03080000u
static int s_terminate_intr_noted;
static int s_terminate_intr_answer_noted[2];   /* [0] TerminateThread, [1] TerminateDeleteThread */
#ifdef SR_HLE_THREAD_SELFTEST
void sr_hle_test_reset_terminate_intr_notes(void) {
    s_terminate_intr_noted = 0;
    s_terminate_intr_answer_noted[0] = s_terminate_intr_answer_noted[1] = 0;
}
#endif
/* Every PPSSPP-derived answer of terminate_from_interrupt passes here, so the first one of
 * each call is logged whichever it is (an error, a stop, a deletion), as the second-tier rule
 * of docs/ARCHITECTURE.md requires. The named stops log themselves. */
static uint32_t terminate_intr_answer(const char *import_name, uint32_t uid, int delete_after,
                                      uint32_t result) {
    int *noted = &s_terminate_intr_answer_noted[delete_after ? 1 : 0];
    if (!*noted) {
        *noted = 1;
        fprintf(stderr, "HLE: PPSSPP-derived, not PSP-measured: %s of thread 0x%x from an "
                        "interrupt handler answers 0x%08x%s; later answers of this call from an "
                        "interrupt handler are not logged\n",
                import_name, uid, result,
                result != 0u ? "" : delete_after ? " (stopped and deleted)" : " (stopped)");
    }
    return result;
}
static uint32_t terminate_thread(uint32_t uid) {
    const uint32_t result = sched_terminate_thread(uid);
    if (result == 0u) module_entry_caller_gone(uid);
    return result;
}
static uint32_t terminate_from_interrupt(const char *import_name, uint32_t uid, int delete_after) {
    if (uid == 0u)
        return terminate_intr_answer(import_name, uid, delete_after, SCE_KERNEL_ERROR_ILLEGAL_THID);
    if (delete_after && g_sdk_version >= TERMINATE_IN_INTERRUPT_MIN_SDK &&
        !sched_dispatch_enabled())
        return hle_unmodelled_stop(import_name, "of thread 0x%x from an interrupt handler with "
                                   "dispatch disabled is not modelled", uid);
    if (!delete_after && sched_is_dormant(uid))
        return terminate_intr_answer(import_name, uid, delete_after, SCE_KERNEL_ERROR_DORMANT);
    uint32_t result = terminate_thread(uid);
    if (result == SCE_KERNEL_ERROR_ILLEGAL_CONTEXT)
        return hle_unmodelled_stop(import_name, "of thread 0x%x from the interrupt handler that "
                                   "interrupted it is not modelled", uid);
    if (result == 0u && delete_after) result = sched_delete_thread(uid);
    /* No dispatch here: the interrupted thread resumes when the handler returns, and the
     * scheduler boundary after the episode picks any thread the termination readied. */
    return terminate_intr_answer(import_name, uid, delete_after, result);
}
static uint32_t h_TerminateDeleteThread(CpuState *s) {
    if (sched_servicing_interrupts())
        return terminate_from_interrupt("sceKernelTerminateDeleteThread", A0, 1);
    uint32_t result = terminate_thread(A0);
    if (result != 0) return result;
    result = sched_delete_thread(A0);
    /* Let queued replacement waiters run only after the composite lifecycle
     * operation has finished deleting its target. */
    return sched_preempt_answer(result);
}
static uint32_t h_TerminateThread(CpuState *s) {
    if (sched_servicing_interrupts()) {
        if (g_sdk_version < TERMINATE_IN_INTERRUPT_MIN_SDK)
            return terminate_from_interrupt("sceKernelTerminateThread", A0, 0);
        if (!s_terminate_intr_noted) {
            s_terminate_intr_noted = 1;
            fprintf(stderr, "HLE: PPSSPP-derived, not PSP-measured: sceKernelTerminateThread "
                            "(NID 0x616403ba) from an interrupt handler answers ILLEGAL_CONTEXT "
                            "(0x80020064)\n");
        }
        return 0x80020064u; /* SCE_KERNEL_ERROR_ILLEGAL_CONTEXT */
    }
    /* DORMANT and invalid/self targets have distinct public PSPSDK error
     * classes; sched_terminate_thread supplies ILLEGAL_THID/UNKNOWN_THID. */
    if (sched_is_dormant(A0)) return 0x800201a2u; /* SCE_KERNEL_ERROR_DORMANT */
    uint32_t result = terminate_thread(A0);
    return result == 0u ? sched_preempt_answer(0u) : result;
}
static uint32_t h_DeleteThread(CpuState *s) {
    return sched_delete_thread(A0);
}
static uint32_t h_GetThreadIdSched(CpuState *s) { (void)s; return sched_current_uid(); }
/* sceKernelGetThreadCurrentPriority(): the calling thread's current priority, as
 * sceKernelChangeThreadPriority last set it (hrydgard/ppsspp
 * caa91b54b53585811b0fd84405ea04aec72a952b, Core/HLE/sceKernelThread.cpp, returns
 * nt.currentPriority; PPSSPP-derived, not PSP-measured). */
static uint32_t h_GetThreadPriority(CpuState *s) { (void)s; return (uint32_t)sched_current_priority(); }
static uint32_t h_GetThreadExitStatus(CpuState *s) { return sched_thread_exit_status(A0); }
/* sceKernelGetThreadStackFreeSize(thid), thid 0 = the calling thread: the unused part of the
 * selected thread's own stack, from the scheduler's stack range and creation fill
 * (sched_thread_stack_free_size has the public evidence and the unmeasured cases). */
static uint32_t h_GetThreadStackFreeSize(CpuState *s) {
    (void)s;
    return sched_thread_stack_free_size(A0);
}
/* sceKernelCheckThreadStack(void): the calling thread's stack space left below its stack
 * pointer, that is $sp minus the low end of its stack. Measured on a PSP by pspautotests
 * tests/threads/threads/stackfree.expected (rev 2ed7c9c5), threads with a 0x1000-byte stack:
 * a thread that only calls it reads 0xEB0, and one that first puts a 1 KiB array in its frame
 * reads 0xAB0, 0x400 less, with or without the stack fill, so the value follows the stack
 * pointer and not the fill bytes. With the fill, and no 0xFF bytes written in the frame, it is
 * 0x10 above sceKernelGetThreadStackFreeSize (0xEB0 against 0xEA0, 0xAB0 against 0xAA0): the
 * 0x10 bytes at the low end that call does not count (sched_thread_stack_free_size). The main
 * thread's value is above 0x30000.
 * The caller's $sp is the guest's own: the import stub has no frame. A stack pointer outside
 * the thread's stack (an overflow, or code running on another stack) is not measured, nor is
 * a call with no current thread, so both stop the run by name. */
static uint32_t h_CheckThreadStack(CpuState *s) {
    uint32_t base = 0u, size = 0u, sp = s->r[29];
    if (!sched_current_thread_stack_range(&base, &size))
        return hle_unmodelled_stop("sceKernelCheckThreadStack", "with no current thread is not measured");
    if (sp < base || sp - base > size)
        return hle_unmodelled_stop("sceKernelCheckThreadStack",
                                   "with $sp 0x%08x outside the thread's stack 0x%08x+0x%x is not measured",
                                   sp, base, size);
    return sp - base;
}
/* sceKernelExtendThreadStack(size, func, param): func(param) runs on the calling thread, on a new
 * stack of `size` bytes, and its result is the call's. PSPAutotests tests/threads/threads/extend.expected
 * (rev 49ed32cd, recorded on a PSP): the thread is the same one, its status names the new stack
 * (0x4000 for 0x4000, 0x200 for 512, 0x300 for 640), a call inside the function gets a further stack,
 * sizes 0 to 384 are ILLEGAL_STACK_SIZE and -1 NO_MEMORY; the new stack starts with the thread's id and
 * is filled with 0xFF, and $k0 still points into the first one. After the return the first stack is
 * current again: PPSSPP-derived, not PSP-measured (hrydgard/ppsspp
 * 6711a8bba8c5b0f33b1d25eb3bb8e8ee0bab2655, Core/HLE/sceKernelThread.cpp, sceKernelExtendThreadStack
 * and __KernelReturnFromExtendStack), as are the function's first $sp, 16 bytes under the top, and the
 * caller's other registers, which the function gets and leaves as any callee does; the first use says so
 * in the log. A NULL function crashes a PSP. It, an unreadable one, a depth past sched.c's limit and a
 * call from an interrupt handler or with no current thread, which no recording has, stop the run by name. */
static uint32_t h_ExtendThreadStack(CpuState *s) {
    static int noted;
    const uint32_t size = A0, func = A1, param = A2;
    if (sched_servicing_interrupts() || sched_current_uid() == 0u)
        return hle_unmodelled_stop("sceKernelExtendThreadStack", "from an interrupt handler or with no current "
                                   "thread is not measured");
    if (size < 0x200u) return HLE_KERNEL_ERROR_ILLEGAL_STACK_SIZE;
    if (!func || (func & 3u) || !sr_guest_span_readable(func, 4u))
        return hle_unmodelled_stop("sceKernelExtendThreadStack", "with function 0x%08x is not measured", func);
    uint32_t stack = 0u;
    const int extended = sched_extend_stack(size, &stack);
    if (extended < 0)
        return hle_unmodelled_stop("sceKernelExtendThreadStack", "from a stack extended as deep as the runtime holds");
    if (!extended) return SCE_KERNEL_ERROR_NO_MEMORY;
    if (!noted) {
        noted = 1;
        fprintf(stderr, "HLE: PPSSPP-derived, not PSP-measured: the first stack pointer of "
                        "sceKernelExtendThreadStack's function, and the first stack coming back after it\n");
    }
    const uint32_t caller_sp = s->r[29], caller_ra = s->r[31];
    uint32_t fatal_target = 0u;
    s->r[4] = param;
    s->r[29] = stack;
    s->r[31] = SR_HOST_RETURN_PC;
    s->pc = func;
    if (hle_dispatch_guest_scoped(s, func, "sceKernelExtendThreadStack function", &fatal_target)) {
        s->flow_kind = SR_FLOW_FATAL;
        s->flow_target = fatal_target;
    }
    s->r[29] = caller_sp;
    s->r[31] = caller_ra;
    sched_end_stack_extension();
    return s->r[2];
}
/* sceKernelSleepThread[CB] blocks only when no wakeup is banked; a pending wakeup is
 * consumed and the call returns without waiting. The context check therefore asks the
 * wakeup count first, so a rejected call decrements nothing, sets no sleep marker, and
 * does not yield -- and a sleep that would have been satisfied immediately keeps
 * working with interrupts or dispatch disabled. (L18/L19, L22/L23) */
static uint32_t h_SleepThread(CpuState *s) {
    (void)s;
    uint32_t uid = sched_current_uid();
    if (hle_wakelog_on()) {
        static int n=0;
        if (n++<8) fprintf(stderr, "SLEEP uid=0x%x\n", uid);
    }
    if (!sched_current_has_pending_wakeup()) {
        const uint32_t refused = hle_wait_refused();
        if (refused) return refused;
    }
    return sched_thread_sleep();   /* 0, or WAIT_RELEASE from ReleaseWaitThread */
}
static uint32_t h_SleepThreadCB(CpuState *s) {
    (void)s;
    uint32_t uid = sched_current_uid();
    if (hle_wakelog_on()) {
        static int n=0;
        if (n++<8) fprintf(stderr, "SLEEP_CB uid=0x%x\n", uid);
    }
    if (!sched_current_has_pending_wakeup()) {
        const uint32_t refused = hle_wait_refused();
        if (refused) return refused;
    }
    return sched_thread_sleep_cb();   /* 0, or WAIT_RELEASE from ReleaseWaitThread */
}
static uint32_t h_WakeupThread(CpuState *s) {
    if (hle_wakelog_on()) { static int n=0; if (n++<8) fprintf(stderr, "WAKEUP target=0x%x (from 0x%x)\n", A0, sched_current_uid()); }
    uint32_t result = sched_thread_wakeup(A0);
    return result == 0 ? sched_preempt_answer(0u) : result;
}
static uint32_t h_CancelWakeupThread(CpuState *s) {
    int old = sched_thread_cancel_wakeup(A0);
    if (hle_wakelog_on()) { static int n=0; if (n++<8) fprintf(stderr, "CANCEL_WAKE target=0x%x old=%d (from 0x%x)\n", A0, old, sched_current_uid()); }
    return old < 0 ? SCE_KERNEL_ERROR_UNKNOWN_THID : (uint32_t)old;
}
static uint32_t h_WaitThreadEnd(CpuState *s) {
    return h_WaitThreadEnd_impl(s, 0);
}
static uint32_t h_WaitThreadEndCB(CpuState *s) {
    return h_WaitThreadEnd_impl(s, 1);
}
/* Error precedence: the thread is looked up before the output pointer is examined, so a UID
 * that names no thread answers UNKNOWN_THID whatever the pointer is, a null one included.
 * PPSSPP-derived, not PSP-measured: hrydgard/ppsspp 3bc60270eae3069f13dfbfdb7292a7e1375de6f6,
 * Core/HLE/sceKernelThread.cpp, sceKernelReferThreadRunStatus (kernelObjects.Get<PSPThread>
 * first, then the status range). Logged once per run, at the first unknown-UID answer. */
static int s_refer_run_status_order_noted;
static uint32_t h_ReferThreadRunStatus(CpuState *s) {
    uint32_t out = A1;
    SrThreadRunStatus rs;
    if (sched_thread_run_status(A0, &rs) < 0) {
        if (!s_refer_run_status_order_noted) {
            s_refer_run_status_order_noted = 1;
            fprintf(stderr, "HLE: PPSSPP-derived, not PSP-measured: sceKernelReferThreadRunStatus "
                            "checks thread 0x%x before its output pointer 0x%08x\n", A0, out);
        }
        return SCE_KERNEL_ERROR_UNKNOWN_THID;
    }
    if (out) {
        /* The whole 0x2c-byte record must be guest memory before the first write, as for
         * ReferThreadStatus: a partly mapped or unmapped out pointer answers ILLEGAL_ADDR
         * instead of a partial record and success. */
        if (!sr_guest_span_writable(out, 0x2cu)) return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
        for (uint32_t i = 0; i < 0x2c; i++) MEM_W8(out + i, 0);
        MEM_W32(out + 0x00, rs.size);
        MEM_W32(out + 0x04, rs.status);
        MEM_W32(out + 0x08, rs.currentPriority);
        MEM_W32(out + 0x0c, rs.waitType);
        MEM_W32(out + 0x10, rs.waitId);
        MEM_W32(out + 0x14, rs.wakeupCount);
        MEM_W32(out + 0x18, rs.runClocksLow);
        MEM_W32(out + 0x1c, rs.runClocksHigh);
        MEM_W32(out + 0x20, rs.intrPreemptCount);
        MEM_W32(out + 0x24, rs.threadPreemptCount);
        MEM_W32(out + 0x28, rs.releaseCount);
        if (hle_wakelog_on()) { static int n=0; if (n++<12) fprintf(stderr,
            "REFER_RUN target=0x%x status=%u pri=%u waitType=%u waitId=0x%x wakeups=%u\n",
            A0, rs.status, rs.currentPriority, rs.waitType, rs.waitId, rs.wakeupCount); }
    }
    return 0;
}
/* PSPAutotests e37443a681c6a4d562f32b6b48e1f4e36cd69c97,
 * tests/threads/threads/refer.c and refer.expected: through SDK 0x02060010
 * the write is capped at 104 bytes. The newer layout reports 108 bytes,
 * rejects a size above 108, and returns a zero trailing word in the
 * observed thread states. That word's meaning is unknown. Both layouts
 * leave a size-zero buffer alone and respect the requested write length. */
_Static_assert(sizeof(SrThreadInfo) == 0x68u, "SceKernelThreadInfo is 0x68 bytes");
static uint32_t h_ReferThreadStatus(CpuState *s) {
    if (!A1 || !sr_guest_span_readable(A1, 4u))
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    struct {
        SrThreadInfo prefix;
        uint32_t trailing_word;
    } record = {0};
    _Static_assert(sizeof(record) == 0x6cu, "Extended SceKernelThreadInfo is 0x6C bytes");
    if (sched_thread_info(A0, &record.prefix) != 0)
        return SCE_KERNEL_ERROR_UNKNOWN_THID;
    const uint32_t input_size = MEM_R32(A1);
    if (input_size == 0u) return 0;
    const int extended = g_sdk_version > 0x02060010u;
    /* A wait in the callback form of sceKernelWaitThreadEnd is type 9 with no SDK version and 0x109
     * with 6.06 (PSP-HLE-THREAD-TIME-001 and -002, tt-wait-*). From which version on, and whether
     * other CB waits have the bit, is not measured. */
    if (g_sdk_version >= 0x06060000u && sched_thread_waits_cb_join(A0)) record.prefix.waitType |= 0x100u;
    record.prefix.size = (uint32_t)(extended ? sizeof(record) : sizeof(record.prefix));
    if (extended && input_size > record.prefix.size) {
        fprintf(stderr, "HLE: sceKernelReferThreadStatus ILLEGAL_SIZE (0x800201bc): "
                        "requested=0x%08x max=0x%x sdk=0x%08x\n",
                input_size, record.prefix.size, g_sdk_version);
        return SCE_KERNEL_ERROR_ILLEGAL_SIZE;
    }
    const uint32_t write_size = input_size < record.prefix.size ? input_size : record.prefix.size;
    if (!sr_guest_span_writable(A1, write_size)) return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    for (uint32_t i = 0; i < write_size; i++)
        MEM_W8(A1 + i, ((const uint8_t *)&record)[i]);
    return 0;
}

/* I3: deepest-frame register snapshot when the worker (uid 0x115) is about to exit. The
 *   trace shows the worker exits via sceKernelExitThread after a
 *   Stop/Unload/Exit chain (run_err_new.log lines 165..180). The shutdown decision
 *   originates from a guest function (likely engine_Shutdown). Capturing r2/v0, r31/ra,
 *   r26/k0 stack, and PC at the moment the worker decides to unwind gives the calling
 *   function (i.e. the engine decision site). SR_EXITSNAP env-gates the trace. */
static int s_exitsnap_armed = -1;
typedef struct { uint32_t pc, ra, v0, k0, k0p4, a0, a1, a2, a3; uint64_t tick; } ExitSnap;
static ExitSnap s_last_worker_exit;
static int      s_last_worker_exit_valid = 0;
static int      s_last_worker_exit_count = 0;
void sr_exitsnap_capture(CpuState *s) {
    if (s_exitsnap_armed < 0) s_exitsnap_armed = getenv("SR_EXITSNAP") ? 1 : 0;
    if (!s_exitsnap_armed) return;
    if (!sched_current_is_worker() && !sched_current_is_launcher()) return;
    s_last_worker_exit.pc = s->pc;
    s_last_worker_exit.ra = s->r[31];
    s_last_worker_exit.v0 = s->r[2];
    s_last_worker_exit.k0 = s->r[26];
    s_last_worker_exit.k0p4 = s->r[26] ? MEM_R32(s->r[26] + 4) : 0;
    s_last_worker_exit.a0 = s->r[4];
    s_last_worker_exit.a1 = s->r[5];
    s_last_worker_exit.a2 = s->r[6];
    s_last_worker_exit.a3 = s->r[7];
    /* Tick is exposed via an extern since s_tick is static in sched.c. */
    s_last_worker_exit.tick = 0;
    s_last_worker_exit_valid = 1;
    s_last_worker_exit_count++;
    if (s_last_worker_exit_count <= 16) {
        fprintf(stderr, "EXITSNAP uid=0x%x pc=0x%08x ra=0x%08x v0=0x%08x k0=0x%08x k0+4=0x%08x a0..a3=%08x %08x %08x %08x\n",
                sched_current_uid(), s_last_worker_exit.pc, s_last_worker_exit.ra, s_last_worker_exit.v0,
                s_last_worker_exit.k0, s_last_worker_exit.k0p4,
                s_last_worker_exit.a0, s_last_worker_exit.a1, s_last_worker_exit.a2, s_last_worker_exit.a3);
        fflush(stderr);
    }
}
void sr_exitsnap_dump_latest(const char *tag) {
    if (!s_exitsnap_armed || !s_last_worker_exit_valid) return;
    fprintf(stderr, "EXITSNAP[%s]: pc=0x%08x ra=0x%08x v0=0x%08x k0=0x%08x k0+4=0x%08x\n",
            tag, s_last_worker_exit.pc, s_last_worker_exit.ra, s_last_worker_exit.v0,
            s_last_worker_exit.k0, s_last_worker_exit.k0p4);
    fflush(stderr);
}

/* Glue for the libc "should be called from main thread" path: when that string fires the
 * guest's libc reentrancy guard has already decided to shut down. The next syscall
 * EXECUTED by the same thread is normally sceKernelExitThread (it traps itself by
 * calling sceKernelExitThread with a poisoned stack), but if we let it run we drop
 * into the scheduler with NO runnable threads and just sit there burning vblanks.
 * This flag tells h_ExitThread to honour the guest's death wish and _exit(1) the host
 * cleanly instead. */
int sr_libc_death_wish = 0;
extern uint32_t sr_callback_table_register(uint32_t name_addr, uint32_t entry,
                                           uint32_t arg, uint32_t *error_out);

static uint32_t h_CreateCallback(CpuState *s) {
    uint32_t error = 0;
    uint32_t uid = sr_callback_table_register(A0, A1, A2, &error);
    if (getenv("SR_CBLOG")) {
        fprintf(stderr,
                "CBLOG: CreateCallback name=0x%08x entry=0x%08x common=0x%08x -> 0x%08x\n",
                A0, A1, A2, uid ? uid : error);
    }
    return uid ? uid : error;
}
static uint32_t h_SuspendDispatchThread(CpuState *s) {
    (void)s;
    return sched_suspend_dispatch();
}
static uint32_t h_ResumeDispatchThread(CpuState *s) {
    return sched_resume_dispatch(A0);
}
size_t s_callbacks_cap;

/* Drop the deleted (unused) slots from the table, keeping the live callbacks in creation order.
 * It may run while a callback is on the stack, and a thread may end inside a callback, so no
 * dispatch pass holds a slot index across one (#5797). */
static void sr_callback_table_compact(void) {
    size_t kept = 0;
    for (size_t i = 0; i < s_callbacks_len; i++) {
        if (!s_callbacks[i].used) continue;
        if (kept != i) s_callbacks[kept] = s_callbacks[i];
        kept++;
    }
    if (kept < s_callbacks_len)
        memset(&s_callbacks[kept], 0, (s_callbacks_len - kept) * sizeof(*s_callbacks));
    s_callbacks_len = kept;
}

static int sr_callback_reserve_one(void) {
    if (s_callbacks_len < s_callbacks_cap) return 1;
    /* The table is full: reuse the slots deleted callbacks left before growing, so it holds the
     * live callbacks and not every callback ever created (audit 2026-11-17, F-319bda61). */
    sr_callback_table_compact();
    if (s_callbacks_len < s_callbacks_cap) return 1;
    size_t next = s_callbacks_cap ? s_callbacks_cap * 2u : 64u;
    if (next < s_callbacks_cap || next > ((size_t)-1) / sizeof(*s_callbacks)) return 0;
    CallbackEntry *grown = (CallbackEntry *)realloc(s_callbacks, next * sizeof(*grown));
    if (!grown) return 0;
    memset(grown + s_callbacks_cap, 0, (next - s_callbacks_cap) * sizeof(*grown));
    s_callbacks = grown;
    s_callbacks_cap = next;
    return 1;
}

void hle_callback_state_walk(SrStateIo *io) {
    uint64_t count = s_callbacks_len;
    SR_STATE_FIELD(io, count);
    if (!io->failed && io->loading) {
        if (count > (io->in_len - io->in_pos) / sizeof(*s_callbacks)) {
            sr_state_fail(io, "%llu callbacks do not fit the segment", (unsigned long long)count);
            return;
        }
        s_callbacks_len = 0;
        while (s_callbacks_len < count) {
            if (!sr_callback_reserve_one()) { sr_state_fail(io, "out of memory"); return; }
            s_callbacks[s_callbacks_len++].used = 1;   /* so that a full table grows and is not packed */
        }
    }
    for (size_t i = 0; i < count && !io->failed; i++) {
        SR_STATE_FIELD(io, s_callbacks[i]);
        if (!io->failed && memchr(s_callbacks[i].name, 0, sizeof s_callbacks[i].name) == NULL)
            sr_state_fail(io, "a callback's name does not end");
    }
    SR_STATE_FIELD(io, s_exit_cb_uid);
}

uint32_t sr_callback_table_register(uint32_t name_addr, uint32_t entry,
                                    uint32_t arg, uint32_t *error_out) {
    if (error_out) *error_out = 0x80020190u;
    if (!name_addr || !sr_inrange(name_addr)) {
        if (error_out) *error_out = 0x80020001u;
        return 0;
    }
    if (entry && !sr_inrange(entry)) {
        if (error_out) *error_out = 0x800200D3u;
        return 0;
    }
    if (!sr_callback_reserve_one()) return 0;

    CallbackEntry *cb = &s_callbacks[s_callbacks_len++];
    memset(cb, 0, sizeof(*cb));
    cb->uid = sr_alloc_uid();
    cb->entry = entry;
    cb->arg = arg;
    cb->owner_thread_uid = sched_current_uid();
    cb->used = 1;
    for (size_t i = 0; i < sizeof(cb->name) - 1u; i++) {
        uint32_t addr = name_addr + (uint32_t)i;
        if (!sr_inrange(addr)) break;
        cb->name[i] = (char)MEM_R8(addr);
        if (cb->name[i] == '\0') break;
    }
    cb->name[sizeof(cb->name) - 1u] = '\0';
    if (error_out) *error_out = 0;
    return cb->uid;
}

static int sr_thread_dispatch_callbacks_once(uint32_t thread_uid) {
    CpuState *cpu = sr_cpu_for_callbacks();
    if (!cpu) return 0;

    /* This non-blocking caller gets one pass, in creation order, over the callbacks that exist
     * before guest code runs. A body may create and delete callbacks, which moves the table and
     * its slots, so the pass keeps its place by UID: UIDs rise with creation. Re-notifications
     * of visited callbacks and new callbacks wait for the next pump. */
    uint32_t last_uid = 0u;
    for (size_t i = 0; i < s_callbacks_len; i++)
        if (s_callbacks[i].used) last_uid = s_callbacks[i].uid;
    int total_dispatched = 0;
    for (uint32_t visited_uid = 0u;;) {
        uint32_t selected_uid = 0u;
        for (size_t i = 0; i < s_callbacks_len && selected_uid == 0u; i++) {
            const CallbackEntry *cb = &s_callbacks[i];
            if (cb->used && cb->owner_thread_uid == thread_uid && cb->pending &&
                cb->uid > visited_uid && cb->uid <= last_uid)
                selected_uid = cb->uid;
        }
        if (selected_uid == 0u) break;
        visited_uid = selected_uid;
        total_dispatched += sr_thread_dispatch_callback_uid(thread_uid, cpu, selected_uid);
    }
    return total_dispatched;
}
/* h_NotifyCallback: 0xc11ba8c4 — synchronously dispatch a registered callback entry from
 * the calling thread context. The PSP firmware exposes this so the game can manually pump
 * a callback instead of waiting for the vblank IRQ. We honour the uid; the dispatched entry
 * receives the ABI packed by sr_callback_pack_args ($a0 = count, $a1 = notify arg,
 * $a2 = registered common arg). */
static uint32_t h_NotifyCallback(CpuState *s) {
    return sr_callback_notify(A0, A1);
}

/* sceKernelCheckCallback: run any callbacks pending on the calling thread and
 * report whether at least one ran. The kernel's public return is Boolean (1 if a
 * callback was serviced, 0 if none were pending) -- guest code polls it in a loop
 * (e.g. waiting for the HOME-button exit callback) and only branches on
 * zero/nonzero. The internal pump (sr_thread_dispatch_callbacks) still returns a
 * count, which is collapsed to 0/1 here.
 * pspautotests tests/threads/callbacks/nested, as read in issue #5681: from inside one of the thread's own callbacks the
 * call returns ILLEGAL_CONTEXT and runs nothing. */
static uint32_t h_CheckCallback(CpuState *s) {
    (void)s;
    if (sched_current_in_callback()) return SCE_KERNEL_ERROR_ILLEGAL_CONTEXT;
    if (!sr_thread_has_pending_callbacks(sched_current_uid())) return 0;
    return sr_thread_dispatch_callbacks() > 0 ? 1u : 0u;
}

static uint32_t h_CancelCallback(CpuState *s) {
    int idx = sr_callback_find_in_table(A0);
    if (idx < 0) return 0x800201A1u;
    s_callbacks[idx].pending = 0;
    s_callbacks[idx].notify_count = 0;
    s_callbacks[idx].notify_arg = 0;
    return 0;
}

static uint32_t h_GetCallbackCount(CpuState *s) {
    int idx = sr_callback_find_in_table(A0);
    if (idx < 0) return 0x800201A1u;
    return s_callbacks[idx].notify_count;
}

static uint32_t h_ReferCallbackStatus(CpuState *s) {
    uint32_t uid = A0;
    uint32_t infop = A1;
    int idx = sr_callback_find_in_table(uid);
    if (idx < 0) return 0x800201A1u;
    /* The size word is read and the 56-byte record written only once each span is guest
     * memory, as for ReferThreadStatus: an unmapped or partly mapped info pointer answers
     * ILLEGAL_ADDR instead of a partial record and success. */
    if (infop && !sr_guest_span_readable(infop, 4u)) return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    if (infop && MEM_R32(infop) != 0) {
        if (!sr_guest_span_writable(infop, 56u)) return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
        CallbackEntry *cb = &s_callbacks[idx];
        for (uint32_t i = 0; i < 56u; i++) MEM_W8(infop + i, 0);
        MEM_W32(infop + 0, 56u);
        for (uint32_t i = 0; i < 32u; i++)
            MEM_W8(infop + 4u + i, (uint8_t)cb->name[i]);
        MEM_W32(infop + 36, cb->owner_thread_uid);
        MEM_W32(infop + 40, cb->entry);
        MEM_W32(infop + 44, cb->arg);
        MEM_W32(infop + 48, cb->notify_count);
        MEM_W32(infop + 52, cb->notify_arg);
    }
    return 0;
}
/* h_CreateNotifyCallback: 0x9f9b46b9 — same as sceKernelCreateCallback but the callback uid
 * is registered for NOTIFY semantics: the game calls sceKernelNotifyCallback (0xc11ba8c4) on
 * it, OR the kernel auto-fires it when triggered programmatically. The PSMF modules and the
 * PSP-LDD-aware HL code paths use this variant to install their ring-fill and stream-event
 * callbacks (sceMpeg uses the "Notify" path for its NEAR/full callbacks; the IdStorage +
 * audio thread models assume one uid per NamedCallback binding). We register against the
 * same s_callbacks[] table as h_CreateCallback, so h_NotifyCallback and the callback-aware
 * wait paths (sr_thread_dispatch_callbacks) surface it the same way; the raw vblank IRQ does
 * NOT dispatch callbacks (sr_vblank_dispatch_registered() is a deliberate no-op — see its
 * comment above). */
static uint32_t h_CreateNotifyCallback(CpuState *s) {
    uint32_t error = 0;
    uint32_t uid = sr_callback_table_register(A0, A1, A2, &error);
    if (getenv("SR_CBLOG")) {
        fprintf(stderr,
                "CBLOG: CreateNotifyCallback name=0x%08x entry=0x%08x common=0x%08x -> 0x%08x\n",
                A0, A1, A2, uid ? uid : error);
    }
    return uid ? uid : error;
}
/* h_DeleteCallback: 0xedba5844 — release a callback uid from the s_callbacks[] table.
 * h_CreateCallback returns these uids (they're real s_callbacks[] slots, not module uid
 * pool). Returning success without freeing would leave a stale entry that fires every
 * vblank against deleted code. */
static uint32_t h_DeleteCallback(CpuState *s) {
    return sr_callback_table_unregister(A0) ? 0u : 0x800201A1u;
}
/* h_DeleteNotifyCallback: 0x0ed48fe2 — release a Notify-flavored callback uid
 * (allocated by h_CreateNotifyCallback). Same backing table; identical semantics. */
static uint32_t h_DeleteNotifyCallback(CpuState *s) {
    return sr_callback_table_unregister(A0) ? 0u : 0x800201A1u;
}

/* ---- CancelSema / CancelEventFlag / ReleaseWaitThread (PSP-B2-01 / PSP-B3-01).
 * These wake blocked waiters with an explicit
 * result instead of a satisfaction, which is why h_WaitSema / h_WaitEventFlag
 * consult sched_take_wake_result() right after each sched_block_on(). ---- */


static int s_release_delay_noted;
static int s_release_not_wait_noted;
static uint32_t h_ReleaseWaitThread(CpuState *s) {
    /* a0=thid. Measured on a PSP-3000, firmware 6.61 (PSP-B3-01,
     * docs/HARDWARE_ORACLE.md): a waiter is released with WAIT_RELEASE;
     * the running caller (by uid or 0) answers ILLEGAL_THID
     * and a deleted thread answers UNKNOWN_THID.
     * A thread in sceKernelDelayThread[CB] or DelaySysClockThread[CB] is released the same way:
     * its delay ends and the call returns WAIT_RELEASE. PPSSPP-derived, not PSP-measured:
     * hrydgard/ppsspp 3bc60270eae3069f13dfbfdb7292a7e1375de6f6, Core/HLE/sceKernelThread.cpp,
     * sceKernelReleaseWaitThread (a WAITTYPE_DELAY wait resumes with
     * SCE_KERNEL_ERROR_RELEASE_WAIT); logged once per run.
     * A live thread that is not waiting answers NOT_WAIT (0x800201A6) and is left as it was:
     * - dormant (never started, or exited): PSPAutotests e614d1e058b931a2a728923e71456ddf37449516
     *   tests/threads/threads/release.expected ("Not waiting", "Not started"), recorded on a PSP;
     * - ready (suspended or not), or in a delay the runtime takes inside another call:
     *   PPSSPP-derived, not PSP-measured: the same PPSSPP revision answers NOT_WAIT for a thread
     *   that is not waiting and for its own HLE-internal delays; logged once per run.
     * Any other live state (the thread an interrupt handler interrupted) stops the run by name
     * rather than answering UNKNOWN_THID for a thread that exists. */
    uint32_t uid = A0;
    uint32_t self = sched_current_uid();
    if (uid == 0u || uid == self) return 0x80020197u;
    SrThreadRunStatus released;
    const int known = sched_thread_run_status(uid, &released) == 0;
    if (!sched_wake_one_object_waiter_with_result(uid, SCE_KERNEL_ERROR_WAIT_RELEASE)) {
        if (sched_release_thread_delay(uid, SCE_KERNEL_ERROR_WAIT_RELEASE)) {
            if (!s_release_delay_noted) {
                s_release_delay_noted = 1;
                fprintf(stderr, "HLE: PPSSPP-derived, not PSP-measured: sceKernelReleaseWaitThread "
                                "(NID 0x2c34e053) ends a sceKernelDelayThread wait with "
                                "WAIT_RELEASE (0x800201aa)\n");
            }
            return sched_preempt_answer(0u);
        }
        SrThreadInfo info;
        if (sched_thread_info(uid, &info) != 0) return SCE_KERNEL_ERROR_UNKNOWN_THID;
        /* ReferThreadStatus bits: READY 2, WAITING 4, SUSPEND 8, DORMANT 16; wait type DELAY 2.
         * A guest delay was released above, so a delay left here is the runtime's own. */
        const uint32_t base = info.status & ~0x08u;
        if (info.status == 0x10u) return SCE_KERNEL_ERROR_NOT_WAIT;
        if (base == 0x02u || (base == 0x04u && info.waitType == 2u)) {
            if (!s_release_not_wait_noted) {
                s_release_not_wait_noted = 1;
                fprintf(stderr, "HLE: PPSSPP-derived, not PSP-measured: sceKernelReleaseWaitThread "
                                "(NID 0x2c34e053) of a ready thread, or of one in a runtime-internal "
                                "delay, answers NOT_WAIT (0x800201a6)\n");
            }
            return SCE_KERNEL_ERROR_NOT_WAIT;
        }
        return hle_unmodelled_stop("ThreadManForUser_2C34E053",
                                   "of live thread 0x%x that is not waiting (status 0x%x) "
                                   "is not measured", uid, info.status);
    }
    if (known) sr_hle_object_waiter_left(released.waitId);   /* a thread queued behind it may fit */
    return sched_preempt_answer(0u);
}

/* ---- sceKernelGetThreadmanIdList(type, readbuf, readbufsize, idcount) ----
 *
 * Signature and list classes: the public PSPSDK (pspthreadman.h, SceKernelIdListType);
 * readbufsize counts SceUIDs. The call writes min(readbufsize, total) uids of the class to
 * readbuf, stores the total in *idcount when idcount is not NULL, and returns the number
 * written (issue #1288). Every argument check runs before any guest write.
 *
 * UNMEASURED on a PSP: the list order (table order here), whether the return of a short
 * buffer is the number written or the total (the PSPSDK leaves it open), and the error
 * codes, which are the PSPSDK pspkerror.h names for each case: ILLEGAL_TYPE for a type
 * outside SceKernelIdListType, ILLEGAL_SIZE for a negative readbufsize, ILLEGAL_ADDR for
 * an unwritable readbuf span or idcount.
 *
 * PSP-measured 2026-11-17 (PSP-3000, PSP-SAFE-SCALAR-001; docs/HARDWARE_ORACLE.md), with a
 * 16-slot buffer, a count pointer and no object of the class created by the caller: the thread
 * event handler class (tmid-9-list) and the alarm class (tmid-10-list) each return 0, store a
 * count of 0 and write no slot. Thread event handlers are a class this runtime does not track:
 * it has no call that registers one (sceKernelRegisterThreadEventHandler is an unknown NID and
 * stops the run by name), so no guest can hold one and the measured precondition always holds.
 * Type 9 answers that one call shape only: with any other buffer size, or a NULL or unmapped
 * buffer or count pointer, it is not measured and stops the run by name. */
#define THREADMAN_ERROR_ILLEGAL_TYPE 0x800201bbu   /* SCE_KERNEL_ERROR_ILLEGAL_TYPE */

typedef struct {
    uint32_t readbuf;
    uint32_t cap;      /* uids readbuf holds */
    uint32_t total;    /* uids of the class */
} ThreadmanIdSink;

static void threadman_id_sink(uint32_t uid, void *ctx) {
    ThreadmanIdSink *sink = (ThreadmanIdSink *)ctx;
    if (sink->total < sink->cap) MEM_W32(sink->readbuf + 4u * sink->total, uid);
    sink->total++;
}

/* The classes the HLE object tables own. Returns 1 when `tmid` is one of them. */
static int hle_visit_threadman_ids(int tmid, SrUidVisitor visit, void *ctx) {
    switch (tmid) {
        case SR_TMID_SEMAPHORE:
        case SR_TMID_EVENT_FLAG: {
            const int kind = tmid == SR_TMID_SEMAPHORE ? SYNC_KIND_SEMA : SYNC_KIND_EVENT_FLAG;
            for (size_t i = 0, n = hle_sync_slot_count(); i < n; i++) {
                const Sync *slot = hle_sync_slot(i);
                if (slot->used && slot->kind == kind) visit(slot->uid, ctx);
            }
            return 1;
        }
        case SR_TMID_MBOX:
            for (size_t i = 0, n = mbx_slot_count(); i < n; i++)
                if (mbx_slot(i)->used) visit(mbx_slot(i)->uid, ctx);
            return 1;
        case SR_TMID_VPL:   /* vpl_lookup: the UID stored in the slot */
            for (size_t i = 0, n = vpl_slot_count(); i < n; i++)
                if (vpl_slot(i)->used) visit(vpl_slot(i)->uid, ctx);
            return 1;
        case SR_TMID_FPL:   /* fpl_lookup: the UID stored in the slot */
            for (size_t i = 0, n = fpl_slot_count(); i < n; i++)
                if (fpl_slot(i)->used) visit(fpl_slot(i)->uid, ctx);
            return 1;
        case 12:   /* PSPSDK SCE_KERNEL_TMID_Mutex: s_mutexes holds the live ones */
            for (size_t i = 0; i < s_mutex_len; i++)
                if (s_mutexes[i]) visit(s_mutexes[i]->uid, ctx);
            return 1;
        case 13:   /* PSPSDK SCE_KERNEL_TMID_LwMutex: a Sync of kind LWMUTEX */
            for (size_t i = 0, n = hle_sync_slot_count(); i < n; i++) {
                const Sync *slot = hle_sync_slot(i);
                if (slot->used && slot->kind == SYNC_KIND_LWMUTEX) visit(slot->uid, ctx);
            }
            return 1;
        case 14:   /* PSPSDK SCE_KERNEL_TMID_Tlspl */
            for (int i = 0; i < TLSPL_MAX; i++)
                if (s_tlspls[i].used) visit(s_tlspls[i].uid, ctx);
            return 1;
        case SR_TMID_MPIPE:
            for (int i = 0; i < MSG_PIPE_MAX; i++)
                if (s_msg_pipes[i].used) visit(s_msg_pipes[i].uid, ctx);
            return 1;
        case SR_TMID_CALLBACK:
            for (size_t i = 0; i < s_callbacks_len; i++)
                if (s_callbacks[i].used) visit(s_callbacks[i].uid, ctx);
            return 1;
        case SR_TMID_VTIMER:
            for (int i = 0; i < VTIMER_MAX; i++)
                if (s_vtimers[i].used) visit(s_vtimers[i].uid, ctx);
            return 1;
        case SR_TMID_THREAD_EVENT_HANDLER:   /* none can be registered here: the measured empty list */
            return 1;
        default:
            return 0;
    }
}

static int threadman_id_type_listed(int tmid) {
    /* pspautotests tests/threads/threads/threadmanidlist.expected: types 1..14 (through Mutex 12,
     * LwMutex 13 and Tlspl 14) and the four thread-state types are accepted; 15 and above are
     * ILLEGAL_TYPE. */
    return (tmid >= SR_TMID_THREAD && tmid <= 14) ||
           (tmid >= SR_TMID_SLEEP_THREAD && tmid <= SR_TMID_DORMANT_THREAD);
}

static uint32_t h_GetThreadmanIdList(CpuState *s) {
    const int tmid = (int)(int32_t)A0;
    const uint32_t readbuf = A1;
    const int32_t readbufsize = (int32_t)A2;
    const uint32_t idcount = A3;
    if (!threadman_id_type_listed(tmid)) return THREADMAN_ERROR_ILLEGAL_TYPE;
    if (tmid == SR_TMID_THREAD_EVENT_HANDLER &&
        (readbufsize != 16 || !readbuf || !sr_guest_span_writable(readbuf, 64u) || !idcount ||
         !sr_guest_span_writable(idcount, 4u))) {
        return hle_unmodelled_stop("sceKernelGetThreadmanIdList",
                                   "type %d (ThreadEventHandler) is measured only with a 16-slot buffer "
                                   "and a count pointer (size %d, buffer 0x%08x, count 0x%08x)",
                                   tmid, (int)readbufsize, readbuf, idcount);
    }
    /* pspautotests tests/threads/threads/threadmanidlist.expected "Size ffffffff/fffffffe":
     * res=800200d3 (ILLEGAL_ADDR) with the count word unwritten. */
    if (readbufsize < 0) return HLE_KERNEL_ERROR_ILLEGAL_ADDR;
    if (readbufsize > 0) {
        const uint64_t bytes = (uint64_t)(uint32_t)readbufsize * 4u;
        if (!readbuf || bytes > UINT32_MAX || !sr_guest_span_writable(readbuf, (uint32_t)bytes))
            return HLE_KERNEL_ERROR_ILLEGAL_ADDR;
    }
    if (idcount && !sr_guest_span_writable(idcount, 4u)) return HLE_KERNEL_ERROR_ILLEGAL_ADDR;

    ThreadmanIdSink sink = { readbuf, (uint32_t)readbufsize, 0u };
    if (!sched_visit_threadman_ids(tmid, threadman_id_sink, &sink) &&
        !hle_visit_threadman_ids(tmid, threadman_id_sink, &sink)) {
        /* A listed PSPSDK class with no owner here: fail closed by name. */
        return hle_unmodelled_stop("sceKernelGetThreadmanIdList",
                                   "type %d has no object table in this runtime", tmid);
    }
    if (idcount) MEM_W32(idcount, sink.total);
    return sink.total < sink.cap ? sink.total : sink.cap;
}

/* sceKernelGetThreadmanIdType(uid): the PSPSDK (pspthreadman.h) documents the result as the object's
 * SceKernelIdListType, or a negative error. PSPAutotests tests/threads/threads/threadmanidtype.expected
 * (rev 49ed32cd, recorded on a PSP): a thread in any state is 1, and a deleted thread, 0, 1, -1, a
 * partition block and a module are 0x800200d2. The other classes answer the header's numbers, which
 * the recording does not print. */
typedef struct { uint32_t uid; int found; } ThreadmanIdSearch;

static void threadman_id_match(uint32_t uid, void *ctx) {
    ThreadmanIdSearch *search = (ThreadmanIdSearch *)ctx;
    if (uid == search->uid) search->found = 1;
}

static uint32_t h_GetThreadmanIdType(CpuState *s) {
    ThreadmanIdSearch search = { A0, 0 };
    if (search.uid == 0u) return 0x800200d2u;
    for (int tmid = SR_TMID_THREAD; tmid <= 14; tmid++) {
        if (!sched_visit_threadman_ids(tmid, threadman_id_match, &search))
            (void)hle_visit_threadman_ids(tmid, threadman_id_match, &search);
        if (search.found) return (uint32_t)tmid;
    }
    return 0x800200d2u;
}

void hle_register_thread_exit_handlers(void) {
    sr_hle_register(0xaa73c935, "sceKernelExitThread", h_ExitThread);
    sr_hle_register(0x809ce29b, "sceKernelExitDeleteThread", h_ExitDeleteThread);
    sr_hle_register(0x278c0df5, "sceKernelWaitThreadEnd", h_WaitThreadEnd);
    sr_hle_register(0x840e8133, "sceKernelWaitThreadEndCB", h_WaitThreadEndCB);
    sr_hle_register(0x17c1684e, "sceKernelReferThreadStatus", h_ReferThreadStatus);
}

/* sceKernelReferThreadProfiler / sceKernelReferGlobalProfiler return a pointer to the
 * profiler registers, or NULL when no profiler data is available. This runtime models no
 * profiler, so the honest answer is always NULL, which is what firmware with profiling off
 * reports. The handler writes nothing; a controlled refusal would instead return a non-NULL
 * error value in $v0 that the title dereferences as a pointer. NULL-ness on retail firmware
 * is not hardware-measured. */
static uint32_t h_ReferProfilerNull(CpuState *s) {
    (void)s;
    return 0u;
}

/* Imports that were absent from the registry and stopped titles on an unknown NID. Each
 * is either a real handler over state the runtime already models (the sysclock conversion
 * pair and sceCtrlGetSamplingMode, the latter registered with the ctrl sampling helper), or a
 * named controlled refusal. A refusal is never fake success: no virtual timer, hold-mode,
 * UMD popup, battery icon, sceNet, sceHttp, or audiocodec state exists to back these calls. ThreadMan and sceDisplay refusals use SCE_KERNEL_ERROR_NOTIMP, the code the
 * kernel refusals above already use; the non-kernel sceImpose, sceNet, sceHttp and
 * sceAudiocodec libraries use SCE_KERNEL_ERROR_ERRNO_FUNCTION_NOT_SUPPORTED, the code the
 * sceReg and sceUmd refusals use. The two NIDs with no confirmed public name stay unregistered. */
/* sceKernelReferSystemStatus(SceKernelSystemStatus *status). PSP-3000, firmware 6.61 (PR #1003 head
 * 3072bd7d, docs/HARDWARE_ORACLE.md 2026-10-15 entry): the call returns 0 and writes min(size, 0x1c)
 * bytes, where size is the caller's first word. The size word reads back 0x1c for non-zero sizes 0x08,
 * 0x1c and 0x20; size 0 writes nothing. Status word 1 read 0 in all three records but is not cited.
 * The idle-clock, comes-out-of-idle and thread-switch counters are written as zero; hardware reports
 * non-zero, time-dependent values (not cited). That zero fill is a known divergence from hardware. The
 * VFPU-switch counter is also written as zero and is not cited. A NULL pointer hangs on the
 * PSP-3000 (PSP-HLE-NULL-OUT-001); ILLEGAL_ADDR is a runtime safety choice, not a measured result.
 * Other unwritable non-NULL pointers remain unmeasured. */
static uint32_t h_ReferSystemStatus(CpuState *s) {
    uint32_t out = A0;
    /* Runtime safety choice: PSP-3000 hangs on ReferSystemStatus(NULL) (PSP-HLE-NULL-OUT-001), so no game relies on this value. */
    if (!out || !sr_guest_span_writable(out, 4u)) return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    uint32_t size = MEM_R32(out);
    uint32_t n = size < 0x1cu ? size : 0x1cu;
    if (n > 4u && !sr_guest_span_writable(out, n)) return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    uint8_t image[0x1c];
    memset(image, 0, sizeof image);
    image[0] = 0x1cu; /* size field, little-endian */
    for (uint32_t i = 0; i < n; i++) MEM_W8(out + i, image[i]);
    return 0;
}

/* Registration runs of the shared helpers in hle.c (#307). Each holds one run of this file's
 * registrations, in their order, and is called from the helper where the run stood. */

/* From hle_register_cancel_release_handlers(). */
void hle_register_cancel_release_kernel_thread(void) {
    sr_hle_register(0x2c34e053, "sceKernelReleaseWaitThread", h_ReleaseWaitThread);
}

/* From hle_register_kernel_import_sweep_handlers(). */
void hle_register_kernel_import_sweep_kernel_thread_1(void) {
    sr_hle_register(0xea748e31, "sceKernelChangeCurrentThreadAttr", h_ChangeCurrentThreadAttr);
    sr_hle_register(0x912354a7, "sceKernelRotateThreadReadyQueue", h_RotateThreadReadyQueue);
    sr_hle_register(0x75156e8f, "sceKernelResumeThread", h_ResumeThread);
    sr_hle_register(0x9944f31f, "sceKernelSuspendThread", h_SuspendThread);
    sr_hle_register(0x71bc9871, "sceKernelChangeThreadPriority", h_ChangeThreadPriority);
}

/* From hle_register_kernel_import_sweep_handlers(). */
void hle_register_kernel_import_sweep_kernel_thread_2(void) {
    sr_hle_register(0x94416130u, "sceKernelGetThreadmanIdList", h_GetThreadmanIdList);
    sr_hle_register(0x57cf62ddu, "sceKernelGetThreadmanIdType", h_GetThreadmanIdType);
    sr_hle_register(0xbc80ec7cu, "sceKernelExtendThreadStack", h_ExtendThreadStack);
    sr_hle_register(0x52089ca1, "sceKernelGetThreadStackFreeSize", h_GetThreadStackFreeSize);
}

/* From hle_register_launch_sweep_blocker_handlers(). */
void hle_register_launch_sweep_blocker_kernel_thread(void) {
    sr_hle_register(0xd13bde95, "sceKernelCheckThreadStack", h_CheckThreadStack);
}

/* From hle_register_selftest_oracle_handlers(). */
void hle_register_selftest_oracle_kernel_thread(void) {
    sr_hle_register(0x446d8de6, "sceKernelCreateThread", h_CreateThread);
    sr_hle_register(0xf475845d, "sceKernelStartThread", h_StartThread);
    sr_hle_register(0x293b45b8, "sceKernelGetThreadId", h_GetThreadIdSched);
    sr_hle_register(0x3b183e26, "sceKernelGetThreadExitStatus", h_GetThreadExitStatus);
    sr_hle_register(0x9fa03cd3, "sceKernelDeleteThread", h_DeleteThread);
    sr_hle_register(0x383f7bcc, "sceKernelTerminateDeleteThread", h_TerminateDeleteThread);
    sr_hle_register(0xd59ead2f, "sceKernelWakeupThread", h_WakeupThread);
    sr_hle_register(0x9ace131e, "sceKernelSleepThread", h_SleepThread);
    sr_hle_register(0xe81caf8f, "sceKernelCreateCallback", h_CreateCallback);
    sr_hle_register(0xedba5844, "sceKernelDeleteCallback", h_DeleteCallback);
    sr_hle_register(0xc11ba8c4, "sceKernelNotifyCallback", h_NotifyCallback);
    sr_hle_register(0x349d6d6c, "sceKernelCheckCallback", h_CheckCallback);
    sr_hle_register(0xba4051d6, "sceKernelCancelCallback", h_CancelCallback);
    sr_hle_register(0x2a3d44ff, "sceKernelGetCallbackCount", h_GetCallbackCount);
}

/* From hle_register_time_handlers(). */
void hle_register_time_kernel_thread(void) {
    sr_hle_register(0x3ad58b8c, "sceKernelSuspendDispatchThread", h_SuspendDispatchThread);
    sr_hle_register(0x27e22ec2, "sceKernelResumeDispatchThread", h_ResumeDispatchThread);
}

/* From hle_register_unregistered_import_batch(). */
void hle_register_unregistered_import_kernel_thread_1(void) {
    sr_hle_register(0x64d4540eu, "sceKernelReferThreadProfiler", h_ReferProfilerNull);
    sr_hle_register(0x8218b4ddu, "sceKernelReferGlobalProfiler", h_ReferProfilerNull);
}

/* From hle_register_unregistered_import_batch(). */
void hle_register_unregistered_import_kernel_thread_2(void) {
    sr_hle_register(0x627e6f3au, "sceKernelReferSystemStatus", h_ReferSystemStatus);
}

/* From hle_register_wait_conformance_handlers(). */
void hle_register_wait_conformance_kernel_thread(void) {
    sr_hle_register(0xceadeb47, "sceKernelDelayThread", h_DelayThread);
    sr_hle_register(0x68da9e36, "sceKernelDelayThreadCB", h_DelayThreadCB);
    sr_hle_register(0xbd123d9e, "sceKernelDelaySysClockThread", h_DelaySysClockThread);
    sr_hle_register(0x1181e963, "sceKernelDelaySysClockThreadCB", h_DelaySysClockThreadCB);
    sr_hle_register(0x616403ba, "sceKernelTerminateThread", h_TerminateThread);
    sr_hle_register(0x82826f70, "sceKernelSleepThreadCB", h_SleepThreadCB);
}

#ifndef SR_MPEG_MEDIA_SELFTEST
#ifndef SR_HLE_THREAD_SELFTEST
/* From sr_hle_init(). */
void hle_register_init_kernel_thread_1(void) {
    sr_hle_register(0x9f9b46b9, "sceKernelCreateNotifyCallback", h_CreateNotifyCallback);
    sr_hle_register(0x0ed48fe2, "sceKernelDeleteNotifyCallback", h_DeleteNotifyCallback);
    sr_hle_register(0x94aa61ee, "sceKernelGetThreadCurrentPriority", h_GetThreadPriority);
    sr_hle_register(0xfccfad26, "sceKernelCancelWakeupThread", h_CancelWakeupThread);
    sr_hle_register(0xffc36a14, "sceKernelReferThreadRunStatus", h_ReferThreadRunStatus);
}
#endif
#endif

#ifndef SR_MPEG_MEDIA_SELFTEST
#ifndef SR_HLE_THREAD_SELFTEST
/* From sr_hle_init(). */
void hle_register_init_kernel_thread_2(void) {
    sr_hle_register(0x730ed8bc, "sceKernelReferCallbackStatus", h_ReferCallbackStatus);
}
#endif
#endif

#ifdef SR_HLE_THREAD_SELFTEST
/* Test-build-only call-throughs to the production handlers this build leaves unregistered. */
uint32_t sr_hle_test_refer_thread_run_status(CpuState *s) { return h_ReferThreadRunStatus(s); }
uint32_t sr_hle_test_refer_callback_status(CpuState *s) { return h_ReferCallbackStatus(s); }
uint32_t sr_hle_test_cancel_wakeup_thread(CpuState *s) { return h_CancelWakeupThread(s); }
uint32_t sr_hle_test_get_thread_current_priority(CpuState *s) { return h_GetThreadPriority(s); }
#endif
