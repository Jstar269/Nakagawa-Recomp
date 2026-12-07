// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

#include <3ds.h>
#include <SDL3/SDL_version.h>
#include <errno.h>
#include <inttypes.h>
#include <malloc.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "lite_log.h"
#include "recomp.h"
#include "sr_coro.h"

/* libctru uses the strong definition when provisioning the main stack. */
uint32_t __stacksize__ = SR_LITE_MAIN_STACK_BYTES;

static NkLiteFrameLog frame_log;
static NkLiteFrameTotals frame_totals;
static NkLiteQueuedFrame queued_frame;
static atomic_uint top_vblanks;
static uint32_t display_suspend;
static uint64_t boot_tick, total_present_ticks, frames_queued;
static NkLiteExit outcome;
static int result = EXIT_FAILURE;
static int mounted, log_open;
int nk_lite_driver_main(int argc, char **argv);

void nk_lite_exit_reason(const char *reason, int failure) {
    nk_lite_remember_exit(&outcome, reason, failure);
}

/* libctru calls this after receiving a top-screen VBlank event. */
void nk_lite_vblank(void *arg);
void nk_lite_vblank(void *arg) {
    (void)arg;
    atomic_fetch_add_explicit(&top_vblanks, 1, memory_order_relaxed);
}

void nk_lite_suspend(void);
void nk_lite_suspend(void) { ++display_suspend; }

void nk_lite_display_waited(uint64_t ticks) { frame_totals.present_wait_ticks += ticks; }

void nk_lite_frame_queued(uint64_t start, uint64_t end) {
    ++frames_queued;
    queued_frame = (NkLiteQueuedFrame){
        .present_ticks = end - start,
        .ge_calls = frame_log.ge_calls_returned,
        .ge_ticks = frame_log.ge_total_ticks,
        .time = frame_totals,
    };
}

void nk_lite_frame_retired(void) {
    total_present_ticks += queued_frame.present_ticks;
    nk_lite_log_present(&frame_log, stderr, SYSCLOCK_ARM11, svcGetSystemTick(),
                        atomic_load_explicit(&top_vblanks, memory_order_relaxed),
                        display_suspend, &queued_frame);
}

/* The HLE gives the GE the list until END, a stall or preemption. Time each
 * such call once; the scheduler runs outside this interval. */
uint32_t __real_ge_run_list_until(uint32_t addr, int resume, atomic_int_least32_t *stop, int *stopped);
uint32_t __wrap_ge_run_list_until(uint32_t addr, int resume, atomic_int_least32_t *stop, int *stopped) {
    nk_lite_ge_enter(&frame_log, stderr, addr, resume);
    uint64_t start = svcGetSystemTick();
    uint32_t next = __real_ge_run_list_until(addr, resume, stop, stopped);
    uint64_t elapsed = svcGetSystemTick() - start;
    nk_lite_ge_return(&frame_log, stderr, SYSCLOCK_ARM11, next, elapsed);
    return next;
}

_Noreturn void __real_exit(int status);
_Noreturn void __wrap_exit(int status) {
    result = nk_lite_status(&outcome, status);
    __real_exit(result);
}

static void finish_log(void) {
    if (log_open) {
        log_open = 0;
        const uint64_t elapsed = svcGetSystemTick() - boot_tick;
        nk_lite_log_tail(&frame_log, stderr, SYSCLOCK_ARM11);
        fprintf(stderr, "LITE_PRESENT_COUNTS accepted=%" PRIu64 " completed=%" PRIu64
                " unconfirmed=%" PRIu64 "\n",
                frames_queued, frame_log.frames, frames_queued - frame_log.frames);
        nk_lite_hid_report();
        fprintf(stderr, "LITE_HLE_AT_EXIT current_uid=0x%08" PRIx32
                " last_dispatched_nid=0x%08" PRIx32 " import_active=%d active_nid=0x%08" PRIx32 "\n",
                sched_current_uid(), sr_last_nid, sr_import_active, sr_import_active ? sr_import_nid : 0u);
        SrCoro3dsStackStats stacks;
        sr_coro_3ds_stack_stats(&stacks);
        fprintf(stderr, "LITE_STACK guest_budget=%zu guest_peak=%zu guest_min_free=%zu guest_samples=%lu"
                " main_budget=%zu main_peak=%zu main_min_free=%zu main_samples=%lu\n",
                stacks.guest_budget, stacks.guest_peak, stacks.guest_min_free, stacks.guest_observations,
                stacks.main_budget, stacks.main_peak, stacks.main_min_free, stacks.main_observations);
        fprintf(stderr, "LITE_EXIT reason=%s status=%d frames=%" PRIu64
                " elapsed_ms=%.3f ge_ms=%.3f present_ms=%.3f\n",
                outcome.reason[0] ? outcome.reason : "runtime_exit", result, frame_log.frames,
                nk_lite_ms(elapsed, SYSCLOCK_ARM11), nk_lite_ms(frame_log.ge_total_ticks, SYSCLOCK_ARM11),
                nk_lite_ms(total_present_ticks, SYSCLOCK_ARM11));
        fflush(stderr);
    }
    if (mounted) {
        mounted = 0;
        romfsExit();
    }
}

_Noreturn void __real__Exit(int status);
_Noreturn void __wrap__Exit(int status) {
    result = nk_lite_status(&outcome, status);
    if (!outcome.reason[0]) nk_lite_exit_reason("runtime_immediate_exit", result != 0);
    finish_log();
    __real__Exit(result);
}

static int make_dir(const char *path) {
    return mkdir(path, 0777) == 0 || errno == EEXIST;
}

static int report_build(void) {
    FILE *file = fopen("romfs:/build.txt", "rb");
    if (!file) return 0;
    char digest[65], extra;
    uint32_t text_bytes, data_bytes, bss_bytes;
    int fields = fscanf(file, "NK_LITE_BUILD_V1 %64[0123456789abcdef] %" SCNu32 " %" SCNu32
                        " %" SCNu32 " %c", digest, &text_bytes, &data_bytes, &bss_bytes, &extra);
    int ok = fields == 4 && !ferror(file) && strlen(digest) == 64;
    fclose(file);
    if (ok)
        fprintf(stderr, "LITE_BUILD elf_sha256=%s text=%" PRIu32 " data=%" PRIu32
                " bss=%" PRIu32 " guest_backing=%u sdl_version=%d\n", digest,
                text_bytes, data_bytes, bss_bytes, (unsigned)SR_GUEST_ARENA_SIZE, SDL_GetVersion());
    return ok;
}

static int report_memory(void) {
    Handle limit;
    ResourceLimitType which = RESLIMIT_COMMIT;
    s64 maximum = 0, used = 0;
    if (R_FAILED(svcGetResourceLimit(&limit, CUR_PROCESS_HANDLE))) return 0;
    Result rc = svcGetResourceLimitLimitValues(&maximum, limit, &which, 1);
    if (R_SUCCEEDED(rc)) rc = svcGetResourceLimitCurrentValues(&used, limit, &which, 1);
    svcCloseHandle(limit);
    if (R_FAILED(rc)) return 0;
    /* The CRT has already committed its app/linear heaps. Their unused
     * capacity is separate from the process's remaining commit allowance. */
    struct mallinfo stats = mallinfo();
    size_t heap = envGetHeapSize();
    /* libctru advances newlib's heap start past the eight-byte-aligned main stack. */
    size_t main_stack = ((size_t)__stacksize__ + 7u) & ~(size_t)7u;
    fprintf(stderr, "LITE_MEMORY commit_limit=%" PRId64 " commit_used=%" PRId64
            " app_heap=%zu linear_heap=%u linear_free=%u",
            (int64_t)maximum, (int64_t)used, heap,
            (unsigned)envGetLinearHeapSize(), (unsigned)linearSpaceFree());
    if (heap >= main_stack && stats.arena <= heap - main_stack && stats.fordblks <= stats.arena)
        fprintf(stderr, " app_heap_free_estimate=%zu\n", heap - main_stack - stats.arena + stats.fordblks);
    else
        fputs(" app_heap_free_estimate=unavailable\n", stderr);
    return 1;
}

static int fail_start(const char *reason) {
    nk_lite_exit_reason(reason, 1);
    fprintf(stderr, "%s\n", reason);
    result = EXIT_FAILURE;
    return result;
}

int main(void) {
    boot_tick = svcGetSystemTick();
    if (!make_dir("sdmc:/3ds") || !make_dir("sdmc:/3ds/nakagawa-lite") ||
        !freopen("sdmc:/3ds/nakagawa-lite/log.txt", "w", stderr)) {
        /* The requested log itself is unavailable. Use the console device
         * only on this startup failure, so the owner can see the reason. */
        gfxInitDefault();
        consoleInit(GFX_BOTTOM, NULL);
        printf("LITE_SD_LOG_UNAVAILABLE\nPress START to exit.\n");
        while (aptMainLoop()) {
            hidScanInput();
            if (hidKeysDown() & KEY_START) break;
            gspWaitForVBlank();
        }
        gfxExit();
        return EXIT_FAILURE;
    }
    log_open = 1;
    setvbuf(stderr, NULL, _IOLBF, 0);
    if (atexit(finish_log) != 0) return fail_start("LITE_EXIT_HANDLER_UNAVAILABLE");
    bool new_model = false;
    if (R_FAILED(APT_CheckNew3DS(&new_model)) || !new_model)
        return fail_start("LITE_NEW_3DS_REQUIRED");
    if (R_FAILED(romfsInit())) return fail_start("LITE_ROMFS_UNAVAILABLE");
    mounted = 1;
    if (!report_build()) return fail_start("LITE_BUILD_RECORD_INVALID");
    if (!report_memory()) return fail_start("LITE_MEMORY_QUERY_UNAVAILABLE");
    if (setenv("SR_AUDIO_BACKEND", "null", 1) != 0) return fail_start("LITE_NULL_AUDIO_SELECTION_FAILED");
    osSetSpeedupEnable(true);
    char *args[] = { "nakagawa-lite", "romfs:/program.elf", "none", "none", "--sched", "--gui", NULL };
    int driver_status = nk_lite_driver_main(6, args);
    result = nk_lite_status(&outcome, driver_status);
    if (!outcome.reason[0]) nk_lite_exit_reason(result ? "driver_refusal" : "driver_returned", result != 0);
    return result;
}
