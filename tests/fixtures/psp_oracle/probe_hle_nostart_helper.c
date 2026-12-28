// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors
//
// Helper modules for CASE=hle-module-nostart (PSP-HLE-MODULE-NOSTART-001, probe_hle_measure.c,
// #3939). They are not probes: they never write a record and are only loaded by that case from
// host0. All three are linked without the SDK's crt0_prx (-nostartfiles) and with an ELF entry
// of 0xFFFFFFFF, so none has a module_start, a module_bootstart or a usable entry point, the
// way a plain library module on a game disc can be built:
//
//   CASE=hle-nostart-helper   (hle_nostart_helper.prx): exports only module_info.
//   CASE=hle-nostart-lib-helper (hle_nostart_lib_helper.prx, -DNK_HELPER_LIBRARY): module_info
//                             and one user library, NkNoStartHelper, with one function.
//   CASE=hle-stoponly-helper  (hle_stoponly_helper.prx, -DNK_HELPER_WITH_STOP): module_info and
//                             a module_stop, and no start routine.
//
// module_stop (the stop-only helper) reads the first word of its argument block as the address
// of the probe's 4-word marker buffer and, when the block holds at least 4 bytes and that word is
// not zero, writes the stop marker, the argument size and a call count there, then returns 0.
// Nothing else is touched. The module has no thread of its own and calls no import.
//
// Case 242, CASE=hle-module-calls-helper (-DNK_HELPER_MODULE_CALLS), is another module: the one
// CASE=hle-module-calls, hle-module-calls-edge (#6094), hle-module-self-live (#5656) and
// hle-unload-armed (#5333) load
// (host0:/hle_module_calls_helper.prx).
// It has a module_start and a module_stop of its own, still no crt0_prx, and the usual entry point.
// module_start reads an McBlock (probe_hle_harness.h) from its arguments and writes what it saw into
// the probe's words; without a block it touches nothing and returns 0. module_stop writes to the
// same words and returns the result the probe put there. The module's own thread, when asked for,
// either sleeps or calls sceKernelStopUnloadSelfModuleWithStatus or, for hle-module-self-live (292),
// sceKernelSelfStopUnloadModule once; that case also asks for a second thread, which sleeps.
// For hle-unload-armed (246) module_start leaves one alarm, timer or VBLANK handler armed.

#include <pspkernel.h>
#include <pspintrman.h>
#include <stddef.h>
#include <stdint.h>

#ifdef NK_HELPER_MODULE_CALLS
#define NK_PROBE_MODULE_CALLS
#define NK_PROBE_MODULE_CALLS_HELPER
#include "probe_hle_harness.h"

PSP_MODULE_INFO("PSP_HLE_MODCALLS", 0, 1, 0);

static volatile uint32_t *s_words;
static McBlock s_block;
static uint32_t s_data = 0x5E1F0020u;

/* An address in this module's text. */
__attribute__((noinline, used)) static int mc_anchor(void)
{
    return 0x5E1F;
}

/* The caller's thread: uid, current priority, stack size, attributes; then its module. */
static void mc_who(volatile uint32_t *words, unsigned tid_word)
{
    SceKernelThreadInfo info;
    volatile unsigned char *bytes = (volatile unsigned char *)&info;
    for (unsigned i = 0; i < sizeof(info); i++) {
        bytes[i] = 0;
    }
    info.size = sizeof(info);
    const SceUID tid = sceKernelGetThreadId();
    words[tid_word] = (uint32_t)tid;
    words[tid_word + 1u] = (uint32_t)sceKernelGetThreadCurrentPriority();
    if (sceKernelReferThreadStatus(tid, &info) >= 0) {
        words[tid_word + 2u] = (uint32_t)info.stackSize;
        words[tid_word + 3u] = (uint32_t)info.attr;
    }
    words[tid_word + 4u] = (uint32_t)sceKernelGetModuleId();
}

static uint32_t mc_first(SceSize args, const void *argp)
{
    return (args >= 4u && argp != NULL) ? *(const volatile uint32_t *)argp : MC_SENTINEL;
}

static int mc_thread(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    volatile uint32_t *words = s_words;
    words[MC_W_THREAD_MODID] = (uint32_t)sceKernelGetModuleId();
    words[MC_W_THREAD_MARK] = MC_THREAD_MARK;
    const uint32_t what = s_block.thread & MC_THREAD_KIND;
    if (what == MC_THREAD_STOPS_ITSELF || what == MC_THREAD_SELF_STOPS) {
        sceKernelDelayThread(50000);   /* the probe waits for this thread by then */
        const int rc = what == MC_THREAD_SELF_STOPS
            ? sceKernelSelfStopUnloadModule((int)s_block.self_exit, s_block.self_args, s_block.self_argp)
            : sceKernelStopUnloadSelfModuleWithStatus(
                  (int)s_block.self_exit, s_block.self_args, s_block.self_argp, s_block.self_status, NULL);
        words[MC_W_SELF_RETURN] = (uint32_t)rc;
        words[MC_W_SELF_AFTER] = MC_AFTER_MARK;
        return sceKernelExitDeleteThread(0x66);
    }
    sceKernelSleepThread();   /* the probe ends it */
    return sceKernelExitDeleteThread(0x67);
}

/* The second thread: it only sleeps, and the probe ends it. */
static int mc_beside(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    sceKernelSleepThread();
    return sceKernelExitDeleteThread(0x68);
}

/* The handlers of the module's own code, for an alarm, a timer and VBLANK: each adds one to the word its
   argument names. They call nothing, so nothing of the module but these words has to be there. */
__asm__(
    ".text\n"
    ".set push\n"
    ".set noreorder\n"
    ".align 4\n"
    ".globl mc_own_code\n"
    "mc_own_code:\n"
    "    lw    $2, 0($4)\n"           /* alarm: (common) */
    "    nop\n"
    "    addiu $2, $2, 1\n"
    "    sw    $2, 0($4)\n"
    "    jr    $31\n"
    "    move  $2, $0\n"
    "    lw    $2, 0($7)\n"           /* timer: (uid, base, current, common) */
    "    nop\n"
    "    addiu $2, $2, 1\n"
    "    sw    $2, 0($7)\n"
    "    jr    $31\n"
    "    move  $2, $0\n"
    "    lw    $2, 0($5)\n"           /* VBLANK: (number, argument), returns -1 */
    "    nop\n"
    "    addiu $2, $2, 1\n"
    "    sw    $2, 0($5)\n"
    "    jr    $31\n"
    "    li    $2, -1\n"
    ".set pop\n");
extern const uint32_t mc_own_code[];
#define MC_OWN_WORDS 6u

/* Arm one thing and return with it armed. */
static void mc_arm(volatile McArm *arm, uint32_t what)
{
    const unsigned kind = what & MC_ARM_ALARM ? 0u : what & MC_ARM_VTIMER ? 1u : 2u;
    void *handler = arm->handler != NULL ? arm->handler
                                         : (void *)(uintptr_t)&mc_own_code[kind * MC_OWN_WORDS];
    arm->code = (uint32_t)(uintptr_t)mc_own_code;
    arm->code_words = 3u * MC_OWN_WORDS;
    arm->armed_at = sceKernelGetSystemTimeLow();
    if (kind == 0u) {
        const SceUID alarm = sceKernelSetAlarm(arm->due_us, (SceKernelAlarmHandler)handler, arm->count);
        arm->object = arm->rc[0] = (uint32_t)alarm;
    } else if (kind == 1u) {
        SceKernelSysClock due = {arm->due_us, 0u};
        const SceUID timer = sceKernelCreateVTimer("nk_mc_timer", NULL);
        arm->object = arm->rc[0] = (uint32_t)timer;
        if (timer >= 0) {
            arm->rc[1] = (uint32_t)sceKernelSetVTimerHandler(timer, &due, (SceKernelVTimerHandler)handler,
                                                             arm->count);
            arm->rc[2] = (uint32_t)sceKernelStartVTimer(timer);
        }
    } else {
        for (unsigned no = 0; no < MC_VBLANK_SUBS; no++) {   /* the menu has some of them */
            const int rc = sceKernelRegisterSubIntrHandler(PSP_VBLANK_INT, (int)no, handler, arm->count);
            arm->rc[0] = (uint32_t)rc;
            if (rc >= 0) {
                arm->object = no;
                arm->rc[1] = (uint32_t)sceKernelEnableSubIntr(PSP_VBLANK_INT, (int)no);
                break;
            }
        }
    }
}

int module_start(SceSize args, void *argp)
{
    const McBlock *block = (const McBlock *)argp;
    if (args < sizeof(*block) || block == NULL || block->magic != MC_MAGIC) {
        return 0;
    }
    s_block = *block;
    s_words = s_block.words;
    volatile uint32_t *words = s_words;
    words[MC_W_START_COUNT] = words[MC_W_START_COUNT] + 1u;
    words[MC_W_START_ARGS] = (uint32_t)args;
    words[MC_W_START_ARGP] = (uint32_t)(uintptr_t)argp;
    words[MC_W_START_FIRST] = mc_first(args, argp);
    mc_who(words, MC_W_START_TID);
    words[MC_W_ANCHOR] = (uint32_t)(uintptr_t)&mc_anchor;
    words[MC_W_DATA] = (uint32_t)(uintptr_t)&s_data;
    words[MC_W_START] = MC_START_MARK;
    if (s_block.start_delay_us != 0u) {
        sceKernelDelayThread(s_block.start_delay_us);
    }
    if ((s_block.thread & MC_THREAD_BESIDE) != 0u) {
        const SceUID tid = sceKernelCreateThread("nk_mc_beside", mc_beside, 0x18, 0x1000,
                                                 PSP_THREAD_ATTR_USER, NULL);
        const int rc = tid >= 0 ? sceKernelStartThread(tid, 0, NULL) : tid;
        words[MC_W_BESIDE] = (uint32_t)(rc < 0 ? rc : tid);
    }
    if ((s_block.thread & MC_ARM_ANY) != 0u) {
        mc_arm((volatile McArm *)s_block.self_argp, s_block.thread);
    }
    if ((s_block.thread & MC_THREAD_KIND) != MC_THREAD_NONE) {
        const SceUID tid = sceKernelCreateThread("nk_mc_helper", mc_thread, 0x18, 0x1000,
                                                 PSP_THREAD_ATTR_USER, NULL);
        words[MC_W_THREAD] = (uint32_t)tid;
        if (tid >= 0) {
            const int rc = sceKernelStartThread(tid, 0, NULL);
            if (rc < 0) {
                words[MC_W_THREAD] = (uint32_t)rc;
            }
        }
    }
    return (int)s_block.start_result;
}

int module_stop(SceSize args, void *argp)
{
    volatile uint32_t *words = s_words;
    if (words == NULL) {
        return 0;
    }
    words[MC_W_STOP_COUNT] = words[MC_W_STOP_COUNT] + 1u;
    words[MC_W_STOP_ARGS] = (uint32_t)args;
    words[MC_W_STOP_ARGP] = (uint32_t)(uintptr_t)argp;
    words[MC_W_STOP_FIRST] = mc_first(args, argp);
    mc_who(words, MC_W_STOP_TID);
    words[MC_W_STOP] = MC_STOP_MARK;
    if (words[MC_W_SET_STOP_DELAY] != 0u) {
        sceKernelDelayThread(words[MC_W_SET_STOP_DELAY]);
    }
    return (int)words[MC_W_SET_STOP_RESULT];
}

#else /* NK_HELPER_MODULE_CALLS */

#if defined(NK_HELPER_WITH_STOP)
PSP_MODULE_INFO("PSP_HLE_STOPONLY", 0, 1, 0);
#elif defined(NK_HELPER_LIBRARY)
PSP_MODULE_INFO("PSP_HLE_NOSTARTLIB", 0, 1, 0);
#else
PSP_MODULE_INFO("PSP_HLE_NOSTART", 0, 1, 0);
#endif

#define NS_STOP_MARK 0x5E1F0013u

/* Code in the module's text segment (and the NkNoStartHelper export in the library variant). */
__attribute__((noinline, used)) int nk_nostart_value(void)
{
    return 0x5E1F0010;
}

#if defined(NK_HELPER_WITH_STOP)
static uint32_t ns_read_word(const volatile uint8_t *bytes)
{
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) | ((uint32_t)bytes[2] << 16) |
           ((uint32_t)bytes[3] << 24);
}

int module_stop(SceSize args, void *argp)
{
    if (args >= 4u && argp != NULL) {
        const uint32_t address = ns_read_word((const volatile uint8_t *)argp);
        volatile uint32_t *words = (volatile uint32_t *)(uintptr_t)address;
        if (words != NULL) {
            words[0] = NS_STOP_MARK;
            words[1] = (uint32_t)args;
            words[2] = words[2] + 1u;
        }
    }
    return 0;
}
#endif

#endif /* NK_HELPER_MODULE_CALLS */
