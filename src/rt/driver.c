// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors
// Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
// Modified by Nakagawa Recomp contributors, 2026-08-10.
// See NOTICE.md for upstream lineage and modification provenance.

/* *
 * main() of every built game. It loads the PSP program into guest memory, registers every
 * generated function (sr_register_all), resolves the entry point, and then runs in one of
 * two ways:
 *   - with --gui, as the player launches a game: it opens the window (gui.c) and hands the
 *     entry point to the scheduler (sched_run in sched.c), which runs the game's threads
 *     until it exits. --sched alone does the same without a window;
 *   - without --sched, as a trace-comparison harness: it seeds the CpuState from the entry
 *     register state the reference trace recorded ("# init" line), runs the entry function
 *     with tracing on, and stops at the first unsupported import or other HLE stop (each
 *     longjmps to g_hle_jmp, armed here), exactly where the reference trace is truncated for
 *     comparison; that stop closes the trace, reports, and exits with status 7.
 *
 * Usage: driver <elf> <ref-trace> <out-trace> [--sched] [--gui] [--expect-u32=ADDR:VALUE]
 *        driver --image <image.bin> <base-hex> <entry-hex> <ref-trace> <out-trace> [...]
 *        driver --vsh=PSP-1000|PSP-2000 <installed-image>
 */

#define _CRT_SECURE_NO_WARNINGS
#include "recomp.h"
#include "sr_coro.h"
#ifdef SR_SDL3VK
#include "gpu_sdl3vk/sdl3vk.h"
#endif
#include "../core/nk_shared_helpers.h"
#include "debug.h"
#include "title_config.h"
#include "flight_recorder.h"
#include "prx_loader.h"
#include "ace.h"
#include "cheats.h"
#include "nk_port.h"           /* a port's own code (#3400) */
#include "ge_shared.h"
#include "gpu_sdl3vk/ge_gpu.h"
#include "videorec.h"
#include "nested_frames.h"
#include "state_direct.h"
#ifdef SR_LITE_TITLE_DISC_ID
#include "iso.h"
#endif

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#endif

void sr_register_all(void);
extern void sr_audio_pause_enter(void);
extern void sr_audio_pause_leave(void);
extern int sr_audio_pause_script_ready(void);
extern int sr_audio_host_hold(void);
extern int sr_audio_host_release(void);
extern void sr_audio_set_rate(double rate);
extern int sr_audio_init(void);
/* Ace Mode's peak=limit (#2137): the host audio backend's true-peak limiter (audio_sdl3.c). */
extern int sr_audio_set_true_peak_limiter(int on);
extern int sr_audio_true_peak_stats(uint64_t *pushes_wide, uint64_t *frames_wide, uint64_t *frames_limited,
                                    double *min_gain);

/* peak=limit's totals into the Ace report: registered after ace_finish, so it runs first. A run
 * whose host output never opened (no device) limited nothing, and the report says so. */
static void driver_peak_stats_to_ace(void) {
    uint64_t pushes = 0, frames = 0, limited = 0;
    double min_gain = 1.0;
    if (!sr_audio_true_peak_stats(&pushes, &frames, &limited, &min_gain))
        ace_feature_unavailable(ACE_FEATURE_PEAK, "did not run: no host audio output opened");
    ace_set_peak_stats(pushes, frames, limited, min_gain);
}

/* The window already waited out the gap between sessions. Drop its pending focus pause
 * if a new session started since then. A lost lobby cannot accept another room. */
static int driver_rooms_possible(void) { return !sr_net_rooms_over(); }

/* The window's overlay callbacks join once gui_init has a presenter that can draw it. */
static SrPauseHost s_driver_pause_host = {
    .audio_enter = sr_audio_pause_enter,
    .audio_leave = sr_audio_pause_leave,
    .script_ready = sr_audio_pause_script_ready,
    .busy_reason = gui_pause_busy_reason,
    .audio_hold = sr_audio_host_hold,
    .audio_release = sr_audio_host_release,
    .paused_pass = sr_net_paused_look,
    .audio_rate = sr_audio_set_rate,
};

/* A scheduler run that ends without the guest ending it stops at the scheduler's next
 * boundary (#1377): the window reports an acceptance launch's last frame or the person's quit
 * (gui_stop_requested), and an SR_GE_CAPTURE_EXIT capture asks to end once written. A SAVE
 * parked at one of its preemption points holds the stop for up to 5 s of guest time, so it can
 * finish first (#1296, sr_savedata_stop_deferred). */
int sr_savedata_stop_deferred(uint64_t now_us);   /* savedata.c */
static int driver_stop_requested(void) {
    if (!ge_capture_exit_due() && !gui_stop_requested()) return 0;
    return !sr_savedata_stop_deferred(sched_vtime_us());
}

/* The SR_PERF summary first, while the GPU GE it samples still exists; then the presenter,
 * so no Vulkan device outlives main into the driver's process teardown; then the trace.
 * Every return from main after the window or the trace opened comes through here.
 * Returning from main flushes stdio and runs every atexit handler (#1377). */
static void driver_run_teardown(void) {
    ge_thread_gate(GE_THREAD_WAIT_END);
    /* Before the window goes. gui_shutdown quits only SDL's subsystems. No SDL_Quit may ever run
     * before these calls: after one, SDL_WaitThread returns at once and the threads would live on. */
    sched_preempt_timer_stop();
    sched_host_work_stop();
    sr_perf_shutdown();
    gui_shutdown();
    sr_trace_close();
}

/* An end of main once the guest has run: a recording (#1273) names it and the exit status
 * main is about to return, so record.json tells a clean end from a failed one. */
static int driver_run_end(int status, const char *how) {
    ge_thread_gate(GE_THREAD_WAIT_END);
    sr_cheats_run_end();        /* the counts behind the cheats' hold lines (cheats.h) */
    sr_texdump_exit_finish();   /* the texture dump's files land and its exit line prints */
    (void)sr_videorec_finish_status(how, status);
    return status;
}

/* An opt-in file side channel for a parent launcher that cannot reliably own a
 * spawned child's stderr on every host backend. The normal runtime only writes
 * stderr; SR_BOOT_EVENT_FILE is used by the native-player launch smoke. */
static void sr_driver_boot_event(const char *format, ...) {
    uint64_t timestamp_ns = sr_perf_now_ns();
    va_list args;
    va_start(args, format);
    nk_shared_boot_event_vwrite(stderr, timestamp_ns, format, args);
    va_end(args);
}

static void driver_log_cells(const char *step, const char *const *cells, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (i % 5 == 0) fprintf(stderr, "AUTHENTIC: %s:", step);
        fprintf(stderr, " %s", cells[i]);
        if (i % 5 == 4 || i + 1 == count) fputc('\n', stderr);
    }
}

/* Once per run, after registration has identified any timing package and before the first draw. */
static void driver_log_authentic_limits(void) {
    if (g_ace_on || g_timing_package_on) return;
    const char *timing = getenv("SR_GE_TIMING");
    fprintf(stderr, "AUTHENTIC: Vulkan colours can differ by 1 or %u steps per channel.\n", GR_VK_DIVERGENT_MAX_DELTA);
    driver_log_cells("Blending and texture colours", k_gr_vk_divergent, sizeof k_gr_vk_divergent / sizeof *k_gr_vk_divergent);
    driver_log_cells("Highlights", k_gf_vk_near, sizeof k_gf_vk_near / sizeof *k_gf_vk_near);
    driver_log_cells("DXT alpha", k_dxt_vk_near, sizeof k_dxt_vk_near / sizeof *k_dxt_vk_near);
    fprintf(stderr, "AUTHENTIC: The CPU follows host time.\n");
    fprintf(stderr, "AUTHENTIC: %s\n", timing && strcmp(timing, "1") == 0
            ? "The GE uses the PSP timing model." : "The GE follows host time unless SR_GE_TIMING=1.");
    fprintf(stderr, "AUTHENTIC: Memory Stick reads are immediate. Disc read times are estimates.\n");
}

/* The software renderer could not allocate the Full 32-bit colour twin the launch asked for:
 * the launcher's preset note names it (#2150). */
static void sr_driver_twin_refused(void) {
    sr_driver_boot_event("%s", nk_twin_refusal_event(NK_TWIN_REFUSAL_ALLOCATION));
}

#ifndef SR_SELFTEST_ONLY
#ifdef _WIN32
/* Last-resort crash reporter: a silent host fault (access violation etc.) otherwise kills
 * the process with nothing in the log. Maps a faulting address inside the guest arena back
 * to its guest address. Dumps register state and stack trace for post-mortem analysis. */
static LONG WINAPI sr_crash_filter(EXCEPTION_POINTERS *ep) {
    CONTEXT *ctx = ep->ContextRecord;
    EXCEPTION_RECORD *er = ep->ExceptionRecord;
    extern CpuState *s_cpu;

    /* Integer arithmetic, not pointer comparison: the faulting address may be
     * unrelated to the guest arena. The report and the recorder both use it. */
    int guest_mapped = 0;
    uint32_t guest_fault = 0u;
    if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2 && g_mem) {
        uintptr_t fault = (uintptr_t)er->ExceptionInformation[1];
        uintptr_t base = (uintptr_t)g_mem;
#ifdef SR_LITE_COMPACT_MEMORY
        uintptr_t offset = fault - base;
        if (offset < SR_GUEST_ARENA_SIZE) {
            guest_mapped = 1;
            if (offset < SR_GUEST_RAM_SIZE)
                guest_fault = SR_RAM_BASE + (uint32_t)offset;
            else if (offset < SR_GUEST_RAM_SIZE + SR_LITE_VRAM_SIZE)
                guest_fault = SR_VRAM_CPU_BASE + (uint32_t)(offset - SR_GUEST_RAM_SIZE);
            else if (offset < SR_GUEST_RAM_SIZE + SR_LITE_VRAM_SIZE + SR_LITE_SCRATCH_SIZE)
                guest_fault = SR_LITE_SCRATCH_BASE + (uint32_t)(offset - SR_GUEST_RAM_SIZE - SR_LITE_VRAM_SIZE);
            else
                guest_fault = (uint32_t)(offset - SR_GUEST_RAM_SIZE - SR_LITE_VRAM_SIZE - SR_LITE_SCRATCH_SIZE);
        }
#else
        /* Same +/-64 MiB window as before, as one wraparound-safe unsigned check. */
        if ((uintptr_t)(fault - base + 0x04000000u) < 0x08000000u) {
            guest_mapped = 1;
            guest_fault = (uint32_t)(fault - base) + 0x08000000u;
        }
#endif
    }

    fprintf(stderr, "\n");
    fprintf(stderr, "=== PSP RECOMPILER CRASH REPORT ===\n");
    fprintf(stderr, "Exception: 0x%08lx at host %p\n", er->ExceptionCode, er->ExceptionAddress);

    if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2) {
        const uint8_t *fa = (const uint8_t *)er->ExceptionInformation[1];
        int is_write = er->ExceptionInformation[0];
        fprintf(stderr, "Fault: %s of host %p", is_write ? "WRITE" : "READ", fa);
        if (guest_mapped) {
            uint32_t guest_addr = guest_fault;
            fprintf(stderr, " -> guest 0x%08x", guest_addr);
            for (int i = 0; i < g_sr_mem_watch_count; i++) {
                if (guest_addr >= g_sr_mem_watches[i].start && guest_addr < g_sr_mem_watches[i].end) {
                    fprintf(stderr, " [WATCHED: %s]", g_sr_mem_watches[i].label);
                }
            }
        }
        fprintf(stderr, "\n");
    }

    // Dump x64 register state (Windows CONTEXT)
    fprintf(stderr, "\n--- Host Registers ---\n");
    fprintf(stderr, "RIP=0x%016llx  RSP=0x%016llx\n", (unsigned long long)ctx->Rip, (unsigned long long)ctx->Rsp);
    fprintf(stderr, "RAX=0x%016llx  RBX=0x%016llx\n", (unsigned long long)ctx->Rax, (unsigned long long)ctx->Rbx);
    fprintf(stderr, "RCX=0x%016llx  RDX=0x%016llx\n", (unsigned long long)ctx->Rcx, (unsigned long long)ctx->Rdx);
    fprintf(stderr, "RSI=0x%016llx  RDI=0x%016llx\n", (unsigned long long)ctx->Rsi, (unsigned long long)ctx->Rdi);
    fprintf(stderr, "RBP=0x%016llx  R8 =0x%016llx\n", (unsigned long long)ctx->Rbp, (unsigned long long)ctx->R8);
    fprintf(stderr, "R9 =0x%016llx  R10=0x%016llx\n", (unsigned long long)ctx->R9, (unsigned long long)ctx->R10);
    fprintf(stderr, "R11=0x%016llx  R12=0x%016llx\n", (unsigned long long)ctx->R11, (unsigned long long)ctx->R12);
    fprintf(stderr, "R13=0x%016llx  R14=0x%016llx\n", (unsigned long long)ctx->R13, (unsigned long long)ctx->R14);
    fprintf(stderr, "R15=0x%016llx\n", (unsigned long long)ctx->R15);

    // Dump guest CpuState if available
    if (s_cpu) {
        fprintf(stderr, "\n--- Guest CpuState ---\n");
        fprintf(stderr, "PC=0x%08x  SP(r29)=0x%08x  RA(r31)=0x%08x\n", s_cpu->pc, s_cpu->r[29], s_cpu->r[31]);
        /* Names only when a symbol map was built in (sr_guest_symbols_register). */
        char pc_name[160], ra_name[160];
        if (sr_guest_symbol_label(s_cpu->pc, pc_name, sizeof pc_name)[0])
            fprintf(stderr, "PC symbol: %s\n", pc_name);
        if (sr_guest_symbol_label(s_cpu->r[31], ra_name, sizeof ra_name)[0])
            fprintf(stderr, "RA symbol: %s\n", ra_name);
        fprintf(stderr, "r4=0x%08x  r5=0x%08x  r6=0x%08x  r7=0x%08x\n", s_cpu->r[4], s_cpu->r[5], s_cpu->r[6], s_cpu->r[7]);
        fprintf(stderr, "r8=0x%08x  r9=0x%08x  r10=0x%08x r11=0x%08x\n", s_cpu->r[8], s_cpu->r[9], s_cpu->r[10], s_cpu->r[11]);
        fprintf(stderr, "r12=0x%08x r13=0x%08x r14=0x%08x r15=0x%08x\n", s_cpu->r[12], s_cpu->r[13], s_cpu->r[14], s_cpu->r[15]);
        fprintf(stderr, "r16=0x%08x r17=0x%08x r18=0x%08x r19=0x%08x\n", s_cpu->r[16], s_cpu->r[17], s_cpu->r[18], s_cpu->r[19]);
        fprintf(stderr, "r20=0x%08x r21=0x%08x r22=0x%08x r23=0x%08x\n", s_cpu->r[20], s_cpu->r[21], s_cpu->r[22], s_cpu->r[23]);
        fprintf(stderr, "r24=0x%08x r25=0x%08x r26=0x%08x r27=0x%08x\n", s_cpu->r[24], s_cpu->r[25], s_cpu->r[26], s_cpu->r[27]);
        fprintf(stderr, "r28=0x%08x r30=0x%08x\n", s_cpu->r[28], s_cpu->r[30]);
        fprintf(stderr, "hi=0x%08x  lo=0x%08x  fcr31=0x%08x\n", s_cpu->hi, s_cpu->lo, s_cpu->fcr31);
    }

    const char *graphics_loss = "";
    const unsigned graphics_losses = gui_graphics_losses(&graphics_loss);
    if (graphics_losses)
        fprintf(stderr, "\nGraphics device lost %u time(s) in this run; the last: %s\n", graphics_losses,
                graphics_loss);

    fprintf(stderr, "\n=== END CRASH REPORT ===\n");
    fflush(stderr);

    /* First-exception trigger, after the report: a fault that also breaks the
     * bundle writer (heap corruption, a broken stream) cannot cost the report.
     * The opt-in flight recorder dumps its retained prefix with this fault as
     * the terminal; it returns at once when the recorder is disabled. */
    sr_flight_host_fault(s_cpu != NULL ? s_cpu->pc : 0u, (uint32_t)er->ExceptionCode, guest_fault);
    return EXCEPTION_CONTINUE_SEARCH;   /* still crash (after reporting) */
}
#endif
#endif

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint16_t rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }

static inline int range_within(size_t total, uint64_t offset, uint64_t length) {
    return offset <= total && length <= (uint64_t)total - offset;
}

/* Nakagawa's private, relocated menu image (docs/DEBUGGING.md). Read the metadata
 * and module from one open file before starting any part of the session. */
static const char vsh_magic[8] = "NKVSH1";
typedef struct VshImage {
    uint32_t base, entry, size;
    uint8_t *bytes;
} VshImage;

static int read_vsh_image(const char *model, const char *path, VshImage *image) {
    SrVshModel selected;
    if (!strcmp(model, "PSP-1000")) selected = SR_VSH_PSP_1000;
    else if (!strcmp(model, "PSP-2000")) selected = SR_VSH_PSP_2000;
    else {
        fprintf(stderr, "VSH_MODEL_UNSUPPORTED: Choose PSP-1000 or PSP-2000.\n");
        return 0;
    }
    uint8_t header[28];
    FILE *file = fopen(path, "rb");
    if (!file || fread(header, 1, sizeof header, file) != sizeof header ||
        memcmp(header, vsh_magic, sizeof vsh_magic)) {
        if (file) fclose(file);
        fprintf(stderr, "VSH_METADATA_INVALID: Cannot read the installed menu header.\n");
        return 0;
    }
    uint32_t installed = rd32(header + 8), ram = rd32(header + 12);
    unsigned mib = selected == SR_VSH_PSP_1000 ? 32u : 64u;
    /* user_partition_init rounds the image end up to a page. Its heap must
     * start below the stack ceiling on both models, even with extended RAM. */
    const uint32_t partition_top = 0x0a000000u;
    image->base = rd32(header + 16);
    image->entry = rd32(header + 20);
    image->size = rd32(header + 24);
    if (installed != (uint32_t)selected) {
        fprintf(stderr, "VSH_MODEL_MISMATCH: Selected %s, but the installed menu specifies model %u.\n",
                model, installed);
    } else if (ram != mib * 1024u * 1024u) {
        fprintf(stderr, "VSH_RAM_MISMATCH: %s needs %u MiB of RAM. The menu specifies %u bytes.\n",
                model, mib, ram);
    } else if (ram != SR_GUEST_RAM_SIZE) {
        fprintf(stderr, "VSH_RUNTIME_RAM_MISMATCH: %s needs %u MiB of RAM. This build has %u MiB.\n",
                model, mib, SR_GUEST_RAM_SIZE >> 20);
    } else if (getenv("SR_HEAP_BASE") || getenv("SR_PARTITION_TOP")) {
        fprintf(stderr, "VSH_MEMORY_OVERRIDE: Remove SR_HEAP_BASE and SR_PARTITION_TOP for VSH.\n");
    } else if (image->base < SR_RAM_BASE || image->size < 4u ||
               !range_within(partition_top - 4096u, image->base, image->size) ||
               (image->entry & 3u) || image->entry - image->base > image->size - 4u) {
        fprintf(stderr, "VSH_IMAGE_INVALID: Check the menu address, size and entry point.\n");
    } else {
        image->bytes = malloc(image->size);
        if (image->bytes && fread(image->bytes, 1, image->size, file) == image->size &&
            fgetc(file) == EOF && !ferror(file)) {
            fclose(file);
            sr_vsh_model = selected;
            return 1;
        }
        free(image->bytes);
        fprintf(stderr, "VSH_IMAGE_INVALID: Cannot read the declared menu image.\n");
    }
    fclose(file);
    return 0;
}

static int sr_redirect_quiet_stream(FILE *stream, const char *path, const char *name) {
    if (freopen(path, "w", stream) != NULL) return 1;
    /* Quiet mode is best effort.  Make a failed redirect explicit while leaving
     * the caller's stream available for the normal driver diagnostics. */
    fprintf(stderr, "warning: SR_QUIET could not redirect %s to %s\n", name, path);
    return 0;
}

#ifdef SR_LITE_COMPACT_MEMORY
/* Distinguish a legal segment on a 64 MiB PSP from an invalid guest address. */
static void lite_check_ram_requirement(uint32_t address, uint64_t bytes) {
    uint32_t phys = SR_PHYS(address);
    const uint32_t ram64_end = SR_RAM_BASE + 0x04000000u;
    if (bytes && phys >= SR_RAM_BASE && phys < ram64_end && bytes <= ram64_end - phys &&
        (uint64_t)phys + bytes > SR_RAM_BASE + SR_GUEST_RAM_SIZE) {
        fprintf(stderr, "LITE_64M_RAM_REQUIRED: guest span at 0x%08x (%llu bytes) needs extended RAM\n",
                address, (unsigned long long)bytes);
        exit(2);
    }
}

static void lite_check_entry(uint32_t entry) {
    lite_check_ram_requirement(entry, sizeof(uint32_t));
    if ((entry & 3u) || !sr_inrange_n(entry, sizeof(uint32_t))) {
        fprintf(stderr, "LITE_ENTRY_INVALID: unaligned or unmapped instruction at 0x%08x\n", entry);
        exit(2);
    }
}

/* PSPSDK's build.mak writes its expand-memory request as a uint32 MEMSIZE.
 * The compact standalone loader needs only that record, even on targets with
 * no ISO or PBP reader. Never turn a malformed or ambiguous record into zero. */
static int lite_sfo_memsize(const uint8_t *sfo, size_t bytes, const char *disc_id, uint32_t *value) {
    if (bytes < 20u || memcmp(sfo, "\0PSF\1\1\0\0", 8u)) return 0;
    uint32_t keys = rd32(sfo + 8), data = rd32(sfo + 12), count = rd32(sfo + 16);
    if (keys > data || data > bytes || keys < 20u || count > (keys - 20u) / 16u) return 0;
    int found = 0;
    int disc_matches = disc_id == NULL;
    *value = 0u;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *row = sfo + 20u + 16u * i;
        uint32_t key = rd16(row);
        if (key >= data - keys || !memchr(sfo + keys + key, 0, data - keys - key)) return 0;
        const char *name = (const char *)sfo + keys + key;
        uint32_t offset = rd32(row + 12);
        if (disc_id && strcmp(name, "DISC_ID") == 0) {
            uint32_t length = rd32(row + 4);
            size_t id_length = strlen(disc_id);
            if ((rd16(row + 2) != 0x0204u && rd16(row + 2) != 0x0004u) ||
                length < id_length || !range_within(bytes - data, offset, length) ||
                memcmp(sfo + data + offset, disc_id, id_length) != 0 ||
                (length > id_length && sfo[data + offset + id_length] != 0)) return 0;
            disc_matches = 1;
        }
        if (strcmp(name, "MEMSIZE") != 0) continue;
        if (rd16(row + 2) != 0x0404u || rd32(row + 4) != 4u || rd32(row + 8) < 4u ||
            !range_within(bytes - data, offset, 4u)) return 0;
        uint32_t size = rd32(sfo + data + offset);
        if (found && size != *value) return 0;
        *value = size;
        found = 1;
    }
    return disc_matches;
}

static void lite_check_sfo_result(int valid, uint32_t memsize) {
    if (!valid) {
        fprintf(stderr, "LITE_METADATA_UNREADABLE: invalid PARAM.SFO memory or disc declaration\n");
        exit(2);
    }
    if (memsize != 0u) {
        fprintf(stderr, "LITE_64M_RAM_REQUIRED: PARAM.SFO MEMSIZE=%u requests extended RAM\n", memsize);
        exit(2);
    }
}

/* A plain ELF may have no package declaration. A flattened image has lost
 * its source metadata. Check the original PARAM.SFO in the packaged disc
 * image or beside a standalone flat image. */
static void lite_check_title_metadata(const char *path, int flat) {
    const char *iso = getenv("PSP_ISO");
    if (iso && *iso) {
#ifdef SR_LITE_TITLE_DISC_ID
        uint32_t lba, bytes;
        if (iso_lookup("disc0:/PSP_GAME/PARAM.SFO", &lba, &bytes) != 0 || bytes < 20u || bytes > 65536u) {
            fprintf(stderr, "LITE_METADATA_UNREADABLE: disc PARAM.SFO missing or out of bounds\n");
            exit(2);
        }
        uint8_t *sfo = malloc(bytes);
        uint32_t memsize = 0u;
        int valid = sfo && iso_read(lba, 0, sfo, bytes) == (int)bytes &&
                    lite_sfo_memsize(sfo, bytes, SR_LITE_TITLE_DISC_ID, &memsize);
        free(sfo);
        lite_check_sfo_result(valid, memsize);
        return;
#else
        fprintf(stderr, "LITE_DISC_METADATA_UNSUPPORTED: use the standalone program and its original PARAM.SFO\n");
        exit(2);
#endif
    }
    const char *name = path;
    for (const char *p = path; *p; ++p) {
        if (*p == '/' || *p == '\\') name = p + 1;
    }
    const size_t prefix = (size_t)(name - path);
    static const char filename[] = "PARAM.SFO";
    char *sidecar = malloc(prefix + sizeof filename);
    if (!sidecar) {
        fprintf(stderr, "LITE_METADATA_UNREADABLE: PARAM.SFO path allocation failed\n");
        exit(2);
    }
    memcpy(sidecar, path, prefix);
    memcpy(sidecar + prefix, filename, sizeof filename);
    FILE *file = fopen(sidecar, "rb");
    int open_error = errno;
    free(sidecar);
    if (!file && !flat && open_error == ENOENT) return;
    if (!file) {
        fprintf(stderr, "LITE_METADATA_UNREADABLE: original PARAM.SFO is required beside the program\n");
        exit(2);
    }
    /* The project ISO inspector also bounds a PARAM.SFO to 64 KiB. */
    uint8_t *sfo = malloc(65537u);
    size_t bytes = sfo ? fread(sfo, 1, 65537u, file) : 0u;
    uint32_t memsize = 0u;
    int valid = sfo && !ferror(file) && bytes <= 65536u && lite_sfo_memsize(sfo, bytes, NULL, &memsize);
    fclose(file);
    free(sfo);
    lite_check_sfo_result(valid, memsize);
}
#endif

#ifdef SR_LITE_COMPACT_MEMORY
static uint8_t *read_program_file(const char *path, size_t *out_len, const uint32_t *image_base) {
#else
static uint8_t *read_file(const char *path, size_t *out_len) {
#endif
    if (!path || !out_len) { fprintf(stderr, "invalid read_file params\n"); exit(2); }
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "cannot open %s\n", path); exit(2); }
    if (fseek(f, 0, SEEK_END) != 0) { fprintf(stderr, "cannot seek %s\n", path); fclose(f); exit(2); }
    long n = ftell(f);
    if (n < 0) { fprintf(stderr, "cannot size %s\n", path); fclose(f); exit(2); }
    if (fseek(f, 0, SEEK_SET) != 0) { fprintf(stderr, "cannot rewind %s\n", path); fclose(f); exit(2); }
    size_t size = (size_t)n;
    if ((long)size != n) { fprintf(stderr, "file too large %s\n", path); fclose(f); exit(2); }
#ifdef SR_LITE_COMPACT_MEMORY
    if (image_base) {
#ifdef SR_LITE_TITLE_IMAGE_BYTES
        if (size != SR_LITE_TITLE_IMAGE_BYTES) {
            fprintf(stderr, "LITE_TITLE_IMAGE_SIZE_MISMATCH: expected %u bytes, found %zu\n",
                    (unsigned)SR_LITE_TITLE_IMAGE_BYTES, size);
            fclose(f);
            exit(2);
        }
#endif
        lite_check_ram_requirement(*image_base, size);
        if (size > UINT32_MAX || !sr_guest_span_writable(*image_base, (uint32_t)size)) {
            fprintf(stderr, "image guest span invalid: base=0x%08x len=0x%zx\n", *image_base, size);
            exit(2);
        }
    }
    lite_check_title_metadata(path, image_base != NULL);
#endif
    uint8_t *d = (uint8_t *)malloc(size ? size : 1);
    if (!d) { fprintf(stderr, "allocation failure for %s\n", path); fclose(f); exit(2); }
    if (size > 0 && fread(d, 1, size, f) != size) {
        fprintf(stderr, "short read %s\n", path);
        free(d);
        fclose(f);
        exit(2);
    }
    fclose(f);
    *out_len = size;
    return d;
}

#ifdef SR_LITE_COMPACT_MEMORY
static uint8_t *read_file(const char *path, size_t *out_len) {
    return read_program_file(path, out_len, NULL);
}
#endif

typedef struct DriverElfImage {
    const uint8_t *bytes;
    size_t len;
} DriverElfImage;

/* SrPrxImageRead over the ELF file held in memory. */
static bool driver_elf_read(void *context, uint64_t offset, void *dst, uint32_t bytes) {
    const DriverElfImage *image = (const DriverElfImage *)context;
    if (offset > image->len || bytes > image->len - offset) return false;
    memcpy(dst, image->bytes + offset, bytes);
    return true;
}

static uint32_t load_elf(const uint8_t *elf, size_t len) {
    if (!elf || len < 52 || memcmp(elf, "\x7f""ELF", 4) != 0) {
        fprintf(stderr, "not an ELF or truncated header\n");
        exit(2);
    }
    uint32_t e_entry = rd32(elf + 24);
    uint32_t e_phoff = rd32(elf + 28);
    uint16_t phentsize = rd16(elf + 42);
    uint16_t phnum = rd16(elf + 44);

    if (phnum != 0 && phentsize < 32) {
        fprintf(stderr, "ELF program header entry too small\n");
        exit(2);
    }
    uint32_t ph_table_size = 0;
    if (!sr_size_mul_ok(phentsize, phnum, &ph_table_size)) {
        fprintf(stderr, "ELF program header table size overflow\n");
        exit(2);
    }
    if (!range_within(len, e_phoff, ph_table_size)) {
        fprintf(stderr, "ELF program header table out of range\n");
        exit(2);
    }

    /* Pass 1: Validate all PT_LOAD segments before mutating guest RAM */
    for (uint16_t i = 0; i < phnum; i++) {
        uint64_t ph_offset = (uint64_t)e_phoff + (uint64_t)i * phentsize;
        const uint8_t *ph = elf + ph_offset;
        uint32_t p_type = rd32(ph + 0);
        uint32_t p_off = rd32(ph + 4);
        uint32_t p_vaddr = rd32(ph + 8);
        uint32_t p_filesz = rd32(ph + 16);
        uint32_t p_memsz = rd32(ph + 20);

        if (p_type != 1) /* PT_LOAD */
            continue;

        if (p_filesz > p_memsz) {
            fprintf(stderr, "ELF PT_LOAD filesz exceeds memsz\n");
            exit(2);
        }
        if (!range_within(len, p_off, p_filesz)) {
            fprintf(stderr, "ELF PT_LOAD data out of range\n");
            exit(2);
        }
#ifdef SR_LITE_COMPACT_MEMORY
        lite_check_ram_requirement(p_vaddr, p_memsz);
#endif
        if (p_memsz > 0 && !sr_guest_span_writable(p_vaddr, p_memsz)) {
            fprintf(stderr, "ELF PT_LOAD guest range invalid: vaddr=0x%08x memsz=0x%08x\n", p_vaddr, p_memsz);
            exit(2);
        }
    }

    /* The PSP starts the executable at its module_start export, not at e_entry
     * (sr_prx_start_entry in prx_loader.h). Resolved before guest RAM changes, so
     * an image whose start entry cannot be read loads nothing. */
    DriverElfImage image = { elf, len };
    uint32_t start = e_entry;
    const char *violation = sr_prx_start_entry(driver_elf_read, &image, len, &start);
    if (violation) {
        fprintf(stderr, "ELF start entry cannot be read: %s\n", violation);
        exit(2);
    }

#ifdef SR_LITE_COMPACT_MEMORY
    lite_check_entry(start);
#endif
    /* Pass 2: Load validated segments */
    sr_mem_init();
    for (uint16_t i = 0; i < phnum; i++) {
        uint64_t ph_offset = (uint64_t)e_phoff + (uint64_t)i * phentsize;
        const uint8_t *ph = elf + ph_offset;
        uint32_t p_type = rd32(ph + 0);
        uint32_t p_off = rd32(ph + 4);
        uint32_t p_vaddr = rd32(ph + 8);
        uint32_t p_filesz = rd32(ph + 16);
#ifdef SR_LITE_COMPACT_MEMORY
        /* Image occupancy and the partition floor are in physical RAM; an
         * uncached load address still names those same bytes. */
        p_vaddr = SR_PHYS(p_vaddr);
#endif
        if (p_type == 1 && p_filesz) /* PT_LOAD */
            sr_load_segment(p_vaddr, elf + p_off, p_filesz);
        /* A zero-filled tail occupies RAM even though no bytes were copied. */
        uint32_t memsz = rd32(ph + 20);
        if (p_type == 1 && memsz && p_vaddr + memsz > sr_loaded_end())
            sr_loaded_end_set(p_vaddr + memsz);
    }
    return start;
}

static int parse_indexed_register(const char *name, char prefix, uint32_t *index) {
    if (!name || !index || name[0] != prefix) return 0;
    if (name[1] < '0' || name[1] > '9') return 0;
    char *end = NULL;
    errno = 0;
    unsigned long long val = strtoull(name + 1, &end, 10);
    const unsigned long long maximum = prefix == 'v' ? 127ULL : 31ULL;
    if (errno != 0 || !end || end == name + 1 || *end != '\0' || val > maximum) return 0;
    *index = (uint32_t)val;
    return 1;
}

static int parse_hex32(const char *text, uint32_t *value) {
    if (!text || !value || *text == '\0' || *text == '-' || *text == '+' || *text == ' ' || *text == '\t') return 0;
    const char *start = text;
    if (start[0] == '0' && (start[1] == 'x' || start[1] == 'X')) {
        start += 2;
    }
    if (!((*start >= '0' && *start <= '9') || (*start >= 'a' && *start <= 'f') || (*start >= 'A' && *start <= 'F'))) {
        return 0;
    }
    char *end = NULL;
    errno = 0;
    unsigned long long parsed = strtoull(start, &end, 16);
    if (errno != 0 || !end || end == start || *end != '\0' || parsed > 0xFFFFFFFFULL) return 0;
    *value = (uint32_t)parsed;
    return 1;
}

typedef struct DriverExpectedU32 {
    int enabled;
    uint32_t address;
    uint32_t value;
} DriverExpectedU32;

#define DRIVER_MAX_EXPECT_U32 16
/* The status of a run the scheduler ended in a GUEST_DEADLOCK (#3382): a guest thread waits and
 * nothing the runtime runs can wake one. Distinct from the other stops' statuses (2, 3, 7, 10,
 * 11) so a caller tells it apart without reading the output. */
#define DRIVER_GUEST_DEADLOCK_EXIT 12

static int parse_expected_u32(const char *argument, DriverExpectedU32 *expectations, int count) {
    static const char prefix[] = "--expect-u32=";
    if (!argument || !expectations || count <= 0) return 0;
    if (strncmp(argument, prefix, sizeof(prefix) - 1) != 0) return 0;
    const char *spec = argument + sizeof(prefix) - 1;
    const char *separator = strchr(spec, ':');
    if (!separator || separator == spec || separator[1] == '\0' || strchr(separator + 1, ':')) {
        return 0;
    }
    size_t address_length = (size_t)(separator - spec);
    size_t value_length = strlen(separator + 1);
    char address_text[16];
    char value_text[16];
    if (address_length >= sizeof(address_text) || value_length >= sizeof(value_text)) {
        return 0;
    }
    memcpy(address_text, spec, address_length);
    address_text[address_length] = '\0';
    memcpy(value_text, separator + 1, value_length + 1);
    uint32_t address, value;
    if (!parse_hex32(address_text, &address) || !parse_hex32(value_text, &value)) {
        return 0;
    }
    for (int i = 0; i < count; i++) {
        if (expectations[i].enabled && expectations[i].address == address) {
            return 0;
        }
    }
    for (int i = 0; i < count; i++) {
        if (!expectations[i].enabled) {
            expectations[i].enabled = 1;
            expectations[i].address = address;
            expectations[i].value = value;
            return 1;
        }
    }
    return 0;
}

static int validate_expectations(DriverExpectedU32 *expectations, int count) {
    for (int i = 0; i < count; i++) {
        if (!expectations[i].enabled) continue;
        if ((expectations[i].address & 3u) != 0 || !sr_guest_span_readable(expectations[i].address, 4)) {
            fprintf(stderr, "--expect-u32 guest address is unaligned or invalid: 0x%08x\n", expectations[i].address);
            return 0;
        }
    }
    return 1;
}

static void seed_from_init(const char *trace_path, CpuState *s) {
    if (strcmp(trace_path, "none") == 0) return;
    FILE *f = fopen(trace_path, "rb");
    if (!f) { fprintf(stderr, "cannot open %s\n", trace_path); exit(2); }
    char buf[8192];
    int found = 0;
    while (fgets(buf, sizeof(buf), f)) {
        if (strncmp(buf, "# init", 6) != 0)
            continue;
        found = 1;
        /* The trace writer names only registers that are not zero (src/ref/interp.cpp), so an
         * FCR31 it leaves out was 0, not the thread-entry word. */
        s->fcr31 = 0u;
        char *tok = strtok(buf + 6, " \t\n");
        while (tok) {
            char *eq = strchr(tok, '=');
            if (eq) {
                *eq = 0;
                const char *name = tok;
                const char *val_str = eq + 1;
                uint32_t val = 0, idx = 0;
                if (parse_hex32(val_str, &val)) {
                    if (parse_indexed_register(name, 'r', &idx)) s->r[idx] = val;
                    else if (parse_indexed_register(name, 'f', &idx)) s->fi[idx] = val;
                    else if (parse_indexed_register(name, 'v', &idx)) s->vi[idx] = val;
                    else if (strcmp(name, "hi") == 0) s->hi = val;
                    else if (strcmp(name, "lo") == 0) s->lo = val;
                    else if (strcmp(name, "fcr31") == 0) s->fcr31 = val;
                }
            }
            tok = strtok(NULL, " \t\n");
        }
        break;
    }
    fclose(f);
    if (!found) { fprintf(stderr, "no '# init' in %s\n", trace_path); exit(2); }
}

static int sr_driver_seed_boot_arguments(CpuState *state) {
    const char *path = getenv("SR_BOOT_PATH");
    if (!path || !path[0]) return 1;

    size_t path_len = strlen(path);
    if (path_len == 0u || path_len >= 4096u) {
        fprintf(stderr, "SR_BOOT_PATH must contain a path shorter than 4096 bytes\n");
        return 0;
    }
    uint32_t arglen = (uint32_t)path_len + 1u;
    if (arglen > UINT32_MAX - 15u) {
        fprintf(stderr, "SR_BOOT_PATH argument block size overflows stack alignment\n");
        return 0;
    }
    uint32_t rounded = (arglen + 15u) & ~15u;
    uint32_t sp = state->r[29];
    if (sp < rounded) {
        fprintf(stderr, "SR_BOOT_PATH could not be placed below the guest stack pointer\n");
        return 0;
    }
    if (sp - rounded < sr_loaded_end()) sp = SR_USER_RAM_END;
    uint32_t argp = sched_stage_root_arguments(rounded, sp);
    /* sched_start_thread copies this temporary source block onto the entry
       thread's own stack before guest code runs; keep boot args off the heap. */
    if (!argp || argp < sr_loaded_end() || !sr_guest_span_writable(argp, arglen)) {
        fprintf(stderr, "SR_BOOT_PATH could not be placed in guest memory\n");
        return 0;
    }

    memcpy(SR_HOST(argp), path, arglen);
    state->r[4] = arglen;
    state->r[5] = argp;
    sr_driver_boot_event("BOOT_EVENT phase=boot_arguments_seeded bytes=%u", arglen);
    return 1;
}

static int sr_driver_seed_loadexec_arguments(CpuState *state,
                                            const SrLoadExecRequest *request,
                                            uint32_t entry, uint32_t gp) {
    /* Ordinary flat games used the last 64 KiB outside the user partition. */
    uint32_t arg_base = 0;
    if (state && request && request->args && request->arglen && request->arglen <= 0x10000u) {
        arg_base = SR_GAME_RAM_MIB == 32 ? 0x0bff0000u :
            sched_stage_root_arguments((request->arglen + 15u) & ~15u, SR_USER_RAM_END);
    }
    if (!state || !request || (request->arglen &&
        (!arg_base || arg_base < sr_loaded_end() || !sr_guest_span_writable(arg_base, request->arglen)))) {
        fprintf(stderr, "LOAD_EXEC_ARGUMENT_STAGE_REFUSED: argument block is outside the "
                        "bounded guest staging span\n");
        return 0;
    }
    if (request->arglen)
        memcpy(SR_HOST(arg_base), request->args, request->arglen);
    state->pc = entry;
    state->r[28] = gp;
    state->r[29] = SR_USER_RAM_END - 0x100000u;
    state->r[4] = request->arglen;
    state->r[5] = request->arglen ? arg_base : 0u;
    return 1;
}

#ifndef SR_RUNTIME_LIBRARY
#ifdef SR_SELFTEST_ONLY
int driver_main(int argc, char **argv) {
#else
int main(int argc, char **argv) {
#endif
    SrRuntimeArgs args = { argc, argv, 0 };
    return sr_runtime_run(&args);
}
#endif

int sr_runtime_run(const SrRuntimeArgs *args) {
    if (!args || args->argc < 1 || !args->argv || !args->argv[0]) return 2;
#ifdef SR_CORO_HOST_STACK
    if (!args->stack_required || !sr_coro_main()) {
        fputs("HOST_STACK_BUDGET_UNAVAILABLE\n", stderr);
        return 2;
    }
#endif
    if (SR_GUEST_CORO_STACK_SIZE <= SR_DISPATCH_STACK_SAFETY_MARGIN ||
        args->stack_required > SR_GUEST_CORO_STACK_SIZE - SR_DISPATCH_STACK_SAFETY_MARGIN) {
        fprintf(stderr, "HOST_STACK_TOO_SMALL: chain=%zu reserve=%zu stack=%zu\n",
                args->stack_required, SR_DISPATCH_STACK_SAFETY_MARGIN, (size_t)SR_GUEST_CORO_STACK_SIZE);
        return 2;
    }
    int argc = args->argc;
    char **argv = args->argv;
    uint32_t entry;
    const char *ref_trace, *out;
    DriverExpectedU32 expectations[DRIVER_MAX_EXPECT_U32];
    memset(expectations, 0, sizeof(expectations));
    /* Before any thread: a relayed game outlives a launcher that stops reading (#3750). */
    nk_shared_output_relay_prepare();
#ifdef SR_LITE_PROFILE
    /* Nakagawa Lite (#3492): no launcher starts this build, so it fixes the settings an Authentic
     * launch exports (ace.h) before anything below reads one. */
    if (ace_lite_profile_apply() < 0) return 1;
#endif
    VshImage vsh = {0};
    if (argc > 1 && !strncmp(argv[1], "--vsh", 5)) {
        if (argc != 3 || argv[1][5] != '=') {
            fprintf(stderr, "usage: driver --vsh=PSP-1000|PSP-2000 <installed-image>\n");
            return 2;
        }
        if (!read_vsh_image(argv[1] + 6, argv[2], &vsh)) return 2;
        argc = 1;  /* The image path cannot also be a game option. */
    }
    sr_flight_init();
    /* The run recorder records only on the scheduler's deterministic clock (videorec.h). */
    sr_videorec_set_clock(sched_clock_deterministic);

#ifndef SR_SELFTEST_ONLY
#ifdef _WIN32
    SetUnhandledExceptionFilter(sr_crash_filter);
    /* Run-time DLL loads (SDL's vulkan-1.dll, the overlay's SDL3_ttf, OpenXR) search only this
     * program's folder and System32, never the current folder or PATH: the player's rule
     * (nk_platform_harden_library_search). Before SDL or any plug-in can load a library. */
    if (!SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_DEFAULT_DIRS))
        fprintf(stderr, "Windows refused to limit where DLLs are loaded from "
                        "(SetDefaultDllDirectories, error %lu); the current folder and PATH may "
                        "still be searched\n", (unsigned long)GetLastError());
#endif
#endif

    /* Performance is an explicit visual/audio smoke-test mode. Redirecting both C
     * streams to the null device removes terminal/file I/O without scattering a
     * behavior-changing quiet check through every compatibility diagnostic. */
    {
        const char *quiet = getenv("SR_QUIET");
        if (quiet && quiet[0] && strcmp(quiet, "0") != 0) {
#ifdef _WIN32
            sr_redirect_quiet_stream(stdout, "NUL", "stdout");
            sr_redirect_quiet_stream(stderr, "NUL", "stderr");
#else
            sr_redirect_quiet_stream(stdout, "/dev/null", "stdout");
            sr_redirect_quiet_stream(stderr, "/dev/null", "stderr");
#endif
        }
    }
    /* With the player attaching stdout and stderr to the per-session log, keep each
       diagnostic line durable even if the player later stops the child, without a
       system call per byte on the thread that prints it (#1296). */
    (void)sr_debug_streams_init();

    /* Initialize debug framework from SR_DEBUG env var (or legacy SR_* vars) */
    g_sr_debug = sr_debug_init();
    sr_debug_init_watches();
    sr_perf_init();
    sr_profile_init();
    /* Fired-patch report (#1274) at an ordinary exit; the _Exit paths call it directly. */
    (void)atexit(sr_compat_report);
    /* Execution share at every exit: the _Exit paths reach it through sr_perf_shutdown. */
    sr_exec_share_arm();
    (void)atexit(sr_exec_share_report);
    /* Ace Mode (ace.h): SR_ACE is read once, before any renderer or presenter starts, so the
     * device, the samplers and the present path all see the run's one switch. An Ace run is
     * stamped in the flight recorder, and its per-run report and exit line are written at an
     * ordinary exit (exit(), the window closing); a fatal _Exit path writes no report. */
    if (ace_init_from_env()) {
        sr_flight_set_enhancements(ace_spec_text());
        ge_set_twin_refusal_report(sr_driver_twin_refused);
        /* sas=sinc (#2054): the feature runs once a SAS mixer has the switch. A link without
         * the mixer (the headless gate) refuses it, and ace_finish reports it as never run. */
        if (ace_effective()->sas == ACE_SAS_SINC && sr_hle_sas_set_band_limited(1))
            ace_confirm(ACE_FEATURE_SAS);
        /* tess=2..4 (#2053): finer Bezier and spline patches, read from the line, so an
         * authentic run (g_ace_on 0, an all-zero effective config) never gets them. */
        if (ace_effective()->tess > 1 && ge_patch_tess_init(ace_effective()->tess) > 1)
            ace_confirm(ACE_FEATURE_TESS);
        (void)atexit(ace_finish);
        /* peak=limit (#2137): the SAS mixer keeps the sums it saturates and the host audio
         * backend limits them; it runs once both have the switch, before the first grain. A link
         * without either (the headless gate) refuses it, and ace_finish reports it as never run. */
        if (ace_effective()->peak && sr_hle_sas_set_wide_mix(1) && sr_audio_set_true_peak_limiter(1)) {
            ace_confirm(ACE_FEATURE_PEAK);
            (void)atexit(driver_peak_stats_to_ace);
        }
    }

    for (int i = 1; i < argc; i++) {
        if (strncmp(argv[i], "--expect-u32", 12) != 0) continue;
        if (!parse_expected_u32(argv[i], expectations, DRIVER_MAX_EXPECT_U32)) {
            fprintf(stderr, "invalid or duplicate --expect-u32 option: %s\n", argv[i]);
            return 2;
        }
    }

    if (g_sr_debug) {
        fprintf(stderr, "Debug: SR_DEBUG=0x%02x (", g_sr_debug);
        if (g_sr_debug & SR_DBG_MEM)   fprintf(stderr, "MEM ");
        if (g_sr_debug & SR_DBG_HLE)   fprintf(stderr, "HLE ");
        if (g_sr_debug & SR_DBG_SCHED) fprintf(stderr, "SCHED ");
        if (g_sr_debug & SR_DBG_GE)    fprintf(stderr, "GE ");
        if (g_sr_debug & SR_DBG_INPUT) fprintf(stderr, "INPUT ");
        if (g_sr_debug & SR_DBG_FS)    fprintf(stderr, "FS ");
        if (g_sr_debug & SR_DBG_VIDEO) fprintf(stderr, "VIDEO ");
        if (g_sr_debug & SR_DBG_MISC)  fprintf(stderr, "MISC ");
        fprintf(stderr, ")\n");
    }

#ifdef SR_PUBLIC_SAFE
    sr_driver_boot_event("BOOT_EVENT phase=init public_safe=1");
#else
    sr_driver_boot_event("BOOT_EVENT phase=init public_safe=0");
#endif

#ifdef SR_SDL3VK
    /* The SDL3/Vulkan runtime links gui.c, which owns the player's optional local guest-memory
     * channel; the headless gate and this file's own harnesses build without both. It goes in
     * before the first sr_mem_init so guest memory is the arena the player reads. A named channel
     * that cannot be used ends the run here by name: it must not go on with private memory. */
    if (!gui_guest_memory_channel_install()) {
        fprintf(stderr, "GUEST_MEMORY_CHANNEL_UNAVAILABLE: the player's local guest-memory "
                        "channel could not be opened\n");
        exit(2);
    }
#endif

    if (vsh.bytes) {
        sr_mem_init();
        sr_load_segment(vsh.base, vsh.bytes, vsh.size);
        free(vsh.bytes);
        entry = vsh.entry;
        ref_trace = out = "none";
        goto have_image;
    }

    /* Image mode: a pre-relocated flat image (e.g. a rebased PRX from tools/prxload.py) is
     * loaded at <base> and run from <entry>. Required for relocatable PRXs, which must be
     * rebased + relocated before they have concrete addresses.
     *   driver --image <image.bin> <base-hex> <entry-hex> <ref-trace> <out-trace>  */
    if (argc >= 7 && strcmp(argv[1], "--image") == 0) {
        size_t len = 0;
#ifndef SR_LITE_COMPACT_MEMORY
        uint8_t *img = read_file(argv[2], &len);
#endif
        uint32_t base = 0;
        if (!parse_hex32(argv[3], &base) || !parse_hex32(argv[4], &entry)) {
            fprintf(stderr, "invalid base or entry address: base=%s entry=%s\n", argv[3], argv[4]);
#ifndef SR_LITE_COMPACT_MEMORY
            free(img);
#endif
            exit(2);
        }
#ifdef SR_LITE_COMPACT_MEMORY
        lite_check_entry(entry);
        base = SR_PHYS(base);
        uint8_t *img = read_program_file(argv[2], &len, &base);
#endif
        ref_trace = argv[5];
        out = argv[6];
#ifndef SR_LITE_COMPACT_MEMORY
        if (len > 0xFFFFFFFFu || !sr_guest_span_writable(base, (uint32_t)len)) {
            fprintf(stderr, "image guest span invalid: base=0x%08x len=0x%zx\n", base, (size_t)len);
            free(img);
            exit(2);
        }
#endif
        if (len >= sizeof vsh_magic && !memcmp(img, vsh_magic, sizeof vsh_magic)) {
            fprintf(stderr, "VSH_MODEL_REQUIRED: Select a PSP model with --vsh.\n");
            free(img);
            return 2;
        }
        sr_mem_init();
        sr_load_segment(base, img, (uint32_t)len);
#ifdef SR_LITE_COMPACT_MEMORY
        free(img);
#endif
        goto have_image;
    }
    if (argc < 4) {
        fprintf(stderr, "usage: driver <elf> <ref-trace> <out-trace> [--sched] [--expect-u32=ADDR:VALUE]\n"
                        "       driver --image <image.bin> <base-hex> <entry-hex> <ref-trace> <out-trace> [--sched] [--expect-u32=ADDR:VALUE]\n");
        return 2;
    }
    {
        size_t len = 0;
        uint8_t *elf = read_file(argv[1], &len);
        entry = load_elf(elf, len);
#ifdef SR_LITE_COMPACT_MEMORY
        free(elf);
#endif
    }
    ref_trace = argv[2];
    out = argv[3];
have_image:;
    sr_driver_boot_event("BOOT_EVENT phase=image_loaded entry=0x%08x", entry);
    if (!validate_expectations(expectations, DRIVER_MAX_EXPECT_U32)) {
        return 2;
    }

    CpuState s;
    memset(&s, 0, sizeof(s));
    sr_thread_ctrl_init(&s);  /* FCR31, identity S/T, no D prefix, measured RCX0-7 */
    /* The direct entry is a host entry (#1375): its $ra is the host return address unless the
     * reference trace recorded one, which then seeds both sides of the comparison (the
     * reference runner, src/ref/run_elf.cpp, starts the same way). */
    s.r[31] = SR_HOST_RETURN_PC;
    seed_from_init(ref_trace, &s);
    if (s.r[29] == 0) s.r[29] = SR_USER_RAM_END - 0x100000u;
    s.pc = entry;

    fprintf(stderr, "Calling sr_register_all()...\n");
    sr_register_all();
    fprintf(stderr, "sr_register_all() returned\n");
    /* files=patch (contract 11.3.15): every patched disc file is checked now, before the guest
     * runs. A run that asked for the patches never goes on without them: not when one is refused,
     * and not when the line that asked was (Ace is off for that run). */
    {
        const char *line = getenv("SR_ACE");
        const int wanted = ace_effective()->files;
        const int patched = sr_file_patches_start(wanted);
        if (!g_ace_on && line && strstr(line, "files=patch")) {
            fprintf(stderr, "ENHANCEMENT_DATA_MISMATCH: the launch line that asks for files=patch was "
                            "refused; the run stops here\n");
            return 1;
        }
        if (patched < 0) {
            fprintf(stderr, "ENHANCEMENT_DATA_MISMATCH: the run stops here\n");
            return 1;
        }
        if (patched > 0) ace_confirm(ACE_FEATURE_FILES);
    }
    sr_driver_boot_event("BOOT_EVENT phase=runtime_registered entry=0x%08x", entry);
    /* "none" as the out path disables tracing -- much faster for HLE bring-up, where the goal
     * is to reach the next unimplemented import rather than diff a trace. */
    if (strcmp(out, "none") != 0 && sr_trace_open(out, "cgtest", entry) != 0) {
        fprintf(stderr, "cannot open out trace %s\n", out);
        return 2;
    }
    /* A guest can spin before its first VBLANK, so arm an opted-in trace window
     * once the trace sink exists and before any guest instruction can run. */
    if (strcmp(out, "none") != 0) sr_trace_window_configure();
    RecompFn fn = sr_lookup(entry);
    if (!fn) {
        /* Entry point not compiled — the codegen likely skipped it (e.g. a module-start
         * wrapper whose first instruction is a syscall the analyzer treats as a HLE boundary).
         * A title configuration may name that module-start address; with no configured
         * fallback there is nothing generic to try, so the existing failure path stands. */
        uint32_t fallback = sr_vsh_model ? 0u : sr_title_config_fallback_entry();
        if (!fallback) {
            fprintf(stderr, "no recompiled function at entry 0x%08x "
                            "(no title fallback entry is configured)\n", entry);
            return 2;
        }
        fprintf(stderr, "entry 0x%08x not compiled, trying configured fallback 0x%08x\n", entry, fallback);
#ifdef SR_LITE_COMPACT_MEMORY
        lite_check_entry(fallback);
#endif
        fn = sr_lookup(fallback);
        if (!fn) { fprintf(stderr, "no recompiled function at entry 0x%08x (fallback also missing)\n", entry); return 2; }
        entry = fallback;
        s.pc = entry;
    }

    driver_log_authentic_limits();

    /* Cold extracted-data census: prepare BEFORE the GUI, the scheduler, or any
     * direct guest invocation exists. This is the last safe point -- title and
     * runtime configuration are final here (image loaded, sr_register_all done,
     * entry validated/fallback resolved) and no guest thread exists that could
     * starve on host filesystem contention. The historical lazy data_init()
     * inside h_IoOpen ran this whole census from the first guest sceIoOpen on
     * the scheduler thread. */
    sr_driver_boot_event("BOOT_EVENT phase=index_prepare_begin");
    int data_state = sr_host_data_prepare();
    sr_driver_boot_event("BOOT_EVENT phase=index_prepare_end state=%d ready=%zu",
            data_state, sr_host_data_entry_count());

    int use_sched = sr_vsh_model != SR_VSH_NONE;
    int gui_requested = 0;
    /* Set when the run without the scheduler stopped at an HLE stop (an unsupported import,
     * a guest fault, the libfont start-up stop): each longjmps to g_hle_jmp. */
    volatile int direct_import_stop = 0;
    /* Set when a LoadExec restart could not be carried out; the run ends with status 2. */
    const char *run_refusal = NULL;
    int guest_deadlock = 0;   /* the scheduler ended in a GUEST_DEADLOCK (#3382) */
    for (int i = 1; i < argc; i++) if (strcmp(argv[i], "--sched") == 0) use_sched = 1;
    for (int i = 1; i < argc; i++) if (strcmp(argv[i], "--gui") == 0) {
        char caption[SR_WINDOW_TITLE_CAP];
        char game_title[SR_WINDOW_TITLE_GAME_MAX + 1];
        (void)sr_window_title_from_env(game_title, sizeof(game_title));
        sr_window_title_format(game_title, caption, sizeof(caption));
        gui_init(caption);
        gui_requested = 1;
        use_sched = 1;
    }

    if (!sr_cheats_patch_ready()) return 2;
    if (gui_headless_acceptance_requested() &&
        (!gui_requested || !gui_headless_acceptance_ready())) {
        sr_driver_boot_event("BOOT_EVENT phase=headless_acceptance status=FAIL reason=window_presenter_unavailable");
        driver_run_teardown();
        return SR_HEADLESS_ACCEPTANCE_EXIT_PRESENTER_UNAVAILABLE;
    }
    /* The display offers no picture mode the game window can show the game, its pause menu and
     * its HUD in (#4545): gui_init named the stop, and no other window is taken in its place, so
     * the run ends here, before the game's first instruction, with a failure status. */
    if (gui_requested && gui_display_refused()) {
        driver_run_teardown();
        return driver_run_end(2, "the display offers no picture mode the game window can use");
    }
    /* No presenter could open the game window and the launch needs one (SR_WINDOW_REQUIRED,
     * #5083): gui_init named the stop, so the run ends here too, before the game starts. */
    if (gui_requested && gui_window_refused()) {
        driver_run_teardown();
        return driver_run_end(2, "no presenter could open the game window");
    }
    sr_mods_start();
    /* An acceptance launch ends the scheduler once its requested frames were presented; a
     * quit or a finished GE capture ends it the same way, at a scheduler boundary. */
    if (use_sched) {
        sr_sched_stop_requested = driver_stop_requested;
        ge_capture_exit_set_deferred(1);
    }
    if (gui_pause_presenter()) {
        s_driver_pause_host.enter = gui_pause_enter;
        s_driver_pause_host.frame = gui_pause_frame;
        s_driver_pause_host.leave = gui_pause_leave;
        s_driver_pause_host.game_goes_on = sr_net_in_room;   /* the menu over the running game (#5853) */
        s_driver_pause_host.menu_open = gui_running_menu_open;
        s_driver_pause_host.menu_frame = gui_running_menu_frame;
        s_driver_pause_host.online_session = driver_rooms_possible;
#ifdef SR_SDL3VK
        s_driver_pause_host.backgrounded = sdl3vk_app_backgrounded;
        s_driver_pause_host.drain = gui_pump;
        s_driver_pause_host.take_away_periods = sdl3vk_take_away_periods;
        s_driver_pause_host.take_shown = sdl3vk_take_shown;
#endif
    }
    sr_sched_pause_host = &s_driver_pause_host;

    if (use_sched) {
        /* Run with the cooperative scheduler so the program's threads interleave. A
         * package-local sceKernelLoadExec request stops this scheduler at its next
         * guest-thread exit boundary; the outer loop then clears guest state and boots
         * the declared project program from the same runtime module package. sched_init
         * is process-start-only; LoadExec uses the explicit teardown/rebind seam below. */
        sched_init(&s);
        if (!sr_driver_seed_boot_arguments(&s)) {
            driver_run_teardown();
            return driver_run_end(2, "SR_BOOT_PATH");
        }
        sched_preempt_timer_start();
        /* The host audio device opens here, once, before the guest's first instruction
         * (#2361). Opening it takes tens of milliseconds, and every guest thread runs on this
         * one host thread, so an open at the guest's first audio call would stall sound and
         * picture together just as the game begins to play. It comes after
         * sched_preempt_timer_start, which raises this thread's priority in a paced run (the
         * turbo and deterministic clocks raise nothing): on Linux the threads a raised thread
         * creates inherit its nice value, and SDL's audio device thread is created by this
         * open. sr_audio_init makes the same decision as at a first audio call:
         * SR_AUDIO_DISABLED=1, SR_AUDIO_BACKEND=null (none, 0, off), or SR_HEADLESS=1 without
         * SR_AUDIO_BACKEND opens nothing, and a failed open is reported once and the run goes
         * on silently, so the result is not needed here. Outside the LoadExec loop: a replacement
         * program keeps the open device. A run without the scheduler (below) opens the device
         * at its first audio call. */
        (void)sr_audio_init();
#ifdef SR_SDL3VK
        /* SR_DIRECT_STATE=1 (state_direct.h): the scheduler saves or loads the running guest. The
         * headless gate and this file's own harnesses build without the subsystems it holds. */
        sr_direct_state_install(1);
#endif
#ifdef NK_PORT_API
        /* A port's own code (nk_port.h) starts here, once: every check of the start has passed and the
         * game's first thread runs next. A replacement program (LoadExec) doesn't start it again. */
        if (nk_port_run_start() != 0) {
            sched_host_thread_end();   /* as after the loop: the start above joined (#4275) */
            driver_run_teardown();
            return driver_run_end(2, "the port's own code refused to start");
        }
#endif
        for (;;) {
            sr_driver_boot_event("BOOT_EVENT phase=guest_start mode=scheduler entry=0x%08x", entry);
            /* No entry thread (the title's module_start parameters refused): nothing ran, so
             * the run ends with a failure status, not as a run that returned normally, after
             * the run's ordered teardown like every other refusal here. */
            const int sched_status = sched_run(entry, s.r[4], s.r[5]);
            if (sched_status == SCHED_RUN_GUEST_DEADLOCK) {
                /* A guest thread waits and nothing can wake one: the scheduler named it
                 * (GUEST_DEADLOCK); no replacement program is booted after it. */
                guest_deadlock = 1;
                sr_hle_loadexec_finish();
                break;
            }
            if (sched_status != 0) {
                run_refusal = "the module_start thread could not be created";
                break;
            }

            /* A run stopped from outside the guest ends here, even with a LoadExec queued, and
             * so does one the person asked to quit before the stop was due (a LoadExec from the
             * guest's exit callback): no replacement program is booted. */
            if (driver_stop_requested() || gui_quit_requested()) {
                sr_hle_loadexec_finish();
                break;
            }
            SrLoadExecRequest request;
            memset(&request, 0, sizeof(request));
            if (!sr_hle_loadexec_take(&request)) {
                sr_hle_loadexec_finish();
                break;
            }

#ifdef SR_LITE_COMPACT_MEMORY
            if (request.arglen != 0u) {
                fprintf(stderr, "LOAD_EXEC_ARGUMENT_STAGE_REFUSED: Lite has no upper-RAM argument staging span\n");
                sr_hle_loadexec_release(&request);
                run_refusal = "LoadExec arguments need a staging span unavailable on Lite";
                break;
            }
#endif
            if (!sched_reset_for_loadexec()) {
                fprintf(stderr, "LOAD_EXEC_SCHEDULER_RESET_REFUSED: unable to retire old guest threads\n");
                sr_hle_loadexec_release(&request);
                run_refusal = "LoadExec could not retire the old guest threads";
                break;
            }
            sr_hle_loadexec_reset_guest_state();
            sr_mem_reset();
            /* The replacement module is the first image in a new user process.
             * Its project-owned runtime loader allocates above this synthetic image
             * floor; a real program ELF is loaded by load_elf and supplies its own end. */
            sr_loaded_end_set(0x08800000u);
            uint32_t next_entry = 0u, next_gp = 0u;
            if (!sr_hle_loadexec_boot_module(request.guest_path, &next_entry, &next_gp)) {
                sr_hle_loadexec_release(&request);
                run_refusal = "LoadExec could not boot the replacement module";
                break;
            }
            memset(&s, 0, sizeof(s));
            sr_thread_ctrl_init(&s);
            if (!sr_driver_seed_loadexec_arguments(&s, &request, next_entry, next_gp)) {
                sr_hle_loadexec_release(&request);
                run_refusal = "LoadExec could not pass the replacement its arguments";
                break;
            }
            sched_set_guest_process_gp(next_gp);
            sr_driver_boot_event("BOOT_EVENT phase=loadexec_restart entry=0x%08x args=%u",
                                 next_entry, request.arglen);
            entry = next_entry;
            sr_hle_loadexec_release(&request);
        }
        /* Every end of the loop comes here: what sched_preempt_timer_start joined, this same
         * thread leaves before the teardown (#4275). */
        sched_host_thread_end();
    } else {
#ifdef NK_PORT_API
        /* A direct run would play the game without its port and say nothing. */
        nk_port_refuse_direct_run();
        driver_run_teardown();
        return driver_run_end(2, "a port's own code needs a run with the scheduler");
#endif
#ifdef SR_SDL3VK
        sr_direct_state_install(0);   /* asked for: the game would start at its beginning and say nothing */
#endif
        if (!sr_driver_seed_boot_arguments(&s)) {
            driver_run_teardown();
            return driver_run_end(2, "SR_BOOT_PATH");
        }
        const char *boot_path = getenv("SR_BOOT_PATH");
        if (boot_path && boot_path[0]) {
            /* The block begins at r[5]; start the direct entry below it so its
               stack prologue cannot overwrite the guest-visible argument. */
            s.r[29] = s.r[5];
        }
        /* The entry is a host entry like every other (#1375): a linked call that returns to
         * SR_HOST_RETURN_PC (its $ra, seeded above), so a TAIL step into interpreted code still
         * returns to the host. The dispatch owns the AOT tier and its SR_PERF span. */
        if (sr_perf_enabled) sr_perf_guest_begin();
        /* Without the scheduler an HLE stop (an unsupported import in hle.c, among others)
         * longjmps to g_hle_jmp; arm it here, so the stop returns to main and the trace
         * closes and the results report. */
        if (sr_setjmp(g_hle_jmp) == 0) {
            dispatch_from_host(&s, entry);
        } else {
            /* The jump discarded every nested native body's C frames: drop the parallel AOT
             * return-boundary stack with them, and reclaim the guest frames of any nested
             * host->guest call in flight (no scheduler, so all of them). */
            sr_aot_return_boundaries_reset();
            sr_tail_assert_empty("tail-transfer-live-at-unwind");
            unsigned reclaimed = sr_nested_frame_release_all();
            if (reclaimed)
                fprintf(stderr, "driver: reclaimed %u nested guest-call frame(s) after the "
                                "HLE-boundary longjmp\n", reclaimed);
            direct_import_stop = 1;
        }
        if (sr_perf_enabled) sr_perf_guest_end();
    }
    driver_run_teardown();
    if (run_refusal) return driver_run_end(2, run_refusal);

    const char *ppm_path = getenv("SR_PPM_DUMP");
    if (ppm_path) {
        uint32_t fb_addr = 0x09000000;
        FILE *pf = fopen(ppm_path, "wb");
        if (pf) {
            fprintf(pf, "P6\n64 64\n255\n");
            for (int i = 0; i < 64 * 64; i++) {
                uint32_t pixel = MEM_R32(fb_addr + i * 4);
                uint8_t r = pixel & 0xFF;
                uint8_t g = (pixel >> 8) & 0xFF;
                uint8_t b = (pixel >> 16) & 0xFF;
                fputc(r, pf);
                fputc(g, pf);
                fputc(b, pf);
            }
            fclose(pf);
            fprintf(stderr, "[driver] Framebuffer PPM dumped to %s\n", ppm_path);
        }
    }

    fprintf(stderr, "done (hit_hle=%d)\n", sr_hit_hle);

    int any_failure = 0;
    for (int i = 0; i < DRIVER_MAX_EXPECT_U32; i++) {
        if (!expectations[i].enabled) continue;
        uint32_t actual = MEM_R32(expectations[i].address);
        int matches = actual == expectations[i].value;
        fprintf(
            stderr,
            "DRIVER_EXPECT_U32 addr=0x%08x got=0x%08x expected=0x%08x status=%s\n",
            expectations[i].address,
            actual,
            expectations[i].value,
            matches ? "PASS" : "FAIL"
        );
        if (!matches) any_failure = 1;
    }
    if (direct_import_stop) {
        fprintf(stderr, "HLE_BOUNDARY_STOP: the run without the scheduler stopped at the HLE "
                        "stop named above\n");
        return driver_run_end(7, "an HLE stop ended the run without the scheduler");
    }
    if (any_failure) return driver_run_end(3, "a DRIVER_EXPECT_U32 check failed");
    if (guest_deadlock)
        return driver_run_end(DRIVER_GUEST_DEADLOCK_EXIT, "a guest deadlock ended the run");

    if (gui_headless_acceptance_requested()) {
        if (gui_headless_acceptance_complete()) {
            uint32_t presented = gui_headless_acceptance_presented_frames();
            sr_driver_boot_event("BOOT_EVENT phase=headless_acceptance status=PASS presented_frames=%u",
                                 presented);
            return driver_run_end(SR_HEADLESS_ACCEPTANCE_EXIT_REACHED,
                                  "the headless acceptance checkpoint was reached");
        }
        sr_driver_boot_event("BOOT_EVENT phase=headless_acceptance status=FAIL reason=checkpoint_not_reached presented_frames=%u",
                             gui_headless_acceptance_presented_frames());
        return driver_run_end(SR_HEADLESS_ACCEPTANCE_EXIT_NOT_REACHED,
                              "the headless acceptance checkpoint was not reached");
    }

    return driver_run_end(0, "the run returned to the driver");
}
