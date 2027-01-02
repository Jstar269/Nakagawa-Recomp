// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

#include <stdint.h>

#define DMAC_INVALID_PRE_GUARD_BYTES 0x1000u
#define DMAC_INVALID_PAYLOAD_BYTES 0x0000c000u
#define DMAC_INVALID_POST_GUARD_BYTES 0x1000u
#define DMAC_INVALID_OVERFLOW_BAND_BYTES 0x2000u
#define DMAC_INVALID_TAIL_GUARD_BYTES 0x1000u
#define DMAC_INVALID_MAX_DELTA 0x2000u
#define DMAC_INVALID_PRE_GUARD_FILL 0x5au
#define DMAC_INVALID_PAYLOAD_FILL 0xc3u
#define DMAC_INVALID_POST_GUARD_FILL 0xc3u
#define DMAC_INVALID_OVERFLOW_BAND_FILL 0xa5u
#define DMAC_INVALID_TAIL_GUARD_FILL 0x96u
#define DMAC_INVALID_MAX_REQUEST \
    (DMAC_INVALID_PAYLOAD_BYTES + DMAC_INVALID_MAX_DELTA)
#define DMAC_INVALID_SCRATCH_BYTES \
    (DMAC_INVALID_PRE_GUARD_BYTES + DMAC_INVALID_PAYLOAD_BYTES + \
     DMAC_INVALID_POST_GUARD_BYTES + DMAC_INVALID_OVERFLOW_BAND_BYTES + \
     DMAC_INVALID_TAIL_GUARD_BYTES)

_Static_assert(
    DMAC_INVALID_PAYLOAD_BYTES + DMAC_INVALID_MAX_DELTA <=
        DMAC_INVALID_PAYLOAD_BYTES + DMAC_INVALID_POST_GUARD_BYTES +
            DMAC_INVALID_OVERFLOW_BAND_BYTES,
    "DMAC invalid-tail request must remain inside its owned scratch block");

#if defined(__mips__)
#include <pspkernel.h>
#include <pspdisplay.h>
#include <pspge.h>
#include <pspdmac.h>
#include <psppower.h>
#include <pspiofilemgr.h>
#include <pspiofilemgr_fcntl.h>
#include <pspsysmem.h>
#include <pspthreadman.h>
#include <psputils.h>
#include <pspctrl.h>
#include <psprtc.h>
#include <pspaudio.h>
#include <pspgu.h>
#include <pspgum.h>
#if PSP_ORACLE_CASE == 66 || PSP_ORACLE_CASE == 72
#include <pspreg.h>
#endif
#if PSP_ORACLE_CASE == 74 || PSP_ORACLE_CASE == 77
#include <pspumd.h>
#endif
#if PSP_ORACLE_CASE == 67
/* User-mode sceDisplay and sceImpose functions only: a user-mode PRX that
   imports the kernel libraries sceDisplay_driver or sceImpose_driver fails to
   load on the PSP. display_user_imports.S supplies the sceDisplay stubs. The
   PSPSDK libpspuser.a supplies the user sceImpose stubs; it names NID
   0x8C943191 (sceImposeGetBatteryIconStatus) sceImposeBatteryIconStatus. The
   SDK's pspimpose_driver.h is deliberately not included: it describes the
   kernel-only sceImpose_driver library. */
int sceDisplaySetHoldMode(int mode);
int sceDisplayWaitVblankStartMultiCB(unsigned int count);
int sceImposeBatteryIconStatus(int *charging, int *icon_status);
int sceImposeGetUMDPopup(void);
int sceImposeSetUMDPopup(int value);
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* source_commit is device-reported build identity, not a host-side rewrite.
   The Makefile supplies the full object id only from a clean checkout. */
#ifndef PROBE_BUILD_COMMIT
#error "PROBE_BUILD_COMMIT must be the full git object id this probe was built from"
#endif

PSP_MODULE_INFO("NAKAGAWA_PSP_ORACLE", 0, 1, 0);

#define FIXTURE_BUILD_ID "nakagawa-psp-oracle-v1"

#ifndef PSP_ORACLE_CASE
#define PSP_ORACLE_CASE 0
#endif

#define PSP_ORACLE_CASE_SMOKE 0
#define PSP_ORACLE_CASE_CALLBACK 1
#define PSP_ORACLE_CASE_WAIT_CANCEL 2
#define PSP_ORACLE_CASE_THREAD_LIFECYCLE 3
#define PSP_ORACLE_CASE_THREAD_DELETE 4
#define PSP_ORACLE_CASE_THREAD_DELETE_FOLLOWUP 5
#define PSP_ORACLE_CASE_THREAD_DELETE_EXPLICIT 6
#define PSP_ORACLE_CASE_THREAD_DELETE_BOUNDARY 7
#define PSP_ORACLE_CASE_DMAC_CONCURRENCY 8
#define PSP_ORACLE_CASE_DMAC_INVALID_TAIL_MEMCPY_DST 9
#define PSP_ORACLE_CASE_DMAC_INVALID_TAIL_MEMCPY_SRC 10
#define PSP_ORACLE_CASE_DMAC_INVALID_TAIL_TRY_DST 11
#define PSP_ORACLE_CASE_DMAC_INVALID_TAIL_TRY_SRC 12
#define PSP_ORACLE_CASE_DISPLAY_MASK_VCOUNT 13
#define PSP_ORACLE_CASE_DISPLAY_MASK_DUTY 14
#define PSP_ORACLE_CASE_DISPLAY_GE_MASK 15
#define PSP_ORACLE_CASE_TRANSPORT_WRITE 44
#define PSP_ORACLE_CASE_THREAD_EXIT_DELETE 45
#define PSP_ORACLE_CASE_DMAC_SURVEY 46
#define PSP_ORACLE_CASE_CTRL_CLOCK 47
#define PSP_ORACLE_CASE_FPU_VECTOR 48
#define PSP_ORACLE_CASE_TEARDOWN_TEST 49
#define PSP_ORACLE_CASE_IO_MATRIX 50
#define PSP_ORACLE_CASE_AUDIO_QUERY 51
#define PSP_ORACLE_CASE_CACHE_ALIAS 52
#define PSP_ORACLE_CASE_DMAC_SIZE_MATRIX 53
#define PSP_ORACLE_CASE_MODEL_PROFILE 54
#define PSP_ORACLE_CASE_DMAC_SIZE_MATRIX_CELL 55
#define PSP_ORACLE_CASE_MBX_DELETE_WAIT 56
#define PSP_ORACLE_CASE_GE_NAN 57
#define PSP_ORACLE_CASE_DMAC_CELLS 58
#define PSP_ORACLE_CASE_DELAY_ZERO 59
#define PSP_ORACLE_CASE_DMAC_INVALID_TAIL_S0 60
#define PSP_ORACLE_CASE_KERNEL_ALARM 61
#define PSP_ORACLE_CASE_THREAD_SCHEDULER 62
#define PSP_ORACLE_CASE_WAIT_OUTCOMES 63
#define PSP_ORACLE_CASE_GE_BREAK_CONTINUE 64
#define PSP_ORACLE_CASE_REFER_STATUS_SIZE 65
#define PSP_ORACLE_CASE_REGISTRY_READONLY 66
#define PSP_ORACLE_CASE_KERNEL_MISC 67
#define PSP_ORACLE_CASE_SYSCLOCK_NULL 195
/* #3429: more NULL-output clocks; see run_sysclock_more. Case 237 HANGS THE PSP; see the warning there. */
#define PSP_ORACLE_CASE_SYSCLOCK_MORE 214
#define PSP_ORACLE_CASE_SYSCLOCK_RISK 237
/* #3363: the size and free space the Memory Stick reports; see run_ms_free. */
#define PSP_ORACLE_CASE_MS_FREE 238
#define PSP_ORACLE_CASE_VFPU_COMPARE 68
#define PSP_ORACLE_CASE_VFPU_TRANSCENDENTAL_CORPUS 71
#define PSP_ORACLE_CASE_REGISTRY_FONT 72
#define PSP_ORACLE_CASE_FONT_FILES 73
#define PSP_ORACLE_CASE_UMD_IO 74
#define PSP_ORACLE_CASE_UMD_RAW_READ 77
#define PSP_ORACLE_CASE_FONT_LIST 75
#define PSP_ORACLE_CASE_VRAM_MIRROR 76
#define PSP_ORACLE_CASE_GE_SYNC_IDS 78
/* GE SIGNAL handler behaviours 0x00-0x04 and RJUMP/RCALL offset alignment (PSP-GE-SIGNAL-001). */
#define PSP_ORACLE_CASE_GE_SIGNAL 181
/* #2397: the cells of 181 that end, what a signal handler may call, SDK 2.00 programs; see run_ge_signal. */
#define PSP_ORACLE_CASE_GE_SIGNAL_HANDLERS 296
/* #1106: a late-loaded PRX that owns a semaphore-blocked waiter, an event flag and a callback. Its
   module_stop returns 0 without deleting, waking or otherwise touching them. PSPLink's modstop and
   modunld then measure what survives. Never returns from main, so the probe teardown never runs. */
#define PSP_ORACLE_CASE_LATE_PRX_TARGET 110
/* #1096: one bounded AT3 decode of a host0-staged stream. The bytes come from host0, never from the source. */
#define PSP_ORACLE_CASE_AT3_DECODE 111
/* Runtime handlers that answered success unconditionally: sceKernelVolatileMemUnlock and
   sceUtilityOskUpdate. Non-blocking and dialog-free; see run_fake_success. */
#define PSP_ORACLE_CASE_FAKE_SUCCESS 112
/* #1055: project and console PGFs opened in the resident font library; see run_font_userpgf. */
#define PSP_ORACLE_CASE_FONT_USERPGF 113
/* #1296: GE execution time by command mix and CPU-visible completion; see run_ge_timing. */
#define PSP_ORACLE_CASE_GE_TIMING 114
/* #1296: CPU instruction-class and per-frame syscall timing; synthetic buffers only. */
#define PSP_ORACLE_CASE_CPU_TIMING 115
/* #363: a new thread's k0 block (does the kernel zero k0+4?); see run_thread_k0_block. */
#define PSP_ORACLE_CASE_THREAD_K0_BLOCK 116
/* #1595: __sceSasInit on a core that is already initialized; see run_sas_init. */
#define PSP_ORACLE_CASE_SAS_INIT 117
/* #1096: the first AT3 decode against many fact-chunk delays in one launch; see run_at3_delay_sweep. */
#define PSP_ORACLE_CASE_AT3_DELAY_SWEEP 150
/* #302: the sceMpeg YCbCr, CSC and decode-detail path on a real AVC stream; see run_mpeg_ycbcr. */
#define PSP_ORACLE_CASE_MPEG_YCBCR 151
/* #1296: the SimpleADSR envelope, its height read once per grain; see run_sas_adsr. */
#define PSP_ORACLE_CASE_SAS_ADSR 152
/* #3703: plain AT3 tracks built in RAM from synthetic non-silent frames, swept over fact delays and
   sample counts; see run_at3_synth_sweep. */
#define PSP_ORACLE_CASE_AT3_SYNTH_SWEEP 177
/* #2135, #2054: SAS voice and WithMix volumes, pitch over VAG block ends and in PCM; see run_sas_mix. */
#define PSP_ORACLE_CASE_SAS_MIX 155
/* #5651: a SAS voice whose sound is set while its key is down; see run_sas_key. */
#define PSP_ORACLE_CASE_SAS_KEY 218
/* #5651: what comes after a VAG set over a playing VAG; see run_sas_next. */
#define PSP_ORACLE_CASE_SAS_NEXT 219
/* #5651: a key-off on a SAS voice that is off, released, paused or without a sound; see run_sas_off. */
#define PSP_ORACLE_CASE_SAS_OFF 220
/* #6094, #5864: SAS noise, pitch limits, pause, effects and argument limits; see run_sas_rest. */
#define PSP_ORACLE_CASE_SAS_REST 221
/* #6094: the sceAtrac calls a game streams and loops with; see run_at3_calls. */
#define PSP_ORACLE_CASE_AT3_CALLS 222
/* #5634, #5685: where an ATRAC track starts and loops for each shape of its fact chunk; see run_at3_starts. */
#define PSP_ORACLE_CASE_AT3_STARTS 295
/* #5930, #5634: tracks with a wrong size, a cut header or a frame without sound units; see run_at3_refusals. */
#define PSP_ORACLE_CASE_AT3_REFUSALS 297
/* #6094: format, volume and length changes of a regular audio channel; see run_audio_chan. */
#define PSP_ORACLE_CASE_AUDIO_CHAN 223
/* #2807: the outputs, reservations and one-shot sounds that audio-chan left out; see run_audio_calls. */
#define PSP_ORACLE_CASE_AUDIO_CALLS 300
/* #3413, #5864: the samples of the SAS effects, whole; see run_sas_rev. */
#define PSP_ORACLE_CASE_SAS_REV 224
/* The same for the effects' settings, and the noise clock; see run_sas_rev. */
#define PSP_ORACLE_CASE_SAS_REV_SET 225
/* #1296, #5653: one SAS voice, sample by sample, for the mixer; see run_sas_rev. */
#define PSP_ORACLE_CASE_SAS_VOICE 226
/* #6094: when the SAS end flags change; see run_sas_end. */
#define PSP_ORACLE_CASE_SAS_END 235
/* #322: ATRAC3 voices in SAS, built from the same synthetic frames as 177; see run_sas_atrac3. */
#define PSP_ORACLE_CASE_SAS_ATRAC3 227
/* #3413: the SAS effect after each of its calls (run_sas_rev). */
#define PSP_ORACLE_CASE_SAS_EFFECT 302
/* #286: the Media Engine boundary words (sceVideocodec, sceMpegbase, sceAudiocodec); see run_vcodec_words. */
#define PSP_ORACLE_CASE_VCODEC_WORDS 160

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_MODEL_PROFILE
#include <kubridge.h>
#endif
#define PSP_ORACLE_CASE_DISPLAY_WAIT_LATE 16
#define PSP_ORACLE_CASE_DISPLAY_WAIT_PRIORITY 17
#define PSP_ORACLE_CASE_DISPLAY_VBLANK_WINDOW 18
#define PSP_ORACLE_CASE_MUTEX_REFER_UNLOCKED 19
#define PSP_ORACLE_CASE_MUTEX_TIMEOUT_QUANTA 20
#define PSP_ORACLE_CASE_MUTEX_PRIORITY_INHERITANCE 21
#define PSP_ORACLE_CASE_MUTEX_INTERRUPT_CONTEXT 22
#define PSP_ORACLE_CASE_LLSC_LINK 69
#define PSP_ORACLE_CASE_FPU_CC 70

/* Plain mutex syscalls are absent from the installed PSPSDK headers, so the
   probe declares the exact ABI it imports via tests/fixtures/psp_oracle/
   mutex_imports.S (ThreadManForUser NIDs). The struct mirrors the documented
   SceKernelMutexStatus layout; only scalar fields are treated as evidence. */
#if PSP_ORACLE_CASE >= PSP_ORACLE_CASE_MUTEX_REFER_UNLOCKED
typedef struct SceKernelMutexInfo {
    SceSize size;
    char name[32];
    SceUInt attr;
    int initCount;
    int currentCount;
    SceUID lockThread;
    int numWaitThreads;
} SceKernelMutexInfo;

SceUID sceKernelCreateMutex(const char *name, SceUInt attr, int initCount, void *options);
int sceKernelDeleteMutex(SceUID mutexid);
int sceKernelLockMutex(SceUID mutexid, int count, uint32_t *pTimeout);
int sceKernelLockMutexCB(SceUID mutexid, int count, uint32_t *pTimeout);
int sceKernelTryLockMutex(SceUID mutexid, int count);
int sceKernelUnlockMutex(SceUID mutexid, int count);
int sceKernelCancelMutex(SceUID mutexid, int count, int *pNumWaitThreads);
int sceKernelReferMutexStatus(SceUID mutexid, SceKernelMutexInfo *info);
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_CONCURRENCY
PSP_MAIN_THREAD_PARAMS(0x20, 32, THREAD_ATTR_USER);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_GE_NAN || \
      PSP_ORACLE_CASE == PSP_ORACLE_CASE_VFPU_COMPARE || \
      PSP_ORACLE_CASE == PSP_ORACLE_CASE_VFPU_TRANSCENDENTAL_CORPUS || \
      PSP_ORACLE_CASE == PSP_ORACLE_CASE_CPU_TIMING
/* vadd.s/vmul.s run on the main thread; without the VFPU attribute the first
 * VFPU instruction traps (measured on PSP-3001 6.6.1: the thread stops after META).
 * The VFPU compare case runs vscmp.s/vsge.s/vslt.s there for the same reason. */
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER | THREAD_ATTR_VFPU);
#else
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER);
#endif

#if PSP_ORACLE_CASE >= PSP_ORACLE_CASE_DMAC_INVALID_TAIL_MEMCPY_DST && \
    PSP_ORACLE_CASE <= PSP_ORACLE_CASE_DMAC_INVALID_TAIL_TRY_SRC || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_INVALID_TAIL_S0
/* The default newlib heap claims the largest free partition block. A bounded
   heap leaves the high-address system-memory allocation available to the
   invalid-tail probe without relying on unowned memory. */
PSP_HEAP_SIZE_KB(512);
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_SURVEY
/* Same bounded heap as the tails: the default heap demonstrably squats the
   surveyed range (32/32 clean-fails), while the bounded one leaves the free
   pool observable. Survey and tails must share heap geometry or their
   results are incomparable. */
PSP_HEAP_SIZE_KB(512);
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_SIZE_MATRIX || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_SIZE_MATRIX_CELL
/* Leave a bounded main-thread heap so the matrix can reserve both DMA spans
   from partition 2 instead of borrowing unowned VRAM. */
PSP_HEAP_SIZE_KB(512);
#endif

/* PPSSPP exposes a pseudo-device that headless builds use to capture test
   output; see Core/HLE/sceIo.cpp. Real hardware has no such device and the
   devctl simply fails, which is how the probe tells the two apart. The same
   record text is emitted either way, but the `source=` field differs so an
   emulator capture can never be compared as if it were hardware. */
#define EMULATOR_DEVCTL_SEND_OUTPUT 2
#define EMULATOR_DEVCTL_IS_EMULATOR 3

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_SMOKE
/* Keep this arithmetic body as a distinct guest function.  The Nakagawa smoke
   route recompiles this same PSP ELF and executes the generated function; an
   inlined host-side copy would not be an oracle producer. */
__attribute__((noinline)) uint32_t nakagawa_psp_oracle_sum_u32(uint32_t count) {
    uint32_t sum = 0;
    for (uint32_t value = 1; value <= count; ++value) {
        sum += value;
    }
    return sum;
}
#endif

static int emulator_present(void) {
#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_UMD_RAW_READ
    /* The raw UMD measurement is PSP-only; do not issue emulator devctls. */
    return 0;
#else
    uint32_t flag = 0;
    if (sceIoDevctl("emulator:", EMULATOR_DEVCTL_IS_EMULATOR, NULL, 0, &flag, sizeof(flag)) < 0) {
        return 0;
    }
    return flag == 1;
#endif
}

static void emit(int emulated, const char *text) {
#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_UMD_RAW_READ
    /* This case writes durable records to host0 and has no emulator output route. */
    (void)emulated;
    (void)text;
#else
    if (emulated) {
        sceIoDevctl("emulator:", EMULATOR_DEVCTL_SEND_OUTPUT, (void *)text, (int)strlen(text), NULL, 0);
    } else {
        printf("%s", text);
        fflush(stdout);
    }
#endif
}

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_FPU_VECTOR
#define PROBE_HOST0_LOG "host0:/fpu_vector_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_IO_MATRIX
#define PROBE_HOST0_LOG "host0:/io_matrix_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_AUDIO_QUERY
#define PROBE_HOST0_LOG "host0:/audio_query_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_CACHE_ALIAS
#define PROBE_HOST0_LOG "host0:/cache_alias_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_CONCURRENCY
/* The three concurrency records are durable too, so a PSPLink session needs no stdout capture. */
#define PROBE_HOST0_LOG "host0:/dmac_concurrency_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_SIZE_MATRIX_CELL
#define PROBE_HOST0_LOG "host0:/dmac_size_matrix_cell_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_INVALID_TAIL_S0
#define PROBE_HOST0_LOG "host0:/dmac_invalid_tail_s0_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_SIZE_MATRIX
#define PROBE_HOST0_LOG "host0:/dmac_size_matrix_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_MODEL_PROFILE
#define PROBE_HOST0_LOG "host0:/model_profile_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_SURVEY
#define PROBE_HOST0_LOG "host0:/dmac_survey_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_INVALID_TAIL_MEMCPY_DST
#define PROBE_HOST0_LOG "host0:/dmac_invalid_tail_memcpy_dst_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_INVALID_TAIL_MEMCPY_SRC
#define PROBE_HOST0_LOG "host0:/dmac_invalid_tail_memcpy_src_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_INVALID_TAIL_TRY_DST
#define PROBE_HOST0_LOG "host0:/dmac_invalid_tail_try_dst_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_INVALID_TAIL_TRY_SRC
#define PROBE_HOST0_LOG "host0:/dmac_invalid_tail_try_src_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_TRANSPORT_WRITE
#define PROBE_HOST0_LOG "host0:/transport_write_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_MBX_DELETE_WAIT
#define PROBE_HOST0_LOG "host0:/mbx_delete_wait_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_GE_NAN
#define PROBE_HOST0_LOG "host0:/ge_nan_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_CELLS
#define PROBE_HOST0_LOG "host0:/dmac_cells_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_DELAY_ZERO
#define PROBE_HOST0_LOG "host0:/delay_zero_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_KERNEL_ALARM
#define PROBE_HOST0_LOG "host0:/kernel_alarm_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_THREAD_SCHEDULER
#define PROBE_HOST0_LOG "host0:/thread_scheduler_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_WAIT_OUTCOMES
#define PROBE_HOST0_LOG "host0:/wait_outcomes_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_GE_BREAK_CONTINUE
#define PROBE_HOST0_LOG "host0:/ge_break_continue_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_GE_SYNC_IDS
#define PROBE_HOST0_LOG "host0:/ge_sync_ids_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_GE_SIGNAL
#define PROBE_HOST0_LOG "host0:/ge_signal_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_GE_SIGNAL_HANDLERS
#define PROBE_HOST0_LOG "host0:/ge_signal_handlers_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_REFER_STATUS_SIZE
#define PROBE_HOST0_LOG "host0:/refer_status_size_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_REGISTRY_READONLY
#define PROBE_HOST0_LOG "host0:/registry_readonly_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_KERNEL_MISC
#define PROBE_HOST0_LOG "host0:/kernel_misc_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_SYSCLOCK_NULL
#define PROBE_HOST0_LOG "host0:/sysclock_null_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_SYSCLOCK_MORE
#define PROBE_HOST0_LOG "host0:/sysclock_more_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_SYSCLOCK_RISK
#define PROBE_HOST0_LOG "host0:/sysclock_risk_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_MS_FREE
#define PROBE_HOST0_LOG "host0:/ms_free_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_VFPU_COMPARE
#define PROBE_HOST0_LOG "host0:/vfpu_compare_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_VFPU_TRANSCENDENTAL_CORPUS
#define PROBE_HOST0_LOG "host0:/vfpu_transcendental_corpus_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_REGISTRY_FONT
#define PROBE_HOST0_LOG "host0:/registry_font_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_FONT_FILES
#define PROBE_HOST0_LOG "host0:/font_files_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_UMD_IO
#define PROBE_HOST0_LOG "host0:/umd_io_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_UMD_RAW_READ
#define PROBE_HOST0_LOG "host0:/umd_raw_read_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_FONT_LIST
#define PROBE_HOST0_LOG "host0:/font_list_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_SMOKE
#define PROBE_HOST0_LOG "host0:/smoke_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_THREAD_EXIT_DELETE
#define PROBE_HOST0_LOG "host0:/thread_exit_delete_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_TEARDOWN_TEST
#define PROBE_HOST0_LOG "host0:/teardown_test_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_DISPLAY_MASK_DUTY
#define PROBE_HOST0_LOG "host0:/display_mask_duty_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_DISPLAY_WAIT_LATE
#define PROBE_HOST0_LOG "host0:/display_wait_late_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_DISPLAY_WAIT_PRIORITY
#define PROBE_HOST0_LOG "host0:/display_wait_priority_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_DISPLAY_VBLANK_WINDOW
#define PROBE_HOST0_LOG "host0:/display_vblank_window_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_MUTEX_REFER_UNLOCKED
#define PROBE_HOST0_LOG "host0:/mutex_refer_unlocked_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_MUTEX_TIMEOUT_QUANTA
#define PROBE_HOST0_LOG "host0:/mutex_timeout_quanta_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_MUTEX_PRIORITY_INHERITANCE
#define PROBE_HOST0_LOG "host0:/mutex_priority_inheritance_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_MUTEX_INTERRUPT_CONTEXT
#define PROBE_HOST0_LOG "host0:/mutex_interrupt_context_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_LLSC_LINK
#define PROBE_HOST0_LOG "host0:/llsc_link_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_FPU_CC
#define PROBE_HOST0_LOG "host0:/fpu_cc_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_VRAM_MIRROR
#define PROBE_HOST0_LOG "host0:/vram_mirror_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_AT3_DECODE
#define PROBE_HOST0_LOG "host0:/at3_decode_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_FAKE_SUCCESS
#define PROBE_HOST0_LOG "host0:/fake_success_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_FONT_USERPGF
#define PROBE_HOST0_LOG "host0:/font_userpgf_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_GE_TIMING
#define PROBE_HOST0_LOG "host0:/ge_timing_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_CPU_TIMING
#define PROBE_HOST0_LOG "host0:/cpu_timing_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_THREAD_K0_BLOCK
#define PROBE_HOST0_LOG "host0:/thread_k0_block_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_AT3_DELAY_SWEEP
#define PROBE_HOST0_LOG "host0:/at3_delay_sweep_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_AT3_SYNTH_SWEEP
#define PROBE_HOST0_LOG "host0:/at3_synth_sweep_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_MPEG_YCBCR
#define PROBE_HOST0_LOG "host0:/mpeg_ycbcr_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_INIT
#define PROBE_HOST0_LOG "host0:/sas_init_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_ADSR
#define PROBE_HOST0_LOG "host0:/sas_adsr_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_MIX
#define PROBE_HOST0_LOG "host0:/sas_mix_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_KEY
#define PROBE_HOST0_LOG "host0:/sas_key_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_NEXT
#define PROBE_HOST0_LOG "host0:/sas_next_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_OFF
#define PROBE_HOST0_LOG "host0:/sas_off_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_REST
#define PROBE_HOST0_LOG "host0:/sas_rest_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_AT3_CALLS
#define PROBE_HOST0_LOG "host0:/at3_calls_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_AT3_STARTS
#define PROBE_HOST0_LOG "host0:/at3_starts_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_AT3_REFUSALS
#define PROBE_HOST0_LOG "host0:/at3_refusals_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_AUDIO_CHAN
#define PROBE_HOST0_LOG "host0:/audio_chan_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_AUDIO_CALLS
#define PROBE_HOST0_LOG "host0:/audio_calls_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_REV
#define PROBE_HOST0_LOG "host0:/sas_rev_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_REV_SET
#define PROBE_HOST0_LOG "host0:/sas_rev_set_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_VOICE
#define PROBE_HOST0_LOG "host0:/sas_voice_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_END
#define PROBE_HOST0_LOG "host0:/sas_end_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_ATRAC3
#define PROBE_HOST0_LOG "host0:/sas_atrac3_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_EFFECT
#define PROBE_HOST0_LOG "host0:/sas_effect_log.txt"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_VCODEC_WORDS
#define PROBE_HOST0_LOG "host0:/vcodec_words_log.txt"
#endif

/* Durable line writer: every record, step marker and the metadata line goes
   to the probe output (PSPLink stdout or the emulator channel) and, on
   hardware, is appended to the case's host0 log, which is closed again
   before the writer returns.  Closing after every line is what makes the log
   durable: a launch that later hangs or faults keeps every line written so
   far.  The campaign runner reads the per-case host0 log; stdout stays a
   secondary copy. */
static void probe_emit_durable(int emulated, const char *line, size_t length) {
    emit(emulated, line);
#ifdef PROBE_HOST0_LOG
    if (!emulated) {
        SceUID fd = sceIoOpen(PROBE_HOST0_LOG,
                              PSP_O_WRONLY | PSP_O_CREAT | PSP_O_APPEND, 0777);
        if (fd >= 0) {
            size_t offset = 0;
            while (offset < length) {
                const int wrote = sceIoWrite(fd, line + offset,
                                             (SceSize)(length - offset));
                if (wrote <= 0) break;
                offset += (size_t)wrote;
            }
            (void)sceIoClose(fd);
        }
    }
#else
    (void)length;
#endif
}

/* Durable progress marker.  Before a call that could hang or fault the
   console, a probe writes
       NAKAGAWA_PSP_STEP schema=1 case_id=<id> step=<name>
   through probe_emit_durable(), the same writer every record uses, so it is
   in the host0 log (closed) before the call runs.  A launch that never returns then still names its last step in the
   host log.  Step lines are progress, not results: the host parser
   (tools/psp_oracle/protocol.py) collects them and never counts them as
   records.  Names use [A-Za-z0-9_.:/-] only. */
__attribute__((unused))
static void probe_step(int emulated, const char *case_id, const char *step) {
    char line[224];
    const int used = snprintf(line, sizeof(line),
                              "NAKAGAWA_PSP_STEP schema=1 case_id=%s step=%s\n",
                              case_id, step);
    if (used <= 0 || (size_t)used >= sizeof(line)) return;
    probe_emit_durable(emulated, line, (size_t)used);
}

#define PROBE_TEARDOWN_CAPACITY 64u
#define PROBE_TEARDOWN_PATH_CAPACITY 16u
#define PROBE_TEARDOWN_PATH_LENGTH 96u

enum {
    PROBE_TEARDOWN_FAILED = -1,
    PROBE_TEARDOWN_SKIPPED = 0,
    PROBE_TEARDOWN_PASSED = 1,
};
#define PROBE_HOST0_ROUNDTRIP_PATH "host0:/nakagawa_transport_write.bin"

typedef int (*ProbeUidDeleteFn)(SceUID);

struct probe_owned_uid {
    SceUID uid;
    int active;
};

struct probe_owned_object {
    SceUID uid;
    ProbeUidDeleteFn delete_fn;
    int active;
};

struct probe_owned_audio {
    int channel;
    int (*release_fn)(int);
    int active;
};

struct probe_owned_subintr {
    int intr;
    int sub;
    int (*release_fn)(int, int);
    int active;
};

struct probe_owned_path {
    char path[PROBE_TEARDOWN_PATH_LENGTH];
    int active;
};

static struct probe_owned_uid s_owned_threads[PROBE_TEARDOWN_CAPACITY];
static struct probe_owned_object s_owned_objects[PROBE_TEARDOWN_CAPACITY];
static struct probe_owned_uid s_owned_memory[PROBE_TEARDOWN_CAPACITY];
static struct probe_owned_uid s_owned_fds[PROBE_TEARDOWN_CAPACITY];
static struct probe_owned_audio s_owned_audio[PROBE_TEARDOWN_CAPACITY];
static struct probe_owned_subintr s_owned_subintr[PROBE_TEARDOWN_CAPACITY];
static struct probe_owned_path s_owned_paths[PROBE_TEARDOWN_PATH_CAPACITY];
static int s_teardown_tracking_failed;
static int s_boot_cpu_mhz;
static int s_boot_bus_mhz;
static int s_have_clock_state;
static int s_pending_intr_tokens[PROBE_TEARDOWN_CAPACITY];
static int s_pending_intr_active[PROBE_TEARDOWN_CAPACITY];
#if defined(__mips__)
static uint32_t s_boot_fcr31;
static int s_have_fcr31_state;
#endif

static int probe_track_uid(struct probe_owned_uid *entries, SceUID uid) {
    if (uid < 0) return uid;
    for (size_t i = 0; i < PROBE_TEARDOWN_CAPACITY; i++) {
        if (!entries[i].active) {
            entries[i].uid = uid;
            entries[i].active = 1;
            return uid;
        }
    }
    s_teardown_tracking_failed = 1;
    return uid;
}

static void probe_untrack_uid(struct probe_owned_uid *entries, SceUID uid) {
    for (size_t i = 0; i < PROBE_TEARDOWN_CAPACITY; i++) {
        if (entries[i].active && entries[i].uid == uid) {
            entries[i].active = 0;
        }
    }
}

SceUID probe_track_thread(SceUID uid) {
    return probe_track_uid(s_owned_threads, uid);
}

int probe_delete_thread(SceUID uid) {
    const int result = sceKernelDeleteThread(uid);
    if (result >= 0) probe_untrack_uid(s_owned_threads, uid);
    return result;
}

int probe_terminate_delete_thread(SceUID uid) {
    const int result = sceKernelTerminateDeleteThread(uid);
    if (result >= 0) probe_untrack_uid(s_owned_threads, uid);
    return result;
}

SceUID probe_track_kernel_object(SceUID uid, ProbeUidDeleteFn delete_fn) {
    if (uid < 0) return uid;
    for (size_t i = 0; i < PROBE_TEARDOWN_CAPACITY; i++) {
        if (!s_owned_objects[i].active) {
            s_owned_objects[i].uid = uid;
            s_owned_objects[i].delete_fn = delete_fn;
            s_owned_objects[i].active = 1;
            return uid;
        }
    }
    s_teardown_tracking_failed = 1;
    return uid;
}

int probe_delete_kernel_object(SceUID uid, ProbeUidDeleteFn delete_fn) {
    const int result = delete_fn(uid);
    if (result >= 0) {
        for (size_t i = 0; i < PROBE_TEARDOWN_CAPACITY; i++) {
            if (s_owned_objects[i].active && s_owned_objects[i].uid == uid &&
                s_owned_objects[i].delete_fn == delete_fn) {
                s_owned_objects[i].active = 0;
            }
        }
    }
    return result;
}

SceUID probe_track_partition_memory(SceUID uid) {
    return probe_track_uid(s_owned_memory, uid);
}

int probe_free_partition_memory(SceUID uid) {
    const int result = sceKernelFreePartitionMemory(uid);
    if (result >= 0) probe_untrack_uid(s_owned_memory, uid);
    return result;
}

static int probe_is_capture_path(const char *path) {
#ifdef PROBE_HOST0_LOG
    if (strcmp(path, PROBE_HOST0_LOG) == 0) return 1;
#endif
    return strcmp(path, PROBE_HOST0_ROUNDTRIP_PATH) == 0;
}

static void probe_track_disposable_path(const char *path) {
    if (strncmp(path, "host0:/", 7) != 0 || probe_is_capture_path(path)) return;
    for (size_t i = 0; i < PROBE_TEARDOWN_PATH_CAPACITY; i++) {
        if (s_owned_paths[i].active && strcmp(s_owned_paths[i].path, path) == 0) return;
        if (!s_owned_paths[i].active) {
            const size_t length = strlen(path);
            if (length >= sizeof(s_owned_paths[i].path)) {
                s_teardown_tracking_failed = 1;
                return;
            }
            memcpy(s_owned_paths[i].path, path, length + 1);
            s_owned_paths[i].active = 1;
            return;
        }
    }
    s_teardown_tracking_failed = 1;
}

SceUID probe_io_open(const char *path, int flags, SceMode mode) {
    const SceUID fd = sceIoOpen(path, flags, mode);
    if (fd >= 0) {
        (void)probe_track_uid(s_owned_fds, fd);
        if ((flags & PSP_O_CREAT) != 0) probe_track_disposable_path(path);
    }
    return fd;
}

/* For a case whose host0 files are its output (font-files): the descriptor is tracked so teardown
   closes a leaked one, the path is not, so teardown never removes the file. */
SceUID probe_io_open_kept(const char *path, int flags, SceMode mode) {
    const SceUID fd = sceIoOpen(path, flags, mode);
    if (fd >= 0) (void)probe_track_uid(s_owned_fds, fd);
    return fd;
}

int probe_io_close(SceUID fd) {
    const int result = sceIoClose(fd);
    if (result >= 0) probe_untrack_uid(s_owned_fds, fd);
    return result;
}

int probe_io_remove(const char *path) {
    const int result = sceIoRemove(path);
    if (result >= 0) {
        for (size_t i = 0; i < PROBE_TEARDOWN_PATH_CAPACITY; i++) {
            if (s_owned_paths[i].active && strcmp(s_owned_paths[i].path, path) == 0) {
                s_owned_paths[i].active = 0;
            }
        }
    }
    return result;
}

int probe_track_audio_channel(int channel, int (*release_fn)(int)) {
    if (channel < 0) return channel;
    for (size_t i = 0; i < PROBE_TEARDOWN_CAPACITY; i++) {
        if (!s_owned_audio[i].active) {
            s_owned_audio[i].channel = channel;
            s_owned_audio[i].release_fn = release_fn;
            s_owned_audio[i].active = 1;
            return channel;
        }
    }
    s_teardown_tracking_failed = 1;
    return channel;
}

static void probe_untrack_audio_channel(int channel) {
    for (size_t i = 0; i < PROBE_TEARDOWN_CAPACITY; i++) {
        if (s_owned_audio[i].active && s_owned_audio[i].channel == channel) {
            s_owned_audio[i].active = 0;
        }
    }
}

int probe_release_audio_channel(int channel) {
    const int result = sceAudioChRelease(channel);
    if (result >= 0) probe_untrack_audio_channel(channel);
    return result;
}

void probe_track_subintr(int intr, int sub, int (*release_fn)(int, int)) {
    for (size_t i = 0; i < PROBE_TEARDOWN_CAPACITY; i++) {
        if (!s_owned_subintr[i].active) {
            s_owned_subintr[i].intr = intr;
            s_owned_subintr[i].sub = sub;
            s_owned_subintr[i].release_fn = release_fn;
            s_owned_subintr[i].active = 1;
            return;
        }
    }
    s_teardown_tracking_failed = 1;
}

int probe_release_subintr(int intr, int sub) {
    const int result = sceKernelReleaseSubIntrHandler(intr, sub);
    if (result >= 0) {
        for (size_t i = 0; i < PROBE_TEARDOWN_CAPACITY; i++) {
            if (s_owned_subintr[i].active && s_owned_subintr[i].intr == intr &&
                s_owned_subintr[i].sub == sub) {
                s_owned_subintr[i].active = 0;
            }
        }
    }
    return result;
}

static void probe_track_intr_token(int token) {
    for (size_t i = 0; i < PROBE_TEARDOWN_CAPACITY; i++) {
        if (!s_pending_intr_active[i]) {
            s_pending_intr_tokens[i] = token;
            s_pending_intr_active[i] = 1;
            return;
        }
    }
    s_teardown_tracking_failed = 1;
}

static int probe_untrack_intr_token(int token) {
    for (size_t i = 0; i < PROBE_TEARDOWN_CAPACITY; i++) {
        if (s_pending_intr_active[i] && s_pending_intr_tokens[i] == token) {
            s_pending_intr_active[i] = 0;
            return 1;
        }
    }
    return 0;
}

int probe_suspend_intr(void) {
    const int token = sceKernelCpuSuspendIntr();
    probe_track_intr_token(token);
    return token;
}

int probe_resume_intr(int token) {
    sceKernelCpuResumeIntr(token);
    /* IsCpuIntrSuspended interprets the saved token; IsCpuIntrEnable verifies
       the live post-resume state.  The resume contract checks the
       complementary CPU-enabled state: token 0 means interrupts remain
       suspended, while a nonzero token restores delivery. */
    const int expected_enabled = !sceKernelIsCpuIntrSuspended((unsigned int)token);
    if (sceKernelIsCpuIntrEnable() != expected_enabled) {
        s_teardown_tracking_failed = 1;
        return -1;
    }
    if (!probe_untrack_intr_token(token)) {
        s_teardown_tracking_failed = 1;
        return -1;
    }
    return 0;
}

#define sceKernelCreateThread(...) \
    probe_track_thread(sceKernelCreateThread(__VA_ARGS__))
#define sceKernelDeleteThread(uid) probe_delete_thread(uid)
#define sceKernelTerminateDeleteThread(uid) probe_terminate_delete_thread(uid)
#define sceKernelCreateCallback(...) \
    probe_track_kernel_object(sceKernelCreateCallback(__VA_ARGS__), sceKernelDeleteCallback)
#define sceKernelDeleteCallback(uid) \
    probe_delete_kernel_object((uid), sceKernelDeleteCallback)
#define sceKernelCreateSema(...) \
    probe_track_kernel_object(sceKernelCreateSema(__VA_ARGS__), sceKernelDeleteSema)
#define sceKernelDeleteSema(uid) probe_delete_kernel_object((uid), sceKernelDeleteSema)
#define sceKernelCreateEventFlag(...) \
    probe_track_kernel_object(sceKernelCreateEventFlag(__VA_ARGS__), sceKernelDeleteEventFlag)
#define sceKernelDeleteEventFlag(uid) \
    probe_delete_kernel_object((uid), sceKernelDeleteEventFlag)
#define sceKernelCreateMbx(...) \
    probe_track_kernel_object(sceKernelCreateMbx(__VA_ARGS__), sceKernelDeleteMbx)
#define sceKernelDeleteMbx(uid) probe_delete_kernel_object((uid), sceKernelDeleteMbx)
#define sceKernelCreateVTimer(...) \
    probe_track_kernel_object(sceKernelCreateVTimer(__VA_ARGS__), sceKernelDeleteVTimer)
#define sceKernelDeleteVTimer(uid) \
    probe_delete_kernel_object((uid), sceKernelDeleteVTimer)
#define sceKernelCreateFpl(...) \
    probe_track_kernel_object(sceKernelCreateFpl(__VA_ARGS__), sceKernelDeleteFpl)
#define sceKernelDeleteFpl(uid) probe_delete_kernel_object((uid), sceKernelDeleteFpl)
#define sceKernelCreateVpl(...) \
    probe_track_kernel_object(sceKernelCreateVpl(__VA_ARGS__), sceKernelDeleteVpl)
#define sceKernelDeleteVpl(uid) probe_delete_kernel_object((uid), sceKernelDeleteVpl)
#define sceKernelAllocPartitionMemory(...) \
    probe_track_partition_memory(sceKernelAllocPartitionMemory(__VA_ARGS__))
#define sceKernelFreePartitionMemory(uid) probe_free_partition_memory(uid)
#define sceIoOpen(path, flags, mode) probe_io_open((path), (flags), (mode))
#define sceIoClose(fd) probe_io_close(fd)
#define sceIoRemove(path) probe_io_remove(path)
#define sceAudioChReserve(...) \
    probe_track_audio_channel(sceAudioChReserve(__VA_ARGS__), sceAudioChRelease)
#define sceAudioChRelease(channel) probe_release_audio_channel(channel)
#define sceKernelReleaseSubIntrHandler(intr, sub) probe_release_subintr((intr), (sub))
#define sceKernelCpuSuspendIntr() probe_suspend_intr()
#define sceKernelCpuResumeIntr(token) probe_resume_intr(token)

#if PSP_ORACLE_CASE >= PSP_ORACLE_CASE_MUTEX_REFER_UNLOCKED && \
    PSP_ORACLE_CASE <= PSP_ORACLE_CASE_MUTEX_INTERRUPT_CONTEXT
#define sceKernelCreateMutex(...) \
    probe_track_kernel_object(sceKernelCreateMutex(__VA_ARGS__), sceKernelDeleteMutex)
#define sceKernelDeleteMutex(uid) \
    probe_delete_kernel_object((uid), sceKernelDeleteMutex)
#endif

#if PSP_ORACLE_CASE != PSP_ORACLE_CASE_SMOKE
#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_CALLBACK || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_WAIT_CANCEL || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_THREAD_LIFECYCLE
static void emit_test(int emulated, const char *case_id, int pass,
                      uint32_t result, uint32_t out0, uint32_t out1,
                      uint32_t out2, uint32_t out3) {
    char line[320];
    snprintf(line, sizeof(line),
             "NAKAGAWA_PSP_TEST schema=1 test_id=PSP-KERNEL-001 case_id=%s "
             "status=%s result=0x%08x out0=0x%08x out1=0x%08x out2=0x%08x out3=0x%08x\n",
             case_id, pass ? "PASS" : "FAIL", (unsigned int)result,
             (unsigned int)out0, (unsigned int)out1,
             (unsigned int)out2, (unsigned int)out3);
    probe_emit_durable(emulated, line, strlen(line));
}
#endif

#if PSP_ORACLE_CASE >= PSP_ORACLE_CASE_THREAD_DELETE
/* Some launches emit no extended records (the DMA invalid-tail launches do not),
   so the helper is unused in those builds; it is not an error there. */
__attribute__((unused))
static void emit_record_extended(int emulated, const char *test_id,
                                 const char *case_id, const char *status,
                                 uint32_t result, const uint32_t *out,
                                 size_t out_count) {
#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_VRAM_MIRROR
    char line[3072];
#else
    char line[1024];
#endif
    int used = snprintf(line, sizeof(line),
                        "NAKAGAWA_PSP_TEST schema=1 test_id=%s "
                        "case_id=%s status=%s result=0x%08x",
                        test_id, case_id, status, (unsigned int)result);
    for (size_t i = 0; i < out_count && used > 0 && (size_t)used < sizeof(line); i++) {
        int wrote = snprintf(line + used, sizeof(line) - (size_t)used,
                             " out%u=0x%08x", (unsigned int)i,
                             (unsigned int)out[i]);
        if (wrote < 0) break;
        used += wrote;
    }
    if (used > 0 && (size_t)used + 1 < sizeof(line)) {
        line[used++] = '\n';
        line[used] = '\0';
    }
    probe_emit_durable(emulated, line, strlen(line));
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_IO_MATRIX || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_CACHE_ALIAS || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_AUDIO_QUERY || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_GE_NAN || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_CELLS || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_DELAY_ZERO || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_VFPU_TRANSCENDENTAL_CORPUS || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_VRAM_MIRROR
/* Deferred record buffer.
   The IO matrix measures IoFileMgr itself and the cache matrix measures
   dcache line residency across cells.  Emitting a record inside the measured
   window would perturb the very state under test: `emit_record_extended`
   opens, writes and closes a `host0:` descriptor, which allocates a fresh
   SceUID from the same IoFileMgr namespace the IO probe samples, and drives a
   blocking USB round trip whose kernel and DMA footprint can evict the
   `s_cache_buf` line whose residency the cache probe samples between cells.

   Records are therefore accumulated as raw values -- no formatting, no
   syscall, no allocation -- and emitted only after every measurement cell has
   run.  Capacity is a compile-time constant checked against the largest cell
   count either probe can emit, so overflow is impossible by construction
   rather than handled at runtime. */
#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_CELLS
#define DEFERRED_MAX_RECORDS 128
#define DEFERRED_MAX_OUT 10
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_VRAM_MIRROR
#define DEFERRED_MAX_OUT 128
#define VRAM_MIRROR_SIZE 0x00200000u
/* #1049 caveat: extra depth-buffer offset past the display-derived layout. The default 0 keeps the
   measured zbp 0x0cc000 (bits 6 and 13 clear). A bias with bit 6 or bit 13 set separates the
   XOR-on-absolute-offset hypothesis from the XOR-within-the-depth-buffer hypothesis. */
#ifndef VRAM_MIRROR_DEPTH_BIAS
#define VRAM_MIRROR_DEPTH_BIAS 0x00000000u
#endif
#define VRAM_MIRROR_ROW_BYTES 0x400u
#define VRAM_MIRROR_ROW_WORDS (VRAM_MIRROR_ROW_BYTES / 4u)
#define VRAM_MIRROR_CPU_DENSE_OFFSET 0x00088000u
#define VRAM_MIRROR_CPU_DENSE_ROWS 8u
#define VRAM_MIRROR_CPU_PAIR_REGION_COUNT 4u
#define VRAM_MIRROR_CPU_PAIR_ROWS 2u
#define VRAM_MIRROR_CPU_SWEEP_FIRST_BIT 2u
#define VRAM_MIRROR_CPU_SWEEP_LAST_BIT 20u
#define VRAM_MIRROR_CPU_SWEEP_BIT_COUNT \
    (VRAM_MIRROR_CPU_SWEEP_LAST_BIT - VRAM_MIRROR_CPU_SWEEP_FIRST_BIT + 1u)
#define VRAM_MIRROR_CPU_SAMPLE_CHUNK_WORDS 8u
#define VRAM_MIRROR_CPU_SAMPLE_WORD_COUNT \
    (VRAM_MIRROR_CPU_DENSE_ROWS * VRAM_MIRROR_ROW_WORDS + \
     VRAM_MIRROR_CPU_PAIR_REGION_COUNT * VRAM_MIRROR_CPU_PAIR_ROWS * \
         VRAM_MIRROR_ROW_WORDS + \
     2u * VRAM_MIRROR_CPU_SWEEP_BIT_COUNT)
#define VRAM_MIRROR_CPU_SAMPLE_CHUNK_COUNT \
    ((VRAM_MIRROR_CPU_SAMPLE_WORD_COUNT + VRAM_MIRROR_CPU_SAMPLE_CHUNK_WORDS - 1u) / \
     VRAM_MIRROR_CPU_SAMPLE_CHUNK_WORDS)
#define VRAM_MIRROR_WRITE_ALIAS_COUNT 6u
#define VRAM_MIRROR_WRITE_SAMPLE_COUNT 3u
#define VRAM_MIRROR_WRITE_RECORD_COUNT \
    (VRAM_MIRROR_WRITE_ALIAS_COUNT * VRAM_MIRROR_WRITE_SAMPLE_COUNT)
#define VRAM_MIRROR_FRAME_BYTES (512u * 272u * 2u)
#define VRAM_MIRROR_DEPTH_STRIDE 512u
#define VRAM_MIRROR_DEPTH_ROW_COUNT 10u
#define VRAM_MIRROR_DEPTH_ALIAS_COUNT 2u
#define VRAM_MIRROR_DEPTH_CHUNK_PIXELS 32u
#define VRAM_MIRROR_DEPTH_ROW_CHUNK_COUNT \
    (VRAM_MIRROR_DEPTH_STRIDE / VRAM_MIRROR_DEPTH_CHUNK_PIXELS)
#define VRAM_MIRROR_DEPTH_RECORD_COUNT \
    (VRAM_MIRROR_DEPTH_ROW_COUNT * VRAM_MIRROR_DEPTH_ROW_CHUNK_COUNT)
#define VRAM_MIRROR_COLOR_ROW_COUNT 3u
#define VRAM_MIRROR_COLOR_CHUNK_PIXELS 64u
#define VRAM_MIRROR_COLOR_ROW_CHUNK_COUNT \
    (VRAM_MIRROR_DEPTH_STRIDE / VRAM_MIRROR_COLOR_CHUNK_PIXELS)
#define VRAM_MIRROR_COLOR_RECORD_COUNT \
    (VRAM_MIRROR_COLOR_ROW_COUNT * VRAM_MIRROR_COLOR_ROW_CHUNK_COUNT)
#define VRAM_MIRROR_GE_SYNC_COUNT 4u
#define VRAM_MIRROR_INFO_OUT_COUNT 53u
#define VRAM_MIRROR_SYNC_OUT_COUNT 27u
#define VRAM_MIRROR_CLEAR_DEPTH 0x5a5au
#define VRAM_MIRROR_PATTERN_PREFIX 0xa5000000u
#define VRAM_MIRROR_MARKER_PREFIX 0xb6000000u
#define VRAM_MIRROR_WRITE_OFFSET_0 0x000100u
#define VRAM_MIRROR_WRITE_OFFSET_1 0x044100u
#define VRAM_MIRROR_WRITE_OFFSET_2 0x088100u
#define VRAM_MIRROR_CACHED_ALIAS_COUNT 4u
#define VRAM_MIRROR_DEPTH_ROW_Y0 0u
#define VRAM_MIRROR_DEPTH_ROW_Y1 7u
#define VRAM_MIRROR_DEPTH_ROW_Y2 8u
#define VRAM_MIRROR_DEPTH_ROW_Y3 9u
#define VRAM_MIRROR_DEPTH_ROW_Y4 15u
#define VRAM_MIRROR_DEPTH_ROW_Y5 16u
#define VRAM_MIRROR_DEPTH_ROW_Y6 100u
#define VRAM_MIRROR_DEPTH_ROW_Y7 101u
#define VRAM_MIRROR_DEPTH_ROW_Y8 108u
#define VRAM_MIRROR_DEPTH_ROW_Y9 109u
#define VRAM_MIRROR_COLOR_ROW_Y0 0u
#define VRAM_MIRROR_COLOR_ROW_Y1 8u
#define VRAM_MIRROR_COLOR_ROW_Y2 100u
#define VRAM_MIRROR_DEPTH_RANGE_NEAR 65535u
#define VRAM_MIRROR_DEPTH_RANGE_FAR 0u
#define VRAM_MIRROR_DEPTH_TEST_ENABLED 1u
#define VRAM_MIRROR_SEMANTIC_RECORDS \
    (1u + VRAM_MIRROR_CPU_SAMPLE_CHUNK_COUNT + VRAM_MIRROR_WRITE_RECORD_COUNT + \
     VRAM_MIRROR_GE_SYNC_COUNT + VRAM_MIRROR_DEPTH_RECORD_COUNT + \
     VRAM_MIRROR_COLOR_RECORD_COUNT + 1u)
#define DEFERRED_MAX_RECORDS (VRAM_MIRROR_SEMANTIC_RECORDS + 1u)
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_GE_NAN
#define DEFERRED_MAX_RECORDS 24
#define DEFERRED_MAX_OUT 6
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_AUDIO_QUERY
#define DEFERRED_MAX_RECORDS 16
#define DEFERRED_MAX_OUT 8
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_DELAY_ZERO
#define DEFERRED_MAX_RECORDS 4
#define DEFERRED_MAX_OUT 10
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_VFPU_TRANSCENDENTAL_CORPUS
#define DEFERRED_MAX_RECORDS 128
#define DEFERRED_MAX_OUT 10
#else
#define DEFERRED_MAX_RECORDS 8
#define DEFERRED_MAX_OUT 6
#endif

struct deferred_record {
    char case_id[64]; /* copied so trial-indexed record names remain stable */
    const char *status;  /* "PASS" / "FAIL" literal */
    uint32_t result;
    uint32_t out[DEFERRED_MAX_OUT];
    size_t out_count;
};

static struct deferred_record s_deferred[DEFERRED_MAX_RECORDS];
static size_t s_deferred_count;

static void defer_record(const char *case_id, const char *status,
                         uint32_t result, const uint32_t *out,
                         size_t out_count) {
    struct deferred_record *rec = &s_deferred[s_deferred_count++];
    snprintf(rec->case_id, sizeof(rec->case_id), "%s", case_id);
    rec->status = status;
    rec->result = result;
    for (size_t i = 0; i < out_count; i++) {
        rec->out[i] = out[i];
    }
    rec->out_count = out_count;
}

/* Emit every buffered record in capture order.  Called only after the last
   measurement cell has completed, so no emission touches measured state. */
static void flush_deferred(int emulated, const char *test_id) {
    for (size_t i = 0; i < s_deferred_count; i++) {
        emit_record_extended(emulated, test_id, s_deferred[i].case_id,
                             s_deferred[i].status, s_deferred[i].result,
                             s_deferred[i].out, s_deferred[i].out_count);
    }
}
#endif

#if PSP_ORACLE_CASE >= PSP_ORACLE_CASE_THREAD_DELETE && \
    PSP_ORACLE_CASE <= PSP_ORACLE_CASE_THREAD_DELETE_BOUNDARY
static void emit_test_extended(int emulated, const char *case_id, int pass,
                               uint32_t result, const uint32_t *out,
                               size_t out_count) {
    emit_record_extended(emulated, "PSP-KERNEL-001", case_id,
                         pass ? "PASS" : "FAIL", result, out, out_count);
}
#endif

#if PSP_ORACLE_CASE >= PSP_ORACLE_CASE_MUTEX_REFER_UNLOCKED && \
    PSP_ORACLE_CASE <= PSP_ORACLE_CASE_MUTEX_INTERRUPT_CONTEXT
static void emit_mutex_test(int emulated, const char *case_id, int pass,
                            uint32_t result, const uint32_t *out,
                            size_t out_count) {
    emit_record_extended(emulated, "PSP-MUTEX-001", case_id,
                         pass ? "PASS" : "FAIL", result, out, out_count);
}
#endif
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_CALLBACK
static volatile int s_callback_calls;
static volatile int s_callback_arg1;
static volatile int s_callback_arg2;

static int oracle_callback(int arg1, int arg2, void *common) {
    (void)common;
    s_callback_calls++;
    s_callback_arg1 = arg1;
    s_callback_arg2 = arg2;
    return 0;
}

static int run_callback_case(uint32_t *out0, uint32_t *out1,
                             uint32_t *out2, uint32_t *out3) {
    s_callback_calls = 0;
    s_callback_arg1 = 0;
    s_callback_arg2 = 0;
    const SceUID cbid = sceKernelCreateCallback("oracle-callback", oracle_callback, NULL);
    if (cbid < 0) {
        *out0 = 0;
        *out1 = (uint32_t)cbid;
        return 0;
    }
    const int notify_first = sceKernelNotifyCallback(cbid, 0x1234);
    const int count_before = sceKernelGetCallbackCount(cbid);
    const int check = sceKernelCheckCallback();
    const int count_after = sceKernelGetCallbackCount(cbid);
    const int notify_second = sceKernelNotifyCallback(cbid, 0x5678);
    const int cancel = sceKernelCancelCallback(cbid);
    const int count_cancelled = sceKernelGetCallbackCount(cbid);
    const int delete_result = sceKernelDeleteCallback(cbid);

    /* Normalize control-flow predicates to bits so UIDs do not enter the comparison
       stream.  The raw cancellation/deletion returns remain in out2/out3 so an
       acceptance comparison also checks the PSP error-code contract. */
    *out0 = (uint32_t)(notify_first == 0) |
            ((uint32_t)(count_before == 1) << 1) |
            ((uint32_t)(check > 0) << 2) |
            ((uint32_t)(count_after == 0) << 3) |
            ((uint32_t)(notify_second == 0) << 4) |
            ((uint32_t)(cancel == 0) << 5) |
            ((uint32_t)(count_cancelled == 0) << 6) |
            ((uint32_t)(delete_result == 0) << 7) |
            ((uint32_t)(s_callback_calls == 1) << 8);
    *out0 |= ((uint32_t)(count_cancelled & 0xff) << 16);
    *out1 = ((uint32_t)(s_callback_arg1 & 0xffff) << 16) |
            (uint32_t)(s_callback_arg2 & 0xffff);
    *out2 = (uint32_t)cancel;
    *out3 = (uint32_t)delete_result;
    return notify_first == 0 && count_before == 1 && check > 0 && count_after == 0 &&
           notify_second == 0 && cancel == 0 && count_cancelled == 0 &&
           delete_result == 0 && s_callback_calls == 1;
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_WAIT_CANCEL
static uint32_t run_wait_cancel_case(uint32_t *out0, uint32_t *out1,
                                     uint32_t *out2, uint32_t *out3) {
    const SceUID semaid = sceKernelCreateSema("oracle-sema", 0, 0, 1, NULL);
    if (semaid < 0) {
        *out0 = 0;
        *out1 = (uint32_t)semaid;
        return 0;
    }
    const int empty = sceKernelPollSema(semaid, 1);
    const int signal = sceKernelSignalSema(semaid, 1);
    const int ready = sceKernelPollSema(semaid, 1);
    const int empty_again = sceKernelPollSema(semaid, 1);
    const int delete_result = sceKernelDeleteSema(semaid);
    *out0 = (uint32_t)(empty < 0) |
            ((uint32_t)(signal == 0) << 1) |
            ((uint32_t)(ready == 0) << 2) |
            ((uint32_t)(empty_again < 0) << 3) |
            ((uint32_t)(delete_result == 0) << 4);
    *out1 = 0;
    *out2 = (uint32_t)empty;
    *out3 = (uint32_t)empty_again;
    return *out0 == 0x1fu;
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_THREAD_LIFECYCLE
static int oracle_thread_entry(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    return 0x42;
}

static uint32_t run_thread_lifecycle_case(uint32_t *out0, uint32_t *out1,
                                          uint32_t *out2, uint32_t *out3) {
    const SceUID thid = sceKernelCreateThread("oracle-thread", oracle_thread_entry,
                                              0x20, 0x4000, 0, NULL);
    if (thid < 0) {
        *out0 = 0;
        *out1 = (uint32_t)thid;
        return 0;
    }
    const int start = sceKernelStartThread(thid, 0, NULL);
    const int wait = sceKernelWaitThreadEnd(thid, NULL);
    const int exit_status = sceKernelGetThreadExitStatus(thid);
    const int delete_result = sceKernelDeleteThread(thid);
    const int post_delete_status = sceKernelGetThreadExitStatus(thid);
    *out0 = (uint32_t)(start == 0) |
            ((uint32_t)(wait == 0x42) << 1) |
            ((uint32_t)(delete_result == 0) << 2) |
            ((uint32_t)(post_delete_status < 0) << 3);
    *out1 = ((uint32_t)exit_status & 0xffffu) |
            ((uint32_t)wait << 16);
    *out2 = (uint32_t)post_delete_status;
    *out3 = (uint32_t)delete_result;
    return start == 0 && wait >= 0 && delete_result == 0 && post_delete_status < 0 &&
           exit_status == 0x42;
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_THREAD_DELETE
static volatile SceUID s_join_target;
static volatile int s_join_result;

static int oracle_sleep_entry(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    sceKernelSleepThread();
    return 0x55;
}

static int oracle_exit_delete_entry(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    sceKernelExitDeleteThread(0x66);
    return -1;
}

static int oracle_join_entry(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    s_join_result = sceKernelWaitThreadEnd(s_join_target, NULL);
    return s_join_result;
}

static uint32_t run_thread_delete_case(uint32_t *out0, uint32_t *out1,
                                       uint32_t *out2, uint32_t *out3,
                                       uint32_t *out4, uint32_t *out5,
                                       uint32_t *out6, uint32_t *out7,
                                       uint32_t *out8, uint32_t *out9) {
    const int invalid_delete = sceKernelDeleteThread(0x7fffffff);
    const int current_delete = sceKernelDeleteThread(sceKernelGetThreadId());

    const SceUID term_target = sceKernelCreateThread("oracle-term", oracle_sleep_entry,
                                                     0x30, 0x4000, 0, NULL);
    const SceUID term_joiner = sceKernelCreateThread("oracle-term-join", oracle_join_entry,
                                                     0x20, 0x4000, 0, NULL);
    s_join_target = term_target;
    s_join_result = 0;
    const int term_start = term_target < 0 ? term_target : sceKernelStartThread(term_target, 0, NULL);
    const int term_join_start = term_joiner < 0 ? term_joiner : sceKernelStartThread(term_joiner, 0, NULL);
    if (term_joiner >= 0) sceKernelDelayThread(1000);
    const int term_delete = term_target < 0 ? term_target : sceKernelTerminateDeleteThread(term_target);
    const int term_join_wait = term_joiner < 0 ? term_joiner : sceKernelWaitThreadEnd(term_joiner, NULL);
    const int term_join_result = s_join_result;
    const int term_post_status = term_target < 0 ? term_target : sceKernelGetThreadExitStatus(term_target);
    const int term_post_start = term_target < 0 ? term_target : sceKernelStartThread(term_target, 0, NULL);
    const int term_post_wake = term_target < 0 ? term_target : sceKernelWakeupThread(term_target);
    if (term_joiner >= 0) sceKernelDeleteThread(term_joiner);

    const SceUID exit_target = sceKernelCreateThread("oracle-exit-delete", oracle_exit_delete_entry,
                                                     0x30, 0x4000, 0, NULL);
    const SceUID exit_joiner = sceKernelCreateThread("oracle-exit-join", oracle_join_entry,
                                                     0x20, 0x4000, 0, NULL);
    s_join_target = exit_target;
    s_join_result = 0;
    const int exit_start = exit_target < 0 ? exit_target : sceKernelStartThread(exit_target, 0, NULL);
    const int exit_join_start = exit_joiner < 0 ? exit_joiner : sceKernelStartThread(exit_joiner, 0, NULL);
    if (exit_joiner >= 0) sceKernelDelayThread(1000);
    const int exit_join_wait = exit_joiner < 0 ? exit_joiner : sceKernelWaitThreadEnd(exit_joiner, NULL);
    const int exit_join_result = s_join_result;
    const int exit_post_status = exit_target < 0 ? exit_target : sceKernelGetThreadExitStatus(exit_target);
    if (exit_joiner >= 0) sceKernelDeleteThread(exit_joiner);

    *out0 = (uint32_t)(invalid_delete < 0) |
            ((uint32_t)((uint32_t)current_delete == 0x800201a4u) << 1) |
            ((uint32_t)(term_target >= 0 && term_start == 0 && term_join_start == 0) << 2) |
            ((uint32_t)(term_delete == 0) << 3) |
            ((uint32_t)((uint32_t)term_join_result == 0x800201acu) << 4) |
            ((uint32_t)((uint32_t)term_join_wait == 0x800201acu) << 5) |
            ((uint32_t)((uint32_t)term_post_status == 0x80020198u) << 6) |
            ((uint32_t)((uint32_t)term_post_start == 0x80020198u) << 7) |
            ((uint32_t)((uint32_t)term_post_wake == 0x80020198u) << 8) |
            ((uint32_t)(exit_target >= 0 && exit_start == 0 && exit_join_start == 0) << 9) |
            ((uint32_t)(exit_join_result == 0x66) << 10) |
            ((uint32_t)(exit_join_wait == 0x66) << 11) |
            ((uint32_t)((uint32_t)exit_post_status == 0x80020198u) << 12);
    *out1 = (uint32_t)invalid_delete;
    *out2 = (uint32_t)current_delete;
    *out3 = (uint32_t)term_delete;
    *out4 = (uint32_t)term_join_result;
    *out5 = (uint32_t)term_post_status;
    *out6 = (uint32_t)exit_join_result;
    *out7 = (uint32_t)exit_post_status;
    *out8 = (uint32_t)exit_join_wait;
    /* Diagnostic: bit 5 of out0 compares term_join_wait against
       SCE_KERNEL_ERROR_THREAD_TERMINATED, but the raw value was never
       emitted, so a hardware DIFFERENCE said only "not 0x800201ac".
       Emit it so the PSP's actual second-order join result is readable. */
    *out9 = (uint32_t)term_join_wait;
    return *out0 == 0x1fffu;
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_THREAD_DELETE_FOLLOWUP || PSP_ORACLE_CASE == PSP_ORACLE_CASE_THREAD_DELETE_EXPLICIT || PSP_ORACLE_CASE == PSP_ORACLE_CASE_THREAD_DELETE_BOUNDARY
/* This is the smallest control that separates the two live explanations for
   the second-order wait discrepancy.  Both joiners wait on a target that is
   terminate-deleted and both receive THREAD_TERMINATED from the inner wait.
   The semaphores prove that the inner wait was entered before deletion and
   returned before the outer wait and ReferThreadStatus are sampled.  The
   follow-up case uses implicit entry returns; the explicit sibling calls
   sceKernelExitThread with the same two status shapes. */
static volatile SceUID s_followup_join_target;
static volatile int s_followup_join_result;
static volatile int s_followup_join_exit_mode;
static volatile SceUID s_followup_waiting_sema;
static volatile SceUID s_followup_done_sema;

static int followup_sleep_entry(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    sceKernelSleepThread();
    return 0x55;
}

static int followup_join_entry(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    if (s_followup_waiting_sema >= 0) {
        sceKernelSignalSema(s_followup_waiting_sema, 1);
    }
    s_followup_join_result = sceKernelWaitThreadEnd(s_followup_join_target, NULL);
    if (s_followup_done_sema >= 0) {
        sceKernelSignalSema(s_followup_done_sema, 1);
    }
    const int exit_mode = s_followup_join_exit_mode;
    if (exit_mode == 2) {
        (void)sceKernelExitThread((int)0x800201acu);
        return 0;
    }
    if (exit_mode == 3) {
        (void)sceKernelExitThread(0x78);
        return 0;
    }
    if (exit_mode == 4) {
        (void)sceKernelExitThread((int)0x800201a8u);
        return 0;
    }
    if (exit_mode == 5) {
        (void)sceKernelExitThread(-17);
        return 0;
    }
    return exit_mode == 1 ? 0x77 : s_followup_join_result;
}

static int followup_refer_status(SceUID thid, uint32_t *ret,
                                 uint32_t *status, uint32_t *wait_type,
                                 uint32_t *wait_id, uint32_t *exit_status) {
    SceKernelThreadInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    const int result = sceKernelReferThreadStatus(thid, &info);
    *ret = (uint32_t)result;
    *status = (uint32_t)info.status;
    *wait_type = (uint32_t)info.waitType;
    *wait_id = (uint32_t)info.waitId;
    *exit_status = (uint32_t)info.exitStatus;
    return result;
}

static uint32_t run_thread_delete_followup_case(uint32_t *out0, uint32_t *out1,
                                                uint32_t *out2, uint32_t *out3,
                                                uint32_t *out4, uint32_t *out5,
                                                uint32_t *out6, uint32_t *out7,
                                                uint32_t *out8, uint32_t *out9,
                                                uint32_t *out10, uint32_t *out11,
                                                uint32_t *out12, uint32_t *out13,
                                                uint32_t *out14,
                                                uint32_t *out15, uint32_t *out16,
                                                int exit_variant) {
    const int boundary = exit_variant == 2;
    const int explicit_exit = exit_variant != 0;
    const uint32_t expected_error_exit = 0x800200d2u;
    const uint32_t explicit_error = boundary ? 0x800201a8u : 0x800201acu;
    const uint32_t positive_exit_argument = boundary ? 0xfffffffefu :
                                                  (explicit_exit ? 0x78u : 0x77u);
    const uint32_t expected_positive_exit = boundary ? expected_error_exit :
                                                   positive_exit_argument;
    const int error_exit_mode = boundary ? 4 : (explicit_exit ? 2 : 0);
    const int positive_exit_mode = boundary ? 5 : (explicit_exit ? 3 : 1);
    const SceUID error_target = sceKernelCreateThread("oracle-follow-error-target",
                                                       followup_sleep_entry,
                                                       0x30, 0x4000, 0, NULL);
    const SceUID error_joiner = sceKernelCreateThread("oracle-follow-error-joiner",
                                                       followup_join_entry,
                                                       0x10, 0x4000, 0, NULL);
    const SceUID error_waiting_sema = sceKernelCreateSema("oracle-follow-error-waiting",
                                                          0, 0, 1, NULL);
    const SceUID error_done_sema = sceKernelCreateSema("oracle-follow-error-done",
                                                       0, 0, 1, NULL);
    s_followup_join_target = error_target;
    s_followup_join_result = 0;
    s_followup_join_exit_mode = error_exit_mode;
    s_followup_waiting_sema = error_waiting_sema;
    s_followup_done_sema = error_done_sema;
    const int error_sema_ok = error_waiting_sema >= 0 && error_done_sema >= 0;
    const int error_start = !error_sema_ok || error_target < 0
        ? -1 : sceKernelStartThread(error_target, 0, NULL);
    const int error_join_start = !error_sema_ok || error_joiner < 0
        ? -1 : sceKernelStartThread(error_joiner, 0, NULL);
    const int error_waiting = error_join_start < 0
        ? error_join_start : sceKernelWaitSema(error_waiting_sema, 1, NULL);
    const int error_delete = error_waiting < 0
        ? error_waiting : sceKernelTerminateDeleteThread(error_target);
    const int error_done = error_delete < 0 || error_joiner < 0
        ? error_delete : sceKernelWaitSema(error_done_sema, 1, NULL);
    const int error_inner = s_followup_join_result;

    uint32_t error_ref = 0;
    uint32_t error_status = 0;
    uint32_t error_wait_type = 0;
    uint32_t error_wait_id = 0;
    uint32_t error_exit_status = 0;
    const int error_outer = error_done < 0
        ? error_done
        : (error_joiner < 0 ? error_joiner : sceKernelWaitThreadEnd(error_joiner, NULL));
    const int error_ref_result = error_joiner < 0
        ? error_joiner
        : followup_refer_status(error_joiner, &error_ref, &error_status,
                                &error_wait_type, &error_wait_id, &error_exit_status);
    if (error_joiner >= 0) sceKernelDeleteThread(error_joiner);
    if (error_waiting_sema >= 0) sceKernelDeleteSema(error_waiting_sema);
    if (error_done_sema >= 0) sceKernelDeleteSema(error_done_sema);
    s_followup_waiting_sema = -1;
    s_followup_done_sema = -1;

    const SceUID positive_target = sceKernelCreateThread("oracle-follow-positive-target",
                                                          followup_sleep_entry,
                                                          0x30, 0x4000, 0, NULL);
    const SceUID positive_joiner = sceKernelCreateThread("oracle-follow-positive-joiner",
                                                          followup_join_entry,
                                                          0x10, 0x4000, 0, NULL);
    const SceUID positive_waiting_sema = sceKernelCreateSema("oracle-follow-positive-waiting",
                                                              0, 0, 1, NULL);
    const SceUID positive_done_sema = sceKernelCreateSema("oracle-follow-positive-done",
                                                           0, 0, 1, NULL);
    s_followup_join_target = positive_target;
    s_followup_join_result = 0;
    s_followup_join_exit_mode = positive_exit_mode;
    s_followup_waiting_sema = positive_waiting_sema;
    s_followup_done_sema = positive_done_sema;
    const int positive_sema_ok = positive_waiting_sema >= 0 && positive_done_sema >= 0;
    const int positive_start = !positive_sema_ok || positive_target < 0
        ? -1 : sceKernelStartThread(positive_target, 0, NULL);
    const int positive_join_start = !positive_sema_ok || positive_joiner < 0
        ? -1 : sceKernelStartThread(positive_joiner, 0, NULL);
    const int positive_waiting = positive_join_start < 0
        ? positive_join_start : sceKernelWaitSema(positive_waiting_sema, 1, NULL);
    const int positive_delete = positive_waiting < 0
        ? positive_waiting : sceKernelTerminateDeleteThread(positive_target);
    const int positive_done = positive_delete < 0 || positive_joiner < 0
        ? positive_delete : sceKernelWaitSema(positive_done_sema, 1, NULL);
    const int positive_inner = s_followup_join_result;

    uint32_t positive_ref = 0;
    uint32_t positive_status = 0;
    uint32_t positive_wait_type = 0;
    uint32_t positive_wait_id = 0;
    uint32_t positive_exit_status = 0;
    const int positive_outer = positive_done < 0
        ? positive_done
        : (positive_joiner < 0 ? positive_joiner : sceKernelWaitThreadEnd(positive_joiner, NULL));
    const int positive_ref_result = positive_joiner < 0
        ? positive_joiner
        : followup_refer_status(positive_joiner, &positive_ref, &positive_status,
                                &positive_wait_type, &positive_wait_id, &positive_exit_status);
    if (positive_joiner >= 0) sceKernelDeleteThread(positive_joiner);
    if (positive_waiting_sema >= 0) sceKernelDeleteSema(positive_waiting_sema);
    if (positive_done_sema >= 0) sceKernelDeleteSema(positive_done_sema);
    s_followup_waiting_sema = -1;
    s_followup_done_sema = -1;

    /* The mask records setup, semaphore handshakes, inner results, the
       measured negative-return normalization, and status-query observations.
       The raw fields remain in the record so a new firmware/model can expose
       a divergence without losing the observed scalars. */
    *out0 = (uint32_t)(error_target >= 0 && error_start == 0) |
            ((uint32_t)(error_joiner >= 0 && error_join_start == 0) << 1) |
            ((uint32_t)(error_delete == 0) << 2) |
            ((uint32_t)((uint32_t)error_inner == 0x800201acu) << 3) |
            ((uint32_t)(error_ref_result == 0) << 4) |
            ((uint32_t)(error_status == PSP_THREAD_STOPPED) << 5) |
            ((uint32_t)(error_wait_type == 0) << 6) |
             ((uint32_t)((uint32_t)error_exit_status == expected_error_exit) << 7) |
            ((uint32_t)(positive_target >= 0 && positive_start == 0) << 8) |
            ((uint32_t)(positive_joiner >= 0 && positive_join_start == 0) << 9) |
            ((uint32_t)(positive_delete == 0) << 10) |
            ((uint32_t)((uint32_t)positive_inner == 0x800201acu) << 11) |
            ((uint32_t)(positive_ref_result == 0) << 12) |
            ((uint32_t)(positive_status == PSP_THREAD_STOPPED) << 13) |
            ((uint32_t)(positive_wait_type == 0) << 14) |
             ((uint32_t)((uint32_t)positive_exit_status == expected_positive_exit) << 15) |
            ((uint32_t)(error_waiting == 0) << 16) |
            ((uint32_t)(error_done == 0) << 17) |
            ((uint32_t)(positive_waiting == 0) << 18) |
            ((uint32_t)(positive_done == 0) << 19) |
            ((uint32_t)(explicit_exit && (uint32_t)error_outer == expected_error_exit) << 20) |
            ((uint32_t)(explicit_exit && (uint32_t)positive_outer == expected_positive_exit) << 21);
    *out1 = (uint32_t)error_inner;
    *out2 = (uint32_t)error_outer;
    *out3 = (uint32_t)error_ref;
    *out4 = error_status;
    *out5 = error_wait_type;
    *out6 = error_wait_id;
    *out7 = error_exit_status;
    *out8 = (uint32_t)positive_inner;
    *out9 = (uint32_t)positive_outer;
    *out10 = (uint32_t)positive_ref;
    *out11 = positive_status;
    *out12 = positive_wait_type;
    *out13 = positive_wait_id;
    *out14 = positive_exit_status;
    *out15 = boundary ? explicit_error : 0u;
    *out16 = boundary ? positive_exit_argument : 0u;
    return error_target >= 0 && error_start == 0 &&
           error_joiner >= 0 && error_join_start == 0 && error_delete == 0 &&
           error_waiting == 0 && error_done == 0 &&
           (uint32_t)error_inner == 0x800201acu && error_ref_result == 0 &&
           (uint32_t)error_outer == expected_error_exit && error_status == PSP_THREAD_STOPPED &&
           error_wait_type == 0 && error_wait_id == 0 &&
           error_exit_status == expected_error_exit &&
           positive_target >= 0 && positive_start == 0 &&
           positive_joiner >= 0 && positive_join_start == 0 && positive_delete == 0 &&
           positive_waiting == 0 && positive_done == 0 &&
           (uint32_t)positive_inner == 0x800201acu && positive_ref_result == 0 &&
           (uint32_t)positive_outer == expected_positive_exit && positive_status == PSP_THREAD_STOPPED &&
           positive_wait_type == 0 && positive_wait_id == 0 &&
           positive_exit_status == expected_positive_exit;
}
#endif

#if ((PSP_ORACLE_CASE >= PSP_ORACLE_CASE_DMAC_CONCURRENCY && \
      PSP_ORACLE_CASE <= PSP_ORACLE_CASE_DMAC_INVALID_TAIL_TRY_SRC) || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_INVALID_TAIL_S0) || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_SIZE_MATRIX || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_SIZE_MATRIX_CELL || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_CELLS
#define DMAC_API_MEMCPY 0u
#define DMAC_API_TRY_MEMCPY 1u
#define DMAC_MEASURED_PREFIX 0x0000c000u
#define DMAC_REFERENCE_BUSY 0x80000021u

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_CONCURRENCY || \
    (PSP_ORACLE_CASE >= PSP_ORACLE_CASE_DMAC_INVALID_TAIL_MEMCPY_DST && \
     PSP_ORACLE_CASE <= PSP_ORACLE_CASE_DMAC_INVALID_TAIL_TRY_SRC) || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_INVALID_TAIL_S0 || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_SIZE_MATRIX || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_SIZE_MATRIX_CELL || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_CELLS
static int dmac_call(uint32_t api, void *dst, const void *src, uint32_t size) {
    return api == DMAC_API_TRY_MEMCPY
        ? sceDmacTryMemcpy(dst, src, size)
        : sceDmacMemcpy(dst, src, size);
}

#if PSP_ORACLE_CASE != PSP_ORACLE_CASE_DMAC_CELLS
static uint8_t dmac_pattern(uint32_t offset) {
    return (uint8_t)(0x10u + (offset & 0x3fu));
}

/* Only the concurrency and size-matrix launches time transfers, so the helper
   is compiled for those launches alone (the invalid-tail launches never use it). */
#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_CONCURRENCY || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_SIZE_MATRIX || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_SIZE_MATRIX_CELL
static uint32_t dmac_elapsed_us(uint64_t start, uint64_t end) {
    const uint64_t elapsed = end >= start ? end - start : 0;
    return elapsed > UINT32_MAX ? UINT32_MAX : (uint32_t)elapsed;
}
#endif /* launches that time transfers (dmac_elapsed_us) */
#endif /* PSP_ORACLE_CASE != PSP_ORACLE_CASE_DMAC_CELLS (dmac_pattern) */
#endif /* launches that issue DMAC copies (dmac_call) */
#endif /* DMAC launches (DMAC_API_* and DMAC_* constants) */

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_SIZE_MATRIX || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_SIZE_MATRIX_CELL
/* Keep each transfer inside two partition-2 blocks owned by this probe.  The
   page-sized redzones also absorb cache-line rounding around the requested
   spans. */
#define DMAC_SIZE_PARTITION 2
#define DMAC_SIZE_ALIGNMENT 0x1000u
#define DMAC_SIZE_REDZONE_BYTES 0x1000u
#define DMAC_SIZE_SENTINEL 0xa5u
#define DMAC_SIZE_SRC_GUARD_BEFORE 0x96u
#define DMAC_SIZE_SRC_GUARD_AFTER 0x69u
#define DMAC_SIZE_DST_GUARD_BEFORE 0x5au
#define DMAC_SIZE_DST_GUARD_AFTER 0xc3u
#define DMAC_SIZE_TRIALS 3u
/* sysmem block type 4 (HighAligned), its address argument the alignment: (top - size)
   rounded down to it (PSP-KERNEL-PARTITION-001). Plain PSP_SMEM_High places a block at the
   free top minus its size, which under the XMB is not page aligned: the 2026-12-20 8 MiB
   launch (boot 333) got a block whose head failed the alignment check, and both cells were
   setup SKIPs with no DMA issued. PSPSDK's enum stops at PSP_SMEM_Addr. */
#define DMAC_SIZE_SMEM_HIGH_ALIGNED 4

#if defined(DMAC_SIZE_REQUEST)
/* A single-size launch also takes 2, 4 or 8 MiB (#303's large transfers): the
   maintainer's 2026-12-01 safety plan allows copies of 1 to 8 MiB with both
   spans in partition-2 blocks this probe owns. The full matrix stays as it is. */
#if DMAC_SIZE_REQUEST != 0x0000bfffu && DMAC_SIZE_REQUEST != 0x0000c000u && \
    DMAC_SIZE_REQUEST != 0x0000c001u && DMAC_SIZE_REQUEST != 0x0000d000u && \
    DMAC_SIZE_REQUEST != 0x0000f000u && DMAC_SIZE_REQUEST != 0x0000ffffu && \
    DMAC_SIZE_REQUEST != 0x00010000u && DMAC_SIZE_REQUEST != 0x00100000u && \
    DMAC_SIZE_REQUEST != 0x00200000u && DMAC_SIZE_REQUEST != 0x00400000u && \
    DMAC_SIZE_REQUEST != 0x00800000u
#error DMAC_SIZE_REQUEST must be one of the supported matrix sizes
#endif
static const uint32_t dmac_size_requests[] = { DMAC_SIZE_REQUEST };
#else
static const uint32_t dmac_size_requests[] = {
    0x0000bfffu, 0x0000c000u, 0x0000c001u, 0x0000d000u,
    0x0000f000u, 0x0000ffffu, 0x00010000u, 0x00100000u,
};
#endif

struct dmac_size_buffer {
    SceUID block_uid;
    uint8_t *head;
    uint8_t *data;
    uint32_t allocation_bytes;
};

/* The copied pattern: bytes 0x10..0x4f (never a sentinel or guard byte). Byte
   k of each 4-byte word holds 6-bit field k of the word's index, so every word
   of a span up to 64 MiB is unique and a word copied to any other place reads
   as wrong (a 64-byte cycle could not tell at #303's sizes). */
static uint8_t dmac_size_pattern(uint32_t offset) {
    return dmac_pattern((offset >> 2) >> (6u * (offset & 3u)));
}

static void dmac_size_cache_sync(void *address, uint32_t size) {
    sceKernelDcacheWritebackRange(address, size);
    sceKernelDcacheInvalidateRange(address, size);
}

static int dmac_size_allocation_bytes(uint32_t requested, uint32_t *allocation_bytes) {
    const uint32_t overhead = 2u * DMAC_SIZE_REDZONE_BYTES;
    if (requested > UINT32_MAX - overhead - (DMAC_SIZE_ALIGNMENT - 1u)) return 0;
    const uint32_t total = requested + overhead;
    *allocation_bytes =
        (total + DMAC_SIZE_ALIGNMENT - 1u) & ~(DMAC_SIZE_ALIGNMENT - 1u);
    return *allocation_bytes >= total;
}

static int dmac_size_allocate_buffer(struct dmac_size_buffer *buffer,
                                     const char *name, uint32_t requested,
                                     uint32_t *failure) {
    uint32_t allocation_bytes = 0;
    buffer->block_uid = -1;
    buffer->head = NULL;
    buffer->data = NULL;
    buffer->allocation_bytes = 0;
    if (!dmac_size_allocation_bytes(requested, &allocation_bytes)) {
        *failure = UINT32_MAX;
        return 0;
    }

    const SceUID block_uid = sceKernelAllocPartitionMemory(
        DMAC_SIZE_PARTITION, name, DMAC_SIZE_SMEM_HIGH_ALIGNED, allocation_bytes,
        (void *)(uintptr_t)DMAC_SIZE_ALIGNMENT);
    if (block_uid < 0) {
        *failure = (uint32_t)block_uid;
        return 0;
    }
    uint8_t *const head = (uint8_t *)sceKernelGetBlockHeadAddr(block_uid);
    const uintptr_t address = (uintptr_t)head;
    if (!head || address > UINTPTR_MAX - (uintptr_t)allocation_bytes ||
        (address & (DMAC_SIZE_ALIGNMENT - 1u)) != 0u) {
        sceKernelFreePartitionMemory(block_uid);
        *failure = 0;
        return 0;
    }

    buffer->block_uid = block_uid;
    buffer->head = head;
    buffer->data = head + DMAC_SIZE_REDZONE_BYTES;
    buffer->allocation_bytes = allocation_bytes;
    if (((uintptr_t)buffer->data & (DMAC_SIZE_ALIGNMENT - 1u)) != 0u) {
        sceKernelFreePartitionMemory(block_uid);
        buffer->block_uid = -1;
        buffer->head = NULL;
        buffer->data = NULL;
        buffer->allocation_bytes = 0;
        *failure = 0;
        return 0;
    }
    *failure = 0;
    return 1;
}

static void dmac_size_release_buffer(struct dmac_size_buffer *buffer) {
    if (buffer->block_uid >= 0) {
        sceKernelFreePartitionMemory(buffer->block_uid);
        buffer->block_uid = -1;
    }
}

static int dmac_size_spans_overlap(const struct dmac_size_buffer *left,
                                   const struct dmac_size_buffer *right) {
    const uintptr_t left_begin = (uintptr_t)left->head;
    const uintptr_t right_begin = (uintptr_t)right->head;
    if (left_begin > UINTPTR_MAX - (uintptr_t)left->allocation_bytes ||
        right_begin > UINTPTR_MAX - (uintptr_t)right->allocation_bytes) return 1;
    const uintptr_t left_end = left_begin + left->allocation_bytes;
    const uintptr_t right_end = right_begin + right->allocation_bytes;
    return left_begin < right_end && right_begin < left_end;
}

static void dmac_size_reset_source(struct dmac_size_buffer *source,
                                   uint32_t requested) {
    memset(source->head, DMAC_SIZE_SRC_GUARD_BEFORE, DMAC_SIZE_REDZONE_BYTES);
    for (uint32_t offset = 0; offset < requested; ++offset) {
        source->data[offset] = dmac_size_pattern(offset);
    }
    memset(source->data + requested, DMAC_SIZE_SRC_GUARD_AFTER,
           source->allocation_bytes - DMAC_SIZE_REDZONE_BYTES - requested);
}

static void dmac_size_reset_destination(struct dmac_size_buffer *destination,
                                        uint32_t requested) {
    memset(destination->head, DMAC_SIZE_DST_GUARD_BEFORE,
           DMAC_SIZE_REDZONE_BYTES);
    memset(destination->data, DMAC_SIZE_SENTINEL, requested);
    memset(destination->data + requested, DMAC_SIZE_DST_GUARD_AFTER,
           destination->allocation_bytes - DMAC_SIZE_REDZONE_BYTES - requested);
}

static uint32_t dmac_size_prefix(const uint8_t *destination, uint32_t requested) {
    uint32_t offset = 0;
    while (offset < requested && destination[offset] == dmac_size_pattern(offset)) ++offset;
    return offset;
}

static uint32_t dmac_size_non_sentinel(const uint8_t *destination,
                                       uint32_t offset, uint32_t requested) {
    uint32_t count = 0;
    while (offset < requested) {
        if (destination[offset] != DMAC_SIZE_SENTINEL) ++count;
        ++offset;
    }
    return count;
}

static uint32_t dmac_size_source_mutations(const struct dmac_size_buffer *source,
                                           uint32_t requested) {
    uint32_t count = 0;
    for (uint32_t offset = 0; offset < requested; ++offset) {
        if (source->data[offset] != dmac_size_pattern(offset)) ++count;
    }
    return count;
}

static uint32_t dmac_size_guard_mutations(const struct dmac_size_buffer *buffer,
                                          uint32_t requested,
                                          uint8_t guard_before,
                                          uint8_t guard_after,
                                          uint32_t *post_mutations) {
    uint32_t before_count = 0;
    uint32_t after_count = 0;
    for (uint32_t offset = 0; offset < DMAC_SIZE_REDZONE_BYTES; ++offset) {
        if (buffer->head[offset] != guard_before) ++before_count;
    }
    const uint32_t post_start = DMAC_SIZE_REDZONE_BYTES + requested;
    for (uint32_t offset = post_start; offset < buffer->allocation_bytes; ++offset) {
        if (buffer->head[offset] != guard_after) ++after_count;
    }
    *post_mutations = after_count;
    return before_count + after_count;
}

static void dmac_size_emit_setup_skip(int emulated, uint32_t requested,
                                      uint32_t api, uint32_t failure) {
    char case_id[64];
    snprintf(case_id, sizeof(case_id), "size-matrix-%s-0x%08x",
             api == DMAC_API_TRY_MEMCPY ? "try" : "memcpy",
             (unsigned int)requested);
    const uint32_t out[] = {
        requested, 0u, 0u, 0u, 0u, api, 0u, 1u, 0u, 0u, 0u,
        DMAC_SIZE_ALIGNMENT, 0u, DMAC_SIZE_PARTITION, DMAC_SIZE_REDZONE_BYTES,
        0u, 0u, 0u, 0u,
    };
    emit_record_extended(emulated, "PSP-DMAC-001", case_id, "SKIP", failure,
                         out, sizeof(out) / sizeof(out[0]));
}

static void run_dmac_size_matrix(int emulated) {
    const uint32_t api_count = 2u;
    const uint32_t request_count =
        (uint32_t)(sizeof(dmac_size_requests) / sizeof(dmac_size_requests[0]));
    for (uint32_t i = 0; i < request_count; ++i) {
        const uint32_t requested = dmac_size_requests[i];
        struct dmac_size_buffer source_buffer = { -1, NULL, NULL, 0u };
        struct dmac_size_buffer destination_buffer = { -1, NULL, NULL, 0u };
        uint32_t setup_failure = 0;
        if (!dmac_size_allocate_buffer(&source_buffer, "oracle-dmac-size-src",
                                       requested, &setup_failure)) {
            dmac_size_emit_setup_skip(emulated, requested, DMAC_API_MEMCPY,
                                      setup_failure);
            dmac_size_emit_setup_skip(emulated, requested,
                                      DMAC_API_TRY_MEMCPY, setup_failure);
            continue;
        }
        if (!dmac_size_allocate_buffer(&destination_buffer, "oracle-dmac-size-dst",
                                       requested, &setup_failure)) {
            dmac_size_release_buffer(&source_buffer);
            dmac_size_emit_setup_skip(emulated, requested, DMAC_API_MEMCPY,
                                      setup_failure);
            dmac_size_emit_setup_skip(emulated, requested,
                                      DMAC_API_TRY_MEMCPY, setup_failure);
            continue;
        }
        if (dmac_size_spans_overlap(&source_buffer, &destination_buffer)) {
            dmac_size_release_buffer(&destination_buffer);
            dmac_size_release_buffer(&source_buffer);
            dmac_size_emit_setup_skip(emulated, requested, DMAC_API_MEMCPY,
                                      UINT32_MAX);
            dmac_size_emit_setup_skip(emulated, requested,
                                      DMAC_API_TRY_MEMCPY, UINT32_MAX);
            continue;
        }

        const uint32_t source_block_uid = (uint32_t)source_buffer.block_uid;
        const uint32_t destination_block_uid = (uint32_t)destination_buffer.block_uid;
        for (uint32_t api = 0; api < api_count; ++api) {
            uint32_t failed_trials = 0;
            uint32_t max_prefix = 0;
            uint32_t max_stray = 0;
            uint32_t max_source_mutations = 0;
            uint32_t max_source_guard_mutations = 0;
            uint32_t max_destination_post_guard_mutations = 0;
            uint32_t max_destination_pre_guard_mutations = 0;
            uint32_t max_elapsed_us = 0;
            uint32_t last_result = 0;
            for (uint32_t trial = 0; trial < DMAC_SIZE_TRIALS; ++trial) {
                dmac_size_reset_source(&source_buffer, requested);
                dmac_size_reset_destination(&destination_buffer, requested);
                dmac_size_cache_sync(source_buffer.head,
                                     source_buffer.allocation_bytes);
                dmac_size_cache_sync(destination_buffer.head,
                                     destination_buffer.allocation_bytes);
                const uint64_t start_us = sceKernelGetSystemTimeWide();
                last_result = (uint32_t)dmac_call(
                    api, destination_buffer.data, source_buffer.data, requested);
                const uint64_t end_us = sceKernelGetSystemTimeWide();
                sceKernelDcacheInvalidateRange(destination_buffer.head,
                                               destination_buffer.allocation_bytes);
                sceKernelDcacheInvalidateRange(source_buffer.head,
                                               source_buffer.allocation_bytes);

                const uint32_t prefix = dmac_size_prefix(destination_buffer.data,
                                                         requested);
                const uint32_t stray = dmac_size_non_sentinel(
                    destination_buffer.data, prefix, requested);
                const uint32_t source_mutations = dmac_size_source_mutations(
                    &source_buffer, requested);
                uint32_t source_post_guard_mutations = 0;
                const uint32_t source_guard_mutations = dmac_size_guard_mutations(
                    &source_buffer, requested, DMAC_SIZE_SRC_GUARD_BEFORE,
                    DMAC_SIZE_SRC_GUARD_AFTER, &source_post_guard_mutations);
                uint32_t destination_post_guard_mutations = 0;
                const uint32_t destination_guard_mutations =
                    dmac_size_guard_mutations(&destination_buffer, requested,
                                              DMAC_SIZE_DST_GUARD_BEFORE,
                                              DMAC_SIZE_DST_GUARD_AFTER,
                                              &destination_post_guard_mutations);
                const uint32_t destination_pre_guard_mutations =
                    destination_guard_mutations - destination_post_guard_mutations;
                const uint32_t elapsed_us = dmac_elapsed_us(start_us, end_us);
                if (prefix > max_prefix) max_prefix = prefix;
                if (stray > max_stray) max_stray = stray;
                if (source_mutations > max_source_mutations) {
                    max_source_mutations = source_mutations;
                }
                if (source_guard_mutations > max_source_guard_mutations) {
                    max_source_guard_mutations = source_guard_mutations;
                }
                if (destination_post_guard_mutations >
                    max_destination_post_guard_mutations) {
                    max_destination_post_guard_mutations =
                        destination_post_guard_mutations;
                }
                if (destination_pre_guard_mutations >
                    max_destination_pre_guard_mutations) {
                    max_destination_pre_guard_mutations =
                        destination_pre_guard_mutations;
                }
                if (elapsed_us > max_elapsed_us) max_elapsed_us = elapsed_us;
                if (last_result != 0u || prefix != requested || stray != 0u ||
                    source_mutations != 0u || source_guard_mutations != 0u ||
                    destination_pre_guard_mutations != 0u ||
                    destination_post_guard_mutations != 0u) {
                    ++failed_trials;
                }
            }
            char case_id[64];
            snprintf(case_id, sizeof(case_id), "size-matrix-%s-0x%08x",
                     api == DMAC_API_TRY_MEMCPY ? "try" : "memcpy",
                     (unsigned int)requested);
            const uint32_t out[] = {
                requested,
                max_prefix,
                max_stray,
                max_source_mutations == 0u ? 1u : 0u,
                max_elapsed_us,
                api,
                DMAC_SIZE_TRIALS,
                failed_trials,
                max_source_guard_mutations,
                max_destination_post_guard_mutations,
                max_destination_pre_guard_mutations,
                DMAC_SIZE_ALIGNMENT,
                source_buffer.allocation_bytes,
                DMAC_SIZE_PARTITION,
                DMAC_SIZE_REDZONE_BYTES,
                (uint32_t)(uintptr_t)source_buffer.data,
                (uint32_t)(uintptr_t)destination_buffer.data,
                source_block_uid,
                destination_block_uid,
            };
            emit_record_extended(emulated, "PSP-DMAC-001", case_id,
                                 failed_trials == 0u ? "PASS" : "FAIL",
                                 last_result, out, sizeof(out) / sizeof(out[0]));
        }
        dmac_size_release_buffer(&destination_buffer);
        dmac_size_release_buffer(&source_buffer);
    }
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_CONCURRENCY
#define DMAC_CONCURRENCY_BYTES 0x00100000u
#define DMAC_CONCURRENCY_TRIALS 64u
#define DMAC_FIRST_PRIORITY 0x10u
#define DMAC_DEST_SENTINEL 0xa5u
#define DMAC_CONCURRENCY_DST ((uint8_t *)0x04000000u)
#define DMAC_CONCURRENCY_SRC ((uint8_t *)0x04100000u)

static volatile uint32_t s_dmac_first_api;
static volatile uint32_t s_dmac_first_entered;
static volatile uint32_t s_dmac_first_returned;
static volatile uint32_t s_dmac_first_result;
static volatile uint64_t s_dmac_first_enter_us;
static volatile uint64_t s_dmac_first_exit_us;

static int dmac_first_thread(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    s_dmac_first_enter_us = sceKernelGetSystemTimeWide();
    s_dmac_first_entered = 1;
    s_dmac_first_result = (uint32_t)dmac_call(
        s_dmac_first_api, DMAC_CONCURRENCY_DST,
        DMAC_CONCURRENCY_SRC, DMAC_CONCURRENCY_BYTES);
    s_dmac_first_exit_us = sceKernelGetSystemTimeWide();
    s_dmac_first_returned = 1;
    return 0;
}

static uint32_t dmac_contiguous_prefix(void) {
    uint32_t offset = 0;
    while (offset < DMAC_CONCURRENCY_BYTES &&
           DMAC_CONCURRENCY_DST[offset] == dmac_pattern(offset)) {
        ++offset;
    }
    return offset;
}

static uint32_t dmac_non_sentinel_after(uint32_t offset) {
    uint32_t count = 0;
    while (offset < DMAC_CONCURRENCY_BYTES) {
        if (DMAC_CONCURRENCY_DST[offset] != DMAC_DEST_SENTINEL) ++count;
        ++offset;
    }
    return count;
}

static void run_dmac_concurrency_combo(int emulated, uint32_t first_api,
                                       uint32_t second_api,
                                       const char *case_id) {
    uint32_t attempted = 0;
    uint32_t first_entered_count = 0;
    uint32_t first_returned_count = 0;
    uint32_t start_window_count = 0;
    uint32_t timeline_overlap_count = 0;
    uint32_t first_zero_count = 0;
    uint32_t first_other_count = 0;
    uint32_t second_busy_count = 0;
    uint32_t second_zero_count = 0;
    uint32_t second_other_count = 0;
    uint32_t busy_while_first_pending_count = 0;
    uint32_t busy_after_first_return_count = 0;
    uint32_t prefix_min = UINT32_MAX;
    uint32_t prefix_max = 0;
    uint32_t prefix_c000_count = 0;
    uint32_t stray_mutation_count = 0;
    uint32_t first_min_us = UINT32_MAX;
    uint32_t first_max_us = 0;
    uint32_t second_min_us = UINT32_MAX;
    uint32_t second_max_us = 0;
    uint32_t last_first_result = 0;
    uint32_t last_second_result = 0;
    uint32_t setup_error = 0;

    for (uint32_t offset = 0; offset < DMAC_CONCURRENCY_BYTES; ++offset) {
        DMAC_CONCURRENCY_SRC[offset] = dmac_pattern(offset);
    }
    sceKernelDcacheWritebackInvalidateRange(
        DMAC_CONCURRENCY_SRC, DMAC_CONCURRENCY_BYTES);

    for (uint32_t trial = 0; trial < DMAC_CONCURRENCY_TRIALS; ++trial) {
        memset(DMAC_CONCURRENCY_DST, DMAC_DEST_SENTINEL,
               DMAC_CONCURRENCY_BYTES);
        sceKernelDcacheWritebackInvalidateRange(
            DMAC_CONCURRENCY_DST, DMAC_CONCURRENCY_BYTES);

        s_dmac_first_api = first_api;
        s_dmac_first_entered = 0;
        s_dmac_first_returned = 0;
        s_dmac_first_result = 0;
        s_dmac_first_enter_us = 0;
        s_dmac_first_exit_us = 0;

        const SceUID thread = sceKernelCreateThread(
            "oracle-dmac-first", dmac_first_thread, DMAC_FIRST_PRIORITY,
            0x2000, 0, NULL);
        if (thread < 0) {
            setup_error = (uint32_t)thread;
            break;
        }
        const int start_result = sceKernelStartThread(thread, 0, NULL);
        if (start_result < 0) {
            setup_error = (uint32_t)start_result;
            sceKernelDeleteThread(thread);
            break;
        }

        /* A high-priority first caller can return control here only if the
           syscall blocks/yields or has already returned.  Record that state;
           do not infer an in-flight DMA solely from thread scheduling. */
        const uint32_t entered_before_second = s_dmac_first_entered;
        const uint32_t returned_before_second = s_dmac_first_returned;
        if (entered_before_second) ++first_entered_count;
        if (returned_before_second) ++first_returned_count;
        if (entered_before_second && !returned_before_second) {
            ++start_window_count;
        }

        const uint64_t second_enter_us = sceKernelGetSystemTimeWide();
        const uint32_t second_result = (uint32_t)dmac_call(
            second_api, DMAC_CONCURRENCY_DST,
            DMAC_CONCURRENCY_SRC, DMAC_CONCURRENCY_BYTES);
        const uint64_t second_exit_us = sceKernelGetSystemTimeWide();
        (void)sceKernelWaitThreadEnd(thread, NULL);
        sceKernelDeleteThread(thread);
        ++attempted;

        const uint32_t first_result = s_dmac_first_result;
        const uint32_t first_us = dmac_elapsed_us(
            s_dmac_first_enter_us, s_dmac_first_exit_us);
        const uint32_t second_us = dmac_elapsed_us(
            second_enter_us, second_exit_us);
        if (second_enter_us < s_dmac_first_exit_us) ++timeline_overlap_count;
        if (first_result == 0) ++first_zero_count; else ++first_other_count;
        if (second_result == DMAC_REFERENCE_BUSY) {
            ++second_busy_count;
            if (entered_before_second && !returned_before_second) {
                ++busy_while_first_pending_count;
            }
            if (returned_before_second) {
                ++busy_after_first_return_count;
            }
        } else if (second_result == 0) {
            ++second_zero_count;
        } else {
            ++second_other_count;
        }
        if (first_us < first_min_us) first_min_us = first_us;
        if (first_us > first_max_us) first_max_us = first_us;
        if (second_us < second_min_us) second_min_us = second_us;
        if (second_us > second_max_us) second_max_us = second_us;
        last_first_result = first_result;
        last_second_result = second_result;

        sceKernelDcacheInvalidateRange(
            DMAC_CONCURRENCY_DST, DMAC_CONCURRENCY_BYTES);
        const uint32_t prefix = dmac_contiguous_prefix();
        if (prefix < prefix_min) prefix_min = prefix;
        if (prefix > prefix_max) prefix_max = prefix;
        if (prefix == DMAC_MEASURED_PREFIX) ++prefix_c000_count;
        if (dmac_non_sentinel_after(prefix) != 0) ++stray_mutation_count;
    }

    if (attempted == 0) {
        prefix_min = 0;
        first_min_us = 0;
        second_min_us = 0;
    }
    const uint32_t out[] = {
        attempted,
        first_api,
        second_api,
        first_entered_count,
        first_returned_count,
        start_window_count,
        timeline_overlap_count,
        first_zero_count,
        first_other_count,
        second_busy_count,
        second_zero_count,
        second_other_count,
        busy_while_first_pending_count,
        busy_after_first_return_count,
        prefix_min,
        prefix_max,
        prefix_c000_count,
        stray_mutation_count,
        first_min_us,
        first_max_us,
        second_min_us,
        second_max_us,
        DMAC_FIRST_PRIORITY,
        last_first_result,
    };
    emit_record_extended(emulated, "PSP-DMAC-001", case_id,
                         setup_error ? "ERROR" : "PASS",
                         setup_error ? setup_error : last_second_result,
                         out, sizeof(out) / sizeof(out[0]));
}

static void run_dmac_concurrency(int emulated) {
    /* This reproduces the scheduling shape in PSPAutotests' public DMAC test,
       then adds a Try/Try control and a normal-call second caller.  The joint
       scalar state distinguishes BUSY while the first caller remains pending
       from BUSY after that syscall returned. Zero BUSY returns without a
       first-caller window are merely "not measurable with this probe." */
    run_dmac_concurrency_combo(emulated, DMAC_API_MEMCPY,
                               DMAC_API_TRY_MEMCPY,
                               "concurrent-memcpy-try");
    run_dmac_concurrency_combo(emulated, DMAC_API_TRY_MEMCPY,
                               DMAC_API_TRY_MEMCPY,
                               "concurrent-try-try");
    run_dmac_concurrency_combo(emulated, DMAC_API_TRY_MEMCPY,
                               DMAC_API_MEMCPY,
                               "concurrent-try-memcpy");
}
#endif

#if PSP_ORACLE_CASE >= PSP_ORACLE_CASE_DMAC_INVALID_TAIL_MEMCPY_DST && \
    (PSP_ORACLE_CASE <= PSP_ORACLE_CASE_DMAC_INVALID_TAIL_TRY_SRC || \
     PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_INVALID_TAIL_S0)

#define DMAC_INVALID_PARTITION 2
#define DMAC_INVALID_PAYLOAD_OFFSET DMAC_INVALID_PRE_GUARD_BYTES
#define DMAC_INVALID_POST_OFFSET \
    (DMAC_INVALID_PAYLOAD_OFFSET + DMAC_INVALID_PAYLOAD_BYTES)
#define DMAC_INVALID_OVERFLOW_OFFSET \
    (DMAC_INVALID_POST_OFFSET + DMAC_INVALID_POST_GUARD_BYTES)
#define DMAC_INVALID_TAIL_OFFSET \
    (DMAC_INVALID_OVERFLOW_OFFSET + DMAC_INVALID_OVERFLOW_BAND_BYTES)
/* The ownership proof is the block, its page geometry and a refused page at its end: a
 * Tier B request runs from the payload towards the end and a Tier S request moves nothing,
 * so the end is the only boundary a cell can cross. The block sits High in partition 2,
 * where the page below it is ordinary allocatable user memory, so a begin-side refusal
 * can never hold there (2026-11-02, setup_mask 0x7) and is not part of the proof. */
#define DMAC_INVALID_SETUP_MASK 0x07u
#define DMAC_INVALID_SETUP_BLOCK 0x01u
#define DMAC_INVALID_SETUP_GEOMETRY 0x02u
#define DMAC_INVALID_SETUP_END_NEIGHBOR 0x04u
#define DMAC_INVALID_NEIGHBOR_BYTES 0x1000u
/* sysmem block type 4 (HighAligned, uofw sysmem): the highest free address aligned to the
 * power of two passed as the address argument. PSPSDK's enum stops at PSP_SMEM_Addr. Plain
 * PSP_SMEM_High gave a page-aligned block in the standalone-PSPLink context (2026-11-02) but
 * not under the XMB, where the top of partition 2 is partly allocated (2026-11-03, setup_mask
 * 0x1). The free gap left above an aligned block is under one page, so the end-neighbour
 * refusal still holds. */
#define DMAC_INVALID_SMEM_HIGH_ALIGNED 4

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_INVALID_TAIL_MEMCPY_DST
#define DMAC_INVALID_API DMAC_API_MEMCPY
#define DMAC_INVALID_API_NAME "memcpy"
#define DMAC_INVALID_ENDPOINT "dst"
#define DMAC_INVALID_B_CELL "b1"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_INVALID_TAIL_MEMCPY_SRC
#define DMAC_INVALID_API DMAC_API_MEMCPY
#define DMAC_INVALID_API_NAME "memcpy"
#define DMAC_INVALID_ENDPOINT "src"
#define DMAC_INVALID_B_CELL "b2"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_INVALID_TAIL_TRY_DST
#define DMAC_INVALID_API DMAC_API_TRY_MEMCPY
#define DMAC_INVALID_API_NAME "try"
#define DMAC_INVALID_ENDPOINT "dst"
#define DMAC_INVALID_B_CELL "b3"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_INVALID_TAIL_TRY_SRC
#define DMAC_INVALID_API DMAC_API_TRY_MEMCPY
#define DMAC_INVALID_API_NAME "try"
#define DMAC_INVALID_ENDPOINT "src"
#define DMAC_INVALID_B_CELL "b4"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_INVALID_TAIL_S0
#define DMAC_INVALID_API DMAC_API_MEMCPY
#define DMAC_INVALID_API_NAME "memcpy"
#define DMAC_INVALID_ENDPOINT "dst"
#define DMAC_INVALID_B_CELL "b1"
#endif

static uint8_t s_dmac_invalid_io[DMAC_INVALID_MAX_REQUEST]
    __attribute__((aligned(64)));

static void dmac_cell_cache_before(void *ptr, uint32_t size) {
    sceKernelDcacheWritebackInvalidateRange(ptr, size);
}

static void dmac_cell_cache_after(void *ptr, uint32_t size) {
    sceKernelDcacheInvalidateRange(ptr, size);
}

static void dmac_invalid_fill_scratch(uint8_t *head) {
    memset(head, DMAC_INVALID_PRE_GUARD_FILL, DMAC_INVALID_PRE_GUARD_BYTES);
    memset(head + DMAC_INVALID_PAYLOAD_OFFSET, DMAC_INVALID_PAYLOAD_FILL,
           DMAC_INVALID_PAYLOAD_BYTES);
    memset(head + DMAC_INVALID_POST_OFFSET, DMAC_INVALID_POST_GUARD_FILL,
           DMAC_INVALID_POST_GUARD_BYTES);
    memset(head + DMAC_INVALID_OVERFLOW_OFFSET,
           DMAC_INVALID_OVERFLOW_BAND_FILL,
           DMAC_INVALID_OVERFLOW_BAND_BYTES);
    memset(head + DMAC_INVALID_TAIL_OFFSET, DMAC_INVALID_TAIL_GUARD_FILL,
           DMAC_INVALID_TAIL_GUARD_BYTES);
}

static uint32_t dmac_invalid_region_mutations(const uint8_t *bytes,
                                              uint32_t offset,
                                              uint32_t size,
                                              uint8_t expected) {
    uint32_t mutations = 0;
    for (uint32_t index = 0; index < size; ++index) {
        if (bytes[offset + index] != expected) ++mutations;
    }
    return mutations;
}

static uint8_t dmac_invalid_expected_source_byte(uint32_t offset) {
    if (offset < DMAC_INVALID_PAYLOAD_BYTES + DMAC_INVALID_POST_GUARD_BYTES) {
        return DMAC_INVALID_PAYLOAD_FILL;
    }
    return DMAC_INVALID_OVERFLOW_BAND_FILL;
}

static void dmac_invalid_fill_io_source(uint32_t size) {
    for (uint32_t index = 0; index < size; ++index) {
        s_dmac_invalid_io[index] = dmac_pattern(index);
    }
}

static uint32_t dmac_invalid_io_source_intact(uint32_t size) {
    for (uint32_t index = 0; index < size; ++index) {
        if (s_dmac_invalid_io[index] != dmac_pattern(index)) return 0u;
    }
    return 1u;
}

static void dmac_invalid_emit_record(int emulated, const char *case_id,
                                     const char *status, uint32_t rc,
                                     uint32_t prefix, uint32_t matches,
                                     uint32_t guards_outside,
                                     uint32_t post_guard,
                                     uint32_t overflow_band,
                                     uint32_t source_intact,
                                     uint32_t setup_mask, uint32_t delta,
                                     const char *api, const char *endpoint,
                                     uint32_t cache_discipline,
                                     const char *tier, uint32_t executed,
                                     uint32_t payload_mutations,
                                     uint32_t source_addr,
                                     uint32_t destination_addr) {
    char line[768];
    snprintf(line, sizeof(line),
             "NAKAGAWA_PSP_TEST schema=1 test_id=PSP-DMAC-001 "
             "case_id=%s status=%s result=0x%08x rc=0x%08x "
             "P=0x%08x matches=0x%08x guards_outside=0x%08x "
             "post_guard=0x%08x overflow_band=0x%08x "
             "source_intact=0x%08x setup_mask=0x%08x K=0x%08x "
             "delta=0x%08x api=%s endpoint=%s cache_discipline=0x%08x "
             "tier=%s executed=0x%08x payload_mutations=0x%08x "
             "source_addr=0x%08x destination_addr=0x%08x\n",
             case_id, status, (unsigned int)rc, (unsigned int)rc,
             (unsigned int)prefix, (unsigned int)matches,
             (unsigned int)guards_outside, (unsigned int)post_guard,
             (unsigned int)overflow_band, (unsigned int)source_intact,
             (unsigned int)setup_mask, (unsigned int)DMAC_INVALID_PAYLOAD_BYTES,
             (unsigned int)delta, api, endpoint,
             (unsigned int)cache_discipline, tier, (unsigned int)executed,
             (unsigned int)payload_mutations, (unsigned int)source_addr,
             (unsigned int)destination_addr);
    probe_emit_durable(emulated, line, strlen(line));
}

static int dmac_invalid_probe_neighbor(const char *name, uint8_t *address) {
    const SceUID neighbor = sceKernelAllocPartitionMemory(
        DMAC_INVALID_PARTITION, name, PSP_SMEM_Addr,
        DMAC_INVALID_NEIGHBOR_BYTES, address);
    if (neighbor < 0) return 1;
    sceKernelFreePartitionMemory(neighbor);
    return 0;
}

static int dmac_invalid_acquire(uint32_t *setup_mask, uint32_t *setup_error,
                                SceUID *block_uid, uint8_t **block_head) {
    *setup_mask = 0;
    *setup_error = 0;
    *block_uid = sceKernelAllocPartitionMemory(
        DMAC_INVALID_PARTITION, "oracle-dmac-scratch",
        DMAC_INVALID_SMEM_HIGH_ALIGNED, DMAC_INVALID_SCRATCH_BYTES,
        (void *)(uintptr_t)DMAC_INVALID_NEIGHBOR_BYTES);
    if (*block_uid < 0) {
        *setup_error = (uint32_t)*block_uid;
        return 0;
    }
    *setup_mask |= DMAC_INVALID_SETUP_BLOCK;
    *block_head = (uint8_t *)sceKernelGetBlockHeadAddr(*block_uid);
    if (!*block_head || ((uintptr_t)*block_head & 0xfffu) != 0u ||
        (uintptr_t)*block_head > UINTPTR_MAX - DMAC_INVALID_SCRATCH_BYTES -
            DMAC_INVALID_NEIGHBOR_BYTES) {
        *setup_error = 1u;
        sceKernelFreePartitionMemory(*block_uid);
        *block_uid = -1;
        return 0;
    }
    *setup_mask |= DMAC_INVALID_SETUP_GEOMETRY;

    uint8_t *const block_end = *block_head + DMAC_INVALID_SCRATCH_BYTES;
    if (!dmac_invalid_probe_neighbor("oracle-dmac-neighbor-end", block_end)) {
        *setup_error = 1u;
        sceKernelFreePartitionMemory(*block_uid);
        *block_uid = -1;
        return 0;
    }
    *setup_mask |= DMAC_INVALID_SETUP_END_NEIGHBOR;
    return 1;
}

static void dmac_invalid_emit_skips(int emulated, uint32_t setup_mask,
                                    uint32_t setup_error) {
    static const char *const shapes[] = {"a", "b", "c", "d"};
    if (PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_INVALID_TAIL_S0) {
        for (uint32_t api = 0; api < 2u; ++api) {
            const char *const api_name = api == 0u ? "memcpy" : "try";
            for (uint32_t shape = 0; shape < 4u; ++shape) {
                char case_id[48];
                snprintf(case_id, sizeof(case_id), "invalid-tail-s0-%s-%s",
                         shapes[shape], api_name);
                dmac_invalid_emit_record(
                    emulated, case_id, "SKIP", setup_error, 0u, 0u,
                    0u, 0u, 0u, 0u, setup_mask, 0u, api_name,
                    shape == 0u || shape == 3u ? "dst" :
                        (shape == 1u ? "src" : "both"),
                    0u, "S", 0u, 0u, 0u, 0u);
            }
        }
        return;
    }
    static const uint32_t deltas[] = {1u, 4u, 0x1000u, 0x2000u};
    for (uint32_t index = 0; index < sizeof(deltas) / sizeof(deltas[0]); ++index) {
        char case_id[48];
        snprintf(case_id, sizeof(case_id), "invalid-tail-%s-delta-%04x",
                 DMAC_INVALID_B_CELL, (unsigned int)deltas[index]);
        dmac_invalid_emit_record(emulated, case_id, "SKIP", setup_error,
                                 0u, 0u, 0u, 0u, 0u, 0u, setup_mask,
                                 deltas[index], DMAC_INVALID_API_NAME,
                                 DMAC_INVALID_ENDPOINT, 0u, "B", 0u, 0u,
                                 0u, 0u);
    }
}

static void run_dmac_invalid_tier_s(int emulated, uint8_t *block_head,
                                    uint32_t setup_mask) {
    static const char *const shapes[] = {"a", "b", "c", "d"};
    for (uint32_t api = 0; api < 2u; ++api) {
        const char *const api_name = api == 0u ? "memcpy" : "try";
        for (uint32_t shape = 0; shape < 4u; ++shape) {
            uint8_t *const payload = block_head + DMAC_INVALID_PAYLOAD_OFFSET;
            void *dst = payload;
            const void *src = s_dmac_invalid_io;
            const char *const endpoint = shape == 0u || shape == 3u ? "dst" :
                (shape == 1u ? "src" : "both");
            if (shape == 0u) dst = NULL;
            if (shape == 1u) src = NULL;
            if (shape == 3u) dst = (void *)(uintptr_t)UINT32_MAX;

            dmac_invalid_fill_scratch(block_head);
            dmac_invalid_fill_io_source(DMAC_INVALID_MAX_REQUEST);
            dmac_cell_cache_before(block_head, DMAC_INVALID_SCRATCH_BYTES);
            dmac_cell_cache_before(s_dmac_invalid_io, DMAC_INVALID_MAX_REQUEST);
            const int rc = dmac_call(api, dst, src, 0u);
            dmac_cell_cache_after(block_head, DMAC_INVALID_SCRATCH_BYTES);
            dmac_cell_cache_after(s_dmac_invalid_io, DMAC_INVALID_MAX_REQUEST);

            const uint32_t guards_outside =
                dmac_invalid_region_mutations(
                    block_head, 0u, DMAC_INVALID_PRE_GUARD_BYTES,
                    DMAC_INVALID_PRE_GUARD_FILL) +
                dmac_invalid_region_mutations(
                    block_head, DMAC_INVALID_TAIL_OFFSET,
                    DMAC_INVALID_TAIL_GUARD_BYTES,
                    DMAC_INVALID_TAIL_GUARD_FILL);
            const uint32_t post_guard = dmac_invalid_region_mutations(
                block_head, DMAC_INVALID_POST_OFFSET,
                DMAC_INVALID_POST_GUARD_BYTES,
                DMAC_INVALID_POST_GUARD_FILL);
            const uint32_t overflow_band = dmac_invalid_region_mutations(
                block_head, DMAC_INVALID_OVERFLOW_OFFSET,
                DMAC_INVALID_OVERFLOW_BAND_BYTES,
                DMAC_INVALID_OVERFLOW_BAND_FILL);
            const uint32_t payload_mutations = dmac_invalid_region_mutations(
                block_head, DMAC_INVALID_PAYLOAD_OFFSET,
                DMAC_INVALID_PAYLOAD_BYTES, DMAC_INVALID_PAYLOAD_FILL);
            const uint32_t source_intact = dmac_invalid_io_source_intact(
                DMAC_INVALID_MAX_REQUEST);
            const char *const status = guards_outside == 0u && post_guard == 0u &&
                overflow_band == 0u && payload_mutations == 0u &&
                source_intact != 0u ? "PASS" : "FAIL";
            char case_id[48];
            snprintf(case_id, sizeof(case_id), "invalid-tail-s0-%s-%s",
                     shapes[shape], api_name);
            dmac_invalid_emit_record(
                emulated, case_id, status, (uint32_t)rc, 0u, 0u,
                guards_outside, post_guard, overflow_band, source_intact,
                setup_mask, 0u, api_name, endpoint, 1u, "S", 1u,
                payload_mutations, (uint32_t)(uintptr_t)src,
                (uint32_t)(uintptr_t)dst);
        }
    }
}

static void run_dmac_invalid_tier_b(int emulated, uint8_t *block_head,
                                    uint32_t setup_mask) {
    static const uint32_t deltas[] = {1u, 4u, 0x1000u, 0x2000u};
    uint8_t *const payload = block_head + DMAC_INVALID_PAYLOAD_OFFSET;
    for (uint32_t delta_index = 0;
         delta_index < sizeof(deltas) / sizeof(deltas[0]); ++delta_index) {
        const uint32_t delta = deltas[delta_index];
        const uint32_t requested = DMAC_INVALID_PAYLOAD_BYTES + delta;
        void *dst;
        const void *src;
        dmac_invalid_fill_scratch(block_head);
        if (DMAC_INVALID_ENDPOINT[0] == 'd') {
            dmac_invalid_fill_io_source(DMAC_INVALID_MAX_REQUEST);
            dst = payload;
            src = s_dmac_invalid_io;
            dmac_cell_cache_before(s_dmac_invalid_io, requested);
            dmac_cell_cache_before(block_head, DMAC_INVALID_SCRATCH_BYTES);
        } else {
            memset(s_dmac_invalid_io, 0xeeu, requested);
            dst = s_dmac_invalid_io;
            src = payload;
            dmac_cell_cache_before(block_head, DMAC_INVALID_SCRATCH_BYTES);
            dmac_cell_cache_before(s_dmac_invalid_io, requested);
        }
        const int rc = dmac_call(DMAC_INVALID_API, dst, src, requested);
        dmac_cell_cache_after(block_head, DMAC_INVALID_SCRATCH_BYTES);
        dmac_cell_cache_after(s_dmac_invalid_io, requested);

        uint32_t prefix = 0;
        uint32_t matches = 0;
        uint32_t source_intact = 1u;
        for (uint32_t offset = 0; offset < requested; ++offset) {
            const uint8_t expected = DMAC_INVALID_ENDPOINT[0] == 'd'
                ? dmac_pattern(offset)
                : dmac_invalid_expected_source_byte(offset);
            const uint8_t observed = DMAC_INVALID_ENDPOINT[0] == 'd'
                ? payload[offset] : s_dmac_invalid_io[offset];
            if (observed == expected) ++matches;
            if (prefix == offset && observed == expected) ++prefix;
            if (DMAC_INVALID_ENDPOINT[0] == 'd' &&
                s_dmac_invalid_io[offset] != dmac_pattern(offset)) {
                source_intact = 0u;
            }
            if (DMAC_INVALID_ENDPOINT[0] == 's' &&
                payload[offset] != dmac_invalid_expected_source_byte(offset)) {
                source_intact = 0u;
            }
        }
        const uint32_t guards_outside =
            dmac_invalid_region_mutations(
                block_head, 0u, DMAC_INVALID_PRE_GUARD_BYTES,
                DMAC_INVALID_PRE_GUARD_FILL) +
            dmac_invalid_region_mutations(
                block_head, DMAC_INVALID_TAIL_OFFSET,
                DMAC_INVALID_TAIL_GUARD_BYTES, DMAC_INVALID_TAIL_GUARD_FILL);
        const uint32_t post_guard = dmac_invalid_region_mutations(
            block_head, DMAC_INVALID_POST_OFFSET,
            DMAC_INVALID_POST_GUARD_BYTES, DMAC_INVALID_POST_GUARD_FILL);
        const uint32_t overflow_band = dmac_invalid_region_mutations(
            block_head, DMAC_INVALID_OVERFLOW_OFFSET,
            DMAC_INVALID_OVERFLOW_BAND_BYTES, DMAC_INVALID_OVERFLOW_BAND_FILL);
        const uint32_t payload_mutations = DMAC_INVALID_ENDPOINT[0] == 's'
            ? dmac_invalid_region_mutations(
                block_head, DMAC_INVALID_PAYLOAD_OFFSET,
                DMAC_INVALID_PAYLOAD_BYTES, DMAC_INVALID_PAYLOAD_FILL)
            : 0u;
        const int safe = guards_outside == 0u && source_intact != 0u &&
            (DMAC_INVALID_ENDPOINT[0] == 'd' ||
             (post_guard == 0u && overflow_band == 0u &&
              payload_mutations == 0u));
        char case_id[48];
        snprintf(case_id, sizeof(case_id), "invalid-tail-%s-delta-%04x",
                 DMAC_INVALID_B_CELL, (unsigned int)delta);
        dmac_invalid_emit_record(
            emulated, case_id, safe ? "PASS" : "FAIL", (uint32_t)rc,
            prefix, matches, guards_outside, post_guard, overflow_band,
            source_intact, setup_mask, delta, DMAC_INVALID_API_NAME,
            DMAC_INVALID_ENDPOINT, 1u, "B", 1u, payload_mutations,
            (uint32_t)(uintptr_t)src, (uint32_t)(uintptr_t)dst);
    }
}

static void run_dmac_invalid_tail(int emulated) {
    uint32_t setup_mask = 0;
    uint32_t setup_error = 0;
    SceUID block_uid = -1;
    uint8_t *block_head = NULL;
    if (!dmac_invalid_acquire(&setup_mask, &setup_error,
                              &block_uid, &block_head)) {
        dmac_invalid_emit_skips(emulated, setup_mask, setup_error);
        return;
    }
    if (PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_INVALID_TAIL_S0) {
        run_dmac_invalid_tier_s(emulated, block_head, setup_mask);
    } else {
        run_dmac_invalid_tier_b(emulated, block_head, setup_mask);
    }
    sceKernelFreePartitionMemory(block_uid);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_CELLS
#define DMAC_CELL_BYTES 64u
#define DMAC_CELL_SENTINEL 0xa5u
#define DMAC_CELL_BASE 32u

static const uint8_t s_dmac_cell_offsets[] = {
    1u, 2u, 3u, 5u, 6u, 7u, 9u, 10u, 11u, 13u, 14u, 15u,
};
static const uint8_t s_dmac_overlap_offsets[] = {1u, 2u, 3u, 7u, 15u};
static uint8_t s_dmac_cell_src[128] __attribute__((aligned(64)));
static uint8_t s_dmac_cell_dst[128] __attribute__((aligned(64)));
static uint8_t s_dmac_cell_overlap[256] __attribute__((aligned(64)));

static uint32_t dmac_cell_prefix_matches(const uint8_t *dst,
                                         const uint8_t *src,
                                         uint32_t size) {
    uint32_t prefix = 0;
    while (prefix < size && dst[prefix] == src[prefix]) ++prefix;
    return prefix;
}

static uint32_t dmac_cell_matches(const uint8_t *dst, const uint8_t *src,
                                  uint32_t size) {
    uint32_t matches = 0;
    for (uint32_t i = 0; i < size; ++i) matches += dst[i] == src[i];
    return matches;
}

static uint32_t dmac_cell_guard_mutations(const uint8_t *before,
                                          const uint8_t *after,
                                          uint32_t total,
                                          uint32_t start,
                                          uint32_t size) {
    uint32_t mutations = 0;
    for (uint32_t i = 0; i < total; ++i) {
        if ((i < start || i >= start + size) && before[i] != after[i]) {
            ++mutations;
        }
    }
    return mutations;
}

static uint32_t dmac_cell_hash(const uint8_t *bytes, uint32_t size) {
    uint32_t hash = 2166136261u;
    for (uint32_t i = 0; i < size; ++i) {
        hash = (hash ^ bytes[i]) * 16777619u;
    }
    return hash;
}

static void dmac_cell_cache_before(void *ptr, uint32_t size) {
    sceKernelDcacheWritebackInvalidateRange(ptr, size);
}

static void dmac_cell_cache_after(void *ptr, uint32_t size) {
    sceKernelDcacheInvalidateRange(ptr, size);
}

static void run_dmac_alignment_cell(uint32_t api,
                                    const char *api_name, const char *side,
                                    uint32_t src_offset, uint32_t dst_offset) {
    uint8_t src_before[sizeof(s_dmac_cell_src)];
    uint8_t dst_before[sizeof(s_dmac_cell_dst)];
    const uint32_t src_start = DMAC_CELL_BASE + src_offset;
    const uint32_t dst_start = DMAC_CELL_BASE + dst_offset;
    for (uint32_t i = 0; i < sizeof(s_dmac_cell_src); ++i) {
        s_dmac_cell_src[i] = (uint8_t)(0x31u + (i * 17u));
        s_dmac_cell_dst[i] = DMAC_CELL_SENTINEL;
    }
    memcpy(src_before, s_dmac_cell_src, sizeof(src_before));
    memcpy(dst_before, s_dmac_cell_dst, sizeof(dst_before));
    dmac_cell_cache_before(s_dmac_cell_src, sizeof(s_dmac_cell_src));
    dmac_cell_cache_before(s_dmac_cell_dst, sizeof(s_dmac_cell_dst));

    const int rc = dmac_call(api, &s_dmac_cell_dst[dst_start],
                             &s_dmac_cell_src[src_start], DMAC_CELL_BYTES);
    dmac_cell_cache_after(s_dmac_cell_src, sizeof(s_dmac_cell_src));
    dmac_cell_cache_after(s_dmac_cell_dst, sizeof(s_dmac_cell_dst));

    const uint32_t prefix = dmac_cell_prefix_matches(
        &s_dmac_cell_dst[dst_start], &src_before[src_start], DMAC_CELL_BYTES);
    const uint32_t matches = dmac_cell_matches(
        &s_dmac_cell_dst[dst_start], &src_before[src_start], DMAC_CELL_BYTES);
    const uint32_t guards = dmac_cell_guard_mutations(
        dst_before, s_dmac_cell_dst, sizeof(s_dmac_cell_dst),
        dst_start, DMAC_CELL_BYTES);
    const uint32_t source_intact =
        memcmp(src_before, s_dmac_cell_src, sizeof(src_before)) == 0;
    uint32_t out[10] = {
        api, src_offset, dst_offset, DMAC_CELL_BYTES, prefix, matches,
        guards, source_intact,
        (uint32_t)(uintptr_t)&s_dmac_cell_src[src_start],
        (uint32_t)(uintptr_t)&s_dmac_cell_dst[dst_start],
    };
    char case_id[48];
    snprintf(case_id, sizeof(case_id), "align-%s-%s-%02x",
             api_name, side,
             (unsigned int)(src_offset ? src_offset : dst_offset));
    defer_record(case_id, guards == 0u && source_intact ? "PASS" : "FAIL",
                 (uint32_t)rc, out, 10);
}

static void run_dmac_overlap_cell(uint32_t api,
                                  const char *api_name, uint32_t direction,
                                  const char *direction_name, uint32_t delta) {
    uint8_t before[sizeof(s_dmac_cell_overlap)];
    uint8_t source_before[DMAC_CELL_BYTES];
    const uint32_t src_start = DMAC_CELL_BASE + (direction ? delta : 0u);
    const uint32_t dst_start = DMAC_CELL_BASE + (direction ? 0u : delta);
    for (uint32_t i = 0; i < sizeof(s_dmac_cell_overlap); ++i) {
        s_dmac_cell_overlap[i] = (uint8_t)(0x47u + (i * 29u));
    }
    memcpy(before, s_dmac_cell_overlap, sizeof(before));
    memcpy(source_before, &before[src_start], sizeof(source_before));
    dmac_cell_cache_before(s_dmac_cell_overlap, sizeof(s_dmac_cell_overlap));

    const int rc = dmac_call(api, &s_dmac_cell_overlap[dst_start],
                             &s_dmac_cell_overlap[src_start], DMAC_CELL_BYTES);
    dmac_cell_cache_after(s_dmac_cell_overlap, sizeof(s_dmac_cell_overlap));

    const uint32_t prefix = dmac_cell_prefix_matches(
        &s_dmac_cell_overlap[dst_start], source_before, DMAC_CELL_BYTES);
    const uint32_t matches = dmac_cell_matches(
        &s_dmac_cell_overlap[dst_start], source_before, DMAC_CELL_BYTES);
    const uint32_t guards = dmac_cell_guard_mutations(
        before, s_dmac_cell_overlap, sizeof(s_dmac_cell_overlap),
        dst_start, DMAC_CELL_BYTES);
    uint32_t out[10] = {
        api, direction, delta, DMAC_CELL_BYTES, prefix, matches, guards,
        dmac_cell_hash(s_dmac_cell_overlap, sizeof(s_dmac_cell_overlap)),
        (uint32_t)(uintptr_t)&s_dmac_cell_overlap[src_start],
        (uint32_t)(uintptr_t)&s_dmac_cell_overlap[dst_start],
    };
    char case_id[48];
    snprintf(case_id, sizeof(case_id), "overlap-%s-%s-%02x",
             api_name, direction_name, (unsigned int)delta);
    defer_record(case_id, guards == 0u ? "PASS" : "FAIL",
                 (uint32_t)rc, out, 10);
}

static void run_dmac_cells(int emulated) {
    const uint32_t apis[] = {DMAC_API_MEMCPY, DMAC_API_TRY_MEMCPY};
    const char *const api_names[] = {"memcpy", "try"};
    const char *const sides[] = {"src", "dst", "both"};
    for (size_t api_i = 0; api_i < sizeof(apis) / sizeof(apis[0]); ++api_i) {
        for (size_t offset_i = 0;
             offset_i < sizeof(s_dmac_cell_offsets) / sizeof(s_dmac_cell_offsets[0]);
             ++offset_i) {
            const uint32_t offset = s_dmac_cell_offsets[offset_i];
            run_dmac_alignment_cell(apis[api_i], api_names[api_i],
                                    sides[0], offset, 0u);
            run_dmac_alignment_cell(apis[api_i], api_names[api_i],
                                    sides[1], 0u, offset);
            run_dmac_alignment_cell(apis[api_i], api_names[api_i],
                                    sides[2], offset, offset);
        }
    }
    for (size_t api_i = 0; api_i < sizeof(apis) / sizeof(apis[0]); ++api_i) {
        for (size_t offset_i = 0;
             offset_i < sizeof(s_dmac_overlap_offsets) / sizeof(s_dmac_overlap_offsets[0]);
             ++offset_i) {
            const uint32_t delta = s_dmac_overlap_offsets[offset_i];
            run_dmac_overlap_cell(apis[api_i], api_names[api_i],
                                  0u, "forward", delta);
            run_dmac_overlap_cell(apis[api_i], api_names[api_i],
                                  1u, "backward", delta);
        }
    }
    const uint32_t done_out[1] = {92u};
    defer_record("dmac-cells-done", "PASS", 0u, done_out, 1);
    flush_deferred(emulated, "PSP-DMAC-001");
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_DISPLAY_MASK_VCOUNT || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_DISPLAY_MASK_DUTY || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_DISPLAY_WAIT_LATE || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_DISPLAY_WAIT_PRIORITY || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_DISPLAY_VBLANK_WINDOW

/* Long-interrupt-mask display accounting.
 *
 * The accepted #88 record established the SHORT-window facts: system time keeps
 * advancing across `sceKernelCpuSuspendIntr`, guest VCOUNT does not, and exactly
 * one VBLANK handler call is taken on resume.  It never sampled VCOUNT
 * immediately after `sceKernelCpuResumeIntr`, so it cannot distinguish
 *
 *   (A) the counter catches up by every period that elapsed under the mask,
 *   (B) exactly one deferred period is credited, or
 *   (C) the elapsed periods are permanently absent from software VCOUNT.
 *
 * These two cases measure that difference directly and never assume a period
 * length: the vblank period is calibrated on the same device in the same run.
 * Every spin is bounded by BOTH an elapsed-system-time test and an iteration
 * cap, so a stopped clock cannot turn a probe into a hang. */

#define MASK_TRIALS      12
#define MASK_SPIN_CAP    40000000u   /* iteration ceiling; never the normal exit */
#define CALIB_FRAMES     60

/* Spin until `want` microseconds of system time have elapsed since `t0`, or the
 * iteration cap trips.  Returns the measured elapsed microseconds.  The volatile
 * sink stops the compiler from discarding the loop. */
static volatile uint32_t s_spin_sink;
#if PSP_ORACLE_CASE != PSP_ORACLE_CASE_DISPLAY_VBLANK_WINDOW
static uint32_t spin_us(uint32_t t0, uint32_t want, uint32_t *iters_out) {
    uint32_t i = 0;
    uint32_t now = t0;
    for (; i < MASK_SPIN_CAP; i++) {
        now = sceKernelGetSystemTimeLow();
        if ((uint32_t)(now - t0) >= want) break;
        s_spin_sink = i;
    }
    if (iters_out) *iters_out = i;
    return (uint32_t)(now - t0);
}
#endif

/* Measure the device's own vblank period without assuming 60000/1001.  Returns
 * nanoseconds per period; 0 if the display never advanced. */
static uint32_t calibrate_period_ns(uint32_t *vc_frames_out) {
    sceDisplayWaitVblankStart();
    uint32_t st0 = sceKernelGetSystemTimeLow();
    uint32_t vc0 = sceDisplayGetVcount();
    for (int i = 0; i < CALIB_FRAMES; i++) sceDisplayWaitVblankStart();
    uint32_t st1 = sceKernelGetSystemTimeLow();
    uint32_t vc1 = sceDisplayGetVcount();
    uint32_t frames = vc1 - vc0;
    if (vc_frames_out) *vc_frames_out = frames;
    if (!frames) return 0;
    return (uint32_t)(((uint64_t)(uint32_t)(st1 - st0) * 1000ull) / frames);
}

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_DISPLAY_MASK_VCOUNT || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_DISPLAY_MASK_DUTY
static uint32_t periods_in(uint32_t span_us, uint32_t period_ns) {
    if (!period_ns) return 0;
    return (uint32_t)(((uint64_t)span_us * 1000ull) / period_ns);
}
#endif
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_DISPLAY_MASK_VCOUNT
static const uint32_t k_mask_us[] = { 4000u, 16700u, 30000u, 50000u };
#define MASK_DURATIONS ((int)(sizeof(k_mask_us) / sizeof(k_mask_us[0])))

static void run_display_mask_vcount(int emulated) {
    uint32_t calib_frames = 0;
    const uint32_t period_ns = calibrate_period_ns(&calib_frames);
    const uint32_t cpu_mhz = (uint32_t)scePowerGetCpuClockFrequencyInt();

    for (int d = 0; d < MASK_DURATIONS; d++) {
        const uint32_t want = k_mask_us[d];
        uint32_t out[29];
        uint32_t trials = 0;
        uint32_t span_min = 0xffffffffu, span_max = 0, span_sum = 0;
        uint32_t per_min = 0xffffffffu, per_max = 0, per_sum = 0;
        uint32_t dur_min = 0xffffffffu, dur_max = 0;              /* vcD - vc0 */
        uint32_t imm_min = 0xffffffffu, imm_max = 0, imm_sum = 0;  /* vcI - vc0 */
        uint32_t n_zero = 0, n_one = 0, n_full = 0, n_partial = 0;
        uint32_t nx1_min = 0xffffffffu, nx1_max = 0, n_next_one = 0;
        uint32_t ahd_min = 0xffffffffu, ahd_max = 0;
        uint32_t ahi_min = 0xffffffffu, ahi_max = 0;
        uint32_t hc_min = 0xffffffffu, hc_max = 0;
        uint32_t n_time_moved = 0;

        for (int k = 0; k < MASK_TRIALS; k++) {
            sceDisplayWaitVblankStart();          /* phase-align to a boundary */
            const uint32_t st0 = sceKernelGetSystemTimeLow();
            const uint32_t vc0 = sceDisplayGetVcount();
            const uint32_t ah0 = (uint32_t)sceDisplayGetAccumulatedHcount();

            const int tok = sceKernelCpuSuspendIntr();
            const uint32_t span = spin_us(st0, want, NULL);
            const uint32_t vcD = sceDisplayGetVcount();
            const uint32_t ahD = (uint32_t)sceDisplayGetAccumulatedHcount();
            const uint32_t hcD = (uint32_t)sceDisplayGetCurrentHcount();
            sceKernelCpuResumeIntr(tok);

            /* The single measurement the accepted record is missing. */
            const uint32_t vcI = sceDisplayGetVcount();
            const uint32_t ahI = (uint32_t)sceDisplayGetAccumulatedHcount();

            sceDisplayWaitVblankStart();
            const uint32_t vcN1 = sceDisplayGetVcount();

            const uint32_t periods = periods_in(span, period_ns);
            const uint32_t d_dur = vcD - vc0;
            const uint32_t d_imm = vcI - vc0;
            const uint32_t d_nx1 = vcN1 - vcI;

            trials++;
            if (span) n_time_moved++;
            if (span < span_min) span_min = span;
            if (span > span_max) span_max = span;
            span_sum += span;
            if (periods < per_min) per_min = periods;
            if (periods > per_max) per_max = periods;
            per_sum += periods;
            if (d_dur < dur_min) dur_min = d_dur;
            if (d_dur > dur_max) dur_max = d_dur;
            if (d_imm < imm_min) imm_min = d_imm;
            if (d_imm > imm_max) imm_max = d_imm;
            imm_sum += d_imm;
            if (d_imm == 0u) n_zero++;
            else if (d_imm == 1u) n_one++;
            if (periods >= 2u && d_imm == periods) n_full++;
            else if (d_imm > 1u && periods >= 2u && d_imm < periods) n_partial++;
            if (d_nx1 < nx1_min) nx1_min = d_nx1;
            if (d_nx1 > nx1_max) nx1_max = d_nx1;
            if (d_nx1 == 1u) n_next_one++;
            {
                const uint32_t dahd = ahD - ah0, dahi = ahI - ah0;
                if (dahd < ahd_min) ahd_min = dahd;
                if (dahd > ahd_max) ahd_max = dahd;
                if (dahi < ahi_min) ahi_min = dahi;
                if (dahi > ahi_max) ahi_max = dahi;
            }
            if (hcD < hc_min) hc_min = hcD;
            if (hcD > hc_max) hc_max = hcD;
        }

        out[0]  = trials;
        out[1]  = want;
        out[2]  = span_min;
        out[3]  = span_max;
        out[4]  = per_min;
        out[5]  = per_max;
        out[6]  = dur_min;
        out[7]  = dur_max;
        out[8]  = imm_min;
        out[9]  = imm_max;
        out[10] = n_zero;
        out[11] = n_one;
        out[12] = n_full;
        out[13] = n_partial;
        out[14] = nx1_min;
        out[15] = nx1_max;
        out[16] = ahd_min;
        out[17] = ahd_max;
        out[18] = ahi_min;
        out[19] = ahi_max;
        out[20] = imm_sum;
        out[21] = per_sum;
        out[22] = trials ? span_sum / trials : 0u;
        out[23] = n_time_moved;
        out[24] = hc_min;
        out[25] = hc_max;
        out[26] = period_ns;
        out[27] = cpu_mhz;
        out[28] = n_next_one;

        {
            char case_id[64];
            snprintf(case_id, sizeof(case_id), "display-mask-vcount-%uus", (unsigned int)want);
            /* PASS states only that every trial ran and the masked window really
               elapsed; it makes no claim about which semantic the numbers show. */
            const int ok = (trials == (uint32_t)MASK_TRIALS) &&
                           (n_time_moved == trials) && (period_ns != 0u) &&
                           (calib_frames >= (uint32_t)(CALIB_FRAMES - 2));
            emit_record_extended(emulated, "PSP-DISPLAY-001", case_id,
                                 ok ? "PASS" : "FAIL", period_ns, out, 29);
        }
    }
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_DISPLAY_MASK_DUTY
/* Sustained duty cycle.  One resume per mask span, many periods per span: the
 * three candidate semantics separate by a factor of ~4 in the accumulated
 * VCOUNT over a fixed wall window, which no single-trial rounding can fake. */
#define DUTY_WINDOW_US 2000000u
#define DUTY_GAP_US       2000u

static const uint32_t k_duty_us[] = { 33000u, 66000u };
#define DUTY_SETTINGS ((int)(sizeof(k_duty_us) / sizeof(k_duty_us[0])))

static void run_display_mask_duty(int emulated) {
    uint32_t calib_frames = 0;
    const uint32_t period_ns = calibrate_period_ns(&calib_frames);

    for (int d = 0; d < DUTY_SETTINGS; d++) {
        const uint32_t want = k_duty_us[d];
        uint32_t out[13];
        uint32_t episodes = 0, masked_sum = 0, unmasked_sum = 0;
        uint32_t span_min = 0xffffffffu, span_max = 0;

        sceDisplayWaitVblankStart();
        const uint32_t wall0 = sceKernelGetSystemTimeLow();
        const uint32_t vc0 = sceDisplayGetVcount();
        const uint32_t ah0 = (uint32_t)sceDisplayGetAccumulatedHcount();

        while ((uint32_t)(sceKernelGetSystemTimeLow() - wall0) < DUTY_WINDOW_US &&
               episodes < 4096u) {
            const int tok = sceKernelCpuSuspendIntr();
            const uint32_t m0 = sceKernelGetSystemTimeLow();
            const uint32_t span = spin_us(m0, want, NULL);
            sceKernelCpuResumeIntr(tok);
            episodes++;
            masked_sum += span;
            if (span < span_min) span_min = span;
            if (span > span_max) span_max = span;
            /* Unmasked servicing gap: long enough for the deferred delivery and
               USB/PSPLink to run, short enough that it carries few periods. */
            const uint32_t g0 = sceKernelGetSystemTimeLow();
            unmasked_sum += spin_us(g0, DUTY_GAP_US, NULL);
        }

        const uint32_t wall = (uint32_t)(sceKernelGetSystemTimeLow() - wall0);
        const uint32_t vcd = sceDisplayGetVcount() - vc0;
        const uint32_t ahd = (uint32_t)sceDisplayGetAccumulatedHcount() - ah0;
        const uint32_t expected = periods_in(wall, period_ns);

        out[0]  = wall;
        out[1]  = want;
        out[2]  = DUTY_GAP_US;
        out[3]  = episodes;
        out[4]  = vcd;
        out[5]  = expected;
        out[6]  = ahd;
        out[7]  = masked_sum;
        out[8]  = unmasked_sum;
        out[9]  = expected ? (uint32_t)(((uint64_t)vcd * 1000ull) / expected) : 0u;
        out[10] = span_min;
        out[11] = span_max;
        out[12] = period_ns;

        {
            char case_id[64];
            snprintf(case_id, sizeof(case_id), "display-mask-duty-%uus", (unsigned int)want);
            const int ok = episodes > 8u && period_ns != 0u && wall >= DUTY_WINDOW_US;
            emit_record_extended(emulated, "PSP-DISPLAY-001", case_id,
                                 ok ? "PASS" : "FAIL", period_ns, out, 13);
        }
    }
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_DISPLAY_GE_MASK || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_GE_BREAK_CONTINUE || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_GE_SYNC_IDS || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_GE_SIGNAL || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_GE_SIGNAL_HANDLERS || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_GE_NAN || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_VRAM_MIRROR || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_GE_TIMING || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_CPU_TIMING
/* Bounded GE waits.  A probe never blocks on the GE without a bound: on a
 * PSP-3000 a blocking sceGeListSync(qid, 0) after sceGeBreak/sceGeContinue
 * never returned, and the rest of the case and its completion record were
 * lost.  Every GE wait therefore polls the non-blocking peek (sync type 1)
 * against a deadline on the system timer and returns the last observed
 * states, so a GE that does not drain becomes a measured TIMEOUT outcome.
 *
 * Idle means sceGeDrawSync(1) reports PSP_GE_LIST_DONE: no display list is
 * left to run.  The per-list state is recorded as observed but is not the
 * completion test, because a finished list's queue ID need not stay valid.
 * Each probe list is a few kilobytes of commands that the GE finishes in
 * milliseconds, so half a second is a generous bound. */
#define GE_IDLE_DEADLINE_US 500000u
#define GE_IDLE_POLL_US 100u

typedef struct {
    int list_state;       /* last sceGeListSync(qid, 1); qid itself when qid < 0 */
    int draw_state;       /* last sceGeDrawSync(1)                              */
    uint32_t elapsed_us;  /* system time from the first peek to the last        */
    int idle;             /* draw_state == PSP_GE_LIST_DONE                     */
} GeIdleWait;

/* Peek until the GE is idle or deadline_us has passed; deadline 0 peeks once. */
static GeIdleWait ge_wait_idle(int qid, uint32_t deadline_us) {
    GeIdleWait w;
    const uint32_t start = sceKernelGetSystemTimeLow();
    for (;;) {
        w.list_state = qid >= 0 ? sceGeListSync(qid, 1) : qid;
        w.draw_state = sceGeDrawSync(1);
        w.elapsed_us = (uint32_t)(sceKernelGetSystemTimeLow() - start);
        w.idle = w.draw_state == PSP_GE_LIST_DONE;
        if (w.idle || w.elapsed_us >= deadline_us) {
            return w;
        }
        sceKernelDelayThread(GE_IDLE_POLL_US);
    }
}

/* Drop every queued list after a wait that did not reach idle, so the next
 * step starts from an empty GE.  sceGeBreak(1, ...) resets all queues
 * (PSPSDK pspge.h); *after receives a bounded wait that shows whether the
 * reset left the GE idle.  Returns the sceGeBreak result. */
static int ge_reset_queues(GeIdleWait *after) {
    PspGeBreakParam param;
    memset(&param, 0, sizeof(param));
    const int rc = sceGeBreak(1, &param);
    *after = ge_wait_idle(-1, GE_IDLE_DEADLINE_US);
    return rc;
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_GE_NAN || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_VRAM_MIRROR || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_GE_TIMING || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_CPU_TIMING
/* GE teardown for every case that calls sceGuInit, on every path out of it.
 *
 * sceGuInit (PSPSDK src/gu/sceGuInit.c, as checked at pspsdk c3da4314; the
 * file is unchanged in the pinned PSPDEV release) creates the "SceGuSignal"
 * event flag and registers libpspgu's callbackSig and callbackFin with
 * sceGeSetCallback.  Those handlers are code in this PRX.  Only sceGuTerm
 * (src/gu/sceGuTerm.c) removes them, by sceKernelDeleteEventFlag and
 * sceGeUnsetCallback.  A case that returns
 * without it leaves the GE driver holding handlers in memory the runner then
 * unloads, and the next GE interrupt runs freed code in interrupt context.
 *
 * The order is fixed: a bounded wait for the GE to go idle; if it does not,
 * reset every queue (sceGeBreak(1)) and wait, bounded, again; then unregister
 * the case's own GE callback, if it set one; then sceGuTerm when sceGuInit
 * succeeded.  sceGuTerm runs even when the GE never reached idle, so no
 * handler outlives the module; whether it did is returned for the record.
 * sceGuTerm is skipped after a failed sceGuInit: that call already undid what
 * it had registered, and its callback ID is not valid. */
typedef struct {
    uint32_t reset_issued;  /* the GE was busy after the wait; sceGeBreak(1) was issued */
    int reset_rc;           /* sceGeBreak result; 0 when not issued                     */
    int draw_state;         /* last sceGeDrawSync(1)                                    */
    uint32_t elapsed_us;    /* time spent in both bounded waits                         */
    int idle;               /* draw_state == PSP_GE_LIST_DONE                           */
    uint32_t term_called;   /* sceGuTerm ran                                            */
} GeGuTeardown;

#define GE_GU_TEARDOWN_OUTS 5

static GeGuTeardown ge_gu_teardown(int init_rc, int own_cbid) {
    GeGuTeardown t;
    memset(&t, 0, sizeof(t));
    GeIdleWait w = ge_wait_idle(-1, GE_IDLE_DEADLINE_US);
    t.elapsed_us = w.elapsed_us;
    if (!w.idle) {
        t.reset_issued = 1u;
        t.reset_rc = ge_reset_queues(&w);
        t.elapsed_us += w.elapsed_us;
    }
    t.draw_state = w.draw_state;
    t.idle = w.idle;
    if (own_cbid >= 0) {
        (void)sceGeUnsetCallback(own_cbid);
    }
    if (init_rc >= 0) {
        sceGuTerm();
        t.term_called = 1u;
    }
    return t;
}

/* out0 reset issued, out1 sceGeBreak result, out2 last draw state,
   out3 elapsed us, out4 sceGuTerm ran. */
static inline void ge_gu_teardown_outs(const GeGuTeardown *t,
                                       uint32_t out[GE_GU_TEARDOWN_OUTS]) {
    out[0] = t->reset_issued;
    out[1] = (uint32_t)t->reset_rc;
    out[2] = (uint32_t)t->draw_state;
    out[3] = t->elapsed_us;
    out[4] = t->term_called;
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_DISPLAY_GE_MASK || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_GE_BREAK_CONTINUE || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_GE_SYNC_IDS

/* Does the PSP GE make forward progress while CPU interrupt delivery is masked?
 *
 * The experiment is stall-gated so that "the GE simply finished before the mask
 * opened" cannot produce a false positive: the list is enqueued already stalled
 * at its first word, the destination is proven untouched, the CPU mask is taken,
 * and only then is the stall released.  Any destination change observed before
 * `sceKernelCpuResumeIntr` is therefore work the GE did with CPU interrupts off.
 *
 * The observable is memory the GE itself writes -- a chain of source-owned block
 * transfers into VRAM tiles -- read back exclusively through the UNCACHED VRAM
 * mirror, so a stale CPU cache line can never be misread as "the GE did not
 * progress".  GE completion notification is measured separately, because the
 * finish handler runs in interrupt context and is expected to stay pending.
 *
 * Nothing here touches retail code or data. */

#define GE_TILES        16
#define GE_TILE_W       512u          /* pixels, 4 bytes each                */
#define GE_TILE_H        32u
#define GE_TILE_BYTES   (GE_TILE_W * GE_TILE_H * 4u)
#define GE_SENTINEL     0xA5A5A5A5u
#define GE_PAYLOAD      0x5A5A5A5Au
#define GE_MASK_CAP_US  40000u        /* bounded masked poll window          */
#define GE_SPIN_CAP     20000000u
#define GE_TRIALS       12

/* Uncached mirrors.  VRAM 0x04000000 is the cached view, 0x44000000 the
   uncached one; main RAM 0x08800000 mirrors at 0x48800000. */
#define UNCACHED(p)  ((volatile uint32_t *)((uintptr_t)(p) | 0x40000000u))

/* GE command words: (cmd << 24) | 24-bit payload. */
#define GE_CMD_NOP            0x00
#define GE_CMD_END            0x0C
#define GE_CMD_FINISH         0x0F
#define GE_CMD_TRANSFERSRC    0xB2
#define GE_CMD_TRANSFERSRCW   0xB3
#define GE_CMD_TRANSFERDST    0xB4
#define GE_CMD_TRANSFERDSTW   0xB5
#define GE_CMD_TRANSFERSTART  0xEA
#define GE_CMD_TRANSFERSRCPOS 0xEB
#define GE_CMD_TRANSFERDSTPOS 0xEC
#define GE_CMD_TRANSFERSIZE   0xEE

static uint32_t s_ge_list[GE_TILES * 10 + 8] __attribute__((aligned(64)));
static uint32_t s_ge_src[GE_TILE_W * GE_TILE_H] __attribute__((aligned(64)));
#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_DISPLAY_GE_MASK
static volatile int s_ge_finish_calls;
static volatile int s_ge_signal_calls;

static void ge_finish_cb(int id, void *arg) { (void)id; (void)arg; s_ge_finish_calls++; }
static void ge_signal_cb(int id, void *arg) { (void)id; (void)arg; s_ge_signal_calls++; }
#endif

static uint32_t ge_cmd(uint32_t cmd, uint32_t payload) {
    return (cmd << 24) | (payload & 0x00ffffffu);
}

/* Address is split: low 24 bits in the ADDR command, bits 24..31 in bits 16..23
   of the companion W command, which also carries the stride in pixels. */
static void ge_emit_addr(uint32_t **w, uint32_t addr_cmd, uint32_t w_cmd,
                         uint32_t addr, uint32_t stride_px) {
    *(*w)++ = ge_cmd(addr_cmd, addr & 0x00fffff0u);
    *(*w)++ = ge_cmd(w_cmd, ((addr >> 8) & 0x00ff0000u) | (stride_px & 0x7f8u));
}

static uint32_t ge_build_list(uint32_t src, uint32_t dst_base) {
    uint32_t *w = s_ge_list;
    for (int t = 0; t < GE_TILES; t++) {
        ge_emit_addr(&w, GE_CMD_TRANSFERSRC, GE_CMD_TRANSFERSRCW, src, GE_TILE_W);
        ge_emit_addr(&w, GE_CMD_TRANSFERDST, GE_CMD_TRANSFERDSTW,
                     dst_base + (uint32_t)t * GE_TILE_BYTES, GE_TILE_W);
        *w++ = ge_cmd(GE_CMD_TRANSFERSRCPOS, 0u);
        *w++ = ge_cmd(GE_CMD_TRANSFERDSTPOS, 0u);
        *w++ = ge_cmd(GE_CMD_TRANSFERSIZE, ((GE_TILE_H - 1u) << 10) | (GE_TILE_W - 1u));
        *w++ = ge_cmd(GE_CMD_TRANSFERSTART, 1u);   /* bit0 = 4 bytes per pixel */
    }
    *w++ = ge_cmd(GE_CMD_FINISH, 0u);
    *w++ = ge_cmd(GE_CMD_END, 0u);
    *w++ = ge_cmd(GE_CMD_NOP, 0u);
    *w++ = ge_cmd(GE_CMD_NOP, 0u);
    return (uint32_t)((char *)w - (char *)s_ge_list);
}

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_DISPLAY_GE_MASK
/* Paint every destination tile with the sentinel through the uncached mirror and
   confirm it reads back, so a failed pre-fill can never look like GE progress. */
static int ge_prime_dst(uint32_t dst_base) {
    for (int t = 0; t < GE_TILES; t++) {
        volatile uint32_t *p = UNCACHED(dst_base + (uint32_t)t * GE_TILE_BYTES);
        p[0] = GE_SENTINEL;
        p[(GE_TILE_BYTES / 4u) - 1u] = GE_SENTINEL;
    }
    for (int t = 0; t < GE_TILES; t++) {
        volatile uint32_t *p = UNCACHED(dst_base + (uint32_t)t * GE_TILE_BYTES);
        if (p[0] != GE_SENTINEL || p[(GE_TILE_BYTES / 4u) - 1u] != GE_SENTINEL) return 0;
    }
    return 1;
}

/* Number of leading tiles whose first AND last word have left the sentinel. */
static int ge_tiles_done(uint32_t dst_base) {
    int n = 0;
    for (int t = 0; t < GE_TILES; t++) {
        volatile uint32_t *p = UNCACHED(dst_base + (uint32_t)t * GE_TILE_BYTES);
        if (p[0] == GE_SENTINEL || p[(GE_TILE_BYTES / 4u) - 1u] == GE_SENTINEL) break;
        n++;
    }
    return n;
}

/* mode 0 = PRIMARY (release the stall while masked)
   mode 1 = CONTROL A (hold the stall while masked -- must stay untouched)
   mode 2 = CONTROL B (release the stall with interrupts enabled -- must change) */
static void ge_run_case(int emulated, int mode, const char *case_id) {
    const uint32_t vram = (uint32_t)(uintptr_t)sceGeEdramGetAddr();
    const uint32_t dst_base = vram + 0x00100000u;      /* top 1 MiB of eDRAM */
    const uint32_t src = (uint32_t)(uintptr_t)s_ge_src;
    const uint32_t list = (uint32_t)(uintptr_t)s_ge_list;

    PspGeCallbackData cb;
    memset(&cb, 0, sizeof(cb));
    cb.signal_func = ge_signal_cb;
    cb.finish_func = ge_finish_cb;
    const int cbid = sceGeSetCallback(&cb);

    for (uint32_t i = 0; i < GE_TILE_W * GE_TILE_H; i++) s_ge_src[i] = GE_PAYLOAD;

    uint32_t out[25];
    memset(out, 0, sizeof(out));
    uint32_t trials = 0, prefill_ok = 0, pre_clean = 0;
    uint32_t masked_any = 0, masked_all = 0, masked_none = 0;
    uint32_t tiles_masked_min = 0xffffffffu, tiles_masked_max = 0;
    uint32_t first_us_min = 0xffffffffu, first_us_max = 0;
    uint32_t all_us_min = 0xffffffffu, all_us_max = 0;
    uint32_t fin_during = 0, fin_after_resume = 0, fin_after_sync = 0;
    uint32_t release_rc_nonzero = 0, enq_bad = 0;
    uint32_t span_min = 0xffffffffu, span_max = 0;
    uint32_t after_resume_all = 0, after_sync_all = 0;
    uint32_t drain_timeouts = 0;

    const uint32_t list_bytes = ge_build_list(src, dst_base);

    for (int k = 0; k < GE_TRIALS; k++) {
        sceKernelDcacheWritebackAll();
        if (!ge_prime_dst(dst_base)) continue;
        prefill_ok++;
        s_ge_finish_calls = 0;
        s_ge_signal_calls = 0;

        /* Enqueue already stalled at the first word: nothing may execute yet. */
        const int qid = sceGeListEnQueue((void *)list, (void *)list, cbid, NULL);
        if (qid < 0) { enq_bad++; continue; }

        /* Step 4 of the design: the destination is still untouched. */
        const int before = ge_tiles_done(dst_base);
        if (before == 0) pre_clean++;

        uint32_t tiles_masked = 0, t_first = 0, t_all = 0, span = 0;
        int fin_masked = 0;

        if (mode == 2) {
            /* CONTROL B: identical release, interrupts left enabled. */
            const uint32_t t0 = sceKernelGetSystemTimeLow();
            const int rc = sceGeListUpdateStallAddr(qid, (void *)(list + list_bytes));
            if (rc < 0) release_rc_nonzero++;
            uint32_t i = 0;
            for (; i < GE_SPIN_CAP; i++) {
                tiles_masked = (uint32_t)ge_tiles_done(dst_base);
                span = (uint32_t)(sceKernelGetSystemTimeLow() - t0);
                if (tiles_masked && !t_first) t_first = span ? span : 1u;
                if (tiles_masked >= (uint32_t)GE_TILES) { t_all = span ? span : 1u; break; }
                if (span >= GE_MASK_CAP_US) break;
            }
            fin_masked = s_ge_finish_calls;
        } else {
            const int tok = sceKernelCpuSuspendIntr();
            const uint32_t t0 = sceKernelGetSystemTimeLow();
            int rc = 0;
            if (mode == 0)
                rc = sceGeListUpdateStallAddr(qid, (void *)(list + list_bytes));
            uint32_t i = 0;
            for (; i < GE_SPIN_CAP; i++) {
                tiles_masked = (uint32_t)ge_tiles_done(dst_base);
                span = (uint32_t)(sceKernelGetSystemTimeLow() - t0);
                if (tiles_masked && !t_first) t_first = span ? span : 1u;
                if (tiles_masked >= (uint32_t)GE_TILES) { t_all = span ? span : 1u; break; }
                if (span >= GE_MASK_CAP_US) break;
            }
            fin_masked = s_ge_finish_calls;   /* sampled while still masked */
            sceKernelCpuResumeIntr(tok);
            if (rc < 0) release_rc_nonzero++;
        }

        if (fin_masked) fin_during++;
        if (ge_tiles_done(dst_base) >= GE_TILES) after_resume_all++;
        if (s_ge_finish_calls) fin_after_resume++;

        /* Drain: CONTROL A never released the stall, so release it now with
           interrupts enabled and wait (bounded) for the GE to go idle.  A
           drain that times out is counted and the queues are reset, leaving
           the GE clean for the next trial either way. */
        if (mode == 1) sceGeListUpdateStallAddr(qid, (void *)(list + list_bytes));
        const GeIdleWait drain = ge_wait_idle(qid, GE_IDLE_DEADLINE_US);
        if (!drain.idle) {
            GeIdleWait after_reset;
            drain_timeouts++;
            (void)ge_reset_queues(&after_reset);
        }
        if (s_ge_finish_calls) fin_after_sync++;
        if (ge_tiles_done(dst_base) >= GE_TILES) after_sync_all++;

        trials++;
        if (mode == 1) {
            /* For CONTROL A the interesting count is how many tiles moved while
               the stall was held: it must be zero. */
            if (tiles_masked) masked_any++; else masked_none++;
        } else {
            if (tiles_masked >= (uint32_t)GE_TILES) masked_all++;
            else if (tiles_masked) masked_any++;
            else masked_none++;
        }
        if (tiles_masked < tiles_masked_min) tiles_masked_min = tiles_masked;
        if (tiles_masked > tiles_masked_max) tiles_masked_max = tiles_masked;
        if (t_first) {
            if (t_first < first_us_min) first_us_min = t_first;
            if (t_first > first_us_max) first_us_max = t_first;
        }
        if (t_all) {
            if (t_all < all_us_min) all_us_min = t_all;
            if (t_all > all_us_max) all_us_max = t_all;
        }
        if (span < span_min) span_min = span;
        if (span > span_max) span_max = span;
    }

    sceGeUnsetCallback(cbid);

    out[0]  = trials;
    out[1]  = (uint32_t)mode;
    out[2]  = prefill_ok;
    out[3]  = pre_clean;
    out[4]  = masked_all;
    out[5]  = masked_any;
    out[6]  = masked_none;
    out[7]  = tiles_masked_min == 0xffffffffu ? 0u : tiles_masked_min;
    out[8]  = tiles_masked_max;
    out[9]  = first_us_min == 0xffffffffu ? 0u : first_us_min;
    out[10] = first_us_max;
    out[11] = all_us_min == 0xffffffffu ? 0u : all_us_min;
    out[12] = all_us_max;
    out[13] = fin_during;
    out[14] = fin_after_resume;
    out[15] = fin_after_sync;
    out[16] = after_resume_all;
    out[17] = after_sync_all;
    out[18] = release_rc_nonzero;
    out[19] = enq_bad;
    out[20] = span_min == 0xffffffffu ? 0u : span_min;
    out[21] = span_max;
    out[22] = (uint32_t)GE_TILES;
    out[23] = (uint32_t)scePowerGetCpuClockFrequencyInt();
    out[24] = drain_timeouts;

    /* PASS means the trial machinery ran and the pre-release destination was
       clean every time.  It asserts nothing about which semantic was observed.
       TIMEOUT means at least one post-trial drain did not reach idle. */
    const int ok = (trials == (uint32_t)GE_TRIALS) &&
                   (prefill_ok == trials) && (pre_clean == trials) && (enq_bad == 0u);
    emit_record_extended(emulated, "PSP-DISPLAY-001", case_id,
                         drain_timeouts ? "TIMEOUT" : (ok ? "PASS" : "FAIL"),
                         (uint32_t)trials, out, 25);
}

static void run_display_ge_mask(int emulated) {
    ge_run_case(emulated, 2, "ge-mask-controlB-enabled-release");
    ge_run_case(emulated, 1, "ge-mask-controlA-stall-held");
    ge_run_case(emulated, 0, "ge-mask-primary-masked-release");
}
#endif
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_TRANSPORT_WRITE
/* Bidirectional host0 file proof: the PSP writes a fixed 64-byte pattern to a
   probe-owned disposable path, reads it back, and reports a checksum plus a
   match flag. The host independently hashes the file it receives. Pattern byte
   i is (0x5A ^ (i * 0x25 + (i >> 3))) & 0xFF. Only this one path is touched. */
#define TRANSPORT_PATH PROBE_HOST0_ROUNDTRIP_PATH
#define TRANSPORT_LEN 64u
static uint32_t transport_fnv1a(const uint8_t *data, size_t len) {
    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < len; i++) {
        hash ^= data[i];
        hash *= 16777619u;
    }
    return hash;
}
static int run_transport_write_case(int emulated, uint32_t *out) {
    uint8_t pattern[TRANSPORT_LEN];
    uint8_t back[TRANSPORT_LEN];
    for (uint32_t i = 0; i < TRANSPORT_LEN; i++) {
        pattern[i] = (uint8_t)(0x5Au ^ (i * 0x25u + (i >> 3)));
    }
    memset(back, 0, sizeof(back));
    out[0] = transport_fnv1a(pattern, sizeof(pattern));
    out[1] = 0;
    out[2] = 0;
    out[3] = 0;
    out[4] = (uint32_t)scePowerGetCpuClockFrequencyInt();
    SceUID fd = sceIoOpen(TRANSPORT_PATH,
                          PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
    if (fd < 0) {
        return (int)fd;
    }
    const int written = sceIoWrite(fd, pattern, (SceSize)sizeof(pattern));
    out[1] = (uint32_t)(written < 0 ? 0 : written);
    sceIoClose(fd);
    if (written != (int)sizeof(pattern)) {
        return -1;
    }
    fd = sceIoOpen(TRANSPORT_PATH, PSP_O_RDONLY, 0);
    if (fd < 0) {
        return (int)fd;
    }
    const int got = sceIoRead(fd, back, (SceSize)sizeof(back));
    out[2] = (uint32_t)(got < 0 ? 0 : got);
    sceIoClose(fd);
    if (got != (int)sizeof(back)) {
        return -1;
    }
    const uint32_t match =
        (memcmp(pattern, back, sizeof(pattern)) == 0) ? 1u : 0u;
    out[3] = match;
    const int pass = (match == 1u) ? 0 : -1;
    emit_record_extended(emulated, "PSP-TRANSPORT-001",
                         "host0-write-readback", match == 1u ? "PASS" : "FAIL",
                         (uint32_t)pass, out, 5);
    return pass;
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_THREAD_EXIT_DELETE
/* Exit/delete boundary matrix: implicit return vs sceKernelExitThread vs
   sceKernelExitDeleteThread, across positive / zero / small-negative /
   error-shaped statuses. Each cell observes through sceKernelWaitThreadEnd
   AND SceKernelThreadInfo.exitStatus, then probes post-state (delete and
   restart legality). One thread per cell, sequential, immediate exits; NULL
   waits are against threads that exit at once (deterministic sync).
   PASS = harness completed and all raw observations captured; raw API
   outcomes (including errors) are data in result/out*, never converted. */
#define ED_METHOD_RETURN 0u
#define ED_METHOD_EXIT 1u
#define ED_METHOD_EXITDELETE 2u
static uint32_t g_ed_status;
static uint32_t g_ed_method;
static int ed_entry(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    if (g_ed_method == ED_METHOD_EXIT) {
        sceKernelExitThread((int)g_ed_status);
        return 0x55; /* unreachable */
    }
    if (g_ed_method == ED_METHOD_EXITDELETE) {
        sceKernelExitDeleteThread((int)g_ed_status);
        return 0x55; /* unreachable */
    }
    return (int)g_ed_status;
}
static int run_exit_delete_cell(int emulated, const char *case_id,
                                uint32_t status, uint32_t method) {
    uint32_t out[6] = {0xffffffffu, 0xffffffffu, 0xffffffffu,
                       0xffffffffu, 0xffffffffu, 0xffffffffu};
    g_ed_status = status;
    g_ed_method = method;
    SceUID thid = sceKernelCreateThread(case_id, ed_entry, 32, 0x1000, 0, NULL);
    if (thid < 0) {
        emit_record_extended(emulated, "PSP-THREAD-EXIT-001", case_id, "FAIL",
                             (uint32_t)thid, out, 6);
        return (int)thid;
    }
    out[5] = (uint32_t)sceKernelStartThread(thid, 0, NULL);
    if ((int)out[5] < 0) {
        sceKernelDeleteThread(thid);
        emit_record_extended(emulated, "PSP-THREAD-EXIT-001", case_id, "FAIL",
                             out[5], out, 6);
        return (int)out[5];
    }
    out[0] = (uint32_t)sceKernelWaitThreadEnd(thid, NULL);
    SceKernelThreadInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    if (sceKernelReferThreadStatus(thid, &info) == 0) {
        out[1] = (uint32_t)info.exitStatus;
        out[2] = (uint32_t)info.status;
    }
    out[3] = (uint32_t)sceKernelDeleteThread(thid);
    out[4] = (uint32_t)sceKernelStartThread(thid, 0, NULL);
    if (method != ED_METHOD_EXITDELETE && (int)out[4] == 0) {
        /* Accepted restart: wait for the rerun, then delete, so the launch
           leaks nothing in-process. */
        sceKernelWaitThreadEnd(thid, NULL);
        sceKernelDeleteThread(thid);
    }
    emit_record_extended(emulated, "PSP-THREAD-EXIT-001", case_id, "PASS",
                         out[0], out, 6);
    return 0;
}
static void run_thread_exit_delete(int emulated) {
    static const struct {
        const char *id;
        uint32_t status;
        uint32_t method;
    } cells[] = {
        {"ED-R77", 0x00000077u, ED_METHOD_RETURN},
        {"ED-R00", 0x00000000u, ED_METHOD_RETURN},
        {"ED-RNEG", 0xffffffefu, ED_METHOD_RETURN},
        {"ED-RERR", 0x800201acu, ED_METHOD_RETURN},
        {"ED-X77", 0x00000077u, ED_METHOD_EXIT},
        {"ED-X00", 0x00000000u, ED_METHOD_EXIT},
        {"ED-XNEG", 0xffffffefu, ED_METHOD_EXIT},
        {"ED-XERR", 0x800201acu, ED_METHOD_EXIT},
        {"ED-D77", 0x00000077u, ED_METHOD_EXITDELETE},
        {"ED-D00", 0x00000000u, ED_METHOD_EXITDELETE},
        {"ED-DNEG", 0xffffffefu, ED_METHOD_EXITDELETE},
        {"ED-DERR", 0x800201acu, ED_METHOD_EXITDELETE},
    };
    for (size_t i = 0; i < sizeof(cells) / sizeof(cells[0]); i++) {
        run_exit_delete_cell(emulated, cells[i].id, cells[i].status,
                             cells[i].method);
    }
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_THREAD_K0_BLOCK
/* The k0 block of a thread (#363). The kernel points k0 at a per-thread block
   near the top of the thread's stack; libc code keeps per-thread state in it
   (a reent pointer at k0+4 in the title this answers for). Question: does
   sceKernelCreateThread hand a new thread a block with k0+4 == 0, even when
   the stack memory it reuses was dirtied by an earlier thread?

   K0-MAIN       the probe's own thread.
   K0-FRESH      a new thread: k0, its stack span, sp at entry, k0+4, nonzero
                 words in the block, 0xffffffff words below sp (the default
                 stack fill) and the two lowest stack words.
   K0-FRESH-Wnn  the 64 words from k0, in four rows of 16.
   K0-REUSE-*    thread D fills its stack below sp with 0xa5a5a5a5 and stores
                 0xa5a5a5a5 at k0+4 (what the title's launcher does with a
                 reent pointer), exits and is deleted; thread R of the same
                 size and attribute (0, NO_FILLSTACK 0x00100000, CLEAR_STACK
                 0x00200000) is then created and reports its stack base, k0,
                 k0+4 and how many 0xa5a5a5a5 words survived.
   The lowest K0_GUARD_WORDS stack words are never written or counted: on a
   PSP-3000 (6.61) the first launch hung after thread D overwrote them, so
   the kernel keeps state there (K0-FRESH reports the two lowest words).
   Reads stay inside each thread's own stack span and k0 block; the only
   writes are D's own stack between the guard words and sp, and its k0+4.
   PASS = every create, start and wait succeeded; the values are data. */
#define K0_WORDS 64u
#define K0_STACK 0x4000u
#define K0_ATTR_NOFILL 0x00100000u
#define K0_ATTR_CLEAR 0x00200000u
#define K0_FILL 0xa5a5a5a5u
#define K0_SP_GAP 256u
#define K0_GUARD_WORDS 16u
typedef struct {
    uint32_t k0, base, size, sp, w1, nonzero, ff_words, fill_words, scanned, low0, low1;
    uint32_t words[K0_WORDS];
} K0Report;
static K0Report g_k0_report;
static int g_k0_dirty;
static uint32_t k0_read(void) {
    uint32_t v;
    __asm__ volatile("move %0, $k0" : "=r"(v));
    return v;
}
static uint32_t k0_sp(void) {
    uint32_t v;
    __asm__ volatile("move %0, $sp" : "=r"(v));
    return v;
}
static void k0_capture(K0Report *r) {
    memset(r, 0, sizeof(*r));
    r->k0 = k0_read();
    r->sp = k0_sp();
    SceKernelThreadInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    if (sceKernelReferThreadStatus(sceKernelGetThreadId(), &info) == 0) {
        r->base = (uint32_t)(uintptr_t)info.stack;
        r->size = (uint32_t)info.stackSize;
    }
    /* Only a k0 inside this thread's own stack span is read. */
    if (r->base && r->k0 >= r->base && r->k0 + K0_WORDS * 4u <= r->base + r->size) {
        const volatile uint32_t *b = (const volatile uint32_t *)(uintptr_t)r->k0;
        for (uint32_t i = 0; i < K0_WORDS; i++) {
            r->words[i] = b[i];
            if (b[i]) r->nonzero++;
        }
        r->w1 = r->words[1];
    }
    if (r->base && r->sp > r->base + K0_SP_GAP + K0_GUARD_WORDS * 4u &&
        r->sp <= r->base + r->size) {
        const volatile uint32_t *w = (const volatile uint32_t *)(uintptr_t)r->base;
        r->low0 = w[0];
        r->low1 = w[1];
        w += K0_GUARD_WORDS;
        r->scanned = (r->sp - K0_SP_GAP - r->base) / 4u - K0_GUARD_WORDS;
        for (uint32_t i = 0; i < r->scanned; i++) {
            if (w[i] == 0xffffffffu) r->ff_words++;
            if (w[i] == K0_FILL) r->fill_words++;
        }
    }
}
static int k0_entry(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    k0_capture(&g_k0_report);
    if (g_k0_dirty && g_k0_report.scanned) {
        volatile uint32_t *w = (volatile uint32_t *)(uintptr_t)g_k0_report.base + K0_GUARD_WORDS;
        for (uint32_t i = 0; i < g_k0_report.scanned; i++) w[i] = K0_FILL;
        const K0Report *r = &g_k0_report;
        if (r->k0 >= r->base && r->k0 + K0_WORDS * 4u <= r->base + r->size)
            ((volatile uint32_t *)(uintptr_t)r->k0)[1] = K0_FILL;
    }
    return 0;
}
/* Create, run to completion and delete one thread: 0 or the first error. */
static int k0_run(int emulated, const char *step, uint32_t attr, int dirty) {
    g_k0_dirty = dirty;
    probe_step(emulated, "thread-k0-block", step);
    SceUID t = sceKernelCreateThread("k0probe", k0_entry, 32, K0_STACK, attr, NULL);
    if (t < 0) return (int)t;
    int rc = sceKernelStartThread(t, 0, NULL);
    if (rc >= 0) {
        SceUInt timeout = 2000000;
        rc = sceKernelWaitThreadEnd(t, &timeout);
    }
    const int del = sceKernelDeleteThread(t);
    return rc < 0 ? rc : (del < 0 ? del : 0);
}
static void run_thread_k0_block(int emulated) {
    static const char *const word_rows[4] = {
        "K0-FRESH-W00", "K0-FRESH-W10", "K0-FRESH-W20", "K0-FRESH-W30"};
    static const struct {
        const char *id;
        uint32_t attr;
    } reuse[3] = {
        {"K0-REUSE-DEF", 0u},
        {"K0-REUSE-NOFILL", K0_ATTR_NOFILL},
        {"K0-REUSE-CLEAR", K0_ATTR_CLEAR},
    };
    K0Report r;
    k0_capture(&r);
    const uint32_t mo[6] = {r.k0, r.base, r.size, r.base + r.size - r.k0, r.w1, r.nonzero};
    emit_record_extended(emulated, "PSP-THREAD-K0-001", "K0-MAIN", "PASS", r.k0, mo, 6);

    const int rc = k0_run(emulated, "fresh", 0u, 0);
    r = g_k0_report;
    const uint32_t fo[11] = {r.k0, r.base, r.size, r.sp, r.base + r.size - r.k0, r.w1,
                             r.nonzero, r.ff_words, r.scanned, r.low0, r.low1};
    emit_record_extended(emulated, "PSP-THREAD-K0-001", "K0-FRESH", rc == 0 ? "PASS" : "FAIL",
                         (uint32_t)rc, fo, 11);
    for (uint32_t row = 0; row < 4; row++) {
        emit_record_extended(emulated, "PSP-THREAD-K0-001", word_rows[row],
                             rc == 0 ? "PASS" : "FAIL", (uint32_t)rc, r.words + row * 16u, 16);
    }

    for (uint32_t i = 0; i < 3; i++) {
        const int rd = k0_run(emulated, "reuse-dirty", reuse[i].attr, 1);
        const K0Report d = g_k0_report;
        const int rr = rd == 0 ? k0_run(emulated, "reuse-read", reuse[i].attr, 0) : rd;
        const K0Report *q = &g_k0_report;
        uint32_t differ = 0;
        for (uint32_t w = 0; w < K0_WORDS; w++) differ += q->words[w] != r.words[w];
        const uint32_t ro[9] = {d.base, d.k0, q->base, q->k0, q->w1, q->fill_words, d.scanned,
                                q->ff_words, differ};
        emit_record_extended(emulated, "PSP-THREAD-K0-001", reuse[i].id,
                             (rd == 0 && rr == 0) ? "PASS" : "FAIL",
                             (uint32_t)(rd != 0 ? rd : rr), ro, 9);
    }
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_SURVEY
/* Allocator-observed user-memory boundary survey: redesign input for the
   invalid-tail precedence cells, whose compiled-in end assumption
   (0x0A000000) the firmware rejects by successfully allocating there.
   Scans partition-2 fixed-address allocatability upward, freeing every
   success immediately. Thread-free, main-thread only; failures are ordinary
   error codes, never faults. Nothing is written through the surveyed
   addresses. Emits highest provable base + first failure. */
#define DMAC_SURVEY_STEPS 4u
static const uint32_t dmac_survey_bases[DMAC_SURVEY_STEPS] = {
    0x0b740000u, 0x0b780000u, 0x0b7c0000u, 0x0b7e0000u,
};
static void run_dmac_survey(int emulated) {
    uint32_t top_ok = 0;
    uint32_t first_fail = 0;
    uint32_t first_err = 0;
    uint32_t attempts = 0;
    for (uint32_t i = 0; i < DMAC_SURVEY_STEPS; i++) {
        const uint32_t base = dmac_survey_bases[i];
        attempts++;
        const SceUID got = sceKernelAllocPartitionMemory(
            2, "oracle-dmac-survey", PSP_SMEM_Addr, 0x100,
            (void *)(uintptr_t)base);
        if (got < 0) {
            if (first_fail == 0u) {
                first_fail = base;
                first_err = (uint32_t)got;
            }
            continue;
        }
        if (base > top_ok) {
            top_ok = base;
        }
        sceKernelFreePartitionMemory(got);
    }
    const uint32_t out[] = {
        top_ok, first_fail, first_err, attempts, DMAC_SURVEY_STEPS,
    };
    emit_record_extended(emulated, "PSP-DMAC-001", "allocator-survey", "PASS",
                         top_ok, out, sizeof(out) / sizeof(out[0]));
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_CTRL_CLOCK
/* Controller timestamp + clock-domain correlations (main thread only, no
   threads created). Timestamp units/epoch are NOT assumed: every cell pairs
   the controller timestamp against sceKernelGetSystemTimeLow so the host
   derives offset/rate empirically. All deltas are raw u32 wraps (host
   interprets). 8-iteration summaries use min/max only (no float). */
#define CC_ITERS 8
static void run_ctrl_clock(int emulated) {
    SceCtrlData pad;
    /* CC-TS-PAIRS: peek timestamp vs system time, back-to-back. */
    {
        uint32_t ts_prev = 0, sys_prev = 0, ts0 = 0, sys0 = 0;
        uint32_t min_dts = 0xffffffffu, max_dts = 0;
        uint32_t min_dsys = 0xffffffffu, max_dsys = 0;
        uint32_t n = 0;
        for (uint32_t i = 0; i < CC_ITERS; i++) {
            memset(&pad, 0, sizeof(pad));
            if (sceCtrlPeekBufferPositive(&pad, 1) < 0) {
                continue;
            }
            const uint32_t sys = sceKernelGetSystemTimeLow();
            if (n == 0) {
                ts0 = pad.TimeStamp;
                sys0 = sys;
            } else {
                /* wrap-safe forward deltas via unsigned arithmetic */
                const uint32_t fwd_ts = pad.TimeStamp - ts_prev;
                const uint32_t fwd_sys = sys - sys_prev;
                if (fwd_ts < min_dts) {
                    min_dts = fwd_ts;
                }
                if (fwd_ts > max_dts) {
                    max_dts = fwd_ts;
                }
                if (fwd_sys < min_dsys) {
                    min_dsys = fwd_sys;
                }
                if (fwd_sys > max_dsys) {
                    max_dsys = fwd_sys;
                }
            }
            ts_prev = pad.TimeStamp;
            sys_prev = sys;
            n++;
        }
        const uint32_t out[] = {n, min_dts, max_dts, min_dsys, max_dsys, ts0,
                                sys0};
        emit_record_extended(emulated, "PSP-SYSTEM-001", "ctrl-ts-pairs",
                             n > 1 ? "PASS" : "FAIL", n, out, 7);
    }
    /* CC-TS-VCOUNT: vcount vs peek timestamp. */
    {
        uint32_t v_prev = 0, ts_prev = 0, v0 = 0, ts00 = 0;
        uint32_t min_dv = 0xffffffffu, max_dv = 0;
        uint32_t min_dts = 0xffffffffu, max_dts = 0;
        uint32_t n = 0;
        for (uint32_t i = 0; i < CC_ITERS; i++) {
            const uint32_t v = sceDisplayGetVcount();
            memset(&pad, 0, sizeof(pad));
            if (sceCtrlPeekBufferPositive(&pad, 1) < 0) {
                continue;
            }
            if (n == 0) {
                v0 = v;
                ts00 = pad.TimeStamp;
            } else {
                const uint32_t dv = v - v_prev;
                const uint32_t dts = pad.TimeStamp - ts_prev;
                if (dv < min_dv) {
                    min_dv = dv;
                }
                if (dv > max_dv) {
                    max_dv = dv;
                }
                if (dts < min_dts) {
                    min_dts = dts;
                }
                if (dts > max_dts) {
                    max_dts = dts;
                }
            }
            v_prev = v;
            ts_prev = pad.TimeStamp;
            n++;
        }
        const uint32_t out[] = {n, min_dv, max_dv, min_dts, max_dts, v0, ts00};
        emit_record_extended(emulated, "PSP-SYSTEM-001", "ctrl-ts-vcount",
                             n > 1 ? "PASS" : "FAIL", n, out, 7);
    }
    /* CC-SNAPSHOT: one clock-domain anchor row. */
    {
        const uint32_t sys = sceKernelGetSystemTimeLow();
        const uint32_t v = sceDisplayGetVcount();
        const uint32_t h = sceDisplayGetAccumulatedHcount();
        uint64_t tick = 0;
        const int rtc_rc = sceRtcGetCurrentTick(&tick);
        const uint32_t mhz = (uint32_t)scePowerGetCpuClockFrequencyInt();
        const uint32_t out[] = {sys, v, h, (uint32_t)(tick & 0xffffffffu),
                                (uint32_t)(tick >> 32), mhz,
                                (uint32_t)rtc_rc};
        emit_record_extended(emulated, "PSP-SYSTEM-001", "clock-snapshot",
                             rtc_rc == 0 ? "PASS" : "FAIL", sys, out, 7);
    }
    /* CC-DELAY: 10 ms DelayThread ground truth. */
    {
        const uint32_t before = sceKernelGetSystemTimeLow();
        sceKernelDelayThread(10000);
        const uint32_t after = sceKernelGetSystemTimeLow();
        const uint32_t out[] = {before, after, after - before, 10000u};
        emit_record_extended(emulated, "PSP-SYSTEM-001", "delay-10ms",
                             "PASS", after - before, out, 4);
    }
    /* CC-ZERO: zero-count read behavior. */
    {
        memset(&pad, 0, sizeof(pad));
        const int rc = sceCtrlReadBufferPositive(&pad, 0);
        const uint32_t out[] = {(uint32_t)pad.TimeStamp};
        emit_record_extended(emulated, "PSP-SYSTEM-001", "ctrl-zero-count",
                             "PASS", (uint32_t)rc, out, 1);
    }
    /* CC-PEEK-READ: does a consuming read change the timestamp? */
    {
        SceCtrlData a, b;
        memset(&a, 0, sizeof(a));
        memset(&b, 0, sizeof(b));
        const int prc = sceCtrlPeekBufferPositive(&a, 1);
        const int rrc = sceCtrlReadBufferPositive(&b, 1);
        const uint32_t out[] = {(uint32_t)a.TimeStamp, (uint32_t)b.TimeStamp,
                                (uint32_t)prc, (uint32_t)rrc};
        emit_record_extended(emulated, "PSP-SYSTEM-001", "ctrl-peek-read",
                             (prc >= 0 && rrc >= 0) ? "PASS" : "FAIL",
                             (uint32_t)(b.TimeStamp - a.TimeStamp), out, 4);
    }
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_FPU_VECTOR
/* COP1/FPU result vectors (main thread only, no threads created). Two
   evidence classes, kept distinct in the report: PINNED cells use inline
   asm for the exact opcode (cvt.w.s/cvt.s.w, FCR31 access); COMPILER cells
   use C operators (the compiler selects the sequence — measured as run,
   opcode not pinned). FCR31 exception enables stay OFF throughout (a trap
   would kill the launch); only RM and FS bits are touched, saved/restored
   per cell. All bit patterns travel as u32 (memcpy-punned, volatile).

   MAXIMALLY HARDENED v3:
   1. Boot FCR31 is captured via explicit cfc1 at the entry of main() and
      recorded as diagnostic data, but NEVER restored during execution
      (the boot FCR31 has IEEE trap enables active, 0x0E00).
   2. FCR31 is cleared to 0 (all traps off, flags 0, RM=RN) at the literal
      first instruction of main() and between every single test cell.
   4. Cell index is maintained in volatile memory diagnostic marker
      g_fpu_cell_index before each cell. The unsafe undeclared $s2 register write
      (which clobbered GCC's emulated local variable in v4) is removed;
      the volatile memory store guarantees strict sequence ordering and zero
      register allocation hazards.
      host0:/fpu_vector_log.txt.
   6. Clean ExitGame only once, zero threads created, 16 expected records.
*/
static volatile uint32_t g_fpu_cell_index = 0;

static inline uint32_t fpu_get_fcr31(void) {
    uint32_t v;
    __asm__ volatile("cfc1 %0, $31" : "=r"(v) :: "memory");
    return v;
}

static inline void fpu_set_fcr31(uint32_t v) {
    __asm__ volatile("ctc1 %0, $31" :: "r"(v) : "memory");
}

/* Traps OFF, RM=RN: the only FCR31 state FP arithmetic may run under here.
   The boot FCR31 is never trusted (it carries exception enables 0x0E00). */
static inline void fpu_quiet(void) {
    fpu_set_fcr31(0);
}

/* PINNED: cvt.w.s honors RM. */
static inline int32_t fpu_cvt_w_s(float f) {
    float w;
    __asm__ volatile("cvt.w.s %0, %1" : "=f"(w) : "f"(f) : "memory");
    int32_t r;
    memcpy(&r, &w, 4);
    return r;
}

/* PINNED: cvt.s.w int->float. */
static inline float fpu_cvt_s_w(int32_t i) {
    float in;
    memcpy(&in, &i, 4);
    float f;
    __asm__ volatile("cvt.s.w %0, %1" : "=f"(f) : "f"(in) : "memory");
    return f;
}

static inline uint32_t f32_bits(float f) {
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}

static inline float u32_f32(uint32_t u) {
    float f;
    memcpy(&f, &u, 4);
    return f;
}

static void run_fpu_vector(int emulated, uint32_t boot_fcr31) {
    static const uint32_t inputs[12] = {
        0x3fc00000u, /* 1.5 */
        0x40200000u, /* 2.5 */
        0xbfc00000u, /* -1.5 */
        0xc0200000u, /* -2.5 */
        0x3dccccddu, /* 0.1 */
        0x501502f9u, /* 1e10 */
        0xd01502f9u, /* -1e10 */
        0x7fc00001u, /* quiet NaN, payload 1 */
        0x7f800000u, /* +Inf */
        0xff800000u, /* -Inf */
        0x00000000u, /* +0 */
        0x80000000u, /* -0 */
    };

    /* Cell 0: Diagnostic record of inherited boot FCR31. */
    g_fpu_cell_index = 0;
    {
        const uint32_t out[] = {boot_fcr31};
        emit_record_extended(emulated, "PSP-FPU-001", "fpu-boot-fcr31", "PASS", boot_fcr31, out, 1);
    }

    /* PINNED cells 1..4: cvt.w.s under each RM (0 RN, 1 RZ, 2 RP, 3 RM). */
    for (uint32_t rm = 0; rm < 4; rm++) {
        g_fpu_cell_index = 1 + rm;
        fpu_set_fcr31(rm & 3u); /* RM set, all trap enables strictly 0 */
        uint32_t out[12];
        for (uint32_t i = 0; i < 12; i++) {
            out[i] = (uint32_t)fpu_cvt_w_s(u32_f32(inputs[i]));
        }
        const uint32_t flags = fpu_get_fcr31();
        fpu_quiet(); /* clear flags, traps remain 0; NEVER restore boot_fcr31 */
        char cid[32];
        snprintf(cid, sizeof(cid), "fpu-cvt-rm%u", (unsigned int)rm);
        emit_record_extended(emulated, "PSP-FPU-001", cid, "PASS", flags, out, 12);
    }

    /* COMPILER cell 5: C-cast float->int (compiler selects trunc sequence). */
    g_fpu_cell_index = 5;
    {
        uint32_t out[12];
        fpu_quiet();
        for (uint32_t i = 0; i < 12; i++) {
            volatile float vf = u32_f32(inputs[i]);
            out[i] = (uint32_t)(int32_t)vf;
        }
        const uint32_t flags = fpu_get_fcr31();
        fpu_quiet();
        emit_record_extended(emulated, "PSP-FPU-001", "fpu-ccast-trunc", "PASS", flags, out, 12);
    }

    /* PINNED cell 6: int->float exactness. */
    g_fpu_cell_index = 6;
    {
        static const int32_t ints[6] = {0, 1, -1, 0x7fffffff, (int32_t)0x80000000,
                                        123456789};
        uint32_t out[6];
        fpu_quiet();
        for (uint32_t i = 0; i < 6; i++) {
            out[i] = f32_bits(fpu_cvt_s_w(ints[i]));
        }
        const uint32_t flags = fpu_get_fcr31();
        fpu_quiet();
        emit_record_extended(emulated, "PSP-FPU-001", "fpu-cvt-s-w", "PASS", flags, out, 6);
    }

    /* COMPILER cells 7..11: flag/edge arithmetic (volatile C operators). */
    {
        struct {
            const char *id;
            float a;
            float b;
            uint32_t op; /* 0=mul 1=div 2=add */
        } const ops[] = {
            {"fpu-flag-overflow", 1e30f, 1e30f, 0},
            {"fpu-flag-div0", 1.0f, 0.0f, 1},
            {"fpu-flag-invalid", 0.0f, 0.0f, 1},
            {"fpu-flag-underflow", 1e-30f, 1e-30f, 0},
            {"fpu-flag-inexact", 0.1f, 0.2f, 2},
        };
        for (uint32_t k = 0; k < sizeof(ops) / sizeof(ops[0]); k++) {
            g_fpu_cell_index = 7 + k;
            fpu_quiet();
            volatile float va = ops[k].a;
            volatile float vb = ops[k].b;
            volatile float vr = 0;
            if (ops[k].op == 0u) {
                vr = va * vb;
            } else if (ops[k].op == 1u) {
                vr = va / vb;
            } else {
                vr = va + vb;
            }
            const uint32_t bits = f32_bits(vr);
            const uint32_t flags = fpu_get_fcr31();
            fpu_quiet(); /* clear flags; NEVER restore boot_fcr31 */
            const uint32_t out[] = {bits, flags};
            emit_record_extended(emulated, "PSP-FPU-001", ops[k].id, "PASS", flags, out, 2);
        }
    }

    /* COMPILER cell 12: FTZ contrast (FS=1 vs FS=0) on the underflow op. */
    g_fpu_cell_index = 12;
    {
        volatile float va = 1e-30f;
        volatile float vb = 1e-30f;
        fpu_quiet();
        volatile float r0 = va * vb;
        const uint32_t b0 = f32_bits(r0);
        const uint32_t f0 = fpu_get_fcr31();
        fpu_set_fcr31(0x01000000u); /* FS=1, all enables strictly 0 */
        volatile float r1 = va * vb;
        const uint32_t b1 = f32_bits(r1);
        const uint32_t f1 = fpu_get_fcr31();
        fpu_quiet(); /* clear flags and FS */
        const uint32_t out[] = {b0, f0, b1, f1};
        emit_record_extended(emulated, "PSP-FPU-001", "fpu-ftz-contrast", "PASS", b0 ^ b1, out, 4);
    }

    /* COMPILER cell 13: signed-zero behaviors. */
    g_fpu_cell_index = 13;
    {
        volatile float pz = 0.0f;
        volatile float nz = u32_f32(0x80000000u);
        volatile float inf = u32_f32(0x7f800000u);
        fpu_quiet();
        const uint32_t out[] = {
            f32_bits(pz + nz), f32_bits(nz + nz), f32_bits(1.0f / pz),
            f32_bits(1.0f / nz), f32_bits(pz * inf), f32_bits(nz * inf),
        };
        const uint32_t flags = fpu_get_fcr31();
        fpu_quiet();
        emit_record_extended(emulated, "PSP-FPU-001", "fpu-signed-zero", "PASS", flags, out, 6);
    }

    /* COMPILER cell 14: NaN payload propagation through + and *. */
    g_fpu_cell_index = 14;
    {
        static const uint32_t nans[3] = {0x7fc00001u, 0x7fffffffu, 0xffc00001u};
        uint32_t out[6];
        fpu_quiet();
        for (uint32_t i = 0; i < 3; i++) {
            volatile float vn = u32_f32(nans[i]);
            volatile float vo = 1.0f;
            out[2 * i] = f32_bits(vn + vo);
            out[2 * i + 1] = f32_bits(vn * vo);
        }
        const uint32_t flags = fpu_get_fcr31();
        fpu_quiet();
        emit_record_extended(emulated, "PSP-FPU-001", "fpu-nan-payload", "PASS", flags, out, 6);
    }

    /* Cell 15: Done record confirming all preceding cells executed without trap. */
    g_fpu_cell_index = 15;
    fpu_quiet();
    {
        const uint32_t out[] = {15};
        emit_record_extended(emulated, "PSP-FPU-001", "fpu-done", "PASS", 0, out, 1);
    }
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_VFPU_COMPARE
/* VFPU compare results (main thread only, no threads created). vscmp.s, vsge.s
   and vslt.s each write one lane: S000 and S001 hold the operands and S002 the
   result. Operands and results move as raw u32 words (mtv/mfv), so every record
   carries exact bit patterns and no libc float formatting. Each cell loads a
   sentinel into S002 first, so a compare that did not write its destination
   cannot pass as a measured word.

   The expected words are the project's model, not console behaviour. They
   follow src/rt/vfpu_interp.c (VFPU3 sub-ops 5, 6 and 7): vscmp.s yields -1.0,
   0.0 or +1.0, vsge.s and vslt.s yield 1.0 or 0.0, and a NaN operand makes
   vsge.s and vslt.s yield 0.0. A PSP-3000 measured all 45 cells on 2026-10-15
   from build e45e667b (PSP-VFPU-CMP-001, docs/HARDWARE_ORACLE.md): that build's
   model wrote 0.0 for the five vscmp NaN cells, the console orders a NaN by sign
   and magnitude instead, and the model below now carries the measured words.
   Every record carries result = the
   observed word, out0 = the model word, and out1/out2 = the operands; whether
   the console agrees with the model is result against out0. The status does
   not judge that, as in the fpu-vector family: the campaign runner accepts a
   capture only when every record is PASS, so a disagreement must not fail the
   record that measured it. PASS means the compare wrote S002 (the sentinel is
   gone); FAIL means S002 still held the sentinel, so the cell measured
   nothing.

   FCR31 is cleared to traps-off before the first cell, so no IEEE trap enable
   from the boot state can fire on a signalling NaN; the boot value is never
   restored. Results are computed into a table and emitted after the last cell,
   so no host0 I/O runs between VFPU operations. */
#define VFPU_COMPARE_SENTINEL 0x7a5a5a5au
#define VFPU_COMPARE_OPS 3u
#define VFPU_COMPARE_PAIRS 15u
#define VFPU_COMPARE_CELLS (VFPU_COMPARE_OPS * VFPU_COMPARE_PAIRS)
#define VFPU_COMPARE_ONE 0x3f800000u
#define VFPU_COMPARE_MINUS_ONE 0xbf800000u

struct vfpu_compare_pair {
    const char *name;
    uint32_t a;
    uint32_t b;
    uint32_t expect[VFPU_COMPARE_OPS]; /* model word per op: vscmp.s, vsge.s, vslt.s */
};

static const struct vfpu_compare_pair s_vfpu_compare_pairs[VFPU_COMPARE_PAIRS] = {
    {"lt", 0x3fc00000u, 0x40200000u, {VFPU_COMPARE_MINUS_ONE, 0u, VFPU_COMPARE_ONE}},
    {"eq", 0x3fc00000u, 0x3fc00000u, {0u, VFPU_COMPARE_ONE, 0u}},
    {"gt", 0x40200000u, 0x3fc00000u, {VFPU_COMPARE_ONE, VFPU_COMPARE_ONE, 0u}},
    {"zero-pos-neg", 0x00000000u, 0x80000000u, {0u, VFPU_COMPARE_ONE, 0u}},
    {"zero-neg-pos", 0x80000000u, 0x00000000u, {0u, VFPU_COMPARE_ONE, 0u}},
    {"nan-left-quiet", 0x7fc00000u, 0x3fc00000u, {VFPU_COMPARE_ONE, 0u, 0u}},
    {"nan-right-quiet", 0x3fc00000u, 0x7fc00000u, {VFPU_COMPARE_MINUS_ONE, 0u, 0u}},
    {"nan-left-signal", 0x7f800001u, 0x3fc00000u, {VFPU_COMPARE_ONE, 0u, 0u}},
    {"nan-right-signal", 0x3fc00000u, 0x7f800001u, {VFPU_COMPARE_MINUS_ONE, 0u, 0u}},
    {"nan-left-negative", 0xffc00000u, 0x3fc00000u, {VFPU_COMPARE_MINUS_ONE, 0u, 0u}},
    {"inf-pos-neg", 0x7f800000u, 0xff800000u, {VFPU_COMPARE_ONE, VFPU_COMPARE_ONE, 0u}},
    {"inf-neg-pos", 0xff800000u, 0x7f800000u, {VFPU_COMPARE_MINUS_ONE, 0u, VFPU_COMPARE_ONE}},
    {"inf-pos-pos", 0x7f800000u, 0x7f800000u, {0u, VFPU_COMPARE_ONE, 0u}},
    {"inf-neg-neg", 0xff800000u, 0xff800000u, {0u, VFPU_COMPARE_ONE, 0u}},
    {"inf-pos-finite", 0x7f800000u, 0x3fc00000u, {VFPU_COMPARE_ONE, VFPU_COMPARE_ONE, 0u}},
};

static uint32_t vfpu_compare_vscmp(uint32_t a, uint32_t b) {
    const uint32_t sentinel = VFPU_COMPARE_SENTINEL;
    uint32_t result;
    __asm__ volatile(
        "mtv %2, S002\n"
        "mtv %1, S000\n"
        "mtv %3, S001\n"
        "vscmp.s S002, S000, S001\n"
        "mfv %0, S002\n"
        : "=r"(result) : "r"(a), "r"(sentinel), "r"(b) : "memory");
    return result;
}

static uint32_t vfpu_compare_vsge(uint32_t a, uint32_t b) {
    const uint32_t sentinel = VFPU_COMPARE_SENTINEL;
    uint32_t result;
    __asm__ volatile(
        "mtv %2, S002\n"
        "mtv %1, S000\n"
        "mtv %3, S001\n"
        "vsge.s S002, S000, S001\n"
        "mfv %0, S002\n"
        : "=r"(result) : "r"(a), "r"(sentinel), "r"(b) : "memory");
    return result;
}

static uint32_t vfpu_compare_vslt(uint32_t a, uint32_t b) {
    const uint32_t sentinel = VFPU_COMPARE_SENTINEL;
    uint32_t result;
    __asm__ volatile(
        "mtv %2, S002\n"
        "mtv %1, S000\n"
        "mtv %3, S001\n"
        "vslt.s S002, S000, S001\n"
        "mfv %0, S002\n"
        : "=r"(result) : "r"(a), "r"(sentinel), "r"(b) : "memory");
    return result;
}

static void run_vfpu_compare(int emulated) {
    static const char *const op_names[VFPU_COMPARE_OPS] = {"vscmp", "vsge", "vslt"};
    uint32_t observed[VFPU_COMPARE_CELLS];

    __asm__ volatile("ctc1 $0, $31" ::: "memory");
    probe_step(emulated, "vfpu-compare", "cells");
    for (uint32_t op = 0; op < VFPU_COMPARE_OPS; op++) {
        for (uint32_t p = 0; p < VFPU_COMPARE_PAIRS; p++) {
            const struct vfpu_compare_pair *pair = &s_vfpu_compare_pairs[p];
            uint32_t word;
            if (op == 0) {
                word = vfpu_compare_vscmp(pair->a, pair->b);
            } else if (op == 1) {
                word = vfpu_compare_vsge(pair->a, pair->b);
            } else {
                word = vfpu_compare_vslt(pair->a, pair->b);
            }
            observed[op * VFPU_COMPARE_PAIRS + p] = word;
        }
    }
    for (uint32_t op = 0; op < VFPU_COMPARE_OPS; op++) {
        for (uint32_t p = 0; p < VFPU_COMPARE_PAIRS; p++) {
            const struct vfpu_compare_pair *pair = &s_vfpu_compare_pairs[p];
            const uint32_t index = op * VFPU_COMPARE_PAIRS + p;
            const uint32_t expect = pair->expect[op];
            const uint32_t out[] = {expect, pair->a, pair->b};
            char case_id[40];
            snprintf(case_id, sizeof(case_id), "%s-%s", op_names[op], pair->name);
            emit_record_extended(emulated, "PSP-VFPU-CMP-001", case_id,
                                 observed[index] == VFPU_COMPARE_SENTINEL ? "FAIL" : "PASS",
                                 observed[index], out, 3);
        }
    }
    uint32_t done = VFPU_COMPARE_CELLS;
    emit_record_extended(emulated, "PSP-VFPU-CMP-001", "vfpu-compare-done",
                         "PASS", 0, &done, 1);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_VFPU_TRANSCENDENTAL_CORPUS

/* One deterministic 63-word grid per scalar operation: twenty shared special
   encodings followed by forty-three operation-domain values stored as raw
   binary32 words. The 11 operations produce 693 result words, packed into
   eighty-eight records of at most eight words plus one completion record. */
#define VFPU_TRANS_SPECIAL_COUNT 20u
#define VFPU_TRANS_DOMAIN_COUNT 43u
#define VFPU_TRANS_INPUT_COUNT (VFPU_TRANS_SPECIAL_COUNT + VFPU_TRANS_DOMAIN_COUNT)
#define VFPU_TRANS_CHUNK_SIZE 8u
#define VFPU_TRANS_CHUNK_COUNT ((VFPU_TRANS_INPUT_COUNT + VFPU_TRANS_CHUNK_SIZE - 1u) / \
                                VFPU_TRANS_CHUNK_SIZE)
#define VFPU_TRANS_OP_COUNT 11u
#define VFPU_TRANS_RECORD_COUNT (VFPU_TRANS_OP_COUNT * VFPU_TRANS_CHUNK_COUNT)

static const uint32_t s_vfpu_trans_specials[VFPU_TRANS_SPECIAL_COUNT] = {
    0x00000000u, 0x80000000u, 0x00000001u, 0x80000001u,
    0x3f800000u, 0xbf800000u, 0x3f000000u, 0xbf000000u,
    0x40000000u, 0xc0000000u, 0x00800000u, 0x80800000u,
    0x7f000000u, 0xff000000u, 0x7f800000u, 0xff800000u,
    0x7fc00000u, 0xffc00000u, 0x7f800001u, 0xff800001u,
};

/* Replace the three VASIN specials already present in VASIN_DOMAIN_INPUTS
   with distinct in-domain values. The other operations keep the shared set. */
static const uint32_t s_vfpu_trans_asin_specials[VFPU_TRANS_SPECIAL_COUNT] = {
    0x00000000u, 0x80000000u, 0x00000001u, 0x80000001u,
    0x3f400000u, 0xbf400000u, 0x3f000000u, 0xbf000000u,
    0x40000000u, 0x3f600000u, 0x00800000u, 0x80800000u,
    0x7f000000u, 0xff000000u, 0x7f800000u, 0xff800000u,
    0x7fc00000u, 0xffc00000u, 0x7f800001u, 0xff800001u,
};

/* Evenly spaced angles: -3.84375 through +4.03125 in 0.1875 increments. */
static const uint32_t s_vfpu_trans_angle_domain[VFPU_TRANS_DOMAIN_COUNT] = {
    0xc0760000u, 0xc06a0000u, 0xc05e0000u, 0xc0520000u, 0xc0460000u, 0xc03a0000u,
    0xc02e0000u, 0xc0220000u, 0xc0160000u, 0xc00a0000u, 0xbffc0000u, 0xbfe40000u,
    0xbfcc0000u, 0xbfb40000u, 0xbf9c0000u, 0xbf840000u, 0xbf580000u, 0xbf280000u,
    0xbef00000u, 0xbe900000u, 0xbdc00000u, 0x3dc00000u, 0x3e900000u, 0x3ef00000u,
    0x3f280000u, 0x3f580000u, 0x3f840000u, 0x3f9c0000u, 0x3fb40000u, 0x3fcc0000u,
    0x3fe40000u, 0x3ffc0000u, 0x400a0000u, 0x40160000u, 0x40220000u, 0x402e0000u,
    0x403a0000u, 0x40460000u, 0x40520000u, 0x405e0000u, 0x406a0000u, 0x40760000u,
    0x40810000u,
};

/* Evenly spaced powers-of-two exponents: -15.375 through +16.125 by 0.75. */
static const uint32_t s_vfpu_trans_exp_domain[VFPU_TRANS_DOMAIN_COUNT] = {
    0xc1760000u, 0xc16a0000u, 0xc15e0000u, 0xc1520000u, 0xc1460000u, 0xc13a0000u,
    0xc12e0000u, 0xc1220000u, 0xc1160000u, 0xc10a0000u, 0xc0fc0000u, 0xc0e40000u,
    0xc0cc0000u, 0xc0b40000u, 0xc09c0000u, 0xc0840000u, 0xc0580000u, 0xc0280000u,
    0xbff00000u, 0xbf900000u, 0xbec00000u, 0x3ec00000u, 0x3f900000u, 0x3ff00000u,
    0x40280000u, 0x40580000u, 0x40840000u, 0x409c0000u, 0x40b40000u, 0x40cc0000u,
    0x40e40000u, 0x40fc0000u, 0x410a0000u, 0x41160000u, 0x41220000u, 0x412e0000u,
    0x413a0000u, 0x41460000u, 0x41520000u, 0x415e0000u, 0x416a0000u, 0x41760000u,
    0x41810000u,
};

/* Evenly spaced positive log arguments: 0.0703125 through 5.3203125 by 0.125. */
static const uint32_t s_vfpu_trans_log_domain[VFPU_TRANS_DOMAIN_COUNT] = {
    0x3d900000u, 0x3e480000u, 0x3ea40000u, 0x3ee40000u, 0x3f120000u, 0x3f320000u,
    0x3f520000u, 0x3f720000u, 0x3f890000u, 0x3f990000u, 0x3fa90000u, 0x3fb90000u,
    0x3fc90000u, 0x3fd90000u, 0x3fe90000u, 0x3ff90000u, 0x40048000u, 0x400c8000u,
    0x40148000u, 0x401c8000u, 0x40248000u, 0x402c8000u, 0x40348000u, 0x403c8000u,
    0x40448000u, 0x404c8000u, 0x40548000u, 0x405c8000u, 0x40648000u, 0x406c8000u,
    0x40748000u, 0x407c8000u, 0x40824000u, 0x40864000u, 0x408a4000u, 0x408e4000u,
    0x40924000u, 0x40964000u, 0x409a4000u, 0x409e4000u, 0x40a24000u, 0x40a64000u,
    0x40aa4000u,
};

/* Evenly spaced positive square-root/reciprocal-root inputs share log's domain. */
static const uint32_t s_vfpu_trans_root_domain[VFPU_TRANS_DOMAIN_COUNT] = {
    0x3d900000u, 0x3e480000u, 0x3ea40000u, 0x3ee40000u, 0x3f120000u, 0x3f320000u,
    0x3f520000u, 0x3f720000u, 0x3f890000u, 0x3f990000u, 0x3fa90000u, 0x3fb90000u,
    0x3fc90000u, 0x3fd90000u, 0x3fe90000u, 0x3ff90000u, 0x40048000u, 0x400c8000u,
    0x40148000u, 0x401c8000u, 0x40248000u, 0x402c8000u, 0x40348000u, 0x403c8000u,
    0x40448000u, 0x404c8000u, 0x40548000u, 0x405c8000u, 0x40648000u, 0x406c8000u,
    0x40748000u, 0x407c8000u, 0x40824000u, 0x40864000u, 0x408a4000u, 0x408e4000u,
    0x40924000u, 0x40964000u, 0x409a4000u, 0x409e4000u, 0x40a24000u, 0x40a64000u,
    0x40aa4000u,
};

/* Evenly spaced reciprocal inputs: -2.5625 through +2.6875 by 0.125. */
static const uint32_t s_vfpu_trans_recip_domain[VFPU_TRANS_DOMAIN_COUNT] = {
    0xc0240000u, 0xc01c0000u, 0xc0140000u, 0xc00c0000u, 0xc0040000u, 0xbff80000u,
    0xbfe80000u, 0xbfd80000u, 0xbfc80000u, 0xbfb80000u, 0xbfa80000u, 0xbf980000u,
    0xbf880000u, 0xbf700000u, 0xbf500000u, 0xbf300000u, 0xbf100000u, 0xbee00000u,
    0xbea00000u, 0xbe400000u, 0xbd800000u, 0x3d800000u, 0x3e400000u, 0x3ea00000u,
    0x3ee00000u, 0x3f100000u, 0x3f300000u, 0x3f500000u, 0x3f700000u, 0x3f880000u,
    0x3f980000u, 0x3fa80000u, 0x3fb80000u, 0x3fc80000u, 0x3fd80000u, 0x3fe80000u,
    0x3ff80000u, 0x40040000u, 0x400c0000u, 0x40140000u, 0x401c0000u, 0x40240000u,
    0x402c0000u,
};

/* Evenly spaced VASIN inputs: -0.640625 through +0.671875 by 0.03125. */
static const uint32_t s_vfpu_trans_asin_domain[VFPU_TRANS_DOMAIN_COUNT] = {
    0xbf240000u, 0xbf1c0000u, 0xbf140000u, 0xbf0c0000u, 0xbf040000u, 0xbef80000u,
    0xbee80000u, 0xbed80000u, 0xbec80000u, 0xbeb80000u, 0xbea80000u, 0xbe980000u,
    0xbe880000u, 0xbe700000u, 0xbe500000u, 0xbe300000u, 0xbe100000u, 0xbde00000u,
    0xbda00000u, 0xbd400000u, 0xbc800000u, 0x3c800000u, 0x3d400000u, 0x3da00000u,
    0x3de00000u, 0x3e100000u, 0x3e300000u, 0x3e500000u, 0x3e700000u, 0x3e880000u,
    0x3e980000u, 0x3ea80000u, 0x3eb80000u, 0x3ec80000u, 0x3ed80000u, 0x3ee80000u,
    0x3ef80000u, 0x3f040000u, 0x3f0c0000u, 0x3f140000u, 0x3f1c0000u, 0x3f240000u,
    0x3f2c0000u,
};

typedef uint32_t (*vfpu_transcendental_fn)(uint32_t input);

#define VFPU_TRANS_OP(name, opcode)                                      \
    static uint32_t vfpu_trans_##name(uint32_t input) {                  \
        uint32_t result;                                                 \
        __asm__ volatile(                                                \
            "mtv %1, S000\n"                                             \
            opcode " S002, S000\n"                                       \
            "mfv %0, S002\n"                                             \
            : "=r"(result) : "r"(input) : "memory");                    \
        return result;                                                   \
    }

VFPU_TRANS_OP(vsin, "vsin.s")
VFPU_TRANS_OP(vcos, "vcos.s")
VFPU_TRANS_OP(vexp2, "vexp2.s")
VFPU_TRANS_OP(vlog2, "vlog2.s")
VFPU_TRANS_OP(vrsq, "vrsq.s")
VFPU_TRANS_OP(vrcp, "vrcp.s")
VFPU_TRANS_OP(vsqrt, "vsqrt.s")
VFPU_TRANS_OP(vasin, "vasin.s")
VFPU_TRANS_OP(vnrcp, "vnrcp.s")
VFPU_TRANS_OP(vnsin, "vnsin.s")
VFPU_TRANS_OP(vrexp2, "vrexp2.s")

#undef VFPU_TRANS_OP

struct vfpu_transcendental_op {
    const char *name;
    vfpu_transcendental_fn apply;
    const uint32_t *specials;
    const uint32_t *domain;
};

static const struct vfpu_transcendental_op s_vfpu_transcendental_ops[VFPU_TRANS_OP_COUNT] = {
    {"vsin", vfpu_trans_vsin, s_vfpu_trans_specials, s_vfpu_trans_angle_domain},
    {"vcos", vfpu_trans_vcos, s_vfpu_trans_specials, s_vfpu_trans_angle_domain},
    {"vexp2", vfpu_trans_vexp2, s_vfpu_trans_specials, s_vfpu_trans_exp_domain},
    {"vlog2", vfpu_trans_vlog2, s_vfpu_trans_specials, s_vfpu_trans_log_domain},
    {"vrsq", vfpu_trans_vrsq, s_vfpu_trans_specials, s_vfpu_trans_root_domain},
    {"vrcp", vfpu_trans_vrcp, s_vfpu_trans_specials, s_vfpu_trans_recip_domain},
    {"vsqrt", vfpu_trans_vsqrt, s_vfpu_trans_specials, s_vfpu_trans_root_domain},
    {"vasin", vfpu_trans_vasin, s_vfpu_trans_asin_specials, s_vfpu_trans_asin_domain},
    {"vnrcp", vfpu_trans_vnrcp, s_vfpu_trans_specials, s_vfpu_trans_recip_domain},
    {"vnsin", vfpu_trans_vnsin, s_vfpu_trans_specials, s_vfpu_trans_angle_domain},
    {"vrexp2", vfpu_trans_vrexp2, s_vfpu_trans_specials, s_vfpu_trans_exp_domain},
};

static uint32_t s_vfpu_transcendental_observed[VFPU_TRANS_OP_COUNT]
                                               [VFPU_TRANS_INPUT_COUNT];

_Static_assert(DEFERRED_MAX_RECORDS >= VFPU_TRANS_RECORD_COUNT + 1u,
               "VFPU transcendental records fit the deferred buffer");
_Static_assert(DEFERRED_MAX_OUT >= VFPU_TRANS_CHUNK_SIZE,
               "VFPU transcendental chunk fits each deferred record");

static void run_vfpu_transcendental_corpus(int emulated) {
    __asm__ volatile("ctc1 $0, $31" ::: "memory");
    probe_step(emulated, "vfpu-transcendental-corpus", "cells");

    for (uint32_t op = 0; op < VFPU_TRANS_OP_COUNT; op++) {
        const struct vfpu_transcendental_op *entry = &s_vfpu_transcendental_ops[op];
        for (uint32_t index = 0; index < VFPU_TRANS_INPUT_COUNT; index++) {
            const uint32_t input = index < VFPU_TRANS_SPECIAL_COUNT
                ? entry->specials[index]
                : entry->domain[index - VFPU_TRANS_SPECIAL_COUNT];
            s_vfpu_transcendental_observed[op][index] = entry->apply(input);
        }
    }

    for (uint32_t op = 0; op < VFPU_TRANS_OP_COUNT; op++) {
        const struct vfpu_transcendental_op *entry = &s_vfpu_transcendental_ops[op];
        for (uint32_t chunk = 0; chunk < VFPU_TRANS_CHUNK_COUNT; chunk++) {
            const uint32_t first = chunk * VFPU_TRANS_CHUNK_SIZE;
            uint32_t count = VFPU_TRANS_INPUT_COUNT - first;
            uint32_t out[VFPU_TRANS_CHUNK_SIZE];
            if (count > VFPU_TRANS_CHUNK_SIZE) {
                count = VFPU_TRANS_CHUNK_SIZE;
            }
            for (uint32_t word = 0; word < count; word++) {
                out[word] = s_vfpu_transcendental_observed[op][first + word];
            }
            char case_id[48];
            snprintf(case_id, sizeof(case_id), "%s-chunk-%02u", entry->name,
                     (unsigned int)chunk);
            defer_record(case_id, "PASS", first, out, count);
        }
    }
    const uint32_t done = VFPU_TRANS_RECORD_COUNT;
    defer_record("vfpu-transcendental-corpus-done", "PASS", 0u, &done, 1);
    flush_deferred(emulated, "PSP-VFPU-TRANSCENDENTAL-001");
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_TEARDOWN_TEST
/* Retired diagnostic: self-deleting main bypassed the CRT stop handshake.
   Keep the case name buildable while reporting the unsupported experiment. */
static void run_teardown_test(int emulated) {
    const uint32_t self = (uint32_t)sceKernelGetThreadId();
    const uint32_t out[] = {self};
    emit_record_extended(emulated, "PSP-TEARDOWN-001", "exitdelete-main",
                         "SKIP", self, out, 1);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_IO_MATRIX
/* 6 measurement cells + 1 completion sentinel. */
_Static_assert(DEFERRED_MAX_RECORDS >= 7, "io-matrix needs 7 deferred slots");

static void run_io_matrix(int emulated) {
    const char *test_path = "host0:/test_io_matrix.tmp";
    uint32_t out[6];

    /* Cell 1: io-open-create */
    memset(out, 0xFF, sizeof(out));
    SceUID fd = sceIoOpen(test_path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
    out[0] = (uint32_t)fd;
    defer_record("io-open-create",
                 fd >= 0 ? "PASS" : "FAIL", (uint32_t)fd, out, 1);

    if (fd >= 0) {
        /* Cell 2: io-write */
        memset(out, 0xFF, sizeof(out));
        uint8_t wbuf[64];
        memset(wbuf, 0x5A, sizeof(wbuf));
        int written = sceIoWrite(fd, wbuf, sizeof(wbuf));
        int close_rc = sceIoClose(fd);
        out[0] = (uint32_t)written;
        out[1] = (uint32_t)close_rc;
        defer_record("io-write",
                     (written == 64 && close_rc == 0) ? "PASS" : "FAIL",
                     (uint32_t)written, out, 2);
    }

    /* Cell 3: io-read-verify */
    memset(out, 0xFF, sizeof(out));
    fd = sceIoOpen(test_path, PSP_O_RDONLY, 0777);
    if (fd >= 0) {
        uint8_t rbuf[64];
        memset(rbuf, 0, sizeof(rbuf));
        int nread = sceIoRead(fd, rbuf, sizeof(rbuf));
        int match = 1;
        for (int i = 0; i < 64; i++) {
            if (rbuf[i] != 0x5A) { match = 0; break; }
        }
        out[0] = (uint32_t)nread;
        out[1] = (uint32_t)match;
        defer_record("io-read-verify",
                     (nread == 64 && match) ? "PASS" : "FAIL",
                     (uint32_t)nread, out, 2);

        /* Cell 4: io-lseek */
        memset(out, 0xFF, sizeof(out));
        SceOff s_set = sceIoLseek(fd, 32, PSP_SEEK_SET);
        SceOff s_cur = sceIoLseek(fd, -16, PSP_SEEK_CUR);
        SceOff s_end = sceIoLseek(fd, 0, PSP_SEEK_END);
        sceIoClose(fd);
        out[0] = (uint32_t)s_set;
        out[1] = (uint32_t)s_cur;
        out[2] = (uint32_t)s_end;
        defer_record("io-lseek",
                     (s_set == 32 && s_cur == 16 && s_end == 64) ? "PASS" : "FAIL",
                     (uint32_t)s_end, out, 3);
    } else {
        out[0] = (uint32_t)fd;
        defer_record("io-read-verify", "FAIL", (uint32_t)fd, out, 1);
    }

    /* Cell 5: io-append */
    memset(out, 0xFF, sizeof(out));
    fd = sceIoOpen(test_path, PSP_O_WRONLY | PSP_O_APPEND, 0777);
    if (fd >= 0) {
        uint8_t abuf[32];
        memset(abuf, 0xA5, sizeof(abuf));
        int app_written = sceIoWrite(fd, abuf, sizeof(abuf));
        sceIoClose(fd);

        fd = sceIoOpen(test_path, PSP_O_RDONLY, 0777);
        SceOff total_sz = sceIoLseek(fd, 0, PSP_SEEK_END);
        sceIoClose(fd);
        out[0] = (uint32_t)app_written;
        out[1] = (uint32_t)total_sz;
        defer_record("io-append",
                     (app_written == 32 && total_sz == 96) ? "PASS" : "FAIL",
                     (uint32_t)total_sz, out, 2);
    } else {
        out[0] = (uint32_t)fd;
        defer_record("io-append", "FAIL", (uint32_t)fd, out, 1);
    }

    /* Cell 6: io-errors & cleanup */
    memset(out, 0xFF, sizeof(out));
    SceUID bad_open = sceIoOpen("host0:/__nonexistent_file_matrix_xyz__.tmp", PSP_O_RDONLY, 0777);
    int bad_read = sceIoRead(-1, out, 4);
    int rem_rc = sceIoRemove(test_path);
    out[0] = (uint32_t)bad_open;
    out[1] = (uint32_t)bad_read;
    out[2] = (uint32_t)rem_rc;
    defer_record("io-errors",
                 (bad_open < 0 && bad_read < 0 && rem_rc == 0) ? "PASS" : "FAIL",
                 (uint32_t)bad_open, out, 3);

    /* Every IoFileMgr measurement is now complete.  The completion sentinel
       carries the number of semantic records actually captured, so a truncated
       transport is detectable against the emitted stream length. */
    const uint32_t done_out[1] = {(uint32_t)s_deferred_count};
    defer_record("io-done", "PASS", 0, done_out, 1);

    flush_deferred(emulated, "PSP-IO-001");
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_AUDIO_QUERY
#define AUDIO_QUERY_SAMPLES 512
#define AUDIO_QUERY_BLOCKS 2
#define AUDIO_NOT_CAPTURED 0xffffffffu

static int16_t s_audio_silence[AUDIO_QUERY_SAMPLES * 2]
    __attribute__((aligned(64)));

static void audio_defer(int emulated, const char *case_id, const char *status,
                        uint32_t result, const uint32_t *out, size_t out_count) {
    (void)emulated;
    defer_record(case_id, status, result, out, out_count);
}

static void run_audio_query(int emulated) {
    uint32_t out[8];
    memset(s_audio_silence, 0, sizeof(s_audio_silence));

    const int channel = sceAudioChReserve(
        0, AUDIO_QUERY_SAMPLES, PSP_AUDIO_FORMAT_STEREO);
    out[0] = (uint32_t)channel;
    out[1] = AUDIO_QUERY_SAMPLES;
    out[2] = PSP_AUDIO_FORMAT_STEREO;
    audio_defer(emulated, "audio-ch-reserve", channel < 0 ? "FAIL" : "PASS",
                channel, out, 3);

    const int rest0_before = channel < 0 ? (int)AUDIO_NOT_CAPTURED
        : sceAudioGetChannelRestLen(channel);
    const int rest1_before = channel < 0 ? (int)AUDIO_NOT_CAPTURED
        : sceAudioGetChannelRestLength(channel);
    out[0] = (uint32_t)rest0_before;
    out[1] = (uint32_t)rest1_before;
    audio_defer(emulated, "audio-ch-query-before", channel < 0 ? "SKIP" : "PASS",
                0, out, 2);

    for (uint32_t block = 0; block < AUDIO_QUERY_BLOCKS; ++block) {
        char case_id[48];
        snprintf(case_id, sizeof(case_id), "audio-ch-output-blocking-%u",
                 (unsigned int)block);
        if (channel < 0) {
            for (size_t i = 0; i < 7; ++i) out[i] = AUDIO_NOT_CAPTURED;
            audio_defer(emulated, case_id, "SKIP", AUDIO_NOT_CAPTURED, out, 7);
            continue;
        }
        const int rest0_pre = sceAudioGetChannelRestLen(channel);
        const int rest1_pre = sceAudioGetChannelRestLength(channel);
        const uint32_t start = sceKernelGetSystemTimeLow();
        const int rc = sceAudioOutputBlocking(
            channel, PSP_AUDIO_VOLUME_MAX, s_audio_silence);
        const uint32_t elapsed = (uint32_t)(sceKernelGetSystemTimeLow() - start);
        const int rest0_post = sceAudioGetChannelRestLen(channel);
        const int rest1_post = sceAudioGetChannelRestLength(channel);
        out[0] = elapsed;
        out[1] = (uint32_t)rest0_pre;
        out[2] = (uint32_t)rest1_pre;
        out[3] = (uint32_t)rest0_post;
        out[4] = (uint32_t)rest1_post;
        out[5] = AUDIO_QUERY_SAMPLES;
        out[6] = (uint32_t)channel;
        audio_defer(emulated, case_id, "PASS", rc, out, 7);
    }

    const uint32_t rest0_after = channel < 0 ? AUDIO_NOT_CAPTURED
        : (uint32_t)sceAudioGetChannelRestLen(channel);
    const uint32_t rest1_after = channel < 0 ? AUDIO_NOT_CAPTURED
        : (uint32_t)sceAudioGetChannelRestLength(channel);
    out[0] = rest0_after;
    out[1] = rest1_after;
    audio_defer(emulated, "audio-ch-query-after", channel < 0 ? "SKIP" : "PASS",
                0, out, 2);

    const uint32_t channel_release = channel < 0 ? AUDIO_NOT_CAPTURED
        : (uint32_t)sceAudioChRelease(channel);
    const int released = channel >= 0 && (int32_t)channel_release >= 0;
    out[0] = channel_release;
    audio_defer(emulated, "audio-ch-release",
                channel < 0 ? "SKIP" : released ? "PASS" : "FAIL",
                channel_release, out, 1);

    /* The just-released channel: what a query on it returns after release. A
     * refused release leaves the channel live, so nothing is measured then. */
    out[0] = !released ? AUDIO_NOT_CAPTURED
        : (uint32_t)sceAudioGetChannelRestLen(channel);
    out[1] = !released ? AUDIO_NOT_CAPTURED
        : (uint32_t)sceAudioGetChannelRestLength(channel);
    audio_defer(emulated, "audio-ch-query-released", released ? "PASS" : "SKIP",
                0, out, 2);

    const int out2 = sceAudioOutput2Reserve(AUDIO_QUERY_SAMPLES);
    out[0] = (uint32_t)out2;
    out[1] = AUDIO_QUERY_SAMPLES;
    audio_defer(emulated, "audio-out2-reserve", out2 < 0 ? "FAIL" : "PASS",
                out2, out, 2);

    const int out2_rest_before = sceAudioOutput2GetRestSample();
    out[0] = (uint32_t)out2_rest_before;
    audio_defer(emulated, "audio-out2-query-before", "PASS", 0, out, 1);

    if (out2 < 0) {
        for (size_t i = 0; i < 4; ++i) out[i] = AUDIO_NOT_CAPTURED;
        audio_defer(emulated, "audio-out2-output-blocking", "SKIP",
                    AUDIO_NOT_CAPTURED, out, 4);
    } else {
        const uint32_t start = sceKernelGetSystemTimeLow();
        const int rc = sceAudioOutput2OutputBlocking(
            PSP_AUDIO_VOLUME_MAX, s_audio_silence);
        const uint32_t elapsed = (uint32_t)(sceKernelGetSystemTimeLow() - start);
        out[0] = elapsed;
        out[1] = (uint32_t)out2_rest_before;
        out[2] = (uint32_t)sceAudioOutput2GetRestSample();
        out[3] = AUDIO_QUERY_SAMPLES;
        audio_defer(emulated, "audio-out2-output-blocking", "PASS", rc, out, 4);
    }

    out[0] = (uint32_t)sceAudioOutput2GetRestSample();
    audio_defer(emulated, "audio-out2-query-after", out2 < 0 ? "SKIP" : "PASS",
                0, out, 1);
    /* Measured on PSP-3001 6.6.1: releasing while samples are still queued returns
     * 0x80268002 (busy) and leaves Output2 reserved. Drain first, bounded at 100 ms. */
    uint32_t drain_waits = 0;
    while (out2 >= 0 && sceAudioOutput2GetRestSample() > 0 && drain_waits < 100u) {
        sceKernelDelayThread(1000);
        ++drain_waits;
    }
    const uint32_t out2_release = out2 < 0 ? AUDIO_NOT_CAPTURED
        : (uint32_t)sceAudioOutput2Release();
    out[0] = out2_release;
    audio_defer(emulated, "audio-out2-release",
                out2 < 0 ? "SKIP" : (int32_t)out2_release >= 0 ? "PASS" : "FAIL",
                out2_release, out, 1);

    const int src = sceAudioSRCChReserve(AUDIO_QUERY_SAMPLES, 44100, 2);
    const uint32_t src_release = src < 0 ? AUDIO_NOT_CAPTURED
        : (uint32_t)sceAudioSRCChRelease();
    out[0] = (uint32_t)src;
    out[1] = src_release;
    audio_defer(emulated, "audio-src-reserve", src < 0 ? "FAIL" : "PASS",
                src, out, 2);

    uint32_t done_out[1] = {13u};
    defer_record("audio-done", "PASS", 0, done_out, 1);
    flush_deferred(emulated, "PSP-AUDIO-001");
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_GE_NAN
#define GE_NAN_WIDTH 480u
#define GE_NAN_STRIDE 512u
#define GE_NAN_HEIGHT 272u
#define GE_NAN_BG 0xff203040u
#define GE_NAN_PIXELS (GE_NAN_STRIDE * GE_NAN_HEIGHT)

struct ge_nan_input {
    const char *name;
    uint32_t bits;
};

static const struct ge_nan_input s_ge_nan_inputs[] = {
    {"qnan", 0x7fc00000u},
    {"pinf", 0x7f800000u},
    {"ninf", 0xff800000u},
    {"nzero", 0x80000000u},
    {"denorm", 0x00000001u},
};
static uint32_t s_ge_nan_list[4096] __attribute__((aligned(64)));
static uint32_t s_ge_nan_vertices[18] __attribute__((aligned(64)));
static void *s_ge_nan_frame;

static uint32_t ge_nan_vadd_zero(uint32_t input) {
    uint32_t result;
    const uint32_t zero = 0u;
    __asm__ volatile(
        "mtv %1, S000\n"
        "mtv %2, S001\n"
        "vadd.s S002, S000, S001\n"
        "mfv %0, S002\n"
        : "=r"(result) : "r"(input), "r"(zero) : "memory");
    return result;
}

static uint32_t ge_nan_vmul_one(uint32_t input) {
    uint32_t result;
    const uint32_t one = 0x3f800000u;
    __asm__ volatile(
        "mtv %1, S000\n"
        "mtv %2, S001\n"
        "vmul.s S002, S000, S001\n"
        "mfv %0, S002\n"
        : "=r"(result) : "r"(input), "r"(one) : "memory");
    return result;
}

static uint32_t ge_nan_hash_pixels(uint32_t *changed_pixels) {
    const uintptr_t physical = (uintptr_t)sceGeEdramGetAddr()
        + (uintptr_t)s_ge_nan_frame;
    const volatile uint32_t *pixels =
        (const volatile uint32_t *)(physical | 0x40000000u);
    uint32_t hash = 2166136261u;
    uint32_t changed = 0;
    for (uint32_t y = 0; y < GE_NAN_HEIGHT; ++y) {
        for (uint32_t x = 0; x < GE_NAN_WIDTH; ++x) {
            const uint32_t pixel = pixels[y * GE_NAN_STRIDE + x];
            hash = (hash ^ pixel) * 16777619u;
            changed += pixel != GE_NAN_BG;
        }
    }
    *changed_pixels = changed;
    return hash;
}

static int ge_nan_render(uint32_t mode, uint32_t bits, int *timed_out, uint32_t *hash,
                         uint32_t *changed) {
    static const uint32_t sane_pos[9] = {
        0xbf000000u, 0xbf000000u, 0x00000000u,
        0x3f000000u, 0xbf000000u, 0x00000000u,
        0x00000000u, 0x3f000000u, 0x00000000u,
    };
    static const uint32_t sane_norm[9] = {
        0x00000000u, 0x00000000u, 0x3f800000u,
        0x00000000u, 0x00000000u, 0x3f800000u,
        0x00000000u, 0x00000000u, 0x3f800000u,
    };
    int finish_rc;
    int sync_rc;

    if (sceGuStart(GU_DIRECT, s_ge_nan_list) < 0) return -1;
    sceGuDrawBuffer(GU_PSM_8888, s_ge_nan_frame, GE_NAN_STRIDE);
    sceGuOffset(2048u - (GE_NAN_WIDTH / 2u), 2048u - (GE_NAN_HEIGHT / 2u));
    sceGuViewport(2048, 2048, GE_NAN_WIDTH, GE_NAN_HEIGHT);
    sceGuScissor(0, 0, GE_NAN_WIDTH, GE_NAN_HEIGHT);
    sceGuEnable(GU_SCISSOR_TEST);
    sceGuDisable(GU_DEPTH_TEST);
    sceGuDisable(GU_CULL_FACE);
    sceGuDisable(GU_BLEND);
    sceGuDisable(GU_TEXTURE_2D);
    sceGuDisable(GU_LIGHTING);
    sceGuClearColor(GE_NAN_BG);
    sceGuClear(GU_COLOR_BUFFER_BIT);
    sceGumMatrixMode(GU_PROJECTION);
    sceGumLoadIdentity();
    sceGumMatrixMode(GU_VIEW);
    sceGumLoadIdentity();
    sceGumMatrixMode(GU_MODEL);
    sceGumLoadIdentity();
    sceGuColor(0xffffffffu);

    if (mode == 0u) {
        static const uint32_t screen[9] = {
            0x43000000u, 0x43000000u, 0x00000000u,
            0x43700000u, 0x43000000u, 0x00000000u,
            0x43500000u, 0x43880000u, 0x00000000u,
        };
        memcpy(s_ge_nan_vertices, screen, sizeof(screen));
        /* Vertex 0's screen x: GU_TRANSFORM_2D consumes x and y, not z. */
        memcpy(&s_ge_nan_vertices[0], &bits, sizeof(bits));
        sceKernelDcacheWritebackRange(s_ge_nan_vertices,
                                      sizeof(s_ge_nan_vertices));
        sceGuDrawArray(GU_TRIANGLES,
                       GU_VERTEX_32BITF | GU_TRANSFORM_2D,
                       3, NULL, s_ge_nan_vertices);
    } else {
        for (uint32_t vertex = 0; vertex < 3u; ++vertex) {
            const uint32_t base = vertex * 6u;
            s_ge_nan_vertices[base + 0u] = sane_norm[vertex * 3u + 0u];
            s_ge_nan_vertices[base + 1u] = sane_norm[vertex * 3u + 1u];
            s_ge_nan_vertices[base + 2u] = sane_norm[vertex * 3u + 2u];
            s_ge_nan_vertices[base + 3u] = sane_pos[vertex * 3u + 0u];
            s_ge_nan_vertices[base + 4u] = sane_pos[vertex * 3u + 1u];
            s_ge_nan_vertices[base + 5u] = sane_pos[vertex * 3u + 2u];
        }
        if (mode == 1u) {
            /* Vertex 1's position x (normal is [6..8], position [9..11]). */
            s_ge_nan_vertices[6u + 3u] = bits;
            sceKernelDcacheWritebackRange(s_ge_nan_vertices,
                                          sizeof(s_ge_nan_vertices));
            sceGuDrawArray(GU_TRIANGLES,
                           GU_NORMAL_32BITF | GU_VERTEX_32BITF |
                               GU_TRANSFORM_3D,
                           3, NULL, s_ge_nan_vertices);
        } else {
            ScePspFVector3 direction = {-0.25f, -0.5f, -1.0f};
            s_ge_nan_vertices[6u] = bits;
            sceGuEnable(GU_LIGHTING);
            sceGuEnable(GU_LIGHT0);
            sceGuLight(0, GU_DIRECTIONAL, GU_DIFFUSE, &direction);
            sceGuLightColor(0, GU_DIFFUSE, 0xffffffffu);
            sceGuAmbientColor(0xff202020u);
            sceGuColorMaterial(GU_DIFFUSE);
            sceGuMaterial(GU_DIFFUSE, 0xffffffffu);
            sceKernelDcacheWritebackRange(s_ge_nan_vertices,
                                          sizeof(s_ge_nan_vertices));
            sceGuDrawArray(GU_TRIANGLES,
                           GU_NORMAL_32BITF | GU_VERTEX_32BITF |
                               GU_TRANSFORM_3D,
                           3, NULL, s_ge_nan_vertices);
        }
    }
    finish_rc = sceGuFinish();
    /* Bounded replacement for sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE),
       which blocks in sceGeDrawSync(0).  On a timeout the result is the last
       observed draw state and the queues are reset so the next cell starts
       from an idle GE. */
    const GeIdleWait drawn = ge_wait_idle(-1, GE_IDLE_DEADLINE_US);
    sync_rc = drawn.draw_state;
    *timed_out = !drawn.idle;
    if (!drawn.idle) {
        GeIdleWait after_reset;
        (void)ge_reset_queues(&after_reset);
    }
    *hash = ge_nan_hash_pixels(changed);
    return finish_rc < 0 ? finish_rc : sync_rc;
}

static void run_ge_nan(int emulated) {
    const int init_rc = sceGuInit();
    s_ge_nan_frame = guGetStaticVramBuffer(
        GE_NAN_STRIDE, GE_NAN_HEIGHT, GU_PSM_8888);
    /* guGetStaticVramBuffer returns a VRAM offset; the first buffer is offset 0, so a
     * NULL test would refuse it (measured: every render cell SKIPped on hardware). */
    /* The framebuffer must lie inside the 2 MiB of eDRAM the pixel scan reads. */
    const int ready = init_rc >= 0 &&
        (uintptr_t)s_ge_nan_frame + GE_NAN_PIXELS * 4u <= 0x00200000u;
    for (size_t i = 0; i < sizeof(s_ge_nan_inputs) / sizeof(s_ge_nan_inputs[0]); ++i) {
        const struct ge_nan_input *input = &s_ge_nan_inputs[i];
        char case_id[48];
        uint32_t out[4];
        out[0] = input->bits;
        out[1] = ge_nan_vadd_zero(input->bits);
        out[2] = ge_nan_vmul_one(input->bits);
        snprintf(case_id, sizeof(case_id), "ge-nan-vfpu-%s", input->name);
        defer_record(case_id, "PASS", 0u, out, 3);

        for (uint32_t mode = 0; mode < 3u; ++mode) {
            const char *const mode_names[] = {"screen2d", "clip3d", "litnormal"};
            uint32_t hash = 0u;
            uint32_t changed = 0u;
            int timed_out = 0;
            const int render_rc = ready
                ? ge_nan_render(mode, input->bits, &timed_out, &hash, &changed)
                : init_rc;
            out[0] = input->bits;
            out[1] = hash;
            out[2] = changed;
            out[3] = ready ? (uint32_t)render_rc : (uint32_t)init_rc;
            snprintf(case_id, sizeof(case_id), "ge-nan-%s-%s",
                     mode_names[mode], input->name);
            defer_record(case_id,
                         !ready ? "SKIP"
                         : timed_out ? "TIMEOUT"
                         : render_rc >= 0 ? "PASS" : "FAIL",
                         (uint32_t)render_rc, out, 4);
        }
    }
    /* The terminal record carries the teardown outcome: TIMEOUT, with the last
       draw state as its result, when the GE did not reach idle. */
    const GeGuTeardown gu_down = ge_gu_teardown(init_rc, -1);
    const uint32_t done_out[1] = {20u};
    defer_record("ge-nan-done", gu_down.idle ? "PASS" : "TIMEOUT",
                 (uint32_t)gu_down.draw_state, done_out, 1);
    flush_deferred(emulated, "PSP-GE-001");
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_GE_TIMING
/* GE execution time and CPU-visible completion, for the GE timing model of #1296.
 *
 * Each cell builds its display list with libpspgu in GU_SEND mode (built, not
 * enqueued), runs an untimed setup list for its GE state, then enqueues the
 * work list GT_REPS times with no stall address and the probe's own callback
 * ID.  A rep timestamps on the 1 us system timer, from just before
 * sceGeListEnQueue:
 *   - enq:  sceGeListEnQueue returned;
 *   - fin:  the finish callback ran (the callback stores its own time);
 *   - idle: the first sceGeDrawSync(1) poll that read PSP_GE_LIST_DONE.
 * The thread polls without sleeping until it has both or GT_DEADLINE_US has
 * passed.  A timeout resets the queues and is counted in the record.
 *
 * Records are emitted after each cell, outside every timed window: each rep
 * starts from an idle GE, so a host0 write never overlaps a measurement, and
 * a launch that stops part-way keeps the cells already run.
 *
 * Lists, vertices, indices, textures and the CLUT live in cached main RAM and
 * are written back before the reps; the colour and depth buffers are in eDRAM.
 * The matrix runs at 222/111 MHz and again at 333/166 MHz (CPU/bus); the boot
 * clocks are restored after the last pass.  Nothing here touches retail code
 * or data. */
#define GT_REPS 8u
#define GT_EMPTY_REPS 32u
#define GT_C_REPS 8u
#define GT_MAX_REPS 32u
#define GT_DEADLINE_US 250000u
#define GT_W 480
#define GT_H 272
#define GT_STRIDE 512
#define GT_FBP ((void *)0)
#define GT_ZBP ((void *)0x88000)
#define GT_VRAM_DST ((void *)0x04000000)
#define GT_VRAM_SRC ((void *)0x04100000)  /* 512 x 272 x 4 bytes, above the depth buffer */
#define GT_LIST_WORDS (128u * 1024u)
#define GT_SMALL_WORDS 8192u
#define GT_VTX_BYTES (1024u * 1024u)
#define GT_MAX_VERTS 18432u
#define GT_GRID_W 384  /* sprite grid: 384 x 256 px, divisible by 8, 32 and 128 */
#define GT_GRID_H 256
#define GT_LONG_PASSES 16u
#define GT_SENTINEL 0x12345678u
#define GT_COLOR_A 0xff00ff00u
#define GT_COLOR_B 0xffff0000u
#define GT_BEHAVIOUR_CONTINUE 2u  /* SIGNAL behaviour in bits 16..23 */
#define GT_SIGNAL_ID 0x5a5u

_Static_assert(GT_MAX_VERTS * 44u <= GT_VTX_BYTES,
               "eight float weights plus a float position must fit the vertex buffer");
_Static_assert(16384u * 3u * 12u <= GT_VTX_BYTES, "t6 one-pixel triangles must fit the vertex buffer");

typedef struct { uint32_t color; int16_t x, y, z, pad; } GtFlatV;     /* stride 12 */
typedef struct { int16_t u, v, x, y, z; } GtTexV;                    /* stride 10 */
typedef struct { uint32_t color; float x, y, z; } GtXfV;             /* stride 16 */

static uint32_t s_gt_list[GT_LIST_WORDS] __attribute__((aligned(64)));
static uint32_t s_gt_list_b[GT_SMALL_WORDS] __attribute__((aligned(64)));
static uint32_t s_gt_setup[GT_SMALL_WORDS] __attribute__((aligned(64)));
static uint8_t s_gt_vtx[GT_VTX_BYTES] __attribute__((aligned(64)));
static GtFlatV s_gt_strips[16] __attribute__((aligned(64)));
static GtFlatV s_gt_grid_b[2u * (GT_GRID_W / 8) * (GT_GRID_H / 8)] __attribute__((aligned(64)));
static GtTexV s_gt_tex_strips[16] __attribute__((aligned(64)));
static GtXfV s_gt_xf_strips[16] __attribute__((aligned(64)));
static uint16_t s_gt_idx[GT_MAX_VERTS] __attribute__((aligned(64)));
static uint32_t s_gt_tex[512u * 512u] __attribute__((aligned(64)));
static uint32_t s_gt_clut[256] __attribute__((aligned(64)));
static const ScePspFMatrix4 s_gt_identity = {
    {1.0f, 0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f, 0.0f},
    {0.0f, 0.0f, 1.0f, 0.0f}, {0.0f, 0.0f, 0.0f, 1.0f},
};

static int s_gt_cbid = -1;
static uint32_t s_gt_records;  /* PSP-GE-TIMING-001 records emitted before ge-timing-done */
static volatile uint32_t s_gt_fin_count;
static volatile uint32_t s_gt_fin_time[4];
static volatile uint32_t s_gt_fin_id[4];
static volatile uint32_t s_gt_sig_count;
static volatile uint32_t s_gt_sig_time;
static volatile uint32_t s_gt_sig_id;
static uint32_t s_gt_last_t0;  /* t0 of the latest gt_run */
static uint32_t s_gt_cpu_mhz;
static uint32_t s_gt_bus_mhz;
static char s_gt_clk[8];

static void gt_finish_cb(int id, void *arg) {
    (void)arg;
    const uint32_t n = s_gt_fin_count;
    if (n < 4u) {
        s_gt_fin_time[n] = sceKernelGetSystemTimeLow();
        s_gt_fin_id[n] = (uint32_t)id;
    }
    s_gt_fin_count = n + 1u;
}

static void gt_signal_cb(int id, void *arg) {
    (void)arg;
    if (!s_gt_sig_count) {
        s_gt_sig_time = sceKernelGetSystemTimeLow();
        s_gt_sig_id = (uint32_t)id;
    }
    s_gt_sig_count++;
}

typedef struct {
    uint32_t fin[GT_MAX_REPS], idle[GT_MAX_REPS], enq[GT_MAX_REPS];
    uint32_t fin2[GT_MAX_REPS];  /* second list (t15) */
    uint32_t n, timeouts, errors;
    int last_error;
} GtStats;

/* Run lists[0..count) back to back once and wait, bounded, for every finish
   callback and an idle GE.  Returns 1 on a timeout, -1 on an enqueue error. */
static int gt_run(void *const *lists, uint32_t count, uint32_t *fin, uint32_t *fin2,
                  uint32_t *idle, uint32_t *enq, int *err) {
    s_gt_fin_count = 0;
    const uint32_t t0 = sceKernelGetSystemTimeLow();
    s_gt_last_t0 = t0;
    for (uint32_t i = 0; i < count; i++) {
        const int qid = sceGeListEnQueue(lists[i], NULL, s_gt_cbid, NULL);
        if (qid < 0) {
            *err = qid;
            GeIdleWait after;
            (void)ge_reset_queues(&after);
            return -1;
        }
    }
    const uint32_t t1 = sceKernelGetSystemTimeLow();
    uint32_t t_idle = 0;
    for (;;) {
        const int ds = sceGeDrawSync(1);
        const uint32_t t = sceKernelGetSystemTimeLow();
        if (!t_idle && ds == PSP_GE_LIST_DONE) t_idle = t;
        if (t_idle && s_gt_fin_count >= count) break;
        if (t - t0 >= GT_DEADLINE_US) {
            GeIdleWait after;
            (void)ge_reset_queues(&after);
            return 1;
        }
    }
    *fin = s_gt_fin_time[0] - t0;
    if (fin2) *fin2 = count > 1u ? s_gt_fin_time[1] - t0 : 0u;
    *idle = t_idle - t0;
    *enq = t1 - t0;
    return 0;
}

static void gt_measure(void *const *lists, uint32_t count, uint32_t reps, GtStats *st) {
    memset(st, 0, sizeof(*st));
    sceKernelDcacheWritebackAll();
    for (uint32_t r = 0; r < reps; r++) {
        uint32_t fin = 0, fin2 = 0, idle = 0, enq = 0;
        int err = 0;
        const int rc = gt_run(lists, count, &fin, &fin2, &idle, &enq, &err);
        if (rc > 0) { st->timeouts++; continue; }
        if (rc < 0) { st->errors++; st->last_error = err; continue; }
        st->fin[st->n] = fin;
        st->fin2[st->n] = fin2;
        st->idle[st->n] = idle;
        st->enq[st->n] = enq;
        st->n++;
    }
}

static void gt_sort(uint32_t *v, uint32_t n) {
    for (uint32_t i = 1; i < n; i++) {
        const uint32_t x = v[i];
        uint32_t j = i;
        while (j > 0 && v[j - 1] > x) { v[j] = v[j - 1]; j--; }
        v[j] = x;
    }
}

/* min, median (mean of the middle pair for an even count) and max, in place. */
static void gt_summary(uint32_t *v, uint32_t n, uint32_t out[3]) {
    if (!n) { out[0] = out[1] = out[2] = 0xffffffffu; return; }
    gt_sort(v, n);
    out[0] = v[0];
    out[1] = (n & 1u) ? v[n / 2u] : (v[n / 2u - 1u] + v[n / 2u] + 1u) / 2u;
    out[2] = v[n - 1u];
}

/* Record layout (PSP-GE-TIMING-001 timing cells):
   out0 size parameter, out1 work units (words, vertices, pixels, bytes or
   entries; the case README names the unit per cell), out2 list bytes, out3
   reps completed, out4 timeouts, out5 enqueue errors, out6-8 fin min/med/max,
   out9-11 idle min/med/max, out12 enqueue med, out13 CPU MHz, out14 bus MHz,
   out15 last enqueue error.  All times are microseconds from just before the
   first enqueue.  The result word is the fin median. */
/* Every PSP-GE-TIMING-001 record goes through here, so the ge-timing-done
   completion record can carry the number emitted before it. */
static void gt_record(int emulated, const char *case_id, const char *status,
                      uint32_t result, const uint32_t *out, size_t count) {
    emit_record_extended(emulated, "PSP-GE-TIMING-001", case_id, status, result, out, count);
    s_gt_records++;
}

static void gt_emit(int emulated, const char *cell, uint32_t size, uint32_t units,
                    uint32_t list_bytes, GtStats *st) {
    uint32_t fin[3], idle[3], enq[3];
    gt_summary(st->fin, st->n, fin);
    gt_summary(st->idle, st->n, idle);
    gt_summary(st->enq, st->n, enq);
    const uint32_t out[16] = {
        size, units, list_bytes, st->n, st->timeouts, st->errors,
        fin[0], fin[1], fin[2], idle[0], idle[1], idle[2], enq[1],
        s_gt_cpu_mhz, s_gt_bus_mhz, (uint32_t)st->last_error,
    };
    char case_id[64];
    snprintf(case_id, sizeof(case_id), "gt-%s-%s-%u", s_gt_clk, cell, (unsigned int)size);
    gt_record(emulated, case_id, st->errors ? "FAIL" : st->timeouts ? "TIMEOUT" : "PASS",
              fin[1], out, 16);
}

static void gt_begin(uint32_t *list) { (void)sceGuStart(GU_SEND, list); }
static uint32_t gt_end(void) { return (uint32_t)sceGuFinish(); }

/* The state every cell starts from: 8888 (or 5650) colour buffer at eDRAM 0,
   16-bit depth buffer after it, full-screen viewport and scissor, identity
   matrices, and every per-pixel test, texturing and lighting off. */
static void gt_base_state(int psm) {
    sceGuDrawBuffer(psm, GT_FBP, GT_STRIDE);
    sceGuDepthBuffer(GT_ZBP, GT_STRIDE);
    sceGuOffset(2048 - (GT_W / 2), 2048 - (GT_H / 2));
    sceGuViewport(2048, 2048, GT_W, GT_H);
    sceGuDepthRange(65535, 0);
    sceGuScissor(0, 0, GT_W, GT_H);
    sceGuEnable(GU_SCISSOR_TEST);
    sceGuEnable(GU_CLIP_PLANES);
    sceGuDisable(GU_DEPTH_TEST);
    sceGuDisable(GU_ALPHA_TEST);
    sceGuDisable(GU_BLEND);
    sceGuDisable(GU_CULL_FACE);
    sceGuDisable(GU_DITHER);
    sceGuDisable(GU_FOG);
    sceGuDisable(GU_TEXTURE_2D);
    sceGuDisable(GU_LIGHTING);
    for (int l = 0; l < 4; l++) sceGuDisable(GU_LIGHT0 + l);
    sceGuDepthMask(GU_TRUE);
    sceGuShadeModel(GU_SMOOTH);
    sceGuSetMatrix(GU_PROJECTION, &s_gt_identity);
    sceGuSetMatrix(GU_VIEW, &s_gt_identity);
    sceGuSetMatrix(GU_MODEL, &s_gt_identity);
    sceGuColor(0xffffffffu);
    sceGuSendCommandi(211, 0);  /* clear mode off */
}

/* Run the setup list once, untimed; a failure is folded into the cell's record. */
static void gt_apply_setup(GtStats *setup) {
    void *lists[1] = {s_gt_setup};
    gt_measure(lists, 1, 1, setup);
}

/* Through-mode 64-px-wide strips covering the screen (8 sprites, 16 vertices). */
static void gt_prepare_strips(void) {
    for (int k = 0; k < 8; k++) {
        const int16_t x0 = (int16_t)(k * 64), x1 = (int16_t)(k == 7 ? GT_W : (k + 1) * 64);
        s_gt_strips[2 * k] = (GtFlatV){0x80ffffffu, x0, 0, 0x7fff, 0};
        s_gt_strips[2 * k + 1] = (GtFlatV){0x80ffffffu, x1, GT_H, 0x7fff, 0};
        s_gt_tex_strips[2 * k] = (GtTexV){x0, 0, x0, 0, 0};
        s_gt_tex_strips[2 * k + 1] = (GtTexV){x1, GT_H, x1, GT_H, 0};
        const float fx0 = -1.0f + 2.0f * (float)x0 / (float)GT_W;
        const float fx1 = -1.0f + 2.0f * (float)x1 / (float)GT_W;
        s_gt_xf_strips[2 * k] = (GtXfV){0xffffffffu, fx0, 1.0f, 0.0f};
        s_gt_xf_strips[2 * k + 1] = (GtXfV){0xffffffffu, fx1, -1.0f, 0.0f};
    }
}

/* Sprites of edge s px tiling the 384 x 256 grid; returns the vertex count. */
static uint32_t gt_prepare_grid(GtFlatV *v, int s, uint32_t color) {
    uint32_t n = 0;
    for (int y = 0; y < GT_GRID_H; y += s) {
        for (int x = 0; x < GT_GRID_W; x += s) {
            v[n++] = (GtFlatV){color, (int16_t)x, (int16_t)y, 0, 0};
            v[n++] = (GtFlatV){color, (int16_t)(x + s), (int16_t)(y + s), 0, 0};
        }
    }
    return n;
}

static uint32_t gt_align(uint32_t v, uint32_t a) { return (v + a - 1u) & ~(a - 1u); }
static uint32_t gt_fmt_size(uint32_t fmt) { return fmt == 1u ? 1u : fmt == 2u ? 2u : fmt == 3u ? 4u : 0u; }

static void gt_put(uint8_t *p, uint32_t size, float value) {
    if (size == 4u) { memcpy(p, &value, 4); return; }
    if (size == 2u) { const int16_t q = (int16_t)(value * 32767.0f + (value >= 0 ? 0.5f : -0.5f)); memcpy(p, &q, 2); return; }
    *(int8_t *)p = (int8_t)(value * 127.0f + (value >= 0 ? 0.5f : -0.5f));
}

/* Pack `count` transformed vertices of type vtype at the screen centre for
   tiny triangles: vertex i sits at x = (i & 1) * d, y = ((i >> 1) & 1) * d, so
   any three consecutive vertices span a non-degenerate triangle of about two
   pixels, in a list or a strip.  d is 1.5 px, or one quantum for 8-bit
   positions.  Weights are 1/n, texture coordinates 0, colour opaque white,
   normals +z.  Field order and alignment follow the GE vertex layout. */
static uint32_t gt_pack_tiny(uint32_t vtype, uint32_t count) {
    const uint32_t tf = vtype & 3u, cf = (vtype >> 2) & 7u, nf = (vtype >> 5) & 3u;
    const uint32_t pf = (vtype >> 7) & 3u, wf = (vtype >> 9) & 3u;
    const uint32_t nw = wf ? ((vtype >> 14) & 7u) + 1u : 0u;
    const uint32_t ts = gt_fmt_size(tf), ns = gt_fmt_size(nf), ps = gt_fmt_size(pf), ws = gt_fmt_size(wf);
    const uint32_t cs = cf == 7u ? 4u : cf ? 2u : 0u;
    uint32_t off = 0, align = 1;
    uint32_t ow = 0, ot = 0, oc = 0, on = 0, op = 0;
    if (ws) { off = gt_align(off, ws); ow = off; off += nw * ws; if (ws > align) align = ws; }
    if (ts) { off = gt_align(off, ts); ot = off; off += 2u * ts; if (ts > align) align = ts; }
    if (cs) { off = gt_align(off, cs); oc = off; off += cs; if (cs > align) align = cs; }
    if (ns) { off = gt_align(off, ns); on = off; off += 3u * ns; if (ns > align) align = ns; }
    off = gt_align(off, ps); op = off; off += 3u * ps; if (ps > align) align = ps;
    const uint32_t stride = gt_align(off, align);
    if (stride * count > GT_VTX_BYTES) return 0;
    const float d = ps == 1u ? 1.0f / 127.0f : 3.0f / (float)GT_W;
    memset(s_gt_vtx, 0, stride * count);
    for (uint32_t i = 0; i < count; i++) {
        uint8_t *v = s_gt_vtx + i * stride;
        for (uint32_t w = 0; w < nw; w++) gt_put(v + ow + w * ws, ws, 1.0f / (float)nw);
        if (ts) { gt_put(v + ot, ts, 0.0f); gt_put(v + ot + ts, ts, 0.0f); }
        if (cs == 4u) memset(v + oc, 0xff, 4);
        if (ns) { gt_put(v + on, ns, 0.0f); gt_put(v + on + ns, ns, 0.0f); gt_put(v + on + 2u * ns, ns, 1.0f); }
        gt_put(v + op, ps, (i & 1u) ? d : 0.0f);
        gt_put(v + op + ps, ps, ((i >> 1) & 1u) ? d : 0.0f);
        gt_put(v + op + 2u * ps, ps, 0.0f);
    }
    return stride;
}

/* One-PRIM timing cell over the shared vertex buffer: setup, build, measure, emit. */
static void gt_cell_draw(int emulated, const char *cell, uint32_t size, uint32_t units,
                         int prim, uint32_t vtype, uint32_t count, const void *indices) {
    GtStats setup, st;
    gt_apply_setup(&setup);
    gt_begin(s_gt_list);
    sceGuDrawArray(prim, (int)vtype, (int)count, indices, s_gt_vtx);
    const uint32_t bytes = gt_end();
    void *lists[1] = {s_gt_list};
    gt_measure(lists, 1, GT_REPS, &st);
    st.timeouts += setup.timeouts;
    st.errors += setup.errors;
    gt_emit(emulated, cell, size, units, bytes, &st);
}

static void gt_setup_base(int psm) {
    gt_begin(s_gt_setup);
    gt_base_state(psm);
    (void)gt_end();
}

static void gt_measure_built(int emulated, const char *cell, uint32_t size, uint32_t units,
                             uint32_t bytes, uint32_t reps) {
    GtStats setup, st;
    gt_apply_setup(&setup);
    void *lists[1] = {s_gt_list};
    gt_measure(lists, 1, reps, &st);
    st.timeouts += setup.timeouts;
    st.errors += setup.errors;
    gt_emit(emulated, cell, size, units, bytes, &st);
}

static const uint32_t s_gt_word_sizes[3] = {1024u, 4096u, 16384u};
static const uint32_t s_gt_vert_sizes[3] = {1536u, 6144u, 18432u};
static const uint32_t s_gt_counts[3] = {1u, 4u, 16u};

/* T0-T3: list overhead and non-draw command runs. */
static void gt_cells_commands(int emulated) {
    probe_step(emulated, "ge-timing", "t0-t3");
    gt_setup_base(GU_PSM_8888);
    gt_begin(s_gt_list);
    gt_measure_built(emulated, "t0-empty", 0u, 0u, gt_end(), GT_EMPTY_REPS);
    for (int s = 0; s < 3; s++) {
        const uint32_t n = s_gt_word_sizes[s];
        gt_begin(s_gt_list);
        for (uint32_t i = 0; i < n; i++) sceGuSendCommandi(0, 0);
        gt_measure_built(emulated, "t1-nop", n, n, gt_end(), GT_REPS);
        /* Material ambient, diffuse, specular and the ambient light colour:
           state writes that start no GE work. */
        static const int state_cmds[4] = {0x55, 0x56, 0x57, 0x5c};
        gt_begin(s_gt_list);
        for (uint32_t i = 0; i < n; i++) sceGuSendCommandi(state_cmds[i & 3u], 0x808080);
        gt_measure_built(emulated, "t2-state", n, n, gt_end(), GT_REPS);
        /* World-matrix uploads: one select word and twelve data words each. */
        gt_begin(s_gt_list);
        const uint32_t uploads = n / 13u;
        for (uint32_t i = 0; i < uploads; i++) sceGuSetMatrix(GU_MODEL, &s_gt_identity);
        gt_measure_built(emulated, "t3-matrix", n, uploads * 13u, gt_end(), GT_REPS);
    }
}

/* T4: clear-mode full-screen strips, colour or colour+depth, 8888 or 5650. */
static void gt_cells_clear(int emulated) {
    probe_step(emulated, "ge-timing", "t4");
    static const struct { const char *name; int psm; int flags; } variants[4] = {
        {"t4-clear-c8888", GU_PSM_8888, GU_COLOR_BUFFER_BIT},
        {"t4-clear-cz8888", GU_PSM_8888, GU_COLOR_BUFFER_BIT | GU_DEPTH_BUFFER_BIT},
        {"t4-clear-c5650", GU_PSM_5650, GU_COLOR_BUFFER_BIT},
        {"t4-clear-cz5650", GU_PSM_5650, GU_COLOR_BUFFER_BIT | GU_DEPTH_BUFFER_BIT},
    };
    for (int v = 0; v < 4; v++) {
        for (int s = 0; s < 3; s++) {
            const uint32_t count = s_gt_counts[s];
            gt_setup_base(variants[v].psm);
            gt_begin(s_gt_list);
            for (uint32_t k = 0; k < count; k++) {
                sceGuSendCommandi(211, (variants[v].flags << 8) | 1);
                sceGuDrawArray(GU_SPRITES, GU_COLOR_8888 | GU_VERTEX_16BIT | GU_TRANSFORM_2D,
                               16, NULL, s_gt_strips);
                sceGuSendCommandi(211, 0);
            }
            gt_measure_built(emulated, variants[v].name, count, count * GT_W * GT_H, gt_end(), GT_REPS);
        }
    }
}

/* T5/T6: through-mode flat sprites and one-pixel triangles, one PRIM or one per primitive. */
static void gt_cells_through(int emulated) {
    probe_step(emulated, "ge-timing", "t5-t6");
    static const int edges[3] = {8, 32, 128};
    const uint32_t vt = GU_COLOR_8888 | GU_VERTEX_16BIT | GU_TRANSFORM_2D;
    for (int s = 0; s < 3; s++) {
        const uint32_t n = gt_prepare_grid((GtFlatV *)s_gt_vtx, edges[s], GT_COLOR_A);
        gt_setup_base(GU_PSM_8888);
        gt_cell_draw(emulated, "t5-sprite", (uint32_t)edges[s], GT_GRID_W * GT_GRID_H,
                     GU_SPRITES, vt, n, NULL);
        gt_setup_base(GU_PSM_8888);
        gt_begin(s_gt_list);
        for (uint32_t i = 0; i < n; i += 2u)
            sceGuDrawArray(GU_SPRITES, (int)vt, 2, NULL, (GtFlatV *)s_gt_vtx + i);
        gt_measure_built(emulated, "t5-sprite-perprim", (uint32_t)edges[s], GT_GRID_W * GT_GRID_H,
                         gt_end(), GT_REPS);
    }
    for (int s = 0; s < 3; s++) {
        const uint32_t tris = s_gt_word_sizes[s];
        GtFlatV *v = (GtFlatV *)s_gt_vtx;
        for (uint32_t i = 0; i < tris; i++) {
            v[3 * i] = (GtFlatV){GT_COLOR_A, 240, 136, 0, 0};
            v[3 * i + 1] = (GtFlatV){GT_COLOR_A, 241, 136, 0, 0};
            v[3 * i + 2] = (GtFlatV){GT_COLOR_A, 240, 137, 0, 0};
        }
        gt_setup_base(GU_PSM_8888);
        gt_cell_draw(emulated, "t6-tri1px", tris, tris, GU_TRIANGLES, vt, 3u * tris, NULL);
        gt_setup_base(GU_PSM_8888);
        gt_begin(s_gt_list);
        for (uint32_t i = 0; i < tris; i++)
            sceGuDrawArray(GU_TRIANGLES, (int)vt, 3, NULL, v + 3u * i);
        gt_measure_built(emulated, "t6-tri1px-perprim", tris, tris, gt_end(), GT_REPS);
    }
}

/* T7-T10: transformed tiny triangles by primitive form, vertex format, lights, weights. */
static void gt_cells_transform(int emulated) {
    probe_step(emulated, "ge-timing", "t7-t10");
    const uint32_t xf = GU_VERTEX_32BITF | GU_TRANSFORM_3D;
    for (uint32_t i = 0; i < GT_MAX_VERTS; i++) s_gt_idx[i] = (uint16_t)i;
    static const struct { const char *name; uint32_t vtype; } formats[6] = {
        {"t8-pos16", GU_VERTEX_16BIT | GU_TRANSFORM_3D},
        {"t8-pos8", GU_VERTEX_8BIT | GU_TRANSFORM_3D},
        {"t8-color", GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D},
        {"t8-uv", GU_TEXTURE_32BITF | GU_VERTEX_32BITF | GU_TRANSFORM_3D},
        {"t8-normal", GU_NORMAL_32BITF | GU_VERTEX_32BITF | GU_TRANSFORM_3D},
        {"t8-full", GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_NORMAL_32BITF | GU_VERTEX_32BITF |
                        GU_TRANSFORM_3D},
    };
    for (int s = 0; s < 3; s++) {
        const uint32_t n = s_gt_vert_sizes[s];
        (void)gt_pack_tiny(xf, n);
        gt_setup_base(GU_PSM_8888);
        gt_cell_draw(emulated, "t7-list", n, n, GU_TRIANGLES, xf, n, NULL);
        gt_setup_base(GU_PSM_8888);
        gt_cell_draw(emulated, "t7-strip", n, n, GU_TRIANGLE_STRIP, xf, n, NULL);
        gt_setup_base(GU_PSM_8888);
        gt_cell_draw(emulated, "t7-indexed", n, n, GU_TRIANGLES, xf | GU_INDEX_16BIT, n, s_gt_idx);
        for (int f = 0; f < 6; f++) {
            (void)gt_pack_tiny(formats[f].vtype, n);
            gt_setup_base(GU_PSM_8888);
            gt_cell_draw(emulated, formats[f].name, n, n, GU_TRIANGLES, formats[f].vtype, n, NULL);
        }
        static const int lights[3] = {0, 1, 4};
        const uint32_t lit = GU_NORMAL_32BITF | GU_VERTEX_32BITF | GU_TRANSFORM_3D;
        (void)gt_pack_tiny(lit, n);
        for (int l = 0; l < 3; l++) {
            gt_begin(s_gt_setup);
            gt_base_state(GU_PSM_8888);
            sceGuEnable(GU_LIGHTING);
            sceGuAmbient(0xff202020u);
            for (int k = 0; k < lights[l]; k++) {
                const ScePspFVector3 dir = {-0.25f, -0.5f, -1.0f};
                sceGuEnable(GU_LIGHT0 + k);
                sceGuLight(k, GU_DIRECTIONAL, GU_DIFFUSE, &dir);
                sceGuLightColor(k, GU_DIFFUSE, 0xffffffffu);
            }
            (void)gt_end();
            char name[24];
            snprintf(name, sizeof(name), "t9-lights%d", lights[l]);
            gt_cell_draw(emulated, name, n, n, GU_TRIANGLES, lit, n, NULL);
        }
        static const uint32_t weights[3] = {1u, 4u, 8u};
        for (int w = 0; w < 3; w++) {
            const uint32_t vt = GU_WEIGHTS(weights[w]) | GU_WEIGHT_32BITF | xf;
            (void)gt_pack_tiny(vt, n);
            gt_begin(s_gt_setup);
            gt_base_state(GU_PSM_8888);
            for (uint32_t b = 0; b < weights[w]; b++) sceGuBoneMatrix(b, &s_gt_identity);
            (void)gt_end();
            char name[24];
            snprintf(name, sizeof(name), "t10-weights%u", (unsigned int)weights[w]);
            gt_cell_draw(emulated, name, n, n, GU_TRIANGLES, vt, n, NULL);
        }
    }
}

/* T11: textured full-screen strips by format, swizzle, texture size and filter. */
static void gt_cells_texture(int emulated) {
    probe_step(emulated, "ge-timing", "t11");
    static const struct { const char *name; int psm; int swizzle; } formats[9] = {
        {"5650", GU_PSM_5650, 0}, {"5650s", GU_PSM_5650, 1},
        {"8888", GU_PSM_8888, 0}, {"8888s", GU_PSM_8888, 1},
        {"t4", GU_PSM_T4, 0}, {"t4s", GU_PSM_T4, 1},
        {"t8", GU_PSM_T8, 0}, {"t8s", GU_PSM_T8, 1},
        {"dxt1", GU_PSM_DXT1, 0},
    };
    static const int sizes[2] = {64, 512};
    for (int f = 0; f < 9; f++) {
        for (int z = 0; z < 2; z++) {
            for (int filt = 0; filt < 2; filt++) {
                for (int s = 0; s < 3; s++) {
                    const uint32_t count = s_gt_counts[s];
                    gt_begin(s_gt_setup);
                    gt_base_state(GU_PSM_8888);
                    sceGuEnable(GU_TEXTURE_2D);
                    sceGuTexMode(formats[f].psm, 0, 0, formats[f].swizzle);
                    sceGuTexImage(0, sizes[z], sizes[z], sizes[z], s_gt_tex);
                    sceGuTexFunc(GU_TFX_REPLACE, GU_TCC_RGB);
                    sceGuTexFilter(filt ? GU_LINEAR : GU_NEAREST, filt ? GU_LINEAR : GU_NEAREST);
                    sceGuTexWrap(GU_REPEAT, GU_REPEAT);
                    if (formats[f].psm == GU_PSM_T4 || formats[f].psm == GU_PSM_T8) {
                        sceGuClutMode(GU_PSM_8888, 0, 0xff, 0);
                        sceGuClutLoad(formats[f].psm == GU_PSM_T4 ? 2 : 32, s_gt_clut);
                    }
                    sceGuTexFlush();
                    (void)gt_end();
                    gt_begin(s_gt_list);
                    for (uint32_t k = 0; k < count; k++)
                        sceGuDrawArray(GU_SPRITES, GU_TEXTURE_16BIT | GU_VERTEX_16BIT | GU_TRANSFORM_2D,
                                       16, NULL, s_gt_tex_strips);
                    char name[40];
                    snprintf(name, sizeof(name), "t11-%s-%d-%s", formats[f].name, sizes[z],
                             filt ? "linear" : "nearest");
                    gt_measure_built(emulated, name, count, count * GT_W * GT_H, gt_end(), GT_REPS);
                }
            }
        }
    }
}

/* T12: per-pixel state on full-screen strips. */
static void gt_cells_fill(int emulated) {
    probe_step(emulated, "ge-timing", "t12");
    for (int v = 0; v < 7; v++) {
        static const char *const names[7] = {
            "t12-base", "t12-blend", "t12-alphatest", "t12-depth", "t12-dither",
            "t12-xfbase", "t12-fog",
        };
        for (int s = 0; s < 3; s++) {
            const uint32_t count = s_gt_counts[s];
            gt_begin(s_gt_setup);
            gt_base_state(GU_PSM_8888);
            if (v == 1) {
                sceGuEnable(GU_BLEND);
                sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);
            } else if (v == 2) {
                sceGuEnable(GU_ALPHA_TEST);
                sceGuAlphaFunc(GU_GREATER, 0x10, 0xff);
            } else if (v == 3) {
                /* Depth 0 everywhere first, so GEQUAL against z 0x7fff always passes and writes. */
                sceGuSendCommandi(211, (GU_DEPTH_BUFFER_BIT << 8) | 1);
                static GtFlatV zero[16];
                for (int i = 0; i < 16; i++) { zero[i] = s_gt_strips[i]; zero[i].z = 0; }
                sceKernelDcacheWritebackRange(zero, sizeof(zero));
                sceGuDrawArray(GU_SPRITES, GU_COLOR_8888 | GU_VERTEX_16BIT | GU_TRANSFORM_2D,
                               16, NULL, zero);
                sceGuSendCommandi(211, 0);
                sceGuEnable(GU_DEPTH_TEST);
                sceGuDepthFunc(GU_GEQUAL);
                sceGuDepthMask(GU_FALSE);
            } else if (v == 4) {
                sceGuEnable(GU_DITHER);
            } else if (v == 6) {
                sceGuEnable(GU_FOG);
                sceGuFog(0.0f, 1.0f, 0xff808080u);
            }
            (void)gt_end();
            gt_begin(s_gt_list);
            for (uint32_t k = 0; k < count; k++) {
                if (v >= 5)
                    sceGuDrawArray(GU_SPRITES, GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D,
                                   16, NULL, s_gt_xf_strips);
                else
                    sceGuDrawArray(GU_SPRITES, GU_COLOR_8888 | GU_VERTEX_16BIT | GU_TRANSFORM_2D,
                                   16, NULL, s_gt_strips);
            }
            gt_measure_built(emulated, names[v], count, count * GT_W * GT_H, gt_end(), GT_REPS);
        }
    }
}

/* T13/T14: CLUT loads and block transfers. */
static void gt_cells_upload(int emulated) {
    probe_step(emulated, "ge-timing", "t13-t14");
    static const uint32_t loads[3] = {64u, 256u, 1024u};
    for (int e = 0; e < 2; e++) {
        const int blocks = e ? 32 : 2;
        for (int s = 0; s < 3; s++) {
            gt_begin(s_gt_setup);
            gt_base_state(GU_PSM_8888);
            sceGuClutMode(GU_PSM_8888, 0, 0xff, 0);
            (void)gt_end();
            gt_begin(s_gt_list);
            for (uint32_t i = 0; i < loads[s]; i++) sceGuClutLoad(blocks, s_gt_clut);
            gt_measure_built(emulated, e ? "t13-clut256" : "t13-clut16", loads[s],
                             loads[s] * (uint32_t)blocks * 8u, gt_end(), GT_REPS);
        }
    }
    static const int w[3] = {64, 256, 480}, h[3] = {64, 256, 272};
    for (int src = 0; src < 2; src++) {
        for (int s = 0; s < 3; s++) {
            gt_setup_base(GU_PSM_8888);
            gt_begin(s_gt_list);
            sceGuCopyImage(GU_PSM_8888, 0, 0, w[s], h[s], 512, src ? GT_VRAM_SRC : (void *)s_gt_tex,
                           0, 0, 512, GT_VRAM_DST);
            gt_measure_built(emulated, src ? "t14-copy-vram" : "t14-copy-ram", (uint32_t)w[s],
                             (uint32_t)(w[s] * h[s] * 4), gt_end(), GT_REPS);
        }
    }
}

/* T15: two T5 32-px lists enqueued back to back.  out6-8 are the first list's
   finish, out9-11 the second's (in place of idle), out12 the idle median. */
static void gt_cell_two_lists(int emulated) {
    probe_step(emulated, "ge-timing", "t15");
    const uint32_t n = gt_prepare_grid((GtFlatV *)s_gt_vtx, 32, GT_COLOR_A);
    const uint32_t vt = GU_COLOR_8888 | GU_VERTEX_16BIT | GU_TRANSFORM_2D;
    gt_setup_base(GU_PSM_8888);
    GtStats setup, st;
    gt_apply_setup(&setup);
    gt_begin(s_gt_list);
    sceGuDrawArray(GU_SPRITES, (int)vt, (int)n, NULL, s_gt_vtx);
    const uint32_t bytes = gt_end();
    gt_begin(s_gt_list_b);
    sceGuDrawArray(GU_SPRITES, (int)vt, (int)n, NULL, s_gt_vtx);
    (void)gt_end();
    void *lists[2] = {s_gt_list, s_gt_list_b};
    gt_measure(lists, 2, GT_REPS, &st);
    uint32_t fin[3], fin2[3], idle[3];
    gt_summary(st.fin, st.n, fin);
    gt_summary(st.fin2, st.n, fin2);
    gt_summary(st.idle, st.n, idle);
    const uint32_t out[16] = {
        32u, 2u * GT_GRID_W * GT_GRID_H, bytes, st.n, st.timeouts + setup.timeouts,
        st.errors + setup.errors, fin[0], fin[1], fin[2], fin2[0], fin2[1], fin2[2], idle[1],
        s_gt_cpu_mhz, s_gt_bus_mhz, (uint32_t)st.last_error,
    };
    char case_id[64];
    snprintf(case_id, sizeof(case_id), "gt-%s-t15-twolists-32", s_gt_clk);
    gt_record(emulated, case_id, st.errors ? "FAIL" : st.timeouts ? "TIMEOUT" : "PASS",
              fin2[1], out, 16);
}

/* The long list the completion cells share: GT_LONG_PASSES passes over the
   8-px sprite grid, the last pass in a second colour so its final pixel can be
   told from the earlier passes'.  Returns the list bytes. */
static uint32_t gt_build_long(int with_signal) {
    const uint32_t n = gt_prepare_grid((GtFlatV *)s_gt_vtx, 8, GT_COLOR_A);
    (void)gt_prepare_grid(s_gt_grid_b, 8, GT_COLOR_B);
    const uint32_t vt = GU_COLOR_8888 | GU_VERTEX_16BIT | GU_TRANSFORM_2D;
    gt_begin(s_gt_list);
    for (uint32_t p = 0; p < GT_LONG_PASSES; p++) {
        if (with_signal && p == GT_LONG_PASSES / 2u) {
            sceGuSendCommandi(14, (int)((GT_BEHAVIOUR_CONTINUE << 16) | GT_SIGNAL_ID));
            sceGuSendCommandi(12, 0);
        }
        sceGuDrawArray(GU_SPRITES, (int)vt, (int)n, NULL,
                       p + 1u == GT_LONG_PASSES ? (void *)s_gt_grid_b : (void *)s_gt_vtx);
    }
    return gt_end();
}

static void gt_emit_rep(int emulated, const char *cell, uint32_t rep, const char *status,
                        uint32_t result, const uint32_t *out, size_t count) {
    char case_id[64];
    snprintf(case_id, sizeof(case_id), "gt-%s-%s-r%u", s_gt_clk, cell, (unsigned int)rep);
    gt_record(emulated, case_id, status, result, out, count);
}

/* C1+C3: on the long list, the time the last pass's final pixel reaches eDRAM
   (read through the uncached mirror), the finish callback, and the
   sceGeListSync(qid, 1) / sceGeDrawSync(1) values from the enqueue to idle.
   out0/1 first list/draw state, out2-5 the next two list-state changes
   (value, us), out6-9 the next two draw-state changes, out10 pixel us, out11
   fin us, out12/13 list/draw state at the first poll after the callback ran,
   out14 enqueue us, out15 timed out, out16 list bytes. */
static void gt_cell_peeks(int emulated, uint32_t bytes) {
    probe_step(emulated, "ge-timing", "c1-c3");
    volatile uint32_t *pix = (volatile uint32_t *)(0x44000000u +
        (uint32_t)(((GT_GRID_H - 1) * GT_STRIDE + (GT_GRID_W - 1)) * 4));
    for (uint32_t r = 0; r < GT_C_REPS; r++) {
        uint32_t out[17];
        memset(out, 0, sizeof(out));
        out[16] = bytes;
        *pix = GT_SENTINEL;
        sceKernelDcacheWritebackAll();
        s_gt_fin_count = 0;
        const uint32_t t0 = sceKernelGetSystemTimeLow();
        const int qid = sceGeListEnQueue(s_gt_list, NULL, s_gt_cbid, NULL);
        out[14] = sceKernelGetSystemTimeLow() - t0;
        if (qid < 0) {
            out[0] = (uint32_t)qid;
            gt_emit_rep(emulated, "c13-peeks", r, "FAIL", (uint32_t)qid, out, 17);
            continue;
        }
        int pl = sceGeListSync(qid, 1), pd = sceGeDrawSync(1);
        out[0] = (uint32_t)pl;
        out[1] = (uint32_t)pd;
        uint32_t nl = 0, nd = 0, seen_fin = 0;
        for (;;) {
            const int l = sceGeListSync(qid, 1);
            const int d = sceGeDrawSync(1);
            const uint32_t t = sceKernelGetSystemTimeLow() - t0;
            if (l != pl && nl < 2u) { out[2 + 2 * nl] = (uint32_t)l; out[3 + 2 * nl] = t; nl++; }
            if (d != pd && nd < 2u) { out[6 + 2 * nd] = (uint32_t)d; out[7 + 2 * nd] = t; nd++; }
            pl = l;
            pd = d;
            if (!out[10] && (*pix & 0x00ffffffu) == (GT_COLOR_B & 0x00ffffffu)) out[10] = t;
            if (!seen_fin && s_gt_fin_count) {
                seen_fin = 1;
                out[11] = s_gt_fin_time[0] - t0;
                out[12] = (uint32_t)l;
                out[13] = (uint32_t)d;
            }
            if (out[10] && seen_fin && d == PSP_GE_LIST_DONE) break;
            if (t >= GT_DEADLINE_US) {
                GeIdleWait after;
                out[15] = 1;
                (void)ge_reset_queues(&after);
                break;
            }
        }
        gt_emit_rep(emulated, "c13-peeks", r, out[15] ? "TIMEOUT" : "PASS", out[11], out, 17);
    }
}

/* C4: a SIGNAL (behaviour CONTINUE) halfway through the long list.  out0
   signal count, out1 signal id, out2 signal us, out3 fin us, out4 fin count,
   out5 timed out. */
static void gt_cell_signal(int emulated) {
    probe_step(emulated, "ge-timing", "c4");
    const uint32_t bytes = gt_build_long(1);
    for (uint32_t r = 0; r < GT_C_REPS; r++) {
        uint32_t out[7];
        memset(out, 0, sizeof(out));
        out[6] = bytes;
        s_gt_sig_count = 0;
        uint32_t fin = 0, idle = 0, enq = 0;
        int err = 0;
        void *lists[1] = {s_gt_list};
        const int rc = gt_run(lists, 1, &fin, NULL, &idle, &enq, &err);
        const uint32_t t0 = s_gt_last_t0;
        out[0] = s_gt_sig_count;
        out[1] = s_gt_sig_id;
        out[2] = s_gt_sig_count ? s_gt_sig_time - t0 : 0u;
        out[3] = fin;
        out[4] = s_gt_fin_count;
        out[5] = rc > 0;
        gt_emit_rep(emulated, "c4-signal", r, rc < 0 ? "FAIL" : rc ? "TIMEOUT" : "PASS",
                    out[2], out, 7);
    }
}

/* C5: an empty list enqueued while the long list runs.  out0 first enqueue
   us, out1 second enqueue return us, out2/3 first/second finish us, out4 idle
   us, out5 finish count, out6 timed out. */
static void gt_cell_busy_enqueue(int emulated) {
    probe_step(emulated, "ge-timing", "c5");
    (void)gt_build_long(0);
    gt_begin(s_gt_list_b);
    (void)gt_end();
    for (uint32_t r = 0; r < GT_C_REPS; r++) {
        uint32_t out[7];
        memset(out, 0, sizeof(out));
        s_gt_fin_count = 0;
        const uint32_t t0 = sceKernelGetSystemTimeLow();
        const int qa = sceGeListEnQueue(s_gt_list, NULL, s_gt_cbid, NULL);
        out[0] = sceKernelGetSystemTimeLow() - t0;
        const int qb = qa >= 0 ? sceGeListEnQueue(s_gt_list_b, NULL, s_gt_cbid, NULL) : qa;
        out[1] = sceKernelGetSystemTimeLow() - t0;
        if (qa < 0 || qb < 0) {
            GeIdleWait after;
            (void)ge_reset_queues(&after);
            out[6] = (uint32_t)(qa < 0 ? qa : qb);
            gt_emit_rep(emulated, "c5-busyenq", r, "FAIL", out[6], out, 7);
            continue;
        }
        uint32_t t_idle = 0;
        for (;;) {
            const int d = sceGeDrawSync(1);
            const uint32_t t = sceKernelGetSystemTimeLow() - t0;
            if (!t_idle && d == PSP_GE_LIST_DONE) t_idle = t;
            if (t_idle && s_gt_fin_count >= 2u) break;
            if (t >= GT_DEADLINE_US) {
                GeIdleWait after;
                out[6] = 1;
                (void)ge_reset_queues(&after);
                break;
            }
        }
        out[2] = s_gt_fin_count > 0u ? s_gt_fin_time[0] - t0 : 0u;
        out[3] = s_gt_fin_count > 1u ? s_gt_fin_time[1] - t0 : 0u;
        out[4] = t_idle;
        out[5] = s_gt_fin_count;
        gt_emit_rep(emulated, "c5-busyenq", r, out[6] ? "TIMEOUT" : "PASS", out[1], out, 7);
    }
}

static volatile uint32_t s_gt_sync_mode;
static volatile uint32_t s_gt_sync_out[5];

/* Helper for C2/C6: enqueue the long list, then block in sceGeDrawSync(0)
   (mode 0) or sceGeListSync(qid, 0) (mode 1).  The main thread bounds the
   whole helper with sceKernelWaitThreadEnd. */
static int gt_sync_thread(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    s_gt_fin_count = 0;
    const uint32_t t0 = sceKernelGetSystemTimeLow();
    const int qid = sceGeListEnQueue(s_gt_list, NULL, s_gt_cbid, NULL);
    s_gt_sync_out[1] = sceKernelGetSystemTimeLow() - t0;
    int rc = qid;
    if (qid >= 0) rc = s_gt_sync_mode ? sceGeListSync(qid, 0) : sceGeDrawSync(0);
    s_gt_sync_out[2] = sceKernelGetSystemTimeLow() - t0;
    s_gt_sync_out[3] = s_gt_fin_count;
    s_gt_sync_out[4] = s_gt_fin_count ? s_gt_fin_time[0] - t0 : 0u;
    s_gt_sync_out[0] = (uint32_t)rc;
    return 0;
}

/* C2 (DrawSync(0)) and C6 (ListSync(qid, 0)) on the long list.  out0 sync
   result, out1 enqueue us, out2 sync return us, out3 finish count at return,
   out4 fin us, out5 sceKernelWaitThreadEnd result, out6 fin count after idle. */
static void gt_cell_blocking_sync(int emulated) {
    probe_step(emulated, "ge-timing", "c2-c6");
    (void)gt_build_long(0);
    for (uint32_t mode = 0; mode < 2u; mode++) {
        for (uint32_t r = 0; r < GT_C_REPS; r++) {
            uint32_t out[7];
            memset(out, 0, sizeof(out));
            memset((void *)s_gt_sync_out, 0, sizeof(s_gt_sync_out));
            s_gt_sync_mode = mode;
            sceKernelDcacheWritebackAll();
            const SceUID th = sceKernelCreateThread("gt-sync", gt_sync_thread, 0x18, 0x4000,
                                                    PSP_THREAD_ATTR_USER, NULL);
            int wrc = th;
            if (th >= 0 && sceKernelStartThread(th, 0, NULL) >= 0) {
                SceUInt timeout = 500000u;
                wrc = sceKernelWaitThreadEnd(th, &timeout);
            }
            if (wrc < 0) {
                GeIdleWait after;
                (void)ge_reset_queues(&after);
            }
            if (th >= 0) {
                if (wrc >= 0) (void)sceKernelDeleteThread(th);
                else (void)sceKernelTerminateDeleteThread(th);
            }
            const GeIdleWait idle = ge_wait_idle(-1, GE_IDLE_DEADLINE_US);
            for (int i = 0; i < 5; i++) out[i] = s_gt_sync_out[i];
            out[5] = (uint32_t)wrc;
            out[6] = s_gt_fin_count;
            gt_emit_rep(emulated, mode ? "c6-listsync" : "c2-drawsync", r,
                        wrc < 0 || !idle.idle ? "TIMEOUT" : "PASS", out[2], out, 7);
        }
    }
}


/* Sprites or two-triangle quads of w x h px tiling a 256 x 256 region from the
   origin; returns the vertex count. */
static uint32_t gt_prepare_tiles(GtFlatV *v, int w, int h, int quads) {
    uint32_t n = 0;
    for (int y = 0; y < 256; y += h) {
        for (int x = 0; x < 256; x += w) {
            const int16_t x0 = (int16_t)x, y0 = (int16_t)y, x1 = (int16_t)(x + w), y1 = (int16_t)(y + h);
            if (quads) {
                v[n++] = (GtFlatV){GT_COLOR_A, x0, y0, 0, 0};
                v[n++] = (GtFlatV){GT_COLOR_A, x1, y0, 0, 0};
                v[n++] = (GtFlatV){GT_COLOR_A, x0, y1, 0, 0};
                v[n++] = (GtFlatV){GT_COLOR_A, x1, y0, 0, 0};
                v[n++] = (GtFlatV){GT_COLOR_A, x1, y1, 0, 0};
                v[n++] = (GtFlatV){GT_COLOR_A, x0, y1, 0, 0};
            } else {
                v[n++] = (GtFlatV){GT_COLOR_A, x0, y0, 0, 0};
                v[n++] = (GtFlatV){GT_COLOR_A, x1, y1, 0, 0};
            }
        }
    }
    return n;
}

/* S1-S4, the second round: how fill cost depends on primitive shape, how
   vertex and raster work combine in mid-sized triangles, where the texture
   cache stops holding a texture, and whether a vertex-bound draw and a
   fill-bound draw in one list add.  The size word is the primitive count
   (S4: 0); units are pixels (S4: transformed vertices + cleared pixels). */
static void gt_cells_round2(int emulated) {
    probe_step(emulated, "ge-timing", "s1-s4");
    static const int dims[6] = {8, 16, 32, 64, 128, 256};
    const uint32_t vt = GU_COLOR_8888 | GU_VERTEX_16BIT | GU_TRANSFORM_2D;
    for (int wi = 0; wi < 6; wi++) {
        for (int hi = 0; hi < 6; hi++) {
            const uint32_t n = gt_prepare_tiles((GtFlatV *)s_gt_vtx, dims[wi], dims[hi], 0);
            char name[48];
            snprintf(name, sizeof(name), "s1-sprite-%dx%d", dims[wi], dims[hi]);
            gt_setup_base(GU_PSM_8888);
            gt_cell_draw(emulated, name, n / 2u, 65536u, GU_SPRITES, vt, n, NULL);
        }
    }
    for (int d = 0; d < 6; d++) {
        const uint32_t n = gt_prepare_tiles((GtFlatV *)s_gt_vtx, dims[d], dims[d], 1);
        char name[48];
        snprintf(name, sizeof(name), "s2-triquad-%d", dims[d]);
        gt_setup_base(GU_PSM_8888);
        gt_cell_draw(emulated, name, n / 3u, 65536u, GU_TRIANGLES, vt, n, NULL);
    }
    static const struct { const char *name; int psm; int swizzle; } formats[5] = {
        {"8888", GU_PSM_8888, 0}, {"8888s", GU_PSM_8888, 1}, {"5650", GU_PSM_5650, 0},
        {"t8", GU_PSM_T8, 0}, {"dxt1", GU_PSM_DXT1, 0},
    };
    static const int sizes[2] = {128, 256};
    for (int f = 0; f < 5; f++) {
        for (int z = 0; z < 2; z++) {
            for (int c = 0; c < 3; c++) {
                const uint32_t count = s_gt_counts[c];
                gt_begin(s_gt_setup);
                gt_base_state(GU_PSM_8888);
                sceGuEnable(GU_TEXTURE_2D);
                sceGuTexMode(formats[f].psm, 0, 0, formats[f].swizzle);
                sceGuTexImage(0, sizes[z], sizes[z], sizes[z], s_gt_tex);
                sceGuTexFunc(GU_TFX_REPLACE, GU_TCC_RGB);
                sceGuTexFilter(GU_NEAREST, GU_NEAREST);
                sceGuTexWrap(GU_REPEAT, GU_REPEAT);
                if (formats[f].psm == GU_PSM_T8) {
                    sceGuClutMode(GU_PSM_8888, 0, 0xff, 0);
                    sceGuClutLoad(32, s_gt_clut);
                }
                sceGuTexFlush();
                (void)gt_end();
                gt_begin(s_gt_list);
                for (uint32_t k = 0; k < count; k++)
                    sceGuDrawArray(GU_SPRITES, GU_TEXTURE_16BIT | GU_VERTEX_16BIT | GU_TRANSFORM_2D,
                                   16, NULL, s_gt_tex_strips);
                char name[40];
                snprintf(name, sizeof(name), "s3-tex-%s-%d", formats[f].name, sizes[z]);
                gt_measure_built(emulated, name, count, count * GT_W * GT_H, gt_end(), GT_REPS);
            }
        }
    }
    /* S4: 6144 tiny transformed vertices, then four 8888 colour clears, in one list. */
    const uint32_t xf = GU_VERTEX_32BITF | GU_TRANSFORM_3D;
    (void)gt_pack_tiny(xf, 6144u);
    gt_setup_base(GU_PSM_8888);
    gt_begin(s_gt_list);
    sceGuDrawArray(GU_TRIANGLES, (int)xf, 6144, NULL, s_gt_vtx);
    for (int k = 0; k < 4; k++) {
        sceGuSendCommandi(211, (GU_COLOR_BUFFER_BIT << 8) | 1);
        sceGuDrawArray(GU_SPRITES, GU_COLOR_8888 | GU_VERTEX_16BIT | GU_TRANSFORM_2D, 16, NULL, s_gt_strips);
        sceGuSendCommandi(211, 0);
    }
    gt_measure_built(emulated, "s4-mix-vertex-fill", 0u, 6144u + 4u * GT_W * GT_H, gt_end(), GT_REPS);
}

static void gt_pass(int emulated, int pll, int cpu, int bus) {
    const int rc = scePowerSetClockFrequency(pll, cpu, bus);
    s_gt_cpu_mhz = (uint32_t)scePowerGetCpuClockFrequencyInt();
    s_gt_bus_mhz = (uint32_t)scePowerGetBusClockFrequencyInt();
    snprintf(s_gt_clk, sizeof(s_gt_clk), "b%u", (unsigned int)bus);
    if (rc < 0 || s_gt_bus_mhz != (uint32_t)bus) {
        const uint32_t out[3] = {(uint32_t)rc, s_gt_cpu_mhz, s_gt_bus_mhz};
        char case_id[32];
        snprintf(case_id, sizeof(case_id), "gt-%s-clock", s_gt_clk);
        gt_record(emulated, case_id, "SKIP", (uint32_t)rc, out, 3);
        return;
    }
    gt_cells_commands(emulated);
    gt_cells_clear(emulated);
    gt_cells_through(emulated);
    gt_cells_transform(emulated);
    gt_cells_texture(emulated);
    gt_cells_fill(emulated);
    gt_cells_upload(emulated);
    gt_cell_two_lists(emulated);
    gt_cells_round2(emulated);
    gt_setup_base(GU_PSM_8888);
    {
        GtStats setup;
        gt_apply_setup(&setup);
    }
    gt_cell_peeks(emulated, gt_build_long(0));
    gt_cell_signal(emulated);
    gt_cell_busy_enqueue(emulated);
    gt_cell_blocking_sync(emulated);
}

static void run_ge_timing(int emulated) {
    const int boot_cpu = scePowerGetCpuClockFrequencyInt();
    const int boot_bus = scePowerGetBusClockFrequencyInt();
    /* Static buffers were zeroed through the cache; write those lines back and
       drop them so no later eviction lands on a list libpspgu writes. */
    sceKernelDcacheWritebackInvalidateAll();
    const int init_rc = sceGuInit();
    PspGeCallbackData cb;
    memset(&cb, 0, sizeof(cb));
    cb.signal_func = gt_signal_cb;
    cb.finish_func = gt_finish_cb;
    s_gt_cbid = sceGeSetCallback(&cb);
    {
        const uint32_t out[4] = {(uint32_t)init_rc, (uint32_t)s_gt_cbid, (uint32_t)boot_cpu,
                                 (uint32_t)boot_bus};
        gt_record(emulated, "gt-setup", init_rc >= 0 && s_gt_cbid >= 0 ? "PASS" : "FAIL", 0u,
                  out, 4);
    }
    uint32_t passes = 0;
    if (init_rc >= 0 && s_gt_cbid >= 0) {
        for (uint32_t i = 0; i < 512u * 512u; i++) s_gt_tex[i] = i * 2654435761u;
        for (uint32_t i = 0; i < 256u; i++) s_gt_clut[i] = 0xff000000u | (i * 0x010203u);
        gt_prepare_strips();
        /* VRAM-to-VRAM transfer source: fill it once through the uncached mirror. */
        volatile uint32_t *src = (volatile uint32_t *)((uintptr_t)GT_VRAM_SRC | 0x40000000u);
        for (uint32_t i = 0; i < 512u * 272u; i++) src[i] = i;
        sceKernelDcacheWritebackAll();
        gt_pass(emulated, 222, 222, 111);
        passes++;
        gt_pass(emulated, 333, 333, 166);
        passes++;
    }
    /* Reached on every path once sceGuInit has run, whether or not the
       callback registration or the passes succeeded. */
    const GeGuTeardown gu_down = ge_gu_teardown(init_rc, s_gt_cbid);
    s_gt_cbid = -1;
    {
        uint32_t out[GE_GU_TEARDOWN_OUTS];
        ge_gu_teardown_outs(&gu_down, out);
        gt_record(emulated, "gt-gu-teardown", gu_down.idle ? "PASS" : "TIMEOUT",
                  (uint32_t)gu_down.draw_state, out, GE_GU_TEARDOWN_OUTS);
    }
    const int restore_rc = scePowerSetClockFrequency(boot_cpu, boot_cpu, boot_bus);
    const uint32_t done_out[4] = {passes, (uint32_t)restore_rc,
                                  (uint32_t)scePowerGetCpuClockFrequencyInt(),
                                  (uint32_t)scePowerGetBusClockFrequencyInt()};
    gt_record(emulated, "gt-done", restore_rc >= 0 ? "PASS" : "FAIL", passes, done_out, 4);
    /* Stream completion: out0 is the number of records above, which the runner
       checks against the ordered contract in tools/psp_oracle/parse_golden.py. */
    const uint32_t records = s_gt_records;
    emit_record_extended(emulated, "PSP-GE-TIMING-001", "ge-timing-done", "PASS", 0u,
                         &records, 1);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_VRAM_MIRROR
_Static_assert(DEFERRED_MAX_RECORDS == VRAM_MIRROR_SEMANTIC_RECORDS + 1u,
               "VRAM mirror stream must fit its deferred record buffer");
_Static_assert(VRAM_MIRROR_CPU_SAMPLE_WORD_COUNT == 4134u,
               "VRAM mirror sample set must include every requested position");
_Static_assert(VRAM_MIRROR_CPU_SAMPLE_CHUNK_COUNT == 517u,
               "VRAM mirror sample chunk count must match the host protocol");
_Static_assert(VRAM_MIRROR_DEPTH_ROW_CHUNK_COUNT == 16u,
               "VRAM mirror depth rows must be split into bounded chunks");
_Static_assert(VRAM_MIRROR_COLOR_ROW_CHUNK_COUNT == 8u,
               "VRAM mirror color rows must be split into bounded chunks");
_Static_assert(VRAM_MIRROR_SEMANTIC_RECORDS == 725u,
               "VRAM mirror record count must match the host protocol");
_Static_assert(VRAM_MIRROR_WRITE_OFFSET_2 < 0x00100000u,
               "VRAM mirror marker alias bits must not overlap sample offsets");
_Static_assert(VRAM_MIRROR_CPU_SAMPLE_CHUNK_WORDS * 8u * 2u <= DEFERRED_MAX_OUT,
               "VRAM mirror alias samples must fit deferred records");
_Static_assert(VRAM_MIRROR_DEPTH_CHUNK_PIXELS *
                   VRAM_MIRROR_DEPTH_ALIAS_COUNT * 2u == DEFERRED_MAX_OUT,
               "VRAM mirror depth rows must fill deferred records");
_Static_assert(VRAM_MIRROR_COLOR_CHUNK_PIXELS * 2u == DEFERRED_MAX_OUT,
               "VRAM mirror color rows must fill deferred records");

static const uint32_t s_vram_mirror_aliases[8] = {
    0x04000000u, 0x04200000u, 0x04400000u, 0x04600000u,
    0x44000000u, 0x44200000u, 0x44400000u, 0x44600000u,
};
static const uint32_t s_vram_mirror_write_aliases[6] = {
    0x04200000u, 0x04400000u, 0x04600000u,
    0x44200000u, 0x44400000u, 0x44600000u,
};

static const uint32_t s_vram_mirror_depth_aliases[VRAM_MIRROR_DEPTH_ALIAS_COUNT] = {
    0x44000000u, 0x44200000u,
};
static const uint32_t s_vram_mirror_color_alias = 0x44000000u;

static const uint32_t s_vram_mirror_depth_rows[VRAM_MIRROR_DEPTH_ROW_COUNT] = {
    VRAM_MIRROR_DEPTH_ROW_Y0, VRAM_MIRROR_DEPTH_ROW_Y1,
    VRAM_MIRROR_DEPTH_ROW_Y2, VRAM_MIRROR_DEPTH_ROW_Y3,
    VRAM_MIRROR_DEPTH_ROW_Y4, VRAM_MIRROR_DEPTH_ROW_Y5,
    VRAM_MIRROR_DEPTH_ROW_Y6, VRAM_MIRROR_DEPTH_ROW_Y7,
    VRAM_MIRROR_DEPTH_ROW_Y8, VRAM_MIRROR_DEPTH_ROW_Y9,
};
static const uint32_t s_vram_mirror_color_rows[VRAM_MIRROR_COLOR_ROW_COUNT] = {
    VRAM_MIRROR_COLOR_ROW_Y0, VRAM_MIRROR_COLOR_ROW_Y1,
    VRAM_MIRROR_COLOR_ROW_Y2,
};

typedef struct {
    uint16_t x0;
    uint16_t y0;
    uint16_t z0;
    uint16_t x1;
    uint16_t y1;
    uint16_t z1;
    uint32_t color;
} VramMirrorSprite;

static const VramMirrorSprite s_vram_mirror_sprites[3] = {
    {0u, 0u, 0x1111u, 32u, 16u, 0x1111u, 0xffff0000u},
    {64u, 8u, 0x2222u, 96u, 12u, 0x2222u, 0xff00ff00u},
    {200u, 100u, 0x3333u, 208u, 101u, 0x3333u, 0xff0000ffu},
};

struct vram_mirror_sprite_vertex {
    uint32_t color;
    int16_t x;
    int16_t y;
    int16_t z;
};
_Static_assert(sizeof(struct vram_mirror_sprite_vertex) == 12u,
               "GU 16-bit through-mode sprite vertices have a 12-byte stride");

typedef struct {
    int completed;
    int ge_idle;
} VramMirrorGeOutcome;

static uint32_t s_vram_mirror_list[4096] __attribute__((aligned(64)));
static struct vram_mirror_sprite_vertex s_vram_mirror_vertices[6]
    __attribute__((aligned(16)));

static void vram_mirror_cache_range(uint32_t offset, uint32_t bytes,
                                   int writeback_invalidate) {
    for (uint32_t alias = 0; alias < VRAM_MIRROR_CACHED_ALIAS_COUNT; alias++) {
        const uint32_t address = s_vram_mirror_aliases[alias] + offset;
        if (writeback_invalidate) {
            sceKernelDcacheWritebackInvalidateRange(
                (void *)(uintptr_t)address, bytes);
        } else {
            sceKernelDcacheInvalidateRange((void *)(uintptr_t)address, bytes);
        }
    }
}

static uint32_t s_vram_mirror_sample_offsets[VRAM_MIRROR_CPU_SAMPLE_WORD_COUNT];

static int vram_mirror_build_sample_offsets(void) {
    static const uint32_t pair_bases[VRAM_MIRROR_CPU_PAIR_REGION_COUNT] = {
        0x00000000u, 0x00044000u, 0x00100000u, 0x001ff800u,
    };
    uint32_t sample = 0;

    for (uint32_t row = 0; row < VRAM_MIRROR_CPU_DENSE_ROWS; row++) {
        for (uint32_t word = 0; word < VRAM_MIRROR_ROW_WORDS; word++) {
            s_vram_mirror_sample_offsets[sample++] =
                VRAM_MIRROR_CPU_DENSE_OFFSET + row * VRAM_MIRROR_ROW_BYTES +
                word * 4u;
        }
    }
    for (uint32_t region = 0; region < VRAM_MIRROR_CPU_PAIR_REGION_COUNT; region++) {
        for (uint32_t row = 0; row < VRAM_MIRROR_CPU_PAIR_ROWS; row++) {
            for (uint32_t word = 0; word < VRAM_MIRROR_ROW_WORDS; word++) {
                s_vram_mirror_sample_offsets[sample++] = pair_bases[region] +
                    row * VRAM_MIRROR_ROW_BYTES + word * 4u;
            }
        }
    }
    for (uint32_t bit = VRAM_MIRROR_CPU_SWEEP_FIRST_BIT;
         bit <= VRAM_MIRROR_CPU_SWEEP_LAST_BIT; bit++) {
        const uint32_t power = 1u << bit;
        s_vram_mirror_sample_offsets[sample++] =
            VRAM_MIRROR_CPU_DENSE_OFFSET ^ power;
        s_vram_mirror_sample_offsets[sample++] = power;
    }
    return sample == VRAM_MIRROR_CPU_SAMPLE_WORD_COUNT;
}

static void vram_mirror_skip_stream(int emulated, uint32_t reason) {
    char case_id[64];
    const uint32_t done = VRAM_MIRROR_SEMANTIC_RECORDS;
    defer_record("vram-mirror-info", "SKIP", reason, NULL, 0);
    for (uint32_t chunk = 0; chunk < VRAM_MIRROR_CPU_SAMPLE_CHUNK_COUNT; chunk++) {
        snprintf(case_id, sizeof(case_id), "vram-cpu-pattern-%03u",
                 (unsigned int)chunk);
        defer_record(case_id, "SKIP", reason, NULL, 0);
    }
    for (uint32_t alias = 0; alias < VRAM_MIRROR_WRITE_ALIAS_COUNT; alias++) {
        for (uint32_t sample = 0; sample < VRAM_MIRROR_WRITE_SAMPLE_COUNT; sample++) {
            snprintf(case_id, sizeof(case_id), "vram-cpu-write-mirror-%02u-%02u",
                     (unsigned int)alias, (unsigned int)sample);
            defer_record(case_id, "SKIP", reason, NULL, 0);
        }
    }
    defer_record("vram-ge-clear-sync", "SKIP", reason, NULL, 0);
    defer_record("vram-ge-sprite-a-sync", "SKIP", reason, NULL, 0);
    defer_record("vram-ge-sprite-b-sync", "SKIP", reason, NULL, 0);
    defer_record("vram-ge-sprite-c-sync", "SKIP", reason, NULL, 0);
    for (uint32_t row = 0; row < VRAM_MIRROR_DEPTH_ROW_COUNT; row++) {
        for (uint32_t chunk = 0; chunk < VRAM_MIRROR_DEPTH_ROW_CHUNK_COUNT; chunk++) {
            snprintf(case_id, sizeof(case_id), "vram-ge-depth-row%u-%02u",
                     (unsigned int)row, (unsigned int)chunk);
            defer_record(case_id, "SKIP", reason, NULL, 0);
        }
    }
    for (uint32_t row = 0; row < VRAM_MIRROR_COLOR_ROW_COUNT; row++) {
        for (uint32_t chunk = 0; chunk < VRAM_MIRROR_COLOR_ROW_CHUNK_COUNT; chunk++) {
            snprintf(case_id, sizeof(case_id), "vram-ge-color-row%u-%02u",
                     (unsigned int)row, (unsigned int)chunk);
            defer_record(case_id, "SKIP", reason, NULL, 0);
        }
    }
    defer_record("vram-restore", "SKIP", reason, NULL, 0);
    defer_record("vram-mirror-done", "SKIP", reason, &done, 1);
    flush_deferred(emulated, "PSP-VRAM-MIRROR-001");
}

static void vram_mirror_read_words(const uint32_t *offsets, uint32_t word_count,
                                   uint32_t out[128]) {
    uint32_t output = 0;
    for (uint32_t word = 0; word < word_count; word++) {
        for (uint32_t alias = 0; alias < 8u; alias++) {
            const uint32_t address = s_vram_mirror_aliases[alias] + offsets[word];
            out[output++] = address;
            out[output++] = *(volatile uint32_t *)(uintptr_t)address;
        }
    }
}

static void vram_mirror_defer_pattern_samples(void) {
    uint32_t offsets[VRAM_MIRROR_CPU_SAMPLE_CHUNK_WORDS];
    uint32_t out[DEFERRED_MAX_OUT];
    char case_id[64];

    for (uint32_t chunk = 0; chunk < VRAM_MIRROR_CPU_SAMPLE_CHUNK_COUNT; chunk++) {
        const uint32_t first = chunk * VRAM_MIRROR_CPU_SAMPLE_CHUNK_WORDS;
        uint32_t word_count = VRAM_MIRROR_CPU_SAMPLE_WORD_COUNT - first;
        if (word_count > VRAM_MIRROR_CPU_SAMPLE_CHUNK_WORDS) {
            word_count = VRAM_MIRROR_CPU_SAMPLE_CHUNK_WORDS;
        }
        for (uint32_t word = 0; word < word_count; word++) {
            offsets[word] = s_vram_mirror_sample_offsets[first + word];
        }
        vram_mirror_read_words(offsets, word_count, out);
        snprintf(case_id, sizeof(case_id), "vram-cpu-pattern-%03u",
                 (unsigned int)chunk);
        defer_record(case_id, "PASS", 0u, out, word_count * 8u * 2u);
    }
}

static void vram_mirror_probe_writes(void) {
    static const uint32_t offsets[VRAM_MIRROR_WRITE_SAMPLE_COUNT] = {
        VRAM_MIRROR_WRITE_OFFSET_0,
        VRAM_MIRROR_WRITE_OFFSET_1,
        VRAM_MIRROR_WRITE_OFFSET_2,
    };
    char case_id[64];

    for (uint32_t alias = 0; alias < VRAM_MIRROR_WRITE_ALIAS_COUNT; alias++) {
        const uint32_t write_base = s_vram_mirror_write_aliases[alias];
        const int uncached = (write_base & 0x40000000u) != 0u;
        for (uint32_t sample = 0; sample < VRAM_MIRROR_WRITE_SAMPLE_COUNT; sample++) {
            const uint32_t offset = offsets[sample];
            const uint32_t write_address = write_base + offset;
            const uint32_t marker = VRAM_MIRROR_MARKER_PREFIX |
                (alias << 20) | offset;
            uint32_t first_found = 0xffffffffu;
            uint32_t found_count = 0u;

            vram_mirror_cache_range(0u, VRAM_MIRROR_SIZE, 0);
            *(volatile uint32_t *)(uintptr_t)write_address = marker;
            if (!uncached) {
                sceKernelDcacheWritebackInvalidateRange(
                    (void *)(uintptr_t)write_address, sizeof(marker));
            }
            vram_mirror_cache_range(0u, VRAM_MIRROR_SIZE, 0);

            volatile uint32_t *const base_words =
                (volatile uint32_t *)(uintptr_t)0x44000000u;
            for (uint32_t scan_offset = 0; scan_offset < VRAM_MIRROR_SIZE;
                 scan_offset += sizeof(uint32_t)) {
                if (base_words[scan_offset / sizeof(uint32_t)] == marker) {
                    if (found_count == 0u) first_found = scan_offset;
                    found_count++;
                    base_words[scan_offset / sizeof(uint32_t)] =
                        VRAM_MIRROR_PATTERN_PREFIX | scan_offset;
                }
            }
            vram_mirror_cache_range(0u, VRAM_MIRROR_SIZE, 0);

            const uint32_t out[4] = {
                write_address, marker, first_found, found_count,
            };
            snprintf(case_id, sizeof(case_id), "vram-cpu-write-mirror-%02u-%02u",
                     (unsigned int)alias, (unsigned int)sample);
            defer_record(case_id, "PASS", 0u, out, 4u);
        }
    }
}

enum {
    VRAM_MIRROR_GE_CLEAR = 0,
    VRAM_MIRROR_GE_SPRITE_A = 1,
    VRAM_MIRROR_GE_SPRITE_B = 2,
    VRAM_MIRROR_GE_SPRITE_C = 3,
};

static VramMirrorGeOutcome vram_mirror_ge_step(uint32_t color_offset,
                                               uint32_t depth_offset,
                                               int gu_init_rc,
                                               uint32_t operation,
                                               int start_allowed) {
    static const char *const sync_cases[VRAM_MIRROR_GE_SYNC_COUNT] = {
        "vram-ge-clear-sync",
        "vram-ge-sprite-a-sync",
        "vram-ge-sprite-b-sync",
        "vram-ge-sprite-c-sync",
    };
    const int start_rc = !start_allowed ? -1 : gu_init_rc >= 0
        ? sceGuStart(GU_DIRECT, s_vram_mirror_list) : gu_init_rc;
    int finish_rc = -1;
    int reset_rc = 0;
    int reset_idle = 1;
    GeIdleWait wait = {-1, -1, 0u, 0};
    uint32_t out[VRAM_MIRROR_SYNC_OUT_COUNT] = {0};
    const VramMirrorSprite *sprite = operation == VRAM_MIRROR_GE_CLEAR
        ? NULL : &s_vram_mirror_sprites[operation - 1u];
    const uint32_t vertex_type =
        GU_COLOR_8888 | GU_VERTEX_16BIT | GU_TRANSFORM_2D;

    if (start_rc >= 0) {
        sceGuDrawBuffer(GU_PSM_5650, (void *)(uintptr_t)color_offset,
                        VRAM_MIRROR_DEPTH_STRIDE);
        sceGuDepthBuffer((void *)(uintptr_t)depth_offset,
                         VRAM_MIRROR_DEPTH_STRIDE);
        sceGuOffset(2048 - 256, 2048 - 136);
        sceGuViewport(2048, 2048, VRAM_MIRROR_DEPTH_STRIDE, 272);
        sceGuDepthRange(VRAM_MIRROR_DEPTH_RANGE_NEAR,
                        VRAM_MIRROR_DEPTH_RANGE_FAR);
        sceGuScissor(0, 0, VRAM_MIRROR_DEPTH_STRIDE, 272);
        sceGuEnable(GU_SCISSOR_TEST);
        sceGuDisable(GU_CULL_FACE);
        sceGuDisable(GU_BLEND);
        sceGuDisable(GU_TEXTURE_2D);
        sceGuDisable(GU_LIGHTING);
        sceGuDisable(GU_ALPHA_TEST);
        sceGuDisable(GU_STENCIL_TEST);
        sceGuDisable(GU_COLOR_TEST);
        sceGuDisable(GU_COLOR_LOGIC_OP);
        sceGuEnable(GU_DEPTH_TEST);
        sceGuDepthFunc(GU_ALWAYS);
        sceGuDepthMask(GU_FALSE);

        if (operation == VRAM_MIRROR_GE_CLEAR) {
            sceGuClearDepth(VRAM_MIRROR_CLEAR_DEPTH);
            sceGuClear(GU_DEPTH_BUFFER_BIT);
        } else {
            const uint32_t vertex_index =
                (operation - VRAM_MIRROR_GE_SPRITE_A) * 2u;
            s_vram_mirror_vertices[vertex_index] =
                (struct vram_mirror_sprite_vertex){
                    sprite->color, (int16_t)sprite->x0, (int16_t)sprite->y0,
                    (int16_t)sprite->z0,
                };
            s_vram_mirror_vertices[vertex_index + 1u] =
                (struct vram_mirror_sprite_vertex){
                    sprite->color, (int16_t)sprite->x1, (int16_t)sprite->y1,
                    (int16_t)sprite->z1,
                };
            sceKernelDcacheWritebackRange(s_vram_mirror_vertices,
                                          sizeof(s_vram_mirror_vertices));
            sceGuDrawArray(GU_SPRITES, vertex_type, 2, NULL,
                           &s_vram_mirror_vertices[vertex_index]);
        }
        finish_rc = sceGuFinish();
    }

    wait = ge_wait_idle(-1, GE_IDLE_DEADLINE_US);
    if (!wait.idle) {
        GeIdleWait after_reset;
        reset_rc = ge_reset_queues(&after_reset);
        reset_idle = after_reset.idle;
    }
    vram_mirror_cache_range(depth_offset, VRAM_MIRROR_FRAME_BYTES, 0);
    out[0] = (uint32_t)start_rc;
    out[1] = (uint32_t)finish_rc;
    out[2] = (uint32_t)wait.draw_state;
    out[3] = wait.elapsed_us;
    out[4] = wait.idle ? 1u : 0u;
    out[5] = (uint32_t)reset_rc;
    out[6] = reset_idle ? 1u : 0u;
    out[7] = VRAM_MIRROR_CACHED_ALIAS_COUNT;
    out[8] = depth_offset;
    out[9] = VRAM_MIRROR_DEPTH_STRIDE;
    out[10] = VRAM_MIRROR_DEPTH_RANGE_NEAR;
    out[11] = VRAM_MIRROR_DEPTH_RANGE_FAR;
    out[12] = GU_ALWAYS;
    out[13] = GU_FALSE;
    out[14] = VRAM_MIRROR_DEPTH_TEST_ENABLED;
    out[15] = VRAM_MIRROR_CLEAR_DEPTH;
    out[16] = operation;
    if (sprite != NULL) {
        out[17] = sprite->x0;
        out[18] = sprite->y0;
        out[19] = sprite->z0;
        out[20] = sprite->x1;
        out[21] = sprite->y1;
        out[22] = sprite->z1;
        out[23] = sprite->color;
        out[24] = 2u;
        out[25] = GU_SPRITES;
        out[26] = vertex_type;
    }
    const int completed = start_rc >= 0 && finish_rc >= 0 && wait.idle && reset_idle;
    const int ge_idle = wait.idle ? 1 : reset_idle;
    defer_record(sync_cases[operation],
                 !wait.idle ? "TIMEOUT" : completed ? "PASS" : "FAIL",
                 (uint32_t)(finish_rc < 0 ? finish_rc : start_rc), out,
                 VRAM_MIRROR_SYNC_OUT_COUNT);
    return (VramMirrorGeOutcome){completed, ge_idle};
}

static void vram_mirror_defer_depth_rows(uint32_t depth_offset, int ge_idle,
                                         int ge_sequence_complete) {
    uint32_t out[DEFERRED_MAX_OUT];
    char case_id[64];

    for (uint32_t row = 0; row < VRAM_MIRROR_DEPTH_ROW_COUNT; row++) {
        for (uint32_t chunk = 0; chunk < VRAM_MIRROR_DEPTH_ROW_CHUNK_COUNT; chunk++) {
            snprintf(case_id, sizeof(case_id), "vram-ge-depth-row%u-%02u",
                     (unsigned int)row, (unsigned int)chunk);
            if (!ge_idle) {
                defer_record(case_id, "SKIP", 7u, NULL, 0);
                continue;
            }
            uint32_t output = 0;
            for (uint32_t pixel = 0; pixel < VRAM_MIRROR_DEPTH_CHUNK_PIXELS; pixel++) {
                const uint32_t x = chunk * VRAM_MIRROR_DEPTH_CHUNK_PIXELS + pixel;
                const uint32_t offset =
                    depth_offset +
                    (s_vram_mirror_depth_rows[row] * VRAM_MIRROR_DEPTH_STRIDE + x) * 2u;
                for (uint32_t alias = 0;
                     alias < VRAM_MIRROR_DEPTH_ALIAS_COUNT; alias++) {
                    const uint32_t address =
                        s_vram_mirror_depth_aliases[alias] + offset;
                    out[output++] = address;
                    out[output++] = *(volatile uint16_t *)(uintptr_t)address;
                }
            }
            defer_record(case_id, ge_sequence_complete ? "PASS" : "FAIL",
                         ge_sequence_complete ? 0u : 1u, out, output);
        }
    }
}

static void vram_mirror_defer_color_rows(uint32_t color_offset, int ge_idle,
                                         int ge_sequence_complete) {
    uint32_t out[DEFERRED_MAX_OUT];
    char case_id[64];

    for (uint32_t row = 0; row < VRAM_MIRROR_COLOR_ROW_COUNT; row++) {
        for (uint32_t chunk = 0; chunk < VRAM_MIRROR_COLOR_ROW_CHUNK_COUNT; chunk++) {
            snprintf(case_id, sizeof(case_id), "vram-ge-color-row%u-%02u",
                     (unsigned int)row, (unsigned int)chunk);
            if (!ge_idle) {
                defer_record(case_id, "SKIP", 7u, NULL, 0);
                continue;
            }
            uint32_t output = 0;
            for (uint32_t pixel = 0; pixel < VRAM_MIRROR_COLOR_CHUNK_PIXELS; pixel++) {
                const uint32_t x = chunk * VRAM_MIRROR_COLOR_CHUNK_PIXELS + pixel;
                const uint32_t offset =
                    color_offset +
                    (s_vram_mirror_color_rows[row] * VRAM_MIRROR_DEPTH_STRIDE + x) * 2u;
                const uint32_t address = s_vram_mirror_color_alias + offset;
                out[output++] = address;
                out[output++] = *(volatile uint16_t *)(uintptr_t)address;
            }
            defer_record(case_id, ge_sequence_complete ? "PASS" : "FAIL",
                         ge_sequence_complete ? 0u : 1u, out, output);
        }
    }
}

/* Ends the display run_vram_mirror() began: no buffer, and the stride and format found before. */
static void vram_mirror_end_display(int stride, int format) {
    if (sceDisplaySetFrameBuf(NULL, stride, format, PSP_DISPLAY_SETBUF_NEXTFRAME) >= 0) {
        (void)sceDisplayWaitVblankStart();
    }
}

static void run_vram_mirror(int emulated) {
    void *display_address = NULL;
    int display_stride = 0;
    int display_format = 0;
    const uint32_t raw_vram_base = (uint32_t)(uintptr_t)sceGeEdramGetAddr();
    const uint32_t vram_base = raw_vram_base & ~0x40000000u;
    int skip_reason = 0;
    int display_rc = -1;
    uint32_t display_offset = 0;
    uint32_t display_bytes = 0;
    uint32_t color_offset = 0;
    uint32_t depth_offset = 0;
    uint8_t *backup = NULL;
    uint32_t restore_mismatches = 0;
    int found_stride = 0;
    int found_format = 0;
    int display_owned = 0;

    probe_step(emulated, "vram-mirror", "setup");
    if (vram_base != 0x04000000u) {
        skip_reason = 1u;
    } else {
        display_rc = sceDisplayGetFrameBuf(&display_address, &display_stride,
                                           &display_format,
                                           PSP_DISPLAY_SETBUF_IMMEDIATE);
        /* Standalone PSPLink (game context after a PSPLink reset) displays no buffer. There
           the probe displays one of its own, as cpu-timing does: 8888 and 512 wide at the
           start of eDRAM, the place the 2026-10-16 runs found in use. vram_mirror_end_display()
           sets back what the PSP reported. The STEP line tells the two kinds of run apart. */
        if (display_rc >= 0 && display_address == NULL) {
            probe_step(emulated, "vram-mirror", "own-display");
            found_stride = display_stride;
            found_format = display_format;
            display_address = (void *)(uintptr_t)vram_base;
            display_stride = 512;
            display_format = PSP_DISPLAY_PIXEL_FORMAT_8888;
            display_rc = sceDisplaySetFrameBuf(display_address, display_stride, display_format,
                                               PSP_DISPLAY_SETBUF_NEXTFRAME);
            display_owned = display_rc >= 0;
            if (display_owned) (void)sceDisplayWaitVblankStart();
        }
        if (display_rc < 0 || display_address == NULL || display_stride <= 0 ||
            display_format < 0 || display_format > 3) {
            skip_reason = 2u;
        }
    }
    if (skip_reason == 0) {
        const uint32_t raw_display = (uint32_t)(uintptr_t)display_address;
        const uint32_t canonical_display = raw_display & ~0x40000000u;
        const uint32_t bytes_per_pixel = display_format == 3 ? 4u : 2u;
        const uint64_t display_span =
            (uint64_t)(uint32_t)display_stride * 272u * bytes_per_pixel;
        if (canonical_display < vram_base ||
            canonical_display >= vram_base + VRAM_MIRROR_SIZE ||
            display_span == 0u || display_span > VRAM_MIRROR_SIZE) {
            skip_reason = 3u;
        } else {
            display_offset = canonical_display - vram_base;
            display_bytes = (uint32_t)display_span;
            color_offset = (display_offset + display_bytes +
                            VRAM_MIRROR_ROW_BYTES - 1u) &
                ~(VRAM_MIRROR_ROW_BYTES - 1u);
            depth_offset = color_offset + VRAM_MIRROR_FRAME_BYTES +
                           (uint32_t)VRAM_MIRROR_DEPTH_BIAS;
            if (depth_offset + VRAM_MIRROR_FRAME_BYTES > VRAM_MIRROR_SIZE) {
                skip_reason = 4u;
            }
        }
    }
    if (skip_reason == 0 && !vram_mirror_build_sample_offsets()) {
        skip_reason = 5u;
    }
    if (skip_reason == 0) {
        backup = (uint8_t *)malloc(VRAM_MIRROR_SIZE);
        if (backup == NULL) skip_reason = 6u;
    }
    if (skip_reason == 0) {
        const GeIdleWait before = ge_wait_idle(-1, GE_IDLE_DEADLINE_US);
        if (!before.idle) skip_reason = 7u;
    }
    if (skip_reason == 0) {
        vram_mirror_cache_range(0u, VRAM_MIRROR_SIZE, 1);
        memcpy(backup, (const void *)(uintptr_t)0x44000000u,
               VRAM_MIRROR_SIZE);
    }
    if (skip_reason != 0) {
        free(backup);
        if (display_owned) vram_mirror_end_display(found_stride, found_format);
        vram_mirror_skip_stream(emulated, (uint32_t)skip_reason);
        return;
    }

    const uint32_t info[VRAM_MIRROR_INFO_OUT_COUNT] = {
        vram_base, 0x44000000u, display_offset, display_bytes,
        (uint32_t)display_stride, (uint32_t)display_format,
        color_offset, VRAM_MIRROR_FRAME_BYTES, depth_offset,
        VRAM_MIRROR_FRAME_BYTES, VRAM_MIRROR_SIZE,
        VRAM_MIRROR_CPU_SAMPLE_WORD_COUNT,
        VRAM_MIRROR_CPU_DENSE_OFFSET, VRAM_MIRROR_CPU_DENSE_ROWS,
        VRAM_MIRROR_ROW_BYTES, VRAM_MIRROR_CPU_PAIR_REGION_COUNT,
        VRAM_MIRROR_CPU_PAIR_ROWS,
        VRAM_MIRROR_CPU_SWEEP_FIRST_BIT,
        VRAM_MIRROR_CPU_SWEEP_LAST_BIT,
        VRAM_MIRROR_WRITE_ALIAS_COUNT, VRAM_MIRROR_WRITE_SAMPLE_COUNT,
        VRAM_MIRROR_WRITE_OFFSET_0, VRAM_MIRROR_WRITE_OFFSET_1,
        VRAM_MIRROR_WRITE_OFFSET_2, VRAM_MIRROR_SIZE,
        VRAM_MIRROR_DEPTH_STRIDE, VRAM_MIRROR_DEPTH_ROW_COUNT,
        VRAM_MIRROR_DEPTH_ROW_Y0, VRAM_MIRROR_DEPTH_ROW_Y1,
        VRAM_MIRROR_DEPTH_ROW_Y2, VRAM_MIRROR_DEPTH_ROW_Y3,
        VRAM_MIRROR_DEPTH_ROW_Y4, VRAM_MIRROR_DEPTH_ROW_Y5,
        VRAM_MIRROR_DEPTH_ROW_Y6, VRAM_MIRROR_DEPTH_ROW_Y7,
        VRAM_MIRROR_DEPTH_ROW_Y8, VRAM_MIRROR_DEPTH_ROW_Y9,
        VRAM_MIRROR_DEPTH_ALIAS_COUNT, VRAM_MIRROR_DEPTH_CHUNK_PIXELS,
        VRAM_MIRROR_COLOR_ROW_COUNT, VRAM_MIRROR_COLOR_ROW_Y0,
        VRAM_MIRROR_COLOR_ROW_Y1, VRAM_MIRROR_COLOR_ROW_Y2,
        VRAM_MIRROR_COLOR_CHUNK_PIXELS,
        VRAM_MIRROR_DEPTH_TEST_ENABLED, GU_ALWAYS, GU_FALSE,
        VRAM_MIRROR_DEPTH_RANGE_NEAR, VRAM_MIRROR_DEPTH_RANGE_FAR,
        VRAM_MIRROR_CLEAR_DEPTH, VRAM_MIRROR_PATTERN_PREFIX,
        VRAM_MIRROR_MARKER_PREFIX, VRAM_MIRROR_CACHED_ALIAS_COUNT,
    };
    defer_record("vram-mirror-info", "PASS", (uint32_t)display_rc, info,
                 VRAM_MIRROR_INFO_OUT_COUNT);

    probe_step(emulated, "vram-mirror", "fill-full-position-pattern");
    volatile uint32_t *const base_words = (volatile uint32_t *)(uintptr_t)vram_base;
    for (uint32_t offset = 0; offset < VRAM_MIRROR_SIZE; offset += sizeof(uint32_t)) {
        base_words[offset / sizeof(uint32_t)] =
            VRAM_MIRROR_PATTERN_PREFIX | offset;
    }
    vram_mirror_cache_range(0u, VRAM_MIRROR_SIZE, 1);
    vram_mirror_defer_pattern_samples();

    probe_step(emulated, "vram-mirror", "cpu-mirror-write-scan");
    vram_mirror_probe_writes();

    probe_step(emulated, "vram-mirror", "ge-depth-clear");
    const int gu_init_rc = sceGuInit();
    const VramMirrorGeOutcome clear = vram_mirror_ge_step(
        color_offset, depth_offset, gu_init_rc, VRAM_MIRROR_GE_CLEAR, 1);
    probe_step(emulated, "vram-mirror", "ge-through-sprite-a");
    const VramMirrorGeOutcome sprite_a = vram_mirror_ge_step(
        color_offset, depth_offset, gu_init_rc, VRAM_MIRROR_GE_SPRITE_A,
        clear.completed);
    probe_step(emulated, "vram-mirror", "ge-through-sprite-b");
    const VramMirrorGeOutcome sprite_b = vram_mirror_ge_step(
        color_offset, depth_offset, gu_init_rc, VRAM_MIRROR_GE_SPRITE_B,
        sprite_a.completed);
    probe_step(emulated, "vram-mirror", "ge-through-sprite-c");
    const VramMirrorGeOutcome sprite_c = vram_mirror_ge_step(
        color_offset, depth_offset, gu_init_rc, VRAM_MIRROR_GE_SPRITE_C,
        sprite_b.completed);
    /* GE teardown before any CPU sample or restore.  vram-restore's GE-idle
       field (out4) records whether the GE reached idle by the end of it. */
    probe_step(emulated, "vram-mirror", "gu-teardown");
    const GeGuTeardown gu_down = ge_gu_teardown(gu_init_rc, -1);
    const int ge_idle = sprite_c.ge_idle && gu_down.idle;
    const int ge_sequence_complete = clear.completed && sprite_a.completed &&
        sprite_b.completed && sprite_c.completed;

    probe_step(emulated, "vram-mirror", "ge-depth-and-color-row-samples");
    vram_mirror_cache_range(color_offset, VRAM_MIRROR_FRAME_BYTES, 0);
    vram_mirror_cache_range(depth_offset, VRAM_MIRROR_FRAME_BYTES, 0);
    vram_mirror_defer_depth_rows(depth_offset, ge_idle, ge_sequence_complete);
    vram_mirror_defer_color_rows(color_offset, ge_idle, ge_sequence_complete);

#ifdef VRAM_MIRROR_FULL_SCAN
    /* #1049 caveat: where do the depth clear and the sprite Z values land? Count the four probe values in
       every 128 KiB block of VRAM through the uncached base alias, and record the first halfword offset of each.
       Emitted directly (not deferred) because the deferred record table is sized to the semantic records. */
    {
        static const uint16_t scan_values[4] = {0x1111u, 0x2222u, 0x3333u, 0x5a5au};
        uint32_t scan_counts[4][16];
        uint32_t scan_first[4];
        memset(scan_counts, 0, sizeof(scan_counts));
        memset(scan_first, 0, sizeof(scan_first));
        const volatile uint16_t *vram16 = (const volatile uint16_t *)(uintptr_t)0x44000000u;
        for (uint32_t i = 0; i < VRAM_MIRROR_SIZE / 2u; i++) {
            const uint16_t value = vram16[i];
            for (uint32_t k = 0; k < 4u; k++) {
                if (value == scan_values[k]) {
                    scan_counts[k][(i * 2u) >> 17] += 1u;
                    if (scan_first[k] == 0u) scan_first[k] = i * 2u + 1u;
                }
            }
        }
        char scan_line[2048];
        int used = snprintf(scan_line, sizeof(scan_line),
                            "NAKAGAWA_PSP_TEST schema=1 test_id=PSP-VRAM-MIRROR-001 "
                            "case_id=vram-full-scan status=PASS result=0x00000000");
        for (uint32_t k = 0; k < 4u; k++) {
            for (uint32_t block = 0; block < 16u && used > 0 &&
                                    (size_t)used < sizeof(scan_line); block++) {
                used += snprintf(scan_line + used, sizeof(scan_line) - (size_t)used,
                                 " v%u_b%02u=0x%x", (unsigned int)k, (unsigned int)block,
                                 (unsigned int)scan_counts[k][block]);
            }
            if (used > 0 && (size_t)used < sizeof(scan_line)) {
                used += snprintf(scan_line + used, sizeof(scan_line) - (size_t)used,
                                 " v%u_first=0x%x", (unsigned int)k, (unsigned int)scan_first[k]);
            }
        }
        if (used > 0 && (size_t)used + 2u < sizeof(scan_line)) {
            used += snprintf(scan_line + used, sizeof(scan_line) - (size_t)used, "\n");
            probe_emit_durable(emulated, scan_line, (size_t)used);
        }
    }
#endif

    probe_step(emulated, "vram-mirror", "restore-vram");
    vram_mirror_cache_range(0u, VRAM_MIRROR_SIZE, 1);
    memcpy((void *)(uintptr_t)0x44000000u, backup, VRAM_MIRROR_SIZE);
    vram_mirror_cache_range(0u, VRAM_MIRROR_SIZE, 0);
    const volatile uint8_t *restored =
        (const volatile uint8_t *)(uintptr_t)0x44000000u;
    for (uint32_t byte = 0; byte < VRAM_MIRROR_SIZE; byte++) {
        restore_mismatches += restored[byte] != backup[byte];
    }
    const int restore_ok = restore_mismatches == 0u && ge_idle;
    const uint32_t restore_out[5] = {
        0x44000000u, VRAM_MIRROR_SIZE,
        2u * VRAM_MIRROR_CACHED_ALIAS_COUNT,
        restore_mismatches, ge_idle ? 1u : 0u,
    };
    defer_record("vram-restore", restore_ok ? "PASS" : "FAIL",
                 restore_ok ? 0u : 1u, restore_out, 5);
    free(backup);
    if (display_owned) vram_mirror_end_display(found_stride, found_format);
    const uint32_t done = VRAM_MIRROR_SEMANTIC_RECORDS;
    defer_record("vram-mirror-done", restore_ok ? "PASS" : "FAIL",
                 restore_ok ? 0u : 1u, &done, 1);
    flush_deferred(emulated, "PSP-VRAM-MIRROR-001");
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_DELAY_ZERO
#define DELAY_ZERO_NOT_CAPTURED 0xffffffffu

static volatile uint32_t s_delay_zero_worker_runs;
static volatile uint32_t s_delay_zero_callback_calls;

static int delay_zero_worker(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    ++s_delay_zero_worker_runs;
    return 0;
}

static int delay_zero_callback(int arg1, int arg2, void *common) {
    (void)arg1;
    (void)arg2;
    (void)common;
    ++s_delay_zero_callback_calls;
    return 0;
}

static void run_delay_zero_trial(int emulated, int callback_aware) {
    SceKernelThreadInfo main_info;
    SceKernelThreadInfo worker_info;
    memset(&main_info, 0, sizeof(main_info));
    memset(&worker_info, 0, sizeof(worker_info));
    main_info.size = sizeof(main_info);
    worker_info.size = sizeof(worker_info);

    s_delay_zero_worker_runs = 0;
    s_delay_zero_callback_calls = 0;
    const SceUID main_tid = sceKernelGetThreadId();
    const int main_status_rc = sceKernelReferThreadStatus(main_tid, &main_info);
    const int callback = sceKernelCreateCallback(
        "oracle-delay-zero", delay_zero_callback, NULL);
    const int notify_rc = callback < 0 ? callback
        : sceKernelNotifyCallback(callback, 0x5a);
    const SceUID worker = main_status_rc < 0 ? main_status_rc
        : sceKernelCreateThread("oracle-delay-peer", delay_zero_worker,
                                main_info.currentPriority, 0x1000, 0, NULL);
    const int start_rc = worker < 0 ? (int)worker
        : sceKernelStartThread(worker, 0, NULL);
    const uint32_t runs_before = s_delay_zero_worker_runs;
    const int worker_status_rc = worker < 0 ? (int)worker
        : sceKernelReferThreadStatus(worker, &worker_info);
    const int worker_priority_before = worker_status_rc == 0
        ? worker_info.currentPriority : (int)DELAY_ZERO_NOT_CAPTURED;
    const int worker_status_before = worker_status_rc == 0
        ? worker_info.status : (int)DELAY_ZERO_NOT_CAPTURED;
    const int ready = main_status_rc == 0 && callback >= 0 && notify_rc == 0 &&
        worker >= 0 && start_rc == 0 && worker_status_rc == 0 &&
        worker_status_before == PSP_THREAD_READY && runs_before == 0u &&
        s_delay_zero_callback_calls == 0u &&
        worker_priority_before == main_info.currentPriority;

    const uint32_t callbacks_before = s_delay_zero_callback_calls;
    uint32_t delay_rc = DELAY_ZERO_NOT_CAPTURED;
    uint32_t elapsed = DELAY_ZERO_NOT_CAPTURED;
    if (ready) {
        const uint32_t start = sceKernelGetSystemTimeLow();
        const int rc = callback_aware
            ? sceKernelDelayThreadCB(0u) : sceKernelDelayThread(0u);
        elapsed = (uint32_t)(sceKernelGetSystemTimeLow() - start);
        delay_rc = (uint32_t)rc;
    }
    const uint32_t runs_after = s_delay_zero_worker_runs;
    const uint32_t callbacks_after = s_delay_zero_callback_calls;

    /* Drain a callback that DelayThread(0) may have left pending, then remove
       only the thread and callback owned by this probe. */
    if (callback >= 0) sceKernelCheckCallback();
    const int cleanup_rc = worker < 0 ? worker
        : sceKernelTerminateDeleteThread(worker);
    if (callback >= 0) sceKernelDeleteCallback(callback);

    uint32_t out[10] = {
        runs_before,
        runs_after,
        (uint32_t)notify_rc,
        callbacks_before,
        callbacks_after,
        elapsed,
        (uint32_t)main_info.currentPriority,
        (uint32_t)worker_priority_before,
        (uint32_t)worker_status_before,
        (uint32_t)cleanup_rc,
    };
    const char *case_id = callback_aware
        ? "delay-threadcb-zero" : "delay-thread-zero";
    defer_record(case_id, ready ? "PASS" : "SKIP", delay_rc, out, 10);
    (void)emulated;
}

static void run_delay_zero(int emulated) {
    run_delay_zero_trial(emulated, 1);
    run_delay_zero_trial(emulated, 0);
    const uint32_t done_out[1] = {2u};
    defer_record("delay-zero-done", "PASS", 0u, done_out, 1);
    flush_deferred(emulated, "PSP-KERNEL-002");
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_CACHE_ALIAS
/* 4 measurement cells + 1 completion sentinel. */
_Static_assert(DEFERRED_MAX_RECORDS >= 5, "cache-alias needs 5 deferred slots");

static uint32_t s_cache_buf[64] __attribute__((aligned(64)));

static void run_cache_alias(int emulated) {
    uint32_t out[6];
    volatile uint32_t *c_ptr = s_cache_buf;
    volatile uint32_t *u_ptr = (volatile uint32_t *)((uintptr_t)s_cache_buf | 0x40000000u);

    /* Cell 1: cache-alias-init (Uncached write visible after invalidate) */
    memset(out, 0xFF, sizeof(out));
    u_ptr[0] = 0x11223344u;
    sceKernelDcacheInvalidateRange((void *)c_ptr, 64);
    uint32_t c_read1 = c_ptr[0];
    out[0] = u_ptr[0];
    out[1] = c_read1;
    out[2] = (c_read1 == 0x11223344u) ? 1u : 0u;
    defer_record("cache-alias-init",
                 c_read1 == 0x11223344u ? "PASS" : "FAIL", c_read1, out, 3);

    /* Cell 2: cache-writeback-contrast (Cached write vs uncached visibility before/after WB) */
    memset(out, 0xFF, sizeof(out));
    c_ptr[0] = 0x55667788u;
    uint32_t u_before = u_ptr[0];
    sceKernelDcacheWritebackRange((void *)c_ptr, 64);
    uint32_t u_after = u_ptr[0];
    out[0] = u_before;
    out[1] = u_after;
    out[2] = (u_after == 0x55667788u) ? 1u : 0u;
    defer_record("cache-writeback-contrast",
                 u_after == 0x55667788u ? "PASS" : "FAIL", u_after, out, 3);

    /* Cell 3: cache-inval-contrast (Uncached write vs stale cached read before/after inval) */
    memset(out, 0xFF, sizeof(out));
    u_ptr[0] = 0x99AABBCCu;
    uint32_t c_stale = c_ptr[0];
    sceKernelDcacheInvalidateRange((void *)c_ptr, 64);
    uint32_t c_fresh = c_ptr[0];
    out[0] = c_stale;
    out[1] = c_fresh;
    out[2] = (c_fresh == 0x99AABBCCu) ? 1u : 0u;
    defer_record("cache-inval-contrast",
                 c_fresh == 0x99AABBCCu ? "PASS" : "FAIL", c_fresh, out, 3);

    /* Cell 4: cache-wball (Writeback all lines) */
    memset(out, 0xFF, sizeof(out));
    c_ptr[1] = 0xDEADBEEFu;
    sceKernelDcacheWritebackAll();
    uint32_t u_wball = u_ptr[1];
    out[0] = u_wball;
    out[1] = (u_wball == 0xDEADBEEFu) ? 1u : 0u;
    defer_record("cache-wball",
                 u_wball == 0xDEADBEEFu ? "PASS" : "FAIL", u_wball, out, 2);

    /* Every dcache/alias measurement is now complete.  Emission below is the
       first host0 or stdout activity since the probe began, so no line
       residency observed above was perturbed by logging. */
    const uint32_t done_out[1] = {(uint32_t)s_deferred_count};
    defer_record("cache-done", "PASS", 0, done_out, 1);

    flush_deferred(emulated, "PSP-CACHE-001");
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_MODEL_PROFILE
/* The PSPSDK/kubridge user bridge exposes the PspModel ordinal.  It is kept
   as a scalar record beside the firmware word; the host decoder owns the
   generation-to-retail-family presentation and rejects unknown ordinals. */
static void run_model_profile(int emulated) {
    const int model_code = kuKernelGetModel();
    const uint32_t firmware = (uint32_t)sceKernelDevkitVersion();
    const uint32_t cpu_mhz = (uint32_t)scePowerGetCpuClockFrequencyInt();
    const uint32_t out[] = {
        (uint32_t)model_code,
        firmware,
        cpu_mhz,
    };
    emit_record_extended(emulated, "PSP-SYSTEM-001", "model-profile",
                         model_code < 0 ? "ERROR" : "PASS",
                         (uint32_t)model_code, out,
                         sizeof(out) / sizeof(out[0]));
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_DISPLAY_WAIT_LATE
/* D1 -- what does a LATE display wait do?
 *
 * Nakagawa's scheduler carries a per-thread `vbl_seen` latch: if a VBLANK was
 * delivered since the calling thread last completed a display wait, the wait
 * returns immediately and consumes the missed edge.  The runtime's own comment
 * calls that "a Nakagawa pacing artifact", but nothing in this project has ever
 * measured the normal-context blocking behaviour -- docs/PSP_INTR_WAITS_MATRIX.md
 * records `hardware = unknown / WOULD_BLOCK control` for both NIDs.  Only the
 * error cells (interrupts disabled, dispatch disabled) are measured.
 *
 * The three candidate semantics this case separates:
 *
 *   A  remembered/missed-edge: a late call can return immediately because an
 *      edge elapsed since the caller last waited.
 *   B  next-edge: the call always waits for the next appropriate boundary,
 *      regardless of how many edges were missed.
 *   C  the two NIDs differ -- sceDisplayWaitVblank has an in-vblank fast return
 *      that sceDisplayWaitVblankStart does not.
 *
 * Method.  Phase-align to a boundary, busy-spin a controlled fraction of a
 * period WITHOUT any voluntary yield (so no syscall can absorb the edge), then
 * time the call under test.  Under (A) a late call costs ~0 us and advances
 * VCOUNT by 0.  Under (B) it costs the remainder of the period and advances
 * VCOUNT by 1.  The period is calibrated on the same device in the same run;
 * nothing here assumes 60000/1001.
 *
 * The offsets deliberately straddle one and two periods so "several host
 * periods elapsed while the caller was busy" is covered, not just a narrow
 * late window.  Every spin is bounded by both elapsed system time and an
 * iteration cap, so a stopped clock degrades to a finite record, never a hang. */

#define DW_TRIALS 48

/* Requested spin, in 1/8ths of a calibrated period, measured from the aligned
 * boundary. 2/8 and 6/8 are ordinary sub-period lateness; 10/8 and 14/8 cross
 * one boundary; 20/8 crosses two. */
static const uint32_t k_dw_eighths[] = { 2u, 6u, 10u, 14u, 20u };
#define DW_OFFSETS ((int)(sizeof(k_dw_eighths) / sizeof(k_dw_eighths[0])))

/* api: 0 = sceDisplayWaitVblankStart, 1 = sceDisplayWaitVblank */
static int dw_call(int api) {
    return api ? sceDisplayWaitVblank() : sceDisplayWaitVblankStart();
}

static const char *dw_api_name(int api) {
    return api ? "waitvblank" : "waitvblankstart";
}

/* One (api, offset) cell: DW_TRIALS timed late calls. */
static void dw_run_cell(int emulated, int api, uint32_t want_us, uint32_t eighths,
                        uint32_t period_ns) {
    uint32_t trials = 0;
    uint32_t w_min = 0xffffffffu, w_max = 0, w_sum = 0;
    uint32_t vd_min = 0xffffffffu, vd_max = 0, vd_sum = 0;
    uint32_t n_vd0 = 0, n_vd1 = 0, n_vd2plus = 0;
    uint32_t n_immediate = 0, n_blocked = 0;
    uint32_t span_min = 0xffffffffu, span_max = 0;
    uint32_t n_invbl_at_call = 0;
    uint32_t rc_last = 0, n_rc_nonzero = 0;

    /* "immediate" is a generous threshold: an eighth of a real period. A
     * next-edge return from any of these offsets costs far more than that. */
    const uint32_t immediate_us = period_ns ? (uint32_t)(period_ns / 8000u) : 2000u;

    for (uint32_t k = 0; k < DW_TRIALS; k++) {
        sceDisplayWaitVblankStart();               /* phase-align */
        const uint32_t st0 = sceKernelGetSystemTimeLow();
        const uint32_t span = spin_us(st0, want_us, NULL);

        const uint32_t vcA = sceDisplayGetVcount();
        const int invbl = sceDisplayIsVblank();
        const uint32_t tA = sceKernelGetSystemTimeLow();
        const int rc = dw_call(api);
        const uint32_t tB = sceKernelGetSystemTimeLow();
        const uint32_t vcB = sceDisplayGetVcount();

        const uint32_t wait_us = (uint32_t)(tB - tA);
        const uint32_t vd = vcB - vcA;

        trials++;
        rc_last = (uint32_t)rc;
        if (rc != 0) n_rc_nonzero++;
        if (invbl) n_invbl_at_call++;
        if (wait_us < w_min) w_min = wait_us;
        if (wait_us > w_max) w_max = wait_us;
        w_sum += wait_us;
        if (vd < vd_min) vd_min = vd;
        if (vd > vd_max) vd_max = vd;
        vd_sum += vd;
        if (vd == 0u) n_vd0++;
        else if (vd == 1u) n_vd1++;
        else n_vd2plus++;
        if (wait_us <= immediate_us) n_immediate++; else n_blocked++;
        if (span < span_min) span_min = span;
        if (span > span_max) span_max = span;
    }

    if (w_min == 0xffffffffu) w_min = 0;
    if (vd_min == 0xffffffffu) vd_min = 0;
    if (span_min == 0xffffffffu) span_min = 0;

    char case_id[64];
    snprintf(case_id, sizeof(case_id), "late-%s-%ueighths",
             dw_api_name(api), (unsigned int)eighths);

    const uint32_t out[] = {
        (uint32_t)api, eighths, want_us, trials, period_ns,
        w_min, w_max, w_sum,
        vd_min, vd_max, vd_sum,
        n_vd0, n_vd1, n_vd2plus,
        n_immediate, n_blocked, immediate_us,
        span_min, span_max,
        n_invbl_at_call, n_rc_nonzero, rc_last,
    };
    emit_record_extended(emulated, "PSP-DISPLAY-002", case_id,
                         trials == DW_TRIALS ? "PASS" : "FAIL", rc_last,
                         out, sizeof(out) / sizeof(out[0]));
}

/* The in-vblank cell: instead of a fixed offset, spin until the display
 * reports it is INSIDE the vblank interval, then call immediately. This is the
 * only phase at which hypothesis (C) can show a difference between the two
 * NIDs, so it is measured separately rather than hoped for inside the sweep. */
static void dw_run_invblank_cell(int emulated, int api, uint32_t period_ns) {
    uint32_t trials = 0, reached = 0;
    uint32_t w_min = 0xffffffffu, w_max = 0, w_sum = 0;
    uint32_t n_vd0 = 0, n_vd1 = 0, n_vd2plus = 0;
    uint32_t n_immediate = 0, n_blocked = 0;
    uint32_t rc_last = 0, n_rc_nonzero = 0;
    const uint32_t immediate_us = period_ns ? (uint32_t)(period_ns / 8000u) : 2000u;

    for (uint32_t k = 0; k < DW_TRIALS; k++) {
        sceDisplayWaitVblankStart();
        /* Bounded hunt for the in-vblank window. The cap is an iteration cap,
         * never the expected exit; a miss is recorded rather than retried
         * forever. */
        int inside = 0;
        for (uint32_t i = 0; i < 4000000u; i++) {
            if (sceDisplayIsVblank()) { inside = 1; break; }
            s_spin_sink = i;
        }
        trials++;
        if (!inside) continue;
        reached++;

        const uint32_t vcA = sceDisplayGetVcount();
        const uint32_t tA = sceKernelGetSystemTimeLow();
        const int rc = dw_call(api);
        const uint32_t tB = sceKernelGetSystemTimeLow();
        const uint32_t vcB = sceDisplayGetVcount();

        const uint32_t wait_us = (uint32_t)(tB - tA);
        const uint32_t vd = vcB - vcA;
        rc_last = (uint32_t)rc;
        if (rc != 0) n_rc_nonzero++;
        if (wait_us < w_min) w_min = wait_us;
        if (wait_us > w_max) w_max = wait_us;
        w_sum += wait_us;
        if (vd == 0u) n_vd0++; else if (vd == 1u) n_vd1++; else n_vd2plus++;
        if (wait_us <= immediate_us) n_immediate++; else n_blocked++;
    }
    if (w_min == 0xffffffffu) w_min = 0;

    char case_id[64];
    snprintf(case_id, sizeof(case_id), "invblank-%s", dw_api_name(api));
    const uint32_t out[] = {
        (uint32_t)api, 0xffffffffu, 0u, trials, period_ns,
        w_min, w_max, w_sum,
        0u, 0u, 0u,
        n_vd0, n_vd1, n_vd2plus,
        n_immediate, n_blocked, immediate_us,
        reached, 0u,
        reached, n_rc_nonzero, rc_last,
    };
    emit_record_extended(emulated, "PSP-DISPLAY-002", case_id,
                         reached ? "PASS" : "SKIP", rc_last,
                         out, sizeof(out) / sizeof(out[0]));
}

static void run_display_wait_late(int emulated) {
    uint32_t calib_frames = 0;
    const uint32_t period_ns = calibrate_period_ns(&calib_frames);

    /* Publish the calibration so every downstream number is interpretable
     * without assuming a refresh rate. */
    {
        const uint32_t out[] = { period_ns, calib_frames, (uint32_t)DW_TRIALS,
                                 (uint32_t)DW_OFFSETS,
                                 (uint32_t)scePowerGetCpuClockFrequencyInt() };
        emit_record_extended(emulated, "PSP-DISPLAY-002", "calibration",
                             period_ns ? "PASS" : "FAIL", period_ns,
                             out, sizeof(out) / sizeof(out[0]));
    }
    if (!period_ns) return;

    for (int api = 0; api < 2; api++) {
        for (int d = 0; d < DW_OFFSETS; d++) {
            const uint32_t eighths = k_dw_eighths[d];
            const uint32_t want_us =
                (uint32_t)(((uint64_t)period_ns * eighths) / (8u * 1000u));
            dw_run_cell(emulated, api, want_us, eighths, period_ns);
        }
        dw_run_invblank_cell(emulated, api, period_ns);
    }
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_DISPLAY_WAIT_PRIORITY
/* D2 -- does an unrelated READY thread change the display wait?
 *
 * The rejected candidate 7a4fafc made sched_wait_vblank() consult the whole TCB
 * table and block the caller whenever ANY other thread was TH_READY, so that a
 * lower-priority asset loader would be scheduled. That fixed the game. It is
 * only defensible if the hardware syscall is itself readiness-dependent, so
 * this case measures exactly that, and separates it from the thing that is
 * genuinely true on hardware: a thread that really blocks really does hand the
 * CPU to a lower-priority peer.
 *
 * Two runs, identical high-priority work:
 *
 *   CONTROL     high-priority thread only.
 *   EXPERIMENT  same thread, plus an always-runnable lower-priority thread that
 *               never performs a blocking call.
 *
 * Per iteration the high thread records the low counter at three points:
 *
 *   c0  before the display wait
 *   c1  after it            -> (c1-c0) is progress made while we were BLOCKED
 *   c2  after a pure CPU spin that issues no blocking call
 *                           -> (c2-c1) is progress made while we were RUNNABLE
 *
 * Strict priority predicts (c2-c1) == 0: a busy higher-priority thread starves
 * a lower-priority one, with no aging. A readiness-dependent syscall would show
 * up as a difference in the WAIT DURATION or total wall time between CONTROL
 * and EXPERIMENT -- same caller, same display state, different answer purely
 * because another thread exists. */

#define DWP_ITERS      120
#define DWP_HIGH_PRIO  0x30
#define DWP_LOW_PRIO   0x50

static volatile uint32_t g_dwp_low_counter;
static volatile int      g_dwp_stop;

/* Always runnable, never blocks: no delay, no wait, no display call. Under
 * strict priority it is legitimate for this to make no progress at all. */
static int dwp_low_thread(SceSize args, void *argp) {
    (void)args; (void)argp;
    while (!g_dwp_stop) {
        g_dwp_low_counter++;
    }
    return 0;
}

static struct {
    uint32_t iters;
    uint32_t w_min, w_max, w_sum;
    uint32_t blocked_delta_sum, runnable_delta_sum;
    uint32_t n_runnable_nonzero;
    uint32_t wall_us;
    uint32_t vc_total;
    uint32_t spin_want_us;
} g_dwp;

static int dwp_high_thread(SceSize args, void *argp) {
    (void)args; (void)argp;
    const uint32_t spin_want = g_dwp.spin_want_us;
    uint32_t w_min = 0xffffffffu, w_max = 0, w_sum = 0;
    uint32_t bsum = 0, rsum = 0, rnz = 0;

    sceDisplayWaitVblankStart();                    /* phase-align */
    const uint32_t vc_start = sceDisplayGetVcount();
    const uint32_t wall0 = sceKernelGetSystemTimeLow();

    for (uint32_t i = 0; i < DWP_ITERS; i++) {
        const uint32_t c0 = g_dwp_low_counter;
        const uint32_t tA = sceKernelGetSystemTimeLow();
        sceDisplayWaitVblankStart();
        const uint32_t tB = sceKernelGetSystemTimeLow();
        const uint32_t c1 = g_dwp_low_counter;

        /* Pure CPU. Issues sceKernelGetSystemTimeLow, which is a clock read, not
         * a blocking call: it must not hand the CPU to a weaker thread. */
        spin_us(tB, spin_want, NULL);
        const uint32_t c2 = g_dwp_low_counter;

        const uint32_t w = (uint32_t)(tB - tA);
        if (w < w_min) w_min = w;
        if (w > w_max) w_max = w;
        w_sum += w;
        bsum += (uint32_t)(c1 - c0);
        const uint32_t rd = (uint32_t)(c2 - c1);
        rsum += rd;
        if (rd) rnz++;
    }

    const uint32_t wall1 = sceKernelGetSystemTimeLow();
    const uint32_t vc_end = sceDisplayGetVcount();
    if (w_min == 0xffffffffu) w_min = 0;

    g_dwp.iters = DWP_ITERS;
    g_dwp.w_min = w_min; g_dwp.w_max = w_max; g_dwp.w_sum = w_sum;
    g_dwp.blocked_delta_sum = bsum;
    g_dwp.runnable_delta_sum = rsum;
    g_dwp.n_runnable_nonzero = rnz;
    g_dwp.wall_us = (uint32_t)(wall1 - wall0);
    g_dwp.vc_total = vc_end - vc_start;
    return 0;
}

/* One run. with_low != 0 creates the always-runnable lower-priority peer. */
static void dwp_run(int emulated, int with_low, uint32_t period_ns) {
    memset((void *)&g_dwp, 0, sizeof(g_dwp));
    g_dwp.spin_want_us = period_ns ? (uint32_t)(period_ns / 4000u) : 4000u;
    g_dwp_low_counter = 0;
    g_dwp_stop = 0;

    SceUID low = -1;
    int low_started = 0;
    if (with_low) {
        low = sceKernelCreateThread("dwp_low", dwp_low_thread, DWP_LOW_PRIO,
                                    0x1000, THREAD_ATTR_USER, NULL);
        if (low >= 0) {
            const int low_start = sceKernelStartThread(low, 0, NULL);
            if (low_start >= 0) low_started = 1;
        }
    }

    uint32_t setup_ok = 0;
    int high_started = 0;
    SceUID high = -1;
    /* The experiment is meaningful only with its always-runnable peer.  Do not
     * silently turn a failed peer setup into the high-only control case. */
    if (!with_low || low_started) {
        high = sceKernelCreateThread("dwp_high", dwp_high_thread, DWP_HIGH_PRIO,
                                     0x2000, THREAD_ATTR_USER, NULL);
        if (high >= 0) {
            const int high_start = sceKernelStartThread(high, 0, NULL);
            if (high_start >= 0) {
                high_started = 1;
                setup_ok = 1u;
                sceKernelWaitThreadEnd(high, NULL);
                sceKernelDeleteThread(high);
            } else {
                sceKernelDeleteThread(high);
                high = -1;
            }
        }
    }

    g_dwp_stop = 1;
    if (low >= 0) {
        if (!low_started) {
            sceKernelDeleteThread(low);
        } else {
            /* The low thread exits on the flag; the join is bounded by a terminate
             * fallback so a probe can never be left with a spinning thread. */
            SceUInt join_us = 2000000u;
            if (sceKernelWaitThreadEnd(low, &join_us) < 0) {
                sceKernelTerminateDeleteThread(low);
            } else {
                sceKernelDeleteThread(low);
            }
        }
    }

    const uint32_t out[] = {
        (uint32_t)with_low, setup_ok, g_dwp.iters, period_ns, g_dwp.spin_want_us,
        g_dwp.w_min, g_dwp.w_max, g_dwp.w_sum,
        g_dwp.wall_us, g_dwp.vc_total,
        g_dwp_low_counter,
        g_dwp.blocked_delta_sum,
        g_dwp.runnable_delta_sum,
        g_dwp.n_runnable_nonzero,
        (uint32_t)DWP_HIGH_PRIO, (uint32_t)DWP_LOW_PRIO,
    };
    emit_record_extended(emulated, "PSP-DISPLAY-003",
                         with_low ? "priority-experiment" : "priority-control",
                         setup_ok && high_started && g_dwp.iters == DWP_ITERS ? "PASS" : "FAIL",
                         setup_ok, out, sizeof(out) / sizeof(out[0]));
}

static void run_display_wait_priority(int emulated) {
    uint32_t calib_frames = 0;
    const uint32_t period_ns = calibrate_period_ns(&calib_frames);
    {
        const uint32_t out[] = { period_ns, calib_frames, (uint32_t)DWP_ITERS,
                                 (uint32_t)DWP_HIGH_PRIO, (uint32_t)DWP_LOW_PRIO };
        emit_record_extended(emulated, "PSP-DISPLAY-003", "calibration",
                             period_ns ? "PASS" : "FAIL", period_ns,
                             out, sizeof(out) / sizeof(out[0]));
    }
    if (!period_ns) return;
    dwp_run(emulated, 0, period_ns);   /* control first */
    dwp_run(emulated, 1, period_ns);   /* then the always-ready peer */
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_DISPLAY_VBLANK_WINDOW
/* D3 -- where in the period is the vblank interval, and how long is it?
 *
 * D1 already proves the interval BEGINS at the vblank start edge rather than
 * ending at it: a sceDisplayWaitVblankStart issued while sceDisplayIsVblank()
 * was true waited a FULL period, which is only possible if the caller had just
 * crossed a start edge. Nakagawa currently models the window at the opposite
 * end of the period (sched_display_is_vblank() tests the LAST 1500 us before
 * the next edge), so the placement and the width both need a measurement rather
 * than a constant nobody sourced.
 *
 * Method: align to the edge, then poll sceDisplayIsVblank() and timestamp the
 * transition to false. Also record hcount at entry and exit so the window can be
 * expressed in the display's own units, not just microseconds. All loops carry
 * an iteration cap so a stuck flag yields a finite record. */

#define VW_TRIALS 48
#define VW_POLL_CAP 4000000u

static void run_display_vblank_window(int emulated) {
    uint32_t calib_frames = 0;
    const uint32_t period_ns = calibrate_period_ns(&calib_frames);

    uint32_t trials = 0, clean = 0;
    uint32_t d_min = 0xffffffffu, d_max = 0, d_sum = 0;
    uint32_t entry_true = 0;                 /* IsVblank already true right after the edge */
    uint32_t hc_in_min = 0xffffffffu, hc_in_max = 0;
    uint32_t hc_out_min = 0xffffffffu, hc_out_max = 0;
    uint32_t lat_min = 0xffffffffu, lat_max = 0;   /* edge -> first sample latency */

    for (uint32_t k = 0; k < VW_TRIALS; k++) {
        sceDisplayWaitVblankStart();
        const uint32_t t_edge = sceKernelGetSystemTimeLow();
        const int first = sceDisplayIsVblank();
        const uint32_t hc_in = (uint32_t)sceDisplayGetCurrentHcount();
        const uint32_t t_first = sceKernelGetSystemTimeLow();
        trials++;
        if (first) entry_true++;

        /* Poll to the falling edge. */
        uint32_t t_fall = t_first;
        uint32_t hc_out = hc_in;
        int fell = 0;
        for (uint32_t i = 0; i < VW_POLL_CAP; i++) {
            if (!sceDisplayIsVblank()) {
                t_fall = sceKernelGetSystemTimeLow();
                hc_out = (uint32_t)sceDisplayGetCurrentHcount();
                fell = 1;
                break;
            }
            s_spin_sink = i;
        }
        if (!first || !fell) continue;
        clean++;

        const uint32_t dur = (uint32_t)(t_fall - t_edge);
        const uint32_t lat = (uint32_t)(t_first - t_edge);
        if (dur < d_min) d_min = dur;
        if (dur > d_max) d_max = dur;
        d_sum += dur;
        if (lat < lat_min) lat_min = lat;
        if (lat > lat_max) lat_max = lat;
        if (hc_in < hc_in_min) hc_in_min = hc_in;
        if (hc_in > hc_in_max) hc_in_max = hc_in;
        if (hc_out < hc_out_min) hc_out_min = hc_out;
        if (hc_out > hc_out_max) hc_out_max = hc_out;
    }

    if (d_min == 0xffffffffu) d_min = 0;
    if (lat_min == 0xffffffffu) lat_min = 0;
    if (hc_in_min == 0xffffffffu) hc_in_min = 0;
    if (hc_out_min == 0xffffffffu) hc_out_min = 0;

    const uint32_t out[] = {
        period_ns, calib_frames, trials, clean, entry_true,
        d_min, d_max, d_sum,
        lat_min, lat_max,
        hc_in_min, hc_in_max, hc_out_min, hc_out_max,
    };
    emit_record_extended(emulated, "PSP-DISPLAY-004", "vblank-window",
                         clean ? "PASS" : "FAIL", clean,
                         out, sizeof(out) / sizeof(out[0]));
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_MUTEX_REFER_UNLOCKED
static uint32_t run_mutex_refer_unlocked_case(uint32_t *out0, uint32_t *out1,
                                              uint32_t *out2, uint32_t *out3,
                                              uint32_t *out4) {
    const SceUID self = sceKernelGetThreadId();
    SceKernelMutexInfo info1;
    SceKernelMutexInfo info2;
    SceKernelMutexInfo info3;
    memset(&info1, 0, sizeof(info1));
    memset(&info2, 0, sizeof(info2));
    memset(&info3, 0, sizeof(info3));
    info1.size = sizeof(info1);
    info2.size = sizeof(info2);
    info3.size = sizeof(info3);

    const SceUID m1 = sceKernelCreateMutex("oracle-m1", 0, 0, NULL);
    const int r1 = m1 >= 0 ? sceKernelReferMutexStatus(m1, &info1) : -1;

    const SceUID m2 = sceKernelCreateMutex("oracle-m2", 0, 1, NULL);
    const int r2 = m2 >= 0 ? sceKernelReferMutexStatus(m2, &info2) : -1;

    const int unlock2 = m2 >= 0 ? sceKernelUnlockMutex(m2, 1) : -1;
    const int r3 = m2 >= 0 ? sceKernelReferMutexStatus(m2, &info3) : -1;

    if (m1 >= 0) sceKernelDeleteMutex(m1);
    if (m2 >= 0) sceKernelDeleteMutex(m2);

    *out0 = (uint32_t)(m1 >= 0) |
            ((uint32_t)(r1 == 0) << 1) |
            ((uint32_t)(m2 >= 0) << 2) |
            ((uint32_t)(r2 == 0) << 3) |
            ((uint32_t)(unlock2 == 0) << 4) |
            ((uint32_t)(r3 == 0) << 5) |
            ((uint32_t)(info2.lockThread == self) << 6);

    *out1 = (uint32_t)info1.lockThread; /* raw lockThread when unlocked at creation */
    *out2 = (uint32_t)info2.lockThread; /* raw lockThread when locked at creation */
    *out3 = (uint32_t)info3.lockThread; /* raw lockThread when unlocked after unlock */
    *out4 = (uint32_t)self;

    return m1 >= 0 && r1 == 0 && m2 >= 0 && r2 == 0 && unlock2 == 0 && r3 == 0;
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_MUTEX_TIMEOUT_QUANTA
static volatile SceUID s_timeout_mutex;
static volatile SceUID s_timeout_sema;
static volatile uint32_t s_timeout_out[17];

static int timeout_worker_entry(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    const uint32_t intervals[] = {1, 10, 25, 50, 100, 250, 500, 1000, 2500};
    uint32_t ret_words[9] = {0};
    uint32_t min_us[9];
    uint32_t max_us[9];
    for (int i = 0; i < 9; i++) {
        min_us[i] = 0xffffffffu;
        max_us[i] = 0;
    }

    for (int i = 0; i < 9; i++) {
        uint32_t req = intervals[i];
        for (int trial = 0; trial < 10; trial++) {
            uint32_t to = req;
            uint64_t t0 = sceKernelGetSystemTimeWide();
            int res = sceKernelLockMutex(s_timeout_mutex, 1, &to);
            uint64_t t1 = sceKernelGetSystemTimeWide();
            (void)res;
            uint32_t elapsed = (uint32_t)(t1 - t0);
            if (elapsed < min_us[i]) min_us[i] = elapsed;
            if (elapsed > max_us[i]) max_us[i] = elapsed;
            ret_words[i] = to;
        }
    }

    uint32_t cb_to = 250;
    uint64_t cb_t0 = sceKernelGetSystemTimeWide();
    int cb_res = sceKernelLockMutexCB(s_timeout_mutex, 1, &cb_to);
    uint64_t cb_t1 = sceKernelGetSystemTimeWide();
    (void)cb_res;
    uint32_t cb_elapsed = (uint32_t)(cb_t1 - cb_t0);

    uint32_t early_to = 100000;
    sceKernelSignalSema(s_timeout_sema, 1);
    uint64_t early_t0 = sceKernelGetSystemTimeWide();
    int early_res = sceKernelLockMutex(s_timeout_mutex, 1, &early_to);
    uint64_t early_t1 = sceKernelGetSystemTimeWide();
    uint32_t early_elapsed = (uint32_t)(early_t1 - early_t0);

    s_timeout_out[0] = 1;
    s_timeout_out[1] = ret_words[0]; /* 1us returned toptr */
    s_timeout_out[2] = min_us[0];
    s_timeout_out[3] = max_us[0];
    s_timeout_out[4] = ret_words[2]; /* 25us returned toptr */
    s_timeout_out[5] = min_us[2];
    s_timeout_out[6] = max_us[2];
    s_timeout_out[7] = ret_words[5]; /* 250us returned toptr */
    s_timeout_out[8] = min_us[5];
    s_timeout_out[9] = max_us[5];
    s_timeout_out[10] = ret_words[7]; /* 1000us returned toptr */
    s_timeout_out[11] = min_us[7];
    s_timeout_out[12] = max_us[7];
    s_timeout_out[13] = cb_to;
    s_timeout_out[14] = cb_elapsed;
    s_timeout_out[15] = early_to;
    s_timeout_out[16] = early_elapsed;

    return (int)early_res;
}

static uint32_t run_mutex_timeout_quanta_case(uint32_t *out, size_t max_out) {
    s_timeout_mutex = sceKernelCreateMutex("oracle-m-to", 0, 1, NULL);
    s_timeout_sema = sceKernelCreateSema("oracle-s-to", 0, 0, 1, NULL);
    if (s_timeout_mutex < 0 || s_timeout_sema < 0) {
        if (s_timeout_mutex >= 0) sceKernelDeleteMutex(s_timeout_mutex);
        if (s_timeout_sema >= 0) sceKernelDeleteSema(s_timeout_sema);
        return 0;
    }

    SceUID worker = sceKernelCreateThread("oracle-w-to", timeout_worker_entry,
                                          0x20, 0x4000, 0, NULL);
    if (worker < 0) {
        sceKernelDeleteMutex(s_timeout_mutex);
        sceKernelDeleteSema(s_timeout_sema);
        return 0;
    }

    sceKernelStartThread(worker, 0, NULL);
    sceKernelWaitSema(s_timeout_sema, 1, NULL);
    sceKernelDelayThread(500);
    sceKernelUnlockMutex(s_timeout_mutex, 1);

    sceKernelWaitThreadEnd(worker, NULL);
    sceKernelDeleteThread(worker);
    sceKernelDeleteMutex(s_timeout_mutex);
    sceKernelDeleteSema(s_timeout_sema);

    for (size_t i = 0; i < 17 && i < max_out; i++) {
        out[i] = s_timeout_out[i];
    }
    return 1;
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_MUTEX_PRIORITY_INHERITANCE
static volatile SceUID s_prio_m;
static volatile SceUID s_prio_sema_started;
static volatile SceUID s_prio_sema_unlocked;
static volatile uint32_t s_owner_self_prio;

static int prio_owner_entry(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    sceKernelLockMutex(s_prio_m, 1, NULL);
    sceKernelSignalSema(s_prio_sema_started, 1);
    sceKernelWaitSema(s_prio_sema_unlocked, 1, NULL);
    s_owner_self_prio = (uint32_t)sceKernelGetThreadCurrentPriority();
    sceKernelUnlockMutex(s_prio_m, 1);
    return 0;
}

static int prio_waiter_entry(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    sceKernelLockMutex(s_prio_m, 1, NULL);
    sceKernelUnlockMutex(s_prio_m, 1);
    return 0;
}

static uint32_t run_mutex_priority_inheritance_case(uint32_t *out0, uint32_t *out1,
                                                    uint32_t *out2, uint32_t *out3,
                                                    uint32_t *out4, uint32_t *out5,
                                                    uint32_t *out6) {
    s_prio_m = sceKernelCreateMutex("oracle-m-prio", 0x100, 0, NULL);
    s_prio_sema_started = sceKernelCreateSema("oracle-s-start", 0, 0, 1, NULL);
    s_prio_sema_unlocked = sceKernelCreateSema("oracle-s-unl", 0, 0, 1, NULL);

    SceUID owner = sceKernelCreateThread("oracle-owner", prio_owner_entry, 0x30, 0x4000, 0, NULL);
    SceUID waiter = sceKernelCreateThread("oracle-waiter", prio_waiter_entry, 0x20, 0x4000, 0, NULL);

    sceKernelStartThread(owner, 0, NULL);
    sceKernelWaitSema(s_prio_sema_started, 1, NULL);

    SceKernelThreadInfo info_before;
    memset(&info_before, 0, sizeof(info_before));
    info_before.size = sizeof(info_before);
    sceKernelReferThreadStatus(owner, &info_before);

    sceKernelStartThread(waiter, 0, NULL);
    sceKernelDelayThread(1000);

    SceKernelThreadInfo info_during;
    memset(&info_during, 0, sizeof(info_during));
    info_during.size = sizeof(info_during);
    sceKernelReferThreadStatus(owner, &info_during);

    sceKernelSignalSema(s_prio_sema_unlocked, 1);
    sceKernelWaitThreadEnd(owner, NULL);
    sceKernelWaitThreadEnd(waiter, NULL);

    SceKernelThreadInfo info_after;
    memset(&info_after, 0, sizeof(info_after));
    info_after.size = sizeof(info_after);
    sceKernelReferThreadStatus(owner, &info_after);

    sceKernelDeleteThread(owner);
    sceKernelDeleteThread(waiter);
    sceKernelDeleteMutex(s_prio_m);
    sceKernelDeleteSema(s_prio_sema_started);
    sceKernelDeleteSema(s_prio_sema_unlocked);

    *out0 = 1;
    *out1 = (uint32_t)info_before.currentPriority;
    *out2 = (uint32_t)info_during.currentPriority;
    *out3 = s_owner_self_prio;
    *out4 = (uint32_t)info_after.currentPriority;
    *out5 = (uint32_t)info_during.initPriority;
    *out6 = 0;
    return 1;
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_MUTEX_INTERRUPT_CONTEXT
/* Interrupt-context proof from user mode. This probe is a user-mode module, so
   it cannot import InterruptManagerForKernel (sceKernelIsIntrContext): the PSP
   refuses to load a user-mode PRX that imports a kernel-only library. The proof
   is by construction instead: each trial is written by oracle_subintr_handler,
   which only the VBLANK sub-interrupt dispatch calls. The handler also records
   the raw return of sceKernelIsCpuIntrEnable() (the user Kernel_Library export
   from pspintrman.h) as context only.
   Pass rule (machinery only, corrected 2026-10-15): a trial is PASS with result 1
   when the handler reached the end of its body, so all six mutex cells were
   written and the trial was stored. No returned value is compared with an
   expected value in this probe or in the host checker; the conformance matrix in
   src/rt/intr_conformance.h compares them with measured cells. The corrected
   probe is re-measured at the next PSP session. */

/* MUTEX_INTR_TRIALS: number of VBLANK firings to sample.  Each firing emits
   one protocol record with a trial-indexed case_id (mutex-interrupt-context-t00
   .. mutex-interrupt-context-t19), so the parser sees 20 independent records.
   20 trials establish reproducibility and expose any per-firing variance. */
#define MUTEX_INTR_TRIALS 20

/* Per-trial result structure written by the VBLANK sub-interrupt handler.
   All fields are set atomically from within the ISR; main thread reads them
   only after s_subintr_count is incremented and the mutex mutex cycle resets. */
typedef struct {
    uint32_t intr_enabled; /* sceKernelIsCpuIntrEnable() return value from ISR */
    uint32_t r_bad_uid;   /* LockMutex(0x7fffffff, 1, NULL)  -- bad UID         */
    uint32_t r_bad_cnt;   /* LockMutex(valid, 0, NULL)        -- bad count       */
    uint32_t r_lock;      /* LockMutex(valid_unlocked, 1, NULL)                  */
    uint32_t r_lock_cb;   /* LockMutexCB(valid_unlocked, 1, NULL)                */
    uint32_t r_try;       /* TryLockMutex(valid_unlocked, 1)                     */
    uint32_t r_unlock;    /* UnlockMutex(main_owned, 1) -- non-owner unlock      */
    uint32_t done;        /* set last: every cell above is written and the trial is stored */
} IntrTrial;

static volatile int s_subintr_count;
static volatile SceUID s_intr_m_unlocked;   /* unlocked mutex (main does NOT hold) */
static volatile SceUID s_intr_m_main_owned; /* locked mutex owned by main thread    */
static IntrTrial s_trials[MUTEX_INTR_TRIALS];

/* VBLANK sub-interrupt handler.  Fires once per vertical blank (~60 Hz).
   Increments s_subintr_count only after writing all six cell results so the
   main thread can use s_subintr_count as the ready sentinel.  Records
   sceKernelIsCpuIntrEnable() as the first call, before any mutex operation,
   as context only. */
static int oracle_subintr_handler(int subintr, void *arg) {
    (void)subintr;
    (void)arg;
    int idx = s_subintr_count;
    if (idx >= MUTEX_INTR_TRIALS) {
        return 0;
    }
    IntrTrial t;
    /* Context only: the value is recorded, and the pass rule does not read it. */
    t.intr_enabled = (uint32_t)sceKernelIsCpuIntrEnable();
    /* Cell A: bad UID.  PRX must already have context-check before lookup. */
    t.r_bad_uid  = (uint32_t)sceKernelLockMutex(0x7fffffff, 1, NULL);
    /* Cell B: valid UID, bad count (0).  Context vs count ordering cell. */
    t.r_bad_cnt  = (uint32_t)sceKernelLockMutex((SceUID)s_intr_m_unlocked, 0, NULL);
    /* Cell C: valid UID, valid count, mutex unlocked.  Nominal lock-from-ISR. */
    t.r_lock     = (uint32_t)sceKernelLockMutex((SceUID)s_intr_m_unlocked, 1, NULL);
    /* Cell D: same as C but CB variant.  Context check must still fire. */
    t.r_lock_cb  = (uint32_t)sceKernelLockMutexCB((SceUID)s_intr_m_unlocked, 1, NULL);
    /* Cell E: TryLockMutex -- no blocking; no context gate documented. */
    t.r_try      = (uint32_t)sceKernelTryLockMutex((SceUID)s_intr_m_unlocked, 1);
    /* Cell F: unlock a mutex owned by the main thread -- non-owner unlock. */
    t.r_unlock   = (uint32_t)sceKernelUnlockMutex((SceUID)s_intr_m_main_owned, 1);
    t.done = 1u;
    s_trials[idx] = t;
    /* Barrier: write count last so main only reads a complete trial. */
    s_subintr_count = idx + 1;
    return 0;
}

/* Emit one protocol record per trial.
   case_id format: mutex-interrupt-context-tNN (NN = zero-padded trial index).
   out0 = intr_enabled (context only), out1..out6 = six cell raw return values.
   Machinery-only verdict: PASS with result 1 when the handler completed the trial.
   The returned values are not compared with any expected value here. */
static void emit_intr_trial(int emulated, int trial, const IntrTrial *t) {
    char case_id[48];
    snprintf(case_id, sizeof(case_id), "mutex-interrupt-context-t%02d", trial);
    uint32_t out[7];
    out[0] = t->intr_enabled;
    out[1] = t->r_bad_uid;
    out[2] = t->r_bad_cnt;
    out[3] = t->r_lock;
    out[4] = t->r_lock_cb;
    out[5] = t->r_try;
    out[6] = t->r_unlock;
    /* pass iff the handler completed the trial: every cell above is written and the trial is stored. */
    int pass = (t->done == 1u);
    emit_mutex_test(emulated, case_id, pass, pass ? 1u : 0u, out, 7);
}

static uint32_t run_mutex_interrupt_context_case(int emulated) {
    s_subintr_count = 0;
    for (int i = 0; i < MUTEX_INTR_TRIALS; i++) {
        IntrTrial z = {0, 0, 0, 0, 0, 0, 0, 0};
        s_trials[i] = z;
    }

    /* Create fixtures before enabling the interrupt so the handler always
       sees valid UIDs in s_intr_m_unlocked and s_intr_m_main_owned. */
    s_intr_m_unlocked   = sceKernelCreateMutex("oracle-intr-unl", 0, 0, NULL);
    s_intr_m_main_owned = sceKernelCreateMutex("oracle-intr-own", 0, 1, NULL);
    /* s_intr_m_main_owned initialCount=1: main thread is owner. ISR Cell F
       tests unlock from non-owner (the ISR thread context, if any). */

    int reg = sceKernelRegisterSubIntrHandler(PSP_VBLANK_INT, 0,
                                              oracle_subintr_handler, NULL);
    if (reg >= 0) {
        probe_track_subintr(PSP_VBLANK_INT, 0, sceKernelReleaseSubIntrHandler);
    }
    int ena = sceKernelEnableSubIntr(PSP_VBLANK_INT, 0);

    /* Wait for all MUTEX_INTR_TRIALS to complete.  VBLANK fires at ~60 Hz so
       20 trials need at most ~400 ms.  1000 x 1 ms is a generous timeout. */
    for (int i = 0; i < 1000 && s_subintr_count < MUTEX_INTR_TRIALS; i++) {
        sceKernelDelayThread(1000);
    }

    sceKernelDisableSubIntr(PSP_VBLANK_INT, 0);
    sceKernelReleaseSubIntrHandler(PSP_VBLANK_INT, 0);

    if (s_intr_m_unlocked >= 0)   sceKernelDeleteMutex((SceUID)s_intr_m_unlocked);
    if (s_intr_m_main_owned >= 0) sceKernelDeleteMutex((SceUID)s_intr_m_main_owned);

    /* Emit header record: raw register and enable returns as context, then the completed count. */
    {
        uint32_t hdr[3];
        hdr[0] = (uint32_t)reg;
        hdr[1] = (uint32_t)ena;
        hdr[2] = (uint32_t)s_subintr_count;
        int pass = (s_subintr_count == MUTEX_INTR_TRIALS);
        emit_mutex_test(emulated, "mutex-interrupt-context", pass, pass ? 1u : 0u,
                        hdr, 3);
    }

    /* Emit per-trial records. */
    int n = s_subintr_count;
    if (n > MUTEX_INTR_TRIALS) n = MUTEX_INTR_TRIALS;
    for (int i = 0; i < n; i++) {
        emit_intr_trial(emulated, i, (const IntrTrial *)&s_trials[i]);
    }

    return (uint32_t)(s_subintr_count == MUTEX_INTR_TRIALS);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_MBX_DELETE_WAIT
#define MBX_RECEIVE_TIMEOUT_US 500000u
#define MBX_RECEIVE_JOIN_TIMEOUT_US 1500000u
#define MBX_CONTROL_TIMEOUT_US 50000u
#define MBX_NOT_CAPTURED 0xffffffffu

/*
   Record contract:
   mbx-delete-wait result = raw DeleteMbx; out0..out25 are mailbox UID,
   receiver TID, StartThread rc, pre-delete ReferThreadStatus rc/status/
   waitType/waitId/completion count, raw ReceiveMbx rc, output message pointer,
   sentinel-unchanged bit, requested/remaining timeout, receive-entry-to-delete-
   entry elapsed, delete-entry-to-receive-return elapsed, receive-entry-to-return
   elapsed, bounded WaitThreadEnd rc, post-join completion count,
   post-join ReferThreadStatus rc/status/waitType/waitId, worker cleanup rc
   (DeleteThread after a successful join, otherwise TerminateDeleteThread),
   post-delete ReferMbxStatus rc, raw waiter count (not-captured if query fails),
   and final mailbox cleanup rc (zero means the first DeleteMbx already
   removed the object; otherwise this field records one cleanup retry).

   mbx-timeout-control result = raw ReceiveMbx; out0..out7 are its separate
   mailbox UID, output pointer, sentinel-unchanged bit, requested/remaining
   timeout, elapsed time, pre-cleanup ReferMbxStatus rc, and cleanup DeleteMbx
   rc. PASS gates only the probe's setup, blocked-state, completion, and cleanup
   integrity checks. The ReceiveMbx result and message pointers remain raw
   observations; no WAIT_DELETE return code is treated as an expected result.
*/
static volatile int s_mbx_delete_wait_uid;
static volatile uint32_t s_mbx_receive_entry_us;
static volatile uint32_t s_mbx_receive_return_us;
static volatile uint32_t s_mbx_receive_remaining_us;
static volatile uint32_t s_mbx_receive_completion_count;
static volatile int s_mbx_receive_rc;
static void * volatile s_mbx_receive_message;
static uint32_t s_mbx_message_sentinel;

static int mbx_delete_wait_receiver(SceSize args, void *argp) {
    (void)args;
    (void)argp;

    SceUInt timeout = MBX_RECEIVE_TIMEOUT_US;
    void *message = &s_mbx_message_sentinel;
    s_mbx_receive_entry_us = sceKernelGetSystemTimeLow();
    s_mbx_receive_rc = sceKernelReceiveMbx(
        (SceUID)s_mbx_delete_wait_uid, &message, &timeout);
    s_mbx_receive_message = message;
    s_mbx_receive_remaining_us = timeout;
    s_mbx_receive_return_us = sceKernelGetSystemTimeLow();
    s_mbx_receive_completion_count++;
    return 0;
}

static uint32_t run_mbx_delete_wait(int emulated) {
    uint32_t out[26];
    for (size_t i = 0; i < sizeof(out) / sizeof(out[0]); i++) {
        out[i] = MBX_NOT_CAPTURED;
    }

    s_mbx_receive_entry_us = 0;
    s_mbx_receive_return_us = 0;
    s_mbx_receive_remaining_us = MBX_NOT_CAPTURED;
    s_mbx_receive_completion_count = 0;
    s_mbx_receive_rc = (int)MBX_NOT_CAPTURED;
    s_mbx_message_sentinel = 0x4d425853u;
    s_mbx_receive_message = &s_mbx_message_sentinel;

    const SceUID mbx = sceKernelCreateMbx("oracle-delete-mbx", 0, NULL);
    int delete_rc = (int)MBX_NOT_CAPTURED;
    int start_rc = (int)MBX_NOT_CAPTURED;
    int pre_status_rc = (int)MBX_NOT_CAPTURED;
    int wait_rc = (int)MBX_NOT_CAPTURED;
    int thread_cleanup_rc = (int)MBX_NOT_CAPTURED;
    uint32_t delete_entry_us = 0;
    uint32_t receive_entry_at_delete = 0;
    uint32_t receive_elapsed_us = 0;
    int receiver_started = 0;
    SceUID receiver = -1;
    uint32_t pre_status = MBX_NOT_CAPTURED;

    out[0] = (uint32_t)mbx;
    if (mbx >= 0) {
        s_mbx_delete_wait_uid = mbx;
        receiver = sceKernelCreateThread(
            "oracle-mbx-rx", mbx_delete_wait_receiver, 0x10, 0x1000,
            THREAD_ATTR_USER, NULL);
    }
    out[1] = (uint32_t)receiver;

    if (mbx >= 0 && receiver >= 0) {
        start_rc = sceKernelStartThread(receiver, 0, NULL);
        if (start_rc == 0) {
            receiver_started = 1;
            SceKernelThreadInfo before;
            memset(&before, 0, sizeof(before));
            before.size = sizeof(before);
            pre_status_rc = sceKernelReferThreadStatus(receiver, &before);
            pre_status = (uint32_t)before.status;
            out[4] = pre_status;
            out[5] = (uint32_t)before.waitType;
            out[6] = (uint32_t)before.waitId;
        }
    }
    out[2] = (uint32_t)start_rc;
    out[3] = (uint32_t)pre_status_rc;
    out[7] = s_mbx_receive_completion_count;

    if (mbx >= 0) {
        delete_entry_us = sceKernelGetSystemTimeLow();
        receive_entry_at_delete = s_mbx_receive_entry_us;
        if (receiver_started) {
            out[13] = delete_entry_us - receive_entry_at_delete;
        }
        delete_rc = sceKernelDeleteMbx(mbx);

        if (receiver_started) {
            SceUInt join_timeout = MBX_RECEIVE_JOIN_TIMEOUT_US;
            wait_rc = sceKernelWaitThreadEnd(receiver, &join_timeout);
            out[16] = (uint32_t)wait_rc;
            out[17] = s_mbx_receive_completion_count;
            out[8] = (uint32_t)s_mbx_receive_rc;
            out[9] = (uint32_t)(uintptr_t)s_mbx_receive_message;
            out[10] = (uint32_t)(
                s_mbx_receive_message == &s_mbx_message_sentinel);
            out[11] = MBX_RECEIVE_TIMEOUT_US;
            out[12] = s_mbx_receive_remaining_us;

            if (s_mbx_receive_completion_count == 1) {
                receive_elapsed_us = s_mbx_receive_return_us - receive_entry_at_delete;
                out[14] = s_mbx_receive_return_us - delete_entry_us;
                out[15] = receive_elapsed_us;
            }

            SceKernelThreadInfo after;
            memset(&after, 0, sizeof(after));
            after.size = sizeof(after);
            out[18] = (uint32_t)sceKernelReferThreadStatus(receiver, &after);
            out[19] = (uint32_t)after.status;
            out[20] = (uint32_t)after.waitType;
            out[21] = (uint32_t)after.waitId;

            if (wait_rc == 0) {
                thread_cleanup_rc = sceKernelDeleteThread(receiver);
            } else {
                thread_cleanup_rc = sceKernelTerminateDeleteThread(receiver);
            }
        } else if (receiver >= 0) {
            thread_cleanup_rc = sceKernelDeleteThread(receiver);
        }
    }

    out[22] = (uint32_t)thread_cleanup_rc;
    out[11] = MBX_RECEIVE_TIMEOUT_US;
    if (mbx >= 0) {
        SceKernelMbxInfo after_delete;
        memset(&after_delete, 0, sizeof(after_delete));
        after_delete.size = sizeof(after_delete);
        const int refer_mbx_rc = sceKernelReferMbxStatus(mbx, &after_delete);
        out[23] = (uint32_t)refer_mbx_rc;
        if (refer_mbx_rc == 0) {
            out[24] = (uint32_t)after_delete.numWaitThreads;
        }
        out[25] = (uint32_t)(delete_rc == 0 ? 0 : sceKernelDeleteMbx(mbx));
    }

    const int primary_pass =
        mbx >= 0 &&
        receiver >= 0 &&
        start_rc == 0 &&
        pre_status_rc == 0 &&
        (pre_status & PSP_THREAD_WAITING) != 0 &&
        out[5] == 5u &&
        out[6] == (uint32_t)mbx &&
        out[7] == 0u &&
        delete_rc == 0 &&
        wait_rc == 0 &&
        out[17] == 1u &&
        out[13] < MBX_RECEIVE_TIMEOUT_US &&
        out[14] < MBX_RECEIVE_TIMEOUT_US &&
        receive_elapsed_us < MBX_RECEIVE_TIMEOUT_US &&
        out[18] == 0u &&
        out[22] == 0u &&
        out[25] == 0u;
    emit_record_extended(emulated, "PSP-KERNEL-001", "mbx-delete-wait",
                         primary_pass ? "PASS" : "FAIL",
                         (uint32_t)delete_rc, out,
                         sizeof(out) / sizeof(out[0]));

    uint32_t control_out[8];
    for (size_t i = 0; i < sizeof(control_out) / sizeof(control_out[0]); i++) {
        control_out[i] = MBX_NOT_CAPTURED;
    }
    const SceUID control_mbx =
        sceKernelCreateMbx("oracle-mbx-timeout", 0, NULL);
    int control_receive_rc = (int)MBX_NOT_CAPTURED;
    int control_status_rc = (int)MBX_NOT_CAPTURED;
    int control_cleanup_rc = (int)MBX_NOT_CAPTURED;
    uint32_t control_elapsed_us = 0;
    int control_receive_called = 0;
    control_out[0] = (uint32_t)control_mbx;

    if (control_mbx >= 0) {
        uint32_t control_sentinel = 0x4d425843u;
        void *control_message = &control_sentinel;
        SceUInt control_timeout = MBX_CONTROL_TIMEOUT_US;
        const uint32_t control_start_us = sceKernelGetSystemTimeLow();
        control_receive_rc =
            sceKernelReceiveMbx(control_mbx, &control_message, &control_timeout);
        control_elapsed_us = sceKernelGetSystemTimeLow() - control_start_us;
        control_receive_called = 1;
        control_out[1] = (uint32_t)(uintptr_t)control_message;
        control_out[2] = (uint32_t)(control_message == &control_sentinel);
        control_out[3] = MBX_CONTROL_TIMEOUT_US;
        control_out[4] = control_timeout;
        control_out[5] = control_elapsed_us;

        SceKernelMbxInfo control_info;
        memset(&control_info, 0, sizeof(control_info));
        control_info.size = sizeof(control_info);
        control_status_rc =
            sceKernelReferMbxStatus(control_mbx, &control_info);
        control_cleanup_rc = sceKernelDeleteMbx(control_mbx);
        control_out[6] = (uint32_t)control_status_rc;
        control_out[7] = (uint32_t)control_cleanup_rc;
    }

    const int control_pass =
        control_mbx >= 0 &&
        control_receive_called &&
        control_status_rc == 0 &&
        control_cleanup_rc == 0;
    emit_record_extended(emulated, "PSP-KERNEL-001", "mbx-timeout-control",
                         control_pass ? "PASS" : "FAIL",
                         (uint32_t)control_receive_rc, control_out,
                         sizeof(control_out) / sizeof(control_out[0]));

    uint32_t done_out[1] = {2u};
    emit_record_extended(emulated, "PSP-KERNEL-001", "mbx-done", "PASS",
                         0, done_out, sizeof(done_out) / sizeof(done_out[0]));

    return (uint32_t)(primary_pass && control_pass);
}
#endif

static int probe_teardown_children(void) {
    int success = 1;
    for (size_t i = 0; i < PROBE_TEARDOWN_CAPACITY; i++) {
        if (!s_owned_threads[i].active) continue;
        SceKernelThreadInfo info;
        memset(&info, 0, sizeof(info));
        info.size = sizeof(info);
        if (sceKernelReferThreadStatus(s_owned_threads[i].uid, &info) < 0) {
            s_owned_threads[i].active = 0;
            continue;
        }
        if (probe_terminate_delete_thread(s_owned_threads[i].uid) < 0) {
            success = 0;
        }
        memset(&info, 0, sizeof(info));
        info.size = sizeof(info);
        if (sceKernelReferThreadStatus(s_owned_threads[i].uid, &info) >= 0) {
            success = 0;
            /* The atomic helper untracks after a successful call, but a
               still-visible UID means the teardown contract was not met.
               Keep ownership live so the final verdict cannot swallow the
               residue or lose a later cleanup attempt. */
            s_owned_threads[i].active = 1;
        } else {
            s_owned_threads[i].active = 0;
        }
    }
    return success;
}

static int probe_teardown_objects(void) {
    int success = 1;
    for (size_t i = 0; i < PROBE_TEARDOWN_CAPACITY; i++) {
        if (!s_owned_objects[i].active) continue;
        if (probe_delete_kernel_object(s_owned_objects[i].uid,
                                       s_owned_objects[i].delete_fn) < 0) {
            success = 0;
        }
    }
    for (size_t i = 0; i < PROBE_TEARDOWN_CAPACITY; i++) {
        if (!s_owned_subintr[i].active) continue;
        if (s_owned_subintr[i].release_fn(s_owned_subintr[i].intr,
                                          s_owned_subintr[i].sub) < 0) {
            success = 0;
        } else {
            s_owned_subintr[i].active = 0;
        }
    }
    return success;
}

static int probe_teardown_io_audio(void) {
    int success = 1;
    for (size_t i = 0; i < PROBE_TEARDOWN_CAPACITY; i++) {
        if (!s_owned_audio[i].active) continue;
        if (s_owned_audio[i].release_fn(s_owned_audio[i].channel) < 0) {
            success = 0;
        } else {
            s_owned_audio[i].active = 0;
        }
    }
    for (size_t i = 0; i < PROBE_TEARDOWN_CAPACITY; i++) {
        if (!s_owned_fds[i].active) continue;
        if (probe_io_close(s_owned_fds[i].uid) < 0) {
            success = 0;
        }
    }
    return success;
}

static int probe_teardown_memory(void) {
    int success = 1;
    for (size_t i = 0; i < PROBE_TEARDOWN_CAPACITY; i++) {
        if (!s_owned_memory[i].active) continue;
        if (probe_free_partition_memory(s_owned_memory[i].uid) < 0) {
            success = 0;
        }
    }
    return success;
}

static int probe_teardown_state(void) {
    int success = 1;
    if (s_have_clock_state) {
#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_VCODEC_WORDS
        if (scePowerGetCpuClockFrequencyInt() != s_boot_cpu_mhz ||
            scePowerGetBusClockFrequencyInt() != s_boot_bus_mhz) success = 0;
#else
        if (scePowerGetCpuClockFrequencyInt() != s_boot_cpu_mhz) {
            if (scePowerSetCpuClockFrequency(s_boot_cpu_mhz) < 0 ||
                scePowerGetCpuClockFrequencyInt() != s_boot_cpu_mhz) {
                success = 0;
            }
        }
        if (scePowerGetBusClockFrequencyInt() != s_boot_bus_mhz) {
            if (scePowerSetBusClockFrequency(s_boot_bus_mhz) < 0 ||
                scePowerGetBusClockFrequencyInt() != s_boot_bus_mhz) {
                success = 0;
            }
        }
#endif
    } else {
        success = 0;
    }
#if defined(__mips__)
    if (s_have_fcr31_state) {
        uint32_t current_fcr31 = 0;
        __asm__ volatile("cfc1 %0, $31" : "=r"(current_fcr31) :: "memory");
        if (current_fcr31 != s_boot_fcr31) {
            __asm__ volatile("ctc1 %0, $31" :: "r"(s_boot_fcr31) : "memory");
            __asm__ volatile("cfc1 %0, $31" : "=r"(current_fcr31) :: "memory");
            if (current_fcr31 != s_boot_fcr31) success = 0;
        }
    } else {
        success = 0;
    }
#endif
    for (size_t i = 0; i < PROBE_TEARDOWN_CAPACITY; i++) {
        if (s_pending_intr_active[i]) {
            if (probe_resume_intr(s_pending_intr_tokens[i]) < 0) success = 0;
        }
    }
    return success;
}

static int probe_host0_roundtrip(void) {
    uint8_t expected[64];
    uint8_t observed[64];
    for (size_t i = 0; i < sizeof(expected); i++) {
        expected[i] = (uint8_t)(0x5Au ^ (i * 0x25u + (i >> 3)));
    }
    memset(observed, 0, sizeof(observed));
    SceUID fd = sceIoOpen(PROBE_HOST0_ROUNDTRIP_PATH,
                          PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
    if (fd < 0) return 0;
    const int written = sceIoWrite(fd, expected, (SceSize)sizeof(expected));
    const int write_close = sceIoClose(fd);
    if (written != (int)sizeof(expected) || write_close < 0) return 0;

    fd = sceIoOpen(PROBE_HOST0_ROUNDTRIP_PATH, PSP_O_RDONLY, 0);
    if (fd < 0) return 0;
    const int read = sceIoRead(fd, observed, (SceSize)sizeof(observed));
    const int read_close = sceIoClose(fd);
    return read == (int)sizeof(observed) && read_close >= 0 &&
           memcmp(expected, observed, sizeof(expected)) == 0;
}

static int probe_teardown_host0(int emulated) {
    if (emulated) return PROBE_TEARDOWN_SKIPPED;
    int success = 1;
    for (size_t i = 0; i < PROBE_TEARDOWN_PATH_CAPACITY; i++) {
        if (!s_owned_paths[i].active) continue;
        if (probe_io_remove(s_owned_paths[i].path) < 0) {
            success = 0;
        } else {
            s_owned_paths[i].active = 0;
        }
    }
    return probe_host0_roundtrip() && success
               ? PROBE_TEARDOWN_PASSED
               : PROBE_TEARDOWN_FAILED;
}

/* Module lifecycle for repeated launches. PSPSDK's PRX CRT (crt0_prx) creates
   the main thread in module_start and exports no module_stop. Its only path
   that ends main is exit() -> _exit(), which runs _fini and __libcglue_deinit
   and then calls sceKernelExitGame(). PSPLink hooks that call: it resets when
   resetonexit=1 (its default) and otherwise exits the calling thread without
   deleting it. Stopping and unloading a module neither ends nor deletes the
   threads it created. A probe that parks main and is then stopped and
   unloaded by PSPLink therefore leaves main (and the newlib heap) behind.

   The probe owns the stop half of its lifecycle. module_stop asks the parked
   main thread to end. Main runs the CRT's runtime de-initialisation (the
   _exit steps before sceKernelExitGame, which free the newlib heap and the
   C runtime's kernel objects), then exits. module_stop waits a bounded time
   for that end, deletes main, and returns 0. When main does not end within
   the bound, module_stop returns 1 ("cannot stop") instead of removing a
   thread that may still be running: the module stays loaded, and the host's
   unload and snapshot checks report the failure. Main never deletes itself;
   see docs/HARDWARE_ORACLE.md, "Probe teardown for repeated launches". */
extern void _fini(void);
extern void __libcglue_deinit(void);

#define PROBE_MAIN_STOP_TIMEOUT_US 1000000u

static volatile SceUID s_probe_main_thread = -1;
static volatile int s_probe_stop_requested;

static void probe_park_until_stop(void) {
    /* A wakeup that arrives before the sleep is counted, not lost. */
    while (!s_probe_stop_requested) sceKernelSleepThread();
    _fini();
    __libcglue_deinit();
    sceKernelExitThread(0);
}

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_LATE_PRX_TARGET
/* #1106 late-PRX target. Every object below belongs to this module. The waiter blocks on the
   semaphore for the whole measurement window (600 s bound), so it never runs module code on its own. */
#define LATE_PRX_WAIT_US (600u * 1000u * 1000u)
static volatile SceUID s_late_sema = -1;
static volatile SceUID s_late_flag = -1;
static volatile SceUID s_late_cb = -1;
static volatile SceUID s_late_waiter = -1;

static int late_prx_callback(int arg1, int arg2, void *common) {
    (void)arg1;
    (void)arg2;
    (void)common;
    return 0;
}

static int late_prx_waiter(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    SceUInt timeout = LATE_PRX_WAIT_US;
    (void)sceKernelWaitSema(s_late_sema, 1, &timeout);
    for (;;) sceKernelSleepThread();
    return 0;
}

static void run_late_prx_target(int emulated) {
    s_late_sema = sceKernelCreateSema("nk_late_sema", 0, 0, 1, NULL);
    s_late_flag = sceKernelCreateEventFlag("nk_late_flag", 0, 0, NULL);
    s_late_cb = sceKernelCreateCallback("nk_late_cb", late_prx_callback, NULL);
    s_late_waiter = sceKernelCreateThread("nk_late_waiter", late_prx_waiter, 0x20, 0x1000,
                                          PSP_THREAD_ATTR_USER, NULL);
    if (s_late_waiter >= 0) (void)sceKernelStartThread(s_late_waiter, 0, NULL);
    /* Let the waiter reach its semaphore wait before the UIDs are published. */
    sceKernelDelayThread(500 * 1000);
    char line[320];
    snprintf(line, sizeof(line),
             "NAKAGAWA_PSP_TEST schema=1 test_id=PSP-LATE-PRX-001 case_id=late-prx-published "
             "status=PASS sema=0x%08x flag=0x%08x cb=0x%08x waiter=0x%08x main=0x%08x\n",
             (unsigned int)s_late_sema, (unsigned int)s_late_flag, (unsigned int)s_late_cb,
             (unsigned int)s_late_waiter, (unsigned int)s_probe_main_thread);
    emit(emulated, line);
    /* Park the main thread. Returning would end main and drop PSPLink to the XMB. */
    for (;;) sceKernelSleepThread();
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_LATE_PRX_TARGET
/* Leave every owned object in place: the host measures the post-stop state. */
static int late_prx_module_stop(void) {
    return 0;
}
#endif

int module_stop(SceSize args, void *argp) {
    (void)args;
    (void)argp;
#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_LATE_PRX_TARGET
    return late_prx_module_stop();
#endif
    const SceUID main_thread = s_probe_main_thread;
    if (main_thread < 0) return 1;
    s_probe_stop_requested = 1;
    (void)sceKernelWakeupThread(main_thread); /* fails harmlessly if main already ended */
    SceUInt timeout = PROBE_MAIN_STOP_TIMEOUT_US;
    if (sceKernelWaitThreadEnd(main_thread, &timeout) < 0) return 1;
    if (sceKernelDeleteThread(main_thread) < 0) return 1;
    s_probe_main_thread = -1;
    return 0;
}

static void probe_teardown(int emulated) {
    sceKernelDcacheWritebackAll();
    int success = !s_teardown_tracking_failed && s_have_clock_state;
    if (!probe_teardown_children()) success = 0;
    if (!probe_teardown_objects()) success = 0;
    if (!probe_teardown_io_audio()) success = 0;
    if (!probe_teardown_memory()) success = 0;
    if (!probe_teardown_state()) success = 0;
    const int host0_result = probe_teardown_host0(emulated);
    if (host0_result == PROBE_TEARDOWN_FAILED) success = 0;

#ifdef PROBE_HOST0_LOG
    SceUID log_fd = -1;
    if (!emulated) {
        log_fd = sceIoOpen(PROBE_HOST0_LOG, PSP_O_WRONLY | PSP_O_APPEND, 0777);
        if (log_fd < 0) success = 0;
    }
#endif
    char sentinel[80];
    const char *status = !success ? "FAIL"
                         : host0_result == PROBE_TEARDOWN_SKIPPED ? "NOT_RUN"
                         : "PASS";
    snprintf(sentinel, sizeof(sentinel),
             "NAKAGAWA_PSP_COMPLETE schema=1 status=%s\n",
             status);
#ifdef PROBE_HOST0_LOG
    if (log_fd >= 0) {
        const int wrote = sceIoWrite(log_fd, sentinel, (SceSize)strlen(sentinel));
        (void)sceIoClose(log_fd);
        if (wrote != (int)strlen(sentinel)) {
            success = 0;
            snprintf(sentinel, sizeof(sentinel),
                     "NAKAGAWA_PSP_COMPLETE schema=1 status=FAIL\n");
        }
    }
#endif
    emit(emulated, sentinel);
    probe_park_until_stop();
}

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_KERNEL_ALARM
/* Upper bound for the alarm-table exhaustion cell.  The previous revision set
   alarms until the kernel refused one, with no bound.  1024 pending alarms is
   far beyond what any game keeps at once. */
#define ALARM_EXHAUSTION_CAP 1024u
static SceUID s_alarm_table[ALARM_EXHAUSTION_CAP];
static volatile uint32_t s_alarm_fired;
static volatile uint32_t s_alarm_first_us;
static volatile uint32_t s_alarm_second_us;
static volatile uint32_t s_alarm_handler_us;
static volatile uint32_t s_alarm_spin_sink;
static SceUID s_alarm_blocking_sema;
static volatile int s_alarm_blocking_rc;
static volatile int s_alarm_intr_enabled;

#define ALARM_REARM_DELAY_US 50000u
#define ALARM_HANDLER_WORK_US 100000u

static SceUInt alarm_count_handler(void *common) {
    volatile uint32_t *count = (volatile uint32_t *)common;
    (*count)++;
    return 0;
}

static SceUInt alarm_rearm_handler(void *common) {
    (void)common;
    uint32_t current = ++s_alarm_fired;
    uint32_t now = sceKernelGetSystemTimeLow();
    if (current == 1u) {
        s_alarm_first_us = now;
        while ((uint32_t)(sceKernelGetSystemTimeLow() - now) <
               ALARM_HANDLER_WORK_US) {
            s_alarm_spin_sink++;
        }
        s_alarm_handler_us = (uint32_t)(sceKernelGetSystemTimeLow() - now);
        return ALARM_REARM_DELAY_US;
    } else {
        s_alarm_second_us = now;
    }
    return 0;
}

static SceUInt alarm_blocking_handler(void *common) {
    (void)common;
    s_alarm_intr_enabled = sceKernelIsCpuIntrEnable();
    SceUInt timeout = 1000u;
    s_alarm_blocking_rc = sceKernelWaitSema(s_alarm_blocking_sema, 1, &timeout);
    s_alarm_fired++;
    return 0;
}

static int wait_for_alarm_count(volatile uint32_t *count, uint32_t wanted,
                                uint32_t timeout_us) {
    SceInt64 start = sceKernelGetSystemTimeWide();
    while (*count < wanted && sceKernelGetSystemTimeWide() - start < timeout_us) {
        sceKernelDelayThread(1000u);
    }
    return *count >= wanted;
}

static void emit_alarm_case(int emulated, const char *case_id, uint32_t result,
                            const uint32_t *out, size_t count) {
    emit_record_extended(emulated, "PSP-ALARM-001", case_id, "PASS", result,
                         out, count);
}

static void run_kernel_alarm(int emulated) {
    uint32_t out[5];
    SceUID uid = sceKernelSetAlarm(1000000u, NULL, NULL);
    out[0] = (uint32_t)uid;
    out[1] = uid >= 0 ? (uint32_t)sceKernelCancelAlarm(uid) : 0xffffffffu;
    emit_alarm_case(emulated, "alarm-null-handler", (uint32_t)uid, out, 2);

    s_alarm_fired = 0;
    uid = sceKernelSetAlarm(0u, alarm_count_handler, (void *)&s_alarm_fired);
    out[0] = (uint32_t)uid;
    out[1] = wait_for_alarm_count(&s_alarm_fired, 1u, 500000u);
    out[2] = (uint32_t)s_alarm_fired;
    emit_alarm_case(emulated, "alarm-zero-clock", (uint32_t)uid, out, 3);

    /* Bounded table exhaustion: set pending alarms until sceKernelSetAlarm
       fails or ALARM_EXHAUSTION_CAP alarms are pending.  out0 counts the
       alarms set, out1 is the first failure (0 when none failed), out2 is the
       cap, so out0 == out2 with out1 == 0 is the measured outcome "no
       exhaustion within the cap". */
    uint32_t alarm_count = 0;
    int first_alarm_error = 0;
    probe_step(emulated, "kernel-alarm", "alarm-table-exhaustion");
    while (alarm_count < ALARM_EXHAUSTION_CAP) {
        SceUID alarm = sceKernelSetAlarm(0x7fffffffu, alarm_count_handler,
                                         (void *)&s_alarm_fired);
        if (alarm < 0) {
            first_alarm_error = alarm;
            break;
        }
        s_alarm_table[alarm_count++] = alarm;
    }
    probe_step(emulated, "kernel-alarm", "alarm-table-release");
    for (uint32_t i = 0; i < alarm_count; i++) {
        (void)sceKernelCancelAlarm(s_alarm_table[i]);
    }
    out[0] = alarm_count;
    out[1] = (uint32_t)first_alarm_error;
    out[2] = ALARM_EXHAUSTION_CAP;
    emit_alarm_case(emulated, "alarm-table-exhaustion", (uint32_t)first_alarm_error,
                    out, 3);

    s_alarm_fired = 0;
    uid = sceKernelSetAlarm(1000u, alarm_count_handler, (void *)&s_alarm_fired);
    const uint32_t fired = (uint32_t)wait_for_alarm_count(&s_alarm_fired, 1u, 500000u);
    const int fired_cancel = uid >= 0 ? sceKernelCancelAlarm(uid) : uid;
    out[0] = (uint32_t)uid;
    out[1] = fired;
    out[2] = (uint32_t)fired_cancel;
    emit_alarm_case(emulated, "alarm-cancel-fired-once", (uint32_t)fired_cancel, out, 3);

    uid = sceKernelSetAlarm(1000000u, alarm_count_handler, (void *)&s_alarm_fired);
    const int cancel_first = uid >= 0 ? sceKernelCancelAlarm(uid) : uid;
    const int cancel_second = uid >= 0 ? sceKernelCancelAlarm(uid) : uid;
    out[0] = (uint32_t)uid;
    out[1] = (uint32_t)cancel_first;
    out[2] = (uint32_t)cancel_second;
    emit_alarm_case(emulated, "alarm-cancel-cancelled", (uint32_t)cancel_first, out, 3);

    const int unknown_cancel = sceKernelCancelAlarm((SceUID)-1);
    out[0] = (uint32_t)unknown_cancel;
    emit_alarm_case(emulated, "alarm-cancel-unknown", (uint32_t)unknown_cancel, out, 1);

    s_alarm_fired = 0;
    s_alarm_first_us = 0;
    s_alarm_second_us = 0;
    s_alarm_handler_us = 0;
    s_alarm_spin_sink = 0;
    uid = sceKernelSetAlarm(20000u, alarm_rearm_handler, NULL);
    const uint32_t rearm_complete = (uint32_t)wait_for_alarm_count(&s_alarm_fired, 2u, 750000u);
    out[0] = (uint32_t)uid;
    out[1] = s_alarm_fired;
    out[2] = s_alarm_handler_us;
    out[3] = rearm_complete ? s_alarm_second_us - s_alarm_first_us : 0xffffffffu;
    out[4] = ALARM_REARM_DELAY_US;
    if (uid >= 0) (void)sceKernelCancelAlarm(uid);
    emit_alarm_case(emulated, "alarm-rearm-base", (uint32_t)uid, out, 5);

    s_alarm_fired = 0;
    s_alarm_blocking_rc = (int)0xdeadbeefu;
    s_alarm_intr_enabled = -1;
    s_alarm_blocking_sema = sceKernelCreateSema("oracle-alarm-block", 0, 0, 1, NULL);
    uid = sceKernelSetAlarm(1000u, alarm_blocking_handler, NULL);
    const uint32_t blocking_complete = (uint32_t)wait_for_alarm_count(&s_alarm_fired, 1u, 500000u);
    if (uid >= 0) (void)sceKernelCancelAlarm(uid);
    out[0] = (uint32_t)uid;
    out[1] = (uint32_t)s_alarm_intr_enabled;
    out[2] = (uint32_t)s_alarm_blocking_rc;
    out[3] = (uint32_t)s_alarm_fired;
    out[4] = blocking_complete;
    emit_alarm_case(emulated, "alarm-blocking-in-handler", (uint32_t)s_alarm_blocking_rc,
                    out, 5);
    uint32_t done = 8;
    emit_record_extended(emulated, "PSP-ALARM-001", "kernel-alarm-done", "PASS",
                         0, &done, 1);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_THREAD_SCHEDULER
static SceUID s_thread_control_sema;
static SceUID s_thread_wait_sema;
static SceUID s_thread_done_sema;
static SceUID s_thread_suspend_target;
static volatile int s_thread_action_rc;
static volatile int s_thread_wait_rc;
static volatile uint32_t s_thread_ready_order[3];
static volatile uint32_t s_thread_ready_count;
static uint32_t s_thread_order_args[3];

static int thread_self_suspend_entry(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    (void)sceKernelSignalSema(s_thread_control_sema, 1);
    SceUID target = s_thread_suspend_target == 0 ? 0 : sceKernelGetThreadId();
    s_thread_action_rc = sceKernelSuspendThread(target);
    (void)sceKernelSignalSema(s_thread_done_sema, 1);
    return 0;
}

static SceUID s_thread_order_sema;

static int thread_order_entry(SceSize args, void *argp) {
    (void)args;
    uint32_t index = s_thread_ready_count++;
    if (index < 3u) s_thread_ready_order[index] = *(const uint32_t *)argp;
    if (s_thread_ready_count == 3u) (void)sceKernelSignalSema(s_thread_order_sema, 1);
    return 0;
}

static int thread_timed_wait_entry(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    SceUInt timeout = 50000u;
    s_thread_wait_rc = sceKernelWaitSema(s_thread_wait_sema, 1, &timeout);
    (void)sceKernelSignalSema(s_thread_done_sema, 1);
    return 0;
}

static int wait_for_thread_state(SceUID uid, int desired, uint32_t timeout_us,
                                 uint32_t *observed) {
    SceInt64 started = sceKernelGetSystemTimeWide();
    do {
        SceKernelThreadInfo info;
        memset(&info, 0, sizeof(info));
        info.size = sizeof(info);
        if (sceKernelReferThreadStatus(uid, &info) == 0) {
            *observed = info.status;
            if (info.status == desired) return 1;
        }
        sceKernelDelayThread(1000u);
    } while (sceKernelGetSystemTimeWide() - started < timeout_us);
    return 0;
}

static void emit_thread_scheduler(int emulated, const char *case_id,
                                  uint32_t result, const uint32_t *out,
                                  size_t count) {
    emit_record_extended(emulated, "PSP-THREAD-003", case_id, "PASS", result,
                         out, count);
}

static void run_suspend_target(int emulated, const char *case_id, SceUID target) {
    s_thread_control_sema = sceKernelCreateSema("oracle-suspend-enter", 0, 0, 1, NULL);
    s_thread_done_sema = sceKernelCreateSema("oracle-suspend-done", 0, 0, 1, NULL);
    s_thread_suspend_target = target;
    s_thread_action_rc = (int)0xdeadbeefu;
    SceUID thread = sceKernelCreateThread("oracle-suspend-target",
        thread_self_suspend_entry, 64, 0x1000, THREAD_ATTR_USER, NULL);
    int start_rc = thread >= 0 ? sceKernelStartThread(thread, 0, NULL) : thread;
    probe_step(emulated, "thread-scheduler", case_id);
    SceUInt control_timeout = 1000000u;
    if (start_rc >= 0) (void)sceKernelWaitSema(s_thread_control_sema, 1, &control_timeout);
    uint32_t observed = 0xffffffffu;
    uint32_t suspended = thread >= 0 ?
        (uint32_t)wait_for_thread_state(thread, PSP_THREAD_SUSPEND, 100000u,
                                       &observed) : 0u;
    int resume_rc = thread >= 0 ? sceKernelResumeThread(thread) : thread;
    SceUInt done_timeout = 1000000u;
    int done_rc = thread >= 0 ?
        sceKernelWaitSema(s_thread_done_sema, 1, &done_timeout) : thread;
    uint32_t out[4] = {
        (uint32_t)start_rc, suspended, (uint32_t)resume_rc,
        (uint32_t)s_thread_action_rc,
    };
    emit_thread_scheduler(emulated, case_id, (uint32_t)done_rc, out, 4);
    if (thread >= 0 && done_rc >= 0) {
        SceUInt join_timeout = 1000000u;
        (void)sceKernelWaitThreadEnd(thread, &join_timeout);
        (void)sceKernelDeleteThread(thread);
    }
}

static void run_thread_scheduler(int emulated) {
    uint32_t out[7] = {0};
    run_suspend_target(emulated, "thread-suspend-idle", 0);
    run_suspend_target(emulated, "thread-suspend-self", -1);

    int rc = sceKernelResumeThread(0);
    out[0] = (uint32_t)rc;
    emit_thread_scheduler(emulated, "thread-resume-idle", (uint32_t)rc, out, 1);

    rc = sceKernelRotateThreadReadyQueue(0xff);
    out[0] = 0xffu;
    emit_thread_scheduler(emulated, "thread-rotate-range", (uint32_t)rc, out, 1);

    s_thread_order_sema = sceKernelCreateSema("oracle-ready-done", 0, 0, 1, NULL);
    s_thread_ready_count = 0;
    s_thread_ready_order[0] = 0xffffffffu;
    s_thread_ready_order[1] = 0xffffffffu;
    s_thread_ready_order[2] = 0xffffffffu;
    s_thread_order_args[0] = 0u;
    s_thread_order_args[1] = 1u;
    s_thread_order_args[2] = 2u;
    SceUID order_a = sceKernelCreateThread("oracle-ready-a", thread_order_entry,
        64, 0x1000, THREAD_ATTR_USER, NULL);
    SceUID order_b = sceKernelCreateThread("oracle-ready-b", thread_order_entry,
        64, 0x1000, THREAD_ATTR_USER, NULL);
    SceUID order_c = sceKernelCreateThread("oracle-ready-c", thread_order_entry,
        64, 0x1000, THREAD_ATTR_USER, NULL);
    int start_a = order_a >= 0 ? sceKernelStartThread(
        order_a, sizeof(s_thread_order_args[0]), &s_thread_order_args[0]) : order_a;
    int start_b = order_b >= 0 ? sceKernelStartThread(
        order_b, sizeof(s_thread_order_args[1]), &s_thread_order_args[1]) : order_b;
    int rotate_rc = sceKernelRotateThreadReadyQueue(64);
    int start_c = order_c >= 0 ? sceKernelStartThread(
        order_c, sizeof(s_thread_order_args[2]), &s_thread_order_args[2]) : order_c;
    /* Block (bounded) until the third ready thread has run.  The previous
       revision slept with no bound; a lost wakeup would have hung the case.
       A timeout is recorded as TIMEOUT with the order observed so far. */
    probe_step(emulated, "thread-scheduler", "thread-ready-order-after-rotate");
    SceUInt order_timeout = 1000000u;
    const int order_rc = order_a >= 0 && order_b >= 0 && order_c >= 0 ?
        sceKernelWaitSema(s_thread_order_sema, 1, &order_timeout) : -1;
    out[0] = (uint32_t)start_a;
    out[1] = (uint32_t)start_b;
    out[2] = (uint32_t)rotate_rc;
    out[3] = (uint32_t)start_c;
    out[4] = s_thread_ready_order[0];
    out[5] = s_thread_ready_order[1];
    out[6] = s_thread_ready_order[2];
    emit_record_extended(emulated, "PSP-THREAD-003", "thread-ready-order-after-rotate",
                         order_rc == 0 ? "PASS" : "TIMEOUT", (uint32_t)rotate_rc,
                         out, 7);
    if (order_a >= 0) {
        SceUInt timeout = 1000000u;
        (void)sceKernelWaitThreadEnd(order_a, &timeout);
        (void)sceKernelDeleteThread(order_a);
    }
    if (order_b >= 0) {
        SceUInt timeout = 1000000u;
        (void)sceKernelWaitThreadEnd(order_b, &timeout);
        (void)sceKernelDeleteThread(order_b);
    }
    if (order_c >= 0) {
        SceUInt timeout = 1000000u;
        (void)sceKernelWaitThreadEnd(order_c, &timeout);
        (void)sceKernelDeleteThread(order_c);
    }

    s_thread_wait_sema = sceKernelCreateSema("oracle-suspend-wait", 0, 0, 1, NULL);
    s_thread_done_sema = sceKernelCreateSema("oracle-suspend-wait-done", 0, 0, 1, NULL);
    s_thread_wait_rc = (int)0xdeadbeefu;
    SceUID waiting = sceKernelCreateThread("oracle-suspend-wait", thread_timed_wait_entry,
        64, 0x1000, THREAD_ATTR_USER, NULL);
    int waiting_start = waiting >= 0 ? sceKernelStartThread(waiting, 0, NULL) : waiting;
    uint32_t waiting_state = 0xffffffffu;
    uint32_t entered_wait = waiting >= 0 ?
        (uint32_t)wait_for_thread_state(waiting, PSP_THREAD_WAITING, 100000u,
                                       &waiting_state) : 0u;
    int suspend_rc = waiting >= 0 ? sceKernelSuspendThread(waiting) : waiting;
    sceKernelDelayThread(100000u);
    int resume_rc = waiting >= 0 ? sceKernelResumeThread(waiting) : waiting;
    SceUInt done_timeout = 1000000u;
    int wait_done = waiting >= 0 ?
        sceKernelWaitSema(s_thread_done_sema, 1, &done_timeout) : waiting;
    out[0] = (uint32_t)waiting_start;
    out[1] = entered_wait;
    out[2] = (uint32_t)suspend_rc;
    out[3] = (uint32_t)resume_rc;
    out[4] = (uint32_t)s_thread_wait_rc;
    emit_thread_scheduler(emulated, "thread-suspend-wait-timeout",
                          (uint32_t)wait_done, out, 5);
    if (waiting >= 0 && wait_done >= 0) {
        SceUInt timeout = 1000000u;
        (void)sceKernelWaitThreadEnd(waiting, &timeout);
        (void)sceKernelDeleteThread(waiting);
    }

    uint32_t done = 6;
    emit_record_extended(emulated, "PSP-THREAD-003", "thread-scheduler-done",
                         "PASS", 0, &done, 1);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_WAIT_OUTCOMES
int sceKernelCancelSema(SceUID semaid, int newCount, int *numWaitThreads);
int sceKernelCancelEventFlag(SceUID evid, SceUInt newPattern,
                             int *numWaitThreads);

static int s_wait_mode;
static int s_wait_result;
static SceUID s_wait_object;
static SceUID s_wait_done_sema;
static volatile SceInt64 s_wait_entered;

static int wait_outcomes_wait_thread_state(SceUID uid, int desired,
                                          uint32_t timeout_us) {
    SceInt64 started = sceKernelGetSystemTimeWide();
    do {
        SceKernelThreadInfo info;
        memset(&info, 0, sizeof(info));
        info.size = sizeof(info);
        if (sceKernelReferThreadStatus(uid, &info) == 0 &&
            info.status == desired) return 1;
        sceKernelDelayThread(1000u);
    } while (sceKernelGetSystemTimeWide() - started < timeout_us);
    return 0;
}

static int wait_outcomes_entry(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    SceUInt timeout = 50000u;
    s_wait_entered = sceKernelGetSystemTimeWide();
    if (s_wait_mode == 0) {
        s_wait_result = sceKernelWaitSema(s_wait_object, 1, &timeout);
    } else {
        s_wait_result = sceKernelWaitEventFlag(s_wait_object, 1u,
            PSP_EVENT_WAITOR, NULL, &timeout);
    }
    (void)sceKernelSignalSema(s_wait_done_sema, 1);
    return 0;
}

static void run_wait_outcome(int emulated, const char *case_id,
                             int mode, int cancel) {
    probe_step(emulated, "wait-outcomes", case_id);
    s_wait_mode = mode;
    s_wait_result = (int)0xdeadbeefu;
    s_wait_entered = 0;
    s_wait_object = mode == 0 ?
        sceKernelCreateSema("oracle-late-sema", 0, 0, 1, NULL) :
        sceKernelCreateEventFlag("oracle-late-event", 0, 0, NULL);
    s_wait_done_sema = sceKernelCreateSema("oracle-late-done", 0, 0, 1, NULL);
    SceUID thread = sceKernelCreateThread("oracle-late-wait", wait_outcomes_entry,
        64, 0x1000, THREAD_ATTR_USER, NULL);
    int start_rc = thread >= 0 ? sceKernelStartThread(thread, 0, NULL) : thread;
    uint32_t waiting = thread >= 0 ?
        (uint32_t)wait_outcomes_wait_thread_state(thread, PSP_THREAD_WAITING,
                                                 100000u) : 0u;
    int action_rc = s_wait_object;
    if (waiting && mode == 0 && cancel) {
        action_rc = sceKernelCancelSema(s_wait_object, 0, NULL);
    } else if (waiting && mode == 0) {
        action_rc = sceKernelSignalSema(s_wait_object, 1);
    } else if (waiting && cancel) {
        action_rc = sceKernelCancelEventFlag(s_wait_object, 0, NULL);
    } else if (waiting) {
        action_rc = sceKernelSetEventFlag(s_wait_object, 1u);
    }
    SceInt64 deadline = s_wait_entered + 75000;
    while (s_wait_entered != 0 && sceKernelGetSystemTimeWide() < deadline) {
        /* Keep the higher-priority controller runnable until after the wait deadline. */
    }
    SceInt64 dispatched = sceKernelGetSystemTimeWide();
    SceUInt done_timeout = 1000000u;
    int done_rc = thread >= 0 ?
        sceKernelWaitSema(s_wait_done_sema, 1, &done_timeout) : thread;
    uint32_t out[5] = {
        (uint32_t)start_rc,
        waiting,
        (uint32_t)action_rc,
        (uint32_t)s_wait_result,
        (uint32_t)(waiting && dispatched >= deadline),
    };
    emit_record_extended(emulated, "PSP-WAIT-001", case_id,
                         waiting && done_rc >= 0 ? "PASS" : "SKIP",
                         (uint32_t)action_rc, out, 5);
    if (thread >= 0 && done_rc >= 0) {
        SceUInt join_timeout = 1000000u;
        (void)sceKernelWaitThreadEnd(thread, &join_timeout);
        (void)sceKernelDeleteThread(thread);
    }
}

static void run_wait_outcomes(int emulated) {
    run_wait_outcome(emulated, "sema-signal-before-deadline-late-dispatch", 0, 0);
    run_wait_outcome(emulated, "event-signal-before-deadline-late-dispatch", 1, 0);
    run_wait_outcome(emulated, "sema-cancel-before-deadline-late-dispatch", 0, 1);
    run_wait_outcome(emulated, "event-cancel-before-deadline-late-dispatch", 1, 1);
    uint32_t done = 4;
    emit_record_extended(emulated, "PSP-WAIT-001", "wait-outcomes-done", "PASS",
                         0, &done, 1);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_REFER_STATUS_SIZE
typedef int (*ReferStatusFn)(SceUID, void *);

static int refer_sema_status(SceUID uid, void *info) {
    return sceKernelReferSemaStatus(uid, (SceKernelSemaInfo *)info);
}

static int refer_event_status(SceUID uid, void *info) {
    return sceKernelReferEventFlagStatus(uid, (SceKernelEventFlagInfo *)info);
}

static int refer_mbx_status(SceUID uid, void *info) {
    return sceKernelReferMbxStatus(uid, (SceKernelMbxInfo *)info);
}

static void run_status_size_cell(int emulated, const char *case_id, SceUID uid,
                                 size_t full_size, ReferStatusFn refer,
                                 uint32_t requested) {
    uint8_t bytes[64];
    uint8_t before[64];
    memset(bytes, 0xa5, sizeof(bytes));
    *(SceSize *)bytes = (SceSize)requested;
    memcpy(before, bytes, sizeof(bytes));
    probe_step(emulated, "refer-status-size", case_id);
    int rc = refer(uid, bytes);
    uint32_t low_mask = 0;
    uint32_t high_mask = 0;
    uint32_t changed = 0;
    for (uint32_t i = 0; i < sizeof(bytes); i++) {
        if (bytes[i] != before[i]) {
            if (i < 32u) low_mask |= 1u << i;
            else high_mask |= 1u << (i - 32u);
            changed++;
        }
    }
    uint32_t out[5] = {
        requested,
        *(SceSize *)bytes,
        low_mask,
        high_mask,
        changed,
    };
    const char *status = full_size <= sizeof(bytes) ? "PASS" : "FAIL";
    emit_record_extended(emulated, "PSP-KERNEL-STATUS-001", case_id,
                         status, (uint32_t)rc, out, 5);
}

static void run_refer_status_size(int emulated) {
    SceUID sema = sceKernelCreateSema("oracle-size-sema", 0, 1, 2, NULL);
    SceUID event = sceKernelCreateEventFlag("oracle-size-event", 0, 0x12u, NULL);
    SceUID mbx = sceKernelCreateMbx("oracle-size-mbx", 0, NULL);
    const uint32_t requests[] = {0u, 8u, 40u, 0xffffffffu};
    const char *labels[] = {"zero", "8", "40", "full"};
    char case_id[48];
    for (size_t i = 0; i < sizeof(requests) / sizeof(requests[0]); i++) {
        uint32_t size = requests[i] == 0xffffffffu ? sizeof(SceKernelSemaInfo) : requests[i];
        snprintf(case_id, sizeof(case_id), "sema-size-%s", labels[i]);
        run_status_size_cell(emulated, case_id, sema, sizeof(SceKernelSemaInfo),
                             refer_sema_status, size);
    }
    for (size_t i = 0; i < sizeof(requests) / sizeof(requests[0]); i++) {
        uint32_t size = requests[i] == 0xffffffffu ? sizeof(SceKernelEventFlagInfo) : requests[i];
        snprintf(case_id, sizeof(case_id), "event-size-%s", labels[i]);
        run_status_size_cell(emulated, case_id, event, sizeof(SceKernelEventFlagInfo),
                             refer_event_status, size);
    }
    for (size_t i = 0; i < sizeof(requests) / sizeof(requests[0]); i++) {
        uint32_t size = requests[i] == 0xffffffffu ? sizeof(SceKernelMbxInfo) : requests[i];
        snprintf(case_id, sizeof(case_id), "mbx-size-%s", labels[i]);
        run_status_size_cell(emulated, case_id, mbx, sizeof(SceKernelMbxInfo),
                             refer_mbx_status, size);
    }
    uint32_t done = 12;
    emit_record_extended(emulated, "PSP-KERNEL-STATUS-001", "refer-status-size-done",
                         "PASS", 0, &done, 1);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_LLSC_LINK
/* ll/sc link facts (main thread only, no threads created). Each cell is one
   link window: ll loads a word and sets the link, then one or two sc run in the
   same asm block, with no call, branch, syscall or memory access between ll and
   the last sc. Every word a cell touches is written with its sentinel before the
   window opens, so a first-touch exception cannot fall inside it. CPU interrupts
   are suspended around each window (sceKernelCpuSuspendIntr, the user-mode call
   the display probes already use), so no interrupt return can clear the link
   inside it. No cell waits on time or on another thread: the cells are
   single-threaded register and memory facts.

   The expected words are the project's model (src/rt/guest_interp.c: sc stores
   and reports 1 only while the link is set, leaves the link as found, and does
   not compare its address with ll's). That follows the MIPS32 operation text; a
   PSP-3000 measured all three cells on 2026-10-15 (PSP-LLSC-001,
   docs/HARDWARE_ORACLE.md) and agrees. result is the sc result of the last sc, out0 the
   word ll loaded, out1 the result of the first sc, out2 and out3 the words at A
   and B after the cell, and out4 and out5 the model words for A and B; the model
   reports 1 for every sc. Whether the console agrees with the model is read from
   those words, not from the status, as in the fpu-vector family: the campaign
   runner accepts a capture only when every record is PASS, so a disagreement
   must not fail the record that measured it. The status says the window ran as
   designed. llsc-control is the control and must store (ll loaded A, the sc
   reported 1, A holds the stored word and B is untouched): if a plain pair does
   not store, the other two cells mean nothing. llsc-second-sc passes when ll
   loaded A and its first sc succeeded, which is the premise of the cell; what
   the second sc then did is the measurement. llsc-other-address passes when ll
   loaded A; what the sc to B did is the measurement.

   Cells: llsc-control (ll A; sc A), llsc-second-sc (ll A; sc A; sc A again with
   no new ll), and llsc-other-address (ll A; sc B). */
#define LLSC_LINK_CELLS 3u
#define LLSC_LINK_OUTS 6u
#define LLSC_LINK_A_INIT 0x11111111u
#define LLSC_LINK_B_INIT 0x44444444u
#define LLSC_LINK_FIRST 0x22222222u
#define LLSC_LINK_SECOND 0x33333333u
#define LLSC_LINK_OTHER 0x55555555u

/* Row c holds cell c's word A at [c][0] and word B at [c][1]; each row is one
   16-byte aligned block, so every ll and sc address is word aligned. */
static volatile uint32_t s_llsc_mem[LLSC_LINK_CELLS][4] __attribute__((aligned(16)));

/* One window: ll A, then sc A storing `value`. */
static uint32_t llsc_window_one(volatile uint32_t *a, uint32_t value, uint32_t *loaded) {
    uint32_t got;
    uint32_t result = value;
    __asm__ volatile(
        ".set push\n\t"
        ".set noreorder\n\t"
        "ll %0, 0(%2)\n\t"
        "sc %1, 0(%2)\n\t"
        ".set pop\n\t"
        : "=&r"(got), "+r"(result)
        : "r"(a)
        : "memory");
    *loaded = got;
    return result;
}

/* One window: ll A, then two sc on A with no new ll between them. */
static void llsc_window_twice(volatile uint32_t *a, uint32_t first_value,
                              uint32_t second_value, uint32_t *loaded,
                              uint32_t *first, uint32_t *second) {
    uint32_t got;
    uint32_t r1 = first_value;
    uint32_t r2 = second_value;
    __asm__ volatile(
        ".set push\n\t"
        ".set noreorder\n\t"
        "ll %0, 0(%3)\n\t"
        "sc %1, 0(%3)\n\t"
        "sc %2, 0(%3)\n\t"
        ".set pop\n\t"
        : "=&r"(got), "+r"(r1), "+r"(r2)
        : "r"(a)
        : "memory");
    *loaded = got;
    *first = r1;
    *second = r2;
}

/* One window: ll A, then sc B storing `value`. */
static uint32_t llsc_window_other(volatile uint32_t *a, volatile uint32_t *b,
                                  uint32_t value, uint32_t *loaded) {
    uint32_t got;
    uint32_t result = value;
    __asm__ volatile(
        ".set push\n\t"
        ".set noreorder\n\t"
        "ll %0, 0(%2)\n\t"
        "sc %1, 0(%3)\n\t"
        ".set pop\n\t"
        : "=&r"(got), "+r"(result)
        : "r"(a), "r"(b)
        : "memory");
    *loaded = got;
    return result;
}

static void run_llsc_link(int emulated) {
    static const char *const names[LLSC_LINK_CELLS] = {
        "llsc-control", "llsc-second-sc", "llsc-other-address",
    };
    uint32_t loaded[LLSC_LINK_CELLS];
    uint32_t first[LLSC_LINK_CELLS];
    uint32_t last[LLSC_LINK_CELLS];
    uint32_t a_after[LLSC_LINK_CELLS];
    uint32_t b_after[LLSC_LINK_CELLS];
    const uint32_t model_a[LLSC_LINK_CELLS] = {
        LLSC_LINK_FIRST, LLSC_LINK_SECOND, LLSC_LINK_A_INIT,
    };
    const uint32_t model_b[LLSC_LINK_CELLS] = {
        LLSC_LINK_B_INIT, LLSC_LINK_B_INIT, LLSC_LINK_OTHER,
    };
    int token;

    /* Cell 0: a plain ll/sc pair, the control for the other two. */
    probe_step(emulated, "llsc-link", "llsc-control");
    s_llsc_mem[0][0] = LLSC_LINK_A_INIT;
    s_llsc_mem[0][1] = LLSC_LINK_B_INIT;
    token = sceKernelCpuSuspendIntr();
    first[0] = llsc_window_one(&s_llsc_mem[0][0], LLSC_LINK_FIRST, &loaded[0]);
    sceKernelCpuResumeIntr(token);
    last[0] = first[0];
    a_after[0] = s_llsc_mem[0][0];
    b_after[0] = s_llsc_mem[0][1];

    /* Cell 1: the second sc, with no new ll, after one that succeeded. */
    probe_step(emulated, "llsc-link", "llsc-second-sc");
    s_llsc_mem[1][0] = LLSC_LINK_A_INIT;
    s_llsc_mem[1][1] = LLSC_LINK_B_INIT;
    token = sceKernelCpuSuspendIntr();
    llsc_window_twice(&s_llsc_mem[1][0], LLSC_LINK_FIRST, LLSC_LINK_SECOND,
                      &loaded[1], &first[1], &last[1]);
    sceKernelCpuResumeIntr(token);
    a_after[1] = s_llsc_mem[1][0];
    b_after[1] = s_llsc_mem[1][1];

    /* Cell 2: sc to an address other than the one ll linked. */
    probe_step(emulated, "llsc-link", "llsc-other-address");
    s_llsc_mem[2][0] = LLSC_LINK_A_INIT;
    s_llsc_mem[2][1] = LLSC_LINK_B_INIT;
    token = sceKernelCpuSuspendIntr();
    first[2] = llsc_window_other(&s_llsc_mem[2][0], &s_llsc_mem[2][1],
                                 LLSC_LINK_OTHER, &loaded[2]);
    sceKernelCpuResumeIntr(token);
    last[2] = first[2];
    a_after[2] = s_llsc_mem[2][0];
    b_after[2] = s_llsc_mem[2][1];

    for (uint32_t c = 0; c < LLSC_LINK_CELLS; c++) {
        int pass = loaded[c] == LLSC_LINK_A_INIT;
        if (c == 0u) {
            pass = pass && first[0] == 1u && a_after[0] == model_a[0] &&
                   b_after[0] == model_b[0];
        } else if (c == 1u) {
            pass = pass && first[1] == 1u;
        }
        const uint32_t out[LLSC_LINK_OUTS] = {
            loaded[c], first[c], a_after[c], b_after[c], model_a[c], model_b[c],
        };
        emit_record_extended(emulated, "PSP-LLSC-001", names[c],
                             pass ? "PASS" : "FAIL", last[c], out, LLSC_LINK_OUTS);
    }
    uint32_t done = LLSC_LINK_CELLS;
    emit_record_extended(emulated, "PSP-LLSC-001", "llsc-link-done", "PASS",
                         0, &done, 1);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_FPU_CC
/* COP1 condition codes (main thread only, no threads created). MIPS IV gives c.cond.s and
   bc1f/bc1t a 3-bit condition code (instruction bits 10..8 and 20..18) selecting FCC0..FCC7
   (FCR31 bit 23, then bits 25..31); MIPS II has one flag, FCC0, and the field reserved.
   The project's tools decide how to translate a nonzero condition code from what the PSP's
   FPU implements (issue #934 review). A PSP-3000 measured it on 2026-10-15 (PSP-FPU-CC-001,
   docs/HARDWARE_ORACLE.md): only FCC0 exists, bits 25..31 are not stored, and every
   condition code writes and tests FCC0. Every encoding below is emitted as a .word so the
   assembler cannot rewrite it.

   FCR31 is only ever written with condition bits (no trap enable, RM=RN), and is cleared
   before every cell and before exit. Each cell is emitted as soon as it ran, after a
   step marker, so a cell that raises an exception (a reserved condition-code encoding
   would) is named by the last STEP line and every earlier record stays durable.

   Records:
   - fpu-cc-fcr31-bits: result = FCR31 read back after writing 0xFE800000 (FCC0..FCC7 on
     MIPS IV); out0 = the word written; out1 = read back after writing 0x00800000 (FCC0 only).
   - fpu-cc<n>-ceq: c.eq.s with condition code n. result = FCR31 after an equal compare
     from FCR31 = 0; out0 = FCR31 after an unequal compare from FCR31 = 0xFE800000.
   - fpu-cc<n>-branch: taken flags (1 taken, 0 not) for bc1t with condition code n under
     FCR31 = FCC0 only (result), = 0 (out0), = FCCn only (out1; FCC0 only for n = 0), and
     for bc1f with condition code n under FCC0 only (out2) and 0 (out3).
   The n = 0 cells are the controls and must behave as MIPS defines condition code 0; the
   n = 1..7 cells are the measurement and pass once they ran. */
#define FPU_CC_FCC0 0x00800000u
#define FPU_CC_ALL 0xFE800000u

static inline uint32_t fpu_cc_get_fcr31(void) {
    uint32_t v;
    __asm__ volatile("cfc1 %0, $31" : "=r"(v) :: "memory");
    return v;
}

static inline void fpu_cc_set_fcr31(uint32_t v) {
    __asm__ volatile("ctc1 %0, $31\n\tnop\n\tnop" :: "r"(v) : "memory");
}

/* c.eq.s $f12, $f13 with condition code n, starting from FCR31 = start. */
#define FPU_CC_CEQ_FN(name, word)                                                    \
    static uint32_t name(uint32_t start, uint32_t a, uint32_t b) {                    \
        uint32_t after;                                                                \
        __asm__ volatile(".set push\n\t.set noreorder\n\t"                            \
                         "ctc1 %1, $31\n\t"                                           \
                         "mtc1 %2, $f12\n\t"                                          \
                         "mtc1 %3, $f13\n\t"                                          \
                         "nop\n\tnop\n\t"                                             \
                         ".word " #word "\n\t"                                        \
                         "nop\n\tnop\n\t"                                             \
                         "cfc1 %0, $31\n\t"                                           \
                         ".set pop\n\t"                                               \
                         : "=r"(after)                                                \
                         : "r"(start), "r"(a), "r"(b)                                 \
                         : "$f12", "$f13", "memory");                                 \
        return after;                                                                  \
    }

/* A bc1f/bc1t word with offset 2 skips the instruction after its delay slot: taken
   leaves the flag at 1, not taken clears it. */
#define FPU_CC_BRANCH_FN(name, word)                                                 \
    static uint32_t name(uint32_t fcr31) {                                             \
        uint32_t taken = 1u;                                                           \
        __asm__ volatile(".set push\n\t.set noreorder\n\t"                            \
                         "ctc1 %1, $31\n\t"                                           \
                         "nop\n\tnop\n\t"                                             \
                         ".word " #word "\n\t"                                        \
                         "nop\n\t"                                                    \
                         "move %0, $0\n\t"                                            \
                         ".set pop\n\t"                                               \
                         : "+r"(taken)                                                \
                         : "r"(fcr31)                                                 \
                         : "memory");                                                 \
        return taken;                                                                  \
    }

/* c.eq.s fs=$f12 ft=$f13: 0x460D6032 | (cc << 8). */
FPU_CC_CEQ_FN(fpu_cc0_ceq, 0x460D6032)
FPU_CC_CEQ_FN(fpu_cc1_ceq, 0x460D6132)
FPU_CC_CEQ_FN(fpu_cc2_ceq, 0x460D6232)
FPU_CC_CEQ_FN(fpu_cc3_ceq, 0x460D6332)
FPU_CC_CEQ_FN(fpu_cc4_ceq, 0x460D6432)
FPU_CC_CEQ_FN(fpu_cc5_ceq, 0x460D6532)
FPU_CC_CEQ_FN(fpu_cc6_ceq, 0x460D6632)
FPU_CC_CEQ_FN(fpu_cc7_ceq, 0x460D6732)
/* bc1t offset 2: 0x45010002 | (cc << 18); bc1f: 0x45000002 | (cc << 18). */
FPU_CC_BRANCH_FN(fpu_cc0_bc1t, 0x45010002)
FPU_CC_BRANCH_FN(fpu_cc1_bc1t, 0x45050002)
FPU_CC_BRANCH_FN(fpu_cc2_bc1t, 0x45090002)
FPU_CC_BRANCH_FN(fpu_cc3_bc1t, 0x450D0002)
FPU_CC_BRANCH_FN(fpu_cc4_bc1t, 0x45110002)
FPU_CC_BRANCH_FN(fpu_cc5_bc1t, 0x45150002)
FPU_CC_BRANCH_FN(fpu_cc6_bc1t, 0x45190002)
FPU_CC_BRANCH_FN(fpu_cc7_bc1t, 0x451D0002)
FPU_CC_BRANCH_FN(fpu_cc0_bc1f, 0x45000002)
FPU_CC_BRANCH_FN(fpu_cc1_bc1f, 0x45040002)
FPU_CC_BRANCH_FN(fpu_cc2_bc1f, 0x45080002)
FPU_CC_BRANCH_FN(fpu_cc3_bc1f, 0x450C0002)
FPU_CC_BRANCH_FN(fpu_cc4_bc1f, 0x45100002)
FPU_CC_BRANCH_FN(fpu_cc5_bc1f, 0x45140002)
FPU_CC_BRANCH_FN(fpu_cc6_bc1f, 0x45180002)
FPU_CC_BRANCH_FN(fpu_cc7_bc1f, 0x451C0002)

typedef uint32_t (*FpuCcCeqFn)(uint32_t, uint32_t, uint32_t);
typedef uint32_t (*FpuCcBranchFn)(uint32_t);

static void run_fpu_cc(int emulated) {
    static const FpuCcCeqFn ceq[8] = {
        fpu_cc0_ceq, fpu_cc1_ceq, fpu_cc2_ceq, fpu_cc3_ceq,
        fpu_cc4_ceq, fpu_cc5_ceq, fpu_cc6_ceq, fpu_cc7_ceq,
    };
    static const FpuCcBranchFn bc1t[8] = {
        fpu_cc0_bc1t, fpu_cc1_bc1t, fpu_cc2_bc1t, fpu_cc3_bc1t,
        fpu_cc4_bc1t, fpu_cc5_bc1t, fpu_cc6_bc1t, fpu_cc7_bc1t,
    };
    static const FpuCcBranchFn bc1f[8] = {
        fpu_cc0_bc1f, fpu_cc1_bc1f, fpu_cc2_bc1f, fpu_cc3_bc1f,
        fpu_cc4_bc1f, fpu_cc5_bc1f, fpu_cc6_bc1f, fpu_cc7_bc1f,
    };
    const uint32_t one = 0x3f800000u, two = 0x40000000u;
    uint32_t cells = 0;

    probe_step(emulated, "fpu-cc", "fpu-cc-fcr31-bits");
    fpu_cc_set_fcr31(FPU_CC_ALL);
    const uint32_t all_back = fpu_cc_get_fcr31();
    fpu_cc_set_fcr31(FPU_CC_FCC0);
    const uint32_t fcc0_back = fpu_cc_get_fcr31();
    fpu_cc_set_fcr31(0);
    {
        const uint32_t out[] = {FPU_CC_ALL, fcc0_back};
        emit_record_extended(emulated, "PSP-FPU-CC-001", "fpu-cc-fcr31-bits",
                             fcc0_back == FPU_CC_FCC0 ? "PASS" : "FAIL", all_back, out, 2);
        cells++;
    }

    for (uint32_t n = 0; n < 8u; n++) {
        char cid[32];
        snprintf(cid, sizeof(cid), "fpu-cc%u-ceq", (unsigned int)n);
        probe_step(emulated, "fpu-cc", cid);
        const uint32_t eq_from_zero = ceq[n](0u, one, one);
        fpu_cc_set_fcr31(0);
        const uint32_t ne_from_all = ceq[n](FPU_CC_ALL, one, two);
        fpu_cc_set_fcr31(0);
        int pass = 1;
        if (n == 0u) pass = eq_from_zero == FPU_CC_FCC0 && (ne_from_all & FPU_CC_FCC0) == 0u;
        {
            const uint32_t out[] = {ne_from_all};
            emit_record_extended(emulated, "PSP-FPU-CC-001", cid, pass ? "PASS" : "FAIL",
                                 eq_from_zero, out, 1);
            cells++;
        }

        snprintf(cid, sizeof(cid), "fpu-cc%u-branch", (unsigned int)n);
        probe_step(emulated, "fpu-cc", cid);
        const uint32_t own = n == 0u ? FPU_CC_FCC0 : (1u << (24u + n));
        const uint32_t t_fcc0 = bc1t[n](FPU_CC_FCC0);
        const uint32_t t_none = bc1t[n](0u);
        const uint32_t t_own = bc1t[n](own);
        const uint32_t f_fcc0 = bc1f[n](FPU_CC_FCC0);
        const uint32_t f_none = bc1f[n](0u);
        fpu_cc_set_fcr31(0);
        pass = 1;
        if (n == 0u) pass = t_fcc0 == 1u && t_none == 0u && f_fcc0 == 0u && f_none == 1u;
        {
            const uint32_t out[] = {t_none, t_own, f_fcc0, f_none};
            emit_record_extended(emulated, "PSP-FPU-CC-001", cid, pass ? "PASS" : "FAIL",
                                 t_fcc0, out, 4);
            cells++;
        }
    }
    fpu_cc_set_fcr31(0);
    emit_record_extended(emulated, "PSP-FPU-CC-001", "fpu-cc-done", "PASS", 0, &cells, 1);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_REGISTRY_READONLY
static uint32_t s_registry_categories;
static uint32_t s_registry_keys;
static uint32_t s_registry_records;

static int registry_name_is_modeled(const char *name) {
    static const char *const modeled[] = {
        "language", "button_assign", "date_format", "time_format",
        "timezone", "summer_time", "adhoc_channel",
    };
    for (size_t i = 0; i < sizeof(modeled) / sizeof(modeled[0]); i++) {
        if (strcmp(name, modeled[i]) == 0) return 1;
    }
    return 0;
}

static int registry_name_is_safe(const char *name) {
    if (name == NULL || name[0] == '\0') return 0;
    for (size_t i = 0; name[i] != '\0'; i++) {
        char c = name[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.')) return 0;
    }
    return 1;
}

static void emit_registry_record(int emulated, const char *case_id,
                                 const char *status, uint32_t result,
                                 const uint32_t *out, size_t out_count,
                                 const char *detail, const uint8_t *value,
                                 size_t value_bytes) {
    if (detail == NULL && value == NULL && value_bytes == 0u) {
        emit_record_extended(emulated, "PSP-REGISTRY-001", case_id, status,
                             result, out, out_count);
        /* registry-done out2 counts every record before it, fixed or census. */
        s_registry_records++;
        return;
    }
    size_t capacity = 512u;
    if (detail != NULL && strlen(detail) <= (size_t)-1 - capacity) {
        capacity += strlen(detail);
    }
    if (value != NULL && value_bytes <= ((size_t)-1 - capacity) / 2u) {
        capacity += value_bytes * 2u;
    } else if (value_bytes != 0u) {
        return;
    }
    char *line = (char *)malloc(capacity);
    if (line == NULL) return;
    int used = snprintf(line, capacity,
        "NAKAGAWA_PSP_TEST schema=1 test_id=PSP-REGISTRY-001 case_id=%s "
        "status=%s result=0x%08x", case_id, status, (unsigned int)result);
    for (size_t i = 0; i < out_count && used > 0 && (size_t)used < capacity; i++) {
        int wrote = snprintf(line + used, capacity - (size_t)used,
                             " out%u=0x%08x", (unsigned int)i,
                             (unsigned int)out[i]);
        if (wrote < 0) break;
        used += wrote;
    }
    if (detail != NULL && used > 0 && (size_t)used < capacity) {
        int wrote = snprintf(line + used, capacity - (size_t)used,
                             " detail=%s", detail);
        if (wrote < 0) used = -1;
        else used += wrote;
    }
    if (value != NULL && used > 0 && (size_t)used < capacity) {
        int wrote = snprintf(line + used, capacity - (size_t)used, " value_hex=");
        if (wrote < 0) used = -1;
        else used += wrote;
        for (size_t i = 0; i < value_bytes && used > 0 && (size_t)used + 2u < capacity; i++) {
            int count = snprintf(line + used, capacity - (size_t)used, "%02x", value[i]);
            if (count != 2) { used = -1; break; }
            used += count;
        }
    }
    if (used > 0 && (size_t)used + 1u < capacity) {
        line[used++] = '\n';
        line[used] = '\0';
        probe_emit_durable(emulated, line, (size_t)used);
        s_registry_records++;
    }
    free(line);
}

static int registry_read_key(int emulated, REGHANDLE category, const char *path,
                             const char *name, uint32_t index) {
    REGHANDLE key = 0;
    unsigned int type = 0;
    SceSize size = 0;
    int info_rc = sceRegGetKeyInfo(category, name, &key, &type, &size);
    uint32_t out[4] = {
        (uint32_t)type, (uint32_t)size, 0u, 0xffffffffu,
    };
    uint8_t *value = NULL;
    size_t value_bytes = 0;
    int modeled = registry_name_is_modeled(name) && type != REG_TYPE_DIR;
    int safe_size = size > 0u && (size_t)size <= (size_t)-1 / 2u;
    int value_rc = (int)0xffffffffu;
    if (info_rc == 0 && modeled && safe_size) {
        value = (uint8_t *)malloc((size_t)size);
        if (value != NULL) {
            value_rc = sceRegGetKeyValue(category, key, value, size);
            out[3] = (uint32_t)value_rc;
            if (value_rc == 0) {
                out[2] = 1u;
                value_bytes = size;
            }
        }
    }
    char record_id[48];
    char detail[512];
    snprintf(record_id, sizeof(record_id), "registry-key-%04u",
             (unsigned int)index);
    snprintf(detail, sizeof(detail), "%s/%s", path, name);
    emit_registry_record(emulated, record_id, "PASS", (uint32_t)info_rc,
                         out, 4, detail, value_bytes ? value : NULL, value_bytes);
    free(value);
    s_registry_keys++;
    return type == REG_TYPE_DIR;
}

static int registry_probe_small_buffer(REGHANDLE category) {
    int count = -1;
    if (sceRegGetKeysNum(category, &count) != 0 || count <= 0 ||
        (size_t)count > (size_t)-1 / REG_KEYNAME_SIZE) return (int)0xffffffffu;
    size_t bytes = (size_t)count * REG_KEYNAME_SIZE;
    char *names = (char *)calloc(bytes, 1u);
    if (names == NULL) return (int)0xffffffffu;
    int keys_rc = sceRegGetKeys(category, names, count);
    int result = (int)0xffffffffu;
    if (keys_rc == 0) {
        for (int i = 0; i < count; i++) {
            char *name = names + (size_t)i * REG_KEYNAME_SIZE;
            if (memchr(name, '\0', REG_KEYNAME_SIZE) == NULL ||
                !registry_name_is_safe(name)) continue;
            REGHANDLE key = 0;
            unsigned int type = 0;
            SceSize size = 0;
            if (sceRegGetKeyInfo(category, name, &key, &type, &size) == 0 &&
                type != REG_TYPE_DIR && size > 1u) {
                uint8_t one_byte = 0;
                result = sceRegGetKeyValue(category, key, &one_byte, 1u);
                break;
            }
        }
    }
    free(names);
    return result;
}

/* Category names at or beyond the firmware's stored-name limit may be truncated copies;
 * measured on PSP-3000 6.6.1 (2026-10-09): stored names are cut to 26 bytes and such a
 * category could not be reopened by its cut name. */
#define REGISTRY_SAFE_NAME_MAX 26u
static int registry_category_reopenable(const char *name) {
    size_t length = strlen(name);
    if (length == 0u || length >= REGISTRY_SAFE_NAME_MAX) return 0;
    if (strncmp(name, "__NAKAGAWA", 10) == 0) return 0;
    return 1;
}

static void walk_registry_category(int emulated, REGHANDLE registry,
                                   const char *api_path, const char *display_path) {
    REGHANDLE category = 0;
    probe_step(emulated, "registry-readonly", display_path);
    int open_rc = sceRegOpenCategory(registry, api_path, 1, &category);
    if (open_rc < 0) return;
    int key_count = -1;
    int count_rc = sceRegGetKeysNum(category, &key_count);
    uint32_t category_count = key_count < 0 ? 0xffffffffu : (uint32_t)key_count;
    char record_id[48];
    snprintf(record_id, sizeof(record_id), "registry-category-%04u",
             (unsigned int)s_registry_categories);
    uint32_t out[2] = {category_count, (uint32_t)0xffffffffu};
    if (count_rc != 0 || key_count < 0 ||
        (size_t)key_count > (size_t)-1 / REG_KEYNAME_SIZE) {
        emit_registry_record(emulated, record_id, "FAIL", (uint32_t)count_rc,
                             out, 2, display_path, NULL, 0);
        s_registry_categories++;
        (void)sceRegCloseCategory(category);
        return;
    }
    size_t bytes = (size_t)key_count * REG_KEYNAME_SIZE;
    char *names = bytes ? (char *)calloc(bytes, 1u) : NULL;
    if (bytes != 0u && names == NULL) {
        emit_registry_record(emulated, record_id, "FAIL", (uint32_t)count_rc,
                             out, 2, display_path, NULL, 0);
        s_registry_categories++;
        (void)sceRegCloseCategory(category);
        return;
    }
    int keys_rc = sceRegGetKeys(category, names, key_count);
    out[1] = (uint32_t)keys_rc;
    emit_registry_record(emulated, record_id,
                         count_rc == 0 && keys_rc == 0 ? "PASS" : "FAIL",
                         (uint32_t)count_rc, out, 2, display_path, NULL, 0);
    s_registry_categories++;
    if (keys_rc == 0) {
        for (int i = 0; i < key_count; i++) {
            char *name = names + (size_t)i * REG_KEYNAME_SIZE;
            if (memchr(name, '\0', REG_KEYNAME_SIZE) == NULL ||
                !registry_name_is_safe(name)) continue;
            int is_directory = registry_read_key(emulated, category, display_path, name,
                                                  s_registry_keys);
            /* Never descend into a category that might not round-trip: the firmware stores
             * category names cut to REGISTRY_SAFE_NAME_MAX bytes, a cut name cannot be
             * reopened, and opening a name that is not found CREATES a category (a flash
             * write). Our own stray test categories are skipped by prefix for the same reason. */
            if (is_directory && registry_category_reopenable(name)) {
                size_t api_length = strlen(api_path);
                size_t name_length = strlen(name);
                size_t display_length = strlen(display_path);
                if (api_length > (size_t)-1 - name_length - 2u ||
                    display_length > (size_t)-1 - name_length - 2u) continue;
                char *next_api = (char *)malloc(api_length + name_length + 2u);
                char *next_display = (char *)malloc(display_length + name_length + 2u);
                if (next_api != NULL && next_display != NULL) {
                    snprintf(next_api, api_length + name_length + 2u,
                             "%s/%s", api_path, name);
                    snprintf(next_display, display_length + name_length + 2u,
                             "%s/%s", display_path, name);
                    walk_registry_category(emulated, registry, next_api, next_display);
                }
                free(next_api);
                free(next_display);
            }
        }
    }
    free(names);
    (void)sceRegCloseCategory(category);
}

/* Registry handle-exhaustion bound.  The previous revision opened handles
   until sceRegOpenRegistry failed, with no bound; on a PSP-3000 the launch
   went silent after registry-open.  256 open handles is far beyond what the
   probe or a game needs at once; reaching the cap without a failure is
   recorded as the measured outcome "no exhaustion within the cap". */
#define REGISTRY_OPEN_CAP 256u
static REGHANDLE s_registry_handles[REGISTRY_OPEN_CAP];

#define REGISTRY_STEP(step) probe_step(emulated, "registry-readonly", (step))

static void run_registry_readonly(int emulated) {
    struct RegParam param;
    memset(&param, 0, sizeof(param));
    param.regtype = 1u;
    memcpy(param.name, SYSTEM_REGISTRY, sizeof(SYSTEM_REGISTRY));
    param.namelen = sizeof(SYSTEM_REGISTRY) - 1u;
    param.unk2 = 1u;
    param.unk3 = 1u;
    REGHANDLE registry = 0;
    REGISTRY_STEP("open-registry");
    const int open_rc = sceRegOpenRegistry(&param, 1, &registry);
    uint32_t open_out[2] = {1u, param.regtype};
    emit_registry_record(emulated, "registry-open", open_rc == 0 ? "PASS" : "FAIL",
                         (uint32_t)open_rc, open_out, 2, NULL, NULL, 0);

    int unknown_category_rc = (int)0xffffffffu;
    int unknown_key_rc = (int)0xffffffffu;
    int small_buffer_rc = (int)0xffffffffu;
    int open_failure_rc = 0;
    uint32_t opened_handles = 0;
    uint32_t exhausted = 0;
    REGHANDLE config = 0;
    int config_rc = (int)0xffffffffu;
    if (open_rc == 0) {
        /* No probe may open a category that enumeration did not report: on PSP-3000 6.6.1
         * sceRegOpenCategory on a missing category CREATES it (and persists it to flash),
         * even with mode 1, so an "unknown category" probe is a registry write. The
         * unknown-category error code is therefore not measured here (left 0xffffffff). */
        REGISTRY_STEP("open-config");
        config_rc = sceRegOpenCategory(registry, "/CONFIG", 1, &config);
        if (config_rc == 0) {
            REGHANDLE key = 0;
            unsigned int type = 0;
            SceSize size = 0;
            REGISTRY_STEP("unknown-key");
            unknown_key_rc = sceRegGetKeyInfo(config,
                "__NAKAGAWA_ORACLE_UNKNOWN_KEY__", &key, &type, &size);
        }

        REGISTRY_STEP("handle-exhaustion");
        while (opened_handles < REGISTRY_OPEN_CAP) {
            REGHANDLE handle = 0;
            int rc = sceRegOpenRegistry(&param, 1, &handle);
            if (rc < 0) {
                open_failure_rc = rc;
                exhausted = 1u;
                break;
            }
            s_registry_handles[opened_handles++] = handle;
        }
        REGISTRY_STEP("handle-release");
        for (uint32_t i = 0; i < opened_handles; i++) {
            (void)sceRegCloseRegistry(s_registry_handles[i]);
        }
        if (config_rc == 0) {
            REGISTRY_STEP("small-buffer");
            small_buffer_rc = registry_probe_small_buffer(config);
        }
    }
    /* out4 counts the opens that succeeded; out6 is 1 when an open failed
       before the cap (out3 is then its result) and 0 when all
       REGISTRY_OPEN_CAP opens succeeded (out3 is then 0). */
    uint32_t error_out[7] = {
        (uint32_t)unknown_category_rc,
        (uint32_t)unknown_key_rc,
        (uint32_t)small_buffer_rc,
        (uint32_t)open_failure_rc,
        opened_handles,
        REGISTRY_OPEN_CAP,
        exhausted,
    };
    emit_registry_record(emulated, "registry-errors", "PASS", (uint32_t)open_rc,
                         error_out, 7, NULL, NULL, 0);
    if (config_rc == 0) {
        REGISTRY_STEP("walk-config");
        walk_registry_category(emulated, registry, "/CONFIG", "CONFIG");
    }
    if (config_rc == 0) (void)sceRegCloseCategory(config);

    /* The bogus-handle call runs last, after every other measurement has
       been recorded, under its own step marker: if the kernel faults or never
       returns on a forged handle, nothing else is lost. */
    int bad_handle_rc = (int)0xffffffffu;
    int bad_handle_count = -1;
    if (open_rc == 0) {
        REGISTRY_STEP("bad-handle");
        bad_handle_rc = sceRegGetKeysNum((REGHANDLE)0xffffffffu, &bad_handle_count);
    }
    uint32_t bad_out[2] = {(uint32_t)bad_handle_rc, (uint32_t)bad_handle_count};
    emit_registry_record(emulated, "registry-bad-handle",
                         open_rc == 0 ? "PASS" : "SKIP", (uint32_t)bad_handle_rc,
                         bad_out, 2, NULL, NULL, 0);
    if (open_rc == 0) (void)sceRegCloseRegistry(registry);
    uint32_t done_out[3] = {
        s_registry_categories,
        s_registry_keys,
        s_registry_records,
    };
    emit_registry_record(emulated, "registry-done", "PASS", 0,
                         done_out, 3, NULL, NULL, 0);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_REGISTRY_FONT
/* Read-only walk of /DATA/FONT and /SYSPROFILE/RESOLUTION (PSP-REGISTRY-002). The walk, its
 * safety rules and its record format live in registry_walk.h, which a host harness also runs
 * against a fake registry (tools/test_psp_oracle.py). Records and step markers go through the
 * durable host0 writer; every walk buffer is static. */
#include "registry_walk.h"

static int s_registry_font_emulated;

static void registry_font_emit(void *ctx, const char *line, size_t length) {
    (void)ctx;
    probe_emit_durable(s_registry_font_emulated, line, length);
}

static void registry_font_step(void *ctx, const char *step) {
    (void)ctx;
    probe_step(s_registry_font_emulated, "registry-font", step);
}

static RegWalk s_registry_font_walk;

static void run_registry_font(int emulated) {
    s_registry_font_emulated = emulated;
    memset(&s_registry_font_walk, 0, sizeof(s_registry_font_walk));
    s_registry_font_walk.emit = registry_font_emit;
    s_registry_font_walk.step = registry_font_step;
    regwalk_run(&s_registry_font_walk);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_FONT_FILES
/* Read-only copy of flash0:/font to host0:/fonts (PSP-FONTFILES-001). The listing, copy and
 * verification live in font_files.h, which a host harness also runs against a fake file system
 * (tools/test_psp_oracle.py). Records and step markers go through the durable host0 writer.
 *
 * The copies are the case's output, so teardown must keep them. probe.c maps sceIoOpen to
 * probe_io_open, which records every host0 path opened with PSP_O_CREAT for teardown to remove,
 * and the path table holds PROBE_TEARDOWN_PATH_CAPACITY (16) entries. Through that wrapper, the
 * 2026-11-11 PSP-3000 run's 21 copies filled the table: teardown removed the first 16, kept the
 * last 5 and reported status=FAIL. Inside font_files.h, sceIoOpen is therefore probe_io_open_kept,
 * which tracks only the descriptor (teardown still closes a leaked one) and never the path. */
#undef sceIoOpen
#define sceIoOpen(path, flags, mode) probe_io_open_kept((path), (flags), (mode))
#include "font_files.h"
#undef sceIoOpen
#define sceIoOpen(path, flags, mode) probe_io_open((path), (flags), (mode))

static int s_font_files_emulated;

static void font_files_emit(void *ctx, const char *line, size_t length) {
    (void)ctx;
    probe_emit_durable(s_font_files_emulated, line, length);
}

static void font_files_step(void *ctx, const char *step) {
    (void)ctx;
    probe_step(s_font_files_emulated, "font-files", step);
}

static FontFiles s_font_files;

static void run_font_files(int emulated) {
    s_font_files_emulated = emulated;
    memset(&s_font_files, 0, sizeof(s_font_files));
    s_font_files.emit = font_files_emit;
    s_font_files.step = font_files_step;
    fontfiles_run(&s_font_files);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_UMD_IO
/* Bare-device and disc open results (PSP-UMDIO-001). The fixed path lists and the calls live in
 * umd_io.h, which a host harness also runs (tools/test_psp_oracle.py). No UMD activation. */
#include "umd_io.h"

static int s_umd_io_emulated;

static void umd_io_emit(void *ctx, const char *line, size_t length) {
    (void)ctx;
    probe_emit_durable(s_umd_io_emulated, line, length);
}

static void umd_io_step(void *ctx, const char *step) {
    (void)ctx;
    probe_step(s_umd_io_emulated, "umd-io", step);
}

static UmdIo s_umd_io;

static void run_umd_io(int emulated) {
    s_umd_io_emulated = emulated;
    memset(&s_umd_io, 0, sizeof(s_umd_io));
    s_umd_io.emit = umd_io_emit;
    s_umd_io.step = umd_io_step;
    umdio_run(&s_umd_io);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_UMD_RAW_READ
/* Read-only raw UMD descriptor observations (PSP-UMDRAW-001), with the fixed cells and record
 * fields shared with the host fake-file-system harness. */
#include "umd_io.h"

static int s_umdraw_emulated;

static void umdraw_emit(void *ctx, const char *line, size_t length) {
    (void)ctx;
    probe_emit_durable(s_umdraw_emulated, line, length);
}

static void umdraw_step_callback(void *ctx, const char *step) {
    (void)ctx;
    probe_step(s_umdraw_emulated, "umd-raw-read", step);
}

static UmdRawRead s_umdraw;

static void run_umdraw(int emulated) {
    s_umdraw_emulated = emulated;
    memset(&s_umdraw, 0, sizeof(s_umdraw));
    s_umdraw.emit = umdraw_emit;
    s_umdraw.step = umdraw_step_callback;
    umdraw_run(&s_umdraw);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_FONT_LIST
/* The system font list as the console's own font library reports it (PSP-FONTLIST-001).
 * The calls, the arena allocator and the record format live in font_list.h, which a host
 * harness also runs against a fake library (tools/test_psp_oracle.py). The five sceLibFont
 * stubs come from libfont_imports.S; the build-time gate refuses any sceReg import in this
 * case, so the probe itself cannot open or create a registry category. Records and step
 * markers go through the durable host0 writer. */
#include "font_list.h"

static int s_font_list_emulated;

static void font_list_emit(void *ctx, const char *line, size_t length) {
    (void)ctx;
    probe_emit_durable(s_font_list_emulated, line, length);
}

static void font_list_step(void *ctx, const char *step) {
    (void)ctx;
    probe_step(s_font_list_emulated, "font-list", step);
}

static FontList s_font_list;

static void run_font_list(int emulated) {
    s_font_list_emulated = emulated;
    memset(&s_font_list, 0, sizeof(s_font_list));
    s_font_list.emit = font_list_emit;
    s_font_list.step = font_list_step;
    fontlist_run(&s_font_list);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_FONT_USERPGF
/* #1055: how the resident font library reads a project PGF (PSP-FONT-USERPGF-001).
 *
 * A title that runs its own sceLibFont renders every glyph of a project PGF as a one-pixel dash.
 * This case asks the library itself. For each source it opens the font, records the raw font
 * info, and for a handful of characters records the raw char info, the shadow char info for two
 * of them, and the glyph image the library draws into a zeroed 96x96 8-bit buffer (the non-zero
 * rows are recorded). The sources are, in order of risk: a console font (flash0:/font/ltn0.pgf,
 * opened read-only, from memory and by file name), the project nkltn.pgf as the converter
 * writes it (p0) and five variants (p1-p5, host0:/fup/), and finally sceFontOpen by index.
 * The variants change one hypothesis each: p1 sets the glyph role flag bit, p2 adds the
 * record's left/top, p3 changes the header resolution/size, p4 changes the header version,
 * vertical advance and shadow-map width, p5 applies all of them.
 *
 * The first project open in an earlier attempt never returned, so every job runs in its own
 * lower-priority thread under a progress watchdog: a job that makes no progress for
 * FUP_STALL_US is recorded as a hang (thread state, wait object, run clocks, the last step and
 * the library's allocation list), the first hang is held for FUP_HOLD_STEPS seconds so a person
 * can read the thread with PSPLink (the hold ends when host0:/fup/release appears), and the
 * hung thread is then terminated and the next job runs on a fresh library handle.
 *
 * The library must be resident (ldstart host0:/libfont.prx before the launch). Console font
 * bytes and glyph images are console data: the raw log stays private; only structural numbers
 * leave it. Nothing is written except the host0 log; flash0 is only opened PSP_O_RDONLY. */
#define FUP_TEST_ID "PSP-FONT-USERPGF-001"
#define FUP_SOURCES 7u
#define FUP_FILE_CAP (96u * 1024u)
#define FUP_ARENA_BYTES (2u * 1024u * 1024u)
#define FUP_ARENA_ALIGN 64u
#define FUP_ALLOC_RING 32u
#define FUP_GLYPH_SIDE 96u
#define FUP_BASE_X64 (16 * 64)
#define FUP_BASE_Y64 (64 * 64)
#define FUP_LINE_MAX 4096u
#define FUP_INFO_BYTES 512u
#define FUP_INFO_RECORD_BYTES 320u
#define FUP_CHAR_BYTES 128u
#define FUP_CHAR_RECORD_BYTES 80u
#define FUP_HEADER_BYTES 392u
#define FUP_PIXEL_FORMAT_8 2u
#define FUP_OPEN_MODE 1u
#define FUP_UNTOUCHED 0xa5a5a5a5u
#define FUP_STALL_US (12u * 1000u * 1000u)
#define FUP_JOB_MAX_US (180u * 1000u * 1000u)
#define FUP_POLL_US (200u * 1000u)
#define FUP_HOLD_STEPS 120
#define FUP_WORKER_PRIORITY 0x30
#define FUP_WORKER_STACK 0x10000
#define FUP_ERROR_WAIT_TIMEOUT 0x800201a8u

/* SceFontNewLibParams: eleven 32-bit words, as in font_list.h. */
typedef struct FupLibParams {
    void *userDataAddr;
    uint32_t numFonts;
    void *cacheDataAddr;
    void *(*allocFuncAddr)(void *data, uint32_t size);
    void (*freeFuncAddr)(void *data, void *block);
    void *openFuncAddr;
    void *closeFuncAddr;
    void *readFuncAddr;
    void *seekFuncAddr;
    void *errorFuncAddr;
    void *ioFinishFuncAddr;
} FupLibParams;
_Static_assert(sizeof(FupLibParams) == 11u * sizeof(void *), "SceFontNewLibParams is eleven slots");

/* SceFontImageBuffer / glyph image: 24 bytes on the 32-bit PSP. */
typedef struct FupGlyphImage {
    uint32_t pixelFormat;
    int32_t xPos64;
    int32_t yPos64;
    uint16_t bufWidth;
    uint16_t bufHeight;
    uint16_t bytesPerLine;
    uint16_t pad;
    uint8_t *buffer;
} FupGlyphImage;
_Static_assert(sizeof(FupGlyphImage) == 24u, "the glyph image keeps the 32-bit PSP layout");

uint32_t sceFontNewLib(FupLibParams *params, uint32_t *errorCode);
int sceFontDoneLib(uint32_t libHandle);
void *sceFontOpen(uint32_t libHandle, int index, uint32_t mode, int32_t *errorCode);
void *sceFontOpenUserFile(uint32_t libHandle, const char *fileName, uint32_t mode,
                          int32_t *errorCode);
void *sceFontOpenUserMemory(uint32_t libHandle, void *memory, uint32_t size, int32_t *errorCode);
int sceFontClose(void *fontHandle);
int sceFontGetFontInfo(void *fontHandle, void *fontInfo);
int sceFontGetCharInfo(void *fontHandle, uint32_t charCode, void *charInfo);
int sceFontGetCharGlyphImage(void *fontHandle, uint32_t charCode, FupGlyphImage *image);
int sceFontGetShadowInfo(void *fontHandle, uint32_t charCode, void *charInfo);

typedef struct FupSource {
    const char *tag;
    const char *path;
    uint32_t size;
    int32_t rc;
} FupSource;

enum { FUP_JOB_MEMORY = 0, FUP_JOB_FILE = 1, FUP_JOB_INDEX = 2 };

typedef struct FupJob {
    const char *tag;
    int kind;
    unsigned source;
    const char *path;
} FupJob;

static FupSource s_fup_sources[FUP_SOURCES] = {
    {"con", "flash0:/font/ltn0.pgf", 0, 0},
    {"p0", "host0:/fup/p0.pgf", 0, 0},
    {"p1", "host0:/fup/p1.pgf", 0, 0},
    {"p2", "host0:/fup/p2.pgf", 0, 0},
    {"p3", "host0:/fup/p3.pgf", 0, 0},
    {"p4", "host0:/fup/p4.pgf", 0, 0},
    {"p5", "host0:/fup/p5.pgf", 0, 0},
};

static const FupJob s_fup_jobs[] = {
    {"con-mem", FUP_JOB_MEMORY, 0, NULL},
    {"con-file", FUP_JOB_FILE, 0, "flash0:/font/ltn0.pgf"},
    {"p0-mem", FUP_JOB_MEMORY, 1, NULL},
    {"p1-mem", FUP_JOB_MEMORY, 2, NULL},
    {"p2-mem", FUP_JOB_MEMORY, 3, NULL},
    {"p3-mem", FUP_JOB_MEMORY, 4, NULL},
    {"p4-mem", FUP_JOB_MEMORY, 5, NULL},
    {"p5-mem", FUP_JOB_MEMORY, 6, NULL},
    {"p0-file", FUP_JOB_FILE, 1, "host0:/fup/p0.pgf"},
    {"con-idx", FUP_JOB_INDEX, 0, NULL},
};

static const uint32_t s_fup_codes[] = {0x41u, 0x67u, 0x2du, 0x31u, 0x20u, 0xe9u};
#define FUP_CODES (sizeof(s_fup_codes) / sizeof(s_fup_codes[0]))

typedef struct FupLibState {
    uint32_t alloc_calls;
    uint32_t alloc_refused;
    uint32_t free_calls;
    uint32_t top;
    uint32_t ring_size[FUP_ALLOC_RING];
    uint32_t ring_offset[FUP_ALLOC_RING];
} FupLibState;

static int s_fup_emulated;
static uint32_t s_fup_console_index = 1u;
static uint8_t s_fup_data[FUP_SOURCES][FUP_FILE_CAP] __attribute__((aligned(64)));
static uint8_t s_fup_arena[FUP_ARENA_BYTES] __attribute__((aligned(64)));
static uint8_t s_fup_info[FUP_INFO_BYTES] __attribute__((aligned(64)));
static uint8_t s_fup_char[FUP_CHAR_BYTES] __attribute__((aligned(64)));
static uint8_t s_fup_pixels[FUP_GLYPH_SIDE * FUP_GLYPH_SIDE] __attribute__((aligned(64)));
static char s_fup_line[2][FUP_LINE_MAX];
static char s_fup_step_name[96];
static FupLibState s_fup_lib;
static volatile uint32_t s_fup_progress;
static volatile int s_fup_done;

static void fup_record(unsigned which, const char *case_id, const char *status, uint32_t result,
                       const uint32_t *out, size_t out_count, const uint8_t *raw,
                       size_t raw_length) {
    static const char digits[] = "0123456789abcdef";
    char *line = s_fup_line[which];
    int used = snprintf(line, FUP_LINE_MAX,
                        "NAKAGAWA_PSP_TEST schema=1 test_id=" FUP_TEST_ID
                        " case_id=%s status=%s result=0x%08x",
                        case_id, status, (unsigned int)result);
    if (used <= 0 || (size_t)used >= FUP_LINE_MAX) return;
    for (size_t i = 0; i < out_count; i++) {
        const int more = snprintf(line + used, FUP_LINE_MAX - (size_t)used, " out%u=0x%08x",
                                  (unsigned int)i, (unsigned int)out[i]);
        if (more <= 0 || (size_t)(used + more) >= FUP_LINE_MAX) return;
        used += more;
    }
    if (raw && raw_length) {
        const int more = snprintf(line + used, FUP_LINE_MAX - (size_t)used, " raw_hex=");
        if (more <= 0 || (size_t)(used + more) + raw_length * 2u + 2u >= FUP_LINE_MAX) return;
        used += more;
        for (size_t i = 0; i < raw_length; i++) {
            line[used++] = digits[raw[i] >> 4];
            line[used++] = digits[raw[i] & 0xfu];
        }
    }
    line[used++] = '\n';
    line[used] = '\0';
    s_fup_progress++;
    probe_emit_durable(s_fup_emulated, line, (size_t)used);
}

static void fup_step(const char *name) {
    size_t n = 0;
    while (name[n] && n + 1u < sizeof(s_fup_step_name)) {
        s_fup_step_name[n] = name[n];
        n++;
    }
    s_fup_step_name[n] = '\0';
    s_fup_progress++;
    probe_step(s_fup_emulated, "font-userpgf", name);
}

static void *fup_alloc(void *data, uint32_t size) {
    FupLibState *state = (FupLibState *)data;
    const uint32_t want = size ? size : FUP_ARENA_ALIGN;
    const uint32_t aligned = (want + FUP_ARENA_ALIGN - 1u) & ~(FUP_ARENA_ALIGN - 1u);
    const uint32_t slot = state->alloc_calls;
    state->alloc_calls++;
    if (slot < FUP_ALLOC_RING) state->ring_size[slot] = size;
    if (aligned < want || aligned > FUP_ARENA_BYTES - state->top) {
        state->alloc_refused++;
        return NULL;
    }
    void *block = s_fup_arena + state->top;
    if (slot < FUP_ALLOC_RING) state->ring_offset[slot] = state->top;
    state->top += aligned;
    return block;
}

static void fup_free(void *data, void *block) {
    (void)block;
    ((FupLibState *)data)->free_calls++;
}

/* The library's allocation list as it stands: (size, offset) pairs, first 12 requests. */
static void fup_record_allocs(unsigned which, const char *tag) {
    char case_id[64];
    uint32_t out[4 + 2 * 12];
    uint32_t n = s_fup_lib.alloc_calls < 12u ? s_fup_lib.alloc_calls : 12u;
    out[0] = s_fup_lib.alloc_calls;
    out[1] = s_fup_lib.alloc_refused;
    out[2] = s_fup_lib.free_calls;
    out[3] = s_fup_lib.top;
    for (uint32_t i = 0; i < n; i++) {
        out[4 + 2 * i] = s_fup_lib.ring_size[i];
        out[5 + 2 * i] = s_fup_lib.ring_offset[i];
    }
    snprintf(case_id, sizeof(case_id), "fup-allocs-%s", tag);
    fup_record(which, case_id, "INFO", 0u, out, 4u + 2u * n, NULL, 0u);
}

static void fup_read_sources(void) {
    char case_id[64];
    for (unsigned i = 0; i < FUP_SOURCES; i++) {
        FupSource *source = &s_fup_sources[i];
        uint32_t out[3] = {0u, 0u, 0u};
        const SceUID fd = sceIoOpen(source->path, PSP_O_RDONLY, 0);
        if (fd < 0) {
            source->rc = fd;
            out[0] = (uint32_t)fd;
        } else {
            uint32_t total = 0;
            for (;;) {
                if (total >= FUP_FILE_CAP) {
                    source->rc = -2;
                    break;
                }
                const int got = sceIoRead(fd, s_fup_data[i] + total, FUP_FILE_CAP - total);
                if (got < 0) {
                    source->rc = got;
                    break;
                }
                if (got == 0) break;
                total += (uint32_t)got;
            }
            (void)sceIoClose(fd);
            source->size = total;
            out[0] = (uint32_t)source->rc;
            out[1] = total;
        }
        snprintf(case_id, sizeof(case_id), "fup-file-%s", source->tag);
        fup_record(1u, case_id, source->rc == 0 ? "PASS" : "SKIP", (uint32_t)source->rc, out, 2u,
                   source->size >= FUP_HEADER_BYTES ? s_fup_data[i] : NULL,
                   source->size >= FUP_HEADER_BYTES ? FUP_HEADER_BYTES : 0u);
    }
    {
        uint8_t text[16] = {0};
        const SceUID fd = sceIoOpen("host0:/fup/console_index.txt", PSP_O_RDONLY, 0);
        if (fd >= 0) {
            const int got = sceIoRead(fd, text, sizeof(text) - 1u);
            (void)sceIoClose(fd);
            if (got > 0 && text[0] >= '0' && text[0] <= '9') {
                uint32_t value = 0;
                for (int i = 0; i < got && text[i] >= '0' && text[i] <= '9'; i++) {
                    value = value * 10u + (uint32_t)(text[i] - '0');
                }
                s_fup_console_index = value;
            }
        }
        const uint32_t out[2] = {s_fup_console_index, (uint32_t)fd};
        fup_record(1u, "fup-console-index", "INFO", 0u, out, 2u, NULL, 0u);
    }
}

static void fup_query_glyph(const char *tag, uint32_t code, void *font) {
    char case_id[96];
    char step[64];
    uint32_t out[8];

    memset(s_fup_char, 0xa5, sizeof(s_fup_char));
    snprintf(step, sizeof(step), "charinfo-%s-%04x", tag, (unsigned int)code);
    fup_step(step);
    int rc = sceFontGetCharInfo(font, code, s_fup_char);
    snprintf(case_id, sizeof(case_id), "fup-char-%s-%04x", tag, (unsigned int)code);
    fup_record(0u, case_id, "INFO", (uint32_t)rc, NULL, 0u, s_fup_char, FUP_CHAR_RECORD_BYTES);

    FupGlyphImage image;
    memset(&image, 0, sizeof(image));
    memset(s_fup_pixels, 0, sizeof(s_fup_pixels));
    image.pixelFormat = FUP_PIXEL_FORMAT_8;
    image.xPos64 = FUP_BASE_X64;
    image.yPos64 = FUP_BASE_Y64;
    image.bufWidth = FUP_GLYPH_SIDE;
    image.bufHeight = FUP_GLYPH_SIDE;
    image.bytesPerLine = FUP_GLYPH_SIDE;
    image.buffer = s_fup_pixels;
    snprintf(step, sizeof(step), "glyph-%s-%04x", tag, (unsigned int)code);
    fup_step(step);
    rc = sceFontGetCharGlyphImage(font, code, &image);

    uint32_t count = 0u, sum = 0u;
    uint32_t min_x = FUP_GLYPH_SIDE, min_y = FUP_GLYPH_SIDE, max_x = 0u, max_y = 0u;
    for (uint32_t y = 0; y < FUP_GLYPH_SIDE; y++) {
        for (uint32_t x = 0; x < FUP_GLYPH_SIDE; x++) {
            const uint8_t value = s_fup_pixels[y * FUP_GLYPH_SIDE + x];
            if (!value) continue;
            count++;
            sum += value;
            if (x < min_x) min_x = x;
            if (y < min_y) min_y = y;
            if (x > max_x) max_x = x;
            if (y > max_y) max_y = y;
        }
    }
    if (!count) min_x = min_y = max_x = max_y = 0u;
    out[0] = count;
    out[1] = min_x;
    out[2] = min_y;
    out[3] = max_x;
    out[4] = max_y;
    out[5] = sum;
    snprintf(case_id, sizeof(case_id), "fup-glyph-%s-%04x", tag, (unsigned int)code);
    fup_record(0u, case_id, "INFO", (uint32_t)rc, out, 6u, (const uint8_t *)&image, sizeof(image));
    if (count) {
        for (uint32_t y = min_y; y <= max_y; y++) {
            out[0] = y;
            out[1] = min_x;
            out[2] = max_x - min_x + 1u;
            snprintf(case_id, sizeof(case_id), "fup-row-%s-%04x-%02u", tag, (unsigned int)code,
                     (unsigned int)y);
            fup_record(0u, case_id, "INFO", 0u, out, 3u, s_fup_pixels + y * FUP_GLYPH_SIDE + min_x,
                       max_x - min_x + 1u);
        }
    }
    if (code == 0x41u || code == 0x2du) {
        memset(s_fup_char, 0xa5, sizeof(s_fup_char));
        snprintf(step, sizeof(step), "shadow-%s-%04x", tag, (unsigned int)code);
        fup_step(step);
        rc = sceFontGetShadowInfo(font, code, s_fup_char);
        snprintf(case_id, sizeof(case_id), "fup-shadow-%s-%04x", tag, (unsigned int)code);
        fup_record(0u, case_id, "INFO", (uint32_t)rc, NULL, 0u, s_fup_char, FUP_CHAR_RECORD_BYTES);
    }
}

static void fup_job_body(const FupJob *job) {
    char case_id[96];
    char step[64];
    uint32_t out[6];
    FupLibParams params;

    memset(&s_fup_lib, 0, sizeof(s_fup_lib));
    memset(s_fup_arena, 0, sizeof(s_fup_arena));
    memset(&params, 0, sizeof(params));
    params.userDataAddr = &s_fup_lib;
    params.numFonts = 2u;
    params.allocFuncAddr = fup_alloc;
    params.freeFuncAddr = fup_free;

    fup_step("newlib");
    uint32_t error = FUP_UNTOUCHED;
    const uint32_t lib = sceFontNewLib(&params, &error);
    out[0] = error;
    out[1] = s_fup_lib.alloc_calls;
    out[2] = s_fup_lib.top;
    snprintf(case_id, sizeof(case_id), "fup-newlib-%s", job->tag);
    fup_record(0u, case_id, lib ? "PASS" : "FAIL", lib, out, 3u, NULL, 0u);
    if (!lib) return;

    void *font = NULL;
    int32_t open_error = (int32_t)FUP_UNTOUCHED;
    uint32_t detail = 0u;
    snprintf(step, sizeof(step), "open-%s", job->tag);
    fup_step(step);
    if (job->kind == FUP_JOB_MEMORY) {
        detail = s_fup_sources[job->source].size;
        if (s_fup_sources[job->source].rc == 0 && detail) {
            font = sceFontOpenUserMemory(lib, s_fup_data[job->source], detail, &open_error);
        } else {
            open_error = 0;
        }
    } else if (job->kind == FUP_JOB_FILE) {
        font = sceFontOpenUserFile(lib, job->path, FUP_OPEN_MODE, &open_error);
    } else {
        detail = s_fup_console_index;
        font = sceFontOpen(lib, (int)s_fup_console_index, FUP_OPEN_MODE, &open_error);
    }
    out[0] = (uint32_t)open_error;
    out[1] = detail;
    out[2] = s_fup_lib.alloc_calls;
    out[3] = s_fup_lib.top;
    snprintf(case_id, sizeof(case_id), "fup-open-%s", job->tag);
    fup_record(0u, case_id, font ? "PASS" : "FAIL", (uint32_t)(uintptr_t)font, out, 4u, NULL, 0u);

    if (font) {
        memset(s_fup_info, 0xa5, sizeof(s_fup_info));
        snprintf(step, sizeof(step), "fontinfo-%s", job->tag);
        fup_step(step);
        const int info_rc = sceFontGetFontInfo(font, s_fup_info);
        snprintf(case_id, sizeof(case_id), "fup-info-%s", job->tag);
        fup_record(0u, case_id, "INFO", (uint32_t)info_rc, NULL, 0u, s_fup_info,
                   FUP_INFO_RECORD_BYTES);
        for (size_t i = 0; i < FUP_CODES; i++) fup_query_glyph(job->tag, s_fup_codes[i], font);
        snprintf(step, sizeof(step), "close-%s", job->tag);
        fup_step(step);
        const int close_rc = sceFontClose(font);
        out[0] = (uint32_t)close_rc;
        snprintf(case_id, sizeof(case_id), "fup-close-%s", job->tag);
        fup_record(0u, case_id, "INFO", (uint32_t)close_rc, out, 1u, NULL, 0u);
    }
    fup_record_allocs(0u, job->tag);
    snprintf(step, sizeof(step), "donelib-%s", job->tag);
    fup_step(step);
    const int done_rc = sceFontDoneLib(lib);
    out[0] = s_fup_lib.free_calls;
    snprintf(case_id, sizeof(case_id), "fup-donelib-%s", job->tag);
    fup_record(0u, case_id, "INFO", (uint32_t)done_rc, out, 1u, NULL, 0u);
}

static int fup_worker(SceSize args, void *argp) {
    (void)args;
    const FupJob *job = *(const FupJob *const *)argp;
    fup_job_body(job);
    s_fup_done = 1;
    return 0;
}

static int fup_release_present(void) {
    const SceUID fd = sceIoOpen("host0:/fup/release", PSP_O_RDONLY, 0);
    if (fd < 0) return 0;
    (void)sceIoClose(fd);
    return 1;
}

/* Runs one job in its own thread. Returns 1 when the job hung. */
static int fup_run_job(const FupJob *job, int hold_allowed) {
    char case_id[96];
    uint32_t out[12];
    int hung = 0;

    s_fup_done = 0;
    s_fup_progress = 0u;
    s_fup_step_name[0] = '\0';
    const SceUID thread = sceKernelCreateThread("nk_fup_job", fup_worker, FUP_WORKER_PRIORITY,
                                                FUP_WORKER_STACK,
                                                PSP_THREAD_ATTR_USER | PSP_THREAD_ATTR_VFPU, NULL);
    snprintf(case_id, sizeof(case_id), "fup-job-%s", job->tag);
    out[0] = (uint32_t)thread;
    out[1] = (uint32_t)job->kind;
    fup_record(1u, case_id, thread >= 0 ? "START" : "FAIL", (uint32_t)thread, out, 2u, NULL, 0u);
    if (thread < 0) return 0;
    const FupJob *argument = job;
    const int start_rc = sceKernelStartThread(thread, sizeof(argument), &argument);
    if (start_rc < 0) {
        out[0] = (uint32_t)start_rc;
        snprintf(case_id, sizeof(case_id), "fup-start-%s", job->tag);
        fup_record(1u, case_id, "FAIL", (uint32_t)start_rc, out, 1u, NULL, 0u);
        (void)sceKernelDeleteThread(thread);
        return 0;
    }

    const uint64_t begin = sceKernelGetSystemTimeWide();
    uint64_t last_change = begin;
    uint32_t last_progress = s_fup_progress;
    int wait_rc = 0;
    for (;;) {
        SceUInt timeout = FUP_POLL_US;
        wait_rc = sceKernelWaitThreadEnd(thread, &timeout);
        if (wait_rc != (int)FUP_ERROR_WAIT_TIMEOUT) break;
        const uint64_t now = sceKernelGetSystemTimeWide();
        if (s_fup_progress != last_progress) {
            last_progress = s_fup_progress;
            last_change = now;
        }
        if (now - last_change > FUP_STALL_US || now - begin > FUP_JOB_MAX_US) {
            hung = 1;
            break;
        }
    }
    const uint32_t elapsed_ms = (uint32_t)((sceKernelGetSystemTimeWide() - begin) / 1000u);

    if (hung) {
        SceKernelThreadInfo info;
        memset(&info, 0, sizeof(info));
        info.size = sizeof(info);
        const int info_rc = sceKernelReferThreadStatus(thread, &info);
        out[0] = (uint32_t)thread;
        out[1] = (uint32_t)info.status;
        out[2] = (uint32_t)info.waitType;
        out[3] = (uint32_t)info.waitId;
        out[4] = (uint32_t)info.runClocks.low;
        out[5] = (uint32_t)info.runClocks.hi;
        out[6] = (uint32_t)info.intrPreemptCount;
        out[7] = (uint32_t)info.threadPreemptCount;
        out[8] = (uint32_t)info.releaseCount;
        out[9] = last_progress;
        out[10] = (uint32_t)info_rc;
        out[11] = elapsed_ms;
        snprintf(case_id, sizeof(case_id), "fup-hang-%s", job->tag);
        fup_record(1u, case_id, "HANG", (uint32_t)thread, out, 12u,
                   (const uint8_t *)s_fup_step_name, strlen(s_fup_step_name));
        fup_record_allocs(1u, job->tag);
        if (hold_allowed) {
            out[0] = (uint32_t)thread;
            out[1] = FUP_HOLD_STEPS;
            snprintf(case_id, sizeof(case_id), "fup-hold-begin-%s", job->tag);
            fup_record(1u, case_id, "INFO", (uint32_t)thread, out, 2u, NULL, 0u);
            for (int step = 0; step < FUP_HOLD_STEPS && !fup_release_present(); step++) {
                sceKernelDelayThread(1000 * 1000);
            }
            snprintf(case_id, sizeof(case_id), "fup-hold-end-%s", job->tag);
            fup_record(1u, case_id, "INFO", 0u, NULL, 0u, NULL, 0u);
        }
        const int terminate_rc = sceKernelTerminateDeleteThread(thread);
        out[0] = (uint32_t)terminate_rc;
        snprintf(case_id, sizeof(case_id), "fup-terminate-%s", job->tag);
        fup_record(1u, case_id, "INFO", (uint32_t)terminate_rc, out, 1u, NULL, 0u);
    } else {
        out[0] = (uint32_t)wait_rc;
        out[1] = elapsed_ms;
        out[2] = s_fup_done;
        snprintf(case_id, sizeof(case_id), "fup-job-done-%s", job->tag);
        fup_record(1u, case_id, "DONE", (uint32_t)wait_rc, out, 3u, NULL, 0u);
        (void)sceKernelDeleteThread(thread);
    }
    return hung;
}

static void run_font_userpgf(int emulated) {
    uint32_t out[3];
    uint32_t hangs = 0u;
    int hold_used = 0;
    const size_t jobs = sizeof(s_fup_jobs) / sizeof(s_fup_jobs[0]);

    s_fup_emulated = emulated;
    probe_step(emulated, "font-userpgf", "read-sources");
    fup_read_sources();
    for (size_t i = 0; i < jobs; i++) {
        probe_step(emulated, "font-userpgf", s_fup_jobs[i].tag);
        if (fup_run_job(&s_fup_jobs[i], !hold_used)) {
            hangs++;
            hold_used = 1;
        }
    }
    out[0] = (uint32_t)jobs;
    out[1] = hangs;
    out[2] = (uint32_t)s_fup_console_index;
    fup_record(1u, "font-userpgf-done", hangs ? "DONE" : "PASS", hangs, out, 3u, NULL, 0u);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_GE_BREAK_CONTINUE
static void emit_ge_control(int emulated, const char *case_id, const char *status,
                            uint32_t result, const uint32_t *out, size_t count) {
    emit_record_extended(emulated, "PSP-GE-CONTROL-001", case_id, status,
                         result, out, count);
}

/* Record whether the GE is idle and, when it is not, reset every queue and
   record whether that reset reached idle within the bound.  Emits four
   outputs: reset issued, sceGeBreak(1) result, last draw state, elapsed us. */
#define GE_QUIESCE_OUTS 4
static void emit_ge_quiesce(int emulated, const char *case_id) {
    probe_step(emulated, "ge-break-continue", case_id);
    GeIdleWait w = ge_wait_idle(-1, 0u);
    uint32_t reset_issued = 0u;
    int reset_rc = 0;
    if (!w.idle) {
        reset_issued = 1u;
        reset_rc = ge_reset_queues(&w);
    }
    uint32_t out[GE_QUIESCE_OUTS] = {
        reset_issued, (uint32_t)reset_rc, (uint32_t)w.draw_state, w.elapsed_us,
    };
    emit_ge_control(emulated, case_id, w.idle ? "PASS" : "TIMEOUT",
                    (uint32_t)reset_rc, out, GE_QUIESCE_OUTS);
}

static void run_ge_break_continue(int emulated) {
    PspGeBreakParam param;
    memset(&param, 0xa5, sizeof(param));
    int rc = sceGeBreak(0, &param);
    uint32_t out2[3] = {(uint32_t)rc, param.buf[0], (uint32_t)sizeof(param)};
    emit_ge_control(emulated, "ge-break-no-active-list", "PASS",
                    (uint32_t)rc, out2, 2);

    rc = sceGeContinue();
    uint32_t out1[1] = {(uint32_t)rc};
    emit_ge_control(emulated, "ge-continue-no-paused-list", "PASS",
                    (uint32_t)rc, out1, 1);

    memset(&param, 0xa5, sizeof(param));
    rc = sceGeBreak(-1, &param);
    out2[0] = (uint32_t)rc;
    out2[1] = param.buf[0];
    emit_ge_control(emulated, "ge-break-invalid-mode", "PASS",
                    (uint32_t)rc, out2, 2);

    const uint32_t vram = (uint32_t)(uintptr_t)sceGeEdramGetAddr();
    const uint32_t src = (uint32_t)(uintptr_t)s_ge_src;
    const uint32_t dst = vram + 0x00100000u;
    for (uint32_t i = 0; i < GE_TILE_W * GE_TILE_H; i++) {
        s_ge_src[i] = 0x5a5a5a5au;
    }
    /* Build the list first, then write the data cache back: the GE fetches the
       list and the transfer source from RAM, not from the CPU cache.  The
       previous revision wrote the list after the writeback, so its words could
       still sit in dirty cache lines while the GE read the zero-initialised
       buffer (NOP words) and ran on past the list without meeting FINISH/END;
       such a list never completes. */
    (void)ge_build_list(src, dst);
    sceKernelDcacheWritebackAll();
    const uint32_t list = (uint32_t)(uintptr_t)s_ge_list;
    probe_step(emulated, "ge-break-continue", "break-active-list");
    int qid = sceGeListEnQueue((const void *)(uintptr_t)list, NULL, -1, NULL);
    int break_rc = qid >= 0 ? sceGeBreak(0, &param) : qid;
    int list_state = qid >= 0 ? sceGeListSync(qid, 1) : qid;
    int draw_state = qid >= 0 ? sceGeDrawSync(1) : qid;
    uint32_t list_out[3] = {(uint32_t)qid, (uint32_t)break_rc,
                            (uint32_t)list_state};
    uint32_t draw_out[3] = {(uint32_t)qid, (uint32_t)break_rc,
                            (uint32_t)draw_state};
    const char *paused_status = qid >= 0 ? "PASS" : "SKIP";
    emit_ge_control(emulated, "ge-list-sync-paused", paused_status,
                    (uint32_t)list_state, list_out, 3);
    emit_ge_control(emulated, "ge-draw-sync-paused", paused_status,
                    (uint32_t)draw_state, draw_out, 3);
    /* Continue the broken list and wait for it, bounded.  The list ends in
       FINISH then END (the terminator sceGuFinish emits) and was enqueued
       with no stall address, so once the GE runs it again nothing in the list
       can hold it; there is no stall to release, so the stall address is not
       touched.  The previous revision ignored the continue result, moved a
       stall the list never had, and blocked in sceGeListSync(qid, 0); on a
       PSP-3000 that wait never returned after the break left the list in
       state 4 with sceGeDrawSync(1) at 2.  A blocking list sync returns only
       once the list reaches PSP_GE_LIST_DONE, which a list the GE read from
       stale memory (see the writeback above) never reaches.  The continue
       result, the drain states and the elapsed time recorded here show
       whether the corrected list now completes after a break and continue. */
    probe_step(emulated, "ge-break-continue", "continue-drain");
    const int continue_rc = qid >= 0 ? sceGeContinue() : qid;
    const GeIdleWait drain = ge_wait_idle(qid, qid >= 0 ? GE_IDLE_DEADLINE_US : 0u);
    uint32_t drain_out[5] = {
        (uint32_t)qid, (uint32_t)continue_rc, (uint32_t)drain.list_state,
        (uint32_t)drain.draw_state, drain.elapsed_us,
    };
    emit_ge_control(emulated, "ge-continue-drain",
                    qid < 0 ? "SKIP" : drain.idle ? "PASS" : "TIMEOUT",
                    (uint32_t)continue_rc, drain_out, 5);
    emit_ge_quiesce(emulated, "ge-quiesce-after-continue");

    /* Item 10: sceGeBreak(1) reset with no sceGeListDeQueue earlier in this case.
       The reset is the only control call made on this stalled list, so its result
       is not mixed with a dequeue's side effect.  The cancelled-list sync cells are
       read after this same reset, so they do not depend on a successful dequeue. */
    probe_step(emulated, "ge-break-continue", "reset-no-dequeue");
    qid = sceGeListEnQueue((const void *)(uintptr_t)list,
                           (void *)(uintptr_t)list, -1, NULL);
    memset(&param, 0, sizeof(param));
    const int reset_rc = qid >= 0 ? sceGeBreak(1, &param) : qid;
    uint32_t reset_out[2] = {(uint32_t)qid, (uint32_t)reset_rc};
    emit_ge_control(emulated, "ge-break-reset-no-dequeue",
                    qid >= 0 ? "PASS" : "SKIP", (uint32_t)reset_rc, reset_out, 2);

    list_state = qid >= 0 ? sceGeListSync(qid, 1) : qid;
    draw_state = qid >= 0 ? sceGeDrawSync(1) : qid;
    list_out[0] = (uint32_t)qid;
    list_out[1] = (uint32_t)reset_rc;
    list_out[2] = (uint32_t)list_state;
    draw_out[0] = (uint32_t)qid;
    draw_out[1] = (uint32_t)reset_rc;
    draw_out[2] = (uint32_t)draw_state;
    const char *cancel_status = qid >= 0 ? "PASS" : "SKIP";
    emit_ge_control(emulated, "ge-list-sync-cancelled", cancel_status,
                    (uint32_t)list_state, list_out, 3);
    emit_ge_control(emulated, "ge-draw-sync-cancelled", cancel_status,
                    (uint32_t)draw_state, draw_out, 3);
    emit_ge_quiesce(emulated, "ge-quiesce-after-cancel");

    /* sceGeListDeQueue on a stalled list is a measured cell.  The 2026-10-10 and
       2026-10-15 captures (not acceptance-eligible) read BUSY (0x80000021) here,
       which is why the cancelled-list cells no longer depend on this dequeue.  The
       status records only that the call completed, whatever it returned, so this
       cell never gates another cell.  The quiesce afterwards resets any list left
       queued. */
    probe_step(emulated, "ge-break-continue", "dequeue-stalled-list");
    qid = sceGeListEnQueue((const void *)(uintptr_t)list,
                           (void *)(uintptr_t)list, -1, NULL);
    const int dequeue_rc = qid >= 0 ? sceGeListDeQueue(qid) : qid;
    list_state = qid >= 0 ? sceGeListSync(qid, 1) : qid;
    draw_state = qid >= 0 ? sceGeDrawSync(1) : qid;
    uint32_t dequeue_out[4] = {(uint32_t)qid, (uint32_t)dequeue_rc,
                               (uint32_t)list_state, (uint32_t)draw_state};
    emit_ge_control(emulated, "ge-list-dequeue-stalled",
                    qid >= 0 ? "PASS" : "SKIP", (uint32_t)dequeue_rc, dequeue_out, 4);
    emit_ge_quiesce(emulated, "ge-quiesce-after-dequeue");

    uint32_t done = 13;
    emit_record_extended(emulated, "PSP-GE-CONTROL-001", "ge-break-continue-done",
                         "PASS", 0, &done, 1);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_GE_SYNC_IDS
/* #1374: what sceGeListSync and sceGeDrawSync return for a queue id that names no list, for
 * the id of a list that has completed, and in the blocking form (sync type 0) for those ids, an
 * idle GE and a list a sceGeBreak(1) reset removed. PSP-GE-CONTROL-001 measured only the poll
 * form (sync type 1) on paused, cancelled and stalled lists.
 *
 * Every list is the transfer list of ge-break-continue, enqueued with callback id -1 (no
 * callback), so no handler in this PRX is registered with the GE driver. Poll cells come
 * first. A blocking call runs in a thread of its own, and the case waits for that thread with
 * a bound: a call that does not return is a measured TIMEOUT, its thread is terminated, and
 * the case goes on. The blocking cells come last for that reason. */
#define GSI_UNKNOWN_QID 0x0badf00d
#define GSI_BLOCK_TIMEOUT_US 200000u
#define GSI_BLOCK_PRIORITY 0x18
#define GSI_BLOCK_STACK 0x1000

static void emit_ge_sync(int emulated, const char *case_id, const char *status,
                         uint32_t result, const uint32_t *out, size_t count) {
    emit_record_extended(emulated, "PSP-GE-SYNC-001", case_id, status, result, out, count);
}

static volatile int s_gsi_draw;       /* 1: sceGeDrawSync(0); 0: sceGeListSync(qid, 0) */
static volatile int s_gsi_qid;
static volatile int s_gsi_result;
static volatile int s_gsi_returned;

static int gsi_block_thread(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    s_gsi_result = s_gsi_draw ? sceGeDrawSync(0) : sceGeListSync(s_gsi_qid, 0);
    s_gsi_returned = 1;
    return 0;
}

/* One blocking sync, bounded. Outputs: qid, returned, result, the wait result, the delete
 * result and the elapsed system time. */
#define GSI_BLOCK_OUTS 6
static void gsi_blocking(int emulated, const char *case_id, int draw, int qid) {
    probe_step(emulated, "ge-sync-ids", case_id);
    s_gsi_draw = draw;
    s_gsi_qid = qid;
    s_gsi_result = 0;
    s_gsi_returned = 0;
    const uint32_t start = sceKernelGetSystemTimeLow();
    const SceUID th = sceKernelCreateThread("gsi_block", gsi_block_thread, GSI_BLOCK_PRIORITY,
                                            GSI_BLOCK_STACK, PSP_THREAD_ATTR_USER, NULL);
    int wait_rc = (int)th;
    int delete_rc = (int)th;
    if (th >= 0) {
        const int start_rc = sceKernelStartThread(th, 0, NULL);
        SceUInt timeout = GSI_BLOCK_TIMEOUT_US;
        wait_rc = start_rc < 0 ? start_rc : sceKernelWaitThreadEnd(th, &timeout);
        delete_rc = wait_rc >= 0 ? sceKernelDeleteThread(th) : sceKernelTerminateDeleteThread(th);
    }
    const uint32_t elapsed = (uint32_t)(sceKernelGetSystemTimeLow() - start);
    uint32_t out[GSI_BLOCK_OUTS] = {
        (uint32_t)qid, (uint32_t)s_gsi_returned, (uint32_t)s_gsi_result,
        (uint32_t)wait_rc, (uint32_t)delete_rc, elapsed,
    };
    /* A call that has not returned within the bound is the measurement (out1 = 0), so the
       record passes once the bounded wait itself ran. */
    emit_ge_sync(emulated, case_id, th < 0 ? "SKIP" : "PASS", (uint32_t)s_gsi_result, out,
                 GSI_BLOCK_OUTS);
}

/* Enqueue the transfer list with no stall address and wait, bounded, for the GE to go idle.
 * Outputs: qid, last list state, last draw state, elapsed. */
static int gsi_run_list(int emulated, const char *step, uint32_t list, uint32_t *out) {
    probe_step(emulated, "ge-sync-ids", step);
    const int qid = sceGeListEnQueue((const void *)(uintptr_t)list, NULL, -1, NULL);
    const GeIdleWait w = ge_wait_idle(qid, qid >= 0 ? GE_IDLE_DEADLINE_US : 0u);
    out[0] = (uint32_t)qid;
    out[1] = (uint32_t)w.list_state;
    out[2] = (uint32_t)w.draw_state;
    out[3] = w.elapsed_us;
    return qid >= 0 && w.idle ? qid : -1;
}

static void run_ge_sync_ids(int emulated) {
    uint32_t out[8];

    /* An id no enqueue returned, and a negative one. */
    probe_step(emulated, "ge-sync-ids", "unknown-poll");
    out[0] = (uint32_t)GSI_UNKNOWN_QID;
    out[1] = (uint32_t)sceGeListSync(GSI_UNKNOWN_QID, 1);
    out[2] = (uint32_t)sceGeListSync(-1, 1);
    out[3] = (uint32_t)sceGeDrawSync(1);
    emit_ge_sync(emulated, "ge-list-sync-unknown-poll", "PASS", out[1], out, 4);
    out[1] = (uint32_t)sceGeListDeQueue(GSI_UNKNOWN_QID);
    emit_ge_sync(emulated, "ge-list-dequeue-unknown", "PASS", out[1], out, 2);

    const uint32_t vram = (uint32_t)(uintptr_t)sceGeEdramGetAddr();
    const uint32_t src = (uint32_t)(uintptr_t)s_ge_src;
    const uint32_t dst = vram + 0x00100000u;
    for (uint32_t i = 0; i < GE_TILE_W * GE_TILE_H; i++) {
        s_ge_src[i] = 0x5a5a5a5au;
    }
    /* Build the list, then write the data cache back (see run_ge_break_continue). */
    (void)ge_build_list(src, dst);
    sceKernelDcacheWritebackAll();
    const uint32_t list = (uint32_t)(uintptr_t)s_ge_list;

    /* A list that ran to its FINISH and END: its own id afterwards. */
    const int qid_a = gsi_run_list(emulated, "completed-a", list, out);
    out[4] = (uint32_t)(qid_a >= 0 ? sceGeListSync(qid_a, 1) : qid_a);
    out[5] = (uint32_t)(qid_a >= 0 ? sceGeListDeQueue(qid_a) : qid_a);
    out[6] = (uint32_t)sceGeDrawSync(1);
    emit_ge_sync(emulated, "ge-list-sync-completed-poll", qid_a >= 0 ? "PASS" : "SKIP",
                 out[4], out, 7);

    /* Sync types other than 0 and 1, read with the GE idle so a type taken as a wait
       returns at once. */
    probe_step(emulated, "ge-sync-ids", "invalid-mode");
    out[0] = (uint32_t)qid_a;
    out[1] = (uint32_t)(qid_a >= 0 ? sceGeListSync(qid_a, 2) : qid_a);
    out[2] = (uint32_t)sceGeDrawSync(2);
    out[3] = (uint32_t)sceGeDrawSync(-1);
    emit_ge_sync(emulated, "ge-sync-invalid-mode", qid_a >= 0 ? "PASS" : "SKIP", out[1], out, 4);

    /* A second list after it: whether the first id comes back, and what each id reads. */
    const int qid_b = gsi_run_list(emulated, "completed-b", list, out);
    out[4] = (uint32_t)qid_a;
    out[5] = (uint32_t)(qid_a >= 0 ? sceGeListSync(qid_a, 1) : qid_a);
    out[6] = (uint32_t)(qid_b >= 0 ? sceGeListSync(qid_b, 1) : qid_b);
    emit_ge_sync(emulated, "ge-list-sync-after-reenqueue", qid_a >= 0 && qid_b >= 0 ? "PASS" : "SKIP",
                 out[6], out, 7);

    /* Which call ends a completed list's id: three more lists, the first two waited for with
       sceGeDrawSync(1) peeks only, the third with the ListSync and DrawSync peeks above, and
       every earlier id read again after each. Outputs: qid, then each id's peek. */
    int qid_s[3];
    for (int k = 0; k < 3; k++) {
        static const char *const steps[3] = {"stale-1", "stale-2", "stale-3"};
        static const char *const cases[3] = {"ge-list-sync-stale-1", "ge-list-sync-stale-2",
                                             "ge-list-sync-stale-3"};
        probe_step(emulated, "ge-sync-ids", steps[k]);
        if (k < 2) {
            qid_s[k] = sceGeListEnQueue((const void *)(uintptr_t)list, NULL, -1, NULL);
            const GeIdleWait w = ge_wait_idle(-1, qid_s[k] >= 0 ? GE_IDLE_DEADLINE_US : 0u);
            if (!w.idle) qid_s[k] = -1;
        } else {
            qid_s[k] = gsi_run_list(emulated, steps[k], list, out);
        }
        out[0] = (uint32_t)qid_s[k];
        out[1] = (uint32_t)(qid_s[k] >= 0 ? sceGeListSync(qid_s[k], 1) : qid_s[k]);
        sceKernelDelayThread(1000);
        out[2] = (uint32_t)(qid_s[k] >= 0 ? sceGeListSync(qid_s[k], 1) : qid_s[k]);
        for (int j = 0; j < 3; j++) {
            out[3 + j] = j < k ? (uint32_t)sceGeListSync(qid_s[j], 1) : 0u;
        }
        out[6] = (uint32_t)sceGeListSync(qid_b, 1);
        emit_ge_sync(emulated, cases[k], qid_s[k] >= 0 ? "PASS" : "SKIP", out[1], out, 7);
    }

    /* A blocking sceGeDrawSync on the GE idle after those lists, then the ids' peeks after it. */
    gsi_blocking(emulated, "ge-draw-sync-idle-wait", 1, 0);
    probe_step(emulated, "ge-sync-ids", "after-draw-wait");
    out[0] = (uint32_t)qid_s[2];
    out[1] = (uint32_t)(qid_s[2] >= 0 ? sceGeListSync(qid_s[2], 1) : qid_s[2]);
    out[2] = (uint32_t)(qid_s[1] >= 0 ? sceGeListSync(qid_s[1], 1) : qid_s[1]);
    out[3] = (uint32_t)(qid_s[1] >= 0 ? sceGeListDeQueue(qid_s[1]) : qid_s[1]);
    emit_ge_sync(emulated, "ge-list-sync-after-draw-wait", qid_s[2] >= 0 ? "PASS" : "SKIP",
                 out[1], out, 4);

    /* A list stalled at its start and removed by a reset: the poll form is the measured
       0x80000100 (PSP-GE-CONTROL-001); the blocking form is measured below. */
    probe_step(emulated, "ge-sync-ids", "cancelled");
    const int qid_c = sceGeListEnQueue((const void *)(uintptr_t)list,
                                       (void *)(uintptr_t)list, -1, NULL);
    PspGeBreakParam param;
    memset(&param, 0, sizeof(param));
    const int reset_rc = qid_c >= 0 ? sceGeBreak(1, &param) : qid_c;
    out[0] = (uint32_t)qid_c;
    out[1] = (uint32_t)reset_rc;
    out[2] = (uint32_t)(qid_c >= 0 ? sceGeListSync(qid_c, 1) : qid_c);
    out[3] = (uint32_t)sceGeDrawSync(1);
    emit_ge_sync(emulated, "ge-list-sync-cancelled-poll", qid_c >= 0 ? "PASS" : "SKIP",
                 out[2], out, 4);

    /* Blocking forms, each bounded, after the reset. */
    gsi_blocking(emulated, "ge-draw-sync-after-reset-wait", 1, 0);
    gsi_blocking(emulated, "ge-list-sync-completed-wait", 0, qid_b);
    gsi_blocking(emulated, "ge-list-sync-cancelled-wait", 0, qid_c);
    gsi_blocking(emulated, "ge-list-sync-unknown-wait", 0, GSI_UNKNOWN_QID);
    gsi_blocking(emulated, "ge-list-sync-stale-wait", 0, qid_s[0]);

    /* Leave the GE idle whatever happened above. */
    probe_step(emulated, "ge-sync-ids", "quiesce");
    GeIdleWait w = ge_wait_idle(-1, 0u);
    uint32_t reset_issued = 0u;
    int quiesce_rc = 0;
    if (!w.idle) {
        reset_issued = 1u;
        quiesce_rc = ge_reset_queues(&w);
    }
    out[0] = reset_issued;
    out[1] = (uint32_t)quiesce_rc;
    out[2] = (uint32_t)w.draw_state;
    out[3] = w.elapsed_us;
    emit_ge_sync(emulated, "ge-sync-quiesce", w.idle ? "PASS" : "TIMEOUT",
                 (uint32_t)quiesce_rc, out, 4);

    uint32_t done = 17;  /* the records above */
    emit_record_extended(emulated, "PSP-GE-SYNC-001", "ge-sync-ids-done", "PASS", 0, &done, 1);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_GE_SIGNAL || PSP_ORACLE_CASE == PSP_ORACLE_CASE_GE_SIGNAL_HANDLERS
/* What the GE driver does with a SIGNAL whose behaviour is a handler code (0x01 suspend, 0x02
 * continue, 0x03 pause), an undefined low code (0x00, 0x04), and the relative jump and call
 * forms (RJUMP 0x13, RCALL 0x14) with a word-aligned and an unaligned offset. The runtime
 * (src/rt/ge.c, ge_signal_end) models only 0x10-0x16 and lets the list run on after the END for
 * every other behaviour; no console measurement of the handler behaviours exists.
 *
 * Encoding, checked against uofw src/kd/ge/ge.c (_sceGeListInterrupt, _sceGeFinishInterrupt,
 * sceGeContinue; github.com/uofw/uofw, MIT) and include/ge_user.h: SIGNAL is command 0x0E with
 * the behaviour in bits 16-23 and a 16-bit argument in bits 0-15, and the driver acts only on a
 * SIGNAL immediately followed by END (0x0C). There the END argument matters: for 0x03 its low
 * byte becomes the list's signal (2, SCE_GE_DL_SIGNAL_PAUSE in uofw include/ge_kernel.h, makes
 * the next FINISH pause the list), for 0x01 under a compiled SDK version <= 0x02000010 it becomes
 * the list state, and for the jump family it carries the low 16 bits of the offset (the SIGNAL
 * argument the high 16). RJUMP and RCALL count from the SIGNAL word (uofw &cmdList[off / 4 - 2],
 * cmdList the word after the END), so uofw truncates an unaligned offset to a word; the runtime
 * reports it as a fault. A behaviour uofw does not know (its default case) leaves the GE stopped.
 *
 * Nothing is drawn. The markers are material colour commands 0x54-0x57, whose last value
 * sceGeGetCmd reads back: every list first writes all four with a per-cell "pre" value, then
 * marker A (0x55), the SIGNAL/END pair, marker B (0x55), FINISH (0x5678) and END. The jump cells
 * put three markers at words 12-14 (the word before, at and after the target an offset of 0x20
 * names; the SIGNAL is word 5), so which of them ran shows where the list went. An unaligned
 * offset of 0x22 is used instead of a small one such as +6: uofw truncates +6 to the END word
 * itself, which would re-run the same SIGNAL/END pair without end. Every list, its call stacks
 * and the bad-return sublist are in this PRX's RAM; no texture, framebuffer or VRAM address is
 * named. A list is enqueued stalled at its first word, its id is published to the handlers and
 * only then is the stall moved past the list, so a handler that runs at once reads its own list.
 *
 * Each cell is bounded: 100 ms of 1 ms list-state polls, then, if the list still reads queued,
 * drawing, stalled or paused, sceGeContinue in a helper thread waited for with a deadline and
 * another 100 ms of polls, then a wait of up to 100 ms for the GE to go idle and, only if the
 * list still reads 1-4 or the GE is still busy after it, a sceGeBreak(1) reset, recorded as
 * TIMEOUT. Neither decision rests on a single sceGeDrawSync sample, because in the XMB context
 * the VSH draws its own lists every frame. The
 * undefined behaviours come last among the handler cells and the unaligned jump cells last of
 * all. Teardown restores the four marker commands with one more list, leaves the GE idle and
 * unregisters both callback ids.
 *
 * ge-signal-handlers (296, PSP-GE-SIGNAL-002, #2397) is the case that can be accepted: the unaligned
 * jumps, which stalled the console, are left out, and a reset is a word of a passing record. It adds a
 * fourth record per cell and cells for what the runtime stops at by name: other END arguments, two
 * SIGNALs in a row, list calls inside the handler, a SIGNAL met while interrupts are suspended, a
 * program compiled for SDK 2.00, whose driver path differs, and behaviour 0x08 (SYNC in uofw). */
#define GSG_MORE (PSP_ORACLE_CASE == PSP_ORACLE_CASE_GE_SIGNAL_HANDLERS)
#if GSG_MORE
#define GSG_CASE "ge-signal-handlers"
#define GSG_TEST_ID "PSP-GE-SIGNAL-002"
#else
#define GSG_CASE "ge-signal"
#define GSG_TEST_ID "PSP-GE-SIGNAL-001"
#endif
#define GSG_CMD_NOP 0x00u
#define GSG_CMD_END 0x0Cu
#define GSG_CMD_SIGNAL 0x0Eu
#define GSG_CMD_FINISH 0x0Fu
#define GSG_REG_FIRST 0x54u          /* material emissive, ambient, diffuse, specular */
#define GSG_REG_A 0x55u              /* markers A and B, and the word after the target */
#define GSG_REGS 4u
#define GSG_SIGNAL_ID 0x1234u
#define GSG_FINISH_ID 0x5678u
#define GSG_BEH_RET 0x12u
#define GSG_PRE 0x0E0000u
#define GSG_MARK_A 0x0A0000u
#define GSG_MARK_B 0x0B0000u
#define GSG_MARK_AFTER 0x0D0000u     /* 0x54, the word after the SIGNAL/END of a jump cell */
#define GSG_MARK_PREV 0x0C1000u      /* 0x57, word 12 */
#define GSG_MARK_EXACT 0x0C2000u     /* 0x56, word 13 */
#define GSG_MARK_NEXT 0x0C3000u      /* 0x55, word 14 */
#define GSG_MARK_BADRET 0x0BAD00u    /* 0x54, the sublist a stale stack slot names */
#define GSG_LIST_WORDS 32u
#define GSG_BADRET_WORD 24u
#define GSG_STACKS 4u
#define GSG_POLLS 100u
#define GSG_POLL_US 1000u
#define GSG_RUNS 6u
#define GSG_CONTINUE_TIMEOUT_US 200000u
#define GSG_IDLE_WAIT_US 100000u
#define GSG_HELPER_PRIORITY 0x18
#define GSG_HELPER_STACK 0x1000
#define GSG_BUSY_SPIN_CAP 4000000u
#define GSG_SIGNAL_ARG 0x00005161u
#define GSG_FINISH_ARG 0x0000f161u

enum { GSG_KIND_CONTROL, GSG_KIND_HANDLER, GSG_KIND_RJUMP, GSG_KIND_RCALL, GSG_KIND_TWO };

typedef struct {
    const char *name;        /* step and record stem             */
    uint8_t kind;
    uint8_t behaviour;       /* SIGNAL bits 16-23                */
    uint8_t end_arg;         /* handler cells: the END argument  */
    uint8_t handlers;        /* 1: the handler id, 0: NULL id    */
    uint16_t offset;         /* jump cells: relative byte offset */
    uint16_t busy_us;        /* signal handler busy time         */
} GsgCell;

#if !GSG_MORE
#define GSG_CELLS 14u
#define GSG_CELL_AT(i) (&s_gsg_cells[i])
static const GsgCell s_gsg_cells[GSG_CELLS] = {
    {"ctl", GSG_KIND_CONTROL, 0x00u, 0u, 1u, 0u, 0u},
    {"b01", GSG_KIND_HANDLER, 0x01u, 0u, 1u, 0u, 0u},
    {"b02", GSG_KIND_HANDLER, 0x02u, 0u, 1u, 0u, 0u},
    {"b03", GSG_KIND_HANDLER, 0x03u, 2u, 1u, 0u, 0u},
    {"b01-nocb", GSG_KIND_HANDLER, 0x01u, 0u, 0u, 0u, 0u},
    {"b02-nocb", GSG_KIND_HANDLER, 0x02u, 0u, 0u, 0u, 0u},
    {"b03-nocb", GSG_KIND_HANDLER, 0x03u, 2u, 0u, 0u, 0u},
    {"b02-block", GSG_KIND_HANDLER, 0x02u, 0u, 1u, 0u, 5000u},
    {"b00", GSG_KIND_HANDLER, 0x00u, 0u, 1u, 0u, 0u},
    {"b04", GSG_KIND_HANDLER, 0x04u, 0u, 1u, 0u, 0u},
    {"rjump-al", GSG_KIND_RJUMP, 0x13u, 0u, 1u, 0x20u, 0u},
    {"rcall-al", GSG_KIND_RCALL, 0x14u, 0u, 1u, 0x20u, 0u},
    {"rjump-un", GSG_KIND_RJUMP, 0x13u, 0u, 1u, 0x22u, 0u},
    {"rcall-un", GSG_KIND_RCALL, 0x14u, 0u, 1u, 0x22u, 0u},
};
#else
/* What the signal handler calls on its first run. */
enum { GSG_ACT_NONE, GSG_ACT_STALL, GSG_ACT_ENQUEUE, GSG_ACT_ENQUEUE_HEAD, GSG_ACT_DEQUEUE, GSG_ACT_CONTINUE };
#define GSG_F_MASKED 1u   /* the stall is released, and 2 ms pass, with the CPU's interrupts suspended */
#define GSG_F_OLD 2u      /* the cell runs with the compiled SDK version set to 0x02000010 */
#define GSG_OLD_SDK 0x02000010
#define GSG_MASKED_US 2000u
#define GSG_SECOND_ID 0x5679u

typedef struct {
    GsgCell cell;
    uint8_t action;
    uint8_t flags;
} GsgMoreCell;

#define GSG_CELLS 38u
#define GSG_CELL_AT(i) (&s_gsg_more[i].cell)
static const GsgMoreCell s_gsg_more[GSG_CELLS] = {
    /* 181's cells that ended without a reset */
    {{"ctl", GSG_KIND_CONTROL, 0x00u, 0u, 1u, 0u, 0u}, GSG_ACT_NONE, 0u},
    {{"b01", GSG_KIND_HANDLER, 0x01u, 0u, 1u, 0u, 0u}, GSG_ACT_NONE, 0u},
    {{"b02", GSG_KIND_HANDLER, 0x02u, 0u, 1u, 0u, 0u}, GSG_ACT_NONE, 0u},
    {{"b03", GSG_KIND_HANDLER, 0x03u, 2u, 1u, 0u, 0u}, GSG_ACT_NONE, 0u},
    {{"b01-nocb", GSG_KIND_HANDLER, 0x01u, 0u, 0u, 0u, 0u}, GSG_ACT_NONE, 0u},
    {{"b02-nocb", GSG_KIND_HANDLER, 0x02u, 0u, 0u, 0u, 0u}, GSG_ACT_NONE, 0u},
    {{"b03-nocb", GSG_KIND_HANDLER, 0x03u, 2u, 0u, 0u, 0u}, GSG_ACT_NONE, 0u},
    {{"b02-block", GSG_KIND_HANDLER, 0x02u, 0u, 1u, 0u, 5000u}, GSG_ACT_NONE, 0u},
    {{"rjump-al", GSG_KIND_RJUMP, 0x13u, 0u, 1u, 0x20u, 0u}, GSG_ACT_NONE, 0u},
    {{"rcall-al", GSG_KIND_RCALL, 0x14u, 0u, 1u, 0x20u, 0u}, GSG_ACT_NONE, 0u},
    /* two SIGNALs in a row, the first handler still running when the second is met */
    {{"two-b01", GSG_KIND_TWO, 0x01u, 0u, 1u, 0u, 0u}, GSG_ACT_NONE, 0u},
    {{"two-b02", GSG_KIND_TWO, 0x02u, 0u, 1u, 0u, 2000u}, GSG_ACT_NONE, 0u},
    /* the interrupt comes due while the CPU's interrupts are suspended */
    {{"mask-ctl", GSG_KIND_CONTROL, 0x00u, 0u, 1u, 0u, 0u}, GSG_ACT_NONE, GSG_F_MASKED},
    {{"mask-b01", GSG_KIND_HANDLER, 0x01u, 0u, 1u, 0u, 0u}, GSG_ACT_NONE, GSG_F_MASKED},
    {{"mask-b02", GSG_KIND_HANDLER, 0x02u, 0u, 1u, 0u, 0u}, GSG_ACT_NONE, GSG_F_MASKED},
    /* list calls inside the handler */
    {{"in-stall", GSG_KIND_HANDLER, 0x01u, 0u, 1u, 0u, 0u}, GSG_ACT_STALL, 0u},
    {{"in-enq", GSG_KIND_HANDLER, 0x01u, 0u, 1u, 0u, 0u}, GSG_ACT_ENQUEUE, 0u},
    {{"in-head", GSG_KIND_HANDLER, 0x01u, 0u, 1u, 0u, 0u}, GSG_ACT_ENQUEUE_HEAD, 0u},
    {{"in-deq", GSG_KIND_HANDLER, 0x01u, 0u, 1u, 0u, 0u}, GSG_ACT_DEQUEUE, 0u},
    {{"in-cont", GSG_KIND_HANDLER, 0x01u, 0u, 1u, 0u, 0u}, GSG_ACT_CONTINUE, 0u},
    {{"in-cont-b03", GSG_KIND_HANDLER, 0x03u, 2u, 1u, 0u, 0u}, GSG_ACT_CONTINUE, 0u},
    /* other END arguments */
    {{"b01-e2", GSG_KIND_HANDLER, 0x01u, 2u, 1u, 0u, 0u}, GSG_ACT_NONE, 0u},
    {{"b03-e0", GSG_KIND_HANDLER, 0x03u, 0u, 1u, 0u, 0u}, GSG_ACT_NONE, 0u},
    {{"b03-e1", GSG_KIND_HANDLER, 0x03u, 1u, 1u, 0u, 0u}, GSG_ACT_NONE, 0u},
    {{"b03-e3", GSG_KIND_HANDLER, 0x03u, 3u, 1u, 0u, 0u}, GSG_ACT_NONE, 0u},
    {{"b08", GSG_KIND_HANDLER, 0x08u, 0u, 1u, 0u, 0u}, GSG_ACT_NONE, 0u},
    /* a program compiled for SDK 2.00: for 0x01 the END argument becomes the list's state (uofw) */
    {{"old-ctl", GSG_KIND_CONTROL, 0x00u, 0u, 1u, 0u, 0u}, GSG_ACT_NONE, GSG_F_OLD},
    {{"old-b01", GSG_KIND_HANDLER, 0x01u, 0u, 1u, 0u, 0u}, GSG_ACT_NONE, GSG_F_OLD},
    {{"old-b02", GSG_KIND_HANDLER, 0x02u, 0u, 1u, 0u, 0u}, GSG_ACT_NONE, GSG_F_OLD},
    {{"old-b03", GSG_KIND_HANDLER, 0x03u, 2u, 1u, 0u, 0u}, GSG_ACT_NONE, GSG_F_OLD},
    {{"old-b01-nocb", GSG_KIND_HANDLER, 0x01u, 0u, 0u, 0u, 0u}, GSG_ACT_NONE, GSG_F_OLD},
    {{"old-b03-e0", GSG_KIND_HANDLER, 0x03u, 0u, 1u, 0u, 0u}, GSG_ACT_NONE, GSG_F_OLD},
    {{"old-b01-e1", GSG_KIND_HANDLER, 0x01u, 1u, 1u, 0u, 0u}, GSG_ACT_NONE, GSG_F_OLD},
    {{"old-b01-e2", GSG_KIND_HANDLER, 0x01u, 2u, 1u, 0u, 0u}, GSG_ACT_NONE, GSG_F_OLD},
    {{"old-b01-e3", GSG_KIND_HANDLER, 0x01u, 3u, 1u, 0u, 0u}, GSG_ACT_NONE, GSG_F_OLD},
    {{"old-b01-e4", GSG_KIND_HANDLER, 0x01u, 4u, 1u, 0u, 0u}, GSG_ACT_NONE, GSG_F_OLD},
    /* undefined behaviours: the GE stays busy until the reset */
    {{"b00", GSG_KIND_HANDLER, 0x00u, 0u, 1u, 0u, 0u}, GSG_ACT_NONE, 0u},
    {{"b04", GSG_KIND_HANDLER, 0x04u, 0u, 1u, 0u, 0u}, GSG_ACT_NONE, 0u},
};

/* PSPSDK has no stub for the 6.06 call, so the whole SysMemUserForUser block stands here. */
__asm__(
    ".include \"pspimport.s\"\n"
    "IMPORT_START \"SysMemUserForUser\", 0x40000000\n"
    "IMPORT_FUNC \"SysMemUserForUser\", 0x237DBD4F, sceKernelAllocPartitionMemory\n"
    "IMPORT_FUNC \"SysMemUserForUser\", 0xB6D61D02, sceKernelFreePartitionMemory\n"
    "IMPORT_FUNC \"SysMemUserForUser\", 0x9D9A5BA1, sceKernelGetBlockHeadAddr\n"
    "IMPORT_FUNC \"SysMemUserForUser\", 0xA291F107, sceKernelMaxFreeMemSize\n"
    "IMPORT_FUNC \"SysMemUserForUser\", 0xFC114573, sceKernelGetCompiledSdkVersion\n"
    "IMPORT_FUNC \"SysMemUserForUser\", 0x7591C7DB, sceKernelSetCompiledSdkVersion\n"
    "IMPORT_FUNC \"SysMemUserForUser\", 0x358CA1BB, sceKernelSetCompiledSdkVersion606\n"
    ".text\n");
extern int sceKernelSetCompiledSdkVersion606(int version);

static uint32_t s_gsg_second[8] __attribute__((aligned(64)));   /* the list a handler enqueues */
static const GsgMoreCell *s_gsg_now;
static volatile int s_gsg_cbid = -1;
/* The handler's call: its result, and the list and draw states right after it. */
static volatile uint32_t s_gsg_act[3];
#endif

static uint32_t s_gsg_list[GSG_LIST_WORDS] __attribute__((aligned(64)));
static uint32_t s_gsg_restore[8] __attribute__((aligned(64)));
static SceGeStack s_gsg_stacks[GSG_STACKS] __attribute__((aligned(64)));

/* What a handler saw on its first call, and its last call. */
enum {
    GSG_CALL_COUNT, GSG_CALL_ID, GSG_CALL_ARG, GSG_CALL_A2, GSG_CALL_STATE, GSG_CALL_MARK_IN,
    GSG_CALL_MARK_OUT, GSG_CALL_T_IN, GSG_CALL_T_OUT, GSG_CALL_LAST_ID, GSG_CALL_LAST_A2,
    GSG_CALL_LAST_T, GSG_CALL_WORDS
};
#define GSG_SIG 0u
#define GSG_FIN 1u
static volatile uint32_t s_gsg_calls[2][GSG_CALL_WORDS];
static volatile int s_gsg_qid = -1;
static volatile uint32_t s_gsg_t0;
static volatile uint32_t s_gsg_busy_us;

static void emit_ge_signal(int emulated, const char *case_id, const char *status,
                           uint32_t result, const uint32_t *out, size_t count) {
    emit_record_extended(emulated, GSG_TEST_ID, case_id, status, result, out, count);
}

static uint32_t gsg_cmd(uint32_t cmd, uint32_t payload) {
    return (cmd << 24) | (payload & 0x00ffffffu);
}

#if GSG_MORE
static void gsg_act(void) {
    int rc = -1;
    switch (s_gsg_now->action) {
    case GSG_ACT_STALL:
        rc = sceGeListUpdateStallAddr(s_gsg_qid, (void *)&s_gsg_list[GSG_LIST_WORDS]);
        break;
    case GSG_ACT_ENQUEUE:
        rc = sceGeListEnQueue((const void *)s_gsg_second, NULL, s_gsg_cbid, NULL);
        break;
    case GSG_ACT_ENQUEUE_HEAD:
        rc = sceGeListEnQueueHead((const void *)s_gsg_second, NULL, s_gsg_cbid, NULL);
        break;
    case GSG_ACT_DEQUEUE:
        rc = sceGeListDeQueue(s_gsg_qid);
        break;
    case GSG_ACT_CONTINUE:
        rc = sceGeContinue();
        break;
    default:
        break;
    }
    s_gsg_act[0] = (uint32_t)rc;
    s_gsg_act[1] = (uint32_t)sceGeListSync(s_gsg_qid, 1);
    s_gsg_act[2] = (uint32_t)sceGeDrawSync(1);
}
#endif

/* Runs in the GE interrupt. The third argument register is recorded as the handlers receive it
 * (uofw passes the list address there for an SDK version above 0x02000010). */
static void gsg_note(uint32_t which, int id, void *arg, void *a2) {
    volatile uint32_t *r = s_gsg_calls[which];
    const uint32_t t_in = (uint32_t)sceKernelGetSystemTimeLow();
    const uint32_t n = r[GSG_CALL_COUNT];
    r[GSG_CALL_COUNT] = n + 1u;
    r[GSG_CALL_LAST_ID] = (uint32_t)id;
    r[GSG_CALL_LAST_A2] = (uint32_t)(uintptr_t)a2;
    r[GSG_CALL_LAST_T] = t_in - s_gsg_t0;
    if (n != 0u) return;
    r[GSG_CALL_ID] = (uint32_t)id;
    r[GSG_CALL_ARG] = (uint32_t)(uintptr_t)arg;
    r[GSG_CALL_A2] = (uint32_t)(uintptr_t)a2;
    r[GSG_CALL_STATE] = (uint32_t)sceGeListSync(s_gsg_qid, 1);
    r[GSG_CALL_MARK_IN] = sceGeGetCmd((int)GSG_REG_A);
    r[GSG_CALL_T_IN] = t_in - s_gsg_t0;
#if GSG_MORE
    if (which == GSG_SIG) gsg_act();
#endif
    if (which == GSG_SIG && s_gsg_busy_us != 0u) {
        /* Hold the handler for busy_us; the cap only bounds a system timer that stops. */
        for (uint32_t k = 0; k < GSG_BUSY_SPIN_CAP; k++) {
            if ((uint32_t)sceKernelGetSystemTimeLow() - t_in >= s_gsg_busy_us) break;
        }
    }
    r[GSG_CALL_MARK_OUT] = sceGeGetCmd((int)GSG_REG_A);
    r[GSG_CALL_T_OUT] = (uint32_t)sceKernelGetSystemTimeLow() - s_gsg_t0;
}

static void gsg_signal_cb(int id, void *arg, void *a2) { gsg_note(GSG_SIG, id, arg, a2); }
static void gsg_finish_cb(int id, void *arg, void *a2) { gsg_note(GSG_FIN, id, arg, a2); }

static void gsg_read_markers(uint32_t *out) {
    for (uint32_t r = 0; r < GSG_REGS; r++) {
        out[r] = sceGeGetCmd((int)(GSG_REG_FIRST + r));
    }
}

/* Build one cell's list in s_gsg_list and refill the call stacks. Every stack slot's saved list
 * address names the bad-return sublist, so a RET that restores a slot the matching RCALL did not
 * fill ends there with its own marker instead of at address 0. */
static void gsg_build(const GsgCell *cell, uint32_t c) {
    uint32_t *w = s_gsg_list;
    for (uint32_t k = 0; k < GSG_LIST_WORDS; k++) w[k] = gsg_cmd(GSG_CMD_NOP, 0u);
    for (uint32_t r = 0; r < GSG_REGS; r++) w[r] = gsg_cmd(GSG_REG_FIRST + r, GSG_PRE | c);
    w[GSG_BADRET_WORD] = gsg_cmd(GSG_REG_FIRST, GSG_MARK_BADRET | c);
    w[GSG_BADRET_WORD + 1u] = gsg_cmd(GSG_CMD_FINISH, GSG_FINISH_ID);
    w[GSG_BADRET_WORD + 2u] = gsg_cmd(GSG_CMD_END, 0u);
    for (uint32_t s = 0; s < GSG_STACKS; s++) {
        for (uint32_t k = 0; k < 8u; k++) s_gsg_stacks[s].stack[k] = 0u;
        s_gsg_stacks[s].stack[1] = (uint32_t)(uintptr_t)&s_gsg_list[GSG_BADRET_WORD];
    }
    if (cell->kind == GSG_KIND_CONTROL) {
        w[4] = gsg_cmd(GSG_CMD_FINISH, GSG_FINISH_ID);
        w[5] = gsg_cmd(GSG_CMD_END, 0u);
        return;
    }
    w[4] = gsg_cmd(GSG_REG_A, GSG_MARK_A | c);
    if (cell->kind == GSG_KIND_HANDLER) {
        w[5] = gsg_cmd(GSG_CMD_SIGNAL, ((uint32_t)cell->behaviour << 16) | GSG_SIGNAL_ID);
        w[6] = gsg_cmd(GSG_CMD_END, cell->end_arg);
        w[7] = gsg_cmd(GSG_REG_A, GSG_MARK_B | c);
        w[8] = gsg_cmd(GSG_CMD_FINISH, GSG_FINISH_ID);
        w[9] = gsg_cmd(GSG_CMD_END, 0u);
        return;
    }
#if GSG_MORE
    if (cell->kind == GSG_KIND_TWO) {
        w[5] = gsg_cmd(GSG_CMD_SIGNAL, ((uint32_t)cell->behaviour << 16) | GSG_SIGNAL_ID);
        w[6] = gsg_cmd(GSG_CMD_END, cell->end_arg);
        w[7] = gsg_cmd(GSG_REG_A, GSG_MARK_B | c);
        w[8] = gsg_cmd(GSG_CMD_SIGNAL, ((uint32_t)cell->behaviour << 16) | (GSG_SIGNAL_ID + 1u));
        w[9] = gsg_cmd(GSG_CMD_END, cell->end_arg);
        w[10] = gsg_cmd(GSG_REG_A, GSG_MARK_NEXT | c);
        w[11] = gsg_cmd(GSG_CMD_FINISH, GSG_FINISH_ID);
        w[12] = gsg_cmd(GSG_CMD_END, 0u);
        return;
    }
#endif
    /* Jump family: offset high 16 bits in the SIGNAL, low 16 in the END. */
    w[5] = gsg_cmd(GSG_CMD_SIGNAL, ((uint32_t)cell->behaviour << 16) | ((uint32_t)cell->offset >> 16));
    w[6] = gsg_cmd(GSG_CMD_END, (uint32_t)cell->offset & 0xffffu);
    w[7] = gsg_cmd(GSG_REG_FIRST, GSG_MARK_AFTER | c);
    w[8] = gsg_cmd(GSG_CMD_FINISH, GSG_FINISH_ID);
    w[9] = gsg_cmd(GSG_CMD_END, 0u);
    w[12] = gsg_cmd(GSG_REG_FIRST + 3u, GSG_MARK_PREV | c);
    w[13] = gsg_cmd(GSG_REG_FIRST + 2u, GSG_MARK_EXACT | c);
    w[14] = gsg_cmd(GSG_REG_A, GSG_MARK_NEXT | c);
    if (cell->kind == GSG_KIND_RJUMP) {
        w[15] = gsg_cmd(GSG_CMD_FINISH, GSG_FINISH_ID);
        w[16] = gsg_cmd(GSG_CMD_END, 0u);
    } else {
        w[15] = gsg_cmd(GSG_CMD_SIGNAL, GSG_BEH_RET << 16);
        w[16] = gsg_cmd(GSG_CMD_END, 0u);
        w[17] = gsg_cmd(GSG_CMD_FINISH, GSG_FINISH_ID);
        w[18] = gsg_cmd(GSG_CMD_END, 0u);
    }
}

/* 100 polls of sceGeListSync(qid, 1), 1 ms apart, run-length encoded: out[0] the run count
 * (it may exceed GSG_RUNS), out[1..12] up to six (state, polls) pairs, out[13] elapsed us.
 * Returns the last state. */
#define GSG_SEQ_WORDS (2u + 2u * GSG_RUNS)
static int gsg_poll(int qid, uint32_t *out) {
    uint32_t runs = 0u;
    int prev = 0;
    for (uint32_t k = 0; k < 2u * GSG_RUNS; k++) out[1u + k] = (k & 1u) ? 0u : 0xffffffffu;
    const uint32_t start = (uint32_t)sceKernelGetSystemTimeLow();
    for (uint32_t i = 0; i < GSG_POLLS; i++) {
        const int s = qid >= 0 ? sceGeListSync(qid, 1) : qid;
        if (i == 0u || s != prev) {
            if (runs < GSG_RUNS) out[1u + 2u * runs] = (uint32_t)s;
            runs++;
            prev = s;
        }
        if (runs <= GSG_RUNS) out[2u * runs]++;
        sceKernelDelayThread(GSG_POLL_US);
    }
    out[0] = runs;
    out[1u + 2u * GSG_RUNS] = (uint32_t)sceKernelGetSystemTimeLow() - start;
    return prev;
}

static volatile int s_gsg_continue_rc;
static volatile int s_gsg_continue_returned;

static int gsg_continue_thread(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    s_gsg_continue_rc = sceGeContinue();
    s_gsg_continue_returned = 1;
    return 0;
}

/* sceGeContinue in a helper thread, waited for with a deadline. Outputs: result, returned,
 * wait result. */
static void gsg_continue(uint32_t *out) {
    s_gsg_continue_rc = 0;
    s_gsg_continue_returned = 0;
    const SceUID th = sceKernelCreateThread("gsg_cont", gsg_continue_thread, GSG_HELPER_PRIORITY,
                                            GSG_HELPER_STACK, PSP_THREAD_ATTR_USER, NULL);
    int wait_rc = (int)th;
    if (th >= 0) {
        const int start_rc = sceKernelStartThread(th, 0, NULL);
        SceUInt timeout = GSG_CONTINUE_TIMEOUT_US;
        wait_rc = start_rc < 0 ? start_rc : sceKernelWaitThreadEnd(th, &timeout);
        (void)(wait_rc >= 0 ? sceKernelDeleteThread(th) : sceKernelTerminateDeleteThread(th));
    }
    out[0] = (uint32_t)s_gsg_continue_rc;
    out[1] = (uint32_t)s_gsg_continue_returned;
    out[2] = (uint32_t)wait_rc;
}

/* One cell: three records.
 * -cb  (24): enqueue qid, callback id used, stall update result, the SIGNAL and END words
 *      (0 for the control), the signal handler's 12 words (count, first id, arg, a2, list
 *      state, marker 0x55 on entry and on return, entry and return us after the stall release,
 *      last id, last a2, last us) and the finish handler's first 7 (count, id, arg, a2, list
 *      state, marker 0x55, us).
 * -run (19): the first 100 ms of list states (GSG_SEQ_WORDS), the four markers after it and
 *      sceGeDrawSync(1).
 * -end (27): continue issued, its result, returned and wait result, the second 100 ms of list
 *      states, the final list and draw states, reset issued, the sceGeBreak(1) result and the
 *      draw state after its bounded wait, and the four markers at the end. */
#define GSG_CB_WORDS 24u
#define GSG_RUN_WORDS (GSG_SEQ_WORDS + GSG_REGS + 1u)
#define GSG_END_WORDS (4u + GSG_SEQ_WORDS + 5u + GSG_REGS)
/* 296 only: -act (16): the handler's call, its result, sceGeListSync(qid, 1) and sceGeDrawSync(1) after it; the
 *      finish handler's last id, a2 and us; the state of the list the handler enqueued; for a masked cell us at
 *      the resume, the signal and finish counts before it and right after it, us after it; the compiled SDK
 *      version of the cell, the result of setting it, and the version afterwards. */
#define GSG_ACT_WORDS 16u
static void gsg_cell(int emulated, uint32_t index, int cbid_handlers, int cbid_null) {
    const GsgCell *cell = GSG_CELL_AT(index);
    const uint32_t c = index + 1u;
    char case_id[48];
    probe_step(emulated, GSG_CASE, cell->name);
    gsg_build(cell, c);
    for (uint32_t w = 0; w < 2u; w++) {
        for (uint32_t k = 0; k < GSG_CALL_WORDS; k++) s_gsg_calls[w][k] = 0u;
    }
    s_gsg_busy_us = cell->busy_us;
    s_gsg_qid = -1;
#if GSG_MORE
    uint32_t act[GSG_ACT_WORDS];
    const GsgMoreCell *more = &s_gsg_more[index];
    memset(act, 0, sizeof(act));
    s_gsg_now = more;
    s_gsg_cbid = cbid_handlers;
    for (uint32_t k = 0; k < 3u; k++) s_gsg_act[k] = 0xffffffffu;
    s_gsg_second[0] = gsg_cmd(GSG_REG_FIRST + 3u, GSG_MARK_PREV | c);
    s_gsg_second[1] = gsg_cmd(GSG_CMD_FINISH, GSG_SECOND_ID);
    s_gsg_second[2] = gsg_cmd(GSG_CMD_END, 0u);
    s_gsg_second[3] = gsg_cmd(GSG_CMD_NOP, 0u);
    const int sdk = sceKernelGetCompiledSdkVersion();
    if ((more->flags & GSG_F_OLD) != 0u) act[14] = (uint32_t)sceKernelSetCompiledSdkVersion(GSG_OLD_SDK);
    act[13] = (uint32_t)sceKernelGetCompiledSdkVersion();
#endif
    sceKernelDcacheWritebackAll();
    PspGeListArgs args;
    memset(&args, 0, sizeof(args));
    args.size = sizeof(args);
    args.numStacks = GSG_STACKS;
    args.stacks = s_gsg_stacks;
    const int jump = cell->kind == GSG_KIND_RJUMP || cell->kind == GSG_KIND_RCALL;
    const int cbid = cell->handlers ? cbid_handlers : cbid_null;
    void *const list = (void *)s_gsg_list;
    const int qid = sceGeListEnQueue(list, list, cbid, jump ? &args : NULL);
    int stall_rc = qid;
    if (qid >= 0) {
        s_gsg_qid = qid;
        s_gsg_t0 = (uint32_t)sceKernelGetSystemTimeLow();
#if GSG_MORE
        if ((more->flags & GSG_F_MASKED) != 0u) {
            const unsigned int intr = sceKernelCpuSuspendIntr();
            stall_rc = sceGeListUpdateStallAddr(qid, (void *)&s_gsg_list[GSG_LIST_WORDS]);
            for (uint32_t k = 0; k < GSG_BUSY_SPIN_CAP; k++) {
                if ((uint32_t)sceKernelGetSystemTimeLow() - s_gsg_t0 >= GSG_MASKED_US) break;
            }
            act[8] = s_gsg_calls[GSG_SIG][GSG_CALL_COUNT];
            act[9] = s_gsg_calls[GSG_FIN][GSG_CALL_COUNT];
            act[7] = (uint32_t)sceKernelGetSystemTimeLow() - s_gsg_t0;
            sceKernelCpuResumeIntr(intr);
            act[10] = s_gsg_calls[GSG_SIG][GSG_CALL_COUNT];
            act[11] = s_gsg_calls[GSG_FIN][GSG_CALL_COUNT];
            act[12] = (uint32_t)sceKernelGetSystemTimeLow() - s_gsg_t0;
        } else if (more->action == GSG_ACT_STALL) {
            /* Only to the word after the SIGNAL's END: the handler moves the stall on. */
            stall_rc = sceGeListUpdateStallAddr(qid, (void *)&s_gsg_list[7]);
        } else
#endif
        stall_rc = sceGeListUpdateStallAddr(qid, (void *)&s_gsg_list[GSG_LIST_WORDS]);
    }

    uint32_t run[GSG_RUN_WORDS];
    const int last1 = gsg_poll(qid, run);
    gsg_read_markers(&run[GSG_SEQ_WORDS]);
    const int draw1 = sceGeDrawSync(1);
    run[GSG_SEQ_WORDS + GSG_REGS] = (uint32_t)draw1;

    uint32_t end[GSG_END_WORDS];
    memset(end, 0, sizeof(end));
    /* Continue is decided from this list only: it still reads queued, drawing, stalled or
       paused (PSPSDK PspGeListState 1-4). sceGeDrawSync is recorded but not used here: in the
       XMB context the VSH queues its own lists every frame. */
    if (qid >= 0 && last1 >= 1 && last1 <= 4) {
        probe_step(emulated, GSG_CASE, "continue");
        end[0] = 1u;
        gsg_continue(&end[1]);
        (void)gsg_poll(qid, &end[4]);
    }
    uint32_t *tail = &end[4u + GSG_SEQ_WORDS];
    /* A bounded wait (GSG_IDLE_WAIT_US) for global idle before the reset decision, so a VSH
       list that is drawing at the moment of one sample does not trigger a sceGeBreak(1). */
    GeIdleWait w = ge_wait_idle(-1, GSG_IDLE_WAIT_US);
    tail[0] = (uint32_t)(qid >= 0 ? sceGeListSync(qid, 1) : qid);
    tail[1] = (uint32_t)w.draw_state;
    const int final_list = (int)tail[0];
    const int timed_out = !w.idle || (qid >= 0 && final_list >= 1 && final_list <= 4);
    if (timed_out) {
        probe_step(emulated, GSG_CASE, "reset");
        tail[2] = 1u;
        tail[3] = (uint32_t)ge_reset_queues(&w);
    }
    tail[4] = (uint32_t)sceGeDrawSync(1);
    gsg_read_markers(&tail[5]);

    /* The handler words are read after the GE is idle or reset, so no handler is running. */
    uint32_t cb[GSG_CB_WORDS];
    cb[0] = (uint32_t)qid;
    cb[1] = (uint32_t)cbid;
    cb[2] = (uint32_t)stall_rc;
    cb[3] = cell->kind == GSG_KIND_CONTROL ? 0u : s_gsg_list[5];
    cb[4] = cell->kind == GSG_KIND_CONTROL ? 0u : s_gsg_list[6];
    for (uint32_t k = 0; k < GSG_CALL_WORDS; k++) cb[5u + k] = s_gsg_calls[GSG_SIG][k];
    for (uint32_t k = 0; k < 7u; k++) {
        static const uint8_t fin[7] = {GSG_CALL_COUNT, GSG_CALL_ID, GSG_CALL_ARG, GSG_CALL_A2,
                                       GSG_CALL_STATE, GSG_CALL_MARK_IN, GSG_CALL_T_IN};
        cb[5u + GSG_CALL_WORDS + k] = s_gsg_calls[GSG_FIN][fin[k]];
    }
    const char *status = qid < 0 ? "SKIP" : "PASS";
#if GSG_MORE
    if ((more->flags & GSG_F_OLD) != 0u) (void)sceKernelSetCompiledSdkVersion606(sdk);
    act[0] = s_gsg_act[0];
    act[1] = s_gsg_act[1];
    act[2] = s_gsg_act[2];
    act[3] = s_gsg_calls[GSG_FIN][GSG_CALL_LAST_ID];
    act[4] = s_gsg_calls[GSG_FIN][GSG_CALL_LAST_A2];
    act[5] = s_gsg_calls[GSG_FIN][GSG_CALL_LAST_T];
    const int queued = more->action == GSG_ACT_ENQUEUE || more->action == GSG_ACT_ENQUEUE_HEAD;
    act[6] = queued && (int)act[0] >= 0 ? (uint32_t)sceGeListSync((int)act[0], 1) : 0xffffffffu;
    act[15] = (uint32_t)sceKernelGetCompiledSdkVersion();
#endif
    snprintf(case_id, sizeof(case_id), "gsg-%s-cb", cell->name);
    emit_ge_signal(emulated, case_id, status, cb[5], cb, GSG_CB_WORDS);
    snprintf(case_id, sizeof(case_id), "gsg-%s-run", cell->name);
    emit_ge_signal(emulated, case_id, status, (uint32_t)draw1, run, GSG_RUN_WORDS);
    snprintf(case_id, sizeof(case_id), "gsg-%s-end", cell->name);
#if GSG_MORE   /* the reset is the cell's measured outcome: end[20] */
    emit_ge_signal(emulated, case_id, status, tail[4], end, GSG_END_WORDS);
    snprintf(case_id, sizeof(case_id), "gsg-%s-act", cell->name);
    emit_ge_signal(emulated, case_id, status, act[0], act, GSG_ACT_WORDS);
#else
    emit_ge_signal(emulated, case_id, qid < 0 ? "SKIP" : timed_out ? "TIMEOUT" : "PASS",
                   tail[4], end, GSG_END_WORDS);
#endif
}

static void run_ge_signal(int emulated) {
    uint32_t out[12];
    uint32_t orig[GSG_REGS];

    probe_step(emulated, GSG_CASE, "setup");
    gsg_read_markers(orig);
    PspGeCallbackData cb;
    memset(&cb, 0, sizeof(cb));
    /* The handlers take the third argument register as well; the cast goes through a generic
       function type, as PspGeCallback declares two. */
    cb.signal_func = (PspGeCallback)(void (*)(void))gsg_signal_cb;
    cb.signal_arg = (void *)(uintptr_t)GSG_SIGNAL_ARG;
    cb.finish_func = (PspGeCallback)(void (*)(void))gsg_finish_cb;
    cb.finish_arg = (void *)(uintptr_t)GSG_FINISH_ARG;
    const int cbid_handlers = sceGeSetCallback(&cb);
    PspGeCallbackData none;
    memset(&none, 0, sizeof(none));
    const int cbid_null_rc = sceGeSetCallback(&none);
    /* A refused NULL registration leaves the no-handler cells with no callback id at all. */
    const int cbid_null = cbid_null_rc >= 0 ? cbid_null_rc : -1;
    out[0] = (uint32_t)sceKernelGetCompiledSdkVersion();
    out[1] = (uint32_t)cbid_handlers;
    out[2] = (uint32_t)cbid_null_rc;
    for (uint32_t r = 0; r < GSG_REGS; r++) out[3u + r] = orig[r];
    /* 296 adds the addresses of the list and of the one a handler enqueues, for the third argument. */
#if GSG_MORE
    out[3u + GSG_REGS] = (uint32_t)(uintptr_t)s_gsg_list;
    out[4u + GSG_REGS] = (uint32_t)(uintptr_t)s_gsg_second;
#endif
    emit_ge_signal(emulated, "gsg-setup", cbid_handlers >= 0 ? "PASS" : "SKIP",
                   (uint32_t)cbid_handlers, out, 3u + GSG_REGS + 2u * GSG_MORE);

    for (uint32_t i = 0; i < GSG_CELLS; i++) {
        gsg_cell(emulated, i, cbid_handlers, cbid_null);
    }

    /* Restore the four marker commands, leave the GE idle and unregister both ids. */
    probe_step(emulated, GSG_CASE, "teardown");
    for (uint32_t r = 0; r < GSG_REGS; r++) {
        s_gsg_restore[r] = gsg_cmd(GSG_REG_FIRST + r, orig[r]);
    }
    s_gsg_restore[4] = gsg_cmd(GSG_CMD_FINISH, 0u);
    s_gsg_restore[5] = gsg_cmd(GSG_CMD_END, 0u);
    s_gsg_restore[6] = gsg_cmd(GSG_CMD_NOP, 0u);
    s_gsg_restore[7] = gsg_cmd(GSG_CMD_NOP, 0u);
    sceKernelDcacheWritebackAll();
    s_gsg_qid = -1;
    const int qid = sceGeListEnQueue((const void *)s_gsg_restore, NULL, -1, NULL);
    GeIdleWait w = ge_wait_idle(qid, qid >= 0 ? GE_IDLE_DEADLINE_US : 0u);
    uint32_t reset_issued = 0u;
    int reset_rc = 0;
    if (!w.idle) {
        reset_issued = 1u;
        reset_rc = ge_reset_queues(&w);
    }
    out[0] = (uint32_t)qid;
    out[1] = (uint32_t)w.list_state;
    out[2] = (uint32_t)w.draw_state;
    out[3] = reset_issued;
    out[4] = (uint32_t)reset_rc;
    /* Unconditional, so every path unregisters: a refused registration's negative id is
       refused again here and its result recorded. */
    const int unset_handlers = sceGeUnsetCallback(cbid_handlers);
    const int unset_null = sceGeUnsetCallback(cbid_null_rc);
    out[5] = (uint32_t)unset_handlers;
    out[6] = (uint32_t)unset_null;
    out[7] = (uint32_t)sceGeDrawSync(1);
    gsg_read_markers(&out[8]);
    emit_ge_signal(emulated, "gsg-teardown", w.idle ? "PASS" : "TIMEOUT", (uint32_t)reset_rc,
                   out, 12u);

    uint32_t done = 1u + (3u + GSG_MORE) * GSG_CELLS + 1u;  /* the records above */
    emit_record_extended(emulated, GSG_TEST_ID, GSG_CASE "-done", "PASS", 0, &done, 1);
}
#endif /* PSP_ORACLE_CASE_GE_SIGNAL */

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_SYSCLOCK_NULL
/* sceKernelSysClock2USec (the pointer form) and sceKernelSysClock2USecWide: whole seconds and remaining
   microseconds for clocks with bit 32 or bit 63 set or all bits set, outputs that alias the input clock words,
   and one NULL output at a time. The valid-pointer cells run first. Each NULL cell writes a step marker before
   its call, so a call that does not return is named by the last step in the log. Every output is preset to
   0xA5A5A5A5, so a word the call leaves untouched shows. Each record: result = the call's return value;
   out0/out1 = the input clock low/high words; out2/out3 = the seconds and microseconds outputs after the call
   (0 in the slot a NULL cell passes as NULL; for ptr-alias, the two clock words after the call). */
#define SCN_TEST "PSP-KERNEL-SYSCLOCK-001"
#define SCN_FILL 0xA5A5A5A5u

static void scn_emit(int emulated, const char *cell, int rc, uint32_t lo, uint32_t hi, uint32_t a, uint32_t b) {
    const uint32_t out[4] = {lo, hi, a, b};
    emit_record_extended(emulated, SCN_TEST, cell, "PASS", (uint32_t)rc, out, 4);
}

static void scn_ptr(int emulated, const char *cell, uint32_t lo, uint32_t hi) {
    SceKernelSysClock clock;
    clock.low = lo;
    clock.hi = hi;
    unsigned int sec = SCN_FILL, usec = SCN_FILL;
    const int rc = sceKernelSysClock2USec(&clock, &sec, &usec);
    scn_emit(emulated, cell, rc, lo, hi, sec, usec);
}

static void scn_wide(int emulated, const char *cell, uint32_t lo, uint32_t hi) {
    const SceInt64 clock = (SceInt64)(((uint64_t)hi << 32) | lo);
    unsigned int sec = SCN_FILL, usec = SCN_FILL;
    const int rc = sceKernelSysClock2USecWide(clock, &sec, &usec);
    scn_emit(emulated, cell, rc, lo, hi, sec, usec);
}

static void run_sysclock_null(int emulated) {
    scn_ptr(emulated, "ptr-1234567890", 1234567890u, 0u);
    scn_ptr(emulated, "ptr-2pow32", 0u, 1u);
    scn_ptr(emulated, "ptr-hibit", 1u, 0x80000000u);
    scn_ptr(emulated, "ptr-allones", 0xffffffffu, 0xffffffffu);
    scn_wide(emulated, "wide-2pow32", 0u, 1u);
    scn_wide(emulated, "wide-hibit", 1u, 0x80000000u);
    scn_wide(emulated, "wide-allones", 0xffffffffu, 0xffffffffu);

    {   /* the outputs are the input clock's own words: seconds into low, microseconds into hi */
        SceKernelSysClock clock;
        clock.low = 1234567890u;
        clock.hi = 0u;
        const int rc = sceKernelSysClock2USec(&clock, (unsigned int *)&clock.low, (unsigned int *)&clock.hi);
        scn_emit(emulated, "ptr-alias", rc, 1234567890u, 0u, clock.low, clock.hi);
    }

    {
        SceKernelSysClock clock;
        clock.low = 1234567890u;
        clock.hi = 0u;
        unsigned int sec = SCN_FILL;
        probe_step(emulated, "sysclock-null", "ptr-null-usec");
        const int rc = sceKernelSysClock2USec(&clock, &sec, NULL);
        scn_emit(emulated, "ptr-null-usec", rc, clock.low, clock.hi, sec, 0u);
    }
    {
        SceKernelSysClock clock;
        clock.low = 1234567890u;
        clock.hi = 0u;
        unsigned int usec = SCN_FILL;
        probe_step(emulated, "sysclock-null", "ptr-null-sec");
        const int rc = sceKernelSysClock2USec(&clock, NULL, &usec);
        scn_emit(emulated, "ptr-null-sec", rc, clock.low, clock.hi, 0u, usec);
    }
    {
        unsigned int sec = SCN_FILL;
        probe_step(emulated, "sysclock-null", "wide-null-usec");
        const int rc = sceKernelSysClock2USecWide((SceInt64)1234567890, &sec, NULL);
        scn_emit(emulated, "wide-null-usec", rc, 1234567890u, 0u, sec, 0u);
    }
    {
        unsigned int usec = SCN_FILL;
        probe_step(emulated, "sysclock-null", "wide-null-sec");
        const int rc = sceKernelSysClock2USecWide((SceInt64)1234567890, NULL, &usec);
        scn_emit(emulated, "wide-null-sec", rc, 1234567890u, 0u, 0u, usec);
    }

    uint32_t done = 12;
    emit_record_extended(emulated, SCN_TEST, "sysclock-null-done", "PASS", 0, &done, 1);
}
#endif /* PSP_ORACLE_CASE_SYSCLOCK_NULL */

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_SYSCLOCK_MORE || PSP_ORACLE_CASE == PSP_ORACLE_CASE_SYSCLOCK_RISK
/* #3429 follow-up (#3472's review): sceKernelSysClock2USec (pointer form) and sceKernelSysClock2USecWide
   with one NULL output over more clocks. sysclock-more (214): a NULL seconds output with clocks below 2^32
   (0, 1, 999999, 1000000, 4294967295) and a NULL microseconds output with those and 2^32, bit 63 set and all
   ones. sysclock-risk (237), each call after a step marker, in this order: a NULL seconds output with clocks
   of 2^32, bit 63 set and all ones; both outputs NULL; then a NULL clock pointer, last.

   WARNING: sysclock-risk HANGS THE PSP. On a PSP-3000 (boot 292, #3429) its seventh call, ptr-both-null
   (sceKernelSysClock2USec(&clock, NULL, NULL)), never returned and the console had to be reset. The six
   cells before it are measured; wide-both-null and ptr-null-clock after it have never run. Do not run it
   again for a result #3429 already has, and never as part of a group. The Makefile refuses to build it
   without SYSCLOCK_RISK_HANGS_PSP=1, and the campaign runner and the oracle matrix refuse to schedule it.

   The measured runs were built from commit fac96bf41, where these were cases 196 and 197.
   Each record: result = the call's return; out0/out1 = the clock's low/high words (0/0 for the NULL clock);
   out2/out3 = the seconds and microseconds outputs after the call, preset to 0xA5A5A5A5, and 0 in a slot
   passed as NULL. */
#define SCM_FILL 0xA5A5A5A5u
struct scm_cell {
    const char *name;
    uint32_t lo, hi;
    uint8_t wide, null_sec, null_usec, null_clock;
};

static void scm_run(int emulated, const struct scm_cell *c, int stepped)
{
    unsigned int sec = SCM_FILL, usec = SCM_FILL;
    int rc;
    if (stepped) {
        probe_step(emulated, "sysclock", c->name);
    }
    if (c->wide) {
        const SceInt64 clock = (SceInt64)(((uint64_t)c->hi << 32) | c->lo);
        rc = sceKernelSysClock2USecWide(clock, c->null_sec ? NULL : &sec, c->null_usec ? NULL : &usec);
    } else {
        SceKernelSysClock clock;
        clock.low = c->lo;
        clock.hi = c->hi;
        rc = sceKernelSysClock2USec(c->null_clock ? NULL : &clock, c->null_sec ? NULL : &sec,
                                    c->null_usec ? NULL : &usec);
    }
    const uint32_t out[4] = {c->null_clock ? 0u : c->lo, c->null_clock ? 0u : c->hi,
                             c->null_sec ? 0u : sec, c->null_usec ? 0u : usec};
    emit_record_extended(emulated, "PSP-KERNEL-SYSCLOCK-002", c->name, "PASS", (uint32_t)rc, out, 4);
}

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_SYSCLOCK_MORE
static const struct scm_cell scm_cells[] = {
    {"ptr-nsec-0", 0u, 0u, 0, 1, 0, 0},
    {"ptr-nsec-1", 1u, 0u, 0, 1, 0, 0},
    {"ptr-nsec-999999", 999999u, 0u, 0, 1, 0, 0},
    {"ptr-nsec-1000000", 1000000u, 0u, 0, 1, 0, 0},
    {"ptr-nsec-ffffffff", 0xffffffffu, 0u, 0, 1, 0, 0},
    {"wide-nsec-0", 0u, 0u, 1, 1, 0, 0},
    {"wide-nsec-1", 1u, 0u, 1, 1, 0, 0},
    {"wide-nsec-999999", 999999u, 0u, 1, 1, 0, 0},
    {"wide-nsec-1000000", 1000000u, 0u, 1, 1, 0, 0},
    {"wide-nsec-ffffffff", 0xffffffffu, 0u, 1, 1, 0, 0},
    {"ptr-nusec-0", 0u, 0u, 0, 0, 1, 0},
    {"ptr-nusec-1", 1u, 0u, 0, 0, 1, 0},
    {"ptr-nusec-999999", 999999u, 0u, 0, 0, 1, 0},
    {"ptr-nusec-1000000", 1000000u, 0u, 0, 0, 1, 0},
    {"ptr-nusec-ffffffff", 0xffffffffu, 0u, 0, 0, 1, 0},
    {"ptr-nusec-2pow32", 0u, 1u, 0, 0, 1, 0},
    {"ptr-nusec-hibit", 1u, 0x80000000u, 0, 0, 1, 0},
    {"ptr-nusec-allones", 0xffffffffu, 0xffffffffu, 0, 0, 1, 0},
    {"wide-nusec-0", 0u, 0u, 1, 0, 1, 0},
    {"wide-nusec-1", 1u, 0u, 1, 0, 1, 0},
    {"wide-nusec-999999", 999999u, 0u, 1, 0, 1, 0},
    {"wide-nusec-1000000", 1000000u, 0u, 1, 0, 1, 0},
    {"wide-nusec-ffffffff", 0xffffffffu, 0u, 1, 0, 1, 0},
    {"wide-nusec-2pow32", 0u, 1u, 1, 0, 1, 0},
    {"wide-nusec-hibit", 1u, 0x80000000u, 1, 0, 1, 0},
    {"wide-nusec-allones", 0xffffffffu, 0xffffffffu, 1, 0, 1, 0},
};
#define SCM_DONE "sysclock-more-done"
#define SCM_STEPPED 0
#else
static const struct scm_cell scm_cells[] = {
    {"ptr-nsec-2pow32", 0u, 1u, 0, 1, 0, 0},
    {"wide-nsec-2pow32", 0u, 1u, 1, 1, 0, 0},
    {"ptr-nsec-hibit", 1u, 0x80000000u, 0, 1, 0, 0},
    {"wide-nsec-hibit", 1u, 0x80000000u, 1, 1, 0, 0},
    {"ptr-nsec-allones", 0xffffffffu, 0xffffffffu, 0, 1, 0, 0},
    {"wide-nsec-allones", 0xffffffffu, 0xffffffffu, 1, 1, 0, 0},
    {"ptr-both-null", 1234567890u, 0u, 0, 1, 1, 0},
    {"wide-both-null", 1234567890u, 0u, 1, 1, 1, 0},
    {"ptr-null-clock", 0u, 0u, 0, 0, 0, 1},
};
#define SCM_DONE "sysclock-risk-done"
#define SCM_STEPPED 1
#endif

static void run_sysclock_more(int emulated)
{
    const uint32_t n = (uint32_t)(sizeof(scm_cells) / sizeof(scm_cells[0]));
    for (uint32_t i = 0; i < n; i++) {
        scm_run(emulated, &scm_cells[i], SCM_STEPPED);
    }
    emit_record_extended(emulated, "PSP-KERNEL-SYSCLOCK-002", SCM_DONE, "PASS", 0, &n, 1);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_MS_FREE
/* #3363: what the Memory Stick reports for its size and free space. devctl 0x02425818 (the call
   sceUtility and games use) on ms0: and fatms0:, each record: result = the devctl return; out0..out4 =
   the five words it fills (maxClusters, freeClusters, maxSectors, sectorSize, sectorCount), preset to
   0xA5A5A5A5; out5/out6 = free bytes low/high and out7/out8 = total bytes low/high, from clusters times
   sectorSize times sectorCount. Then devctl 0x02025806 (stick inserted) on mscmhc0:, one output word.
   Read-only: nothing is written to the stick. The measured run was built from commit fac96bf41, where this
   was case 198. */
static void msf_cell(int emulated, const char *name, const char *dev)
{
    uint32_t info[5];
    for (uint32_t i = 0; i < 5u; i++) {
        info[i] = 0xA5A5A5A5u;
    }
    uint32_t *pinfo = info;
    const int rc = sceIoDevctl(dev, 0x02425818, &pinfo, sizeof(pinfo), NULL, 0);
    const uint64_t unit = (uint64_t)info[3] * info[4];
    const uint64_t free_b = (uint64_t)info[1] * unit;
    const uint64_t total_b = (uint64_t)info[0] * unit;
    const uint32_t out[9] = {info[0], info[1], info[2], info[3], info[4], (uint32_t)free_b,
                             (uint32_t)(free_b >> 32), (uint32_t)total_b, (uint32_t)(total_b >> 32)};
    emit_record_extended(emulated, "PSP-MS-FREE-001", name, "PASS", (uint32_t)rc, out, 9);
}

static void run_ms_free(int emulated)
{
    msf_cell(emulated, "ms0-2425818", "ms0:");
    msf_cell(emulated, "fatms0-2425818", "fatms0:");
    uint32_t inserted = 0xA5A5A5A5u;
    const int rc = sceIoDevctl("mscmhc0:", 0x02025806, NULL, 0, &inserted, sizeof(inserted));
    const uint32_t out[1] = {inserted};
    emit_record_extended(emulated, "PSP-MS-FREE-001", "mscmhc0-2025806", "PASS", (uint32_t)rc, out, 1);
    const uint32_t done = 3u;
    emit_record_extended(emulated, "PSP-MS-FREE-001", "ms-free-done", "PASS", 0, &done, 1);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_KERNEL_MISC
static void run_kernel_misc(int emulated) {
    const SceInt64 clock = (SceInt64)1234567890;
    unsigned int usec_low = 0;
    unsigned int usec_high = 0;
    int rc = sceKernelSysClock2USecWide(clock, &usec_low, &usec_high);
    uint32_t clock_out[4] = {
        (uint32_t)clock, (uint32_t)((uint64_t)clock >> 32),
        (uint32_t)usec_low, (uint32_t)usec_high,
    };
    emit_record_extended(emulated, "PSP-KERNEL-MISC-001", "sysclock-wide",
                         "PASS", (uint32_t)rc, clock_out, 4);

    int mode = -1;
    rc = sceCtrlGetSamplingMode(&mode);
    uint32_t ctrl_out[2] = {(uint32_t)mode, 0u};
    emit_record_extended(emulated, "PSP-KERNEL-MISC-001", "ctrl-sampling-mode",
                         "PASS", (uint32_t)rc, ctrl_out, 2);

    PspDebugProfilerRegs *profiler = sceKernelReferThreadProfiler();
    uint32_t profiler_out[2] = {
        (uint32_t)(uintptr_t)profiler, profiler != NULL ? 1u : 0u,
    };
    emit_record_extended(emulated, "PSP-KERNEL-MISC-001", "thread-profiler",
                         "PASS", (uint32_t)(uintptr_t)profiler, profiler_out, 2);
    profiler = sceKernelReferGlobalProfiler();
    profiler_out[0] = (uint32_t)(uintptr_t)profiler;
    profiler_out[1] = profiler != NULL ? 1u : 0u;
    emit_record_extended(emulated, "PSP-KERNEL-MISC-001", "global-profiler",
                         "PASS", (uint32_t)(uintptr_t)profiler, profiler_out, 2);

    probe_step(emulated, "kernel-misc", "vtimer-basic");
    SceUID timer = sceKernelCreateVTimer("oracle-vtimer", NULL);
    SceKernelSysClock before = {0};
    SceKernelSysClock after = {0};
    SceKernelSysClock stopped = {0};
    int before_rc = sceKernelGetVTimerTime(timer, &before);
    int start_rc = sceKernelStartVTimer(timer);
    sceKernelDelayThread(10000u);
    int after_rc = sceKernelGetVTimerTime(timer, &after);
    int stop_rc = sceKernelStopVTimer(timer);
    int stopped_rc = sceKernelGetVTimerTime(timer, &stopped);
    int delete_rc = sceKernelDeleteVTimer(timer);
    uint32_t timer_out[13] = {
        (uint32_t)timer, (uint32_t)before_rc, before.low, before.hi,
        (uint32_t)start_rc, (uint32_t)after_rc, after.low, after.hi,
        (uint32_t)stop_rc, (uint32_t)stopped_rc, stopped.low, stopped.hi,
        (uint32_t)delete_rc,
    };
    emit_record_extended(emulated, "PSP-KERNEL-MISC-001", "vtimer-basic",
                         "PASS", (uint32_t)timer, timer_out, 13);

    probe_step(emulated, "kernel-misc", "display-basic");
    int hold_rc = sceDisplaySetHoldMode(0);
    int wait_rc = sceDisplayWaitVblankStartMultiCB(1u);
    uint32_t display_out[4] = {0u, (uint32_t)hold_rc, 1u, (uint32_t)wait_rc};
    emit_record_extended(emulated, "PSP-KERNEL-MISC-001", "display-basic",
                         "PASS", (uint32_t)wait_rc, display_out, 4);

    probe_step(emulated, "kernel-misc", "impose-basic");
    int charging = (int)0x5a5a5a5a;
    int icon_status = (int)0x5a5a5a5a;
    int battery_rc = sceImposeBatteryIconStatus(&charging, &icon_status);
    int popup_before = sceImposeGetUMDPopup();
    int popup_set_rc = popup_before >= 0 ?
        sceImposeSetUMDPopup(popup_before) : popup_before;
    uint32_t impose_out[5] = {
        (uint32_t)charging, (uint32_t)icon_status, (uint32_t)popup_before,
        (uint32_t)popup_set_rc, popup_before >= 0 ? 1u : 0u,
    };
    emit_record_extended(emulated, "PSP-KERNEL-MISC-001", "impose-basic",
                         "PASS", (uint32_t)battery_rc, impose_out, 5);

    uint32_t done = 7;
    emit_record_extended(emulated, "PSP-KERNEL-MISC-001", "kernel-misc-done",
                         "PASS", 0, &done, 1);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_AT3_DECODE
#include <pspatrac3.h>
#include <psputility_avmodules.h>
/* #1096: one bounded AT3 decode of the 8192-byte host0:/at3-input-buffer.bin stream. Every risky call is
   preceded by a durable step marker and its return code is written as soon as it is known, so a launch that
   hangs names its last step. Codec type PSP_ATRAC_AT3 (0x1001 in the issue). The probe never returns from
   main, so PSPLink stays up. */
#define AT3_DECODE_INPUT_PATH "host0:/at3-input-buffer.bin"
#define AT3_DECODE_BYTES 8192u
#define AT3_DECODE_PCM_SAMPLES 4096u

static unsigned char s_at3_input[AT3_DECODE_BYTES] __attribute__((aligned(64)));
static unsigned short s_at3_pcm[AT3_DECODE_PCM_SAMPLES] __attribute__((aligned(64)));

static uint32_t at3_le16(const unsigned char *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
}

static uint32_t at3_le32(const unsigned char *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void at3_result(int emulated, const char *step, int rc) {
    char line[200];
    const int used = snprintf(line, sizeof(line),
                              "NAKAGAWA_PSP_TEST schema=1 test_id=PSP-AT3-001 case_id=at3-%s "
                              "status=RC result=0x%08x\n",
                              step, (unsigned int)rc);
    if (used > 0 && (size_t)used < sizeof(line)) {
        probe_emit_durable(emulated, line, (size_t)used);
    }
}

/* More decodes than the 24 frames an 8192-byte prefix holds, so the call that runs out of data is seen too. */
#define AT3_DECODE_EXTRA_CALLS 30

static void at3_pcm_record(int emulated, const char *step, int rc, int samples, int end_flag, int remain) {
    uint32_t hash = 2166136261u;
    uint32_t peak = 0;
    const int count = samples > 0 && samples <= 1024 ? samples * 2 : 0;
    for (int i = 0; i < count; i++) {
        const uint16_t v = s_at3_pcm[i];
        hash = (hash ^ (v & 0xffu)) * 16777619u;
        hash = (hash ^ (v >> 8)) * 16777619u;
        const uint32_t mag = (v & 0x8000u) ? (uint32_t)(0x10000u - v) : v;
        if (mag > peak) peak = mag;
    }
    char line[320];
    (void)snprintf(line, sizeof(line),
                   "NAKAGAWA_PSP_TEST schema=1 test_id=PSP-AT3-001 case_id=at3-pcm-%s status=RC "
                   "result=0x%08x samples=%d end=%d remain=%d fnv=0x%08x peak=%u "
                   "s0=0x%04x s1=0x%04x s2=0x%04x s3=0x%04x s256=0x%04x s2000=0x%04x\n",
                   step, (unsigned int)rc, samples, end_flag, remain, (unsigned int)hash,
                   (unsigned int)peak, s_at3_pcm[0], s_at3_pcm[1], s_at3_pcm[2], s_at3_pcm[3],
                   s_at3_pcm[256], s_at3_pcm[2000]);
    probe_emit_durable(emulated, line, strlen(line));
}

static void at3_stream_queries(int emulated, int atrac_id) {
    int next = -1, loop_start = -1, loop_end = -1, remain = -1, end_sample = -1;
    const int rc_next = sceAtracGetNextSample(atrac_id, &next);
    const int rc_remain = sceAtracGetRemainFrame(atrac_id, &remain);
    const int rc_sound = sceAtracGetSoundSample(atrac_id, &end_sample, &loop_start, &loop_end);
    char line[320];
    (void)snprintf(line, sizeof(line),
                   "NAKAGAWA_PSP_TEST schema=1 test_id=PSP-AT3-001 case_id=at3-queries status=RC "
                   "result=0x00000000 rc_next=0x%08x next=%d rc_remain=0x%08x remain=%d "
                   "rc_sound=0x%08x end_sample=%d loop_start=%d loop_end=%d\n",
                   (unsigned int)rc_next, next, (unsigned int)rc_remain, remain, (unsigned int)rc_sound,
                   end_sample, loop_start, loop_end);
    probe_emit_durable(emulated, line, strlen(line));
}

/* #1296 / #1096 follow-up: how long one sceAtracDecodeData takes, and whether its caller gives up
   the CPU meanwhile. A lower-priority peer only counts while the caller is not runnable, so a
   count that advances across a decode means the caller blocked inside it. A 1 ms delay is the
   positive control. Call 0's full PCM is dumped to the private host0 log. */
#define AT3_PEER_PRIO_STEP 8
static volatile uint32_t s_at3_peer_count;
static volatile int s_at3_peer_stop;

static int at3_peer_thread(SceSize args, void *argp) {
    (void)args; (void)argp;
    while (!s_at3_peer_stop) s_at3_peer_count++;
    return 0;
}

static void at3_timing_line(int emulated, const char *step, int rc, uint32_t dt_us, uint32_t peer) {
    char line[200];
    (void)snprintf(line, sizeof(line),
                   "NAKAGAWA_PSP_TEST schema=1 test_id=PSP-AT3-001 case_id=at3-timing-%s status=RC "
                   "result=0x%08x dt_us=%u peer=%u\n",
                   step, (unsigned int)rc, (unsigned int)dt_us, (unsigned int)peer);
    probe_emit_durable(emulated, line, strlen(line));
}

static int at3_timed_decode(int emulated, const char *step, int atrac_id, int *samples, int *end_flag,
                            int *remain) {
    const uint32_t c0 = s_at3_peer_count;
    const uint32_t t0 = sceKernelGetSystemTimeLow();
    const int rc = sceAtracDecodeData(atrac_id, s_at3_pcm, samples, end_flag, remain);
    const uint32_t t1 = sceKernelGetSystemTimeLow();
    const uint32_t c1 = s_at3_peer_count;
    at3_timing_line(emulated, step, rc, t1 - t0, c1 - c0);
    return rc;
}

static SceUID at3_peer_start(int emulated) {
    const int self = sceKernelGetThreadCurrentPriority();
    int prio = self + AT3_PEER_PRIO_STEP;
    if (prio > 0x6f) prio = 0x6f;
    s_at3_peer_count = 0;
    s_at3_peer_stop = 0;
    SceUID peer = sceKernelCreateThread("at3_peer", at3_peer_thread, prio, 0x1000, THREAD_ATTR_USER, NULL);
    int start_rc = peer >= 0 ? sceKernelStartThread(peer, 0, NULL) : peer;
    if (peer >= 0 && start_rc < 0) {
        sceKernelDeleteThread(peer);
        peer = -1;
    }
    /* Positive control: a 1 ms delay gives the CPU away, so the peer must count across it. */
    uint32_t control = 0;
    if (peer >= 0) {
        const uint32_t c0 = s_at3_peer_count;
        sceKernelDelayThread(1000);
        control = s_at3_peer_count - c0;
    }
    char line[200];
    (void)snprintf(line, sizeof(line),
                   "NAKAGAWA_PSP_TEST schema=1 test_id=PSP-AT3-001 case_id=at3-peer status=RC "
                   "result=0x%08x self_prio=%d peer_prio=%d control_delay_us=1000 control_peer=%u\n",
                   (unsigned int)start_rc, self, prio, (unsigned int)control);
    probe_emit_durable(emulated, line, strlen(line));
    return peer;
}

static void at3_peer_stop(SceUID peer) {
    s_at3_peer_stop = 1;
    if (peer < 0) return;
    SceUInt join_us = 2000000u;
    if (sceKernelWaitThreadEnd(peer, &join_us) < 0) sceKernelTerminateDeleteThread(peer);
    else sceKernelDeleteThread(peer);
}

/* Call 0's full PCM as hex lines in the durable host0 log (a file the probe creates is removed at
   teardown): 16 interleaved s16 values per line, in order. */
static void at3_pcm0_dump(int emulated, int samples) {
    const int count = samples > 0 && samples <= 1024 ? samples * 2 : 0;
    for (int base = 0; base < count; base += 16) {
        char line[200];
        int n = snprintf(line, sizeof(line),
                         "NAKAGAWA_PSP_TEST schema=1 test_id=PSP-AT3-001 case_id=at3-pcm0-hex status=RC "
                         "result=0x00000000 at=%d v=", base);
        for (int k = 0; k < 16 && base + k < count && n > 0 && n < (int)sizeof(line) - 6; k++)
            n += snprintf(line + n, sizeof(line) - (size_t)n, "%04x", (unsigned int)s_at3_pcm[base + k]);
        if (n > 0 && n < (int)sizeof(line) - 1) {
            line[n++] = '\n';
            line[n] = '\0';
            probe_emit_durable(emulated, line, (size_t)n);
        }
    }
}

/* The same timing and blocking measurement for an ATRAC3+ stream (#1296: the codec most music
   uses), when a second private input is staged in host0. Runs between the AT3 pass and unload. */
#define AT3P_DECODE_INPUT_PATH "host0:/at3p-input-buffer.bin"
#define AT3P_DECODE_CALLS 10
static void run_at3p_timing(int emulated) {
    SceUID fd = sceIoOpen(AT3P_DECODE_INPUT_PATH, PSP_O_RDONLY, 0);
    if (fd < 0) return;   /* not staged: the AT3 pass alone */
    uint32_t total = 0;
    while (total < AT3_DECODE_BYTES) {
        const int n = sceIoRead(fd, s_at3_input + total, AT3_DECODE_BYTES - total);
        if (n <= 0) break;
        total += (uint32_t)n;
    }
    (void)sceIoClose(fd);
    probe_step(emulated, "at3-decode", "at3p-get-atracid");
    const int id = total == AT3_DECODE_BYTES ? sceAtracGetAtracID(PSP_ATRAC_AT3PLUS) : -2;
    at3_result(emulated, "at3p-get-atracid", id);
    if (id < 0) return;
    probe_step(emulated, "at3-decode", "at3p-set-data");
    const int set_rc = sceAtracSetData(id, s_at3_input, AT3_DECODE_BYTES);
    at3_result(emulated, "at3p-set-data", set_rc);
    if (set_rc == 0) {
        const SceUID peer = at3_peer_start(emulated);
        int end_flag = 0;
        for (int call = 0; call < AT3P_DECODE_CALLS && end_flag == 0; call++) {
            char step[24];
            int samples = -1, remain = -1, rc;
            (void)snprintf(step, sizeof(step), "at3p-decode%d", call);
            probe_step(emulated, "at3-decode", step);
            rc = at3_timed_decode(emulated, step, id, &samples, &end_flag, &remain);
            char line[200];
            (void)snprintf(line, sizeof(line),
                           "NAKAGAWA_PSP_TEST schema=1 test_id=PSP-AT3-001 case_id=at3p-result-%d status=RC "
                           "result=0x%08x samples=%d end=%d remain=%d\n",
                           call, (unsigned int)rc, samples, end_flag, remain);
            probe_emit_durable(emulated, line, strlen(line));
            if (rc != 0) break;
        }
        at3_peer_stop(peer);
    }
    probe_step(emulated, "at3-decode", "at3p-release-atracid");
    at3_result(emulated, "at3p-release-atracid", sceAtracReleaseAtracID(id));
}

static void run_at3_decode(int emulated) {
    int input_rc = -1;
    int input_read = 0;
    probe_step(emulated, "at3-decode", "read-input");
    SceUID fd = sceIoOpen(AT3_DECODE_INPUT_PATH, PSP_O_RDONLY, 0);
    if (fd >= 0) {
        uint32_t total = 0;
        while (total < AT3_DECODE_BYTES) {
            const int n = sceIoRead(fd, s_at3_input + total, AT3_DECODE_BYTES - total);
            if (n <= 0) break;
            total += (uint32_t)n;
        }
        input_read = (int)total;
        input_rc = total == AT3_DECODE_BYTES ? 0 : -2;
        (void)sceIoClose(fd);
    } else {
        input_rc = fd;
    }
    at3_result(emulated, "input", input_rc);

    if (input_rc == 0) {
        char header[256];
        (void)snprintf(header, sizeof(header),
                       "NAKAGAWA_PSP_TEST schema=1 test_id=PSP-AT3-001 case_id=at3-header status=RC "
                       "result=0x00000000 fmt=0x%04x channels=%u rate=%u block_align=%u "
                       "fact_bytes=%u fact_samples=%u fact_delay=%u input_read=%d\n",
                       (unsigned int)at3_le16(s_at3_input + 20), (unsigned int)at3_le16(s_at3_input + 22),
                       (unsigned int)at3_le32(s_at3_input + 24), (unsigned int)at3_le16(s_at3_input + 32),
                       (unsigned int)at3_le32(s_at3_input + 56), (unsigned int)at3_le32(s_at3_input + 60),
                       (unsigned int)at3_le32(s_at3_input + 64), input_read);
        probe_emit_durable(emulated, header, strlen(header));
    }

    int avcodec_rc = -1;
    int atrac_rc = -1;
    int atrac_id = -1;
    int setdata_rc = -1;
    int decode_rc = -1;
    int samples = -1;
    int end_flag = -1;
    int remain_frames = -1;
    int release_rc = -1;
    int atrac_unload_rc = -1;
    int avcodec_unload_rc = -1;
    int atrac_loaded = 0;
    int avcodec_loaded = 0;

    if (input_rc == 0) {
        probe_step(emulated, "at3-decode", "load-avcodec");
        avcodec_rc = sceUtilityLoadAvModule(PSP_AV_MODULE_AVCODEC);
        at3_result(emulated, "load-avcodec", avcodec_rc);
        if (avcodec_rc == 0) {
            avcodec_loaded = 1;
            probe_step(emulated, "at3-decode", "load-atrac3plus");
            atrac_rc = sceUtilityLoadAvModule(PSP_AV_MODULE_ATRAC3PLUS);
            at3_result(emulated, "load-atrac3plus", atrac_rc);
            if (atrac_rc == 0) {
                atrac_loaded = 1;
                probe_step(emulated, "at3-decode", "get-atracid");
                atrac_id = sceAtracGetAtracID(PSP_ATRAC_AT3);
                at3_result(emulated, "get-atracid", atrac_id);
                if (atrac_id >= 0) {
                    probe_step(emulated, "at3-decode", "set-data");
                    setdata_rc = sceAtracSetData(atrac_id, s_at3_input, AT3_DECODE_BYTES);
                    at3_result(emulated, "set-data", setdata_rc);
                    const SceUID peer = at3_peer_start(emulated);
                    probe_step(emulated, "at3-decode", "decode-data");
                    decode_rc = at3_timed_decode(emulated, "decode0", atrac_id, &samples, &end_flag,
                                                 &remain_frames);
                    at3_result(emulated, "decode-data", decode_rc);
                    char decoded[200];
                    (void)snprintf(decoded, sizeof(decoded),
                                   "NAKAGAWA_PSP_TEST schema=1 test_id=PSP-AT3-001 case_id=at3-decoded "
                                   "status=RC result=0x%08x samples=%d end=%d remain=%d\n",
                                   (unsigned int)decode_rc, samples, end_flag, remain_frames);
                    probe_emit_durable(emulated, decoded, strlen(decoded));
                    /* #1096 follow-up: later frames, PCM fingerprints and the stream-position queries. The PCM
                       bytes stay in the private host0 log as a hash plus a few leading samples. */
                    at3_pcm_record(emulated, "decode0", decode_rc, samples, end_flag, remain_frames);
                    at3_pcm0_dump(emulated, samples);
                    at3_stream_queries(emulated, atrac_id);
                    for (int more = 1; more <= AT3_DECODE_EXTRA_CALLS && decode_rc == 0 && end_flag == 0;
                         more++) {
                        char step[24];
                        int s2 = -1, e2 = -1, r2 = -1;
                        (void)snprintf(step, sizeof(step), "decode%d", more);
                        probe_step(emulated, "at3-decode", step);
                        memset(s_at3_pcm, 0, sizeof(s_at3_pcm));
                        decode_rc = at3_timed_decode(emulated, step, atrac_id, &s2, &e2, &r2);
                        at3_pcm_record(emulated, step, decode_rc, s2, e2, r2);
                        end_flag = e2;
                    }
                    at3_peer_stop(peer);
                    at3_stream_queries(emulated, atrac_id);
                    probe_step(emulated, "at3-decode", "release-atracid");
                    release_rc = sceAtracReleaseAtracID(atrac_id);
                    at3_result(emulated, "release-atracid", release_rc);
                }
                run_at3p_timing(emulated);
                probe_step(emulated, "at3-decode", "unload-atrac3plus");
                atrac_unload_rc = sceUtilityUnloadAvModule(PSP_AV_MODULE_ATRAC3PLUS);
                at3_result(emulated, "unload-atrac3plus", atrac_unload_rc);
            }
            probe_step(emulated, "at3-decode", "unload-avcodec");
            avcodec_unload_rc = sceUtilityUnloadAvModule(PSP_AV_MODULE_AVCODEC);
            at3_result(emulated, "unload-avcodec", avcodec_unload_rc);
        }
    }
    (void)atrac_loaded;
    (void)avcodec_loaded;
    (void)setdata_rc;
    (void)decode_rc;
    (void)release_rc;
    (void)atrac_unload_rc;
    (void)avcodec_unload_rc;
    probe_step(emulated, "at3-decode", "park");
    /* Normal teardown: parks until PSPLink modstop, which ends main cleanly. Returning from main would
       drop PSPLink to the XMB. */
    probe_teardown(emulated);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_AT3_DELAY_SWEEP
#include <pspatrac3.h>
#include <psputility_avmodules.h>
/* #1096: the first sceAtracDecodeData of a plain AT3 track against the delay word of its 8-byte RIFF fact
   chunk, for many delays in one launch. The at3-decode case measured five delays, one launch each; this case
   patches the delay word of one staged stream (host0:/at3-input-buffer.bin, the same private prefix) in a
   copy and, per delay: sceAtracGetAtracID, sceAtracSetData, the next decode position, two decodes with their
   sample counts, end flags, remaining frames and PCM fingerprints, the position and next-sample count after
   each, and the release. Each call is preceded by a durable step marker. Ends in the normal teardown. */
#define AT3S_INPUT_PATH "host0:/at3-input-buffer.bin"
#define AT3S_BYTES 8192u
#define AT3S_FACT_DELAY_OFFSET 64u
static unsigned char s_at3s_input[AT3S_BYTES] __attribute__((aligned(64)));
static unsigned char s_at3s_stream[AT3S_BYTES] __attribute__((aligned(64)));
static unsigned short s_at3s_pcm[4096] __attribute__((aligned(64)));
/* Around the measured points (0, 500, 955, 1024, 2048) and the decoder's own 69-sample delay, plus delays
   that retail AT3 tracks carry (1024 + 9 .. 1024 + 954). */
static const uint32_t k_at3s_delays[] = {
    0u, 1u, 34u, 68u, 69u, 70u, 100u, 454u, 455u, 456u, 500u, 886u, 954u, 955u, 956u, 1000u,
    1023u, 1024u, 1025u, 1033u, 1092u, 1093u, 1094u, 1153u, 1387u, 1489u, 1500u, 1652u, 1892u,
    1978u, 1979u, 1980u, 2047u, 2048u, 2049u, 3072u,
};

static uint32_t at3s_le32(const unsigned char *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void at3s_line(int emulated, const char *text) {
    probe_emit_durable(emulated, text, strlen(text));
}

/* FNV-1a over the call's interleaved samples, its peak magnitude and four leading samples. */
static void at3s_pcm_line(int emulated, uint32_t delay, int call, int rc, int samples, int end_flag,
                          int remain, int rc_pos, uint32_t pos, int rc_next, int next) {
    uint32_t hash = 2166136261u, peak = 0;
    const int count = samples > 0 && samples <= 1024 ? samples * 2 : 0;
    for (int i = 0; i < count; i++) {
        const uint16_t v = s_at3s_pcm[i];
        hash = (hash ^ (v & 0xffu)) * 16777619u;
        hash = (hash ^ (v >> 8)) * 16777619u;
        const uint32_t mag = (v & 0x8000u) ? (uint32_t)(0x10000u - v) : v;
        if (mag > peak) peak = mag;
    }
    char line[360];
    (void)snprintf(line, sizeof(line),
                   "NAKAGAWA_PSP_TEST schema=1 test_id=PSP-AT3-002 case_id=at3s-d%u-call%d status=RC "
                   "result=0x%08x samples=%d end=%d remain=%d fnv=0x%08x peak=%u s0=0x%04x s1=0x%04x "
                   "s2=0x%04x s3=0x%04x rc_pos=0x%08x pos=%u rc_next=0x%08x next=%d\n",
                   (unsigned int)delay, call, (unsigned int)rc, samples, end_flag, remain,
                   (unsigned int)hash, (unsigned int)peak, s_at3s_pcm[0], s_at3s_pcm[1], s_at3s_pcm[2],
                   s_at3s_pcm[3], (unsigned int)rc_pos, (unsigned int)pos, (unsigned int)rc_next, next);
    at3s_line(emulated, line);
}

static void at3s_one_delay(int emulated, uint32_t delay) {
    char step[40], line[320];
    memcpy(s_at3s_stream, s_at3s_input, AT3S_BYTES);
    s_at3s_stream[AT3S_FACT_DELAY_OFFSET + 0] = (unsigned char)(delay & 0xffu);
    s_at3s_stream[AT3S_FACT_DELAY_OFFSET + 1] = (unsigned char)((delay >> 8) & 0xffu);
    s_at3s_stream[AT3S_FACT_DELAY_OFFSET + 2] = (unsigned char)((delay >> 16) & 0xffu);
    s_at3s_stream[AT3S_FACT_DELAY_OFFSET + 3] = (unsigned char)((delay >> 24) & 0xffu);
    (void)snprintf(step, sizeof(step), "d%u-get-atracid", (unsigned int)delay);
    probe_step(emulated, "at3-delay-sweep", step);
    const int id = sceAtracGetAtracID(PSP_ATRAC_AT3);
    if (id < 0) {
        (void)snprintf(line, sizeof(line),
                       "NAKAGAWA_PSP_TEST schema=1 test_id=PSP-AT3-002 case_id=at3s-d%u-setup status=RC "
                       "result=0x%08x stage=get-atracid\n", (unsigned int)delay, (unsigned int)id);
        at3s_line(emulated, line);
        return;
    }
    (void)snprintf(step, sizeof(step), "d%u-set-data", (unsigned int)delay);
    probe_step(emulated, "at3-delay-sweep", step);
    /* The patched copy is written by the CPU: push it out of the data cache before the library reads it. */
    sceKernelDcacheWritebackInvalidateAll();
    const int set_rc = sceAtracSetData(id, s_at3s_stream, AT3S_BYTES);
    u32 pos0 = 0xffffffffu;
    const int rc_pos0 = sceAtracGetNextDecodePosition(id, &pos0);
    int next0 = -1;
    const int rc_next0 = sceAtracGetNextSample(id, &next0);
    (void)snprintf(line, sizeof(line),
                   "NAKAGAWA_PSP_TEST schema=1 test_id=PSP-AT3-002 case_id=at3s-d%u-setup status=RC "
                   "result=0x%08x stage=set-data rc_pos=0x%08x pos=%u rc_next=0x%08x next=%d\n",
                   (unsigned int)delay, (unsigned int)set_rc, (unsigned int)rc_pos0, (unsigned int)pos0,
                   (unsigned int)rc_next0, next0);
    at3s_line(emulated, line);
    for (int call = 0; call < 3; call++) {
        int samples = -1, end_flag = -1, remain = -1, next = -1;
        u32 pos = 0xffffffffu;
        memset(s_at3s_pcm, 0, sizeof(s_at3s_pcm));
        (void)snprintf(step, sizeof(step), "d%u-decode%d", (unsigned int)delay, call);
        probe_step(emulated, "at3-delay-sweep", step);
        const int rc = sceAtracDecodeData(id, s_at3s_pcm, &samples, &end_flag, &remain);
        const int rc_pos = sceAtracGetNextDecodePosition(id, &pos);
        const int rc_next = sceAtracGetNextSample(id, &next);
        at3s_pcm_line(emulated, delay, call, rc, samples, end_flag, remain, rc_pos, pos, rc_next, next);
        if (rc != 0 && call > 0) break;
    }
    (void)snprintf(step, sizeof(step), "d%u-release", (unsigned int)delay);
    probe_step(emulated, "at3-delay-sweep", step);
    const int rel = sceAtracReleaseAtracID(id);
    (void)snprintf(line, sizeof(line),
                   "NAKAGAWA_PSP_TEST schema=1 test_id=PSP-AT3-002 case_id=at3s-d%u-release status=RC "
                   "result=0x%08x\n", (unsigned int)delay, (unsigned int)rel);
    at3s_line(emulated, line);
}

/* A looped AT3 track (with an smpl chunk), staged whole as host0:/at3-loop-file.bin: SetData over the
   whole file and over shorter prefixes, then the sound-sample and position queries and one decode. Its
   8 KiB prefix was refused with 0x80630008 for every patched delay on 2026-10-31; this separates the
   buffer length from the loop chunk. */
#define AT3S_LOOP_PATH "host0:/at3-loop-file.bin"
#define AT3S_LOOP_CAP (2u << 20)
static unsigned char s_at3s_loop[AT3S_LOOP_CAP] __attribute__((aligned(64)));

static void at3s_buffer_case(int emulated, const char *name, unsigned char *buf, uint32_t bytes) {
    char step[48], line[360];
    (void)snprintf(step, sizeof(step), "%s-get-atracid", name);
    probe_step(emulated, "at3-delay-sweep", step);
    const int id = sceAtracGetAtracID(PSP_ATRAC_AT3);
    if (id < 0) {
        (void)snprintf(line, sizeof(line), "NAKAGAWA_PSP_TEST schema=1 test_id=PSP-AT3-002 case_id=at3s-%s status=RC "
                       "result=0x%08x stage=get-atracid\n", name, (unsigned int)id);
        at3s_line(emulated, line);
        return;
    }
    (void)snprintf(step, sizeof(step), "%s-set-data", name);
    probe_step(emulated, "at3-delay-sweep", step);
    /* A patched copy is written by the CPU: push it out of the data cache before the library reads it
       (without this, 8 KiB prefixes of a memcpy'd file were refused with 0x80630006 on 2026-10-31). */
    sceKernelDcacheWritebackInvalidateAll();
    const int set_rc = sceAtracSetData(id, buf, bytes);
    int end_sample = -1, loop_start = -1, loop_end = -1, remain = -1;
    const int rc_sound = sceAtracGetSoundSample(id, &end_sample, &loop_start, &loop_end);
    const int rc_remain = sceAtracGetRemainFrame(id, &remain);
    u32 pos = 0xffffffffu;
    const int rc_pos = sceAtracGetNextDecodePosition(id, &pos);
    (void)snprintf(line, sizeof(line),
                   "NAKAGAWA_PSP_TEST schema=1 test_id=PSP-AT3-002 case_id=at3s-%s status=RC result=0x%08x "
                   "bytes=%u rc_sound=0x%08x end=%d loop_start=%d loop_end=%d rc_remain=0x%08x remain=%d "
                   "rc_pos=0x%08x pos=%u\n",
                   name, (unsigned int)set_rc, (unsigned int)bytes, (unsigned int)rc_sound, end_sample, loop_start,
                   loop_end, (unsigned int)rc_remain, remain, (unsigned int)rc_pos, (unsigned int)pos);
    at3s_line(emulated, line);
    if (set_rc == 0) {
        int samples = -1, end_flag = -1, rem = -1, next = -1;
        memset(s_at3s_pcm, 0, sizeof(s_at3s_pcm));
        (void)snprintf(step, sizeof(step), "%s-decode0", name);
        probe_step(emulated, "at3-delay-sweep", step);
        const int rc = sceAtracDecodeData(id, s_at3s_pcm, &samples, &end_flag, &rem);
        pos = 0xffffffffu;
        const int rc_pos1 = sceAtracGetNextDecodePosition(id, &pos);
        const int rc_next = sceAtracGetNextSample(id, &next);
        (void)snprintf(line, sizeof(line),
                       "NAKAGAWA_PSP_TEST schema=1 test_id=PSP-AT3-002 case_id=at3s-%s-call0 status=RC result=0x%08x "
                       "samples=%d end=%d remain=%d rc_pos=0x%08x pos=%u rc_next=0x%08x next=%d\n",
                       name, (unsigned int)rc, samples, end_flag, rem, (unsigned int)rc_pos1, (unsigned int)pos,
                       (unsigned int)rc_next, next);
        at3s_line(emulated, line);
    }
    (void)snprintf(step, sizeof(step), "%s-release", name);
    probe_step(emulated, "at3-delay-sweep", step);
    (void)sceAtracReleaseAtracID(id);
}

static void run_at3_loop_file(int emulated) {
    uint32_t total = 0;
    SceUID fd = sceIoOpen(AT3S_LOOP_PATH, PSP_O_RDONLY, 0);
    if (fd < 0) return;   /* not staged: the delay sweep alone */
    while (total < AT3S_LOOP_CAP) {
        const int n = sceIoRead(fd, s_at3s_loop + total, AT3S_LOOP_CAP - total);
        if (n <= 0) break;
        total += (uint32_t)n;
    }
    (void)sceIoClose(fd);
    char line[200];
    (void)snprintf(line, sizeof(line), "NAKAGAWA_PSP_TEST schema=1 test_id=PSP-AT3-002 case_id=at3s-loop-input "
                   "status=RC result=0x00000000 bytes=%u smpl=%d\n", (unsigned int)total,
                   total > 112u && memcmp(s_at3s_loop + 68, "smpl", 4) == 0);
    at3s_line(emulated, line);
    if (total < 65536u) return;
    at3s_buffer_case(emulated, "loop-full", s_at3s_loop, total);
    at3s_buffer_case(emulated, "loop-prefix64k", s_at3s_loop, 65536u);
    at3s_buffer_case(emulated, "loop-prefix48k", s_at3s_loop, 49152u);
    at3s_buffer_case(emulated, "loop-prefix32k", s_at3s_loop, 32768u);
    at3s_buffer_case(emulated, "loop-prefix24k", s_at3s_loop, 24576u);
    at3s_buffer_case(emulated, "loop-prefix16k", s_at3s_loop, 16384u);
    at3s_buffer_case(emulated, "loop-prefix12k", s_at3s_loop, 12288u);
    at3s_buffer_case(emulated, "loop-prefix8k", s_at3s_loop, AT3S_BYTES);
}

/* The unlooped track staged whole as host0:/at3-original-file.bin, its delay word patched to values
   between the last accepted (1652) and the first refused (1892) delay of the 8 KiB sweep and past it,
   each over the whole file and over an 8 KiB prefix: whether the SetData refusal depends on the
   buffered amount. */
#define AT3S_WHOLE_PATH "host0:/at3-original-file.bin"
#define AT3S_WHOLE_CAP (128u << 10)
static unsigned char s_at3s_whole[AT3S_WHOLE_CAP] __attribute__((aligned(64)));
static unsigned char s_at3s_whole_work[AT3S_WHOLE_CAP] __attribute__((aligned(64)));
static const uint32_t k_at3s_whole_delays[] = {
    955u, 1387u, 1652u, 1653u, 1692u, 1704u, 1754u, 1775u, 1792u, 1797u, 1855u, 1864u, 1891u,
    1892u, 1937u, 1956u, 1976u, 1978u, 1979u, 2047u, 2048u,
};

static void run_at3_whole_file(int emulated) {
    uint32_t total = 0;
    SceUID fd = sceIoOpen(AT3S_WHOLE_PATH, PSP_O_RDONLY, 0);
    if (fd < 0) return;
    while (total < AT3S_WHOLE_CAP) {
        const int n = sceIoRead(fd, s_at3s_whole + total, AT3S_WHOLE_CAP - total);
        if (n <= 0) break;
        total += (uint32_t)n;
    }
    (void)sceIoClose(fd);
    char line[200];
    (void)snprintf(line, sizeof(line), "NAKAGAWA_PSP_TEST schema=1 test_id=PSP-AT3-002 case_id=at3s-whole-input "
                   "status=RC result=0x00000000 bytes=%u\n", (unsigned int)total);
    at3s_line(emulated, line);
    if (total <= AT3S_BYTES || memcmp(s_at3s_whole + 52, "fact", 4) != 0 || at3s_le32(s_at3s_whole + 56) != 8u)
        return;
    for (size_t i = 0; i < sizeof(k_at3s_whole_delays) / sizeof(k_at3s_whole_delays[0]); i++) {
        const uint32_t delay = k_at3s_whole_delays[i];
        char name[32];
        memcpy(s_at3s_whole_work, s_at3s_whole, total);
        for (unsigned b = 0; b < 4u; b++)
            s_at3s_whole_work[AT3S_FACT_DELAY_OFFSET + b] = (unsigned char)((delay >> (8u * b)) & 0xffu);
        (void)snprintf(name, sizeof(name), "whole-d%u", (unsigned int)delay);
        at3s_buffer_case(emulated, name, s_at3s_whole_work, total);
        (void)snprintf(name, sizeof(name), "prefix8k-d%u", (unsigned int)delay);
        at3s_buffer_case(emulated, name, s_at3s_whole_work, AT3S_BYTES);
    }
}

static void run_at3_delay_sweep(int emulated) {
    char line[320];
    int input_rc = -1;
    uint32_t total = 0;
    probe_step(emulated, "at3-delay-sweep", "read-input");
    SceUID fd = sceIoOpen(AT3S_INPUT_PATH, PSP_O_RDONLY, 0);
    if (fd >= 0) {
        while (total < AT3S_BYTES) {
            const int n = sceIoRead(fd, s_at3s_input + total, AT3S_BYTES - total);
            if (n <= 0) break;
            total += (uint32_t)n;
        }
        (void)sceIoClose(fd);
        input_rc = total == AT3S_BYTES ? 0 : -2;
    } else {
        input_rc = fd;
    }
    /* The delay word is patched only where an 8-byte fact chunk holds it, as the at3-decode header record
       reads it: "fact" at byte 52, its size word 8 at 56. */
    const int fact_ok = input_rc == 0 && memcmp(s_at3s_input + 52, "fact", 4) == 0 &&
                        at3s_le32(s_at3s_input + 56) == 8u;
    (void)snprintf(line, sizeof(line),
                   "NAKAGAWA_PSP_TEST schema=1 test_id=PSP-AT3-002 case_id=at3s-input status=RC "
                   "result=0x%08x bytes=%u fact_ok=%d fact_samples=%u fact_delay=%u\n",
                   (unsigned int)input_rc, (unsigned int)total, fact_ok,
                   fact_ok ? (unsigned int)at3s_le32(s_at3s_input + 60) : 0u,
                   fact_ok ? (unsigned int)at3s_le32(s_at3s_input + 64) : 0u);
    at3s_line(emulated, line);
    if (fact_ok) {
        probe_step(emulated, "at3-delay-sweep", "load-avcodec");
        const int avcodec_rc = sceUtilityLoadAvModule(PSP_AV_MODULE_AVCODEC);
        (void)snprintf(line, sizeof(line),
                       "NAKAGAWA_PSP_TEST schema=1 test_id=PSP-AT3-002 case_id=at3s-load-avcodec status=RC "
                       "result=0x%08x\n", (unsigned int)avcodec_rc);
        at3s_line(emulated, line);
        if (avcodec_rc == 0) {
            probe_step(emulated, "at3-delay-sweep", "load-atrac3plus");
            const int atrac_rc = sceUtilityLoadAvModule(PSP_AV_MODULE_ATRAC3PLUS);
            (void)snprintf(line, sizeof(line),
                           "NAKAGAWA_PSP_TEST schema=1 test_id=PSP-AT3-002 case_id=at3s-load-atrac3plus "
                           "status=RC result=0x%08x\n", (unsigned int)atrac_rc);
            at3s_line(emulated, line);
            if (atrac_rc == 0) {
                for (size_t i = 0; i < sizeof(k_at3s_delays) / sizeof(k_at3s_delays[0]); i++)
                    at3s_one_delay(emulated, k_at3s_delays[i]);
                run_at3_loop_file(emulated);
                run_at3_whole_file(emulated);
                probe_step(emulated, "at3-delay-sweep", "unload-atrac3plus");
                (void)sceUtilityUnloadAvModule(PSP_AV_MODULE_ATRAC3PLUS);
            }
            probe_step(emulated, "at3-delay-sweep", "unload-avcodec");
            (void)sceUtilityUnloadAvModule(PSP_AV_MODULE_AVCODEC);
        }
    }
    probe_step(emulated, "at3-delay-sweep", "park");
    /* Normal teardown: parks until PSPLink modstop. Returning from main would drop PSPLink to the XMB. */
    probe_teardown(emulated);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_AT3_SYNTH_SWEEP || PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_ATRAC3
/* at3-synth (#3703), the same text in tests/native/atrac3p_bridge_selftest.c and
 * tests/fixtures/psp_oracle/probe.c (tools/test_psp_oracle.py compares them): one channel's sound
 * unit of a plain (not joint-stereo) ATRAC3 frame that decodes to a non-silent, project-authored
 * signal. Bits, most significant first: unit id 0x28 (6); coded QMF bands minus one, 0 (2); band
 * 0's gain points, 0 (3); tonal components, 0 (5); coded subbands minus one, 0 (5); coding mode 1,
 * constant-length codes (1); subband 0's selector 7, 6-bit signed mantissas (3); its scale-factor
 * index AT3_SYNTH_SF (6); the mantissas of spectral lines 0 to 7, 6 bits each. Every later bit is
 * 0. `tag` picks the lines: line tag % 8 holds 12 + tag % 19, negated when tag / 8 is odd, and line
 * (tag % 8) ^ 4 holds 6, so neighbouring tags give different signals. */
#define AT3_SYNTH_SF 51u
static void at3_synth_put(uint8_t *unit, uint32_t *bit, uint32_t value, uint32_t width)
{
    for (uint32_t i = 0; i < width; i++) {
        if ((value >> (width - 1u - i)) & 1u) {
            unit[*bit >> 3] |= (uint8_t)(0x80u >> (*bit & 7u));
        }
        (*bit)++;
    }
}

static void at3_synth_unit(uint8_t *unit, uint32_t bytes, uint32_t tag)
{
    int32_t m[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    const int32_t amp = (int32_t)(12u + tag % 19u);
    m[tag % 8u] = ((tag / 8u) & 1u) ? -amp : amp;
    m[(tag % 8u) ^ 4u] = 6;
    uint32_t bit = 0;
    memset(unit, 0, bytes);
    at3_synth_put(unit, &bit, 0x28u, 6u);
    at3_synth_put(unit, &bit, 0u, 2u);
    at3_synth_put(unit, &bit, 0u, 3u);
    at3_synth_put(unit, &bit, 0u, 5u);
    at3_synth_put(unit, &bit, 0u, 5u);
    at3_synth_put(unit, &bit, 1u, 1u);
    at3_synth_put(unit, &bit, 7u, 3u);
    at3_synth_put(unit, &bit, AT3_SYNTH_SF, 6u);
    for (uint32_t i = 0; i < 8u; i++) {
        at3_synth_put(unit, &bit, (uint32_t)m[i] & 0x3fu, 6u);
    }
}
/* at3-synth end */
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_AT3_SYNTH_SWEEP
#include <pspatrac3.h>
#include <psputility_avmodules.h>
/* #3703: what sceAtracSetData, the sound-sample and position queries and every sceAtracDecodeData
   call return for plain AT3 tracks whose fact delay is 1855 or more, and which decoded samples come
   out. No game data: each track is built in RAM, a 76-byte RIFF/WAVE header (format 0x0270, two
   channels, 44100 Hz, 304-byte frames, one sound unit per channel, frame factor 1), an 8-byte fact
   chunk with the cell's sample count and delay, and the cell's frames, each two synthetic non-silent
   units from at3_synth_unit (tags 3f + 1 and 3f + 2; tests/native/atrac3p_bridge_selftest.c decodes
   the same frames through the vendored decoder). Per cell: sceAtracGetAtracID, sceAtracSetData over the
   whole track, GetSoundSample, GetRemainFrame, GetNextDecodePosition and GetNextSample, then decode
   calls until the end flag or an error (at most AT3Y_CALLS). Each call's record holds its counts, an
   FNV-1a hash and the peak of its samples, and 32 samples of each channel, one every 32 frames from
   the call's first, so an offline comparison with the host decoder's output places them. Every call
   is preceded by a durable step marker. Ends in the normal teardown. */
#define AT3Y_HEADER 76u
#define AT3Y_FRAME 304u
#define AT3Y_MAX_FRAMES 8u
#define AT3Y_CALLS 10
static unsigned char s_at3y_track[AT3Y_HEADER + AT3Y_MAX_FRAMES * AT3Y_FRAME] __attribute__((aligned(64)));
static short s_at3y_pcm[2 * 1024] __attribute__((aligned(64)));

struct at3y_cell {
    uint32_t frames;
    uint32_t samples;
    uint32_t delay;
};

/* Delays from 0 to 3072 over 8 frames; then, for each delay #3703 names (1855, 1914, 1978, 1979),
   the fit boundary (samples + delay + 69 = frames x 1024) and one sample past it, the shapes the
   2026-12-04 run measured with silent frames; and 3000 at its boundary. */
static const struct at3y_cell k_at3y_cells[] = {
    {8u, 4096u, 0u}, {8u, 4096u, 955u}, {8u, 4096u, 1024u}, {8u, 4096u, 1387u},
    {8u, 4096u, 1855u}, {8u, 4096u, 1914u}, {8u, 4096u, 1978u}, {8u, 4096u, 1979u},
    {8u, 4096u, 2000u}, {8u, 4096u, 2047u}, {8u, 4096u, 2048u}, {8u, 4096u, 3000u},
    {8u, 4096u, 3072u}, {4u, 2172u, 1855u}, {4u, 2173u, 1855u}, {3u, 1089u, 1914u},
    {3u, 1090u, 1914u}, {4u, 2049u, 1978u}, {4u, 2050u, 1978u}, {4u, 2048u, 1979u},
    {4u, 2049u, 1979u}, {5u, 2051u, 3000u},
};

static void at3y_put16(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)(v & 0xffu);
    p[1] = (unsigned char)((v >> 8) & 0xffu);
}

static void at3y_put32(unsigned char *p, uint32_t v)
{
    at3y_put16(p, v & 0xffffu);
    at3y_put16(p + 2, v >> 16);
}

static uint32_t at3y_build(const struct at3y_cell *c)
{
    const uint32_t bytes = AT3Y_HEADER + c->frames * AT3Y_FRAME;
    unsigned char *h = s_at3y_track;
    memset(h, 0, sizeof(s_at3y_track));
    memcpy(h, "RIFF", 4);
    at3y_put32(h + 4, bytes - 8u);
    memcpy(h + 8, "WAVEfmt ", 8);
    at3y_put32(h + 16, 32u);
    at3y_put16(h + 20, 0x0270u);
    at3y_put16(h + 22, 2u);
    at3y_put32(h + 24, 44100u);
    at3y_put32(h + 28, 13230u);
    at3y_put16(h + 32, AT3Y_FRAME);
    at3y_put16(h + 36, 14u);          /* cbSize */
    at3y_put16(h + 38, 1u);           /* extension version */
    at3y_put32(h + 40, 4096u);        /* 2 channels x 1024 x 16 bits */
    at3y_put16(h + 48, 1u);           /* frame factor; the two mode words stay 0: a unit per channel */
    memcpy(h + 52, "fact", 4);
    at3y_put32(h + 56, 8u);
    at3y_put32(h + 60, c->samples);
    at3y_put32(h + 64, c->delay);
    memcpy(h + 68, "data", 4);
    at3y_put32(h + 72, c->frames * AT3Y_FRAME);
    for (uint32_t f = 0; f < c->frames; f++) {
        unsigned char *frame = h + AT3Y_HEADER + f * AT3Y_FRAME;
        at3_synth_unit(frame, AT3Y_FRAME / 2u, 3u * f + 1u);
        at3_synth_unit(frame + AT3Y_FRAME / 2u, AT3Y_FRAME / 2u, 3u * f + 2u);
    }
    return bytes;
}

static void at3y_line(int emulated, const char *text)
{
    probe_emit_durable(emulated, text, strlen(text));
}

static void at3y_call_line(int emulated, const char *cell, int call, int rc, int samples, int end_flag,
                           int remain, int rc_pos, uint32_t pos, int rc_next, int next)
{
    uint32_t hash = 2166136261u, peak = 0;
    const int count = samples > 0 && samples <= 1024 ? samples * 2 : 0;
    for (int i = 0; i < count; i++) {
        const uint16_t v = (uint16_t)s_at3y_pcm[i];
        hash = (hash ^ (v & 0xffu)) * 16777619u;
        hash = (hash ^ (v >> 8)) * 16777619u;
        const uint32_t mag = (v & 0x8000u) ? (uint32_t)(0x10000u - v) : v;
        if (mag > peak) peak = mag;
    }
    char left[32 * 4 + 1], right[32 * 4 + 1];
    for (int k = 0; k < 32; k++) {
        (void)snprintf(left + 4 * k, 5, "%04x", (unsigned int)(uint16_t)s_at3y_pcm[2 * 32 * k]);
        (void)snprintf(right + 4 * k, 5, "%04x", (unsigned int)(uint16_t)s_at3y_pcm[2 * 32 * k + 1]);
    }
    char line[640];
    (void)snprintf(line, sizeof(line),
                   "NAKAGAWA_PSP_TEST schema=1 test_id=PSP-AT3-003 case_id=at3y-%s-call%d status=RC "
                   "result=0x%08x samples=%d end=%d remain=%d fnv=0x%08x peak=%u rc_pos=0x%08x pos=%u "
                   "rc_next=0x%08x next=%d l32=%s r32=%s\n",
                   cell, call, (unsigned int)rc, samples, end_flag, remain, (unsigned int)hash,
                   (unsigned int)peak, (unsigned int)rc_pos, (unsigned int)pos, (unsigned int)rc_next, next,
                   left, right);
    at3y_line(emulated, line);
}

static void at3y_one(int emulated, const struct at3y_cell *c)
{
    char cell[40], step[64], line[400];
    (void)snprintf(cell, sizeof(cell), "f%u-s%u-d%u", (unsigned int)c->frames, (unsigned int)c->samples,
                   (unsigned int)c->delay);
    const uint32_t bytes = at3y_build(c);
    (void)snprintf(step, sizeof(step), "%s-get-atracid", cell);
    probe_step(emulated, "at3-synth-sweep", step);
    const int id = sceAtracGetAtracID(PSP_ATRAC_AT3);
    if (id < 0) {
        (void)snprintf(line, sizeof(line),
                       "NAKAGAWA_PSP_TEST schema=1 test_id=PSP-AT3-003 case_id=at3y-%s-setup status=RC "
                       "result=0x%08x stage=get-atracid\n", cell, (unsigned int)id);
        at3y_line(emulated, line);
        return;
    }
    (void)snprintf(step, sizeof(step), "%s-set-data", cell);
    probe_step(emulated, "at3-synth-sweep", step);
    /* The track is written by the CPU: push it out of the data cache before the library reads it. */
    sceKernelDcacheWritebackInvalidateAll();
    const int set_rc = sceAtracSetData(id, s_at3y_track, bytes);
    int end_sample = -1, loop_start = -1, loop_end = -1, remain = -1, next0 = -1;
    const int rc_sound = sceAtracGetSoundSample(id, &end_sample, &loop_start, &loop_end);
    const int rc_remain = sceAtracGetRemainFrame(id, &remain);
    u32 pos0 = 0xffffffffu;
    const int rc_pos0 = sceAtracGetNextDecodePosition(id, &pos0);
    const int rc_next0 = sceAtracGetNextSample(id, &next0);
    (void)snprintf(line, sizeof(line),
                   "NAKAGAWA_PSP_TEST schema=1 test_id=PSP-AT3-003 case_id=at3y-%s-setup status=RC "
                   "result=0x%08x bytes=%u rc_sound=0x%08x end=%d loop_start=%d loop_end=%d "
                   "rc_remain=0x%08x remain=%d rc_pos=0x%08x pos=%u rc_next=0x%08x next=%d\n",
                   cell, (unsigned int)set_rc, (unsigned int)bytes, (unsigned int)rc_sound, end_sample,
                   loop_start, loop_end, (unsigned int)rc_remain, remain, (unsigned int)rc_pos0,
                   (unsigned int)pos0, (unsigned int)rc_next0, next0);
    at3y_line(emulated, line);
    for (int call = 0; set_rc == 0 && call < AT3Y_CALLS; call++) {
        int samples = -1, end_flag = -1, rem = -1, next = -1;
        u32 pos = 0xffffffffu;
        memset(s_at3y_pcm, 0, sizeof(s_at3y_pcm));
        (void)snprintf(step, sizeof(step), "%s-decode%d", cell, call);
        probe_step(emulated, "at3-synth-sweep", step);
        const int rc = sceAtracDecodeData(id, (u16 *)s_at3y_pcm, &samples, &end_flag, &rem);
        const int rc_pos = sceAtracGetNextDecodePosition(id, &pos);
        const int rc_next = sceAtracGetNextSample(id, &next);
        at3y_call_line(emulated, cell, call, rc, samples, end_flag, rem, rc_pos, pos, rc_next, next);
        if (rc != 0 || end_flag != 0) {
            break;
        }
    }
    (void)snprintf(step, sizeof(step), "%s-release", cell);
    probe_step(emulated, "at3-synth-sweep", step);
    const int rel = sceAtracReleaseAtracID(id);
    (void)snprintf(line, sizeof(line),
                   "NAKAGAWA_PSP_TEST schema=1 test_id=PSP-AT3-003 case_id=at3y-%s-release status=RC "
                   "result=0x%08x\n", cell, (unsigned int)rel);
    at3y_line(emulated, line);
}

static void run_at3_synth_sweep(int emulated)
{
    char line[200];
    /* The AV modules load in a game's context; in the XMB context the load is refused and the ATRAC
       calls reach the library the system menu keeps loaded (2026-12-04), so the sweep runs either way
       and the load results are recorded. */
    probe_step(emulated, "at3-synth-sweep", "load-avcodec");
    const int avcodec_rc = sceUtilityLoadAvModule(PSP_AV_MODULE_AVCODEC);
    probe_step(emulated, "at3-synth-sweep", "load-atrac3plus");
    const int atrac_rc = sceUtilityLoadAvModule(PSP_AV_MODULE_ATRAC3PLUS);
    (void)snprintf(line, sizeof(line),
                   "NAKAGAWA_PSP_TEST schema=1 test_id=PSP-AT3-003 case_id=at3y-load status=RC "
                   "result=0x%08x avcodec=0x%08x atrac3plus=0x%08x\n",
                   (unsigned int)avcodec_rc, (unsigned int)avcodec_rc, (unsigned int)atrac_rc);
    at3y_line(emulated, line);
    for (size_t i = 0; i < sizeof(k_at3y_cells) / sizeof(k_at3y_cells[0]); i++) {
        at3y_one(emulated, &k_at3y_cells[i]);
    }
    if (atrac_rc == 0) {
        probe_step(emulated, "at3-synth-sweep", "unload-atrac3plus");
        (void)sceUtilityUnloadAvModule(PSP_AV_MODULE_ATRAC3PLUS);
    }
    if (avcodec_rc == 0) {
        probe_step(emulated, "at3-synth-sweep", "unload-avcodec");
        (void)sceUtilityUnloadAvModule(PSP_AV_MODULE_AVCODEC);
    }
    probe_step(emulated, "at3-synth-sweep", "park");
    /* Normal teardown: parks until PSPLink modstop. Returning from main would drop PSPLink to the XMB. */
    probe_teardown(emulated);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_MPEG_YCBCR
#include <pspmpeg.h>
#include <psputility_avmodules.h>
/* #302: what the PSP's sceMpeg YCbCr path does with a real AVC stream. The private PSMF prefix staged as
   host0:/mpeg-input.pmf is fed through a ring buffer to one registered AVC stream; the case records the
   sceMpegAvcQueryYCbCrSize / sceMpegAvcInitYCbCr results over a matrix of modes and sizes, the buffer
   bytes InitYCbCr writes, the sceMpegAvcDecodeYCbCr results up to the first picture, the raw YCbCr buffer
   of that picture, sceMpegAvcDecodeDetail's words, sceMpegAvcCsc of the buffer as decoded, with its plane
   bytes overwritten, and with its first 128 bytes cleared (whether CSC reads guest memory), CSC range and
   stride refusals, and one direct sceMpegAvcDecode for comparison. After those, for YCbCr modes 2 and 3
   (each through mpy_ycbcr_mode_fresh): the size query, InitYCbCr, decode calls up to the first picture,
   that buffer from its header through the queried size, one full-picture CSC of it and the stop. Each mode
   recreates the ringbuffer, MPEG context and registered stream at the PSMF offset. The picture bytes go to
   private host0 files only. Every call is preceded by a durable step marker; loops are bounded. Ends in the
   normal teardown with the AV modules unloaded. */
/* PSPSDK's libpspmpeg.a has no YCbCr, CSC or decode-detail stubs, so this case links one complete sceMpeg
   import block of its own instead (libpspmpeg.a is not linked: two blocks for one library leave the stubs out
   of order). Library name and version word match libpspmpeg.a; the NIDs are the ones src/rt/nid_names.h names.
   Same layout as PSPSDK's pspimport.s IMPORT_START / IMPORT_FUNC. */
#define MPY_STUB(nid, name)                                                   \
    ".set push\n\t.set noreorder\n\t"                                         \
    ".section .sceStub.text, \"ax\", @progbits\n\t"                          \
    ".globl " #name "\n\t.type " #name ", @function\n\t"                     \
    ".ent " #name ", 0\n" #name ":\n\t"                                      \
    ".word __stub_module_mpy_sceMpeg\n\t.word " #nid "\n\t"                \
    ".end " #name "\n\t.size " #name ", .-" #name "\n\t"                     \
    ".section .rodata.sceNid, \"a\"\n\t"                                     \
    ".word " #nid "\n\t.set pop\n\t"
__asm__(
    ".set push\n\t"
    ".section .rodata.sceResident, \"a\"\n\t"
    ".word 0\n"
    "__stub_modulestr_mpy_sceMpeg:\n\t"
    ".asciz \"sceMpeg\"\n\t"
    ".align 2\n\t"
    ".section .lib.stub, \"a\", @progbits\n\t"
    ".global __stub_module_mpy_sceMpeg\n"
    "__stub_module_mpy_sceMpeg:\n\t"
    ".word __stub_modulestr_mpy_sceMpeg\n\t"
    ".word 0x00090000\n\t"
    ".word 0x5\n\t"
    ".word __executable_start\n\t"
    ".word __executable_start\n\t"
    ".set pop\n\t"
    MPY_STUB(0x682A619B, sceMpegInit)
    MPY_STUB(0x874624D6, sceMpegFinish)
    MPY_STUB(0xD7A29F46, sceMpegRingbufferQueryMemSize)
    MPY_STUB(0x37295ED8, sceMpegRingbufferConstruct)
    MPY_STUB(0x13407F13, sceMpegRingbufferDestruct)
    MPY_STUB(0xB240A59E, sceMpegRingbufferPut)
    MPY_STUB(0xB5F6DC87, sceMpegRingbufferAvailableSize)
    MPY_STUB(0xC132E22F, sceMpegQueryMemSize)
    MPY_STUB(0xD8C5F121, sceMpegCreate)
    MPY_STUB(0x606A4649, sceMpegDelete)
    MPY_STUB(0x21FF80E4, sceMpegQueryStreamOffset)
    MPY_STUB(0x611E9E11, sceMpegQueryStreamSize)
    MPY_STUB(0x42560F23, sceMpegRegistStream)
    MPY_STUB(0x591A4AA2, sceMpegUnRegistStream)
    MPY_STUB(0xA780CF7E, sceMpegMallocAvcEsBuf)
    MPY_STUB(0xCEB870B1, sceMpegFreeAvcEsBuf)
    MPY_STUB(0x167AFD9E, sceMpegInitAu)
    MPY_STUB(0xFE246728, sceMpegGetAvcAu)
    MPY_STUB(0xA11C7026, sceMpegAvcDecodeMode)
    MPY_STUB(0x0E3C2E9D, sceMpegAvcDecode)
    MPY_STUB(0x740FCCD1, sceMpegAvcDecodeStop)
    MPY_STUB(0x0F6C18D7, sceMpegAvcDecodeDetail)
    MPY_STUB(0x211A057C, sceMpegAvcQueryYCbCrSize)
    MPY_STUB(0x67179B1B, sceMpegAvcInitYCbCr)
    MPY_STUB(0xF0EB1125, sceMpegAvcDecodeYCbCr)
    MPY_STUB(0xF2930C9C, sceMpegAvcDecodeStopYCbCr)
    MPY_STUB(0x31BD0272, sceMpegAvcCsc)
    MPY_STUB(0x707B7629, sceMpegFlushAllStream)
    ".text\n");
SceInt32 sceMpegAvcDecodeDetail(SceMpeg *mpeg, void *detail);
SceInt32 sceMpegAvcQueryYCbCrSize(SceMpeg *mpeg, SceInt32 mode, SceInt32 width, SceInt32 height, SceInt32 *size);
SceInt32 sceMpegAvcInitYCbCr(SceMpeg *mpeg, SceInt32 mode, SceInt32 width, SceInt32 height, void *ycbcr);
SceInt32 sceMpegAvcDecodeYCbCr(SceMpeg *mpeg, SceMpegAu *au, void **ycbcr, SceInt32 *init);
SceInt32 sceMpegAvcDecodeStopYCbCr(SceMpeg *mpeg, void **ycbcr, SceInt32 *status);
SceInt32 sceMpegAvcCsc(SceMpeg *mpeg, void *ycbcr, SceInt32 *range, SceInt32 frame_width, void *dest);

#define MPY_INPUT_PATH "host0:/mpeg-input.pmf"
#define MPY_FILE_CAP (2u << 20)
#define MPY_PACKETS 256
#define MPY_RING_CAP (640u << 10)
#define MPY_MPEG_CAP (256u << 10)
#define MPY_YCBCR_CAP (256u << 10)
/* Modes 2 and 3 have no measured size yet: their buffer is larger than mode 1's. */
#define MPY_YCBCR_X_CAP (1024u << 10)
#define MPY_MODE_MAX_CALLS 8
#define MPY_W 480
#define MPY_H 272
#define MPY_STRIDE 512
#define MPY_DEST_BYTES (MPY_STRIDE * MPY_H * 4u)
#define MPY_MAX_AUS 400
/* The movie's first pictures are a fade from black: the buffer is dumped at a textured picture. */
#define MPY_TARGET_PICTURE 240
static unsigned char s_mpy_file[MPY_FILE_CAP] __attribute__((aligned(64)));
static unsigned char s_mpy_ring[MPY_RING_CAP] __attribute__((aligned(64)));
static unsigned char s_mpy_mpeg[MPY_MPEG_CAP] __attribute__((aligned(64)));
static unsigned char s_mpy_ycbcr[MPY_YCBCR_CAP] __attribute__((aligned(64)));
static unsigned char s_mpy_ycbcr_copy[MPY_YCBCR_CAP] __attribute__((aligned(64)));
static unsigned char s_mpy_ycbcr_x[MPY_YCBCR_X_CAP] __attribute__((aligned(64)));
static unsigned char s_mpy_dest[MPY_DEST_BYTES] __attribute__((aligned(64)));
static uint32_t s_mpy_detail[32] __attribute__((aligned(64)));
static uint32_t s_mpy_file_bytes;
static uint32_t s_mpy_cursor;
static SceMpegRingbuffer s_mpy_rb __attribute__((aligned(64)));
static SceMpegAu s_mpy_au __attribute__((aligned(64)));

static void mpy_rc(int emulated, const char *step, int rc, const char *extra) {
    char line[360];
    (void)snprintf(line, sizeof(line),
                   "NAKAGAWA_PSP_TEST schema=1 test_id=PSP-MPEG-001 case_id=mpy-%s status=RC result=0x%08x%s%s\n",
                   step, (unsigned int)rc, extra && extra[0] ? " " : "", extra ? extra : "");
    probe_emit_durable(emulated, line, strlen(line));
}

/* A private host0 file of raw picture bytes; the log carries its size and FNV-1a. */
static void mpy_dump(int emulated, const char *name, const void *bytes, uint32_t size) {
    char path[64], extra[160];
    uint32_t hash = 2166136261u;
    for (uint32_t i = 0; i < size; i++) hash = (hash ^ ((const unsigned char *)bytes)[i]) * 16777619u;
    (void)snprintf(path, sizeof(path), "host0:/mpy_%s.bin", name);
    SceUID fd = sceIoOpen(path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
    int wrote = fd >= 0 ? sceIoWrite(fd, bytes, size) : fd;
    if (fd >= 0) (void)sceIoClose(fd);
    (void)snprintf(extra, sizeof(extra), "bytes=%u fnv=0x%08x wrote=%d", (unsigned int)size, (unsigned int)hash,
                   wrote);
    char step[48];
    (void)snprintf(step, sizeof(step), "dump-%s", name);
    mpy_rc(emulated, step, 0, extra);
}

static SceInt32 mpy_ring_cb(ScePVoid data, SceInt32 packets, ScePVoid param) {
    (void)param;
    SceInt32 done = 0;
    while (done < packets && s_mpy_cursor + 2048u <= s_mpy_file_bytes) {
        memcpy((unsigned char *)data + (uint32_t)done * 2048u, s_mpy_file + s_mpy_cursor, 2048u);
        s_mpy_cursor += 2048u;
        done++;
    }
    return done;
}

static void mpy_csc_buf(int emulated, SceMpeg *mpeg, void *ycbcr, const char *name, SceInt32 x, SceInt32 y,
                        SceInt32 w, SceInt32 h, SceInt32 frame_width, int dump) {
    SceInt32 range[4] __attribute__((aligned(16))) = {x, y, w, h};
    char step[48], extra[96];
    memset(s_mpy_dest, 0x5a, sizeof(s_mpy_dest));
    sceKernelDcacheWritebackInvalidateAll();
    (void)snprintf(step, sizeof(step), "csc-%s", name);
    probe_step(emulated, "mpeg-ycbcr", step);
    const int rc = sceMpegAvcCsc(mpeg, ycbcr, range, frame_width, s_mpy_dest);
    sceKernelDcacheWritebackInvalidateAll();
    (void)snprintf(extra, sizeof(extra), "x=%d y=%d w=%d h=%d fw=%d", (int)x, (int)y, (int)w, (int)h,
                   (int)frame_width);
    mpy_rc(emulated, step, rc, extra);
    if (dump && rc == 0) mpy_dump(emulated, name, s_mpy_dest, MPY_DEST_BYTES);
}

static void mpy_csc(int emulated, SceMpeg *mpeg, const char *name, SceInt32 x, SceInt32 y, SceInt32 w, SceInt32 h,
                    SceInt32 frame_width, int dump) {
    mpy_csc_buf(emulated, mpeg, s_mpy_ycbcr, name, x, y, w, h, frame_width, dump);
}

/* A call that was not made because an earlier call of the same mode was refused or its result unusable. The
   record still exists and carries that earlier call's return value (-1 when the probe itself held the call
   back, which no PSP return value is). */
static void mpy_not_called(int emulated, const char *step, int rc, const char *why) {
    char extra[64];
    (void)snprintf(extra, sizeof(extra), "not-called=%s", why);
    mpy_rc(emulated, step, rc, extra);
}

/* #302: on a PSP the second sceMpegAvcDecodeYCbCr of mode 3 never returned (boot 145, 2026-11-07: the first
   call returned 0, the second blocked until the runner was contained). Every decode of modes 2 and 3 therefore
   runs in a helper thread that main waits for with a timeout. A call still running at the deadline is recorded
   (result 0x800201a8, the kernel's wait-timeout code, and blocked=1) and sets s_mpy_blocked: the library is
   then in an unknown state, so no later MPEG call is made (no stop, CSC, free, unregist, delete, ringbuffer
   destruct, finish or module unload) and the case parks. The stuck thread is left alone. */
#define MPY_DECODE_DEADLINE_US 3000000u
#define MPY_WAIT_TIMEOUT 0x800201a8
typedef struct {
    SceMpeg *mpeg;
    SceMpegAu *au;
    void **ptr;
    SceInt32 *init;
    volatile int rc;
    volatile int done;
} MpyDecodeArgs;
static volatile int s_mpy_blocked;

static int mpy_decode_thread(SceSize args, void *argp) {
    MpyDecodeArgs *a = *(MpyDecodeArgs **)argp;
    (void)args;
    a->rc = sceMpegAvcDecodeYCbCr(a->mpeg, a->au, a->ptr, a->init);
    a->done = 1;
    return 0;
}

/* Returns the decode's result, or MPY_WAIT_TIMEOUT with s_mpy_blocked set when it did not return in time. */
static int mpy_decode_bounded(SceMpeg *mpeg, SceMpegAu *au, void **ptr, SceInt32 *init) {
    static MpyDecodeArgs a;
    a.mpeg = mpeg;
    a.au = au;
    a.ptr = ptr;
    a.init = init;
    a.rc = -1;
    a.done = 0;
    const SceUID thid = sceKernelCreateThread("mpy-decode", mpy_decode_thread, 0x20, 0x10000, 0, NULL);
    if (thid < 0) return thid;
    MpyDecodeArgs *arg = &a;
    if (sceKernelStartThread(thid, sizeof(arg), &arg) < 0) {
        (void)sceKernelDeleteThread(thid);
        return -1;
    }
    SceUInt timeout = MPY_DECODE_DEADLINE_US;
    const int wait = sceKernelWaitThreadEnd(thid, &timeout);
    if (!a.done) {
        s_mpy_blocked = 1;
        (void)wait;
        return MPY_WAIT_TIMEOUT;
    }
    (void)sceKernelDeleteThread(thid);
    return a.rc;
}

/* One YCbCr mode beyond mode 1 (#302), with the fresh ringbuffer and stream supplied by
   mpy_ycbcr_mode_fresh: size query at the stream's geometry, InitYCbCr, decode calls up to the first picture
   (the decoder runs one unit behind, so the second call yields it), the buffer from its header through the
   queried size plus 64 bytes (as mode 1's dump), one full-picture CSC into the 8888 destination, and the stop.
   A refusal keeps its own return value in every later record of the mode. */
static void mpy_ycbcr_mode(int emulated, SceMpeg *mpeg, SceMpegStream *stream, SceInt32 mode, SceInt32 pic_w,
                           SceInt32 pic_h) {
    char step[48], name[32], extra[200];
    unsigned char *const buf = s_mpy_ycbcr_x;
    SceInt32 size = -1;
    (void)snprintf(step, sizeof(step), "m%d-qsize", (int)mode);
    probe_step(emulated, "mpeg-ycbcr", step);
    int rc = sceMpegAvcQueryYCbCrSize(mpeg, mode, MPY_W, MPY_H, &size);
    (void)snprintf(extra, sizeof(extra), "size=%d w=%d h=%d", (int)size, MPY_W, MPY_H);
    mpy_rc(emulated, step, rc, extra);
    const int size_ok = rc == 0 && size > 0 && (uint32_t)size + 64u <= MPY_YCBCR_X_CAP;
    int carried = rc != 0 ? rc : -1; /* the return value the records of calls not made carry */
    const char *why = rc != 0 ? "query-refused" : "size-unusable";
    int inited = 0;

    (void)snprintf(step, sizeof(step), "m%d-init", (int)mode);
    if (size_ok) {
        memset(buf, 0xa5, MPY_YCBCR_X_CAP);
        sceKernelDcacheWritebackInvalidateAll();
        probe_step(emulated, "mpeg-ycbcr", step);
        rc = sceMpegAvcInitYCbCr(mpeg, mode, MPY_W, MPY_H, buf);
        sceKernelDcacheWritebackInvalidateAll();
        (void)snprintf(extra, sizeof(extra), "size=%d", (int)size);
        mpy_rc(emulated, step, rc, extra);
        inited = 1;
        if (rc != 0) {
            carried = rc;
            why = "init-refused";
        }
    } else {
        mpy_not_called(emulated, step, carried, why);
    }
    const int init_ok = inited && rc == 0;

    SceInt32 init = 0;
    void *ptr = buf;
    int calls = 0, last_rc = -1;
    if (init_ok) {
        for (int iter = 0; iter < 8 * MPY_MODE_MAX_CALLS && calls < MPY_MODE_MAX_CALLS && init == 0; iter++) {
            const SceInt32 avail = sceMpegRingbufferAvailableSize(&s_mpy_rb);
            if (avail > 0) (void)sceMpegRingbufferPut(&s_mpy_rb, avail, avail);
            SceInt32 attr = -1;
            if (sceMpegGetAvcAu(mpeg, stream, &s_mpy_au, &attr) != 0) {
                if (s_mpy_cursor + 2048u > s_mpy_file_bytes && avail <= 0) break;
                continue;
            }
            (void)snprintf(step, sizeof(step), "m%d-decode%d", (int)mode, calls);
            probe_step(emulated, "mpeg-ycbcr", step);
            last_rc = mpy_decode_bounded(mpeg, &s_mpy_au, &ptr, &init);
            (void)snprintf(extra, sizeof(extra), "init=%d pts=0x%08x%08x au_size=%u blocked=%d", (int)init,
                           (unsigned int)s_mpy_au.iPtsMSB, (unsigned int)s_mpy_au.iPts,
                           (unsigned int)s_mpy_au.iAuSize, (int)s_mpy_blocked);
            mpy_rc(emulated, step, last_rc, extra);
            calls++;
            if (last_rc != 0) break;
        }
        sceKernelDcacheWritebackInvalidateAll();
        if (last_rc != 0) {
            carried = last_rc;
            why = s_mpy_blocked ? "decode-blocked" : calls ? "decode-refused" : "no-access-unit";
        } else if (init == 0) {
            carried = -1;
            why = "no-picture";
        }
        (void)snprintf(step, sizeof(step), "m%d-decode-end", (int)mode);
        (void)snprintf(extra, sizeof(extra), "init=%d calls=%d", (int)init, calls);
        mpy_rc(emulated, step, calls ? last_rc : -1, extra);
    } else {
        (void)snprintf(step, sizeof(step), "m%d-decode-end", (int)mode);
        mpy_not_called(emulated, step, carried, why);
    }
    const int picture = init_ok && last_rc == 0 && init != 0;

    (void)snprintf(name, sizeof(name), "ycbcr-m%d-picture", (int)mode);
    if (inited) {
        mpy_dump(emulated, name, buf, (uint32_t)size + 64u);
    } else {
        (void)snprintf(step, sizeof(step), "dump-%s", name);
        mpy_not_called(emulated, step, carried, why);
    }

    (void)snprintf(name, sizeof(name), "m%d-full", (int)mode);
    if (picture) {
        mpy_csc_buf(emulated, mpeg, buf, name, 0, 0, pic_w, pic_h, MPY_STRIDE, 1);
    } else {
        (void)snprintf(step, sizeof(step), "csc-%s", name);
        mpy_not_called(emulated, step, carried, why);
    }

    (void)snprintf(step, sizeof(step), "m%d-decode-stop", (int)mode);
    if (init_ok && !s_mpy_blocked) {
        SceInt32 status = -1;
        probe_step(emulated, "mpeg-ycbcr", step);
        rc = sceMpegAvcDecodeStopYCbCr(mpeg, &ptr, &status);
        (void)snprintf(extra, sizeof(extra), "status=%d", (int)status);
        mpy_rc(emulated, step, rc, extra);
    } else {
        mpy_not_called(emulated, step, carried, why);
    }
}

/* Re-create the ringbuffer, MPEG context and registered stream for one mode. Each run starts at the
   PSMF stream offset, so its first decoded picture does not depend on access units consumed by another mode. */
static void mpy_ycbcr_mode_fresh(int emulated, SceInt32 mode, SceInt32 pic_w, SceInt32 pic_h,
                                 SceInt32 ring_size, SceInt32 mpeg_size) {
    char step[48], extra[200];
    SceMpeg mpeg = NULL;
    SceMpegStream *stream = NULL;
    ScePVoid es = NULL;
    int ring_ready = 0, mpeg_ready = 0;
    SceInt32 offset = -1, stream_size = -1;
    int rc = 0;

    memset(s_mpy_mpeg, 0, sizeof(s_mpy_mpeg));
    memset(s_mpy_ring, 0, sizeof(s_mpy_ring));
    memset(&s_mpy_rb, 0, sizeof(s_mpy_rb));
    memset(&s_mpy_au, 0, sizeof(s_mpy_au));
    s_mpy_cursor = 0;

    (void)snprintf(step, sizeof(step), "m%d-stream-ring-construct", (int)mode);
    probe_step(emulated, "mpeg-ycbcr", step);
    rc = sceMpegRingbufferConstruct(&s_mpy_rb, MPY_PACKETS, s_mpy_ring, ring_size, mpy_ring_cb, NULL);
    mpy_rc(emulated, step, rc, NULL);
    if (rc != 0) goto cleanup;
    ring_ready = 1;

    (void)snprintf(step, sizeof(step), "m%d-stream-create", (int)mode);
    probe_step(emulated, "mpeg-ycbcr", step);
    rc = sceMpegCreate(&mpeg, s_mpy_mpeg, mpeg_size, &s_mpy_rb, MPY_STRIDE, 0, 0);
    mpy_rc(emulated, step, rc, NULL);
    if (rc != 0) goto cleanup;
    mpeg_ready = 1;

    (void)snprintf(step, sizeof(step), "m%d-stream-info", (int)mode);
    probe_step(emulated, "mpeg-ycbcr", step);
    const int rc_off = sceMpegQueryStreamOffset(&mpeg, s_mpy_file, &offset);
    const int rc_size = sceMpegQueryStreamSize(s_mpy_file, &stream_size);
    (void)snprintf(extra, sizeof(extra), "rc_off=0x%08x offset=%d rc_size=0x%08x size=%d",
                   (unsigned int)rc_off, (int)offset, (unsigned int)rc_size, (int)stream_size);
    mpy_rc(emulated, step, rc_off, extra);
    if (rc_off != 0 || rc_size != 0 || offset <= 0 || (uint32_t)offset >= s_mpy_file_bytes) goto cleanup;
    s_mpy_cursor = (uint32_t)offset;

    (void)snprintf(step, sizeof(step), "m%d-stream-regist", (int)mode);
    probe_step(emulated, "mpeg-ycbcr", step);
    stream = sceMpegRegistStream(&mpeg, 0, 0);
    mpy_rc(emulated, step, stream ? 0 : -1, NULL);
    if (!stream) goto cleanup;

    (void)snprintf(step, sizeof(step), "m%d-stream-malloc-es", (int)mode);
    probe_step(emulated, "mpeg-ycbcr", step);
    es = sceMpegMallocAvcEsBuf(&mpeg);
    mpy_rc(emulated, step, es ? 0 : -1, NULL);
    if (!es) goto cleanup;

    (void)snprintf(step, sizeof(step), "m%d-stream-init-au", (int)mode);
    probe_step(emulated, "mpeg-ycbcr", step);
    rc = sceMpegInitAu(&mpeg, es, &s_mpy_au);
    mpy_rc(emulated, step, rc, NULL);
    if (rc != 0) goto cleanup;

    SceMpegAvcMode decode_mode = {-1, SCE_MPEG_AVC_FORMAT_8888};
    (void)snprintf(step, sizeof(step), "m%d-stream-decode-mode", (int)mode);
    probe_step(emulated, "mpeg-ycbcr", step);
    rc = sceMpegAvcDecodeMode(&mpeg, &decode_mode);
    mpy_rc(emulated, step, rc, NULL);
    if (rc != 0) goto cleanup;

    mpy_ycbcr_mode(emulated, &mpeg, stream, mode, pic_w, pic_h);

cleanup:
    if (s_mpy_blocked) {
        /* A decode did not return: the library's state is unknown, so no call below is made. */
        probe_step(emulated, "mpeg-ycbcr", "teardown-skipped-after-blocked-decode");
        return;
    }
    if (es) {
        (void)snprintf(step, sizeof(step), "m%d-stream-free-es", (int)mode);
        probe_step(emulated, "mpeg-ycbcr", step);
        sceMpegFreeAvcEsBuf(&mpeg, es);
    }
    if (stream) {
        (void)snprintf(step, sizeof(step), "m%d-stream-unregist", (int)mode);
        probe_step(emulated, "mpeg-ycbcr", step);
        sceMpegUnRegistStream((SceMpeg)&mpeg, stream);
    }
    if (mpeg_ready) {
        (void)snprintf(step, sizeof(step), "m%d-stream-delete", (int)mode);
        probe_step(emulated, "mpeg-ycbcr", step);
        sceMpegDelete(&mpeg);
    }
    if (ring_ready) {
        (void)snprintf(step, sizeof(step), "m%d-stream-ring-destruct", (int)mode);
        probe_step(emulated, "mpeg-ycbcr", step);
        sceMpegRingbufferDestruct(&s_mpy_rb);
    }
}

static void run_mpeg_ycbcr(int emulated) {
    char extra[200];
    SceInt32 fresh_ring_size = 0, fresh_mpeg_size = 0, fresh_pic_w = 0, fresh_pic_h = 0;
    int fresh_sizes_ready = 0, fresh_mode_ready = 0;
    probe_step(emulated, "mpeg-ycbcr", "read-input");
    SceUID fd = sceIoOpen(MPY_INPUT_PATH, PSP_O_RDONLY, 0);
    if (fd >= 0) {
        while (s_mpy_file_bytes < MPY_FILE_CAP) {
            const int n = sceIoRead(fd, s_mpy_file + s_mpy_file_bytes, MPY_FILE_CAP - s_mpy_file_bytes);
            if (n <= 0) break;
            s_mpy_file_bytes += (uint32_t)n;
        }
        (void)sceIoClose(fd);
    }
    (void)snprintf(extra, sizeof(extra), "bytes=%u magic_ok=%d", (unsigned int)s_mpy_file_bytes,
                   s_mpy_file_bytes >= 2048u && memcmp(s_mpy_file, "PSMF", 4) == 0);
    mpy_rc(emulated, "input", fd < 0 ? fd : 0, extra);
    if (fd < 0 || s_mpy_file_bytes < (64u << 10) || memcmp(s_mpy_file, "PSMF", 4) != 0) goto park;

    probe_step(emulated, "mpeg-ycbcr", "load-avcodec");
    int rc = sceUtilityLoadAvModule(PSP_AV_MODULE_AVCODEC);
    mpy_rc(emulated, "load-avcodec", rc, NULL);
    if (rc != 0) goto park;
    probe_step(emulated, "mpeg-ycbcr", "load-mpegbase");
    rc = sceUtilityLoadAvModule(PSP_AV_MODULE_MPEGBASE);
    mpy_rc(emulated, "load-mpegbase", rc, NULL);
    if (rc != 0) goto unload_avcodec;
    probe_step(emulated, "mpeg-ycbcr", "init");
    rc = sceMpegInit();
    mpy_rc(emulated, "init", rc, NULL);
    if (rc != 0) goto unload_mpeg;

    {
        SceMpeg mpeg = NULL;
        const SceInt32 ring_size = sceMpegRingbufferQueryMemSize(MPY_PACKETS);
        const SceInt32 mpeg_size = sceMpegQueryMemSize(0);
        (void)snprintf(extra, sizeof(extra), "ring_size=%d mpeg_size=%d", (int)ring_size, (int)mpeg_size);
        mpy_rc(emulated, "query-mem", 0, extra);
        if (ring_size <= 0 || (uint32_t)ring_size > MPY_RING_CAP || mpeg_size <= 0 ||
            (uint32_t)mpeg_size > MPY_MPEG_CAP)
            goto finish;
        fresh_ring_size = ring_size;
        fresh_mpeg_size = mpeg_size;
        fresh_sizes_ready = 1;
        probe_step(emulated, "mpeg-ycbcr", "ring-construct");
        rc = sceMpegRingbufferConstruct(&s_mpy_rb, MPY_PACKETS, s_mpy_ring, ring_size, mpy_ring_cb, NULL);
        mpy_rc(emulated, "ring-construct", rc, NULL);
        if (rc != 0) goto finish;
        probe_step(emulated, "mpeg-ycbcr", "create");
        rc = sceMpegCreate(&mpeg, s_mpy_mpeg, mpeg_size, &s_mpy_rb, MPY_STRIDE, 0, 0);
        mpy_rc(emulated, "create", rc, NULL);
        if (rc != 0) goto ring_destruct;

        SceInt32 offset = -1, stream_size = -1;
        const int rc_off = sceMpegQueryStreamOffset(&mpeg, s_mpy_file, &offset);
        const int rc_size = sceMpegQueryStreamSize(s_mpy_file, &stream_size);
        (void)snprintf(extra, sizeof(extra), "rc_off=0x%08x offset=%d rc_size=0x%08x size=%d",
                       (unsigned int)rc_off, (int)offset, (unsigned int)rc_size, (int)stream_size);
        mpy_rc(emulated, "stream-info", 0, extra);
        if (rc_off != 0 || offset <= 0 || (uint32_t)offset >= s_mpy_file_bytes) goto delete_mpeg;
        s_mpy_cursor = (uint32_t)offset;

        probe_step(emulated, "mpeg-ycbcr", "regist-stream");
        SceMpegStream *stream = sceMpegRegistStream(&mpeg, 0, 0);
        mpy_rc(emulated, "regist-stream", stream ? 0 : -1, NULL);
        if (!stream) goto delete_mpeg;
        ScePVoid es = sceMpegMallocAvcEsBuf(&mpeg);
        mpy_rc(emulated, "malloc-es", es ? 0 : -1, NULL);
        if (!es) goto unregist;
        rc = sceMpegInitAu(&mpeg, es, &s_mpy_au);
        mpy_rc(emulated, "init-au", rc, NULL);
        SceMpegAvcMode mode = {-1, SCE_MPEG_AVC_FORMAT_8888};
        rc = sceMpegAvcDecodeMode(&mpeg, &mode);
        mpy_rc(emulated, "decode-mode", rc, NULL);

        /* Size and init over a matrix of modes and geometries. */
        static const SceInt32 dims[][2] = {
            {480, 272}, {16, 16}, {480, 288}, {496, 272}, {512, 272}, {720, 480}, {15, 16}, {16, 15}, {0, 0},
        };
        static const SceInt32 modes[] = {1, 0, 2, 3, 4, -1};
        for (unsigned m = 0; m < sizeof(modes) / sizeof(modes[0]); m++) {
            for (unsigned d = 0; d < sizeof(dims) / sizeof(dims[0]); d++) {
                SceInt32 size = -1;
                char step[48];
                (void)snprintf(step, sizeof(step), "qsize-m%d-%dx%d", (int)modes[m], (int)dims[d][0],
                               (int)dims[d][1]);
                probe_step(emulated, "mpeg-ycbcr", step);
                rc = sceMpegAvcQueryYCbCrSize(&mpeg, modes[m], dims[d][0], dims[d][1], &size);
                (void)snprintf(extra, sizeof(extra), "size=%d", (int)size);
                mpy_rc(emulated, step, rc, extra);
            }
        }
        SceInt32 ysize = -1;
        rc = sceMpegAvcQueryYCbCrSize(&mpeg, 1, MPY_W, MPY_H, &ysize);
        if (rc != 0 || ysize <= 0 || (uint32_t)ysize > MPY_YCBCR_CAP) goto free_es;
        memset(s_mpy_ycbcr, 0xa5, MPY_YCBCR_CAP);
        sceKernelDcacheWritebackInvalidateAll();
        probe_step(emulated, "mpeg-ycbcr", "init-ycbcr");
        rc = sceMpegAvcInitYCbCr(&mpeg, 1, MPY_W, MPY_H, s_mpy_ycbcr);
        sceKernelDcacheWritebackInvalidateAll();
        mpy_rc(emulated, "init-ycbcr", rc, NULL);
        if (rc != 0) goto free_es;
        mpy_dump(emulated, "ycbcr-after-init", s_mpy_ycbcr, (uint32_t)ysize + 64u);

        /* Feed and decode into the YCbCr buffer up to the target picture; the first few calls and every
           100th are recorded. */
        SceInt32 init = 0;
        void *ycbcr_ptr = s_mpy_ycbcr;
        int aus = 0, pictures = 0;
        for (int iter = 0; iter < 4 * MPY_MAX_AUS && aus < MPY_MAX_AUS && pictures < MPY_TARGET_PICTURE; iter++) {
            const SceInt32 avail = sceMpegRingbufferAvailableSize(&s_mpy_rb);
            if (avail > 0) (void)sceMpegRingbufferPut(&s_mpy_rb, avail, avail);
            SceInt32 attr = -1;
            rc = sceMpegGetAvcAu(&mpeg, stream, &s_mpy_au, &attr);
            if (rc != 0) {
                if (s_mpy_cursor + 2048u > s_mpy_file_bytes && avail <= 0) break;
                continue;
            }
            char step[32];
            (void)snprintf(step, sizeof(step), "decode-ycbcr%d", aus);
            probe_step(emulated, "mpeg-ycbcr", step);
            rc = sceMpegAvcDecodeYCbCr(&mpeg, &s_mpy_au, &ycbcr_ptr, &init);
            if (init) pictures++;
            if (aus < 4 || aus % 100 == 0 || rc != 0 || pictures == MPY_TARGET_PICTURE) {
                (void)snprintf(extra, sizeof(extra), "init=%d pictures=%d pts=0x%08x%08x au_size=%u", (int)init,
                               pictures, (unsigned int)s_mpy_au.iPtsMSB, (unsigned int)s_mpy_au.iPts,
                               (unsigned int)s_mpy_au.iAuSize);
                mpy_rc(emulated, step, rc, extra);
            }
            aus++;
            if (rc != 0) break;
        }
        if (init == 0) goto free_es;
        /* The decoded size, as the buffer's first two words give it in macroblocks. */
        const SceInt32 pic_h = (SceInt32)(((const uint32_t *)s_mpy_ycbcr)[0] * 16u);
        const SceInt32 pic_w = (SceInt32)(((const uint32_t *)s_mpy_ycbcr)[1] * 16u);
        fresh_pic_w = pic_w;
        fresh_pic_h = pic_h;
        fresh_mode_ready = 1;
        sceKernelDcacheWritebackInvalidateAll();
        mpy_dump(emulated, "ycbcr-picture", s_mpy_ycbcr, (uint32_t)ysize + 64u);
        memcpy(s_mpy_ycbcr_copy, s_mpy_ycbcr, (uint32_t)ysize);

        for (unsigned i = 0; i < 32; i++) s_mpy_detail[i] = 0xcafe0000u | i;
        sceKernelDcacheWritebackInvalidateAll();
        probe_step(emulated, "mpeg-ycbcr", "decode-detail");
        rc = sceMpegAvcDecodeDetail(&mpeg, s_mpy_detail);
        sceKernelDcacheWritebackInvalidateAll();
        {
            int n = snprintf(extra, sizeof(extra), "w=");
            for (unsigned i = 0; i < 16 && n > 0 && n < (int)sizeof(extra) - 10; i++)
                n += snprintf(extra + n, sizeof(extra) - (size_t)n, "%08x%s", (unsigned int)s_mpy_detail[i],
                              i < 15 ? "," : "");
            mpy_rc(emulated, "decode-detail", rc, extra);
        }

        /* CSC of the picture as decoded, of the same buffer with every byte past the first 128 set to
           0x80, and of the decoded buffer with its first 128 bytes cleared. */
        mpy_csc(emulated, &mpeg, "full", 0, 0, pic_w, pic_h, MPY_STRIDE, 1);
        memset(s_mpy_ycbcr + 128, 0x80, (uint32_t)ysize - 128u);
        mpy_csc(emulated, &mpeg, "planes80", 0, 0, pic_w, pic_h, MPY_STRIDE, 1);
        memcpy(s_mpy_ycbcr, s_mpy_ycbcr_copy, (uint32_t)ysize);
        memset(s_mpy_ycbcr, 0, 128);
        mpy_csc(emulated, &mpeg, "head0", 0, 0, pic_w, pic_h, MPY_STRIDE, 1);
        memcpy(s_mpy_ycbcr, s_mpy_ycbcr_copy, (uint32_t)ysize);
        /* The first two plane pointers exchanged: whether CSC reads the planes the header names. */
        {
            uint32_t *hdr = (uint32_t *)s_mpy_ycbcr;
            const uint32_t t = hdr[4];
            hdr[4] = hdr[6];
            hdr[6] = t;
            mpy_csc(emulated, &mpeg, "swap02", 0, 0, pic_w, pic_h, MPY_STRIDE, 1);
            memcpy(s_mpy_ycbcr, s_mpy_ycbcr_copy, (uint32_t)ysize);
        }
        /* Range and stride: a sub-rectangle (dumped), then refusals or clips (results only). */
        mpy_csc(emulated, &mpeg, "sub", 16, 16, 64, 64, MPY_STRIDE, 1);
        mpy_csc(emulated, &mpeg, "x-odd", 1, 0, 64, 64, MPY_STRIDE, 0);
        mpy_csc(emulated, &mpeg, "x16", 16, 0, pic_w - 16, pic_h, MPY_STRIDE, 0);
        mpy_csc(emulated, &mpeg, "w-odd", 0, 0, 63, 64, MPY_STRIDE, 0);
        mpy_csc(emulated, &mpeg, "wide", 0, 0, pic_w + 16, pic_h, MPY_STRIDE, 0);
        mpy_csc(emulated, &mpeg, "tall", 0, 0, pic_w, pic_h + 16, MPY_STRIDE, 0);
        mpy_csc(emulated, &mpeg, "neg", -16, 0, 64, 64, MPY_STRIDE, 0);
        mpy_csc(emulated, &mpeg, "empty", 0, 0, 0, 0, MPY_STRIDE, 0);
        mpy_csc(emulated, &mpeg, "fw480", 0, 0, pic_w, pic_h, 480, 0);
        mpy_csc(emulated, &mpeg, "fw256", 0, 0, pic_w, pic_h, 256, 0);
        /* The range's y origin: the 64x64 window at x 16 with y 0, 1, 32 and 160 (its bottom on the
           picture's last row), 161 and 200 (past it) and -16, an odd height, and full-width ranges
           from y 16. Every successful one is dumped, so where its rows came from and where they
           landed in the destination can both be read. */
        mpy_csc(emulated, &mpeg, "sub-y0", 16, 0, 64, 64, MPY_STRIDE, 1);
        mpy_csc(emulated, &mpeg, "sub-y1", 16, 1, 64, 64, MPY_STRIDE, 1);
        mpy_csc(emulated, &mpeg, "sub-y32", 16, 32, 64, 64, MPY_STRIDE, 1);
        mpy_csc(emulated, &mpeg, "sub-y160", 16, 160, 64, 64, MPY_STRIDE, 1);
        mpy_csc(emulated, &mpeg, "sub-y161", 16, 161, 64, 64, MPY_STRIDE, 1);
        mpy_csc(emulated, &mpeg, "sub-y200", 16, 200, 64, 64, MPY_STRIDE, 1);
        mpy_csc(emulated, &mpeg, "sub-yneg", 16, -16, 64, 64, MPY_STRIDE, 1);
        mpy_csc(emulated, &mpeg, "sub-h-odd", 16, 16, 64, 63, MPY_STRIDE, 1);
        mpy_csc(emulated, &mpeg, "y16-hrest", 0, 16, pic_w, pic_h - 16, MPY_STRIDE, 1);
        mpy_csc(emulated, &mpeg, "y16-hfull", 0, 16, pic_w, pic_h, MPY_STRIDE, 1);
        /* The 16-bit pixel formats: the decode mode switched to 5650, 5551 and 4444 in turn, one
           64x64 window each, then back to 8888. */
        for (int format = 0; format <= 3; format++) {
            SceMpegAvcMode mode16 = {-1, format == 3 ? SCE_MPEG_AVC_FORMAT_8888 : format};
            char step[32];
            (void)snprintf(step, sizeof(step), "decode-mode-f%d", format);
            probe_step(emulated, "mpeg-ycbcr", step);
            rc = sceMpegAvcDecodeMode(&mpeg, &mode16);
            mpy_rc(emulated, step, rc, NULL);
            if (format < 3) {
                (void)snprintf(step, sizeof(step), "f%d", format);
                mpy_csc(emulated, &mpeg, step, 0, 0, 64, 64, MPY_STRIDE, 1);
            }
        }

        /* One direct sceMpegAvcDecode of the following pictures into the destination buffer. */
        SceInt32 init2 = 0;
        void *dest_ptr = s_mpy_dest;
        memset(s_mpy_dest, 0x5a, sizeof(s_mpy_dest));
        sceKernelDcacheWritebackInvalidateAll();
        for (int iter = 0; iter < 4 * MPY_MAX_AUS && aus < MPY_MAX_AUS + 64 && init2 == 0; iter++) {
            const SceInt32 avail = sceMpegRingbufferAvailableSize(&s_mpy_rb);
            if (avail > 0) (void)sceMpegRingbufferPut(&s_mpy_rb, avail, avail);
            SceInt32 attr = -1;
            if (sceMpegGetAvcAu(&mpeg, stream, &s_mpy_au, &attr) != 0) {
                if (s_mpy_cursor + 2048u > s_mpy_file_bytes && avail <= 0) break;
                continue;
            }
            char step[32];
            (void)snprintf(step, sizeof(step), "avc-decode%d", aus);
            probe_step(emulated, "mpeg-ycbcr", step);
            rc = sceMpegAvcDecode(&mpeg, &s_mpy_au, MPY_STRIDE, &dest_ptr, &init2);
            (void)snprintf(extra, sizeof(extra), "init=%d pts=0x%08x%08x", (int)init2,
                           (unsigned int)s_mpy_au.iPtsMSB, (unsigned int)s_mpy_au.iPts);
            mpy_rc(emulated, step, rc, extra);
            aus++;
            if (rc != 0) break;
        }
        sceKernelDcacheWritebackInvalidateAll();
        if (init2) mpy_dump(emulated, "avc-decode", s_mpy_dest, MPY_DEST_BYTES);

        SceInt32 status = -1;
        /* Like sceMpegAvcDecodeYCbCr it takes the address of the buffer pointer: given the buffer itself
           (this case before 2026-10-31) the call never returned. */
        probe_step(emulated, "mpeg-ycbcr", "decode-stop-ycbcr");
        rc = sceMpegAvcDecodeStopYCbCr(&mpeg, &ycbcr_ptr, &status);
        (void)snprintf(extra, sizeof(extra), "status=%d", (int)status);
        mpy_rc(emulated, "decode-stop-ycbcr", rc, extra);
        status = -1;
        probe_step(emulated, "mpeg-ycbcr", "decode-stop");
        rc = sceMpegAvcDecodeStop(&mpeg, MPY_STRIDE, &dest_ptr, &status);
        (void)snprintf(extra, sizeof(extra), "status=%d", (int)status);
        mpy_rc(emulated, "decode-stop", rc, extra);

free_es:
        probe_step(emulated, "mpeg-ycbcr", "free-es");
        sceMpegFreeAvcEsBuf(&mpeg, es);
        mpy_rc(emulated, "free-es", 0, NULL);
unregist:
        probe_step(emulated, "mpeg-ycbcr", "unregist");
        /* PSPSDK declares the handle by value; the library takes the handle's address like every other call. */
        sceMpegUnRegistStream((SceMpeg)&mpeg, stream);
delete_mpeg:
        probe_step(emulated, "mpeg-ycbcr", "delete");
        sceMpegDelete(&mpeg);
ring_destruct:
        probe_step(emulated, "mpeg-ycbcr", "ring-destruct");
        sceMpegRingbufferDestruct(&s_mpy_rb);
    }
    /* Each added mode uses a fresh ringbuffer and MPEG context, with its cursor reset to the PSMF offset. */
    if (fresh_sizes_ready && fresh_mode_ready) {
        for (SceInt32 ycbcr_mode = 2; ycbcr_mode <= 3 && !s_mpy_blocked; ycbcr_mode++)
            mpy_ycbcr_mode_fresh(emulated, ycbcr_mode, fresh_pic_w, fresh_pic_h, fresh_ring_size,
                                 fresh_mpeg_size);
    }
    if (s_mpy_blocked) goto park;   /* no sceMpegFinish or module unload while a decode is stuck */
finish:
    probe_step(emulated, "mpeg-ycbcr", "finish");
    sceMpegFinish();
unload_mpeg:
    probe_step(emulated, "mpeg-ycbcr", "unload-mpegbase");
    mpy_rc(emulated, "unload-mpegbase", sceUtilityUnloadAvModule(PSP_AV_MODULE_MPEGBASE), NULL);
unload_avcodec:
    probe_step(emulated, "mpeg-ycbcr", "unload-avcodec");
    mpy_rc(emulated, "unload-avcodec", sceUtilityUnloadAvModule(PSP_AV_MODULE_AVCODEC), NULL);
park:
    probe_step(emulated, "mpeg-ycbcr", "park");
    /* Normal teardown: parks until PSPLink modstop. Returning from main would drop PSPLink to the XMB. */
    probe_teardown(emulated);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_INIT
#include <pspsascore.h>
#include <psputility_avmodules.h>
/* #1595: what __sceSasInit returns when the core is already initialized. A game can stop its mixer thread
   for a movie and call __sceSasInit again on the same core, with no exit call in between (sceSasCore exports
   none). Cells: init, the same init again, a re-init with other parameters (and what the getters then
   report), an init of a second core, a re-init over a voice that is playing (end flag before and after), and
   a misaligned core after init. Synthetic VAG data only. Ends in the normal teardown. */
#define SAS_INIT_GRAIN 256
#define SAS_INIT_VAG_BLOCKS 64u
static SceSasCore s_sas_core_a __attribute__((aligned(64)));
static SceSasCore s_sas_core_b __attribute__((aligned(64)));
static unsigned char s_sas_vag[SAS_INIT_VAG_BLOCKS * 16u] __attribute__((aligned(64)));
static short s_sas_out[2048 * 2] __attribute__((aligned(64)));

static void sas_result(int emulated, const char *step, int rc) {
    char line[200];
    const int used = snprintf(line, sizeof(line),
                              "NAKAGAWA_PSP_TEST schema=1 test_id=PSP-SAS-001 case_id=sas-%s "
                              "status=RC result=0x%08x\n",
                              step, (unsigned int)rc);
    if (used > 0 && (size_t)used < sizeof(line)) {
        probe_emit_durable(emulated, line, (size_t)used);
    }
}

static int sas_init(SceSasCore *core, int grain, int voices, int mode) {
    return __sceSasInit(core, grain, voices, (PspSasOutputModes)mode, PSP_SAS_SAMPLE_RATE);
}

static void run_sas_init(int emulated) {
    /* Non-silent ADPCM: filter 0, shift 0, alternating nibbles; flags 0 until the last block, which ends. */
    for (uint32_t b = 0; b < SAS_INIT_VAG_BLOCKS; b++) {
        unsigned char *blk = s_sas_vag + b * 16u;
        blk[0] = 0x00;
        blk[1] = b + 1u == SAS_INIT_VAG_BLOCKS ? 0x01 : 0x00;
        for (int i = 2; i < 16; i++) blk[i] = 0x71;
    }
    probe_step(emulated, "sas-init", "load-avcodec");
    const int avcodec_rc = sceUtilityLoadAvModule(PSP_AV_MODULE_AVCODEC);
    sas_result(emulated, "load-avcodec", avcodec_rc);
    probe_step(emulated, "sas-init", "load-sascore");
    const int sascore_rc = sceUtilityLoadAvModule(PSP_AV_MODULE_SASCORE);
    sas_result(emulated, "load-sascore", sascore_rc);
    if (sascore_rc == 0) {
        probe_step(emulated, "sas-init", "init-a");
        sas_result(emulated, "init-a", sas_init(&s_sas_core_a, SAS_INIT_GRAIN, 32, 0));
        sas_result(emulated, "grain-a", __sceSasGetGrain(&s_sas_core_a));
        probe_step(emulated, "sas-init", "reinit-a-same");
        sas_result(emulated, "reinit-a-same", sas_init(&s_sas_core_a, SAS_INIT_GRAIN, 32, 0));
        probe_step(emulated, "sas-init", "reinit-a-other");
        sas_result(emulated, "reinit-a-other", sas_init(&s_sas_core_a, 512, 16, 1));
        sas_result(emulated, "grain-a-after-other", __sceSasGetGrain(&s_sas_core_a));
        sas_result(emulated, "outputmode-a-after-other", __sceSasGetOutputmode(&s_sas_core_a));
        probe_step(emulated, "sas-init", "init-b");
        sas_result(emulated, "init-b", sas_init(&s_sas_core_b, SAS_INIT_GRAIN, 32, 0));
        sas_result(emulated, "grain-b", __sceSasGetGrain(&s_sas_core_b));
        sas_result(emulated, "grain-a-after-b", __sceSasGetGrain(&s_sas_core_a));
        probe_step(emulated, "sas-init", "reinit-a-playing");
        sas_result(emulated, "reinit-a-base", sas_init(&s_sas_core_a, SAS_INIT_GRAIN, 32, 0));
        sas_result(emulated, "setvoice-a0", __sceSasSetVoice(&s_sas_core_a, 0, s_sas_vag, sizeof(s_sas_vag), 0));
        sas_result(emulated, "keyon-a0", __sceSasSetKeyOn(&s_sas_core_a, 0));
        sas_result(emulated, "core-a-1", __sceSasCore(&s_sas_core_a, s_sas_out));
        sas_result(emulated, "endflag-a-playing", (int)__sceSasGetEndFlag(&s_sas_core_a));
        sas_result(emulated, "envelope-a0-playing", __sceSasGetEnvelopeHeight(&s_sas_core_a, 0));
        sas_result(emulated, "reinit-a-over-voice", sas_init(&s_sas_core_a, SAS_INIT_GRAIN, 32, 0));
        sas_result(emulated, "endflag-a-after-reinit", (int)__sceSasGetEndFlag(&s_sas_core_a));
        sas_result(emulated, "envelope-a0-after-reinit", __sceSasGetEnvelopeHeight(&s_sas_core_a, 0));
        sas_result(emulated, "core-a-2", __sceSasCore(&s_sas_core_a, s_sas_out));
        sas_result(emulated, "endflag-a-after-core", (int)__sceSasGetEndFlag(&s_sas_core_a));
        probe_step(emulated, "sas-init", "init-misaligned");
        sas_result(emulated, "init-misaligned",
                   sas_init((SceSasCore *)((unsigned char *)&s_sas_core_b + 4), SAS_INIT_GRAIN, 32, 0));
    }
    probe_step(emulated, "sas-init", "park");
    /* Normal teardown: parks until PSPLink modstop. Returning from main would drop PSPLink to the XMB. The AV
       modules stay loaded; sceSasCore has no exit call and unloading under an initialized core is not measured
       here. */
    probe_teardown(emulated);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_ADSR
#include <pspsascore.h>
#include <psputility_avmodules.h>
/* #1296: the envelope __sceSasSetSimpleADSR builds, read back with __sceSasGetEnvelopeHeight
   once per grain. One core (grain 256, 32 voices, output mode 0), one looping synthetic VAG
   voice. For each bitfield pair below: re-init the core, SetVoice, SetVolume, SetSimpleADSR,
   KeyOn, then SAS_ADSR_ON_GRAINS calls of __sceSasCore with the height read after each; KeyOff;
   then SAS_ADSR_OFF_GRAINS more calls, height after each. The pairs cover the attack curves
   (bit 15: linear and bent), decay rates (bits 4-7) and sustain levels (bits 0-3) of the first
   word, and the sustain curves (bits 14-15), sustain rates (bits 6-13), release curves (bit 5)
   and release rates (bits 0-4) of the second, each at a slow and a fast rate, plus the rate
   values the field layout makes special (attack 0x7f, decay 0, sustain 0x7f, release 30 and
   31). The field layout is PPSSPP's (Core/HW/SasAudio.cpp, a behaviour reference); the PSP's
   answer is what this case records.

   Records (test_id PSP-SAS-002, status PASS, or SKIP with the same shape when SASCORE does not
   load). PASS means the calls ran and their answers are recorded; nothing is compared on the
   console. The runner's protocol has no RC status, and parse_golden registers this stream:
   - sas-adsr-load (4 words: AVCODEC load, SASCORE load, init, grain).
   - Per SimpleADSR pair N: sas-adsr-pN-calls (11 words: env1, env2, init, SetVoice, SetVolume,
     SetSimpleADSR, KeyOn, the height before the first __sceSasCore, KeyOff, the end flag after
     the last, the height read before KeyOn), then sas-adsr-pN-hKK, KK = 00..3f, 16 heights
     each: grain 16*KK+i, where grains 0..639 follow KeyOn and 640..1023 follow KeyOff.
   - The __sceSasSetADSRmode table (k_sas_adsr_mode_rows), row NN: sas-adsr-mNN-calls (16 words:
     mask, attack, decay, sustain and release curves as passed, init, SetVoice, SetVolume, the
     baseline SetADSRmode, SetADSR, SetSL, the row's SetADSRmode, KeyOn, the height after KeyOn,
     KeyOff, the height before KeyOn), then sas-adsr-mNN-h (16 heights: 8 grains after KeyOn, 8
     after KeyOff). The baseline curves and rates are set first, so an invalid call that changes
     nothing leaves the baseline's heights.
   - The explicit-curve runs (k_sas_adsr_runs: an exponent attack, a sustain level on and off a
     step boundary, and the SimpleADSR pairs p1 and p2 again at grain 64): sas-adsr-<name>-calls
     (16 words: grain, init, SetVoice, SetVolume, SetSimpleADSR or SetADSRmode, SetADSR, SetSL,
     KeyOn, the height after KeyOn, KeyOff, the end flag, the height before KeyOn, the grains on
     and off, 0, 0), then sas-adsr-<name>-hKK, 16 heights each.
   - sas-adsr-done (out0: the record count before it), status PASS: the run completed.
   Heights are buffered and written after each run's last grain, so the host0 writes never fall
   between two grains. Synthetic VAG data only. Ends in the normal teardown. */
#define SAS_ADSR_GRAIN 256
#define SAS_ADSR_VAG_BLOCKS 64u
#define SAS_ADSR_ON_GRAINS 640u
#define SAS_ADSR_OFF_GRAINS 384u
#define SAS_ADSR_GRAINS (SAS_ADSR_ON_GRAINS + SAS_ADSR_OFF_GRAINS)
#define SAS_ADSR_ROW_WORDS 16u
#define SAS_ADSR_ROWS (SAS_ADSR_GRAINS / SAS_ADSR_ROW_WORDS)
#define SAS_ADSR_CALL_WORDS 11u
#define SAS_ADSR_WIDE_WORDS 16u
#define SAS_ADSR_TEST_ID "PSP-SAS-002"
#define SAS_ADSR_LINE_MAX 640
_Static_assert(SAS_ADSR_GRAINS % SAS_ADSR_ROW_WORDS == 0u, "whole height rows");
/* The longest record (16 words, the longest case_id below 40 bytes, status SKIP) fits the line
   buffer, so sas_adsr_record never drops one. */
_Static_assert(sizeof("NAKAGAWA_PSP_TEST schema=1 test_id=" SAS_ADSR_TEST_ID " case_id= status=SKIP "
                      "result=0x00000000") + 40u + SAS_ADSR_WIDE_WORDS * sizeof(" out15=0x00000000") + 2u
                   <= SAS_ADSR_LINE_MAX, "a sas-adsr record fits its line buffer");

/* {env1, env2}. Comments give PPSSPP's decoding: attack curve/rate, decay rate, sustain level;
   sustain curve/rate, release curve/rate. */
static const uint32_t k_sas_adsr_pairs[][2] = {
    /* p0: linear 0x10 (fast), decay 0xc, level 7; linear decrease 0x40; linear 0x0a (fast) */
    {0x10c7u, 0x500au},
    /* p1: linear 0x30, decay 0xf (slow), level 0xb; linear increase 0x40; exponential 0x0c */
    {0x30fbu, 0x102cu},
    /* p2: bent 0x30, decay 8, level 3; bent 0x40; linear 0x0e (slow) */
    {0xb083u, 0x900eu},
    /* p3: linear 0x40 (slow), decay 0xc, level 0xf; exponential decrease 0x20; exponential 0x10 (slow) */
    {0x40cfu, 0xc830u},
    /* p4: bent 0x38 (slow), decay 0, level 0; linear decrease 0x7f; linear 31 */
    {0xb800u, 0x5fdfu},
    /* p5: linear 0x00 (fastest), decay 4 (fast), level 9; linear decrease 0x20 (fast); linear 30 */
    {0x0049u, 0x481eu},
    /* p6: linear 0x7f, decay 0, level 0xf; linear increase 0; exponential 0x0c */
    {0x7f0fu, 0x002cu},
    /* p7: linear 0x20, decay 0xa, level 5; bent 0x30; exponential 4 (fast) */
    {0x20a5u, 0x8c24u},
    /* p8: sustain to zero before KeyOff: linear 0x10, decay 0, level 0xf; linear decrease 0x44
       (measured 2026-11-05: the height reaches 0 at grain 585 of 640, and KeyOff then returns
       0x80420016); linear 0x0a, released from zero */
    {0x100fu, 0x510au},
};
#define SAS_ADSR_PAIRS (sizeof(k_sas_adsr_pairs) / sizeof(k_sas_adsr_pairs[0]))

static SceSasCore s_sas_adsr_core __attribute__((aligned(64)));
static unsigned char s_sas_adsr_vag[SAS_ADSR_VAG_BLOCKS * 16u] __attribute__((aligned(64)));
static short s_sas_adsr_out[SAS_ADSR_GRAIN * 2] __attribute__((aligned(64)));
static uint32_t s_sas_adsr_heights[SAS_ADSR_GRAINS];
static uint32_t s_sas_adsr_records;

/* The __sceSasSetADSRmode table (#2059 review, B1/F1): every valid curve of each phase under the
   full mask, each phase alone, every invalid curve (attack 1, 3, 5; decay and release 0, 2, 4;
   sustain 6; all 5), an invalid curve in a phase the mask leaves out, and the top bit set on each
   phase. The curve numbers are PSPSDK's PspSasADSRCurveModes; which ones a phase accepts is what
   this records. Measured 2026-11-05 (tests/fixtures/psp_oracle/README.md, sas-adsr): the refusals
   return PSP_SAS_ERROR_ADSR_MODE, 0x80420013, and leave every curve unchanged. */
typedef struct {
    uint32_t mask, attack, decay, sustain, release;
} SasAdsrModeRow;
#define SAS_ADSR_TOP 0x80000000u
static const SasAdsrModeRow k_sas_adsr_mode_rows[] = {
    {0xfu, 0u, 1u, 0u, 1u}, {0xfu, 2u, 1u, 0u, 1u}, {0xfu, 4u, 1u, 0u, 1u},
    {0xfu, 0u, 3u, 0u, 1u}, {0xfu, 0u, 5u, 0u, 1u}, {0xfu, 0u, 1u, 0u, 3u}, {0xfu, 0u, 1u, 0u, 5u},
    {0xfu, 0u, 1u, 1u, 1u}, {0xfu, 0u, 1u, 2u, 1u}, {0xfu, 0u, 1u, 3u, 1u}, {0xfu, 0u, 1u, 4u, 1u},
    {0xfu, 0u, 1u, 5u, 1u},
    {0x1u, 4u, 5u, 3u, 5u}, {0x2u, 4u, 5u, 3u, 5u}, {0x4u, 4u, 5u, 3u, 5u}, {0x8u, 4u, 5u, 3u, 5u},
    {0xfu, 1u, 1u, 0u, 1u}, {0xfu, 3u, 1u, 0u, 1u}, {0xfu, 5u, 1u, 0u, 1u},
    {0xfu, 0u, 0u, 0u, 1u}, {0xfu, 0u, 2u, 0u, 1u}, {0xfu, 0u, 4u, 0u, 1u},
    {0xfu, 0u, 1u, 0u, 0u}, {0xfu, 0u, 1u, 0u, 2u}, {0xfu, 0u, 1u, 0u, 4u},
    {0xfu, 0u, 1u, 6u, 1u}, {0xfu, 5u, 5u, 5u, 5u},
    {0x1u, 0u, 0u, 6u, 0u},
    {0xfu, SAS_ADSR_TOP | 2u, 1u, 0u, 1u}, {0xfu, 0u, SAS_ADSR_TOP | 3u, 0u, 1u},
    {0xfu, 0u, 1u, SAS_ADSR_TOP | 1u, 1u}, {0xfu, 0u, 1u, 0u, SAS_ADSR_TOP | 3u},
};
#define SAS_ADSR_MODE_ROWS (sizeof(k_sas_adsr_mode_rows) / sizeof(k_sas_adsr_mode_rows[0]))
/* The table's baseline: linear attack, decay, sustain and release, rates chosen so each phase spans
   whole grains at grain 256 under a linear model (attack 0x00400000 per sample reaches the top in
   one grain; decay 0x00100000 reaches the level 0x20000000 in two; sustain falls 0x00400000 per
   grain; release 0x00040000 per sample), and the level set with __sceSasSetSL. */
#define SAS_ADSR_BASE_ATTACK 0x00400000
#define SAS_ADSR_BASE_DECAY 0x00100000
#define SAS_ADSR_BASE_SUSTAIN 0x00004000
#define SAS_ADSR_BASE_RELEASE 0x00040000
#define SAS_ADSR_BASE_LEVEL 0x20000000
#define SAS_ADSR_MODE_ON 8u
#define SAS_ADSR_MODE_OFF 8u
_Static_assert(SAS_ADSR_MODE_ON + SAS_ADSR_MODE_OFF == SAS_ADSR_ROW_WORDS, "one height row per mode row");

/* Explicit-curve runs (#2059 review F2-F4). simple != 0 sets env1/env2 with SetSimpleADSR;
   otherwise the curves go through SetADSRmode and the rates and level through SetADSR and SetSL.
   on + off grains must be whole rows of 16 and at most SAS_ADSR_GRAINS. */
typedef struct {
    const char *name;
    uint32_t grain, simple, env1, env2;
    uint32_t attack, decay, sustain, release;
    int rate_a, rate_d, rate_s, rate_r, level;
    uint32_t on, off;
} SasAdsrRun;
static const SasAdsrRun k_sas_adsr_runs[] = {
    /* The exponent attack (curve 4), unreachable through SetSimpleADSR, at a slow rate. */
    {"expatk", 256u, 0u, 0u, 0u, 4u, 1u, 1u, 1u, 0x00020000, 0x00100000, 0, 0x00040000, 0x20000000,
     64u, 16u},
    {"expatk-g64", 64u, 0u, 0u, 0u, 4u, 1u, 1u, 1u, 0x00020000, 0x00100000, 0, 0x00040000, 0x20000000,
     128u, 32u},
    /* The sustain level on a step boundary: linear attack to the top in exactly one grain, linear
       decay from the top to 0x30000000 in exactly one more (256 steps of 0x00100000), sustain rate
       0; then the same with the level half a step lower, so "stop at or below" and "stop below"
       differ. */
    {"bound", 256u, 0u, 0u, 0u, 0u, 1u, 1u, 1u, 0x00400000, 0x00100000, 0, 0x00100000, 0x30000000,
     16u, 16u},
    {"bound-half", 256u, 0u, 0u, 0u, 0u, 1u, 1u, 1u, 0x00400000, 0x00100000, 0, 0x00100000,
     0x30080000, 16u, 16u},
    /* Pairs p1 and p2 again at grain 64, a smaller grain than 256 (the only other size run; no
       smaller grain was tried): with grain 256 a 32- or 33-sample key-on delay looks the same as
       a height read before or after the step; a second divisor tells them apart. */
    {"g64-p1", 64u, 1u, 0x30fbu, 0x102cu, 0u, 0u, 0u, 0u, 0, 0, 0, 0, 0, 128u, 32u},
    {"g64-p2", 64u, 1u, 0xb083u, 0x900eu, 0u, 0u, 0u, 0u, 0, 0, 0, 0, 0, 128u, 32u},
};
#define SAS_ADSR_RUNS (sizeof(k_sas_adsr_runs) / sizeof(k_sas_adsr_runs[0]))

static void sas_adsr_record(int emulated, const char *case_id, const char *status,
                            const uint32_t *out, uint32_t count) {
    char line[SAS_ADSR_LINE_MAX];
    int used = snprintf(line, sizeof(line),
                        "NAKAGAWA_PSP_TEST schema=1 test_id=" SAS_ADSR_TEST_ID " case_id=%s "
                        "status=%s result=0x00000000",
                        case_id, status);
    for (uint32_t i = 0; i < count && used > 0 && used < (int)sizeof(line) - 24; i++) {
        used += snprintf(line + used, sizeof(line) - (size_t)used, " out%u=0x%08x",
                         (unsigned int)i, (unsigned int)out[i]);
    }
    if (used <= 0 || used >= (int)sizeof(line) - 2) return;
    line[used++] = '\n';
    line[used] = '\0';
    s_sas_adsr_records++;
    probe_emit_durable(emulated, line, (size_t)used);
}

static int sas_adsr_init_grain(int grain) {
    return __sceSasInit(&s_sas_adsr_core, grain, 32, PSP_SAS_OUTPUTMODE_STEREO, PSP_SAS_SAMPLE_RATE);
}

static int sas_adsr_init(void) {
    return sas_adsr_init_grain(SAS_ADSR_GRAIN);
}

static void sas_adsr_pair(int emulated, uint32_t pair, int sascore_ok) {
    char case_id[40];
    uint32_t calls[SAS_ADSR_CALL_WORDS];
    const uint32_t env1 = k_sas_adsr_pairs[pair][0];
    const uint32_t env2 = k_sas_adsr_pairs[pair][1];
    for (uint32_t i = 0; i < SAS_ADSR_CALL_WORDS; i++) calls[i] = 0u;
    for (uint32_t g = 0; g < SAS_ADSR_GRAINS; g++) s_sas_adsr_heights[g] = 0u;
    calls[0] = env1;
    calls[1] = env2;
    if (sascore_ok) {
        (void)snprintf(case_id, sizeof(case_id), "pair-%u", (unsigned int)pair);
        probe_step(emulated, "sas-adsr", case_id);
        calls[2] = (uint32_t)sas_adsr_init();
        calls[3] = (uint32_t)__sceSasSetVoice(&s_sas_adsr_core, 0, s_sas_adsr_vag,
                                              (int)sizeof(s_sas_adsr_vag), 1);
        calls[4] = (uint32_t)__sceSasSetVolume(&s_sas_adsr_core, 0, 0x1000, 0x1000, 0, 0);
        calls[5] = (uint32_t)__sceSasSetSimpleADSR(&s_sas_adsr_core, 0, env1, env2);
        calls[10] = (uint32_t)__sceSasGetEnvelopeHeight(&s_sas_adsr_core, 0);
        calls[6] = (uint32_t)__sceSasSetKeyOn(&s_sas_adsr_core, 0);
        calls[7] = (uint32_t)__sceSasGetEnvelopeHeight(&s_sas_adsr_core, 0);
        for (uint32_t g = 0; g < SAS_ADSR_GRAINS; g++) {
            if (g == SAS_ADSR_ON_GRAINS) {
                calls[8] = (uint32_t)__sceSasSetKeyOff(&s_sas_adsr_core, 0);
            }
            (void)__sceSasCore(&s_sas_adsr_core, s_sas_adsr_out);
            s_sas_adsr_heights[g] = (uint32_t)__sceSasGetEnvelopeHeight(&s_sas_adsr_core, 0);
        }
        calls[9] = (uint32_t)__sceSasGetEndFlag(&s_sas_adsr_core);
    }
    const char *status = sascore_ok ? "PASS" : "SKIP";
    (void)snprintf(case_id, sizeof(case_id), "sas-adsr-p%u-calls", (unsigned int)pair);
    sas_adsr_record(emulated, case_id, status, calls, SAS_ADSR_CALL_WORDS);
    for (uint32_t row = 0; row < SAS_ADSR_ROWS; row++) {
        (void)snprintf(case_id, sizeof(case_id), "sas-adsr-p%u-h%02x", (unsigned int)pair,
                       (unsigned int)row);
        sas_adsr_record(emulated, case_id, status, s_sas_adsr_heights + row * SAS_ADSR_ROW_WORDS,
                        SAS_ADSR_ROW_WORDS);
    }
}

static void sas_adsr_mode_row(int emulated, uint32_t idx, int sascore_ok) {
    const SasAdsrModeRow *row = &k_sas_adsr_mode_rows[idx];
    char case_id[40];
    uint32_t calls[SAS_ADSR_WIDE_WORDS];
    uint32_t heights[SAS_ADSR_ROW_WORDS];
    for (uint32_t i = 0; i < SAS_ADSR_WIDE_WORDS; i++) calls[i] = 0u;
    for (uint32_t i = 0; i < SAS_ADSR_ROW_WORDS; i++) heights[i] = 0u;
    calls[0] = row->mask;
    calls[1] = row->attack;
    calls[2] = row->decay;
    calls[3] = row->sustain;
    calls[4] = row->release;
    if (sascore_ok) {
        (void)snprintf(case_id, sizeof(case_id), "mode-%02u", (unsigned int)idx);
        probe_step(emulated, "sas-adsr", case_id);
        calls[5] = (uint32_t)sas_adsr_init();
        calls[6] = (uint32_t)__sceSasSetVoice(&s_sas_adsr_core, 0, s_sas_adsr_vag,
                                              (int)sizeof(s_sas_adsr_vag), 1);
        calls[7] = (uint32_t)__sceSasSetVolume(&s_sas_adsr_core, 0, 0x1000, 0x1000, 0, 0);
        calls[8] = (uint32_t)__sceSasSetADSRmode(&s_sas_adsr_core, 0, PSP_SAS_ADSR_EVERYTHING,
                                                 PSP_SAS_ADSR_CURVE_MODE_LINEAR_INCREASE,
                                                 PSP_SAS_ADSR_CURVE_MODE_LINEAR_DECREASE,
                                                 PSP_SAS_ADSR_CURVE_MODE_LINEAR_DECREASE,
                                                 PSP_SAS_ADSR_CURVE_MODE_LINEAR_DECREASE);
        calls[9] = (uint32_t)__sceSasSetADSR(&s_sas_adsr_core, 0, PSP_SAS_ADSR_EVERYTHING,
                                             SAS_ADSR_BASE_ATTACK, SAS_ADSR_BASE_DECAY,
                                             SAS_ADSR_BASE_SUSTAIN, SAS_ADSR_BASE_RELEASE);
        calls[10] = (uint32_t)__sceSasSetSL(&s_sas_adsr_core, 0, SAS_ADSR_BASE_LEVEL);
        calls[11] = (uint32_t)__sceSasSetADSRmode(&s_sas_adsr_core, 0, row->mask,
                                                  (PspSasADSRCurveModes)(int)row->attack,
                                                  (PspSasADSRCurveModes)(int)row->decay,
                                                  (PspSasADSRCurveModes)(int)row->sustain,
                                                  (PspSasADSRCurveModes)(int)row->release);
        calls[15] = (uint32_t)__sceSasGetEnvelopeHeight(&s_sas_adsr_core, 0);
        calls[12] = (uint32_t)__sceSasSetKeyOn(&s_sas_adsr_core, 0);
        calls[13] = (uint32_t)__sceSasGetEnvelopeHeight(&s_sas_adsr_core, 0);
        for (uint32_t g = 0; g < SAS_ADSR_MODE_ON + SAS_ADSR_MODE_OFF; g++) {
            if (g == SAS_ADSR_MODE_ON) {
                calls[14] = (uint32_t)__sceSasSetKeyOff(&s_sas_adsr_core, 0);
            }
            (void)__sceSasCore(&s_sas_adsr_core, s_sas_adsr_out);
            heights[g] = (uint32_t)__sceSasGetEnvelopeHeight(&s_sas_adsr_core, 0);
        }
    }
    const char *status = sascore_ok ? "PASS" : "SKIP";
    (void)snprintf(case_id, sizeof(case_id), "sas-adsr-m%02u-calls", (unsigned int)idx);
    sas_adsr_record(emulated, case_id, status, calls, SAS_ADSR_WIDE_WORDS);
    (void)snprintf(case_id, sizeof(case_id), "sas-adsr-m%02u-h", (unsigned int)idx);
    sas_adsr_record(emulated, case_id, status, heights, SAS_ADSR_ROW_WORDS);
}

static void sas_adsr_curve_run(int emulated, uint32_t idx, int sascore_ok) {
    const SasAdsrRun *run = &k_sas_adsr_runs[idx];
    char case_id[40];
    uint32_t calls[SAS_ADSR_WIDE_WORDS];
    const uint32_t grains = run->on + run->off;
    if (grains > SAS_ADSR_GRAINS || grains % SAS_ADSR_ROW_WORDS != 0u) {
        /* A table entry outside the height buffer: say so instead of skipping it silently. */
        const uint32_t bad[2] = {run->on, run->off};
        (void)snprintf(case_id, sizeof(case_id), "sas-adsr-%s-calls", run->name);
        sas_adsr_record(emulated, case_id, "ERROR", bad, 2u);
        return;
    }
    for (uint32_t i = 0; i < SAS_ADSR_WIDE_WORDS; i++) calls[i] = 0u;
    for (uint32_t g = 0; g < grains; g++) s_sas_adsr_heights[g] = 0u;
    calls[0] = run->grain;
    calls[12] = run->on;
    calls[13] = run->off;
    if (sascore_ok) {
        probe_step(emulated, "sas-adsr", run->name);
        calls[1] = (uint32_t)sas_adsr_init_grain((int)run->grain);
        calls[2] = (uint32_t)__sceSasSetVoice(&s_sas_adsr_core, 0, s_sas_adsr_vag,
                                              (int)sizeof(s_sas_adsr_vag), 1);
        calls[3] = (uint32_t)__sceSasSetVolume(&s_sas_adsr_core, 0, 0x1000, 0x1000, 0, 0);
        if (run->simple) {
            calls[4] = (uint32_t)__sceSasSetSimpleADSR(&s_sas_adsr_core, 0, run->env1, run->env2);
        } else {
            calls[4] = (uint32_t)__sceSasSetADSRmode(&s_sas_adsr_core, 0, PSP_SAS_ADSR_EVERYTHING,
                                                     (PspSasADSRCurveModes)(int)run->attack,
                                                     (PspSasADSRCurveModes)(int)run->decay,
                                                     (PspSasADSRCurveModes)(int)run->sustain,
                                                     (PspSasADSRCurveModes)(int)run->release);
            calls[5] = (uint32_t)__sceSasSetADSR(&s_sas_adsr_core, 0, PSP_SAS_ADSR_EVERYTHING,
                                                 run->rate_a, run->rate_d, run->rate_s, run->rate_r);
            calls[6] = (uint32_t)__sceSasSetSL(&s_sas_adsr_core, 0, run->level);
        }
        calls[11] = (uint32_t)__sceSasGetEnvelopeHeight(&s_sas_adsr_core, 0);
        calls[7] = (uint32_t)__sceSasSetKeyOn(&s_sas_adsr_core, 0);
        calls[8] = (uint32_t)__sceSasGetEnvelopeHeight(&s_sas_adsr_core, 0);
        for (uint32_t g = 0; g < grains; g++) {
            if (g == run->on) {
                calls[9] = (uint32_t)__sceSasSetKeyOff(&s_sas_adsr_core, 0);
            }
            (void)__sceSasCore(&s_sas_adsr_core, s_sas_adsr_out);
            s_sas_adsr_heights[g] = (uint32_t)__sceSasGetEnvelopeHeight(&s_sas_adsr_core, 0);
        }
        calls[10] = (uint32_t)__sceSasGetEndFlag(&s_sas_adsr_core);
    }
    const char *status = sascore_ok ? "PASS" : "SKIP";
    (void)snprintf(case_id, sizeof(case_id), "sas-adsr-%s-calls", run->name);
    sas_adsr_record(emulated, case_id, status, calls, SAS_ADSR_WIDE_WORDS);
    for (uint32_t row = 0; row < grains / SAS_ADSR_ROW_WORDS; row++) {
        (void)snprintf(case_id, sizeof(case_id), "sas-adsr-%s-h%02x", run->name, (unsigned int)row);
        sas_adsr_record(emulated, case_id, status, s_sas_adsr_heights + row * SAS_ADSR_ROW_WORDS,
                        SAS_ADSR_ROW_WORDS);
    }
}

static void run_sas_adsr(int emulated) {
    /* Non-silent ADPCM: filter 0, shift 0, alternating nibbles. The first block starts the loop
       (flag 0x06) and the last ends it and repeats (0x03), so the voice never runs out of data
       and the envelope alone decides its course. */
    for (uint32_t b = 0; b < SAS_ADSR_VAG_BLOCKS; b++) {
        unsigned char *blk = s_sas_adsr_vag + b * 16u;
        blk[0] = 0x00;
        blk[1] = b == 0u ? 0x06 : (b + 1u == SAS_ADSR_VAG_BLOCKS ? 0x03 : 0x00);
        for (int i = 2; i < 16; i++) blk[i] = 0x71;
    }
    uint32_t load[4] = {0u, 0u, 0u, 0u};
    probe_step(emulated, "sas-adsr", "load-avcodec");
    load[0] = (uint32_t)sceUtilityLoadAvModule(PSP_AV_MODULE_AVCODEC);
    probe_step(emulated, "sas-adsr", "load-sascore");
    load[1] = (uint32_t)sceUtilityLoadAvModule(PSP_AV_MODULE_SASCORE);
    const int sascore_ok = load[1] == 0u;
    if (sascore_ok) {
        probe_step(emulated, "sas-adsr", "init");
        load[2] = (uint32_t)sas_adsr_init();
        load[3] = (uint32_t)__sceSasGetGrain(&s_sas_adsr_core);
    }
    sas_adsr_record(emulated, "sas-adsr-load", "PASS", load, 4u);
    for (uint32_t pair = 0; pair < SAS_ADSR_PAIRS; pair++) {
        sas_adsr_pair(emulated, pair, sascore_ok);
    }
    for (uint32_t row = 0; row < SAS_ADSR_MODE_ROWS; row++) {
        sas_adsr_mode_row(emulated, row, sascore_ok);
    }
    for (uint32_t run = 0; run < SAS_ADSR_RUNS; run++) {
        sas_adsr_curve_run(emulated, run, sascore_ok);
    }
    const uint32_t done[1] = {s_sas_adsr_records};
    /* PASS: the run completed. It is not a correctness verdict; nothing here is compared. */
    sas_adsr_record(emulated, "sas-adsr-done", sascore_ok ? "PASS" : "SKIP", done, 1u);
    /* Unload what this case loaded, newest first, so the runner's post-unload module set equals
       the one before the launch (the 2026-11-10 capture was blocked by the two AV modules left
       loaded). No SAS call follows. Not yet run on a PSP: unloading SASCORE while a SAS core is
       initialised is unmeasured, and the results are not recorded (the stream is unchanged). */
    if (sascore_ok) {
        probe_step(emulated, "sas-adsr", "unload-sascore");
        (void)sceUtilityUnloadAvModule(PSP_AV_MODULE_SASCORE);
    }
    if (load[0] == 0u) {
        probe_step(emulated, "sas-adsr", "unload-avcodec");
        (void)sceUtilityUnloadAvModule(PSP_AV_MODULE_AVCODEC);
    }
    probe_step(emulated, "sas-adsr", "park");
    /* Normal teardown: parks until PSPLink modstop. */
    probe_teardown(emulated);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_MIX
#include <pspsascore.h>
#include <psputility_avmodules.h>
/* #2135 and #2054: SAS voice volumes, __sceSasCoreWithMix volumes, and pitch stepping over VAG
   block ends and in a PCM voice. One core (grain 256, 32 voices) initialised fresh for each cell,
   output mode 0 (interleaved stereo) unless a cell says raw (mode 1: four planar buffers, dry L,
   dry R, send L, send R). The envelope is held at its top: every curve linear, attack 0x40000000
   (the top in one sample), the sustain level 0x40000000, sustain rate 0. Voice 0 plays one of
   three synthetic sources: a looping VAG whose every sample is 0x0700 (filter 0, shift 4, nibble
   7), a looping VAG whose block b holds the one value ((b % 15) - 7) << 8 in all 28 samples, or a
   16-bit PCM ramp, sample i = 8 i. Cells ask what the PSP answers; status PASS means the cell's
   calls ran and were recorded (nothing is compared on the console), SKIP the same shape when
   SASCORE does not load. The stream is the fixed sequence parse_golden registers for sas-mix.

   Records (test_id PSP-SAS-003):
   - sas-mix-load (4 words: AVCODEC load, SASCORE load, init, grain).
   - Volume cells sas-mix-v-<name>-calls (16 words, the call answers in the order the cell makes
     them, then zeros) and sas-mix-v-<name>-out: the summary of the grain after SAS_MIX_WARM warm-up
     grains. In mode 0: peak |L|, peak |R|, the sums of L and of R (low 32 bits), then frames 64..75
     as (L & 0xffff) | (R << 16). In raw mode: the peak of each of the four planes, sample 64 of
     each, the highest short index the call changed from the sentinel, then zeros.
   - WithMix cells sas-mix-w-<name>-calls and three window records sas-mix-w-<name>-sN (shorts
     0..31, 240..271 and 480..511 of the caller buffer after the call, two shorts per word, low
     half first). The buffer holds the ramp (short)((i - 256) * 97) for i < 512 before the call.
   - Pitch cells sas-mix-p-<name>-calls and the left channel of the first grains after KeyOn,
     sas-mix-p-<name>-gGG, 16 words (32 left samples, two per word) each.
   - sas-mix-done (out0: the record count before it), status PASS.
   Every output is buffered and written after the cell's last __sceSasCore, so the host0 writes
   never fall between two grains. Synthetic data only. Ends in the normal teardown. */
#define SAS_MIX_GRAIN 256
#define SAS_MIX_VAG_BLOCKS 64u
#define SAS_MIX_PCM_SAMPLES 2048u
#define SAS_MIX_WARM 4u
#define SAS_MIX_WORDS 16u
#define SAS_MIX_SENTINEL 0x5a5a
#define SAS_MIX_OUT_SHORTS (SAS_MIX_GRAIN * 8)
#define SAS_MIX_MAX_GRAINS 4u
#define SAS_MIX_TEST_ID "PSP-SAS-003"
#define SAS_MIX_LINE_MAX 640
_Static_assert(sizeof("NAKAGAWA_PSP_TEST schema=1 test_id=" SAS_MIX_TEST_ID " case_id= status=SKIP "
                      "result=0x00000000") + 40u + SAS_MIX_WORDS * sizeof(" out15=0x00000000") + 2u
                   <= SAS_MIX_LINE_MAX, "a sas-mix record fits its line buffer");

static SceSasCore s_sas_mix_core __attribute__((aligned(64)));
static unsigned char s_sas_mix_flat[SAS_MIX_VAG_BLOCKS * 16u] __attribute__((aligned(64)));
static unsigned char s_sas_mix_steps[SAS_MIX_VAG_BLOCKS * 16u] __attribute__((aligned(64)));
static short s_sas_mix_pcm[SAS_MIX_PCM_SAMPLES] __attribute__((aligned(64)));
static short s_sas_mix_out[SAS_MIX_OUT_SHORTS] __attribute__((aligned(64)));
static short s_sas_mix_left[SAS_MIX_MAX_GRAINS * SAS_MIX_GRAIN];
static uint32_t s_sas_mix_records;

static void sas_mix_record(int emulated, const char *case_id, const char *status,
                           const uint32_t *out, uint32_t count) {
    char line[SAS_MIX_LINE_MAX];
    int used = snprintf(line, sizeof(line),
                        "NAKAGAWA_PSP_TEST schema=1 test_id=" SAS_MIX_TEST_ID " case_id=%s "
                        "status=%s result=0x00000000",
                        case_id, status);
    for (uint32_t i = 0; i < count && used > 0 && used < (int)sizeof(line) - 24; i++) {
        used += snprintf(line + used, sizeof(line) - (size_t)used, " out%u=0x%08x",
                         (unsigned int)i, (unsigned int)out[i]);
    }
    if (used <= 0 || used >= (int)sizeof(line) - 2) return;
    line[used++] = '\n';
    line[used] = '\0';
    s_sas_mix_records++;
    probe_emit_durable(emulated, line, (size_t)used);
}

static uint32_t sas_mix_abs(int v) {
    return (uint32_t)(v < 0 ? -v : v);
}

static void sas_mix_fill(short value) {
    for (uint32_t i = 0; i < SAS_MIX_OUT_SHORTS; i++) s_sas_mix_out[i] = value;
}

/* The envelope held at its top (see the block comment). Returns the first failing answer, or 0. */
static int sas_mix_envelope(void) {
    int rc = __sceSasSetADSRmode(&s_sas_mix_core, 0, PSP_SAS_ADSR_EVERYTHING,
                                 PSP_SAS_ADSR_CURVE_MODE_LINEAR_INCREASE,
                                 PSP_SAS_ADSR_CURVE_MODE_LINEAR_DECREASE,
                                 PSP_SAS_ADSR_CURVE_MODE_LINEAR_DECREASE,
                                 PSP_SAS_ADSR_CURVE_MODE_LINEAR_DECREASE);
    if (rc == 0) {
        rc = __sceSasSetADSR(&s_sas_mix_core, 0, PSP_SAS_ADSR_EVERYTHING, 0x40000000, 0x00100000, 0,
                             0x00040000);
    }
    if (rc == 0) rc = __sceSasSetSL(&s_sas_mix_core, 0, 0x40000000);
    return rc;
}

/* The mode-0 or raw summary of s_sas_mix_out (see the block comment). */
static void sas_mix_summary(int raw, uint32_t *out) {
    for (uint32_t i = 0; i < SAS_MIX_WORDS; i++) out[i] = 0u;
    if (!raw) {
        uint32_t peak_l = 0u, peak_r = 0u, sum_l = 0u, sum_r = 0u;
        for (uint32_t f = 0; f < (uint32_t)SAS_MIX_GRAIN; f++) {
            const int l = s_sas_mix_out[2u * f], r = s_sas_mix_out[2u * f + 1u];
            if (sas_mix_abs(l) > peak_l) peak_l = sas_mix_abs(l);
            if (sas_mix_abs(r) > peak_r) peak_r = sas_mix_abs(r);
            sum_l += (uint32_t)l;
            sum_r += (uint32_t)r;
        }
        out[0] = peak_l;
        out[1] = peak_r;
        out[2] = sum_l;
        out[3] = sum_r;
        for (uint32_t i = 0; i < 12u; i++) {
            out[4u + i] = ((uint32_t)(uint16_t)s_sas_mix_out[2u * (64u + i)]) |
                          ((uint32_t)(uint16_t)s_sas_mix_out[2u * (64u + i) + 1u] << 16);
        }
        return;
    }
    for (uint32_t p = 0; p < 4u; p++) {
        uint32_t peak = 0u;
        for (uint32_t s = 0; s < (uint32_t)SAS_MIX_GRAIN; s++) {
            const int v = s_sas_mix_out[p * SAS_MIX_GRAIN + s];
            if (sas_mix_abs(v) > peak) peak = sas_mix_abs(v);
        }
        out[p] = peak;
        out[4u + p] = (uint32_t)(uint16_t)s_sas_mix_out[p * SAS_MIX_GRAIN + 64u];
    }
    uint32_t extent = 0u;
    for (uint32_t i = 0; i < SAS_MIX_OUT_SHORTS; i++) {
        if (s_sas_mix_out[i] != (short)SAS_MIX_SENTINEL) extent = i + 1u;
    }
    out[8] = extent;
}

/* Volume cells (#2135 R2-1). vol_set: 0 none, 1 SetVolume(vol), 2 SetVolume(0x800 x4) then the edge
   call SetVolume(edge), 3 SetVolume(0x800 x4), __sceSasInit again, SetVoice, no SetVolume. */
typedef struct {
    const char *name;
    uint32_t raw, vol_set;
    int l, r, sl, sr;
} SasMixVolumeCell;
static const SasMixVolumeCell k_sas_mix_volume[] = {
    {"def-m0", 0u, 0u, 0, 0, 0, 0},
    {"def-m1", 1u, 0u, 0, 0, 0, 0},
    {"zero", 0u, 1u, 0, 0, 0, 0},
    {"half", 0u, 1u, 0x800, 0x800, 0x800, 0x800},
    {"full-m1", 1u, 1u, 0x1000, 0x1000, 0x1000, 0x1000},
    {"send-only-m1", 1u, 1u, 0, 0, 0x1000, 0x1000},
    {"e-l-m1000", 0u, 2u, -0x1000, 0x800, 0x800, 0x800},
    {"e-r-m1000", 0u, 2u, 0x800, -0x1000, 0x800, 0x800},
    {"e-sl-m1000", 1u, 2u, 0x800, 0x800, -0x1000, 0x800},
    {"e-sr-m1000", 1u, 2u, 0x800, 0x800, 0x800, -0x1000},
    {"e-l-1001", 0u, 2u, 0x1001, 0x800, 0x800, 0x800},
    {"e-r-1001", 0u, 2u, 0x800, 0x1001, 0x800, 0x800},
    {"e-sl-1001", 1u, 2u, 0x800, 0x800, 0x1001, 0x800},
    {"e-sr-1001", 1u, 2u, 0x800, 0x800, 0x800, 0x1001},
    {"e-l-m1001", 0u, 2u, -0x1001, 0x800, 0x800, 0x800},
    {"e-r-m1001", 0u, 2u, 0x800, -0x1001, 0x800, 0x800},
    {"e-sl-m1001", 1u, 2u, 0x800, 0x800, -0x1001, 0x800},
    {"e-sr-m1001", 1u, 2u, 0x800, 0x800, 0x800, -0x1001},
    {"reinit", 0u, 3u, 0, 0, 0, 0},
};
#define SAS_MIX_VOLUME_CELLS (sizeof(k_sas_mix_volume) / sizeof(k_sas_mix_volume[0]))

static void sas_mix_volume_cell(int emulated, uint32_t idx, int sascore_ok) {
    const SasMixVolumeCell *c = &k_sas_mix_volume[idx];
    char case_id[48];
    uint32_t calls[SAS_MIX_WORDS];
    uint32_t summary[SAS_MIX_WORDS];
    uint32_t n = 0;
    for (uint32_t i = 0; i < SAS_MIX_WORDS; i++) calls[i] = 0u;
    for (uint32_t i = 0; i < SAS_MIX_WORDS; i++) summary[i] = 0u;
    if (sascore_ok) {
        probe_step(emulated, "sas-mix", c->name);
        const PspSasOutputModes mode = c->raw ? PSP_SAS_OUTPUTMODE_MULTICHANNEL : PSP_SAS_OUTPUTMODE_STEREO;
        calls[n++] = (uint32_t)__sceSasInit(&s_sas_mix_core, SAS_MIX_GRAIN, 32, mode, PSP_SAS_SAMPLE_RATE);
        calls[n++] = (uint32_t)__sceSasSetVoice(&s_sas_mix_core, 0, s_sas_mix_flat,
                                                (int)sizeof(s_sas_mix_flat), 1);
        if (c->vol_set == 1u) {
            calls[n++] = (uint32_t)__sceSasSetVolume(&s_sas_mix_core, 0, c->l, c->r, c->sl, c->sr);
        } else if (c->vol_set == 2u) {
            calls[n++] = (uint32_t)__sceSasSetVolume(&s_sas_mix_core, 0, 0x800, 0x800, 0x800, 0x800);
            calls[n++] = (uint32_t)__sceSasSetVolume(&s_sas_mix_core, 0, c->l, c->r, c->sl, c->sr);
        } else if (c->vol_set == 3u) {
            calls[n++] = (uint32_t)__sceSasSetVolume(&s_sas_mix_core, 0, 0x800, 0x800, 0x800, 0x800);
            calls[n++] = (uint32_t)__sceSasInit(&s_sas_mix_core, SAS_MIX_GRAIN, 32, mode, PSP_SAS_SAMPLE_RATE);
            calls[n++] = (uint32_t)__sceSasSetVoice(&s_sas_mix_core, 0, s_sas_mix_flat,
                                                    (int)sizeof(s_sas_mix_flat), 1);
        }
        calls[n++] = (uint32_t)sas_mix_envelope();
        calls[n++] = (uint32_t)__sceSasSetKeyOn(&s_sas_mix_core, 0);
        for (uint32_t g = 0; g < SAS_MIX_WARM; g++) {
            (void)__sceSasCore(&s_sas_mix_core, s_sas_mix_out);
        }
        sas_mix_fill((short)SAS_MIX_SENTINEL);
        calls[n++] = (uint32_t)__sceSasCore(&s_sas_mix_core, s_sas_mix_out);
        calls[n++] = (uint32_t)__sceSasGetEnvelopeHeight(&s_sas_mix_core, 0);
        sas_mix_summary((int)c->raw, summary);
    }
    const char *status = sascore_ok ? "PASS" : "SKIP";
    (void)snprintf(case_id, sizeof(case_id), "sas-mix-v-%s-calls", c->name);
    sas_mix_record(emulated, case_id, status, calls, SAS_MIX_WORDS);
    (void)snprintf(case_id, sizeof(case_id), "sas-mix-v-%s-out", c->name);
    sas_mix_record(emulated, case_id, status, summary, SAS_MIX_WORDS);
}

/* WithMix cells (#2135 R2-1 items 5 and 6). keyed: voice 0 plays the flat VAG at volume 0x1000 and
   is keyed on first. raw: output mode 1 (then the windows read the four planes' first shorts). */
typedef struct {
    const char *name;
    uint32_t raw, keyed;
    int l, r;
} SasMixWithMixCell;
static const SasMixWithMixCell k_sas_mix_withmix[] = {
    {"unity", 0u, 0u, 0x1000, 0x1000},
    {"half", 0u, 0u, 0x800, 0x800},
    {"zero-neg", 0u, 0u, 0, -0x1000},
    {"over", 0u, 0u, 0x2000, 0x3000},
    {"extreme", 0u, 0u, 0x7fffffff, (int)0x80000000u},
    {"keyed-zero", 0u, 1u, 0, 0},
    {"keyed-unity", 0u, 1u, 0x1000, 0x1000},
    {"raw-unity", 1u, 0u, 0x1000, 0x1000},
};
#define SAS_MIX_WITHMIX_CELLS (sizeof(k_sas_mix_withmix) / sizeof(k_sas_mix_withmix[0]))
static const uint32_t k_sas_mix_windows[3] = {0u, 240u, 480u};

static void sas_mix_withmix_cell(int emulated, uint32_t idx, int sascore_ok) {
    const SasMixWithMixCell *c = &k_sas_mix_withmix[idx];
    char case_id[48];
    uint32_t calls[SAS_MIX_WORDS];
    uint32_t n = 0;
    for (uint32_t i = 0; i < SAS_MIX_WORDS; i++) calls[i] = 0u;
    calls[n++] = (uint32_t)c->l;
    calls[n++] = (uint32_t)c->r;
    if (sascore_ok) {
        probe_step(emulated, "sas-mix", c->name);
        const PspSasOutputModes mode = c->raw ? PSP_SAS_OUTPUTMODE_MULTICHANNEL : PSP_SAS_OUTPUTMODE_STEREO;
        calls[n++] = (uint32_t)__sceSasInit(&s_sas_mix_core, SAS_MIX_GRAIN, 32, mode, PSP_SAS_SAMPLE_RATE);
        if (c->keyed) {
            calls[n++] = (uint32_t)__sceSasSetVoice(&s_sas_mix_core, 0, s_sas_mix_flat,
                                                    (int)sizeof(s_sas_mix_flat), 1);
            calls[n++] = (uint32_t)__sceSasSetVolume(&s_sas_mix_core, 0, 0x1000, 0x1000, 0, 0);
            calls[n++] = (uint32_t)sas_mix_envelope();
            calls[n++] = (uint32_t)__sceSasSetKeyOn(&s_sas_mix_core, 0);
            for (uint32_t g = 0; g < SAS_MIX_WARM; g++) {
                (void)__sceSasCore(&s_sas_mix_core, s_sas_mix_out);
            }
        }
        sas_mix_fill((short)SAS_MIX_SENTINEL);
        for (uint32_t i = 0; i < 2u * (uint32_t)SAS_MIX_GRAIN; i++) {
            s_sas_mix_out[i] = (short)(((int)i - 256) * 97);
        }
        calls[n++] = (uint32_t)__sceSasCoreWithMix(&s_sas_mix_core, s_sas_mix_out, c->l, c->r);
    }
    const char *status = sascore_ok ? "PASS" : "SKIP";
    (void)snprintf(case_id, sizeof(case_id), "sas-mix-w-%s-calls", c->name);
    sas_mix_record(emulated, case_id, status, calls, SAS_MIX_WORDS);
    for (uint32_t w = 0; w < 3u; w++) {
        uint32_t words[SAS_MIX_WORDS];
        for (uint32_t i = 0; i < SAS_MIX_WORDS; i++) {
            const uint32_t s = k_sas_mix_windows[w] + 2u * i;
            words[i] = sascore_ok ? (((uint32_t)(uint16_t)s_sas_mix_out[s]) |
                                     ((uint32_t)(uint16_t)s_sas_mix_out[s + 1u] << 16))
                                  : 0u;
        }
        (void)snprintf(case_id, sizeof(case_id), "sas-mix-w-%s-s%u", c->name, (unsigned int)w);
        sas_mix_record(emulated, case_id, status, words, SAS_MIX_WORDS);
    }
}

/* Pitch cells (#2054 R2-2): the stepped VAG (pcm 0) or the PCM ramp (pcm 1) at one pitch, the left
   channel of the first `grains` grains after KeyOn. */
typedef struct {
    const char *name;
    uint32_t pcm;
    int pitch;
    uint32_t grains;
} SasMixPitchCell;
static const SasMixPitchCell k_sas_mix_pitch[] = {
    {"vag-1000", 0u, 0x1000, 4u},
    {"vag-1800", 0u, 0x1800, 4u},
    {"vag-2a00", 0u, 0x2a00, 4u},
    {"pcm-2000", 1u, 0x2000, 2u},
    {"pcm-0800", 1u, 0x0800, 2u},
};
#define SAS_MIX_PITCH_CELLS (sizeof(k_sas_mix_pitch) / sizeof(k_sas_mix_pitch[0]))
_Static_assert((SAS_MIX_GRAIN % 32) == 0, "whole 32-sample left-channel records per grain");

static void sas_mix_pitch_cell(int emulated, uint32_t idx, int sascore_ok) {
    const SasMixPitchCell *c = &k_sas_mix_pitch[idx];
    char case_id[48];
    uint32_t calls[SAS_MIX_WORDS];
    uint32_t n = 0;
    const uint32_t grains = c->grains <= SAS_MIX_MAX_GRAINS ? c->grains : SAS_MIX_MAX_GRAINS;
    for (uint32_t i = 0; i < SAS_MIX_WORDS; i++) calls[i] = 0u;
    for (uint32_t i = 0; i < SAS_MIX_MAX_GRAINS * (uint32_t)SAS_MIX_GRAIN; i++) s_sas_mix_left[i] = 0;
    calls[n++] = (uint32_t)c->pitch;
    calls[n++] = grains;
    if (sascore_ok) {
        probe_step(emulated, "sas-mix", c->name);
        calls[n++] = (uint32_t)__sceSasInit(&s_sas_mix_core, SAS_MIX_GRAIN, 32, PSP_SAS_OUTPUTMODE_STEREO,
                                            PSP_SAS_SAMPLE_RATE);
        if (c->pcm) {
            calls[n++] = (uint32_t)__sceSasSetVoicePCM(&s_sas_mix_core, 0, s_sas_mix_pcm,
                                                       (int)SAS_MIX_PCM_SAMPLES, -1);
        } else {
            calls[n++] = (uint32_t)__sceSasSetVoice(&s_sas_mix_core, 0, s_sas_mix_steps,
                                                    (int)sizeof(s_sas_mix_steps), 1);
        }
        calls[n++] = (uint32_t)__sceSasSetVolume(&s_sas_mix_core, 0, 0x1000, 0x1000, 0, 0);
        calls[n++] = (uint32_t)__sceSasSetPitch(&s_sas_mix_core, 0, c->pitch);
        calls[n++] = (uint32_t)sas_mix_envelope();
        calls[n++] = (uint32_t)__sceSasSetKeyOn(&s_sas_mix_core, 0);
        for (uint32_t g = 0; g < grains; g++) {
            calls[n] = (uint32_t)__sceSasCore(&s_sas_mix_core, s_sas_mix_out);
            if (calls[n] != 0u && calls[n + 1u] == 0u) calls[n + 1u] = g + 1u;   /* first failing grain */
            for (uint32_t f = 0; f < (uint32_t)SAS_MIX_GRAIN; f++) {
                s_sas_mix_left[g * (uint32_t)SAS_MIX_GRAIN + f] = s_sas_mix_out[2u * f];
            }
        }
        n += 2u;
        calls[n++] = (uint32_t)__sceSasGetEnvelopeHeight(&s_sas_mix_core, 0);
        calls[n++] = (uint32_t)__sceSasGetEndFlag(&s_sas_mix_core);
    }
    const char *status = sascore_ok ? "PASS" : "SKIP";
    (void)snprintf(case_id, sizeof(case_id), "sas-mix-p-%s-calls", c->name);
    sas_mix_record(emulated, case_id, status, calls, SAS_MIX_WORDS);
    for (uint32_t r = 0; r < grains * (uint32_t)SAS_MIX_GRAIN / 32u; r++) {
        uint32_t words[SAS_MIX_WORDS];
        for (uint32_t i = 0; i < SAS_MIX_WORDS; i++) {
            const uint32_t s = 32u * r + 2u * i;
            words[i] = ((uint32_t)(uint16_t)s_sas_mix_left[s]) |
                       ((uint32_t)(uint16_t)s_sas_mix_left[s + 1u] << 16);
        }
        (void)snprintf(case_id, sizeof(case_id), "sas-mix-p-%s-g%02x", c->name, (unsigned int)r);
        sas_mix_record(emulated, case_id, status, words, SAS_MIX_WORDS);
    }
}

static void run_sas_mix(int emulated) {
    /* The flat VAG: filter 0, shift 4, every nibble 7, so every sample is 7 << 12 >> 4 = 0x0700. The
       stepped VAG: block b holds ((b % 15) - 7) << 8 in all 28 samples, so a sample names its block.
       Both loop: the first block starts the loop (flag 0x06), the last ends and repeats it (0x03). */
    for (uint32_t b = 0; b < SAS_MIX_VAG_BLOCKS; b++) {
        unsigned char *flat = s_sas_mix_flat + b * 16u;
        unsigned char *step = s_sas_mix_steps + b * 16u;
        const unsigned char flag = b == 0u ? 0x06 : (b + 1u == SAS_MIX_VAG_BLOCKS ? 0x03 : 0x00);
        const unsigned nibble = (unsigned)(((int)(b % 15u) - 7) & 0xf);
        flat[0] = 0x04;
        step[0] = 0x04;
        flat[1] = flag;
        step[1] = flag;
        for (int i = 2; i < 16; i++) {
            flat[i] = 0x77;
            step[i] = (unsigned char)(nibble | (nibble << 4));
        }
    }
    for (uint32_t i = 0; i < SAS_MIX_PCM_SAMPLES; i++) s_sas_mix_pcm[i] = (short)(8u * i);
    uint32_t load[4] = {0u, 0u, 0u, 0u};
    probe_step(emulated, "sas-mix", "load-avcodec");
    load[0] = (uint32_t)sceUtilityLoadAvModule(PSP_AV_MODULE_AVCODEC);
    probe_step(emulated, "sas-mix", "load-sascore");
    load[1] = (uint32_t)sceUtilityLoadAvModule(PSP_AV_MODULE_SASCORE);
    const int sascore_ok = load[1] == 0u;
    if (sascore_ok) {
        probe_step(emulated, "sas-mix", "init");
        load[2] = (uint32_t)__sceSasInit(&s_sas_mix_core, SAS_MIX_GRAIN, 32, PSP_SAS_OUTPUTMODE_STEREO,
                                         PSP_SAS_SAMPLE_RATE);
        load[3] = (uint32_t)__sceSasGetGrain(&s_sas_mix_core);
    }
    sas_mix_record(emulated, "sas-mix-load", "PASS", load, 4u);
    for (uint32_t i = 0; i < SAS_MIX_VOLUME_CELLS; i++) sas_mix_volume_cell(emulated, i, sascore_ok);
    for (uint32_t i = 0; i < SAS_MIX_WITHMIX_CELLS; i++) sas_mix_withmix_cell(emulated, i, sascore_ok);
    for (uint32_t i = 0; i < SAS_MIX_PITCH_CELLS; i++) sas_mix_pitch_cell(emulated, i, sascore_ok);
    const uint32_t done[1] = {s_sas_mix_records};
    /* PASS: the run completed. It is not a correctness verdict; nothing here is compared. */
    sas_mix_record(emulated, "sas-mix-done", sascore_ok ? "PASS" : "SKIP", done, 1u);
    /* Unload what this case loaded, newest first, so the runner's post-unload module set equals
       the one before the launch (the 2026-11-07 and 2026-11-11 captures were blocked by the two
       AV modules left loaded). No SAS call follows. Not yet run on a PSP: unloading SASCORE while a SAS
       core is initialised is unmeasured, and the results are not recorded (the stream is unchanged). */
    if (sascore_ok) {
        probe_step(emulated, "sas-mix", "unload-sascore");
        (void)sceUtilityUnloadAvModule(PSP_AV_MODULE_SASCORE);
    }
    if (load[0] == 0u) {
        probe_step(emulated, "sas-mix", "unload-avcodec");
        (void)sceUtilityUnloadAvModule(PSP_AV_MODULE_AVCODEC);
    }
    probe_step(emulated, "sas-mix", "park");
    probe_teardown(emulated);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_ATRAC3
#include <pspatrac3.h>
#include <pspsascore.h>
#include <psputility_avmodules.h>
/* #322: what SAS does with an ATRAC3 voice where the public recordings of a PSP (pspautotests
   audio/atrac/sas and sasstream) say nothing: the answers in other states, the words the calls write
   into the ATRAC context, and the samples themselves. No game data: every track is built in RAM, a
   76-byte RIFF/WAVE header (format 0x0270, one channel, 44100 Hz, 152-byte frames), its fact sample
   count and delay, and synthetic frames from at3_synth_unit (tag 3f + 1; the stereo track of the
   stereo cell has a second unit, tag 3f + 2). One core, grain 256, 32 voices, output mode 0, is
   initialised fresh for each cell; the voice is 0 unless a cell says otherwise.

   A voice is bound the way those recordings bind it: the context's state byte set to 0x10,
   __sceSasSetVoiceATRAC3, then buffer += streamOff, loopNum = the voice, curFileOff +=
   streamDataByte, secondBuffer = 0xffffffff, SetADSR(15, 0x40000000, 0, 0, release), KeyOn. No cell
   hands SAS a frame that does not decode, a null pointer or an unaligned context, and a cell of
   refusals never runs the core on what it set up.

   Records (test_id PSP-SAS-004), 32 words unless the line says otherwise. PASS: the cell's calls ran
   and were recorded, nothing is compared on the console; SKIP: the same shape, with a module, an
   ATRAC ID or a track missing. Unused words are 0.
   - sas-at3-load (5 words): AVCODEC, SASCORE and ATRAC3PLUS loads, init, grain.
   - sas-at3-ctx-<when>-a and -b: the context's 64 words after SetData (set), after
     SetVoiceATRAC3 (bind), after the first core call (core1), after 8 core calls (core8) and after
     UnsetATRAC3 (unset).
   - sas-at3-r-<name>: the answers of one group of calls, in the order the code makes them.
   - sas-at3-dec-pNN: the reference, the left samples of sceAtracDecodeData over the same track.
   - sas-at3-<run>-calls: the setup answers, the number of grains run and the teardown's answers.
   - sas-at3-<run>-gNN: 8 words for each of 4 grains: the core's answer, the end flag, the envelope
     height, the pause flag, the FNV-1a hash of the left samples, their peak, the first sample that is
     not 0 (256: none), and the frames whose right sample differs from the left.
   - sas-at3-<run>-pNN: 64 left samples, two per word, from the first grain on.
   - sas-at3-done (out0: the record count before it). */
#define SA3_GRAIN 256
#define SA3_WORDS 32u
#define SA3_HEADER 76u
#define SA3_FRAME 152u
#define SA3_MAX_FRAMES 20u
#define SA3_FIRST (SA3_HEADER + 8u * SA3_FRAME + SA3_FRAME / 2u)   /* the first part of a streamed track */
#define SA3_MAX_GRAINS 88u
#define SA3_PCM_GRAINS 16u
#define SA3_DEC_CALLS 6u
#define SA3_LINE_MAX 800
#define SA3_TEST_ID "PSP-SAS-004"
_Static_assert(sizeof("NAKAGAWA_PSP_TEST schema=1 test_id=" SA3_TEST_ID " case_id= status=SKIP "
                      "result=0x00000000") + 40u + SA3_WORDS * sizeof(" out31=0x00000000") + 2u
                   <= SA3_LINE_MAX, "a sas-atrac3 record fits its line buffer");

static SceSasCore s_sa3_core __attribute__((aligned(64)));
static unsigned char s_sa3_track[SA3_HEADER + SA3_MAX_FRAMES * SA3_FRAME] __attribute__((aligned(64)));
static unsigned char s_sa3_part[SA3_MAX_FRAMES * SA3_FRAME] __attribute__((aligned(64)));
static unsigned char s_sa3_vag[64u * 16u] __attribute__((aligned(64)));
static short s_sa3_pcm[2 * 1024] __attribute__((aligned(64)));
static short s_sa3_out[2 * SA3_GRAIN] __attribute__((aligned(64)));
static short s_sa3_left[SA3_PCM_GRAINS * SA3_GRAIN];
static uint32_t s_sa3_grain[SA3_MAX_GRAINS][8];
static uint32_t s_sa3_records;

static void sa3_put16(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)(v & 0xffu);
    p[1] = (unsigned char)((v >> 8) & 0xffu);
}

static void sa3_put32(unsigned char *p, uint32_t v)
{
    sa3_put16(p, v & 0xffffu);
    sa3_put16(p + 2, v >> 16);
}

/* One track in s_sa3_track; returns its size. */
static uint32_t sa3_build(uint32_t channels, uint32_t frames, uint32_t samples, uint32_t delay)
{
    const uint32_t align = channels * SA3_FRAME;
    const uint32_t bytes = SA3_HEADER + frames * align;
    unsigned char *h = s_sa3_track;
    if (bytes > sizeof(s_sa3_track)) return 0u;
    memset(h, 0, sizeof(s_sa3_track));
    memcpy(h, "RIFF", 4);
    sa3_put32(h + 4, bytes - 8u);
    memcpy(h + 8, "WAVEfmt ", 8);
    sa3_put32(h + 16, 32u);
    sa3_put16(h + 20, 0x0270u);
    sa3_put16(h + 22, channels);
    sa3_put32(h + 24, 44100u);
    sa3_put32(h + 28, 44100u * align / 1024u);
    sa3_put16(h + 32, align);
    sa3_put16(h + 36, 14u);               /* cbSize */
    sa3_put16(h + 38, 1u);                /* extension version */
    sa3_put32(h + 40, channels * 2048u);  /* 1024 samples of 16 bits per channel */
    sa3_put16(h + 48, 1u);                /* frame factor; the mode words stay 0: a unit per channel */
    memcpy(h + 52, "fact", 4);
    sa3_put32(h + 56, 8u);
    sa3_put32(h + 60, samples);
    sa3_put32(h + 64, delay);
    memcpy(h + 68, "data", 4);
    sa3_put32(h + 72, frames * align);
    for (uint32_t f = 0; f < frames; f++) {
        for (uint32_t c = 0; c < channels; c++) {
            at3_synth_unit(h + SA3_HEADER + f * align + c * SA3_FRAME, SA3_FRAME, 3u * f + 1u + c);
        }
    }
    return bytes;
}

/* The calls of sceAtrac3plus this case makes, as one import block: PSPSDK's libpspatrac3.a has no
   stub for _sceAtracGetContextAddress, and two blocks for one library leave the stubs out of order.
   Same layout as PSPSDK's pspimport.s IMPORT_START / IMPORT_FUNC; NIDs as in src/rt/nid_names.h. */
#define SA3_STUB(nid, name)                                                   \
    ".set push\n\t.set noreorder\n\t"                                         \
    ".section .sceStub.text, \"ax\", @progbits\n\t"                          \
    ".globl " #name "\n\t.type " #name ", @function\n\t"                     \
    ".ent " #name ", 0\n" #name ":\n\t"                                      \
    ".word __stub_module_sa3_sceAtrac3plus\n\t.word " #nid "\n\t"          \
    ".end " #name "\n\t.size " #name ", .-" #name "\n\t"                     \
    ".section .rodata.sceNid, \"a\"\n\t"                                     \
    ".word " #nid "\n\t.set pop\n\t"
__asm__(
    ".set push\n\t"
    ".section .rodata.sceResident, \"a\"\n\t"
    ".word 0\n"
    "__stub_modulestr_sa3_sceAtrac3plus:\n\t"
    ".asciz \"sceAtrac3plus\"\n\t"
    ".align 2\n\t"
    ".section .lib.stub, \"a\", @progbits\n\t"
    ".global __stub_module_sa3_sceAtrac3plus\n"
    "__stub_module_sa3_sceAtrac3plus:\n\t"
    ".word __stub_modulestr_sa3_sceAtrac3plus\n\t"
    ".word 0x00090000\n\t"
    ".word 0x5\n\t"
    ".word __executable_start\n\t"
    ".word __executable_start\n\t"
    ".set pop\n\t"
    SA3_STUB(0x780F88D1, sceAtracGetAtracID)
    SA3_STUB(0x0E2A73AB, sceAtracSetData)
    SA3_STUB(0x6A8C3CD5, sceAtracDecodeData)
    SA3_STUB(0x9AE849A7, sceAtracGetRemainFrame)
    SA3_STUB(0x36FAABFB, sceAtracGetNextSample)
    SA3_STUB(0x61EB33F5, sceAtracReleaseAtracID)
    SA3_STUB(0x231FC6B7, _sceAtracGetContextAddress)
    ".text\n");
extern unsigned char *_sceAtracGetContextAddress(int atracID);

/* The context: 0x80 codec bytes, then the info block, whose offsets PPSSPP's Core/HLE/AtracBase.h
   (SceAtracIdInfo) and pspautotests' atrac.h both give. */
#define SA3_INFO 0x80u
#define SA3_STATE (SA3_INFO + 0x15u)
#define SA3_CUR_FILE_OFF (SA3_INFO + 0x20u)
#define SA3_LOOP_NUM (SA3_INFO + 0x28u)
#define SA3_STREAM_BYTES (SA3_INFO + 0x2cu)
#define SA3_STREAM_OFF (SA3_INFO + 0x30u)
#define SA3_BUFFER (SA3_INFO + 0x38u)
#define SA3_SECOND_BUFFER (SA3_INFO + 0x3cu)

static void sa3_record(int emulated, const char *case_id, const char *status, const uint32_t *out,
                       uint32_t count)
{
    char line[SA3_LINE_MAX];
    int used = snprintf(line, sizeof(line),
                        "NAKAGAWA_PSP_TEST schema=1 test_id=" SA3_TEST_ID " case_id=%s status=%s "
                        "result=0x00000000", case_id, status);
    for (uint32_t i = 0; i < count && used > 0 && used < (int)sizeof(line) - 24; i++) {
        used += snprintf(line + used, sizeof(line) - (size_t)used, " out%u=0x%08x",
                         (unsigned int)i, (unsigned int)out[i]);
    }
    if (used <= 0 || used >= (int)sizeof(line) - 2) return;
    line[used++] = '\n';
    line[used] = '\0';
    s_sa3_records++;
    probe_emit_durable(emulated, line, (size_t)used);
}

static uint32_t sa3_word(const unsigned char *ctx, uint32_t off)
{
    return *(const volatile uint32_t *)(const void *)(ctx + off);
}

static void sa3_set_word(unsigned char *ctx, uint32_t off, uint32_t value)
{
    *(volatile uint32_t *)(void *)(ctx + off) = value;
}

/* An AT3 ID with the first `given` bytes of the track set; ctx stays 0 when a call refused. */
struct sa3_atrac {
    int id, set_rc;
    unsigned char *ctx;
};

static struct sa3_atrac sa3_open(uint32_t given)
{
    struct sa3_atrac a = {sceAtracGetAtracID(PSP_ATRAC_AT3), -1, 0};
    if (a.id < 0) return a;
    sceKernelDcacheWritebackInvalidateAll();
    a.set_rc = sceAtracSetData(a.id, s_sa3_track, given);
    if (a.set_rc == 0) a.ctx = _sceAtracGetContextAddress(a.id);
    return a;
}

/* A released ID needs a state other than 0x10 (sasstream: 0x80630005 with it). */
static int sa3_close(const struct sa3_atrac *a)
{
    if (a->id < 0) return a->id;
    if (a->ctx) a->ctx[SA3_STATE] = 1u;
    return sceAtracReleaseAtracID(a->id);
}

static int sa3_init(void)
{
    return __sceSasInit(&s_sa3_core, SA3_GRAIN, 32, PSP_SAS_OUTPUTMODE_STEREO, PSP_SAS_SAMPLE_RATE);
}

static int sa3_bind(const struct sa3_atrac *a, int voice)
{
    a->ctx[SA3_STATE] = 0x10u;
    return __sceSasSetVoiceATRAC3(&s_sa3_core, voice, a->ctx);
}

/* What the recordings write into the context after the bind. */
static void sa3_adjust(const struct sa3_atrac *a, int voice)
{
    sa3_set_word(a->ctx, SA3_BUFFER, sa3_word(a->ctx, SA3_BUFFER) + sa3_word(a->ctx, SA3_STREAM_OFF));
    sa3_set_word(a->ctx, SA3_LOOP_NUM, (uint32_t)voice);
    sa3_set_word(a->ctx, SA3_CUR_FILE_OFF,
                 sa3_word(a->ctx, SA3_CUR_FILE_OFF) + sa3_word(a->ctx, SA3_STREAM_BYTES));
    sa3_set_word(a->ctx, SA3_SECOND_BUFFER, 0xffffffffu);
}

static void sa3_context(int emulated, const char *when, const char *status, const unsigned char *ctx)
{
    uint32_t words[SA3_WORDS];
    char case_id[48];
    for (uint32_t half = 0; half < 2u; half++) {
        for (uint32_t i = 0; i < SA3_WORDS; i++) {
            words[i] = ctx ? sa3_word(ctx, 4u * (half * SA3_WORDS + i)) : 0u;
        }
        (void)snprintf(case_id, sizeof(case_id), "sas-at3-ctx-%s-%c", when, half ? 'b' : 'a');
        sa3_record(emulated, case_id, status, words, SA3_WORDS);
    }
}

static void sa3_contexts(int emulated, int ready)
{
    static const char *const k_when[5] = {"set", "bind", "core1", "core8", "unset"};
    static unsigned char copy[5][0x100];
    const uint32_t bytes = sa3_build(1u, 8u, 4096u, 0u);
    struct sa3_atrac a = {-1, -1, 0};
    memset(copy, 0, sizeof(copy));
    probe_step(emulated, "sas-atrac3", "contexts");
    if (ready && sa3_init() == 0) a = sa3_open(bytes);
    if (a.ctx) {
        memcpy(copy[0], a.ctx, 0x100);
        (void)sa3_bind(&a, 0);
        memcpy(copy[1], a.ctx, 0x100);
        sa3_adjust(&a, 0);
        (void)__sceSasSetADSR(&s_sa3_core, 0, PSP_SAS_ADSR_EVERYTHING, 0x40000000, 0, 0, 0x10000);
        (void)__sceSasSetKeyOn(&s_sa3_core, 0);
        for (uint32_t g = 0; g < 8u; g++) {
            (void)__sceSasCore(&s_sa3_core, s_sa3_out);
            if (g == 0u) memcpy(copy[2], a.ctx, 0x100);
        }
        memcpy(copy[3], a.ctx, 0x100);
        (void)__sceSasUnsetATRAC3(&s_sa3_core, 0);
        memcpy(copy[4], a.ctx, 0x100);
    }
    (void)sa3_close(&a);
    for (uint32_t i = 0; i < 5u; i++) {
        sa3_context(emulated, k_when[i], a.ctx ? "PASS" : "SKIP", a.ctx ? copy[i] : 0);
    }
}

/* The refusal groups. Each starts from a fresh core and its own IDs, and no group runs the core on a
   voice it changed after the bind. */
enum { SA3_R_VOICE, SA3_R_STATE, SA3_R_TWICE, SA3_R_OTHER, SA3_R_QUEUE, SA3_R_UNBOUND, SA3_R_VAG,
       SA3_R_PLAYING, SA3_R_REINIT, SA3_R_STEREO, SA3_R_ATRAC, SA3_R_COUNT };
static const char *const k_sa3_refusals[SA3_R_COUNT] = {
    "voice", "state", "twice", "other", "queue", "unbound", "vag", "playing", "reinit", "stereo", "atrac",
};

static uint32_t sa3_vag(int voice)
{
    return (uint32_t)__sceSasSetVoice(&s_sa3_core, voice, s_sa3_vag, (int)sizeof(s_sa3_vag), 1);
}

static void sa3_refusal(int emulated, uint32_t group, int ready)
{
    uint32_t w[SA3_WORDS];
    uint32_t n = 0;
    char case_id[48];
    SceSasCore *core = &s_sa3_core;
    const uint32_t channels = group == SA3_R_STEREO ? 2u : 1u;
    const uint32_t bytes = sa3_build(channels, 8u, 4096u, 0u);
    struct sa3_atrac a = {-1, -1, 0}, b = {-1, -1, 0};
    for (uint32_t i = 0; i < SA3_WORDS; i++) w[i] = 0u;
    probe_step(emulated, "sas-atrac3", k_sa3_refusals[group]);
    if (ready && sa3_init() == 0) a = sa3_open(bytes);
    if (a.ctx && group == SA3_R_TWICE) b = sa3_open(bytes);
    if (a.ctx && (group != SA3_R_TWICE || b.ctx)) {
        switch (group) {
        case SA3_R_VOICE:
            w[n++] = (uint32_t)sa3_bind(&a, -1);
            w[n++] = (uint32_t)sa3_bind(&a, 32);
            w[n++] = (uint32_t)__sceSasConcatenateATRAC3(core, -1, s_sa3_part, (int)SA3_FRAME);
            w[n++] = (uint32_t)__sceSasConcatenateATRAC3(core, 32, s_sa3_part, (int)SA3_FRAME);
            w[n++] = (uint32_t)__sceSasUnsetATRAC3(core, -1);
            w[n++] = (uint32_t)__sceSasUnsetATRAC3(core, 32);
            w[n++] = (uint32_t)sa3_bind(&a, 31);
            w[n++] = (uint32_t)__sceSasUnsetATRAC3(core, 31);
            break;
        case SA3_R_STATE:     /* the state SetData left, not 0x10 */
            w[n++] = a.ctx[SA3_STATE];
            w[n++] = (uint32_t)__sceSasSetVoiceATRAC3(core, 0, a.ctx);
            w[n++] = a.ctx[SA3_STATE];
            w[n++] = (uint32_t)__sceSasUnsetATRAC3(core, 0);
            w[n++] = a.ctx[SA3_STATE];
            break;
        case SA3_R_TWICE:
            w[n++] = (uint32_t)sa3_bind(&a, 0);
            w[n++] = (uint32_t)sa3_bind(&a, 0);
            w[n++] = (uint32_t)sa3_bind(&b, 0);
            w[n++] = (uint32_t)sa3_bind(&a, 1);
            w[n++] = (uint32_t)__sceSasUnsetATRAC3(core, 0);
            w[n++] = (uint32_t)__sceSasUnsetATRAC3(core, 0);
            w[n++] = (uint32_t)__sceSasUnsetATRAC3(core, 1);
            w[n++] = (uint32_t)sa3_bind(&b, 0);
            w[n++] = (uint32_t)__sceSasUnsetATRAC3(core, 0);
            break;
        case SA3_R_OTHER:     /* another source for a bound voice */
            w[n++] = (uint32_t)sa3_bind(&a, 0);
            w[n++] = sa3_vag(0);
            w[n++] = (uint32_t)__sceSasSetVoicePCM(core, 0, s_sa3_pcm, 1024, -1);
            w[n++] = (uint32_t)__sceSasSetNoise(core, 0, 0);
            w[n++] = (uint32_t)__sceSasUnsetATRAC3(core, 0);
            w[n++] = sa3_vag(0);
            break;
        case SA3_R_QUEUE:     /* a buffer for a track that is all in memory */
            w[n++] = (uint32_t)sa3_bind(&a, 0);
            sa3_adjust(&a, 0);
            w[n++] = (uint32_t)__sceSasConcatenateATRAC3(core, 0, s_sa3_part, (int)SA3_FRAME);
            w[n++] = sa3_word(a.ctx, SA3_SECOND_BUFFER) == (uint32_t)(uintptr_t)s_sa3_part;
            w[n++] = sa3_word(a.ctx, SA3_SECOND_BUFFER + 8u);
            w[n++] = (uint32_t)__sceSasConcatenateATRAC3(core, 0, s_sa3_part, (int)SA3_FRAME);
            sa3_set_word(a.ctx, SA3_SECOND_BUFFER, 0xffffffffu);
            w[n++] = (uint32_t)__sceSasConcatenateATRAC3(core, 0, s_sa3_part, 0);
            sa3_set_word(a.ctx, SA3_SECOND_BUFFER, 0xffffffffu);
            w[n++] = (uint32_t)__sceSasConcatenateATRAC3(core, 0, s_sa3_part, -1);
            sa3_set_word(a.ctx, SA3_SECOND_BUFFER, 0xffffffffu);
            w[n++] = (uint32_t)__sceSasConcatenateATRAC3(core, 0, s_sa3_part + 1, (int)SA3_FRAME);
            w[n++] = (uint32_t)__sceSasUnsetATRAC3(core, 0);
            break;
        case SA3_R_UNBOUND:   /* a voice with no source */
            w[n++] = (uint32_t)__sceSasUnsetATRAC3(core, 0);
            w[n++] = (uint32_t)__sceSasConcatenateATRAC3(core, 0, s_sa3_part, (int)SA3_FRAME);
            break;
        case SA3_R_VAG:
            w[n++] = sa3_vag(0);
            w[n++] = (uint32_t)__sceSasUnsetATRAC3(core, 0);
            w[n++] = (uint32_t)__sceSasConcatenateATRAC3(core, 0, s_sa3_part, (int)SA3_FRAME);
            w[n++] = (uint32_t)sa3_bind(&a, 0);
            w[n++] = (uint32_t)__sceSasUnsetATRAC3(core, 0);
            break;
        case SA3_R_PLAYING:   /* a bind over a playing VAG voice */
            w[n++] = sa3_vag(0);
            w[n++] = (uint32_t)__sceSasSetADSR(core, 0, PSP_SAS_ADSR_EVERYTHING, 0x40000000, 0, 0, 0x10000);
            w[n++] = (uint32_t)__sceSasSetKeyOn(core, 0);
            w[n++] = (uint32_t)__sceSasCore(core, s_sa3_out);
            w[n++] = (uint32_t)sa3_bind(&a, 0);
            w[n++] = (uint32_t)__sceSasGetEndFlag(core);
            w[n++] = (uint32_t)__sceSasUnsetATRAC3(core, 0);
            w[n++] = (uint32_t)__sceSasGetEndFlag(core);
            break;
        case SA3_R_REINIT:    /* __sceSasInit with a voice bound */
            w[n++] = (uint32_t)sa3_bind(&a, 0);
            w[n++] = (uint32_t)sa3_init();
            w[n++] = (uint32_t)sa3_bind(&a, 0);
            w[n++] = (uint32_t)__sceSasUnsetATRAC3(core, 0);
            w[n++] = (uint32_t)__sceSasUnsetATRAC3(core, 0);
            break;
        case SA3_R_STEREO:
            w[n++] = a.ctx[SA3_INFO + 0x17u];
            w[n++] = (uint32_t)sa3_bind(&a, 0);
            w[n++] = (uint32_t)__sceSasUnsetATRAC3(core, 0);
            break;
        default: {            /* sceAtrac calls on an ID whose context SAS holds */
            int samples = -1, end = -1, remain = -1, next = -1;
            w[n++] = (uint32_t)sa3_bind(&a, 0);
            w[n++] = (uint32_t)sceAtracDecodeData(a.id, (u16 *)s_sa3_pcm, &samples, &end, &remain);
            w[n++] = (uint32_t)samples;
            w[n++] = (uint32_t)sceAtracGetRemainFrame(a.id, &remain);
            w[n++] = (uint32_t)remain;
            w[n++] = (uint32_t)sceAtracGetNextSample(a.id, &next);
            w[n++] = (uint32_t)next;
            w[n++] = (uint32_t)sceAtracSetData(a.id, s_sa3_track, bytes);
            w[n++] = a.ctx[SA3_STATE];
            w[n++] = (uint32_t)__sceSasUnsetATRAC3(core, 0);
            break;
        }
        }
    }
    const int ran = a.ctx != 0 && (group != SA3_R_TWICE || b.ctx != 0);
    w[SA3_WORDS - 3u] = (uint32_t)a.set_rc;
    w[SA3_WORDS - 2u] = (uint32_t)sa3_close(&a);
    if (group == SA3_R_TWICE) w[SA3_WORDS - 1u] = (uint32_t)sa3_close(&b);
    (void)snprintf(case_id, sizeof(case_id), "sas-at3-r-%s", k_sa3_refusals[group]);
    sa3_record(emulated, case_id, ran ? "PASS" : "SKIP", w, SA3_WORDS);
}

/* The runs. given: the bytes SetData gets (0: the whole track); feed: the grain before which the rest
   is queued. SA3_E_*: what happens before grain `at` and before grain `then`. pcm: grains whose left
   samples are recorded. */
enum { SA3_E_NONE, SA3_E_PAUSE, SA3_E_OFF_ON, SA3_E_ON };
struct sa3_run {
    const char *name;
    uint32_t frames, samples, delay, given, feed;
    int pitch;
    uint32_t event, at, then, grains, pcm;
};
static const struct sa3_run k_sa3_runs[] = {
    {"plain", 8u, 4096u, 0u, 0u, 0u, 0x1000, SA3_E_NONE, 0u, 0u, 40u, 16u},
    {"delay", 8u, 4096u, 955u, 0u, 0u, 0x1000, SA3_E_NONE, 0u, 0u, 40u, 4u},
    {"short", 8u, 2048u, 0u, 0u, 0u, 0x1000, SA3_E_NONE, 0u, 0u, 40u, 0u},
    {"p0800", 8u, 4096u, 0u, 0u, 0u, 0x0800, SA3_E_NONE, 0u, 0u, 72u, 4u},
    {"p1800", 8u, 4096u, 0u, 0u, 0u, 0x1800, SA3_E_NONE, 0u, 0u, 28u, 4u},
    {"pause", 8u, 4096u, 0u, 0u, 0u, 0x1000, SA3_E_PAUSE, 6u, 10u, 44u, 0u},
    {"off-on", 8u, 4096u, 0u, 0u, 0u, 0x1000, SA3_E_OFF_ON, 6u, 12u, 52u, 0u},
    {"on-on", 8u, 4096u, 0u, 0u, 0u, 0x1000, SA3_E_ON, 6u, 0u, 44u, 0u},
    {"on-end", 4u, 1024u, 0u, 0u, 0u, 0x1000, SA3_E_ON, 24u, 0u, 48u, 0u},
    {"whole", 20u, 16384u, 0u, 0u, 0u, 0x1000, SA3_E_NONE, 0u, 0u, 88u, 0u},
    {"stream", 20u, 16384u, 0u, SA3_FIRST, 0u, 0x1000, SA3_E_NONE, 0u, 0u, 88u, 0u},
    {"late", 20u, 16384u, 0u, SA3_FIRST, 40u, 0x1000, SA3_E_NONE, 0u, 0u, 88u, 0u},
};
#define SA3_RUN_COUNT (sizeof(k_sa3_runs) / sizeof(k_sa3_runs[0]))

static void sa3_grain(uint32_t g, int rc)
{
    uint32_t *w = s_sa3_grain[g];
    uint32_t hash = 2166136261u, peak = 0u, first = SA3_GRAIN, differ = 0u;
    for (uint32_t f = 0; f < (uint32_t)SA3_GRAIN; f++) {
        const int l = s_sa3_out[2u * f], r = s_sa3_out[2u * f + 1u];
        const uint32_t v = (uint32_t)(uint16_t)l, mag = (uint32_t)(l < 0 ? -l : l);
        hash = (hash ^ (v & 0xffu)) * 16777619u;
        hash = (hash ^ (v >> 8)) * 16777619u;
        if (mag > peak) peak = mag;
        if (l != 0 && first == (uint32_t)SA3_GRAIN) first = f;
        if (l != r) differ++;
        if (g < SA3_PCM_GRAINS) s_sa3_left[g * (uint32_t)SA3_GRAIN + f] = (short)l;
    }
    w[0] = (uint32_t)rc;
    w[1] = (uint32_t)__sceSasGetEndFlag(&s_sa3_core) & 1u;
    w[2] = (uint32_t)__sceSasGetEnvelopeHeight(&s_sa3_core, 0);
    w[3] = (uint32_t)__sceSasGetPauseFlag(&s_sa3_core) & 1u;
    w[4] = hash;
    w[5] = peak;
    w[6] = first;
    w[7] = differ;
}

static void sa3_samples(int emulated, const char *name, const char *status, const short *left,
                        uint32_t records)
{
    uint32_t words[SA3_WORDS];
    char case_id[48];
    for (uint32_t r = 0; r < records; r++) {
        for (uint32_t i = 0; i < SA3_WORDS; i++) {
            const short *s = left + 2u * (r * SA3_WORDS + i);
            words[i] = (uint32_t)(uint16_t)s[0] | ((uint32_t)(uint16_t)s[1] << 16);
        }
        (void)snprintf(case_id, sizeof(case_id), "sas-at3-%s-p%02x", name, (unsigned int)r);
        sa3_record(emulated, case_id, status, words, SA3_WORDS);
    }
}

static void sa3_one_run(int emulated, const struct sa3_run *c, int ready)
{
    uint32_t w[SA3_WORDS];
    uint32_t n = 0;
    char case_id[48];
    SceSasCore *core = &s_sa3_core;
    const uint32_t bytes = sa3_build(1u, c->frames, c->samples, c->delay);
    const uint32_t given = c->given != 0u ? c->given : bytes;
    struct sa3_atrac a = {-1, -1, 0};
    for (uint32_t i = 0; i < SA3_WORDS; i++) w[i] = 0u;
    memset(s_sa3_grain, 0, sizeof(s_sa3_grain));
    memset(s_sa3_left, 0, sizeof(s_sa3_left));
    memset(s_sa3_part, 0, sizeof(s_sa3_part));
    if (bytes > given) memcpy(s_sa3_part, s_sa3_track + given, bytes - given);
    probe_step(emulated, "sas-atrac3", c->name);
    if (ready && sa3_init() == 0) a = sa3_open(given);
    if (a.ctx) {
        w[n++] = a.ctx[SA3_STATE];
        w[n++] = (uint32_t)sa3_bind(&a, 0);
        sa3_adjust(&a, 0);
        w[n++] = (uint32_t)__sceSasSetVolume(core, 0, 0x1000, 0x1000, 0, 0);
        w[n++] = (uint32_t)__sceSasSetPitch(core, 0, c->pitch);
        /* Release 0x400000: 256 samples from the top. */
        w[n++] = (uint32_t)__sceSasSetADSR(core, 0, PSP_SAS_ADSR_EVERYTHING, 0x40000000, 0, 0, 0x400000);
        w[n++] = (uint32_t)__sceSasSetKeyOn(core, 0);
        sceKernelDcacheWritebackInvalidateAll();
        for (uint32_t g = 0; g < c->grains && g < SA3_MAX_GRAINS; g++) {
            if (bytes > given && g == c->feed) {
                w[n++] = (uint32_t)__sceSasConcatenateATRAC3(core, 0, s_sa3_part, (int)(bytes - given));
            }
            if (c->event != SA3_E_NONE && g == c->at) {
                w[n++] = (uint32_t)(c->event == SA3_E_PAUSE    ? __sceSasSetPause(core, 1u, 1)
                                    : c->event == SA3_E_OFF_ON ? __sceSasSetKeyOff(core, 0)
                                                               : __sceSasSetKeyOn(core, 0));
            }
            if (c->then != 0u && g == c->then) {
                w[n++] = (uint32_t)(c->event == SA3_E_PAUSE ? __sceSasSetPause(core, 1u, 0)
                                                            : __sceSasSetKeyOn(core, 0));
            }
            memset(s_sa3_out, 0, sizeof(s_sa3_out));
            const int rc = __sceSasCore(core, s_sa3_out);
            sa3_grain(g, rc);
        }
        w[24] = sa3_word(a.ctx, SA3_SECOND_BUFFER);
        w[25] = sa3_word(a.ctx, SA3_SECOND_BUFFER + 8u);
        w[26] = sa3_word(a.ctx, SA3_CUR_FILE_OFF);
        w[27] = sa3_word(a.ctx, SA3_INFO);            /* decodePos */
        w[28] = c->grains;
        w[29] = (uint32_t)__sceSasUnsetATRAC3(core, 0);
        w[30] = (uint32_t)__sceSasGetEndFlag(core) & 1u;
    }
    const char *status = a.ctx ? "PASS" : "SKIP";
    w[31] = (uint32_t)sa3_close(&a);
    (void)snprintf(case_id, sizeof(case_id), "sas-at3-%s-calls", c->name);
    sa3_record(emulated, case_id, status, w, SA3_WORDS);
    for (uint32_t r = 0; r < c->grains / 4u; r++) {
        (void)snprintf(case_id, sizeof(case_id), "sas-at3-%s-g%02x", c->name, (unsigned int)r);
        sa3_record(emulated, case_id, status, &s_sa3_grain[4u * r][0], SA3_WORDS);
    }
    sa3_samples(emulated, c->name, status, s_sa3_left, c->pcm * (uint32_t)SA3_GRAIN / 64u);
}

/* The reference: the plain run's track through sceAtracDecodeData. calls: the answer, the sample
   count, the end flag and the remaining frames of each call. */
static void sa3_decode(int emulated, int ready)
{
    uint32_t w[SA3_WORDS];
    uint32_t have = 0u;
    const uint32_t bytes = sa3_build(1u, 8u, 4096u, 0u);
    struct sa3_atrac a = {-1, -1, 0};
    for (uint32_t i = 0; i < SA3_WORDS; i++) w[i] = 0u;
    memset(s_sa3_left, 0, sizeof(s_sa3_left));
    probe_step(emulated, "sas-atrac3", "decode");
    if (ready) a = sa3_open(bytes);
    for (uint32_t call = 0; a.ctx && call < SA3_DEC_CALLS; call++) {
        int samples = 0, end = -1, remain = -1;
        const int rc = sceAtracDecodeData(a.id, (u16 *)s_sa3_pcm, &samples, &end, &remain);
        w[4u * call] = (uint32_t)rc;
        w[4u * call + 1u] = (uint32_t)samples;
        w[4u * call + 2u] = (uint32_t)end;
        w[4u * call + 3u] = (uint32_t)remain;
        for (int i = 0; rc == 0 && i < samples && i < 1024; i++) {
            if (have < sizeof(s_sa3_left) / sizeof(s_sa3_left[0])) s_sa3_left[have++] = s_sa3_pcm[2 * i];
        }
        if (rc != 0 || end != 0) break;
    }
    w[30] = have;
    w[31] = (uint32_t)sa3_close(&a);
    sa3_record(emulated, "sas-at3-dec-calls", a.ctx ? "PASS" : "SKIP", w, SA3_WORDS);
    sa3_samples(emulated, "dec", a.ctx ? "PASS" : "SKIP", s_sa3_left,
                SA3_PCM_GRAINS * (uint32_t)SA3_GRAIN / 64u);
}

static void run_sas_atrac3(int emulated)
{
    uint32_t load[5] = {0u, 0u, 0u, 0u, 0u};
    /* The VAG of the cells that need another source: every sample 0x0700, looping. */
    for (uint32_t b = 0; b < sizeof(s_sa3_vag) / 16u; b++) {
        memset(s_sa3_vag + b * 16u, 0x77, 16u);
        s_sa3_vag[b * 16u] = 0x04;
        s_sa3_vag[b * 16u + 1u] = b == 0u ? 0x06 : (b + 1u == sizeof(s_sa3_vag) / 16u ? 0x03 : 0x00);
    }
    probe_step(emulated, "sas-atrac3", "load-avcodec");
    load[0] = (uint32_t)sceUtilityLoadAvModule(PSP_AV_MODULE_AVCODEC);
    probe_step(emulated, "sas-atrac3", "load-sascore");
    load[1] = (uint32_t)sceUtilityLoadAvModule(PSP_AV_MODULE_SASCORE);
    probe_step(emulated, "sas-atrac3", "load-atrac3plus");
    load[2] = (uint32_t)sceUtilityLoadAvModule(PSP_AV_MODULE_ATRAC3PLUS);
    const int ready = load[0] == 0u && load[1] == 0u && load[2] == 0u;
    if (ready) {
        probe_step(emulated, "sas-atrac3", "init");
        load[3] = (uint32_t)sa3_init();
        load[4] = (uint32_t)__sceSasGetGrain(&s_sa3_core);
    }
    sa3_record(emulated, "sas-at3-load", "PASS", load, 5u);
    sa3_contexts(emulated, ready);
    for (uint32_t i = 0; i < SA3_R_COUNT; i++) sa3_refusal(emulated, i, ready);
    sa3_decode(emulated, ready);
    for (uint32_t i = 0; i < SA3_RUN_COUNT; i++) sa3_one_run(emulated, &k_sa3_runs[i], ready);
    const uint32_t done[1] = {s_sa3_records};
    /* PASS: the run completed. It is not a correctness verdict; nothing here is compared. */
    sa3_record(emulated, "sas-at3-done", ready ? "PASS" : "SKIP", done, 1u);
    if (load[2] == 0u) {
        probe_step(emulated, "sas-atrac3", "unload-atrac3plus");
        (void)sceUtilityUnloadAvModule(PSP_AV_MODULE_ATRAC3PLUS);
    }
    if (load[1] == 0u) {
        probe_step(emulated, "sas-atrac3", "unload-sascore");
        (void)sceUtilityUnloadAvModule(PSP_AV_MODULE_SASCORE);
    }
    if (load[0] == 0u) {
        probe_step(emulated, "sas-atrac3", "unload-avcodec");
        (void)sceUtilityUnloadAvModule(PSP_AV_MODULE_AVCODEC);
    }
    probe_step(emulated, "sas-atrac3", "park");
    probe_teardown(emulated);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_KEY
#include <pspsascore.h>
#include <psputility_avmodules.h>
/* #5651: what a SAS voice does when its sound is set while its key is down. PSPAutotests
   tests/audio/sascore/keyon.expected records that __sceSasSetKeyOn returns 0 on a voice with no
   sound and 0x80420016 while the key is down; what is heard after a setter follows is recorded
   nowhere. One core (grain 256, 32 voices, interleaved stereo) initialised fresh for each cell, voice 0
   at full volume and pitch 0x1000, its envelope held at the top as in sas-mix. A cell keys the voice on,
   with a sound or without one, sets another sound with no key-off, runs two grains, keys it on
   again and runs two more. The samples name their sound and the place in it:
   - the first sound is a looping VAG whose every sample is 0x0700;
   - the VAG that is set later loops too; block b holds the one value ((b % 15) - 7) << 8 in all
     28 samples, so it begins with -0x0700;
   - the PCM that is set later is a ramp, sample i = 0x1000 + 8 i.
   Nothing is compared on the console: status PASS means the calls ran and were recorded, SKIP
   the same shape when SASCORE does not load.

   Records (test_id PSP-SAS-005), the fixed sequence parse_golden registers for sas-key:
   - sas-key-load (4 words: AVCODEC load, SASCORE load, init, grain).
   - sas-key-<cell>-calls (16 words): init, the first SetVoice (0x7fffffff: not called),
     SetVolume, the envelope setters, the first KeyOn, the height before the setter, the setter, the
     height right after it, the height and the end flag after two grains, the second KeyOn, the height
     and the end flag after two more grains, the first __sceSasCore answer that is not 0 (0: none),
     and the first sample that is not 0 in each of the two windows (0xffffffff: none).
   - sas-key-<cell>-set and -key (16 words each): every 16th left sample of the two grains
     after the setter and of the two after the second KeyOn, two per word, the earlier one low.
   - sas-key-done (out0: the record count before it).
   The cell that runs grains with the key down and no sound (wait-core-vag) comes last: no record
   says that a PSP takes that, and the other cells are written before it. Synthetic data only. */
#define SAS_KEY_GRAIN 256
#define SAS_KEY_VAG_BLOCKS 64u
#define SAS_KEY_PCM_SAMPLES 2048u
#define SAS_KEY_GRAINS 2u
#define SAS_KEY_STRIDE 16u
#define SAS_KEY_WORDS 16u
#define SAS_KEY_NOT_CALLED 0x7fffffffu
#define SAS_KEY_TEST_ID "PSP-SAS-005"
#define SAS_KEY_LINE_MAX 640
_Static_assert(sizeof("NAKAGAWA_PSP_TEST schema=1 test_id=" SAS_KEY_TEST_ID " case_id= status=SKIP "
                      "result=0x00000000") + 40u + SAS_KEY_WORDS * sizeof(" out15=0x00000000") + 2u
                   <= SAS_KEY_LINE_MAX, "a sas-key record fits its line buffer");
_Static_assert(SAS_KEY_GRAINS * SAS_KEY_GRAIN == 2u * SAS_KEY_WORDS * SAS_KEY_STRIDE,
               "one record holds a window's every 16th sample");

static SceSasCore s_sas_key_core __attribute__((aligned(64)));
static unsigned char s_sas_key_first[SAS_KEY_VAG_BLOCKS * 16u] __attribute__((aligned(64)));
static unsigned char s_sas_key_steps[SAS_KEY_VAG_BLOCKS * 16u] __attribute__((aligned(64)));
static short s_sas_key_pcm[SAS_KEY_PCM_SAMPLES] __attribute__((aligned(64)));
static short s_sas_key_out[SAS_KEY_GRAIN * 2] __attribute__((aligned(64)));
static uint32_t s_sas_key_records;

/* sound: the voice has the first sound when it is keyed on. before: grains between the key-on and
   the setter. pcm: the setter is __sceSasSetVoicePCM, else __sceSasSetVoice. */
typedef struct {
    const char *name;
    uint32_t sound, before, pcm;
} SasKeyCell;
static const SasKeyCell k_sas_key_cells[] = {
    {"play-vag", 1u, 2u, 0u},
    {"play-pcm", 1u, 2u, 1u},
    {"wait-vag", 0u, 0u, 0u},
    {"wait-core-vag", 0u, 2u, 0u},
};
#define SAS_KEY_CELLS (sizeof(k_sas_key_cells) / sizeof(k_sas_key_cells[0]))

static void sas_key_record(int emulated, const char *case_id, const char *status, const uint32_t *out,
                           uint32_t count) {
    char line[SAS_KEY_LINE_MAX];
    int used = snprintf(line, sizeof(line),
                        "NAKAGAWA_PSP_TEST schema=1 test_id=" SAS_KEY_TEST_ID " case_id=%s "
                        "status=%s result=0x00000000",
                        case_id, status);
    for (uint32_t i = 0; i < count && used > 0 && used < (int)sizeof(line) - 24; i++) {
        used += snprintf(line + used, sizeof(line) - (size_t)used, " out%u=0x%08x",
                         (unsigned int)i, (unsigned int)out[i]);
    }
    if (used <= 0 || used >= (int)sizeof(line) - 2) return;
    line[used++] = '\n';
    line[used] = '\0';
    s_sas_key_records++;
    probe_emit_durable(emulated, line, (size_t)used);
}

/* The envelope held at its top, as sas_mix_envelope does. The first failing answer, or 0. */
static int sas_key_envelope(void) {
    int rc = __sceSasSetADSRmode(&s_sas_key_core, 0, PSP_SAS_ADSR_EVERYTHING,
                                 PSP_SAS_ADSR_CURVE_MODE_LINEAR_INCREASE,
                                 PSP_SAS_ADSR_CURVE_MODE_LINEAR_DECREASE,
                                 PSP_SAS_ADSR_CURVE_MODE_LINEAR_DECREASE,
                                 PSP_SAS_ADSR_CURVE_MODE_LINEAR_DECREASE);
    if (rc == 0) {
        rc = __sceSasSetADSR(&s_sas_key_core, 0, PSP_SAS_ADSR_EVERYTHING, 0x40000000, 0x00100000, 0,
                             0x00040000);
    }
    if (rc == 0) rc = __sceSasSetSL(&s_sas_key_core, 0, 0x40000000);
    return rc;
}

/* Runs `grains` grains. With a window, keeps every 16th left sample there and returns the index of
   the first sample that is not 0. *failed keeps the first __sceSasCore answer that is not 0. */
static uint32_t sas_key_run(uint32_t grains, uint32_t *window, uint32_t *failed) {
    uint32_t first = 0xffffffffu;
    for (uint32_t g = 0; g < grains; g++) {
        const uint32_t rc = (uint32_t)__sceSasCore(&s_sas_key_core, s_sas_key_out);
        if (rc != 0u && *failed == 0u) *failed = rc;
        for (uint32_t f = 0; window != NULL && f < (uint32_t)SAS_KEY_GRAIN; f++) {
            const uint32_t at = g * (uint32_t)SAS_KEY_GRAIN + f;
            const uint32_t left = (uint32_t)(uint16_t)s_sas_key_out[2u * f];
            if (left != 0u && first == 0xffffffffu) first = at;
            if (at % SAS_KEY_STRIDE == 0u) {
                const uint32_t slot = at / SAS_KEY_STRIDE;
                window[slot / 2u] |= left << ((slot & 1u) * 16u);
            }
        }
    }
    return first;
}

static void sas_key_cell(int emulated, uint32_t idx, int sascore_ok) {
    const SasKeyCell *c = &k_sas_key_cells[idx];
    const char *status = sascore_ok ? "PASS" : "SKIP";
    char case_id[48];
    uint32_t calls[SAS_KEY_WORDS], set[SAS_KEY_WORDS], key[SAS_KEY_WORDS];
    for (uint32_t i = 0; i < SAS_KEY_WORDS; i++) calls[i] = set[i] = key[i] = 0u;
    if (sascore_ok) {
        probe_step(emulated, "sas-key", c->name);
        calls[0] = (uint32_t)__sceSasInit(&s_sas_key_core, SAS_KEY_GRAIN, 32, PSP_SAS_OUTPUTMODE_STEREO,
                                          PSP_SAS_SAMPLE_RATE);
        calls[1] = c->sound ? (uint32_t)__sceSasSetVoice(&s_sas_key_core, 0, s_sas_key_first,
                                                         (int)sizeof(s_sas_key_first), 1)
                            : SAS_KEY_NOT_CALLED;
        calls[2] = (uint32_t)__sceSasSetVolume(&s_sas_key_core, 0, 0x1000, 0x1000, 0, 0);
        calls[3] = (uint32_t)sas_key_envelope();
        calls[4] = (uint32_t)__sceSasSetKeyOn(&s_sas_key_core, 0);
        (void)sas_key_run(c->before, NULL, &calls[13]);
        calls[5] = (uint32_t)__sceSasGetEnvelopeHeight(&s_sas_key_core, 0);
        calls[6] = c->pcm ? (uint32_t)__sceSasSetVoicePCM(&s_sas_key_core, 0, s_sas_key_pcm,
                                                          (int)SAS_KEY_PCM_SAMPLES, -1)
                          : (uint32_t)__sceSasSetVoice(&s_sas_key_core, 0, s_sas_key_steps,
                                                       (int)sizeof(s_sas_key_steps), 1);
        calls[7] = (uint32_t)__sceSasGetEnvelopeHeight(&s_sas_key_core, 0);
        calls[14] = sas_key_run(SAS_KEY_GRAINS, set, &calls[13]);
        calls[8] = (uint32_t)__sceSasGetEnvelopeHeight(&s_sas_key_core, 0);
        calls[9] = (uint32_t)__sceSasGetEndFlag(&s_sas_key_core);
        calls[10] = (uint32_t)__sceSasSetKeyOn(&s_sas_key_core, 0);
        calls[15] = sas_key_run(SAS_KEY_GRAINS, key, &calls[13]);
        calls[11] = (uint32_t)__sceSasGetEnvelopeHeight(&s_sas_key_core, 0);
        calls[12] = (uint32_t)__sceSasGetEndFlag(&s_sas_key_core);
    }
    (void)snprintf(case_id, sizeof(case_id), "sas-key-%s-calls", c->name);
    sas_key_record(emulated, case_id, status, calls, SAS_KEY_WORDS);
    (void)snprintf(case_id, sizeof(case_id), "sas-key-%s-set", c->name);
    sas_key_record(emulated, case_id, status, set, SAS_KEY_WORDS);
    (void)snprintf(case_id, sizeof(case_id), "sas-key-%s-key", c->name);
    sas_key_record(emulated, case_id, status, key, SAS_KEY_WORDS);
}

static void run_sas_key(int emulated) {
    /* Filter 0, shift 4: a nibble n gives the sample n << 8. The first block starts the loop (flag
       0x06), the last one ends and repeats it (0x03). */
    for (uint32_t b = 0; b < SAS_KEY_VAG_BLOCKS; b++) {
        unsigned char *first = s_sas_key_first + b * 16u;
        unsigned char *step = s_sas_key_steps + b * 16u;
        const unsigned nibble = (unsigned)(((int)(b % 15u) - 7) & 0xf);
        first[0] = step[0] = 0x04;
        first[1] = step[1] = b == 0u ? 0x06 : (b + 1u == SAS_KEY_VAG_BLOCKS ? 0x03 : 0x00);
        for (int i = 2; i < 16; i++) {
            first[i] = 0x77;
            step[i] = (unsigned char)(nibble | (nibble << 4));
        }
    }
    for (uint32_t i = 0; i < SAS_KEY_PCM_SAMPLES; i++) s_sas_key_pcm[i] = (short)(0x1000u + 8u * i);
    uint32_t load[4] = {0u, 0u, 0u, 0u};
    probe_step(emulated, "sas-key", "load-avcodec");
    load[0] = (uint32_t)sceUtilityLoadAvModule(PSP_AV_MODULE_AVCODEC);
    probe_step(emulated, "sas-key", "load-sascore");
    load[1] = (uint32_t)sceUtilityLoadAvModule(PSP_AV_MODULE_SASCORE);
    const int sascore_ok = load[1] == 0u;
    if (sascore_ok) {
        probe_step(emulated, "sas-key", "init");
        load[2] = (uint32_t)__sceSasInit(&s_sas_key_core, SAS_KEY_GRAIN, 32, PSP_SAS_OUTPUTMODE_STEREO,
                                         PSP_SAS_SAMPLE_RATE);
        load[3] = (uint32_t)__sceSasGetGrain(&s_sas_key_core);
    }
    sas_key_record(emulated, "sas-key-load", "PASS", load, 4u);
    for (uint32_t i = 0; i < SAS_KEY_CELLS; i++) sas_key_cell(emulated, i, sascore_ok);
    const uint32_t done[1] = {s_sas_key_records};
    /* PASS: the run completed. It is not a correctness verdict. */
    sas_key_record(emulated, "sas-key-done", sascore_ok ? "PASS" : "SKIP", done, 1u);
    /* Unload what this case loaded, newest first, as sas-mix does. No SAS call follows. */
    if (sascore_ok) {
        probe_step(emulated, "sas-key", "unload-sascore");
        (void)sceUtilityUnloadAvModule(PSP_AV_MODULE_SASCORE);
    }
    if (load[0] == 0u) {
        probe_step(emulated, "sas-key", "unload-avcodec");
        (void)sceUtilityUnloadAvModule(PSP_AV_MODULE_AVCODEC);
    }
    probe_step(emulated, "sas-key", "park");
    probe_teardown(emulated);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_NEXT
#include <pspsascore.h>
#include <psputility_avmodules.h>
/* #5651: what PSP-SAS-005 left open. A VAG set over a playing VAG left the first sound's level in the
   output, but every sample of that sound was the same. Here the level changes from block to block, so
   the records tell "the first sound plays on" from "its last sample is held", and they reach past its end.
   Voice 0 of one core (grain 256, 32 voices, interleaved stereo), initialised fresh for each cell, at full
   volume and pitch 0x1000, its envelope held at the top as in sas-key. A cell keys the voice on with the
   first sound, runs two grains, sets the second one with no key-off, runs four grains, sends a key-off and
   a key-on, and runs two more. Both sounds are 32 blocks (896 samples):
   - block b of the first one holds ((b % 7) + 1) << 8 in all 28 samples: 0x0100 to 0x0700;
   - block b of the second one holds the same level negated, so the sign names the sound.
   The first sound's last sample comes 928 samples after its key-on, inside the four grains.
     loop   the first sound loops (flags 0x06 and 0x03);
     end    it does not (loop 0, flag 0x01 on its last block).
   Nothing is compared on the console: status PASS means the calls ran and were recorded, SKIP the same
   shape when SASCORE does not load.

   Records (test_id PSP-SAS-006), the fixed sequence parse_golden registers for sas-next:
   - sas-next-load (4 words: AVCODEC load, SASCORE load, init, grain).
   - sas-next-<cell>-calls (16 words): init, the first SetVoice, SetVolume, the envelope setters,
     the first KeyOn, the second SetVoice, the height right after it, the height and the end flag after
     the four grains, KeyOff, the second KeyOn, the height and the end flag after the last two grains, the
     first __sceSasCore answer that is not 0 (0: none), and the first sample that is not 0 in the
     four grains and in the last two (0xffffffff: none).
   - sas-next-<cell>-before, -seta, -setb and -key (16 words each): every 16th left sample of the
     two grains before the setter, of the first and the second two after it, and of the two after the
     second KeyOn, two per word, the earlier one low.
   - sas-next-done (out0: the record count before it).
   Synthetic data only. */
#define SAS_NEXT_GRAIN 256
#define SAS_NEXT_BLOCKS 32u
#define SAS_NEXT_PAIR 2u
#define SAS_NEXT_STRIDE 16u
#define SAS_NEXT_WORDS 16u
#define SAS_NEXT_TEST_ID "PSP-SAS-006"
#define SAS_NEXT_LINE_MAX 640
_Static_assert(sizeof("NAKAGAWA_PSP_TEST schema=1 test_id=" SAS_NEXT_TEST_ID " case_id= status=SKIP "
                      "result=0x00000000") + 40u + SAS_NEXT_WORDS * sizeof(" out15=0x00000000") + 2u
                   <= SAS_NEXT_LINE_MAX, "a sas-next record fits its line buffer");
_Static_assert(SAS_NEXT_PAIR * SAS_NEXT_GRAIN == 2u * SAS_NEXT_WORDS * SAS_NEXT_STRIDE,
               "one record holds every 16th sample of two grains");
_Static_assert(SAS_NEXT_BLOCKS * 28u > SAS_NEXT_PAIR * SAS_NEXT_GRAIN &&
                   SAS_NEXT_BLOCKS * 28u + 33u < 3u * SAS_NEXT_PAIR * SAS_NEXT_GRAIN,
               "the first sound ends inside the four grains after the setter");

static SceSasCore s_sas_next_core __attribute__((aligned(64)));
static unsigned char s_sas_next_first[SAS_NEXT_BLOCKS * 16u] __attribute__((aligned(64)));
static unsigned char s_sas_next_second[SAS_NEXT_BLOCKS * 16u] __attribute__((aligned(64)));
static short s_sas_next_out[SAS_NEXT_GRAIN * 2] __attribute__((aligned(64)));
static uint32_t s_sas_next_records;

typedef struct {
    const char *name;
    uint32_t loop;
} SasNextCell;
static const SasNextCell k_sas_next_cells[] = {
    {"loop", 1u},
    {"end", 0u},
};
#define SAS_NEXT_CELLS (sizeof(k_sas_next_cells) / sizeof(k_sas_next_cells[0]))

static void sas_next_record(int emulated, const char *case_id, const char *status, const uint32_t *out,
                            uint32_t count) {
    char line[SAS_NEXT_LINE_MAX];
    int used = snprintf(line, sizeof(line),
                        "NAKAGAWA_PSP_TEST schema=1 test_id=" SAS_NEXT_TEST_ID " case_id=%s "
                        "status=%s result=0x00000000",
                        case_id, status);
    for (uint32_t i = 0; i < count && used > 0 && used < (int)sizeof(line) - 24; i++) {
        used += snprintf(line + used, sizeof(line) - (size_t)used, " out%u=0x%08x",
                         (unsigned int)i, (unsigned int)out[i]);
    }
    if (used <= 0 || used >= (int)sizeof(line) - 2) return;
    line[used++] = '\n';
    line[used] = '\0';
    s_sas_next_records++;
    probe_emit_durable(emulated, line, (size_t)used);
}

/* The envelope held at its top, as sas-key does. The first failing answer, or 0. */
static int sas_next_envelope(void) {
    int rc = __sceSasSetADSRmode(&s_sas_next_core, 0, PSP_SAS_ADSR_EVERYTHING,
                                 PSP_SAS_ADSR_CURVE_MODE_LINEAR_INCREASE,
                                 PSP_SAS_ADSR_CURVE_MODE_LINEAR_DECREASE,
                                 PSP_SAS_ADSR_CURVE_MODE_LINEAR_DECREASE,
                                 PSP_SAS_ADSR_CURVE_MODE_LINEAR_DECREASE);
    if (rc == 0) {
        rc = __sceSasSetADSR(&s_sas_next_core, 0, PSP_SAS_ADSR_EVERYTHING, 0x40000000, 0x00100000, 0,
                             0x00040000);
    }
    if (rc == 0) rc = __sceSasSetSL(&s_sas_next_core, 0, 0x40000000);
    return rc;
}

/* Runs two grains and keeps every 16th left sample. Returns the index of the first sample that is not
   0. *failed keeps the first __sceSasCore answer that is not 0. */
static uint32_t sas_next_run(uint32_t *window, uint32_t *failed) {
    uint32_t first = 0xffffffffu;
    for (uint32_t g = 0; g < SAS_NEXT_PAIR; g++) {
        const uint32_t rc = (uint32_t)__sceSasCore(&s_sas_next_core, s_sas_next_out);
        if (rc != 0u && *failed == 0u) *failed = rc;
        for (uint32_t f = 0; f < (uint32_t)SAS_NEXT_GRAIN; f++) {
            const uint32_t at = g * (uint32_t)SAS_NEXT_GRAIN + f;
            const uint32_t left = (uint32_t)(uint16_t)s_sas_next_out[2u * f];
            if (left != 0u && first == 0xffffffffu) first = at;
            if (at % SAS_NEXT_STRIDE == 0u) {
                const uint32_t slot = at / SAS_NEXT_STRIDE;
                window[slot / 2u] |= left << ((slot & 1u) * 16u);
            }
        }
    }
    return first;
}

static void sas_next_cell(int emulated, uint32_t idx, int sascore_ok) {
    const SasNextCell *c = &k_sas_next_cells[idx];
    const char *status = sascore_ok ? "PASS" : "SKIP";
    static const char *const k_parts[4] = {"before", "seta", "setb", "key"};
    char case_id[48];
    uint32_t calls[SAS_NEXT_WORDS], window[4][SAS_NEXT_WORDS];
    for (uint32_t i = 0; i < SAS_NEXT_WORDS; i++) {
        calls[i] = 0u;
        for (uint32_t w = 0; w < 4u; w++) window[w][i] = 0u;
    }
    if (sascore_ok) {
        probe_step(emulated, "sas-next", c->name);
        s_sas_next_first[1] = c->loop ? 0x06 : 0x00;
        s_sas_next_first[(SAS_NEXT_BLOCKS - 1u) * 16u + 1u] = c->loop ? 0x03 : 0x01;
        calls[0] = (uint32_t)__sceSasInit(&s_sas_next_core, SAS_NEXT_GRAIN, 32, PSP_SAS_OUTPUTMODE_STEREO,
                                          PSP_SAS_SAMPLE_RATE);
        calls[1] = (uint32_t)__sceSasSetVoice(&s_sas_next_core, 0, s_sas_next_first,
                                              (int)sizeof(s_sas_next_first), (int)c->loop);
        calls[2] = (uint32_t)__sceSasSetVolume(&s_sas_next_core, 0, 0x1000, 0x1000, 0, 0);
        calls[3] = (uint32_t)sas_next_envelope();
        calls[4] = (uint32_t)__sceSasSetKeyOn(&s_sas_next_core, 0);
        (void)sas_next_run(window[0], &calls[13]);
        calls[5] = (uint32_t)__sceSasSetVoice(&s_sas_next_core, 0, s_sas_next_second,
                                              (int)sizeof(s_sas_next_second), 1);
        calls[6] = (uint32_t)__sceSasGetEnvelopeHeight(&s_sas_next_core, 0);
        calls[14] = sas_next_run(window[1], &calls[13]);
        const uint32_t later = sas_next_run(window[2], &calls[13]);
        if (calls[14] == 0xffffffffu && later != 0xffffffffu)
            calls[14] = SAS_NEXT_PAIR * (uint32_t)SAS_NEXT_GRAIN + later;
        calls[7] = (uint32_t)__sceSasGetEnvelopeHeight(&s_sas_next_core, 0);
        calls[8] = (uint32_t)__sceSasGetEndFlag(&s_sas_next_core);
        calls[9] = (uint32_t)__sceSasSetKeyOff(&s_sas_next_core, 0);
        calls[10] = (uint32_t)__sceSasSetKeyOn(&s_sas_next_core, 0);
        calls[15] = sas_next_run(window[3], &calls[13]);
        calls[11] = (uint32_t)__sceSasGetEnvelopeHeight(&s_sas_next_core, 0);
        calls[12] = (uint32_t)__sceSasGetEndFlag(&s_sas_next_core);
    }
    (void)snprintf(case_id, sizeof(case_id), "sas-next-%s-calls", c->name);
    sas_next_record(emulated, case_id, status, calls, SAS_NEXT_WORDS);
    for (uint32_t w = 0; w < 4u; w++) {
        (void)snprintf(case_id, sizeof(case_id), "sas-next-%s-%s", c->name, k_parts[w]);
        sas_next_record(emulated, case_id, status, window[w], SAS_NEXT_WORDS);
    }
}

static void run_sas_next(int emulated) {
    /* Filter 0, shift 4: a nibble n gives the sample n << 8. The first sound's flags are the cell's. */
    for (uint32_t b = 0; b < SAS_NEXT_BLOCKS; b++) {
        unsigned char *first = s_sas_next_first + b * 16u;
        unsigned char *second = s_sas_next_second + b * 16u;
        const unsigned level = b % 7u + 1u, negated = (0u - level) & 0xfu;
        first[0] = second[0] = 0x04;
        first[1] = 0x00;
        second[1] = b == 0u ? 0x06 : (b + 1u == SAS_NEXT_BLOCKS ? 0x03 : 0x00);
        for (int i = 2; i < 16; i++) {
            first[i] = (unsigned char)(level | (level << 4));
            second[i] = (unsigned char)(negated | (negated << 4));
        }
    }
    uint32_t load[4] = {0u, 0u, 0u, 0u};
    probe_step(emulated, "sas-next", "load-avcodec");
    load[0] = (uint32_t)sceUtilityLoadAvModule(PSP_AV_MODULE_AVCODEC);
    probe_step(emulated, "sas-next", "load-sascore");
    load[1] = (uint32_t)sceUtilityLoadAvModule(PSP_AV_MODULE_SASCORE);
    const int sascore_ok = load[1] == 0u;
    if (sascore_ok) {
        probe_step(emulated, "sas-next", "init");
        load[2] = (uint32_t)__sceSasInit(&s_sas_next_core, SAS_NEXT_GRAIN, 32, PSP_SAS_OUTPUTMODE_STEREO,
                                         PSP_SAS_SAMPLE_RATE);
        load[3] = (uint32_t)__sceSasGetGrain(&s_sas_next_core);
    }
    sas_next_record(emulated, "sas-next-load", "PASS", load, 4u);
    for (uint32_t i = 0; i < SAS_NEXT_CELLS; i++) sas_next_cell(emulated, i, sascore_ok);
    const uint32_t done[1] = {s_sas_next_records};
    /* PASS: the run completed. It is not a correctness verdict. */
    sas_next_record(emulated, "sas-next-done", sascore_ok ? "PASS" : "SKIP", done, 1u);
    /* Unload what this case loaded, newest first, as sas-key does. No SAS call follows. */
    if (sascore_ok) {
        probe_step(emulated, "sas-next", "unload-sascore");
        (void)sceUtilityUnloadAvModule(PSP_AV_MODULE_SASCORE);
    }
    if (load[0] == 0u) {
        probe_step(emulated, "sas-next", "unload-avcodec");
        (void)sceUtilityUnloadAvModule(PSP_AV_MODULE_AVCODEC);
    }
    probe_step(emulated, "sas-next", "park");
    probe_teardown(emulated);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_END
#include <pspsascore.h>
#include <psputility_avmodules.h>
/* #6094: when __sceSasGetEndFlag changes. Every record so far reads it after a grain or after an init, never
   between a key-on and the next grain, where a game that polls it right after starting a sound reads it. The
   runtime keeps the flags of the last grain there, as pspsascore.h words it; no PSP has been asked. A sound
   also starts 33 samples late on a PSP (PSP-SAS-003) and not in the runtime, so the grain that reports a
   short sound's end can differ; the two length cells ask on which side of a grain each length falls.
   One core, grain 256, initialised fresh for each cell; the envelope is held at the top as in sas-key.
   Nothing is compared on the console: status PASS means the calls ran and were recorded, SKIP the same
   shape when SASCORE does not load.

   Records (test_id PSP-SAS-011), the fixed sequence parse_golden registers for sas-end. "flag" is the whole
   __sceSasGetEndFlag word; a grain is one __sceSasCore call whose answer is dropped unless named.
   - sas-end-load (4 words: AVCODEC load, SASCORE load, init, grain).
   - Then 16 words each, unused ones 0:
     key     init, flag, SetVoice (a looping VAG), flag, KeyOn, flag, KeyOn, grain's answer, flag, KeyOff, flag,
             KeyOn, flag, height, grain's answer, flag.
     again   a VAG of 10 blocks: SetVoice, KeyOn, flag after four grains, KeyOn, flag, one grain, flag, three
             grains, flag, KeyOn, KeyOff, flag, one grain, flag, height, KeyOn, flag.
     quick   the looping VAG, no grain between: KeyOn, KeyOff, KeyOff, KeyOn, KeyOff, flag, one grain, flag,
             height, KeyOff, KeyOn, one grain, flag, the first sample that is not 0 of that grain.
     vag     lengths of 1, 7, 8, 9, 10, 17, 18 and 19 blocks (28 samples each): for each, the grain, counted from 1,
             after which the flag is set, and the last left sample that is not 0. 0xffffffff: none in four grains.
     pcm     the same for PCM sounds of 128, 222, 223, 224, 255, 256, 479 and 480 samples.
     pause   the looping VAG: SetVoice, KeyOn, SetPause, flag, one grain, flag, resume, flag, one grain, flag,
             SetPause, flag, KeyOff, resume, one grain, flag, height.
     set     the looping VAG plays two grains, then a PCM sound is set: flag before, SetVoicePCM, flag, one
             grain, flag, one grain, flag, KeyOn, flag, one grain, flag.
     mix     __sceSasCoreWithMix: KeyOn, a call with volume 0x1001, its flag, a call with 0x1000, its flag.
     voices  a core of 16 voices: init, flag, one grain, flag, SetVoice 15, KeyOn 15, flag, one grain, flag,
             KeyOn 16, KeyOff 16; a core of 1 voice: init, flag, one grain, flag.
     bare    a voice without a sound: KeyOn, flag, KeyOff with no grain between, KeyOff, KeyOn, one grain, flag,
             KeyOff, KeyOn, KeyOn. The cell without a sound comes last.
   - sas-end-done (out0: the record count before it).
   Synthetic data only. */
#define SAS_END_GRAIN 256
#define SAS_END_BLOCKS 64u
#define SAS_END_WORDS 16u
#define SAS_END_NONE 0xffffffffu
#define SAS_END_TEST_ID "PSP-SAS-011"
#define SAS_END_LINE_MAX 640
_Static_assert(sizeof("NAKAGAWA_PSP_TEST schema=1 test_id=" SAS_END_TEST_ID " case_id= status=SKIP "
                      "result=0x00000000") + 40u + SAS_END_WORDS * sizeof(" out15=0x00000000") + 2u
                   <= SAS_END_LINE_MAX, "a sas-end record fits its line buffer");

static SceSasCore s_sas_end_core __attribute__((aligned(64)));
static unsigned char s_sas_end_loop[SAS_END_BLOCKS * 16u] __attribute__((aligned(64)));
static unsigned char s_sas_end_short[SAS_END_BLOCKS * 16u] __attribute__((aligned(64)));
static short s_sas_end_pcm[1024] __attribute__((aligned(64)));
static short s_sas_end_out[SAS_END_GRAIN * 2] __attribute__((aligned(64)));
static uint32_t s_sas_end_records;
static const uint32_t k_sas_end_blocks[8] = {1u, 7u, 8u, 9u, 10u, 17u, 18u, 19u};
static const uint32_t k_sas_end_samples[8] = {128u, 222u, 223u, 224u, 255u, 256u, 479u, 480u};

static void sas_end_record(int emulated, const char *cell, int ok, const uint32_t *out, uint32_t count) {
    char line[SAS_END_LINE_MAX];
    int used = snprintf(line, sizeof(line),
                        "NAKAGAWA_PSP_TEST schema=1 test_id=" SAS_END_TEST_ID " case_id=sas-end-%s "
                        "status=%s result=0x00000000",
                        cell, ok ? "PASS" : "SKIP");
    for (uint32_t i = 0; i < count && used > 0 && used < (int)sizeof(line) - 24; i++) {
        used += snprintf(line + used, sizeof(line) - (size_t)used, " out%u=0x%08x",
                         (unsigned int)i, (unsigned int)out[i]);
    }
    if (used <= 0 || used >= (int)sizeof(line) - 2) return;
    line[used++] = '\n';
    line[used] = '\0';
    s_sas_end_records++;
    probe_emit_durable(emulated, line, (size_t)used);
}

/* A fresh core with one voice at full volume and its envelope held at the top; the init's answer. */
static uint32_t sas_end_init(int voices, int voice) {
    const uint32_t rc = (uint32_t)__sceSasInit(&s_sas_end_core, SAS_END_GRAIN, voices, PSP_SAS_OUTPUTMODE_STEREO,
                                               PSP_SAS_SAMPLE_RATE);
    (void)__sceSasSetVolume(&s_sas_end_core, voice, 0x1000, 0x1000, 0, 0);
    (void)__sceSasSetADSRmode(&s_sas_end_core, voice, PSP_SAS_ADSR_EVERYTHING,
                              PSP_SAS_ADSR_CURVE_MODE_LINEAR_INCREASE, PSP_SAS_ADSR_CURVE_MODE_LINEAR_DECREASE,
                              PSP_SAS_ADSR_CURVE_MODE_LINEAR_DECREASE, PSP_SAS_ADSR_CURVE_MODE_LINEAR_DECREASE);
    (void)__sceSasSetADSR(&s_sas_end_core, voice, PSP_SAS_ADSR_EVERYTHING, 0x40000000, 0x00100000, 0, 0x00040000);
    (void)__sceSasSetSL(&s_sas_end_core, voice, 0x40000000);
    return rc;
}

static uint32_t sas_end_vag(int voice, unsigned char *vag, uint32_t blocks, int loop) {
    return (uint32_t)__sceSasSetVoice(&s_sas_end_core, voice, vag, (int)(blocks * 16u), loop);
}
static uint32_t sas_end_on(int voice) { return (uint32_t)__sceSasSetKeyOn(&s_sas_end_core, voice); }
static uint32_t sas_end_off(int voice) { return (uint32_t)__sceSasSetKeyOff(&s_sas_end_core, voice); }
static uint32_t sas_end_flag(void) { return (uint32_t)__sceSasGetEndFlag(&s_sas_end_core); }
static uint32_t sas_end_height(void) { return (uint32_t)__sceSasGetEnvelopeHeight(&s_sas_end_core, 0); }
static uint32_t sas_end_pause(int on) { return (uint32_t)__sceSasSetPause(&s_sas_end_core, 1, on); }

/* Runs the grains; the last one's answer. */
static uint32_t sas_end_run(uint32_t grains) {
    uint32_t rc = 0u;
    for (uint32_t g = 0; g < grains; g++) rc = (uint32_t)__sceSasCore(&s_sas_end_core, s_sas_end_out);
    return rc;
}

/* The keyed voice for four grains: the first grain after which its flag is set, and its last sample. */
static void sas_end_length(uint32_t *w) {
    w[0] = w[1] = SAS_END_NONE;
    for (uint32_t g = 0; g < 4u; g++) {
        (void)sas_end_run(1u);
        if (w[0] == SAS_END_NONE && (sas_end_flag() & 1u) != 0u) w[0] = g + 1u;
        for (uint32_t f = 0; f < (uint32_t)SAS_END_GRAIN; f++)
            if (s_sas_end_out[2u * f] != 0) w[1] = g * (uint32_t)SAS_END_GRAIN + f;
    }
}

static void sas_end_key(uint32_t *w) {
    w[0] = sas_end_init(32, 0);
    w[1] = sas_end_flag();
    w[2] = sas_end_vag(0, s_sas_end_loop, SAS_END_BLOCKS, 1);
    w[3] = sas_end_flag();
    w[4] = sas_end_on(0);
    w[5] = sas_end_flag();
    w[6] = sas_end_on(0);
    w[7] = sas_end_run(1u);
    w[8] = sas_end_flag();
    w[9] = sas_end_off(0);
    w[10] = sas_end_flag();
    w[11] = sas_end_on(0);
    w[12] = sas_end_flag();
    w[13] = sas_end_height();
    w[14] = sas_end_run(1u);
    w[15] = sas_end_flag();
}

/* The first `blocks` blocks of the short sound, the last one marked as its end. */
static uint32_t sas_end_short(uint32_t blocks) {
    for (uint32_t b = 0; b < SAS_END_BLOCKS; b++) s_sas_end_short[b * 16u + 1u] = b + 1u == blocks ? 0x01 : 0x00;
    sceKernelDcacheWritebackAll();
    return sas_end_vag(0, s_sas_end_short, blocks, 0);
}

static void sas_end_again(uint32_t *w) {
    (void)sas_end_init(32, 0);
    w[0] = sas_end_short(10u);
    w[1] = sas_end_on(0);
    (void)sas_end_run(4u);
    w[2] = sas_end_flag();
    w[3] = sas_end_on(0);
    w[4] = sas_end_flag();
    (void)sas_end_run(1u);
    w[5] = sas_end_flag();
    (void)sas_end_run(3u);
    w[6] = sas_end_flag();
    w[7] = sas_end_on(0);
    w[8] = sas_end_off(0);
    w[9] = sas_end_flag();
    (void)sas_end_run(1u);
    w[10] = sas_end_flag();
    w[11] = sas_end_height();
    w[12] = sas_end_on(0);
    w[13] = sas_end_flag();
}

static void sas_end_quick(uint32_t *w) {
    (void)sas_end_init(32, 0);
    (void)sas_end_vag(0, s_sas_end_loop, SAS_END_BLOCKS, 1);
    w[0] = sas_end_on(0);
    w[1] = sas_end_off(0);
    w[2] = sas_end_off(0);
    w[3] = sas_end_on(0);
    w[4] = sas_end_off(0);
    w[5] = sas_end_flag();
    (void)sas_end_run(1u);
    w[6] = sas_end_flag();
    w[7] = sas_end_height();
    w[8] = sas_end_off(0);
    w[9] = sas_end_on(0);
    (void)sas_end_run(1u);
    w[10] = sas_end_flag();
    w[11] = SAS_END_NONE;
    for (uint32_t f = 0; f < (uint32_t)SAS_END_GRAIN; f++)
        if (w[11] == SAS_END_NONE && s_sas_end_out[2u * f] != 0) w[11] = f;
}

static void sas_end_vag_lengths(uint32_t *w) {
    for (uint32_t i = 0; i < 8u; i++) {
        (void)sas_end_init(32, 0);
        (void)sas_end_short(k_sas_end_blocks[i]);
        (void)sas_end_on(0);
        sas_end_length(&w[2u * i]);
    }
}

static void sas_end_pcm_lengths(uint32_t *w) {
    for (uint32_t i = 0; i < 8u; i++) {
        (void)sas_end_init(32, 0);
        (void)__sceSasSetVoicePCM(&s_sas_end_core, 0, s_sas_end_pcm, (int)k_sas_end_samples[i], -1);
        (void)sas_end_on(0);
        sas_end_length(&w[2u * i]);
    }
}

static void sas_end_paused(uint32_t *w) {
    (void)sas_end_init(32, 0);
    w[0] = sas_end_vag(0, s_sas_end_loop, SAS_END_BLOCKS, 1);
    w[1] = sas_end_on(0);
    w[2] = sas_end_pause(1);
    w[3] = sas_end_flag();
    (void)sas_end_run(1u);
    w[4] = sas_end_flag();
    w[5] = sas_end_pause(0);
    w[6] = sas_end_flag();
    (void)sas_end_run(1u);
    w[7] = sas_end_flag();
    w[8] = sas_end_pause(1);
    w[9] = sas_end_flag();
    w[10] = sas_end_off(0);
    w[11] = sas_end_pause(0);
    (void)sas_end_run(1u);
    w[12] = sas_end_flag();
    w[13] = sas_end_height();
}

static void sas_end_set(uint32_t *w) {
    (void)sas_end_init(32, 0);
    (void)sas_end_vag(0, s_sas_end_loop, SAS_END_BLOCKS, 1);
    (void)sas_end_on(0);
    (void)sas_end_run(2u);
    w[0] = sas_end_flag();
    w[1] = (uint32_t)__sceSasSetVoicePCM(&s_sas_end_core, 0, s_sas_end_pcm, 1024, -1);
    w[2] = sas_end_flag();
    (void)sas_end_run(1u);
    w[3] = sas_end_flag();
    (void)sas_end_run(1u);
    w[4] = sas_end_flag();
    w[5] = sas_end_on(0);
    w[6] = sas_end_flag();
    (void)sas_end_run(1u);
    w[7] = sas_end_flag();
}

static void sas_end_mix(uint32_t *w) {
    (void)sas_end_init(32, 0);
    (void)sas_end_vag(0, s_sas_end_loop, SAS_END_BLOCKS, 1);
    w[0] = sas_end_on(0);
    memset(s_sas_end_out, 0, sizeof(s_sas_end_out));
    w[1] = (uint32_t)__sceSasCoreWithMix(&s_sas_end_core, s_sas_end_out, 0x1001, 0x1000);
    w[2] = sas_end_flag();
    w[3] = (uint32_t)__sceSasCoreWithMix(&s_sas_end_core, s_sas_end_out, 0x1000, 0x1000);
    w[4] = sas_end_flag();
}

static void sas_end_voices(uint32_t *w) {
    w[0] = sas_end_init(16, 15);
    w[1] = sas_end_flag();
    (void)sas_end_run(1u);
    w[2] = sas_end_flag();
    w[3] = sas_end_vag(15, s_sas_end_loop, SAS_END_BLOCKS, 1);
    w[4] = sas_end_on(15);
    w[5] = sas_end_flag();
    (void)sas_end_run(1u);
    w[6] = sas_end_flag();
    w[7] = sas_end_on(16);
    w[8] = sas_end_off(16);
    w[9] = sas_end_init(1, 0);
    w[10] = sas_end_flag();
    (void)sas_end_run(1u);
    w[11] = sas_end_flag();
}

static void sas_end_bare(uint32_t *w) {
    (void)sas_end_init(32, 0);
    w[0] = sas_end_on(0);
    w[1] = sas_end_flag();
    w[2] = sas_end_off(0);
    w[3] = sas_end_off(0);
    w[4] = sas_end_on(0);
    (void)sas_end_run(1u);
    w[5] = sas_end_flag();
    w[6] = sas_end_off(0);
    w[7] = sas_end_on(0);
    w[8] = sas_end_on(0);
}

typedef struct {
    const char *name;
    void (*run)(uint32_t *w);
} SasEndCell;
static const SasEndCell k_sas_end_cells[] = {
    {"key", sas_end_key},
    {"again", sas_end_again},
    {"quick", sas_end_quick},
    {"vag", sas_end_vag_lengths},
    {"pcm", sas_end_pcm_lengths},
    {"pause", sas_end_paused},
    {"set", sas_end_set},
    {"mix", sas_end_mix},
    {"voices", sas_end_voices},
    {"bare", sas_end_bare},
};

static void run_sas_end(int emulated) {
    /* Filter 0, shift 4: every nibble 7 gives 0x0700. One sound loops whole, the other ends where a cell says. */
    for (uint32_t b = 0; b < SAS_END_BLOCKS; b++) {
        s_sas_end_loop[b * 16u] = s_sas_end_short[b * 16u] = 0x04;
        s_sas_end_loop[b * 16u + 1u] = b == 0u ? 0x06 : (b + 1u == SAS_END_BLOCKS ? 0x03 : 0x00);
        for (uint32_t i = 2; i < 16u; i++) s_sas_end_loop[b * 16u + i] = s_sas_end_short[b * 16u + i] = 0x77;
    }
    for (uint32_t i = 0; i < 1024u; i++) s_sas_end_pcm[i] = 0x0700;
    sceKernelDcacheWritebackAll();
    uint32_t load[4] = {0u, 0u, 0u, 0u};
    probe_step(emulated, "sas-end", "load-avcodec");
    load[0] = (uint32_t)sceUtilityLoadAvModule(PSP_AV_MODULE_AVCODEC);
    probe_step(emulated, "sas-end", "load-sascore");
    load[1] = (uint32_t)sceUtilityLoadAvModule(PSP_AV_MODULE_SASCORE);
    const int ok = load[1] == 0u;
    if (ok) {
        probe_step(emulated, "sas-end", "init");
        load[2] = sas_end_init(32, 0);
        load[3] = (uint32_t)__sceSasGetGrain(&s_sas_end_core);
    }
    sas_end_record(emulated, "load", 1, load, 4u);
    for (uint32_t i = 0; i < sizeof(k_sas_end_cells) / sizeof(k_sas_end_cells[0]); i++) {
        uint32_t w[SAS_END_WORDS];
        memset(w, 0, sizeof(w));
        if (ok) {
            probe_step(emulated, "sas-end", k_sas_end_cells[i].name);
            k_sas_end_cells[i].run(w);
        }
        sas_end_record(emulated, k_sas_end_cells[i].name, ok, w, SAS_END_WORDS);
    }
    const uint32_t done[1] = {s_sas_end_records};
    /* PASS: the run completed. It is not a correctness verdict. */
    sas_end_record(emulated, "done", ok, done, 1u);
    /* Unload what this case loaded, newest first, as sas-key does. No SAS call follows. */
    if (ok) {
        probe_step(emulated, "sas-end", "unload-sascore");
        (void)sceUtilityUnloadAvModule(PSP_AV_MODULE_SASCORE);
    }
    if (load[0] == 0u) {
        probe_step(emulated, "sas-end", "unload-avcodec");
        (void)sceUtilityUnloadAvModule(PSP_AV_MODULE_AVCODEC);
    }
    probe_step(emulated, "sas-end", "park");
    probe_teardown(emulated);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_OFF
#include <pspsascore.h>
#include <psputility_avmodules.h>
/* #5651: what __sceSasSetKeyOff answers for the voices PSP-SAS-002 and PSP-SAS-006 have not asked. Those
   have a voice whose envelope or sound has ended (0x80420016) and one that plays (0). The runtime infers
   the refusal for "never", "bare" and "pcm" and answers 0 for the other three; none of that is measured.
   Voice 0 of one core (grain 256, 32 voices, interleaved stereo), initialised fresh for each cell, at full
   volume, its envelope held at the top as in sas-key. Every cell sends a key-off to a voice that is
     never      given a sound and never keyed on;
     pcm        playing a VAG when a PCM sound was set over it, two grains earlier;
     release    in its release, one grain after a first key-off;
     paused     playing and paused;
     bare       never given a sound nor keyed on;
     wait-core  keyed on without a sound, two grains earlier. The two cells without a sound come last.
   Nothing is compared on the console: status PASS means the calls ran and were recorded, SKIP the same
   shape when SASCORE does not load.

   Records (test_id PSP-SAS-007), the fixed sequence parse_golden registers for sas-off:
   - sas-off-load (4 words: AVCODEC load, SASCORE load, init, grain).
   - sas-off-<cell> (16 words): init, SetVoice, SetVolume, the envelope setters, KeyOn, the act (SetVoicePCM,
     the first KeyOff or SetPause), the height and the end flag before the key-off, the key-off, the height
     right after it, a second key-off, the end flag and the height one grain later (a paused voice is
     resumed first), a KeyOn, the first sample that is not 0 in the two grains after it (0xffffffff: none),
     and the first __sceSasCore or resume answer that is not 0 (0: none). A call the cell does not make
     reads 0xfffffffe.
   - sas-off-done (out0: the record count before it).
   Synthetic data only. */
#define SAS_OFF_GRAIN 256
#define SAS_OFF_BLOCKS 64u
#define SAS_OFF_PCM_SAMPLES 1024u
#define SAS_OFF_WORDS 16u
#define SAS_OFF_NOT_CALLED 0xfffffffeu
#define SAS_OFF_TEST_ID "PSP-SAS-007"
#define SAS_OFF_LINE_MAX 640
_Static_assert(sizeof("NAKAGAWA_PSP_TEST schema=1 test_id=" SAS_OFF_TEST_ID " case_id= status=SKIP "
                      "result=0x00000000") + 40u + SAS_OFF_WORDS * sizeof(" out15=0x00000000") + 2u
                   <= SAS_OFF_LINE_MAX, "a sas-off record fits its line buffer");

static SceSasCore s_sas_off_core __attribute__((aligned(64)));
static unsigned char s_sas_off_vag[SAS_OFF_BLOCKS * 16u] __attribute__((aligned(64)));
static short s_sas_off_pcm[SAS_OFF_PCM_SAMPLES] __attribute__((aligned(64)));
static short s_sas_off_out[SAS_OFF_GRAIN * 2] __attribute__((aligned(64)));
static uint32_t s_sas_off_records;

enum { SAS_OFF_NOTHING, SAS_OFF_PCM, SAS_OFF_KEY_OFF, SAS_OFF_PAUSE };
typedef struct {
    const char *name;
    uint32_t sound, key, before;   /* a VAG is set; the voice is keyed on; grains after that */
    int act;
    uint32_t after;                /* grains between the act and the key-off */
} SasOffCell;
static const SasOffCell k_sas_off_cells[] = {
    {"never", 1u, 0u, 0u, SAS_OFF_NOTHING, 0u},
    {"pcm", 1u, 1u, 2u, SAS_OFF_PCM, 2u},
    {"release", 1u, 1u, 2u, SAS_OFF_KEY_OFF, 1u},
    {"paused", 1u, 1u, 2u, SAS_OFF_PAUSE, 0u},
    {"bare", 0u, 0u, 0u, SAS_OFF_NOTHING, 0u},
    {"wait-core", 0u, 1u, 2u, SAS_OFF_NOTHING, 0u},
};
#define SAS_OFF_CELLS (sizeof(k_sas_off_cells) / sizeof(k_sas_off_cells[0]))

static void sas_off_record(int emulated, const char *case_id, const char *status, const uint32_t *out,
                           uint32_t count) {
    char line[SAS_OFF_LINE_MAX];
    int used = snprintf(line, sizeof(line),
                        "NAKAGAWA_PSP_TEST schema=1 test_id=" SAS_OFF_TEST_ID " case_id=%s "
                        "status=%s result=0x00000000",
                        case_id, status);
    for (uint32_t i = 0; i < count && used > 0 && used < (int)sizeof(line) - 24; i++) {
        used += snprintf(line + used, sizeof(line) - (size_t)used, " out%u=0x%08x",
                         (unsigned int)i, (unsigned int)out[i]);
    }
    if (used <= 0 || used >= (int)sizeof(line) - 2) return;
    line[used++] = '\n';
    line[used] = '\0';
    s_sas_off_records++;
    probe_emit_durable(emulated, line, (size_t)used);
}

/* The envelope held at its top, as sas-key does; the release takes 16 grains. The first failing answer, or 0. */
static int sas_off_envelope(void) {
    int rc = __sceSasSetADSRmode(&s_sas_off_core, 0, PSP_SAS_ADSR_EVERYTHING,
                                 PSP_SAS_ADSR_CURVE_MODE_LINEAR_INCREASE,
                                 PSP_SAS_ADSR_CURVE_MODE_LINEAR_DECREASE,
                                 PSP_SAS_ADSR_CURVE_MODE_LINEAR_DECREASE,
                                 PSP_SAS_ADSR_CURVE_MODE_LINEAR_DECREASE);
    if (rc == 0) {
        rc = __sceSasSetADSR(&s_sas_off_core, 0, PSP_SAS_ADSR_EVERYTHING, 0x40000000, 0x00100000, 0,
                             0x00040000);
    }
    if (rc == 0) rc = __sceSasSetSL(&s_sas_off_core, 0, 0x40000000);
    return rc;
}

/* Runs the grains. Returns the index of the first left sample that is not 0. *failed keeps the first
   __sceSasCore answer that is not 0. */
static uint32_t sas_off_run(uint32_t grains, uint32_t *failed) {
    uint32_t first = 0xffffffffu;
    for (uint32_t g = 0; g < grains; g++) {
        const uint32_t rc = (uint32_t)__sceSasCore(&s_sas_off_core, s_sas_off_out);
        if (rc != 0u && *failed == 0u) *failed = rc;
        for (uint32_t f = 0; f < (uint32_t)SAS_OFF_GRAIN; f++) {
            if (s_sas_off_out[2u * f] != 0 && first == 0xffffffffu) first = g * (uint32_t)SAS_OFF_GRAIN + f;
        }
    }
    return first;
}

static void sas_off_cell(int emulated, uint32_t idx, int sascore_ok) {
    const SasOffCell *c = &k_sas_off_cells[idx];
    char case_id[48];
    uint32_t w[SAS_OFF_WORDS];
    for (uint32_t i = 0; i < SAS_OFF_WORDS; i++) w[i] = 0u;
    if (sascore_ok) {
        probe_step(emulated, "sas-off", c->name);
        w[1] = w[4] = w[5] = SAS_OFF_NOT_CALLED;
        w[0] = (uint32_t)__sceSasInit(&s_sas_off_core, SAS_OFF_GRAIN, 32, PSP_SAS_OUTPUTMODE_STEREO,
                                      PSP_SAS_SAMPLE_RATE);
        if (c->sound)
            w[1] = (uint32_t)__sceSasSetVoice(&s_sas_off_core, 0, s_sas_off_vag, (int)sizeof(s_sas_off_vag), 1);
        w[2] = (uint32_t)__sceSasSetVolume(&s_sas_off_core, 0, 0x1000, 0x1000, 0, 0);
        w[3] = (uint32_t)sas_off_envelope();
        if (c->key) w[4] = (uint32_t)__sceSasSetKeyOn(&s_sas_off_core, 0);
        (void)sas_off_run(c->before, &w[15]);
        if (c->act == SAS_OFF_PCM)
            w[5] = (uint32_t)__sceSasSetVoicePCM(&s_sas_off_core, 0, s_sas_off_pcm, (int)SAS_OFF_PCM_SAMPLES, -1);
        if (c->act == SAS_OFF_KEY_OFF) w[5] = (uint32_t)__sceSasSetKeyOff(&s_sas_off_core, 0);
        if (c->act == SAS_OFF_PAUSE) w[5] = (uint32_t)__sceSasSetPause(&s_sas_off_core, 1, 1);
        (void)sas_off_run(c->after, &w[15]);
        w[6] = (uint32_t)__sceSasGetEnvelopeHeight(&s_sas_off_core, 0);
        w[7] = (uint32_t)__sceSasGetEndFlag(&s_sas_off_core);
        w[8] = (uint32_t)__sceSasSetKeyOff(&s_sas_off_core, 0);
        w[9] = (uint32_t)__sceSasGetEnvelopeHeight(&s_sas_off_core, 0);
        w[10] = (uint32_t)__sceSasSetKeyOff(&s_sas_off_core, 0);
        if (c->act == SAS_OFF_PAUSE) {
            const uint32_t rc = (uint32_t)__sceSasSetPause(&s_sas_off_core, 1, 0);
            if (rc != 0u && w[15] == 0u) w[15] = rc;
        }
        (void)sas_off_run(1u, &w[15]);
        w[11] = (uint32_t)__sceSasGetEndFlag(&s_sas_off_core);
        w[12] = (uint32_t)__sceSasGetEnvelopeHeight(&s_sas_off_core, 0);
        w[13] = (uint32_t)__sceSasSetKeyOn(&s_sas_off_core, 0);
        w[14] = sas_off_run(2u, &w[15]);
    }
    (void)snprintf(case_id, sizeof(case_id), "sas-off-%s", c->name);
    sas_off_record(emulated, case_id, sascore_ok ? "PASS" : "SKIP", w, SAS_OFF_WORDS);
}

static void run_sas_off(int emulated) {
    /* Filter 0, shift 4: every nibble 7 gives 0x0700. The whole sound loops. */
    for (uint32_t b = 0; b < SAS_OFF_BLOCKS; b++) {
        unsigned char *block = s_sas_off_vag + b * 16u;
        block[0] = 0x04;
        block[1] = b == 0u ? 0x06 : (b + 1u == SAS_OFF_BLOCKS ? 0x03 : 0x00);
        for (int i = 2; i < 16; i++) block[i] = 0x77;
    }
    for (uint32_t i = 0; i < SAS_OFF_PCM_SAMPLES; i++) s_sas_off_pcm[i] = (short)(0x1000u + 8u * i);
    uint32_t load[4] = {0u, 0u, 0u, 0u};
    probe_step(emulated, "sas-off", "load-avcodec");
    load[0] = (uint32_t)sceUtilityLoadAvModule(PSP_AV_MODULE_AVCODEC);
    probe_step(emulated, "sas-off", "load-sascore");
    load[1] = (uint32_t)sceUtilityLoadAvModule(PSP_AV_MODULE_SASCORE);
    const int sascore_ok = load[1] == 0u;
    if (sascore_ok) {
        probe_step(emulated, "sas-off", "init");
        load[2] = (uint32_t)__sceSasInit(&s_sas_off_core, SAS_OFF_GRAIN, 32, PSP_SAS_OUTPUTMODE_STEREO,
                                         PSP_SAS_SAMPLE_RATE);
        load[3] = (uint32_t)__sceSasGetGrain(&s_sas_off_core);
    }
    sas_off_record(emulated, "sas-off-load", "PASS", load, 4u);
    for (uint32_t i = 0; i < SAS_OFF_CELLS; i++) sas_off_cell(emulated, i, sascore_ok);
    const uint32_t done[1] = {s_sas_off_records};
    /* PASS: the run completed. It is not a correctness verdict. */
    sas_off_record(emulated, "sas-off-done", sascore_ok ? "PASS" : "SKIP", done, 1u);
    /* Unload what this case loaded, newest first, as sas-key does. No SAS call follows. */
    if (sascore_ok) {
        probe_step(emulated, "sas-off", "unload-sascore");
        (void)sceUtilityUnloadAvModule(PSP_AV_MODULE_SASCORE);
    }
    if (load[0] == 0u) {
        probe_step(emulated, "sas-off", "unload-avcodec");
        (void)sceUtilityUnloadAvModule(PSP_AV_MODULE_AVCODEC);
    }
    probe_step(emulated, "sas-off", "park");
    probe_teardown(emulated);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_REST
#include <pspsascore.h>
#include <psputility_avmodules.h>
/* #6094, #5864: the SAS calls Hot Shots Tennis makes that no record covers. Voice 0 of one core (grain
   256, 32 voices, interleaved stereo), initialised fresh for each cell, its envelope held at the top as in
   sas-key. Nothing is compared on the console: status PASS means the calls ran and were recorded, SKIP the
   same shape when SASCORE does not load. Synthetic data only.

   Records (test_id PSP-SAS-008), the fixed sequence parse_golden registers for sas-rest; 16 words each but
   the 4-word load record (AVCODEC load, SASCORE load, init, grain):
   - sas-rest-args-<group>: the answers of the calls listed at sas_rest_args, in order.
   - sas-rest-noise-<value>-calls: init, SetVolume, the envelope setters, SetNoise, KeyOn, the height and the
     end flag after the last grain, the first __sceSasCore answer that is not 0; then over the 64 grains that
     follow the recorded one the highest and the lowest left sample, the sum of the magnitudes / 256, the
     sign changes, the samples equal to the one before, the longest run of equal samples, the sum of the
     steps / 256, and the first left sample of the voice that is not 0.
   - sas-rest-noise-<value>-s<n>: 256 left samples in a row, from the 256th after the KeyOn, two per word, the
     earlier one low.
   - sas-rest-pitch-<cell>-calls and -w<n>: init, SetVoice, SetVolume, the envelope, the first SetPitch, KeyOn,
     the second SetPitch, the third, height, end flag, the first failing core answer; then every 8th left
     sample of six grains: two at the first pitch, two at the second, two at the third.
   - sas-rest-pause-calls and -w<n>: the same shape for a voice that is paused for two grains and resumed; see
     sas_rest_pause.
   - sas-rest-rev-<cell>-calls and -p<n>: init, SetVoice, SetVolume, the envelope, RevType, RevParam, RevEVOL,
     RevVON, KeyOn, the first failing core answer, the first sample that is not 0 on either side; then for
     each 64 samples of 32 grains the sample of the greatest magnitude, left low and right high, for a
     single 0x7000 sample sent to the effect alone.
   - sas-rest-done (out0: the record count before it). */
#define SAS_REST_GRAIN 256
#define SAS_REST_BLOCKS 64u
#define SAS_REST_WORDS 16u
#define SAS_REST_NOT_CALLED 0xfffffffeu
#define SAS_REST_TEST_ID "PSP-SAS-008"
#define SAS_REST_LINE_MAX 640
_Static_assert(sizeof("NAKAGAWA_PSP_TEST schema=1 test_id=" SAS_REST_TEST_ID " case_id= status=SKIP "
                      "result=0x00000000") + 40u + SAS_REST_WORDS * sizeof(" out15=0x00000000") + 2u
                   <= SAS_REST_LINE_MAX, "a sas-rest record fits its line buffer");

static SceSasCore s_sas_rest_core __attribute__((aligned(64)));
static unsigned char s_sas_rest_vag[SAS_REST_BLOCKS * 16u] __attribute__((aligned(64)));
static unsigned char s_sas_rest_click[SAS_REST_BLOCKS * 16u] __attribute__((aligned(64)));
static short s_sas_rest_out[SAS_REST_GRAIN * 2] __attribute__((aligned(64)));
static uint32_t s_sas_rest_words[128];
static uint32_t s_sas_rest_records;

static void sas_rest_record(int emulated, const char *case_id, int ok, const uint32_t *out, uint32_t count) {
    char line[SAS_REST_LINE_MAX];
    int used = snprintf(line, sizeof(line),
                        "NAKAGAWA_PSP_TEST schema=1 test_id=" SAS_REST_TEST_ID " case_id=%s "
                        "status=%s result=0x00000000", case_id, ok ? "PASS" : "SKIP");
    for (uint32_t i = 0; i < count && used > 0 && used < (int)sizeof(line) - 24; i++) {
        used += snprintf(line + used, sizeof(line) - (size_t)used, " out%u=0x%08x",
                         (unsigned int)i, (unsigned int)out[i]);
    }
    if (used <= 0 || used >= (int)sizeof(line) - 2) return;
    line[used++] = '\n';
    line[used] = '\0';
    s_sas_rest_records++;
    probe_emit_durable(emulated, line, (size_t)used);
}

/* s_sas_rest_words in records of 16, named <stem>0, <stem>1, ... */
static void sas_rest_dump(int emulated, const char *stem, int ok, uint32_t words) {
    char case_id[72];
    for (uint32_t r = 0; r * SAS_REST_WORDS < words; r++) {
        (void)snprintf(case_id, sizeof(case_id), "%s%u", stem, (unsigned int)r);
        sas_rest_record(emulated, case_id, ok, s_sas_rest_words + r * SAS_REST_WORDS, SAS_REST_WORDS);
    }
}

static uint32_t sas_rest_init(void) {
    return (uint32_t)__sceSasInit(&s_sas_rest_core, SAS_REST_GRAIN, 32, PSP_SAS_OUTPUTMODE_STEREO,
                                  PSP_SAS_SAMPLE_RATE);
}

/* The envelope held at its top, as sas-key does. The first failing answer, or 0. */
static uint32_t sas_rest_envelope(void) {
    int rc = __sceSasSetADSRmode(&s_sas_rest_core, 0, PSP_SAS_ADSR_EVERYTHING,
                                 PSP_SAS_ADSR_CURVE_MODE_LINEAR_INCREASE,
                                 PSP_SAS_ADSR_CURVE_MODE_LINEAR_DECREASE,
                                 PSP_SAS_ADSR_CURVE_MODE_LINEAR_DECREASE,
                                 PSP_SAS_ADSR_CURVE_MODE_LINEAR_DECREASE);
    if (rc == 0) {
        rc = __sceSasSetADSR(&s_sas_rest_core, 0, PSP_SAS_ADSR_EVERYTHING, 0x40000000, 0x00100000, 0,
                             0x00040000);
    }
    if (rc == 0) rc = __sceSasSetSL(&s_sas_rest_core, 0, 0x40000000);
    return (uint32_t)rc;
}

static void sas_rest_core(uint32_t *failed) {
    const uint32_t rc = (uint32_t)__sceSasCore(&s_sas_rest_core, s_sas_rest_out);
    if (rc != 0u && *failed == 0u) *failed = rc;
}

/* The arguments at and past their limits. Each group's calls go to a freshly initialised core with no
   voice keyed on. */
static void sas_rest_args(int emulated, int ok) {
    static const int k_noise[8] = {0, 1, 63, 64, 0x100, -1, 32, 0x7fffffff};
    static const int k_pitch[12] = {0, 1, 0xfff, 0x1000, 0x3fff, 0x4000, 0x4001, 0x5000, 0x10000, -1, -0x1000, 2};
    static const int k_type[14] = {-2, -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 0x100, -1};
    static const int k_param[16][2] = {{0, 0}, {127, 0}, {128, 0}, {129, 0}, {-1, 0}, {0, 127}, {0, 128}, {0, 129},
                                       {0, -1}, {128, 128}, {129, 129}, {-1, -1}, {64, 64}, {256, 0}, {0, 256},
                                       {1, 1}};
    static const int k_evol[12][2] = {{0, 0}, {0x1000, 0x1000}, {0x1001, 0}, {0, 0x1001}, {-1, 0}, {0, -1},
                                      {-0x1000, -0x1000}, {-0x1001, 0}, {0xfff, 1}, {0x2000, 0x2000},
                                      {0x10000, 0}, {0, 0}};
    static const int k_von[8][2] = {{0, 0}, {1, 0}, {0, 1}, {1, 1}, {2, 0}, {0, 2}, {-1, -1}, {1, 0}};
    static const uint32_t k_simple[12][2] = {{0u, 0u}, {0xffffu, 0u}, {0u, 0xdfffu}, {0u, 0x2000u}, {0u, 0xffffu},
                                             {0x10000u, 0u}, {0u, 0x10000u}, {0xffffffffu, 0u}, {0u, 0x12000u},
                                             {0x8000u, 0x8000u}, {0x00ffu, 0x1fffu}, {0u, 0u}};
    uint32_t w[SAS_REST_WORDS];
#define SAS_REST_GROUP(name)                                                                               \
    for (uint32_t i = 0; i < SAS_REST_WORDS; i++) w[i] = ok ? SAS_REST_NOT_CALLED : 0u;                    \
    if (ok) { probe_step(emulated, "sas-rest", "args-" name); (void)sas_rest_init(); }
    SAS_REST_GROUP("mode")
    if (ok) {
        w[0] = (uint32_t)__sceSasGetOutputmode(&s_sas_rest_core);
        w[1] = (uint32_t)__sceSasSetOutputmode(&s_sas_rest_core, (PspSasOutputModes)1);
        w[2] = (uint32_t)__sceSasGetOutputmode(&s_sas_rest_core);
        w[3] = (uint32_t)__sceSasSetOutputmode(&s_sas_rest_core, (PspSasOutputModes)2);
        w[4] = (uint32_t)__sceSasGetOutputmode(&s_sas_rest_core);
        w[5] = (uint32_t)__sceSasSetOutputmode(&s_sas_rest_core, (PspSasOutputModes)-1);
        w[6] = (uint32_t)__sceSasGetOutputmode(&s_sas_rest_core);
        w[7] = (uint32_t)__sceSasSetOutputmode(&s_sas_rest_core, (PspSasOutputModes)0);
        w[8] = (uint32_t)__sceSasGetOutputmode(&s_sas_rest_core);
        w[9] = (uint32_t)__sceSasGetPauseFlag(&s_sas_rest_core);
        w[10] = (uint32_t)__sceSasSetPause(&s_sas_rest_core, 0x80000001u, 1);
        w[11] = (uint32_t)__sceSasGetPauseFlag(&s_sas_rest_core);
        w[12] = (uint32_t)__sceSasSetPause(&s_sas_rest_core, 0u, 1);
        w[13] = (uint32_t)__sceSasSetPause(&s_sas_rest_core, 1u, 2);
        w[14] = (uint32_t)__sceSasSetPause(&s_sas_rest_core, 0xffffffffu, 0);
        w[15] = (uint32_t)__sceSasGetPauseFlag(&s_sas_rest_core);
    }
    sas_rest_record(emulated, "sas-rest-args-mode", ok, w, SAS_REST_WORDS);
    SAS_REST_GROUP("noise")   /* 8 values, then voices -1 and 32 */
    if (ok) {
        for (uint32_t i = 0; i < 8u; i++) w[i] = (uint32_t)__sceSasSetNoise(&s_sas_rest_core, 0, k_noise[i]);
        w[8] = (uint32_t)__sceSasSetNoise(&s_sas_rest_core, -1, 0);
        w[9] = (uint32_t)__sceSasSetNoise(&s_sas_rest_core, 32, 0);
        w[10] = (uint32_t)__sceSasSetNoise(&s_sas_rest_core, 32, 64);
    }
    sas_rest_record(emulated, "sas-rest-args-noise", ok, w, SAS_REST_WORDS);
    SAS_REST_GROUP("pitch")   /* 12 values, then voices -1 and 32, and a bad voice with a bad pitch */
    if (ok) {
        for (uint32_t i = 0; i < 12u; i++) w[i] = (uint32_t)__sceSasSetPitch(&s_sas_rest_core, 0, k_pitch[i]);
        w[12] = (uint32_t)__sceSasSetPitch(&s_sas_rest_core, -1, 0x1000);
        w[13] = (uint32_t)__sceSasSetPitch(&s_sas_rest_core, 32, 0x1000);
        w[14] = (uint32_t)__sceSasSetPitch(&s_sas_rest_core, 32, 0x4001);
    }
    sas_rest_record(emulated, "sas-rest-args-pitch", ok, w, SAS_REST_WORDS);
    SAS_REST_GROUP("simple")   /* 12 pairs, then voices -1 and 32 */
    if (ok) {
        for (uint32_t i = 0; i < 12u; i++)
            w[i] = (uint32_t)__sceSasSetSimpleADSR(&s_sas_rest_core, 0, k_simple[i][0], k_simple[i][1]);
        w[12] = (uint32_t)__sceSasSetSimpleADSR(&s_sas_rest_core, -1, 0u, 0u);
        w[13] = (uint32_t)__sceSasSetSimpleADSR(&s_sas_rest_core, 32, 0u, 0u);
    }
    sas_rest_record(emulated, "sas-rest-args-simple", ok, w, SAS_REST_WORDS);
    SAS_REST_GROUP("revvon")   /* 8 pairs of RevVON */
    if (ok) for (uint32_t i = 0; i < 8u; i++) w[i] = (uint32_t)__sceSasRevVON(&s_sas_rest_core, k_von[i][0], k_von[i][1]);
    sas_rest_record(emulated, "sas-rest-args-revvon", ok, w, SAS_REST_WORDS);
    SAS_REST_GROUP("revevol")   /* 12 pairs of RevEVOL */
    if (ok) for (uint32_t i = 0; i < 12u; i++) w[i] = (uint32_t)__sceSasRevEVOL(&s_sas_rest_core, k_evol[i][0], k_evol[i][1]);
    sas_rest_record(emulated, "sas-rest-args-revevol", ok, w, SAS_REST_WORDS);
    SAS_REST_GROUP("revparam")   /* 16 pairs of RevParam, no effect type set */
    if (ok) for (uint32_t i = 0; i < 16u; i++) w[i] = (uint32_t)__sceSasRevParam(&s_sas_rest_core, k_param[i][0], k_param[i][1]);
    sas_rest_record(emulated, "sas-rest-args-revparam", ok, w, SAS_REST_WORDS);
    SAS_REST_GROUP("revtype")   /* 14 values of RevType */
    if (ok) for (uint32_t i = 0; i < 14u; i++) w[i] = (uint32_t)__sceSasRevType(&s_sas_rest_core, (PspSasEffectTypes)k_type[i]);
    sas_rest_record(emulated, "sas-rest-args-revtype", ok, w, SAS_REST_WORDS);
#undef SAS_REST_GROUP
}

static void sas_rest_noise(int emulated, int ok, int value) {
    char stem[40], case_id[56];
    uint32_t w[SAS_REST_WORDS];
    for (uint32_t i = 0; i < SAS_REST_WORDS; i++) w[i] = 0u;
    for (uint32_t i = 0; i < 128u; i++) s_sas_rest_words[i] = 0u;
    (void)snprintf(stem, sizeof(stem), "sas-rest-noise-%02d", value);
    if (ok) {
        probe_step(emulated, "sas-rest", stem);
        w[0] = sas_rest_init();
        w[1] = (uint32_t)__sceSasSetVolume(&s_sas_rest_core, 0, 0x1000, 0x1000, 0, 0);
        w[2] = sas_rest_envelope();
        w[3] = (uint32_t)__sceSasSetNoise(&s_sas_rest_core, 0, value);
        w[4] = (uint32_t)__sceSasSetKeyOn(&s_sas_rest_core, 0);
        w[15] = 0xffffffffu;
        int high = -0x8000, low = 0x7fff, last = 0;
        uint32_t sum = 0u, steps = 0u, run = 1u;
        for (uint32_t g = 0; g < 66u; g++) {
            sas_rest_core(&w[7]);
            for (uint32_t f = 0; f < (uint32_t)SAS_REST_GRAIN; f++) {
                const int v = s_sas_rest_out[2u * f];
                if (v != 0 && w[15] == 0xffffffffu) w[15] = g * (uint32_t)SAS_REST_GRAIN + f;
                if (g == 1u) s_sas_rest_words[f / 2u] |= (uint32_t)(uint16_t)v << ((f & 1u) * 16u);
                if (g >= 2u) {
                    if (v > high) high = v;
                    if (v < low) low = v;
                    sum += (uint32_t)(v < 0 ? -v : v);
                    steps += (uint32_t)(v < last ? last - v : v - last);
                    if ((v < 0) != (last < 0)) w[11]++;
                    if (v == last) {
                        w[12]++;
                        if (++run > w[13]) w[13] = run;
                    } else {
                        run = 1u;
                    }
                }
                last = v;
            }
        }
        w[5] = (uint32_t)__sceSasGetEnvelopeHeight(&s_sas_rest_core, 0);
        w[6] = (uint32_t)__sceSasGetEndFlag(&s_sas_rest_core);
        w[8] = (uint32_t)high;
        w[9] = (uint32_t)low;
        w[10] = sum >> 8;
        w[14] = steps >> 8;
    }
    (void)snprintf(case_id, sizeof(case_id), "%s-calls", stem);
    sas_rest_record(emulated, case_id, ok, w, SAS_REST_WORDS);
    (void)snprintf(case_id, sizeof(case_id), "%s-s", stem);
    sas_rest_dump(emulated, case_id, ok, 128u);
}

/* Two grains into the words: every 8th left sample, two per word. */
static void sas_rest_window(uint32_t part, uint32_t *failed) {
    for (uint32_t g = 0; g < 2u; g++) {
        sas_rest_core(failed);
        for (uint32_t f = 0; f < (uint32_t)SAS_REST_GRAIN; f += 8u) {
            const uint32_t slot = part * 64u + g * 32u + f / 8u;
            s_sas_rest_words[slot / 2u] |= (uint32_t)(uint16_t)s_sas_rest_out[2u * f] << ((slot & 1u) * 16u);
        }
    }
}

typedef struct {
    const char *name;
    int first, second, third;
} SasRestPitch;
static const SasRestPitch k_sas_rest_pitch[] = {
    {"max", 0x4000, 0x1000, 0x4000},
    {"one", 1, 0x1000, 1},
    {"stop", 0x1000, 0, 0x1000},
    {"zero", 0, 0x1000, 0},
};

static void sas_rest_pitch(int emulated, int ok, const SasRestPitch *c) {
    char case_id[56];
    uint32_t w[SAS_REST_WORDS];
    for (uint32_t i = 0; i < SAS_REST_WORDS; i++) w[i] = 0u;
    for (uint32_t i = 0; i < 128u; i++) s_sas_rest_words[i] = 0u;
    if (ok) {
        (void)snprintf(case_id, sizeof(case_id), "pitch-%s", c->name);
        probe_step(emulated, "sas-rest", case_id);
        w[0] = sas_rest_init();
        w[1] = (uint32_t)__sceSasSetVoice(&s_sas_rest_core, 0, s_sas_rest_vag, (int)sizeof(s_sas_rest_vag), 1);
        w[2] = (uint32_t)__sceSasSetVolume(&s_sas_rest_core, 0, 0x1000, 0x1000, 0, 0);
        w[3] = sas_rest_envelope();
        w[4] = (uint32_t)__sceSasSetPitch(&s_sas_rest_core, 0, c->first);
        w[5] = (uint32_t)__sceSasSetKeyOn(&s_sas_rest_core, 0);
        sas_rest_window(0u, &w[10]);
        w[6] = (uint32_t)__sceSasSetPitch(&s_sas_rest_core, 0, c->second);
        sas_rest_window(1u, &w[10]);
        w[7] = (uint32_t)__sceSasSetPitch(&s_sas_rest_core, 0, c->third);
        sas_rest_window(2u, &w[10]);
        w[8] = (uint32_t)__sceSasGetEnvelopeHeight(&s_sas_rest_core, 0);
        w[9] = (uint32_t)__sceSasGetEndFlag(&s_sas_rest_core);
    }
    (void)snprintf(case_id, sizeof(case_id), "sas-rest-pitch-%s-calls", c->name);
    sas_rest_record(emulated, case_id, ok, w, SAS_REST_WORDS);
    (void)snprintf(case_id, sizeof(case_id), "sas-rest-pitch-%s-w", c->name);
    sas_rest_dump(emulated, case_id, ok, 96u);
}

/* Two grains, pause, two grains, resume, two grains. Words: init, SetVoice, SetVolume, the envelope, KeyOn,
   the pause, the pause flag, the height and the end flag after the paused grains, a KeyOn on the paused
   voice, the resume, the pause flag, the height and the end flag at the end, the first failing core
   answer. */
static void sas_rest_pause(int emulated, int ok) {
    uint32_t w[SAS_REST_WORDS];
    for (uint32_t i = 0; i < SAS_REST_WORDS; i++) w[i] = 0u;
    for (uint32_t i = 0; i < 128u; i++) s_sas_rest_words[i] = 0u;
    if (ok) {
        probe_step(emulated, "sas-rest", "pause");
        w[0] = sas_rest_init();
        w[1] = (uint32_t)__sceSasSetVoice(&s_sas_rest_core, 0, s_sas_rest_vag, (int)sizeof(s_sas_rest_vag), 1);
        w[2] = (uint32_t)__sceSasSetVolume(&s_sas_rest_core, 0, 0x1000, 0x1000, 0, 0);
        w[3] = sas_rest_envelope();
        w[4] = (uint32_t)__sceSasSetKeyOn(&s_sas_rest_core, 0);
        sas_rest_window(0u, &w[14]);
        w[5] = (uint32_t)__sceSasSetPause(&s_sas_rest_core, 1u, 1);
        w[6] = (uint32_t)__sceSasGetPauseFlag(&s_sas_rest_core);
        sas_rest_window(1u, &w[14]);
        w[7] = (uint32_t)__sceSasGetEnvelopeHeight(&s_sas_rest_core, 0);
        w[8] = (uint32_t)__sceSasGetEndFlag(&s_sas_rest_core);
        w[9] = (uint32_t)__sceSasSetKeyOn(&s_sas_rest_core, 0);
        w[10] = (uint32_t)__sceSasSetPause(&s_sas_rest_core, 1u, 0);
        w[11] = (uint32_t)__sceSasGetPauseFlag(&s_sas_rest_core);
        sas_rest_window(2u, &w[14]);
        w[12] = (uint32_t)__sceSasGetEnvelopeHeight(&s_sas_rest_core, 0);
        w[13] = (uint32_t)__sceSasGetEndFlag(&s_sas_rest_core);
    }
    sas_rest_record(emulated, "sas-rest-pause-calls", ok, w, SAS_REST_WORDS);
    sas_rest_dump(emulated, "sas-rest-pause-w", ok, 96u);
}

typedef struct {
    const char *name;
    int type;
} SasRestRev;
/* "off" and "again" have no effect: the first is the control, the last shows what an effect leaves behind. */
static const SasRestRev k_sas_rest_rev[] = {
    {"off", -1}, {"t0", 0}, {"t1", 1}, {"t2", 2}, {"t3", 3}, {"t4", 4}, {"t5", 5}, {"t6", 6}, {"t7", 7},
    {"t8", 8}, {"again", -1},
};

static void sas_rest_rev(int emulated, int ok, const SasRestRev *c) {
    char case_id[56];
    uint32_t w[SAS_REST_WORDS];
    for (uint32_t i = 0; i < SAS_REST_WORDS; i++) w[i] = 0u;
    for (uint32_t i = 0; i < 128u; i++) s_sas_rest_words[i] = 0u;
    if (ok) {
        (void)snprintf(case_id, sizeof(case_id), "rev-%s", c->name);
        probe_step(emulated, "sas-rest", case_id);
        w[0] = sas_rest_init();
        w[1] = (uint32_t)__sceSasSetVoice(&s_sas_rest_core, 0, s_sas_rest_click, (int)sizeof(s_sas_rest_click), 0);
        w[2] = (uint32_t)__sceSasSetVolume(&s_sas_rest_core, 0, 0x1000, 0x1000, 0x1000, 0x1000);
        w[3] = sas_rest_envelope();
        w[4] = (uint32_t)__sceSasRevType(&s_sas_rest_core, (PspSasEffectTypes)c->type);
        w[5] = (uint32_t)__sceSasRevParam(&s_sas_rest_core, 64, 64);
        w[6] = (uint32_t)__sceSasRevEVOL(&s_sas_rest_core, 0x1000, 0x1000);
        w[7] = (uint32_t)__sceSasRevVON(&s_sas_rest_core, 0, 1);
        w[8] = (uint32_t)__sceSasSetKeyOn(&s_sas_rest_core, 0);
        w[10] = 0xffffffffu;
        for (uint32_t g = 0; g < 32u; g++) {
            sas_rest_core(&w[9]);
            for (uint32_t part = 0; part < 4u; part++) {
                int most[2] = {0, 0};
                for (uint32_t f = part * 64u; f < (part + 1u) * 64u; f++) {
                    for (uint32_t side = 0; side < 2u; side++) {
                        const int v = s_sas_rest_out[2u * f + side];
                        const int m = most[side];
                        if ((v < 0 ? -v : v) > (m < 0 ? -m : m)) most[side] = v;
                        if (v != 0 && w[10] == 0xffffffffu) w[10] = g * (uint32_t)SAS_REST_GRAIN + f;
                    }
                }
                s_sas_rest_words[g * 4u + part] = (uint32_t)(uint16_t)most[0] | (uint32_t)(uint16_t)most[1] << 16;
            }
        }
    }
    (void)snprintf(case_id, sizeof(case_id), "sas-rest-rev-%s-calls", c->name);
    sas_rest_record(emulated, case_id, ok, w, SAS_REST_WORDS);
    (void)snprintf(case_id, sizeof(case_id), "sas-rest-rev-%s-p", c->name);
    sas_rest_dump(emulated, case_id, ok, 128u);
}

static void run_sas_rest(int emulated) {
    static const int k_noise[] = {0, 1, 8, 16, 24, 32, 40, 48, 56, 63};
    /* Filter 0, shift 4: a nibble n gives n << 8. Block b holds ((b % 15) - 7) << 8, as in sas-mix; the whole
       sound loops. The click is one sample of 0x7000 (shift 0) and silence. */
    for (uint32_t b = 0; b < SAS_REST_BLOCKS; b++) {
        unsigned char *block = s_sas_rest_vag + b * 16u;
        const unsigned nibble = (unsigned)((int)(b % 15u) - 7) & 0xfu;
        block[0] = 0x04;
        block[1] = b == 0u ? 0x06 : (b + 1u == SAS_REST_BLOCKS ? 0x03 : 0x00);
        for (int i = 2; i < 16; i++) block[i] = (unsigned char)(nibble | (nibble << 4));
    }
    s_sas_rest_click[2] = 0x07;
    uint32_t load[4] = {0u, 0u, 0u, 0u};
    probe_step(emulated, "sas-rest", "load-avcodec");
    load[0] = (uint32_t)sceUtilityLoadAvModule(PSP_AV_MODULE_AVCODEC);
    probe_step(emulated, "sas-rest", "load-sascore");
    load[1] = (uint32_t)sceUtilityLoadAvModule(PSP_AV_MODULE_SASCORE);
    const int sascore_ok = load[1] == 0u;
    if (sascore_ok) {
        probe_step(emulated, "sas-rest", "init");
        load[2] = sas_rest_init();
        load[3] = (uint32_t)__sceSasGetGrain(&s_sas_rest_core);
    }
    sas_rest_record(emulated, "sas-rest-load", 1, load, 4u);
    sas_rest_args(emulated, sascore_ok);
    for (uint32_t i = 0; i < sizeof(k_noise) / sizeof(k_noise[0]); i++) sas_rest_noise(emulated, sascore_ok, k_noise[i]);
    sas_rest_pause(emulated, sascore_ok);
    for (uint32_t i = 0; i < sizeof(k_sas_rest_pitch) / sizeof(k_sas_rest_pitch[0]); i++)
        sas_rest_pitch(emulated, sascore_ok, &k_sas_rest_pitch[i]);
    for (uint32_t i = 0; i < sizeof(k_sas_rest_rev) / sizeof(k_sas_rest_rev[0]); i++)
        sas_rest_rev(emulated, sascore_ok, &k_sas_rest_rev[i]);
    const uint32_t done[1] = {s_sas_rest_records};
    /* PASS: the run completed. It is not a correctness verdict. */
    sas_rest_record(emulated, "sas-rest-done", sascore_ok, done, 1u);
    /* Unload what this case loaded, newest first, as sas-key does. No SAS call follows. */
    if (sascore_ok) {
        probe_step(emulated, "sas-rest", "unload-sascore");
        (void)sceUtilityUnloadAvModule(PSP_AV_MODULE_SASCORE);
    }
    if (load[0] == 0u) {
        probe_step(emulated, "sas-rest", "unload-avcodec");
        (void)sceUtilityUnloadAvModule(PSP_AV_MODULE_AVCODEC);
    }
    probe_step(emulated, "sas-rest", "park");
    probe_teardown(emulated);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_AT3_CALLS || PSP_ORACLE_CASE == PSP_ORACLE_CASE_AT3_STARTS || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_AT3_REFUSALS
#include <psputility_avmodules.h>
#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_AT3_CALLS
/* #6094: the sceAtrac calls Hot Shots Tennis makes, on tracks built in RAM: plain ATRAC3 (format 0x0270, two
   channels, 44100 Hz, 304-byte frames) with synthetic non-silent sound units, as at3-synth-sweep has them,
   and an smpl chunk where a cell loops. Nothing is compared on the console: status PASS means the calls ran
   and were recorded, SKIP the same shape when the library does not load. Every output pointer is a valid
   one; an output word a call leaves alone keeps 0x5a5a5a5a, and a call a cell does not make reads
   0xfffffffe. No game data.

   Records (test_id PSP-AT3-004), the fixed sequence parse_golden registers for at3-calls, 16 words each but
   the 2-word load record (AVCODEC and ATRAC3PLUS load):
   - at3-calls-ids: sceAtracGetAtracID(0), (0x1002), (-1), five times (0x1001), five times (0x1000); then,
     after all ids are released, ReleaseAtracID of the first again, of -1 and of 6.
   - at3-calls-unset: an id without data; see a3c_unset. at3-calls-badid: ids -1 and 6; see a3c_badid.
   - at3-calls-setdata: sceAtracSetData on a new id each; see a3c_setdata.
   - at3-calls-<cell>-open: the id, SetData, SetLoopNum, then the state words 3 to 14 of a decode record, and
     the bytes given to SetData. at3-calls-<cell>-d<nn>: sceAtracDecodeData, the samples, the end flag, the
     remaining frames; GetStreamDataInfo, the write offset in the buffer, the writable bytes, the read offset
     in the file; GetNextSample and its value; GetNextDecodePosition and its value; GetLoopStatus, the loops
     left and the status; an FNV-1a hash of the samples. A cell stops two calls after its end.
     whole   all of the track in memory, no loop in the file;
     s-all   a buffer of 8 frames, all writable bytes added after each decode;
     s-part  the same, one frame added once at most one frame remains;
     s-dry   the same, nothing added until a decode fails;
     loop0, loop1, loop2, loopn   all in memory, a loop in the file, SetLoopNum 0, 1, 2 and -1;
     s-loop  a buffer of 8 frames, a loop in the file, SetLoopNum 1.
   - at3-calls-over: AddStreamData with other counts than asked for; see a3c_over.
   - at3-calls-reinit<n>: sceAtracReinit(out0, out1), its answer, the ids 0x1000 and then 0x1001 it leaves room
     for, the error that ends each, and Reinit with one id in use. These cells come last.
   - at3-calls-done (out0: the record count before it). */
#define A3C_TEST_ID "PSP-AT3-004"
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_AT3_STARTS
/* #5634, #5685: which samples of a track the library returns, first and after a loop or a seek, for each shape of
   the fact chunk: 4 bytes (the sample count alone), 8 (one offset) and 12 (two), and without one. The tracks are
   built in RAM like at3-calls' own; frame n's sound differs from every other's. The reference is one play of 14
   frames behind two silent ones, so that every sample the decoder makes from frame 0's first on is in it, and the
   samples a call returns are looked up there. Their place is counted from frame 0's first output sample: 1093 is
   sample 69 of frame 1. No game data; status SKIP means the library does not answer.

   Records (test_id PSP-AT3-005), the fixed sequence parse_golden registers for at3-starts:
   - at3-starts-load: the two module loads and sceAtracGetAtracID(0x1001). In the menu the loads are refused and
     the calls reach the library the system menu keeps loaded.
   - at3-starts-ref: SetData, the decodes, the sample pairs, the first with sound, the last answer and end flag, a hash.
   - at3-starts-<cell>-open: SetData, SetLoopNum, ResetPlayPosition; GetSoundSample and its three words; the
     remaining frames, the next samples, the next decode position; GetStreamDataInfo's write offset in the buffer,
     writable bytes and read offset in the file; the loops left and the loop status; the bytes given to SetData.
   - at3-starts-<cell>-d<nn>: sceAtracDecodeData, the samples, the end flag, the remaining frames; the next samples
     and decode position; the loops left and the status; write offset, writable bytes, read offset; the place of the
     call's first sample, looked up by its first 32 pairs and by its last 32 (0x80000000: not found, or in more
     than one place); how many pairs differ from the reference there, and by how much at most; a hash.
     Cells: w- a whole track, k- the same after ResetPlayPosition to sample 3000, l- a loop in a whole track,
     s- a buffer of 8 frames with a loop that ends at the last sample, p- the same questions for ATRAC3plus with
     silent frames, where only the counts tell; SKIP where its module does not load. A cell stops two calls after
     its end or an error.
   - at3-starts-fit-<shape>: the fact chunk's bytes and offsets, the greatest sample count SetData takes for that
     many frames, and its answers there, one sample more and at one sample.
   - at3-starts-done (out0: the record count before it). */
#define A3C_TEST_ID "PSP-AT3-005"
#define A3S_CASE "at3-starts"
#else
/* #5930, #5634, #5685: ATRAC3 tracks that are not quite right, built and looked up as at3-starts does it: a first
   piece that ends inside the header, a RIFF or data size that is wrong, a frame without sound units, a track that
   a refused sceAtracSetData meets on its id, a loop count set late, and a streamed track whose loop ends before
   its last sample, which needs a second buffer. No game data; status SKIP means the library does not answer.

   Records (test_id PSP-AT3-006), the fixed sequence parse_golden registers for at3-refusals:
   - at3-refusals-load and -ref: as in at3-starts.
   - at3-refusals-piece-<bytes>: the bytes given of a track of 14 frames with a header of 144 bytes (its data
     chunk's header begins at 136); the answers of sceAtracSetData, SetDataAndGetID, SetHalfwayBuffer and
     SetHalfwayBufferAndGetID, the last two with a buffer for the whole track (an id counts as 0); after a
     SetHalfwayBuffer that worked GetStreamDataInfo's write offset, writable bytes and read offset. The rest of the
     track stands in the buffer behind the piece, so a library that reads on finds a whole header.
   - at3-refusals-kept: a track and one decode; SetData on the same id with one sample too many; the seven state
     words of a decode record; one more decode: its answer, samples, end flag, remaining frames and place.
   - at3-refusals-<cell>-open and -d<nn>: as in at3-starts; ResetPlayPosition is not called.
   - at3-refusals-<cell>-second, only for the cells that set one: sceAtracIsSecondBufferNeeded; GetSecondBufferInfo
     and its two words; a decode without the buffer and its samples; SetSecondBuffer with a byte less than three
     frames and with three; IsSecondBufferNeeded and GetSecondBufferInfo again; GetStreamDataInfo's three words.
   - at3-refusals-<cell>-after: sceAtracGetInternalErrorInfo and its word; the late SetLoopNum; for a whole track
     ResetPlayPosition to sample 4096 and one decode: its answer, samples, end flag and remaining frames; how many
     sample pairs of a 2048-pair buffer a decode changed behind the ones it returned: in the first call, in the
     last one that returned samples, and at most; the place of the one decode after ResetPlayPosition.
     Cells, all but r-riff-s and t- a whole track of 10 frames:
     r- the RIFF size: one frame and three frames too small, without the data, 1, one frame too large, and one
        frame too small for a streamed track; the data size: one frame too large, with a sample count that needs
        the frame and one that does not;
     t- a buffer of 8 frames, the loop ends in the track's middle: with the second buffer; with frames 1 to 3 in it,
        so that the place tells what is played from it; no loop to go and no second buffer; SetLoopNum 0 and then
        1 after five decodes;
     e- SetLoopNum 1 after the end;
     b- a frame without sound units (z: all bytes 0, i: only the units' first byte): none, frame 0 with offsets
        1024, 955, 954 and 500, frame 1, frame 3. These come last.
   - at3-refusals-done (out0: the record count before it). */
#define A3C_TEST_ID "PSP-AT3-006"
#define A3S_CASE "at3-refusals"
#endif
#define A3C_FRAME 304u
#define A3C_PLUS_FRAME 280u
#define A3C_MAX_FRAMES 24u
#define A3C_HEADER_MAX 192u
#define A3C_BUFFER_FRAMES 8u
#define A3C_NOT_CALLED 0xfffffffeu
#define A3C_UNTOUCHED 0x5a5a5a5au
#define A3C_IDS 8
#define A3C_NO_FACT 0xffffffffu
#define A3C_SILENT 0xffffffffu

/* PSPSDK's libpspatrac3.a has no stub for sceAtracReinit, so this case links one complete sceAtrac3plus import
   block of its own, as run_mpeg_ycbcr does for sceMpeg. Library name and version word match libpspatrac3.a;
   the NIDs are the ones src/rt/nid_names.h names. */
#define A3C_STUB(nid, name)                                                   \
    ".set push\n\t.set noreorder\n\t"                                         \
    ".section .sceStub.text, \"ax\", @progbits\n\t"                          \
    ".globl " #name "\n\t.type " #name ", @function\n\t"                     \
    ".ent " #name ", 0\n" #name ":\n\t"                                      \
    ".word __stub_module_a3c_sceAtrac3plus\n\t.word " #nid "\n\t"          \
    ".end " #name "\n\t.size " #name ", .-" #name "\n\t"                     \
    ".section .rodata.sceNid, \"a\"\n\t"                                     \
    ".word " #nid "\n\t.set pop\n\t"
__asm__(
    ".set push\n\t"
    ".section .rodata.sceResident, \"a\"\n\t"
    ".word 0\n"
    "__stub_modulestr_a3c_sceAtrac3plus:\n\t"
    ".asciz \"sceAtrac3plus\"\n\t"
    ".align 2\n\t"
    ".section .lib.stub, \"a\", @progbits\n\t"
    ".global __stub_module_a3c_sceAtrac3plus\n"
    "__stub_module_a3c_sceAtrac3plus:\n\t"
    ".word __stub_modulestr_a3c_sceAtrac3plus\n\t"
    ".word 0x00090000\n\t"
    ".word 0x5\n\t"
    ".word __executable_start\n\t"
    ".word __executable_start\n\t"
    ".set pop\n\t"
    A3C_STUB(0x0E2A73AB, sceAtracSetData)
#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_AT3_REFUSALS
    A3C_STUB(0x0FAE370E, sceAtracSetHalfwayBufferAndGetID)
    A3C_STUB(0x3F6E26B5, sceAtracSetHalfwayBuffer)
    A3C_STUB(0x7A20E7AF, sceAtracSetDataAndGetID)
    A3C_STUB(0x83BF7AFD, sceAtracSetSecondBuffer)
    A3C_STUB(0x83E85EA0, sceAtracGetSecondBufferInfo)
    A3C_STUB(0xE88F759B, sceAtracGetInternalErrorInfo)
    A3C_STUB(0xECA32A99, sceAtracIsSecondBufferNeeded)
#endif
#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_AT3_CALLS
    A3C_STUB(0x132F1ECA, sceAtracReinit)
#else
    A3C_STUB(0x644E5607, sceAtracResetPlayPosition)
    A3C_STUB(0xA2BBA8BE, sceAtracGetSoundSample)
#endif
    A3C_STUB(0x36FAABFB, sceAtracGetNextSample)
    A3C_STUB(0x5D268707, sceAtracGetStreamDataInfo)
    A3C_STUB(0x61EB33F5, sceAtracReleaseAtracID)
    A3C_STUB(0x6A8C3CD5, sceAtracDecodeData)
    A3C_STUB(0x780F88D1, sceAtracGetAtracID)
    A3C_STUB(0x7DB31251, sceAtracAddStreamData)
    A3C_STUB(0x868120B5, sceAtracSetLoopNum)
    A3C_STUB(0x9AE849A7, sceAtracGetRemainFrame)
    A3C_STUB(0xE23E3A35, sceAtracGetNextDecodePosition)
    A3C_STUB(0xFAA4F89B, sceAtracGetLoopStatus)
    ".text\n");
int sceAtracSetData(int id, void *data, uint32_t bytes);
#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_AT3_CALLS
int sceAtracReinit(int at3, int at3plus);
#else
int sceAtracResetPlayPosition(int id, uint32_t sample, uint32_t first, uint32_t second);
int sceAtracGetSoundSample(int id, uint32_t *end, uint32_t *loop_start, uint32_t *loop_end);
#endif
#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_AT3_REFUSALS
int sceAtracSetHalfwayBufferAndGetID(void *data, uint32_t bytes, uint32_t buffer_bytes);
int sceAtracSetHalfwayBuffer(int id, void *data, uint32_t bytes, uint32_t buffer_bytes);
int sceAtracSetDataAndGetID(void *data, uint32_t bytes);
int sceAtracSetSecondBuffer(int id, void *data, uint32_t bytes);
int sceAtracGetSecondBufferInfo(int id, uint32_t *position, uint32_t *bytes);
int sceAtracGetInternalErrorInfo(int id, uint32_t *error);
int sceAtracIsSecondBufferNeeded(int id);
#endif
int sceAtracGetNextSample(int id, uint32_t *samples);
int sceAtracGetStreamDataInfo(int id, uint32_t *write, uint32_t *writable, uint32_t *read_offset);
int sceAtracReleaseAtracID(int id);
int sceAtracDecodeData(int id, void *pcm, uint32_t *samples, uint32_t *end, uint32_t *remain);
int sceAtracGetAtracID(uint32_t codec);
int sceAtracAddStreamData(int id, uint32_t bytes);
int sceAtracSetLoopNum(int id, int loops);
int sceAtracGetRemainFrame(int id, uint32_t *remain);
int sceAtracGetNextDecodePosition(int id, uint32_t *position);
int sceAtracGetLoopStatus(int id, uint32_t *loops, uint32_t *status);

static unsigned char s_a3c_track[A3C_HEADER_MAX + A3C_MAX_FRAMES * A3C_FRAME] __attribute__((aligned(64)));
static unsigned char s_a3c_buffer[A3C_HEADER_MAX + A3C_MAX_FRAMES * A3C_FRAME] __attribute__((aligned(64)));
static short s_a3c_pcm[2 * 2048] __attribute__((aligned(64)));

static uint32_t s_a3c_records;
/* One record: up to 16 words. */
static void a3c_record(int emulated, const char *case_id, int ok, const uint32_t *out, uint32_t count) {
    char line[640];
    int used = snprintf(line, sizeof(line),
                        "NAKAGAWA_PSP_TEST schema=1 test_id=" A3C_TEST_ID " case_id=%s status=%s result=0x00000000",
                        case_id, ok ? "PASS" : "SKIP");
    for (uint32_t i = 0; i < count && used > 0 && used < (int)sizeof(line) - 24; i++) {
        used += snprintf(line + used, sizeof(line) - (size_t)used, " out%u=0x%08x",
                         (unsigned int)i, (unsigned int)out[i]);
    }
    if (used <= 0 || used >= (int)sizeof(line) - 2) return;
    line[used++] = '\n';
    line[used] = '\0';
    s_a3c_records++;
    probe_emit_durable(emulated, line, (size_t)used);
}

static void a3c_put(unsigned char *p, uint32_t v, uint32_t bytes) {
    for (uint32_t i = 0; i < bytes; i++) p[i] = (unsigned char)(v >> (8u * i));
}

static void a3c_bits(unsigned char *unit, uint32_t *bit, uint32_t value, uint32_t width) {
    for (uint32_t i = 0; i < width; i++, (*bit)++)
        if ((value >> (width - 1u - i)) & 1u) unit[*bit >> 3] |= (unsigned char)(0x80u >> (*bit & 7u));
}

/* One channel's sound unit: at3_synth_unit's bits (run_at3_synth_sweep), so the same project-made signal. */
static void a3c_unit(unsigned char *unit, uint32_t tag) {
    int m[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    const int amp = (int)(12u + tag % 19u);
    uint32_t bit = 0u;
    if (tag != A3C_SILENT) {
        m[tag % 8u] = ((tag / 8u) & 1u) ? -amp : amp;
        m[(tag % 8u) ^ 4u] = 6;
    }
    a3c_bits(unit, &bit, 0x28u, 6u);
    a3c_bits(unit, &bit, 0u, 15u);
    a3c_bits(unit, &bit, 1u, 1u);
    a3c_bits(unit, &bit, 7u, 3u);
    a3c_bits(unit, &bit, 51u, 6u);
    for (uint32_t i = 0; i < 8u; i++) a3c_bits(unit, &bit, (uint32_t)m[i] & 0x3fu, 6u);
}

/* A track to build: `silent` frames without sound, then `frames`. fact: the fact chunk's bytes (4: the sample count
   alone; 8 and 12: one and two offsets), A3C_NO_FACT for none. loop_end 0 leaves the smpl chunk out. */
typedef struct {
    uint32_t codec, frames, silent, fact, offset, offset2, samples, loop_start, loop_end;
} A3cTrack;

/* Builds the track. Returns its bytes. *header: where the frames start. An ATRAC3plus frame here is the block list's
   terminator alone, which has no sound. */
static uint32_t a3c_track(const A3cTrack *t, uint32_t *header) {
    static const unsigned char plus_tail[20] = {0xbf, 0xaa, 0x23, 0xe9, 0x58, 0xcb, 0x71, 0x44, 0xa1, 0x19, 0xff, 0xfa,
                                                0x01, 0xe4, 0xce, 0x62, 0x01, 0x00, 0x28, 0x22};
    const int plus = t->codec == 0x1000u;
    const uint32_t frames = t->silent + t->frames, frame = plus ? A3C_PLUS_FRAME : A3C_FRAME;
    unsigned char *h = s_a3c_track;
    uint32_t at = plus ? 72u : 52u;
    memset(s_a3c_track, 0, sizeof(s_a3c_track));
    memcpy(h, "RIFF", 4);
    memcpy(h + 8, "WAVEfmt ", 8);
    a3c_put(h + 16, at - 20u, 4u);
    a3c_put(h + 20, plus ? 0xfffeu : 0x0270u, 2u);
    a3c_put(h + 22, 2u, 2u);
    a3c_put(h + 24, 44100u, 4u);
    a3c_put(h + 28, plus ? 6029u : 13230u, 4u);
    a3c_put(h + 32, frame, 2u);
    a3c_put(h + 36, plus ? 34u : 14u, 2u);
    if (plus) {
        a3c_put(h + 38, 2048u, 2u);
        a3c_put(h + 40, 3u, 4u);
        memcpy(h + 44, plus_tail, sizeof(plus_tail));
    } else {
        a3c_put(h + 38, 1u, 2u);
        a3c_put(h + 40, 4096u, 4u);
        a3c_put(h + 48, 1u, 2u);
    }
    if (t->fact != A3C_NO_FACT) {
        memcpy(h + at, "fact", 4);
        a3c_put(h + at + 4u, t->fact, 4u);
        a3c_put(h + at + 8u, t->samples, 4u);
        if (t->fact >= 8u) a3c_put(h + at + 12u, t->offset, 4u);
        if (t->fact >= 12u) a3c_put(h + at + 16u, t->offset2, 4u);
        at += 8u + t->fact;
    }
    if (t->loop_end != 0u) {
        memcpy(h + at, "smpl", 4);
        a3c_put(h + at + 4u, 60u, 4u);
        a3c_put(h + at + 8u + 12u, 60u, 4u);
        a3c_put(h + at + 8u + 28u, 1u, 4u);
        a3c_put(h + at + 8u + 44u, t->loop_start, 4u);
        a3c_put(h + at + 8u + 48u, t->loop_end, 4u);
        at += 68u;
    }
    memcpy(h + at, "data", 4);
    a3c_put(h + at + 4u, frames * frame, 4u);
    at += 8u;
    a3c_put(h + 4, at + frames * frame - 8u, 4u);
    for (uint32_t f = 0; f < frames; f++) {
        unsigned char *unit = h + at + f * frame;
        const uint32_t tag = f < t->silent ? A3C_SILENT : 3u * (f - t->silent);
        if (plus) {
            unit[0] = 0x60u;
            continue;
        }
        a3c_unit(unit, tag == A3C_SILENT ? tag : tag + 1u);
        a3c_unit(unit + A3C_FRAME / 2u, tag == A3C_SILENT ? tag : tag + 2u);
    }
    *header = at;
    return at + frames * frame;
}

static void a3c_fill(uint32_t *w, uint32_t value) {
    for (uint32_t i = 0; i < 16u; i++) w[i] = value;
}

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_AT3_CALLS
static uint32_t a3c_build(uint32_t frames, uint32_t samples, uint32_t delay, uint32_t loop_start, uint32_t loop_end,
                          uint32_t *header) {
    const A3cTrack t = {0x1001u, frames, 0u, 8u, delay, 0u, samples, loop_start, loop_end};
    return a3c_track(&t, header);
}

/* Words 3 to 14 of a decode record: the state after the call. */
static void a3c_state(int id, uint32_t *w) {
    uint32_t write = A3C_UNTOUCHED;
    for (uint32_t i = 3; i < 15u; i++) w[i] = A3C_UNTOUCHED;
    w[4] = (uint32_t)sceAtracGetStreamDataInfo(id, &write, &w[6], &w[7]);
    w[5] = write == A3C_UNTOUCHED ? write : write - (uint32_t)(uintptr_t)s_a3c_buffer;
    w[8] = (uint32_t)sceAtracGetNextSample(id, &w[9]);
    w[10] = (uint32_t)sceAtracGetNextDecodePosition(id, &w[11]);
    w[12] = (uint32_t)sceAtracGetLoopStatus(id, &w[13], &w[14]);
}

static void a3c_decode(int id, uint32_t *w) {
    uint32_t samples = A3C_UNTOUCHED, end = A3C_UNTOUCHED, remain = A3C_UNTOUCHED;
    memset(s_a3c_pcm, 0, sizeof(s_a3c_pcm));
    const uint32_t rc = (uint32_t)sceAtracDecodeData(id, s_a3c_pcm, &samples, &end, &remain);
    a3c_state(id, w);
    w[0] = rc;
    w[1] = samples;
    w[2] = end;
    w[3] = remain;
    w[15] = 2166136261u;
    for (uint32_t i = 0; samples <= 2048u && i < samples * 2u; i++) {
        const uint32_t v = (uint32_t)(uint16_t)s_a3c_pcm[i];
        w[15] = (w[15] ^ (v & 0xffu)) * 16777619u;
        w[15] = (w[15] ^ (v >> 8)) * 16777619u;
    }
}

/* Gives the library `bytes` more of the track, from the offset it asks for to the place it names. */
static uint32_t a3c_add(int id, const uint32_t *w, uint32_t bytes, uint32_t track_bytes) {
    if (w[7] >= track_bytes || w[5] >= sizeof(s_a3c_buffer)) return A3C_NOT_CALLED;
    if (bytes > track_bytes - w[7]) bytes = track_bytes - w[7];
    if (bytes > sizeof(s_a3c_buffer) - w[5]) bytes = sizeof(s_a3c_buffer) - w[5];
    memcpy(s_a3c_buffer + w[5], s_a3c_track + w[7], bytes);
    sceKernelDcacheWritebackInvalidateAll();
    return (uint32_t)sceAtracAddStreamData(id, bytes);
}

static void a3c_ids(int emulated, int ok) {
    uint32_t w[16];
    a3c_fill(w, 0u);
    if (ok) {
        probe_step(emulated, "at3-calls", "ids");
        w[0] = (uint32_t)sceAtracGetAtracID(0u);
        w[1] = (uint32_t)sceAtracGetAtracID(0x1002u);
        w[2] = (uint32_t)sceAtracGetAtracID(0xffffffffu);
        for (uint32_t i = 0; i < 5u; i++) w[3u + i] = (uint32_t)sceAtracGetAtracID(0x1001u);
        for (uint32_t i = 0; i < 5u; i++) w[8u + i] = (uint32_t)sceAtracGetAtracID(0x1000u);
        for (uint32_t i = 0; i < 13u; i++)
            if ((int)w[i] >= 0) (void)sceAtracReleaseAtracID((int)w[i]);
        w[13] = (int)w[3] >= 0 ? (uint32_t)sceAtracReleaseAtracID((int)w[3]) : A3C_NOT_CALLED;
        w[14] = (uint32_t)sceAtracReleaseAtracID(-1);
        w[15] = (uint32_t)sceAtracReleaseAtracID(6);
    }
    a3c_record(emulated, "at3-calls-ids", ok, w, 16u);
}

/* The id; GetRemainFrame and its word, GetNextSample and its word, GetStreamDataInfo and its writable bytes,
   AddStreamData(0) and (304), SetLoopNum(0) and (1), GetNextDecodePosition, GetLoopStatus, DecodeData and its
   samples, ReleaseAtracID. */
static void a3c_unset(int emulated, int ok) {
    uint32_t w[16], x = 0u, y = 0u;
    a3c_fill(w, ok ? A3C_UNTOUCHED : 0u);
    if (ok) {
        probe_step(emulated, "at3-calls", "unset");
        const int id = sceAtracGetAtracID(0x1001u);
        w[0] = (uint32_t)id;
        if (id >= 0) {
            w[1] = (uint32_t)sceAtracGetRemainFrame(id, &w[2]);
            w[3] = (uint32_t)sceAtracGetNextSample(id, &w[4]);
            w[5] = (uint32_t)sceAtracGetStreamDataInfo(id, &x, &w[6], &y);
            w[7] = (uint32_t)sceAtracAddStreamData(id, 0u);
            w[8] = (uint32_t)sceAtracAddStreamData(id, A3C_FRAME);
            w[9] = (uint32_t)sceAtracSetLoopNum(id, 0);
            w[10] = (uint32_t)sceAtracSetLoopNum(id, 1);
            w[11] = (uint32_t)sceAtracGetNextDecodePosition(id, &x);
            w[12] = (uint32_t)sceAtracGetLoopStatus(id, &x, &y);
            w[13] = (uint32_t)sceAtracDecodeData(id, s_a3c_pcm, &w[14], &x, &y);
            w[15] = (uint32_t)sceAtracReleaseAtracID(id);
        }
    }
    a3c_record(emulated, "at3-calls-unset", ok, w, 16u);
}

/* For id -1 and then 6: GetRemainFrame, GetNextSample, GetStreamDataInfo, AddStreamData(0), SetLoopNum(0),
   SetData, GetNextDecodePosition, DecodeData. */
static void a3c_badid(int emulated, int ok) {
    uint32_t w[16], x = 0u, y = 0u, z = 0u, header = 0u;
    a3c_fill(w, 0u);
    if (ok) {
        const uint32_t bytes = a3c_build(6u, 4096u, 1024u, 0u, 0u, &header);
        probe_step(emulated, "at3-calls", "badid");
        for (uint32_t i = 0; i < 2u; i++) {
            const int id = i ? 6 : -1;
            w[i * 8u] = (uint32_t)sceAtracGetRemainFrame(id, &x);
            w[i * 8u + 1u] = (uint32_t)sceAtracGetNextSample(id, &x);
            w[i * 8u + 2u] = (uint32_t)sceAtracGetStreamDataInfo(id, &x, &y, &z);
            w[i * 8u + 3u] = (uint32_t)sceAtracAddStreamData(id, 0u);
            w[i * 8u + 4u] = (uint32_t)sceAtracSetLoopNum(id, 0);
            w[i * 8u + 5u] = (uint32_t)sceAtracSetData(id, s_a3c_track, bytes);
            w[i * 8u + 6u] = (uint32_t)sceAtracGetNextDecodePosition(id, &x);
            w[i * 8u + 7u] = (uint32_t)sceAtracDecodeData(id, s_a3c_pcm, &x, &y, &z);
        }
    }
    a3c_record(emulated, "at3-calls-badid", ok, w, 16u);
}

/* SetData on a new ATRAC3 id: 0, 16, 76 (the header), 76 + 303, 76 + 304, 76 + 608, 76 + 912 bytes of the
   track, all of it, and 1024 bytes of zeros; all of it on an ATRAC3plus id; then on one
   id SetData, a decode, SetData again, GetNextDecodePosition and its word, ReleaseAtracID. */
static void a3c_setdata(int emulated, int ok) {
    uint32_t w[16], header = 0u;
    a3c_fill(w, ok ? A3C_NOT_CALLED : 0u);
    if (ok) {
        const uint32_t bytes = a3c_build(8u, 6000u, 1024u, 0u, 0u, &header);
        const uint32_t sizes[8] = {0u, 16u, header, header + 303u, header + 304u, header + 608u, header + 912u, bytes};
        memset(s_a3c_buffer, 0, sizeof(s_a3c_buffer));
        sceKernelDcacheWritebackInvalidateAll();
        for (uint32_t i = 0; i < 10u; i++) {
            char step[24];
            (void)snprintf(step, sizeof(step), "setdata%u", (unsigned int)i);
            probe_step(emulated, "at3-calls", step);
            const int id = sceAtracGetAtracID(i == 9u ? 0x1000u : 0x1001u);
            if (id < 0) continue;
            w[i] = (uint32_t)sceAtracSetData(id, i == 8u ? s_a3c_buffer : s_a3c_track,
                                             i < 8u ? sizes[i] : i == 8u ? 1024u : bytes);
            (void)sceAtracReleaseAtracID(id);
        }
        probe_step(emulated, "at3-calls", "setdata-twice");
        const int id = sceAtracGetAtracID(0x1001u);
        if (id >= 0) {
            uint32_t d[16];
            w[10] = (uint32_t)sceAtracSetData(id, s_a3c_track, bytes);
            a3c_decode(id, d);
            w[11] = d[0];
            w[12] = (uint32_t)sceAtracSetData(id, s_a3c_track, bytes);
            w[14] = A3C_UNTOUCHED;
            w[13] = (uint32_t)sceAtracGetNextDecodePosition(id, &w[14]);
            w[15] = (uint32_t)sceAtracReleaseAtracID(id);
        }
    }
    a3c_record(emulated, "at3-calls-setdata", ok, w, 16u);
}

enum { A3C_WHOLE, A3C_ALL, A3C_PART, A3C_DRY };
typedef struct {
    const char *name;
    int feed;
    uint32_t frames, samples, delay, loop_start, loop_end;
    int loops;            /* SetLoopNum's argument; not called without a loop in the file */
    uint32_t decodes;
} A3cPlay;
static const A3cPlay k_a3c_plays[] = {
    {"whole", A3C_WHOLE, 6u, 4096u, 1024u, 0u, 0u, 0, 9u},
    {"s-all", A3C_ALL, 24u, 22000u, 1024u, 0u, 0u, 0, 28u},
    {"s-part", A3C_PART, 24u, 22000u, 1024u, 0u, 0u, 0, 28u},
    {"s-dry", A3C_DRY, 24u, 22000u, 1024u, 0u, 0u, 0, 32u},
    {"loop0", A3C_WHOLE, 10u, 8000u, 1024u, 3072u, 7167u, 0, 12u},
    {"loop1", A3C_WHOLE, 10u, 8000u, 1024u, 3072u, 7167u, 1, 16u},
    {"loop2", A3C_WHOLE, 10u, 8000u, 1024u, 3072u, 7167u, 2, 20u},
    {"loopn", A3C_WHOLE, 10u, 8000u, 1024u, 3072u, 7167u, -1, 16u},
    {"s-loop", A3C_ALL, 24u, 22000u, 1024u, 5120u, 20479u, 1, 42u},
};
#define A3C_PLAYS (sizeof(k_a3c_plays) / sizeof(k_a3c_plays[0]))

static void a3c_play(int emulated, int ok, const A3cPlay *c) {
    char case_id[40];
    uint32_t w[16], header = 0u, bytes = 0u;
    int id = -1, usable = 0, past = 0;
    a3c_fill(w, ok ? A3C_NOT_CALLED : 0u);
    if (ok) {
        bytes = a3c_build(c->frames, c->samples, c->delay, c->loop_start, c->loop_end, &header);
        const uint32_t given = c->feed == A3C_WHOLE ? bytes : header + A3C_BUFFER_FRAMES * A3C_FRAME;
        memset(s_a3c_buffer, 0, sizeof(s_a3c_buffer));
        memcpy(s_a3c_buffer, s_a3c_track, given);
        sceKernelDcacheWritebackInvalidateAll();
        probe_step(emulated, "at3-calls", c->name);
        id = sceAtracGetAtracID(0x1001u);
        if (id >= 0) {
            const uint32_t rc = (uint32_t)sceAtracSetData(id, s_a3c_buffer, given);
            const uint32_t loop_rc = c->loop_end != 0u || c->feed == A3C_WHOLE
                                         ? (uint32_t)sceAtracSetLoopNum(id, c->loops) : A3C_NOT_CALLED;
            usable = (int)rc >= 0;
            a3c_state(id, w);
            (void)sceAtracGetRemainFrame(id, &w[3]);
            w[1] = rc;
            w[2] = loop_rc;
        }
        w[0] = (uint32_t)id;
        w[15] = given;
    }
    (void)snprintf(case_id, sizeof(case_id), "at3-calls-%s-open", c->name);
    a3c_record(emulated, case_id, ok, w, 16u);
    for (uint32_t n = 0; n < c->decodes; n++) {
        a3c_fill(w, ok ? A3C_NOT_CALLED : 0u);
        if (usable && past < 3) {
            (void)snprintf(case_id, sizeof(case_id), "%s-d%02u", c->name, (unsigned int)n);
            probe_step(emulated, "at3-calls", case_id);
            a3c_decode(id, w);
            const int dry = w[0] != 0u;
            if (past != 0 || (w[0] == 0u && w[2] == 1u) || (dry && c->feed != A3C_DRY)) past++;
            if (w[4] == 0u && w[6] != 0u && past == 0) {
                if (c->feed == A3C_ALL || (c->feed == A3C_DRY && dry)) (void)a3c_add(id, w, w[6], bytes);
                if (c->feed == A3C_PART && w[3] <= 1u) (void)a3c_add(id, w, w[6] < A3C_FRAME ? w[6] : A3C_FRAME, bytes);
            }
        }
        (void)snprintf(case_id, sizeof(case_id), "at3-calls-%s-d%02u", c->name, (unsigned int)n);
        a3c_record(emulated, case_id, ok, w, 16u);
    }
    if (id >= 0) (void)sceAtracReleaseAtracID(id);
}

/* A buffer of 8 frames with the whole buffer given; words: SetData, AddStreamData(0) and (304) while it is full,
   three decodes, the writable bytes; AddStreamData of one byte more, the writable bytes; of 0; of 1 byte, the
   writable bytes; of the rest, the writable bytes; the next decode, its remaining frames; the release. */
static void a3c_over(int emulated, int ok) {
    uint32_t w[16], d[16], header = 0u;
    a3c_fill(w, ok ? A3C_NOT_CALLED : 0u);
    if (ok) {
        const uint32_t bytes = a3c_build(24u, 22000u, 1024u, 0u, 0u, &header);
        const uint32_t given = header + A3C_BUFFER_FRAMES * A3C_FRAME;
        memset(s_a3c_buffer, 0, sizeof(s_a3c_buffer));
        memcpy(s_a3c_buffer, s_a3c_track, given);
        sceKernelDcacheWritebackInvalidateAll();
        probe_step(emulated, "at3-calls", "over");
        const int id = sceAtracGetAtracID(0x1001u);
        if (id >= 0) {
            w[0] = (uint32_t)sceAtracSetData(id, s_a3c_buffer, given);
            if ((int)w[0] >= 0) {
                w[1] = (uint32_t)sceAtracAddStreamData(id, 0u);
                w[2] = (uint32_t)sceAtracAddStreamData(id, A3C_FRAME);
                w[3] = 0u;
                for (uint32_t i = 0; i < 3u; i++) {
                    a3c_decode(id, d);
                    if (d[0] != 0u && w[3] == 0u) w[3] = d[0];
                }
                w[4] = d[6];
                w[5] = (uint32_t)sceAtracAddStreamData(id, d[6] + 1u);
                a3c_state(id, d);
                w[6] = d[6];
                w[7] = (uint32_t)sceAtracAddStreamData(id, 0u);
                w[8] = a3c_add(id, d, 1u, bytes);
                a3c_state(id, d);
                w[9] = d[6];
                w[10] = a3c_add(id, d, d[6], bytes);
                a3c_state(id, d);
                w[11] = d[6];
                a3c_decode(id, d);
                w[12] = d[0];
                w[13] = d[3];
                w[14] = d[15];
            }
            w[15] = (uint32_t)sceAtracReleaseAtracID(id);
        }
    }
    a3c_record(emulated, "at3-calls-over", ok, w, 16u);
}

static const int k_a3c_reinit[][2] = {{1, 1}, {6, 0}, {0, 3}, {4, 1}, {8, 0}, {0, 0}, {-1, 1}, {2, 2}};
#define A3C_REINITS (sizeof(k_a3c_reinit) / sizeof(k_a3c_reinit[0]))

/* The last pair is the library's default. */
static void a3c_reinit(int emulated, int ok, uint32_t n) {
    char case_id[32];
    uint32_t w[16];
    int ids[2 * A3C_IDS];
    uint32_t held = 0u;
    a3c_fill(w, ok ? A3C_NOT_CALLED : 0u);
    (void)snprintf(case_id, sizeof(case_id), "reinit%u", (unsigned int)n);
    if (ok) {
        probe_step(emulated, "at3-calls", case_id);
        w[0] = (uint32_t)k_a3c_reinit[n][0];
        w[1] = (uint32_t)k_a3c_reinit[n][1];
        w[2] = (uint32_t)sceAtracReinit(k_a3c_reinit[n][0], k_a3c_reinit[n][1]);
        for (uint32_t codec = 0; codec < 2u; codec++) {
            w[3u + 2u * codec] = 0u;
            for (uint32_t i = 0; i < (uint32_t)A3C_IDS; i++) {
                const int id = sceAtracGetAtracID(0x1000u + codec);
                if (id < 0) {
                    w[4u + 2u * codec] = (uint32_t)id;
                    break;
                }
                ids[held++] = id;
                w[3u + 2u * codec]++;
            }
        }
        if (held != 0u) w[7] = (uint32_t)sceAtracReinit(1, 1);
        w[8] = 0u;
        for (uint32_t i = 0; i < held; i++) {
            const uint32_t rc = (uint32_t)sceAtracReleaseAtracID(ids[i]);
            if (rc != 0u && w[8] == 0u) w[8] = rc;
        }
    }
    (void)snprintf(case_id, sizeof(case_id), "at3-calls-reinit%u", (unsigned int)n);
    a3c_record(emulated, case_id, ok, w, 16u);
}

static void run_at3_calls(int emulated) {
    uint32_t load[2];
    probe_step(emulated, "at3-calls", "load-avcodec");
    load[0] = (uint32_t)sceUtilityLoadAvModule(PSP_AV_MODULE_AVCODEC);
    probe_step(emulated, "at3-calls", "load-atrac3plus");
    load[1] = (uint32_t)sceUtilityLoadAvModule(PSP_AV_MODULE_ATRAC3PLUS);
    const int ok = load[1] == 0u;
    a3c_record(emulated, "at3-calls-load", 1, load, 2u);
    a3c_ids(emulated, ok);
    a3c_unset(emulated, ok);
    a3c_badid(emulated, ok);
    a3c_setdata(emulated, ok);
    for (uint32_t i = 0; i < A3C_PLAYS; i++) a3c_play(emulated, ok, &k_a3c_plays[i]);
    a3c_over(emulated, ok);
    for (uint32_t i = 0; i < A3C_REINITS; i++) a3c_reinit(emulated, ok, i);
    const uint32_t done[1] = {s_a3c_records};
    /* PASS: the run completed. It is not a correctness verdict. */
    a3c_record(emulated, "at3-calls-done", ok, done, 1u);
    if (ok) {
        probe_step(emulated, "at3-calls", "unload-atrac3plus");
        (void)sceUtilityUnloadAvModule(PSP_AV_MODULE_ATRAC3PLUS);
    }
    if (load[0] == 0u) {
        probe_step(emulated, "at3-calls", "unload-avcodec");
        (void)sceUtilityUnloadAvModule(PSP_AV_MODULE_AVCODEC);
    }
    probe_step(emulated, "at3-calls", "park");
    probe_teardown(emulated);
}
#else
#define A3S_SPF 1024u
#define A3S_REF_FRAMES 14u
/* The reference starts at file sample 1093 of its track, 955 pairs before frame 0's first. */
#define A3S_LEAD 955u
#define A3S_REF_PAIRS (A3S_REF_FRAMES * A3S_SPF + A3S_LEAD)
#define A3S_MATCH 32u
#define A3S_NOWHERE 0x80000000u

static short s_a3s_ref[2u * A3S_REF_PAIRS] __attribute__((aligned(64)));
static uint32_t s_a3s_pairs;

static uint32_t a3s_hash(const short *pcm, uint32_t pairs) {
    uint32_t hash = 2166136261u;
    for (uint32_t i = 0; i < pairs * 2u; i++) {
        const uint32_t v = (uint32_t)(uint16_t)pcm[i];
        hash = (hash ^ (v & 0xffu)) * 16777619u;
        hash = (hash ^ (v >> 8)) * 16777619u;
    }
    return hash;
}

/* The one place of `n` pairs in the reference, A3S_NOWHERE for none or more than one. */
static uint32_t a3s_find(const short *pcm, uint32_t n) {
    uint32_t at = A3S_NOWHERE;
    for (uint32_t i = 0; n != 0u && i + n <= s_a3s_pairs; i++) {
        if (memcmp(&s_a3s_ref[2u * i], pcm, n * 2u * sizeof(short)) != 0) continue;
        if (at != A3S_NOWHERE) return A3S_NOWHERE;
        at = i - A3S_LEAD;
    }
    return at;
}

static void a3s_reference(int emulated, int ok) {
    const A3cTrack t = {0x1001u, A3S_REF_FRAMES, 2u, 8u, 1024u, 0u, A3S_REF_PAIRS, 0u, 0u};
    uint32_t w[7] = {0u, 0u, 0u, 0u, 0u, 0u, 0u}, header = 0u;
    if (ok) {
        const uint32_t bytes = a3c_track(&t, &header);
        sceKernelDcacheWritebackInvalidateAll();
        probe_step(emulated, A3S_CASE, "ref");
        const int id = sceAtracGetAtracID(0x1001u);
        w[0] = id >= 0 ? (uint32_t)sceAtracSetData(id, s_a3c_track, bytes) : (uint32_t)id;
        while (w[0] == 0u && w[4] == 0u && w[5] == 0u && w[1] < A3S_REF_FRAMES + 4u) {
            uint32_t samples = 0u, remain = 0u;
            w[4] = (uint32_t)sceAtracDecodeData(id, s_a3c_pcm, &samples, &w[5], &remain);
            w[1]++;
            if (w[4] != 0u || samples > A3S_REF_PAIRS - s_a3s_pairs) break;
            memcpy(&s_a3s_ref[2u * s_a3s_pairs], s_a3c_pcm, samples * 2u * sizeof(short));
            s_a3s_pairs += samples;
        }
        w[2] = s_a3s_pairs;
        while (w[3] < s_a3s_pairs * 2u && s_a3s_ref[w[3]] == 0) w[3]++;
        w[3] /= 2u;
        w[6] = a3s_hash(s_a3s_ref, s_a3s_pairs);
        if (id >= 0) (void)sceAtracReleaseAtracID(id);
    }
    a3c_record(emulated, A3S_CASE "-ref", ok, w, 7u);
}

/* The state words of both records: remaining frames are the caller's; from w[0] on the next samples, the next decode
   position, the loops left and their status, the write offset, the writable bytes and the read offset. */
static void a3s_state(int id, uint32_t *w) {
    uint32_t write = A3C_UNTOUCHED;
    for (uint32_t i = 0; i < 7u; i++) w[i] = A3C_UNTOUCHED;
    (void)sceAtracGetNextSample(id, &w[0]);
    (void)sceAtracGetNextDecodePosition(id, &w[1]);
    (void)sceAtracGetLoopStatus(id, &w[2], &w[3]);
    (void)sceAtracGetStreamDataInfo(id, &write, &w[5], &w[6]);
    w[4] = write == A3C_UNTOUCHED ? write : write - (uint32_t)(uintptr_t)s_a3c_buffer;
}

static void a3s_decode(int id, uint32_t *w) {
    uint32_t samples = A3C_UNTOUCHED, end = A3C_UNTOUCHED, remain = A3C_UNTOUCHED;
    memset(s_a3c_pcm, 0, sizeof(s_a3c_pcm));
    w[0] = (uint32_t)sceAtracDecodeData(id, s_a3c_pcm, &samples, &end, &remain);
    w[1] = samples;
    w[2] = end;
    w[3] = remain;
    a3s_state(id, &w[4]);
    const uint32_t pairs = samples <= 2048u ? samples : 0u, n = pairs < A3S_MATCH ? pairs : A3S_MATCH;
    w[11] = a3s_find(s_a3c_pcm, n);
    w[12] = a3s_find(&s_a3c_pcm[2u * (pairs - n)], n);
    if (w[12] != A3S_NOWHERE) w[12] -= pairs - n;
    w[13] = w[14] = 0u;
    for (uint32_t i = 0; i < pairs; i++) {
        const uint32_t at = w[12] + A3S_LEAD + i;
        uint32_t differs = w[12] == A3S_NOWHERE || at >= s_a3s_pairs;
        for (uint32_t c = 0; c < 2u && !(w[12] == A3S_NOWHERE || at >= s_a3s_pairs); c++) {
            const int d = (int)s_a3c_pcm[2u * i + c] - (int)s_a3s_ref[2u * at + c];
            const uint32_t size = (uint32_t)(d < 0 ? -d : d);
            if (size != 0u) differs = 1u;
            if (size > w[14]) w[14] = size;
        }
        w[13] += differs;
    }
    w[15] = a3s_hash(s_a3c_pcm, pairs);
}

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_AT3_STARTS
typedef struct {
    const char *name;
    A3cTrack track;
    uint32_t buffer;      /* frames given to SetData; 0: the whole track */
    int loops;            /* SetLoopNum's argument; not called without a loop in the file */
    uint32_t seek;        /* ResetPlayPosition's sample; 0: not called */
    uint32_t decodes;
} A3sPlay;
static const A3sPlay k_a3s_plays[] = {
    {"w-f8-1024", {0x1001u, 10u, 0u, 8u, 1024u, 0u, 6000u, 0u, 0u}, 0u, 0, 0u, 8u},
    {"w-f8-0", {0x1001u, 10u, 0u, 8u, 0u, 0u, 6000u, 0u, 0u}, 0u, 0, 0u, 8u},
    {"w-f4", {0x1001u, 10u, 0u, 4u, 0u, 0u, 6000u, 0u, 0u}, 0u, 0, 0u, 8u},
    {"w-f12-1024-1208", {0x1001u, 10u, 0u, 12u, 1024u, 1208u, 6000u, 0u, 0u}, 0u, 0, 0u, 8u},
    {"w-f12-1208-1024", {0x1001u, 10u, 0u, 12u, 1208u, 1024u, 6000u, 0u, 0u}, 0u, 0, 0u, 8u},
    {"w-f12-1024-1024", {0x1001u, 10u, 0u, 12u, 1024u, 1024u, 6000u, 0u, 0u}, 0u, 0, 0u, 8u},
    {"w-f12-1024-2500", {0x1001u, 10u, 0u, 12u, 1024u, 2500u, 6000u, 0u, 0u}, 0u, 0, 0u, 8u},
    {"w-f12-2500-1024", {0x1001u, 10u, 0u, 12u, 2500u, 1024u, 6000u, 0u, 0u}, 0u, 0, 0u, 8u},
    {"w-f12-0-1208", {0x1001u, 10u, 0u, 12u, 0u, 1208u, 6000u, 0u, 0u}, 0u, 0, 0u, 8u},
    {"w-f12-1024-0", {0x1001u, 10u, 0u, 12u, 1024u, 0u, 6000u, 0u, 0u}, 0u, 0, 0u, 8u},
    {"w-f12-500-1024", {0x1001u, 10u, 0u, 12u, 500u, 1024u, 6000u, 0u, 0u}, 0u, 0, 0u, 8u},
    {"w-f12-1024-500", {0x1001u, 10u, 0u, 12u, 1024u, 500u, 6000u, 0u, 0u}, 0u, 0, 0u, 8u},
    {"w-f16-1024-1208", {0x1001u, 10u, 0u, 16u, 1024u, 1208u, 6000u, 0u, 0u}, 0u, 0, 0u, 8u},
    {"w-f8-500", {0x1001u, 10u, 0u, 8u, 500u, 0u, 6000u, 0u, 0u}, 0u, 0, 0u, 8u},
    {"w-none", {0x1001u, 10u, 0u, A3C_NO_FACT, 0u, 0u, 6000u, 0u, 0u}, 0u, 0, 0u, 8u},
    {"k-f8-1024", {0x1001u, 10u, 0u, 8u, 1024u, 0u, 6000u, 0u, 0u}, 0u, 0, 3000u, 2u},
    {"k-f4", {0x1001u, 10u, 0u, 4u, 0u, 0u, 6000u, 0u, 0u}, 0u, 0, 3000u, 2u},
    {"k-f12-1024-1208", {0x1001u, 10u, 0u, 12u, 1024u, 1208u, 6000u, 0u, 0u}, 0u, 0, 3000u, 2u},
    {"k-f8-500", {0x1001u, 10u, 0u, 8u, 500u, 0u, 6000u, 0u, 0u}, 0u, 0, 3000u, 2u},
    {"l-f8-1024", {0x1001u, 10u, 0u, 8u, 1024u, 0u, 8000u, 3072u, 7167u}, 0u, 1, 0u, 15u},
    {"l-f8-0", {0x1001u, 10u, 0u, 8u, 0u, 0u, 8000u, 3072u, 7167u}, 0u, 1, 0u, 15u},
    {"l-f4", {0x1001u, 10u, 0u, 4u, 0u, 0u, 8000u, 3072u, 7167u}, 0u, 1, 0u, 15u},
    {"l-f12-1024-1208", {0x1001u, 10u, 0u, 12u, 1024u, 1208u, 8000u, 3072u, 7167u}, 0u, 1, 0u, 15u},
    {"l-f12-1208-1024", {0x1001u, 10u, 0u, 12u, 1208u, 1024u, 8000u, 3072u, 7167u}, 0u, 1, 0u, 15u},
    {"s-f8-1024", {0x1001u, 14u, 0u, 8u, 1024u, 0u, 12000u, 5120u, 13023u}, 8u, 1, 0u, 23u},
    {"s-f4-0", {0x1001u, 14u, 0u, 4u, 0u, 0u, 12000u, 5120u, 11999u}, 8u, 1, 0u, 23u},
    {"s-f4-1024", {0x1001u, 14u, 0u, 4u, 0u, 0u, 12000u, 5120u, 13023u}, 8u, 1, 0u, 23u},
    {"s-f12-1024", {0x1001u, 14u, 0u, 12u, 1024u, 1208u, 12000u, 5120u, 13023u}, 8u, 1, 0u, 23u},
    {"s-f12-1208", {0x1001u, 14u, 0u, 12u, 1024u, 1208u, 12000u, 5120u, 13207u}, 8u, 1, 0u, 23u},
    {"p-f8-2048", {0x1000u, 8u, 0u, 8u, 2048u, 0u, 9000u, 0u, 0u}, 0u, 0, 0u, 7u},
    {"p-f4", {0x1000u, 8u, 0u, 4u, 0u, 0u, 9000u, 0u, 0u}, 0u, 0, 0u, 7u},
    {"p-f12-2048-2232", {0x1000u, 8u, 0u, 12u, 2048u, 2232u, 9000u, 0u, 0u}, 0u, 0, 0u, 7u},
    {"p-f12-2232-2048", {0x1000u, 8u, 0u, 12u, 2232u, 2048u, 9000u, 0u, 0u}, 0u, 0, 0u, 7u},
    {"p-l-f8-2048", {0x1000u, 8u, 0u, 8u, 2048u, 0u, 11000u, 5000u, 10999u}, 0u, 1, 0u, 12u},
    {"p-l-f4", {0x1000u, 8u, 0u, 4u, 0u, 0u, 11000u, 5000u, 10999u}, 0u, 1, 0u, 12u},
    {"p-l-f12-2048-2232", {0x1000u, 8u, 0u, 12u, 2048u, 2232u, 11000u, 5000u, 10999u}, 0u, 1, 0u, 12u},
};
#define A3S_PLAYS (sizeof(k_a3s_plays) / sizeof(k_a3s_plays[0]))

static void a3s_play(int emulated, int ok, const A3sPlay *c) {
    char case_id[48];
    uint32_t w[16], header = 0u, bytes = 0u;
    int id = -1, usable = 0, past = 0;
    a3c_fill(w, ok ? A3C_NOT_CALLED : 0u);
    if (ok) {
        const uint32_t frame = c->track.codec == 0x1000u ? A3C_PLUS_FRAME : A3C_FRAME;
        bytes = a3c_track(&c->track, &header);
        const uint32_t given = c->buffer ? header + c->buffer * frame : bytes;
        memset(s_a3c_buffer, 0, sizeof(s_a3c_buffer));
        memcpy(s_a3c_buffer, s_a3c_track, given);
        sceKernelDcacheWritebackInvalidateAll();
        probe_step(emulated, "at3-starts", c->name);
        id = sceAtracGetAtracID(c->track.codec);
        w[0] = (uint32_t)id;
        if (id >= 0) {
            w[0] = (uint32_t)sceAtracSetData(id, s_a3c_buffer, given);
            usable = (int)w[0] >= 0;
            if (c->track.loop_end != 0u) w[1] = (uint32_t)sceAtracSetLoopNum(id, c->loops);
            if (c->seek != 0u && usable) w[2] = (uint32_t)sceAtracResetPlayPosition(id, c->seek, 0u, 0u);
            w[4] = w[5] = w[6] = w[7] = A3C_UNTOUCHED;
            w[3] = (uint32_t)sceAtracGetSoundSample(id, &w[4], &w[5], &w[6]);
            (void)sceAtracGetRemainFrame(id, &w[7]);
            a3s_state(id, &w[8]);
        }
        w[15] = given;
    }
    (void)snprintf(case_id, sizeof(case_id), "at3-starts-%s-open", c->name);
    a3c_record(emulated, case_id, ok, w, 16u);
    for (uint32_t n = 0; n < c->decodes; n++) {
        a3c_fill(w, ok ? A3C_NOT_CALLED : 0u);
        if (usable && past < 3) {
            a3s_decode(id, w);
            if (past != 0 || w[0] != 0u || w[2] == 1u) past++;
            if (past == 0 && w[9] != 0u && w[9] <= sizeof(s_a3c_buffer) && w[8] <= sizeof(s_a3c_buffer) - w[9] &&
                w[10] < bytes && w[9] <= bytes - w[10]) {
                memcpy(s_a3c_buffer + w[8], s_a3c_track + w[10], w[9]);
                sceKernelDcacheWritebackInvalidateAll();
                (void)sceAtracAddStreamData(id, w[9]);
            }
        }
        (void)snprintf(case_id, sizeof(case_id), "at3-starts-%s-d%02u", c->name, (unsigned int)n);
        a3c_record(emulated, case_id, ok, w, 16u);
    }
    if (id >= 0) (void)sceAtracReleaseAtracID(id);
}

typedef struct {
    const char *name;
    uint32_t codec, fact, offset, offset2;
} A3sFit;
static const A3sFit k_a3s_fits[] = {
    {"f8-1024", 0x1001u, 8u, 1024u, 0u}, {"f8-0", 0x1001u, 8u, 0u, 0u}, {"f4", 0x1001u, 4u, 0u, 0u},
    {"f12-1024-1208", 0x1001u, 12u, 1024u, 1208u}, {"f12-1208-1024", 0x1001u, 12u, 1208u, 1024u},
    {"f12-1024-2500", 0x1001u, 12u, 1024u, 2500u}, {"f12-2500-1024", 0x1001u, 12u, 2500u, 1024u},
    {"f12-0-1208", 0x1001u, 12u, 0u, 1208u}, {"f12-1024-0", 0x1001u, 12u, 1024u, 0u},
    {"p-f8-2048", 0x1000u, 8u, 2048u, 0u}, {"p-f4", 0x1000u, 4u, 0u, 0u},
    {"p-f12-2048-2232", 0x1000u, 12u, 2048u, 2232u}, {"p-f12-2232-2048", 0x1000u, 12u, 2232u, 2048u},
};
#define A3S_FITS (sizeof(k_a3s_fits) / sizeof(k_a3s_fits[0]))

static uint32_t a3s_set(const A3sFit *c, uint32_t samples) {
    const A3cTrack t = {c->codec, 8u, 0u, c->fact, c->offset, c->offset2, samples, 0u, 0u};
    uint32_t header = 0u;
    const uint32_t bytes = a3c_track(&t, &header);
    sceKernelDcacheWritebackInvalidateAll();
    const int id = sceAtracGetAtracID(c->codec);
    if (id < 0) return (uint32_t)id;
    const uint32_t rc = (uint32_t)sceAtracSetData(id, s_a3c_track, bytes);
    (void)sceAtracReleaseAtracID(id);
    return rc;
}

static void a3s_fit(int emulated, int ok, const A3sFit *c) {
    char case_id[48];
    uint32_t w[7] = {c->fact, c->offset, c->offset2, 0u, 0u, 0u, 0u};
    if (ok) {
        uint32_t taken = 1u, refused = 8u * (c->codec == 0x1000u ? 2048u : 1024u) + 1u;
        probe_step(emulated, "at3-starts", c->name);
        w[6] = a3s_set(c, 1u);
        while (w[6] == 0u && refused - taken > 1u) {
            const uint32_t middle = taken + (refused - taken) / 2u;
            if (a3s_set(c, middle) == 0u) taken = middle; else refused = middle;
        }
        w[3] = taken;
        w[4] = a3s_set(c, taken);
        w[5] = a3s_set(c, refused);
    }
    (void)snprintf(case_id, sizeof(case_id), "at3-starts-fit-%s", c->name);
    a3c_record(emulated, case_id, ok, w, 7u);
}

static void run_at3_starts(int emulated) {
    uint32_t load[3];
    probe_step(emulated, "at3-starts", "load-avcodec");
    load[0] = (uint32_t)sceUtilityLoadAvModule(PSP_AV_MODULE_AVCODEC);
    probe_step(emulated, "at3-starts", "load-atrac3plus");
    load[1] = (uint32_t)sceUtilityLoadAvModule(PSP_AV_MODULE_ATRAC3PLUS);
    const int id = sceAtracGetAtracID(0x1001u);
    if (id >= 0) (void)sceAtracReleaseAtracID(id);
    load[2] = (uint32_t)id;
    const int ok = id >= 0, plus = ok && load[1] == 0u;
    a3c_record(emulated, "at3-starts-load", 1, load, 3u);
    a3s_reference(emulated, ok);
    for (uint32_t i = 0; i < A3S_PLAYS; i++)
        a3s_play(emulated, k_a3s_plays[i].track.codec == 0x1000u ? plus : ok, &k_a3s_plays[i]);
    for (uint32_t i = 0; i < A3S_FITS; i++) a3s_fit(emulated, k_a3s_fits[i].codec == 0x1000u ? plus : ok, &k_a3s_fits[i]);
    const uint32_t done[1] = {s_a3c_records};
    /* PASS: the run completed. It is not a correctness verdict. */
    a3c_record(emulated, "at3-starts-done", ok, done, 1u);
    if (load[1] == 0u) {
        probe_step(emulated, "at3-starts", "unload-atrac3plus");
        (void)sceUtilityUnloadAvModule(PSP_AV_MODULE_ATRAC3PLUS);
    }
    if (load[0] == 0u) {
        probe_step(emulated, "at3-starts", "unload-avcodec");
        (void)sceUtilityUnloadAvModule(PSP_AV_MODULE_AVCODEC);
    }
    probe_step(emulated, "at3-starts", "park");
    probe_teardown(emulated);
}
#else
#define A3R_RIFF_ONE 1        /* A3rPlay.riff: the RIFF size is 1 */
#define A3R_NO_CHANGE 9
#define A3R_AT_END 0xffu
#define A3R_SECOND_BYTES (3u * A3C_FRAME)
static unsigned char s_a3r_second[A3R_SECOND_BYTES] __attribute__((aligned(64)));

enum { A3R_NO_SECOND, A3R_SECOND, A3R_SECOND_MARKED };
typedef struct {
    const char *name;
    A3cTrack track;
    uint32_t buffer;      /* frames given to SetData; 0: the whole track */
    int loops;            /* SetLoopNum's argument; not called without a loop in the file */
    int riff, data;       /* bytes added to the RIFF size and to the data chunk's size */
    int broken;           /* the frame without sound units, -1 for none */
    uint32_t broken_bytes;   /* zeroed at the start of each of its two units */
    uint32_t second;
    int change;           /* a second SetLoopNum, A3R_NO_CHANGE for none, after `after` decodes or at the end */
    uint32_t after;
    uint32_t decodes;
} A3rPlay;
#define A3R_WHOLE(offset, samples) {0x1001u, 10u, 0u, 8u, offset, 0u, samples, 0u, 0u}
#define A3R_LOOPS {0x1001u, 14u, 0u, 8u, 1024u, 0u, 12000u, 5120u, 9215u}
#define A3R_GOOD -1, 0u
#define A3R_ONCE A3R_NO_SECOND, A3R_NO_CHANGE, 0u
static const A3rPlay k_a3r_plays[] = {
    {"r-riff-f1", A3R_WHOLE(1400u, 8771u), 0u, 0, -304, 0, A3R_GOOD, A3R_ONCE, 12u},
    {"r-riff-f3", A3R_WHOLE(1400u, 8771u), 0u, 0, -912, 0, A3R_GOOD, A3R_ONCE, 12u},
    {"r-riff-head", A3R_WHOLE(1400u, 8771u), 0u, 0, -3040, 0, A3R_GOOD, A3R_ONCE, 12u},
    {"r-riff-1", A3R_WHOLE(1400u, 8771u), 0u, 0, A3R_RIFF_ONE, 0, A3R_GOOD, A3R_ONCE, 12u},
    {"r-riff-more", A3R_WHOLE(1400u, 8771u), 0u, 0, 304, 0, A3R_GOOD, A3R_ONCE, 12u},
    {"r-riff-s", {0x1001u, 14u, 0u, 8u, 1400u, 0u, 12867u, 0u, 0u}, 8u, 0, -304, 0, A3R_GOOD, A3R_ONCE, 17u},
    {"r-data-f1", A3R_WHOLE(1400u, 9795u), 0u, 0, 0, 304, A3R_GOOD, A3R_ONCE, 13u},
    {"r-data-f1-short", A3R_WHOLE(1400u, 8771u), 0u, 0, 0, 304, A3R_GOOD, A3R_ONCE, 12u},
    {"t-loop", A3R_LOOPS, 8u, 1, 0, 0, A3R_GOOD, A3R_SECOND, A3R_NO_CHANGE, 0u, 20u},
    {"t-marked", A3R_LOOPS, 8u, 1, 0, 0, A3R_GOOD, A3R_SECOND_MARKED, A3R_NO_CHANGE, 0u, 20u},
    {"t-none", A3R_LOOPS, 8u, 0, 0, 0, A3R_GOOD, A3R_ONCE, 16u},
    {"t-lower", A3R_LOOPS, 8u, 1, 0, 0, A3R_GOOD, A3R_SECOND, 0, 5u, 20u},
    {"t-raise", A3R_LOOPS, 8u, 0, 0, 0, A3R_GOOD, A3R_SECOND, 1, 5u, 20u},
    {"e-loop", {0x1001u, 10u, 0u, 8u, 1024u, 0u, 8000u, 3072u, 7167u}, 0u, 0, 0, 0, A3R_GOOD,
     A3R_NO_SECOND, 1, A3R_AT_END, 22u},
    {"b-none", A3R_WHOLE(1024u, 6000u), 0u, 0, 0, 0, A3R_GOOD, A3R_ONCE, 9u},
    {"b-i0-1024", A3R_WHOLE(1024u, 6000u), 0u, 0, 0, 0, 0, 1u, A3R_ONCE, 9u},
    {"b-z0-1024", A3R_WHOLE(1024u, 6000u), 0u, 0, 0, 0, 0, A3C_FRAME / 2u, A3R_ONCE, 9u},
    {"b-z0-955", A3R_WHOLE(955u, 6000u), 0u, 0, 0, 0, 0, A3C_FRAME / 2u, A3R_ONCE, 9u},
    {"b-z0-954", A3R_WHOLE(954u, 6000u), 0u, 0, 0, 0, 0, A3C_FRAME / 2u, A3R_ONCE, 9u},
    {"b-z0-500", A3R_WHOLE(500u, 6000u), 0u, 0, 0, 0, 0, A3C_FRAME / 2u, A3R_ONCE, 9u},
    {"b-i0-500", A3R_WHOLE(500u, 6000u), 0u, 0, 0, 0, 0, 1u, A3R_ONCE, 9u},
    {"b-z1-1024", A3R_WHOLE(1024u, 6000u), 0u, 0, 0, 0, 1, A3C_FRAME / 2u, A3R_ONCE, 9u},
    {"b-z3-1024", A3R_WHOLE(1024u, 6000u), 0u, 0, 0, 0, 3, A3C_FRAME / 2u, A3R_ONCE, 9u},
    {"b-i3-1024", A3R_WHOLE(1024u, 6000u), 0u, 0, 0, 0, 3, 1u, A3R_ONCE, 9u},
};
#define A3R_PLAYS (sizeof(k_a3r_plays) / sizeof(k_a3r_plays[0]))
static const uint16_t k_a3r_pieces[] = {8, 12, 20, 43, 44, 51, 52, 60, 68, 76, 100, 135, 136, 143, 144, 145, 447, 448,
                                        1055, 1056};
#define A3R_PIECES (sizeof(k_a3r_pieces) / sizeof(k_a3r_pieces[0]))

/* 0 for an id, which is given back; otherwise the error. */
static uint32_t a3r_id(int id) {
    if (id < 0) return (uint32_t)id;
    (void)sceAtracReleaseAtracID(id);
    return 0u;
}

static void a3r_piece(int emulated, int ok, uint32_t size) {
    static const A3cTrack t = {0x1001u, 14u, 0u, 8u, 1024u, 0u, 12000u, 5120u, 13023u};
    char case_id[48];
    uint32_t w[16], header = 0u;
    a3c_fill(w, ok ? A3C_NOT_CALLED : 0u);
    w[0] = size;
    (void)snprintf(case_id, sizeof(case_id), "piece-%u", (unsigned int)size);
    if (ok) {
        const uint32_t bytes = a3c_track(&t, &header);
        probe_step(emulated, A3S_CASE, case_id);
        memcpy(s_a3c_buffer, s_a3c_track, sizeof(s_a3c_buffer));
        sceKernelDcacheWritebackInvalidateAll();
        int id = sceAtracGetAtracID(0x1001u);
        w[1] = (uint32_t)sceAtracSetData(id, s_a3c_buffer, size);
        (void)a3r_id(id);
        w[2] = a3r_id(sceAtracSetDataAndGetID(s_a3c_buffer, size));
        id = sceAtracGetAtracID(0x1001u);
        w[3] = (uint32_t)sceAtracSetHalfwayBuffer(id, s_a3c_buffer, size, bytes);
        if (w[3] == 0u) {
            (void)sceAtracGetStreamDataInfo(id, &w[5], &w[6], &w[7]);
            w[5] -= (uint32_t)(uintptr_t)s_a3c_buffer;
        }
        (void)a3r_id(id);
        w[4] = a3r_id(sceAtracSetHalfwayBufferAndGetID(s_a3c_buffer, size, bytes));
    }
    (void)snprintf(case_id, sizeof(case_id), A3S_CASE "-piece-%u", (unsigned int)size);
    a3c_record(emulated, case_id, ok, w, 8u);
}

/* What a refused SetData leaves of the track its id holds. */
static void a3r_kept(int emulated, int ok) {
    static const A3cTrack good = A3R_WHOLE(1024u, 6000u), refused = A3R_WHOLE(1024u, 9148u);
    uint32_t w[16], d[16], header = 0u;
    a3c_fill(w, ok ? A3C_NOT_CALLED : 0u);
    if (ok) {
        const uint32_t bytes = a3c_track(&good, &header);
        probe_step(emulated, A3S_CASE, "kept");
        memcpy(s_a3c_buffer, s_a3c_track, bytes);
        sceKernelDcacheWritebackInvalidateAll();
        const int id = sceAtracGetAtracID(0x1001u);
        w[0] = (uint32_t)sceAtracSetData(id, s_a3c_buffer, bytes);
        a3s_decode(id, d);
        w[1] = d[0];
        w[2] = d[1];
        (void)a3c_track(&refused, &header);
        sceKernelDcacheWritebackInvalidateAll();
        w[3] = (uint32_t)sceAtracSetData(id, s_a3c_track, bytes);
        a3s_state(id, &w[4]);
        a3s_decode(id, d);
        for (uint32_t i = 0; i < 4u; i++) w[11u + i] = d[i];
        w[15] = d[11];
        (void)a3r_id(id);
    }
    a3c_record(emulated, A3S_CASE "-kept", ok, w, 16u);
}

/* The sample pairs behind the first `pairs` that the last decode changed; a3s_decode clears them before. */
static uint32_t a3r_behind(uint32_t pairs) {
    uint32_t changed = 0u;
    for (uint32_t i = pairs <= 2048u ? pairs : 0u; i < 2048u; i++)
        changed += s_a3c_pcm[2u * i] != 0 || s_a3c_pcm[2u * i + 1u] != 0;
    return changed;
}

static void a3r_second(int id, const A3rPlay *c, uint32_t header, uint32_t bytes, uint32_t *w) {
    uint32_t samples = A3C_UNTOUCHED, end = 0u, remain = 0u;
    w[0] = (uint32_t)sceAtracIsSecondBufferNeeded(id);
    w[2] = w[3] = w[10] = w[11] = A3C_UNTOUCHED;
    w[1] = (uint32_t)sceAtracGetSecondBufferInfo(id, &w[2], &w[3]);
    w[4] = (uint32_t)sceAtracDecodeData(id, s_a3c_pcm, &samples, &end, &remain);
    w[5] = samples;
    const uint32_t from = c->second == A3R_SECOND_MARKED ? header + A3C_FRAME : w[2];
    memset(s_a3r_second, 0, sizeof(s_a3r_second));
    if (from < bytes)
        memcpy(s_a3r_second, s_a3c_track + from, bytes - from < A3R_SECOND_BYTES ? bytes - from : A3R_SECOND_BYTES);
    sceKernelDcacheWritebackInvalidateAll();
    w[6] = (uint32_t)sceAtracSetSecondBuffer(id, s_a3r_second, A3R_SECOND_BYTES - 1u);
    w[7] = (uint32_t)sceAtracSetSecondBuffer(id, s_a3r_second, A3R_SECOND_BYTES);
    w[8] = (uint32_t)sceAtracIsSecondBufferNeeded(id);
    w[9] = (uint32_t)sceAtracGetSecondBufferInfo(id, &w[10], &w[11]);
    (void)sceAtracGetStreamDataInfo(id, &w[12], &w[13], &w[14]);
    w[12] -= (uint32_t)(uintptr_t)s_a3c_buffer;
}

static void a3r_play(int emulated, int ok, const A3rPlay *c) {
    char case_id[48];
    uint32_t w[16], after[16], d[16], header = 0u, bytes = 0u, late = c->change == A3R_NO_CHANGE;
    int id = -1, usable = 0, past = 0;
    a3c_fill(w, ok ? A3C_NOT_CALLED : 0u);
    a3c_fill(after, ok ? A3C_NOT_CALLED : 0u);
    if (ok) {
        bytes = a3c_track(&c->track, &header);
        a3c_put(s_a3c_track + 4, c->riff == A3R_RIFF_ONE ? 1u : bytes - 8u + (uint32_t)c->riff, 4u);
        a3c_put(s_a3c_track + header - 4u, bytes - header + (uint32_t)c->data, 4u);
        for (uint32_t unit = 0; c->broken >= 0 && unit < 2u; unit++)
            memset(s_a3c_track + header + (uint32_t)c->broken * A3C_FRAME + unit * (A3C_FRAME / 2u), 0, c->broken_bytes);
        const uint32_t given = c->buffer ? header + c->buffer * A3C_FRAME : bytes;
        memset(s_a3c_buffer, 0, sizeof(s_a3c_buffer));
        memcpy(s_a3c_buffer, s_a3c_track, given);
        sceKernelDcacheWritebackInvalidateAll();
        probe_step(emulated, A3S_CASE, c->name);
        id = sceAtracGetAtracID(0x1001u);
        w[0] = (uint32_t)id;
        if (id >= 0) {
            w[0] = (uint32_t)sceAtracSetData(id, s_a3c_buffer, given);
            usable = (int)w[0] >= 0;
            if (c->track.loop_end != 0u) w[1] = (uint32_t)sceAtracSetLoopNum(id, c->loops);
            w[4] = w[5] = w[6] = w[7] = A3C_UNTOUCHED;
            w[3] = (uint32_t)sceAtracGetSoundSample(id, &w[4], &w[5], &w[6]);
            (void)sceAtracGetRemainFrame(id, &w[7]);
            a3s_state(id, &w[8]);
        }
        w[15] = given;
    }
    (void)snprintf(case_id, sizeof(case_id), A3S_CASE "-%s-open", c->name);
    a3c_record(emulated, case_id, ok, w, 16u);
    if (c->second != A3R_NO_SECOND) {
        a3c_fill(w, ok ? A3C_NOT_CALLED : 0u);
        if (usable) a3r_second(id, c, header, bytes, w);
        (void)snprintf(case_id, sizeof(case_id), A3S_CASE "-%s-second", c->name);
        a3c_record(emulated, case_id, ok, w, 16u);
    }
    if (usable) after[10] = 0u;
    for (uint32_t n = 0; n < c->decodes; n++) {
        a3c_fill(w, ok ? A3C_NOT_CALLED : 0u);
        if (usable && past < 3) {
            if (!late && (c->after == A3R_AT_END ? past != 0 : n >= c->after)) {
                after[2] = (uint32_t)sceAtracSetLoopNum(id, c->change);
                late = 1u;
                past = 0;
            }
            a3s_decode(id, w);
            const uint32_t behind = a3r_behind(w[1]);
            if (n == 0u) after[8] = behind;
            if (w[0] == 0u && w[1] != 0u) after[9] = behind;
            if (behind > after[10]) after[10] = behind;
            if (past != 0 || w[0] != 0u || w[2] == 1u) past++;
            if (past == 0 && w[9] != 0u && w[9] <= sizeof(s_a3c_buffer) && w[8] <= sizeof(s_a3c_buffer) - w[9] &&
                w[10] < bytes && w[9] <= bytes - w[10]) {
                memcpy(s_a3c_buffer + w[8], s_a3c_track + w[10], w[9]);
                sceKernelDcacheWritebackInvalidateAll();
                (void)sceAtracAddStreamData(id, w[9]);
            }
        }
        (void)snprintf(case_id, sizeof(case_id), A3S_CASE "-%s-d%02u", c->name, (unsigned int)n);
        a3c_record(emulated, case_id, ok, w, 16u);
    }
    if (usable) {
        after[1] = A3C_UNTOUCHED;
        after[0] = (uint32_t)sceAtracGetInternalErrorInfo(id, &after[1]);
        if (c->buffer == 0u) {
            after[3] = (uint32_t)sceAtracResetPlayPosition(id, 4096u, 0u, 0u);
            a3s_decode(id, d);
            for (uint32_t i = 0; i < 4u; i++) after[4u + i] = d[i];
            after[11] = d[11];
        }
    }
    (void)snprintf(case_id, sizeof(case_id), A3S_CASE "-%s-after", c->name);
    a3c_record(emulated, case_id, ok, after, 12u);
    if (id >= 0) (void)sceAtracReleaseAtracID(id);
}

static void run_at3_refusals(int emulated) {
    uint32_t load[3];
    probe_step(emulated, A3S_CASE, "load-avcodec");
    load[0] = (uint32_t)sceUtilityLoadAvModule(PSP_AV_MODULE_AVCODEC);
    probe_step(emulated, A3S_CASE, "load-atrac3plus");
    load[1] = (uint32_t)sceUtilityLoadAvModule(PSP_AV_MODULE_ATRAC3PLUS);
    const int id = sceAtracGetAtracID(0x1001u);
    if (id >= 0) (void)sceAtracReleaseAtracID(id);
    load[2] = (uint32_t)id;
    const int ok = id >= 0;
    a3c_record(emulated, A3S_CASE "-load", 1, load, 3u);
    a3s_reference(emulated, ok);
    for (uint32_t i = 0; i < A3R_PIECES; i++) a3r_piece(emulated, ok, k_a3r_pieces[i]);
    a3r_kept(emulated, ok);
    for (uint32_t i = 0; i < A3R_PLAYS; i++) a3r_play(emulated, ok, &k_a3r_plays[i]);
    const uint32_t done[1] = {s_a3c_records};
    /* PASS: the run completed. It is not a correctness verdict. */
    a3c_record(emulated, A3S_CASE "-done", ok, done, 1u);
    if (load[1] == 0u) {
        probe_step(emulated, A3S_CASE, "unload-atrac3plus");
        (void)sceUtilityUnloadAvModule(PSP_AV_MODULE_ATRAC3PLUS);
    }
    if (load[0] == 0u) {
        probe_step(emulated, A3S_CASE, "unload-avcodec");
        (void)sceUtilityUnloadAvModule(PSP_AV_MODULE_AVCODEC);
    }
    probe_step(emulated, A3S_CASE, "park");
    probe_teardown(emulated);
}
#endif
#endif
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_AUDIO_CHAN || PSP_ORACLE_CASE == PSP_ORACLE_CASE_AUDIO_CALLS
/* The two cases of the sceAudio calls: a call that is not made reads 0xfffffffe, and everything played is silence. */
#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_AUDIO_CHAN
#define ACH_TEST_ID "PSP-HLE-AUDIO-CHAN-001"
#else
#define ACH_TEST_ID "PSP-HLE-AUDIO-CALLS-001"
#endif
#define ACH_NOT_CALLED 0xfffffffeu
#define ACH_DRAIN_POLLS 500u
static short s_ach_silence[4096 * 2] __attribute__((aligned(64)));

static uint32_t s_ach_records;
/* One record: up to 16 words. */
static void ach_record(int emulated, const char *case_id, int ok, const uint32_t *out, uint32_t count) {
    char line[640];
    int used = snprintf(line, sizeof(line),
                        "NAKAGAWA_PSP_TEST schema=1 test_id=" ACH_TEST_ID " case_id=%s status=%s result=0x00000000",
                        case_id, ok ? "PASS" : "SKIP");
    for (uint32_t i = 0; i < count && used > 0 && used < (int)sizeof(line) - 24; i++) {
        used += snprintf(line + used, sizeof(line) - (size_t)used, " out%u=0x%08x",
                         (unsigned int)i, (unsigned int)out[i]);
    }
    if (used <= 0 || used >= (int)sizeof(line) - 2) return;
    line[used++] = '\n';
    line[used] = '\0';
    s_ach_records++;
    probe_emit_durable(emulated, line, (size_t)used);
}

static void ach_fill(uint32_t *w) {
    for (uint32_t i = 0; i < 16u; i++) w[i] = ACH_NOT_CALLED;
}

/* Waits until nothing is left to play, for half a second at most. Returns the polls; the last rest goes to
   *rest. */
static uint32_t ach_drain(int channel, uint32_t *rest) {
    uint32_t polls = 0u;
    for (; polls < ACH_DRAIN_POLLS; polls++) {
        *rest = (uint32_t)sceAudioGetChannelRestLen(channel);
        if ((int)*rest <= 0) break;
        sceKernelDelayThread(1000);
    }
    return polls;
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_AUDIO_CHAN
/* #6094: sceAudioChangeChannelConfig, sceAudioChangeChannelVolume and sceAudioSetChannelDataLen on a regular
   channel: their arguments at and past the limits, on a free channel, on an idle one and on one that plays, and
   how long four blocks take after a change. Everything played is silence.

   Records (test_id PSP-HLE-AUDIO-CHAN-001), the fixed sequence parse_golden registers for audio-chan, 16 words
   each; a call that is not made reads 0xfffffffe:
   - audio-chan-free: channel 5 while nothing is reserved: ChangeChannelConfig(0) and (1), ChangeChannelVolume
     (0x8000, 0x8000) and (0x10000, 0), SetChannelDataLen(64) and (0), GetChannelRestLen; channel 8:
     Config(0), Volume(0, 0) and (0x10000, 0), DataLen(64) and (0), RestLen; channel -1: Config(0),
     Volume(0, 0), DataLen(64).
   - audio-chan-config: the reservation (-1, 1024, stereo), then Config with 0x10, 0, 1, -1, 0x20, 0x11, 0x100, 0.
   - audio-chan-volume: 14 pairs, see k_ach_volume. audio-chan-len: 15 lengths, see k_ach_len, then 4096.
   - audio-chan-busy: see run_audio_chan.
   - audio-chan-time: for (1024, stereo), (2048, stereo), (1024, mono) and (64, stereo) the answers of
     SetChannelDataLen and ChangeChannelConfig, the last of six blocking outputs, and the microseconds of the
     last four.
   - audio-chan-end: the drain, its polls, the release, a second release.
   - audio-chan-done (out0: the record count before it). */
static void run_audio_chan(int emulated) {
    static const int k_config[8] = {0x10, 0, 1, -1, 0x20, 0x11, 0x100, 0};
    static const int k_ach_volume[14][2] = {{0x8000, 0x8000}, {0, 0}, {0x8001, 0}, {0, 0x8001}, {0xffff, 0xffff},
                                            {0x10000, 0}, {0, 0x10000}, {-1, 0}, {0, -1}, {-1, -1}, {-0x8000, 0},
                                            {0x7fffffff, 0}, {1, 0xffff}, {0x8000, 0x8000}};
    static const int k_ach_len[15] = {64, 0, 63, 65, 128, 16, 32, 0xffc0, 0xffc1, 0xffff, 0x10000, 0x10040, -1, -64,
                                      0x8000};
    uint32_t w[16], rest = 0u;
    ach_fill(w);
    probe_step(emulated, "audio-chan", "free");
    w[0] = (uint32_t)sceAudioChangeChannelConfig(5, 0);
    w[1] = (uint32_t)sceAudioChangeChannelConfig(5, 1);
    w[2] = (uint32_t)sceAudioChangeChannelVolume(5, 0x8000, 0x8000);
    w[3] = (uint32_t)sceAudioChangeChannelVolume(5, 0x10000, 0);
    w[4] = (uint32_t)sceAudioSetChannelDataLen(5, 64);
    w[5] = (uint32_t)sceAudioSetChannelDataLen(5, 0);
    w[6] = (uint32_t)sceAudioGetChannelRestLen(5);
    w[7] = (uint32_t)sceAudioChangeChannelConfig(8, 0);
    w[8] = (uint32_t)sceAudioChangeChannelVolume(8, 0, 0);
    w[9] = (uint32_t)sceAudioChangeChannelVolume(8, 0x10000, 0);
    w[10] = (uint32_t)sceAudioSetChannelDataLen(8, 64);
    w[11] = (uint32_t)sceAudioSetChannelDataLen(8, 0);
    w[12] = (uint32_t)sceAudioGetChannelRestLen(8);
    w[13] = (uint32_t)sceAudioChangeChannelConfig(-1, 0);
    w[14] = (uint32_t)sceAudioChangeChannelVolume(-1, 0, 0);
    w[15] = (uint32_t)sceAudioSetChannelDataLen(-1, 64);
    ach_record(emulated, "audio-chan-free", 1, w, 16u);

    ach_fill(w);
    probe_step(emulated, "audio-chan", "config");
    const int channel = sceAudioChReserve(PSP_AUDIO_NEXT_CHANNEL, 1024, PSP_AUDIO_FORMAT_STEREO);
    const int ok = channel >= 0;
    w[0] = (uint32_t)channel;
    for (uint32_t i = 0; ok && i < 8u; i++) w[1u + i] = (uint32_t)sceAudioChangeChannelConfig(channel, k_config[i]);
    ach_record(emulated, "audio-chan-config", ok, w, 16u);

    ach_fill(w);
    probe_step(emulated, "audio-chan", "volume");
    for (uint32_t i = 0; ok && i < 14u; i++)
        w[i] = (uint32_t)sceAudioChangeChannelVolume(channel, k_ach_volume[i][0], k_ach_volume[i][1]);
    ach_record(emulated, "audio-chan-volume", ok, w, 16u);

    ach_fill(w);
    probe_step(emulated, "audio-chan", "len");
    for (uint32_t i = 0; ok && i < 15u; i++) w[i] = (uint32_t)sceAudioSetChannelDataLen(channel, k_ach_len[i]);
    if (ok) w[15] = (uint32_t)sceAudioSetChannelDataLen(channel, 4096);
    ach_record(emulated, "audio-chan-len", ok, w, 16u);

    /* 4096 samples a block, 93 ms: an output, the rest, the three calls (mono, full volume, 1024 samples), the
       rest; a second output, the rest, the three calls (stereo, full volume, 4096 samples); a third output, the
       rest; the drain's polls, the rest after it. */
    ach_fill(w);
    if (ok) {
        probe_step(emulated, "audio-chan", "busy");
        w[0] = (uint32_t)sceAudioOutput(channel, 0x8000, s_ach_silence);
        w[1] = (uint32_t)sceAudioGetChannelRestLen(channel);
        w[2] = (uint32_t)sceAudioChangeChannelConfig(channel, PSP_AUDIO_FORMAT_MONO);
        w[3] = (uint32_t)sceAudioChangeChannelVolume(channel, 0x8000, 0x8000);
        w[4] = (uint32_t)sceAudioSetChannelDataLen(channel, 1024);
        w[5] = (uint32_t)sceAudioGetChannelRestLen(channel);
        w[6] = (uint32_t)sceAudioOutput(channel, 0x8000, s_ach_silence);
        w[7] = (uint32_t)sceAudioGetChannelRestLen(channel);
        w[8] = (uint32_t)sceAudioChangeChannelConfig(channel, PSP_AUDIO_FORMAT_STEREO);
        w[9] = (uint32_t)sceAudioChangeChannelVolume(channel, 0x8000, 0x8000);
        w[10] = (uint32_t)sceAudioSetChannelDataLen(channel, 4096);
        w[11] = (uint32_t)sceAudioOutput(channel, 0x8000, s_ach_silence);
        w[12] = (uint32_t)sceAudioGetChannelRestLen(channel);
        w[13] = ach_drain(channel, &rest);
        w[14] = rest;
    }
    ach_record(emulated, "audio-chan-busy", ok, w, 16u);

    static const int k_time[4][2] = {{1024, PSP_AUDIO_FORMAT_STEREO}, {2048, PSP_AUDIO_FORMAT_STEREO},
                                     {1024, PSP_AUDIO_FORMAT_MONO}, {64, PSP_AUDIO_FORMAT_STEREO}};
    ach_fill(w);
    for (uint32_t i = 0; ok && i < 4u; i++) {
        char step[16];
        (void)snprintf(step, sizeof(step), "time%u", (unsigned int)i);
        probe_step(emulated, "audio-chan", step);
        w[4u * i] = (uint32_t)sceAudioSetChannelDataLen(channel, k_time[i][0]);
        w[4u * i + 1u] = (uint32_t)sceAudioChangeChannelConfig(channel, k_time[i][1]);
        uint32_t start = 0u;
        for (uint32_t n = 0; n < 6u; n++) {
            w[4u * i + 2u] = (uint32_t)sceAudioOutputBlocking(channel, 0x8000, s_ach_silence);
            if (n == 1u) start = sceKernelGetSystemTimeLow();
        }
        w[4u * i + 3u] = sceKernelGetSystemTimeLow() - start;
        (void)ach_drain(channel, &rest);
    }
    ach_record(emulated, "audio-chan-time", ok, w, 16u);

    ach_fill(w);
    if (ok) {
        probe_step(emulated, "audio-chan", "end");
        w[1] = ach_drain(channel, &w[0]);
        w[2] = (uint32_t)sceAudioChRelease(channel);
        w[3] = (uint32_t)sceAudioChRelease(channel);
    }
    ach_record(emulated, "audio-chan-end", ok, w, 16u);
    const uint32_t done[1] = {s_ach_records};
    /* PASS: the run completed. It is not a correctness verdict. */
    ach_record(emulated, "audio-chan-done", ok, done, 1u);
    probe_step(emulated, "audio-chan", "park");
    probe_teardown(emulated);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_AUDIO_CALLS
/* #2807: what the sceAudio calls answer that audio-chan left out: the four regular outputs, reservations and their
   order, one-shot sounds, a channel another thread waits on, and the second output with its two families of calls.
   Which refusal wins when two arguments are wrong is part of every group. No call gets a bad address.

   Records (test_id PSP-HLE-AUDIO-CALLS-001), the fixed sequence parse_golden registers for audio-calls, 16 words
   each. "Four" stands for sceAudioOutput, OutputBlocking, OutputPanned and OutputPannedBlocking, in this order.
   - auc-free, nothing reserved, four each: channel 5; channel 8; channel -1; channel 5 with volume 0x10000.
   - auc-free-more, four each: channel 8 with volume 0x10000; channel 5 without a buffer; channel 5 with volume -1.
     Then GetChannelRestLength(5), (8), (-1) and GetChannelRestLen(-1).
   - auc-reserve: four automatic reservations; the release of the second one; an automatic one; the same channel by
     its number; automatic ones until one is refused (at most 5 words); all releases, ORed; the releases of channel
     8, -1 and of a free one.
   - auc-reserve-args: the 16 rows of k_auc_reserve on channel 0 or 8, each released at once.
   - auc-reserve-more: channel 0 is held: channel 0 again, with 63 samples, with format 1; automatic with 63
     samples, with format 1. Then the release while 4096 samples play, the rest, a reservation of the same channel,
     the rest, an output on it, the polls until it is silent, the release.
   - auc-volume, four each on an idle channel: 0xffff, 0x10000, -1, 0x80000000.
   - auc-volume-more: OutputPanned and OutputPannedBlocking with (0, 0x10000), (0x10000, 0), (-1, 0) and (0, -1).
     Then while 4096 samples play: the four with volume 0x10000, Output and OutputPanned without a buffer, the
     rest, the polls until it is silent.
   - auc-null: the four without a buffer on an idle channel, each with the rest after it. Then for the two that
     wait, while 4096 samples play: the answer, the microseconds, the rest.
   - auc-busy, for Output, OutputPanned and both once more: a sound of 4096 samples, then the same call every half
     millisecond until it is taken: the refusals, the first refusal, the last rest read before the call was taken,
     the microseconds since the first sound.
   - auc-wait: a second thread waits in OutputBlocking behind 4096 samples. The rest; the four; Output and
     OutputBlocking with volume 0x10000; both without a buffer; ChangeChannelConfig(mono); ChangeChannelVolume;
     SetChannelDataLen(1024); the release; a reservation of the same channel; the waiting call's answer and its
     microseconds.
   - auc-wait-ended: the waiting thread is terminated. The answer of that; Output; the rest; after 200 ms the rest,
     Output, the rest, ChangeChannelConfig(stereo), SetChannelDataLen(64), the release, a reservation of the same
     channel, its release.
   - auc-oneshot: the 16 rows of k_auc_oneshot; channel 6 is reserved.
   - auc-oneshot-play: 4096 samples on channel 0, the rest; 64 samples more, the rest; Output, a reservation of
     channel 0, the rest, Output, the release; the polls until it is silent; two automatic sounds of 4096 samples;
     an automatic reservation, its release; the release of the first automatic sound's channel; the polls.
   - auc-out2-free, nothing reserved: Output2 release, rest, ChangeLength(64), ChangeLength(16), an output, one with
     volume 0x100000, one without a buffer. Then reservations of 0, 16, 17, 4111, 4112, -1 samples, each released at
     once, and the ORed releases.
   - auc-out2-held, 1024 samples: the reservation; a second one; one of 16 samples; ChangeLength 16, 4112, 17, 4111,
     1024; outputs with volume 0xffff, 0x10000, 0xfffff, 0x100000, -1; one without a buffer; the SRC release and
     output.
   - auc-out2-play: an output of 4096 samples, the rest; ChangeLength(512), the rest; the release; a reservation; an
     output (it waits), its microseconds, the rest; then while a second thread waits: an output, ChangeLength(1024),
     the release; the waiting call's answer; the polls until it is silent; the release.
   - auc-src-args: SRC reservations, the 16 rows of k_auc_src, each released at once.
   - auc-src-held, 1024 samples at 44100 Hz: the reservation; outputs with volume 0x10000, 0xfffff, 0x100000; one
     without a buffer; the Output2 rest, ChangeLength(16), ChangeLength(1024), output and release; an output, the
     rest, the release while it plays; the rest; the polls until it is silent; the release.
   - audio-calls-done (out0: the record count before it). */
int sceAudioOneshotOutput(int channel, int samplecount, int format, int leftvol, int rightvol, void *buf);

#define AUC_CASE "audio-calls"
#define AUC_BLOCK 4096
#define AUC_POLL_US 500
#define AUC_POLLS 400u
#define AUC_BAD_VOLUME 0x10000

static int auc_output(uint32_t kind, int channel, int left, int right, void *buf) {
    switch (kind) {
    case 0u: return sceAudioOutput(channel, left, buf);
    case 1u: return sceAudioOutputBlocking(channel, left, buf);
    case 2u: return sceAudioOutputPanned(channel, left, right, buf);
    default: return sceAudioOutputPannedBlocking(channel, left, right, buf);
    }
}

static uint32_t auc_drain(int channel) {
    uint32_t rest = 0u;
    return ach_drain(channel, &rest);
}

/* Reserves a channel and gives it back when it was taken; the answer is the reservation's. */
static uint32_t auc_try_reserve(int channel, int samples, int format) {
    const int taken = sceAudioChReserve(channel, samples, format);
    if (taken >= 0) (void)sceAudioChRelease(taken);
    return (uint32_t)taken;
}

/* The thread that waits in an output: channel -2 is the second output. */
static struct {
    int channel;
    volatile int answer;
    volatile uint32_t us;
} s_auc_wait;

static int auc_wait_entry(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    const uint32_t start = sceKernelGetSystemTimeLow();
    s_auc_wait.answer = s_auc_wait.channel == -2 ? sceAudioOutput2OutputBlocking(0, s_ach_silence)
                                                 : sceAudioOutputBlocking(s_auc_wait.channel, 0, s_ach_silence);
    s_auc_wait.us = sceKernelGetSystemTimeLow() - start;
    return 0;
}

/* Starts the waiting thread above this one's priority, so that it is in its call when this returns. */
static SceUID auc_wait_start(int channel) {
    s_auc_wait.channel = channel;
    s_auc_wait.answer = (int)ACH_NOT_CALLED;
    s_auc_wait.us = ACH_NOT_CALLED;
    const SceUID thread = sceKernelCreateThread("nk-audio-wait", auc_wait_entry, 0x10, 0x1000, PSP_THREAD_ATTR_USER,
                                                NULL);
    if (thread >= 0) (void)sceKernelStartThread(thread, 0, NULL);
    return thread;
}

static void auc_wait_join(SceUID thread) {
    SceUInt timeout = 1000000u;
    if (thread >= 0) (void)sceKernelWaitThreadEnd(thread, &timeout);
    if (thread >= 0) (void)sceKernelTerminateDeleteThread(thread);
}

static uint32_t auc_out2_drain(void) {
    uint32_t polls = 0u;
    for (; polls < ACH_DRAIN_POLLS && sceAudioOutput2GetRestSample() > 0; polls++) sceKernelDelayThread(1000);
    return polls;
}

static void auc_regular(int emulated) {
    static const int k_auc_reserve[16][3] = {
        {0, 0, 0}, {0, 16, 0}, {0, 63, 0}, {0, 64, 0}, {0, 65, 0}, {0, 0xffc0, 0}, {0, 0xffc1, 0}, {0, 0x10000, 0},
        {0, -64, 0}, {0, 64, 0x10}, {0, 64, 1}, {0, 64, -1}, {8, 64, 0}, {8, 63, 0}, {8, 64, 1}, {0, 63, 1}};
    static const int k_volumes[4] = {0xffff, AUC_BAD_VOLUME, -1, (int)0x80000000u};
    static const int k_sides[4][2] = {{0, AUC_BAD_VOLUME}, {AUC_BAD_VOLUME, 0}, {-1, 0}, {0, -1}};
    uint32_t w[16];

    ach_fill(w);
    probe_step(emulated, AUC_CASE, "free");
    for (uint32_t k = 0; k < 4u; k++) {
        w[k] = (uint32_t)auc_output(k, 5, 0, 0, s_ach_silence);
        w[4u + k] = (uint32_t)auc_output(k, 8, 0, 0, s_ach_silence);
        w[8u + k] = (uint32_t)auc_output(k, -1, 0, 0, s_ach_silence);
        w[12u + k] = (uint32_t)auc_output(k, 5, AUC_BAD_VOLUME, AUC_BAD_VOLUME, s_ach_silence);
    }
    ach_record(emulated, "auc-free", 1, w, 16u);

    ach_fill(w);
    probe_step(emulated, AUC_CASE, "free-more");
    for (uint32_t k = 0; k < 4u; k++) {
        w[k] = (uint32_t)auc_output(k, 8, AUC_BAD_VOLUME, AUC_BAD_VOLUME, s_ach_silence);
        w[4u + k] = (uint32_t)auc_output(k, 5, 0, 0, NULL);
        w[8u + k] = (uint32_t)auc_output(k, 5, -1, -1, s_ach_silence);
    }
    w[12] = (uint32_t)sceAudioGetChannelRestLength(5);
    w[13] = (uint32_t)sceAudioGetChannelRestLength(8);
    w[14] = (uint32_t)sceAudioGetChannelRestLength(-1);
    w[15] = (uint32_t)sceAudioGetChannelRestLen(-1);
    ach_record(emulated, "auc-free-more", 1, w, 16u);

    ach_fill(w);
    probe_step(emulated, AUC_CASE, "reserve");
    uint32_t held = 0u, released = 0u;
    for (uint32_t i = 0; i < 4u; i++) {
        w[i] = (uint32_t)sceAudioChReserve(-1, 64, PSP_AUDIO_FORMAT_STEREO);
        if (w[i] < 8u) held |= 1u << w[i];
    }
    if (w[1] < 8u) {
        w[4] = (uint32_t)sceAudioChRelease((int)w[1]);
        held &= ~(1u << w[1]);
        w[5] = (uint32_t)sceAudioChReserve(-1, 64, PSP_AUDIO_FORMAT_STEREO);
        if (w[5] < 8u) {
            held |= 1u << w[5];
            w[6] = (uint32_t)sceAudioChReserve((int)w[5], 64, PSP_AUDIO_FORMAT_STEREO);
        }
    }
    for (uint32_t i = 0; i < 5u; i++) {
        w[7u + i] = (uint32_t)sceAudioChReserve(-1, 64, PSP_AUDIO_FORMAT_STEREO);
        if (w[7u + i] >= 8u) break;
        held |= 1u << w[7u + i];
    }
    for (uint32_t channel = 0; channel < 8u; channel++)
        if ((held >> channel & 1u) != 0u) released |= (uint32_t)sceAudioChRelease((int)channel);
    w[12] = released;
    w[13] = (uint32_t)sceAudioChRelease(8);
    w[14] = (uint32_t)sceAudioChRelease(-1);
    w[15] = (uint32_t)sceAudioChRelease(5);
    ach_record(emulated, "auc-reserve", 1, w, 16u);

    probe_step(emulated, AUC_CASE, "reserve-args");
    for (uint32_t i = 0; i < 16u; i++)
        w[i] = auc_try_reserve(k_auc_reserve[i][0], k_auc_reserve[i][1], k_auc_reserve[i][2]);
    ach_record(emulated, "auc-reserve-args", 1, w, 16u);

    ach_fill(w);
    probe_step(emulated, AUC_CASE, "reserve-more");
    w[0] = (uint32_t)sceAudioChReserve(0, AUC_BLOCK, PSP_AUDIO_FORMAT_STEREO);
    if (w[0] == 0u) {
        w[1] = (uint32_t)sceAudioChReserve(0, 64, PSP_AUDIO_FORMAT_STEREO);
        w[2] = (uint32_t)sceAudioChReserve(0, 63, PSP_AUDIO_FORMAT_STEREO);
        w[3] = (uint32_t)sceAudioChReserve(0, 64, 1);
        w[4] = auc_try_reserve(-1, 63, PSP_AUDIO_FORMAT_STEREO);
        w[5] = auc_try_reserve(-1, 64, 1);
        w[6] = (uint32_t)sceAudioOutput(0, 0, s_ach_silence);
        w[7] = (uint32_t)sceAudioChRelease(0);
        w[8] = (uint32_t)sceAudioGetChannelRestLength(0);
        w[9] = (uint32_t)sceAudioChReserve(0, 64, PSP_AUDIO_FORMAT_STEREO);
        w[10] = (uint32_t)sceAudioGetChannelRestLength(0);
        w[11] = (uint32_t)sceAudioOutput(0, 0, s_ach_silence);
        w[12] = auc_drain(0);
        w[13] = (uint32_t)sceAudioChRelease(0);
        w[14] = (uint32_t)sceAudioChRelease(0);
    }
    ach_record(emulated, "auc-reserve-more", 1, w, 16u);

    const int channel = sceAudioChReserve(-1, 64, PSP_AUDIO_FORMAT_STEREO);
    const int ok = channel >= 0;
    ach_fill(w);
    probe_step(emulated, AUC_CASE, "volume");
    for (uint32_t v = 0; ok && v < 4u; v++) {
        for (uint32_t k = 0; k < 4u; k++) {
            w[4u * v + k] = (uint32_t)auc_output(k, channel, k_volumes[v], k_volumes[v], s_ach_silence);
            (void)auc_drain(channel);
        }
    }
    ach_record(emulated, "auc-volume", ok, w, 16u);

    ach_fill(w);
    probe_step(emulated, AUC_CASE, "volume-more");
    for (uint32_t i = 0; ok && i < 8u; i++) {
        w[i] = (uint32_t)auc_output(2u + i / 4u, channel, k_sides[i & 3u][0], k_sides[i & 3u][1], s_ach_silence);
        (void)auc_drain(channel);
    }
    if (ok) {
        (void)sceAudioSetChannelDataLen(channel, AUC_BLOCK);
        (void)sceAudioOutput(channel, 0, s_ach_silence);
        for (uint32_t k = 0; k < 4u; k++)
            w[8u + k] = (uint32_t)auc_output(k, channel, AUC_BAD_VOLUME, AUC_BAD_VOLUME, s_ach_silence);
        w[12] = (uint32_t)sceAudioOutput(channel, 0, NULL);
        w[13] = (uint32_t)sceAudioOutputPanned(channel, 0, 0, NULL);
        w[14] = (uint32_t)sceAudioGetChannelRestLength(channel);
        w[15] = auc_drain(channel);
    }
    ach_record(emulated, "auc-volume-more", ok, w, 16u);

    ach_fill(w);
    probe_step(emulated, AUC_CASE, "null");
    for (uint32_t k = 0; ok && k < 4u; k++) {
        w[2u * k] = (uint32_t)auc_output(k, channel, 0, 0, NULL);
        w[2u * k + 1u] = (uint32_t)sceAudioGetChannelRestLength(channel);
        (void)auc_drain(channel);
    }
    for (uint32_t i = 0; ok && i < 2u; i++) {
        (void)sceAudioOutput(channel, 0, s_ach_silence);
        const uint32_t start = sceKernelGetSystemTimeLow();
        w[8u + 3u * i] = (uint32_t)auc_output(1u + 2u * i, channel, 0, 0, NULL);
        w[9u + 3u * i] = sceKernelGetSystemTimeLow() - start;
        w[10u + 3u * i] = (uint32_t)sceAudioGetChannelRestLength(channel);
        (void)auc_drain(channel);
    }
    ach_record(emulated, "auc-null", ok, w, 16u);

    ach_fill(w);
    for (uint32_t i = 0; ok && i < 4u; i++) {
        const uint32_t kind = (i & 1u) * 2u;
        probe_step(emulated, AUC_CASE, "busy");
        const uint32_t start = sceKernelGetSystemTimeLow();
        (void)auc_output(kind, channel, 0, 0, s_ach_silence);
        uint32_t refusals = 0u, rest = 0u;
        for (uint32_t polls = 0; polls < AUC_POLLS; polls++) {
            rest = (uint32_t)sceAudioGetChannelRestLength(channel);
            const int answer = auc_output(kind, channel, 0, 0, s_ach_silence);
            if (answer >= 0) break;
            if (refusals++ == 0u) w[4u * i + 1u] = (uint32_t)answer;
            sceKernelDelayThread(AUC_POLL_US);
        }
        w[4u * i + 3u] = sceKernelGetSystemTimeLow() - start;
        w[4u * i] = refusals;
        w[4u * i + 2u] = rest;
        (void)auc_drain(channel);
    }
    ach_record(emulated, "auc-busy", ok, w, 16u);

    ach_fill(w);
    probe_step(emulated, AUC_CASE, "wait");
    if (ok) {
        (void)sceAudioOutput(channel, 0, s_ach_silence);
        const SceUID thread = auc_wait_start(channel);
        w[0] = (uint32_t)sceAudioGetChannelRestLength(channel);
        for (uint32_t k = 0; k < 4u; k++) w[1u + k] = (uint32_t)auc_output(k, channel, 0, 0, s_ach_silence);
        for (uint32_t k = 0; k < 2u; k++) {
            w[5u + k] = (uint32_t)auc_output(k, channel, AUC_BAD_VOLUME, 0, s_ach_silence);
            w[7u + k] = (uint32_t)auc_output(k, channel, 0, 0, NULL);
        }
        w[9] = (uint32_t)sceAudioChangeChannelConfig(channel, PSP_AUDIO_FORMAT_MONO);
        w[10] = (uint32_t)sceAudioChangeChannelVolume(channel, 0, 0);
        w[11] = (uint32_t)sceAudioSetChannelDataLen(channel, 1024);
        w[12] = (uint32_t)sceAudioChRelease(channel);
        w[13] = (uint32_t)sceAudioChReserve(channel, 64, PSP_AUDIO_FORMAT_STEREO);
        auc_wait_join(thread);
        w[14] = (uint32_t)s_auc_wait.answer;
        w[15] = s_auc_wait.us;
        (void)auc_drain(channel);
    }
    ach_record(emulated, "auc-wait", ok, w, 16u);

    /* The channel may stay busy for good after this one; nothing here waits for it, and the release that ends the
       case must not count against the run. */
    ach_fill(w);
    probe_step(emulated, AUC_CASE, "wait-ended");
    if (ok) {
        (void)sceAudioChReserve(channel, 64, PSP_AUDIO_FORMAT_STEREO);
        (void)sceAudioChangeChannelConfig(channel, PSP_AUDIO_FORMAT_STEREO);
        (void)sceAudioSetChannelDataLen(channel, AUC_BLOCK);
        (void)sceAudioOutput(channel, 0, s_ach_silence);
        const SceUID thread = auc_wait_start(channel);
        w[0] = (uint32_t)sceKernelTerminateDeleteThread(thread);
        w[1] = (uint32_t)sceAudioOutput(channel, 0, s_ach_silence);
        w[2] = (uint32_t)sceAudioGetChannelRestLength(channel);
        sceKernelDelayThread(200000);
        w[3] = (uint32_t)sceAudioGetChannelRestLength(channel);
        w[4] = (uint32_t)sceAudioOutput(channel, 0, s_ach_silence);
        w[5] = (uint32_t)sceAudioGetChannelRestLength(channel);
        w[6] = (uint32_t)sceAudioChangeChannelConfig(channel, PSP_AUDIO_FORMAT_STEREO);
        w[7] = (uint32_t)sceAudioSetChannelDataLen(channel, 64);
        (void)auc_drain(channel);
        w[8] = (uint32_t)sceAudioChRelease(channel);
        w[9] = (uint32_t)sceAudioChReserve(channel, 64, PSP_AUDIO_FORMAT_STEREO);
        w[10] = (uint32_t)sceAudioChRelease(channel);
        probe_untrack_audio_channel(channel);
    }
    ach_record(emulated, "auc-wait-ended", ok, w, 16u);
}

static void auc_oneshot(int emulated) {
    /* Channel, samples, format, volume of both sides; the last row has no buffer. */
    static const int k_auc_oneshot[16][4] = {
        {0, 64, 0, 0}, {-1, 64, 0, 0}, {8, 64, 0, 0}, {6, 64, 0, 0}, {0, 0, 0, 0}, {0, 100, 0, 0}, {0, 63, 0, 0},
        {0, 64, 1, 0}, {0, 64, 0, AUC_BAD_VOLUME}, {0, 64, 0, -1}, {8, 0, 0, 0}, {8, 64, 0, AUC_BAD_VOLUME},
        {0, 0, 1, 0}, {0, 0, 0, AUC_BAD_VOLUME}, {6, 0, 1, 0}, {0, 64, 0, 0}};
    uint32_t w[16];
    ach_fill(w);
    probe_step(emulated, AUC_CASE, "oneshot");
    const int held = sceAudioChReserve(6, 64, PSP_AUDIO_FORMAT_STEREO);
    for (uint32_t i = 0; i < 16u; i++) {
        w[i] = (uint32_t)sceAudioOneshotOutput(k_auc_oneshot[i][0], k_auc_oneshot[i][1], k_auc_oneshot[i][2],
                                               k_auc_oneshot[i][3], k_auc_oneshot[i][3],
                                               i == 15u ? NULL : s_ach_silence);
        if (w[i] < 8u) (void)auc_drain((int)w[i]);
    }
    if (held >= 0) (void)sceAudioChRelease(held);
    ach_record(emulated, "auc-oneshot", held == 6, w, 16u);

    ach_fill(w);
    probe_step(emulated, AUC_CASE, "oneshot-play");
    w[0] = (uint32_t)sceAudioOneshotOutput(0, AUC_BLOCK, PSP_AUDIO_FORMAT_STEREO, 0, 0, s_ach_silence);
    w[1] = (uint32_t)sceAudioGetChannelRestLength(0);
    w[2] = (uint32_t)sceAudioOneshotOutput(0, 64, PSP_AUDIO_FORMAT_STEREO, 0, 0, s_ach_silence);
    w[3] = (uint32_t)sceAudioGetChannelRestLength(0);
    w[4] = (uint32_t)sceAudioOutput(0, 0, s_ach_silence);
    w[5] = (uint32_t)sceAudioChReserve(0, 64, PSP_AUDIO_FORMAT_STEREO);
    w[6] = (uint32_t)sceAudioGetChannelRestLength(0);
    if (w[5] == 0u) {
        w[7] = (uint32_t)sceAudioOutput(0, 0, s_ach_silence);
        w[8] = (uint32_t)sceAudioChRelease(0);
    }
    w[9] = auc_drain(0);
    w[10] = (uint32_t)sceAudioOneshotOutput(-1, AUC_BLOCK, PSP_AUDIO_FORMAT_STEREO, 0, 0, s_ach_silence);
    w[11] = (uint32_t)sceAudioOneshotOutput(-1, AUC_BLOCK, PSP_AUDIO_FORMAT_STEREO, 0, 0, s_ach_silence);
    w[12] = (uint32_t)sceAudioChReserve(-1, 64, PSP_AUDIO_FORMAT_STEREO);
    if (w[12] < 8u) w[13] = (uint32_t)sceAudioChRelease((int)w[12]);
    if (w[10] < 8u) {
        w[14] = (uint32_t)sceAudioChRelease((int)w[10]);
        w[15] = auc_drain((int)w[10]);
    }
    if (w[11] < 8u) (void)auc_drain((int)w[11]);
    ach_record(emulated, "auc-oneshot-play", 1, w, 16u);
}

static void auc_second_output(int emulated) {
    static const int k_lengths[6] = {0, 16, 17, 4111, 4112, -1};
    static const int k_volumes[5] = {0xffff, 0x10000, 0xfffff, 0x100000, -1};
    /* Samples, rate, channels. */
    static const int k_auc_src[16][3] = {
        {16, 44100, 2}, {17, 44100, 2}, {4111, 44100, 2}, {4112, 44100, 2}, {-1, 44100, 2}, {1024, 44100, 0},
        {1024, 44100, 3}, {1024, 44100, -1}, {1024, 0, 2}, {1024, 44101, 2}, {1024, 64000, 2}, {16, 44101, 2},
        {16, 44100, 4}, {1024, 44101, 1}, {1024, 44101, 4}, {1024, 8000, 2}};
    uint32_t w[16];

    ach_fill(w);
    probe_step(emulated, AUC_CASE, "out2-free");
    w[0] = (uint32_t)sceAudioOutput2Release();
    w[1] = (uint32_t)sceAudioOutput2GetRestSample();
    w[2] = (uint32_t)sceAudioOutput2ChangeLength(64);
    w[3] = (uint32_t)sceAudioOutput2ChangeLength(16);
    w[4] = (uint32_t)sceAudioOutput2OutputBlocking(0, s_ach_silence);
    w[5] = (uint32_t)sceAudioOutput2OutputBlocking(0x100000, s_ach_silence);
    w[6] = (uint32_t)sceAudioOutput2OutputBlocking(0, NULL);
    w[13] = 0u;
    for (uint32_t i = 0; i < 6u; i++) {
        w[7u + i] = (uint32_t)sceAudioOutput2Reserve(k_lengths[i]);
        if ((int)w[7u + i] >= 0) w[13] |= (uint32_t)sceAudioOutput2Release();
    }
    ach_record(emulated, "auc-out2-free", 1, w, 16u);

    ach_fill(w);
    probe_step(emulated, AUC_CASE, "out2-held");
    w[0] = (uint32_t)sceAudioOutput2Reserve(1024);
    const int held = (int)w[0] >= 0;
    if (held) {
        w[1] = (uint32_t)sceAudioOutput2Reserve(1024);
        w[2] = (uint32_t)sceAudioOutput2Reserve(16);
        w[3] = (uint32_t)sceAudioOutput2ChangeLength(16);
        w[4] = (uint32_t)sceAudioOutput2ChangeLength(4112);
        w[5] = (uint32_t)sceAudioOutput2ChangeLength(17);
        w[6] = (uint32_t)sceAudioOutput2ChangeLength(4111);
        w[7] = (uint32_t)sceAudioOutput2ChangeLength(1024);
        for (uint32_t i = 0; i < 5u; i++)
            w[8u + i] = (uint32_t)sceAudioOutput2OutputBlocking(k_volumes[i], s_ach_silence);
        w[13] = (uint32_t)sceAudioOutput2OutputBlocking(0, NULL);
        w[14] = (uint32_t)sceAudioSRCChRelease();
        w[15] = (uint32_t)sceAudioSRCOutputBlocking(0, s_ach_silence);
        (void)auc_out2_drain();
    }
    ach_record(emulated, "auc-out2-held", held, w, 16u);

    ach_fill(w);
    probe_step(emulated, AUC_CASE, "out2-play");
    if (held) {
        (void)sceAudioOutput2ChangeLength(AUC_BLOCK);
        w[0] = (uint32_t)sceAudioOutput2OutputBlocking(0, s_ach_silence);
        w[1] = (uint32_t)sceAudioOutput2GetRestSample();
        w[2] = (uint32_t)sceAudioOutput2ChangeLength(512);
        w[3] = (uint32_t)sceAudioOutput2GetRestSample();
        w[4] = (uint32_t)sceAudioOutput2Release();
        w[5] = (uint32_t)sceAudioOutput2Reserve(1024);
        (void)sceAudioOutput2ChangeLength(AUC_BLOCK);
        const uint32_t start = sceKernelGetSystemTimeLow();
        w[6] = (uint32_t)sceAudioOutput2OutputBlocking(0, s_ach_silence);
        w[7] = sceKernelGetSystemTimeLow() - start;
        w[8] = (uint32_t)sceAudioOutput2GetRestSample();
        const SceUID thread = auc_wait_start(-2);
        w[9] = (uint32_t)sceAudioOutput2OutputBlocking(0, s_ach_silence);
        w[10] = (uint32_t)sceAudioOutput2ChangeLength(1024);
        w[11] = (uint32_t)sceAudioOutput2Release();
        auc_wait_join(thread);
        w[12] = (uint32_t)s_auc_wait.answer;
        w[13] = auc_out2_drain();
        w[14] = (uint32_t)sceAudioOutput2Release();
        w[15] = (uint32_t)sceAudioOutput2Release();
    }
    ach_record(emulated, "auc-out2-play", held, w, 16u);

    probe_step(emulated, AUC_CASE, "src-args");
    for (uint32_t i = 0; i < 16u; i++) {
        w[i] = (uint32_t)sceAudioSRCChReserve(k_auc_src[i][0], k_auc_src[i][1], k_auc_src[i][2]);
        if ((int)w[i] >= 0) (void)sceAudioSRCChRelease();
    }
    ach_record(emulated, "auc-src-args", 1, w, 16u);

    ach_fill(w);
    probe_step(emulated, AUC_CASE, "src-held");
    w[0] = (uint32_t)sceAudioSRCChReserve(1024, 44100, 2);
    const int src = (int)w[0] >= 0;
    if (src) {
        w[1] = (uint32_t)sceAudioSRCOutputBlocking(0x10000, s_ach_silence);
        w[2] = (uint32_t)sceAudioSRCOutputBlocking(0xfffff, s_ach_silence);
        w[3] = (uint32_t)sceAudioSRCOutputBlocking(0x100000, s_ach_silence);
        w[4] = (uint32_t)sceAudioSRCOutputBlocking(0, NULL);
        (void)auc_out2_drain();
        w[5] = (uint32_t)sceAudioOutput2GetRestSample();
        w[6] = (uint32_t)sceAudioOutput2ChangeLength(16);
        w[7] = (uint32_t)sceAudioOutput2ChangeLength(1024);
        w[8] = (uint32_t)sceAudioOutput2OutputBlocking(0, s_ach_silence);
        (void)auc_out2_drain();
        w[9] = (uint32_t)sceAudioSRCOutputBlocking(0, s_ach_silence);
        w[10] = (uint32_t)sceAudioOutput2GetRestSample();
        w[11] = (uint32_t)sceAudioSRCChRelease();
        w[12] = (uint32_t)sceAudioOutput2GetRestSample();
        w[13] = auc_out2_drain();
        w[14] = (uint32_t)sceAudioOutput2Release();
        w[15] = (uint32_t)sceAudioSRCChRelease();
    }
    ach_record(emulated, "auc-src-held", src, w, 16u);
}

static void run_audio_calls(int emulated) {
    auc_regular(emulated);
    auc_oneshot(emulated);
    auc_second_output(emulated);
    const uint32_t done[1] = {s_ach_records};
    /* PASS: the run completed. It is not a correctness verdict. */
    ach_record(emulated, "audio-calls-done", 1, done, 1u);
    probe_step(emulated, AUC_CASE, "park");
    probe_teardown(emulated);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_REV || PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_REV_SET || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_VOICE || PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_EFFECT
#include <pspsascore.h>
#include <psputility_avmodules.h>
/* #3413, #5864: what the SAS effects answer to a sound, sample by sample, so that they can be built from it.
   Made-up sounds only: one sample of 0x7000 (a click), a small one, 252 samples of 0x1000, a level that stays.
   They go to the effect send. Nothing is compared on the console: status PASS means the calls ran and were
   recorded, SKIP the same shape when SASCORE does not load.

   sas-rev (224): the click through no effect and through each effect type, once sent left, once sent right.
   sas-rev-set (225): the delay and the feedback, the effect volume, the dry and wet switches, a click one sample
   later, a small click, a short level, a loud one, a type set while the effect sounds, and last the noise at all
   64 clock values.

   sas-voice (226): no effect; a voice at pitches between two samples, volumes that round, envelopes of every curve, and
   what is heard around a pause, a key-off, a second key-on, a sound's end and a change of pitch, volume or sound.

   sas-effect (302): which call moves the effect volume and the wet switch towards what is set, and by how much; what
   an effect starts with and what a second init leaves of it; two voices in the send, four-channel output, and an echo
   time and a volume changed while the effect sounds. The first three cells have to be the first of a launch.

   After SAS_REV_TIME_US from setup, a late cell records 0xfffffffd in out1. An effect cell runs at most
   256 grains, a noise cell 640 and a voice cell 1024 (curve-p1).

   Records (test_id PSP-SAS-009 for sas-rev, PSP-SAS-010 for sas-rev-set, PSP-SAS-012 for sas-voice), the fixed sequence parse_golden registers:
   - <case>-load (4 words: AVCODEC load, SASCORE load, init, grain).
   - <case>-<cell> (16 words): the first set-up answer that is not 0 and which call gave it (1 init, 2 SetVoice,
     3 SetVolume, 4 the envelope, 5 RevType, 6 RevParam, 7 RevEVOL, 8 RevVON, 9 KeyOn, 10 the change), the first
     __sceSasCore answer that is not 0, the first and the last frame that is not 0 on either side (0xffffffff:
     none), the bit of the stream where the cell's samples start, the frames that follow there, the largest
     magnitude left (low) and right (high), and the FNV-1a hashes of the eight parts of the cell's grains, over the
     frames as words, left low and right high. A cell runs 256 grains, the loud one 64. For sas-voice the hashes are
     over the whole cell (out8) and out9 to out15 are the answers of its changes, see k_sas_voice_cells.
   - sas-voice-<cell>-h (64 words): the envelope height after every grain, or after every k-th for a long cell.
   - sas-rev-set-noise-<value> (16 words): the same first three words, the changes seen, the frames run, and the
     frame of each of the first 11 changes of the left sample (0xffffffff: not seen).
   - <case>-s<nnnn> (64 words each): the stream, 32 bits a word, the first bit highest. It holds the cells' frames in
     blocks of 32: for the left and then for the right side a width in 5 bits and 32 samples of so many bits, two's
     complement; width 0 is silence. The width 17 stands for whole blocks of silence on both sides, 8 bits with their
     number less one follow. Frames that no longer fit the stream are left out, see the frame count of the cell.
   - <case>-done (out0: the record count before it). */
#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_REV
#define SAS_REV_CASE "sas-rev"
#define SAS_REV_TEST_ID "PSP-SAS-009"
#define SAS_REV_STREAM_RECORDS 1200u
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_EFFECT
#define SAS_REV_CASE "sas-effect"
#define SAS_REV_TEST_ID "PSP-SAS-013"
#define SAS_REV_STREAM_RECORDS 480u
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_VOICE
#define SAS_REV_CASE "sas-voice"
#define SAS_REV_TEST_ID "PSP-SAS-012"
#define SAS_REV_STREAM_RECORDS 832u
#else
#define SAS_REV_CASE "sas-rev-set"
#define SAS_REV_TEST_ID "PSP-SAS-010"
#define SAS_REV_STREAM_RECORDS 640u
#endif
#define SAS_REV_GRAIN 256u
#define SAS_REV_WORDS 16u
#define SAS_REV_STREAM_WORDS 64u
#define SAS_REV_BLOCK 32u
#define SAS_REV_BLOCK_BITS (13u + 2u * (5u + 16u * SAS_REV_BLOCK))
#define SAS_REV_BITS (SAS_REV_STREAM_RECORDS * SAS_REV_STREAM_WORDS * 32u)
#define SAS_REV_VAG_BLOCKS 64u
#define SAS_REV_TIME_US 170000000u
#define SAS_REV_LATE 0xfffffffdu
#define SAS_REV_NONE 0xffffffffu
#define SAS_REV_BATCH 4u
#define SAS_REV_LINE_MAX 1300u
_Static_assert(sizeof("NAKAGAWA_PSP_TEST schema=1 test_id=" SAS_REV_TEST_ID " case_id= status=SKIP "
                      "result=0x00000000") + 40u + SAS_REV_STREAM_WORDS * sizeof(" out63=0x00000000") + 2u
                   <= SAS_REV_LINE_MAX, "a sas-rev record fits its part of the line buffer");

static SceSasCore s_sas_rev_core __attribute__((aligned(64)));
static unsigned char s_sas_rev_vag[SAS_REV_VAG_BLOCKS * 16u] __attribute__((aligned(64)));
static short s_sas_rev_out[SAS_REV_GRAIN * 4u] __attribute__((aligned(64)));   /* four planes in sas-effect-raw */
static uint32_t s_sas_rev_stream[SAS_REV_STREAM_RECORDS * SAS_REV_STREAM_WORDS];
static uint32_t s_sas_rev_bits, s_sas_rev_records, s_sas_rev_start, s_sas_rev_zero_blocks;
static char s_sas_rev_lines[SAS_REV_BATCH * SAS_REV_LINE_MAX];
static uint32_t s_sas_rev_used, s_sas_rev_batched;

static void sas_rev_flush(int emulated) {
    if (s_sas_rev_used != 0u) probe_emit_durable(emulated, s_sas_rev_lines, s_sas_rev_used);
    s_sas_rev_used = s_sas_rev_batched = 0u;
}

/* Adds one record to the batch, which goes out when it is full or at the next flush. */
static void sas_rev_record(int emulated, const char *case_id, int ok, const uint32_t *out, uint32_t count) {
    char *line = s_sas_rev_lines + s_sas_rev_used;
    int used = snprintf(line, SAS_REV_LINE_MAX,
                        "NAKAGAWA_PSP_TEST schema=1 test_id=" SAS_REV_TEST_ID " case_id=%s "
                        "status=%s result=0x00000000", case_id, ok ? "PASS" : "SKIP");
    if (used <= 0) return;
    for (uint32_t i = 0; i < count && (uint32_t)used < SAS_REV_LINE_MAX - 24u; i++) {
        memcpy(line + used, " out", 4);
        used += 4;
        if (i >= 10u) line[used++] = (char)('0' + i / 10u);
        line[used++] = (char)('0' + i % 10u);
        memcpy(line + used, "=0x", 3);
        used += 3;
        for (int shift = 28; shift >= 0; shift -= 4) line[used++] = "0123456789abcdef"[(out[i] >> shift) & 15u];
    }
    line[used++] = '\n';
    line[used] = '\0';
    s_sas_rev_used += (uint32_t)used;
    s_sas_rev_records++;
    if (++s_sas_rev_batched == SAS_REV_BATCH) sas_rev_flush(emulated);
}

static void sas_rev_send_stream(int emulated, int ok) {
    char case_id[40];
    for (uint32_t r = 0; r < SAS_REV_STREAM_RECORDS; r++) {
        (void)snprintf(case_id, sizeof(case_id), SAS_REV_CASE "-s%04u", (unsigned int)r);
        sas_rev_record(emulated, case_id, ok, s_sas_rev_stream + r * SAS_REV_STREAM_WORDS, SAS_REV_STREAM_WORDS);
    }
}

static void sas_rev_put(uint32_t value, uint32_t bits) {
    for (uint32_t i = bits; i-- > 0u; s_sas_rev_bits++)
        if ((value >> i) & 1u) s_sas_rev_stream[s_sas_rev_bits / 32u] |= 0x80000000u >> (s_sas_rev_bits % 32u);
}

static void sas_rev_put_silence(void) {
    while (s_sas_rev_zero_blocks != 0u) {
        const uint32_t n = s_sas_rev_zero_blocks > 256u ? 256u : s_sas_rev_zero_blocks;
        sas_rev_put(17u, 5u);
        sas_rev_put(n - 1u, 8u);
        s_sas_rev_zero_blocks -= n;
    }
}

/* One block of 32 frames. Returns 0 when the stream has no room for it. */
static int sas_rev_put_block(const short *frames) {
    uint32_t width[2] = {0u, 0u};
    if (SAS_REV_BITS - s_sas_rev_bits < SAS_REV_BLOCK_BITS + 64u) return 0;
    for (uint32_t side = 0; side < 2u; side++) {
        for (uint32_t f = 0; f < SAS_REV_BLOCK; f++) {
            const int v = frames[2u * f + side];
            uint32_t bits = v != 0 ? 1u : 0u;
            for (int m = v < 0 ? ~v : v; m != 0; m >>= 1) bits++;
            if (v == -1) bits = 1u;
            if (bits > width[side]) width[side] = bits;
        }
    }
    if (width[0] == 0u && width[1] == 0u) {
        s_sas_rev_zero_blocks++;
        return 1;
    }
    sas_rev_put_silence();
    for (uint32_t side = 0; side < 2u; side++) {
        sas_rev_put(width[side], 5u);
        for (uint32_t f = 0; width[side] != 0u && f < SAS_REV_BLOCK; f++)
            sas_rev_put((uint32_t)(int)frames[2u * f + side] & ((1u << width[side]) - 1u), width[side]);
    }
    return 1;
}

#if PSP_ORACLE_CASE != PSP_ORACLE_CASE_SAS_VOICE
enum { SAS_REV_CLICK, SAS_REV_CLICK_LATER, SAS_REV_SMALL, SAS_REV_LEVEL, SAS_REV_LOUD };
/* Filter 0: with shift 0 a nibble n gives n << 12, with shift 4 n << 8. The low nibble of a byte comes first. */
static void sas_rev_sound(int sound) {
    memset(s_sas_rev_vag, 0, sizeof(s_sas_rev_vag));
    if (sound == SAS_REV_CLICK) s_sas_rev_vag[2] = 0x07;
    if (sound == SAS_REV_CLICK_LATER) s_sas_rev_vag[2] = 0x70;
    if (sound == SAS_REV_SMALL) {
        s_sas_rev_vag[0] = 0x04;
        s_sas_rev_vag[2] = 0x01;
    }
    for (uint32_t b = 0; b < (sound == SAS_REV_LEVEL ? 9u : sound == SAS_REV_LOUD ? SAS_REV_VAG_BLOCKS : 0u); b++) {
        if (sound == SAS_REV_LOUD)
            s_sas_rev_vag[b * 16u + 1u] = b == 0u ? 0x06 : (b + 1u == SAS_REV_VAG_BLOCKS ? 0x03 : 0x00);
        memset(s_sas_rev_vag + b * 16u + 2u, sound == SAS_REV_LOUD ? 0x77 : 0x11, 14u);
    }
    sceKernelDcacheWritebackInvalidateAll();
}
#endif

/* The first answer that is not 0 goes to w[0], its number to w[1]. */
static void sas_rev_note(uint32_t *w, uint32_t step, int rc) {
    if (rc != 0 && w[0] == 0u) {
        w[0] = (uint32_t)rc;
        w[1] = step;
    }
}

static int sas_rev_init(void) {
    return __sceSasInit(&s_sas_rev_core, (int)SAS_REV_GRAIN, 32, PSP_SAS_OUTPUTMODE_STEREO, PSP_SAS_SAMPLE_RATE);
}

#if PSP_ORACLE_CASE != PSP_ORACLE_CASE_SAS_VOICE
/* The envelope held at its top, as sas-key does. The first failing answer, or 0. */
static int sas_rev_envelope(int voice) {
    int rc = __sceSasSetADSRmode(&s_sas_rev_core, voice, PSP_SAS_ADSR_EVERYTHING,
                                 PSP_SAS_ADSR_CURVE_MODE_LINEAR_INCREASE,
                                 PSP_SAS_ADSR_CURVE_MODE_LINEAR_DECREASE,
                                 PSP_SAS_ADSR_CURVE_MODE_LINEAR_DECREASE,
                                 PSP_SAS_ADSR_CURVE_MODE_LINEAR_DECREASE);
    if (rc == 0) {
        rc = __sceSasSetADSR(&s_sas_rev_core, voice, PSP_SAS_ADSR_EVERYTHING, 0x40000000, 0x00100000, 0,
                             0x00040000);
    }
    if (rc == 0) rc = __sceSasSetSL(&s_sas_rev_core, voice, 0x40000000);
    return rc;
}
#endif

static int sas_rev_late(void) { return sceKernelGetSystemTimeLow() - s_sas_rev_start > SAS_REV_TIME_US; }

#if PSP_ORACLE_CASE != PSP_ORACLE_CASE_SAS_VOICE && PSP_ORACLE_CASE != PSP_ORACLE_CASE_SAS_EFFECT
enum { SAS_REV_KEEP, SAS_REV_SAME_TYPE, SAS_REV_OTHER_TYPE, SAS_REV_DRY_AFTER };   /* after eight grains */
typedef struct {
    const char *name;
    int type, delay, feedback, evol_l, evol_r, dry, wet, vol_l, vol_r, send_l, send_r, sound;
    uint32_t frames;
    int change;
} SasRevCell;

static void sas_rev_cell(int emulated, int ok, const SasRevCell *c) {
    char case_id[56];
    uint32_t w[SAS_REV_WORDS];
    const uint32_t grains = c->sound == SAS_REV_LOUD ? 64u : 256u;
    int most[2] = {0, 0}, room = 1;
    memset(w, 0, sizeof(w));
    if (ok && sas_rev_late()) {
        w[1] = SAS_REV_LATE;
    } else if (ok) {
        sas_rev_flush(emulated);
        probe_step(emulated, SAS_REV_CASE, c->name);
        sas_rev_sound(c->sound);
        sas_rev_note(w, 1u, sas_rev_init());
        sas_rev_note(w, 2u, __sceSasSetVoice(&s_sas_rev_core, 0, s_sas_rev_vag, (int)sizeof(s_sas_rev_vag),
                                            c->sound == SAS_REV_LOUD));
        sas_rev_note(w, 3u, __sceSasSetVolume(&s_sas_rev_core, 0, c->vol_l, c->vol_r, c->send_l, c->send_r));
        sas_rev_note(w, 4u, sas_rev_envelope(0));
        sas_rev_note(w, 5u, __sceSasRevType(&s_sas_rev_core, (PspSasEffectTypes)c->type));
        sas_rev_note(w, 6u, __sceSasRevParam(&s_sas_rev_core, c->delay, c->feedback));
        sas_rev_note(w, 7u, __sceSasRevEVOL(&s_sas_rev_core, c->evol_l, c->evol_r));
        sas_rev_note(w, 8u, __sceSasRevVON(&s_sas_rev_core, c->dry, c->wet));
        sas_rev_note(w, 9u, __sceSasSetKeyOn(&s_sas_rev_core, 0));
        w[3] = w[4] = SAS_REV_NONE;
        w[5] = s_sas_rev_bits;
        for (uint32_t i = 8u; i < 16u; i++) w[i] = 2166136261u;
        for (uint32_t g = 0; g < grains; g++) {
            if (g == 8u && c->change == SAS_REV_SAME_TYPE)
                sas_rev_note(w, 10u, __sceSasRevType(&s_sas_rev_core, (PspSasEffectTypes)c->type));
            if (g == 8u && c->change == SAS_REV_OTHER_TYPE)
                sas_rev_note(w, 10u, __sceSasRevType(&s_sas_rev_core, PSP_SAS_EFFECT_TYPE_ROOM));
            if (g == 8u && c->change == SAS_REV_DRY_AFTER) sas_rev_note(w, 10u, __sceSasRevVON(&s_sas_rev_core, 1, 0));
            const int rc = __sceSasCore(&s_sas_rev_core, s_sas_rev_out);
            if (rc != 0 && w[2] == 0u) w[2] = (uint32_t)rc;
            for (uint32_t f = 0; f < SAS_REV_GRAIN; f++) {
                const int l = s_sas_rev_out[2u * f], r = s_sas_rev_out[2u * f + 1u];
                uint32_t *hash = &w[8u + g * 8u / grains];
                *hash = (*hash ^ ((uint32_t)(uint16_t)l | (uint32_t)(uint16_t)r << 16)) * 16777619u;
                if (l == 0 && r == 0) continue;
                if (w[3] == SAS_REV_NONE) w[3] = g * SAS_REV_GRAIN + f;
                w[4] = g * SAS_REV_GRAIN + f;
                if ((l < 0 ? -l : l) > most[0]) most[0] = l < 0 ? -l : l;
                if ((r < 0 ? -r : r) > most[1]) most[1] = r < 0 ? -r : r;
            }
            for (uint32_t b = 0; b < SAS_REV_GRAIN / SAS_REV_BLOCK && w[6] < c->frames; b++) {
                room = room && sas_rev_put_block(s_sas_rev_out + 2u * SAS_REV_BLOCK * b);
                if (!room) break;
                w[6] += SAS_REV_BLOCK;
            }
        }
        sas_rev_put_silence();
        w[7] = (uint32_t)most[0] | (uint32_t)most[1] << 16;
    }
    (void)snprintf(case_id, sizeof(case_id), SAS_REV_CASE "-%s", c->name);
    sas_rev_record(emulated, case_id, ok, w, SAS_REV_WORDS);
    sas_rev_flush(emulated);
}

#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_REV
/* Only the effect is heard; the delay and the feedback are 64. */
#define SAS_REV_AB(name, type, frames)                                                                              \
    {name "-l", type, 64, 64, 0x1000, 0x1000, 0, 1, 0, 0, 0x1000, 0, SAS_REV_CLICK, frames, SAS_REV_KEEP},           \
    {name "-r", type, 64, 64, 0x1000, 0x1000, 0, 1, 0, 0, 0, 0x1000, SAS_REV_CLICK, frames, SAS_REV_KEEP}
static const SasRevCell k_sas_rev_cells[] = {
    {"off", -1, 64, 64, 0x1000, 0x1000, 0, 1, 0, 0, 0x1000, 0x0800, SAS_REV_CLICK, 1024u, SAS_REV_KEEP},
    SAS_REV_AB("t0", 0, 6144u), SAS_REV_AB("t1", 1, 6144u), SAS_REV_AB("t2", 2, 6144u), SAS_REV_AB("t6", 6, 32768u),
    SAS_REV_AB("t7", 7, 32768u), SAS_REV_AB("t8", 8, 8192u), SAS_REV_AB("t4", 4, 12288u), SAS_REV_AB("t3", 3, 12288u),
    SAS_REV_AB("t5", 5, 12288u),
};
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_EFFECT
/* The calls of a cell in their order, before its sound, and one more before grain 4. SETTLE makes both volumes of the
   effect exact: a set-up without a type does. */
enum { SAS_EFFECT_END, SAS_EFFECT_INIT, SAS_EFFECT_TYPE, SAS_EFFECT_PARAM, SAS_EFFECT_EVOL, SAS_EFFECT_VON, SAS_EFFECT_GRAINS };
typedef struct {
    int what, a, b;
} SasEffectCall;
#define SAS_EFFECT_SETTLE                                                                                           \
    {SAS_EFFECT_INIT, 0, 0}, {SAS_EFFECT_TYPE, -1, 0}, {SAS_EFFECT_EVOL, 0x1000, 0x1000}, {SAS_EFFECT_VON, 0, 1}
typedef struct {
    const char *name;
    int sound, dry, send, raw, two;
    SasEffectCall calls[8], later;
} SasEffectCell;
static const SasEffectCell k_sas_effect_cells[] = {
    {"fresh-type", SAS_REV_CLICK, 0x0000, 0x1000, 0, 0, {{SAS_EFFECT_TYPE, 0, 0}}, {SAS_EFFECT_END, 0, 0}},
    {"fresh-von", SAS_REV_CLICK, 0x0000, 0x1000, 0, 0, {{SAS_EFFECT_TYPE, 0, 0}, {SAS_EFFECT_VON, 0, 1}}, {SAS_EFFECT_END, 0, 0}},
    {"fresh-evol", SAS_REV_CLICK, 0x0000, 0x1000, 0, 0, {{SAS_EFFECT_TYPE, 0, 0}, {SAS_EFFECT_EVOL, 0x1000, 0x1000}}, {SAS_EFFECT_END, 0, 0}},
    {"loud", SAS_REV_LOUD, 0x0000, 0x1000, 0, 0, {SAS_EFFECT_SETTLE, {SAS_EFFECT_TYPE, 0, 0}}, {SAS_EFFECT_END, 0, 0}},
    {"evol-once", SAS_REV_CLICK, 0x0000, 0x1000, 0, 0, {SAS_EFFECT_SETTLE, {SAS_EFFECT_TYPE, 0, 0}, {SAS_EFFECT_EVOL, 0x0800, 0x0400}}, {SAS_EFFECT_END, 0, 0}},
    {"evol-twice", SAS_REV_CLICK, 0x0000, 0x1000, 0, 0, {SAS_EFFECT_SETTLE, {SAS_EFFECT_TYPE, 0, 0}, {SAS_EFFECT_EVOL, 0x0800, 0x0400}, {SAS_EFFECT_EVOL, 0x0800, 0x0400}}, {SAS_EFFECT_END, 0, 0}},
    {"evol-von", SAS_REV_CLICK, 0x0000, 0x1000, 0, 0, {SAS_EFFECT_SETTLE, {SAS_EFFECT_TYPE, 0, 0}, {SAS_EFFECT_EVOL, 0x0800, 0x0400}, {SAS_EFFECT_VON, 0, 1}}, {SAS_EFFECT_END, 0, 0}},
    {"evol-type", SAS_REV_CLICK, 0x0000, 0x1000, 0, 0, {SAS_EFFECT_SETTLE, {SAS_EFFECT_TYPE, 0, 0}, {SAS_EFFECT_EVOL, 0x0800, 0x0400}, {SAS_EFFECT_TYPE, 0, 0}}, {SAS_EFFECT_END, 0, 0}},
    {"evol-param", SAS_REV_CLICK, 0x0000, 0x1000, 0, 0, {SAS_EFFECT_SETTLE, {SAS_EFFECT_TYPE, 0, 0}, {SAS_EFFECT_EVOL, 0x0800, 0x0400}, {SAS_EFFECT_PARAM, 64, 64}}, {SAS_EFFECT_END, 0, 0}},
    {"evol-init", SAS_REV_CLICK, 0x0000, 0x1000, 0, 0, {SAS_EFFECT_SETTLE, {SAS_EFFECT_TYPE, 0, 0}, {SAS_EFFECT_EVOL, 0x0800, 0x0400}, {SAS_EFFECT_INIT, 0, 0}}, {SAS_EFFECT_END, 0, 0}},
    {"evol-grains", SAS_REV_CLICK, 0x0000, 0x1000, 0, 0, {SAS_EFFECT_SETTLE, {SAS_EFFECT_TYPE, 0, 0}, {SAS_EFFECT_EVOL, 0x0800, 0x0400}, {SAS_EFFECT_GRAINS, 8, 0}}, {SAS_EFFECT_END, 0, 0}},
    {"evol-before", SAS_REV_CLICK, 0x0000, 0x1000, 0, 0, {SAS_EFFECT_SETTLE, {SAS_EFFECT_EVOL, 0x0800, 0x0400}, {SAS_EFFECT_TYPE, 0, 0}}, {SAS_EFFECT_END, 0, 0}},
    {"wet-once", SAS_REV_CLICK, 0x0000, 0x1000, 0, 0, {SAS_EFFECT_SETTLE, {SAS_EFFECT_TYPE, 0, 0}, {SAS_EFFECT_VON, 0, 0}, {SAS_EFFECT_VON, 0, 1}}, {SAS_EFFECT_END, 0, 0}},
    {"wet-twice", SAS_REV_CLICK, 0x0000, 0x1000, 0, 0, {SAS_EFFECT_SETTLE, {SAS_EFFECT_TYPE, 0, 0}, {SAS_EFFECT_VON, 0, 0}, {SAS_EFFECT_VON, 0, 0}, {SAS_EFFECT_VON, 0, 1}}, {SAS_EFFECT_END, 0, 0}},
    {"wet-evol", SAS_REV_CLICK, 0x0000, 0x1000, 0, 0, {SAS_EFFECT_SETTLE, {SAS_EFFECT_TYPE, 0, 0}, {SAS_EFFECT_VON, 0, 0}, {SAS_EFFECT_EVOL, 0x1000, 0x1000}, {SAS_EFFECT_VON, 0, 1}}, {SAS_EFFECT_END, 0, 0}},
    {"wet-type", SAS_REV_CLICK, 0x0000, 0x1000, 0, 0, {SAS_EFFECT_SETTLE, {SAS_EFFECT_VON, 0, 0}, {SAS_EFFECT_TYPE, 0, 0}, {SAS_EFFECT_VON, 0, 1}}, {SAS_EFFECT_END, 0, 0}},
    {"wet-grains", SAS_REV_CLICK, 0x0000, 0x1000, 0, 0, {SAS_EFFECT_SETTLE, {SAS_EFFECT_TYPE, 0, 0}, {SAS_EFFECT_VON, 0, 0}, {SAS_EFFECT_GRAINS, 8, 0}, {SAS_EFFECT_VON, 0, 1}}, {SAS_EFFECT_END, 0, 0}},
    {"init-echo", SAS_REV_CLICK, 0x0000, 0x1000, 0, 0, {SAS_EFFECT_SETTLE, {SAS_EFFECT_TYPE, 6, 0}, {SAS_EFFECT_PARAM, 32, 100}, {SAS_EFFECT_INIT, 0, 0}}, {SAS_EFFECT_END, 0, 0}},
    {"init-dry", SAS_REV_CLICK, 0x0400, 0x1000, 0, 0, {SAS_EFFECT_SETTLE, {SAS_EFFECT_TYPE, 0, 0}, {SAS_EFFECT_INIT, 0, 0}}, {SAS_EFFECT_END, 0, 0}},
    {"param-later", SAS_REV_CLICK, 0x0000, 0x1000, 0, 0, {SAS_EFFECT_SETTLE, {SAS_EFFECT_TYPE, 6, 0}, {SAS_EFFECT_PARAM, 64, 64}}, {SAS_EFFECT_PARAM, 32, 100}},
    {"evol-later", SAS_REV_LOUD, 0x0000, 0x1000, 0, 0, {SAS_EFFECT_SETTLE, {SAS_EFFECT_TYPE, 0, 0}}, {SAS_EFFECT_EVOL, 0x0800, 0x0400}},
    {"raw", SAS_REV_CLICK, 0x0400, 0x1000, 1, 0, {SAS_EFFECT_SETTLE, {SAS_EFFECT_TYPE, 0, 0}}, {SAS_EFFECT_END, 0, 0}},
    {"two-loud", SAS_REV_LOUD, 0x0000, 0x1000, 0, 1, {SAS_EFFECT_SETTLE, {SAS_EFFECT_TYPE, 0, 0}}, {SAS_EFFECT_END, 0, 0}},
    {"send-odd", SAS_REV_LEVEL, 0x0000, 0x0333, 0, 0, {SAS_EFFECT_SETTLE, {SAS_EFFECT_TYPE, 0, 0}}, {SAS_EFFECT_END, 0, 0}},
};

static int sas_effect_call(const SasEffectCall *c) {
    int rc = 0;
    switch (c->what) {
    case SAS_EFFECT_INIT: return sas_rev_init();
    case SAS_EFFECT_TYPE: return __sceSasRevType(&s_sas_rev_core, (PspSasEffectTypes)c->a);
    case SAS_EFFECT_PARAM: return __sceSasRevParam(&s_sas_rev_core, c->a, c->b);
    case SAS_EFFECT_EVOL: return __sceSasRevEVOL(&s_sas_rev_core, c->a, c->b);
    case SAS_EFFECT_VON: return __sceSasRevVON(&s_sas_rev_core, c->a, c->b);
    default: break;
    }
    for (int g = 0; g < c->a && rc == 0; g++) rc = __sceSasCore(&s_sas_rev_core, s_sas_rev_out);
    return rc;
}

/* In four-channel output the frames recorded are the left dry one and the left send. */
static void sas_effect_cell(int emulated, int ok, const SasEffectCell *c) {
    static short frames[SAS_REV_GRAIN * 2u];
    char case_id[56];
    uint32_t w[SAS_REV_WORDS];
    int most[2] = {0, 0}, room = 1;
    memset(w, 0, sizeof(w));
    if (ok && sas_rev_late()) {
        w[1] = SAS_REV_LATE;
    } else if (ok) {
        sas_rev_flush(emulated);
        probe_step(emulated, SAS_REV_CASE, c->name);
        sas_rev_sound(c->sound);
        for (uint32_t i = 0; i < 8u && c->calls[i].what != SAS_EFFECT_END; i++)
            sas_rev_note(w, 1u + i, sas_effect_call(&c->calls[i]));
        for (int v = 0; v <= c->two; v++) {
            sas_rev_note(w, 9u, __sceSasSetVoice(&s_sas_rev_core, v, s_sas_rev_vag, (int)sizeof(s_sas_rev_vag),
                                                c->sound == SAS_REV_LOUD));
            sas_rev_note(w, 10u, __sceSasSetVolume(&s_sas_rev_core, v, c->dry, c->dry, c->send, c->send));
            sas_rev_note(w, 11u, sas_rev_envelope(v));
        }
        if (c->raw != 0) sas_rev_note(w, 12u, __sceSasSetOutputmode(&s_sas_rev_core, 1));
        for (int v = 0; v <= c->two; v++) sas_rev_note(w, 13u, __sceSasSetKeyOn(&s_sas_rev_core, v));
        w[3] = w[4] = SAS_REV_NONE;
        w[5] = s_sas_rev_bits;
        for (uint32_t i = 8u; i < 16u; i++) w[i] = 2166136261u;
        for (uint32_t g = 0; g < 64u; g++) {
            if (g == 4u && c->later.what != SAS_EFFECT_END) sas_rev_note(w, 14u, sas_effect_call(&c->later));
            const int rc = __sceSasCore(&s_sas_rev_core, s_sas_rev_out);
            if (rc != 0 && w[2] == 0u) w[2] = (uint32_t)rc;
            for (uint32_t f = 0; f < SAS_REV_GRAIN; f++) {
                const int l = c->raw != 0 ? s_sas_rev_out[f] : s_sas_rev_out[2u * f];
                const int r = c->raw != 0 ? s_sas_rev_out[2u * SAS_REV_GRAIN + f] : s_sas_rev_out[2u * f + 1u];
                uint32_t *hash = &w[8u + g / 8u];
                *hash = (*hash ^ ((uint32_t)(uint16_t)l | (uint32_t)(uint16_t)r << 16)) * 16777619u;
                frames[2u * f] = (short)l;
                frames[2u * f + 1u] = (short)r;
                if (l == 0 && r == 0) continue;
                if (w[3] == SAS_REV_NONE) w[3] = g * SAS_REV_GRAIN + f;
                w[4] = g * SAS_REV_GRAIN + f;
                if ((l < 0 ? -l : l) > most[0]) most[0] = l < 0 ? -l : l;
                if ((r < 0 ? -r : r) > most[1]) most[1] = r < 0 ? -r : r;
            }
            for (uint32_t b = 0; b < SAS_REV_GRAIN / SAS_REV_BLOCK && w[6] < 4096u; b++) {
                room = room && sas_rev_put_block(frames + 2u * SAS_REV_BLOCK * b);
                if (!room) break;
                w[6] += SAS_REV_BLOCK;
            }
        }
        sas_rev_put_silence();
        w[7] = (uint32_t)most[0] | (uint32_t)most[1] << 16;
    }
    (void)snprintf(case_id, sizeof(case_id), SAS_REV_CASE "-%s", c->name);
    sas_rev_record(emulated, case_id, ok, w, SAS_REV_WORDS);
    sas_rev_flush(emulated);
}
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_VOICE
#define SAS_VOICE_PCM_SAMPLES 512u
static short s_sas_voice_pcm[SAS_VOICE_PCM_SAMPLES] __attribute__((aligned(64)));
static unsigned char s_sas_voice_flat[SAS_REV_VAG_BLOCKS * 16u] __attribute__((aligned(64)));

/* The sounds: a VAG of 64 blocks that goes round, its nibbles from a generator, every fifth block with the next of
   the predictors 0 to 4; the first 10 blocks of it, played once; a level of 0x7000 that goes round; 512 samples of PCM
   from the same generator, once round from sample 200 and once played once (300 samples). */
enum { SAS_VOICE_VAG, SAS_VOICE_VAG_ONCE, SAS_VOICE_FLAT, SAS_VOICE_PCM, SAS_VOICE_PCM_ONCE, SAS_VOICE_NOISE };
static uint32_t s_sas_voice_seed;
static uint32_t sas_voice_random(void) {
    s_sas_voice_seed = s_sas_voice_seed * 1103515245u + 12345u;
    return s_sas_voice_seed >> 16;
}

static void sas_voice_sounds(void) {
    s_sas_voice_seed = 5653u;
    for (uint32_t b = 0; b < SAS_REV_VAG_BLOCKS; b++) {
        unsigned char *random = s_sas_rev_vag + b * 16u, *flat = s_sas_voice_flat + b * 16u;
        const unsigned char mark = b == 0u ? 0x06 : (b + 1u == SAS_REV_VAG_BLOCKS ? 0x03 : 0x00);
        random[0] = (unsigned char)((b / 5u % 5u) << 4 | (b / 5u % 5u != 0u ? 3u : 1u));
        flat[0] = 0x00;
        random[1] = flat[1] = mark;
        for (uint32_t i = 2u; i < 16u; i++) {
            random[i] = (unsigned char)sas_voice_random();
            flat[i] = 0x77;
        }
    }
    for (uint32_t i = 0; i < SAS_VOICE_PCM_SAMPLES; i++) s_sas_voice_pcm[i] = (short)sas_voice_random();
    sceKernelDcacheWritebackInvalidateAll();
}

static int sas_voice_set(int voice, int sound) {
    if (sound == SAS_VOICE_VAG)
        return __sceSasSetVoice(&s_sas_rev_core, voice, s_sas_rev_vag, (int)sizeof(s_sas_rev_vag), 1);
    if (sound == SAS_VOICE_VAG_ONCE) return __sceSasSetVoice(&s_sas_rev_core, voice, s_sas_rev_vag, 160, 0);
    if (sound == SAS_VOICE_FLAT)
        return __sceSasSetVoice(&s_sas_rev_core, voice, s_sas_voice_flat, (int)sizeof(s_sas_voice_flat), 1);
    if (sound == SAS_VOICE_PCM)
        return __sceSasSetVoicePCM(&s_sas_rev_core, voice, s_sas_voice_pcm, (int)SAS_VOICE_PCM_SAMPLES, 200);
    if (sound == SAS_VOICE_PCM_ONCE) return __sceSasSetVoicePCM(&s_sas_rev_core, voice, s_sas_voice_pcm, 300, -1);
    return __sceSasSetNoise(&s_sas_rev_core, voice, 56);
}

/* What is done to voice 0 before a grain, or to voice 1 where it says so. */
enum { SAS_VOICE_END, SAS_VOICE_PAUSE, SAS_VOICE_RESUME, SAS_VOICE_OFF, SAS_VOICE_ON, SAS_VOICE_PITCH, SAS_VOICE_LEVEL,
       SAS_VOICE_SOUND, SAS_VOICE_SECOND };
typedef struct {
    unsigned char grain, what;
    unsigned short value;
} SasVoiceStep;

/* The curves and rates of the four phases and the sustain level; attack 9 stands for SetSimpleADSR with the two words. */
typedef struct {
    int curve[4], rate[4], level;
} SasVoiceEnvelope;
static const SasVoiceEnvelope k_sas_voice_envelopes[] = {
    {{0, 1, 1, 1}, {0x40000000, 0x00100000, 0, 0x00200000}, 0x40000000},          /* 0: held at the top */
    {{0, 1, 1, 1}, {0x40000000, 0x01000000, 0, 0x00200000}, 0x12345678},          /* 1: held at an odd height */
    {{2, 1, 1, 1}, {0x00180000, 0x00100000, 0, 0x00200000}, 0x40000000},          /* 2: a bent attack */
    {{4, 1, 1, 1}, {0x00800000, 0x00100000, 0, 0x00200000}, 0x40000000},          /* 3: an exponential attack */
    {{0, 3, 3, 3}, {0x40000000, 0x00800000, 0x00200000, 0x00800000}, 0x20000000}, /* 4: exponential falls */
    {{0, 1, 0, 3}, {0x40000000, 0x40000000, 0x00080000, 0x00080000}, 0x10000000}, /* 5: rises in the sustain */
    {{0, 5, 5, 5}, {0x40000000, 0x30000000, 0x18000000, 0x08000000}, 0x20000000}, /* 6: direct heights */
    {{9, 0, 0, 0}, {0x30fb, 0x102c, 0, 0}, 0},                                    /* 7: pair p1 of sas-adsr */
};

typedef struct {
    const char *name;
    int sound, pitch, left, right, envelope;
    uint32_t grains, every, frames;   /* `every`: a height after so many grains */
    SasVoiceStep steps[7];
} SasVoiceCell;
#define SAS_VOICE_PLAIN(name, sound, pitch) {name, sound, pitch, 0x1000, 0, 0, 6u, 1u, 1536u, {{0u, 0u, 0u}}}
#define SAS_VOICE_CURVE(name, envelope, grains, every, ...)                                                         \
    {name, SAS_VOICE_FLAT, 0x1000, 0x1000, 0, envelope, grains, every, 4096u, {__VA_ARGS__}}
#define SAS_VOICE_CHANGE(name, sound, ...) {name, sound, 0x1000, 0x1000, 0, 0, 10u, 1u, 2560u, {__VA_ARGS__}}
static const SasVoiceCell k_sas_voice_cells[] = {
    SAS_VOICE_PLAIN("vag-p1000", SAS_VOICE_VAG, 0x1000), SAS_VOICE_PLAIN("vag-p0333", SAS_VOICE_VAG, 0x0333),
    SAS_VOICE_PLAIN("vag-p0800", SAS_VOICE_VAG, 0x0800), SAS_VOICE_PLAIN("vag-p0fff", SAS_VOICE_VAG, 0x0fff),
    SAS_VOICE_PLAIN("vag-p1001", SAS_VOICE_VAG, 0x1001), SAS_VOICE_PLAIN("vag-p1800", SAS_VOICE_VAG, 0x1800),
    SAS_VOICE_PLAIN("vag-p2a00", SAS_VOICE_VAG, 0x2a00), SAS_VOICE_PLAIN("vag-p3abc", SAS_VOICE_VAG, 0x3abc),
    SAS_VOICE_PLAIN("vag-p4000", SAS_VOICE_VAG, 0x4000),
    SAS_VOICE_PLAIN("pcm-p1000", SAS_VOICE_PCM, 0x1000), SAS_VOICE_PLAIN("pcm-p0555", SAS_VOICE_PCM, 0x0555),
    SAS_VOICE_PLAIN("pcm-p0c00", SAS_VOICE_PCM, 0x0c00), SAS_VOICE_PLAIN("pcm-p1800", SAS_VOICE_PCM, 0x1800),
    SAS_VOICE_PLAIN("once-vag-p1000", SAS_VOICE_VAG_ONCE, 0x1000), SAS_VOICE_PLAIN("once-vag-p0555", SAS_VOICE_VAG_ONCE, 0x0555),
    SAS_VOICE_PLAIN("once-vag-p1800", SAS_VOICE_VAG_ONCE, 0x1800), SAS_VOICE_PLAIN("once-pcm-p1000", SAS_VOICE_PCM_ONCE, 0x1000),
    SAS_VOICE_PLAIN("once-pcm-p0c00", SAS_VOICE_PCM_ONCE, 0x0c00),
    {"volume-odd", SAS_VOICE_VAG, 0x1000, 0x0333, -0x0333, 0, 3u, 1u, 768u, {{0u, 0u, 0u}}},
    {"volume-small", SAS_VOICE_VAG, 0x1000, 1, -1, 0, 3u, 1u, 768u, {{0u, 0u, 0u}}},
    {"volume-height", SAS_VOICE_VAG, 0x1000, 0x0fff, -0x0abc, 1, 4u, 1u, 1024u, {{0u, 0u, 0u}}},
    SAS_VOICE_CURVE("curve-bent", 2, 32u, 1u, {24u, SAS_VOICE_OFF, 0u}),
    SAS_VOICE_CURVE("curve-exp-attack", 3, 32u, 1u, {24u, SAS_VOICE_OFF, 0u}),
    SAS_VOICE_CURVE("curve-exp-falls", 4, 64u, 1u, {40u, SAS_VOICE_OFF, 0u}),
    SAS_VOICE_CURVE("curve-rise-exp-release", 5, 512u, 8u, {8u, SAS_VOICE_OFF, 0u}),
    SAS_VOICE_CURVE("curve-direct", 6, 16u, 1u, {8u, SAS_VOICE_OFF, 0u}),
    SAS_VOICE_CURVE("curve-p1", 7, 1024u, 16u, {200u, SAS_VOICE_OFF, 0u}),
    SAS_VOICE_CHANGE("pause", SAS_VOICE_VAG, {2u, SAS_VOICE_PAUSE, 0u}, {4u, SAS_VOICE_RESUME, 0u}, {6u, SAS_VOICE_PAUSE, 0u},
                     {6u, SAS_VOICE_RESUME, 0u}),
    SAS_VOICE_CHANGE("pause-flat", SAS_VOICE_FLAT, {2u, SAS_VOICE_PAUSE, 0u}, {4u, SAS_VOICE_RESUME, 0u}),
    SAS_VOICE_CHANGE("pause-release", SAS_VOICE_FLAT, {2u, SAS_VOICE_OFF, 0u}, {3u, SAS_VOICE_PAUSE, 0u},
                     {5u, SAS_VOICE_RESUME, 0u}),
    SAS_VOICE_CHANGE("off", SAS_VOICE_VAG, {2u, SAS_VOICE_OFF, 0u}, {3u, SAS_VOICE_OFF, 0u}),
    SAS_VOICE_CHANGE("again-in-release", SAS_VOICE_VAG, {2u, SAS_VOICE_OFF, 0u}, {3u, SAS_VOICE_ON, 0u}),
    SAS_VOICE_CHANGE("again-at-once", SAS_VOICE_VAG, {2u, SAS_VOICE_OFF, 0u}, {2u, SAS_VOICE_ON, 0u}),
    SAS_VOICE_CHANGE("again-after-end", SAS_VOICE_VAG_ONCE, {4u, SAS_VOICE_ON, 0u}, {5u, SAS_VOICE_OFF, 0u},
                     {5u, SAS_VOICE_ON, 0u}),
    SAS_VOICE_CHANGE("pitch", SAS_VOICE_VAG, {2u, SAS_VOICE_PITCH, 0x0900u}, {4u, SAS_VOICE_PITCH, 0u},
                     {5u, SAS_VOICE_PITCH, 0x1700u}, {7u, SAS_VOICE_PITCH, 0x1000u}),
    SAS_VOICE_CHANGE("volume", SAS_VOICE_FLAT, {2u, SAS_VOICE_LEVEL, 0x0400u}, {4u, SAS_VOICE_LEVEL, 0u},
                     {5u, SAS_VOICE_LEVEL, 0x1000u}),
    SAS_VOICE_CHANGE("sound-vag", SAS_VOICE_VAG, {2u, SAS_VOICE_SOUND, SAS_VOICE_VAG_ONCE}, {4u, SAS_VOICE_OFF, 0u},
                     {5u, SAS_VOICE_ON, 0u}),
    SAS_VOICE_CHANGE("sound-pcm", SAS_VOICE_VAG, {2u, SAS_VOICE_SOUND, SAS_VOICE_PCM_ONCE}, {4u, SAS_VOICE_ON, 0u}),
    SAS_VOICE_CHANGE("sound-over-pcm", SAS_VOICE_PCM, {2u, SAS_VOICE_SOUND, SAS_VOICE_VAG_ONCE}, {4u, SAS_VOICE_ON, 0u}),
    SAS_VOICE_CHANGE("two-flat", SAS_VOICE_FLAT, {2u, SAS_VOICE_SECOND, SAS_VOICE_FLAT}),
    SAS_VOICE_CHANGE("two-noise", SAS_VOICE_NOISE, {2u, SAS_VOICE_SECOND, SAS_VOICE_NOISE}, {5u, SAS_VOICE_OFF, 0u},
                     {5u, SAS_VOICE_ON, 0u}, {7u, SAS_VOICE_PAUSE, 0u}, {8u, SAS_VOICE_RESUME, 0u}),
};

static int sas_voice_envelope(int voice, const SasVoiceEnvelope *e) {
    if (e->curve[0] == 9) return __sceSasSetSimpleADSR(&s_sas_rev_core, voice, (uint32_t)e->rate[0], (uint32_t)e->rate[1]);
    int rc = __sceSasSetADSRmode(&s_sas_rev_core, voice, PSP_SAS_ADSR_EVERYTHING, (PspSasADSRCurveModes)e->curve[0],
                                 (PspSasADSRCurveModes)e->curve[1], (PspSasADSRCurveModes)e->curve[2],
                                 (PspSasADSRCurveModes)e->curve[3]);
    if (rc == 0) {
        rc = __sceSasSetADSR(&s_sas_rev_core, voice, PSP_SAS_ADSR_EVERYTHING, e->rate[0], e->rate[1], e->rate[2],
                             e->rate[3]);
    }
    if (rc == 0) rc = __sceSasSetSL(&s_sas_rev_core, voice, e->level);
    return rc;
}

static int sas_voice_step(const SasVoiceStep *s) {
    const int value = (int)s->value;
    switch (s->what) {
    case SAS_VOICE_PAUSE: return __sceSasSetPause(&s_sas_rev_core, 1, 1);
    case SAS_VOICE_RESUME: return __sceSasSetPause(&s_sas_rev_core, 1, 0);
    case SAS_VOICE_OFF: return __sceSasSetKeyOff(&s_sas_rev_core, 0);
    case SAS_VOICE_ON: return __sceSasSetKeyOn(&s_sas_rev_core, 0);
    case SAS_VOICE_PITCH: return __sceSasSetPitch(&s_sas_rev_core, 0, value);
    case SAS_VOICE_LEVEL: return __sceSasSetVolume(&s_sas_rev_core, 0, value, 0, 0, 0);
    case SAS_VOICE_SOUND: return sas_voice_set(0, value);
    default: break;
    }
    /* A second voice, heard on both sides where it is a level and on the right alone where it is noise. */
    int rc = sas_voice_set(1, value);
    if (rc == 0) rc = __sceSasSetVolume(&s_sas_rev_core, 1, value == SAS_VOICE_FLAT ? 0x1000 : 0, 0x1000, 0, 0);
    if (rc == 0) rc = sas_voice_envelope(1, &k_sas_voice_envelopes[0]);
    if (rc == 0) rc = __sceSasSetKeyOn(&s_sas_rev_core, 1);
    return rc;
}

static void sas_voice_cell(int emulated, int ok, const SasVoiceCell *c) {
    static uint32_t heights[SAS_REV_STREAM_WORDS];
    char case_id[56];
    uint32_t w[SAS_REV_WORDS];
    int most[2] = {0, 0}, room = 1;
    memset(w, 0, sizeof(w));
    memset(heights, 0, sizeof(heights));
    if (ok && sas_rev_late()) {
        w[1] = SAS_REV_LATE;
    } else if (ok) {
        uint32_t next = 0;
        sas_rev_flush(emulated);
        probe_step(emulated, SAS_REV_CASE, c->name);
        sas_rev_note(w, 1u, sas_rev_init());
        sas_rev_note(w, 2u, sas_voice_set(0, c->sound));
        sas_rev_note(w, 3u, __sceSasSetVolume(&s_sas_rev_core, 0, c->left, c->right, 0, 0));
        sas_rev_note(w, 4u, sas_voice_envelope(0, &k_sas_voice_envelopes[c->envelope]));
        sas_rev_note(w, 5u, __sceSasSetPitch(&s_sas_rev_core, 0, c->pitch));
        sas_rev_note(w, 9u, __sceSasSetKeyOn(&s_sas_rev_core, 0));
        w[3] = w[4] = SAS_REV_NONE;
        w[5] = s_sas_rev_bits;
        w[8] = 2166136261u;
        for (uint32_t g = 0; g < c->grains; g++) {
            for (; next < 7u && c->steps[next].what != SAS_VOICE_END && c->steps[next].grain == g; next++)
                w[9u + next] = (uint32_t)sas_voice_step(&c->steps[next]);
            const int rc = __sceSasCore(&s_sas_rev_core, s_sas_rev_out);
            if (rc != 0 && w[2] == 0u) w[2] = (uint32_t)rc;
            if ((g + 1u) % c->every == 0u && g / c->every < SAS_REV_STREAM_WORDS)
                heights[g / c->every] = (uint32_t)__sceSasGetEnvelopeHeight(&s_sas_rev_core, 0);
            for (uint32_t f = 0; f < SAS_REV_GRAIN; f++) {
                const int l = s_sas_rev_out[2u * f], r = s_sas_rev_out[2u * f + 1u];
                w[8] = (w[8] ^ ((uint32_t)(uint16_t)l | (uint32_t)(uint16_t)r << 16)) * 16777619u;
                if (l == 0 && r == 0) continue;
                if (w[3] == SAS_REV_NONE) w[3] = g * SAS_REV_GRAIN + f;
                w[4] = g * SAS_REV_GRAIN + f;
                if ((l < 0 ? -l : l) > most[0]) most[0] = l < 0 ? -l : l;
                if ((r < 0 ? -r : r) > most[1]) most[1] = r < 0 ? -r : r;
            }
            for (uint32_t b = 0; b < SAS_REV_GRAIN / SAS_REV_BLOCK && w[6] < c->frames; b++) {
                room = room && sas_rev_put_block(s_sas_rev_out + 2u * SAS_REV_BLOCK * b);
                if (!room) break;
                w[6] += SAS_REV_BLOCK;
            }
        }
        sas_rev_put_silence();
        w[7] = (uint32_t)most[0] | (uint32_t)most[1] << 16;
    }
    (void)snprintf(case_id, sizeof(case_id), SAS_REV_CASE "-%s", c->name);
    sas_rev_record(emulated, case_id, ok, w, SAS_REV_WORDS);
    (void)snprintf(case_id, sizeof(case_id), SAS_REV_CASE "-%s-h", c->name);
    sas_rev_record(emulated, case_id, ok, heights, SAS_REV_STREAM_WORDS);
    sas_rev_flush(emulated);
}
#else
#define SAS_REV_PAR(name, type, delay, feedback)                                                                    \
    {name, type, delay, feedback, 0x1000, 0x1000, 0, 1, 0, 0, 0x1000, 0x0800, SAS_REV_CLICK, 32768u, SAS_REV_KEEP}
#define SAS_REV_PARS(t, type)                                                                                       \
    SAS_REV_PAR(t "-d000-f000", type, 0, 0), SAS_REV_PAR(t "-d000-f064", type, 0, 64),                              \
    SAS_REV_PAR(t "-d000-f127", type, 0, 127), SAS_REV_PAR(t "-d001-f000", type, 1, 0),                             \
    SAS_REV_PAR(t "-d001-f064", type, 1, 64), SAS_REV_PAR(t "-d001-f127", type, 1, 127),                            \
    SAS_REV_PAR(t "-d032-f000", type, 32, 0), SAS_REV_PAR(t "-d032-f064", type, 32, 64),                            \
    SAS_REV_PAR(t "-d032-f127", type, 32, 127), SAS_REV_PAR(t "-d064-f000", type, 64, 0),                           \
    SAS_REV_PAR(t "-d064-f127", type, 64, 127), SAS_REV_PAR(t "-d127-f000", type, 127, 0),                          \
    SAS_REV_PAR(t "-d127-f064", type, 127, 64), SAS_REV_PAR(t "-d127-f127", type, 127, 127)
/* No samples, the hashes tell whether the delay and the feedback matter: compare with <type>-l of sas-rev. */
#define SAS_REV_ANY(t, type)                                                                                        \
    {t "-any-low", type, 0, 0, 0x1000, 0x1000, 0, 1, 0, 0, 0x1000, 0, SAS_REV_CLICK, 0u, SAS_REV_KEEP},               \
    {t "-any-high", type, 127, 127, 0x1000, 0x1000, 0, 1, 0, 0, 0x1000, 0, SAS_REV_CLICK, 0u, SAS_REV_KEEP}
#define SAS_REV_SWITCH(name, type, dry, wet)                                                                        \
    {name, type, 64, 64, 0x1000, 0x1000, dry, wet, 0x1000, 0x0800, 0x1000, 0, SAS_REV_CLICK, 1536u, SAS_REV_KEEP}
#define SAS_REV_LIKE(name, type, evol_l, evol_r, right, sound, frames, change)                                      \
    {name, type, 64, 64, evol_l, evol_r, 0, 1, 0, 0, 0x1000, right, sound, frames, change}
static const SasRevCell k_sas_rev_cells[] = {
    SAS_REV_PARS("t6", 6), SAS_REV_PARS("t7", 7),
    SAS_REV_ANY("t0", 0), SAS_REV_ANY("t1", 1), SAS_REV_ANY("t2", 2), SAS_REV_ANY("t3", 3), SAS_REV_ANY("t4", 4),
    SAS_REV_ANY("t5", 5), SAS_REV_ANY("t8", 8),
    SAS_REV_LIKE("evol-half", 0, 0x0800, 0x0400, 0, SAS_REV_CLICK, 2048u, SAS_REV_KEEP),
    SAS_REV_LIKE("evol-left", 0, 0x1000, 0, 0, SAS_REV_CLICK, 2048u, SAS_REV_KEEP),
    SAS_REV_LIKE("evol-one", 0, 1, 1, 0, SAS_REV_CLICK, 2048u, SAS_REV_KEEP),
    SAS_REV_SWITCH("switch-t0-none", 0, 0, 0), SAS_REV_SWITCH("switch-t0-dry", 0, 1, 0),
    SAS_REV_SWITCH("switch-t0-wet", 0, 0, 1), SAS_REV_SWITCH("switch-t0-both", 0, 1, 1),
    SAS_REV_SWITCH("switch-off-none", -1, 0, 0), SAS_REV_SWITCH("switch-off-dry", -1, 1, 0),
    SAS_REV_SWITCH("switch-off-wet", -1, 0, 1), SAS_REV_SWITCH("switch-off-both", -1, 1, 1),
    SAS_REV_LIKE("later-t0", 0, 0x1000, 0x1000, 0, SAS_REV_CLICK_LATER, 3072u, SAS_REV_KEEP),
    SAS_REV_LIKE("later-t4", 4, 0x1000, 0x1000, 0, SAS_REV_CLICK_LATER, 3072u, SAS_REV_KEEP),
    SAS_REV_LIKE("later-t6", 6, 0x1000, 0x1000, 0, SAS_REV_CLICK_LATER, 8192u, SAS_REV_KEEP),
    SAS_REV_LIKE("small-t0", 0, 0x1000, 0x1000, 0, SAS_REV_SMALL, 4096u, SAS_REV_KEEP),
    SAS_REV_LIKE("small-t4", 4, 0x1000, 0x1000, 0, SAS_REV_SMALL, 4096u, SAS_REV_KEEP),
    SAS_REV_LIKE("level-t0", 0, 0x1000, 0x1000, 0, SAS_REV_LEVEL, 4096u, SAS_REV_KEEP),
    SAS_REV_LIKE("level-t4", 4, 0x1000, 0x1000, 0, SAS_REV_LEVEL, 4096u, SAS_REV_KEEP),
    SAS_REV_LIKE("level-t8", 8, 0x1000, 0x1000, 0, SAS_REV_LEVEL, 4096u, SAS_REV_KEEP),
    SAS_REV_LIKE("again-t4", 4, 0x1000, 0x1000, 0, SAS_REV_CLICK, 4096u, SAS_REV_SAME_TYPE),
    SAS_REV_LIKE("other-t4", 4, 0x1000, 0x1000, 0, SAS_REV_CLICK, 4096u, SAS_REV_OTHER_TYPE),
    SAS_REV_LIKE("dry-t4", 4, 0x1000, 0x1000, 0, SAS_REV_CLICK, 4096u, SAS_REV_DRY_AFTER),
    SAS_REV_LIKE("loud-t0", 0, 0x1000, 0x1000, 0x1000, SAS_REV_LOUD, 4096u, SAS_REV_KEEP),
};

static void sas_rev_noise(int emulated, int ok, int value) {
    char case_id[56];
    uint32_t w[SAS_REV_WORDS];
    memset(w, 0, sizeof(w));
    for (uint32_t i = 5u; ok && i < SAS_REV_WORDS; i++) w[i] = SAS_REV_NONE;
    if (ok && sas_rev_late()) {
        w[1] = SAS_REV_LATE;
    } else if (ok) {
        int last = 0;
        if (value % 8 == 0) {
            sas_rev_flush(emulated);
            (void)snprintf(case_id, sizeof(case_id), "noise-%02d", value);
            probe_step(emulated, SAS_REV_CASE, case_id);
        }
        sas_rev_note(w, 1u, sas_rev_init());
        sas_rev_note(w, 2u, __sceSasSetNoise(&s_sas_rev_core, 0, value));
        sas_rev_note(w, 3u, __sceSasSetVolume(&s_sas_rev_core, 0, 0x1000, 0x1000, 0, 0));
        sas_rev_note(w, 4u, sas_rev_envelope(0));
        sas_rev_note(w, 9u, __sceSasSetKeyOn(&s_sas_rev_core, 0));
        for (uint32_t g = 0; g < 640u && w[3] < 11u; g++) {
            const int rc = __sceSasCore(&s_sas_rev_core, s_sas_rev_out);
            if (rc != 0 && w[2] == 0u) w[2] = (uint32_t)rc;
            for (uint32_t f = 0; f < SAS_REV_GRAIN; f++, w[4]++) {
                const int v = s_sas_rev_out[2u * f];
                if (v != last && w[3]++ < 11u) w[4u + w[3]] = w[4];
                last = v;
            }
        }
    }
    (void)snprintf(case_id, sizeof(case_id), SAS_REV_CASE "-noise-%02d", value);
    sas_rev_record(emulated, case_id, ok, w, SAS_REV_WORDS);
}
#endif

static void run_sas_rev(int emulated) {
    uint32_t load[4] = {0u, 0u, 0u, 0u};
    probe_step(emulated, SAS_REV_CASE, "load-avcodec");
    load[0] = (uint32_t)sceUtilityLoadAvModule(PSP_AV_MODULE_AVCODEC);
    probe_step(emulated, SAS_REV_CASE, "load-sascore");
    load[1] = (uint32_t)sceUtilityLoadAvModule(PSP_AV_MODULE_SASCORE);
    const int sascore_ok = load[1] == 0u;
    if (sascore_ok) {
        probe_step(emulated, SAS_REV_CASE, "init");
        load[2] = (uint32_t)sas_rev_init();
        load[3] = (uint32_t)__sceSasGetGrain(&s_sas_rev_core);
    }
    s_sas_rev_start = sceKernelGetSystemTimeLow();
    sas_rev_record(emulated, SAS_REV_CASE "-load", 1, load, 4u);
#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_VOICE
    sas_voice_sounds();
    for (uint32_t i = 0; i < sizeof(k_sas_voice_cells) / sizeof(k_sas_voice_cells[0]); i++)
        sas_voice_cell(emulated, sascore_ok, &k_sas_voice_cells[i]);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_EFFECT
    for (uint32_t i = 0; i < sizeof(k_sas_effect_cells) / sizeof(k_sas_effect_cells[0]); i++)
        sas_effect_cell(emulated, sascore_ok, &k_sas_effect_cells[i]);
#else
    for (uint32_t i = 0; i < sizeof(k_sas_rev_cells) / sizeof(k_sas_rev_cells[0]); i++)
        sas_rev_cell(emulated, sascore_ok, &k_sas_rev_cells[i]);
#endif
#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_REV_SET
    for (int value = 63; value >= 0; value--) sas_rev_noise(emulated, sascore_ok, value);
#endif
    sas_rev_flush(emulated);
    probe_step(emulated, SAS_REV_CASE, "stream");
    sas_rev_send_stream(emulated, sascore_ok);
    const uint32_t done[1] = {s_sas_rev_records};
    /* PASS: the run completed. It is not a correctness verdict. */
    sas_rev_record(emulated, SAS_REV_CASE "-done", sascore_ok, done, 1u);
    sas_rev_flush(emulated);
    /* Unload what this case loaded, newest first, as sas-key does. No SAS call follows. */
    if (sascore_ok) {
        probe_step(emulated, SAS_REV_CASE, "unload-sascore");
        (void)sceUtilityUnloadAvModule(PSP_AV_MODULE_SASCORE);
    }
    if (load[0] == 0u) {
        probe_step(emulated, SAS_REV_CASE, "unload-avcodec");
        (void)sceUtilityUnloadAvModule(PSP_AV_MODULE_AVCODEC);
    }
    probe_step(emulated, SAS_REV_CASE, "park");
    probe_teardown(emulated);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_VCODEC_WORDS
#include <psputility_avmodules.h>
/* #286 (W-LLE-1): the words the firmware's own Media Engine boundary writes, so hle_videocodec.c can
   turn JPCSP's values into measured ones. A disc mpeg.prx calls sceVideocodec, sceMpegbase and
   sceAudiocodec; this case calls the same exports after sceUtilityLoadAvModule(AVCODEC, MPEGBASE),
   the way run_mpeg_ycbcr does, and unloads both at the end. Every input is synthetic and held in
   memory: three Main profile IDRs per context. Start with grey, then one coloured block,
   then the three blocks of case 262 at 480 and 464 pixels wide. Nothing is written but the case's host0 log; no PSMF, no Memory Stick file.

   The context is the one sceMpegCreate hands the library: a zeroed block whose word at +16 points at
   a zeroed output struct (Open writes through it), plus at +44, +48 and +80 the zeroed structs the
   decode fills (+60 holds 4). A wholly zero context, +16 included, would be a null write in the
   firmware, so the zero-fill cells point +16 at a zeroed struct and nothing else.

   One bounded wait per call: each firmware call runs on a helper thread and the main thread waits at
   most VCW_CALL_TIMEOUT_US for it. A call that does not return wedges the case: the helper is
   terminated, every later call is skipped (its records keep their shape, status SKIP) and the modules
   stay loaded, which the vc-unload record states. That is the only path that does not release what
   it acquired. A step marker is written before every call.

   Records (test_id PSP-VCODEC-001; status PASS: the call ran and was recorded, whatever it returned;
   SKIP: it was not made and every word is zero; result= is the call's return value). A step record
   is 34 words: out0 the return, out1 the call-to-return time in microseconds
   (sceKernelGetSystemTimeLow, taken around the call on the helper thread), out2..out33 32 context
   words. The stream is the fixed sequence parse_golden registers for vcodec-words.
   - vc-load (5 words): LoadAvModule(AVCODEC), LoadAvModule(MPEGBASE), both loaded, the semaphore.
   - vc-t0-<step>-c0..c2 and vc-t1-... for step open, edram, init, setmem (item 1): a zeroed 96-word
     context, then Open, GetEDRAM, Init and SetMemory in turn, the whole 96 words after each call in
     three 32-word chunks, for codec type 0 and type 1; then vc-tT-stop, -release and -delete (a step
     record of words 0..31 each). Type 0 runs first, type 1 after the decode contexts.
   - vc-dW-input (9 words: macroblock width and height, the three AU sizes and FNV-1a hashes, the ES
     physical address), then the context of sceMpegCreate for grey, one, d480 (480x272) and d464 (464x272,
     width bit 0x10 set): vc-dW-open, -edram, -init and -setmem (step records, words 0..31); words
     +64, +68, +72, +76 are the picture size, 2 and 0 before SetMemory. Then for AU a0, a1, a2 of
     the stream (items 2 and 3): the AU is copied to the ES buffer, ctx+36 is its physical address and
     ctx+40 its size, sceVideocodecDecode(ctx, 0) runs, and vc-dW-aK-ctx (step record), -b2 (32 words
     at ctx+16), -yuv (48 words at ctx+44), -b3 (32 words at ctx+48), -sei (48 words at ctx+80) and
     -bands (the 8 band addresses, then per band: readable, FNV-1a of its bytes, non-zero byte
     count) follow. Read only user RAM or VRAM through the uncached mirror. At 464, use the
     shorter lengths from vc_band_bytes in hle_videocodec.c and zero the unused dump slots.
     For d480 and d464 the first readable picture follows in chunks of 120 words
     (vc-dW-source names the decode call, vc-dW-a0-bB-cNN holds the bytes).
   - Between the d480 AUs and its teardown (item 4): vc-csc-init (CscInit(512): the return and time;
     the coefficient registers are not readable from user mode, so their effect is read from the
     output instead), vc-csc-struct (the 12-word SceMp4AvcCscStruct handed to CscAvc, then which AU
     it came from, then the raw reported picture width and height), and for pixel mode 0..3:
     vc-csc-mM (10 words: the pixel-mode return, whether CscAvc
     ran, its return, time, bytes written and last byte written over the 512x272x4 destination
     which is first filled with 0x5a, and FNV-1a of each 2048-byte span of the first 8192 bytes), then
     vc-csc-mM-d00..d15, the first 8192 bytes (4 rows at 512 pixels of 8888) in 128-word records;
     then vc-csc-modes (the return of pixel mode 4 and of setting mode 3 again).
   - vc-dW-stop, -release and -delete: the teardown, each a step record (vcw_teardown says which
     acquiring call each one needs).
   - vc-t1-...: the type 1 cells of item 1.
   - vc-ac-1000, -1001, -1002, -1000-p5c5c and -1000-p5c28 (item 5): sceAudiocodecCheckNeedMem on a
     zeroed 65-word context for codec 0x1000, 0x1001 and 0x1002, then for 0x1000 with the 16-bit
     value 0x5c5c or 0x5c28 at byte 40 as sceMpegCreate leaves it: 67 words, out0 the return, out1
     the time, out2..out66 the 65 context words.
   - vc-unload (5 words: the two unload returns, wedged, helper-thread failures, loaded), vcodec-words-done
     (out0: the number of records before it). */
#define VCW_TEST_ID "PSP-VCODEC-001"
#define VCW_STEP "vcodec-words"
#define VCW_CTX_WORDS 96u
#define VCW_CTX_ALLOC 128u
#define VCW_CHUNK 32u
#define VCW_AUS 3u
#define VCW_AU_CAP 2048u
#define VCW_ES_CAP (256u * 1024u)
#define VCW_H_MBS 17u
#define VCW_CALL_TIMEOUT_US 8000000u
#define VCW_END_TIMEOUT_US 2000000u
#define VCW_TIMEOUT_RC 0x80ff0001
#define VCW_Y_BAND_BYTES 32640u
#define VCW_C_BAND_BYTES 16320u
#define VCW_BAND_CHUNK_WORDS 120u
#define VCW_RGB_STRIDE 512u
#define VCW_RGB_BYTES (VCW_RGB_STRIDE * 272u * 4u)
#define VCW_RGB_DUMP_BYTES 8192u
#define VCW_RGB_CHUNK_WORDS 128u
#define VCW_AC_WORDS 65u
#define VCW_MAX_OUT 128u
#define VCW_LINE_MAX 2800u
/* A word index in the context for a byte offset. */
#define VCW_W(off) ((off) / 4u)

/* PSPSDK's libpspvideocodec.a, libpspmpegbase.a and libpspaudiocodec.a are not linked: this case
   carries one complete import block per library instead, only the calls it makes, as run_mpeg_ycbcr
   does for sceMpeg. Library names and version words match the PSPSDK stubs (src/video/sceVideocodec.S,
   src/mpeg/sceMpegbase.S, src/audio/sceAudiocodec.S); each NID is the first four bytes, little-endian,
   of SHA-1 of the export name, which src/rt/nid_names.h also names (sceMpegbase_0530BE4E has no
   public name; its NID is not derived from one). Same layout as PSPSDK's pspimport.s. */
#define VCW_LIB(lib, flags)                                                   \
    ".set push\n\t"                                                           \
    ".section .rodata.sceResident, \"a\"\n\t"                                \
    ".word 0\n"                                                               \
    "__stub_modulestr_vcw_" #lib ":\n\t"                                     \
    ".asciz \"" #lib "\"\n\t"                                                \
    ".align 2\n\t"                                                            \
    ".section .lib.stub, \"a\", @progbits\n\t"                               \
    ".global __stub_module_vcw_" #lib "\n"                                   \
    "__stub_module_vcw_" #lib ":\n\t"                                        \
    ".word __stub_modulestr_vcw_" #lib "\n\t"                                \
    ".word " #flags "\n\t"                                                   \
    ".word 0x5\n\t"                                                           \
    ".word __executable_start\n\t"                                           \
    ".word __executable_start\n\t"                                           \
    ".set pop\n\t"
#define VCW_FUNC(lib, nid, name)                                              \
    ".set push\n\t.set noreorder\n\t"                                         \
    ".section .sceStub.text, \"ax\", @progbits\n\t"                          \
    ".globl " #name "\n\t.type " #name ", @function\n\t"                     \
    ".ent " #name ", 0\n" #name ":\n\t"                                      \
    ".word __stub_module_vcw_" #lib "\n\t.word " #nid "\n\t"                \
    ".end " #name "\n\t.size " #name ", .-" #name "\n\t"                     \
    ".section .rodata.sceNid, \"a\"\n\t"                                     \
    ".word " #nid "\n\t.set pop\n\t"
__asm__(
    VCW_LIB(sceVideocodec, 0x40090000)
    VCW_FUNC(sceVideocodec, 0xC01EC829, sceVideocodecOpen)
    VCW_FUNC(sceVideocodec, 0x2D31F5B1, sceVideocodecGetEDRAM)
    VCW_FUNC(sceVideocodec, 0x17099F0A, sceVideocodecInit)
    VCW_FUNC(sceVideocodec, 0x745A7B7A, sceVideocodecSetMemory)
    VCW_FUNC(sceVideocodec, 0xDBA273FA, sceVideocodecDecode)
    VCW_FUNC(sceVideocodec, 0xA2F0564E, sceVideocodecStop)
    VCW_FUNC(sceVideocodec, 0x4F160BF4, sceVideocodecReleaseEDRAM)
    VCW_FUNC(sceVideocodec, 0x307E6E1C, sceVideocodecDelete)
    VCW_LIB(sceMpegbase, 0x00090000)
    VCW_FUNC(sceMpegbase, 0x492B5E4B, sceMpegBaseCscInit)
    VCW_FUNC(sceMpegbase, 0x91929A21, sceMpegBaseCscAvc)
    VCW_FUNC(sceMpegbase, 0x0530BE4E, sceMpegbase_0530BE4E)
    VCW_LIB(sceAudiocodec, 0x40090000)
    VCW_FUNC(sceAudiocodec, 0x9D3F790C, sceAudiocodecCheckNeedMem)
    ".text\n");
int sceVideocodecOpen(uint32_t *ctx, int type);
int sceVideocodecGetEDRAM(uint32_t *ctx, int type);
int sceVideocodecInit(uint32_t *ctx, int type);
int sceVideocodecSetMemory(uint32_t *ctx, int type);
int sceVideocodecDecode(uint32_t *ctx, int type);
int sceVideocodecStop(uint32_t *ctx, int type);
int sceVideocodecReleaseEDRAM(uint32_t *ctx);
int sceVideocodecDelete(uint32_t *ctx, int type);
int sceMpegBaseCscInit(int width);
int sceMpegBaseCscAvc(void *rgb, void *unknown, int width, void *csc);
int sceMpegbase_0530BE4E(int mode);
int sceAudiocodecCheckNeedMem(uint32_t *ctx, int codec);

static uint32_t s_vcw_ctx[VCW_CTX_ALLOC] __attribute__((aligned(64)));
static uint32_t s_vcw_b2[64] __attribute__((aligned(64)));
static uint32_t s_vcw_yuv[64] __attribute__((aligned(64)));
static uint32_t s_vcw_b3[64] __attribute__((aligned(64)));
static uint32_t s_vcw_sei[64] __attribute__((aligned(64)));
static uint32_t s_vcw_csc[16] __attribute__((aligned(64)));
static uint32_t s_vcw_ac[80] __attribute__((aligned(64)));
static unsigned char s_vcw_au[VCW_AUS][VCW_AU_CAP] __attribute__((aligned(64)));
static unsigned char s_vcw_rbsp[VCW_AU_CAP] __attribute__((aligned(64)));
static unsigned char s_vcw_es[VCW_ES_CAP] __attribute__((aligned(64)));
static unsigned char s_vcw_rgb[VCW_RGB_BYTES] __attribute__((aligned(64)));
static uint32_t s_vcw_au_size[VCW_AUS];
static uint32_t s_vcw_au_fnv[VCW_AUS];
static char s_vcw_line[VCW_LINE_MAX];
static uint32_t s_vcw_records;
static int s_vcw_enabled;
static int s_vcw_wedged;
static int s_vcw_thread_failures;
static SceUID s_vcw_sema = -1;

/* ---- the synthetic stream: H.264 Main, level 2.1 ---------------------------- */

typedef struct {
    unsigned char *d;
    uint32_t cap, n, acc;
    int bits, over;
} VcwBits;
typedef struct {
    unsigned char *d;
    uint32_t cap, n;
    int over;
} VcwOut;

static void vcw_bit(VcwBits *w, int b) {
    w->acc = (w->acc << 1) | (uint32_t)(b & 1);
    if (++w->bits == 8) {
        if (w->n < w->cap) w->d[w->n++] = (unsigned char)w->acc;
        else w->over = 1;
        w->acc = 0;
        w->bits = 0;
    }
}

static void vcw_u(VcwBits *w, uint32_t v, int n) {
    for (int i = n - 1; i >= 0; i--) vcw_bit(w, (int)((v >> (unsigned)i) & 1u));
}

static void vcw_ue(VcwBits *w, uint32_t v) {
    const uint32_t x = v + 1u;
    int n = 0;
    for (uint32_t t = x; t; t >>= 1) n++;
    for (int i = 0; i < n - 1; i++) vcw_bit(w, 0);
    vcw_u(w, x, n);
}

static void vcw_pad(VcwBits *w) {
    while (w->bits) vcw_bit(w, 0);
}

static void vcw_trailing(VcwBits *w) {
    vcw_bit(w, 1);
    vcw_pad(w);
}

static void vcw_raw(VcwBits *w, const unsigned char *p, uint32_t n) {
    vcw_pad(w);
    if (w->n + n > w->cap) {
        w->over = 1;
        return;
    }
    memcpy(w->d + w->n, p, n);
    w->n += n;
}

static void vcw_byte_out(VcwOut *o, unsigned char b) {
    if (o->n < o->cap) o->d[o->n++] = b;
    else o->over = 1;
}

/* An Annex-B NAL unit: start code, header, the RBSP with emulation prevention. */
static void vcw_nal(VcwOut *o, unsigned char hdr, const VcwBits *rbsp) {
    vcw_byte_out(o, 0);
    vcw_byte_out(o, 0);
    vcw_byte_out(o, 0);
    vcw_byte_out(o, 1);
    vcw_byte_out(o, hdr);
    int zeros = 0;
    for (uint32_t i = 0; i < rbsp->n; i++) {
        const unsigned char b = rbsp->d[i];
        if (zeros >= 2 && b <= 3u) {
            vcw_byte_out(o, 3u);
            zeros = 0;
        }
        vcw_byte_out(o, b);
        zeros = b == 0 ? zeros + 1 : 0;
    }
}

/* ITU-T H.264 sections 7 and 9, Annex B. Match case 262's mv_access_unit (boot 416)
   at 480x272 with three plain blocks. Keep the other blocks small with DC prediction. */
static unsigned vcw_block(unsigned x, unsigned y, unsigned blocks) {
    if (blocks && !x && !y) return 1;
    if (blocks >= 2 && x == 1 && y == 1) return 2;
    return blocks == 3 && x == 6 && y == 6 ? 3 : 0;
}

static uint32_t vcw_build_au(unsigned char *dst, uint32_t cap, int picture, uint32_t w_mbs, uint32_t h_mbs,
                             unsigned blocks) {
    static const unsigned char aud[] = {0, 0, 0, 1, 0x09, 0x10};
    VcwOut out = {dst, cap, 0, 0};
    for (unsigned i = 0; i < sizeof(aud); i++) vcw_byte_out(&out, aud[i]);
    unsigned char small[64];
    VcwBits w = {small, sizeof(small), 0, 0, 0, 0};
    {
        vcw_u(&w, 77u, 8);          /* Main */
        vcw_u(&w, 0x40u, 8);
        vcw_u(&w, 21u, 8);          /* level 2.1 */
        vcw_ue(&w, 0u);             /* seq_parameter_set_id */
        vcw_ue(&w, 0u);             /* log2_max_frame_num_minus4 */
        vcw_ue(&w, 2u);             /* display in decode order */
        vcw_ue(&w, 1u);             /* max_num_ref_frames */
        vcw_bit(&w, 0);             /* gaps_in_frame_num_value_allowed_flag */
        vcw_ue(&w, w_mbs - 1u);     /* pic_width_in_mbs_minus1 */
        vcw_ue(&w, h_mbs - 1u);     /* pic_height_in_map_units_minus1 */
        vcw_bit(&w, 1);             /* frame_mbs_only_flag */
        vcw_bit(&w, 1);             /* direct_8x8_inference_flag */
        vcw_bit(&w, 0);             /* frame_cropping_flag */
        vcw_bit(&w, 0);             /* vui_parameters_present_flag */
        vcw_trailing(&w);
        vcw_nal(&out, 0x27, &w);
        w.n = 0;
        w.acc = 0;
        w.bits = 0;
        vcw_ue(&w, 0u);             /* pic_parameter_set_id */
        vcw_ue(&w, 0u);             /* seq_parameter_set_id */
        vcw_bit(&w, 0);             /* entropy_coding_mode_flag: CAVLC */
        vcw_bit(&w, 0);             /* bottom_field_pic_order_in_frame_present_flag */
        vcw_ue(&w, 0u);             /* num_slice_groups_minus1 */
        vcw_ue(&w, 0u);             /* num_ref_idx_l0_default_active_minus1 */
        vcw_ue(&w, 0u);             /* num_ref_idx_l1_default_active_minus1 */
        vcw_bit(&w, 0);             /* weighted_pred_flag */
        vcw_u(&w, 0u, 2);           /* weighted_bipred_idc */
        vcw_ue(&w, 0u);             /* pic_init_qp_minus26 */
        vcw_ue(&w, 0u);             /* pic_init_qs_minus26 */
        vcw_ue(&w, 0u);             /* chroma_qp_index_offset */
        vcw_bit(&w, 1);             /* deblocking_filter_control_present_flag */
        vcw_bit(&w, 0);             /* constrained_intra_pred_flag */
        vcw_bit(&w, 0);             /* redundant_pic_cnt_present_flag */
        vcw_trailing(&w);
        vcw_nal(&out, 0x28, &w);
    }
    VcwBits s = {s_vcw_rbsp, sizeof(s_vcw_rbsp), 0, 0, 0, 0};
    unsigned char pcm[256 + 64 + 64];
    vcw_ue(&s, 0u);                       /* first_mb_in_slice */
    vcw_ue(&s, 7u);                       /* slice_type: I */
    vcw_ue(&s, 0u);                       /* pic_parameter_set_id */
    vcw_u(&s, 0u, 4);                     /* frame_num */
    vcw_ue(&s, (uint32_t)(picture % 2));  /* idr_pic_id */
    vcw_bit(&s, 0);                       /* no_output_of_prior_pics_flag */
    vcw_bit(&s, 0);                       /* long_term_reference_flag */
    vcw_ue(&s, 0u);                       /* slice_qp_delta */
    vcw_ue(&s, 1u);                       /* disable deblocking */
    for (uint32_t mb = 0; mb < w_mbs * h_mbs; mb++) {
        const unsigned x = mb % w_mbs, y = mb / w_mbs;
        const unsigned block = vcw_block(x, y, blocks);
        if (block) {
            static const unsigned char colour[][2] = {{90, 200}, {170, 90}, {110, 60}};
            for (unsigned i = 0; i < 256; i++)
                pcm[i] = (unsigned char)(40 + 4 * (i % 16) + 6 * (i / 16) + picture);
            memset(pcm + 256, colour[block - 1][0], 64);
            memset(pcm + 320, colour[block - 1][1], 64);
            vcw_ue(&s, 25u);              /* I_PCM */
            vcw_raw(&s, pcm, sizeof(pcm));
        } else {
            vcw_ue(&s, 3u);               /* I_16x16 DC */
            vcw_ue(&s, 0u);               /* chroma DC */
            vcw_ue(&s, 0u);               /* mb_qp_delta */
            /* CAVLC: an adjacent PCM block counts as 16 coefficients. */
            if ((x && vcw_block(x - 1, y, blocks)) || (y && vcw_block(x, y - 1, blocks)))
                vcw_u(&s, 3u, 6);
            else
                vcw_bit(&s, 1);
        }
    }
    vcw_trailing(&s);
    vcw_nal(&out, 0x25, &s);
    return (out.over || w.over || s.over) ? 0u : out.n;
}

static uint32_t vcw_fnv(const volatile unsigned char *p, uint32_t n) {
    uint32_t hash = 2166136261u;
    for (uint32_t i = 0; i < n; i++) hash = (hash ^ p[i]) * 16777619u;
    return hash;
}

/* ---- records -------------------------------------------------------------------------------- */

static void vcw_record_status(int emulated, const char *case_id, const char *status, int has_result,
                              uint32_t result, const uint32_t *out, uint32_t n) {
    int used = has_result
                   ? snprintf(s_vcw_line, sizeof(s_vcw_line),
                              "NAKAGAWA_PSP_TEST schema=1 test_id=" VCW_TEST_ID
                              " case_id=%s status=%s result=0x%08x",
                              case_id, status, (unsigned int)result)
                   : snprintf(s_vcw_line, sizeof(s_vcw_line),
                              "NAKAGAWA_PSP_TEST schema=1 test_id=" VCW_TEST_ID " case_id=%s status=%s",
                              case_id, status);
    for (uint32_t i = 0; i < n && n <= VCW_MAX_OUT && used > 0 && used < (int)sizeof(s_vcw_line) - 24; i++)
        used += snprintf(s_vcw_line + used, sizeof(s_vcw_line) - (size_t)used, " out%u=0x%08x", (unsigned int)i,
                         (unsigned int)(out ? out[i] : 0u));
    if (used <= 0 || used >= (int)sizeof(s_vcw_line) - 2) return;
    s_vcw_line[used++] = '\n';
    s_vcw_line[used] = '\0';
    s_vcw_records++;
    probe_emit_durable(emulated, s_vcw_line, (size_t)used);
}

static void vcw_record(int emulated, const char *case_id, int ran, int rc, const uint32_t *out, uint32_t n) {
    vcw_record_status(emulated, case_id, ran ? "PASS" : "SKIP", 1, (uint32_t)(ran ? rc : 0),
                      ran ? out : NULL, n);
}

/* A step record: the return, the time, and 32 words of a block. */
static void vcw_step_record(int emulated, const char *case_id, int ran, int rc, uint32_t us,
                            const uint32_t *words) {
    uint32_t out[2u + VCW_CHUNK];
    out[0] = (uint32_t)rc;
    out[1] = us;
    for (uint32_t i = 0; i < VCW_CHUNK; i++) out[2u + i] = words ? words[i] : 0u;
    vcw_record(emulated, case_id, ran, rc, out, 2u + VCW_CHUNK);
}

/* ---- the bounded call ------------------------------------------------------------------------ */

enum {
    VCW_OP_OPEN = 1, VCW_OP_EDRAM, VCW_OP_INIT, VCW_OP_SETMEM, VCW_OP_DECODE, VCW_OP_STOP, VCW_OP_RELEASE,
    VCW_OP_DELETE, VCW_OP_CSCINIT, VCW_OP_CSCAVC, VCW_OP_PIXMODE, VCW_OP_NEEDMEM,
    VCW_OP_LOAD_AV, VCW_OP_LOAD_MB, VCW_OP_UNLOAD_MB, VCW_OP_UNLOAD_AV
};

typedef struct {
    int op;
    uint32_t *ctx;
    int arg;
    void *dest;
    void *csc;
    volatile int rc;
    volatile uint32_t t0, t1;
} VcwCall;
static VcwCall s_vcw_call;

static int vcw_do(void) {
    switch (s_vcw_call.op) {
    case VCW_OP_LOAD_AV: return sceUtilityLoadAvModule(PSP_AV_MODULE_AVCODEC);
    case VCW_OP_LOAD_MB: return sceUtilityLoadAvModule(PSP_AV_MODULE_MPEGBASE);
    case VCW_OP_UNLOAD_MB: return sceUtilityUnloadAvModule(PSP_AV_MODULE_MPEGBASE);
    case VCW_OP_UNLOAD_AV: return sceUtilityUnloadAvModule(PSP_AV_MODULE_AVCODEC);
    case VCW_OP_OPEN: return sceVideocodecOpen(s_vcw_call.ctx, s_vcw_call.arg);
    case VCW_OP_EDRAM: return sceVideocodecGetEDRAM(s_vcw_call.ctx, s_vcw_call.arg);
    case VCW_OP_INIT: return sceVideocodecInit(s_vcw_call.ctx, s_vcw_call.arg);
    case VCW_OP_SETMEM: return sceVideocodecSetMemory(s_vcw_call.ctx, s_vcw_call.arg);
    case VCW_OP_DECODE: return sceVideocodecDecode(s_vcw_call.ctx, s_vcw_call.arg);
    case VCW_OP_STOP: return sceVideocodecStop(s_vcw_call.ctx, s_vcw_call.arg);
    case VCW_OP_RELEASE: return sceVideocodecReleaseEDRAM(s_vcw_call.ctx);
    case VCW_OP_DELETE: return sceVideocodecDelete(s_vcw_call.ctx, s_vcw_call.arg);
    case VCW_OP_CSCINIT: return sceMpegBaseCscInit(s_vcw_call.arg);
    case VCW_OP_CSCAVC: return sceMpegBaseCscAvc(s_vcw_call.dest, NULL, s_vcw_call.arg, s_vcw_call.csc);
    case VCW_OP_PIXMODE: return sceMpegbase_0530BE4E(s_vcw_call.arg);
    case VCW_OP_NEEDMEM: return sceAudiocodecCheckNeedMem(s_vcw_call.ctx, s_vcw_call.arg);
    default: return -1;
    }
}

static int vcw_thread(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    s_vcw_call.t0 = sceKernelGetSystemTimeLow();
    s_vcw_call.rc = vcw_do();
    s_vcw_call.t1 = sceKernelGetSystemTimeLow();
    sceKernelSignalSema(s_vcw_sema, 1);
    return 0;
}

/* Run one firmware call under a step marker with a bounded wait. Returns 1 when the call was made (its
   return and time are stored), 0 when it was skipped. */
static int vcw_run(int emulated, const char *step, int op, uint32_t *ctx, int arg, void *dest, void *csc,
                   int *rc, uint32_t *us) {
    *rc = 0;
    *us = 0;
    if (!s_vcw_enabled || s_vcw_wedged) return 0;
    s_vcw_call.op = op;
    s_vcw_call.ctx = ctx;
    s_vcw_call.arg = arg;
    s_vcw_call.dest = dest;
    s_vcw_call.csc = csc;
    s_vcw_call.rc = VCW_TIMEOUT_RC;
    s_vcw_call.t0 = 0;
    s_vcw_call.t1 = 0;
    probe_step(emulated, VCW_STEP, step);
    sceKernelDcacheWritebackInvalidateAll();
    const SceUID thid = sceKernelCreateThread("vcw-call", vcw_thread, sceKernelGetThreadCurrentPriority(),
                                              0x8000, PSP_THREAD_ATTR_USER, NULL);
    if (thid < 0) {
        s_vcw_thread_failures++;
        return 0;
    } else {
        SceUInt wait_us = VCW_CALL_TIMEOUT_US;
        if (sceKernelStartThread(thid, 0, NULL) != 0) {
            (void)sceKernelDeleteThread(thid);
            s_vcw_thread_failures++;
            return 0;
        }
        if (sceKernelWaitSema(s_vcw_sema, 1, &wait_us) != 0) {
            (void)sceKernelTerminateDeleteThread(thid);
            s_vcw_wedged = 1;
            *rc = VCW_TIMEOUT_RC;
            *us = VCW_CALL_TIMEOUT_US;
            return 1;
        }
        SceUInt end_us = VCW_END_TIMEOUT_US;
        if (sceKernelWaitThreadEnd(thid, &end_us) != 0) {
            (void)sceKernelTerminateDeleteThread(thid);
            s_vcw_wedged = 1;
        } else {
            (void)sceKernelDeleteThread(thid);
        }
    }
    sceKernelDcacheWritebackInvalidateAll();
    *rc = s_vcw_call.rc;
    *us = s_vcw_call.t1 - s_vcw_call.t0;
    return 1;
}

/* The teardown of one context: Stop when Init succeeded (and, for a decode context, a decode ran),
   ReleaseEDRAM when GetEDRAM succeeded, and Delete when any of Open, Init or SetMemory succeeded.
   Boot 149 showed why Delete does not wait for Open alone: type 1's Open returned 0x80628001 but its
   Init and SetMemory returned 0, the Delete was skipped, and the next context's Init returned
   0x80628002 and its SetMemory 0x80628001, so no access unit was decoded. */
static void vcw_teardown(int emulated, const char *prefix, int type, int stop_ok, int edram_ok, int delete_ok) {
    static const struct {
        const char *name;
        int op;
    } steps[3] = {{"stop", VCW_OP_STOP}, {"release", VCW_OP_RELEASE}, {"delete", VCW_OP_DELETE}};
    const int wanted[3] = {stop_ok, edram_ok, delete_ok};
    for (int i = 0; i < 3; i++) {
        char id[96], step[64];
        int rc = 0, ran = 0;
        uint32_t us = 0;
        (void)snprintf(id, sizeof(id), "%s-%s", prefix, steps[i].name);
        (void)snprintf(step, sizeof(step), "%s-%s", prefix, steps[i].name);
        if (wanted[i]) ran = vcw_run(emulated, step, steps[i].op, s_vcw_ctx, type, NULL, NULL, &rc, &us);
        vcw_step_record(emulated, id, ran, rc, us, s_vcw_ctx);
    }
}

/* ---- item 1: a zeroed context through Open, GetEDRAM, Init and SetMemory ------------------------ */

static void vcw_ctx_reset(void) {
    memset(s_vcw_ctx, 0, sizeof(s_vcw_ctx));
    memset(s_vcw_b2, 0, sizeof(s_vcw_b2));
    memset(s_vcw_yuv, 0, sizeof(s_vcw_yuv));
    memset(s_vcw_b3, 0, sizeof(s_vcw_b3));
    memset(s_vcw_sei, 0, sizeof(s_vcw_sei));
    s_vcw_ctx[VCW_W(16)] = (uint32_t)(uintptr_t)s_vcw_b2;
}

static void vcw_type_cells(int emulated, int type) {
    static const char *const names[4] = {"open", "edram", "init", "setmem"};
    static const int ops[4] = {VCW_OP_OPEN, VCW_OP_EDRAM, VCW_OP_INIT, VCW_OP_SETMEM};
    int ok[4] = {0, 0, 0, 0};
    vcw_ctx_reset();
    for (unsigned s = 0; s < 4u; s++) {
        char step[64];
        int rc = 0;
        uint32_t us = 0;
        (void)snprintf(step, sizeof(step), "t%d-%s", type, names[s]);
        const int ran = vcw_run(emulated, step, ops[s], s_vcw_ctx, type, NULL, NULL, &rc, &us);
        ok[s] = ran && rc == 0;
        for (unsigned chunk = 0; chunk < VCW_CTX_WORDS / VCW_CHUNK; chunk++) {
            char id[96];
            (void)snprintf(id, sizeof(id), "vc-t%d-%s-c%u", type, names[s], chunk);
            vcw_step_record(emulated, id, ran, rc, us, s_vcw_ctx + chunk * VCW_CHUNK);
        }
    }
    char prefix[16];
    (void)snprintf(prefix, sizeof(prefix), "vc-t%d", type);
    vcw_teardown(emulated, prefix, type, ok[2], ok[1], ok[0] || ok[2] || ok[3]);
}

/* ---- items 2 to 4: decode three access units, then convert --------------------------------------- */

/* Whether `len` bytes at a band address can be read from user mode: they lie in user RAM or VRAM. */
static int vcw_readable(uint32_t addr, uint32_t len) {
    const uint32_t phys = addr & 0x0fffffffu;
    if (len == 0) return 0;
    if (phys >= 0x08800000u && phys < 0x0a000000u && len <= 0x0a000000u - phys) return 1;
    if (phys >= 0x04000000u && phys < 0x04200000u && len <= 0x04200000u - phys) return 1;
    return 0;
}

static const volatile unsigned char *vcw_band_ptr(uint32_t addr) {
    return (const volatile unsigned char *)(uintptr_t)(0x40000000u | (addr & 0x0fffffffu));
}

static uint32_t vcw_band_bytes(unsigned band) {
    return band < 4u ? VCW_Y_BAND_BYTES : VCW_C_BAND_BYTES;
}

/* Host layout under test. Never read the missing 16-pixel strip at 464. */
static uint32_t vcw_sample_bytes(unsigned band, uint32_t w_mbs) {
    const int shorter = band == 1 || band == 3 || band >= 6;
    return w_mbs == 29 && shorter ? vcw_band_bytes(band) / 15 * 14 : vcw_band_bytes(band);
}

/* Every AU's records: the context, the four output structs and the band summary. */
static void vcw_au_records(int emulated, const char *tag, uint32_t w_mbs, unsigned k, int ran, int rc, uint32_t us) {
    char id[96];
    uint32_t out[VCW_MAX_OUT];
    (void)snprintf(id, sizeof(id), "vc-%s-a%u-ctx", tag, k);
    vcw_step_record(emulated, id, ran, rc, us, s_vcw_ctx);
    (void)snprintf(id, sizeof(id), "vc-%s-a%u-b2", tag, k);
    vcw_record(emulated, id, ran, rc, s_vcw_b2, 32u);
    (void)snprintf(id, sizeof(id), "vc-%s-a%u-yuv", tag, k);
    vcw_record(emulated, id, ran, rc, s_vcw_yuv, 48u);
    (void)snprintf(id, sizeof(id), "vc-%s-a%u-b3", tag, k);
    vcw_record(emulated, id, ran, rc, s_vcw_b3, 32u);
    (void)snprintf(id, sizeof(id), "vc-%s-a%u-sei", tag, k);
    vcw_record(emulated, id, ran, rc, s_vcw_sei, 48u);
    memset(out, 0, sizeof(out));
    for (unsigned b = 0; b < 8u; b++) {
        const uint32_t addr = s_vcw_yuv[b];
        const uint32_t len = vcw_sample_bytes(b, w_mbs);
        out[b] = addr;
        if (ran && !rc && vcw_readable(addr, len)) {
            const volatile unsigned char *p = vcw_band_ptr(addr);
            uint32_t nonzero = 0;
            for (uint32_t i = 0; i < len; i++)
                if (p[i] != 0) nonzero++;
            out[8u + 3u * b] = 1u;
            out[9u + 3u * b] = vcw_fnv(p, len);
            out[10u + 3u * b] = nonzero;
        }
    }
    (void)snprintf(id, sizeof(id), "vc-%s-a%u-bands", tag, k);
    vcw_record(emulated, id, ran, rc, out, 32u);
}

/* The first picture, saved before another decode can reuse its bands. */
static void vcw_band_dump(int emulated, const char *tag, int ran) {
    for (unsigned b = 0; b < 8u; b++) {
        const uint32_t len = vcw_band_bytes(b);
        const uint32_t words = len / 4u;
        for (uint32_t base = 0, c = 0; base < words; base += VCW_BAND_CHUNK_WORDS, c++) {
            uint32_t out[VCW_BAND_CHUNK_WORDS];
            char id[96];
            memcpy(out, s_vcw_rgb + b * VCW_Y_BAND_BYTES + base * 4u, sizeof(out));
            (void)snprintf(id, sizeof(id), "vc-%s-a0-b%u-c%02u", tag, b, (unsigned int)c);
            vcw_record(emulated, id, ran, 0, out, VCW_BAND_CHUNK_WORDS);
        }
    }
}

/* Item 4: CscInit, then CscAvc of the decoded bands in each pixel mode. `bands` holds the 8 band
   addresses of a picture (all non-zero) when `have` is set; `from` names the AU they came from.
   The last two struct-record words preserve the raw firmware-reported width and height. */
static void vcw_csc_cells(int emulated, int have, const uint32_t *bands, unsigned from, uint32_t w_mbs,
                          uint32_t h_mbs, uint32_t reported_w, uint32_t reported_h) {
    const int geometry_ok = w_mbs > 0u && w_mbs <= VCW_RGB_STRIDE / 16u &&
                            h_mbs > 0u && h_mbs <= VCW_H_MBS;
    const int csc_ready = have && geometry_ok;
    int rc = 0;
    uint32_t us = 0;
    int ran = vcw_run(emulated, "csc-init", VCW_OP_CSCINIT, NULL, 512, NULL, NULL, &rc, &us);
    uint32_t out[VCW_MAX_OUT];
    memset(out, 0, sizeof(out));
    out[0] = (uint32_t)rc;
    out[1] = us;
    vcw_record(emulated, "vc-csc-init", ran, rc, out, 2u);

    memset(s_vcw_csc, 0, sizeof(s_vcw_csc));
    memset(out, 0, sizeof(out));
    if (have) {
        s_vcw_csc[0] = h_mbs;
        s_vcw_csc[1] = w_mbs;
        for (unsigned b = 0; b < 8u; b++) s_vcw_csc[4u + b] = bands[b];
    }
    for (unsigned i = 0; i < 12u; i++) out[i] = s_vcw_csc[i];
    out[12] = from;
    out[13] = reported_w;
    out[14] = reported_h;
    if (!geometry_ok)
        vcw_record_status(emulated, "vc-csc-struct", "FAIL", 0, 0u, out, 15u);
    else
        vcw_record(emulated, "vc-csc-struct", have, 0, out, 15u);

    for (int mode = 0; mode < 4; mode++) {
        char id[96], step[64];
        int set_rc = 0, csc_rc = 0;
        uint32_t set_us = 0, csc_us = 0;
        (void)snprintf(step, sizeof(step), "csc-m%d-set", mode);
        const int set_ran = vcw_run(emulated, step, VCW_OP_PIXMODE, NULL, mode, NULL, NULL, &set_rc, &set_us);
        int csc_ran = 0;
        uint32_t written = 0, extent = 0, spans[4] = {0, 0, 0, 0};
        if (set_ran && !set_rc && csc_ready && ran && !rc) {
            memset(s_vcw_rgb, 0x5a, sizeof(s_vcw_rgb));
            sceKernelDcacheWritebackInvalidateAll();
            (void)snprintf(step, sizeof(step), "csc-m%d-avc", mode);
            csc_ran = vcw_run(emulated, step, VCW_OP_CSCAVC, NULL, (int)VCW_RGB_STRIDE, s_vcw_rgb, s_vcw_csc,
                              &csc_rc, &csc_us);
            if (csc_ran) {
                for (uint32_t i = 0; i < VCW_RGB_BYTES; i++) {
                    if (s_vcw_rgb[i] != 0x5a) {
                        written++;
                        extent = i + 1u;
                    }
                }
                for (unsigned s = 0; s < 4u; s++) spans[s] = vcw_fnv(s_vcw_rgb + s * 2048u, 2048u);
            }
        }
        memset(out, 0, sizeof(out));
        out[0] = (uint32_t)set_rc;
        out[1] = (uint32_t)csc_ran;
        out[2] = (uint32_t)csc_rc;
        out[3] = csc_us;
        out[4] = written;
        out[5] = extent;
        for (unsigned s = 0; s < 4u; s++) out[6u + s] = spans[s];
        (void)snprintf(id, sizeof(id), "vc-csc-m%d", mode);
        vcw_record(emulated, id, set_ran, set_rc, out, 10u);
        for (unsigned c = 0; c < VCW_RGB_DUMP_BYTES / (VCW_RGB_CHUNK_WORDS * 4u); c++) {
            (void)snprintf(id, sizeof(id), "vc-csc-m%d-d%02u", mode, c);
            uint32_t chunk[VCW_RGB_CHUNK_WORDS];
            memcpy(chunk, s_vcw_rgb + c * VCW_RGB_CHUNK_WORDS * 4u, sizeof(chunk));
            vcw_record(emulated, id, csc_ran, csc_rc, chunk, VCW_RGB_CHUNK_WORDS);
        }
    }

    int rc4 = 0, rc3 = 0;
    uint32_t us4 = 0, us3 = 0;
    const int ran4 = vcw_run(emulated, "csc-mode4", VCW_OP_PIXMODE, NULL, 4, NULL, NULL, &rc4, &us4);
    const int ran3 = vcw_run(emulated, "csc-mode3-again", VCW_OP_PIXMODE, NULL, 3, NULL, NULL, &rc3, &us3);
    memset(out, 0, sizeof(out));
    out[0] = (uint32_t)rc4;
    out[1] = (uint32_t)rc3;
    vcw_record(emulated, "vc-csc-modes", ran4 && ran3, rc4, out, 2u);
}

/* The sceMpegCreate context for one picture size, three decodes, the conversion (d480 only) and the
   teardown. */
static void vcw_decode_cells(int emulated, uint32_t w_mbs, const char *tag, unsigned blocks, int with_csc) {
    static const char *const names[4] = {"open", "edram", "init", "setmem"};
    static const int ops[4] = {VCW_OP_OPEN, VCW_OP_EDRAM, VCW_OP_INIT, VCW_OP_SETMEM};
    char id[96], step[64], prefix[16];
    uint32_t out[VCW_MAX_OUT];
    int ok[4] = {0, 0, 0, 0};
    uint32_t last_bands[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    int have = 0;
    unsigned from = 0;

    /* The input: three IDR access units, each one picture of its own sample seed. */
    memset(out, 0, sizeof(out));
    for (unsigned k = 0; k < VCW_AUS; k++) {
        s_vcw_au_size[k] = vcw_build_au(s_vcw_au[k], VCW_AU_CAP, (int)k, w_mbs, VCW_H_MBS, blocks);
        s_vcw_au_fnv[k] = s_vcw_au_size[k] ? vcw_fnv(s_vcw_au[k], s_vcw_au_size[k]) : 0u;
    }
    const int built = s_vcw_au_size[0] && s_vcw_au_size[1] && s_vcw_au_size[2];
    out[0] = w_mbs;
    out[1] = VCW_H_MBS;
    for (unsigned k = 0; k < VCW_AUS; k++) {
        out[2u + k] = s_vcw_au_size[k];
        out[5u + k] = s_vcw_au_fnv[k];
    }
    out[8] = (uint32_t)(uintptr_t)s_vcw_es & 0x0fffffffu;
    (void)snprintf(id, sizeof(id), "vc-%s-input", tag);
    vcw_record(emulated, id, 1, built ? 0 : -1, out, 9u);

    vcw_ctx_reset();
    s_vcw_ctx[VCW_W(44)] = (uint32_t)(uintptr_t)s_vcw_yuv;
    s_vcw_ctx[VCW_W(48)] = (uint32_t)(uintptr_t)s_vcw_b3;
    s_vcw_ctx[VCW_W(60)] = 4u;
    s_vcw_ctx[VCW_W(80)] = (uint32_t)(uintptr_t)s_vcw_sei;
    for (unsigned s = 0; s < 4u; s++) {
        int rc = 0;
        uint32_t us = 0;
        if (s == 3u) {
            s_vcw_ctx[VCW_W(64)] = w_mbs * 16u;
            s_vcw_ctx[VCW_W(68)] = VCW_H_MBS * 16u;
            s_vcw_ctx[VCW_W(72)] = 2u;
            s_vcw_ctx[VCW_W(76)] = 0u;
        }
        (void)snprintf(step, sizeof(step), "%s-%s", tag, names[s]);
        const int ran = (s == 0 || ok[s - 1]) && vcw_run(emulated, step, ops[s], s_vcw_ctx, 0, NULL, NULL, &rc, &us);
        ok[s] = ran && rc == 0;
        (void)snprintf(id, sizeof(id), "vc-%s-%s", tag, names[s]);
        vcw_step_record(emulated, id, ran, rc, us, s_vcw_ctx);
    }
    const int ready = built && ok[0] && ok[1] && ok[2] && ok[3];

    int decoded = 0;
    uint32_t first = VCW_AUS;
    memset(s_vcw_rgb, 0, sizeof(s_vcw_rgb));
    for (unsigned k = 0; k < VCW_AUS; k++) {
        int rc = 0, ran = 0;
        uint32_t us = 0;
        if (ready) {
            memset(s_vcw_es, 0, sizeof(s_vcw_es));
            memset(s_vcw_yuv, 0, 8u * sizeof(uint32_t));
            memcpy(s_vcw_es, s_vcw_au[k], s_vcw_au_size[k]);
            s_vcw_ctx[VCW_W(36)] = (uint32_t)(uintptr_t)s_vcw_es & 0x0fffffffu;
            s_vcw_ctx[VCW_W(40)] = s_vcw_au_size[k];
            (void)snprintf(step, sizeof(step), "%s-a%u-decode", tag, k);
            ran = vcw_run(emulated, step, VCW_OP_DECODE, s_vcw_ctx, 0, NULL, NULL, &rc, &us);
            if (ran) decoded = 1;
        }
        vcw_au_records(emulated, tag, w_mbs, k, ran, rc, us);
        if (ran && !rc) {
            int all = 1;
            for (unsigned b = 0; b < 8u; b++)
                if (!vcw_readable(s_vcw_yuv[b], vcw_sample_bytes(b, w_mbs))) all = 0;
            if (all && first == VCW_AUS && blocks == 3) {
                first = k;
                for (unsigned b = 0; b < 8u; b++) {
                    const volatile unsigned char *p = vcw_band_ptr(s_vcw_yuv[b]);
                    for (unsigned i = 0; i < vcw_sample_bytes(b, w_mbs); i++)
                        s_vcw_rgb[b * VCW_Y_BAND_BYTES + i] = p[i];
                }
            }
            if (all) {
                for (unsigned b = 0; b < 8u; b++) last_bands[b] = s_vcw_yuv[b];
                have = 1;
                from = k;
            }
        }
    }

    if (blocks == 3) {
        (void)snprintf(id, sizeof(id), "vc-%s-source", tag);
        vcw_record(emulated, id, have, 0, &first, 1u);
        vcw_band_dump(emulated, tag, have);
    }
    if (with_csc) {
        /* The picture size the decode reports at ctx+16 (+8 width, +12 height), else the stream's. */
        const uint32_t reported_w = s_vcw_b2[2];
        const uint32_t reported_h = s_vcw_b2[3];
        const uint32_t pw = reported_w >= 16u ? reported_w >> 4 : w_mbs;
        const uint32_t ph = reported_h >= 16u ? reported_h >> 4 : VCW_H_MBS;
        vcw_csc_cells(emulated, ready && decoded && have && !s_vcw_wedged, last_bands, from, pw, ph,
                      reported_w, reported_h);
    }

    (void)snprintf(prefix, sizeof(prefix), "vc-%s", tag);
    vcw_teardown(emulated, prefix, 0, decoded && ok[2], ok[1], ok[0] || ok[2] || ok[3]);
}

/* ---- item 5: sceAudiocodecCheckNeedMem -------------------------------------------------------------- */

static void vcw_audio_cells(int emulated) {
    static const struct {
        const char *name;
        int codec;
        unsigned fill;
    } cells[5] = {
        {"1000", 0x1000, 0}, {"1001", 0x1001, 0}, {"1002", 0x1002, 0},
        {"1000-p5c5c", 0x1000, 0x5c5c}, {"1000-p5c28", 0x1000, 0x5c28},
    };
    for (unsigned i = 0; i < 5u; i++) {
        char id[96], step[64];
        int rc = 0;
        uint32_t us = 0, out[VCW_MAX_OUT];
        memset(s_vcw_ac, 0, sizeof(s_vcw_ac));
        if (cells[i].fill) {
            const uint16_t fill = (uint16_t)cells[i].fill;
            memcpy((unsigned char *)s_vcw_ac + 40, &fill, sizeof(fill)); /* byte offset 40 */
        }
        (void)snprintf(step, sizeof(step), "ac-%s", cells[i].name);
        const int ran = vcw_run(emulated, step, VCW_OP_NEEDMEM, s_vcw_ac, cells[i].codec, NULL, NULL, &rc, &us);
        out[0] = (uint32_t)rc;
        out[1] = us;
        for (unsigned w = 0; w < VCW_AC_WORDS; w++) out[2u + w] = s_vcw_ac[w];
        (void)snprintf(id, sizeof(id), "vc-ac-%s", cells[i].name);
        vcw_record(emulated, id, ran, rc, out, 2u + VCW_AC_WORDS);
    }
}

static void run_vcodec_words(int emulated) {
    uint32_t load[5] = {0, 0, 0, 0, 0};
    int rc_unload_mb = 0, rc_unload_av = 0;
    s_vcw_sema = sceKernelCreateSema("vcw-done", 0, 0, 1, NULL);
    s_vcw_enabled = s_vcw_sema >= 0;
    int rc_av = 0, rc_mb = 0;
    uint32_t us;
    const int av = vcw_run(emulated, "load-avcodec", VCW_OP_LOAD_AV, NULL, 0, NULL, NULL, &rc_av, &us);
    const int mb = av && !rc_av &&
        vcw_run(emulated, "load-mpegbase", VCW_OP_LOAD_MB, NULL, 0, NULL, NULL, &rc_mb, &us);
    load[0] = (uint32_t)rc_av;
    load[1] = (uint32_t)rc_mb;
    load[2] = av && !rc_av;
    load[3] = mb && !rc_mb;
    load[4] = s_vcw_sema >= 0;
    vcw_record(emulated, "vc-load", av, rc_av, load, 5u);
    s_vcw_enabled = load[3] && load[4];

    /* Type 1 runs after both decode contexts: its Open is refused on a PSP-3000 (boot 149), so the
       decode cells do not depend on how the firmware takes down a context whose Open failed. */
    vcw_type_cells(emulated, 0);
    vcw_decode_cells(emulated, 30u, "grey", 0, 0);
    vcw_decode_cells(emulated, 30u, "one", 1, 0);
    vcw_decode_cells(emulated, 30u, "d480", 3, 1);
    vcw_decode_cells(emulated, 29u, "d464", 3, 0);
    vcw_type_cells(emulated, 1);
    vcw_audio_cells(emulated);

    /* A wedged call leaves its helper terminated mid-call: the modules stay loaded then. */
    s_vcw_enabled = load[4];
    if (load[3])
        vcw_run(emulated, "unload-mpegbase", VCW_OP_UNLOAD_MB, NULL, 0, NULL, NULL, &rc_unload_mb, &us);
    if (load[2])
        vcw_run(emulated, "unload-avcodec", VCW_OP_UNLOAD_AV, NULL, 0, NULL, NULL, &rc_unload_av, &us);
    if (!load[3] || s_vcw_wedged || s_vcw_thread_failures || rc_unload_mb || rc_unload_av)
        s_teardown_tracking_failed = 1;
    uint32_t unload[5];
    unload[0] = (uint32_t)rc_unload_mb;
    unload[1] = (uint32_t)rc_unload_av;
    unload[2] = (uint32_t)s_vcw_wedged;
    unload[3] = (uint32_t)s_vcw_thread_failures;
    unload[4] = load[3];
    vcw_record(emulated, "vc-unload", 1, rc_unload_mb ? rc_unload_mb : rc_unload_av, unload, 5u);

    const uint32_t done[1] = {s_vcw_records};
    /* PASS: the run completed. Nothing here is compared; the values are the measurement. */
    vcw_record(emulated, "vcodec-words-done", 1, 0, done, 1u);
    probe_step(emulated, VCW_STEP, "park");
    /* Normal teardown: parks until PSPLink modstop. Returning from main would drop PSPLink to the XMB. */
    probe_teardown(emulated);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_FAKE_SUCCESS
#include <pspsuspend.h>
#include <psputility.h>
#include <psputility_osk.h>
/* The runtime answers sceKernelVolatileMemUnlock/Lock/TryLock, sceUtilityOskUpdate/ShutdownStart and
   scePowerUnregisterCallback without a measured PSP result in some states. This probe records the PSP's
   return for each state. Default launch (no dialog ever opens):
     1. VolatileMem: Lock, TryLock while held, a second thread's Lock and TryLock while held, a double Lock
        from one thread, and the unlock that follows. Every blocking call runs on a helper thread so main
        never blocks; the lock is left released.
     2. scePower: Register/Unregister matrix. Unregister is only ever called on a slot this probe registered
        a moment before, or on an out-of-range slot, so no other module's callback can be dropped.
     3. sceUtilityOsk with no keyboard ever opened: GetStatus, Update, ShutdownStart.
   The keyboard part (an OSK dialog that needs a person to finish it) is compiled in only with
   FAKE_SUCCESS_OSK_CYCLE=1 and must be run attended. */
#ifdef FAKE_SUCCESS_OSK_CYCLE
static uint16_t s_fake_desc[1];
static uint16_t s_fake_intext[1];
static uint16_t s_fake_outtext[16];
static SceUtilityOskData s_fake_data;
static SceUtilityOskParams s_fake_params;
#endif

static void fake_record(int emulated, const char *step, uint32_t rc) {
    char line[200];
    const int used = snprintf(line, sizeof(line),
                              "NAKAGAWA_PSP_TEST schema=1 test_id=PSP-FAKE-001 case_id=fake-%s "
                              "status=RC result=0x%08x\n",
                              step, (unsigned int)rc);
    if (used > 0 && (size_t)used < sizeof(line)) {
        probe_emit_durable(emulated, line, (size_t)used);
    }
}

/* Helper-thread plumbing shared by the VolatileMem cells. */
static volatile int s_fake_h_mode;      /* 1: Lock once, 2: TryLock once, 3: Lock twice */
static volatile int s_fake_h_stage;     /* 0 not started, 1 first call issued, 2 first returned, 3 second issued, 4 second returned */
static volatile int s_fake_h_rc1;
static volatile int s_fake_h_rc2;
static volatile uint32_t s_fake_h_ptr;

static int fake_helper(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    void *ptr = NULL;
    int size = 0;
    const int mode = s_fake_h_mode;
    s_fake_h_stage = 1;
    if (mode == 2) {
        s_fake_h_rc1 = sceKernelVolatileMemTryLock(0, &ptr, &size);
    } else {
        s_fake_h_rc1 = sceKernelVolatileMemLock(0, &ptr, &size);
    }
    s_fake_h_ptr = (uint32_t)(uintptr_t)ptr;
    s_fake_h_stage = 2;
    if (mode == 3) {
        s_fake_h_stage = 3;
        s_fake_h_rc2 = sceKernelVolatileMemLock(0, &ptr, &size);
        s_fake_h_stage = 4;
    }
    for (;;) sceKernelSleepThread();
    return 0;
}

static SceUID fake_start_helper(int mode) {
    s_fake_h_mode = mode;
    s_fake_h_stage = 0;
    s_fake_h_rc1 = 0x7ffffff0;
    s_fake_h_rc2 = 0x7ffffff0;
    s_fake_h_ptr = 0;
    const SceUID helper = sceKernelCreateThread("nk_fake_helper", fake_helper, 0x20, 0x2000,
                                                PSP_THREAD_ATTR_USER, NULL);
    if (helper >= 0) (void)sceKernelStartThread(helper, 0, NULL);
    return helper;
}

static void fake_helper_state(int emulated, const char *step) {
    char line[240];
    (void)snprintf(line, sizeof(line),
                   "NAKAGAWA_PSP_TEST schema=1 test_id=PSP-FAKE-001 case_id=fake-%s "
                   "status=RC result=0x%08x stage=%d rc1=0x%08x rc2=0x%08x ptr=0x%08x\n",
                   step, 0u, s_fake_h_stage, (unsigned int)s_fake_h_rc1,
                   (unsigned int)s_fake_h_rc2, (unsigned int)s_fake_h_ptr);
    probe_emit_durable(emulated, line, strlen(line));
}

static void fake_stop_helper(SceUID helper) {
    if (helper >= 0) (void)sceKernelTerminateDeleteThread(helper);
}

static void fake_volatile_cells(int emulated) {
    void *ptr = NULL;
    int size = 0;

    /* A. Lock, then TryLock from the owner while held. */
    probe_step(emulated, "fake-success", "vol-lock");
    fake_record(emulated, "vol-lock", (uint32_t)sceKernelVolatileMemLock(0, &ptr, &size));
    probe_step(emulated, "fake-success", "vol-trylock-held-same-thread");
    ptr = NULL;
    size = 0;
    fake_record(emulated, "vol-trylock-held-same-thread",
                (uint32_t)sceKernelVolatileMemTryLock(0, &ptr, &size));

    /* B. Another thread's TryLock while main holds the lock. */
    probe_step(emulated, "fake-success", "vol-trylock-held-other-thread");
    SceUID h = fake_start_helper(2);
    sceKernelDelayThread(300 * 1000);
    fake_helper_state(emulated, "vol-trylock-held-other-thread");
    fake_stop_helper(h);

    /* C. Another thread's blocking Lock while main holds the lock, then main unlocks. */
    probe_step(emulated, "fake-success", "vol-lock-held-other-thread");
    h = fake_start_helper(1);
    sceKernelDelayThread(300 * 1000);
    fake_helper_state(emulated, "vol-lock-held-other-thread-while-held");
    probe_step(emulated, "fake-success", "vol-unlock-owner");
    fake_record(emulated, "vol-unlock-owner", (uint32_t)sceKernelVolatileMemUnlock(0));
    sceKernelDelayThread(300 * 1000);
    fake_helper_state(emulated, "vol-lock-held-other-thread-after-unlock");
    /* The helper (if it got the lock) still owns it; release from main and record the result. */
    probe_step(emulated, "fake-success", "vol-unlock-after-helper");
    fake_record(emulated, "vol-unlock-after-helper", (uint32_t)sceKernelVolatileMemUnlock(0));
    fake_stop_helper(h);
    probe_step(emulated, "fake-success", "vol-unlock-clean-check");
    fake_record(emulated, "vol-unlock-clean-check", (uint32_t)sceKernelVolatileMemUnlock(0));

    /* D. One thread locks twice (the second Lock may refuse or block); main unlocks to release it. */
    probe_step(emulated, "fake-success", "vol-lock-twice-same-thread");
    h = fake_start_helper(3);
    sceKernelDelayThread(300 * 1000);
    fake_helper_state(emulated, "vol-lock-twice-same-thread-while-held");
    fake_record(emulated, "vol-lock-twice-unlock-1", (uint32_t)sceKernelVolatileMemUnlock(0));
    sceKernelDelayThread(300 * 1000);
    fake_helper_state(emulated, "vol-lock-twice-same-thread-after-unlock-1");
    fake_record(emulated, "vol-lock-twice-unlock-2", (uint32_t)sceKernelVolatileMemUnlock(0));
    fake_stop_helper(h);
    /* Leave the lock released whatever happened: an unlock that reports 0x800201ae means it is. */
    probe_step(emulated, "fake-success", "vol-final-clean-check");
    fake_record(emulated, "vol-final-clean-check", (uint32_t)sceKernelVolatileMemUnlock(0));
    fake_record(emulated, "vol-final-clean-check-2", (uint32_t)sceKernelVolatileMemUnlock(0));
}

static int fake_power_callback(int arg1, int arg2, void *common) {
    (void)arg1;
    (void)arg2;
    (void)common;
    return 0;
}

static void fake_power_cells(int emulated) {
    const SceUID cb = sceKernelCreateCallback("nk_fake_power_cb", fake_power_callback, NULL);
    fake_record(emulated, "pw-create-callback", (uint32_t)cb);
    if (cb < 0) return;
    int own[16];
    char step[48];

    /* Auto slot (-1): register, unregister, unregister again (the slot is now empty). */
    probe_step(emulated, "fake-success", "pw-auto");
    const int auto_slot = scePowerRegisterCallback(-1, cb);
    fake_record(emulated, "pw-register-auto", (uint32_t)auto_slot);
    if (auto_slot >= 0 && auto_slot < 16) {
        fake_record(emulated, "pw-unregister-owned", (uint32_t)scePowerUnregisterCallback(auto_slot));
        fake_record(emulated, "pw-unregister-empty-after-own", (uint32_t)scePowerUnregisterCallback(auto_slot));
    }

    /* Explicit slots 0..15: registration shows which are free; only slots registered here are unregistered. */
    probe_step(emulated, "fake-success", "pw-slots");
    for (int slot = 0; slot < 16; slot++) {
        (void)snprintf(step, sizeof(step), "pw-register-slot%d", slot);
        const int rc = scePowerRegisterCallback(slot, cb);
        fake_record(emulated, step, (uint32_t)rc);
        own[slot] = rc >= 0;
    }
    for (int slot = 0; slot < 16; slot++) {
        if (!own[slot]) continue;
        (void)snprintf(step, sizeof(step), "pw-unregister-owned-slot%d", slot);
        fake_record(emulated, step, (uint32_t)scePowerUnregisterCallback(slot));
        (void)snprintf(step, sizeof(step), "pw-unregister-empty-slot%d", slot);
        fake_record(emulated, step, (uint32_t)scePowerUnregisterCallback(slot));
    }

    /* Range cells. Register side first; Unregister is called on an out-of-range slot only when the
       Register at that slot was refused (so this probe does not own it). */
    probe_step(emulated, "fake-success", "pw-range");
    const int reg16 = scePowerRegisterCallback(16, cb);
    fake_record(emulated, "pw-register-slot16", (uint32_t)reg16);
    const int reg32 = scePowerRegisterCallback(32, cb);
    fake_record(emulated, "pw-register-slot32", (uint32_t)reg32);
    const int regm2 = scePowerRegisterCallback(-2, cb);
    fake_record(emulated, "pw-register-slotm2", (uint32_t)regm2);
    if (reg16 >= 0) fake_record(emulated, "pw-unregister-owned-slot16", (uint32_t)scePowerUnregisterCallback(16));
    if (reg32 >= 0) fake_record(emulated, "pw-unregister-owned-slot32", (uint32_t)scePowerUnregisterCallback(32));
    if (regm2 >= 0) fake_record(emulated, "pw-unregister-owned-slotm2", (uint32_t)scePowerUnregisterCallback(-2));
    if (reg16 < 0) fake_record(emulated, "pw-unregister-slot16", (uint32_t)scePowerUnregisterCallback(16));
    if (reg32 < 0) fake_record(emulated, "pw-unregister-slot32", (uint32_t)scePowerUnregisterCallback(32));
    if (regm2 < 0) fake_record(emulated, "pw-unregister-slotm2", (uint32_t)scePowerUnregisterCallback(-2));
    fake_record(emulated, "pw-unregister-slotm1", (uint32_t)scePowerUnregisterCallback(-1));
    fake_record(emulated, "pw-unregister-slot1000", (uint32_t)scePowerUnregisterCallback(1000));
    (void)sceKernelDeleteCallback(cb);
}

#ifdef FAKE_SUCCESS_OSK_CYCLE
/* Attended only. The dialog needs a person: press the cancel or confirm control on the PSP. The wait is
   bounded; if the dialog is still open at the end the probe records that, and the caller must NOT soft
   reset the device (a visible keyboard before a soft reset wedged PSPLink on 2026-10-21). */
#define FAKE_OSK_WAIT_POLLS 3750 /* 60 s at 16 ms */
static void fake_osk_cycle(int emulated) {
    memset(&s_fake_params, 0, sizeof(s_fake_params));
    memset(&s_fake_data, 0, sizeof(s_fake_data));
    s_fake_params.base.size = sizeof(s_fake_params);
    s_fake_params.base.graphicsThread = 0x11;
    s_fake_params.base.accessThread = 0x13;
    s_fake_params.base.fontThread = 0x12;
    s_fake_params.base.soundThread = 0x10;
    s_fake_params.datacount = 1;
    s_fake_params.data = &s_fake_data;
    s_fake_data.lines = 1;
    s_fake_data.desc = s_fake_desc;
    s_fake_data.intext = s_fake_intext;
    s_fake_data.outtext = s_fake_outtext;
    s_fake_data.outtextlength = 16;
    s_fake_data.outtextlimit = 16;

    probe_step(emulated, "fake-success", "osk-initstart");
    const int init_rc = sceUtilityOskInitStart(&s_fake_params);
    fake_record(emulated, "osk-initstart", (uint32_t)init_rc);
    if (init_rc != 0) return;
    uint32_t status = 0xffffffffu;
    int visible_seen = 0;
    int quit_seen = 0;
    int polls = 0;
    for (polls = 0; polls < FAKE_OSK_WAIT_POLLS; polls++) {
        status = (uint32_t)sceUtilityOskGetStatus();
        if (status == 2u && !visible_seen) {
            visible_seen = 1;
            fake_record(emulated, "osk-update-visible-speed0", (uint32_t)sceUtilityOskUpdate(0));
            fake_record(emulated, "osk-update-visible-speed1", (uint32_t)sceUtilityOskUpdate(1));
            fake_record(emulated, "osk-shutdown-visible", (uint32_t)sceUtilityOskShutdownStart());
        }
        if (status == 2u) (void)sceUtilityOskUpdate(1);
        if (status == 3u) {
            quit_seen = 1;
            fake_record(emulated, "osk-update-quit", (uint32_t)sceUtilityOskUpdate(1));
            fake_record(emulated, "osk-shutdown-quit", (uint32_t)sceUtilityOskShutdownStart());
            break;
        }
        if ((status == 0u || status == 0x80110005u) && visible_seen) break;
        sceKernelDelayThread(16000);
    }
    char line[200];
    (void)snprintf(line, sizeof(line),
                   "NAKAGAWA_PSP_TEST schema=1 test_id=PSP-FAKE-001 case_id=fake-osk-status-end "
                   "status=RC result=0x%08x polls=%d visible=%d quit=%d\n",
                   (unsigned int)status, polls, visible_seen, quit_seen);
    probe_emit_durable(emulated, line, strlen(line));
    for (int i = 0; i < 200; i++) {
        const uint32_t now = (uint32_t)sceUtilityOskGetStatus();
        if (now == 0u || now == 0x80110005u) break;
        (void)sceUtilityOskUpdate(1);
        sceKernelDelayThread(16000);
    }
    const uint32_t final_status = (uint32_t)sceUtilityOskGetStatus();
    fake_record(emulated, "osk-final-status", final_status);
    if (final_status == 0u || final_status == 0x80110005u) {
        fake_record(emulated, "osk-update-none-after-use", (uint32_t)sceUtilityOskUpdate(0));
        fake_record(emulated, "osk-shutdown-none-after-use", (uint32_t)sceUtilityOskShutdownStart());
    }
}
#endif

static void run_fake_success(int emulated) {
    probe_step(emulated, "fake-success", "volatile-cells");
    fake_volatile_cells(emulated);
    probe_step(emulated, "fake-success", "power-cells");
    fake_power_cells(emulated);

    /* No keyboard has ever been opened by this launch: these cells never create a dialog. */
    probe_step(emulated, "fake-success", "osk-none-cells");
    fake_record(emulated, "osk-status-none", (uint32_t)sceUtilityOskGetStatus());
    fake_record(emulated, "osk-update-none-speed0", (uint32_t)sceUtilityOskUpdate(0));
    fake_record(emulated, "osk-update-none-speed1", (uint32_t)sceUtilityOskUpdate(1));
    fake_record(emulated, "osk-shutdown-none", (uint32_t)sceUtilityOskShutdownStart());
    fake_record(emulated, "osk-status-none-after", (uint32_t)sceUtilityOskGetStatus());
#ifdef FAKE_SUCCESS_OSK_CYCLE
    probe_step(emulated, "fake-success", "osk-cycle");
    fake_osk_cycle(emulated);
#endif
    probe_step(emulated, "fake-success", "done");
    fake_record(emulated, "done", 0);
    /* Normal teardown: parks until PSPLink modstop, which ends main cleanly. */
    probe_teardown(emulated);
}
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_CPU_TIMING
#define CPU_TIMING_TRIALS 7u
#define CPU_TIMING_ROUNDS 8u
#define CPU_TIMING_OPS 8u
#define CPU_TIMING_MISS_MAX_BLOCKS 256u
#define CPU_TIMING_MISS_STRIDE 512u
#define CPU_TIMING_MISS_BYTES (CPU_TIMING_MISS_MAX_BLOCKS * CPU_TIMING_MISS_STRIDE)
#define CPU_TIMING_SYSCALL_CALLS 2048u
#define CPU_TIMING_DRAW_SYNC_CALLS 4u
#define CPU_TIMING_GE_CALLS_PER_TRIAL 1u
#define CPU_TIMING_RESULT_COUNT 65u
#define CPU_TIMING_REPEAT_8(OP) OP OP OP OP OP OP OP OP

typedef uint32_t (*CpuTimingLoop)(uint32_t blocks);
typedef int (*CpuTimingCall)(void);
typedef struct {
    uint32_t calls;
    uint32_t elapsed[CPU_TIMING_TRIALS];
    uint32_t control[CPU_TIMING_TRIALS];
    int error;
} CpuTimingDrawSyncJob;

static uint32_t s_cpu_timing_memory[CPU_TIMING_MISS_BYTES / sizeof(uint32_t)]
    __attribute__((aligned(64)));
static uint32_t s_cpu_timing_ge_list[64] __attribute__((aligned(64)));
static uint32_t s_cpu_timing_ge_list_bytes;
static int s_cpu_timing_ge_qids[CPU_TIMING_GE_CALLS_PER_TRIAL];
static uint32_t s_cpu_timing_ge_count;
static uint32_t s_cpu_timing_ge_index;
static SceLwMutexWorkarea s_cpu_timing_lwmutex;
static SceUID s_cpu_timing_sema = -1;
static void *s_cpu_timing_framebuffer;
static int s_cpu_timing_stride;
static int s_cpu_timing_format;
static volatile uint32_t s_cpu_timing_sink;

static uint32_t cpu_timing_loop_empty(uint32_t blocks) {
    __asm__ volatile(
        ".set push\n\t.set noreorder\n\t"
        "1:\n\taddiu %0,%0,-1\n\tbnez %0,1b\n\tnop\n\t.set pop\n\t"
        : "+&r"(blocks) : : "memory");
    return blocks;
}

static uint32_t cpu_timing_loop_walk(uint32_t blocks) {
    uint32_t address = (uint32_t)(uintptr_t)s_cpu_timing_memory;
    __asm__ volatile(
        ".set push\n\t.set noreorder\n\t1:\n\t"
        "addiu %1,%1,512\n\taddiu %0,%0,-1\n\tbnez %0,1b\n\tnop\n\t.set pop\n\t"
        : "+&r"(blocks), "+&r"(address) : : "memory");
    return address;
}

#define CPU_TIMING_ALU_FN(NAME, OP) \
static uint32_t NAME(uint32_t blocks) { \
    uint32_t value = 0x13579bdfu; \
    __asm__ volatile(".set push\n\t.set noreorder\n\t1:\n\t" \
        CPU_TIMING_REPEAT_8(OP) \
        "addiu %0,%0,-1\n\tbnez %0,1b\n\tnop\n\t.set pop\n\t" \
        : "+&r"(blocks), "+&r"(value) : : "memory"); \
    return value; \
}

CPU_TIMING_ALU_FN(cpu_timing_alu, "addu %1,%1,$zero\n\t")
CPU_TIMING_ALU_FN(cpu_timing_shift, "sll %1,%1,1\n\t")
CPU_TIMING_ALU_FN(cpu_timing_logic, "xor %1,%1,$zero\n\t")

static uint32_t cpu_timing_mul_pair(uint32_t blocks) {
    const uint32_t operand = 0x12345u;
    uint32_t product = 0;
    __asm__ volatile(".set push\n\t.set noreorder\n\t1:\n\t"
        CPU_TIMING_REPEAT_8("multu %2,%2\n\tmflo %1\n\t")
        "addiu %0,%0,-1\n\tbnez %0,1b\n\tnop\n\t.set pop\n\t"
        : "+&r"(blocks), "=&r"(product) : "r"(operand) : "memory");
    return product;
}

static uint32_t cpu_timing_div_pair(uint32_t blocks) {
    const uint32_t operand = 0x12345u;
    uint32_t quotient = 0;
    __asm__ volatile(".set push\n\t.set noreorder\n\t1:\n\t"
        CPU_TIMING_REPEAT_8("divu %2,%2\n\tmflo %1\n\t")
        "addiu %0,%0,-1\n\tbnez %0,1b\n\tnop\n\t.set pop\n\t"
        : "+&r"(blocks), "=&r"(quotient) : "r"(operand) : "memory");
    return quotient;
}

static uint32_t cpu_timing_load_hit(uint32_t blocks) {
    uint32_t value = 0;
    const uint32_t address = (uint32_t)(uintptr_t)s_cpu_timing_memory;
    __asm__ volatile(".set push\n\t.set noreorder\n\t1:\n\t"
        CPU_TIMING_REPEAT_8("lw %1,0(%2)\n\t")
        "addiu %0,%0,-1\n\tbnez %0,1b\n\tnop\n\t.set pop\n\t"
        : "+&r"(blocks), "=&r"(value) : "r"(address) : "memory");
    return value;
}

static uint32_t cpu_timing_store_hit(uint32_t blocks) {
    const uint32_t address = (uint32_t)(uintptr_t)s_cpu_timing_memory;
    const uint32_t value = 0x5a5aa5a5u;
    __asm__ volatile(".set push\n\t.set noreorder\n\t1:\n\t"
        CPU_TIMING_REPEAT_8("sw %2,0(%1)\n\t")
        "addiu %0,%0,-1\n\tbnez %0,1b\n\tnop\n\t.set pop\n\t"
        : "+&r"(blocks) : "r"(address), "r"(value) : "memory");
    return blocks;
}

static uint32_t cpu_timing_load_miss(uint32_t blocks) {
    uint32_t address = (uint32_t)(uintptr_t)s_cpu_timing_memory;
    uint32_t value = 0;
    __asm__ volatile(".set push\n\t.set noreorder\n\t1:\n\t"
        "lw %1,0(%2)\n\tlw %1,64(%2)\n\tlw %1,128(%2)\n\tlw %1,192(%2)\n\t"
        "lw %1,256(%2)\n\tlw %1,320(%2)\n\tlw %1,384(%2)\n\tlw %1,448(%2)\n\t"
        "addiu %2,%2,512\n\taddiu %0,%0,-1\n\tbnez %0,1b\n\tnop\n\t.set pop\n\t"
        : "+&r"(blocks), "=&r"(value), "+&r"(address) : : "memory");
    return value;
}

static uint32_t cpu_timing_store_miss(uint32_t blocks) {
    uint32_t address = (uint32_t)(uintptr_t)s_cpu_timing_memory;
    const uint32_t value = 0x5a5aa5a5u;
    __asm__ volatile(".set push\n\t.set noreorder\n\t1:\n\t"
        "sw %2,0(%1)\n\tsw %2,64(%1)\n\tsw %2,128(%1)\n\tsw %2,192(%1)\n\t"
        "sw %2,256(%1)\n\tsw %2,320(%1)\n\tsw %2,384(%1)\n\tsw %2,448(%1)\n\t"
        "addiu %1,%1,512\n\taddiu %0,%0,-1\n\tbnez %0,1b\n\tnop\n\t.set pop\n\t"
        : "+&r"(blocks), "+&r"(address) : "r"(value) : "memory");
    return address;
}

static uint32_t cpu_timing_branch_taken(uint32_t blocks) {
    uint32_t value = 0;
    __asm__ volatile(".set push\n\t.set noreorder\n\t1:\n\t"
        CPU_TIMING_REPEAT_8("beq $zero,$zero,2f\n\tnop\n\t2:\n\t")
        "addiu %0,%0,-1\n\tbnez %0,1b\n\tnop\n\t.set pop\n\t"
        : "+&r"(blocks), "+&r"(value) : : "memory");
    return value;
}

static uint32_t cpu_timing_branch_not_taken(uint32_t blocks) {
    uint32_t value = 0;
    __asm__ volatile(".set push\n\t.set noreorder\n\t1:\n\t"
        CPU_TIMING_REPEAT_8("bne $zero,$zero,2f\n\tnop\n\t2:\n\t")
        "addiu %0,%0,-1\n\tbnez %0,1b\n\tnop\n\t.set pop\n\t"
        : "+&r"(blocks), "+&r"(value) : : "memory");
    return value;
}

static uint32_t cpu_timing_branch_delay(uint32_t blocks) {
    uint32_t value = 0;
    __asm__ volatile(".set push\n\t.set noreorder\n\t1:\n\t"
        CPU_TIMING_REPEAT_8("beq $zero,$zero,2f\n\taddiu %1,%1,1\n\t2:\n\t")
        "addiu %0,%0,-1\n\tbnez %0,1b\n\tnop\n\t.set pop\n\t"
        : "+&r"(blocks), "+&r"(value) : : "memory");
    return value;
}

#define CPU_TIMING_FP_FN(NAME, OP) \
static uint32_t NAME(uint32_t blocks) { \
    const uint32_t one = 0x3f800000u; \
    uint32_t result = 0; \
    __asm__ volatile(".set push\n\t.set noreorder\n\tmtc1 %2,$f0\n\tmtc1 %2,$f2\n\t1:\n\t" \
        CPU_TIMING_REPEAT_8(OP) \
        "addiu %0,%0,-1\n\tbnez %0,1b\n\tnop\n\tmfc1 %1,$f0\n\t.set pop\n\t" \
        : "+&r"(blocks), "=&r"(result) : "r"(one) : "memory"); \
    return result; \
}

CPU_TIMING_FP_FN(cpu_timing_fpu_add, "add.s $f0,$f0,$f2\n\t")
CPU_TIMING_FP_FN(cpu_timing_fpu_mul, "mul.s $f0,$f0,$f2\n\t")
CPU_TIMING_FP_FN(cpu_timing_fpu_div, "div.s $f0,$f0,$f2\n\t")

#define CPU_TIMING_VFPU_FN(NAME, OP) \
static uint32_t NAME(uint32_t blocks) { \
    const uint32_t one = 0x3f800000u; \
    uint32_t result = 0; \
    __asm__ volatile(".set push\n\t.set noreorder\n\tmtv %2,S000\n\tmtv %2,S001\n\t1:\n\t" \
        CPU_TIMING_REPEAT_8(OP) \
        "addiu %0,%0,-1\n\tbnez %0,1b\n\tnop\n\tmfv %1,S000\n\t.set pop\n\t" \
        : "+&r"(blocks), "=&r"(result) : "r"(one) : "memory"); \
    return result; \
}

CPU_TIMING_VFPU_FN(cpu_timing_vfpu_add, "vadd.s S000,S000,S001\n\t")
CPU_TIMING_VFPU_FN(cpu_timing_vfpu_mul, "vmul.s S000,S000,S001\n\t")

static void cpu_timing_sort(uint32_t *values) {
    for (uint32_t i = 1; i < CPU_TIMING_TRIALS; i++) {
        const uint32_t value = values[i];
        uint32_t j = i;
        while (j > 0u && values[j - 1u] > value) {
            values[j] = values[j - 1u];
            j--;
        }
        values[j] = value;
    }
}

static uint32_t cpu_timing_elapsed(CpuTimingLoop fn, uint32_t blocks,
                                   uint32_t cold_cache) {
    if (cold_cache) sceKernelDcacheWritebackInvalidateAll();
    const uint64_t start = (uint64_t)sceKernelGetSystemTimeWide();
    for (uint32_t round = 0; round < CPU_TIMING_ROUNDS; round++)
        s_cpu_timing_sink ^= fn(blocks);
    return (uint32_t)((uint64_t)sceKernelGetSystemTimeWide() - start);
}

static void cpu_timing_emit_instruction(int emulated, const char *name,
                                        CpuTimingLoop fn, CpuTimingLoop control,
                                        uint32_t blocks, uint32_t ops_per_block,
                                        uint32_t cpu_mhz, int cold_cache) {
    uint32_t elapsed[CPU_TIMING_TRIALS], baseline[CPU_TIMING_TRIALS];
    (void)fn(1u);
    (void)control(1u);
    for (uint32_t trial = 0; trial < CPU_TIMING_TRIALS; trial++) {
        elapsed[trial] = cpu_timing_elapsed(fn, blocks, (uint32_t)cold_cache);
        baseline[trial] = cpu_timing_elapsed(control, blocks, 0u);
    }
    cpu_timing_sort(elapsed);
    cpu_timing_sort(baseline);
    const uint32_t measured_us = elapsed[CPU_TIMING_TRIALS / 2u];
    const uint32_t control_us = baseline[CPU_TIMING_TRIALS / 2u];
    const uint32_t operations = blocks * CPU_TIMING_ROUNDS * ops_per_block;
    const uint32_t delta_us = measured_us >= control_us ? measured_us - control_us : 0u;
    const uint32_t cycles_x100 = operations == 0u ? 0u :
        (uint32_t)(((uint64_t)delta_us * cpu_mhz * 100u + operations / 2u) / operations);
    uint32_t out[4] = {operations, measured_us, control_us, cpu_mhz};
    char case_id[48];
    snprintf(case_id, sizeof(case_id), "%s-%u", name, (unsigned int)blocks);
    emit_record_extended(emulated, "PSP-CPU-TIMING-001", case_id,
                         measured_us >= control_us ? "PASS" : "INCONCLUSIVE",
                         cycles_x100, out, 4);
}

static int cpu_timing_noop_call(void) { return 0; }
static int cpu_timing_call_hcount(void) { return sceDisplayGetAccumulatedHcount(); }
static int cpu_timing_call_setframebuf(void) {
    return sceDisplaySetFrameBuf(s_cpu_timing_framebuffer, s_cpu_timing_stride,
                                 s_cpu_timing_format, PSP_DISPLAY_SETBUF_IMMEDIATE);
}
static int cpu_timing_call_sema_pair(void) {
    const int signal = sceKernelSignalSema(s_cpu_timing_sema, 1);
    SceUInt timeout = 1000u;
    return signal < 0 ? signal : sceKernelWaitSema(s_cpu_timing_sema, 1, &timeout);
}
static int cpu_timing_call_lwmutex_pair(void) {
    const int lock = sceKernelLockLwMutex(&s_cpu_timing_lwmutex, 1, NULL);
    return lock < 0 ? lock : sceKernelUnlockLwMutex(&s_cpu_timing_lwmutex, 1);
}
static int cpu_timing_call_vblank_start(void) { return sceDisplayWaitVblankStart(); }
static int cpu_timing_call_ge_enqueue(void) {
    if (s_cpu_timing_ge_count >= CPU_TIMING_GE_CALLS_PER_TRIAL) return -1;
    const int qid = sceGeListEnQueue(s_cpu_timing_ge_list,
                                     s_cpu_timing_ge_list, -1, NULL);
    if (qid < 0) return qid;
    s_cpu_timing_ge_qids[s_cpu_timing_ge_count++] = qid;
    return 0;
}
static int cpu_timing_call_ge_update_stall(void) {
    if (s_cpu_timing_ge_index >= s_cpu_timing_ge_count) return -1;
    const int qid = s_cpu_timing_ge_qids[s_cpu_timing_ge_index++];
    const uintptr_t stall_addr = (uintptr_t)s_cpu_timing_ge_list +
                                 s_cpu_timing_ge_list_bytes;
    return sceGeListUpdateStallAddr(qid, (void *)stall_addr);
}

static uint32_t cpu_timing_call_batch(CpuTimingCall fn, uint32_t calls, int *error) {
    const uint64_t start = (uint64_t)sceKernelGetSystemTimeWide();
    for (uint32_t i = 0; i < calls; i++) {
        const int rc = fn();
        if (rc < 0) { *error = rc; break; }
    }
    return (uint32_t)((uint64_t)sceKernelGetSystemTimeWide() - start);
}

static volatile CpuTimingDrawSyncJob s_cpu_timing_drawsync_job;

static int cpu_timing_drawsync_worker(SceSize args, void *argp) {
    (void)args;
    volatile CpuTimingDrawSyncJob *job = (volatile CpuTimingDrawSyncJob *)argp;
    for (uint32_t trial = 0; trial < CPU_TIMING_TRIALS; trial++) {
        const uint64_t start = (uint64_t)sceKernelGetSystemTimeWide();
        for (uint32_t i = 0; i < job->calls; i++) {
            const int rc = sceGeDrawSync(0);
            if (rc < 0) { job->error = rc; break; }
        }
        job->elapsed[trial] = (uint32_t)((uint64_t)sceKernelGetSystemTimeWide() - start);
        const uint64_t control_start = (uint64_t)sceKernelGetSystemTimeWide();
        for (uint32_t i = 0; i < job->calls; i++) (void)cpu_timing_noop_call();
        job->control[trial] =
            (uint32_t)((uint64_t)sceKernelGetSystemTimeWide() - control_start);
    }
    return 0;
}

static void cpu_timing_measure_drawsync(int emulated, uint32_t cpu_mhz) {
    memset((void *)&s_cpu_timing_drawsync_job, 0, sizeof(s_cpu_timing_drawsync_job));
    s_cpu_timing_drawsync_job.calls = CPU_TIMING_DRAW_SYNC_CALLS;
    const SceUID thread = sceKernelCreateThread("cpu-ge-sync", cpu_timing_drawsync_worker,
                                               32, 0x1000, THREAD_ATTR_USER, NULL);
    if (thread < 0) {
        uint32_t out[4] = {(uint32_t)thread, 0u, 0u, cpu_mhz};
        emit_record_extended(emulated, "PSP-CPU-TIMING-001", "syscall-ge-drawsync-done",
                             "FAIL", (uint32_t)thread, out, 4);
        return;
    }
    const int start_rc = sceKernelStartThread(thread, sizeof(s_cpu_timing_drawsync_job),
                                              (void *)&s_cpu_timing_drawsync_job);
    SceUInt timeout = 100000u;
    const int wait_rc = start_rc < 0 ? start_rc :
        sceKernelWaitThreadEnd(thread, &timeout);
    if (wait_rc < 0) {
        (void)sceKernelTerminateDeleteThread(thread);
        uint32_t out[4] = {(uint32_t)thread, (uint32_t)start_rc,
                           (uint32_t)wait_rc, cpu_mhz};
        emit_record_extended(emulated, "PSP-CPU-TIMING-001", "syscall-ge-drawsync-done",
                             "TIMEOUT", (uint32_t)wait_rc, out, 4);
        return;
    }
    (void)sceKernelDeleteThread(thread);
    uint32_t elapsed[CPU_TIMING_TRIALS], control[CPU_TIMING_TRIALS];
    for (uint32_t i = 0; i < CPU_TIMING_TRIALS; i++) {
        elapsed[i] = s_cpu_timing_drawsync_job.elapsed[i];
        control[i] = s_cpu_timing_drawsync_job.control[i];
    }
    cpu_timing_sort(elapsed);
    cpu_timing_sort(control);
    const uint32_t measured_us = elapsed[CPU_TIMING_TRIALS / 2u];
    const uint32_t control_us = control[CPU_TIMING_TRIALS / 2u];
    const uint32_t calls = CPU_TIMING_DRAW_SYNC_CALLS;
    const uint32_t delta_us = measured_us >= control_us ? measured_us - control_us : 0u;
    const uint32_t cycles_x100 =
        (uint32_t)(((uint64_t)delta_us * cpu_mhz * 100u + calls / 2u) / calls);
    uint32_t out[4] = {calls, measured_us, control_us, cpu_mhz};
    emit_record_extended(emulated, "PSP-CPU-TIMING-001", "syscall-ge-drawsync-done",
                         s_cpu_timing_drawsync_job.error == 0 && measured_us >= control_us
                             ? "PASS" : "FAIL",
                         cycles_x100, out, 4);
}

static void cpu_timing_emit_syscall(int emulated, const char *case_id,
                                    CpuTimingCall fn, uint32_t calls,
                                    uint32_t syscalls_per_call, uint32_t cpu_mhz) {
    uint32_t elapsed[CPU_TIMING_TRIALS], baseline[CPU_TIMING_TRIALS];
    int error = 0;
    for (uint32_t trial = 0; trial < CPU_TIMING_TRIALS; trial++) {
        elapsed[trial] = cpu_timing_call_batch(fn, calls, &error);
        baseline[trial] = cpu_timing_call_batch(cpu_timing_noop_call, calls, &error);
    }
    cpu_timing_sort(elapsed);
    cpu_timing_sort(baseline);
    const uint32_t measured_us = elapsed[CPU_TIMING_TRIALS / 2u];
    const uint32_t control_us = baseline[CPU_TIMING_TRIALS / 2u];
    const uint32_t total_calls = calls * syscalls_per_call;
    const uint32_t delta_us = measured_us >= control_us ? measured_us - control_us : 0u;
    const uint32_t cycles_x100 = total_calls == 0u ? 0u :
        (uint32_t)(((uint64_t)delta_us * cpu_mhz * 100u + total_calls / 2u) / total_calls);
    uint32_t out[4] = {total_calls, measured_us, control_us, cpu_mhz};
    emit_record_extended(emulated, "PSP-CPU-TIMING-001", case_id,
                         error == 0 && measured_us >= control_us ? "PASS" : "FAIL",
                         cycles_x100, out, 4);
}

static void cpu_timing_emit_syscall_skip(int emulated, const char *case_id,
                                         uint32_t calls, uint32_t cpu_mhz) {
    uint32_t out[4] = {calls, 0u, 0u, cpu_mhz};
    emit_record_extended(emulated, "PSP-CPU-TIMING-001", case_id,
                         "SKIP", 0u, out, 4);
}

static int cpu_timing_ge_wait_idle(void) {
    const uint64_t start = (uint64_t)sceKernelGetSystemTimeWide();
    for (uint32_t polls = 0; polls < 10000u; polls++) {
        if (sceGeDrawSync(1) == 0) return 1;
        if ((uint64_t)sceKernelGetSystemTimeWide() - start >= 250000u) return 0;
        sceKernelDelayThread(100u);
    }
    return 0;
}

static void cpu_timing_emit_vblank(int emulated) {
    uint32_t elapsed[CPU_TIMING_TRIALS];
    int error = 0;
    for (uint32_t trial = 0; trial < CPU_TIMING_TRIALS; trial++)
        elapsed[trial] = cpu_timing_call_batch(cpu_timing_call_vblank_start, 1u, &error);
    cpu_timing_sort(elapsed);
    const uint32_t median_us = elapsed[CPU_TIMING_TRIALS / 2u];
    uint32_t out[4] = {CPU_TIMING_TRIALS, median_us, elapsed[0],
                       elapsed[CPU_TIMING_TRIALS - 1u]};
    emit_record_extended(emulated, "PSP-CPU-TIMING-001", "syscall-vblank-start-latency",
                         error == 0 ? "PASS" : "FAIL", median_us, out, 4);
}

static void cpu_timing_emit_ge_cell(int emulated, const char *case_id,
                                    uint32_t *elapsed, uint32_t *baseline,
                                    uint32_t valid_trials, uint32_t cpu_mhz,
                                    int error, uint32_t enqueued,
                                    uint32_t update_attempts, int pass) {
    cpu_timing_sort(elapsed);
    cpu_timing_sort(baseline);
    const uint32_t measured_us = elapsed[CPU_TIMING_TRIALS / 2u];
    const uint32_t control_us = baseline[CPU_TIMING_TRIALS / 2u];
    const uint32_t delta_us = measured_us >= control_us ? measured_us - control_us : 0u;
    const uint32_t cycles_x100 = ((uint64_t)delta_us * cpu_mhz * 100u +
                                  CPU_TIMING_GE_CALLS_PER_TRIAL / 2u) /
                                 CPU_TIMING_GE_CALLS_PER_TRIAL;
    uint32_t out[7] = {CPU_TIMING_GE_CALLS_PER_TRIAL, measured_us, control_us, valid_trials,
                       (uint32_t)error, enqueued, update_attempts};
    emit_record_extended(emulated, "PSP-CPU-TIMING-001", case_id,
                         pass && measured_us >= control_us ? "PASS" : "FAIL",
                         cycles_x100, out, 7);
}

static void cpu_timing_emit_ge_skip(int emulated, const char *case_id) {
    uint32_t out[7] = {CPU_TIMING_GE_CALLS_PER_TRIAL, 0u, 0u, 0u, 0u, 0u, 0u};
    emit_record_extended(emulated, "PSP-CPU-TIMING-001", case_id,
                         "SKIP", 0u, out, 7);
}

/* The GE teardown row when sceGuInit was never called: same shape, all zero. */
static void cpu_timing_emit_gu_teardown_skip(int emulated) {
    const uint32_t out[GE_GU_TEARDOWN_OUTS] = {0u, 0u, 0u, 0u, 0u};
    emit_record_extended(emulated, "PSP-CPU-TIMING-001", "cpu-timing-gu-teardown",
                         "SKIP", 0u, out, GE_GU_TEARDOWN_OUTS);
}

static int cpu_timing_measure_ge_calls(int emulated, uint32_t cpu_mhz) {
    uint32_t enqueue[CPU_TIMING_TRIALS] = {0};
    uint32_t enqueue_base[CPU_TIMING_TRIALS] = {0};
    uint32_t update[CPU_TIMING_TRIALS] = {0};
    uint32_t update_base[CPU_TIMING_TRIALS] = {0};
    uint32_t valid = 0;
    int first_error = 0;
    uint32_t last_enqueued = 0;
    uint32_t last_update_attempts = 0;
    if (!cpu_timing_ge_wait_idle()) {
        cpu_timing_emit_ge_skip(emulated, "syscall-ge-list-enqueue");
        cpu_timing_emit_ge_skip(emulated, "syscall-ge-list-update-stall");
        cpu_timing_emit_gu_teardown_skip(emulated);
        return 0;
    }
    const int gu_rc = sceGuInit();
    int ready = gu_rc >= 0;
    if (ready) {
        /* This buffer is enqueued below, so libpspgu must emit a queued list to memory. */
        const int gu_start_rc = sceGuStart(GU_SEND, s_cpu_timing_ge_list);
        const int list_bytes = gu_start_rc >= 0 ? sceGuFinish() : gu_start_rc;
        ready = gu_start_rc >= 0 &&
            list_bytes >= (int)(2u * sizeof(s_cpu_timing_ge_list[0])) &&
            (uint32_t)list_bytes <= sizeof(s_cpu_timing_ge_list) &&
            ((uint32_t)list_bytes & (sizeof(s_cpu_timing_ge_list[0]) - 1u)) == 0u;
        if (ready) s_cpu_timing_ge_list_bytes = (uint32_t)list_bytes;
    }
    int pass = ready;
    if (ready) {
        sceKernelDcacheWritebackAll();
        probe_step(emulated, "cpu-timing", "ge-enqueue-stall-update");
    }
    for (uint32_t trial = 0; pass && trial < CPU_TIMING_TRIALS; trial++) {
        int error = 0;
        s_cpu_timing_ge_count = 0;
        s_cpu_timing_ge_index = 0;
        enqueue[trial] = cpu_timing_call_batch(cpu_timing_call_ge_enqueue,
                                               CPU_TIMING_GE_CALLS_PER_TRIAL, &error);
        enqueue_base[trial] = cpu_timing_call_batch(cpu_timing_noop_call,
                                                    CPU_TIMING_GE_CALLS_PER_TRIAL, &error);
        if (error < 0 && first_error == 0) first_error = error;
        last_enqueued = s_cpu_timing_ge_count;
        if (error == 0 && s_cpu_timing_ge_count == CPU_TIMING_GE_CALLS_PER_TRIAL) {
            update[trial] = cpu_timing_call_batch(cpu_timing_call_ge_update_stall,
                                                  CPU_TIMING_GE_CALLS_PER_TRIAL, &error);
            update_base[trial] = cpu_timing_call_batch(cpu_timing_noop_call,
                                                       CPU_TIMING_GE_CALLS_PER_TRIAL, &error);
            if (error < 0 && first_error == 0) first_error = error;
            last_update_attempts = s_cpu_timing_ge_index;
        } else {
            pass = 0;
        }
        if (error != 0 || !cpu_timing_ge_wait_idle()) pass = 0;
        if (pass) valid++;
        else break;
    }
    /* Reached on every path once sceGuInit has run: stop the GE if it is still
       busy, wait for it, then sceGuTerm, before any record is written. */
    probe_step(emulated, "cpu-timing", "gu-teardown");
    const GeGuTeardown gu_down = ge_gu_teardown(gu_rc, -1);
    const int idle = gu_down.idle;
    if (ready) {
        cpu_timing_emit_ge_cell(emulated, "syscall-ge-list-enqueue",
                                enqueue, enqueue_base, valid, cpu_mhz, first_error,
                                last_enqueued, last_update_attempts, pass && idle);
        cpu_timing_emit_ge_cell(emulated, "syscall-ge-list-update-stall",
                                update, update_base, valid, cpu_mhz, first_error,
                                last_enqueued, last_update_attempts, pass && idle);
    } else {
        cpu_timing_emit_ge_skip(emulated, "syscall-ge-list-enqueue");
        cpu_timing_emit_ge_skip(emulated, "syscall-ge-list-update-stall");
    }
    {
        uint32_t out[GE_GU_TEARDOWN_OUTS];
        ge_gu_teardown_outs(&gu_down, out);
        emit_record_extended(emulated, "PSP-CPU-TIMING-001", "cpu-timing-gu-teardown",
                             idle ? "PASS" : "TIMEOUT", (uint32_t)gu_down.draw_state,
                             out, GE_GU_TEARDOWN_OUTS);
    }
    return pass && idle;
}

static void run_cpu_timing(int emulated) {
    static const uint32_t normal_blocks[] = {2048u, 8192u, 32768u};
    static const uint32_t miss_blocks[] = {32u, 128u, CPU_TIMING_MISS_MAX_BLOCKS};
    const int boot_cpu = scePowerGetCpuClockFrequencyInt();
    const int boot_bus = scePowerGetBusClockFrequencyInt();
    const int clock_rc = scePowerSetClockFrequency(333, 333, 166);
    const int cpu_mhz = scePowerGetCpuClockFrequencyInt();
    const int bus_mhz = scePowerGetBusClockFrequencyInt();
    uint32_t clock_out[4] = {(uint32_t)boot_cpu, (uint32_t)boot_bus,
                             (uint32_t)cpu_mhz, (uint32_t)bus_mhz};
    emit_record_extended(emulated, "PSP-CPU-TIMING-001", "cpu-timing-clock",
                         clock_rc >= 0 && cpu_mhz == 333 && bus_mhz == 166 ? "PASS" : "FAIL",
                         (uint32_t)clock_rc, clock_out, 4);
    if (clock_rc < 0 || cpu_mhz != 333 || bus_mhz != 166) goto restore_clock;

    __asm__ volatile("ctc1 $0,$31" ::: "memory");
    for (uint32_t i = 0; i < CPU_TIMING_MISS_BYTES / sizeof(uint32_t); i++)
        s_cpu_timing_memory[i] = 0x5a5aa5a5u ^ i;
    sceKernelDcacheWritebackAll();

    for (size_t i = 0; i < sizeof(normal_blocks) / sizeof(normal_blocks[0]); i++) {
        const uint32_t blocks = normal_blocks[i];
        cpu_timing_emit_instruction(emulated, "alu-addu", cpu_timing_alu,
                                    cpu_timing_loop_empty, blocks, CPU_TIMING_OPS,
                                    (uint32_t)cpu_mhz, 0);
        cpu_timing_emit_instruction(emulated, "alu-shift", cpu_timing_shift,
                                    cpu_timing_loop_empty, blocks, CPU_TIMING_OPS,
                                    (uint32_t)cpu_mhz, 0);
        cpu_timing_emit_instruction(emulated, "alu-logic", cpu_timing_logic,
                                    cpu_timing_loop_empty, blocks, CPU_TIMING_OPS,
                                    (uint32_t)cpu_mhz, 0);
        cpu_timing_emit_instruction(emulated, "multu-mflo-pair", cpu_timing_mul_pair,
                                    cpu_timing_loop_empty, blocks, CPU_TIMING_OPS * 2u,
                                    (uint32_t)cpu_mhz, 0);
        cpu_timing_emit_instruction(emulated, "divu-mflo-pair", cpu_timing_div_pair,
                                    cpu_timing_loop_empty, blocks, CPU_TIMING_OPS * 2u,
                                    (uint32_t)cpu_mhz, 0);
        cpu_timing_emit_instruction(emulated, "load-cache-hit", cpu_timing_load_hit,
                                    cpu_timing_loop_empty, blocks, CPU_TIMING_OPS,
                                    (uint32_t)cpu_mhz, 0);
        cpu_timing_emit_instruction(emulated, "store-cache-hit", cpu_timing_store_hit,
                                    cpu_timing_loop_empty, blocks, CPU_TIMING_OPS,
                                    (uint32_t)cpu_mhz, 0);
        cpu_timing_emit_instruction(emulated, "branch-taken-delay", cpu_timing_branch_taken,
                                    cpu_timing_loop_empty, blocks, CPU_TIMING_OPS * 2u,
                                    (uint32_t)cpu_mhz, 0);
        cpu_timing_emit_instruction(emulated, "branch-not-taken-delay", cpu_timing_branch_not_taken,
                                    cpu_timing_loop_empty, blocks, CPU_TIMING_OPS * 2u,
                                    (uint32_t)cpu_mhz, 0);
        cpu_timing_emit_instruction(emulated, "branch-useful-delay", cpu_timing_branch_delay,
                                    cpu_timing_loop_empty, blocks, CPU_TIMING_OPS * 2u,
                                    (uint32_t)cpu_mhz, 0);
        cpu_timing_emit_instruction(emulated, "fpu-add-s", cpu_timing_fpu_add,
                                    cpu_timing_loop_empty, blocks, CPU_TIMING_OPS,
                                    (uint32_t)cpu_mhz, 0);
        cpu_timing_emit_instruction(emulated, "fpu-mul-s", cpu_timing_fpu_mul,
                                    cpu_timing_loop_empty, blocks, CPU_TIMING_OPS,
                                    (uint32_t)cpu_mhz, 0);
        cpu_timing_emit_instruction(emulated, "fpu-div-s", cpu_timing_fpu_div,
                                    cpu_timing_loop_empty, blocks, CPU_TIMING_OPS,
                                    (uint32_t)cpu_mhz, 0);
        cpu_timing_emit_instruction(emulated, "vfpu-add-s", cpu_timing_vfpu_add,
                                    cpu_timing_loop_empty, blocks, CPU_TIMING_OPS,
                                    (uint32_t)cpu_mhz, 0);
        cpu_timing_emit_instruction(emulated, "vfpu-mul-s", cpu_timing_vfpu_mul,
                                    cpu_timing_loop_empty, blocks, CPU_TIMING_OPS,
                                    (uint32_t)cpu_mhz, 0);
    }
    for (size_t i = 0; i < sizeof(miss_blocks) / sizeof(miss_blocks[0]); i++) {
        const uint32_t blocks = miss_blocks[i];
        cpu_timing_emit_instruction(emulated, "load-cache-miss", cpu_timing_load_miss,
                                    cpu_timing_loop_walk, blocks, CPU_TIMING_OPS,
                                    (uint32_t)cpu_mhz, 1);
        cpu_timing_emit_instruction(emulated, "store-cache-miss", cpu_timing_store_miss,
                                    cpu_timing_loop_walk, blocks, CPU_TIMING_OPS,
                                    (uint32_t)cpu_mhz, 1);
    }

    /* The display cell re-sets the displayed framebuffer to itself.  Standalone
       PSPLink (game context after a PSPLink reset) displays none, so there the
       probe displays its own 8888 buffer at the start of eDRAM, as a game
       would, and afterwards sets back what the PSP reported.  A set that
       changes the stride or format must wait for the next frame (IMMEDIATE
       returned 0x80000107 on 2026-10-27), so both changes use NEXTFRAME and
       wait for the vblank that latches them. */
    int frame_rc = sceDisplayGetFrameBuf(&s_cpu_timing_framebuffer,
                                         &s_cpu_timing_stride,
                                         &s_cpu_timing_format,
                                         PSP_DISPLAY_SETBUF_IMMEDIATE);
    const int frame_found_stride = s_cpu_timing_stride;
    const int frame_found_format = s_cpu_timing_format;
    int frame_owned = 0;
    int frame_restore = 0;
    if (frame_rc >= 0 && s_cpu_timing_framebuffer == NULL) {
        s_cpu_timing_framebuffer = sceGeEdramGetAddr();
        s_cpu_timing_stride = 512;
        s_cpu_timing_format = PSP_DISPLAY_PIXEL_FORMAT_8888;
        frame_rc = sceDisplaySetFrameBuf(s_cpu_timing_framebuffer, s_cpu_timing_stride,
                                         s_cpu_timing_format, PSP_DISPLAY_SETBUF_NEXTFRAME);
        frame_owned = frame_rc >= 0;
        if (frame_owned) (void)sceDisplayWaitVblankStart();
        else s_cpu_timing_framebuffer = NULL;
    }
    if (frame_rc >= 0 && s_cpu_timing_framebuffer != NULL) {
        cpu_timing_emit_syscall(emulated, "syscall-display-setframebuf",
                                cpu_timing_call_setframebuf, CPU_TIMING_SYSCALL_CALLS,
                                1u, (uint32_t)cpu_mhz);
    } else {
        cpu_timing_emit_syscall_skip(emulated, "syscall-display-setframebuf",
                                     CPU_TIMING_SYSCALL_CALLS, (uint32_t)cpu_mhz);
    }
    if (frame_owned) {
        frame_restore = sceDisplaySetFrameBuf(NULL, frame_found_stride, frame_found_format,
                                              PSP_DISPLAY_SETBUF_NEXTFRAME);
        if (frame_restore >= 0) (void)sceDisplayWaitVblankStart();
    }
    uint32_t frame_out[5] = {(uint32_t)frame_rc,
                             (uint32_t)(uintptr_t)s_cpu_timing_framebuffer,
                             (uint32_t)s_cpu_timing_stride,
                             (uint32_t)s_cpu_timing_format,
                             (uint32_t)frame_restore};
    emit_record_extended(emulated, "PSP-CPU-TIMING-001", "cpu-timing-framebuffer",
                         frame_rc >= 0 && s_cpu_timing_framebuffer != NULL ? "PASS" : "SKIP",
                         (uint32_t)frame_owned, frame_out, 5);
    cpu_timing_emit_syscall(emulated, "syscall-display-accumulated-hcount",
                            cpu_timing_call_hcount, CPU_TIMING_SYSCALL_CALLS,
                            1u, (uint32_t)cpu_mhz);
    probe_step(emulated, "cpu-timing", "ge-idle-precondition");
    const int ge_idle = cpu_timing_ge_wait_idle();
    uint32_t ge_idle_out[2] = {(uint32_t)ge_idle, (uint32_t)cpu_mhz};
    emit_record_extended(emulated, "PSP-CPU-TIMING-001", "cpu-timing-ge-idle",
                         ge_idle ? "PASS" : "SKIP", (uint32_t)ge_idle,
                         ge_idle_out, 2);
    if (ge_idle) {
        cpu_timing_measure_drawsync(emulated, (uint32_t)cpu_mhz);
        (void)cpu_timing_measure_ge_calls(emulated, (uint32_t)cpu_mhz);
    } else {
        uint32_t drawsync_out[4] = {CPU_TIMING_DRAW_SYNC_CALLS, 0u, 0u,
                                    (uint32_t)cpu_mhz};
        emit_record_extended(emulated, "PSP-CPU-TIMING-001", "syscall-ge-drawsync-done",
                             "SKIP", 0u, drawsync_out, 4);
        cpu_timing_emit_ge_skip(emulated, "syscall-ge-list-enqueue");
        cpu_timing_emit_ge_skip(emulated, "syscall-ge-list-update-stall");
        cpu_timing_emit_gu_teardown_skip(emulated);
    }
    cpu_timing_emit_vblank(emulated);

    s_cpu_timing_sema = sceKernelCreateSema("cpu-time", 0, 0, 1, NULL);
    const int lw_create = sceKernelCreateLwMutex(&s_cpu_timing_lwmutex,
                                                "cpu-time", 0, 0, NULL);
    uint32_t sync_out[2] = {(uint32_t)s_cpu_timing_sema, (uint32_t)lw_create};
    emit_record_extended(emulated, "PSP-CPU-TIMING-001", "cpu-timing-sync-setup",
                         s_cpu_timing_sema >= 0 && lw_create >= 0 ? "PASS" : "FAIL",
                         (uint32_t)lw_create, sync_out, 2);
    if (s_cpu_timing_sema >= 0 && lw_create >= 0) {
        cpu_timing_emit_syscall(emulated, "syscall-sema-signal-wait",
                                cpu_timing_call_sema_pair, CPU_TIMING_SYSCALL_CALLS,
                                2u, (uint32_t)cpu_mhz);
        cpu_timing_emit_syscall(emulated, "syscall-lwmutex-lock-unlock",
                                cpu_timing_call_lwmutex_pair, CPU_TIMING_SYSCALL_CALLS,
                                2u, (uint32_t)cpu_mhz);
    } else {
        const uint32_t calls = CPU_TIMING_SYSCALL_CALLS * 2u;
        cpu_timing_emit_syscall_skip(emulated, "syscall-sema-signal-wait",
                                     calls, (uint32_t)cpu_mhz);
        cpu_timing_emit_syscall_skip(emulated, "syscall-lwmutex-lock-unlock",
                                     calls, (uint32_t)cpu_mhz);
    }
    if (lw_create >= 0) (void)sceKernelDeleteLwMutex(&s_cpu_timing_lwmutex);

restore_clock:
    {
        const int restore_rc = scePowerSetClockFrequency(boot_cpu, boot_cpu, boot_bus);
        uint32_t done_out[3] = {(uint32_t)restore_rc,
                                (uint32_t)scePowerGetCpuClockFrequencyInt(),
                                (uint32_t)scePowerGetBusClockFrequencyInt()};
        emit_record_extended(emulated, "PSP-CPU-TIMING-001", "cpu-timing-done",
                             restore_rc >= 0 ? "PASS" : "FAIL",
                             (uint32_t)restore_rc, done_out, 3);
        uint32_t complete_out[1] = {CPU_TIMING_RESULT_COUNT};
        emit_record_extended(emulated, "PSP-CPU-TIMING-001", "cpu-timing-complete",
                             "PASS", CPU_TIMING_RESULT_COUNT, complete_out, 1);
    }
}
#undef CPU_TIMING_REPEAT_8
#endif

int main(int argc, char *argv[]) {
    (void)argc;
    (void)argv;
    s_probe_main_thread = sceKernelGetThreadId();
#if defined(__mips__)
    uint32_t boot_fcr31 = 0;
    /* Save FCR31 before probe code; the FPU vector case then starts from zero. */
    __asm__ volatile("cfc1 %0, $31" : "=r"(boot_fcr31) :: "memory");
    s_boot_fcr31 = boot_fcr31;
    s_have_fcr31_state = 1;
#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_FPU_VECTOR || PSP_ORACLE_CASE == PSP_ORACLE_CASE_FPU_CC
    __asm__ volatile("ctc1 $0, $31" ::: "memory");
#endif
#endif
    s_boot_cpu_mhz = scePowerGetCpuClockFrequencyInt();
    s_boot_bus_mhz = scePowerGetBusClockFrequencyInt();
    s_have_clock_state = s_boot_cpu_mhz > 0 && s_boot_bus_mhz > 0;
    const int emulated = emulator_present();
    /* Unbuffered stdout so a probe-induced exception stays attributable to
       the exact record instead of losing buffered output. Zero semantic
       effect on emitted records. */
    setvbuf(stdout, NULL, _IONBF, 0);
    char line[320];

    /* uint32_t is `unsigned long` in the PSP newlib ABI, so %x must be fed an
       explicitly-converted unsigned int or psp-gcc warns under -Wformat.
       The device reports its build commit so the host can compare it with the
       staged source. It cannot hash its module image, so binary_sha256 remains
       an explicit placeholder and is recorded as a host-measured digest. */
    snprintf(line, sizeof(line),
             "NAKAGAWA_PSP_META schema=1 source=%s model=unknown firmware=unknown "
             "binary_sha256=0000000000000000000000000000000000000000000000000000000000000000 "
             "source_commit=" PROBE_BUILD_COMMIT " fixture=%s\n",
             emulated ? "ppsspp" : "psp", FIXTURE_BUILD_ID);
    emit(emulated, line);
#ifdef PROBE_HOST0_LOG
    if (!emulated) {
        SceUID fd = sceIoOpen(PROBE_HOST0_LOG,
                              PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
        if (fd >= 0) {
            sceIoWrite(fd, line, strlen(line));
            sceIoClose(fd);
        }
    }
#endif

#if PSP_ORACLE_CASE == PSP_ORACLE_CASE_CALLBACK
    uint32_t out0 = 0;
    uint32_t out1 = 0;
    uint32_t out2 = 0;
    uint32_t out3 = 0;
    const int pass = run_callback_case(&out0, &out1, &out2, &out3);
    emit_test(emulated, "callback-notify-check", pass, pass ? 1u : 0u,
              out0, out1, out2, out3);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_WAIT_CANCEL
    uint32_t out0 = 0;
    uint32_t out1 = 0;
    uint32_t out2 = 0;
    uint32_t out3 = 0;
    const int pass = (int)run_wait_cancel_case(&out0, &out1, &out2, &out3);
    emit_test(emulated, "wait-cancel", pass, pass ? 1u : 0u,
              out0, out1, out2, out3);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_THREAD_LIFECYCLE
    uint32_t out0 = 0;
    uint32_t out1 = 0;
    uint32_t out2 = 0;
    uint32_t out3 = 0;
    const int pass = run_thread_lifecycle_case(&out0, &out1, &out2, &out3);
    emit_test(emulated, "thread-lifecycle", pass, pass ? 1u : 0u,
              out0, out1, out2, out3);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_THREAD_DELETE
    uint32_t out[10] = {0};
    const int pass = (int)run_thread_delete_case(&out[0], &out[1], &out[2], &out[3],
                                                 &out[4], &out[5], &out[6], &out[7], &out[8], &out[9]);
    emit_test_extended(emulated, "thread-delete-lifecycle", pass, pass ? 1u : 0u,
                       out, sizeof(out) / sizeof(out[0]));
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_THREAD_DELETE_FOLLOWUP
    uint32_t out[17] = {0};
    const int pass = (int)run_thread_delete_followup_case(
        &out[0], &out[1], &out[2], &out[3], &out[4], &out[5], &out[6], &out[7],
        &out[8], &out[9], &out[10], &out[11], &out[12], &out[13], &out[14],
        &out[15], &out[16], 0);
    emit_test_extended(emulated, "thread-delete-followup", pass, pass ? 1u : 0u,
                       out, 15);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_THREAD_DELETE_EXPLICIT
    uint32_t out[17] = {0};
    const int pass = (int)run_thread_delete_followup_case(
        &out[0], &out[1], &out[2], &out[3], &out[4], &out[5], &out[6], &out[7],
        &out[8], &out[9], &out[10], &out[11], &out[12], &out[13], &out[14],
        &out[15], &out[16], 1);
    emit_test_extended(emulated, "thread-delete-explicit", pass, pass ? 1u : 0u,
                       out, 15);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_THREAD_DELETE_BOUNDARY
    uint32_t out[17] = {0};
    const int pass = (int)run_thread_delete_followup_case(
        &out[0], &out[1], &out[2], &out[3], &out[4], &out[5], &out[6], &out[7],
        &out[8], &out[9], &out[10], &out[11], &out[12], &out[13], &out[14],
        &out[15], &out[16], 2);
    emit_test_extended(emulated, "thread-delete-boundary", pass, pass ? 1u : 0u,
                       out, sizeof(out) / sizeof(out[0]));
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_CONCURRENCY
    run_dmac_concurrency(emulated);
#elif PSP_ORACLE_CASE >= PSP_ORACLE_CASE_DMAC_INVALID_TAIL_MEMCPY_DST && \
      PSP_ORACLE_CASE <= PSP_ORACLE_CASE_DMAC_INVALID_TAIL_TRY_SRC
    run_dmac_invalid_tail(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_INVALID_TAIL_S0
    run_dmac_invalid_tail(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_DISPLAY_MASK_VCOUNT
    run_display_mask_vcount(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_DISPLAY_MASK_DUTY
    run_display_mask_duty(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_DISPLAY_GE_MASK
    run_display_ge_mask(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_TRANSPORT_WRITE
    uint32_t tout[5] = {0};
    const int tpass = run_transport_write_case(emulated, tout);
    if (tpass != 0) {
        emit_record_extended(emulated, "PSP-TRANSPORT-001",
                             "host0-write-readback", "FAIL",
                             (uint32_t)tpass, tout, 5);
    }
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_THREAD_EXIT_DELETE
    run_thread_exit_delete(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_SURVEY
    run_dmac_survey(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_SIZE_MATRIX || \
      PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_SIZE_MATRIX_CELL
    run_dmac_size_matrix(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_CTRL_CLOCK
    run_ctrl_clock(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_FPU_VECTOR
    run_fpu_vector(emulated, boot_fcr31);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_VFPU_COMPARE
    run_vfpu_compare(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_VFPU_TRANSCENDENTAL_CORPUS
    run_vfpu_transcendental_corpus(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_TEARDOWN_TEST
    run_teardown_test(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_IO_MATRIX
    run_io_matrix(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_AUDIO_QUERY
    run_audio_query(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_CACHE_ALIAS
    run_cache_alias(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_MODEL_PROFILE
    run_model_profile(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_DISPLAY_WAIT_LATE
    run_display_wait_late(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_DISPLAY_WAIT_PRIORITY
    run_display_wait_priority(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_DISPLAY_VBLANK_WINDOW
    run_display_vblank_window(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_MUTEX_REFER_UNLOCKED
    uint32_t out0 = 0, out1 = 0, out2 = 0, out3 = 0, out4 = 0;
    const int pass = (int)run_mutex_refer_unlocked_case(&out0, &out1, &out2, &out3, &out4);
    uint32_t out[5] = {out0, out1, out2, out3, out4};
    emit_mutex_test(emulated, "mutex-refer-unlocked", pass, pass ? 1u : 0u, out, 5);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_MUTEX_TIMEOUT_QUANTA
    uint32_t out[17] = {0};
    const int pass = (int)run_mutex_timeout_quanta_case(out, 17);
    emit_mutex_test(emulated, "mutex-timeout-quanta", pass, pass ? 1u : 0u, out, 17);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_MUTEX_PRIORITY_INHERITANCE
    uint32_t out[7] = {0};
    const int pass = (int)run_mutex_priority_inheritance_case(&out[0], &out[1], &out[2], &out[3], &out[4], &out[5], &out[6]);
    emit_mutex_test(emulated, "mutex-priority-inheritance", pass, pass ? 1u : 0u, out, 7);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_MUTEX_INTERRUPT_CONTEXT
    run_mutex_interrupt_context_case(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_MBX_DELETE_WAIT
    run_mbx_delete_wait(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_GE_NAN
    run_ge_nan(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_DMAC_CELLS
    run_dmac_cells(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_DELAY_ZERO
    run_delay_zero(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_KERNEL_ALARM
    run_kernel_alarm(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_THREAD_SCHEDULER
    run_thread_scheduler(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_WAIT_OUTCOMES
    run_wait_outcomes(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_GE_BREAK_CONTINUE
    run_ge_break_continue(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_GE_SYNC_IDS
    run_ge_sync_ids(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_GE_SIGNAL || PSP_ORACLE_CASE == PSP_ORACLE_CASE_GE_SIGNAL_HANDLERS
    run_ge_signal(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_REFER_STATUS_SIZE
    run_refer_status_size(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_REGISTRY_READONLY
    run_registry_readonly(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_KERNEL_MISC
    run_kernel_misc(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_SYSCLOCK_NULL
    run_sysclock_null(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_SYSCLOCK_MORE || PSP_ORACLE_CASE == PSP_ORACLE_CASE_SYSCLOCK_RISK
    run_sysclock_more(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_MS_FREE
    run_ms_free(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_LLSC_LINK
    run_llsc_link(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_FPU_CC
    run_fpu_cc(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_REGISTRY_FONT
    run_registry_font(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_FONT_FILES
    run_font_files(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_UMD_IO
    run_umd_io(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_UMD_RAW_READ
    run_umdraw(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_FONT_LIST
    run_font_list(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_VRAM_MIRROR
    run_vram_mirror(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_LATE_PRX_TARGET
    run_late_prx_target(emulated); /* parks; never returns */
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_AT3_DECODE
    run_at3_decode(emulated); /* ends in probe_teardown, which parks until modstop */
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_FAKE_SUCCESS
    run_fake_success(emulated); /* ends in probe_teardown, which parks until modstop */
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_FONT_USERPGF
    run_font_userpgf(emulated); /* probe_teardown below parks until modstop */
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_GE_TIMING
    run_ge_timing(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_CPU_TIMING
    run_cpu_timing(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_THREAD_K0_BLOCK
    run_thread_k0_block(emulated);
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_INIT
    run_sas_init(emulated); /* ends in probe_teardown, which parks until modstop */
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_AT3_DELAY_SWEEP
    run_at3_delay_sweep(emulated); /* ends in probe_teardown, which parks until modstop */
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_AT3_SYNTH_SWEEP
    run_at3_synth_sweep(emulated); /* ends in probe_teardown, which parks until modstop */
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_MPEG_YCBCR
    run_mpeg_ycbcr(emulated); /* ends in probe_teardown, which parks until modstop */
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_ADSR
    run_sas_adsr(emulated); /* ends in probe_teardown, which parks until modstop */
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_MIX
    run_sas_mix(emulated); /* ends in probe_teardown, which parks until modstop */
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_KEY
    run_sas_key(emulated); /* ends in probe_teardown, which parks until modstop */
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_NEXT
    run_sas_next(emulated); /* ends in probe_teardown, which parks until modstop */
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_OFF
    run_sas_off(emulated); /* ends in probe_teardown, which parks until modstop */
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_REST
    run_sas_rest(emulated); /* ends in probe_teardown, which parks until modstop */
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_AT3_CALLS
    run_at3_calls(emulated); /* ends in probe_teardown, which parks until modstop */
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_AT3_STARTS
    run_at3_starts(emulated); /* ends in probe_teardown, which parks until modstop */
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_AT3_REFUSALS
    run_at3_refusals(emulated); /* ends in probe_teardown, which parks until modstop */
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_AUDIO_CHAN
    run_audio_chan(emulated); /* ends in probe_teardown, which parks until modstop */
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_AUDIO_CALLS
    run_audio_calls(emulated); /* ends in probe_teardown, which parks until modstop */
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_REV || PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_REV_SET || \
    PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_VOICE || PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_EFFECT
    run_sas_rev(emulated); /* ends in probe_teardown, which parks until modstop */
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_END
    run_sas_end(emulated); /* ends in probe_teardown, which parks until modstop */
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_SAS_ATRAC3
    run_sas_atrac3(emulated); /* ends in probe_teardown, which parks until modstop */
#elif PSP_ORACLE_CASE == PSP_ORACLE_CASE_VCODEC_WORDS
    run_vcodec_words(emulated); /* ends in probe_teardown, which parks until modstop */
#else
    const uint32_t sum = nakagawa_psp_oracle_sum_u32(100);
    snprintf(line, sizeof(line),
             "NAKAGAWA_PSP_TEST schema=1 test_id=PSP-SMOKE-001 case_id=sum-1-to-100 "
             "status=%s result=0x%08x out0=0x%08x\n",
             sum == 5050 ? "PASS" : "FAIL", (unsigned int)sum, sum == 5050 ? 1u : 0u);
    probe_emit_durable(emulated, line, strlen(line));
#endif

    probe_teardown(emulated);
}
#endif /* defined(__mips__) */
