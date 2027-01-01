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
#ifdef SR_LITE_TITLE_DISC_ID
#include <sys/iosupport.h>
#endif

#include "lite_log.h"
#include "recomp.h"
#include "sr_coro.h"

/* libctru uses the strong definition when provisioning the main stack. */
uint32_t __stacksize__ = SR_LITE_MAIN_STACK_BYTES;
#ifdef SR_LITE_LINEAR_HEAP_BYTES
/* The software presenter needs less linear memory than libctru's default. */
u32 __ctru_linear_heap_size = SR_LITE_LINEAR_HEAP_BYTES;
#endif

#define LITE_SD_HOME "sdmc:/3ds/nakagawa-lite"
#ifdef SR_LITE_TITLE_DISC_ID
#define LITE_SD_TITLE LITE_SD_HOME "/" SR_LITE_TITLE_DISC_ID
#define LITE_SD_LOG LITE_SD_TITLE "/log.txt"
#else
#define LITE_SD_LOG LITE_SD_HOME "/log.txt"
#endif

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

#ifdef SR_LITE_TITLE_DISC_ID
/* Runtime flushes reach a memory device. Only checkpoints write to SD. */
static FILE *card_log;
static LightLock card_log_lock = 1;
static char pending_log[512 * 1024];
static size_t pending_log_size, dropped_log_bytes;
static uint64_t card_log_tick;
static unsigned card_log_batches;
static NkLiteNamedLine named_line;

static int lite_log_open(struct _reent *reent, void *file, const char *path, int flags, int mode) {
    (void)reent; (void)file; (void)path; (void)flags; (void)mode;
    return 0;
}

static int lite_log_close(struct _reent *reent, void *file) {
    (void)reent; (void)file;
    return 0;
}

static ssize_t lite_log_write(struct _reent *reent, void *file, const char *bytes, size_t size) {
    (void)file;
    LightLock_Lock(&card_log_lock);
    nk_lite_track_named(&named_line, bytes, size);
    if (size > sizeof pending_log - pending_log_size) {
        dropped_log_bytes += size <= SIZE_MAX - dropped_log_bytes ? size : SIZE_MAX - dropped_log_bytes;
        LightLock_Unlock(&card_log_lock);
        reent->_errno = ENOSPC;
        return -1;
    }
    memcpy(pending_log + pending_log_size, bytes, size);
    pending_log_size += size;
    LightLock_Unlock(&card_log_lock);
    return (ssize_t)size;
}

static const devoptab_t lite_log_device = {
    .name = "nklitelog",
    .open_r = lite_log_open,
    .close_r = lite_log_close,
    .write_r = lite_log_write,
};

static void lite_log_flush(int force) {
    if (!card_log) return;
    const uint64_t now = svcGetSystemTick();
    if (!force && now - card_log_tick < 3u * (uint64_t)SYSCLOCK_ARM11) return;
    card_log_tick = now;
    LightLock_Lock(&card_log_lock);
    if (pending_log_size) {
        const size_t written = fwrite(pending_log, 1, pending_log_size, card_log);
        if (written) {
            pending_log_size -= written;
            if (pending_log_size) memmove(pending_log, pending_log + written, pending_log_size);
            ++card_log_batches;
        }
    }
    if (!pending_log_size && dropped_log_bytes &&
        fprintf(card_log, "LITE_LOG_BUFFER_FULL dropped_bytes=%zu\n", dropped_log_bytes) >= 0)
        dropped_log_bytes = 0;
    clearerr(card_log);
    LightLock_Unlock(&card_log_lock);
    clearerr(stderr);
}

void nk_lite_log_checkpoint(void) { lite_log_flush(0); }

static int lite_open_title_log(void) {
    card_log = fopen(LITE_SD_LOG, "w");
    if (!card_log) return 0;
    setvbuf(card_log, NULL, _IONBF, 0);
    if (AddDevice(&lite_log_device) < 0 || !freopen("nklitelog:/", "w", stderr)) {
        fclose(card_log);
        card_log = NULL;
        return 0;
    }
    setvbuf(stderr, NULL, _IONBF, 0);
    card_log_tick = svcGetSystemTick();
    return 1;
}
#endif

void nk_lite_exit_reason(const char *reason, int failure) {
    nk_lite_remember_exit(&outcome, reason, failure);
#ifdef SR_LITE_TITLE_DISC_ID
    if (failure) lite_log_flush(1);
#endif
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

/* NULL means the program finished. A failure shows its code instead.
 * The bottom screen waits for START, or for HOME > Close. The top
 * screen keeps whatever the presenter last showed. */
static int stop_shown;

static void lite_show_stop(const char *code) {
    if (stop_shown) return;
    stop_shown = 1;
    const char *shown = code && *code ? code : "LITE_RUNTIME_STOPPED";
#ifdef SR_LITE_TITLE_DISC_ID
    char named[sizeof named_line.named];
    LightLock_Lock(&card_log_lock);
    memcpy(named, named_line.named, sizeof named);
    LightLock_Unlock(&card_log_lock);
    /* A code the screen does not know: the runtime's own last named line. */
    if (code && !nk_lite_stop_sentence(shown) && named[0]) shown = named;
#endif
    const char *sentence = nk_lite_stop_sentence(shown);
    if (code) fprintf(stderr, "LITE_STOP_SHOWN code=%s\n", shown);
    const int own_gfx = !nk_lite_gfx_active();
    if (own_gfx) gfxInitDefault();
    consoleInit(GFX_BOTTOM, NULL);
    if (code) {
        printf("Nakagawa Lite stopped\n\n%.159s\n\n", shown);
        if (sentence) printf("%s\n\n", sentence);
        printf("Log: %s\n\n", LITE_SD_LOG);
    } else {
        printf("The program finished.\n\n");
    }
    printf("Press START to exit.\n");
    while (aptMainLoop()) {
        hidScanInput();
        if (hidKeysDown() & KEY_START) break;
        gfxFlushBuffers();
        gfxScreenSwapBuffers(GFX_BOTTOM, false);
        gspWaitForVBlank();
    }
    if (own_gfx) gfxExit();
}

static void lite_show_exit(int status) {
    if (status != 0 || outcome.failed) lite_show_stop(outcome.reason);
    else if (strcmp(outcome.reason, "LITE_START_SELECT_EXIT") != 0 &&
             strcmp(outcome.reason, "LITE_APT_EXIT") != 0) lite_show_stop(NULL);
}

_Noreturn void __real_exit(int status);
_Noreturn void __wrap_exit(int status) {
    result = nk_lite_status(&outcome, status);
    lite_show_exit(result);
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
#ifdef SR_LITE_TITLE_DISC_ID
        fprintf(stderr, "LITE_LOG_CARD prior_batches=%u\n", card_log_batches);
        lite_log_flush(1);
        fclose(card_log);
        card_log = NULL;
#else
        fflush(stderr);
#endif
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
    lite_show_exit(result);
    /* _Exit skips the handlers. Stop the threads before giving back the program's memory. */
    sched_preempt_timer_stop();
    sched_host_work_stop();
    sr_audio_cleanup();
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
    fprintf(stderr, "%s\n", reason);
    nk_lite_exit_reason(reason, 1);
    result = EXIT_FAILURE;
    lite_show_stop(reason);
    return result;
}

static int run_driver(void) {
#ifdef SR_LITE_TITLE_DISC_ID
    const char *disc = LITE_SD_TITLE "/disc.iso";
    struct stat info;
    if (stat(disc, &info) != 0 || !S_ISREG(info.st_mode))
        return fail_start("LITE_TITLE_DISC_UNAVAILABLE");
    if (stat(LITE_SD_TITLE "/program.bin", &info) != 0 || !S_ISREG(info.st_mode))
        return fail_start("LITE_TITLE_IMAGE_UNAVAILABLE");
    if (setenv("PSP_ISO", disc, 1) != 0 ||
        setenv("PSP_VFPU_TABLES", "romfs:/vfpu", 1) != 0 ||
        setenv("SR_MODULE_DIR", LITE_SD_TITLE "/modules", 1) != 0 ||
        setenv("SR_BOOT_PATH", "disc0:/PSP_GAME/SYSDIR/EBOOT.BIN", 1) != 0)
        return fail_start("LITE_TITLE_ENVIRONMENT_UNAVAILABLE");
    char *args[] = { "nakagawa-lite", "--image", LITE_SD_TITLE "/program.bin",
                     SR_LITE_TITLE_BASE, SR_LITE_TITLE_ENTRY, "none", "none", "--sched", "--gui", NULL };
#else
    char *args[] = { "nakagawa-lite", "romfs:/program.elf", "none", "none", "--sched", "--gui", NULL };
#endif
    return nk_lite_driver_main((int)(sizeof(args) / sizeof(args[0]) - 1u), args);
}

int main(void) {
    boot_tick = svcGetSystemTick();
    if (!make_dir("sdmc:/3ds") || !make_dir(LITE_SD_HOME) ||
#ifdef SR_LITE_TITLE_DISC_ID
        !make_dir(LITE_SD_TITLE) || !lite_open_title_log()) {
#else
        !freopen(LITE_SD_LOG, "w", stderr)) {
#endif
        /* The requested log itself is unavailable: the screen is the only
         * place the person can see the reason. */
        lite_show_stop("LITE_SD_LOG_UNAVAILABLE");
        return EXIT_FAILURE;
    }
    log_open = 1;
#ifndef SR_LITE_TITLE_DISC_ID
    setvbuf(stderr, NULL, _IOLBF, 0);
#endif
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
    int driver_status = run_driver();
    result = nk_lite_status(&outcome, driver_status);
    if (!outcome.reason[0]) nk_lite_exit_reason(result ? "driver_refusal" : "driver_returned", result != 0);
    lite_show_exit(result);
    return result;
}
