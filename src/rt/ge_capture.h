// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

#ifndef SR_GE_CAPTURE_H
#define SR_GE_CAPTURE_H

#include "ge_shared.h"

#include <stddef.h>
#include <stdint.h>

#define GE_CAPTURE_PAGE_SIZE 4096u
#define GE_CAPTURE_VRAM_BASE 0x04000000u
#define GE_CAPTURE_VRAM_SIZE 0x00200000u
#define GE_CAPTURE_ZBUF_WORDS (512u * 272u)

typedef struct GeCapturePage {
    uint32_t addr;
    uint8_t data[GE_CAPTURE_PAGE_SIZE];
} GeCapturePage;

/* One GE run of the captured frame (one ge_run_list call); list_addrs[i] is where run i
 * starts. A run that stopped before its list's END stopped at end_addr: at its stall address,
 * or where the scheduler stopped it. A replay stops it there too and runs nothing beyond: the
 * words past that address are whatever the guest had there, not commands the GE executed
 * (#3476). */
#define GE_CAPTURE_RUN_RESUME 1u   /* goes on from where an earlier run of the capture stopped */
#define GE_CAPTURE_RUN_ENDED  2u   /* end_addr and commands are recorded */
typedef struct GeCaptureRun {
    uint32_t stall_addr;   /* the stall address the run had; 0: none */
    uint32_t end_addr;     /* what ge_run_list returned: 0 at the list's END, else where it stopped */
    uint32_t commands;     /* command words the run executed */
    uint32_t flags;        /* GE_CAPTURE_RUN_* */
} GeCaptureRun;

typedef struct GeCaptureFixture {
    uint32_t frame;
    uint32_t *list_addrs;
    GeCaptureRun *runs;    /* list_count records, one per list_addrs entry */
    uint32_t list_count;
    GeState initial_state;
    GeState final_state;
    uint16_t *initial_zbuf;
    uint8_t *initial_vram;
    GeCapturePage *pages;
    uint32_t page_count;
} GeCaptureFixture;

/* Hot GE memory accessors branch on this directly, avoiding a function call when capture is
 * inactive. Only ge_capture_begin/abort may change it. */
extern int g_ge_capture_active;

/* Capture is scoped to one GE frame. The caller materializes any GPU-only target/depth state
 * before begin, records each list, then routes GE memory access through note_memory (GE
 * reads) and note_write (GE writes). VRAM and the software depth buffer are copied eagerly;
 * other guest memory is saved by touched 4 KiB page, and each byte is recorded as the GE
 * first consumes it, so a list the CPU streams past a stall, or a buffer it fills after an
 * earlier draw touched the page, is saved as the GE read it. A byte the CPU changes after
 * the GE consumed it, or a CPU store to VRAM followed by more GE work, cannot be replayed
 * from one copy: the capture is dropped by name and the next list may begin it again. */
/* Begin at the exact command address of the invocation that crossed into the
 * armed frame.  This may be a fresh list or a resumed stall PC; either is a
 * complete replay start when paired with the captured GE state and memory. */
int  ge_capture_begin(const char *path, uint32_t frame, uint32_t start_list_addr,
                      const GeState *state, const uint16_t *zbuf);
int  ge_capture_add_list(uint32_t list_addr);
/* A run that goes on at `addr`, where an earlier run stopped (ge_run_list's resume). When no
 * run of this capture stopped there, the list stopped before the capture began and the run is
 * recorded as a replay start, as begin's is. */
int  ge_capture_add_resume(uint32_t addr);
/* The stall address of the run begin, add_list or add_resume just recorded (0: none). */
void ge_capture_note_stall(uint32_t stall_addr);
/* That run returned `next_addr` after `commands` command words. A run with no such note is
 * replayed to its list's END, as a version 2 fixture's lists are. */
void ge_capture_note_run_end(uint32_t next_addr, uint64_t commands);
void ge_capture_note_memory(uint32_t addr, uint32_t bytes);
/* Record exact retained bytes from a guest span outside the eager VRAM snapshot.
 * Return 0 on an invalid source or a contradictory observation. */
int  ge_capture_note_observed_sparse(uint32_t addr, const void *resident, uint32_t bytes);
/* The GE is about to write `bytes` bytes from `src` at `addr`. */
void ge_capture_note_write(uint32_t addr, const void *src, uint32_t bytes);
/* A CPU-side store to VRAM (sr_ge_vram_write_commit outside the GE's own stores). */
void ge_capture_note_cpu_vram_store(uint32_t addr, uint32_t bytes);
/* Called before each GE list run: drops the capture (returning 1) when a CPU VRAM store
 * noted since begin would reach the GE. */
int  ge_capture_drop_after_cpu_vram_store(void);
int  ge_capture_end(const GeState *final_state);
void ge_capture_abort(void);
int  ge_capture_active(void);

/* Reads a version 3 fixture, or a version 2 one (written before the run records existed):
 * each of its lists loads as one run with no stall address and no recorded end. */
int  ge_capture_load(const char *path, GeCaptureFixture *out);
int  ge_capture_apply(const GeCaptureFixture *fixture, GeState *state, uint16_t *zbuf);
void ge_capture_free(GeCaptureFixture *fixture);
/* Zeroed host memory for the whole guest arena of this build's memory size, with its length in
 * *bytes (0 when there is none): what a replay points g_mem into. The caller frees it. */
uint8_t *ge_capture_new_arena(size_t *bytes);

#endif
