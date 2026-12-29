// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

/*
 * Direct save states (#2146, #2172): the running guest written out and put back, with no replay.
 *
 * SR_DIRECT_STATE=1 is a developer switch, off by default, and the player does not offer it. It
 * turns the save-state variables of replay_checkpoint.h into direct ones: SR_SAVESTATE_DIR names
 * the folder, F2 or SR_SAVESTATE_AT asks for a state, SR_LOADSTATE loads one in a fresh run of the
 * same executable. It needs SR_DETERMINISTIC_CLOCK=1 and a program translated with
 * `codegen.py --state-resume`, whose bodies have resume points ("Resume at a PC" in
 * docs/ARCHITECTURE.md). docs/ARCHITECTURE.md, "What a direct state has to hold", lists every piece
 * of state and what happens to it.
 *
 * Capture everything exactly, or refuse and name what was missing:
 *
 *   - A state is taken at the top of the scheduler's loop, where no guest thread runs, and only
 *     when every thread can be described from data: it has not started, has ended, is parked by
 *     sr_yield at a resume point, or waits in an import whose wait is data. Saving switches no
 *     thread and moves no clock, so a run that saves is the run that does not. The first such
 *     point after the request is taken; until then it waits, and says so.
 *   - Host state the exporters do not hold is changed only by imports. So the mode notes every
 *     import from the first instruction on, and a program that has called one outside the list in
 *     state_direct.c, whose handlers touch nothing but exported state, is refused by that import's
 *     name. A movie, an MP3 decoder, an open Memory Stick file: each refuses until it has an exporter.
 *   - A setting that decides what a held import does (SR_GE_TIMING, SR_WAIT_TIMING, the software GE's
 *     bisecting switches, the clock's slice) is held too, and a load under another one is refused by name.
 *   - A load checks the whole file first, then each segment, then that each segment saves back to
 *     the same bytes, then that every thread's frames can be resumed; the guest runs only after
 *     all of it. A refusal ends the run with status 1.
 *
 * stderr, one line per event:
 *   DIRECTSTATE_SAVED frame=<f> asked=<f> bytes=<n> threads=<n> path=<file>
 *   DIRECTSTATE_REFUSED reason=<name> frame=<f> detail=<why>        nothing is written
 *   DIRECTSTATE_LOADED frame=<f> bytes=<n> threads=<n>
 *   DIRECTSTATE_LOAD_REFUSED reason=<name> detail=<why>             exit 1
 *
 * A state holds game memory: it stays in the user's private folder, like saves (AGENTS.md
 * section 5).
 */
#ifndef STATE_DIRECT_H
#define STATE_DIRECT_H

#include "recomp.h"

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- one walk per subsystem ----------------------------------------------------------------
 *
 * A subsystem states its fields once, in a walk that saves and loads alike, so the two directions
 * cannot differ. The bytes are the host's own representation: a file is bound to the executable
 * that wrote it (nkstate.h), so the layout is the same on both sides. A pointer is never walked.
 * Inline, so a file with a walk needs no other translation unit. */
typedef struct SrStateIo {
    int loading;
    int failed;            /* sticky: nothing is read or written after it */
    char why[160];
    const uint8_t *in;     /* loading: the segment's payload */
    size_t in_len, in_pos;
    uint8_t *out;          /* saving: malloc'd; the caller frees it */
    size_t out_len, out_cap;
    int no_memory;         /* it failed for want of memory */
} SrStateIo;

static inline void sr_state_fail(SrStateIo *io, const char *format, ...) {
    if (io->failed) return;
    io->failed = 1;
    va_list args;
    va_start(args, format);
    vsnprintf(io->why, sizeof io->why, format, args);
    va_end(args);
}

static inline void sr_state_bytes(SrStateIo *io, void *bytes, size_t len) {
    if (io->failed || len == 0u) return;
    if (io->loading) {
        if (len > io->in_len - io->in_pos) {
            sr_state_fail(io, "the segment ends early");
            return;
        }
        memcpy(bytes, io->in + io->in_pos, len);
        io->in_pos += len;
        return;
    }
    if (len > io->out_cap - io->out_len) {
        size_t cap = io->out_cap ? io->out_cap : 1024u;
        while (cap - io->out_len < len) {
            if (cap > SIZE_MAX / 2u) { cap = 0u; break; }
            cap *= 2u;
        }
        uint8_t *grown = cap ? (uint8_t *)realloc(io->out, cap) : NULL;
        if (!grown) {
            io->no_memory = 1;
            sr_state_fail(io, "out of memory for %zu bytes", len);
            return;
        }
        io->out = grown;
        io->out_cap = cap;
    }
    memcpy(io->out + io->out_len, bytes, len);
    io->out_len += len;
}

/* One field, by name: a scalar, an array or a structure without pointers. */
#define SR_STATE_FIELD(io, field) sr_state_bytes((io), &(field), sizeof(field))

/* ---- the scheduler (sched.c) --------------------------------------------------------------- */

/* The blocks whose continuation is data: after the wait nothing is left but an answer. */
typedef enum SrParkWait {
    SR_PARK_NONE = 0,
    SR_PARK_VBLANK,   /* sched_wait_vblank_start, sched_wait_vblank */
    SR_PARK_DELAY,    /* sched_delay_thread_current */
    SR_PARK_DELAY_CB, /* the delays that serve callbacks: hle_delay_cb_restored */
    SR_PARK_SLEEP,    /* sched_thread_sleep */
    SR_PARK_SLEEP_CB, /* sched_thread_sleep_cb: its loop goes on */
    SR_PARK_ANSWER,   /* sched_preempt_answer: a stronger thread runs, then this answer */
    SR_PARK_SEMA,     /* sceKernelWaitSema[CB]: hle_sema_wait_restored */
    SR_PARK_JOIN,     /* sceKernelWaitThreadEnd[CB]: hle_thread_end_wait_restored */
    SR_PARK_EVF,      /* sceKernelWaitEventFlag[CB]: hle_event_flag_wait_restored */
    SR_PARK_PIPE,     /* sceKernelSendMsgPipe[CB], sceKernelReceiveMsgPipe[CB]: hle_msg_pipe_restored */
    SR_PARK_FPL,      /* sceKernelAllocateFpl[CB]: hle_fpl_wait_restored */
    SR_PARK_VPL,      /* sceKernelAllocateVpl[CB]: hle_vpl_wait_restored */
    SR_PARK_VPL_GRANTED, /* that call's memory went to others, who run; words[1] is its wait record */
    SR_PARK_VOLATILE, /* sceKernelVolatileMemLock: hle_volatile_wait_restored */
    SR_PARK_MBX,      /* sceKernelReceiveMbx[CB]: hle_mbx_wait_restored */
    SR_PARK_MUTEX,    /* sceKernelLockMutex[CB]: hle_mutex_wait_restored */
    SR_PARK_LWMUTEX,  /* sceKernelLockLwMutex[CB]; words[1] is its id: hle_lwmutex_wait_restored */
    SR_PARK_IO_READ,  /* sceIoRead, the drive's time; words: the answer, when it began: hle_io_read_restored */
    SR_PARK_UMD,      /* sceUmdWaitDriveStat[WithTimer]: hle_umd_wait_restored */
    SR_PARK_UMD_CB,   /* sceUmdWaitDriveStatCB: hle_umd_wait_cb_restored */
    SR_PARK_UMD_ACTIVATE, /* sceUmdActivate, the drive's start: hle_umd_activate_restored */
    SR_PARK_ATRAC,    /* sceAtracDecodeData, the time a decode takes: hle_atrac_decode_restored */
    SR_PARK_SOUND,    /* a blocking sound output: hle_sound_wait_restored */
    SR_PARK_TLSPL,    /* sceKernelGetTlsAddr: hle_tlspl_wait_restored */
} SrParkWait;

typedef struct SrStateThreadRef {
    uint32_t uid;
    CpuState *cpu;     /* its registers while it is switched out */
    int has_frames;    /* it has started and not ended: a load needs its resume frames */
    int in_import;     /* it waits inside import `nid`, in block `wait` (SrParkWait) */
    uint32_t nid;
    SrParkWait wait;
} SrStateThreadRef;

/* Called at the top of each pass of sched_run's loop, where no guest thread runs. NULL: nothing. */
extern void (*sr_sched_state_point)(void);
/* 1 while a request waits for its point: sr_yield then goes to the scheduler's loop even when no other
 * thread could run, as for a pause. */
extern int (*sr_sched_state_due)(void);
/* Called by sr_run_end, which leaves without exit handlers. */
extern void (*sr_run_end_note)(void);
/* Called once by sched_run before it makes the entry thread. 1: it put a saved run's threads and
 * scheduler back, and no entry thread is made. NULL or 0: the program starts from its entry. */
extern int (*sr_sched_state_restore)(void);

/* 1 when nothing the scheduler's walk leaves out is live; otherwise 0 and its name in `why`. */
int sched_state_quiet(char *why, size_t cap);
void sched_state_walk(SrStateIo *io);
/* The threads that exist, in table order; the count. `out` holds SR_STATE_MAX_THREADS. */
#define SR_STATE_MAX_THREADS 128u
uint32_t sched_state_threads(SrStateThreadRef *out);
/* Where a thread that has started and not ended is switched out. */
typedef struct SrStateThreadPark {
    const SrAotReturnBoundaryStack *stack; /* its call records, or NULL with `pending` */
    int in_import;                         /* it waits inside import `nid`, in block `wait` */
    uint32_t nid;
    SrParkWait wait;
    const SrResumeFrame *pending;          /* a load gave it these and it has not run since */
    uint32_t pending_count;
} SrStateThreadPark;
/* SR_RESUME_OK for a thread inside an import or parked by sr_yield's own switch
 * (sched_resume_switched_out); otherwise the refusal and why. */
SrResumeStatus sched_state_park(uint32_t uid, SrStateThreadPark *out, const char **why_out);
/* After a load: the frames a thread goes on from, checked by the caller, and a host stack for it.
 * 0 when the thread takes none or no stack can be made. */
int sched_state_attach(uint32_t uid, const SrResumeFrame *frames, uint32_t count);
/* Runs a thread from the frames sched_state_attach gave it, on its own host stack; returns when the
 * thread's entry returns. Set before the first attach. */
extern void (*sr_sched_resume_thread)(CpuState *s, uint32_t uid, const SrResumeFrame *frames, uint32_t count);
/* The current thread's data-only wait has ended: what sched_wait_* or sched_delay_* would return
 * to the import's handler, whose result it is. */
uint32_t sched_finish_parked_wait(void);
/* A handler whose own code goes on after its next block says so here, before it blocks, with the
 * locals it needs again: the block is `kind`'s. They are kept with the thread until it blocks and
 * comes back. The import's arguments are not among them: the thread's registers still hold them. */
#define SR_PARK_WORDS 3u
void sched_park_next_block(SrParkWait kind, uint64_t word0, uint64_t word1);
/* A third word for the block just named, 0 without this call. */
void sched_park_next_third(uint64_t word2);
/* The current thread, restored in such a block: its words, and the rest of the block. Returns what
 * the block returns: 1 when a timed one (`timed`) ran out. */
int sched_finish_parked_block(int timed, uint64_t words[SR_PARK_WORDS]);
/* The same for sched_wait_block: `*handle` is the wait record the thread was blocked in. */
int sched_finish_parked_wait_block(int timed, uint64_t words[SR_PARK_WORDS], SrWaitHandle *handle);
/* The same for a delay: 1 with `*released` when sceKernelReleaseWaitThread ended it. */
int sched_finish_parked_delay(uint64_t *word0, uint32_t *released);
/* What the current thread, restored, waits in, and its words. */
SrParkWait sched_parked_wait(void);
void sched_parked_words(uint64_t words[SR_PARK_WORDS]);
/* sched_preempt as a handler's last act: `answer` is all that is left of the import after it. */
uint32_t sched_preempt_answer(uint32_t answer);
/* The same where the handler goes on: `kind` and its words, as sched_park_next_block. */
void sched_preempt_parked(SrParkWait kind, uint64_t word0, uint64_t word1);
/* sched_delay_current as `kind`'s block. */
void sched_delay_parked(uint64_t usec, SrParkWait kind, uint64_t word0, uint64_t word1);
/* The object policies (SrWaitDetach) whose tables a segment holds, NULL at the end: a wait record with
 * another is refused, and one is saved as its place here. Set before the first save or load. */
extern const SrWaitDetach *sr_sched_state_detach;

/* ---- the other subsystems ------------------------------------------------------------------- */

/* hle.c: object identifiers and the user partition. */
void hle_kernel_state_walk(SrStateIo *io);
/* hle.c: set the HLE up now, not at the first import; an import's name, or NULL. */
void sr_hle_init(void);
const char *hle_import_name(uint32_t nid);
/* hle.c: called with each import's NID before its handler runs. NULL: nothing. */
extern void (*sr_import_note)(uint32_t nid);
/* hle.c: finish an import whose handler's frame a load did not rebuild (sr_resume_import). */
void sr_hle_import_finish_restored(CpuState *s, uint32_t nid, uint32_t result);

/* hle_kernel_sync.c: the table semaphores, event flags and lightweight mutexes share, and the
 * semaphores' waiters. The rest of sceKernelWaitSema[CB] for a thread restored inside it. */
void hle_sync_state_walk(SrStateIo *io);
uint32_t hle_sema_wait_restored(CpuState *s, int is_cb);
uint32_t hle_event_flag_wait_restored(CpuState *s, int is_cb);
uint32_t hle_msg_pipe_restored(CpuState *s, int is_send, int is_cb);
int hle_msg_pipe_detach(SrWaitHandle invocation, uint32_t object);
/* hle_kernel_thread.c: the rest of sceKernelDelayThreadCB and sceKernelDelaySysClockThreadCB. */
uint32_t hle_delay_cb_restored(void);
/* `count` items of a host array for a walk: saved, or put into a new array with room for `room`. */
void *hle_state_array(SrStateIo *io, void *items, uint64_t count, uint64_t room, size_t item_size);
uint32_t hle_mbx_wait_restored(CpuState *s, int is_cb);
uint32_t hle_mutex_wait_restored(CpuState *s, int is_cb);
uint32_t hle_lwmutex_wait_restored(CpuState *s, int is_cb);
int hle_mutex_detach(SrWaitHandle invocation, uint32_t uid);
/* hle_kernel_memory.c: the pools, the memory blocks and the volatile region's lock, and their waits. */
void hle_pool_state_walk(SrStateIo *io);
uint32_t hle_fpl_wait_restored(CpuState *s, int is_cb);
uint32_t hle_vpl_wait_restored(CpuState *s, int is_cb);
uint32_t hle_volatile_wait_restored(void);
int hle_vpl_detach(SrWaitHandle invocation, uint32_t uid);
int hle_volatile_detach(SrWaitHandle invocation, uint32_t object);
int hle_tlspl_detach(SrWaitHandle invocation, uint32_t uid);
uint32_t hle_tlspl_wait_restored(CpuState *s);
/* hle_io.c: the descriptors of disc files with their requests, the working directories, the assigned
 * names and the Memory Stick callbacks. A state waits while a host file, a directory listing or a disc
 * read of the host's worker is open: those have no guest state to hold. */
void hle_io_state_walk(SrStateIo *io);
int hle_io_state_quiet(char *why, size_t cap);
uint32_t hle_io_read_restored(void);
/* hle_umd.c: the drive's state and its callback. */
void hle_umd_state_walk(SrStateIo *io);
uint32_t hle_umd_wait_restored(CpuState *s, int with_timer);
uint32_t hle_umd_wait_cb_restored(CpuState *s);
uint32_t hle_umd_activate_restored(void);
/* hle_kernel_module.c: the loaded modules, where their translations are bound, their exports and imports;
 * hle.c: the imports a failed start unlinked again, in the same segment. possible: 0 once a module has had two
 * images at once (#3974), for the segment holds one image of each translation. */
int hle_module_state_possible(char *why, size_t cap);
void hle_module_state_walk(SrStateIo *io);
void hle_unlinked_imports_state_walk(SrStateIo *io);
/* hle_font.c: font libraries and open fonts, the game's own with their bytes. */
void hle_font_state_walk(SrStateIo *io);
/* hle_utility.c: the save data, message, network and other dialogs but for the keyboard. 0 while one waits for
 * a person's answer in the window. */
int hle_dialog_state_quiet(char *why, size_t cap);
void hle_dialog_state_walk(SrStateIo *io);
/* hle.c: the program's handles of the system registry. 0 while the program has changed the registry. */
int hle_registry_state_possible(char *why, size_t cap);
void hle_registry_state_walk(SrStateIo *io);
/* hle_utility.c: which system modules the program has loaded. */
void hle_utility_module_state_walk(SrStateIo *io);
/* hle.c: the VTimers. hle_kernel_interrupt.c: the VBLANK handlers. */
void hle_vtimer_state_walk(SrStateIo *io);
void hle_interrupt_state_walk(SrStateIo *io);
/* hle.c: the calendar. hle_power.c: the clocks asked for, the callbacks, the locks. */
void hle_rtc_state_walk(SrStateIo *io);
void hle_power_state_walk(SrStateIo *io);
/* hle_audio_codec.c: the ATRAC tracks with their stream windows and their decoders' history. */
void hle_atrac_state_walk(SrStateIo *io);
uint32_t hle_atrac_decode_restored(void);
/* hle_audio.c: the sound channels and the guest's mixer (SAS); possible: 0 and the name of what is on
 * that no segment holds. And the rest of a blocking output. */
void hle_sound_state_walk(SrStateIo *io);
int hle_sound_state_possible(char *why, size_t cap);
uint32_t hle_sound_wait_restored(void);
/* The callbacks a program made and the one it named for its exit. sched_state_quiet refuses a running one. */
void hle_callback_state_walk(SrStateIo *io);
/* hle.c: the rest of sceKernelWaitThreadEnd[CB] for a thread restored inside its block. */
uint32_t hle_thread_end_wait_restored(CpuState *s, int is_cb);

/* hle_input.c and hle_route.c: the pad's sample ring and the scripted-input player. */
int hle_ctrl_state_quiet(char *why, size_t cap);
void hle_ctrl_state_walk(SrStateIo *io);
void hle_route_pulse_state_walk(SrStateIo *io);

/* hle_display.c: the scanout, its pending latch and VCOUNT. */
void hle_display_state_walk(SrStateIo *io);
/* Show the restored scanout, which the saved run had already shown. */
void hle_display_state_present(void);

/* hle_ge.c and hle_route.c: the list queue and the callbacks. Quiet with no list in flight. */
const char *hle_ge_worker_mode(void);
int hle_ge_state_quiet(char *why, size_t cap);
void hle_ge_state_walk(SrStateIo *io);
int hle_ge_finish_state_quiet(void);

/* ge.c: registers, matrices, palette memory, the immediate-mode window and the depth surface of
 * the software renderer. Quiet while no GPU renderer and no enhancement owns any of it. */
int ge_state_quiet(char *why, size_t cap);
void ge_state_walk(SrStateIo *io);

/* ---- the mode ------------------------------------------------------------------------------- */

/* driver.c, before the guest starts: read the switch and hook the scheduler; a run without the
 * scheduler that asks for a direct state ends here. Nothing without the switch. */
void sr_direct_state_install(int scheduled);

#endif /* STATE_DIRECT_H */
