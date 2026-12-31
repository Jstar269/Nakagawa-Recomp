// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors
//
// Kernel semantics cells for the PSP-3000 oracle, one PRX and one launch:
//   CASE=kernel-semantics (PSP-KERNEL-SEM-001): #1287 VBLANK sub-interrupt delivery order,
//     #1390 controller sampling cells, #1383 volatile-lock types and allocations, #1380
//     exclusive create and 64-bit seeks in a probe-owned Memory Stick directory, and #1382
//     WLAN switch and power state. The console's MAC address and OpenPSID are never read.
//   CASE=io-seek-eof (PSP-IO-EOF-001): #1380 opens of a missing Memory Stick file without
//     PSP_O_CREAT, negative seeks, a write after a seek past the end (the size, the gap's
//     bytes and the tail) and a read past the end, in its own probe-owned directory.
//   CASE=io-umd-eof (PSP-IO-EOF-002): #1380 seeks past the end of UMD files (disc0:) and of
//     the raw UMD device (umd0:), reads there and across the end, negative seeks and seeks
//     past 32 bits. Read-only opens only; nothing is written to the Memory Stick or the disc,
//     and the UMD is never activated or changed (the build pins sceUmdUser to the two state
//     reads). Only counts, positions and return codes are recorded, never disc bytes.
//   CASE=safe-scalar (PSP-SAFE-SCALAR-001): #2640 cells the recompiled-game runtime stops at
//     by name or answers from an emulator: sceRtcCheckValid, sceRtcGetDayOfWeek,
//     sceRtcGetTime_t and sceRtcTickAddYears on out-of-range dates,
//     sceKernelGetThreadmanIdList for the thread event handler and alarm classes, and where
//     sceKernelCreateTlspl places a pool with and without attribute 0x4000. No device, dialog,
//     GE or radio call and no file but the host0 log; no handler is installed; an address is
//     recorded only as a difference from a block the probe allocated.
//   CASE=partition-place (PSP-KERNEL-PARTITION-001): #3908 where sceKernelAllocPartitionMemory
//     places user-partition blocks of each type (Low, High, LowAligned, HighAligned), the
//     256-byte slot rounding of High blocks, what the aligned types do with their alignment,
//     and the refused alignments. Every block is the probe's and is freed.
//   CASE=partition-frag (PSP-KERNEL-PARTITION-002): the follow-up to #3908: which free range
//     sceKernelAllocPartitionMemory takes in the user partition when free memory is fragmented,
//     for Low, High, LowAligned and HighAligned, and where the block lies in it. Every block is
//     the probe's and is freed.
//   CASE=partition-high-frag (PSP-KERNEL-PARTITION-003): the High and HighAligned rows
//     partition-frag could not make: it reads the user partition's free layout first and sizes
//     every block from it, so a higher and a smaller lower free range both hold each request.
//     Every block is the probe's and is freed.
//   CASE=hle-thread-time-calls (PSP-HLE-THREAD-TIME-001, 240), hle-module-calls
//     (PSP-HLE-MODULE-CALLS-001, 241) and hle-module-calls-edge (PSP-HLE-MODULE-CALLS-002, 243):
//     #6094's calls a tennis game makes and no PSP had answered for: thread priority, the wait for a
//     thread's end with callbacks, the exit callback, the data cache, the libc clocks, and the module
//     manager on a module of our own (case 242, probe_hle_nostart_helper.c). The cases 244 and 245
//     (hle-thread-time-calls-sdk6, hle-module-calls-sdk6) are 240 and 241 after declaring SDK 6.06.
//   CASE=hle-module-self-live (PSP-HLE-MODULE-SELF-001, 292): #5656, the helper module ends itself while
//     a second thread of its own is alive, and what sceKernelSelfStopUnloadModule does with its arguments.
//   CASE=hle-unload-armed (PSP-HLE-UNLOAD-ARMED-001, 246): #5333, the helper module is unloaded while an alarm, a
//     timer or a VBLANK handler that it set is still to come, with the handler in the probe's code or in its own.
//   CASE=hle-rtc-callback (PSP-HLE-RTC-CALLBACK-001, 247): #5334, sceRtcRegisterCallback and
//     sceRtcUnregisterCallback: twice, for four callbacks, for another thread's, and with a notification waiting.
//
// These cells live apart from probe_hle_issues.c because they do what that file may not:
// they write and remove a Memory Stick file and directory, allocate partition memory, and
// change and restore the controller sampling mode and cycle.
//
// Record stream and log: the same writer, host0 round trip and module lifecycle as
// probe_hle_issues.c, from the shared probe_hle_harness.h (tools/test_psp_oracle.py pins
// the include). NAKAGAWA_PSP_META, a NAKAGAWA_PSP_STEP before each cell, one NAKAGAWA_PSP_TEST
// per measurement, a `kernel-semantics-done` terminal record whose out0 counts the
// measurements, the host0 round trip and a final NAKAGAWA_PSP_COMPLETE line.

#include <pspkernel.h>
#include <pspthreadman.h>
#include <pspiofilemgr.h>
#include <pspiofilemgr_fcntl.h>
#include <pspintrman.h>
#include <pspctrl.h>
#include <pspsuspend.h>
#include <pspsysmem.h>
#include <pspwlan.h>
#if PSP_ORACLE_CASE == 137
#include <pspumd.h>
#endif
#if PSP_ORACLE_CASE == 141 || PSP_ORACLE_CASE == 313
#include <psprtc.h>
#endif
#if PSP_ORACLE_CASE == 240 || PSP_ORACLE_CASE == 244
#include <psprtc.h>
#include <psputils.h>
#endif
#include <stdint.h>
#include <stdio.h>
#include <string.h>

PSP_MODULE_INFO("PSP_HLE_MEASURE", 0, 1, 0);
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER);
PSP_HEAP_SIZE_KB(64);

#ifndef PROBE_BUILD_COMMIT
#error PROBE_BUILD_COMMIT is required
#endif

#define KS_CASE_KERNEL_SEM 127
#define KS_CASE_IO_EOF 136
#define KS_CASE_IO_UMD_EOF 137
#define KS_CASE_SAFE_SCALAR 141
#define KS_CASE_RTC_ZERO 313
#define KS_CASE_PARTITION_PLACE 200
#define KS_CASE_PARTITION_FRAG 202
#define KS_CASE_PARTITION_HIGH_FRAG 203
#define KS_CASE_THREAD_TIME 240
#define KS_CASE_MODULE_CALLS 241   /* its helper module is case 242 */
#define KS_CASE_MODULE_CALLS_EDGE 243
/* 240 and 241 again, by a program that declares SDK 6.06 first: several answers depend on it. */
#define KS_CASE_THREAD_TIME_SDK6 244
#define KS_CASE_MODULE_CALLS_SDK6 245
#define KS_CASE_MODULE_SELF_LIVE 292
#define KS_CASE_UNLOAD_ARMED 246
#define KS_CASE_RTC_CALLBACK 247
#define KS_THREAD_TIME (PSP_ORACLE_CASE == KS_CASE_THREAD_TIME || PSP_ORACLE_CASE == KS_CASE_THREAD_TIME_SDK6)
#define KS_MODULE_CALLS (PSP_ORACLE_CASE == KS_CASE_MODULE_CALLS || PSP_ORACLE_CASE == KS_CASE_MODULE_CALLS_SDK6)
#define KS_SDK6 (PSP_ORACLE_CASE == KS_CASE_THREAD_TIME_SDK6 || PSP_ORACLE_CASE == KS_CASE_MODULE_CALLS_SDK6)
/* The cases that load the helper module of case 242. */
#define KS_MODULE_HELPER (KS_MODULE_CALLS || PSP_ORACLE_CASE == KS_CASE_MODULE_CALLS_EDGE || \
                          PSP_ORACLE_CASE == KS_CASE_MODULE_SELF_LIVE || PSP_ORACLE_CASE == KS_CASE_UNLOAD_ARMED)
/* The cases that collect a record's words one by one. */
#define KS_WORD_BY_WORD (KS_THREAD_TIME || KS_MODULE_HELPER || PSP_ORACLE_CASE == KS_CASE_RTC_CALLBACK)
#if PSP_ORACLE_CASE == KS_CASE_KERNEL_SEM
#define HLE_CAMPAIGN_ID "kernel-semantics"
#define HLE_TEST_ID "PSP-KERNEL-SEM-001"
#define HLE_LOG "host0:/kernel_semantics_log.txt"
#elif PSP_ORACLE_CASE == KS_CASE_IO_EOF
#define HLE_CAMPAIGN_ID "io-seek-eof"
#define HLE_TEST_ID "PSP-IO-EOF-001"
#define HLE_LOG "host0:/io_seek_eof_log.txt"
#elif PSP_ORACLE_CASE == KS_CASE_IO_UMD_EOF
#define HLE_CAMPAIGN_ID "io-umd-eof"
#define HLE_TEST_ID "PSP-IO-EOF-002"
#define HLE_LOG "host0:/io_umd_eof_log.txt"
#elif PSP_ORACLE_CASE == KS_CASE_SAFE_SCALAR
#define HLE_CAMPAIGN_ID "safe-scalar"
#define HLE_TEST_ID "PSP-SAFE-SCALAR-001"
#define HLE_LOG "host0:/safe_scalar_log.txt"
#elif PSP_ORACLE_CASE == KS_CASE_RTC_ZERO
#define HLE_CAMPAIGN_ID "rtc-zero"
#define HLE_TEST_ID "PSP-RTC-ZERO-001"
#define HLE_LOG "host0:/rtc_zero_log.txt"
#elif PSP_ORACLE_CASE == KS_CASE_PARTITION_PLACE
#define HLE_CAMPAIGN_ID "partition-place"
#define HLE_TEST_ID "PSP-KERNEL-PARTITION-001"
#define HLE_LOG "host0:/partition_place_log.txt"
#elif PSP_ORACLE_CASE == KS_CASE_PARTITION_FRAG
#define HLE_CAMPAIGN_ID "partition-frag"
#define HLE_TEST_ID "PSP-KERNEL-PARTITION-002"
#define HLE_LOG "host0:/partition_frag_log.txt"
#elif PSP_ORACLE_CASE == KS_CASE_PARTITION_HIGH_FRAG
#define HLE_CAMPAIGN_ID "partition-high-frag"
#define HLE_TEST_ID "PSP-KERNEL-PARTITION-003"
#define HLE_LOG "host0:/partition_high_frag_log.txt"
#elif PSP_ORACLE_CASE == KS_CASE_THREAD_TIME
#define HLE_CAMPAIGN_ID "hle-thread-time-calls"
#define HLE_TEST_ID "PSP-HLE-THREAD-TIME-001"
#define HLE_LOG "host0:/hle_thread_time_calls_log.txt"
#elif PSP_ORACLE_CASE == KS_CASE_MODULE_CALLS
#define HLE_CAMPAIGN_ID "hle-module-calls"
#define HLE_TEST_ID "PSP-HLE-MODULE-CALLS-001"
#define HLE_LOG "host0:/hle_module_calls_log.txt"
#elif PSP_ORACLE_CASE == KS_CASE_MODULE_CALLS_EDGE
#define HLE_CAMPAIGN_ID "hle-module-calls-edge"
#define HLE_TEST_ID "PSP-HLE-MODULE-CALLS-002"
#define HLE_LOG "host0:/hle_module_calls_edge_log.txt"
#elif PSP_ORACLE_CASE == KS_CASE_THREAD_TIME_SDK6
#define HLE_CAMPAIGN_ID "hle-thread-time-calls-sdk6"
#define HLE_TEST_ID "PSP-HLE-THREAD-TIME-002"
#define HLE_LOG "host0:/hle_thread_time_calls_sdk6_log.txt"
#elif PSP_ORACLE_CASE == KS_CASE_MODULE_CALLS_SDK6
#define HLE_CAMPAIGN_ID "hle-module-calls-sdk6"
#define HLE_TEST_ID "PSP-HLE-MODULE-CALLS-003"
#define HLE_LOG "host0:/hle_module_calls_sdk6_log.txt"
#elif PSP_ORACLE_CASE == KS_CASE_MODULE_SELF_LIVE
#define HLE_CAMPAIGN_ID "hle-module-self-live"
#define HLE_TEST_ID "PSP-HLE-MODULE-SELF-001"
#define HLE_LOG "host0:/hle_module_self_live_log.txt"
#elif PSP_ORACLE_CASE == KS_CASE_UNLOAD_ARMED
#define HLE_CAMPAIGN_ID "hle-unload-armed"
#define HLE_TEST_ID "PSP-HLE-UNLOAD-ARMED-001"
#define HLE_LOG "host0:/hle_unload_armed_log.txt"
#elif PSP_ORACLE_CASE == KS_CASE_RTC_CALLBACK
#define HLE_CAMPAIGN_ID "hle-rtc-callback"
#define HLE_TEST_ID "PSP-HLE-RTC-CALLBACK-001"
#define HLE_LOG "host0:/hle_rtc_callback_log.txt"
#else
#error probe_kernel_semantics.c has no case for this PSP_ORACLE_CASE
#endif
#define HLE_DONE_ID HLE_CAMPAIGN_ID "-done"
#if KS_MODULE_HELPER
#define NK_PROBE_MODULE_CALLS
#endif

#define HLE_SENTINEL 0xA5A5A5A5u
/* The same value as text, for the assembly wrappers (IC_V0_WRAPPER). */
#define HLE_SENTINEL_HEX "0xA5A5A5A5"

#include "probe_hle_harness.h"   /* writer, round trip and module lifecycle */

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
/* Kernel semantics cells for v0.0.2 (PSP-KERNEL-SEM-001), one launch, user mode:
   (a) #1287: four VBLANK sub-interrupt handlers registered at once, in the order 3, 0, 2, 1:
       the order every VBLANK calls them in and the (no, arg) each receives;
   (b) #1390: a blocking controller read with no unread sample; a short read after several
       samples accumulated, and what the next read finds; peek counts; the analog bytes in
       digital and in analog sampling mode; the sample spacing at cycle 5555 and the wait of a
       blocking read there;
   (c) #1383: TryLock and Lock of the volatile memory with types other than 0 while it is free,
       and partition-5 and fixed-address allocations while it is free and while it is held;
   (d) #1380: sceIoOpen with PSP_O_CREAT | PSP_O_EXCL in a probe-owned Memory Stick directory,
       ms0:/NKKSEM00 (created and removed by the probe; every io row is SKIP when it already
       exists): under the missing directory, for a new file, for the existing file; then
       64-bit seeks past 4 GiB on that 16-byte file, with no write past its end;
   (e) #1382: the WLAN switch and power state. The MAC address and the OpenPSID are
       console-bound values and are never read (no sceWlanGetEtherAddr or sceOpenPSID import;
       the build-time gate pins sceWlanDrv to the two state calls).
   Every row is emitted on every run with a fixed word count; a word that does not apply is
   HLE_SENTINEL. Each cell restores what it changed: the sampling mode and cycle, the
   sub-interrupt handlers (disabled and released), the volatile lock (unlocked), every block
   (freed) and the Memory Stick directory (removed). */


#if PSP_ORACLE_CASE == KS_CASE_KERNEL_SEM
/* ---- (a) VBLANK sub-interrupt delivery order --------------------------------------------- */
#define KS_VBL_LOG 48u
#define KS_VBL_SUBS 4u
static const int k_ks_vbl_order[KS_VBL_SUBS] = { 3, 0, 2, 1 };
static volatile uint32_t s_ks_vbl_count;
static volatile uint32_t s_ks_vbl_word[KS_VBL_LOG];
static volatile uint32_t s_ks_vbl_time[KS_VBL_LOG];

static int ks_vbl_handler(int sub, void *arg)
{
    const uint32_t n = s_ks_vbl_count;
    if (n < KS_VBL_LOG) {
        s_ks_vbl_word[n] = ((uint32_t)sub << 16) | ((uint32_t)(uintptr_t)arg & 0xffffu);
        s_ks_vbl_time[n] = sceKernelGetSystemTimeLow();
    }
    s_ks_vbl_count = n + 1u;
    return -1;
}

/* Rows subintr-register (8 words: the four Register codes, then the four Enable codes, in
   registration order), subintr-order (result = calls; 24 words: the first 24 calls as
   sub << 16 | arg), subintr-times (24 words: those calls' times minus the first call's) and
   subintr-release (8 words: the four Disable codes, then the four Release codes). */
static void ks_subintr_order(void)
{
    uint32_t w[24];
    s_ks_vbl_count = 0u;
    for (unsigned i = 0; i < KS_VBL_LOG; i++) {
        s_ks_vbl_word[i] = HLE_SENTINEL;
        s_ks_vbl_time[i] = 0u;
    }
    hle_step("subintr-register");
    for (unsigned i = 0; i < KS_VBL_SUBS; i++) {
        const int no = k_ks_vbl_order[i];
        w[i] = (uint32_t)sceKernelRegisterSubIntrHandler(PSP_VBLANK_INT, no, (void *)ks_vbl_handler,
                                                         (void *)(uintptr_t)(0xa000u + (unsigned)no));
    }
    for (unsigned i = 0; i < KS_VBL_SUBS; i++) {
        w[4u + i] = (uint32_t)sceKernelEnableSubIntr(PSP_VBLANK_INT, k_ks_vbl_order[i]);
    }
    hle_record("subintr-register", "PASS", 0u, w, 8u);
    sceKernelDelayThread(70000);   /* about four VBLANKs */
    for (unsigned i = 0; i < KS_VBL_SUBS; i++) {
        w[i] = (uint32_t)sceKernelDisableSubIntr(PSP_VBLANK_INT, k_ks_vbl_order[i]);
    }
    for (unsigned i = 0; i < KS_VBL_SUBS; i++) {
        w[4u + i] = (uint32_t)sceKernelReleaseSubIntrHandler(PSP_VBLANK_INT, k_ks_vbl_order[i]);
    }
    const uint32_t calls = s_ks_vbl_count;
    uint32_t order[24], times[24];
    for (unsigned i = 0; i < 24u; i++) {
        const int have = i < calls && i < KS_VBL_LOG;
        order[i] = have ? s_ks_vbl_word[i] : HLE_SENTINEL;
        times[i] = have ? s_ks_vbl_time[i] - s_ks_vbl_time[0] : HLE_SENTINEL;
    }
    hle_record("subintr-order", "PASS", calls, order, 24u);
    hle_record("subintr-times", "PASS", calls, times, 24u);
    hle_record("subintr-release", "PASS", 0u, w, 8u);
}

/* ---- (b) controller sampling -------------------------------------------------------------- */
static SceCtrlData s_ks_pad[64];
static SceCtrlData s_ks_pad2[64];

static uint32_t ks_analog_word(const SceCtrlData *d)
{
    return (uint32_t)d->Lx | ((uint32_t)d->Ly << 8) | ((uint32_t)d->Rsrv[0] << 16) |
           ((uint32_t)d->Rsrv[1] << 24);
}

/* Row ctrl-empty-read (6 words): three times, a drain read of 64, then a read of 1: its
   result and the time it waited. */
static void ks_ctrl_empty_read(void)
{
    uint32_t w[6];
    hle_step("ctrl-empty-read");
    for (unsigned i = 0; i < 3u; i++) {
        (void)sceCtrlReadBufferPositive(s_ks_pad, 64);
        const uint32_t t0 = sceKernelGetSystemTimeLow();
        w[2u * i] = (uint32_t)sceCtrlReadBufferPositive(s_ks_pad, 1);
        w[2u * i + 1u] = sceKernelGetSystemTimeLow() - t0;
    }
    hle_record("ctrl-empty-read", "PASS", 0u, w, 6u);
}

/* Rows ctrl-short-read-peek (8 words: the time stamps of the newest eight samples a peek of 64
   reports, oldest first, minus the drain time), ctrl-short-read (3 words: the result of a read
   of 2 after a 100 ms pause, then its two time stamps minus the drain time) and
   ctrl-short-read-next (3 words: the next read of 64's result, how long it waited, and its
   first time stamp minus the drain time). */
static void ks_ctrl_short_read(void)
{
    uint32_t w[8];
    hle_step("ctrl-short-read");
    (void)sceCtrlReadBufferPositive(s_ks_pad, 64);
    const uint32_t t0 = sceKernelGetSystemTimeLow();
    sceKernelDelayThread(100000);
    const int peeked = sceCtrlPeekBufferPositive(s_ks_pad, 64);
    for (unsigned i = 0; i < 8u; i++) {
        w[i] = peeked == 64 ? s_ks_pad[56u + i].TimeStamp - t0 : HLE_SENTINEL;
    }
    hle_record("ctrl-short-read-peek", "PASS", (uint32_t)peeked, w, 8u);
    const int got = sceCtrlReadBufferPositive(s_ks_pad2, 2);
    w[0] = (uint32_t)got;
    w[1] = got >= 1 ? s_ks_pad2[0].TimeStamp - t0 : HLE_SENTINEL;
    w[2] = got >= 2 ? s_ks_pad2[1].TimeStamp - t0 : HLE_SENTINEL;
    hle_record("ctrl-short-read", "PASS", (uint32_t)got, w, 3u);
    const uint32_t t1 = sceKernelGetSystemTimeLow();
    const int next = sceCtrlReadBufferPositive(s_ks_pad2, 64);
    w[0] = (uint32_t)next;
    w[1] = sceKernelGetSystemTimeLow() - t1;
    w[2] = next >= 1 ? s_ks_pad2[0].TimeStamp - t0 : HLE_SENTINEL;
    hle_record("ctrl-short-read-next", "PASS", (uint32_t)next, w, 3u);
}

/* Row ctrl-peek-count (3 words): peeks of 64, 3 and 1 right after a read. */
static void ks_ctrl_peek_count(void)
{
    uint32_t w[3];
    hle_step("ctrl-peek-count");
    (void)sceCtrlReadBufferPositive(s_ks_pad, 64);
    w[0] = (uint32_t)sceCtrlPeekBufferPositive(s_ks_pad, 64);
    w[1] = (uint32_t)sceCtrlPeekBufferPositive(s_ks_pad, 3);
    w[2] = (uint32_t)sceCtrlPeekBufferPositive(s_ks_pad, 1);
    hle_record("ctrl-peek-count", "PASS", 0u, w, 3u);
}

/* Rows ctrl-mode-digital, ctrl-mode-analog and ctrl-mode-digital-again (9 words: the
   SetSamplingMode result, then the newest eight samples' Lx | Ly << 8 | Rsrv0 << 16 |
   Rsrv1 << 24, 50 ms after the change): digital, analog, then digital again, which tells a
   centred stick from the last analog position kept. The stick is not touched. The mode is
   restored afterwards. */
static void ks_ctrl_modes(void)
{
    uint32_t w[9];
    int mode = -1;
    hle_step("ctrl-mode");
    (void)sceCtrlGetSamplingMode(&mode);
    static const char *const rows[3] = { "ctrl-mode-digital", "ctrl-mode-analog",
                                         "ctrl-mode-digital-again" };
    for (int pass = 0; pass < 3; pass++) {
        w[0] = (uint32_t)sceCtrlSetSamplingMode(pass == 1 ? 1 : 0);
        sceKernelDelayThread(50000);
        const int peeked = sceCtrlPeekBufferPositive(s_ks_pad, 8);
        for (unsigned i = 0; i < 8u; i++) {
            w[1u + i] = peeked == 8 ? ks_analog_word(&s_ks_pad[i]) : HLE_SENTINEL;
        }
        hle_record(rows[pass], "PASS", (uint32_t)mode, w, 9u);
    }
    if (mode == 0 || mode == 1) {
        (void)sceCtrlSetSamplingMode(mode);
    }
}

/* Rows ctrl-cycle-5555 (13 words: the SetSamplingCycle result, then the spacing between the
   first thirteen consecutive samples a read of 64 returns 50 ms after a drain; result = that
   read's result) and ctrl-cycle-wait (3 words: three blocking reads of 1 after a drain at cycle
   5555, the time each waited). The cycle is restored afterwards. */
static void ks_ctrl_cycle(void)
{
    uint32_t w[13];
    int cycle = -1;
    hle_step("ctrl-cycle");
    (void)sceCtrlGetSamplingCycle(&cycle);
    w[0] = (uint32_t)sceCtrlSetSamplingCycle(5555);
    sceKernelDelayThread(20000);
    (void)sceCtrlReadBufferPositive(s_ks_pad, 64);
    sceKernelDelayThread(50000);
    const int got = sceCtrlReadBufferPositive(s_ks_pad, 64);
    for (unsigned i = 0; i < 12u; i++) {
        w[1u + i] = (int)(i + 1u) < got ? s_ks_pad[i + 1u].TimeStamp - s_ks_pad[i].TimeStamp
                                        : HLE_SENTINEL;
    }
    hle_record("ctrl-cycle-5555", "PASS", (uint32_t)got, w, 13u);
    uint32_t waits[3];
    for (unsigned i = 0; i < 3u; i++) {
        (void)sceCtrlReadBufferPositive(s_ks_pad, 64);
        const uint32_t t0 = sceKernelGetSystemTimeLow();
        (void)sceCtrlReadBufferPositive(s_ks_pad, 1);
        waits[i] = sceKernelGetSystemTimeLow() - t0;
    }
    hle_record("ctrl-cycle-wait", "PASS", 0u, waits, 3u);
    if (cycle >= 0) {
        (void)sceCtrlSetSamplingCycle(cycle);
    }
}

/* ---- (c) volatile memory lock ------------------------------------------------------------- */
#define KS_VMEM_BASE 0x08400000u

/* Rows vmem-trylock-type-<1|2|m1> and vmem-lock-type-1 (4 words: the call's result, the address
   and size outputs (HLE_SENTINEL when unwritten), and the Unlock result when the call locked,
   else HLE_SENTINEL). The lock is free before each. */
static void ks_vmem_type(const char *row, int lock, int type)
{
    uint32_t w[4];
    void *addr = (void *)(uintptr_t)HLE_SENTINEL;
    int size = (int)HLE_SENTINEL;
    hle_step(row);
    const int rc = lock ? sceKernelVolatileMemLock(type, &addr, &size)
                        : sceKernelVolatileMemTryLock(type, &addr, &size);
    w[0] = (uint32_t)rc;
    w[1] = (uint32_t)(uintptr_t)addr;
    w[2] = (uint32_t)size;
    w[3] = rc == 0 ? (uint32_t)sceKernelVolatileMemUnlock(0) : HLE_SENTINEL;
    hle_record(row, "PASS", (uint32_t)rc, w, 4u);
}

/* One allocation cell: words result (uid or code), block head address and free result. */
static void ks_alloc_cell(uint32_t *w, int partition, int type, SceSize size, void *addr)
{
    const SceUID uid = sceKernelAllocPartitionMemory(partition, "nkksem", type, size, addr);
    w[0] = (uint32_t)uid;
    w[1] = uid > 0 ? (uint32_t)(uintptr_t)sceKernelGetBlockHeadAddr(uid) : HLE_SENTINEL;
    w[2] = uid > 0 ? (uint32_t)sceKernelFreePartitionMemory(uid) : HLE_SENTINEL;
}

/* Rows vmem-alloc-free and vmem-alloc-held (6 words: a 4 KiB Low block of partition 5, then a
   4 KiB Addr block of partition 2 at 0x08400000, each as result, head address, free result),
   while the lock is free and while this thread holds it; vmem-alloc-held's result is the
   TryLock result and vmem-unlock records the Unlock. */
static void ks_vmem_alloc(void)
{
    uint32_t w[6];
    hle_step("vmem-alloc-free");
    ks_alloc_cell(&w[0], 5, PSP_SMEM_Low, 0x1000, NULL);
    ks_alloc_cell(&w[3], 2, PSP_SMEM_Addr, 0x1000, (void *)(uintptr_t)KS_VMEM_BASE);
    hle_record("vmem-alloc-free", "PASS", 0u, w, 6u);
    hle_step("vmem-alloc-held");
    void *addr = NULL;
    int size = 0;
    const int locked = sceKernelVolatileMemTryLock(0, &addr, &size);
    if (locked == 0) {
        ks_alloc_cell(&w[0], 5, PSP_SMEM_Low, 0x1000, NULL);
        ks_alloc_cell(&w[3], 2, PSP_SMEM_Addr, 0x1000, (void *)(uintptr_t)KS_VMEM_BASE);
    } else {
        for (unsigned i = 0; i < 6u; i++) w[i] = HLE_SENTINEL;
    }
    hle_record("vmem-alloc-held", "PASS", (uint32_t)locked, w, 6u);
    uint32_t u = locked == 0 ? (uint32_t)sceKernelVolatileMemUnlock(0) : HLE_SENTINEL;
    hle_record("vmem-unlock", "PASS", u, &u, 1u);
}

/* ---- (d) Memory Stick exclusive create and 64-bit seeks ------------------------------------ */
#define KS_DIR "ms0:/NKKSEM00"
#define KS_FILE KS_DIR "/f.bin"
#define KS_IO_ROWS 7u
static const char *const k_ks_io_rows[KS_IO_ROWS] = {
    "io-missing-parent", "io-mkdir", "io-excl-new", "io-excl-existing", "io-seek64",
    "io-seek64-rdwr", "io-cleanup",
};
static const uint32_t k_ks_io_words[KS_IO_ROWS] = { 4u, 1u, 3u, 5u, 16u, 4u, 3u };

static uint32_t ks_close_if_open(SceUID fd)
{
    return fd >= 0 ? (uint32_t)sceIoClose(fd) : HLE_SENTINEL;
}

static void ks_io(void)
{
    uint32_t w[16];
    hle_step("io-precheck");
    const SceUID pre = sceIoDopen(KS_DIR);
    if (pre >= 0) {
        /* The directory exists: it is not the probe's, so nothing below may touch it. */
        (void)sceIoDclose(pre);
        for (unsigned r = 0; r < KS_IO_ROWS; r++) {
            for (unsigned i = 0; i < k_ks_io_words[r]; i++) w[i] = HLE_SENTINEL;
            hle_record(k_ks_io_rows[r], "SKIP", (uint32_t)pre, w, k_ks_io_words[r]);
        }
        return;
    }

    /* io-missing-parent: O_CREAT|O_EXCL and O_CREAT alone under the missing directory, each
       as result and close result. */
    hle_step("io-missing-parent");
    SceUID fd = sceIoOpen(KS_FILE, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_EXCL, 0777);
    w[0] = (uint32_t)fd;
    w[1] = ks_close_if_open(fd);
    fd = sceIoOpen(KS_FILE, PSP_O_RDWR | PSP_O_CREAT, 0777);
    w[2] = (uint32_t)fd;
    w[3] = ks_close_if_open(fd);
    if ((int)w[0] >= 0 || (int)w[2] >= 0) {
        (void)sceIoRemove(KS_FILE);
    }
    hle_record("io-missing-parent", "PASS", 0u, w, 4u);

    hle_step("io-mkdir");
    const int made = sceIoMkdir(KS_DIR, 0777);
    w[0] = (uint32_t)made;
    hle_record("io-mkdir", "PASS", (uint32_t)made, w, 1u);
    if (made < 0) {
        for (unsigned r = 2; r < KS_IO_ROWS; r++) {
            for (unsigned i = 0; i < k_ks_io_words[r]; i++) w[i] = HLE_SENTINEL;
            hle_record(k_ks_io_rows[r], "SKIP", (uint32_t)made, w, k_ks_io_words[r]);
        }
        return;
    }

    /* io-excl-new: O_CREAT|O_EXCL for the new file, the 16-byte write and the close. */
    hle_step("io-excl-new");
    static const char bytes[16] = { 'n', 'a', 'k', 'a', 'g', 'a', 'w', 'a',
                                     '-', 'k', 's', 'e', 'm', '-', '0', '1' };
    fd = sceIoOpen(KS_FILE, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_EXCL, 0777);
    w[0] = (uint32_t)fd;
    w[1] = fd >= 0 ? (uint32_t)sceIoWrite(fd, bytes, sizeof(bytes)) : HLE_SENTINEL;
    w[2] = ks_close_if_open(fd);
    hle_record("io-excl-new", "PASS", (uint32_t)fd, w, 3u);

    /* io-excl-existing: O_CREAT|O_EXCL, O_CREAT|O_EXCL|O_TRUNC and O_EXCL without O_CREAT on
       the existing file (each opened descriptor closed at once), then the file's size words
       from sceIoGetstat (low, high). */
    hle_step("io-excl-existing");
    fd = sceIoOpen(KS_FILE, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_EXCL, 0777);
    w[0] = (uint32_t)fd;
    (void)ks_close_if_open(fd);
    fd = sceIoOpen(KS_FILE, PSP_O_RDWR | PSP_O_CREAT | PSP_O_EXCL | PSP_O_TRUNC, 0777);
    w[1] = (uint32_t)fd;
    (void)ks_close_if_open(fd);
    fd = sceIoOpen(KS_FILE, PSP_O_RDONLY | PSP_O_EXCL, 0777);
    w[2] = (uint32_t)fd;
    (void)ks_close_if_open(fd);
    SceIoStat st;
    memset(&st, 0, sizeof(st));
    const int gs = sceIoGetstat(KS_FILE, &st);
    w[3] = gs >= 0 ? (uint32_t)((uint64_t)st.st_size & 0xffffffffu) : (uint32_t)gs;
    w[4] = gs >= 0 ? (uint32_t)((uint64_t)st.st_size >> 32) : HLE_SENTINEL;
    hle_record("io-excl-existing", "PASS", 0u, w, 5u);

    /* io-seek64 on a read-only descriptor: Lseek SET 0x100000010 (low, high), Lseek CUR 0
       (low, high), Lseek32 CUR 0, a read of 4 there, Lseek END +0x100000000 (low, high),
       Lseek SET 0xFFFFFFFF (low, high), a read of 4 there, Lseek SET 0 (low, high), Lseek32
       SET 0x7FFFFFFF, a read of 4 there, then the close. */
    hle_step("io-seek64");
    fd = sceIoOpen(KS_FILE, PSP_O_RDONLY, 0777);
    if (fd >= 0) {
        uint8_t buf[4];
        SceOff r = sceIoLseek(fd, (SceOff)0x100000010LL, PSP_SEEK_SET);
        w[0] = (uint32_t)((uint64_t)r & 0xffffffffu); w[1] = (uint32_t)((uint64_t)r >> 32);
        r = sceIoLseek(fd, 0, PSP_SEEK_CUR);
        w[2] = (uint32_t)((uint64_t)r & 0xffffffffu); w[3] = (uint32_t)((uint64_t)r >> 32);
        w[4] = (uint32_t)sceIoLseek32(fd, 0, PSP_SEEK_CUR);
        w[5] = (uint32_t)sceIoRead(fd, buf, sizeof(buf));
        r = sceIoLseek(fd, (SceOff)0x100000000LL, PSP_SEEK_END);
        w[6] = (uint32_t)((uint64_t)r & 0xffffffffu); w[7] = (uint32_t)((uint64_t)r >> 32);
        r = sceIoLseek(fd, (SceOff)0xFFFFFFFFLL, PSP_SEEK_SET);
        w[8] = (uint32_t)((uint64_t)r & 0xffffffffu); w[9] = (uint32_t)((uint64_t)r >> 32);
        w[10] = (uint32_t)sceIoRead(fd, buf, sizeof(buf));
        r = sceIoLseek(fd, 0, PSP_SEEK_SET);
        w[11] = (uint32_t)((uint64_t)r & 0xffffffffu); w[12] = (uint32_t)((uint64_t)r >> 32);
        w[13] = (uint32_t)sceIoLseek32(fd, 0x7fffffff, PSP_SEEK_SET);
        w[14] = (uint32_t)sceIoRead(fd, buf, sizeof(buf));
        w[15] = (uint32_t)sceIoClose(fd);
        hle_record("io-seek64", "PASS", (uint32_t)fd, w, 16u);
    } else {
        for (unsigned i = 0; i < 16u; i++) w[i] = HLE_SENTINEL;
        hle_record("io-seek64", "FAIL", (uint32_t)fd, w, 16u);
    }

    /* io-seek64-rdwr on a read-write descriptor (nothing is written): Lseek SET 0x100000010
       (low, high), sceIoGetstat size low afterwards, then the close. */
    hle_step("io-seek64-rdwr");
    fd = sceIoOpen(KS_FILE, PSP_O_RDWR, 0777);
    if (fd >= 0) {
        SceOff r = sceIoLseek(fd, (SceOff)0x100000010LL, PSP_SEEK_SET);
        w[0] = (uint32_t)((uint64_t)r & 0xffffffffu); w[1] = (uint32_t)((uint64_t)r >> 32);
        w[2] = (uint32_t)sceIoClose(fd);
        memset(&st, 0, sizeof(st));
        const int gs2 = sceIoGetstat(KS_FILE, &st);
        w[3] = gs2 >= 0 ? (uint32_t)((uint64_t)st.st_size & 0xffffffffu) : (uint32_t)gs2;
        hle_record("io-seek64-rdwr", "PASS", (uint32_t)fd, w, 4u);
    } else {
        for (unsigned i = 0; i < 4u; i++) w[i] = HLE_SENTINEL;
        hle_record("io-seek64-rdwr", "FAIL", (uint32_t)fd, w, 4u);
    }

    /* io-cleanup: remove the file and the directory, then confirm the directory is gone. */
    hle_step("io-cleanup");
    w[0] = (uint32_t)sceIoRemove(KS_FILE);
    w[1] = (uint32_t)sceIoRmdir(KS_DIR);
    const SceUID post = sceIoDopen(KS_DIR);
    w[2] = (uint32_t)post;
    if (post >= 0) {
        (void)sceIoDclose(post);
    }
    hle_record("io-cleanup", "PASS", 0u, w, 3u);
}

/* ---- (e) WLAN state ------------------------------------------------------------------------ */
/* Row wlan-state (2 words): sceWlanGetSwitchState, sceWlanDevIsPowerOn. */
static void ks_wlan(void)
{
    uint32_t w[2];
    hle_step("wlan-state");
    w[0] = (uint32_t)sceWlanGetSwitchState();
    w[1] = (uint32_t)sceWlanDevIsPowerOn();
    hle_record("wlan-state", "PASS", 0u, w, 2u);
}

#endif /* KS_CASE_KERNEL_SEM */

#if PSP_ORACLE_CASE == KS_CASE_IO_EOF
/* ---- io-seek-eof: #1380 open without O_CREAT, negative seeks, past-end write and read ----- */
/* One launch, user mode, Memory Stick only, inside ms0:/NKKSEM01 (created and removed by the
   probe; every row is SKIP when the directory already exists, so nothing outside the probe's
   own directory is touched). Every row has a fixed word count; a word that does not apply is
   HLE_SENTINEL. A 64-bit seek result is recorded as (low, high). */
#define KE_DIR "ms0:/NKKSEM01"
#define KE_FILE KE_DIR "/e.bin"
#define KE_MISSING KE_DIR "/missing.bin"
#define KE_SIZE 16u
#define KE_PAST 0x20u
#define KE_TAIL 4u
#define KE_READ 0x30u
#define KE_FILL 0xEEu
#define KE_ROWS 9u
static const char *const k_ke_rows[KE_ROWS] = {
    "io-eof-mkdir", "io-eof-missing", "io-eof-create", "io-eof-seek-negative",
    "io-eof-seek-negative-rdonly", "io-eof-write-past", "io-eof-gap", "io-eof-read-past",
    "io-eof-cleanup",
};
static const uint32_t k_ke_words[KE_ROWS] = { 1u, 5u, 3u, 16u, 5u, 8u, 8u, 5u, 3u };

static void ke_skip_from(unsigned first, uint32_t result)
{
    uint32_t w[16];
    for (unsigned r = first; r < KE_ROWS; r++) {
        for (unsigned i = 0; i < k_ke_words[r]; i++) w[i] = HLE_SENTINEL;
        hle_record(k_ke_rows[r], "SKIP", result, w, k_ke_words[r]);
    }
}

static void ke_off(uint32_t *w, SceOff r)
{
    w[0] = (uint32_t)((uint64_t)r & 0xffffffffu);
    w[1] = (uint32_t)((uint64_t)r >> 32);
}

static uint32_t ke_le_word(const uint8_t *b)
{
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) |
           ((uint32_t)b[3] << 24);
}

static void ke_io(void)
{
    uint32_t w[16];
    SceIoStat st;
    hle_step("io-eof-precheck");
    const SceUID pre = sceIoDopen(KE_DIR);
    if (pre >= 0) {
        /* The directory exists: it is not the probe's, so nothing below may touch it. */
        (void)sceIoDclose(pre);
        ke_skip_from(0u, (uint32_t)pre);
        return;
    }

    hle_step("io-eof-mkdir");
    const int made = sceIoMkdir(KE_DIR, 0777);
    w[0] = (uint32_t)made;
    hle_record("io-eof-mkdir", "PASS", (uint32_t)made, w, 1u);
    if (made < 0) {
        ke_skip_from(1u, (uint32_t)made);
        return;
    }

    /* io-eof-missing: a missing file in the probe's directory opened write-only, read-write,
       read-only and write-only with O_TRUNC, each without PSP_O_CREAT, then sceIoGetstat of
       the path (did any open create it). An unexpected descriptor is closed and the file
       removed. */
    hle_step("io-eof-missing");
    static const int missing_flags[4] = {
        PSP_O_WRONLY, PSP_O_RDWR, PSP_O_RDONLY, PSP_O_WRONLY | PSP_O_TRUNC,
    };
    int opened = 0;
    for (unsigned i = 0; i < 4u; i++) {
        const SceUID mfd = sceIoOpen(KE_MISSING, missing_flags[i], 0777);
        w[i] = (uint32_t)mfd;
        if (mfd >= 0) {
            (void)sceIoClose(mfd);
            opened = 1;
        }
    }
    memset(&st, 0, sizeof(st));
    w[4] = (uint32_t)sceIoGetstat(KE_MISSING, &st);
    if (opened || (int)w[4] >= 0) {
        (void)sceIoRemove(KE_MISSING);
    }
    hle_record("io-eof-missing", "PASS", 0u, w, 5u);

    /* io-eof-create: the 16-byte file with O_CREAT|O_EXCL, its write and close. */
    hle_step("io-eof-create");
    static const char bytes[KE_SIZE] = { 'n', 'a', 'k', 'a', 'g', 'a', 'w', 'a',
                                         '-', 'e', 'o', 'f', '-', '0', '0', '1' };
    SceUID fd = sceIoOpen(KE_FILE, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_EXCL, 0777);
    w[0] = (uint32_t)fd;
    w[1] = fd >= 0 ? (uint32_t)sceIoWrite(fd, bytes, sizeof(bytes)) : HLE_SENTINEL;
    w[2] = fd >= 0 ? (uint32_t)sceIoClose(fd) : HLE_SENTINEL;
    hle_record("io-eof-create", "PASS", (uint32_t)fd, w, 3u);
    if (fd < 0 || (int)w[1] != (int)KE_SIZE) {
        ke_skip_from(3u, (uint32_t)fd);
        (void)sceIoRemove(KE_FILE);
        (void)sceIoRmdir(KE_DIR);
        return;
    }

    /* io-eof-seek-negative on a read-write descriptor: Lseek SET 8 (low), Lseek SET -1, CUR 0,
       Lseek CUR -16, CUR 0, Lseek END -32, CUR 0 (each low, high), Lseek32 SET -1, Lseek32
       CUR 0, then the close. Nothing is written. */
    hle_step("io-eof-seek-negative");
    fd = sceIoOpen(KE_FILE, PSP_O_RDWR, 0777);
    if (fd >= 0) {
        w[0] = (uint32_t)sceIoLseek(fd, 8, PSP_SEEK_SET);
        ke_off(&w[1], sceIoLseek(fd, -1, PSP_SEEK_SET));
        ke_off(&w[3], sceIoLseek(fd, 0, PSP_SEEK_CUR));
        ke_off(&w[5], sceIoLseek(fd, -16, PSP_SEEK_CUR));
        ke_off(&w[7], sceIoLseek(fd, 0, PSP_SEEK_CUR));
        ke_off(&w[9], sceIoLseek(fd, -32, PSP_SEEK_END));
        ke_off(&w[11], sceIoLseek(fd, 0, PSP_SEEK_CUR));
        w[13] = (uint32_t)sceIoLseek32(fd, -1, PSP_SEEK_SET);
        w[14] = (uint32_t)sceIoLseek32(fd, 0, PSP_SEEK_CUR);
        w[15] = (uint32_t)sceIoClose(fd);
        hle_record("io-eof-seek-negative", "PASS", (uint32_t)fd, w, 16u);
    } else {
        for (unsigned i = 0; i < 16u; i++) w[i] = HLE_SENTINEL;
        hle_record("io-eof-seek-negative", "FAIL", (uint32_t)fd, w, 16u);
    }

    /* io-eof-seek-negative-rdonly: Lseek SET -1 and CUR 0 (each low, high), then the close. */
    hle_step("io-eof-seek-negative-rdonly");
    fd = sceIoOpen(KE_FILE, PSP_O_RDONLY, 0777);
    if (fd >= 0) {
        ke_off(&w[0], sceIoLseek(fd, -1, PSP_SEEK_SET));
        ke_off(&w[2], sceIoLseek(fd, 0, PSP_SEEK_CUR));
        w[4] = (uint32_t)sceIoClose(fd);
        hle_record("io-eof-seek-negative-rdonly", "PASS", (uint32_t)fd, w, 5u);
    } else {
        for (unsigned i = 0; i < 5u; i++) w[i] = HLE_SENTINEL;
        hle_record("io-eof-seek-negative-rdonly", "FAIL", (uint32_t)fd, w, 5u);
    }

    /* io-eof-write-past: on a read-write descriptor, Lseek SET 0x20 (low, high), the size
       before the write (sceIoGetstat low), a 4-byte write there, Lseek CUR 0 (low), the close,
       then the size after (low, high). */
    hle_step("io-eof-write-past");
    static const char tail[KE_TAIL] = { 'T', 'A', 'I', 'L' };
    fd = sceIoOpen(KE_FILE, PSP_O_RDWR, 0777);
    if (fd >= 0) {
        ke_off(&w[0], sceIoLseek(fd, KE_PAST, PSP_SEEK_SET));
        memset(&st, 0, sizeof(st));
        const int gs = sceIoGetstat(KE_FILE, &st);
        w[2] = gs >= 0 ? (uint32_t)((uint64_t)st.st_size & 0xffffffffu) : (uint32_t)gs;
        w[3] = (uint32_t)sceIoWrite(fd, tail, sizeof(tail));
        w[4] = (uint32_t)sceIoLseek(fd, 0, PSP_SEEK_CUR);
        w[5] = (uint32_t)sceIoClose(fd);
        memset(&st, 0, sizeof(st));
        const int gs2 = sceIoGetstat(KE_FILE, &st);
        w[6] = gs2 >= 0 ? (uint32_t)((uint64_t)st.st_size & 0xffffffffu) : (uint32_t)gs2;
        w[7] = gs2 >= 0 ? (uint32_t)((uint64_t)st.st_size >> 32) : HLE_SENTINEL;
        hle_record("io-eof-write-past", "PASS", (uint32_t)fd, w, 8u);
    } else {
        for (unsigned i = 0; i < 8u; i++) w[i] = HLE_SENTINEL;
        hle_record("io-eof-write-past", "FAIL", (uint32_t)fd, w, 8u);
    }

    /* io-eof-gap: read 0x30 bytes from offset 0 into a buffer filled with 0xEE: the read
       result, the gap bytes 16..31 as four little-endian words, the bytes 32..35 (the tail),
       Lseek CUR 0 (low) and the close. */
    hle_step("io-eof-gap");
    static uint8_t buf[KE_READ];
    memset(buf, KE_FILL, sizeof(buf));
    fd = sceIoOpen(KE_FILE, PSP_O_RDONLY, 0777);
    if (fd >= 0) {
        w[0] = (uint32_t)sceIoRead(fd, buf, sizeof(buf));
        for (unsigned i = 0; i < 4u; i++) w[1 + i] = ke_le_word(&buf[KE_SIZE + 4u * i]);
        w[5] = ke_le_word(&buf[KE_PAST]);
        w[6] = (uint32_t)sceIoLseek(fd, 0, PSP_SEEK_CUR);
        w[7] = (uint32_t)sceIoClose(fd);
        hle_record("io-eof-gap", "PASS", (uint32_t)fd, w, 8u);
    } else {
        for (unsigned i = 0; i < 8u; i++) w[i] = HLE_SENTINEL;
        hle_record("io-eof-gap", "FAIL", (uint32_t)fd, w, 8u);
    }

    /* io-eof-read-past on a read-only descriptor: Lseek SET 0x40 (low, high), a read of 4
       there, Lseek CUR 0 (low), then the close. */
    hle_step("io-eof-read-past");
    fd = sceIoOpen(KE_FILE, PSP_O_RDONLY, 0777);
    if (fd >= 0) {
        uint8_t four[4];
        ke_off(&w[0], sceIoLseek(fd, 0x40, PSP_SEEK_SET));
        w[2] = (uint32_t)sceIoRead(fd, four, sizeof(four));
        w[3] = (uint32_t)sceIoLseek(fd, 0, PSP_SEEK_CUR);
        w[4] = (uint32_t)sceIoClose(fd);
        hle_record("io-eof-read-past", "PASS", (uint32_t)fd, w, 5u);
    } else {
        for (unsigned i = 0; i < 5u; i++) w[i] = HLE_SENTINEL;
        hle_record("io-eof-read-past", "FAIL", (uint32_t)fd, w, 5u);
    }

    /* io-eof-cleanup: remove the file and the directory, then confirm the directory is gone. */
    hle_step("io-eof-cleanup");
    w[0] = (uint32_t)sceIoRemove(KE_FILE);
    w[1] = (uint32_t)sceIoRmdir(KE_DIR);
    const SceUID post = sceIoDopen(KE_DIR);
    w[2] = (uint32_t)post;
    if (post >= 0) {
        (void)sceIoDclose(post);
    }
    hle_record("io-eof-cleanup", "PASS", 0u, w, 3u);
}
#endif /* KS_CASE_IO_EOF */

#if PSP_ORACLE_CASE == KS_CASE_IO_UMD_EOF
/* ---- io-umd-eof: #1380 seeks and reads past the end of UMD files and the UMD device ----- */
/* One launch, user mode, read-only. Two files every game disc carries are opened PSP_O_RDONLY
   on disc0:, then the raw device umd0:. Every row is emitted on every run with a fixed word
   count; a word that does not apply is HLE_SENTINEL, and a file's rows are SKIP when its open
   fails. A 64-bit seek result is (low, high). Before each group of seeks the position is set
   to a known value (8 for a file, sector 16 for the device), so a refused seek's effect on the
   position is visible. A read records only its count and how many bytes of a buffer filled
   with 0xEE it changed, never the bytes. Raw reads ask for at most two 2048-byte sectors into
   a 32 KiB buffer (PSP-UMDRAW-001: a raw count is in sectors). */
#define KU_FILL 0xEEu
#define KU_BUF 0x8000u
#define KU_FILES 2u
#define KU_FILE_ROWS 5u
#define KU_ROWS (1u + KU_FILES * KU_FILE_ROWS + 3u + 1u)
#define KU_WORDS_MAX 16u
static const char *const k_ku_paths[KU_FILES] = {
    "disc0:/UMD_DATA.BIN", "disc0:/PSP_GAME/PARAM.SFO",
};
static const char *const k_ku_rows[KU_ROWS] = {
    "umd-eof-state-before",
    "umd-eof-a-open", "umd-eof-a-seek-past", "umd-eof-a-read-past", "umd-eof-a-seek-negative",
    "umd-eof-a-seek-wide",
    "umd-eof-b-open", "umd-eof-b-seek-past", "umd-eof-b-read-past", "umd-eof-b-seek-negative",
    "umd-eof-b-seek-wide",
    "umd-eof-raw-open", "umd-eof-raw-seek-past", "umd-eof-raw-read-end",
    "umd-eof-state-after",
};
static const uint32_t k_ku_words[KU_ROWS] = {
    2u, 4u, 12u, 10u, 9u, 10u, 4u, 12u, 10u, 9u, 10u, 3u, 16u, 13u, 2u,
};
static uint8_t s_ku_buf[KU_BUF] __attribute__((aligned(64)));

/* Words first .. first + count - 1 of a KU_WORDS_MAX-word row become HLE_SENTINEL. */
static void ku_sentinel(uint32_t *w, uint32_t first, uint32_t count)
{
    for (uint32_t i = 0; i < KU_WORDS_MAX; i++) {
        if (i >= first && i - first < count) w[i] = HLE_SENTINEL;
    }
}

static void ku_skip(unsigned row, uint32_t result)
{
    uint32_t w[KU_WORDS_MAX];
    ku_sentinel(w, 0u, k_ku_words[row]);
    hle_record(k_ku_rows[row], "SKIP", result, w, k_ku_words[row]);
}

static void ku_off(uint32_t *w, SceOff r)
{
    w[0] = (uint32_t)((uint64_t)r & 0xffffffffu);
    w[1] = (uint32_t)((uint64_t)r >> 32);
}

/* w[0] = the read's count, w[1] = how many buffer bytes it changed from KU_FILL. The buffer is
   written back and invalidated before the read and again after it. The second pass must write
   back: a disc0: read stores through the data cache, and a plain invalidate after it discarded
   those lines, so the 2026-11-04 capture of 11ec52e8 counted 0 changed bytes for file reads. */
static void ku_read(SceUID fd, SceSize count, uint32_t *w)
{
    memset(s_ku_buf, KU_FILL, sizeof(s_ku_buf));
    sceKernelDcacheWritebackInvalidateRange(s_ku_buf, sizeof(s_ku_buf));
    const int got = sceIoRead(fd, s_ku_buf, count);
    sceKernelDcacheWritebackInvalidateRange(s_ku_buf, sizeof(s_ku_buf));
    uint32_t changed = 0;
    for (uint32_t i = 0; i < KU_BUF; i++) changed += s_ku_buf[i] != KU_FILL;
    w[0] = (uint32_t)got;
    w[1] = changed;
}

static void ku_state(unsigned row)
{
    uint32_t w[2];
    hle_step(k_ku_rows[row]);
    w[0] = (uint32_t)sceUmdCheckMedium();
    w[1] = (uint32_t)sceUmdGetDriveStat();
    hle_record(k_ku_rows[row], "PASS", 0u, w, 2u);
}

static void ku_file(unsigned f)
{
    const unsigned base = 1u + f * KU_FILE_ROWS;
    uint32_t w[KU_WORDS_MAX];

    /* open: the descriptor, Lseek END 0 (low, high), which is the size, then Lseek SET 0. */
    hle_step(k_ku_rows[base]);
    const SceUID fd = sceIoOpen(k_ku_paths[f], PSP_O_RDONLY, 0);
    if (fd < 0) {
        ku_sentinel(w, 0u, 4u);
        w[0] = (uint32_t)fd;
        hle_record(k_ku_rows[base], "PASS", (uint32_t)fd, w, 4u);
        for (unsigned r = 1; r < KU_FILE_ROWS; r++) ku_skip(base + r, (uint32_t)fd);
        return;
    }
    const SceOff size = sceIoLseek(fd, 0, PSP_SEEK_END);
    w[0] = (uint32_t)fd;
    ku_off(&w[1], size);
    w[3] = (uint32_t)sceIoLseek(fd, 0, PSP_SEEK_SET);
    hle_record(k_ku_rows[base], "PASS", (uint32_t)fd, w, 4u);
    const int sized = size >= 4 && size < 0x10000000;

    /* seek-past: Lseek SET 8 (low); Lseek END +16, CUR 0; Lseek SET size + 0x1000, CUR 0 (each
       low, high); Lseek32 END +16, Lseek32 CUR 0; then whether the size was usable. */
    hle_step(k_ku_rows[base + 1u]);
    w[0] = (uint32_t)sceIoLseek(fd, 8, PSP_SEEK_SET);
    ku_off(&w[1], sceIoLseek(fd, 16, PSP_SEEK_END));
    ku_off(&w[3], sceIoLseek(fd, 0, PSP_SEEK_CUR));
    if (sized) {
        ku_off(&w[5], sceIoLseek(fd, size + 0x1000, PSP_SEEK_SET));
    } else {
        w[5] = w[6] = HLE_SENTINEL;
    }
    ku_off(&w[7], sceIoLseek(fd, 0, PSP_SEEK_CUR));
    w[9] = (uint32_t)sceIoLseek32(fd, 16, PSP_SEEK_END);
    w[10] = (uint32_t)sceIoLseek32(fd, 0, PSP_SEEK_CUR);
    w[11] = sized ? 1u : 0u;
    hle_record(k_ku_rows[base + 1u], "PASS", (uint32_t)fd, w, 12u);

    /* read-past: Lseek END +16 (low), a 16-byte read there (count, changed), Lseek CUR 0
       (low); Lseek END -4 (low), a 16-byte read across the end (count, changed), Lseek CUR 0
       (low); Lseek END 0 (low) and a 16-byte read at the end (count). */
    hle_step(k_ku_rows[base + 2u]);
    w[0] = (uint32_t)sceIoLseek(fd, 16, PSP_SEEK_END);
    ku_read(fd, 16u, &w[1]);
    w[3] = (uint32_t)sceIoLseek(fd, 0, PSP_SEEK_CUR);
    if (sized) {
        w[4] = (uint32_t)sceIoLseek(fd, -4, PSP_SEEK_END);
        ku_read(fd, 16u, &w[5]);
        w[7] = (uint32_t)sceIoLseek(fd, 0, PSP_SEEK_CUR);
    } else {
        ku_sentinel(w, 4u, 4u);
    }
    w[8] = (uint32_t)sceIoLseek(fd, 0, PSP_SEEK_END);
    {
        uint32_t at_end[2];
        ku_read(fd, 16u, at_end);
        w[9] = at_end[0];
    }
    hle_record(k_ku_rows[base + 2u], "PASS", (uint32_t)fd, w, 10u);

    /* seek-negative: Lseek SET 8 (low); Lseek SET -1 (low, high), CUR 0 (low); Lseek END
       -(size + 1) (low, high), CUR 0 (low); Lseek32 SET -1, Lseek32 CUR 0. */
    hle_step(k_ku_rows[base + 3u]);
    w[0] = (uint32_t)sceIoLseek(fd, 8, PSP_SEEK_SET);
    ku_off(&w[1], sceIoLseek(fd, -1, PSP_SEEK_SET));
    w[3] = (uint32_t)sceIoLseek(fd, 0, PSP_SEEK_CUR);
    if (sized) {
        ku_off(&w[4], sceIoLseek(fd, -(size + 1), PSP_SEEK_END));
    } else {
        w[4] = w[5] = HLE_SENTINEL;
    }
    w[6] = (uint32_t)sceIoLseek(fd, 0, PSP_SEEK_CUR);
    w[7] = (uint32_t)sceIoLseek32(fd, -1, PSP_SEEK_SET);
    w[8] = (uint32_t)sceIoLseek32(fd, 0, PSP_SEEK_CUR);
    hle_record(k_ku_rows[base + 3u], "PASS", (uint32_t)fd, w, 9u);

    /* seek-wide: Lseek SET 8 (low); Lseek SET 0xFFFFFFFF, CUR 0; Lseek SET 0x100000000, CUR 0
       (each low, high); then the close. */
    hle_step(k_ku_rows[base + 4u]);
    w[0] = (uint32_t)sceIoLseek(fd, 8, PSP_SEEK_SET);
    ku_off(&w[1], sceIoLseek(fd, (SceOff)0xFFFFFFFFu, PSP_SEEK_SET));
    ku_off(&w[3], sceIoLseek(fd, 0, PSP_SEEK_CUR));
    ku_off(&w[5], sceIoLseek(fd, (SceOff)0x100000000ll, PSP_SEEK_SET));
    ku_off(&w[7], sceIoLseek(fd, 0, PSP_SEEK_CUR));
    w[9] = (uint32_t)sceIoClose(fd);
    hle_record(k_ku_rows[base + 4u], "PASS", (uint32_t)fd, w, 10u);
}

static void ku_raw(void)
{
    const unsigned base = 1u + KU_FILES * KU_FILE_ROWS;
    uint32_t w[KU_WORDS_MAX];

    /* raw-open: umd0: PSP_O_RDONLY: the descriptor and Lseek END 0 (low, high), the last
       sector (PSP-UMDRAW-001). */
    hle_step(k_ku_rows[base]);
    const SceUID fd = sceIoOpen("umd0:", PSP_O_RDONLY, 0);
    if (fd < 0) {
        ku_sentinel(w, 0u, 3u);
        w[0] = (uint32_t)fd;
        hle_record(k_ku_rows[base], "PASS", (uint32_t)fd, w, 3u);
        ku_skip(base + 1u, (uint32_t)fd);
        ku_skip(base + 2u, (uint32_t)fd);
        return;
    }
    const SceOff last = sceIoLseek(fd, 0, PSP_SEEK_END);
    w[0] = (uint32_t)fd;
    ku_off(&w[1], last);
    hle_record(k_ku_rows[base], "PASS", (uint32_t)fd, w, 3u);
    const int sized = last > 16 && last < 0x10000000;

    /* raw-seek-past: Lseek SET 16 (low); Lseek SET last + 1 (low, high), CUR 0 (low); Lseek
       SET last + 2 (low, high), CUR 0 (low); Lseek END +1 (low, high), CUR 0 (low); Lseek SET
       0x100000000 (low, high), CUR 0 (low); Lseek32 SET last + 1, Lseek32 CUR 0; then whether
       the last sector was usable. */
    hle_step(k_ku_rows[base + 1u]);
    w[0] = (uint32_t)sceIoLseek(fd, 16, PSP_SEEK_SET);
    if (sized) {
        ku_off(&w[1], sceIoLseek(fd, last + 1, PSP_SEEK_SET));
        w[3] = (uint32_t)sceIoLseek(fd, 0, PSP_SEEK_CUR);
        ku_off(&w[4], sceIoLseek(fd, last + 2, PSP_SEEK_SET));
        w[6] = (uint32_t)sceIoLseek(fd, 0, PSP_SEEK_CUR);
    } else {
        ku_sentinel(w, 1u, 6u);
    }
    ku_off(&w[7], sceIoLseek(fd, 1, PSP_SEEK_END));
    w[9] = (uint32_t)sceIoLseek(fd, 0, PSP_SEEK_CUR);
    ku_off(&w[10], sceIoLseek(fd, (SceOff)0x100000000ll, PSP_SEEK_SET));
    w[12] = (uint32_t)sceIoLseek(fd, 0, PSP_SEEK_CUR);
    w[13] = sized ? (uint32_t)sceIoLseek32(fd, (int)(last + 1), PSP_SEEK_SET) : HLE_SENTINEL;
    w[14] = (uint32_t)sceIoLseek32(fd, 0, PSP_SEEK_CUR);
    w[15] = sized ? 1u : 0u;
    hle_record(k_ku_rows[base + 1u], "PASS", (uint32_t)fd, w, 16u);

    /* raw-read-end: Lseek SET last (low), a one-sector read (count, changed), CUR 0 (low);
       Lseek SET last (low), a two-sector read across the end (count, changed), CUR 0 (low);
       Lseek SET last + 1 (low), a one-sector read (count, changed), CUR 0 (low); the close. */
    hle_step(k_ku_rows[base + 2u]);
    if (sized) {
        w[0] = (uint32_t)sceIoLseek(fd, last, PSP_SEEK_SET);
        ku_read(fd, 1u, &w[1]);
        w[3] = (uint32_t)sceIoLseek(fd, 0, PSP_SEEK_CUR);
        w[4] = (uint32_t)sceIoLseek(fd, last, PSP_SEEK_SET);
        ku_read(fd, 2u, &w[5]);
        w[7] = (uint32_t)sceIoLseek(fd, 0, PSP_SEEK_CUR);
        w[8] = (uint32_t)sceIoLseek(fd, last + 1, PSP_SEEK_SET);
        ku_read(fd, 1u, &w[9]);
        w[11] = (uint32_t)sceIoLseek(fd, 0, PSP_SEEK_CUR);
    } else {
        ku_sentinel(w, 0u, 12u);
    }
    w[12] = (uint32_t)sceIoClose(fd);
    hle_record(k_ku_rows[base + 2u], "PASS", (uint32_t)fd, w, 13u);
}

static void ku_io(void)
{
    ku_state(0u);
    for (unsigned f = 0; f < KU_FILES; f++) ku_file(f);
    ku_raw();
    ku_state(KU_ROWS - 1u);
}
#endif /* KS_CASE_IO_UMD_EOF */

#if PSP_ORACLE_CASE == KS_CASE_SAFE_SCALAR
/* ---- safe-scalar: #2640 RTC edge dates, thread-list classes 9 and 10, TLS pool placement --- */
/* One launch, user mode. The cells are ones src/rt answers with a named stop (hle_rtc.c,
   hle_kernel_thread.c) or from an emulator (sceKernelCreateTlspl attribute 0x4000:
   "PPSSPP-derived, not PSP-measured"). Nothing here opens a device or a file other than the
   host0 log, starts a dialog, touches the GE or a radio, or installs a handler. Every pointer
   the kernel receives is a probe-owned buffer or a documented optional NULL, and every month
   stays within 0..24, so a table lookup by month cannot leave the module's own data. The order
   is by rising cost of a failure: date arithmetic, two list reads, then the pools.
   Every row is emitted on every run with a fixed word count; a word that does not apply is
   HLE_SENTINEL, and a row whose object was not obtained is SKIP. No address is recorded: an
   address appears only as a difference from a block the probe allocated at the low or the
   high end of the user partition's free space, or as its low byte. */
#define SS_PART 2
#define SS_BRACKET 0x100u
#define SS_TLS_BLOCK 0x100u
#define SS_TLS_BLOCKS 4u
#define SS_TLS_HIGHMEM 0x4000u
#define SS_TLS_INFO_WORDS 16u
#define SS_TLS_INFO_SIZE 60u
#define SS_ID_SLOTS 16u
#define SS_WORDS_MAX 8u
#define SS_THREAD_STACK 0x2000
#define SS_THREAD_PRIORITY 0x20
#define SS_THREAD_WAIT_US 1000000u
/* Tick 0 is 0001-01-01 00:00:00 and a tick is a microsecond: year 10000 begins 3652059 days
   in, year 10001 3652425 days in. */
#define SS_TICK_Y10000 315537897600000000ull
#define SS_TICK_Y10001 315569520000000000ull

/* The PSPSDK headers do not declare the TLS pool calls. Their import stubs are in
   threadman_user_imports.S (ThreadManForUser) and kernel_library_tls_imports.S
   (sceKernelGetTlsAddr, a Kernel_Library call). */
SceUID sceKernelCreateTlspl(const char *name, int partition, SceUInt attr, SceSize block_size,
                            SceUInt blocks, void *option);
int sceKernelDeleteTlspl(SceUID uid);
int sceKernelFreeTlspl(SceUID uid);
int sceKernelReferTlsplStatus(SceUID uid, void *info);
void *sceKernelGetTlsAddr(SceUID uid);

/* ---- (a) RTC: the dates src/rt/hle_rtc.c stops at ------------------------------------------ */
typedef struct {
    const char *row;
    uint16_t year, month, day, hour, minute, second;
} SsDate;

typedef struct {
    const char *row;
    int year, month, day;
} SsDow;

typedef struct {
    const char *row;
    uint64_t tick;
    int years;
} SsAdd;

/* sceRtcCheckValid: a day of 0, and a day past the month's length but not past 31. The last
   row also has hour 24, so the result shows which field is checked first. Words: year, month,
   day, hour as passed. */
#define SS_VALID_ROWS 7u
#define SS_VALID_WORDS 4u
static const SsDate k_ss_valid[SS_VALID_ROWS] = {
    { "rtc-valid-day-0", 2024, 1, 0, 0, 0, 0 },
    { "rtc-valid-feb-29-2023", 2023, 2, 29, 0, 0, 0 },
    { "rtc-valid-feb-29-1900", 1900, 2, 29, 0, 0, 0 },
    { "rtc-valid-feb-30-2024", 2024, 2, 30, 0, 0, 0 },
    { "rtc-valid-feb-31-2024", 2024, 2, 31, 0, 0, 0 },
    { "rtc-valid-apr-31-2024", 2024, 4, 31, 0, 0, 0 },
    { "rtc-valid-day-0-hour-24", 2024, 1, 0, 24, 0, 0 },
};

/* sceRtcGetDayOfWeek: a month of 0 or 13..24 (one triple twice, to see whether the answer
   repeats), a year of 0 and of 10000, and a day past 1000000. Words: year, month, day as
   passed. */
#define SS_DOW_ROWS 9u
#define SS_DOW_WORDS 3u
static const SsDow k_ss_dow[SS_DOW_ROWS] = {
    { "rtc-dow-month-0", 2026, 0, 1 },
    { "rtc-dow-month-13", 2026, 13, 1 },
    { "rtc-dow-month-13-again", 2026, 13, 1 },
    { "rtc-dow-month-14", 2026, 14, 15 },
    { "rtc-dow-month-24", 2026, 24, 1 },
    { "rtc-dow-year-0", 0, 1, 1 },
    { "rtc-dow-year-10000", 10000, 1, 1 },
    { "rtc-dow-day-1000001", 2026, 1, 1000001 },
    { "rtc-dow-day-max", 2026, 1, 0x7fffffff },
};

/* sceRtcGetTime_t: a date before 1970, the first second past 32 bits (2106-02-07 06:28:16),
   the last valid date, and one field out of range at a time. Words: the two output words,
   both preset to HLE_SENTINEL, so an unwritten output and a 64-bit store are both visible. */
#define SS_TIME_ROWS 11u
#define SS_TIME_WORDS 2u
static const SsDate k_ss_time[SS_TIME_ROWS] = {
    { "rtc-time-1969", 1969, 12, 31, 23, 59, 59 },
    { "rtc-time-1601", 1601, 1, 1, 0, 0, 0 },
    { "rtc-time-2106-past", 2106, 2, 7, 6, 28, 16 },
    { "rtc-time-9999", 9999, 12, 31, 23, 59, 59 },
    { "rtc-time-month-0", 2024, 0, 10, 0, 0, 0 },
    { "rtc-time-month-13", 2024, 13, 1, 0, 0, 0 },
    { "rtc-time-day-0", 2024, 1, 0, 0, 0, 0 },
    { "rtc-time-day-32", 2024, 1, 32, 0, 0, 0 },
    { "rtc-time-feb-30", 2024, 2, 30, 0, 0, 0 },
    { "rtc-time-hour-24", 2024, 1, 1, 24, 0, 0 },
    { "rtc-time-second-60", 2024, 1, 1, 0, 0, 60 },
};

/* sceRtcTickAddYears from a source tick past year 9999. Words: the destination's low and high
   words, both preset to HLE_SENTINEL, then the year count as passed. */
#define SS_ADD_ROWS 4u
#define SS_ADD_WORDS 3u
static const SsAdd k_ss_add[SS_ADD_ROWS] = {
    { "rtc-addyears-y10000-plus-0", SS_TICK_Y10000, 0 },
    { "rtc-addyears-y10000-plus-1", SS_TICK_Y10000, 1 },
    { "rtc-addyears-y10000-minus-1", SS_TICK_Y10000, -1 },
    { "rtc-addyears-y10001-minus-2", SS_TICK_Y10001, -2 },
};

static void ss_date(ScePspDateTime *out, const SsDate *in)
{
    memset(out, 0, sizeof(*out));
    out->year = in->year;
    out->month = in->month;
    out->day = in->day;
    out->hour = in->hour;
    out->minute = in->minute;
    out->second = in->second;
}

static void ss_rtc(void)
{
    uint32_t w[SS_WORDS_MAX];
    ScePspDateTime date;
    for (unsigned i = 0; i < SS_VALID_ROWS; i++) {
        const SsDate *in = &k_ss_valid[i];
        ss_date(&date, in);
        hle_step(in->row);
        const int rc = sceRtcCheckValid(&date);
        w[0] = in->year;
        w[1] = in->month;
        w[2] = in->day;
        w[3] = in->hour;
        hle_record(in->row, "PASS", (uint32_t)rc, w, SS_VALID_WORDS);
    }
    for (unsigned i = 0; i < SS_DOW_ROWS; i++) {
        const SsDow *in = &k_ss_dow[i];
        hle_step(in->row);
        const int rc = sceRtcGetDayOfWeek(in->year, in->month, in->day);
        w[0] = (uint32_t)in->year;
        w[1] = (uint32_t)in->month;
        w[2] = (uint32_t)in->day;
        hle_record(in->row, "PASS", (uint32_t)rc, w, SS_DOW_WORDS);
    }
    for (unsigned i = 0; i < SS_TIME_ROWS; i++) {
        const SsDate *in = &k_ss_time[i];
        ss_date(&date, in);
        w[0] = HLE_SENTINEL;
        w[1] = HLE_SENTINEL;
        hle_step(in->row);
        const int rc = sceRtcGetTime_t(&date, (void *)w);
        hle_record(in->row, "PASS", (uint32_t)rc, w, SS_TIME_WORDS);
    }
    for (unsigned i = 0; i < SS_ADD_ROWS; i++) {
        const SsAdd *in = &k_ss_add[i];
        uint64_t src = in->tick;
        uint64_t dest = ((uint64_t)HLE_SENTINEL << 32) | HLE_SENTINEL;
        hle_step(in->row);
        const int rc = sceRtcTickAddYears(&dest, &src, in->years);
        w[0] = (uint32_t)dest;
        w[1] = (uint32_t)(dest >> 32);
        w[2] = (uint32_t)in->years;
        hle_record(in->row, "PASS", (uint32_t)rc, w, SS_ADD_WORDS);
    }
}

/* ---- (b) sceKernelGetThreadmanIdList for the two classes src/rt has no table for ----------- */
/* The thread event handler class (9) and the alarm class (10), with nothing of either class
   created by the probe. Words: the count the call stored (preset to HLE_SENTINEL) and how many
   of the 16 slots it wrote. The identifiers themselves are not recorded. */
#define SS_TMID_WORDS 2u
static void ss_tmid_row(const char *row, enum SceKernelIdListType type)
{
    uint32_t ids[SS_ID_SLOTS];
    uint32_t w[SS_TMID_WORDS];
    int count = (int)HLE_SENTINEL;
    for (unsigned i = 0; i < SS_ID_SLOTS; i++) ids[i] = HLE_SENTINEL;
    hle_step(row);
    const int rc = sceKernelGetThreadmanIdList(type, (SceUID *)ids, (int)SS_ID_SLOTS, &count);
    uint32_t written = 0;
    for (unsigned i = 0; i < SS_ID_SLOTS; i++) written += ids[i] != HLE_SENTINEL;
    w[0] = (uint32_t)count;
    w[1] = written;
    hle_record(row, "PASS", (uint32_t)rc, w, SS_TMID_WORDS);
}

static void ss_tmid(void)
{
    ss_tmid_row("tmid-9-list", SCE_KERNEL_TMID_ThreadEventHandler);
    ss_tmid_row("tmid-10-list", SCE_KERNEL_TMID_Alarm);
}

/* ---- (c) TLS pools: where a pool lies with and without attribute 0x4000 ------------------- */
/* The first row holds how far the free memory of the user partition is from one run: its total
   free size minus its largest free block, 0 when it is one run. Two 0x100 blocks then bracket
   the free space, one from its low end and one from its high end. A pool of four 0x100 blocks
   is created without the attribute, and two with it. After each of the first two, a fresh
   0x100 block from each end shows which end moved (tls-place-*), and sceKernelGetTlsAddr gives
   the block's distance from both brackets (tls-addr-*). A second thread asks for its own block
   of the first two pools. Everything is released: the blocks the threads hold, the three
   pools, the brackets; the last row holds what the partition's free sizes differ by from the
   start.
   Every path emits all sixteen rows, each once and in this order: a row whose object was not
   obtained is SKIP with its words left at HLE_SENTINEL (tools/test_psp_oracle.py walks every
   path of these functions and counts). */
enum {
    SS_T_FRAGMENTATION, SS_T_BRACKETS, SS_T_CREATE_NORMAL, SS_T_PLACE_NORMAL, SS_T_ADDR_NORMAL,
    SS_T_STATUS_NORMAL, SS_T_CREATE_HIGH, SS_T_PLACE_HIGH, SS_T_ADDR_HIGH, SS_T_STATUS_HIGH,
    SS_T_CREATE_HIGH_2, SS_T_ADDR_HIGH_2, SS_T_THREAD, SS_T_FREE, SS_T_DELETE, SS_T_CLEANUP,
};
#define SS_TLS_ROWS 16u
static const char *const k_ss_tls_rows[SS_TLS_ROWS] = {
    "tls-fragmentation", "tls-brackets", "tls-create-normal", "tls-place-normal",
    "tls-addr-normal", "tls-status-normal", "tls-create-high", "tls-place-high",
    "tls-addr-high", "tls-status-high", "tls-create-high-2", "tls-addr-high-2", "tls-thread",
    "tls-free", "tls-delete", "tls-cleanup",
};
static const uint32_t k_ss_tls_words[SS_TLS_ROWS] = {
    1u, 7u, 2u, 6u, 6u, 8u, 2u, 6u, 6u, 8u, 2u, 6u, 6u, 3u, 3u, 4u,
};

typedef struct {
    SceUID uid;
    uint32_t head;
} SsBlock;

static SceUID s_ss_t_pool[2];
static volatile uint32_t s_ss_t_addr[2];
static volatile uint32_t s_ss_t_free[2];

/* 1 when the identifier was obtained, else the value the call returned. */
static uint32_t ss_obtained(SceUID uid)
{
    return uid > 0 ? 1u : (uint32_t)uid;
}

static void ss_fill(uint32_t *w)
{
    for (unsigned i = 0; i < SS_WORDS_MAX; i++) w[i] = HLE_SENTINEL;
}

static void ss_tls_rec(unsigned row, const char *status, uint32_t result, const uint32_t *w)
{
    hle_record(k_ss_tls_rows[row], status, result, w, k_ss_tls_words[row]);
}

static void ss_tls_skip_from(unsigned first)
{
    uint32_t w[SS_WORDS_MAX];
    ss_fill(w);
    for (unsigned r = first; r < SS_TLS_ROWS; r++) ss_tls_rec(r, "SKIP", 0u, w);
}

static SsBlock ss_block(const char *name, int type)
{
    SsBlock b;
    b.uid = sceKernelAllocPartitionMemory(SS_PART, name, type, SS_BRACKET, NULL);
    b.head = b.uid > 0 ? (uint32_t)(uintptr_t)sceKernelGetBlockHeadAddr(b.uid) : 0u;
    return b;
}

static uint32_t ss_block_free(const SsBlock *b)
{
    return b->uid > 0 ? (uint32_t)sceKernelFreePartitionMemory(b->uid) : HLE_SENTINEL;
}

/* Word: the partition's total free size minus its largest free block, before the probe
   allocates anything in it. 0 means the free memory is one run, so the two brackets are its
   two ends and the tls-place rows read as their comment says. Anything else means several
   runs (or that the two calls round differently): the tls-addr rows then decide where a pool
   lies and the tls-place rows are a cross-check only. A size difference, not an address. */
static void ss_tls_fragmentation(void)
{
    uint32_t w[SS_WORDS_MAX];
    ss_fill(w);
    hle_step(k_ss_tls_rows[SS_T_FRAGMENTATION]);
    const uint32_t total = (uint32_t)sceKernelTotalFreeMemSize();
    w[0] = total - (uint32_t)sceKernelMaxFreeMemSize();
    ss_tls_rec(SS_T_FRAGMENTATION, "PASS", 0u, w);
}

/* Result: 1 when the pool was created, else the error. Words: how much the partition's total
   and largest free sizes fell across the create. */
static SceUID ss_tls_create(unsigned row, const char *name, SceUInt attr)
{
    uint32_t w[SS_WORDS_MAX];
    ss_fill(w);
    hle_step(k_ss_tls_rows[row]);
    const uint32_t total = (uint32_t)sceKernelTotalFreeMemSize();
    const uint32_t max = (uint32_t)sceKernelMaxFreeMemSize();
    const SceUID uid = sceKernelCreateTlspl(name, SS_PART, attr, SS_TLS_BLOCK, SS_TLS_BLOCKS,
                                            NULL);
    w[0] = total - (uint32_t)sceKernelTotalFreeMemSize();
    w[1] = max - (uint32_t)sceKernelMaxFreeMemSize();
    ss_tls_rec(row, "PASS", ss_obtained(uid), w);
    return uid;
}

/* Words: whether each fresh block was obtained, the fresh low block's head minus the low
   bracket's, the high bracket's head minus the fresh high block's, and the two frees. With
   nothing new at an end the distance is one bracket, 0x100; a pool there adds its size. That
   reading needs the free memory to have been one run (tls-fragmentation word 0): a block
   asked from an end takes the first hole it fits, so with several runs a pool can lie at an
   end and still leave this distance at 0x100. The tls-addr rows then decide. */
static void ss_tls_place(unsigned row, SceUID pool, const SsBlock *lo, const SsBlock *hi)
{
    uint32_t w[SS_WORDS_MAX];
    ss_fill(w);
    if (pool <= 0) {
        ss_tls_rec(row, "SKIP", 0u, w);
        return;
    }
    hle_step(k_ss_tls_rows[row]);
    const SsBlock low = ss_block("nkssl2", PSP_SMEM_Low);
    const SsBlock high = ss_block("nkssh2", PSP_SMEM_High);
    w[0] = ss_obtained(low.uid);
    w[1] = ss_obtained(high.uid);
    if (low.uid > 0) {
        w[2] = low.head - lo->head;
    }
    if (high.uid > 0) {
        w[3] = hi->head - high.head;
    }
    w[4] = ss_block_free(&low);
    w[5] = ss_block_free(&high);
    ss_tls_rec(row, "PASS", 0u, w);
}

/* Words: whether an address came back, the address minus the low bracket's head, the high
   bracket's head minus the address, the address's low byte, whether a second call gave the
   same address, and the address minus that of the pool named in ref (0: none). */
static uint32_t ss_tls_addr(unsigned row, SceUID pool, const SsBlock *lo, const SsBlock *hi,
                            uint32_t ref)
{
    uint32_t w[SS_WORDS_MAX];
    ss_fill(w);
    if (pool <= 0) {
        ss_tls_rec(row, "SKIP", 0u, w);
        return 0u;
    }
    hle_step(k_ss_tls_rows[row]);
    const uint32_t addr = (uint32_t)(uintptr_t)sceKernelGetTlsAddr(pool);
    const uint32_t again = (uint32_t)(uintptr_t)sceKernelGetTlsAddr(pool);
    w[0] = addr != 0u;
    if (addr != 0u) {
        w[1] = addr - lo->head;
        w[2] = hi->head - addr;
        w[3] = addr & 0xffu;
        w[4] = again == addr;
        if (ref != 0u) {
            w[5] = addr - ref;
        }
    }
    ss_tls_rec(row, "PASS", 0u, w);
    return addr;
}

/* Words: the status structure's size word, then attr, index, block size, block count, free
   blocks and waiting threads, then the word after the 60 bytes asked for (preset to
   HLE_SENTINEL). The name is the probe's own and is not recorded.
   The buffer must hold more than the structure whatever the size word says: a PSP writes all
   60 bytes for any non-zero size word (pspautotests tests/threads/tls/refer.expected), so a
   shorter buffer would be overrun on the probe's stack. */
static void ss_tls_status(unsigned row, SceUID pool)
{
    uint32_t w[SS_WORDS_MAX];
    uint32_t info[SS_TLS_INFO_WORDS];
    _Static_assert(SS_TLS_INFO_SIZE == 60u, "SceKernelTlsplInfo is 60 bytes");
    _Static_assert(sizeof(info) >= SS_TLS_INFO_SIZE + sizeof(info[0]),
                   "the status buffer holds the 60 bytes the kernel writes and one guard word");
    ss_fill(w);
    if (pool <= 0) {
        ss_tls_rec(row, "SKIP", 0u, w);
        return;
    }
    for (unsigned i = 0; i < SS_TLS_INFO_WORDS; i++) info[i] = HLE_SENTINEL;
    info[0] = SS_TLS_INFO_SIZE;
    hle_step(k_ss_tls_rows[row]);
    const int rc = sceKernelReferTlsplStatus(pool, info);
    w[0] = info[0];
    for (unsigned i = 0; i < 6; i++) w[1 + i] = info[9 + i];
    w[7] = info[15];
    ss_tls_rec(row, "PASS", (uint32_t)rc, w);
}

/* The second thread: its own block of each pool, then that block freed. */
static int ss_tls_thread(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    for (unsigned i = 0; i < 2; i++) {
        if (s_ss_t_pool[i] > 0) {
            s_ss_t_addr[i] = (uint32_t)(uintptr_t)sceKernelGetTlsAddr(s_ss_t_pool[i]);
            s_ss_t_free[i] = (uint32_t)sceKernelFreeTlspl(s_ss_t_pool[i]);
        }
    }
    sceKernelExitThread(0);
    return 0;
}

/* Result: sceKernelStartThread. Words: whether the thread was created, the bounded wait for
   its end (the start's own error when it did not start), its address in each of the two pools
   minus the main thread's, and its two frees. Each pool has four blocks and two threads ask,
   so no request can wait for a block. */
static void ss_tls_second_thread(SceUID normal, SceUID high, uint32_t addr_normal,
                                 uint32_t addr_high)
{
    uint32_t w[SS_WORDS_MAX];
    ss_fill(w);
    if (normal <= 0 && high <= 0) {
        ss_tls_rec(SS_T_THREAD, "SKIP", 0u, w);
        return;
    }
    s_ss_t_pool[0] = normal;
    s_ss_t_pool[1] = high;
    for (unsigned i = 0; i < 2; i++) {
        s_ss_t_addr[i] = 0u;
        s_ss_t_free[i] = HLE_SENTINEL;
    }
    hle_step(k_ss_tls_rows[SS_T_THREAD]);
    const SceUID thid = sceKernelCreateThread("nkss_tls", ss_tls_thread, SS_THREAD_PRIORITY,
                                              SS_THREAD_STACK, 0, NULL);
    w[0] = ss_obtained(thid);
    if (thid <= 0) {
        ss_tls_rec(SS_T_THREAD, "SKIP", 0u, w);
        return;
    }
    const int started = sceKernelStartThread(thid, 0, NULL);
    SceUInt timeout = SS_THREAD_WAIT_US;
    const int waited = started >= 0 ? sceKernelWaitThreadEnd(thid, &timeout) : started;
    w[1] = (uint32_t)waited;
    if (started < 0) {
        /* Never started: the thread is dormant and is deleted as it is. */
        (void)sceKernelDeleteThread(thid);
    } else if (waited >= 0) {
        if (s_ss_t_addr[0] != 0u && addr_normal != 0u) {
            w[2] = s_ss_t_addr[0] - addr_normal;
        }
        if (s_ss_t_addr[1] != 0u && addr_high != 0u) {
            w[3] = s_ss_t_addr[1] - addr_high;
        }
        w[4] = s_ss_t_free[0];
        w[5] = s_ss_t_free[1];
        (void)sceKernelDeleteThread(thid);
    } else {
        (void)sceKernelTerminateDeleteThread(thid);
    }
    ss_tls_rec(SS_T_THREAD, "PASS", (uint32_t)started, w);
}

static void ss_tls(void)
{
    uint32_t w[SS_WORDS_MAX];
    ss_tls_fragmentation();
    ss_fill(w);
    hle_step(k_ss_tls_rows[SS_T_BRACKETS]);
    const uint32_t total0 = (uint32_t)sceKernelTotalFreeMemSize();
    const uint32_t max0 = (uint32_t)sceKernelMaxFreeMemSize();
    const SsBlock lo = ss_block("nksslo", PSP_SMEM_Low);
    const SsBlock hi = ss_block("nksshi", PSP_SMEM_High);
    w[0] = ss_obtained(lo.uid);
    w[1] = ss_obtained(hi.uid);
    if (lo.uid > 0 && hi.uid > 0) {
        w[2] = hi.head - lo.head;
        w[3] = lo.head & 0xffu;
        w[4] = hi.head & 0xffu;
    }
    w[5] = total0 - (uint32_t)sceKernelTotalFreeMemSize();
    w[6] = max0 - (uint32_t)sceKernelMaxFreeMemSize();
    if (lo.uid <= 0 || hi.uid <= 0) {
        ss_tls_rec(SS_T_BRACKETS, "SKIP", 0u, w);
        (void)ss_block_free(&lo);
        (void)ss_block_free(&hi);
        ss_tls_skip_from(SS_T_CREATE_NORMAL);
        return;
    }
    ss_tls_rec(SS_T_BRACKETS, "PASS", 0u, w);

    const SceUID normal = ss_tls_create(SS_T_CREATE_NORMAL, "nktls0", 0u);
    ss_tls_place(SS_T_PLACE_NORMAL, normal, &lo, &hi);
    const uint32_t addr_normal = ss_tls_addr(SS_T_ADDR_NORMAL, normal, &lo, &hi, 0u);
    ss_tls_status(SS_T_STATUS_NORMAL, normal);

    const SceUID high = ss_tls_create(SS_T_CREATE_HIGH, "nktls1", SS_TLS_HIGHMEM);
    ss_tls_place(SS_T_PLACE_HIGH, high, &lo, &hi);
    const uint32_t addr_high = ss_tls_addr(SS_T_ADDR_HIGH, high, &lo, &hi, addr_normal);
    ss_tls_status(SS_T_STATUS_HIGH, high);

    const SceUID high2 = ss_tls_create(SS_T_CREATE_HIGH_2, "nktls2", SS_TLS_HIGHMEM);
    (void)ss_tls_addr(SS_T_ADDR_HIGH_2, high2, &lo, &hi, addr_high);

    ss_tls_second_thread(normal, high, addr_normal, addr_high);

    /* The main thread's block of each pool, then the pools, then the brackets. */
    ss_fill(w);
    hle_step(k_ss_tls_rows[SS_T_FREE]);
    w[0] = normal > 0 ? (uint32_t)sceKernelFreeTlspl(normal) : HLE_SENTINEL;
    w[1] = high > 0 ? (uint32_t)sceKernelFreeTlspl(high) : HLE_SENTINEL;
    w[2] = high2 > 0 ? (uint32_t)sceKernelFreeTlspl(high2) : HLE_SENTINEL;
    ss_tls_rec(SS_T_FREE, "PASS", 0u, w);

    ss_fill(w);
    hle_step(k_ss_tls_rows[SS_T_DELETE]);
    w[0] = normal > 0 ? (uint32_t)sceKernelDeleteTlspl(normal) : HLE_SENTINEL;
    w[1] = high > 0 ? (uint32_t)sceKernelDeleteTlspl(high) : HLE_SENTINEL;
    w[2] = high2 > 0 ? (uint32_t)sceKernelDeleteTlspl(high2) : HLE_SENTINEL;
    ss_tls_rec(SS_T_DELETE, "PASS", 0u, w);

    ss_fill(w);
    hle_step(k_ss_tls_rows[SS_T_CLEANUP]);
    w[0] = ss_block_free(&lo);
    w[1] = ss_block_free(&hi);
    w[2] = total0 - (uint32_t)sceKernelTotalFreeMemSize();
    w[3] = max0 - (uint32_t)sceKernelMaxFreeMemSize();
    ss_tls_rec(SS_T_CLEANUP, "PASS", 0u, w);
}
#endif /* KS_CASE_SAFE_SCALAR */

#if PSP_ORACLE_CASE == KS_CASE_RTC_ZERO
/* The SDK exports this stub but omits its declaration from psprtc.h. */
extern int sceRtcGetTime64_t(const ScePspDateTime *date, u64 *seconds);

static void rtc_zero(void)
{
    static const struct { const char *row; ScePspDateTime date; } times[] = {
        { "rtc-time-zero", { 0 } },
        { "rtc-time-zero-year", { .month = 1, .day = 1 } },
        { "rtc-time-year-one", { .year = 1 } },
        { "rtc-time-zero-hms", { .hour = 12, .minute = 34, .second = 56 } },
    };
    /* Keep a guard word after each output, including both 64-bit results. */
    union { u64 wide; uint32_t w[3]; } out;
    for (unsigned i = 0; i < 4; i++) {
        out.w[0] = out.w[1] = HLE_SENTINEL;
        hle_step(times[i].row);
        const int rc = sceRtcGetTime_t(&times[i].date, (void *)out.w);
        hle_record(times[i].row, "PASS", (uint32_t)rc, out.w, 2);
    }
    ScePspDateTime zero = { 0 };
    out.w[0] = out.w[1] = out.w[2] = HLE_SENTINEL;
    hle_step("rtc-time64-zero");
    int rc = sceRtcGetTime64_t(&zero, &out.wide);
    hle_record("rtc-time64-zero", "PASS", (uint32_t)rc, out.w, 3);
    out.w[0] = out.w[1] = out.w[2] = HLE_SENTINEL;
    hle_step("rtc-tick-zero");
    rc = sceRtcGetTick(&zero, &out.wide);
    hle_record("rtc-tick-zero", "PASS", (uint32_t)rc, out.w, 3);
    hle_step("rtc-valid-zero");
    rc = sceRtcCheckValid(&zero);
    hle_record("rtc-valid-zero", "PASS", (uint32_t)rc, NULL, 0);
    out.w[0] = out.w[1] = HLE_SENTINEL;
    hle_step("rtc-dos-zero");
    /* psprtc.h declares the output address as a u32. */
    rc = sceRtcGetDosTime(&zero, (u32)(uintptr_t)out.w);
    hle_record("rtc-dos-zero", "PASS", (uint32_t)rc, out.w, 2);
}
#endif

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == KS_CASE_PARTITION_PLACE
/* #3908: where sceKernelAllocPartitionMemory places a block in the user partition (2) for
   each type, and what the aligned types do with their alignment (the fifth argument). Every
   block is named "nkpp", sized and freed by the probe; nothing else is allocated. Addresses
   are sceKernelGetBlockHeadAddr of the block; a word that does not apply is HLE_SENTINEL.
   Rows, in the order run (every block of a row is freed before the next row):

   pp-free-start        sceKernelMaxFreeMemSize, sceKernelTotalFreeMemSize
   pp-low-pair          Low 0x100 twice: uid, address of each (bottom-up?)
   pp-high-pair         High 0x100 twice: uid, address of each (top-down? packed?)
   pp-high-sizes        with that pair held: High 0x101, then High 0x1: address of each (the
                        256-byte slot rounding); then, all freed, High 0x1000 and High 0x10
                        alone (does a High block end where the first High 0x100 ended?)
   pp-high-addr-arg     High 0x100 with a fifth argument 0x1000, Low 0x100 with 0x1000: the
                        uid or error and address of each (is the argument ignored?)
   pp-low-aligned-A     LowAligned 0x1000 with alignment A (A = 0x10, 0x40, 0x100, 0x1000,
                        0x10000): after a Low 0x100 probe block held for its address L:
                        uid, address, address mod A, address - L
   pp-high-aligned-A    HighAligned 0x1000 with alignment A, after a High 0x100 block held for
                        its address H: uid, address, address mod A, H - address; then the
                        same with size 0x1100
   pp-low-aligned-gap   LowAligned 0x1000 at 0x10000 held, then Low 0x100: both addresses
                        (does the Low block go into the gap below the aligned one?)
   pp-high-aligned-gap  HighAligned 0x1000 at 0x10000 held, then High 0x100: both addresses
   pp-align-invalid     LowAligned and HighAligned 0x1000 with alignment 0, 3, 0x60 and
                        0x1000000: the eight results
   pp-free-end          sceKernelMaxFreeMemSize, sceKernelTotalFreeMemSize after every free */

#define PP_PART 2
/* The block types; pspsysmem.h names only the first three. */
#define PP_TYPE_LOW 0
#define PP_TYPE_HIGH 1
#define PP_TYPE_LOW_ALIGNED 3
#define PP_TYPE_HIGH_ALIGNED 4
#define PP_WORDS 16u

static void pp_fill(uint32_t *out)
{
    for (unsigned i = 0; i < PP_WORDS; i++) {
        out[i] = HLE_SENTINEL;
    }
}

static SceUID pp_alloc(int type, SceSize size, uint32_t arg)
{
    return sceKernelAllocPartitionMemory(PP_PART, "nkpp", type, size, (void *)(uintptr_t)arg);
}

static uint32_t pp_addr(SceUID uid)
{
    return uid < 0 ? HLE_SENTINEL : (uint32_t)(uintptr_t)sceKernelGetBlockHeadAddr(uid);
}

static void pp_free(SceUID uid)
{
    if (uid >= 0) {
        (void)sceKernelFreePartitionMemory(uid);
    }
}

static void pp_free_sizes(const char *case_id)
{
    uint32_t out[2];
    out[0] = (uint32_t)sceKernelMaxFreeMemSize();
    out[1] = (uint32_t)sceKernelTotalFreeMemSize();
    hle_record(case_id, "PASS", out[0], out, 2);
}

static void pp_pair(const char *case_id, int type)
{
    uint32_t out[PP_WORDS];
    pp_fill(out);
    hle_step(case_id);
    const SceUID a = pp_alloc(type, 0x100u, 0);
    const SceUID b = pp_alloc(type, 0x100u, 0);
    out[0] = (uint32_t)a;
    out[1] = pp_addr(a);
    out[2] = (uint32_t)b;
    out[3] = pp_addr(b);
    pp_free(b);
    pp_free(a);
    hle_record(case_id, "PASS", out[3], out, 4);
}

static void pp_high_sizes(void)
{
    uint32_t out[PP_WORDS];
    pp_fill(out);
    hle_step("pp-high-sizes");
    const SceUID a = pp_alloc(PP_TYPE_HIGH, 0x100u, 0);
    const SceUID b = pp_alloc(PP_TYPE_HIGH, 0x100u, 0);
    const SceUID c = pp_alloc(PP_TYPE_HIGH, 0x101u, 0);
    const SceUID d = pp_alloc(PP_TYPE_HIGH, 0x1u, 0);
    out[0] = pp_addr(a);
    out[1] = pp_addr(b);
    out[2] = (uint32_t)c;
    out[3] = pp_addr(c);
    out[4] = (uint32_t)d;
    out[5] = pp_addr(d);
    pp_free(d);
    pp_free(c);
    pp_free(b);
    pp_free(a);
    const SceUID e = pp_alloc(PP_TYPE_HIGH, 0x1000u, 0);
    out[6] = (uint32_t)e;
    out[7] = pp_addr(e);
    pp_free(e);
    const SceUID f = pp_alloc(PP_TYPE_HIGH, 0x10u, 0);
    out[8] = (uint32_t)f;
    out[9] = pp_addr(f);
    pp_free(f);
    hle_record("pp-high-sizes", "PASS", out[3], out, 10);
}

static void pp_addr_arg(void)
{
    uint32_t out[PP_WORDS];
    pp_fill(out);
    hle_step("pp-high-addr-arg");
    const SceUID ref_high = pp_alloc(PP_TYPE_HIGH, 0x100u, 0);
    out[0] = pp_addr(ref_high);
    pp_free(ref_high);
    const SceUID high = pp_alloc(PP_TYPE_HIGH, 0x100u, 0x1000u);
    out[1] = (uint32_t)high;
    out[2] = pp_addr(high);
    pp_free(high);
    const SceUID ref_low = pp_alloc(PP_TYPE_LOW, 0x100u, 0);
    out[3] = pp_addr(ref_low);
    pp_free(ref_low);
    const SceUID low = pp_alloc(PP_TYPE_LOW, 0x100u, 0x1000u);
    out[4] = (uint32_t)low;
    out[5] = pp_addr(low);
    pp_free(low);
    hle_record("pp-high-addr-arg", "PASS", out[1], out, 6);
}

static void pp_low_aligned(const char *case_id, uint32_t align)
{
    uint32_t out[PP_WORDS];
    pp_fill(out);
    hle_step(case_id);
    const SceUID ref = pp_alloc(PP_TYPE_LOW, 0x100u, 0);
    const uint32_t l = pp_addr(ref);
    pp_free(ref);
    const SceUID uid = pp_alloc(PP_TYPE_LOW_ALIGNED, 0x1000u, align);
    const uint32_t addr = pp_addr(uid);
    out[0] = align;
    out[1] = l;
    out[2] = (uint32_t)uid;
    out[3] = addr;
    if (uid >= 0) {
        out[4] = addr % align;
        out[5] = addr - l;
    }
    pp_free(uid);
    hle_record(case_id, "PASS", out[2], out, 6);
}

static void pp_high_aligned(const char *case_id, uint32_t align)
{
    uint32_t out[PP_WORDS];
    pp_fill(out);
    hle_step(case_id);
    const SceUID ref = pp_alloc(PP_TYPE_HIGH, 0x100u, 0);
    const uint32_t h = pp_addr(ref);
    pp_free(ref);
    out[0] = align;
    out[1] = h;
    const SceUID uid = pp_alloc(PP_TYPE_HIGH_ALIGNED, 0x1000u, align);
    const uint32_t addr = pp_addr(uid);
    out[2] = (uint32_t)uid;
    out[3] = addr;
    if (uid >= 0) {
        out[4] = addr % align;
        out[5] = h - addr;
    }
    pp_free(uid);
    const SceUID odd = pp_alloc(PP_TYPE_HIGH_ALIGNED, 0x1100u, align);
    const uint32_t odd_addr = pp_addr(odd);
    out[6] = (uint32_t)odd;
    out[7] = odd_addr;
    if (odd >= 0) {
        out[8] = odd_addr % align;
        out[9] = h - odd_addr;
    }
    pp_free(odd);
    hle_record(case_id, "PASS", out[2], out, 10);
}

static void pp_gap(const char *case_id, int aligned_type, int plain_type)
{
    uint32_t out[PP_WORDS];
    pp_fill(out);
    hle_step(case_id);
    const SceUID x = pp_alloc(aligned_type, 0x1000u, 0x10000u);
    const SceUID y = pp_alloc(plain_type, 0x100u, 0);
    out[0] = (uint32_t)x;
    out[1] = pp_addr(x);
    out[2] = (uint32_t)y;
    out[3] = pp_addr(y);
    pp_free(y);
    pp_free(x);
    hle_record(case_id, "PASS", out[3], out, 4);
}

static void pp_align_invalid(void)
{
    static const uint32_t aligns[4] = {0u, 3u, 0x60u, 0x1000000u};
    uint32_t out[PP_WORDS];
    pp_fill(out);
    hle_step("pp-align-invalid");
    for (unsigned i = 0; i < 4u; i++) {
        const SceUID low = pp_alloc(PP_TYPE_LOW_ALIGNED, 0x1000u, aligns[i]);
        pp_free(low);
        const SceUID high = pp_alloc(PP_TYPE_HIGH_ALIGNED, 0x1000u, aligns[i]);
        pp_free(high);
        out[2u * i] = (uint32_t)low;
        out[2u * i + 1u] = (uint32_t)high;
    }
    hle_record("pp-align-invalid", "PASS", out[0], out, 8);
}

static void pp_run(void)
{
    pp_free_sizes("pp-free-start");
    pp_pair("pp-low-pair", PP_TYPE_LOW);
    pp_pair("pp-high-pair", PP_TYPE_HIGH);
    pp_high_sizes();
    pp_addr_arg();
    pp_low_aligned("pp-low-aligned-10", 0x10u);
    pp_low_aligned("pp-low-aligned-40", 0x40u);
    pp_low_aligned("pp-low-aligned-100", 0x100u);
    pp_low_aligned("pp-low-aligned-1000", 0x1000u);
    pp_low_aligned("pp-low-aligned-10000", 0x10000u);
    pp_high_aligned("pp-high-aligned-10", 0x10u);
    pp_high_aligned("pp-high-aligned-40", 0x40u);
    pp_high_aligned("pp-high-aligned-100", 0x100u);
    pp_high_aligned("pp-high-aligned-1000", 0x1000u);
    pp_high_aligned("pp-high-aligned-10000", 0x10000u);
    pp_gap("pp-low-aligned-gap", PP_TYPE_LOW_ALIGNED, PP_TYPE_LOW);
    pp_gap("pp-high-aligned-gap", PP_TYPE_HIGH_ALIGNED, PP_TYPE_HIGH);
    pp_align_invalid();
    pp_free_sizes("pp-free-end");
}
#endif /* KS_CASE_PARTITION_PLACE */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == KS_CASE_PARTITION_FRAG
/* The follow-up to #3908 (PSP-KERNEL-PARTITION-002): which free range sceKernelAllocPartitionMemory
   takes in the user partition (2) when free memory is fragmented. Each row makes its own
   fragmentation at one end of the largest free range: blocks allocated one after another, then
   two of them ("holes" h1 and h2) freed, each beside a held 0x1000 spacer (s1, s2). Every request
   is 0x90000 bytes, more than the total free size outside the largest free block on the
   PSP-KERNEL-PARTITION-001 run (0x8b600), so only a hole or the rest of the largest range can
   hold it. Each request is freed before the next. Addresses are sceKernelGetBlockHeadAddr; a
   word that does not apply is HLE_SENTINEL. The "layout" word is 1 when every layout block lies
   where the row puts it (packed, as PSP-KERNEL-PARTITION-001 measured), else 0, and then no
   request is made. Rows, in the order run:

   pf-free-start         sceKernelMaxFreeMemSize, sceKernelTotalFreeMemSize
   pf-low-fit            Low h1 0xc0000, s1, h2 0xa0000, s2, bottom-up from the lowest free
                         address; h1 and h2 freed. Words: the four addresses, layout; then uid
                         and address of Low, LowAligned at 0x100 and LowAligned at 0x10000.
                         First fit takes h1 (lower, larger), best fit h2 (smaller), and a rule
                         that takes the largest range lies above s2.
   pf-low-aligned-skip   Low pad from the lowest free address L up to P + 0x8000 (P: L rounded up
                         to 0x10000), h1 0x97000, s1, h2 0xc0000, s2; h1 and h2 freed. h1 holds
                         0x90000 but not at alignment 0x10000. Words: the five addresses,
                         layout; uid and address of LowAligned at 0x10000, then of Low.
   pf-high-fit           the High mirror of pf-low-fit, top-down from the top of the highest
                         free range T: h1 0xc0000 (highest), s1, h2 0xa0000, s2. Words: the four
                         addresses, layout; High, HighAligned at 0x100, HighAligned at 0x10000.
   pf-high-aligned-skip  T, then High pad from T down to Q - 0x8000 (Q: T rounded down to
                         0x10000), h1 0x97000, s1, h2 0xc0000, s2; h1 and h2 freed. h1 holds
                         0x90000 but not at alignment 0x10000. Words: T, the five addresses,
                         layout; HighAligned at 0x10000, then High.
   pf-free-end           the free sizes after every free */

#define PF_PART 2
#define PF_LOW 0
#define PF_HIGH 1
#define PF_LOW_ALIGNED 3
#define PF_HIGH_ALIGNED 4
#define PF_WORDS 16u
#define PF_REQ 0x90000u
#define PF_SPACER 0x1000u

static void pf_fill(uint32_t *out)
{
    for (unsigned i = 0; i < PF_WORDS; i++) {
        out[i] = HLE_SENTINEL;
    }
}

static SceUID pf_alloc(int type, SceSize size, uint32_t arg)
{
    return sceKernelAllocPartitionMemory(PF_PART, "nkpf", type, size, (void *)(uintptr_t)arg);
}

static uint32_t pf_addr(SceUID uid)
{
    return uid < 0 ? HLE_SENTINEL : (uint32_t)(uintptr_t)sceKernelGetBlockHeadAddr(uid);
}

static void pf_free(SceUID uid)
{
    if (uid >= 0) {
        (void)sceKernelFreePartitionMemory(uid);
    }
}

static void pf_free_sizes(const char *case_id)
{
    uint32_t out[2];
    out[0] = (uint32_t)sceKernelMaxFreeMemSize();
    out[1] = (uint32_t)sceKernelTotalFreeMemSize();
    hle_record(case_id, "PASS", out[0], out, 2);
}

/* One 0x90000 request, freed at once: its uid in out[i], its address in out[i + 1]. */
static void pf_request(uint32_t *out, unsigned i, int type, uint32_t align)
{
    const SceUID uid = pf_alloc(type, PF_REQ, align);
    out[i] = (uint32_t)uid;
    out[i + 1u] = pf_addr(uid);
    pf_free(uid);
}

static void pf_low_fit(void)
{
    uint32_t out[PF_WORDS];
    pf_fill(out);
    hle_step("pf-low-fit");
    const SceUID h1 = pf_alloc(PF_LOW, 0xc0000u, 0);
    const SceUID s1 = pf_alloc(PF_LOW, PF_SPACER, 0);
    const SceUID h2 = pf_alloc(PF_LOW, 0xa0000u, 0);
    const SceUID s2 = pf_alloc(PF_LOW, PF_SPACER, 0);
    out[0] = pf_addr(h1);
    out[1] = pf_addr(s1);
    out[2] = pf_addr(h2);
    out[3] = pf_addr(s2);
    const int layout = h1 >= 0 && s1 >= 0 && h2 >= 0 && s2 >= 0 && out[1] == out[0] + 0xc0000u &&
                       out[2] == out[1] + PF_SPACER && out[3] == out[2] + 0xa0000u;
    out[4] = layout ? 1u : 0u;
    pf_free(h1);
    pf_free(h2);
    if (layout) {
        pf_request(out, 5u, PF_LOW, 0u);
        pf_request(out, 7u, PF_LOW_ALIGNED, 0x100u);
        pf_request(out, 9u, PF_LOW_ALIGNED, 0x10000u);
    }
    pf_free(s2);
    pf_free(s1);
    hle_record("pf-low-fit", "PASS", out[6], out, 11);
}

static void pf_low_aligned_skip(void)
{
    uint32_t out[PF_WORDS];
    pf_fill(out);
    hle_step("pf-low-aligned-skip");
    const SceUID probe = pf_alloc(PF_LOW, 0x100u, 0);
    const uint32_t l = pf_addr(probe);
    pf_free(probe);
    if (probe < 0) {
        hle_record("pf-low-aligned-skip", "PASS", (uint32_t)probe, out, 10);
        return;
    }
    const uint32_t p = (l + 0xffffu) & ~0xffffu;
    const SceUID pad = pf_alloc(PF_LOW, p + 0x8000u - l, 0);
    const SceUID h1 = pf_alloc(PF_LOW, 0x97000u, 0);
    const SceUID s1 = pf_alloc(PF_LOW, PF_SPACER, 0);
    const SceUID h2 = pf_alloc(PF_LOW, 0xc0000u, 0);
    const SceUID s2 = pf_alloc(PF_LOW, PF_SPACER, 0);
    out[0] = pf_addr(pad);
    out[1] = pf_addr(h1);
    out[2] = pf_addr(s1);
    out[3] = pf_addr(h2);
    out[4] = pf_addr(s2);
    const int layout = pad >= 0 && h1 >= 0 && s1 >= 0 && h2 >= 0 && s2 >= 0 && out[0] == l &&
                       out[1] == p + 0x8000u && out[2] == out[1] + 0x97000u &&
                       out[3] == out[2] + PF_SPACER && out[4] == out[3] + 0xc0000u;
    out[5] = layout ? 1u : 0u;
    pf_free(h1);
    pf_free(h2);
    if (layout) {
        pf_request(out, 6u, PF_LOW_ALIGNED, 0x10000u);
        pf_request(out, 8u, PF_LOW, 0u);
    }
    pf_free(s2);
    pf_free(s1);
    pf_free(pad);
    hle_record("pf-low-aligned-skip", "PASS", out[7], out, 10);
}

static void pf_high_fit(void)
{
    uint32_t out[PF_WORDS];
    pf_fill(out);
    hle_step("pf-high-fit");
    const SceUID h1 = pf_alloc(PF_HIGH, 0xc0000u, 0);
    const SceUID s1 = pf_alloc(PF_HIGH, PF_SPACER, 0);
    const SceUID h2 = pf_alloc(PF_HIGH, 0xa0000u, 0);
    const SceUID s2 = pf_alloc(PF_HIGH, PF_SPACER, 0);
    out[0] = pf_addr(h1);
    out[1] = pf_addr(s1);
    out[2] = pf_addr(h2);
    out[3] = pf_addr(s2);
    const int layout = h1 >= 0 && s1 >= 0 && h2 >= 0 && s2 >= 0 && out[1] == out[0] - PF_SPACER &&
                       out[2] == out[1] - 0xa0000u && out[3] == out[2] - PF_SPACER;
    out[4] = layout ? 1u : 0u;
    pf_free(h1);
    pf_free(h2);
    if (layout) {
        pf_request(out, 5u, PF_HIGH, 0u);
        pf_request(out, 7u, PF_HIGH_ALIGNED, 0x100u);
        pf_request(out, 9u, PF_HIGH_ALIGNED, 0x10000u);
    }
    pf_free(s2);
    pf_free(s1);
    hle_record("pf-high-fit", "PASS", out[6], out, 11);
}

static void pf_high_aligned_skip(void)
{
    uint32_t out[PF_WORDS];
    pf_fill(out);
    hle_step("pf-high-aligned-skip");
    const SceUID probe = pf_alloc(PF_HIGH, 0x100u, 0);
    const uint32_t h = pf_addr(probe);
    pf_free(probe);
    if (probe < 0) {
        hle_record("pf-high-aligned-skip", "PASS", (uint32_t)probe, out, 11);
        return;
    }
    const uint32_t t = h + 0x100u;
    const uint32_t q = t & ~0xffffu;
    out[0] = t;
    const SceUID pad = pf_alloc(PF_HIGH, t - (q - 0x8000u), 0);
    const SceUID h1 = pf_alloc(PF_HIGH, 0x97000u, 0);
    const SceUID s1 = pf_alloc(PF_HIGH, PF_SPACER, 0);
    const SceUID h2 = pf_alloc(PF_HIGH, 0xc0000u, 0);
    const SceUID s2 = pf_alloc(PF_HIGH, PF_SPACER, 0);
    out[1] = pf_addr(pad);
    out[2] = pf_addr(h1);
    out[3] = pf_addr(s1);
    out[4] = pf_addr(h2);
    out[5] = pf_addr(s2);
    const int layout = pad >= 0 && h1 >= 0 && s1 >= 0 && h2 >= 0 && s2 >= 0 &&
                       out[1] == q - 0x8000u && out[2] == out[1] - 0x97000u &&
                       out[3] == out[2] - PF_SPACER && out[4] == out[3] - 0xc0000u &&
                       out[5] == out[4] - PF_SPACER;
    out[6] = layout ? 1u : 0u;
    pf_free(h1);
    pf_free(h2);
    if (layout) {
        pf_request(out, 7u, PF_HIGH_ALIGNED, 0x10000u);
        pf_request(out, 9u, PF_HIGH, 0u);
    }
    pf_free(s2);
    pf_free(s1);
    pf_free(pad);
    hle_record("pf-high-aligned-skip", "PASS", out[8], out, 11);
}

static void pf_run(void)
{
    pf_free_sizes("pf-free-start");
    pf_low_fit();
    pf_low_aligned_skip();
    pf_high_fit();
    pf_high_aligned_skip();
    pf_free_sizes("pf-free-end");
}
#endif /* KS_CASE_PARTITION_FRAG */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == KS_CASE_PARTITION_HIGH_FRAG
/* PSP-KERNEL-PARTITION-003: where High and HighAligned blocks go when two free ranges hold them.
   The user partition in the XMB context is already in several free ranges: the largest ("main")
   and smaller ones above it, whose sizes are not known in advance. This case finds them first:

   pf3-layout   E = the end of a High block of MaxFreeMemSize bytes (the main range's end; the
                block's address is its start L). St = the largest size, in steps of 0x100, of a
                High block that lands at or above E (binary search): the largest free range above
                main. F, a High block of St bytes, gives its address Tlo; with F held, S2 = the same
                search again (the next largest range above main, 0 when none). Words: total, max,
                L, E, St, Tlo, S2, layout (1 when St >= S2 + 0x400 and St >= 0x1000 and Tlo >= E).
   pf3-high-fit with F filling the St range, a High block A of sa = St - 0x100 bytes takes main's
                top [E - sa, E), and a spacer B of S2 + 0x100 bytes goes right below it; then A and F
                are freed. Free now: the St range above main, the hole A (sa < St bytes) at main's
                top, and main's rest below B; every other range above main is at most S2 bytes. A
                request of r bytes, S2 < r <= sa, each freed before the next: High, HighAligned at
                0x100, HighAligned at 0x10000. The highest range gives the St range, best fit the
                hole A. Words: sa, r, F, A, B, setup (1 when A is at E - sa and B right below it);
                uid and address of each request.
   pf3-high-aligned-skip  r2 = S2 + 0x100 bytes; AL = the smallest power of two >= 0x100 at which
                the St range cannot hold r2 aligned. HighAligned r2 at AL, at AL / 2, then High r2.
                Words: AL, r2; uid and address of each.
   pf3-free-start, pf3-free-end  the free sizes before and after; pf3-free-end is FAIL unless both
                equal pf3-free-start's (every block freed).
   Each search makes at most PF3_SEARCH_STEPS allocations, each freed at once.
   A row whose layout or setup word is 0 makes no request. */

#define PF3_PART 2
#define PF3_HIGH 1
#define PF3_HIGH_ALIGNED 4
#define PF3_WORDS 16u
#define PF3_SEARCH_STEPS 24u

struct pf3_layout {
    uint32_t e;
    uint32_t st;
    uint32_t tlo;
    uint32_t s2;
    int ok;
};

static void pf3_fill(uint32_t *out)
{
    for (unsigned i = 0; i < PF3_WORDS; i++) {
        out[i] = HLE_SENTINEL;
    }
}

static SceUID pf3_alloc(int type, SceSize size, uint32_t arg)
{
    return sceKernelAllocPartitionMemory(PF3_PART, "nkpf3", type, size, (void *)(uintptr_t)arg);
}

static uint32_t pf3_addr(SceUID uid)
{
    return uid < 0 ? HLE_SENTINEL : (uint32_t)(uintptr_t)sceKernelGetBlockHeadAddr(uid);
}

static void pf3_free(SceUID uid)
{
    if (uid >= 0) {
        (void)sceKernelFreePartitionMemory(uid);
    }
}

static void pf3_free_sizes(const char *case_id, uint32_t *out, const uint32_t *start)
{
    out[0] = (uint32_t)sceKernelMaxFreeMemSize();
    out[1] = (uint32_t)sceKernelTotalFreeMemSize();
    const int same = start == NULL || (out[0] == start[0] && out[1] == start[1]);
    hle_record(case_id, same ? "PASS" : "FAIL", out[0], out, 2);
}

static void pf3_request(uint32_t *out, unsigned i, int type, SceSize size, uint32_t align)
{
    const SceUID uid = pf3_alloc(type, size, align);
    out[i] = (uint32_t)uid;
    out[i + 1u] = pf3_addr(uid);
    pf3_free(uid);
}

/* 1 when a High block of `size` bytes lands at or above `e`. */
static int pf3_above(uint32_t size, uint32_t e)
{
    const SceUID uid = pf3_alloc(PF3_HIGH, size, 0);
    const int above = uid >= 0 && pf3_addr(uid) >= e;
    pf3_free(uid);
    return above;
}

/* The largest multiple of 0x100 below `limit` whose High block lands at or above `e`; 0 when even
   0x100 does not. */
static uint32_t pf3_search(uint32_t e, uint32_t limit)
{
    if (!pf3_above(0x100u, e)) {
        return 0u;
    }
    uint32_t lo = 1u;              /* in units of 0x100: lands above */
    uint32_t hi = limit >> 8;      /* does not (main is the only range holding `limit`) */
    for (unsigned step = 0; step < PF3_SEARCH_STEPS; step++) {
        if (hi - lo <= 1u) {
            break;
        }
        const uint32_t mid = lo + (hi - lo) / 2u;
        if (pf3_above(mid << 8, e)) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    return lo << 8;
}

static void pf3_read_layout(struct pf3_layout *l)
{
    uint32_t out[PF3_WORDS];
    pf3_fill(out);
    hle_step("pf3-layout");
    out[0] = (uint32_t)sceKernelTotalFreeMemSize();
    out[1] = (uint32_t)sceKernelMaxFreeMemSize();
    const uint32_t m = out[1] & ~0xffu;
    l->e = 0u;
    l->st = 0u;
    l->tlo = 0u;
    l->s2 = 0u;
    l->ok = 0;
    const SceUID x = m >= 0x10000u ? pf3_alloc(PF3_HIGH, m, 0) : -1;
    if (x >= 0) {
        out[2] = pf3_addr(x);
        l->e = out[2] + m;
        out[3] = l->e;
        pf3_free(x);
        l->st = pf3_search(l->e, m);
        out[4] = l->st;
        if (l->st != 0u) {
            const SceUID f = pf3_alloc(PF3_HIGH, l->st, 0);
            l->tlo = pf3_addr(f);
            out[5] = l->tlo;
            if (f >= 0) {
                l->s2 = pf3_search(l->e, m);
                out[6] = l->s2;
            }
            pf3_free(f);
        }
        l->ok = l->st >= 0x1000u && l->st >= l->s2 + 0x400u && l->tlo != HLE_SENTINEL && l->tlo >= l->e;
    }
    out[7] = l->ok ? 1u : 0u;
    hle_record("pf3-layout", "PASS", out[7], out, 8);
}

static void pf3_high_fit(const struct pf3_layout *l)
{
    uint32_t out[PF3_WORDS];
    pf3_fill(out);
    hle_step("pf3-high-fit");
    const uint32_t sa = l->st - 0x100u;
    const uint32_t r = (l->s2 + (sa - l->s2) / 2u + 0xffu) & ~0xffu;
    out[0] = sa;
    out[1] = r;
    if (l->ok && r > l->s2 && r <= sa) {
        const SceUID f = pf3_alloc(PF3_HIGH, l->st, 0);
        const SceUID a = pf3_alloc(PF3_HIGH, sa, 0);
        const SceUID b = pf3_alloc(PF3_HIGH, l->s2 + 0x100u, 0);
        out[2] = pf3_addr(f);
        out[3] = pf3_addr(a);
        out[4] = pf3_addr(b);
        const int ok = f >= 0 && a >= 0 && b >= 0 && out[2] == l->tlo && out[3] == l->e - sa &&
                       out[4] == out[3] - (l->s2 + 0x100u);
        out[5] = ok ? 1u : 0u;
        pf3_free(a);
        pf3_free(f);
        if (ok) {
            pf3_request(out, 6u, PF3_HIGH, r, 0u);
            pf3_request(out, 8u, PF3_HIGH_ALIGNED, r, 0x100u);
            pf3_request(out, 10u, PF3_HIGH_ALIGNED, r, 0x10000u);
        }
        pf3_free(b);
    }
    hle_record("pf3-high-fit", "PASS", out[5], out, 12);
}

static void pf3_high_aligned_skip(const struct pf3_layout *l)
{
    uint32_t out[PF3_WORDS];
    pf3_fill(out);
    hle_step("pf3-high-aligned-skip");
    const uint32_t r2 = l->s2 + 0x100u;
    const uint32_t thi = l->tlo + l->st;
    uint32_t al = 0x100u;
    for (unsigned step = 0; step < 15u; step++) {   /* at most 0x800000 */
        if (((thi - r2) & ~(al - 1u)) < l->tlo) {
            break;
        }
        al <<= 1;
    }
    out[0] = al;
    out[1] = r2;
    if (l->ok && r2 <= l->st && ((thi - r2) & ~(al - 1u)) < l->tlo && al >= 0x200u) {
        pf3_request(out, 2u, PF3_HIGH_ALIGNED, r2, al);
        pf3_request(out, 4u, PF3_HIGH_ALIGNED, r2, al >> 1);
        pf3_request(out, 6u, PF3_HIGH, r2, 0u);
    }
    hle_record("pf3-high-aligned-skip", "PASS", out[3], out, 8);
}

static void pf3_run(void)
{
    struct pf3_layout l;
    uint32_t start[2];
    uint32_t end[2];
    pf3_free_sizes("pf3-free-start", start, NULL);
    pf3_read_layout(&l);
    pf3_high_fit(&l);
    pf3_high_aligned_skip(&l);
    pf3_free_sizes("pf3-free-end", end, start);
}
#endif /* KS_CASE_PARTITION_HIGH_FRAG */

/* ------------------------------------------------------------------------- */
#if KS_WORD_BY_WORD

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

static inline uint32_t now_us(void)
{
    return (uint32_t)sceKernelGetSystemTimeLow();
}

#if KS_SDK6
/* What a late game does first. The version belongs to the running program and ends with it. PSPSDK has
   no stub for the 6.06 call, so the whole SysMemUserForUser block stands here (see the harness's). */
__asm__(
#ifndef NK_PROBE_MODULE_CALLS   /* there the harness's block has defined the macros */
    ".include \"pspimport.s\"\n"
#endif
    "IMPORT_START \"SysMemUserForUser\", 0x40000000\n"
    "IMPORT_FUNC \"SysMemUserForUser\", 0x237DBD4F, sceKernelAllocPartitionMemory\n"
    "IMPORT_FUNC \"SysMemUserForUser\", 0xB6D61D02, sceKernelFreePartitionMemory\n"
    "IMPORT_FUNC \"SysMemUserForUser\", 0x9D9A5BA1, sceKernelGetBlockHeadAddr\n"
    "IMPORT_FUNC \"SysMemUserForUser\", 0xA291F107, sceKernelMaxFreeMemSize\n"
    "IMPORT_FUNC \"SysMemUserForUser\", 0xFC114573, sceKernelGetCompiledSdkVersion\n"
    "IMPORT_FUNC \"SysMemUserForUser\", 0x358CA1BB, sceKernelSetCompiledSdkVersion606\n"
    ".text\n");
extern int sceKernelSetCompiledSdkVersion606(int version);

static void sdk6_declare(void)
{
    hle_step("sdk6-declare");
    put((uint32_t)sceKernelGetCompiledSdkVersion());
    const int rc = sceKernelSetCompiledSdkVersion606(0x06060010);
    put((uint32_t)sceKernelGetCompiledSdkVersion());
    emit("sdk6-declare", 2, (uint32_t)rc);
}
#endif /* KS_SDK6 */

#endif /* #6094 */

#if KS_THREAD_TIME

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

static int tt_run(void)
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

#endif /* KS_CASE_THREAD_TIME */

/* ------------------------------------------------------------------------- */
#if KS_MODULE_HELPER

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
   - hle-module-self-live (292, #5656, #2397): the helper ends itself in both ways while a second thread
     of its own sleeps, and what sceKernelSelfStopUnloadModule does with a status, with arguments and
     when module_stop refuses.
   - hle-unload-armed (246, #5333): the helper is unloaded while something it armed is still to come.
   Files: three small made-up ones on host0, removed again. */
#define MC_HELPER "host0:/hle_module_calls_helper.prx"
#define MC_PAST_RAM 0x0C000000u      /* behind the 64 MB of a PSP-3000 */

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
static inline void put_end(SceUID uid)
{
    uint32_t status;
    s_words[MC_W_SET_STOP_RESULT] = 0;
    s_words[MC_W_SET_STOP_DELAY] = 0;
    put(stop(uid, &status));
    put(status);
    put((uint32_t)sceKernelUnloadModule(uid));
}

static inline void put_words(unsigned first, unsigned count)
{
    for (unsigned i = 0; i < count; i++) {
        put(s_words[first + i]);
    }
}

/* ------------------------------------------------------------------------- */
#if KS_MODULE_CALLS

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

static int mc_run(void)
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

#endif /* KS_CASE_MODULE_CALLS */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == KS_CASE_MODULE_CALLS_EDGE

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

static int me_run(void)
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

#endif /* KS_CASE_MODULE_CALLS_EDGE */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == KS_CASE_MODULE_SELF_LIVE

/* The helper's thread ends its own module, while this thread waits for that thread's end. Every row has 27
   words: the uid, StartModule's return, the caller's thread, the second thread; the caller's thread's end
   (its exit status), the status word of sceKernelStopUnloadSelfModuleWithStatus, the word behind the call, 1 when
   the module's first word of code is still in memory; module_stop's ten words; the module by its address, and by its
   uid; the second thread: sceKernelReferThreadStatus, its status, its wait type, sceKernelTerminateDeleteThread;
   stop, its status and unload when the module is still there. result: what the call returned to its caller,
   the sentinel when it did not come back. */
static void ends_itself(const char *case_id, uint32_t thread, uint32_t exit_status, uint32_t arg_bytes, void *argp,
                        uint32_t stop_result)
{
    static int self_status;
    uint32_t status;
    fresh();
    self_status = (int)MC_SENTINEL;
    s_words[MC_W_SET_STOP_RESULT] = stop_result;
    s_block.thread = thread;
    s_block.self_exit = exit_status;
    s_block.self_args = arg_bytes;
    s_block.self_argp = argp;
    s_block.self_status = &self_status;
    const SceUID uid = load(case_id);
    if (uid < 0) {
        skip(case_id, 27, (uint32_t)uid);
        return;
    }
    hle_step(case_id);
    put((uint32_t)uid);
    put(start(uid, &status, NULL));     /* the helper's thread makes the call 50 ms after this */
    put(s_words[MC_W_THREAD]);
    put(s_words[MC_W_BESIDE]);
    const uint32_t anchor = s_words[MC_W_ANCHOR];
    const uint32_t code = anchor != MC_SENTINEL ? *(const volatile uint32_t *)(uintptr_t)anchor : 0u;
    SceUInt timeout = 1000000;
    put((int)s_words[MC_W_THREAD] >= 0
            ? (uint32_t)sceKernelWaitThreadEnd((SceUID)s_words[MC_W_THREAD], &timeout) : MC_SENTINEL);
    sceKernelDelayThread(100000);
    put((uint32_t)self_status);
    put(s_words[MC_W_SELF_AFTER]);
    put(anchor != MC_SENTINEL && *(const volatile uint32_t *)(uintptr_t)anchor == code ? 1u : 0u);
    put_words(MC_W_STOP, MC_W_ANCHOR - MC_W_STOP);
    const uint32_t left = by_address(anchor);
    put(left);
    put(query(uid));
    const SceUID beside = (SceUID)s_words[MC_W_BESIDE];
    if ((thread & MC_THREAD_BESIDE) != 0u && beside >= 0) {
        SceKernelThreadInfo info;
        memset(&info, 0, sizeof(info));
        info.size = sizeof(info);
        put((uint32_t)sceKernelReferThreadStatus(beside, &info));
        put((uint32_t)info.status);
        put((uint32_t)info.waitType);
        put((uint32_t)sceKernelTerminateDeleteThread(beside));
    } else {
        for (unsigned i = 0; i < 4u; i++) {
            put(MC_SENTINEL);
        }
    }
    if ((int)left >= 0) {   /* still there: stop it the usual way */
        put_end(uid);
    }
    emit(case_id, 27, s_words[MC_W_SELF_RETURN]);
}

static int ml_run(void)
{
    static uint32_t args[2] = {0x5E1F0077u, 0x5E1F0078u};
    ends_itself("ml-status-beside", MC_THREAD_STOPS_ITSELF | MC_THREAD_BESIDE, 0x11u, 0u, NULL, 0u);
    ends_itself("ml-self-0x12", MC_THREAD_SELF_STOPS, 0x12u, 0u, NULL, 0u);
    ends_itself("ml-self-minus-17", MC_THREAD_SELF_STOPS, 0xFFFFFFEFu, 0u, NULL, 0u);
    ends_itself("ml-self-args", MC_THREAD_SELF_STOPS, 0u, sizeof(args), args, 0u);
    ends_itself("ml-self-refused", MC_THREAD_SELF_STOPS, 0u, 0u, NULL, 1u);
    ends_itself("ml-self-result-0x44", MC_THREAD_SELF_STOPS, 0u, 0u, NULL, 0x44u);
    ends_itself("ml-self-beside", MC_THREAD_SELF_STOPS | MC_THREAD_BESIDE, 0u, 0u, NULL, 0u);
    /* The form boot 165 took without a fault (PSP-HLE-SELFSTOP-001): what does module_stop get? Last. */
    ends_itself("ml-self-argp-past-ram", MC_THREAD_SELF_STOPS, 0u, 4u, (void *)MC_PAST_RAM, 0u);
    return 1;
}

#endif /* KS_CASE_MODULE_SELF_LIVE */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == KS_CASE_UNLOAD_ARMED

/* The helper's module_start arms one alarm, timer or VBLANK handler; then the module is stopped and unloaded
   before the handler is due. In the -own rows the handler lies in the module's code. There the probe takes the
   freed memory at once and lets the handler run only while its words are still what they were (a VBLANK handler
   stays disabled until then); a row whose module took too long to go in the rows before is SKIP. No file call
   stands between the start and the handler's end.
   result: how often the handler ran, 250 ms after the unload. out: StartModule's return and its status word;
   what arming returned (alarm: SetAlarm; timer: CreateVTimer, SetVTimerHandler, StartVTimer; VBLANK: Register,
   Enable), the object; us from arming to the stop; stop, its status word, unload; us from arming until the
   module was gone; the module by its code's address; the block that holds the freed memory, 1 when the code is
   unchanged there; the count at that moment; the object then (three words: Refer's return, the alarm's time
   after arming or whether the timer runs, handler | argument << 1 when they are the ones given); Enable after
   the unload; us from arming to the first run (the probe's handler only); Refer's return 250 ms later;
   CancelAlarm, or StopVTimer and DeleteVTimer, or Disable and Release; the count 50 ms after that. */
#define UA_WORDS 25u
#define UA_DUE_US 150000u
#define UA_GONE_US 60000u

static McArm s_arm;
static volatile uint32_t s_ua_count, s_ua_first;
static uint32_t s_ua_slowest;

static void ua_hit(void *common)
{
    volatile uint32_t *count = (volatile uint32_t *)common;
    if (*count == 0u) {
        s_ua_first = now_us();
    }
    *count = *count + 1u;
}

static SceUInt ua_alarm(void *common)
{
    ua_hit(common);
    return 0;
}

static SceUInt ua_vtimer(SceUID uid, SceKernelSysClock *base, SceKernelSysClock *current, void *common)
{
    (void)uid;
    (void)base;
    (void)current;
    ua_hit(common);
    return 0;
}

static int ua_vblank(int no, void *common)
{
    (void)no;
    ua_hit(common);
    return -1;
}

static void ua_refer(uint32_t kind, const void *handler)
{
    if (kind == MC_ARM_ALARM) {
        SceKernelAlarmInfo info;
        memset(&info, 0, sizeof(info));
        info.size = sizeof(info);
        put((uint32_t)sceKernelReferAlarmStatus((SceUID)s_arm.object, &info));
        put(info.schedule.low - s_arm.armed_at);
        put(((const void *)info.handler == handler ? 1u : 0u) | (info.common == s_arm.count ? 2u : 0u));
    } else if (kind == MC_ARM_VTIMER) {
        SceKernelVTimerInfo info;
        memset(&info, 0, sizeof(info));
        info.size = sizeof(info);
        put((uint32_t)sceKernelReferVTimerStatus((SceUID)s_arm.object, &info));
        put((uint32_t)info.active);
        put(((const void *)info.handler == handler ? 1u : 0u) | (info.common == s_arm.count ? 2u : 0u));
    } else {
        for (unsigned i = 0; i < 3u; i++) {
            put(MC_SENTINEL);
        }
    }
}

/* End whatever is armed. */
static void ua_end(uint32_t kind, uint32_t rc[2])
{
    const SceUID object = (SceUID)s_arm.object;
    rc[0] = rc[1] = MC_SENTINEL;
    if (kind == MC_ARM_ALARM) {
        rc[0] = (uint32_t)sceKernelCancelAlarm(object);
    } else if (kind == MC_ARM_VTIMER) {
        rc[0] = (uint32_t)sceKernelStopVTimer(object);
        rc[1] = (uint32_t)sceKernelDeleteVTimer(object);
    } else if (s_arm.object < MC_VBLANK_SUBS) {
        rc[0] = (uint32_t)sceKernelDisableSubIntr(PSP_VBLANK_INT, object);
        rc[1] = (uint32_t)sceKernelReleaseSubIntrHandler(PSP_VBLANK_INT, object);
    }
}

static void armed(const char *case_id, uint32_t kind, int own, uint32_t start_result)
{
    static uint32_t code[32];
    uint32_t status, ended[2], ended_early = 0u;
    if (own && s_ua_slowest > UA_GONE_US) {
        skip(case_id, UA_WORDS, s_ua_slowest);
        return;
    }
    fresh();
    memset(&s_arm, 0, sizeof(s_arm));
    s_ua_count = 0u;
    s_ua_first = 0u;
    s_arm.due_us = UA_DUE_US;
    s_arm.handler = own ? NULL : kind == MC_ARM_ALARM ? (void *)&ua_alarm
                                : kind == MC_ARM_VTIMER ? (void *)&ua_vtimer : (void *)&ua_vblank;
    s_arm.count = (uint32_t *)(uintptr_t)&s_ua_count;
    s_arm.object = s_arm.rc[0] = s_arm.rc[1] = s_arm.rc[2] = MC_SENTINEL;
    s_block.thread = kind;
    s_block.self_argp = &s_arm;
    s_block.start_result = start_result;
    const SceUID uid = load(case_id);
    if (uid < 0 || query(uid) != 0u) {
        if (uid >= 0) {
            sceKernelUnloadModule(uid);
        }
        skip(case_id, UA_WORDS, (uint32_t)uid);
        return;
    }
    const uint32_t base = s_info.text_addr;
    const uint32_t size = (s_info.text_size + s_info.data_size + s_info.bss_size + 255u) & ~255u;
    hle_step(case_id);

    put(start(uid, &status, NULL));
    put(status);
    put(s_arm.rc[0]);
    put(s_arm.rc[1]);
    put(s_arm.rc[2]);
    put(s_arm.object);
    const uint32_t *const words = (const uint32_t *)(uintptr_t)s_arm.code;
    const unsigned count = s_arm.code_words <= sizeof(code) / sizeof(code[0]) ? s_arm.code_words : 0u;
    const void *handler = own ? (const void *)(words + (kind == MC_ARM_ALARM ? 0u : kind == MC_ARM_VTIMER ? 6u : 12u))
                              : (const void *)s_arm.handler;
    if (own) {
        memcpy(code, words, count * sizeof(code[0]));
        if (kind == MC_ARM_VBLANK && s_arm.object < MC_VBLANK_SUBS) {
            sceKernelDisableSubIntr(PSP_VBLANK_INT, (int)s_arm.object);
            s_ua_count = 0u;
        }
    }
    put(now_us() - s_arm.armed_at);
    put(stop(uid, &status));
    put(status);
    put((uint32_t)sceKernelUnloadModule(uid));
    SceUID hold = (SceUID)MC_SENTINEL;
    uint32_t intact = MC_SENTINEL;
    if (own) {
        hold = sceKernelAllocPartitionMemory(PSP_MEMORY_PARTITION_USER, "nk_ua_hold", PSP_SMEM_Addr, size,
                                             (void *)(uintptr_t)base);
        intact = hold >= 0 && count != 0u && memcmp(code, words, count * sizeof(code[0])) == 0 ? 1u : 0u;
        if (intact == 0u) {
            ua_end(kind, ended);
            ended_early = 1u;
        }
    }
    const uint32_t count_gone = s_ua_count;
    const uint32_t gone = now_us() - s_arm.armed_at;
    if (gone > s_ua_slowest) {
        s_ua_slowest = gone;
    }
    put(gone);
    put(by_address(s_words[MC_W_ANCHOR]));
    put((uint32_t)hold);
    put(intact);
    put(count_gone);
    ua_refer(kind, handler);
    put(own && kind == MC_ARM_VBLANK && intact == 1u && s_arm.object < MC_VBLANK_SUBS
            ? (uint32_t)sceKernelEnableSubIntr(PSP_VBLANK_INT, (int)s_arm.object) : MC_SENTINEL);
    sceKernelDelayThread(250000);
    const uint32_t ran = s_ua_count;
    put(s_ua_first != 0u ? s_ua_first - s_arm.armed_at : MC_SENTINEL);
    const unsigned at = s_n;
    ua_refer(kind, handler);
    s_n = at + 1u;      /* only what Refer returned */
    if (ended_early == 0u) {
        ua_end(kind, ended);
    }
    put(ended[0]);
    put(ended[1]);
    sceKernelDelayThread(50000);
    put(s_ua_count);
    if (own && hold >= 0) {
        sceKernelFreePartitionMemory(hold);
    }
    emit(case_id, UA_WORDS, ran);
}

static int ua_run(void)
{
    armed("ua-alarm", MC_ARM_ALARM, 0, 0u);
    armed("ua-timer", MC_ARM_VTIMER, 0, 0u);
    armed("ua-vblank", MC_ARM_VBLANK, 0, 0u);
    armed("ua-alarm-start-refused", MC_ARM_ALARM, 0, 1u);   /* module_start returns 1: the module goes by itself */
    armed("ua-alarm-own", MC_ARM_ALARM, 1, 0u);
    armed("ua-timer-own", MC_ARM_VTIMER, 1, 0u);
    armed("ua-vblank-own", MC_ARM_VBLANK, 1, 0u);
    return 1;
}

#endif /* KS_CASE_UNLOAD_ARMED */

#endif /* KS_MODULE_HELPER */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == KS_CASE_RTC_CALLBACK

/* #5334, hle-rtc-callback (247): sceRtcRegisterCallback and sceRtcUnregisterCallback with callbacks of our own.
   Only the calls and the state of the callback are looked at: no alarm is set, the clock is not changed, and every
   notification here is the probe's own sceKernelNotifyCallback. Every callback is taken out again and deleted.
   PSPSDK has no stub for these four, so the block stands here. */
__asm__(
    ".include \"pspimport.s\"\n"
    "IMPORT_START \"sceRtc\", 0x40010000\n"
    "IMPORT_FUNC \"sceRtc\", 0xFB3B18CD, sceRtcRegisterCallback\n"
    "IMPORT_FUNC \"sceRtc\", 0x6A676D2D, sceRtcUnregisterCallback\n"
    "IMPORT_FUNC \"sceRtc\", 0x81FCDA34, sceRtcIsAlarmed\n"
    "IMPORT_FUNC \"sceRtc\", 0xC2DDBEB5, sceRtcGetAlarmTick\n"
    ".text\n");
/* A second argument, always given, in case the calls take one as scePowerRegisterCallback does. */
extern int sceRtcRegisterCallback(int first, int second);
extern int sceRtcUnregisterCallback(int first, int second);
extern int sceRtcIsAlarmed(void);
extern int sceRtcGetAlarmTick(uint64_t *tick);

static volatile uint32_t s_rc_seen[4];

static int rc_function(int count, int arg, void *common)
{
    s_rc_seen[0] = s_rc_seen[0] + 1u;
    s_rc_seen[1] = (uint32_t)count;
    s_rc_seen[2] = (uint32_t)arg;
    s_rc_seen[3] = (uint32_t)(uintptr_t)common;
    return 0;
}

static SceUID rc_make(void)
{
    return sceKernelCreateCallback("nk_rc", rc_function, (void *)0x5E1F0031);
}

static uint32_t rc_in(int uid)
{
    return (uint32_t)sceRtcRegisterCallback(uid, 0);
}

static uint32_t rc_out(int uid)
{
    return (uint32_t)sceRtcUnregisterCallback(uid, 0);
}

/* Four words: Refer's return, 1 when the callback is this thread's, the count and the last argument. */
static void rc_refer(SceUID uid)
{
    SceKernelCallbackInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    put((uint32_t)sceKernelReferCallbackStatus(uid, &info));
    put(info.threadId == sceKernelGetThreadId() ? 1u : 0u);
    put((uint32_t)info.notifyCount);
    put((uint32_t)info.notifyArg);
}

/* Five words: sceKernelCheckCallback's return, how often the function ran, and what it was given last. */
static void rc_check(void)
{
    for (unsigned i = 0; i < 4u; i++) {
        s_rc_seen[i] = i == 0u ? 0u : HLE_SENTINEL;
    }
    put((uint32_t)sceKernelCheckCallback());
    for (unsigned i = 0; i < 4u; i++) {
        put(s_rc_seen[i]);
    }
}

static volatile SceUID s_rc_other;

static int rc_thread(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    s_rc_other = rc_make();
    sceKernelDelayThread(150000);
    return sceKernelExitDeleteThread(0);
}

static int rc_run(void)
{
    /* An import nobody answers has another second word than the clock's other calls. */
    hle_step("rc-stubs");
    static const void *const stubs[] = {(const void *)&sceRtcRegisterCallback, (const void *)&sceRtcUnregisterCallback,
                                        (const void *)&sceRtcIsAlarmed, (const void *)&sceRtcGetAlarmTick};
    for (unsigned i = 0; i < 4u; i++) {
        put(((const volatile uint32_t *)stubs[i])[0]);
        put(((const volatile uint32_t *)stubs[i])[1]);
    }
    emit("rc-stubs", 8, 4u);

    hle_step("rc-alarm-state");
    static uint64_t tick __attribute__((aligned(16)));
    tick = 0xA5A5A5A5A5A5A5A5ull;
    put((uint32_t)sceRtcGetAlarmTick(&tick));
    put(tick == 0u ? 0u : tick == 0xA5A5A5A5A5A5A5A5ull ? HLE_SENTINEL : 1u);   /* none, not written, a time */
    emit("rc-alarm-state", 2, (uint32_t)sceRtcIsAlarmed());

    SceUID cb[4];
    for (unsigned i = 0; i < 4u; i++) {
        cb[i] = rc_make();
    }
    if (cb[0] < 0 || cb[1] < 0 || cb[2] < 0 || cb[3] < 0) {
        skip("rc-register", 14, (uint32_t)cb[0]);
        return 0;
    }

    hle_step("rc-unregister-unknown");
    emit("rc-unregister-unknown", 0, rc_out(cb[0]));

    /* In, in again, out, out again, in, out. */
    hle_step("rc-register");
    const uint32_t first = rc_in(cb[0]);
    rc_refer(cb[0]);
    put(rc_in(cb[0]));
    put(rc_out(cb[0]));
    put(rc_out(cb[0]));
    put(rc_in(cb[0]));
    put(rc_out(cb[0]));
    put(rc_out(cb[0]));
    rc_refer(cb[0]);
    emit("rc-register", 14, first);

    /* In case the callback is the second argument. */
    hle_step("rc-slot-form");
    const uint32_t slot = (uint32_t)sceRtcRegisterCallback(0, cb[0]);
    put((uint32_t)sceRtcUnregisterCallback(0, cb[0]));
    put((uint32_t)sceRtcRegisterCallback(-1, cb[0]));
    put((uint32_t)sceRtcUnregisterCallback(-1, cb[0]));
    put((uint32_t)sceRtcRegisterCallback(1, cb[0]));
    put((uint32_t)sceRtcUnregisterCallback(1, cb[0]));
    emit("rc-slot-form", 5, slot);

    hle_step("rc-four");
    const uint32_t zero = rc_in(cb[0]);
    put(rc_in(cb[1]));
    put(rc_in(cb[2]));
    put(rc_in(cb[3]));
    put(rc_out(cb[1]));
    put(rc_out(cb[0]));
    put(rc_out(cb[3]));
    put(rc_out(cb[2]));
    put(rc_out(cb[0]));
    emit("rc-four", 8, zero);

    /* A notification that waits: does taking the callback out drop it? */
    hle_step("rc-pending");
    put(rc_in(cb[0]));
    put((uint32_t)sceKernelNotifyCallback(cb[0], 0x5150));
    put((uint32_t)sceKernelGetCallbackCount(cb[0]));
    const uint32_t out = rc_out(cb[0]);
    put((uint32_t)sceKernelGetCallbackCount(cb[0]));
    rc_refer(cb[0]);
    rc_check();
    put((uint32_t)sceKernelGetCallbackCount(cb[0]));
    emit("rc-pending", 14, out);

    hle_step("rc-pending-twice");
    put(rc_in(cb[0]));
    put((uint32_t)sceKernelNotifyCallback(cb[0], 0x5151));
    put(rc_out(cb[0]));
    put(rc_in(cb[0]));
    put((uint32_t)sceKernelGetCallbackCount(cb[0]));
    put((uint32_t)sceKernelNotifyCallback(cb[0], 0x5152));
    const uint32_t again = rc_out(cb[0]);
    rc_check();
    emit("rc-pending-twice", 11, again);

    hle_step("rc-wrong-object");
    const SceUID sema = sceKernelCreateSema("nk_rc", 0, 1, 1, NULL);
    const uint32_t wrong = rc_in(sema);
    put(rc_out(sema));
    put(rc_in(sceKernelGetThreadId()));
    put(rc_out(sceKernelGetThreadId()));
    put(rc_in(0));
    put(rc_out(0));
    put(rc_in(-1));
    put(rc_out(-1));
    sceKernelDeleteSema(sema);
    emit("rc-wrong-object", 7, wrong);

    /* Another thread's callback, while the thread waits and after it is gone. */
    hle_step("rc-other-thread");
    s_rc_other = -1;
    const SceUID tid = sceKernelCreateThread("nk_rc", rc_thread, 0x18, 0x1000, PSP_THREAD_ATTR_USER, NULL);
    uint32_t other = HLE_SENTINEL;
    if (tid >= 0 && sceKernelStartThread(tid, 0, NULL) >= 0) {
        sceKernelDelayThread(20000);
        const SceUID theirs = s_rc_other;
        other = rc_in(theirs);
        rc_refer(theirs);
        put(rc_out(theirs));
        put(rc_in(theirs));
        SceUInt timeout = 500000;
        put((uint32_t)sceKernelWaitThreadEnd(tid, &timeout));
        sceKernelDelayThread(20000);
        rc_refer(theirs);
        put(rc_out(theirs));
        put(rc_in(theirs));
        put(rc_out(theirs));
        put(rc_in(cb[1]));
        put(rc_out(cb[1]));
    }
    emit("rc-other-thread", 16, other);

    /* A callback that is deleted while it is registered. */
    hle_step("rc-deleted");
    const uint32_t in = rc_in(cb[2]);
    put((uint32_t)sceKernelDeleteCallback(cb[2]));
    put(rc_in(cb[2]));
    put(rc_out(cb[2]));
    put(rc_out(cb[2]));
    put(rc_in(cb[3]));
    put(rc_out(cb[3]));
    emit("rc-deleted", 6, in);

    sceKernelDeleteCallback(cb[0]);
    sceKernelDeleteCallback(cb[1]);
    sceKernelDeleteCallback(cb[3]);
    return 1;
}

#endif /* KS_CASE_RTC_CALLBACK */

static int hle_run(void)
{
#if KS_SDK6
    sdk6_declare();
#endif
#if KS_THREAD_TIME
    return tt_run();
#elif KS_MODULE_CALLS
    return mc_run();
#elif PSP_ORACLE_CASE == KS_CASE_MODULE_CALLS_EDGE
    return me_run();
#elif PSP_ORACLE_CASE == KS_CASE_MODULE_SELF_LIVE
    return ml_run();
#elif PSP_ORACLE_CASE == KS_CASE_UNLOAD_ARMED
    return ua_run();
#elif PSP_ORACLE_CASE == KS_CASE_RTC_CALLBACK
    return rc_run();
#elif PSP_ORACLE_CASE == KS_CASE_IO_EOF
    ke_io();
    return 1;
#elif PSP_ORACLE_CASE == KS_CASE_IO_UMD_EOF
    ku_io();
    return 1;
#elif PSP_ORACLE_CASE == KS_CASE_SAFE_SCALAR
    ss_rtc();
    ss_tmid();
    ss_tls();
    return 1;
#elif PSP_ORACLE_CASE == KS_CASE_RTC_ZERO
    rtc_zero();
    return 1;
#elif PSP_ORACLE_CASE == KS_CASE_PARTITION_PLACE
    pp_run();
    return 1;
#elif PSP_ORACLE_CASE == KS_CASE_PARTITION_FRAG
    pf_run();
    return 1;
#elif PSP_ORACLE_CASE == KS_CASE_PARTITION_HIGH_FRAG
    pf3_run();
    return 1;
#else
    ks_subintr_order();
    ks_ctrl_empty_read();
    ks_ctrl_short_read();
    ks_ctrl_peek_count();
    ks_ctrl_modes();
    ks_ctrl_cycle();
    ks_vmem_type("vmem-trylock-type-1", 0, 1);
    ks_vmem_type("vmem-trylock-type-2", 0, 2);
    ks_vmem_type("vmem-trylock-type-m1", 0, -1);
    ks_vmem_type("vmem-lock-type-1", 1, 1);
    ks_vmem_alloc();
    ks_io();
    ks_wlan();
    return 1;
#endif
}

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
