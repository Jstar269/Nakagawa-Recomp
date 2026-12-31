// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors
// Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
// Modified by Nakagawa Recomp contributors, 2026-08-11.
// See NOTICE.md for upstream lineage and modification provenance.
// Derived from PPSSPP (https://github.com/hrydgard/ppsspp), GPL-2.0-or-later
// Copyright (c) 2012- PPSSPP Project and contributors

/* The UMD drive: sceUmd. Extracted from hle.c on 2026-10-31 (#307). */

#include "hle_internal.h"
#include "state_direct.h" /* direct save states: the drive and its waits (#2146) */

/* Boot-path setup calls. These return success (or the value the reference run returns) so the boot
 * proceeds down the same branch. They do not yet model the subsystem behind them; the import
 * sequence vs the reference run is what validates that the returned value drives the same path. */
static uint32_t h_UmdCheckMedium(CpuState *s) { (void)s; return 1; }      /* medium present */
/* Registered entry for sceUmdRegisterUMDCallBack. When UMD becomes ready the kernel fires
 * this callback (a0=unknown, a1=drive_stat), which in this game calls sceKernelWakeupThread
 * on the launcher (0x111) to unstick it from sceKernelSleepThread. */
static uint32_t s_umd_cb_uid = 0;

/* Drive state sceUmdGetDriveStat reports. Measured on a PSP-3000, firmware 6.61, 2026-10-24,
 * with a game disc inserted: 0x32 at program entry (PSPSDK pspumd.h: PRESENT 0x02 | INITED 0x10 |
 * READY 0x20); sceUmdActivate, sceUmdWaitDriveStat for READY, sceUmdReplaceProhibit and
 * sceUmdReplacePermit each return 0; after sceUmdDeactivate the state is 0x12 (READY cleared).
 * The waits below read this state, so a wait for READY after a deactivate blocks until
 * sceUmdActivate signals the drive ready again. */
enum {
    UMD_STAT_PRESENT = 0x02u, UMD_STAT_INITED = 0x10u, UMD_STAT_READY = 0x20u,
    UMD_STAT_ACTIVE = 0x32u,       /* PRESENT | INITED | READY */
    UMD_STAT_DEACTIVATED = 0x12u   /* PRESENT | INITED */
};
static uint32_t s_umd_drive_stat = UMD_STAT_ACTIVE;

/* Every change of the drive state while guest threads can wait goes through here. A wait ends when
 * the drive holds any of its bits, so only a bit that was clear before can end a blocked one; the
 * waiters then read the state again, whichever bit it is (ready, or a disc that goes out). */
static void umd_set_drive_stat(uint32_t stat) {
    const uint32_t gained = stat & ~s_umd_drive_stat;
    s_umd_drive_stat = stat;
    if (gained) sched_wake(0x554D44u);
}
#ifdef SR_HLE_THREAD_SELFTEST
void sr_hle_test_umd_reset(void) { s_umd_drive_stat = UMD_STAT_ACTIVE; }
/* No guest call takes the disc out; the test reaches that state through the production setter. */
void sr_hle_test_umd_set_drive_stat(uint32_t stat) { umd_set_drive_stat(stat); }
#endif

static uint32_t h_UmdDriveStat(CpuState *s) { (void)s; return s_umd_drive_stat; }

/* The virtual ISO-backed drive serves one disc that never fails, so sceUmdGetErrorStat
 * reports no drive error while that disc is present, activated or not. The error stat of a
 * deactivated drive is UNMEASURED; other drive error states remain outside this
 * compatibility contract. */
static uint32_t h_UmdGetErrorStat(CpuState *s) {
    uint32_t drive_stat = h_UmdDriveStat(s);
    return (drive_stat & UMD_STAT_PRESENT) ? 0u : 0x80010086u;
}

/* sceUmdReplaceProhibit() / sceUmdReplacePermit(): whether the user may swap the disc.
 * The runtime serves one ISO and never replaces it, so either call only records the
 * permission and returns 0, changed or not. Public behaviour reference: PPSSPP
 * Core/HLE/sceUmd.cpp. Firmware error cases (for example before sceUmdActivate) are
 * UNMEASURED; a PSP oracle case is listed for the maintainer. */
static uint32_t s_umd_replace_permitted = 0u;
static uint32_t h_UmdReplaceProhibit(CpuState *s) { (void)s; s_umd_replace_permitted = 0u; return 0; }
static uint32_t h_UmdReplacePermit(CpuState *s) { (void)s; s_umd_replace_permitted = 1u; return 0; }
#ifdef SR_HLE_THREAD_SELFTEST
uint32_t sr_hle_test_umd_replace_permitted(void) { return s_umd_replace_permitted; }
#endif

/* sceKernelLoadExec: the callback table and its UIDs start again for the next program, so the
 * old program's UMD registration would name whatever callback the next one creates with that
 * UID. The next program finds no registration, the drive in its measured program-entry state
 * (0x32) and the replace permission back at its boot value. */
void sr_hle_umd_loadexec_reset(void) {
    s_umd_cb_uid = 0u;
    s_umd_drive_stat = UMD_STAT_ACTIVE;
    s_umd_replace_permitted = 0u;
}

/* sceUmdGetDiscInfo(SceUmdDiscInfo *info): info->size (u32) must be 8, then info->type
 * (u32) receives PSP_UMD_TYPE_GAME (0x10), the only medium this runtime serves.
 * A size other than 8 or an unusable pointer returns SCE_ERROR_ERRNO_EINVAL
 * (0x80010016). Public behaviour reference: PSPSDK pspumd.h (SceUmdDiscInfo,
 * PSP_UMD_TYPE_GAME) and PPSSPP Core/HLE/sceUmd.cpp. Measured on a PSP-3000, firmware 6.61,
 * 2026-10-24, with a game disc: size 8 returns 0 and type 0x10; size 0 and size 12 return
 * 0x80010016. */
static uint32_t h_UmdGetDiscInfo(CpuState *s) {
    (void)s;
    uint32_t info = A0;
    if (!info || !sr_guest_span_writable(info, 8u)) return 0x80010016u;
    if (sr_r32(info) != 8u) return 0x80010016u;
    sr_w32(info + 4u, 0x10u);
    return 0;
}


/* Signal that the UMD drive is ready. Wake only threads waiting on the UMD object and
 * notify the registered callback if one exists. */
static void sr_umd_signal_ready(void) {
    umd_set_drive_stat(UMD_STAT_ACTIVE);
    if (s_umd_cb_uid) {
        /* The callback argument follows PPSSPP's model (sceUmd.cpp __KernelUmdActivate) with a
         * disc inserted, not a measurement: a module that never set a compiled SDK version receives
         * PRESENT|READY (0x22), a newer one also INITED (0x32). A title's loader that waits
         * for exactly 0x22 needs the first form. */
        uint32_t callback_stat = UMD_STAT_PRESENT | UMD_STAT_READY;
        if (g_sdk_version != 0u) callback_stat |= UMD_STAT_INITED;
        (void)sr_callback_notify(s_umd_cb_uid, callback_stat);
    }
}

/* The bits a wait may ask for: PSPSDK pspumd.h NOT_PRESENT 0x01, PRESENT 0x02, INITING 0x08,
 * INITED 0x10 and READY 0x20. */
#define UMD_STAT_WAITABLE 0x3Bu

/* Validation shared by the three waits, pspautotests tests/umd/api/api.expected "Wait stat
 * validation" and "Dispatch disabled": a stat with none of the waitable bits (0, 4, 0x40, 0x80,
 * 0xffffffc4) answers 0x80010016, checked first; other bits beside a waitable one are ignored
 * (0xFF returns 0 in tests/umd/wait/wait.expected and tests/umd/callbacks/umd.expected). With
 * dispatch (or interrupts) disabled the answer is 0x800201a7 whether or not the wait is
 * satisfied, and in an interrupt handler 0x80020064 (waits.expected L414, L416, L418): the
 * callers ask that next (hle_wait_refused). Returns 0 to go on. */
static uint32_t umd_wait_precheck(uint32_t want) {
    return (want & UMD_STAT_WAITABLE) == 0u ? 0x80010016u : 0u;
}

/* PSP rounds small UMD wait timeouts upward (api.expected "Timeouts": 5, 20, 100, 200 -> ~250 us). */
static uint32_t umd_round_timeout(uint32_t timeout) {
    if (timeout <= 4u) return 15u;
    if (timeout <= 215u) return 250u;
    return timeout;
}

/* A wait is satisfied when the drive holds ANY of the bits it asks for: with the drive
 * deactivated (0x12), a wait for 0xFF returns 0 (wait.expected, umd.expected). */
static int umd_wait_satisfied(uint32_t want) { return (s_umd_drive_stat & want) != 0u; }

/* Shared body for sceUmdWaitDriveStat / ...WithTimer. A satisfied request returns at once;
 * otherwise the caller waits on the UMD object. Each wake reads the drive state again, and one
 * that does not satisfy the request blocks again for the time left. The timeout passing reports
 * SCE_KERNEL_ERROR_WAIT_TIMEOUT. A wait that something ended with a result
 * (sceUmdCancelWaitDriveStat, sceKernelReleaseWaitThread) returns that result whatever the drive
 * state. */
/* `restored`: a direct save state put the thread back inside the block, which has just ended; the
 * deadline is then kept with the thread. */
static uint32_t umd_wait(uint32_t want, uint32_t timeout, uint64_t deadline, int restored) {
    uint32_t wait_us = timeout;
    for (;;) {
        int timed_out = 0;
        if (restored) {
            uint64_t words[SR_PARK_WORDS];
            timed_out = sched_finish_parked_block(timeout != 0u, words);
            deadline = words[0];
            restored = 0;
        } else {
            sched_park_next_block(SR_PARK_UMD, deadline, 0u);
            if (timeout == 0u) sched_block_on(0x554D44u);
            else timed_out = sched_block_on_timeout(0x554D44u, wait_us);
        }
        uint32_t result = 0u;
        if (sched_take_wake_result(&result)) return result;
        if (umd_wait_satisfied(want)) return 0u;
        const uint64_t now = sched_vtime_us();
        if (timed_out || (timeout && now >= deadline)) return 0x800201A8u;
        if (timeout) wait_us = (uint32_t)(deadline - now);
    }
}

static uint32_t umd_wait_drive_stat(uint32_t want, uint32_t timeout_us) {
    uint32_t refused = umd_wait_precheck(want);
    if (refused || (refused = hle_wait_refused()) != 0u) return refused;
    if (umd_wait_satisfied(want)) return 0;
    /* api.expected "Zero timeout": timeout 0 waits until cancelled. Without a current thread
     * nothing can wait, so that case keeps the timeout answer. */
    if (sched_current_uid() == 0u) return 0x800201A8u;
    const uint32_t timeout = timeout_us ? umd_round_timeout(timeout_us) : 0u;
    return umd_wait(want, timeout, timeout ? sched_vtime_deadline_after(timeout) : 0u, 0);
}
/* A direct save state put the thread back inside the block, which has just ended. */
uint32_t hle_umd_wait_restored(CpuState *s, int with_timer) {
    const uint32_t timeout_us = with_timer ? A1 : 0u;
    return umd_wait(A0, timeout_us ? umd_round_timeout(timeout_us) : 0u, 0u, 1);
}

static uint32_t h_UmdWaitDriveStat(CpuState *s) {
    (void)s;
    return umd_wait_drive_stat(A0, 0u);   /* sceUmdWaitDriveStat has no timeout */
}

/* sceUmdWaitDriveStatWithTimer(stat, timeout_us): same as the untimed wait but the
 * caller supplies the timeout in $a1. It has its own handler because sharing
 * h_UmdWaitDriveStat would silently ignore that argument. */
static uint32_t h_UmdWaitDriveStatWithTimer(CpuState *s) {
    (void)s;
    return umd_wait_drive_stat(A0, A1);   /* 0 is an untimed wait */
}

/* A callback notify wakes the waiter with no result; once its callbacks have run, the drive
 * state is read again, as umd_wait_drive_stat does, and a wait it does not satisfy blocks again
 * for the time left (or untimed for timeout 0). */
static uint32_t umd_wait_cb(CpuState *s, uint64_t deadline, uint32_t wait_us, int restored) {
    const uint32_t self = sched_current_uid();
    const uint32_t want = A0;
    const uint32_t timeout = A1 ? umd_round_timeout(A1) : 0u;
    for (;;) {
        int timed_out = 0;
        if (restored) {
            uint64_t words[SR_PARK_WORDS];
            timed_out = sched_finish_parked_block(timeout != 0u, words);
            deadline = words[0];
            restored = 0;
        } else {
            sched_set_current_cb_wait(1);
            sched_park_next_block(SR_PARK_UMD_CB, deadline, 0u);
            if (timeout == 0u) {
                /* api.expected "Zero timeout": 0 waits until cancelled or the drive is ready. */
                if (self == 0u) timed_out = 1;
                else sched_block_on(0x554D44u);
            } else {
                timed_out = sched_block_on_timeout(0x554D44u, wait_us);
            }
        }
        sched_set_current_cb_wait(0);

        /* Taken before callbacks run: a callback that blocks would replace it. */
        uint32_t result = 0u;
        int has_result = sched_take_wake_result(&result);

        if (sr_thread_has_pending_callbacks(self))
            sr_thread_dispatch_callbacks();

        if (has_result) return result;
        if (umd_wait_satisfied(want)) return 0u;
        const uint64_t now = sched_vtime_us();
        if (timed_out || (timeout && now >= deadline)) return 0x800201A8u;
        if (timeout) wait_us = (uint32_t)(deadline - now);
    }
}
uint32_t hle_umd_wait_cb_restored(CpuState *s) { return umd_wait_cb(s, 0u, 0u, 1); }

static uint32_t h_UmdWaitDriveStatCB(CpuState *s) {
    const uint32_t want = A0;
    uint32_t refused = umd_wait_precheck(want);
    if (refused || (refused = hle_wait_refused()) != 0u) return refused;
    if (sr_thread_has_pending_callbacks(sched_current_uid()))
        sr_thread_dispatch_callbacks();

    if (umd_wait_satisfied(want)) return 0;
    if ((refused = hle_wait_refused()) != 0u) return refused;

    const uint32_t timeout = A1 ? umd_round_timeout(A1) : 0u;
    return umd_wait_cb(s, timeout ? sched_vtime_deadline_after(timeout) : 0u, timeout, 0);
}

/* sceUmdCancelWaitDriveStat(): resume every thread waiting on the drive with
 * SCE_KERNEL_ERROR_WAIT_CANCEL and return 0, as PPSSPP Core/HLE/sceUmd.cpp (c9e2afb6) does. PPSSPP
 * does not reschedule here; a stronger waiter runs at once as it does after sceKernelCancelSema,
 * and that order is UNMEASURED for this call. No waiter leaves nothing behind for a later wait. */
static uint32_t h_UmdCancelWaitDriveStat(CpuState *s) {
    (void)s;
    if (sched_count_waiters(0x554D44u)) {
        sched_wake_with_result(0x554D44u, SCE_KERNEL_ERROR_WAIT_CANCEL);
        return sched_preempt_answer(0u);
    }
    return 0;
}

/* sceUmdActivate: real PSP spins up the laser motor; do a small blocking delay before reporting
 * success so the caller sees a settle (matches "Active" transition in the real driver). After
 * the settle, fire the UMD-ready signal so any waiting thread and the registered callback fire. */
static uint32_t h_UmdActivate(CpuState *s) {
    (void)s;
    /* 30 ms virtual delay keeps the loader's stat-read interleaving realistic. */
    sched_delay_parked(30000, SR_PARK_UMD_ACTIVATE, 0u, 0u);
    sr_umd_signal_ready();
    return 0;
}
uint32_t hle_umd_activate_restored(void) {
    uint64_t word;
    uint32_t released;
    (void)sched_finish_parked_delay(&word, &released);
    sr_umd_signal_ready();
    return 0;
}

void hle_umd_state_walk(SrStateIo *io) {
    SR_STATE_FIELD(io, s_umd_cb_uid);
    SR_STATE_FIELD(io, s_umd_drive_stat);
    SR_STATE_FIELD(io, s_umd_replace_permitted);
}

/* sceUmdDeactivate(unit, drive): stop the drive. The measured state afterwards is 0x12 (see
 * s_umd_drive_stat); the return value of a deactivate is UNMEASURED and reported as 0, like
 * sceUmdActivate. The arguments are not checked, as sceUmdActivate does not check them. */
static uint32_t h_UmdDeactivate(CpuState *s) {
    (void)s;
    umd_set_drive_stat(UMD_STAT_DEACTIVATED);
    /* The callback receives the deactivated state 0x12, as PPSSPP's __KernelUmdDeactivate
     * notifies with a disc inserted (its PSP_UMD_READY is this file's INITED bit, 0x10). The
     * callback argument itself is not measured; the drive state is. */
    if (s_umd_cb_uid)
        (void)sr_callback_notify(s_umd_cb_uid, s_umd_drive_stat);
    return 0;
}

/* sceUmdRegisterUMDCallBack: register a callback that fires when UMD drive state changes.
 * Registration only records the callback; it does not signal an event or alter any
 * thread's pending wakeup count. */
static uint32_t h_UmdRegisterUMDCallBack(CpuState *s) {
    if (!sr_callback_is_valid(A0))
        return 0x80010016u;
    s_umd_cb_uid = A0;
    if (getenv("SR_CBLOG"))
        fprintf(stderr, "CBLOG: UMD callback registered uid=0x%x\n", s_umd_cb_uid);
    return 0;
}

/* sceUmdUnRegisterUMDCallBack(uid): see the cells cited in the body. */
static uint32_t h_UmdUnRegisterUMDCallBack(CpuState *s) {
    (void)s;
    /* pspautotests tests/umd/register.expected: an unmatched uid answers 0x80010016; a matching
     * uid answers the uid itself for a compiled SDK version up to 0x3000000 and 0 from 0x3000001.
     * Not modelled: that file's final "Zero" row, where uid 0 answers 0 after a register and
     * unregister cycle. */
    if (!s_umd_cb_uid || s_umd_cb_uid != A0) return 0x80010016u;
    uint32_t uid = s_umd_cb_uid;
    s_umd_cb_uid = 0u;
    return g_sdk_version > 0x3000000u ? 0u : uid;
}

void hle_register_umd_callback_handlers(void) {
    sr_hle_register(0xc6183d47u, "sceUmdActivate", h_UmdActivate);
    sr_hle_register(0xe83742bau, "sceUmdDeactivate", h_UmdDeactivate);
    sr_hle_register(0x6b4a146cu, "sceUmdGetDriveStat", h_UmdDriveStat);
    sr_hle_register(0xaee7404du, "sceUmdRegisterUMDCallBack", h_UmdRegisterUMDCallBack);
    sr_hle_register(0xbd2bde07u, "sceUmdUnRegisterUMDCallBack", h_UmdUnRegisterUMDCallBack);
    sr_hle_register(0x87533940u, "sceUmdReplaceProhibit", h_UmdReplaceProhibit);
    sr_hle_register(0xcbe9f02au, "sceUmdReplacePermit", h_UmdReplacePermit);
    sr_hle_register(0x340b7686u, "sceUmdGetDiscInfo", h_UmdGetDiscInfo);
    /* Shared with the executable harness so it dispatches the production mapping (#341). */
    sr_hle_register(0x46ebb729u, "sceUmdCheckMedium", h_UmdCheckMedium);
    /* Shared with the executable harness for the same reason (#1816). */
    sr_hle_register(0x20628e6f, "sceUmdGetErrorStat", h_UmdGetErrorStat);
}

/* Registration runs of the shared helpers in hle.c (#307). Each holds one run of this file's
 * registrations, in their order, and is called from the helper where the run stood. */

/* From hle_register_wait_conformance_handlers(). */
void hle_register_wait_conformance_umd(void) {
    sr_hle_register(0x8ef08fce, "sceUmdWaitDriveStat", h_UmdWaitDriveStat);
    sr_hle_register(0x56202973, "sceUmdWaitDriveStatWithTimer", h_UmdWaitDriveStatWithTimer);
    sr_hle_register(0x4a9e5e29, "sceUmdWaitDriveStatCB", h_UmdWaitDriveStatCB);
    sr_hle_register(0x6af9b50a, "sceUmdCancelWaitDriveStat", h_UmdCancelWaitDriveStat);
}
