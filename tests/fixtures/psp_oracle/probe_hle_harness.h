// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors
//
// The PSP probe harness every probe_*.c family source shares: the durable log writer, the
// NAKAGAWA_PSP_* record lines, the host0 round trip probe.c's teardown performs, the end of
// run and (unless PROBE_HLE_HARNESS_NO_LIFECYCLE is defined) the module lifecycle in which
// main parks until module_stop asks it to end. Not a standalone header: the includer
// provides the PSPSDK and C headers, HLE_LOG, HLE_TEST_ID, HLE_CAMPAIGN_ID and HLE_DONE_ID,
// and includes it once, at file scope.

#ifndef NK_PROBE_HLE_HARNESS_H
#define NK_PROBE_HLE_HARNESS_H

#ifdef NK_PROBE_MODULE_CALLS
/* What the module-call cases (probe_kernel_semantics.c) and their helper module
   (probe_hle_nostart_helper.c, -DNK_HELPER_MODULE_CALLS) agree on: the block module_start is given
   and the words the helper writes back. */
#define MC_SENTINEL 0xA5A5A5A5u
#define MC_MAGIC 0x4E4B4D43u
#define MC_START_MARK 0x5E1F0021u
#define MC_STOP_MARK 0x5E1F0022u
#define MC_THREAD_MARK 0x5E1F0023u
#define MC_AFTER_MARK 0x5E1F0024u

/* What the helper's own thread does, if module_start makes one. */
#define MC_THREAD_NONE 0u
#define MC_THREAD_SLEEPS 1u
#define MC_THREAD_STOPS_ITSELF 2u        /* sceKernelStopUnloadSelfModuleWithStatus */
#define MC_THREAD_SELF_STOPS 3u          /* sceKernelSelfStopUnloadModule */
#define MC_THREAD_KIND 0xFFu
#define MC_THREAD_BESIDE 0x100u          /* and module_start makes a second thread first, which sleeps */
/* What module_start leaves armed (hle-unload-armed, #5333): self_argp is then an McArm. */
#define MC_ARM_ALARM 0x200u
#define MC_ARM_VTIMER 0x400u
#define MC_ARM_VBLANK 0x800u
#define MC_ARM_ANY (MC_ARM_ALARM | MC_ARM_VTIMER | MC_ARM_VBLANK)
#define MC_VBLANK_SUBS 16u

/* The block module_start gets. Every pointer is the probe's memory, which outlives the helper. */
typedef struct {
    uint32_t magic;
    uint32_t *words;         /* MC_WORDS words */
    uint32_t start_result;   /* what module_start returns */
    uint32_t start_delay_us;
    uint32_t thread;         /* MC_THREAD_* */
    uint32_t self_exit;      /* sceKernelStopUnloadSelfModuleWithStatus: exit status, ... */
    uint32_t self_args;
    void *self_argp;
    int *self_status;        /* never NULL when the call is made */
} McBlock;

/* The probe's memory too. */
typedef struct {
    uint32_t due_us;
    void *handler;           /* the probe's own function; NULL: the one in the helper's code */
    uint32_t *count;         /* the handler's argument: the word it counts in */
    uint32_t object;         /* back: the alarm, the timer or the number of the VBLANK handler */
    uint32_t rc[3];
    uint32_t armed_at;
    uint32_t code;           /* back: where the helper's own handlers are, and their size in words */
    uint32_t code_words;
} McArm;

enum {
    MC_W_START, MC_W_START_COUNT, MC_W_START_ARGS, MC_W_START_ARGP, MC_W_START_FIRST,
    MC_W_START_TID, MC_W_START_PRIO, MC_W_START_STACK, MC_W_START_ATTR, MC_W_START_MODID,
    MC_W_STOP, MC_W_STOP_COUNT, MC_W_STOP_ARGS, MC_W_STOP_ARGP, MC_W_STOP_FIRST,
    MC_W_STOP_TID, MC_W_STOP_PRIO, MC_W_STOP_STACK, MC_W_STOP_ATTR, MC_W_STOP_MODID,
    MC_W_ANCHOR, MC_W_DATA, MC_W_THREAD, MC_W_THREAD_MARK, MC_W_THREAD_MODID,
    MC_W_SELF_RETURN, MC_W_SELF_AFTER,
    MC_W_SET_STOP_RESULT,    /* the probe writes these two; module_stop reads them */
    MC_W_SET_STOP_DELAY,
    MC_W_BESIDE,             /* the second thread */
    MC_WORDS
};

/* PSPSDK declares neither in its user headers. */
extern int sceKernelGetModuleId(void);
extern int sceKernelStopUnloadSelfModuleWithStatus(int exitstatus, SceSize argsize, void *argp,
                                                   int *status, SceKernelSMOption *option);

/* The complete user-mode ModuleMgrForUser import block, one contiguous stub run (see
   threadman_user_imports.S). PSPSDK ships GetModuleId and StopUnloadSelfModuleWithStatus only as
   kernel stubs, so those two NIDs are the ones src/rt/nid_names.h carries; the rest match PSPSDK. */
__asm__(
    ".include \"pspimport.s\"\n"
    "IMPORT_START \"ModuleMgrForUser\", 0x40010000\n"
    "IMPORT_FUNC \"ModuleMgrForUser\", 0x977DE386, sceKernelLoadModule\n"
    "IMPORT_FUNC \"ModuleMgrForUser\", 0x50F0C1EC, sceKernelStartModule\n"
    "IMPORT_FUNC \"ModuleMgrForUser\", 0xD1FF982A, sceKernelStopModule\n"
    "IMPORT_FUNC \"ModuleMgrForUser\", 0x2E0911AA, sceKernelUnloadModule\n"
    "IMPORT_FUNC \"ModuleMgrForUser\", 0xD675EBB8, sceKernelSelfStopUnloadModule\n"
    "IMPORT_FUNC \"ModuleMgrForUser\", 0x8F2DF740, sceKernelStopUnloadSelfModuleWithStatus\n"
    "IMPORT_FUNC \"ModuleMgrForUser\", 0xF0A26395, sceKernelGetModuleId\n"
    "IMPORT_FUNC \"ModuleMgrForUser\", 0xD8B73127, sceKernelGetModuleIdByAddress\n"
    "IMPORT_FUNC \"ModuleMgrForUser\", 0x748CBED9, sceKernelQueryModuleInfo\n"
    ".text\n");
#endif /* NK_PROBE_MODULE_CALLS */

#ifdef NK_PROBE_DIALOG_FRAME
/* A frame for a case that shows a system dialog. The dialog draws over the program's own picture,
   with the GE, and is seen only while the program shows one. Started from the game menu, PSPLink
   shows none: on 2026-12-01 (boot 276) a dialog ran on a black screen and nobody could answer it.

   hle_over_frame() runs a case's cells over such a picture (two of 480x272, 8888, at VRAM 0 and
   0x88000, depth at 0x110000). A dialog's poll loop calls hle_frame_begin(), then the dialog's
   Update, the vblank and hle_frame_end(), as a game does.

   No wait for the GE is without a bound, and libpspgu's GE callbacks, which are code of this
   module, are always removed before the case returns. The three functions below are probe.c's (its
   comments say why each step is there), and tools/test_psp_oracle.py keeps the two copies alike. */
#include <pspdisplay.h>
#include <pspge.h>
#include <pspgu.h>

#define GE_IDLE_DEADLINE_US 500000u
#define GE_IDLE_POLL_US 100u

typedef struct {
    int list_state;
    int draw_state;
    uint32_t elapsed_us;
    int idle;
} GeIdleWait;

typedef struct {
    uint32_t reset_issued;
    int reset_rc;
    int draw_state;
    uint32_t elapsed_us;
    int idle;
    uint32_t term_called;
} GeGuTeardown;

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

static int ge_reset_queues(GeIdleWait *after) {
    PspGeBreakParam param;
    memset(&param, 0, sizeof(param));
    const int rc = sceGeBreak(1, &param);
    *after = ge_wait_idle(-1, GE_IDLE_DEADLINE_US);
    return rc;
}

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

static unsigned int __attribute__((aligned(64))) s_frame_list[1024];
static int s_frame_on;

/* The next picture, cleared to `colour` (0xAABBGGRR). */
static void hle_frame_begin(uint32_t colour)
{
    if (!s_frame_on) {
        return;
    }
    sceGuStart(GU_DIRECT, s_frame_list);
    sceGuClearColor(colour);
    sceGuClearDepth(0);
    sceGuClear(GU_COLOR_BUFFER_BIT | GU_DEPTH_BUFFER_BIT);
    sceGuFinish();
    (void)ge_wait_idle(-1, GE_IDLE_DEADLINE_US);
}

/* After the vblank: show it. */
static void hle_frame_end(void)
{
    if (s_frame_on) {
        (void)sceGuSwapBuffers();
    }
}

/* `run` over the frame: what it returns, or 0 when there was no frame or the GE stayed busy. */
static int hle_over_frame(int (*run)(void))
{
    const int init_rc = sceGuInit();
    if (init_rc >= 0) {
        sceGuStart(GU_DIRECT, s_frame_list);
        sceGuDrawBuffer(GU_PSM_8888, (void *)0, 512);
        sceGuDispBuffer(480, 272, (void *)0x88000, 512);
        sceGuDepthBuffer((void *)0x110000, 512);
        sceGuOffset(2048 - 240, 2048 - 136);
        sceGuViewport(2048, 2048, 480, 272);
        sceGuDepthRange(0xc350, 0x2710);
        sceGuScissor(0, 0, 480, 272);
        sceGuEnable(GU_SCISSOR_TEST);
        sceGuFinish();
        (void)ge_wait_idle(-1, GE_IDLE_DEADLINE_US);
        (void)sceDisplayWaitVblankStart();
        sceGuDisplay(GU_TRUE);
        s_frame_on = 1;
    }
    const int ok = run();
    if (s_frame_on) {
        s_frame_on = 0;
        sceGuDisplay(GU_FALSE);
    }
    const GeGuTeardown down = ge_gu_teardown(init_rc, -1);
    return ok && init_rc >= 0 && down.idle;
}
#endif /* NK_PROBE_DIALOG_FRAME */

#ifndef NK_PROBE_MODULE_CALLS_HELPER   /* the helper module writes no record */

static int s_log_failed;
static uint32_t s_records;

/* Durable line writer: open, write everything, close. A later hang or fault
   keeps every line already written. `truncate` starts a fresh log. */
static void hle_write(const char *line, int truncate)
{
    const int flags = PSP_O_WRONLY | PSP_O_CREAT | (truncate ? PSP_O_TRUNC : PSP_O_APPEND);
    const SceUID fd = sceIoOpen(HLE_LOG, flags, 0777);
    if (fd < 0) {
        s_log_failed = 1;
        return;
    }
    const size_t length = strlen(line);
    size_t offset = 0;
    while (offset < length) {
        const int wrote = sceIoWrite(fd, line + offset, (SceSize)(length - offset));
        if (wrote <= 0) {
            s_log_failed = 1;
            break;
        }
        offset += (size_t)wrote;
    }
    if (sceIoClose(fd) < 0) {
        s_log_failed = 1;
    }
}

static void hle_begin(void)
{
    static const char meta[] =
        "NAKAGAWA_PSP_META schema=1 source=psp model=unknown firmware=unknown "
        "binary_sha256=0000000000000000000000000000000000000000000000000000000000000000 "
        "source_commit=" PROBE_BUILD_COMMIT " fixture=hle-measure\n";
    hle_write(meta, 1);
}

/* Progress marker written durably before a call that could hang or fault. The
   step name is the measurement case about to run, so a hang names its cell. */
static void hle_step(const char *step)
{
    static char line[200];
    snprintf(line, sizeof(line), "NAKAGAWA_PSP_STEP schema=1 case_id=%s step=%s\n",
             HLE_CAMPAIGN_ID, step);
    hle_write(line, 0);
}

static void hle_emit(const char *case_id, const char *status, uint32_t result,
                     const uint32_t *out, uint32_t count)
{
    static char line[1536];
    int n = snprintf(line, sizeof(line),
                     "NAKAGAWA_PSP_TEST schema=1 test_id=%s case_id=%s status=%s result=0x%08x",
                     HLE_TEST_ID, case_id, status, (unsigned int)result);
    for (uint32_t i = 0; i < count && n > 0 && n < (int)sizeof(line) - 32; i++) {
        n += snprintf(line + n, sizeof(line) - (size_t)n, " out%u=0x%08x", (unsigned int)i,
                      (unsigned int)out[i]);
    }
    if (n > 0 && n < (int)sizeof(line) - 2) {
        line[n] = '\n';
        line[n + 1] = '\0';
        hle_write(line, 0);
    }
}

static void hle_record(const char *case_id, const char *status, uint32_t result,
                       const uint32_t *out, uint32_t count)
{
    s_records++;
    hle_emit(case_id, status, result, out, count);
}

/* The host0 round trip probe.c's teardown performs (PROBE_HOST0_ROUNDTRIP_PATH and
   probe_host0_roundtrip there): 64 bytes, byte i = (0x5A ^ (i * 0x25 + (i >> 3))) & 0xFF,
   written with truncate, then read back and compared. The runner's
   _verify_host0_roundtrip reads the file after unload, so every family leaves it.
   probe.c is a separate translation unit, so the contract is repeated here and
   tools/test_psp_oracle.py pins both copies. */
#define HLE_ROUNDTRIP_PATH "host0:/nakagawa_transport_write.bin"
#define HLE_ROUNDTRIP_BYTES 64u

static int hle_host0_roundtrip(void)
{
    uint8_t expected[HLE_ROUNDTRIP_BYTES];
    uint8_t observed[HLE_ROUNDTRIP_BYTES];
    for (size_t i = 0; i < sizeof(expected); i++) {
        expected[i] = (uint8_t)(0x5Au ^ (i * 0x25u + (i >> 3)));
    }
    memset(observed, 0, sizeof(observed));
    SceUID fd = sceIoOpen(HLE_ROUNDTRIP_PATH, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
    if (fd < 0) {
        return 0;
    }
    const int written = sceIoWrite(fd, expected, (SceSize)sizeof(expected));
    const int write_close = sceIoClose(fd);
    if (written != (int)sizeof(expected) || write_close < 0) {
        return 0;
    }
    fd = sceIoOpen(HLE_ROUNDTRIP_PATH, PSP_O_RDONLY, 0);
    if (fd < 0) {
        return 0;
    }
    const int read = sceIoRead(fd, observed, (SceSize)sizeof(observed));
    const int read_close = sceIoClose(fd);
    return read == (int)sizeof(observed) && read_close >= 0 &&
           memcmp(expected, observed, sizeof(expected)) == 0;
}

/* Shared end of run, after every measurement and its cleanup. The round trip
   is host I/O only, so it cannot change a cell already recorded. As in probe.c's
   teardown, a failed round trip makes the completion status FAIL. */
static void hle_finish(int ok)
{
    const uint32_t count = s_records;
    hle_emit(HLE_DONE_ID, "PASS", 0, &count, 1);
    const int roundtrip = hle_host0_roundtrip();
    static char line[96];
    snprintf(line, sizeof(line), "NAKAGAWA_PSP_COMPLETE schema=1 status=%s\n",
             (ok && !s_log_failed && roundtrip) ? "PASS" : "FAIL");
    hle_write(line, 0);
}

#ifndef PROBE_HLE_HARNESS_NO_LIFECYCLE
/* Module lifecycle, as in probe.c: main parks until module_stop asks it to end,
   then runs the CRT's de-initialisation and exits; module_stop deletes it. */
static volatile SceUID s_hle_main_thread = -1;
static volatile int s_hle_stop_requested;
extern void _fini(void);
extern void __libcglue_deinit(void);
#define HLE_MAIN_STOP_TIMEOUT_US 1000000u

static void hle_park_until_stop(void)
{
    while (!s_hle_stop_requested) {
        sceKernelSleepThread();
    }
    _fini();
    __libcglue_deinit();
    sceKernelExitThread(0);
}
#endif /* PROBE_HLE_HARNESS_NO_LIFECYCLE */

#endif /* NK_PROBE_MODULE_CALLS_HELPER */

#endif /* NK_PROBE_HLE_HARNESS_H */
