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

#define HLE_CASE_FONT_FAULTS 251
#if PSP_ORACLE_CASE == HLE_CASE_FONT_FAULTS
#error "Never build hle-font-faults (251). It hung a PSP-3000 until a power cycle."
#endif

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
#define HLE_CASE_IO_NAMES 212
#define HLE_CASE_NICKNAME_LIMIT 164
#define HLE_CASE_MPEG_LIFECYCLE 260
#define HLE_CASE_PSMF_PLAYER 261
#define HLE_CASE_MPEG_YCBCR 262
#define HLE_CASE_MPEG_FEED 263
#define HLE_CASE_MPEG_CSC16 305
#define HLE_CASE_MPEG_REST 301
#define HLE_CASE_NET_ARGS 230
#define HLE_CASE_USER_MISC 231
#define HLE_CASE_UTILITY_ARGS 232
#define HLE_CASE_IMPOSE_LANGUAGE 233
#define HLE_CASE_UTILITY_BUSY 234
#define HLE_CASE_LIBC_POINTERS 236
#define HLE_CASE_ASYNC_POOLS 291
#define HLE_CASE_FONT_CALLS 250
#define HLE_CASE_FIRST_CALLS 348
#define HLE_CASE_NET_TEARDOWN 349
#define HLE_CASE_DISC_STAT 350
#define HLE_CASE_SOUND_CODECS 351
#define HLE_CASE_MPEG_SIZES 352
#define HLE_CASE_SAVEDATA_CODES 353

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
#elif PSP_ORACLE_CASE == HLE_CASE_IO_NAMES
#define HLE_CAMPAIGN_ID "hle-io-names"
#define HLE_TEST_ID "PSP-HLE-IO-NAMES-001"
#define HLE_LOG "host0:/hle_io_names_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_FONT_CALLS
#define HLE_CAMPAIGN_ID "hle-font-calls"
#define HLE_TEST_ID "PSP-HLE-FONT-CALLS-001"
#define HLE_LOG "host0:/hle_font_calls_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_FONT_FAULTS
#define HLE_CAMPAIGN_ID "hle-font-faults"
#define HLE_TEST_ID "PSP-HLE-FONT-CALLS-002"
#define HLE_LOG "host0:/hle_font_faults_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_NICKNAME_LIMIT
#define HLE_CAMPAIGN_ID "hle-nickname-limit"
#define HLE_TEST_ID "PSP-HLE-NICKNAME-001"
#define HLE_LOG "host0:/hle_nickname_limit_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_MPEG_LIFECYCLE
#define HLE_CAMPAIGN_ID "hle-mpeg-lifecycle"
#define HLE_TEST_ID "PSP-HLE-MPEG-LIFECYCLE-001"
#define HLE_LOG "host0:/hle_mpeg_lifecycle_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_PSMF_PLAYER
#define HLE_CAMPAIGN_ID "hle-psmf-player"
#define HLE_TEST_ID "PSP-HLE-PSMF-PLAYER-001"
#define HLE_LOG "host0:/hle_psmf_player_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_MPEG_YCBCR
#define HLE_CAMPAIGN_ID "hle-mpeg-ycbcr"
#define HLE_TEST_ID "PSP-MPEG-YCBCR-001"
#define HLE_LOG "host0:/hle_mpeg_ycbcr_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_MPEG_FEED
#define HLE_CAMPAIGN_ID "hle-mpeg-feed"
#define HLE_TEST_ID "PSP-MPEG-FEED-001"
#define HLE_LOG "host0:/hle_mpeg_feed_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_MPEG_CSC16
#define HLE_CAMPAIGN_ID "hle-mpeg-csc16"
#define HLE_TEST_ID "PSP-MPEG-CSC16-001"
#define HLE_LOG "host0:/hle_mpeg_csc16_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_MPEG_REST
#define HLE_CAMPAIGN_ID "hle-mpeg-rest"
#define HLE_TEST_ID "PSP-MPEG-REST-001"
#define HLE_LOG "host0:/hle_mpeg_rest_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_NET_ARGS
#define HLE_CAMPAIGN_ID "hle-net-args"
#define HLE_TEST_ID "PSP-HLE-NET-ARGS-001"
#define HLE_LOG "host0:/hle_net_args_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_USER_MISC
#define HLE_CAMPAIGN_ID "hle-user-misc"
#define HLE_TEST_ID "PSP-HLE-USER-MISC-001"
#define HLE_LOG "host0:/hle_user_misc_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_UTILITY_ARGS
#define HLE_CAMPAIGN_ID "hle-utility-args"
#define HLE_TEST_ID "PSP-HLE-UTILITY-ARGS-001"
#define HLE_LOG "host0:/hle_utility_args_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_IMPOSE_LANGUAGE
#define HLE_CAMPAIGN_ID "hle-impose-language"
#define HLE_TEST_ID "PSP-HLE-IMPOSE-LANG-001"
#define HLE_LOG "host0:/hle_impose_language_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_UTILITY_BUSY
#define HLE_CAMPAIGN_ID "hle-utility-busy"
#define HLE_TEST_ID "PSP-HLE-UTILITY-BUSY-001"
#define HLE_LOG "host0:/hle_utility_busy_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_LIBC_POINTERS
#define HLE_CAMPAIGN_ID "hle-libc-pointers"
#define HLE_TEST_ID "PSP-HLE-LIBC-PTR-001"
#define HLE_LOG "host0:/hle_libc_pointers_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_ASYNC_POOLS
#define HLE_CAMPAIGN_ID "hle-async-pools"
#define HLE_TEST_ID "PSP-HLE-ASYNC-POOLS-001"
#define HLE_LOG "host0:/hle_async_pools_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_FIRST_CALLS
#define HLE_CAMPAIGN_ID "hle-first-calls"
#define HLE_TEST_ID "PSP-HLE-FIRST-CALLS-001"
#define HLE_LOG "host0:/hle_first_calls_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_NET_TEARDOWN
#define HLE_CAMPAIGN_ID "hle-net-teardown"
#define HLE_TEST_ID "PSP-HLE-NET-TEARDOWN-001"
#define HLE_LOG "host0:/hle_net_teardown_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_DISC_STAT
#define HLE_CAMPAIGN_ID "hle-disc-stat"
#define HLE_TEST_ID "PSP-HLE-DISC-STAT-001"
#define HLE_LOG "host0:/hle_disc_stat_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_SOUND_CODECS
#define HLE_CAMPAIGN_ID "hle-sound-codecs"
#define HLE_TEST_ID "PSP-HLE-SOUND-CODECS-001"
#define HLE_LOG "host0:/hle_sound_codecs_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_MPEG_SIZES
#define HLE_CAMPAIGN_ID "hle-mpeg-sizes"
#define HLE_TEST_ID "PSP-HLE-MPEG-SIZES-001"
#define HLE_LOG "host0:/hle_mpeg_sizes_log.txt"
#elif PSP_ORACLE_CASE == HLE_CASE_SAVEDATA_CODES
#define HLE_CAMPAIGN_ID "hle-savedata-codes"
#define HLE_TEST_ID "PSP-HLE-SAVEDATA-CODES-001"
#define HLE_LOG "host0:/hle_savedata_codes_log.txt"
#elif defined(HLE_PENDING)
/* The Makefile supplies the case, test and host0 log names. */
#else
#error probe_hle_measure.c has no family for this PSP_ORACLE_CASE
#endif
#define HLE_DONE_ID HLE_CAMPAIGN_ID "-done"

#define HLE_SENTINEL 0xA5A5A5A5u
/* The same value as text, for the assembly wrappers (HLE_PFV_WRAPPER). */
#define HLE_SENTINEL_HEX "0xA5A5A5A5"
#if PSP_ORACLE_CASE == HLE_CASE_MPEG_SIZES
#define HLE_MAX_WORDS 66u
#else
#define HLE_MAX_WORDS 24u
#endif
#define HLE_POLL_ITERATIONS 200u
#define HLE_POLL_DELAY_US 10000u
#define HLE_DELAY_US 20000u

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
    if (main_thread < 0 || s_hle_restart_needed) {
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
    /* A worker that comes back after the unsafe stop begins no unload. */
    clear = clear && !s_pdp_net_inited;
    if (clear && s_pdp_adhoc_loaded && !s_hle_restart_needed) {
        hle_step("pdp-unload-adhoc");
        w[7] = (uint32_t)sceUtilityUnloadNetModule(PSP_NET_MODULE_ADHOC);
        if ((int)w[7] >= 0) {
            s_pdp_adhoc_loaded = 0;
        }
    }
    clear = clear && !s_pdp_adhoc_loaded;
    if (clear && s_pdp_common_loaded && !s_hle_restart_needed) {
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
   The shared module_stop refuses (returns 1), also when it was already waiting for main, which
   names the stop and parks for good without a completion line. */
static void hle_pdp_unsafe_stop(const char *line)
{
    hle_need_restart(line);
    hle_park_until_stop();
}

static int hle_run(void)
{
    uint32_t dog[4];
    const int measured = hle_pdp_run_worker("nk_pdp_measure", hle_pdp_measure_thread,
                                            HLE_PDP_MEASURE_WAIT_US, &dog[0]);
    if (measured < 0) {
        hle_pdp_unsafe_stop(HLE_STEP_LINE("pdp-unsafe-measure-worker"));
        return 0;
    }
    hle_pdp_skip_to(HLE_PDP_MEASURE_ROWS, measured ? HLE_PDP_SKIP_SETUP : HLE_PDP_SKIP_WATCHDOG);
    hle_pdp_flush(0u);
    const int torn_down = hle_pdp_run_worker("nk_pdp_teardown", hle_pdp_teardown_thread,
                                             HLE_PDP_TEARDOWN_WAIT_US, &dog[2]);
    if (torn_down < 0) {
        hle_pdp_unsafe_stop(HLE_STEP_LINE("pdp-unsafe-teardown-worker"));
        return 0;
    }
    hle_pdp_skip_to((uint32_t)HLE_PDP_ROWS - 1u, HLE_PDP_SKIP_WATCHDOG);
    const int ok = measured && torn_down && s_pdp_clean;
    hle_pdp_row(ok ? "PASS" : "FAIL", dog[0] | dog[2], dog);
    hle_pdp_flush(HLE_PDP_MEASURE_ROWS);
    /* A handler still registered, or perhaps registered (its id never stored), while the control
       library runs is a callback into this module. */
    if ((s_pdp_handler_id >= 0 || s_pdp_handler_pending) && s_pdp_ctl_inited) {
        hle_pdp_unsafe_stop(HLE_STEP_LINE("pdp-unsafe-handler"));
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
     and the matrix calls below. After HLE_UD_CANCEL_POLLS polls in RUNNING or
     HLE_UD_INIT_CANCEL_POLLS polls in INIT the probe tries ShutdownStart. The poll
     count is bounded, but a call can hang.
   - The probe joins, creates and scans for no network and writes no setting or profile (a
     RUNNING game sharing dialog may still use the radio on its own): netconf runs action 0
     (connect to an access point) with hotspot 0 and wifisp 0 and is never answered, so it can
     only be cancelled. The only net calls are the module load/unload pair and each net
     library's Init and Term (the Makefile pins every net library to exactly that pair). No apctl
     connect, ad hoc connect, create or join, scan or registry call is made or linked.
   - Game sharing shares HLE_UD_GS_DATA_BYTES of project-written pattern bytes in memory mode
     (no file, no game data) under a synthetic ad hoc product code.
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
   owner power-cycled the console. On boot 206 the gamedata install dialog did the same.
   On boot 211 Game Sharing returned 0x80110001 for ShutdownStart while RUNNING and stayed
   RUNNING (capture only). A stuck dialog makes every later dialog cell SKIP 5, so case 166
   never reached netconf that time. Cases 161 and 166 still call ShutdownStart on a RUNNING
   netconf dialog. On boot 276 (early case 189) that call never returned and the PSP
   powered itself off. (No record was lost on boot 204 or 206: each stream was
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
     90 s, the attended window), Update(1) on every RUNNING poll, the one ShutdownStart at
     FINISHED, and nothing else, until the status is NONE again. A run
     still not at NONE when the window ends is recorded as stuck (outcome 1) and makes COMPLETE
     report FAIL. Stuck in RUNNING it gets no ShutdownStart, because on boot 276 that call never
     returned; stuck in another status it gets one more. Either way that boot then needs a power cycle.
   - <t>-attended-shutdown (20 words; result the run's ShutdownStart calls): the first
     ShutdownStart made in each status, NONE, INIT, RUNNING, FINISHED, SHUTDOWN in that order,
     four words each: its return, its vblank, GetStatus just before it and GetStatus just after
     it (all four HLE_SENTINEL when none was made in that status). The probe makes the FINISHED
     one, one on the first SHUTDOWN poll, one on the poll that finds NONE again, and one in INIT
     only when the window ends there. It makes none in RUNNING since boot 276
     (HLE_UD_ATTEND_RUN_PROBE below), where that call never returned. A step marker precedes each,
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
/* The RUNNING poll that would get a ShutdownStart while the dialog is RUNNING. 0: none. On a PSP-3000
   (2026-12-01, boot 276, game context) netconf's at poll 30 never returned and the console powered
   itself off, so the attended runs no longer make that call.
   Still missing here before another attended run: a frame. A dialog draws only on top of one that the
   program scans out, and standalone PSPLink scans none out, so on boot 276 it ran behind a black
   screen. The runs of boots 278, 280 and 286 drew one (branch oracle/psp-night-20261130, 52732dfa8,
   288ab7a0e); that code waits for the GE without a bound, so it is not taken over as it is. */
#define HLE_UD_ATTEND_RUN_PROBE 0u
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
   is back at NONE. Update(1) while RUNNING; ShutdownStart at FINISHED, on the first SHUTDOWN poll
   and at NONE again, never in RUNNING. Only the person at the console ends a RUNNING dialog. */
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
            if (HLE_UD_ATTEND_RUN_PROBE != 0u && running == HLE_UD_ATTEND_RUN_PROBE && !r->accepted) {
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
    /* The window ended with the dialog still up, and the run is recorded as stuck. A RUNNING dialog
       gets no ShutdownStart: on boot 276 that call never returned. */
    if (r->last != HLE_UD_STATUS_RUNNING) {
        hle_ud_attend_shutdown(r, r->last);
    }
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
#if PSP_ORACLE_CASE == HLE_CASE_IO_NAMES

/* PSP-HLE-IO-NAMES-001 (#5619, #5620, #5621, #5622): what sceIoRename does with the folder of its
   new name and with a name that is taken, when sceIoOpenAsync reports a missing file, which dates,
   modes and entries a Memory Stick folder shows, what sceIoChstat changes, and how "..", "." and
   doubled slashes in a path are read.

   Writes touch only ms0:/NKIOSK04, a directory the probe creates and removes (every later row is
   left out when it already exists): two synthetic files, A.TXT and B.TXT, and the folders D1 and
   D2 below it. The current directory is set below it before any bare name is used, so no bare name
   can reach another folder. On flash0: nothing is named; no disc0:, UMD, registry or dialog call is
   made. The top folder of the Memory Stick is opened only to see whether its first two entries are
   "." and ".."; no entry of the owner's is recorded.

   Every row is emitted with a fixed word count; a word that does not apply is HLE_SENTINEL. The
   only waiting loop is the sceIoPollAsync poll, bounded to HLE_ION_POLL_CAP polls HLE_ION_POLL_US
   apart; sceIoWaitAsync is called only on a descriptor whose request a poll reported complete, or
   that a poll refused. */

#define HLE_ION_DIR "ms0:/NKIOSK04"
#define HLE_ION_A HLE_ION_DIR "/A.TXT"
#define HLE_ION_B HLE_ION_DIR "/B.TXT"
#define HLE_ION_POLL_CAP 200u
#define HLE_ION_POLL_US 10000u
#define HLE_ION_NONE 0xffffffffu        /* no such file */

/* Every name a rename row can leave a file under; the cleanup removes them all. */
static const char *const k_hle_ion_files[] = {
    HLE_ION_A, HLE_ION_B, HLE_ION_DIR "/C.TXT", HLE_ION_DIR "/D1/A.TXT", HLE_ION_DIR "/D1/B.TXT",
    HLE_ION_DIR "/D1/C.TXT", HLE_ION_DIR "/D2/C.TXT",
};
#define HLE_ION_FILES (sizeof(k_hle_ion_files) / sizeof(k_hle_ion_files[0]))

/* The size of a file, HLE_ION_NONE when sceIoGetstat finds none. A.TXT is made 5 bytes long and
   B.TXT 9, so a size names the content. */
static uint32_t hle_ion_size(const char *path)
{
    SceIoStat st;
    memset(&st, 0, sizeof(st));
    return sceIoGetstat(path, &st) < 0 ? HLE_ION_NONE : (uint32_t)st.st_size;
}

static int hle_ion_make(const char *path, uint32_t size)
{
    static const char text[] = "nakagawa";
    const SceUID fd = sceIoOpen(path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
    if (fd < 0) return 0;
    const int wrote = sceIoWrite(fd, text, size);
    return sceIoClose(fd) >= 0 && wrote == (int)size;
}

/* A.TXT (5 bytes) and B.TXT (9) in the probe's folder and no other file: 1 when so. */
static int hle_ion_reset(void)
{
    for (unsigned i = 0; i < HLE_ION_FILES; i++) {
        if (hle_ion_size(k_hle_ion_files[i]) != HLE_ION_NONE) (void)sceIoRemove(k_hle_ion_files[i]);
    }
    return hle_ion_make(HLE_ION_A, 5u) && hle_ion_make(HLE_ION_B, 9u);
}

struct hle_ion_rename_row {
    const char *row;
    const char *from;
    const char *to;
    int open;           /* a read-only descriptor on A.TXT is held across the call */
};
static const struct hle_ion_rename_row k_hle_ion_renames[] = {
    {"io-rename-bare", HLE_ION_A, "C.TXT", 0},          /* the current directory is D1 */
    {"io-rename-path", HLE_ION_A, HLE_ION_DIR "/C.TXT", 0},
    {"io-rename-other-dir", HLE_ION_A, HLE_ION_DIR "/D1/C.TXT", 0},
    {"io-rename-missing-dir", HLE_ION_A, HLE_ION_DIR "/NONE/C.TXT", 0},
    {"io-rename-taken", HLE_ION_A, HLE_ION_B, 0},
    {"io-rename-taken-by-dir", HLE_ION_A, HLE_ION_DIR "/D1", 0},
    {"io-rename-taken-here-only", HLE_ION_A, HLE_ION_DIR "/D1/B.TXT", 0},
    {"io-rename-self", HLE_ION_A, HLE_ION_A, 0},
    {"io-rename-self-lower", HLE_ION_A, HLE_ION_DIR "/a.txt", 0},
    {"io-rename-missing", HLE_ION_DIR "/NONE.TXT", HLE_ION_DIR "/C.TXT", 0},
    {"io-rename-open", HLE_ION_A, HLE_ION_DIR "/C.TXT", 1},
    {"io-rename-device", HLE_ION_A, "host0:/nk_io_names.txt", 0},
    {"io-rename-fatms", HLE_ION_A, "fatms0:/NKIOSK04/C.TXT", 0},
};
#define HLE_ION_RENAMES (sizeof(k_hle_ion_renames) / sizeof(k_hle_ion_renames[0]))

/* One rename, 8 words: the return, then the sizes at A.TXT, B.TXT, C.TXT, D1/A.TXT, D1/B.TXT,
   D1/C.TXT and D2/C.TXT afterwards. */
static void hle_ion_rename(const struct hle_ion_rename_row *r)
{
    uint32_t w[8];
    hle_step(r->row);
    const int ready = hle_ion_reset();
    const SceUID fd = r->open ? sceIoOpen(HLE_ION_A, PSP_O_RDONLY, 0) : -1;
    w[0] = ready ? (uint32_t)sceIoRename(r->from, r->to) : HLE_SENTINEL;
    if (fd >= 0) (void)sceIoClose(fd);
    for (unsigned i = 0; i < HLE_ION_FILES; i++) w[1u + i] = hle_ion_size(k_hle_ion_files[i]);
    hle_record(r->row, ready ? "PASS" : "FAIL", w[0], w, 8u);
}

/* Renaming a folder, 4 words each: the return and whether D1, D2 and D1/D2 exist after it. */
static void hle_ion_rename_dirs(void)
{
    static const char *const rows[3][3] = {
        {"io-rename-dir", HLE_ION_DIR "/D1", "D2"},
        {"io-rename-dir-back", HLE_ION_DIR "/D2", HLE_ION_DIR "/D1"},
        {"io-rename-dir-self", HLE_ION_DIR "/D1", HLE_ION_DIR "/D1"},
    };
    for (unsigned i = 0; i < 3u; i++) {
        uint32_t w[4];
        hle_step(rows[i][0]);
        w[0] = (uint32_t)sceIoRename(rows[i][1], rows[i][2]);
        w[1] = hle_ion_size(HLE_ION_DIR "/D1") != HLE_ION_NONE;
        w[2] = hle_ion_size(HLE_ION_DIR "/D2") != HLE_ION_NONE;
        w[3] = hle_ion_size(HLE_ION_DIR "/D1/D2") != HLE_ION_NONE;
        hle_record(rows[i][0], "PASS", w[0], w, 4u);
    }
}

struct hle_ion_async_row {
    const char *row;
    const char *path;
    int flags;
};
static const struct hle_ion_async_row k_hle_ion_asyncs[] = {
    {"io-openasync-existing", HLE_ION_A, PSP_O_RDONLY},
    {"io-openasync-missing", HLE_ION_DIR "/NONE.TXT", PSP_O_RDONLY},
    {"io-openasync-missing-dir", HLE_ION_DIR "/NONE/A.TXT", PSP_O_RDONLY},
    {"io-openasync-dir", HLE_ION_DIR "/D1", PSP_O_RDONLY},
    {"io-openasync-excl", HLE_ION_A, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_EXCL},
    {"io-openasync-device", "nknone0:/A.TXT", PSP_O_RDONLY},
};
#define HLE_ION_ASYNCS (sizeof(k_hle_ion_asyncs) / sizeof(k_hle_ion_asyncs[0]))

/* One asynchronous open, 9 words: 1 when the call returned a descriptor, else its error; the polls
   made; the last poll's return and its result (low, high; HLE_ION_NONE - 1 when the result is the
   descriptor itself); a second poll's return; a sceIoWaitAsync's; a 4-byte read's; the close's. */
static void hle_ion_async(const struct hle_ion_async_row *r)
{
    uint32_t w[9];
    SceInt64 result = 0;
    for (unsigned i = 0; i < 9u; i++) w[i] = HLE_SENTINEL;
    hle_step(r->row);
    const SceUID fd = sceIoOpenAsync(r->path, r->flags, 0777);
    w[0] = fd >= 0 ? 1u : (uint32_t)fd;
    if (fd >= 0) {
        int poll = 1;
        w[1] = 0u;
        while (poll == 1 && w[1] < HLE_ION_POLL_CAP) {
            sceKernelDelayThread(HLE_ION_POLL_US);
            poll = sceIoPollAsync(fd, &result);
            w[1]++;
        }
        w[2] = (uint32_t)poll;
        w[3] = result == (SceInt64)fd ? HLE_ION_NONE - 1u : (uint32_t)((uint64_t)result & 0xffffffffu);
        w[4] = (uint32_t)((uint64_t)result >> 32);
        if (poll != 1) {
            uint8_t got[4];
            const int again = sceIoPollAsync(fd, &result);
            w[5] = (uint32_t)again;
            if (again != 1) w[6] = (uint32_t)sceIoWaitAsync(fd, &result);
            w[7] = (uint32_t)sceIoRead(fd, got, 4);
            w[8] = (uint32_t)sceIoClose(fd);
        }
    }
    hle_record(r->row, w[2] == 1u ? "TIMEOUT" : "PASS", w[0], w, 9u);
}

/* A date and time as two words: year << 16 | month << 8 | day, and hour << 24 | minute << 16 |
   second << 8 | whether the microseconds are not 0. */
static void hle_ion_time(uint32_t *w, const ScePspDateTime *t)
{
    w[0] = ((uint32_t)t->year << 16) | ((uint32_t)t->month << 8) | t->day;
    w[1] = ((uint32_t)t->hour << 24) | ((uint32_t)t->minute << 16) | ((uint32_t)t->second << 8) |
           (t->microsecond != 0u);
}

/* sceIoGetstat, 10 words: the return, mode, attributes, size, and the created, last used and
   changed times. */
static void hle_ion_stat(const char *row, const char *path)
{
    uint32_t w[10];
    SceIoStat st;
    memset(&st, 0, sizeof(st));
    hle_step(row);
    w[0] = (uint32_t)sceIoGetstat(path, &st);
    w[1] = (uint32_t)st.st_mode;
    w[2] = st.st_attr;
    w[3] = (uint32_t)st.st_size;
    hle_ion_time(&w[4], &st.sce_st_ctime);
    hle_ion_time(&w[6], &st.sce_st_atime);
    hle_ion_time(&w[8], &st.sce_st_mtime);
    hle_record(row, "PASS", w[0], w, 10u);
}

/* sceIoChstat with one set of bits, 4 words: the return, then mode, attributes and size read back. */
static void hle_ion_chstat(const char *row, const char *path, SceIoStat *set, int bits)
{
    uint32_t w[4];
    SceIoStat st;
    hle_step(row);
    w[0] = (uint32_t)sceIoChstat(path, set, bits);
    memset(&st, 0, sizeof(st));
    (void)sceIoGetstat(path, &st);
    w[1] = (uint32_t)st.st_mode;
    w[2] = st.st_attr;
    w[3] = (uint32_t)st.st_size;
    hle_record(row, "PASS", w[0], w, 4u);
}

static void hle_ion_chstats(void)
{
    SceIoStat set;
    uint32_t w[4];
    memset(&set, 0, sizeof(set));
    set.st_mode = 0444;
    hle_ion_chstat("io-chstat-mode-0444", HLE_ION_A, &set, 1);
    /* On the read-only file: an open for writing, one for reading, a rename and a remove. */
    hle_step("io-readonly-use");
    const SceUID wr = sceIoOpen(HLE_ION_A, PSP_O_WRONLY, 0777);
    w[0] = wr >= 0 ? 1u : (uint32_t)wr;
    if (wr >= 0) (void)sceIoClose(wr);
    const SceUID rd = sceIoOpen(HLE_ION_A, PSP_O_RDONLY, 0777);
    w[1] = rd >= 0 ? 1u : (uint32_t)rd;
    if (rd >= 0) (void)sceIoClose(rd);
    w[2] = (uint32_t)sceIoRemove(HLE_ION_A);
    w[3] = hle_ion_size(HLE_ION_A);
    hle_record("io-readonly-use", "PASS", w[0], w, 4u);
    if (w[3] == HLE_ION_NONE) (void)hle_ion_make(HLE_ION_A, 5u);
    set.st_mode = 0777;
    hle_ion_chstat("io-chstat-mode-0777", HLE_ION_A, &set, 1);
    set.st_mode = 0x2000 | 0444;
    hle_ion_chstat("io-chstat-mode-typed", HLE_ION_A, &set, 1);
    set.st_attr = 0x20;
    hle_ion_chstat("io-chstat-attr-20", HLE_ION_A, &set, 2);
    set.st_attr = 0x23;
    hle_ion_chstat("io-chstat-attr-23", HLE_ION_A, &set, 2);
    set.st_attr = 0x20;
    hle_ion_chstat("io-chstat-attr-back", HLE_ION_A, &set, 2);
    set.st_size = 2;
    hle_ion_chstat("io-chstat-size", HLE_ION_A, &set, 4);
    hle_ion_chstat("io-chstat-none", HLE_ION_A, &set, 0);
    hle_ion_chstat("io-chstat-missing", HLE_ION_DIR "/NONE.TXT", &set, 1);
    /* Three different times, an odd second in each: created, last used, changed. */
    const ScePspDateTime times[3] = {{2012, 3, 4, 5, 6, 7, 890000}, {2013, 4, 5, 6, 7, 9, 0},
                                     {2014, 5, 6, 7, 8, 11, 0}};
    set.sce_st_ctime = times[0];
    set.sce_st_atime = times[1];
    set.sce_st_mtime = times[2];
    hle_ion_chstat("io-chstat-times", HLE_ION_A, &set, 0x08 | 0x10 | 0x20);
    hle_ion_stat("io-stat-times-set", HLE_ION_A);
}

/* A folder's entries in order, one row per slot, 6 words: sceIoDread's return, the first four and
   the next four bytes of the name, the attributes, the mode and the changed date. The folder D1
   holds A.TXT, so slots 0 to 3 cover ".", "..", the file and the end. */
static void hle_ion_list(void)
{
    static const char *const rows[4] = {"io-list-0", "io-list-1", "io-list-2", "io-list-3"};
    SceIoDirent d;
    (void)hle_ion_make(HLE_ION_DIR "/D1/A.TXT", 5u);
    const SceUID dir = sceIoDopen(HLE_ION_DIR "/D1");
    for (unsigned i = 0; i < 4u; i++) {
        uint32_t w[6], t[2];
        hle_step(rows[i]);
        memset(&d, 0, sizeof(d));
        w[0] = dir >= 0 ? (uint32_t)sceIoDread(dir, &d) : (uint32_t)dir;
        memcpy(&w[1], d.d_name, 8u);
        w[3] = d.d_stat.st_attr;
        w[4] = (uint32_t)d.d_stat.st_mode;
        hle_ion_time(t, &d.d_stat.sce_st_mtime);
        w[5] = t[0];
        hle_record(rows[i], "PASS", w[0], w, 6u);
    }
    if (dir >= 0) (void)sceIoDclose(dir);
    /* The top folder: the open's outcome and whether each of the first two names is "." or "..". */
    uint32_t w[3] = {HLE_SENTINEL, HLE_SENTINEL, HLE_SENTINEL};
    hle_step("io-list-top");
    const SceUID top = sceIoDopen("ms0:/");
    w[0] = top >= 0 ? 1u : (uint32_t)top;
    for (unsigned i = 0; i < 2u && top >= 0; i++) {
        memset(&d, 0, sizeof(d));
        const int got = sceIoDread(top, &d);
        w[1u + i] = got > 0 && (strcmp(d.d_name, ".") == 0 || strcmp(d.d_name, "..") == 0);
    }
    if (top >= 0) (void)sceIoDclose(top);
    hle_record("io-list-top", "PASS", w[0], w, 3u);
}

struct hle_ion_path_row {
    const char *row;
    const char *path;
};
/* A.TXT through other spellings; the current directory is D1. */
static const struct hle_ion_path_row k_hle_ion_paths[] = {
    {"io-path-plain", HLE_ION_A},
    {"io-path-dir-up", HLE_ION_DIR "/D1/../A.TXT"},
    {"io-path-missing-up", HLE_ION_DIR "/NONE/../A.TXT"},
    {"io-path-file-up", HLE_ION_DIR "/B.TXT/../A.TXT"},
    {"io-path-top-up", "ms0:/../NKIOSK04/A.TXT"},
    {"io-path-top-up-twice", "ms0:/../../NKIOSK04/D1/../../NKIOSK04/A.TXT"},
    {"io-path-dot", HLE_ION_DIR "/./A.TXT"},
    {"io-path-slashes", "ms0://NKIOSK04///A.TXT"},
    {"io-path-no-slash", "ms0:NKIOSK04/A.TXT"},
    {"io-path-lower", "ms0:/nkiosk04/a.txt"},
    {"io-path-relative-up", "../A.TXT"},
    {"io-path-relative-dot-up", "./../A.TXT"},
    {"io-path-rooted", "/NKIOSK04/A.TXT"},
    {"io-path-trailing-slash", HLE_ION_DIR "/A.TXT/"},
    {"io-path-fatms-up", "fatms0:/NKIOSK04/D1/../A.TXT"},
};
#define HLE_ION_PATHS (sizeof(k_hle_ion_paths) / sizeof(k_hle_ion_paths[0]))

/* One spelling, 3 words: sceIoOpen's outcome (1 or the error), the bytes a 16-byte read got and
   sceIoGetstat's return. */
static void hle_ion_path(const struct hle_ion_path_row *r)
{
    uint32_t w[3] = {HLE_SENTINEL, HLE_SENTINEL, HLE_SENTINEL};
    SceIoStat st;
    uint8_t got[16];
    hle_step(r->row);
    const SceUID fd = sceIoOpen(r->path, PSP_O_RDONLY, 0);
    w[0] = fd >= 0 ? 1u : (uint32_t)fd;
    if (fd >= 0) {
        w[1] = (uint32_t)sceIoRead(fd, got, sizeof(got));
        (void)sceIoClose(fd);
    }
    memset(&st, 0, sizeof(st));
    w[2] = (uint32_t)sceIoGetstat(r->path, &st);
    hle_record(r->row, "PASS", w[0], w, 3u);
}

/* sceIoChdir, 2 words: its return, then the outcome of opening the bare name A.TXT, which exists in
   the probe's folder and not in D1. */
static void hle_ion_chdir(const char *row, const char *path)
{
    uint32_t w[2];
    hle_step(row);
    w[0] = (uint32_t)sceIoChdir(path);
    const SceUID fd = sceIoOpen("A.TXT", PSP_O_RDONLY, 0);
    w[1] = fd >= 0 ? 1u : (uint32_t)fd;
    if (fd >= 0) (void)sceIoClose(fd);
    hle_record(row, "PASS", w[0], w, 2u);
}

static int hle_run(void)
{
    uint32_t w[4];
    /* If the directory exists it is not the probe's, so nothing below may touch it. */
    hle_step("io-names-setup");
    const SceUID pre = sceIoDopen(HLE_ION_DIR);
    if (pre >= 0) (void)sceIoDclose(pre);
    const int made = pre >= 0 ? -1 : sceIoMkdir(HLE_ION_DIR, 0777);
    const int sub = made >= 0 ? sceIoMkdir(HLE_ION_DIR "/D1", 0777) : -1;
    const int cwd = sub >= 0 ? sceIoChdir(HLE_ION_DIR "/D1") : -1;
    w[0] = (uint32_t)pre;
    w[1] = (uint32_t)made;
    w[2] = (uint32_t)sub;
    w[3] = (uint32_t)cwd;
    const int ready = cwd >= 0 && hle_ion_reset();
    hle_record("io-names-setup", ready ? "PASS" : "FAIL", (uint32_t)made, w, 4u);
    if (ready) {
        for (unsigned i = 0; i < HLE_ION_RENAMES; i++) hle_ion_rename(&k_hle_ion_renames[i]);
        (void)hle_ion_reset();
        for (unsigned i = 0; i < HLE_ION_ASYNCS; i++) hle_ion_async(&k_hle_ion_asyncs[i]);
        for (unsigned i = 0; i < HLE_ION_PATHS; i++) hle_ion_path(&k_hle_ion_paths[i]);
        hle_ion_chdir("io-chdir-up", "..");
        hle_ion_chdir("io-chdir-missing", "NONE");
        hle_ion_chdir("io-chdir-down", "D1");
        hle_ion_chdir("io-chdir-missing-up", HLE_ION_DIR "/NONE/..");
        hle_ion_chdir("io-chdir-file", HLE_ION_A);
        hle_ion_chdir("io-chdir-back", HLE_ION_DIR "/D1");
        hle_ion_stat("io-stat-file", HLE_ION_A);
        hle_ion_stat("io-stat-dir", HLE_ION_DIR "/D1");
        hle_ion_stat("io-stat-dir-slash", HLE_ION_DIR "/D1/");
        hle_ion_stat("io-stat-top", "ms0:/");
        hle_ion_stat("io-stat-top-no-slash", "ms0:");
        hle_ion_list();
        hle_ion_chstats();
        /* Leave D1 before it is renamed. */
        (void)sceIoChdir(HLE_ION_DIR);
        (void)hle_ion_reset();
        hle_ion_rename_dirs();
    }
    if (made >= 0) {
        hle_step("io-names-cleanup");
        (void)sceIoChdir("host0:/");
        for (unsigned i = 0; i < HLE_ION_FILES; i++) (void)sceIoRemove(k_hle_ion_files[i]);
        w[0] = (uint32_t)sceIoRmdir(HLE_ION_DIR "/D1");
        w[1] = (uint32_t)sceIoRmdir(HLE_ION_DIR "/D2");
        w[2] = (uint32_t)sceIoRmdir(HLE_ION_DIR);
        const SceUID post = sceIoDopen(HLE_ION_DIR);
        w[3] = (uint32_t)post;
        if (post >= 0) (void)sceIoDclose(post);
        /* A directory that is still there after the cleanup is left on the Memory Stick: FAIL. */
        hle_record("io-names-cleanup", post >= 0 ? "FAIL" : "PASS", w[2], w, 4u);
    }
    return 1;
}

#endif /* HLE_CASE_IO_NAMES */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_FONT_CALLS || PSP_ORACLE_CASE == HLE_CASE_FONT_FAULTS

/* PSP-HLE-FONT-CALLS-001 and -002 (#6094): the eight sceLibFont calls Hot Shots Tennis makes, asked of
   a game's font library that the operator loads (ldstart host0:/libfont.prx before the launch, a
   private input). hle-font-calls (250) asks for return values, error codes, what the library
   allocates and frees, which bytes the outputs change, the characters a font lacks and images whose
   buffer is too small. hle-font-faults (251) passed handles and buffers the library may use unchecked.
   IT HUNG A PSP-3000 UNTIL A POWER CYCLE (2026-12-26) AND NEVER RUNS AGAIN.
   The compiler rejects this case. Its source is here for the record only.

   Every group of rows runs in a thread of its own with a fresh arena. A group that makes no progress
   for FNT_STALL_US (a fault under PSPLink parks its thread) is recorded: the row it was in as HANG, or
   as TIMEOUT when it stopped in the calls that prepare the row, the group's other rows as SKIP, and the
   thread is terminated. After FNT_HANGS_MAX of them, or when the
   library is not resident, the remaining groups are skipped, so the launch always ends.

   The records hold return codes, sizes, counts, metric numbers and FNV-1a checksums. No byte of a
   console font, no glyph picture and no name of a font is recorded; pointers are given as offsets into
   the probe's arena. flash0:/font/ltn0.pgf is read once, read-only, into RAM for
   sceFontOpenUserMemory. Nothing is written but the host0 log. */

typedef struct FntLibParams {       /* SceFontNewLibParams: eleven words */
    void *user_data;
    uint32_t num_fonts;
    void *cache_data;
    void *(*alloc_func)(void *data, uint32_t size);
    void (*free_func)(void *data, void *block);
    void *open_func;
    void *close_func;
    void *read_func;
    void *seek_func;
    void *error_func;
    void *io_finish_func;
} FntLibParams;
_Static_assert(sizeof(FntLibParams) == 44u, "SceFontNewLibParams is eleven words");

typedef struct FntImage {           /* the glyph image: 24 bytes */
    uint32_t format;
    int32_t x64;
    int32_t y64;
    uint16_t width;
    uint16_t height;
    uint16_t bytes_per_line;
    uint16_t pad;
    uint8_t *buffer;
} FntImage;
_Static_assert(sizeof(FntImage) == 24u, "the glyph image is six words");

uint32_t sceFontNewLib(FntLibParams *params, uint32_t *error);
int sceFontDoneLib(uint32_t lib);
uint32_t sceFontOpen(uint32_t lib, int index, uint32_t mode, uint32_t *error);
uint32_t sceFontOpenUserMemory(uint32_t lib, const void *memory, uint32_t size, uint32_t *error);
int sceFontClose(uint32_t font);
int sceFontGetFontInfo(uint32_t font, void *info);
int sceFontGetCharInfo(uint32_t font, uint32_t code, void *info);
int sceFontGetCharGlyphImage(uint32_t font, uint32_t code, FntImage *image);

#define FNT_FILE "flash0:/font/ltn0.pgf"
#define FNT_FILE_CAP (128u * 1024u)
#define FNT_ARENA_BYTES (2u * 1024u * 1024u)
#define FNT_SIZES 6u                    /* allocation sizes a row can report */
#define FNT_UNTOUCHED 0xa5a5a5a5u
#define FNT_NEVER 0xffffffffu
#define FNT_NOT_RESIDENT 0x8002013au    /* the import has no library behind it */
#define FNT_STALL_US 3000000u
#define FNT_POLL_US 50000u
#define FNT_HANGS_MAX 3u
#define FNT_WAIT_TIMEOUT 0x800201a8u
#define FNT_CANVAS 32768u               /* the image buffer lies in the middle of this */
#define FNT_CANVAS_AT 12288u
#define FNT_WORDS_MAX 12u

static uint8_t s_fnt_arena[FNT_ARENA_BYTES] __attribute__((aligned(64)));
static uint8_t s_fnt_file[FNT_FILE_CAP] __attribute__((aligned(64)));
static uint8_t s_fnt_canvas[FNT_CANVAS] __attribute__((aligned(64)));
static uint8_t s_fnt_out[512] __attribute__((aligned(64)));
static uint32_t s_fnt_file_size;
static uint32_t s_fnt_top;              /* bytes of the arena in use */
static uint32_t s_fnt_allocs;           /* allocator calls */
static uint32_t s_fnt_refuse_at;        /* the allocator call to refuse */
static uint32_t s_fnt_sizes[FNT_SIZES];
static uint32_t s_fnt_frees;
static uint32_t s_fnt_freed[FNT_SIZES]; /* arena offsets, in the order they were freed */
static volatile uint32_t s_fnt_progress;
static volatile int s_fnt_finished;
static int s_fnt_no_library;

static void *fnt_alloc(void *data, uint32_t size)
{
    (void)data;
    const uint32_t call = s_fnt_allocs++;
    if (call < FNT_SIZES) s_fnt_sizes[call] = size;
    if (call == s_fnt_refuse_at || size > FNT_ARENA_BYTES || FNT_ARENA_BYTES - s_fnt_top < size + 64u) return NULL;
    void *block = s_fnt_arena + s_fnt_top;
    s_fnt_top += (size + 63u) & ~63u;
    return block;
}

static uint32_t fnt_offset(uint32_t address)
{
    const uint32_t base = (uint32_t)(uintptr_t)s_fnt_arena;
    if (address == 0u) return FNT_NEVER;
    return address >= base && address - base < FNT_ARENA_BYTES ? address - base : address;
}

/* The block stays as it is, so a closed handle still points at the bytes it had. */
static void fnt_free(void *data, void *block)
{
    (void)data;
    if (s_fnt_frees < FNT_SIZES) s_fnt_freed[s_fnt_frees] = fnt_offset((uint32_t)(uintptr_t)block);
    s_fnt_frees++;
}

static void fnt_reset(void)
{
    memset(s_fnt_arena, 0, sizeof(s_fnt_arena));
    s_fnt_top = 0u;
    s_fnt_allocs = 0u;
    s_fnt_frees = 0u;
    s_fnt_refuse_at = FNT_NEVER;
    for (unsigned i = 0; i < FNT_SIZES; i++) s_fnt_sizes[i] = s_fnt_freed[i] = FNT_NEVER;
}

/* Counting starts again, the arena stays. */
static void fnt_recount(void)
{
    s_fnt_allocs = 0u;
    s_fnt_frees = 0u;
    s_fnt_refuse_at = FNT_NEVER;
    for (unsigned i = 0; i < FNT_SIZES; i++) s_fnt_sizes[i] = s_fnt_freed[i] = FNT_NEVER;
}

static uint32_t fnt_newlib(uint32_t fonts, uint32_t *error)
{
    static FntLibParams params;
    memset(&params, 0, sizeof(params));
    params.num_fonts = fonts;
    params.alloc_func = fnt_alloc;
    params.free_func = fnt_free;
    *error = FNT_UNTOUCHED;
    const uint32_t lib = sceFontNewLib(&params, error);
    if (lib == FNT_NOT_RESIDENT) s_fnt_no_library = 1;
    return s_fnt_no_library ? 0u : lib;
}

static uint32_t fnt_open(uint32_t lib, int index, uint32_t mode, uint32_t *error)
{
    *error = FNT_UNTOUCHED;
    return sceFontOpen(lib, index, mode, error);
}

static uint32_t fnt_open_memory(uint32_t lib, uint32_t *error)
{
    *error = FNT_UNTOUCHED;
    return sceFontOpenUserMemory(lib, s_fnt_file, s_fnt_file_size, error);
}

static uint32_t fnt_hash(const uint8_t *bytes, uint32_t count)
{
    uint32_t hash = 0x811c9dc5u;
    for (uint32_t i = 0; i < count; i++) hash = (hash ^ bytes[i]) * 0x01000193u;
    return hash;
}

/* One past the last byte of s_fnt_out that is no longer the 0xa5 it was filled with. */
static uint32_t fnt_touched(void)
{
    uint32_t end = sizeof(s_fnt_out);
    while (end > 0u && s_fnt_out[end - 1u] == 0xa5u) end--;
    return end;
}

static uint32_t fnt_out_word(uint32_t offset)
{
    uint32_t word;
    memcpy(&word, s_fnt_out + offset, sizeof(word));
    return word;
}

/* ---- the rows ---- */

typedef struct FntRow {
    const char *name;
    uint32_t words;
} FntRow;

typedef struct FntGroup {
    void (*run)(void);
    const FntRow *rows;
    uint32_t count;
} FntGroup;

static const FntRow *s_fnt_rows;    /* the running group's */
static uint32_t s_fnt_row_count;
static volatile uint32_t s_fnt_row; /* the row the next record is for */
static volatile int s_fnt_begun;    /* its call has started */

/* Names the row that is about to run, durably. */
static void fnt_begin(void)
{
    if (s_fnt_row < s_fnt_row_count) hle_step(s_fnt_rows[s_fnt_row].name);
    s_fnt_begun = 1;
    s_fnt_progress++;
}

static void fnt_end_as(const char *status, uint32_t result, const uint32_t *words)
{
    if (s_fnt_row >= s_fnt_row_count) return;
    hle_record(s_fnt_rows[s_fnt_row].name, status, result, words, s_fnt_rows[s_fnt_row].words);
    s_fnt_row++;
    s_fnt_begun = 0;
    s_fnt_progress++;
}

static void fnt_end(uint32_t result, const uint32_t *words)
{
    fnt_end_as("PASS", result, words);
}

/* What an open says, 9 words: the handle's offset, the error word, the allocator calls, then the first
   five sizes, and the calls that freed something. */
#define FNT_OPEN_WORDS 9u
static void fnt_end_open(uint32_t handle, uint32_t error)
{
    uint32_t w[FNT_OPEN_WORDS];
    w[0] = fnt_offset(handle);
    w[1] = error;
    w[2] = s_fnt_allocs;
    for (unsigned i = 0; i < 5u; i++) w[3u + i] = s_fnt_sizes[i];
    w[8] = s_fnt_frees;
    fnt_end(handle != 0u, w);
}

/* What a call that only returns a code says, 1 + 5 words: the code, the calls that freed something and
   the first four offsets. */
#define FNT_CODE_WORDS 6u
static void fnt_end_code(int code)
{
    uint32_t w[FNT_CODE_WORDS];
    w[0] = (uint32_t)code;
    w[1] = s_fnt_frees;
    for (unsigned i = 0; i < 4u; i++) w[2u + i] = s_fnt_freed[i];
    fnt_end((uint32_t)code, w);
}

/* sceFontGetFontInfo, 9 words: the code, one past the last changed byte, a checksum of the bytes up to
   there, then the largest width and height (one word), the character map's length, the shadow map's
   length, the style's first number, and the words at 0 and 4. */
#define FNT_INFO_WORDS 9u
static void fnt_info_row(uint32_t font)
{
    uint32_t w[FNT_INFO_WORDS];
    memset(s_fnt_out, 0xa5, sizeof(s_fnt_out));
    fnt_begin();
    w[0] = (uint32_t)sceFontGetFontInfo(font, s_fnt_out);
    w[1] = fnt_touched();
    w[2] = fnt_hash(s_fnt_out, w[1]);
    w[3] = fnt_out_word(0x58u);
    w[4] = fnt_out_word(0x5cu);
    w[5] = fnt_out_word(0x60u);
    w[6] = fnt_out_word(0x64u);
    w[7] = fnt_out_word(0u);
    w[8] = fnt_out_word(4u);
    fnt_end(w[0], w);
}

/* sceFontGetCharInfo, 9 words: the code, one past the last changed byte, a checksum, the bitmap's width,
   height, left and top, and the 26.6 words at 0x10 and 0x30. */
#define FNT_CHAR_WORDS 9u
static void fnt_char_row(uint32_t font, uint32_t character)
{
    uint32_t w[FNT_CHAR_WORDS];
    memset(s_fnt_out, 0xa5, sizeof(s_fnt_out));
    fnt_begin();
    w[0] = (uint32_t)sceFontGetCharInfo(font, character, s_fnt_out);
    w[1] = fnt_touched();
    w[2] = fnt_hash(s_fnt_out, w[1]);
    for (unsigned i = 0; i < 5u; i++) w[3u + i] = fnt_out_word(i * 4u);
    w[8] = fnt_out_word(0x30u);
    fnt_end(w[0], w);
}

typedef struct FntDraw {
    uint32_t character;
    uint32_t format;
    int32_t x64;
    int32_t y64;
    uint16_t width;
    uint16_t height;
    uint16_t bytes_per_line;
    uint8_t fill;
} FntDraw;

/* sceFontGetCharGlyphImage into the middle of the canvas, 10 words: the code; how many bytes changed
   inside the rows the image names and how many outside them; the first and the last changed offset from
   the buffer (signed); the sum of the changed bytes and a checksum of the named rows; whether the image
   structure itself changed; and the allocator calls and the frees it made. */
#define FNT_IMAGE_WORDS 10u
static void fnt_image_row(uint32_t font, const FntDraw *d)
{
    uint32_t w[FNT_IMAGE_WORDS];
    FntImage image, before;
    memset(&image, 0, sizeof(image));
    memset(s_fnt_canvas, d->fill, sizeof(s_fnt_canvas));
    image.format = d->format;
    image.x64 = d->x64;
    image.y64 = d->y64;
    image.width = d->width;
    image.height = d->height;
    image.bytes_per_line = d->bytes_per_line;
    image.buffer = s_fnt_canvas + FNT_CANVAS_AT;
    before = image;
    fnt_recount();
    fnt_begin();
    w[0] = (uint32_t)sceFontGetCharGlyphImage(font, d->character, &image);
    w[1] = w[2] = w[5] = 0u;
    w[3] = w[4] = FNT_NEVER;
    const uint32_t named = (uint32_t)d->height * d->bytes_per_line;
    for (uint32_t i = 0; i < FNT_CANVAS; i++) {
        if (s_fnt_canvas[i] == d->fill) continue;
        const uint32_t at = i - FNT_CANVAS_AT;
        if (i >= FNT_CANVAS_AT && at < named) w[1]++;
        else w[2]++;
        if (w[3] == FNT_NEVER) w[3] = at;
        w[4] = at;
        w[5] += s_fnt_canvas[i];
    }
    w[6] = fnt_hash(s_fnt_canvas + FNT_CANVAS_AT, named);
    w[7] = memcmp(&image, &before, sizeof(image)) != 0;
    w[8] = s_fnt_allocs;
    w[9] = s_fnt_frees;
    fnt_end(w[0], w);
}

/* A library for four fonts with the font from memory open: the fixture most groups start with. */
static uint32_t s_fnt_lib, s_fnt_font;
static int fnt_fixture(void)
{
    uint32_t error;
    fnt_reset();
    s_fnt_lib = fnt_newlib(4u, &error);
    s_fnt_font = s_fnt_lib && s_fnt_file_size ? fnt_open_memory(s_fnt_lib, &error) : 0u;
    fnt_recount();
    return s_fnt_font != 0u;
}

#if PSP_ORACLE_CASE == HLE_CASE_FONT_CALLS

/* sceFontNewLib for a number of fonts, then sceFontDoneLib on it. */
static const FntRow k_fnt_newlib_rows[] = {
    {"font-newlib-1", FNT_OPEN_WORDS}, {"font-donelib-1", FNT_CODE_WORDS},
    {"font-newlib-4", FNT_OPEN_WORDS}, {"font-donelib-4", FNT_CODE_WORDS},
    {"font-newlib-9", FNT_OPEN_WORDS}, {"font-donelib-9", FNT_CODE_WORDS},
    {"font-newlib-10", FNT_OPEN_WORDS}, {"font-donelib-10", FNT_CODE_WORDS},
    {"font-newlib-0", FNT_OPEN_WORDS}, {"font-donelib-0", FNT_CODE_WORDS},
    {"font-newlib-refused", FNT_OPEN_WORDS},
};
static void fnt_newlib_group(void)
{
    static const uint32_t counts[5] = {1u, 4u, 9u, 10u, 0u};
    uint32_t error;
    for (unsigned i = 0; i < 5u; i++) {
        fnt_reset();
        fnt_begin();
        const uint32_t lib = fnt_newlib(counts[i], &error);
        fnt_end_open(lib, error);
        if (!lib) {
            const uint32_t none[FNT_CODE_WORDS] = {0u};
            fnt_end_as("SKIP", 0u, none);
            if (s_fnt_no_library) return;
            continue;
        }
        fnt_recount();
        fnt_begin();
        fnt_end_code(sceFontDoneLib(lib));
    }
    fnt_reset();
    s_fnt_refuse_at = 0u;
    fnt_begin();
    const uint32_t lib = fnt_newlib(4u, &error);
    fnt_end_open(lib, error);
}

/* sceFontOpen by index: modes, the same font again, limits. */
static const FntRow k_fnt_open_rows[] = {
    {"font-open-index1-mode1", FNT_OPEN_WORDS}, {"font-open-index1-again", FNT_OPEN_WORDS},
    {"font-open-index1-mode0", FNT_OPEN_WORDS}, {"font-open-index2", FNT_OPEN_WORDS},
    {"font-open-index18", FNT_OPEN_WORDS}, {"font-open-index-minus1", FNT_OPEN_WORDS},
    {"font-close-index1", FNT_CODE_WORDS}, {"font-close-index1-again", FNT_CODE_WORDS},
    {"font-info-after-closes", FNT_INFO_WORDS}, {"font-info-index2", FNT_INFO_WORDS},
};
static void fnt_open_row(uint32_t lib, int index, uint32_t mode, uint32_t *font)
{
    uint32_t error;
    fnt_recount();
    fnt_begin();
    *font = fnt_open(lib, index, mode, &error);
    fnt_end_open(*font, error);
}
static void fnt_open_group(void)
{
    uint32_t error, first, again, second, none;
    fnt_reset();
    const uint32_t lib = fnt_newlib(4u, &error);
    if (!lib) return;
    fnt_open_row(lib, 1, 1u, &first);
    fnt_open_row(lib, 1, 1u, &again);
    fnt_open_row(lib, 1, 0u, &none);
    fnt_open_row(lib, 2, 1u, &second);
    fnt_open_row(lib, 18, 1u, &none);
    fnt_open_row(lib, -1, 1u, &none);
    if (!first || !again) return;
    fnt_recount();
    fnt_begin();
    fnt_end_code(sceFontClose(first));
    fnt_recount();
    fnt_begin();
    fnt_end_code(sceFontClose(again));
    /* One open of index 1 is left when mode 0 answered the same handle, none when it did not. */
    fnt_info_row(first);
    if (second) fnt_info_row(second);
}

/* The library's number of fonts: how many opens one library answers. */
static const FntRow k_fnt_limit_rows[] = {
    {"font-limit1-open1", FNT_OPEN_WORDS}, {"font-limit1-open2", FNT_OPEN_WORDS},
    {"font-limit1-memory", FNT_OPEN_WORDS}, {"font-limit1-after-close", FNT_OPEN_WORDS},
    {"font-limit2-memory1", FNT_OPEN_WORDS}, {"font-limit2-memory2", FNT_OPEN_WORDS},
    {"font-limit2-memory3", FNT_OPEN_WORDS}, {"font-limit9-same1", 10u},
};
static void fnt_limit_group(void)
{
    uint32_t error, font, other, w[10];
    fnt_reset();
    uint32_t lib = fnt_newlib(1u, &error);
    if (!lib) return;
    fnt_open_row(lib, 1, 1u, &font);
    fnt_open_row(lib, 2, 1u, &other);
    fnt_recount();
    fnt_begin();
    other = fnt_open_memory(lib, &error);
    fnt_end_open(other, error);
    if (font) (void)sceFontClose(font);
    fnt_open_row(lib, 2, 1u, &other);
    fnt_reset();
    lib = fnt_newlib(2u, &error);
    if (!lib) return;
    for (unsigned i = 0; i < 3u; i++) {
        fnt_recount();
        fnt_begin();
        font = fnt_open_memory(lib, &error);
        fnt_end_open(font, error);
    }
    /* One font of a nine-font library opened ten times: each open's error, or 1 when it answered the
       first handle and 2 when it answered another one. */
    fnt_reset();
    lib = fnt_newlib(9u, &error);
    if (!lib) return;
    fnt_begin();
    font = 0u;
    for (unsigned i = 0; i < 10u; i++) {
        other = fnt_open(lib, 1, 1u, &error);
        if (i == 0u) font = other;
        w[i] = other == 0u ? error : other == font ? 1u : 2u;
        s_fnt_progress++;
    }
    fnt_end(w[9], w);
}

/* The font from memory: info, characters it has and lacks. */
static const FntRow k_fnt_char_rows[] = {
    {"font-memory-open", FNT_OPEN_WORDS}, {"font-memory-info", FNT_INFO_WORDS},
    {"font-char-0041", FNT_CHAR_WORDS}, {"font-char-0067", FNT_CHAR_WORDS},
    {"font-char-0020", FNT_CHAR_WORDS}, {"font-char-005f", FNT_CHAR_WORDS},
    {"font-char-0000", FNT_CHAR_WORDS}, {"font-char-0001", FNT_CHAR_WORDS},
    {"font-char-000a", FNT_CHAR_WORDS}, {"font-char-3042", FNT_CHAR_WORDS},
    {"font-char-ffff", FNT_CHAR_WORDS}, {"font-char-10041", FNT_CHAR_WORDS},
    {"font-char-ffff0041", FNT_CHAR_WORDS},
};
static void fnt_char_group(void)
{
    static const uint32_t characters[11] = {0x41u, 0x67u, 0x20u, 0x5fu, 0u, 1u, 0xau, 0x3042u, 0xffffu,
                                            0x10041u, 0xffff0041u};
    uint32_t error;
    fnt_reset();
    const uint32_t lib = fnt_newlib(4u, &error);
    if (!lib || !s_fnt_file_size) return;
    fnt_recount();
    fnt_begin();
    const uint32_t font = fnt_open_memory(lib, &error);
    fnt_end_open(font, error);
    if (!font) return;
    fnt_info_row(font);
    for (unsigned i = 0; i < 11u; i++) fnt_char_row(font, characters[i]);
    (void)sceFontClose(font);
    (void)sceFontDoneLib(lib);
}

/* Glyph images: the five formats, then buffers that are too small, places partly or wholly outside,
   missing characters, and what happens to bytes that were not 0. */
static const FntRow k_fnt_image_rows[] = {
    {"font-image-4", FNT_IMAGE_WORDS}, {"font-image-4-reversed", FNT_IMAGE_WORDS},
    {"font-image-8", FNT_IMAGE_WORDS}, {"font-image-24", FNT_IMAGE_WORDS},
    {"font-image-32", FNT_IMAGE_WORDS}, {"font-image-again", FNT_IMAGE_WORDS},
    {"font-image-filled", FNT_IMAGE_WORDS}, {"font-image-half-x", FNT_IMAGE_WORDS},
    {"font-image-half-y", FNT_IMAGE_WORDS}, {"font-image-narrow", FNT_IMAGE_WORDS},
    {"font-image-low", FNT_IMAGE_WORDS}, {"font-image-one-pixel", FNT_IMAGE_WORDS},
    {"font-image-short-line", FNT_IMAGE_WORDS}, {"font-image-width-0", FNT_IMAGE_WORDS},
    {"font-image-height-0", FNT_IMAGE_WORDS}, {"font-image-line-0", FNT_IMAGE_WORDS},
    {"font-image-right-edge", FNT_IMAGE_WORDS}, {"font-image-bottom-edge", FNT_IMAGE_WORDS},
    {"font-image-left-of", FNT_IMAGE_WORDS}, {"font-image-above", FNT_IMAGE_WORDS},
    {"font-image-outside-right", FNT_IMAGE_WORDS}, {"font-image-outside-left", FNT_IMAGE_WORDS},
    {"font-image-space", FNT_IMAGE_WORDS}, {"font-image-005f", FNT_IMAGE_WORDS},
    {"font-image-ffff", FNT_IMAGE_WORDS}, {"font-image-3042", FNT_IMAGE_WORDS},
    {"font-image-10041", FNT_IMAGE_WORDS},
};
static void fnt_image_group(void)
{
    static const FntDraw draws[27] = {
        {0x41u, 0u, 8 * 64, 8 * 64, 48, 48, 24, 0},
        {0x41u, 1u, 8 * 64, 8 * 64, 48, 48, 24, 0},
        {0x41u, 2u, 8 * 64, 8 * 64, 48, 48, 48, 0},
        {0x41u, 3u, 8 * 64, 8 * 64, 48, 48, 144, 0},
        {0x41u, 4u, 8 * 64, 8 * 64, 48, 48, 192, 0},
        {0x41u, 2u, 8 * 64, 8 * 64, 48, 48, 48, 0},
        {0x41u, 2u, 8 * 64, 8 * 64, 48, 48, 48, 0x5a},
        {0x41u, 2u, 8 * 64 + 32, 8 * 64, 48, 48, 48, 0},
        {0x41u, 2u, 8 * 64, 8 * 64 + 32, 48, 48, 48, 0},
        {0x41u, 2u, 0, 0, 4, 48, 48, 0},
        {0x41u, 2u, 0, 0, 48, 4, 48, 0},
        {0x41u, 2u, 0, 0, 1, 1, 48, 0},
        {0x41u, 2u, 0, 0, 48, 48, 4, 0},
        {0x41u, 2u, 0, 0, 0, 48, 48, 0},
        {0x41u, 2u, 0, 0, 48, 0, 48, 0},
        {0x41u, 2u, 0, 0, 48, 48, 0, 0},
        {0x41u, 2u, 44 * 64, 8 * 64, 48, 48, 48, 0},
        {0x41u, 2u, 8 * 64, 44 * 64, 48, 48, 48, 0},
        {0x41u, 2u, -4 * 64, 8 * 64, 48, 48, 48, 0},
        {0x41u, 2u, 8 * 64, -4 * 64, 48, 48, 48, 0},
        {0x41u, 2u, 60 * 64, 8 * 64, 48, 48, 48, 0},
        {0x41u, 2u, -40 * 64, 8 * 64, 48, 48, 48, 0},
        {0x20u, 2u, 8 * 64, 8 * 64, 48, 48, 48, 0},
        {0x5fu, 2u, 8 * 64, 8 * 64, 48, 48, 48, 0},
        {0xffffu, 2u, 8 * 64, 8 * 64, 48, 48, 48, 0},
        {0x3042u, 2u, 8 * 64, 8 * 64, 48, 48, 48, 0},
        {0x10041u, 2u, 8 * 64, 8 * 64, 48, 48, 48, 0},
    };
    if (!fnt_fixture()) return;
    for (unsigned i = 0; i < 27u; i++) fnt_image_row(s_fnt_font, &draws[i]);
    (void)sceFontClose(s_fnt_font);
    (void)sceFontDoneLib(s_fnt_lib);
}

/* A closed font whose memory still holds what it held: its info and a second close. The run of
   hle-font-faults answered both for a font whose memory was cleared (0x8046000b and 0), while a character
   and a picture of such a font, or of one that is only zeros, stopped the thread that asked. So no
   character and no picture is asked of a closed font here, and nothing of a NULL one. */
static const FntRow k_fnt_closed_rows[] = {
    {"font-closed-close", FNT_CODE_WORDS}, {"font-closed-info", FNT_INFO_WORDS},
    {"font-closed-close-again", FNT_CODE_WORDS},
};
static void fnt_closed_group(void)
{
    if (!fnt_fixture()) return;
    fnt_begin();
    fnt_end_code(sceFontClose(s_fnt_font));
    fnt_info_row(s_fnt_font);
    fnt_recount();
    fnt_begin();
    fnt_end_code(sceFontClose(s_fnt_font));
}
/* No call is made on a library that is NULL, finished or not a library: sceFontOpenUserMemory with a font
   as the library stopped every user thread of a PSP-3000, the stronger guard thread included, until a power
   cycle (hle-font-faults, 2026-12-26, boot 408). For the same reason nothing here ends a library that has a
   font open or refuses the memory an open asks for: nobody has recorded either on a PSP. */

#define FNT_GROUP(name) {fnt_##name##_group, k_fnt_##name##_rows, sizeof(k_fnt_##name##_rows) / sizeof(k_fnt_##name##_rows[0])}
static const FntGroup k_fnt_groups[] = {
    FNT_GROUP(newlib), FNT_GROUP(char), FNT_GROUP(image), FNT_GROUP(open), FNT_GROUP(limit), FNT_GROUP(closed),
};

#else /* HLE_CASE_FONT_FAULTS */

/* One cell a group, so a fault costs only its own row. sceLibFont is a user-mode library, so a bad pointer
   here faults the cell's own user thread; no kernel call is given one. That was not enough for a wrong library:
   the cell after the last one below stopped the whole program, so it and the four of its kind behind it are
   gone, here and in hle-font-calls. */

enum { FNT_DO_CLOSE, FNT_DO_INFO, FNT_DO_CHAR, FNT_DO_IMAGE, FNT_DO_OPEN,
       FNT_DO_MEMORY_SIZE, FNT_DO_IMAGE_BAD, FNT_DO_NULL_OUT, FNT_DO_NEWLIB };
enum { FNT_THE_LIB, FNT_THE_FONT, FNT_ZEROS, FNT_CLEARED_FONT };
enum { FNT_FORMAT_5, FNT_FORMAT_BIG, FNT_NO_BUFFER };

typedef struct FntCell {
    FntRow row;
    int call;
    int what;
} FntCell;

static const FntCell k_fnt_cells[] = {
    {{"font-newlib-no-free", FNT_OPEN_WORDS}, FNT_DO_NEWLIB, 0},
    {{"font-image-format-5", FNT_IMAGE_WORDS}, FNT_DO_IMAGE_BAD, FNT_FORMAT_5},
    {{"font-image-format-ff", FNT_IMAGE_WORDS}, FNT_DO_IMAGE_BAD, FNT_FORMAT_BIG},
    {{"font-memory-size-0", FNT_OPEN_WORDS}, FNT_DO_MEMORY_SIZE, 0},
    {{"font-memory-size-16", FNT_OPEN_WORDS}, FNT_DO_MEMORY_SIZE, 16},
    {{"font-memory-half", FNT_OPEN_WORDS}, FNT_DO_MEMORY_SIZE, -2},
    {{"font-memory-null", FNT_OPEN_WORDS}, FNT_DO_MEMORY_SIZE, -1},
    {{"font-memory-zeros", FNT_OPEN_WORDS}, FNT_DO_MEMORY_SIZE, -3},
    {{"font-char-null-out", FNT_CODE_WORDS}, FNT_DO_NULL_OUT, FNT_DO_CHAR},
    {{"font-info-null-out", FNT_CODE_WORDS}, FNT_DO_NULL_OUT, FNT_DO_INFO},
    {{"font-image-null", FNT_CODE_WORDS}, FNT_DO_NULL_OUT, FNT_DO_IMAGE},
    {{"font-image-no-buffer", FNT_IMAGE_WORDS}, FNT_DO_IMAGE_BAD, FNT_NO_BUFFER},
    {{"font-cleared-info", FNT_INFO_WORDS}, FNT_DO_INFO, FNT_CLEARED_FONT},
    {{"font-cleared-char", FNT_CHAR_WORDS}, FNT_DO_CHAR, FNT_CLEARED_FONT},
    {{"font-cleared-image", FNT_IMAGE_WORDS}, FNT_DO_IMAGE, FNT_CLEARED_FONT},
    {{"font-cleared-close", FNT_CODE_WORDS}, FNT_DO_CLOSE, FNT_CLEARED_FONT},
    {{"font-zeros-info", FNT_INFO_WORDS}, FNT_DO_INFO, FNT_ZEROS},
    {{"font-zeros-char", FNT_CHAR_WORDS}, FNT_DO_CHAR, FNT_ZEROS},
    {{"font-zeros-close", FNT_CODE_WORDS}, FNT_DO_CLOSE, FNT_ZEROS},
    {{"font-lib-as-font-info", FNT_INFO_WORDS}, FNT_DO_INFO, FNT_THE_LIB},
    {{"font-lib-as-font-char", FNT_CHAR_WORDS}, FNT_DO_CHAR, FNT_THE_LIB},
    {{"font-lib-as-font-image", FNT_IMAGE_WORDS}, FNT_DO_IMAGE, FNT_THE_LIB},
    {{"font-lib-as-font-close", FNT_CODE_WORDS}, FNT_DO_CLOSE, FNT_THE_LIB},
    {{"font-font-as-lib-open", FNT_OPEN_WORDS}, FNT_DO_OPEN, FNT_THE_FONT},
};
#define FNT_CELLS (sizeof(k_fnt_cells) / sizeof(k_fnt_cells[0]))
static const FntCell *s_fnt_cell;
static uint8_t s_fnt_zero[4096] __attribute__((aligned(64)));

/* A library whose user gives no function to free with. */
static void fnt_cell_newlib(void)
{
    static FntLibParams params;
    uint32_t error = FNT_UNTOUCHED;
    fnt_reset();
    memset(&params, 0, sizeof(params));
    params.num_fonts = 4u;
    params.alloc_func = fnt_alloc;
    fnt_begin();
    const uint32_t lib = sceFontNewLib(&params, &error);
    if (lib == FNT_NOT_RESIDENT) s_fnt_no_library = 1;
    fnt_end_open(lib, error);
}

/* Bytes of a size: the whole font's first `size`, half of it (-2), none at a NULL address (-1), or
   4 KB of zeros (-3). */
static void fnt_cell_memory(int size)
{
    uint32_t error = FNT_UNTOUCHED;
    const void *memory = size == -1 ? NULL : size == -3 ? s_fnt_zero : s_fnt_file;
    const uint32_t bytes = size == -1 ? 0u : size == -2 ? s_fnt_file_size / 2u
                         : size == -3 ? sizeof(s_fnt_zero) : (uint32_t)size;
    fnt_recount();
    fnt_begin();
    const uint32_t font = sceFontOpenUserMemory(s_fnt_lib, memory, bytes, &error);
    fnt_end_open(font, error);
}

static void fnt_cell_null_out(int call)
{
    fnt_recount();
    fnt_begin();
    fnt_end_code(call == FNT_DO_CHAR ? sceFontGetCharInfo(s_fnt_font, 0x41u, NULL)
               : call == FNT_DO_INFO ? sceFontGetFontInfo(s_fnt_font, NULL)
                                     : sceFontGetCharGlyphImage(s_fnt_font, 0x41u, NULL));
}

/* The image row with a format the library does not list, or with no buffer at all: 10 words as
   fnt_image_row's, the canvas counted the same way. */
static void fnt_cell_image(int bad)
{
    uint32_t w[FNT_IMAGE_WORDS];
    FntImage image;
    memset(w, 0, sizeof(w));
    memset(&image, 0, sizeof(image));
    memset(s_fnt_canvas, 0, sizeof(s_fnt_canvas));
    image.format = bad == FNT_FORMAT_5 ? 5u : bad == FNT_FORMAT_BIG ? 0xffu : 2u;
    image.x64 = image.y64 = 8 * 64;
    image.width = image.height = image.bytes_per_line = 48;
    image.buffer = bad == FNT_NO_BUFFER ? NULL : s_fnt_canvas + FNT_CANVAS_AT;
    fnt_recount();
    fnt_begin();
    w[0] = (uint32_t)sceFontGetCharGlyphImage(s_fnt_font, 0x41u, &image);
    for (uint32_t i = 0; i < FNT_CANVAS; i++) w[1] += s_fnt_canvas[i] != 0u;
    w[6] = fnt_hash(s_fnt_canvas, FNT_CANVAS);
    w[8] = s_fnt_allocs;
    w[9] = s_fnt_frees;
    fnt_end(w[0], w);
}

static void fnt_cell_group(void)
{
    static const FntDraw draw = {0x41u, 2u, 8 * 64, 8 * 64, 48, 48, 48, 0};
    const FntCell *cell = s_fnt_cell;
    uint32_t error, font, handle;
    if (cell->call == FNT_DO_NEWLIB) {
        fnt_cell_newlib();
        return;
    }
    if (!fnt_fixture()) return;
    memset(s_fnt_zero, 0, sizeof(s_fnt_zero));
    handle = cell->what == FNT_THE_LIB ? s_fnt_lib : cell->what == FNT_ZEROS
           ? (uint32_t)(uintptr_t)s_fnt_zero : s_fnt_font;
    if (cell->what == FNT_CLEARED_FONT && cell->call <= FNT_DO_IMAGE) {
        /* Closed, and every block the library was given for the font cleared, as a reused heap can be. */
        const uint32_t from = fnt_offset(s_fnt_font);
        (void)sceFontClose(s_fnt_font);
        if (from < s_fnt_top) memset(s_fnt_arena + from, 0, s_fnt_top - from);
        fnt_recount();
    }
    switch (cell->call) {
        case FNT_DO_CLOSE: fnt_begin(); fnt_end_code(sceFontClose(handle)); break;
        case FNT_DO_INFO: fnt_info_row(handle); break;
        case FNT_DO_CHAR: fnt_char_row(handle, 0x41u); break;
        case FNT_DO_IMAGE: fnt_image_row(handle, &draw); break;
        case FNT_DO_OPEN:
            fnt_begin();
            font = fnt_open(handle, 1, 1u, &error);
            fnt_end_open(font, error);
            break;
        case FNT_DO_MEMORY_SIZE: fnt_cell_memory(cell->what); break;
        case FNT_DO_IMAGE_BAD: fnt_cell_image(cell->what); break;
        case FNT_DO_NULL_OUT: fnt_cell_null_out(cell->what); break;
        default: break;
    }
}
#endif

/* ---- the groups in their threads ---- */

static int fnt_worker(SceSize args, void *argp)
{
    (void)args;
    (*(const FntGroup *const *)argp)->run();
    s_fnt_finished = 1;
    return 0;
}

/* The rows a group did not reach. */
static void fnt_fill(const char *first, const char *rest)
{
    uint32_t w[FNT_WORDS_MAX];
    for (unsigned i = 0; i < FNT_WORDS_MAX; i++) w[i] = HLE_SENTINEL;
    const char *status = first;
    while (s_fnt_row < s_fnt_row_count) {
        fnt_end_as(status, HLE_SENTINEL, w);
        status = rest;
    }
}

/* Runs one group; 1 when it hung. */
static int fnt_run_group(const FntGroup *group, int allowed)
{
    s_fnt_rows = group->rows;
    s_fnt_row_count = group->count;
    s_fnt_row = 0u;
    s_fnt_begun = 0;
    s_fnt_finished = 0;
    if (!allowed) {
        fnt_fill("SKIP", "SKIP");
        return 0;
    }
    const SceUID thread = sceKernelCreateThread("nk_font_cells", fnt_worker, 0x30, 0x10000,
                                                PSP_THREAD_ATTR_USER | PSP_THREAD_ATTR_VFPU, NULL);
    if (thread < 0 || sceKernelStartThread(thread, sizeof(group), &group) < 0) {
        if (thread >= 0) (void)sceKernelDeleteThread(thread);
        fnt_fill("FAIL", "SKIP");
        return 0;
    }
    uint32_t progress = s_fnt_progress, still = 0u;
    int waited;
    for (;;) {
        SceUInt timeout = FNT_POLL_US;
        waited = sceKernelWaitThreadEnd(thread, &timeout);
        if ((uint32_t)waited != FNT_WAIT_TIMEOUT) break;
        still = progress == s_fnt_progress ? still + FNT_POLL_US : 0u;
        progress = s_fnt_progress;
        if (still >= FNT_STALL_US) break;
    }
    const int hung = !s_fnt_finished;
    if (!hung) {
        (void)sceKernelDeleteThread(thread);
    } else {
        const int ended = sceKernelTerminateDeleteThread(thread);
        if (ended < 0) {
            /* Code of this module could still run after an unload: module_stop refuses, nothing more is asked. */
            char step[48];
            snprintf(step, sizeof(step), "font-unsafe-thread-still-runs-%08x", (unsigned)ended);
            s_hle_main_thread = -1;
            hle_step(step);
            for (;;) (void)sceKernelSleepThread();
        }
    }
    fnt_fill(!hung ? "SKIP" : s_fnt_begun ? "HANG" : "TIMEOUT", "SKIP");
    return hung;
}

static int hle_run(void)
{
    uint32_t hangs = 0u, w[2];
    hle_step("font-file");
    const SceUID fd = sceIoOpen(FNT_FILE, PSP_O_RDONLY, 0);
    w[0] = fd >= 0 ? 1u : (uint32_t)fd;
    if (fd >= 0) {
        int got;
        while (s_fnt_file_size < FNT_FILE_CAP &&
               (got = sceIoRead(fd, s_fnt_file + s_fnt_file_size, FNT_FILE_CAP - s_fnt_file_size)) > 0) {
            s_fnt_file_size += (uint32_t)got;
        }
        (void)sceIoClose(fd);
    }
    w[1] = s_fnt_file_size;
    hle_record("font-file", s_fnt_file_size && s_fnt_file_size < FNT_FILE_CAP ? "PASS" : "FAIL", w[0], w, 2u);
#if PSP_ORACLE_CASE == HLE_CASE_FONT_CALLS
    for (uint32_t i = 0; i < sizeof(k_fnt_groups) / sizeof(k_fnt_groups[0]); i++) {
        hangs += (uint32_t)fnt_run_group(&k_fnt_groups[i], hangs < FNT_HANGS_MAX && !s_fnt_no_library);
    }
#else
    for (uint32_t i = 0; i < FNT_CELLS; i++) {
        s_fnt_cell = &k_fnt_cells[i];
        const FntGroup group = {fnt_cell_group, &s_fnt_cell->row, 1u};
        hangs += (uint32_t)fnt_run_group(&group, hangs < FNT_HANGS_MAX && !s_fnt_no_library);
    }
#endif
    w[0] = hangs;
    w[1] = (uint32_t)s_fnt_no_library;
    hle_record("font-hangs", s_fnt_no_library ? "FAIL" : "PASS", hangs, w, 2u);
    return !s_fnt_no_library;
}

#endif /* HLE_CASE_FONT_CALLS || HLE_CASE_FONT_FAULTS */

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
#ifdef HLE_PENDING
#define PENDING_MOVIE (PSP_ORACLE_CASE == 310 || PSP_ORACLE_CASE == 317 || PSP_ORACLE_CASE == 323 || \
                       PSP_ORACLE_CASE == 324 || PSP_ORACLE_CASE == 329 || PSP_ORACLE_CASE == 330)
#else
#define PENDING_MOVIE 0
#endif
/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_MPEG_LIFECYCLE || PSP_ORACLE_CASE == HLE_CASE_PSMF_PLAYER || \
    PSP_ORACLE_CASE == HLE_CASE_MPEG_YCBCR || PSP_ORACLE_CASE == HLE_CASE_MPEG_FEED || \
    PSP_ORACLE_CASE == HLE_CASE_MPEG_CSC16 || PSP_ORACLE_CASE == HLE_CASE_MPEG_REST || defined(HLE_PENDING) || \
    PSP_ORACLE_CASE == HLE_CASE_FIRST_CALLS || PSP_ORACLE_CASE == HLE_CASE_NET_TEARDOWN || \
    PSP_ORACLE_CASE == HLE_CASE_DISC_STAT || PSP_ORACLE_CASE == HLE_CASE_SOUND_CODECS || \
    PSP_ORACLE_CASE == HLE_CASE_MPEG_SIZES || \
    PSP_ORACLE_CASE == HLE_CASE_SAVEDATA_CODES

/* #6094: the movie calls. hle-mpeg-lifecycle (260) asks sceMpegInit and sceMpegFinish: twice, in the
   wrong order, with a live handle and before the first Init of a freshly loaded library.
   hle-psmf-player (261) walks one scePsmfPlayer from Create to Delete and reads its status after
   every call. hle-mpeg-ycbcr (262), hle-mpeg-feed (263), hle-mpeg-csc16 (305) and
   hle-mpeg-rest (301) are described at their own sections.

   scePsmfPlayer is an SDK library that games carry on their own disc; no PSPSDK header names a
   console module that exports it. The case therefore first asks which utility module, if any, brings
   the library, and every player cell is SKIP when none does. PSMF_PLAYER_PATH (and PSMF_LIB_PATH for
   the scePsmf library it uses) name a module file to load instead. Neither has a default: what they
   name is the operator's own, never part of this repository.

   The movie is built in RAM by mv_build_movie: 480x272 AVC pictures of one grey with three blocks of plain samples, in a PSMF of
   the project's own making. 261 writes it to host0 and removes it again.

   Every library call runs in a helper thread that the main thread waits for with a bound. A call that
   does not return is recorded TIMEOUT; the library is then in an unknown state, so no further call is
   made, every later cell is SKIP and the run completes as FAIL. Both libraries are imported weakly
   (attribute 0x0009), so the module loads before they exist; mv_linked tells whether the kernel has
   linked a stub, and an unlinked one is never called. */
#include <psputility_avmodules.h>
#include <psputility_modules.h>

/* The layout of PSPSDK's pspimport.s IMPORT_START and IMPORT_FUNC. */
/* The word is 0x00090000 for a weak import and 0x40010000, as in the PSPSDK, for a resident library. */
#define MV_LIBRARY(tag, name) MV_LIBRARY_AS(tag, name, "0x00090000")
#define MV_LIBRARY_AS(tag, name, word)                                                            \
    ".set push\n\t.set noreorder\n\t"                                                             \
    ".section .rodata.sceResident, \"a\"\n\t.word 0\n__stub_modulestr_" tag ":\n\t"               \
    ".asciz \"" name "\"\n\t.align 2\n\t"                                                         \
    ".section .lib.stub, \"a\", @progbits\n\t.global __stub_module_" tag "\n__stub_module_" tag ":\n\t" \
    ".word __stub_modulestr_" tag "\n\t.word " word "\n\t.word 0x5\n\t"                         \
    ".word __executable_start\n\t.word __executable_start\n\t.set pop\n\t"
#define MV_STUB(tag, nid, name)                                                                   \
    ".set push\n\t.set noreorder\n\t.section .sceStub.text, \"ax\", @progbits\n\t"                \
    ".globl " #name "\n\t.type " #name ", @function\n\t.ent " #name ", 0\n" #name ":\n\t"         \
    ".word __stub_module_" tag "\n\t.word " #nid "\n\t.end " #name "\n\t"                         \
    ".size " #name ", .-" #name "\n\t.section .rodata.sceNid, \"a\"\n\t.word " #nid "\n\t.set pop\n\t"

#define MV_WAIT_TIMEOUT 0x800201a8u
#define MV_NOT_CALLED 0xffffffffu
#define MV_CALL_LIMIT_US 5000000u
#if PSP_ORACLE_CASE == HLE_CASE_MPEG_CSC16
/* The helper thread of a call. In case 305 it is weaker than the main thread (0x20), so that a call that loops without
   waiting can't keep the main thread's limit from running. The other movie cases were measured with a helper as strong
   as the main thread and keep it: a call that loops there needs a power cycle. */
#define MV_CALL_PRIORITY 0x28
#else
#define MV_CALL_PRIORITY 0x20
#endif

typedef struct MvCall {
    uint32_t (*fn)(const uint32_t *a);
    uint32_t a[7];
    volatile uint32_t rc;
    volatile int done;
} MvCall;

static MvCall s_mv_call;
static volatile int s_mv_blocked;
static int s_mv_helper_failed;

static int mv_thread(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    s_mv_call.rc = s_mv_call.fn(s_mv_call.a);
    s_mv_call.done = 1;
    return 0;
}

/* One call after its durable step marker, bounded. MV_WAIT_TIMEOUT with s_mv_blocked set when it does
   not return; MV_NOT_CALLED once an earlier call has not. */
__attribute__((unused))
static uint32_t mv_call(const char *step, uint32_t (*fn)(const uint32_t *a), uint32_t a0, uint32_t a1,
                        uint32_t a2, uint32_t a3, uint32_t a4, uint32_t a5, uint32_t a6)
{
    if (s_mv_blocked) {
        return MV_NOT_CALLED;
    }
    if (step) {
        hle_step(step);
    }
    s_mv_call.fn = fn;
    s_mv_call.a[0] = a0;
    s_mv_call.a[1] = a1;
    s_mv_call.a[2] = a2;
    s_mv_call.a[3] = a3;
    s_mv_call.a[4] = a4;
    s_mv_call.a[5] = a5;
    s_mv_call.a[6] = a6;
    s_mv_call.rc = MV_NOT_CALLED;
    s_mv_call.done = 0;
    const SceUID thid = sceKernelCreateThread("nk-movie-call", mv_thread, MV_CALL_PRIORITY, 0x8000, 0, NULL);
    if (thid < 0) {
        s_mv_helper_failed = 1;
        return (uint32_t)thid;
    }
    const int started = sceKernelStartThread(thid, 0, NULL);
    if (started < 0) {
        s_mv_helper_failed = 1;
        (void)sceKernelDeleteThread(thid);
        return (uint32_t)started;
    }
    SceUInt timeout = MV_CALL_LIMIT_US;
    (void)sceKernelWaitThreadEnd(thid, &timeout);
    if (!s_mv_call.done) {
        /* The helper may hold the library's locks: no more calls into those modules. It, or the library, still
           uses this program, so module_stop has to refuse. Only case 263 tries to end the helper. */
        s_mv_blocked = 1;
        s_hle_restart_needed = 1;
#if PSP_ORACLE_CASE == HLE_CASE_MPEG_FEED
        (void)sceKernelTerminateDeleteThread(thid);
#endif
        return MV_WAIT_TIMEOUT;
    }
    timeout = MV_CALL_LIMIT_US;
    (void)sceKernelWaitThreadEnd(thid, &timeout);
    if (sceKernelDeleteThread(thid) < 0) s_mv_helper_failed = 1;
    return s_mv_call.rc;
}

/* The row of a call: SKIP when it was not made, TIMEOUT when it did not return. */
__attribute__((unused))
static void mv_row(const char *case_id, int made, uint32_t rc, const uint32_t *out, uint32_t count)
{
    const char *status = !made || rc == MV_NOT_CALLED ? "SKIP"
                         : s_mv_blocked && rc == MV_WAIT_TIMEOUT ? "TIMEOUT" : "PASS";
    hle_record(case_id, status, made ? rc : 0u, out, count);
}

/* 0: the stub is as built. 1: the kernel wrote a jump or a system call into it. 2: it wrote the
   placeholder of a library that is not there (jr ra with system call 0x15, or with none). */
static uint32_t mv_linked(const void *function, uint32_t nid)
{
    const volatile uint32_t *stub = (const volatile uint32_t *)function;
    sceKernelDcacheWritebackInvalidateAll();
    const uint32_t first = stub[0], second = stub[1];
    if (second == nid) {
        return 0u;
    }
    if ((first >> 26) == 2u) {
        return 1u;
    }
    if (first == 0x03E00008u && (second & 0x3Fu) == 0x0Cu && ((second >> 6) & 0xFFFFFu) != 0x15u) {
        return 1u;
    }
    return 2u;
}

#if PSP_ORACLE_CASE != HLE_CASE_FIRST_CALLS && PSP_ORACLE_CASE != HLE_CASE_NET_TEARDOWN && \
    PSP_ORACLE_CASE != HLE_CASE_DISC_STAT && PSP_ORACLE_CASE != HLE_CASE_SOUND_CODECS && \
    PSP_ORACLE_CASE != HLE_CASE_SAVEDATA_CODES && (!defined(HLE_PENDING) || PENDING_MOVIE)
#if PSP_ORACLE_CASE == 310 || PSP_ORACLE_CASE == HLE_CASE_MPEG_SIZES
#define MV_REST_STUBS \
        MV_STUB("mv_sceMpeg", 0xF8DCB679, nkMpegQueryAtracEsSize) \
        MV_STUB("mv_sceMpeg", 0xE1CE83A7, nkMpegGetAtracAu) \
        MV_STUB("mv_sceMpeg", 0x800C44DF, nkMpegAtracDecode) \
        MV_STUB("mv_sceMpeg", 0x0558B075, nkMpegAvcCopyYCbCr)
#elif PSP_ORACLE_CASE == 323
#define MV_REST_STUBS MV_STUB("mv_sceMpeg", 0x4571CC64, nkMpegAvcDecodeFlush)
#elif PSP_ORACLE_CASE == HLE_CASE_MPEG_REST
/* sceMpeg: every case loads it. 260, 262, 263, 301 and 305 call it, the last four with the calls below the first
   eight, and 301 with eight more. */
#define MV_REST_STUBS \
        MV_STUB("mv_sceMpeg", 0xC02CF6B5, nkMpegQueryPcmEsSize) \
        MV_STUB("mv_sceMpeg", 0x8C1E027D, nkMpegGetPcmAu) \
        MV_STUB("mv_sceMpeg", 0x01977054, nkMpegGetUserdataAu) \
        MV_STUB("mv_sceMpeg", 0x9DCFB7EA, nkMpegChangeGetAuMode) \
        MV_STUB("mv_sceMpeg", 0x500F0429, nkMpegFlushStream) \
        MV_STUB("mv_sceMpeg", 0x707B7629, nkMpegFlushAllStream) \
        MV_STUB("mv_sceMpeg", 0x0558B075, nkMpegAvcCopyYCbCr) \
        MV_STUB("mv_sceMpeg", 0x4571CC64, nkMpegAvcDecodeFlush)
#else
#define MV_REST_STUBS
#endif
/* Cases 262, 263, 301 and 305 share the direct decode path. */
#if PSP_ORACLE_CASE != HLE_CASE_MPEG_YCBCR && PSP_ORACLE_CASE != HLE_CASE_MPEG_FEED && \
    PSP_ORACLE_CASE != HLE_CASE_MPEG_CSC16 && PSP_ORACLE_CASE != HLE_CASE_MPEG_REST && !PENDING_MOVIE && \
    PSP_ORACLE_CASE != HLE_CASE_MPEG_SIZES
#define MV_MORE_STUBS
#else
#define MV_MORE_STUBS \
        MV_STUB("mv_sceMpeg", 0xB240A59E, nkMpegRingbufferPut) \
        MV_STUB("mv_sceMpeg", 0xB5F6DC87, nkMpegRingbufferAvailableSize) \
        MV_STUB("mv_sceMpeg", 0x21FF80E4, nkMpegQueryStreamOffset) \
        MV_STUB("mv_sceMpeg", 0x611E9E11, nkMpegQueryStreamSize) \
        MV_STUB("mv_sceMpeg", 0x42560F23, nkMpegRegistStream) \
        MV_STUB("mv_sceMpeg", 0x591A4AA2, nkMpegUnRegistStream) \
        MV_STUB("mv_sceMpeg", 0xA780CF7E, nkMpegMallocAvcEsBuf) \
        MV_STUB("mv_sceMpeg", 0xCEB870B1, nkMpegFreeAvcEsBuf) \
        MV_STUB("mv_sceMpeg", 0x167AFD9E, nkMpegInitAu) \
        MV_STUB("mv_sceMpeg", 0xFE246728, nkMpegGetAvcAu) \
        MV_STUB("mv_sceMpeg", 0xA11C7026, nkMpegAvcDecodeMode) \
        MV_STUB("mv_sceMpeg", 0x0E3C2E9D, nkMpegAvcDecode) \
        MV_STUB("mv_sceMpeg", 0x740FCCD1, nkMpegAvcDecodeStop) \
        MV_YCBCR_STUBS
#if PSP_ORACLE_CASE == HLE_CASE_MPEG_FEED
#define MV_YCBCR_STUBS
#else
#define MV_YCBCR_STUBS \
        MV_STUB("mv_sceMpeg", 0x0F6C18D7, nkMpegAvcDecodeDetail) \
        MV_STUB("mv_sceMpeg", 0x211A057C, nkMpegAvcQueryYCbCrSize) \
        MV_STUB("mv_sceMpeg", 0x67179B1B, nkMpegAvcInitYCbCr) \
        MV_STUB("mv_sceMpeg", 0xF0EB1125, nkMpegAvcDecodeYCbCr) \
        MV_STUB("mv_sceMpeg", 0xF2930C9C, nkMpegAvcDecodeStopYCbCr) \
        MV_STUB("mv_sceMpeg", 0x31BD0272, nkMpegAvcCsc) \
        MV_REST_STUBS
#endif
#endif
__asm__(MV_LIBRARY("mv_sceMpeg", "sceMpeg")
        MV_STUB("mv_sceMpeg", 0x682A619B, nkMpegInit)
        MV_STUB("mv_sceMpeg", 0x874624D6, nkMpegFinish)
        MV_STUB("mv_sceMpeg", 0xD7A29F46, nkMpegRingbufferQueryMemSize)
        MV_STUB("mv_sceMpeg", 0x37295ED8, nkMpegRingbufferConstruct)
        MV_STUB("mv_sceMpeg", 0x13407F13, nkMpegRingbufferDestruct)
        MV_STUB("mv_sceMpeg", 0xC132E22F, nkMpegQueryMemSize)
        MV_STUB("mv_sceMpeg", 0xD8C5F121, nkMpegCreate)
        MV_STUB("mv_sceMpeg", 0x606A4649, nkMpegDelete)
        MV_MORE_STUBS
        ".text\n");
uint32_t nkMpegInit(void);

#if PSP_ORACLE_CASE != HLE_CASE_MPEG_SIZES
static uint32_t mv_load_av(const uint32_t *a) { return (uint32_t)sceUtilityLoadAvModule((int)a[0]); }
static uint32_t mv_unload_av(const uint32_t *a) { return (uint32_t)sceUtilityUnloadAvModule((int)a[0]); }
#endif

#if PSP_ORACLE_CASE != HLE_CASE_MPEG_FEED && PSP_ORACLE_CASE != HLE_CASE_MPEG_SIZES
/* The AV codec and mpegbase, which sceMpeg needs. out0, out1: the two results; out2, out3: whether
   sceMpeg is linked before and after. */
static int mv_load_mpeg(const char *case_id)
{
    uint32_t out[4];
    out[2] = mv_linked((const void *)nkMpegInit, 0x682A619Bu);
    out[0] = mv_call(case_id, mv_load_av, PSP_AV_MODULE_AVCODEC, 0, 0, 0, 0, 0, 0);
    out[1] = mv_call(NULL, mv_load_av, PSP_AV_MODULE_MPEGBASE, 0, 0, 0, 0, 0, 0);
    out[3] = mv_linked((const void *)nkMpegInit, 0x682A619Bu);
    mv_row(case_id, 1, out[1], out, 4);
    return out[3] == 1u && !s_mv_blocked;
}

static void mv_unload_mpeg(const char *case_id)
{
    uint32_t out[2];
    out[0] = mv_call(case_id, mv_unload_av, PSP_AV_MODULE_MPEGBASE, 0, 0, 0, 0, 0, 0);
    out[1] = mv_call(NULL, mv_unload_av, PSP_AV_MODULE_AVCODEC, 0, 0, 0, 0, 0, 0);
    mv_row(case_id, 1, out[0], out, 2);
}

#endif

#if PSP_ORACLE_CASE != HLE_CASE_MPEG_LIFECYCLE
/* PP_MOVIE_BEGIN: plain C, also built on the host by tools/test_psp_oracle.py. */
#define MV_PACK 2048u
#if defined(HLE_CASE_MPEG_SIZES) && PSP_ORACLE_CASE == HLE_CASE_MPEG_SIZES
#define MV_SIZES 1
#endif
#if defined(HLE_CASE_MPEG_FEED) && PSP_ORACLE_CASE == HLE_CASE_MPEG_FEED
#define MV_PICTURES 4u
#define MV_GROUP 4u
#else
#if PSP_ORACLE_CASE == 310
#define MV_PICTURES 210u
#else
#define MV_PICTURES 60u
#endif
#define MV_GROUP 15u
#endif
#define MV_FIRST_PTS 90000u
#define MV_PICTURE_PTS 3003u
#ifdef MV_SIZES
/* hle-mpeg-sizes (352) builds many movies. Columns and rows are in macroblocks; `crop` is how many lines the stream cuts off
   below; `weight` is how many macroblocks of a flat picture are plain samples, 384 bytes each. In a `named` movie the first
   four pictures tell columns and rows apart, in Y and then in both colours. Every other picture n is one grey, Y 32 + 3n. */
typedef struct MzMovie {
    uint32_t columns, rows, crop, pictures, named, weight;
} MzMovie;
enum { MZ_FLAT, MZ_COLUMNS, MZ_ROWS, MZ_TINT_COLUMNS, MZ_TINT_ROWS };
#define MZ_MOST_PICTURES 35u
static MzMovie s_mz;
static uint32_t s_mz_unit_bytes[MZ_MOST_PICTURES];    /* each picture's size in the stream */
static uint32_t s_mz_unit_pack[MZ_MOST_PICTURES];     /* and the pack that holds its last byte, 0 the first one */

static uint32_t mz_movie_kind(uint32_t number)
{
    return s_mz.named && number < 4u ? MZ_COLUMNS + number : MZ_FLAT;
}

static uint32_t mz_movie_luma(uint32_t number, uint32_t x, uint32_t y)
{
    const uint32_t kind = mz_movie_kind(number);
    return kind == MZ_COLUMNS ? 40u + 5u * (x >> 4) + 2u * (x & 15u) : kind == MZ_ROWS ? 40u + 8u * (y >> 4) + (y & 15u)
           : kind == MZ_FLAT ? 32u + 3u * number : 126u;
}

/* Cb and Cr, which are the same. x and y count pixels, two to a sample. */
static uint32_t mz_movie_tint(uint32_t number, uint32_t x, uint32_t y)
{
    const uint32_t kind = mz_movie_kind(number);
    return kind == MZ_TINT_COLUMNS ? 97u + 2u * (x >> 4) + (x >> 1 & 3u)
           : kind == MZ_TINT_ROWS ? 97u + 3u * (y >> 4) + (y >> 1 & 7u) : 128u;
}

#define MV_COLUMNS s_mz.columns
#define MV_ROWS s_mz.rows
#define MV_COUNT s_mz.pictures
#define MV_STREAM_CAP (MV_GROUP * 0x5400u)
#define MV_MOVIE_CAP (MV_PACK * 400u)
#else
#define MV_COLUMNS 30u
#define MV_ROWS 17u
#define MV_COUNT MV_PICTURES
#define MV_STREAM_CAP (MV_GROUP * MV_PACK)
#define MV_MOVIE_CAP (MV_PACK * (1u + 2u * MV_PICTURES))
#endif
static uint8_t s_mv_movie[MV_MOVIE_CAP] __attribute__((aligned(64)));
static uint32_t s_mv_movie_bytes;

typedef struct MvBits {
    uint8_t *to;
    uint32_t used;    /* bytes written */
    uint32_t held;    /* bits not written yet */
    uint32_t count;
    uint32_t zeros;   /* zero bytes in a row, for the emulation prevention byte */
} MvBits;

static void mv_byte(MvBits *b, uint8_t value)
{
    if (b->zeros >= 2u && value <= 3u) {
        b->to[b->used++] = 3u;
        b->zeros = 0u;
    }
    b->to[b->used++] = value;
    b->zeros = value ? 0u : b->zeros + 1u;
}

static void mv_bits(MvBits *b, uint32_t value, uint32_t count)
{
    for (; count > 0u; count--) {
        b->held = (b->held << 1) | ((value >> (count - 1u)) & 1u);
        if (++b->count == 8u) {
            mv_byte(b, (uint8_t)b->held);
            b->held = b->count = 0u;
        }
    }
}

static void mv_ue(MvBits *b, uint32_t value)
{
    uint32_t length = 0u;
    for (; ((value + 1u) >> (length + 1u)) != 0u; length++) {
    }
    mv_bits(b, 0u, length);
    mv_bits(b, value + 1u, length + 1u);
}

static void mv_unit(MvBits *b, uint8_t header)
{
    static const uint8_t start[4] = {0, 0, 0, 1};
    memcpy(b->to + b->used, start, sizeof(start));
    b->used += sizeof(start);
    b->zeros = 0u;
    mv_byte(b, header);
}

static void mv_end_unit(MvBits *b)
{
    mv_bits(b, 1u, 1u);
    for (; b->count != 0u;) {
        mv_bits(b, 0u, 1u);
    }
}

#ifdef MV_SIZES
/* Plain samples in the top row or the left column of a picture that names columns or rows. */
static uint32_t mz_plain(uint32_t number, uint32_t x, uint32_t y)
{
    const uint32_t kind = mz_movie_kind(number);
    return kind == MZ_COLUMNS || kind == MZ_TINT_COLUMNS ? y == 0u
           : kind == MZ_ROWS || kind == MZ_TINT_ROWS ? x == 0u : y * s_mz.columns + x < s_mz.weight;
}

/* Every other macroblock continues its neighbours: from above, from the left, or their mean. */
static void mz_macroblock(MvBits *b, uint32_t number, uint32_t x, uint32_t y)
{
    const uint32_t kind = mz_movie_kind(number);
    if (mz_plain(number, x, y)) {
        mv_ue(b, 25u);              /* I_PCM */
        for (; b->count != 0u;) {
            mv_bits(b, 0u, 1u);
        }
        for (uint32_t i = 0u; i < 256u; i++) {
            mv_byte(b, (uint8_t)mz_movie_luma(number, 16u * x + (i & 15u), 16u * y + (i >> 4)));
        }
        for (uint32_t i = 0u; i < 128u; i++) {
            mv_byte(b, (uint8_t)mz_movie_tint(number, 16u * x + 2u * (i & 7u), 16u * y + 2u * (i >> 3 & 7u)));
        }
        return;
    }
    const uint32_t down = kind == MZ_COLUMNS || kind == MZ_TINT_COLUMNS, across = kind == MZ_ROWS || kind == MZ_TINT_ROWS;
    mv_ue(b, down ? 1u : across ? 2u : 3u);    /* I_16x16 without coefficients: vertical, horizontal, mean */
    mv_ue(b, down ? 2u : across ? 1u : 0u);    /* the same for the colours */
    mv_ue(b, 0u);
    if ((x > 0u && mz_plain(number, x - 1u, y)) || (y > 0u && mz_plain(number, x, y - 1u))) {
        mv_bits(b, 3u, 6u);         /* "no coefficients" beside plain samples */
    } else {
        mv_bits(b, 1u, 1u);
    }
}
#else
/* The three macroblocks of plain samples in a picture: which one (1 to 3) is at (x, y), or 0. */
static uint32_t mv_plain_block(uint32_t x, uint32_t y)
{
    return x == 0u && y == 0u ? 1u : x == 1u && y == 1u ? 2u : x == 6u && y == 6u ? 3u : 0u;
}

/* Its samples: a luma ramp that moves up by one with each picture, and one colour. */
static uint8_t mv_plain_luma(uint32_t x, uint32_t y, uint32_t number)
{
    return (uint8_t)(40u + 4u * x + 6u * y + (number & 7u));
}

static void mv_plain_samples(MvBits *b, uint32_t block, uint32_t number)
{
    static const uint8_t colour[3][2] = {{90, 200}, {170, 90}, {110, 60}};
    for (; b->count != 0u;) {
        mv_bits(b, 0u, 1u);
    }
    for (uint32_t i = 0u; i < 256u; i++) {
        mv_byte(b, mv_plain_luma(i & 15u, i >> 4, number));
    }
    for (uint32_t i = 0u; i < 128u; i++) {
        mv_byte(b, colour[block - 1u][i >> 6]);
    }
}
#endif

/* One access unit: delimiter, parameter sets and an IDR picture (30x17 macroblocks but in case 352), each
   intra 16x16 with DC prediction and no residual, which decodes to one grey. Three of them are plain
   samples instead, and the deblocking filter is off, so those samples stay as given. */
static uint32_t mv_access_unit(uint8_t *to, uint32_t number)
{
    MvBits b = {to, 0u, 0u, 0u, 0u};
    mv_unit(&b, 0x09);              /* access unit delimiter, I pictures */
    mv_bits(&b, 0u, 3u);
    mv_end_unit(&b);
    mv_unit(&b, 0x27);              /* sequence parameter set: Main profile, level 2.1 */
    mv_bits(&b, 77u, 8u);
    mv_bits(&b, 0x40u, 8u);
    mv_bits(&b, 21u, 8u);
    mv_ue(&b, 0u);                  /* its id */
    mv_ue(&b, 0u);                  /* frame numbers of 4 bits */
    mv_ue(&b, 2u);                  /* output order is decoding order */
    mv_ue(&b, 1u);                  /* one reference frame */
    mv_bits(&b, 0u, 1u);
    mv_ue(&b, MV_COLUMNS - 1u);
    mv_ue(&b, MV_ROWS - 1u);
    mv_bits(&b, 1u, 1u);            /* frames only */
    mv_bits(&b, 1u, 1u);            /* direct 8x8 inference */
#ifdef MV_SIZES
    mv_bits(&b, s_mz.crop != 0u, 1u);
    if (s_mz.crop != 0u) {
        mv_ue(&b, 0u);
        mv_ue(&b, 0u);
        mv_ue(&b, 0u);
        mv_ue(&b, s_mz.crop / 2u);  /* below, in pairs of lines */
    }
#else
    mv_bits(&b, 0u, 1u);            /* no cropping */
#endif
    mv_bits(&b, 0u, 1u);            /* no usability information */
    mv_end_unit(&b);
    mv_unit(&b, 0x28);              /* picture parameter set: CAVLC, one slice group */
    mv_ue(&b, 0u);
    mv_ue(&b, 0u);
    mv_bits(&b, 0u, 2u);
    mv_ue(&b, 0u);
    mv_ue(&b, 0u);
    mv_ue(&b, 0u);
    mv_bits(&b, 0u, 3u);            /* no weighted prediction */
    mv_ue(&b, 0u);
    mv_ue(&b, 0u);
    mv_ue(&b, 0u);
    mv_bits(&b, 4u, 3u);
    mv_end_unit(&b);
#if PSP_ORACLE_CASE == HLE_CASE_MPEG_REST || defined(MV_SIZES)
    /* A note of a length of its own, so that an access unit's size names it. */
    mv_unit(&b, 0x06);
    mv_bits(&b, 5u, 8u);
    mv_bits(&b, 16u + 2u * number, 8u);
    for (uint32_t i = 0u; i < 16u + 2u * number; i++) {
        mv_bits(&b, 0xA5u, 8u);
    }
    mv_end_unit(&b);
#endif
    mv_unit(&b, 0x25);              /* IDR slice */
    mv_ue(&b, 0u);
    mv_ue(&b, 7u);
    mv_ue(&b, 0u);
    mv_bits(&b, 0u, 4u);
    mv_ue(&b, number & 1u);
    mv_bits(&b, 0u, 2u);
    mv_ue(&b, 0u);
    mv_ue(&b, 1u);
    for (uint32_t i = 0u; i < MV_COLUMNS * MV_ROWS; i++) {
        const uint32_t x = i % MV_COLUMNS, y = i / MV_COLUMNS;
#ifdef MV_SIZES
        mz_macroblock(&b, number, x, y);
#else
        const uint32_t block = mv_plain_block(x, y);
        if (block != 0u) {
            mv_ue(&b, 25u);         /* I_PCM */
            mv_plain_samples(&b, block, number);
            continue;
        }
        mv_ue(&b, 3u);              /* I_16x16, DC, no coefficients */
        mv_ue(&b, 0u);
        mv_ue(&b, 0u);
        if ((x > 0u && mv_plain_block(x - 1u, y) != 0u) || (y > 0u && mv_plain_block(x, y - 1u) != 0u)) {
            mv_bits(&b, 3u, 6u);    /* "no coefficients" beside plain samples */
        } else {
            mv_bits(&b, 1u, 1u);
        }
#endif
    }
    mv_end_unit(&b);
    return b.used;
}

static void mv_be32(uint8_t *to, uint32_t value)
{
    to[0] = (uint8_t)(value >> 24);
    to[1] = (uint8_t)(value >> 16);
    to[2] = (uint8_t)(value >> 8);
    to[3] = (uint8_t)value;
}

static void mv_stamp(uint8_t *to, uint32_t kind, uint32_t time)
{
    to[0] = (uint8_t)(kind | ((time >> 29) & 0x0Eu) | 1u);
    to[1] = (uint8_t)(time >> 22);
    to[2] = (uint8_t)((time >> 14) | 1u);
    to[3] = (uint8_t)(time >> 7);
    to[4] = (uint8_t)((time << 1) | 1u);
}

static void mv_pack_header(uint8_t *p, uint32_t clock)
{
    mv_be32(p, 0x1BAu);
    p[4] = (uint8_t)(0x44u | ((clock >> 27) & 0x38u) | ((clock >> 28) & 3u));
    p[5] = (uint8_t)(clock >> 20);
    p[6] = (uint8_t)(((clock >> 12) & 0xF8u) | 4u | ((clock >> 13) & 3u));
    p[7] = (uint8_t)(clock >> 5);
    p[8] = (uint8_t)(((clock << 3) & 0xF8u) | 4u);
    p[9] = 1u;
    p[10] = (uint8_t)(25000u >> 14);
    p[11] = (uint8_t)(25000u >> 6);
    p[12] = (uint8_t)((25000u << 2) | 3u);
    p[13] = 0xF8u;
}

/* The bytes of a group's first pack before its pictures: pack, system header, table, PES header. */
#ifdef MV_SIZES
#define MV_IN_GROUP group
#else
#define MV_IN_GROUP MV_GROUP
#endif
#define MV_TABLE_BYTES (18u + 4u * MV_IN_GROUP)
#define MV_FIRST_HEAD (14u + 18u + 6u + MV_TABLE_BYTES + 22u)

/* A group of pictures as packs from `p` on; returns how many. The pictures run through the packs without
   a gap, and only the last pack is padded. The first pack has a system header and, in a private stream 2
   packet, the table of the group: 01, the stream, the packs in which the first four pictures end, four
   zero bytes, the length and number of the entries, and the size of each picture, with 0x00800000 on
   all but the last. sceMpegGetAvcAu takes a picture's size from there: without the table it answered
   0x80618001 on a PSP for every picture (case 262, boot 404). The layout is the one of the public movie
   tests/video/mpeg/test.pmf of PSPAutotests, whose recorded sizes are the entries of its tables. */
static uint32_t mv_group(uint8_t *p, uint32_t first)
{
    static const uint8_t system[18] = {0, 0, 1, 0xBB, 0, 12, 0x80, 0xC3, 0x51, 0x80, 0xF0, 0x7F,
                                       0xB9, 0xE0, 0x55, 0xBD, 0xE0, 8};
    static uint8_t stream[MV_STREAM_CAP];
#ifdef MV_SIZES
    const uint32_t group = s_mz.pictures - first < MV_GROUP ? s_mz.pictures - first : MV_GROUP;
#endif
    const uint32_t pts = MV_FIRST_PTS + first * MV_PICTURE_PTS;
    const uint32_t room = MV_PACK - MV_FIRST_HEAD, later = MV_PACK - 14u - 9u;
    uint32_t used = 0u;
    uint8_t *table = p + 14u + sizeof(system);
    memcpy(p + 14, system, sizeof(system));
    mv_be32(table, 0x1BFu);
    table[5] = (uint8_t)MV_TABLE_BYTES;
    table[6] = 1u;
    table[7] = 0xE0u;
    table[21] = (uint8_t)(2u + 4u * MV_IN_GROUP);
    table[23] = (uint8_t)MV_IN_GROUP;
    for (uint32_t i = 0u; i < MV_IN_GROUP; i++) {
        const uint32_t size = mv_access_unit(stream + used, first + i);
        used += size;
        mv_be32(table + 24u + 4u * i, size | (i + 1u < MV_IN_GROUP ? 0x00800000u : 0u));
#ifdef MV_SIZES
        s_mz_unit_bytes[first + i] = size;
        s_mz_unit_pack[first + i] = s_mv_movie_bytes / MV_PACK - 1u + (used <= room ? 0u : (used - room + later - 1u) / later);
#endif
        if (i < 4u) {
            table[9u + 2u * i] = (uint8_t)(used <= room ? 0u : (used - room + later - 1u) / later);
        }
    }
    const uint32_t packs = 1u + (used - room + later - 1u) / later;
    uint32_t done = 0u;
    for (uint32_t n = 0u; n < packs; n++, p += MV_PACK) {
        uint32_t at = n == 0u ? MV_FIRST_HEAD - 22u : 14u;
        const uint32_t head = n == 0u ? 22u : 9u;
        uint32_t size = MV_PACK - at - head;
        if (size > used - done) {
            size = used - done;
        }
        mv_pack_header(p, 10000u + (first + n * MV_IN_GROUP / packs) * MV_PICTURE_PTS);
        mv_be32(p + at, 0x1E0u);
        uint32_t rest = MV_PACK - at - head - size;
        const uint32_t stuffing = rest < 6u ? rest : 0u;    /* too small for a padding packet */
        p[at + 4u] = (uint8_t)((head - 6u + stuffing + size) >> 8);
        p[at + 5u] = (uint8_t)(head - 6u + stuffing + size);
        p[at + 6u] = 0x81u;
        p[at + 7u] = n == 0u ? 0xC1u : 0u;
        p[at + 8u] = (uint8_t)(head - 9u + stuffing);
        if (n == 0u) {
            mv_stamp(p + at + 9u, 0x30u, pts);
            mv_stamp(p + at + 14u, 0x10u, pts - MV_PICTURE_PTS);
            p[at + 19u] = 0x1Eu;    /* the decoder's buffer: 85 KiB */
            p[at + 20u] = 0x60u;
            p[at + 21u] = 0x55u;
        }
        at += head;
        memset(p + at, 0xFF, stuffing);
        at += stuffing;
        memcpy(p + at, stream + done, size);
        done += size;
        at += size;
        rest -= stuffing;
        if (rest != 0u) {
            mv_be32(p + at, 0x1BEu);
            p[at + 4u] = (uint8_t)((rest - 6u) >> 8);
            p[at + 5u] = (uint8_t)(rest - 6u);
            memset(p + at + 6u, 0xFF, rest - 6u);
        }
    }
    return packs;
}

/* The 2048-byte PSMF header with one AVC stream, then the groups. */
static void mv_build_movie(void)
{
    const uint32_t last = MV_FIRST_PTS + MV_COUNT * MV_PICTURE_PTS;
    uint8_t *h = s_mv_movie;
    memset(s_mv_movie, 0, sizeof(s_mv_movie));
    s_mv_movie_bytes = MV_PACK;
    for (uint32_t i = 0u; i < MV_COUNT; i += MV_GROUP) {
        s_mv_movie_bytes += MV_PACK * mv_group(s_mv_movie + s_mv_movie_bytes, i);
    }
    memcpy(h, "PSMF0014", 8);
    mv_be32(h + 0x08, MV_PACK);
    mv_be32(h + 0x0C, s_mv_movie_bytes - MV_PACK);
    mv_be32(h + 0x50, 0x3Eu);
    mv_be32(h + 0x56, MV_FIRST_PTS);
    mv_be32(h + 0x5C, last);
    mv_be32(h + 0x60, 25000u);
    mv_be32(h + 0x64, 90000u);
    h[0x68] = 1u;
    h[0x69] = 1u;
    mv_be32(h + 0x6A, 0x24u);
    mv_be32(h + 0x70, MV_FIRST_PTS);
    mv_be32(h + 0x76, last);
    h[0x7B] = 1u;
    mv_be32(h + 0x7C, 0x12u);
    h[0x81] = 1u;                   /* one stream */
    h[0x82] = 0xE0u;
    h[0x84] = 0x20u;
    h[0x85] = 0x55u;
    h[0x8E] = (uint8_t)MV_COLUMNS;  /* 480x272 in macroblocks */
    h[0x8F] = (uint8_t)MV_ROWS;
}
/* PP_MOVIE_END */
#endif

#endif /* sceMpeg imports */
#endif /* the movie cases' shared part */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_MPEG_LIFECYCLE

uint32_t nkMpegFinish(void);
uint32_t nkMpegRingbufferQueryMemSize(int packets);
uint32_t nkMpegRingbufferConstruct(void *ring, int packets, void *data, int size, void *callback, void *arg);
uint32_t nkMpegRingbufferDestruct(void *ring);
uint32_t nkMpegQueryMemSize(int mode);
uint32_t nkMpegCreate(void **mpeg, void *data, int size, void *ring, int frame_width, int mode, int ddrtop);
uint32_t nkMpegDelete(void **mpeg);

#define ML_PACKETS 32
#define ML_RING_CAP (128u << 10)
#define ML_MPEG_CAP (256u << 10)

static uint8_t s_ml_ring_data[ML_RING_CAP] __attribute__((aligned(64)));
static uint8_t s_ml_mpeg_data[ML_MPEG_CAP] __attribute__((aligned(64)));
static uint32_t s_ml_ring[32] __attribute__((aligned(64)));
static void *s_ml_mpeg;
static int s_ml_linked, s_ml_ring_live, s_ml_live;
static uint32_t s_ml_ring_size, s_ml_mpeg_size;

/* The ring's data callback. No cell puts data, so it is never due. */
static int ml_ring_callback(void *data, int packets, void *arg)
{
    (void)data;
    (void)packets;
    (void)arg;
    return 0;
}

static uint32_t ml_init(const uint32_t *a) { (void)a; return nkMpegInit(); }
static uint32_t ml_finish(const uint32_t *a) { (void)a; return nkMpegFinish(); }
static uint32_t ml_ring_query(const uint32_t *a) { return nkMpegRingbufferQueryMemSize((int)a[0]); }
static uint32_t ml_query(const uint32_t *a) { return nkMpegQueryMemSize((int)a[0]); }
static uint32_t ml_construct(const uint32_t *a)
{
    return nkMpegRingbufferConstruct(s_ml_ring, ML_PACKETS, s_ml_ring_data, (int)a[0], (void *)ml_ring_callback, s_ml_ring);
}
static uint32_t ml_destruct(const uint32_t *a) { (void)a; return nkMpegRingbufferDestruct(s_ml_ring); }
static uint32_t ml_create(const uint32_t *a)
{
    return nkMpegCreate(&s_ml_mpeg, s_ml_mpeg_data, (int)a[0], s_ml_ring, 512, 0, 0);
}
static uint32_t ml_delete(const uint32_t *a) { (void)a; return nkMpegDelete(&s_ml_mpeg); }

/* A call that takes nothing and whose result is the row. */
static void ml_plain(const char *case_id, uint32_t (*fn)(const uint32_t *a))
{
    const int made = s_ml_linked && !s_mv_blocked;
    const uint32_t rc = made ? mv_call(case_id, fn, 0, 0, 0, 0, 0, 0, 0) : 0u;
    mv_row(case_id, made, rc, NULL, 0);
}

/* The two size queries. out0: the ring's, out1: the library's for mode 0. */
static void ml_sizes(const char *case_id)
{
    uint32_t out[2] = {0, 0};
    const int made = s_ml_linked && !s_mv_blocked;
    if (made) {
        out[0] = mv_call(case_id, ml_ring_query, ML_PACKETS, 0, 0, 0, 0, 0, 0);
        out[1] = mv_call(NULL, ml_query, 0, 0, 0, 0, 0, 0, 0);
        if (out[0] > 0u && out[0] <= ML_RING_CAP && out[1] > 0u && out[1] <= ML_MPEG_CAP) {
            s_ml_ring_size = out[0];
            s_ml_mpeg_size = out[1];
        }
    }
    mv_row(case_id, made, made ? out[1] : 0u, out, 2);
}

/* A ring and a handle over the probe's own buffers. out0: the ring's result, out1: whether the handle
   word was written. The row's result is sceMpegCreate's. */
static void ml_make(const char *case_id)
{
    uint32_t out[2] = {0, 0}, rc = 0;
    const int made = s_ml_linked && !s_mv_blocked && s_ml_ring_size != 0u && !s_ml_live && !s_ml_ring_live;
    if (made) {
        memset(s_ml_ring, 0, sizeof(s_ml_ring));
        memset(s_ml_mpeg_data, 0, sizeof(s_ml_mpeg_data));
        s_ml_mpeg = NULL;
        out[0] = mv_call(case_id, ml_construct, s_ml_ring_size, 0, 0, 0, 0, 0, 0);
        s_ml_ring_live = out[0] == 0u;
        rc = s_ml_ring_live ? mv_call(NULL, ml_create, s_ml_mpeg_size, 0, 0, 0, 0, 0, 0) : MV_NOT_CALLED;
        s_ml_live = rc == 0u;
        out[1] = s_ml_mpeg != NULL;
    }
    mv_row(case_id, made, rc, out, 2);
}

/* What ml_make made. result: sceMpegDelete's $v0, out0: the ring's (PSPSDK declares both void). */
static void ml_unmake(const char *case_id)
{
    uint32_t out[1] = {0}, rc = 0;
    const int made = !s_mv_blocked && (s_ml_live || s_ml_ring_live);
    if (made) {
        if (s_ml_live) {
            rc = mv_call(case_id, ml_delete, 0, 0, 0, 0, 0, 0, 0);
        }
        if (s_ml_ring_live) {
            out[0] = mv_call(NULL, ml_destruct, 0, 0, 0, 0, 0, 0, 0);
        }
        s_ml_live = s_ml_ring_live = 0;
    }
    mv_row(case_id, made, rc, out, 1);
}

static int hle_run(void)
{
    /* The order a game uses, then each call a second time. */
    s_ml_linked = mv_load_mpeg("ml-load");
    ml_plain("ml-init", ml_init);
    ml_plain("ml-init-twice", ml_init);
    ml_sizes("ml-sizes-inited");
    ml_make("ml-create-inited");
    ml_unmake("ml-delete-inited");
    ml_plain("ml-finish", ml_finish);
    ml_plain("ml-finish-twice", ml_finish);
    ml_plain("ml-init-again", ml_init);
    ml_plain("ml-finish-again", ml_finish);
    /* After Finish. */
    ml_sizes("ml-sizes-finished");
    ml_make("ml-create-finished");
    ml_unmake("ml-delete-finished");
    mv_unload_mpeg("ml-unload");
    /* The library loaded afresh, before any Init. */
    s_ml_linked = !s_mv_blocked && mv_load_mpeg("ml-reload");
    if (s_mv_blocked) {
        return 0;
    }
    ml_sizes("ml-sizes-fresh");
    ml_make("ml-create-fresh");
    ml_unmake("ml-delete-fresh");
    ml_plain("ml-finish-fresh", ml_finish);
    /* Finish with a handle still there, and what is left of it. */
    ml_plain("ml-init-live", ml_init);
    ml_make("ml-create-live");
    ml_plain("ml-finish-live", ml_finish);
    ml_plain("ml-init-over-live", ml_init);
    ml_unmake("ml-delete-after-finish");
    ml_plain("ml-finish-last", ml_finish);
    mv_unload_mpeg("ml-unload-last");
    return !s_mv_blocked;
}

#endif /* HLE_CASE_MPEG_LIFECYCLE */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_MPEG_YCBCR || PSP_ORACLE_CASE == HLE_CASE_MPEG_FEED || \
    PSP_ORACLE_CASE == HLE_CASE_MPEG_CSC16 || PSP_ORACLE_CASE == HLE_CASE_MPEG_REST || PENDING_MOVIE

/* What hle-mpeg-ycbcr (262), hle-mpeg-feed (263), hle-mpeg-csc16 (305) and hle-mpeg-rest (301) share: the ring, the
   handle, the stream and the decode of the project's own movie, and, for all but 263, the YCbCr buffer. */
uint32_t nkMpegFinish(void);
uint32_t nkMpegRingbufferQueryMemSize(int packets);
uint32_t nkMpegRingbufferConstruct(void *ring, int packets, void *data, int size, void *callback, void *arg);
uint32_t nkMpegRingbufferDestruct(void *ring);
uint32_t nkMpegQueryMemSize(int mode);
uint32_t nkMpegCreate(void **mpeg, void *data, int size, void *ring, int frame_width, int mode, int ddrtop);
uint32_t nkMpegDelete(void **mpeg);
uint32_t nkMpegRingbufferPut(void *ring, int packets, int available);
uint32_t nkMpegRingbufferAvailableSize(void *ring);
uint32_t nkMpegQueryStreamOffset(void **mpeg, void *header, int *offset);
uint32_t nkMpegQueryStreamSize(void *header, int *size);
void *nkMpegRegistStream(void **mpeg, int type, int number);
uint32_t nkMpegUnRegistStream(void **mpeg, void *stream);
void *nkMpegMallocAvcEsBuf(void **mpeg);
uint32_t nkMpegFreeAvcEsBuf(void **mpeg, void *buffer);
uint32_t nkMpegInitAu(void **mpeg, void *buffer, uint32_t *au);
uint32_t nkMpegGetAvcAu(void **mpeg, void *stream, uint32_t *au, int *attribute);
uint32_t nkMpegAvcDecodeMode(void **mpeg, const int *mode);
uint32_t nkMpegAvcDecode(void **mpeg, uint32_t *au, int frame_width, void **buffer, int *pictures);
uint32_t nkMpegAvcDecodeStop(void **mpeg, int frame_width, void **buffer, int *status);
uint32_t nkMpegAvcDecodeDetail(void **mpeg, uint32_t *detail);
uint32_t nkMpegAvcQueryYCbCrSize(void **mpeg, int mode, int width, int height, int *size);
uint32_t nkMpegAvcInitYCbCr(void **mpeg, int mode, int width, int height, void *buffer);
uint32_t nkMpegAvcDecodeYCbCr(void **mpeg, uint32_t *au, void **buffer, int *pictures);
uint32_t nkMpegAvcDecodeStopYCbCr(void **mpeg, void **buffer, int *status);
uint32_t nkMpegAvcCsc(void **mpeg, void *buffer, const int *range, int frame_width, void *to);

#define YC_PACKETS 32
#define YC_RING_CAP (128u << 10)
#define YC_MPEG_CAP (256u << 10)
#define YC_BUFFER_CAP (1024u << 10)
#define YC_W 480
#define YC_H 272
#define YC_STRIDE 512
#define YC_PIXELS ((uint32_t)YC_STRIDE * YC_H)
#define YC_NO_DATA_TRIES 8u

static uint8_t s_yc_ring_data[YC_RING_CAP] __attribute__((aligned(64)));
static uint8_t s_yc_mpeg_data[YC_MPEG_CAP] __attribute__((aligned(64)));
#if PSP_ORACLE_CASE == HLE_CASE_MPEG_FEED
static uint32_t s_feed_end, s_feed_requests, s_feed_calls;
#else
static uint8_t s_yc_buffer[YC_BUFFER_CAP] __attribute__((aligned(64)));
static uint32_t s_yc_put;
static int s_yc_range[4] __attribute__((aligned(16)));
#endif
#if PSP_ORACLE_CASE == HLE_CASE_MPEG_YCBCR || PSP_ORACLE_CASE == HLE_CASE_MPEG_FEED
/* Allow every row of yc-csc-tall. Keep the recorded window at 272 rows. */
static uint32_t s_yc_to[YC_STRIDE * 288] __attribute__((aligned(64)));
#endif
static uint32_t s_yc_ring[32] __attribute__((aligned(64)));
static uint32_t s_yc_au[16] __attribute__((aligned(64)));
static void *s_yc_mpeg, *s_yc_stream, *s_yc_es, *s_yc_pointer;
static int s_yc_value, s_yc_pictures;
static uint32_t s_yc_cursor, s_yc_ring_size, s_yc_mpeg_size;
/* The pixel format a set-up ends with: 0 5650, 1 5551, 2 4444, 3 8888. */
static uint32_t s_yc_format = 3u;
/* How far a set-up got: 1 ring, 2 handle, 3 stream, 4 elementary stream buffer, 5 ready. */
static int s_yc_ready;

static int yc_ring_callback(void *data, int packets, void *arg)
{
    (void)arg;
    int done = 0;
    uint32_t end = s_mv_movie_bytes;
#if PSP_ORACLE_CASE == HLE_CASE_MPEG_FEED
    s_feed_calls++;
    s_feed_requests += (uint32_t)packets;
    if (end > s_feed_end) end = s_feed_end;
#endif
    for (; done < packets && s_yc_cursor + MV_PACK <= end; done++) {
        memcpy((uint8_t *)data + (uint32_t)done * MV_PACK, s_mv_movie + s_yc_cursor, MV_PACK);
        s_yc_cursor += MV_PACK;
    }
    return done;
}

static uint32_t yc_init(const uint32_t *a) { (void)a; return nkMpegInit(); }
static uint32_t yc_finish(const uint32_t *a) { (void)a; return nkMpegFinish(); }
static uint32_t yc_ring_query(const uint32_t *a) { return nkMpegRingbufferQueryMemSize((int)a[0]); }
static uint32_t yc_query(const uint32_t *a) { return nkMpegQueryMemSize((int)a[0]); }
static uint32_t yc_construct(const uint32_t *a)
{
    (void)a;
    return nkMpegRingbufferConstruct(s_yc_ring, YC_PACKETS, s_yc_ring_data, (int)s_yc_ring_size,
                                     (void *)yc_ring_callback, s_yc_ring);
}
static uint32_t yc_destruct(const uint32_t *a) { (void)a; return nkMpegRingbufferDestruct(s_yc_ring); }
static uint32_t yc_create(const uint32_t *a)
{
    (void)a;
    return nkMpegCreate(&s_yc_mpeg, s_yc_mpeg_data, (int)s_yc_mpeg_size, s_yc_ring, YC_STRIDE, 0, 0);
}
static uint32_t yc_delete(const uint32_t *a) { (void)a; return nkMpegDelete(&s_yc_mpeg); }
static uint32_t yc_offset(const uint32_t *a) { (void)a; return nkMpegQueryStreamOffset(&s_yc_mpeg, s_mv_movie, &s_yc_value); }
static uint32_t yc_size(const uint32_t *a) { (void)a; return nkMpegQueryStreamSize(s_mv_movie, &s_yc_value); }
static uint32_t yc_regist(const uint32_t *a)
{
    (void)a;
    s_yc_stream = nkMpegRegistStream(&s_yc_mpeg, 0, 0);
    return s_yc_stream != NULL ? 0u : 1u;
}
static uint32_t yc_unregist(const uint32_t *a) { (void)a; return nkMpegUnRegistStream(&s_yc_mpeg, s_yc_stream); }
static uint32_t yc_es_buffer(const uint32_t *a)
{
    (void)a;
    s_yc_es = nkMpegMallocAvcEsBuf(&s_yc_mpeg);
    return s_yc_es != NULL ? 0u : 1u;
}
static uint32_t yc_free(const uint32_t *a) { (void)a; return nkMpegFreeAvcEsBuf(&s_yc_mpeg, s_yc_es); }
static uint32_t yc_init_au(const uint32_t *a) { (void)a; return nkMpegInitAu(&s_yc_mpeg, s_yc_es, s_yc_au); }
static uint32_t yc_decode_mode(const uint32_t *a)
{
    const int mode[2] = {-1, (int)a[0]};
    return nkMpegAvcDecodeMode(&s_yc_mpeg, mode);
}
static uint32_t yc_available(const uint32_t *a) { (void)a; return nkMpegRingbufferAvailableSize(s_yc_ring); }
static uint32_t yc_put(const uint32_t *a) { return nkMpegRingbufferPut(s_yc_ring, (int)a[0], (int)a[1]); }
static uint32_t yc_get_au(const uint32_t *a) { (void)a; return nkMpegGetAvcAu(&s_yc_mpeg, s_yc_stream, s_yc_au, &s_yc_value); }
#if PSP_ORACLE_CASE != HLE_CASE_MPEG_FEED
static uint32_t yc_query_ycbcr(const uint32_t *a)
{
    return nkMpegAvcQueryYCbCrSize(&s_yc_mpeg, (int)a[0], (int)a[1], (int)a[2], &s_yc_value);
}
static uint32_t yc_init_ycbcr(const uint32_t *a)
{
    return nkMpegAvcInitYCbCr(&s_yc_mpeg, (int)a[0], YC_W, YC_H, s_yc_buffer);
}
static uint32_t yc_decode_ycbcr(const uint32_t *a)
{
    (void)a;
    return nkMpegAvcDecodeYCbCr(&s_yc_mpeg, s_yc_au, &s_yc_pointer, &s_yc_pictures);
}
#endif
static uint32_t yc_decode_direct(const uint32_t *a)
{
    (void)a;
    return nkMpegAvcDecode(&s_yc_mpeg, s_yc_au, YC_STRIDE, &s_yc_pointer, &s_yc_pictures);
}
static uint32_t yc_stop_direct(const uint32_t *a) { (void)a; return nkMpegAvcDecodeStop(&s_yc_mpeg, YC_STRIDE, &s_yc_pointer, &s_yc_value); }
#if PSP_ORACLE_CASE != HLE_CASE_MPEG_FEED
static uint32_t yc_stop_ycbcr(const uint32_t *a) { (void)a; return nkMpegAvcDecodeStopYCbCr(&s_yc_mpeg, &s_yc_pointer, &s_yc_value); }
#endif

static uint32_t yc_do(const char *step, uint32_t (*fn)(const uint32_t *a), uint32_t a0, uint32_t a1, uint32_t a2)
{
    return mv_call(step, fn, a0, a1, a2, 0, 0, 0, 0);
}

static uint32_t yc_hash(const void *bytes, uint32_t count)
{
    uint32_t hash = 2166136261u;
    for (uint32_t i = 0u; i < count; i++) {
        hash = (hash ^ ((const uint8_t *)bytes)[i]) * 16777619u;
    }
    return hash;
}

/* A fresh ring, handle and stream at the movie's first pack. result: the last call's answer.
   out0..out6: ring, handle, stream offset (its result, then the offset), the stream's size query (its
   result, then the size), how far it got (5: ready to decode). */
static void yc_open(const char *case_id, int query_header)
{
    uint32_t out[7] = {0, 0, 0, 0, 0, 0, 0}, rc = MV_NOT_CALLED;
    const int made = !s_mv_blocked && s_yc_ring_size != 0u;
    if (made) {
        memset(s_yc_ring, 0, sizeof(s_yc_ring));
        memset(s_yc_ring_data, 0, sizeof(s_yc_ring_data));
        memset(s_yc_mpeg_data, 0, sizeof(s_yc_mpeg_data));
        memset(s_yc_au, 0, sizeof(s_yc_au));
        s_yc_mpeg = s_yc_stream = s_yc_es = NULL;
        s_yc_ready = 0;
        rc = out[0] = yc_do(case_id, yc_construct, 0, 0, 0);
        if (rc == 0u) {
            s_yc_ready = 1;
            rc = out[1] = yc_do(NULL, yc_create, 0, 0, 0);
        }
        if (s_yc_ready == 1 && rc == 0u) {
            s_yc_ready = 2;
            if (query_header) {
                s_yc_value = -1;
                out[2] = yc_do(NULL, yc_offset, 0, 0, 0);
                out[3] = (uint32_t)s_yc_value;
                s_yc_value = -1;
                out[4] = yc_do(NULL, yc_size, 0, 0, 0);
                out[5] = (uint32_t)s_yc_value;
            } else {
                out[2] = out[4] = MV_NOT_CALLED;
            }
            s_yc_cursor = MV_PACK;
            if (PSP_ORACLE_CASE == HLE_CASE_MPEG_FEED && query_header &&
                (out[2] || out[3] != MV_PACK || out[4] || out[5] != s_mv_movie_bytes - MV_PACK)) {
                rc = out[2] ? out[2] : out[4] ? out[4] : MV_NOT_CALLED;
            } else {
                rc = yc_do(NULL, yc_regist, 0, 0, 0);
            }
        }
        if (s_yc_ready == 2 && rc == 0u) {
            s_yc_ready = 3;
            rc = yc_do(NULL, yc_es_buffer, 0, 0, 0);
        }
        if (s_yc_ready == 3 && rc == 0u) {
            s_yc_ready = 4;
            rc = yc_do(NULL, yc_init_au, 0, 0, 0);
            if (rc == 0u) {
                rc = yc_do(NULL, yc_decode_mode, s_yc_format, 0, 0);
            }
            if (rc == 0u) {
                s_yc_ready = 5;
            }
        }
        out[6] = (uint32_t)s_yc_ready;
    }
    mv_row(case_id, made, rc, out, 7);
}

/* What yc_open made. out0..out3: the buffer's, the stream's, the handle's and the ring's result ($v0:
   PSPSDK declares these calls void). */
static void yc_close(const char *case_id)
{
    uint32_t out[4] = {0, 0, 0, 0};
    const int made = !s_mv_blocked && s_yc_ready > 0;
    if (made) {
        hle_step(case_id);
        if (s_yc_ready >= 4) {
            out[0] = yc_do(NULL, yc_free, 0, 0, 0);
        }
        if (s_yc_ready >= 3) {
            out[1] = yc_do(NULL, yc_unregist, 0, 0, 0);
        }
        if (s_yc_ready >= 2) {
            out[2] = yc_do(NULL, yc_delete, 0, 0, 0);
        }
        out[3] = yc_do(NULL, yc_destruct, 0, 0, 0);
        s_yc_ready = 0;
    }
    mv_row(case_id, made, made && s_mv_blocked ? MV_WAIT_TIMEOUT : 0u, out, 4);
}

#if PSP_ORACLE_CASE != HLE_CASE_MPEG_FEED
/* The next access unit, the ring filled first. */
static uint32_t yc_next(void)
{
    uint32_t rc = MV_NOT_CALLED;
    for (uint32_t i = 0u; i < YC_NO_DATA_TRIES && rc != 0u && !s_mv_blocked; i++) {
        const uint32_t room = yc_do(NULL, yc_available, 0, 0, 0);
        if (room > 0u && room <= (uint32_t)YC_PACKETS) {
            s_yc_put = yc_do(NULL, yc_put, room, room, 0);
        }
        rc = yc_do(NULL, yc_get_au, 0, 0, 0);
    }
    return rc;
}

/* One decode. out0: the access unit's result, out1: its time, out2: its size, out3: the pictures the
   call reported, out4: the last Put's answer, out5: how far the movie is read. */
static int yc_decode(const char *case_id, uint32_t (*fn)(const uint32_t *a))
{
    uint32_t out[6] = {0, 0, 0, 0, 0, 0}, rc = 0;
    const int made = !s_mv_blocked && s_yc_ready == 5;
    if (made) {
        out[0] = yc_next();
        out[1] = s_yc_au[1];
        out[2] = s_yc_au[5];
        s_yc_pictures = 0;
        sceKernelDcacheWritebackInvalidateAll();
        rc = out[0] == 0u ? yc_do(case_id, fn, 0, 0, 0) : MV_NOT_CALLED;
        sceKernelDcacheWritebackInvalidateAll();
        out[3] = (uint32_t)s_yc_pictures;
        out[4] = s_yc_put;
        out[5] = s_yc_cursor;
    }
    mv_row(case_id, made, rc, out, 6);
    return made && rc == 0u && !s_mv_blocked;
}

/* The size of a mode's buffer for 480x272 and its set-up. out0: the size query's result, out1: the size.
   Returns the size when the buffer can be used. */
static uint32_t yc_prepare(const char *case_id, int mode)
{
    uint32_t out[2] = {0, 0}, rc = 0;
    const int made = !s_mv_blocked && s_yc_ready == 5;
    if (made) {
        s_yc_value = -1;
        out[0] = yc_do(case_id, yc_query_ycbcr, (uint32_t)mode, YC_W, YC_H);
        out[1] = (uint32_t)s_yc_value;
        memset(s_yc_buffer, 0xA5, sizeof(s_yc_buffer));
        s_yc_pointer = s_yc_buffer;
        sceKernelDcacheWritebackInvalidateAll();
        rc = out[0] == 0u && out[1] > 0u && out[1] <= YC_BUFFER_CAP ? yc_do(NULL, yc_init_ycbcr, (uint32_t)mode, 0, 0)
                                                                 : MV_NOT_CALLED;
        sceKernelDcacheWritebackInvalidateAll();
    }
    mv_row(case_id, made, rc, out, 2);
    return made && rc == 0u && !s_mv_blocked ? out[1] : 0u;
}

/* A stop. out0: the pictures it reported. */
static void yc_stop(const char *case_id, int made, uint32_t (*fn)(const uint32_t *a))
{
    uint32_t out[1] = {0}, rc = 0;
    made = made && !s_mv_blocked && s_yc_ready == 5;
    if (made) {
        s_yc_value = -1;
        rc = yc_do(case_id, fn, 0, 0, 0);
        out[0] = (uint32_t)s_yc_value;
    }
    mv_row(case_id, made, rc, out, 1);
}

#if PSP_ORACLE_CASE != HLE_CASE_MPEG_REST
/* The movie, the modules, sceMpegInit and the memory the ring and the handle want (out0, out1 of the last
   row). Returns whether the library is ready. */
static int yc_begin(const char *load, const char *init, const char *memory)
{
    mv_build_movie();
    const int linked = mv_load_mpeg(load);
    const uint32_t started = linked ? yc_do(init, yc_init, 0, 0, 0) : 0u;
    mv_row(init, linked, started, NULL, 0);
    uint32_t out[2] = {0, 0};
    const int ready = linked && started == 0u && !s_mv_blocked;
    if (ready) {
        out[0] = yc_do(memory, yc_ring_query, YC_PACKETS, 0, 0);
        out[1] = yc_do(NULL, yc_query, 0, 0, 0);
        if (out[0] > 0u && out[0] <= YC_RING_CAP && out[1] > 0u && out[1] <= YC_MPEG_CAP) {
            s_yc_ring_size = out[0];
            s_yc_mpeg_size = out[1];
        }
    }
    mv_row(memory, ready, 0u, out, 2);
    return ready;
}
#endif /* not HLE_CASE_MPEG_REST */
#endif /* not HLE_CASE_MPEG_FEED */
#endif /* the direct decode cases */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_MPEG_YCBCR

/* #302, PSP-MPEG-YCBCR-001: sceMpeg's YCbCr buffers, its colour conversion and the decode detail, on the
   project's own movie. Case 151 (mpeg-ycbcr in probe.c) captured these cells three times without a run
   that counts: it read a private movie, wrote status RC, had no fixed list of rows, and the second
   YCbCr decode of mode 3 never returned, so its modules stayed loaded. Here the list is fixed, every
   row is PASS once its call ran, and mode 3 decodes once.

   Each picture is one grey except for three macroblocks of plain samples with a luma ramp and a colour
   each (mv_plain_block), so what a row shows of the picture can be worked out from the source. */
static uint8_t s_yc_copy[256u << 10] __attribute__((aligned(64)));
static uint32_t s_yc_detail[32] __attribute__((aligned(64)));

static uint32_t yc_detail(const uint32_t *a) { (void)a; return nkMpegAvcDecodeDetail(&s_yc_mpeg, s_yc_detail); }
static uint32_t yc_csc(const uint32_t *a) { return nkMpegAvcCsc(&s_yc_mpeg, s_yc_buffer, s_yc_range, (int)a[0], s_yc_to); }

/* The buffer's own bytes. out0: how many of the first `count` differ from the 0xA5 fill, out1: the last
   such offset, out2: the hash of the bytes from 128 on, out3..out18: its first sixteen words, each
   that points into the buffer given as 0xB0000000 plus the offset. */
static void yc_bytes(const char *case_id, int made, uint32_t count)
{
    uint32_t out[19];
    memset(out, 0, sizeof(out));
    if (made) {
        for (uint32_t i = 0u; i < count; i++) {
            if (s_yc_buffer[i] != 0xA5u) {
                out[0]++;
                out[1] = i;
            }
        }
        out[2] = count > 128u ? yc_hash(s_yc_buffer + 128, count - 128u) : 0u;
        for (uint32_t i = 0u; i < 16u; i++) {
            const uint32_t word = ((const uint32_t *)s_yc_buffer)[i];
            const uint32_t offset = (word & 0x1FFFFFFFu) - ((uint32_t)s_yc_buffer & 0x1FFFFFFFu);
            out[3u + i] = offset < YC_BUFFER_CAP ? 0xB0000000u | offset : word;
        }
    }
    hle_record(case_id, made ? "PASS" : "SKIP", 0u, out, 19);
}

/* One conversion into a destination filled with 0x5A5A5A5A. out0: how many pixels changed, out1, out2:
   the first and the last of them, out3: the hash of the whole destination, out4..out7: the pixels at
   the range's origin, 16 right and down of it, and at (20, 20) and (100, 100) of the destination. */
static void yc_convert(const char *case_id, int made, int x, int y, int w, int h, int frame_width)
{
    uint32_t out[8] = {0, 0, 0, 0, 0, 0, 0, 0}, rc = 0;
    made = made && !s_mv_blocked && s_yc_ready == 5;
    if (made) {
        for (uint32_t i = 0u; i < YC_PIXELS; i++) {
            s_yc_to[i] = 0x5A5A5A5Au;
        }
        s_yc_range[0] = x;
        s_yc_range[1] = y;
        s_yc_range[2] = w;
        s_yc_range[3] = h;
        sceKernelDcacheWritebackInvalidateAll();
        rc = yc_do(case_id, yc_csc, (uint32_t)frame_width, 0, 0);
        sceKernelDcacheWritebackInvalidateAll();
        for (uint32_t i = 0u; i < YC_PIXELS; i++) {
            if (s_yc_to[i] != 0x5A5A5A5Au) {
                if (out[0]++ == 0u) {
                    out[1] = i;
                }
                out[2] = i;
            }
        }
        out[3] = yc_hash(s_yc_to, YC_PIXELS * sizeof(s_yc_to[0]));
        out[4] = s_yc_to[0];
        out[5] = s_yc_to[16 * YC_STRIDE + 16];
        out[6] = s_yc_to[20 * YC_STRIDE + 20];
        out[7] = s_yc_to[100 * YC_STRIDE + 100];
    }
    mv_row(case_id, made, rc, out, 8);
}

typedef struct YcRange {
    const char *case_id;
    int x, y, w, h, frame_width;
} YcRange;

/* Ranges and strides case 151 ran on a PSP before, all of which returned. */
static const YcRange k_yc_ranges[] = {
    {"yc-csc-sub", 16, 16, 64, 64, YC_STRIDE},     {"yc-csc-x-odd", 1, 0, 64, 64, YC_STRIDE},
    {"yc-csc-x16", 16, 0, 464, 272, YC_STRIDE},    {"yc-csc-w-odd", 0, 0, 63, 64, YC_STRIDE},
    {"yc-csc-wide", 0, 0, 496, 272, YC_STRIDE},    {"yc-csc-tall", 0, 0, 480, 288, YC_STRIDE},
    {"yc-csc-neg", -16, 0, 64, 64, YC_STRIDE},     {"yc-csc-empty", 0, 0, 0, 0, YC_STRIDE},
    {"yc-csc-fw480", 0, 0, 480, 272, 480},         {"yc-csc-fw256", 0, 0, 480, 272, 256},
    {"yc-csc-sub-y0", 16, 0, 64, 64, YC_STRIDE},   {"yc-csc-sub-y1", 16, 1, 64, 64, YC_STRIDE},
    {"yc-csc-sub-y32", 16, 32, 64, 64, YC_STRIDE}, {"yc-csc-sub-y160", 16, 160, 64, 64, YC_STRIDE},
    {"yc-csc-sub-y161", 16, 161, 64, 64, YC_STRIDE}, {"yc-csc-sub-y200", 16, 200, 64, 64, YC_STRIDE},
    {"yc-csc-sub-yneg", 16, -16, 64, 64, YC_STRIDE}, {"yc-csc-sub-h-odd", 16, 16, 64, 63, YC_STRIDE},
    {"yc-csc-y16-hrest", 0, 16, 480, 256, YC_STRIDE}, {"yc-csc-y16-hfull", 0, 16, 480, 272, YC_STRIDE},
};

static void yc_sizes(void)
{
    static const int modes[] = {1, 0, 2, 3, 4, -1};
    static const char *const rows[] = {"yc-qsize-m1", "yc-qsize-m0", "yc-qsize-m2", "yc-qsize-m3", "yc-qsize-m4",
                                       "yc-qsize-mneg"};
    static const int dims[][2] = {{480, 272}, {16, 16}, {480, 288}, {496, 272}, {512, 272},
                                  {720, 480}, {15, 16}, {16, 15}, {0, 0}};
    for (uint32_t m = 0u; m < sizeof(rows) / sizeof(rows[0]); m++) {
        uint32_t out[18];
        const int made = !s_mv_blocked && s_yc_ready == 5;
        memset(out, 0, sizeof(out));
        if (made) {
            hle_step(rows[m]);
            for (uint32_t d = 0u; d < 9u; d++) {
                s_yc_value = -1;
                out[2u * d] = yc_do(NULL, yc_query_ycbcr, (uint32_t)modes[m], (uint32_t)dims[d][0], (uint32_t)dims[d][1]);
                out[2u * d + 1u] = (uint32_t)s_yc_value;
            }
        }
        mv_row(rows[m], made, out[0], out, 18);
    }
}

static void yc_mode_one(void)
{
    yc_open("yc-m1-open", 1);
    yc_sizes();
    const uint32_t size = yc_prepare("yc-m1-init", 1);
    yc_bytes("yc-m1-after-init", size != 0u, size);
    int ok = size != 0u && size <= sizeof(s_yc_copy);
    ok = yc_decode("yc-m1-decode-1", yc_decode_ycbcr) && ok;
    ok = yc_decode("yc-m1-decode-2", yc_decode_ycbcr) && ok;
    ok = yc_decode("yc-m1-decode-3", yc_decode_ycbcr) && ok && s_yc_pictures > 0;
    yc_bytes("yc-m1-picture", ok, size);
    if (ok) {
        memcpy(s_yc_copy, s_yc_buffer, size);
    }
    uint32_t out[16], rc = 0;
    memset(out, 0, sizeof(out));
    const int made = ok && !s_mv_blocked;
    if (made) {
        for (uint32_t i = 0u; i < 32u; i++) {
            s_yc_detail[i] = 0xCAFE0000u | i;
        }
        sceKernelDcacheWritebackInvalidateAll();
        rc = yc_do("yc-detail", yc_detail, 0, 0, 0);
        sceKernelDcacheWritebackInvalidateAll();
        memcpy(out, s_yc_detail, sizeof(out));
    }
    mv_row("yc-detail", made, rc, out, 16);

    /* The picture as decoded; every byte past the first 128 set to 0x80; the first 128 cleared; the
       first and third plane pointers exchanged. */
    yc_convert("yc-csc-full", ok, 0, 0, YC_W, YC_H, YC_STRIDE);
    if (ok) {
        memset(s_yc_buffer + 128, 0x80, size - 128u);
    }
    yc_convert("yc-csc-planes80", ok, 0, 0, YC_W, YC_H, YC_STRIDE);
    if (ok) {
        memcpy(s_yc_buffer, s_yc_copy, size);
        memset(s_yc_buffer, 0, 128);
    }
    yc_convert("yc-csc-head0", ok, 0, 0, YC_W, YC_H, YC_STRIDE);
    if (ok) {
        memcpy(s_yc_buffer, s_yc_copy, size);
        uint32_t *header = (uint32_t *)s_yc_buffer;
        const uint32_t plane = header[4];
        header[4] = header[6];
        header[6] = plane;
    }
    yc_convert("yc-csc-swap02", ok, 0, 0, YC_W, YC_H, YC_STRIDE);
    if (ok) {
        memcpy(s_yc_buffer, s_yc_copy, size);
    }
    for (uint32_t i = 0u; i < sizeof(k_yc_ranges) / sizeof(k_yc_ranges[0]); i++) {
        const YcRange *r = &k_yc_ranges[i];
        yc_convert(r->case_id, ok, r->x, r->y, r->w, r->h, r->frame_width);
    }
    /* The three 16-bit formats, then 32 bits again. */
    static const char *const formats[] = {"yc-csc-5650", "yc-csc-5551", "yc-csc-4444", "yc-csc-8888"};
    static const char *const switches[] = {"yc-format-5650", "yc-format-5551", "yc-format-4444", "yc-format-8888"};
    for (uint32_t f = 0u; f < 4u; f++) {
        const int able = ok && !s_mv_blocked;
        const uint32_t set = able ? yc_do(switches[f], yc_decode_mode, f, 0, 0) : 0u;
        mv_row(switches[f], able, set, NULL, 0);
        yc_convert(formats[f], able && set == 0u, 0, 0, 64, 64, YC_STRIDE);
    }
    yc_stop("yc-m1-stop", ok, yc_stop_ycbcr);

    /* The direct decode of the pictures after those, into the destination itself. */
    for (uint32_t i = 0u; i < YC_PIXELS; i++) {
        s_yc_to[i] = 0x5A5A5A5Au;
    }
    s_yc_pointer = s_yc_to;
    int direct = yc_decode("yc-direct-1", yc_decode_direct);
    direct = yc_decode("yc-direct-2", yc_decode_direct) && direct;
    uint32_t seen[5] = {0, 0, 0, 0, 0};
    if (direct) {
        seen[0] = yc_hash(s_yc_to, YC_PIXELS * sizeof(s_yc_to[0]));
        seen[1] = s_yc_to[0];
        seen[2] = s_yc_to[16 * YC_STRIDE + 16];
        seen[3] = s_yc_to[20 * YC_STRIDE + 20];
        seen[4] = s_yc_to[100 * YC_STRIDE + 100];
    }
    hle_record("yc-direct-picture", direct ? "PASS" : "SKIP", 0u, seen, 5);
    yc_stop("yc-direct-stop", direct, yc_stop_direct);
    yc_close("yc-m1-close");
}

static int hle_run(void)
{
    const int ready = yc_begin("yc-load", "yc-init", "yc-memory");
    yc_mode_one();

    /* Mode 2, two decodes as before. */
    yc_open("yc-m2-open", 1);
    uint32_t size = yc_prepare("yc-m2-init", 2);
    yc_bytes("yc-m2-after-init", size != 0u, size);
    int ok = yc_decode("yc-m2-decode-1", yc_decode_ycbcr);
    ok = yc_decode("yc-m2-decode-2", yc_decode_ycbcr) && ok;
    yc_bytes("yc-m2-picture", ok, size);
    yc_convert("yc-m2-csc", ok, 0, 0, YC_W, YC_H, YC_STRIDE);
    yc_stop("yc-m2-stop", ok, yc_stop_ycbcr);
    yc_close("yc-m2-close");

    /* Mode 3, last, and one decode only: the second never returned on three boots. No stop and no
       conversion follows it; those were never reached. */
    yc_open("yc-m3-open", 1);
    size = yc_prepare("yc-m3-init", 3);
    yc_bytes("yc-m3-after-init", size != 0u, size);
    ok = yc_decode("yc-m3-decode-1", yc_decode_ycbcr);
    yc_bytes("yc-m3-picture", ok, size);
    yc_close("yc-m3-close");

    const int able = ready && !s_mv_blocked;
    mv_row("yc-finish", able, able ? yc_do("yc-finish", yc_finish, 0, 0, 0) : 0u, NULL, 0);
    mv_unload_mpeg("yc-unload");
    return !s_mv_blocked;
}

#endif /* HLE_CASE_MPEG_YCBCR */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_MPEG_FEED

/* #286: four pictures in four packs. Compare mpeg_feed_stopped with each observation.
   The callback may run more than once in a put. Count its requests separately from its supply. */
static int feed_put(const char *id, int ready, uint32_t ask, uint32_t end)
{
    uint32_t out[7] = {ask}, rc = MV_NOT_CALLED;
    ready = ready && !s_mv_blocked;
    if (ready) {
        out[1] = yc_do(id, yc_available, 0, 0, 0);
        if (out[1] > 0 && out[1] <= YC_PACKETS && ask <= out[1]) {
            s_feed_end = (1u + end) * MV_PACK;
            s_feed_calls = s_feed_requests = 0;
            const uint32_t before = s_yc_cursor;
            rc = yc_do(id, yc_put, ask, out[1], 0);
            if (!s_mv_blocked) {
                out[2] = s_feed_calls;
                out[3] = s_feed_requests;
                out[4] = (s_yc_cursor - before) / MV_PACK;
                out[5] = s_yc_cursor / MV_PACK - 1u;
                out[6] = yc_do(id, yc_available, 0, 0, 0);
            }
        }
    }
    mv_row(id, ready, s_mv_blocked && ready ? MV_WAIT_TIMEOUT : rc, out, 7);
    return (int32_t)rc >= 0 && !s_mv_blocked;
}

/* A dry getter is data. Never pass a refused AU to Decode. Record the decoder's output
   count, first pixel and checksum even on Stop, which returned a picture on boot 416. */
static void feed_picture(const char *id, int ready, int drain)
{
    uint32_t out[11] = {0}, rc = MV_NOT_CALLED;
    ready = ready && !s_mv_blocked;
    if (ready) {
        out[0] = yc_do(id, yc_available, 0, 0, 0);
        out[1] = s_yc_cursor / MV_PACK - 1u;
        out[6] = MV_NOT_CALLED;
        if (!drain) {
            s_yc_value = -1;
            rc = yc_do(id, yc_get_au, 0, 0, 0);
            if (!s_mv_blocked) {
                out[2] = s_yc_au[1];
                out[3] = s_yc_au[3];
                out[4] = s_yc_au[5];
                out[5] = (uint32_t)s_yc_value;
            }
        }
        if (!s_mv_blocked && (drain || rc == 0u)) {
            memset(s_yc_to, 0x5A, sizeof(s_yc_to));
            s_yc_pointer = s_yc_to;
            s_yc_value = s_yc_pictures = -1;
            /* As in case 262, so that a cache effect can't pass for an answer. */
            sceKernelDcacheWritebackInvalidateAll();
            out[6] = yc_do(id, drain ? yc_stop_direct : yc_decode_direct, 0, 0, 0);
            sceKernelDcacheWritebackInvalidateAll();
            if (drain) rc = out[6];
            if (!s_mv_blocked) {
                out[7] = (uint32_t)(drain ? s_yc_value : s_yc_pictures);
                out[8] = s_yc_to[0];
                out[9] = yc_hash(s_yc_to, YC_PIXELS * sizeof(uint32_t));
            }
        }
        out[10] = yc_do(id, yc_available, 0, 0, 0);
    }
    mv_row(id, ready, s_mv_blocked && ready ? MV_WAIT_TIMEOUT : rc, out, 11);
}

typedef struct {
    unsigned known, ask, give, refill;
    const char *open, *put, *next, *get[6], *drain, *close;
} FeedCase;

static const FeedCase k_feed_cases[] = {
    {0, 4, 2, 0, "mf-dry-open", "mf-dry-put", NULL,
     {"mf-dry-get0", "mf-dry-get1", "mf-dry-get2",
      "mf-dry-get3", "mf-dry-get4", "mf-dry-get5"}, "mf-dry-drain", "mf-dry-close"},
    {0, 4, 2, 2, "mf-more-open", "mf-more-put", "mf-more-next",
     {"mf-more-get0", "mf-more-get1", "mf-more-get2",
      "mf-more-get3", "mf-more-get4", "mf-more-get5"}, "mf-more-drain", "mf-more-close"},
    {0, 2, 2, 0, "mf-empty-open", "mf-empty-put", "mf-empty-next",
     {"mf-empty-get0", "mf-empty-get1", "mf-empty-get2",
      "mf-empty-get3", "mf-empty-get4", "mf-empty-get5"}, "mf-empty-drain", "mf-empty-close"},
    {1, 3, 3, 0, "mf-early-open", "mf-early-put", "mf-early-next",
     {"mf-early-get0", "mf-early-get1", "mf-early-get2",
      "mf-early-get3", "mf-early-get4", "mf-early-get5"}, "mf-early-drain", "mf-early-close"},
    {0, 5, 4, 0, "mf-whole-open", "mf-whole-put", NULL,
     {"mf-whole-get0", "mf-whole-get1", "mf-whole-get2",
      "mf-whole-get3", "mf-whole-get4", "mf-whole-get5"}, "mf-whole-drain", "mf-whole-close"},
};

static void feed_case(const FeedCase *c)
{
    yc_open(c->open, c->known);
    int ready = feed_put(c->put, s_yc_ready == 5, c->ask, c->give);
    /* One getter per picture plus two dry observations. Refill before the next getter
       in more. In early, ask once past picture three before putting zero with room. */
    for (unsigned i = 0; i < MV_PICTURES + 2u; i++) {
        if (c->next && i == (c->known ? 4u : 2u)) {
            /* A refused second put is an answer too: the getters after it show what is left. */
            (void)feed_put(c->next, ready, c->refill, c->give + c->refill);
        }
        feed_picture(c->get[i], ready, 0);
    }
    feed_picture(c->drain, s_yc_ready == 5, 1);
    yc_close(c->close);
}

static int hle_run(void)
{
    mv_build_movie();
    uint32_t load[4] = {MV_NOT_CALLED, MV_NOT_CALLED, 0, 0}, sizes[2] = {0}, unload[2] = {MV_NOT_CALLED, MV_NOT_CALLED};
    load[2] = mv_linked((const void *)nkMpegInit, 0x682A619Bu);
    load[0] = yc_do("mf-load", mv_load_av, PSP_AV_MODULE_AVCODEC, 0, 0);
    if (!load[0]) load[1] = yc_do("mf-load", mv_load_av, PSP_AV_MODULE_MPEGBASE, 0, 0);
    load[3] = mv_linked((const void *)nkMpegInit, 0x682A619Bu);
    mv_row("mf-load", 1, load[0] ? load[0] : load[1], load, 4);
    const int linked = !load[0] && !load[1] && load[3] == 1u && !s_mv_blocked;
    const uint32_t init = linked ? yc_do("mf-init", yc_init, 0, 0, 0) : MV_NOT_CALLED;
    mv_row("mf-init", linked, init, NULL, 0);
    if (!init) {
        sizes[0] = yc_do("mf-memory", yc_ring_query, YC_PACKETS, 0, 0);
        sizes[1] = yc_do("mf-memory", yc_query, 0, 0, 0);
        if (sizes[0] && sizes[0] <= YC_RING_CAP && sizes[1] && sizes[1] <= YC_MPEG_CAP) {
            s_yc_ring_size = sizes[0];
            s_yc_mpeg_size = sizes[1];
        }
    }
    mv_row("mf-memory", !init, sizes[1], sizes, 2);
    for (unsigned i = 0; i < sizeof(k_feed_cases) / sizeof(k_feed_cases[0]); i++) {
        feed_case(&k_feed_cases[i]);
    }
    const uint32_t finish = !init ? yc_do("mf-finish", yc_finish, 0, 0, 0) : MV_NOT_CALLED;
    mv_row("mf-finish", !init, finish, NULL, 0);
    if (!load[1]) unload[0] = yc_do("mf-unload", mv_unload_av, PSP_AV_MODULE_MPEGBASE, 0, 0);
    if (!load[0]) unload[1] = yc_do("mf-unload", mv_unload_av, PSP_AV_MODULE_AVCODEC, 0, 0);
    mv_row("mf-unload", !load[0], !load[1] && unload[0] ? unload[0] : unload[1], unload, 2);
    return !s_mv_blocked && !s_mv_helper_failed && !finish && !unload[0] && !unload[1];
}
#endif /* HLE_CASE_MPEG_FEED */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_MPEG_CSC16

/* #302, PSP-MPEG-CSC16-001: where sceMpegAvcCsc puts a whole movie picture in the three 16-bit pixel
   formats. Cases 151 and 262 converted {0, 0, 64, 64} only: blocks of 32 pixels, each 128 bytes after the one
   before, as if a pixel had four bytes. 480 pixels can't lie like that in rows of 1024 bytes, so the
   player refuses every wider range, and a game that converts whole pictures to 16 bits shows none.

   No layout is taken for granted. The destination has room for rows of four bytes a pixel and 64 KiB behind
   and before it, all of it holds CV_FILL first, and a row says what changed. The area up to its last changed
   byte is written to host0:/<row>.bin: the comparison pixel by pixel is made on the computer, and
   the file stays private.

   Rows:
   - csc16-game-<format>: the format is set, a picture is decoded and the whole of it converted, in the order
     of a game. The first format is the one the handle was set up with.
   - csc16-pattern: from here on the planes hold a fixed series of bytes in place of the picture, which the
     conversion reads from memory (yc-csc-planes80 of case 262). out0: the buffer's size, out1: their hash.
   - csc16-full-4444: the pattern in the format of the last decode, with no switch between.
   - csc16-key: the pattern in 32 bits. It says which source pixel each 16-bit one is.
   - csc16-full-<format>, then other sizes, origins and frame widths in 5650, and video memory.
   - csc16-late-5650: a decode in 32 bits, the pattern again, a switch and the whole picture.
   - csc16-direct-<format>: sceMpegAvcDecode into the area, one picture for each format.
   Movie mode 3 is never used: its second decode did not return (case 262). */
#define CV_GUARD 0x10000u
#define CV_AREA 0xA0000u                /* 272 rows of 2048 bytes, and 48 more */
#define CV_FILL 0xA5A5A5A5u             /* no 5551 or 4444 pixel has it: their alpha is 0 */
#define CV_WORDS 15u
#define CV_VIDEO 0x04040000u            /* in the game context nothing shows this memory */
#define CV_VIDEO_UNCACHED 0x40000000u

static uint32_t s_cv_memory[(CV_AREA + 2u * CV_GUARD) / 4u] __attribute__((aligned(64)));
static uint32_t *const s_cv_area = s_cv_memory + CV_GUARD / 4u;
static uint32_t s_cv_set;               /* what the last switch of the format answered */

typedef struct CvRange {
    const char *case_id;
    uint32_t format;                    /* as s_yc_format */
    int x, y, w, h, frame_width;
    int video;                          /* into CV_VIDEO instead of the area */
} CvRange;

static uint32_t cv_csc(const uint32_t *a)
{
    return nkMpegAvcCsc(&s_yc_mpeg, s_yc_buffer, s_yc_range, (int)a[0], (void *)(uintptr_t)a[1]);
}

/* The bytes at the area's start, whole blocks of 512, as host0:/<row>.bin. Returns how many were written. */
static uint32_t cv_file(const char *case_id, uint32_t count)
{
    char path[64];
    count = (count + 511u) & ~511u;
    if (count == 0u || count > CV_AREA) {
        return 0u;
    }
    snprintf(path, sizeof(path), "host0:/%s.bin", case_id);
    const SceUID fd = sceIoOpen(path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
    if (fd < 0) {
        return (uint32_t)fd;
    }
    const int wrote = sceIoWrite(fd, s_cv_area, count);
    (void)sceIoClose(fd);
    return (uint32_t)wrote;
}

static void cv_fill(void)
{
    for (uint32_t i = 0u; i < sizeof(s_cv_memory) / sizeof(s_cv_memory[0]); i++) {
        s_cv_memory[i] = CV_FILL;
    }
}

/* What a call left in the area, in units of two bytes. out0: how many changed, out1, out2: the byte
   offsets of the first and the last of them, out3: the area's hash, out4, out5: how many changed in the 64 KiB
   before and behind it, out6: how many unbroken stretches they form, out7..out12: offset and length in
   bytes of the first three, out13: the bytes written to the file, out14: what the switch of the format answered. */
static void cv_look(const char *case_id, uint32_t *out)
{
    const uint16_t *half = (const uint16_t *)s_cv_memory;
    const uint32_t first = CV_GUARD / 2u, end = first + CV_AREA / 2u;
    uint32_t last = 0u;
    memset(out, 0, CV_WORDS * sizeof(out[0]));
    for (uint32_t i = 0u; i < sizeof(s_cv_memory) / sizeof(half[0]); i++) {
        if (half[i] == (uint16_t)CV_FILL) {
            continue;
        }
        if (i < first || i >= end) {
            out[i < first ? 4 : 5]++;
            continue;
        }
        const uint32_t at = 2u * (i - first);
        if (out[0]++ == 0u) {
            out[1] = at;
        }
        if (out[6] == 0u || at != last + 2u) {
            if (out[6]++ < 3u) {
                out[5u + 2u * out[6]] = at;
            }
        }
        if (out[6] <= 3u) {
            out[6u + 2u * out[6]] += 2u;
        }
        last = at;
    }
    out[2] = last;
    out[3] = yc_hash(s_cv_area, CV_AREA);
    out[13] = out[0] != 0u ? cv_file(case_id, last + 2u) : 0u;
    out[14] = s_cv_set;
}

/* Sets the pixel format. The answer stands in the row of the next look. */
static int cv_format(const char *step, uint32_t format)
{
    s_cv_set = yc_do(step, yc_decode_mode, format, 0, 0);
    return s_cv_set == 0u && !s_mv_blocked;
}

/* One conversion in the format that is set. */
static void cv_convert(const CvRange *r, int made)
{
    uint32_t out[CV_WORDS], rc = 0;
    uint32_t *const seen = (uint32_t *)(uintptr_t)(CV_VIDEO | CV_VIDEO_UNCACHED);
    memset(out, 0, sizeof(out));
    out[14] = s_cv_set;
    /* Four bytes a pixel and 16 rows more would still end inside the area. */
    made = made && !s_mv_blocked && s_yc_ready == 5 && (uint32_t)r->frame_width * 4u * (uint32_t)(r->h + 16) <= CV_AREA;
    if (made) {
        cv_fill();
        if (r->video) {
            for (uint32_t i = 0u; i < CV_AREA / 4u; i++) {
                seen[i] = CV_FILL;
            }
        }
        s_yc_range[0] = r->x;
        s_yc_range[1] = r->y;
        s_yc_range[2] = r->w;
        s_yc_range[3] = r->h;
        sceKernelDcacheWritebackInvalidateAll();
        rc = yc_do(r->case_id, cv_csc, (uint32_t)r->frame_width, r->video ? CV_VIDEO : (uint32_t)(uintptr_t)s_cv_area, 0);
        sceKernelDcacheWritebackInvalidateAll();
        if (r->video) {
            for (uint32_t i = 0u; i < CV_AREA / 4u; i++) {
                s_cv_area[i] = seen[i];
            }
        }
        if (!s_mv_blocked) {
            cv_look(r->case_id, out);
        }
    }
    mv_row(r->case_id, made, rc, out, CV_WORDS);
}

/* The planes: a fixed series of bytes from 64 to 191, whose colours seldom reach an end of their range. */
static void cv_pattern(const char *case_id, int made, uint32_t size)
{
    uint32_t out[2] = {0, 0}, value = 0x13579BDFu;
    if (made) {
        for (uint32_t i = 128u; i < size; i++) {
            value = value * 1664525u + 1013904223u;
            s_yc_buffer[i] = (uint8_t)(64u + (value >> 25));
        }
        out[0] = size;
        out[1] = yc_hash(s_yc_buffer + 128, size - 128u);
    }
    hle_record(case_id, made ? "PASS" : "SKIP", 0u, out, 2);
}

/* A picture from sceMpegAvcDecode itself, in `format`, into the area. */
static int cv_direct(const char *decode, const char *look, uint32_t format, int made)
{
    uint32_t out[CV_WORDS];
    memset(out, 0, sizeof(out));
    made = made && !s_mv_blocked && s_yc_ready == 5 && cv_format(decode, format);
    out[14] = s_cv_set;
    if (made) {
        cv_fill();
        s_yc_pointer = s_cv_area;
        made = yc_decode(decode, yc_decode_direct);
    } else {
        mv_row(decode, 0, 0u, out, 6);
    }
    if (made) {
        cv_look(look, out);
    }
    hle_record(look, made ? "PASS" : "SKIP", 0u, out, CV_WORDS);
    return made;
}

static const CvRange k_cv_game[3] = {
    {"csc16-game-5650", 0, 0, 0, YC_W, YC_H, YC_STRIDE, 0},
    {"csc16-game-5551", 1, 0, 0, YC_W, YC_H, YC_STRIDE, 0},
    {"csc16-game-4444", 2, 0, 0, YC_W, YC_H, YC_STRIDE, 0},
};

/* The first one keeps the format of the last decode, as a game does. */
static const CvRange k_cv_ranges[] = {
    {"csc16-full-4444", 2, 0, 0, YC_W, YC_H, YC_STRIDE, 0},
    {"csc16-key", 3, 0, 0, YC_W, YC_H, YC_STRIDE, 0},
    {"csc16-full-5650", 0, 0, 0, YC_W, YC_H, YC_STRIDE, 0},
    {"csc16-full-5551", 1, 0, 0, YC_W, YC_H, YC_STRIDE, 0},
    {"csc16-w64-h64", 0, 0, 0, 64, 64, YC_STRIDE, 0},       /* what case 262 measured */
    {"csc16-w64", 0, 0, 0, 64, YC_H, YC_STRIDE, 0},
    {"csc16-h64", 0, 0, 0, YC_W, 64, YC_STRIDE, 0},
    {"csc16-h16", 0, 0, 0, YC_W, 16, YC_STRIDE, 0},
    {"csc16-w32", 0, 0, 0, 32, YC_H, YC_STRIDE, 0},
    {"csc16-w96", 0, 0, 0, 96, YC_H, YC_STRIDE, 0},
    {"csc16-w128", 0, 0, 0, 128, YC_H, YC_STRIDE, 0},
    {"csc16-w240", 0, 0, 0, 240, YC_H, YC_STRIDE, 0},
    {"csc16-w256", 0, 0, 0, 256, YC_H, YC_STRIDE, 0},
    {"csc16-w464", 0, 0, 0, 464, YC_H, YC_STRIDE, 0},
    {"csc16-x16", 0, 16, 0, 464, YC_H, YC_STRIDE, 0},
    {"csc16-y16", 0, 0, 16, YC_W, 256, YC_STRIDE, 0},
    {"csc16-fw480", 0, 0, 0, YC_W, YC_H, 480, 0},
    {"csc16-fw768", 0, 0, 0, YC_W, 192, 768, 0},
    {"csc16-fw1024", 0, 0, 0, YC_W, 128, 1024, 0},
    {"csc16-fw256", 0, 0, 0, 240, 160, 256, 0},
    {"csc16-video", 0, 0, 0, YC_W, YC_H, YC_STRIDE, 1},
};

static const CvRange k_cv_late = {"csc16-late-5650", 0, 0, 0, YC_W, YC_H, YC_STRIDE, 0};

/* No decode after a set-up or a decode that failed: the rows left are SKIP, and yc_close frees everything. */
static void cv_stop_unless(int ok)
{
    if (!ok && s_yc_ready == 5) {
        s_yc_ready = 4;
    }
}

static int hle_run(void)
{
    const int ready = yc_begin("csc16-load", "csc16-init", "csc16-memory");

    /* As a game does it: the format before the first decode, then a switch before a decode. */
    s_yc_format = k_cv_game[0].format;
    yc_open("csc16-open", 1);
    const uint32_t size = yc_prepare("csc16-ycbcr", 1);
    int ok = size > 128u;
    cv_stop_unless(ok);
    ok = yc_decode("csc16-decode-1", yc_decode_ycbcr) && ok;
    ok = yc_decode("csc16-decode-2", yc_decode_ycbcr) && ok && s_yc_pictures > 0;
    cv_convert(&k_cv_game[0], ok);
    ok = ok && cv_format("csc16-decode-3", k_cv_game[1].format);
    ok = yc_decode("csc16-decode-3", yc_decode_ycbcr) && ok;
    cv_convert(&k_cv_game[1], ok);
    ok = ok && cv_format("csc16-decode-4", k_cv_game[2].format);
    ok = yc_decode("csc16-decode-4", yc_decode_ycbcr) && ok;
    cv_convert(&k_cv_game[2], ok);

    /* The pattern: first in the format of the last decode, then with a switch before every conversion. */
    ok = ok && !s_mv_blocked;
    cv_pattern("csc16-pattern", ok, size);
    for (uint32_t i = 0u; i < sizeof(k_cv_ranges) / sizeof(k_cv_ranges[0]); i++) {
        const CvRange *r = &k_cv_ranges[i];
        cv_convert(r, ok && !s_mv_blocked && (i == 0u || cv_format(r->case_id, r->format)));
    }
    ok = ok && !s_mv_blocked && cv_format("csc16-decode-5", 3u);
    ok = yc_decode("csc16-decode-5", yc_decode_ycbcr) && ok;
    cv_pattern("csc16-pattern-again", ok, size);
    cv_convert(&k_cv_late, ok && cv_format(k_cv_late.case_id, k_cv_late.format));
    yc_stop("csc16-stop", ok, yc_stop_ycbcr);
    cv_stop_unless(ok);

    /* The first direct decode gives no picture, each one after it gives one (case 262). */
    int direct = ok && !s_mv_blocked && cv_format("csc16-direct-1", 0u);
    s_yc_pointer = s_cv_area;
    direct = yc_decode("csc16-direct-1", yc_decode_direct) && direct;
    direct = cv_direct("csc16-direct-2", "csc16-direct-5650", 0u, direct);
    direct = cv_direct("csc16-direct-3", "csc16-direct-5551", 1u, direct);
    direct = cv_direct("csc16-direct-4", "csc16-direct-4444", 2u, direct);
    s_yc_pointer = s_cv_area;
    yc_stop("csc16-direct-stop", direct, yc_stop_direct);
    yc_close("csc16-close");

    const int able = ready && !s_mv_blocked;
    mv_row("csc16-finish", able, able ? yc_do("csc16-finish", yc_finish, 0, 0, 0) : 0u, NULL, 0);
    mv_unload_mpeg("csc16-unload");
    return !s_mv_blocked;
}

#endif /* HLE_CASE_MPEG_CSC16 */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_MPEG_REST

/* #302, PSP-MPEG-REST-001: the movie calls that no PSP had answered, on the project's own movie. Its
   access units have a size of their own each (mv_access_unit), so a row's out0 names the picture.

   Part 1, one handle: the sizes for PCM sound; the PCM and the data getter on streams that the movie does
   not have; the video getter while its stream is set to skip, and after it; a flush of one stream and of
   all. Part 2, a second handle: a copy between two YCbCr buffers in both orders of the arguments; the
   conversion into 16 bits for wider ranges, other origins and frame widths; the direct decode into 16 bits;
   a decoder flush with one picture still inside.

   Left out: a NULL or foreign pointer, a copy of a mode 2 or an empty buffer (the call follows the plane
   pointers of a header), and mode 3, whose second decode never returned. */
uint32_t nkMpegQueryPcmEsSize(void **mpeg, uint32_t *es_size, uint32_t *out_size);
uint32_t nkMpegGetPcmAu(void **mpeg, void *stream, uint32_t *au, uint32_t *attribute);
uint32_t nkMpegGetUserdataAu(void **mpeg, void *stream, uint32_t *au, uint32_t *attribute);
uint32_t nkMpegChangeGetAuMode(void **mpeg, void *stream, int mode);
uint32_t nkMpegFlushStream(void **mpeg, void *stream);
uint32_t nkMpegFlushAllStream(void **mpeg);
uint32_t nkMpegAvcCopyYCbCr(void **mpeg, void *first, void *second);
uint32_t nkMpegAvcDecodeFlush(void **mpeg);

#define MR_YCBCR_BYTES 0x2FD80u         /* 480x272 in mode 1 (case 262) */
#define MR_TO_WORDS (1024u * 288u)      /* room for a frame width of 1024 at four bytes a pixel */
#define MR_HASHED (1024u * 272u * 2u)
#define MR_FILL 0x5A5Au

static uint32_t s_mr_to[MR_TO_WORDS] __attribute__((aligned(64)));
static uint8_t s_mr_was[2][MR_YCBCR_BYTES] __attribute__((aligned(64)));
static uint8_t s_yc_copy[256u << 10] __attribute__((aligned(64)));
static uint8_t s_mr_es[4096] __attribute__((aligned(64)));
static uint32_t s_mr_au[16] __attribute__((aligned(64)));
static uint32_t s_mr_words[16] __attribute__((aligned(64)));
static void *s_mr_stream[2];            /* PCM and data */

static uint32_t mr_pcm_size(const uint32_t *a) { (void)a; return nkMpegQueryPcmEsSize(&s_yc_mpeg, &s_mr_words[0], &s_mr_words[1]); }
static uint32_t mr_regist(const uint32_t *a)
{
    s_mr_stream[a[0]] = nkMpegRegistStream(&s_yc_mpeg, (int)a[0] + 2, 0);
    return s_mr_stream[a[0]] != NULL ? 0u : 1u;
}
static uint32_t mr_unregist(const uint32_t *a) { return nkMpegUnRegistStream(&s_yc_mpeg, s_mr_stream[a[0]]); }
static uint32_t mr_init_au(const uint32_t *a) { (void)a; return nkMpegInitAu(&s_yc_mpeg, s_mr_es, s_mr_au); }
static uint32_t mr_get_pcm(const uint32_t *a) { (void)a; return nkMpegGetPcmAu(&s_yc_mpeg, s_mr_stream[0], s_mr_au, s_mr_words); }
static uint32_t mr_get_data(const uint32_t *a) { (void)a; return nkMpegGetUserdataAu(&s_yc_mpeg, s_mr_stream[1], s_mr_au, s_mr_words); }
static uint32_t mr_mode(const uint32_t *a) { return nkMpegChangeGetAuMode(&s_yc_mpeg, s_yc_stream, (int)a[0]); }
static uint32_t mr_flush_one(const uint32_t *a) { (void)a; return nkMpegFlushStream(&s_yc_mpeg, s_yc_stream); }
static uint32_t mr_flush_all(const uint32_t *a) { (void)a; return nkMpegFlushAllStream(&s_yc_mpeg); }
static uint32_t mr_init_copy(const uint32_t *a) { (void)a; return nkMpegAvcInitYCbCr(&s_yc_mpeg, 1, YC_W, YC_H, s_yc_copy); }
static uint32_t mr_copy(const uint32_t *a) { return nkMpegAvcCopyYCbCr(&s_yc_mpeg, (void *)a[0], (void *)a[1]); }
static uint32_t mr_csc(const uint32_t *a) { return nkMpegAvcCsc(&s_yc_mpeg, (void *)a[1], s_yc_range, (int)a[0], s_mr_to); }
static uint32_t mr_decoder_flush(const uint32_t *a) { (void)a; return nkMpegAvcDecodeFlush(&s_yc_mpeg); }

/* A call whose row has nothing but its result. */
static uint32_t mr_call(const char *case_id, int usable, uint32_t (*fn)(const uint32_t *a), uint32_t a0)
{
    const int made = usable && !s_mv_blocked && s_yc_ready == 5;
    const uint32_t rc = made ? yc_do(case_id, fn, a0, 0, 0) : 0u;
    mv_row(case_id, made, rc, NULL, 0);
    return made ? rc : MV_NOT_CALLED;
}

/* Fills the ring. out0: the packets put, out1, out2: the free packets before and after, out3: how far the
   movie is read. */
static void mr_fill(const char *case_id)
{
    uint32_t out[4] = {0, 0, 0, 0};
    const int made = !s_mv_blocked && s_yc_ready == 5;
    if (made) {
        out[1] = yc_do(case_id, yc_available, 0, 0, 0);
        if (out[1] > 0u && out[1] <= (uint32_t)YC_PACKETS) {
            out[0] = yc_do(NULL, yc_put, out[1], out[1], 0);
        }
        out[2] = yc_do(NULL, yc_available, 0, 0, 0);
        out[3] = s_yc_cursor;
    }
    mv_row(case_id, made, 0u, out, 4);
}

/* One sceMpegGetAvcAu, nothing put before it. out0: the access unit's size, out1: its time, out2: the
   attribute, out3: the free packets after it, out4 to out6: the ring's words 1 to 3. The size reads 0, the
   time and the attribute 0xCAFE000n when the call left them alone. */
static void mr_au(const char *case_id)
{
    uint32_t out[7] = {0, 0, 0, 0, 0, 0, 0}, rc = 0;
    const int made = !s_mv_blocked && s_yc_ready == 5;
    if (made) {
        s_yc_au[0] = s_yc_au[1] = 0xCAFE0001u;
        s_yc_au[2] = s_yc_au[3] = 0xCAFE0002u;
        s_yc_au[5] = 0u;            /* no pattern: a size could be read as one */
        s_yc_value = (int)0xCAFE0003u;
        rc = yc_do(case_id, yc_get_au, 0, 0, 0);
        out[0] = s_yc_au[5];
        out[1] = s_yc_au[1];
        out[2] = (uint32_t)s_yc_value;
        out[3] = yc_do(NULL, yc_available, 0, 0, 0);
        memcpy(out + 4, s_yc_ring + 1, 12);
    }
    mv_row(case_id, made, rc, out, 7);
}

/* A getter on a stream that the movie does not have. out0, out1: the first two attribute words, out2 to
   out7: the access unit's six words, the first four filled with 0xCAFE000n before; out6 is 1 when the
   buffer (word 4) is still the one it was set up with. */
static void mr_absent(const char *case_id, uint32_t which)
{
    uint32_t out[8] = {0, 0, 0, 0, 0, 0, 0, 0}, rc = 0;
    const int made = !s_mv_blocked && s_yc_ready == 5 && s_mr_stream[which] != NULL;
    if (made) {
        for (uint32_t i = 0u; i < 16u; i++) {
            s_mr_words[i] = 0xCAFE0010u + i;
        }
        rc = yc_do(case_id, mr_init_au, 0, 0, 0);
        for (uint32_t i = 0u; i < 4u; i++) {
            s_mr_au[i] = 0xCAFE0000u + i;
        }
        const uint32_t buffer = s_mr_au[4];
        rc = rc == 0u ? yc_do(NULL, which == 0u ? mr_get_pcm : mr_get_data, 0, 0, 0) : MV_NOT_CALLED;
        memcpy(out, s_mr_words, 8);
        memcpy(out + 2, s_mr_au, 24);
        out[6] = s_mr_au[4] == buffer ? 1u : s_mr_au[4];
    }
    mv_row(case_id, made, rc, out, 8);
}

/* A flush. out0, out1: the free packets before and after, out2 to out4, out5 to out7: the ring's words 1 to
   3 before and after. */
static void mr_flush(const char *case_id, uint32_t (*fn)(const uint32_t *a))
{
    uint32_t out[8] = {0, 0, 0, 0, 0, 0, 0, 0}, rc = 0;
    const int made = !s_mv_blocked && s_yc_ready == 5;
    if (made) {
        out[0] = yc_do(case_id, yc_available, 0, 0, 0);
        memcpy(out + 2, s_yc_ring + 1, 12);
        rc = yc_do(NULL, fn, 0, 0, 0);
        memcpy(out + 5, s_yc_ring + 1, 12);
        out[1] = yc_do(NULL, yc_available, 0, 0, 0);
    }
    mv_row(case_id, made, rc, out, 8);
}

/* Where group `number` of the movie starts: the pack with its system header. */
static uint32_t mr_group_start(uint32_t number)
{
    for (uint32_t at = MV_PACK; at < s_mv_movie_bytes; at += MV_PACK) {
        if (s_mv_movie[at + 17u] == 0xBBu && s_mv_movie[at + 14u] == 0u && number-- == 0u) {
            return at;
        }
    }
    return MV_PACK;
}

static void mr_streams(void)
{
    uint32_t out[2] = {0, 0}, rc = 0;
    yc_open("mr-open", 1);
    const int made = !s_mv_blocked && s_yc_ready == 5;
    if (made) {
        s_mr_words[0] = 0xCAFE0000u;
        s_mr_words[1] = 0xCAFE0001u;
        rc = yc_do("mr-pcm-size", mr_pcm_size, 0, 0, 0);
        memcpy(out, s_mr_words, sizeof(out));
    }
    mv_row("mr-pcm-size", made, rc, out, 2);
    (void)mr_call("mr-pcm-regist", 1, mr_regist, 0u);
    (void)mr_call("mr-data-regist", 1, mr_regist, 1u);
    mr_absent("mr-pcm-empty", 0u);
    mr_absent("mr-data-empty", 1u);
    mr_au("mr-au-empty");
    mr_fill("mr-fill");
    mr_absent("mr-pcm-none", 0u);
    mr_absent("mr-data-none", 1u);
    mr_au("mr-au-1");
    mr_au("mr-au-2");
    (void)mr_call("mr-pcm-unregist", s_mr_stream[0] != NULL, mr_unregist, 0u);
    (void)mr_call("mr-data-unregist", s_mr_stream[1] != NULL, mr_unregist, 1u);

    (void)mr_call("mr-skip-on", 1, mr_mode, 1u);
    mr_au("mr-skip-1");
    mr_au("mr-skip-2");
    mr_au("mr-skip-3");
    (void)mr_call("mr-skip-off", 1, mr_mode, 0u);
    mr_au("mr-shown-1");
    mr_au("mr-shown-2");
    (void)mr_call("mr-mode-2", 1, mr_mode, 2u);
    mr_au("mr-mode-2-au");
    (void)mr_call("mr-mode-neg", 1, mr_mode, 0xFFFFFFFFu);
    mr_au("mr-mode-neg-au");
    (void)mr_call("mr-mode-0", 1, mr_mode, 0u);
    mr_au("mr-mode-0-au");

    mr_flush("mr-flush-one", mr_flush_one);
    mr_au("mr-one-1");
    mr_fill("mr-one-fill");
    mr_au("mr-one-2");
    mr_au("mr-one-3");
    mr_flush("mr-flush-all", mr_flush_all);
    mr_au("mr-all-1");
    s_yc_cursor = mr_group_start(2u);   /* where a player goes on after a jump */
    mr_fill("mr-all-fill");
    mr_au("mr-all-2");
    mr_au("mr-all-3");
    yc_close("mr-close");
}

/* How many bytes changed since the copy in `was`, and the first and the last of them. */
static void mr_changed(const uint8_t *was, const uint8_t *now, uint32_t *out)
{
    out[0] = out[1] = out[2] = 0u;
    for (uint32_t i = 0u; i < MR_YCBCR_BYTES; i++) {
        if (was[i] != now[i]) {
            if (out[0]++ == 0u) {
                out[1] = i;
            }
            out[2] = i;
        }
    }
}

/* One copy. The first buffer holds a picture, the second a fresh header over planes of 0x33. out0 to out2:
   what changed in the buffer with the picture, out3 to out5: in the other one, out6, out7: the hashes of
   their bytes from 128 on, out8, out9: the other one's words 0 and 1. */
static void mr_copy_row(const char *case_id, int made, uint8_t *first, uint8_t *second)
{
    uint32_t out[10] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, rc = 0;
    made = made && !s_mv_blocked && s_yc_ready == 5;
    if (made) {
        memcpy(s_yc_buffer, s_mr_was[0], MR_YCBCR_BYTES);
        memcpy(s_yc_copy, s_mr_was[1], MR_YCBCR_BYTES);
        sceKernelDcacheWritebackInvalidateAll();
        rc = yc_do(case_id, mr_copy, (uint32_t)first, (uint32_t)second, 0);
        sceKernelDcacheWritebackInvalidateAll();
        mr_changed(s_mr_was[0], s_yc_buffer, out);
        mr_changed(s_mr_was[1], s_yc_copy, out + 3);
        out[6] = yc_hash(s_yc_buffer + 128, MR_YCBCR_BYTES - 128u);
        out[7] = yc_hash(s_yc_copy + 128, MR_YCBCR_BYTES - 128u);
        memcpy(out + 8, s_yc_copy, 8);
    }
    mv_row(case_id, made, rc, out, 10);
}

/* The runs of changed halfwords in one row: how many, and where the first three start and how long they are. */
static void mr_runs(const uint16_t *line, uint32_t width, uint32_t *out)
{
    memset(out, 0, 28);
    for (uint32_t x = 0u; x < width; x++) {
        if (line[x] == MR_FILL || (x != 0u && line[x - 1u] != MR_FILL)) {
            continue;
        }
        const uint32_t run = out[0]++;
        if (run < 3u) {
            uint32_t end = x;
            for (; end < width && line[end] != MR_FILL; end++) {
            }
            out[1u + 2u * run] = x;
            out[2u + 2u * run] = end - x;
        }
    }
}

/* What a conversion or a direct decode wrote over 0x5A5A. out0: how many halfwords, out1, out2: the first
   and the last, out3: the hash of the first MR_HASHED bytes, out4 to out10: the runs of row 0 (how many,
   then start and length of three), out11 to out17: those of row 17, out18 to out21: the words at (0, 0),
   (0, 1), (16, 17) and (192, 97), where a row has `frame_width` halfwords. */
static void mr_picture(uint32_t frame_width, uint32_t *out)
{
    const uint16_t *to = (const uint16_t *)s_mr_to;
    sceKernelDcacheWritebackInvalidateAll();
    for (uint32_t i = 0u; i < MR_TO_WORDS * 2u; i++) {
        if (to[i] != MR_FILL) {
            if (out[0]++ == 0u) {
                out[1] = i;
            }
            out[2] = i;
        }
    }
    out[3] = yc_hash(s_mr_to, MR_HASHED);
    mr_runs(to, frame_width, out + 4);
    mr_runs(to + 17u * frame_width, frame_width, out + 11);
    memcpy(out + 18, to, 4);
    memcpy(out + 19, to + frame_width, 4);
    memcpy(out + 20, to + 17u * frame_width + 16u, 4);
    memcpy(out + 21, to + 97u * frame_width + 192u, 4);
}

static void mr_blank(void)
{
    for (uint32_t i = 0u; i < MR_TO_WORDS; i++) {
        s_mr_to[i] = MR_FILL * 0x10001u;
    }
    sceKernelDcacheWritebackInvalidateAll();
}

typedef struct MrRange {
    const char *case_id;
    int x, y, w, h, frame_width;
} MrRange;

static void mr_convert(const MrRange *r, int made, uint8_t *from)
{
    uint32_t out[22], rc = 0;
    memset(out, 0, sizeof(out));
    made = made && !s_mv_blocked && s_yc_ready == 5;
    if (made) {
        s_yc_range[0] = r->x;
        s_yc_range[1] = r->y;
        s_yc_range[2] = r->w;
        s_yc_range[3] = r->h;
        mr_blank();
        rc = yc_do(r->case_id, mr_csc, (uint32_t)r->frame_width, (uint32_t)from, 0);
        mr_picture((uint32_t)r->frame_width, out);
    }
    mv_row(r->case_id, made, rc, out, 22);
}

static const MrRange k_mr_whole[] = {
    {"mr-5650-whole", 0, 0, 480, 272, 512}, {"mr-5551-whole", 0, 0, 480, 272, 512}, {"mr-4444-whole", 0, 0, 480, 272, 512},
};
static const char *const k_mr_formats[] = {"mr-format-5650", "mr-format-5551", "mr-format-4444"};
/* 5650 only: widths, origins and frame widths. */
static const MrRange k_mr_ranges[] = {
    {"mr-w16", 0, 0, 16, 64, 512},     {"mr-w32", 0, 0, 32, 64, 512},     {"mr-w48", 0, 0, 48, 64, 512},
    {"mr-w96", 0, 0, 96, 64, 512},     {"mr-w128", 0, 0, 128, 64, 512},   {"mr-w256", 0, 0, 256, 64, 512},
    {"mr-x16", 16, 0, 64, 64, 512},    {"mr-x32", 32, 0, 64, 64, 512},    {"mr-y16", 0, 16, 64, 64, 512},
    {"mr-fw480", 0, 0, 480, 272, 480}, {"mr-fw1024", 0, 0, 480, 272, 1024},
};
static const MrRange k_mr_copied[] = {
    {"mr-copied", 0, 0, 480, 272, 512}, {"mr-swapped", 0, 0, 480, 272, 512},
};

/* A direct decode into 16 bits and what it wrote. */
static int mr_direct(const char *decode_id, const char *picture_id)
{
    uint32_t out[22];
    memset(out, 0, sizeof(out));
    mr_blank();
    s_yc_pointer = s_mr_to;
    const int ok = yc_decode(decode_id, yc_decode_direct);
    if (ok) {
        mr_picture(YC_STRIDE, out);
    }
    hle_record(picture_id, ok ? "PASS" : "SKIP", 0u, out, 22);
    return ok;
}

static void mr_pictures(void)
{
    static const char *const decodes[] = {"mr-direct-5650", "mr-direct-5551", "mr-direct-4444"};
    static const char *const pictures[] = {"mr-direct-5650-to", "mr-direct-5551-to", "mr-direct-4444-to"};
    static const char *const formats[] = {"mr-decode-5650", "mr-decode-5551", "mr-decode-4444"};
    yc_open("mr-open-2", 1);
    int ok = yc_prepare("mr-init-1", 1) == MR_YCBCR_BYTES;
    ok = yc_decode("mr-decode-1", yc_decode_ycbcr) && ok;
    ok = yc_decode("mr-decode-2", yc_decode_ycbcr) && ok;
    ok = yc_decode("mr-decode-3", yc_decode_ycbcr) && ok && s_yc_pictures > 0;
    if (ok) {
        memset(s_yc_copy, 0x33, sizeof(s_yc_copy));
        sceKernelDcacheWritebackInvalidateAll();
    }
    ok = mr_call("mr-init-2", ok, mr_init_copy, 0u) == 0u && ok;
    if (ok) {
        sceKernelDcacheWritebackInvalidateAll();
        memcpy(s_mr_was[0], s_yc_buffer, MR_YCBCR_BYTES);
        memcpy(s_mr_was[1], s_yc_copy, MR_YCBCR_BYTES);
    }
    mr_copy_row("mr-copy", ok, s_yc_buffer, s_yc_copy);
    mr_convert(&k_mr_copied[0], ok, s_yc_copy);
    mr_copy_row("mr-copy-swapped", ok, s_yc_copy, s_yc_buffer);
    mr_convert(&k_mr_copied[1], ok, s_yc_copy);
    mr_copy_row("mr-copy-same", ok, s_yc_buffer, s_yc_buffer);

    if (ok) {
        memcpy(s_yc_buffer, s_mr_was[0], MR_YCBCR_BYTES);
        sceKernelDcacheWritebackInvalidateAll();
    }
    for (uint32_t f = 0u; f < 3u; f++) {
        const int able = mr_call(k_mr_formats[f], ok, yc_decode_mode, f) == 0u;
        mr_convert(&k_mr_whole[f], able, s_yc_buffer);
        for (uint32_t i = 0u; f == 0u && i < sizeof(k_mr_ranges) / sizeof(k_mr_ranges[0]); i++) {
            mr_convert(&k_mr_ranges[i], able, s_yc_buffer);
        }
    }

    yc_stop("mr-stop", ok, yc_stop_ycbcr);
    s_yc_pointer = s_mr_to;
    ok = yc_decode("mr-direct-first", yc_decode_direct) && ok;
    for (uint32_t f = 0u; f < 3u; f++) {
        ok = mr_call(formats[f], ok, yc_decode_mode, f) == 0u && ok;
        ok = mr_direct(decodes[f], pictures[f]) && ok;
    }
    (void)mr_call("mr-decoder-flush", ok, mr_decoder_flush, 0u);
    s_yc_pointer = s_mr_to;
    yc_stop("mr-direct-stop", ok, yc_stop_direct);
    yc_close("mr-close-2");
}

static int hle_run(void)
{
    mv_build_movie();
    const int linked = mv_load_mpeg("mr-load") && mv_linked((const void *)nkMpegAvcCopyYCbCr, 0x0558B075u) == 1u &&
                       mv_linked((const void *)nkMpegGetPcmAu, 0x8C1E027Du) == 1u &&
                       mv_linked((const void *)nkMpegAvcDecodeFlush, 0x4571CC64u) == 1u;
    const uint32_t started = linked ? yc_do("mr-init", yc_init, 0, 0, 0) : 0u;
    mv_row("mr-init", linked, started, NULL, 0);
    uint32_t out[2] = {0, 0};
    const int ready = linked && started == 0u && !s_mv_blocked;
    if (ready) {
        out[0] = yc_do("mr-memory", yc_ring_query, YC_PACKETS, 0, 0);
        out[1] = yc_do(NULL, yc_query, 0, 0, 0);
        if (out[0] > 0u && out[0] <= YC_RING_CAP && out[1] > 0u && out[1] <= YC_MPEG_CAP) {
            s_yc_ring_size = out[0];
            s_yc_mpeg_size = out[1];
        }
    }
    mv_row("mr-memory", ready, 0u, out, 2);
    mr_streams();
    mr_pictures();
    const int able = ready && !s_mv_blocked;
    mv_row("mr-finish", able, able ? yc_do("mr-finish", yc_finish, 0, 0, 0) : 0u, NULL, 0);
    mv_unload_mpeg("mr-unload");
    return !s_mv_blocked;
}

#endif /* HLE_CASE_MPEG_REST */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_PSMF_PLAYER

__asm__(MV_LIBRARY("mv_scePsmfPlayer", "scePsmfPlayer")
        MV_STUB("mv_scePsmfPlayer", 0x235D8787, nkPlayerCreate)
        MV_STUB("mv_scePsmfPlayer", 0x9B71A274, nkPlayerDelete)
        MV_STUB("mv_scePsmfPlayer", 0x58B83577, nkPlayerSetPsmfCB)
        MV_STUB("mv_scePsmfPlayer", 0x2D0E4E0A, nkPlayerSetTempBuf)
        MV_STUB("mv_scePsmfPlayer", 0x1E57A8E7, nkPlayerConfigPlayer)
        MV_STUB("mv_scePsmfPlayer", 0x95A84EE5, nkPlayerStart)
        MV_STUB("mv_scePsmfPlayer", 0xA0B8CA55, nkPlayerUpdate)
        MV_STUB("mv_scePsmfPlayer", 0xF8EF08A6, nkPlayerGetCurrentStatus)
        MV_STUB("mv_scePsmfPlayer", 0x3EA82A4B, nkPlayerGetAudioOutSize)
        MV_STUB("mv_scePsmfPlayer", 0x1078C008, nkPlayerStop)
        MV_STUB("mv_scePsmfPlayer", 0x2BEB1569, nkPlayerBreak)
        MV_STUB("mv_scePsmfPlayer", 0xE792CD94, nkPlayerReleasePsmf)
        MV_STUB("mv_scePsmfPlayer", 0x46F61F8B, nkPlayerGetVideoData)
        ".text\n");
uint32_t nkMpegFinish(void);
uint32_t nkPlayerCreate(void **player, void *data);
uint32_t nkPlayerDelete(void **player);
uint32_t nkPlayerSetPsmfCB(void **player, const char *path);
uint32_t nkPlayerSetTempBuf(void **player, void *buffer, uint32_t size);
uint32_t nkPlayerConfigPlayer(void **player, int key, int value);
uint32_t nkPlayerStart(void **player, void *data, int pts);
uint32_t nkPlayerUpdate(void **player);
uint32_t nkPlayerGetCurrentStatus(void **player);
uint32_t nkPlayerGetAudioOutSize(void **player);
uint32_t nkPlayerStop(void **player);
uint32_t nkPlayerBreak(void **player);
uint32_t nkPlayerReleasePsmf(void **player);
uint32_t nkPlayerGetVideoData(void **player, void *data);

#define PP_BUFFER_BYTES 0x300000u
#define PP_TEMP_BYTES 0x10000u
#define PP_STATUS_PLAYING 4u
#define PP_MOVIE_PATH "host0:/nk_probe_movie.pmf"

static uint8_t s_pp_buffer[PP_BUFFER_BYTES] __attribute__((aligned(64)));
static uint8_t s_pp_temp[PP_TEMP_BYTES] __attribute__((aligned(64)));
static uint8_t s_pp_picture[512u * 272u * 4u] __attribute__((aligned(64)));
static void *s_pp_player;
static int s_pp_linked;

typedef uint32_t (*PpOne)(void **player);
static uint32_t pp_one(const uint32_t *a) { return ((PpOne)a[0])(&s_pp_player); }
static uint32_t pp_create(const uint32_t *a)
{
    uint32_t data[3] = {(uint32_t)s_pp_buffer, a[0], a[1]};
    return nkPlayerCreate(&s_pp_player, data);
}
static uint32_t pp_mpeg_init(const uint32_t *a) { (void)a; return nkMpegInit(); }
static uint32_t pp_mpeg_finish(const uint32_t *a) { (void)a; return nkMpegFinish(); }
static uint32_t pp_temp(const uint32_t *a) { return nkPlayerSetTempBuf(&s_pp_player, s_pp_temp, a[0]); }
static uint32_t pp_config(const uint32_t *a) { return nkPlayerConfigPlayer(&s_pp_player, (int)a[0], (int)a[1]); }
static uint32_t pp_set(const uint32_t *a) { return nkPlayerSetPsmfCB(&s_pp_player, (const char *)a[0]); }
static uint32_t pp_start(const uint32_t *a)
{
    uint32_t data[6] = {a[0], a[1], a[2], a[3], a[4], a[5]};
    return nkPlayerStart(&s_pp_player, data, (int)a[6]);
}
static uint32_t pp_video(const uint32_t *a)
{
    (void)a;
    uint32_t data[3] = {512u, (uint32_t)s_pp_picture, 0u};
    return nkPlayerGetVideoData(&s_pp_player, data);
}

/* A player row. result: the call's. out0: the status right after it, out1: whether the player word is
   set, out2: how long the call took in microseconds. */
static uint32_t pp_row(const char *case_id, uint32_t (*fn)(const uint32_t *a), uint32_t a0, uint32_t a1,
                       uint32_t a2, uint32_t a3, uint32_t a4, uint32_t a5, uint32_t a6)
{
    uint32_t out[3] = {0, 0, 0}, rc = 0;
    const int made = s_pp_linked && !s_mv_blocked;
    if (made) {
        hle_step(case_id);
        const uint32_t before = (uint32_t)sceKernelGetSystemTimeLow();
        rc = mv_call(NULL, fn, a0, a1, a2, a3, a4, a5, a6);
        out[2] = (uint32_t)sceKernelGetSystemTimeLow() - before;
        out[1] = s_pp_player != NULL;
        const int returned = !s_mv_blocked;
        if (returned) {
            out[0] = mv_call(NULL, pp_one, (uint32_t)nkPlayerGetCurrentStatus, 0, 0, 0, 0, 0, 0);
        }
    }
    mv_row(case_id, made, rc, out, 3);
    return made ? rc : MV_NOT_CALLED;
}

static uint32_t pp_plain(const char *case_id, PpOne fn)
{
    return pp_row(case_id, pp_one, (uint32_t)fn, 0, 0, 0, 0, 0, 0);
}
static uint32_t pp_go(const char *case_id, uint32_t codec, uint32_t stream, uint32_t mode)
{
    return pp_row(case_id, pp_start, codec, stream, 0u, 0u, mode, 1u, 0u);
}

static uint32_t mv_load_module(const uint32_t *a) { return (uint32_t)sceUtilityLoadModule((int)a[0]); }
static uint32_t mv_unload_module(const uint32_t *a) { return (uint32_t)sceUtilityUnloadModule((int)a[0]); }

#define PP_FIRST_UTILITY 0x0304u
#define PP_UTILITIES 12u
static uint8_t s_pp_loaded[PP_UTILITIES];

/* Which of the console's utility modules brings scePsmfPlayer: each audio and video module after
   mpegbase (0x0303), the documented ones and the numbers behind them. out0..out11: the load results,
   out12: whether the library is linked afterwards. */
static void pp_console_modules(void)
{
    uint32_t out[PP_UTILITIES + 1u];
    for (uint32_t i = 0u; i < PP_UTILITIES; i++) {
        out[i] = s_pp_linked ? MV_NOT_CALLED
                             : mv_call(i == 0u ? "pp-console-modules" : NULL, mv_load_module,
                                       PP_FIRST_UTILITY + i, 0, 0, 0, 0, 0, 0);
        s_pp_loaded[i] = out[i] == 0u;
        s_pp_linked = mv_linked((const void *)nkPlayerCreate, 0x235D8787u) == 1u;
        if (s_pp_loaded[i] && !s_pp_linked) {
            (void)mv_call(NULL, mv_unload_module, PP_FIRST_UTILITY + i, 0, 0, 0, 0, 0, 0);
            s_pp_loaded[i] = 0u;
        }
    }
    out[PP_UTILITIES] = mv_linked((const void *)nkPlayerCreate, 0x235D8787u);
    mv_row("pp-console-modules", 1, out[PP_UTILITIES], out, PP_UTILITIES + 1u);
}

static SceUID s_pp_modules[2] = {-1, -1};

static uint32_t pp_unload_file(const uint32_t *a)
{
    int status = 0;
    const int stopped = sceKernelStopModule((SceUID)a[0], 0, NULL, &status, NULL);
    const int unloaded = sceKernelUnloadModule((SceUID)a[0]);
    return stopped < 0 ? (uint32_t)stopped : unloaded < 0 ? (uint32_t)unloaded : 0u;
}

#ifdef PSMF_PLAYER_PATH
__asm__(MV_LIBRARY_AS("mv_sceUmdUser", "sceUmdUser", "0x40010000")
        MV_STUB("mv_sceUmdUser", 0x46EBB729, nkUmdCheckMedium)
        MV_STUB("mv_sceUmdUser", 0xC6183D47, nkUmdActivate)
        MV_STUB("mv_sceUmdUser", 0x56202973, nkUmdWaitDriveStatWithTimer)
        ".text\n");
int nkUmdCheckMedium(void);
int nkUmdActivate(int unit, const char *drive);
int nkUmdWaitDriveStatWithTimer(int state, uint32_t limit);
#define PP_DRIVE_READY 0x20     /* PSP_UMD_READY */

/* A file on the disc in the drive: the drive is started first, for at most four seconds. */
static uint32_t pp_start_disc(const uint32_t *a)
{
    (void)a;
    if (nkUmdCheckMedium() == 0) {
        return 0x80010013u;         /* no such device: the drive is empty */
    }
    const int started = nkUmdActivate(1, "disc0:");
    if (started < 0) {
        return (uint32_t)started;
    }
    const int ready = nkUmdWaitDriveStatWithTimer(PP_DRIVE_READY, 4000000u);
    return ready < 0 ? (uint32_t)ready : 0u;
}

static uint32_t pp_load_file(const uint32_t *a)
{
    int status = 0;
    const SceUID module = sceKernelLoadModule((const char *)a[0], 0, NULL);
    if (module < 0) {
        return (uint32_t)module;
    }
    s_pp_modules[a[1]] = module;
    const int started = sceKernelStartModule(module, 0, NULL, &status, NULL);
    return started < 0 ? (uint32_t)started : 0u;
}
#endif

/* The operator's own module files, when the build names them. out0, out1: the results for the scePsmf
   library and the player (or for the disc drive, when that failed first); out2: whether the player's library is linked afterwards. */
static void pp_named_modules(void)
{
    uint32_t out[3] = {MV_NOT_CALLED, MV_NOT_CALLED, 0u};
    int made = 0;
#ifdef PSMF_PLAYER_PATH
    if (!s_pp_linked && !s_mv_blocked) {
        static const char player[] = PSMF_PLAYER_PATH;
        made = 1;
        out[1] = strncmp(player, "disc0:", 6) == 0 ? mv_call("pp-named-disc", pp_start_disc, 0, 0, 0, 0, 0, 0, 0) : 0u;
#ifdef PSMF_LIB_PATH
        if (out[1] == 0u) {
            out[0] = mv_call("pp-named-modules", pp_load_file, (uint32_t)PSMF_LIB_PATH, 0, 0, 0, 0, 0, 0);
        }
#endif
        if (out[1] == 0u) {
            out[1] = mv_call("pp-named-player", pp_load_file, (uint32_t)player, 1, 0, 0, 0, 0, 0);
        }
        s_pp_linked = mv_linked((const void *)nkPlayerCreate, 0x235D8787u) == 1u;
    }
#endif
    out[2] = mv_linked((const void *)nkPlayerCreate, 0x235D8787u);
    mv_row("pp-named-modules", made, made ? out[1] : 0u, out, 3);
}

static int pp_write_movie(void)
{
    uint32_t out[1] = {0};
    int wrote = -1;
    if (s_pp_linked) {
        hle_step("pp-movie");
        mv_build_movie();
        out[0] = s_mv_movie_bytes;
        const SceUID fd = sceIoOpen(PP_MOVIE_PATH, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
        wrote = fd < 0 ? fd : sceIoWrite(fd, s_mv_movie, s_mv_movie_bytes);
        if (fd >= 0) {
            (void)sceIoClose(fd);
        }
    }
    mv_row("pp-movie", s_pp_linked, (uint32_t)wrote, out, 1);
    return wrote == (int)s_mv_movie_bytes;
}

/* Up to 150 frames, 1/60 s apart, of Update and GetVideoData, until the status leaves PLAYING. out0: frames,
   out1: Updates that did not answer 0, out2: the first such answer, out3: pictures delivered, out4: the
   first refusal of the picture call, out5: the status at the end. */
static void pp_play(void)
{
    uint32_t out[6] = {0, 0, 0, 0, 0, 0};
    const int made = s_pp_linked && !s_mv_blocked;
    if (made) {
        hle_step("pp-play");
        for (out[5] = PP_STATUS_PLAYING; out[0] < 150u && out[5] == PP_STATUS_PLAYING && !s_mv_blocked; out[0]++) {
            const uint32_t updated = mv_call(NULL, pp_one, (uint32_t)nkPlayerUpdate, 0, 0, 0, 0, 0, 0);
            if (updated != 0u && out[1]++ == 0u) {
                out[2] = updated;
            }
            const uint32_t picture = mv_call(NULL, pp_video, 0, 0, 0, 0, 0, 0, 0);
            if (picture == 0u) {
                out[3]++;
            } else if (out[4] == 0u) {
                out[4] = picture;
            }
            out[5] = mv_call(NULL, pp_one, (uint32_t)nkPlayerGetCurrentStatus, 0, 0, 0, 0, 0, 0);
            if (out[0] % 30u == 0u) {
                hle_step("pp-play-frames");
            }
            (void)sceKernelDelayThread(16683);
        }
    }
    mv_row("pp-play", made, s_mv_blocked ? MV_WAIT_TIMEOUT : out[5], out, 6);
}

static int hle_run(void)
{
    const int mpeg = mv_load_mpeg("pp-load");
    if (mpeg) {
        s_pp_linked = mv_linked((const void *)nkPlayerCreate, 0x235D8787u) == 1u;
    }
    pp_console_modules();
    pp_named_modules();
    const int movie = pp_write_movie();

    /* Without sceMpegInit, as a PSP refused it (boot 406); every other row is after it. */
    (void)pp_row("pp-create-no-init", pp_create, PP_BUFFER_BYTES, 0x20u, 0, 0, 0, 0, 0);
    (void)pp_row("pp-mpeg-init", pp_mpeg_init, 0, 0, 0, 0, 0, 0, 0);

    /* Create: a buffer one byte under the size the runtime accepts, priorities outside its range, a
       good one, and a second one over the live player. */
    (void)pp_row("pp-create-small", pp_create, 0x285800u - 1u, 0x20u, 0, 0, 0, 0, 0);
    (void)pp_row("pp-create-prio-low", pp_create, PP_BUFFER_BYTES, 0x0Fu, 0, 0, 0, 0, 0);
    (void)pp_row("pp-create-prio-high", pp_create, PP_BUFFER_BYTES, 0x6Eu, 0, 0, 0, 0, 0);
    (void)pp_row("pp-create", pp_create, PP_BUFFER_BYTES, 0x20u, 0, 0, 0, 0, 0);

    /* Created, no movie yet. This player makes the whole way to the end of the movie; what could spoil it
       (Stop, Break and Release too early, a missing file, a refused start) is asked of the next one. */
    (void)pp_plain("pp-init-update", nkPlayerUpdate);
    (void)pp_go("pp-init-start", 0x0Eu, 0u, 0u);
    (void)pp_plain("pp-init-audio-size", nkPlayerGetAudioOutSize);
    static const int config[][2] = {{0, 0}, {0, 1}, {0, 2}, {0, -1}, {1, -2}, {1, -1}, {1, 0}, {1, 4}, {2, 0}, {-1, 0}, {1, 3}};
    static const char *const config_rows[] = {"pp-config-loop-0", "pp-config-loop-1", "pp-config-loop-2", "pp-config-loop-neg",
                                              "pp-config-pixel-neg2", "pp-config-pixel-neg1", "pp-config-pixel-0",
                                              "pp-config-pixel-4", "pp-config-key-2", "pp-config-key-neg", "pp-config-pixel-3"};
    for (uint32_t i = 0u; i < sizeof(config_rows) / sizeof(config_rows[0]); i++) {
        (void)pp_row(config_rows[i], pp_config, (uint32_t)config[i][0], (uint32_t)config[i][1], 0, 0, 0, 0, 0);
    }
    (void)pp_row("pp-temp-small", pp_temp, PP_TEMP_BYTES - 1u, 0, 0, 0, 0, 0, 0);
    (void)pp_row("pp-temp", pp_temp, PP_TEMP_BYTES, 0, 0, 0, 0, 0, 0);
    (void)pp_row("pp-temp-twice", pp_temp, PP_TEMP_BYTES, 0, 0, 0, 0, 0, 0);

    /* The movie, twice. */
    (void)pp_row("pp-set", pp_set, (uint32_t)PP_MOVIE_PATH, 0, 0, 0, 0, 0, 0);
    (void)pp_row("pp-set-twice", pp_set, (uint32_t)PP_MOVIE_PATH, 0, 0, 0, 0, 0, 0);

    /* The movie is set, not started. */
    (void)pp_row("pp-standby-temp", pp_temp, PP_TEMP_BYTES, 0, 0, 0, 0, 0, 0);
    (void)pp_plain("pp-standby-update", nkPlayerUpdate);
    (void)pp_plain("pp-standby-audio-size", nkPlayerGetAudioOutSize);

    /* Playing. */
    (void)pp_go("pp-start", 0x0Eu, 0u, 0u);
    (void)pp_go("pp-start-twice", 0x0Eu, 0u, 0u);
    (void)pp_plain("pp-playing-update", nkPlayerUpdate);
    (void)pp_plain("pp-playing-audio-size", nkPlayerGetAudioOutSize);
    (void)pp_row("pp-playing-config", pp_config, 0u, 1u, 0, 0, 0, 0, 0);
    (void)pp_row("pp-playing-temp", pp_temp, PP_TEMP_BYTES, 0, 0, 0, 0, 0, 0);
    pp_play();
    (void)pp_plain("pp-played-update", nkPlayerUpdate);
    (void)pp_plain("pp-played-break", nkPlayerBreak);
    (void)pp_plain("pp-break-twice", nkPlayerBreak);
    (void)pp_plain("pp-stop", nkPlayerStop);
    (void)pp_plain("pp-stop-twice", nkPlayerStop);
    (void)pp_go("pp-restart", 0x0Eu, 0u, 0u);
    (void)pp_plain("pp-restop", nkPlayerStop);
    (void)pp_plain("pp-release", nkPlayerReleasePsmf);
    (void)pp_plain("pp-release-twice", nkPlayerReleasePsmf);
    (void)pp_plain("pp-delete", nkPlayerDelete);

    /* Deleted: every call once more on the same player word. */
    (void)pp_plain("pp-gone-delete", nkPlayerDelete);
    (void)pp_plain("pp-gone-update", nkPlayerUpdate);
    (void)pp_plain("pp-gone-stop", nkPlayerStop);
    (void)pp_plain("pp-gone-break", nkPlayerBreak);
    (void)pp_plain("pp-gone-release", nkPlayerReleasePsmf);
    (void)pp_plain("pp-gone-audio-size", nkPlayerGetAudioOutSize);
    (void)pp_row("pp-gone-config", pp_config, 0u, 1u, 0, 0, 0, 0, 0);
    (void)pp_row("pp-gone-temp", pp_temp, PP_TEMP_BYTES, 0, 0, 0, 0, 0, 0);
    (void)pp_row("pp-gone-set", pp_set, (uint32_t)PP_MOVIE_PATH, 0, 0, 0, 0, 0, 0);
    (void)pp_go("pp-gone-start", 0x0Eu, 0u, 0u);

    /* A second player for the early and refused calls. */
    (void)pp_row("pp-state-create", pp_create, PP_BUFFER_BYTES, 0x20u, 0, 0, 0, 0, 0);
    (void)pp_plain("pp-init-release", nkPlayerReleasePsmf);
    (void)pp_plain("pp-init-stop", nkPlayerStop);
    (void)pp_plain("pp-init-break", nkPlayerBreak);
    (void)pp_row("pp-state-temp", pp_temp, PP_TEMP_BYTES, 0, 0, 0, 0, 0, 0);
    (void)pp_row("pp-set-missing", pp_set, (uint32_t)"host0:/nk_probe_no_movie.pmf", 0, 0, 0, 0, 0, 0);
    (void)pp_row("pp-state-set", pp_set, (uint32_t)PP_MOVIE_PATH, 0, 0, 0, 0, 0, 0);
    (void)pp_go("pp-start-codec", 0x0Bu, 0u, 0u);
    (void)pp_go("pp-start-stream", 0x0Eu, 9u, 0u);
    (void)pp_go("pp-start-mode", 0x0Eu, 0u, 9u);
    (void)pp_plain("pp-standby-stop", nkPlayerStop);
    (void)pp_plain("pp-standby-break", nkPlayerBreak);
    (void)pp_go("pp-state-start", 0x0Eu, 0u, 0u);
    (void)pp_plain("pp-state-delete", nkPlayerDelete);

    /* The riskiest last: deleted while the movie plays, and created over a live player. */
    (void)pp_row("pp-again-create", pp_create, PP_BUFFER_BYTES, 0x20u, 0, 0, 0, 0, 0);
    (void)pp_row("pp-again-temp", pp_temp, PP_TEMP_BYTES, 0, 0, 0, 0, 0, 0);
    (void)pp_row("pp-again-set", pp_set, (uint32_t)PP_MOVIE_PATH, 0, 0, 0, 0, 0, 0);
    (void)pp_go("pp-again-start", 0x0Eu, 0u, 0u);
    (void)pp_plain("pp-delete-playing", nkPlayerDelete);
    (void)pp_row("pp-third-create", pp_create, PP_BUFFER_BYTES, 0x20u, 0, 0, 0, 0, 0);
    (void)pp_row("pp-create-over", pp_create, PP_BUFFER_BYTES, 0x20u, 0, 0, 0, 0, 0);
    (void)pp_plain("pp-delete-last", nkPlayerDelete);
    (void)pp_row("pp-mpeg-finish", pp_mpeg_finish, 0, 0, 0, 0, 0, 0, 0);

    if (s_pp_linked) {
        (void)sceIoRemove(PP_MOVIE_PATH);
    }
    /* What was loaded goes again, the player before what it uses. */
    uint32_t left = 0u;
    if (!s_mv_blocked) {
        hle_step("pp-unload");
        for (int i = 1; i >= 0; i--) {
            if (s_pp_modules[i] >= 0) {
                left += mv_call(NULL, pp_unload_file, (uint32_t)s_pp_modules[i], 0, 0, 0, 0, 0, 0) != 0u;
            }
        }
        for (uint32_t i = 0u; i < PP_UTILITIES; i++) {
            if (s_pp_loaded[i]) {
                left += mv_call(NULL, mv_unload_module, PP_FIRST_UTILITY + i, 0, 0, 0, 0, 0, 0) != 0u;
            }
        }
    }
    hle_record("pp-unload", s_mv_blocked ? "SKIP" : "PASS", left, NULL, 0);
    mv_unload_mpeg("pp-unload-mpeg");
    return !s_mv_blocked && (movie || !s_pp_linked);
}

#endif /* HLE_CASE_PSMF_PLAYER */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_NET_ARGS || PSP_ORACLE_CASE == HLE_CASE_USER_MISC || \
    PSP_ORACLE_CASE == HLE_CASE_UTILITY_ARGS || PSP_ORACLE_CASE == HLE_CASE_IMPOSE_LANGUAGE || \
    PSP_ORACLE_CASE == HLE_CASE_UTILITY_BUSY || PSP_ORACLE_CASE == HLE_CASE_LIBC_POINTERS || \
    PSP_ORACLE_CASE == HLE_CASE_ASYNC_POOLS || PSP_ORACLE_CASE == HLE_CASE_FIRST_CALLS || \
    PSP_ORACLE_CASE == HLE_CASE_NET_TEARDOWN || PSP_ORACLE_CASE == HLE_CASE_DISC_STAT || \
    PSP_ORACLE_CASE == HLE_CASE_SOUND_CODECS || PSP_ORACLE_CASE == HLE_CASE_MPEG_SIZES || \
    PSP_ORACLE_CASE == HLE_CASE_SAVEDATA_CODES

/* #6094's six cases, and #5868's and #2397's, share one way to run. The calls run on a worker thread, and the main
   thread waits for it with a timeout, so a call that never returns ends the case and is named by the
   last step marker. Every row is written as soon as its calls are done. Rows that were not reached are
   written as SKIP by the main thread, so the shape is fixed. Rows hold raw return words. */

typedef struct HleArgRow {
    const char *case_id;
    uint32_t words;
} HleArgRow;

static volatile uint32_t s_arg_next;     /* rows written so far */
static volatile int s_arg_stop;          /* the worker found a state it must not go on from */
static volatile int s_arg_cut;           /* a worker was ended from outside: a call it made never returned */

static void hle_arg_row(const HleArgRow *rows, uint32_t result, const uint32_t *out)
{
    const uint32_t index = s_arg_next;
    s_arg_next = index + 1u;
    hle_record(rows[index].case_id, "PASS", result, out, rows[index].words);
}

static void hle_arg_skip_to(const HleArgRow *rows, uint32_t end)
{
    for (uint32_t index = s_arg_next; index < end; index++) {
        s_arg_next = index + 1u;
        hle_skip(rows[index].case_id, rows[index].words);
    }
}

/* The address of a call whose PSPSDK declaration returns nothing, for a call that keeps what it leaves in
   $v0. It goes through a volatile, because GCC turns a call it can see through another type into a trap. */
__attribute__((unused)) static uintptr_t hle_arg_address(uintptr_t function)
{
    volatile uintptr_t address = function;
    return address;
}

__attribute__((unused)) static void hle_arg_fill(uint32_t *out, uint32_t words)
{
    for (uint32_t i = 0; i < words; i++) {
        out[i] = HLE_SENTINEL;
    }
}

/* 1 when the worker ended by itself within `wait_us`, 0 when it did not (s_arg_cut: it ran and is gone now),
   -1 when it could not be ended. It is weaker than the main thread (0x20): a PSP does not switch between
   equal priorities, so a call that loops without waiting would keep the main thread's timeout from running. */
__attribute__((unused))
static int hle_arg_worker(const char *name, SceKernelThreadEntry entry, uint32_t wait_us)
{
    const SceUID worker = sceKernelCreateThread(name, entry, 0x30, 0x8000, THREAD_ATTR_USER, NULL);
    if (worker < 0) {
        return 0;
    }
    if (sceKernelStartThread(worker, 0, NULL) < 0) {
        (void)sceKernelDeleteThread(worker);
        return 0;
    }
    SceUInt timeout = wait_us;
    if (sceKernelWaitThreadEnd(worker, &timeout) >= 0) {
        (void)sceKernelDeleteThread(worker);
        return 1;
    }
    s_arg_cut = 1;
    hle_step("worker-timeout");
    return sceKernelTerminateDeleteThread(worker) >= 0 ? 0 : -1;
}

/* Code of this module could still run after an unload: module_stop refuses, no completion line is
   written, and the runner asks for a power cycle (as hle-adhoc-pdp does). */
__attribute__((unused)) static void hle_arg_unsafe(const char *step)
{
    s_hle_main_thread = -1;
    hle_step(step);
    for (;;) {
        (void)sceKernelSleepThread();
    }
}
#endif

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_NET_ARGS

/* What sceNet's address text calls and the ad hoc control library's Init, AddHandler, DelHandler and
   Term answer in the wrong and in the right order. The build can link no create, join, connect, scan,
   disconnect or socket call (Makefile gate), so nothing is sent, and none that reads the console's own
   address. The product code and every address are made up.

   Rows:
   - netarg-switch-begin, netarg-switch-end (2): sceWlanGetSwitchState, sceWlanDevIsPowerOn.
   - netarg-load (2): the COMMON and ADHOC net modules.
   - netarg-ether-preinit (3), before sceNetInit, and netarg-ether-<n> (3), after it:
     sceNetEtherStrton of k_net_text's texts, each in a zeroed 64-byte buffer: the return, then the
     8 output bytes (6 and 2 behind them), which held 0xA5 before.
   - netarg-ntostr (7): sceNetEtherNtostr of 01 23 45 67 89 ab: the return and 24 bytes of text.
   - netarg-init (2): sceNetInit, sceNetAdhocInit.
   - netarg-before-init (4): AddHandler, DelHandler(0), GetState and Term before sceNetAdhocctlInit.
   - netarg-initargs (11): sceNetAdhocctlInit(stack, priority, id type) for k_net_init's sets; one that
     returns 0 is ended again at once.
   - netarg-ctl-init (1): a right Init. A second one is not asked: PSPAutotests recorded 0x80410B07 for it, and
     that it takes the library down (GetState answers 0x80410B08 after it).
   - netarg-handlers (6): AddHandler five times, and once with a NULL handler.
   - netarg-delete (9): DelHandler of 100, -1 and 4; of 1, and of 1 again; AddHandler; DelHandler of 0
     and 2; AddHandler.
   - netarg-term-held (6): Term with handlers left; Term again; AddHandler, DelHandler(0) and GetState
     with its state word after it.
   - netarg-reinit (5): Init again; DelHandler(0); AddHandler; DelHandler of what it gave; Term.
   - netarg-types (6): Init and Term with id type 1, with 2 and with -1.
   - netarg-teardown (4): sceNetAdhocTerm, sceNetTerm, unload ADHOC, unload COMMON, each only when the one
     before it worked. After a call that never returned nothing is ended: its library's code could still run. */

#include <pspnet.h>
#include <pspnet_adhoc.h>
#include <pspnet_adhocctl.h>
#include <psputility_netmodules.h>
#include <pspwlan.h>

#define HLE_NET_MEASURE_WAIT_US 60000000u
#define HLE_NET_TEARDOWN_WAIT_US 20000000u
#define HLE_NET_STACK 0x2000
#define HLE_NET_PRIORITY 0x20
#define HLE_NET_INITS 11u

static const HleArgRow k_net_rows[] = {
    {"netarg-switch-begin", 2u}, {"netarg-load", 2u}, {"netarg-ether-preinit", 3u},
    {"netarg-init", 2u},
    {"netarg-ether-0", 3u}, {"netarg-ether-1", 3u}, {"netarg-ether-2", 3u}, {"netarg-ether-3", 3u},
    {"netarg-ether-4", 3u}, {"netarg-ether-5", 3u}, {"netarg-ether-6", 3u}, {"netarg-ether-7", 3u},
    {"netarg-ether-8", 3u}, {"netarg-ether-9", 3u},
    {"netarg-ntostr", 7u}, {"netarg-before-init", 4u}, {"netarg-initargs", HLE_NET_INITS},
    {"netarg-ctl-init", 1u}, {"netarg-handlers", 6u}, {"netarg-delete", 9u},
    {"netarg-term-held", 6u}, {"netarg-reinit", 5u}, {"netarg-types", 6u},
    {"netarg-teardown", 4u}, {"netarg-switch-end", 2u},
};
#define HLE_NET_ROWS ((uint32_t)(sizeof(k_net_rows) / sizeof(k_net_rows[0])))
#define HLE_NET_MEASURE_ROWS (HLE_NET_ROWS - 2u)

static const char *const k_net_text[] = {
    "01:23:45:67:89:ab",         /* 0 the usual form */
    "01:23:45:67:89:AB",         /* 1 */
    "01-23-45-67-89-ab",         /* 2 */
    "0123456789ab",              /* 3 no separators */
    "1:2:3:4:5:6",               /* 4 one digit each */
    "01:23:45",                  /* 5 too short */
    "",                          /* 6 */
    "0g:23:45:67:89:ab",         /* 7 not a hex digit */
    "01:23:45:67:89:ab:cd:ef",   /* 8 too long */
    " 01:23:45:67:89:ab",        /* 9 a space first */
};

typedef struct HleNetInit {
    int stack, priority, type;
} HleNetInit;

/* One wrong argument at a time, then two and three, which show the order of the checks. */
static const HleNetInit k_net_init[HLE_NET_INITS] = {
    {0xBFF, HLE_NET_PRIORITY, 0}, {HLE_NET_STACK, 0, 0}, {HLE_NET_STACK, 0x80, 0},
    {HLE_NET_STACK, HLE_NET_PRIORITY, 3}, {HLE_NET_STACK, 0x0F, 0},
    {HLE_NET_STACK, 0x70, 0}, {HLE_NET_STACK, 0x78, 0}, {0xBFF, 0, 0}, {0xBFF, HLE_NET_PRIORITY, 3},
    {HLE_NET_STACK, 0, 3}, {0xBFF, 0, 3},
};

static volatile int s_net_common, s_net_adhoc, s_net_inited, s_net_adhoc_inited, s_net_ctl;
static volatile int s_net_down;          /* everything that was begun is ended and unloaded */
static struct productStruct s_net_product;

/* The PSPSDK declares both as returning nothing; what they leave in $v0 is what this case records. */
typedef int (*HleNetStrton)(const char *name, unsigned char *mac);
typedef int (*HleNetNtostr)(const unsigned char *mac, char *name);

/* Never called: this case asks for no event. They only have to be five different functions. */
static void hle_net_handler_0(int event, int error, void *arg) { (void)event; (void)error; (void)arg; }
static void hle_net_handler_1(int event, int error, void *arg) { (void)event; (void)error; (void)arg; }
static void hle_net_handler_2(int event, int error, void *arg) { (void)event; (void)error; (void)arg; }
static void hle_net_handler_3(int event, int error, void *arg) { (void)event; (void)error; (void)arg; }
static void hle_net_handler_4(int event, int error, void *arg) { (void)event; (void)error; (void)arg; }
static uint32_t s_net_args[6];

static uint32_t hle_net_add(const char *step, sceNetAdhocctlHandler handler, uint32_t n)
{
    hle_step(step);
    return (uint32_t)sceNetAdhocctlAddHandler(handler, &s_net_args[n]);
}

static uint32_t hle_net_ctl_init(const char *step, int stack, int priority, int type)
{
    memset(&s_net_product, 0, sizeof(s_net_product));
    s_net_product.unknown = type;
    memcpy(s_net_product.product, "NKOR00000", sizeof(s_net_product.product));
    hle_step(step);
    const uint32_t rc = (uint32_t)sceNetAdhocctlInit(stack, priority, &s_net_product);
    if (rc == 0u) {
        s_net_ctl = 1;
    }
    return rc;
}

static uint32_t hle_net_ctl_term(const char *step)
{
    hle_step(step);
    const uint32_t rc = (uint32_t)sceNetAdhocctlTerm();
    if (rc == 0u) {
        s_net_ctl = 0;
        hle_step("netarg-ctl-term-wait");     /* it returns before the library's own thread has ended */
        (void)sceKernelDelayThread(100000);
    }
    return rc;
}

static void hle_net_ether(const char *text)
{
    static char name[64];
    static union {
        unsigned char bytes[8];
        uint32_t words[2];
    } mac;
    uint32_t w[3];
    memset(name, 0, sizeof(name));
    memcpy(name, text, strlen(text));
    memset(mac.bytes, 0xA5, sizeof(mac.bytes));
    hle_step(k_net_rows[s_arg_next].case_id);
    w[0] = (uint32_t)((HleNetStrton)hle_arg_address((uintptr_t)sceNetEtherStrton))(name, mac.bytes);
    w[1] = mac.words[0];
    w[2] = mac.words[1];
    hle_arg_row(k_net_rows, w[0], w);
}

static void hle_net_switch(const char *step)
{
    uint32_t w[2];
    hle_step(step);
    w[0] = (uint32_t)sceWlanGetSwitchState();
    w[1] = (uint32_t)sceWlanDevIsPowerOn();
    hle_arg_row(k_net_rows, w[0], w);
}

static int hle_net_measure(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    uint32_t w[12];
    hle_net_switch("netarg-switch-begin");

    hle_arg_fill(w, 2u);
    hle_step("netarg-load-common");
    w[0] = (uint32_t)sceUtilityLoadNetModule(PSP_NET_MODULE_COMMON);
    if ((int)w[0] >= 0) {
        s_net_common = 1;
        hle_step("netarg-load-adhoc");
        w[1] = (uint32_t)sceUtilityLoadNetModule(PSP_NET_MODULE_ADHOC);
        s_net_adhoc = (int)w[1] >= 0;
    }
    hle_arg_row(k_net_rows, w[0], w);
    if (!s_net_adhoc) {
        return 0;
    }
    hle_net_ether(k_net_text[0]);

    hle_arg_fill(w, 2u);
    hle_step("netarg-net-init");
    w[0] = (uint32_t)sceNetInit(128 * 1024, 42, 4 * 1024, 42, 4 * 1024);
    if (w[0] == 0u) {
        s_net_inited = 1;
        hle_step("netarg-adhoc-init");
        w[1] = (uint32_t)sceNetAdhocInit();
        s_net_adhoc_inited = w[1] == 0u;
    }
    hle_arg_row(k_net_rows, w[0], w);
    if (!s_net_adhoc_inited) {
        return 0;
    }

    for (uint32_t i = 0; i < sizeof(k_net_text) / sizeof(k_net_text[0]); i++) {
        hle_net_ether(k_net_text[i]);
    }
    {
        static unsigned char mac[8] = {0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0, 0};
        static union {
            char text[24];
            uint32_t words[6];
        } name;
        memset(name.text, 0xA5, sizeof(name.text));
        hle_step("netarg-ntostr");
        w[0] = (uint32_t)((HleNetNtostr)hle_arg_address((uintptr_t)sceNetEtherNtostr))(mac, name.text);
        memcpy(&w[1], name.words, sizeof(name.words));
        hle_arg_row(k_net_rows, w[0], w);
    }

    int state = (int)HLE_SENTINEL;
    w[0] = hle_net_add("netarg-add-before-init", hle_net_handler_0, 0u);
    hle_step("netarg-delete-before-init");
    w[1] = (uint32_t)sceNetAdhocctlDelHandler(0);
    hle_step("netarg-state-before-init");
    w[2] = (uint32_t)sceNetAdhocctlGetState(&state);
    hle_step("netarg-term-before-init");
    w[3] = (uint32_t)sceNetAdhocctlTerm();
    hle_arg_row(k_net_rows, w[0], w);

    for (uint32_t i = 0; i < HLE_NET_INITS; i++) {
        static char step[32];
        snprintf(step, sizeof(step), "netarg-initargs-%u", (unsigned)i);
        w[i] = hle_net_ctl_init(step, k_net_init[i].stack, k_net_init[i].priority, k_net_init[i].type);
        if (s_net_ctl) {
            if (hle_net_ctl_term("netarg-initargs-term") != 0u) {
                hle_arg_fill(&w[i + 1u], HLE_NET_INITS - 1u - i);
                hle_arg_row(k_net_rows, w[0], w);
                return 0;
            }
        }
    }
    hle_arg_row(k_net_rows, w[0], w);

    w[0] = hle_net_ctl_init("netarg-ctl-init", HLE_NET_STACK, HLE_NET_PRIORITY, 0);
    hle_arg_row(k_net_rows, w[0], w);
    if (!s_net_ctl) {
        return 0;
    }

    w[0] = hle_net_add("netarg-handler-0", hle_net_handler_0, 0u);
    w[1] = hle_net_add("netarg-handler-1", hle_net_handler_1, 1u);
    w[2] = hle_net_add("netarg-handler-2", hle_net_handler_2, 2u);
    w[3] = hle_net_add("netarg-handler-3", hle_net_handler_3, 3u);
    w[4] = hle_net_add("netarg-handler-4", hle_net_handler_4, 4u);
    w[5] = hle_net_add("netarg-handler-null", NULL, 5u);
    hle_arg_row(k_net_rows, w[0], w);

    hle_step("netarg-delete-unknown");
    w[0] = (uint32_t)sceNetAdhocctlDelHandler(100);
    w[1] = (uint32_t)sceNetAdhocctlDelHandler(-1);
    w[2] = (uint32_t)sceNetAdhocctlDelHandler(4);
    hle_step("netarg-delete-1");
    w[3] = (uint32_t)sceNetAdhocctlDelHandler(1);
    hle_step("netarg-delete-1-again");
    w[4] = (uint32_t)sceNetAdhocctlDelHandler(1);
    w[5] = hle_net_add("netarg-add-after-delete", hle_net_handler_4, 4u);
    hle_step("netarg-delete-0-2");
    w[6] = (uint32_t)sceNetAdhocctlDelHandler(0);
    w[7] = (uint32_t)sceNetAdhocctlDelHandler(2);
    w[8] = hle_net_add("netarg-add-after-two", hle_net_handler_0, 0u);
    hle_arg_row(k_net_rows, w[3], w);

    state = (int)HLE_SENTINEL;
    w[0] = hle_net_ctl_term("netarg-term-held");
    if (w[0] != 0u) {
        hle_arg_fill(&w[1], 5u);
        hle_arg_row(k_net_rows, w[0], w);
        return 0;
    }
    hle_step("netarg-term-again");
    w[1] = (uint32_t)sceNetAdhocctlTerm();
    w[2] = hle_net_add("netarg-add-after-term", hle_net_handler_0, 0u);
    hle_step("netarg-delete-after-term");
    w[3] = (uint32_t)sceNetAdhocctlDelHandler(0);
    hle_step("netarg-state-after-term");
    w[4] = (uint32_t)sceNetAdhocctlGetState(&state);
    w[5] = (uint32_t)state;
    hle_arg_row(k_net_rows, w[0], w);

    hle_arg_fill(w, 5u);
    w[0] = hle_net_ctl_init("netarg-reinit", HLE_NET_STACK, HLE_NET_PRIORITY, 0);
    if (s_net_ctl) {
        hle_step("netarg-reinit-delete-0");
        w[1] = (uint32_t)sceNetAdhocctlDelHandler(0);
        w[2] = hle_net_add("netarg-reinit-add", hle_net_handler_0, 0u);
        if ((int)w[2] >= 0) {
            hle_step("netarg-reinit-delete");
            w[3] = (uint32_t)sceNetAdhocctlDelHandler((int)w[2]);
        }
        w[4] = hle_net_ctl_term("netarg-reinit-term");
    }
    hle_arg_row(k_net_rows, w[0], w);
    if (s_net_ctl) {
        return 0;
    }

    static const int types[3] = {1, 2, -1};
    static const char *const type_steps[3] = {"netarg-type-1", "netarg-type-2", "netarg-type-m1"};
    hle_arg_fill(w, 6u);
    for (uint32_t i = 0; i < 3u && !s_net_ctl; i++) {
        w[i * 2u] = hle_net_ctl_init(type_steps[i], HLE_NET_STACK, HLE_NET_PRIORITY, types[i]);
        if (s_net_ctl) {
            w[i * 2u + 1u] = hle_net_ctl_term("netarg-type-term");
        }
    }
    hle_arg_row(k_net_rows, w[0], w);
    return 0;
}

static int hle_net_teardown(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    uint32_t w[4];
    hle_arg_fill(w, 4u);
    if (s_net_ctl) {
        (void)hle_net_ctl_term("netarg-teardown-ctl");
    }
    int down = !s_net_ctl;
    if (down && s_net_adhoc_inited) {
        hle_step("netarg-adhoc-term");
        w[0] = (uint32_t)sceNetAdhocTerm();
        down = (int)w[0] >= 0;
    }
    if (down && s_net_inited) {
        hle_step("netarg-net-term");
        w[1] = (uint32_t)sceNetTerm();
        down = (int)w[1] >= 0;
    }
    if (down && s_net_adhoc) {
        hle_step("netarg-unload-adhoc");
        w[2] = (uint32_t)sceUtilityUnloadNetModule(PSP_NET_MODULE_ADHOC);
        down = (int)w[2] >= 0;
    }
    if (down && s_net_common) {
        hle_step("netarg-unload-common");
        w[3] = (uint32_t)sceUtilityUnloadNetModule(PSP_NET_MODULE_COMMON);
        down = (int)w[3] >= 0;
    }
    s_net_down = down;
    hle_arg_row(k_net_rows, w[0], w);
    hle_net_switch("netarg-switch-end");
    return 0;
}

static int hle_run(void)
{
    const int measured = hle_arg_worker("nk_net_measure", hle_net_measure, HLE_NET_MEASURE_WAIT_US);
    hle_arg_skip_to(k_net_rows, HLE_NET_MEASURE_ROWS);
    /* No library is ended under a call that has not come back. */
    const int torn_down = measured < 0 || s_arg_cut ? -1
        : hle_arg_worker("nk_net_teardown", hle_net_teardown, HLE_NET_TEARDOWN_WAIT_US);
    hle_arg_skip_to(k_net_rows, HLE_NET_ROWS);
    if (torn_down != 1 || !s_net_down) {
        hle_arg_unsafe("netarg-unsafe-library-still-runs");
    }
    return measured == 1 && torn_down == 1;
}

#endif /* HLE_CASE_NET_ARGS */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_USER_MISC

/* Small user calls of #6094. No row holds anything of the console or its owner: the console ID is
   never recorded, only how many bytes the call writes; the date only as the answers to yes/no
   questions.

   Rows:
   - misc-psid (4): sceOpenPSIDGetOpenPSID twice, into buffers of 32 bytes filled with 0x5A and with
     0xA5: both returns; the number of bytes at the front that no longer hold their fill in at least
     one of the two; 1 when both calls gave the same bytes there. The buffers are cleared at once.
   - misc-printf (3): the return of sceKernelPrintf for "nk\n", for "%d %s\n" with 7 and "x", and "".
   - misc-time (9): sceKernelLibcTime(&t) equals t; sceKernelLibcGettimeofday's return, 1 when its
     seconds are within one of t, 1 when its microseconds are under a million, 1 when the timezone
     record was written; sceKernelLibcClock and sceKernelGetSystemTimeLow across a 20 ms delay (the
     two differences), and clock - system time before and after it.
   - misc-rename (9): in ms0:/NKRENAME1, a folder this case makes (SKIP when it is there already) and
     removes: the folder's and the two files' creation; a rename to a free name; to a taken name; of a
     missing file; to a path that names another folder; and whether the file then is in its own folder.
   - misc-rename-cleanup (4): the removal of both files and the folder, and a stat of the folder after. */

#include <pspopenpsid.h>
#include <psputils.h>
#include <sys/time.h>
#include <time.h>

#define HLE_MISC_WAIT_US 40000000u
#define HLE_MISC_DIR "ms0:/NKRENAME1"
#define HLE_MISC_A HLE_MISC_DIR "/A.BIN"
#define HLE_MISC_B HLE_MISC_DIR "/B.BIN"
#define HLE_MISC_C HLE_MISC_DIR "/C.BIN"
#define HLE_MISC_D HLE_MISC_DIR "/D.BIN"

static const HleArgRow k_misc_rows[] = {
    {"misc-psid", 4u}, {"misc-printf", 3u}, {"misc-time", 9u}, {"misc-rename", 9u},
    {"misc-rename-cleanup", 4u},
};
#define HLE_MISC_ROWS ((uint32_t)(sizeof(k_misc_rows) / sizeof(k_misc_rows[0])))

typedef int (*HleMiscPrintf)(const char *format, ...);

static void hle_misc_psid(void)
{
    static union {
        uint8_t bytes[32];
        PspOpenPSID id;
        uint32_t align[8];
    } a, b;
    uint32_t w[4];
    memset(a.bytes, 0x5A, sizeof(a.bytes));
    memset(b.bytes, 0xA5, sizeof(b.bytes));
    hle_step("misc-psid");
    w[0] = (uint32_t)sceOpenPSIDGetOpenPSID(&a.id);
    w[1] = (uint32_t)sceOpenPSIDGetOpenPSID(&b.id);
    w[2] = 0u;
    for (uint32_t i = 0; i < sizeof(a.bytes); i++) {
        if (a.bytes[i] != 0x5Au || b.bytes[i] != 0xA5u) {
            w[2] = i + 1u;
        }
    }
    w[3] = memcmp(a.bytes, b.bytes, w[2]) == 0 ? 1u : 0u;
    memset(a.bytes, 0, sizeof(a.bytes));
    memset(b.bytes, 0, sizeof(b.bytes));
    hle_arg_row(k_misc_rows, w[0], w);
}

static void hle_misc_time(void)
{
    uint32_t w[9];
    time_t now = 0;
    SceKernelTimeval tv = {0, 0};
    union {
        struct timezone zone;
        uint32_t words[2];
    } tz;
    tz.words[0] = tz.words[1] = HLE_SENTINEL;
    hle_step("misc-time");
    /* A PSP's seconds have 32 bits, the PSPSDK's time_t 64: only the low words are the call's. */
    w[0] = (uint32_t)sceKernelLibcTime(&now) == (uint32_t)now ? 1u : 0u;
    w[1] = (uint32_t)sceKernelLibcGettimeofday(&tv, &tz.zone);
    w[2] = (uint32_t)tv.tv_sec - (uint32_t)now <= 1u ? 1u : 0u;
    w[3] = (uint32_t)tv.tv_usec < 1000000u ? 1u : 0u;
    w[4] = (tz.words[0] != HLE_SENTINEL || tz.words[1] != HLE_SENTINEL) ? 1u : 0u;
    hle_step("misc-clock");
    const uint32_t clock0 = (uint32_t)sceKernelLibcClock(), sys0 = sceKernelGetSystemTimeLow();
    (void)sceKernelDelayThread(HLE_DELAY_US);
    const uint32_t clock1 = (uint32_t)sceKernelLibcClock(), sys1 = sceKernelGetSystemTimeLow();
    w[5] = clock1 - clock0;
    w[6] = sys1 - sys0;
    w[7] = clock0 - sys0;
    w[8] = clock1 - sys1;
    hle_arg_row(k_misc_rows, w[0], w);
}

static uint32_t hle_misc_make(const char *path)
{
    const SceUID fd = sceIoOpen(path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_EXCL, 0777);
    if (fd < 0) {
        return (uint32_t)fd;
    }
    return (uint32_t)sceIoClose(fd);
}

static uint32_t hle_misc_stat(const char *step, const char *path)
{
    SceIoStat st;
    memset(&st, 0, sizeof(st));
    hle_step(step);
    return (uint32_t)sceIoGetstat(path, &st);
}

static void hle_misc_rename(void)
{
    uint32_t w[9];
    hle_step("misc-rename-mkdir");
    w[0] = (uint32_t)sceIoMkdir(HLE_MISC_DIR, 0777);
    if ((int)w[0] < 0) {   /* it is there, or the stick is not writable: nothing of ours, so nothing done */
        hle_arg_skip_to(k_misc_rows, s_arg_next + 2u);
        return;
    }
    hle_step("misc-rename-files");
    w[1] = hle_misc_make(HLE_MISC_A);
    w[2] = hle_misc_make(HLE_MISC_B);
    hle_step("misc-rename-free");
    w[3] = (uint32_t)sceIoRename(HLE_MISC_A, HLE_MISC_C);
    hle_step("misc-rename-taken");
    w[4] = (uint32_t)sceIoRename(HLE_MISC_C, HLE_MISC_B);
    hle_step("misc-rename-missing");
    w[5] = (uint32_t)sceIoRename(HLE_MISC_DIR "/NONE.BIN", HLE_MISC_DIR "/E.BIN");
    hle_step("misc-rename-elsewhere");
    w[6] = (uint32_t)sceIoRename(HLE_MISC_C, "ms0:/NKRENAME2/D.BIN");
    w[7] = hle_misc_stat("misc-rename-stat-new", HLE_MISC_D);
    w[8] = hle_misc_stat("misc-rename-stat-old", HLE_MISC_C);
    hle_arg_row(k_misc_rows, w[3], w);
    hle_step("misc-rename-cleanup");
    if ((int)w[3] < 0) {
        w[0] = (uint32_t)sceIoRemove(HLE_MISC_A);
    } else if ((int)w[7] >= 0) {
        w[0] = (uint32_t)sceIoRemove(HLE_MISC_D);
    } else {
        w[0] = (uint32_t)sceIoRemove(HLE_MISC_C);
    }
    w[1] = (uint32_t)sceIoRemove(HLE_MISC_B);
    hle_step("misc-rename-rmdir");
    w[2] = (uint32_t)sceIoRmdir(HLE_MISC_DIR);
    w[3] = hle_misc_stat("misc-rename-stat-folder", HLE_MISC_DIR);
    hle_arg_row(k_misc_rows, w[2], w);
}

static int hle_misc_measure(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    uint32_t w[3];
    const HleMiscPrintf print = (HleMiscPrintf)hle_arg_address((uintptr_t)sceKernelPrintf);
    hle_misc_psid();
    hle_step("misc-printf");
    w[0] = (uint32_t)print("nk\n");
    w[1] = (uint32_t)print("%d %s\n", 7, "x");
    w[2] = (uint32_t)print("");
    hle_arg_row(k_misc_rows, w[0], w);
    hle_misc_time();
    hle_misc_rename();
    return 0;
}

static int hle_run(void)
{
    const int measured = hle_arg_worker("nk_misc_measure", hle_misc_measure, HLE_MISC_WAIT_US);
    hle_arg_skip_to(k_misc_rows, HLE_MISC_ROWS);
    if (measured < 0) {
        hle_arg_unsafe("misc-unsafe-worker-still-runs");
    }
    return measured == 1;
}

#endif /* HLE_CASE_USER_MISC */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_IMPOSE_LANGUAGE

/* #6094: sceImposeSetLanguageMode, the language and the confirm button a game sets for the HOME menu
   while it runs. This is the only call of these cases that sets something, so it is a case of its own.
   The first values are put back after every cell, before anything is written to the host, and the case
   goes on only when Get gives them again. The owner's language is not recorded: rows say 1 or 0.

   Rows:
   - impose-same (4): Get; Set with the values read; Get again; 1 when nothing changed. SKIP, and the rest
     with it, when the values read could not be put back (a language over 11 or a button over 1).
   - impose-other (6): Set with another language and the same button; Get; 1 when the language read back
     is the one set; 1 when the button is the same; Set with the first values; 1 when Get gives them.
   - impose-range (12), last: the same with language 12, language -1, button 2 and button -1: each Set's
     return, 1 when Get gives back what was set, and 1 when the first values are back. */

#include <pspimpose.h>

#define HLE_IMPOSE_WAIT_US 20000000u

static const HleArgRow k_impose_rows[] = {
    {"impose-same", 4u}, {"impose-other", 6u}, {"impose-range", 12u},
};
#define HLE_IMPOSE_ROWS ((uint32_t)(sizeof(k_impose_rows) / sizeof(k_impose_rows[0])))

static int s_impose_lang, s_impose_button;

static uint32_t hle_impose_get_is(int lang, int button)
{
    int l = (int)HLE_SENTINEL, b = (int)HLE_SENTINEL;
    const int rc = sceImposeGetLanguageMode(&l, &b);
    return rc >= 0 && l == lang && b == button ? 1u : 0u;
}

/* The first values again; 1 when Get gives them. */
static uint32_t hle_impose_put_back(void)
{
    (void)sceImposeSetLanguageMode(s_impose_lang, s_impose_button);
    return hle_impose_get_is(s_impose_lang, s_impose_button);
}

static int hle_impose_measure(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    uint32_t w[12];
    s_impose_lang = s_impose_button = (int)HLE_SENTINEL;
    hle_step("impose-get");
    w[0] = (uint32_t)sceImposeGetLanguageMode(&s_impose_lang, &s_impose_button);
    if ((int)w[0] < 0 || s_impose_lang < 0 || s_impose_lang > 11 || s_impose_button < 0 || s_impose_button > 1) {
        return 0;   /* values that could not be put back are not changed; the rows are SKIP */
    }
    hle_step("impose-same");
    w[1] = (uint32_t)sceImposeSetLanguageMode(s_impose_lang, s_impose_button);
    int l = (int)HLE_SENTINEL, b = (int)HLE_SENTINEL;
    w[2] = (uint32_t)sceImposeGetLanguageMode(&l, &b);
    w[3] = l == s_impose_lang && b == s_impose_button ? 1u : 0u;
    hle_arg_row(k_impose_rows, w[1], w);
    if (!w[3]) {
        return 0;
    }

    const int other = s_impose_lang == 1 ? 0 : 1;
    l = b = (int)HLE_SENTINEL;
    hle_step("impose-other");
    w[0] = (uint32_t)sceImposeSetLanguageMode(other, s_impose_button);
    w[1] = (uint32_t)sceImposeGetLanguageMode(&l, &b);
    w[4] = (uint32_t)sceImposeSetLanguageMode(s_impose_lang, s_impose_button);
    w[2] = l == other ? 1u : 0u;
    w[3] = b == s_impose_button ? 1u : 0u;
    w[5] = hle_impose_get_is(s_impose_lang, s_impose_button);
    hle_arg_row(k_impose_rows, w[0], w);
    if (!w[5]) {
        return 0;
    }

    const int cells[4][2] = {
        {12, s_impose_button}, {-1, s_impose_button}, {s_impose_lang, 2}, {s_impose_lang, -1},
    };
    hle_arg_fill(w, 12u);
    for (uint32_t i = 0; i < 4u; i++) {
        hle_step("impose-range");
        w[i * 3u] = (uint32_t)sceImposeSetLanguageMode(cells[i][0], cells[i][1]);
        w[i * 3u + 1u] = hle_impose_get_is(cells[i][0], cells[i][1]);
        w[i * 3u + 2u] = hle_impose_put_back();
        if (!w[i * 3u + 2u]) {
            break;
        }
    }
    hle_arg_row(k_impose_rows, w[0], w);
    return 0;
}

static int hle_run(void)
{
    const int measured = hle_arg_worker("nk_impose", hle_impose_measure, HLE_IMPOSE_WAIT_US);
    hle_arg_skip_to(k_impose_rows, HLE_IMPOSE_ROWS);
    if (measured < 0) {
        hle_arg_unsafe("impose-unsafe-worker-still-runs");
    }
    return measured == 1;
}

#endif /* HLE_CASE_IMPOSE_LANGUAGE */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_UTILITY_ARGS

/* What the six dialogs of #6094 answer to an InitStart they must refuse, and to their other calls
   before and after it, in game context. Only refused sizes are passed: 0, 0x10, and four above 0x800,
   where PSPAutotests' list of accepted sizes ends (all of them are below). No dialog may open: netconf,
   game sharing and gamedata install have stayed open until a power cycle (docs/HARDWARE_ORACLE.md,
   PSP-HLE-UTILITY-DIALOG-001 and -002). So an InitStart that returns 0 ends the measuring at once: the
   dialog gets at most HLE_UA_CLOSE_VBLANKS vblanks to finish (Update in each, ShutdownStart once it has
   finished) and the rows left are SKIP. If it stays open, the program stays parked.

   Rows, for savedata, msg, osk, netconf, gamedata and sharing, in this order (the three that never got
   stuck come first):
   - utilarg-none-<dialog> (7): GetStatus, Update(1), GetStatus, ShutdownStart, GetStatus,
     ShutdownStart, GetStatus with no dialog started (the order of hle-utility-none, which ran in the
     XMB context, and the keyboard with them).
   - utilarg-size-<dialog> (9): InitStart with the sizes 0, 0x10, 0x804, 0x1000, 0x8000 and 0x10000 in
     base.size, everything else 0; then GetStatus, ShutdownStart, GetStatus.
   - utilarg-opened (2), last: the number of InitStart calls that returned 0, and the status its dialog
     had at the end. */

#define HLE_UA_WAIT_US 40000000u
#define HLE_UA_CLOSE_VBLANKS 300u
#define HLE_UA_BLOCK_BYTES 0x10000u

typedef struct HleUaDialog {
    const char *none_step, *size_step;
    int (*init)(void *params);
    int (*get_status)(void);
    int (*update)(int);
    int (*shutdown)(void);
} HleUaDialog;

int nkUtilSavedataInitStart(void *);
int nkUtilSavedataGetStatus(void);
int nkUtilSavedataUpdate(int);
int nkUtilSavedataShutdownStart(void);
int nkUtilMsgDialogInitStart(void *);
int nkUtilMsgDialogGetStatus(void);
int nkUtilMsgDialogUpdate(int);
int nkUtilMsgDialogShutdownStart(void);
int nkUtilOskInitStart(void *);
int nkUtilOskGetStatus(void);
int nkUtilOskUpdate(int);
int nkUtilOskShutdownStart(void);
int nkUtilNetconfInitStart(void *);
int nkUtilNetconfGetStatus(void);
int nkUtilNetconfUpdate(int);
int nkUtilNetconfShutdownStart(void);
int nkUtilGamedataInstallInitStart(void *);
int nkUtilGamedataInstallGetStatus(void);
int nkUtilGamedataInstallUpdate(int);
int nkUtilGamedataInstallShutdownStart(void);
int nkUtilGameSharingInitStart(void *);
int nkUtilGameSharingGetStatus(void);
int nkUtilGameSharingUpdate(int);
int nkUtilGameSharingShutdownStart(void);

static const HleUaDialog k_ua_dialogs[] = {
    {"utilarg-none-savedata", "utilarg-size-savedata", nkUtilSavedataInitStart,
     nkUtilSavedataGetStatus, nkUtilSavedataUpdate, nkUtilSavedataShutdownStart},
    {"utilarg-none-msg", "utilarg-size-msg", nkUtilMsgDialogInitStart,
     nkUtilMsgDialogGetStatus, nkUtilMsgDialogUpdate, nkUtilMsgDialogShutdownStart},
    {"utilarg-none-osk", "utilarg-size-osk", nkUtilOskInitStart,
     nkUtilOskGetStatus, nkUtilOskUpdate, nkUtilOskShutdownStart},
    {"utilarg-none-netconf", "utilarg-size-netconf", nkUtilNetconfInitStart,
     nkUtilNetconfGetStatus, nkUtilNetconfUpdate, nkUtilNetconfShutdownStart},
    {"utilarg-none-gamedata", "utilarg-size-gamedata", nkUtilGamedataInstallInitStart,
     nkUtilGamedataInstallGetStatus, nkUtilGamedataInstallUpdate, nkUtilGamedataInstallShutdownStart},
    {"utilarg-none-sharing", "utilarg-size-sharing", nkUtilGameSharingInitStart,
     nkUtilGameSharingGetStatus, nkUtilGameSharingUpdate, nkUtilGameSharingShutdownStart},
};
#define HLE_UA_DIALOGS ((uint32_t)(sizeof(k_ua_dialogs) / sizeof(k_ua_dialogs[0])))

static const HleArgRow k_ua_rows[] = {
    {"utilarg-none-savedata", 7u}, {"utilarg-none-msg", 7u}, {"utilarg-none-osk", 7u},
    {"utilarg-none-netconf", 7u}, {"utilarg-none-gamedata", 7u}, {"utilarg-none-sharing", 7u},
    {"utilarg-size-savedata", 9u}, {"utilarg-size-msg", 9u}, {"utilarg-size-osk", 9u},
    {"utilarg-size-netconf", 9u}, {"utilarg-size-gamedata", 9u}, {"utilarg-size-sharing", 9u},
    {"utilarg-opened", 2u},
};
#define HLE_UA_ROWS ((uint32_t)(sizeof(k_ua_rows) / sizeof(k_ua_rows[0])))

static const uint32_t k_ua_sizes[6] = {0u, 0x10u, 0x804u, 0x1000u, 0x8000u, HLE_UA_BLOCK_BYTES};
static uint32_t s_ua_block[HLE_UA_BLOCK_BYTES / 4u] __attribute__((aligned(64)));
static volatile uint32_t s_ua_opened;
static volatile uint32_t s_ua_last_status = HLE_SENTINEL;

/* A dialog that should not be there: one Update a vblank, and ShutdownStart only once it is finished.
   While a dialog runs, that call never returned on a PSP-3000 (boot 276), and the console switched itself
   off. A dialog that stays open is left open: hle_run says so. Its status is recorded. */
static void hle_ua_close(const HleUaDialog *d)
{
    s_ua_opened++;
    s_arg_stop = 1;
    hle_step("utilarg-unexpected-dialog");
    for (uint32_t i = 0; i < HLE_UA_CLOSE_VBLANKS; i++) {
        const int status = d->get_status();
        s_ua_last_status = (uint32_t)status;
        if (status <= 0) {
            return;
        }
        if (status == 2) {
            (void)d->update(1);
        } else if (status == 3) {
            (void)d->shutdown();
        }
        (void)sceDisplayWaitVblankStart();
    }
}

static int hle_ua_measure(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    uint32_t w[9];
    for (uint32_t i = 0; i < HLE_UA_DIALOGS; i++) {
        const HleUaDialog *d = &k_ua_dialogs[i];
        hle_step(d->none_step);
        w[0] = (uint32_t)d->get_status();
        w[1] = (uint32_t)d->update(1);
        w[2] = (uint32_t)d->get_status();
        w[3] = (uint32_t)d->shutdown();
        w[4] = (uint32_t)d->get_status();
        w[5] = (uint32_t)d->shutdown();
        w[6] = (uint32_t)d->get_status();
        hle_arg_row(k_ua_rows, w[0], w);
    }
    for (uint32_t i = 0; i < HLE_UA_DIALOGS && !s_arg_stop; i++) {
        const HleUaDialog *d = &k_ua_dialogs[i];
        hle_arg_fill(w, 9u);
        for (uint32_t k = 0; k < 6u; k++) {
            memset(s_ua_block, 0, sizeof(s_ua_block));
            s_ua_block[0] = k_ua_sizes[k];
            sceKernelDcacheWritebackAll();
            hle_step(d->size_step);
            w[k] = (uint32_t)d->init(s_ua_block);
            if (w[k] == 0u) {
                hle_ua_close(d);
                break;
            }
        }
        if (!s_arg_stop) {
            w[6] = (uint32_t)d->get_status();
            if ((int)w[6] > 0) {
                hle_ua_close(d);   /* refused, and there all the same */
            } else {
                w[7] = (uint32_t)d->shutdown();
                w[8] = (uint32_t)d->get_status();
            }
        }
        hle_arg_row(k_ua_rows, w[0], w);
    }
    return 0;
}

static int hle_run(void)
{
    const int measured = hle_arg_worker("nk_ua_measure", hle_ua_measure, HLE_UA_WAIT_US);
    hle_arg_skip_to(k_ua_rows, HLE_UA_ROWS - 1u);
    uint32_t w[2] = {s_ua_opened, s_ua_last_status};
    hle_arg_row(k_ua_rows, w[0], w);
    if (measured < 0 || s_arg_cut || (s_ua_opened && s_ua_last_status != 0u)) {
        /* A dialog, one that a call that never returned had begun included, may still read s_ua_block. */
        hle_arg_unsafe("utilarg-unsafe-dialog-still-open");
    }
    return measured == 1 && !s_ua_opened;
}

#endif /* HLE_CASE_UTILITY_ARGS */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_UTILITY_BUSY

/* #6094: what the other five dialogs answer while a savedata dialog is active, and after it. The
   runtime refuses them all as PSPAutotests recorded for the message and game sharing dialogs; for the
   keyboard, netconf and gamedata install that is an assumption. The active dialog is the one that
   hle-savedata-getsize (104) measured: mode GETSIZE for a save that does not exist, which shows
   nothing, waits for nobody and writes nothing (statuses 1, 2, 3, 0).

   The other dialogs get only an InitStart with the size 0x10, which none accepts, so none can open
   whichever is checked first: the size or the active dialog. An InitStart that returns 0 all the same
   ends the measuring, as in hle-utility-args.

   Rows, for the states init, running, finished and after, each the first time it is seen:
   - utilbusy-<state>-<dialog> (6), for msg, osk, netconf, gamedata and sharing: savedata's GetStatus;
     the dialog's InitStart, GetStatus, Update(1) and ShutdownStart (the last two only in finished and
     after and with no dialog of that kind there, HLE_SENTINEL else); savedata's GetStatus again.
   - utilbusy-<state>-savedata (3): savedata's GetStatus, a second InitStart with the size 0x10, and
     GetStatus.
   A state that was not seen, or was over before its rows, is SKIP.
   - utilbusy-dialog (8), last: a stat of the save's folder before; InitStart; the statuses seen, one
     digit each; the polls; ShutdownStart; the common result word; the last status; a stat after. */

#define HLE_UB_WAIT_US 60000000u
#define HLE_UB_POLL_VBLANKS 1200u
#define HLE_UB_BLOCK_BYTES 0x600u
#define HLE_UB_SAVE_DIR "ms0:/PSP/SAVEDATA/NKPROBE01GETSIZE"
#define HLE_UB_ABSENT 0x80010002u

typedef struct HleUbDialog {
    int (*init)(void *params);
    int (*get_status)(void);
    int (*update)(int);
    int (*shutdown)(void);
} HleUbDialog;

int nkUtilSavedataInitStart(void *);
int nkUtilSavedataGetStatus(void);
int nkUtilSavedataUpdate(int);
int nkUtilSavedataShutdownStart(void);
int nkUtilMsgDialogInitStart(void *);
int nkUtilMsgDialogGetStatus(void);
int nkUtilMsgDialogUpdate(int);
int nkUtilMsgDialogShutdownStart(void);
int nkUtilOskInitStart(void *);
int nkUtilOskGetStatus(void);
int nkUtilOskUpdate(int);
int nkUtilOskShutdownStart(void);
int nkUtilNetconfInitStart(void *);
int nkUtilNetconfGetStatus(void);
int nkUtilNetconfUpdate(int);
int nkUtilNetconfShutdownStart(void);
int nkUtilGamedataInstallInitStart(void *);
int nkUtilGamedataInstallGetStatus(void);
int nkUtilGamedataInstallUpdate(int);
int nkUtilGamedataInstallShutdownStart(void);
int nkUtilGameSharingInitStart(void *);
int nkUtilGameSharingGetStatus(void);
int nkUtilGameSharingUpdate(int);
int nkUtilGameSharingShutdownStart(void);

#define HLE_UB_OTHERS 5u
static const HleUbDialog k_ub_others[HLE_UB_OTHERS] = {
    {nkUtilMsgDialogInitStart, nkUtilMsgDialogGetStatus, nkUtilMsgDialogUpdate,
     nkUtilMsgDialogShutdownStart},
    {nkUtilOskInitStart, nkUtilOskGetStatus, nkUtilOskUpdate, nkUtilOskShutdownStart},
    {nkUtilNetconfInitStart, nkUtilNetconfGetStatus, nkUtilNetconfUpdate, nkUtilNetconfShutdownStart},
    {nkUtilGamedataInstallInitStart, nkUtilGamedataInstallGetStatus, nkUtilGamedataInstallUpdate,
     nkUtilGamedataInstallShutdownStart},
    {nkUtilGameSharingInitStart, nkUtilGameSharingGetStatus, nkUtilGameSharingUpdate,
     nkUtilGameSharingShutdownStart},
};

/* Per state: the five others, then savedata itself. */
static const HleArgRow k_ub_rows[] = {
    {"utilbusy-init-msg", 6u}, {"utilbusy-init-osk", 6u}, {"utilbusy-init-netconf", 6u},
    {"utilbusy-init-gamedata", 6u}, {"utilbusy-init-sharing", 6u}, {"utilbusy-init-savedata", 3u},
    {"utilbusy-running-msg", 6u}, {"utilbusy-running-osk", 6u}, {"utilbusy-running-netconf", 6u},
    {"utilbusy-running-gamedata", 6u}, {"utilbusy-running-sharing", 6u}, {"utilbusy-running-savedata", 3u},
    {"utilbusy-finished-msg", 6u}, {"utilbusy-finished-osk", 6u}, {"utilbusy-finished-netconf", 6u},
    {"utilbusy-finished-gamedata", 6u}, {"utilbusy-finished-sharing", 6u},
    {"utilbusy-finished-savedata", 3u},
    {"utilbusy-after-msg", 6u}, {"utilbusy-after-osk", 6u}, {"utilbusy-after-netconf", 6u},
    {"utilbusy-after-gamedata", 6u}, {"utilbusy-after-sharing", 6u}, {"utilbusy-after-savedata", 3u},
    {"utilbusy-dialog", 8u},
};
#define HLE_UB_ROWS ((uint32_t)(sizeof(k_ub_rows) / sizeof(k_ub_rows[0])))
#define HLE_UB_STATE_ROWS (HLE_UB_OTHERS + 1u)

static uint32_t s_ub_block[HLE_UB_BLOCK_BYTES / 4u] __attribute__((aligned(64)));
static uint32_t s_ub_size_info[16] __attribute__((aligned(64)));
static uint32_t s_ub_refused[16] __attribute__((aligned(64)));
static volatile int s_ub_active;     /* savedata's dialog was started and has not reached NONE */
static volatile int s_ub_opened;     /* an InitStart that had to be refused returned 0 */
static uint32_t s_ub_dialog[8];

/* The rows of state `n` (0 init, 1 running, 2 finished, 3 after). */
static void hle_ub_state(uint32_t n)
{
    const uint32_t first = n * HLE_UB_STATE_ROWS;
    hle_arg_skip_to(k_ub_rows, first);
    for (uint32_t i = 0; i < HLE_UB_OTHERS && !s_ub_opened; i++) {
        const HleUbDialog *d = &k_ub_others[i];
        uint32_t w[6];
        hle_arg_fill(w, 6u);
        hle_step(k_ub_rows[first + i].case_id);
        w[0] = (uint32_t)nkUtilSavedataGetStatus();
        w[1] = (uint32_t)d->init(s_ub_refused);
        if (w[1] == 0u) {
            s_ub_opened = 1;
        } else {
            w[2] = (uint32_t)d->get_status();
            if (n >= 2u && (int)w[2] <= 0) {   /* never to a dialog that runs */
                w[3] = (uint32_t)d->update(1);
                w[4] = (uint32_t)d->shutdown();
            }
        }
        w[5] = (uint32_t)nkUtilSavedataGetStatus();
        hle_arg_row(k_ub_rows, w[1], w);
    }
    if (!s_ub_opened) {
        uint32_t w[3];
        hle_step(k_ub_rows[first + HLE_UB_OTHERS].case_id);
        w[0] = (uint32_t)nkUtilSavedataGetStatus();
        w[1] = (uint32_t)nkUtilSavedataInitStart(s_ub_refused);
        w[2] = (uint32_t)nkUtilSavedataGetStatus();
        s_ub_opened = w[1] == 0u;
        hle_arg_row(k_ub_rows, w[1], w);
    }
}

static uint32_t hle_ub_absent(const char *step)
{
    SceIoStat st;
    memset(&st, 0, sizeof(st));
    hle_step(step);
    return (uint32_t)sceIoGetstat(HLE_UB_SAVE_DIR, &st);
}

/* The block of getsize-missing-empty in hle-savedata-getsize: mode GETSIZE, no file listed. */
static void hle_ub_block(void)
{
    uint8_t *bytes = (uint8_t *)s_ub_block;
    memset(s_ub_block, 0, sizeof(s_ub_block));
    memset(s_ub_size_info, 0, sizeof(s_ub_size_info));
    memset(s_ub_refused, 0, sizeof(s_ub_refused));
    s_ub_refused[0] = 0x10u;
    s_ub_block[0x00u / 4u] = HLE_UB_BLOCK_BYTES;
    s_ub_block[0x04u / 4u] = 1u;               /* language: English */
    s_ub_block[0x08u / 4u] = 1u;               /* cross accepts */
    s_ub_block[0x0cu / 4u] = 17u;              /* the four thread priorities */
    s_ub_block[0x10u / 4u] = 19u;
    s_ub_block[0x14u / 4u] = 18u;
    s_ub_block[0x18u / 4u] = 16u;
    s_ub_block[0x1cu / 4u] = HLE_SENTINEL;     /* common result */
    s_ub_block[0x30u / 4u] = 22u;              /* GETSIZE */
    memcpy(bytes + 0x3cu, "NKPROBE01", sizeof("NKPROBE01"));
    memcpy(bytes + 0x4cu, "GETSIZE", sizeof("GETSIZE"));
    s_ub_block[0x5fcu / 4u] = (uint32_t)(uintptr_t)s_ub_size_info;
    sceKernelDcacheWritebackAll();
}

static int hle_ub_measure(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    uint32_t *const w = s_ub_dialog;
    w[0] = hle_ub_absent("utilbusy-save-before");
    if (w[0] != HLE_UB_ABSENT) {
        return 0;   /* somebody has a save of this name: nothing is asked about it */
    }
    hle_ub_block();
    hle_step("utilbusy-initstart");
    w[1] = (uint32_t)nkUtilSavedataInitStart(s_ub_block);
    if (w[1] != 0u) {
        return 0;
    }
    s_ub_active = 1;
    uint32_t seen = 0u;
    int ending = 0, last = -1;
    for (uint32_t i = 0; i < HLE_UB_POLL_VBLANKS && s_ub_active; i++) {
        const int status = nkUtilSavedataGetStatus();
        w[3] = i + 1u;
        w[6] = (uint32_t)status;
        if (status != last) {
            w[2] = (w[2] << 4) | (status >= 0 && status <= 4 ? (uint32_t)status : 0xEu);
            last = status;
        }
        if (status >= 1 && status <= 3 && !s_ub_opened && !(seen & (1u << status))) {
            seen |= 1u << status;
            hle_ub_state((uint32_t)status - 1u);
        }
        if (status == 2) {
            (void)nkUtilSavedataUpdate(1);
        } else if (status == 3 && !ending) {
            w[4] = (uint32_t)nkUtilSavedataShutdownStart();
            ending = (int)w[4] >= 0;
        } else if (status == 0 && ending) {
            s_ub_active = 0;
        }
        (void)sceDisplayWaitVblankStart();
    }
    if (!s_ub_active && !s_ub_opened) {
        hle_ub_state(3u);
    }
    w[5] = s_ub_block[0x1cu / 4u];
    w[7] = hle_ub_absent("utilbusy-save-after");
    return 0;
}

static int hle_run(void)
{
    hle_arg_fill(s_ub_dialog, 8u);
    s_ub_dialog[2] = 0u;
    const int measured = hle_arg_worker("nk_ub_measure", hle_ub_measure, HLE_UB_WAIT_US);
    hle_arg_skip_to(k_ub_rows, HLE_UB_ROWS - 1u);
    hle_arg_row(k_ub_rows, s_ub_dialog[1], s_ub_dialog);
    if (measured < 0 || s_arg_cut || s_ub_active || s_ub_opened) {
        /* A dialog, one that a call that never returned had begun included, may still read one of the blocks. */
        hle_arg_unsafe("utilbusy-unsafe-dialog-still-open");
    }
    return measured == 1 && s_ub_dialog[1] == 0u;
}

#endif /* HLE_CASE_UTILITY_BUSY */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_LIBC_POINTERS

/* #6094: what sceKernelLibcTime, sceKernelLibcGettimeofday and sceKernelGetModuleIdByAddress do with an
   address of the kernel's half. PSPAutotests has LibcTime's NULL, a good pointer and 0xDEADBEEF (0), and
   GetModuleIdByAddress(0x88000000) (0x800200D3). 0xDEADBEEF is a kernel address, misaligned and outside
   memory, so it does not say which of the three a PSP refuses. The runtime takes a kernel address and
   writes to the memory it names.
   Every address here names this probe's own block or its own code, so a call that writes writes there. No
   NULL and no misaligned pointer: a kernel that stores to one stops the console.

   The forms, in this order: the address as it is, + 0x40000000 (uncached), + 0x80000000, + 0xA0000000.
   Rows:
   - libcptr-time (15): sceKernelLibcTime of the four forms and of 0xDEADBEEF: the return (1 for the time of
     day, else as it is), which words of the block changed (bit n: word n), 1 when word 0 is the time.
   - libcptr-day (12): sceKernelLibcGettimeofday with the time record in each form and a zone record in its
     plain form: the return, the changed words of each.
   - libcptr-zone (12): the same with the zone record in each form and the time record plain.
   - libcptr-module (4): sceKernelGetModuleIdByAddress of this code in each form: 1 for the id
     that the plain form gives, else the return. */

#include <psputils.h>
#include <pspmodulemgr.h>

#define HLE_LIBC_WAIT_US 20000000u
#define HLE_LIBC_FORMS 4u

static const HleArgRow k_libc_rows[] = {
    {"libcptr-time", 15u}, {"libcptr-day", 12u}, {"libcptr-zone", 12u}, {"libcptr-module", 4u},
};
#define HLE_LIBC_ROWS ((uint32_t)(sizeof(k_libc_rows) / sizeof(k_libc_rows[0])))
static const uint32_t k_libc_forms[HLE_LIBC_FORMS] = {0u, 0x40000000u, 0x80000000u, 0xA0000000u};

typedef uint32_t (*HleLibcTime)(uint32_t out);
typedef uint32_t (*HleLibcDay)(uint32_t tv, uint32_t tz);

/* A block has its cache lines to itself. */
static uint32_t s_libc_tv[16] __attribute__((aligned(64)));
static uint32_t s_libc_tz[16] __attribute__((aligned(64)));

static void hle_libc_flush(void)
{
    sceKernelDcacheWritebackInvalidateRange(s_libc_tv, sizeof(s_libc_tv));
    sceKernelDcacheWritebackInvalidateRange(s_libc_tz, sizeof(s_libc_tz));
}

/* Both blocks hold the sentinel, in memory and in no cache line. */
static void hle_libc_clear(void)
{
    hle_arg_fill(s_libc_tv, 16u);
    hle_arg_fill(s_libc_tz, 16u);
    hle_libc_flush();
}

static uint32_t hle_libc_changed(const uint32_t *block)
{
    uint32_t mask = 0u;
    for (uint32_t i = 0; i < 16u; i++) {
        mask |= block[i] != HLE_SENTINEL ? 1u << i : 0u;
    }
    return mask;
}

/* The time of day, from the call's plain form. */
static uint32_t hle_libc_now(void)
{
    static uint32_t now[16] __attribute__((aligned(64)));
    return ((HleLibcTime)hle_arg_address((uintptr_t)sceKernelLibcTime))((uint32_t)now);
}

static int hle_libc_measure(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    const HleLibcTime get_time = (HleLibcTime)hle_arg_address((uintptr_t)sceKernelLibcTime);
    const HleLibcDay get_day = (HleLibcDay)hle_arg_address((uintptr_t)sceKernelLibcGettimeofday);
    uint32_t w[15];

    for (uint32_t i = 0; i <= HLE_LIBC_FORMS; i++) {
        const uint32_t address = i < HLE_LIBC_FORMS ? (uint32_t)s_libc_tv + k_libc_forms[i] : 0xDEADBEEFu;
        hle_libc_clear();
        hle_step("libcptr-time");
        const uint32_t got = get_time(address);
        hle_libc_flush();
        const uint32_t now = hle_libc_now();
        w[i * 3u] = now - got <= 1u ? 1u : got;
        w[i * 3u + 1u] = hle_libc_changed(s_libc_tv);
        w[i * 3u + 2u] = now - s_libc_tv[0] <= 1u ? 1u : 0u;
    }
    hle_arg_row(k_libc_rows, w[0], w);

    for (uint32_t i = 0; i < HLE_LIBC_FORMS; i++) {
        hle_libc_clear();
        hle_step("libcptr-day");
        w[i * 3u] = get_day((uint32_t)s_libc_tv + k_libc_forms[i], (uint32_t)s_libc_tz);
        hle_libc_flush();
        w[i * 3u + 1u] = hle_libc_changed(s_libc_tv);
        w[i * 3u + 2u] = hle_libc_changed(s_libc_tz);
    }
    hle_arg_row(k_libc_rows, w[0], w);

    for (uint32_t i = 0; i < HLE_LIBC_FORMS; i++) {
        hle_libc_clear();
        hle_step("libcptr-zone");
        w[i * 3u] = get_day((uint32_t)s_libc_tv, (uint32_t)s_libc_tz + k_libc_forms[i]);
        hle_libc_flush();
        w[i * 3u + 1u] = hle_libc_changed(s_libc_tv);
        w[i * 3u + 2u] = hle_libc_changed(s_libc_tz);
    }
    hle_arg_row(k_libc_rows, w[0], w);

    uint32_t own = 0u;
    for (uint32_t i = 0; i < HLE_LIBC_FORMS; i++) {
        const uintptr_t address = (uintptr_t)hle_libc_measure + k_libc_forms[i];
        hle_step("libcptr-module");
        const uint32_t got = (uint32_t)sceKernelGetModuleIdByAddress((const void *)address);
        if (i == 0u && (int32_t)got > 0) {
            own = got;
        }
        w[i] = own != 0u && got == own ? 1u : got;
    }
    hle_arg_row(k_libc_rows, w[0], w);
    return 0;
}

static int hle_run(void)
{
    const int measured = hle_arg_worker("nk_libc", hle_libc_measure, HLE_LIBC_WAIT_US);
    hle_arg_skip_to(k_libc_rows, HLE_LIBC_ROWS);
    if (measured < 0) {
        hle_arg_unsafe("libcptr-unsafe-worker-still-runs");
    }
    return measured == 1;
}

#endif /* HLE_CASE_LIBC_POINTERS */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_ASYNC_POOLS

/* #5868: what a descriptor answers when the result of its background request was already collected, and what it
   lets a program do before that. #2397: the pool details that the runtime chose without a measurement.

   The file is flash0:/font/ltn0.pgf, opened for reading only; no byte of it is recorded. Every call that could
   wait runs on a thread of its own, which is ended after a second (HLE_AP_BLOCKED in its place).
   Rows, async (a "result" is the low word of the 64-bit result, HLE_SENTINEL when the call left it alone):
   - as-idle (10): the five ways to ask (k_ap_ask_names' order), on a descriptor that never had a request: the return
     and the result of each.
   - as-wait, as-poll, as-stat1, as-stat0, as-waitcb (14): a 2048-byte sceIoReadAsync collected in this way: its own
     return, then the return, the result and the high word of the way; then each of the five ways asks once more, on
     a descriptor of its own: return and result.
   - as-held (18): a request that ended 50 ms ago and was not collected. sceIoRead, sceIoLseek32, sceIoReadAsync,
     sceIoLseek32Async, sceIoCloseAsync and sceIoClose, each on a descriptor of its own: the return, then what
     sceIoPollAsync answers: return and result.
   - as-running (18): the same six right after a 64 KiB sceIoReadAsync.
   - as-open (8): sceIoOpenAsync: 1 for a descriptor; the poll that ends it: return, 1 when the result is that
     descriptor, high word; one more poll: return, result; a 16-byte sceIoRead; sceIoClose.
   - as-missing (10): sceIoOpenAsync of a name that does not exist: the same first six (the result as it is), then
     sceIoWaitAsync, sceIoRead, sceIoClose and sceIoClose again.
   - as-close (9): sceIoCloseAsync, the poll that ends it: return, result, high word; one more poll: return, result;
     sceIoGetAsyncStat(1), sceIoWaitAsync, sceIoClose.
   Rows, pools (a create is 1 or its error; a pool is deleted with its blocks held, PSP-B1-01):
   - fpl-stride (12), fpl-option (12), fpl-align (10): the create and how far block 1 lies behind block 0, for block
     sizes with no option; for the option's size word, alignment 0x40, blocks of 0x10; for small alignments, blocks of 5.
   - fpl-order (8): blocks 2, 0, 3, 1 of four freed, then the four allocations' blocks; 3 and 1 freed, one allocation,
     0 freed, two allocations, and the return of one more.
   - fpl-free (7): sceKernelFreeFpl of a block + 1, + 4, of another pool's block, of the block, of it again, of NULL;
     the free blocks after that.
   - fpl-create (3): block size 0 and count 0; size 64 and count 0; an option pointer in the kernel's half.
   - vpl-create (12), vpl-odd (12): the create and the pool size of small sizes; the pool size and the largest
     request of sizes around 0x400.
   - vpl-place (16): a pool of 0x400 between two fixed pools: the second one's distance from its start (0x400 when
     they touch), the first and second 1-byte block, then 8-byte blocks until it is full: the lowest, how many,
     the bytes left; if they touch, the two words before the first block and the pool's first 8 words as they were
     after the first two allocations. A word that points into the pool is given as 0x0B000000 + its offset.
   - vpl-holes (9), vpl-fit (9): how far below the first block the others lie: five more of 0x40, then with 1 and 3 freed
     0x20, 0x40, 0x100, and with 2 freed 0x80; blocks of 0x80, 8, 0x40, 8, 0xC0, 8, then with the 0x80, the
     0x40 and the 0xC0 block freed three times 0x30, and 8.
   - vpl-size (9): sceKernelTryAllocateVpl of 0x401, 0x400, 0x3E0, 0x3D9 and 0x3D8 in a pool of 0x400; sceKernelAllocateVpl
     of 0x3E0 and 0x3D9 with a timeout of 10 ms: return and time left.
   - vpl-free (5): sceKernelFreeVpl of a block + 4, of it, of it again, of NULL; the bytes left.
   - pool-alarm (7): in an alarm's handler, sceKernelAllocateFpl, sceKernelTryAllocateFpl, sceKernelAllocateVpl and
     sceKernelTryAllocateVpl with room, sceKernelFreeFpl and sceKernelFreeVpl of a held block; 1 when the handler ran.
     It comes last, because a handler that waited would stop the console. */

#define HLE_AP_WAIT_US 60000000u
#define HLE_AP_ASK_US 1000000u
#define HLE_AP_BLOCKED 0xB10CED00u
#define HLE_AP_FILE "flash0:/font/ltn0.pgf"
#define HLE_AP_MISSING "flash0:/font/nkprobe0.pgf"

static const HleArgRow k_ap_rows[] = {
    {"as-idle", 10u}, {"as-wait", 14u}, {"as-poll", 14u}, {"as-stat1", 14u}, {"as-stat0", 14u}, {"as-waitcb", 14u},
    {"as-held", 18u}, {"as-running", 18u}, {"as-open", 8u}, {"as-missing", 10u}, {"as-close", 9u},
    {"fpl-stride", 12u}, {"fpl-option", 12u}, {"fpl-align", 10u}, {"fpl-order", 8u}, {"fpl-free", 7u},
    {"fpl-create", 3u}, {"vpl-create", 12u}, {"vpl-odd", 12u}, {"vpl-place", 16u}, {"vpl-holes", 9u},
    {"vpl-fit", 9u}, {"vpl-size", 9u}, {"vpl-free", 5u}, {"pool-alarm", 7u},
};
#define HLE_AP_ROWS ((uint32_t)(sizeof(k_ap_rows) / sizeof(k_ap_rows[0])))

enum { AP_WAIT, AP_POLL, AP_STAT1, AP_STAT0, AP_WAITCB, AP_ASKS,
       AP_READ = AP_ASKS, AP_LSEEK, AP_READ_ASYNC, AP_LSEEK_ASYNC, AP_CLOSE_ASYNC, AP_CLOSE, AP_ENDS };

static uint8_t s_ap_bytes[0x10000] __attribute__((aligned(64)));
static struct { SceUID fd; uint32_t call; SceInt64 result; } s_ap;
static volatile uint32_t s_ap_rc;

/* The row being measured. */
static const char *hle_ap_row(void)
{
    return k_ap_rows[s_arg_next].case_id;
}

static void hle_ap_pause(uint32_t us)
{
    hle_step(hle_ap_row());
    (void)sceKernelDelayThread(us);
}

static int hle_ap_thread(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    const SceUID fd = s_ap.fd;
    int rc = -1;
    switch (s_ap.call) {
    case AP_WAIT: rc = sceIoWaitAsync(fd, &s_ap.result); break;
    case AP_POLL: rc = sceIoPollAsync(fd, &s_ap.result); break;
    case AP_STAT1: rc = sceIoGetAsyncStat(fd, 1, &s_ap.result); break;
    case AP_STAT0: rc = sceIoGetAsyncStat(fd, 0, &s_ap.result); break;
    case AP_WAITCB: rc = sceIoWaitAsyncCB(fd, &s_ap.result); break;
    case AP_READ: rc = sceIoRead(fd, s_ap_bytes, 16u); break;
    case AP_LSEEK: rc = sceIoLseek32(fd, 0, PSP_SEEK_SET); break;
    case AP_READ_ASYNC: rc = sceIoReadAsync(fd, s_ap_bytes, 16u); break;
    case AP_LSEEK_ASYNC: rc = sceIoLseek32Async(fd, 0, PSP_SEEK_SET); break;
    case AP_CLOSE_ASYNC: rc = sceIoCloseAsync(fd); break;
    default: rc = sceIoClose(fd); break;
    }
    s_ap_rc = (uint32_t)rc;
    return 0;
}

/* One call on its own thread, one step above this one (hle_arg_worker's 0x30) and below main, whose time
   limit can then still end it. s_ap.result: what it left in the 64-bit result. */
static uint32_t hle_ap_call(uint32_t call, SceUID fd)
{
    s_ap.fd = fd;
    s_ap.call = call;
    s_ap.result = (SceInt64)(((uint64_t)HLE_SENTINEL << 32) | HLE_SENTINEL);
    s_ap_rc = HLE_AP_BLOCKED;
    const SceUID thread = sceKernelCreateThread("nk_ap_call", hle_ap_thread, 0x2F, 0x2000, THREAD_ATTR_USER, NULL);
    if (thread < 0) {
        return (uint32_t)thread;
    }
    SceUInt timeout = HLE_AP_ASK_US;
    if (sceKernelStartThread(thread, 0, NULL) < 0 || sceKernelWaitThreadEnd(thread, &timeout) < 0) {
        (void)sceKernelTerminateThread(thread);
    }
    (void)sceKernelDeleteThread(thread);
    return s_ap_rc;
}

/* Ask in one way until the request is no longer running. */
static uint32_t hle_ap_collect(uint32_t how, SceUID fd)
{
    uint32_t rc = 1u;
    for (uint32_t i = 0; i < 500u && rc == 1u; i++) {
        if (i != 0u) {
            hle_ap_pause(1000u);
        }
        rc = hle_ap_call(how, fd);
    }
    return rc;
}

static SceUID hle_ap_open(void)
{
    return sceIoOpen(HLE_AP_FILE, PSP_O_RDONLY, 0);
}

static void hle_ap_close(SceUID fd)
{
    (void)hle_ap_collect(AP_POLL, fd);
    (void)sceIoClose(fd);
}

static uint32_t hle_ap_high(void)
{
    return (uint32_t)((uint64_t)s_ap.result >> 32);
}

static void hle_ap_asks(void)
{
    uint32_t w[14];
    hle_step("as-idle");
    const SceUID idle = hle_ap_open();
    for (uint32_t ask = 0; ask < AP_ASKS; ask++) {
        w[ask * 2u] = hle_ap_call(ask, idle);
        w[ask * 2u + 1u] = (uint32_t)s_ap.result;
    }
    (void)sceIoClose(idle);
    hle_arg_row(k_ap_rows, w[0], w);
    for (uint32_t way = 0; way < AP_ASKS; way++) {
        hle_step(hle_ap_row());
        for (uint32_t ask = 0; ask < AP_ASKS; ask++) {
            const SceUID fd = hle_ap_open();
            const uint32_t queued = (uint32_t)sceIoReadAsync(fd, s_ap_bytes, 2048u);
            const uint32_t rc = hle_ap_collect(way, fd);
            if (ask == 0u) {
                w[0] = queued;
                w[1] = rc;
                w[2] = (uint32_t)s_ap.result;
                w[3] = hle_ap_high();
            }
            w[4u + ask * 2u] = hle_ap_call(ask, fd);
            w[5u + ask * 2u] = (uint32_t)s_ap.result;
            hle_ap_close(fd);
        }
        hle_arg_row(k_ap_rows, w[1], w);
    }
}

/* The six other calls on a descriptor whose request ended or still runs. */
static void hle_ap_before(uint32_t bytes, uint32_t delay_us)
{
    uint32_t w[18];
    hle_step(hle_ap_row());
    for (uint32_t i = 0; i < 6u; i++) {
        const SceUID fd = hle_ap_open();
        (void)sceIoReadAsync(fd, s_ap_bytes, bytes);
        if (delay_us != 0u) {
            hle_ap_pause(delay_us);
        }
        w[i * 3u] = hle_ap_call(AP_READ + i, fd);
        w[i * 3u + 1u] = hle_ap_call(AP_POLL, fd);
        w[i * 3u + 2u] = (uint32_t)s_ap.result;
        hle_ap_close(fd);
    }
    hle_arg_row(k_ap_rows, w[0], w);
}

static void hle_ap_open_close(void)
{
    uint32_t w[10];
    for (uint32_t missing = 0; missing < 2u; missing++) {
        hle_step(missing ? "as-missing" : "as-open");
        const SceUID fd = sceIoOpenAsync(missing ? HLE_AP_MISSING : HLE_AP_FILE, PSP_O_RDONLY, 0);
        w[0] = fd >= 0 ? 1u : (uint32_t)fd;
        w[1] = hle_ap_collect(AP_POLL, fd);
        w[2] = !missing && (SceUID)s_ap.result == fd ? 1u : (uint32_t)s_ap.result;
        w[3] = hle_ap_high();
        w[4] = hle_ap_call(AP_POLL, fd);
        w[5] = (uint32_t)s_ap.result;
        uint32_t n = 6u;
        if (missing) {
            w[n++] = hle_ap_call(AP_WAIT, fd);
        }
        w[n++] = hle_ap_call(AP_READ, fd);
        w[n++] = hle_ap_call(AP_CLOSE, fd);
        if (missing) {
            w[n++] = hle_ap_call(AP_CLOSE, fd);
        }
        hle_arg_row(k_ap_rows, w[0], w);
    }
    hle_step("as-close");
    const SceUID fd = hle_ap_open();
    w[0] = hle_ap_call(AP_CLOSE_ASYNC, fd);
    w[1] = hle_ap_collect(AP_POLL, fd);
    w[2] = (uint32_t)s_ap.result;
    w[3] = hle_ap_high();
    w[4] = hle_ap_call(AP_POLL, fd);
    w[5] = (uint32_t)s_ap.result;
    w[6] = hle_ap_call(AP_STAT1, fd);
    w[7] = hle_ap_call(AP_WAIT, fd);
    w[8] = hle_ap_call(AP_CLOSE, fd);
    hle_arg_row(k_ap_rows, w[0], w);
}

/* ---- pools ---- */
static uint32_t s_ap_error;     /* what the last allocation returned */

static SceUID hle_ap_fpl(uint32_t block, uint32_t blocks, void *option)
{
    hle_step(hle_ap_row());
    return sceKernelCreateFpl("nk_ap_fpl", 2, 0, block, blocks, (struct SceKernelFplOptParam *)option);
}

static void *hle_ap_fpl_take(SceUID pool)
{
    void *block = NULL;
    hle_step(hle_ap_row());
    s_ap_error = (uint32_t)sceKernelTryAllocateFpl(pool, &block);
    return block;
}

static uint32_t hle_ap_fpl_give(SceUID pool, void *block)
{
    hle_step(hle_ap_row());
    return (uint32_t)sceKernelFreeFpl(pool, block);
}

static void hle_ap_fpl_drop(SceUID pool)
{
    hle_step(hle_ap_row());
    (void)sceKernelDeleteFpl(pool);
}

static SceUID hle_ap_vpl(uint32_t bytes)
{
    hle_step(hle_ap_row());
    return sceKernelCreateVpl("nk_ap_vpl", 2, 0, bytes, NULL);
}

/* A block of the pool, 0 when it has none. */
static uint32_t hle_ap_take(SceUID pool, uint32_t bytes)
{
    void *block = NULL;
    hle_step(hle_ap_row());
    s_ap_error = (uint32_t)sceKernelTryAllocateVpl(pool, bytes, &block);
    return (int32_t)s_ap_error >= 0 ? (uint32_t)(uintptr_t)block : 0u;
}

static uint32_t hle_ap_give(SceUID pool, uint32_t block)
{
    hle_step(hle_ap_row());
    return (uint32_t)sceKernelFreeVpl(pool, (void *)(uintptr_t)block);
}

static void hle_ap_vpl_drop(SceUID pool)
{
    hle_step(hle_ap_row());
    (void)sceKernelDeleteVpl(pool);
}

static SceKernelVplInfo hle_ap_vpl_info(SceUID pool)
{
    SceKernelVplInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    (void)sceKernelReferVplStatus(pool, &info);
    return info;
}

/* How far below `first` the pool puts the next block, HLE_SENTINEL when it has none. */
static uint32_t hle_ap_below(SceUID pool, uint32_t first, uint32_t bytes)
{
    const uint32_t block = hle_ap_take(pool, bytes);
    return block != 0u ? first - block : HLE_SENTINEL;
}

static uint32_t hle_ap_made(SceUID uid)
{
    return uid >= 0 ? 1u : (uint32_t)uid;
}

/* The create, and how far block 1 lies behind block 0. */
static void hle_ap_stride(uint32_t block, void *option, uint32_t *w)
{
    const SceUID pool = hle_ap_fpl(block, 3u, option);
    w[0] = hle_ap_made(pool);
    w[1] = HLE_SENTINEL;
    if (pool < 0) {
        return;
    }
    const uintptr_t first = (uintptr_t)hle_ap_fpl_take(pool);
    const uintptr_t second = (uintptr_t)hle_ap_fpl_take(pool);
    if (second != 0u) {
        w[1] = (uint32_t)(second - first);
    }
    hle_ap_fpl_drop(pool);
}

static void hle_ap_strides(void)
{
    static const uint32_t blocks[6] = {1u, 4u, 5u, 9u, 0x11u, 0x42u};
    static const uint32_t words[6] = {0u, 4u, 7u, 8u, 12u, 0x100u};
    static const uint32_t aligns[5] = {0u, 1u, 2u, 4u, 8u};
    static uint32_t option[64];
    uint32_t w[12];
    for (uint32_t i = 0; i < 6u; i++) {
        hle_ap_stride(blocks[i], NULL, &w[i * 2u]);
    }
    hle_arg_row(k_ap_rows, w[0], w);
    for (uint32_t i = 0; i < 6u; i++) {
        option[0] = words[i];
        option[1] = 0x40u;
        hle_ap_stride(0x10u, option, &w[i * 2u]);
    }
    hle_arg_row(k_ap_rows, w[0], w);
    for (uint32_t i = 0; i < 5u; i++) {
        option[0] = 8u;
        option[1] = aligns[i];
        hle_ap_stride(5u, option, &w[i * 2u]);
    }
    hle_arg_row(k_ap_rows, w[0], w);
}

/* The number of the block that the pool gives next: its place among `held`, 9 for none. */
static uint32_t hle_ap_next(SceUID pool, void *const *held)
{
    const void *block = hle_ap_fpl_take(pool);
    for (uint32_t i = 0; i < 4u; i++) {
        if ((int32_t)s_ap_error >= 0 && held[i] == block) {
            return i;
        }
    }
    return 9u;
}

static void hle_ap_fpl_blocks(void)
{
    static const uint8_t freed[4] = {2u, 0u, 3u, 1u};
    uint32_t w[8];
    void *held[4];
    SceUID pool = hle_ap_fpl(0x40u, 4u, NULL);
    for (uint32_t i = 0; i < 4u; i++) {
        held[i] = hle_ap_fpl_take(pool);
    }
    for (uint32_t i = 0; i < 4u; i++) {
        (void)hle_ap_fpl_give(pool, held[freed[i]]);
    }
    for (uint32_t i = 0; i < 4u; i++) {
        w[i] = hle_ap_next(pool, held);
    }
    (void)hle_ap_fpl_give(pool, held[3]);
    (void)hle_ap_fpl_give(pool, held[1]);
    w[4] = hle_ap_next(pool, held);
    (void)hle_ap_fpl_give(pool, held[0]);
    w[5] = hle_ap_next(pool, held);
    w[6] = hle_ap_next(pool, held);
    (void)hle_ap_next(pool, held);
    w[7] = s_ap_error;
    hle_ap_fpl_drop(pool);
    hle_arg_row(k_ap_rows, w[0], w);

    pool = hle_ap_fpl(0x40u, 2u, NULL);
    const SceUID other = hle_ap_fpl(0x40u, 2u, NULL);
    held[0] = hle_ap_fpl_take(pool);
    held[1] = hle_ap_fpl_take(other);
    w[0] = hle_ap_fpl_give(pool, (char *)held[0] + 1);
    w[1] = hle_ap_fpl_give(pool, (char *)held[0] + 4);
    w[2] = hle_ap_fpl_give(pool, held[1]);
    w[3] = hle_ap_fpl_give(pool, held[0]);
    w[4] = hle_ap_fpl_give(pool, held[0]);
    w[5] = hle_ap_fpl_give(pool, NULL);
    SceKernelFplInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    hle_step(hle_ap_row());
    (void)sceKernelReferFplStatus(pool, &info);
    w[6] = (uint32_t)info.freeBlocks;
    hle_ap_fpl_drop(pool);
    hle_ap_fpl_drop(other);
    hle_arg_row(k_ap_rows, w[0], w);

    for (uint32_t i = 0; i < 3u; i++) {
        pool = hle_ap_fpl(i == 0u ? 0u : 64u, i < 2u ? 0u : 2u, i < 2u ? NULL : (void *)0x88000000u);
        w[i] = hle_ap_made(pool);
        if (pool >= 0) {
            hle_ap_fpl_drop(pool);
        }
    }
    hle_arg_row(k_ap_rows, w[0], w);
}

static void hle_ap_vpl_sizes(void)
{
    static const uint32_t small[6] = {0u, 8u, 0x20u, 0x28u, 0x30u, 0x37u};
    static const uint32_t odd[6] = {0x3F9u, 0x3FCu, 0x400u, 0x401u, 0x404u, 0x407u};
    uint32_t w[12];
    for (uint32_t i = 0; i < 6u; i++) {
        const SceUID pool = hle_ap_vpl(small[i]);
        w[i * 2u] = hle_ap_made(pool);
        w[i * 2u + 1u] = pool >= 0 ? (uint32_t)hle_ap_vpl_info(pool).poolSize : HLE_SENTINEL;
        if (pool >= 0) {
            hle_ap_vpl_drop(pool);
        }
    }
    hle_arg_row(k_ap_rows, w[0], w);
    for (uint32_t i = 0; i < 6u; i++) {
        const SceUID pool = hle_ap_vpl(odd[i]);
        const uint32_t most = (uint32_t)hle_ap_vpl_info(pool).poolSize;
        uint32_t block = 0u, bytes = most;
        for (uint32_t tries = 0; tries < 64u && block == 0u && bytes != 0u; tries++) {
            block = hle_ap_take(pool, bytes);
            bytes -= block == 0u;
        }
        w[i * 2u] = most;
        w[i * 2u + 1u] = block != 0u ? bytes : 0u;
        hle_ap_vpl_drop(pool);
    }
    hle_arg_row(k_ap_rows, w[0], w);
}

/* A word of the pool: one that points into it as 0x0B000000 + the offset. */
static uint32_t hle_ap_word(uint32_t base, uint32_t address)
{
    const uint32_t v = *(const volatile uint32_t *)(uintptr_t)address;
    return v - base <= 0x400u ? 0x0B000000u + (v - base) : v;
}

static void hle_ap_vpl_place(void)
{
    uint32_t w[16], at[18];
    SceUID hold[18];
    hle_arg_fill(w, 16u);
    /* A fixed pool's first block starts its partition block, so a fixed pool of 0x100 bytes on each side of the
       pool shows where that one starts and ends. Sixteen more fill the lowest holes of the partition first. */
    SceUID pool = -1;
    for (uint32_t i = 0; i < 18u; i++) {
        if (i == 17u) {
            pool = hle_ap_vpl(0x400u);
        }
        hold[i] = hle_ap_fpl(0x100u, 1u, NULL);
        at[i] = (uint32_t)(uintptr_t)hle_ap_fpl_take(hold[i]);
    }
    if (at[16] != 0u && at[17] != 0u && pool >= 0) {
        const uint32_t base = at[16] + 0x100u;
        const uint32_t first = hle_ap_take(pool, 1u), second = hle_ap_take(pool, 1u);
        w[0] = at[17] - base;
        w[1] = first - base;
        w[2] = second - base;
        if (w[0] == 0x400u && first != 0u) {
            w[6] = hle_ap_word(base, first - 8u);
            w[7] = hle_ap_word(base, first - 4u);
            for (uint32_t i = 0; i < 8u; i++) {
                w[8u + i] = hle_ap_word(base, base + 4u * i);
            }
        }
        uint32_t lowest = second, count = 0u;
        for (; count < 128u; count++) {
            const uint32_t block = hle_ap_take(pool, 8u);
            if (block == 0u) {
                break;
            }
            lowest = block < lowest ? block : lowest;
        }
        w[3] = lowest - base;
        w[4] = count;
        w[5] = (uint32_t)hle_ap_vpl_info(pool).freeSize;
    }
    hle_ap_vpl_drop(pool);
    for (uint32_t i = 0; i < 18u; i++) {
        hle_ap_fpl_drop(hold[i]);
    }
    hle_arg_row(k_ap_rows, w[0], w);
}

static void hle_ap_vpl_spans(void)
{
    static const uint32_t fit[6] = {0x80u, 8u, 0x40u, 8u, 0xC0u, 8u};
    uint32_t w[9], block[6];
    SceUID pool = hle_ap_vpl(0x400u);
    for (uint32_t i = 0; i < 6u; i++) {
        block[i] = hle_ap_take(pool, 0x40u);
    }
    for (uint32_t i = 1u; i < 6u; i++) {
        w[i - 1u] = block[0] - block[i];
    }
    (void)hle_ap_give(pool, block[1]);
    (void)hle_ap_give(pool, block[3]);
    w[5] = hle_ap_below(pool, block[0], 0x20u);
    w[6] = hle_ap_below(pool, block[0], 0x40u);
    w[7] = hle_ap_below(pool, block[0], 0x100u);
    (void)hle_ap_give(pool, block[2]);
    w[8] = hle_ap_below(pool, block[0], 0x80u);
    hle_ap_vpl_drop(pool);
    hle_arg_row(k_ap_rows, w[0], w);

    pool = hle_ap_vpl(0x400u);
    for (uint32_t i = 0; i < 6u; i++) {
        block[i] = hle_ap_take(pool, fit[i]);
    }
    for (uint32_t i = 1u; i < 6u; i++) {
        w[i - 1u] = block[0] - block[i];
    }
    for (uint32_t i = 0; i < 6u; i += 2u) {
        (void)hle_ap_give(pool, block[i]);
    }
    for (uint32_t i = 0; i < 4u; i++) {
        w[5u + i] = hle_ap_below(pool, block[0], i < 3u ? 0x30u : 8u);
    }
    hle_ap_vpl_drop(pool);
    hle_arg_row(k_ap_rows, w[0], w);
}

static void hle_ap_vpl_codes(void)
{
    static const uint32_t request[5] = {0x401u, 0x400u, 0x3E0u, 0x3D9u, 0x3D8u};
    uint32_t w[9];
    const SceUID pool = hle_ap_vpl(0x400u);
    for (uint32_t i = 0; i < 5u; i++) {
        const uint32_t block = hle_ap_take(pool, request[i]);
        w[i] = s_ap_error;
        if (block != 0u) {
            (void)hle_ap_give(pool, block);
        }
    }
    for (uint32_t i = 0; i < 2u; i++) {
        void *block = NULL;
        SceUInt timeout = 10000u;
        hle_step(hle_ap_row());
        w[5u + i * 2u] = (uint32_t)sceKernelAllocateVpl(pool, request[2u + i], &block, &timeout);
        w[6u + i * 2u] = timeout;
        if ((int32_t)w[5u + i * 2u] >= 0) {
            (void)hle_ap_give(pool, (uint32_t)(uintptr_t)block);
        }
    }
    hle_arg_row(k_ap_rows, w[0], w);

    const uint32_t block = hle_ap_take(pool, 0x40u);
    w[0] = hle_ap_give(pool, block + 4u);
    w[1] = hle_ap_give(pool, block);
    w[2] = hle_ap_give(pool, block);
    w[3] = hle_ap_give(pool, 0u);
    w[4] = (uint32_t)hle_ap_vpl_info(pool).freeSize;
    hle_ap_vpl_drop(pool);
    hle_arg_row(k_ap_rows, w[0], w);
}

/* A fixed and a variable pool with room, one block of each held. */
static struct { SceUID fpl, vpl; void *fpl_block, *vpl_block; } s_ap_pools;
static void *s_ap_out;
static uint32_t s_ap_alarm[7];
static volatile uint32_t s_ap_alarm_ran;

/* A step cannot be written here; the caller writes it before it sets the alarm. */
static SceUInt hle_ap_alarm(void *common)
{
    (void)common;
    s_ap_alarm[0] = (uint32_t)sceKernelAllocateFpl(s_ap_pools.fpl, &s_ap_out, NULL);
    s_ap_alarm[1] = (uint32_t)sceKernelTryAllocateFpl(s_ap_pools.fpl, &s_ap_out);
    s_ap_alarm[2] = (uint32_t)sceKernelAllocateVpl(s_ap_pools.vpl, 0x40u, &s_ap_out, NULL);
    s_ap_alarm[3] = (uint32_t)sceKernelTryAllocateVpl(s_ap_pools.vpl, 0x40u, &s_ap_out);
    s_ap_alarm[4] = (uint32_t)sceKernelFreeFpl(s_ap_pools.fpl, s_ap_pools.fpl_block);
    s_ap_alarm[5] = (uint32_t)sceKernelFreeVpl(s_ap_pools.vpl, s_ap_pools.vpl_block);
    s_ap_alarm_ran = 1u;
    return 0;
}

static void hle_ap_outside(void)
{
    s_ap_pools.fpl = hle_ap_fpl(0x40u, 3u, NULL);
    s_ap_pools.vpl = hle_ap_vpl(0x400u);
    s_ap_pools.fpl_block = hle_ap_fpl_take(s_ap_pools.fpl);
    s_ap_pools.vpl_block = (void *)(uintptr_t)hle_ap_take(s_ap_pools.vpl, 0x40u);
    hle_arg_fill(s_ap_alarm, 7u);
    hle_step(hle_ap_row());
    const SceUID alarm = sceKernelSetAlarm(20000u, hle_ap_alarm, NULL);
    hle_ap_pause(100000u);
    s_ap_alarm[6] = s_ap_alarm_ran;
    if (s_ap_alarm_ran == 0u && alarm >= 0) {
        hle_step(hle_ap_row());
        (void)sceKernelCancelAlarm(alarm);
    }
    hle_ap_fpl_drop(s_ap_pools.fpl);
    hle_ap_vpl_drop(s_ap_pools.vpl);
    hle_arg_row(k_ap_rows, s_ap_alarm[0], s_ap_alarm);
}

static int hle_ap_measure(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    hle_ap_asks();
    hle_ap_before(2048u, 50000u);
    hle_ap_before(sizeof(s_ap_bytes), 0u);
    hle_ap_open_close();
    hle_ap_strides();
    hle_ap_fpl_blocks();
    hle_ap_vpl_sizes();
    hle_ap_vpl_place();
    hle_ap_vpl_spans();
    hle_ap_vpl_codes();
    hle_ap_outside();
    return 0;
}

static int hle_run(void)
{
    const int measured = hle_arg_worker("nk_ap", hle_ap_measure, HLE_AP_WAIT_US);
    hle_arg_skip_to(k_ap_rows, HLE_AP_ROWS);
    if (measured < 0 || s_arg_cut) {
        hle_arg_unsafe("ap-unsafe-worker-still-runs");
    }
    return measured == 1;
}

#endif /* HLE_CASE_ASYNC_POOLS */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_FIRST_CALLS

/* #6328, #1986: the calls at which four games stop before their first picture, and their neighbours. Five groups, each
   on a worker of its own and each with its own unload: sceVaudio with silence only, sceNp, scePauth, sceUsb, and last the
   sceNp calls in the wrong order. All share one deadline. A worker that is late is never ended: main says that a
   restart is needed, and the worker sleeps for good before its next call (fc_at). So no unload begins after that.

   No row compares an answer with an expected one. A row is SKIP when its library was not linked. Words that were not
   asked hold HLE_SENTINEL. The libraries are imported weakly, and only a linked stub is called (mv_linked).

   What the program leaves alone: no sign-in, ticket, lookup or connection call is linked, and no sceUsbActivate or
   sceUsbDeactivate. sceUsbStart and sceUsbStop get only a name that no driver has: PSPLink runs on the bus. Of what a
   sceNp getter writes, the record holds only whether the buffer changed, and the buffer is cleared at once. scePauth
   gets this program's own zero bytes and no key.

   Kernel mode is entered only through kuKernelCall, for two calls that read: sceKernelGetModuleIdList and
   sceKernelQueryModuleInfo, both with this program's own buffers. They name the modules a load brought.

   Rows:
   - control (5): CreateCallback found by sctrlHENFindFunction, the two kernel calls found, the modules listed, this
     program's own name among them. FAIL when one is missing: then no module name and no "not exported" counts.
   - sdk (3): the SDK version before, the answer to declaring 6.06 (0x06060010) as a late game does, the version after.
     Everything below is asked by a program that declares that version. The number ends with the program.
   - va-load, np-load-common, np-load-service, pauth-file, usb-mod-<n> (24): the load's answer; mv_linked of
     scePauth_98B83B5D after it; how many modules are new; the names of the first three, 7 words each.
   - va-link (5): mv_linked of ChReserve, ChRelease, OutputBlocking, SetAlcMode, SetEffectType.
   - va-idle (4): with nothing reserved: ChRelease, OutputBlocking, SRC's release, Output2's release.
   - va-alc-before (5): SetAlcMode of 0, 1, 2, 0x100 and -1; va-alc-held (6): a reserve, then the same five;
     va-alc-playing (6): the last output, then the five, each right after an output of its own; va-alc-after (6): the release, then the five. 0 is set last.
   - va-effect (10): SetEffectType of -1 to 6 at volume 0x8000, then of 1 at -1 and 0x8001, with a reservation.
   - va-samples (20), va-rates (16), va-formats (9), va-order (5): one ChReserve for each entry of k_fc_samples,
     k_fc_rates, k_fc_formats and k_fc_order, each followed by a release. Last word: accepted ones whose release failed.
   - va-output (10): one output for each of five sample counts in format 2, then in format 1.
   - va-volume (8): one output for each volume of k_fc_volumes.
   - va-playing (10): FC_ROUNDS times from silence: an output, and the release right after it. The first output's answer
     and the least, middle and most microseconds of all; the same four words of the release; the release after the sound
     has ended; in how many rounds all three answers were the first round's.
   - va-held (10): with Vaudio reserved: the reserve, Vaudio again, SRC, Output2, an SRC output, an Output2 output,
     Output2's rest, SRC's release, Output2's release, Vaudio's release.
   - va-src-held (6): SRC reserved, Vaudio's reserve, output and release, SRC's release, Vaudio's release.
   - va-out2-held (7): Output2 reserved, Vaudio's reserve, output and release, Output2's release, Vaudio's reserve and
     release.
   - va-unload (6): the three releases, a reserve and its release, which show that the channel is free, and the unload.
   - np-load-net (6): the net modules 0x100, 0x102, 0x103, 0x104, 0x106 and 0x105, loaded and not initialised.
   - np-link (4): mv_linked of sceNpInit, sceNpServiceInit and sceNetInit; a bit for each linked getter.
   - np-init (1), np-term (1). np-get, np-get-service (8): the seven getters of k_fc_getters, then a bit for each that
     changed its buffer. np-service (3): sceNpServiceInit, sceNpServiceGetMemoryStat, whether that changed its buffer.
     np-service-term (1).
   - np-net (1): sceNetInit. Then the same with the prefix np-net-. np-net-term (2): sceNpTerm, sceNetTerm.
   - np-unload (8): 0x401, 0x400, 0x105, 0x106, 0x104, 0x103, 0x102 and 0x100.
   - pauth-find (7): modules looked through, those that export scePauth 0x98B83B5D and 0xF7AA47F6, mv_linked, then
     sceIoGetstat of flash0:/kd/pauth.prx and its size, and of a font that is there.
   - pauth-modules (24): for each utility module of k_fc_modules its load's answer, mv_linked and the new modules that
     export it.
   - pauth-start (3): sceKernelStartModule of the file's module, mv_linked, modules that export it.
   - pauth-call (19): how many calls were made, 0 when no module exported the name. Then for each length of
     k_fc_lengths: the answer, the length word, and what changed: 1 the data, 2 behind it, 4 the work area.
   - pauth-unload (2): the file's module stopped and unloaded.
   - usb-state (7): mv_linked of sceUsbGetState, its answer, sceUsbGetDrvState of k_fc_drivers. The cable is in and
     PSPLink's driver runs.
   - usb-invented (5): Start, Stop and GetDrvState of a name that no driver has, then GetState and PSPLink's driver.
   - usb-mod-1 to usb-mod-5: sceUtilityLoadUsbModule. 1 alone, then 2, and 3, 4 and 5 with 2 loaded.
   - usb-drivers (5): sceUsbGetDrvState of k_fc_accessories, each asked while its module is loaded.
   - usb-refused (4): number 2 again, 0, 6 and -1. usb-unload (6): 1, 3, 4, 5, 2 and 2 again.
   - usb-after (2): GetState, PSPLink's driver.
   - late-load (8): the net modules, 0x400 and 0x401 again. late-get (8): the getters before sceNpInit.
     late-service (3): sceNpServiceInit before it, two sceNpServiceTerm. late-init (5): sceNpTerm before the Init, Init
     twice, Term twice. late-get-after (8): the getters after it. late-unload (8).

   Controls: in each group one call at least has to be refused (va-samples of -1, the getters before sceNpInit, a length
   of 0, a driver that does not exist), so that a stub which answers 0 to everything shows. Before each group of the sound
   rows that needs a free channel, fc_quiet waits for the sound to end and releases it, so no row inherits the last one's.

   Two runs have to agree in every word but these:
   - va-playing 1, 2, 3, 5, 6 and 7: microseconds of sceKernelGetSystemTimeLow.
   - pauth-file result and 0, pauth-start result and 0, pauth-unload result and 1: the module's handle of this boot,
     when the PSP loads the file. A negative answer is an error and has to agree.
   - va-held 6: the samples left at that moment, when Output2 took the channel (word 3 is 0). Otherwise it has to agree.
   The answers of sceUtility's and the module manager's loads are those of a PSP with ARK, which hooks such calls. */

#include <kubridge.h>
#include <pspmodulemgr.h>
#include <systemctrl.h>

/* PSPSDK has no stub for the 6.06 call. */
__asm__(MV_LIBRARY_AS("nk_sysmem", "SysMemUserForUser", "0x40000000")
        MV_STUB("nk_sysmem", 0xFC114573, nkSdkVersion)
        MV_STUB("nk_sysmem", 0x358CA1BB, nkSdkDeclare606) ".text\n");
__asm__(MV_LIBRARY("nk_vaudio", "sceVaudio")
        MV_STUB("nk_vaudio", 0x03B6807D, nkVaudioReserve)
        MV_STUB("nk_vaudio", 0x67585DFD, nkVaudioRelease)
        MV_STUB("nk_vaudio", 0x8986295E, nkVaudioOutput)
        MV_STUB("nk_vaudio", 0xCBD4AC51, nkVaudioAlc)
        MV_STUB("nk_vaudio", 0x346FBE94, nkVaudioEffect) ".text\n");
__asm__(MV_LIBRARY("nk_net", "sceNet")
        MV_STUB("nk_net", 0x39AF39A6, nkNetInit)
        MV_STUB("nk_net", 0x281928A9, nkNetTerm) ".text\n");
__asm__(MV_LIBRARY("nk_np", "sceNp")
        MV_STUB("nk_np", 0x857B47D3, nkNpInit)
        MV_STUB("nk_np", 0x37E1E274, nkNpTerm)
        MV_STUB("nk_np", 0xBB069A87, nkNpRating)
        MV_STUB("nk_np", 0x1D60AE4B, nkNpChat)
        MV_STUB("nk_np", 0x4B5C71C8, nkNpOnlineId)
        MV_STUB("nk_np", 0x633B5F71, nkNpId)
        MV_STUB("nk_np", 0x7E0864DF, nkNpProfile)
        MV_STUB("nk_np", 0xA0BE3C4B, nkNpRegion)
        MV_STUB("nk_np", 0xCDCC21D3, nkNpLanguages) ".text\n");
__asm__(MV_LIBRARY("nk_npservice", "sceNpService")
        MV_STUB("nk_npservice", 0x0F8F5821, nkNpServiceInit)
        MV_STUB("nk_npservice", 0x00ACFAC3, nkNpServiceTerm)
        MV_STUB("nk_npservice", 0x250488F9, nkNpServiceMemory) ".text\n");
__asm__(MV_LIBRARY("nk_pauth", "scePauth")
        MV_STUB("nk_pauth", 0x98B83B5D, nkPauth) ".text\n");
__asm__(MV_LIBRARY("nk_usb", "sceUsb")
        MV_STUB("nk_usb", 0xAE5DE6AF, nkUsbStart)
        MV_STUB("nk_usb", 0xC2464FA0, nkUsbStop)
        MV_STUB("nk_usb", 0xC21645A4, nkUsbState)
        MV_STUB("nk_usb", 0x112CC951, nkUsbDriverState) ".text\n");
int nkSdkVersion(void);
int nkSdkDeclare606(int version);
int nkVaudioReserve(int samples, int rate, int format);
int nkVaudioRelease(void);
int nkVaudioOutput(int volume, void *samples);
int nkVaudioAlc(int mode);
int nkVaudioEffect(int effect, int volume);
int nkNetInit(int pool, int callout_priority, int callout_stack, int netintr_priority, int netintr_stack);
int nkNetTerm(void);
int nkNpInit(void);
int nkNpTerm(void);
int nkNpRating(void *first, void *second);
int nkNpChat(void *first, void *second);
int nkNpOnlineId(void *first, void *second);
int nkNpId(void *first, void *second);
int nkNpProfile(void *first, void *second);
int nkNpRegion(void *first, void *second);
int nkNpLanguages(void *first, void *second);
int nkNpServiceInit(int pool, int stack, int priority);
int nkNpServiceTerm(void);
int nkNpServiceMemory(void *stat);
int nkPauth(void *data, int length, uint32_t *result_length, void *work);
int nkUsbStart(const char *name, int size, void *args);
int nkUsbStop(const char *name, int size, void *args);
int nkUsbState(void);
int nkUsbDriverState(const char *name);
/* psputility_usbmodules.h. */
int sceUtilityLoadUsbModule(int module);
int sceUtilityUnloadUsbModule(int module);

#define FC_LIMIT_US 170000000u    /* for all groups together */
#define FC_MODULES 160u
#define FC_ROUNDS 9u
#define FC_COUNT(a) ((uint32_t)(sizeof(a) / sizeof((a)[0])))

static const HleArgRow k_fc_rows[] = {
    {"control", 5u}, {"sdk", 3u},
    {"va-load", 24u}, {"va-link", 5u}, {"va-idle", 4u}, {"va-alc-before", 5u}, {"va-alc-held", 6u},
    {"va-alc-playing", 6u}, {"va-alc-after", 6u}, {"va-effect", 10u}, {"va-samples", 20u}, {"va-rates", 16u},
    {"va-formats", 9u}, {"va-order", 5u}, {"va-output", 10u}, {"va-volume", 8u}, {"va-playing", 10u}, {"va-held", 10u},
    {"va-src-held", 6u}, {"va-out2-held", 7u}, {"va-unload", 6u},
    {"np-load-net", 6u}, {"np-load-common", 24u}, {"np-load-service", 24u}, {"np-link", 4u},
    {"np-init", 1u}, {"np-get", 8u}, {"np-service", 3u}, {"np-get-service", 8u}, {"np-service-term", 1u},
    {"np-term", 1u}, {"np-net", 1u}, {"np-net-init", 1u}, {"np-net-get", 8u}, {"np-net-service", 3u},
    {"np-net-get-service", 8u}, {"np-net-service-term", 1u}, {"np-net-term", 2u}, {"np-unload", 8u},
    {"pauth-find", 7u}, {"pauth-modules", 24u}, {"pauth-file", 24u}, {"pauth-start", 3u}, {"pauth-call", 19u},
    {"pauth-unload", 2u},
    {"usb-state", 7u}, {"usb-invented", 5u}, {"usb-mod-1", 24u}, {"usb-mod-2", 24u}, {"usb-mod-3", 24u},
    {"usb-mod-4", 24u}, {"usb-mod-5", 24u}, {"usb-drivers", 5u}, {"usb-refused", 4u}, {"usb-unload", 6u},
    {"usb-after", 2u},
    {"late-load", 8u}, {"late-get", 8u}, {"late-service", 3u}, {"late-init", 5u}, {"late-get-after", 8u},
    {"late-unload", 8u},
};

/* Every call and every row of a worker passes here. A late worker starts nothing new. */
static const char *fc_at(const char *step)
{
    for (; s_hle_restart_needed;) {
        sceKernelSleepThread();
    }
    return step;
}

static const char *fc_n(const char *step, uint32_t n)
{
    static char text[40];
    snprintf(text, sizeof(text), "%s-%u", step, (unsigned)n);
    return fc_at(text);
}

static void fc_row(uint32_t result, const uint32_t *w)
{
    (void)fc_at("");
    hle_arg_row(k_fc_rows, result, w);
}

/* SKIP for the rows before `name`. */
static void fc_skip_to(const char *name)
{
    uint32_t end = s_arg_next;
    for (; end < FC_COUNT(k_fc_rows) && strcmp(k_fc_rows[end].case_id, name); end++) {
    }
    (void)fc_at("");
    hle_arg_skip_to(k_fc_rows, end);
}

/* ---- the modules that are loaded ---- */

static uint32_t s_fc_list, s_fc_query;      /* kernel addresses, 0 when not found */
static SceUID s_fc_seen[FC_MODULES], s_fc_now[FC_MODULES];
static int s_fc_seen_count;
static uint32_t s_fc_hits[2];               /* loaded modules that export scePauth 0x98B83B5D and 0xF7AA47F6 */

static uint32_t fc_kernel(uint32_t function, uint32_t a, uint32_t b, uint32_t c)
{
    KernelCallArg arg;
    memset(&arg, 0, sizeof(arg));
    arg.arg1 = a;
    arg.arg2 = b;
    arg.arg3 = c;
    arg.ret1 = HLE_SENTINEL;
    return kuKernelCall((void *)(uintptr_t)function, &arg) ? HLE_SENTINEL : arg.ret1;
}

static int fc_modules(SceUID *ids)
{
    static int count;
    count = -1;
    if (!s_fc_list || !s_fc_query ||
        (int)fc_kernel(s_fc_list, (uint32_t)(uintptr_t)ids, FC_MODULES * sizeof(ids[0]), (uint32_t)(uintptr_t)&count) < 0) {
        return -1;
    }
    return count > (int)FC_MODULES ? (int)FC_MODULES : count;
}

static const char *fc_module_name(SceUID id)
{
    static SceKernelModuleInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    if ((int)fc_kernel(s_fc_query, (uint32_t)id, (uint32_t)(uintptr_t)&info, 0u) < 0) {
        memset(info.name, 0, sizeof(info.name));
    }
    info.name[sizeof(info.name) - 1u] = 0;
    return info.name;
}

static void fc_remember(void)
{
    hle_step(fc_at("modules-before"));
    s_fc_seen_count = fc_modules(s_fc_seen);
}

/* How many modules are new since fc_remember, and the first three names. HLE_SENTINEL without a list. */
static uint32_t fc_new(uint32_t *names)
{
    uint32_t found = 0;
    hle_step(fc_at("modules-after"));
    const int count = fc_modules(s_fc_now);
    if (count < 0 || s_fc_seen_count < 0) {
        return HLE_SENTINEL;
    }
    for (int i = 0; i < count; i++) {
        int seen = 0;
        for (int j = 0; j < s_fc_seen_count; j++) {
            seen |= s_fc_seen[j] == s_fc_now[i];
        }
        if (seen) {
            continue;
        }
        const char *name = fc_module_name(s_fc_now[i]);
        if (names && found < 3u) {
            memcpy(&names[found * 7u], name, 28u);
        }
        s_fc_hits[0] += sctrlHENFindFunction(name, "scePauth", 0x98B83B5D) != 0u;
        s_fc_hits[1] += sctrlHENFindFunction(name, "scePauth", 0xF7AA47F6) != 0u;
        found++;
    }
    return found;
}

static uint32_t fc_pauth_linked(void) { return mv_linked((const void *)nkPauth, 0x98B83B5Du); }

static void fc_load_row(uint32_t rc)
{
    uint32_t w[24];
    memset(w, 0, sizeof(w));
    w[0] = rc;
    w[1] = fc_pauth_linked();
    w[2] = fc_new(&w[3]);
    fc_row(rc, w);
}

static uint32_t fc_load(uint32_t module)
{
    fc_remember();
    hle_step(fc_n("load", module));
    return (uint32_t)sceUtilityLoadModule((int)module);
}

static uint32_t fc_unload(uint32_t module)
{
    hle_step(fc_n("unload", module));
    return (uint32_t)sceUtilityUnloadModule((int)module);
}

static int fc_control(void)
{
    uint32_t w[5] = {0};
    hle_step(fc_at("lookups"));
    w[0] = sctrlHENFindFunction("sceThreadManager", "ThreadManForUser", 0xE81CAF8F) != 0u;
    s_fc_list = sctrlHENFindFunction("sceModuleManager", "ModuleMgrForKernel", 0x644395E2);
    s_fc_query = sctrlHENFindFunction("sceModuleManager", "ModuleMgrForKernel", 0x748CBED9);
    if (s_fc_list < 0x88000000u || s_fc_list >= 0x8C000000u) s_fc_list = 0;
    if (s_fc_query < 0x88000000u || s_fc_query >= 0x8C000000u) s_fc_query = 0;
    w[1] = s_fc_list != 0u;
    w[2] = s_fc_query != 0u;
    hle_step(fc_at("control"));
    const int count = fc_modules(s_fc_now);
    w[3] = (uint32_t)count;
    for (int i = 0; i < count; i++) {
        w[4] |= !strcmp(fc_module_name(s_fc_now[i]), "PSP_HLE_MEASURE");
    }
    const int ok = w[0] && w[1] && w[2] && w[4];
    (void)fc_at("");
    s_arg_next++;
    hle_record("control", ok ? "PASS" : "FAIL", (uint32_t)count, w, 5u);

    hle_step(fc_at("sdk-declare"));
    w[0] = (uint32_t)nkSdkVersion();
    w[1] = (uint32_t)nkSdkDeclare606(0x06060010);
    w[2] = (uint32_t)nkSdkVersion();
    fc_row(w[1], w);
    return ok;
}

/* ---- sceVaudio ---- */

static int16_t s_fc_silence[2048u * 2u] __attribute__((aligned(64)));
static const int k_fc_modes[] = {1, 2, 0x100, -1, 0};    /* 0 last, so that it stays; the row has it first */
static const int k_fc_samples[] = {256, 576, 1024, 1152, 2048, 0, 64, 128, 192, 255, 257, 512, 768, 1025, 2047, 2049, 2112,
                                   4096, -1};
static const int k_fc_rates[] = {48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 11050, 8000, 0, 64000, 96000, 1, -1};
static const int k_fc_formats[] = {0, 1, 2, 3, 4, 5, 16, -1};
/* Two or three wrong arguments at once: which is checked first. */
static const int k_fc_order[][3] = {{100, 44100, 3}, {100, 1, 2}, {1024, 1, 3}, {100, 1, 3}};
static const int k_fc_volumes[] = {0, 0x8000, 0x8001, 0xFFFF, 0x10000, 0xFFFFF, 0x100000, -1};

static void fc_alc(const char *step, uint32_t *w)
{
    for (uint32_t i = 0; i < FC_COUNT(k_fc_modes); i++) {
        hle_step(fc_n(step, i));
        w[(i + 1u) % FC_COUNT(k_fc_modes)] = (uint32_t)nkVaudioAlc(k_fc_modes[i]);
    }
}

/* A refused reserve can leave Vaudio claimed (PSPAutotests audio/blocking/vaudio.expected), so each is released. */
static uint32_t fc_try(const char *step, uint32_t i, int samples, int rate, int format, uint32_t *kept)
{
    hle_step(fc_n(step, i));
    const int rc = nkVaudioReserve(samples, rate, format);
    hle_step(fc_n("va-try-release", i));
    const int released = nkVaudioRelease();
    *kept += rc == 0 && released != 0;
    return (uint32_t)rc;
}

static uint32_t fc_reserve(const char *step)
{
    hle_step(fc_at(step));
    return (uint32_t)nkVaudioReserve(1024, 44100, 2);
}

static uint32_t fc_release(const char *step)
{
    hle_step(fc_at(step));
    (void)sceKernelDelayThread(60000);    /* the last sound has ended; va-playing asks while it plays */
    return (uint32_t)nkVaudioRelease();
}

static uint32_t fc_output(const char *step, int volume)
{
    hle_step(fc_at(step));
    return (uint32_t)nkVaudioOutput(volume, s_fc_silence);
}

/* Sound of 2048 samples lasts 46 ms, and a release can be refused while it plays. Afterwards nobody holds the channel. */
static void fc_quiet(void)
{
    hle_step(fc_at("va-quiet"));
    (void)sceKernelDelayThread(120000);
    (void)nkVaudioRelease();
    hle_step(fc_at("va-quiet-src"));
    (void)sceAudioSRCChRelease();
    hle_step(fc_at("va-quiet-output2"));
    (void)sceAudioOutput2Release();
}

/* The least, the middle and the most of FC_ROUNDS times. */
static void fc_times(uint32_t *out, uint32_t *t)
{
    for (uint32_t i = 1; i < FC_ROUNDS; i++) {
        for (uint32_t j = i; j && t[j] < t[j - 1u]; j--) {
            const uint32_t more = t[j - 1u];
            t[j - 1u] = t[j];
            t[j] = more;
        }
    }
    out[0] = t[0];
    out[1] = t[FC_ROUNDS / 2u];
    out[2] = t[FC_ROUNDS - 1u];
}

static void fc_playing_row(void)
{
    uint32_t w[10], outputs[FC_ROUNDS], releases[FC_ROUNDS];
    w[9] = 0;
    for (uint32_t i = 0; i < FC_ROUNDS; i++) {
        fc_quiet();
        (void)fc_reserve("va-playing-reserve");
        /* One step for both calls: a write between them would take longer than the sound. */
        hle_step(fc_n("va-playing", i));
        const uint32_t from = sceKernelGetSystemTimeLow();
        const uint32_t played = (uint32_t)nkVaudioOutput(0x8000, s_fc_silence);
        const uint32_t to = sceKernelGetSystemTimeLow();
        const uint32_t released = (uint32_t)nkVaudioRelease();
        releases[i] = sceKernelGetSystemTimeLow() - to;
        outputs[i] = to - from;
        hle_step(fc_at("va-playing-later"));
        (void)sceKernelDelayThread(120000);
        const uint32_t later = (uint32_t)nkVaudioRelease();
        if (i == 0u) {
            w[0] = played;
            w[4] = released;
            w[8] = later;
        }
        w[9] += played == w[0] && released == w[4] && later == w[8];
    }
    fc_times(&w[1], outputs);
    fc_times(&w[5], releases);
    fc_row(w[4], w);
}

static void fc_vaudio_rows(void)
{
    uint32_t w[24];
    w[0] = fc_release("va-idle-release");
    w[1] = fc_output("va-idle-output", 0x8000);
    hle_step(fc_at("va-idle-src"));
    w[2] = (uint32_t)sceAudioSRCChRelease();
    hle_step(fc_at("va-idle-output2"));
    w[3] = (uint32_t)sceAudioOutput2Release();
    fc_row(w[0], w);

    fc_alc("va-alc-before", w);
    fc_row(w[0], w);
    w[0] = fc_reserve("va-alc-reserve");
    fc_alc("va-alc-held", &w[1]);
    fc_row(w[0], w);
    /* Each level follows its own output at once: a step's write in between could outlast the 23 ms of sound. */
    for (uint32_t i = 0; i < FC_COUNT(k_fc_modes); i++) {
        hle_step(fc_n("va-alc-playing", i));
        w[0] = (uint32_t)nkVaudioOutput(0x8000, s_fc_silence);
        w[1u + (i + 1u) % FC_COUNT(k_fc_modes)] = (uint32_t)nkVaudioAlc(k_fc_modes[i]);
    }
    fc_row(w[0], w);
    w[0] = fc_release("va-alc-release");
    fc_alc("va-alc-after", &w[1]);
    fc_row(w[0], w);

    fc_quiet();
    (void)fc_reserve("va-effect-reserve");
    for (uint32_t i = 0; i < 10u; i++) {
        hle_step(fc_n("va-effect", i));
        w[i] = (uint32_t)nkVaudioEffect(i < 8u ? (int)i - 1 : 1, i < 8u ? 0x8000 : i == 8u ? -1 : 0x8001);
    }
    hle_step(fc_at("va-effect-off"));
    (void)nkVaudioEffect(0, 0x8000);
    fc_quiet();
    fc_row(w[1], w);

    uint32_t *kept = &w[FC_COUNT(k_fc_samples)];
    *kept = 0;
    for (uint32_t i = 0; i < FC_COUNT(k_fc_samples); i++) {
        w[i] = fc_try("va-samples", i, k_fc_samples[i], 44100, 2, kept);
    }
    fc_row(w[0], w);
    kept = &w[FC_COUNT(k_fc_rates)];
    *kept = 0;
    for (uint32_t i = 0; i < FC_COUNT(k_fc_rates); i++) {
        w[i] = fc_try("va-rates", i, 1024, k_fc_rates[i], 2, kept);
    }
    fc_row(w[0], w);
    kept = &w[FC_COUNT(k_fc_formats)];
    *kept = 0;
    for (uint32_t i = 0; i < FC_COUNT(k_fc_formats); i++) {
        w[i] = fc_try("va-formats", i, 1024, 44100, k_fc_formats[i], kept);
    }
    fc_row(w[0], w);
    kept = &w[FC_COUNT(k_fc_order)];
    *kept = 0;
    for (uint32_t i = 0; i < FC_COUNT(k_fc_order); i++) {
        w[i] = fc_try("va-order", i, k_fc_order[i][0], k_fc_order[i][1], k_fc_order[i][2], kept);
    }
    fc_row(w[0], w);

    hle_arg_fill(w, 10u);
    for (uint32_t i = 0; i < 10u; i++) {
        hle_step(fc_n("va-output-reserve", i));
        if (nkVaudioReserve(k_fc_samples[i % 5u], 44100, i < 5u ? 2 : 1) == 0) {
            w[i] = fc_output("va-output", 0x8000);
        }
        fc_quiet();
    }
    fc_row(w[0], w);

    (void)fc_reserve("va-volume-reserve");
    for (uint32_t i = 0; i < FC_COUNT(k_fc_volumes); i++) {
        w[i] = fc_output(fc_n("va-volume", i), k_fc_volumes[i]);
    }
    fc_row(w[0], w);
    fc_playing_row();

    fc_quiet();
    w[0] = fc_reserve("va-held-reserve");
    w[1] = fc_reserve("va-held-again");
    hle_step(fc_at("va-held-src"));
    w[2] = (uint32_t)sceAudioSRCChReserve(1024, 44100, 2);
    hle_step(fc_at("va-held-output2"));
    w[3] = (uint32_t)sceAudioOutput2Reserve(1024);
    hle_step(fc_at("va-held-src-output"));
    w[4] = (uint32_t)sceAudioSRCOutputBlocking(0x8000, s_fc_silence);
    hle_step(fc_at("va-held-output2-output"));
    w[5] = (uint32_t)sceAudioOutput2OutputBlocking(0x8000, s_fc_silence);
    hle_step(fc_at("va-held-rest"));
    w[6] = (uint32_t)sceAudioOutput2GetRestSample();
    hle_step(fc_at("va-held-src-release"));
    (void)sceKernelDelayThread(60000);
    w[7] = (uint32_t)sceAudioSRCChRelease();
    hle_step(fc_at("va-held-output2-release"));
    w[8] = (uint32_t)sceAudioOutput2Release();
    w[9] = fc_release("va-held-release");
    fc_row(w[0], w);

    fc_quiet();
    hle_step(fc_at("va-src-reserve"));
    w[0] = (uint32_t)sceAudioSRCChReserve(1024, 44100, 2);
    w[1] = fc_reserve("va-src-vaudio");
    w[2] = fc_output("va-src-output", 0x8000);
    w[3] = fc_release("va-src-vaudio-release");
    hle_step(fc_at("va-src-release"));
    w[4] = (uint32_t)sceAudioSRCChRelease();
    w[5] = fc_release("va-src-vaudio-release-again");
    fc_row(w[1], w);

    fc_quiet();
    hle_step(fc_at("va-out2-reserve"));
    w[0] = (uint32_t)sceAudioOutput2Reserve(1024);
    w[1] = fc_reserve("va-out2-vaudio");
    w[2] = fc_output("va-out2-output", 0x8000);
    w[3] = fc_release("va-out2-vaudio-release");
    hle_step(fc_at("va-out2-release"));
    w[4] = (uint32_t)sceAudioOutput2Release();
    w[5] = fc_reserve("va-out2-vaudio-after");
    w[6] = fc_release("va-out2-vaudio-after-release");
    fc_row(w[1], w);
}

/* -1: the sound hardware may still read s_fc_silence. Nothing is unloaded then. */
static int fc_vaudio(void)
{
    uint32_t w[6];
    const uint32_t loaded = fc_load(0x305u);
    fc_load_row(loaded);
    w[0] = mv_linked((const void *)nkVaudioReserve, 0x03B6807Du);
    w[1] = mv_linked((const void *)nkVaudioRelease, 0x67585DFDu);
    w[2] = mv_linked((const void *)nkVaudioOutput, 0x8986295Eu);
    w[3] = mv_linked((const void *)nkVaudioAlc, 0xCBD4AC51u);
    w[4] = mv_linked((const void *)nkVaudioEffect, 0x346FBE94u);
    fc_row(w[0], w);
    const int linked = w[0] == 1u && w[1] == 1u && w[2] == 1u && w[3] == 1u && w[4] == 1u;
    if (linked) {
        fc_vaudio_rows();
    }
    fc_skip_to("va-unload");
    hle_arg_fill(w, 6u);
    int idle = 1;
    if (linked) {
        hle_step(fc_at("va-last-sound"));
        (void)sceKernelDelayThread(300000);
        w[0] = fc_release("va-last-release");
        hle_step(fc_at("va-last-src"));
        w[1] = (uint32_t)sceAudioSRCChRelease();
        hle_step(fc_at("va-last-output2"));
        w[2] = (uint32_t)sceAudioOutput2Release();
        w[3] = fc_reserve("va-last-reserve");
        w[4] = fc_release("va-last-reserve-release");
        idle = w[3] == 0u && w[4] == 0u;
    }
    if (idle && loaded == 0u) {
        w[5] = fc_unload(0x305u);
    }
    fc_row(w[5], w);
    return !idle ? -1 : linked && w[5] == 0u;
}

/* ---- sceNp ---- */

static const uint32_t k_fc_np[] = {0x100, 0x102, 0x103, 0x104, 0x106, 0x105, 0x400, 0x401};
static uint32_t s_fc_np_loaded;    /* a bit for each that is loaded */
static uint8_t s_fc_private[0x1000] __attribute__((aligned(64)));
/* PPSSPP caa91b54b535, Core/HLE/sceNp.cpp: one or two output pointers each. All get two. */
static const struct {
    int (*call)(void *first, void *second);
    uint32_t nid;
} k_fc_getters[] = {
    {nkNpRating, 0xBB069A87u}, {nkNpChat, 0x1D60AE4Bu}, {nkNpOnlineId, 0x4B5C71C8u}, {nkNpId, 0x633B5F71u},
    {nkNpProfile, 0x7E0864DFu}, {nkNpRegion, 0xA0BE3C4Bu}, {nkNpLanguages, 0xCDCC21D3u},
};

/* Whether a call wrote into s_fc_private. Nothing of what it wrote is kept. */
static uint32_t fc_changed(void)
{
    uint32_t changed = 0;
    for (uint32_t i = 0; i < sizeof(s_fc_private); i++) {
        changed |= s_fc_private[i] != 0xA5u;
    }
    memset(s_fc_private, 0, sizeof(s_fc_private));
    sceKernelDcacheWritebackInvalidateAll();
    return changed;
}

static void fc_get(const char *step)
{
    uint32_t w[8];
    hle_arg_fill(w, 7u);
    w[7] = 0;
    for (uint32_t i = 0; i < FC_COUNT(k_fc_getters); i++) {
        if (mv_linked((const void *)k_fc_getters[i].call, k_fc_getters[i].nid) != 1u) {
            continue;
        }
        memset(s_fc_private, 0xA5, sizeof(s_fc_private));
        hle_step(fc_n(step, i));
        w[i] = (uint32_t)k_fc_getters[i].call(s_fc_private, s_fc_private + 0x800);
        w[7] |= fc_changed() << i;
    }
    fc_row(w[0], w);
}

static int fc_np_linked(void)
{
    return mv_linked((const void *)nkNpInit, 0x857B47D3u) == 1u && mv_linked((const void *)nkNpTerm, 0x37E1E274u) == 1u;
}

static int fc_service_linked(void)
{
    return mv_linked((const void *)nkNpServiceInit, 0x0F8F5821u) == 1u &&
           mv_linked((const void *)nkNpServiceTerm, 0x00ACFAC3u) == 1u &&
           mv_linked((const void *)nkNpServiceMemory, 0x250488F9u) == 1u;
}

static uint32_t fc_np_init(const char *step)
{
    hle_step(fc_at(step));
    return (uint32_t)nkNpInit();
}

static uint32_t fc_np_term(const char *step)
{
    hle_step(fc_at(step));
    return (uint32_t)nkNpTerm();
}

static uint32_t fc_service_init(const char *step)
{
    hle_step(fc_at(step));
    return (uint32_t)nkNpServiceInit(0x20000, 0x4000, 0x30);
}

static uint32_t fc_service_term(const char *step)
{
    hle_step(fc_at(step));
    return (uint32_t)nkNpServiceTerm();
}

/* The Init and all that needs it. `net` is 1 after sceNetInit. 1 when both libraries are ended again. After a refused
   Init only sceNetTerm follows, and the rows between are SKIP. */
static int fc_np_pass(int net)
{
    uint32_t w[3];
    int ended = 1;
    w[0] = fc_np_init(net ? "np-net-init" : "np-init");
    fc_row(w[0], w);
    const int begun = w[0] == 0u;
    if (!begun && !net) {
        return 1;
    }
    if (begun) {
        fc_get(net ? "np-net-get" : "np-get");
    }
    if (begun && fc_service_linked()) {
        w[0] = fc_service_init(net ? "np-net-service" : "np-service");
        const int served = w[0] == 0u;
        memset(s_fc_private, 0xA5, sizeof(s_fc_private));
        hle_step(fc_at("np-service-memory"));
        w[1] = (uint32_t)nkNpServiceMemory(s_fc_private);
        w[2] = fc_changed();
        fc_row(w[0], w);
        fc_get(net ? "np-net-get-service" : "np-get-service");
        if (served) {
            w[0] = fc_service_term(net ? "np-net-service-term" : "np-service-term");
            ended = w[0] == 0u;
            fc_row(w[0], w);
        }
    }
    fc_skip_to(net ? "np-net-term" : "np-term");
    w[0] = HLE_SENTINEL;
    if (begun) {
        w[0] = fc_np_term(net ? "np-net-np-term" : "np-term");
        ended = ended && w[0] == 0u;
    }
    if (net) {
        hle_step(fc_at("np-net-term"));
        w[1] = (uint32_t)nkNetTerm();
        ended = ended && w[1] == 0u;
    }
    fc_row(w[0], w);
    return ended;
}

static void fc_np_load(uint32_t first, uint32_t end, uint32_t *w)
{
    for (uint32_t i = first; i < end; i++) {
        w[i - first] = fc_load(k_fc_np[i]);
        if (w[i - first] == 0u) {
            s_fc_np_loaded |= 1u << i;
        }
    }
}

/* In the order 0x401 to 0x100. 1 when nothing of it is left. */
static int fc_np_unload(int ended)
{
    uint32_t w[8];
    hle_arg_fill(w, 8u);
    hle_step(fc_at("np-settle"));
    (void)sceKernelDelayThread(200000);    /* a library's own thread may still be ending */
    for (uint32_t i = 0; ended && i < 8u; i++) {
        const uint32_t n = 7u - i;
        if (s_fc_np_loaded & (1u << n)) {
            w[i] = fc_unload(k_fc_np[n]);
            if (w[i] == 0u) {
                s_fc_np_loaded &= ~(1u << n);
            }
        }
    }
    fc_row(w[0], w);
    return s_fc_np_loaded == 0u;
}

static int fc_np(void)
{
    uint32_t w[6];
    fc_np_load(0u, 6u, w);
    fc_row(w[0], w);
    fc_np_load(6u, 7u, w);
    fc_load_row(w[0]);
    fc_np_load(7u, 8u, w);
    fc_load_row(w[0]);
    w[0] = mv_linked((const void *)nkNpInit, 0x857B47D3u);
    w[1] = mv_linked((const void *)nkNpServiceInit, 0x0F8F5821u);
    w[2] = mv_linked((const void *)nkNetInit, 0x39AF39A6u);
    w[3] = 0;
    for (uint32_t i = 0; i < FC_COUNT(k_fc_getters); i++) {
        w[3] |= (uint32_t)(mv_linked((const void *)k_fc_getters[i].call, k_fc_getters[i].nid) == 1u) << i;
    }
    fc_row(w[0], w);
    int ended = 1;
    if (fc_np_linked()) {
        ended = fc_np_pass(0);
        fc_skip_to("np-net");
        if (ended && mv_linked((const void *)nkNetInit, 0x39AF39A6u) == 1u &&
            mv_linked((const void *)nkNetTerm, 0x281928A9u) == 1u) {
            hle_step(fc_at("np-net"));
            w[0] = (uint32_t)nkNetInit(0x20000, 42, 0x1000, 42, 0x1000);
            const int net = w[0] == 0u;
            fc_row(w[0], w);
            if (net) {
                ended = fc_np_pass(1);
            }
        }
    }
    fc_skip_to("np-unload");
    return fc_np_unload(ended);
}

/* ---- scePauth ---- */

static const uint32_t k_fc_modules[] = {0x300, 0x301, 0x302, 0x303, 0x304, 0x306, 0x307, 0x500};
static const int k_fc_lengths[] = {0x160, 0x150, 0x1000, 16, 1, 0};
static uint8_t s_fc_zeros[0x1100] __attribute__((aligned(64)));
static uint8_t s_fc_work[0x200] __attribute__((aligned(64)));
static uint32_t s_fc_pauth[19];

static uint32_t fc_not_zero(const uint8_t *bytes, uint32_t count)
{
    uint32_t any = 0;
    for (uint32_t i = 0; i < count; i++) {
        any |= bytes[i];
    }
    return any != 0u;
}

/* Once, while a module that exports it is loaded. PPSSPP caa91b54b535, Core/HLE/scePauth.cpp, has the four arguments. */
static void fc_pauth_ask(void)
{
    static uint32_t length;
    if (s_fc_pauth[0] || fc_pauth_linked() != 1u) {
        return;
    }
    for (uint32_t i = 0; i < FC_COUNT(k_fc_lengths); i++) {
        uint32_t *w = &s_fc_pauth[1u + i * 3u];
        const uint32_t n = (uint32_t)k_fc_lengths[i];
        memset(s_fc_zeros, 0, sizeof(s_fc_zeros));
        memset(s_fc_work, 0, sizeof(s_fc_work));
        length = HLE_SENTINEL;
        hle_step(fc_n("pauth-call", i));
        w[0] = (uint32_t)nkPauth(s_fc_zeros, (int)n, &length, s_fc_work);
        w[1] = length;
        w[2] = fc_not_zero(s_fc_zeros, n) | fc_not_zero(s_fc_zeros + n, sizeof(s_fc_zeros) - n) << 1 |
               fc_not_zero(s_fc_work, sizeof(s_fc_work)) << 2;
        s_fc_pauth[0]++;
    }
}

static int fc_pauth_group(void)
{
    static const char *const file = "flash0:/kd/pauth.prx";
    static SceIoStat st;
    uint32_t w[24];
    int clean = 1;
    hle_arg_fill(s_fc_pauth, 19u);
    s_fc_pauth[0] = 0;

    /* All that is loaded: nothing counts as seen. */
    s_fc_seen_count = 0;
    s_fc_hits[0] = s_fc_hits[1] = 0;
    w[0] = fc_new(NULL);
    w[1] = s_fc_hits[0];
    w[2] = s_fc_hits[1];
    w[3] = fc_pauth_linked();
    memset(&st, 0, sizeof(st));
    hle_step(fc_at("pauth-stat"));
    w[4] = (uint32_t)sceIoGetstat(file, &st);
    w[5] = (uint32_t)st.st_size;
    hle_step(fc_at("pauth-stat-font"));
    w[6] = (uint32_t)sceIoGetstat("flash0:/font/ltn0.pgf", &st);
    fc_row(w[1], w);
    fc_pauth_ask();

    for (uint32_t i = 0; i < FC_COUNT(k_fc_modules); i++) {
        s_fc_hits[0] = 0;
        w[i * 3u] = fc_load(k_fc_modules[i]);
        (void)fc_new(NULL);
        w[i * 3u + 1u] = fc_pauth_linked();
        w[i * 3u + 2u] = s_fc_hits[0];
        fc_pauth_ask();
        /* 0x300 stays: the other sound and movie modules need it. */
        if (i && w[i * 3u] == 0u && fc_unload(k_fc_modules[i]) != 0u) {
            clean = 0;
        }
    }
    if (w[0] == 0u && fc_unload(k_fc_modules[0]) != 0u) {
        clean = 0;
    }
    fc_row(w[2], w);

    /* A game could load the firmware's file by its path. The PSP says whether it may. */
    fc_remember();
    hle_step(fc_at("pauth-file"));
    const SceUID module = sceKernelLoadModule(file, 0, NULL);
    s_fc_hits[0] = 0;
    fc_load_row((uint32_t)module);
    hle_arg_fill(w, 3u);
    int started = 0;
    if (module >= 0) {
        int status = 0;
        hle_step(fc_at("pauth-start"));
        w[0] = (uint32_t)sceKernelStartModule(module, 0, NULL, &status, NULL);
        started = (int)w[0] >= 0;
    }
    w[1] = fc_pauth_linked();
    w[2] = s_fc_hits[0];
    fc_row(w[0], w);
    if (started) {
        fc_pauth_ask();
    }
    fc_row(s_fc_pauth[0], s_fc_pauth);
    hle_arg_fill(w, 2u);
    if (started) {
        int status = 0;
        hle_step(fc_at("pauth-stop"));
        w[0] = (uint32_t)sceKernelStopModule(module, 0, NULL, &status, NULL);
    }
    if (module >= 0) {
        hle_step(fc_at("pauth-unload"));
        w[1] = (uint32_t)sceKernelUnloadModule(module);
        clean = clean && (int)w[1] >= 0;
    }
    fc_row(w[1], w);
    return clean;
}

/* ---- sceUsb ---- */

#define FC_NO_DRIVER "NKNoSuchDriver"
#define FC_PSPLINK_DRIVER "USBHostFSDriver"
static const char *const k_fc_drivers[] = {"USBBusDriver", FC_PSPLINK_DRIVER, "USBStor_Driver", FC_NO_DRIVER, ""};
/* The number whose module brings it, and its name. */
static const struct {
    int module;
    const char *name;
} k_fc_accessories[] = {
    {2, "USBAccBaseDriver"}, {3, "USBMicDriver"}, {4, "USBCamDriver"}, {4, "USBCamMicDriver"}, {5, "USBGpsDriver"},
};

static uint32_t fc_usb_driver(const char *name)
{
    hle_step(fc_at("usb-driver-state"));
    return (uint32_t)nkUsbDriverState(name);
}

static uint32_t fc_usb_state(void)
{
    hle_step(fc_at("usb-get-state"));
    return (uint32_t)nkUsbState();
}

static uint32_t fc_usb_load(const char *step, int module)
{
    hle_step(fc_at(step));
    return (uint32_t)sceUtilityLoadUsbModule(module);
}

static uint32_t fc_usb_unload(int module)
{
    hle_step(fc_n("usb-unload", (uint32_t)module));
    return (uint32_t)sceUtilityUnloadUsbModule(module);
}

static int fc_usb(void)
{
    static const char *const steps[] = {"usb-mod-1", "usb-mod-2", "usb-mod-3", "usb-mod-4", "usb-mod-5"};
    static const int refused[] = {2, 0, 6, -1};
    uint32_t w[7], drivers[5], unloads[6], more[4];
    hle_arg_fill(drivers, 5u);
    hle_arg_fill(unloads, 6u);
    hle_arg_fill(more, 4u);
    const int linked = mv_linked((const void *)nkUsbStart, 0xAE5DE6AFu) == 1u &&
                       mv_linked((const void *)nkUsbStop, 0xC2464FA0u) == 1u &&
                       mv_linked((const void *)nkUsbDriverState, 0x112CC951u) == 1u &&
                       mv_linked((const void *)nkUsbState, 0xC21645A4u) == 1u;
    if (linked) {
        w[0] = mv_linked((const void *)nkUsbState, 0xC21645A4u);
        w[1] = fc_usb_state();
        for (uint32_t i = 0; i < 5u; i++) {
            w[2u + i] = fc_usb_driver(k_fc_drivers[i]);
        }
        fc_row(w[1], w);
        hle_step(fc_at("usb-start-invented"));
        w[0] = (uint32_t)nkUsbStart(FC_NO_DRIVER, 0, NULL);
        hle_step(fc_at("usb-stop-invented"));
        w[1] = (uint32_t)nkUsbStop(FC_NO_DRIVER, 0, NULL);
        w[2] = fc_usb_driver(FC_NO_DRIVER);
        w[3] = fc_usb_state();
        w[4] = fc_usb_driver(FC_PSPLINK_DRIVER);
        fc_row(w[0], w);
    }
    fc_skip_to("usb-mod-1");

    int clean = 1, base = 0;
    for (int n = 1; n <= 5; n++) {
        fc_remember();
        const uint32_t rc = fc_usb_load(steps[n - 1], n);
        fc_load_row(rc);
        for (uint32_t i = 0; linked && i < 5u; i++) {
            if (k_fc_accessories[i].module == n) {
                drivers[i] = fc_usb_driver(k_fc_accessories[i].name);
            }
        }
        if (n == 2) {
            base = rc == 0u;    /* stays for 3, 4 and 5 */
        } else if (rc == 0u) {
            uint32_t *slot = &unloads[n == 1 ? 0 : n - 2];
            *slot = fc_usb_unload(n);
            clean = clean && *slot == 0u;
        }
    }
    if (linked) {
        fc_row(drivers[0], drivers);
    }
    fc_skip_to("usb-refused");
    for (uint32_t i = 0; i < 4u; i++) {
        more[i] = fc_usb_load(fc_n("usb-refused", i), refused[i]);
        if (more[i] == 0u && !(i == 0u && base)) {
            clean = clean && fc_usb_unload(refused[i]) == 0u;
        }
    }
    fc_row(more[0], more);
    if (base) {
        unloads[4] = fc_usb_unload(2);
        clean = clean && unloads[4] == 0u;
        unloads[5] = fc_usb_unload(2);
    }
    fc_row(unloads[0], unloads);
    if (linked) {
        w[0] = fc_usb_state();
        w[1] = fc_usb_driver(FC_PSPLINK_DRIVER);
        fc_row(w[0], w);
    }
    fc_skip_to("late-load");
    return clean && linked;
}

/* ---- sceNp in the wrong order ---- */

static int fc_late(void)
{
    uint32_t w[8];
    int ended = 1;
    if (s_fc_np_loaded) {    /* a library of the first group is still there, so this would not be a fresh one */
        return 0;
    }
    fc_np_load(0u, 8u, w);
    fc_row(w[6], w);
    if (fc_np_linked()) {
        fc_get("late-get");
        if (fc_service_linked()) {
            w[0] = fc_service_init("late-service");
            w[1] = fc_service_term("late-service-term");
            w[2] = fc_service_term("late-service-term-again");
            ended = w[0] != 0u || w[1] == 0u;
            fc_row(w[0], w);
        }
        fc_skip_to("late-init");
        w[0] = fc_np_term("late-term-first");
        w[1] = fc_np_init("late-init");
        w[2] = fc_np_init("late-init-again");
        w[3] = fc_np_term("late-term");
        w[4] = fc_np_term("late-term-again");
        ended = ended && ((w[1] != 0u && w[2] != 0u) || w[3] == 0u);
        fc_row(w[1], w);
        fc_get("late-get-after");
    }
    fc_skip_to("late-unload");
    return fc_np_unload(ended);
}

/* ---- the run ---- */

static struct {
    int (*group)(void);
    volatile int answer;
} s_fc_part;

static int fc_worker(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    s_fc_part.answer = s_fc_part.group();
    return 0;
}

/* A group's answer, or 0 when its thread could not be made. The wait leaves the rest of its time in s_left. */
static int fc_within_time(int (*group)(void))
{
    static SceUInt s_left = FC_LIMIT_US;
    const SceUID worker = sceKernelCreateThread("nk-first-calls", fc_worker, 0x28, 0x10000, THREAD_ATTR_USER, NULL);
    if (worker < 0) {
        return 0;
    }
    s_fc_part.group = group;
    s_fc_part.answer = 0;
    if (sceKernelStartThread(worker, 0, NULL) < 0) {
        (void)sceKernelDeleteThread(worker);
        return 0;
    }
    if (sceKernelWaitThreadEnd(worker, &s_left) < 0) {
        hle_need_restart(HLE_STEP_LINE("worker-timeout") HLE_STEP_LINE("restart-needed"));
        return 0;
    }
    return sceKernelDeleteThread(worker) < 0 ? 0 : s_fc_part.answer;
}

/* No row after a restart is needed. A group that leaves a module loaded fails the run; the next one still starts. */
static int hle_run(void)
{
    static int (*const groups[])(void) = {fc_control, fc_vaudio, fc_np, fc_pauth_group, fc_usb, fc_late};
    int ok = 1;
    for (uint32_t i = 0; i < FC_COUNT(groups); i++) {
        const int answer = fc_within_time(groups[i]);
        if (answer < 0) {
            hle_need_restart(HLE_STEP_LINE("sound-not-ended") HLE_STEP_LINE("restart-needed"));
        }
        if (s_hle_restart_needed) {
            return 0;
        }
        ok = ok && answer == 1;
    }
    hle_arg_skip_to(k_fc_rows, FC_COUNT(k_fc_rows));
    return ok;
}

#endif /* HLE_CASE_FIRST_CALLS */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_NET_TEARDOWN

/* #5679, #4323: how the offline network libraries end. LittleBigPlanet (UCUS98744) leaves its online part without
   sceNetInetTerm and unloads the modules; the runtime stops there by name. Nothing connects, scans, creates or opens a
   socket: the build can't link such a call (Makefile gate). It works with the WLAN switch in either position.

   Most rows are scripts: one letter is one step and one word, in k_nt_scripts. Each script starts with both modules
   unloaded and ends by unloading them, so no row inherits the libraries of the one before. All parts share one deadline.
   A worker that is late is never ended: main says that a restart is needed, and the worker sleeps for good before its
   next call (nt_at). The same when a module stays loaded or a library's thread is still there after a row.

   Letters (the step names are in k_nt_ops):
     c i  sceUtilityLoadNetModule of COMMON, of INET           C I  sceUtilityUnloadNetModule of COMMON, of INET
     N    sceNetInit(0x20000, 42, 0x1000, 42, 0x1000)          n    sceNetTerm
     E    sceNetInetInit                                       e    sceNetInetTerm
     R    sceNetResolverInit                                   r    sceNetResolverTerm
     A    sceNetApctlInit(0x1600, 0x30)                        a    sceNetApctlTerm
     s S  sceNetApctlGetState: its answer, then the state it wrote
     d D  sceNetGetLocalEtherAddr: its answer, then 1 when the address isn't all zero. The address itself is cleared.
     L    linked stubs of sceNetInit 1, sceNetInetInit 2, sceNetResolverInit 4, sceNetApctlInit 8
     t    200 ms later: threads that were not there before the first load, user mode in bits 0-7, others from bit 8
     m    bytes of user memory that are missing since the row began
   A word is HLE_SENTINEL when its call was not made: its module is not loaded, its stub is not linked, or, for an Init,
   the library is still initialised (no Term and no unload has answered 0 since). A row's result is the number of them.

   Rows:
   - control (11): this worker is in the thread list; a thread made with a stack of 0x10000; new threads with it, and after
     its deletion; memory missing with it, and after it; LoadNetModule of 0 and 99, UnloadNetModule of COMMON and INET, which
     aren't loaded: all four must be refused; the stub of sceNetInit before any load. FAIL, and nothing after it, when
     the counters don't count or one of the four answers 0.
   - sdk (3): the SDK version before, the answer to declaring 6.06 (0x06060010), the version after. It ends with the program.
   - switch-begin, switch-end (2): sceWlanGetSwitchState, sceWlanDevIsPowerOn.
   - refused-pools (11), callout-priority (18), netintr-priority (18), two-wrong (14), small-pools (15): the load of
     COMMON; sceNetInit for each entry of the table, each that answers 0 ended again at once; how many of those Terms
     were refused; the unload; t; m.
   - threads-1, threads-2 (24): the new threads at the first t of row chain, four in each row: 16 bytes of the name, the
     first priority, the stack size. The result is how many there are.
   - the scripts.

   Two runs have to agree in every word. No word is a time, a handle or an address: m is a difference, and the
   sizes of the modules and pools are the same on every boot. switch-begin and switch-end say where the switch was, so
   two runs count as a pair only with the same position. The modules are loaded under ARK, which hooks sceUtility. */

#include <pspwlan.h>

__asm__(MV_LIBRARY_AS("nk_sysmem", "SysMemUserForUser", "0x40000000")
        MV_STUB("nk_sysmem", 0xFC114573, nkSdkVersion)
        MV_STUB("nk_sysmem", 0x358CA1BB, nkSdkDeclare606) ".text\n");
__asm__(MV_LIBRARY("nk_net", "sceNet")
        MV_STUB("nk_net", 0x39AF39A6, nkNetInit)
        MV_STUB("nk_net", 0x281928A9, nkNetTerm)
        MV_STUB("nk_net", 0x0BF0A3AE, nkNetAddress) ".text\n");
__asm__(MV_LIBRARY("nk_inet", "sceNetInet")
        MV_STUB("nk_inet", 0x17943399, nkInetInit)
        MV_STUB("nk_inet", 0xA9ED66B9, nkInetTerm) ".text\n");
__asm__(MV_LIBRARY("nk_resolver", "sceNetResolver")
        MV_STUB("nk_resolver", 0xF3370E61, nkResolverInit)
        MV_STUB("nk_resolver", 0x6138194A, nkResolverTerm) ".text\n");
__asm__(MV_LIBRARY("nk_apctl", "sceNetApctl")
        MV_STUB("nk_apctl", 0xE2F91F9B, nkApctlInit)
        MV_STUB("nk_apctl", 0xB3EDD0EC, nkApctlTerm)
        MV_STUB("nk_apctl", 0x5DEAC81B, nkApctlState) ".text\n");
int nkSdkVersion(void);
int nkSdkDeclare606(int version);
int nkNetInit(int pool, int callout_priority, int callout_stack, int netintr_priority, int netintr_stack);
int nkNetTerm(void);
int nkNetAddress(void *address);
int nkInetInit(void);
int nkInetTerm(void);
int nkResolverInit(void);
int nkResolverTerm(void);
int nkApctlInit(int stack, int priority);
int nkApctlTerm(void);
int nkApctlState(int *state);
/* psputility_netmodules.h. */
int sceUtilityLoadNetModule(int module);
int sceUtilityUnloadNetModule(int module);

#define NT_LIMIT_US 200000000u    /* for all parts together */
#define NT_THREADS 64
#define NT_COMMON 1               /* sceUtility's numbers */
#define NT_INET 3
#define NT_COUNT(a) ((uint32_t)(sizeof(a) / sizeof((a)[0])))

static const HleArgRow k_nt_rows[] = {
    {"control", 11u}, {"sdk", 3u}, {"switch-begin", 2u},
    {"refused-pools", 11u}, {"callout-priority", 18u}, {"netintr-priority", 18u}, {"two-wrong", 14u},
    {"load-order", 14u}, {"before-init", 23u}, {"chain", 24u}, {"threads-1", 24u}, {"threads-2", 24u},
    {"second-chain", 24u}, {"small-pools", 15u},
    {"inet-under-resolver", 21u}, {"inet-under-apctl", 23u}, {"net-under-inet", 19u}, {"net-under-resolver", 21u},
    {"net-under-apctl", 23u}, {"net-first", 24u},
    {"game-cancel", 20u}, {"game-again", 16u}, {"unload-inet", 17u}, {"unload-inet-full", 23u}, {"unload-both", 19u},
    {"unload-both-again", 16u}, {"unload-common", 20u}, {"unload-common-again", 16u},
    {"switch-end", 2u},
};

/* game-cancel is LittleBigPlanet's way out: no sceNetInetTerm, and sceNetTerm and both unloads while it still runs. */
static const struct {
    const char *name, *script;
} k_nt_scripts[] = {
    {"load-order", "iciciLCLICICtm"},
    {"before-init", "cidDsSarennNERAarenICtm"},
    {"chain", "ciNERAdDsStmaarreennICtm"},
    {"second-chain", "ciNERAarenNERAsSarenICtm"},
    {"inet-under-resolver", "ciNERerenNERAarenICtm"},
    {"inet-under-apctl", "ciNEAesSaenNERAarenICtm"},
    {"net-under-inet", "ciNEnenNERAarenICtm"},
    {"net-under-resolver", "ciNERnrenNERAarenICtm"},
    {"net-under-apctl", "ciNEAnsSaenNERAarenICtm"},
    {"net-first", "ciNERAnerasSNERAarenICtm"},
    {"game-cancel", "ciNERAarntICLteICLtm"},
    {"game-again", "ciNERAsSarenICtm"},
    {"unload-inet", "ciNEILtiEsSenICtm"},
    {"unload-inet-full", "ciNERAILtiERAsSarenICtm"},
    {"unload-both", "ciNERAICLtarenICLtm"},
    {"unload-both-again", "ciNERAsSarenICtm"},
    {"unload-common", "ciNERACLtcsSarenICtm"},
    {"unload-common-again", "ciNERAsSarenICtm"},
};

static uint32_t nt_link(const void *function, uint32_t nid) { return mv_linked(function, nid) == 1u; }

/* Letter, step name, the module its library is in, its stub, and the library's bit in s_nt_up. */
static const struct {
    char op;
    const char *name;
    int module;
    const void *stub;
    uint32_t nid, up;
} k_nt_ops[] = {
    {'c', "load-common", 0, NULL, 0u, 0u}, {'i', "load-inet", 0, NULL, 0u, 0u},
    {'C', "unload-common", 0, NULL, 0u, 0u}, {'I', "unload-inet", 0, NULL, 0u, 0u},
    {'N', "init-net", NT_COMMON, (const void *)nkNetInit, 0x39AF39A6u, 1u},
    {'E', "init-inet", NT_INET, (const void *)nkInetInit, 0x17943399u, 2u},
    {'R', "init-resolver", NT_INET, (const void *)nkResolverInit, 0xF3370E61u, 4u},
    {'A', "init-apctl", NT_INET, (const void *)nkApctlInit, 0xE2F91F9Bu, 8u},
    {'n', "term-net", NT_COMMON, (const void *)nkNetTerm, 0x281928A9u, 1u},
    {'e', "term-inet", NT_INET, (const void *)nkInetTerm, 0xA9ED66B9u, 2u},
    {'r', "term-resolver", NT_INET, (const void *)nkResolverTerm, 0x6138194Au, 4u},
    {'a', "term-apctl", NT_INET, (const void *)nkApctlTerm, 0xB3EDD0ECu, 8u},
    {'s', "state", NT_INET, (const void *)nkApctlState, 0x5DEAC81Bu, 0u},
    {'S', NULL, 0, NULL, 0u, 0u},
    {'d', "address", NT_COMMON, (const void *)nkNetAddress, 0x0BF0A3AEu, 0u},
    {'D', NULL, 0, NULL, 0u, 0u},
    {'L', "linked", 0, NULL, 0u, 0u}, {'t', "threads", 0, NULL, 0u, 0u}, {'m', "memory", 0, NULL, 0u, 0u},
};

static uint32_t s_nt_loaded;              /* a bit for each module number that is loaded */
static uint32_t s_nt_up;                  /* the libraries that are initialised, as far as their answers tell */
static uint32_t s_nt_memory;              /* free user memory when the row began */
static SceUID s_nt_before[NT_THREADS];    /* the threads before the first load */
static int s_nt_before_count;
static uint32_t s_nt_threads[8][6];       /* of row chain */
static uint32_t s_nt_threads_seen;
static int s_nt_keep_threads;

/* Every call and every row of a worker passes here. A late worker starts nothing new. */
static const char *nt_at(const char *step)
{
    for (; s_hle_restart_needed;) {
        sceKernelSleepThread();
    }
    return step;
}

static void nt_row(uint32_t result, const uint32_t *w)
{
    (void)nt_at("");
    hle_arg_row(k_nt_rows, result, w);
}

static uint32_t nt_missing(void) { return s_nt_memory - (uint32_t)sceKernelTotalFreeMemSize(); }

static int nt_list(SceUID *ids)
{
    int count = -1;
    const int rc = sceKernelGetThreadmanIdList(SCE_KERNEL_TMID_Thread, ids, NT_THREADS, &count);
    return rc < 0 || count < 0 || count > NT_THREADS ? -1 : count;
}

/* The threads that are new since s_nt_before, without the caller. HLE_SENTINEL without a list. */
static uint32_t nt_new_threads(void)
{
    static SceUID ids[NT_THREADS];
    static SceKernelThreadInfo info;
    uint32_t user = 0, other = 0;
    const int count = nt_list(ids);
    if (count < 0) {
        return HLE_SENTINEL;
    }
    for (int i = 0; i < count; i++) {
        int known = ids[i] == sceKernelGetThreadId();
        for (int j = 0; j < s_nt_before_count; j++) {
            known |= ids[i] == s_nt_before[j];
        }
        if (known) {
            continue;
        }
        memset(&info, 0, sizeof(info));
        info.size = sizeof(info);
        if (sceKernelReferThreadStatus(ids[i], &info) < 0) {
            other++;    /* still listed, so still counted */
            continue;
        }
        if (s_nt_keep_threads && user + other < 8u) {
            uint32_t *out = s_nt_threads[user + other];
            memcpy(out, info.name, 16u);
            out[4] = (uint32_t)info.initPriority;
            out[5] = (uint32_t)info.stackSize;
        }
        if (info.attr & THREAD_ATTR_USER) {
            user++;
        } else {
            other++;
        }
    }
    if (s_nt_keep_threads) {
        s_nt_keep_threads = 0;
        s_nt_threads_seen = user + other;
    }
    return user | other << 8;
}

static uint32_t nt_threads(const char *step)
{
    hle_step(nt_at(step));
    (void)sceKernelDelayThread(200000);    /* a library's own thread may still be ending */
    return nt_new_threads();
}

static uint32_t nt_load(const char *step, int module)
{
    hle_step(nt_at(step));
    const uint32_t rc = (uint32_t)sceUtilityLoadNetModule(module);
    if (rc == 0u) {
        s_nt_loaded |= 1u << module;
    }
    return rc;
}

static uint32_t nt_unload(const char *step, int module)
{
    hle_step(nt_at(step));
    const uint32_t rc = (uint32_t)sceUtilityUnloadNetModule(module);
    if (rc == 0u) {
        s_nt_loaded &= ~(1u << module);
        s_nt_up &= module == NT_COMMON ? ~1u : 1u;
    }
    return rc;
}

/* 1 when both modules are gone and no thread of theirs is left. Otherwise a library may still run. */
static int nt_clean(void)
{
    if (s_nt_loaded) {
        return 0;
    }
    for (int i = 0; i < 10; i++) {
        const uint32_t threads = nt_threads("clean");
        if (threads != HLE_SENTINEL && (threads & 0xFFu) == 0u) {
            return 1;
        }
    }
    return 0;
}

static uint32_t nt_call(char op, const char *step)
{
    static int state;
    static uint32_t given;
    static uint8_t address[16] __attribute__((aligned(16)));
    uint32_t rc;
    switch (op) {
    case 'c': return nt_load(step, NT_COMMON);
    case 'i': return nt_load(step, NT_INET);
    case 'C': return nt_unload(step, NT_COMMON);
    case 'I': return nt_unload(step, NT_INET);
    case 'N': return (uint32_t)nkNetInit(0x20000, 42, 0x1000, 42, 0x1000);
    case 'E': return (uint32_t)nkInetInit();
    case 'R': return (uint32_t)nkResolverInit();
    case 'A': return (uint32_t)nkApctlInit(0x1600, 0x30);
    case 'n': return (uint32_t)nkNetTerm();
    case 'e': return (uint32_t)nkInetTerm();
    case 'r': return (uint32_t)nkResolverTerm();
    case 'a': return (uint32_t)nkApctlTerm();
    case 's':
        state = (int)HLE_SENTINEL;
        return (uint32_t)nkApctlState(&state);
    case 'S': return (uint32_t)state;
    case 'd':
        memset(address, 0, sizeof(address));
        rc = (uint32_t)nkNetAddress(address);
        given = 0;
        for (uint32_t i = 0; i < sizeof(address); i++) {
            given |= address[i] != 0u;
        }
        memset(address, 0, sizeof(address));
        return rc;
    case 'D': return given;
    case 'L':
        return nt_link((const void *)nkNetInit, 0x39AF39A6u) | nt_link((const void *)nkInetInit, 0x17943399u) << 1 |
               nt_link((const void *)nkResolverInit, 0xF3370E61u) << 2 |
               nt_link((const void *)nkApctlInit, 0xE2F91F9Bu) << 3;
    case 't': return nt_threads(step);
    default: return nt_missing();
    }
}

static int nt_script(int index)
{
    static char step[64];
    const char *name = k_nt_scripts[index].name, *script = k_nt_scripts[index].script;
    uint32_t w[HLE_MAX_WORDS], not_made = 0;
    int made = 1;
    hle_arg_fill(w, HLE_MAX_WORDS);
    s_nt_memory = (uint32_t)sceKernelTotalFreeMemSize();
    s_nt_keep_threads = !strcmp(name, "chain");
    for (uint32_t i = 0; script[i] && i < HLE_MAX_WORDS; i++) {
        uint32_t k = 0;
        for (; k + 1u < NT_COUNT(k_nt_ops) && k_nt_ops[k].op != script[i]; k++) {
        }
        if (k_nt_ops[k].name) {    /* S and D belong to the call before them */
            const int init = k_nt_ops[k].up && script[i] < 'a';
            made = (!k_nt_ops[k].module || ((s_nt_loaded >> k_nt_ops[k].module & 1u) &&
                                             nt_link(k_nt_ops[k].stub, k_nt_ops[k].nid))) &&
                   !(init && (s_nt_up & k_nt_ops[k].up));
        }
        if (!made) {
            not_made++;
            continue;
        }
        if (k_nt_ops[k].name) {
            snprintf(step, sizeof(step), "%s-%u-%s", name, (unsigned)i, k_nt_ops[k].name);
        }
        if (k_nt_ops[k].module) {    /* the loads, unloads and t write their step themselves */
            hle_step(nt_at(step));
        }
        w[i] = nt_call(script[i], step);
        if (k_nt_ops[k].up && w[i] == 0u) {
            s_nt_up = script[i] < 'a' ? s_nt_up | k_nt_ops[k].up : s_nt_up & ~k_nt_ops[k].up;
        }
    }
    nt_row(not_made, w);
    if (!strcmp(name, "chain")) {
        for (uint32_t i = 0; i < 2u; i++) {
            nt_row(s_nt_threads_seen, &s_nt_threads[0][0] + i * 24u);
        }
    }
    return nt_clean();
}

/* ---- the arguments of sceNetInit ---- */

typedef struct NtArgs {
    int pool, callout_priority, callout_stack, netintr_priority, netintr_stack;
} NtArgs;

static const int k_nt_big[] = {0, -1, 0x7FFFFFFF, 0x10000000, 0x04000000, 0x02000000};
static const int k_nt_small[] = {0x10000, 0x8000, 0x4000, 0x2000, 0x1000, 0x800, 0x400, 0x100, 0x40, 1};
static const int k_nt_priorities[] = {-1, 0, 1, 7, 8, 0x0F, 0x10, 0x6F, 0x70, 0x77, 0x78, 0x7F, 0x80};
/* Two wrong at once show which is checked first; then a stack of 0 and of -1 for each thread. */
static const NtArgs k_nt_wrong[] = {
    {0, 0, 0x1000, 42, 0x1000}, {0, 42, 0x1000, 0, 0x1000}, {-1, 0, 0x1000, 42, 0x1000}, {-1, 42, 0x1000, 0, 0x1000},
    {0x20000, 0, -1, 42, 0x1000}, {0x20000, 42, 0, 42, 0x1000}, {0x20000, 42, 0x1000, 42, 0},
    {0x20000, 42, -1, 42, 0x1000}, {0x20000, 42, 0x1000, 42, -1},
};

static int nt_arguments(int kind)
{
    static const char *const names[] = {"refused-pools", "callout-priority", "netintr-priority", "two-wrong", "small-pools"};
    static const uint32_t counts[] = {NT_COUNT(k_nt_big), NT_COUNT(k_nt_priorities), NT_COUNT(k_nt_priorities),
                                      NT_COUNT(k_nt_wrong), NT_COUNT(k_nt_small)};
    static char step[64];
    const uint32_t count = counts[kind];
    uint32_t w[HLE_MAX_WORDS], not_made = count;
    hle_arg_fill(w, HLE_MAX_WORDS);
    s_nt_memory = (uint32_t)sceKernelTotalFreeMemSize();
    w[0] = nt_load("arguments-load-common", NT_COMMON);
    w[count + 1u] = 0;
    if (w[0] == 0u && nt_link((const void *)nkNetInit, 0x39AF39A6u) && nt_link((const void *)nkNetTerm, 0x281928A9u)) {
        /* After a refused Term the next Init would not find an ended library: the rest stays unasked. */
        for (uint32_t i = 0; i < count && w[count + 1u] == 0u; i++) {
            NtArgs a = {0x20000, 42, 0x1000, 42, 0x1000};
            if (kind == 0) a.pool = k_nt_big[i];
            if (kind == 1) a.callout_priority = k_nt_priorities[i];
            if (kind == 2) a.netintr_priority = k_nt_priorities[i];
            if (kind == 3) a = k_nt_wrong[i];
            if (kind == 4) a.pool = k_nt_small[i];
            snprintf(step, sizeof(step), "%s-%u", names[kind], (unsigned)i);
            hle_step(nt_at(step));
            w[i + 1u] = (uint32_t)nkNetInit(a.pool, a.callout_priority, a.callout_stack, a.netintr_priority, a.netintr_stack);
            not_made--;
            if (w[i + 1u] == 0u) {
                hle_step(nt_at("arguments-term"));
                w[count + 1u] += nkNetTerm() != 0;
            }
        }
    }
    if (w[0] == 0u) {
        w[count + 2u] = nt_unload("arguments-unload-common", NT_COMMON);
    }
    w[count + 3u] = nt_threads("arguments-threads");
    w[count + 4u] = nt_missing();
    nt_row(not_made, w);
    return nt_clean();
}

/* ---- control, SDK version and WLAN switch ---- */

static int nt_idle(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    return 0;
}

static int nt_control(int unused)
{
    uint32_t w[11] = {0};
    (void)unused;
    hle_step(nt_at("control-list"));
    s_nt_before_count = nt_list(s_nt_before);
    for (int i = 0; i < s_nt_before_count; i++) {
        w[0] |= s_nt_before[i] == sceKernelGetThreadId();
    }
    s_nt_memory = (uint32_t)sceKernelTotalFreeMemSize();
    hle_step(nt_at("control-thread"));
    const SceUID thread = sceKernelCreateThread("nk-counted", nt_idle, 0x28, 0x10000, THREAD_ATTR_USER, NULL);
    w[1] = thread >= 0;
    w[2] = nt_new_threads();
    w[4] = nt_missing();
    if (thread >= 0) {
        (void)sceKernelDeleteThread(thread);
    }
    w[3] = nt_new_threads();
    w[5] = nt_missing();
    hle_step(nt_at("control-load-0"));
    w[6] = (uint32_t)sceUtilityLoadNetModule(0);
    hle_step(nt_at("control-load-99"));
    w[7] = (uint32_t)sceUtilityLoadNetModule(99);
    hle_step(nt_at("control-unload-common"));
    w[8] = (uint32_t)sceUtilityUnloadNetModule(NT_COMMON);
    hle_step(nt_at("control-unload-inet"));
    w[9] = (uint32_t)sceUtilityUnloadNetModule(NT_INET);
    w[10] = mv_linked((const void *)nkNetInit, 0x39AF39A6u);
    const int ok = w[0] == 1u && w[1] == 1u && w[2] == 1u && w[3] == 0u && w[4] >= 0x10000u && w[5] == 0u &&
                   w[6] != 0u && w[7] != 0u && w[8] != 0u && w[9] != 0u && w[10] != 1u;
    (void)nt_at("");
    s_arg_next++;
    hle_record("control", ok ? "PASS" : "FAIL", w[7], w, 11u);

    hle_step(nt_at("sdk-declare"));
    w[0] = (uint32_t)nkSdkVersion();
    w[1] = (uint32_t)nkSdkDeclare606(0x06060010);
    w[2] = (uint32_t)nkSdkVersion();
    nt_row(w[1], w);
    return ok;
}

static int nt_switch(int unused)
{
    uint32_t w[2];
    (void)unused;
    hle_step(nt_at("switch"));
    w[0] = (uint32_t)sceWlanGetSwitchState();
    w[1] = (uint32_t)sceWlanDevIsPowerOn();
    nt_row(w[0], w);
    return 1;
}

/* ---- the run ---- */

static struct {
    int (*part)(int);
    int arg;
    volatile int answer;
} s_nt_part;

static int nt_worker(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    s_nt_part.answer = s_nt_part.part(s_nt_part.arg);
    return 0;
}

/* A part's answer, or 0 when its thread could not be made. The wait leaves the rest of its time in s_left. */
static int nt_within_time(int (*part)(int), int arg)
{
    static SceUInt s_left = NT_LIMIT_US;
    const SceUID worker = sceKernelCreateThread("nk-net-teardown", nt_worker, 0x28, 0x8000, THREAD_ATTR_USER, NULL);
    if (worker < 0) {
        return 0;
    }
    s_nt_part.part = part;
    s_nt_part.arg = arg;
    s_nt_part.answer = 0;
    if (sceKernelStartThread(worker, 0, NULL) < 0) {
        (void)sceKernelDeleteThread(worker);
        return 0;
    }
    if (sceKernelWaitThreadEnd(worker, &s_left) < 0) {
        hle_need_restart(HLE_STEP_LINE("worker-timeout") HLE_STEP_LINE("restart-needed"));
        return 0;
    }
    return sceKernelDeleteThread(worker) < 0 ? 0 : s_nt_part.answer;
}

/* Refusals before any Init, the right order, the whole chain twice, Term in the wrong order, and last the unloads
   under a live library. The first part that leaves something behind ends the run, and the program stays loaded. */
static int hle_run(void)
{
    static const struct {
        int (*part)(int);
        int arg;
    } parts[] = {
        {nt_arguments, 0}, {nt_arguments, 1}, {nt_arguments, 2}, {nt_arguments, 3},
        {nt_script, 0}, {nt_script, 1}, {nt_script, 2}, {nt_script, 3}, {nt_arguments, 4},
        {nt_script, 4}, {nt_script, 5}, {nt_script, 6}, {nt_script, 7}, {nt_script, 8}, {nt_script, 9},
        {nt_script, 10}, {nt_script, 11}, {nt_script, 12}, {nt_script, 13}, {nt_script, 14}, {nt_script, 15},
        {nt_script, 16}, {nt_script, 17},
    };
    int ok = nt_within_time(nt_control, 0);
    if (ok) {
        ok = nt_within_time(nt_switch, 0);
    }
    for (uint32_t i = 0; ok && i < NT_COUNT(parts); i++) {
        ok = nt_within_time(parts[i].part, parts[i].arg);
        if (!ok && !s_hle_restart_needed) {
            hle_need_restart(HLE_STEP_LINE("library-may-run") HLE_STEP_LINE("restart-needed"));
        }
    }
    if (ok) {
        ok = nt_within_time(nt_switch, 0);
    }
    if (s_hle_restart_needed) {
        return 0;    /* no row after it: the run has failed */
    }
    hle_arg_skip_to(k_nt_rows, NT_COUNT(k_nt_rows));
    return ok;
}

#endif /* HLE_CASE_NET_TEARDOWN */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_DISC_STAT

/* #6331, #6326: what sceIoGetstat and sceIoDread write for a file and a folder of the game disc, beside the disc's own
   directory records; which forms of a path disc0: takes; seeks and reads over the ends; and what the UMD callback gets.
   It needs a game disc in the drive: without one, row drive says so and every other row is SKIP. It names only what
   every disc has. No byte of a file, no other name and no title is recorded; of the directory sectors only the place,
   size, date, flags and name length of those names. The program declares SDK 6.06 in row sdk.

   It writes one file of 16 bytes in a folder of its own on the Memory Stick and removes both; if the folder exists
   already, nothing in it is touched and row control is FAIL. The drive is ready again at the end. All parts share one
   deadline; a late worker is never ended and starts nothing new (ds_go), and the program then stays loaded.

   A word is HLE_SENTINEL when its call was not made or what it describes did not come. Rows:
   - drive (6): sceUmdCheckMedium; the drive's state; sceUmdActivate's answer, 1 when it was ready already; the time to
     READY in us; the state then; 1 when this program started the drive. The time may differ.
   - control (11): mkdir, open, write and close of the own file, sceIoGetstat of it, its size (16); sceIoGetstat of a missing
     name on ms0: and on disc0:, both of which must fail; of the font on flash0:, and of PARAM.SFO; mv_linked of
     sceUmdRegisterUMDCallBack (1: linked). FAIL, and nothing after it, when one of them is wrong. Word 1 is a handle.
   - sdk (3): the version before, the answer to declaring 0x06060010, the version after.
   - stat-... (24): result sceIoGetstat. Words 0-21 are the 88 bytes: mode, attributes, size (two words), then four words
     each for ctime, atime and mtime (year | month << 16, day | hour << 16, minute | second << 16, microsecond), then six
     private words. The buffer holds 0xCC before. Word 22: a bit for each word that the call wrote whole (a second call
     over 0x33 left the same). Word 23: bit 0 the 16 bytes behind are untouched, bit 1 the second call answered the same.
     stat-no-sdk is stat-sfo before the SDK version was declared. stat-own's dates are the time of the run and differ.
   - dread-... (24): the same words of sceIoDread's entry; result its answer, or HLE_SENTINEL when the name was not listed.
     Word 23: bit 0 as above, bit 1 a second listing had it at the same place, bit 2 bytes behind the name's end were
     written, bit 3 d_private (0 before: a PSP writes through it otherwise) is not 0, bit 4 the last word was written.
     dread-dot and dread-dotdot are "." and ".." of the disc's root. dread-own's dates differ.
   - lists (24): six words for each of disc0:/, disc0:/PSP_GAME, flash0:/font and the own folder: sceIoDopen (a handle), the
     answer that ended the list, one more sceIoDread, sceIoDclose, the places of "." and "..", counted from 1, 0 for none.
   - raw-... (5): the disc's own directory record through umd0:, result 1 when found: first sector, size, the date's bytes
     0-3 (years since 1900, month, day, hour), its bytes 4-6 (minute, second, GMT offset in quarters of an hour) with the
     flags on top, the length of the name. raw-root is the root's record in sector 16, raw-game-dot PSP_GAME's own ".".
   - dates (20): four words each for PARAM.SFO, UMD_DATA.BIN, SYSDIR, PSP_GAME and the root: which of ctime, atime and mtime
     (bits 0-2) equal the disc's record, for sceIoGetstat and for sceIoDread (the root: its ".");
     ctime and mtime less the record, in minutes.
   - path-N, relative-N (24): six forms of a path, k_ds_paths and k_ds_relative, four words each: sceIoGetstat; what it is
     (ds_what) and, from bit 8, the size that SEEK_END of the opened file finds: 1 PARAM.SFO's, 2 UMD_DATA.BIN's, 0x80 another;
     sceIoOpen; sceIoDopen. Result: the closes that failed. Descriptors are handles.
   - chdir (24): for each of k_ds_folders sceIoChdir, then sceIoGetstat of "PARAM.SFO": its error, or what it is.
   - chdir-thread (2): the same question from a new thread, without a chdir of its own; sceIoChdir back to the C library's folder.
   - seek-sfo-N, seek-umd-data-N (24): eight sceIoLseek of k_ds_seeks, each from place 8: its answer (two words), the place after.
     seek-raw (24): the same for umd0:, from sector 16. Result: the seeks back to the start place that failed.
   - seek32-... (24): twelve sceIoLseek32 of k_ds_seeks32, each from place 8: its answer, the place after.
   - read-... (18): six reads, each with its answer, the bytes it wrote and the place after: 16 bytes from 4 before the end;
     16 at the end; 0 at the end; 16 from place 8 after a refused seek; 2048 more than the file from its start; 0 at the start.
   - lbn (17): "disc0:/sce_lbn0x10_size0x800": sceIoGetstat, size, first private word (0xCCCCCCCC: not
     written), sceIoOpen, SEEK_END, SEEK_SET to 0x800 and 0x801; 0x1000 bytes from its start: answer, bytes written, place after, 1 when it is the disc's sector 16; then sceIoOpen
     of the same with decimal numbers, with size 0x10 and its SEEK_END, in capitals, without a size and far past the disc's end.
   - register (11): sceUmdUnRegisterUMDCallBack of a number that is no callback, sceUmdRegisterUMDCallBack(0) and a wait for
     state 0: all three must fail; the callback (a handle); its registration, and the time of that (once only: a
     remark, no range); the callbacks within half a second: how many, and the first one's count, event and argument (0x4E4B0001); the state.
   - activate-ready (15): three sceUmdActivate of a drive that is ready, five words each: answer, time, callbacks within half
     a second, the first one's event and time.
   - off-N, on-N (24): sceUmdDeactivate and then sceUmdActivate, nine times. Answer; time of the call; state right after it; time
     until the state lost or had READY; the wait's answer; callbacks; the first four, three words each: time, count, event;
     changes of the state, and the first two: time, state; the state at the end. off always looks once in a millisecond, in
     sceKernelDelayThreadCB. on does so in rounds 0-2, waits in sceUmdWaitDriveStatCB in rounds 3-5, and in
     sceUmdWaitDriveStatWithTimer, which runs no callback, in rounds 6-8. The program looks on for half a second after the last event.
   - off-times, on-times-look, on-times-cb, on-times-timer (9): least, middle and most of the call, the first callback and the
     wait for the state; of nine rounds for off, of three each for on.
   - drive-end (6): unregister, delete the callback, unregister once more, state, medium, what PARAM.SFO is (ds_what).

   Two runs have to agree in every word but the handles and times named above and, with two different discs, what belongs to
   the disc: sizes, places and dates. In the off and on rows the state right after the call, and how many changes a look
   sees, depend on times too. Times are in us. */

#include <pspumd.h>
#include <unistd.h>

__asm__(MV_LIBRARY_AS("nk_sysmem", "SysMemUserForUser", "0x40000000")
        MV_STUB("nk_sysmem", 0xFC114573, nkSdkVersion)
        MV_STUB("nk_sysmem", 0x358CA1BB, nkSdkDeclare606) ".text\n");
int nkSdkVersion(void);
int nkSdkDeclare606(int version);

#define DS_LIMIT_US 180000000u    /* for all parts together */
#define DS_WAIT_US 5000000u       /* for one change of the drive */
#define DS_QUIET_US 500000u
#define DS_STAT_WORDS 22u
#define DS_ENTRY_WORDS 88u        /* SceIoDirent: the stat, 256 bytes of name, d_private, one more word */
#define DS_PRIVATE 86u
#define DS_GUARD 4u
#define DS_LIST_MAX 64u
#define DS_SECTOR 2048u
#define DS_BUFFER 16384u
#define DS_OWN_DIR "ms0:/NKDSTAT"
#define DS_OWN DS_OWN_DIR "/A.BIN"
#define DS_FONT "flash0:/font/ltn0.pgf"
#define DS_SFO "disc0:/PSP_GAME/PARAM.SFO"
#define DS_ARGUMENT 0x4E4B0001u
#define DS_COUNT(a) ((uint32_t)(sizeof(a) / sizeof((a)[0])))

static const HleArgRow k_ds_rows[] = {
    {"drive", 6u}, {"control", 11u}, {"stat-no-sdk", 24u}, {"sdk", 3u},
    {"stat-sfo", 24u}, {"stat-umd-data", 24u}, {"stat-sysdir", 24u}, {"stat-game", 24u}, {"stat-root", 24u},
    {"stat-missing", 24u}, {"stat-font", 24u}, {"stat-own", 24u},
    {"dread-sfo", 24u}, {"dread-umd-data", 24u}, {"dread-sysdir", 24u}, {"dread-game", 24u}, {"dread-dot", 24u},
    {"dread-dotdot", 24u}, {"dread-font", 24u}, {"dread-own", 24u}, {"lists", 24u},
    {"raw-sfo", 5u}, {"raw-umd-data", 5u}, {"raw-sysdir", 5u}, {"raw-game", 5u}, {"raw-root", 5u}, {"raw-game-dot", 5u},
    {"dates", 20u},
    {"path-0", 24u}, {"path-1", 24u}, {"path-2", 24u}, {"path-3", 24u}, {"path-4", 24u}, {"path-5", 24u},
    {"chdir", 24u}, {"relative-0", 24u}, {"relative-1", 24u}, {"chdir-thread", 2u},
    {"seek-sfo-0", 24u}, {"seek-sfo-1", 24u}, {"seek32-sfo", 24u}, {"read-sfo", 18u},
    {"seek-umd-data-0", 24u}, {"seek-umd-data-1", 24u}, {"seek32-umd-data", 24u}, {"read-umd-data", 18u},
    {"seek-raw", 24u}, {"lbn", 17u},
    {"register", 11u}, {"activate-ready", 15u},
    {"off-0", 24u}, {"on-0", 24u}, {"off-1", 24u}, {"on-1", 24u}, {"off-2", 24u}, {"on-2", 24u},
    {"off-3", 24u}, {"on-3", 24u}, {"off-4", 24u}, {"on-4", 24u}, {"off-5", 24u}, {"on-5", 24u},
    {"off-6", 24u}, {"on-6", 24u}, {"off-7", 24u}, {"on-7", 24u}, {"off-8", 24u}, {"on-8", 24u},
    {"off-times", 9u}, {"on-times-look", 9u}, {"on-times-cb", 9u}, {"on-times-timer", 9u},
    {"drive-end", 6u},
};

/* The five names, in the order of the rows; ds_what answers a number of this list, counted from 1. */
enum { DS_IS_SFO, DS_IS_UMD_DATA, DS_IS_SYSDIR, DS_IS_GAME, DS_IS_ROOT, DS_NAMES };
static const char *const k_ds_names[DS_NAMES] = {
    DS_SFO, "disc0:/UMD_DATA.BIN", "disc0:/PSP_GAME/SYSDIR", "disc0:/PSP_GAME", "disc0:/",
};

static const char *const k_ds_paths[36] = {
    DS_SFO, "disc0:/psp_game/param.sfo", "disc0:/PSP_GAME/param.sfo",
    "disc0:/Psp_Game/PARAM.SFO", "DISC0:/PSP_GAME/PARAM.SFO", "disc0:PSP_GAME/PARAM.SFO",
    "disc0://PSP_GAME/PARAM.SFO", "disc0:/PSP_GAME//PARAM.SFO", "disc0:/PSP_GAME/PARAM.SFO/",
    "disc0:/PSP_GAME/", "disc0:/PSP_GAME//", "disc0:/./PSP_GAME/PARAM.SFO",
    "disc0:/PSP_GAME/./PARAM.SFO", "disc0:/PSP_GAME/SYSDIR/../PARAM.SFO", "disc0:/../PSP_GAME/PARAM.SFO",
    "disc0:/PSP_GAME/..", "disc0:/PSP_GAME/.", "disc0:/PSP_GAME/NKNOTHERE/../PARAM.SFO",
    "disc0:/PSP_GAME/PARAM.SFO;1", "disc0:/UMD_DATA.BIN;1", "disc0:/PSP_GAME;1",
    "disc0:/PSP_GAME/PARAM.SFO;2", "disc0:\\PSP_GAME\\PARAM.SFO", "disc0:/PSP_GAME\\PARAM.SFO",
    "disc0:/PSP_GAME/PARAM.SF", "disc0:/PSP_GAME/PARAM.SFO.", "disc0:/PSP_GAME/PARAM.SFO ",
    " disc0:/PSP_GAME/PARAM.SFO", "disc0:/", "disc0:",
    "disc0:/.", "disc0:/..", "umd0:/PSP_GAME/PARAM.SFO",
    "disc1:/PSP_GAME/PARAM.SFO", "disc00:/PSP_GAME/PARAM.SFO", "disc0:/NKNOTHERE.BIN",
};
/* Asked in disc0:/PSP_GAME. */
static const char *const k_ds_relative[12] = {
    "PARAM.SFO", "param.sfo", "./PARAM.SFO", "../UMD_DATA.BIN", "/UMD_DATA.BIN", "/PSP_GAME/PARAM.SFO",
    "SYSDIR/../PARAM.SFO", "SYSDIR", ".", "..", "disc0:PARAM.SFO", "\\PARAM.SFO",
};
/* One after the other, so a relative one starts where the last accepted one led. */
static const char *const k_ds_folders[12] = {
    "disc0:/PSP_GAME", "disc0:/", "PSP_GAME", "..", "disc0:/PSP_GAME/", "disc0:/NKNOTHERE",
    "disc0:/PSP_GAME/PARAM.SFO", "disc0:/psp_game", "SYSDIR", "../", "disc0:/PSP_GAME/SYSDIR/..", "disc0:",
};

typedef struct DsSeek {
    int whence;
    int sizes;        /* times the file's size, added to `offset` */
    SceOff offset;
} DsSeek;
static const DsSeek k_ds_seeks[16] = {
    {PSP_SEEK_SET, 0, -1}, {PSP_SEEK_SET, 1, 0}, {PSP_SEEK_SET, 1, 1}, {PSP_SEEK_SET, 0, 0x7FFFFFFFLL},
    {PSP_SEEK_SET, 0, 0x80000000LL}, {PSP_SEEK_SET, 0, 0xFFFFFFFFLL}, {PSP_SEEK_SET, 0, 0x100000000LL},
    {PSP_SEEK_SET, 0, 0x100000008LL},
    {PSP_SEEK_CUR, 0, -9}, {PSP_SEEK_CUR, 0, -8}, {PSP_SEEK_CUR, 0, 0x100000000LL}, {PSP_SEEK_END, 0, 0},
    {PSP_SEEK_END, 0, 1}, {PSP_SEEK_END, -1, 0}, {PSP_SEEK_END, -1, -1}, {3, 0, 0},
};
static const DsSeek k_ds_seeks32[12] = {
    {PSP_SEEK_SET, 0, -1}, {PSP_SEEK_SET, 1, 0}, {PSP_SEEK_SET, 1, 1}, {PSP_SEEK_SET, 0, 0x7FFFFFFFLL},
    {PSP_SEEK_SET, 0, -0x80000000LL}, {PSP_SEEK_CUR, 0, -9}, {PSP_SEEK_CUR, 0, -8}, {PSP_SEEK_END, 0, 0},
    {PSP_SEEK_END, 0, 1}, {PSP_SEEK_END, -1, 0}, {3, 0, 0}, {-1, 0, 0},
};
/* umd0: counts in sectors: 0x100000 of them are 2 GiB. */
static const DsSeek k_ds_seeks_raw[8] = {
    {PSP_SEEK_SET, 0, 0x100000}, {PSP_SEEK_SET, 0, 0x200000}, {PSP_SEEK_SET, 0, 0x100000000LL}, {PSP_SEEK_SET, 0, -1},
    {PSP_SEEK_CUR, 0, -17}, {PSP_SEEK_END, 0, 1}, {PSP_SEEK_END, 0, 0}, {3, 0, 0},
};

typedef struct DsEntry {
    const char *name;
    uint32_t place, rc;    /* counted from 1; 0: not listed */
    uint32_t w[24];
    uint32_t raw[DS_ENTRY_WORDS];
} DsEntry;

static uint32_t s_ds_stat[DS_NAMES][24];       /* the rows of the five names */
static uint32_t s_ds_listed[DS_NAMES][24];
static uint8_t s_ds_record[DS_NAMES][8];       /* date and flags of the disc's own record */
static uint32_t s_ds_found;                    /* a bit for each name whose record was found */
static uint8_t s_ds_buffer[2][DS_BUFFER] __attribute__((aligned(64)));
static char s_ds_folder[128];

/* Before every call and every row. A late worker starts nothing new. */
static void ds_go(void)
{
    for (; s_hle_restart_needed;) {
        sceKernelSleepThread();
    }
}

static void ds_step(const char *step)
{
    ds_go();
    hle_step(step);
    ds_go();
}

static void ds_row(uint32_t result, const uint32_t *w)
{
    ds_go();
    hle_arg_row(k_ds_rows, result, w);
}

/* ---- sceIoGetstat and sceIoDread ---- */

static uint32_t ds_fill(uint32_t pass) { return pass ? 0x33333333u : 0xCCCCCCCCu; }

/* 1 when the words behind a buffer still hold what the pass put there. */
static uint32_t ds_clean(const uint32_t *behind, uint32_t pass)
{
    uint32_t clean = 1;
    for (uint32_t i = 0; i < DS_GUARD; i++) {
        clean &= behind[i] == ds_fill(pass);
    }
    return clean;
}

/* Words 0-22 of a row: the first pass's stat, and a bit for each word that both passes left the same. */
static void ds_words(const uint32_t *first, const uint32_t *second, uint32_t *w)
{
    w[22] = 0;
    for (uint32_t i = 0; i < DS_STAT_WORDS; i++) {
        w[i] = first[i];
        w[22] |= (uint32_t)(first[i] == second[i]) << i;
    }
}

static uint32_t ds_stat(const char *path, uint32_t *w)
{
    static uint32_t s[2][DS_STAT_WORDS + DS_GUARD] __attribute__((aligned(64)));
    uint32_t rc[2];
    for (uint32_t pass = 0; pass < 2u; pass++) {
        memset(s[pass], pass ? 0x33 : 0xCC, sizeof(s[pass]));
        ds_go();
        rc[pass] = (uint32_t)sceIoGetstat(path, (SceIoStat *)(void *)s[pass]);
    }
    ds_words(s[0], s[1], w);
    w[23] = (ds_clean(s[0] + DS_STAT_WORDS, 0u) & ds_clean(s[1] + DS_STAT_WORDS, 1u)) | (uint32_t)(rc[0] == rc[1]) << 1;
    return rc[0];
}

/* 0: sceIoGetstat failed. 1-5: all 88 bytes are those of that name in k_ds_names. 0x80: something else. */
static uint32_t ds_what(uint32_t rc, const uint32_t *w)
{
    if ((int)rc < 0) {
        return 0u;
    }
    for (uint32_t i = 0; i < DS_NAMES; i++) {
        if (memcmp(w, s_ds_stat[i], DS_STAT_WORDS * sizeof(*w)) == 0) {
            return i + 1u;
        }
    }
    return 0x80u;
}

static void ds_entry(DsEntry *e, const uint32_t *d, uint32_t pass, uint32_t place, uint32_t rc)
{
    if (pass == 0u) {
        memcpy(e->raw, d, sizeof(e->raw));
        e->place = place;
        e->rc = rc;
        e->w[23] = ds_clean(d + DS_ENTRY_WORDS, 0u);
        return;
    }
    if (e->place == 0u) {
        return;    /* only the second listing had it: the row stays unmarked */
    }
    const uint8_t *a = (const uint8_t *)e->raw, *b = (const uint8_t *)d;
    const uint32_t name = DS_STAT_WORDS * 4u, end = name + 256u;
    uint32_t behind = 0;
    for (uint32_t i = name + (uint32_t)strlen(e->name) + 1u; i < end; i++) {
        behind |= a[i] == b[i];
    }
    ds_words(e->raw, d, e->w);
    uint32_t bits = e->w[23] & ds_clean(d + DS_ENTRY_WORDS, 1u);
    bits |= (uint32_t)(e->place == place && e->rc == rc) << 1;
    bits |= behind << 2;
    bits |= (uint32_t)(e->raw[DS_PRIVATE] != 0u || d[DS_PRIVATE] != 0u) << 3;
    bits |= (uint32_t)(e->raw[DS_PRIVATE + 1u] == d[DS_PRIVATE + 1u]) << 4;
    e->w[23] = bits;
}

/* Lists `folder` twice. What isn't in `want` is looked at for its name alone and forgotten. */
static void ds_list(const char *folder, DsEntry *want, uint32_t count, uint32_t *sum)
{
    static uint32_t d[DS_ENTRY_WORDS + DS_GUARD] __attribute__((aligned(64)));
    for (uint32_t k = 0; k < count; k++) {
        want[k].place = 0u;
        want[k].rc = HLE_SENTINEL;
        hle_arg_fill(want[k].w, 24u);
    }
    for (uint32_t pass = 0; pass < 2u; pass++) {
        uint32_t place = 0;
        int rc = 1;
        ds_go();
        const int fd = sceIoDopen(folder);
        if (pass == 0u) sum[0] = (uint32_t)fd;
        if (fd < 0) {
            break;
        }
        for (; rc > 0 && place < DS_LIST_MAX;) {
            memset(d, pass ? 0x33 : 0xCC, sizeof(d));
            d[DS_PRIVATE] = 0u;
            ds_go();
            rc = sceIoDread(fd, (SceIoDirent *)(void *)d);
            place++;
            for (uint32_t k = 0; rc > 0 && k < count; k++) {
                if (strncmp((const char *)&d[DS_STAT_WORDS], want[k].name, 256u) == 0) {
                    ds_entry(&want[k], d, pass, place, (uint32_t)rc);
                }
            }
        }
        if (pass == 0u) {
            sum[1] = (uint32_t)rc;
            d[DS_PRIVATE] = 0u;
            ds_go();
            sum[2] = (uint32_t)sceIoDread(fd, (SceIoDirent *)(void *)d);
        }
        ds_go();
        rc = sceIoDclose(fd);
        if (pass == 0u) sum[3] = (uint32_t)rc;
    }
    memset(d, 0, sizeof(d));
    for (uint32_t k = 0; k < 2u; k++) {    /* "." and ".." come first in every list of names */
        sum[4u + k] = want[k].place;
    }
}

/* ---- the disc's own directory ---- */

static uint32_t ds_word(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* A read of the disc, with no line of the buffer in the data cache before or after it, as case io-umd-eof needed
   (probe_kernel_semantics.c). */
static int ds_read_uncached(int fd, void *out, uint32_t count)
{
    sceKernelDcacheWritebackInvalidateAll();
    ds_go();
    const int rc = sceIoRead(fd, out, count);
    sceKernelDcacheWritebackInvalidateAll();
    return rc;
}

static int ds_sector(int fd, uint32_t sector)
{
    ds_go();
    if (sceIoLseek32(fd, (int)sector, PSP_SEEK_SET) != (int)sector) {
        return 0;
    }
    return ds_read_uncached(fd, s_ds_buffer[0], 1u) == 1;
}

/* The five words of a directory record; its date and flags stay in `keep`. */
static void ds_record(const uint8_t *r, uint32_t *w, uint8_t *keep)
{
    w[0] = ds_word(r + 2);
    w[1] = ds_word(r + 10);
    w[2] = ds_word(r + 18);
    w[3] = ds_word(r + 22);
    w[4] = r[32];
    if (keep) memcpy(keep, r + 18, 8u);
}

/* The record of `name` in the folder that starts at `sector`; "" is the folder itself. */
static uint32_t ds_find(int fd, uint32_t sector, uint32_t bytes, const char *name, uint32_t *w, uint8_t *keep)
{
    const uint32_t length = *name ? (uint32_t)strlen(name) : 1u;
    for (uint32_t i = 0; i < 8u && i * DS_SECTOR < bytes; i++) {
        if (!ds_sector(fd, sector + i)) {
            return 0u;
        }
        for (uint32_t at = 0; at + 34u <= DS_SECTOR;) {
            const uint8_t *r = s_ds_buffer[0] + at;
            const uint32_t size = r[0], given = r[32];
            if (size < 34u || at + size > DS_SECTOR || 33u + given > size) {
                break;    /* no record fits over a sector's end */
            }
            if (given >= length && (given == length || r[33u + length] == ';') && memcmp(r + 33, name, length) == 0) {
                ds_record(r, w, keep);
                return 1u;
            }
            at += size;
        }
    }
    return 0u;
}

static void ds_raw_rows(void)
{
    uint32_t w[DS_NAMES + 1u][5], found[DS_NAMES + 1u] = {0};
    hle_arg_fill(&w[0][0], (DS_NAMES + 1u) * 5u);
    ds_step("raw-records");
    const int fd = sceIoOpen("umd0:", PSP_O_RDONLY, 0);
    if (fd >= 0) {
        if (ds_sector(fd, 16u) && memcmp(s_ds_buffer[0] + 1, "CD001", 5u) == 0) {
            ds_record(s_ds_buffer[0] + 156, w[DS_IS_ROOT], s_ds_record[DS_IS_ROOT]);
            found[DS_IS_ROOT] = 1u;
            const uint32_t *root = w[DS_IS_ROOT], *game = w[DS_IS_GAME];
            found[DS_IS_UMD_DATA] = ds_find(fd, root[0], root[1], "UMD_DATA.BIN", w[DS_IS_UMD_DATA], s_ds_record[DS_IS_UMD_DATA]);
            found[DS_IS_GAME] = ds_find(fd, root[0], root[1], "PSP_GAME", w[DS_IS_GAME], s_ds_record[DS_IS_GAME]);
            if (found[DS_IS_GAME]) {
                found[DS_IS_SFO] = ds_find(fd, game[0], game[1], "PARAM.SFO", w[DS_IS_SFO], s_ds_record[DS_IS_SFO]);
                found[DS_IS_SYSDIR] = ds_find(fd, game[0], game[1], "SYSDIR", w[DS_IS_SYSDIR], s_ds_record[DS_IS_SYSDIR]);
                found[DS_NAMES] = ds_find(fd, game[0], game[1], "", w[DS_NAMES], NULL);
            }
        }
        ds_go();
        (void)sceIoClose(fd);
    }
    memset(s_ds_buffer, 0, sizeof(s_ds_buffer));
    for (uint32_t i = 0; i <= DS_NAMES; i++) {
        if (i < DS_NAMES) s_ds_found |= found[i] << i;
        ds_row(found[i], w[i]);
    }
}

/* Minutes since 1 March of the year 0. */
static int ds_minutes(int year, int month, int day, int hour, int minute)
{
    const int m = month > 2 ? month - 3 : month + 9, y = month > 2 ? year : year - 1;
    return ((365 * y + y / 4 - y / 100 + y / 400 + (153 * m + 2) / 5 + day - 1) * 24 + hour) * 60 + minute;
}

/* Which of the three dates of a stat equal the disc's record; with `less`, ctime and mtime less the record. */
static uint32_t ds_same_dates(const uint32_t *w, const uint8_t *r, uint32_t *less)
{
    uint32_t same = 0;
    for (uint32_t i = 0; i < 3u; i++) {
        uint16_t t[6];
        memcpy(t, &w[4u + 4u * i], sizeof(t));
        same |= (uint32_t)(t[0] == 1900u + r[0] && t[1] == r[1] && t[2] == r[2] && t[3] == r[3] && t[4] == r[4] && t[5] == r[5]) << i;
        if (less && i != 1u && t[0] >= 1900u && t[0] < 2156u && t[1] >= 1u && t[1] <= 12u && t[2] >= 1u && t[2] <= 31u) {
            less[i / 2u] = (uint32_t)(ds_minutes(t[0], t[1], t[2], t[3], t[4]) - ds_minutes(1900 + r[0], r[1], r[2], r[3], r[4]));
        }
    }
    return same;
}

static void ds_dates_row(void)
{
    uint32_t w[20];
    hle_arg_fill(w, 20u);
    for (uint32_t i = 0; i < DS_NAMES; i++) {
        if (s_ds_found >> i & 1u) {
            w[i * 4u] = ds_same_dates(s_ds_stat[i], s_ds_record[i], &w[i * 4u + 2u]);
            w[i * 4u + 1u] = s_ds_listed[i][0] == HLE_SENTINEL ? HLE_SENTINEL : ds_same_dates(s_ds_listed[i], s_ds_record[i], NULL);
        }
    }
    ds_row(s_ds_found, w);
}

/* ---- part 1: the dates ---- */

static void ds_stat_row(const char *step, const char *path, uint32_t *w)
{
    ds_step(step);
    const uint32_t rc = ds_stat(path, w);
    ds_row(rc, w);
}

static int ds_dates(void)
{
    static DsEntry root[4] = {{.name = "."}, {.name = ".."}, {.name = "UMD_DATA.BIN"}, {.name = "PSP_GAME"}};
    static DsEntry game[4] = {{.name = "."}, {.name = ".."}, {.name = "PARAM.SFO"}, {.name = "SYSDIR"}};
    static DsEntry font[3] = {{.name = "."}, {.name = ".."}, {.name = "ltn0.pgf"}};
    static DsEntry own[3] = {{.name = "."}, {.name = ".."}, {.name = "A.BIN"}};
    static const uint8_t bytes[16] = {'n', 'k'};
    uint32_t c[11], w[24], lists[24];
    hle_arg_fill(c, 11u);
    hle_arg_fill(lists, 24u);

    ds_step("own-file");
    c[0] = (uint32_t)sceIoMkdir(DS_OWN_DIR, 0777);
    const int made = (int)c[0] >= 0;
    if (made) {
        ds_go();
        const int fd = sceIoOpen(DS_OWN, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_EXCL, 0777);
        c[1] = (uint32_t)fd;
        if (fd >= 0) {
            ds_go();
            c[2] = (uint32_t)sceIoWrite(fd, bytes, sizeof(bytes));
            ds_go();
            c[3] = (uint32_t)sceIoClose(fd);
            c[4] = ds_stat(DS_OWN, w);
            c[5] = w[2];
        }
    }
    ds_step("control");
    c[6] = ds_stat("ms0:/NKNOTHERE.BIN", w);
    c[7] = ds_stat("disc0:/NKNOTHERE.BIN", w);
    c[8] = ds_stat(DS_FONT, w);
    c[9] = ds_stat(DS_SFO, w);    /* w is row stat-no-sdk */
    c[10] = mv_linked((const void *)sceUmdRegisterUMDCallBack, 0xAEE7404Du);
    int ok = made && (int)c[1] >= 0 && c[2] == sizeof(bytes) && c[3] == 0u && c[4] == 0u && c[5] == sizeof(bytes) &&
             (int)c[6] < 0 && (int)c[7] < 0 && c[8] == 0u && c[9] == 0u && c[10] == 1u;
    ds_go();
    s_arg_next++;
    hle_record("control", ok ? "PASS" : "FAIL", c[9], c, 11u);

    if (ok) {
        ds_row(c[9], w);
        ds_step("sdk");
        w[0] = (uint32_t)nkSdkVersion();
        w[1] = (uint32_t)nkSdkDeclare606(0x06060010);
        w[2] = (uint32_t)nkSdkVersion();
        ds_row(w[1], w);
        for (uint32_t i = 0; i < DS_NAMES; i++) {
            ds_stat_row(k_ds_rows[s_arg_next].case_id, k_ds_names[i], s_ds_stat[i]);
        }
        ds_stat_row("stat-missing", "disc0:/PSP_GAME/NKNOTHERE", w);
        ds_stat_row("stat-font", DS_FONT, w);
        ds_stat_row("stat-own", DS_OWN, w);

        ds_step("list-root");
        ds_list("disc0:/", root, 4u, lists);
        ds_step("list-game");
        ds_list("disc0:/PSP_GAME", game, 4u, lists + 6);
        ds_step("list-font");
        ds_list("flash0:/font", font, 3u, lists + 12);
        ds_step("list-own");
        ds_list(DS_OWN_DIR, own, 3u, lists + 18);
        const DsEntry *const rows[] = {&game[2], &root[2], &game[3], &root[3], &root[0], &root[1], &font[2], &own[2]};
        for (uint32_t i = 0; i < DS_COUNT(rows); i++) {
            if (i < DS_NAMES) memcpy(s_ds_listed[i], rows[i]->w, sizeof(s_ds_listed[i]));
            ds_row(rows[i]->rc, rows[i]->w);
        }
        ds_row(0u, lists);
    }
    /* Only what this run made. */
    if (made) {
        ds_step("own-file-remove");
        if ((int)c[1] >= 0 && sceIoRemove(DS_OWN) < 0) ok = 0;
        ds_go();
        if (sceIoRmdir(DS_OWN_DIR) < 0) ok = 0;
    }
    if (ok) {
        ds_raw_rows();
        ds_dates_row();
    }
    return ok;
}

/* ---- part 2: the paths ---- */

static uint32_t ds_path(const char *path, uint32_t *w)
{
    uint32_t s[24], failed = 0;
    w[0] = ds_stat(path, s);
    w[1] = ds_what(w[0], s);
    ds_go();
    int fd = sceIoOpen(path, PSP_O_RDONLY, 0);
    w[2] = (uint32_t)fd;
    if (fd >= 0) {
        if ((int)w[0] < 0 || !(s[0] & 0x1000u)) {    /* not in a folder */
            ds_go();
            const uint32_t size = (uint32_t)sceIoLseek32(fd, 0, PSP_SEEK_END);
            w[1] |= (size == s_ds_stat[DS_IS_SFO][2] ? 1u : size == s_ds_stat[DS_IS_UMD_DATA][2] ? 2u : 0x80u) << 8;
        }
        ds_go();
        failed += sceIoClose(fd) != 0;
    }
    ds_go();
    fd = sceIoDopen(path);
    w[3] = (uint32_t)fd;
    if (fd >= 0) {
        ds_go();
        failed += sceIoDclose(fd) != 0;
    }
    return failed;
}

static void ds_path_rows(const char *kind, const char *const *paths, uint32_t count)
{
    static char step[32];
    for (uint32_t row = 0; row < count / 6u; row++) {
        uint32_t w[24], failed = 0;
        hle_arg_fill(w, 24u);
        for (uint32_t i = 0; i < 6u; i++) {
            snprintf(step, sizeof(step), "%s-form-%u", kind, (unsigned)(row * 6u + i));
            ds_step(step);
            failed += ds_path(paths[row * 6u + i], w + i * 4u);
        }
        ds_row(failed, w);
    }
}

static uint32_t ds_relative_sfo(void)
{
    uint32_t s[24];
    const uint32_t rc = ds_stat("PARAM.SFO", s);
    return (int)rc < 0 ? rc : ds_what(rc, s);
}

static int ds_paths(void)
{
    static char step[32];
    uint32_t w[24];
    ds_path_rows("path", k_ds_paths, DS_COUNT(k_ds_paths));
    if (!getcwd(s_ds_folder, sizeof(s_ds_folder))) {
        s_ds_folder[0] = '\0';
    }
    for (uint32_t i = 0; i < DS_COUNT(k_ds_folders); i++) {
        snprintf(step, sizeof(step), "chdir-%u", (unsigned)i);
        ds_step(step);
        w[i * 2u] = (uint32_t)sceIoChdir(k_ds_folders[i]);
        w[i * 2u + 1u] = ds_relative_sfo();
    }
    ds_go();
    const uint32_t there = (uint32_t)sceIoChdir("disc0:/PSP_GAME");
    ds_row(there, w);
    ds_path_rows("relative", k_ds_relative, DS_COUNT(k_ds_relative));
    return 1;
}

static int ds_other_thread(void)
{
    uint32_t w[2] = {HLE_SENTINEL, HLE_SENTINEL};
    ds_step("chdir-thread");
    w[0] = ds_relative_sfo();
    if (s_ds_folder[0]) {
        ds_go();
        w[1] = (uint32_t)sceIoChdir(s_ds_folder);
    }
    ds_row(0u, w);
    return 1;
}

/* ---- part 3: seeks and reads ---- */

static uint32_t ds_seek_row(int fd, const DsSeek *seeks, SceOff size, int start)
{
    uint32_t w[24], lost = 0;
    for (uint32_t i = 0; i < 8u; i++) {
        ds_go();
        lost += sceIoLseek32(fd, start, PSP_SEEK_SET) != start;
        ds_go();
        const SceOff at = sceIoLseek(fd, seeks[i].offset + seeks[i].sizes * size, seeks[i].whence);
        w[i * 3u] = (uint32_t)at;
        w[i * 3u + 1u] = (uint32_t)((uint64_t)at >> 32);
        ds_go();
        w[i * 3u + 2u] = (uint32_t)sceIoLseek(fd, 0, PSP_SEEK_CUR);
    }
    ds_row(lost, w);
    return lost;
}

/* `bytes` from `from`, twice over different bytes, so that the written ones can be counted. */
static void ds_read(int fd, int from, int refused, uint32_t bytes, uint32_t *w)
{
    hle_arg_fill(w, 3u);
    if (from < 0 || bytes + 64u > DS_BUFFER) {
        return;
    }
    for (uint32_t pass = 0; pass < 2u; pass++) {
        memset(s_ds_buffer[pass], pass ? 0x33 : 0xCC, DS_BUFFER);
        ds_go();
        (void)sceIoLseek32(fd, from, PSP_SEEK_SET);
        if (refused) {
            ds_go();
            (void)sceIoLseek32(fd, refused, PSP_SEEK_SET);
        }
        const int rc = ds_read_uncached(fd, s_ds_buffer[pass], bytes);
        if (pass == 0u) w[0] = (uint32_t)rc;
        ds_go();
        w[2] = (uint32_t)sceIoLseek32(fd, 0, PSP_SEEK_CUR);
    }
    w[1] = 0;
    for (uint32_t i = 0; i < DS_BUFFER; i++) {
        w[1] += s_ds_buffer[0][i] == s_ds_buffer[1][i];
    }
}

static void ds_lbn_row(void)
{
    static const char *const others[5] = {
        "disc0:/sce_lbn16_size2048", "disc0:/sce_lbn0x10_size0x10", "disc0:/SCE_LBN0x10_SIZE0x800", "disc0:/sce_lbn0x10",
        "disc0:/sce_lbn0x7ffffff0_size0x800",
    };
    uint32_t w[17], s[24], failed = 0;
    hle_arg_fill(w, 17u);
    ds_step("lbn");
    w[0] = ds_stat("disc0:/sce_lbn0x10_size0x800", s);
    w[1] = s[2];
    w[2] = s[16];
    ds_go();
    int fd = sceIoOpen("disc0:/sce_lbn0x10_size0x800", PSP_O_RDONLY, 0);
    w[3] = (uint32_t)fd;
    if (fd >= 0) {
        ds_go();
        w[4] = (uint32_t)sceIoLseek32(fd, 0, PSP_SEEK_END);
        ds_go();
        w[5] = (uint32_t)sceIoLseek32(fd, 0x800, PSP_SEEK_SET);
        ds_go();
        w[6] = (uint32_t)sceIoLseek32(fd, 0x801, PSP_SEEK_SET);
        ds_read(fd, 0, 0, 0x1000u, &w[7]);
        w[10] = memcmp(s_ds_buffer[0] + 1, "CD001", 5u) == 0;
        ds_go();
        failed += sceIoClose(fd) != 0;
    }
    for (uint32_t i = 0; i < 5u; i++) {
        ds_step("lbn-other");
        fd = sceIoOpen(others[i], PSP_O_RDONLY, 0);
        w[i < 2u ? 11u + i : 12u + i] = (uint32_t)fd;
        if (fd >= 0) {
            ds_go();
            if (i == 1u) w[13] = (uint32_t)sceIoLseek32(fd, 0, PSP_SEEK_END);
            ds_go();
            failed += sceIoClose(fd) != 0;
        }
    }
    memset(s_ds_buffer, 0, sizeof(s_ds_buffer));
    ds_row(failed, w);
}

static int ds_seeks(void)
{
    for (uint32_t file = DS_IS_SFO; file <= DS_IS_UMD_DATA; file++) {
        uint32_t w[24], lost = 0;
        ds_step(file == DS_IS_SFO ? "seek-sfo" : "seek-umd-data");
        const int fd = sceIoOpen(k_ds_names[file], PSP_O_RDONLY, 0);
        if (fd < 0) {
            return 0;
        }
        ds_go();
        const int size = sceIoLseek32(fd, 0, PSP_SEEK_END);
        (void)ds_seek_row(fd, k_ds_seeks, size, 8);
        (void)ds_seek_row(fd, k_ds_seeks + 8, size, 8);
        for (uint32_t i = 0; i < 12u; i++) {
            ds_go();
            lost += sceIoLseek32(fd, 8, PSP_SEEK_SET) != 8;
            ds_go();
            w[i * 2u] = (uint32_t)sceIoLseek32(fd, (int)(k_ds_seeks32[i].offset + k_ds_seeks32[i].sizes * size), k_ds_seeks32[i].whence);
            ds_go();
            w[i * 2u + 1u] = (uint32_t)sceIoLseek32(fd, 0, PSP_SEEK_CUR);
        }
        ds_row(lost, w);
        ds_step(file == DS_IS_SFO ? "read-sfo" : "read-umd-data");
        ds_read(fd, size - 4, 0, 16u, &w[0]);
        ds_read(fd, size, 0, 16u, &w[3]);
        ds_read(fd, size, 0, 0u, &w[6]);
        ds_read(fd, 8, size + 1, 16u, &w[9]);
        ds_read(fd, 0, 0, (uint32_t)size + DS_SECTOR, &w[12]);
        ds_read(fd, 0, 0, 0u, &w[15]);
        memset(s_ds_buffer, 0, sizeof(s_ds_buffer));
        ds_row((uint32_t)size, w);
        ds_go();
        (void)sceIoClose(fd);
    }
    ds_step("seek-raw");
    const int fd = sceIoOpen("umd0:", PSP_O_RDONLY, 0);
    if (fd < 0) {
        return 0;
    }
    (void)ds_seek_row(fd, k_ds_seeks_raw, 0, 16);
    ds_go();
    (void)sceIoClose(fd);
    ds_lbn_row();
    return 1;
}

/* ---- part 4: the drive ---- */

typedef struct DsCall {
    uint32_t at, count, event, argument;
} DsCall;

static DsCall s_ds_calls[8];
static volatile uint32_t s_ds_called;
static uint32_t s_ds_times[2][9][3];      /* off, on: of each round the call, the first callback, the state */

static uint32_t ds_now(void) { return sceKernelGetSystemTimeLow(); }

/* It runs in the drive part's own thread, while that waits. */
static int ds_callback(int count, int event, void *argument)
{
    const uint32_t i = s_ds_called;
    if (i < DS_COUNT(s_ds_calls)) {
        s_ds_calls[i] = (DsCall){ds_now(), (uint32_t)count, (uint32_t)event, (uint32_t)(uintptr_t)argument};
    }
    s_ds_called = i + 1u;
    return 0;
}

static void ds_forget_calls(void)
{
    s_ds_called = 0;
    for (uint32_t i = 0; i < DS_COUNT(s_ds_calls); i++) {
        s_ds_calls[i] = (DsCall){HLE_SENTINEL, HLE_SENTINEL, HLE_SENTINEL, HLE_SENTINEL};
    }
}

static uint32_t ds_state(void)
{
    ds_go();
    return (uint32_t)sceUmdGetDriveStat();
}

/* One sceUmdDeactivate or sceUmdActivate, and everything that follows from it. 1 when the state came. */
static int ds_change(int on, uint32_t round)
{
    static char step[16];
    uint32_t w[24], changes = 0, last, state;
    const uint32_t way = on ? round / 3u : 0u;
    int reached = 0;
    hle_arg_fill(w, 24u);
    snprintf(step, sizeof(step), "%s-%u", on ? "on" : "off", (unsigned)round);
    ds_step(step);
    ds_forget_calls();
    const uint32_t before = ds_state();
    const uint32_t from = ds_now();
    w[0] = (uint32_t)(on ? sceUmdActivate(1, "disc0:") : sceUmdDeactivate(1, "disc0:"));
    const uint32_t called = ds_now();
    w[1] = called - from;
    w[2] = ds_state();
    if (way == 1u) w[4] = (uint32_t)sceUmdWaitDriveStatCB(PSP_UMD_READY, DS_WAIT_US);
    if (way == 2u) w[4] = (uint32_t)sceUmdWaitDriveStatWithTimer(PSP_UMD_READY, DS_WAIT_US);
    last = called;
    state = before;
    for (;;) {
        const uint32_t seen = ds_state(), now = ds_now();
        if (seen != state) {
            if (changes < 2u) {
                w[19u + changes * 2u] = now - from;
                w[20u + changes * 2u] = seen;
            }
            changes++;
            state = seen;
            last = now;
        }
        if (!reached && ((seen & PSP_UMD_READY) != 0u) == (on != 0)) {
            reached = 1;
            w[3] = now - from;
        }
        if (s_ds_called && s_ds_called <= DS_COUNT(s_ds_calls) && (int)(s_ds_calls[s_ds_called - 1u].at - last) > 0) {
            last = s_ds_calls[s_ds_called - 1u].at;
        }
        if (now - from >= 2u * DS_WAIT_US || (now - last >= DS_QUIET_US && (reached || now - called >= DS_WAIT_US))) {
            break;
        }
        ds_go();
        (void)sceKernelDelayThreadCB(1000);
    }
    w[5] = s_ds_called;
    for (uint32_t i = 0; i < 4u && i < s_ds_called; i++) {
        w[6u + i * 3u] = s_ds_calls[i].at - from;
        w[7u + i * 3u] = s_ds_calls[i].count;
        w[8u + i * 3u] = s_ds_calls[i].event;
    }
    w[18] = changes;
    w[23] = state;
    s_ds_times[on][round][0] = w[1];
    s_ds_times[on][round][1] = w[6];
    s_ds_times[on][round][2] = w[3];
    ds_row(w[0], w);
    return reached && (int)w[0] >= 0;
}

/* Least, middle and most of three times, of `count` rounds from `first`. A time that didn't come is HLE_SENTINEL, above all. */
static void ds_times_row(int on, uint32_t first, uint32_t count)
{
    uint32_t w[9];
    for (uint32_t k = 0; k < 3u; k++) {
        uint32_t t[9];
        for (uint32_t i = 0; i < count; i++) {
            uint32_t j = i;
            for (; j > 0u && t[j - 1u] > s_ds_times[on][first + i][k]; j--) {
                t[j] = t[j - 1u];
            }
            t[j] = s_ds_times[on][first + i][k];
        }
        w[k * 3u] = t[0];
        w[k * 3u + 1u] = t[count / 2u];
        w[k * 3u + 2u] = t[count - 1u];
    }
    ds_row(count, w);
}

static void ds_wait_cb(uint32_t us)
{
    for (const uint32_t from = ds_now(); ds_now() - from < us;) {
        ds_go();
        (void)sceKernelDelayThreadCB(1000);
    }
}

static int ds_drive_calls(void)
{
    uint32_t w[24];
    int ready = 1;
    hle_arg_fill(&s_ds_times[0][0][0], 2u * 9u * 3u);
    hle_arg_fill(w, 24u);
    ds_forget_calls();
    ds_step("register");
    w[0] = (uint32_t)sceUmdUnRegisterUMDCallBack(0x7FFFFFFF);
    ds_go();
    w[1] = (uint32_t)sceUmdRegisterUMDCallBack(0);
    ds_go();
    w[2] = (uint32_t)sceUmdWaitDriveStatWithTimer(0, 1000u);
    const SceUID callback = sceKernelCreateCallback("nk-disc-stat", (SceKernelCallbackFunction)ds_callback, (void *)DS_ARGUMENT);
    w[3] = (uint32_t)callback;
    if (callback < 0) {
        return 0;
    }
    ds_go();
    uint32_t from = ds_now();
    w[4] = (uint32_t)sceUmdRegisterUMDCallBack(callback);
    w[5] = ds_now() - from;
    ds_wait_cb(DS_QUIET_US);
    w[6] = s_ds_called;
    w[7] = s_ds_calls[0].count;
    w[8] = s_ds_calls[0].event;
    w[9] = s_ds_calls[0].argument;
    w[10] = ds_state();
    ds_row(w[4], w);

    for (uint32_t i = 0; i < 3u; i++) {
        uint32_t *a = w + i * 5u;
        ds_step("activate-ready");
        ds_forget_calls();
        from = ds_now();
        a[0] = (uint32_t)sceUmdActivate(1, "disc0:");
        a[1] = ds_now() - from;
        ds_wait_cb(DS_QUIET_US);
        a[2] = s_ds_called;
        a[3] = s_ds_calls[0].event;
        a[4] = s_ds_called ? s_ds_calls[0].at - from : HLE_SENTINEL;
    }
    ds_row(0u, w);

    /* A drive that doesn't come back is not stopped again: the rounds end, and it is started once more. */
    for (uint32_t round = 0; ready && round < 9u; round++) {
        (void)ds_change(0, round);
        ready = ds_change(1, round);
    }
    if (!ready) {
        ds_step("start-again");
        (void)sceUmdActivate(1, "disc0:");
        ds_go();
        (void)sceUmdWaitDriveStatWithTimer(PSP_UMD_READY, DS_WAIT_US);
        ds_go();
        hle_arg_skip_to(k_ds_rows, DS_COUNT(k_ds_rows) - 5u);
    }
    ds_times_row(0, 0u, 9u);
    ds_times_row(1, 0u, 3u);
    ds_times_row(1, 3u, 3u);
    ds_times_row(1, 6u, 3u);

    ds_step("drive-end");
    w[0] = (uint32_t)sceUmdUnRegisterUMDCallBack(callback);
    ds_go();
    w[1] = (uint32_t)sceKernelDeleteCallback(callback);
    ds_go();
    w[2] = (uint32_t)sceUmdUnRegisterUMDCallBack(callback);
    w[3] = ds_state();
    ds_go();
    w[4] = (uint32_t)sceUmdCheckMedium();
    w[5] = HLE_SENTINEL;
    if (w[3] & PSP_UMD_READY) {
        uint32_t s[24];
        const uint32_t rc = ds_stat(DS_SFO, s);
        w[5] = ds_what(rc, s);
    }
    ds_row(w[0], w);
    return ready && (w[3] & PSP_UMD_READY) != 0u;
}

/* ---- the run ---- */

/* Whether there is a disc that can be read. It starts the drive when it isn't ready. */
static int ds_drive(void)
{
    uint32_t w[6];
    ds_step("drive");
    w[0] = (uint32_t)sceUmdCheckMedium();
    w[1] = ds_state();
    w[2] = 1u;
    w[5] = (int)w[0] > 0 && (w[1] & PSP_UMD_READY) == 0u;
    const uint32_t from = ds_now();
    if (w[5]) {
        ds_go();
        w[2] = (uint32_t)sceUmdActivate(1, "disc0:");
        ds_go();
        if ((int)w[2] >= 0) (void)sceUmdWaitDriveStatWithTimer(PSP_UMD_READY, DS_WAIT_US);
    }
    w[3] = ds_now() - from;
    w[4] = ds_state();
    ds_row(w[4], w);
    return (int)w[0] > 0 && (w[4] & PSP_UMD_READY) != 0u;
}

static struct {
    int (*part)(void);
    volatile int answer;
} s_ds_part;

static int ds_worker(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    s_ds_part.answer = s_ds_part.part();
    return 0;
}

/* A part's answer, or 0 when its thread could not be made. The wait leaves the rest of its time in s_left. */
static int ds_within_time(int (*part)(void))
{
    static SceUInt s_left = DS_LIMIT_US;
    const SceUID worker = sceKernelCreateThread("nk-disc-stat", ds_worker, 0x28, 0x8000, THREAD_ATTR_USER, NULL);
    if (worker < 0) {
        return 0;
    }
    s_ds_part.part = part;
    s_ds_part.answer = 0;
    if (sceKernelStartThread(worker, 0, NULL) < 0) {
        (void)sceKernelDeleteThread(worker);
        return 0;
    }
    if (sceKernelWaitThreadEnd(worker, &s_left) < 0) {
        hle_need_restart(HLE_STEP_LINE("worker-timeout") HLE_STEP_LINE("restart-needed"));
        return 0;
    }
    return sceKernelDeleteThread(worker) < 0 ? 0 : s_ds_part.answer;
}

/* The drive is stopped only in the last part. A part that fails ends the run. */
static int hle_run(void)
{
    static int (*const parts[])(void) = {ds_drive, ds_dates, ds_paths, ds_other_thread, ds_seeks, ds_drive_calls};
    int ok = 1;
    for (uint32_t i = 0; ok && i < DS_COUNT(parts); i++) {
        ok = ds_within_time(parts[i]);
    }
    if (s_hle_restart_needed) {
        return 0;    /* no row after it: the run has failed */
    }
    hle_arg_skip_to(k_ds_rows, DS_COUNT(k_ds_rows));
    return ok;
}

#endif /* HLE_CASE_DISC_STAT */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_SOUND_CODECS

/* #286, #2807: the sound decoder that games and the PSP's own libraries share (sceAudiocodec), and the MP3 library
   (sceMp3) over whole songs. Every sound is this project's own: the tone frames of tests/fixtures/mp3_tone, the ATRAC units
   of tests/native/hle_thread_selftest.c, and frames of silence. Nothing is played, and no file is read.

   All parts share one deadline, and no single call may take longer than two seconds (a module load ten). A late worker is
   never ended and starts nothing new (sc_go); the program then stays loaded and asks for a restart. The CPU runs at the
   clock it was started with and, between clock-333 and clock-back, at 333 MHz; afterwards the first clock is set again.

   A word is HLE_SENTINEL when its call was not made or did not write it. Output buffers hold 0x5A before a call, and
   "written" is the number of 16-bit values up to the last one that changed. A hash is FNV-1a over 16-bit values. +n is the
   word at byte n of the decoder's work area, which is zero before the first call. Rows:

   - control (10): the loads of AVCODEC, MPEGBASE and MP3; whether the five decoder calls are linked (a bit each), then the
     eighteen of sceMp3 and the two SDK calls; CheckNeedMem of codec 0x1006 and of 0xFFF, both of which must fail; the CPU
     and the bus clock in MHz; the SDK version. FAIL, and nothing after it, when a stub is not linked or a bad codec gets 0.
   - sdk (3): the version before, the answer to declaring 0x06060010, the version after. Rows old-... stand before it, asked
     by a program that declares none; every other row is asked with 6.06.

   Decoder cells. Each is CheckNeedMem, GetEDRAM, Init, three Decode, ReleaseEDRAM on a work area of its own:
   - p-XXYY (37): ATRAC3+ (codec 0x1000); XX and YY are the bytes at +40 and +41. Big-endian they hold the rate in bits
     13-15, the channels in 10-12 and the frame's bytes / 8 - 1 in 0-9. +20 is 1. -zero20 has 0 there; -header has 1
     at +48 and the frame's 8-byte header before it.
   - a-NN (37): ATRAC3 (0x1001); NN is the word at +40. m-tone (37): MP3 (0x1002), the control: its tone is known.
     Words: 0 the halfword at +40; 1 CheckNeedMem, 2 a bit for each of the 32 words that it changed, 3-8 six words after it
     (ATRAC3+ +8 +16 +52 +60 +64 +72; the others +8 +16 +44 +48 +52 +56); 9 GetEDRAM, 10 whether +12 is +104 rounded up to
     64; 11 Init, 12 the words it changed, 13-19 seven words (ATRAC3+ +8 +44 +52 +60 +64 +68 +72; the others
     +8 +40 +44 +48 +52 +56 +60); 20-34 three times Decode, +8, +28, +36, written; 35 ReleaseEDRAM; 36 what was harmed: bit 0
     behind the work area, 1 behind the output, 2 +12 or +104 not cleared by the release. When CheckNeedMem refuses, GetEDRAM is
     asked for the largest size there is, 0x1F6C0, and Init still runs. ATRAC3+ decodes only with one or two channels.
     The first two frames have sound, the third is silence; for that one +28 and +36 hold HLE_SENTINEL before the call.
     The cells whose word is wrong or might be, and -broken, stand near the end, in case the decoder does not come back.
   - p-pcm-stereo, p-pcm-mono, a-pcm-04, a-pcm-0b, a-pcm-0e, m-pcm (65): the second frame's hash over what was written (p-285c,
     p-2422, a-04, a-0b, a-0e, m-tone), then the 32-bit words 256 to 319 of the output.
   - p-broken, a-broken (30): six Decode with five words each, as above: sound, zeros, sound, 0xFF, sound, sound.

   sceMp3. "State" is 13 words: CheckStreamDataNeeded; GetInfoToAddStreamData, the place it names as an offset in the stream
   buffer (0xFFFFFFFF for NULL), the bytes, the place in the file; then the getters SumDecodedSample, LoopNum,
   MaxOutputSample, SamplingRate, BitRate, Mp3ChannelNum, FrameNum, MPEGVersion, and CheckStreamDataNeeded again.
   - old-begin (3): ReserveMp3Handle before InitResource; InitResource; InitResource again. mp3-begin (1): InitResource.
   - <song>-open (46): ReserveMp3Handle; state; the feeds until nothing more was needed (four at most), their bytes, the last
     Notify's answer; state; Init; state; the answer to setting the loops.
   - <song>-NN, -play (60): six Decode, ten words each: its answer; the place of the samples as an offset in the PCM buffer; written
     from there, bit 31 when something before it changed; the hash of as many bytes as it answered (of half the buffer when that
     is no such number); after it CheckStreamDataNeeded, the three words of GetInfo, SumDecodedSample, LoopNum. Then the
     program feeds once if data is needed, except in under-00 to under-02.
     Each frame has a level of its own, in steps that repeat after 16 frames, so a hash tells which frame was played.
   - song: 100 stereo frames of 104 bytes, loops set to 0. loop: 20 frames, loops not set. loop2: 20 frames, loops 2.
     under: 100 frames of which only 1040 bytes are added at first; under-feed adds more. broken: 30 frames; frame 10
     has no header, frame 15 an impossible length of its spectrum, frame 20 only its first half. big: buffers twice as large.
     start: the stream starts at byte 1040. id3: an empty ID3 tag first. fmt-...: another rate (48, 32 and, MPEG-2 and silent,
     22.05 kHz), 320 kbit/s, mono.
   - song-pcm-0, -1, -50 (65): hash and first 64 words of those halves.
   - reset-N (18), reset-N-play: in a song of 40 frames ResetPlayPosition (N 0), then ResetPlayPositionByFrame 10, 39, 40 and
     -1: the answer; state; feeds, bytes, Notify's answer, CheckStreamDataNeeded. under-feed (18) has the same words without a call.
   - old-end (4), songs-released (14): the answers of ReleaseMp3Handle; old-end's last is TermResource.

   Times. <clock> is own, the clock the program was started with, or 333. A weaker thread counts all the while;
   its count during a call tells how much of the processor the call leaves.
   - t-control-<clock> (27): nine words each for an empty call, a wait of 3000 us and a loop of 3000 us: rounds, answers
     below 0, least, middle and most time in us, least, middle and most count, the last answer.
   - t-<cell>-<clock> (13): the same nine words for 30 Decode after three that don't count, then +28, +36, written, hash.
     t-mp3-...: the same for sceMp3's Decode without any getter; the last words are SumDecodedSample, LoopNum, written, hash.
     The frames are nearly empty: a game's fuller frames can take longer.
   - clock-333, clock-back (3): the answer to setting the clock, the CPU and the bus clock.

   Last, with the odd decoder cells, because a library might not check them:
   - early (17): after ReserveMp3Handle Decode, both resets and Init without data; 100 bytes added, Init; up to 1040 bytes, Init;
     Decode; ReleaseMp3Handle. Words 11-16 are 1040 zero bytes: reserve, Notify, Init, SamplingRate, Decode, release.
   - reserve-refused (6): a stream buffer of 8191, a PCM buffer of 9215, an empty and a reversed stream, no stream buffer,
     no PCM buffer. Each handle that came anyway is released at once.
   - handles-full (4): ReserveMp3Handle three times while none is held, the releases that failed.
   - low (26): ReserveMp3Handle(NULL), LowLevelInit, then six LowLevelDecode: answer, bytes used, bytes of sound, written.
   - bad-... (17): every call with handle 1 while only 0 is held, 0 after its release, 2, -1 and 0x7FFFFFFF, in the order of sc_ask.
   - mp3-end (7): TermResource while a handle is held, again, ReserveMp3Handle after it, the release of that handle and of
     the first one, InitResource, TermResource.
   - unload (3): MP3, MPEGBASE, AVCODEC.

   Two runs have to agree in every word but the times and counts of the t- rows (2-7, and in t-control 11-16 and 20-25 as
   well). No other word is a time or an address; handles of sceMp3 are numbers of its own. */

#include "../mp3_tone/mp3_tone.h"

__asm__(MV_LIBRARY_AS("nk_sysmem", "SysMemUserForUser", "0x40000000")
        MV_STUB("nk_sysmem", 0xFC114573, nkSdkVersion)
        MV_STUB("nk_sysmem", 0x358CA1BB, nkSdkDeclare606) ".text\n");
__asm__(MV_LIBRARY_AS("nk_power", "scePower", "0x40010000")
        MV_STUB("nk_power", 0x737486F2, nkClockSet)
        MV_STUB("nk_power", 0xFDB5BFE9, nkClockCpu)
        MV_STUB("nk_power", 0xBD681969, nkClockBus) ".text\n");
__asm__(MV_LIBRARY_AS("nk_codec", "sceAudiocodec", "0x40090000")
        MV_STUB("nk_codec", 0x9D3F790C, nkCodecNeed)
        MV_STUB("nk_codec", 0x3A20A200, nkCodecMemory)
        MV_STUB("nk_codec", 0x5B37EB1D, nkCodecInit)
        MV_STUB("nk_codec", 0x70A703F8, nkCodecDecode)
        MV_STUB("nk_codec", 0x29681260, nkCodecRelease) ".text\n");
__asm__(MV_LIBRARY("nk_mp3", "sceMp3")
        MV_STUB("nk_mp3", 0x35750070, nkMp3InitResource)
        MV_STUB("nk_mp3", 0x3C2FA058, nkMp3TermResource)
        MV_STUB("nk_mp3", 0x07EC321A, nkMp3Reserve)
        MV_STUB("nk_mp3", 0xF5478233, nkMp3Release)
        MV_STUB("nk_mp3", 0x44E07129, nkMp3Init)
        MV_STUB("nk_mp3", 0xD021C0FB, nkMp3Decode)
        MV_STUB("nk_mp3", 0xD0A56296, nkMp3Needed)
        MV_STUB("nk_mp3", 0xA703FE0F, nkMp3Info)
        MV_STUB("nk_mp3", 0x0DB149F4, nkMp3Notify)
        MV_STUB("nk_mp3", 0x2A368661, nkMp3Rewind)
        MV_STUB("nk_mp3", 0x0840E808, nkMp3Seek)
        MV_STUB("nk_mp3", 0x354D27EA, nkMp3Sum)
        MV_STUB("nk_mp3", 0xD8F54A51, nkMp3Loops)
        MV_STUB("nk_mp3", 0x3CEF484F, nkMp3LoopsSet)
        MV_STUB("nk_mp3", 0x87C263D1, nkMp3Max)
        MV_STUB("nk_mp3", 0x7F696782, nkMp3Channels)
        MV_STUB("nk_mp3", 0x87677E40, nkMp3BitRate)
        MV_STUB("nk_mp3", 0x8F450998, nkMp3Rate)
        MV_STUB("nk_mp3", 0x3548AEC8, nkMp3Frames)
        MV_STUB("nk_mp3", 0xAE6D2027, nkMp3Version)
        MV_STUB("nk_mp3", 0x1B839B83, nkMp3LowInit)
        MV_STUB("nk_mp3", 0xE3EE2C81, nkMp3LowDecode) ".text\n");
int nkSdkVersion(void);
int nkSdkDeclare606(int version);
int nkClockSet(int pll, int cpu, int bus);
int nkClockCpu(void);
int nkClockBus(void);
int nkCodecNeed(uint32_t *work, int codec);
int nkCodecMemory(uint32_t *work, int codec);
int nkCodecInit(uint32_t *work, int codec);
int nkCodecDecode(uint32_t *work, int codec);
int nkCodecRelease(uint32_t *work);
int nkMp3InitResource(void);
int nkMp3TermResource(void);
int nkMp3Reserve(const void *argument);
int nkMp3Release(int handle);
int nkMp3Init(int handle);
int nkMp3Decode(int handle, int16_t **pcm);
int nkMp3Needed(int handle);
int nkMp3Info(int handle, uint8_t **to, int *bytes, int *from);
int nkMp3Notify(int handle, int bytes);
int nkMp3Rewind(int handle);
int nkMp3Seek(int handle, uint32_t frame);
int nkMp3Sum(int handle);
int nkMp3Loops(int handle);
int nkMp3LoopsSet(int handle, int loops);
int nkMp3Max(int handle);
int nkMp3Channels(int handle);
int nkMp3BitRate(int handle);
int nkMp3Rate(int handle);
int nkMp3Frames(int handle);
int nkMp3Version(int handle);
int nkMp3LowInit(int handle, const uint8_t *source);
int nkMp3LowDecode(int handle, const uint8_t *source, uint32_t *used, int16_t *pcm, uint32_t *bytes);

#define SC_LIMIT_US 200000000u    /* for all parts together */
#define SC_CALL_US 2000000u       /* for one call */
#define SC_LOAD_US 10000000u      /* for a module */
#define SC_LOOK_US 200000u        /* how often main looks at the worker */
#define SC_ROUNDS 30u
#define SC_WAIT_US 3000u
#define SC_WORK 32u               /* the decoder's work area in words; it uses 27 */
#define SC_GUARD 16u
#define SC_MARK 0x5A5A5A5Au
#define SC_LARGEST 0x1F6C0u       /* what CheckNeedMem gives for eight channels (boot 414) */
#define SC_IN 0x2400u
#define SC_OUT 0x8000u
#define SC_FILE 16384u
#define SC_STREAM 8192u           /* the smallest buffers the library takes */
#define SC_PCM 9216u
#define SC_STATE 13u
#define SC_COUNT(a) ((uint32_t)(sizeof(a) / sizeof((a)[0])))

static const HleArgRow k_sc_rows[] = {
    {"control", 10u}, {"old-begin", 3u}, {"old-44100-open", 46u}, {"old-44100-00", 60u}, {"old-48000-open", 46u},
    {"old-48000-00", 60u}, {"old-32000-open", 46u}, {"old-32000-00", 60u}, {"old-end", 4u}, {"sdk", 3u}, {"p-2822", 37u},
    {"p-282e", 37u}, {"p-2845", 37u}, {"p-285c", 37u}, {"p-2874", 37u}, {"p-288b", 37u}, {"p-28b9", 37u}, {"p-28e8", 37u},
    {"p-28ff", 37u}, {"p-2417", 37u}, {"p-2422", 37u}, {"p-242e", 37u}, {"p-2445", 37u}, {"p-245c", 37u}, {"p-482e", 37u},
    {"p-485c", 37u}, {"p-48ff", 37u}, {"p-4422", 37u}, {"p-085c", 37u}, {"p-285c-header", 37u}, {"a-00", 37u},
    {"a-01", 37u}, {"a-02", 37u}, {"a-03", 37u}, {"a-04", 37u}, {"a-05", 37u}, {"a-06", 37u}, {"a-07", 37u}, {"a-08", 37u},
    {"a-09", 37u}, {"a-0a", 37u}, {"a-0b", 37u}, {"a-0c", 37u}, {"a-0d", 37u}, {"a-0e", 37u}, {"a-0f", 37u},
    {"m-tone", 37u}, {"p-pcm-stereo", 65u}, {"p-pcm-mono", 65u}, {"a-pcm-04", 65u}, {"a-pcm-0b", 65u}, {"a-pcm-0e", 65u},
    {"m-pcm", 65u}, {"mp3-begin", 1u}, {"song-open", 46u}, {"song-00", 60u}, {"song-01", 60u}, {"song-02", 60u},
    {"song-03", 60u}, {"song-04", 60u}, {"song-05", 60u}, {"song-06", 60u}, {"song-07", 60u}, {"song-08", 60u},
    {"song-09", 60u}, {"song-10", 60u}, {"song-11", 60u}, {"song-12", 60u}, {"song-13", 60u}, {"song-14", 60u},
    {"song-15", 60u}, {"song-16", 60u}, {"song-17", 60u}, {"song-pcm-0", 65u}, {"song-pcm-1", 65u}, {"song-pcm-50", 65u},
    {"loop-open", 46u}, {"loop-00", 60u}, {"loop-01", 60u}, {"loop-02", 60u}, {"loop-03", 60u}, {"loop-04", 60u},
    {"loop2-open", 46u}, {"loop2-00", 60u}, {"loop2-01", 60u}, {"loop2-02", 60u}, {"loop2-03", 60u}, {"loop2-04", 60u},
    {"loop2-05", 60u}, {"loop2-06", 60u}, {"loop2-07", 60u}, {"loop2-08", 60u}, {"loop2-09", 60u}, {"loop2-10", 60u},
    {"loop2-11", 60u}, {"under-open", 46u}, {"under-00", 60u}, {"under-01", 60u}, {"under-02", 60u}, {"under-feed", 18u},
    {"under-03", 60u}, {"under-04", 60u}, {"broken-open", 46u}, {"broken-00", 60u}, {"broken-01", 60u}, {"broken-02", 60u},
    {"broken-03", 60u}, {"broken-04", 60u}, {"broken-05", 60u}, {"reset-open", 46u}, {"reset-play", 60u}, {"reset-0", 18u},
    {"reset-0-play", 60u}, {"reset-10", 18u}, {"reset-10-play", 60u}, {"reset-39", 18u}, {"reset-39-play", 60u},
    {"reset-40", 18u}, {"reset-40-play", 60u}, {"reset-minus", 18u}, {"reset-minus-play", 60u}, {"big-open", 46u},
    {"big-00", 60u}, {"big-01", 60u}, {"start-open", 46u}, {"start-00", 60u}, {"start-01", 60u}, {"start-02", 60u},
    {"id3-open", 46u}, {"id3-00", 60u}, {"id3-01", 60u}, {"fmt-48000-open", 46u}, {"fmt-48000-00", 60u},
    {"fmt-32000-open", 46u}, {"fmt-32000-00", 60u}, {"fmt-320k-open", 46u}, {"fmt-320k-00", 60u}, {"fmt-22050-open", 46u},
    {"fmt-22050-00", 60u}, {"fmt-mono-open", 46u}, {"fmt-mono-00", 60u}, {"songs-released", 14u}, {"t-control-own", 27u},
    {"t-p-282e-own", 13u}, {"t-p-285c-own", 13u}, {"t-p-28ff-own", 13u}, {"t-p-242e-own", 13u}, {"t-a-04-own", 13u},
    {"t-a-0b-own", 13u}, {"t-a-0e-own", 13u}, {"t-m-tone-own", 13u}, {"t-mp3-own", 13u}, {"clock-333", 3u},
    {"t-control-333", 27u}, {"t-p-282e-333", 13u}, {"t-p-285c-333", 13u}, {"t-p-28ff-333", 13u}, {"t-p-242e-333", 13u},
    {"t-a-04-333", 13u}, {"t-a-0b-333", 13u}, {"t-a-0e-333", 13u}, {"t-m-tone-333", 13u}, {"t-mp3-333", 13u},
    {"clock-back", 3u}, {"p-broken", 30u}, {"a-broken", 30u}, {"p-285c-zero20", 37u}, {"p-2800", 37u}, {"p-2801", 37u},
    {"p-2900", 37u}, {"p-2a00", 37u}, {"p-2bff", 37u}, {"p-205c", 37u}, {"p-2c5c", 37u}, {"p-305c", 37u}, {"p-345c", 37u},
    {"p-385c", 37u}, {"p-3c5c", 37u}, {"p-5c5c", 37u}, {"p-685c", 37u}, {"p-e85c", 37u}, {"p-0000", 37u}, {"p-5c28", 37u},
    {"p-ffff", 37u}, {"a-10", 37u}, {"a-20", 37u}, {"a-5c28", 37u}, {"a-ffff", 37u}, {"early", 17u},
    {"reserve-refused", 6u}, {"handles-full", 4u}, {"low", 26u}, {"bad-1", 17u}, {"bad-0", 17u}, {"bad-2", 17u},
    {"bad-minus", 17u}, {"bad-max", 17u}, {"mp3-end", 7u}, {"unload", 3u},
};

/* ---- one worker, and a limit for each of its calls ---- */

static volatile uint32_t s_sc_calling, s_sc_began, s_sc_allowed;

static uint32_t sc_now(void) { return sceKernelGetSystemTimeLow(); }

/* Before every call and every row. A late worker starts nothing new. */
static void sc_go(void)
{
    for (; s_hle_restart_needed;) {
        sceKernelSleepThread();
    }
}

static void sc_begin(uint32_t allowed)
{
    sc_go();
    s_sc_allowed = allowed;
    s_sc_began = sc_now();
    s_sc_calling = 1;
}

static uint32_t sc_end(uint32_t answer)
{
    s_sc_calling = 0;
    sc_go();
    return answer;
}

#define SC_CALL(call) (sc_begin(SC_CALL_US), sc_end((uint32_t)(call)))
#define SC_LOAD(call) (sc_begin(SC_LOAD_US), sc_end((uint32_t)(call)))

/* The step names the row that the next calls belong to. */
static void sc_step(void)
{
    sc_go();
    hle_step(k_sc_rows[s_arg_next].case_id);
    sc_go();
}

static void sc_row(uint32_t result, const uint32_t *w)
{
    sc_go();
    hle_arg_row(k_sc_rows, result, w);
}

static uint32_t sc_hash(const void *from, uint32_t bytes)
{
    const uint16_t *p = (const uint16_t *)from;
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < bytes / 2u; i++) {
        h = (h ^ p[i]) * 16777619u;
    }
    return h;
}

/* 16-bit values up to the last one that isn't the mark any more. */
static uint32_t sc_written(const void *from, uint32_t bytes)
{
    const uint16_t *p = (const uint16_t *)from;
    uint32_t n = bytes / 2u;
    for (; n > 0u && p[n - 1u] == (uint16_t)SC_MARK; n--) {
    }
    return n;
}

static uint32_t sc_marked(const uint32_t *p, uint32_t words)
{
    uint32_t same = 1;
    for (uint32_t i = 0; i < words; i++) {
        same &= p[i] == SC_MARK;
    }
    return same;
}

/* ---- sceAudiocodec ---- */

enum { SC_AT3P = 0x1000, SC_AT3 = 0x1001, SC_MP3 = 0x1002 };
enum { SC_SOUND, SC_OTHER, SC_SILENT, SC_ZEROS, SC_JUNK };

typedef struct ScCell {
    uint16_t codec, param;      /* ATRAC3+: the bytes at +40 and +41, big-endian */
    uint8_t zero20, header;
} ScCell;

#define SC_COMMON 37u    /* the cells that a game could ask for */
static const ScCell k_sc_cells[] = {
    {SC_AT3P, 0x2822, 0, 0}, {SC_AT3P, 0x282E, 0, 0}, {SC_AT3P, 0x2845, 0, 0}, {SC_AT3P, 0x285C, 0, 0},
    {SC_AT3P, 0x2874, 0, 0}, {SC_AT3P, 0x288B, 0, 0}, {SC_AT3P, 0x28B9, 0, 0}, {SC_AT3P, 0x28E8, 0, 0},
    {SC_AT3P, 0x28FF, 0, 0}, {SC_AT3P, 0x2417, 0, 0}, {SC_AT3P, 0x2422, 0, 0}, {SC_AT3P, 0x242E, 0, 0},
    {SC_AT3P, 0x2445, 0, 0}, {SC_AT3P, 0x245C, 0, 0}, {SC_AT3P, 0x482E, 0, 0}, {SC_AT3P, 0x485C, 0, 0},
    {SC_AT3P, 0x48FF, 0, 0}, {SC_AT3P, 0x4422, 0, 0}, {SC_AT3P, 0x085C, 0, 0}, {SC_AT3P, 0x285C, 0, 1},
    {SC_AT3, 0x0000, 0, 0}, {SC_AT3, 0x0001, 0, 0}, {SC_AT3, 0x0002, 0, 0}, {SC_AT3, 0x0003, 0, 0}, {SC_AT3, 0x0004, 0, 0},
    {SC_AT3, 0x0005, 0, 0}, {SC_AT3, 0x0006, 0, 0}, {SC_AT3, 0x0007, 0, 0}, {SC_AT3, 0x0008, 0, 0}, {SC_AT3, 0x0009, 0, 0},
    {SC_AT3, 0x000A, 0, 0}, {SC_AT3, 0x000B, 0, 0}, {SC_AT3, 0x000C, 0, 0}, {SC_AT3, 0x000D, 0, 0}, {SC_AT3, 0x000E, 0, 0},
    {SC_AT3, 0x000F, 0, 0}, {SC_MP3, 0x0068, 0, 0},
    /* From here on the word itself is wrong, or may be: asked near the end, because the decoder might not come back. */
    {SC_AT3P, 0x285C, 1, 0}, {SC_AT3P, 0x2800, 0, 0}, {SC_AT3P, 0x2801, 0, 0}, {SC_AT3P, 0x2900, 0, 0},
    {SC_AT3P, 0x2A00, 0, 0}, {SC_AT3P, 0x2BFF, 0, 0}, {SC_AT3P, 0x205C, 0, 0}, {SC_AT3P, 0x2C5C, 0, 0},
    {SC_AT3P, 0x305C, 0, 0}, {SC_AT3P, 0x345C, 0, 0}, {SC_AT3P, 0x385C, 0, 0}, {SC_AT3P, 0x3C5C, 0, 0},
    {SC_AT3P, 0x5C5C, 0, 0}, {SC_AT3P, 0x685C, 0, 0}, {SC_AT3P, 0xE85C, 0, 0}, {SC_AT3P, 0x0000, 0, 0},
    {SC_AT3P, 0x5C28, 0, 0}, {SC_AT3P, 0xFFFF, 0, 0}, {SC_AT3, 0x0010, 0, 0}, {SC_AT3, 0x0020, 0, 0},
    {SC_AT3, 0x5C28, 0, 0}, {SC_AT3, 0xFFFF, 0, 0},
};

static uint32_t s_sc_work[SC_WORK + SC_GUARD] __attribute__((aligned(64)));
static uint8_t s_sc_in[SC_IN] __attribute__((aligned(64)));
static uint32_t s_sc_out[SC_OUT / 4u + SC_GUARD] __attribute__((aligned(64)));
static uint32_t s_sc_kept[6][65];    /* the -pcm rows */

static void sc_put(uint8_t *to, uint32_t *at, uint32_t value, uint32_t bits)
{
    for (uint32_t i = bits; i-- > 0u; (*at)++) {
        const uint8_t bit = (uint8_t)(0x80u >> (*at & 7u));
        to[*at >> 3] = (uint8_t)((value >> i & 1u) ? to[*at >> 3] | bit : to[*at >> 3] & ~bit);
    }
}

/* One ATRAC3 sound unit with a low tone, in the order the decoder reads it (td_put_at3_mono_tone in
   tests/native/hle_thread_selftest.c): id 0x28, one band, no gain points, no tones, one subband, fixed-length codes,
   selector 2, the level, eight times 3. */
static void sc_at3_unit(uint8_t *to, uint32_t level)
{
    static const uint8_t k_bits[7] = {6u, 2u, 3u, 5u, 5u, 1u, 3u}, k_values[7] = {0x28u, 0u, 0u, 0u, 0u, 1u, 2u};
    uint32_t at = 0;
    for (uint32_t i = 0; i < SC_COUNT(k_bits); i++) {
        sc_put(to, &at, k_values[i], k_bits[i]);
    }
    sc_put(to, &at, level, 6u);
    for (uint32_t i = 0; i < 8u; i++) {
        sc_put(to, &at, 3u, 3u);
    }
}

/* ATRAC3+ units: random bits that src/rt/atrac3p decodes to a moderate sound, each with the end mark 11 behind its last
   bit, so that zeros may follow up to the frame's end. The second stereo one is the selftest's and sounds on the left only. */
static const uint8_t k_sc_mono[] = {
    0x02, 0x15, 0xA2, 0x9B, 0xDB, 0xBB, 0xAB, 0x70, 0xB6, 0x67, 0x89, 0x1F, 0x92, 0xB0, 0xAE, 0x29, 0x4C, 0x0A, 0xCD, 0x61, 0x51, 0xC0,
};
static const uint8_t k_sc_stereo[2][24] = {
    {0x20, 0x06, 0x80, 0xDD, 0x81, 0xD1, 0x19, 0x21, 0x54, 0x6C, 0x39, 0xD1, 0x67, 0x35, 0x5A, 0x80, 0xE8, 0xB9, 0x79, 0x0C},
    {0x37, 0x55, 0x3C, 0x62, 0x40, 0x17, 0x21, 0x8C, 0x95, 0x94, 0xAB, 0x2C,
     0x13, 0xEE, 0x79, 0xF3, 0xAD, 0x3A, 0xED, 0xF0, 0x60, 0x60, 0x20, 0x6F},
};

/* Bytes of one channel, and 0 stereo, 1 joint stereo, 2 mono, for ATRAC3's word at +40. They only shape the input here
   (PPSSPP 1.19's table in Core/HLE/sceAudiocodec.cpp); whether a PSP takes the frame is what the rows say. */
static const uint16_t k_sc_at3[16][2] = {
    {0x100, 0}, {0x100, 1}, {0xD4, 0}, {0xD4, 1}, {0xC0, 0}, {0xC0, 1}, {0x98, 0}, {0x98, 1},
    {0x88, 0}, {0x88, 1}, {0x60, 0}, {0x60, 1}, {0x44, 1}, {0x30, 1}, {0xC0, 2}, {0x98, 2},
};

static uint32_t sc_channels(const ScCell *c) { return (uint32_t)c->param >> 10 & 7u; }

/* The next frame for a cell, in s_sc_in. */
static void sc_frame(const ScCell *c, uint32_t kind)
{
    uint8_t *to = s_sc_in;
    memset(s_sc_in, kind == SC_JUNK ? 0xFF : 0, sizeof(s_sc_in));
    if (c->codec == SC_AT3P) {
        const uint32_t bytes = ((c->param & 0x3FFu) + 1u) * 8u, mono = sc_channels(c) == 1u;
        const uint8_t *unit = mono ? k_sc_mono : k_sc_stereo[kind == SC_OTHER];
        const uint32_t size = mono ? sizeof(k_sc_mono) : sizeof(k_sc_stereo[0]);
        if (c->header) {
            const uint8_t k_header[8] = {0x0F, 0xD0, (uint8_t)(c->param >> 8), (uint8_t)c->param};
            memcpy(to, k_header, sizeof(k_header));
            to += sizeof(k_header);
        }
        if (kind <= SC_OTHER) memcpy(to, unit, size < bytes ? size : bytes);
        if (kind == SC_SILENT) to[0] = 0x60;    /* the end mark alone */
    } else if (c->codec == SC_AT3) {
        const uint32_t layout = c->param < 16u ? c->param : 4u;
        const uint32_t half = k_sc_at3[layout][0], mode = k_sc_at3[layout][1];
        if (kind <= SC_OTHER) {
            sc_at3_unit(to, kind == SC_OTHER ? 33u : 39u);
            if (mode == 0u) sc_at3_unit(to + half, kind == SC_OTHER ? 39u : 36u);
        } else if (kind == SC_SILENT) {
            to[0] = 0xA0;
            if (mode == 0u) to[half] = 0xA0;
        }
        if (kind <= SC_SILENT && mode == 1u) to[2u * half - 2u] = 0x0C;    /* the second unit is read backwards */
    } else {
        if (kind <= SC_OTHER) memcpy(to, k_mp3_tone_stereo_frame, MP3_TONE_FRAME_BYTES);
        if (kind == SC_SILENT) memcpy(to, k_mp3_tone_stereo_frame, 4u);    /* a header; all lengths are 0 */
    }
}

/* One Decode: its answer, +8, +28, +36, written. */
static uint32_t sc_decode(const ScCell *c, uint32_t *w)
{
    memset(s_sc_out, (int)(SC_MARK & 0xFFu), sizeof(s_sc_out));
    sceKernelDcacheWritebackInvalidateAll();
    w[0] = SC_CALL(nkCodecDecode(s_sc_work, c->codec));
    sceKernelDcacheWritebackInvalidateAll();
    w[1] = s_sc_work[2];
    w[2] = s_sc_work[7];
    w[3] = s_sc_work[9];
    w[4] = sc_written(s_sc_out, SC_OUT);
    return w[0];
}

static uint32_t sc_changed(const uint32_t *before)
{
    uint32_t bits = 0;
    for (uint32_t i = 0; i < SC_WORK; i++) {
        bits |= (uint32_t)(s_sc_work[i] != before[i]) << i;
    }
    return bits;
}

/* Words 0-19 of a cell. 1 when Init answered 0. */
static int sc_open(const ScCell *c, uint32_t *w)
{
    static const uint8_t k_at3p[13] = {2, 4, 13, 15, 16, 18, 2, 11, 13, 15, 16, 17, 18};
    static const uint8_t k_others[13] = {2, 4, 11, 12, 13, 14, 2, 10, 11, 12, 13, 14, 15};
    const uint8_t *look = c->codec == SC_AT3P ? k_at3p : k_others;
    uint32_t before[SC_WORK];
    memset(s_sc_work, 0, SC_WORK * 4u);
    memset(s_sc_work + SC_WORK, (int)(SC_MARK & 0xFFu), SC_GUARD * 4u);
    s_sc_work[5] = c->zero20 ? 0u : 1u;
    s_sc_work[6] = (uint32_t)(uintptr_t)s_sc_in;
    s_sc_work[8] = (uint32_t)(uintptr_t)s_sc_out;
    s_sc_work[10] = c->codec == SC_AT3P ? (uint32_t)c->param >> 8 | (c->param & 0xFFu) << 8 : c->param;
    s_sc_work[12] = c->header;
    w[0] = s_sc_work[10];
    sc_frame(c, SC_SOUND);
    memcpy(before, s_sc_work, sizeof(before));
    sceKernelDcacheWritebackInvalidateAll();
    w[1] = SC_CALL(nkCodecNeed(s_sc_work, c->codec));
    sceKernelDcacheWritebackInvalidateAll();
    w[2] = sc_changed(before);
    for (uint32_t i = 0; i < 6u; i++) {
        w[3u + i] = s_sc_work[look[i]];
    }
    if (w[1] != 0u || s_sc_work[4] == 0u || s_sc_work[4] > SC_LARGEST) {
        s_sc_work[4] = SC_LARGEST;
    }
    w[9] = SC_CALL(nkCodecMemory(s_sc_work, c->codec));
    if (w[9] != 0u) {
        return 0;
    }
    w[10] = s_sc_work[3] != 0u && s_sc_work[3] == ((s_sc_work[26] + 63u) & ~63u);
    memcpy(before, s_sc_work, sizeof(before));
    sceKernelDcacheWritebackInvalidateAll();
    w[11] = SC_CALL(nkCodecInit(s_sc_work, c->codec));
    sceKernelDcacheWritebackInvalidateAll();
    w[12] = sc_changed(before);
    for (uint32_t i = 0; i < 7u; i++) {
        w[13u + i] = s_sc_work[look[6u + i]];
    }
    return w[11] == 0u;
}

/* Words 35 and 36. 0 when the decoder's memory was not given back. */
static int sc_close(uint32_t *w)
{
    int ok = 1;
    if (w[9] == 0u) {
        w[35] = SC_CALL(nkCodecRelease(s_sc_work));
        ok = w[35] == 0u;
    }
    sceKernelDcacheWritebackInvalidateAll();
    w[36] = (uint32_t)!sc_marked(s_sc_work + SC_WORK, SC_GUARD) | (uint32_t)!sc_marked(s_sc_out + SC_OUT / 4u, SC_GUARD) << 1 |
            (uint32_t)(s_sc_work[3] != 0u || s_sc_work[26] != 0u) << 2;
    return ok;
}

static void sc_keep(uint32_t *to, const uint32_t *from, uint32_t hash)
{
    to[0] = hash;
    memcpy(to + 1, from, 64u * 4u);
}

/* Which -pcm row a cell's second frame fills. */
static uint32_t sc_kept_row(const ScCell *c)
{
    static const ScCell k_kept[6] = {{SC_AT3P, 0x285C, 0, 0}, {SC_AT3P, 0x2422, 0, 0}, {SC_AT3, 0x04, 0, 0},
                                     {SC_AT3, 0x0B, 0, 0}, {SC_AT3, 0x0E, 0, 0}, {SC_MP3, MP3_TONE_FRAME_BYTES, 0, 0}};
    uint32_t i = 0;
    for (; i < 6u && (k_kept[i].codec != c->codec || k_kept[i].param != c->param || c->zero20 || c->header); i++) {
    }
    return i;
}

static int sc_cell(const ScCell *c)
{
    uint32_t w[37];
    hle_arg_fill(w, 37u);
    sc_step();
    if (sc_open(c, w) && (c->codec != SC_AT3P || sc_channels(c) == 1u || sc_channels(c) == 2u)) {
        const uint32_t kept = sc_kept_row(c);
        for (uint32_t i = 0; i < 3u; i++) {
            sc_frame(c, i < 2u ? SC_SOUND : SC_SILENT);
            if (i == 2u) s_sc_work[7] = s_sc_work[9] = HLE_SENTINEL;
            (void)sc_decode(c, w + 20u + i * 5u);
            if (i == 1u && kept < 6u) sc_keep(s_sc_kept[kept], s_sc_out + 256, sc_hash(s_sc_out, w[29] * 2u));
        }
    }
    const int ok = sc_close(w);
    sc_row(w[11], w);
    return ok;
}

static int sc_broken(uint32_t codec, uint32_t param)
{
    static const uint8_t k_kinds[6] = {SC_SOUND, SC_ZEROS, SC_SOUND, SC_JUNK, SC_SOUND, SC_OTHER};
    const ScCell c = {(uint16_t)codec, (uint16_t)param, 0, 0};
    uint32_t w[37], d[30];
    hle_arg_fill(w, 37u);
    hle_arg_fill(d, 30u);
    sc_step();
    if (sc_open(&c, w)) {
        for (uint32_t i = 0; i < 6u; i++) {
            sc_frame(&c, k_kinds[i]);
            (void)sc_decode(&c, d + i * 5u);
        }
    }
    const int ok = sc_close(w);
    sc_row(w[11], d);
    return ok;
}

static int sc_codecs(void)
{
    int ok = 1;
    hle_arg_fill(&s_sc_kept[0][0], 6u * 65u);
    for (uint32_t i = 0; i < SC_COMMON; i++) {
        ok = sc_cell(&k_sc_cells[i]) && ok;
    }
    for (uint32_t i = 0; i < 6u; i++) {
        sc_row(0u, s_sc_kept[i]);
    }
    return ok;
}

static int sc_odd_codecs(void)
{
    int ok = sc_broken(SC_AT3P, 0x285Cu);
    ok = sc_broken(SC_AT3, 0x04u) && ok;
    for (uint32_t i = SC_COMMON; i < SC_COUNT(k_sc_cells); i++) {
        ok = sc_cell(&k_sc_cells[i]) && ok;
    }
    return ok;
}

/* ---- sceMp3 ---- */

enum { SC_TONE, SC_MONO, SC_48000, SC_32000, SC_320K, SC_22050, SC_ID3, SC_BROKEN };

typedef struct ScSong {
    uint32_t kind, frames, start, larger;    /* larger: how often the smallest buffers */
    uint32_t first;                          /* bytes to add at first, 0: all that is asked for */
    int loops;                               /* -2: not set */
} ScSong;

typedef struct ScArgument {
    uint64_t start, end;
    uint8_t *stream;
    int32_t stream_bytes;
    void *pcm;
    int32_t pcm_bytes;
} ScArgument;
_Static_assert(sizeof(ScArgument) == 32u || sizeof(void *) != 4u, "the library's argument block");

static uint8_t s_sc_file[SC_FILE] __attribute__((aligned(64)));
static uint32_t s_sc_file_bytes;
static uint8_t s_sc_stream[2u * SC_STREAM] __attribute__((aligned(64)));
static uint32_t s_sc_pcm[2u * SC_PCM / 4u] __attribute__((aligned(64)));
static uint32_t s_sc_song_kept[3][65];
static uint32_t s_sc_released[16], s_sc_songs;
static uint32_t s_sc_decodes;    /* of the song so far */
static int s_sc_handle = -1, s_sc_ready;

static uint32_t sc_song_kept(uint32_t decode) { return decode < 2u ? decode : decode == 50u ? 2u : 3u; }

/* One frame. `level` lowers it by steps of 1.5 dB. The place of global_gain: four header bytes, 20 bits of side information
   (18 in mono), and 21 bits into each granule's 59 (generate.py beside the tone). */
static uint32_t sc_mp3_frame(uint8_t *to, uint32_t kind, uint32_t level)
{
    /* bytes, header byte 1, header byte 2 */
    static const uint16_t k_forms[6][3] = {{104, 0xFB, 0x10}, {104, 0xFB, 0x10}, {96, 0xFB, 0x14}, {144, 0xFB, 0x18},
                                           {1044, 0xFB, 0xE0}, {208, 0xF3, 0x80}};
    const uint16_t *form = k_forms[kind < SC_ID3 ? kind : SC_TONE];
    const uint32_t mono = kind == SC_MONO;
    const uint8_t *tone = mono ? k_mp3_tone_mono_frame : k_mp3_tone_stereo_frame;
    memset(to, 0, form[0]);
    memcpy(to, tone, kind == SC_22050 ? 4u : form[0] < MP3_TONE_FRAME_BYTES ? form[0] : MP3_TONE_FRAME_BYTES);
    to[1] = (uint8_t)form[1];
    to[2] = (uint8_t)form[2];
    for (uint32_t i = 0; kind != SC_22050 && i < (mono ? 2u : 4u); i++) {
        uint32_t at = 32u + (mono ? 18u : 20u) + 59u * i + 21u;
        sc_put(to, &at, (!mono && (i & 1u) ? 194u : 198u) - level, 8u);
    }
    return form[0];
}

static void sc_build(const ScSong *song)
{
    uint32_t at = 0;
    memset(s_sc_file, 0, sizeof(s_sc_file));
    if (song->kind == SC_ID3) {
        memcpy(s_sc_file, k_mp3_tone_id3_prefix, sizeof(k_mp3_tone_id3_prefix));
        at = sizeof(k_mp3_tone_id3_prefix);
    }
    for (uint32_t i = 0; i < song->frames; i++) {
        uint8_t *to = s_sc_file + at;
        uint32_t bytes = sc_mp3_frame(to, song->kind, i % 16u);
        if (song->kind == SC_BROKEN) {
            uint32_t length = 32u + 20u + 12u;
            if (i == 10u) memset(to, 0, 4u);
            if (i == 15u) sc_put(to, &length, 511u, 9u);
            if (i == 20u) {
                bytes /= 2u;
                memset(to + bytes, 0, bytes);
            }
        }
        at += bytes;
    }
    s_sc_file_bytes = at;
}

/* Every call with a handle, in the order of the bad- rows. */
static uint32_t sc_ask(uint32_t op, int handle)
{
    static uint8_t *to;
    static int16_t *pcm;
    static int bytes, from;
    switch (op) {
    case 0: return SC_CALL(nkMp3Needed(handle));
    case 1: return SC_CALL(nkMp3Info(handle, &to, &bytes, &from));
    case 2: return SC_CALL(nkMp3Sum(handle));
    case 3: return SC_CALL(nkMp3Loops(handle));
    case 4: return SC_CALL(nkMp3Max(handle));
    case 5: return SC_CALL(nkMp3Rate(handle));
    case 6: return SC_CALL(nkMp3BitRate(handle));
    case 7: return SC_CALL(nkMp3Channels(handle));
    case 8: return SC_CALL(nkMp3Frames(handle));
    case 9: return SC_CALL(nkMp3Version(handle));
    case 10: return SC_CALL(nkMp3Notify(handle, 0));
    case 11: return SC_CALL(nkMp3LoopsSet(handle, 0));
    case 12: return SC_CALL(nkMp3Rewind(handle));
    case 13: return SC_CALL(nkMp3Seek(handle, 0u));
    case 14: return SC_CALL(nkMp3Init(handle));
    case 15: return SC_CALL(nkMp3Decode(handle, &pcm));
    default: return SC_CALL(nkMp3Release(handle));
    }
}

typedef struct ScInfo {
    uint32_t answer, place, bytes, from;    /* place: an offset in the stream buffer, all ones for NULL */
} ScInfo;

static ScInfo sc_info(void)
{
    uint8_t *to = (uint8_t *)(uintptr_t)HLE_SENTINEL;
    int bytes = (int)HLE_SENTINEL, from = (int)HLE_SENTINEL;
    ScInfo f;
    f.answer = SC_CALL(nkMp3Info(s_sc_handle, &to, &bytes, &from));
    f.place = to == NULL ? 0xFFFFFFFFu
              : (uintptr_t)to == HLE_SENTINEL ? HLE_SENTINEL : (uint32_t)((uintptr_t)to - (uintptr_t)s_sc_stream);
    f.bytes = (uint32_t)bytes;
    f.from = (uint32_t)from;
    return f;
}

static void sc_state(uint32_t *w)
{
    w[0] = sc_ask(0u, s_sc_handle);
    const ScInfo f = sc_info();
    w[1] = f.place;
    w[2] = f.bytes;
    w[3] = f.from;
    for (uint32_t op = 2u; op < 10u; op++) {
        w[2u + op] = sc_ask(op, s_sc_handle);
    }
    w[12] = sc_ask(0u, s_sc_handle);
}

/* Adds what the library asks for, `cap` bytes at most, and never outside the file or the buffer. The bytes it added. */
static uint32_t sc_feed(uint32_t cap, uint32_t *notified)
{
    const ScInfo f = sc_info();
    uint32_t n = f.bytes;
    if (f.answer != 0u || f.place >= sizeof(s_sc_stream) || f.from >= s_sc_file_bytes || (int)n <= 0) {
        return 0u;
    }
    if (n > sizeof(s_sc_stream) - f.place) n = sizeof(s_sc_stream) - f.place;
    if (n > s_sc_file_bytes - f.from) n = s_sc_file_bytes - f.from;
    if (n > cap) n = cap;
    memcpy(s_sc_stream + f.place, s_sc_file + f.from, n);
    sceKernelDcacheWritebackInvalidateAll();
    *notified = SC_CALL(nkMp3Notify(s_sc_handle, (int)n));
    return n;
}

/* Feeds, bytes, the last Notify's answer. With a cap there is one feed. */
static void sc_feeds(uint32_t cap, uint32_t *w)
{
    w[0] = w[1] = 0u;
    for (; w[0] < (cap ? 1u : 4u) && sc_ask(0u, s_sc_handle) == 1u;) {
        const uint32_t n = sc_feed(cap ? cap : SC_FILE, &w[2]);
        if (n == 0u) {
            break;
        }
        w[0]++;
        w[1] += n;
    }
}

static uint32_t sc_reserve(uint32_t start, uint32_t end, uint8_t *stream, uint32_t stream_bytes, void *pcm, uint32_t pcm_bytes)
{
    static ScArgument a;
    a = (ScArgument){start, end, stream, (int32_t)stream_bytes, pcm, (int32_t)pcm_bytes};
    return SC_CALL(nkMp3Reserve(&a));
}

static uint32_t sc_reserve_song(uint32_t start, uint32_t larger)
{
    memset(s_sc_stream, 0, sizeof(s_sc_stream));
    memset(s_sc_pcm, (int)(SC_MARK & 0xFFu), sizeof(s_sc_pcm));
    sceKernelDcacheWritebackInvalidateAll();
    const uint32_t handle = sc_reserve(start, s_sc_file_bytes, s_sc_stream, larger * SC_STREAM, s_sc_pcm, larger * SC_PCM);
    s_sc_handle = (int)handle;
    s_sc_ready = 0;
    s_sc_decodes = 0;
    return handle;
}

static void sc_song_open(const ScSong *song)
{
    uint32_t w[46];
    hle_arg_fill(w, 46u);
    sc_step();
    sc_build(song);
    w[0] = sc_reserve_song(song->start, song->larger);
    if (s_sc_handle >= 0) {
        sc_state(w + 1);
        sc_feeds(song->first, w + 14);
        sc_state(w + 17);
        w[30] = SC_CALL(nkMp3Init(s_sc_handle));
        s_sc_ready = w[30] == 0u;
        sc_state(w + 31);
        if (song->loops != -2) w[44] = SC_CALL(nkMp3LoopsSet(s_sc_handle, song->loops));
        w[45] = sc_ask(3u, s_sc_handle);
    }
    sc_row(w[30], w);
}

static void sc_play(uint32_t feed)
{
    uint32_t w[60];
    hle_arg_fill(w, 60u);
    sc_step();
    for (uint32_t i = 0; s_sc_ready && i < 6u; i++, s_sc_decodes++) {
        uint32_t *d = w + i * 10u;
        int16_t *pcm = (int16_t *)(uintptr_t)HLE_SENTINEL;
        memset(s_sc_pcm, (int)(SC_MARK & 0xFFu), sizeof(s_sc_pcm));
        sceKernelDcacheWritebackInvalidateAll();
        d[0] = SC_CALL(nkMp3Decode(s_sc_handle, &pcm));
        sceKernelDcacheWritebackInvalidateAll();
        d[1] = (uintptr_t)pcm == HLE_SENTINEL ? HLE_SENTINEL : (uint32_t)((uintptr_t)pcm - (uintptr_t)s_sc_pcm);
        if (d[1] < sizeof(s_sc_pcm) && (d[1] & 3u) == 0u) {
            const uint32_t left = sizeof(s_sc_pcm) - d[1];
            const uint32_t *from = s_sc_pcm + d[1] / 4u;
            d[2] = sc_written(from, left) | (uint32_t)(sc_written(s_sc_pcm, d[1]) != 0u) << 31;
            d[3] = sc_hash(from, (int)d[0] > 0 && d[0] <= left ? d[0] : left < SC_PCM / 2u ? left : SC_PCM / 2u);
            if (sc_song_kept(s_sc_decodes) < 3u && left >= 256u) sc_keep(s_sc_song_kept[sc_song_kept(s_sc_decodes)], from, d[3]);
        }
        d[4] = sc_ask(0u, s_sc_handle);
        const ScInfo f = sc_info();
        d[5] = f.place;
        d[6] = f.bytes;
        d[7] = f.from;
        d[8] = sc_ask(2u, s_sc_handle);
        d[9] = sc_ask(3u, s_sc_handle);
        if (feed && d[4] == 1u) {
            uint32_t notified;
            (void)sc_feed(SC_FILE, &notified);
        }
    }
    sc_row(w[0], w);
}

static void sc_song_close(void)
{
    uint32_t answer = HLE_SENTINEL;
    if (s_sc_handle >= 0) answer = SC_CALL(nkMp3Release(s_sc_handle));
    if (s_sc_songs < SC_COUNT(s_sc_released)) s_sc_released[s_sc_songs++] = answer;
    s_sc_handle = -1;
    s_sc_ready = 0;
}

static void sc_song(const ScSong *song, uint32_t rows)
{
    sc_song_open(song);
    for (uint32_t i = 0; i < rows; i++) {
        sc_play(1u);
    }
    sc_song_close();
}

/* `call`: 0 ResetPlayPosition, 1 the one by frame, 2 none. Then the song is fed again. */
static void sc_reset(uint32_t call, uint32_t frame)
{
    uint32_t w[18];
    hle_arg_fill(w, 18u);
    sc_step();
    if (s_sc_ready) {
        if (call == 0u) w[0] = SC_CALL(nkMp3Rewind(s_sc_handle));
        if (call == 1u) w[0] = SC_CALL(nkMp3Seek(s_sc_handle, frame));
        sc_state(w + 1);
        sc_feeds(0u, w + 14);
        w[17] = sc_ask(0u, s_sc_handle);
    }
    sc_row(w[0], w);
}

/* A program that declares no SDK version: which rates it gets. */
static int sc_old_songs(void)
{
    static const ScSong k_songs[3] = {{SC_TONE, 10, 0, 1, 0, 0}, {SC_48000, 10, 0, 1, 0, 0}, {SC_32000, 10, 0, 1, 0, 0}};
    uint32_t w[4];
    sc_step();
    sc_build(&k_songs[0]);
    w[0] = sc_reserve_song(0u, 1u);
    if (s_sc_handle >= 0) (void)sc_ask(16u, s_sc_handle);
    w[1] = SC_CALL(nkMp3InitResource());
    w[2] = SC_CALL(nkMp3InitResource());
    sc_row(w[1], w);
    s_sc_songs = 0;
    hle_arg_fill(s_sc_released, SC_COUNT(s_sc_released));
    for (uint32_t i = 0; i < SC_COUNT(k_songs); i++) {
        sc_song(&k_songs[i], 1u);
    }
    sc_step();
    memcpy(w, s_sc_released, 3u * 4u);
    w[3] = SC_CALL(nkMp3TermResource());
    sc_row(w[3], w);
    sc_step();
    w[0] = (uint32_t)nkSdkVersion();
    w[1] = (uint32_t)nkSdkDeclare606(0x06060010);
    w[2] = (uint32_t)nkSdkVersion();
    sc_row(w[1], w);
    return 1;
}

static int sc_songs(void)
{
    static const ScSong k_song = {SC_TONE, 100, 0, 1, 0, 0}, k_loop = {SC_TONE, 20, 0, 1, 0, -2},
                        k_loop2 = {SC_TONE, 20, 0, 1, 0, 2}, k_under = {SC_TONE, 100, 0, 1, 1040, 0},
                        k_broken = {SC_BROKEN, 30, 0, 1, 0, 0}, k_reset = {SC_TONE, 40, 0, 1, 0, 0},
                        k_big = {SC_TONE, 100, 0, 2, 0, 0}, k_start = {SC_TONE, 20, 1040, 1, 0, -2},
                        k_id3 = {SC_ID3, 10, 0, 1, 0, 0};
    static const uint32_t k_resets[5] = {0u, 10u, 39u, 40u, 0xFFFFFFFFu};
    uint32_t w[1];
    sc_step();
    w[0] = SC_CALL(nkMp3InitResource());
    sc_row(w[0], w);
    s_sc_songs = 0;
    hle_arg_fill(s_sc_released, SC_COUNT(s_sc_released));
    hle_arg_fill(&s_sc_song_kept[0][0], 3u * 65u);
    sc_song(&k_song, 18u);
    for (uint32_t i = 0; i < 3u; i++) {
        sc_row(0u, s_sc_song_kept[i]);
    }
    sc_song(&k_loop, 5u);
    sc_song(&k_loop2, 12u);

    sc_song_open(&k_under);
    for (uint32_t i = 0; i < 3u; i++) {
        sc_play(0u);
    }
    sc_reset(2u, 0u);
    sc_play(1u);
    sc_play(1u);
    sc_song_close();

    sc_song(&k_broken, 6u);

    sc_song_open(&k_reset);
    sc_play(1u);
    for (uint32_t i = 0; i < SC_COUNT(k_resets); i++) {
        sc_reset(i != 0u, k_resets[i]);
        sc_play(1u);
    }
    sc_song_close();

    sc_song(&k_big, 2u);
    sc_song(&k_start, 3u);
    sc_song(&k_id3, 2u);
    for (uint32_t kind = SC_48000; kind <= SC_22050; kind++) {
        const ScSong song = {kind, 10, 0, 1, 0, 0};
        sc_song(&song, 1u);
    }
    const ScSong mono = {SC_MONO, 10, 0, 1, 0, 0};
    sc_song(&mono, 1u);
    sc_row(0u, s_sc_released);
    return 1;
}

/* ---- times ---- */

static volatile uint32_t s_sc_count, s_sc_quit;

/* The weaker thread. It runs whenever the worker and the system leave it the processor. */
static int sc_witness(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    for (; !s_sc_quit;) {
        sc_go();
        s_sc_count++;
    }
    return 0;
}

static ScCell s_sc_timed;

static int sc_time_empty(void) { return 0; }
static int sc_time_wait(void) { return sceKernelDelayThread(SC_WAIT_US); }
static int sc_time_loop(void)
{
    for (const uint32_t from = sc_now(); sc_now() - from < SC_WAIT_US;) {
    }
    return 0;
}
static int sc_time_codec(void) { return nkCodecDecode(s_sc_work, s_sc_timed.codec); }
static int16_t *s_sc_half;
static int sc_time_mp3(void) { return nkMp3Decode(s_sc_handle, &s_sc_half); }

static void sc_sorted(uint32_t *list, uint32_t used, uint32_t value)
{
    for (; used > 0u && list[used - 1u] > value; used--) {
        list[used] = list[used - 1u];
    }
    list[used] = value;
}

/* Nine words. Nothing is written to the log, and nothing is fed, between the two looks at the clock. */
static void sc_time(int (*call)(void), uint32_t *w)
{
    uint32_t us[SC_ROUNDS], counts[SC_ROUNDS], notified;
    w[1] = 0u;
    for (uint32_t i = 0; i < SC_ROUNDS + 3u; i++) {
        if (call == sc_time_mp3 && sc_ask(0u, s_sc_handle) == 1u) (void)sc_feed(SC_FILE, &notified);
        memset(s_sc_out, (int)(SC_MARK & 0xFFu), sizeof(s_sc_out));
        memset(s_sc_pcm, (int)(SC_MARK & 0xFFu), sizeof(s_sc_pcm));
        sceKernelDcacheWritebackInvalidateAll();
        sc_begin(SC_CALL_US);
        const uint32_t count = s_sc_count, from = sc_now();
        const int answer = call();
        const uint32_t to = sc_now(), counted = s_sc_count;
        w[8] = sc_end((uint32_t)answer);
        if (i < 3u) {
            continue;
        }
        w[1] += answer < 0;
        sc_sorted(us, i - 3u, to - from);
        sc_sorted(counts, i - 3u, counted - count);
    }
    sceKernelDcacheWritebackInvalidateAll();
    w[0] = SC_ROUNDS;
    for (uint32_t k = 0; k < 3u; k++) {
        const uint32_t at = k * (SC_ROUNDS - 1u) / 2u;
        w[2u + k] = us[at];
        w[5u + k] = counts[at];
    }
}

static int sc_time_rows(void)
{
    static const ScCell k_cells[] = {{SC_AT3P, 0x282E, 0, 0}, {SC_AT3P, 0x285C, 0, 0}, {SC_AT3P, 0x28FF, 0, 0},
                                     {SC_AT3P, 0x242E, 0, 0}, {SC_AT3, 0x04, 0, 0}, {SC_AT3, 0x0B, 0, 0},
                                     {SC_AT3, 0x0E, 0, 0}, {SC_MP3, MP3_TONE_FRAME_BYTES, 0, 0}};
    static const ScSong k_song = {SC_TONE, 100, 0, 1, 0, -1};
    uint32_t w[37];
    int ok = 1;
    sc_step();
    sc_time(sc_time_empty, w);
    sc_time(sc_time_wait, w + 9);
    sc_time(sc_time_loop, w + 18);
    sc_row(0u, w);
    for (uint32_t i = 0; i < SC_COUNT(k_cells); i++) {
        uint32_t t[13];
        hle_arg_fill(w, 37u);
        hle_arg_fill(t, 13u);
        sc_step();
        s_sc_timed = k_cells[i];
        if (sc_open(&s_sc_timed, w)) {
            sc_time(sc_time_codec, t);
            t[9] = s_sc_work[7];
            t[10] = s_sc_work[9];
            t[11] = sc_written(s_sc_out, SC_OUT);
            t[12] = sc_hash(s_sc_out, t[11] * 2u);
        }
        ok = sc_close(w) && ok;
        sc_row(w[11], t);
    }
    hle_arg_fill(w, 13u);
    sc_step();
    sc_build(&k_song);
    if ((int)sc_reserve_song(0u, 1u) >= 0) {
        sc_feeds(0u, w);
        hle_arg_fill(w, 3u);
        if (SC_CALL(nkMp3Init(s_sc_handle)) == 0u) {
            sc_time(sc_time_mp3, w);
            w[9] = sc_ask(2u, s_sc_handle);
            w[10] = sc_ask(3u, s_sc_handle);
            w[11] = sc_written(s_sc_pcm, sizeof(s_sc_pcm));
            w[12] = sc_hash(s_sc_pcm, sizeof(s_sc_pcm));
        }
    }
    sc_row(w[8], w);
    sc_song_close();
    return ok;
}

static uint32_t sc_clock_row(int cpu, int bus)
{
    uint32_t w[3];
    sc_step();
    w[0] = SC_CALL(nkClockSet(cpu, cpu, bus));
    w[1] = (uint32_t)nkClockCpu();
    w[2] = (uint32_t)nkClockBus();
    sc_row(w[0], w);
    return w[0];
}

static int sc_times(void)
{
    const int cpu = nkClockCpu(), bus = nkClockBus();
    s_sc_quit = 0;
    const SceUID witness = sceKernelCreateThread("nk-witness", sc_witness, 0x50, 0x1000, THREAD_ATTR_USER, NULL);
    if (witness < 0 || sceKernelStartThread(witness, 0, NULL) < 0) {
        return 0;
    }
    int ok = sc_time_rows();
    (void)sc_clock_row(333, 166);
    ok = sc_time_rows() && ok;
    ok = sc_clock_row(cpu, bus) == 0u && ok;
    s_sc_quit = 1;
    SceUInt wait = SC_CALL_US;
    return sceKernelWaitThreadEnd(witness, &wait) >= 0 && sceKernelDeleteThread(witness) >= 0 && ok;
}

/* ---- the calls a library might not check ---- */

static void sc_bad_row(int handle)
{
    uint32_t w[17];
    sc_step();
    for (uint32_t op = 0; op < 17u; op++) {
        w[op] = sc_ask(op, handle);
    }
    sc_row(w[0], w);
}

static int sc_early(void)
{
    static const ScSong k_song = {SC_TONE, 20, 0, 1, 0, 0};
    uint32_t w[17];
    hle_arg_fill(w, 17u);
    sc_step();
    sc_build(&k_song);
    w[0] = sc_reserve_song(0u, 1u);
    if (s_sc_handle < 0) {
        return 0;
    }
    w[1] = sc_ask(15u, s_sc_handle);
    w[2] = sc_ask(12u, s_sc_handle);
    w[3] = sc_ask(13u, s_sc_handle);
    w[4] = sc_ask(14u, s_sc_handle);
    (void)sc_feed(100u, &w[5]);
    w[6] = sc_ask(14u, s_sc_handle);
    (void)sc_feed(940u, &w[7]);
    w[8] = sc_ask(14u, s_sc_handle);
    w[9] = sc_ask(15u, s_sc_handle);
    w[10] = sc_ask(16u, s_sc_handle);
    memset(s_sc_file, 0, sizeof(s_sc_file));
    w[11] = sc_reserve_song(0u, 1u);
    if (s_sc_handle < 0) {
        return 0;
    }
    (void)sc_feed(1040u, &w[12]);
    w[13] = sc_ask(14u, s_sc_handle);
    w[14] = sc_ask(5u, s_sc_handle);
    w[15] = sc_ask(15u, s_sc_handle);
    w[16] = sc_ask(16u, s_sc_handle);
    sc_row(w[8], w);
    return 1;
}

static int sc_edges(void)
{
    static const ScSong k_song = {SC_TONE, 20, 0, 1, 0, 0};
    uint32_t w[26], failed = 0;
    if (!sc_early()) {
        return 0;
    }

    sc_step();
    w[0] = sc_reserve(0u, 1040u, s_sc_stream, SC_STREAM - 1u, s_sc_pcm, SC_PCM);
    w[1] = sc_reserve(0u, 1040u, s_sc_stream, SC_STREAM, s_sc_pcm, SC_PCM - 1u);
    w[2] = sc_reserve(1040u, 1040u, s_sc_stream, SC_STREAM, s_sc_pcm, SC_PCM);
    w[3] = sc_reserve(1040u, 0u, s_sc_stream, SC_STREAM, s_sc_pcm, SC_PCM);
    w[4] = sc_reserve(0u, 1040u, NULL, SC_STREAM, s_sc_pcm, SC_PCM);
    w[5] = sc_reserve(0u, 1040u, s_sc_stream, SC_STREAM, NULL, SC_PCM);
    for (uint32_t i = 0; i < 6u; i++) {
        if ((int)w[i] >= 0) (void)sc_ask(16u, (int)w[i]);
    }
    sc_row(w[0], w);

    sc_step();
    for (uint32_t i = 0; i < 3u; i++) {
        w[i] = sc_reserve_song(0u, 1u);
    }
    for (uint32_t i = 0; i < 3u; i++) {
        if ((int)w[i] >= 0) failed += sc_ask(16u, (int)w[i]) != 0u;
    }
    w[3] = failed;
    sc_row(w[2], w);

    hle_arg_fill(w, 26u);
    sc_step();
    sc_build(&k_song);
    w[0] = SC_CALL(nkMp3Reserve(NULL));
    if ((int)w[0] >= 0) {
        uint32_t at = 0;
        sceKernelDcacheWritebackInvalidateAll();
        w[1] = SC_CALL(nkMp3LowInit((int)w[0], s_sc_file));
        for (uint32_t i = 0; w[1] == 0u && i < 6u; i++) {
            static uint32_t used, bytes;
            uint32_t *d = w + 2u + i * 4u;
            used = bytes = HLE_SENTINEL;
            memset(s_sc_pcm, (int)(SC_MARK & 0xFFu), sizeof(s_sc_pcm));
            sceKernelDcacheWritebackInvalidateAll();
            d[0] = SC_CALL(nkMp3LowDecode((int)w[0], s_sc_file + at, &used, (int16_t *)s_sc_pcm, &bytes));
            sceKernelDcacheWritebackInvalidateAll();
            d[1] = used;
            d[2] = bytes;
            d[3] = sc_written(s_sc_pcm, sizeof(s_sc_pcm));
            at += MP3_TONE_FRAME_BYTES;
        }
        (void)sc_ask(16u, (int)w[0]);
    }
    sc_row(w[1], w);

    /* Handle 0 is held and plays; 1 is asked. */
    (void)sc_reserve_song(0u, 1u);
    if (s_sc_handle != 0) {
        return 0;
    }
    sc_feeds(0u, w);
    (void)sc_ask(14u, 0);
    sc_bad_row(1);
    (void)sc_ask(16u, 0);
    sc_bad_row(0);
    sc_bad_row(2);
    sc_bad_row(-1);
    sc_bad_row(0x7FFFFFFF);

    hle_arg_fill(w, 7u);
    sc_step();
    const int held = (int)sc_reserve_song(0u, 1u);
    w[0] = SC_CALL(nkMp3TermResource());
    w[1] = SC_CALL(nkMp3TermResource());
    w[2] = sc_reserve_song(0u, 1u);
    if (s_sc_handle >= 0) w[3] = sc_ask(16u, s_sc_handle);
    w[4] = sc_ask(16u, held);
    w[5] = SC_CALL(nkMp3InitResource());
    w[6] = SC_CALL(nkMp3TermResource());
    sc_row(w[0], w);
    return 1;
}

/* ---- the run ---- */

static const int k_sc_modules[3] = {PSP_AV_MODULE_AVCODEC, PSP_AV_MODULE_MPEGBASE, PSP_AV_MODULE_MP3};
static uint32_t s_sc_loads[3];

static int sc_control(void)
{
    static const struct {
        const void *stub;
        uint32_t nid;
    } k_codec[] = {{(const void *)nkCodecNeed, 0x9D3F790Cu}, {(const void *)nkCodecMemory, 0x3A20A200u},
                   {(const void *)nkCodecInit, 0x5B37EB1Du}, {(const void *)nkCodecDecode, 0x70A703F8u},
                   {(const void *)nkCodecRelease, 0x29681260u}},
      k_mp3[] = {{(const void *)nkMp3InitResource, 0x35750070u}, {(const void *)nkMp3TermResource, 0x3C2FA058u},
                 {(const void *)nkMp3Reserve, 0x07EC321Au}, {(const void *)nkMp3Release, 0xF5478233u},
                 {(const void *)nkMp3Init, 0x44E07129u}, {(const void *)nkMp3Decode, 0xD021C0FBu},
                 {(const void *)nkMp3Needed, 0xD0A56296u}, {(const void *)nkMp3Info, 0xA703FE0Fu},
                 {(const void *)nkMp3Notify, 0x0DB149F4u}, {(const void *)nkMp3Rewind, 0x2A368661u},
                 {(const void *)nkMp3Seek, 0x0840E808u}, {(const void *)nkMp3Sum, 0x354D27EAu},
                 {(const void *)nkMp3Loops, 0xD8F54A51u}, {(const void *)nkMp3LoopsSet, 0x3CEF484Fu},
                 {(const void *)nkMp3Max, 0x87C263D1u}, {(const void *)nkMp3Channels, 0x7F696782u},
                 {(const void *)nkMp3BitRate, 0x87677E40u}, {(const void *)nkMp3Rate, 0x8F450998u},
                 {(const void *)nkMp3Frames, 0x3548AEC8u}, {(const void *)nkMp3Version, 0xAE6D2027u},
                 {(const void *)nkMp3LowInit, 0x1B839B83u}, {(const void *)nkMp3LowDecode, 0xE3EE2C81u},
                 {(const void *)nkSdkVersion, 0xFC114573u}, {(const void *)nkSdkDeclare606, 0x358CA1BBu}};
    uint32_t w[10];
    hle_arg_fill(w, 10u);
    sc_step();
    for (uint32_t i = 0; i < 3u; i++) {
        w[i] = s_sc_loads[i] = SC_LOAD(sceUtilityLoadAvModule(k_sc_modules[i]));
    }
    w[3] = w[4] = 0u;
    for (uint32_t i = 0; i < SC_COUNT(k_codec); i++) {
        w[3] |= (uint32_t)(mv_linked(k_codec[i].stub, k_codec[i].nid) == 1u) << i;
    }
    for (uint32_t i = 0; i < SC_COUNT(k_mp3); i++) {
        w[4] |= (uint32_t)(mv_linked(k_mp3[i].stub, k_mp3[i].nid) == 1u) << i;
    }
    if (w[3] & 1u) {
        memset(s_sc_work, 0, sizeof(s_sc_work));
        w[5] = SC_CALL(nkCodecNeed(s_sc_work, 0x1006));
        w[6] = SC_CALL(nkCodecNeed(s_sc_work, 0xFFF));
    }
    w[7] = (uint32_t)nkClockCpu();
    w[8] = (uint32_t)nkClockBus();
    w[9] = (w[4] >> 22 & 1u) ? (uint32_t)nkSdkVersion() : HLE_SENTINEL;
    const int ok = w[3] == 0x1Fu && w[4] == 0xFFFFFFu && (int)w[5] < 0 && (int)w[6] < 0;
    sc_go();
    s_arg_next++;
    hle_record("control", ok ? "PASS" : "FAIL", w[3], w, 10u);
    return ok;
}

static int sc_unload(void)
{
    uint32_t w[3];
    int ok = 1;
    hle_arg_fill(w, 3u);
    hle_arg_skip_to(k_sc_rows, SC_COUNT(k_sc_rows) - 1u);
    sc_step();
    for (uint32_t i = 3u; i-- > 0u;) {
        if (s_sc_loads[i] == 0u) {
            w[2u - i] = SC_LOAD(sceUtilityUnloadAvModule(k_sc_modules[i]));
            ok = w[2u - i] == 0u && ok;
        }
    }
    sc_row(w[0], w);
    return ok;
}

static struct {
    int (*part)(void);
    volatile int answer;
} s_sc_part;

static int sc_worker(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    s_sc_part.answer = s_sc_part.part();
    return 0;
}

/* A part's answer, or 0 when its thread could not be made. Main is stronger than the worker, so it can look at any time. */
static int sc_within_time(int (*part)(void), uint32_t started)
{
    const SceUID worker = sceKernelCreateThread("nk-sound-codecs", sc_worker, 0x28, 0x8000, THREAD_ATTR_USER, NULL);
    if (worker < 0) {
        return 0;
    }
    s_sc_part.part = part;
    s_sc_part.answer = 0;
    if (sceKernelStartThread(worker, 0, NULL) < 0) {
        (void)sceKernelDeleteThread(worker);
        return 0;
    }
    for (;;) {
        SceUInt look = SC_LOOK_US;
        const uint32_t ended = (uint32_t)sceKernelWaitThreadEnd(worker, &look);
        if ((int)ended >= 0) {
            break;
        }
        const uint32_t now = sc_now();
        if (ended != MV_WAIT_TIMEOUT || now - started >= SC_LIMIT_US ||
            (s_sc_calling && now - s_sc_began >= s_sc_allowed)) {
            hle_need_restart(HLE_STEP_LINE("worker-timeout") HLE_STEP_LINE("restart-needed"));
            return 0;
        }
    }
    return sceKernelDeleteThread(worker) < 0 ? 0 : s_sc_part.answer;
}

/* A part that fails ends the run, but the modules are unloaded. */
static int hle_run(void)
{
    static int (*const parts[])(void) = {sc_control, sc_old_songs, sc_codecs, sc_songs, sc_times, sc_odd_codecs,
                                        sc_edges};
    const uint32_t started = sc_now();
    int ok = 1;
    for (uint32_t i = 0; ok && i < SC_COUNT(parts); i++) {
        ok = sc_within_time(parts[i], started);
    }
    if (s_hle_restart_needed) {
        return 0;    /* no row after it: the run has failed */
    }
    return sc_within_time(sc_unload, started) && ok;
}

#endif /* HLE_CASE_SOUND_CODECS */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_MPEG_SIZES

/* #302, #286, #6301: movies that are not 480x272. Which picture sizes the YCbCr calls take; where sceMpegAvcCsc reads its
   bytes when the width is an odd number of 16-pixel strips; what a mode 2 buffer holds; what happens when a movie's data
   ends early; and what the movie calls cost. Every movie is the project's own and made in RAM (mv_build_movie). No file is
   read, nothing is shown or played.

   All parts share one deadline, and no call may take longer than five seconds (a module load ten). A late worker is never
   ended and starts nothing new (mz_go); the program then stays loaded and asks for a restart. No decode goes into a mode 3
   buffer: the second one never returned (boots 145 and 152). The CPU runs at the clock it was started with and, between
   clock-333 and clock-back, at 333 MHz. The 557,056 bytes of video memory that t-csc writes are put back.

   A word is HLE_SENTINEL when its call was not made or did not write it. Destinations hold 0x5A5A5A5A before a conversion,
   YCbCr buffers 0xA5. A hash is FNV-1a over 32-bit words. A "picture" below is what a decode said it gave; its number is
   the place in the movie, 0 first, told by its one grey, and 0xFFFFFFFF stands for a grey that no picture has. A list of
   numbers has one hex digit for each, the first lowest, in two words; F is no number, and unused digits are F too.
   "Uneven" counts the pixels that differ from the first one. Rows:

   - control (14): the loads of AVCODEC and MPEGBASE; 1 when all calls are linked; the SDK version before, the answer to
     declaring 0x06060010, the version after; sceMpegInit; the sizes for the ring (32 packs) and the handle; how far a handle
     came (2 is right); the size query for mode 0, which must fail, and for 480x272 in mode 1; the CPU and bus clock in MHz.
     FAIL, and nothing after it, when a call is not linked or a mode 0 is taken.
   - q<mode>-... (35), sceMpegAvcQueryYCbCrSize for 32 sizes: a bit for each that did not get 0; the first such answer; how
     many got a third one; then the 32 size words, -1 before each call. widths: 16, 32 ... 512 by 272. heights: 480 by 16, 32
     ... 512. narrow: 1 to 32 by 32. low: 32 by 1 to 32. real: k_mz_real.
   - init<mode>-<n> (57), sceMpegAvcInitYCbCr for three sizes of k_mz_inits each, 19 words: the answer, how many bytes of the
     buffer changed, the last of them, the words 0 to 15 of the buffer. A word that points into it is 0xB0000000 + offset.
   - grey (66), tint (66): on a handle that decoded: conversions that did not answer 0; equal neighbours among the values
     used below; then grey: the red byte for Y 0 to 255 with both colours 128. tint: the blue bytes for Cb = Cr = 64 to 191
     with Y 126, then the red ones. Four to a word, the first lowest.
   - y-<size> (66), c-<size> (66): a picture of that size made by hand. Its header has the two size words and eight plane
     pointers, as a decode into mode 1 leaves it, but they go to eight areas of the program: luma plane k at k * 0x8800,
     chroma plane k at (k - 4) * 0x4400 of the other kind. Each byte names its place, in three passes for Y and four for the
     colours, so a pixel tells which byte it was made from.
     y-: the answer; pixels changed; pixels whose byte has no name; the place of (0, 2) less that of (0, 0) = step; pixels
     not at place(strip, row & 1) + (row >> 1) * step + column in the strip; the places' hash; then for each strip of
     16 pixels the places of its first pixel in the rows 0 and 1. c-: the answer; pixels without a name; step, as above but for
     rows 4 and 0; pixels not at place(strip, row >> 1 & 1) + (row >> 2) * step + (column >> 1) * 2; pixels whose Cr byte is not
     the one behind their Cb byte; hash; for each strip the Cb places of its first pixel in the rows 0 and 2.
   - r-... (63): seven ranges of k_mz_ranges, nine words each: the answer; pixels changed, the first and the last (512 to a
     row); pixels without a name; the places of Y for the pixels (0, 0), (0, 1), (0, 2) and the last one of the range.
   - c16-<n> (54): three of k_mz_16 in the 5650 format, one grey, over 0xA5A5; 18 words each: the answer; halfwords changed,
     the first and the last; how many runs row 0 has, then start and length of five
     (the 1024 halfwords of rows 0 and 1); the same from row 17 on with one run.
   - d-<movie> (38): k_mz_movies. Five pictures: 0 and 1 name their columns and rows in Y, 2 and 3 in both colours, 4 is one
     grey. How far the handle came (5); the size query's answer and word; Init; five decodes; the pictures they gave, a hex
     digit each; the stop and its pictures; after picture 0 the buffer's words 0, 1 and 4 to 11, how many of its bytes
     changed since Init and the last one; sceMpegAvcDecodeDetail and its words 0 to 12, word 10, a pointer, as 1.
     -rgb: sceMpegAvcDecode instead, no buffer.
   - d-<movie>-seen (47): what those pictures look like, converted whole. For 0 to 3: the conversion's answer, pixels that
     are not what the movie has there, the first of them (row << 16 | column), its value; then what the first pixel of each
     strip (0 and 2, 32 bytes) or of each 16 rows (1 and 3, 20 bytes) holds: its Y, or its colour, 0 when it is none. For 4
     the four words. Last, the pixels changed outside picture 0.
   - m2-eight (42): eight pictures into eight mode 2 buffers, one each, then eight conversions: the OR of the decodes' answers;
     their pictures, a hex digit each; for each buffer the conversion's answer, the picture's number, uneven; words 0 to 7 of
     the first and of the last buffer.
   - m2-header (9): the same three for a copy of buffer 0's 128 bytes, for a fresh buffer with its words 0 and 1, for a fresh one.
   - m2-mode1 (11): the next picture into a mode 1 buffer: answer, pictures; then that one, buffer 0, buffer 7.
   - m2-16 (18): buffer 7 in the 5650 format, words as in c16. m2-stop (8): a stop into buffer 0, pictures; then buffers 0, 7.
   - e-<short>-stop, -more (31): a movie of fifteen pictures of about 2900 bytes each, given without its last 0, 1, 2 or 5
     packs or (group) without most of its last five pictures, sceMpegAvcDecode for each. out0 the movie's packs; 1 what Put
     answered; 2 pictures that lie whole in what was given; 3, 4 the list of units taken, told by their size; 5, 6 the list of
     pictures; 7 decodes that answered 0; 8 to 10 the refusal and two more sceMpegGetAvcAu; 11 to 13 the free packs after
     each; 14 the longer time of those two in us; 15 to 17 the ring's words 1 to 3. Only in -more: 18 Put of the missing
     packs; 19 to 22 the two lists that follow; 23 the next refusal; 24 the free packs after it. In both: 25 to 28 the stop's
     answer, pictures, number, uneven; 29 the size word of the last unit asked for; 30 the size of picture 0.
   - a-<kind> (40): a stream of ATRAC3+ units: the codes 0x285C with a tone and with silence, 0x2822 and 0x282E with a tone. How
     far the handle came; sceMpegQueryAtracEsSize and its two words; then six times sceMpegGetAtracAu, the unit's size, its
     time word, sceMpegAtracDecode, written 16-bit values, hash.

   Times. <clock> is own or 333. A weaker thread counts all the while; its count during a call tells how much of the
   processor the call leaves. Nine words for each call: rounds, answers that were not the first one, least, middle and most
   time in us, least, middle and most count, the last answer. 30 rounds after three that don't count. The data cache is
   written back and emptied before each. The last rows hold several calls:
   - t-control (27): an empty call, a wait of 3000 us, a loop of 3000 us.
   - t-rgb (18): sceMpegGetAvcAu, sceMpegAvcDecode, units of about 1 KB at 480x272. t-big (18): the same with about 20 KB.
   - t-yuv (36): GetAvcAu, AvcDecodeYCbCr in mode 1, AvcCsc, AvcCopyYCbCr. t-368 (36): the same at 368x208.
   - t-m2 (27): GetAvcAu, AvcDecodeYCbCr in mode 2, AvcCsc.
   - t-csc (27): AvcCsc of a 480x272 picture in 5650, of its first 64 rows, and in 32 bits to the video memory at 0x04040000.
   - t-atrac (28): sceMpegGetAtracAu without data, with data, sceMpegAtracDecode; the kind used (the first of the a- rows whose
     six decodes answered 0, 0 when none did).
   - clock-333, clock-back (3): the answer to setting the clock, the CPU and the bus clock.
   - fresh (6): on a handle that never decoded, the answer to setting 32-bit pixels, then a conversion of a 480x272 picture
     made by hand, all Y 126 and both colours 128: its answer, pixels changed, the first and the last, the first one's value.

   Last, because the call might follow a mode 2 header's pointers, which are no addresses:
   - copy-2-2, copy-2-1, copy-1-2 (19), sceMpegAvcCopyYCbCr from a buffer of the first mode into a fresh one of the second:
     the answer, the bytes of `to` and of `from` that changed, words 0 to 11 of `to`; the three words of a conversion of
     `to`, and the number that `from` should show.
   - end (6): handles that were opened; the OR of every answer of their closing; sceMpegFinish; 1 when the video memory was
     put back; the OR of every answer to sceMpegQueryStreamOffset and sceMpegQueryStreamSize, asked for each movie; units that
     sceMpegGetAvcAu refused at first and gave when asked again (m2-, d- and copy- rows). unload (2): MPEGBASE, AVCODEC.

   Two runs have to agree in every word but the times and counts of the t- rows (out2 to out7 of each nine) and out14 of the e-
   rows, a time: interrupts and the other threads move them. No other word is a time or a handle. An address can
   only stand in out3 to out14 of the copy- rows, if a copy writes one; it belongs to this build, so two runs of it agree. */

uint32_t nkMpegFinish(void);
uint32_t nkMpegRingbufferQueryMemSize(int packets);
uint32_t nkMpegRingbufferConstruct(void *ring, int packets, void *data, int size, void *callback, void *arg);
uint32_t nkMpegRingbufferDestruct(void *ring);
uint32_t nkMpegQueryMemSize(int mode);
uint32_t nkMpegCreate(void **mpeg, void *data, int size, void *ring, int frame_width, int mode, int ddrtop);
uint32_t nkMpegDelete(void **mpeg);
uint32_t nkMpegRingbufferPut(void *ring, int packets, int available);
uint32_t nkMpegRingbufferAvailableSize(void *ring);
void *nkMpegRegistStream(void **mpeg, int type, int number);
uint32_t nkMpegUnRegistStream(void **mpeg, void *stream);
void *nkMpegMallocAvcEsBuf(void **mpeg);
uint32_t nkMpegFreeAvcEsBuf(void **mpeg, void *buffer);
uint32_t nkMpegInitAu(void **mpeg, void *buffer, uint32_t *au);
uint32_t nkMpegGetAvcAu(void **mpeg, void *stream, uint32_t *au, int *attribute);
uint32_t nkMpegQueryStreamOffset(void **mpeg, void *header, int *offset);
uint32_t nkMpegQueryStreamSize(void *header, int *size);
uint32_t nkMpegAvcDecodeMode(void **mpeg, const int *mode);
uint32_t nkMpegAvcDecode(void **mpeg, uint32_t *au, int frame_width, void **buffer, int *pictures);
uint32_t nkMpegAvcDecodeStop(void **mpeg, int frame_width, void **buffer, int *status);
uint32_t nkMpegAvcDecodeDetail(void **mpeg, uint32_t *detail);
uint32_t nkMpegAvcQueryYCbCrSize(void **mpeg, int mode, int width, int height, int *size);
uint32_t nkMpegAvcInitYCbCr(void **mpeg, int mode, int width, int height, void *buffer);
uint32_t nkMpegAvcDecodeYCbCr(void **mpeg, uint32_t *au, void **buffer, int *pictures);
uint32_t nkMpegAvcDecodeStopYCbCr(void **mpeg, void **buffer, int *status);
uint32_t nkMpegAvcCsc(void **mpeg, void *buffer, const int *range, int frame_width, void *to);
uint32_t nkMpegAvcCopyYCbCr(void **mpeg, void *to, void *from);
uint32_t nkMpegQueryAtracEsSize(void **mpeg, int *in, int *out);
uint32_t nkMpegGetAtracAu(void **mpeg, void *stream, uint32_t *au, int *attribute);
uint32_t nkMpegAtracDecode(void **mpeg, uint32_t *au, void *pcm, int first);

__asm__(MV_LIBRARY_AS("mz_sysmem", "SysMemUserForUser", "0x40000000")
        MV_STUB("mz_sysmem", 0xFC114573, nkSdkVersion)
        MV_STUB("mz_sysmem", 0x358CA1BB, nkSdkDeclare606) ".text\n");
__asm__(MV_LIBRARY_AS("mz_power", "scePower", "0x40010000")
        MV_STUB("mz_power", 0x737486F2, nkClockSet)
        MV_STUB("mz_power", 0xFDB5BFE9, nkClockCpu)
        MV_STUB("mz_power", 0xBD681969, nkClockBus) ".text\n");
int nkSdkVersion(void);
int nkSdkDeclare606(int version);
int nkClockSet(int pll, int cpu, int bus);
int nkClockCpu(void);
int nkClockBus(void);

#define MZ_LIMIT_US 200000000u    /* for all parts together */
#define MZ_CALL_US 5000000u       /* for one call */
#define MZ_LOAD_US 10000000u      /* for a module */
#define MZ_LOOK_US 200000u        /* how often main looks at the worker */
#define MZ_ROUNDS 30u
#define MZ_WAIT_US 3000u
#define MZ_PACKETS 32u
#define MZ_RING 0x20000u
#define MZ_HANDLE 0x20000u
#define MZ_BUFFER 0x40000u        /* a YCbCr buffer; 480x272 in mode 1 needs 0x2FD80 */
#define MZ_STRIDE 512u
#define MZ_LINES 288u
#define MZ_PIXELS (MZ_STRIDE * MZ_LINES)
#define MZ_BLANK 0x5A5A5A5Au
#define MZ_BLANK_16 0xA5A5u       /* no grey in 5650 */
#define MZ_LUMA_AREA 0x8800u      /* one plane of the hand-made picture */
#define MZ_TINT_AREA 0x4400u
#define MZ_LUMA_BYTES (4u * MZ_LUMA_AREA)
#define MZ_TINT_BYTES (4u * MZ_TINT_AREA)
#define MZ_NO_PLACE 0xFFFFFFFFu
#define MZ_VIDEO 0x04040000u      /* in the game context nothing shows this memory */
#define MZ_UNCACHED 0x40000000u
#define MZ_VIDEO_BYTES (MZ_STRIDE * 272u * 4u)
#define MZ_COUNT(a) ((uint32_t)(sizeof(a) / sizeof((a)[0])))

static const HleArgRow k_mz_rows[] = {
    {"control", 14u}, {"q1-widths", 35u}, {"q1-heights", 35u}, {"q1-narrow", 35u}, {"q1-low", 35u}, {"q1-real", 35u},
    {"q2-widths", 35u}, {"q2-heights", 35u}, {"q2-narrow", 35u}, {"q2-low", 35u}, {"q2-real", 35u}, {"q3-widths", 35u},
    {"q3-heights", 35u}, {"q3-narrow", 35u}, {"q3-low", 35u}, {"q3-real", 35u}, {"init1-0", 57u}, {"init1-1", 57u},
    {"init1-2", 57u}, {"init1-3", 57u}, {"init1-4", 57u}, {"init1-5", 57u}, {"init1-6", 57u}, {"init2-0", 57u},
    {"init2-1", 57u}, {"init3-0", 57u}, {"grey", 66u}, {"tint", 66u}, {"y-480x272", 66u},
    {"c-480x272", 66u}, {"y-368x208", 66u}, {"c-368x208", 66u}, {"y-400x224", 66u}, {"c-400x224", 66u},
    {"y-240x128", 66u}, {"c-240x128", 66u}, {"y-464x272", 66u}, {"c-464x272", 66u}, {"y-48x32", 66u}, {"c-48x32", 66u},
    {"y-16x16", 66u}, {"c-16x16", 66u}, {"r-y", 63u}, {"r-height", 63u}, {"r-tall", 63u}, {"r-width", 63u}, {"r-x", 63u},
    {"r-368", 63u}, {"c16-0", 54u}, {"c16-1", 54u}, {"d-480x272", 38u}, {"d-480x272-seen", 47u}, {"d-368x208", 38u},
    {"d-368x208-seen", 47u}, {"d-400x224", 38u}, {"d-400x224-seen", 47u}, {"d-240x128", 38u}, {"d-240x128-seen", 47u},
    {"d-240x136", 38u}, {"d-240x136-seen", 47u}, {"d-480x270", 38u}, {"d-480x270-seen", 47u}, {"d-400-in-480", 38u},
    {"d-400-in-480-seen", 47u}, {"d-368-m2", 38u}, {"d-368-m2-seen", 47u}, {"d-400-m2", 38u}, {"d-400-m2-seen", 47u},
    {"d-368-rgb", 38u}, {"d-368-rgb-seen", 47u}, {"d-400-rgb", 38u}, {"d-400-rgb-seen", 47u}, {"m2-eight", 42u},
    {"m2-header", 9u}, {"m2-mode1", 11u}, {"m2-16", 18u}, {"m2-stop", 8u}, {"e-0-stop", 31u}, {"e-0-more", 31u},
    {"e-1-stop", 31u}, {"e-1-more", 31u}, {"e-2-stop", 31u}, {"e-2-more", 31u}, {"e-5-stop", 31u}, {"e-5-more", 31u},
    {"e-group-stop", 31u}, {"e-group-more", 31u}, {"a-285c", 40u}, {"a-285c-silent", 40u}, {"a-2822", 40u},
    {"a-282e", 40u}, {"t-control-own", 27u}, {"t-rgb-own", 18u}, {"t-big-own", 18u}, {"t-yuv-own", 36u},
    {"t-368-own", 36u}, {"t-m2-own", 27u}, {"t-csc-own", 27u}, {"t-atrac-own", 28u}, {"clock-333", 3u},
    {"t-control-333", 27u}, {"t-rgb-333", 18u}, {"t-big-333", 18u}, {"t-yuv-333", 36u}, {"t-368-333", 36u},
    {"t-m2-333", 27u}, {"t-csc-333", 27u}, {"t-atrac-333", 28u}, {"clock-back", 3u}, {"fresh", 6u}, {"copy-2-2", 19u}, {"copy-2-1", 19u},
    {"copy-1-2", 19u}, {"end", 6u}, {"unload", 2u},
};

/* ---- one worker, and a limit for each of its calls ---- */

static volatile uint32_t s_mz_calling, s_mz_began, s_mz_allowed;

static uint32_t mz_now(void) { return sceKernelGetSystemTimeLow(); }

/* Before every call and every row. A late worker starts nothing new. */
static void mz_go(void)
{
    for (; s_hle_restart_needed;) {
        sceKernelSleepThread();
    }
}

static void mz_begin(uint32_t allowed)
{
    mz_go();
    s_mz_allowed = allowed;
    s_mz_began = mz_now();
    s_mz_calling = 1;
}

static uint32_t mz_end(uint32_t answer)
{
    s_mz_calling = 0;
    mz_go();
    return answer;
}

#define MZ_CALL(call) (mz_begin(MZ_CALL_US), mz_end((uint32_t)(call)))
#define MZ_LOAD(call) (mz_begin(MZ_LOAD_US), mz_end((uint32_t)(call)))

/* The step names the row that the next calls belong to. */
static void mz_step(void)
{
    mz_go();
    hle_step(k_mz_rows[s_arg_next].case_id);
    mz_go();
}

static void mz_row(uint32_t result, const uint32_t *w)
{
    mz_go();
    hle_arg_row(k_mz_rows, result, w);
}

static uint32_t mz_hash(const uint32_t *p, uint32_t words)
{
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < words; i++) {
        h = (h ^ p[i]) * 16777619u;
    }
    return h;
}

static void mz_fill(uint32_t *to, uint32_t value, uint32_t words)
{
    for (uint32_t i = 0; i < words; i++) {
        to[i] = value;
    }
}

/* ---- the handle ---- */

static uint8_t s_mz_ring_data[MZ_RING] __attribute__((aligned(64)));
static uint8_t s_mz_handle_data[MZ_HANDLE] __attribute__((aligned(64)));
static uint32_t s_mz_ring[32] __attribute__((aligned(64)));
static uint32_t s_mz_au[16] __attribute__((aligned(64)));
static uint32_t s_mz_buffer[MZ_BUFFER / 4u] __attribute__((aligned(64)));
static uint32_t s_mz_other[MZ_BUFFER / 4u] __attribute__((aligned(64)));
static uint32_t s_mz_to[MZ_PIXELS] __attribute__((aligned(64)));
static int s_mz_range[4] __attribute__((aligned(16)));
static void *s_mz_mpeg, *s_mz_stream, *s_mz_es, *s_mz_pointer;
static int s_mz_word, s_mz_pictures;
static uint32_t s_mz_ring_bytes, s_mz_handle_bytes;
static uint32_t s_mz_cursor, s_mz_limit;    /* the next byte of the movie, and where the data given ends */
static uint32_t s_mz_opened, s_mz_closed, s_mz_far, s_mz_headers, s_mz_again;

static int mz_ring_callback(void *data, int packets, void *arg)
{
    int done = 0;
    (void)arg;
    for (; done < packets && s_mz_cursor + MV_PACK <= s_mz_limit; done++) {
        memcpy((uint8_t *)data + (uint32_t)done * MV_PACK, s_mv_movie + s_mz_cursor, MV_PACK);
        s_mz_cursor += MV_PACK;
    }
    return done;
}

/* 0 5650, 3 32 bits. */
static uint32_t mz_format(int format)
{
    const int mode[2] = {-1, format};
    return MZ_CALL(nkMpegAvcDecodeMode(&s_mz_mpeg, mode));
}

/* How far it came: 1 ring, 2 handle, 3 stream, 4 buffer for its data, 5 ready for the movie's first pack. */
static uint32_t mz_open(uint32_t far)
{
    memset(s_mz_ring, 0, sizeof(s_mz_ring));
    memset(s_mz_ring_data, 0, sizeof(s_mz_ring_data));
    memset(s_mz_handle_data, 0, sizeof(s_mz_handle_data));
    memset(s_mz_au, 0, sizeof(s_mz_au));
    s_mz_mpeg = s_mz_stream = s_mz_es = NULL;
    s_mz_cursor = MV_PACK;
    s_mz_limit = s_mv_movie_bytes;
    s_mz_far = 0u;
    if (MZ_CALL(nkMpegRingbufferConstruct(s_mz_ring, (int)MZ_PACKETS, s_mz_ring_data, (int)s_mz_ring_bytes,
                                          (void *)mz_ring_callback, s_mz_ring)) != 0u) {
        return 0u;
    }
    s_mz_opened++;
    s_mz_far = 1u;
    if (MZ_CALL(nkMpegCreate(&s_mz_mpeg, s_mz_handle_data, (int)s_mz_handle_bytes, s_mz_ring, (int)MZ_STRIDE, 0, 0)) != 0u) {
        return s_mz_far;
    }
    s_mz_far = 2u;
    if (far <= 2u) {
        return s_mz_far;
    }
    s_mz_headers |= MZ_CALL(nkMpegQueryStreamOffset(&s_mz_mpeg, s_mv_movie, &s_mz_word));    /* as hle-mpeg-ycbcr */
    s_mz_headers |= MZ_CALL(nkMpegQueryStreamSize(s_mv_movie, &s_mz_word));
    mz_begin(MZ_CALL_US);
    s_mz_stream = nkMpegRegistStream(&s_mz_mpeg, 0, 0);
    (void)mz_end(0u);
    if (s_mz_stream == NULL) {
        return s_mz_far;
    }
    s_mz_far = 3u;
    mz_begin(MZ_CALL_US);
    s_mz_es = nkMpegMallocAvcEsBuf(&s_mz_mpeg);
    (void)mz_end(0u);
    if (s_mz_es == NULL) {
        return s_mz_far;
    }
    s_mz_far = 4u;
    if (MZ_CALL(nkMpegInitAu(&s_mz_mpeg, s_mz_es, s_mz_au)) == 0u && mz_format(3) == 0u) {
        s_mz_far = 5u;
    }
    return s_mz_far;
}

static void mz_close(void)
{
    if (s_mz_far >= 4u) s_mz_closed |= MZ_CALL(nkMpegFreeAvcEsBuf(&s_mz_mpeg, s_mz_es));
    if (s_mz_far >= 3u) s_mz_closed |= MZ_CALL(nkMpegUnRegistStream(&s_mz_mpeg, s_mz_stream));
    if (s_mz_far >= 2u) s_mz_closed |= MZ_CALL(nkMpegDelete(&s_mz_mpeg));
    if (s_mz_far >= 1u) s_mz_closed |= MZ_CALL(nkMpegRingbufferDestruct(s_mz_ring));
    s_mz_far = 0u;
}

static uint32_t mz_free(void) { return MZ_CALL(nkMpegRingbufferAvailableSize(s_mz_ring)); }

/* As many packs as the ring has room for and the data given still has. Put's answer. */
static uint32_t mz_put(void)
{
    const uint32_t room = mz_free(), left = (s_mz_limit - s_mz_cursor) / MV_PACK;
    const uint32_t packs = room < left ? room : left;
    return packs != 0u && room <= MZ_PACKETS ? MZ_CALL(nkMpegRingbufferPut(s_mz_ring, (int)packs, (int)room)) : 0u;
}

static uint32_t mz_get(void)
{
    s_mz_au[5] = 0u;
    s_mz_word = -1;
    return MZ_CALL(nkMpegGetAvcAu(&s_mz_mpeg, s_mz_stream, s_mz_au, &s_mz_word));
}

/* One call that decodes: kind 0 into `to` in the format set, 1 into the YCbCr buffer `to`; 2 and 3 are their stops. What
   it said it gave is in s_mz_pictures. */
static uint32_t mz_decode(uint32_t kind, void *to)
{
    uint32_t answer;
    s_mz_pointer = to;
    s_mz_pictures = -1;
    sceKernelDcacheWritebackInvalidateAll();
    mz_begin(MZ_CALL_US);
    if (kind == 0u) answer = nkMpegAvcDecode(&s_mz_mpeg, s_mz_au, (int)MZ_STRIDE, &s_mz_pointer, &s_mz_pictures);
    else if (kind == 1u) answer = nkMpegAvcDecodeYCbCr(&s_mz_mpeg, s_mz_au, &s_mz_pointer, &s_mz_pictures);
    else if (kind == 2u) answer = nkMpegAvcDecodeStop(&s_mz_mpeg, (int)MZ_STRIDE, &s_mz_pointer, &s_mz_pictures);
    else answer = nkMpegAvcDecodeStopYCbCr(&s_mz_mpeg, &s_mz_pointer, &s_mz_pictures);
    answer = mz_end(answer);
    sceKernelDcacheWritebackInvalidateAll();
    return answer;
}

/* The next unit, and its decode unless the unit was refused three times. */
static uint32_t mz_next(uint32_t kind, void *to)
{
    uint32_t got = 1u, tries = 0u;
    s_mz_pictures = -1;
    for (; tries < 3u && got != 0u; tries++) {
        (void)mz_put();
        got = mz_get();
    }
    s_mz_again += got == 0u && tries > 1u;
    return got != 0u ? got : mz_decode(kind, to);
}

static uint32_t mz_init_buffer(uint32_t mode, int width, int height, void *buffer)
{
    sceKernelDcacheWritebackInvalidateAll();
    const uint32_t answer = MZ_CALL(nkMpegAvcInitYCbCr(&s_mz_mpeg, (int)mode, width, height, buffer));
    sceKernelDcacheWritebackInvalidateAll();
    return answer;
}

static uint32_t mz_convert(void *from, int x, int y, int w, int h, void *to)
{
    s_mz_range[0] = x;
    s_mz_range[1] = y;
    s_mz_range[2] = w;
    s_mz_range[3] = h;
    sceKernelDcacheWritebackInvalidateAll();
    const uint32_t answer = MZ_CALL(nkMpegAvcCsc(&s_mz_mpeg, from, s_mz_range, (int)MZ_STRIDE, to));
    sceKernelDcacheWritebackInvalidateAll();
    return answer;
}

/* ---- which sizes ---- */

typedef struct MzSize {
    int w, h;
} MzSize;

static const MzSize k_mz_real[32] = {
    {368, 208}, {400, 224}, {240, 128}, {240, 136}, {256, 144}, {272, 480}, {272, 272}, {288, 480}, {320, 240}, {352, 288},
    {160, 112}, {176, 144}, {320, 176}, {432, 240}, {464, 272}, {448, 256}, {480, 270}, {480, 264}, {480, 240}, {496, 256},
    {496, 16}, {16, 288}, {-16, 16}, {16, -16}, {0, 16}, {16, 0}, {65536, 16}, {16, 65536}, {1024, 1024}, {640, 368},
    {640, 480}, {720, 576},
};

static MzSize mz_scan_size(uint32_t scan, uint32_t i)
{
    const int n = (int)i + 1;
    const MzSize sizes[4] = {{16 * n, 272}, {480, 16 * n}, {n, 32}, {32, n}};
    return scan < 4u ? sizes[scan] : k_mz_real[i];
}

static uint32_t mz_query(uint32_t mode, int width, int height)
{
    s_mz_word = -1;
    return MZ_CALL(nkMpegAvcQueryYCbCrSize(&s_mz_mpeg, (int)mode, width, height, &s_mz_word));
}

static void mz_scan(uint32_t mode, uint32_t scan)
{
    uint32_t w[35] = {0u, 0u, 0u};
    mz_step();
    for (uint32_t i = 0; i < 32u; i++) {
        const MzSize size = mz_scan_size(scan, i);
        const uint32_t answer = mz_query(mode, size.w, size.h);
        if (answer != 0u) {
            if (w[0] == 0u) w[1] = answer;
            w[0] |= 1u << i;
            w[2] += answer != w[1];
        }
        w[3u + i] = (uint32_t)s_mz_word;
    }
    mz_row(w[0], w);
}

/* Seven rows of mode 1, two of mode 2, one of mode 3. */
static const MzSize k_mz_inits[30] = {
    {480, 272}, {368, 208}, {400, 224}, {240, 128}, {240, 144}, {464, 272}, {48, 32}, {16, 16}, {16, 32},
    {32, 16}, {16, 272}, {480, 16}, {240, 136}, {480, 270}, {24, 16}, {496, 272}, {480, 288}, {272, 480},
    {0, 0}, {15, 16}, {16, 15}, {480, 272}, {368, 208}, {400, 224}, {240, 136}, {720, 480}, {0, 0},
    {368, 208}, {400, 224}, {48, 32},
};

static uint32_t mz_inside(const void *buffer, uint32_t word)
{
    const uint32_t offset = (word & 0x1FFFFFFFu) - ((uint32_t)(uintptr_t)buffer & 0x1FFFFFFFu);
    return offset < MZ_BUFFER ? 0xB0000000u | offset : word;
}

/* How many bytes of a buffer are no longer 0xA5, and the last of them. */
static void mz_changed(const uint32_t *buffer, uint32_t *w)
{
    const uint8_t *bytes = (const uint8_t *)buffer;
    w[0] = w[1] = 0u;
    for (uint32_t i = 0; i < MZ_BUFFER; i++) {
        if (bytes[i] != 0xA5u) {
            w[0]++;
            w[1] = i;
        }
    }
}

static int mz_sizes(void)
{
    uint32_t w[57];
    if (mz_open(2u) != 2u) {
        return 0;
    }
    for (uint32_t i = 0; i < 15u; i++) {
        mz_scan(1u + i / 5u, i % 5u);
    }
    for (uint32_t row = 0; row < 10u; row++) {
        mz_step();
        for (uint32_t i = 0; i < 3u; i++) {
            const MzSize size = k_mz_inits[row * 3u + i];
            uint32_t *d = w + 19u * i;
            memset(s_mz_buffer, 0xA5, sizeof(s_mz_buffer));
            d[0] = mz_init_buffer(row < 7u ? 1u : row < 9u ? 2u : 3u, size.w, size.h, s_mz_buffer);
            mz_changed(s_mz_buffer, d + 1);
            for (uint32_t k = 0; k < 16u; k++) {
                d[3u + k] = mz_inside(s_mz_buffer, s_mz_buffer[k]);
            }
        }
        mz_row(w[0], w);
    }
    mz_close();
    return 1;
}

/* ---- pictures made by hand ---- */

static uint32_t s_mz_hand[32] __attribute__((aligned(64)));
static uint8_t s_mz_luma[MZ_LUMA_BYTES] __attribute__((aligned(64)));
static uint8_t s_mz_tints[MZ_TINT_BYTES] __attribute__((aligned(64)));
static uint32_t s_mz_map[480u * 272u], s_mz_map_2[480u * 272u];
static uint32_t s_mz_grey[256], s_mz_tint[256];       /* the pixel for a Y, and for a Cb = Cr with Y 126 */
static uint8_t s_mz_from_red[256], s_mz_from_blue[256], s_mz_from_grey[256];    /* back again; 0: none */

static void mz_hand(uint32_t columns, uint32_t rows)
{
    memset(s_mz_hand, 0, sizeof(s_mz_hand));
    s_mz_hand[0] = rows;
    s_mz_hand[1] = columns;
    for (uint32_t k = 0; k < 4u; k++) {
        s_mz_hand[4u + k] = (uint32_t)(uintptr_t)(s_mz_luma + k * MZ_LUMA_AREA);
        s_mz_hand[8u + k] = (uint32_t)(uintptr_t)(s_mz_tints + k * MZ_TINT_AREA);
    }
}

/* Pixels changed in the whole destination, the first and the last of them. */
static void mz_written(uint32_t *w)
{
    w[0] = w[1] = w[2] = 0u;
    for (uint32_t i = 0; i < MZ_PIXELS; i++) {
        if (s_mz_to[i] != MZ_BLANK) {
            if (w[0]++ == 0u) w[1] = i;
            w[2] = i;
        }
    }
}

static int mz_fresh(void)
{
    uint32_t w[6];
    hle_arg_fill(w, 6u);
    mz_step();
    if (mz_open(2u) != 2u) {
        return 0;
    }
    w[0] = mz_format(3);
    mz_hand(30u, 17u);
    memset(s_mz_luma, 126, sizeof(s_mz_luma));
    memset(s_mz_tints, 128, sizeof(s_mz_tints));
    mz_fill(s_mz_to, MZ_BLANK, MZ_PIXELS);
    w[1] = mz_convert(s_mz_hand, 0, 0, 480, 272, s_mz_to);
    mz_written(w + 2);
    w[5] = s_mz_to[0];
    mz_close();
    mz_row(w[1], w);
    return 1;
}

/* The first pixel of a 480x272 picture whose first bytes are these. */
static uint32_t mz_one(uint32_t y, uint32_t tint, uint32_t *bad)
{
    for (uint32_t k = 0; k < 4u; k++) {
        memset(s_mz_luma + k * MZ_LUMA_AREA, (int)y, 0x100u);
        memset(s_mz_tints + k * MZ_TINT_AREA, (int)tint, 0x100u);
    }
    s_mz_to[0] = MZ_BLANK;
    *bad += mz_convert(s_mz_hand, 0, 0, 16, 16, s_mz_to) != 0u;
    return s_mz_to[0];
}

static void mz_pack(uint32_t *to, uint32_t i, uint32_t byte)
{
    if ((i & 3u) == 0u) to[i >> 2] = 0u;
    to[i >> 2] |= (byte & 0xFFu) << (8u * (i & 3u));
}

/* Makes the tables that read a pixel back. */
static void mz_levels(void)
{
    uint32_t w[66] = {0u, 0u};
    mz_step();
    mz_hand(30u, 17u);
    for (uint32_t y = 0; y < 256u; y++) {
        s_mz_grey[y] = mz_one(y, 128u, &w[0]);
        mz_pack(w + 2, y, s_mz_grey[y]);
        if (y < 32u || y >= 224u) continue;
        w[1] += y > 32u && ((s_mz_grey[y] ^ s_mz_grey[y - 1u]) & 0xFFu) == 0u;
        s_mz_from_grey[s_mz_grey[y] & 0xFFu] = (uint8_t)y;
    }
    mz_row(w[0], w);
    w[0] = w[1] = 0u;
    mz_step();
    for (uint32_t c = 64u; c < 192u; c++) {
        s_mz_tint[c] = mz_one(126u, c, &w[0]);
        mz_pack(w + 2, c - 64u, s_mz_tint[c] >> 16);
        mz_pack(w + 34, c - 64u, s_mz_tint[c]);
        if (c < 96u || c >= 160u) continue;
        w[1] += c > 96u && ((s_mz_tint[c] ^ s_mz_tint[c - 1u]) & 0xFF0000u) == 0u;
        w[1] += c > 96u && ((s_mz_tint[c] ^ s_mz_tint[c - 1u]) & 0xFFu) == 0u;
        s_mz_from_blue[s_mz_tint[c] >> 16 & 0xFFu] = (uint8_t)c;
        s_mz_from_red[s_mz_tint[c] & 0xFFu] = (uint8_t)c;
    }
    mz_row(w[0], w);
}

/* A byte's name: its place, 18 bits, and a check of `extra` bits behind it. */
static uint32_t mz_code(uint32_t place, uint32_t extra)
{
    return place | ((place * 5u + (place >> 7) * 3u + (place >> 13)) & ((1u << extra) - 1u)) << 18;
}

static uint32_t mz_place(uint32_t code, uint32_t extra)
{
    const uint32_t place = code & 0x3FFFFu;
    return code != MZ_NO_PLACE && code == mz_code(place, extra) ? place : MZ_NO_PLACE;
}

/* Where each pixel of a range comes from, pixel (x, y) at s_mz_map[y * w + x]: for Y in the luma area, or for Cb there and
   for Cr in s_mz_map_2. The answer is the last one that was not 0; `written` is from the first pass. */
static uint32_t mz_places(int colours, int x, int y, int w, int h, uint32_t *written)
{
    const uint32_t passes = colours ? 4u : 3u, bits = colours ? 6u : 7u;
    const uint32_t count = w > 0 && h > 0 && w <= 480 && h <= 272 ? (uint32_t)(w * h) : 0u;
    uint32_t answer = 0u;
    memset(s_mz_map, 0, count * 4u);
    memset(s_mz_map_2, 0, count * 4u);
    memset(s_mz_luma, 126, sizeof(s_mz_luma));
    memset(s_mz_tints, 128, sizeof(s_mz_tints));
    for (uint32_t pass = 0; pass < passes; pass++) {
        for (uint32_t i = 0; !colours && i < MZ_LUMA_BYTES; i++) {
            s_mz_luma[i] = (uint8_t)(40u + (mz_code(i, 3u) >> (7u * pass) & 127u));
        }
        for (uint32_t i = 0; colours && i < MZ_TINT_BYTES; i++) {
            s_mz_tints[i] = (uint8_t)(96u + (mz_code(i, 6u) >> (6u * pass) & 63u));
        }
        mz_fill(s_mz_to, MZ_BLANK, MZ_PIXELS);
        const uint32_t now = mz_convert(s_mz_hand, x, y, w, h, s_mz_to);
        if (now != 0u) answer = now;
        if (pass == 0u) mz_written(written);
        for (uint32_t i = 0; i < count; i++) {
            const uint32_t pixel = s_mz_to[i / (uint32_t)w * MZ_STRIDE + i % (uint32_t)w];
            const uint32_t first = colours ? s_mz_from_blue[pixel >> 16 & 0xFFu] : s_mz_from_grey[pixel & 0xFFu];
            const uint32_t second = s_mz_from_red[pixel & 0xFFu], base = colours ? 96u : 40u;
            const uint32_t good = pixel != MZ_BLANK && first >= base && first - base < 1u << bits;
            s_mz_map[i] = good && s_mz_map[i] != MZ_NO_PLACE ? s_mz_map[i] | (first - base) << (bits * pass) : MZ_NO_PLACE;
            s_mz_map_2[i] = good && second >= base && s_mz_map_2[i] != MZ_NO_PLACE
                                ? s_mz_map_2[i] | (second - base) << (bits * pass) : MZ_NO_PLACE;
        }
    }
    for (uint32_t i = 0; i < count; i++) {
        s_mz_map[i] = mz_place(s_mz_map[i], colours ? 6u : 3u);
        s_mz_map_2[i] = mz_place(s_mz_map_2[i], 6u);
    }
    return answer;
}

static uint32_t mz_unnamed(uint32_t count)
{
    uint32_t none = 0u;
    for (uint32_t i = 0; i < count; i++) {
        none += s_mz_map[i] == MZ_NO_PLACE;
    }
    return none;
}

static void mz_layout(uint32_t columns, uint32_t rows)
{
    const uint32_t width = columns * 16u, height = rows * 16u;
    const uint32_t *map = s_mz_map;
    uint32_t w[66], written[3];
    mz_hand(columns, rows);

    hle_arg_fill(w, 66u);
    mz_step();
    w[0] = mz_places(0, 0, 0, (int)width, (int)height, written);
    w[1] = written[0];
    w[2] = mz_unnamed(width * height);
    w[3] = map[2u * width] - map[0];
    w[4] = 0u;
    for (uint32_t y = 0; y < height; y++) {
        for (uint32_t x = 0; x < width; x++) {
            w[4] += map[y * width + x] != map[(y & 1u) * width + (x & ~15u)] + (y >> 1) * w[3] + (x & 15u);
        }
    }
    w[5] = mz_hash(map, width * height);
    for (uint32_t s = 0; s < columns; s++) {
        w[6u + 2u * s] = map[16u * s];
        w[7u + 2u * s] = map[width + 16u * s];
    }
    mz_row(w[0], w);

    hle_arg_fill(w, 66u);
    mz_step();
    w[0] = mz_places(1, 0, 0, (int)width, (int)height, written);
    w[1] = mz_unnamed(width * height);
    w[2] = map[4u * width] - map[0];
    w[3] = w[4] = 0u;
    for (uint32_t y = 0; y < height; y++) {
        for (uint32_t x = 0; x < width; x++) {
            const uint32_t at = y * width + x;
            w[3] += map[at] != map[(y & 2u) * width + (x & ~15u)] + (y >> 2) * w[2] + (x >> 1 & 7u) * 2u;
            w[4] += map[at] == MZ_NO_PLACE || s_mz_map_2[at] != map[at] + 1u;
        }
    }
    w[5] = mz_hash(map, width * height);
    for (uint32_t s = 0; s < columns; s++) {
        w[6u + 2u * s] = map[16u * s];
        w[7u + 2u * s] = map[2u * width + 16u * s];
    }
    mz_row(w[0], w);
}

typedef struct MzRange {
    int16_t x, y, w, h;
} MzRange;

/* The first five rows on a 480x272 picture, the last on 368x208. */
static const MzRange k_mz_ranges[6][7] = {
    {{0, 0, 64, 64}, {0, 16, 64, 64}, {0, 2, 64, 64}, {0, 4, 64, 64}, {0, 8, 64, 64}, {0, 24, 64, 64}, {0, 64, 64, 64}},
    {{0, 0, 64, 2}, {0, 0, 64, 4}, {0, 0, 64, 8}, {0, 0, 64, 24}, {0, 0, 64, 40}, {0, 0, 64, 62}, {0, 16, 64, 24}},
    {{0, 0, 480, 270}, {0, 0, 480, 264}, {0, 0, 480, 260}, {0, 0, 480, 256}, {0, 0, 480, 224}, {0, 0, 480, 136}, {0, 0, 480, 1}},
    {{0, 0, 2, 64}, {0, 0, 4, 64}, {0, 0, 8, 64}, {0, 0, 10, 64}, {0, 0, 24, 64}, {0, 0, 62, 64}, {0, 0, 474, 272}},
    {{2, 0, 64, 64}, {4, 0, 64, 64}, {8, 0, 64, 64}, {14, 0, 64, 64}, {24, 0, 64, 64}, {8, 0, 8, 16}, {8, 0, 464, 272}},
    {{0, 0, 368, 200}, {0, 0, 360, 208}, {16, 0, 352, 208}, {352, 0, 16, 208}, {336, 16, 32, 192}, {0, 0, 384, 208}, {8, 8, 16, 16}},
};

static void mz_range_row(uint32_t row)
{
    uint32_t w[63];
    hle_arg_fill(w, 63u);
    mz_step();
    for (uint32_t i = 0; i < 7u; i++) {
        const MzRange *r = &k_mz_ranges[row][i];
        const uint32_t width = (uint32_t)r->w, count = width * (uint32_t)r->h;
        uint32_t *d = w + 9u * i;
        d[0] = mz_places(0, r->x, r->y, r->w, r->h, d + 1);
        d[4] = mz_unnamed(count);
        d[5] = s_mz_map[0];
        if (r->h > 1) d[6] = s_mz_map[width];
        if (r->h > 2) d[7] = s_mz_map[2u * width];
        d[8] = s_mz_map[count - 1u];
    }
    mz_row(w[0], w);
}

/* Runs of halfwords changed in 1024 of them: how many, then start and length of the first `kept`. */
static void mz_runs(const uint16_t *line, uint32_t kept, uint32_t *w)
{
    w[0] = 0u;
    for (uint32_t x = 0; x < 2u * MZ_STRIDE; x++) {
        if (line[x] == MZ_BLANK_16 || (x != 0u && line[x - 1u] != MZ_BLANK_16)) continue;
        if (w[0] < kept) {
            uint32_t end = x;
            for (; end < 2u * MZ_STRIDE && line[end] != MZ_BLANK_16; end++) {
            }
            w[1u + 2u * w[0]] = x;
            w[2u + 2u * w[0]] = end - x;
        }
        w[0]++;
    }
}

/* 18 words: one conversion into 16 bits, with 512 halfwords to a row. The runs are those of two rows, from row 0 and 17 on. */
static void mz_16(void *from, const MzRange *r, uint32_t *w)
{
    const uint16_t *half = (const uint16_t *)s_mz_to;
    mz_fill(s_mz_to, MZ_BLANK_16 * 0x10001u, MZ_PIXELS);
    w[0] = mz_convert(from, r->x, r->y, r->w, r->h, s_mz_to);
    w[1] = w[2] = w[3] = 0u;
    for (uint32_t i = 0; i < 2u * MZ_PIXELS; i++) {
        if (half[i] != MZ_BLANK_16) {
            if (w[1]++ == 0u) w[2] = i;
            w[3] = i;
        }
    }
    mz_runs(half, 5u, w + 4);
    mz_runs(half + 17u * MZ_STRIDE, 1u, w + 15);
}

static const struct {
    uint8_t columns, rows;
    MzRange range;
} k_mz_16[6] = {
    {23, 13, {0, 0, 368, 208}}, {25, 14, {0, 0, 400, 224}}, {15, 8, {0, 0, 240, 128}},
    {23, 13, {0, 0, 368, 192}}, {23, 13, {16, 0, 352, 208}}, {23, 13, {352, 0, 16, 208}},
};

static int mz_by_hand(void)
{
    static const uint8_t k_sizes[7][2] = {{30, 17}, {23, 13}, {25, 14}, {15, 8}, {29, 17}, {3, 2}, {1, 1}};
    /* On a handle that has decoded, as in a game. */
    s_mz = (MzMovie){30, 17, 0, 5, 0, 1};
    mv_build_movie();
    if (mz_open(5u) != 5u || mz_next(0u, s_mz_to) != 0u || mz_next(0u, s_mz_to) != 0u) {
        return 0;
    }
    mz_levels();
    for (uint32_t i = 0; i < 7u; i++) {
        mz_layout(k_sizes[i][0], k_sizes[i][1]);
    }
    for (uint32_t row = 0; row < 6u; row++) {
        mz_hand(row < 5u ? 30u : 23u, row < 5u ? 17u : 13u);
        mz_range_row(row);
    }
    memset(s_mz_luma, 126, sizeof(s_mz_luma));
    memset(s_mz_tints, 128, sizeof(s_mz_tints));
    int ok = mz_format(0) == 0u;
    for (uint32_t row = 0; row < 2u; row++) {
        uint32_t w[54];
        hle_arg_fill(w, 54u);
        mz_step();
        for (uint32_t i = 0; i < 3u; i++) {
            mz_hand(k_mz_16[row * 3u + i].columns, k_mz_16[row * 3u + i].rows);
            mz_16(s_mz_hand, &k_mz_16[row * 3u + i].range, w + 18u * i);
        }
        mz_row(w[0], w);
    }
    ok = mz_format(3) == 0u && ok;
    mz_close();
    return ok;
}

/* ---- movies of other sizes ---- */

static const struct {
    uint8_t columns, rows, crop, kind, mode;    /* kind 0 decodes into pixels, 1 into a YCbCr buffer */
    int16_t w, h;                               /* of the buffer */
} k_mz_movies[11] = {
    {30, 17, 0, 1, 1, 480, 272}, {23, 13, 0, 1, 1, 368, 208}, {25, 14, 0, 1, 1, 400, 224}, {15, 8, 0, 1, 1, 240, 128},
    {15, 9, 8, 1, 1, 240, 144}, {30, 17, 2, 1, 1, 480, 272}, {25, 14, 0, 1, 1, 480, 272}, {23, 13, 0, 1, 2, 368, 208},
    {25, 14, 0, 1, 2, 400, 224}, {23, 13, 0, 0, 0, 0, 0}, {25, 14, 0, 0, 0, 0, 0},
};

static uint32_t mz_expected(uint32_t number, uint32_t x, uint32_t y)
{
    const uint32_t tint = mz_movie_tint(number, x, y);
    return mz_movie_kind(number) >= MZ_TINT_COLUMNS ? s_mz_tint[tint] : s_mz_grey[mz_movie_luma(number, x, y)];
}

/* What a whole picture of the movie looks like in s_mz_to: three words, then the strips' or rows' bytes. */
static void mz_look(uint32_t number, uint32_t *w)
{
    const uint32_t kind = mz_movie_kind(number), width = s_mz.columns * 16u, height = s_mz.rows * 16u;
    w[0] = 0u;
    for (uint32_t y = 0; y < height; y++) {
        for (uint32_t x = 0; x < width; x++) {
            const uint32_t pixel = s_mz_to[y * MZ_STRIDE + x];
            if (pixel != mz_expected(number, x, y) && w[0]++ == 0u) {
                w[1] = y << 16 | x;
                w[2] = pixel;
            }
        }
    }
    const int down = kind == MZ_ROWS || kind == MZ_TINT_ROWS;
    const uint32_t samples = kind == MZ_FLAT ? 0u : down ? 20u : 32u;
    for (uint32_t i = 0; i < samples; i++) {
        const uint32_t here = i < (down ? s_mz.rows : s_mz.columns);
        const uint32_t pixel = here ? s_mz_to[down ? i * 16u * MZ_STRIDE : i * 16u] : 0u;
        const uint32_t level = kind >= MZ_TINT_COLUMNS ? s_mz_from_red[pixel & 0xFFu] : s_mz_from_grey[pixel & 0xFFu];
        const uint32_t whole = kind >= MZ_TINT_COLUMNS ? s_mz_tint[level] : s_mz_grey[level];
        mz_pack(w + 3, i, here && level != 0u && whole == pixel ? level : 0u);
    }
}

/* The picture that a decode gave, as the next one of the movie. */
static void mz_seen_picture(uint32_t number, uint32_t kind, uint32_t *seen)
{
    static const uint8_t k_at[5] = {0, 12, 21, 33, 42};
    uint32_t *w = seen + k_at[number], written[3];
    w[0] = 0u;
    if (kind == 1u) {
        mz_fill(s_mz_to, MZ_BLANK, MZ_PIXELS);
        w[0] = mz_convert(s_mz_buffer, 0, 0, s_mz.columns * 16, s_mz.rows * 16, s_mz_to);
    }
    mz_look(number, w + 1);
    if (number == 0u) {
        mz_written(written);
        seen[46] = written[0];
        for (uint32_t i = 0; i < s_mz.rows * 16u * MZ_STRIDE; i++) {
            seen[46] -= i % MZ_STRIDE < s_mz.columns * 16u && s_mz_to[i] != MZ_BLANK;
        }
    }
}

static int mz_movie_rows(uint32_t index)
{
    const uint32_t kind = k_mz_movies[index].kind;
    static uint32_t detail[32] __attribute__((aligned(64)));
    uint32_t w[38], seen[47], shown = 0u;
    hle_arg_fill(w, 38u);
    hle_arg_fill(seen, 47u);
    mz_step();
    s_mz = (MzMovie){k_mz_movies[index].columns, k_mz_movies[index].rows, k_mz_movies[index].crop, 5, 1, 1};
    mv_build_movie();
    w[0] = mz_open(5u);
    int ok = w[0] == 5u;
    if (ok && kind == 1u) {
        w[1] = mz_query(k_mz_movies[index].mode, k_mz_movies[index].w, k_mz_movies[index].h);
        w[2] = (uint32_t)s_mz_word;
        memset(s_mz_buffer, 0xA5, sizeof(s_mz_buffer));
        w[3] = mz_init_buffer(k_mz_movies[index].mode, k_mz_movies[index].w, k_mz_movies[index].h, s_mz_buffer);
    }
    if (ok && (kind == 0u || w[3] == 0u)) {    /* a buffer that was not set up has no place for a picture */
        w[9] = 0u;
        for (uint32_t i = 0; i <= 5u; i++) {
            if (kind == 0u) mz_fill(s_mz_to, MZ_BLANK, MZ_PIXELS);
            if (i == 5u) {
                mz_fill(detail, HLE_SENTINEL, 32u);
                sceKernelDcacheWritebackInvalidateAll();
                w[24] = MZ_CALL(nkMpegAvcDecodeDetail(&s_mz_mpeg, detail));
                sceKernelDcacheWritebackInvalidateAll();
                memcpy(w + 25, detail, 13u * 4u);
                if (detail[10] != 0u && detail[10] != HLE_SENTINEL) w[35] = 1u;
                w[10] = mz_decode(2u + kind, kind == 1u ? (void *)s_mz_buffer : (void *)s_mz_to);
                w[11] = (uint32_t)s_mz_pictures;
            } else {
                w[4u + i] = mz_next(kind, kind == 1u ? (void *)s_mz_buffer : (void *)s_mz_to);
                w[9] |= ((uint32_t)s_mz_pictures & 15u) << (4u * i);
            }
            if (s_mz_pictures <= 0 || shown >= 5u) continue;
            if (shown == 0u && kind == 1u) {
                w[12] = s_mz_buffer[0];
                w[13] = s_mz_buffer[1];
                for (uint32_t k = 0; k < 8u; k++) {
                    w[14u + k] = mz_inside(s_mz_buffer, s_mz_buffer[4u + k]);
                }
                mz_changed(s_mz_buffer, w + 22);
            }
            mz_seen_picture(shown++, kind, seen);
        }
    }
    mz_close();
    mz_row(w[0], w);
    mz_row(shown, seen);
    return ok;
}

static int mz_movies(void)
{
    int ok = 1;
    for (uint32_t i = 0; i < MZ_COUNT(k_mz_movies); i++) {
        ok = mz_movie_rows(i) && ok;
    }
    return ok;
}

/* ---- mode 2 ---- */

static uint32_t s_mz_small[11][32] __attribute__((aligned(64)));    /* mode 2 buffers, 128 bytes each */

/* The number of the one-grey picture in s_mz_to, and the pixels unlike the first. */
static void mz_number(uint32_t *w)
{
    const uint32_t pixel = s_mz_to[0], level = s_mz_from_grey[pixel & 0xFFu], width = s_mz.columns * 16u;
    const uint32_t known = level >= 32u && s_mz_grey[level] == pixel && (level - 32u) % 3u == 0u && (level - 32u) / 3u < s_mz.pictures;
    w[0] = known ? (level - 32u) / 3u : 0xFFFFFFFFu;
    w[1] = 0u;
    for (uint32_t i = 0; i < width * s_mz.rows * 16u; i++) {
        w[1] += s_mz_to[i / width * MZ_STRIDE + i % width] != pixel;
    }
}

/* Three words: a conversion's answer, the picture's number, uneven. */
static uint32_t mz_which(void *from, uint32_t *w)
{
    mz_fill(s_mz_to, MZ_BLANK, MZ_PIXELS);
    w[0] = mz_convert(from, 0, 0, s_mz.columns * 16, s_mz.rows * 16, s_mz_to);
    mz_number(w + 1);
    return w[0];
}

static int mz_mode_2(void)
{
    uint32_t w[42];
    hle_arg_fill(w, 42u);
    mz_step();
    s_mz = (MzMovie){30, 17, 0, 15, 0, 1};
    mv_build_movie();
    int ok = mz_open(5u) == 5u;
    memset(s_mz_small, 0xA5, sizeof(s_mz_small));
    for (uint32_t i = 0; ok && i < 11u; i++) {
        ok = mz_init_buffer(2u, 480, 272, s_mz_small[i]) == 0u;
    }
    ok = ok && mz_init_buffer(1u, 480, 272, s_mz_buffer) == 0u;
    if (!ok) {
        mz_close();
        return 0;
    }
    w[0] = mz_next(1u, s_mz_small[0]);    /* the first decode gives nothing */
    w[1] = 0u;
    for (uint32_t i = 0; i < 8u; i++) {
        w[0] |= mz_next(1u, s_mz_small[i]);
        w[1] |= ((uint32_t)s_mz_pictures & 15u) << (4u * i);
    }
    for (uint32_t i = 0; i < 8u; i++) {
        (void)mz_which(s_mz_small[i], w + 2u + 3u * i);
        w[26u + i] = s_mz_small[0][i];
        w[34u + i] = s_mz_small[7][i];
    }
    mz_row(w[0], w);

    mz_step();
    memcpy(s_mz_small[8], s_mz_small[0], sizeof(s_mz_small[0]));
    memcpy(s_mz_small[9], s_mz_small[0], 8u);
    (void)mz_which(s_mz_small[8], w);
    (void)mz_which(s_mz_small[9], w + 3);
    (void)mz_which(s_mz_small[10], w + 6);
    mz_row(w[0], w);

    mz_step();
    w[0] = mz_next(1u, s_mz_buffer);
    w[1] = (uint32_t)s_mz_pictures;
    (void)mz_which(s_mz_buffer, w + 2);
    (void)mz_which(s_mz_small[0], w + 5);
    (void)mz_which(s_mz_small[7], w + 8);
    mz_row(w[0], w);

    static const MzRange k_whole = {0, 0, 480, 272};
    hle_arg_fill(w, 18u);
    mz_step();
    ok = mz_format(0) == 0u;
    mz_16(s_mz_small[7], &k_whole, w);
    mz_row(w[0], w);

    mz_step();
    ok = mz_format(3) == 0u && ok;
    w[0] = mz_decode(3u, s_mz_small[0]);
    w[1] = (uint32_t)s_mz_pictures;
    (void)mz_which(s_mz_small[0], w + 2);
    (void)mz_which(s_mz_small[7], w + 5);
    mz_row(w[0], w);
    mz_close();
    return ok;
}

/* ---- a feed that ends early ---- */

static void mz_list(uint32_t *list, uint32_t used, uint32_t number)
{
    if (used < 16u) {
        list[used >> 3] &= ~(15u << (4u * (used & 7u)));
        list[used >> 3] |= (number & 15u) << (4u * (used & 7u));
    }
}

/* Units and decodes until the getter refuses. Two lists, and the decodes that answered 0. Returns the refusal. */
static uint32_t mz_drain(uint32_t *lists, uint32_t *good)
{
    uint32_t shown = 0u, refused = 0u;
    mz_fill(lists, 0xFFFFFFFFu, 4u);
    for (uint32_t taken = 0; taken < 20u; taken++) {
        refused = mz_get();
        if (refused != 0u) {
            break;
        }
        uint32_t number = 0u, seen[2];
        for (; number < s_mz.pictures && s_mz_unit_bytes[number] != s_mz_au[5]; number++) {
        }
        mz_list(lists, taken, number);
        *good += mz_decode(0u, s_mz_to) == 0u;
        if (s_mz_pictures > 0) {
            mz_number(seen);
            mz_list(lists + 2, shown++, seen[1] == 0u ? seen[0] : 15u);
        }
    }
    return refused;
}

static int mz_end_row(uint32_t missing, int more)
{
    uint32_t w[31], unused = 0u;
    hle_arg_fill(w, 31u);
    mz_step();
    if (mz_open(5u) != 5u) {
        mz_close();
        mz_row(MZ_NO_PLACE, w);
        return 0;
    }
    const uint32_t packs = s_mv_movie_bytes / MV_PACK - 1u;
    const uint32_t given = missing == 0xFFu ? s_mz_unit_pack[9] + 1u : packs - missing;
    w[0] = packs;
    s_mz_limit = (1u + given) * MV_PACK;
    w[1] = mz_put();
    w[2] = 0u;
    for (uint32_t i = 0; i < s_mz.pictures; i++) {
        w[2] += s_mz_unit_pack[i] < given;
    }
    w[7] = w[14] = 0u;
    w[8] = mz_drain(w + 3, &w[7]);
    w[11] = mz_free();
    for (uint32_t i = 1u; i < 3u; i++) {
        const uint32_t from = mz_now();
        w[8u + i] = mz_get();
        const uint32_t took = mz_now() - from;
        if (took > w[14]) w[14] = took;
        w[11u + i] = mz_free();
    }
    memcpy(w + 15, s_mz_ring + 1, 12u);
    if (more) {
        s_mz_limit = s_mv_movie_bytes;
        w[18] = mz_put();
        w[23] = mz_drain(w + 19, &unused);
        w[24] = mz_free();
    }
    mz_fill(s_mz_to, MZ_BLANK, MZ_PIXELS);
    w[25] = mz_decode(2u, s_mz_to);
    w[26] = (uint32_t)s_mz_pictures;
    mz_number(w + 27);
    w[29] = s_mz_au[5];
    w[30] = s_mz_unit_bytes[0];
    mz_close();
    mz_row(w[8], w);
    return 1;
}

static int mz_ends(void)
{
    static const uint8_t k_missing[5] = {0, 1, 2, 5, 0xFF};
    int ok = 1;
    s_mz = (MzMovie){30, 17, 0, 15, 0, 6};
    mv_build_movie();
    for (uint32_t i = 0; i < 5u; i++) {
        ok = mz_end_row(k_missing[i], 0) && ok;
        ok = mz_end_row(k_missing[i], 1) && ok;
    }
    return ok;
}

/* ---- sound in a movie ---- */

static uint8_t s_mz_sound_es[4096] __attribute__((aligned(64)));
static uint8_t s_mz_pcm[8192 + 64] __attribute__((aligned(64)));
static uint32_t s_mz_sound_au[16] __attribute__((aligned(64)));
static void *s_mz_sound;
static uint32_t s_mz_sound_kind, s_mz_sound_found;

/* The stereo unit of hle-sound-codecs (351): random bits that src/rt/atrac3p decodes to a moderate sound, with the end
   mark behind them, so that zeros may follow. The end mark alone is 0x60. */
static const uint8_t k_mz_tone[20] = {0x20, 0x06, 0x80, 0xDD, 0x81, 0xD1, 0x19, 0x21, 0x54, 0x6C,
                                      0x39, 0xD1, 0x67, 0x35, 0x5A, 0x80, 0xE8, 0xB9, 0x79, 0x0C};
static const struct {
    uint16_t code;
    uint8_t silent;
} k_mz_sounds[4] = {{0x285C, 0}, {0x285C, 1}, {0x2822, 0}, {0x282E, 0}};

/* Twenty packs of private stream 1 with two units each, 8 bytes of header before each frame. The ring holds them all. */
#define MZ_SOUND_PACKS 20u
static void mz_sound_movie(uint32_t kind)
{
    const uint32_t code = k_mz_sounds[kind].code, frame = ((code & 0x3FFu) + 1u) * 8u;
    s_mz = (MzMovie){30, 17, 0, 5, 0, 1};
    mv_build_movie();                     /* for its header, which then names a second stream */
    s_mv_movie[0x81] = 2u;
    s_mv_movie[0x92] = 0xBDu;
    s_mv_movie[0xA0] = s_mv_movie[0xA1] = 2u;
    mv_be32(s_mv_movie + 0x0C, MZ_SOUND_PACKS * MV_PACK);
    memset(s_mv_movie + MV_PACK, 0, MZ_SOUND_PACKS * MV_PACK);
    s_mv_movie_bytes = (1u + MZ_SOUND_PACKS) * MV_PACK;
    for (uint32_t n = 0; n < MZ_SOUND_PACKS; n++) {
        uint8_t *p = s_mv_movie + (1u + n) * MV_PACK;
        const uint32_t end = 32u + 2u * (8u + frame), rest = MV_PACK - end - 6u;
        mv_pack_header(p, 10000u + n * 8360u);
        mv_be32(p + 14, 0x1BDu);
        p[18] = (uint8_t)((end - 20u) >> 8);
        p[19] = (uint8_t)(end - 20u);
        p[20] = p[21] = 0x80u;
        p[22] = 5u;
        mv_stamp(p + 23, 0x20u, MV_FIRST_PTS + n * 8360u);    /* then four bytes, 0: stream 0 */
        for (uint32_t at = 32u; at < end; at += 8u + frame) {
            mv_be32(p + at, 0x0FD00000u | code);
            if (k_mz_sounds[kind].silent) p[at + 8u] = 0x60u;
            else memcpy(p + at + 8u, k_mz_tone, sizeof(k_mz_tone));
        }
        mv_be32(p + end, 0x1BEu);
        p[end + 4u] = (uint8_t)(rest >> 8);
        p[end + 5u] = (uint8_t)rest;
        memset(p + end + 6u, 0xFF, rest);
    }
}

static uint32_t mz_sound_get(void)
{
    s_mz_sound_au[5] = 0u;
    return nkMpegGetAtracAu(&s_mz_mpeg, s_mz_sound, s_mz_sound_au, &s_mz_word);
}

/* `w` gets the handle's word, and sceMpegQueryAtracEsSize with its two. */
static int mz_sound_open(uint32_t kind, uint32_t *w)
{
    static int in, out;
    mz_sound_movie(kind);
    s_mz_sound = NULL;
    w[0] = mz_open(5u);
    if (w[0] != 5u) {
        return 0;
    }
    in = out = -1;
    w[1] = MZ_CALL(nkMpegQueryAtracEsSize(&s_mz_mpeg, &in, &out));
    w[2] = (uint32_t)in;
    w[3] = (uint32_t)out;
    if (w[1] != 0u || in <= 0 || in > (int)sizeof(s_mz_sound_es) || out <= 0 || out > 8192) {
        return 0;
    }
    mz_begin(MZ_CALL_US);
    s_mz_sound = nkMpegRegistStream(&s_mz_mpeg, 1, 0);
    (void)mz_end(0u);
    return s_mz_sound != NULL && MZ_CALL(nkMpegInitAu(&s_mz_mpeg, s_mz_sound_es, s_mz_sound_au)) == 0u;
}

static void mz_sound_close(void)
{
    if (s_mz_sound != NULL) s_mz_closed |= MZ_CALL(nkMpegUnRegistStream(&s_mz_mpeg, s_mz_sound));
    mz_close();
}

static int mz_sounds(void)
{
    int all = 1;
    for (uint32_t kind = 0; kind < 4u; kind++) {
        uint32_t w[40], good = 0u;
        hle_arg_fill(w, 40u);
        mz_step();
        const int ok = mz_sound_open(kind, w);
        if (ok) (void)mz_put();
        for (uint32_t i = 0; ok && i < 6u; i++) {
            uint32_t *d = w + 4u + 6u * i;
            d[0] = MZ_CALL(mz_sound_get());
            d[1] = s_mz_sound_au[5];
            d[2] = s_mz_sound_au[1];
            if (d[0] != 0u) {
                break;
            }
            memset(s_mz_pcm, 0x5A, sizeof(s_mz_pcm));
            sceKernelDcacheWritebackInvalidateAll();
            d[3] = MZ_CALL(nkMpegAtracDecode(&s_mz_mpeg, s_mz_sound_au, s_mz_pcm, i == 0u));
            sceKernelDcacheWritebackInvalidateAll();
            good += d[3] == 0u;
            uint32_t last = sizeof(s_mz_pcm) / 2u;
            for (; last > 0u && ((const uint16_t *)s_mz_pcm)[last - 1u] == 0x5A5Au; last--) {
            }
            d[4] = last;
            d[5] = mz_hash((const uint32_t *)s_mz_pcm, 2048u);
        }
        mz_sound_close();
        mz_row(w[7], w);
        if (good == 6u && !s_mz_sound_found) {
            s_mz_sound_found = 1u;
            s_mz_sound_kind = kind;
        }
        all = ok && all;
    }
    return all;
}

/* ---- times ---- */

static volatile uint32_t s_mz_count, s_mz_quit;

/* The weaker thread. It runs whenever the worker and the system leave it the processor. */
static int mz_witness(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    for (; !s_mz_quit;) {
        mz_go();
        s_mz_count++;
    }
    return 0;
}

typedef struct MzTime {
    uint32_t us[MZ_ROUNDS], counts[MZ_ROUNDS], made, first, others, last;
} MzTime;
static MzTime s_mz_times[4];

static void mz_sorted(uint32_t *list, uint32_t used, uint32_t value)
{
    for (; used > 0u && list[used - 1u] > value; used--) {
        list[used] = list[used - 1u];
    }
    list[used] = value;
}

static int mz_op_empty(void) { return 0; }
static int mz_op_wait(void) { return sceKernelDelayThread(MZ_WAIT_US); }
static int mz_op_loop(void)
{
    for (const uint32_t from = mz_now(); mz_now() - from < MZ_WAIT_US;) {
    }
    return 0;
}
static void *s_mz_op_to;
static int mz_op_get(void) { return (int)nkMpegGetAvcAu(&s_mz_mpeg, s_mz_stream, s_mz_au, &s_mz_word); }
static int mz_op_rgb(void)
{
    return (int)nkMpegAvcDecode(&s_mz_mpeg, s_mz_au, (int)MZ_STRIDE, &s_mz_pointer, &s_mz_pictures);
}
static int mz_op_yuv(void) { return (int)nkMpegAvcDecodeYCbCr(&s_mz_mpeg, s_mz_au, &s_mz_pointer, &s_mz_pictures); }
static int mz_op_csc(void) { return (int)nkMpegAvcCsc(&s_mz_mpeg, s_mz_pointer, s_mz_range, (int)MZ_STRIDE, s_mz_op_to); }
static int mz_op_copy(void) { return (int)nkMpegAvcCopyYCbCr(&s_mz_mpeg, s_mz_other, s_mz_buffer); }
static int mz_op_sound_get(void) { return (int)mz_sound_get(); }
static int mz_op_sound(void) { return (int)nkMpegAtracDecode(&s_mz_mpeg, s_mz_sound_au, s_mz_pcm, s_mz_times[2].made == 0u); }

/* One call. Nothing is written to the log, and nothing is fed, between the two looks at the clock. */
static uint32_t mz_time(MzTime *t, int (*call)(void))
{
    sceKernelDcacheWritebackInvalidateAll();
    mz_begin(MZ_CALL_US);
    const uint32_t count = s_mz_count, from = mz_now();
    const int answer = call();
    const uint32_t to = mz_now(), counted = s_mz_count;
    t->last = mz_end((uint32_t)answer);
    const uint32_t round = t->made++;
    if (round == 0u) t->first = t->last;
    t->others += t->last != t->first;
    if (round >= 3u && round - 3u < MZ_ROUNDS) {
        mz_sorted(t->us, round - 3u, to - from);
        mz_sorted(t->counts, round - 3u, counted - count);
    }
    return t->last;
}

/* Nine words for each of the first `calls` times. Their sentinels stay when fewer than all rounds were made. */
static void mz_times_out(uint32_t calls, uint32_t *w)
{
    for (uint32_t i = 0; i < calls; i++, w += 9) {
        const MzTime *t = &s_mz_times[i];
        if (t->made < MZ_ROUNDS + 3u) {
            w[0] = t->made;
            w[8] = t->last;
            continue;
        }
        w[0] = MZ_ROUNDS;
        w[1] = t->others;
        for (uint32_t k = 0; k < 3u; k++) {
            const uint32_t at = k * (MZ_ROUNDS - 1u) / 2u;
            w[2u + k] = t->us[at];
            w[5u + k] = t->counts[at];
        }
        w[8] = t->last;
    }
}

static void mz_times_row(uint32_t calls)
{
    uint32_t w[36];
    hle_arg_fill(w, 36u);
    mz_times_out(calls, w);
    mz_row(w[8], w);
}

/* A movie through the getter, a decoder (0 pixels, 1 mode 1, 2 mode 2) and, for the buffers, what follows. */
static int mz_time_movie(MzMovie movie, uint32_t mode)
{
    int ok = 1;
    mz_step();
    memset(s_mz_times, 0, sizeof(s_mz_times));
    s_mz = movie;
    mv_build_movie();
    const int width = s_mz.columns * 16, height = s_mz.rows * 16;
    ok = mz_open(5u) == 5u;
    if (ok && mode != 0u) {
        ok = mz_init_buffer(mode, width, height, s_mz_buffer) == 0u && mz_init_buffer(1u, width, height, s_mz_other) == 0u;
    }
    s_mz_range[0] = s_mz_range[1] = 0;
    s_mz_range[2] = width;
    s_mz_range[3] = height;
    s_mz_op_to = s_mz_to;
    for (uint32_t i = 0; ok && i < MZ_ROUNDS + 4u; i++) {
        s_mz_pointer = mode == 0u ? (void *)s_mz_to : (void *)s_mz_buffer;
        s_mz_pictures = 0;
        (void)mz_put();
        if (mz_time(&s_mz_times[0], mz_op_get) != 0u || mz_time(&s_mz_times[1], mode == 0u ? mz_op_rgb : mz_op_yuv) != 0u) {
            break;
        }
        if (mode == 0u || s_mz_pictures <= 0) continue;    /* the first decode gives no picture to convert */
        (void)mz_time(&s_mz_times[2], mz_op_csc);
        if (mode == 1u) (void)mz_time(&s_mz_times[3], mz_op_copy);
    }
    mz_close();
    mz_times_row(mode == 0u ? 2u : mode == 1u ? 4u : 3u);
    return ok;
}

static uint32_t s_mz_kept[MZ_VIDEO_BYTES / 4u];
static uint32_t s_mz_video_back = 1u;

static int mz_time_csc(void)
{
    volatile uint32_t *const video = (volatile uint32_t *)(uintptr_t)(MZ_VIDEO | MZ_UNCACHED);
    mz_step();
    memset(s_mz_times, 0, sizeof(s_mz_times));
    s_mz = (MzMovie){30, 17, 0, 5, 0, 1};
    mv_build_movie();
    const int ok = mz_open(5u) == 5u && mz_next(0u, s_mz_to) == 0u && mz_next(0u, s_mz_to) == 0u;
    mz_hand(30u, 17u);
    memset(s_mz_luma, 126, sizeof(s_mz_luma));
    memset(s_mz_tints, 128, sizeof(s_mz_tints));
    s_mz_pointer = s_mz_hand;
    s_mz_range[0] = s_mz_range[1] = 0;
    s_mz_range[2] = 480;
    for (uint32_t k = 0; ok && k < 3u; k++) {
        s_mz_range[3] = k == 1u ? 64 : 272;
        s_mz_op_to = k == 2u ? (void *)(uintptr_t)MZ_VIDEO : (void *)s_mz_to;
        if (mz_format(k == 2u ? 3 : 0) != 0u) {
            break;
        }
        for (uint32_t i = 0; k == 2u && i < MZ_VIDEO_BYTES / 4u; i++) {
            s_mz_kept[i] = video[i];
        }
        for (uint32_t i = 0; i < MZ_ROUNDS + 3u; i++) {
            (void)mz_time(&s_mz_times[k], mz_op_csc);
        }
        sceKernelDcacheWritebackInvalidateAll();
        for (uint32_t i = 0; k == 2u && i < MZ_VIDEO_BYTES / 4u; i++) {
            video[i] = s_mz_kept[i];
        }
        for (uint32_t i = 0; k == 2u && i < MZ_VIDEO_BYTES / 4u; i++) {
            s_mz_video_back &= video[i] == s_mz_kept[i];
        }
    }
    mz_close();
    mz_times_row(3u);
    return ok;
}

static int mz_time_sound(void)
{
    uint32_t w[28];
    hle_arg_fill(w, 28u);
    mz_step();
    memset(s_mz_times, 0, sizeof(s_mz_times));
    const int ok = mz_sound_open(s_mz_sound_kind, w);
    for (uint32_t i = 0; ok && i < MZ_ROUNDS + 3u; i++) {
        (void)mz_time(&s_mz_times[0], mz_op_sound_get);
    }
    if (ok) (void)mz_put();
    for (uint32_t i = 0; ok && i < MZ_ROUNDS + 3u; i++) {
        if (mz_time(&s_mz_times[1], mz_op_sound_get) != 0u) {
            break;
        }
        (void)mz_time(&s_mz_times[2], mz_op_sound);
    }
    mz_sound_close();
    hle_arg_fill(w, 28u);
    mz_times_out(3u, w);
    w[27] = s_mz_sound_kind;
    mz_row(w[8], w);
    return ok;
}

static int mz_time_rows(void)
{
    static int (*const ops[3])(void) = {mz_op_empty, mz_op_wait, mz_op_loop};
    mz_step();
    memset(s_mz_times, 0, sizeof(s_mz_times));
    for (uint32_t k = 0; k < 3u; k++) {
        for (uint32_t i = 0; i < MZ_ROUNDS + 3u; i++) {
            (void)mz_time(&s_mz_times[k], ops[k]);
        }
    }
    mz_times_row(3u);
    int ok = mz_time_movie((MzMovie){30, 17, 0, 35, 0, 1}, 0u);
    ok = mz_time_movie((MzMovie){30, 17, 0, 35, 0, 50}, 0u) && ok;
    ok = mz_time_movie((MzMovie){30, 17, 0, 35, 0, 1}, 1u) && ok;
    ok = mz_time_movie((MzMovie){23, 13, 0, 35, 0, 1}, 1u) && ok;
    ok = mz_time_movie((MzMovie){30, 17, 0, 35, 0, 1}, 2u) && ok;
    ok = mz_time_csc() && ok;
    return mz_time_sound() && ok;
}

static uint32_t mz_clock_row(int cpu, int bus)
{
    uint32_t w[3];
    mz_step();
    w[0] = MZ_CALL(nkClockSet(cpu, cpu, bus));
    w[1] = (uint32_t)nkClockCpu();
    w[2] = (uint32_t)nkClockBus();
    mz_row(w[0], w);
    return w[0];
}

static int mz_all_times(void)
{
    const int cpu = nkClockCpu(), bus = nkClockBus();
    s_mz_quit = 0;
    const SceUID witness = sceKernelCreateThread("nk-witness", mz_witness, 0x50, 0x1000, THREAD_ATTR_USER, NULL);
    if (witness < 0 || sceKernelStartThread(witness, 0, NULL) < 0) {
        return 0;
    }
    int ok = mz_time_rows();
    (void)mz_clock_row(333, 166);
    ok = mz_time_rows() && ok;
    ok = mz_clock_row(cpu, bus) == 0u && ok;
    s_mz_quit = 1;
    SceUInt wait = MZ_CALL_US;
    return sceKernelWaitThreadEnd(witness, &wait) >= 0 && sceKernelDeleteThread(witness) >= 0 && ok;
}

/* ---- copies from and into mode 2 ---- */

static void mz_copy_row(uint32_t *to, uint32_t *from, uint32_t words, uint32_t from_words, uint32_t number)
{
    static uint32_t was[2][MZ_BUFFER / 4u];
    uint32_t w[19] = {0u, 0u, 0u};
    mz_step();
    memcpy(was[0], to, words * 4u);
    memcpy(was[1], from, from_words * 4u);
    sceKernelDcacheWritebackInvalidateAll();
    w[0] = MZ_CALL(nkMpegAvcCopyYCbCr(&s_mz_mpeg, to, from));
    sceKernelDcacheWritebackInvalidateAll();
    for (uint32_t i = 0; i < words * 4u; i++) {
        w[1] += ((const uint8_t *)to)[i] != ((const uint8_t *)was[0])[i];
    }
    for (uint32_t i = 0; i < from_words * 4u; i++) {
        w[2] += ((const uint8_t *)from)[i] != ((const uint8_t *)was[1])[i];
    }
    for (uint32_t i = 0; i < 12u; i++) {
        w[3u + i] = mz_inside(to, to[i]);
    }
    (void)mz_which(to, w + 15);
    w[18] = number;
    mz_row(w[0], w);
}

static int mz_copies(void)
{
    s_mz = (MzMovie){30, 17, 0, 5, 0, 1};
    mv_build_movie();
    memset(s_mz_small, 0xA5, sizeof(s_mz_small));
    memset(s_mz_buffer, 0xA5, sizeof(s_mz_buffer));
    memset(s_mz_other, 0xA5, sizeof(s_mz_other));
    int ok = mz_open(5u) == 5u;
    for (uint32_t i = 0; ok && i < 3u; i++) {
        ok = mz_init_buffer(2u, 480, 272, s_mz_small[i]) == 0u;
    }
    ok = ok && mz_init_buffer(1u, 480, 272, s_mz_buffer) == 0u && mz_init_buffer(1u, 480, 272, s_mz_other) == 0u;
    /* Picture 0 in the first mode 2 buffer, picture 1 in the mode 1 one. */
    ok = ok && mz_next(1u, s_mz_small[0]) == 0u && mz_next(1u, s_mz_small[0]) == 0u && mz_next(1u, s_mz_buffer) == 0u;
    if (ok) {
        mz_copy_row(s_mz_small[1], s_mz_small[0], 32u, 32u, 0u);
        mz_copy_row(s_mz_other, s_mz_small[0], MZ_BUFFER / 4u, 32u, 0u);
        mz_copy_row(s_mz_small[2], s_mz_buffer, 32u, MZ_BUFFER / 4u, 1u);
    }
    mz_close();
    return ok;
}

/* ---- the run ---- */

static uint32_t s_mz_loads[2], s_mz_inited;

static int mz_linked(void)
{
    static const struct {
        const void *stub;
        uint32_t nid;
    } k_calls[] = {
        {(const void *)nkMpegInit, 0x682A619Bu}, {(const void *)nkMpegFinish, 0x874624D6u},
        {(const void *)nkMpegRingbufferQueryMemSize, 0xD7A29F46u}, {(const void *)nkMpegRingbufferConstruct, 0x37295ED8u},
        {(const void *)nkMpegRingbufferDestruct, 0x13407F13u}, {(const void *)nkMpegQueryMemSize, 0xC132E22Fu},
        {(const void *)nkMpegCreate, 0xD8C5F121u}, {(const void *)nkMpegDelete, 0x606A4649u},
        {(const void *)nkMpegRingbufferPut, 0xB240A59Eu}, {(const void *)nkMpegRingbufferAvailableSize, 0xB5F6DC87u},
        {(const void *)nkMpegRegistStream, 0x42560F23u}, {(const void *)nkMpegUnRegistStream, 0x591A4AA2u},
        {(const void *)nkMpegMallocAvcEsBuf, 0xA780CF7Eu}, {(const void *)nkMpegFreeAvcEsBuf, 0xCEB870B1u},
        {(const void *)nkMpegInitAu, 0x167AFD9Eu}, {(const void *)nkMpegQueryStreamOffset, 0x21FF80E4u},
        {(const void *)nkMpegQueryStreamSize, 0x611E9E11u}, {(const void *)nkMpegGetAvcAu, 0xFE246728u},
        {(const void *)nkMpegAvcDecodeMode, 0xA11C7026u}, {(const void *)nkMpegAvcDecode, 0x0E3C2E9Du},
        {(const void *)nkMpegAvcDecodeStop, 0x740FCCD1u}, {(const void *)nkMpegAvcDecodeDetail, 0x0F6C18D7u},
        {(const void *)nkMpegAvcQueryYCbCrSize, 0x211A057Cu}, {(const void *)nkMpegAvcInitYCbCr, 0x67179B1Bu},
        {(const void *)nkMpegAvcDecodeYCbCr, 0xF0EB1125u}, {(const void *)nkMpegAvcDecodeStopYCbCr, 0xF2930C9Cu},
        {(const void *)nkMpegAvcCsc, 0x31BD0272u}, {(const void *)nkMpegAvcCopyYCbCr, 0x0558B075u},
        {(const void *)nkMpegQueryAtracEsSize, 0xF8DCB679u}, {(const void *)nkMpegGetAtracAu, 0xE1CE83A7u},
        {(const void *)nkMpegAtracDecode, 0x800C44DFu}, {(const void *)nkSdkVersion, 0xFC114573u},
        {(const void *)nkSdkDeclare606, 0x358CA1BBu},
    };
    int all = 1;
    for (uint32_t i = 0; i < MZ_COUNT(k_calls); i++) {
        all = mv_linked(k_calls[i].stub, k_calls[i].nid) == 1u && all;
    }
    return all;
}

static int mz_control(void)
{
    uint32_t w[14];
    hle_arg_fill(w, 14u);
    mz_step();
    w[0] = s_mz_loads[0] = MZ_LOAD(sceUtilityLoadAvModule(PSP_AV_MODULE_AVCODEC));
    w[1] = s_mz_loads[1] = MZ_LOAD(sceUtilityLoadAvModule(PSP_AV_MODULE_MPEGBASE));
    w[2] = (uint32_t)mz_linked();
    w[12] = (uint32_t)nkClockCpu();
    w[13] = (uint32_t)nkClockBus();
    int ok = w[2] == 1u;
    if (ok) {
        w[3] = (uint32_t)nkSdkVersion();
        w[4] = MZ_CALL(nkSdkDeclare606(0x06060010));
        w[5] = (uint32_t)nkSdkVersion();
        w[6] = MZ_CALL(nkMpegInit());
        ok = s_mz_inited = w[6] == 0u;
    }
    if (ok) {
        w[7] = s_mz_ring_bytes = MZ_CALL(nkMpegRingbufferQueryMemSize((int)MZ_PACKETS));
        w[8] = s_mz_handle_bytes = MZ_CALL(nkMpegQueryMemSize(0));
        ok = w[7] != 0u && w[7] <= MZ_RING && w[8] != 0u && w[8] <= MZ_HANDLE;
    }
    if (ok) {
        w[9] = mz_open(2u);
        ok = w[9] == 2u;
        if (ok) {
            w[10] = mz_query(0u, 480, 272);
            w[11] = mz_query(1u, 480, 272);
            ok = w[10] != 0u && w[11] == 0u;
        }
        mz_close();
    }
    mz_go();
    s_arg_next++;
    hle_record("control", ok ? "PASS" : "FAIL", w[10], w, 14u);
    return ok;
}

static int mz_finish(void)
{
    uint32_t w[6];
    hle_arg_skip_to(k_mz_rows, MZ_COUNT(k_mz_rows) - 2u);
    hle_arg_fill(w, 6u);
    mz_step();
    if (s_mz_far != 0u) mz_close();
    w[0] = s_mz_opened;
    w[1] = s_mz_closed;
    if (s_mz_inited) w[2] = MZ_CALL(nkMpegFinish());
    w[3] = s_mz_video_back;
    w[4] = s_mz_headers;
    w[5] = s_mz_again;
    const int ok = w[2] == 0u && w[3] == 1u;
    mz_row(w[2], w);
    hle_arg_fill(w, 2u);
    mz_step();
    /* A library that did not finish still uses this program's memory. */
    for (uint32_t i = 0; i < 2u && (ok || !s_mz_inited); i++) {
        if (s_mz_loads[1u - i] == 0u) {
            w[i] = MZ_LOAD(sceUtilityUnloadAvModule(i == 0u ? PSP_AV_MODULE_MPEGBASE : PSP_AV_MODULE_AVCODEC));
        }
    }
    mz_row(w[0], w);
    return ok && w[0] == 0u && w[1] == 0u;
}

static struct {
    int (*part)(void);
    volatile int answer;
} s_mz_part;

static int mz_worker(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    s_mz_part.answer = s_mz_part.part();
    return 0;
}

/* A part's answer, or 0 when its thread could not be made. Main is stronger than the worker, so it can look at any time. */
static int mz_within_time(int (*part)(void), uint32_t started)
{
    const SceUID worker = sceKernelCreateThread("nk-mpeg-sizes", mz_worker, 0x28, 0x8000, THREAD_ATTR_USER, NULL);
    if (worker < 0) {
        return 0;
    }
    s_mz_part.part = part;
    s_mz_part.answer = 0;
    if (sceKernelStartThread(worker, 0, NULL) < 0) {
        (void)sceKernelDeleteThread(worker);
        return 0;
    }
    for (;;) {
        SceUInt look = MZ_LOOK_US;
        const uint32_t ended = (uint32_t)sceKernelWaitThreadEnd(worker, &look);
        if ((int)ended >= 0) {
            break;
        }
        const uint32_t now = mz_now();
        if (ended != MV_WAIT_TIMEOUT || now - started >= MZ_LIMIT_US ||
            (s_mz_calling && now - s_mz_began >= s_mz_allowed)) {
            hle_need_restart(HLE_STEP_LINE("worker-timeout") HLE_STEP_LINE("restart-needed"));
            return 0;
        }
    }
    return sceKernelDeleteThread(worker) < 0 ? 0 : s_mz_part.answer;
}

/* A part that fails ends the run, but the library is closed and the modules are unloaded. */
static int hle_run(void)
{
    static int (*const parts[])(void) = {mz_control, mz_sizes, mz_by_hand, mz_movies, mz_mode_2, mz_ends, mz_sounds,
                                        mz_all_times, mz_fresh, mz_copies};
    const uint32_t started = mz_now();
    int ok = 1;
    for (uint32_t i = 0; ok && i < MZ_COUNT(parts); i++) {
        ok = mz_within_time(parts[i], started);
    }
    if (s_hle_restart_needed) {
        return 0;    /* no row after it: the run has failed */
    }
    return mz_within_time(mz_finish, started) && ok;
}

#endif /* HLE_CASE_MPEG_SIZES */

/* ------------------------------------------------------------------------- */
#if PSP_ORACLE_CASE == HLE_CASE_SAVEDATA_CODES

/* #1386, #3511, #6398: what the savedata utility answers when something is wrong: buffers that are too small, empty names,
   damaged files, unknown modes; GETSIZE for a save that exists; what LIST matches; how long each step lasts; and Update
   and ShutdownStart at the wrong moment. Only modes that end without a person are used. Nothing is drawn.

   Memory Stick: only the seven folders of k_sv_folders, all named NKPROB..., with at most 8 KB in each file. Row control
   lists ms0:/PSP/SAVEDATA first; when a name there starts with NKPROB, or the list does not end, nothing is written and
   every other row is SKIP. Foreign entries are only counted, and no name is recorded. A game name and a save name are
   never both empty. Row clean removes the folders and lists again.

   All parts share one deadline, and after SV_SOFT_US no new part but the cleanup begins. A late worker is never ended and
   starts nothing new (sv_go). A dialog gets at most SV_POLLS polls; one that stays ends the run: the folders are removed,
   no further dialog is started, and the program stays loaded and asks for a restart. In both cases, and only then,
   folders may be left; the next run then refuses to start.

   Every dialog is driven as a game does it: GetStatus once a VBLANK, Update(1) at status 2, ShutdownStart once at status 3,
   its end at status 0. The caller's priority is 0x28, the utility's threads have 16 to 19. The parameter block has 0x600
   bytes. Words the utility may write hold 0xA5A5A5A5 before, so that value means "not written" or "not asked".

   "call" is InitStart's answer when that isn't 0, otherwise ShutdownStart's. "status" holds the values GetStatus gave, one
   digit for each change, the first highest (14: an error), without 4, which a poll may miss. A row's result is the number of its dialogs whose "call" is not 0 or that were
   not made; for rows of one dialog, InitStart's answer. Rows:

   - control (12): own and foreign entries of ms0:/PSP/SAVEDATA, 1 when the list ended; sceIoGetstat of an own folder (must
     fail); the four calls are linked (a bit each, 15); GetStatus without a dialog and InitStart with a size of 0x10 (both
     must fail); CPU and bus clock in MHz; the SDK version before, the answer to declaring 0x06060010, the version after.
     FAIL, and nothing after it, when one of them is wrong.
   - saves (16): AUTOSAVE of KEY (with a made-up key), BARE, M and OTHER (key of zeros; OTHER is NKPROBC012's save MAIN),
     1,024 bytes each. Four words each: result, folder files (see below), size of DATA.BIN, size of PARAM.SFO.
   - files (12): three words for each of them: leading bytes of DATA.BIN that equal what was given; the first word of
     SAVEDATA_PARAMS in PARAM.SFO; how many of its 128 bytes are not 0.
   - load-key-..., load-bare-... (24): AUTOLOAD, READDATASECURE, READDATA (modes 0, 15, 16), eight words each: result;
     status; call; the bind word (+0x34); dataSize (+0x7c); bytes of the 2,048-byte buffer that are not 0xA5 (for the whole
     save 1,020) and, from bit 16, the last one's place counted from 1; leading bytes that equal what was saved; the
     first word of the title (+0x80). full: dataBufSize is 1,024; roomy 2,048; small 1,023; half 512; zero 0; noname: an
     empty fileName; nofile: a file that isn't there. null: dataBuf NULL with dataBufSize 0, asked only when all three
     dialogs of "zero" answered an error and wrote nothing. NULL with a size is not asked: a write there can stop the PSP.
   - key-..., bare-... (24): the same with a buffer of 2,048 after one change of the files: data-minus: one byte less;
     data-half; data-empty; data-plus: 16 bytes more; data-changed: byte 256 inverted; data-gone; sfo-magic: its first byte
     inverted; sfo-title: the first letter of TITLE; sfo-params: byte 32 of SAVEDATA_PARAMS; sfo-half; sfo-empty.
     key-restored and bare-restored come last, with the files as they were (a control: as roomy).
   - list-N (24): four LISTs of k_sv_lists, six words each: result; call; resultCount; bytes of the eight entries that are not
     0xA5; a digit for each entry, the first lowest: 0 not written, 1-7 the folder of that place in k_sv_folders without the
     game's name, 8-14 the same with it, 15 another name; from bit 0 the first entry's st_mode and, from bit 24, the number of
     entries whose name is another one.
   - gs-... (14), one GETSIZE: result; status; call; then words 4 to 14 of sizeInfo: sector size, free sectors, free KB,
     free text (2), needed KB, needed text (2), overwrite KB, overwrite text (2). The save is KEY and the entry a secure
     one named DATA.BIN, but: none: no entry; other: another file name; normal: a normal entry; two: both; null: no sizeInfo.
     fits... ask for 8,192 bytes, over... for the free space and ten sectors.
   - edge-..., (12): the largest size that GETSIZE still takes, found by halving between the free space less 16 sectors and
     plus 16 sectors. "need": neededKB is 0. "write": overwriteKB is 0 or neededKB is 0. Words: sector size; bit 0 the
     low end was taken, bit 1 the high end was not (3, or the row says nothing); free bytes less the size found (low word);
     result there; then of one byte more: result, needed KB and text (2), overwrite KB and text (2); dialogs made, which is the
     result too.
     missing: a save that isn't there. other, normal: as above.
   - make-... (24): AUTOSAVE, MAKEDATASECURE, MAKEDATA (1, 13, 14); change-... (24): WRITEDATASECURE, WRITEDATA, ERASE (17, 18,
     20); erase-... (24): ERASESECURE (19) with good, noname and nosave. Eight words for each dialog: result; status; call;
     dataSize; folder files before and, from bit 8, after; size of DATA.BIN, and bit 31 when it isn't what it was before;
     size of PARAM.SFO, and bit 31 the same; leading bytes of DATA.BIN that equal what was given.
     Before a make dialog the folder is absent, before a change dialog it holds KEY's files as they were saved. Each gives
     768 new bytes in a buffer said to have 1,024. nodata: dataSize is 0; over: dataSize 1,024, dataBufSize 512; nobuffer:
     dataBufSize 0; noname: empty fileName; nosave: empty saveName (folder NKPROBC01); nogame: empty gameName and the save
     NKPROBC01X; sfo: fileName PARAM.SFO; nokey: a key of zeros; again: the other state before (make: the files are there and
     `overwrite` is 0; change: no folder).
   - t-... (24): five rounds of one dialog. Least, middle and most of: VBLANKs to status 2, at status 2, from ShutdownStart to
     0, and all together; then microseconds of InitStart, the first Update, ShutdownStart, and the whole dialog.
     Result: rounds whose result word was 0. All of these are times.
   - moment-N (20), three rounds of AUTOLOAD: GetStatus, Update(1), ShutdownStart, GetStatus, one after the other right after
     InitStart, at the first status 2, at status 3, right after the accepted ShutdownStart, and after status 0.
   - no-update (6): AUTOLOAD without an Update for 120 VBLANKs: status until then, status at all; result; call; VBLANKs
     from the start to status 2 and to status 3 (both times).
   - no-poll-N (6): 120 VBLANKs without any call after InitStart and after ShutdownStart: two GetStatus after each, result, call.
   - clean (10): own and foreign entries and the end of the list before the folders are removed; for the seven folders
     sceIoGetstat after it, which must say absent. Its result is 1 when one is left.
   - clean-list (3): the same three words afterwards: own must be 0 and foreign what it was in row control.
   - modes (14): modes 23 and -1 for a save that isn't there, last: result; status; call; bind; dataSize; bytes of the buffer that
     are not 0xA5; folder files afterwards. Result: as above.

   "folder files": bit 0 the folder is there, bit 1 PARAM.SFO, bit 2 DATA.BIN.

   Two runs have to agree in every word but these. Times: the t- rows, and words 4 and 5 of no-update. Free figures of the
   Memory Stick: words 4 to 7 of the gs- rows, and 8 to 13 of the gs-over rows. What the PSP encrypts with a random start, for
   a save with a key: the leading equal bytes of DATA.BIN (word 0 of files, the eighth word of a make or change dialog) and
   words 1 and 2 of files; and the sixth and seventh word of a dialog of the key-data- rows, if it wrote garbled bytes. Foreign
   entries and free figures are the same as long as nothing else wrote to the Memory Stick in between. Words 12 to 15 of the
   moment- rows are read while the utility closes, so a status there can be 4 or 0. */

__asm__(MV_LIBRARY_AS("nk_sysmem", "SysMemUserForUser", "0x40000000")
        MV_STUB("nk_sysmem", 0xFC114573, nkSdkVersion)
        MV_STUB("nk_sysmem", 0x358CA1BB, nkSdkDeclare606) ".text\n");
int nkSdkVersion(void);
int nkSdkDeclare606(int version);

#define SV_LIMIT_US 240000000u    /* for all parts together */
#define SV_SOFT_US 195000000u     /* after this no new part begins but the cleanup */
#define SV_POLLS 1200u
#define SV_QUIET 120u             /* VBLANKs without a call */
#define SV_ABSENT 0x80010002u
#define SV_ROOT "ms0:/PSP/SAVEDATA"
#define SV_GAME "NKPROBC01"
#define SV_ROOM 2048u             /* the data buffer */
#define SV_SAVED 1024u            /* what each save holds */
#define SV_GIVEN 768u             /* what make and change dialogs give */
#define SV_FILE_MAX 8192u
#define SV_PARAM 0x600u
#define SV_ENTRIES 8u
#define SV_ENTRY 72u
#define SV_COUNT(a) ((uint32_t)(sizeof(a) / sizeof((a)[0])))

static const HleArgRow k_sv_rows[] = {
    {"control", 12u}, {"saves", 16u}, {"files", 12u},
    {"load-key-full", 24u}, {"load-key-roomy", 24u}, {"load-key-small", 24u}, {"load-key-half", 24u}, {"load-key-zero", 24u},
    {"load-key-noname", 24u}, {"load-key-nofile", 24u}, {"load-key-null", 24u},
    {"load-bare-full", 24u}, {"load-bare-roomy", 24u}, {"load-bare-small", 24u}, {"load-bare-half", 24u},
    {"load-bare-zero", 24u}, {"load-bare-noname", 24u}, {"load-bare-nofile", 24u}, {"load-bare-null", 24u},
    {"list-0", 24u}, {"list-1", 24u}, {"list-2", 24u}, {"list-3", 24u}, {"list-4", 24u}, {"list-5", 24u},
    {"gs-fits", 14u}, {"gs-fits-none", 14u}, {"gs-fits-other", 14u}, {"gs-fits-normal", 14u}, {"gs-fits-two", 14u},
    {"gs-over", 14u}, {"gs-over-other", 14u}, {"gs-over-normal", 14u}, {"gs-over-two", 14u}, {"gs-null", 14u},
    {"edge-need-missing", 12u}, {"edge-need", 12u}, {"edge-need-other", 12u}, {"edge-need-normal", 12u},
    {"edge-write", 12u}, {"edge-write-other", 12u},
    {"make-good", 24u}, {"make-nodata", 24u}, {"make-over", 24u}, {"make-nobuffer", 24u}, {"make-noname", 24u},
    {"make-nosave", 24u}, {"make-nogame", 24u}, {"make-sfo", 24u}, {"make-nokey", 24u}, {"make-again", 24u},
    {"change-good", 24u}, {"change-nodata", 24u}, {"change-over", 24u}, {"change-nobuffer", 24u}, {"change-noname", 24u},
    {"change-nosave", 24u}, {"change-nogame", 24u}, {"change-sfo", 24u}, {"change-nokey", 24u}, {"change-again", 24u},
    {"erase-secure", 24u},
    {"key-data-minus", 24u}, {"key-data-half", 24u}, {"key-data-empty", 24u}, {"key-data-plus", 24u},
    {"key-data-changed", 24u}, {"key-data-gone", 24u}, {"key-sfo-magic", 24u}, {"key-sfo-title", 24u},
    {"key-sfo-params", 24u}, {"key-sfo-half", 24u}, {"key-sfo-empty", 24u}, {"key-restored", 24u},
    {"bare-data-minus", 24u}, {"bare-data-half", 24u}, {"bare-data-empty", 24u}, {"bare-data-plus", 24u},
    {"bare-data-changed", 24u}, {"bare-data-gone", 24u}, {"bare-sfo-magic", 24u}, {"bare-sfo-title", 24u},
    {"bare-sfo-params", 24u}, {"bare-sfo-half", 24u}, {"bare-sfo-empty", 24u}, {"bare-restored", 24u},
    {"t-getsize", 24u}, {"t-list", 24u}, {"t-sizes", 24u}, {"t-autoload", 24u}, {"t-readdata", 24u}, {"t-autosave", 24u},
    {"t-makedata", 24u}, {"t-writedata", 24u},
    {"moment-0", 20u}, {"moment-1", 20u}, {"moment-2", 20u}, {"no-update", 6u},
    {"no-poll-0", 6u}, {"no-poll-1", 6u}, {"no-poll-2", 6u},
    {"clean", 10u}, {"clean-list", 3u}, {"modes", 14u},
};
#define SV_ROWS SV_COUNT(k_sv_rows)
#define SV_CLEAN_ROW (SV_ROWS - 3u)

enum { SV_KEY, SV_BARE, SV_M, SV_OTHER, SV_TRY, SV_NOSAVE, SV_NOGAME, SV_FOLDERS };
/* The folder, and the game and save name that give it. */
static const struct {
    const char *folder, *game, *save;
} k_sv_folders[SV_FOLDERS] = {
    {"NKPROBC01MAIN", SV_GAME, "MAIN"}, {"NKPROBC01MAIL", SV_GAME, "MAIL"}, {"NKPROBC01M", SV_GAME, "M"},
    {"NKPROBC012MAIN", "NKPROBC012", "MAIN"}, {"NKPROBC01TRY", SV_GAME, "TRY"},
    {"NKPROBC01", SV_GAME, ""}, {"NKPROBC01X", "", "NKPROBC01X"},
};

static uint8_t s_sv_param[SV_PARAM] __attribute__((aligned(64)));
static uint8_t s_sv_data[SV_ROOM] __attribute__((aligned(64)));
static uint8_t s_sv_saved[SV_SAVED], s_sv_given[SV_SAVED];
static uint8_t s_sv_file[SV_FILE_MAX + 64u] __attribute__((aligned(64)));
/* KEY's and BARE's files as they were saved: [save][0 DATA.BIN, 1 PARAM.SFO]. */
static uint8_t s_sv_kept[2][2][SV_FILE_MAX] __attribute__((aligned(64)));
static uint32_t s_sv_kept_size[2][2];
static uint32_t s_sv_size_info[15] __attribute__((aligned(64)));
static uint8_t s_sv_size_entry[2][24] __attribute__((aligned(64)));
static uint32_t s_sv_id_info[3] __attribute__((aligned(64)));
static uint8_t s_sv_ids[SV_ENTRIES * SV_ENTRY] __attribute__((aligned(64)));
static uint32_t s_sv_used[7] __attribute__((aligned(64)));
static SceIoDirent s_sv_entry;
static uint32_t s_sv_foreign;        /* of row control */
static uint64_t s_sv_free;           /* bytes, of the last GETSIZE */
static uint32_t s_sv_sector;
static int s_sv_ours;                /* the folders were absent, so whatever is in them is ours */
static int s_sv_stuck;               /* a dialog did not end: no further one is started */
static int s_sv_failed;              /* a file of ours could not be written or removed */

/* Before every call and every row. A late worker starts nothing new. */
static void sv_go(void)
{
    for (; s_hle_restart_needed;) {
        sceKernelSleepThread();
    }
}

static void sv_step(const char *step)
{
    sv_go();
    hle_step(step);
    sv_go();
}

static void sv_row(uint32_t result, const uint32_t *w)
{
    sv_go();
    hle_arg_row(k_sv_rows, result, w);
}

static const char *sv_name(void) { return k_sv_rows[s_arg_next].case_id; }    /* of the row that comes next */

/* ---- files ---- */

static const char *const k_sv_files[2] = {"DATA.BIN", "PARAM.SFO"};

static const char *sv_path(int folder, const char *file)
{
    static char path[96];
    snprintf(path, sizeof(path), SV_ROOT "/%s%s%.31s", k_sv_folders[folder].folder, file ? "/" : "", file ? file : "");
    return path;
}

/* The size of a file, or HLE_SENTINEL when it isn't there. */
static uint32_t sv_size(int folder, int file)
{
    SceIoStat st;
    memset(&st, 0, sizeof(st));
    sv_go();
    return sceIoGetstat(sv_path(folder, k_sv_files[file]), &st) < 0 ? HLE_SENTINEL : (uint32_t)st.st_size;
}

static uint32_t sv_there(int folder)
{
    SceIoStat st;
    memset(&st, 0, sizeof(st));
    sv_go();
    return (uint32_t)(sceIoGetstat(sv_path(folder, NULL), &st) >= 0) | (uint32_t)(sv_size(folder, 1) != HLE_SENTINEL) << 1 |
           (uint32_t)(sv_size(folder, 0) != HLE_SENTINEL) << 2;
}

/* The bytes read into s_sv_file, at most SV_FILE_MAX; 0 when it can't be read. */
static uint32_t sv_read(int folder, int file)
{
    memset(s_sv_file, 0, sizeof(s_sv_file));
    sv_go();
    const SceUID fd = sceIoOpen(sv_path(folder, k_sv_files[file]), PSP_O_RDONLY, 0);
    if (fd < 0) {
        return 0;
    }
    const int got = sceIoRead(fd, s_sv_file, SV_FILE_MAX);
    (void)sceIoClose(fd);
    return got < 0 ? 0u : (uint32_t)got;
}

static void sv_write(int folder, int file, const uint8_t *bytes, uint32_t size)
{
    sv_go();
    const SceUID fd = sceIoOpen(sv_path(folder, k_sv_files[file]), PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
    if (fd < 0) {
        s_sv_failed = 1;
        return;
    }
    s_sv_failed |= size && sceIoWrite(fd, bytes, size) != (int)size;
    s_sv_failed |= sceIoClose(fd) < 0;
}

/* Removes the regular files of one own folder, and the folder. */
static void sv_remove(int folder)
{
    static char names[8][32];
    uint32_t count = 0;
    if (!s_sv_ours) {
        return;
    }
    sv_go();
    const SceUID dir = sceIoDopen(sv_path(folder, NULL));
    if (dir < 0) {
        s_sv_failed |= (uint32_t)dir != SV_ABSENT;
        return;
    }
    for (uint32_t i = 0; i < 16u; i++) {
        memset(&s_sv_entry, 0, sizeof(s_sv_entry));
        if (sceIoDread(dir, &s_sv_entry) <= 0) {
            break;
        }
        if (FIO_S_ISREG(s_sv_entry.d_stat.st_mode) && count < SV_COUNT(names) && strlen(s_sv_entry.d_name) < sizeof(names[0]) &&
            !strchr(s_sv_entry.d_name, '/')) {
            strcpy(names[count++], s_sv_entry.d_name);
        }
    }
    (void)sceIoDclose(dir);
    for (uint32_t i = 0; i < count; i++) {
        sv_go();
        s_sv_failed |= sceIoRemove(sv_path(folder, names[i])) < 0;
    }
    sv_go();
    s_sv_failed |= sceIoRmdir(sv_path(folder, NULL)) < 0;
}

/* KEY's or BARE's two files as they were saved, in `folder`. */
static void sv_restore(int folder, int save)
{
    if (!(sv_there(folder) & 1u)) {
        sv_go();
        s_sv_failed |= sceIoMkdir(sv_path(folder, NULL), 0777) < 0;
    }
    for (int file = 0; file < 2; file++) {
        sv_write(folder, file, s_sv_kept[save][file], s_sv_kept_size[save][file]);
    }
}

/* Own entries, foreign entries, 1 when the list came to its end. */
static void sv_list_root(uint32_t *w)
{
    w[0] = w[1] = w[2] = 0;
    sv_go();
    const SceUID dir = sceIoDopen(SV_ROOT);
    if (dir < 0) {
        return;
    }
    for (uint32_t i = 0; i < 4096u && !w[2]; i++) {
        memset(&s_sv_entry, 0, sizeof(s_sv_entry));
        const int got = sceIoDread(dir, &s_sv_entry);
        if (got < 0) {
            break;
        }
        const char *name = s_sv_entry.d_name;
        uint32_t k = 0;
        for (; k < 6u && (name[k] & ~0x20) == "NKPROB"[k]; k++) {
        }
        w[2] = got == 0;
        w[0] += got && k == 6u;
        w[1] += got && k < 6u && strcmp(name, ".") && strcmp(name, "..");
    }
    (void)sceIoDclose(dir);
    memset(&s_sv_entry, 0, sizeof(s_sv_entry));
}

/* ---- one dialog ---- */

static void sv_put(uint32_t offset, uint32_t value) { memcpy(s_sv_param + offset, &value, sizeof(value)); }

static uint32_t sv_get(const uint8_t *from, uint32_t offset)
{
    uint32_t value;
    memcpy(&value, from + offset, sizeof(value));
    return value;
}

static uint32_t sv_pointer(const void *p) { return (uint32_t)(uintptr_t)p; }

static void sv_text(uint32_t offset, const char *text) { strcpy((char *)s_sv_param + offset, text); }

/* SceUtilitySavedataParam, by the offsets that case 180's assertions check against the header. */
static void sv_ask(uint32_t mode, const char *game, const char *save, const char *file, int key)
{
    memset(s_sv_param, 0, sizeof(s_sv_param));
    sv_put(0x00u, SV_PARAM);
    sv_put(0x04u, 1u);              /* English */
    sv_put(0x08u, 1u);              /* cross accepts */
    sv_put(0x0cu, 17u);             /* the utility's threads, as in case 180 */
    sv_put(0x10u, 19u);
    sv_put(0x14u, 18u);
    sv_put(0x18u, 16u);
    sv_put(0x1cu, HLE_SENTINEL);    /* result */
    sv_put(0x30u, mode);
    sv_put(0x34u, HLE_SENTINEL);    /* bind */
    sv_text(0x3cu, game);
    sv_text(0x4cu, save);
    sv_text(0x64u, file);
    sv_put(0x7cu, HLE_SENTINEL);    /* dataSize */
    if (key) {
        memcpy(s_sv_param + 0x5dcu, "NKPROBC01KEY0001", 16u);    /* made up */
    }
}

static void sv_buffer(const void *buffer, uint32_t size)
{
    sv_put(0x74u, sv_pointer(buffer));
    sv_put(0x78u, size);
}

static void sv_give(const uint8_t *bytes, uint32_t data_size, uint32_t buffer_size)
{
    memset(s_sv_data, 0, sizeof(s_sv_data));
    memcpy(s_sv_data, bytes, SV_SAVED);
    sv_buffer(s_sv_data, buffer_size);
    sv_put(0x7cu, data_size);
    sv_put(0x38u, 1u);              /* overwrite */
    sv_text(0x80u, "NK probe");     /* title, save title, detail */
    sv_text(0x100u, "NK probe");
    sv_text(0x180u, "NK probe");
}

typedef struct SvRun {
    uint32_t init, shutdown, result, status;
    uint32_t vblanks[4];    /* to status 2, at 2, from ShutdownStart to 0, all */
    uint32_t us[4];         /* InitStart, first Update, ShutdownStart, all */
} SvRun;

enum { SV_PLAIN, SV_MOMENTS, SV_NO_UPDATE, SV_NO_POLL };
static uint32_t s_sv_seen[20];

static uint32_t sv_now(void) { return sceKernelGetSystemTimeLow(); }

static uint32_t sv_call(const SvRun *r) { return r->init ? r->init : r->shutdown; }

static uint32_t sv_digit(uint32_t status) { return status <= 4u ? status : 0xEu; }

static void sv_wait(uint32_t vblanks)
{
    for (uint32_t i = 0; i < vblanks; i++) {
        sv_go();
        (void)sceDisplayWaitVblankStart();
    }
}

/* PSPSDK declares Update as returning nothing; this is what it leaves in $v0. */
static uint32_t sv_update(void)
{
    return (uint32_t)((int (*)(int))hle_arg_address((uintptr_t)sceUtilitySavedataUpdate))(1);
}

static uint32_t sv_moment(uint32_t which)
{
    uint32_t *w = s_sv_seen + which * 4u;
    w[0] = (uint32_t)sceUtilitySavedataGetStatus();
    w[1] = sv_update();
    w[2] = (uint32_t)sceUtilitySavedataShutdownStart();
    w[3] = (uint32_t)sceUtilitySavedataGetStatus();
    return w[2];
}

/* 1 when the dialog ended or was refused by InitStart. */
static int sv_dialog_as(const char *step, SvRun *r, int way)
{
    memset(r, 0xA5, sizeof(*r));
    memset(s_sv_seen, 0xA5, sizeof(s_sv_seen));
    if (s_sv_stuck) {
        return 0;
    }
    if (step) {
        sv_step(step);
    }
    sv_go();
    const uint32_t start = sv_now(), start_vblank = (uint32_t)sceDisplayGetVcount();
    r->init = (uint32_t)sceUtilitySavedataInitStart((SceUtilitySavedataParam *)(void *)s_sv_param);
    r->us[0] = sv_now() - start;
    r->status = 0;
    if ((int)r->init < 0) {
        r->status = sv_digit((uint32_t)sceUtilitySavedataGetStatus());
        r->result = sv_get(s_sv_param, 0x1cu);
        return 1;
    }
    int asked = 0, ended = 0;
    uint32_t last = HLE_SENTINEL, two = 0, two_at = 0, three_at = 0, closed_at = 0, mark;
    if (way == SV_MOMENTS) {
        ended = sv_moment(0) == 0u;
    } else if (way == SV_NO_POLL) {
        sv_wait(SV_QUIET);
        s_sv_seen[0] = (uint32_t)sceUtilitySavedataGetStatus();
        s_sv_seen[1] = (uint32_t)sceUtilitySavedataGetStatus();
    }
    for (uint32_t poll = 0; poll < SV_POLLS; poll++) {
        sv_go();
        const uint32_t status = (uint32_t)sceUtilitySavedataGetStatus(), vblank = (uint32_t)sceDisplayGetVcount();
        if (status != last && status != 4u) {    /* 4, closing, is seen or not by the moment of the poll */
            r->status = r->status << 4 | sv_digit(status);
            last = status;
        }
        if (way == SV_NO_UPDATE && poll == SV_QUIET) {
            s_sv_seen[0] = r->status;
        }
        if (status == 2u) {
            if (!two) {
                two = 1;
                two_at = vblank;
                r->vblanks[0] = vblank - start_vblank;
                if (way == SV_MOMENTS) {
                    ended |= sv_moment(1) == 0u;
                }
            }
            if (way != SV_NO_UPDATE || poll >= SV_QUIET) {
                mark = sv_now();
                (void)sv_update();
                if (r->us[1] == HLE_SENTINEL) {
                    r->us[1] = sv_now() - mark;
                }
            }
        } else if (status == 3u && !asked) {
            asked = 1;
            three_at = vblank;
            r->vblanks[1] = two ? vblank - two_at : HLE_SENTINEL;
            s_sv_seen[19] = way == SV_NO_UPDATE ? three_at - start_vblank : s_sv_seen[19];
            mark = sv_now();
            if (way == SV_MOMENTS) {
                r->shutdown = sv_moment(2);
                (void)sv_moment(3);
            } else {
                r->shutdown = (uint32_t)sceUtilitySavedataShutdownStart();
            }
            r->us[2] = sv_now() - mark;
            closed_at = vblank;
            ended |= (int)r->shutdown >= 0;
            if (way == SV_NO_POLL) {
                sv_wait(SV_QUIET);
                s_sv_seen[2] = (uint32_t)sceUtilitySavedataGetStatus();
                s_sv_seen[3] = (uint32_t)sceUtilitySavedataGetStatus();
            }
        } else if ((status == 0u || (int)status < 0) && ended) {    /* an ended dialog's status is an error the second time */
            r->vblanks[2] = asked ? vblank - closed_at : HLE_SENTINEL;
            r->vblanks[3] = vblank - start_vblank;
            r->us[3] = sv_now() - start;
            r->result = sv_get(s_sv_param, 0x1cu);
            if (way == SV_MOMENTS) {
                (void)sv_moment(4);
            }
            return 1;
        }
        (void)sceDisplayWaitVblankStart();
    }
    r->result = sv_get(s_sv_param, 0x1cu);
    s_sv_stuck = 1;
    return 0;
}

static int sv_dialog(const char *step, SvRun *r) { return sv_dialog_as(step, r, SV_PLAIN); }

static uint32_t sv_same(const uint8_t *a, const uint8_t *b, uint32_t bytes)
{
    uint32_t i = 0;
    for (; i < bytes && a[i] == b[i]; i++) {
    }
    return i;
}

/* How many bytes are not 0xA5, and from bit 16 the place of the last one, counted from 1. */
static uint32_t sv_written(const uint8_t *bytes, uint32_t size)
{
    uint32_t count = 0, end = 0;
    for (uint32_t i = 0; i < size; i++) {
        if (bytes[i] != 0xA5u) {
            count++;
            end = i + 1u;
        }
    }
    return count | end << 16;
}

/* ---- control and the four saves ---- */

static uint32_t sv_linked(void)
{
    return (uint32_t)(mv_linked((const void *)sceUtilitySavedataInitStart, 0x50C4CD57u) == 1u) |
           (uint32_t)(mv_linked((const void *)sceUtilitySavedataGetStatus, 0x8874DBE0u) == 1u) << 1 |
           (uint32_t)(mv_linked((const void *)sceUtilitySavedataUpdate, 0xD4B95FFBu) == 1u) << 2 |
           (uint32_t)(mv_linked((const void *)sceUtilitySavedataShutdownStart, 0x9790B33Cu) == 1u) << 3;
}

static int sv_control(void)
{
    uint32_t w[12];
    SceIoStat st;
    hle_arg_fill(w, 12u);
    for (uint32_t i = 0; i < SV_SAVED; i++) {
        s_sv_saved[i] = (uint8_t)(i * 7u + 0x4eu);
        s_sv_given[i] = (uint8_t)(i * 11u + 0x21u);
    }
    sv_step("control-list");
    sv_list_root(w);
    s_sv_foreign = w[1];
    memset(&st, 0, sizeof(st));
    sv_step("control-absent");
    w[3] = (uint32_t)sceIoGetstat(sv_path(SV_KEY, NULL), &st);
    w[4] = sv_linked();
    if (w[4] == 15u) {
        sv_step("control-no-dialog");
        w[5] = (uint32_t)sceUtilitySavedataGetStatus();
        sv_ask(22u, SV_GAME, "NOPE", "DATA.BIN", 0);
        sv_put(0x00u, 0x10u);
        sv_step("control-bad-size");
        w[6] = (uint32_t)sceUtilitySavedataInitStart((SceUtilitySavedataParam *)(void *)s_sv_param);
    }
    w[7] = (uint32_t)scePowerGetCpuClockFrequencyInt();
    w[8] = (uint32_t)scePowerGetBusClockFrequencyInt();
    w[9] = (uint32_t)nkSdkVersion();
    w[10] = (uint32_t)nkSdkDeclare606(0x06060010);
    w[11] = (uint32_t)nkSdkVersion();
    const int ok = w[0] == 0u && w[2] == 1u && w[3] == SV_ABSENT && w[4] == 15u && (int)w[5] < 0 && (int)w[6] < 0 &&
                   w[11] == 0x06060010u;
    sv_go();
    s_sv_ours = ok;
    s_arg_next++;
    hle_record("control", ok ? "PASS" : "FAIL", w[6], w, 12u);
    return ok;
}

/* The place of a key's data in s_sv_file, which holds a PARAM.SFO of `size` bytes; 0 without it. */
static uint32_t sv_sfo(const uint8_t *sfo, uint32_t size, const char *key)
{
    if (size < 20u || sv_get(sfo, 0) != 0x46535000u || sv_get(sfo, 16u) > 32u) {
        return 0;
    }
    for (uint32_t i = 0; i < sv_get(sfo, 16u); i++) {
        const uint8_t *e = sfo + 20u + 16u * i;
        const uint32_t name = sv_get(sfo, 8u) + e[0] + 256u * e[1], data = sv_get(sfo, 12u) + sv_get(e, 12u);
        if (name + 24u <= size && data + 128u <= size && !strcmp((const char *)sfo + name, key)) {
            return data;
        }
    }
    return 0;
}

static int sv_saves(void)
{
    uint32_t w[16], f[12], refused = 0;
    SvRun r;
    hle_arg_fill(w, 16u);
    hle_arg_fill(f, 12u);
    for (int i = 0; i < 4; i++) {
        static const char *const steps[] = {"save-key", "save-bare", "save-m", "save-other"};
        sv_ask(1u, k_sv_folders[i].game, k_sv_folders[i].save, "DATA.BIN", i == SV_KEY);
        sv_give(s_sv_saved, SV_SAVED, SV_SAVED);
        if (!sv_dialog(steps[i], &r)) {
            return 0;
        }
        refused += sv_call(&r) != 0u;
        w[4 * i] = r.result;
        w[4 * i + 1] = sv_there(i);
        for (int file = 0; file < 2; file++) {
            const uint32_t size = w[4 * i + 2 + file] = sv_size(i, file), got = sv_read(i, file);
            if (file == 0) {
                f[3 * i] = sv_same(s_sv_file, s_sv_saved, got < SV_SAVED ? got : SV_SAVED);
            } else {
                const uint32_t at = sv_sfo(s_sv_file, got, "SAVEDATA_PARAMS");
                if (at) {
                    f[3 * i + 1] = sv_get(s_sv_file, at);
                    f[3 * i + 2] = 0;
                    for (uint32_t b = 0; b < 128u; b++) {
                        f[3 * i + 2] += s_sv_file[at + b] != 0u;
                    }
                }
            }
            if (i < 2) {
                memcpy(s_sv_kept[i][file], s_sv_file, got);
                s_sv_kept_size[i][file] = got;
                s_sv_failed |= got == 0u || got != size || got + 16u > SV_FILE_MAX;
            }
        }
    }
    sv_row(refused, w);
    sv_row(refused, f);
    return !s_sv_failed && w[0] == 0u && w[4] == 0u;
}

/* ---- loads ---- */

enum { SV_FULL, SV_ROOMY, SV_SMALL, SV_HALF, SV_ZERO, SV_NONAME, SV_NOFILE, SV_NULL, SV_LOADS };

/* One row: modes 0, 15 and 16. 0 when a dialog stayed. */
static int sv_load_row(int save, int how)
{
    static const uint32_t modes[] = {0u, 15u, 16u};
    static const uint32_t sizes[SV_LOADS] = {SV_SAVED, SV_ROOM, SV_SAVED - 1u, SV_SAVED / 2u, 0u, SV_SAVED, SV_SAVED, 0u};
    static int s_zero_is_safe;
    char step[48];
    uint32_t w[24], refused = 0;
    SvRun r;
    hle_arg_fill(w, 24u);
    if (how == SV_NULL && !s_zero_is_safe) {
        sv_row(3u, w);
        return 1;
    }
    s_zero_is_safe = how == SV_ZERO || (how > SV_ZERO && s_zero_is_safe);
    for (uint32_t i = 0; i < 3u; i++) {
        uint32_t *c = w + 8u * i;
        sv_ask(modes[i], SV_GAME, k_sv_folders[save].save,
               how == SV_NONAME ? "" : how == SV_NOFILE ? "NOFILE.BIN" : "DATA.BIN", save == SV_KEY);
        memset(s_sv_data, 0xA5, sizeof(s_sv_data));
        sv_buffer(how == SV_NULL ? NULL : s_sv_data, sizes[how]);
        sv_put(0x80u, HLE_SENTINEL);
        snprintf(step, sizeof(step), "%s-%u", sv_name(), (unsigned)modes[i]);
        if (!sv_dialog(step, &r)) {
            return 0;
        }
        refused += sv_call(&r) != 0u;
        c[0] = r.result;
        c[1] = r.status;
        c[2] = sv_call(&r);
        c[3] = sv_get(s_sv_param, 0x34u);
        c[4] = sv_get(s_sv_param, 0x7cu);
        c[5] = sv_written(s_sv_data, SV_ROOM);
        c[6] = sv_same(s_sv_data, s_sv_saved, SV_SAVED);
        c[7] = sv_get(s_sv_param, 0x80u);
        if (how == SV_ZERO) {
            s_zero_is_safe &= (int)c[0] < 0 && c[0] != HLE_SENTINEL && c[5] == 0u;
        }
    }
    sv_row(refused, w);
    return 1;
}

static int sv_loads(void)
{
    int ok = 1;
    for (int i = 0; ok && i < 2 * SV_LOADS; i++) {
        ok = sv_load_row(i / SV_LOADS, i % SV_LOADS);
    }
    return ok;
}

/* ---- damaged files ---- */

static int sv_damage(int save)
{
    for (int what = 0; what < 12; what++) {
        const int file = what >= 6, kept = (int)s_sv_kept_size[save][file];
        uint32_t size = (uint32_t)kept, at = 0;
        sv_restore(save, save);
        memset(s_sv_file, 0x5A, sizeof(s_sv_file));
        memcpy(s_sv_file, s_sv_kept[save][file], size);
        switch (what) {
        case 0: size -= 1u; break;
        case 1: case 9: size /= 2u; break;
        case 2: case 10: size = 0; break;
        case 3: size += 16u; break;
        case 4: at = 256u; break;
        case 7:
        case 8:
            at = sv_sfo(s_sv_file, size, what == 7 ? "TITLE" : "SAVEDATA_PARAMS");
            s_sv_failed |= at == 0u;
            at += what == 7 ? 0u : 32u;
            break;
        default: break;
        }
        if (what == 4 || (what >= 6 && what <= 8)) {
            s_sv_file[at] ^= 0xFFu;
        }
        if (what == 5) {
            sv_go();
            s_sv_failed |= sceIoRemove(sv_path(save, "DATA.BIN")) < 0;
        } else if (what < 11) {
            sv_write(save, file, s_sv_file, size);
        }
        if (!sv_load_row(save, SV_ROOMY)) {
            return 0;
        }
    }
    return 1;
}

static int sv_damage_key(void) { return sv_damage(SV_KEY); }
static int sv_damage_bare(void) { return sv_damage(SV_BARE); }

/* ---- LIST ---- */

static const struct {
    const char *game, *save;
    uint32_t room;             /* maxCount */
    const char *names[2];      /* saveNameList, or none */
} k_sv_lists[24] = {
    {SV_GAME, "MAIN", 8u, {NULL, NULL}}, {SV_GAME, "", 8u, {NULL, NULL}},
    {SV_GAME, "<>", 8u, {NULL, NULL}}, {SV_GAME, "*", 8u, {NULL, NULL}},
    {SV_GAME, "?", 8u, {NULL, NULL}}, {SV_GAME, "????", 8u, {NULL, NULL}},
    {SV_GAME, "MA*", 8u, {NULL, NULL}}, {SV_GAME, "MAI?", 8u, {NULL, NULL}},
    {SV_GAME, "M?", 8u, {NULL, NULL}}, {SV_GAME, "M*", 8u, {NULL, NULL}},
    {SV_GAME, "*N", 8u, {NULL, NULL}}, {SV_GAME, "M*N", 8u, {NULL, NULL}},
    {SV_GAME, "main", 8u, {NULL, NULL}}, {SV_GAME, "MAIN*", 8u, {NULL, NULL}},
    {SV_GAME, "MAIN?", 8u, {NULL, NULL}}, {SV_GAME, "**", 8u, {NULL, NULL}},
    {"NKPROBC012", "*", 8u, {NULL, NULL}}, {"NKPROBC0", "*", 8u, {NULL, NULL}},
    {"NKPROBC0?", "MAIN", 8u, {NULL, NULL}}, {"NKPROBC0", "", 8u, {NULL, NULL}},
    {SV_GAME, "<>", 8u, {"MAIN", "MAIL"}}, {SV_GAME, "", 8u, {"MAIN", "MAIL"}},
    {SV_GAME, "*", 1u, {NULL, NULL}}, {SV_GAME, "*", 0u, {NULL, NULL}},
};

static void sv_ask_list(const char *game, const char *save, uint32_t room)
{
    sv_ask(11u, game, save, "", 0);
    memset(s_sv_ids, 0xA5, sizeof(s_sv_ids));
    s_sv_id_info[0] = room;
    s_sv_id_info[1] = HLE_SENTINEL;
    s_sv_id_info[2] = sv_pointer(s_sv_ids);
    sv_put(0x5f4u, sv_pointer(s_sv_id_info));
}

/* The digit of one entry's name. */
static uint32_t sv_which(const uint8_t *name, uint32_t game_length)
{
    char text[21];
    if (sv_get(name, 0) == HLE_SENTINEL) {
        return 0;
    }
    memcpy(text, name, 20u);
    text[20] = '\0';
    for (uint32_t i = 0; i < SV_FOLDERS; i++) {
        const char *folder = k_sv_folders[i].folder;
        if (strlen(folder) >= game_length && !strcmp(text, folder + game_length)) {
            return i + 1u;
        }
        if (!strcmp(text, folder)) {
            return i + 8u;
        }
    }
    return 15u;
}

static int sv_lists(void)
{
    static char names[3][20] __attribute__((aligned(64)));
    uint32_t w[24], refused = 0;
    char step[32];
    SvRun r;
    for (uint32_t i = 0; i < SV_COUNT(k_sv_lists); i++) {
        uint32_t *c = w + 6u * (i % 4u), others = 0;
        sv_ask_list(k_sv_lists[i].game, k_sv_lists[i].save, k_sv_lists[i].room);
        if (k_sv_lists[i].names[0]) {
            memset(names, 0, sizeof(names));
            strcpy(names[0], k_sv_lists[i].names[0]);
            strcpy(names[1], k_sv_lists[i].names[1]);
            sv_put(0x60u, sv_pointer(names));
        }
        snprintf(step, sizeof(step), "list-form-%u", (unsigned)i);
        if (!sv_dialog(step, &r)) {
            return 0;
        }
        refused += sv_call(&r) != 0u;
        c[0] = r.result;
        c[1] = sv_call(&r);
        c[2] = s_sv_id_info[1];
        c[3] = sv_written(s_sv_ids, sizeof(s_sv_ids)) & 0xFFFFu;
        c[4] = 0;
        for (uint32_t e = 0; e < SV_ENTRIES; e++) {
            const uint32_t which = sv_which(s_sv_ids + e * SV_ENTRY + 52u, (uint32_t)strlen(k_sv_lists[i].game));
            c[4] |= which << (4u * e);
            others += which == 15u;
        }
        c[5] = (sv_get(s_sv_ids, 0) & 0xFFFFFFu) | others << 24;
        memset(s_sv_ids, 0, sizeof(s_sv_ids));
        if (i % 4u == 3u) {
            sv_row(refused, w);
            refused = 0;
        }
    }
    return 1;
}

/* ---- GETSIZE ---- */

enum { SV_OTHER_NAME = 1, SV_NORMAL = 2, SV_TWO = 4, SV_NONE = 8, SV_MISSING = 16, SV_NO_INFO = 32 };

static void sv_ask_size(uint64_t bytes, int form)
{
    sv_ask(22u, SV_GAME, form & SV_MISSING ? "NOPE" : "MAIN", "DATA.BIN", 1);
    memset(s_sv_size_entry, 0, sizeof(s_sv_size_entry));
    for (uint32_t i = 0; i < 2u; i++) {
        memcpy(s_sv_size_entry[i], &bytes, sizeof(bytes));
        strcpy((char *)s_sv_size_entry[i] + 8, (form & SV_OTHER_NAME) || i ? "NEW.BIN" : "DATA.BIN");
    }
    hle_arg_fill(s_sv_size_info, 15u);
    s_sv_size_info[0] = !(form & (SV_NORMAL | SV_NONE));
    s_sv_size_info[1] = !!(form & (SV_NORMAL | SV_TWO));
    s_sv_size_info[2] = s_sv_size_info[0] ? sv_pointer(s_sv_size_entry[0]) : 0u;
    s_sv_size_info[3] = s_sv_size_info[1] ? sv_pointer(s_sv_size_entry[form & SV_TWO ? 1 : 0]) : 0u;
    if (!(form & SV_NO_INFO)) {
        sv_put(0x5fcu, sv_pointer(s_sv_size_info));
    }
}

static int sv_sizes(void)
{
    static const int forms[] = {0, SV_NONE, SV_OTHER_NAME, SV_NORMAL, SV_TWO, 0, SV_OTHER_NAME, SV_NORMAL, SV_TWO, SV_NO_INFO};
    uint32_t w[14];
    SvRun r;
    for (uint32_t i = 0; i < SV_COUNT(forms); i++) {
        sv_ask_size(i >= 5u && i < 9u ? s_sv_free + 10u * (uint64_t)s_sv_sector : 8192u, forms[i]);
        if (!sv_dialog(sv_name(), &r)) {
            return 0;
        }
        w[0] = r.result;
        w[1] = r.status;
        w[2] = sv_call(&r);
        memcpy(w + 3, s_sv_size_info + 4, 11u * sizeof(w[0]));
        if (i == 0u) {
            s_sv_sector = s_sv_size_info[4];
            s_sv_free = (uint64_t)s_sv_size_info[5] * s_sv_sector;
        }
        sv_row(r.init, w);
        if (s_sv_sector == HLE_SENTINEL || s_sv_sector < 512u || s_sv_sector > 0x100000u) {
            return 0;
        }
    }
    return 1;
}

static int sv_taken(int write)
{
    return s_sv_size_info[9] == 0u || (write && s_sv_size_info[12] == 0u);
}

static int sv_edges(void)
{
    static const struct {
        int form, write;
    } edges[] = {{SV_MISSING, 0}, {0, 0}, {SV_OTHER_NAME, 0}, {SV_NORMAL, 0}, {0, 1}, {SV_OTHER_NAME, 1}};
    const uint64_t span = 16u * (uint64_t)s_sv_sector;
    for (uint32_t i = 0; i < SV_COUNT(edges); i++) {
        uint64_t low = s_sv_free > span ? s_sv_free - span : 0u, high = s_sv_free + span;
        uint32_t w[12], made = 0;
        SvRun r;
        hle_arg_fill(w, 12u);
        w[0] = s_sv_sector;
        w[1] = 0;
        sv_step(sv_name());
        for (uint32_t end = 0; end < 2u; end++, made++) {
            sv_ask_size(end ? high : low, edges[i].form);
            if (!sv_dialog(NULL, &r)) {
                return 0;
            }
            w[1] |= (uint32_t)(sv_taken(edges[i].write) == !end) << end;
        }
        for (uint32_t half = 0; half < 40u && w[1] == 3u && high - low > 1u; half++) {
            const uint64_t middle = low + (high - low) / 2u;
            sv_ask_size(middle, edges[i].form);
            if (!sv_dialog(NULL, &r)) {
                return 0;
            }
            made++;
            *(sv_taken(edges[i].write) ? &low : &high) = middle;
        }
        for (uint32_t more = 0; more < 2u && w[1] == 3u; more++, made++) {
            sv_ask_size(low + more, edges[i].form);
            if (!sv_dialog(NULL, &r)) {
                return 0;
            }
            w[3u + more] = r.result;
        }
        if (w[1] == 3u) {
            w[2] = (uint32_t)(s_sv_free - low);
            memcpy(w + 5, s_sv_size_info + 9, 6u * sizeof(w[0]));
        }
        w[11] = made;
        sv_row(made, w);
    }
    return 1;
}

/* ---- saves, writes and erases with something wrong ---- */

enum {
    SV_GOOD, SV_NO_DATA, SV_OVER, SV_NO_BUFFER, SV_NO_NAME, SV_NO_SAVE, SV_NO_GAME, SV_SFO_NAME, SV_NO_KEY, SV_AGAIN, SV_FAULTS
};

static int sv_fault_dialog(uint32_t mode, int fault, int there, uint32_t *c, uint32_t *refused)
{
    const int folder = fault == SV_NO_SAVE ? SV_NOSAVE : fault == SV_NO_GAME ? SV_NOGAME : SV_TRY;
    char step[48];
    SvRun r;
    sv_remove(folder);
    if (there) {
        sv_restore(folder, SV_KEY);
    }
    sv_ask(mode, k_sv_folders[folder].game, k_sv_folders[folder].save,
           fault == SV_NO_NAME ? "" : fault == SV_SFO_NAME ? "PARAM.SFO" : "DATA.BIN", fault != SV_NO_KEY);
    sv_give(s_sv_given, fault == SV_NO_DATA ? 0u : fault == SV_OVER ? 1024u : SV_GIVEN,
            fault == SV_OVER ? 512u : fault == SV_NO_BUFFER ? 0u : 1024u);
    if (fault == SV_AGAIN) {
        sv_put(0x38u, 0u);
    }
    c[4] = sv_there(folder);
    snprintf(step, sizeof(step), "%s-%u", sv_name(), (unsigned)mode);
    if (!sv_dialog(step, &r)) {
        return 0;
    }
    *refused += sv_call(&r) != 0u;
    c[0] = r.result;
    c[1] = r.status;
    c[2] = sv_call(&r);
    c[3] = sv_get(s_sv_param, 0x7cu);
    c[4] |= sv_there(folder) << 8;
    for (int file = 0; file < 2; file++) {
        c[5 + file] = sv_size(folder, file);
        const uint32_t got = sv_read(folder, file);
        if (there && c[5 + file] != HLE_SENTINEL &&
            (got != s_sv_kept_size[SV_KEY][file] || memcmp(s_sv_file, s_sv_kept[SV_KEY][file], got))) {
            c[5 + file] |= 0x80000000u;
        }
        if (file == 0) {
            c[7] = sv_same(s_sv_file, s_sv_given, got < SV_SAVED ? got : SV_SAVED);
        }
    }
    sv_remove(folder);
    return 1;
}

static int sv_faults(int change)
{
    static const uint32_t modes[2][3] = {{1u, 13u, 14u}, {17u, 18u, 20u}};
    for (int fault = 0; fault < SV_FAULTS; fault++) {
        uint32_t w[24], refused = 0;
        hle_arg_fill(w, 24u);
        for (uint32_t i = 0; i < 3u; i++) {
            if (!sv_fault_dialog(modes[change][i], fault, change ^ (fault == SV_AGAIN), w + 8u * i, &refused)) {
                return 0;
            }
        }
        sv_row(refused, w);
    }
    return 1;
}

static int sv_makes(void) { return sv_faults(0); }
static int sv_changes(void) { return sv_faults(1); }

static int sv_erases(void)
{
    static const int faults[] = {SV_GOOD, SV_NO_NAME, SV_NO_SAVE};
    uint32_t w[24], refused = 0;
    hle_arg_fill(w, 24u);
    for (uint32_t i = 0; i < 3u; i++) {
        if (!sv_fault_dialog(19u, faults[i], 1, w + 8u * i, &refused)) {
            return 0;
        }
    }
    sv_row(refused, w);
    return 1;
}

/* ---- times and wrong moments ---- */

static void sv_ask_load(uint32_t mode)
{
    sv_ask(mode, SV_GAME, "MAIN", "DATA.BIN", 1);
    sv_buffer(s_sv_data, SV_ROOM);
}

static int sv_times(void)
{
    static const uint32_t modes[] = {22u, 11u, 8u, 0u, 15u, 1u, 13u, 17u};
    for (uint32_t i = 0; i < SV_COUNT(modes); i++) {
        uint32_t w[24], kept[8][5], good = 0;
        SvRun r;
        if (modes[i] == 1u || modes[i] == 13u) {
            sv_remove(SV_TRY);
        }
        for (uint32_t round = 0; round < 5u; round++) {
            if (modes[i] == 22u) {
                sv_ask_size(8192u, 0);
            } else if (modes[i] == 11u) {
                sv_ask_list(SV_GAME, "MA*", SV_ENTRIES);
            } else if (modes[i] == 8u) {
                sv_ask(8u, SV_GAME, "MAIN", "DATA.BIN", 1);
                sv_put(0x5d8u, sv_pointer(s_sv_used));
            } else if (modes[i] == 0u || modes[i] == 15u) {
                sv_ask_load(modes[i]);
            } else {    /* the first round makes the save, the others write over it */
                sv_ask(modes[i], SV_GAME, "TRY", "DATA.BIN", 1);
                sv_give(s_sv_given, SV_GIVEN, 1024u);
            }
            if (!sv_dialog(sv_name(), &r)) {
                return 0;
            }
            good += r.result == 0u;
            for (uint32_t k = 0; k < 4u; k++) {
                kept[k][round] = r.vblanks[k];
                kept[k + 4u][round] = r.us[k];
            }
        }
        for (uint32_t k = 0; k < 8u; k++) {
            for (uint32_t a = 1; a < 5u; a++) {
                for (uint32_t b = a; b > 0u && kept[k][b] < kept[k][b - 1u]; b--) {
                    const uint32_t swap = kept[k][b];
                    kept[k][b] = kept[k][b - 1u];
                    kept[k][b - 1u] = swap;
                }
            }
            w[3u * k] = kept[k][0];
            w[3u * k + 1u] = kept[k][2];
            w[3u * k + 2u] = kept[k][4];
        }
        sv_row(good, w);
    }
    sv_remove(SV_TRY);
    return 1;
}

static int sv_moments(void)
{
    uint32_t w[6];
    SvRun r;
    for (uint32_t i = 0; i < 3u; i++) {
        sv_ask_load(0u);
        if (!sv_dialog_as(sv_name(), &r, SV_MOMENTS)) {
            return 0;
        }
        sv_row(r.init, s_sv_seen);
    }
    sv_ask_load(0u);
    if (!sv_dialog_as(sv_name(), &r, SV_NO_UPDATE)) {
        return 0;
    }
    w[0] = s_sv_seen[0];
    w[1] = r.status;
    w[2] = r.result;
    w[3] = sv_call(&r);
    w[4] = r.vblanks[0];
    w[5] = s_sv_seen[19];
    sv_row(r.init, w);
    for (uint32_t i = 0; i < 3u; i++) {
        sv_ask_load(0u);
        if (!sv_dialog_as(sv_name(), &r, SV_NO_POLL)) {
            return 0;
        }
        memcpy(w, s_sv_seen, 4u * sizeof(w[0]));
        w[4] = r.result;
        w[5] = sv_call(&r);
        sv_row(r.init, w);
    }
    return 1;
}

/* ---- the end ---- */

static int sv_clean(void)
{
    uint32_t w[10];
    SceIoStat st;
    int ok = 1;
    sv_step("clean-before");
    sv_list_root(w);
    sv_step("clean-remove");
    for (int i = 0; i < SV_FOLDERS; i++) {
        sv_remove(i);
        memset(&st, 0, sizeof(st));
        sv_go();
        w[3 + i] = (uint32_t)sceIoGetstat(sv_path(i, NULL), &st);
        ok &= w[3 + i] == SV_ABSENT;
    }
    sv_row((uint32_t)!ok, w);
    sv_step("clean-after");
    sv_list_root(w);
    sv_row((uint32_t)!ok, w);
    return ok && w[0] == 0u && w[1] == s_sv_foreign && w[2] == 1u && !s_sv_failed;
}

static int sv_modes(void)
{
    uint32_t w[14], refused = 0;
    SvRun r;
    for (uint32_t i = 0; i < 2u; i++) {
        uint32_t *c = w + 7u * i;
        sv_ask(i ? 0xFFFFFFFFu : 23u, SV_GAME, "TRY", "DATA.BIN", 1);
        memset(s_sv_data, 0xA5, sizeof(s_sv_data));
        sv_buffer(s_sv_data, SV_ROOM);
        if (!sv_dialog(i ? "mode-minus-1" : "mode-23", &r)) {
            return 0;
        }
        refused += sv_call(&r) != 0u;
        c[0] = r.result;
        c[1] = r.status;
        c[2] = sv_call(&r);
        c[3] = sv_get(s_sv_param, 0x34u);
        c[4] = sv_get(s_sv_param, 0x7cu);
        c[5] = sv_written(s_sv_data, SV_ROOM) & 0xFFFFu;
        c[6] = sv_there(SV_TRY);
    }
    sv_row(refused, w);
    return (w[6] | w[13]) == 0u;
}

static struct {
    int (*part)(void);
    volatile int answer;
} s_sv_part;

static int sv_worker(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    s_sv_part.answer = s_sv_part.part();
    return 0;
}

/* A part's answer, or 0 when its thread could not be made. The wait leaves the rest of its time in s_left. */
static int sv_within_time(int (*part)(void))
{
    static SceUInt s_left = SV_LIMIT_US;
    const SceUID worker = sceKernelCreateThread("nk-savedata-codes", sv_worker, 0x28, 0x8000, THREAD_ATTR_USER, NULL);
    if (worker < 0) {
        return 0;
    }
    s_sv_part.part = part;
    s_sv_part.answer = 0;
    if (sceKernelStartThread(worker, 0, NULL) < 0) {
        (void)sceKernelDeleteThread(worker);
        return 0;
    }
    if (sceKernelWaitThreadEnd(worker, &s_left) < 0) {
        hle_need_restart(HLE_STEP_LINE("worker-timeout") HLE_STEP_LINE("restart-needed"));
        return 0;
    }
    return sceKernelDeleteThread(worker) < 0 ? 0 : s_sv_part.answer;
}

/* Whether a new part may still begin: counted from the first call, which hle_run makes before the first part. */
static int sv_early(void)
{
    static uint64_t s_began;
    const uint64_t now = (uint64_t)sceKernelGetSystemTimeWide();
    s_began = s_began ? s_began : now;
    return now - s_began < SV_SOFT_US;
}

/* The folders are removed whatever happened before, unless a worker is late. The unknown modes come after that. */
static int hle_run(void)
{
    static int (*const parts[])(void) = {
        sv_saves, sv_loads, sv_lists, sv_sizes, sv_edges, sv_makes, sv_changes, sv_erases, sv_damage_key, sv_damage_bare,
        sv_times, sv_moments,
    };
    int ok = sv_early() && sv_within_time(sv_control);
    if (ok) {
        for (uint32_t i = 0; ok && i < SV_COUNT(parts); i++) {
            ok = sv_early() && sv_within_time(parts[i]);
        }
        if (s_hle_restart_needed) {
            return 0;    /* no row after it: the run has failed */
        }
        hle_arg_skip_to(k_sv_rows, SV_CLEAN_ROW);
        ok = sv_within_time(sv_clean) && ok;
        ok = ok && sv_within_time(sv_modes);
    }
    if (!s_hle_restart_needed && s_sv_stuck) {
        hle_need_restart(HLE_STEP_LINE("dialog-stays") HLE_STEP_LINE("restart-needed"));
    }
    if (s_hle_restart_needed) {
        return 0;
    }
    hle_arg_skip_to(k_sv_rows, SV_ROWS);
    return ok;
}

#endif /* HLE_CASE_SAVEDATA_CODES */

#ifdef HLE_PENDING
/* #6301. PSPSDK declares the print and cache calls void. Read $v0 as
   misc-printf does (PSP-HLE-USER-MISC-001). BAD is outside PSP RAM. */
#define BAD ((void *)0x0C000000u)
extern int kernel_print(const char *, ...) __asm__("sceKernelPrintf");
/* What the worker leaves for main, which alone prints answers, unloads and decides that a restart is needed. */
static int s_rows;
static struct { const char *name, *status; uint32_t rc, w[8]; } s_row[8];
__attribute__((unused)) static void keep(const char *name, int ok, uint32_t rc, const uint32_t *w)
{
    s_row[s_rows].name = name;
    s_row[s_rows].status = ok ? "PASS" : "FAIL";
    s_row[s_rows].rc = rc;
    memcpy(s_row[s_rows++].w, w, sizeof(s_row[0].w));
}

#if PENDING_MOVIE
#define PENDING_CODEC PSP_AV_MODULE_MPEGBASE
#elif PSP_ORACLE_CASE == 316
#define PENDING_CODEC PSP_AV_MODULE_SASCORE
#elif PSP_ORACLE_CASE == 318
#define PENDING_CODEC PSP_AV_MODULE_ATRAC3PLUS
#endif
#ifdef PENDING_CODEC
static int s_codecs;    /* loaded: PSP_AV_MODULE_AVCODEC, then PENDING_CODEC */
#endif
#if PENDING_MOVIE
static int s_library_busy;    /* sceMpegFinish refused */
#elif PSP_ORACLE_CASE == 322
static int s_file = -1, s_helper = -1;
#endif

#if PSP_ORACLE_CASE == 314 || PSP_ORACLE_CASE == 315
#include <systemctrl.h>
#include <kubridge.h>
#elif PSP_ORACLE_CASE == 325 || PSP_ORACLE_CASE == 326
/* Never pass a bad pointer through the kernel bridge. Require a user stub. */
__asm__(MV_LIBRARY("print", "StdioForUser")
        MV_STUB("print", 0xCAB439DF, user_print)
        MV_STUB("print", 0x172D316E, sceKernelStdin)
        MV_STUB("print", 0xA6BAB2E9, sceKernelStdout)
        MV_STUB("print", 0xF78BA90A, sceKernelStderr) ".text\n");
int user_print(const char *, ...);
#elif PSP_ORACLE_CASE == 316
#include <pspsascore.h>
/* src/rt/hle_audio.c h_SasInit and h_SasSetGrain. Accept 96 only
   where it works. A rounded or unchanged length changes the grain stored.
   PSP-SAS-002 supplies the silent stereo setup. No mix on a rejected core. */
static int grains(void)
{
    static struct { SceSasCore core __attribute__((aligned(64))); } cores[6];
    static short mix[2048 * 2] __attribute__((aligned(64)));
    static const char *names[] = {"init64", "init96", "init128", "set64", "set96", "set128"};
    int ok = 1;
    for (int i = 0; i < 6; i++) {
        SceSasCore *core = &cores[i].core;
        int n = 64 + i % 3 * 32;
        uint32_t w[8] = {n};
        memset(mix, 0xA5, sizeof(mix));
        hle_step(names[i]);
        w[1] = __sceSasInit(core, i < 3 ? n : 256, 32, PSP_SAS_OUTPUTMODE_STEREO, PSP_SAS_SAMPLE_RATE);
        w[2] = w[3] = w[4] = HLE_SENTINEL;
        if (!w[1]) {
            if (i >= 3) w[2] = __sceSasSetGrain(core, n);
            w[3] = __sceSasGetGrain(core);
            w[4] = __sceSasCore(core, mix);
            for (unsigned j = 0; j < 2048; j++)
                if (mix[2*j] != (short)0xA5A5 || mix[2*j+1] != (short)0xA5A5) w[5] = j + 1;
        }
        w[6] = 2166136261u;
        for (unsigned j = 0; j < sizeof(mix); j++) w[6] = (w[6] ^ ((uint8_t *)mix)[j]) * 16777619u;
        if (i % 3 != 1 && (w[1] || (i >= 3 && w[2]) || w[3] != w[0] || w[4] || w[5] != w[0])) ok = 0;
        keep(names[i], 1, i < 3 ? w[1] : w[2], w);
    }
    return ok;
}
#elif PSP_ORACLE_CASE == 318
#include <pspatrac3.h>
extern int end_entry(void) __asm__("sceAtracEndEntry");
#elif PSP_ORACLE_CASE == 319
#include <systemctrl.h>
/* Use the SDK's UtilsForUser stubs, including the D-cache call in
   mv_linked. Never put that check behind an optional import itself. */
extern int invalidate_all(void) __asm__("sceKernelIcacheInvalidateAll");
#elif PSP_ORACLE_CASE == 320 || (PSP_ORACLE_CASE >= 331 && PSP_ORACLE_CASE <= 333)
extern int invalidate(const void *, unsigned) __asm__("sceKernelIcacheInvalidateRange");
#elif PSP_ORACLE_CASE == 321 || PSP_ORACLE_CASE >= 334
#include <psploadexec.h>
#endif

#if PENDING_MOVIE
/* #6301. Only the worker calls the movie library. PSP-MPEG-REST-001 supplies the mode, copy order and full range. */
static uint32_t rgb[YC_PIXELS] __attribute__((aligned(64)));

static int fill_ring(void)
{
    uint32_t room = yc_available(NULL);
    uint32_t left = (s_mv_movie_bytes - s_yc_cursor) / MV_PACK;
    uint32_t put = room < left ? room : left;
    return room <= YC_PACKETS && (!put || nkMpegRingbufferPut(s_yc_ring, put, room) == put);
}

/* The next picture's data. It comes out of the ring, so it can't be longer than the ring's packs. */
static int picture_fits(void) { return s_yc_au[5] && s_yc_au[5] <= YC_PACKETS * MV_PACK; }
__attribute__((unused)) static int next_picture(void)
{
    s_yc_au[5] = 0;
    return fill_ring() && !yc_get_au(NULL) && picture_fits();
}

#if PSP_ORACLE_CASE == 310
uint32_t nkMpegQueryAtracEsSize(void **, int *, int *);
uint32_t nkMpegGetAtracAu(void **, void *, uint32_t *, int *);
uint32_t nkMpegAtracDecode(void **, uint32_t *, void *, int);
uint32_t nkMpegAvcCopyYCbCr(void **, void *, void *);
static uint8_t es[4096] __attribute__((aligned(64)));
static uint8_t pcm[8192] __attribute__((aligned(64)));
static uint8_t copy[YC_BUFFER_CAP] __attribute__((aligned(64)));
static uint32_t au[16] __attribute__((aligned(64)));
static void *audio;

/* Prepend one private-stream pack to mv_build_movie. The stereo units and
   PES prefix come from tests/native/psmf_media_selftest.c, build_psmf_av.
   Leave two more units after the hundredth for a decoder that reads ahead. */
static void add_audio(void)
{
    uint8_t *p = s_mv_movie + MV_PACK;
    memmove(p + MV_PACK, p, s_mv_movie_bytes - MV_PACK);
    memset(p, 0, MV_PACK);
    mv_pack_header(p, 0);
    mv_be32(p + 14, 0x1BD);
    const unsigned end = 32 + 102 * 16;
    p[18] = (end - 20) >> 8;
    p[19] = (uint8_t)(end - 20);
    p[20] = p[21] = 0x80;
    p[22] = 5;
    mv_stamp(p + 23, 0x20, MV_FIRST_PTS);
    for (unsigned i = 32; i < end; i += 16) {
        mv_be32(p + i, 0x0FD02800);
        p[i + 8] = 0x60;
    }
    mv_be32(p + end, 0x1BE);
    p[end + 4] = (MV_PACK - end - 6) >> 8;
    p[end + 5] = (uint8_t)(MV_PACK - end - 6);
    memset(p + end + 6, 0xFF, MV_PACK - end - 6);
    s_mv_movie_bytes += MV_PACK;
    mv_be32(s_mv_movie + 12, s_mv_movie_bytes - MV_PACK);
    s_mv_movie[0x81] = 2;
    s_mv_movie[0x92] = 0xBD;
    s_mv_movie[0xA0] = s_mv_movie[0xA1] = 2;
}

enum { EMPTY, AVC, ATRAC, RGB, YUV, AUDIO, CSC, COPY };
typedef struct {
    uint32_t us[100], count, ran, rc, hash, blank;
    uint8_t *to; /* the output, and its size */
    uint32_t size;
} Samples;
static Samples samples[8];
static volatile int ran;
static SceUID peer = -1;

static int witness(SceSize size, void *arg)
{
    (void)size;
    (void)arg;
    ran = 1;
    return 0;
}

/* src/rt/hle_mpeg.c, h_MpegGetAvcAu, h_MpegGetAtracAu (dry and ready),
   h_MpegAvcDecode, h_MpegAvcDecodeYCbCr, h_MpegAtracDecode, h_MpegAvcCsc
   and h_MpegAvcCopyYCbCr. The peer counts only where it runs between the
   two time stamps: the call gave up the CPU at least once. It doesn't say
   for how long. A refusal is evidence for that return alone.
   Outside the time stamps the output is filled with a marker and then read,
   for each call. A decoder gives a picture one call late (PSP-MPEG-YCBCR-001).
   A call that says it gave no picture is counted, and its output isn't read. */
static int written(const Samples *s)
{
    /* Each visible pixel of a picture. A PSP leaves its alpha byte 0 (PSP-MPEG-YCBCR-001). */
    if (s->to == (uint8_t *)rgb) {
        for (uint32_t i = 0; i < YC_PIXELS; i++)
            if (i % YC_STRIDE < YC_W && rgb[i] == 0x5A5A5A5Au) return 0;
        return 1;
    }
    for (uint32_t i = 0; i < s->size; i++) if (s->to[i] != 0x5A) return 1;
    return 0;
}

static int sample(int op)
{
    Samples *s = &samples[op];
    uint32_t *unit = op == AVC ? s_yc_au : au, last = s->rc;
    static const int range[] __attribute__((aligned(16))) = {0, 0, YC_W, YC_H};
    if (op == EMPTY || op == ATRAC || op == AVC) unit[5] = 0; /* the size, for the getter to fill in */
    if (s->size) memset(s->to, 0x5A, s->size);
    s_yc_pictures = -1;
    sceKernelDcacheWritebackInvalidateAll();
    ran = 0;
    if (sceKernelStartThread(peer, 0, NULL) < 0) return 0;
    uint32_t start = sceKernelGetSystemTimeLow();
    int before = ran;
    switch (op) {
    case EMPTY:
    case ATRAC: s->rc = nkMpegGetAtracAu(&s_yc_mpeg, audio, au, &s_yc_value); break;
    case AVC: s->rc = yc_get_au(NULL); break;
    case RGB: s->rc = yc_decode_direct(NULL); break;
    case YUV: s->rc = yc_decode_ycbcr(NULL); break;
    case AUDIO: s->rc = nkMpegAtracDecode(&s_yc_mpeg, au, pcm, !s->count); break;
    case CSC: s->rc = nkMpegAvcCsc(&s_yc_mpeg, s_yc_buffer, range, YC_STRIDE, rgb); break;
    case COPY: s->rc = nkMpegAvcCopyYCbCr(&s_yc_mpeg, copy, s_yc_buffer); break;
    }
    s->ran += ran - before;
    uint32_t elapsed = sceKernelGetSystemTimeLow() - start;
    SceUInt limit = 100000;
    if (sceKernelWaitThreadEnd(peer, &limit) < 0 || !ran) return 0;
    sceKernelDcacheWritebackInvalidateAll();
    if (op == EMPTY ? !s->rc || (s->count && s->rc != last) : s->rc != 0) return 0;
    if (op == ATRAC && (!unit[5] || unit[5] > sizeof(es))) return 0;
    if (op == AVC && !picture_fits()) return 0;
    if (op == COPY && memcmp(copy + 128, s_yc_buffer + 128, s->size)) return 0;
    if (op == AVC || op == ATRAC || op == EMPTY)
        s->hash = yc_hash(unit, 16) ^ unit[5]; /* timestamps and length, omit the pointer */
    else if ((op == RGB || op == YUV) && !s_yc_pictures) s->blank++;
    else {
        if (!written(s) || ((op == RGB || op == YUV) && s_yc_pictures < 0)) return 0;
        s->hash = yc_hash(s->to, s->size);
    }
    uint32_t i = s->count++;
    for (; i && s->us[i - 1] > elapsed; i--) s->us[i] = s->us[i - 1];
    s->us[i] = elapsed;
    return 1;
}

static void to(int op, void *bytes, uint32_t size) { samples[op].to = bytes; samples[op].size = size; }

static int timing(void)
{
    int in, out;
    if (mv_linked(nkMpegQueryAtracEsSize, 0xF8DCB679) != 1 || mv_linked(nkMpegGetAtracAu, 0xE1CE83A7) != 1 ||
        mv_linked(nkMpegAtracDecode, 0x800C44DF) != 1 || mv_linked(nkMpegAvcCopyYCbCr, 0x0558B075) != 1)
        return 0;
    if (nkMpegQueryAtracEsSize(&s_yc_mpeg, &in, &out) || in <= 0 || in > (int)sizeof(es) ||
        out <= 0 || out > (int)sizeof(pcm)) return 0;
    audio = nkMpegRegistStream(&s_yc_mpeg, 1, 0);
    if (!audio || nkMpegInitAu(&s_yc_mpeg, es, au)) return 0;
    peer = sceKernelCreateThread("nk-witness", witness, 0x50, 0x1000, 0, NULL);
    if (peer < 0) return 0;
    hle_step("empty");
    for (int i = 0; i < 100; i++) if (!sample(EMPTY)) return 0;
    hle_step("atrac-au");
    to(AUDIO, pcm, out);
    if (!fill_ring()) return 0;
    for (int i = 0; i < 100; i++) {
        if (!sample(ATRAC) || !sample(AUDIO)) return 0;
    }
    if (nkMpegUnRegistStream(&s_yc_mpeg, audio)) return 0;
    audio = NULL;
    int bytes;
    if (nkMpegAvcQueryYCbCrSize(&s_yc_mpeg, 1, YC_W, YC_H, &bytes) ||
        bytes <= 128 || bytes > YC_BUFFER_CAP ||
        nkMpegAvcInitYCbCr(&s_yc_mpeg, 1, YC_W, YC_H, s_yc_buffer) ||
        nkMpegAvcInitYCbCr(&s_yc_mpeg, 1, YC_W, YC_H, copy)) return 0;
    to(RGB, rgb, sizeof(rgb));
    to(YUV, s_yc_buffer + 128, bytes - 128); /* after the header that Init wrote */
    to(CSC, rgb, sizeof(rgb));
    to(COPY, copy + 128, bytes - 128);
    hle_step("rgb");
    for (int i = 0; i < 100; i++) {
        s_yc_pointer = rgb;
        if (!fill_ring() || !sample(AVC) || !sample(RGB)) return 0;
    }
    if (samples[RGB].blank == samples[RGB].count || yc_stop_direct(NULL)) return 0;
    hle_step("yuv");
    for (int i = 0; i < 100; i++) {
        s_yc_pointer = s_yc_buffer;
        if (!next_picture() || !sample(YUV)) return 0;
    }
    if (!s_yc_pictures) return 0; /* the next two read the last picture */
    hle_step("csc");
    for (int i = 0; i < 100; i++) if (!sample(CSC) || !sample(COPY)) return 0;
    return !yc_stop_ycbcr(NULL);
}
#endif

#if PSP_ORACLE_CASE == 323
uint32_t nkMpegAvcDecodeFlush(void **);
/* src/rt/mpeg.c mpeg_avc_decode. Zero pictures and intact pixels mean
   prime again. A picture means keep output live across that boundary.
   Compare both calls with PSP-MPEG-YCBCR-001, yc-direct-1. */
static int pair(const char *name, int boundary)
{
    uint32_t w[8] = {boundary};
    hle_step(name);
    for (int i = 0; i < 2; i++) {
        if (!next_picture()) return 0;
        s_yc_pointer = rgb;
        memset(rgb, 0x5A, sizeof(rgb));
        s_yc_pictures = -1;
        sceKernelDcacheWritebackInvalidateAll();
        w[1 + i * 3] = yc_decode_direct(NULL);
        sceKernelDcacheWritebackInvalidateAll();
        w[2 + i * 3] = s_yc_pictures;
        w[3 + i * 3] = yc_hash(rgb, sizeof(rgb));
        if (w[1 + i * 3]) break;
    }
    keep(name, 1, w[1], w);
    return !w[1] && !w[4];
}
#endif

/* PSP-HLE-MPEG-LIFECYCLE-001: Finish answers 0x80618009 with a handle left, and the library stays initialised,
   and the same when it was already finished. So only a 0 shows that it is done with this program's memory. */
static int finished(void)
{
    s_library_busy = nkMpegFinish() != 0;
    return !s_library_busy;
}

static int movie_cells(uint32_t *w)
{
    mv_build_movie();
#if PSP_ORACLE_CASE == 310
    add_audio();
#endif
    if (mv_linked(nkMpegInit, 0x682A619B) != 1 || nkMpegInit()) return 0;
    int ok = 0;
    int size = -1;
    if (nkMpegQueryStreamSize(s_mv_movie, &size) || size != (int)(s_mv_movie_bytes - MV_PACK)) goto finish;
#if PSP_ORACLE_CASE == 317 || PSP_ORACLE_CASE == 329 || PSP_ORACLE_CASE == 330
    /* src/rt/hle_mpeg.c h_MpegQueryStreamSize. Model the returned error
       and any store separately. Keep the named stop on a fault. */
    w[0] = size;
    size = -1;
    hle_step("answer");
    w[1] = nkMpegQueryStreamSize(PSP_ORACLE_CASE == 329 ? BAD : s_mv_movie,
                                 PSP_ORACLE_CASE == 330 ? BAD : &size);
    w[2] = size;
    ok = PSP_ORACLE_CASE != 317 || (!w[1] && w[2] == w[0]);
#else
    s_yc_ring_size = nkMpegRingbufferQueryMemSize(YC_PACKETS);
    s_yc_mpeg_size = nkMpegQueryMemSize(0);
    if (!s_yc_ring_size || s_yc_ring_size > YC_RING_CAP || !s_yc_mpeg_size || s_yc_mpeg_size > YC_MPEG_CAP)
        goto finish;
    for (int pass = 0; pass <= (PSP_ORACLE_CASE == 323); pass++) {
        s_yc_cursor = MV_PACK;
        memset(s_yc_ring, 0, sizeof(s_yc_ring));
        s_yc_mpeg = s_yc_stream = s_yc_es = NULL;
        if (yc_construct(NULL)) { ok = 0; break; }
        int created = !yc_create(NULL);
        ok = created && !yc_offset(NULL) && s_yc_value == MV_PACK && !yc_regist(NULL);
#if PSP_ORACLE_CASE == 324
        /* src/rt/mpeg.c mpeg_unregist_stream. A stale stream may
           return zero again, report an error or fault. Never invent a pointer. */
        if (ok && !yc_unregist(NULL)) {
            hle_step("answer");
            w[1] = yc_unregist(NULL);
            s_yc_stream = NULL;
        } else ok = 0;
#else
        ok = ok && !yc_es_buffer(NULL) && !yc_init_au(NULL) && !yc_decode_mode(&s_yc_format);
#if PSP_ORACLE_CASE == 310
        ok = ok && timing();
        if (audio && nkMpegUnRegistStream(&s_yc_mpeg, audio)) ok = 0;
        static const char *names[] = {"empty", "avc-au", "atrac-au", "rgb", "yuv", "audio", "csc", "copy"};
        for (int i = 0; i < 8; i++) {
            Samples *s = &samples[i];
            uint32_t row[] = {s->count, s->us[0], s->us[49] + s->us[50], s->us[99], s->ran,
                              yc_hash(s->us, sizeof(s->us)), s->hash, s->blank};
            /* No data is 0x80618001 for the other getters (PSP-MPEG-REST-001). Another refusal is kept and fails. */
            int pass = s->count == 100 && (i != EMPTY || s->rc == 0x80618001u);
            keep(names[i], pass, s->rc, row);
            ok = ok && pass;
        }
#else
        ok = ok && mv_linked(nkMpegAvcDecodeFlush, 0x4571CC64) == 1 && pair(pass ? "reopen" : "first", 0);
        if (pass) {
            ok = ok && !yc_stop_direct(NULL) && pair("stop", s_yc_value) &&
                 !nkMpegAvcDecodeFlush(&s_yc_mpeg) && pair("flush", 0);
        }
        if (ok && yc_stop_direct(NULL)) ok = 0;
#endif
        if (s_yc_es) yc_free(NULL);
#endif
        if (s_yc_stream && yc_unregist(NULL)) ok = 0;
        if (created) yc_delete(NULL);
        yc_destruct(NULL);
        if (!ok) break;
#if PSP_ORACLE_CASE == 323
        /* The next handle gets the same memory, so the library has to be done with the first one. */
        if (!pass && (!finished() || nkMpegInit())) return 0;
#endif
    }
#endif
finish:
    return finished() && ok;
}
#endif

static int observe(uint32_t *w)
{
#if PENDING_MOVIE
    return movie_cells(w);
#elif PSP_ORACLE_CASE == 316
    return grains();
#elif PSP_ORACLE_CASE == 314
    /* src/rt/hle_kernel_utils.c h_KernelStdioPrintf. Keep lengths for
       3,4,0 or return the observed constant. Never treat a lookup miss as zero.
       PSPSDK StdioForKernel.S and the hle-issues-batch bridge. */
    static const char *formats[] = {"nk\n", "%d %s\n", ""};
    uint32_t addr = sctrlHENFindFunction("sceIOFileManager", "StdioForKernel", 0xCAB439DF);
    if (!addr) addr = sctrlHENFindFunction("sceSystemMemoryManager", "StdioForKernel", 0xCAB439DF);
    if (addr < 0x88000000 || addr >= 0x8C000000) return 0;
    for (int i = 0; i < 3; i++) {
        KernelCallArg arg = {0};
        arg.arg1 = (uint32_t)(uintptr_t)formats[i];
        arg.arg2 = 7;
        arg.arg3 = (uint32_t)(uintptr_t)"x";
        arg.ret1 = HLE_SENTINEL;
        w[4+i] = kuKernelCall((void *)(uintptr_t)addr, &arg);
        w[1+i] = arg.ret1;
        if (w[4+i] || arg.ret1 == HLE_SENTINEL) return 0;
    }
#elif PSP_ORACLE_CASE == 315
    /* src/rt/hle_kernel_thread.c h_CreateNotifyCallback and h_DeleteNotifyCallback.
       A bit identifies a library to investigate. Even a hit leaves the stop until
       the signature is known. Check CreateCallback first (PSPSDK ThreadManForUser). */
    const char *modules[] = {"sceThreadManager", "sceThreadManager", "sceSystemMemoryManager", "sceLoadExec"};
    const char *libs[] = {"ThreadManForUser", "ThreadManForKernel", "SysMemUserForUser", "LoadExecForUser"};
    const uint32_t ids[] = {0xE81CAF8F, 0x9F9B46B9, 0x0ED48FE2};
    for (int j = 0; j < 3; j++)
        for (int i = 0; i < 4; i++)
            if (sctrlHENFindFunction(modules[i], libs[i], ids[j])) w[j] |= 1u << i;
    return w[0] & 1;
#elif PSP_ORACLE_CASE == 318
    /* src/rt/hle_audio_codec.c h_AtracEndEntry. If release loses the ID,
       clear the slot. Otherwise keep it and distinguish busy from idle. */
    int id = sceAtracGetAtracID(PSP_ATRAC_AT3PLUS);
    w[0] = id;
    if (id < 0) return 0;
    w[1] = end_entry();
    w[2] = sceAtracReleaseAtracID(id);
    w[3] = end_entry();
    int next = sceAtracGetAtracID(PSP_ATRAC_AT3PLUS);
    w[4] = next;
    if (next < 0) return 0;
    w[5] = sceAtracReleaseAtracID(next);
    return !w[5];
#elif PSP_ORACLE_CASE == 319
    /* PSPSDK UtilsForUser.S lists InvalidateAll but no ClearAll.
       A lookup bit is not a return value or proof of a signature. */
    w[1] = w[2] = HLE_SENTINEL;
    hle_step("invalidate-all-link");
    w[0] = mv_linked(invalidate_all, 0x920F104A);
    if (w[0] != 1) return 0;
    hle_step("invalidate-all");
    w[1] = invalidate_all();
    hle_step("clear-all-lookup");
    w[3] = !!sctrlHENFindFunction("sceSystemMemoryManager", "UtilsForUser", 0xD8779AC6);
#elif PSP_ORACLE_CASE == 320 || (PSP_ORACLE_CASE >= 331 && PSP_ORACLE_CASE <= 333)
    /* src/rt/hle_cache_dma.c h_CacheInvalidateRangeOther. Record each accepted
       shape or its error separately. A fault needs a named stop. */
    static char line[128] __attribute__((aligned(64)));
    const void *p = PSP_ORACLE_CASE == 331 ? NULL : PSP_ORACLE_CASE == 333 ?
                    (void *)0x0BFFFFC0 : line + (PSP_ORACLE_CASE == 332);
    w[1] = HLE_SENTINEL;
    hle_step("invalidate-range-link");
    w[0] = mv_linked(invalidate, 0xC2DF770E);
    if (w[0] != 1) return 0;
    hle_step("invalidate-range");
    w[1] = invalidate(p, PSP_ORACLE_CASE == 333 ? 128 : 64);
#elif PSP_ORACLE_CASE == 321 || PSP_ORACLE_CASE >= 334
    /* src/rt/hle_kernel_module.c h_LoadExec. Match only the observed
       refusals. Equal errors leave the order of checks open. */
    const char *missing = "ms0:/nk-6301-absent.prx";
    SceIoStat st;
    struct SceKernelLoadExecParam param = {0};
    param.size = PSP_ORACLE_CASE == 335 ? 1 : sizeof(param);
    hle_step("answer");
    if ((uint32_t)sceIoGetstat(missing, &st) != 0x80010002u) return 0;
    w[1] = sceKernelLoadExec(PSP_ORACLE_CASE == 334 ? NULL : missing, &param);
    return (int)w[1] < 0;
#elif PSP_ORACLE_CASE == 322
    /* src/rt/hle_kernel_module.c h_LoadModuleByID. A UID supports the path model.
       Match any rejection and whether the descriptor remains open. */
    s_file = sceIoOpen("host0:/hle_nostart_helper.prx", PSP_O_RDONLY, 0);
    if (s_file < 0) return 0;
    s_helper = sceKernelLoadModuleByID(s_file, 0, NULL);
    w[1] = s_helper;
#else
    /* src/rt/hle_kernel_utils.c h_KernelStdioPrintf and h_KernelPrintf.
       Model a return only for that format. A fault keeps a named stop. */
    const char *format = PSP_ORACLE_CASE % 2 ? NULL : BAD;
#if PSP_ORACLE_CASE <= 326
    if (mv_linked(user_print, 0xCAB439DF) != 1) return 0;
    w[1] = user_print(format);
#else
    w[1] = kernel_print(format);
#endif
#endif
    return 1;
}

static uint32_t s_answer[8];

/* The parts of a run that can block. Each has a worker of its own, and main waits for it. */
static int print_control(int unused) { (void)unused; return kernel_print("nk\n"); }
static int ask(int unused)
{
    (void)unused;
    hle_step("answer");
#ifdef PENDING_CODEC
    if (sceUtilityLoadAvModule(PSP_AV_MODULE_AVCODEC)) return 0;
    s_codecs = 1;
    if (sceUtilityLoadAvModule(PENDING_CODEC)) return 0;
    s_codecs = 2;
#endif
    return observe(s_answer);
}
#ifdef PENDING_CODEC
static int unload_codec(int id) { return sceUtilityUnloadAvModule(id); }
#elif PSP_ORACLE_CASE == 322
static int unload_helper(int id) { return sceKernelUnloadModule(id); }
static int close_file(int fd) { return sceIoClose(fd); }
#endif

static struct { int (*call)(int); int arg, answer; } s_part;
static int part_worker(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    s_part.answer = s_part.call(s_part.arg);
    return 0;
}

/* One part's answer, or -1 without one. All parts share 50 seconds: a wait leaves the rest of its time in
   s_left. When that is over, main says that a restart is needed and starts no further part. So a worker that
   comes back can finish its own part, and no unload begins after that. It isn't ended, as it may hold a lock. */
static int within_time(int (*call)(int), int arg)
{
    static SceUInt s_left = 50000000;
    if (s_hle_restart_needed) return -1;
    SceUID id = sceKernelCreateThread("nk-observe", part_worker, 0x28, 0x10000, 0, NULL);
    if (id < 0) return -1;
    s_part.call = call;
    s_part.arg = arg;
    if (sceKernelStartThread(id, 0, NULL)) {
        (void)sceKernelDeleteThread(id);
        return -1;
    }
    if (sceKernelWaitThreadEnd(id, &s_left) < 0) {
        hle_need_restart(HLE_STEP_LINE("worker-timeout") HLE_STEP_LINE("restart-needed"));
        return -1;
    }
    return sceKernelDeleteThread(id) ? -1 : s_part.answer;
}

/* No row after a restart is needed: the run has failed, and none of it counts as an answer. */
static int hle_run(void)
{
    int control = within_time(print_control, 0);
    if (s_hle_restart_needed) return 0;
    hle_record("control", control ? "FAIL" : "PASS", control, NULL, 0);
    if (control) return 0;
    int ok = within_time(ask, 0) == 1;
    if (s_hle_restart_needed) return 0;
#if PENDING_MOVIE
    if (s_library_busy) hle_need_restart(HLE_STEP_LINE("restart-needed"));
#endif
#if PSP_ORACLE_CASE == 310
    if (!s_hle_restart_needed && peer >= 0 && sceKernelDeleteThread(peer) < 0) {
        ok = 0;
        if (sceKernelTerminateDeleteThread(peer) < 0) hle_need_restart(HLE_STEP_LINE("restart-needed"));
    }
#endif
#ifdef PENDING_CODEC
    for (; s_codecs > 0; s_codecs--)
        if (within_time(unload_codec, s_codecs > 1 ? PENDING_CODEC : PSP_AV_MODULE_AVCODEC)) ok = 0;
#elif PSP_ORACLE_CASE == 322
    /* An unload answers the module's UID (docs/HARDWARE_ORACLE.md, case 197). */
    if (s_helper >= 0 && (s_answer[2] = within_time(unload_helper, s_helper)) != (uint32_t)s_helper) ok = 0;
    if (s_file >= 0 && (s_answer[3] = within_time(close_file, s_file))) ok = 0;
#endif
    if (s_hle_restart_needed) return 0;
#if PSP_ORACLE_CASE != 310 && PSP_ORACLE_CASE != 316 && PSP_ORACLE_CASE != 323
    keep("answer", ok, s_answer[1], s_answer);
#endif
    for (int i = 0; i < s_rows; i++) hle_record(s_row[i].name, s_row[i].status, s_row[i].rc, s_row[i].w, 8);
    return ok;
}
#endif /* HLE_PENDING */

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
