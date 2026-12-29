// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

#ifndef NAKAGAWA_FLIGHT_RECORDER_H
#define NAKAGAWA_FLIGHT_RECORDER_H

#include <stdint.h>

#include "debug.h" /* the store instruments' armed word, which arming SR_WATCH notes */

#ifdef __cplusplus
extern "C" {
#endif

enum {
    SR_FLIGHT_CLASS_HLE = 1u << 0,
    SR_FLIGHT_CLASS_UNSUPPORTED = 1u << 1,
    SR_FLIGHT_CLASS_SCHED = 1u << 2,
    SR_FLIGHT_CLASS_PRX = 1u << 3,
    SR_FLIGHT_CLASS_FAULT = 1u << 4,
    SR_FLIGHT_CLASS_FATAL = 1u << 5,
    SR_FLIGHT_CLASS_MEDIA = 1u << 6,
    SR_FLIGHT_CLASS_GE = 1u << 7,
    SR_FLIGHT_CLASS_PRESENT = 1u << 8,
    /* Value-changing guest stores inside the SR_WATCH range (schema 7). */
    SR_FLIGHT_CLASS_WATCH = 1u << 9,
    /* The life of each import as separate records (schema 8, #5330; see SrServiceCall). */
    SR_FLIGHT_CLASS_SERVICE = 1u << 10,
    SR_FLIGHT_CLASS_ALL = (1u << 11) - 1u,
    SR_FLIGHT_MAX_EVENTS = 4096u,
    SR_FLIGHT_MAX_THREADS = 128u,
    /* The watch class keeps a byte shadow of the watched range to tell a change from a
     * rewrite of the same value, so it accepts an SR_WATCH range of at most this length. */
    SR_FLIGHT_WATCH_SHADOW_MAX = 64u,
    SR_FLIGHT_SCHEMA_VERSION = 7u,
    /* A bundle with the service class on. Every other bundle keeps the version above and its
     * bytes, so an older bundle stays comparable with a new one. */
    SR_FLIGHT_SCHEMA_VERSION_SERVICE = 8u,
    /* SR_FLIGHT_SERVICE names at most this many NIDs. */
    SR_FLIGHT_SERVICE_NIDS_MAX = 16u
};

/* ---- Service records (schema 8, #5330) ----
 * The hle class keeps one record for an import and fills in its return value there, so it cannot
 * say what happened in between. The service class records the import's entry, each wait its
 * thread enters inside it, the end of each wait and the return as records of their own, in the
 * order they happened. A return with no wait before it is a call that answered at once. A call
 * whose thread exits or is terminated inside it never returns: it ends with a record of that.
 *
 * Every record of one import carries the same call number, NID and caller: the thread that made
 * the call, taken once at the entry. A callback that runs inside the call, or another thread
 * that runs while it waits, has calls of its own and never relabels it. SR_FLIGHT_SERVICE
 * limits the class to the NIDs it names; a wait inside an import it leaves out belongs to no
 * call, not to the one around it.
 *
 * The records are numbers only: no argument register and nothing from guest memory. */
typedef struct SrServiceCall {
    uint32_t id;     /* 1, 2, ... in call order; 0: no recorded import */
    uint32_t uid;    /* the calling thread */
    uint32_t nid;
    /* The call around this one, set also when this one is not recorded; NULL outside any. It is
     * in the frame of the import that made this call, so it is valid only inside that import. */
    const struct SrServiceCall *outer;
} SrServiceCall;
/* How a wait inside an import ended (bits 30-31 of the wait-end record). */
enum {
    SR_FLIGHT_SERVICE_RESUMED = 0u,    /* none of the below: a callback was due, for example */
    SR_FLIGHT_SERVICE_SIGNALLED = 1u,  /* another thread or handler ended it */
    SR_FLIGHT_SERVICE_DEADLINE = 2u,   /* its own time ran out */
    SR_FLIGHT_SERVICE_OUTCOME_SHIFT = 30u,
    SR_FLIGHT_SERVICE_WAITED_MAX = (1u << 30) - 1u  /* waited microseconds stop here (17.9 min) */
};

/* ---- Trigger modes (schema 7) ----
 * SR_FLIGHT_TRIGGER selects at most one mode; with it unset the mode is none and the recorder
 * behaves exactly as before. A mode matches a RECORDED event, so it only sees events of the
 * enabled classes, and it never matches an event a terminal path (fatal, fault, hang, an NID
 * with no handler) records: those keep their own trigger. Checking a mode is arithmetic on
 * the event being recorded; it never sleeps, yields, takes a lock or reads guest memory.
 *
 *   pc:ADDR                    the first event whose guest pc operand is ADDR (an HLE import
 *                              call site, a named refusal, a GE list dequeue call site, a NaN
 *                              origin or a watch change)
 *   ge-draw:N                  the Nth GE draw event (class ge, kind 25)
 *   watch                      the first watch-change event (needs the watch class)
 *   checkpoint:KIND:N:AFTER    the Nth event of KIND, followed by AFTER more events; AFTER is
 *                              below the ring limit, so the ring keeps limit-1-AFTER events
 *                              before the checkpoint
 *
 * When a mode matches, the terminal becomes "trigger" (kind: the matched event's kind, arg0:
 * the mode's argument, sequence: the matched event). The record freezes at the match, or after
 * the AFTER window of a checkpoint, and the bundle is written then; the run keeps going. */
enum {
    SR_FLIGHT_TRIGGER_NONE = 0u,
    SR_FLIGHT_TRIGGER_PC = 1u,
    SR_FLIGHT_TRIGGER_GE_DRAW = 2u,
    SR_FLIGHT_TRIGGER_WATCH = 3u,
    SR_FLIGHT_TRIGGER_CHECKPOINT = 4u
};

/* ---- Terminal thread snapshot (schema 6) ----
 * Every bundle carries one entry per guest thread that exists when it is written, so a
 * thread that blocked long before the retained event window still shows what it waits on.
 * The scheduler owns the thread table; it registers a source once at init and the recorder
 * calls it while writing a bundle. The recorder never links against the scheduler: with no
 * source registered the bundle writes an empty "threads" array. Every field is a scalar the
 * scheduler holds; nothing is read from guest memory. */
enum {
    SR_FLIGHT_THREAD_DORMANT = 0u,
    SR_FLIGHT_THREAD_READY = 1u,
    SR_FLIGHT_THREAD_RUNNING = 2u,
    SR_FLIGHT_THREAD_WAIT_DELAY = 3u,
    SR_FLIGHT_THREAD_WAIT_OBJECT = 4u
};

/* Why a waiting thread is parked, in the classification sched_dump_threads() prints. */
enum {
    SR_FLIGHT_WHY_NONE = 0u,
    SR_FLIGHT_WHY_SLEEP = 1u,
    SR_FLIGHT_WHY_DELAY = 2u,
    SR_FLIGHT_WHY_VBLANK = 3u,
    SR_FLIGHT_WHY_CTRL = 4u,
    SR_FLIGHT_WHY_THREAD_END = 5u,
    SR_FLIGHT_WHY_OBJECT = 6u
};

typedef struct {
    uint32_t uid;
    int32_t priority;        /* current priority */
    uint32_t state;          /* SR_FLIGHT_THREAD_* */
    uint32_t suspended;      /* 1 while sceKernelSuspendThread is in effect */
    uint32_t why;            /* SR_FLIGHT_WHY_* */
    uint32_t wait_type;      /* PSP waitType as ReferThreadStatus reports it; 0 when not waiting */
    uint32_t wait_object;    /* waited object; 0 when not in an object wait */
    uint32_t has_block_nid;  /* 0: the last block happened outside any import */
    uint32_t block_nid;      /* import NID the thread last blocked in */
    uint32_t pc;             /* saved pc, or the live pc of the running thread */
    uint32_t ra;             /* saved r[31], or the live one of the running thread */
    uint32_t has_waited;     /* 0: not waiting, or the wait start is unknown */
    uint64_t waited_us;      /* virtual microseconds since the current wait began */
    uint32_t has_deadline;   /* 0: no wait, or an untimed wait */
    uint64_t deadline_us;    /* virtual microseconds left before a timed wait expires */
} SrFlightThread;

/* Fills *out for the index-th existing thread and returns 1, or returns 0 when index is past
 * the last one. Indices run 0, 1, 2, ... with no gaps. */
typedef int (*SrFlightThreadSource)(uint32_t index, SrFlightThread *out);

enum {
    SR_FLIGHT_KIND_HLE_IMPORT = 1u,
    SR_FLIGHT_KIND_UNSUPPORTED_NID = 2u,
    SR_FLIGHT_KIND_SCHED_PICK = 3u,
    SR_FLIGHT_KIND_SCHED_BLOCK = 4u,
    SR_FLIGHT_KIND_SCHED_WAKE = 5u,
    SR_FLIGHT_KIND_PRX_LOAD = 6u,
    SR_FLIGHT_KIND_PRX_START = 7u,
    SR_FLIGHT_KIND_PRX_STOP = 8u,
    SR_FLIGHT_KIND_PRX_UNLOAD = 9u,
    SR_FLIGHT_KIND_FAULT_EXCEPTION = 10u,
    SR_FLIGHT_KIND_FATAL_BREAK = 11u,
    SR_FLIGHT_KIND_FATAL_RAW_SYSCALL = 12u,
    SR_FLIGHT_KIND_FATAL_DISPATCH = 13u,
    SR_FLIGHT_KIND_FATAL_UNIMPLEMENTED = 14u,
    SR_FLIGHT_KIND_FATAL_CPU_FLOW = 15u,
    SR_FLIGHT_KIND_FATAL_IMPORT = 16u,
    SR_FLIGHT_KIND_FATAL_HOST = 17u,
    SR_FLIGHT_KIND_MEDIA_TEST_MILESTONE = 18u,
    /* A production media stream the demuxer refused.  arg0/arg1 are the low and high
     * halves of the source offset of the refused element; the reason itself is named in
     * the always-on stderr boundary the same code prints.  This is a project-owned
     * diagnostic label, not a PSP hardware event name. */
    SR_FLIGHT_KIND_MEDIA_STREAM_REJECTED = 19u,
    SR_FLIGHT_KIND_GE_LIST_ENQUEUE = 20u,
    SR_FLIGHT_KIND_GE_LIST_DEQUEUE = 21u,
    SR_FLIGHT_KIND_GE_LIST_SYNC = 22u,
    SR_FLIGHT_KIND_GE_DRAW_SYNC = 23u,
    SR_FLIGHT_KIND_GE_LIST_STALL_UPDATE = 24u,
    SR_FLIGHT_KIND_GE_DRAW = 25u,
    SR_FLIGHT_KIND_GE_LIST_FINISH = 26u,
    SR_FLIGHT_KIND_GE_FINISH_COMMAND = 27u,
    SR_FLIGHT_KIND_PRESENT_SET_FRAMEBUF = 28u,
    SR_FLIGHT_KIND_PRESENT_FRAME = 29u,
    /* A NaN/Inf origin reported by SR_NAN_TRAP (issue #69): a FPU or VFPU result that went
     * non-finite from all-finite operands, recorded in the fault class with no trigger, so
     * a run keeps going after it. arg0 is the guest pc; arg1 packs the domain
     * (SR_FLIGHT_NAN_DOMAIN_*, bits 0-7), the result class (SR_FLIGHT_NAN_RESULT_*, bits
     * 8-15) and the destination register (bits 16-23); arg2 is the lane, the index of the
     * first non-finite word in the reported output; arg3 is the VBLANK count. The reporter
     * applies the same SR_NAN_TRAP_LIMIT budget as its printed line. */
    SR_FLIGHT_KIND_NAN_ORIGIN = 30u,
    /* A guest store inside the SR_WATCH range that changed at least one byte (watch class,
     * schema 7). arg0 is the storing pc, arg1 the store address, arg2 packs the store width
     * (bits 0-7) and SR_FLIGHT_WATCH_KNOWN (bit 8: every watched byte it covers had a known
     * earlier value, so this is a change rather than the first write the recorder saw), and
     * arg3 is the stored value. A store that rewrites the same bytes records nothing. */
    SR_FLIGHT_KIND_WATCH_CHANGE = 31u,
    /* The service class (schema 8). In each, arg0 is the NID, arg1 the calling thread and arg2
     * the call number. arg3 is the call site's pc at the entry, the object waited on at a wait
     * (0 for a delay), the outcome and the guest microseconds waited at its end, the returned
     * value at the return, and the thread that ended the caller (the caller itself when it
     * exited, 0 for none) when its thread ended inside the call. */
    SR_FLIGHT_KIND_SERVICE_ENTRY = 32u,
    SR_FLIGHT_KIND_SERVICE_WAIT = 33u,
    SR_FLIGHT_KIND_SERVICE_WAIT_END = 34u,
    SR_FLIGHT_KIND_SERVICE_RETURN = 35u,
    SR_FLIGHT_KIND_SERVICE_THREAD_END = 36u,
    /* A movie caption started (media class, ace.h ace_captions_picture): arg0 is the cue's number in
     * the user's file, from 1, arg1 the decoded picture it starts at, arg2 the decoder's guest
     * address. Its words are never recorded. */
    SR_FLIGHT_KIND_MEDIA_CAPTION = 37u,
    /* "Mark a problem here" on the pause menu (gui.c pause_mark_write, #3404), recorded in the
     * present class: the person says the frame shown, or the sound with it, is wrong. arg0 is what
     * went wrong (SR_FLIGHT_MARK_*), arg1 the VBLANK count, arg2 the host milliseconds since the
     * run started (its low 32 bits) and arg3 the play mode (0 Authentic, 1 Enhanced, 2 Ace). The
     * game is paused, so the event changes nothing the guest sees. */
    SR_FLIGHT_KIND_PROBLEM_MARK = 38u,
    /* The graphics device was lost (present class, #5857); arg0 numbers the loss, and arg1
     * is SR_FLIGHT_GRAPHICS_*. */
    SR_FLIGHT_KIND_GRAPHICS_LOST = 39u,
    SR_FLIGHT_KIND_LAST = SR_FLIGHT_KIND_GRAPHICS_LOST
};

enum {
    SR_FLIGHT_MARK_AUDIO = 1u,
    SR_FLIGHT_MARK_VIDEO = 2u,
    SR_FLIGHT_MARK_INPUT = 3u,
    SR_FLIGHT_MARK_OTHER = 4u
};

/* arg1 of SR_FLIGHT_KIND_GRAPHICS_LOST. */
enum {
    SR_FLIGHT_GRAPHICS_LOST = 0u,
    SR_FLIGHT_GRAPHICS_RESTARTED = 1u,
    SR_FLIGHT_GRAPHICS_GIVEN_UP = 2u
};

enum { SR_FLIGHT_WATCH_KNOWN = 1u << 8 };

/* Operands of SR_FLIGHT_KIND_NAN_ORIGIN (see above). */
enum {
    SR_FLIGHT_NAN_DOMAIN_FPU = 1u,
    SR_FLIGHT_NAN_DOMAIN_VFPU = 2u,
    SR_FLIGHT_NAN_RESULT_NAN = 1u,
    SR_FLIGHT_NAN_RESULT_POS_INF = 2u,
    SR_FLIGHT_NAN_RESULT_NEG_INF = 3u
};

/* Synthetic media-selftest labels only. They describe source-owned fixture
 * milestones; they are not claims about PSP hardware event names or timing. */
enum {
    SR_FLIGHT_MEDIA_TEST_SOURCE_READY = 1u,
    SR_FLIGHT_MEDIA_TEST_PRODUCER_OPEN = 2u,
    SR_FLIGHT_MEDIA_TEST_AU_READY = 3u,
    SR_FLIGHT_MEDIA_TEST_FRAME_READY = 4u,
    SR_FLIGHT_MEDIA_TEST_EOF = 5u
};

enum {
    SR_FLIGHT_TERMINAL_RUNNING = 0u,
    SR_FLIGHT_TERMINAL_EXIT = 1u,
    SR_FLIGHT_TERMINAL_FATAL = 2u,
    SR_FLIGHT_TERMINAL_UNSUPPORTED_NID = 3u,
    SR_FLIGHT_TERMINAL_BUDGET = 4u,
    SR_FLIGHT_TERMINAL_HANG = 5u,
    SR_FLIGHT_TERMINAL_TRIGGER = 6u
};

typedef struct {
    uint32_t schema_version;
    uint64_t sequence;
    uint32_t event_class;
    uint32_t kind;
    uint32_t arg0;
    uint32_t arg1;
    uint32_t arg2;
    uint32_t arg3;
    uint32_t arguments[4];
    uint32_t has_return;
    uint32_t return_value;
} SrFlightEvent;

typedef struct {
    uint32_t enabled_classes;
    uint32_t limit;
    uint32_t retained;
    uint64_t recorded;
    uint64_t dropped;
    uint64_t trigger_count;
    uint32_t dump_count;
    uint32_t terminal_reason;
    uint32_t terminal_kind;
    uint32_t terminal_arg;
    uint64_t terminal_sequence;
    /* Named refusals: calls the guest was told were refused and kept running after. */
    uint64_t refusal_count;
    uint32_t refusal_first_nid;
    uint32_t refusal_first_pc;
    uint64_t refusal_first_sequence;
    uint32_t refusal_distinct;
    uint64_t refusal_unlisted;
    /* Trigger mode (schema 7): SR_FLIGHT_TRIGGER_*, the sequence of the event it matched
     * (0 until it matches), and the events still owed to an open checkpoint window. */
    uint32_t trigger_mode;
    uint64_t trigger_match_sequence;
    uint32_t trigger_after_remaining;
    /* Service class (schema 8): entries recorded, how many of those have not ended yet (no
     * return, and their thread still exists), and the service records the ring has overwritten. */
    uint64_t service_calls;
    uint64_t service_open;
    uint64_t service_dropped;
} SrFlightSnapshot;

/* ---- SR_TRACE_PC: an address window over the instruction trace ----
 * The full trace is one line per guest instruction, which no run of any length
 * can afford to write. SR_TRACE_PC=LO:HI keeps only the records whose guest pc
 * is inside the window and adds the ABSOLUTE value of the registers SR_TRACE_V
 * (VFPU, 0..127) and SR_TRACE_F (FPU, 0..31) name, because a window cannot
 * reconstruct a value written before it; an index outside its register file, or
 * a bound that is not a whole number, refuses the window by name. SR_TRACE_LIMIT
 * completes the stream after that many records: the gate stays armed and admits
 * no instruction, so neither this stream nor the full trace records anything
 * more. Each record is flushed as it is written, so a host crash keeps the
 * records leading into it. Every delivered vblank is marked, which places each
 * record on the frame timeline.
 *
 * This is a diagnostic stream, not the byte-comparable oracle trace: a record is
 * the canonical line the trace writer already rendered, followed by the absolute
 * values. It is owned by the diagnostic recorder because every host of the
 * runtime links that file -- the host probes the window before guest execution,
 * and the GE's vblank tick marks the frame timeline. Nothing here
 * is active unless SR_TRACE_PC names a window. The index list is one shared type
 * in both branches below, so a host that does not link the recorder still
 * compiles the trace writer against the same declaration. */
#define SR_TRACE_WINDOW_MAX_INDEX 16u
typedef struct {
    unsigned vn, fn;                      /* how many absolute indices are named */
    uint8_t v[SR_TRACE_WINDOW_MAX_INDEX]; /* VFPU indices, physical v[] order */
    uint8_t f[SR_TRACE_WINDOW_MAX_INDEX]; /* FPU indices */
} SrTraceWindowIndices;

/* Replay divergence (#2147): a position in the record that the checkpoint mode can name: the
 * newest recorded event is the occurrence-th event of its kind. after is the longest window the
 * ring holds (limit - 1). One declaration serves both branches below, so a host that does not
 * link the recorder gets the same layout as replay_checkpoint.c. */
typedef struct {
    uint32_t kind;
    uint32_t occurrence;
    uint32_t after;
    uint64_t sequence;
} SrFlightMark;

enum {
    SR_FLIGHT_DIVERGENCE_OFF = 0,   /* SR_FLIGHT is unset: there is no record */
    SR_FLIGHT_DIVERGENCE_FROZE = 1, /* armed at the newest event and frozen there; *at names it */
    SR_FLIGHT_DIVERGENCE_MODE = 2,  /* an SR_FLIGHT_TRIGGER mode is armed and stays in charge */
    SR_FLIGHT_DIVERGENCE_NONE = 3   /* the record had stopped or held no event: nothing armed */
};

/* One SR_WATCH hit (#2809): the store and the context it ran in. The store helpers in
 * recomp.h fill it. ra and sp are r[31] and r[29] of the scheduler's current register file
 * (the running thread's CpuState) at the store; has_cpu is 0 when no register file is current,
 * and ra and sp are then 0 and reported as "none". thread is the running thread's uid as the
 * registered thread source names it (sr_watch_set_thread_source), 0 when none is current or no
 * source is registered; sr_watch_store sets it. old_value holds the bytes the store replaced, read just before it, in the
 * same little-endian layout as value. */
typedef struct {
    uint32_t pc;
    uint32_t addr;
    uint32_t value;
    uint32_t width;
    uint32_t old_value;
    uint32_t ra;
    uint32_t sp;
    uint32_t thread;
    uint32_t has_cpu;
} SrWatchHit;
#define SR_WATCH_HIT_CONTEXT 1 /* a hit carries the context above (#2809) */

#if defined(SR_FLIGHT_RECORDER_LINKED) && !defined(SR_FLIGHT_RECORDER_STANDALONE)

void sr_trace_window_configure(void);   /* lazy env probe; host start and vblank hooks */
void sr_trace_note_frame(uint32_t frame);
int  sr_trace_window_armed(void);
int  sr_trace_window_begin_instruction(uint32_t pc);  /* 0 when outside the window */
const SrTraceWindowIndices *sr_trace_window_indices(void);
void sr_trace_window_record(uint32_t pc, const char *text);

/* ---- SR_WATCH: guest stores intersecting one address range ----
 * SR_WATCH=ADDR:LEN is probed once during runtime initialization. Store helpers
 * check the exported flag once and hand an armed store to recomp.h's cold
 * sr_watch_armed_store, so the disabled path adds only a predicted-false branch
 * and no diagnostic call. */
extern int g_sr_watch_enabled_storage;  /* read as g_sr_watch_enabled */
/* A store instrument's state (debug.h, #3978): read by a name that is not an lvalue and
 * written only by its setter, which notes SR_WATCH's armed bit. */
#define g_sr_watch_enabled ((int)g_sr_watch_enabled_storage)
static inline void sr_set_watch_enabled(int value) {
    g_sr_watch_enabled_storage = value;
    sr_store_armed_note(SR_STORE_ARMED_SR_WATCH, value != 0);
}
#define SR_WATCH_ACTIVE() (g_sr_watch_enabled)
void sr_watch_configure(void);
void sr_watch_note_vblank(uint32_t vblank);
void sr_watch_store(const SrWatchHit *hit);
/* 1 when SR_WATCH is armed and [addr, addr + width) overlaps its range. */
int sr_watch_covers(uint32_t addr, uint32_t width);
uint64_t sr_watch_match_count(void);
/* Copies the most recent reported hit to *out and returns 1, or returns 0 before the first. */
int sr_watch_last_hit(SrWatchHit *out);
/* The scheduler registers its current-thread uid query here (sched_init). */
typedef uint32_t (*SrWatchThreadSource)(void);
void sr_watch_set_thread_source(SrWatchThreadSource source);
/* Moves an armed SR_WATCH to another range (SR_DEBUG_COMMANDS, #2809). Returns 1, 0 when no
 * watch is armed, -1 when the range is empty or leaves the 32-bit address space, or -2 when the
 * SR_FLIGHT watch class records it, because a bundle names one range for all its events. The
 * watch stays where it was unless the result is 1. */
int sr_watch_repoint(uint32_t addr, uint32_t length);

void sr_flight_init(void);
/* The runtime build identity this binary was compiled with (SR_BUILD_ID, the source commit),
 * or "" for a build that forwarded none. A save state binds itself to it (replay_checkpoint.h). */
const char *sr_flight_build_id(void);
/* Marks the run as enhanced (Ace Mode, ace.h): the bundle's runtime block then carries
 * "enhancements": {"ace": "<line>"}, and tools/flight_diff.py refuses to compare it. NULL or ""
 * clears it; an authentic run never calls this, so its bundle is unchanged. */
void sr_flight_set_enhancements(const char *ace_line);
/* Marks the run as executing a timing package's rewritten game logic (sr_timing_package_activate,
 * recomp.h, #3946): the runtime block then carries "enhancements": {"timing": "<package id>"}
 * (beside "ace" and "present_upscale" when those are on too), and tools/flight_diff.py refuses to
 * compare it. The id is a validated package id, at most 64 characters of [a-z0-9._-]. NULL or ""
 * clears it. */
void sr_flight_set_timing_package(const char *package_id);
/* Marks the run's window as upscaled (SR_PRESENT_UPSCALE, gpu_sdl3vk/fsr1_pass.h, and/or
 * SR_MOVIE_UPSCALE, gpu_sdl3vk/anime4k_pass.h; the mode is up to 31 characters, e.g.
 * "fsr1+movie-anime4k"): the runtime
 * block then carries "enhancements": {"present_upscale": "<mode>"} (beside "ace" when Ace Mode is
 * on too), and tools/flight_diff.py refuses to compare it. NULL or "" clears it. */
void sr_flight_set_present_upscale(const char *mode);
/* Stamps every later bundle once a cheat has applied during this run. */
void sr_flight_note_cheats_applied(void);
#ifdef NK_PORT_API
void sr_flight_note_port_menu(void);
#endif
int sr_flight_class_enabled(uint32_t event_class);
/* The armed classes, 0 while the recorder is disarmed. Only flight_recorder.c writes it. */
extern uint32_t g_sr_flight_classes;
/* The guard of a call site too hot for a call that a disarmed recorder would only refuse
 * (#5331): one load and one test. It is read where the call stands, so a class armed or
 * disarmed inside a handler counts from the next call on, as the recorder's own test does. */
static inline int sr_flight_armed(void) { return __builtin_expect(g_sr_flight_classes != 0u, 0); }
void sr_flight_record(uint32_t event_class, uint32_t kind, uint32_t arg0, uint32_t arg1,
                      uint32_t arg2, uint32_t arg3);
uint64_t sr_flight_hle_import(uint32_t nid, uint32_t uid, uint32_t object_uid, uint32_t pc,
                              uint32_t ra);
void sr_flight_hle_arguments(uint64_t sequence, uint32_t arg0, uint32_t arg1, uint32_t arg2,
                             uint32_t arg3);
void sr_flight_hle_return(uint64_t sequence, uint32_t return_value);
/* The service records of one import (see SrServiceCall). enter returns the call, or one with id 0
 * when it is not recorded; the others do nothing for such a call. */
SrServiceCall sr_flight_service_enter(uint32_t nid, uint32_t uid, uint32_t pc);
void sr_flight_service_wait(const SrServiceCall *call, uint32_t object);
void sr_flight_service_wait_end(const SrServiceCall *call, uint32_t outcome, uint64_t waited_us);
void sr_flight_service_return(const SrServiceCall *call, uint32_t return_value);
/* The calling thread ended: `call` and every recorded call around it end here, innermost first. */
void sr_flight_service_thread_end(const SrServiceCall *call, uint32_t ended_by);
void sr_flight_unsupported(uint32_t nid, uint32_t error, uint32_t uid, uint32_t pc);
void sr_flight_unsupported_fatal(uint32_t nid, uint32_t uid, uint32_t pc);
void sr_flight_prx_load(uint32_t base, uint32_t result, uint32_t entry, uint32_t imports,
                        uint32_t exports);
void sr_flight_fatal(uint32_t kind, uint32_t pc, uint32_t detail, uint32_t aux);
void sr_flight_exit(uint32_t status);
void sr_flight_budget(uint32_t vblank);
void sr_flight_hang(uint32_t vblanks_without_frame, uint32_t limit);
void sr_flight_fault(uint32_t kind, uint32_t pc, uint32_t detail, uint32_t aux);
/* Host crash-filter entry: names SR_FLIGHT_KIND_FAULT_EXCEPTION with the host
 * exception code as detail and the guest fault address (or 0 when the fault
 * is outside guest memory) as aux, so the first host fault dumps a bounded
 * bundle whose fatal terminal carries the fault. Recording stays opt-in. */
void sr_flight_host_fault(uint32_t guest_pc, uint32_t exception_code, uint32_t guest_fault_addr);
/* SR_NAN_TRAP origin (SR_FLIGHT_KIND_NAN_ORIGIN, issue #320). Packs domain, result and dst
 * into arg1 as documented at the kind. It never triggers: a NaN origin neither freezes the
 * record nor ends the run, so the trap stays a diagnostic. */
void sr_flight_nan_origin(uint32_t guest_pc, uint32_t domain, uint32_t dst, uint32_t result,
                          uint32_t lane, uint32_t vbl);
void sr_flight_snapshot(SrFlightSnapshot *out);
int sr_flight_event_count(void);
int sr_flight_event_at(uint32_t index, SrFlightEvent *out);
/* Registers the thread table every later bundle snapshots (NULL clears it). */
void sr_flight_set_thread_source(SrFlightThreadSource source);

/* ---- Replay divergence (#2147) ----
 * SrFlightMark and the SR_FLIGHT_DIVERGENCE_* results are declared once, above the linkage
 * branches. */

/* The newest recorded event as a mark. Returns 1, or 0 when the recorder is off, has recorded
 * nothing, has stopped recording (a terminal, or a mode that froze), or the count is past
 * 32 bits. Reading it changes nothing. */
int sr_flight_mark(SrFlightMark *out);

/* A replay reached its first divergent checkpoint (replay_checkpoint.c). With no mode armed,
 * this arms the checkpoint mode at the newest recorded event, as SR_FLIGHT_TRIGGER=
 * checkpoint:KIND:N:0 would have from the start, and that event matches it at once: the record
 * freezes with terminal "trigger" and the bundle is written, holding the events just before
 * the divergent checkpoint. Its events, policy and terminal are those a run armed with that
 * spec from the start records; the thread table and the refusal counts are read when the
 * bundle is written, here as the replay stops at the mismatch rather than at the event. An
 * armed mode is never replaced. */
int sr_flight_replay_divergence(SrFlightMark *at);

#if defined(SR_HLE_THREAD_SELFTEST) || defined(SR_SCHED_LIVENESS_TEST)
void sr_flight_test_reset(uint32_t enabled_classes, uint32_t limit);
void sr_flight_test_disable(void);
/* Arms one SR_FLIGHT_TRIGGER spec through the production parser after a test reset; returns 1
 * when it is accepted. A refused spec disables the recorder, as it does at startup. */
int sr_flight_test_trigger(const char *spec);
/* The same for one SR_FLIGHT_SERVICE list. */
int sr_flight_test_service_filter(const char *spec);
#endif
#ifdef SR_HLE_THREAD_SELFTEST
/* How often sr_flight_hle_import was entered, armed or not. */
uint64_t sr_flight_test_import_calls(void);
#endif

#define SR_FLIGHT_RECORD_CLASS(event_class, kind, arg0, arg1, arg2, arg3)                         \
    do {                                                                                          \
        if (sr_flight_class_enabled((event_class))) {                                            \
            sr_flight_record((event_class), (kind), (arg0), (arg1), (arg2), (arg3));             \
        }                                                                                         \
    } while (0)

#else

/* Not linked: the window stays disarmed and inert, so a host without the
 * recorder behaves exactly as it did before the probe existed. */
static inline void sr_trace_window_configure(void) {}
static inline void sr_trace_note_frame(uint32_t frame) { (void)frame; }
static inline int sr_trace_window_armed(void) { return 0; }
static inline int sr_trace_window_begin_instruction(uint32_t pc) { (void)pc; return 0; }
static inline const SrTraceWindowIndices *sr_trace_window_indices(void) { return 0; }
static inline void sr_trace_window_record(uint32_t pc, const char *text) {
    (void)pc; (void)text;
}
#define SR_WATCH_ACTIVE() 0
static inline void sr_watch_configure(void) {}
static inline void sr_watch_note_vblank(uint32_t vblank) { (void)vblank; }
static inline void sr_watch_store(const SrWatchHit *hit) { (void)hit; }
static inline int sr_watch_covers(uint32_t addr, uint32_t width) {
    (void)addr; (void)width;
    return 0;
}
static inline uint64_t sr_watch_match_count(void) { return 0u; }
static inline int sr_watch_repoint(uint32_t addr, uint32_t length) {
    (void)addr; (void)length;
    return 0;
}
static inline int sr_watch_last_hit(SrWatchHit *out) { (void)out; return 0; }
typedef uint32_t (*SrWatchThreadSource)(void);
static inline void sr_watch_set_thread_source(SrWatchThreadSource source) { (void)source; }

static inline void sr_flight_init(void) {}
static inline const char *sr_flight_build_id(void) { return ""; }
static inline void sr_flight_set_enhancements(const char *ace_line) { (void)ace_line; }
static inline void sr_flight_set_timing_package(const char *package_id) { (void)package_id; }
static inline void sr_flight_set_present_upscale(const char *mode) { (void)mode; }
static inline void sr_flight_note_cheats_applied(void) {}
static inline int sr_flight_class_enabled(uint32_t event_class) {
    (void)event_class;
    return 0;
}
static inline int sr_flight_armed(void) { return 0; }
static inline void sr_flight_record(uint32_t event_class, uint32_t kind, uint32_t arg0, uint32_t arg1,
                                    uint32_t arg2, uint32_t arg3) {
    (void)event_class;
    (void)kind;
    (void)arg0;
    (void)arg1;
    (void)arg2;
    (void)arg3;
}
static inline uint64_t sr_flight_hle_import(uint32_t nid, uint32_t uid, uint32_t object_uid,
                                            uint32_t pc, uint32_t ra) {
    (void)nid;
    (void)uid;
    (void)object_uid;
    (void)pc;
    (void)ra;
    return 0u;
}
static inline void sr_flight_hle_arguments(uint64_t sequence, uint32_t arg0, uint32_t arg1,
                                           uint32_t arg2, uint32_t arg3) {
    (void)sequence;
    (void)arg0;
    (void)arg1;
    (void)arg2;
    (void)arg3;
}
static inline void sr_flight_hle_return(uint64_t sequence, uint32_t return_value) {
    (void)sequence;
    (void)return_value;
}
static inline SrServiceCall sr_flight_service_enter(uint32_t nid, uint32_t uid, uint32_t pc) {
    (void)nid;
    (void)uid;
    (void)pc;
    return (SrServiceCall){0u, 0u, 0u, NULL};
}
static inline void sr_flight_service_wait(const SrServiceCall *call, uint32_t object) {
    (void)call;
    (void)object;
}
static inline void sr_flight_service_wait_end(const SrServiceCall *call, uint32_t outcome,
                                              uint64_t waited_us) {
    (void)call;
    (void)outcome;
    (void)waited_us;
}
static inline void sr_flight_service_return(const SrServiceCall *call, uint32_t return_value) {
    (void)call;
    (void)return_value;
}
static inline void sr_flight_service_thread_end(const SrServiceCall *call, uint32_t ended_by) {
    (void)call;
    (void)ended_by;
}
static inline void sr_flight_unsupported(uint32_t nid, uint32_t error, uint32_t uid, uint32_t pc) {
    (void)nid;
    (void)error;
    (void)uid;
    (void)pc;
}
static inline void sr_flight_unsupported_fatal(uint32_t nid, uint32_t uid, uint32_t pc) {
    (void)nid;
    (void)uid;
    (void)pc;
}
static inline void sr_flight_prx_load(uint32_t base, uint32_t result, uint32_t entry, uint32_t imports,
                                     uint32_t exports) {
    (void)base;
    (void)result;
    (void)entry;
    (void)imports;
    (void)exports;
}
static inline void sr_flight_fatal(uint32_t kind, uint32_t pc, uint32_t detail, uint32_t aux) {
    (void)kind;
    (void)pc;
    (void)detail;
    (void)aux;
}
static inline void sr_flight_exit(uint32_t status) {
    (void)status;
}
static inline void sr_flight_budget(uint32_t vblank) {
    (void)vblank;
}
static inline void sr_flight_hang(uint32_t vblanks_without_frame, uint32_t limit) {
    (void)vblanks_without_frame;
    (void)limit;
}
static inline void sr_flight_fault(uint32_t kind, uint32_t pc, uint32_t detail, uint32_t aux) {
    (void)kind;
    (void)pc;
    (void)detail;
    (void)aux;
}
static inline void sr_flight_host_fault(uint32_t guest_pc, uint32_t exception_code,
                                        uint32_t guest_fault_addr) {
    (void)guest_pc;
    (void)exception_code;
    (void)guest_fault_addr;
}
static inline void sr_flight_nan_origin(uint32_t guest_pc, uint32_t domain, uint32_t dst,
                                        uint32_t result, uint32_t lane, uint32_t vbl) {
    (void)guest_pc;
    (void)domain;
    (void)dst;
    (void)result;
    (void)lane;
    (void)vbl;
}
static inline void sr_flight_snapshot(SrFlightSnapshot *out) {
    if (out) *out = (SrFlightSnapshot){0};
}
static inline int sr_flight_event_count(void) { return 0; }
static inline int sr_flight_event_at(uint32_t index, SrFlightEvent *out) {
    (void)index;
    (void)out;
    return 0;
}
static inline void sr_flight_set_thread_source(SrFlightThreadSource source) {
    (void)source;
}
static inline int sr_flight_mark(SrFlightMark *out) {
    (void)out;
    return 0;
}
static inline int sr_flight_replay_divergence(SrFlightMark *at) {
    (void)at;
    return SR_FLIGHT_DIVERGENCE_OFF;
}
#if defined(SR_HLE_THREAD_SELFTEST) || defined(SR_SCHED_LIVENESS_TEST)
static inline void sr_flight_test_reset(uint32_t enabled_classes, uint32_t limit) {
    (void)enabled_classes;
    (void)limit;
}
static inline void sr_flight_test_disable(void) {}
static inline int sr_flight_test_trigger(const char *spec) {
    (void)spec;
    return 0;
}
static inline int sr_flight_test_service_filter(const char *spec) {
    (void)spec;
    return 0;
}
#endif
#ifdef SR_HLE_THREAD_SELFTEST
static inline uint64_t sr_flight_test_import_calls(void) { return 0u; }
#endif
#define SR_FLIGHT_RECORD_CLASS(event_class, kind, arg0, arg1, arg2, arg3) ((void)0)

#endif

#ifdef __cplusplus
}
#endif

#endif
