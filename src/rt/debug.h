// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors
//
// Centralized debug framework for the PSP recompiler runtime.
// All debug output is controlled via environment variables, grouped into
// bitmask categories for easy toggling. Individual env vars still work
// for backward compatibility; SR_DEBUG provides a single toggle point.
//
// Usage:
//   SR_DEBUG=0xFF  hst.exe ...          — enable all debug categories
//   SR_DEBUG=0x03  hst.exe ...          — enable MEM + HLE only
//   SR_HLELOG=1    hst.exe ...          — legacy: enable HLE logging
//
// Category bits (OR together):
//   Bit 0 (0x01) SR_DBG_MEM    — memory access logging (OOR, MEM_TRAP)
//   Bit 1 (0x02) SR_DBG_HLE    — HLE syscall dispatch tracing
//   Bit 2 (0x04) SR_DBG_SCHED  — thread scheduling events
//   Bit 3 (0x08) SR_DBG_GE     — GE command processing
//   Bit 4 (0x10) SR_DBG_INPUT  — input state changes
//   Bit 5 (0x20) SR_DBG_FS     — filesystem / I/O operations
//   Bit 6 (0x40) SR_DBG_VIDEO  — display, framebuffer, vblank
//   Bit 7 (0x80) SR_DBG_MISC   — everything else (fonts, callbacks, etc.)

#ifndef PSP_RECOMP_RT_DEBUG_H
#define PSP_RECOMP_RT_DEBUG_H

#ifdef __cplusplus
/* The C++ reference checker includes recomp.h, and so this header, for its layouts. */
#include <atomic>
typedef std::atomic_uint_least32_t atomic_uint_least32_t;
#define SR_STORE_ARMED_ORDER std::memory_order_relaxed
#else
#include <stdatomic.h>
#define SR_STORE_ARMED_ORDER memory_order_relaxed
#endif
#include <stdint.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>

// ---- debug category bits ----
#define SR_DBG_MEM    0x01u
#define SR_DBG_HLE    0x02u
#define SR_DBG_SCHED  0x04u
#define SR_DBG_GE     0x08u
#define SR_DBG_INPUT  0x10u
#define SR_DBG_FS     0x20u
#define SR_DBG_VIDEO  0x40u
#define SR_DBG_MISC   0x80u
#define SR_DBG_ALL    0xFFu

// ---- global debug mask (set once at startup from SR_DEBUG env var) ----
extern uint32_t g_sr_debug;

// ---- fast check macro: SR_DBG(bit) is false 99.9% of the time ----
// Uses __builtin_expect for branch prediction; the compiler will inline
// the mask check and elide the fprintf call when the bit is clear.
#define SR_DBG(bit) __builtin_expect(!!(g_sr_debug & (bit)), 0)

// ---- legacy env-var compatibility ----
// Each legacy var, when set to "1", enables its corresponding category.
// SR_DEBUG takes precedence when both are set.
static inline uint32_t sr_debug_init(void) {
    uint32_t mask = 0;
    const char *e = getenv("SR_DEBUG");
    if (e) {
        mask = (uint32_t)strtoul(e, NULL, 0);
    } else {
        // Legacy individual env vars (backward compatible)
        if (getenv("SR_OORLOG")   || getenv("SR_BREAKLOG"))  mask |= SR_DBG_MEM;
        if (getenv("SR_HLELOG")   || getenv("SR_NIDLOG"))    mask |= SR_DBG_HLE;
        if (getenv("SR_THLOG")    || getenv("SR_BLOCKLOG"))  mask |= SR_DBG_SCHED;
        if (getenv("SR_GELOG")    || getenv("SR_GEWATCH"))   mask |= SR_DBG_GE;
        if (getenv("SR_INLOG")    || getenv("SR_PAD"))       mask |= SR_DBG_INPUT;
        if (getenv("SR_IOLOG")    || getenv("SR_STATLOG"))   mask |= SR_DBG_FS;
        if (getenv("SR_VBLOG")    || getenv("SR_FBSNAP"))    mask |= SR_DBG_VIDEO;
        if (getenv("SR_FONTLOG")  || getenv("SR_MPEGLOG") ||
            getenv("SR_DLGLOG")   || getenv("SR_CBLOG") ||
            getenv("SR_SYSLOG")   || getenv("SR_WAKELOG"))   mask |= SR_DBG_MISC;
    }
    return mask;
}

// ---- debug output helpers ----
// These are inline to avoid function-call overhead when disabled.

static inline void dbg_mem(uint32_t addr, uint32_t val, int write, uint32_t pc) {
    if (SR_DBG(SR_DBG_MEM)) {
        fprintf(stderr, "MEM_%s: addr=0x%08" PRIx32 " val=0x%08" PRIx32 " pc=0x%08" PRIx32 "\n",
                write ? "W" : "R", addr, val, pc);
    }
}

// ---- memory trap replacement ----
// Replaces the old hardcoded MEM_TRAP in recomp.h. Use SR_DBG_MEM_TRAP()
// in memory write paths to conditionally log writes to watched addresses.
// Call sr_add_mem_watch(addr, addr_end) at startup to set watch ranges.

#define SR_MAX_MEM_WATCHES 16
typedef struct {
    uint32_t start;
    uint32_t end;
    uint32_t value;
    const char *label;
    int match_value;
} SrMemWatch;

extern SrMemWatch g_sr_mem_watches[SR_MAX_MEM_WATCHES];
extern int g_sr_mem_watch_count_storage;  /* read as g_sr_mem_watch_count */
extern int g_sr_metadata_watch;
extern uint32_t g_sr_mem_watch_context_pc;
extern unsigned g_sr_mem_watch_context_limit;
extern unsigned g_sr_mem_watch_context_count;
extern int g_sr_mem_watch_context_fpr;
extern uint32_t g_sr_mem_watch_context_fpr_value;
extern uint32_t g_sr_store_context_pc_storage;  /* read as g_sr_store_context_pc */
extern unsigned g_sr_store_context_limit;
extern unsigned g_sr_store_context_count;
extern int g_sr_store_context_mem_gpr;
extern uint32_t g_sr_store_context_mem_offset;
extern unsigned g_sr_store_context_mem_words;
extern int g_sr_last_writer_enabled_storage;  /* read as g_sr_last_writer_enabled */
// Three of the five store instruments' states (the armed word below). Each is read by this
// name, which is not an lvalue: an assignment, ++, --, & or a macro that writes one does not
// compile. Its setter below is the one writer, and it notes the state's armed bit.
#define g_sr_mem_watch_count ((int)g_sr_mem_watch_count_storage)
#define g_sr_store_context_pc ((uint32_t)g_sr_store_context_pc_storage)
#define g_sr_last_writer_enabled ((int)g_sr_last_writer_enabled_storage)

// ---- the store instruments' armed word (#3978) ----
// A generated store to main RAM takes the inline path only while no store instrument is
// armed (recomp.h sr_store_plain). Each instrument owns one bit of g_sr_store_armed and keeps
// it set exactly while it is armed, so that test is one load and one compare rather than a
// load of each instrument's own state. Each state is read through a name that is not an
// lvalue and written only by its setter (below; recomp.h for the heap watch,
// flight_recorder.h for SR_WATCH), which notes the bit in the same step. tools/test_debug.py
// checks that each state's storage is named nowhere else but its definitions. The states
// keep their meaning for the instrumented store bodies and every other reader.
#define SR_STORE_ARMED_CONTEXT     0x01u  /* g_sr_store_context_pc != 0 */
#define SR_STORE_ARMED_LAST_WRITER 0x02u  /* g_sr_last_writer_enabled != 0 */
#define SR_STORE_ARMED_MEM_WATCH   0x04u  /* g_sr_mem_watch_count != 0 */
#define SR_STORE_ARMED_HEAP_WATCH  0x08u  /* g_sr_heap_watch != 0 */
#define SR_STORE_ARMED_SR_WATCH    0x10u  /* SR_WATCH_ACTIVE() (g_sr_watch_enabled) */
#ifndef __cplusplus
/* One bit each, none shared (single bits whose sum is their union), so no instrument's
 * note can set or clear another's. */
#define SR_STORE_ARMED_ONE_BIT(b) ((b) != 0u && ((b) & ((b) - 1u)) == 0u)
_Static_assert(SR_STORE_ARMED_ONE_BIT(SR_STORE_ARMED_CONTEXT) &&
               SR_STORE_ARMED_ONE_BIT(SR_STORE_ARMED_LAST_WRITER) &&
               SR_STORE_ARMED_ONE_BIT(SR_STORE_ARMED_MEM_WATCH) &&
               SR_STORE_ARMED_ONE_BIT(SR_STORE_ARMED_HEAP_WATCH) &&
               SR_STORE_ARMED_ONE_BIT(SR_STORE_ARMED_SR_WATCH) &&
               SR_STORE_ARMED_CONTEXT + SR_STORE_ARMED_LAST_WRITER + SR_STORE_ARMED_MEM_WATCH +
                       SR_STORE_ARMED_HEAP_WATCH + SR_STORE_ARMED_SR_WATCH ==
                   (SR_STORE_ARMED_CONTEXT | SR_STORE_ARMED_LAST_WRITER |
                    SR_STORE_ARMED_MEM_WATCH | SR_STORE_ARMED_HEAP_WATCH |
                    SR_STORE_ARMED_SR_WATCH),
               "the store instruments' armed bits must be five distinct single bits");
#endif
// Defined beside the watch count's storage (debug.c, and every stub that stands in for it).
extern atomic_uint_least32_t g_sr_store_armed;
// The instruments may be armed from more than one thread (the GE adds rectangle watches),
// so a bit changes with an atomic read-modify-write; the store fast path reads it relaxed.
static inline void sr_store_armed_note(uint32_t bit, int armed) {
    if (armed) atomic_fetch_or_explicit(&g_sr_store_armed, bit, SR_STORE_ARMED_ORDER);
    else atomic_fetch_and_explicit(&g_sr_store_armed, ~bit, SR_STORE_ARMED_ORDER);
}
// Nonzero while any store instrument is armed.
static inline uint32_t sr_store_armed(void) {
    return (uint32_t)atomic_load_explicit(&g_sr_store_armed, SR_STORE_ARMED_ORDER);
}
// The one writer of each state this header declares.
static inline void sr_set_mem_watch_count(int value) {
    g_sr_mem_watch_count_storage = value;
    sr_store_armed_note(SR_STORE_ARMED_MEM_WATCH, value != 0);
}
static inline void sr_set_store_context_pc(uint32_t value) {
    g_sr_store_context_pc_storage = value;
    sr_store_armed_note(SR_STORE_ARMED_CONTEXT, value != 0);
}
static inline void sr_set_last_writer_enabled(int value) {
    g_sr_last_writer_enabled_storage = value;
    sr_store_armed_note(SR_STORE_ARMED_LAST_WRITER, value != 0);
}

void sr_add_mem_watch(uint32_t start, uint32_t end, const char *label);
void sr_add_value_watch(uint32_t value, const char *label);
void sr_debug_init_watches(void);

// ---- diagnostic streams (#1296) ----
// Called once at startup, before diagnostics start. On Windows a stdout or stderr that is
// not a console gets a full buffer that a host thread drains every SR_DEBUG_STREAM_FLUSH_MS;
// elsewhere stdout is line buffered and stderr is left unbuffered. Returns the number of
// streams it buffered (0 off Windows). The comment in debug.c gives the reasons and what
// still reaches the log when the process ends.
#define SR_DEBUG_STREAM_FLUSH_MS 50u
int sr_debug_streams_init(void);

/* Bounded, opt-in provenance for transient guest buffers.  Unlike a normal
 * watchpoint, this records the most recent generated-code PC for each recently
 * written address so a later consumer (notably the GE) can identify the write
 * that produced data in a rotating arena. */
void sr_last_writer_reset(void);
void sr_note_mem_write(uint32_t addr, uint32_t width, uint32_t value, uint32_t pc);
int sr_find_last_writer(uint32_t addr, uint32_t width,
                        uint32_t *write_addr, uint32_t *write_width,
                        uint32_t *value, uint32_t *pc);

/* An access of `width` bytes at addr matches a range watch when any of its bytes lies in
 * [start, end): a word store two bytes below the range still changes two watched bytes. */
static inline int sr_check_mem_watch_width(uint32_t addr, uint32_t width, uint32_t val,
                                           int write, uint32_t pc) {
    /* An explicitly configured watch is already an opt-in diagnostic.  Keep the
       common no-watch path cheap, but do not require the broader SR_DEBUG=MEM
       category as a second switch (profiles may intentionally clear it). */
    if (g_sr_mem_watch_count == 0) return 0;
    if (width == 0u) width = 1u;
    for (int i = 0; i < g_sr_mem_watch_count; i++) {
        const SrMemWatch *watch = &g_sr_mem_watches[i];
        int matched = watch->match_value
            ? val == watch->value
            : addr < watch->end && (uint64_t)addr + width > watch->start;
        if (matched) {
            fprintf(stderr, "%s[%s]: %s addr=0x%08" PRIx32 " val=0x%08" PRIx32 " pc=0x%08" PRIx32 "\n",
                    watch->match_value ? "MEM_VALUE_WATCH" : "MEM_WATCH",
                    g_sr_mem_watches[i].label,
                    write ? "WRITE" : "READ",
                    addr, val, pc);
            return 1;
        }
    }
    return 0;
}

/* A one-byte access. */
static inline int sr_check_mem_watch(uint32_t addr, uint32_t val, int write, uint32_t pc) {
    return sr_check_mem_watch_width(addr, 1u, val, write, pc);
}

#endif // PSP_RECOMP_RT_DEBUG_H
