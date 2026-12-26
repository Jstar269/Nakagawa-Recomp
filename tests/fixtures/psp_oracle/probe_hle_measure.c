// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors
//
// HLE measurement probes for the PSP-3000 oracle: one PRX per family, one launch
// per family (CASE=hle-kernel-status, hle-vtimer, hle-power-clock, hle-hprm,
// hle-ctrl-latch, hle-sysparam, hle-ge-edram). The only state a family changes
// is the GE eDRAM translation width, which the hle-ge-edram family restores
// before it exits. Every import is user-mode and comes from a per-family import
// block (hle_*_imports.S) or the shared threadman_user_imports.S.
//
// These single-launch cases share this file: CASE=hle-vtimer-unit
// (PSP-HLE-VTIMER-002), hle-vtimer-errors (PSP-HLE-VTIMER-003),
// hle-kernel-pool-bounds (PSP-HLE-KERNEL-STATUS-002), hle-power-float-v0
// (PSP-HLE-POWER-002), hle-null-out-pointers (PSP-HLE-NULL-OUT-001),
// hle-audio-src (PSP-HLE-AUDIO-SRC-001), hle-timer-order
// (PSP-HLE-TIMER-ORDER-001) and hle-savedata-getsize
// (PSP-HLE-SAVEDATA-GETSIZE-001), hle-savedata-nodata (PSP-HLE-SAVEDATA-NODATA-001, case 180:
// savedata modes on a missing save, a directory without PARAM.SFO and a probe-made save), plus hle-utility-none (PSP-HLE-UTILITY-NONE-001), which
// imports no InitStart call, and hle-utility-dialogs (PSP-HLE-UTILITY-DIALOG-001), which opens
// the savedata, gamedata install, netconf and game sharing dialogs in game context and never
// answers them (cases 189-191 open one of them each and wait for a person to dismiss it), and
// hle-module-nostart (PSP-HLE-MODULE-NOSTART-001, case 196: start, stop, unload and reload of
// helper modules with no start routine, cases 197-199), and
// hle-nickname-limit (PSP-HLE-NICKNAME-001, case 164), which reads the owner_name
// key's type and size and the system-parameter string's length refusals and records no value bytes,
// and hle-io-trunc (PSP-HLE-IO-TRUNC-001, case 105), which records what PSP_O_TRUNC shows on a
// probe-owned Memory Stick file.
// The cases 240 (hle-thread-time-calls, PSP-HLE-THREAD-TIME-001), 241 and 243 (hle-module-calls and
// hle-module-calls-edge, PSP-HLE-MODULE-CALLS-001 and -002) hold #6094's calls.
// Cases 97-101 have recorded PSP-3000 runs from
// 2026-10-15: the VTimer and power cases were measured; pool-bounds was captured
// only in its earlier revision, and the revised form has not run; null-out was
// captured incomplete. Cases 104 and 105 were measured on 2026-11-02 (docs/HARDWARE_ORACLE.md).
// Their pass rule is machinery only: a record is PASS when its calls completed and were
// recorded in order, and SKIP only when the object a cell needs (a timer, pool or
// block UID) was not obtained. A fixed-pool delete after a refused create is PASS
// with out0 0 and issues no delete, because the refusal is what that create measures.
// No returned value is compared with an expected PSP value, here, in the host checker
// or in the parser; hle-savedata-getsize's check that its save is absent is a precondition
// of its measurement, not a PSP semantic. hle-null-out-pointers passes NULL as a mandatory out pointer,
// which may fault in kernel mode, so it is scheduled last in a session.
//
// Record stream (tools/psp_oracle/protocol.py): NAKAGAWA_PSP_META, then one
// NAKAGAWA_PSP_STEP before each risky call, one NAKAGAWA_PSP_TEST per
// measurement, a `<case>-done` terminal record whose out0 counts the
// measurements, and a final NAKAGAWA_PSP_COMPLETE line. Every line is appended to
// the case's host0 log durably (open, append, close). A bounded wait never waits
// longer than its stated bound, and a family records SKIP rather than omitting a
// cell when its prerequisite did not hold. After the last record the probe runs the
// host0 round trip that probe.c's teardown runs (hle_host0_roundtrip). COMPLETE
// reports FAIL when that round trip fails, and the runner verifies the file it leaves.

#include <pspkernel.h>
#include <pspthreadman.h>
#include <pspiofilemgr.h>
#include <pspiofilemgr_fcntl.h>
#include <pspaudio.h>
#include <psppower.h>
#include <psphprm.h>
#include <pspctrl.h>
#include <psputility.h>
#include <pspge.h>
#include <pspdisplay.h>
#include <pspsuspend.h>
#include <pspstdio.h>
#include <pspreg.h>
#include <psprtc.h>
#include <psputils.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

PSP_MODULE_INFO("PSP_HLE_MEASURE", 0, 1, 0);
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER);
PSP_HEAP_SIZE_KB(64);

#ifndef PROBE_BUILD_COMMIT
#error PROBE_BUILD_COMMIT is required
#endif

#define HLE_CASE_KERNEL_STATUS 90
#define HLE_CASE_VTIMER 91
#define HLE_CASE_POWER_CLOCK 92
#define HLE_CASE_HPRM 93
#define HLE_CASE_HPRM_KEYS 213
#define HLE_CASE_CTRL_LATCH 94
#define HLE_CASE_SYSPARAM 95
#define HLE_CASE_GE_EDRAM 96
#define HLE_CASE_VTIMER_UNIT 97
#define HLE_CASE_VTIMER_ERRORS 98
#define HLE_CASE_KERNEL_POOL_BOUNDS 99
#define HLE_CASE_POWER_FLOAT_V0 100
#define HLE_CASE_NULL_OUT_POINTERS 101
#define HLE_CASE_AUDIO_SRC 102
#define HLE_CASE_TIMER_ORDER 103
#define HLE_CASE_SAVEDATA_GETSIZE 104
#define HLE_CASE_IO_TRUNC 105
#define HLE_CASE_SAVEDATA_NODATA 180
#define HLE_CASE_UTILITY_NONE 140
#define HLE_CASE_STD_HANDLES 156
#define HLE_CASE_AUDIO_REST 159
#define HLE_CASE_AUDIO_REST_SHORT 206
#define HLE_CASE_SELF_STOP 167
#define HLE_CASE_MODULE_NOSTART 196
#define HLE_CASE_UTILITY_DIALOGS 161
#define HLE_CASE_UTILITY_NETCONF_SHARING 166
#define HLE_CASE_UTILITY_ATTENDED_NETCONF 189
#define HLE_CASE_UTILITY_ATTENDED_SHARING 190
#define HLE_CASE_UTILITY_ATTENDED_GAMEDATA 191
#define HLE_CASE_ADHOCCTL_SWITCH 204
#define HLE_CASE_ADHOC_PDP 207
#define HLE_CASE_IO_SEEK 162
#define HLE_CASE_IO_SEEK_EDGES 186
#define HLE_CASE_IO_OPEN_CELLS 208
#define HLE_CASE_NICKNAME_LIMIT 164
#define HLE_CASE_THREAD_TIME 240
#define HLE_CASE_MODULE_CALLS 241   /* its helper module is case 242 */
#define HLE_CASE_MODULE_CALLS_EDGE 243

#if PSP_ORACLE_CASE == HLE_CASE_KERNEL_STATUS
#define HLE_CAMPAIGN_ID "hle-kernel-status"
#define HLE_TEST_ID "PSP-HLE-KERNEL-STATUS-001"
#define HLE_LOG "host0:/hle_kernel_status_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_VTIMER
#define HLE_CAMPAIGN_ID "hle-vtimer"
#define HLE_TEST_ID "PSP-HLE-VTIMER-001"
#define HLE_LOG "host0:/hle_vtimer_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_POWER_CLOCK
#define HLE_CAMPAIGN_ID "hle-power-clock"
#define HLE_TEST_ID "PSP-HLE-POWER-001"
#define HLE_LOG "host0:/hle_power_clock_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_HPRM_KEYS
#define HLE_CAMPAIGN_ID "hle-hprm-keys"
#define HLE_TEST_ID "PSP-HLE-HPRM-002"
#define HLE_LOG "host0:/hle_hprm_keys_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_HPRM
#define HLE_CAMPAIGN_ID "hle-hprm"
#define HLE_TEST_ID "PSP-HLE-HPRM-001"
#define HLE_LOG "host0:/hle_hprm_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_CTRL_LATCH
#define HLE_CAMPAIGN_ID "hle-ctrl-latch"
#define HLE_TEST_ID "PSP-HLE-CTRL-LATCH-001"
#define HLE_LOG "host0:/hle_ctrl_latch_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_SYSPARAM
#define HLE_CAMPAIGN_ID "hle-sysparam"
#define HLE_TEST_ID "PSP-HLE-SYSPARAM-001"
#define HLE_LOG "host0:/hle_sysparam_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_GE_EDRAM
#define HLE_CAMPAIGN_ID "hle-ge-edram"
#define HLE_TEST_ID "PSP-HLE-GE-EDRAM-001"
#define HLE_LOG "host0:/hle_ge_edram_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_VTIMER_UNIT
#define HLE_CAMPAIGN_ID "hle-vtimer-unit"
#define HLE_TEST_ID "PSP-HLE-VTIMER-002"
#define HLE_LOG "host0:/hle_vtimer_unit_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_VTIMER_ERRORS
#define HLE_CAMPAIGN_ID "hle-vtimer-errors"
#define HLE_TEST_ID "PSP-HLE-VTIMER-003"
#define HLE_LOG "host0:/hle_vtimer_errors_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_KERNEL_POOL_BOUNDS
#define HLE_CAMPAIGN_ID "hle-kernel-pool-bounds"
#define HLE_TEST_ID "PSP-HLE-KERNEL-STATUS-002"
#define HLE_LOG "host0:/hle_kernel_pool_bounds_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_POWER_FLOAT_V0
#define HLE_CAMPAIGN_ID "hle-power-float-v0"
#define HLE_TEST_ID "PSP-HLE-POWER-002"
#define HLE_LOG "host0:/hle_power_float_v0_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_NULL_OUT_POINTERS
#define HLE_CAMPAIGN_ID "hle-null-out-pointers"
#define HLE_TEST_ID "PSP-HLE-NULL-OUT-001"
#define HLE_LOG "host0:/hle_null_out_pointers_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_AUDIO_SRC
#define HLE_CAMPAIGN_ID "hle-audio-src"
#define HLE_TEST_ID "PSP-HLE-AUDIO-SRC-001"
#define HLE_LOG "host0:/hle_audio_src_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_TIMER_ORDER
#define HLE_CAMPAIGN_ID "hle-timer-order"
#define HLE_TEST_ID "PSP-HLE-TIMER-ORDER-001"
#define HLE_LOG "host0:/hle_timer_order_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_SAVEDATA_GETSIZE
#define HLE_CAMPAIGN_ID "hle-savedata-getsize"
#define HLE_TEST_ID "PSP-HLE-SAVEDATA-GETSIZE-001"
#define HLE_LOG "host0:/hle_savedata_getsize_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_IO_TRUNC
#define HLE_CAMPAIGN_ID "hle-io-trunc"
#define HLE_TEST_ID "PSP-HLE-IO-TRUNC-001"
#define HLE_LOG "host0:/hle_io_trunc_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_SAVEDATA_NODATA
#define HLE_CAMPAIGN_ID "hle-savedata-nodata"
#define HLE_TEST_ID "PSP-HLE-SAVEDATA-NODATA-001"
#define HLE_LOG "host0:/hle_savedata_nodata_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_UTILITY_NONE
#define HLE_CAMPAIGN_ID "hle-utility-none"
#define HLE_TEST_ID "PSP-HLE-UTILITY-NONE-001"
#define HLE_LOG "host0:/hle_utility_none_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_STD_HANDLES
#define HLE_CAMPAIGN_ID "hle-std-handles"
#define HLE_TEST_ID "PSP-HLE-STDIO-001"
#define HLE_LOG "host0:/hle_std_handles_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_SELF_STOP
#define HLE_CAMPAIGN_ID "hle-self-stop-unload"
#define HLE_TEST_ID "PSP-HLE-SELFSTOP-001"
#define HLE_LOG "host0:/hle_self_stop_unload_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_MODULE_NOSTART
#define HLE_CAMPAIGN_ID "hle-module-nostart"
#define HLE_TEST_ID "PSP-HLE-MODULE-NOSTART-001"
#define HLE_LOG "host0:/hle_module_nostart_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_AUDIO_REST
#define HLE_CAMPAIGN_ID "hle-audio-rest"
#define HLE_TEST_ID "PSP-HLE-AUDIO-REST-001"
#define HLE_LOG "host0:/hle_audio_rest_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_AUDIO_REST_SHORT
#define HLE_CAMPAIGN_ID "hle-audio-rest-short"
#define HLE_TEST_ID "PSP-HLE-AUDIO-REST-002"
#define HLE_LOG "host0:/hle_audio_rest_short_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_UTILITY_DIALOGS
#define HLE_CAMPAIGN_ID "hle-utility-dialogs"
#define HLE_TEST_ID "PSP-HLE-UTILITY-DIALOG-001"
#define HLE_LOG "host0:/hle_utility_dialogs_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_UTILITY_NETCONF_SHARING
#define HLE_CAMPAIGN_ID "hle-utility-netconf-sharing"
#define HLE_TEST_ID "PSP-HLE-UTILITY-DIALOG-002"
#define HLE_LOG "host0:/hle_utility_netconf_sharing_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_UTILITY_ATTENDED_NETCONF
#define HLE_CAMPAIGN_ID "hle-utility-attended-netconf"
#define HLE_TEST_ID "PSP-HLE-UTILITY-DIALOG-003"
#define HLE_LOG "host0:/hle_utility_attended_netconf_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_UTILITY_ATTENDED_SHARING
#define HLE_CAMPAIGN_ID "hle-utility-attended-sharing"
#define HLE_TEST_ID "PSP-HLE-UTILITY-DIALOG-004"
#define HLE_LOG "host0:/hle_utility_attended_sharing_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_UTILITY_ATTENDED_GAMEDATA
#define HLE_CAMPAIGN_ID "hle-utility-attended-gamedata"
#define HLE_TEST_ID "PSP-HLE-UTILITY-DIALOG-005"
#define HLE_LOG "host0:/hle_utility_attended_gamedata_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_ADHOCCTL_SWITCH
#define HLE_CAMPAIGN_ID "hle-adhocctl-switch"
#define HLE_TEST_ID "PSP-HLE-ADHOCCTL-SWITCH-001"
#define HLE_LOG "host0:/hle_adhocctl_switch_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_ADHOC_PDP
#define HLE_CAMPAIGN_ID "hle-adhoc-pdp"
#define HLE_TEST_ID "PSP-HLE-ADHOC-PDP-001"
#define HLE_LOG "host0:/hle_adhoc_pdp_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_IO_SEEK
#define HLE_CAMPAIGN_ID "hle-io-seek"
#define HLE_TEST_ID "PSP-HLE-IO-SEEK-001"
#define HLE_LOG "host0:/hle_io_seek_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_IO_SEEK_EDGES
#define HLE_CAMPAIGN_ID "hle-io-seek-edges"
#define HLE_TEST_ID "PSP-HLE-IO-SEEK-002"
#define HLE_LOG "host0:/hle_io_seek_edges_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_IO_OPEN_CELLS
#define HLE_CAMPAIGN_ID "hle-io-open-cells"
#define HLE_TEST_ID "PSP-HLE-IO-OPEN-001"
#define HLE_LOG "host0:/hle_io_open_cells_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_NICKNAME_LIMIT
#define HLE_CAMPAIGN_ID "hle-nickname-limit"
#define HLE_TEST_ID "PSP-HLE-NICKNAME-001"
#define HLE_LOG "host0:/hle_nickname_limit_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_THREAD_TIME
#define HLE_CAMPAIGN_ID "hle-thread-time-calls"
#define HLE_TEST_ID "PSP-HLE-THREAD-TIME-001"
#define HLE_LOG "host0:/hle_thread_time_calls_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_MODULE_CALLS
#define HLE_CAMPAIGN_ID "hle-module-calls"
#define HLE_TEST_ID "PSP-HLE-MODULE-CALLS-001"
#define HLE_LOG "host0:/hle_module_calls_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_MODULE_CALLS_EDGE
#define HLE_CAMPAIGN_ID "hle-module-calls-edge"
#define HLE_TEST_ID "PSP-HLE-MODULE-CALLS-002"
#define HLE_LOG "host0:/hle_module_calls_edge_log.txt"
#else
#error probe_hle_measure.c has no family for this PSP_ORACLE_CASE
#endif
#define HLE_DONE_ID HLE_CAMPAIGN_ID "-done"

#define HLE_SENTINEL 0xA5A5A5A5u
/* The same value as text, for the assembly wrappers (HLE_PFV_WRAPPER). */
#define HLE_SENTINEL_HEX "0xA5A5A5A5"
#define HLE_MAX_WORDS 24u
#define HLE_POLL_ITERATIONS 200u
#define HLE_POLL_DELAY_US 10000u
#define HLE_DELAY_US 20000u

#if PSP_ORACLE_CASE == HLE_CASE_MODULE_CALLS || PSP_ORACLE_CASE == HLE_CASE_MODULE_CALLS_EDGE
#define NK_PROBE_MODULE_CALLS
#endif
#include "probe_hle_harness.h"   /* writer, round trip and module lifecycle */

/* In this probe hle_finish runs after every measurement and the GE width restore. */

__attribute__((unused)) static void hle_skip(const char *case_id, uint32_t count)
{
    uint32_t zeros[HLE_MAX_WORDS] = {0};
    hle_record(case_id, "SKIP", 0, zeros, count);
}

__attribute__((unused)) static void hle_prefill(uint32_t *buf, uint32_t words, uint32_t size_word)
{
    for (uint32_t i = 0; i < words; i++) {
        buf[i] = HLE_SENTINEL;
    }
    buf[0] = size_word;
}

int module_stop(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    const SceUID main_thread = s_hle_main_thread;
    if (main_thread < 0) {
        return 1;
    }
    s_hle_stop_requested = 1;
    (void)sceKernelWakeupThread(main_thread);
    SceUInt timeout = HLE_MAIN_STOP_TIMEOUT_US;
    if (sceKernelWaitThreadEnd(main_thread, &timeout) < 0) {
        return 1;
    }
    if (sceKernelDeleteThread(main_thread) < 0) {
        return 1;
    }
    s_hle_main_thread = -1;
    return 0;
}

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_KERNEL_STATUS

#define HLE_SYS_WORDS 8u
#define HLE_FPL_WORDS 14u

static void hle_sys_refer(const char *case_id, uint32_t size_word)
{
    uint32_t buf[HLE_SYS_WORDS];
    hle_prefill(buf, HLE_SYS_WORDS, size_word);
    hle_step(case_id);
    const int rc = sceKernelReferSystemStatus((SceKernelSystemStatus *)buf);
    hle_record(case_id, "PASS", (uint32_t)rc, buf, HLE_SYS_WORDS);
}

static void hle_fpl_refer(const char *case_id, SceUID uid, uint32_t size_word)
{
    if (uid < 0) {
        hle_skip(case_id, HLE_FPL_WORDS);
        return;
    }
    uint32_t buf[HLE_FPL_WORDS];
    hle_prefill(buf, HLE_FPL_WORDS, size_word);
    hle_step(case_id);
    const int rc = sceKernelReferFplStatus(uid, (SceKernelFplInfo *)buf);
    hle_record(case_id, "PASS", (uint32_t)rc, buf, HLE_FPL_WORDS);
}

static void hle_fpl_alloc(const char *case_id, SceUID uid, void **slot)
{
    if (uid < 0) {
        hle_skip(case_id, 1);
        return;
    }
    hle_step(case_id);
    const int rc = sceKernelTryAllocateFpl(uid, slot);
    const uint32_t got = (*slot != NULL) ? 1u : 0u;
    hle_record(case_id, "PASS", (uint32_t)rc, &got, 1);
}

static int hle_fpl_free(const char *case_id, SceUID uid, void *block)
{
    if (uid < 0 || block == NULL) {
        hle_skip(case_id, 1);
        return 1;
    }
    hle_step(case_id);
    const int rc = sceKernelFreeFpl(uid, block);
    const uint32_t zero = 0;
    hle_record(case_id, "PASS", (uint32_t)rc, &zero, 1);
    return rc == 0;
}

static int hle_run(void)
{
    int ok = 1;
    hle_sys_refer("sys-status-size-0x1c", 0x1cu);
    hle_sys_refer("sys-status-size-0x20", 0x20u);
    hle_sys_refer("sys-status-size-0x08", 0x08u);
    hle_sys_refer("sys-status-size-0x00", 0x00u);

    /* Probe-owned fixed-size pool in user partition 2: two 64-byte blocks. */
    hle_step("fpl-create");
    const SceUID fpl = sceKernelCreateFpl("hlefpl", 2, 0, 64, 2, NULL);
    const uint32_t created = (fpl >= 0) ? 1u : 0u;
    hle_record("fpl-create", (fpl >= 0) ? "PASS" : "FAIL", (uint32_t)fpl, &created, 1);

    hle_fpl_refer("fpl-refer-full-all-free", fpl, 0x38u);
    void *block_a = NULL;
    void *block_b = NULL;
    void *block_x = NULL;
    hle_fpl_alloc("fpl-try-alloc-a", fpl, &block_a);
    hle_fpl_alloc("fpl-try-alloc-b", fpl, &block_b);
    hle_fpl_alloc("fpl-try-alloc-exhausted", fpl, &block_x);
    hle_fpl_refer("fpl-refer-full-two-held", fpl, 0x38u);
    hle_fpl_refer("fpl-refer-size-0x08-two-held", fpl, 0x08u);
    hle_fpl_refer("fpl-refer-size-0x00-two-held", fpl, 0x00u);
    ok &= hle_fpl_free("fpl-free-a", fpl, block_a);
    hle_fpl_refer("fpl-refer-full-one-free", fpl, 0x38u);
    ok &= hle_fpl_free("fpl-free-b", fpl, block_b);

    hle_step("fpl-delete");
    const int deleted = (fpl >= 0) ? sceKernelDeleteFpl(fpl) : -1;
    const uint32_t zero = 0;
    if (fpl >= 0) {
        hle_record("fpl-delete", "PASS", (uint32_t)deleted, &zero, 1);
        ok &= (deleted == 0);
    } else {
        hle_skip("fpl-delete", 1);
    }
    /* The stale UID shows what a refer on a deleted pool reports. */
    hle_fpl_refer("fpl-refer-full-after-delete", fpl, 0x38u);
    return ok;
}

#endif /* HLE_CASE_KERNEL_STATUS */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_VTIMER

#define HLE_VT_WORDS 18u

static void hle_vt_refer(const char *case_id, SceUID uid, uint32_t size_word)
{
    if (uid < 0) {
        hle_skip(case_id, HLE_VT_WORDS);
        return;
    }
    uint32_t buf[HLE_VT_WORDS];
    hle_prefill(buf, HLE_VT_WORDS, size_word);
    hle_step(case_id);
    const int rc = sceKernelReferVTimerStatus(uid, (SceKernelVTimerInfo *)buf);
    hle_record(case_id, "PASS", (uint32_t)rc, buf, HLE_VT_WORDS);
}

static void hle_vt_time(const char *case_id, SceUID uid)
{
    if (uid < 0) {
        hle_skip(case_id, 2);
        return;
    }
    SceKernelSysClock clock;
    clock.low = HLE_SENTINEL;
    clock.hi = HLE_SENTINEL;
    hle_step(case_id);
    const int rc = sceKernelGetVTimerTime(uid, &clock);
    const uint32_t out[2] = {clock.low, clock.hi};
    hle_record(case_id, "PASS", (uint32_t)rc, out, 2);
}

/* Start (`stop` = 0) or stop (`stop` = 1) a VTimer and record the return. */
static void hle_vt_control(const char *case_id, SceUID uid, int stop)
{
    if (uid < 0) {
        hle_skip(case_id, 1);
        return;
    }
    hle_step(case_id);
    const int rc = stop ? sceKernelStopVTimer(uid) : sceKernelStartVTimer(uid);
    const uint32_t zero = 0;
    hle_record(case_id, "PASS", (uint32_t)rc, &zero, 1);
}

static void hle_delay(const char *case_id)
{
    hle_step(case_id);
    const int rc = sceKernelDelayThread(HLE_DELAY_US);
    const uint32_t out = HLE_DELAY_US;
    hle_record(case_id, "PASS", (uint32_t)rc, &out, 1);
}

static int hle_run(void)
{
    int ok = 1;
    hle_step("vtimer-create");
    const SceUID vt = sceKernelCreateVTimer("hlevt", NULL);
    const uint32_t created = (vt >= 0) ? 1u : 0u;
    hle_record("vtimer-create", (vt >= 0) ? "PASS" : "FAIL", (uint32_t)vt, &created, 1);

    hle_vt_refer("vtimer-refer-created", vt, 0x48u);
    hle_vt_control("vtimer-stop-not-started", vt, 1);
    hle_vt_control("vtimer-start", vt, 0);
    hle_vt_time("vtimer-time-running-early", vt);
    hle_vt_refer("vtimer-refer-running-early", vt, 0x48u);
    hle_delay("vtimer-delay-20ms");
    hle_vt_time("vtimer-time-running-20ms", vt);
    hle_vt_control("vtimer-stop", vt, 1);
    hle_vt_time("vtimer-time-stopped", vt);
    hle_vt_refer("vtimer-refer-stopped", vt, 0x48u);
    hle_delay("vtimer-delay-20ms-stopped");
    hle_vt_time("vtimer-time-stopped-later", vt);
    hle_vt_control("vtimer-start-restart", vt, 0);
    hle_vt_refer("vtimer-refer-size-0x08", vt, 0x08u);

    hle_step("vtimer-delete-running");
    const int deleted = (vt >= 0) ? sceKernelDeleteVTimer(vt) : -1;
    const uint32_t zero = 0;
    if (vt >= 0) {
        hle_record("vtimer-delete-running", "PASS", (uint32_t)deleted, &zero, 1);
        ok &= (deleted == 0);
    } else {
        hle_skip("vtimer-delete-running", 1);
    }
    /* The stale UID shows what a refer and a second delete report after delete. */
    hle_vt_refer("vtimer-refer-after-delete", vt, 0x48u);
    if (vt >= 0) {
        hle_step("vtimer-delete-again");
        const int again = sceKernelDeleteVTimer(vt);
        hle_record("vtimer-delete-again", "PASS", (uint32_t)again, &zero, 1);
    } else {
        hle_skip("vtimer-delete-again", 1);
    }
    return ok;
}

#endif /* HLE_CASE_VTIMER */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_POWER_CLOCK

/* Declared here because PSPSDK does not ship the PLL stubs; see
   hle_power_imports.S for the NID source. */
int scePowerGetPllClockFrequencyInt(void);
float scePowerGetPllClockFrequencyFloat(void);

static uint32_t hle_float_bits(float value)
{
    union {
        float f;
        uint32_t u;
    } bits;
    bits.f = value;
    return bits.u;
}

/* Integer part of a clock value; out-of-range or NaN input reads as all ones. */
static uint32_t hle_float_trunc(float value)
{
    if (value > -2147483648.0f && value < 2147483648.0f) {
        return (uint32_t)(int32_t)value;
    }
    return 0xFFFFFFFFu;
}

static void hle_clock_int(const char *case_id, int value)
{
    const uint32_t out = (uint32_t)value;
    hle_record(case_id, "PASS", (uint32_t)value, &out, 1);
}

static void hle_clock_float(const char *case_id, float value)
{
    const uint32_t out = hle_float_trunc(value);
    hle_record(case_id, "PASS", hle_float_bits(value), &out, 1);
}

static int hle_run(void)
{
    hle_step("pll-clock-int");
    hle_clock_int("pll-clock-int", scePowerGetPllClockFrequencyInt());
    hle_step("pll-clock-float");
    hle_clock_float("pll-clock-float", scePowerGetPllClockFrequencyFloat());
    hle_step("cpu-clock-int");
    hle_clock_int("cpu-clock-int", scePowerGetCpuClockFrequencyInt());
    hle_step("cpu-clock-float");
    hle_clock_float("cpu-clock-float", scePowerGetCpuClockFrequencyFloat());
    hle_step("cpu-clock-alias");
    hle_clock_int("cpu-clock-alias", scePowerGetCpuClockFrequency());
    hle_step("bus-clock-int");
    hle_clock_int("bus-clock-int", scePowerGetBusClockFrequencyInt());
    hle_step("bus-clock-float");
    hle_clock_float("bus-clock-float", scePowerGetBusClockFrequencyFloat());
    hle_step("bus-clock-alias");
    hle_clock_int("bus-clock-alias", scePowerGetBusClockFrequency());
    hle_step("cpu-clock-int-repeat");
    hle_clock_int("cpu-clock-int-repeat", scePowerGetCpuClockFrequencyInt());
    return 1;
}

#endif /* HLE_CASE_POWER_CLOCK */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_HPRM

static void hle_flag(const char *case_id, int value)
{
    const uint32_t out = (uint32_t)value;
    hle_record(case_id, "PASS", (uint32_t)value, &out, 1);
}

static int hle_run(void)
{
    hle_step("hprm-remote-first");
    hle_flag("hprm-remote-first", sceHprmIsRemoteExist());
    hle_step("hprm-headphone-first");
    hle_flag("hprm-headphone-first", sceHprmIsHeadphoneExist());
    hle_step("hprm-microphone-first");
    hle_flag("hprm-microphone-first", sceHprmIsMicrophoneExist());
    hle_step("hprm-remote-second");
    hle_flag("hprm-remote-second", sceHprmIsRemoteExist());
    hle_step("hprm-headphone-second");
    hle_flag("hprm-headphone-second", sceHprmIsHeadphoneExist());
    hle_step("hprm-microphone-second");
    hle_flag("hprm-microphone-second", sceHprmIsMicrophoneExist());
    return 1;
}

#endif /* HLE_CASE_HPRM */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_HPRM_KEYS

#include <psputils.h>

/* PSP-HLE-HPRM-002 (#5678): the calls SDL and other PSPDEV libraries make that the runtime had no
   handler for. No remote is plugged in, and nobody presses a key: `hk-exist` records the three
   presence flags, so a run with a remote shows itself. Every output is preset to HLE_SENTINEL and
   has a guard word after it. No bad pointer is passed. The random-number context and the matrix
   buffer are the probe's; sceGeGetMtx only reads the GE. */

/* The current key, 3 words: the return, the word written and the guard after it. */
static void hle_hk_key(const char *row)
{
    u32 key[2] = {HLE_SENTINEL, HLE_SENTINEL};
    hle_step(row);
    const int rc = sceHprmPeekCurrentKey(key);
    const uint32_t w[3] = {(uint32_t)rc, key[0], key[1]};
    hle_record(row, "PASS", w[0], w, 3u);
}

/* A latch, 6 words: the return, the four words and the guard. */
static void hle_hk_latch(const char *row, int (*call)(u32 *))
{
    u32 latch[5] = {HLE_SENTINEL, HLE_SENTINEL, HLE_SENTINEL, HLE_SENTINEL, HLE_SENTINEL};
    hle_step(row);
    const int rc = call(latch);
    const uint32_t w[6] = {(uint32_t)rc, latch[0], latch[1], latch[2], latch[3], latch[4]};
    hle_record(row, "PASS", w[0], w, 6u);
}

/* The random numbers for one seed, 8 words: the init's return, the context's first, second and last
   word after it, three draws and the context's first word after them. */
static void hle_hk_random(const char *row, uint32_t seed)
{
    static SceKernelUtilsMt19937Context ctx;
    memset(&ctx, 0xa5, sizeof(ctx));
    hle_step(row);
    uint32_t w[8];
    w[0] = (uint32_t)sceKernelUtilsMt19937Init(&ctx, seed);
    w[1] = ctx.count;
    w[2] = ctx.state[0];
    w[3] = ctx.state[623];
    for (unsigned i = 0; i < 3u; i++) w[4u + i] = sceKernelUtilsMt19937UInt(&ctx);
    w[7] = ctx.count;
    hle_record(row, "PASS", w[0], w, 8u);
}

/* One GE matrix, 5 words: the return, the words written (of 17), the OR of their top bytes and of
   their low bytes, and the first word. */
static void hle_hk_matrix(const char *row, int type)
{
    uint32_t m[17];
    for (unsigned i = 0; i < 17u; i++) m[i] = HLE_SENTINEL;
    hle_step(row);
    uint32_t w[5] = {(uint32_t)sceGeGetMtx(type, m), 0u, 0u, 0u, m[0]};
    w[4] = m[0];
    for (unsigned i = 0; i < 17u; i++) {
        if (m[i] == HLE_SENTINEL) continue;
        w[1]++;
        w[2] |= m[i] >> 24;
        w[3] |= m[i] & 0xffu;
    }
    hle_record(row, "PASS", w[0], w, 5u);
}

static int hle_run(void)
{
    hle_step("hk-exist");
    const uint32_t exist[3] = {(uint32_t)sceHprmIsRemoteExist(), (uint32_t)sceHprmIsHeadphoneExist(),
                               (uint32_t)sceHprmIsMicrophoneExist()};
    hle_record("hk-exist", "PASS", exist[0], exist, 3u);
    hle_hk_key("hk-key-0");
    hle_hk_latch("hk-peek-latch-0", sceHprmPeekLatch);
    hle_hk_latch("hk-read-latch-0", sceHprmReadLatch);
    hle_hk_latch("hk-read-latch-1", sceHprmReadLatch);
    hle_step("hk-wait");
    sceKernelDelayThread(100000);
    hle_hk_key("hk-key-1");
    hle_hk_latch("hk-peek-latch-1", sceHprmPeekLatch);
    hle_hk_latch("hk-read-latch-2", sceHprmReadLatch);
    hle_hk_latch("hk-peek-latch-2", sceHprmPeekLatch);
    static const int ticks[4] = {PSP_POWER_TICK_ALL, PSP_POWER_TICK_SUSPEND, PSP_POWER_TICK_DISPLAY, 2};
    uint32_t t[4];
    hle_step("hk-power-tick");
    for (unsigned i = 0; i < 4u; i++) t[i] = (uint32_t)scePowerTick(ticks[i]);
    hle_record("hk-power-tick", "PASS", t[0], t, 4u);
    hle_hk_random("hk-random-seed-0", 0u);
    hle_hk_random("hk-random-seed-5489", 5489u);
    hle_hk_random("hk-random-seed-max", 0xffffffffu);
    static const char *const matrices[13] = {
        "hk-matrix-0", "hk-matrix-1", "hk-matrix-2", "hk-matrix-3", "hk-matrix-4", "hk-matrix-5", "hk-matrix-6",
        "hk-matrix-7", "hk-matrix-8", "hk-matrix-9", "hk-matrix-10", "hk-matrix-11", "hk-matrix-12",
    };
    for (int type = 0; type <= 12; type++) hle_hk_matrix(matrices[type], type);
    return 1;
}

#endif /* HLE_CASE_HPRM_KEYS */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_CTRL_LATCH

static void hle_latch_prefill(SceCtrlLatch *latch, uint32_t value)
{
    latch->uiMake = value;
    latch->uiBreak = value;
    latch->uiPress = value;
    latch->uiRelease = value;
}

static void hle_latch_record(const char *case_id, int rc, const SceCtrlLatch *latch)
{
    const uint32_t out[4] = {latch->uiMake, latch->uiBreak, latch->uiPress, latch->uiRelease};
    hle_record(case_id, "PASS", (uint32_t)rc, out, 4);
}

static uint32_t hle_latch_nonzero(const SceCtrlLatch *latch)
{
    return (latch->uiMake | latch->uiBreak | latch->uiPress | latch->uiRelease) ? 1u : 0u;
}

static int hle_run(void)
{
    SceCtrlLatch latch;
    SceCtrlLatch copy;
    hle_latch_prefill(&latch, HLE_SENTINEL);
    hle_step("latch-read-initial");
    int rc = sceCtrlReadLatch(&latch);
    hle_latch_record("latch-read-initial", rc, &latch);

    hle_latch_prefill(&latch, HLE_SENTINEL);
    hle_step("latch-peek-initial");
    rc = sceCtrlPeekLatch(&latch);
    hle_latch_record("latch-peek-initial", rc, &latch);

    /* Bounded poll: at most HLE_POLL_ITERATIONS peeks, each followed by a
       HLE_POLL_DELAY_US wait. Observation only; no input is generated. The
       first non-zero latch triggers the Read/Peek semantics sequence. */
    uint32_t nonzero_count = 0;
    uint32_t or_make = 0;
    uint32_t or_break = 0;
    uint32_t or_press = 0;
    uint32_t or_release = 0;
    int have_semantics = 0;
    uint32_t semantics[5] = {0, 0, 0, 0, 0};
    for (uint32_t i = 0; i < HLE_POLL_ITERATIONS; i++) {
        hle_latch_prefill(&latch, 0);
        hle_step("latch-poll-window");
        rc = sceCtrlPeekLatch(&latch);
        or_make |= latch.uiMake;
        or_break |= latch.uiBreak;
        or_press |= latch.uiPress;
        or_release |= latch.uiRelease;
        if (hle_latch_nonzero(&latch)) {
            nonzero_count++;
            if (!have_semantics) {
                have_semantics = 1;
                semantics[0] = hle_latch_nonzero(&latch);
                hle_latch_prefill(&copy, 0);
                hle_step("latch-semantics-peek-2");
                (void)sceCtrlPeekLatch(&copy);
                semantics[1] = hle_latch_nonzero(&copy);
                hle_latch_prefill(&copy, 0);
                hle_step("latch-semantics-read-1");
                (void)sceCtrlReadLatch(&copy);
                semantics[2] = hle_latch_nonzero(&copy);
                hle_latch_prefill(&copy, 0);
                hle_step("latch-semantics-read-2");
                (void)sceCtrlReadLatch(&copy);
                semantics[3] = hle_latch_nonzero(&copy);
                hle_latch_prefill(&copy, 0);
                hle_step("latch-semantics-peek-3");
                (void)sceCtrlPeekLatch(&copy);
                semantics[4] = hle_latch_nonzero(&copy);
            }
        }
        hle_step("latch-poll-delay");
        (void)sceKernelDelayThread(HLE_POLL_DELAY_US);
    }
    const uint32_t poll[6] = {
        HLE_POLL_ITERATIONS, nonzero_count, or_make, or_break, or_press, or_release,
    };
    hle_record("latch-poll-window", "PASS", (uint32_t)rc, poll, 6);

    hle_latch_prefill(&latch, HLE_SENTINEL);
    hle_step("latch-read-after-poll");
    rc = sceCtrlReadLatch(&latch);
    hle_latch_record("latch-read-after-poll", rc, &latch);

    hle_latch_prefill(&latch, HLE_SENTINEL);
    hle_step("latch-peek-after-poll");
    rc = sceCtrlPeekLatch(&latch);
    hle_latch_record("latch-peek-after-poll", rc, &latch);

    if (have_semantics) {
        hle_record("latch-read-clears-peek-keeps", "PASS", 0, semantics, 5);
    } else {
        hle_skip("latch-read-clears-peek-keeps", 5);
    }
    return 1;
}

#endif /* HLE_CASE_CTRL_LATCH */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_SYSPARAM

#define HLE_STRING_BYTES 256u
#define HLE_PRIVATE_STRINGS_PATH "host0:/hle_sysparam_private_strings.txt"
#define HLE_PRIVATE_HEADER_BYTES 64u

/* Private string bytes go to their own host0 file, never into a TEST record. The file
   holds the console owner's nickname and no tool reads it, so it must not outlive the
   case (#1072 M4): the probe reads it back, compares it with what it wrote, and then
   removes it whatever the comparison found. A failed write, read-back, comparison or
   removal marks the log failed, so COMPLETE reports FAIL when the bytes did not round
   trip or the file may still be on the host. */
static void hle_private_nickname_write(const uint8_t *bytes, uint32_t length)
{
    static uint8_t written[HLE_PRIVATE_HEADER_BYTES + HLE_STRING_BYTES];
    static uint8_t observed[sizeof(written) + 1u];
    const int header = snprintf((char *)written, HLE_PRIVATE_HEADER_BYTES,
                                "NICKNAME_BYTES=%u\n", (unsigned int)length);
    if (header <= 0 || header >= (int)HLE_PRIVATE_HEADER_BYTES || length > HLE_STRING_BYTES) {
        s_log_failed = 1;
        return;
    }
    memcpy(written + header, bytes, length);
    const SceSize total = (SceSize)header + (SceSize)length;
    SceUID fd = sceIoOpen(HLE_PRIVATE_STRINGS_PATH, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
    if (fd < 0) {
        s_log_failed = 1;
        return;
    }
    const int wrote = sceIoWrite(fd, written, total);
    const int write_close = sceIoClose(fd);
    int verified = wrote == (int)total && write_close >= 0;
    memset(observed, 0, sizeof(observed));
    fd = sceIoOpen(HLE_PRIVATE_STRINGS_PATH, PSP_O_RDONLY, 0);
    if (fd < 0) {
        verified = 0;
    } else {
        const int read = sceIoRead(fd, observed, (SceSize)sizeof(observed));
        const int read_close = sceIoClose(fd);
        verified = verified && read == (int)total && read_close >= 0 &&
                   memcmp(written, observed, total) == 0;
    }
    if (sceIoRemove(HLE_PRIVATE_STRINGS_PATH) < 0 || !verified) {
        s_log_failed = 1;
    }
    memset(written, 0, sizeof(written));
    memset(observed, 0, sizeof(observed));
}

static void hle_int_param(const char *case_id, int id)
{
    uint32_t raw = HLE_SENTINEL;
    int value = 0;
    memcpy(&value, &raw, sizeof(value));
    hle_step(case_id);
    const int rc = sceUtilityGetSystemParamInt(id, &value);
    uint32_t out = 0;
    memcpy(&out, &value, sizeof(out));
    hle_record(case_id, "PASS", (uint32_t)rc, &out, 1);
}

static void hle_string_param(const char *case_id, int id, int length, int keep_private)
{
    static uint8_t buf[HLE_STRING_BYTES];
    memset(buf, 0xA5, sizeof(buf));
    hle_step(case_id);
    const int rc = sceUtilityGetSystemParamString(id, (char *)buf, length);
    uint32_t nul = HLE_STRING_BYTES;
    uint32_t extent = 0;
    for (uint32_t i = 0; i < HLE_STRING_BYTES; i++) {
        if (buf[i] == 0 && nul == HLE_STRING_BYTES) {
            nul = i;
        }
        if (buf[i] != 0xA5) {
            extent = i + 1;
        }
    }
    const uint32_t out[3] = {nul, extent, (uint32_t)length};
    hle_record(case_id, "PASS", (uint32_t)rc, out, 3);
    if (keep_private) {
        hle_private_nickname_write(buf, nul);
    }
}

static int hle_run(void)
{
    hle_int_param("int-id-2", 2);
    hle_int_param("int-id-3", 3);
    hle_int_param("int-id-4", 4);
    hle_int_param("int-id-5", 5);
    hle_int_param("int-id-6", 6);
    hle_int_param("int-id-7", 7);
    hle_int_param("int-id-8", 8);
    hle_int_param("int-id-9", 9);
    hle_int_param("int-unknown-0", 0);
    hle_int_param("int-unknown-10", 10);
    hle_int_param("int-unknown-64", 64);
    hle_string_param("string-id-1-len-0x80", 1, 0x80, 1);
    hle_string_param("string-id-1-len-0x04", 1, 0x04, 0);
    return 1;
}

#endif /* HLE_CASE_SYSPARAM */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_GE_EDRAM

static const int s_widths[4] = {512, 1024, 2048, 4096};
static const char *const s_width_cases[4] = {
    "edram-width-set-512", "edram-width-set-1024",
    "edram-width-set-2048", "edram-width-set-4096",
};

static int hle_run(void)
{
    int ok = 1;
    const uint32_t zero = 0;

    hle_step("edram-size");
    const uint32_t size = sceGeEdramGetSize();
    hle_record("edram-size", "PASS", size, &size, 1);

    hle_step("edram-addr");
    const void *addr = sceGeEdramGetAddr();
    const uint32_t addr_bits = (uint32_t)(uintptr_t)addr;
    hle_record("edram-addr", "PASS", addr_bits, &addr_bits, 1);

    /* PSPSDK documents width 0 as "do not set". The PSP-3000 capture of 2026-10-10 (not
       acceptance-eligible, so CAPTURED only) showed Set(0) setting 0 and returning the
       previous width like every other value: this read already leaves 0 behind, and the
       restore below puts the original back when it is a documented width. */
    hle_step("edram-width-query-initial");
    const int initial = sceGeEdramSetAddrTranslation(0);
    hle_record("edram-width-query-initial", "PASS", (uint32_t)initial, &zero, 1);

    /* A width outside the documented four cannot be set back, so the width cells
       run only when the original width is a documented one. */
    const int restorable = (initial == 512 || initial == 1024 ||
                            initial == 2048 || initial == 4096);
    for (int i = 0; i < 4; i++) {
        if (!restorable) {
            hle_skip(s_width_cases[i], 1);
            continue;
        }
        hle_step(s_width_cases[i]);
        const int previous = sceGeEdramSetAddrTranslation(s_widths[i]);
        hle_step("edram-width-post-query");
        const uint32_t after = (uint32_t)sceGeEdramSetAddrTranslation(0);
        hle_record(s_width_cases[i], "PASS", (uint32_t)previous, &after, 1);
    }

    /* Under the captured behaviour (Set(w) sets w and returns the width it replaced, width 0
       included) a Set(0) reports the current width and undoes it in the same call. The restore
       therefore ends with Set(initial) and verifies it with a second Set(initial), which returns
       the width now set and leaves it in place. The previous revision verified with Set(0): its
       own final read then saw 0, every run ended FAIL, and the console was left at width 0. */
    if (!restorable) {
        hle_skip("edram-width-restore", 1);
    } else {
        hle_step("edram-width-restore");
        const int previous = sceGeEdramSetAddrTranslation(initial);
        hle_step("edram-width-restore-verify");
        const uint32_t after = (uint32_t)sceGeEdramSetAddrTranslation(initial);
        hle_record("edram-width-restore", "PASS", (uint32_t)previous, &after, 1);
        ok &= ((int)after == initial);
    }

    /* The final read is Set(initial) when the width was restorable (returns initial, leaves
       initial) and Set(0) otherwise: the initial read already left 0 and nothing can put a
       non-documented width back; the case's soft reset restores the console. out0 records
       the argument. */
    hle_step("edram-width-query-final");
    const uint32_t final_arg = restorable ? (uint32_t)initial : 0u;
    const int final_width = sceGeEdramSetAddrTranslation((int)final_arg);
    hle_record("edram-width-query-final", "PASS", (uint32_t)final_width, &final_arg, 1);
    ok &= (final_width == (restorable ? initial : 0));
    return ok;
}

#endif /* HLE_CASE_GE_EDRAM */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_VTIMER_UNIT

/* The VTimer time unit (PSP-HLE-VTIMER-002). One timer is created and started, two
   raw clock readings are taken either side of one bounded 20 ms delay, the base and
   the Refer base field are read while running, then the timer is stopped, the base
   and Refer base field are read again, and the timer is deleted. Every 64-bit clock
   is recorded as its low word then its high word. sceKernelGetSystemTimeWide returns
   the 64-bit value in $v0:$v1, so its result word is the low word. The pass rule is
   machinery only: a cell is PASS when its calls completed and were recorded, and SKIP
   when the timer UID it needs was not obtained. */

#define HLE_VTU_INFO_BYTES ((uint32_t)sizeof(SceKernelVTimerInfo))
#define HLE_VTU_INFO_WORDS 18u
_Static_assert(HLE_VTU_INFO_BYTES == HLE_VTU_INFO_WORDS * sizeof(uint32_t),
               "SceKernelVTimerInfo must fill the 18-word probe buffer");

static void hle_vtu_clock(const char *case_id, uint32_t result, const SceKernelSysClock *clock)
{
    const uint32_t out[2] = {clock->low, clock->hi};
    hle_record(case_id, "PASS", result, out, 2);
}

static SceUID hle_vtu_create(void)
{
    hle_step("vtimer-unit-create");
    const SceUID uid = sceKernelCreateVTimer("hlevtu", NULL);
    const uint32_t created = (uid >= 0) ? 1u : 0u;
    hle_record("vtimer-unit-create", "PASS", (uint32_t)uid, &created, 1);
    return uid;
}

/* Start (`stop` = 0) or stop (`stop` = 1) the timer; out0 is 0. */
static void hle_vtu_control(const char *case_id, SceUID uid, int stop)
{
    if (uid < 0) {
        hle_skip(case_id, 1);
        return;
    }
    const uint32_t zero = 0;
    hle_step(case_id);
    const int rc = stop ? sceKernelStopVTimer(uid) : sceKernelStartVTimer(uid);
    hle_record(case_id, "PASS", (uint32_t)rc, &zero, 1);
}

static void hle_vtu_time(const char *case_id, SceUID uid)
{
    if (uid < 0) {
        hle_skip(case_id, 2);
        return;
    }
    SceKernelSysClock clock;
    clock.low = HLE_SENTINEL;
    clock.hi = HLE_SENTINEL;
    hle_step(case_id);
    const int rc = sceKernelGetVTimerTime(uid, &clock);
    hle_vtu_clock(case_id, (uint32_t)rc, &clock);
}

static void hle_vtu_systime(const char *case_id)
{
    hle_step(case_id);
    const SceInt64 now = sceKernelGetSystemTimeWide();
    SceKernelSysClock clock;
    clock.low = (SceUInt32)((uint64_t)now & 0xFFFFFFFFu);
    clock.hi = (SceUInt32)((uint64_t)now >> 32);
    hle_vtu_clock(case_id, clock.low, &clock);
}

static void hle_vtu_delay(const char *case_id)
{
    const uint32_t requested = HLE_DELAY_US;
    hle_step(case_id);
    const int rc = sceKernelDelayThread(HLE_DELAY_US);
    hle_record(case_id, "PASS", (uint32_t)rc, &requested, 1);
}

static void hle_vtu_base(const char *case_id, SceUID uid)
{
    if (uid < 0) {
        hle_skip(case_id, 2);
        return;
    }
    SceKernelSysClock base;
    base.low = HLE_SENTINEL;
    base.hi = HLE_SENTINEL;
    hle_step(case_id);
    const int rc = sceKernelGetVTimerBase(uid, &base);
    hle_vtu_clock(case_id, (uint32_t)rc, &base);
}

/* ReferVTimerStatus into an 18-word buffer; the record carries only the base field
   (SceKernelVTimerInfo.base). The buffer is prefilled with the sentinel. */
static void hle_vtu_refer_base(const char *case_id, SceUID uid)
{
    if (uid < 0) {
        hle_skip(case_id, 2);
        return;
    }
    uint32_t buf[HLE_VTU_INFO_WORDS];
    hle_prefill(buf, HLE_VTU_INFO_WORDS, HLE_VTU_INFO_BYTES);
    hle_step(case_id);
    const int rc = sceKernelReferVTimerStatus(uid, (SceKernelVTimerInfo *)buf);
    const SceKernelVTimerInfo *info = (const SceKernelVTimerInfo *)buf;
    hle_vtu_clock(case_id, (uint32_t)rc, &info->base);
}

static void hle_vtu_delete(SceUID uid)
{
    if (uid < 0) {
        hle_skip("vtimer-unit-delete", 1);
        return;
    }
    const uint32_t zero = 0;
    hle_step("vtimer-unit-delete");
    const int rc = sceKernelDeleteVTimer(uid);
    hle_record("vtimer-unit-delete", "PASS", (uint32_t)rc, &zero, 1);
}

static int hle_run(void)
{
    const SceUID vt = hle_vtu_create();
    hle_vtu_control("vtimer-unit-start", vt, 0);
    hle_vtu_time("vtimer-unit-time-a", vt);
    hle_vtu_systime("vtimer-unit-systime-a");
    hle_vtu_delay("vtimer-unit-delay");
    hle_vtu_time("vtimer-unit-time-b", vt);
    hle_vtu_systime("vtimer-unit-systime-b");
    hle_vtu_base("vtimer-unit-base-running", vt);
    hle_vtu_refer_base("vtimer-unit-refer-running", vt);
    hle_vtu_control("vtimer-unit-stop", vt, 1);
    hle_vtu_base("vtimer-unit-base-stopped", vt);
    hle_vtu_refer_base("vtimer-unit-refer-stopped", vt);
    hle_vtu_delete(vt);
    return 1;
}

#endif /* HLE_CASE_VTIMER_UNIT */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_VTIMER_ERRORS

/* VTimer cells that pass a UID already deleted in this run, and create up to
   HLE_VTE_NOSLOT_CAP timers (PSP-HLE-VTIMER-003). The stale UID is deleted by a cleanup
   cell after its last use, whatever the delete cell returned, so a delete that failed
   cannot leave that timer running for the cells after it. The NULL that CreateVTimer
   takes as its option pointer is an optional argument. The pass rule is machinery only:
   a cell is PASS when its calls completed and were recorded, and SKIP when the UID it
   needs was not obtained. */

#define HLE_VTE_NOSLOT_CAP 64u
#define HLE_VTE_NAME "hlevte"

static SceUID hle_vte_create(const char *case_id)
{
    hle_step(case_id);
    const SceUID uid = sceKernelCreateVTimer(HLE_VTE_NAME, NULL);
    const uint32_t created = (uid >= 0) ? 1u : 0u;
    hle_record(case_id, "PASS", (uint32_t)uid, &created, 1);
    return uid;
}

static void hle_vte_control(const char *case_id, SceUID uid, int stop)
{
    if (uid < 0) {
        hle_skip(case_id, 1);
        return;
    }
    const uint32_t zero = 0;
    hle_step(case_id);
    const int rc = stop ? sceKernelStopVTimer(uid) : sceKernelStartVTimer(uid);
    hle_record(case_id, "PASS", (uint32_t)rc, &zero, 1);
}

static void hle_vte_delete(const char *case_id, SceUID uid)
{
    if (uid < 0) {
        hle_skip(case_id, 1);
        return;
    }
    const uint32_t zero = 0;
    hle_step(case_id);
    const int rc = sceKernelDeleteVTimer(uid);
    hle_record(case_id, "PASS", (uint32_t)rc, &zero, 1);
}

/* GetVTimerTime with a valid out pointer records the clock that came back. */
static void hle_vte_time_valid(const char *case_id, SceUID uid)
{
    if (uid < 0) {
        hle_skip(case_id, 2);
        return;
    }
    SceKernelSysClock clock;
    clock.low = HLE_SENTINEL;
    clock.hi = HLE_SENTINEL;
    hle_step(case_id);
    const int rc = sceKernelGetVTimerTime(uid, &clock);
    const uint32_t out[2] = {clock.low, clock.hi};
    hle_record(case_id, "PASS", (uint32_t)rc, out, 2);
}

/* Deletes the stale UID after its last use, whatever the delete cell returned. The
   record holds only the return code, so it carries no out words (count 0). */
static void hle_vte_cleanup_stale(SceUID uid)
{
    hle_step("vtimer-err-cleanup-stale");
    const int rc = sceKernelDeleteVTimer(uid);
    hle_record("vtimer-err-cleanup-stale", "PASS", (uint32_t)rc, NULL, 0);
}

/* Up to HLE_VTE_NOSLOT_CAP creates, stopping at the first negative code. The create
   cell's result is the first refusal code (0 when none came within the cap); out0
   counts the timers created and out1 records whether a refusal occurred. The cleanup
   cell's result is the first delete return; out0 is the count created and out1 the
   number of delete calls issued. Returns 1 once both cells are recorded. */
static int hle_vte_noslot(void)
{
    SceUID slots[HLE_VTE_NOSLOT_CAP];
    uint32_t created = 0;
    uint32_t refusal = 0;
    uint32_t refused = 0;
    hle_step("vtimer-err-noslot-create");
    for (uint32_t i = 0; i < HLE_VTE_NOSLOT_CAP; i++) {
        const SceUID uid = sceKernelCreateVTimer(HLE_VTE_NAME, NULL);
        if (uid < 0) {
            refusal = (uint32_t)uid;
            refused = 1;
            break;
        }
        slots[created] = uid;
        created++;
    }
    const uint32_t create_out[2] = {created, refused};
    hle_record("vtimer-err-noslot-create", "PASS", refusal, create_out, 2);

    uint32_t issued = 0;
    uint32_t first = 0;
    hle_step("vtimer-err-noslot-cleanup");
    for (uint32_t i = 0; i < created; i++) {
        const int rc = sceKernelDeleteVTimer(slots[i]);
        if (issued == 0) {
            first = (uint32_t)rc;
        }
        issued++;
    }
    const uint32_t cleanup_out[2] = {created, issued};
    hle_record("vtimer-err-noslot-cleanup", "PASS", first, cleanup_out, 2);
    return 1;
}

static int hle_run(void)
{
    /* A timer created and deleted here gives the stale UID for the cells below. */
    const SceUID stale = hle_vte_create("vtimer-err-create-stale");
    hle_vte_delete("vtimer-err-delete-stale", stale);
    hle_vte_control("vtimer-err-start-deleted", stale, 0);
    hle_vte_control("vtimer-err-stop-deleted", stale, 1);
    hle_vte_time_valid("vtimer-err-time-deleted", stale);
    hle_vte_cleanup_stale(stale);

    const SceUID live = hle_vte_create("vtimer-err-create-live");
    hle_vte_delete("vtimer-err-delete-live", live);

    return hle_vte_noslot();
}

#endif /* HLE_CASE_VTIMER_ERRORS */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_KERNEL_POOL_BOUNDS

/* Zero-size and maximum-size fixed pools, and a small variable pool exhausted by
   TryAllocateVpl (PSP-HLE-KERNEL-STATUS-002). The pool creates pass a NULL option
   pointer, the optional argument. Every fixed pool created is deleted; a fixed-pool
   create that is refused leaves no pool, and its delete cell records that as a PASS with
   out0 0 instead of a SKIP, so a refusal, which is what these creates measure, keeps the
   envelope eligible. The VPL blocks are freed, bounded at HLE_KSN_VPL_CAP allocations,
   before the VPL is deleted. The pass rule is machinery only: completion and cleanup. */

#define HLE_KSN_PART 2
#define HLE_KSN_VPL_POOL 0x1000u
#define HLE_KSN_VPL_REQUEST 0x100u
#define HLE_KSN_VPL_CAP 64u

static SceUID hle_ksn_fpl_create(const char *case_id, uint32_t block_size, uint32_t blocks)
{
    hle_step(case_id);
    const SceUID uid = sceKernelCreateFpl("hlefplk", HLE_KSN_PART, 0, block_size, blocks, NULL);
    const uint32_t created = (uid >= 0) ? 1u : 0u;
    hle_record(case_id, "PASS", (uint32_t)uid, &created, 1);
    return uid;
}

/* Deletes the pool its create returned. out0 is 1 when a delete was issued, and the result
   is its return. With no pool (the create was refused) the cell issues no call and records
   PASS with result 0 and out0 0: there is no object to delete. */
static void hle_ksn_fpl_delete(const char *case_id, SceUID uid)
{
    if (uid < 0) {
        const uint32_t no_object = 0;
        hle_record(case_id, "PASS", 0u, &no_object, 1);
        return;
    }
    const uint32_t issued = 1;
    hle_step(case_id);
    const int rc = sceKernelDeleteFpl(uid);
    hle_record(case_id, "PASS", (uint32_t)rc, &issued, 1);
}

static SceUID hle_ksn_vpl_create(void)
{
    hle_step("vpl-create");
    const SceUID uid = sceKernelCreateVpl("hlevpl", HLE_KSN_PART, 0, HLE_KSN_VPL_POOL, NULL);
    const uint32_t created = (uid >= 0) ? 1u : 0u;
    hle_record("vpl-create", "PASS", (uint32_t)uid, &created, 1);
    return uid;
}

/* TryAllocateVpl until a negative code, at most HLE_KSN_VPL_CAP times. The result is
   the first refusal code (0 when none came within the cap); out0 counts the blocks
   taken and out1 is 1 when a refusal was seen. Returns the number of blocks taken. */
static uint32_t hle_ksn_vpl_alloc(SceUID vpl, void **blocks)
{
    if (vpl < 0) {
        hle_skip("vpl-try-alloc-refusal", 2);
        return 0;
    }
    uint32_t taken = 0;
    uint32_t refusal = 0;
    uint32_t refused = 0;
    void *block = NULL;
    hle_step("vpl-try-alloc-refusal");
    for (uint32_t i = 0; i < HLE_KSN_VPL_CAP; i++) {
        const int rc = sceKernelTryAllocateVpl(vpl, HLE_KSN_VPL_REQUEST, &block);
        if (rc < 0) {
            refusal = (uint32_t)rc;
            refused = 1;
            break;
        }
        blocks[taken] = block;
        taken++;
    }
    const uint32_t out[2] = {taken, refused};
    hle_record("vpl-try-alloc-refusal", "PASS", refusal, out, 2);
    return taken;
}

/* Frees the `taken` blocks. The result is the first free return; out0 counts the blocks
   taken and out1 the free calls issued, which must match for a full cleanup. */
static void hle_ksn_vpl_free(SceUID vpl, void **blocks, uint32_t taken)
{
    if (vpl < 0) {
        hle_skip("vpl-free-all", 2);
        return;
    }
    uint32_t issued = 0;
    uint32_t first = 0;
    hle_step("vpl-free-all");
    for (uint32_t i = 0; i < taken; i++) {
        const int rc = sceKernelFreeVpl(vpl, blocks[i]);
        if (issued == 0) {
            first = (uint32_t)rc;
        }
        issued++;
    }
    const uint32_t out[2] = {taken, issued};
    hle_record("vpl-free-all", "PASS", first, out, 2);
}

static void hle_ksn_vpl_delete(SceUID vpl)
{
    if (vpl < 0) {
        hle_skip("vpl-delete", 1);
        return;
    }
    const uint32_t zero = 0;
    hle_step("vpl-delete");
    const int rc = sceKernelDeleteVpl(vpl);
    hle_record("vpl-delete", "PASS", (uint32_t)rc, &zero, 1);
}

static int hle_run(void)
{
    const SceUID fpl_zero = hle_ksn_fpl_create("fpl-create-size-0x00", 0u, 1u);
    hle_ksn_fpl_delete("fpl-delete-size-0x00", fpl_zero);
    const SceUID fpl_max = hle_ksn_fpl_create("fpl-create-size-0x7fffffff", 0x7fffffffu, 1u);
    hle_ksn_fpl_delete("fpl-delete-size-0x7fffffff", fpl_max);

    const SceUID vpl = hle_ksn_vpl_create();
    void *blocks[HLE_KSN_VPL_CAP] = {NULL};
    const uint32_t taken = hle_ksn_vpl_alloc(vpl, blocks);
    hle_ksn_vpl_free(vpl, blocks, taken);
    hle_ksn_vpl_delete(vpl);
    return 1;
}

#endif /* HLE_CASE_KERNEL_POOL_BOUNDS */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_NULL_OUT_POINTERS

/* NULL as a mandatory out pointer (PSP-HLE-NULL-OUT-001). Four calls pass NULL where
   pspthreadman.h makes the pointer a mandatory output: sceKernelReferSystemStatus,
   sceKernelGetVTimerTime, sceKernelGetVTimerBase and sceKernelReferVTimerStatus. The
   kernel's user-pointer check only tests the sign bit, so a NULL may fault in kernel
   mode and hang the PSP, and a fault loses every later cell in the launch. This case
   is scheduled last in a session, after every other case. It creates one live VTimer
   for the three VTimer calls, deletes it at the end, and records only return codes
   (count 0). The pass rule is machinery only: a cell is PASS when its call returned and
   was recorded, and SKIP when the timer UID it needs was not obtained. */

static SceUID hle_null_vtimer_create(void)
{
    hle_step("null-vtimer-create");
    const SceUID uid = sceKernelCreateVTimer("hlenul", NULL);
    hle_record("null-vtimer-create", "PASS", (uint32_t)uid, NULL, 0);
    return uid;
}

static void hle_null_sys_status(void)
{
    hle_step("null-sys-status");
    const int rc = sceKernelReferSystemStatus(NULL);
    hle_record("null-sys-status", "PASS", (uint32_t)rc, NULL, 0);
}

static void hle_null_time(SceUID uid)
{
    if (uid < 0) {
        hle_skip("null-vtimer-time", 0);
        return;
    }
    hle_step("null-vtimer-time");
    const int rc = sceKernelGetVTimerTime(uid, NULL);
    hle_record("null-vtimer-time", "PASS", (uint32_t)rc, NULL, 0);
}

static void hle_null_base(SceUID uid)
{
    if (uid < 0) {
        hle_skip("null-vtimer-base", 0);
        return;
    }
    hle_step("null-vtimer-base");
    const int rc = sceKernelGetVTimerBase(uid, NULL);
    hle_record("null-vtimer-base", "PASS", (uint32_t)rc, NULL, 0);
}

static void hle_null_refer(SceUID uid)
{
    if (uid < 0) {
        hle_skip("null-vtimer-refer", 0);
        return;
    }
    hle_step("null-vtimer-refer");
    const int rc = sceKernelReferVTimerStatus(uid, NULL);
    hle_record("null-vtimer-refer", "PASS", (uint32_t)rc, NULL, 0);
}

static void hle_null_delete(SceUID uid)
{
    if (uid < 0) {
        hle_skip("null-vtimer-delete", 0);
        return;
    }
    hle_step("null-vtimer-delete");
    const int rc = sceKernelDeleteVTimer(uid);
    hle_record("null-vtimer-delete", "PASS", (uint32_t)rc, NULL, 0);
}

static int hle_run(void)
{
    const SceUID vt = hle_null_vtimer_create();
    hle_null_sys_status();
    hle_null_time(vt);
    hle_null_base(vt);
    hle_null_refer(vt);
    hle_null_delete(vt);
    return 1;
}

#endif /* HLE_CASE_NULL_OUT_POINTERS */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_POWER_FLOAT_V0

/* Raw registers of the three scePower Float getters (PSP-HLE-POWER-002). A getter's
   integer return register is $v0 and its float return register is $f0, so no C call
   reads both. Each wrapper below is a few instructions of assembly: it saves $ra and
   its output pointer in a 32-byte frame, presets $f0 to HLE_SENTINEL, makes one `jal`
   to its import, stores $v0 and the raw bits of $f0 to the output words, and returns.
   A getter that leaves $f0 untouched therefore records the sentinel bits in out0. It
   touches no other register the caller can observe. The record carries $v0 as result
   and the $f0 bits as out0. The code is placed in .text whatever section is current.
   hle_power_imports.S supplies the NIDs; that block also declares the other five
   getters, which this family does not call. */

#define HLE_PFV_WRAPPER(wrapper, target)                                      \
    __asm__(                                                                  \
        ".pushsection .text\n\t"                                              \
        ".set push\n\t"                                                       \
        ".set noreorder\n\t"                                                  \
        ".globl " #wrapper "\n\t"                                             \
        ".ent " #wrapper "\n"                                                 \
        #wrapper ":\n\t"                                                      \
        "addiu $sp, $sp, -32\n\t"                                             \
        "sw $ra, 28($sp)\n\t"                                                 \
        "sw $a0, 24($sp)\n\t"                                                 \
        "li $t1, " HLE_SENTINEL_HEX "\n\t"                                    \
        "mtc1 $t1, $f0\n\t"                                                   \
        "jal " #target "\n\t"                                                 \
        "nop\n\t"                                                             \
        "lw $t0, 24($sp)\n\t"                                                 \
        "mfc1 $t1, $f0\n\t"                                                   \
        "sw $v0, 0($t0)\n\t"                                                  \
        "sw $t1, 4($t0)\n\t"                                                  \
        "lw $ra, 28($sp)\n\t"                                                 \
        "addiu $sp, $sp, 32\n\t"                                              \
        "jr $ra\n\t"                                                          \
        "nop\n\t"                                                             \
        ".end " #wrapper "\n\t"                                               \
        ".set pop\n\t"                                                        \
        ".popsection\n")

HLE_PFV_WRAPPER(hle_pfv_raw_pll, scePowerGetPllClockFrequencyFloat);
HLE_PFV_WRAPPER(hle_pfv_raw_cpu, scePowerGetCpuClockFrequencyFloat);
HLE_PFV_WRAPPER(hle_pfv_raw_bus, scePowerGetBusClockFrequencyFloat);

void hle_pfv_raw_pll(uint32_t *out);
void hle_pfv_raw_cpu(uint32_t *out);
void hle_pfv_raw_bus(uint32_t *out);

static void hle_pfv_cell(const char *case_id, void (*raw)(uint32_t *out))
{
    uint32_t words[2] = {HLE_SENTINEL, HLE_SENTINEL};
    hle_step(case_id);
    raw(words);
    const uint32_t v0 = words[0];
    const uint32_t f0 = words[1];
    hle_record(case_id, "PASS", v0, &f0, 1);
}

static int hle_run(void)
{
    hle_pfv_cell("pll-clock-float-v0", hle_pfv_raw_pll);
    hle_pfv_cell("cpu-clock-float-v0", hle_pfv_raw_cpu);
    hle_pfv_cell("bus-clock-float-v0", hle_pfv_raw_bus);
    return 1;
}

#endif /* HLE_CASE_POWER_FLOAT_V0 */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_AUDIO_SRC

/* SRC and Output2 return words are observations only. The only output buffers
   are this probe-owned, aligned, all-zero stereo block. SRC has no rest-sample
   query in the project's public NID corpus, so the blocking call itself is the
   drain boundary. Every acquired reservation is released immediately when a
   shape probe unexpectedly succeeds and is retried once during final cleanup
   if an earlier release did not return success. */
#define HLE_ASRC_SAMPLES 1024u
#define HLE_ASRC_FREQUENCY 44100u
#define HLE_ASRC_CHANNELS 2u
#define HLE_ASRC_OUTPUT2_SAMPLES 512u
#define HLE_ASRC_NOT_CALLED 0xffffffffu

static int16_t s_hle_asrc_silence[HLE_ASRC_SAMPLES * HLE_ASRC_CHANNELS]
    __attribute__((aligned(64)));
static int s_hle_asrc_src_reserved;
static int s_hle_asrc_output2_reserved;

static int hle_asrc_release_src(const char *case_id)
{
    hle_step(case_id);
    const int rc = sceAudioSRCChRelease();
    hle_record(case_id, "PASS", (uint32_t)rc, NULL, 0);
    if (rc >= 0) {
        s_hle_asrc_src_reserved = 0;
    }
    return rc;
}

static int hle_asrc_release_output2(const char *case_id)
{
    hle_step(case_id);
    const int rc = sceAudioOutput2Release();
    hle_record(case_id, "PASS", (uint32_t)rc, NULL, 0);
    if (rc >= 0) {
        s_hle_asrc_output2_reserved = 0;
    }
    return rc;
}

static void hle_asrc_invalid_reserve(const char *case_id, uint32_t samples,
                                     uint32_t frequency, uint32_t channels)
{
    if (s_hle_asrc_src_reserved) {
        hle_skip(case_id, 4);
        return;
    }
    hle_step(case_id);
    const int rc = sceAudioSRCChReserve((int)samples, (int)frequency, (int)channels);
    uint32_t release_rc = HLE_ASRC_NOT_CALLED;
    if (rc >= 0) {
        s_hle_asrc_src_reserved = 1;
        char step[72];
        snprintf(step, sizeof(step), "%s-release", case_id);
        hle_step(step);
        release_rc = (uint32_t)sceAudioSRCChRelease();
        if ((int32_t)release_rc >= 0) {
            s_hle_asrc_src_reserved = 0;
        }
    }
    const uint32_t out[4] = {samples, frequency, channels, release_rc};
    hle_record(case_id, "PASS", (uint32_t)rc, out, 4);
}

static void hle_asrc_output2_then_src(void)
{
    if (s_hle_asrc_src_reserved || s_hle_asrc_output2_reserved) {
        hle_skip("out2-then-src-reserve", 3);
        return;
    }
    hle_step("out2-then-src-output2-reserve");
    const int output2_rc = sceAudioOutput2Reserve((int)HLE_ASRC_OUTPUT2_SAMPLES);
    int src_rc = (int)HLE_ASRC_NOT_CALLED;
    int src_release_rc = (int)HLE_ASRC_NOT_CALLED;
    int output2_release_rc = (int)HLE_ASRC_NOT_CALLED;
    if (output2_rc >= 0) {
        s_hle_asrc_output2_reserved = 1;
        hle_step("out2-then-src-src-reserve");
        src_rc = sceAudioSRCChReserve((int)HLE_ASRC_SAMPLES,
                                      (int)HLE_ASRC_FREQUENCY,
                                      (int)HLE_ASRC_CHANNELS);
        if (src_rc >= 0) {
            s_hle_asrc_src_reserved = 1;
            hle_step("out2-then-src-src-release");
            src_release_rc = sceAudioSRCChRelease();
            if (src_release_rc >= 0) {
                s_hle_asrc_src_reserved = 0;
            }
        }
        hle_step("out2-then-src-output2-release");
        output2_release_rc = sceAudioOutput2Release();
        if (output2_release_rc >= 0) {
            s_hle_asrc_output2_reserved = 0;
        }
    }
    const uint32_t out[3] = {(uint32_t)output2_rc, (uint32_t)src_release_rc,
                             (uint32_t)output2_release_rc};
    hle_record("out2-then-src-reserve", output2_rc < 0 ? "SKIP" : "PASS",
               (uint32_t)src_rc, out, 3);
}

static void hle_asrc_src_then_output2(void)
{
    if (s_hle_asrc_src_reserved || s_hle_asrc_output2_reserved) {
        hle_skip("src-then-out2-reserve", 3);
        return;
    }
    hle_step("src-then-out2-src-reserve");
    const int src_rc = sceAudioSRCChReserve((int)HLE_ASRC_SAMPLES,
                                            (int)HLE_ASRC_FREQUENCY,
                                            (int)HLE_ASRC_CHANNELS);
    int output2_rc = (int)HLE_ASRC_NOT_CALLED;
    int src_release_rc = (int)HLE_ASRC_NOT_CALLED;
    int output2_release_rc = (int)HLE_ASRC_NOT_CALLED;
    if (src_rc >= 0) {
        s_hle_asrc_src_reserved = 1;
        hle_step("src-then-out2-output2-reserve");
        output2_rc = sceAudioOutput2Reserve((int)HLE_ASRC_OUTPUT2_SAMPLES);
        if (output2_rc >= 0) {
            s_hle_asrc_output2_reserved = 1;
        }
        hle_step("src-then-out2-src-release");
        src_release_rc = sceAudioSRCChRelease();
        if (src_release_rc >= 0) {
            s_hle_asrc_src_reserved = 0;
        }
        if (output2_rc >= 0) {
            hle_step("src-then-out2-output2-release");
            output2_release_rc = sceAudioOutput2Release();
            if (output2_release_rc >= 0) {
                s_hle_asrc_output2_reserved = 0;
            }
        }
    }
    const uint32_t out[3] = {(uint32_t)src_rc, (uint32_t)src_release_rc,
                             (uint32_t)output2_release_rc};
    hle_record("src-then-out2-reserve", src_rc < 0 ? "SKIP" : "PASS",
               (uint32_t)output2_rc, out, 3);
}

static int hle_run(void)
{
    memset(s_hle_asrc_silence, 0, sizeof(s_hle_asrc_silence));

    hle_asrc_release_src("src-release-unreserved");
    const uint32_t unreserved_out[2] = {HLE_ASRC_SAMPLES,
                                        (uint32_t)sizeof(s_hle_asrc_silence)};
    hle_step("src-output-unreserved");
    const int unreserved_output =
        sceAudioSRCOutputBlocking(PSP_AUDIO_VOLUME_MAX, s_hle_asrc_silence);
    hle_record("src-output-unreserved", "PASS", (uint32_t)unreserved_output,
               unreserved_out, 2);

    hle_step("src-reserve-valid");
    const int reserve_rc = sceAudioSRCChReserve((int)HLE_ASRC_SAMPLES,
                                                (int)HLE_ASRC_FREQUENCY,
                                                (int)HLE_ASRC_CHANNELS);
    if (reserve_rc >= 0) {
        s_hle_asrc_src_reserved = 1;
    }
    const uint32_t reserve_out[3] = {HLE_ASRC_SAMPLES, HLE_ASRC_FREQUENCY,
                                     HLE_ASRC_CHANNELS};
    hle_record("src-reserve-valid", "PASS", (uint32_t)reserve_rc, reserve_out, 3);

    if (reserve_rc < 0) {
        hle_skip("src-reserve-already-held", 3);
        hle_skip("src-output-blocking-0", 2);
        hle_skip("src-release-after-output", 0);
    } else {
        hle_step("src-reserve-already-held");
        const int second_rc = sceAudioSRCChReserve((int)HLE_ASRC_SAMPLES,
                                                   (int)HLE_ASRC_FREQUENCY,
                                                   (int)HLE_ASRC_CHANNELS);
        hle_record("src-reserve-already-held", "PASS", (uint32_t)second_rc,
                   reserve_out, 3);
        const uint32_t block_out[2] = {HLE_ASRC_SAMPLES,
                                       (uint32_t)sizeof(s_hle_asrc_silence)};
        hle_step("src-output-blocking-0");
        const int output_rc =
            sceAudioSRCOutputBlocking(PSP_AUDIO_VOLUME_MAX, s_hle_asrc_silence);
        hle_record("src-output-blocking-0", "PASS", (uint32_t)output_rc,
                   block_out, 2);
        hle_asrc_release_src("src-release-after-output");
    }
    hle_asrc_release_src("src-release-again");

    hle_asrc_invalid_reserve("src-reserve-invalid-samples-zero", 0u,
                             HLE_ASRC_FREQUENCY, HLE_ASRC_CHANNELS);
    hle_asrc_invalid_reserve("src-reserve-invalid-samples-65", 65u,
                             HLE_ASRC_FREQUENCY, HLE_ASRC_CHANNELS);
    hle_asrc_invalid_reserve("src-reserve-invalid-samples-4096", 4096u,
                             HLE_ASRC_FREQUENCY, HLE_ASRC_CHANNELS);
    hle_asrc_invalid_reserve("src-reserve-invalid-frequency", HLE_ASRC_SAMPLES,
                             48000u, HLE_ASRC_CHANNELS);
    hle_asrc_invalid_reserve("src-reserve-invalid-channels-1", HLE_ASRC_SAMPLES,
                             HLE_ASRC_FREQUENCY, 1u);
    hle_asrc_invalid_reserve("src-reserve-invalid-channels-4", HLE_ASRC_SAMPLES,
                             HLE_ASRC_FREQUENCY, 4u);
    hle_asrc_output2_then_src();
    hle_asrc_src_then_output2();

    /* Nothing left reserved is the expected end state, not a skipped cell: the record passes
       with the NOT_CALLED word, so a clean run stays acceptance-eligible (the 2026-10-15 run on
       22b027f6 recorded these two as SKIP, which made a complete capture ineligible). */
    int cleanup_ok = 1;
    if (s_hle_asrc_src_reserved) {
        cleanup_ok &= hle_asrc_release_src("src-final-cleanup") >= 0;
    } else {
        hle_record("src-final-cleanup", "PASS", HLE_ASRC_NOT_CALLED, NULL, 0);
    }
    if (s_hle_asrc_output2_reserved) {
        cleanup_ok &= hle_asrc_release_output2("out2-final-cleanup") >= 0;
    } else {
        hle_record("out2-final-cleanup", "PASS", HLE_ASRC_NOT_CALLED, NULL, 0);
    }
    return cleanup_ok && !s_hle_asrc_src_reserved &&
           !s_hle_asrc_output2_reserved;
}

#endif /* HLE_CASE_AUDIO_SRC */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_TIMER_ORDER

/* Timer ordering only: callback sequence and the system-time words sampled
   inside each callback are observations, not deadlines or timing claims. The
   callback common words and VTimer target are probe-owned storage. Each wait is
   one finite DelayThread duration, with no unbounded polling loop. */
#define HLE_TIMER_WAIT_LIMIT_US 250000u
#define HLE_TIMER_EQUAL_DELAY_US 50000u
#define HLE_TIMER_LONG_DELAY_US 100000u
#define HLE_TIMER_SHORT_DELAY_US 30000u
#define HLE_TIMER_VTIMER_DELAY_US 60000u
#define HLE_TIMER_ZERO_WAIT_US 100000u
#define HLE_TIMER_NO_TIME 0xffffffffu

struct hle_timer_order_capture {
    volatile uint32_t sequence;
    volatile uint32_t low;
    volatile uint32_t high;
};

static volatile uint32_t s_hle_timer_order_sequence;
static struct hle_timer_order_capture s_hle_alarm_same_a;
static struct hle_timer_order_capture s_hle_alarm_same_b;
static struct hle_timer_order_capture s_hle_alarm_long;
static struct hle_timer_order_capture s_hle_alarm_short;
static struct hle_timer_order_capture s_hle_vtimer_event;
static struct hle_timer_order_capture s_hle_vtimer_alarm_event;
static struct hle_timer_order_capture s_hle_alarm_zero;
static SceKernelSysClock s_hle_vtimer_due;
static struct SceKernelVTimerOptParam s_hle_vtimer_options = {
    sizeof(struct SceKernelVTimerOptParam)
};

static void hle_timer_order_capture(struct hle_timer_order_capture *capture)
{
    const uint32_t sequence = ++s_hle_timer_order_sequence;
    const uint64_t now = (uint64_t)sceKernelGetSystemTimeWide();
    capture->low = (uint32_t)now;
    capture->high = (uint32_t)(now >> 32);
    capture->sequence = sequence;
}

static SceUInt hle_alarm_same_a(void *common)
{
    hle_timer_order_capture((struct hle_timer_order_capture *)common);
    return 0;
}

static SceUInt hle_alarm_same_b(void *common)
{
    hle_timer_order_capture((struct hle_timer_order_capture *)common);
    return 0;
}

static SceUInt hle_alarm_long(void *common)
{
    hle_timer_order_capture((struct hle_timer_order_capture *)common);
    return 0;
}

static SceUInt hle_alarm_short(void *common)
{
    hle_timer_order_capture((struct hle_timer_order_capture *)common);
    return 0;
}

static SceUInt hle_alarm_vtimer_equal(void *common)
{
    hle_timer_order_capture((struct hle_timer_order_capture *)common);
    return 0;
}

static SceUInt hle_alarm_zero(void *common)
{
    hle_timer_order_capture((struct hle_timer_order_capture *)common);
    return 0;
}

static SceUInt hle_vtimer_order_handler(SceUID uid, SceKernelSysClock *current,
                                        SceKernelSysClock *scheduled, void *common)
{
    (void)uid;
    (void)current;
    (void)scheduled;
    hle_timer_order_capture((struct hle_timer_order_capture *)common);
    return 0;
}

static void hle_timer_order_wait(const char *step, uint32_t timeout_us)
{
    hle_step(step);
    sceKernelDelayThread(timeout_us);
}

static void hle_timer_order_event(const char *case_id,
                                  const struct hle_timer_order_capture *capture,
                                  int scheduled)
{
    if (!scheduled) {
        hle_skip(case_id, 2);
        return;
    }
    const uint32_t out[2] = {
        capture->sequence != 0u ? capture->low : HLE_TIMER_NO_TIME,
        capture->sequence != 0u ? capture->high : HLE_TIMER_NO_TIME,
    };
    hle_record(case_id, "PASS", capture->sequence, out, 2);
}

static uint32_t hle_timer_order_cancel(SceUID uid, const char *step)
{
    if (uid < 0) {
        return HLE_TIMER_NO_TIME;
    }
    hle_step(step);
    return (uint32_t)sceKernelCancelAlarm(uid);
}

static int hle_run(void)
{
    hle_step("timer-order-set-same-a");
    const SceUID alarm_same_a = sceKernelSetAlarm(HLE_TIMER_EQUAL_DELAY_US,
                                                   hle_alarm_same_a,
                                                   &s_hle_alarm_same_a);
    hle_step("timer-order-set-same-b");
    const SceUID alarm_same_b = sceKernelSetAlarm(HLE_TIMER_EQUAL_DELAY_US,
                                                   hle_alarm_same_b,
                                                   &s_hle_alarm_same_b);
    const uint32_t same_set_out[1] = {(uint32_t)alarm_same_b};
    hle_record("alarm-same-delay-set", "PASS", (uint32_t)alarm_same_a,
               same_set_out, 1);
    hle_timer_order_wait("timer-order-wait-same", HLE_TIMER_WAIT_LIMIT_US);
    hle_timer_order_event("alarm-same-delay-a", &s_hle_alarm_same_a,
                          alarm_same_a >= 0);
    hle_timer_order_event("alarm-same-delay-b", &s_hle_alarm_same_b,
                          alarm_same_b >= 0);

    hle_step("timer-order-set-long");
    const SceUID alarm_long = sceKernelSetAlarm(HLE_TIMER_LONG_DELAY_US,
                                                 hle_alarm_long, &s_hle_alarm_long);
    hle_step("timer-order-set-short");
    const SceUID alarm_short = sceKernelSetAlarm(HLE_TIMER_SHORT_DELAY_US,
                                                  hle_alarm_short, &s_hle_alarm_short);
    const uint32_t order_set_out[1] = {(uint32_t)alarm_short};
    hle_record("alarm-long-then-short-set", "PASS", (uint32_t)alarm_long,
               order_set_out, 1);
    hle_timer_order_wait("timer-order-wait-long-short", HLE_TIMER_WAIT_LIMIT_US);
    hle_timer_order_event("alarm-long-event", &s_hle_alarm_long, alarm_long >= 0);
    hle_timer_order_event("alarm-short-event", &s_hle_alarm_short, alarm_short >= 0);

    hle_step("timer-order-vtimer-create");
    const SceUID vtimer = sceKernelCreateVTimer("hleord", &s_hle_vtimer_options);
    const uint32_t vtimer_created = vtimer >= 0 ? 1u : 0u;
    hle_record("timer-order-vtimer-create", "PASS", (uint32_t)vtimer,
               &vtimer_created, 1);
    int vtimer_handler_rc = -1;
    int vtimer_start_rc = -1;
    SceUID vtimer_alarm = (SceUID)-1;
    if (vtimer >= 0) {
        s_hle_vtimer_due.low = HLE_TIMER_VTIMER_DELAY_US;
        s_hle_vtimer_due.hi = 0;
        hle_step("timer-order-vtimer-handler");
        vtimer_handler_rc = sceKernelSetVTimerHandler(
            vtimer, &s_hle_vtimer_due, hle_vtimer_order_handler, &s_hle_vtimer_event);
        hle_step("timer-order-vtimer-start");
        vtimer_start_rc = sceKernelStartVTimer(vtimer);
        if (vtimer_handler_rc >= 0 && vtimer_start_rc >= 0) {
            hle_step("timer-order-vtimer-alarm");
            vtimer_alarm = sceKernelSetAlarm(HLE_TIMER_VTIMER_DELAY_US,
                                               hle_alarm_vtimer_equal,
                                               &s_hle_vtimer_alarm_event);
        }
    }
    const uint32_t vtimer_setup_out[1] = {(uint32_t)vtimer_start_rc};
    hle_record("timer-order-vtimer-handler", vtimer < 0 ? "SKIP" : "PASS",
               (uint32_t)vtimer_handler_rc, vtimer_setup_out, 1);
    const uint32_t vtimer_alarm_out[1] = {HLE_TIMER_VTIMER_DELAY_US};
    hle_record("timer-order-vtimer-alarm-set",
               vtimer_handler_rc < 0 || vtimer_start_rc < 0 ? "SKIP" : "PASS",
               (uint32_t)vtimer_alarm, vtimer_alarm_out, 1);
    hle_timer_order_wait("timer-order-wait-vtimer-alarm", HLE_TIMER_WAIT_LIMIT_US);
    hle_timer_order_event("timer-order-vtimer-event", &s_hle_vtimer_event,
                          vtimer_handler_rc >= 0 && vtimer_start_rc >= 0);
    hle_timer_order_event("timer-order-vtimer-alarm-event",
                          &s_hle_vtimer_alarm_event, vtimer_alarm >= 0);

    hle_step("timer-order-alarm-zero");
    const SceUID alarm_zero = sceKernelSetAlarm(0u, hle_alarm_zero,
                                                 &s_hle_alarm_zero);
    hle_timer_order_wait("timer-order-wait-zero", HLE_TIMER_ZERO_WAIT_US);
    const uint32_t zero_ran = s_hle_alarm_zero.sequence != 0u ? 1u : 0u;
    hle_record("alarm-zero-set", "PASS", (uint32_t)alarm_zero, &zero_ran, 1);
    hle_timer_order_event("alarm-zero-event", &s_hle_alarm_zero, alarm_zero >= 0);

    const uint32_t same_cleanup[2] = {
        hle_timer_order_cancel(alarm_same_a, "timer-order-cancel-same-a"),
        hle_timer_order_cancel(alarm_same_b, "timer-order-cancel-same-b"),
    };
    hle_record("alarm-same-delay-cleanup", "PASS", 0u, same_cleanup, 2);
    const uint32_t order_cleanup[2] = {
        hle_timer_order_cancel(alarm_long, "timer-order-cancel-long"),
        hle_timer_order_cancel(alarm_short, "timer-order-cancel-short"),
    };
    hle_record("alarm-long-short-cleanup", "PASS", 0u, order_cleanup, 2);
    uint32_t vtimer_cleanup[3] = {
        hle_timer_order_cancel(vtimer_alarm, "timer-order-cancel-vtimer-alarm"),
        HLE_TIMER_NO_TIME,
        HLE_TIMER_NO_TIME,
    };
    int cleanup_ok = 1;
    if (vtimer >= 0) {
        hle_step("timer-order-vtimer-stop");
        vtimer_cleanup[1] = (uint32_t)sceKernelStopVTimer(vtimer);
        hle_step("timer-order-vtimer-delete");
        vtimer_cleanup[2] = (uint32_t)sceKernelDeleteVTimer(vtimer);
        cleanup_ok = (int32_t)vtimer_cleanup[2] >= 0;
    }
    hle_record("timer-order-vtimer-cleanup", "PASS", 0u, vtimer_cleanup, 3);
    const uint32_t zero_cleanup[1] = {
        hle_timer_order_cancel(alarm_zero, "timer-order-cancel-zero"),
    };
    hle_record("alarm-zero-cleanup", "PASS", 0u, zero_cleanup, 1);
    return cleanup_ok;
}

#endif /* HLE_CASE_TIMER_ORDER */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_SAVEDATA_GETSIZE

/* #308, PR #1898: what savedata mode 22 (GETSIZE) answers when the named save does not exist,
   and whether it still fills in the free and shortfall fields. GETSIZE changes nothing on
   the Memory Stick: the save name is one no game owns, and the probe makes and deletes no
   save. No dialog shows and no button is pressed. Every cell here measures a save that does
   not exist, so the save directory must be absent before and after each dialog: a stat that
   does not return HLE_SD_SAVE_ABSENT makes COMPLETE report FAIL, and the host contract
   (validate_hle_savedata_getsize_absent) refuses the stream.

   The dialog must run in game context (standalone PSPLink after a soft reset). Launched under
   the XMB, InitStart returned 0 and the status stayed at INIT with an SceUtilityInit thread
   left behind (two launches, 2026-10-31), so volatile-lock-before records whether the memory
   the utility needs is free when the first dialog starts.

   Each dialog runs as in a game's frame loop, at most HLE_SD_POLL_VBLANKS polls one vblank
   apart: GetStatus; Update(1) when RUNNING; ShutdownStart once FINISHED; done when NONE
   follows an accepted ShutdownStart. A dialog not done by the bound is recorded with the
   TIMEOUT outcome and makes COMPLETE report FAIL. Dialog record words (result is InitStart's
   return):
     out0 the common result word (block + 0x1c, preset to HLE_SENTINEL) after the dialog
     out1 the GetStatus values, one nibble per change, the first change in the highest
          nibble (0-4 as returned, 0xE for any other value; the first eight changes)
     out2 the number of changes, out3 the number of GetStatus polls
     out4 the outcome: 0 NONE after an accepted ShutdownStart, 1 TIMEOUT, 2 InitStart
          refused (one GetStatus sample, then no Update or ShutdownStart)
     out5 the ShutdownStart return (HLE_SENTINEL when not called)
     out6 the last GetStatus return, out7 the number of Update calls
     out8 the bind word (block + 0x34, preset to HLE_SENTINEL)
     out9-out23 the 15 sizeInfo words: numSecure, numNormal, the secure and normal list
          pointers, sectorSize, freeSectors, freeKB, freeString[8], neededKB, neededString[8],
          overwriteKB, overwriteString[8]. All but the four inputs are preset to HLE_SENTINEL,
          so a field the utility leaves alone shows, and a NULL sizeInfo leaves all 15 at
          HLE_SENTINEL. A list pointer that still holds the probe's value reads as 1, so no
          probe address enters the record. */
#define HLE_SD_PARAM_BYTES 0x600u
#define HLE_SD_MODE_GETSIZE 22u
#define HLE_SD_STATUS_NONE 0
#define HLE_SD_STATUS_RUNNING 2
#define HLE_SD_STATUS_FINISHED 3
#define HLE_SD_POLL_VBLANKS 1200u
#define HLE_SD_SIZE_INFO_WORDS 15u
#define HLE_SD_SIZE_ENTRY_BYTES 24u
#define HLE_SD_SECURE_FITS_BYTES 0x2000ull
#define HLE_SD_SECURE_TOO_BIG_BYTES 0x1000000000ull
#define HLE_SD_DRIVER_WORDS 9u
#define HLE_SD_DIALOG_WORDS 24u
#define HLE_SD_SEQ_NIBBLES 8u
#define HLE_SD_OUTCOME_COMPLETE 0u
#define HLE_SD_OUTCOME_TIMEOUT 1u
#define HLE_SD_OUTCOME_INIT_REFUSED 2u
#define HLE_SD_SAVE_ABSENT 0x80010002u /* sceIoGetstat: no such file or directory */
#define HLE_SD_GAME_NAME "NKPROBE01"
#define HLE_SD_SAVE_NAME "GETSIZE"
#define HLE_SD_SAVE_DIR "ms0:/PSP/SAVEDATA/" HLE_SD_GAME_NAME HLE_SD_SAVE_NAME
_Static_assert(HLE_SD_DIALOG_WORDS == HLE_SD_DRIVER_WORDS + HLE_SD_SIZE_INFO_WORDS,
               "a dialog record is the driver words and the sizeInfo block");
_Static_assert(HLE_SD_DIALOG_WORDS <= HLE_MAX_WORDS, "a dialog record fits the writer");

static uint8_t s_hle_sd_param[HLE_SD_PARAM_BYTES] __attribute__((aligned(64)));
static uint32_t s_hle_sd_size_info[HLE_SD_SIZE_INFO_WORDS] __attribute__((aligned(64)));
static uint8_t s_hle_sd_entry[HLE_SD_SIZE_ENTRY_BYTES] __attribute__((aligned(64)));
static uint32_t s_hle_sd_timeouts;
static uint32_t s_hle_sd_not_absent;

static void hle_sd_put32(uint32_t offset, uint32_t value)
{
    memcpy(s_hle_sd_param + offset, &value, sizeof(value));
}

static uint32_t hle_sd_get32(uint32_t offset)
{
    uint32_t value;
    memcpy(&value, s_hle_sd_param + offset, sizeof(value));
    return value;
}

/* A NUL-terminated text into a zeroed field; every text here is shorter than its field. */
static void hle_sd_put_text(uint32_t offset, const char *text)
{
    memcpy(s_hle_sd_param + offset, text, strlen(text) + 1u);
}

/* The block one GETSIZE reads, at the offsets src/rt/savedata.c reads (its SDP_* enum). A
   field not set here is zero: no data buffer, no key. A non-zero `secure_bytes` lists one
   secure file of that size in sizeInfo; it is only a number the utility adds up, so 64 GiB
   writes nothing. With `with_size_info` 0 the pointer stays NULL. */
static void hle_sd_param(int with_size_info, uint64_t secure_bytes)
{
    memset(s_hle_sd_param, 0, sizeof(s_hle_sd_param));
    memset(s_hle_sd_entry, 0, sizeof(s_hle_sd_entry));
    hle_sd_put32(0x00u, HLE_SD_PARAM_BYTES); /* common size */
    hle_sd_put32(0x04u, 1u);                 /* language: English */
    hle_sd_put32(0x08u, 1u);                 /* buttonSwap: cross accepts */
    hle_sd_put32(0x0cu, 17u);                /* graphics thread priority */
    hle_sd_put32(0x10u, 19u);                /* access thread priority */
    hle_sd_put32(0x14u, 18u);                /* font thread priority */
    hle_sd_put32(0x18u, 16u);                /* sound thread priority */
    hle_sd_put32(0x1cu, HLE_SENTINEL);       /* common result: an unwritten word shows */
    hle_sd_put32(0x30u, HLE_SD_MODE_GETSIZE);
    hle_sd_put32(0x34u, HLE_SENTINEL);       /* bind: an unwritten word shows */
    hle_sd_put_text(0x3cu, HLE_SD_GAME_NAME);
    hle_sd_put_text(0x4cu, HLE_SD_SAVE_NAME);
    for (uint32_t i = 0; i < HLE_SD_SIZE_INFO_WORDS; i++) {
        s_hle_sd_size_info[i] = HLE_SENTINEL;
    }
    if (with_size_info) {
        s_hle_sd_size_info[0] = secure_bytes ? 1u : 0u;
        s_hle_sd_size_info[1] = 0u;
        s_hle_sd_size_info[2] = secure_bytes ? (uint32_t)(uintptr_t)s_hle_sd_entry : 0u;
        s_hle_sd_size_info[3] = 0u;
        if (secure_bytes) {
            memcpy(s_hle_sd_entry, &secure_bytes, sizeof(secure_bytes));
            memcpy(s_hle_sd_entry + 8u, "DATA.BIN", sizeof("DATA.BIN"));
        }
        hle_sd_put32(0x5fcu, (uint32_t)(uintptr_t)s_hle_sd_size_info);
    }
}

static uint32_t hle_sd_nibble(int status)
{
    return (status >= 0 && status <= 4) ? (uint32_t)status : 0xEu;
}

/* One dialog on the block hle_sd_param built; out1-out7 of the record. */
static int hle_sd_run(const char *step, uint32_t *words)
{
    int accepted = 0;
    int finish_shutdown = 0;
    words[5] = HLE_SENTINEL;
    hle_step(step);
    const int init = sceUtilitySavedataInitStart((SceUtilitySavedataParam *)(void *)s_hle_sd_param);
    uint32_t outcome = init >= 0 ? HLE_SD_OUTCOME_TIMEOUT : HLE_SD_OUTCOME_INIT_REFUSED;
    const uint32_t bound = init >= 0 ? HLE_SD_POLL_VBLANKS : 1u;
    int last = 0;
    for (uint32_t i = 0; i < bound; i++) {
        const int status = sceUtilitySavedataGetStatus();
        words[3]++;
        words[6] = (uint32_t)status;
        if (i == 0 || status != last) {
            if (words[2] < HLE_SD_SEQ_NIBBLES) {
                words[1] = (words[1] << 4) | hle_sd_nibble(status);
            }
            words[2]++;
            last = status;
        }
        if (init < 0) {
            break;
        }
        if (status == HLE_SD_STATUS_RUNNING) {
            sceUtilitySavedataUpdate(1);
            words[7]++;
        } else if (status == HLE_SD_STATUS_FINISHED && !finish_shutdown) {
            const int rc = sceUtilitySavedataShutdownStart();
            words[5] = (uint32_t)rc;
            finish_shutdown = 1;
            accepted = rc >= 0;
        } else if (status == HLE_SD_STATUS_NONE && accepted) {
            outcome = HLE_SD_OUTCOME_COMPLETE;
            break;
        }
        (void)sceDisplayWaitVblankStart();
    }
    if (outcome == HLE_SD_OUTCOME_TIMEOUT) {
        s_hle_sd_timeouts++;
    }
    words[4] = outcome;
    return init;
}

static void hle_sd_dialog(const char *case_id, int with_size_info, uint64_t secure_bytes)
{
    uint32_t out[HLE_SD_DIALOG_WORDS];
    memset(out, 0, sizeof(out));
    hle_sd_param(with_size_info, secure_bytes);
    const int init = hle_sd_run(case_id, out);
    out[0] = hle_sd_get32(0x1cu);
    out[8] = hle_sd_get32(0x34u);
    for (uint32_t i = 0; i < HLE_SD_SIZE_INFO_WORDS; i++) {
        out[HLE_SD_DRIVER_WORDS + i] = s_hle_sd_size_info[i];
    }
    if (secure_bytes && s_hle_sd_size_info[2] == (uint32_t)(uintptr_t)s_hle_sd_entry) {
        out[HLE_SD_DRIVER_WORDS + 2] = 1u;
    }
    hle_record(case_id, "PASS", (uint32_t)init, out, HLE_SD_DIALOG_WORDS);
}

/* The save's directory: the result is sceIoGetstat's return. Any other than
   HLE_SD_SAVE_ABSENT voids the run, whichever cell saw it. */
static void hle_sd_absent(const char *case_id)
{
    SceIoStat st;
    memset(&st, 0, sizeof(st));
    hle_step(case_id);
    const int rc = sceIoGetstat(HLE_SD_SAVE_DIR, &st);
    if ((uint32_t)rc != HLE_SD_SAVE_ABSENT) {
        s_hle_sd_not_absent++;
    }
    const uint32_t out[1] = {(uint32_t)st.st_mode};
    hle_record(case_id, "PASS", (uint32_t)rc, out, 1);
}

/* TryLock of volatile memory, released at once when it succeeds. out0 is the Unlock return,
   or HLE_SENTINEL when the lock was not obtained; out1 the reported size. */
static void hle_sd_volatile_lock(const char *case_id)
{
    void *ptr = NULL;
    int size = 0;
    hle_step(case_id);
    const int rc = sceKernelVolatileMemTryLock(0, &ptr, &size);
    const uint32_t out[2] = {
        rc == 0 ? (uint32_t)sceKernelVolatileMemUnlock(0) : HLE_SENTINEL,
        (uint32_t)size,
    };
    hle_record(case_id, "PASS", (uint32_t)rc, out, 2);
}

static int hle_run(void)
{
    hle_sd_absent("save-absent-before");
    hle_sd_volatile_lock("volatile-lock-before");
    hle_sd_dialog("getsize-missing-secure", 1, HLE_SD_SECURE_FITS_BYTES);
    hle_sd_absent("save-absent-after-secure");
    hle_sd_dialog("getsize-missing-empty", 1, 0u);
    hle_sd_absent("save-absent-after-empty");
    hle_sd_dialog("getsize-missing-shortfall", 1, HLE_SD_SECURE_TOO_BIG_BYTES);
    hle_sd_absent("save-absent-after-shortfall");
    /* Last: a NULL out pointer can fault in kernel mode, and the cells above are on host0. */
    hle_sd_dialog("getsize-missing-null", 0, 0u);
    hle_sd_absent("save-absent-after-null");
    return s_hle_sd_timeouts == 0u && s_hle_sd_not_absent == 0u;
}

#endif /* HLE_CASE_SAVEDATA_GETSIZE */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_SAVEDATA_NODATA

/* What the savedata utility answers for a save that is not there, for a save directory that
   has no PARAM.SFO, and for a real save, and what it leaves in each mode's output structure.
   The runtime's answers (src/rt/savedata.c: DELETE 0x80110347, DELETEDATA and ERASE of a
   missing save 0x80110327, the FILES counts on these errors) are UNMEASURED; this case records
   what the console does. No value is compared with an expected one, here or in the parser.

   Memory Stick safety. Every name is probe-owned: game name NKPROBE01, saves NODIR, NOSFO and
   DATA. nodata-precheck lists ms0:/PSP/SAVEDATA (bounded); when any NKPROBE01* entry is there,
   or the list cannot be read to its end, every later cell records SKIP (result 1) and nothing
   on the Memory Stick is touched. Otherwise the probe writes only ms0:/PSP/SAVEDATA/
   NKPROBE01NOSFO (sceIoMkdir, and one 16-byte DATA.BIN of its own), which it removes at the end
   of state B, and the utility writes only what AUTOSAVE creates under NKPROBE01DATA, which
   AUTODELETE removes; when the directory is still there after that, the probe removes each
   regular file in that one directory and the directory itself (data-cleanup).

   Order: state A (no directory, save NODIR), state B (directory without PARAM.SFO, save NOSFO),
   state C (a real save, DATA), destructive modes last within each state, then the two modes that
   may show a system dialog, LOAD and DELETE of NODIR, last of all: they need a button press
   (owner present; cross accepts, buttonSwap 1). Every dialog runs as a game drives it, as in
   hle-savedata-getsize: GetStatus once a vblank, Update(1) while VISIBLE, ShutdownStart once at
   QUIT, done at NONE after an accepted ShutdownStart; at most HLE_ND_POLL_VBLANKS polls, or
   HLE_ND_DIALOG_POLL_VBLANKS (under 30 s) for the two dialog modes. A dialog not done by its
   bound records the TIMEOUT outcome; if it was still VISIBLE the probe calls ShutdownStart once
   and records its return. After any TIMEOUT no further savedata call is made: every later
   dialog cell records SKIP (result 2), and the Memory Stick cleanups still run. A TIMEOUT, a
   SKIP from the precheck or a probe directory left behind makes COMPLETE report FAIL. Game
   context only: under the XMB a dialog stays at INIT (PSP-HLE-UTILITY-NONE-001 note).

   Every dialog record (result InitStart's return) starts with 11 words:
     out0 the common result word (block + 0x1c, preset HLE_SENTINEL)
     out1 the GetStatus values, one nibble per change, first change highest (0xE for any value
          outside 0-4; the first eight changes), out2 the number of changes, out3 the polls
     out4 the outcome: 0 NONE after an accepted ShutdownStart, 1 TIMEOUT, 2 InitStart refused
     out5 the ShutdownStart return (HLE_SENTINEL when not called), out6 the last GetStatus
          value, out7 the Update calls, out8 the bind word (block + 0x34, preset HLE_SENTINEL)
     out9, out10 sceIoGetstat of the save directory before InitStart and after the dialog
   then the mode's output words, each preset so that a word the utility leaves shows:
     load (AUTOLOAD, READDATASECURE, READDATA, LOAD; 15): dataSize (+0x7c, preset
          HLE_SENTINEL), the bytes of the 1 KiB 0xA5-filled read buffer that changed, 1 when the
          buffer equals the probe's synthetic data, the first sfoParam title word (+0x80, preset)
     sizes (SIZES; 24): msFree clusterSize, freeClusters, freeKB; msData's used-data block (7
          words from +36); usedData usedClusters, usedSpaceKB, usedSpace32KB
     list (LIST; 22): resultCount, 1 when the entries pointer is still the probe's, the
          changed bytes of the four 72-byte entries, each entry's st_mode, each entry's name
          class (1 NODIR, 2 NOSFO, 3 DATA, 0x11-0x13 the same with NKPROBE01 in front, 0 another
          name, 0xE no NUL in 20 bytes, HLE_SENTINEL untouched; no name text is recorded)
     files (FILES; 24): the secure, normal and system result counts; a bit per list whose
          pointer is still the probe's; the changed bytes of each list's four 80-byte entries;
          each list's first entry st_mode and st_size low word
     erase (ERASESECURE, ERASE, DELETEDATA, AUTODELETE, DELETE; 13): dataSize (+0x7c, preset),
          sceIoGetstat of the save's DATA.BIN after the dialog
     getsize (GETSIZE; 19): sizeInfo sectorSize, freeSectors, freeKB, freeString word 0,
          neededKB, neededString word 0, overwriteKB, overwriteString word 0
     save (AUTOSAVE; 14): dataSize after, sceIoGetstat of DATA.BIN and of PARAM.SFO after
   Structure offsets are SceUtilitySavedataParam's (PSPSDK psputility_savedata.h), the offsets
   src/rt/savedata.c reads (its SDP_* enum); the _Static_asserts below pin each against the
   header. The list entry layouts are the header's SceUtilitySavedataIdListEntry (name at +52)
   and SceUtilitySavedataFileListEntry (st_size at +8), as src/rt/savedata.c writes them
   (do_list, savedata.c:2312-2317; do_files, savedata.c:2398-2406). Every cell passes the same
   synthetic 16-byte key (+0x5dc) and secureVersion 0; AUTOSAVE writes 1 KiB of probe pattern
   bytes with the SFO strings "NK probe" and no icon, picture or sound. */
#include <stddef.h>

#define HLE_ND_PARAM_BYTES 0x600u
#define HLE_ND_STATUS_NONE 0
#define HLE_ND_STATUS_VISIBLE 2
#define HLE_ND_STATUS_QUIT 3
#define HLE_ND_POLL_VBLANKS 1200u
#define HLE_ND_DIALOG_POLL_VBLANKS 1790u
#define HLE_ND_SEQ_NIBBLES 8u
#define HLE_ND_OUTCOME_COMPLETE 0u
#define HLE_ND_OUTCOME_TIMEOUT 1u
#define HLE_ND_OUTCOME_INIT_REFUSED 2u
#define HLE_ND_ABSENT 0x80010002u /* sceIoGetstat: no such file or directory */
#define HLE_ND_SKIP_PRESENT 1u
#define HLE_ND_SKIP_STUCK 2u
#define HLE_ND_SKIP_SETUP 3u
#define HLE_ND_BASE_WORDS 11u
#define HLE_ND_LOAD_WORDS 15u
#define HLE_ND_SIZES_WORDS 24u
#define HLE_ND_LIST_WORDS 22u
#define HLE_ND_FILES_WORDS 24u
#define HLE_ND_ERASE_WORDS 13u
#define HLE_ND_GETSIZE_WORDS 19u
#define HLE_ND_SAVE_WORDS 14u
#define HLE_ND_PRECHECK_WORDS 4u
#define HLE_ND_SETUP_WORDS 5u
#define HLE_ND_NOSFO_CLEANUP_WORDS 3u
#define HLE_ND_DATA_CLEANUP_WORDS 8u
#define HLE_ND_DATA_BYTES 1024u
#define HLE_ND_FILE_BYTES 16u
#define HLE_ND_LIST_ENTRIES 4u
#define HLE_ND_ID_ENTRY_BYTES 72u
#define HLE_ND_ID_NAME_OFFSET 52u
#define HLE_ND_FILE_ENTRY_BYTES 80u
#define HLE_ND_FILE_SIZE_OFFSET 8u
#define HLE_ND_SIZE_INFO_WORDS 15u
#define HLE_ND_SIZE_ENTRY_BYTES 24u
#define HLE_ND_SECURE_FITS_BYTES 0x2000ull
#define HLE_ND_ROOT_READS 4096u
#define HLE_ND_CLEAN_READS 16u
#define HLE_ND_CLEAN_FILES 8u
#define HLE_ND_NAME_BYTES 32u
#define HLE_ND_FILL 0xA5u
#define HLE_ND_GAME "NKPROBE01"
#define HLE_ND_ROOT "ms0:/PSP/SAVEDATA"
#define HLE_ND_NODIR_DIR HLE_ND_ROOT "/" HLE_ND_GAME "NODIR"
#define HLE_ND_NOSFO_DIR HLE_ND_ROOT "/" HLE_ND_GAME "NOSFO"
#define HLE_ND_DATA_DIR HLE_ND_ROOT "/" HLE_ND_GAME "DATA"
#define HLE_ND_NOSFO_FILE HLE_ND_NOSFO_DIR "/DATA.BIN"
#define HLE_ND_DATA_FILE "DATA.BIN"
#define HLE_ND_MISSING_FILE "NOFILE.BIN"

enum { HLE_ND_NODIR = 0, HLE_ND_NOSFO = 1, HLE_ND_DATA = 2 };

_Static_assert(PSP_UTILITY_SAVEDATA_AUTOLOAD == 0 && PSP_UTILITY_SAVEDATA_AUTOSAVE == 1 &&
               PSP_UTILITY_SAVEDATA_LOAD == 2 && SCE_UTILITY_SAVEDATA_SIZES == 8 &&
               SCE_UTILITY_SAVEDATA_AUTODELETE == 9 && SCE_UTILITY_SAVEDATA_DELETE == 10 &&
               SCE_UTILITY_SAVEDATA_LIST == 11 && SCE_UTILITY_SAVEDATA_FILES == 12 &&
               SCE_UTILITY_SAVEDATA_READDATASECURE == 15 && SCE_UTILITY_SAVEDATA_READDATA == 16 &&
               SCE_UTILITY_SAVEDATA_ERASESECURE == 19 && SCE_UTILITY_SAVEDATA_ERASE == 20 &&
               SCE_UTILITY_SAVEDATA_DELETEDATA == 21 && SCE_UTILITY_SAVEDATA_GETSIZE == 22,
               "the savedata mode numbers src/rt/savedata.c uses");
_Static_assert(offsetof(SceUtilitySavedataParam, mode) == 0x30u &&
               offsetof(SceUtilitySavedataParam, bind) == 0x34u &&
               offsetof(SceUtilitySavedataParam, overwrite) == 0x38u &&
               offsetof(SceUtilitySavedataParam, gameName) == 0x3cu &&
               offsetof(SceUtilitySavedataParam, saveName) == 0x4cu &&
               offsetof(SceUtilitySavedataParam, saveNameList) == 0x60u &&
               offsetof(SceUtilitySavedataParam, fileName) == 0x64u &&
               offsetof(SceUtilitySavedataParam, dataBuf) == 0x74u &&
               offsetof(SceUtilitySavedataParam, dataBufSize) == 0x78u &&
               offsetof(SceUtilitySavedataParam, dataSize) == 0x7cu &&
               offsetof(SceUtilitySavedataParam, sfoParam) == 0x80u &&
               offsetof(SceUtilitySavedataParam, msFree) == 0x5d0u &&
               offsetof(SceUtilitySavedataParam, msData) == 0x5d4u &&
               offsetof(SceUtilitySavedataParam, utilityData) == 0x5d8u &&
               offsetof(SceUtilitySavedataParam, key) == 0x5dcu &&
               offsetof(SceUtilitySavedataParam, idList) == 0x5f4u &&
               offsetof(SceUtilitySavedataParam, fileList) == 0x5f8u &&
               offsetof(SceUtilitySavedataParam, sizeInfo) == 0x5fcu &&
               sizeof(SceUtilitySavedataParam) == HLE_ND_PARAM_BYTES,
               "the SDP_* offsets of src/rt/savedata.c");
_Static_assert(sizeof(SceUtilitySavedataIdListEntry) == HLE_ND_ID_ENTRY_BYTES &&
               offsetof(SceUtilitySavedataIdListEntry, name) == HLE_ND_ID_NAME_OFFSET &&
               sizeof(SceUtilitySavedataFileListEntry) == HLE_ND_FILE_ENTRY_BYTES &&
               offsetof(SceUtilitySavedataFileListEntry, st_size) == HLE_ND_FILE_SIZE_OFFSET &&
               sizeof(SceUtilitySavedataIdListInfo) == 12u &&
               sizeof(SceUtilitySavedataFileListInfo) == 36u &&
               sizeof(SceUtilitySavedataMsFreeInfo) == 20u &&
               sizeof(SceUtilitySavedataMsDataInfo) == 64u &&
               sizeof(SceUtilitySavedataUsedDataInfo) == 28u &&
               sizeof(PspUtilitySavedataSizeInfo) == HLE_ND_SIZE_INFO_WORDS * 4u &&
               sizeof(PspUtilitySavedataSizeEntry) == HLE_ND_SIZE_ENTRY_BYTES,
               "the list and size structures src/rt/savedata.c reads and writes");
_Static_assert(HLE_ND_SIZES_WORDS <= HLE_MAX_WORDS && HLE_ND_FILES_WORDS <= HLE_MAX_WORDS,
               "a record fits the writer");

static const char *const k_hle_nd_save[3] = {"NODIR", "NOSFO", "DATA"};
static const char *const k_hle_nd_full[3] = {"NKPROBE01NODIR", "NKPROBE01NOSFO", "NKPROBE01DATA"};
static const char *const k_hle_nd_dir[3] = {HLE_ND_NODIR_DIR, HLE_ND_NOSFO_DIR, HLE_ND_DATA_DIR};
static const char *const k_hle_nd_data_path[3] = {
    HLE_ND_NODIR_DIR "/DATA.BIN", HLE_ND_NOSFO_DIR "/DATA.BIN", HLE_ND_DATA_DIR "/DATA.BIN",
};
/* The synthetic key is 16 characters of probe-owned ASCII text, not a real key. */
#define HLE_ND_KEY_BYTES 16u
static const char k_hle_nd_key[HLE_ND_KEY_BYTES + 1u] = "NKPROBE01KEY0001";
/* State B's own file: "NKPROBE01NOSFO" and two NULs. */
static const uint8_t k_hle_nd_nosfo_bytes[HLE_ND_FILE_BYTES] = {
    0x4e, 0x4b, 0x50, 0x52, 0x4f, 0x42, 0x45, 0x30, 0x31, 0x4e, 0x4f, 0x53, 0x46, 0x4f, 0x00, 0x00,
};

static uint8_t s_nd_param[HLE_ND_PARAM_BYTES] __attribute__((aligned(64)));
static uint8_t s_nd_data[HLE_ND_DATA_BYTES] __attribute__((aligned(64)));
static uint8_t s_nd_read[HLE_ND_DATA_BYTES] __attribute__((aligned(64)));
static uint32_t s_nd_id_info[3] __attribute__((aligned(64)));
static uint8_t s_nd_ids[HLE_ND_LIST_ENTRIES * HLE_ND_ID_ENTRY_BYTES] __attribute__((aligned(64)));
static uint32_t s_nd_file_info[9] __attribute__((aligned(64)));
static uint8_t s_nd_files[3][HLE_ND_LIST_ENTRIES * HLE_ND_FILE_ENTRY_BYTES]
    __attribute__((aligned(64)));
static uint32_t s_nd_ms_free[5] __attribute__((aligned(64)));
static uint8_t s_nd_ms_data[64] __attribute__((aligned(64)));
static uint32_t s_nd_used[7] __attribute__((aligned(64)));
static uint32_t s_nd_size_info[HLE_ND_SIZE_INFO_WORDS] __attribute__((aligned(64)));
static uint8_t s_nd_size_entry[HLE_ND_SIZE_ENTRY_BYTES] __attribute__((aligned(64)));
static char s_nd_name_list[2][20] __attribute__((aligned(64)));
static SceIoDirent s_nd_dirent;
static char s_nd_names[HLE_ND_CLEAN_FILES][HLE_ND_NAME_BYTES];
static char s_nd_path[sizeof(HLE_ND_DATA_DIR) + 1u + HLE_ND_NAME_BYTES];
static uint32_t s_nd_skip;
static uint32_t s_nd_stuck;
static uint32_t s_nd_nosfo_made;
static uint32_t s_nd_bad;

static void hle_nd_put32(uint32_t offset, uint32_t value)
{
    memcpy(s_nd_param + offset, &value, sizeof(value));
}

static uint32_t hle_nd_get32(uint32_t offset)
{
    uint32_t value;
    memcpy(&value, s_nd_param + offset, sizeof(value));
    return value;
}

/* A NUL-terminated text into a field of `field` bytes, cleared first; every text here is
   shorter than its field. */
static void hle_nd_put_text(uint32_t offset, uint32_t field, const char *text)
{
    memset(s_nd_param + offset, 0, field);
    memcpy(s_nd_param + offset, text, strlen(text) + 1u);
}

static uint32_t hle_nd_word(const uint8_t *buf, uint32_t offset)
{
    uint32_t value;
    memcpy(&value, buf + offset, sizeof(value));
    return value;
}

static uint32_t hle_nd_changed(const uint8_t *buf, uint32_t bytes)
{
    uint32_t changed = 0;
    for (uint32_t i = 0; i < bytes; i++) {
        changed += buf[i] != HLE_ND_FILL;
    }
    return changed;
}

static void hle_nd_fill_words(uint32_t *out, uint32_t count)
{
    for (uint32_t i = 0; i < count; i++) {
        out[i] = HLE_SENTINEL;
    }
}

static uint32_t hle_nd_ptr(const void *p)
{
    return (uint32_t)(uintptr_t)p;
}

/* sceIoGetstat's return for one path; the step names the cell. */
static uint32_t hle_nd_stat(const char *step, const char *path)
{
    SceIoStat st;
    memset(&st, 0, sizeof(st));
    hle_step(step);
    return (uint32_t)sceIoGetstat(path, &st);
}

/* 0 when a dialog cell for `save` may run, else its SKIP reason. */
static uint32_t hle_nd_reason(uint32_t save)
{
    if (s_nd_skip) {
        return HLE_ND_SKIP_PRESENT;
    }
    if (s_nd_stuck) {
        return HLE_ND_SKIP_STUCK;
    }
    if (save == HLE_ND_NOSFO && !s_nd_nosfo_made) {
        return HLE_ND_SKIP_SETUP;
    }
    return 0u;
}

/* The block every cell starts from, at the offsets src/rt/savedata.c reads (SDP_*): the
   probe's game and save name, DATA.BIN as fileName, no data buffer, the synthetic key, and
   the common result, bind and dataSize words preset to HLE_SENTINEL. */
static void hle_nd_param(uint32_t mode, uint32_t save)
{
    memset(s_nd_param, 0, sizeof(s_nd_param));
    hle_nd_put32(0x00u, HLE_ND_PARAM_BYTES); /* common size */
    hle_nd_put32(0x04u, 1u);                 /* language: English */
    hle_nd_put32(0x08u, 1u);                 /* buttonSwap: cross accepts */
    hle_nd_put32(0x0cu, 17u);                /* graphics thread priority */
    hle_nd_put32(0x10u, 19u);                /* access thread priority */
    hle_nd_put32(0x14u, 18u);                /* font thread priority */
    hle_nd_put32(0x18u, 16u);                /* sound thread priority */
    hle_nd_put32(0x1cu, HLE_SENTINEL);       /* common result */
    hle_nd_put32(0x30u, mode);
    hle_nd_put32(0x34u, HLE_SENTINEL);       /* bind */
    hle_nd_put_text(0x3cu, 13u, HLE_ND_GAME);
    hle_nd_put_text(0x4cu, 20u, k_hle_nd_save[save]);
    hle_nd_put_text(0x64u, 13u, HLE_ND_DATA_FILE);
    hle_nd_put32(0x7cu, HLE_SENTINEL);       /* dataSize */
    memcpy(s_nd_param + 0x5dcu, k_hle_nd_key, HLE_ND_KEY_BYTES);
}

static uint32_t hle_nd_nibble(int status)
{
    return (status >= 0 && status <= 4) ? (uint32_t)status : 0xEu;
}

/* One dialog on the block hle_nd_param built; out1-out7 of the record. */
static int hle_nd_run(const char *step, uint32_t polls, uint32_t *w)
{
    int accepted = 0;
    int shutdown_called = 0;
    int last = 0;
    w[1] = 0u;
    w[2] = 0u;
    w[3] = 0u;
    w[5] = HLE_SENTINEL;
    w[7] = 0u;
    hle_step(step);
    const int init = sceUtilitySavedataInitStart((SceUtilitySavedataParam *)(void *)s_nd_param);
    uint32_t outcome = init >= 0 ? HLE_ND_OUTCOME_TIMEOUT : HLE_ND_OUTCOME_INIT_REFUSED;
    const uint32_t bound = init >= 0 ? polls : 1u;
    for (uint32_t i = 0; i < bound; i++) {
        const int status = sceUtilitySavedataGetStatus();
        w[3]++;
        w[6] = (uint32_t)status;
        if (i == 0 || status != last) {
            if (w[2] < HLE_ND_SEQ_NIBBLES) {
                w[1] = (w[1] << 4) | hle_nd_nibble(status);
            }
            w[2]++;
            last = status;
        }
        if (init < 0) {
            break;
        }
        if (status == HLE_ND_STATUS_VISIBLE) {
            sceUtilitySavedataUpdate(1);
            w[7]++;
        } else if (status == HLE_ND_STATUS_QUIT && !shutdown_called) {
            const int rc = sceUtilitySavedataShutdownStart();
            w[5] = (uint32_t)rc;
            shutdown_called = 1;
            accepted = rc >= 0;
        } else if (status == HLE_ND_STATUS_NONE && accepted) {
            outcome = HLE_ND_OUTCOME_COMPLETE;
            break;
        }
        (void)sceDisplayWaitVblankStart();
    }
    if (outcome == HLE_ND_OUTCOME_TIMEOUT) {
        /* No later cell makes a savedata call. A dialog still VISIBLE gets one ShutdownStart. */
        s_nd_stuck = 1u;
        if (last == HLE_ND_STATUS_VISIBLE && !shutdown_called) {
            hle_step(step);
            w[5] = (uint32_t)sceUtilitySavedataShutdownStart();
        }
    }
    w[4] = outcome;
    return init;
}

/* The 11 words every dialog record starts with; returns InitStart's return. */
static int hle_nd_dialog(const char *case_id, uint32_t save, uint32_t polls, uint32_t *out)
{
    out[9] = hle_nd_stat(case_id, k_hle_nd_dir[save]);
    const int init = hle_nd_run(case_id, polls, out);
    out[0] = hle_nd_get32(0x1cu);
    out[8] = hle_nd_get32(0x34u);
    out[10] = hle_nd_stat(case_id, k_hle_nd_dir[save]);
    if (save == HLE_ND_NODIR && out[10] != HLE_ND_ABSENT) {
        s_nd_bad++;
    }
    return init;
}

/* AUTOLOAD, READDATASECURE, READDATA and LOAD into the 0xA5-filled 1 KiB read buffer. */
static void hle_nd_load_cell(const char *case_id, uint32_t mode, uint32_t save, uint32_t polls)
{
    uint32_t out[HLE_ND_LOAD_WORDS];
    hle_nd_fill_words(out, HLE_ND_LOAD_WORDS);
    const uint32_t reason = hle_nd_reason(save);
    if (reason) {
        hle_record(case_id, "SKIP", reason, out, HLE_ND_LOAD_WORDS);
        return;
    }
    hle_nd_param(mode, save);
    memset(s_nd_read, HLE_ND_FILL, sizeof(s_nd_read));
    hle_nd_put32(0x74u, hle_nd_ptr(s_nd_read));
    hle_nd_put32(0x78u, HLE_ND_DATA_BYTES);
    hle_nd_put32(0x80u, HLE_SENTINEL); /* sfoParam title: an output of the load modes */
    const int init = hle_nd_dialog(case_id, save, polls, out);
    out[11] = hle_nd_get32(0x7cu);
    out[12] = hle_nd_changed(s_nd_read, HLE_ND_DATA_BYTES);
    out[13] = memcmp(s_nd_read, s_nd_data, HLE_ND_DATA_BYTES) == 0 ? 1u : 0u;
    out[14] = hle_nd_get32(0x80u);
    hle_record(case_id, "PASS", (uint32_t)init, out, HLE_ND_LOAD_WORDS);
}

/* SIZES with all three output blocks; msData names this cell's save. */
static void hle_nd_sizes_cell(const char *case_id, uint32_t save)
{
    uint32_t out[HLE_ND_SIZES_WORDS];
    hle_nd_fill_words(out, HLE_ND_SIZES_WORDS);
    const uint32_t reason = hle_nd_reason(save);
    if (reason) {
        hle_record(case_id, "SKIP", reason, out, HLE_ND_SIZES_WORDS);
        return;
    }
    hle_nd_param(SCE_UTILITY_SAVEDATA_SIZES, save);
    hle_nd_put32(0x74u, hle_nd_ptr(s_nd_data));
    hle_nd_put32(0x78u, HLE_ND_DATA_BYTES);
    hle_nd_put32(0x7cu, HLE_ND_DATA_BYTES);
    hle_nd_fill_words(s_nd_ms_free, 5u);
    hle_nd_fill_words(s_nd_used, 7u);
    memset(s_nd_ms_data, HLE_ND_FILL, sizeof(s_nd_ms_data));
    memset(s_nd_ms_data, 0, 36u);
    memcpy(s_nd_ms_data, HLE_ND_GAME, sizeof(HLE_ND_GAME));
    memcpy(s_nd_ms_data + 16u, k_hle_nd_save[save], strlen(k_hle_nd_save[save]) + 1u);
    hle_nd_put32(0x5d0u, hle_nd_ptr(s_nd_ms_free));
    hle_nd_put32(0x5d4u, hle_nd_ptr(s_nd_ms_data));
    hle_nd_put32(0x5d8u, hle_nd_ptr(s_nd_used));
    const int init = hle_nd_dialog(case_id, save, HLE_ND_POLL_VBLANKS, out);
    out[11] = s_nd_ms_free[0];
    out[12] = s_nd_ms_free[1];
    out[13] = s_nd_ms_free[2];
    for (uint32_t i = 0; i < 7u; i++) {
        out[14u + i] = hle_nd_word(s_nd_ms_data, 36u + 4u * i);
    }
    out[21] = s_nd_used[0];
    out[22] = s_nd_used[1];
    out[23] = s_nd_used[4];
    hle_record(case_id, "PASS", (uint32_t)init, out, HLE_ND_SIZES_WORDS);
}

static uint32_t hle_nd_name_class(const uint8_t *name)
{
    if (hle_nd_word(name, 0u) == HLE_SENTINEL) {
        return HLE_SENTINEL;
    }
    if (memchr(name, 0, 20u) == NULL) {
        return 0xEu;
    }
    for (uint32_t i = 0; i < 3u; i++) {
        if (strcmp((const char *)name, k_hle_nd_save[i]) == 0) {
            return i + 1u;
        }
        if (strcmp((const char *)name, k_hle_nd_full[i]) == 0) {
            return i + 0x11u;
        }
    }
    return 0u;
}

/* LIST: saveName "<>" and a saveNameList of one "<>" entry, the wildcard form
   src/rt/savedata.c reads (resolve_save, savedata.c:2730-2779); four sentinel-filled entries. */
static void hle_nd_list_cell(const char *case_id, uint32_t save)
{
    uint32_t out[HLE_ND_LIST_WORDS];
    hle_nd_fill_words(out, HLE_ND_LIST_WORDS);
    const uint32_t reason = hle_nd_reason(save);
    if (reason) {
        hle_record(case_id, "SKIP", reason, out, HLE_ND_LIST_WORDS);
        return;
    }
    hle_nd_param(SCE_UTILITY_SAVEDATA_LIST, save);
    hle_nd_put_text(0x4cu, 20u, "<>");
    memset(s_nd_name_list, 0, sizeof(s_nd_name_list));
    memcpy(s_nd_name_list[0], "<>", sizeof("<>"));
    hle_nd_put32(0x60u, hle_nd_ptr(s_nd_name_list));
    memset(s_nd_ids, HLE_ND_FILL, sizeof(s_nd_ids));
    s_nd_id_info[0] = HLE_ND_LIST_ENTRIES;
    s_nd_id_info[1] = HLE_SENTINEL;
    s_nd_id_info[2] = hle_nd_ptr(s_nd_ids);
    hle_nd_put32(0x5f4u, hle_nd_ptr(s_nd_id_info));
    const int init = hle_nd_dialog(case_id, save, HLE_ND_POLL_VBLANKS, out);
    out[11] = s_nd_id_info[1];
    out[12] = s_nd_id_info[2] == hle_nd_ptr(s_nd_ids) ? 1u : 0u;
    out[13] = hle_nd_changed(s_nd_ids, (uint32_t)sizeof(s_nd_ids));
    for (uint32_t i = 0; i < HLE_ND_LIST_ENTRIES; i++) {
        const uint8_t *entry = s_nd_ids + i * HLE_ND_ID_ENTRY_BYTES;
        out[14u + i] = hle_nd_word(entry, 0u);
        out[18u + i] = hle_nd_name_class(entry + HLE_ND_ID_NAME_OFFSET);
    }
    hle_record(case_id, "PASS", (uint32_t)init, out, HLE_ND_LIST_WORDS);
}

/* FILES: room for four entries in each list, every entry sentinel-filled. */
static void hle_nd_files_cell(const char *case_id, uint32_t save)
{
    uint32_t out[HLE_ND_FILES_WORDS];
    hle_nd_fill_words(out, HLE_ND_FILES_WORDS);
    const uint32_t reason = hle_nd_reason(save);
    if (reason) {
        hle_record(case_id, "SKIP", reason, out, HLE_ND_FILES_WORDS);
        return;
    }
    hle_nd_param(SCE_UTILITY_SAVEDATA_FILES, save);
    memset(s_nd_files, HLE_ND_FILL, sizeof(s_nd_files));
    for (uint32_t l = 0; l < 3u; l++) {
        s_nd_file_info[l] = HLE_ND_LIST_ENTRIES;
        s_nd_file_info[3u + l] = HLE_SENTINEL;
        s_nd_file_info[6u + l] = hle_nd_ptr(s_nd_files[l]);
    }
    hle_nd_put32(0x5f8u, hle_nd_ptr(s_nd_file_info));
    const int init = hle_nd_dialog(case_id, save, HLE_ND_POLL_VBLANKS, out);
    out[14] = 0u;
    for (uint32_t l = 0; l < 3u; l++) {
        out[11u + l] = s_nd_file_info[3u + l];
        if (s_nd_file_info[6u + l] == hle_nd_ptr(s_nd_files[l])) {
            out[14] |= 1u << l;
        }
        out[15u + l] = hle_nd_changed(s_nd_files[l], (uint32_t)sizeof(s_nd_files[l]));
        out[18u + l] = hle_nd_word(s_nd_files[l], 0u);
        out[21u + l] = hle_nd_word(s_nd_files[l], HLE_ND_FILE_SIZE_OFFSET);
    }
    hle_record(case_id, "PASS", (uint32_t)init, out, HLE_ND_FILES_WORDS);
}

/* ERASESECURE, ERASE, DELETEDATA, AUTODELETE and DELETE; `file` is the fileName. */
static void hle_nd_erase_cell(const char *case_id, uint32_t mode, uint32_t save, const char *file,
                              uint32_t polls)
{
    uint32_t out[HLE_ND_ERASE_WORDS];
    hle_nd_fill_words(out, HLE_ND_ERASE_WORDS);
    const uint32_t reason = hle_nd_reason(save);
    if (reason) {
        hle_record(case_id, "SKIP", reason, out, HLE_ND_ERASE_WORDS);
        return;
    }
    hle_nd_param(mode, save);
    hle_nd_put_text(0x64u, 13u, file);
    const int init = hle_nd_dialog(case_id, save, polls, out);
    out[11] = hle_nd_get32(0x7cu);
    out[12] = hle_nd_stat(case_id, k_hle_nd_data_path[save]);
    hle_record(case_id, "PASS", (uint32_t)init, out, HLE_ND_ERASE_WORDS);
}

/* GETSIZE as in getsize-missing-secure (one 0x2000-byte secure entry), the control. */
static void hle_nd_getsize_cell(const char *case_id, uint32_t save)
{
    uint32_t out[HLE_ND_GETSIZE_WORDS];
    hle_nd_fill_words(out, HLE_ND_GETSIZE_WORDS);
    const uint32_t reason = hle_nd_reason(save);
    if (reason) {
        hle_record(case_id, "SKIP", reason, out, HLE_ND_GETSIZE_WORDS);
        return;
    }
    hle_nd_param(SCE_UTILITY_SAVEDATA_GETSIZE, save);
    const uint64_t secure_bytes = HLE_ND_SECURE_FITS_BYTES;
    memset(s_nd_size_entry, 0, sizeof(s_nd_size_entry));
    memcpy(s_nd_size_entry, &secure_bytes, sizeof(secure_bytes));
    memcpy(s_nd_size_entry + 8u, HLE_ND_DATA_FILE, sizeof(HLE_ND_DATA_FILE));
    hle_nd_fill_words(s_nd_size_info, HLE_ND_SIZE_INFO_WORDS);
    s_nd_size_info[0] = 1u;
    s_nd_size_info[1] = 0u;
    s_nd_size_info[2] = hle_nd_ptr(s_nd_size_entry);
    s_nd_size_info[3] = 0u;
    hle_nd_put32(0x5fcu, hle_nd_ptr(s_nd_size_info));
    const int init = hle_nd_dialog(case_id, save, HLE_ND_POLL_VBLANKS, out);
    out[11] = s_nd_size_info[4];
    out[12] = s_nd_size_info[5];
    out[13] = s_nd_size_info[6];
    out[14] = s_nd_size_info[7];
    out[15] = s_nd_size_info[9];
    out[16] = s_nd_size_info[10];
    out[17] = s_nd_size_info[12];
    out[18] = s_nd_size_info[13];
    hle_record(case_id, "PASS", (uint32_t)init, out, HLE_ND_GETSIZE_WORDS);
}

/* AUTOSAVE of NKPROBE01DATA: 1 KiB of probe pattern bytes, SFO strings "NK probe", no icons. */
static void hle_nd_save_cell(const char *case_id)
{
    uint32_t out[HLE_ND_SAVE_WORDS];
    hle_nd_fill_words(out, HLE_ND_SAVE_WORDS);
    const uint32_t reason = hle_nd_reason(HLE_ND_DATA);
    if (reason) {
        hle_record(case_id, "SKIP", reason, out, HLE_ND_SAVE_WORDS);
        return;
    }
    hle_nd_param(PSP_UTILITY_SAVEDATA_AUTOSAVE, HLE_ND_DATA);
    hle_nd_put32(0x38u, 1u); /* overwrite */
    hle_nd_put32(0x74u, hle_nd_ptr(s_nd_data));
    hle_nd_put32(0x78u, HLE_ND_DATA_BYTES);
    hle_nd_put32(0x7cu, HLE_ND_DATA_BYTES);
    hle_nd_put_text(0x80u, 0x80u, "NK probe");  /* sfoParam title */
    hle_nd_put_text(0x100u, 0x80u, "NK probe"); /* sfoParam savedataTitle */
    hle_nd_put_text(0x180u, 0x400u, "NK probe"); /* sfoParam detail */
    const int init = hle_nd_dialog(case_id, HLE_ND_DATA, HLE_ND_POLL_VBLANKS, out);
    out[11] = hle_nd_get32(0x7cu);
    out[12] = hle_nd_stat(case_id, HLE_ND_DATA_DIR "/DATA.BIN");
    out[13] = hle_nd_stat(case_id, HLE_ND_DATA_DIR "/PARAM.SFO");
    hle_record(case_id, "PASS", (uint32_t)init, out, HLE_ND_SAVE_WORDS);
}

static int hle_nd_is_probe_name(const char *name)
{
    static const char prefix[] = HLE_ND_GAME;
    for (uint32_t i = 0; i + 1u < sizeof(prefix); i++) {
        char c = name[i];
        if (c >= 'a' && c <= 'z') {
            c = (char)(c - 'a' + 'A');
        }
        if (c != prefix[i]) {
            return 0;
        }
    }
    return 1;
}

/* Lists ms0:/PSP/SAVEDATA to its end (at most HLE_ND_ROOT_READS entries). Only a count of
   NKPROBE01* names is kept; no name is recorded. out0 the Dopen return, out1 the NKPROBE01*
   entries, out2 1 when the listing reached its end, out3 the Dclose return. */
static void hle_nd_precheck(void)
{
    uint32_t out[HLE_ND_PRECHECK_WORDS];
    uint32_t matches = 0;
    uint32_t complete = 0;
    hle_step("nodata-precheck");
    const SceUID dfd = sceIoDopen(HLE_ND_ROOT);
    out[3] = HLE_SENTINEL;
    if (dfd >= 0) {
        hle_step("nodata-precheck-dread");
        for (uint32_t i = 0; i < HLE_ND_ROOT_READS; i++) {
            memset(&s_nd_dirent, 0, sizeof(s_nd_dirent));
            const int got = sceIoDread(dfd, &s_nd_dirent);
            if (got <= 0) {
                complete = got == 0 ? 1u : 0u;
                break;
            }
            if (hle_nd_is_probe_name(s_nd_dirent.d_name)) {
                matches++;
            }
        }
        hle_step("nodata-precheck-dclose");
        out[3] = (uint32_t)sceIoDclose(dfd);
    }
    out[0] = (uint32_t)dfd;
    out[1] = matches;
    out[2] = complete;
    s_nd_skip = (dfd < 0 || !complete || matches) ? HLE_ND_SKIP_PRESENT : 0u;
    hle_record("nodata-precheck", "PASS", s_nd_skip, out, HLE_ND_PRECHECK_WORDS);
}

/* State B: the probe makes NKPROBE01NOSFO and writes its own 16-byte DATA.BIN there. out0 the
   Mkdir return, out1 the Open return, out2 the Write return, out3 the Close return, out4
   sceIoGetstat of the directory. */
static void hle_nd_nosfo_setup(void)
{
    uint32_t out[HLE_ND_SETUP_WORDS];
    hle_nd_fill_words(out, HLE_ND_SETUP_WORDS);
    if (s_nd_skip) {
        hle_record("nosfo-setup", "SKIP", HLE_ND_SKIP_PRESENT, out, HLE_ND_SETUP_WORDS);
        return;
    }
    hle_step("nosfo-setup");
    const int made = sceIoMkdir(HLE_ND_NOSFO_DIR, 0777);
    out[0] = (uint32_t)made;
    if (made >= 0) {
        s_nd_nosfo_made = 1u;
        hle_step("nosfo-setup-file");
        const SceUID fd = sceIoOpen(HLE_ND_NOSFO_FILE, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
        out[1] = (uint32_t)fd;
        if (fd >= 0) {
            out[2] = (uint32_t)sceIoWrite(fd, k_hle_nd_nosfo_bytes, HLE_ND_FILE_BYTES);
            out[3] = (uint32_t)sceIoClose(fd);
        }
    }
    out[4] = hle_nd_stat("nosfo-setup-stat", HLE_ND_NOSFO_DIR);
    hle_record("nosfo-setup", "PASS", (uint32_t)made, out, HLE_ND_SETUP_WORDS);
}

/* Removes what state B made: its own file and the directory. out0 the Remove return, out1 the
   Rmdir return, out2 sceIoGetstat of the directory afterwards (the result too). */
static void hle_nd_nosfo_cleanup(void)
{
    uint32_t out[HLE_ND_NOSFO_CLEANUP_WORDS];
    hle_nd_fill_words(out, HLE_ND_NOSFO_CLEANUP_WORDS);
    if (!s_nd_nosfo_made) {
        hle_record("nosfo-cleanup", "SKIP", s_nd_skip ? HLE_ND_SKIP_PRESENT : HLE_ND_SKIP_SETUP,
                   out, HLE_ND_NOSFO_CLEANUP_WORDS);
        return;
    }
    hle_step("nosfo-cleanup");
    out[0] = (uint32_t)sceIoRemove(HLE_ND_NOSFO_FILE);
    hle_step("nosfo-cleanup-rmdir");
    out[1] = (uint32_t)sceIoRmdir(HLE_ND_NOSFO_DIR);
    out[2] = hle_nd_stat("nosfo-cleanup-stat", HLE_ND_NOSFO_DIR);
    if (out[2] != HLE_ND_ABSENT) {
        s_nd_bad++;
    }
    hle_record("nosfo-cleanup", "PASS", out[2], out, HLE_ND_NOSFO_CLEANUP_WORDS);
}

/* s_nd_path = HLE_ND_DATA_DIR "/" name; a kept name is shorter than HLE_ND_NAME_BYTES. */
static void hle_nd_data_path(const char *name)
{
    const uint32_t dir = (uint32_t)sizeof(HLE_ND_DATA_DIR) - 1u;
    const uint32_t len = (uint32_t)strlen(name);
    memcpy(s_nd_path, HLE_ND_DATA_DIR, dir);
    s_nd_path[dir] = '/';
    memcpy(s_nd_path + dir + 1u, name, len + 1u);
}

/* After AUTODELETE: when NKPROBE01DATA is still there, remove each regular file in that one
   directory and then the directory. out0 sceIoGetstat of the directory after AUTODELETE, out1
   the Dopen return (HLE_SENTINEL when not needed), out2 the regular files found, out3 those
   removed, out4 other entries, out5 the Dclose return, out6 the Rmdir return, out7 sceIoGetstat
   of the directory at the end (the result too). */
static void hle_nd_data_cleanup(void)
{
    uint32_t out[HLE_ND_DATA_CLEANUP_WORDS];
    hle_nd_fill_words(out, HLE_ND_DATA_CLEANUP_WORDS);
    if (s_nd_skip) {
        hle_record("data-cleanup", "SKIP", HLE_ND_SKIP_PRESENT, out, HLE_ND_DATA_CLEANUP_WORDS);
        return;
    }
    uint32_t files = 0;
    uint32_t removed = 0;
    uint32_t other = 0;
    out[0] = hle_nd_stat("data-cleanup", HLE_ND_DATA_DIR);
    if (out[0] != HLE_ND_ABSENT) {
        hle_step("data-cleanup-dopen");
        const SceUID dfd = sceIoDopen(HLE_ND_DATA_DIR);
        out[1] = (uint32_t)dfd;
        if (dfd >= 0) {
            hle_step("data-cleanup-dread");
            for (uint32_t i = 0; i < HLE_ND_CLEAN_READS; i++) {
                memset(&s_nd_dirent, 0, sizeof(s_nd_dirent));
                if (sceIoDread(dfd, &s_nd_dirent) <= 0) {
                    break;
                }
                const char *name = s_nd_dirent.d_name;
                if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
                    continue;
                }
                uint32_t len = 0;
                for (; len < HLE_ND_NAME_BYTES && name[len] != '\0'; len++) {
                }
                if (FIO_S_ISREG(s_nd_dirent.d_stat.st_mode) && files < HLE_ND_CLEAN_FILES &&
                    len > 0u && len < HLE_ND_NAME_BYTES && strchr(name, '/') == NULL) {
                    memcpy(s_nd_names[files], name, len + 1u);
                    files++;
                } else {
                    other++;
                }
            }
            hle_step("data-cleanup-dclose");
            out[5] = (uint32_t)sceIoDclose(dfd);
            for (uint32_t f = 0; f < files; f++) {
                hle_nd_data_path(s_nd_names[f]);
                hle_step("data-cleanup-remove");
                if (sceIoRemove(s_nd_path) >= 0) {
                    removed++;
                }
            }
            hle_step("data-cleanup-rmdir");
            out[6] = (uint32_t)sceIoRmdir(HLE_ND_DATA_DIR);
        }
    }
    out[2] = files;
    out[3] = removed;
    out[4] = other;
    out[7] = hle_nd_stat("data-cleanup-verify", HLE_ND_DATA_DIR);
    if (out[7] != HLE_ND_ABSENT) {
        s_nd_bad++;
    }
    hle_record("data-cleanup", "PASS", out[7], out, HLE_ND_DATA_CLEANUP_WORDS);
}

static int hle_run(void)
{
    for (uint32_t i = 0; i < HLE_ND_DATA_BYTES; i++) {
        s_nd_data[i] = (uint8_t)(i * 7u + 0x4eu);
    }
    hle_nd_precheck();
    /* State A: no directory. */
    hle_nd_load_cell("nodir-autoload", PSP_UTILITY_SAVEDATA_AUTOLOAD, HLE_ND_NODIR,
                     HLE_ND_POLL_VBLANKS);
    hle_nd_sizes_cell("nodir-sizes", HLE_ND_NODIR);
    hle_nd_list_cell("nodir-list", HLE_ND_NODIR);
    hle_nd_files_cell("nodir-files", HLE_ND_NODIR);
    hle_nd_load_cell("nodir-readsecure", SCE_UTILITY_SAVEDATA_READDATASECURE, HLE_ND_NODIR,
                     HLE_ND_POLL_VBLANKS);
    hle_nd_load_cell("nodir-read", SCE_UTILITY_SAVEDATA_READDATA, HLE_ND_NODIR,
                     HLE_ND_POLL_VBLANKS);
    hle_nd_erase_cell("nodir-erasesecure", SCE_UTILITY_SAVEDATA_ERASESECURE, HLE_ND_NODIR,
                      HLE_ND_DATA_FILE, HLE_ND_POLL_VBLANKS);
    hle_nd_erase_cell("nodir-erase", SCE_UTILITY_SAVEDATA_ERASE, HLE_ND_NODIR, HLE_ND_DATA_FILE,
                      HLE_ND_POLL_VBLANKS);
    hle_nd_erase_cell("nodir-deletedata", SCE_UTILITY_SAVEDATA_DELETEDATA, HLE_ND_NODIR,
                      HLE_ND_DATA_FILE, HLE_ND_POLL_VBLANKS);
    hle_nd_erase_cell("nodir-autodelete", SCE_UTILITY_SAVEDATA_AUTODELETE, HLE_ND_NODIR,
                      HLE_ND_DATA_FILE, HLE_ND_POLL_VBLANKS);
    hle_nd_getsize_cell("nodir-getsize", HLE_ND_NODIR);
    /* State B: a directory without PARAM.SFO. */
    hle_nd_nosfo_setup();
    hle_nd_load_cell("nosfo-autoload", PSP_UTILITY_SAVEDATA_AUTOLOAD, HLE_ND_NOSFO,
                     HLE_ND_POLL_VBLANKS);
    hle_nd_sizes_cell("nosfo-sizes", HLE_ND_NOSFO);
    hle_nd_list_cell("nosfo-list", HLE_ND_NOSFO);
    hle_nd_files_cell("nosfo-files", HLE_ND_NOSFO);
    hle_nd_load_cell("nosfo-readsecure", SCE_UTILITY_SAVEDATA_READDATASECURE, HLE_ND_NOSFO,
                     HLE_ND_POLL_VBLANKS);
    hle_nd_load_cell("nosfo-read", SCE_UTILITY_SAVEDATA_READDATA, HLE_ND_NOSFO,
                     HLE_ND_POLL_VBLANKS);
    hle_nd_erase_cell("nosfo-erase", SCE_UTILITY_SAVEDATA_ERASE, HLE_ND_NOSFO, HLE_ND_DATA_FILE,
                      HLE_ND_POLL_VBLANKS);
    hle_nd_erase_cell("nosfo-deletedata", SCE_UTILITY_SAVEDATA_DELETEDATA, HLE_ND_NOSFO,
                      HLE_ND_DATA_FILE, HLE_ND_POLL_VBLANKS);
    hle_nd_erase_cell("nosfo-autodelete", SCE_UTILITY_SAVEDATA_AUTODELETE, HLE_ND_NOSFO,
                      HLE_ND_DATA_FILE, HLE_ND_POLL_VBLANKS);
    hle_nd_nosfo_cleanup();
    /* State C: a real save, deleted last. */
    hle_nd_save_cell("data-autosave");
    hle_nd_load_cell("data-autoload", PSP_UTILITY_SAVEDATA_AUTOLOAD, HLE_ND_DATA,
                     HLE_ND_POLL_VBLANKS);
    hle_nd_sizes_cell("data-sizes", HLE_ND_DATA);
    hle_nd_list_cell("data-list", HLE_ND_DATA);
    hle_nd_files_cell("data-files", HLE_ND_DATA);
    hle_nd_load_cell("data-readsecure", SCE_UTILITY_SAVEDATA_READDATASECURE, HLE_ND_DATA,
                     HLE_ND_POLL_VBLANKS);
    hle_nd_erase_cell("data-erase-missing", SCE_UTILITY_SAVEDATA_ERASE, HLE_ND_DATA,
                      HLE_ND_MISSING_FILE, HLE_ND_POLL_VBLANKS);
    hle_nd_erase_cell("data-autodelete", SCE_UTILITY_SAVEDATA_AUTODELETE, HLE_ND_DATA,
                      HLE_ND_DATA_FILE, HLE_ND_POLL_VBLANKS);
    hle_nd_data_cleanup();
    /* Last: the two modes that may show a system dialog (owner present to press a button). */
    hle_nd_load_cell("nodir-load", PSP_UTILITY_SAVEDATA_LOAD, HLE_ND_NODIR,
                     HLE_ND_DIALOG_POLL_VBLANKS);
    hle_nd_erase_cell("nodir-delete", SCE_UTILITY_SAVEDATA_DELETE, HLE_ND_NODIR, HLE_ND_DATA_FILE,
                      HLE_ND_DIALOG_POLL_VBLANKS);
    return !s_nd_skip && !s_nd_stuck && s_nd_bad == 0u;
}

#endif /* HLE_CASE_SAVEDATA_NODATA */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_UTILITY_NONE

/* #1386: what each utility dialog's Update, ShutdownStart and GetStatus answer when no dialog
   of any type has been started (status NONE), and what a second ShutdownStart answers. The
   build imports no InitStart call at all (hle_utility_imports.S declares only GetStatus,
   Update and ShutdownStart for this case and the Makefile pins the set), so no dialog can open
   and nothing is drawn, installed, sent or saved. Savedata and the message dialog come first:
   pspautotests measured them (utility/dialog/status.expected), so they show whether the
   context answers like a game. Netconf, gamedata install and game sharing are the unmeasured
   types. Each row's words: GetStatus, Update(1), GetStatus, ShutdownStart, GetStatus,
   ShutdownStart again, GetStatus. The imports are named nkUtil* (hle_utility_imports.S):
   PSPSDK's headers declare some of these calls as returning void, but each returns a status
   word, which is what this case records. */

typedef struct HleUtilNone {
    const char *case_id;
    int (*get_status)(void);
    int (*update)(int);
    int (*shutdown)(void);
} HleUtilNone;

int nkUtilSavedataGetStatus(void);
int nkUtilSavedataUpdate(int);
int nkUtilSavedataShutdownStart(void);
int nkUtilMsgDialogGetStatus(void);
int nkUtilMsgDialogUpdate(int);
int nkUtilMsgDialogShutdownStart(void);
int nkUtilNetconfGetStatus(void);
int nkUtilNetconfUpdate(int);
int nkUtilNetconfShutdownStart(void);
int nkUtilGamedataInstallGetStatus(void);
int nkUtilGamedataInstallUpdate(int);
int nkUtilGamedataInstallShutdownStart(void);
int nkUtilGameSharingGetStatus(void);
int nkUtilGameSharingUpdate(int);
int nkUtilGameSharingShutdownStart(void);

static const HleUtilNone k_hle_util_none[] = {
    {"utility-none-savedata", nkUtilSavedataGetStatus, nkUtilSavedataUpdate,
     nkUtilSavedataShutdownStart},
    {"utility-none-msgdialog", nkUtilMsgDialogGetStatus, nkUtilMsgDialogUpdate,
     nkUtilMsgDialogShutdownStart},
    {"utility-none-netconf", nkUtilNetconfGetStatus, nkUtilNetconfUpdate,
     nkUtilNetconfShutdownStart},
    {"utility-none-gamedata", nkUtilGamedataInstallGetStatus,
     nkUtilGamedataInstallUpdate, nkUtilGamedataInstallShutdownStart},
    {"utility-none-sharing", nkUtilGameSharingGetStatus, nkUtilGameSharingUpdate,
     nkUtilGameSharingShutdownStart},
};

static void hle_util_none(const HleUtilNone *d)
{
    uint32_t out[7];
    hle_step(d->case_id);
    out[0] = (uint32_t)d->get_status();
    out[1] = (uint32_t)d->update(1);
    out[2] = (uint32_t)d->get_status();
    out[3] = (uint32_t)d->shutdown();
    out[4] = (uint32_t)d->get_status();
    out[5] = (uint32_t)d->shutdown();
    out[6] = (uint32_t)d->get_status();
    hle_record(d->case_id, "PASS", out[0], out, 7);
}

static int hle_run(void)
{
    for (unsigned i = 0; i < sizeof(k_hle_util_none) / sizeof(k_hle_util_none[0]); i++) {
        hle_util_none(&k_hle_util_none[i]);
    }
    return 1;
}

#endif /* HLE_CASE_UTILITY_NONE */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_STD_HANDLES

/* #341 (W-HLE-2, part 1): the three standard handles in the probe's launch context, a
   one-byte write to Stdout and to Stderr, and a write to Stdout after closing it. The runtime
   answers 1 for all three handles today (h_StdFd); this case measures what the console does.

   Cells, in order:
   - stdio-handles (3 words): sceKernelStdin, sceKernelStdout, sceKernelStderr. result: Stdout.
   - stdio-write-stdout, stdio-write-stderr (2 words): the handle written to and, again, the
     handle read after the write. result: what sceIoWrite(handle, "x", 1) returned.
   - stdio-close-stdout (3 words): the write to the closed handle, sceKernelStdout read after
     the close, and the handle that was closed. result: what sceIoClose returned.

   The family log goes to host0 only, so closing Stdout cannot cut a record short, and the
   close comes last so every earlier cell runs on an open handle. Under PSPLink the handles are
   its tty; the close lasts until the next boot, and every launch here gets a fresh one.

   Not run: sceIoRead on Stdin. On PSPLink's tty a one-byte read waits for input that nothing
   sends, and a thread blocked in a device read when the runner stops the module risks a hang
   that needs a power cycle. That cell needs a design that cannot block (#341). */

static const char s_hle_std_byte[1] = {'x'};

static int hle_run(void)
{
    uint32_t handles[3];
    hle_step("stdio-handles");
    handles[0] = (uint32_t)sceKernelStdin();
    handles[1] = (uint32_t)sceKernelStdout();
    handles[2] = (uint32_t)sceKernelStderr();
    hle_record("stdio-handles", "PASS", handles[1], handles, 3);

    uint32_t out_wrote[2];
    hle_step("stdio-write-stdout");
    const int out_rc = sceIoWrite((SceUID)handles[1], s_hle_std_byte, 1);
    out_wrote[0] = handles[1];
    hle_step("stdio-stdout-reread");
    out_wrote[1] = (uint32_t)sceKernelStdout();
    hle_record("stdio-write-stdout", "PASS", (uint32_t)out_rc, out_wrote, 2);

    uint32_t err_wrote[2];
    hle_step("stdio-write-stderr");
    const int err_rc = sceIoWrite((SceUID)handles[2], s_hle_std_byte, 1);
    err_wrote[0] = handles[2];
    hle_step("stdio-stderr-reread");
    err_wrote[1] = (uint32_t)sceKernelStderr();
    hle_record("stdio-write-stderr", "PASS", (uint32_t)err_rc, err_wrote, 2);

    uint32_t closed[3];
    hle_step("stdio-close-stdout");
    const int close_rc = sceIoClose((SceUID)handles[1]);
    hle_step("stdio-write-closed");
    closed[0] = (uint32_t)sceIoWrite((SceUID)handles[1], s_hle_std_byte, 1);
    hle_step("stdio-handle-after-close");
    closed[1] = (uint32_t)sceKernelStdout();
    closed[2] = handles[1];
    hle_record("stdio-close-stdout", "PASS", (uint32_t)close_rc, closed, 3);
    return 1;
}

#endif /* HLE_CASE_STD_HANDLES */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_ADHOCCTL_SWITCH

/* #4084: what the ad hoc control library answers with the WLAN switch in the position the run
   finds it. The first and the last row record sceWlanGetSwitchState and sceWlanDevIsPowerOn, so
   one build serves a launch with the switch off and a launch with it on, and a run whose switch
   moved shows it. No value is interpreted: every row is raw return words.

   Unattended-safe by construction. The calls run on a worker thread while the main thread
   waits for it with a timeout (HLE_SW_MEASURE_WAIT_US); every wait for an event is a bounded
   poll of at most HLE_SW_POLL_LIMIT vblanks; the teardown runs on a second worker with its own timeout (HLE_SW_TEARDOWN_WAIT_US)
   whether the first ended or was terminated, and calls a library's Term or a module's unload
   only when that library's Init or that module's load returned success in this run (an
   unloaded module's import must never be called). Rows a worker did not reach are written by
   the main thread as SKIP, so the record shape is fixed. A step marker is written before every
   call and every row is written as soon as its cell ends.

   The build can link no socket, matching, game mode, access point or dialog call (Makefile
   gate) and never reads the console's MAC. With the switch on, Create, Connect and Scan use
   the radio as on any lone console (a group with nobody else in it, left again by Disconnect).

   Rows, in order (k_hle_sw_rows):
   - adhocsw-switch-begin (2): sceWlanGetSwitchState, sceWlanDevIsPowerOn.
   - adhocsw-load (2): sceUtilityLoadNetModule of COMMON, then of ADHOC.
   - adhocsw-init (4): sceNetInit with a 0x20000 pool, priorities 42 and 0x1000 stacks; an
     empty-name sceNetAdhocctlConnect before any ad hoc Init; sceNetAdhocInit; and
     sceNetAdhocctlInit with a 0x2000 stack, priority 0x20 and id type 0, made whatever
     sceNetAdhocInit returned.
   - adhocsw-handler (3): sceNetAdhocctlAddHandler; sceNetAdhocctlGetState and its state word.
   - adhocsw-create, adhocsw-connect, adhocsw-scan, adhocsw-connect-empty and the
     Disconnect after each of Create, Connect and the empty-name Connect (-leave), 11 words
     each: the call's return; milliseconds waited; handler events seen; the first event's
     code, error and milliseconds after the call; the second event's three; GetState's return
     and its state word. Create and Connect name the group NKSWITCH; connect-empty passes "".
     A cell waits HLE_SW_SETTLE_MS after its first event, or to its cap with none
     (HLE_SW_ERR_WAIT_MS when the call returned non-zero).
   - adhocsw-scan-info (2): sceNetAdhocctlGetScanInfo with a NULL buffer, and its size word.
   - adhocsw-term (6): DelHandler, sceNetAdhocctlTerm, sceNetAdhocTerm, sceNetTerm, unload
     ADHOC, unload COMMON; HLE_SENTINEL for a call not made.
   - adhocsw-switch-end (2): the switch and power state again.
   - adhocsw-watchdog (4): sceKernelWaitThreadEnd's return for the measuring worker and the
     rows written when it ended, and the same pair for the teardown worker. */

#include <pspnet.h>
#include <pspnet_adhoc.h>
#include <pspnet_adhocctl.h>
#include <psputility_netmodules.h>
#include <pspwlan.h>

#define HLE_SW_GROUP "NKSWITCH"
#define HLE_SW_PRODUCT "NKOR00000"
#define HLE_SW_CELL_WORDS 11u
#define HLE_SW_POLL_LIMIT 1200u
#define HLE_SW_SETTLE_MS 500u
#define HLE_SW_ERR_WAIT_MS 1000u
#define HLE_SW_CREATE_CAP_MS 4000u
#define HLE_SW_CONNECT_CAP_MS 9000u
#define HLE_SW_SCAN_CAP_MS 6000u
#define HLE_SW_LEAVE_CAP_MS 2000u
#define HLE_SW_MEASURE_WAIT_US 120000000u
#define HLE_SW_TEARDOWN_WAIT_US 30000000u
#define HLE_SW_SKIP_SETUP 1u
#define HLE_SW_SKIP_WATCHDOG 2u
#define HLE_SW_MEASURE_ROWS 12u

typedef struct HleSwRow {
    const char *case_id;
    uint32_t words;
} HleSwRow;

static const HleSwRow k_hle_sw_rows[] = {
    {"adhocsw-switch-begin", 2u},
    {"adhocsw-load", 2u},
    {"adhocsw-init", 4u},
    {"adhocsw-handler", 3u},
    {"adhocsw-create", HLE_SW_CELL_WORDS},
    {"adhocsw-create-leave", HLE_SW_CELL_WORDS},
    {"adhocsw-connect", HLE_SW_CELL_WORDS},
    {"adhocsw-connect-leave", HLE_SW_CELL_WORDS},
    {"adhocsw-scan", HLE_SW_CELL_WORDS},
    {"adhocsw-scan-info", 2u},
    {"adhocsw-connect-empty", HLE_SW_CELL_WORDS},
    {"adhocsw-connect-empty-leave", HLE_SW_CELL_WORDS},
    {"adhocsw-term", 6u},
    {"adhocsw-switch-end", 2u},
    {"adhocsw-watchdog", 4u},
};
#define HLE_SW_ROWS (sizeof(k_hle_sw_rows) / sizeof(k_hle_sw_rows[0]))

typedef struct HleSwResult {
    const char *status;
    uint32_t result;
    uint32_t out[HLE_SW_CELL_WORDS];
} HleSwResult;

static volatile HleSwResult s_sw_results[HLE_SW_ROWS];
static volatile uint32_t s_sw_row;        /* complete results staged in table order */
static volatile int s_sw_common_loaded;
static volatile int s_sw_adhoc_loaded;
static volatile int s_sw_net_inited;
static volatile int s_sw_adhoc_inited;
static volatile int s_sw_ctl_inited;
static volatile int s_sw_handler_id = -1;
static volatile uint32_t s_sw_t0;
static volatile uint32_t s_sw_event_count;
static volatile uint32_t s_sw_events[2][3];
static struct productStruct s_sw_product;

/* A worker may be terminated at any time. Publish the cursor only after all volatile
   stores to the row so the supervisor can replace an interrupted row with SKIP. */
static void hle_sw_row(const char *status, uint32_t result, const uint32_t *out)
{
    const uint32_t index = s_sw_row;
    volatile HleSwResult *record = &s_sw_results[index];
    record->status = status;
    record->result = result;
    for (uint32_t i = 0; i < k_hle_sw_rows[index].words; i++) {
        record->out[i] = out[i];
    }
    s_sw_row = index + 1u;
}

/* Only the supervisor emits records, after the worker has ended or been terminated. */
static void hle_sw_flush(uint32_t begin)
{
    for (uint32_t index = begin; index < s_sw_row; index++) {
        const HleSwRow *row = &k_hle_sw_rows[index];
        const volatile HleSwResult *record = &s_sw_results[index];
        const char *status = record->status;
        const uint32_t result = record->result;
        uint32_t out[HLE_SW_CELL_WORDS];
        for (uint32_t i = 0; i < row->words; i++) {
            out[i] = record->out[i];
        }
        hle_record(row->case_id, status, result, out, row->words);
    }
}

/* Rows up to (not including) `end` that no worker wrote. */
static void hle_sw_skip_to(uint32_t end, uint32_t reason)
{
    uint32_t zeros[HLE_MAX_WORDS];
    memset(zeros, 0, sizeof(zeros));
    for (uint32_t row = s_sw_row; row < end; row++) {
        hle_sw_row("SKIP", reason, zeros);
    }
}

/* Runs on the library's own thread. Stores words only. */
static void hle_sw_handler(int event, int error, void *arg)
{
    (void)arg;
    const uint32_t n = s_sw_event_count;
    if (n < 2u) {
        s_sw_events[n][0] = (uint32_t)event;
        s_sw_events[n][1] = (uint32_t)error;
        s_sw_events[n][2] = (sceKernelGetSystemTimeLow() - s_sw_t0) / 1000u;
    }
    s_sw_event_count = n + 1u;
}

/* Before a request: forget the last cell's events and start its clock. */
static void hle_sw_arm(void)
{
    s_sw_event_count = 0u;
    for (uint32_t i = 0; i < 2u; i++) {
        s_sw_events[i][0] = s_sw_events[i][1] = s_sw_events[i][2] = HLE_SENTINEL;
    }
    s_sw_t0 = sceKernelGetSystemTimeLow();
}

/* After a request returned `rc`: wait for its events, one vblank at a time, to `cap_ms`
   (HLE_SW_ERR_WAIT_MS for a non-zero return), or HLE_SW_SETTLE_MS past the first event, and
   never more than HLE_SW_POLL_LIMIT vblanks; then write the cell's row. */
static void hle_sw_settle(int rc, uint32_t cap_ms)
{
    uint32_t out[HLE_SW_CELL_WORDS];
    const uint32_t t0 = s_sw_t0;
    uint32_t limit = rc == 0 ? cap_ms : HLE_SW_ERR_WAIT_MS;
    uint32_t waited = 0u;
    int settling = 0;
    for (uint32_t polls = 0; polls < HLE_SW_POLL_LIMIT && waited < limit; polls++) {
        (void)sceDisplayWaitVblankStart();
        waited = (sceKernelGetSystemTimeLow() - t0) / 1000u;
        if (!settling && s_sw_event_count != 0u) {
            settling = 1;
            limit = waited + HLE_SW_SETTLE_MS;
        }
    }
    int state = (int)HLE_SENTINEL;
    out[0] = (uint32_t)rc;
    out[1] = waited;
    out[2] = s_sw_event_count;
    for (uint32_t i = 0; i < 2u; i++) {
        out[3u + i * 3u] = s_sw_events[i][0];
        out[4u + i * 3u] = s_sw_events[i][1];
        out[5u + i * 3u] = s_sw_events[i][2];
    }
    hle_step("adhocsw-cell-state");
    out[9] = (uint32_t)sceNetAdhocctlGetState(&state);
    out[10] = (uint32_t)state;
    hle_sw_row("PASS", (uint32_t)rc, out);
}

static void hle_sw_switch_row(const char *step)
{
    uint32_t w[2];
    hle_step(step);
    w[0] = (uint32_t)sceWlanGetSwitchState();
    w[1] = (uint32_t)sceWlanDevIsPowerOn();
    hle_sw_row("PASS", w[0], w);
}

/* The measuring worker: rows 0 to HLE_SW_MEASURE_ROWS - 1. It returns early when a setup
   call fails; the main thread writes the rows left as SKIP. */
static int hle_sw_measure_thread(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    uint32_t w[4];
    hle_sw_switch_row("adhocsw-switch-begin");

    w[0] = w[1] = HLE_SENTINEL;
    hle_step("adhocsw-load-common");
    w[0] = (uint32_t)sceUtilityLoadNetModule(PSP_NET_MODULE_COMMON);
    if ((int)w[0] >= 0) {
        s_sw_common_loaded = 1;
        hle_step("adhocsw-load-adhoc");
        w[1] = (uint32_t)sceUtilityLoadNetModule(PSP_NET_MODULE_ADHOC);
        if ((int)w[1] >= 0) {
            s_sw_adhoc_loaded = 1;
        }
    }
    hle_sw_row("PASS", w[0], w);
    if (!s_sw_adhoc_loaded) {
        return 0;
    }

    for (uint32_t i = 0; i < 4u; i++) {
        w[i] = HLE_SENTINEL;
    }
    memset(&s_sw_product, 0, sizeof(s_sw_product));
    memcpy(s_sw_product.product, HLE_SW_PRODUCT, sizeof(s_sw_product.product));
    hle_step("adhocsw-net-init");
    w[0] = (uint32_t)sceNetInit(128 * 1024, 42, 4 * 1024, 42, 4 * 1024);
    if (w[0] == 0u) {
        s_sw_net_inited = 1;
        hle_step("adhocsw-connect-before-init");
        w[1] = (uint32_t)sceNetAdhocctlConnect("");
        hle_step("adhocsw-adhoc-init");
        w[2] = (uint32_t)sceNetAdhocInit();
        if (w[2] == 0u) {
            s_sw_adhoc_inited = 1;
        }
        hle_step("adhocsw-adhocctl-init");
        w[3] = (uint32_t)sceNetAdhocctlInit(0x2000, 0x20, &s_sw_product);
        if (w[3] == 0u) {
            s_sw_ctl_inited = 1;
        }
    }
    hle_sw_row("PASS", w[3], w);
    if (!s_sw_ctl_inited) {
        return 0;
    }

    int state = (int)HLE_SENTINEL;
    hle_step("adhocsw-add-handler");
    w[0] = (uint32_t)sceNetAdhocctlAddHandler(hle_sw_handler, NULL);
    if ((int)w[0] >= 0) {
        s_sw_handler_id = (int)w[0];
    }
    hle_step("adhocsw-get-state");
    w[1] = (uint32_t)sceNetAdhocctlGetState(&state);
    w[2] = (uint32_t)state;
    hle_sw_row("PASS", w[0], w);

    hle_step("adhocsw-create");
    hle_sw_arm();
    hle_sw_settle(sceNetAdhocctlCreate(HLE_SW_GROUP), HLE_SW_CREATE_CAP_MS);
    hle_step("adhocsw-create-leave");
    hle_sw_arm();
    hle_sw_settle(sceNetAdhocctlDisconnect(), HLE_SW_LEAVE_CAP_MS);
    hle_step("adhocsw-connect");
    hle_sw_arm();
    hle_sw_settle(sceNetAdhocctlConnect(HLE_SW_GROUP), HLE_SW_CONNECT_CAP_MS);
    hle_step("adhocsw-connect-leave");
    hle_sw_arm();
    hle_sw_settle(sceNetAdhocctlDisconnect(), HLE_SW_LEAVE_CAP_MS);
    hle_step("adhocsw-scan");
    hle_sw_arm();
    hle_sw_settle(sceNetAdhocctlScan(), HLE_SW_SCAN_CAP_MS);

    int size = (int)HLE_SENTINEL;
    hle_step("adhocsw-scan-info");
    w[0] = (uint32_t)sceNetAdhocctlGetScanInfo(&size, NULL);
    w[1] = (uint32_t)size;
    hle_sw_row("PASS", w[0], w);

    hle_step("adhocsw-connect-empty");
    hle_sw_arm();
    hle_sw_settle(sceNetAdhocctlConnect(""), HLE_SW_CONNECT_CAP_MS);
    hle_step("adhocsw-connect-empty-leave");
    hle_sw_arm();
    hle_sw_settle(sceNetAdhocctlDisconnect(), HLE_SW_LEAVE_CAP_MS);
    return 0;
}

/* The teardown worker: adhocsw-term and adhocsw-switch-end. */
static int hle_sw_teardown_thread(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    uint32_t w[6];
    for (uint32_t i = 0; i < 6u; i++) {
        w[i] = HLE_SENTINEL;
    }
    if (s_sw_handler_id >= 0) {
        hle_step("adhocsw-del-handler");
        w[0] = (uint32_t)sceNetAdhocctlDelHandler(s_sw_handler_id);
    }
    if (s_sw_ctl_inited) {
        hle_step("adhocsw-adhocctl-term");
        w[1] = (uint32_t)sceNetAdhocctlTerm();
    }
    if (s_sw_adhoc_inited) {
        hle_step("adhocsw-adhoc-term");
        w[2] = (uint32_t)sceNetAdhocTerm();
    }
    if (s_sw_net_inited) {
        hle_step("adhocsw-net-term");
        w[3] = (uint32_t)sceNetTerm();
    }
    if (s_sw_adhoc_loaded) {
        hle_step("adhocsw-unload-adhoc");
        w[4] = (uint32_t)sceUtilityUnloadNetModule(PSP_NET_MODULE_ADHOC);
    }
    if (s_sw_common_loaded) {
        hle_step("adhocsw-unload-common");
        w[5] = (uint32_t)sceUtilityUnloadNetModule(PSP_NET_MODULE_COMMON);
    }
    hle_sw_row("PASS", w[1], w);
    hle_sw_switch_row("adhocsw-switch-end");
    return 0;
}

/* Runs `entry` on a worker and waits at most `wait_us` for it. words[0] is the wait's return
   (0 when the worker ended), words[1] the rows written when it ended. A worker still running at the
   timeout is terminated; whatever call it was in is named by the log's last step marker. */
static int hle_sw_run_worker(const char *name, SceKernelThreadEntry entry, uint32_t wait_us,
                             uint32_t words[2])
{
    words[0] = HLE_SENTINEL;
    const SceUID worker = sceKernelCreateThread(name, entry, 0x20, 0x8000, THREAD_ATTR_USER, NULL);
    if (worker < 0) {
        words[0] = (uint32_t)worker;
        words[1] = s_sw_row;
        return 0;
    }
    int ended = 0;
    const int started = sceKernelStartThread(worker, 0, NULL);
    if (started < 0) {
        words[0] = (uint32_t)started;
        (void)sceKernelDeleteThread(worker);
    } else {
        SceUInt timeout = wait_us;
        const int waited = sceKernelWaitThreadEnd(worker, &timeout);
        words[0] = (uint32_t)waited;
        ended = waited >= 0;
        if (ended) {
            (void)sceKernelDeleteThread(worker);
        } else {
            (void)sceKernelTerminateDeleteThread(worker);
        }
    }
    words[1] = s_sw_row;
    return ended;
}

static int hle_run(void)
{
    uint32_t dog[4];
    const int measured = hle_sw_run_worker("nk_sw_measure", hle_sw_measure_thread,
                                           HLE_SW_MEASURE_WAIT_US, &dog[0]);
    hle_sw_skip_to(HLE_SW_MEASURE_ROWS, measured ? HLE_SW_SKIP_SETUP : HLE_SW_SKIP_WATCHDOG);
    hle_sw_flush(0u);
    const int torn_down = hle_sw_run_worker("nk_sw_teardown", hle_sw_teardown_thread,
                                            HLE_SW_TEARDOWN_WAIT_US, &dog[2]);
    hle_sw_skip_to((uint32_t)HLE_SW_ROWS - 1u, HLE_SW_SKIP_WATCHDOG);
    hle_sw_row((measured && torn_down) ? "PASS" : "FAIL", dog[0] | dog[2], dog);
    hle_sw_flush(HLE_SW_MEASURE_ROWS);
    return measured && torn_down;
}

#endif /* HLE_CASE_ADHOCCTL_SWITCH */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_ADHOC_PDP

/* #4740: what a lone console's ad hoc PDP sockets answer, with no peer. The runtime's PDP model
   (src/rt/hle_network.c) is PPSSPP-derived and unmeasured: these rows measure the parts one
   console can show alone. Raw return words only; no value is interpreted on the console.

   Built on case 204's structure. The calls run on a worker the main thread waits for with a
   timeout (HLE_PDP_MEASURE_WAIT_US); every wait is a for loop of at most a fixed number of
   vblanks; every send and receive passes the non-blocking flag; the teardown runs on a second
   worker with its own timeout whether the first ended or was terminated, deletes every socket
   this run created and still holds, and calls a library's Term or a module's unload only when
   that Init or load returned success in this run and everything that depends on it is gone.
   A socket id is let go only when its delete returned success; a failed delete stops the
   measuring and leaves the id for the teardown. Rows a worker did not reach are written by the
   main thread as SKIP. A step marker is written before every call or burst.

   Unsafe stop: when a worker cannot be ended (its terminate failed) or the teardown leaves the
   handler registered, or possibly registered (the worker ended inside AddHandler, before its
   id was stored), with the ad hoc control library still running, code in this module could
   still run after an unload. The main thread then clears its recorded thread id (so the shared
   module_stop refuses), writes a pdp-unsafe-* step marker and no completion line, and parks.
   The runner sees no completion, stops the campaign without unloading anything, and asks for a
   power cycle.

   The console's MAC is read once (sceNetGetLocalEtherAddr) into a buffer and used only as a
   socket address, a destination and a comparison operand. No row carries a MAC byte: rows
   carry 1/0 comparison results. sceNetAdhocGetPdpStat's entries are read only for their
   pdpId and rcvdData words, by index, never through their next pointers. Every datagram goes
   to the console's own MAC; nothing is broadcast and no other address is a destination. With
   the WLAN switch on, Create uses the ad hoc radio in a group nobody else is in (as case 204).
   Nothing is written outside the host0 log.

   Rows, in order (k_hle_pdp_rows):
   - pdp-switch-begin (2): sceWlanGetSwitchState, sceWlanDevIsPowerOn.
   - pdp-load (2): sceUtilityLoadNetModule of COMMON, then of ADHOC.
   - pdp-init (3): the Init of sceNet, sceNetAdhoc and sceNetAdhocctl, as in case 204.
   - pdp-handler (3): sceNetAdhocctlAddHandler; sceNetAdhocctlGetState and its state word.
   - pdp-create (11): the group Create of NKPDPBUF with its events and GetState (case 204's
     cell layout). It comes before the address: a PSP-3000 measured 0x80410180 and no address
     from sceNetGetLocalEtherAddr before any group (2026-12-17, as pspautotests record).
   - pdp-mac (2), inside the group: sceNetGetLocalEtherAddr's return; 1 when the address read
     is non-zero and unicast, else 0. Every row after it needs the address and is SKIP 1
     without one.
   - pdp-create-args (10): sceNetAdhocPdpCreate's return, then sceNetAdhocPdpDelete's return
     when it made a socket (HLE_SENTINEL otherwise), for: the zero MAC; a project-made foreign
     unicast MAC; port 0; buffer size 0; the fourth argument 1.
   - pdp-sockets (6): socket A (own MAC, port HLE_PDP_PORT_A, 4096 bytes) and B (port
     HLE_PDP_PORT_B, 4096 bytes); a second create on A's port and the delete of what it made;
     sceNetAdhocGetPdpStat's return and the size it wrote back.
   - pdp-self-group (9): inside the group, one 100-byte datagram from B to (own MAC, A's port):
     the send's return; the vblanks until A's receive answered other than WOULD_BLOCK
     (HLE_PDP_RECV_VBLANKS when it never did); that receive's return, its length word and
     source port; 1/0: source MAC equals own; 1/0: payload intact; A's rcvdData from GetPdpStat
     after HLE_PDP_QUEUE_VBLANKS and before the receive; the stale datagrams drained from A
     before the send. (Delivery before any group is not measured: there is no address then.)
   - pdp-buf-1024x200, pdp-buf-400x200, pdp-buf-1024x4, pdp-buf-128x200, pdp-buf-4096x4,
     pdp-buf-1024x1, pdp-buf-1024x8 (12 each), only when the self row delivered (SKIP 3
     otherwise): socket C (buffer size B) gets K datagrams of S bytes from B with no receive
     between them, each numbered in its first four bytes (in its only byte when S is 1): C's
     create return; the sends that returned 0; the first non-zero send return and its index (0
     and K when none); GetPdpStat's return and C's rcvdData after HLE_PDP_QUEUE_VBLANKS; the
     datagrams then received, by at most K + 1 receives; the first and last number received;
     1/0: the numbers received were consecutive; the return that ended the drain; C's delete.
     The last three cells (#4859) tell a fixed limit on the number of datagrams a socket keeps
     from a per-datagram cost: a PSP-3000 kept 50 of 80 four-byte datagrams in 1024 bytes
     (2026-12-17). A fixed limit keeps the same count in all three; a cost that grows with the
     buffer keeps more in 4096 bytes; a cost per datagram plus its payload keeps more one-byte
     than eight-byte datagrams in the same buffer.
   - pdp-recv-short (6), only when the self row delivered: one 200-byte datagram to A, then a
     receive with a 100-byte length: its return and the length word it left; a receive with a
     2048-byte length: its return, length word and 1/0 payload intact; the next receive's return.
   - pdp-send-len (6): sends from B to A of 0, 1444 and 1445 bytes and of 4 bytes to port 0;
     their returns; then the datagrams drained from A and the largest length received.
   - pdp-leave (11): sceNetAdhocctlDisconnect with its events and GetState.
   - pdp-term (9): delete of the cell socket, of A and of B; DelHandler, sceNetAdhocctlTerm,
     sceNetAdhocTerm, sceNetTerm, unload ADHOC, unload COMMON; HLE_SENTINEL for a call not made.
     PASS only when nothing is left: no socket, no handler, no library initialized, no module
     loaded; FAIL otherwise.
   - pdp-switch-end (2): the switch and power state again.
   - pdp-watchdog (4): sceKernelWaitThreadEnd's return for each worker and the rows written
     when it ended; PASS only when both workers returned and pdp-term left nothing. */

#include <pspnet.h>
#include <pspnet_adhoc.h>
#include <pspnet_adhocctl.h>
#include <psputility_netmodules.h>
#include <pspwlan.h>

#define HLE_PDP_GROUP "NKPDPBUF"
#define HLE_PDP_PRODUCT "NKOR00000"
#define HLE_PDP_PORT_A 0x4E01u
#define HLE_PDP_PORT_B 0x4E02u
#define HLE_PDP_PORT_ARGS 0x4E08u
#define HLE_PDP_PORT_C 0x4E10u
#define HLE_PDP_SOCKET_BUF 4096u
#define HLE_PDP_SELF_LEN 100u
#define HLE_PDP_SHORT_LEN 200u
#define HLE_PDP_SHORT_CAP 100u
#define HLE_PDP_MFS 1444u
#define HLE_PDP_PAYLOAD_MAX 2048u
#define HLE_PDP_EVENT_WORDS 11u
#define HLE_PDP_SELF_WORDS 9u
#define HLE_PDP_BUF_WORDS 12u
#define HLE_PDP_POLL_LIMIT 1200u
#define HLE_PDP_SETTLE_MS 500u
#define HLE_PDP_ERR_WAIT_MS 1000u
#define HLE_PDP_CREATE_CAP_MS 4000u
#define HLE_PDP_LEAVE_CAP_MS 2000u
#define HLE_PDP_RECV_VBLANKS 60u
#define HLE_PDP_QUEUE_VBLANKS 6u
#define HLE_PDP_DRAIN_MAX 96u
#define HLE_PDP_STAT_MAX 8u
#define HLE_PDP_MEASURE_WAIT_US 90000000u
#define HLE_PDP_TEARDOWN_WAIT_US 30000000u
#define HLE_PDP_SKIP_SETUP 1u
#define HLE_PDP_SKIP_WATCHDOG 2u
#define HLE_PDP_SKIP_NO_LOOPBACK 3u
#define HLE_PDP_MEASURE_ROWS 19u
#define HLE_PDP_WAIT_WOULD_BLOCK 0x80410709u

typedef struct HlePdpRow {
    const char *case_id;
    uint32_t words;
} HlePdpRow;

static const HlePdpRow k_hle_pdp_rows[] = {
    {"pdp-switch-begin", 2u},
    {"pdp-load", 2u},
    {"pdp-init", 3u},
    {"pdp-handler", 3u},
    {"pdp-create", HLE_PDP_EVENT_WORDS},
    {"pdp-mac", 2u},
    {"pdp-create-args", 10u},
    {"pdp-sockets", 6u},
    {"pdp-self-group", HLE_PDP_SELF_WORDS},
    {"pdp-buf-1024x200", HLE_PDP_BUF_WORDS},
    {"pdp-buf-400x200", HLE_PDP_BUF_WORDS},
    {"pdp-buf-1024x4", HLE_PDP_BUF_WORDS},
    {"pdp-buf-128x200", HLE_PDP_BUF_WORDS},
    {"pdp-buf-4096x4", HLE_PDP_BUF_WORDS},
    {"pdp-buf-1024x1", HLE_PDP_BUF_WORDS},
    {"pdp-buf-1024x8", HLE_PDP_BUF_WORDS},
    {"pdp-recv-short", 6u},
    {"pdp-send-len", 6u},
    {"pdp-leave", HLE_PDP_EVENT_WORDS},
    {"pdp-term", 9u},
    {"pdp-switch-end", 2u},
    {"pdp-watchdog", 4u},
};
#define HLE_PDP_ROWS (sizeof(k_hle_pdp_rows) / sizeof(k_hle_pdp_rows[0]))

/* The buffer cells: receive buffer size, datagram length, datagrams sent. A cell's drain makes
   at most count + 1 receives. */
typedef struct HlePdpBufCell {
    uint32_t bufsize;
    uint32_t len;
    uint32_t count;
} HlePdpBufCell;

static const HlePdpBufCell k_hle_pdp_buf_cells[] = {
    {1024u, 200u, 12u},
    {400u, 200u, 4u},
    {1024u, 4u, 80u},
    {128u, 200u, 1u},
    {4096u, 4u, 240u},
    {1024u, 1u, 80u},
    {1024u, 8u, 80u},
};
#define HLE_PDP_BUF_CELLS (sizeof(k_hle_pdp_buf_cells) / sizeof(k_hle_pdp_buf_cells[0]))

typedef struct HlePdpResult {
    const char *status;
    uint32_t result;
    uint32_t out[HLE_PDP_BUF_WORDS];
} HlePdpResult;

static volatile HlePdpResult s_pdp_results[HLE_PDP_ROWS];
static volatile uint32_t s_pdp_row;       /* complete results staged in table order */
static volatile int s_pdp_common_loaded;
static volatile int s_pdp_adhoc_loaded;
static volatile int s_pdp_net_inited;
static volatile int s_pdp_adhoc_inited;
static volatile int s_pdp_ctl_inited;
static volatile int s_pdp_handler_id = -1;
static volatile int s_pdp_handler_pending;  /* AddHandler called, its id not stored yet */
static volatile int s_pdp_id_a = -1;
static volatile int s_pdp_id_b = -1;
static volatile int s_pdp_cell_id = -1;  /* a socket a cell made and has not deleted yet */
static volatile int s_pdp_loopback;
static volatile int s_pdp_clean;   /* the teardown left no socket, handler, library or module */
static volatile uint32_t s_pdp_t0;
static volatile uint32_t s_pdp_event_count;
static volatile uint32_t s_pdp_events[2][3];
static struct productStruct s_pdp_product;
static unsigned char s_pdp_mac[6];
static unsigned char s_pdp_src[6];
static uint8_t s_pdp_tx[HLE_PDP_PAYLOAD_MAX];
static uint8_t s_pdp_rx[HLE_PDP_PAYLOAD_MAX];
static pdpStatStruct s_pdp_stat[HLE_PDP_STAT_MAX];

/* A worker may be terminated at any time. Publish the cursor only after all volatile
   stores to the row so the supervisor can replace an interrupted row with SKIP. */
static void hle_pdp_row(const char *status, uint32_t result, const uint32_t *out)
{
    const uint32_t index = s_pdp_row;
    if (index >= HLE_PDP_ROWS) {
        return;
    }
    volatile HlePdpResult *record = &s_pdp_results[index];
    record->status = status;
    record->result = result;
    for (uint32_t i = 0; i < k_hle_pdp_rows[index].words; i++) {
        record->out[i] = out[i];
    }
    s_pdp_row = index + 1u;
}

/* Only the supervisor emits records, after the worker has ended or been terminated. */
static void hle_pdp_flush(uint32_t begin)
{
    for (uint32_t index = begin; index < s_pdp_row; index++) {
        const HlePdpRow *row = &k_hle_pdp_rows[index];
        const volatile HlePdpResult *record = &s_pdp_results[index];
        const char *status = record->status;
        const uint32_t result = record->result;
        uint32_t out[HLE_PDP_BUF_WORDS];
        for (uint32_t i = 0; i < row->words; i++) {
            out[i] = record->out[i];
        }
        hle_record(row->case_id, status, result, out, row->words);
    }
}

/* Rows up to (not including) `end` that no worker wrote. */
static void hle_pdp_skip_to(uint32_t end, uint32_t reason)
{
    uint32_t zeros[HLE_MAX_WORDS];
    memset(zeros, 0, sizeof(zeros));
    for (uint32_t row = s_pdp_row; row < end; row++) {
        hle_pdp_row("SKIP", reason, zeros);
    }
}

/* Runs on the library's own thread. Stores words only. */
static void hle_pdp_handler(int event, int error, void *arg)
{
    (void)arg;
    const uint32_t n = s_pdp_event_count;
    if (n < 2u) {
        s_pdp_events[n][0] = (uint32_t)event;
        s_pdp_events[n][1] = (uint32_t)error;
        s_pdp_events[n][2] = (sceKernelGetSystemTimeLow() - s_pdp_t0) / 1000u;
    }
    s_pdp_event_count = n + 1u;
}

/* The case's one wait: every loop that waits calls this once per pass. */
static void hle_pdp_vblank(void)
{
    (void)sceDisplayWaitVblankStart();
}

static void hle_pdp_arm(void)
{
    s_pdp_event_count = 0u;
    for (uint32_t i = 0; i < 2u; i++) {
        s_pdp_events[i][0] = s_pdp_events[i][1] = s_pdp_events[i][2] = HLE_SENTINEL;
    }
    s_pdp_t0 = sceKernelGetSystemTimeLow();
}

/* Case 204's event cell: wait for a request's events, one vblank at a time, to `cap_ms`
   (HLE_PDP_ERR_WAIT_MS for a non-zero return), or HLE_PDP_SETTLE_MS past the first event, and
   never more than HLE_PDP_POLL_LIMIT vblanks; then write the row. */
static void hle_pdp_settle(int rc, uint32_t cap_ms)
{
    uint32_t out[HLE_PDP_EVENT_WORDS];
    const uint32_t t0 = s_pdp_t0;
    uint32_t limit = rc == 0 ? cap_ms : HLE_PDP_ERR_WAIT_MS;
    uint32_t waited = 0u;
    int settling = 0;
    for (uint32_t polls = 0; polls < HLE_PDP_POLL_LIMIT && waited < limit; polls++) {
        hle_pdp_vblank();
        waited = (sceKernelGetSystemTimeLow() - t0) / 1000u;
        if (!settling && s_pdp_event_count != 0u) {
            settling = 1;
            limit = waited + HLE_PDP_SETTLE_MS;
        }
    }
    int state = (int)HLE_SENTINEL;
    out[0] = (uint32_t)rc;
    out[1] = waited;
    out[2] = s_pdp_event_count;
    for (uint32_t i = 0; i < 2u; i++) {
        out[3u + i * 3u] = s_pdp_events[i][0];
        out[4u + i * 3u] = s_pdp_events[i][1];
        out[5u + i * 3u] = s_pdp_events[i][2];
    }
    hle_step("pdp-cell-state");
    out[9] = (uint32_t)sceNetAdhocctlGetState(&state);
    out[10] = (uint32_t)state;
    hle_pdp_row("PASS", (uint32_t)rc, out);
}

static void hle_pdp_switch_row(const char *step)
{
    uint32_t w[2];
    hle_step(step);
    w[0] = (uint32_t)sceWlanGetSwitchState();
    w[1] = (uint32_t)sceWlanDevIsPowerOn();
    hle_pdp_row("PASS", w[0], w);
}

static void hle_pdp_fill(uint32_t seq, uint32_t len)
{
    for (uint32_t i = 0; i < len && i < HLE_PDP_PAYLOAD_MAX; i++) {
        s_pdp_tx[i] = (uint8_t)(0x4Eu + i * 7u);
    }
    for (uint32_t i = 0; i < 4u && i < len; i++) {
        s_pdp_tx[i] = (uint8_t)(seq >> (8u * i));
    }
}

/* The two PDP call helpers write nothing to host0: each caller writes its cell's step before
   the burst or the poll, because a host0 write between two sends of a burst would change
   what the burst measures. */
static int hle_pdp_send(int id, uint16_t port, uint32_t len)
{
    return sceNetAdhocPdpSend(id, s_pdp_mac, port, s_pdp_tx, len, 0, 1);
}

/* One non-blocking receive into s_pdp_rx; *len is the length word the call left. */
static int hle_pdp_recv(int id, uint32_t cap, uint32_t *len, uint32_t *port)
{
    int length = (int)cap;
    unsigned short sport = 0xFFFFu;
    memset(s_pdp_src, 0, sizeof(s_pdp_src));
    const int rc = sceNetAdhocPdpRecv(id, s_pdp_src, &sport, s_pdp_rx, &length, 0, 1);
    *len = (uint32_t)length;
    if (port) {
        *port = (uint32_t)sport;
    }
    return rc;
}

/* Receive until a call answers other than 0, at most HLE_PDP_DRAIN_MAX calls. Returns the
   datagrams received; *last_rc is the return that ended it (HLE_SENTINEL at the cap). */
static uint32_t hle_pdp_drain(int id, uint32_t *last_rc, uint32_t *largest)
{
    uint32_t got = 0u;
    *last_rc = HLE_SENTINEL;
    for (uint32_t i = 0; i < HLE_PDP_DRAIN_MAX; i++) {
        uint32_t len = 0u;
        const int rc = hle_pdp_recv(id, HLE_PDP_PAYLOAD_MAX, &len, NULL);
        if (rc != 0) {
            *last_rc = (uint32_t)rc;
            break;
        }
        got++;
        if (largest && len > *largest) {
            *largest = len;
        }
    }
    return got;
}

/* sceNetAdhocGetPdpStat into a fixed array; the rcvdData word of socket `id`, read by index,
   or HLE_SENTINEL when no entry names it. */
static uint32_t hle_pdp_stat(int id, uint32_t *rc_out, uint32_t *size_out)
{
    int size = (int)sizeof(s_pdp_stat);
    memset(s_pdp_stat, 0, sizeof(s_pdp_stat));
    hle_step("pdp-stat");
    const int rc = sceNetAdhocGetPdpStat(&size, s_pdp_stat);
    *rc_out = (uint32_t)rc;
    if (size_out) {
        *size_out = (uint32_t)size;
    }
    if (rc != 0 || size < 0) {
        return HLE_SENTINEL;
    }
    uint32_t entries = (uint32_t)size / (uint32_t)sizeof(pdpStatStruct);
    if (entries > HLE_PDP_STAT_MAX) {
        entries = HLE_PDP_STAT_MAX;
    }
    for (uint32_t i = 0; i < entries; i++) {
        if (s_pdp_stat[i].pdpId == id) {
            return (uint32_t)s_pdp_stat[i].rcvdData;
        }
    }
    return HLE_SENTINEL;
}

static void hle_pdp_wait_vblanks(uint32_t count)
{
    for (uint32_t i = 0; i < count; i++) {
        hle_pdp_vblank();
    }
}

static int hle_pdp_payload_ok(uint32_t len)
{
    return len <= HLE_PDP_PAYLOAD_MAX && memcmp(s_pdp_tx, s_pdp_rx, len) == 0;
}

/* One datagram from B to A, then A's receive polled once per vblank. */
static void hle_pdp_self_row(const char *step, uint32_t seq)
{
    uint32_t w[HLE_PDP_SELF_WORDS];
    uint32_t stale_rc = 0u;
    hle_step(step);
    w[8] = hle_pdp_drain(s_pdp_id_a, &stale_rc, NULL);
    hle_pdp_fill(seq, HLE_PDP_SELF_LEN);
    hle_step("pdp-self-send");
    w[0] = (uint32_t)hle_pdp_send(s_pdp_id_b, HLE_PDP_PORT_A, HLE_PDP_SELF_LEN);
    hle_pdp_wait_vblanks(HLE_PDP_QUEUE_VBLANKS);
    uint32_t stat_rc = 0u;
    w[7] = hle_pdp_stat(s_pdp_id_a, &stat_rc, NULL);
    hle_step("pdp-self-recv");
    uint32_t len = 0u, port = HLE_SENTINEL;
    int rc = (int)HLE_PDP_WAIT_WOULD_BLOCK;
    uint32_t polls = 0u;
    for (; polls < HLE_PDP_RECV_VBLANKS; polls++) {
        rc = hle_pdp_recv(s_pdp_id_a, HLE_PDP_PAYLOAD_MAX, &len, &port);
        if ((uint32_t)rc != HLE_PDP_WAIT_WOULD_BLOCK) {
            break;
        }
        hle_pdp_vblank();
    }
    w[1] = polls;
    w[2] = (uint32_t)rc;
    w[3] = len;
    w[4] = port;
    w[5] = rc == 0 ? (uint32_t)(memcmp(s_pdp_src, s_pdp_mac, sizeof(s_pdp_mac)) == 0) : HLE_SENTINEL;
    w[6] = rc == 0 ? (uint32_t)(len == HLE_PDP_SELF_LEN && hle_pdp_payload_ok(len)) : HLE_SENTINEL;
    if (rc == 0) {
        s_pdp_loopback = 1;
    }
    hle_pdp_row("PASS", w[0], w);
}

static void hle_pdp_buf_row(uint32_t index)
{
    const HlePdpBufCell *cell = &k_hle_pdp_buf_cells[index];
    uint32_t w[HLE_PDP_BUF_WORDS];
    for (uint32_t i = 0; i < HLE_PDP_BUF_WORDS; i++) {
        w[i] = HLE_SENTINEL;
    }
    hle_step("pdp-buf-create");
    const int id = sceNetAdhocPdpCreate(s_pdp_mac, (unsigned short)(HLE_PDP_PORT_C + index),
                                        cell->bufsize, 0);
    w[0] = (uint32_t)id;
    if (id <= 0) {
        hle_pdp_row("PASS", w[0], w);
        return;
    }
    s_pdp_cell_id = id;
    uint32_t sent = 0u, first_bad = 0u, first_bad_at = cell->count;
    hle_step("pdp-buf-sends");
    for (uint32_t seq = 0; seq < cell->count; seq++) {
        hle_pdp_fill(seq, cell->len);
        const int rc = hle_pdp_send(s_pdp_id_b, (uint16_t)(HLE_PDP_PORT_C + index), cell->len);
        if (rc == 0) {
            sent++;
        } else if (first_bad_at == cell->count) {
            first_bad = (uint32_t)rc;
            first_bad_at = seq;
        }
    }
    w[1] = sent;
    w[2] = first_bad;
    w[3] = first_bad_at;
    hle_pdp_wait_vblanks(HLE_PDP_QUEUE_VBLANKS);
    w[5] = hle_pdp_stat(id, &w[4], NULL);
    hle_step("pdp-buf-drain");
    uint32_t got = 0u, contiguous = 1u, prev = 0u;
    w[10] = HLE_SENTINEL;
    for (uint32_t i = 0; i <= cell->count; i++) {
        uint32_t len = 0u;
        const int rc = hle_pdp_recv(id, HLE_PDP_PAYLOAD_MAX, &len, NULL);
        if (rc != 0) {
            w[10] = (uint32_t)rc;
            break;
        }
        uint32_t seq = 0u;
        for (uint32_t b = 0; b < 4u && b < len && b < cell->len; b++) {
            seq |= (uint32_t)s_pdp_rx[b] << (8u * b);
        }
        if (got == 0u) {
            w[7] = seq;
        } else if (seq != prev + 1u) {
            contiguous = 0u;
        }
        w[8] = seq;
        prev = seq;
        got++;
    }
    w[6] = got;
    w[9] = contiguous;
    hle_step("pdp-buf-delete");
    w[11] = (uint32_t)sceNetAdhocPdpDelete(id, 0);
    if (w[11] == 0u) {
        s_pdp_cell_id = -1;
    }
    hle_pdp_row("PASS", w[0], w);
}

/* A create that made a socket is deleted at once; w gets the create's and the delete's return.
   While an earlier socket is still held (its delete failed), no form is tried: both words stay
   HLE_SENTINEL and the id stays for the teardown. */
static void hle_pdp_create_form(const char *step, unsigned char *mac, uint16_t port,
                                uint32_t bufsize, int flag, uint32_t *w)
{
    w[0] = HLE_SENTINEL;
    w[1] = HLE_SENTINEL;
    if (s_pdp_cell_id > 0) {
        return;
    }
    hle_step(step);
    const int id = sceNetAdhocPdpCreate(mac, port, bufsize, flag);
    w[0] = (uint32_t)id;
    if (id > 0) {
        s_pdp_cell_id = id;
        hle_step("pdp-args-delete");
        w[1] = (uint32_t)sceNetAdhocPdpDelete(id, 0);
        if (w[1] == 0u) {
            s_pdp_cell_id = -1;
        }
    }
}

/* The rows inside the group, pdp-mac to pdp-send-len. It returns early when a call it needs
   failed or a socket is still held; the measuring worker then leaves the group. */
static void hle_pdp_in_group(uint32_t *w)
{
    hle_step("pdp-local-mac");
    memset(s_pdp_mac, 0, sizeof(s_pdp_mac));
    w[0] = (uint32_t)sceNetGetLocalEtherAddr(s_pdp_mac);
    const int mac_zero = s_pdp_mac[0] == 0u && s_pdp_mac[1] == 0u && s_pdp_mac[2] == 0u &&
                         s_pdp_mac[3] == 0u && s_pdp_mac[4] == 0u && s_pdp_mac[5] == 0u;
    w[1] = (uint32_t)(w[0] == 0u && !mac_zero && (s_pdp_mac[0] & 1u) == 0u);
    hle_pdp_row("PASS", w[0], w);
    if (w[1] != 1u) {
        return;
    }

    static unsigned char zero_mac[6];
    static unsigned char foreign_mac[6] = {0x02u, 0x4Eu, 0x4Bu, 0x00u, 0x00u, 0x01u};
    hle_pdp_create_form("pdp-args-zero-mac", zero_mac, HLE_PDP_PORT_ARGS, 1024u, 0, &w[0]);
    hle_pdp_create_form("pdp-args-foreign-mac", foreign_mac, HLE_PDP_PORT_ARGS, 1024u, 0, &w[2]);
    hle_pdp_create_form("pdp-args-port0", s_pdp_mac, 0u, 1024u, 0, &w[4]);
    hle_pdp_create_form("pdp-args-buf0", s_pdp_mac, HLE_PDP_PORT_ARGS, 0u, 0, &w[6]);
    hle_pdp_create_form("pdp-args-flag1", s_pdp_mac, HLE_PDP_PORT_ARGS, 1024u, 1, &w[8]);
    hle_pdp_row("PASS", w[0], w);
    if (s_pdp_cell_id > 0) {
        return;  /* a form's socket was not deleted: the teardown deletes it */
    }

    hle_step("pdp-create-a");
    w[0] = (uint32_t)sceNetAdhocPdpCreate(s_pdp_mac, HLE_PDP_PORT_A, HLE_PDP_SOCKET_BUF, 0);
    if ((int)w[0] > 0) {
        s_pdp_id_a = (int)w[0];
    }
    hle_step("pdp-create-b");
    w[1] = (uint32_t)sceNetAdhocPdpCreate(s_pdp_mac, HLE_PDP_PORT_B, HLE_PDP_SOCKET_BUF, 0);
    if ((int)w[1] > 0) {
        s_pdp_id_b = (int)w[1];
    }
    hle_pdp_create_form("pdp-create-dup", s_pdp_mac, HLE_PDP_PORT_A, 1024u, 0, &w[2]);
    (void)hle_pdp_stat(s_pdp_id_a, &w[4], &w[5]);
    hle_pdp_row("PASS", w[0], w);
    if (s_pdp_id_a <= 0 || s_pdp_id_b <= 0 || s_pdp_cell_id > 0) {
        return;
    }

    hle_pdp_self_row("pdp-self-group", 0x1002u);

    if (!s_pdp_loopback) {
        hle_pdp_skip_to(HLE_PDP_MEASURE_ROWS - 2u, HLE_PDP_SKIP_NO_LOOPBACK);
    } else {
        for (uint32_t i = 0; i < HLE_PDP_BUF_CELLS; i++) {
            hle_pdp_buf_row(i);
            if (s_pdp_cell_id > 0) {
                return;  /* the cell's socket was not deleted: the teardown deletes it */
            }
        }
        uint32_t stale_rc = 0u;
        hle_step("pdp-recv-short");
        (void)hle_pdp_drain(s_pdp_id_a, &stale_rc, NULL);
        hle_pdp_fill(0x2001u, HLE_PDP_SHORT_LEN);
        (void)hle_pdp_send(s_pdp_id_b, HLE_PDP_PORT_A, HLE_PDP_SHORT_LEN);
        hle_pdp_wait_vblanks(HLE_PDP_QUEUE_VBLANKS);
        hle_step("pdp-recv-short-cap");
        w[0] = (uint32_t)hle_pdp_recv(s_pdp_id_a, HLE_PDP_SHORT_CAP, &w[1], NULL);
        hle_step("pdp-recv-short-full");
        memset(s_pdp_rx, 0, sizeof(s_pdp_rx));
        w[2] = (uint32_t)hle_pdp_recv(s_pdp_id_a, HLE_PDP_PAYLOAD_MAX, &w[3], NULL);
        w[4] = w[2] == 0u ? (uint32_t)(w[3] == HLE_PDP_SHORT_LEN && hle_pdp_payload_ok(w[3]))
                          : HLE_SENTINEL;
        uint32_t next_len = 0u;
        w[5] = (uint32_t)hle_pdp_recv(s_pdp_id_a, HLE_PDP_PAYLOAD_MAX, &next_len, NULL);
        hle_pdp_row("PASS", w[0], w);
    }

    uint32_t stale_rc = 0u;
    hle_step("pdp-send-len");
    (void)hle_pdp_drain(s_pdp_id_a, &stale_rc, NULL);
    hle_pdp_fill(0x3001u, HLE_PDP_MFS + 1u);
    hle_step("pdp-send-len0");
    w[0] = (uint32_t)hle_pdp_send(s_pdp_id_b, HLE_PDP_PORT_A, 0u);
    hle_step("pdp-send-len1444");
    w[1] = (uint32_t)hle_pdp_send(s_pdp_id_b, HLE_PDP_PORT_A, HLE_PDP_MFS);
    hle_step("pdp-send-len1445");
    w[2] = (uint32_t)hle_pdp_send(s_pdp_id_b, HLE_PDP_PORT_A, HLE_PDP_MFS + 1u);
    hle_step("pdp-send-port0");
    w[3] = (uint32_t)hle_pdp_send(s_pdp_id_b, 0u, 4u);
    hle_pdp_wait_vblanks(HLE_PDP_QUEUE_VBLANKS);
    w[5] = 0u;
    w[4] = hle_pdp_drain(s_pdp_id_a, &stale_rc, &w[5]);
    hle_pdp_row("PASS", w[0], w);
}

/* The measuring worker: rows 0 to HLE_PDP_MEASURE_ROWS - 1. It returns early when a setup
   call before the group fails; the main thread writes the rows left as SKIP. */
static int hle_pdp_measure_thread(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    uint32_t w[HLE_PDP_BUF_WORDS];
    hle_pdp_switch_row("pdp-switch-begin");

    w[0] = w[1] = HLE_SENTINEL;
    hle_step("pdp-load-common");
    w[0] = (uint32_t)sceUtilityLoadNetModule(PSP_NET_MODULE_COMMON);
    if ((int)w[0] >= 0) {
        s_pdp_common_loaded = 1;
        hle_step("pdp-load-adhoc");
        w[1] = (uint32_t)sceUtilityLoadNetModule(PSP_NET_MODULE_ADHOC);
        if ((int)w[1] >= 0) {
            s_pdp_adhoc_loaded = 1;
        }
    }
    hle_pdp_row("PASS", w[0], w);
    if (!s_pdp_adhoc_loaded) {
        return 0;
    }

    w[0] = w[1] = w[2] = HLE_SENTINEL;
    memset(&s_pdp_product, 0, sizeof(s_pdp_product));
    memcpy(s_pdp_product.product, HLE_PDP_PRODUCT, sizeof(s_pdp_product.product));
    hle_step("pdp-net-init");
    w[0] = (uint32_t)sceNetInit(128 * 1024, 42, 4 * 1024, 42, 4 * 1024);
    if (w[0] == 0u) {
        s_pdp_net_inited = 1;
        hle_step("pdp-adhoc-init");
        w[1] = (uint32_t)sceNetAdhocInit();
        if (w[1] == 0u) {
            s_pdp_adhoc_inited = 1;
            hle_step("pdp-adhocctl-init");
            w[2] = (uint32_t)sceNetAdhocctlInit(0x2000, 0x20, &s_pdp_product);
            if (w[2] == 0u) {
                s_pdp_ctl_inited = 1;
            }
        }
    }
    hle_pdp_row("PASS", w[2], w);
    if (!s_pdp_ctl_inited) {
        return 0;
    }

    int state = (int)HLE_SENTINEL;
    /* The registration can take effect before its id is stored here: until then the handler
       counts as registered with an unknown id (the teardown cannot delete it). */
    hle_step("pdp-add-handler");
    s_pdp_handler_pending = 1;
    w[0] = (uint32_t)sceNetAdhocctlAddHandler(hle_pdp_handler, NULL);
    if ((int)w[0] >= 0) {
        s_pdp_handler_id = (int)w[0];
    }
    s_pdp_handler_pending = 0;
    hle_step("pdp-get-state");
    w[1] = (uint32_t)sceNetAdhocctlGetState(&state);
    w[2] = (uint32_t)state;
    hle_pdp_row("PASS", w[0], w);

    /* A PSP has no local address before an ad hoc group starts (sceNetGetLocalEtherAddr answers
       0x80410180), so the group comes first and the address is read inside it. */
    hle_step("pdp-create");
    hle_pdp_arm();
    hle_pdp_settle(sceNetAdhocctlCreate(HLE_PDP_GROUP), HLE_PDP_CREATE_CAP_MS);

    hle_pdp_in_group(w);

    /* Every path that returns here after the Create request leaves the group before the
       teardown: the rows the group part did not write are SKIP 1, then the leave row. A worker
       the watchdog ends never gets here; the teardown worker still runs. */
    hle_pdp_skip_to(HLE_PDP_MEASURE_ROWS - 1u, HLE_PDP_SKIP_SETUP);
    hle_step("pdp-leave");
    hle_pdp_arm();
    hle_pdp_settle(sceNetAdhocctlDisconnect(), HLE_PDP_LEAVE_CAP_MS);
    return 0;
}

/* The teardown worker: pdp-term and pdp-switch-end. Every socket and the handler this run still
   holds is let go first, and an id is cleared only when its call returned success. Then each
   library is ended, and each module unloaded, only while `clear` holds: everything that
   depends on it is gone and every step before it succeeded. A failure leaves the rest in place
   and the row FAIL, rather than pulling a library out from under a socket or a handler. */
static int hle_pdp_teardown_thread(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    uint32_t w[9];
    for (uint32_t i = 0; i < 9u; i++) {
        w[i] = HLE_SENTINEL;
    }
    if (s_pdp_cell_id > 0) {
        hle_step("pdp-delete-cell");
        w[0] = (uint32_t)sceNetAdhocPdpDelete(s_pdp_cell_id, 0);
        if (w[0] == 0u) {
            s_pdp_cell_id = -1;
        }
    }
    if (s_pdp_id_a > 0) {
        hle_step("pdp-delete-a");
        w[1] = (uint32_t)sceNetAdhocPdpDelete(s_pdp_id_a, 0);
        if (w[1] == 0u) {
            s_pdp_id_a = -1;
        }
    }
    if (s_pdp_id_b > 0) {
        hle_step("pdp-delete-b");
        w[2] = (uint32_t)sceNetAdhocPdpDelete(s_pdp_id_b, 0);
        if (w[2] == 0u) {
            s_pdp_id_b = -1;
        }
    }
    if (s_pdp_handler_id >= 0) {
        hle_step("pdp-del-handler");
        w[3] = (uint32_t)sceNetAdhocctlDelHandler(s_pdp_handler_id);
        if (w[3] == 0u) {
            s_pdp_handler_id = -1;
            s_pdp_handler_pending = 0;
        }
    }
    /* A registration whose id was never stored cannot be deleted: the control library stays
       initialized and hle_run takes the unsafe stop. */
    int clear = s_pdp_cell_id <= 0 && s_pdp_id_a <= 0 && s_pdp_id_b <= 0 &&
                s_pdp_handler_id < 0 && !s_pdp_handler_pending;
    if (clear && s_pdp_ctl_inited) {
        hle_step("pdp-adhocctl-term");
        w[4] = (uint32_t)sceNetAdhocctlTerm();
        if (w[4] == 0u) {
            s_pdp_ctl_inited = 0;
        }
    }
    clear = clear && !s_pdp_ctl_inited;
    if (clear && s_pdp_adhoc_inited) {
        hle_step("pdp-adhoc-term");
        w[5] = (uint32_t)sceNetAdhocTerm();
        if (w[5] == 0u) {
            s_pdp_adhoc_inited = 0;
        }
    }
    clear = clear && !s_pdp_adhoc_inited;
    if (clear && s_pdp_net_inited) {
        hle_step("pdp-net-term");
        w[6] = (uint32_t)sceNetTerm();
        if (w[6] == 0u) {
            s_pdp_net_inited = 0;
        }
    }
    clear = clear && !s_pdp_net_inited;
    if (clear && s_pdp_adhoc_loaded) {
        hle_step("pdp-unload-adhoc");
        w[7] = (uint32_t)sceUtilityUnloadNetModule(PSP_NET_MODULE_ADHOC);
        if ((int)w[7] >= 0) {
            s_pdp_adhoc_loaded = 0;
        }
    }
    clear = clear && !s_pdp_adhoc_loaded;
    if (clear && s_pdp_common_loaded) {
        hle_step("pdp-unload-common");
        w[8] = (uint32_t)sceUtilityUnloadNetModule(PSP_NET_MODULE_COMMON);
        if ((int)w[8] >= 0) {
            s_pdp_common_loaded = 0;
        }
    }
    clear = clear && !s_pdp_common_loaded;
    s_pdp_clean = clear;
    hle_pdp_row(clear ? "PASS" : "FAIL", w[4], w);
    hle_pdp_switch_row("pdp-switch-end");
    return 0;
}

/* Runs `entry` on a worker and waits at most `wait_us` for it (case 204's runner). Returns 1
   when the worker returned, 0 when it never started or was terminated and deleted, and -1 when
   it timed out and the terminate failed: it may still be running, so the caller reads nothing
   it shares and takes the unsafe stop. */
static int hle_pdp_run_worker(const char *name, SceKernelThreadEntry entry, uint32_t wait_us,
                              uint32_t words[2])
{
    words[0] = HLE_SENTINEL;
    words[1] = HLE_SENTINEL;
    const SceUID worker = sceKernelCreateThread(name, entry, 0x20, 0x8000, THREAD_ATTR_USER, NULL);
    if (worker < 0) {
        words[0] = (uint32_t)worker;
        words[1] = s_pdp_row;
        return 0;
    }
    int status = 0;
    const int started = sceKernelStartThread(worker, 0, NULL);
    if (started < 0) {
        words[0] = (uint32_t)started;
        (void)sceKernelDeleteThread(worker);
    } else {
        SceUInt timeout = wait_us;
        const int waited = sceKernelWaitThreadEnd(worker, &timeout);
        words[0] = (uint32_t)waited;
        if (waited >= 0) {
            (void)sceKernelDeleteThread(worker);
            status = 1;
        } else if (sceKernelTerminateDeleteThread(worker) < 0) {
            return -1;
        }
    }
    words[1] = s_pdp_row;
    return status;
}

/* The unsafe stop (see the header): code in this module may still run, so it must stay loaded.
   With no main thread recorded, the shared module_stop refuses (returns 1) and never wakes
   main; main names the stop and parks for good without a completion line. */
static void hle_pdp_unsafe_stop(const char *step)
{
    s_hle_main_thread = -1;
    hle_step(step);
    hle_park_until_stop();
}

static int hle_run(void)
{
    uint32_t dog[4];
    const int measured = hle_pdp_run_worker("nk_pdp_measure", hle_pdp_measure_thread,
                                            HLE_PDP_MEASURE_WAIT_US, &dog[0]);
    if (measured < 0) {
        hle_pdp_unsafe_stop("pdp-unsafe-measure-worker");
        return 0;
    }
    hle_pdp_skip_to(HLE_PDP_MEASURE_ROWS, measured ? HLE_PDP_SKIP_SETUP : HLE_PDP_SKIP_WATCHDOG);
    hle_pdp_flush(0u);
    const int torn_down = hle_pdp_run_worker("nk_pdp_teardown", hle_pdp_teardown_thread,
                                             HLE_PDP_TEARDOWN_WAIT_US, &dog[2]);
    if (torn_down < 0) {
        hle_pdp_unsafe_stop("pdp-unsafe-teardown-worker");
        return 0;
    }
    hle_pdp_skip_to((uint32_t)HLE_PDP_ROWS - 1u, HLE_PDP_SKIP_WATCHDOG);
    const int ok = measured && torn_down && s_pdp_clean;
    hle_pdp_row(ok ? "PASS" : "FAIL", dog[0] | dog[2], dog);
    hle_pdp_flush(HLE_PDP_MEASURE_ROWS);
    /* A handler still registered, or perhaps registered (its id never stored), while the control
       library runs is a callback into this module. */
    if ((s_pdp_handler_id >= 0 || s_pdp_handler_pending) && s_pdp_ctl_inited) {
        hle_pdp_unsafe_stop("pdp-unsafe-handler");
        return 0;
    }
    return ok;
}

#endif /* HLE_CASE_ADHOC_PDP */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_SELF_STOP

/* #341 (W-HLE-2, part 2): sceKernelSelfStopUnloadModule called by a helper module's own
   thread. The helper (probe_hle_self_stop_helper.c, CASE=hle-self-stop-helper, loaded from
   host0:/hle_self_stop_helper.prx) is loaded and started once per form; the probe passes it
   the address of an 8-word marker buffer and the mode as argument strings. The helper's main
   thread calls the function, so the caller that may or may not survive is the helper's, never
   this probe's. module_stop returns 0 and writes a marker into the buffer.

   Forms, in the order run (the one most likely to fault the launch is last, each with a step
   written durably before it):
   - self-stop-arg0: (0, 0, NULL)
   - self-stop-arg1: (1, 0, NULL), the first argument nonzero
   - self-stop-argp-past-ram: (0, 4, 0x0C000000), argp past the 64 MB of RAM

   Per form two records. self-stop-<form> (12 words, result: the call's return value as the
   helper saw it, or HLE_SENTINEL when it never returned): LoadModule, StartModule, start
   status, entered marker, call return, continued marker, module_stop marker, module_stop
   args, module_stop argp, module_stop call count, anchor address, GetModuleIdByAddress(anchor)
   after the poll. The poll waits at most 2 s with sceKernelDelayThread for the continued
   marker, then 100 ms more. self-stop-<form>-cleanup (3 words, result: the StopModule
   answer; HLE_SENTINEL when the module was already gone): StopModule, UnloadModule,
   GetModuleIdByAddress again. The cleanup runs after the first record, so its module_stop
   call cannot change it. */

#define SS_WORDS 8u
#define SS_OUT_WORDS 12u
#define SS_PATH "host0:/hle_self_stop_helper.prx"

static uint32_t s_ss_words[SS_WORDS] __attribute__((aligned(64)));

static void hle_ss_form(const char *case_id, const char *cleanup_id, const char *name,
                        unsigned mode)
{
    char step[64];
    for (unsigned i = 0; i < SS_WORDS; i++) {
        s_ss_words[i] = HLE_SENTINEL;
    }
    s_ss_words[7] = 0;
    uint32_t out[SS_OUT_WORDS];
    for (unsigned i = 0; i < SS_OUT_WORDS; i++) {
        out[i] = HLE_SENTINEL;
    }

    snprintf(step, sizeof(step), "self-stop-%s-load", name);
    hle_step(step);
    const SceUID modid = sceKernelLoadModule(SS_PATH, 0, NULL);
    out[0] = (uint32_t)modid;
    if (modid < 0) {
        hle_record(case_id, "FAIL", HLE_SENTINEL, out, SS_OUT_WORDS);
        return;
    }

    /* argv[0] module path, argv[1] marker buffer address in hex, argv[2] mode. */
    char args[96];
    size_t used = 0;
    used += (size_t)snprintf(args + used, sizeof(args) - used, "%s", SS_PATH) + 1u;
    used += (size_t)snprintf(args + used, sizeof(args) - used, "0x%08x",
                             (unsigned int)(uintptr_t)s_ss_words) + 1u;
    used += (size_t)snprintf(args + used, sizeof(args) - used, "%u", mode) + 1u;

    snprintf(step, sizeof(step), "self-stop-%s-call", name);
    hle_step(step);
    int status = (int)HLE_SENTINEL;
    const int start_rc = sceKernelStartModule(modid, (SceSize)used, args, &status, NULL);
    out[1] = (uint32_t)start_rc;
    out[2] = (uint32_t)status;

    volatile uint32_t *w = s_ss_words;
    snprintf(step, sizeof(step), "self-stop-%s-poll", name);
    hle_step(step);
    for (unsigned i = 0; i < HLE_POLL_ITERATIONS && w[6] == HLE_SENTINEL; i++) {
        sceKernelDelayThread(HLE_POLL_DELAY_US);
    }
    hle_step(step);
    sceKernelDelayThread(100000u);

    out[3] = w[0];
    out[4] = w[5];
    out[5] = w[6];
    out[6] = w[2];
    out[7] = w[3];
    out[8] = w[4];
    out[9] = w[7];
    out[10] = w[1];
    snprintf(step, sizeof(step), "self-stop-%s-query", name);
    hle_step(step);
    const int after = (w[1] == HLE_SENTINEL) ? (int)HLE_SENTINEL
                                             : (int)sceKernelGetModuleIdByAddress((const void *)(uintptr_t)w[1]);
    out[11] = (uint32_t)after;
    hle_record(case_id, "PASS", out[4], out, SS_OUT_WORDS);

    uint32_t clean[3] = {HLE_SENTINEL, HLE_SENTINEL, HLE_SENTINEL};
    uint32_t clean_result = HLE_SENTINEL;
    if (after >= 0) {
        snprintf(step, sizeof(step), "self-stop-%s-cleanup", name);
        hle_step(step);
        int stop_status = 0;
        const int stop_rc = sceKernelStopModule(modid, 0, NULL, &stop_status, NULL);
        const int unload_rc = sceKernelUnloadModule(modid);
        clean[0] = (uint32_t)stop_rc;
        clean[1] = (uint32_t)unload_rc;
        clean[2] = (uint32_t)sceKernelGetModuleIdByAddress((const void *)(uintptr_t)w[1]);
        clean_result = (uint32_t)stop_rc;
    }
    hle_record(cleanup_id, "PASS", clean_result, clean, 3);
}

static int hle_run(void)
{
    hle_ss_form("self-stop-arg0", "self-stop-arg0-cleanup", "arg0", 0u);
    hle_ss_form("self-stop-arg1", "self-stop-arg1-cleanup", "arg1", 1u);
    hle_ss_form("self-stop-argp-past-ram", "self-stop-argp-past-ram-cleanup", "argp-past-ram", 2u);
    return 1;
}

#endif /* HLE_CASE_SELF_STOP */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_MODULE_NOSTART

/* #3939: the module manager's lifecycle for modules that declare no start routine. Three
   helper PRXs (probe_hle_nostart_helper.c), each linked without crt0_prx and with no ELF entry,
   are loaded from host0 beside this probe:
   - hle_nostart_helper.prx (case 197): no module_start, no module_stop; exports only
     module_info.
   - hle_nostart_lib_helper.prx (case 199): the same plus one user library export, as a plain
     library module on a game disc has.
   - hle_stoponly_helper.prx (case 198): a module_stop and no start routine. Its module_stop
     writes a marker, the argument size and a call count into s_ns_stop_words; every
     sceKernelStopModule here passes a 4-byte argument block holding that buffer's address.
   No helper has a thread, so nothing here waits on one.

   Every cell loads its own instance (the first three share one) and records raw return
   values; a status word is preset to HLE_SENTINEL, so a status the call did not write reads
   0xa5a5a5a5. Each instance is tracked until an unload succeeds, and nostart-cleanup stops and
   unloads whatever is left, so the probe leaves the module list as it found it. The text
   address is sceKernelQueryModuleInfo's text_addr; "id-by-addr" is
   sceKernelGetModuleIdByAddress of that address. Cells, in the order run:

   nostart-load-query          load, query (rc, entry_addr, gp, text_addr, text_size, data,
                               bss, attribute, nsegment), id-by-addr after the load
   nostart-start               start rc, status, id-by-addr after the start
   nostart-unload-started      unload right after the start: rc, id-by-addr after, query rc
   nostart-unload-started-stop only if that unload was refused: stop rc, status, unload rc,
                               id-by-addr (else every word is the sentinel)
   nostart-stop-unload         fresh: load, start rc, status, stop rc, status, unload rc,
                               id-by-addr
   nostart-stop-loaded         fresh: stop before any start (rc, status), then unload rc,
                               id-by-addr
   nostart-start-twice         fresh: start rc, status, a second start rc, status, then stop
                               rc, unload rc
   nostart-reload-loaded       load A; load B of the same path while A is loaded and not
                               started; unload B, unload A
   nostart-reload-started      load A, start A; load B while A is started; start, stop and
                               unload B if it loaded; stop and unload A
   nostart-reload-after-unload load A, unload A; load C, start, stop, unload C; load D,
                               unload D (are the UIDs and text addresses reused?)
   nostart-lib-load-start      the library helper: load, query, start rc, status
   nostart-lib-reload-started  a second load of it while the first is started; unload it
   nostart-lib-unload-started  unload the started first instance (rc), then stop and unload
                               if refused
   stoponly-load-query         the stop-only helper: load, query
   stoponly-unload-started     start rc, status, unload rc with no stop, the stop marker
                               words, id-by-addr
   stoponly-unload-started-stop only if that unload was refused: stop rc, status, marker
                               words, unload rc
   stoponly-stop-unload        fresh: start, stop rc, status, marker words, unload rc,
                               id-by-addr
   nostart-cleanup             instances left before the cleanup, then per instance (up to
                               four) stop rc and unload rc */

#define NS_PATH "host0:/hle_nostart_helper.prx"
#define NS_LIB_PATH "host0:/hle_nostart_lib_helper.prx"
#define NS_STOP_PATH "host0:/hle_stoponly_helper.prx"
#define NS_MAX_LIVE 12u
#define NS_WORDS 16u

static SceUID s_ns_live[NS_MAX_LIVE];
static uint32_t s_ns_stop_words[4] __attribute__((aligned(64)));
static SceKernelModuleInfo s_ns_info __attribute__((aligned(16)));

static void ns_track(SceUID uid)
{
    if (uid < 0) {
        return;
    }
    for (unsigned i = 0; i < NS_MAX_LIVE; i++) {
        if (s_ns_live[i] < 0) {
            s_ns_live[i] = uid;
            return;
        }
    }
}

static SceUID ns_load(const char *path, const char *step)
{
    hle_step(step);
    const SceUID uid = sceKernelLoadModule(path, 0, NULL);
    ns_track(uid);
    return uid;
}

static uint32_t ns_unload(SceUID uid)
{
    const int rc = sceKernelUnloadModule(uid);
    if (rc >= 0) {
        for (unsigned i = 0; i < NS_MAX_LIVE; i++) {
            if (s_ns_live[i] == uid) {
                s_ns_live[i] = -1;
            }
        }
    }
    return (uint32_t)rc;
}

static uint32_t ns_start(SceUID uid, uint32_t *status_out)
{
    int status = (int)HLE_SENTINEL;
    const int rc = sceKernelStartModule(uid, 0, NULL, &status, NULL);
    *status_out = (uint32_t)status;
    return (uint32_t)rc;
}

static uint32_t ns_stop(SceUID uid, uint32_t *status_out)
{
    int status = (int)HLE_SENTINEL;
    uint32_t arg = (uint32_t)(uintptr_t)s_ns_stop_words;
    const int rc = sceKernelStopModule(uid, sizeof(arg), &arg, &status, NULL);
    *status_out = (uint32_t)status;
    return (uint32_t)rc;
}

/* sceKernelQueryModuleInfo into s_ns_info; returns its rc. */
static uint32_t ns_query(SceUID uid)
{
    memset(&s_ns_info, 0xA5, sizeof(s_ns_info));
    s_ns_info.size = sizeof(s_ns_info);
    return (uint32_t)sceKernelQueryModuleInfo(uid, &s_ns_info);
}

static uint32_t ns_text(SceUID uid)
{
    if (uid < 0 || (int)ns_query(uid) < 0) {
        return HLE_SENTINEL;
    }
    return s_ns_info.text_addr;
}

static uint32_t ns_id_by_addr(uint32_t address)
{
    if (address == HLE_SENTINEL) {
        return HLE_SENTINEL;
    }
    return (uint32_t)sceKernelGetModuleIdByAddress((const void *)(uintptr_t)address);
}

static void ns_fill(uint32_t *out)
{
    for (unsigned i = 0; i < NS_WORDS; i++) {
        out[i] = HLE_SENTINEL;
    }
}

static void ns_marker_reset(void)
{
    s_ns_stop_words[0] = HLE_SENTINEL;
    s_ns_stop_words[1] = HLE_SENTINEL;
    s_ns_stop_words[2] = 0;
    s_ns_stop_words[3] = HLE_SENTINEL;
}

/* Load and query one instance: out[0] load, out[1] query rc, out[2..9] the info fields,
   out[10] id-by-addr of the text address. Returns the text address (or the sentinel). */
static uint32_t ns_load_query(const char *path, const char *step, SceUID *uid, uint32_t *out)
{
    *uid = ns_load(path, step);
    out[0] = (uint32_t)*uid;
    if (*uid < 0) {
        return HLE_SENTINEL;
    }
    out[1] = ns_query(*uid);
    if ((int)out[1] < 0) {
        return HLE_SENTINEL;
    }
    out[2] = s_ns_info.entry_addr;
    out[3] = s_ns_info.gp_value;
    out[4] = s_ns_info.text_addr;
    out[5] = s_ns_info.text_size;
    out[6] = s_ns_info.data_size;
    out[7] = s_ns_info.bss_size;
    out[8] = s_ns_info.attribute;
    out[9] = (uint32_t)(uint8_t)s_ns_info.nsegment;
    out[10] = ns_id_by_addr(s_ns_info.text_addr);
    return s_ns_info.text_addr;
}

static void ns_plain_cells(void)
{
    uint32_t out[NS_WORDS];
    uint32_t status;

    /* The first instance: load, start, unload with no stop. */
    SceUID first;
    ns_fill(out);
    const uint32_t text = ns_load_query(NS_PATH, "nostart-load", &first, out);
    hle_record("nostart-load-query", "PASS", out[0], out, 11);
    if (first < 0) {
        return;
    }

    ns_fill(out);
    hle_step("nostart-start");
    out[0] = ns_start(first, &status);
    out[1] = status;
    out[2] = ns_id_by_addr(text);
    hle_record("nostart-start", "PASS", out[0], out, 3);

    ns_fill(out);
    hle_step("nostart-unload-started");
    out[0] = ns_unload(first);
    out[1] = ns_id_by_addr(text);
    out[2] = ns_query(first);
    hle_record("nostart-unload-started", "PASS", out[0], out, 3);

    /* Whether that unload was refused is read from the live list (an unload that succeeds
       untracks the instance). */
    ns_fill(out);
    int still_loaded = 0;
    for (unsigned i = 0; i < NS_MAX_LIVE; i++) {
        if (s_ns_live[i] == first) {
            still_loaded = 1;
        }
    }
    if (still_loaded) {
        hle_step("nostart-unload-started-stop");
        out[0] = ns_stop(first, &status);
        out[1] = status;
        out[2] = ns_unload(first);
        out[3] = ns_id_by_addr(text);
    }
    hle_record("nostart-unload-started-stop", "PASS", out[0], out, 4);

    /* Start, stop, then unload, on a fresh instance. */
    SceUID uid;
    ns_fill(out);
    uid = ns_load(NS_PATH, "nostart-stop-unload");
    out[0] = (uint32_t)uid;
    if (uid >= 0) {
        const uint32_t t = ns_text(uid);
        out[1] = ns_start(uid, &status);
        out[2] = status;
        out[3] = ns_stop(uid, &status);
        out[4] = status;
        out[5] = ns_unload(uid);
        out[6] = ns_id_by_addr(t);
    }
    hle_record("nostart-stop-unload", "PASS", out[3], out, 7);

    /* A stop before any start, then an unload of the never-started instance. */
    ns_fill(out);
    uid = ns_load(NS_PATH, "nostart-stop-loaded");
    out[0] = (uint32_t)uid;
    if (uid >= 0) {
        const uint32_t t = ns_text(uid);
        out[1] = ns_stop(uid, &status);
        out[2] = status;
        out[3] = ns_unload(uid);
        out[4] = ns_id_by_addr(t);
    }
    hle_record("nostart-stop-loaded", "PASS", out[1], out, 5);

    /* A second start of a started instance. */
    ns_fill(out);
    uid = ns_load(NS_PATH, "nostart-start-twice");
    out[0] = (uint32_t)uid;
    if (uid >= 0) {
        out[1] = ns_start(uid, &status);
        out[2] = status;
        out[3] = ns_start(uid, &status);
        out[4] = status;
        out[5] = ns_stop(uid, &status);
        out[6] = ns_unload(uid);
    }
    hle_record("nostart-start-twice", "PASS", out[3], out, 7);

    /* A second load of the same path while the first is loaded and not started. */
    ns_fill(out);
    SceUID a = ns_load(NS_PATH, "nostart-reload-loaded");
    out[0] = (uint32_t)a;
    if (a >= 0) {
        out[2] = ns_text(a);
        const SceUID b = ns_load(NS_PATH, "nostart-reload-loaded-second");
        out[1] = (uint32_t)b;
        if (b >= 0) {
            out[3] = ns_text(b);
            out[4] = ns_unload(b);
        }
        out[5] = ns_unload(a);
    }
    hle_record("nostart-reload-loaded", "PASS", out[1], out, 6);

    /* A second load while the first is started. */
    ns_fill(out);
    a = ns_load(NS_PATH, "nostart-reload-started");
    out[0] = (uint32_t)a;
    if (a >= 0) {
        out[2] = ns_text(a);
        out[3] = ns_start(a, &status);
        const SceUID b = ns_load(NS_PATH, "nostart-reload-started-second");
        out[1] = (uint32_t)b;
        if (b >= 0) {
            out[4] = ns_text(b);
            out[5] = ns_start(b, &status);
            out[6] = ns_stop(b, &status);
            out[7] = ns_unload(b);
        }
        out[8] = ns_stop(a, &status);
        out[9] = ns_unload(a);
    }
    hle_record("nostart-reload-started", "PASS", out[1], out, 10);

    /* Loads after an unload: are the UID and the text address reused? */
    ns_fill(out);
    a = ns_load(NS_PATH, "nostart-reload-after-unload");
    out[0] = (uint32_t)a;
    if (a >= 0) {
        out[1] = ns_text(a);
        out[2] = ns_unload(a);
        const SceUID c = ns_load(NS_PATH, "nostart-reload-after-unload-c");
        out[3] = (uint32_t)c;
        if (c >= 0) {
            out[4] = ns_text(c);
            out[5] = ns_start(c, &status);
            out[6] = ns_stop(c, &status);
            out[7] = ns_unload(c);
            const SceUID d = ns_load(NS_PATH, "nostart-reload-after-unload-d");
            out[8] = (uint32_t)d;
            if (d >= 0) {
                out[9] = ns_text(d);
                out[10] = ns_unload(d);
            }
        }
    }
    hle_record("nostart-reload-after-unload", "PASS", out[3], out, 11);
}

static void ns_library_cells(void)
{
    uint32_t out[NS_WORDS];
    uint32_t status;
    SceUID first;

    ns_fill(out);
    const uint32_t text = ns_load_query(NS_LIB_PATH, "nostart-lib-load", &first, out);
    if (first >= 0) {
        out[11] = ns_start(first, &status);
        out[12] = status;
        out[13] = ns_id_by_addr(text);
    }
    hle_record("nostart-lib-load-start", "PASS", out[11], out, 14);
    if (first < 0) {
        return;
    }

    ns_fill(out);
    const SceUID b = ns_load(NS_LIB_PATH, "nostart-lib-reload-started");
    out[0] = (uint32_t)b;
    if (b >= 0) {
        out[1] = ns_text(b);
        out[2] = ns_unload(b);
    }
    hle_record("nostart-lib-reload-started", "PASS", out[0], out, 3);

    ns_fill(out);
    hle_step("nostart-lib-unload-started");
    out[0] = ns_unload(first);
    out[1] = ns_id_by_addr(text);
    if ((int)out[0] < 0) {
        out[2] = ns_stop(first, &status);
        out[3] = status;
        out[4] = ns_unload(first);
        out[5] = ns_id_by_addr(text);
    }
    hle_record("nostart-lib-unload-started", "PASS", out[0], out, 6);
}

static void ns_stop_only_cells(void)
{
    uint32_t out[NS_WORDS];
    uint32_t status;
    SceUID first;

    ns_fill(out);
    const uint32_t text = ns_load_query(NS_STOP_PATH, "stoponly-load", &first, out);
    hle_record("stoponly-load-query", "PASS", out[0], out, 11);
    if (first < 0) {
        return;
    }

    ns_fill(out);
    ns_marker_reset();
    hle_step("stoponly-unload-started");
    out[0] = ns_start(first, &status);
    out[1] = status;
    out[2] = ns_unload(first);
    out[3] = s_ns_stop_words[0];
    out[4] = s_ns_stop_words[1];
    out[5] = s_ns_stop_words[2];
    out[6] = ns_id_by_addr(text);
    const int refused = (int)out[2] < 0;
    hle_record("stoponly-unload-started", "PASS", out[2], out, 7);

    ns_fill(out);
    if (refused) {
        ns_marker_reset();
        hle_step("stoponly-unload-started-stop");
        out[0] = ns_stop(first, &status);
        out[1] = status;
        out[2] = s_ns_stop_words[0];
        out[3] = s_ns_stop_words[1];
        out[4] = s_ns_stop_words[2];
        out[5] = ns_unload(first);
        out[6] = ns_id_by_addr(text);
    }
    hle_record("stoponly-unload-started-stop", "PASS", out[0], out, 7);

    ns_fill(out);
    ns_marker_reset();
    const SceUID uid = ns_load(NS_STOP_PATH, "stoponly-stop-unload");
    out[0] = (uint32_t)uid;
    if (uid >= 0) {
        const uint32_t t = ns_text(uid);
        out[1] = ns_start(uid, &status);
        out[2] = ns_stop(uid, &status);
        out[3] = status;
        out[4] = s_ns_stop_words[0];
        out[5] = s_ns_stop_words[1];
        out[6] = s_ns_stop_words[2];
        out[7] = ns_unload(uid);
        out[8] = ns_id_by_addr(t);
    }
    hle_record("stoponly-stop-unload", "PASS", out[2], out, 9);
}

static int hle_run(void)
{
    for (unsigned i = 0; i < NS_MAX_LIVE; i++) {
        s_ns_live[i] = -1;
    }
    ns_marker_reset();
    ns_plain_cells();
    ns_library_cells();
    ns_stop_only_cells();

    /* Leave the module list as found: stop and unload every instance still loaded. */
    uint32_t out[NS_WORDS];
    ns_fill(out);
    uint32_t left = 0;
    uint32_t slot = 1;
    hle_step("nostart-cleanup");
    for (unsigned i = 0; i < NS_MAX_LIVE; i++) {
        const SceUID uid = s_ns_live[i];
        if (uid < 0) {
            continue;
        }
        left++;
        uint32_t status;
        const uint32_t stop_rc = ns_stop(uid, &status);
        const uint32_t unload_rc = ns_unload(uid);
        if (slot + 1u < 9u) {
            out[slot] = stop_rc;
            out[slot + 1u] = unload_rc;
            slot += 2u;
        }
    }
    out[0] = left;
    hle_record("nostart-cleanup", "PASS", left, out, 9);
    return 1;
}

#endif /* HLE_CASE_MODULE_NOSTART */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_AUDIO_REST

/* #279 (W-MEDIA-2): how much a regular audio channel still holds when sceAudioOutputBlocking
   returns, in steady state. The runtime's release of a blocking output (#67) lets a caller run
   two blocks ahead; this case measures what the console does.

   For each channel size F of 1024, 2048 and 4096 frames, one stereo channel is reserved with
   sceAudioChReserve, given channel -1, F frames and PSP_AUDIO_FORMAT_STEREO, and fed HLE_AREST_BLOCKS
   blocking outputs of the same F-frame buffer at volume 0x8000. Right after each return the probe reads
   sceAudioGetChannelRestLen and sceAudioGetChannelRestLength and the system time. Nothing is
   written to host0 between the outputs (a host0 write can take longer than a block and would
   starve the channel): the values are kept in arrays and the records follow the run. After the
   last output the probe polls sceAudioGetChannelRestLen every 1 ms, at most HLE_AREST_DRAIN_POLLS
   times, until it reads 0, then releases the channel.

   The buffer is a project-written ramp of amplitude 64 (of 32767), quiet on the speaker; no
   game data.

   Cells, per F (`audio-rest-<F>-...`):
   - `-reserve` (3 words): the channel, F, the format. result: the channel.
   - `-bNN`, NN = 00..31 (5 words): the time the call took (us), the time since the previous
     return (us; for b00 the time since the reserve), RestLen and RestLength after the return,
     the channel. result: what sceAudioOutputBlocking returned.
   - `-drain` (4 words): the polls taken, RestLen at the last poll, the time from the last return
     to that poll (us), what sceAudioChRelease returned. result: the release's return.
   A reserve that fails gives SKIP for that F's other cells; nothing else is called. */

#define HLE_AREST_BLOCKS 32u
#define HLE_AREST_MAX_FRAMES 4096u
#define HLE_AREST_AMPLITUDE 64
#define HLE_AREST_DRAIN_POLLS 500u
#define HLE_AREST_DRAIN_POLL_US 1000u

/* Every record name, literal, in record order: per F, the reserve, b00..b31 and the drain. */
static const char *const k_hle_arest_names[3][HLE_AREST_BLOCKS + 2u] = {
    {"audio-rest-1024-reserve", "audio-rest-1024-b00", "audio-rest-1024-b01",
     "audio-rest-1024-b02", "audio-rest-1024-b03", "audio-rest-1024-b04", "audio-rest-1024-b05",
     "audio-rest-1024-b06", "audio-rest-1024-b07", "audio-rest-1024-b08", "audio-rest-1024-b09",
     "audio-rest-1024-b10", "audio-rest-1024-b11", "audio-rest-1024-b12", "audio-rest-1024-b13",
     "audio-rest-1024-b14", "audio-rest-1024-b15", "audio-rest-1024-b16", "audio-rest-1024-b17",
     "audio-rest-1024-b18", "audio-rest-1024-b19", "audio-rest-1024-b20", "audio-rest-1024-b21",
     "audio-rest-1024-b22", "audio-rest-1024-b23", "audio-rest-1024-b24", "audio-rest-1024-b25",
     "audio-rest-1024-b26", "audio-rest-1024-b27", "audio-rest-1024-b28", "audio-rest-1024-b29",
     "audio-rest-1024-b30", "audio-rest-1024-b31", "audio-rest-1024-drain"},
    {"audio-rest-2048-reserve", "audio-rest-2048-b00", "audio-rest-2048-b01",
     "audio-rest-2048-b02", "audio-rest-2048-b03", "audio-rest-2048-b04", "audio-rest-2048-b05",
     "audio-rest-2048-b06", "audio-rest-2048-b07", "audio-rest-2048-b08", "audio-rest-2048-b09",
     "audio-rest-2048-b10", "audio-rest-2048-b11", "audio-rest-2048-b12", "audio-rest-2048-b13",
     "audio-rest-2048-b14", "audio-rest-2048-b15", "audio-rest-2048-b16", "audio-rest-2048-b17",
     "audio-rest-2048-b18", "audio-rest-2048-b19", "audio-rest-2048-b20", "audio-rest-2048-b21",
     "audio-rest-2048-b22", "audio-rest-2048-b23", "audio-rest-2048-b24", "audio-rest-2048-b25",
     "audio-rest-2048-b26", "audio-rest-2048-b27", "audio-rest-2048-b28", "audio-rest-2048-b29",
     "audio-rest-2048-b30", "audio-rest-2048-b31", "audio-rest-2048-drain"},
    {"audio-rest-4096-reserve", "audio-rest-4096-b00", "audio-rest-4096-b01",
     "audio-rest-4096-b02", "audio-rest-4096-b03", "audio-rest-4096-b04", "audio-rest-4096-b05",
     "audio-rest-4096-b06", "audio-rest-4096-b07", "audio-rest-4096-b08", "audio-rest-4096-b09",
     "audio-rest-4096-b10", "audio-rest-4096-b11", "audio-rest-4096-b12", "audio-rest-4096-b13",
     "audio-rest-4096-b14", "audio-rest-4096-b15", "audio-rest-4096-b16", "audio-rest-4096-b17",
     "audio-rest-4096-b18", "audio-rest-4096-b19", "audio-rest-4096-b20", "audio-rest-4096-b21",
     "audio-rest-4096-b22", "audio-rest-4096-b23", "audio-rest-4096-b24", "audio-rest-4096-b25",
     "audio-rest-4096-b26", "audio-rest-4096-b27", "audio-rest-4096-b28", "audio-rest-4096-b29",
     "audio-rest-4096-b30", "audio-rest-4096-b31", "audio-rest-4096-drain"},
};

static int16_t s_hle_arest_ramp[HLE_AREST_MAX_FRAMES * 2u] __attribute__((aligned(64)));
static uint32_t s_hle_arest_rc[HLE_AREST_BLOCKS];
static uint32_t s_hle_arest_call_us[HLE_AREST_BLOCKS];
static uint32_t s_hle_arest_gap_us[HLE_AREST_BLOCKS];
static uint32_t s_hle_arest_len[HLE_AREST_BLOCKS];
static uint32_t s_hle_arest_length[HLE_AREST_BLOCKS];

/* Written through the uncached mirror (address | 0x40000000), so the audio DMA reads it
   without a cache write-back. */
static void hle_arest_fill(void)
{
    volatile int16_t *ramp =
        (volatile int16_t *)((uintptr_t)s_hle_arest_ramp | 0x40000000u);
    for (uint32_t i = 0; i < HLE_AREST_MAX_FRAMES; i++) {
        const int16_t v = (int16_t)((int)(i % 128u) - HLE_AREST_AMPLITUDE);
        ramp[2u * i] = v;
        ramp[2u * i + 1u] = v;
    }
}

static void hle_arest_size(uint32_t idx, uint32_t frames)
{
    const char *const *names = k_hle_arest_names[idx];
    static char step[48];
    snprintf(step, sizeof(step), "audio-rest-%u-run", (unsigned int)frames);
    hle_step(step);
    const int ch = sceAudioChReserve(PSP_AUDIO_NEXT_CHANNEL, (int)frames, PSP_AUDIO_FORMAT_STEREO);
    uint32_t prev = sceKernelGetSystemTimeLow();
    const uint32_t reserve[3] = {(uint32_t)ch, frames, (uint32_t)PSP_AUDIO_FORMAT_STEREO};
    if (ch >= 0) {
        for (uint32_t b = 0; b < HLE_AREST_BLOCKS; b++) {
            const uint32_t start = sceKernelGetSystemTimeLow();
            const int rc = sceAudioOutputBlocking(ch, PSP_AUDIO_VOLUME_MAX, s_hle_arest_ramp);
            const uint32_t end = sceKernelGetSystemTimeLow();
            s_hle_arest_len[b] = (uint32_t)sceAudioGetChannelRestLen(ch);
            s_hle_arest_length[b] = (uint32_t)sceAudioGetChannelRestLength(ch);
            s_hle_arest_rc[b] = (uint32_t)rc;
            s_hle_arest_call_us[b] = end - start;
            s_hle_arest_gap_us[b] = end - prev;
            prev = end;
        }
    }
    uint32_t polls = 0;
    int rest = 0;
    uint32_t drain_us = 0;
    int release_rc = 0;
    if (ch >= 0) {
        rest = sceAudioGetChannelRestLen(ch);
        for (; rest > 0 && polls < HLE_AREST_DRAIN_POLLS; polls++) {
            sceKernelDelayThread(HLE_AREST_DRAIN_POLL_US);
            rest = sceAudioGetChannelRestLen(ch);
        }
        drain_us = sceKernelGetSystemTimeLow() - prev;
        release_rc = sceAudioChRelease(ch);
    }

    hle_record(names[0], ch < 0 ? "FAIL" : "PASS", (uint32_t)ch, reserve, 3);
    for (uint32_t b = 0; b < HLE_AREST_BLOCKS; b++) {
        if (ch < 0) {
            hle_skip(names[1u + b], 5);
            continue;
        }
        const uint32_t out[5] = {s_hle_arest_call_us[b], s_hle_arest_gap_us[b], s_hle_arest_len[b],
                                 s_hle_arest_length[b], (uint32_t)ch};
        hle_record(names[1u + b], "PASS", s_hle_arest_rc[b], out, 5);
    }
    if (ch < 0) {
        hle_skip(names[1u + HLE_AREST_BLOCKS], 4);
        return;
    }
    const uint32_t drain[4] = {polls, (uint32_t)rest, drain_us, (uint32_t)release_rc};
    hle_record(names[1u + HLE_AREST_BLOCKS], "PASS", (uint32_t)release_rc, drain, 4);
}

static int hle_run(void)
{
    hle_arest_fill();
    hle_arest_size(0u, 1024u);
    hle_arest_size(1u, 2048u);
    hle_arest_size(2u, 4096u);
    return 1;
}

#endif /* HLE_CASE_AUDIO_REST */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_AUDIO_REST_SHORT

/* #2361: what a short-period channel holds when its blocking output returns. hle-audio-rest
   (case 159, PSP-HLE-AUDIO-REST-001) measured regular stereo channels of 1024, 2048 and 4096
   frames: at each return the channel holds one block (F or F - 64), never two. The titles of
   #2361 output in shorter periods (256-frame blocks; 768-frame blocks, one title on the
   Output2/SRC slot), where the runtime's release rule (#67) matters most. This case repeats
   case 159's measurement for those shapes, in five sections:

   - `ch256`, `ch768`: a regular stereo channel, sceAudioChReserve(-1, F, stereo), fed with
     sceAudioOutputBlocking; the two rest reads are sceAudioGetChannelRestLen and
     sceAudioGetChannelRestLength.
   - `out2-256`, `out2-768`: the Output2 slot, sceAudioOutput2Reserve(F), fed with
     sceAudioOutput2OutputBlocking; both rest reads are sceAudioOutput2GetRestSample, back to
     back.
   - `src768`: the SRC channel, sceAudioSRCChReserve(768, 44100, 2), fed with
     sceAudioSRCOutputBlocking. It shares the Output2 slot, and the public NID corpus has no SRC
     rest query, so both rest reads are sceAudioOutput2GetRestSample: what that query answers
     for an SRC reservation is itself the observation.

   Each section reserves, makes HLE_ASHORT_BLOCKS back-to-back blocking outputs of the same
   F-frame buffer at volume 0x8000 and reads the rest and the system time right after each
   return. Nothing is written to host0 between the reserve and the release (a host0 write can
   take longer than a 256-frame block, 5.8 ms, and would starve the channel): hle_ashort_measure
   does the reserve, the outputs, the drain and the release and writes nothing; the section's
   one step comes before it and the records after it.

   The drain and the release are bounded by count, not by time. After the last output the probe
   reads the section's first rest query once, then while it reads more than 0 waits 1 ms and
   reads it again, at most HLE_ASHORT_DRAIN_POLLS times (at most 501 reads). It then releases;
   a refused release (Output2 refuses one while samples are queued, 0x80268002) is tried again
   after a 1 ms wait, at most HLE_ASHORT_RELEASE_TRIES attempts in all. Each wait is one
   sceKernelDelayThread of 1 ms, which returns no sooner than that. The blocking outputs have no
   probe-side time limit: one that never returns stops the probe there, and the section's step
   is then the log's last line.

   A drain or a release the probe did not see finish is a named failure, never a pass:
   - the rest still above 0 after the last poll: step `audio-short-<S>-drain-exhausted`;
   - the rest query answering an error: step `audio-short-<S>-drain-refused`;
   - every release attempt refused: step `audio-short-<S>-release-exhausted`.
   In each case the drain record is FAIL and keeps the raw values. A section whose release was
   never accepted leaves its reservation outstanding: the later sections reserve nothing, each
   writes step `audio-short-<S>-not-run-reservation-outstanding` and SKIP for its cells, and the
   run's completion status is FAIL.

   The buffer is a project-written ramp of amplitude 64 (of 32767), as in case 159: quiet on the
   speaker, no game data.

   Cells, per section S (`audio-short-<S>-...`):
   - `-reserve` (3 words): the reserve's return, F, the section kind (0 regular channel,
     1 Output2, 2 SRC). result: the reserve's return; FAIL when the reserve fails.
   - `-bNN`, NN = 00..31 (5 words): the time the call took (us), the time since the previous
     return (us; for b00 the time since the reserve), the first and the second rest read, the
     reserve's return. result: what the blocking output returned.
   - `-drain` (5 words): the delayed polls taken, the rest at the last read, the time from the
     last return to that read (us), the release attempts, the last attempt's return. result: the
     last attempt's return. PASS only when the last read was 0 and the release was accepted;
     FAIL otherwise (above).
   A reserve that fails gives SKIP for that section's other cells; nothing else is called for
   that section, and nothing is left reserved, so the next section runs. */

#define HLE_ASHORT_SECTIONS 5u
#define HLE_ASHORT_BLOCKS 32u
#define HLE_ASHORT_MAX_FRAMES 768u
#define HLE_ASHORT_AMPLITUDE 64
#define HLE_ASHORT_DRAIN_POLLS 500u
#define HLE_ASHORT_RELEASE_TRIES 500u
#define HLE_ASHORT_POLL_US 1000u
#define HLE_ASHORT_SRC_FREQUENCY 44100
#define HLE_ASHORT_SRC_CHANNELS 2
#define HLE_ASHORT_REGULAR 0u
#define HLE_ASHORT_OUTPUT2 1u
#define HLE_ASHORT_SRC 2u

/* Every record name, literal, in record order: per section, the reserve, b00..b31 and the
   drain. */
static const char *const k_hle_ashort_names[HLE_ASHORT_SECTIONS][HLE_ASHORT_BLOCKS + 2u] = {
    {"audio-short-ch256-reserve", "audio-short-ch256-b00", "audio-short-ch256-b01",
     "audio-short-ch256-b02", "audio-short-ch256-b03", "audio-short-ch256-b04",
     "audio-short-ch256-b05", "audio-short-ch256-b06", "audio-short-ch256-b07",
     "audio-short-ch256-b08", "audio-short-ch256-b09", "audio-short-ch256-b10",
     "audio-short-ch256-b11", "audio-short-ch256-b12", "audio-short-ch256-b13",
     "audio-short-ch256-b14", "audio-short-ch256-b15", "audio-short-ch256-b16",
     "audio-short-ch256-b17", "audio-short-ch256-b18", "audio-short-ch256-b19",
     "audio-short-ch256-b20", "audio-short-ch256-b21", "audio-short-ch256-b22",
     "audio-short-ch256-b23", "audio-short-ch256-b24", "audio-short-ch256-b25",
     "audio-short-ch256-b26", "audio-short-ch256-b27", "audio-short-ch256-b28",
     "audio-short-ch256-b29", "audio-short-ch256-b30", "audio-short-ch256-b31",
     "audio-short-ch256-drain"},
    {"audio-short-ch768-reserve", "audio-short-ch768-b00", "audio-short-ch768-b01",
     "audio-short-ch768-b02", "audio-short-ch768-b03", "audio-short-ch768-b04",
     "audio-short-ch768-b05", "audio-short-ch768-b06", "audio-short-ch768-b07",
     "audio-short-ch768-b08", "audio-short-ch768-b09", "audio-short-ch768-b10",
     "audio-short-ch768-b11", "audio-short-ch768-b12", "audio-short-ch768-b13",
     "audio-short-ch768-b14", "audio-short-ch768-b15", "audio-short-ch768-b16",
     "audio-short-ch768-b17", "audio-short-ch768-b18", "audio-short-ch768-b19",
     "audio-short-ch768-b20", "audio-short-ch768-b21", "audio-short-ch768-b22",
     "audio-short-ch768-b23", "audio-short-ch768-b24", "audio-short-ch768-b25",
     "audio-short-ch768-b26", "audio-short-ch768-b27", "audio-short-ch768-b28",
     "audio-short-ch768-b29", "audio-short-ch768-b30", "audio-short-ch768-b31",
     "audio-short-ch768-drain"},
    {"audio-short-out2-256-reserve", "audio-short-out2-256-b00", "audio-short-out2-256-b01",
     "audio-short-out2-256-b02", "audio-short-out2-256-b03", "audio-short-out2-256-b04",
     "audio-short-out2-256-b05", "audio-short-out2-256-b06", "audio-short-out2-256-b07",
     "audio-short-out2-256-b08", "audio-short-out2-256-b09", "audio-short-out2-256-b10",
     "audio-short-out2-256-b11", "audio-short-out2-256-b12", "audio-short-out2-256-b13",
     "audio-short-out2-256-b14", "audio-short-out2-256-b15", "audio-short-out2-256-b16",
     "audio-short-out2-256-b17", "audio-short-out2-256-b18", "audio-short-out2-256-b19",
     "audio-short-out2-256-b20", "audio-short-out2-256-b21", "audio-short-out2-256-b22",
     "audio-short-out2-256-b23", "audio-short-out2-256-b24", "audio-short-out2-256-b25",
     "audio-short-out2-256-b26", "audio-short-out2-256-b27", "audio-short-out2-256-b28",
     "audio-short-out2-256-b29", "audio-short-out2-256-b30", "audio-short-out2-256-b31",
     "audio-short-out2-256-drain"},
    {"audio-short-out2-768-reserve", "audio-short-out2-768-b00", "audio-short-out2-768-b01",
     "audio-short-out2-768-b02", "audio-short-out2-768-b03", "audio-short-out2-768-b04",
     "audio-short-out2-768-b05", "audio-short-out2-768-b06", "audio-short-out2-768-b07",
     "audio-short-out2-768-b08", "audio-short-out2-768-b09", "audio-short-out2-768-b10",
     "audio-short-out2-768-b11", "audio-short-out2-768-b12", "audio-short-out2-768-b13",
     "audio-short-out2-768-b14", "audio-short-out2-768-b15", "audio-short-out2-768-b16",
     "audio-short-out2-768-b17", "audio-short-out2-768-b18", "audio-short-out2-768-b19",
     "audio-short-out2-768-b20", "audio-short-out2-768-b21", "audio-short-out2-768-b22",
     "audio-short-out2-768-b23", "audio-short-out2-768-b24", "audio-short-out2-768-b25",
     "audio-short-out2-768-b26", "audio-short-out2-768-b27", "audio-short-out2-768-b28",
     "audio-short-out2-768-b29", "audio-short-out2-768-b30", "audio-short-out2-768-b31",
     "audio-short-out2-768-drain"},
    {"audio-short-src768-reserve", "audio-short-src768-b00", "audio-short-src768-b01",
     "audio-short-src768-b02", "audio-short-src768-b03", "audio-short-src768-b04",
     "audio-short-src768-b05", "audio-short-src768-b06", "audio-short-src768-b07",
     "audio-short-src768-b08", "audio-short-src768-b09", "audio-short-src768-b10",
     "audio-short-src768-b11", "audio-short-src768-b12", "audio-short-src768-b13",
     "audio-short-src768-b14", "audio-short-src768-b15", "audio-short-src768-b16",
     "audio-short-src768-b17", "audio-short-src768-b18", "audio-short-src768-b19",
     "audio-short-src768-b20", "audio-short-src768-b21", "audio-short-src768-b22",
     "audio-short-src768-b23", "audio-short-src768-b24", "audio-short-src768-b25",
     "audio-short-src768-b26", "audio-short-src768-b27", "audio-short-src768-b28",
     "audio-short-src768-b29", "audio-short-src768-b30", "audio-short-src768-b31",
     "audio-short-src768-drain"},
};

static int16_t s_hle_ashort_ramp[HLE_ASHORT_MAX_FRAMES * 2u] __attribute__((aligned(64)));
static uint32_t s_hle_ashort_rc[HLE_ASHORT_BLOCKS];
static uint32_t s_hle_ashort_call_us[HLE_ASHORT_BLOCKS];
static uint32_t s_hle_ashort_gap_us[HLE_ASHORT_BLOCKS];
static uint32_t s_hle_ashort_rest_a[HLE_ASHORT_BLOCKS];
static uint32_t s_hle_ashort_rest_b[HLE_ASHORT_BLOCKS];

/* Written through the uncached mirror (address | 0x40000000), so the audio DMA reads it
   without a cache write-back. */
static void hle_ashort_fill(void)
{
    volatile int16_t *ramp =
        (volatile int16_t *)((uintptr_t)s_hle_ashort_ramp | 0x40000000u);
    for (uint32_t i = 0; i < HLE_ASHORT_MAX_FRAMES; i++) {
        const int16_t v = (int16_t)((int)(i % 128u) - HLE_ASHORT_AMPLITUDE);
        ramp[2u * i] = v;
        ramp[2u * i + 1u] = v;
    }
}

/* What hle_ashort_measure saw, for the section's records. */
struct hle_ashort_run {
    int reserved;      /* the reserve's return */
    uint32_t polls;    /* the delayed drain polls taken */
    int rest;          /* the rest at the last drain read */
    uint32_t drain_us; /* the time from the last return to that read */
    uint32_t tries;    /* the release attempts */
    int release_rc;    /* the last attempt's return */
};

/* One section's reserve, blocking outputs, drain and release. It writes nothing to host0:
   hle_ashort_section writes the section's one step before it and the records after it. */
static void hle_ashort_measure(uint32_t kind, uint32_t frames, struct hle_ashort_run *run)
{
    run->polls = 0u;
    run->rest = 0;
    run->drain_us = 0u;
    run->tries = 0u;
    run->release_rc = 0;
    int reserved;
    if (kind == HLE_ASHORT_REGULAR) {
        reserved = sceAudioChReserve(PSP_AUDIO_NEXT_CHANNEL, (int)frames, PSP_AUDIO_FORMAT_STEREO);
    } else if (kind == HLE_ASHORT_OUTPUT2) {
        reserved = sceAudioOutput2Reserve((int)frames);
    } else {
        reserved = sceAudioSRCChReserve((int)frames, HLE_ASHORT_SRC_FREQUENCY,
                                        HLE_ASHORT_SRC_CHANNELS);
    }
    run->reserved = reserved;
    if (reserved < 0) {
        return;
    }
    uint32_t prev = sceKernelGetSystemTimeLow();
    for (uint32_t b = 0; b < HLE_ASHORT_BLOCKS; b++) {
        const uint32_t start = sceKernelGetSystemTimeLow();
        int rc;
        if (kind == HLE_ASHORT_REGULAR) {
            rc = sceAudioOutputBlocking(reserved, PSP_AUDIO_VOLUME_MAX, s_hle_ashort_ramp);
        } else if (kind == HLE_ASHORT_OUTPUT2) {
            rc = sceAudioOutput2OutputBlocking(PSP_AUDIO_VOLUME_MAX, s_hle_ashort_ramp);
        } else {
            rc = sceAudioSRCOutputBlocking(PSP_AUDIO_VOLUME_MAX, s_hle_ashort_ramp);
        }
        const uint32_t end = sceKernelGetSystemTimeLow();
        if (kind == HLE_ASHORT_REGULAR) {
            s_hle_ashort_rest_a[b] = (uint32_t)sceAudioGetChannelRestLen(reserved);
            s_hle_ashort_rest_b[b] = (uint32_t)sceAudioGetChannelRestLength(reserved);
        } else {
            s_hle_ashort_rest_a[b] = (uint32_t)sceAudioOutput2GetRestSample();
            s_hle_ashort_rest_b[b] = (uint32_t)sceAudioOutput2GetRestSample();
        }
        s_hle_ashort_rc[b] = (uint32_t)rc;
        s_hle_ashort_call_us[b] = end - start;
        s_hle_ashort_gap_us[b] = end - prev;
        prev = end;
    }
    int rest = kind == HLE_ASHORT_REGULAR ? sceAudioGetChannelRestLen(reserved)
                                          : sceAudioOutput2GetRestSample();
    uint32_t polls = 0;
    for (; rest > 0 && polls < HLE_ASHORT_DRAIN_POLLS; polls++) {
        sceKernelDelayThread(HLE_ASHORT_POLL_US);
        rest = kind == HLE_ASHORT_REGULAR ? sceAudioGetChannelRestLen(reserved)
                                          : sceAudioOutput2GetRestSample();
    }
    run->drain_us = sceKernelGetSystemTimeLow() - prev;
    run->polls = polls;
    run->rest = rest;
    for (uint32_t t = 0; t < HLE_ASHORT_RELEASE_TRIES; t++) {
        if (t > 0u) {
            sceKernelDelayThread(HLE_ASHORT_POLL_US);
        }
        if (kind == HLE_ASHORT_REGULAR) {
            run->release_rc = sceAudioChRelease(reserved);
        } else if (kind == HLE_ASHORT_OUTPUT2) {
            run->release_rc = sceAudioOutput2Release();
        } else {
            run->release_rc = sceAudioSRCChRelease();
        }
        run->tries = t + 1u;
        if (run->release_rc >= 0) {
            break;
        }
    }
}

/* One section: its step, hle_ashort_measure, then its records. `clean` is 0 when an earlier
   section left its reservation outstanding; this section then reserves nothing, names why and
   records SKIP. Returns 0 when a reservation is outstanding after this section, else 1. */
static int hle_ashort_section(uint32_t idx, const char *label, uint32_t kind, uint32_t frames,
                              int clean)
{
    const char *const *names = k_hle_ashort_names[idx];
    static char step[64];
    if (!clean) {
        snprintf(step, sizeof(step), "audio-short-%s-not-run-reservation-outstanding", label);
        hle_step(step);
        hle_skip(names[0], 3);
        for (uint32_t b = 0; b < HLE_ASHORT_BLOCKS; b++) {
            hle_skip(names[1u + b], 5);
        }
        hle_skip(names[1u + HLE_ASHORT_BLOCKS], 5);
        return 0;
    }
    snprintf(step, sizeof(step), "audio-short-%s-run", label);
    hle_step(step);
    struct hle_ashort_run run;
    hle_ashort_measure(kind, frames, &run);

    const uint32_t reserve[3] = {(uint32_t)run.reserved, frames, kind};
    hle_record(names[0], run.reserved < 0 ? "FAIL" : "PASS", (uint32_t)run.reserved, reserve, 3);
    for (uint32_t b = 0; b < HLE_ASHORT_BLOCKS; b++) {
        if (run.reserved < 0) {
            hle_skip(names[1u + b], 5);
            continue;
        }
        const uint32_t out[5] = {s_hle_ashort_call_us[b], s_hle_ashort_gap_us[b],
                                 s_hle_ashort_rest_a[b], s_hle_ashort_rest_b[b],
                                 (uint32_t)run.reserved};
        hle_record(names[1u + b], "PASS", s_hle_ashort_rc[b], out, 5);
    }
    if (run.reserved < 0) {
        hle_skip(names[1u + HLE_ASHORT_BLOCKS], 5);
        return 1;
    }
    const int drained = run.rest == 0;
    const int released = run.release_rc >= 0;
    if (!drained) {
        snprintf(step, sizeof(step), "audio-short-%s-drain-%s", label,
                 run.rest > 0 ? "exhausted" : "refused");
        hle_step(step);
    }
    if (!released) {
        snprintf(step, sizeof(step), "audio-short-%s-release-exhausted", label);
        hle_step(step);
    }
    const uint32_t drain[5] = {run.polls, (uint32_t)run.rest, run.drain_us, run.tries,
                               (uint32_t)run.release_rc};
    hle_record(names[1u + HLE_ASHORT_BLOCKS], drained && released ? "PASS" : "FAIL",
               (uint32_t)run.release_rc, drain, 5);
    return released;
}

static int hle_run(void)
{
    hle_ashort_fill();
    int clean = 1;
    clean = hle_ashort_section(0u, "ch256", HLE_ASHORT_REGULAR, 256u, clean);
    clean = hle_ashort_section(1u, "ch768", HLE_ASHORT_REGULAR, 768u, clean);
    clean = hle_ashort_section(2u, "out2-256", HLE_ASHORT_OUTPUT2, 256u, clean);
    clean = hle_ashort_section(3u, "out2-768", HLE_ASHORT_OUTPUT2, 768u, clean);
    clean = hle_ashort_section(4u, "src768", HLE_ASHORT_SRC, 768u, clean);
    return clean;
}

#endif /* HLE_CASE_AUDIO_REST_SHORT */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_UTILITY_DIALOGS || PSP_ORACLE_CASE == HLE_CASE_UTILITY_NETCONF_SHARING || PSP_ORACLE_CASE == HLE_CASE_UTILITY_ATTENDED_NETCONF || PSP_ORACLE_CASE == HLE_CASE_UTILITY_ATTENDED_SHARING || PSP_ORACLE_CASE == HLE_CASE_UTILITY_ATTENDED_GAMEDATA

/* #1386 (W-HLE-1): utility dialog status timing after an InitStart, the wrong-state answers of
   netconf, the gamedata install dialog and game sharing, and the common result word a cancel
   leaves. The runtime model is utility_slot_settle_locked and the dialog state machine in
   src/rt/hle_utility.c: start-up and shutdown complete on the first vblank after the call, and
   netconf, gamedata and sharing take INVALID_STATUS (0x80110001) at NONE and during SHUTDOWN.
   This case measures what the console does. It must run in game context (standalone PSPLink
   after a soft reset): under the XMB a dialog stays at INIT (PSP-HLE-UTILITY-NONE-001 note).

   Safety rules, all kept in the code below:
   - Order (case 161; case 166's is below): savedata (mode 22 GETSIZE, which writes nothing), the
     gamedata install dialog, then netconf, then game sharing last, so a hang in a radio dialog
     cannot lose an earlier record.
     Every record is written as soon as its cell ends.
   - Nothing presses a button. A dialog only ever gets GetStatus, Update(1) and ShutdownStart,
     and the matrix calls below. A run still RUNNING after HLE_UD_CANCEL_POLLS polls is
     cancelled with ShutdownStart; one still at INIT after HLE_UD_INIT_CANCEL_POLLS polls gets one
     ShutdownStart too. Every wait is a vblank-counted bound.
   - The probe joins, creates and scans for no network and writes no setting or profile (a
     RUNNING game sharing dialog may still use the radio on its own): netconf runs action 0
     (connect to an access point) with hotspot 0 and wifisp 0 and is never answered, so it can
     only be cancelled. The only net calls are the module load/unload pair and each net
     library's Init and Term (the Makefile pins every net library to exactly that pair). No apctl
     connect, ad hoc connect, create or join, scan or registry call is made or linked.
   - Game sharing shares HLE_UD_GS_DATA_BYTES of project-written pattern bytes in memory mode
     (no file, no game data) under a synthetic ad hoc product code, and is cancelled like netconf.
   - The gamedata install dialog (mode 0, no prompt) reads disc0:/PSP_GAME/INSDIR and writes under
     HLE_UD_GD_DIR. Its cells run only when sceUmdCheckMedium reports no disc (so nothing on a
     disc can be copied) and the directory is absent (Dopen fails and Getstat answers
     0x80010002), so the directory cannot be anyone else's. After the gamedata cells the probe
     removes each regular file in that directory, removes the directory, and checks that a Dopen
     of it fails; nothing else on ms0: is touched. The savedata runs use the GETSIZE block of case
     104 (save NKPROBE01GETSIZE, which no game owns): the utility reads the Memory Stick's free
     space and finds no save; it writes nothing.
   - A durable step marker precedes each call that could hang, except inside the per-vblank poll
     loops (a host0 write there would hide vblanks) and inside the INIT and SHUTDOWN bursts (the
     state would move on while the marker is written); those are named by the marker before the
     loop or burst. A ShutdownStart issued by a poll loop gets its own marker first, and its
     vblank is read after the marker, so the marker cannot lengthen a measured shutdown.
   - Each dialog is back at NONE before the next starts. A run that is not back at NONE by its
     bound is recorded as stuck, makes COMPLETE report FAIL, and every later dialog cell (and net
     setup) is SKIP with reason HLE_UD_SKIP_STUCK; teardown and cleanup still run.

   Left out: every message dialog run. The message dialog refuses ShutdownStart during INIT and
   RUNNING (pspautotests utility/dialog/status.expected, as hle_utility.c cites it), so once open it
   leaves RUNNING only through a button press or its Abort call, neither of which this case may
   make; an opened message dialog would hold the slot and stop every later cell. The message
   dialog's three INIT/SHUTDOWN timing runs and its wrong-state row are therefore not measured.
   The only message dialog call is the "InitStart while another dialog is active" cell, made with
   a block whose size word is 0, so no message dialog can open: the busy check comes before the
   size check (status.expected), so a busy slot still answers INVALID_STATUS, while a size check
   that came first would answer 0x80110004. An accepted one is recorded as stuck.

   Case 166 (hle-utility-netconf-sharing, PSP-HLE-UTILITY-DIALOG-002) compiles this same section
   with the savedata and gamedata install cells left out (#if HLE_CASE_UTILITY_DIALOGS blocks),
   with the helpers, bounds and record shapes below unchanged, so its records are the sharing-*
   and netconf-* rows of case 161. Main's record of case 161 (docs/HARDWARE_ORACLE.md,
   PSP-HLE-UTILITY-DIALOG-001 captures 2026-11-12, neither capture acceptance-eligible): on boot
   204 the netconf dialog this case runs, same block and calls, stayed RUNNING to the 600-poll cap,
   a ShutdownStart while RUNNING returned 0x80110001, and PSPLink then went silent until the
   owner power-cycled the console; on boot 206 the gamedata install dialog did the same. Nothing
   in this probe presses a button, and ShutdownStart is its only way to end a RUNNING dialog, so
   netconf-timing is expected to stick here as it did on boot 204. Game sharing has never run on
   a console (on both boots it was SKIP 5) and has no expectation. A stuck dialog makes every
   later dialog cell SKIP 5, so whichever dialog runs first is the one measured: case 166 runs
   game sharing first and netconf last. (No record was lost on boot 204 or 206: each stream was
   complete and PSPLink went silent only after the done record; every record is written to host0,
   opened, written and closed, as soon as its cell ends.) The one launch is meant to measure the
   sharing cells, and to show whether netconf sticks as on boot 204 when no savedata dialog has
   run before it. Expected end when netconf sticks: netconf-timing records outcome 1, the netconf
   state cells are SKIP 5, netconf-teardown runs and records each call's return, as it did under
   the stuck dialog on boot 204 (all five setup calls undone, then the done record), COMPLETE
   reports FAIL, and the console needs the owner's power cycle. The console is expected to need
   that power cycle either way: on boot 204 it followed a teardown that completed, and on boot
   206 it came with no net module loaded. One launch per boot.

   Case 166 tears each group's net setup down exactly as case 161 does, on every path that ran a
   setup, a stuck dialog's included. The two groups are coupled: netconf's setup loads COMMON and
   calls sceNetInit again after sharing's teardown, so a sharing teardown that leaves either in
   place makes netconf-setup fail and the netconf cells SKIP 6 (161 has the mirror case).

   Operator conditions (README and manifest rows): game context, as for case 161; the WLAN switch
   on. The probe does not read the switch, so a run with it off shows only what the net setup and
   dialog cells return then. The game sharing dialog is expected to start the PSP's ad hoc radio
   on its own and may offer its HLE_UD_GS_DATA_BYTES pattern bytes under HLE_UD_GS_NAME to a
   nearby PSP in receive mode until it is shut down or the console is power-cycled; netconf may
   scan for access points. The probe makes no connect call and answers no dialog, so nothing can
   reach an access point or a server.

   Records, in order (a SKIP record keeps its word count, all words 0, and carries the reason in
   result: 1 a UMD is present, 2 the gamedata directory exists, 3 sceUmdCheckMedium failed, 4 the
   directory's Getstat did not answer 0x80010002, 5 an earlier dialog is stuck, 6 the net setup
   failed, 7 the gamedata cells did not run):
   - savedata-timing-r1..r3, then <t>-timing for t = gamedata, netconf, sharing (24 words; result
     InitStart's return). One run: InitStart, then each poll one vblank apart (GetStatus;
     Update(1) while RUNNING; ShutdownStart once at FINISHED or at a cancel bound) until NONE.
       out0 InitStart's return
       out1 outcome: 0 NONE after an accepted ShutdownStart, 1 stuck at the bound, 2 InitStart
            refused (one GetStatus sample), 3 at NONE with no accepted ShutdownStart (after the
            dialog was active, or for HLE_UD_CANCEL_POLLS polls), 4 GetStatus answered a negative value (the loop stops there)
       out2 polls, out3 Update(1) calls
       out4 the first poll-loop ShutdownStart's return, out5 its vblank, out6 the status it was
            issued in (all three HLE_SENTINEL when none was issued), out7 ShutdownStart calls
       out8 the common result word (block + 0x1c, preset HLE_SENTINEL) after the run
       out9 the type's own output word, preset HLE_SENTINEL except netconf's: savedata bind
            (+0x34), gamedata progress (+0x55c), netconf hotspot_connected (+0x3c, preset 0 as an
            output a caller clears), sharing result (+0x4c)
       out10 the last GetStatus value, out11 the last poll's vblank, out12 status changes
       out13-out23 the first 11 changes, each (vblank << 8) | status (0-4, 0xFF for any other
            value), unused slots HLE_SENTINEL. A vblank is sceDisplayGetVcount() minus its value
            just before InitStart; the first poll follows InitStart without a wait.
   - <t>-state-<s> for t = gamedata, netconf, sharing and s = init, running, finished, shutdown
     (21 words; result the entry InitStart's return). Each state uses a fresh dialog. init: the
     calls follow InitStart at once. running: polls (no Update) until RUNNING. finished: polls,
     Update(1) while RUNNING, until FINISHED or HLE_UD_CANCEL_POLLS RUNNING polls (then not
     reached). shutdown: polls until RUNNING (or FINISHED), then the entry ShutdownStart. When
     the status read just before the calls is the state, the calls run back to back: Update(1),
     a second InitStart of the same type (its own block), a message dialog InitStart (size-0
     block), ShutdownStart, ShutdownStart again, each followed by GetStatus. Then the dialog is
     driven to NONE as in a timing run.
       out0 the entry InitStart's return
       out1 1 the state was reached and the calls ran, 0 not reached (out4-out13 HLE_SENTINEL),
            2 InitStart refused
       out2 the vblank of the poll that found the state (for shutdown, the poll that found
            RUNNING or FINISHED before the entry ShutdownStart; HLE_SENTINEL when not reached)
       out3 GetStatus just before the calls
       out4 Update(1), out5 GetStatus
       out6 the second InitStart, out7 GetStatus
       out8 the message dialog InitStart, out9 GetStatus (of this type)
       out10 ShutdownStart, out11 GetStatus
       out12 ShutdownStart again, out13 GetStatus
       out14 the entry ShutdownStart (shutdown only; HLE_SENTINEL otherwise)
       out15 the drive-out outcome (as a timing run's out1), out16 its ShutdownStart calls
       out17 the last poll's vblank, out18 the last GetStatus value
       out19 the common result word of the entry block, out20 that of the second block (both
             preset HLE_SENTINEL), after the drive-out
     The common result word after a cancel during RUNNING (#1386 item 4) is a timing run's out8
     when its out6 is 2, and the running cell's out19 when its ShutdownStart was accepted.
   - gamedata-precheck (5 words; result the reason, 0 to run): sceUmdCheckMedium, the Dopen of
     HLE_UD_GD_DIR, its Dclose (HLE_SENTINEL when not opened), the directory's Getstat, the reason.
   - gamedata-cleanup (23 words; result the final Dopen's return; FAIL when that Dopen
     succeeds): the Dopen, the entries read (not . and ..), the regular files kept for removal
     (at most HLE_UD_CLEAN_FILES), the entries not removed, the Dclose, the Rmdir, the final Dopen,
     then the HLE_UD_CLEAN_FILES remove returns and HLE_UD_CLEAN_FILES file sizes (low word),
     HLE_SENTINEL where unused. SKIP with reason 7 when the gamedata cells did not run.
   - netconf-setup and sharing-setup (5 words; result 0, or the failing call's return): the
     returns of LoadNetModule of COMMON, LoadNetModule of INET (netconf) or ADHOC (sharing),
     NetInit, then for netconf InetInit and ApctlInit, for sharing AdhocInit and AdhocctlInit
     (with the synthetic product code HLE_UD_PRODUCT). A failure stops the setup (later words HLE_SENTINEL) and the dialog cells are
     SKIP with reason 6.
   - netconf-teardown and sharing-teardown (5 words; result the number of setup calls undone):
     the Term calls and unloads in reverse order (ApctlTerm, InetTerm, NetTerm, unload INET,
     unload COMMON; AdhocctlTerm, AdhocTerm, NetTerm, unload ADHOC, unload COMMON), each made
     only when its setup call succeeded (HLE_SENTINEL otherwise). They run on every path that
     ran a setup, a stuck dialog's included, in case 161 and in case 166.

   ATTENDED cases 189-191 (hle-utility-attended-netconf, -sharing, -gamedata;
   PSP-HLE-UTILITY-DIALOG-003 to -005) compile this section for one dialog type each, with the
   same blocks, net setup and teardown, gamedata precheck and cleanup, record helpers and poll
   as above, and none of the wrong-state cells, the timing runs' cancel bounds or the message
   dialog call. They exist because no unattended run can reach FINISHED: on boots 204, 206 and
   211 a dialog on screen waited for a button nobody pressed, stayed RUNNING to the 600-poll cap
   (a ShutdownStart while RUNNING returned 0x80110001), and the console then needed a power
   cycle. In an attended run a person at the console dismisses the dialog by hand (its Back or
   Cancel button, Circle or Cross as the dialog shows), so the sequence can run on to FINISHED,
   ShutdownStart is made in that state, and the dialog goes back to NONE. The probe still
   presses nothing. One launch per boot, one dialog type per launch, in the game context.
   - <t>-attended (24 words, the timing record's layout and meanings above; result InitStart's
     return): InitStart, then a poll every vblank for at most HLE_UD_ATTEND_POLLS polls (about
     90 s, the attended window), Update(1) on every RUNNING poll except the probe poll below,
     the one ShutdownStart at FINISHED, and nothing else, until the status is NONE again. A run
     still not at NONE when the window ends is recorded as stuck (outcome 1), makes COMPLETE
     report FAIL, and gets one more ShutdownStart in the status it is stuck in, as case 166's
     stuck dialog got; that boot then needs a power cycle.
   - <t>-attended-shutdown (20 words; result the run's ShutdownStart calls): the first
     ShutdownStart made in each status, NONE, INIT, RUNNING, FINISHED, SHUTDOWN in that order,
     four words each: its return, its vblank, GetStatus just before it and GetStatus just after
     it (all four HLE_SENTINEL when none was made in that status). The probe makes one in
     RUNNING on the HLE_UD_ATTEND_RUN_PROBE-th RUNNING poll (it answered 0x80110001 on boots 204,
     206 and 211), the FINISHED one, one on the first SHUTDOWN poll, one on the poll that finds
     NONE again, and one in INIT only when the window ends there. A step marker precedes each,
     and a status that moves on while the marker is written shows in the before word.
   Records, in order: netconf-setup, netconf-attended, netconf-attended-shutdown,
   netconf-teardown (189); the same for sharing (190); gamedata-precheck, gamedata-attended,
   gamedata-attended-shutdown, gamedata-cleanup (191). Setup, teardown, precheck and cleanup are
   the records above, unchanged. */

/* The parts each case compiles: the unattended cases 161 and 166 as before; each attended case
   only its own dialog type and none of the wrong-state cells. */
#define HLE_UD_ATTENDED (PSP_ORACLE_CASE == HLE_CASE_UTILITY_ATTENDED_NETCONF || PSP_ORACLE_CASE == HLE_CASE_UTILITY_ATTENDED_SHARING || PSP_ORACLE_CASE == HLE_CASE_UTILITY_ATTENDED_GAMEDATA)
#define HLE_UD_WITH_NETCONF (!HLE_UD_ATTENDED || PSP_ORACLE_CASE == HLE_CASE_UTILITY_ATTENDED_NETCONF)
#define HLE_UD_WITH_SHARING (!HLE_UD_ATTENDED || PSP_ORACLE_CASE == HLE_CASE_UTILITY_ATTENDED_SHARING)
#define HLE_UD_WITH_GAMEDATA (PSP_ORACLE_CASE == HLE_CASE_UTILITY_DIALOGS || PSP_ORACLE_CASE == HLE_CASE_UTILITY_ATTENDED_GAMEDATA)

#include <pspumd.h>
#include <pspnet.h>
#include <pspnet_inet.h>
#include <pspnet_apctl.h>
#include <pspnet_adhoc.h>
#include <pspnet_adhocctl.h>

#define HLE_UD_STATUS_NONE 0
#define HLE_UD_STATUS_INIT 1
#define HLE_UD_STATUS_RUNNING 2
#define HLE_UD_STATUS_FINISHED 3
#define HLE_UD_STATUS_SHUTDOWN 4
#define HLE_UD_POLL_LIMIT 600u
#define HLE_UD_REACH_POLLS 300u
#define HLE_UD_CANCEL_POLLS 60u
#define HLE_UD_INIT_CANCEL_POLLS 300u
#define HLE_UD_RUN_SHUTDOWNS 2u
#define HLE_UD_TIMING_WORDS 24u
#define HLE_UD_TIMING_HEAD 13u
#define HLE_UD_CHANGE_SLOTS 11u
#define HLE_UD_STATE_WORDS 21u
#define HLE_UD_PRECHECK_WORDS 5u
#define HLE_UD_CLEANUP_WORDS 23u
#define HLE_UD_CLEAN_FILES 8u
#define HLE_UD_CLEAN_HEAD 7u
#define HLE_UD_NAME_BYTES 64u
#define HLE_UD_DIR_READS 40u
#define HLE_UD_NET_WORDS 5u
#define HLE_UD_NET_STEPS 5u
#define HLE_UD_OUT_NONE 0u
#define HLE_UD_OUT_STUCK 1u
#define HLE_UD_OUT_REFUSED 2u
#define HLE_UD_OUT_SELF_NONE 3u
#define HLE_UD_OUT_STATUS_ERROR 4u
#define HLE_UD_SKIP_UMD_PRESENT 1u
#define HLE_UD_SKIP_DIR_EXISTS 2u
#define HLE_UD_SKIP_UMD_UNKNOWN 3u
#define HLE_UD_SKIP_DIR_UNCLEAR 4u
#define HLE_UD_SKIP_STUCK 5u
#define HLE_UD_SKIP_NET_SETUP 6u
#define HLE_UD_SKIP_NOT_RUN 7u
#define HLE_UD_PATH_ABSENT 0x80010002u /* sceIoGetstat: no such file or directory */
/* Block sizes the runtime accepts (utility_param_size_ok lists in hle_utility.c) and the PSPSDK
   and PPSSPP layouts give: savedata 0x600, netconf 0x44 (pspUtilityNetconfData), the gamedata
   install block 0x598 (PPSSPP SceUtilityGamedataInstallParam), sharing 0x64
   (pspUtilityGameSharingParams). The message dialog block is the 0x2c4-byte V3 size, all zero. */
#define HLE_UD_SD_BYTES 0x600u
#define HLE_UD_NC_BYTES 0x44u
#define HLE_UD_GD_BYTES 0x598u
#define HLE_UD_GS_BYTES 0x64u
#define HLE_UD_MSG_BYTES 0x2c4u
#define HLE_UD_SD_SIZE_INFO_WORDS 15u
#define HLE_UD_GS_DATA_BYTES 256u
#define HLE_UD_SD_GAME_NAME "NKPROBE01"
#define HLE_UD_SD_SAVE_NAME "GETSIZE"
#define HLE_UD_GD_GAME_NAME "NKORACLE0"
#define HLE_UD_GD_DATA_NAME "GDI1"
#define HLE_UD_GD_DIR "ms0:/PSP/SAVEDATA/" HLE_UD_GD_GAME_NAME HLE_UD_GD_DATA_NAME
#define HLE_UD_GS_NAME "NKORACL"
#define HLE_UD_PRODUCT "NKOR00000"
_Static_assert(HLE_UD_TIMING_HEAD + HLE_UD_CHANGE_SLOTS == HLE_UD_TIMING_WORDS,
               "a timing record is its head and its change slots");
_Static_assert(HLE_UD_CLEAN_HEAD + 2u * HLE_UD_CLEAN_FILES == HLE_UD_CLEANUP_WORDS,
               "a cleanup record is its head, the removes and the sizes");
_Static_assert(HLE_UD_TIMING_WORDS <= HLE_MAX_WORDS, "a timing record fits the writer");

#if PSP_ORACLE_CASE == HLE_CASE_UTILITY_DIALOGS
int nkUtilSavedataInitStart(void *param);
int nkUtilSavedataGetStatus(void);
int nkUtilSavedataUpdate(int speed);
int nkUtilSavedataShutdownStart(void);
#endif
int nkUtilMsgDialogInitStart(void *param);
int nkUtilNetconfInitStart(void *param);
int nkUtilNetconfGetStatus(void);
int nkUtilNetconfUpdate(int speed);
int nkUtilNetconfShutdownStart(void);
#if HLE_UD_WITH_GAMEDATA
int nkUtilGamedataInstallInitStart(void *param);
int nkUtilGamedataInstallGetStatus(void);
int nkUtilGamedataInstallUpdate(int speed);
int nkUtilGamedataInstallShutdownStart(void);
#endif
int nkUtilGameSharingInitStart(void *param);
int nkUtilGameSharingGetStatus(void);
int nkUtilGameSharingUpdate(int speed);
int nkUtilGameSharingShutdownStart(void);

typedef struct HleUdType {
    const char *tag;
    int (*init)(void *param);
    int (*get_status)(void);
    int (*update)(int speed);
    int (*shutdown)(void);
    void (*fill)(uint8_t *block);
    uint8_t *first;
    uint8_t *second;
    uint32_t output_offset;
} HleUdType;

typedef struct HleUdRun {
    const HleUdType *t;
    uint32_t v0;
    int init_rc;
    int last;
    uint32_t polls;
    uint32_t updates;
    uint32_t changes;
    uint32_t change[HLE_UD_CHANGE_SLOTS];
    uint32_t sd_rc;
    uint32_t sd_at;
    uint32_t sd_status;
    uint32_t sd_calls;
    uint32_t end_at;
    uint32_t outcome;
    int accepted;
    int active;
    int finish_called;
    int init_cancel_called;
} HleUdRun;

#if PSP_ORACLE_CASE == HLE_CASE_UTILITY_DIALOGS
static uint8_t s_ud_sd[HLE_UD_SD_BYTES] __attribute__((aligned(64)));
static uint32_t s_ud_sd_size_info[HLE_UD_SD_SIZE_INFO_WORDS] __attribute__((aligned(64)));
#endif
#if HLE_UD_WITH_NETCONF
static uint8_t s_ud_nc[2][HLE_UD_NC_BYTES] __attribute__((aligned(64)));
static uint8_t s_ud_nc_adhoc[16] __attribute__((aligned(64)));
#endif
#if HLE_UD_WITH_GAMEDATA
static uint8_t s_ud_gd[2][HLE_UD_GD_BYTES] __attribute__((aligned(64)));
#endif
#if HLE_UD_WITH_SHARING
static uint8_t s_ud_gs[2][HLE_UD_GS_BYTES] __attribute__((aligned(64)));
static uint8_t s_ud_gs_data[HLE_UD_GS_DATA_BYTES] __attribute__((aligned(64)));
static struct productStruct s_ud_product;
#endif
#if !HLE_UD_ATTENDED
static uint8_t s_ud_msg[HLE_UD_MSG_BYTES] __attribute__((aligned(64)));
#endif
#if HLE_UD_WITH_GAMEDATA
static SceIoDirent s_ud_dirent;
static char s_ud_names[HLE_UD_CLEAN_FILES][HLE_UD_NAME_BYTES];
static char s_ud_path[sizeof(HLE_UD_GD_DIR) + 1u + HLE_UD_NAME_BYTES];
_Static_assert(sizeof(s_ud_path) >= sizeof(HLE_UD_GD_DIR) + HLE_UD_NAME_BYTES,
               "a file path is the directory, a slash, a name of at most 63 bytes and a NUL");
#endif
static uint32_t s_ud_stuck;
static uint32_t s_ud_fail;

static void hle_ud_put32(uint8_t *block, uint32_t offset, uint32_t value)
{
    memcpy(block + offset, &value, sizeof(value));
}

static uint32_t hle_ud_get32(const uint8_t *block, uint32_t offset)
{
    uint32_t value;
    memcpy(&value, block + offset, sizeof(value));
    return value;
}

#if HLE_UD_WITH_SHARING || HLE_UD_WITH_GAMEDATA
/* A NUL-terminated text into a zeroed field; every text here is shorter than its field. */
static void hle_ud_put_text(uint8_t *block, uint32_t offset, const char *text)
{
    memcpy(block + offset, text, strlen(text) + 1u);
}
#endif

/* The common header (pspUtilityDialogCommon), filled as case 104 fills it. */
static void hle_ud_common(uint8_t *block, uint32_t bytes)
{
    memset(block, 0, bytes);
    hle_ud_put32(block, 0x00u, bytes);        /* size */
    hle_ud_put32(block, 0x04u, 1u);           /* language: English */
    hle_ud_put32(block, 0x08u, 1u);           /* buttonSwap: cross accepts */
    hle_ud_put32(block, 0x0cu, 17u);          /* graphics thread priority */
    hle_ud_put32(block, 0x10u, 19u);          /* access thread priority */
    hle_ud_put32(block, 0x14u, 18u);          /* font thread priority */
    hle_ud_put32(block, 0x18u, 16u);          /* sound thread priority */
    hle_ud_put32(block, 0x1cu, HLE_SENTINEL); /* common result: an unwritten word shows */
}

#if PSP_ORACLE_CASE == HLE_CASE_UTILITY_DIALOGS
/* Savedata GETSIZE for a save no game owns, with an empty sizeInfo (no files listed). */
static void hle_ud_fill_savedata(uint8_t *block)
{
    hle_ud_common(block, HLE_UD_SD_BYTES);
    hle_ud_put32(block, 0x30u, 22u);          /* mode 22: GETSIZE */
    hle_ud_put32(block, 0x34u, HLE_SENTINEL); /* bind */
    hle_ud_put_text(block, 0x3cu, HLE_UD_SD_GAME_NAME);
    hle_ud_put_text(block, 0x4cu, HLE_UD_SD_SAVE_NAME);
    for (uint32_t i = 0; i < HLE_UD_SD_SIZE_INFO_WORDS; i++) {
        s_ud_sd_size_info[i] = i < 4u ? 0u : HLE_SENTINEL;
    }
    hle_ud_put32(block, 0x5fcu, (uint32_t)(uintptr_t)s_ud_sd_size_info);
}

#endif
#if HLE_UD_WITH_NETCONF
/* Netconf action 0 (connect to an access point), no ad hoc group, hotspot 0, wifisp 0. */
static void hle_ud_fill_netconf(uint8_t *block)
{
    hle_ud_common(block, HLE_UD_NC_BYTES);
    memset(s_ud_nc_adhoc, 0, sizeof(s_ud_nc_adhoc));
    hle_ud_put32(block, 0x30u, (uint32_t)PSP_NETCONF_ACTION_CONNECTAP);
    hle_ud_put32(block, 0x34u, (uint32_t)(uintptr_t)s_ud_nc_adhoc);
    hle_ud_put32(block, 0x38u, 0u);           /* hotspot: off */
    hle_ud_put32(block, 0x3cu, 0u);           /* hotspot_connected: an output */
    hle_ud_put32(block, 0x40u, 0u);           /* wifisp: off */
}
#endif

#if HLE_UD_WITH_GAMEDATA
/* The gamedata install block, mode 0 (no prompt), into the probe-owned directory. */
static void hle_ud_fill_gamedata(uint8_t *block)
{
    hle_ud_common(block, HLE_UD_GD_BYTES);
    hle_ud_put32(block, 0x30u, 0u);
    hle_ud_put_text(block, 0x34u, HLE_UD_GD_GAME_NAME);
    hle_ud_put_text(block, 0x44u, HLE_UD_GD_DATA_NAME);
    hle_ud_put_text(block, 0x58u, "Nakagawa oracle probe");
    hle_ud_put_text(block, 0xd8u, "Probe data");
    hle_ud_put_text(block, 0x158u, "Synthetic probe install");
    block[0x558u] = 1u;                       /* parental level */
    hle_ud_put32(block, 0x55cu, HLE_SENTINEL); /* progress */
    hle_ud_put32(block, 0x560u, HLE_SENTINEL);
    hle_ud_put32(block, 0x564u, HLE_SENTINEL);
}

#endif
#if HLE_UD_WITH_SHARING
/* Game sharing, single send, the probe's pattern bytes in memory. */
static void hle_ud_fill_sharing(uint8_t *block)
{
    hle_ud_common(block, HLE_UD_GS_BYTES);
    for (uint32_t i = 0; i < HLE_UD_GS_DATA_BYTES; i++) {
        s_ud_gs_data[i] = (uint8_t)(i * 0x3Bu + 0x11u);
    }
    hle_ud_put_text(block, 0x38u, HLE_UD_GS_NAME);
    hle_ud_put32(block, 0x4cu, HLE_SENTINEL); /* result */
    hle_ud_put32(block, 0x54u, (uint32_t)PSP_UTILITY_GAMESHARING_MODE_SINGLE);
    hle_ud_put32(block, 0x58u, (uint32_t)PSP_UTILITY_GAMESHARING_DATA_TYPE_MEMORY);
    hle_ud_put32(block, 0x5cu, (uint32_t)(uintptr_t)s_ud_gs_data);
    hle_ud_put32(block, 0x60u, HLE_UD_GS_DATA_BYTES);
}
#endif

#if PSP_ORACLE_CASE == HLE_CASE_UTILITY_DIALOGS
static const HleUdType k_ud_savedata = {
    "savedata", nkUtilSavedataInitStart, nkUtilSavedataGetStatus, nkUtilSavedataUpdate,
    nkUtilSavedataShutdownStart, hle_ud_fill_savedata, s_ud_sd, s_ud_sd, 0x34u,
};
#endif
#if HLE_UD_WITH_GAMEDATA
static const HleUdType k_ud_gamedata = {
    "gamedata", nkUtilGamedataInstallInitStart, nkUtilGamedataInstallGetStatus,
    nkUtilGamedataInstallUpdate, nkUtilGamedataInstallShutdownStart, hle_ud_fill_gamedata,
    s_ud_gd[0], s_ud_gd[1], 0x55cu,
};
#endif
#if HLE_UD_WITH_NETCONF
static const HleUdType k_ud_netconf = {
    "netconf", nkUtilNetconfInitStart, nkUtilNetconfGetStatus, nkUtilNetconfUpdate,
    nkUtilNetconfShutdownStart, hle_ud_fill_netconf, s_ud_nc[0], s_ud_nc[1], 0x3cu,
};
#endif
#if HLE_UD_WITH_SHARING
static const HleUdType k_ud_sharing = {
    "sharing", nkUtilGameSharingInitStart, nkUtilGameSharingGetStatus, nkUtilGameSharingUpdate,
    nkUtilGameSharingShutdownStart, hle_ud_fill_sharing, s_ud_gs[0], s_ud_gs[1], 0x4cu,
};
#endif

static void hle_ud_skip(const char *case_id, uint32_t reason, uint32_t count)
{
    uint32_t zeros[HLE_MAX_WORDS];
    memset(zeros, 0, sizeof(zeros));
    hle_record(case_id, "SKIP", reason, zeros, count);
}

/* A step marker named for the dialog type, "<type>-<what>". */
static void hle_ud_step(const HleUdType *t, const char *what)
{
    static char step[48];
    snprintf(step, sizeof(step), "%s-%s", t->tag, what);
    hle_step(step);
}

static uint32_t hle_ud_code(int status)
{
    return (status >= HLE_UD_STATUS_NONE && status <= HLE_UD_STATUS_SHUTDOWN) ? (uint32_t)status
                                                                               : 0xFFu;
}

static void hle_ud_begin(HleUdRun *r, const HleUdType *t)
{
    memset(r, 0, sizeof(*r));
    r->t = t;
    r->sd_rc = HLE_SENTINEL;
    r->sd_at = HLE_SENTINEL;
    r->sd_status = HLE_SENTINEL;
    r->outcome = HLE_UD_OUT_STUCK;
    for (uint32_t i = 0; i < HLE_UD_CHANGE_SLOTS; i++) {
        r->change[i] = HLE_SENTINEL;
    }
}

/* One poll: the vblank and GetStatus, kept in memory (nothing is written to host0 here). */
static int hle_ud_poll(HleUdRun *r)
{
    const uint32_t at = sceDisplayGetVcount() - r->v0;
    const int status = r->t->get_status();
    if (r->polls == 0u || status != r->last) {
        if (r->changes < HLE_UD_CHANGE_SLOTS) {
            r->change[r->changes] = (at << 8) | hle_ud_code(status);
        }
        r->changes++;
    }
    r->polls++;
    r->last = status;
    r->end_at = at;
    if (status >= HLE_UD_STATUS_INIT && status <= HLE_UD_STATUS_SHUTDOWN) {
        r->active = 1;
    }
    return status;
}

#if !HLE_UD_ATTENDED
/* A ShutdownStart from a poll loop: its marker, then the vblank, then the call. */
static void hle_ud_shutdown(HleUdRun *r, int status)
{
    hle_ud_step(r->t, "shutdown");
    const uint32_t at = sceDisplayGetVcount() - r->v0;
    const int rc = r->t->shutdown();
    if (r->sd_calls == 0u) {
        r->sd_rc = (uint32_t)rc;
        r->sd_at = at;
        r->sd_status = (uint32_t)status;
    }
    r->sd_calls++;
    if (rc >= 0) {
        r->accepted = 1;
    }
}

/* Drive the dialog to NONE, at most HLE_UD_POLL_LIMIT polls one vblank apart. */
static void hle_ud_drive(HleUdRun *r)
{
    uint32_t running = 0;
    uint32_t initial = 0;
    uint32_t idle = 0;
    r->outcome = HLE_UD_OUT_STUCK;
    for (uint32_t i = 0; i < HLE_UD_POLL_LIMIT; i++) {
        const int status = hle_ud_poll(r);
        if (status < 0) {
            r->outcome = HLE_UD_OUT_STATUS_ERROR;
            return;
        }
        if (status == HLE_UD_STATUS_NONE) {
            idle++;
            if (r->accepted) {
                r->outcome = HLE_UD_OUT_NONE;
                return;
            }
            if (r->active || idle >= HLE_UD_CANCEL_POLLS) {
                r->outcome = HLE_UD_OUT_SELF_NONE;
                return;
            }
        } else if (status == HLE_UD_STATUS_RUNNING) {
            running++;
            if (!r->accepted && r->sd_calls < HLE_UD_RUN_SHUTDOWNS &&
                running >= HLE_UD_CANCEL_POLLS * (r->sd_calls + 1u)) {
                hle_ud_shutdown(r, status);
            } else {
                (void)r->t->update(1);
                r->updates++;
            }
        } else if (status == HLE_UD_STATUS_FINISHED) {
            if (!r->accepted && !r->finish_called) {
                r->finish_called = 1;
                hle_ud_shutdown(r, status);
            }
        } else if (status == HLE_UD_STATUS_INIT) {
            initial++;
            if (!r->accepted && !r->init_cancel_called && initial >= HLE_UD_INIT_CANCEL_POLLS) {
                r->init_cancel_called = 1;
                hle_ud_shutdown(r, status);
            }
        }
        (void)sceDisplayWaitVblankStart();
    }
}

/* Poll until the dialog is in `want`, at most HLE_UD_REACH_POLLS polls; returns the status the
   last poll read. Update(1) is called only on the way to FINISHED, and a dialog still RUNNING
   after HLE_UD_CANCEL_POLLS polls has not reached FINISHED. A status past `want` ends the
   search. */
static int hle_ud_reach(HleUdRun *r, int want)
{
    uint32_t running = 0;
    int status = -1;
    for (uint32_t i = 0; i < HLE_UD_REACH_POLLS; i++) {
        status = hle_ud_poll(r);
        if (status == want || status < 0) {
            return status;
        }
        if (status == HLE_UD_STATUS_NONE) {
            if (r->active) {
                return status;
            }
        } else if (status > want) {
            return status;
        } else if (status == HLE_UD_STATUS_RUNNING) {
            running++;
            if (running >= HLE_UD_CANCEL_POLLS) {
                return status;
            }
            (void)r->t->update(1);
            r->updates++;
        }
        (void)sceDisplayWaitVblankStart();
    }
    return status;
}
#endif

static uint32_t hle_ud_stuck_reason(uint32_t reason)
{
    return reason ? reason : (s_ud_stuck ? HLE_UD_SKIP_STUCK : 0u);
}

static void hle_ud_settle(const HleUdRun *r)
{
    if (r->outcome == HLE_UD_OUT_STUCK || r->outcome == HLE_UD_OUT_STATUS_ERROR) {
        s_ud_stuck++;
        s_ud_fail++;
    }
}

#if !HLE_UD_ATTENDED
/* Item 1 and 3: one dialog from InitStart back to NONE, with each status change's vblank. */
static void hle_ud_timing(const char *case_id, const HleUdType *t, uint32_t reason)
{
    reason = hle_ud_stuck_reason(reason);
    if (reason) {
        hle_ud_skip(case_id, reason, HLE_UD_TIMING_WORDS);
        return;
    }
    HleUdRun r;
    uint32_t out[HLE_UD_TIMING_WORDS];
    hle_ud_begin(&r, t);
    t->fill(t->first);
    hle_step(case_id);
    r.v0 = sceDisplayGetVcount();
    r.init_rc = t->init(t->first);
    if (r.init_rc < 0) {
        (void)hle_ud_poll(&r);
        r.outcome = HLE_UD_OUT_REFUSED;
    } else {
        hle_ud_drive(&r);
    }
    hle_ud_settle(&r);
    out[0] = (uint32_t)r.init_rc;
    out[1] = r.outcome;
    out[2] = r.polls;
    out[3] = r.updates;
    out[4] = r.sd_rc;
    out[5] = r.sd_at;
    out[6] = r.sd_status;
    out[7] = r.sd_calls;
    out[8] = hle_ud_get32(t->first, 0x1cu);
    out[9] = hle_ud_get32(t->first, t->output_offset);
    out[10] = (uint32_t)r.last;
    out[11] = r.end_at;
    out[12] = r.changes;
    for (uint32_t i = 0; i < HLE_UD_CHANGE_SLOTS; i++) {
        out[HLE_UD_TIMING_HEAD + i] = r.change[i];
    }
    hle_record(case_id, "PASS", (uint32_t)r.init_rc, out, HLE_UD_TIMING_WORDS);
}

/* Item 2: the wrong-state calls in one state, on a fresh dialog, then the drive back to NONE. */
static void hle_ud_state(const char *case_id, const HleUdType *t, int state, uint32_t reason)
{
    reason = hle_ud_stuck_reason(reason);
    if (reason) {
        hle_ud_skip(case_id, reason, HLE_UD_STATE_WORDS);
        return;
    }
    HleUdRun r;
    uint32_t out[HLE_UD_STATE_WORDS];
    for (uint32_t i = 0; i < HLE_UD_STATE_WORDS; i++) {
        out[i] = HLE_SENTINEL;
    }
    hle_ud_begin(&r, t);
    t->fill(t->first);
    t->fill(t->second);
    memset(s_ud_msg, 0, sizeof(s_ud_msg));
    hle_step(case_id);
    r.v0 = sceDisplayGetVcount();
    r.init_rc = t->init(t->first);
    out[0] = (uint32_t)r.init_rc;
    if (r.init_rc < 0) {
        out[1] = 2u;
        (void)hle_ud_poll(&r);
        r.outcome = HLE_UD_OUT_REFUSED;
    } else {
        const int want = state == HLE_UD_STATUS_SHUTDOWN ? HLE_UD_STATUS_RUNNING : state;
        int status = hle_ud_reach(&r, want);
        int entry_accepted = 0;
        if (state == HLE_UD_STATUS_SHUTDOWN &&
            (status == HLE_UD_STATUS_RUNNING || status == HLE_UD_STATUS_FINISHED)) {
            hle_ud_step(t, "entry-shutdown");
            const int entry = t->shutdown();
            out[14] = (uint32_t)entry;
            entry_accepted = entry >= 0;
            status = t->get_status();
        } else if ((state == HLE_UD_STATUS_RUNNING || state == HLE_UD_STATUS_FINISHED) &&
                   status == state) {
            /* Both states wait for the caller, so the marker cannot move them on. */
            hle_ud_step(t, "calls");
            status = t->get_status();
        }
        out[3] = (uint32_t)status;
        r.accepted = entry_accepted;
        if (status == state) {
            out[1] = 1u;
            out[2] = r.end_at;
            out[4] = (uint32_t)t->update(1);
            out[5] = (uint32_t)t->get_status();
            out[6] = (uint32_t)t->init(t->second);
            out[7] = (uint32_t)t->get_status();
            out[8] = (uint32_t)nkUtilMsgDialogInitStart(s_ud_msg);
            out[9] = (uint32_t)t->get_status();
            out[10] = (uint32_t)t->shutdown();
            out[11] = (uint32_t)t->get_status();
            out[12] = (uint32_t)t->shutdown();
            out[13] = (uint32_t)t->get_status();
            if ((int)out[6] >= 0) {
                r.accepted = 0;
            }
            if ((int)out[10] >= 0 || (int)out[12] >= 0) {
                r.accepted = 1;
            }
            if ((int)out[8] >= 0) {
                s_ud_stuck++;
                s_ud_fail++;
            }
        } else {
            out[1] = 0u;
        }
        hle_ud_step(t, "drive");
        hle_ud_drive(&r);
    }
    hle_ud_settle(&r);
    out[15] = r.outcome;
    out[16] = r.sd_calls;
    out[17] = r.end_at;
    out[18] = (uint32_t)r.last;
    out[19] = hle_ud_get32(t->first, 0x1cu);
    out[20] = hle_ud_get32(t->second, 0x1cu);
    hle_record(case_id, "PASS", (uint32_t)r.init_rc, out, HLE_UD_STATE_WORDS);
}

static void hle_ud_states(const char *init_id, const char *running_id, const char *finished_id,
                          const char *shutdown_id, const HleUdType *t, uint32_t reason)
{
    hle_ud_state(init_id, t, HLE_UD_STATUS_INIT, reason);
    hle_ud_state(running_id, t, HLE_UD_STATUS_RUNNING, reason);
    hle_ud_state(finished_id, t, HLE_UD_STATUS_FINISHED, reason);
    hle_ud_state(shutdown_id, t, HLE_UD_STATUS_SHUTDOWN, reason);
}
#endif

#if HLE_UD_ATTENDED
#define HLE_UD_ATTEND_POLLS 5400u    /* the attended window: about 90 s of vblanks */
#define HLE_UD_ATTEND_RUN_PROBE 30u  /* the RUNNING poll that gets the RUNNING ShutdownStart */
#define HLE_UD_ATTEND_SLOTS 5u       /* one per status, NONE to SHUTDOWN */
#define HLE_UD_ATTEND_SLOT_WORDS 4u
#define HLE_UD_ATTEND_SD_WORDS 20u
_Static_assert(HLE_UD_ATTEND_SLOTS * HLE_UD_ATTEND_SLOT_WORDS == HLE_UD_ATTEND_SD_WORDS,
               "an attended shutdown record is four words for each status");
_Static_assert(HLE_UD_ATTEND_SD_WORDS <= HLE_MAX_WORDS, "an attended shutdown record fits");

/* The first ShutdownStart made in each status (slot = status code): return, vblank, GetStatus
   just before and just after, HLE_SENTINEL until one is made. */
static uint32_t s_ud_probe[HLE_UD_ATTEND_SD_WORDS];
static int s_ud_probe_made[HLE_UD_ATTEND_SLOTS];

/* An attended ShutdownStart: its marker, then the vblank, GetStatus, the call and GetStatus. */
static void hle_ud_attend_shutdown(HleUdRun *r, int status)
{
    hle_ud_step(r->t, "shutdown");
    const uint32_t at = sceDisplayGetVcount() - r->v0;
    const int before = r->t->get_status();
    const int rc = r->t->shutdown();
    const int after = r->t->get_status();
    if (r->sd_calls == 0u) {
        r->sd_rc = (uint32_t)rc;
        r->sd_at = at;
        r->sd_status = (uint32_t)status;
    }
    r->sd_calls++;
    if (rc >= 0 && status != HLE_UD_STATUS_NONE) {
        r->accepted = 1;
    }
    const uint32_t slot = hle_ud_code(status);
    if (slot < HLE_UD_ATTEND_SLOTS && !s_ud_probe_made[slot]) {
        s_ud_probe_made[slot] = 1;
        s_ud_probe[slot * HLE_UD_ATTEND_SLOT_WORDS] = (uint32_t)rc;
        s_ud_probe[slot * HLE_UD_ATTEND_SLOT_WORDS + 1u] = at;
        s_ud_probe[slot * HLE_UD_ATTEND_SLOT_WORDS + 2u] = (uint32_t)before;
        s_ud_probe[slot * HLE_UD_ATTEND_SLOT_WORDS + 3u] = (uint32_t)after;
    }
}

/* The attended drive: a poll every vblank for at most HLE_UD_ATTEND_POLLS polls until the dialog
   is back at NONE. Update(1) while RUNNING; ShutdownStart once in RUNNING (the probe poll), at
   FINISHED, on the first SHUTDOWN poll and at NONE again. Nothing cancels a RUNNING dialog
   early: only the person at the console ends it. */
static void hle_ud_attend_drive(HleUdRun *r)
{
    uint32_t running = 0;
    uint32_t idle = 0;
    int shutdown_probed = 0;
    r->outcome = HLE_UD_OUT_STUCK;
    for (uint32_t i = 0; i < HLE_UD_ATTEND_POLLS; i++) {
        const int status = hle_ud_poll(r);
        if (status < 0) {
            r->outcome = HLE_UD_OUT_STATUS_ERROR;
            return;
        }
        if (status == HLE_UD_STATUS_NONE) {
            idle++;
            if (r->accepted || r->active || idle >= HLE_UD_CANCEL_POLLS) {
                r->outcome = r->accepted ? HLE_UD_OUT_NONE : HLE_UD_OUT_SELF_NONE;
                hle_ud_attend_shutdown(r, status);
                return;
            }
        } else if (status == HLE_UD_STATUS_RUNNING) {
            running++;
            if (running == HLE_UD_ATTEND_RUN_PROBE && !r->accepted) {
                hle_ud_attend_shutdown(r, status);
            } else {
                (void)r->t->update(1);
                r->updates++;
            }
        } else if (status == HLE_UD_STATUS_FINISHED) {
            if (!r->accepted && !r->finish_called) {
                r->finish_called = 1;
                hle_ud_attend_shutdown(r, status);
            }
        } else if (status == HLE_UD_STATUS_SHUTDOWN) {
            if (!shutdown_probed) {
                shutdown_probed = 1;
                hle_ud_attend_shutdown(r, status);
            }
        }
        (void)sceDisplayWaitVblankStart();
    }
    /* The window ended with the dialog still up: one more ShutdownStart in the status it is
       stuck in, as case 166's stuck dialog got, and the run is recorded as stuck. */
    hle_ud_attend_shutdown(r, r->last);
}

/* One attended run of a dialog type: InitStart, the attended drive, the timing-layout record,
   then the per-status ShutdownStart record. */
static void hle_ud_attended(const char *case_id, const char *shutdown_id, const HleUdType *t,
                            uint32_t reason)
{
    reason = hle_ud_stuck_reason(reason);
    if (reason) {
        hle_ud_skip(case_id, reason, HLE_UD_TIMING_WORDS);
        hle_ud_skip(shutdown_id, reason, HLE_UD_ATTEND_SD_WORDS);
        return;
    }
    HleUdRun r;
    uint32_t out[HLE_UD_TIMING_WORDS];
    for (uint32_t i = 0; i < HLE_UD_ATTEND_SD_WORDS; i++) {
        s_ud_probe[i] = HLE_SENTINEL;
    }
    memset(s_ud_probe_made, 0, sizeof(s_ud_probe_made));
    hle_ud_begin(&r, t);
    t->fill(t->first);
    hle_step(case_id);
    r.v0 = sceDisplayGetVcount();
    r.init_rc = t->init(t->first);
    if (r.init_rc < 0) {
        (void)hle_ud_poll(&r);
        r.outcome = HLE_UD_OUT_REFUSED;
    } else {
        hle_ud_attend_drive(&r);
    }
    hle_ud_settle(&r);
    out[0] = (uint32_t)r.init_rc;
    out[1] = r.outcome;
    out[2] = r.polls;
    out[3] = r.updates;
    out[4] = r.sd_rc;
    out[5] = r.sd_at;
    out[6] = r.sd_status;
    out[7] = r.sd_calls;
    out[8] = hle_ud_get32(t->first, 0x1cu);
    out[9] = hle_ud_get32(t->first, t->output_offset);
    out[10] = (uint32_t)r.last;
    out[11] = r.end_at;
    out[12] = r.changes;
    for (uint32_t i = 0; i < HLE_UD_CHANGE_SLOTS; i++) {
        out[HLE_UD_TIMING_HEAD + i] = r.change[i];
    }
    hle_record(case_id, "PASS", (uint32_t)r.init_rc, out, HLE_UD_TIMING_WORDS);
    hle_record(shutdown_id, "PASS", r.sd_calls, s_ud_probe, HLE_UD_ATTEND_SD_WORDS);
}
#endif

#if HLE_UD_WITH_GAMEDATA
/* The gamedata cells run only with no disc in the drive and no directory of that name. */
static uint32_t hle_ud_gamedata_precheck(void)
{
    SceIoStat st;
    uint32_t out[HLE_UD_PRECHECK_WORDS];
    memset(&st, 0, sizeof(st));
    hle_step("gamedata-precheck-umd");
    const int umd = sceUmdCheckMedium();
    hle_step("gamedata-precheck-dopen");
    const SceUID dfd = sceIoDopen(HLE_UD_GD_DIR);
    out[2] = HLE_SENTINEL;
    if (dfd >= 0) {
        hle_step("gamedata-precheck-dclose");
        out[2] = (uint32_t)sceIoDclose(dfd);
    }
    hle_step("gamedata-precheck-stat");
    const int stat = sceIoGetstat(HLE_UD_GD_DIR, &st);
    uint32_t reason = 0u;
    if (s_ud_stuck) {
        reason = HLE_UD_SKIP_STUCK;
    } else if (umd < 0) {
        reason = HLE_UD_SKIP_UMD_UNKNOWN;
    } else if (umd != 0) {
        reason = HLE_UD_SKIP_UMD_PRESENT;
    } else if (dfd >= 0) {
        reason = HLE_UD_SKIP_DIR_EXISTS;
    } else if ((uint32_t)stat != HLE_UD_PATH_ABSENT) {
        reason = HLE_UD_SKIP_DIR_UNCLEAR;
    }
    out[0] = (uint32_t)umd;
    out[1] = (uint32_t)dfd;
    out[3] = (uint32_t)stat;
    out[4] = reason;
    hle_record("gamedata-precheck", "PASS", reason, out, HLE_UD_PRECHECK_WORDS);
    return reason;
}

/* s_ud_path = HLE_UD_GD_DIR "/" name. A kept name is shorter than HLE_UD_NAME_BYTES (the
   collection checks it), and the copy stops at HLE_UD_NAME_BYTES - 1 bytes in any case, so the
   path always fits: sizeof(HLE_UD_GD_DIR) - 1 + 1 + 63 + 1 <= sizeof(s_ud_path). Built with
   memcpy rather than snprintf, so nothing can be cut short. */
static void hle_ud_file_path(const char *name)
{
    const uint32_t dir = (uint32_t)sizeof(HLE_UD_GD_DIR) - 1u;
    uint32_t len = 0;
    for (; len + 1u < HLE_UD_NAME_BYTES && name[len] != '\0'; len++) {
    }
    memcpy(s_ud_path, HLE_UD_GD_DIR, dir);
    s_ud_path[dir] = '/';
    memcpy(s_ud_path + dir + 1u, name, len);
    s_ud_path[dir + 1u + len] = '\0';
}

/* Remove what the dialog left in the probe-owned directory, then the directory itself. */
static void hle_ud_gamedata_cleanup(uint32_t reason)
{
    if (reason) {
        hle_ud_skip("gamedata-cleanup", HLE_UD_SKIP_NOT_RUN, HLE_UD_CLEANUP_WORDS);
        return;
    }
    uint32_t out[HLE_UD_CLEANUP_WORDS];
    uint32_t sizes[HLE_UD_CLEAN_FILES];
    uint32_t seen = 0;
    uint32_t files = 0;
    uint32_t left = 0;
    memset(sizes, 0, sizeof(sizes));
    for (uint32_t i = 0; i < HLE_UD_CLEANUP_WORDS; i++) {
        out[i] = HLE_SENTINEL;
    }
    hle_step("gamedata-cleanup-dopen");
    const SceUID dfd = sceIoDopen(HLE_UD_GD_DIR);
    out[0] = (uint32_t)dfd;
    if (dfd >= 0) {
        for (uint32_t i = 0; i < HLE_UD_DIR_READS; i++) {
            memset(&s_ud_dirent, 0, sizeof(s_ud_dirent));
            hle_step("gamedata-cleanup-dread");
            if (sceIoDread(dfd, &s_ud_dirent) <= 0) {
                break;
            }
            const char *name = s_ud_dirent.d_name;
            if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
                continue;
            }
            seen++;
            uint32_t len = 0;
            for (; len < HLE_UD_NAME_BYTES && name[len] != '\0'; len++) {
            }
            if (FIO_S_ISREG(s_ud_dirent.d_stat.st_mode) && files < HLE_UD_CLEAN_FILES &&
                len > 0u && len < HLE_UD_NAME_BYTES) {
                memcpy(s_ud_names[files], name, len + 1u);
                sizes[files] = (uint32_t)s_ud_dirent.d_stat.st_size;
                files++;
            } else {
                left++;
            }
        }
        hle_step("gamedata-cleanup-dclose");
        out[4] = (uint32_t)sceIoDclose(dfd);
        for (uint32_t f = 0; f < files; f++) {
            hle_ud_file_path(s_ud_names[f]);
            hle_step("gamedata-cleanup-remove");
            out[HLE_UD_CLEAN_HEAD + f] = (uint32_t)sceIoRemove(s_ud_path);
            out[HLE_UD_CLEAN_HEAD + HLE_UD_CLEAN_FILES + f] = sizes[f];
        }
        hle_step("gamedata-cleanup-rmdir");
        out[5] = (uint32_t)sceIoRmdir(HLE_UD_GD_DIR);
    }
    hle_step("gamedata-cleanup-verify");
    const SceUID again = sceIoDopen(HLE_UD_GD_DIR);
    out[6] = (uint32_t)again;
    if (again >= 0) {
        hle_step("gamedata-cleanup-verify-dclose");
        (void)sceIoDclose(again);
        s_ud_fail++;
    }
    out[1] = seen;
    out[2] = files;
    out[3] = left;
    hle_record("gamedata-cleanup", again < 0 ? "PASS" : "FAIL", (uint32_t)again, out,
               HLE_UD_CLEANUP_WORDS);
}

#if PSP_ORACLE_CASE == HLE_CASE_UTILITY_DIALOGS
static void hle_ud_gamedata(void)
{
    const uint32_t reason = hle_ud_gamedata_precheck();
    hle_ud_timing("gamedata-timing", &k_ud_gamedata, reason);
    hle_ud_states("gamedata-state-init", "gamedata-state-running", "gamedata-state-finished",
                  "gamedata-state-shutdown", &k_ud_gamedata, reason);
    hle_ud_gamedata_cleanup(reason);
}
#endif

#endif

#if HLE_UD_WITH_NETCONF
/* Netconf's net setup; *stage counts the calls that succeeded, in order. */
static uint32_t hle_ud_netconf_setup(uint32_t *stage)
{
    uint32_t out[HLE_UD_NET_WORDS];
    if (s_ud_stuck) {
        hle_ud_skip("netconf-setup", HLE_UD_SKIP_STUCK, HLE_UD_NET_WORDS);
        return HLE_UD_SKIP_STUCK;
    }
    for (uint32_t i = 0; i < HLE_UD_NET_WORDS; i++) {
        out[i] = HLE_SENTINEL;
    }
    hle_step("netconf-load-common");
    out[0] = (uint32_t)sceUtilityLoadNetModule(PSP_NET_MODULE_COMMON);
    if ((int)out[0] >= 0) {
        *stage = 1u;
        hle_step("netconf-load-inet");
        out[1] = (uint32_t)sceUtilityLoadNetModule(PSP_NET_MODULE_INET);
    }
    if (*stage == 1u && (int)out[1] >= 0) {
        *stage = 2u;
        hle_step("netconf-net-init");
        out[2] = (uint32_t)sceNetInit(128 * 1024, 42, 4 * 1024, 42, 4 * 1024);
    }
    if (*stage == 2u && (int)out[2] >= 0) {
        *stage = 3u;
        hle_step("netconf-inet-init");
        out[3] = (uint32_t)sceNetInetInit();
    }
    if (*stage == 3u && (int)out[3] >= 0) {
        *stage = 4u;
        hle_step("netconf-apctl-init");
        out[4] = (uint32_t)sceNetApctlInit(0x8000, 48);
    }
    if (*stage == 4u && (int)out[4] >= 0) {
        *stage = HLE_UD_NET_STEPS;
    }
    const uint32_t result = *stage == HLE_UD_NET_STEPS ? 0u : out[*stage];
    hle_record("netconf-setup", "PASS", result, out, HLE_UD_NET_WORDS);
    return *stage == HLE_UD_NET_STEPS ? 0u : HLE_UD_SKIP_NET_SETUP;
}

static void hle_ud_netconf_teardown(uint32_t stage, uint32_t skipped)
{
    uint32_t out[HLE_UD_NET_WORDS];
    if (skipped) {
        hle_ud_skip("netconf-teardown", skipped, HLE_UD_NET_WORDS);
        return;
    }
    for (uint32_t i = 0; i < HLE_UD_NET_WORDS; i++) {
        out[i] = HLE_SENTINEL;
    }
    if (stage >= 5u) {
        hle_step("netconf-apctl-term");
        out[0] = (uint32_t)sceNetApctlTerm();
    }
    if (stage >= 4u) {
        hle_step("netconf-inet-term");
        out[1] = (uint32_t)sceNetInetTerm();
    }
    if (stage >= 3u) {
        hle_step("netconf-net-term");
        out[2] = (uint32_t)sceNetTerm();
    }
    if (stage >= 2u) {
        hle_step("netconf-unload-inet");
        out[3] = (uint32_t)sceUtilityUnloadNetModule(PSP_NET_MODULE_INET);
    }
    if (stage >= 1u) {
        hle_step("netconf-unload-common");
        out[4] = (uint32_t)sceUtilityUnloadNetModule(PSP_NET_MODULE_COMMON);
    }
    hle_record("netconf-teardown", "PASS", stage, out, HLE_UD_NET_WORDS);
}

#if !HLE_UD_ATTENDED
static void hle_ud_netconf(void)
{
    uint32_t stage = 0;
    const uint32_t reason = hle_ud_netconf_setup(&stage);
    hle_ud_timing("netconf-timing", &k_ud_netconf, reason);
    hle_ud_states("netconf-state-init", "netconf-state-running", "netconf-state-finished",
                  "netconf-state-shutdown", &k_ud_netconf, reason);
    hle_ud_netconf_teardown(stage, reason == HLE_UD_SKIP_STUCK ? reason : 0u);
}
#endif
#endif

#if HLE_UD_WITH_SHARING
/* Game sharing's ad hoc setup: init calls only, no group is created or joined here. */
static uint32_t hle_ud_sharing_setup(uint32_t *stage)
{
    uint32_t out[HLE_UD_NET_WORDS];
    if (s_ud_stuck) {
        hle_ud_skip("sharing-setup", HLE_UD_SKIP_STUCK, HLE_UD_NET_WORDS);
        return HLE_UD_SKIP_STUCK;
    }
    for (uint32_t i = 0; i < HLE_UD_NET_WORDS; i++) {
        out[i] = HLE_SENTINEL;
    }
    memset(&s_ud_product, 0, sizeof(s_ud_product));
    memcpy(s_ud_product.product, HLE_UD_PRODUCT, sizeof(s_ud_product.product));
    hle_step("sharing-load-common");
    out[0] = (uint32_t)sceUtilityLoadNetModule(PSP_NET_MODULE_COMMON);
    if ((int)out[0] >= 0) {
        *stage = 1u;
        hle_step("sharing-load-adhoc");
        out[1] = (uint32_t)sceUtilityLoadNetModule(PSP_NET_MODULE_ADHOC);
    }
    if (*stage == 1u && (int)out[1] >= 0) {
        *stage = 2u;
        hle_step("sharing-net-init");
        out[2] = (uint32_t)sceNetInit(128 * 1024, 42, 4 * 1024, 42, 4 * 1024);
    }
    if (*stage == 2u && (int)out[2] >= 0) {
        *stage = 3u;
        hle_step("sharing-adhoc-init");
        out[3] = (uint32_t)sceNetAdhocInit();
    }
    if (*stage == 3u && (int)out[3] >= 0) {
        *stage = 4u;
        hle_step("sharing-adhocctl-init");
        out[4] = (uint32_t)sceNetAdhocctlInit(0x2000, 0x20, &s_ud_product);
    }
    if (*stage == 4u && (int)out[4] >= 0) {
        *stage = HLE_UD_NET_STEPS;
    }
    const uint32_t result = *stage == HLE_UD_NET_STEPS ? 0u : out[*stage];
    hle_record("sharing-setup", "PASS", result, out, HLE_UD_NET_WORDS);
    return *stage == HLE_UD_NET_STEPS ? 0u : HLE_UD_SKIP_NET_SETUP;
}

static void hle_ud_sharing_teardown(uint32_t stage, uint32_t skipped)
{
    uint32_t out[HLE_UD_NET_WORDS];
    if (skipped) {
        hle_ud_skip("sharing-teardown", skipped, HLE_UD_NET_WORDS);
        return;
    }
    for (uint32_t i = 0; i < HLE_UD_NET_WORDS; i++) {
        out[i] = HLE_SENTINEL;
    }
    if (stage >= 5u) {
        hle_step("sharing-adhocctl-term");
        out[0] = (uint32_t)sceNetAdhocctlTerm();
    }
    if (stage >= 4u) {
        hle_step("sharing-adhoc-term");
        out[1] = (uint32_t)sceNetAdhocTerm();
    }
    if (stage >= 3u) {
        hle_step("sharing-net-term");
        out[2] = (uint32_t)sceNetTerm();
    }
    if (stage >= 2u) {
        hle_step("sharing-unload-adhoc");
        out[3] = (uint32_t)sceUtilityUnloadNetModule(PSP_NET_MODULE_ADHOC);
    }
    if (stage >= 1u) {
        hle_step("sharing-unload-common");
        out[4] = (uint32_t)sceUtilityUnloadNetModule(PSP_NET_MODULE_COMMON);
    }
    hle_record("sharing-teardown", "PASS", stage, out, HLE_UD_NET_WORDS);
}

#if !HLE_UD_ATTENDED
static void hle_ud_sharing(void)
{
    uint32_t stage = 0;
    const uint32_t reason = hle_ud_sharing_setup(&stage);
    hle_ud_timing("sharing-timing", &k_ud_sharing, reason);
    hle_ud_states("sharing-state-init", "sharing-state-running", "sharing-state-finished",
                  "sharing-state-shutdown", &k_ud_sharing, reason);
    hle_ud_sharing_teardown(stage, reason == HLE_UD_SKIP_STUCK ? reason : 0u);
}
#endif
#endif

#if PSP_ORACLE_CASE == HLE_CASE_UTILITY_DIALOGS
static int hle_run(void)
{
    hle_ud_timing("savedata-timing-r1", &k_ud_savedata, 0u);
    hle_ud_timing("savedata-timing-r2", &k_ud_savedata, 0u);
    hle_ud_timing("savedata-timing-r3", &k_ud_savedata, 0u);
    hle_ud_gamedata();
    hle_ud_netconf();
    hle_ud_sharing();
    return s_ud_fail == 0u;
}
#endif

#if PSP_ORACLE_CASE == HLE_CASE_UTILITY_NETCONF_SHARING
/* Game sharing first, netconf last: netconf stuck RUNNING on boot 204 (case 161), and a stuck
   dialog makes every later dialog cell SKIP 5, so sharing runs before it. No savedata or gamedata
   install dialog is built in, and no message dialog is meant to open (size-0 block only). */
static int hle_run(void)
{
    hle_ud_sharing();
    hle_ud_netconf();
    return s_ud_fail == 0u;
}
#endif

#if PSP_ORACLE_CASE == HLE_CASE_UTILITY_ATTENDED_NETCONF
/* Attended: netconf alone (no game sharing before it), dismissed by the person at the console. */
static int hle_run(void)
{
    uint32_t stage = 0;
    const uint32_t reason = hle_ud_netconf_setup(&stage);
    hle_ud_attended("netconf-attended", "netconf-attended-shutdown", &k_ud_netconf, reason);
    hle_ud_netconf_teardown(stage, 0u);
    return s_ud_fail == 0u;
}
#endif

#if PSP_ORACLE_CASE == HLE_CASE_UTILITY_ATTENDED_SHARING
/* Attended: game sharing alone, dismissed by the person at the console. */
static int hle_run(void)
{
    uint32_t stage = 0;
    const uint32_t reason = hle_ud_sharing_setup(&stage);
    hle_ud_attended("sharing-attended", "sharing-attended-shutdown", &k_ud_sharing, reason);
    hle_ud_sharing_teardown(stage, 0u);
    return s_ud_fail == 0u;
}
#endif

#if PSP_ORACLE_CASE == HLE_CASE_UTILITY_ATTENDED_GAMEDATA
/* Attended: the gamedata install dialog alone, after its precheck (no disc, no directory),
   dismissed by the person at the console; the probe-owned directory is cleaned up after. */
static int hle_run(void)
{
    const uint32_t reason = hle_ud_gamedata_precheck();
    hle_ud_attended("gamedata-attended", "gamedata-attended-shutdown", &k_ud_gamedata, reason);
    hle_ud_gamedata_cleanup(reason);
    return s_ud_fail == 0u;
}
#endif

#endif /* HLE_CASE_UTILITY_DIALOGS */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_IO_SEEK

/* #1380 (I1380-1): seeks on a flash0: file, sceIoIoctl file commands on a probe-owned ms0: file
   and on disc0:/UMD_DATA.BIN, and sceIoWrite on a descriptor opened without PSP_O_WRONLY.

   Read-only on flash0: and disc0:. The only writes are to ms0:/NKIOSK01, a directory the probe
   creates and removes (every ms0: row is SKIP when it already exists, so nothing that is not
   the probe's is touched): the 16-byte synthetic file the ioctl cells use, and two 4-byte
   writes on descriptors opened without PSP_O_WRONLY. Every value recorded is a return value,
   a 64-bit position as (low, high) words, a flag or a word of the probe's own synthetic data;
   no byte of a flash0: or disc0: file is recorded. Every row is emitted on every run with a
   fixed word count; a word that does not apply is HLE_SENTINEL. Before each seek the position
   is set to 8, so a refused seek's effect on the position is visible.

   Order: flash0: rows, ms0: rows, then the disc0: ioctl rows last. sceIoIoctl cannot be
   bounded, and a UMD driver call that waits on the drive would be the one that could hang a
   kernel wait, so it runs after everything else is recorded (POWER RISK, low: PSP-IO-EOF-002
   already seeks on disc0: without a hang). The only loop is a read-to-end of the flash0: file,
   bounded to HLE_IS_READ_CAP chunks. */

#define HLE_IS_FLASH "flash0:/font/ltn0.pgf"
#define HLE_IS_UMD "disc0:/UMD_DATA.BIN"
#define HLE_IS_DIR "ms0:/NKIOSK01"
#define HLE_IS_FILE HLE_IS_DIR "/e.bin"
#define HLE_IS_MISSING HLE_IS_DIR "/missing.bin"
#define HLE_IS_FILE_SIZE 16u
#define HLE_IS_READ_CHUNK 4096u
#define HLE_IS_READ_CAP 512u
#define HLE_IS_PRE 8
#define HLE_IS_IOCTL_SEEK 0x01010005u
#define HLE_IS_IOCTL_GETPOS 0x01020004u
#define HLE_IS_IOCTL_SECTOR 0x01020003u
#define HLE_IS_IOCTL_START 0x01020006u
#define HLE_IS_IOCTL_SIZE 0x01020007u
#define HLE_IS_IOCTL_READ 0x01030008u

typedef struct {
    uint64_t offset;
    uint32_t unknown;
    uint32_t whence;
} hle_is_seek_args;

static uint8_t s_hle_is_buf[HLE_IS_READ_CHUNK] __attribute__((aligned(64)));
static uint32_t s_hle_is_out[16] __attribute__((aligned(64)));

static void hle_is_pair(uint32_t *w, SceOff r)
{
    w[0] = (uint32_t)((uint64_t)r & 0xffffffffu);
    w[1] = (uint32_t)((uint64_t)r >> 32);
}

static void hle_is_skip(const char *row, uint32_t count, uint32_t result)
{
    uint32_t w[HLE_MAX_WORDS];
    for (uint32_t i = 0; i < count; i++) w[i] = HLE_SENTINEL;
    hle_record(row, "SKIP", result, w, count);
}

/* One flash0: seek row, 5 words: the seek's return (low, high; high is HLE_SENTINEL for the
   32-bit call), the position after it (SEEK_CUR 0, low, high) and the return of the SET 8
   that preceded it. kind 0 = literal offset, 1 = size + 16, 2 = -(size + 1). */
static void hle_is_flash_seek(const char *row, SceUID fd, int wide, int whence, int kind,
                              int64_t literal, int64_t size)
{
    uint32_t w[5];
    hle_step(row);
    int64_t offset = literal;
    if (kind == 1) offset = size + 16;
    if (kind == 2) offset = -(size + 1);
    w[4] = (uint32_t)sceIoLseek(fd, HLE_IS_PRE, PSP_SEEK_SET);
    if (wide) {
        hle_is_pair(&w[0], sceIoLseek(fd, offset, whence));
    } else {
        w[0] = (uint32_t)sceIoLseek32(fd, (int)offset, whence);
        w[1] = HLE_SENTINEL;
    }
    hle_is_pair(&w[2], sceIoLseek(fd, 0, PSP_SEEK_CUR));
    hle_record(row, "PASS", w[0], w, 5u);
}

static void hle_is_flash(void)
{
    uint32_t w[5];
    hle_step("io-seek-flash-open");
    const SceUID fd = sceIoOpen(HLE_IS_FLASH, PSP_O_RDONLY, 0);
    if (fd < 0) {
        static const char *const flash_rows[10] = {
            "io-seek-flash-s64-set-neg1", "io-seek-flash-s64-set-past",
            "io-seek-flash-s64-end-plus16", "io-seek-flash-s64-end-minus-size1",
            "io-seek-flash-s64-set-2p32", "io-seek-flash-s64-set-ffffffff",
            "io-seek-flash-s32-set-neg1", "io-seek-flash-s32-set-past",
            "io-seek-flash-s32-end-plus16", "io-seek-flash-s32-end-minus-size1",
        };
        hle_is_skip("io-seek-flash-open", 3u, (uint32_t)fd);
        for (unsigned i = 0; i < 10u; i++) hle_is_skip(flash_rows[i], 5u, (uint32_t)fd);
        hle_is_skip("io-seek-flash-close", 1u, (uint32_t)fd);
        return;
    }
    /* The size comes from SEEK_END; the file is then read to its end (bytes discarded) and the
       two are compared, so the record says only whether they match. */
    const int64_t size = sceIoLseek(fd, 0, PSP_SEEK_END);
    (void)sceIoLseek(fd, 0, PSP_SEEK_SET);
    int64_t total = 0;
    for (uint32_t i = 0; i < HLE_IS_READ_CAP; i++) {
        const int got = sceIoRead(fd, s_hle_is_buf, HLE_IS_READ_CHUNK);
        if (got <= 0) break;
        total += got;
    }
    w[0] = (uint32_t)fd;
    w[1] = (size > 0 && total == size) ? 1u : 0u;
    w[2] = (uint32_t)sceIoLseek32(fd, 0, PSP_SEEK_SET);
    hle_record("io-seek-flash-open", "PASS", (uint32_t)fd, w, 3u);

    hle_is_flash_seek("io-seek-flash-s64-set-neg1", fd, 1, PSP_SEEK_SET, 0, -1, size);
    hle_is_flash_seek("io-seek-flash-s64-set-past", fd, 1, PSP_SEEK_SET, 1, 0, size);
    hle_is_flash_seek("io-seek-flash-s64-end-plus16", fd, 1, PSP_SEEK_END, 0, 16, size);
    hle_is_flash_seek("io-seek-flash-s64-end-minus-size1", fd, 1, PSP_SEEK_END, 2, 0, size);
    hle_is_flash_seek("io-seek-flash-s64-set-2p32", fd, 1, PSP_SEEK_SET, 0, 0x100000000ll, size);
    hle_is_flash_seek("io-seek-flash-s64-set-ffffffff", fd, 1, PSP_SEEK_SET, 0, 0xffffffffll,
                      size);
    hle_is_flash_seek("io-seek-flash-s32-set-neg1", fd, 0, PSP_SEEK_SET, 0, -1, size);
    hle_is_flash_seek("io-seek-flash-s32-set-past", fd, 0, PSP_SEEK_SET, 1, 0, size);
    hle_is_flash_seek("io-seek-flash-s32-end-plus16", fd, 0, PSP_SEEK_END, 0, 16, size);
    hle_is_flash_seek("io-seek-flash-s32-end-minus-size1", fd, 0, PSP_SEEK_END, 2, 0, size);

    hle_step("io-seek-flash-close");
    w[0] = (uint32_t)sceIoClose(fd);
    hle_record("io-seek-flash-close", "PASS", w[0], w, 1u);
}

/* ioctl seek to `offset` from SEEK_SET. Returns the ioctl's result. */
static int hle_is_ioctl_seek(SceUID fd, uint64_t offset)
{
    hle_is_seek_args args;
    args.offset = offset;
    args.unknown = 0;
    args.whence = PSP_SEEK_SET;
    return sceIoIoctl(fd, HLE_IS_IOCTL_SEEK, &args, (int)sizeof(args), NULL, 0);
}

/* A query ioctl with no input and an out buffer pre-filled with HLE_SENTINEL, from a position
   of 8 (0 for the read). w = [result, out0, out1, position low, position high]. */
static void hle_is_ioctl_query(uint32_t *w, SceUID fd, uint32_t cmd)
{
    (void)sceIoLseek(fd, cmd == HLE_IS_IOCTL_READ ? 0 : HLE_IS_PRE, PSP_SEEK_SET);
    s_hle_is_out[0] = HLE_SENTINEL;
    s_hle_is_out[1] = HLE_SENTINEL;
    w[0] = (uint32_t)sceIoIoctl(fd, cmd, NULL, 0, s_hle_is_out, cmd == HLE_IS_IOCTL_READ ? 4 : 8);
    w[1] = s_hle_is_out[0];
    w[2] = s_hle_is_out[1];
    hle_is_pair(&w[3], sceIoLseek(fd, 0, PSP_SEEK_CUR));
}

static const char *const k_hle_is_seek_rows[4] = {
    "io-seek-ms-ioctl-set-neg1", "io-seek-ms-ioctl-set-8", "io-seek-ms-ioctl-set-16",
    "io-seek-ms-ioctl-set-32",
};
static const char *const k_hle_is_query_rows[5] = {
    "io-seek-ms-ioctl-getpos", "io-seek-ms-ioctl-sector", "io-seek-ms-ioctl-startsector",
    "io-seek-ms-ioctl-size", "io-seek-ms-ioctl-read4",
};

/* Rows from the ioctl seeks on (everything after the setup row) as SKIP. */
static void hle_is_ms_skip_rest(uint32_t result)
{
    for (unsigned i = 0; i < 4u; i++) hle_is_skip(k_hle_is_seek_rows[i], 3u, result);
    for (unsigned i = 0; i < 5u; i++) hle_is_skip(k_hle_is_query_rows[i], 5u, result);
    hle_is_skip("io-seek-ms-write-rdonly", 4u, result);
    hle_is_skip("io-seek-ms-write-rdonly-creat", 4u, result);
    hle_is_skip("io-seek-ms-cleanup", 4u, result);
}

static void hle_is_ms(void)
{
    static const uint64_t seek_to[4] = {0xffffffffffffffffull, 8u, 16u, 32u};
    static const uint32_t query_cmds[5] = {
        HLE_IS_IOCTL_GETPOS, HLE_IS_IOCTL_SECTOR, HLE_IS_IOCTL_START, HLE_IS_IOCTL_SIZE,
        HLE_IS_IOCTL_READ,
    };
    uint32_t w[8];
    uint8_t pattern[HLE_IS_FILE_SIZE];
    for (unsigned i = 0; i < HLE_IS_FILE_SIZE; i++) pattern[i] = (uint8_t)(0x40u + i);

    /* If the directory exists it is not the probe's, so nothing below may touch it. */
    hle_step("io-seek-ms-setup");
    const SceUID pre = sceIoDopen(HLE_IS_DIR);
    if (pre >= 0) {
        (void)sceIoDclose(pre);
        hle_is_skip("io-seek-ms-setup", 4u, (uint32_t)pre);
        hle_is_ms_skip_rest((uint32_t)pre);
        return;
    }
    const int made = sceIoMkdir(HLE_IS_DIR, 0777);
    SceUID fd = sceIoOpen(HLE_IS_FILE, PSP_O_RDWR | PSP_O_CREAT | PSP_O_EXCL, 0777);
    int wrote = -1;
    if (fd >= 0) {
        wrote = sceIoWrite(fd, pattern, HLE_IS_FILE_SIZE);
        (void)sceIoClose(fd);
    }
    w[0] = (uint32_t)pre;
    w[1] = (uint32_t)made;
    w[2] = (uint32_t)fd;
    w[3] = (uint32_t)wrote;
    hle_record("io-seek-ms-setup", "PASS", (uint32_t)fd, w, 4u);
    /* Go on only when this probe made the directory and the file. The abort undoes only what
       the probe made: the file only when its O_EXCL open created it, the directory only when
       the mkdir above created it (a failed mkdir may mean the directory is someone else's). */
    if (made < 0 || fd < 0 || wrote != (int)HLE_IS_FILE_SIZE) {
        hle_step("io-seek-ms-setup-abort");
        if (fd >= 0) (void)sceIoRemove(HLE_IS_FILE);
        if (made >= 0) (void)sceIoRmdir(HLE_IS_DIR);
        hle_is_ms_skip_rest((uint32_t)fd);
        return;
    }

    fd = sceIoOpen(HLE_IS_FILE, PSP_O_RDWR, 0777);
    if (fd < 0) {
        for (unsigned i = 0; i < 4u; i++) hle_is_skip(k_hle_is_seek_rows[i], 3u, (uint32_t)fd);
        for (unsigned i = 0; i < 5u; i++) hle_is_skip(k_hle_is_query_rows[i], 5u, (uint32_t)fd);
    } else {
        for (unsigned i = 0; i < 4u; i++) {
            hle_step(k_hle_is_seek_rows[i]);
            (void)sceIoLseek(fd, 0, PSP_SEEK_SET);
            w[0] = (uint32_t)hle_is_ioctl_seek(fd, seek_to[i]);
            hle_is_pair(&w[1], sceIoLseek(fd, 0, PSP_SEEK_CUR));
            hle_record(k_hle_is_seek_rows[i], "PASS", w[0], w, 3u);
        }
        for (unsigned i = 0; i < 5u; i++) {
            hle_step(k_hle_is_query_rows[i]);
            hle_is_ioctl_query(w, fd, query_cmds[i]);
            hle_record(k_hle_is_query_rows[i], "PASS", w[0], w, 5u);
        }
        (void)sceIoClose(fd);
    }

    /* io-seek-ms-write-rdonly: a 4-byte write on a descriptor opened PSP_O_RDONLY. w = open,
       write, close, and 1 when a fresh read of the first 4 bytes differs from the synthetic
       pattern (HLE_SENTINEL when the read-back failed). */
    hle_step("io-seek-ms-write-rdonly");
    fd = sceIoOpen(HLE_IS_FILE, PSP_O_RDONLY, 0777);
    w[0] = (uint32_t)fd;
    w[1] = HLE_SENTINEL;
    w[2] = HLE_SENTINEL;
    w[3] = HLE_SENTINEL;
    if (fd >= 0) {
        static const uint8_t bytes[4] = {0xd0, 0xd1, 0xd2, 0xd3};
        w[1] = (uint32_t)sceIoWrite(fd, bytes, 4);
        w[2] = (uint32_t)sceIoClose(fd);
        const SceUID rd = sceIoOpen(HLE_IS_FILE, PSP_O_RDONLY, 0777);
        if (rd >= 0) {
            uint8_t back[4] = {0, 0, 0, 0};
            const int got = sceIoRead(rd, back, 4);
            (void)sceIoClose(rd);
            if (got == 4) w[3] = memcmp(back, pattern, 4) != 0 ? 1u : 0u;
        }
    }
    hle_record("io-seek-ms-write-rdonly", fd >= 0 ? "PASS" : "FAIL", (uint32_t)fd, w, 4u);

    /* io-seek-ms-write-rdonly-creat: PSP_O_RDONLY | PSP_O_CREAT on a missing file, a 4-byte
       write, the close, then whether the file exists (the getstat's result). */
    hle_step("io-seek-ms-write-rdonly-creat");
    fd = sceIoOpen(HLE_IS_MISSING, PSP_O_RDONLY | PSP_O_CREAT, 0777);
    w[0] = (uint32_t)fd;
    w[1] = HLE_SENTINEL;
    w[2] = HLE_SENTINEL;
    if (fd >= 0) {
        static const uint8_t bytes[4] = {0xe0, 0xe1, 0xe2, 0xe3};
        w[1] = (uint32_t)sceIoWrite(fd, bytes, 4);
        w[2] = (uint32_t)sceIoClose(fd);
    }
    SceIoStat st;
    memset(&st, 0, sizeof(st));
    hle_step("io-seek-ms-write-rdonly-creat-stat");
    w[3] = (uint32_t)sceIoGetstat(HLE_IS_MISSING, &st);
    hle_record("io-seek-ms-write-rdonly-creat", "PASS", (uint32_t)fd, w, 4u);

    hle_step("io-seek-ms-cleanup");
    w[0] = (uint32_t)sceIoRemove(HLE_IS_FILE);
    w[1] = (uint32_t)sceIoRemove(HLE_IS_MISSING);
    w[2] = (uint32_t)sceIoRmdir(HLE_IS_DIR);
    hle_step("io-seek-ms-cleanup-check");
    const SceUID post = sceIoDopen(HLE_IS_DIR);
    w[3] = (uint32_t)post;
    if (post >= 0) (void)sceIoDclose(post);
    /* A directory that is still there after the cleanup is left on the Memory Stick: FAIL. */
    hle_record("io-seek-ms-cleanup", post >= 0 ? "FAIL" : "PASS", 0u, w, 4u);
}

/* disc0:/UMD_DATA.BIN, read-only: the ioctl seek to -1, to the size and to size + 1, each from
   a position of 8. w = ioctl seek result, position ioctl result, its out words (low, high),
   SEEK_CUR 0 (low, high). */
static void hle_is_umd(void)
{
    static const char *const umd_rows[3] = {
        "io-seek-umd-ioctl-neg1", "io-seek-umd-ioctl-size", "io-seek-umd-ioctl-size1",
    };
    uint32_t w[8];
    hle_step("io-seek-umd-open");
    const SceUID fd = sceIoOpen(HLE_IS_UMD, PSP_O_RDONLY, 0);
    int64_t size = 0;
    if (fd >= 0) size = sceIoLseek(fd, 0, PSP_SEEK_END);
    if (fd < 0 || size <= 0) {
        hle_is_skip("io-seek-umd-open", 2u, (uint32_t)fd);
        for (unsigned i = 0; i < 3u; i++) hle_is_skip(umd_rows[i], 6u, (uint32_t)fd);
        if (fd >= 0) (void)sceIoClose(fd);
        hle_is_skip("io-seek-umd-close", 1u, (uint32_t)fd);
        return;
    }
    w[0] = (uint32_t)fd;
    w[1] = 1u;
    hle_record("io-seek-umd-open", "PASS", (uint32_t)fd, w, 2u);
    const uint64_t targets[3] = {0xffffffffffffffffull, (uint64_t)size, (uint64_t)size + 1u};
    for (unsigned i = 0; i < 3u; i++) {
        hle_step(umd_rows[i]);
        (void)sceIoLseek(fd, HLE_IS_PRE, PSP_SEEK_SET);
        w[0] = (uint32_t)hle_is_ioctl_seek(fd, targets[i]);
        s_hle_is_out[0] = HLE_SENTINEL;
        s_hle_is_out[1] = HLE_SENTINEL;
        w[1] = (uint32_t)sceIoIoctl(fd, HLE_IS_IOCTL_GETPOS, NULL, 0, s_hle_is_out, 8);
        w[2] = s_hle_is_out[0];
        w[3] = s_hle_is_out[1];
        hle_is_pair(&w[4], sceIoLseek(fd, 0, PSP_SEEK_CUR));
        hle_record(umd_rows[i], "PASS", w[0], w, 6u);
    }
    hle_step("io-seek-umd-close");
    w[0] = (uint32_t)sceIoClose(fd);
    hle_record("io-seek-umd-close", "PASS", w[0], w, 1u);
}

static int hle_run(void)
{
    hle_is_flash();
    hle_is_ms();
    hle_is_umd();
    return 1;
}

#endif /* HLE_CASE_IO_SEEK */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_IO_SEEK_EDGES

/* #1380 (i1380-io, the cells hle-io-seek left open): SEEK_CUR and past-0x100000000 seeks on a
   flash0: file, the 64-bit seeks where the high word could change, and four Memory Stick
   open-flag and async-write cells on a probe-owned file.

   Read-only on flash0:. No disc0: or UMD call is made. The only writes are to ms0:/NKIOSK02, a
   directory the probe creates and removes, with a name distinct from hle-io-seek's NKIOSK01
   (every ms0: row is SKIP when it already exists, so nothing that is not the probe's is
   touched): the 16-byte synthetic file, the 4-byte sceIoWrite and sceIoWriteAsync calls on
   descriptors opened without PSP_O_WRONLY, the PSP_O_TRUNC open of that file, and the file a
   PSP_O_CREAT | PSP_O_EXCL open of the missing name may create (removed at once when it
   exists). Every value recorded is a return value, a 64-bit position or result as (low, high)
   words, a count, a flag, or a size or comparison of the probe's own synthetic file; no byte
   of the flash0: file is recorded. Every row is emitted on every run with a fixed word count;
   a word that does not apply is HLE_SENTINEL. Before each seek the position is set to 8, so a
   refused seek's effect on the position is visible.

   Order: flash0: rows, then ms0: rows. The only loops are the read-to-end of the flash0: file,
   bounded to HLE_ISE_READ_CAP chunks, and the sceIoPollAsync poll, bounded to
   HLE_ISE_POLL_CAP polls HLE_ISE_POLL_US apart; sceIoWaitAsync is called only after a poll
   reported the write complete, so no call here waits without a bound (risk low). */

#define HLE_ISE_FLASH "flash0:/font/ltn0.pgf"
#define HLE_ISE_DIR "ms0:/NKIOSK02"
#define HLE_ISE_FILE HLE_ISE_DIR "/e.bin"
#define HLE_ISE_MISSING HLE_ISE_DIR "/missing.bin"
#define HLE_ISE_FILE_SIZE 16u
#define HLE_ISE_READ_CHUNK 4096u
#define HLE_ISE_READ_CAP 512u
#define HLE_ISE_PRE 8
#define HLE_ISE_POLL_CAP 100u
#define HLE_ISE_POLL_US 10000u

static uint8_t s_hle_ise_buf[HLE_ISE_READ_CHUNK] __attribute__((aligned(64)));
/* The sceIoWriteAsync source stays valid until the descriptor is closed. */
static uint8_t s_hle_ise_async[4] __attribute__((aligned(64))) = {0xf0, 0xf1, 0xf2, 0xf3};

static void hle_ise_pair(uint32_t *w, SceOff r)
{
    w[0] = (uint32_t)((uint64_t)r & 0xffffffffu);
    w[1] = (uint32_t)((uint64_t)r >> 32);
}

static void hle_ise_skip(const char *row, uint32_t count, uint32_t result)
{
    uint32_t w[HLE_MAX_WORDS];
    for (uint32_t i = 0; i < count; i++) w[i] = HLE_SENTINEL;
    hle_record(row, "SKIP", result, w, count);
}

/* One flash0: seek row, 5 words: the seek's return (low, high; high is HLE_SENTINEL for the
   32-bit call), the position after it (SEEK_CUR 0, low, high) and the return of the SET 8
   that preceded it. The offset is literal + per_size * size. */
static void hle_ise_flash_seek(const char *row, SceUID fd, int wide, int whence, int64_t literal,
                               int per_size, int64_t size)
{
    uint32_t w[5];
    hle_step(row);
    const int64_t offset = literal + (int64_t)per_size * size;
    w[4] = (uint32_t)sceIoLseek(fd, HLE_ISE_PRE, PSP_SEEK_SET);
    if (wide) {
        hle_ise_pair(&w[0], sceIoLseek(fd, offset, whence));
    } else {
        w[0] = (uint32_t)sceIoLseek32(fd, (int)offset, whence);
        w[1] = HLE_SENTINEL;
    }
    hle_ise_pair(&w[2], sceIoLseek(fd, 0, PSP_SEEK_CUR));
    hle_record(row, "PASS", w[0], w, 5u);
}

static const char *const k_hle_ise_flash_rows[15] = {
    "io-edge-flash-s64-cur-neg9", "io-edge-flash-s64-cur-past16",
    "io-edge-flash-s64-cur-to-ffffffff", "io-edge-flash-s64-cur-to-2p32",
    "io-edge-flash-s32-cur-neg9", "io-edge-flash-s32-cur-past16",
    "io-edge-flash-s64-set-2p32-plus1", "io-edge-flash-s64-set-2p33",
    "io-edge-flash-s64-set-max", "io-edge-flash-s64-end-to-ffffffff",
    "io-edge-flash-s64-end-to-2p32", "io-edge-flash-s64-set-10000",
    "io-edge-flash-s64-set-7fffffff", "io-edge-flash-s64-set-80000000",
    "io-edge-flash-s64-set-fffffffe",
};

static void hle_ise_flash(void)
{
    uint32_t w[5];
    hle_step("io-edge-flash-open");
    const SceUID fd = sceIoOpen(HLE_ISE_FLASH, PSP_O_RDONLY, 0);
    if (fd < 0) {
        hle_ise_skip("io-edge-flash-open", 3u, (uint32_t)fd);
        for (unsigned i = 0; i < 15u; i++) hle_ise_skip(k_hle_ise_flash_rows[i], 5u, (uint32_t)fd);
        hle_ise_skip("io-edge-flash-close", 1u, (uint32_t)fd);
        return;
    }
    /* The size comes from SEEK_END; the file is then read to its end (bytes discarded) and the
       two are compared, so the record says only whether they match. */
    const int64_t size = sceIoLseek(fd, 0, PSP_SEEK_END);
    (void)sceIoLseek(fd, 0, PSP_SEEK_SET);
    int64_t total = 0;
    for (uint32_t i = 0; i < HLE_ISE_READ_CAP; i++) {
        const int got = sceIoRead(fd, s_hle_ise_buf, HLE_ISE_READ_CHUNK);
        if (got <= 0) break;
        total += got;
    }
    w[0] = (uint32_t)fd;
    w[1] = (size > 0 && total == size) ? 1u : 0u;
    w[2] = (uint32_t)sceIoLseek32(fd, 0, PSP_SEEK_SET);
    hle_record("io-edge-flash-open", "PASS", (uint32_t)fd, w, 3u);

    /* A1: SEEK_CUR from 8 to -1, to size + 16, to 0xFFFFFFFF and to 0x100000000. */
    hle_ise_flash_seek("io-edge-flash-s64-cur-neg9", fd, 1, PSP_SEEK_CUR, -9, 0, size);
    hle_ise_flash_seek("io-edge-flash-s64-cur-past16", fd, 1, PSP_SEEK_CUR, 8, 1, size);
    hle_ise_flash_seek("io-edge-flash-s64-cur-to-ffffffff", fd, 1, PSP_SEEK_CUR,
                       0xffffffffll - 8, 0, size);
    hle_ise_flash_seek("io-edge-flash-s64-cur-to-2p32", fd, 1, PSP_SEEK_CUR,
                       0x100000000ll - 8, 0, size);
    /* A2: the first two again through the 32-bit call. */
    hle_ise_flash_seek("io-edge-flash-s32-cur-neg9", fd, 0, PSP_SEEK_CUR, -9, 0, size);
    hle_ise_flash_seek("io-edge-flash-s32-cur-past16", fd, 0, PSP_SEEK_CUR, 8, 1, size);
    /* A3: SEEK_SET past 0x100000000. */
    hle_ise_flash_seek("io-edge-flash-s64-set-2p32-plus1", fd, 1, PSP_SEEK_SET, 0x100000001ll, 0,
                       size);
    hle_ise_flash_seek("io-edge-flash-s64-set-2p33", fd, 1, PSP_SEEK_SET, 0x200000000ll, 0, size);
    hle_ise_flash_seek("io-edge-flash-s64-set-max", fd, 1, PSP_SEEK_SET, 0x7fffffffffffffffll, 0,
                       size);
    /* A4: SEEK_END to 0xFFFFFFFF and to 0x100000000. */
    hle_ise_flash_seek("io-edge-flash-s64-end-to-ffffffff", fd, 1, PSP_SEEK_END, 0xffffffffll, -1,
                       size);
    hle_ise_flash_seek("io-edge-flash-s64-end-to-2p32", fd, 1, PSP_SEEK_END, 0x100000000ll, -1,
                       size);
    /* A5: SEEK_SET around the points where the high word could change. */
    hle_ise_flash_seek("io-edge-flash-s64-set-10000", fd, 1, PSP_SEEK_SET, 0x10000ll, 0, size);
    hle_ise_flash_seek("io-edge-flash-s64-set-7fffffff", fd, 1, PSP_SEEK_SET, 0x7fffffffll, 0,
                       size);
    hle_ise_flash_seek("io-edge-flash-s64-set-80000000", fd, 1, PSP_SEEK_SET, 0x80000000ll, 0,
                       size);
    hle_ise_flash_seek("io-edge-flash-s64-set-fffffffe", fd, 1, PSP_SEEK_SET, 0xfffffffell, 0,
                       size);

    hle_step("io-edge-flash-close");
    w[0] = (uint32_t)sceIoClose(fd);
    hle_record("io-edge-flash-close", "PASS", w[0], w, 1u);
}

/* Rows from B1 on (everything after the setup row) as SKIP. */
static void hle_ise_ms_skip_rest(uint32_t result)
{
    hle_ise_skip("io-edge-ms-rdonly-creat-write", 4u, result);
    hle_ise_skip("io-edge-ms-rdonly-creat-trunc", 4u, result);
    hle_ise_skip("io-edge-ms-rdonly-creat-excl", 4u, result);
    hle_ise_skip("io-edge-ms-write-async", 10u, result);
    hle_ise_skip("io-edge-ms-cleanup", 4u, result);
}

static void hle_ise_ms(void)
{
    uint32_t w[10];
    uint8_t pattern[HLE_ISE_FILE_SIZE];
    for (unsigned i = 0; i < HLE_ISE_FILE_SIZE; i++) pattern[i] = (uint8_t)(0x40u + i);
    SceIoStat st;

    /* If the directory exists it is not the probe's, so nothing below may touch it. */
    hle_step("io-edge-ms-setup");
    const SceUID pre = sceIoDopen(HLE_ISE_DIR);
    if (pre >= 0) {
        (void)sceIoDclose(pre);
        hle_ise_skip("io-edge-ms-setup", 4u, (uint32_t)pre);
        hle_ise_ms_skip_rest((uint32_t)pre);
        return;
    }
    const int made = sceIoMkdir(HLE_ISE_DIR, 0777);
    SceUID fd = sceIoOpen(HLE_ISE_FILE, PSP_O_RDWR | PSP_O_CREAT | PSP_O_EXCL, 0777);
    int wrote = -1;
    if (fd >= 0) {
        wrote = sceIoWrite(fd, pattern, HLE_ISE_FILE_SIZE);
        (void)sceIoClose(fd);
    }
    w[0] = (uint32_t)pre;
    w[1] = (uint32_t)made;
    w[2] = (uint32_t)fd;
    w[3] = (uint32_t)wrote;
    hle_record("io-edge-ms-setup", "PASS", (uint32_t)fd, w, 4u);
    /* Go on only when this probe made the directory and the file. The abort undoes only what
       the probe made: the file only when its O_EXCL open created it, the directory only when
       the mkdir above created it (a failed mkdir may mean the directory is someone else's). */
    if (made < 0 || fd < 0 || wrote != (int)HLE_ISE_FILE_SIZE) {
        hle_step("io-edge-ms-setup-abort");
        if (fd >= 0) (void)sceIoRemove(HLE_ISE_FILE);
        if (made >= 0) (void)sceIoRmdir(HLE_ISE_DIR);
        hle_ise_ms_skip_rest((uint32_t)fd);
        return;
    }

    /* B1 io-edge-ms-rdonly-creat-write: PSP_O_RDONLY | PSP_O_CREAT on the existing file, then a
       4-byte write. w = open, write, close, and 1 when a fresh read of the first 4 bytes
       differs from the synthetic pattern (HLE_SENTINEL when the read-back failed). The open's
       result is the measurement, so the row is PASS whatever it returns. */
    hle_step("io-edge-ms-rdonly-creat-write");
    fd = sceIoOpen(HLE_ISE_FILE, PSP_O_RDONLY | PSP_O_CREAT, 0777);
    w[0] = (uint32_t)fd;
    w[1] = HLE_SENTINEL;
    w[2] = HLE_SENTINEL;
    w[3] = HLE_SENTINEL;
    if (fd >= 0) {
        static const uint8_t bytes[4] = {0xd0, 0xd1, 0xd2, 0xd3};
        w[1] = (uint32_t)sceIoWrite(fd, bytes, 4);
        w[2] = (uint32_t)sceIoClose(fd);
    }
    const SceUID rd = sceIoOpen(HLE_ISE_FILE, PSP_O_RDONLY, 0777);
    if (rd >= 0) {
        uint8_t back[4] = {0, 0, 0, 0};
        const int got = sceIoRead(rd, back, 4);
        (void)sceIoClose(rd);
        if (got == 4) w[3] = memcmp(back, pattern, 4) != 0 ? 1u : 0u;
    }
    hle_record("io-edge-ms-rdonly-creat-write", "PASS", (uint32_t)fd, w, 4u);

    /* B2 io-edge-ms-rdonly-creat-trunc: PSP_O_RDONLY | PSP_O_CREAT | PSP_O_TRUNC on the existing
       file. w = open, close (HLE_SENTINEL when the open failed), the getstat's result and the
       file's st_size low word after it (HLE_SENTINEL when the getstat failed). */
    hle_step("io-edge-ms-rdonly-creat-trunc");
    fd = sceIoOpen(HLE_ISE_FILE, PSP_O_RDONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
    w[0] = (uint32_t)fd;
    w[1] = HLE_SENTINEL;
    w[3] = HLE_SENTINEL;
    if (fd >= 0) w[1] = (uint32_t)sceIoClose(fd);
    memset(&st, 0, sizeof(st));
    hle_step("io-edge-ms-rdonly-creat-trunc-stat");
    const int trunc_stat = sceIoGetstat(HLE_ISE_FILE, &st);
    w[2] = (uint32_t)trunc_stat;
    if (trunc_stat >= 0) w[3] = (uint32_t)((uint64_t)st.st_size & 0xffffffffu);
    hle_record("io-edge-ms-rdonly-creat-trunc", "PASS", (uint32_t)fd, w, 4u);

    /* B3 io-edge-ms-rdonly-creat-excl: PSP_O_RDONLY | PSP_O_CREAT | PSP_O_EXCL on the missing
       name. w = open, close (HLE_SENTINEL when the open failed), the getstat's result (whether a
       file was created) and, only when it was, the remove's result (else HLE_SENTINEL). */
    hle_step("io-edge-ms-rdonly-creat-excl");
    fd = sceIoOpen(HLE_ISE_MISSING, PSP_O_RDONLY | PSP_O_CREAT | PSP_O_EXCL, 0777);
    w[0] = (uint32_t)fd;
    w[1] = HLE_SENTINEL;
    w[3] = HLE_SENTINEL;
    if (fd >= 0) w[1] = (uint32_t)sceIoClose(fd);
    memset(&st, 0, sizeof(st));
    hle_step("io-edge-ms-rdonly-creat-excl-stat");
    const int excl_stat = sceIoGetstat(HLE_ISE_MISSING, &st);
    w[2] = (uint32_t)excl_stat;
    if (excl_stat >= 0) {
        hle_step("io-edge-ms-rdonly-creat-excl-remove");
        w[3] = (uint32_t)sceIoRemove(HLE_ISE_MISSING);
    }
    hle_record("io-edge-ms-rdonly-creat-excl", "PASS", (uint32_t)fd, w, 4u);

    /* B4 io-edge-ms-write-async: sceIoWriteAsync of 4 bytes on a PSP_O_RDONLY descriptor.
       w = open, the call's result, the number of sceIoPollAsync calls made (HLE_SENTINEL when
       the call did not return 0), the last poll's return and the 64-bit result word it wrote
       (low, high; preset to HLE_SENTINEL), then sceIoWaitAsync's return and its 64-bit result
       (low, high), called only when a poll returned 0 (complete), and the close's result. Each
       word that was not reached is HLE_SENTINEL. The open is the probe's setup, so the row is
       FAIL when it fails.
       If the poll cap runs out while sceIoPollAsync still returns 1 (pending), no wait is made.
       The close is then expected to fail with the write still pending and leave the descriptor
       open (unmeasured), in which case the cleanup's remove and rmdir fail and its row reports
       FAIL with the directory left behind. Nothing waits without a bound on that path. The
       2026-11-11 PSP-3000 run never reached it (sceIoWriteAsync refused the write at once). */
    hle_step("io-edge-ms-write-async");
    fd = sceIoOpen(HLE_ISE_FILE, PSP_O_RDONLY, 0777);
    for (unsigned i = 1; i < 10u; i++) w[i] = HLE_SENTINEL;
    w[0] = (uint32_t)fd;
    if (fd >= 0) {
        const int queued = sceIoWriteAsync(fd, s_hle_ise_async, 4);
        w[1] = (uint32_t)queued;
        if (queued == 0) {
            SceInt64 polled = (SceInt64)(((uint64_t)HLE_SENTINEL << 32) | HLE_SENTINEL);
            int last = (int)HLE_SENTINEL;
            uint32_t polls = 0;
            hle_step("io-edge-ms-write-async-poll");
            for (uint32_t i = 0; i < HLE_ISE_POLL_CAP; i++) {
                if (i > 0u) (void)sceKernelDelayThread(HLE_ISE_POLL_US);
                last = sceIoPollAsync(fd, &polled);
                polls = i + 1u;
                if (last != 1) break;
            }
            w[2] = polls;
            w[3] = (uint32_t)last;
            hle_ise_pair(&w[4], polled);
            if (last == 0) {
                SceInt64 waited = (SceInt64)(((uint64_t)HLE_SENTINEL << 32) | HLE_SENTINEL);
                hle_step("io-edge-ms-write-async-wait");
                w[6] = (uint32_t)sceIoWaitAsync(fd, &waited);
                hle_ise_pair(&w[7], waited);
            }
        }
        hle_step("io-edge-ms-write-async-close");
        w[9] = (uint32_t)sceIoClose(fd);
    }
    hle_record("io-edge-ms-write-async", fd >= 0 ? "PASS" : "FAIL", (uint32_t)fd, w, 10u);

    hle_step("io-edge-ms-cleanup");
    w[0] = (uint32_t)sceIoRemove(HLE_ISE_FILE);
    w[1] = (uint32_t)sceIoRemove(HLE_ISE_MISSING);
    w[2] = (uint32_t)sceIoRmdir(HLE_ISE_DIR);
    hle_step("io-edge-ms-cleanup-check");
    const SceUID post = sceIoDopen(HLE_ISE_DIR);
    w[3] = (uint32_t)post;
    if (post >= 0) (void)sceIoDclose(post);
    /* A directory that is still there after the cleanup is left on the Memory Stick: FAIL. */
    hle_record("io-edge-ms-cleanup", post >= 0 ? "FAIL" : "PASS", 0u, w, 4u);
}

static int hle_run(void)
{
    hle_ise_flash();
    hle_ise_ms();
    return 1;
}

#endif /* HLE_CASE_IO_SEEK_EDGES */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_IO_OPEN_CELLS

/* #2811 (PSP-HLE-IO-OPEN-001): the sceIoOpen, sceIoLseek and sceIoIoctl cells the runtime stops
   on by name because hle-io-seek and hle-io-seek-edges left them unmeasured.

   Memory Stick writes touch only ms0:/NKIOSK03, a directory the probe creates and removes (every
   later row is SKIP when it already exists): a 16-byte synthetic file that each open row makes
   afresh or removes first. fatms0: is the same card, reached through its filesystem name. One
   more probe-owned file is written on host0:. flash0: is only opened read-only, seeked and
   closed; no write of any kind is attempted there. No disc0: or UMD call is made.
   Every seek is on a descriptor opened PSP_O_RDONLY, so a seek past the end can not grow a file.

   Every row is emitted on every run with a fixed word count; a word that does not apply is
   HLE_SENTINEL. The only loop that waits is the sceIoPollAsync poll, bounded to HLE_IOC_POLL_CAP
   polls HLE_IOC_POLL_US apart; sceIoWaitAsync is never called (risk low). */

#define HLE_IOC_DIR "ms0:/NKIOSK03"
#define HLE_IOC_FILE HLE_IOC_DIR "/e.bin"
#define HLE_IOC_FAT_FILE "fatms0:/NKIOSK03/e.bin"
#define HLE_IOC_NODIR HLE_IOC_DIR "/none/e.bin"
#define HLE_IOC_FAT_NODIR "fatms0:/NKIOSK03/none/e.bin"
#define HLE_IOC_HOST_FILE "host0:/nk_io_open_cells.bin"
#define HLE_IOC_FILE_SIZE 16u
#define HLE_IOC_PRE 8
#define HLE_IOC_POLL_CAP 100u
#define HLE_IOC_POLL_US 10000u

static uint8_t s_hle_ioc_out[64] __attribute__((aligned(64)));
static uint8_t s_hle_ioc_in[64] __attribute__((aligned(64)));
/* The sceIoWriteAsync source stays valid until the descriptor is closed. */
static uint8_t s_hle_ioc_async[4] __attribute__((aligned(64))) = {0xf0, 0xf1, 0xf2, 0xf3};

static void hle_ioc_pair(uint32_t *w, SceOff r)
{
    w[0] = (uint32_t)((uint64_t)r & 0xffffffffu);
    w[1] = (uint32_t)((uint64_t)r >> 32);
}

static void hle_ioc_fill(uint32_t *w, uint32_t count)
{
    for (uint32_t i = 0; i < count; i++) w[i] = HLE_SENTINEL;
}

static void hle_ioc_pattern(uint8_t *bytes)
{
    for (unsigned i = 0; i < HLE_IOC_FILE_SIZE; i++) bytes[i] = (uint8_t)(0x40u + i);
}

/* (Re)write one probe-owned file with the 16-byte pattern: 1 when it holds it. */
static int hle_ioc_make(const char *path)
{
    uint8_t bytes[HLE_IOC_FILE_SIZE];
    hle_ioc_pattern(bytes);
    const SceUID fd = sceIoOpen(path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
    if (fd < 0) return 0;
    const int wrote = sceIoWrite(fd, bytes, HLE_IOC_FILE_SIZE);
    const int closed = sceIoClose(fd);
    return wrote == (int)HLE_IOC_FILE_SIZE && closed >= 0;
}

/* 1 when the file's first 4 bytes are the pattern's, 0 when they differ, HLE_SENTINEL when
   they could not be read. */
static uint32_t hle_ioc_intact(const char *path)
{
    uint8_t bytes[HLE_IOC_FILE_SIZE];
    uint8_t back[4] = {0, 0, 0, 0};
    hle_ioc_pattern(bytes);
    const SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0777);
    if (fd < 0) return HLE_SENTINEL;
    const int got = sceIoRead(fd, back, 4);
    (void)sceIoClose(fd);
    if (got != 4) return HLE_SENTINEL;
    return memcmp(back, bytes, 4) == 0 ? 1u : 0u;
}

enum { HLE_IOC_EXISTING, HLE_IOC_MISSING, HLE_IOC_UNDER_MISSING_DIR };

struct hle_ioc_open_row {
    const char *row;
    const char *path;   /* the path sceIoOpen is given */
    const char *check;  /* the same file through ms0: */
    int flags;
    int state;
};

#define HLE_IOC_MS HLE_IOC_FILE, HLE_IOC_FILE
#define HLE_IOC_FAT HLE_IOC_FAT_FILE, HLE_IOC_FILE
#define HLE_IOC_RC (PSP_O_RDONLY | PSP_O_CREAT)
static const struct hle_ioc_open_row k_hle_ioc_open_rows[] = {
    {"io-open-ms-creat-append-existing", HLE_IOC_MS, HLE_IOC_RC | PSP_O_APPEND, HLE_IOC_EXISTING},
    {"io-open-ms-creat-append-missing", HLE_IOC_MS, HLE_IOC_RC | PSP_O_APPEND, HLE_IOC_MISSING},
    {"io-open-ms-creat-trunc-missing", HLE_IOC_MS, HLE_IOC_RC | PSP_O_TRUNC, HLE_IOC_MISSING},
    {"io-open-ms-creat-excl-existing", HLE_IOC_MS, HLE_IOC_RC | PSP_O_EXCL, HLE_IOC_EXISTING},
    {"io-open-ms-creat-excl-nodir", HLE_IOC_NODIR, HLE_IOC_NODIR, HLE_IOC_RC | PSP_O_EXCL,
     HLE_IOC_UNDER_MISSING_DIR},
    {"io-open-ms-rdonly-trunc-existing", HLE_IOC_MS, PSP_O_RDONLY | PSP_O_TRUNC, HLE_IOC_EXISTING},
    {"io-open-ms-rdwr-trunc-append-existing", HLE_IOC_MS,
     PSP_O_RDWR | PSP_O_TRUNC | PSP_O_APPEND, HLE_IOC_EXISTING},
    {"io-open-fat-creat-existing", HLE_IOC_FAT, HLE_IOC_RC, HLE_IOC_EXISTING},
    {"io-open-fat-creat-missing", HLE_IOC_FAT, HLE_IOC_RC, HLE_IOC_MISSING},
    {"io-open-fat-creat-append-existing", HLE_IOC_FAT, HLE_IOC_RC | PSP_O_APPEND, HLE_IOC_EXISTING},
    {"io-open-fat-creat-append-missing", HLE_IOC_FAT, HLE_IOC_RC | PSP_O_APPEND, HLE_IOC_MISSING},
    {"io-open-fat-creat-trunc-existing", HLE_IOC_FAT, HLE_IOC_RC | PSP_O_TRUNC, HLE_IOC_EXISTING},
    {"io-open-fat-creat-trunc-missing", HLE_IOC_FAT, HLE_IOC_RC | PSP_O_TRUNC, HLE_IOC_MISSING},
    {"io-open-fat-creat-excl-existing", HLE_IOC_FAT, HLE_IOC_RC | PSP_O_EXCL, HLE_IOC_EXISTING},
    {"io-open-fat-creat-excl-missing", HLE_IOC_FAT, HLE_IOC_RC | PSP_O_EXCL, HLE_IOC_MISSING},
    {"io-open-fat-creat-excl-nodir", HLE_IOC_FAT_NODIR, HLE_IOC_NODIR, HLE_IOC_RC | PSP_O_EXCL,
     HLE_IOC_UNDER_MISSING_DIR},
    {"io-open-fat-rdonly-trunc-existing", HLE_IOC_FAT, PSP_O_RDONLY | PSP_O_TRUNC, HLE_IOC_EXISTING},
};
#define HLE_IOC_OPEN_ROWS (sizeof(k_hle_ioc_open_rows) / sizeof(k_hle_ioc_open_rows[0]))

/* One open row, 6 words: the open's return; a 4-byte read through the descriptor; its close;
   then, by path, sceIoGetstat's return, the file's size and whether its first 4 bytes are still
   the pattern. A file that a missing-file row left behind is removed. */
static void hle_ioc_open(const struct hle_ioc_open_row *r)
{
    uint32_t w[6];
    SceIoStat st;
    hle_ioc_fill(w, 6u);
    hle_step(r->row);
    int ready = 1;
    if (r->state == HLE_IOC_EXISTING) {
        ready = hle_ioc_make(HLE_IOC_FILE);
    } else {
        memset(&st, 0, sizeof(st));
        hle_step("io-open-remove-first");
        if (sceIoGetstat(HLE_IOC_FILE, &st) >= 0) ready = sceIoRemove(HLE_IOC_FILE) >= 0;
    }
    if (!ready) {
        hle_record(r->row, "FAIL", HLE_SENTINEL, w, 6u);
        return;
    }
    const SceUID fd = sceIoOpen(r->path, r->flags, 0777);
    w[0] = (uint32_t)fd;
    if (fd >= 0) {
        uint8_t got[4];
        w[1] = (uint32_t)sceIoRead(fd, got, 4);
        w[2] = (uint32_t)sceIoClose(fd);
    }
    memset(&st, 0, sizeof(st));
    hle_step("io-open-check");
    const int stat = sceIoGetstat(r->check, &st);
    w[3] = (uint32_t)stat;
    if (stat >= 0) {
        w[4] = (uint32_t)((uint64_t)st.st_size & 0xffffffffu);
        w[5] = hle_ioc_intact(r->check);
    }
    hle_record(r->row, "PASS", w[0], w, 6u);
}

struct hle_ioc_seek_row {
    const char *rows[3];  /* on ms0:, fatms0: and host0: */
    int64_t offset;
    int per_size;       /* the offset is offset + per_size * size */
    int whence;
    int wide;
};
static const struct hle_ioc_seek_row k_hle_ioc_seeks[] = {
    {{"io-seek-ms-s64-set-2p32", "io-seek-fat-s64-set-2p32",
      "io-seek-host-s64-set-2p32"},
     0x100000000ll, 0, PSP_SEEK_SET, 1},
    {{"io-seek-ms-s64-set-2p32-plus1", "io-seek-fat-s64-set-2p32-plus1",
      "io-seek-host-s64-set-2p32-plus1"},
     0x100000001ll, 0, PSP_SEEK_SET, 1},
    {{"io-seek-ms-s64-set-2p33", "io-seek-fat-s64-set-2p33",
      "io-seek-host-s64-set-2p33"},
     0x200000000ll, 0, PSP_SEEK_SET, 1},
    {{"io-seek-ms-s64-set-max", "io-seek-fat-s64-set-max",
      "io-seek-host-s64-set-max"},
     0x7fffffffffffffffll, 0, PSP_SEEK_SET, 1},
    {{"io-seek-ms-s64-set-neg1", "io-seek-fat-s64-set-neg1",
      "io-seek-host-s64-set-neg1"},
     -1, 0, PSP_SEEK_SET, 1},
    {{"io-seek-ms-s64-set-past16", "io-seek-fat-s64-set-past16",
      "io-seek-host-s64-set-past16"},
     16, 1, PSP_SEEK_SET, 1},
    {{"io-seek-ms-s64-cur-to-2p32", "io-seek-fat-s64-cur-to-2p32",
      "io-seek-host-s64-cur-to-2p32"},
     0x100000000ll - HLE_IOC_PRE, 0, PSP_SEEK_CUR, 1},
    {{"io-seek-ms-s64-end-to-2p32", "io-seek-fat-s64-end-to-2p32",
      "io-seek-host-s64-end-to-2p32"},
     0x100000000ll, -1, PSP_SEEK_END, 1},
    {{"io-seek-ms-s32-set-neg1", "io-seek-fat-s32-set-neg1",
      "io-seek-host-s32-set-neg1"},
     -1, 0, PSP_SEEK_SET, 0},
    {{"io-seek-ms-s32-set-past16", "io-seek-fat-s32-set-past16",
      "io-seek-host-s32-set-past16"},
     16, 1, PSP_SEEK_SET, 0},
};
#define HLE_IOC_SEEKS (sizeof(k_hle_ioc_seeks) / sizeof(k_hle_ioc_seeks[0]))

/* The seek rows on one 16-byte file opened PSP_O_RDONLY, 5 words each: the seek's return (low,
   high; high is HLE_SENTINEL for the 32-bit call), the position after it (SEEK_CUR 0, low, high)
   and the return of the SEEK_SET 8 before it. */
enum { HLE_IOC_ON_MS, HLE_IOC_ON_FAT, HLE_IOC_ON_HOST };
static void hle_ioc_seeks(int device, const char *path)
{
    uint32_t w[5];
    hle_step("io-seek-open");
    const SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0777);
    for (unsigned i = 0; i < HLE_IOC_SEEKS; i++) {
        const struct hle_ioc_seek_row *k = &k_hle_ioc_seeks[i];
        const char *const row = k->rows[device];
        hle_ioc_fill(w, 5u);
        if (fd < 0) {
            hle_record(row, "FAIL", (uint32_t)fd, w, 5u);
            continue;
        }
        hle_step(row);
        const int64_t offset = k->offset + (int64_t)k->per_size * (int64_t)HLE_IOC_FILE_SIZE;
        w[4] = (uint32_t)sceIoLseek(fd, HLE_IOC_PRE, PSP_SEEK_SET);
        if (k->wide) {
            hle_ioc_pair(&w[0], sceIoLseek(fd, offset, k->whence));
        } else {
            w[0] = (uint32_t)sceIoLseek32(fd, (int)offset, k->whence);
        }
        hle_ioc_pair(&w[2], sceIoLseek(fd, 0, PSP_SEEK_CUR));
        hle_record(row, "PASS", w[0], w, 5u);
    }
    if (fd >= 0) (void)sceIoClose(fd);
}

/* Poll a request that was accepted: w[0] = polls made, w[1] = the last poll's return and
   w[2], w[3] = the 64-bit result word it wrote. Returns 1 when the request completed. */
static int hle_ioc_poll(SceUID fd, uint32_t *w)
{
    SceInt64 result = (SceInt64)(((uint64_t)HLE_SENTINEL << 32) | HLE_SENTINEL);
    int last = 1;
    uint32_t polls = 0;
    hle_step("io-async-poll");
    for (uint32_t i = 0; i < HLE_IOC_POLL_CAP; i++) {
        if (i > 0u) (void)sceKernelDelayThread(HLE_IOC_POLL_US);
        last = sceIoPollAsync(fd, &result);
        polls = i + 1u;
        if (last != 1) break;
    }
    w[0] = polls;
    w[1] = (uint32_t)last;
    hle_ioc_pair(&w[2], result);
    return last != 1;
}

/* sceIoWriteAsync of 4 bytes on a PSP_O_RDONLY descriptor, 8 words: open, the call's return, the
   four poll words, the close and whether the file still starts with the pattern. */
static void hle_ioc_write_async(const char *row, const char *path)
{
    uint32_t w[8];
    hle_ioc_fill(w, 8u);
    hle_step(row);
    const SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0777);
    w[0] = (uint32_t)fd;
    if (fd >= 0) {
        const int queued = sceIoWriteAsync(fd, s_hle_ioc_async, 4);
        w[1] = (uint32_t)queued;
        if (queued == 0) (void)hle_ioc_poll(fd, &w[2]);
        w[6] = (uint32_t)sceIoClose(fd);
    }
    w[7] = hle_ioc_intact(path);
    hle_record(row, fd >= 0 ? "PASS" : "FAIL", w[1], w, 8u);
}

struct hle_ioc_ioctl_row {
    const char *row;
    uint32_t cmd;
    int inlen;          /* 0: no input buffer */
    int outlen;         /* 0: no output buffer */
    uint32_t in[4];
};
/* Commands of the UMD file driver's families (0x0101xxxx to 0x01ffxxxx) in forms or with numbers
   hle-io-seek did not send, and the three PGD commands on a file that is not a PGD. */
static const struct hle_ioc_ioctl_row k_hle_ioc_ioctls[] = {
    {"io-ioctl-ms-seek-cur", 0x01010005u, 16, 0, {4u, 0u, 0u, 1u}},
    {"io-ioctl-ms-seek-end", 0x01010005u, 16, 0, {0xfffffffcu, 0xffffffffu, 0u, 2u}},
    {"io-ioctl-ms-seek-reserved1", 0x01010005u, 16, 0, {8u, 0u, 1u, 0u}},
    {"io-ioctl-ms-seek-in12", 0x01010005u, 12, 0, {8u, 0u, 0u, 0u}},
    {"io-ioctl-ms-seek-noin", 0x01010005u, 0, 0, {0u, 0u, 0u, 0u}},
    {"io-ioctl-ms-getpos-out2", 0x01020004u, 0, 2, {0u, 0u, 0u, 0u}},
    {"io-ioctl-ms-getpos-in4", 0x01020004u, 4, 4, {0u, 0u, 0u, 0u}},
    {"io-ioctl-ms-size-out4", 0x01020007u, 0, 4, {0u, 0u, 0u, 0u}},
    {"io-ioctl-ms-read-in4", 0x01030008u, 4, 64, {4u, 0u, 0u, 0u}},
    {"io-ioctl-ms-01020001", 0x01020001u, 0, 64, {0u, 0u, 0u, 0u}},
    {"io-ioctl-ms-01020002", 0x01020002u, 0, 64, {0u, 0u, 0u, 0u}},
    {"io-ioctl-ms-01d20001", 0x01d20001u, 0, 4, {0u, 0u, 0u, 0u}},
    {"io-ioctl-ms-01f30003", 0x01f30003u, 4, 64, {16u, 0u, 0u, 0u}},
    {"io-ioctl-ms-01f100a6", 0x01f100a6u, 16, 0, {8u, 0u, 0u, 0u}},
    {"io-ioctl-ms-pgd-key-plain", 0x04100001u, 16, 0, {0u, 0u, 0u, 0u}},
    {"io-ioctl-ms-pgd-offset-plain", 0x04100002u, 4, 0, {0u, 0u, 0u, 0u}},
    {"io-ioctl-ms-pgd-size-plain", 0x04100010u, 0, 4, {0u, 0u, 0u, 0u}},
};
#define HLE_IOC_IOCTLS (sizeof(k_hle_ioc_ioctls) / sizeof(k_hle_ioc_ioctls[0]))

/* One sceIoIoctl on a descriptor of its own, 5 words: the ioctl's return, the first two output
   words (preset to HLE_SENTINEL), the position after it (8 before it) and the close. */
static void hle_ioc_ioctl(const struct hle_ioc_ioctl_row *k)
{
    uint32_t w[5];
    hle_ioc_fill(w, 5u);
    hle_step(k->row);
    const SceUID fd = sceIoOpen(HLE_IOC_FILE, PSP_O_RDONLY, 0777);
    if (fd < 0) {
        hle_record(k->row, "FAIL", (uint32_t)fd, w, 5u);
        return;
    }
    memset(s_hle_ioc_out, 0xa5, sizeof(s_hle_ioc_out));
    memset(s_hle_ioc_in, 0, sizeof(s_hle_ioc_in));
    memcpy(s_hle_ioc_in, k->in, sizeof(k->in));
    (void)sceIoLseek32(fd, HLE_IOC_PRE, PSP_SEEK_SET);
    w[0] = (uint32_t)sceIoIoctl(fd, k->cmd, k->inlen ? s_hle_ioc_in : NULL, k->inlen,
                                k->outlen ? s_hle_ioc_out : NULL, k->outlen);
    memcpy(&w[1], s_hle_ioc_out, 8u);
    w[3] = (uint32_t)sceIoLseek32(fd, 0, PSP_SEEK_CUR);
    w[4] = (uint32_t)sceIoClose(fd);
    hle_record(k->row, "PASS", w[0], w, 5u);
}

struct hle_ioc_flash_async_row {
    const char *row;
    int64_t offset;
    int per_size;
    int whence;
    int wide;
};
static const struct hle_ioc_flash_async_row k_hle_ioc_flash_async[] = {
    {"io-flash-async-s64-set-16", 16, 0, PSP_SEEK_SET, 1},
    {"io-flash-async-s64-set-past16", 16, 1, PSP_SEEK_SET, 1},
    {"io-flash-async-s64-set-neg1", -1, 0, PSP_SEEK_SET, 1},
    {"io-flash-async-s64-set-2p32", 0x100000000ll, 0, PSP_SEEK_SET, 1},
    {"io-flash-async-s64-cur-neg9", -9, 0, PSP_SEEK_CUR, 1},
    {"io-flash-async-s64-end-plus16", 16, 0, PSP_SEEK_END, 1},
    {"io-flash-async-s32-set-16", 16, 0, PSP_SEEK_SET, 0},
    {"io-flash-async-s32-set-past16", 16, 1, PSP_SEEK_SET, 0},
    {"io-flash-async-s32-set-neg1", -1, 0, PSP_SEEK_SET, 0},
};
#define HLE_IOC_FLASH_ASYNC (sizeof(k_hle_ioc_flash_async) / sizeof(k_hle_ioc_flash_async[0]))

/* One asynchronous seek on flash0:/font/ltn0.pgf (opened PSP_O_RDONLY for this row), from
   position 8, 8 words: the call's return, the four poll words, the position after it (low, high)
   and the close. */
static void hle_ioc_flash_seek_async(const struct hle_ioc_flash_async_row *k)
{
    uint32_t w[8];
    hle_ioc_fill(w, 8u);
    hle_step(k->row);
    const SceUID fd = sceIoOpen("flash0:/font/ltn0.pgf", PSP_O_RDONLY, 0);
    if (fd < 0) {
        hle_record(k->row, "FAIL", (uint32_t)fd, w, 8u);
        return;
    }
    const int64_t size = sceIoLseek(fd, 0, PSP_SEEK_END);
    (void)sceIoLseek(fd, HLE_IOC_PRE, PSP_SEEK_SET);
    const int64_t offset = k->offset + (int64_t)k->per_size * size;
    const int queued = k->wide ? sceIoLseekAsync(fd, offset, k->whence)
                               : sceIoLseek32Async(fd, (int)offset, k->whence);
    w[0] = (uint32_t)queued;
    if (queued != 0 || hle_ioc_poll(fd, &w[1])) {
        hle_ioc_pair(&w[5], sceIoLseek(fd, 0, PSP_SEEK_CUR));
    }
    w[7] = (uint32_t)sceIoClose(fd);
    hle_record(k->row, "PASS", w[0], w, 8u);
}

static const char *const k_hle_ioc_fonts[][2] = {
    {"io-flash-font-ltn8", "flash0:/font/ltn8.pgf"},
    {"io-flash-font-jpn0", "flash0:/font/jpn0.pgf"},
    {"io-flash-font-kr0", "flash0:/font/kr0.pgf"},
};
#define HLE_IOC_FONTS (sizeof(k_hle_ioc_fonts) / sizeof(k_hle_ioc_fonts[0]))

/* The seeks measured on ltn0.pgf, on another font, 8 words: whether the open succeeded, then the
   returns' low words of SEEK_SET 16, SEEK_SET size + 16, SEEK_SET -1, SEEK_END +16 and SEEK_SET
   0x100000000 (each from position 8), the position after the last one and the close. */
static void hle_ioc_font(const char *row, const char *path)
{
    uint32_t w[8];
    hle_ioc_fill(w, 8u);
    hle_step(row);
    const SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0);
    if (fd < 0) {
        hle_record(row, "FAIL", (uint32_t)fd, w, 8u);
        return;
    }
    const int64_t size = sceIoLseek(fd, 0, PSP_SEEK_END);
    const int64_t offsets[5] = {16, size + 16, -1, 16, 0x100000000ll};
    w[0] = 1u;
    for (unsigned i = 0; i < 5u; i++) {
        (void)sceIoLseek(fd, HLE_IOC_PRE, PSP_SEEK_SET);
        w[1u + i] = (uint32_t)sceIoLseek(fd, offsets[i], i == 3u ? PSP_SEEK_END : PSP_SEEK_SET);
    }
    w[6] = (uint32_t)sceIoLseek32(fd, 0, PSP_SEEK_CUR);
    w[7] = (uint32_t)sceIoClose(fd);
    hle_record(row, "PASS", w[1], w, 8u);
}

static void hle_ioc_flash(void)
{
    for (unsigned i = 0; i < HLE_IOC_FLASH_ASYNC; i++) hle_ioc_flash_seek_async(&k_hle_ioc_flash_async[i]);
    for (unsigned i = 0; i < HLE_IOC_FONTS; i++) hle_ioc_font(k_hle_ioc_fonts[i][0], k_hle_ioc_fonts[i][1]);
}

static void hle_ioc_ms(void)
{
    uint32_t w[4];
    /* If the directory exists it is not the probe's, so nothing below may touch it. */
    hle_step("io-open-ms-setup");
    const SceUID pre = sceIoDopen(HLE_IOC_DIR);
    if (pre >= 0) (void)sceIoDclose(pre);
    const int made = pre >= 0 ? -1 : sceIoMkdir(HLE_IOC_DIR, 0777);
    const int ready = made >= 0 && hle_ioc_make(HLE_IOC_FILE);
    w[0] = (uint32_t)pre;
    w[1] = (uint32_t)made;
    w[2] = (uint32_t)ready;
    hle_record("io-open-ms-setup", ready ? "PASS" : "FAIL", (uint32_t)made, w, 3u);
    if (!ready) {
        if (made >= 0) {
            hle_step("io-open-ms-setup-abort");
            (void)sceIoRemove(HLE_IOC_FILE);
            (void)sceIoRmdir(HLE_IOC_DIR);
        }
        return;
    }
    for (unsigned i = 0; i < HLE_IOC_OPEN_ROWS; i++) hle_ioc_open(&k_hle_ioc_open_rows[i]);

    if (hle_ioc_make(HLE_IOC_FILE)) {
        hle_ioc_seeks(HLE_IOC_ON_MS, HLE_IOC_FILE);
        hle_ioc_seeks(HLE_IOC_ON_FAT, HLE_IOC_FAT_FILE);
        for (unsigned i = 0; i < HLE_IOC_IOCTLS; i++) hle_ioc_ioctl(&k_hle_ioc_ioctls[i]);
        hle_ioc_write_async("io-write-async-fat", HLE_IOC_FAT_FILE);
    }

    hle_step("io-open-ms-cleanup");
    w[0] = (uint32_t)sceIoRemove(HLE_IOC_FILE);
    w[1] = (uint32_t)sceIoRmdir(HLE_IOC_DIR);
    const SceUID post = sceIoDopen(HLE_IOC_DIR);
    w[2] = (uint32_t)post;
    hle_step("io-open-ms-cleanup-close");
    if (post >= 0) (void)sceIoDclose(post);
    /* A directory that is still there after the cleanup is left on the Memory Stick: FAIL. */
    hle_record("io-open-ms-cleanup", post >= 0 ? "FAIL" : "PASS", 0u, w, 3u);
}

static void hle_ioc_host(void)
{
    uint32_t w[1];
    hle_step("io-host-setup");
    const int ready = hle_ioc_make(HLE_IOC_HOST_FILE);
    w[0] = (uint32_t)ready;
    hle_record("io-host-setup", ready ? "PASS" : "FAIL", w[0], w, 1u);
    if (!ready) return;
    hle_ioc_seeks(HLE_IOC_ON_HOST, HLE_IOC_HOST_FILE);
    hle_ioc_write_async("io-write-async-host", HLE_IOC_HOST_FILE);
    hle_step("io-host-cleanup");
    w[0] = (uint32_t)sceIoRemove(HLE_IOC_HOST_FILE);
    hle_record("io-host-cleanup", (int)w[0] >= 0 ? "PASS" : "FAIL", w[0], w, 1u);
}

static int hle_run(void)
{
    hle_ioc_ms();
    hle_ioc_flash();
    hle_ioc_host();
    return 1;
}

#endif /* HLE_CASE_IO_OPEN_CELLS */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_NICKNAME_LIMIT

/* W-NET-1 (#2197): how long the PSP's nickname can be. Read-only: the registry lives in flash1,
   so this section calls only the seven read calls the Makefile gate pins (open and close of the
   registry and of a category, GetKeysNum, GetKeys, GetKeyInfo). It never calls
   sceRegGetKeyValue, and no buffer that a call filled with the nickname is ever written to the
   log, a file or any record: the system-parameter string is read into a static buffer, only its
   NUL position (a number) is kept, and the buffer is zeroed at once. A record carries returns,
   the key's type and size, and counts, nothing else.

   On PSP-3000 6.6.1 sceRegOpenCategory on a category that does not exist creates it (see
   registry_walk.h), so "/CONFIG/SYSTEM" is opened only after /CONFIG listed a key named SYSTEM
   and sceRegGetKeyInfo reported it as a directory. "/CONFIG" is the one category measured to
   exist (PSP-REGISTRY-001). sceRegGetKeyInfo of a missing key name returns an error and creates
   nothing, so the owner_name query cannot write either. Every loop is bounded. */

#define HLE_NICK_KEYS_MAX 64u
#define HLE_NICK_BUFFER_BYTES 0x90u
#define HLE_NICK_LENGTH_COUNT 8u

static struct RegParam s_nick_param;
static char s_nick_keys[HLE_NICK_KEYS_MAX * REG_KEYNAME_SIZE];
static uint8_t s_nick_buffer[HLE_NICK_BUFFER_BYTES];
static const int s_nick_lengths[HLE_NICK_LENGTH_COUNT] = {0x10, 0x11, 0x20, 0x21, 0x40, 0x41, 0x80, 0x81};
static const char *const s_nick_length_cases[HLE_NICK_LENGTH_COUNT] = {
    "nick-len-0x10", "nick-len-0x11", "nick-len-0x20", "nick-len-0x21",
    "nick-len-0x40", "nick-len-0x41", "nick-len-0x80", "nick-len-0x81",
};

static uint32_t s_nick_key_size;
static int s_nick_key_known;

static void hle_nick_registry(void)
{
    REGHANDLE registry = 0;
    REGHANDLE config = 0;
    REGHANDLE system = 0;
    int registry_open = 0;
    int config_open = 0;
    int system_open = 0;
    int guard_ok = 0;

    memset(&s_nick_param, 0, sizeof(s_nick_param));
    s_nick_param.regtype = 1u;
    memcpy(s_nick_param.name, SYSTEM_REGISTRY, sizeof(SYSTEM_REGISTRY));
    s_nick_param.namelen = sizeof(SYSTEM_REGISTRY) - 1u;
    s_nick_param.unk2 = 1u;
    s_nick_param.unk3 = 1u;

    hle_step("reg-open-registry");
    const int open_rc = sceRegOpenRegistry(&s_nick_param, 1, &registry);
    registry_open = open_rc == 0;
    const uint32_t open_out[1] = {registry_open && registry != 0 ? 1u : 0u};
    hle_record("reg-open-registry", "PASS", (uint32_t)open_rc, open_out, 1);

    if (registry_open) {
        hle_step("reg-config-open");
        const int config_rc = sceRegOpenCategory(registry, "/CONFIG", 1, &config);
        config_open = config_rc == 0;
        const uint32_t out[1] = {config_open && config != 0 ? 1u : 0u};
        hle_record("reg-config-open", "PASS", (uint32_t)config_rc, out, 1);
    } else {
        hle_skip("reg-config-open", 1);
    }

    /* The guard: SYSTEM must be listed by /CONFIG and be a directory before it is opened. */
    if (config_open) {
        uint32_t guard_out[5] = {HLE_SENTINEL, 0u, 0u, HLE_SENTINEL, 0u};
        int count = 0;
        hle_step("reg-system-guard");
        const int num_rc = sceRegGetKeysNum(config, &count);
        int keys_rc = num_rc;
        guard_out[0] = (uint32_t)num_rc;
        guard_out[1] = (uint32_t)count;
        if (num_rc == 0 && count > 0 && (uint32_t)count <= HLE_NICK_KEYS_MAX) {
            uint32_t found = 0;
            memset(s_nick_keys, 0, sizeof(s_nick_keys));
            keys_rc = sceRegGetKeys(config, s_nick_keys, count);
            if (keys_rc == 0) {
                for (int i = 0; i < count; i++) {
                    const char *name = s_nick_keys + (size_t)i * REG_KEYNAME_SIZE;
                    if (memchr(name, '\0', REG_KEYNAME_SIZE) != NULL && strcmp(name, "SYSTEM") == 0) {
                        found = 1u;
                    }
                }
            }
            guard_out[2] = found;
            if (found) {
                REGHANDLE key = 0;
                unsigned int type = 0;
                SceSize size = 0;
                const int info_rc = sceRegGetKeyInfo(config, "SYSTEM", &key, &type, &size);
                guard_out[3] = (uint32_t)info_rc;
                guard_out[4] = (uint32_t)type;
                guard_ok = info_rc == 0 && type == REG_TYPE_DIR;
            }
        }
        hle_record("reg-system-guard", "PASS", (uint32_t)keys_rc, guard_out, 5);
    } else {
        hle_skip("reg-system-guard", 5);
    }

    if (guard_ok) {
        hle_step("reg-system-open");
        const int system_rc = sceRegOpenCategory(registry, "/CONFIG/SYSTEM", 1, &system);
        system_open = system_rc == 0;
        const uint32_t out[1] = {system_open && system != 0 ? 1u : 0u};
        hle_record("reg-system-open", "PASS", (uint32_t)system_rc, out, 1);
    } else {
        hle_skip("reg-system-open", 1);
    }

    /* The query: return, type and size only. The key handle it returns is never used. */
    if (system_open) {
        REGHANDLE key = 0;
        unsigned int type = HLE_SENTINEL;
        SceSize size = HLE_SENTINEL;
        hle_step("reg-owner-name-info");
        const int info_rc = sceRegGetKeyInfo(system, "owner_name", &key, &type, &size);
        const uint32_t out[2] = {(uint32_t)type, (uint32_t)size};
        hle_record("reg-owner-name-info", "PASS", (uint32_t)info_rc, out, 2);
        if (info_rc == 0) {
            s_nick_key_known = 1;
            s_nick_key_size = (uint32_t)size;
        }
    } else {
        hle_skip("reg-owner-name-info", 2);
    }

    /* Release in reverse order; HLE_SENTINEL marks a handle that was never opened. */
    uint32_t close_out[3] = {HLE_SENTINEL, HLE_SENTINEL, HLE_SENTINEL};
    hle_step("reg-close");
    if (system_open) {
        close_out[0] = (uint32_t)sceRegCloseCategory(system);
    }
    if (config_open) {
        close_out[1] = (uint32_t)sceRegCloseCategory(config);
    }
    if (registry_open) {
        close_out[2] = (uint32_t)sceRegCloseRegistry(registry);
    }
    hle_record("reg-close", "PASS", 0, close_out, 3);
}

/* The return is the only thing kept of each call. The one number taken from the bytes is the
   NUL position of the 0x80 call (the nickname's length in bytes); the buffer is zeroed before
   the next call and again before this function returns. */
static void hle_nick_lengths(void)
{
    uint32_t success_mask = 0;
    uint32_t stored_length = HLE_SENTINEL;
    int results[HLE_NICK_LENGTH_COUNT];
    for (uint32_t i = 0; i < HLE_NICK_LENGTH_COUNT; i++) {
        const int length = s_nick_lengths[i];
        memset(s_nick_buffer, 0xA5, sizeof(s_nick_buffer));
        hle_step(s_nick_length_cases[i]);
        const int rc = sceUtilityGetSystemParamString(PSP_SYSTEMPARAM_ID_STRING_NICKNAME,
                                                      (char *)s_nick_buffer, length);
        results[i] = rc;
        if (rc == 0) {
            success_mask |= 1u << i;
            if (length == 0x80) {
                for (uint32_t j = 0; j < (uint32_t)length; j++) {
                    if (s_nick_buffer[j] == 0) {
                        stored_length = j;
                        break;
                    }
                }
            }
        }
        memset(s_nick_buffer, 0, sizeof(s_nick_buffer));
        const uint32_t out[1] = {(uint32_t)length};
        hle_record(s_nick_length_cases[i], "PASS", (uint32_t)rc, out, 1);
    }

    /* How the refusals line up with the numbers just measured: how many of the eight lengths
       have a result that agrees with "accepted when length >= the key's size", and with
       "accepted when length > the nickname's byte length" (room for the terminator). Each stays
       0xA5A5A5A5 when the number it needs was not obtained. */
    uint32_t agree_key_size = HLE_SENTINEL;
    uint32_t agree_string = HLE_SENTINEL;
    if (s_nick_key_known) {
        agree_key_size = 0;
        for (uint32_t i = 0; i < HLE_NICK_LENGTH_COUNT; i++) {
            const int accepted = results[i] == 0;
            agree_key_size += accepted == ((uint32_t)s_nick_lengths[i] >= s_nick_key_size) ? 1u : 0u;
        }
    }
    if (stored_length != HLE_SENTINEL) {
        agree_string = 0;
        for (uint32_t i = 0; i < HLE_NICK_LENGTH_COUNT; i++) {
            const int accepted = results[i] == 0;
            agree_string += accepted == ((uint32_t)s_nick_lengths[i] > stored_length) ? 1u : 0u;
        }
    }
    const uint32_t summary[5] = {
        s_nick_key_known ? s_nick_key_size : HLE_SENTINEL, stored_length, success_mask,
        agree_key_size, agree_string,
    };
    hle_record("nick-len-summary", "PASS", 0, summary, 5);
}

static int hle_run(void)
{
    hle_nick_registry();
    hle_nick_lengths();
    return 1;
}

#endif /* HLE_CASE_NICKNAME_LIMIT */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_IO_TRUNC

/* #1892: what the PSP does with PSP_O_TRUNC (0x0400) on the Memory Stick, and how a second
   descriptor on the same file sees a truncation. PPSSPP's comment says the PSP truncates at
   open but "if you seek later, you'll recover it"; nobody has measured it. The probe owns one
   file, ms0:/NKTRUNC.BIN. It refuses (a STEP line, no record, COMPLETE FAIL) when that file
   already exists, and touches nothing. It writes only that file and removes it in the last
   cell, which runs even after a failed earlier cell. Every value is an observation recorded
   as a word and never compared: PASS on every cell.

   Words: sceIoOpen/Write/Read/Close/Remove returns as returned; st is sceIoGetstat's st_size
   low word, or the error word when the call failed; an lseek is two words (low, high) of the
   64-bit SceOff sceIoLseek returns; "bytes" is the first four bytes read, little-endian, 0 if
   none; a dump is a count (or the open error) then the first 16 bytes as four such words.
   Flags: RDONLY 1, WRONLY 2, RDWR 3, CREAT 0x200, TRUNC 0x400. base() writes the 16 bytes
   ABCDEFGHIJKLMNOP with flags 0x0602 and its word is the first error or the byte count.

   trunc-open-view (result A=open 0x0603): out0 base, out1 st while open, out2/3 lseek END,
     out4/5 lseek SET 0, out6 read(A,4) count.
   trunc-seek-read (result lseek(A,4,SET) low): out0 its high, out1 read(A,4) count, out2 bytes.
   trunc-seek-write (result lseek(A,8,SET) low): out0 its high, out1 write(A,"WX",2), out2/3
     lseek END, out4 close(A), out5 st, out6 dump count, out7-10 dump bytes.
   trunc-close-nowrite (result A=open 0x0602): out0 base, out1 close(A), out2 st, out3 B=open
     RDONLY, out4/5 lseek END, out6/7 lseek SET 4, out8 read(B,4) count, out9 bytes, out10 close(B).
   trunc-recover-after-close (result A=open 0x0002): out0/1 lseek(A,8,SET), out2 write(A,"WX",2),
     out3 close(A), out4 st, out5 dump count, out6-9 dump bytes.
   two-fd-view (result B=open 0x0003): out0 base, out1 A=open 0x0602, out2/3 lseek(B) END before,
     out4/5 lseek(B) END after, out6/7 lseek(B) SET 0, out8 read(B,4) count, out9 bytes, out10 st
     with A open, out11 close(A), out12 st, out13/14 lseek(B) END, out15 close(B), out16 st.
   two-fd-writer-survives (result A=open 0x0602): out0 base, out1 B=open 0x0003, out2/3 lseek(B)
     END, out4/5 lseek(B) SET 0, out6 write(B,"abcdefghijkl",12), out7 close(A), out8 st,
     out9 close(B), out10 st, out11 dump count, out12-15 dump bytes.
   two-fd-trunc-writes-last (result A=open 0x0602): out0 base, out1 B=open 0x0003, out2
     write(B,"abcdefghijkl",12), out3 close(B), out4 st, out5 write(A,"WX",2), out6 close(A),
     out7 st, out8 dump count, out9-12 dump bytes.
   remove-absent (result: the second sceIoRemove, which expects an error word): out0 the first
     sceIoRemove, the cleanup of whatever the earlier cells left, out1 st. */
#define HLE_IT_PATH "ms0:/NKTRUNC.BIN"
#define HLE_IT_BASE_BYTES 16u
#define HLE_IT_DUMP_BYTES 32u
#define HLE_IT_F_BASE (PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC)
#define HLE_IT_F_RDWR_TRUNC (PSP_O_RDWR | PSP_O_CREAT | PSP_O_TRUNC)
_Static_assert(HLE_IT_F_BASE == 0x0602 && HLE_IT_F_RDWR_TRUNC == 0x0603,
               "the probe flags are the documented words");

static const char s_it_base[] = "ABCDEFGHIJKLMNOP";
static const char s_it_wx[] = "WX";
static const char s_it_lower[] = "abcdefghijkl";

static uint32_t it_base(void)
{
    const SceUID fd = sceIoOpen(HLE_IT_PATH, HLE_IT_F_BASE, 0777);
    if (fd < 0) {
        return (uint32_t)fd;
    }
    const int wrote = sceIoWrite(fd, s_it_base, HLE_IT_BASE_BYTES);
    const int closed = sceIoClose(fd);
    return (uint32_t)(wrote < 0 ? wrote : (closed < 0 ? closed : wrote));
}

static uint32_t it_st(void)
{
    SceIoStat st;
    memset(&st, 0, sizeof(st));
    const int rc = sceIoGetstat(HLE_IT_PATH, &st);
    return rc < 0 ? (uint32_t)rc : (uint32_t)st.st_size;
}

static void it_lseek(SceUID fd, SceOff offset, int whence, uint32_t *lo, uint32_t *hi)
{
    const uint64_t r = (uint64_t)sceIoLseek(fd, offset, whence);
    *lo = (uint32_t)(r & 0xffffffffu);
    *hi = (uint32_t)(r >> 32);
}

static void it_read4(SceUID fd, uint32_t *count, uint32_t *bytes)
{
    uint8_t buf[4] = {0, 0, 0, 0};
    const int n = sceIoRead(fd, buf, sizeof(buf));
    uint32_t word = 0;
    *count = (uint32_t)n;
    if (n > 0) {
        memcpy(&word, buf, sizeof(word));
    }
    *bytes = word;
}

/* out[0] the count (or the open error), out[1..4] the first 16 bytes. */
static void it_dump(uint32_t *out)
{
    uint8_t buf[HLE_IT_DUMP_BYTES];
    memset(buf, 0, sizeof(buf));
    memset(out, 0, 5u * sizeof(uint32_t));
    const SceUID fd = sceIoOpen(HLE_IT_PATH, PSP_O_RDONLY, 0);
    if (fd < 0) {
        out[0] = (uint32_t)fd;
        return;
    }
    const int n = sceIoRead(fd, buf, sizeof(buf));
    (void)sceIoClose(fd);
    out[0] = (uint32_t)n;
    if (n <= 0) {
        memset(buf, 0, sizeof(buf));
    }
    for (uint32_t i = 0; i < 4u; i++) {
        memcpy(&out[1u + i], buf + 4u * i, sizeof(uint32_t));
    }
}

/* Close a descriptor a cell left open; a closed or never-opened one is -1. */
static void it_release(SceUID *fd)
{
    if (*fd >= 0) {
        (void)sceIoClose(*fd);
    }
    *fd = -1;
}

static void it_trunc_group(void)
{
    uint32_t o[11];
    uint32_t ignored;
    uint32_t lo;
    uint32_t dump[5];
    SceUID a;

    hle_step("trunc-open-view");
    memset(o, 0, sizeof(o));
    o[0] = it_base();
    a = sceIoOpen(HLE_IT_PATH, HLE_IT_F_RDWR_TRUNC, 0777);
    o[1] = it_st();
    it_lseek(a, 0, PSP_SEEK_END, &o[2], &o[3]);
    it_lseek(a, 0, PSP_SEEK_SET, &o[4], &o[5]);
    it_read4(a, &o[6], &ignored);
    hle_record("trunc-open-view", "PASS", (uint32_t)a, o, 7);

    hle_step("trunc-seek-read");
    memset(o, 0, sizeof(o));
    it_lseek(a, 4, PSP_SEEK_SET, &lo, &o[0]);
    it_read4(a, &o[1], &o[2]);
    hle_record("trunc-seek-read", "PASS", lo, o, 3);

    hle_step("trunc-seek-write");
    memset(o, 0, sizeof(o));
    it_lseek(a, 8, PSP_SEEK_SET, &lo, &o[0]);
    o[1] = (uint32_t)sceIoWrite(a, s_it_wx, 2);
    it_lseek(a, 0, PSP_SEEK_END, &o[2], &o[3]);
    o[4] = (uint32_t)sceIoClose(a);
    a = -1;
    o[5] = it_st();
    it_dump(dump);
    memcpy(&o[6], dump, sizeof(dump));
    hle_record("trunc-seek-write", "PASS", lo, o, 11);
    it_release(&a);
}

static void it_close_group(void)
{
    uint32_t o[11];
    uint32_t dump[5];
    SceUID a;
    SceUID b;

    hle_step("trunc-close-nowrite");
    memset(o, 0, sizeof(o));
    o[0] = it_base();
    a = sceIoOpen(HLE_IT_PATH, HLE_IT_F_BASE, 0777);
    o[1] = (uint32_t)sceIoClose(a);
    o[2] = it_st();
    b = sceIoOpen(HLE_IT_PATH, PSP_O_RDONLY, 0);
    o[3] = (uint32_t)b;
    it_lseek(b, 0, PSP_SEEK_END, &o[4], &o[5]);
    it_lseek(b, 4, PSP_SEEK_SET, &o[6], &o[7]);
    it_read4(b, &o[8], &o[9]);
    o[10] = (uint32_t)sceIoClose(b);
    hle_record("trunc-close-nowrite", "PASS", (uint32_t)a, o, 11);

    hle_step("trunc-recover-after-close");
    memset(o, 0, sizeof(o));
    a = sceIoOpen(HLE_IT_PATH, PSP_O_WRONLY, 0);
    it_lseek(a, 8, PSP_SEEK_SET, &o[0], &o[1]);
    o[2] = (uint32_t)sceIoWrite(a, s_it_wx, 2);
    o[3] = (uint32_t)sceIoClose(a);
    o[4] = it_st();
    it_dump(dump);
    memcpy(&o[5], dump, sizeof(dump));
    hle_record("trunc-recover-after-close", "PASS", (uint32_t)a, o, 10);
}

static void it_two_fd_view(void)
{
    uint32_t o[17];
    SceUID a;
    SceUID b;

    hle_step("two-fd-view");
    memset(o, 0, sizeof(o));
    o[0] = it_base();
    b = sceIoOpen(HLE_IT_PATH, PSP_O_RDWR, 0777);
    it_lseek(b, 0, PSP_SEEK_END, &o[2], &o[3]);
    a = sceIoOpen(HLE_IT_PATH, HLE_IT_F_BASE, 0777);
    o[1] = (uint32_t)a;
    it_lseek(b, 0, PSP_SEEK_END, &o[4], &o[5]);
    it_lseek(b, 0, PSP_SEEK_SET, &o[6], &o[7]);
    it_read4(b, &o[8], &o[9]);
    o[10] = it_st();
    o[11] = (uint32_t)sceIoClose(a);
    o[12] = it_st();
    it_lseek(b, 0, PSP_SEEK_END, &o[13], &o[14]);
    o[15] = (uint32_t)sceIoClose(b);
    o[16] = it_st();
    hle_record("two-fd-view", "PASS", (uint32_t)b, o, 17);
}

static void it_two_fd_writer_survives(void)
{
    uint32_t o[16];
    uint32_t dump[5];
    SceUID a;
    SceUID b;

    hle_step("two-fd-writer-survives");
    memset(o, 0, sizeof(o));
    o[0] = it_base();
    a = sceIoOpen(HLE_IT_PATH, HLE_IT_F_BASE, 0777);
    b = sceIoOpen(HLE_IT_PATH, PSP_O_RDWR, 0777);
    o[1] = (uint32_t)b;
    it_lseek(b, 0, PSP_SEEK_END, &o[2], &o[3]);
    it_lseek(b, 0, PSP_SEEK_SET, &o[4], &o[5]);
    o[6] = (uint32_t)sceIoWrite(b, s_it_lower, 12);
    o[7] = (uint32_t)sceIoClose(a);
    o[8] = it_st();
    o[9] = (uint32_t)sceIoClose(b);
    o[10] = it_st();
    it_dump(dump);
    memcpy(&o[11], dump, sizeof(dump));
    hle_record("two-fd-writer-survives", "PASS", (uint32_t)a, o, 16);
}

static void it_two_fd_trunc_writes_last(void)
{
    uint32_t o[13];
    uint32_t dump[5];
    SceUID a;
    SceUID b;

    hle_step("two-fd-trunc-writes-last");
    memset(o, 0, sizeof(o));
    o[0] = it_base();
    a = sceIoOpen(HLE_IT_PATH, HLE_IT_F_BASE, 0777);
    b = sceIoOpen(HLE_IT_PATH, PSP_O_RDWR, 0777);
    o[1] = (uint32_t)b;
    o[2] = (uint32_t)sceIoWrite(b, s_it_lower, 12);
    o[3] = (uint32_t)sceIoClose(b);
    o[4] = it_st();
    o[5] = (uint32_t)sceIoWrite(a, s_it_wx, 2);
    o[6] = (uint32_t)sceIoClose(a);
    o[7] = it_st();
    it_dump(dump);
    memcpy(&o[8], dump, sizeof(dump));
    hle_record("two-fd-trunc-writes-last", "PASS", (uint32_t)a, o, 13);
}

/* The probe's file is removed here, and removed again: the second call is the cell. */
static int it_remove_absent(void)
{
    uint32_t o[2];

    hle_step("remove-absent");
    const int cleanup = sceIoRemove(HLE_IT_PATH);
    const int again = sceIoRemove(HLE_IT_PATH);
    o[0] = (uint32_t)cleanup;
    o[1] = it_st();
    hle_record("remove-absent", "PASS", (uint32_t)again, o, 2);
    return cleanup >= 0;
}

static int hle_run(void)
{
    SceIoStat st;
    memset(&st, 0, sizeof(st));
    hle_step("refuse-if-present");
    if (sceIoGetstat(HLE_IT_PATH, &st) >= 0) {
        hle_step("refused-ms0-NKTRUNC.BIN-exists");
        return 0;
    }
    it_trunc_group();
    it_close_group();
    it_two_fd_view();
    it_two_fd_writer_survives();
    it_two_fd_trunc_writes_last();
    return it_remove_absent();
}

#endif /* HLE_CASE_IO_TRUNC */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_THREAD_TIME || PSP_ORACLE_CASE == HLE_CASE_MODULE_CALLS || \
    PSP_ORACLE_CASE == HLE_CASE_MODULE_CALLS_EDGE

/* #6094: calls a tennis game makes and no PSP has answered for. The three cases collect a record's
   words one by one. Every record is PASS with raw words, or SKIP when the thread, callback or module
   it needs was not made, and has a fixed number of words: a word nobody wrote is 0xa5a5a5a5. A step
   line is written before every group of calls, every wait has a timeout and no output pointer is
   NULL or outside the probe's own memory. */
#define TC_OUT 40u

static uint32_t s_out[TC_OUT];
static unsigned s_n;

static void put(uint32_t value)
{
    if (s_n < TC_OUT) {
        s_out[s_n] = value;
    }
    s_n++;
}

static void emit_as(const char *case_id, const char *status, unsigned words, uint32_t result)
{
    const int fits = s_n <= words && words <= TC_OUT;
    while (s_n < words) {
        put(HLE_SENTINEL);
    }
    hle_record(case_id, fits ? status : "FAIL", result, s_out, words);
    s_n = 0;
}

static void emit(const char *case_id, unsigned words, uint32_t result)
{
    emit_as(case_id, "PASS", words, result);
}

/* The object the cell needs was not made: result is the refusal. */
static void skip(const char *case_id, unsigned words, uint32_t result)
{
    s_n = 0;
    emit_as(case_id, "SKIP", words, result);
}

static uint32_t now_us(void)
{
    return (uint32_t)sceKernelGetSystemTimeLow();
}

#endif /* #6094 */

#if PSP_ORACLE_CASE == HLE_CASE_THREAD_TIME

/* #6094, hle-thread-time-calls (240): sceKernelGetThreadCurrentPriority; sceKernelWaitThreadEndCB (who
   is woken, with what, what is left of the timeout, when callbacks run);
   sceKernelRegisterExitCallback (uids and errors; HOME is never pressed);
   sceKernelDcacheWritebackInvalidateAll; sceKernelGetGPI; sceKernelLibcClock, LibcTime and
   LibcGettimeofday. The calls from an interrupt handler, with dispatch off and with interrupts off
   come last. */
#define TT_LONG_US 300000u

/* PSPSDK's psputils.h does not declare it. */
extern unsigned int sceKernelGetGPI(void);

static SceUID thread(int (*entry)(SceSize, void *), int priority)
{
    return sceKernelCreateThread("tt", entry, priority, 0x2000, PSP_THREAD_ATTR_USER, NULL);
}

static void end_thread(SceUID uid)
{
    if (uid >= 0) {
        sceKernelTerminateDeleteThread(uid);
    }
}

/* ---- sceKernelGetThreadCurrentPriority ---------------------------------- */

static volatile uint32_t s_seen[4];

static int priority_thread(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    s_seen[0] = (uint32_t)sceKernelGetThreadCurrentPriority();
    s_seen[1] = (uint32_t)sceKernelChangeThreadPriority(0, 0x40);
    s_seen[2] = (uint32_t)sceKernelGetThreadCurrentPriority();
    return 0;
}

static uint32_t refer_priority(SceUID uid, int current)
{
    SceKernelThreadInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    const int rc = sceKernelReferThreadStatus(uid, &info);
    return rc < 0 ? (uint32_t)rc : (uint32_t)(current ? info.currentPriority : info.initPriority);
}

static void priorities(void)
{
    const SceUID self = sceKernelGetThreadId();
    hle_step("tt-priority-main");
    const int first = sceKernelGetThreadCurrentPriority();
    put(refer_priority(self, 1));
    put(refer_priority(self, 0));
    static const int values[] = {0x10, 0x11, 0x33, 0x6E, 0x6F, 0x0F, 0x70, 0x77};
    for (unsigned i = 0; i < sizeof(values) / sizeof(values[0]); i++) {
        put((uint32_t)sceKernelChangeThreadPriority(self, values[i]));
        put((uint32_t)sceKernelGetThreadCurrentPriority());
        put(refer_priority(self, 0));
    }
    put((uint32_t)sceKernelChangeThreadPriority(self, first));
    put((uint32_t)sceKernelGetThreadCurrentPriority());
    emit("tt-priority-main", 28, (uint32_t)first);

    hle_step("tt-priority-thread");
    s_seen[0] = s_seen[1] = s_seen[2] = HLE_SENTINEL;
    const SceUID uid = thread(priority_thread, 0x18);
    if (uid < 0) {
        skip("tt-priority-thread", 6, (uint32_t)uid);
        return;
    }
    SceUInt timeout = TT_LONG_US;
    put((uint32_t)sceKernelStartThread(uid, 0, NULL));
    put((uint32_t)sceKernelWaitThreadEnd(uid, &timeout));
    put(s_seen[1]);
    put(s_seen[2]);
    put(refer_priority(uid, 1));
    put(refer_priority(uid, 0));
    end_thread(uid);
    emit("tt-priority-thread", 6, s_seen[0]);
}

/* ---- sceKernelWaitThreadEndCB ------------------------------------------- */

typedef struct {
    uint32_t delay_us;     /* before it ends */
    int status;
    int delete_too;        /* sceKernelExitDeleteThread */
} TtTarget;

static volatile TtTarget s_target;

static int target_thread(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    const TtTarget plan = {s_target.delay_us, s_target.status, s_target.delete_too};
    if (plan.delay_us != 0u) {
        sceKernelDelayThread(plan.delay_us);
    }
    if (plan.delete_too) {
        return sceKernelExitDeleteThread(plan.status);
    }
    return sceKernelExitThread(plan.status);
}

static SceUID target(uint32_t delay_us, int status, int delete_too, int priority)
{
    s_target.delay_us = delay_us;
    s_target.status = status;
    s_target.delete_too = delete_too;
    const SceUID uid = thread(target_thread, priority);
    if (uid >= 0) {
        sceKernelStartThread(uid, 0, NULL);
    }
    return uid;
}

/* out: what is left of the timeout, and how long the call took. Returns the call's result. */
static uint32_t wait_cb(SceUID uid, uint32_t timeout_us)
{
    SceUInt timeout = timeout_us;
    const uint32_t before = now_us();
    const int rc = sceKernelWaitThreadEndCB(uid, &timeout);
    const uint32_t took = now_us() - before;
    put((uint32_t)timeout);
    put(took);
    return (uint32_t)rc;
}

static void wait_simple(void)
{
    hle_step("tt-wait-never-started");
    SceUID uid = thread(target_thread, 0x18);
    uint32_t rc = wait_cb(uid, 20000);
    end_thread(uid);
    emit("tt-wait-never-started", 2, rc);

    static const struct { const char *id; int status; } ended[] = {
        {"tt-wait-ended-0x77", 0x77}, {"tt-wait-ended-minus-17", -17}, {"tt-wait-ended-0", 0},
    };
    for (unsigned i = 0; i < sizeof(ended) / sizeof(ended[0]); i++) {
        hle_step(ended[i].id);
        uid = target(0, ended[i].status, 0, 0x18);
        sceKernelDelayThread(5000);
        rc = wait_cb(uid, 20000);
        put(wait_cb(uid, 20000));   /* a second time */
        end_thread(uid);
        emit(ended[i].id, 5, rc);
    }

    hle_step("tt-wait-gone");
    uid = target(0, 0x77, 1, 0x18);
    sceKernelDelayThread(5000);
    rc = wait_cb(uid, 20000);
    emit("tt-wait-gone", 2, rc);

    hle_step("tt-wait-self");
    rc = wait_cb(sceKernelGetThreadId(), 20000);
    emit("tt-wait-self", 2, rc);
    hle_step("tt-wait-uid-0");
    rc = wait_cb(0, 20000);
    emit("tt-wait-uid-0", 2, rc);
    hle_step("tt-wait-uid-minus-1");
    rc = wait_cb(-1, 20000);
    emit("tt-wait-uid-minus-1", 2, rc);
    hle_step("tt-wait-uid-sema");
    const SceUID sema = sceKernelCreateSema("tt", 0, 0, 1, NULL);
    rc = wait_cb(sema, 20000);
    if (sema >= 0) {
        sceKernelDeleteSema(sema);
    }
    emit("tt-wait-uid-sema", 2, rc);

    hle_step("tt-wait-running");
    uid = target(20000, 0x55, 0, 0x18);
    rc = wait_cb(uid, TT_LONG_US);
    end_thread(uid);
    emit("tt-wait-running", 2, rc);
    hle_step("tt-wait-running-negative");
    uid = target(20000, -17, 0, 0x18);
    rc = wait_cb(uid, TT_LONG_US);
    end_thread(uid);
    emit("tt-wait-running-negative", 2, rc);
    hle_step("tt-wait-exit-delete");
    uid = target(20000, 0x56, 1, 0x18);
    rc = wait_cb(uid, TT_LONG_US);
    emit("tt-wait-exit-delete", 2, rc);

    static const struct { const char *id; uint32_t timeout; } late[] = {
        {"tt-wait-timeout-10ms", 10000}, {"tt-wait-timeout-0", 0}, {"tt-wait-timeout-1", 1},
        {"tt-wait-timeout-200", 200},
    };
    for (unsigned i = 0; i < sizeof(late) / sizeof(late[0]); i++) {
        hle_step(late[i].id);
        uid = target(60000, 0x57, 0, 0x18);
        rc = wait_cb(uid, late[i].timeout);
        end_thread(uid);
        emit(late[i].id, 2, rc);
    }
}

/* A second thread that waits, so that this one can disturb its wait. */
typedef struct {
    SceUID target;
    int plain;             /* sceKernelWaitThreadEnd, no callbacks */
    volatile uint32_t result, left, took, order, resumed;
} TtWaiter;

static TtWaiter s_waiters[3];
static volatile uint32_t s_order;

static int waiter_thread(SceSize args, void *argp)
{
    TtWaiter *w = &s_waiters[args == 4u ? *(uint32_t *)argp : 0u];
    SceUInt timeout = TT_LONG_US;
    const uint32_t before = now_us();
    const int rc = w->plain ? sceKernelWaitThreadEnd(w->target, &timeout)
                            : sceKernelWaitThreadEndCB(w->target, &timeout);
    w->order = ++s_order;
    w->resumed = now_us();
    w->took = w->resumed - before;
    w->result = (uint32_t)rc;
    w->left = (uint32_t)timeout;
    return 0;
}

static SceUID waiter(uint32_t index, SceUID target_uid, int plain, int priority)
{
    TtWaiter *w = &s_waiters[index];
    w->target = target_uid;
    w->plain = plain;
    w->result = w->left = w->took = w->order = w->resumed = HLE_SENTINEL;
    const SceUID uid = thread(waiter_thread, priority);
    if (uid >= 0) {
        sceKernelStartThread(uid, sizeof(index), &index);
    }
    return uid;
}

static void put_waiter(uint32_t index)
{
    put(s_waiters[index].left);
    put(s_waiters[index].took);
    put(s_waiters[index].order);
}

static void put_refer(SceUID uid)
{
    SceKernelThreadInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    put((uint32_t)sceKernelReferThreadStatus(uid, &info));
    put((uint32_t)info.status);
    put((uint32_t)info.waitType);
    put((uint32_t)info.waitId);
    put((uint32_t)info.wakeupCount);
    put((uint32_t)info.exitStatus);
}

enum { DISTURB_WAKEUP, DISTURB_RELEASE, DISTURB_TERMINATE, DISTURB_TERMINATE_DELETE,
       DISTURB_SUSPEND, DISTURB_DELETE };

/* out: refer of the waiter while it waits (6), the target's uid, the disturbing call's result, what
   the waiter had 10 ms later (result, left, took, order), then refer again (6). */
static void disturbed(const char *case_id, int how)
{
    const unsigned words = how == DISTURB_SUSPEND ? 30u : 22u;
    hle_step(case_id);
    s_order = 0;
    const SceUID uid = target(80000, 0x58, 0, 0x18);
    const SceUID w = waiter(0, uid, 0, 0x19);
    if (uid < 0 || w < 0) {
        end_thread(w);
        end_thread(uid);
        skip(case_id, words, (uint32_t)uid);
        return;
    }
    sceKernelDelayThread(10000);
    put_refer(w);
    put((uint32_t)uid);
    int rc = -1;
    switch (how) {
    case DISTURB_WAKEUP: rc = sceKernelWakeupThread(w); break;
    case DISTURB_RELEASE: rc = sceKernelReleaseWaitThread(w); break;
    case DISTURB_TERMINATE: rc = sceKernelTerminateThread(uid); break;
    case DISTURB_TERMINATE_DELETE: rc = sceKernelTerminateDeleteThread(uid); break;
    case DISTURB_SUSPEND: rc = sceKernelSuspendThread(w); break;
    case DISTURB_DELETE: rc = sceKernelDeleteThread(uid); break;
    default: break;
    }
    put((uint32_t)rc);
    sceKernelDelayThread(10000);
    put(s_waiters[0].result);
    put_waiter(0);
    put_refer(w);
    if (how == DISTURB_SUSPEND) {   /* its target ends while it is suspended */
        sceKernelDelayThread(90000);
        put(s_waiters[0].result);
        put_refer(w);
        put((uint32_t)sceKernelResumeThread(w));
    }
    SceUInt timeout = TT_LONG_US;
    put((uint32_t)sceKernelWaitThreadEnd(w, &timeout));
    const uint32_t result = s_waiters[0].result;
    put_waiter(0);
    end_thread(w);
    if (how != DISTURB_TERMINATE_DELETE) {
        end_thread(uid);
    }
    emit(case_id, words, result);
}

/* Three threads wait for one: the CB form at 0x1a, the plain form at 0x19, the CB form at 0x1b.
   out: per waiter result, left, took, order. */
static void several_waiters(void)
{
    hle_step("tt-wait-three-waiters");
    s_order = 0;
    const SceUID uid = target(30000, 0x59, 0, 0x18);
    const SceUID a = waiter(0, uid, 0, 0x1A);
    const SceUID b = waiter(1, uid, 1, 0x19);
    const SceUID c = waiter(2, uid, 0, 0x1B);
    sceKernelDelayThread(60000);
    for (uint32_t i = 0; i < 3u; i++) {
        put(s_waiters[i].result);
        put_waiter(i);
    }
    put(s_waiters[0].resumed - s_waiters[1].resumed);
    put(s_waiters[2].resumed - s_waiters[0].resumed);
    end_thread(a);
    end_thread(b);
    end_thread(c);
    end_thread(uid);
    emit("tt-wait-three-waiters", 14, s_order);
}

/* ---- callbacks during the wait ------------------------------------------ */

static volatile uint32_t s_cb_runs, s_cb_count, s_cb_arg, s_cb_common, s_cb_thread, s_cb_first, s_cb_end;
static volatile uint32_t s_cb_takes_us;
static volatile int s_cb_result;
static volatile SceUID s_cb;

static int callback(int arg1, int arg2, void *common)
{
    if (s_cb_runs == 0u) {
        s_cb_first = now_us();
    }
    s_cb_runs++;
    s_cb_count = (uint32_t)arg1;
    s_cb_arg = (uint32_t)arg2;
    s_cb_common = (uint32_t)(uintptr_t)common;
    s_cb_thread = (uint32_t)sceKernelGetThreadId();
    if (s_cb_takes_us != 0u) {
        sceKernelDelayThread(s_cb_takes_us);
    }
    s_cb_end = now_us();
    return s_cb_result;
}

static volatile uint32_t s_notify_times, s_notify_gap_us, s_notify_rc;

static int notifier_thread(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    for (uint32_t i = 0; i < s_notify_times; i++) {
        sceKernelDelayThread(s_notify_gap_us);
        s_notify_rc = (uint32_t)sceKernelNotifyCallback(s_cb, (int)(0x100u + i));
    }
    return 0;
}

typedef struct {
    const char *id;
    uint32_t pending;        /* notified before the wait */
    uint32_t times, gap_us;  /* notified by another thread during it */
    uint32_t target_us;      /* when the target ends; 0: it has ended already */
    uint32_t timeout_us;
    uint32_t takes_us;       /* how long the callback takes */
    int result;              /* what it returns; not 0 deletes it */
    int plain;               /* sceKernelWaitThreadEnd */
    int bad_uid;
} TtCallbackCase;

/* out: left, took, runs, count, arg, common right, thread right, first run after, last run's end
   after, then CheckCallback's result, runs after it, GetCallbackCount, ReferCallback rc,
   notifyCount, notifyArg, the notifier's last result. */
static void during_wait(const TtCallbackCase *c)
{
    hle_step(c->id);
    s_cb = sceKernelCreateCallback("tt", callback, (void *)(uintptr_t)0x5E1F0040u);
    if (s_cb < 0) {
        skip(c->id, 17, (uint32_t)s_cb);
        return;
    }
    s_cb_runs = 0;
    s_cb_count = s_cb_arg = s_cb_common = s_cb_thread = HLE_SENTINEL;
    s_cb_takes_us = c->takes_us;
    s_cb_result = c->result;
    s_notify_times = c->times;
    s_notify_gap_us = c->gap_us;
    s_notify_rc = HLE_SENTINEL;
    const SceUID uid = target(c->target_us, 0x5A, 0, 0x18);
    if (c->target_us == 0u) {
        sceKernelDelayThread(5000);
    }
    for (uint32_t i = 0; i < c->pending; i++) {
        sceKernelNotifyCallback(s_cb, (int)(0x200u + i));
    }
    const SceUID notifier = c->times != 0u ? thread(notifier_thread, 0x17) : -1;
    if (notifier >= 0) {
        sceKernelStartThread(notifier, 0, NULL);
    }
    SceUInt timeout = c->timeout_us;
    const SceUID wait_for = c->bad_uid ? -1 : uid;
    const uint32_t before = now_us();
    s_cb_first = s_cb_end = before - 1u;
    const int rc = c->plain ? sceKernelWaitThreadEnd(wait_for, &timeout)
                            : sceKernelWaitThreadEndCB(wait_for, &timeout);
    const uint32_t took = now_us() - before;
    put((uint32_t)timeout);
    put(took);
    put(s_cb_runs);
    put(s_cb_count);
    put(s_cb_arg);
    put(s_cb_common);
    put(s_cb_thread == (uint32_t)sceKernelGetThreadId());
    put(s_cb_first - before);
    put(s_cb_end - before);
    s_cb_takes_us = 0;
    put((uint32_t)sceKernelCheckCallback());
    put(s_cb_runs);
    put((uint32_t)sceKernelGetCallbackCount(s_cb));
    SceKernelCallbackInfo info;
    memset(&info, 0xA5, sizeof(info));
    info.size = sizeof(info);
    put((uint32_t)sceKernelReferCallbackStatus(s_cb, &info));
    put((uint32_t)info.notifyCount);
    put((uint32_t)info.notifyArg);
    end_thread(notifier);
    put(s_notify_rc);
    end_thread(uid);
    put((uint32_t)sceKernelDeleteCallback(s_cb));
    emit(c->id, 17, (uint32_t)rc);
}

static void callbacks(void)
{
    static const TtCallbackCase cases[] = {
        {.id = "tt-cb-one", .times = 1, .gap_us = 10000, .target_us = 40000, .timeout_us = TT_LONG_US},
        {.id = "tt-cb-two", .times = 2, .gap_us = 10000, .target_us = 40000, .timeout_us = TT_LONG_US},
        {.id = "tt-cb-plain-wait", .times = 2, .gap_us = 10000, .target_us = 40000,
         .timeout_us = TT_LONG_US, .plain = 1},
        {.id = "tt-cb-pending", .pending = 3, .target_us = 20000, .timeout_us = TT_LONG_US},
        {.id = "tt-cb-pending-ended", .pending = 1, .timeout_us = TT_LONG_US},
        {.id = "tt-cb-pending-bad-uid", .pending = 1, .timeout_us = TT_LONG_US, .bad_uid = 1},
        {.id = "tt-cb-returns-1", .times = 2, .gap_us = 10000, .target_us = 40000,
         .timeout_us = TT_LONG_US, .result = 1},
        {.id = "tt-cb-target-ends-inside", .times = 1, .gap_us = 10000, .target_us = 20000,
         .timeout_us = TT_LONG_US, .takes_us = 30000},
        {.id = "tt-cb-timeout-inside", .times = 1, .gap_us = 5000, .target_us = 90000,
         .timeout_us = 15000, .takes_us = 30000},
        {.id = "tt-cb-timeout-after", .times = 1, .gap_us = 5000, .target_us = 90000,
         .timeout_us = 40000, .takes_us = 10000},
        {.id = "tt-cb-timeout-0", .pending = 1, .target_us = 40000, .timeout_us = 0},
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        during_wait(&cases[i]);
    }
}

/* ---- sceKernelRegisterExitCallback --------------------------------------- */

static volatile uint32_t s_exit_other[2];

static int exit_other_thread(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    const SceUID own = sceKernelCreateCallback("tt_other", callback, NULL);
    s_exit_other[0] = (uint32_t)own;
    s_exit_other[1] = (uint32_t)sceKernelRegisterExitCallback(own);
    return 0;
}

static void exit_callback(void)
{
    s_cb_runs = 0;
    s_cb_takes_us = 0;
    s_cb_result = 0;
    const SceUID a = sceKernelCreateCallback("tt_exit_a", callback, NULL);
    const SceUID b = sceKernelCreateCallback("tt_exit_b", callback, NULL);
    const SceUID gone = sceKernelCreateCallback("tt_exit_gone", callback, NULL);
    if (a < 0 || b < 0 || gone < 0) {
        static const char *const ids[] = {"tt-exit-uid-minus-1", "tt-exit-uid-thread",
            "tt-exit-uid-deleted", "tt-exit-first", "tt-exit-same-again", "tt-exit-second",
            "tt-exit-bad-after-good", "tt-exit-uid-0", "tt-exit-first-again",
            "tt-exit-other-thread", "tt-exit-delete-registered"};
        for (unsigned i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
            skip(ids[i], 4, (uint32_t)a);
        }
        return;
    }
    sceKernelDeleteCallback(gone);
    const struct { const char *id; SceUID uid; } cells[] = {
        {"tt-exit-uid-minus-1", -1}, {"tt-exit-uid-thread", sceKernelGetThreadId()},
        {"tt-exit-uid-deleted", gone}, {"tt-exit-first", a}, {"tt-exit-same-again", a},
        {"tt-exit-second", b}, {"tt-exit-bad-after-good", -1}, {"tt-exit-uid-0", 0},
        {"tt-exit-first-again", a},
    };
    for (unsigned i = 0; i < sizeof(cells) / sizeof(cells[0]); i++) {
        hle_step(cells[i].id);
        const int rc = sceKernelRegisterExitCallback(cells[i].uid);
        put((uint32_t)sceKernelGetCallbackCount(a));
        put((uint32_t)sceKernelGetCallbackCount(b));
        put((uint32_t)sceKernelCheckCallback());
        put(s_cb_runs);
        emit(cells[i].id, 4, (uint32_t)rc);
    }

    hle_step("tt-exit-other-thread");   /* that callback goes with its thread */
    s_exit_other[0] = s_exit_other[1] = HLE_SENTINEL;
    const SceUID other = thread(exit_other_thread, 0x18);
    SceUInt timeout = TT_LONG_US;
    put((uint32_t)sceKernelStartThread(other, 0, NULL));
    put((uint32_t)sceKernelWaitThreadEnd(other, &timeout));
    put(s_exit_other[0]);
    end_thread(other);
    put((uint32_t)sceKernelGetCallbackCount((SceUID)s_exit_other[0]));
    emit("tt-exit-other-thread", 4, s_exit_other[1]);

    hle_step("tt-exit-delete-registered");
    put((uint32_t)sceKernelRegisterExitCallback(a));
    const int deleted = sceKernelDeleteCallback(a);
    put((uint32_t)sceKernelRegisterExitCallback(a));
    put((uint32_t)sceKernelRegisterExitCallback(b));   /* a live one stays registered */
    put(s_cb_runs);
    emit("tt-exit-delete-registered", 4, (uint32_t)deleted);
}

/* ---- sceKernelDcacheWritebackInvalidateAll -------------------------------- */

static volatile uint32_t s_line[64] __attribute__((aligned(64)));

static void data_cache(void)
{
    /* The function is declared without a result; $v0 after it is recorded all the same. */
    int (*volatile write_back_invalidate)(void) = (int (*)(void))(uintptr_t)&sceKernelDcacheWritebackInvalidateAll;
    volatile uint32_t *const memory = (volatile uint32_t *)((uintptr_t)s_line | 0x40000000u);

    hle_step("tt-cache-writes-back");
    s_line[0] = 0x11111111u;
    s_line[48] = 0x22222222u;
    sceKernelDcacheWritebackInvalidateAll();
    s_line[0] = 0x33333333u;
    s_line[48] = 0x44444444u;
    const uint32_t before[2] = {memory[0], memory[48]};
    const int rc = write_back_invalidate();
    const uint32_t after[2] = {memory[0], memory[48]};
    put(before[0]);
    put(before[1]);
    put(after[0]);
    put(after[1]);
    emit("tt-cache-writes-back", 4, (uint32_t)rc);

    /* A clean line in the cache, then the memory behind it changes. */
    static const char *const ids[] = {"tt-cache-invalidates", "tt-cache-writeback-all-contrast"};
    for (unsigned i = 0; i < 2u; i++) {
        hle_step(ids[i]);
        s_line[0] = 0x55555555u;
        sceKernelDcacheWritebackInvalidateAll();
        put(s_line[0]);
        memory[0] = 0x66666666u;
        put(s_line[0]);
        if (i == 0u) {
            sceKernelDcacheWritebackInvalidateAll();
        } else {
            sceKernelDcacheWritebackAll();
        }
        const uint32_t read = s_line[0];
        put(memory[0]);
        emit(ids[i], 3, read);
        sceKernelDcacheWritebackInvalidateAll();
    }

    hle_step("tt-cache-time");
    static uint8_t big[32768] __attribute__((aligned(64)));
    for (unsigned i = 0; i < 4u; i++) {
        uint32_t began = now_us();
        sceKernelDcacheWritebackInvalidateAll();
        put(now_us() - began);
        memset(big, (int)i, sizeof(big));
        began = now_us();
        sceKernelDcacheWritebackInvalidateAll();
        put(now_us() - began);
    }
    emit("tt-cache-time", 8, s_out[0]);
}

/* ---- GetGPI and the libc clocks ------------------------------------------ */

static void clocks(void)
{
    hle_step("tt-gpi");
    const uint32_t gpi = (uint32_t)sceKernelGetGPI();
    put((uint32_t)sceKernelGetGPI());
    sceKernelDelayThread(20000);
    put((uint32_t)sceKernelGetGPI());
    emit("tt-gpi", 2, gpi);

    /* Clock against system time, 0, 100 and 300 ms apart. */
    hle_step("tt-libc-clock");
    const uint32_t first = (uint32_t)sceKernelLibcClock();
    put(now_us());
    put((uint32_t)sceKernelLibcClock());
    sceKernelDelayThread(100000);
    put(now_us());
    put((uint32_t)sceKernelLibcClock());
    const uint32_t spin = now_us();
    while (now_us() - spin < 100000u) {
    }
    put(now_us());
    put((uint32_t)sceKernelLibcClock());
    emit("tt-libc-clock", 6, first);

    /* Four words round each output, to see how much is written. */
    uint32_t time_words[4] = {HLE_SENTINEL, HLE_SENTINEL, HLE_SENTINEL, HLE_SENTINEL};
    uint32_t tv[4] = {HLE_SENTINEL, HLE_SENTINEL, HLE_SENTINEL, HLE_SENTINEL};
    uint32_t tz[4] = {HLE_SENTINEL, HLE_SENTINEL, HLE_SENTINEL, HLE_SENTINEL};
    uint64_t ticks[2] = {0, 0};
    int (*volatile get_time)(uint32_t *) = (int (*)(uint32_t *))(uintptr_t)&sceKernelLibcTime;
    int (*volatile get_day)(uint32_t *, uint32_t *) =
        (int (*)(uint32_t *, uint32_t *))(uintptr_t)&sceKernelLibcGettimeofday;

    hle_step("tt-libc-time");
    const int time_result = get_time(time_words);
    const int day_result = get_day(tv, tz);
    const int tick_result = sceRtcGetCurrentTick(&ticks[0]);
    ScePspDateTime local;
    memset(&local, 0, sizeof(local));
    const int local_result = sceRtcGetCurrentClockLocalTime(&local);
    ticks[1] = 0;
    const int local_tick = sceRtcGetTick(&local, &ticks[1]);
    for (unsigned i = 0; i < 4u; i++) {
        put(time_words[i]);
    }
    put((uint32_t)day_result);
    for (unsigned i = 0; i < 4u; i++) {
        put(tv[i]);
    }
    for (unsigned i = 0; i < 4u; i++) {
        put(tz[i]);
    }
    put((uint32_t)tick_result);
    put((uint32_t)ticks[0]);
    put((uint32_t)(ticks[0] >> 32));
    put((uint32_t)local_result);
    put((uint32_t)local_tick);
    put((uint32_t)ticks[1]);
    put((uint32_t)(ticks[1] >> 32));
    emit("tt-libc-time", 20, (uint32_t)time_result);

    /* Do the two and the RTC change second together, and how fine is gettimeofday? */
    hle_step("tt-libc-second");
    const uint32_t began = now_us();
    get_day(tv, tz);
    const uint32_t old_second = tv[0];
    uint32_t old_time = (uint32_t)get_time(time_words);
    uint32_t day_at = 0, time_at = 0, day_usec = HLE_SENTINEL, time_usec = HLE_SENTINEL;
    uint32_t smallest = 0xFFFFFFFFu, last_usec = tv[1], back = 0, calls = 0;
    while ((day_at == 0u || time_at == 0u) && now_us() - began < 1500000u) {
        get_day(tv, tz);
        calls++;
        if (tv[0] == old_second) {
            const uint32_t step = tv[1] - last_usec;
            if ((int32_t)step < 0) {
                back++;
            } else if (step != 0u && step < smallest) {
                smallest = step;
            }
            last_usec = tv[1];
        } else if (day_at == 0u) {
            day_at = now_us() - began;
            day_usec = tv[1];
        }
        const uint32_t second = (uint32_t)get_time(time_words);
        if (second != old_time && time_at == 0u) {
            time_at = now_us() - began;
            get_day(tv, tz);
            time_usec = tv[1];
        }
    }
    put(old_second);
    put(old_time);
    put(day_at);
    put(day_usec);
    put(time_at);
    put(time_usec);
    put(smallest);
    put(back);
    put(calls);
    emit("tt-libc-second", 9, calls);
}

/* ---- last: an interrupt handler, dispatch off, interrupts off -------------- */

static volatile uint32_t s_irq[6];
static volatile SceUID s_irq_target;

static SceUInt alarm_handler(void *common)
{
    (void)common;
    SceUInt timeout = 1000;
    s_irq[0] = (uint32_t)sceKernelGetThreadCurrentPriority();
    s_irq[1] = (uint32_t)sceKernelWaitThreadEndCB(s_irq_target, &timeout);
    s_irq[2] = (uint32_t)timeout;
    s_irq[3] = (uint32_t)sceKernelLibcClock();
    s_irq[4] = now_us();
    s_irq[5] = 1u;
    return 0;
}

static void odd_contexts(void)
{
    const SceUID ended = target(0, 0x5B, 0, 0x18);
    sceKernelDelayThread(5000);
    const SceUID running = target(200000, 0x5C, 0, 0x18);

    hle_step("tt-dispatch-off");
    SceUInt timeout = 1000;
    SceUInt timeout_running = 1000;
    const int state = sceKernelSuspendDispatchThread();
    const int priority = sceKernelGetThreadCurrentPriority();
    const int rc_ended = sceKernelWaitThreadEndCB(ended, &timeout);
    const int rc_running = sceKernelWaitThreadEndCB(running, &timeout_running);
    const int resumed = sceKernelResumeDispatchThread(state);
    put((uint32_t)rc_ended);
    put((uint32_t)timeout);
    put((uint32_t)rc_running);
    put((uint32_t)timeout_running);
    put((uint32_t)state);
    put((uint32_t)resumed);
    emit("tt-dispatch-off", 6, (uint32_t)priority);

    hle_step("tt-alarm-handler");
    s_irq_target = running;
    for (unsigned i = 0; i < 6u; i++) {
        s_irq[i] = HLE_SENTINEL;
    }
    s_irq[5] = 0;
    const SceUID alarm = sceKernelSetAlarm(2000, alarm_handler, NULL);
    sceKernelDelayThread(20000);
    if (alarm >= 0 && s_irq[5] == 0u) {
        sceKernelCancelAlarm(alarm);
    }
    put((uint32_t)alarm);
    for (unsigned i = 1; i < 6u; i++) {
        put(s_irq[i]);
    }
    emit("tt-alarm-handler", 6, s_irq[0]);

    hle_step("tt-interrupts-off");
    timeout = 1000;
    timeout_running = 1000;
    const unsigned int intr = sceKernelCpuSuspendIntr();
    const int priority_off = sceKernelGetThreadCurrentPriority();
    const int ended_off = sceKernelWaitThreadEndCB(ended, &timeout);
    const int running_off = sceKernelWaitThreadEndCB(running, &timeout_running);
    sceKernelCpuResumeIntr(intr);
    put((uint32_t)ended_off);
    put((uint32_t)timeout);
    put((uint32_t)running_off);
    put((uint32_t)timeout_running);
    emit("tt-interrupts-off", 4, (uint32_t)priority_off);
    end_thread(ended);
    end_thread(running);
}

static int hle_run(void)
{
    priorities();
    wait_simple();
    disturbed("tt-wait-wakeup", DISTURB_WAKEUP);
    disturbed("tt-wait-release", DISTURB_RELEASE);
    disturbed("tt-wait-terminate", DISTURB_TERMINATE);
    disturbed("tt-wait-terminate-delete", DISTURB_TERMINATE_DELETE);
    disturbed("tt-wait-suspend", DISTURB_SUSPEND);
    disturbed("tt-wait-delete-refused", DISTURB_DELETE);
    several_waiters();
    callbacks();
    clocks();
    data_cache();
    exit_callback();
    odd_contexts();
    return 1;
}

#endif /* HLE_CASE_THREAD_TIME */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_MODULE_CALLS || PSP_ORACLE_CASE == HLE_CASE_MODULE_CALLS_EDGE

/* #6094: the module manager calls a game makes, on a small module of our own with a module_start and
   a module_stop (probe_hle_nostart_helper.c, case 242, host0:/hle_module_calls_helper.prx). Modules
   with no module_start and sceKernelSelfStopUnloadModule have their answers already
   (PSP-HLE-MODULE-NOSTART-001, PSP-HLE-SELFSTOP-001).
   - hle-module-calls (241): sceKernelGetModuleId and GetModuleIdByAddress, then LoadModule,
     StartModule, StopModule and UnloadModule: results, options, wrong uids and wrong states, what
     module_start and module_stop are given, their threads, and what their return values lead to.
   - hle-module-calls-edge (243): the same calls while another thread is inside module_start or
     module_stop, a cut-off module file, input pointers a user program may not use, the probe's own
     module, an unload while the module's thread lives, and last of all
     sceKernelStopUnloadSelfModuleWithStatus from the helper's own thread.
   Files: three small made-up ones on host0, removed again. */
#define MC_HELPER "host0:/hle_module_calls_helper.prx"

static volatile uint32_t s_words[MC_WORDS] __attribute__((aligned(64)));
static McBlock s_block;
static SceKernelModuleInfo s_info __attribute__((aligned(16)));

static uint32_t by_address(uint32_t address)
{
    return (uint32_t)sceKernelGetModuleIdByAddress((const void *)(uintptr_t)address);
}

/* A fresh set of words, and the default block: module_start returns 0 and makes no thread. */
static void fresh(void)
{
    for (unsigned i = 0; i < MC_WORDS; i++) {
        s_words[i] = MC_SENTINEL;
    }
    s_words[MC_W_START_COUNT] = 0;
    s_words[MC_W_STOP_COUNT] = 0;
    s_words[MC_W_SET_STOP_RESULT] = 0;
    s_words[MC_W_SET_STOP_DELAY] = 0;
    memset(&s_block, 0, sizeof(s_block));
    s_block.magic = MC_MAGIC;
    s_block.words = (uint32_t *)(uintptr_t)s_words;
}

static SceUID load(const char *step)
{
    hle_step(step);
    return sceKernelLoadModule(MC_HELPER, 0, NULL);
}

static uint32_t start(SceUID uid, uint32_t *status_out, SceKernelSMOption *option)
{
    int status = (int)MC_SENTINEL;
    const int rc = sceKernelStartModule(uid, sizeof(s_block), &s_block, &status, option);
    *status_out = (uint32_t)status;
    return (uint32_t)rc;
}

static uint32_t stop(SceUID uid, uint32_t *status_out)
{
    int status = (int)MC_SENTINEL;
    const int rc = sceKernelStopModule(uid, 0, NULL, &status, NULL);
    *status_out = (uint32_t)status;
    return (uint32_t)rc;
}

static uint32_t query(SceUID uid)
{
    memset(&s_info, 0xA5, sizeof(s_info));
    s_info.size = sizeof(s_info);
    return (uint32_t)sceKernelQueryModuleInfo(uid, &s_info);
}

/* out: stop and unload of an instance whatever state it is in: stop rc, status, unload rc. */
static void put_end(SceUID uid)
{
    uint32_t status;
    s_words[MC_W_SET_STOP_RESULT] = 0;
    s_words[MC_W_SET_STOP_DELAY] = 0;
    put(stop(uid, &status));
    put(status);
    put((uint32_t)sceKernelUnloadModule(uid));
}

static void put_words(unsigned first, unsigned count)
{
    for (unsigned i = 0; i < count; i++) {
        put(s_words[first + i]);
    }
}

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_MODULE_CALLS

#define MC_GARBAGE "host0:/nk_mc_garbage.prx"
#define MC_EMPTY "host0:/nk_mc_empty.prx"

static uint32_t s_probe_data = 1u;
static volatile uint32_t s_thread_answer[2];

static int id_thread(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    s_thread_answer[0] = (uint32_t)sceKernelGetModuleId();
    s_thread_answer[1] = by_address((uint32_t)(uintptr_t)&id_thread);
    return 0;
}

/* GetModuleId and GetModuleIdByAddress for the probe itself and for addresses no module owns. */
static void own_ids(void)
{
    uint32_t local = 0;
    hle_step("mc-id-own");
    put(by_address((uint32_t)(uintptr_t)&own_ids));
    put(by_address((uint32_t)(uintptr_t)&s_probe_data));
    put(by_address((uint32_t)(uintptr_t)s_words));
    put(by_address((uint32_t)(uintptr_t)&local));
    put(by_address((uint32_t)(uintptr_t)&sceKernelGetModuleId));
    put((uint32_t)(uintptr_t)&own_ids);
    emit("mc-id-own", 6, (uint32_t)sceKernelGetModuleId());

    hle_step("mc-id-own-thread");
    s_thread_answer[0] = s_thread_answer[1] = MC_SENTINEL;
    const SceUID tid = sceKernelCreateThread("mc_id", id_thread, 0x18, 0x1000, PSP_THREAD_ATTR_USER, NULL);
    if (tid >= 0) {
        SceUInt timeout = 500000;
        put((uint32_t)sceKernelStartThread(tid, 0, NULL));
        put((uint32_t)sceKernelWaitThreadEnd(tid, &timeout));
        put(s_thread_answer[1]);
        sceKernelTerminateDeleteThread(tid);
    }
    emit("mc-id-own-thread", 3, s_thread_answer[0]);

    /* The addresses are only compared, never read. */
    static const uint32_t addresses[] = {0u, 4u, 0x08000000u, 0x04000000u, 0x0C000000u,
                                         0x88000000u, 0xFFFFFFFCu};
    hle_step("mc-id-no-module");
    for (unsigned i = 0; i < sizeof(addresses) / sizeof(addresses[0]); i++) {
        put(by_address(addresses[i]));
    }
    emit("mc-id-no-module", 7, s_out[0]);
}

static void make_file(const char *path, unsigned size)
{
    uint8_t bytes[64];
    memset(bytes, 0x4E, sizeof(bytes));
    const SceUID fd = sceIoOpen(path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
    if (fd >= 0) {
        if (size != 0u) {
            sceIoWrite(fd, bytes, size);
        }
        sceIoClose(fd);
    }
}

/* out: the load's rc; if it loaded, the unload's rc. */
static void load_path(const char *case_id, const char *path)
{
    hle_step(case_id);
    const SceUID uid = sceKernelLoadModule(path, 0, NULL);
    if (uid >= 0) {
        put((uint32_t)sceKernelUnloadModule(uid));
    }
    emit(case_id, 1, (uint32_t)uid);
}

static void load_option(const char *case_id, int flags, SceSize size, SceUID partition, char position)
{
    SceKernelLMOption option;
    memset(&option, 0, sizeof(option));
    option.size = size;
    option.mpidtext = partition;
    option.mpiddata = partition;
    option.position = position;
    option.access = 1;
    hle_step(case_id);
    const SceUID uid = sceKernelLoadModule(MC_HELPER, flags, &option);
    if (uid >= 0) {
        put(query(uid));
        put(s_info.text_addr);
        put((uint32_t)sceKernelUnloadModule(uid));
    }
    emit(case_id, 3, (uint32_t)uid);
}

static void loads(void)
{
    hle_step("mc-load");
    const SceUID uid = sceKernelLoadModule(MC_HELPER, 0, NULL);
    if (uid < 0) {
        skip("mc-load", 10, (uint32_t)uid);
        skip("mc-id-by-address", 10, MC_SENTINEL);
        skip("mc-stop-loaded", 1, MC_SENTINEL);
        skip("mc-unload-loaded", 2, MC_SENTINEL);
    } else {
        put(query(uid));
        const uint32_t text = s_info.text_addr;
        const uint32_t text_size = s_info.text_size;
        const uint32_t whole = text_size + s_info.data_size + s_info.bss_size;
        put(s_info.entry_addr);
        put(text);
        put(text_size);
        put(s_info.data_size);
        put(s_info.bss_size);
        put(s_info.attribute);
        put((uint32_t)(uint8_t)s_info.nsegment);
        put((uint32_t)s_info.segmentaddr[0]);
        put((uint32_t)s_info.segmentsize[0]);
        emit("mc-load", 10, (uint32_t)uid);

        /* The addresses are only compared, never read. */
        hle_step("mc-id-by-address");
        put(by_address(text));
        put(by_address(text + 1u));
        put(by_address(text + text_size - 1u));
        put(by_address(text + text_size));
        put(by_address(text + whole - 4u));
        put(by_address(text + whole));
        put(by_address(text + whole + 0x100u));
        put(by_address(text - 4u));
        put(by_address(text | 0x40000000u));
        put(by_address(text | 0x80000000u));
        emit("mc-id-by-address", 10, s_out[0]);

        uint32_t status;
        hle_step("mc-stop-loaded");
        const uint32_t rc = stop(uid, &status);
        put(status);
        emit("mc-stop-loaded", 1, rc);

        hle_step("mc-unload-loaded");
        const uint32_t unload = (uint32_t)sceKernelUnloadModule(uid);
        put(by_address(text));
        put(query(uid));
        emit("mc-unload-loaded", 2, unload);
    }

    load_path("mc-load-missing", "host0:/nk_mc_no_such_file.prx");
    load_path("mc-load-missing-ms0", "ms0:/nk_mc_no_such_file.prx");
    load_path("mc-load-missing-folder", "host0:/nk_mc_no_such_folder/a.prx");
    load_path("mc-load-empty-path", "");
    load_path("mc-load-folder", "host0:/");
    load_path("mc-load-no-device", "nk_mc_nodev:/a.prx");
    load_path("mc-load-no-colon", "nk_mc_no_such_file.prx");
    make_file(MC_GARBAGE, 64);
    load_path("mc-load-garbage", MC_GARBAGE);
    sceIoRemove(MC_GARBAGE);
    make_file(MC_EMPTY, 0);
    load_path("mc-load-empty-file", MC_EMPTY);
    sceIoRemove(MC_EMPTY);

    load_option("mc-load-opt-low", 0, sizeof(SceKernelLMOption), 2, 0);
    load_option("mc-load-opt-high", 0, sizeof(SceKernelLMOption), 2, 1);
    load_option("mc-load-opt-flags-1", 1, sizeof(SceKernelLMOption), 2, 0);
    load_option("mc-load-opt-position-9", 0, sizeof(SceKernelLMOption), 2, 9);
    load_option("mc-load-opt-partition-9", 0, sizeof(SceKernelLMOption), 9, 0);
    load_option("mc-load-opt-size-0", 0, 0, 2, 0);
    load_option("mc-load-opt-size-16", 0, 16, 2, 0);
}

/* One instance through its whole life, each step twice where a second time means something. */
static void whole_life(void)
{
    uint32_t status;
    fresh();
    const SceUID uid = load("mc-life-load");
    if (uid < 0) {
        static const struct { const char *id; unsigned words; } rows[] = {
            {"mc-start", 14}, {"mc-start-where", 5}, {"mc-start-again", 2}, {"mc-unload-started", 2},
            {"mc-stop", 13}, {"mc-stop-again", 2}, {"mc-restart", 5}, {"mc-unload", 2},
            {"mc-unload-again", 0}, {"mc-start-unloaded", 1}, {"mc-stop-unloaded", 1}};
        for (unsigned i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
            skip(rows[i].id, rows[i].words, (uint32_t)uid);
        }
        return;
    }
    hle_step("mc-start");
    uint32_t rc = start(uid, &status, NULL);
    put((uint32_t)uid);
    put(status);
    put(sizeof(s_block));
    put((uint32_t)(uintptr_t)&s_block);
    put_words(MC_W_START, MC_W_STOP);   /* every start word */
    emit("mc-start", 14, rc);

    hle_step("mc-start-where");
    put(by_address(s_words[MC_W_ANCHOR]));
    put(by_address(s_words[MC_W_DATA]));
    put((uint32_t)sceKernelGetThreadCurrentPriority());
    SceKernelThreadInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    put((uint32_t)sceKernelReferThreadStatus((SceUID)s_words[MC_W_START_TID], &info));
    put((uint32_t)sceKernelGetThreadId());
    emit("mc-start-where", 5, s_words[MC_W_START_MODID]);

    hle_step("mc-start-again");
    rc = start(uid, &status, NULL);
    put(status);
    put(s_words[MC_W_START_COUNT]);
    emit("mc-start-again", 2, rc);

    hle_step("mc-unload-started");
    rc = (uint32_t)sceKernelUnloadModule(uid);
    put(s_words[MC_W_STOP_COUNT]);
    put(by_address(s_words[MC_W_ANCHOR]));
    emit("mc-unload-started", 2, rc);

    /* module_stop gets eight bytes and returns 0x55. */
    static uint32_t stop_args[2] = {0x5E1F0055u, 0x5E1F0056u};
    int stop_status = (int)MC_SENTINEL;
    s_words[MC_W_SET_STOP_RESULT] = 0x55;
    hle_step("mc-stop");
    rc = (uint32_t)sceKernelStopModule(uid, sizeof(stop_args), stop_args, &stop_status, NULL);
    put((uint32_t)stop_status);
    put((uint32_t)(uintptr_t)stop_args);
    put_words(MC_W_STOP, MC_W_ANCHOR - MC_W_STOP);
    put(by_address(s_words[MC_W_ANCHOR]));
    emit("mc-stop", 13, rc);

    hle_step("mc-stop-again");
    rc = stop(uid, &status);
    put(status);
    put(s_words[MC_W_STOP_COUNT]);
    emit("mc-stop-again", 2, rc);

    s_words[MC_W_SET_STOP_RESULT] = 0;
    hle_step("mc-restart");
    rc = start(uid, &status, NULL);
    put(status);
    put(s_words[MC_W_START_COUNT]);
    put(stop(uid, &status));
    put(status);
    put(s_words[MC_W_STOP_COUNT]);
    emit("mc-restart", 5, rc);

    hle_step("mc-unload");
    rc = (uint32_t)sceKernelUnloadModule(uid);
    put(by_address(s_words[MC_W_ANCHOR]));
    put(query(uid));
    emit("mc-unload", 2, rc);
    hle_step("mc-unload-again");
    emit("mc-unload-again", 0, (uint32_t)sceKernelUnloadModule(uid));
    hle_step("mc-start-unloaded");
    rc = start(uid, &status, NULL);
    put(status);
    emit("mc-start-unloaded", 1, rc);
    hle_step("mc-stop-unloaded");
    rc = stop(uid, &status);
    put(status);
    emit("mc-stop-unloaded", 1, rc);
}

/* What a module_start result leads to: is the module still there, does it stop, does it unload? */
static void start_result(const char *case_id, uint32_t result)
{
    uint32_t status;
    fresh();
    s_block.start_result = result;
    const SceUID uid = load(case_id);
    if (uid < 0) {
        skip(case_id, 9, (uint32_t)uid);
        return;
    }
    const uint32_t rc = start(uid, &status, NULL);
    put((uint32_t)uid);
    put(status);
    put(s_words[MC_W_START_COUNT]);
    put(by_address(s_words[MC_W_ANCHOR]));
    put(query(uid));
    put_end(uid);
    put(s_words[MC_W_STOP_COUNT]);
    emit(case_id, 9, rc);
}

/* What a module_stop result leads to: does the module unload, and can it be stopped again? */
static void stop_result(const char *case_id, uint32_t result)
{
    uint32_t status;
    fresh();
    const SceUID uid = load(case_id);
    if (uid < 0) {
        skip(case_id, 8, (uint32_t)uid);
        return;
    }
    put(start(uid, &status, NULL));
    s_words[MC_W_SET_STOP_RESULT] = result;
    const uint32_t rc = stop(uid, &status);
    put(status);
    put(s_words[MC_W_STOP_COUNT]);
    const uint32_t unload = (uint32_t)sceKernelUnloadModule(uid);
    put(unload);
    if ((int)unload < 0) {
        put_end(uid);
        put(s_words[MC_W_STOP_COUNT]);
    }
    emit(case_id, 8, rc);
}

/* StartModule's options: what module_start's thread got; after a refusal, a plain start. */
static void start_option(const char *case_id, SceSize size, SceUID partition, SceSize stack, int priority)
{
    uint32_t status;
    SceKernelSMOption option;
    memset(&option, 0, sizeof(option));
    option.size = size;
    option.mpidstack = partition;
    option.stacksize = stack;
    option.priority = priority;
    fresh();
    const SceUID uid = load(case_id);
    if (uid < 0) {
        skip(case_id, 11, (uint32_t)uid);
        return;
    }
    const uint32_t rc = start(uid, &status, &option);
    put(status);
    put(s_words[MC_W_START_COUNT]);
    put_words(MC_W_START_PRIO, 3);
    if ((int)rc < 0) {
        put(start(uid, &status, NULL));
        put(status);
        put(s_words[MC_W_START_COUNT]);
    } else {
        put(MC_SENTINEL);
        put(MC_SENTINEL);
        put(MC_SENTINEL);
    }
    put_end(uid);
    emit(case_id, 11, rc);
}

static void stop_option(void)
{
    uint32_t status;
    SceKernelSMOption option;
    memset(&option, 0, sizeof(option));
    option.size = sizeof(option);
    option.mpidstack = 2;
    option.stacksize = 0x2000;
    option.priority = 0x35;
    fresh();
    const SceUID uid = load("mc-stop-option");
    if (uid < 0) {
        skip("mc-stop-option", 11, (uint32_t)uid);
        return;
    }
    put(start(uid, &status, NULL));
    int stop_status = (int)MC_SENTINEL;
    const int rc = sceKernelStopModule(uid, 0, NULL, &stop_status, &option);
    put((uint32_t)stop_status);
    put_words(MC_W_STOP_ARGS, MC_W_ANCHOR - MC_W_STOP_ARGS);
    put((uint32_t)sceKernelUnloadModule(uid));
    emit("mc-stop-option", 11, (uint32_t)rc);
}

/* Do StartModule and StopModule wait for the entry they run? Both entries take 30 ms. */
static void entry_waits(void)
{
    uint32_t status;
    fresh();
    s_block.start_delay_us = 30000;
    s_words[MC_W_SET_STOP_DELAY] = 30000;
    const SceUID uid = load("mc-entry-waits");
    if (uid < 0) {
        skip("mc-entry-waits", 6, (uint32_t)uid);
        return;
    }
    uint32_t before = now_us();
    const uint32_t rc = start(uid, &status, NULL);
    put(now_us() - before);
    put(status);
    before = now_us();
    put(stop(uid, &status));
    put(now_us() - before);
    put(status);
    put((uint32_t)sceKernelUnloadModule(uid));
    emit("mc-entry-waits", 6, rc);
}

/* Uids that name no module: start, stop and unload, with the two status words. */
static void wrong_uid(const char *case_id, SceUID uid)
{
    uint32_t status;
    fresh();
    hle_step(case_id);
    const uint32_t rc = start(uid, &status, NULL);
    put(status);
    put(stop(uid, &status));
    put(status);
    put((uint32_t)sceKernelUnloadModule(uid));
    put(query(uid));
    emit(case_id, 5, rc);
}

static int hle_run(void)
{
    own_ids();
    loads();
    whole_life();
    start_result("mc-start-result-1", 1u);
    start_result("mc-start-result-2", 2u);
    start_result("mc-start-result-0x1234", 0x1234u);
    start_result("mc-start-result-minus-1", 0xFFFFFFFFu);
    start_result("mc-start-result-0x80020001", 0x80020001u);
    stop_result("mc-stop-result-1", 1u);
    stop_result("mc-stop-result-2", 2u);
    stop_result("mc-stop-result-minus-1", 0xFFFFFFFFu);
    start_option("mc-start-opt-plain", sizeof(SceKernelSMOption), 2, 0x3000, 0x31);
    start_option("mc-start-opt-zeros", sizeof(SceKernelSMOption), 0, 0, 0);
    start_option("mc-start-opt-size-0", 0, 2, 0x3000, 0x31);
    start_option("mc-start-opt-size-16", 16, 2, 0x3000, 0x31);
    start_option("mc-start-opt-stack-0x10", sizeof(SceKernelSMOption), 2, 0x10, 0x31);
    start_option("mc-start-opt-priority-5", sizeof(SceKernelSMOption), 2, 0x3000, 5);
    start_option("mc-start-opt-priority-0x7f", sizeof(SceKernelSMOption), 2, 0x3000, 0x7F);
    start_option("mc-start-opt-partition-9", sizeof(SceKernelSMOption), 9, 0x3000, 0x31);
    stop_option();
    entry_waits();
    wrong_uid("mc-wrong-uid-minus-1", -1);
    wrong_uid("mc-wrong-uid-0x7fffffff", 0x7FFFFFFF);
    wrong_uid("mc-wrong-uid-thread", sceKernelGetThreadId());
    wrong_uid("mc-wrong-uid-0", 0);   /* last: 0 could mean the caller's own module */
    return 1;
}

#endif /* HLE_CASE_MODULE_CALLS */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_MODULE_CALLS_EDGE

#define MC_CUT "host0:/nk_mc_cut.prx"

/* Another thread starts (or stops) the module, whose entry then takes 60 ms. */
static volatile SceUID s_busy_uid;
static volatile int s_busy_stop;
static volatile uint32_t s_busy[3];

static int busy_thread(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    uint32_t status = MC_SENTINEL;
    s_busy[0] = s_busy_stop ? stop(s_busy_uid, &status) : start(s_busy_uid, &status, NULL);
    s_busy[1] = status;
    s_busy[2] = now_us();
    return 0;
}

/* The five calls while module_start (or module_stop) is running on the other thread. A call that
   waits instead of refusing returns once that entry has ended. */
static void busy(const char *case_id, int while_stopping)
{
    uint32_t status;
    fresh();
    const SceUID uid = load(case_id);
    if (uid < 0) {
        skip(case_id, 20, (uint32_t)uid);
        return;
    }
    if (while_stopping) {
        start(uid, &status, NULL);
        s_words[MC_W_SET_STOP_DELAY] = 60000;
    } else {
        s_block.start_delay_us = 60000;
    }
    s_busy_uid = uid;
    s_busy_stop = while_stopping;
    s_busy[0] = s_busy[1] = s_busy[2] = MC_SENTINEL;
    const SceUID tid = sceKernelCreateThread("mc_busy", busy_thread, 0x18, 0x2000, PSP_THREAD_ATTR_USER, NULL);
    if (tid < 0) {
        sceKernelUnloadModule(uid);
        skip(case_id, 20, (uint32_t)tid);
        return;
    }
    const uint32_t began = now_us();
    sceKernelStartThread(tid, 0, NULL);
    sceKernelDelayThread(10000);
    put(s_words[while_stopping ? MC_W_STOP : MC_W_START]);
    const uint32_t rc = (uint32_t)sceKernelUnloadModule(uid);
    put(now_us() - began);
    put(stop(uid, &status));
    put(status);
    put(now_us() - began);
    put(start(uid, &status, NULL));
    put(status);
    put(now_us() - began);
    put(by_address(s_words[MC_W_ANCHOR]));
    const SceUID second = sceKernelLoadModule(MC_HELPER, 0, NULL);
    put((uint32_t)second);
    put(now_us() - began);
    SceUInt timeout = 1000000;
    put((uint32_t)sceKernelWaitThreadEnd(tid, &timeout));
    put(s_busy[0]);
    put(s_busy[1]);
    put(s_busy[2] - began);
    put(s_words[MC_W_START_COUNT]);
    put(s_words[MC_W_STOP_COUNT]);
    sceKernelTerminateDeleteThread(tid);
    if (second >= 0) {
        sceKernelUnloadModule(second);
    }
    put_end(uid);
    emit(case_id, 20, rc);
}

/* The first bytes of the helper's own file, as a file of their own. */
static void cut_file(const char *case_id, unsigned size)
{
    static uint8_t bytes[1024];
    hle_step(case_id);
    memset(bytes, 0, sizeof(bytes));
    SceUID fd = sceIoOpen(MC_HELPER, PSP_O_RDONLY, 0);
    const int got = fd >= 0 ? sceIoRead(fd, bytes, size) : fd;
    if (fd >= 0) {
        sceIoClose(fd);
    }
    fd = sceIoOpen(MC_CUT, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
    if (got != (int)size || fd < 0) {
        if (fd >= 0) {
            sceIoClose(fd);
        }
        skip(case_id, 1, (uint32_t)got);
        return;
    }
    sceIoWrite(fd, bytes, size);
    sceIoClose(fd);
    const SceUID uid = sceKernelLoadModule(MC_CUT, 0, NULL);
    if (uid >= 0) {
        put((uint32_t)sceKernelUnloadModule(uid));
    }
    sceIoRemove(MC_CUT);
    emit(case_id, 1, (uint32_t)uid);
}

/* Input pointers only: a path, a load option and an argument block a user program may not read. */
static void bad_pointers(void)
{
    const char *const kernel_path = (const char *)(uintptr_t)0x88000000u;
    void *const kernel_block = (void *)(uintptr_t)0x88000000u;
    const char *volatile no_path = NULL;
    int status = (int)MC_SENTINEL;

    hle_step("me-path-kernel");
    emit("me-path-kernel", 0, (uint32_t)sceKernelLoadModule(kernel_path, 0, NULL));
    hle_step("me-option-kernel");
    SceUID uid = sceKernelLoadModule(MC_HELPER, 0, (SceKernelLMOption *)kernel_block);
    if (uid >= 0) {
        put((uint32_t)sceKernelUnloadModule(uid));
    }
    emit("me-option-kernel", 1, (uint32_t)uid);

    fresh();
    uid = load("me-args-load");
    if (uid < 0) {
        skip("me-args-kernel", 4, (uint32_t)uid);
    } else {
        hle_step("me-args-kernel");
        const int rc = sceKernelStartModule(uid, 8, kernel_block, &status, NULL);
        put((uint32_t)status);
        put_end(uid);
        emit("me-args-kernel", 4, (uint32_t)rc);
    }
    hle_step("me-path-null");
    emit("me-path-null", 0, (uint32_t)sceKernelLoadModule(no_path, 0, NULL));
}

/* The probe's own module, which is started: neither call may do anything to it. Its module_stop
   is not at risk, because StopModule is never called on it. */
static void own_module(void)
{
    uint32_t status;
    const SceUID own = (SceUID)by_address((uint32_t)(uintptr_t)&own_module);
    if (own < 0) {
        skip("me-start-own", 1, (uint32_t)own);
        skip("me-unload-own", 0, (uint32_t)own);
        return;
    }
    fresh();
    hle_step("me-start-own");
    const uint32_t rc = start(own, &status, NULL);
    put(status);
    emit("me-start-own", 1, rc);
    hle_step("me-unload-own");
    emit("me-unload-own", 0, (uint32_t)sceKernelUnloadModule(own));
}

/* Stop and unload while the module's own thread sleeps. Nothing wakes that thread; it is ended here. */
static void live_thread(void)
{
    uint32_t status;
    fresh();
    s_block.thread = MC_THREAD_SLEEPS;
    const SceUID uid = load("me-live-thread-load");
    if (uid < 0) {
        skip("me-live-thread", 14, (uint32_t)uid);
        return;
    }
    hle_step("me-live-thread-start");
    put(start(uid, &status, NULL));
    sceKernelDelayThread(20000);
    const SceUID tid = (SceUID)s_words[MC_W_THREAD];
    put((uint32_t)tid);
    put(s_words[MC_W_THREAD_MARK]);
    put(s_words[MC_W_THREAD_MODID]);
    hle_step("me-live-thread-stop");
    put(stop(uid, &status));
    put(status);
    SceKernelThreadInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    put((uint32_t)sceKernelReferThreadStatus(tid, &info));
    put((uint32_t)info.status);
    hle_step("me-live-thread-unload");
    const uint32_t rc = (uint32_t)sceKernelUnloadModule(uid);
    put(by_address(s_words[MC_W_ANCHOR]));
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    put((uint32_t)sceKernelReferThreadStatus(tid, &info));
    put((uint32_t)info.status);
    hle_step("me-live-thread-end");
    put(tid >= 0 ? (uint32_t)sceKernelTerminateDeleteThread(tid) : MC_SENTINEL);
    if ((int)rc < 0) {
        put((uint32_t)sceKernelUnloadModule(uid));
        put(by_address(s_words[MC_W_ANCHOR]));
    }
    emit("me-live-thread", 14, rc);
}

/* sceKernelStopUnloadSelfModuleWithStatus on the helper's own thread, while this thread waits for
   that thread's end. result: what the call returned to its caller; the sentinel when it did not. */
static void stops_itself(const char *case_id, uint32_t exit_status, int with_args, uint32_t stop_result)
{
    static uint32_t self_args[2] = {0x5E1F0077u, 0x5E1F0078u};
    static int self_status;
    uint32_t status;
    fresh();
    self_status = (int)MC_SENTINEL;
    s_words[MC_W_SET_STOP_RESULT] = stop_result;
    s_block.thread = MC_THREAD_STOPS_ITSELF;
    s_block.self_exit = exit_status;
    s_block.self_args = with_args ? sizeof(self_args) : 0u;
    s_block.self_argp = with_args ? self_args : NULL;
    s_block.self_status = &self_status;
    const SceUID uid = load(case_id);
    if (uid < 0) {
        skip(case_id, 23, (uint32_t)uid);
        return;
    }
    hle_step("me-self-start");
    put((uint32_t)uid);
    put(start(uid, &status, NULL));
    put(s_words[MC_W_THREAD]);
    hle_step("me-self-call");   /* the helper's thread makes the call 50 ms after its start */
    SceUInt timeout = 1000000;
    const uint32_t before = now_us();
    put((int)s_words[MC_W_THREAD] >= 0
            ? (uint32_t)sceKernelWaitThreadEnd((SceUID)s_words[MC_W_THREAD], &timeout) : MC_SENTINEL);
    put(now_us() - before);
    sceKernelDelayThread(100000);
    hle_step("me-self-after");
    put((uint32_t)self_status);
    put(s_words[MC_W_SELF_AFTER]);
    put((uint32_t)(uintptr_t)self_args);
    put_words(MC_W_STOP, MC_W_ANCHOR - MC_W_STOP);
    const uint32_t left = by_address(s_words[MC_W_ANCHOR]);
    put(left);
    put(query(uid));
    if ((int)left >= 0) {   /* still there: stop it the usual way */
        hle_step("me-self-end");
        put_end(uid);
    }
    emit(case_id, 23, s_words[MC_W_SELF_RETURN]);
}

static int hle_run(void)
{
    busy("me-busy-start", 0);
    busy("me-busy-stop", 1);
    cut_file("me-load-cut-52", 52);
    cut_file("me-load-cut-512", 512);
    bad_pointers();
    own_module();
    live_thread();
    stops_itself("me-self-stop", 0x11u, 0, 0u);
    stops_itself("me-self-stop-args", 0xFFFFFFEFu, 1, 0x44u);
    stops_itself("me-self-stop-refused", 0x11u, 0, 1u);
    return 1;
}

#endif /* HLE_CASE_MODULE_CALLS_EDGE */

#endif /* HLE_CASE_MODULE_CALLS, HLE_CASE_MODULE_CALLS_EDGE */

/* ------------------------------------------------------------------------- */

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    s_hle_main_thread = sceKernelGetThreadId();
    hle_begin();
    const int ok = hle_run();
    hle_finish(ok);
    hle_park_until_stop();
    return 0;
}
