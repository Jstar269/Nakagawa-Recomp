// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors
// Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
// Modified by Nakagawa Recomp contributors, 2026-08-10.
// See NOTICE.md for upstream lineage and modification provenance.
// Derived from PPSSPP (https://github.com/hrydgard/ppsspp), GPL-2.0-or-later
// Copyright (c) 2012- PPSSPP Project and contributors

/*
 * Core services the generated C calls into:
 *   - guest memory: sr_mem_init() and sr_load_segment() set up the PSP address space
 *     and copy the program in;
 *   - the guest heap behind sr_newlib_malloc/free/memalign/realloc, a free-list
 *     allocator in its own region of guest RAM;
 *   - instruction helpers too large to emit inline: unaligned loads and stores
 *     (sr_lwl/lwr/swl/swr), break and raw syscall traps, and the VFPU's approximate
 *     math (sin, cos, exp2, log2, rcp, sqrt, rsqrt, asin);
 *   - the function table: sr_register() and sr_lookup() map a guest address to its
 *     translated C function;
 *   - dispatch: dispatch(), dispatch_call() and dispatch_tail_step() run a guest
 *     address, falling back to the interpreter floor (guest_interp.c) only inside
 *     analyzer-owned spans, and stop the run with a named error otherwise
 *     (AGENTS.md section 7 has the contract);
 *   - diagnostics: the guest-PC profiler, dispatch-miss and stack-census reports, and
 *     the trace files.
 */


#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <stdint.h>
#include <inttypes.h>
#include <string.h>
#include "recomp.h"
#include "../core/nk_shared_helpers.h" /* the output relay (#3750) */
#include "cpu_lle.h"   /* sr_guest_lane_hold (#2201) */
#include "nested_frames.h"
#include "dispatch_table.h"   /* guest code-address table + primitives (issue #45) */
#include "guest_interp.h"     /* executable-span interpreter floor (issue #116) */
#include "strbuf.h"
#include "flight_recorder.h"
/* dispatch_record_semantic_stop_issue writes its line without stdio. */
#include <fcntl.h>
#include <sys/stat.h>
#if defined(_WIN32)
#include <io.h>
#include <wchar.h>
#else
#include <unistd.h>
#endif

uint8_t *g_mem = NULL;
SrVshModel sr_vsh_model = SR_VSH_NONE;
int sr_hit_hle = 0;
int g_sr_heap_watch_storage = 0;
extern CpuState *s_cpu;

/* An arena the shipped runtime handed over before the first sr_mem_init (sr_mem_adopt_arena). */
static uint8_t *s_adopted_arena;

#include <time.h>
extern uint64_t SR_HOST_CLOCK(void);

#define PROF_HASH_SIZE 131072
typedef struct {
    uint32_t pc;
    uint64_t call_count;
    uint64_t block_count;
    /* Inclusive host wall time of each dispatched call: a body that yields or blocks is
     * charged with the time other guest threads ran before it returned (docs/TITLE_TESTING.md). */
    uint64_t duration_ns;
    uint8_t used;
} SrProfEntry;

SrProfEntry g_prof_table[PROF_HASH_SIZE];
int g_prof_enabled = 0;
static uint64_t g_prof_lookup_drops = 0;

static inline SrProfEntry *prof_lookup(uint32_t pc) {
    uint32_t h = (pc * 2654435761u) & (PROF_HASH_SIZE - 1);
    for (int i = 0; i < 64; i++) {
        uint32_t idx = (h + i) & (PROF_HASH_SIZE - 1);
        if (g_prof_table[idx].used && g_prof_table[idx].pc == pc) {
            return &g_prof_table[idx];
        }
        if (!g_prof_table[idx].used) {
            g_prof_table[idx].used = 1;
            g_prof_table[idx].pc = pc;
            return &g_prof_table[idx];
        }
    }
    g_prof_lookup_drops++;
    return NULL;
}

#ifdef SR_PROFILER_SELFTEST
static SrProfEntry *prof_find(uint32_t pc) {
    uint32_t h = (pc * 2654435761u) & (PROF_HASH_SIZE - 1);
    for (int i = 0; i < 64; i++) {
        uint32_t idx = (h + i) & (PROF_HASH_SIZE - 1);
        if (!g_prof_table[idx].used) return NULL;
        if (g_prof_table[idx].pc == pc) return &g_prof_table[idx];
    }
    return NULL;
}
#endif

static int g_prof_final_dumped;

void sr_profile_init(void) {
    const char *e = getenv("SR_PROFILE");
    g_prof_enabled = (e != NULL && strcmp(e, "0") != 0) || ((g_sr_debug & 0x04) != 0);
    if (g_prof_enabled) {
        memset(g_prof_table, 0, sizeof(g_prof_table));
    }
    g_prof_lookup_drops = 0;
    g_prof_final_dumped = 0;
    if (g_prof_enabled) {
        fprintf(stderr, "[profiler] Hot-path profiling enabled (SR_PROFILE=1 or SR_DEBUG & 0x04)\n");
        atexit(sr_profile_dump_final);
    }
}

void sr_profile_dump_final(void) {
    if (!g_prof_enabled || g_prof_final_dumped) return;
    g_prof_final_dumped = 1;
    sr_profile_dump();
}

void sr_profile_dump(void) {
    if (!g_prof_enabled) return;
    fprintf(stderr, "--- PERF_PROFILE ---\n");
    fprintf(stderr, "timestamp:%llu\n", (unsigned long long)time(NULL));
    for (int i = 0; i < PROF_HASH_SIZE; i++) {
        if (g_prof_table[i].used) {
            if (g_prof_table[i].call_count > 0 || g_prof_table[i].block_count > 0) {
                fprintf(stderr, "pc=0x%08" PRIx32 " calls=%llu blocks=%llu duration_ns=%llu\n",
                        g_prof_table[i].pc,
                        (unsigned long long)g_prof_table[i].call_count,
                        (unsigned long long)g_prof_table[i].block_count,
                        (unsigned long long)g_prof_table[i].duration_ns);
            }
        }
    }
    fprintf(stderr, "lookup_drops:%llu\n", (unsigned long long)g_prof_lookup_drops);
    fprintf(stderr, "--- END_PERF_PROFILE ---\n");
    fflush(stderr);
}

void sr_profile_block(uint32_t target_pc) {
    if (!g_prof_enabled) return;
    SrProfEntry *entry = prof_lookup(target_pc);
    if (entry) {
        entry->block_count++;
    }
}

unsigned sr_profile_top_blocks(SrProfBlock *out, unsigned max, uint64_t *total) {
    unsigned n = 0;
    *total = 0;
    if (!g_prof_enabled) return 0;
    for (int i = 0; i < PROF_HASH_SIZE; i++) {
        const SrProfEntry *e = &g_prof_table[i];
        if (!e->used || e->block_count == 0) continue;
        *total += e->block_count;
        unsigned at = n;
        while (at > 0 && (out[at - 1u].count < e->block_count ||
                          (out[at - 1u].count == e->block_count && out[at - 1u].pc > e->pc))) at--;
        if (at >= max) continue;
        if (n < max) n++;
        memmove(&out[at + 1u], &out[at], (n - at - 1u) * sizeof(*out));
        out[at].pc = e->pc;
        out[at].count = e->block_count;
    }
    return n;
}

#ifdef SR_PROFILER_SELFTEST
void sr_profile_test_reset(void) {
    memset(g_prof_table, 0, sizeof(g_prof_table));
    g_prof_lookup_drops = 0;
}

uint64_t sr_profile_test_block_count(uint32_t pc) {
    if (!g_prof_enabled) return 0;
    SrProfEntry *entry = prof_find(pc);
    return entry ? entry->block_count : 0;
}

uint64_t sr_profile_test_lookup_drops(void) {
    return g_prof_lookup_drops;
}
#endif


/* Count-leading-zeros portable fallback. We use __builtin_clz where available
 * (GCC/Clang per the standard build), but emit a slow loop otherwise so the
 * codebase compiles cleanly under MSVC if a build-port ever wants that. */
static inline int sr_clz32(uint32_t x) {
#if defined(__GNUC__) || defined(__clang__)
    return x ? __builtin_clz(x) : 32;
#else
    if (!x) return 32;
    int n = 0;
    while ((x & 0x80000000u) == 0u) { x <<= 1; n++; }
    return n;
#endif
}

/* Circular dispatch trace buffer — last 32 dispatches before _exit or any crash. */
#define DISPATCH_TRACE_SIZE 32
struct { uint32_t target; uint32_t pc; uint32_t ra; uint32_t uid; uint32_t used; }
    g_dtrace[DISPATCH_TRACE_SIZE];
int g_dtrace_idx = 0;

static void dump_dispatch_trace(void) {
    fprintf(stderr, "--- dispatch trace (last %d) ---\n", DISPATCH_TRACE_SIZE);
    for (int i = 0; i < DISPATCH_TRACE_SIZE; i++) {
        int idx = (g_dtrace_idx + DISPATCH_TRACE_SIZE - 1 - i) % DISPATCH_TRACE_SIZE;
        /* Skip only never-written slots. A recorded target of 0 is a real event -- a
         * null/indirect dispatch -- and must be printable, not mistaken for an empty
         * record (issue #45). */
        if (!g_dtrace[idx].used) continue;
        fprintf(stderr, "  [%2d] tgt=0x%08" PRIx32 " pc=0x%08" PRIx32 " ra=0x%08" PRIx32 " uid=0x%" PRIx32,
                i, g_dtrace[idx].target, g_dtrace[idx].pc,
                g_dtrace[idx].ra, g_dtrace[idx].uid);
        /* Names only when a symbol map was built in (sr_guest_symbols_register). */
        char tgt_name[160], ra_name[160];
        sr_guest_symbol_label(g_dtrace[idx].target, tgt_name, sizeof tgt_name);
        sr_guest_symbol_label(g_dtrace[idx].ra, ra_name, sizeof ra_name);
        if (tgt_name[0]) fprintf(stderr, " tgt_sym=%s", tgt_name);
        if (ra_name[0]) fprintf(stderr, " ra_sym=%s", ra_name);
        fputc('\n', stderr);
    }
    fprintf(stderr, "--- end dispatch trace ---\n");
    fflush(stderr);
}

/* Out-of-range (wild guest pointer) access recorder. Bounds-safe MEM_* drops these; with
 * SR_OORLOG set, log the first distinct store addresses so a dropped game flag-write can be
 * found (a masked divergence). Reads are counted only. */
unsigned long g_oor_reads = 0, g_oor_writes = 0;
void sr_oor(uint32_t a, uint32_t v, int store) {
#ifdef SR_LITE_COMPACT_MEMORY
    fprintf(stderr, "LITE_GUEST_ADDRESS_OUT_OF_RANGE %s addr=0x%08" PRIx32 "\n",
            store ? "store" : "load", a);
    exit(EXIT_FAILURE);
#endif
    static int logging = -1;
    if (logging < 0) logging = getenv("SR_OORLOG") ? 1 : 0;
    if (store) {
        g_oor_writes++;
        if (logging) {
            static uint32_t seen[64]; static int n = 0; int known = 0;
            for (int i = 0; i < n; i++) if (seen[i] == a) { known = 1; break; }
            if (!known && n < 64) { seen[n++] = a;
                fprintf(stderr, "OOR store [0x%08" PRIx32 "] = 0x%08" PRIx32 "\n", a, v); }
        }
    } else g_oor_reads++;
}

#define SR_VRAM_LOW  0x04000000u  /* guest VRAM/eDRAM base, below user RAM */

#ifdef SR_NAN_TRAP
/* SR_NAN_TRAP_CONTEXT=1: after each NAN_TRAP report, the registers a reader needs to find the
 * instruction's inputs in guest memory (return address, value and argument registers, two
 * saved registers, f12) and the four words each of v0 and a0..a3 points at when that span is
 * readable. A quaternion slerp whose vasin reports a NaN has its two input quaternions behind
 * a1 and v0 at that point. Reads the scheduler's current CpuState; nothing outside guest
 * execution prints. */
static void sr_nan_trap_print_floats(const float *v, int n) {
    for (int i = 0; i < n; i++) {
        uint32_t bits; memcpy(&bits, &v[i], sizeof(bits));
        if (i) fputc(',', stderr);
        if ((bits & 0x7FFFFFFFu) == 0x7F800000u) fputs((bits & 0x80000000u) ? "-inf" : "inf", stderr);
        else if ((bits & 0x7F800000u) == 0x7F800000u) fputs("nan", stderr);
        else fprintf(stderr, "%.9g", (double)v[i]);
    }
}
static void sr_nan_trap_dump_context(void) {
    const CpuState *c = s_cpu;
    if (!c) return;
    fprintf(stderr, "NAN_TRAP_CTX ra=0x%08x v0=0x%08x a0=0x%08x a1=0x%08x a2=0x%08x a3=0x%08x "
            "t0=0x%08x s0=0x%08x s1=0x%08x f12=%.9g\n",
            c->r[31], c->r[2], c->r[4], c->r[5], c->r[6], c->r[7], c->r[8], c->r[16], c->r[17],
            (double)c->f[12]);
    static const struct { const char *name; int reg; } ptrs[] = {
        { "v0", 2 }, { "a0", 4 }, { "a1", 5 }, { "a2", 6 }, { "a3", 7 },
    };
    for (size_t i = 0; i < sizeof(ptrs) / sizeof(ptrs[0]); i++) {
        uint32_t a = c->r[ptrs[i].reg];
        if ((a & 3u) != 0u || !sr_guest_span_readable_current(a, 16u)) continue;
        float v[4]; memcpy(v, SR_HOST(a), sizeof(v));
        fprintf(stderr, "NAN_TRAP_CTX %s@0x%08x=[", ptrs[i].name, a);
        sr_nan_trap_print_floats(v, 4);
        fputs("]\n", stderr);
    }
}
#endif

void sr_mem_init(void) {
#ifdef SR_NAN_TRAP
    sr_nan_trap_context_hook = sr_nan_trap_dump_context;
#endif
    if (!g_mem) {
        /* Arena covers guest physical [0, SR_GUEST_ARENA_SIZE). RAM at 0x08000000, VRAM at
         * 0x04000000. g_mem is the guest RAM base (SR_RAM_BASE), so guest 0x08000000 maps to it. */
        uint8_t *arena = s_adopted_arena ? s_adopted_arena
                                         : (uint8_t *)calloc(SR_GUEST_ARENA_SIZE, 1);
        if (!arena) {
            fprintf(stderr, "sr_mem_init: out of memory\n");
#ifdef SR_LITE_COMPACT_MEMORY
            exit(EXIT_FAILURE);
#else
            abort();
#endif
        }
#ifdef SR_LITE_COMPACT_MEMORY
        g_mem = arena;
#else
        g_mem = arena + SR_RAM_BASE;
#endif
        sr_set_heap_watch(getenv("SR_HEAP_WATCH") ? 1 : 0);
        if (g_sr_heap_watch) {
            fprintf(stderr,
                "HEAP_WATCH: tracking first writes to dynamically freed allocator headers\n");
        }
    }
}

bool sr_mem_adopt_arena(uint8_t *arena, size_t size) {
#ifdef SR_LITE_COMPACT_MEMORY
    /* Shared launcher arenas use the flat physical layout. */
    (void)arena;
    (void)size;
    return false;
#else
    if (g_mem || !arena || size != SR_GUEST_ARENA_SIZE) return false;
    s_adopted_arena = arena;
    return true;
#endif
}

/* Both bounds are physical (SR_PHYS): an image loaded through an uncached alias occupies the same
 * RAM, and every allocator compares physical addresses with them. */
static uint32_t g_loaded_end = 0;   /* highest guest address written by the loader */

uint32_t sr_loaded_end(void) { return g_loaded_end; }

/* The lowest address the host loader wrote: with sr_loaded_end() it bounds the main
 * module's image, the range sceKernelGetModuleIdByAddress resolves to the main module. */
static uint32_t g_loaded_base = UINT32_MAX;
uint32_t sr_loaded_base(void) { return g_loaded_base; }
static uint32_t g_loaded_alias;     /* the segment bits of the address the base was loaded through */
uint32_t sr_loaded_alias(void) { return g_loaded_alias; }

/* Seeds only the end: the loader's allocation floor for a program LoadExec boots. The base
 * stays UINT32_MAX until the host loader writes a segment, so no host-loaded main image
 * exists; the booted program is a module record and resolves through the module table. */
void sr_loaded_end_set(uint32_t end) {
    g_loaded_end = SR_PHYS(end);
}

static void sr_heap_reset(void);

void sr_mem_reset(void) {
    sr_mem_init();
    /* g_mem points at guest RAM 0x08000000 inside the full physical arena. */
#ifdef SR_LITE_COMPACT_MEMORY
    memset(g_mem, 0, SR_GUEST_ARENA_SIZE);
#else
    memset(g_mem - SR_RAM_BASE, 0, SR_GUEST_ARENA_SIZE);
#endif
    /* The memset zeroed the newlib heap arena too, so its allocator metadata (bump
     * pointer, free list, header bits) now describes bytes that no longer exist. */
    sr_heap_reset();
    g_loaded_end = 0u;
    g_loaded_base = UINT32_MAX;
    g_loaded_alias = 0u;
    sr_exec_span_reset();
    sr_code_capture_slots_register(NULL, 0);
}

void sr_load_segment(uint32_t vaddr, const void *data, uint32_t len) {
    sr_mem_init();
    /* Reject any segment that would write outside this package's arena. */
    uint32_t end_vaddr = vaddr + len;
    if (len == 0u) return;
#ifdef SR_LITE_COMPACT_MEMORY
    if (end_vaddr < vaddr || !sr_guest_span_writable(vaddr, len)) {
        fprintf(stderr, "LITE_LOAD_SEGMENT_OUT_OF_RANGE addr=0x%08" PRIx32 " size=%" PRIu32 "\n",
                vaddr, len);
        exit(EXIT_FAILURE);
    }
#else
    /* u32 arithmetic overflow guard: vaddr + len must be >= vaddr for a well-formed seg */
    if (end_vaddr < vaddr) {
        fprintf(stderr, "sr_load_segment: vaddr=0x%08" PRIx32 " len=0x%08" PRIx32 " wraps the u32 range — refusing\n",
                vaddr, len);
        abort();
    }
    /* Validate the complete physical span, not just its two endpoints.  The
     * SR_PHYS aliasing model means independently checking start/end can accept
     * a span that crosses an alias boundary and is much larger than the host
     * allocation. */
    if (!sr_guest_span_writable(vaddr, len)) {
        fprintf(stderr, "sr_load_segment: vaddr=0x%08" PRIx32 " len=0x%08" PRIx32 " end=0x%08" PRIx32 " outside guest arena — refusing\n",
                vaddr, len, end_vaddr);
        abort();
    }
#endif
    fprintf(stderr, "sr_load_segment: vaddr=0x%08" PRIx32 " len=0x%08" PRIx32 " SR_HOST=0x%p\n", vaddr, len, SR_HOST(vaddr));
    memcpy(SR_HOST(vaddr), data, len);
    const uint32_t alias = vaddr - SR_PHYS(vaddr);
    vaddr = SR_PHYS(vaddr);
    if (vaddr + len > g_loaded_end) g_loaded_end = vaddr + len;
    if (vaddr < g_loaded_base) { g_loaded_base = vaddr; g_loaded_alias = alias; }
}

/* A guest heap the runtime owns. No generated code reaches it any more: the bridges that
 * handed Hot Shots Tennis's _malloc_r, _free_r, _memalign_r and _realloc_r to it were
 * retired under #363 and the title's own allocator runs. It stays, with its selftest
 * (tests/native/heap_selftest.c), until that retirement has its private title acceptance;
 * removing it is tracked in #363. Per-block header at (payload - 8):
 *   +0: while free, the guest address of the next free block (0 = list end).
 *       While allocated, unused.
 *   +4: total block size (header + payload, always a multiple of 16) with bit0 set
 *       while allocated and clear while free.
 * A long play session that streams and discards similarly-sized assets would
 * otherwise exhaust the arena via monotonic bump growth with no reuse; the free
 * list lets freed blocks satisfy later allocations of the same or smaller size. */
/* Arena placement: 32 MB in the top of the flat guest arena, disjoint from the compiled
 * image, user partition, VRAM, thread stacks, and interrupt stack. The previous 16 MB
 * placement could silently alias guest VRAM once the allocation grew past its boundary.
 * SR_PHYS masks this whole range into the calloc-zeroed arena. */
#define SR_HEAP_BASE UINT32_C(0x0a000008)
#define SR_HEAP_END  UINT32_C(0x0c000000)  /* exclusive: end of the guest arena */
/* The nested host->guest call frames (src/rt/nested_frames.c) reserve 1 MiB of
 * kernel RAM, far below this heap.  Pin the ordering so moving either region
 * cannot silently alias the other. */
_Static_assert(SR_NESTED_FRAME_END <= SR_HEAP_BASE,
               "the reserved nested-frame region must end at or below the guest heap arena");
static uint32_t s_heap_bump_ptr = SR_HEAP_BASE;
/* Only the ordinary layout has spare backing for the retired heap. */
static const uint32_t s_heap_bump_end = SR_GAME_RAM_MIB == 32 ? SR_HEAP_END : SR_HEAP_BASE;
static uint32_t s_heap_free_list = 0u;
static uint32_t s_heap_fail_count = 0u;

/* One bit per possible 16-byte block-header position.  A range check alone is
 * insufficient: an interior/foreign pointer can still land inside the arena,
 * and interpreting its payload as (next,size) poisons the free list. */
#define SR_HEAP_HEADER_SLOTS (((SR_HEAP_END - SR_HEAP_BASE) + 15u) / 16u)
static uint8_t s_heap_header_bits[(SR_HEAP_HEADER_SLOTS + 7u) / 8u];
static uint8_t s_heap_free_bits[(SR_HEAP_HEADER_SLOTS + 7u) / 8u];
static uint8_t s_heap_watch_reported_bits[(SR_HEAP_HEADER_SLOTS + 7u) / 8u];
/* One bit per header slot: the block is on the free list. A quarantine drops the whole
 * list, and the blocks it held keep their free-looking metadata while no list reaches
 * them; this bit tells a listed free block from such an orphan. */
static uint8_t s_heap_listed_bits[(SR_HEAP_HEADER_SLOTS + 7u) / 8u];
static unsigned s_heap_watch_report_count = 0;
static int s_heap_internal_write = 0;

static void sr_heap_set_listed(uint32_t hdr, int listed) {
    uint32_t delta = hdr - SR_HEAP_BASE;
    if (hdr < SR_HEAP_BASE || hdr >= SR_HEAP_END || (delta & 15u) != 0u) return;
    uint32_t slot = delta >> 4;
    uint8_t mask = (uint8_t)(1u << (slot & 7u));
    if (listed) s_heap_listed_bits[slot >> 3] |= mask;
    else s_heap_listed_bits[slot >> 3] &= (uint8_t)~mask;
}

static int sr_heap_is_listed(uint32_t hdr) {
    uint32_t delta = hdr - SR_HEAP_BASE;
    if (hdr < SR_HEAP_BASE || hdr >= SR_HEAP_END || (delta & 15u) != 0u) return 0;
    uint32_t slot = delta >> 4;
    return (s_heap_listed_bits[slot >> 3] & (uint8_t)(1u << (slot & 7u))) != 0u;
}

static int sr_heap_header_slot(uint32_t hdr, uint32_t *slot) {
    if (hdr < SR_HEAP_BASE || hdr >= SR_HEAP_END) return 0;
    uint32_t delta = hdr - SR_HEAP_BASE;
    if ((delta & 15u) != 0u) return 0;
    *slot = delta >> 4;
    return *slot < SR_HEAP_HEADER_SLOTS;
}

static void sr_heap_mark_header(uint32_t hdr) {
    uint32_t slot;
    if (sr_heap_header_slot(hdr, &slot))
        s_heap_header_bits[slot >> 3] |= (uint8_t)(1u << (slot & 7u));
}

static int sr_heap_is_header(uint32_t hdr) {
    uint32_t slot;
    return sr_heap_header_slot(hdr, &slot) &&
        (s_heap_header_bits[slot >> 3] & (uint8_t)(1u << (slot & 7u))) != 0u;
}

/* Free-list nodes validated so far. Only heap_selftest reads it, to hold the
 * guard's amortized cost per allocation to a bound. */
static uint64_t s_heap_nodes_validated = 0u;

/* Validate one free-list node without trusting its fields for host pointer
 * arithmetic. The footer is part of the free-block contract; checking it
 * catches stale or overlapping metadata before allocation follows its link. */
static int sr_heap_free_node_valid(uint32_t hdr, uint32_t *size_out, uint32_t *next_out) {
    s_heap_nodes_validated++;
    if (!sr_heap_is_header(hdr) || hdr < SR_HEAP_BASE || hdr >= s_heap_bump_ptr) return 0;
    uint32_t sizeflags = MEM_R32(hdr + 4u);
    uint32_t size = sizeflags & ~1u;
    if ((sizeflags & 1u) != 0u || size < 16u || (size & 15u) != 0u) return 0;
    uint32_t end = hdr + size;
    if (end < hdr || end > s_heap_bump_ptr || MEM_R32(end - 4u) != size) return 0;
    uint32_t next = MEM_R32(hdr + 0u);
    if (next != 0u && (next < SR_HEAP_BASE || next >= s_heap_bump_ptr ||
                       !sr_heap_is_header(next) || next == hdr)) return 0;
    if (size_out) *size_out = size;
    if (next_out) *next_out = next;
    return 1;
}

/* Two free blocks linked one after the other must not overlap. A link into
 * another node's payload would otherwise create overlapping free blocks even
 * though both addresses happen to be marked headers. */
static int sr_heap_free_nodes_overlap(uint32_t a, uint32_t a_size, uint32_t b, uint32_t b_size) {
    uint64_t a_end = (uint64_t)a + a_size;
    uint64_t b_end = (uint64_t)b + b_size;
    return ((uint64_t)b > a && (uint64_t)b < a_end) ||
           ((uint64_t)a > b && (uint64_t)a < b_end);
}

/* The free list is guest-visible metadata and can be damaged by a foreign
 * pointer write. Validate every reachable node and use Brent's cycle walk so a
 * cycle cannot spin forever; *len_out (if given) receives the number of nodes
 * walked. Each node is read and validated once (the earlier Floyd walk validated
 * each node about three times, #1296/#1309).
 *
 * Allocation does not run this walk on every call: sr_newlib_malloc validates
 * every node first-fit visits, and runs this full walk on an amortized budget
 * (see SR_HEAP_FULL_CHECK_BUDGET). Running it on every call makes one HST match
 * load validate ~88 million nodes for ~122,000 allocations, about 5.5 s of a
 * load measured at about 9 s. */
static int sr_heap_free_list_walk(uint32_t *len_out) {
    uint32_t cur = s_heap_free_list, prev = 0u, prev_size = 0u, len = 0u;
    uint32_t tortoise = cur, power = 1u, steps = 0u;
    int ok = 1;
    while (cur != 0u) {
        uint32_t size, next;
        if (!sr_heap_free_node_valid(cur, &size, &next) ||
            (prev != 0u && sr_heap_free_nodes_overlap(prev, prev_size, cur, size)) ||
            (next != 0u && next == tortoise)) {
            ok = 0;
            break;
        }
        len++;
        if (++steps == power) {
            tortoise = next;
            power <<= 1;
            steps = 0u;
        }
        prev = cur;
        prev_size = size;
        cur = next;
    }
    if (len_out) *len_out = len;
    return ok;
}

static int sr_heap_free_list_valid(void) {
    return sr_heap_free_list_walk(NULL);
}

/* Amortized full check. Each allocation that finds a non-empty free list earns
 * this many node credits; once the credits reach the length the last full walk
 * found, the next allocation walks the whole list again and the credits restart.
 * The full walk therefore costs about this many node validations per allocator
 * call (frees included, since each free can lengthen the list the next walk
 * covers) on average, and damage anywhere in the list -- including nodes no
 * first-fit search reaches -- is still quarantined within ceil(length / budget)
 * + 1 allocations. Nodes an allocation actually uses are validated before use,
 * on every call, independent of the budget. */
#define SR_HEAP_FULL_CHECK_BUDGET 16u
static uint32_t s_heap_full_check_credit = 0u;
static uint32_t s_heap_full_check_len = 0u;   /* 0: walk on the next allocation */

/* Drop a damaged free list. The blocks it held become orphans: still free-looking, but no
 * list reaches them, so no merge may treat one as listed. */
static void sr_heap_quarantine_list(void) {
    s_heap_free_list = 0u;
    s_heap_full_check_len = 0u;
    memset(s_heap_listed_bits, 0, sizeof s_heap_listed_bits);
}

/* An empty heap: what the arena is once sr_mem_reset has zeroed it. */
static void sr_heap_reset(void) {
    s_heap_bump_ptr = SR_HEAP_BASE;
    s_heap_free_list = 0u;
    s_heap_fail_count = 0u;
    memset(s_heap_header_bits, 0, sizeof s_heap_header_bits);
    memset(s_heap_free_bits, 0, sizeof s_heap_free_bits);
    memset(s_heap_watch_reported_bits, 0, sizeof s_heap_watch_reported_bits);
    memset(s_heap_listed_bits, 0, sizeof s_heap_listed_bits);
    s_heap_watch_report_count = 0u;
    s_heap_full_check_credit = 0u;
    s_heap_full_check_len = 0u;
}

/* A live block's size word is guest-writable. Before free or realloc acts on it, the block
 * it claims must be exactly one block: a 16-aligned size of at least 16 that ends at the
 * bump pointer or at the next block's header, with no block header inside it. Every block
 * the allocator carves has its header marked and every header a merge absorbs is unmarked,
 * so an honest block passes and a raised or lowered size word does not. */
static int sr_heap_live_extent_valid(uint32_t hdr, uint32_t size) {
    if (size < 16u || (size & 15u) != 0u) return 0;
    uint32_t end = hdr + size;
    if (end < hdr || end > s_heap_bump_ptr) return 0;
    if (end != s_heap_bump_ptr && !sr_heap_is_header(end)) return 0;
    uint32_t slot = ((hdr - SR_HEAP_BASE) >> 4) + 1u;
    uint32_t end_slot = (end - SR_HEAP_BASE) >> 4;
    while (slot < end_slot && (slot & 7u) != 0u) {
        if (s_heap_header_bits[slot >> 3] & (uint8_t)(1u << (slot & 7u))) return 0;
        slot++;
    }
    while (slot + 8u <= end_slot) {
        if (s_heap_header_bits[slot >> 3] != 0u) return 0;
        slot += 8u;
    }
    while (slot < end_slot) {
        if (s_heap_header_bits[slot >> 3] & (uint8_t)(1u << (slot & 7u))) return 0;
        slot++;
    }
    return 1;
}

/* A free or realloc refused because the block's size word does not describe one block. */
static void sr_heap_report_live_smash(const char *op, uint32_t ptr, uint32_t sizeflags,
                                      uint32_t guest_ra) {
    static int smash_n = 0;
    if (smash_n++ >= 8) return;
    fprintf(stderr,
        "HEAP_SMASH: %s of ptr=0x%08" PRIx32 " refused: header=0x%08" PRIx32 " size word 0x%08" PRIx32 " "
        "does not end at the next block, so the block stays allocated "
        "(the block below it is the prime overrun suspect) callsite=0x%08" PRIx32 " uid=0x%" PRIx32 "\n",
        op, ptr, ptr - 8u, sizeflags, guest_ra >= 8u ? guest_ra - 8u : 0u, sched_current_uid());
}

static void sr_heap_set_free_state(uint32_t hdr, int is_free) {
    if (!g_sr_heap_watch) return;
    uint32_t slot;
    if (!sr_heap_header_slot(hdr, &slot)) return;
    uint8_t mask = (uint8_t)(1u << (slot & 7u));
    if (is_free) {
        s_heap_free_bits[slot >> 3] |= mask;
        /* A later allocation/free cycle is a new lifetime and deserves a fresh report. */
        s_heap_watch_reported_bits[slot >> 3] &= (uint8_t)~mask;
    } else {
        s_heap_free_bits[slot >> 3] &= (uint8_t)~mask;
        s_heap_watch_reported_bits[slot >> 3] &= (uint8_t)~mask;
    }
}

static int sr_heap_is_unreported_free(uint32_t hdr, uint32_t *slot_out) {
    uint32_t slot;
    if (!sr_heap_header_slot(hdr, &slot)) return 0;
    uint8_t mask = (uint8_t)(1u << (slot & 7u));
    if ((s_heap_free_bits[slot >> 3] & mask) == 0u ||
        (s_heap_watch_reported_bits[slot >> 3] & mask) != 0u) {
        return 0;
    }
    if (slot_out) *slot_out = slot;
    return 1;
}

static void sr_heap_note_write_impl(
    uint32_t addr, uint32_t width, uint32_t value, uint32_t pc, int bulk
) {
    if (!g_sr_heap_watch || s_heap_internal_write || width == 0u ||
        s_heap_watch_report_count >= 128u) {
        return;
    }
    uint64_t start = (uint32_t)SR_PHYS(addr);
    uint64_t end = start + width;
    if (end <= SR_HEAP_BASE || start >= SR_HEAP_END) return;

    uint64_t clipped = start > SR_HEAP_BASE ? start : SR_HEAP_BASE;
    uint32_t delta = (uint32_t)(clipped - SR_HEAP_BASE);
    uint32_t hdr = SR_HEAP_BASE + ((delta >> 4) << 4);
    if ((uint64_t)hdr + 8u <= start) hdr += 16u;
    for (; (uint64_t)hdr < end && hdr < SR_HEAP_END; hdr += 16u) {
        uint32_t slot;
        if ((uint64_t)hdr + 8u <= start || !sr_heap_is_unreported_free(hdr, &slot)) continue;
        s_heap_watch_reported_bits[slot >> 3] |= (uint8_t)(1u << (slot & 7u));
        s_heap_watch_report_count++;
        uint32_t effective_pc = pc ? pc : (s_cpu ? s_cpu->pc : 0u);
        uint32_t ra = s_cpu ? s_cpu->r[31] : 0u;
        fprintf(stderr,
            "HEAP_HEADER_%sWRITE: header=0x%08" PRIx32 " old_next=0x%08" PRIx32 " old_size=0x%08" PRIx32 " "
            "write_addr=0x%08" PRIx32 " width=0x%" PRIx32 " value=0x%08" PRIx32 " pc=0x%08" PRIx32 " ra=0x%08" PRIx32 " uid=0x%" PRIx32 "\n",
            bulk ? "BULK_" : "", hdr, MEM_R32(hdr), MEM_R32(hdr + 4u),
            addr, width, value, effective_pc, ra, sched_current_uid());
        fflush(stderr);
        return;  /* one provenance record per write operation is enough */
    }
}

void sr_heap_note_write(uint32_t addr, uint32_t width, uint32_t value, uint32_t pc) {
    sr_heap_note_write_impl(addr, width, value, pc, 0);
}

void sr_heap_note_bulk_write(uint32_t addr, uint32_t width, uint32_t pc) {
    sr_heap_note_write_impl(addr, width, 0u, pc, 1);
}

typedef struct {
    uint32_t allocated_blocks, free_blocks;
    uint64_t allocated_bytes, free_bytes;
    uint32_t largest_free;
    /* Free-looking blocks a quarantine took off the list: no allocation can reuse them. */
    uint32_t orphan_blocks;
    uint64_t orphan_bytes;
    uint32_t largest_addr[8], largest_size[8];
    int metadata_valid;
    /* When the linear walk breaks: the smashed header and the block just below it
     * (the prime overrun suspect), so a failure dump names the culprit directly. */
    uint32_t bad_hdr, bad_word0, bad_word4;
    uint32_t bad_prev_hdr, bad_prev_size;
    int bad_prev_allocated;
} SrHeapStats;

/* Walk the allocator's contiguous block headers without trusting the free-list
 * links.  This runs only on allocation failure, where a compact state summary is
 * far more useful than a bare bump pointer for distinguishing a real live-set
 * overflow from external fragmentation or damaged metadata. */
static SrHeapStats sr_heap_stats(void) {
    SrHeapStats st = {0};
    st.metadata_valid = 1;
    uint32_t prev = 0u, prev_sizeflags = 0u;
    for (uint32_t cur = SR_HEAP_BASE; cur < s_heap_bump_ptr; ) {
        uint32_t sizeflags = MEM_R32(cur + 4u);
        uint32_t size = sizeflags & ~1u;
        if (size < 16u || (size & 15u) != 0u ||
            cur + size < cur || cur + size > s_heap_bump_ptr) {
            st.metadata_valid = 0;
            st.bad_hdr = cur;
            st.bad_word0 = MEM_R32(cur + 0u);
            st.bad_word4 = sizeflags;
            st.bad_prev_hdr = prev;
            st.bad_prev_size = prev_sizeflags & ~1u;
            st.bad_prev_allocated = (int)(prev_sizeflags & 1u);
            break;
        }
        prev = cur;
        prev_sizeflags = sizeflags;
        if (sizeflags & 1u) {
            st.allocated_blocks++;
            st.allocated_bytes += size;
            for (unsigned i = 0; i < 8; ++i) {
                if (size <= st.largest_size[i]) continue;
                for (unsigned j = 7; j > i; --j) {
                    st.largest_size[j] = st.largest_size[j - 1];
                    st.largest_addr[j] = st.largest_addr[j - 1];
                }
                st.largest_size[i] = size;
                st.largest_addr[i] = cur;
                break;
            }
        } else if (!sr_heap_is_listed(cur)) {
            st.orphan_blocks++;
            st.orphan_bytes += size;
        } else {
            st.free_blocks++;
            st.free_bytes += size;
            if (size > st.largest_free) st.largest_free = size;
        }
        cur += size;
    }
    if (st.metadata_valid && !sr_heap_free_list_valid()) {
        st.metadata_valid = 0;
        st.bad_hdr = s_heap_free_list;
        if (s_heap_free_list != 0u && sr_heap_is_header(s_heap_free_list)) {
            st.bad_word0 = MEM_R32(s_heap_free_list + 0u);
            st.bad_word4 = MEM_R32(s_heap_free_list + 4u);
        }
    }
    return st;
}

static void sr_heap_dump_failure(uint32_t requested) {
    SrHeapStats st = sr_heap_stats();
    fprintf(stderr,
        "HEAP_STATE: request=0x%" PRIx32 " carved=0x%" PRIx32 " live=%" PRIu32 "/0x%llx free=%" PRIu32 "/0x%llx "
        "largest_free=0x%" PRIx32 " orphaned=%" PRIu32 "/0x%llx metadata=%s\n",
        requested, s_heap_bump_ptr - SR_HEAP_BASE,
        st.allocated_blocks, (unsigned long long)st.allocated_bytes,
        st.free_blocks, (unsigned long long)st.free_bytes,
        st.largest_free, st.orphan_blocks, (unsigned long long)st.orphan_bytes,
        st.metadata_valid ? "valid" : "INVALID");
    if (!st.metadata_valid) {
        fprintf(stderr,
            "HEAP_SMASH: header=0x%08" PRIx32 " words=0x%08" PRIx32 "/0x%08" PRIx32 " prev=0x%08" PRIx32 " prev_size=0x%" PRIx32 " "
            "prev_state=%s (prev payload 0x%08" PRIx32 "..0x%08" PRIx32 " is the prime overrun suspect)\n",
            st.bad_hdr, st.bad_word0, st.bad_word4,
            st.bad_prev_hdr, st.bad_prev_size,
            st.bad_prev_allocated ? "live" : "free",
            st.bad_prev_hdr + 8u, st.bad_prev_hdr + st.bad_prev_size);
    }
    if (getenv("SR_HEAP_DIAG")) {
        for (unsigned i = 0; i < 8 && st.largest_size[i] != 0u; ++i) {
            fprintf(stderr, "HEAP_LIVE[%u]: payload=0x%08" PRIx32 " size=0x%" PRIx32 "\n",
                i, st.largest_addr[i] + 8u, st.largest_size[i]);
        }
    }
}

static int sr_heap_allocation_size(uint32_t size, uint32_t *alloc_out) {
    uint64_t payload = size ? size : 1u;
    uint64_t total = (payload + 8u + 15u) & ~15ull;
    if (total > 0xffffffffull) return 0;
    *alloc_out = (uint32_t)total;
    return 1;
}

/* Clear a slot's "this is a live allocator header" bit.  Called when a block is
 * absorbed by a coalescing merge and its header becomes interior payload, so a
 * later foreign/stale pointer to that address is not mistaken for a real block. */
static void sr_heap_unmark_header(uint32_t hdr) {
    uint32_t slot;
    if (sr_heap_header_slot(hdr, &slot))
        s_heap_header_bits[slot >> 3] &= (uint8_t)~(1u << (slot & 7u));
    sr_heap_set_listed(hdr, 0);
}

/* Remove one block from the singly-linked free list.  O(position of the block),
 * which coalescing keeps small; used when a forward neighbor is absorbed by a
 * merge (free, and realloc's in-place growth).  The walk validates every node it
 * passes the same way first fit does -- the node check, the interval check
 * against the node before it, and Brent's cycle walk -- and quarantines the list
 * on damage instead of following a stray link: a cycle that skips the target
 * would otherwise spin free() forever, and a damaged node's link would be
 * written through.
 *
 * Returns 1 only when the target was reached on a list validated up to it, so
 * its own size, allocated bit and footer passed the node check, and it is now
 * unlinked. Returns 0 when the target is not on the list (an earlier quarantine
 * orphaned it) or the walk quarantined the list, including on damage to the
 * target itself. The caller absorbs the target's size only on 1: a size word it
 * has not validated could otherwise merge a free block over live ones. */
static int sr_heap_freelist_unlink(uint32_t target) {
    uint32_t prev = 0u, prev_size = 0u, cur = s_heap_free_list;
    uint32_t tortoise = cur, power = 1u, steps = 0u;
    while (cur != 0u) {
        uint32_t size = 0u, next = 0u;
        if (!sr_heap_free_node_valid(cur, &size, &next) ||
            (prev != 0u && sr_heap_free_nodes_overlap(prev, prev_size, cur, size)) ||
            (next != 0u && next == tortoise)) {
            static int corrupt_unlink_n = 0;
            if (corrupt_unlink_n++ < 8)
                fprintf(stderr,
                    "HEAP_FREE_LIST_CORRUPT: unlink of 0x%08" PRIx32 " met a damaged node 0x%08" PRIx32 "; quarantining list\n",
                    target, cur);
            sr_heap_quarantine_list();
            return 0;
        }
        if (cur == target) {
            sr_heap_set_listed(cur, 0);
            if (prev == 0u) s_heap_free_list = next;
            else {
                s_heap_internal_write++;
                MEM_W32(prev + 0u, next);
                s_heap_internal_write--;
            }
            return 1;
        }
        if (++steps == power) {
            tortoise = next;
            power <<= 1;
            steps = 0u;
        }
        prev = cur;
        prev_size = size;
        cur = next;
    }
    return 0;
}

/* Publish [hdr, hdr+size) as free, coalescing with the physically adjacent free
 * neighbours (Knuth boundary tags).  Every free block carries a FOOTER -- its size
 * repeated at hdr+size-4 -- so the following block can locate a free predecessor.
 * Each candidate merge is validated three ways: the neighbour address is a live
 * allocator header (bitmap), the sizes make the blocks exactly physically
 * adjacent, and the neighbour's allocation bit is clear.  A stray footer-shaped
 * word inside an allocated neighbour's payload therefore cannot trigger a bad
 * merge.  Absorbed header and footer words are zeroed so no stale tag survives
 * as interior payload for the boundary-tag and free-list checks to misread.  A
 * free block otherwise keeps its payload (sr_newlib_free); handing out zeroed
 * payload is the job of sr_newlib_malloc's reuse clear and sr_newlib_realloc's
 * growth clear.  The caller must have marked hdr and prepared its payload.
 * Because merging keeps the free list short, the first-fit allocation scan
 * stays O(small) instead of degrading with fragmentation. */
static void sr_heap_free_block(uint32_t hdr, uint32_t size) {
    /* Forward: absorb the next physical block if it is a valid free block. */
    uint32_t next_hdr = hdr + size;
    if (next_hdr < s_heap_bump_ptr && sr_heap_is_header(next_hdr)) {
        uint32_t nsf = MEM_R32(next_hdr + 4u);
        uint32_t nsize = nsf & ~1u;
        if ((nsf & 1u) == 0u && nsize >= 16u && (nsize & 15u) == 0u &&
            next_hdr + nsize > next_hdr && next_hdr + nsize <= s_heap_bump_ptr) {
            if (sr_heap_freelist_unlink(next_hdr)) {
                sr_heap_set_free_state(next_hdr, 0);
                sr_heap_unmark_header(next_hdr);
                s_heap_internal_write++;
                MEM_W32(next_hdr + 0u, 0u);   /* old header words become interior payload */
                MEM_W32(next_hdr + 4u, 0u);
                s_heap_internal_write--;
                size += nsize;
            } else {
                /* The neighbour was not validated: free this block on its own. */
                static int refused_free_n = 0;
                if (refused_free_n++ < 8)
                    fprintf(stderr,
                        "HEAP_FREE_MERGE_REFUSED: free of 0x%08" PRIx32 " did not absorb 0x%08" PRIx32 " size=0x%" PRIx32 ": not on a validated free list\n",
                        hdr, next_hdr, nsize);
            }
        }
    }
    /* Backward: fold into the previous physical block if it is a valid free block,
     * located via its footer, and it is on the free list.  A listed predecessor is
     * grown in place and left where it sits in the list. A free-looking predecessor
     * that a quarantine orphaned is reached by no list: folding into it would lose
     * this block with it, so this block is published on its own instead. */
    if (hdr > SR_HEAP_BASE) {
        uint32_t pfoot = MEM_R32(hdr - 4u);
        if (pfoot >= 16u && (pfoot & 15u) == 0u && pfoot <= hdr - SR_HEAP_BASE) {
            uint32_t prev_hdr = hdr - pfoot;
            if (sr_heap_is_header(prev_hdr)) {
                uint32_t psf = MEM_R32(prev_hdr + 4u);
                int adjacent_free = (psf & 1u) == 0u && (psf & ~1u) == pfoot && prev_hdr + pfoot == hdr;
                if (adjacent_free && !sr_heap_is_listed(prev_hdr)) {
                    static int refused_back_n = 0;
                    if (refused_back_n++ < 8)
                        fprintf(stderr,
                            "HEAP_FREE_MERGE_REFUSED: free of 0x%08" PRIx32 " did not fold into 0x%08" PRIx32 " size=0x%" PRIx32 ": not on a validated free list\n",
                            hdr, prev_hdr, pfoot);
                } else if (adjacent_free) {
                    sr_heap_set_free_state(hdr, 0);
                    sr_heap_unmark_header(hdr);
                    size += pfoot;
                    s_heap_internal_write++;
                    MEM_W32(hdr - 4u, 0u);   /* predecessor's old footer -> interior */
                    MEM_W32(hdr + 0u, 0u);   /* this block's old header -> interior  */
                    MEM_W32(hdr + 4u, 0u);
                    MEM_W32(prev_hdr + 4u, size);
                    MEM_W32(prev_hdr + size - 4u, size);
                    s_heap_internal_write--;
                    return;
                }
            }
        }
    }
    /* No predecessor merge: publish [hdr, hdr+size) as a fresh free-list head. */
    s_heap_internal_write++;
    MEM_W32(hdr + 4u, size);
    MEM_W32(hdr + size - 4u, size);
    MEM_W32(hdr + 0u, s_heap_free_list);
    s_heap_internal_write--;
    s_heap_free_list = hdr;
    sr_heap_set_listed(hdr, 1);
    sr_heap_set_free_state(hdr, 1);
}

/* Zero guest [from, to), a word-aligned span of the heap arena (plain main RAM).
 * With no store instrumentation armed (sr_store_plain) each MEM_W32 is a plain
 * host write, so one bulk fill writes the same bytes; with any watch armed every
 * word still passes the store hooks it always did. */
static void sr_heap_zero_span(uint32_t from, uint32_t to) {
    if (to <= from) return;
    if (sr_store_plain() && sr_guest_fill(from, 0u, to - from)) return;
    for (uint32_t a = from; a < to; a += 4u) MEM_W32(a, 0u);
}

/* Copy guest [src, src+size) to [dst, dst+size), two distinct heap blocks, with the
 * same plain-store shortcut as sr_heap_zero_span. */
static void sr_heap_copy_span(uint32_t dst, uint32_t src, uint32_t size) {
    if (sr_store_plain() && sr_guest_memmove(dst, src, size)) return;
    uint32_t off = 0u;
    for (; off + 4u <= size; off += 4u)
        MEM_W32(dst + off, MEM_R32(src + off));
    for (; off < size; ++off)
        MEM_W8(dst + off, MEM_R8(src + off));
}

/* Insert one already-partitioned block into the host free list.  Callers write
 * and mark the header before exposing the block as free so SR_HEAP_WATCH does
 * not mistake allocator-owned metadata initialization for a guest overwrite. */
static void sr_heap_link_free_block(uint32_t hdr, uint32_t size, int clear_payload) {
    sr_heap_mark_header(hdr);
    if (clear_payload) sr_heap_zero_span(hdr + 8u, hdr + size);
    sr_heap_free_block(hdr, size);
}

uint32_t sr_newlib_malloc(uint32_t size, uint32_t guest_ra) {
#ifdef SR_LITE_COMPACT_MEMORY
    /* The retired host allocator's entire guest extent is above 32 MiB. */
    fprintf(stderr, "LITE_HOST_HEAP_UNAVAILABLE size=%" PRIu32 " ra=0x%08" PRIx32 "\n",
            size, guest_ra);
    exit(EXIT_FAILURE);
#endif
    static int trace_on = -1;
    if (trace_on < 0) trace_on = getenv("SR_ALLOC_TRACE") ? 1 : 0;
    if (size == 0u) size = 1u;
    uint32_t alloc;
    if (!sr_heap_allocation_size(size, &alloc)) return 0u;

    /* Reuse defaults ON (see sr_newlib_free below for the root cause that makes reuse
     * unsafe without its guard, and the guard that makes it safe: an arena-membership
     * check on the pointer passed to free). Set SR_HEAP_REUSE_OFF to opt out for A/B
     * comparison against bump-only allocation, which never reuses a block. */
    static int reuse_on = -1;
    if (reuse_on < 0) reuse_on = getenv("SR_HEAP_REUSE_OFF") ? 0 : 1;

    if (reuse_on && s_heap_free_list != 0u) {
        s_heap_full_check_credit += SR_HEAP_FULL_CHECK_BUDGET;
        if (s_heap_full_check_credit >= s_heap_full_check_len) {
            uint32_t len = 0u;
            int ok = sr_heap_free_list_walk(&len);
            s_heap_full_check_credit = 0u;
            s_heap_full_check_len = ok ? len : 0u;
            if (!ok) {
                static int corrupt_list_n = 0;
                if (corrupt_list_n++ < 8)
                    fprintf(stderr,
                        "HEAP_FREE_LIST_CORRUPT: quarantining invalid/cyclic list head=0x%08" PRIx32 "\n",
                        s_heap_free_list);
                sr_heap_quarantine_list();
            }
        }
    }

    /* First fit. Every node this search reads is validated in full before the
     * search acts on it (the node check, the interval check against the node
     * before it, and the same Brent cycle walk as the full check), and the fit's
     * successor -- which gets spliced into the list -- is validated too. So no
     * allocation decision rests on metadata the full walk would have rejected. */
    uint32_t prev = 0u, prev_size = 0u, cur = reuse_on ? s_heap_free_list : 0u;
    uint32_t tortoise = cur, power = 1u, steps = 0u;
    while (cur != 0u) {
        uint32_t block_size = 0u, next = 0u, next_size = 0u;
        int ok = sr_heap_free_node_valid(cur, &block_size, &next) &&
                 !(prev != 0u && sr_heap_free_nodes_overlap(prev, prev_size, cur, block_size)) &&
                 !(next != 0u && next == tortoise);
        if (ok && block_size >= alloc && next != 0u)
            ok = sr_heap_free_node_valid(next, &next_size, NULL) &&
                 !sr_heap_free_nodes_overlap(cur, block_size, next, next_size);
        if (!ok) {
            static int corrupt_block_n = 0;
            if (corrupt_block_n++ < 8)
                fprintf(stderr,
                    "HEAP_FREE_LIST_CORRUPT: header=0x%08" PRIx32 " size=0x%" PRIx32 " next=0x%08" PRIx32 "; quarantining list\n",
                    cur, sr_heap_is_header(cur) ? MEM_R32(cur + 4u) : 0u,
                    sr_heap_is_header(cur) ? MEM_R32(cur + 0u) : 0u);
            sr_heap_quarantine_list();
            break;
        }
        if (block_size >= alloc) {
            sr_heap_set_free_state(cur, 0);
            sr_heap_set_listed(cur, 0);
            if (prev == 0u) s_heap_free_list = next;
            else {
                s_heap_internal_write++;
                MEM_W32(prev + 0u, next);
                s_heap_internal_write--;
            }

            /* The boundary-tag footer at cur+block_size-4 exists only while the
             * block is free; from here it is ordinary guest payload. Clear it at
             * the free->allocated transition. On the split path below the
             * remainder writes a fresh footer over this same word, but on an exact
             * fit (remainder 0) nothing else would, and the guest's allocation
             * would end with the block size instead of zero. Every allocation and
             * block size is 16-aligned, so remainder is 0 or >= 16 -- exact fit is
             * the only case that reaches the guest, but clearing unconditionally
             * keeps the invariant independent of that arithmetic. */
            s_heap_internal_write++;
            MEM_W32(cur + block_size - 4u, 0u);
            s_heap_internal_write--;

            uint32_t remainder = block_size - alloc;
            /* A freed block keeps its last occupant's bytes (sr_newlib_free). Clear the
             * part this allocation takes, so a reused block starts as clean as a fresh one;
             * a split-off remainder is cleared when it is handed out in turn. */
            sr_heap_zero_span(cur + 8u, cur + (remainder >= 16u ? alloc : block_size));
            if (remainder >= 16u) {
                MEM_W32(cur + 4u, alloc | 1u);
                uint32_t new_block = cur + alloc;
                sr_heap_mark_header(new_block);
                /* Coalesces the split tail with a following free block if any. */
                sr_heap_free_block(new_block, remainder);
            } else {
                MEM_W32(cur + 4u, block_size | 1u);
            }
            uint32_t result = cur + 8u;
            if (trace_on) fprintf(stderr,
                "ALLOC_RET: size=0x%" PRIx32 " ptr=0x%08" PRIx32 " source=reuse block=0x%" PRIx32 " "
                "callsite=0x%08" PRIx32 " ra=0x%08" PRIx32 " uid=0x%" PRIx32 "\n",
                size, result, MEM_R32(cur + 4u) & ~1u,
                guest_ra >= 8u ? guest_ra - 8u : 0u, guest_ra, sched_current_uid());
            return result;
        }
        if (++steps == power) {
            tortoise = next;
            power <<= 1;
            steps = 0u;
        }
        prev = cur;
        prev_size = block_size;
        cur = next;
    }

    if (size >= s_heap_bump_end - SR_HEAP_BASE || s_heap_bump_ptr + alloc > s_heap_bump_end ||
        s_heap_bump_ptr + alloc < s_heap_bump_ptr) {
        if (s_heap_fail_count++ <= 10) {
            fprintf(stderr,
                "HEAP_ALLOC: fail (NULL) size=0x%" PRIx32 " bump_ptr=0x%08" PRIx32 " free_list=0x%08" PRIx32 "\n",
                size, s_heap_bump_ptr, s_heap_free_list);
            sr_heap_dump_failure(size);
        }
        return 0u;
    }
    uint32_t ptr = s_heap_bump_ptr;
    s_heap_bump_ptr += alloc;
    sr_heap_mark_header(ptr);
    MEM_W32(ptr + 0u, 0u);
    MEM_W32(ptr + 4u, alloc | 1u);
    uint32_t result = ptr + 8u;
    if (trace_on) fprintf(stderr,
        "ALLOC_RET: size=0x%" PRIx32 " ptr=0x%08" PRIx32 " source=bump block=0x%" PRIx32 " "
        "callsite=0x%08" PRIx32 " ra=0x%08" PRIx32 " uid=0x%" PRIx32 "\n",
        size, result, alloc,
        guest_ra >= 8u ? guest_ra - 8u : 0u, guest_ra, sched_current_uid());
    return result;
}

void sr_newlib_free(uint32_t ptr, uint32_t guest_ra) {
    if (ptr == 0u) return;
    static int reuse_on = -1;
    if (reuse_on < 0) reuse_on = getenv("SR_HEAP_REUSE_OFF") ? 0 : 1;
    if (!reuse_on) return;   /* matches bump-only no-op-free behavior exactly */
    uint32_t hdr = ptr - 8u;
    /* Arena-membership check: reject any pointer this allocator never handed out.
     * ROOT CAUSE (not an "INIT_ARRAY/constructor ordering" race: that theory was
     * checked and refuted, nothing at runtime legitimately writes 0x3070c0 except
     * this function): a guest free() call path can pass a foreign/non-heap
     * pointer that happens to land near 0x3070c0, a
     * static C++ vtable region baked into the image as link-time rodata. Without
     * this check, the zero-fill loop below trusts that address's in-place
     * "size|flags" word and wipes out the vtable, and every later object
     * whose vptr points into it null-faults on dispatch forever. Confirmed via
     * live A/B repro: baseline (reuse off) healthy for 65s; reuse on without this
     * check produced NULL_CALLs within seconds. Bounding hdr to [SR_HEAP_BASE,
     * s_heap_bump_ptr) -- the range this allocator has actually carved out --
     * makes foreign frees a safe no-op instead of arena corruption. */
    if (hdr < SR_HEAP_BASE || hdr >= s_heap_bump_ptr || !sr_heap_is_header(hdr)) {
        /* NOT rare in practice -- live testing shows this path firing tens of
         * thousands of times per run (mostly small non-pointer values like 1,
         * 0xff, 0xcf that were never real heap allocations), so it's gated behind
         * SR_HEAP_DIAG rather than logged unconditionally. The generated allocator
         * bridge forwards the guest return address, which makes the rejecting
         * free call site and owning thread visible without changing free semantics. */
        static int diag_on = -1;
        if (diag_on < 0) diag_on = getenv("SR_HEAP_DIAG") ? 1 : 0;
        if (diag_on) fprintf(stderr,
            "ALLOC_FREE_REJECT: foreign/interior ptr=0x%08" PRIx32 " hdr=0x%08" PRIx32 " "
            "(not an owned block in [0x%08" PRIx32 ",0x%08" PRIx32 ")) "
            "callsite=0x%08" PRIx32 " ra=0x%08" PRIx32 " uid=0x%" PRIx32 "\n",
            ptr, hdr, (uint32_t)SR_HEAP_BASE, s_heap_bump_ptr,
            guest_ra >= 8u ? guest_ra - 8u : 0u, guest_ra, sched_current_uid());
        return;
    }
    uint32_t sizeflags = MEM_R32(hdr + 4u);
    if ((sizeflags & 1u) == 0u) return;   /* double-free or foreign pointer: ignore, don't corrupt the list */
    if (!sr_heap_live_extent_valid(hdr, sizeflags & ~1u)) {
        sr_heap_report_live_smash("free", ptr, sizeflags, guest_ra);
        return;
    }
    {
        static int trace_on = -1;
        if (trace_on < 0) trace_on = getenv("SR_ALLOC_TRACE") ? 1 : 0;
        if (trace_on) fprintf(stderr,
            "ALLOC_FREE: ptr=0x%08" PRIx32 " hdr=0x%08" PRIx32 " block=0x%" PRIx32 " "
            "callsite=0x%08" PRIx32 " ra=0x%08" PRIx32 " uid=0x%" PRIx32 "\n",
            ptr, hdr, sizeflags & ~1u,
            guest_ra >= 8u ? guest_ra - 8u : 0u, guest_ra, sched_current_uid());
    }
    /* The payload keeps its bytes until the block is handed out again. newlib's free on
     * the PSP overwrites only the first two payload words, with free-list links that are
     * never null, so a guest that reads an object it has just freed reads its old fields.
     * Hot Shots Tennis does so at the end of every match (a model's texture-animation
     * channel still names a freed mesh group), and zeroed fields made that read a null
     * pointer. A reused allocation still starts zeroed: sr_newlib_malloc and the
     * in-place growth in sr_newlib_realloc clear the bytes they hand back. */
    sr_heap_free_block(hdr, sizeflags & ~1u);
}

uint32_t sr_newlib_memalign(uint32_t alignment, uint32_t size, uint32_t guest_ra) {
    /* The retail newlib path delegates alignments no stricter than malloc's
     * native 16-byte payload alignment directly to _malloc_r. */
    if (alignment <= 16u) return sr_newlib_malloc(size, guest_ra);
    if ((alignment & (alignment - 1u)) != 0u) return 0u;

    uint64_t raw_request = (uint64_t)size + alignment;
    if (raw_request > 0xffffffffull) return 0u;
    uint32_t raw_payload = sr_newlib_malloc((uint32_t)raw_request, guest_ra);
    if (raw_payload == 0u) return 0u;

    uint32_t raw_hdr = raw_payload - 8u;
    uint32_t raw_total = MEM_R32(raw_hdr + 4u) & ~1u;
    uint64_t aligned_payload64 =
        ((uint64_t)raw_payload + alignment - 1u) & ~((uint64_t)alignment - 1u);
    uint32_t wanted_total;
    if (!sr_heap_allocation_size(size, &wanted_total) ||
        aligned_payload64 > 0xffffffffull) {
        sr_newlib_free(raw_payload, guest_ra);
        return 0u;
    }

    uint32_t aligned_payload = (uint32_t)aligned_payload64;
    uint32_t aligned_hdr = aligned_payload - 8u;
    uint32_t leading = aligned_hdr - raw_hdr;
    uint64_t alloc_end64 = (uint64_t)aligned_hdr + wanted_total;
    uint64_t raw_end64 = (uint64_t)raw_hdr + raw_total;
    if ((leading != 0u && leading < 16u) || alloc_end64 > raw_end64) {
        sr_newlib_free(raw_payload, guest_ra);
        return 0u;
    }

    uint32_t trailing = (uint32_t)(raw_end64 - alloc_end64);
    sr_heap_mark_header(aligned_hdr);
    MEM_W32(aligned_hdr + 0u, 0u);
    MEM_W32(aligned_hdr + 4u, wanted_total | 1u);
    sr_heap_set_free_state(aligned_hdr, 0);

    if (leading != 0u) sr_heap_link_free_block(raw_hdr, leading, 1);
    if (trailing != 0u)
        sr_heap_link_free_block(aligned_hdr + wanted_total, trailing, 1);
    return aligned_payload;
}

uint32_t sr_newlib_realloc(uint32_t ptr, uint32_t size, uint32_t guest_ra) {
    if (ptr == 0u) return sr_newlib_malloc(size, guest_ra);
    if (size == 0u) {
        sr_newlib_free(ptr, guest_ra);
        return 0u;
    }

    uint32_t hdr = ptr - 8u;
    if (hdr < SR_HEAP_BASE || hdr >= s_heap_bump_ptr || !sr_heap_is_header(hdr))
        return 0u;
    uint32_t sizeflags = MEM_R32(hdr + 4u);
    uint32_t old_total = sizeflags & ~1u;
    if ((sizeflags & 1u) == 0u) return 0u;
    if (!sr_heap_live_extent_valid(hdr, old_total)) {
        sr_heap_report_live_smash("realloc", ptr, sizeflags, guest_ra);
        return 0u;
    }

    uint32_t wanted_total;
    if (!sr_heap_allocation_size(size, &wanted_total)) return 0u;
    if (wanted_total <= old_total) {
        uint32_t trailing = old_total - wanted_total;
        if (trailing >= 16u) {
            MEM_W32(hdr + 4u, wanted_total | 1u);
            sr_heap_link_free_block(hdr + wanted_total, trailing, 1);
        }
        return ptr;
    }

    /* Check if the physically adjacent successor block is free and offers enough space to grow in-place. */
    uint32_t next_hdr = hdr + old_total;
    if (next_hdr < s_heap_bump_ptr && sr_heap_is_header(next_hdr)) {
        uint32_t nsf = MEM_R32(next_hdr + 4u);
        uint32_t nsize = nsf & ~1u;
        if ((nsf & 1u) == 0u && nsize >= 16u && (nsize & 15u) == 0u &&
            next_hdr + nsize > next_hdr && next_hdr + nsize <= s_heap_bump_ptr) {
            uint32_t combined = old_total + nsize;
            if (combined >= wanted_total && !sr_heap_freelist_unlink(next_hdr)) {
                /* The successor was not validated: move the allocation instead. */
                static int refused_realloc_n = 0;
                if (refused_realloc_n++ < 8)
                    fprintf(stderr,
                        "HEAP_FREE_MERGE_REFUSED: realloc of 0x%08" PRIx32 " did not absorb 0x%08" PRIx32 " size=0x%" PRIx32 ": not on a validated free list\n",
                        hdr, next_hdr, nsize);
            } else if (combined >= wanted_total) {
                sr_heap_set_free_state(next_hdr, 0);
                sr_heap_unmark_header(next_hdr);
                s_heap_internal_write++;
                MEM_W32(next_hdr + 0u, 0u);
                MEM_W32(next_hdr + 4u, 0u);
                s_heap_internal_write--;

                uint32_t trailing = combined - wanted_total;
                /* The absorbed successor still holds its last occupant's bytes; the
                 * grown part of the allocation starts clean. */
                sr_heap_zero_span(next_hdr + 8u, hdr + (trailing >= 16u ? wanted_total : combined));
                if (trailing >= 16u) {
                    MEM_W32(hdr + 4u, wanted_total | 1u);
                    sr_heap_link_free_block(hdr + wanted_total, trailing, 1);
                } else {
                    MEM_W32(hdr + 4u, combined | 1u);
                }
                return ptr;
            }
        }
    }

    uint32_t replacement = sr_newlib_malloc(size, guest_ra);
    if (replacement == 0u) return 0u;  /* realloc leaves the old allocation intact */
    uint32_t copy_size = old_total - 8u;
    if (copy_size > size) copy_size = size;
    sr_heap_copy_span(replacement, ptr, copy_size);
    sr_newlib_free(ptr, guest_ra);
    return replacement;
}

/* Unaligned word access. Little-endian merge, identical to PPSSPP's interpreter. */
uint32_t sr_lwl(uint32_t rtv, uint32_t addr) {
    uint32_t shift = (addr & 3) * 8;
    uint32_t mem = sr_r32(addr & ~3u);
    return (rtv & (0x00ffffffu >> shift)) | (mem << (24 - shift));
}
uint32_t sr_lwr(uint32_t rtv, uint32_t addr) {
    uint32_t shift = (addr & 3) * 8;
    uint32_t mem = sr_r32(addr & ~3u);
    return (rtv & (0xffffff00u << (24 - shift))) | (mem >> shift);
}
void sr_swl_pc(uint32_t addr, uint32_t rtv, uint32_t pc) {
    uint32_t shift = (addr & 3) * 8;
    uint32_t mem = sr_r32(addr & ~3u);
    sr_w32_pc(addr & ~3u, (rtv >> (24 - shift)) | (mem & (0xffffff00u << shift)), pc);
}
void sr_swr_pc(uint32_t addr, uint32_t rtv, uint32_t pc) {
    uint32_t shift = (addr & 3) * 8;
    uint32_t mem = sr_r32(addr & ~3u);
    sr_w32_pc(addr & ~3u, (rtv << shift) | (mem & (0x00ffffffu >> (24 - shift))), pc);
}
void sr_swl(uint32_t addr, uint32_t rtv) { sr_swl_pc(addr, rtv, 0u); }
void sr_swr(uint32_t addr, uint32_t rtv) { sr_swr_pc(addr, rtv, 0u); }

void sr_break(CpuState *s, uint32_t code, uint32_t pc) {
    (void)s;
    /* PSP uses BREAK for assertions; log/report and continue, or abort if fatal.
     * This is a controlled compatibility approximation, not full PSP BREAK exception emulation. */
    fprintf(stderr, "[recomp/cpu] BREAK 0x%" PRIx32 " encountered at pc=0x%08" PRIx32 "\n", code, pc);
    const char *fatal = getenv("SR_BREAK_FATAL");
    if (fatal && fatal[0] != '\0' && strcmp(fatal, "0") != 0) {
        fprintf(stderr, "Fatal error: SR_BREAK_FATAL is set; aborting.\n");
        sr_flight_fatal(SR_FLIGHT_KIND_FATAL_BREAK, pc, code, 0u);
        abort();
    }
}

#ifndef SR_GATE_BUILD
void sr_raw_syscall(CpuState *s, uint32_t code, uint32_t pc) {
    (void)s;
    /* Production behavior: unsupported raw MIPS syscall is explicit/fatal/diagnostic. */
    fprintf(stderr, "Fatal error: unsupported raw MIPS syscall 0x%" PRIx32 " at pc=0x%08" PRIx32 "\n", code, pc);
    sr_flight_fatal(SR_FLIGHT_KIND_FATAL_RAW_SYSCALL, pc, code, 0u);
    /* A named stop, not a host crash (AGENTS.md section 6). */
    fflush(stderr);
    exit(1);
}
#endif


uint32_t sr_bitrev(uint32_t x) {
    x = ((x >> 1) & 0x55555555) | ((x << 1) & 0xaaaaaaaa);
    x = ((x >> 2) & 0x33333333) | ((x << 2) & 0xcccccccc);
    x = ((x >> 4) & 0x0f0f0f0f) | ((x << 4) & 0xf0f0f0f0);
    x = ((x >> 8) & 0x00ff00ff) | ((x << 8) & 0xff00ff00);
    return (x >> 16) | (x << 16);
}

/* ---- VFPU transcendental kernels ----
 * Derived from PPSSPP's table-based kernels: the kernel structure and the
 * assets/vfpu/ tables originate upstream (assets/vfpu/PROVENANCE.json). The
 * expressions below are not claimed to be verbatim ports; bit-level behaviour is
 * judged against the hardware oracle (tests/fixtures/vfpu_oracle,
 * docs/HARDWARE_ORACLE.md), not against upstream. */

#include <math.h>

/* The lookup tables are owned by vfpu_tables.c: loaded once with exact-length,
 * EOF, SHA-256 and value-domain validation, then published atomically (#187). */
#include "vfpu_tables.h"

static uint32_t sr_exp2_approx(uint32_t x) {
    if (x == 0x00800000u) return 0x00800000u;
    uint32_t a = sr_exp2_lut65536[x >> 16];
    x &= 0x0000FFFFu;
    uint32_t b = (uint32_t)(((2977151143ull * x) >> 23) + ((1032119999ull * (x * x)) >> 46));
    return (a + (uint32_t)(((uint64_t)(a + (1u << 23)) * (uint64_t)b) >> 32)) & 0xFFFFFFFCu;
}

static uint32_t sr_exp2_fixed(uint32_t x) {
    if (x == 0u) return 0u;
    if (x == 0x00800000u) return 0x00800000u;
    uint32_t A = sr_exp2_approx(x & 0xFFFFFFC0u);
    uint32_t B = sr_exp2_approx((x + 64) & 0xFFFFFFC0u);
    uint64_t a = ((uint64_t)A << 4) + (uint64_t)sr_exp2_lut[x >> 6][0] - 64u;
    uint64_t b = ((uint64_t)B << 4) + (uint64_t)sr_exp2_lut[x >> 6][1] - 64u;
    uint32_t y = (uint32_t)((a + (((b - a) * (x & 63)) >> 6)) >> 4);
    y &= 0xFFFFFFFCu;
    return y;
}

float sr_vfpu_exp2(float x) {
    sr_vfpu_load();
    int32_t bits;
    memcpy(&bits, &x, 4);
    if ((bits & 0x7FFFFFFF) <= 0x007FFFFF) return 1.0f;
    if (x != x) { bits = 0x7F800001; memcpy(&x, &bits, 4); return x; }
    if (x <= -126.0f) return 0.0f;
    if (x >= 128.0f) { bits = 0x7F800000; memcpy(&x, &bits, 4); return x; }
    /* Everything from here on is positive finite; cast through uint32_t for
     * the bitwise masks below (the original int32_t arithmetic with &= was UB). */
    uint32_t mant_q23 = (uint32_t)((int32_t)((float)(int32_t)(x * 8388608.0f)));
    if (x < 0.0f) mant_q23 -= 1u;
    uint32_t exp_part  = (uint32_t)(0x3F800000u + (mant_q23 & 0xFF800000u) + sr_exp2_fixed(mant_q23 & 0x007FFFFFu));
    bits = (int32_t)exp_part;
    memcpy(&x, &bits, 4);
    return x;
}

static uint32_t sr_sin_quantum(uint32_t x) {
    return x < (1u << 22) ? 1u : 1u << (32 - 22 - sr_clz32(x));
}
static uint32_t sr_sin_truncate_bits(uint32_t x) {
    return x & (0u - sr_sin_quantum(x));
}

static uint32_t sr_sin_fixed(uint32_t arg) {
    if (arg == 0u) return 0u;
    if (arg == 0x00800000u) return 0x10000000u;
    uint32_t L = sr_sin_lut8192[(arg >> 13) + 0];
    uint32_t H = sr_sin_lut8192[(arg >> 13) + 1];
    uint32_t A = L + (((H - L) * (((arg >> 6) & 127) + 0)) >> 7);
    uint32_t B = L + (((H - L) * (((arg >> 6) & 127) + 1)) >> 7);
    uint64_t a = ((uint64_t)A << 5) +
        (uint64_t)(int64_t)sr_sin_lut_delta[arg >> 6][0] * sr_sin_quantum(A);
    uint64_t b = ((uint64_t)B << 5) +
        (uint64_t)(int64_t)sr_sin_lut_delta[arg >> 6][1] * sr_sin_quantum(B);
    uint32_t v = (uint32_t)(((a * (64 - (arg & 63)) + b * (arg & 63)) >> 6) >> 5);
    v = sr_sin_truncate_bits(v);
    /* The exception table is a compact sorted set, not a direct lookup.  Its interval
     * bounds are reconstructed from a linear estimate plus signed table deltas. */
    uint32_t lo = ((169u * ((arg >> 7) + 0)) >> 7) +
        (uint32_t)(int32_t)sr_sin_lut_interval_delta[(arg >> 7) + 0] + 16384u;
    uint32_t hi = ((169u * ((arg >> 7) + 1)) >> 7) +
        (uint32_t)(int32_t)sr_sin_lut_interval_delta[(arg >> 7) + 1] + 16384u;
    /* Defense in depth: validated deltas keep lo/hi <= exceptions length, so
     * every m = (lo+hi)/2 < hi stays in bounds; clamp hi to keep the search
     * read safe even if a corrupt table slips through (#187). */
    if (hi > SR_VFPU_SIN_EXCEPTIONS_BYTES) hi = SR_VFPU_SIN_EXCEPTIONS_BYTES;
    while (lo < hi) {
        uint32_t m = (lo + hi) / 2;
        uint32_t b8 = sr_sin_lut_exceptions[m];
        uint32_t e = (arg & ~127u) + (b8 & 127u);
        if (e == arg) {
            v += sr_sin_quantum(v) * (b8 >> 7 ? UINT32_MAX : 1u);
            break;
        }
        if (e < arg) lo = m + 1;
        else hi = m;
    }
    return v;
}

float sr_vfpu_sin(float x) {
    sr_vfpu_load();
    uint32_t bits; memcpy(&bits, &x, 4);
    uint32_t sign=bits&0x80000000u, exponent=(bits>>23)&0xFFu;
    uint32_t significand=(bits&0x007FFFFFu)|0x00800000u;
    if(exponent==0xFFu){bits=sign^0x7F800001u;memcpy(&x,&bits,4);return x;}
    if(exponent<0x7Fu){
        if(exponent<0x7Fu-23u)significand=0u;else significand>>=(0x7F-exponent);
    }else if(exponent>0x7Fu){
        if(exponent-0x7Fu>=25u&&exponent-0x7Fu<32u)significand=0u;
        else if((exponent&0x9Fu)==0x9Fu)significand=0u;
        else significand<<=((exponent-0x7Fu)&31);
    }
    sign^=(significand<<7)&0x80000000u;
    significand&=0x00FFFFFFu;
    if(significand>0x00800000u)significand=0x01000000u-significand;
    float out=(float)(int32_t)sr_sin_fixed(significand)*3.7252902984619140625e-9f;
    return sign?-out:out;
}

float sr_vfpu_cos(float x) {
    sr_vfpu_load();
    uint32_t bits;memcpy(&bits,&x,4);bits&=0x7FFFFFFFu;
    uint32_t sign=0,exponent=(bits>>23)&0xFFu;
    uint32_t significand=(bits&0x007FFFFFu)|0x00800000u;
    if(exponent==0xFFu){bits=0x7F800001u;memcpy(&x,&bits,4);return x;}
    if(exponent<0x7Fu){
        if(exponent<0x7Fu-23u)significand=0u;else significand>>=(0x7F-exponent);
    }else if(exponent>0x7Fu){
        if(exponent-0x7Fu>=25u&&exponent-0x7Fu<32u)significand=0u;
        else if((exponent&0x9Fu)==0x9Fu)significand=0u;
        else significand<<=((exponent-0x7Fu)&31);
    }
    sign^=(significand<<7)&0x80000000u;
    significand&=0x00FFFFFFu;
    if(significand>=0x00800000u){significand=0x01000000u-significand;sign^=0x80000000u;}
    float out=(float)(int32_t)sr_sin_fixed(0x00800000u-significand)*3.7252902984619140625e-9f;
    return sign?-out:out;
}

static uint32_t sr_rcp_approx(uint32_t i){
    return 0x3E800000u+((uint32_t)((1ull<<47)/((1ull<<23)+i))&~3u);
}

float sr_vfpu_rcp(float x) {
    sr_vfpu_load();
    uint32_t bits;memcpy(&bits,&x,4);
    uint32_t s=bits&0x80000000u,e=bits&0x7F800000u,i=bits&0x007FFFFFu;
    if((bits&0x7FFFFFFFu)>0x7E800000u){
        bits=(e==0x7F800000u&&i?s^0x7F800001u:s);memcpy(&x,&bits,4);return x;
    }
    if(e==0u){bits=s^0x7F800000u;memcpy(&x,&bits,4);return x;}
    uint32_t A=sr_rcp_approx(i&~63u),B=sr_rcp_approx((i+64)&~63u);
    uint64_t a=((uint64_t)A<<6)+(uint64_t)(int64_t)sr_rcp_lut[i>>6][0]*4u;
    uint64_t b=((uint64_t)B<<6)+(uint64_t)(int64_t)sr_rcp_lut[i>>6][1]*4u;
    uint32_t v=(uint32_t)((a+(((b-a)*(i&63))>>6))>>6)&~3u;
    bits=s+(0x3F800000u-e)+v;memcpy(&x,&bits,4);return x;
}

static uint32_t sr_isqrt23(uint32_t x){
    uint64_t t=(uint64_t)x<<23,m=0x4000000000000000ull,y=0;
    while(m){uint64_t b=y|m;y>>=1;if(t>=b){t-=b;y|=m;}m>>=2;}return (uint32_t)y;
}
static uint32_t sr_sqrt_fixed(uint32_t x){
    uint32_t lo=(x+0)&~63u,hi=(x+64)&~63u;
    lo=lo>=0x00400000u?4u*lo:0x00800000u+2u*lo;
    hi=hi>=0x00400000u?4u*hi:0x00800000u+2u*hi;
    uint32_t A=0x3F000000u+sr_isqrt23(lo),B=0x3F000000u+sr_isqrt23(hi);
    uint64_t a=((uint64_t)A<<4)+(uint64_t)(int64_t)sr_sqrt_lut[x>>6][0];
    uint64_t b=((uint64_t)B<<4)+(uint64_t)(int64_t)sr_sqrt_lut[x>>6][1];
    return ((uint32_t)((a+(((b-a)*(x&63))>>6))>>4))&~3u;
}
float sr_vfpu_sqrt(float x){
    sr_vfpu_load();uint32_t bits;memcpy(&bits,&x,4);
    if((bits&0x7FFFFFFFu)<=0x007FFFFFu)return 0.0f;
    if(bits>>31){bits=0x7F800001u;memcpy(&x,&bits,4);return x;}
    if((bits>>23)==255u){bits=0x7F800000u+((bits&0x007FFFFFu)!=0u);memcpy(&x,&bits,4);return x;}
    int32_t exponent=(int32_t)(bits>>23)-127;
    uint32_t index=((bits+0x00800000u)>>1)&0x007FFFFFu;
    bits=sr_sqrt_fixed(index);bits+=(uint32_t)(exponent>>1)<<23;
    memcpy(&x,&bits,4);return x;
}
static uint32_t sr_rsqrt_floor22(uint32_t x){
    uint64_t t=(uint64_t)x<<22,m=0x4000000000000000ull,y=0;
    while(m){uint64_t b=y|m;y>>=1;if(t>=b){t-=b;y|=m;}m>>=2;}
    y=(1ull<<44)/y;
    if(((y*y)>>3)*x>(1ull<<63)-3ull*(((y&7)==6)<<21))--y;
    return (uint32_t)y;
}
static uint32_t sr_rsqrt_fixed(uint32_t x){
    uint32_t lo=(x+0)&~63u,hi=(x+64)&~63u;
    lo=lo>=0x00400000u?2u*lo:0x00400000u+lo;
    hi=hi>=0x00400000u?2u*hi:0x00400000u+hi;
    uint32_t A=0x3E800000u+4u*sr_rsqrt_floor22(lo),B=0x3E800000u+4u*sr_rsqrt_floor22(hi);
    uint64_t a=((uint64_t)A<<4)+(uint64_t)(int64_t)sr_rsqrt_lut[x>>6][0];
    uint64_t b=((uint64_t)B<<4)+(uint64_t)(int64_t)sr_rsqrt_lut[x>>6][1];
    return ((uint32_t)((a+(((b-a)*(x&63))>>6))>>4))&~3u;
}
float sr_vfpu_rsqrt(float x){
    sr_vfpu_load();uint32_t bits;memcpy(&bits,&x,4);
    if((bits&0x7FFFFFFFu)<=0x007FFFFFu){bits=0x7F800000u|(bits&0x80000000u);memcpy(&x,&bits,4);return x;}
    if(bits>>31){bits=0xFF800001u;memcpy(&x,&bits,4);return x;}
    if((bits>>23)==255u){bits=(bits&0x007FFFFFu)?0x7F800001u:0u;memcpy(&x,&bits,4);return x;}
    int32_t exponent=(int32_t)(bits>>23)-127;
    uint32_t index=((bits+0x00800000u)>>1)&0x007FFFFFu;
    bits=sr_rsqrt_fixed(index);bits-=(uint32_t)(exponent>>1)<<23;
    memcpy(&x,&bits,4);return x;
}

static uint32_t sr_asin_quantum(uint32_t x){return x<(1u<<23)?1u:1u<<(32-23-sr_clz32(x));}
static uint32_t sr_asin_truncate(uint32_t x){return x&(0u-sr_asin_quantum(x));}
static uint32_t sr_asin_approx(uint32_t x){
    const int32_t *C=sr_asin_lut65536[x>>16];x&=0xFFFFu;
    return sr_asin_truncate((uint32_t)((((((int64_t)C[2]*x)>>16)+C[1])*x>>16)+C[0]));
}
static uint32_t sr_asin_fixed(uint32_t x){
    if(x==0)return 0;
    if(x==(1u<<23))return 1u<<30;
    uint32_t ret=sr_asin_approx(x),index=sr_asin_lut_indices[x/21u];
    /* Defense in depth: validated tables bound every index below the deltas
     * entry count; a corrupt value must not become an OOB read (#187). */
    if(index>=SR_VFPU_ASIN_DELTAS_ENTRIES)index=0;
    uint64_t deltas=sr_asin_lut_deltas[index];
    return ret+(3u-(uint32_t)((deltas>>(3u*(x%21u)))&7u))*sr_asin_quantum(ret);
}
float sr_vfpu_asin(float x){
    sr_vfpu_load();uint32_t bits;memcpy(&bits,&x,4);uint32_t sign=bits&0x80000000u;
    bits&=0x7FFFFFFFu;if(bits>0x3F800000u){bits=0x7F800001u^sign;memcpy(&x,&bits,4);return x;}
    memcpy(&x,&bits,4);bits=sr_asin_fixed((uint32_t)(int32_t)(x*8388608.0f));
    x=(float)(int32_t)bits*9.31322574615478515625e-10f;return sign?-x:x;
}

/* x is a mantissa offset in [0, 0x800000]: sr_vfpu_log2's upper knot (i+64)&~63 reaches the
 * end point 0x800000 (log2 2) for mantissas from 0x7FFFC0 up, FLT_MAX among them. On a knot
 * (x & 0xFFFF == 0) the next entry and the quadratic term carry zero weight, so the value is
 * the knot's own entry; returning it reads nothing past the 129- and 128-entry tables (#326). */
static uint32_t sr_log2_approx(uint32_t x){
    if(!(x&0xFFFFu))return sr_log2_lut65536[x>>16];
    uint32_t a=sr_log2_lut65536[(x>>16)+0],b=sr_log2_lut65536[(x>>16)+1];
    uint32_t c=sr_log2_lut65536_quadratic[x>>16];x&=0xFFFFu;
    uint64_t ret=(uint64_t)a*(0x10000u-x)+(uint64_t)b*x;
    ret+=((uint64_t)c*x*(0x10000u-x))>>40;return (uint32_t)(ret>>16);
}
float sr_vfpu_log2(float x){
    sr_vfpu_load();uint32_t bits;memcpy(&bits,&x,4);
    if((bits&0x7FFFFFFFu)<=0x007FFFFFu){bits=0xFF800000u;memcpy(&x,&bits,4);return x;}
    if(bits&0x80000000u){bits=0x7F800001u;memcpy(&x,&bits,4);return x;}
    if((bits>>23)==255u){bits=0x7F800000u+((bits&0x007FFFFFu)!=0u);memcpy(&x,&bits,4);return x;}
    uint32_t e=(bits&0x7F800000u)-0x3F800000u,i=bits&0x007FFFFFu;
    if((e>>31)&&i>=0x007FFE00u){
        float c=(float)((int32_t)(~e)>>23);return i<0x007FFEF7u?-3.05175781e-05f-c:-0.0f-c;
    }
    int d=e<0x01000000u?0:8-sr_clz32(e)-(int)(e>>31);uint32_t q=1u<<d;
    uint32_t A=sr_log2_approx(i&~63u)&(0u-q),B=sr_log2_approx((i+64)&~63u)&(0u-q);
    uint64_t a=((uint64_t)A<<6)+((uint64_t)sr_log2_lut[d][i>>6][0]-80ull)*q;
    uint64_t b=((uint64_t)B<<6)+((uint64_t)sr_log2_lut[d][i>>6][1]-80ull)*q;
    uint32_t v=(uint32_t)((a+(((b-a)*(i&63))>>6))>>6);v&=0u-q;
    bits=e^(2u*v);return (float)(int32_t)bits*1.1920928955078125e-7f;
}

/* ---- VFPU prefix application (ports of PPSSPP ApplyPrefixST / ApplyPrefixD) ---- */

static const float SR_VFPU_CONST[8] = {0.0f, 1.0f, 2.0f, 0.5f, 3.0f, 1.0f / 3.0f, 0.25f, 1.0f / 6.0f};

void sr_vread(float *r, const CpuState *s, const uint8_t *idx, int n, uint32_t prefix) {
    if (n > 4) n = 4;  /* vector lanes are at most 4; the codegen always passes <=4 */
    /* Initial lane load */
    for (int i = 0; i < n; i++)
        r[i] = s->v[idx[i]];
    if (prefix == 0xe4)  /* identity */
        return;
    /* orig[] shadows r[] so aliasing-style swizzle reads see the pre-modification value. */
    /* PPSSPP ApplyPrefixST defines out-of-width swizzles as the caller-supplied
     * invalid value (zero for ordinary ops).  Leaving these lanes uninitialized made
     * scalar compares depend on native stack contents and caused codegen/interpreter
     * divergence under legal prefix state. */
    float orig[4] = {0.0f,0.0f,0.0f,0.0f};
    for (int i = 0; i < n; i++)
        orig[i] = r[i];
    for (int i = 0; i < n; i++) {
        int regnum = (prefix >> (i * 2)) & 3;
        int absbit = (prefix >> (8 + i)) & 1;
        int constant = (prefix >> (12 + i)) & 1;
        int negate = (prefix >> (16 + i)) & 1;
        if (!constant) {
            r[i] = orig[regnum];
        } else {
            r[i] = SR_VFPU_CONST[regnum + (absbit << 2)];
        }
        /* Sign/absmask the float via a memcpy round-trip -- avoids the UB of casting
         * a float* to uint32_t* (strict-aliasing). The single-step xor with the sign
         * bit and AND with the abs mask is the same operation PPSSPP performs via
         * its FloatBits union. */
        {
            uint32_t bits;
            memcpy(&bits, &r[i], sizeof(bits));
            if (!constant && absbit)
                bits &= 0x7FFFFFFFu;
            if (negate)
                bits ^= 0x80000000u;
            memcpy(&r[i], &bits, sizeof(r[i]));
        }
    }
}

/* PPSSPP vfpu_clamp (Core/MIPS/MIPSVFPUUtils.h at 94b9086a9ef30e87c6b6774ab198c2babba40d4e),
 * PPSSPP-derived, not PSP-measured: NaN is kept, and -0.0 becomes +0.0 when lo is +0.0. */
static float sr_clamp(float x, float lo, float hi) {
    return x >= hi ? hi : (x <= lo ? lo : x);
}

void sr_vwrite(CpuState *s, const uint8_t *idx, float *d, int n, uint32_t dprefix) {
    if (dprefix) {
        for (int i = 0; i < n; i++) {
            int sat = (dprefix >> (i * 2)) & 3;
            if (sat == 1)
                d[i] = sr_clamp(d[i], 0.0f, 1.0f);
            else if (sat == 3)
                d[i] = sr_clamp(d[i], -1.0f, 1.0f);
        }
    }
    for (int i = 0; i < n; i++)
        if (!((dprefix >> (8 + i)) & 1))  /* write mask */
            s->v[idx[i]] = d[i];
}

/* ---- dispatch table (issue #45) ----
 *
 * The data structure and its lock-free primitives live in dispatch_table.h so the exact
 * production logic can be exercised host-neutrally (tests/native/dispatch_selftest.c). This file
 * owns the single live instance and the external sr_register/sr_lookup entry points that
 * the generated chunks and dispatch() call.
 *
 * Occupancy is carried in a dedicated `state` field there, independent of the key, so guest
 * code address 0 -- a real function on this zero-based image -- registers and resolves like
 * any other address. The previous `addr == 0` empty-slot sentinel (and the `addr != 0` L1
 * guard) made sr_lookup(0) impossible; see the header and the selftest. Making 0
 * representable does NOT make a *computed* transfer to 0 execute f_00000000: jr/jalr with
 * a target of 0 is a null code pointer and stops at the transfer, before dispatch is
 * entered (#1375, sr_null_code_pointer). Only static transfers reach address 0 here. */

static SrDispatchTable g_dtab;

/* Per-process counter of sr_register() calls. The generated main recomp.c compares
 * this against the expected function count emitted by codegen.py at compile time
 * to catch missing-chunk silent failures: if a chunk file's .o is missing from
 * the link (e.g. Makefile wildcard drift), its sr_register_chunk_N() never
 * executes and the count drops below the expected total. */
static uint32_t s_register_count = 0;

void sr_register(uint32_t addr, RecompFn fn) {
    if (!sr_dtab_register(&g_dtab, addr, (uintptr_t)fn)) {
        /* A full table would leave no empty slot to end a lookup's probe. */
        fprintf(stderr, "DISPATCH_TABLE_FULL: cannot register guest function 0x%08" PRIx32
                        ": the dispatch table holds its limit of %u functions\n",
                addr, (unsigned)SR_DTAB_CAPACITY);
        sr_flight_fatal(SR_FLIGHT_KIND_FATAL_DISPATCH, addr, 0u, 0u);
        fflush(stderr);
        exit(1);
    }
    s_register_count++;
    sr_code_tables_changed();
}

uint32_t sr_register_count(void) { return s_register_count; }

/* sr_lookup's found bodies (#3986), direct-mapped by address. An entry holds an address, the
 * sr_code_generation its body was read under, and the body, so one probe answers a repeated
 * target and any change to the tables retires every entry at once. Only found bodies are
 * kept: an unknown or unowned target always reads the tables and reaches its named stop.
 *
 * The cache keeps the dispatch table's concurrency contract (dispatch_table.h): lookups may
 * run at once on host worker threads, and a reader never pairs one address with another's
 * body. So each entry is a sequence lock that any thread may read or fill. The sequence only
 * ever increases: odd while a writer changes the entry, even otherwise. A writer claims the
 * entry by moving an even sequence to the next odd one (one writer at a time; a writer that
 * finds it odd, or loses the race, leaves it), stores the fields, and publishes the next even
 * sequence. A reader takes the body only when the sequence was even and unchanged across its
 * reads of the fields. A key checked before and after was not enough: two writers can bring
 * it back to its old value while the body belongs to another address (the ABA case
 * dispatch_isolation_selftest replays). The sequence cannot come back, short of 2^31 writes
 * to one entry while a reader sits between two of its loads. */
#define SR_LOOKUP_CACHE_SIZE 1024u
typedef struct {
    atomic_uint_least32_t seq;
    atomic_uint_least32_t addr;
    atomic_uint_least32_t generation;  /* 0 in an empty entry: sr_code_generation starts at 1 */
    atomic_uintptr_t fn;
} SrLookupCacheEntry;
static SrLookupCacheEntry s_lookup_cache[SR_LOOKUP_CACHE_SIZE];

/* A white-box harness may run code between a cache reader's loads (dispatch_isolation_selftest
 * replays the ABA interleaving there); empty otherwise. */
#ifndef SR_LOOKUP_CACHE_READ_STEP
#define SR_LOOKUP_CACHE_READ_STEP(step, addr) ((void)0)
#endif

RecompFn sr_lookup(uint32_t addr) {
    /* Relaxed: a hit is checked against the entry's own sequence. A miss reads the tables
     * after the acquire fence below, so it sees every change the generation it read covers. */
    const uint32_t generation =
        (uint32_t)atomic_load_explicit(&sr_code_generation, memory_order_relaxed);
    SrLookupCacheEntry *entry = &s_lookup_cache[(addr >> 2) & (SR_LOOKUP_CACHE_SIZE - 1u)];
    const uint32_t seq = (uint32_t)atomic_load_explicit(&entry->seq, memory_order_acquire);
    if ((seq & 1u) == 0u &&
        (uint32_t)atomic_load_explicit(&entry->addr, memory_order_relaxed) == addr &&
        (uint32_t)atomic_load_explicit(&entry->generation, memory_order_relaxed) == generation) {
        SR_LOOKUP_CACHE_READ_STEP(1, addr);
        const uintptr_t fn = atomic_load_explicit(&entry->fn, memory_order_relaxed);
        SR_LOOKUP_CACHE_READ_STEP(2, addr);
        atomic_thread_fence(memory_order_acquire);
        if ((uint32_t)atomic_load_explicit(&entry->seq, memory_order_relaxed) == seq)
            return (RecompFn)fn;
    }
    atomic_thread_fence(memory_order_acquire);
    /* The tables, in their order of authority. A bound runtime-placed module is the only
     * authority for its image range (src/rt/guest_interp.c): a static registration at the
     * same address belongs to some other image and must never run there. Outside every
     * bound image, only the static spans can own the fetch. */
    int in_bound_module = 0;
    RecompFn fn = sr_module_code_lookup(addr, &in_bound_module);
    if (!in_bound_module) {
        fn = (RecompFn)sr_dtab_lookup(&g_dtab, addr);
        if (fn && !sr_exec_span_owns_static_fetch(addr)) fn = NULL;
    }
    uint_least32_t held = atomic_load_explicit(&entry->seq, memory_order_relaxed);
    if (fn && (held & 1u) == 0u &&
        atomic_compare_exchange_strong_explicit(&entry->seq, &held, held + 1u,
                                                memory_order_relaxed, memory_order_relaxed)) {
        /* The odd sequence is ordered before the fields, the fields before the even one. */
        atomic_thread_fence(memory_order_release);
        atomic_store_explicit(&entry->addr, addr, memory_order_relaxed);
        atomic_store_explicit(&entry->generation, generation, memory_order_relaxed);
        atomic_store_explicit(&entry->fn, (uintptr_t)fn, memory_order_relaxed);
        atomic_store_explicit(&entry->seq, held + 2u, memory_order_release);
    }
    return fn;
}

/* Registered once from sr_register_all() before any guest thread runs; read-only after. */
static const SrGuestSymbol *s_guest_symbols;
static uint32_t s_guest_symbol_count;

void sr_guest_symbols_register(const SrGuestSymbol *table, uint32_t count) {
    s_guest_symbols = table;
    s_guest_symbol_count = count;
}

const SrGuestSymbol *sr_guest_symbol_at(uint32_t pc) {
    return sr_guest_symbol_find(s_guest_symbols, s_guest_symbol_count, pc);
}

const char *sr_guest_symbol_label(uint32_t pc, char *buf, size_t len) {
    return sr_guest_symbol_format(sr_guest_symbol_at(pc), pc, buf, len);
}

#if defined(SR_STACK_CENSUS_ENABLED)
static int sr_aot_return_is_nonlocal(void);

/* The stack census is enabled only by the opt-in codegen flag. The expected
 * address vector is generated, sorted, and immutable for the process lifetime;
 * binary search keeps the diagnostic path bounded even for large images. */
static atomic_flag s_stack_census_lock = ATOMIC_FLAG_INIT;
static const uint32_t *s_stack_census_expected;
static unsigned char *s_stack_census_observed_expected;
static uint32_t s_stack_census_expected_count;
static uint32_t s_stack_census_unobserved;
static uint32_t s_stack_census_unwrapped;
static uint64_t s_stack_census_entries;
static uint64_t s_stack_census_returns;
static uint64_t s_stack_census_excluded;
static uint64_t s_stack_census_unexpected;
static uint64_t s_stack_census_mismatches;
static uint32_t s_stack_census_first_mismatch_entry;
static uint32_t s_stack_census_first_mismatch_expected_sp;
static uint32_t s_stack_census_first_mismatch_actual_sp;
static uint32_t s_stack_census_first_mismatch_flow;
static int s_stack_census_has_mismatch;
static int s_stack_census_invalid_expected;
static int s_stack_census_tracking_unavailable;
static int s_stack_census_unobserved_known;
static int s_stack_census_armed;
static int s_stack_census_atexit_registered;
static int s_stack_census_reported;

static void sr_stack_census_lock(void) {
    while (atomic_flag_test_and_set_explicit(
        &s_stack_census_lock, memory_order_acquire)) {
    }
}

static void sr_stack_census_unlock(void) {
    atomic_flag_clear_explicit(&s_stack_census_lock, memory_order_release);
}

static int sr_stack_census_expected_matches(const uint32_t *entries,
                                           uint32_t count, uint32_t unwrapped) {
    if (count != s_stack_census_expected_count
        || unwrapped != s_stack_census_unwrapped
        || (count != 0u && (entries == NULL || s_stack_census_expected == NULL))) {
        return 0;
    }
    for (uint32_t i = 0u; i < count; i++) {
        if (entries[i] != s_stack_census_expected[i]) return 0;
    }
    return 1;
}

static uint32_t sr_stack_census_expected_index(uint32_t entry) {
    uint32_t lo = 0u;
    uint32_t hi = s_stack_census_expected_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        uint32_t value = s_stack_census_expected[mid];
        if (value < entry) lo = mid + 1u;
        else hi = mid;
    }
    return lo < s_stack_census_expected_count
        && s_stack_census_expected[lo] == entry ? lo : UINT32_MAX;
}

void sr_stack_census_begin(const uint32_t *expected_entries, uint32_t expected_count,
                           uint32_t unwrapped_count) {
    sr_stack_census_lock();
    if (s_stack_census_armed) {
        /* Generated registration can run once per cosim case. Preserve the
         * accumulated observations; a changed entry set is uncertainty, not
         * permission to silently restart the census. */
        if (!sr_stack_census_expected_matches(expected_entries, expected_count,
                                              unwrapped_count)) {
            s_stack_census_invalid_expected = 1;
        }
        sr_stack_census_unlock();
        return;
    }
    s_stack_census_expected = expected_entries;
    s_stack_census_expected_count = expected_count;
    s_stack_census_observed_expected = NULL;
    s_stack_census_unobserved = expected_count;
    /* Bodies the census cannot wrap are not expected entries (no enter can
     * observe them) but are not checked either: reported apart, PARTIAL. */
    s_stack_census_unwrapped = unwrapped_count;
    s_stack_census_unobserved_known = 1;
    s_stack_census_entries = 0u;
    s_stack_census_returns = 0u;
    s_stack_census_excluded = 0u;
    s_stack_census_unexpected = 0u;
    s_stack_census_mismatches = 0u;
    s_stack_census_has_mismatch = 0;
    s_stack_census_invalid_expected =
        (expected_count != 0u && expected_entries == NULL);
    for (uint32_t i = 0u; !s_stack_census_invalid_expected && i < expected_count; i++) {
        if ((expected_entries[i] & 3u) != 0u
            || (i != 0u && expected_entries[i - 1u] >= expected_entries[i])) {
            s_stack_census_invalid_expected = 1;
        }
    }
    if (s_stack_census_invalid_expected) {
        s_stack_census_unobserved_known = 0;
    } else if (expected_count != 0u) {
        s_stack_census_observed_expected = calloc(
            expected_count, sizeof(*s_stack_census_observed_expected));
        if (s_stack_census_observed_expected == NULL) {
            s_stack_census_tracking_unavailable = 1;
            s_stack_census_unobserved_known = 0;
        }
    }
    s_stack_census_armed = 1;
    s_stack_census_reported = 0;
    int register_atexit = !s_stack_census_atexit_registered;
    sr_stack_census_unlock();

    if (register_atexit && atexit(sr_stack_census_report) == 0) {
        sr_stack_census_lock();
        s_stack_census_atexit_registered = 1;
        sr_stack_census_unlock();
    } else if (register_atexit) {
        sr_stack_census_lock();
        s_stack_census_invalid_expected = 1;
        sr_stack_census_unlock();
    }
}

void sr_stack_census_enter(uint32_t entry) {
    sr_stack_census_lock();
    if (s_stack_census_armed) {
        s_stack_census_entries++;
        uint32_t expected_index = s_stack_census_invalid_expected
            ? UINT32_MAX : sr_stack_census_expected_index(entry);
        if (expected_index == UINT32_MAX) {
            s_stack_census_unexpected++;
        } else if (!s_stack_census_tracking_unavailable
                   && s_stack_census_observed_expected[expected_index] == 0u) {
            s_stack_census_observed_expected[expected_index] = 1u;
            s_stack_census_unobserved--;
        }
    }
    sr_stack_census_unlock();
}

void sr_stack_census_exit(uint32_t entry, uint32_t expected_sp,
                          uint32_t actual_sp, uint32_t flow_kind) {
    sr_stack_census_lock();
    if (s_stack_census_armed) {
        /* `unexpected` is counted once per invocation, at enter. */
        s_stack_census_returns++;
        if (flow_kind != 0u || sr_aot_return_is_nonlocal()) {
            /* Exception/ERET/fatal exits, and a guest return past its caller with the
             * frames it passes through, do not have a proven ordinary return
             * contract. Preserve that uncertainty as PARTIAL, never PASS. */
            s_stack_census_excluded++;
        } else if (expected_sp != actual_sp) {
            if (!s_stack_census_has_mismatch) {
                s_stack_census_has_mismatch = 1;
                s_stack_census_first_mismatch_entry = entry;
                s_stack_census_first_mismatch_expected_sp = expected_sp;
                s_stack_census_first_mismatch_actual_sp = actual_sp;
                s_stack_census_first_mismatch_flow = flow_kind;
            }
            s_stack_census_mismatches++;
        }
    }
    sr_stack_census_unlock();
}

static SrStackCensusStatus sr_stack_census_status_locked(void) {
    if (!s_stack_census_armed
        || (s_stack_census_entries == 0u && s_stack_census_returns == 0u)) {
        return SR_STACK_CENSUS_NOT_OBSERVED;
    } else if (s_stack_census_mismatches != 0u) {
        return SR_STACK_CENSUS_FAILED;
    } else if (s_stack_census_invalid_expected
        || s_stack_census_tracking_unavailable
        || !s_stack_census_unobserved_known
        || s_stack_census_unobserved != 0u
        || s_stack_census_unwrapped != 0u
        || s_stack_census_unexpected != 0u
        || s_stack_census_excluded != 0u
        || s_stack_census_entries != s_stack_census_returns) {
        return SR_STACK_CENSUS_PARTIAL;
    }
    return SR_STACK_CENSUS_COMPLETE;
}

void sr_stack_census_snapshot(SrStackCensusSummary *summary) {
    if (summary == NULL) return;
    sr_stack_census_lock();
    summary->status = sr_stack_census_status_locked();
    summary->unobserved = s_stack_census_unobserved;
    summary->unobserved_known = s_stack_census_unobserved_known;
    summary->unwrapped = s_stack_census_unwrapped;
    summary->entries = s_stack_census_entries;
    summary->returns = s_stack_census_returns;
    summary->excluded = s_stack_census_excluded;
    summary->unexpected = s_stack_census_unexpected;
    summary->mismatches = s_stack_census_mismatches;
    summary->first_mismatch_entry = s_stack_census_first_mismatch_entry;
    summary->first_mismatch_expected_sp = s_stack_census_first_mismatch_expected_sp;
    summary->first_mismatch_actual_sp = s_stack_census_first_mismatch_actual_sp;
    summary->first_mismatch_flow = s_stack_census_first_mismatch_flow;
    summary->has_mismatch = s_stack_census_has_mismatch;
    sr_stack_census_unlock();
}

SrStackCensusStatus sr_stack_census_status(void) {
    SrStackCensusSummary summary;
    sr_stack_census_snapshot(&summary);
    return summary.status;
}

void sr_stack_census_report(void) {
    uint64_t entries, returns, excluded, unexpected, mismatches;
    uint32_t unobserved, unwrapped;
    uint32_t mismatch_entry, mismatch_expected_sp, mismatch_actual_sp, mismatch_flow;
    int has_mismatch, unobserved_known;
    SrStackCensusStatus status;
    sr_stack_census_lock();
    if (!s_stack_census_armed || s_stack_census_reported) {
        sr_stack_census_unlock();
        return;
    }
    s_stack_census_reported = 1;
    unobserved = s_stack_census_unobserved;
    unobserved_known = s_stack_census_unobserved_known;
    unwrapped = s_stack_census_unwrapped;
    entries = s_stack_census_entries;
    returns = s_stack_census_returns;
    excluded = s_stack_census_excluded;
    unexpected = s_stack_census_unexpected;
    mismatches = s_stack_census_mismatches;
    has_mismatch = s_stack_census_has_mismatch;
    mismatch_entry = s_stack_census_first_mismatch_entry;
    mismatch_expected_sp = s_stack_census_first_mismatch_expected_sp;
    mismatch_actual_sp = s_stack_census_first_mismatch_actual_sp;
    mismatch_flow = s_stack_census_first_mismatch_flow;
    status = sr_stack_census_status_locked();
    sr_stack_census_unlock();

    const char *name = status == SR_STACK_CENSUS_COMPLETE ? "COMPLETE"
        : status == SR_STACK_CENSUS_PARTIAL ? "PARTIAL"
        : status == SR_STACK_CENSUS_FAILED ? "FAILED" : "NOT_OBSERVED";
    fprintf(stderr,
        "STACK_CENSUS status=%s entries=%llu returns=%llu excluded=%llu "
        "unexpected=%llu mismatches=%llu unobserved=",
        name, (unsigned long long)entries, (unsigned long long)returns,
        (unsigned long long)excluded, (unsigned long long)unexpected,
        (unsigned long long)mismatches);
    if (unobserved_known) {
        fprintf(stderr, "%u", unobserved);
    } else {
        fprintf(stderr, "unknown");
    }
    fprintf(stderr, " unwrapped=%u\n", unwrapped);
    fflush(stderr);
    if (has_mismatch) {
        fprintf(stderr,
            "STACK_CENSUS first_mismatch entry=0x%08x expected_sp=0x%08x "
            "actual_sp=0x%08x flow=%u\n",
            mismatch_entry, mismatch_expected_sp, mismatch_actual_sp, mismatch_flow);
        fflush(stderr);
    }
}
#endif

#define MISS_HASH_SIZE 128
/* `used` marks a filled slot: guest address 0 is a real miss target on a zero-based image
 * (#1375), so the target cannot double as the empty-slot sentinel. */
typedef struct { uint32_t target; uint32_t pc; uint32_t ra; uint8_t used; } DispatchMissEntry;
static DispatchMissEntry g_miss_table[MISS_HASH_SIZE];
static int g_miss_count = 0;

static void dump_dispatch_misses(void) {
    if (g_miss_count == 0) return;
    fprintf(stderr, "\n--- UNIQUE DISPATCH MISSES SUMMARY (%d entries) ---\n", g_miss_count);
    for (int i = 0; i < MISS_HASH_SIZE; i++) {
        if (g_miss_table[i].used) {
            fprintf(stderr, "  target=0x%08" PRIx32 " pc=0x%08" PRIx32 " ra=0x%08" PRIx32 "\n",
                    g_miss_table[i].target, g_miss_table[i].pc, g_miss_table[i].ra);
        }
    }
    fprintf(stderr, "--- END UNIQUE DISPATCH MISSES SUMMARY ---\n\n");
    fflush(stderr);
}

/* TD-27 stale redirect (see src/rt/stale_code.h "Dispatch hook"): run the
 * guest bytes through the existing single-step interpreter instead of a
 * stale registered AOT body, until return to the caller. Shared by the
 * AOT-hit redirect below and the ordinary miss path so both tiers handle
 * the interpreter result identically (AOT_HANDOFF/CALL_RETURN return;
 * EXCEPTION/ERET clear flow and recurse; any reject propagates to the
 * fail-closed wrapper). */
/* How dispatch_call_aot completes the TAIL chain (#855) of the body it ran. */
#define SR_DRAIN_SEGMENT 0  /* a computed step: only its direct successors (see recomp.h) */
#define SR_DRAIN_CHAIN 1    /* a public dispatch or CALL: the whole chain */

static int dispatch_try_with_boundary(
    CpuState *s,
    uint32_t target,
    const SrGuestInterpCallBoundary *call_boundary,
    int drain);

static const char *dispatch_semantic_boundary_name(SrGuestInterpResult result) {
    switch (result) {
    case SR_GUEST_INTERP_HOST_STACK_EXHAUSTED: return "host-fiber-stack-exhausted";
    case SR_GUEST_INTERP_HOST_STACK_BOUNDS_UNAVAILABLE:
        return "host-fiber-stack-bounds-unavailable";
    case SR_GUEST_INTERP_NOT_EXECUTABLE: return "target-not-executable";
    case SR_GUEST_INTERP_MISALIGNED_PC: return "misaligned-control-target";
    case SR_GUEST_INTERP_FETCH_BOUNDARY: return "incomplete-executable-span";
    case SR_GUEST_INTERP_UNSUPPORTED: return "unsupported-interpreter-form";
    case SR_GUEST_INTERP_MEMORY_FAULT: return "invalid-guest-memory-access";
    case SR_GUEST_INTERP_MISALIGNED_DATA: return "misaligned-guest-memory-access";
    case SR_GUEST_INTERP_FLOW_FATAL: return "invalid-control-flow";
    case SR_GUEST_INTERP_NULL_CODE_POINTER: return "null-code-pointer";
    default: return "interpreter-rejection";
    }
}

/* A guest CALL into an AOT body is a nested native C call, so the host stack grows with the
 * guest call depth (TAIL transfers do not nest: see the TAIL protocol in recomp.h, #855).
 * Stop adding frames while 128 KiB remain: 64 KiB for the frame that is
 * about to be entered (generated functions carry no local arrays, so their frames are
 * small; the deepest measured runtime chain, the ATRAC3+ decoder on a malformed frame
 * with its logging, used under 20 KiB) and 64 KiB for the boundary report and the
 * unwind back to the scheduler. Measured on the production 64 MiB fiber by the
 * dispatch-isolation selftest, which records the remaining bytes at the stop. */

/* The one host-stack measurement: 0 with the remaining bytes when another frame fits (0 bytes
 * when the scheduler is off and there is nothing to bound), or the named boundary's result. */
static int dispatch_host_stack_measure(size_t *remaining_out) {
    size_t remaining = 0;
    *remaining_out = 0;
    if (!sr_sched_on) return 0;
    if (!sr_dispatch_host_stack_remaining || !sr_dispatch_host_stack_remaining(&remaining))
        return SR_GUEST_INTERP_HOST_STACK_BOUNDS_UNAVAILABLE;
    if (remaining < SR_DISPATCH_STACK_SAFETY_MARGIN)
        return SR_GUEST_INTERP_HOST_STACK_EXHAUSTED;
    *remaining_out = remaining;
    return 0;
}

static int dispatch_host_stack_preflight(void) {
    size_t remaining;
    return dispatch_host_stack_measure(&remaining);
}

static const char *dispatch_validated_boundary_name(const char *boundary) {
    if (!boundary || !boundary[0]) return "interpreter-rejection";
    /* The player accepts only [a-z0-9-] names; never write one it would drop. */
    for (const char *c = boundary; *c; c++) {
        if (!((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '-')) {
            return "interpreter-rejection";
        }
    }
    return boundary;
}

/* Only a stop with an open tracker carries an issue number. */
static void dispatch_record_semantic_stop_issue(const char *boundary, unsigned issue) {
    if (!boundary || !boundary[0]) return;
#if defined(_WIN32)
    const wchar_t *path = _wgetenv(L"SR_BOOT_EVENT_FILE");
#else
    const char *path = getenv("SR_BOOT_EVENT_FILE");
#endif
    if (!path || !path[0]) return;
    /* No stdio stream: a stop for want of host memory (AOT_RETURN_TRACKING_UNAVAILABLE) must
     * not need memory to say so. */
    /* Start a relayed event on its own line even after partial game output (#3750). */
    const int relayed = nk_shared_output_relayed_env();
    char line[192];
    const char *name = dispatch_validated_boundary_name(boundary);
    const int length = issue
        ? snprintf(line, sizeof line, "%sBOOT_EVENT phase=stop reason=semantic-boundary boundary=%s issue=%u\n",
                   relayed ? "\n" : "", name, issue)
        : snprintf(line, sizeof line, "%sBOOT_EVENT phase=stop reason=semantic-boundary boundary=%s\n",
                   relayed ? "\n" : "", name);
    if (length <= 0 || (size_t)length >= sizeof line) return;
#if defined(_WIN32)
    /* The player's path comes in a Unicode environment (sched_record_deadlock_stop). */
    const int events = relayed ? 2 : _wopen(path, _O_WRONLY | _O_APPEND | _O_CREAT | _O_BINARY,
                              _S_IREAD | _S_IWRITE);
    if (events < 0) return;
    (void)_write(events, line, (unsigned)length);
    if (!relayed) (void)_close(events);
#else
    const int events = relayed ? STDERR_FILENO : open(path, O_WRONLY | O_APPEND | O_CREAT, 0666);
    if (events < 0) return;
    const ssize_t written = write(events, line, (size_t)length);
    (void)written;
    if (!relayed) (void)close(events);
#endif
}

static void dispatch_record_semantic_stop(const char *boundary) {
    dispatch_record_semantic_stop_issue(boundary, 0u);
}

/* One stop has one name, its first (#5913). A stop whose fatal flow is still pending returns
 * through every caller, and an interpreted caller's dispatch sees that flow as a rejection of
 * its own. The name noted here belongs to exactly that flow: its state and its target. Once
 * the flow is cleared, or another one is raised, the next stop is named and recorded again. */
static struct {
    const CpuState *state;
    uint32_t target;
    const char *boundary;
} s_pending_stop;

static void dispatch_note_pending_stop(const CpuState *s, const char *boundary) {
    if (s->flow_kind != SR_FLOW_FATAL) return;
    s_pending_stop.state = s;
    s_pending_stop.target = s->flow_target;
    s_pending_stop.boundary = boundary;
}

static const char *dispatch_pending_stop_name(const CpuState *s) {
    return s->flow_kind == SR_FLOW_FATAL && s_pending_stop.state == s &&
                   s_pending_stop.target == s->flow_target
               ? s_pending_stop.boundary : NULL;
}

static void dispatch_report_host_stack_boundary(int result) {
    const char *boundary = dispatch_semantic_boundary_name((SrGuestInterpResult)result);
    if (result == SR_GUEST_INTERP_HOST_STACK_EXHAUSTED) {
        fprintf(stderr,
                "SEMANTIC_BOUNDARY: %s; guest execution exceeded the runtime's host "
                "fiber stack budget and stopped; this call depth is not supported yet.\n",
                boundary);
    } else {
        fprintf(stderr,
                "SEMANTIC_BOUNDARY: %s; guest execution stopped because the runtime "
                "could not verify its host fiber stack bounds; this path is not "
                "supported yet.\n",
                boundary);
    }
    fflush(stderr);
    /* TAIL transfers do not consume host stack (#855); this boundary bounds guest
     * CALL depth, dispatched or direct (sr_host_stack_entry_slow), and interpreter<->AOT
     * crossings, which do nest. */
    dispatch_record_semantic_stop_issue(boundary, 0u);
}

/* A generated body that makes direct calls found its frame outside sr_host_stack_window
 * (SR_HOST_STACK_CHECK, recomp.h): take the dispatcher's measurement. Exhausted or unknown
 * bounds stop exactly as a dispatched transfer does. Otherwise refill the window so the frames
 * that still leave the reserve pass without asking.
 *
 * `here - remaining` is the stack's low end as seen from this function's frame, and this
 * function always reaches the measurement through the same frames: a frame below `low` would
 * have measured under the margin here, so the window never passes a frame the measurement
 * would stop, and the frame that asked always lies inside the refilled window. The window's
 * top is the running stack's own high end (or, when that is unknown, the asking frame), never
 * an estimate, so a frame on another live stack cannot fall inside it. A fiber switch
 * therefore costs one call here, at the first checked entry after it. */
__attribute__((noinline, cold))
void sr_host_stack_entry_slow(uint32_t entry, uintptr_t frame) {
    size_t remaining;
    int result = dispatch_host_stack_measure(&remaining);
    if (result < 0) {
        dispatch_report_host_stack_boundary(result);
        sr_flight_fatal(SR_FLIGHT_KIND_FATAL_DISPATCH, entry, 0u, 0u);
        fflush(stderr);
        exit(1);
    }
    if (remaining == 0) return;   /* scheduler off: no bound, and nothing cached */
    uintptr_t here = (uintptr_t)__builtin_frame_address(0);
    uintptr_t low = here - remaining + SR_DISPATCH_STACK_SAFETY_MARGIN;
    uintptr_t top = frame;
    uintptr_t stack_top;
    if (sr_dispatch_host_stack_top && sr_dispatch_host_stack_top(&stack_top) && stack_top > top)
        top = stack_top;
    sr_host_stack_window.low = low;
    sr_host_stack_window.span = top - low;
}

/* Computed transfers and guest address 0 (#1375).
 *
 * A jr/jalr whose target register holds 0 is a null code pointer, on every image. On a
 * zero-based image the module's offset-0 function also has guest address 0, but a guest
 * can only reach it through a static transfer (j/jal, a branch, the module entry), never
 * through a pointer: tools/codegen.py refuses a zero-based relocatable module whose
 * relocations take the address of its offset 0, so no code pointer to it can exist. The
 * check therefore sits at the computed transfer itself (the generated jr/jalr sites call
 * sr_null_code_pointer, the interpreter returns SR_GUEST_INTERP_NULL_CODE_POINTER), before
 * its link write and delay slot, and the dispatch table and dispatch core stay keyed on
 * the address alone. On hardware the fetch from address 0 faults; here the run stops. */
static void dispatch_record_null_code_pointer(void) {
    fprintf(stderr, "  SEMANTIC_BOUNDARY: null-code-pointer; not supported yet\n");
    dispatch_record_semantic_stop_issue("null-code-pointer", 0u);
    dump_dispatch_trace();
}

static void dispatch_report_null_code_pointer(const CpuState *s, uint32_t transfer_pc) {
    fprintf(stderr,
            "NULL_CODE_POINTER: computed transfer at 0x%08" PRIx32 " targets 0x00000000 "
            "ra=0x%08" PRIx32 " sp=0x%08" PRIx32 " uid=0x%" PRIx32 "\n",
            transfer_pc, s->r[31], s->r[29], sched_current_uid());
    dispatch_record_null_code_pointer();
}

/* A dispatch target that a normalization below would turn into address 0 (#1375): the
 * kernel-RAM rebase (0x08000000), a segment strip of a kernel-segment alias, or a late
 * import resolving to such an alias. Each is address 0 with offset or segment bits set,
 * which the PSP faults on as it does on 0, and on a zero-based image the offset-0 function
 * would otherwise run in its place. The report names the original target. */
static int dispatch_report_normalized_null(const CpuState *s, uint32_t target,
                                           const char *normalization) {
    fprintf(stderr,
            "NULL_CODE_POINTER: dispatch to 0x%08" PRIx32 " normalizes (%s) to 0x00000000; "
            "pc=0x%08" PRIx32 " ra=0x%08" PRIx32 " sp=0x%08" PRIx32 " uid=0x%" PRIx32 "\n",
            target, normalization, s->pc, s->r[31], s->r[29], sched_current_uid());
    dispatch_record_null_code_pointer();
    return SR_GUEST_INTERP_NULL_CODE_POINTER;
}

/* A dispatch to address 0 on an image with no code there (dispatch_try_with_boundary).
 * The dispatch carries no transfer pc; s->pc is only what the caller last wrote. */
static void dispatch_report_null_dispatch(const CpuState *s) {
    fprintf(stderr,
            "NULL_CODE_POINTER: dispatch to 0x00000000, where no code is registered; "
            "pc=0x%08" PRIx32 " ra=0x%08" PRIx32 " sp=0x%08" PRIx32 " uid=0x%" PRIx32 "\n",
            s->pc, s->r[31], s->r[29], sched_current_uid());
    dispatch_record_null_code_pointer();
}

void sr_null_code_pointer(CpuState *s, uint32_t transfer_pc) {
    dispatch_report_null_code_pointer(s, transfer_pc);
    sr_flight_fatal(SR_FLIGHT_KIND_FATAL_DISPATCH, 0u, transfer_pc, 0u);
    fflush(stderr);
    exit(1);
}

/* SR_NULL_PAGE_GUARD (recomp.h). `function` is the translated body that made the access:
 * a load carries no guest pc, and s->pc is only as fresh as the last return. */
void sr_null_data_pointer(uint32_t address, const char *function) {
    fprintf(stderr,
            "NULL_DATA_POINTER: %s accessed guest 0x%08" PRIx32 ", below the PSP's first mapped "
            "address ra=0x%08" PRIx32 " sp=0x%08" PRIx32 " uid=0x%" PRIx32 "\n",
            function, address, s_cpu ? s_cpu->r[31] : 0u, s_cpu ? s_cpu->r[29] : 0u,
            sched_current_uid());
    fprintf(stderr, "  SEMANTIC_BOUNDARY: null-data-pointer; not supported yet\n");
    dispatch_record_semantic_stop_issue("null-data-pointer", 0u);
    dump_dispatch_trace();
    sr_flight_fatal(SR_FLIGHT_KIND_FATAL_DISPATCH, 0u, address, 0u);
    fflush(stderr);
    exit(1);
}

void sr_null_return_address(CpuState *s) {
    fprintf(stderr,
            "NULL_CODE_POINTER: jr $ra returns to 0x00000000 sp=0x%08" PRIx32 " uid=0x%" PRIx32
            " (generated code; the dispatch trace below names the function)\n",
            s->r[29], sched_current_uid());
    dispatch_record_null_code_pointer();
    sr_flight_fatal(SR_FLIGHT_KIND_FATAL_DISPATCH, 0u, 0u, 0u);
    fflush(stderr);
    exit(1);
}

/* A guest-held code pointer of 0 that reaches a host entry (#1375): a thread created with
 * entry 0, or a callback registered with function 0. The kernel accepts both today
 * (unmeasured on the PSP); the fault comes when the entry is fetched, so the stop sits at
 * the entry, before guest state changes. A loader-known entry is not a code pointer and
 * never comes here: a zero-based image's module_start at offset 0 runs like any address. */
void sr_null_code_entry(CpuState *s, const char *owner) {
    fprintf(stderr,
            "NULL_CODE_POINTER: %s entry 0x00000000 ra=0x%08" PRIx32 " sp=0x%08" PRIx32
            " uid=0x%" PRIx32 "\n",
            owner && owner[0] ? owner : "guest", s->r[31], s->r[29], sched_current_uid());
    dispatch_record_null_code_pointer();
    sr_flight_fatal(SR_FLIGHT_KIND_FATAL_DISPATCH, 0u, 0u, 0u);
    fflush(stderr);
    exit(1);
}

/* SR_HOST_RETURN_PC must never name code (recomp.h). */
_Static_assert(SR_HOST_RETURN_PC != 0u && (SR_HOST_RETURN_PC & 3u) == 0u,
               "SR_HOST_RETURN_PC is a nonzero, word-aligned return address");
_Static_assert((SR_HOST_RETURN_PC & SR_DISPATCH_VFPU_MASK) != SR_DISPATCH_VFPU_TAG,
               "SR_HOST_RETURN_PC lies outside the VFPU fallback tag window");
_Static_assert(SR_PHYS(SR_HOST_RETURN_PC) >= SR_GUEST_RAM_END,
               "no dispatch normalization maps SR_HOST_RETURN_PC into the guest arena");

/* SR_CODE_CAPTURE=<folder> (#1933): a game may copy code into its BSS or heap and call it, and
 * no translation covers that code. When such a call stops as not-executable, write the bytes
 * around the target to the folder (the title's private folder) for tools/code_capture.py, whose
 * translation a later build binds only while memory holds the same code. The stop itself is
 * unchanged. Capture the declared slot or up to SR_CODE_CAPTURE_REACH bytes on each side.
 * The file format is documented in tools/code_capture.py. */
#define SR_CODE_CAPTURE_REACH 0x10000u
#define SR_CODE_CAPTURE_HEADER 32u
static char s_code_capture_last[64];   /* the last capture's file name (the self-test reads it) */
static const SrModuleSpan *s_capture_slots;
static uint32_t s_capture_slot_count;

void sr_code_capture_slots_register(const SrModuleSpan *slots, uint32_t count) {
    s_capture_slots = slots;
    s_capture_slot_count = count;
}

/* Never cross static code or a loaded program file. A whole slot can include
 * an earlier capture's code, but the missed target itself must be unowned. */
static int code_capture_word_free(uint32_t address, int whole_slot) {
    return address >= SR_RAM_BASE && SR_PHYS(address) == address && sr_inrange_n(address, 4u) &&
           !(whole_slot ? sr_exec_span_owns_static_fetch(address) : sr_exec_span_owns_fetch(address)) &&
           (sr_module_code_fetch_authority(address) < 0 || sr_module_code_capture_covers(address));
}

static void code_capture_put32(unsigned char *out, uint32_t value) {
    for (unsigned b = 0; b < 4u; b++) out[b] = (unsigned char)(value >> (8u * b));
}

static void code_capture_note(uint32_t target, uint32_t pc, uint32_t ra) {
    const char *folder = getenv("SR_CODE_CAPTURE");
    if (!folder || !folder[0]) return;
    if ((target & 3u) != 0u || !code_capture_word_free(target, 0)) {
        if (sr_module_code_fetch_authority(target) >= 0 && !sr_module_code_capture_covers(target)) {
            fprintf(stderr, "  CODE_CAPTURE: a capture at 0x%08" PRIx32
                    " cannot bind because it overlaps a loaded program file.\n", target);
            return;
        }
        fprintf(stderr, "  CODE_CAPTURE: none; 0x%08" PRIx32 " is not unowned main RAM\n", target);
        return;
    }
    uint32_t start = target - SR_CODE_CAPTURE_REACH, end = target + SR_CODE_CAPTURE_REACH;
    int whole_slot = 0;
    for (uint32_t i = 0; i < s_capture_slot_count; i++) {
        const SrModuleSpan *slot = &s_capture_slots[i];
        if (slot->start <= target && target < slot->end) {
            start = slot->start;
            end = slot->end;
            whole_slot = 1;
            break;
        }
    }
    uint32_t lo = target, hi = target + 4u;
    while (lo > start && code_capture_word_free(lo - 4u, whole_slot)) lo -= 4u;
    while (hi < end && code_capture_word_free(hi, whole_slot)) hi += 4u;
    uint32_t size = hi - lo;
    unsigned char *file = (unsigned char *)malloc(SR_CODE_CAPTURE_HEADER + (size_t)size);
    if (!file || !sr_guest_copy_in(file + SR_CODE_CAPTURE_HEADER, lo, size)) {
        free(file);
        fprintf(stderr, "  CODE_CAPTURE: failed; cannot read [0x%08" PRIx32 ",0x%08" PRIx32 ")\n",
                lo, hi);
        return;
    }
    memcpy(file, "NKCODE01", 8u);
    const uint32_t fields[6] = { lo, size, target, pc, ra, 0u };
    for (unsigned i = 0; i < 6u; i++) code_capture_put32(file + 8u + 4u * i, fields[i]);
    snprintf(s_code_capture_last, sizeof s_code_capture_last,
             "code_capture_%08" PRIx32 "_%016" PRIx64 ".nkcap", target,
             sr_module_code_fnv1a64(file + SR_CODE_CAPTURE_HEADER, size));
    char path[4096], partial[4096 + 8];
    int written = 0, exists = 0;
    if ((size_t)snprintf(path, sizeof path, "%s/%s", folder, s_code_capture_last) < sizeof path) {
        FILE *old = fopen(path, "rb");
        if (old) {
            exists = 1;
            fclose(old);
        } else {
            snprintf(partial, sizeof partial, "%s.part", path);
            FILE *out = fopen(partial, "wb");
            if (out) {
                written = fwrite(file, 1u, SR_CODE_CAPTURE_HEADER + (size_t)size, out) ==
                          SR_CODE_CAPTURE_HEADER + (size_t)size;
                written = (fclose(out) == 0) && written && rename(partial, path) == 0;
                if (!written) remove(partial);
            }
        }
    }
    free(file);
    if (exists || written)
        fprintf(stderr, "  CODE_CAPTURE: %s %s [0x%08" PRIx32 ",0x%08" PRIx32 ") target=0x%08" PRIx32
                "; translate it with tools/code_capture.py\n",
                exists ? "already holds" : "wrote", s_code_capture_last, lo, hi, target);
    else
        fprintf(stderr, "  CODE_CAPTURE: failed; cannot write %s to the SR_CODE_CAPTURE folder\n",
                s_code_capture_last);
}

/* The same call, dispatched again under the frames it already has: exception or ERET flow
 * its code raised. The boundary says so, because the frames below still hold the call's
 * entry $sp and a body entered here is not a host entry's own (#2172). */
/* A computed tail step whose body is not entered by the step's own first dispatch, or is interpreted:
 * the call's record does not say what the host stack holds below it. */
static void dispatch_step_unmark(const SrGuestInterpCallBoundary *call_boundary, int drain) {
    SrAotReturnBoundary *call = sr_aot_return_boundary_top;
    if (__builtin_expect(sr_resume_build, 0) && call_boundary == NULL && drain == SR_DRAIN_SEGMENT && call != NULL)
        call->flags &= ~(call->flags & SR_BOUNDARY_COMPUTED
                             ? SR_BOUNDARY_CALLEE | SR_BOUNDARY_TAIL | SR_BOUNDARY_COMPUTED : 0u);
}

static int dispatch_again_for_flow(
    CpuState *s,
    uint32_t target,
    const SrGuestInterpCallBoundary *call_boundary,
    int drain) {
    dispatch_step_unmark(call_boundary, drain);
    if (call_boundary == NULL) return dispatch_try_with_boundary(s, target, NULL, drain);
    SrGuestInterpCallBoundary again = *call_boundary;
    again.redispatch = 1u;
    return dispatch_try_with_boundary(s, target, &again, drain);
}

/* SR_STOP_AT_FLOOR (#3910): a run that is to prove it executes only generated code ends here,
 * before the interpreter's first instruction. dispatch_run_interp is its only way in. */
static void dispatch_stop_at_floor(const CpuState *s, uint32_t target) {
    static int s_stop = -1;
    if (s_stop < 0) {
        const char *value = getenv("SR_STOP_AT_FLOOR");
        s_stop = value && value[0] && strcmp(value, "0") != 0;
    }
    if (!s_stop) return;
    fprintf(stderr,
            "INTERP_FLOOR_STOP: entry=0x%08" PRIx32 " reason=%s ra=0x%08" PRIx32
            " uid=0x%" PRIx32 "; stopped by SR_STOP_AT_FLOOR\n",
            target, sr_exec_entry_reason(), s->r[31], sched_current_uid());
    sr_flight_fatal(SR_FLIGHT_KIND_FATAL_DISPATCH, target, 0u, 0u);
    fflush(stderr);
    exit(1);
}

static int dispatch_run_interp(
    CpuState *s,
    uint32_t target,
    const SrGuestInterpCallBoundary *call_boundary,
    int drain) {
    dispatch_stop_at_floor(s, target);
    SrGuestInterpFault fault;
    dispatch_step_unmark(call_boundary, drain);
    /* A guest export called by the import dispatcher can start here without a site record. */
    if (sr_interp_linked_call && call_boundary && !call_boundary->site_boundary &&
        !call_boundary->continuation && !call_boundary->redispatch)
        sr_interp_linked_call(s);
    if (__builtin_expect(sr_resume_build, 0) && sr_aot_return_boundary_top != NULL &&
        (sr_aot_return_boundary_top->flags & SR_BOUNDARY_CALLEE) == 0u) {
        sr_aot_return_boundary_top->callee = target;
        sr_aot_return_boundary_top->flags |= SR_BOUNDARY_INTERPRETED;
    }
    /* Without a call boundary, a segment drain's run is a TAIL step (dispatch_tail_step): it
     * leaves its handoff to the drain it runs in, as a native body does (#1935). */
    SrGuestInterpResult interp_result = call_boundary
        ? sr_guest_interp_run_with_boundary(s, target, call_boundary, &fault)
        : drain == SR_DRAIN_SEGMENT ? sr_guest_interp_run_tail_step(s, target, &fault)
        : sr_guest_interp_run(s, target, &fault);
    /* The COSIM guest lane refused an import under one of the interpreter's transfers: the
     * run stopped with that refusal's fatal flow, which goes back to the lane's entry. Its
     * result says so however the run ended (a handoff that returned with the flow pending
     * included), as dispatch_after_aot does for a native body, and it is not a rejection of
     * the guest code, so nothing is reported or recorded as one (#2196). */
    if (sr_dispatch_unwind_requested && s->flow_kind == SR_FLOW_FATAL) {
        return SR_GUEST_INTERP_FLOW_FATAL;
    }
    if (interp_result == SR_GUEST_INTERP_AOT_HANDOFF ||
        interp_result == SR_GUEST_INTERP_CALL_RETURN) {
        return (int)interp_result;
    }
    if (interp_result == SR_GUEST_INTERP_EXCEPTION ||
        interp_result == SR_GUEST_INTERP_ERET) {
        uint32_t flow_target = s->flow_target;
        sr_cpu_clear_flow(s);
        return dispatch_again_for_flow(s, flow_target, call_boundary, drain);
    }
    if (interp_result == SR_GUEST_INTERP_NULL_CODE_POINTER) {
        dispatch_report_null_code_pointer(s, fault.pc);
        return (int)interp_result;
    }
    if (interp_result == SR_GUEST_INTERP_RETURN_TARGET_MISMATCH) {
        /* An interpreted callee returned past its call (#2016), as a native callee of a
         * dispatch-owned boundary does: the same named stop (sr_aot_return_boundary_end). */
        const uint32_t resume_pc = call_boundary != NULL ? call_boundary->resume_pc : 0u;
        if (resume_pc == SR_HOST_RETURN_PC) {
            fprintf(stderr,
                    "SEMANTIC_BOUNDARY: AOT_RETURN_TARGET_MISMATCH: a host-entered guest body "
                    "returned to 0x%08" PRIx32 " instead of the host (interpreted jr $ra at "
                    "0x%08" PRIx32 "); stopping\n",
                    fault.address, fault.pc);
        } else {
            fprintf(stderr,
                    "SEMANTIC_BOUNDARY: AOT_RETURN_TARGET_MISMATCH: linked call at 0x%08" PRIx32
                    " resumed at 0x%08" PRIx32 " but its guest jr $ra target was 0x%08" PRIx32
                    " (interpreted jr $ra at 0x%08" PRIx32 "); stopping before the AOT "
                    "continuation\n",
                    resume_pc - 8u, resume_pc, fault.address, fault.pc);
        }
        dispatch_record_semantic_stop_issue("aot-return-target-mismatch", 0u);
        s->flow_kind = SR_FLOW_FATAL;
        s->flow_target = fault.address;
        dispatch_note_pending_stop(s, "aot-return-target-mismatch");
        return (int)interp_result;
    }
    fprintf(stderr,
            "  INTERP_REJECT: target=0x%08" PRIx32 " result=%s fault_pc=0x%08" PRIx32 " "
            "opcode=%s0x%08" PRIx32 " address=0x%08" PRIx32 "\n",
            target, sr_guest_interp_result_name(interp_result), fault.pc,
            fault.opcode_valid ? "" : "unavailable/", fault.opcode, fault.address);
    /* The flow of a stop that already has its name: this result is only a detail of it. */
    const char *first = interp_result == SR_GUEST_INTERP_FLOW_FATAL
        ? dispatch_pending_stop_name(s) : NULL;
    if (first != NULL) {
        fprintf(stderr, "  STOP_DETAIL: %s; this stop is already named %s\n",
                dispatch_semantic_boundary_name(interp_result), first);
        dump_dispatch_trace();
        return (int)interp_result;
    }
    fprintf(stderr, "  SEMANTIC_BOUNDARY: %s; not supported yet\n",
            dispatch_semantic_boundary_name(interp_result));
    /* mfic and mtic (Allegrex SPECIAL2 0x24 and 0x26: rt, and one rd field) reach the CPU's
     * interrupt-enable word. PSP-CPU-EDGES-001 measured it in kernel mode: one state with
     * Status.IE, and with sceKernelCpuSuspendIntr. It stays unmodelled: the runtime runs no
     * kernel-mode program and holds no privilege for a thread, so a game that ran into data
     * would change its interrupt state silently. What a PSP does in user mode is not measured. */
    if (fault.opcode_valid && (fault.opcode & 0xFFE007FDu) == 0x70000024u)
        fprintf(stderr,
                "  INTERRUPT_WORD: %s at 0x%08" PRIx32 " is kernel code's access to the "
                "interrupt-enable word, measured (PSP-CPU-EDGES-001) but not modelled\n",
                (fault.opcode & 2u) ? "mtic" : "mfic", fault.pc);
    if (interp_result == SR_GUEST_INTERP_NOT_EXECUTABLE) {
        const char *module_name = NULL;
        uint32_t link_pc = 0u;
        if (sr_module_code_non_code(fault.pc, &module_name, &link_pc))
            fprintf(stderr,
                    "  NON_CODE_WITHDRAWN: 0x%08" PRIx32 " is %s@0x%08" PRIx32 ", in a span the build "
                    "withdrew as non-code (its code section holds data there); a wrong "
                    "withdrawal is a translator bug\n",
                    fault.pc, module_name, link_pc);
        code_capture_note(fault.pc, s->pc, s->r[31]);
    }
    dispatch_record_semantic_stop(dispatch_semantic_boundary_name(interp_result));
    dispatch_note_pending_stop(s, dispatch_semantic_boundary_name(interp_result));
    dump_dispatch_trace();
    return (int)interp_result;
}

/* A stop of the linked-call tracking itself: raises its fatal flow and records its name for the
 * launcher. A flow that is fatal already belongs to a stop with a name: the records it discarded
 * (sr_aot_return_boundary_discard_to_floor) are missed again by every enclosing call on the way
 * out, and that is the same stop. */
static void aot_return_stop(CpuState *s, const char *boundary, uint32_t call_pc) {
    if (s->flow_kind == SR_FLOW_FATAL) return;
    dispatch_record_semantic_stop_issue(boundary, 0u);
    s->flow_kind = SR_FLOW_FATAL;
    s->flow_target = call_pc;
    dispatch_note_pending_stop(s, boundary);
}

static SrAotReturnBoundary *sr_aot_return_boundaries;
static size_t sr_aot_return_boundary_depth;
static size_t sr_aot_return_boundary_capacity;
static size_t sr_aot_return_boundary_floor;
/* Scopes open on the running fiber (sr_aot_return_boundary_scope_begin). The floor alone does
 * not show one opened before the fiber's first call record. */
static size_t sr_aot_return_boundary_scopes_live;
static SrAotReturnBoundaryScope *active_scope;
static uint32_t guest_stack_top;

/* Only linked calls supply these pairs. The guest saves the registers itself (#4937). */
typedef struct SrSuspendedStack {
    struct SrSuspendedStack *next;
    CpuState *state;
    size_t count;
    uint32_t min_sp, max_sp;  /* bounds on saved resume SPs from here to the end */
    struct { uint32_t pc, sp; } calls[];  /* outermost first, like the live records */
} SrSuspendedStack;

static SrSuspendedStack *suspended;
static void retire_reused_stack(CpuState *s);

static void drop_stack(SrSuspendedStack **link) {
    SrSuspendedStack *old = *link;
    *link = old->next;
    if (!suspended) sr_interp_linked_call = NULL;
    free(old);
}

/* Remember distinct links until this unchecked call ends. The guest may
 * overwrite the instruction even in the delay slot of its return. */
typedef struct SrPcRead {
    struct SrPcRead *next;
    uint32_t link;
} SrPcRead;

void sr_note_pc_read(const CpuState *s, uint32_t link) {
    SrAotReturnBoundary *call = sr_aot_return_boundary_top;
    if (!call || call->state != s || call->has_resume_pc ||
        sr_aot_return_boundary_depth <= sr_aot_return_boundary_floor) return;
    for (SrPcRead *p = call->pc_reads; p; p = p->next)
        if (p->link == link) return;
    SrPcRead *p = malloc(sizeof(*p));
    if (!p) sr_tail_fatal("pc-read-tracking-unavailable", link);
    *p = (SrPcRead){call->pc_reads, link};
    call->pc_reads = p;
}

static int finish_pc_reads(SrAotReturnBoundary *call) {
    int found = 0;
    while (call->pc_reads) {
        SrPcRead *p = call->pc_reads;
        if (p->link == (uint32_t)call->observed_target) found = 1;
        call->pc_reads = p->next;
        free(p);
    }
    return found;
}

static void discard_pc_reads(SrAotReturnBoundary *calls, size_t depth, size_t keep) {
    if (!calls) return;
    while (depth > keep) finish_pc_reads(&calls[--depth]);
}

void sr_aot_return_boundaries_reset(void) {
    discard_pc_reads(sr_aot_return_boundaries, sr_aot_return_boundary_depth, 0u);
#ifdef SR_VERIFY
    sr_verify_abandon("boundary-reset");
#endif
    while (suspended) drop_stack(&suspended);
    sr_aot_return_boundary_depth = 0u;
    sr_aot_return_boundary_top = NULL;
    sr_aot_return_boundary_floor = 0u;
    sr_aot_return_boundary_scopes_live = 0u;
    active_scope = NULL;
    guest_stack_top = 0u;
    sr_inline_calls.count = 0u;
    sr_tail_drains_live = 0u;
    sr_tail_drain_body = 0u;
}

void sr_aot_return_boundary_stack_swap(SrAotReturnBoundaryStack *other) {
    if (!other) return;
#ifdef SR_VERIFY
    sr_verify_note_preempt("stack-swap");
#endif
    SrAotReturnBoundaryStack active = {
        sr_aot_return_boundaries,
        sr_aot_return_boundary_depth,
        sr_aot_return_boundary_capacity,
        sr_aot_return_boundary_floor,
        sr_aot_return_boundary_top,
        sr_tail_drains_live,
        sr_tail_drain_body,
        sr_aot_return_boundary_scopes_live,
        other->module_bases,
        suspended,
        sr_inline_calls,
        active_scope,
        guest_stack_top,
    };
    sr_inline_calls = other->inline_calls;
    active_scope = other->scope;
    guest_stack_top = other->guest_top;
    suspended = other->suspended;
    sr_interp_linked_call = suspended ? retire_reused_stack : NULL;
    if (sr_module_shared_count != 0u) sr_module_bases_swap(&active.module_bases);
    sr_tail_drains_live = other->drains_live;
    sr_tail_drain_body = other->drain_body;
    sr_aot_return_boundary_scopes_live = other->scopes_live;
    sr_aot_return_boundaries = other->boundaries;
    sr_aot_return_boundary_depth = other->depth;
    sr_aot_return_boundary_capacity = other->capacity;
    sr_aot_return_boundary_floor = other->floor;
    sr_aot_return_boundary_top = other->top;
    *other = active;
}

void sr_aot_return_boundary_stack_destroy(SrAotReturnBoundaryStack *stack) {
    if (!stack) return;
    if (stack->boundaries && stack->boundaries == sr_aot_return_boundaries) {
        fprintf(stderr,
                "SEMANTIC_BOUNDARY: AOT_RETURN_STACK_LIFETIME: refused to free the active boundary stack\n");
        return;
    }
    while (stack->suspended) drop_stack(&stack->suspended);
    free(stack->inline_calls.links);
    discard_pc_reads(stack->boundaries, stack->depth, 0u);
    free(stack->boundaries);
    memset(stack, 0, sizeof(*stack));
}

int sr_aot_return_boundary_returns_into(const SrAotReturnBoundaryStack *stack, uint32_t start,
                                        uint32_t end) {
    const SrAotReturnBoundary *records = stack ? stack->boundaries : sr_aot_return_boundaries;
    const size_t depth = stack ? stack->depth : sr_aot_return_boundary_depth;
    const SrInlineCalls *calls = stack ? &stack->inline_calls : &sr_inline_calls;
    for (size_t i = 0; i < calls->count; i++)
        if (calls->links[i].pc >= start && calls->links[i].pc < end) return 1;
    for (const SrSuspendedStack *p = stack ? stack->suspended : suspended; p; p = p->next)
        for (size_t i = 0; i < p->count; i++)
            if (p->calls[i].pc >= start && p->calls[i].pc < end) return 1;
    for (size_t k = 0; k < depth; k++)
        if (records[k].has_resume_pc && !records[k].unwinding && records[k].resume_pc >= start &&
            records[k].resume_pc < end)
            return 1;
    return 0;
}

void sr_aot_return_boundary_scope_begin(SrAotReturnBoundaryScope *scope, uint32_t interrupted_sp,
                                        uint32_t handler_sp) {
    if (!scope) return;
#ifdef SR_VERIFY
    sr_verify_note_preempt("callback-or-interrupt");
#endif
    scope->depth = sr_aot_return_boundary_depth;
    scope->previous_floor = sr_aot_return_boundary_floor;
    scope->previous = active_scope;
    scope->interrupted_sp = interrupted_sp;
    scope->interrupted_top = active_scope ? active_scope->handler_sp : guest_stack_top;
    scope->handler_sp = handler_sp;
    active_scope = scope;
    sr_aot_return_boundary_floor = sr_aot_return_boundary_depth;
    sr_aot_return_boundary_scopes_live++;
}

int sr_aot_return_boundary_scope_end(CpuState *s,
                                     const SrAotReturnBoundaryScope *scope,
                                     const char *owner) {
    if (!scope) return 0;
    active_scope = scope->previous;
    if (sr_aot_return_boundary_scopes_live != 0u) sr_aot_return_boundary_scopes_live--;
    const int corrupt = sr_aot_return_boundary_depth != scope->depth ||
                        sr_aot_return_boundary_floor != scope->depth;
    if (corrupt) {
        const uint32_t call_pc = s ? s->pc : 0u;
        fprintf(stderr,
                "SEMANTIC_BOUNDARY: AOT_RETURN_SCOPE_CORRUPT: %s changed the interrupted "
                "return-boundary depth (expected %zu, got %zu)\n",
                owner && owner[0] ? owner : "guest callback/interrupt",
                scope->depth, sr_aot_return_boundary_depth);
        if (s) {
            aot_return_stop(s, "aot-return-scope-corrupt", call_pc);
            sr_flight_fatal(SR_FLIGHT_KIND_FATAL_DISPATCH, call_pc, 0u, 0u);
        }
    }
    discard_pc_reads(sr_aot_return_boundaries, sr_aot_return_boundary_depth, scope->depth);
    if (scope->depth <= sr_aot_return_boundary_capacity) {
        sr_aot_return_boundary_depth = scope->depth;
        sr_aot_return_boundary_top = scope->depth
            ? &sr_aot_return_boundaries[scope->depth - 1u] : NULL;
        sr_aot_return_boundary_floor = scope->previous_floor;
    } else {
        sr_aot_return_boundary_depth = 0u;
        sr_aot_return_boundary_top = NULL;
        sr_aot_return_boundary_floor = 0u;
        if (s) {
            const uint32_t call_pc = s->pc;
            s->flow_kind = SR_FLOW_FATAL;
            s->flow_target = call_pc;
            sr_flight_fatal(SR_FLIGHT_KIND_FATAL_DISPATCH, call_pc, 0u, 0u);
        }
        return 1;
    }
    return corrupt;
}

static void sr_aot_return_boundary_discard_to_floor(void) {
    discard_pc_reads(sr_aot_return_boundaries, sr_aot_return_boundary_depth, sr_aot_return_boundary_floor);
    if (sr_aot_return_boundary_floor <= sr_aot_return_boundary_capacity) {
        sr_aot_return_boundary_depth = sr_aot_return_boundary_floor;
        sr_aot_return_boundary_top = sr_aot_return_boundary_depth
            ? &sr_aot_return_boundaries[sr_aot_return_boundary_depth - 1u] : NULL;
    } else {
        sr_aot_return_boundary_depth = 0u;
        sr_aot_return_boundary_top = NULL;
        sr_aot_return_boundary_floor = 0u;
    }
}

static int sr_aot_return_boundary_grow(CpuState *s, uint32_t call_pc,
                                       uint32_t resume_pc) {
    size_t next_capacity = sr_aot_return_boundary_capacity
        ? sr_aot_return_boundary_capacity * 2u : 64u;
    if (next_capacity < sr_aot_return_boundary_capacity ||
        next_capacity > SIZE_MAX / sizeof *sr_aot_return_boundaries) {
        goto failed;
    }
    SrAotReturnBoundary *grown = realloc(
        sr_aot_return_boundaries, next_capacity * sizeof *sr_aot_return_boundaries);
    if (grown == NULL) goto failed;

    sr_aot_return_boundaries = grown;
    sr_aot_return_boundary_capacity = next_capacity;
    sr_aot_return_boundary_top = sr_aot_return_boundary_depth
        ? &sr_aot_return_boundaries[sr_aot_return_boundary_depth - 1u] : NULL;
    return 0;

failed:
    fprintf(stderr,
            "SEMANTIC_BOUNDARY: AOT_RETURN_TRACKING_UNAVAILABLE: cannot grow the "
            "linked-call boundary stack at 0x%08" PRIx32 "\n",
            call_pc);
    sr_aot_return_boundary_discard_to_floor();
    aot_return_stop(s, "aot-return-tracking-unavailable", call_pc);
    sr_flight_fatal(SR_FLIGHT_KIND_FATAL_DISPATCH, call_pc, 0u, resume_pc);
    return 1;
}

int sr_aot_return_boundary_begin(CpuState *s, uint32_t resume_pc,
                                 uint32_t call_pc, uint32_t has_resume_pc) {
    if (sr_aot_return_boundary_depth == sr_aot_return_boundary_capacity &&
        sr_aot_return_boundary_grow(s, call_pc, resume_pc)) {
        return 1;
    }
    SrAotReturnBoundary *boundary =
        &sr_aot_return_boundaries[sr_aot_return_boundary_depth++];
    boundary->state = s;
    boundary->resume_pc = resume_pc;
    boundary->has_resume_pc = has_resume_pc != 0u;
    boundary->pc_reads = NULL;
    boundary->left_sp = 0u;
    boundary->observed_target = 0u;
    boundary->call_sp = s->r[29];
    if (suspended && has_resume_pc) retire_reused_stack(s);
    boundary->dispatch_owned = 0u;
    boundary->unwinding = 0u;
    boundary->resume_sp = 0u;
    boundary->flags = 0u;
    sr_aot_return_boundary_top = boundary;
#ifdef SR_VERIFY
    if (has_resume_pc && !sr_verify_suppress_direct) sr_verify_begin(s, 0u, call_pc, resume_pc);
#endif
    return 0;
}

/* Interpreted code the interpreter entered with no call boundary of its own -- a TAIL step
 * out of a native body (dispatch_tail_step) -- returns into the native frames below it. A
 * transfer that lands on the resume PC of the innermost live linked call is that call's
 * return, exactly as the body's own `jr $ra` would have been: the native caller continues,
 * so the interpreter must hand back rather than run the continuation itself and then have
 * the caller run it again. For a host entry the resume PC is SR_HOST_RETURN_PC, which the
 * interpreter could not even fetch. Returns that land deeper than the innermost live call
 * stay with sr_aot_return_boundary_end (#1034). */
int sr_aot_return_boundary_capture_resume(CpuState *s, uint32_t target) {
    SrAotReturnBoundary *top = sr_aot_return_boundary_top;
    if (sr_aot_return_boundary_depth <= sr_aot_return_boundary_floor || top == NULL ||
        top->state != s || !top->has_resume_pc || top->resume_pc != target) {
        return 0;
    }
    top->observed_target = UINT64_C(0x100000000) | target;
    return 1;
}

/* The tightest frame wins, including the call that just returned. A second stack
 * can be above or below the first. Equal entries belong to the innermost call. */
static size_t live_frame(const CpuState *s, size_t depth, uint32_t sp) {
    size_t best = 0;
    for (size_t i = depth; i > sr_aot_return_boundary_floor; i--) {
        const SrAotReturnBoundary *call = &sr_aot_return_boundaries[i - 1u];
        if (call->state != s || !call->has_resume_pc) break;
        if (call->call_sp > sp && (!best || call->call_sp < sr_aot_return_boundaries[best - 1u].call_sp))
            best = i;
        if (call->dispatch_owned) break;
    }
    return best;
}

/* Resume calls the new body by jalr after replacing $sp. A normal longjmp
 * abandons a call made at the restored $sp. It has no stack to keep. */
static size_t switched_stack(size_t first, size_t depth, uint32_t sp) {
    if (!first) return 0;
    if (first < depth && (sr_aot_return_boundaries[first].flags & SR_BOUNDARY_RESUMING))
        first++;
    if (first >= depth) return 0;
    const SrAotReturnBoundary *body = &sr_aot_return_boundaries[first];
    const uint32_t pc = body->resume_pc - 8u;
    if (body->call_sp == sp || !sr_inrange_n(pc, 4u) || !sr_exec_span_owns_fetch(pc)) return 0;
    return (MEM_R32(pc) & 0xfc1fffffu) == 0x0000f809u ? first : 0;  /* jalr $ra, rs */
}

/* Reusing a stack top supersedes its old calls. Check the outermost SP
 * lazily at the first nonlocal return, before any lookup. The
 * just-popped call includes Load at the top of a body that finished. */
static void forget_reused_stacks(CpuState *s) {
    if (sr_aot_return_boundary_scopes_live || sr_guest_lane_hold.held) return;
    SrSuspendedStack **link = &suspended;
    while (*link) {
        SrSuspendedStack *p = *link;
        size_t i = 0;
        while (i <= sr_aot_return_boundary_depth &&
               sr_aot_return_boundaries[i].call_sp != p->calls[0].sp) i++;
        if (p->state == s && i <= sr_aot_return_boundary_depth) drop_stack(link);
        else link = &p->next;
    }
}

/* An exact stack match reserves this return for its saved PC. A different
 * target here cannot be a longjmp to a thread frame higher in memory. */
static SrSuspendedStack **saved_call(CpuState *s, uint32_t sp) {
    for (SrSuspendedStack **link = &suspended; *link; link = &(*link)->next) {
        SrSuspendedStack *p = *link;
        if (p->state == s && p->calls[p->count - 1u].sp == sp) return link;
    }
    return NULL;
}

/* An alloca before jalr can look like a stack switch. A fresh call at the
 * saved SP supersedes that continuation before either lane can resume it. */
static void retire_reused_stack(CpuState *s) {
    const uint32_t sp = s->r[29];
    if (sp < suspended->min_sp || sp > suspended->max_sp ||
        sr_guest_lane_hold.held || sr_aot_return_boundary_scopes_live) return;
    SrSuspendedStack **link = saved_call(s, sp);
    if (link) drop_stack(link);
}

int sr_aot_return_boundary_encloses_resume(CpuState *s, uint32_t target, uint32_t sp) {
    if (saved_call(s, sp)) return 1;
    for (size_t index = sr_aot_return_boundary_depth; index > sr_aot_return_boundary_floor;
         index--) {
        const SrAotReturnBoundary *enclosing = &sr_aot_return_boundaries[index - 1u];
        if (enclosing->state != s) return 0;
        if (enclosing->has_resume_pc && enclosing->resume_pc == target &&
            enclosing->call_sp <= sp) {
            return 1;
        }
    }
    return 0;
}

/* Whether $sp belongs to code that a running handler interrupted, a handler that another one
 * interrupted included: 1 or 0, or -1 when the stack of one of them isn't known. */
static int in_interrupted_stack(uint32_t sp) {
    int found = active_scope ? 0 : -1;
    for (const SrAotReturnBoundaryScope *scope = active_scope; scope; scope = scope->previous) {
        if (!scope->interrupted_sp || scope->interrupted_top < scope->interrupted_sp) found = -1;
        else if (sp >= scope->interrupted_sp && sp <= scope->interrupted_top) return 1;
    }
    return found;
}

int sr_aot_return_boundary_in_interrupted_code(const CpuState *s, uint32_t entry_sp, uint32_t sp, int left_frame) {
    /* A register can name the interrupted stack without any preceding load.
     * Only known bounds prove that escape. */
    if (!left_frame) return in_interrupted_stack(sp) > 0;
    const size_t floor = sr_aot_return_boundary_floor;
    /* A stack switch also has to leave the interpreter before it runs the
     * parent's code. Otherwise the yield loses its linked calls. */
    const size_t depth = sr_aot_return_boundary_depth;
    if (depth > floor && switched_stack(live_frame(s, depth, sp), depth - 1u, sp)) return 1;
    /* An interpreted thread may have no native caller at all. Only the part
     * of its stack live at interruption is off limits to the handler. */
    const int interrupted = in_interrupted_stack(sp);
    if (interrupted >= 0) return interrupted;
    /* Standalone dispatch without a scheduler can still see native frames. */
    if (floor == 0u || sr_aot_return_boundaries[0].state != s ||
        sr_aot_return_boundaries[0].call_sp < sp) {
        return 0;
    }
    if (sr_aot_return_boundary_depth > floor) {
        /* The handler's own record, or, when the interpreter runs it, that of a call out of its frame. */
        const SrAotReturnBoundary *first = &sr_aot_return_boundaries[floor];
        entry_sp = first->resume_pc == SR_HOST_RETURN_PC ? first->call_sp : first->call_sp + 4u;
    }
    return sp >= entry_sp;
}

int sr_aot_return_boundary_capture_return(CpuState *s, uint32_t target, const uint32_t *resume_pc) {
    SrAotReturnBoundary *top = sr_aot_return_boundary_top;
    if (sr_aot_return_boundary_depth <= sr_aot_return_boundary_floor || top == NULL ||
        top->state != s || !top->has_resume_pc ||
        (resume_pc != NULL && top->resume_pc != *resume_pc)) {
        return 0;
    }
    top->observed_target = UINT64_C(0x100000000) | target;
    return 1;
}

/* A computed TAIL transfer onto the resume PC of a live linked call, with $sp back at that
 * call's entry $sp, is that call's return, as a `jr $ra` there is: a swapcontext-style switch
 * loads the other context's stack and ends in `jr $a1` to the word after the call that switched
 * away from it. Dispatching the target as a TAIL step instead would run the enclosing caller's
 * continuation a second time, nested inside the frames the guest left, and every later switch
 * would nest again until a return met a dispatch-owned frame and stopped
 * (AOT_RETURN_TARGET_MISMATCH). The return is captured on the innermost call, whose end check
 * unwinds to the call it names (sr_aot_return_boundary_unwind_to), so the call checked here is
 * the one that unwind resumes: the innermost live call with that resume PC, reached before any
 * dispatch-owned call and inside the callback or interrupt floor. Its $sp must be exactly the
 * call's entry $sp, which the unwind restores: a jump there with a callee's frame still below
 * (a jump table that reaches the word after a recursive call) or from another stack is ordinary
 * control flow and stays a TAIL step. Returns 1 when the transfer is captured. */
int sr_aot_return_boundary_capture_tail_return(CpuState *s, uint32_t target) {
    SrAotReturnBoundary *top = sr_aot_return_boundary_top;
    if (sr_aot_return_boundary_depth <= sr_aot_return_boundary_floor || top == NULL ||
        top->state != s || !top->has_resume_pc || top->unwinding != 0u) {
        return 0;
    }
    for (size_t index = sr_aot_return_boundary_depth; index > sr_aot_return_boundary_floor;
         index--) {
        const SrAotReturnBoundary *enclosing = &sr_aot_return_boundaries[index - 1u];
        if (enclosing->state != s) return 0;
        if (enclosing->resume_pc == target && enclosing->has_resume_pc) {
            if (enclosing->call_sp != s->r[29]) return 0;
            top->observed_target = UINT64_C(0x100000000) | target;
            return 1;
        }
        if (enclosing->dispatch_owned) return 0;
    }
    return 0;
}

/* A guest `jr $ra` that returns past its own caller (#1034). Hand-written routines do
 * this: a branch-and-link into a block that restores the enclosing frame's $ra and $sp
 * and returns straight to that frame's caller, so the linked call never resumes. When
 * the target is the resume PC of a live enclosing linked call, the frames in between are
 * abandoned and that call continues normally, as the PSP does. Only checked calls may lie
 * in between, a direct body call or a generated dispatch_call_checked site: their generated
 * callers return when the end check says so, where any other dispatch_call caller would run
 * its own continuation. Never crosses a callback or interrupt floor. */
#if defined(SR_STACK_CENSUS_ENABLED)
/* True while a body returns other than structurally to its caller: its guest jr $ra
 * targeted something other than the live linked call's resume, or a guest return past
 * its caller is unwinding through it. */
static int sr_aot_return_is_nonlocal(void) {
    const SrAotReturnBoundary *top = sr_aot_return_boundary_top;
    if (top == NULL) return 0;
    if (top->unwinding) return 1;
    return top->has_resume_pc && (top->observed_target >> 32) != 0u &&
           (uint32_t)top->observed_target != top->resume_pc;
}
#endif

static uint64_t s_aot_return_unwinds;

uint64_t sr_aot_return_unwind_count(void) { return s_aot_return_unwinds; }

static int sr_aot_return_boundary_unwind_to(CpuState *s, uint32_t target) {
    const size_t depth = sr_aot_return_boundary_depth;
    size_t match = 0;
    for (size_t index = depth; index > sr_aot_return_boundary_floor; index--) {
        const SrAotReturnBoundary *call = &sr_aot_return_boundaries[index - 1u];
        if (call->state != s) break;
        if (call->has_resume_pc && call->resume_pc == target) {
            if (call->call_sp == s->r[29]) {
                match = index;
                break;
            }
            /* #1034 may restore the callee's entry $sp. Only a unique PC
             * identifies that caller without an exact stack match. */
            if (match) match = SIZE_MAX;
            else match = index;
        }
        if (call->dispatch_owned) break;
    }
    if (match == SIZE_MAX) return -1;
    if (!match) return 0;
    for (size_t i = match; i < depth; i++) sr_aot_return_boundaries[i].unwinding = 1u;
    SrAotReturnBoundary *enclosing = &sr_aot_return_boundaries[match - 1u];
    enclosing->observed_target = UINT64_C(0x100000000) | target;
    enclosing->unwinding = 2u;  /* the unwind ends here */
    s_aot_return_unwinds++;
    return 1;
}

static int suspend_stack(CpuState *s, size_t first, size_t depth) {
    /* Include the call of Swap, just popped but still in its slot. */
    const size_t count = depth - first + 1u;
    size_t room = SR_RESUME_MAX_FRAMES;
    for (SrSuspendedStack *p = suspended; p; p = p->next) room -= p->count;
    SrSuspendedStack *saved = count <= room
        ? malloc(sizeof(*saved) + count * sizeof(*saved->calls)) : NULL;
    if (!saved) {
        fprintf(stderr, "SEMANTIC_BOUNDARY: AOT_SUSPENDED_STACK_UNAVAILABLE: "
                        "cannot keep %zu guest calls (%zu slots left)\n", count, room);
        aot_return_stop(s, "aot-suspended-stack-unavailable", s->pc);
        return 0;
    }
    saved->state = s;
    saved->count = count;
    for (size_t i = 0; i < count; i++) {
        const SrAotReturnBoundary *call = &sr_aot_return_boundaries[first + i];
        saved->calls[i].pc = call->resume_pc;
        saved->calls[i].sp = call->call_sp;
    }
    saved->next = suspended;
    /* Removing a later record can only leave these bounds wider than needed. */
    const uint32_t sp = saved->calls[count - 1u].sp;
    saved->min_sp = suspended && suspended->min_sp < sp ? suspended->min_sp : sp;
    saved->max_sp = suspended && suspended->max_sp > sp ? suspended->max_sp : sp;
    suspended = saved;
    sr_interp_linked_call = retire_reused_stack;
    return 1;
}

/* Longjmp into a live frame. A yield also leaves the body's stack behind.
 * A callback or the speculative COSIM lane cannot park or take a thread's stack. */
static int sr_aot_return_boundary_resume_live_frame(CpuState *s, uint32_t target) {
    const uint32_t sp = s->r[29];
    if (in_interrupted_stack(sp) > 0) return 0;
    const size_t depth = sr_aot_return_boundary_depth;
    const size_t index = live_frame(s, depth + 1u, sp);
    if (!index || index > depth) return 0;
    const size_t first = switched_stack(index, depth, sp);
    if (first) {
        if (sr_aot_return_boundary_scopes_live || sr_guest_lane_hold.held) return 0;
        if (!suspend_stack(s, first, depth)) return 1;
    }
    for (size_t i = index; i < depth; i++) sr_aot_return_boundaries[i].unwinding = 1u;
    SrAotReturnBoundary *enclosing = &sr_aot_return_boundaries[index - 1u];
    enclosing->observed_target = UINT64_C(0x100000000) | target;
    enclosing->unwinding = 3u;  /* its callee runs again from the target */
    enclosing->resume_sp = sp;
    s_aot_return_unwinds++;
    return 1;
}

/* The call that ends now: the top record, or NULL once its loss was reported as fatal. */
static SrAotReturnBoundary *sr_aot_return_boundary_ending(CpuState *s) {
    if (sr_aot_return_boundary_depth <= sr_aot_return_boundary_floor) {
        const uint32_t call_pc = s->pc;
        if (sr_aot_return_boundary_floor != 0u) {
            fprintf(stderr,
                    "SEMANTIC_BOUNDARY: AOT_RETURN_SCOPE_POP: guest callback/interrupt "
                    "attempted to pop an interrupted return boundary\n");
        } else {
            fprintf(stderr,
                    "SEMANTIC_BOUNDARY: AOT_RETURN_TRACKING_CORRUPT: call at 0x%08" PRIx32
                    " lost its host return boundary\n",
                    call_pc);
        }
        const char *name = sr_aot_return_boundary_floor != 0u ? "aot-return-scope-pop"
                                                              : "aot-return-tracking-corrupt";
        sr_aot_return_boundary_discard_to_floor();
        aot_return_stop(s, name, call_pc);
        sr_flight_fatal(SR_FLIGHT_KIND_FATAL_DISPATCH, call_pc, 0u, 0u);
        return NULL;
    }
    SrAotReturnBoundary *boundary = sr_aot_return_boundary_top;
    if (boundary == NULL ||
        boundary != &sr_aot_return_boundaries[sr_aot_return_boundary_depth - 1u] ||
        boundary->state != s) {
        const uint32_t call_pc = s->pc;
        fprintf(stderr,
                "SEMANTIC_BOUNDARY: AOT_RETURN_TRACKING_CORRUPT: call at 0x%08" PRIx32
                " lost its host return boundary\n",
                call_pc);
        sr_aot_return_boundary_discard_to_floor();
        aot_return_stop(s, "aot-return-tracking-corrupt", call_pc);
        sr_flight_fatal(SR_FLIGHT_KIND_FATAL_DISPATCH, call_pc, 0u, 0u);
        return NULL;
    }
    return boundary;
}

/* The live frame a longjmp or an unwinder returned into (sr_aot_return_boundary_resume_live_frame).
 * Its native body was abandoned mid-way, so the rest of the frame runs as this call's
 * continuation, from the target with the $sp the guest restored, until it returns to
 * this call's resume PC. The interpreter floor runs it; the native calls it makes
 * run natively as usual. A callable native body at the target (a landing pad that
 * discovery registered, #3576) is handed the frame at once and restores the $sp it
 * was entered at, the frame's, over the one the frame's epilogue released, so the
 * continuation owes this call's $sp, as the callee's structural return would.
 *
 * The call's record stays on the stack meanwhile, as a checked site's does, because the frame
 * is still inside that call (#4301): a landing pad that runs a destructor ends in
 * _Unwind_Resume, whose return leaves for a frame further out, and it is resolved here like any
 * callee's. The caller of this function looks at the record again afterwards. */
static void sr_aot_return_boundary_run_live_frame(CpuState *s, SrAotReturnBoundary *boundary) {
    /* The continuation's own calls may move the record, so everything it needs is read now. */
    const uint32_t target = (uint32_t)boundary->observed_target;
    const uint32_t resume_pc = boundary->resume_pc;
    const SrGuestInterpCallBoundary call = { .resume_pc = resume_pc,
                                             .entry_sp = boundary->call_sp,
                                             .owes_entry_sp = 1u,
                                             .site_boundary = 1u };
    /* A host wrapper of an abandoned body (the stack census) may have restored its own
     * entry $sp on the way out; the frame runs on the $sp the guest restored. */
    s->r[29] = boundary->resume_sp;
    /* The record waits for a return again. It no longer describes the body its call entered,
     * so a direct save state refuses the thread (sr_resume_describe). */
    boundary->observed_target = 0u;
    boundary->left_sp = 0u;
    boundary->unwinding = 0u;
    boundary->flags = 0u;
    /* Generated code does not maintain s->pc; the interpreter's is its own. */
    const uint32_t native_pc = s->pc;
    const int result = dispatch_run_interp(s, target, &call, SR_DRAIN_CHAIN);
    if (result >= 0 && s->flow_kind == SR_FLOW_NONE) s->pc = native_pc;
    if (result < 0 && s->flow_kind != SR_FLOW_FATAL) {
        s->flow_kind = SR_FLOW_FATAL;
        s->flow_target = target;
        /* The continuation named and recorded this stop before its flow was raised. */
        dispatch_note_pending_stop(s, dispatch_semantic_boundary_name((SrGuestInterpResult)result));
        sr_flight_fatal(SR_FLIGHT_KIND_FATAL_DISPATCH, resume_pc - 8u, target, resume_pc);
    }
}

/* Put the outer calls back above Load. Each linked return runs the next
 * continuation in this loop. A new yield unwinds these records too, so it
 * saves the whole remaining chain without nesting another host frame. */
static int resume_stack(CpuState *s, SrSuspendedStack **link) {
    const size_t base = sr_aot_return_boundary_depth;
    SrSuspendedStack *saved = *link;
    SrAotReturnBoundary *load = &sr_aot_return_boundaries[base];
    load->flags = SR_BOUNDARY_RESUMING;
    load->observed_target = 0u;
    sr_aot_return_boundary_top = load;
    sr_aot_return_boundary_depth++;
    for (size_t i = 0; i + 1u < saved->count; i++) {
        const uint32_t pc = saved->calls[i].pc;
        if (sr_aot_return_boundary_depth == sr_aot_return_boundary_capacity &&
            sr_aot_return_boundary_grow(s, pc - 8u, pc)) return 1;
        sr_aot_return_boundary_top = &sr_aot_return_boundaries[sr_aot_return_boundary_depth++];
        *sr_aot_return_boundary_top = (SrAotReturnBoundary){
            .state = s, .has_resume_pc = 1u, .resume_pc = pc, .call_sp = saved->calls[i].sp };
    }
    uint32_t pc = saved->calls[saved->count - 1u].pc;
    uint32_t sp = s->r[29];
    drop_stack(link);
    int left = 0;
    while (sr_aot_return_boundary_depth > base) {
        SrAotReturnBoundary *call = sr_aot_return_boundary_top;
        if (!left) {
            call->observed_target = UINT64_C(0x100000000) | pc;
            call->resume_sp = sp;
            call->unwinding = 3u;
        }
        pc = call->resume_pc;
        sp = call->call_sp;
        left = sr_aot_return_boundary_end(s);
    }
    return left;
}

int sr_aot_return_boundary_end(CpuState *s) {
    SrAotReturnBoundary *boundary = sr_aot_return_boundary_ending(s);
    if (boundary == NULL) return 1;
#ifdef SR_VERIFY
    sr_verify_end(s, boundary);
#endif
    /* A loop, not a nested call: a guest that throws and catches in a loop lands in the same
     * frame each time, and each landing has unwound the one before it. */
    while (boundary->unwinding == 3u && s->flow_kind != SR_FLOW_FATAL) {
        sr_aot_return_boundary_run_live_frame(s, boundary);
        boundary = sr_aot_return_boundary_ending(s);
        if (boundary == NULL) return 1;
    }
    const int returned_to_read = boundary->pc_reads && finish_pc_reads(boundary);
    sr_aot_return_boundary_depth--;
    sr_aot_return_boundary_top = sr_aot_return_boundary_depth
        ? &sr_aot_return_boundaries[sr_aot_return_boundary_depth - 1u] : NULL;

    /* A fatal mismatch found in a nested direct call must return through every
     * generated caller without executing its guest continuation. */
    if (s->flow_kind == SR_FLOW_FATAL) return 1;
    /* A frame a guest return passed through: its caller returns without running its
     * continuation (sr_aot_return_boundary_unwind_to). */
    if (boundary->unwinding == 1u) return 1;
    if (boundary->unwinding == 2u) {
        /* The enclosing call the guest returned to: its callee's structural return
         * would have restored the callee's entry $sp, so the unwind restores it too. */
        s->r[29] = boundary->call_sp;
        return 0;
    }
    if (s->flow_kind != SR_FLOW_NONE || boundary->observed_target == 0u) {
        return 0;
    }

    const uint32_t actual_target = (uint32_t)boundary->observed_target;
    if (!boundary->has_resume_pc) {
        if (!returned_to_read) return 0;
        fprintf(stderr, "SEMANTIC_BOUNDARY: AOT_RETURN_TARGET_MISMATCH: "
                        "returned to PC read link 0x%08" PRIx32 "\n", actual_target);
        aot_return_stop(s, "aot-return-target-mismatch", actual_target);
        sr_flight_fatal(SR_FLIGHT_KIND_FATAL_DISPATCH, actual_target - 8u, actual_target, 0u);
        return 1;
    }
    if (actual_target == boundary->resume_pc) {
        if (boundary->flags & SR_BOUNDARY_SP_RETURNED) s->r[29] = boundary->left_sp;
        return 0;
    }
    if (!boundary->dispatch_owned) {
        if (suspended) forget_reused_stacks(s);
        SrSuspendedStack **link = saved_call(s, s->r[29]);
        if (link) {
            const SrSuspendedStack *p = *link;
            if (!sr_aot_return_boundary_scopes_live && !sr_guest_lane_hold.held &&
                p->calls[p->count - 1u].pc == actual_target)
                return resume_stack(s, link);
        } else {
            const int unwind = sr_aot_return_boundary_unwind_to(s, actual_target);
            if (unwind > 0 || (!unwind && sr_aot_return_boundary_resume_live_frame(s, actual_target)))
                return 1;
        }
    }

    if (boundary->resume_pc == SR_HOST_RETURN_PC) {
        /* A host entry (dispatch_from_host) has no linked call site to name. */
        fprintf(stderr,
                "SEMANTIC_BOUNDARY: AOT_RETURN_TARGET_MISMATCH: a host-entered guest body "
                "returned to 0x%08" PRIx32 " instead of the host; stopping\n",
                actual_target);
    } else {
        fprintf(stderr,
                "SEMANTIC_BOUNDARY: AOT_RETURN_TARGET_MISMATCH: linked call at 0x%08" PRIx32
                " resumed at 0x%08" PRIx32 " but its guest jr $ra target was 0x%08" PRIx32
                "; stopping before the AOT continuation\n",
                boundary->resume_pc - 8u, boundary->resume_pc, actual_target);
    }
    dispatch_record_semantic_stop_issue("aot-return-target-mismatch", 0u);
    s->flow_kind = SR_FLOW_FATAL;
    s->flow_target = actual_target;
    dispatch_note_pending_stop(s, "aot-return-target-mismatch");
    sr_flight_fatal(SR_FLIGHT_KIND_FATAL_DISPATCH, boundary->resume_pc - 8u,
                    actual_target, boundary->resume_pc);
    return 1;
}

static void resume_step(CpuState *s);

static void dispatch_call_aot(RecompFn fn, CpuState *s, uint32_t target,
                             const SrGuestInterpCallBoundary *call_boundary,
                             int drain) {
    /* A call begun at a checked generated site returns into the site's own boundary
     * (dispatch_call_checked), whose caller honours a return elsewhere. */
    const int owns_return_boundary = call_boundary != NULL
        ? !call_boundary->site_boundary
        : !(drain == SR_DRAIN_SEGMENT && sr_aot_return_boundary_top != NULL &&
            sr_aot_return_boundary_top->state == s);
    /* dispatch_resume_from_host passes no body: the call's record is already rebuilt, and the
     * body is entered at its resume point (#2172). Everything after the body is this call's. */
    const int resuming = fn == NULL;
    /* The record of a site that named its caller (dispatch_call_checked_at) names this body as the
     * callee while the body itself runs. A frame the interpreter handed on, or a dispatch for flow
     * the call raised, has more on the host stack than the record says. */
    const int from_site = __builtin_expect(sr_resume_build, 0) && !owns_return_boundary && call_boundary != NULL;
    SrAotReturnBoundary *site = from_site ? sr_aot_return_boundary_top : NULL;
    if (site != NULL && !resuming && (site->flags & SR_BOUNDARY_SITE)) {
        if (!call_boundary->continuation && !call_boundary->redispatch) {
            site->callee = target;
            site->flags |= SR_BOUNDARY_CALLEE;
        } else {
            site->flags &= ~(SR_BOUNDARY_SITE | SR_BOUNDARY_CALLEE);
        }
    }
    /* A thread being restored has all its records already, so the top one is not the one of the frame
     * entered here: only the computed step itself is dispatched without a boundary then (resume_computed).
     * After the body the calls above have ended, and the top record is this frame's again. */
    const int marked_step = __builtin_expect(sr_resume_build, 0) && !owns_return_boundary && call_boundary == NULL &&
                            (resuming || (sr_aot_return_boundary_top->flags & SR_BOUNDARY_COMPUTED) != 0u);
    if (marked_step && !resuming) {
        sr_aot_return_boundary_top->callee = target;
        sr_aot_return_boundary_top->tail_sp = s->r[29];
        sr_aot_return_boundary_top->flags |= SR_BOUNDARY_CALLEE;
    }
    if (owns_return_boundary && !resuming) {
        const uint32_t call_pc = call_boundary != NULL
            ? call_boundary->resume_pc - 8u : s->pc;
#ifdef SR_VERIFY
        sr_verify_suppress_direct = 1;   /* this boundary is reported below, with its target */
#endif
        const int begin_failed = sr_aot_return_boundary_begin(
            s,
            call_boundary != NULL ? call_boundary->resume_pc : 0u,
            call_pc, call_boundary != NULL ? 1u : 0u);
#ifdef SR_VERIFY
        sr_verify_suppress_direct = 0;
#endif
        if (begin_failed) {
            return;
        }
        sr_aot_return_boundary_top->dispatch_owned = 1u;
        sr_aot_return_boundary_top->callee = target;
        sr_aot_return_boundary_top->flags |= SR_BOUNDARY_CALLEE;
        /* A host entry whose first code is this body. When the interpreter ran first and
         * handed the frame on, or the call is dispatched again for flow its code raised,
         * the frames below still hold the entry $sp the call owes. */
        if (call_boundary != NULL && !call_boundary->continuation &&
            !call_boundary->redispatch && call_boundary->resume_pc == SR_HOST_RETURN_PC)
            sr_aot_return_boundary_top->flags |= SR_BOUNDARY_HOST_ENTRY;
    }
#ifdef SR_VERIFY
    /* A continuation is the rest of a call already under way, not a call to sample. */
    if (!resuming && call_boundary != NULL && !call_boundary->continuation)
        sr_verify_begin(s, target, call_boundary->resume_pc - 8u, call_boundary->resume_pc);
#endif
    if (sr_perf_enabled) sr_perf_aot_begin(target);
#ifdef SR_VERIFY
    sr_verify_note_entry(target);
#endif
    int exec_previous = sr_exec_enter(SR_EXEC_TIER_AOT);
    const SrModuleEntry image = sr_module_enter(target);
    if (!resuming) fn(s);
    else if (marked_step) resume_step(s);
    else sr_resume_inner(s);
    sr_module_leave(image);
    if (marked_step && sr_aot_return_boundary_top != NULL)
        sr_aot_return_boundary_top->flags &= ~SR_BOUNDARY_CALLEE;
    if (from_site && sr_aot_return_boundary_top != NULL &&
        (sr_aot_return_boundary_top->flags & SR_BOUNDARY_SITE))
        sr_aot_return_boundary_top->flags &= ~SR_BOUNDARY_CALLEE;   /* a chain or a new dispatch follows */
    /* Complete the body's TAIL chain (#855) where nested calls would complete it:
     * inside this span, and before dispatch_after_aot looks for
     * exception flow a chained body may raise. A computed step (dispatch_tail_step) runs
     * only its direct successors here, which would otherwise nest inside its dispatch, and leaves
     * the next computed transfer to the enclosing drain, so a chain never nests drains. */
    if (sr_tail_transfer.pending) {
        if (drain == SR_DRAIN_CHAIN) sr_tail_drain(s);
        else sr_tail_drain_segment(s);
    }
    /* A chain that ended out of its frame (sr_tail_note_exit) tells the enclosing drain of a
     * computed step, and an interpreted caller's continuation, which void their restores at
     * or below its release's bound. A whole chain's other callers go on in their own frames
     * (#1935). */
    if (drain == SR_DRAIN_CHAIN && !(call_boundary != NULL && call_boundary->continuation))
        sr_tail_transfer.released = 0u;
    if (owns_return_boundary) (void)sr_aot_return_boundary_end(s);
    sr_exec_leave(exec_previous);
    if (sr_perf_enabled) sr_perf_aot_end();
}

static int dispatch_after_aot(
    CpuState *s,
    const SrGuestInterpCallBoundary *call_boundary,
    int drain) {
    if (s->flow_kind == SR_FLOW_EXCEPTION || s->flow_kind == SR_FLOW_ERET) {
        uint32_t flow_target = s->flow_target;
        sr_cpu_clear_flow(s);
        return dispatch_again_for_flow(s, flow_target, call_boundary, drain);
    }
    /* Fatal and currently unhandled flow kinds must not become a successful AOT
     * handoff. Leave the metadata intact for the fail-closed caller boundary. */
    if (s->flow_kind != SR_FLOW_NONE)
        return SR_GUEST_INTERP_FLOW_FATAL;
    return SR_GUEST_INTERP_AOT_HANDOFF;
}

static int dispatch_try_with_boundary(
    CpuState *s,
    uint32_t target,
    const SrGuestInterpCallBoundary *call_boundary,
    int drain) {
    sr_tail_assert_empty("tail-transfer-live-at-dispatch");
    /* The per-instruction VFPU fallback below adds no host frame (codegen keeps executing
     * the owning native function), so the stack preflight runs only for transfers that can
     * enter another translated body. */
    if ((target & SR_DISPATCH_VFPU_MASK) != SR_DISPATCH_VFPU_TAG) {
        int stack_result = dispatch_host_stack_preflight();
        if (stack_result < 0) {
            dispatch_report_host_stack_boundary(stack_result);
            return stack_result;
        }
    }
    /* Per-instruction VFPU fallback.  Codegen keeps executing the owning native C
     * function after this returns, so no guest function boundary or host stack frame is
     * introduced.  Keeping the interpreter entry here also gives all computed execution
     * paths one authoritative fallback instead of duplicating decode logic in generated C. */
    if ((target & SR_DISPATCH_VFPU_MASK) == SR_DISPATCH_VFPU_TAG) {
        uint32_t pc=target&~SR_DISPATCH_VFPU_MASK;
        uint32_t op=MEM_R32(pc);
        uint64_t perf_started = sr_perf_now_ns();
        int vfpu_result = sr_vfpu_interp(s,op);
        if (perf_started) sr_perf_vfpu(op, perf_started, vfpu_result);
        if (vfpu_result==SR_VFPU_OTHER) {
            fprintf(stderr, "VFPU_FALLBACK_OTHER: pc=0x%08" PRIx32 " op=0x%08" PRIx32 " target=0x%08" PRIx32 " "
                    "caller_pc=0x%08" PRIx32 " ra=0x%08" PRIx32 " sp=0x%08" PRIx32 " a0=0x%08" PRIx32 " a1=0x%08" PRIx32 " a2=0x%08" PRIx32 "\n",
                    pc, op, target, s->pc, s->r[31], s->r[29], s->r[4], s->r[5], s->r[6]);
            sr_unimplemented(pc,"VFPU runtime interpreter returned SR_VFPU_OTHER");
        }
        if (vfpu_result==SR_VFPU_ACCESS_REFUSED) {
            /* A known VFPU load or store whose guest span is out of range: named as that,
             * not as a missing encoding. Nothing was read or written. */
            fprintf(stderr, "VFPU_ACCESS_OUT_OF_RANGE: pc=0x%08" PRIx32 " op=0x%08" PRIx32 " addr=0x%08" PRIx32 "\n",
                    pc, op, s->r[(op >> 21) & 0x1Fu] + (uint32_t)(int32_t)(int16_t)(op & 0xFFFCu));
            sr_unimplemented(pc,"VFPU load or store outside guest memory");
        }
        s->pc=pc+4;
        return SR_GUEST_INTERP_AOT_HANDOFF;
    }
    /* Guest address 0 (#1375). Dispatch is keyed on `target` alone. s->pc is not lost-state
     * evidence: generated code writes it only at returns and recorded tail transfers, and
     * every host entry and interpreted transfer seeds it with the target it dispatches, so a
     * zero s->pc here means only that the target is 0. Address 0 holds code only on a
     * zero-based image: its offset-0 function is registered, or an analyzer-owned span
     * covers it with no native body (an AOT gap, which the interpreter floor runs). A guest
     * reaches that code only by a static transfer (a j/jal or branch, generated or
     * interpreted) or as the module entry, which run it like any other address. With no
     * code at address 0, a dispatch there is a null code pointer however it was formed (a
     * host entry handed a null guest handler, for instance), and the run stops by name
     * before any guest state changes. This replaces two `s->pc == 0` "collapsed thread"
     * guards that silently terminated or exited the current thread and swallowed a static
     * jal 0. */
    if (target == 0u && !sr_lookup(0u) && !sr_exec_span_owns_fetch(0u)) {
        dispatch_report_null_dispatch(s);
        return SR_GUEST_INTERP_NULL_CODE_POINTER;
    }
    /* No periodic sr_timeslice=0 reset runs here (every 100 dispatches, one for the worker
     * thread and one for every other thread): as a backstop against priority inversion it
     * was pure dispatch overhead (Phase 1.4). Nor is the launcher demoted in its place
     * (#363): pick_next is strict priority, and
     * every thread keeps the priority its creator passed. The yield point keeps s->pc, the
     * last return or yield point, and counts no SR_PROFILE block: s->pc is not this
     * dispatch's target, and the entered body's own entry yield counts its block. */
    SR_YIELD_UNPROFILED(s, s->pc);

    /* Record every dispatch in circular trace buffer.
     * The trace is circular by design (DISPATCH_TRACE_SIZE = 32); g_dtrace_idx wraps
     * via `idx % DISPATCH_TRACE_SIZE`. To prevent the bare integer from overflowing on
     * a pathologically long run and producing integer-undefined behaviour, mask back
     * into range once it crosses INT_MAX. dump_dispatch_trace uses the same formula. */
    {
        int di = g_dtrace_idx % DISPATCH_TRACE_SIZE;
        g_dtrace[di].target = target;
        g_dtrace[di].pc = s->pc;
        g_dtrace[di].ra = s->r[31];
        g_dtrace[di].uid = sched_current_uid();
        g_dtrace[di].used = 1u;
        g_dtrace_idx++;
        if (g_dtrace_idx >= (1 << 30)) g_dtrace_idx = (g_dtrace_idx & (DISPATCH_TRACE_SIZE - 1));
    }

    /* getenv() in a hot path walks the host env block every dispatch; cache it on the
     * first call. The "-1 / 0 / 1" tristate is a common idiom that races if two
     * fibers enter concurrently, but sr_hle_init runs single-threaded during boot
     * so the initial probe is safe; subsequent dispatchers across fibers see the
     * resolved value via atomic-ish visibility on Windows/x86 (TSO). */
    static int s_displog = -1;
    if (s_displog < 0) s_displog = getenv("SR_DISPLOG") ? 1 : 0;
    if (s_displog)
        fprintf(stderr, "DISPATCH 0x%08" PRIx32 " from 0x%08" PRIx32 " (ra=0x%08" PRIx32 ")\n", target, s->pc, s->r[31]);

    RecompFn fn = sr_lookup(target);
    /* PSP relocation base fallback: game vtable/data contain absolute code addresses
     * offset by 0x08000000 (PSP user RAM base), but the recompiler loads the ELF at
     * 0x00000000.  When sr_lookup(target) fails for an address in guest RAM,
     * try the same address minus the PSP RAM base to find the recompiled function. */
    if (!fn && target >= SR_RAM_BASE && target < SR_GUEST_RAM_END) {
        if (target == 0x08000000u) return dispatch_report_normalized_null(s, target, "RELOC_FIXUP");
        fn = sr_lookup(target - 0x08000000u);
        if (fn) {
            static int reloc_fixup_n = 0;
            if (reloc_fixup_n < 20) {
                fprintf(stderr, "RELOC_FIXUP: target 0x%08" PRIx32 " -> 0x%08" PRIx32 " (found recompiled fn)\n",
                        target, target - 0x08000000u);
                reloc_fixup_n++;
            }
            target = target - 0x08000000u;  /* use corrected target for logging */
        }
    }
    /* MIPS segment-bit normalization. The game returns through `jr $ra` with cached/
     * uncached kernel-segment addresses (kseg0 0x80000000..0x9FFFFFFF, kseg1
     * 0xA0000000..0xBFFFFFFF) and 0xC0000000+ kernel-window targets. The recompiler
     * maps all code to a flat image-relative (0-based) space, so strip the segment bits
     * (SR_PHYS mask) before the lookup. Without this, those returns miss the table and the
     * thread spins forever on "dispatch miss" (observed: the launcher thread never reaches
     * sceDisplaySetFrameBuf, so no frame is ever presented -> black screen / watchdog). */
    if (!fn) {
        uint32_t phys = target & 0x1FFFFFFFu;
        if (phys != target) {
            if (phys == 0u) return dispatch_report_normalized_null(s, target, "KSEG_FIXUP");
            fn = sr_lookup(phys);
            if (fn) {
                static int kseg_fixup_n = 0;
                if (kseg_fixup_n < 20) {
                    fprintf(stderr, "KSEG_FIXUP: target 0x%08" PRIx32 " -> 0x%08" PRIx32 " (found recompiled fn)\n",
                            target, phys);
                    kseg_fixup_n++;
                }
                target = phys;  /* use normalized target for logging */
            }
        }
    }
    /* Late-import bridge (Track B contract, sr_hle_resolve_late_import in hle.c).
     * A miss that survives the reloc/kseg fixups above is usually a call into a
     * runtime-loaded module (dynamic import stub, e.g. launcher pc 0x0000efec) whose
     * export table was populated after static codegen. Ask the late-import registry:
     *   - a rebased guest export address: resolve the current body for this call,
     *     then continue on the normal hit path;
     *   - SR_HLE_LATE_BUILTIN: the id is a built-in HLE handler — trap into sr_syscall
     *     with the standard HLE return convention (v0 = result, pc = ra);
     *   - 0: unresolved — fall through to the existing miss handling unchanged. */
    if (!fn) {
        uint32_t late = sr_hle_resolve_late_import(target);
        if (late == SR_HLE_LATE_BUILTIN) {
            /* A built-in handler reached by the COSIM guest lane is an import like any other:
             * refused, so its host-side effect happens only in the HLE lane (#2201). */
            if (sr_guest_lane_refuse_import(s, target)) return SR_GUEST_INTERP_FLOW_FATAL;
            static int late_hle_n = 0;
            if (late_hle_n < 20) {
                fprintf(stderr, "LATE_IMPORT_HLE: target=0x%08" PRIx32 " from pc=0x%08" PRIx32 " -> sr_syscall\n",
                        target, s->pc);
                late_hle_n++;
            }
            sr_hle_call(s, target);
            return SR_GUEST_INTERP_AOT_HANDOFF;
        }
        if (late != 0 && late != target) {
            /* Normalize the resolved export the same way direct targets are. */
            uint32_t resolved = late;
            fn = sr_lookup(resolved);
            if (!fn && (resolved & 0x1FFFFFFFu) != resolved) {
                resolved &= 0x1FFFFFFFu;
                if (resolved == 0u)
                    return dispatch_report_normalized_null(s, target, "late import");
                fn = sr_lookup(resolved);
            }
            if (fn) {
                /* The registry owns this binding's lifetime. A persistent table
                 * alias would bypass unload and same-address reload (#593). */
                static int late_resolve_n = 0;
                if (late_resolve_n < 20) {
                    fprintf(stderr, "LATE_IMPORT_RESOLVE: target=0x%08" PRIx32 " -> 0x%08" PRIx32 "\n",
                            target, resolved);
                    late_resolve_n++;
                }
                target = resolved;  /* use resolved target for logging below */
            } else {
                static int late_dangle_n = 0;
                if (late_dangle_n < 20) {
                    fprintf(stderr, "LATE_IMPORT_DANGLE: target=0x%08" PRIx32 " resolved to 0x%08" PRIx32 " "
                            "but no recompiled body — falling through to miss path\n",
                            target, late);
                    late_dangle_n++;
                }
            }
        }
    }
    if (fn) {
        /* TD-27 stale redirect: the registered AOT body was translated from
         * bytes the guest has since overwritten (see src/rt/stale_code.h).
         * Run the live bytes through the interpreter instead of calling fn.
         * Gate off, sr_stale_block_is_stale() is one cached-flag branch
         * returning 0, so this stays exactly on the current path. */
        if (sr_stale_block_is_stale(target)) {
            sr_perf_interp_set_reason(SR_PERF_INTERP_STALE_BLOCK);
            return dispatch_run_interp(s, target, call_boundary, drain);
        }
        uint64_t start_ns = 0;
        SrProfEntry *prof_entry = NULL;
        if (g_prof_enabled) {
            prof_entry = prof_lookup(target);
            if (prof_entry) {
                prof_entry->call_count++;
            }
            start_ns = SR_HOST_CLOCK();
        }

        if (s_displog) {
            fprintf(stderr, "  -> calling fn %p for 0x%08" PRIx32 ", s->r[29]=0x%08" PRIx32 " sr_timeslice=%d\n",
                    (void*)fn, target, s->r[29],
                    atomic_load_explicit(&sr_timeslice, memory_order_relaxed));
        }
        dispatch_call_aot(fn, s, target, call_boundary, drain);

        if (g_prof_enabled && prof_entry) {
            prof_entry->duration_ns += (SR_HOST_CLOCK() - start_ns);
        }

        if (s_displog) {
            fprintf(stderr, "  <- returned from fn %p for 0x%08" PRIx32 ", s->r[29]=0x%08" PRIx32 " sr_timeslice=%d\n", (void*)fn, target, s->r[29], atomic_load_explicit(&sr_timeslice, memory_order_relaxed));
        }
    } else {
        {
            static int miss_dump_registered = 0;
            if (!miss_dump_registered) {
                miss_dump_registered = 1;
                atexit(dump_dispatch_misses);
            }
            uint32_t h = (target * 2654435761u) & (MISS_HASH_SIZE - 1);
            int found = 0;
            for (int i = 0; i < 16; i++) {
                uint32_t idx = (h + i) & (MISS_HASH_SIZE - 1);
                if (g_miss_table[idx].used && g_miss_table[idx].target == target) { found = 1; break; }
                if (!g_miss_table[idx].used && g_miss_count < MISS_HASH_SIZE) {
                    g_miss_table[idx].used = 1u;
                    g_miss_table[idx].target = target;
                    g_miss_table[idx].pc = s->pc;
                    g_miss_table[idx].ra = s->r[31];
                    g_miss_count++;
                    fprintf(stderr, "DISPATCH_MISS_NEW[%d]: target=0x%08" PRIx32 " caller_pc=0x%08" PRIx32 " ra=0x%08" PRIx32 " uid=0x%" PRIx32 "\n",
                            g_miss_count, target, s->pc, s->r[31], sched_current_uid());
                    found = 1;
                    break;
                }
            }
            (void)found;
        }
        /* A valid executable miss is not a fabricated success. Only bytes inside an
         * explicitly registered executable span may execute; the interpreter itself
         * hands off at a registered AOT destination it reaches by an unlinked
         * transfer (a linked one calls it and resumes). Every rejection leaves the rejected
         * instruction's architectural effects unapplied and propagates to the public
         * dispatch wrapper, which terminates instead of resuming native code as if the
         * guest transfer had succeeded. */
        sr_perf_interp_set_reason(SR_PERF_INTERP_DISPATCH_MISS);
        return dispatch_run_interp(s, target, call_boundary, drain);
    }
    return dispatch_after_aot(s, call_boundary, drain);
}

static int dispatch_try(CpuState *s, uint32_t target) {
    return dispatch_try_with_boundary(s, target, NULL, SR_DRAIN_CHAIN);
}

void dispatch_tail_step(CpuState *s, uint32_t target) {
    /* A computed transfer onto a live call's resume PC is that call's return: the drain ends
     * and the call site's end check unwinds to it. */
    if (sr_aot_return_boundary_capture_tail_return(s, target)) return;
    if (dispatch_try_with_boundary(s, target, NULL, SR_DRAIN_SEGMENT) < 0) {
        /* The COSIM guest lane refused an import under the step: the step returns to its
         * drain with the fatal flow pending. The refused body recorded no transfer, so the
         * drain stops there, and the drain's own boundary reports the flow (#2196). */
        if (sr_dispatch_unwind_requested && s->flow_kind == SR_FLOW_FATAL) return;
        sr_flight_fatal(SR_FLIGHT_KIND_FATAL_DISPATCH, target, 0u, 0u);
        fflush(stderr);
        exit(1);
    }
}

static int dispatch_call_try_at(CpuState *s, uint32_t target, uint32_t resume_pc,
                                uint8_t site_boundary) {
    if ((resume_pc & 3u) != 0u) {
        return SR_GUEST_INTERP_MISALIGNED_PC;
    }
    SrGuestInterpCallBoundary boundary = {
        .resume_pc = resume_pc, .entry_sp = s->r[29], .owes_entry_sp = 1u,
        .site_boundary = site_boundary };
    return dispatch_try_with_boundary(s, target, &boundary, SR_DRAIN_CHAIN);
}

int dispatch_call_try(CpuState *s, uint32_t target, uint32_t resume_pc) {
    return dispatch_call_try_at(s, target, resume_pc, 0u);
}

void dispatch(CpuState *s, uint32_t target) {
    if (dispatch_try(s, target) < 0) {
        /* The COSIM guest lane refused an import under the transfer: return with the fatal
         * flow pending. Its only caller, the interpreter, returns at once (#2196). */
        if (sr_dispatch_unwind_requested && s->flow_kind == SR_FLOW_FATAL) return;
        sr_flight_fatal(SR_FLIGHT_KIND_FATAL_DISPATCH, target, 0u, 0u);
        fflush(stderr);
        exit(1);
    }
}

void dispatch_call(CpuState *s, uint32_t target, uint32_t resume_pc) {
    if (dispatch_call_try(s, target, resume_pc) < 0) {
        sr_flight_fatal(SR_FLIGHT_KIND_FATAL_DISPATCH, target, resume_pc, 0u);
        fflush(stderr);
        exit(1);
    }
}

/* Set only while the COSIM guest lane runs (src/rt/domain_mode.c, #2148): an import it
 * reaches is refused with SR_FLOW_FATAL, and the dispatch boundaries (dispatch_tail_step,
 * dispatch and the interpreter's result above, the call boundaries below) return through
 * that refusal to the lane's entry instead of ending the run. 0 everywhere else. */
volatile int sr_dispatch_unwind_requested;

/* The COSIM guest lane's import refusal (#2148, #2201): while the lane holds
 * (sr_guest_lane_hold), an import it reaches -- through its stub (sr_import_call) or the
 * late-import bridge (dispatch) -- runs no handler. Running one would apply a host-side
 * effect the HLE lane applies again, and a handler that blocks would switch fibers inside
 * the held lane. The lane unwinds instead, through the boundaries that honour the flag, and
 * the call is reported NOT_COMPARED with the first refused NID. Returns 1 when refused. */
int sr_guest_lane_refuse_import(CpuState *s, uint32_t nid) {
    if (!sr_guest_lane_hold.held) return 0;
    if (sr_guest_lane_hold.nested_nid == 0u) sr_guest_lane_hold.nested_nid = nid;
    sr_dispatch_unwind_requested = 1;
    s->flow_kind = SR_FLOW_FATAL;
    s->flow_target = nid;
    return 1;
}

/* The interpreter's linked call into a native body (guest_interp.c): dispatch_call, except
 * that a COSIM guest-lane refusal under the call returns 1, and the interpreter then returns
 * with the fatal flow pending instead of running on at resume_pc (#2196). 0 when the call
 * returned; any other failure ends the run, as dispatch_call does. */
int dispatch_call_interp(CpuState *s, uint32_t target, uint32_t resume_pc, int checked) {
    if (checked) {
        /* The interpreter's invoker honours an unwind, so the call is checked as a generated
         * site's is (dispatch_call_checked): a callee that returns past the interpreter's run,
         * as a coroutine switch back to the context that resumed it does, unwinds to that
         * return instead of stopping at this call, and the interpreter returns at once. */
#ifdef SR_VERIFY
        sr_verify_suppress_direct = 1;   /* sampled with its target where the callee is native */
#endif
        const int refused = sr_aot_return_boundary_begin(s, resume_pc, resume_pc - 8u, 1u);
#ifdef SR_VERIFY
        sr_verify_suppress_direct = 0;
#endif
        if (refused) return 1;
        if (dispatch_call_try_at(s, target, resume_pc, 1u) < 0) {
            if (sr_dispatch_unwind_requested && s->flow_kind == SR_FLOW_FATAL) {
                (void)sr_aot_return_boundary_end(s);
                return 1;
            }
            sr_flight_fatal(SR_FLIGHT_KIND_FATAL_DISPATCH, target, resume_pc, 0u);
            fflush(stderr);
            exit(1);
        }
        if (!sr_aot_return_boundary_end(s)) return 0;
        return s->flow_kind == SR_FLOW_FATAL ? 1 : 2;
    }
    if (dispatch_call_try(s, target, resume_pc) < 0) {
        if (sr_dispatch_unwind_requested && s->flow_kind == SR_FLOW_FATAL) return 1;
        sr_flight_fatal(SR_FLIGHT_KIND_FATAL_DISPATCH, target, resume_pc, 0u);
        fflush(stderr);
        exit(1);
    }
    return 0;
}

/* A dispatch_call frame is otherwise a wall to a guest return past it: its caller runs its
 * own continuation whatever the callee did. A generated call site honours the end check
 * instead, as at a direct call, so the call gets the same boundary. Under it, native code
 * run for the call -- a native callee, or the native body an interpreted callee hands its
 * frame to -- returns into this boundary, and a return elsewhere (a longjmp) unwinds the
 * frames between as it does natively (#1034, #1935). */
static inline int dispatch_call_site(CpuState *s, uint32_t target, uint32_t resume_pc,
                                     uint32_t site_flags, uint32_t caller_body, uint32_t caller_sp) {
#ifdef SR_VERIFY
    sr_verify_suppress_direct = 1;   /* sampled with its target where the callee is native */
#endif
    const int refused = sr_aot_return_boundary_begin(s, resume_pc, resume_pc - 8u, 1u);
#ifdef SR_VERIFY
    sr_verify_suppress_direct = 0;
#endif
    if (refused) return 1;
    if (site_flags != 0u) {
        SrAotReturnBoundary *site = sr_aot_return_boundary_top;
        site->flags |= site_flags;
        site->caller_body = caller_body;
        site->caller_sp = caller_sp;
    }
    if (dispatch_call_try_at(s, target, resume_pc, 1u) < 0) {
        if (sr_dispatch_unwind_requested && s->flow_kind == SR_FLOW_FATAL) {
            /* The COSIM guest lane refused an import: unwind as a direct call does. */
            (void)sr_aot_return_boundary_end(s);
            return 1;
        }
        sr_flight_fatal(SR_FLIGHT_KIND_FATAL_DISPATCH, target, resume_pc, 0u);
        fflush(stderr);
        exit(1);
    }
    return sr_aot_return_boundary_end(s);
}

int dispatch_call_checked(CpuState *s, uint32_t target, uint32_t resume_pc) {
    return dispatch_call_site(s, target, resume_pc, 0u, 0u, 0u);
}

int dispatch_call_checked_at(CpuState *s, uint32_t target, uint32_t resume_pc,
                             uint32_t caller_body, uint32_t caller_sp) {
    return dispatch_call_site(s, target, resume_pc, SR_BOUNDARY_SITE, caller_body, caller_sp);
}

/* An interpreted linked call hands its live frame to a native body (the interpreter's AOT
 * handoff). That body's chain ends in the call's return, so it is checked against the
 * call's resume PC: under a checked site it returns into the site's boundary, which
 * unwinds a return elsewhere; any other caller runs its own continuation, so the body gets
 * a boundary of its own and a return elsewhere is the named #1034 stop. */
int dispatch_call_continue(CpuState *s, uint32_t target, const SrGuestInterpCallBoundary *call) {
    const SrGuestInterpCallBoundary rest = {
        .resume_pc = call->resume_pc, .entry_sp = call->entry_sp,
        .site_boundary = call->site_boundary,
        .continuation = 1u, .redispatch = call->redispatch };
    if (dispatch_try_with_boundary(s, target, &rest, SR_DRAIN_CHAIN) < 0) {
        /* The COSIM guest lane refused an import: the interpreter returns with the
         * fatal flow pending, and its dispatch reports it to the lane's entry. */
        if (sr_dispatch_unwind_requested && s->flow_kind == SR_FLOW_FATAL) return 1;
        sr_flight_fatal(SR_FLIGHT_KIND_FATAL_DISPATCH, target, call->resume_pc, 0u);
        fflush(stderr);
        exit(1);
    }
    if (!call->site_boundary) return 0;
    const SrAotReturnBoundary *site = sr_aot_return_boundary_top;
    if (sr_aot_return_boundary_depth <= sr_aot_return_boundary_floor || site == NULL ||
        site->state != s || !site->has_resume_pc || site->resume_pc != call->resume_pc) {
        return 0;
    }
    return site->unwinding != 0u ||
           ((site->observed_target >> 32) != 0u &&
            (uint32_t)site->observed_target != call->resume_pc);
}

/* A host entry is a linked call that returns to the host (#1375, recomp.h). The AOT tier
 * accepts the body's `jr $ra` to SR_HOST_RETURN_PC at its return boundary, and the
 * interpreter returns at the call boundary instead of fetching from that address. A native
 * body that returns anywhere else stops as the named #1034 mismatch. */
void dispatch_from_host(CpuState *s, uint32_t entry) {
    dispatch_call(s, entry, SR_HOST_RETURN_PC);
}

/* ---- Resume at a PC (#2172; "Resume at a PC" in docs/ARCHITECTURE.md) ------------------- */

const SrResumeFrame *sr_resume_request;
void (*sr_resume_import)(CpuState *s, uint32_t nid);

/* An import stub's whole body is its import: the guest word it starts with is `jr $ra`, and the
 * syscall sits in the delay slot. */
#define RESUME_STUB_FIRST_WORD 0x03e00008u

/* The state-resumable bodies, by entry address, each with the function registered for it: a
 * frame list may name only a body whose registration still holds. Open addressing; a body
 * registers again whenever sr_register_all runs. */
typedef struct {
    uint32_t body;
    uint32_t used;
    RecompFn fn;
} SrResumeBody;
static SrResumeBody *s_resume_bodies;
static size_t s_resume_body_capacity;
static size_t s_resume_body_count;

static SrResumeBody *resume_body_slot(SrResumeBody *table, size_t capacity, uint32_t body) {
    size_t index = (size_t)(body * 2654435761u) & (capacity - 1u);
    while (table[index].used && table[index].body != body) index = (index + 1u) & (capacity - 1u);
    return &table[index];
}

void sr_resume_register_body(uint32_t body, RecompFn fn) {
    sr_resume_build = 1;
    if ((s_resume_body_count + 1u) * 2u > s_resume_body_capacity) {
        const size_t capacity = s_resume_body_capacity ? s_resume_body_capacity * 2u : 256u;
        SrResumeBody *grown = calloc(capacity, sizeof *grown);
        if (grown == NULL) {
            fprintf(stderr, "sr_resume_register_body: out of memory at 0x%08" PRIx32 "\n", body);
            fflush(stderr);
            exit(1);
        }
        for (size_t i = 0; i < s_resume_body_capacity; i++) {
            if (s_resume_bodies[i].used)
                *resume_body_slot(grown, capacity, s_resume_bodies[i].body) = s_resume_bodies[i];
        }
        free(s_resume_bodies);
        s_resume_bodies = grown;
        s_resume_body_capacity = capacity;
    }
    SrResumeBody *slot = resume_body_slot(s_resume_bodies, s_resume_body_capacity, body);
    if (!slot->used) s_resume_body_count++;
    slot->body = body;
    slot->used = 1u;
    slot->fn = fn;
}

size_t sr_resume_body_count(void) { return s_resume_body_count; }

static RecompFn resume_body_fn(uint32_t body) {
    if (sr_module_code_resumable(body)) return sr_module_code_lookup(body, NULL);
    if (s_resume_body_capacity == 0u) return NULL;
    const SrResumeBody *slot = resume_body_slot(s_resume_bodies, s_resume_body_capacity, body);
    return slot->used ? slot->fn : NULL;
}

const char *sr_resume_status_name(SrResumeStatus status) {
    switch (status) {
    case SR_RESUME_OK: return "ok";
    case SR_RESUME_NO_FRAMES: return "no-frames";
    case SR_RESUME_SCOPE_LIVE: return "callback-or-interrupt-live";
    case SR_RESUME_SUSPENDED_STACK: return "suspended-stack";
    case SR_RESUME_TAIL_CHAIN_LIVE: return "tail-chain-live";
    case SR_RESUME_FOREIGN_STATE: return "foreign-cpu-state";
    case SR_RESUME_ROOT_NOT_HOST_ENTRY: return "root-not-host-entry";
    case SR_RESUME_RETURN_IN_FLIGHT: return "return-in-flight";
    case SR_RESUME_FRAME_NOT_DESCRIBED: return "frame-not-described";
    case SR_RESUME_FRAME_CHAIN: return "frame-chain";
    case SR_RESUME_FRAME_SP: return "frame-sp";
    case SR_RESUME_NOT_PARKED: return "not-parked";
    case SR_RESUME_TOO_MANY_FRAMES: return "too-many-frames";
    case SR_RESUME_BAD_FRAMES: return "bad-frames";
    case SR_RESUME_BODY_NOT_REGISTERED: return "body-not-registered";
    case SR_RESUME_BODY_STALE: return "body-stale";
    case SR_RESUME_BODY_NOT_RESUMABLE: return "body-not-resumable";
    case SR_RESUME_NO_RESUME_POINT: return "no-resume-point";
    case SR_RESUME_POINT_KIND: return "resume-point-kind";
    case SR_RESUME_BUSY: return "resume-busy";
    }
    return "unknown";
}

static SrResumeStatus resume_refuse(SrResumeStatus status, char *detail, size_t detail_cap,
                                    const char *format, ...) {
    if (detail != NULL && detail_cap != 0u) {
        va_list args;
        va_start(args, format);
        vsnprintf(detail, detail_cap, format, args);
        va_end(args);
    }
    return status;
}

/* The entry $sp of the body a call record names: the call's own, or that of a body its tail chain
 * reached. */
static uint32_t boundary_body_sp(const SrAotReturnBoundary *record) {
    return record->flags & SR_BOUNDARY_TAIL ? record->tail_sp : record->call_sp;
}

static void boundary_frame(SrResumeFrame *frame, const SrAotReturnBoundary *record, uint32_t pc,
                           uint32_t kind) {
    memset(frame, 0, sizeof *frame);
    frame->body = record->callee;
    frame->pc = pc;
    frame->kind = kind;
    frame->sp = boundary_body_sp(record);
    if (record->flags & SR_BOUNDARY_TAIL) {
        frame->tail = record->tail_chain;
        frame->call_sp = record->call_sp;
        frame->restore_sp = record->tail_restore_sp;
        frame->release_sp = record->tail_release_sp;
        frame->step = record->tail_step;
        frame->step_restore_sp = record->tail_step_restore_sp;
        frame->step_release_sp = record->tail_step_release_sp;
    }
}

/* `import_nid` names the import the thread waits in, or is NULL for a thread sr_yield parked. */
static SrResumeStatus resume_describe(const SrAotReturnBoundaryStack *stack, const CpuState *s,
                                      const uint32_t *import_nid, SrResumeFrame *frames,
                                      uint32_t capacity, uint32_t *count, char *detail,
                                      size_t detail_cap) {
    const SrAotReturnBoundary *records = stack ? stack->boundaries : sr_aot_return_boundaries;
    const size_t depth = stack ? stack->depth : sr_aot_return_boundary_depth;
    const size_t floor = stack ? stack->floor : sr_aot_return_boundary_floor;
    const size_t drains = stack ? stack->drains_live : sr_tail_drains_live;
    const size_t scopes = stack ? stack->scopes_live : sr_aot_return_boundary_scopes_live;
    if (count != NULL) *count = 0u;
    if (detail != NULL && detail_cap != 0u) detail[0] = '\0';
    if (stack ? stack->suspended : suspended)
        return resume_refuse(SR_RESUME_SUSPENDED_STACK, detail, detail_cap,
                             "a guest coroutine has suspended calls");
    if (depth == 0u || records == NULL)
        return resume_refuse(SR_RESUME_NO_FRAMES, detail, detail_cap, "no live call, or the interpreter runs the thread's first code");
    /* The running fiber is not parked, whatever its records say: inside sr_yield the rest
     * of that yield has still to run. */
    if (stack == NULL)
        return resume_refuse(SR_RESUME_NOT_PARKED, detail, detail_cap,
                             "the running fiber; a thread is parked once sr_yield has switched "
                             "it out");
    /* A scope opened before the thread's first call record leaves the floor at 0. */
    if (floor != 0u || scopes != 0u)
        return resume_refuse(SR_RESUME_SCOPE_LIVE, detail, detail_cap,
                             "%zu callback or interrupt scope(s) open, floor %zu", scopes, floor);
    if (drains != 0u)
        return resume_refuse(SR_RESUME_TAIL_CHAIN_LIVE, detail, detail_cap,
                             "%zu tail drain(s), the last running body 0x%08" PRIx32
                             ", frame %zu of a call resuming at 0x%08" PRIx32,
                             drains, stack->drain_body, depth, records[depth - 1u].resume_pc);
    if (depth > SR_RESUME_MAX_FRAMES || depth > capacity)
        return resume_refuse(SR_RESUME_TOO_MANY_FRAMES, detail, detail_cap,
                             "%zu frames, room for %" PRIu32, depth, capacity);
    for (size_t k = 0; k < depth; k++) {
        const SrAotReturnBoundary *record = &records[k];
        if (record->flags & (SR_BOUNDARY_SP_OUT | SR_BOUNDARY_SP_SPLIT))
            return resume_refuse(SR_RESUME_TAIL_CHAIN_LIVE, detail, detail_cap,
                                 "frame %zu has a stack switch in progress", k);
        if (record->state != s)
            return resume_refuse(SR_RESUME_FOREIGN_STATE, detail, detail_cap, "frame %zu", k);
        /* A call of such code whose body the record does not name. */
        if ((record->flags & (SR_BOUNDARY_SITE | SR_BOUNDARY_HOST_ENTRY)) != 0u &&
            (record->flags & SR_BOUNDARY_CALLEE) == 0u && record->unwinding == 0u && record->observed_target == 0u) {
            if (record->flags & SR_BOUNDARY_INTERPRETED)
                return resume_refuse(SR_RESUME_FRAME_NOT_DESCRIBED, detail, detail_cap,
                                     "frame %zu, the call resuming at 0x%08" PRIx32
                                     ": the interpreter runs its body 0x%08" PRIx32, k, record->resume_pc,
                                     record->callee);
            return resume_refuse(SR_RESUME_FRAME_NOT_DESCRIBED, detail, detail_cap,
                                 "frame %zu, the call resuming at 0x%08" PRIx32
                                 ": the dispatcher is choosing its body", k, record->resume_pc);
        }
        if (record->unwinding != 0u || record->observed_target != 0u)
            return resume_refuse(SR_RESUME_RETURN_IN_FLIGHT, detail, detail_cap, "frame %zu", k);
        if (k == 0u) {
            if (!record->has_resume_pc || record->resume_pc != SR_HOST_RETURN_PC ||
                !record->dispatch_owned ||
                (record->flags & (SR_BOUNDARY_CALLEE | SR_BOUNDARY_HOST_ENTRY)) !=
                    (SR_BOUNDARY_CALLEE | SR_BOUNDARY_HOST_ENTRY))
                return resume_refuse(SR_RESUME_ROOT_NOT_HOST_ENTRY, detail, detail_cap,
                                     "resume 0x%08" PRIx32 ", flags 0x%" PRIx32,
                                     record->resume_pc, record->flags);
        } else {
            const SrAotReturnBoundary *below = &records[k - 1u];
            if (!record->has_resume_pc || record->dispatch_owned ||
                (record->flags & (SR_BOUNDARY_CALLEE | SR_BOUNDARY_SITE)) !=
                    (SR_BOUNDARY_CALLEE | SR_BOUNDARY_SITE))
                return resume_refuse(SR_RESUME_FRAME_NOT_DESCRIBED, detail, detail_cap,
                                     "frame %zu, the call resuming at 0x%08" PRIx32,
                                     k, record->resume_pc);
            if (record->caller_body != below->callee)
                return resume_refuse(SR_RESUME_FRAME_CHAIN, detail, detail_cap,
                                     "frame %zu: called from body 0x%08" PRIx32
                                     ", the call below entered 0x%08" PRIx32,
                                     k, record->caller_body, below->callee);
            if (record->caller_sp != boundary_body_sp(below))
                return resume_refuse(SR_RESUME_FRAME_SP, detail, detail_cap,
                                     "frame %zu: body 0x%08" PRIx32 " entered at $sp 0x%08" PRIx32
                                     ", its call at 0x%08" PRIx32,
                                     k - 1u, below->callee, record->caller_sp, boundary_body_sp(below));
            boundary_frame(&frames[k - 1u], below, record->resume_pc, SR_RESUME_POINT_CALL);
        }
    }
    const SrAotReturnBoundary *top = &records[depth - 1u];
    if (import_nid != NULL) {
        if (resume_body_fn(top->callee) != NULL || !sr_inrange_n(top->callee, 4u) ||
            MEM_R32(top->callee) != RESUME_STUB_FIRST_WORD)
            return resume_refuse(SR_RESUME_NOT_PARKED, detail, detail_cap,
                                 "import 0x%08" PRIx32 " was not called through its stub: body 0x%08"
                                 PRIx32 " of frame %zu", *import_nid, top->callee, depth - 1u);
        boundary_frame(&frames[depth - 1u], top, *import_nid, SR_RESUME_POINT_IMPORT);
        if (count != NULL) *count = (uint32_t)depth;
        return SR_RESUME_OK;
    }
    if (!(top->flags & SR_BOUNDARY_PARKED) || top->park_body != top->callee)
        return resume_refuse(SR_RESUME_NOT_PARKED, detail, detail_cap,
                             "body 0x%08" PRIx32 " of frame %zu", top->callee, depth - 1u);
    if (top->park_sp != boundary_body_sp(top))
        return resume_refuse(SR_RESUME_FRAME_SP, detail, detail_cap,
                             "frame %zu: body 0x%08" PRIx32 " entered at $sp 0x%08" PRIx32
                             ", its call at 0x%08" PRIx32,
                             depth - 1u, top->callee, top->park_sp, boundary_body_sp(top));
    boundary_frame(&frames[depth - 1u], top, top->park_pc, top->park_kind);
    if (count != NULL) *count = (uint32_t)depth;
    return SR_RESUME_OK;
}

SrResumeStatus sr_resume_describe(const SrAotReturnBoundaryStack *stack, const CpuState *s,
                                  SrResumeFrame *frames, uint32_t capacity, uint32_t *count,
                                  char *detail, size_t detail_cap) {
    return resume_describe(stack, s, NULL, frames, capacity, count, detail, detail_cap);
}

SrResumeStatus sr_resume_describe_import(const SrAotReturnBoundaryStack *stack, const CpuState *s,
                                         uint32_t nid, SrResumeFrame *frames, uint32_t capacity,
                                         uint32_t *count, char *detail, size_t detail_cap) {
    return resume_describe(stack, s, &nid, frames, capacity, count, detail, detail_cap);
}

/* The descent in progress: dispatch_resume_from_host enters the outermost body, whose call
 * point enters the next (sr_resume_inner), down to the parked one. Nothing yields on the way,
 * so this is not per-fiber state. */
static struct {
    const SrResumeFrame *frames;
    uint32_t count;
    uint32_t next;
    uint32_t inner;   /* the frames sr_resume_inner has gone on to; each is entered once */
    uint32_t probe;
    uint32_t probe_kind;
    uint32_t probe_callee;
} s_resume;

void dispatch_record_resume_fault(void) { dispatch_record_semantic_stop_issue("resume-fault", 2172u); }

static void resume_fatal(CpuState *s, const char *what, uint32_t body, uint32_t pc) {
    fprintf(stderr, "SEMANTIC_BOUNDARY: RESUME_FAULT: %s body=0x%08" PRIx32 " pc=0x%08" PRIx32 "\n",
            what, body, pc);
    dispatch_record_resume_fault();
    if (s != NULL) {
        s->flow_kind = SR_FLOW_FATAL;
        s->flow_target = pc;
    }
    sr_flight_fatal(SR_FLIGHT_KIND_FATAL_DISPATCH, body, pc, 0u);
    fflush(stderr);
    exit(1);
}

SrResumeEntry sr_resume_take(CpuState *s, uint32_t body) {
    const SrResumeFrame *frame = sr_resume_request;
    sr_resume_request = NULL;
    if (frame == NULL || frame->body != body)
        resume_fatal(s, "resume-body-mismatch", body, frame != NULL ? frame->pc : 0u);
    const SrResumeEntry entry = { frame->pc, frame->kind, frame->sp, s_resume.probe };
    return entry;
}

static void resume_enter(CpuState *s) {
    const SrResumeFrame *frame = &s_resume.frames[s_resume.next++];
    if (frame->kind == SR_RESUME_POINT_IMPORT) {
        s_resume.frames = NULL;   /* always the innermost frame (sr_resume_validate) */
        sr_resume_import(s, frame->pc);
        return;
    }
    RecompFn fn = resume_body_fn(frame->body);
    if (fn == NULL) resume_fatal(s, "resume-body-unregistered", frame->body, frame->pc);
    if (s_resume.next == s_resume.count) s_resume.frames = NULL;
    sr_resume_request = frame;
    const SrModuleEntry image = sr_module_enter(frame->body);   /* a tail chain can cross modules (#3974) */
    fn(s);
    sr_module_leave(image);
}

/* The body a computed tail step reached, or one the step's own drain runs behind it. */
static void resume_step(CpuState *s) {
    const SrResumeFrame *frame = &s_resume.frames[s_resume.next];
    if (frame->step)
        sr_tail_segment_resumed(s, frame->step, frame->step_restore_sp, frame->step_release_sp, resume_enter);
    else
        resume_enter(s);
}

/* dispatch_tail_step from the middle of its body: the rest of that dispatch follows. */
static void resume_computed(CpuState *s) {
    const uint32_t target = s_resume.frames[s_resume.next].body;
    dispatch_call_aot(NULL, s, target, NULL, SR_DRAIN_SEGMENT);
    if (dispatch_after_aot(s, NULL, SR_DRAIN_SEGMENT) < 0) {
        sr_flight_fatal(SR_FLIGHT_KIND_FATAL_DISPATCH, target, 0u, 0u);
        fflush(stderr);
        exit(1);
    }
}

void sr_resume_inner(CpuState *s) {
    if (s_resume.frames == NULL || s_resume.next >= s_resume.count)
        resume_fatal(s, "resume-frames-exhausted", 0u, 0u);
    const SrResumeFrame *frame = &s_resume.frames[s_resume.next];
    /* A frame reached twice would be reached for ever: a fault of the descent, which stops by name before
     * the host's stack is full. So does a descent the stack has no room for. */
    if (s_resume.inner++ != s_resume.next) resume_fatal(s, "resume-descent-stuck", frame->body, frame->pc);
    const int room = dispatch_host_stack_preflight();
    if (room < 0) {
        dispatch_report_host_stack_boundary(room);
        resume_fatal(s, "resume-host-stack", frame->body, frame->pc);
    }
    if (frame->tail)
        sr_tail_drain_resumed(s, frame->tail, frame->restore_sp, frame->release_sp,
                              frame->tail & SR_RESUME_TAIL_COMPUTED ? resume_computed : resume_enter);
    else
        resume_enter(s);
}

int dispatch_call_resumed(CpuState *s, uint32_t resume_pc) {
    if (s_resume.frames == NULL || s_resume.next >= s_resume.count)
        resume_fatal(s, "resume-frames-exhausted", 0u, resume_pc);
    const SrResumeFrame *callee = &s_resume.frames[s_resume.next];
    const uint32_t target = callee->body;
    const SrGuestInterpCallBoundary boundary = {
        .resume_pc = resume_pc, .entry_sp = callee->tail ? callee->call_sp : callee->sp,
        .owes_entry_sp = 1u, .site_boundary = 1u };
    dispatch_call_aot(NULL, s, target, &boundary, SR_DRAIN_CHAIN);
    if (dispatch_after_aot(s, &boundary, SR_DRAIN_CHAIN) < 0) {
        sr_flight_fatal(SR_FLIGHT_KIND_FATAL_DISPATCH, target, resume_pc, 0u);
        fflush(stderr);
        exit(1);
    }
    return sr_aot_return_boundary_end(s);
}

void sr_resume_probe_hit(uint32_t kind, uint32_t callee) {
    s_resume.probe_kind = kind;
    s_resume.probe_callee = callee;
}

void sr_resume_no_point(CpuState *s, uint32_t body, const SrResumeEntry *entry) {
    if (entry->probe) {
        s_resume.probe_kind = 0u;
        return;
    }
    resume_fatal(s, "resume-point-missing", body, entry->pc);
}

/* What a chain owes: nothing without a chain, and no $sp it does not name. */
static int resume_chain_ok(uint32_t chain, uint32_t restore_sp, uint32_t release_sp) {
    if (chain != 0u && (chain & ~(SR_TAIL_OWES | SR_TAIL_RELEASES)) != SR_RESUME_TAIL) return 0;
    return (restore_sp == 0u || (chain & SR_TAIL_OWES)) && (release_sp == 0u || (chain & SR_TAIL_RELEASES));
}

SrResumeStatus sr_resume_validate(CpuState *s, const SrResumeFrame *frames, uint32_t count,
                                  char *detail, size_t detail_cap) {
    if (detail != NULL && detail_cap != 0u) detail[0] = '\0';
    if (frames == NULL || count == 0u)
        return resume_refuse(SR_RESUME_BAD_FRAMES, detail, detail_cap, "no frames");
    if (count > SR_RESUME_MAX_FRAMES)
        return resume_refuse(SR_RESUME_TOO_MANY_FRAMES, detail, detail_cap, "%" PRIu32 " frames", count);
    if (sr_resume_request != NULL || s_resume.frames != NULL || s_resume.probe)
        return resume_refuse(SR_RESUME_BUSY, detail, detail_cap, "a resume is in progress");
    for (uint32_t k = 0; k < count; k++) {
        const SrResumeFrame *frame = &frames[k];
        const int innermost = k + 1u == count;
        if (frame->kind != SR_RESUME_POINT_ENTRY && frame->kind != SR_RESUME_POINT_YIELD &&
            frame->kind != SR_RESUME_POINT_CALL && frame->kind != SR_RESUME_POINT_IMPORT)
            return resume_refuse(SR_RESUME_BAD_FRAMES, detail, detail_cap,
                                 "frame %" PRIu32 ": kind %" PRIu32, k, frame->kind);
        if (!resume_chain_ok(frame->tail & ~SR_RESUME_TAIL_COMPUTED, frame->restore_sp, frame->release_sp) ||
            !resume_chain_ok(frame->step, frame->step_restore_sp, frame->step_release_sp) ||
            (!frame->tail && frame->call_sp) || (frame->step && !(frame->tail & SR_RESUME_TAIL_COMPUTED)) ||
            frame->tail == SR_RESUME_TAIL_COMPUTED)
            return resume_refuse(SR_RESUME_BAD_FRAMES, detail, detail_cap,
                                 "frame %" PRIu32 ": tail chain %" PRIu32 ", its step's %" PRIu32, k, frame->tail,
                                 frame->step);
        if ((frame->kind == SR_RESUME_POINT_CALL) == innermost)
            return resume_refuse(SR_RESUME_POINT_KIND, detail, detail_cap,
                                 "frame %" PRIu32 " of %" PRIu32 ": kind %" PRIu32,
                                 k, count, frame->kind);
        RecompFn registered = sr_lookup(frame->body);
        if (registered == NULL)
            return resume_refuse(SR_RESUME_BODY_NOT_REGISTERED, detail, detail_cap,
                                 "frame %" PRIu32 ": body 0x%08" PRIx32, k, frame->body);
        if (sr_stale_block_is_stale(frame->body))
            return resume_refuse(SR_RESUME_BODY_STALE, detail, detail_cap,
                                 "frame %" PRIu32 ": body 0x%08" PRIx32, k, frame->body);
        if (frame->kind == SR_RESUME_POINT_IMPORT) {
            /* The stub has no points of its own and is not entered; the runtime finishes it. */
            if (sr_resume_import == NULL || resume_body_fn(frame->body) != NULL ||
                !sr_inrange_n(frame->body, 4u) || MEM_R32(frame->body) != RESUME_STUB_FIRST_WORD)
                return resume_refuse(SR_RESUME_BODY_NOT_RESUMABLE, detail, detail_cap,
                                     "frame %" PRIu32 ": 0x%08" PRIx32 " is not an import stub this "
                                     "build can finish", k, frame->body);
            continue;
        }
        if (resume_body_fn(frame->body) != registered)
            return resume_refuse(SR_RESUME_BODY_NOT_RESUMABLE, detail, detail_cap,
                                 "frame %" PRIu32 ": body 0x%08" PRIx32, k, frame->body);
        /* Ask the body itself: its switch is the one list of the points it has. */
        s_resume.probe = 1u;
        s_resume.probe_kind = 0u;
        sr_resume_request = frame;
        const SrModuleEntry image = sr_module_enter(frame->body);
        registered(s);
        sr_module_leave(image);
        s_resume.probe = 0u;
        sr_resume_request = NULL;
        if (s_resume.probe_kind != frame->kind)
            return resume_refuse(SR_RESUME_NO_RESUME_POINT, detail, detail_cap,
                                 "frame %" PRIu32 ": body 0x%08" PRIx32 " has no point of kind %"
                                 PRIu32 " at 0x%08" PRIx32, k, frame->body, frame->kind, frame->pc);
        if (!innermost && s_resume.probe_callee != SR_RESUME_ANY_CALLEE && !frames[k + 1u].tail &&
            s_resume.probe_callee != frames[k + 1u].body)
            return resume_refuse(SR_RESUME_FRAME_CHAIN, detail, detail_cap,
                                 "frame %" PRIu32 ": the call returning to 0x%08" PRIx32
                                 " entered 0x%08" PRIx32 ", the frame above runs 0x%08" PRIx32,
                                 k, frame->pc, s_resume.probe_callee, frames[k + 1u].body);
    }
    return SR_RESUME_OK;
}

SrResumeStatus dispatch_resume_from_host(CpuState *s, const SrResumeFrame *frames, uint32_t count,
                                         char *detail, size_t detail_cap) {
    if (detail != NULL && detail_cap != 0u) detail[0] = '\0';
    if (suspended || sr_aot_return_boundary_depth != 0u || sr_aot_return_boundary_floor != 0u ||
        sr_aot_return_boundary_scopes_live != 0u || sr_tail_drains_live != 0u ||
        sr_tail_transfer.pending)
        return resume_refuse(SR_RESUME_BUSY, detail, detail_cap,
                             "the fiber holds %zu call record(s)", sr_aot_return_boundary_depth);
    const SrResumeStatus status = sr_resume_validate(s, frames, count, detail, detail_cap);
    if (status != SR_RESUME_OK) return status;

    const int stack_result = dispatch_host_stack_preflight();
    if (stack_result < 0) {
        dispatch_report_host_stack_boundary(stack_result);
        sr_flight_fatal(SR_FLIGHT_KIND_FATAL_DISPATCH, frames[0].body, SR_HOST_RETURN_PC, 0u);
        fflush(stderr);
        exit(1);
    }
    /* The call records, as the host entry and each direct call site left them: frame k was
     * entered by the call that resumes in frame k - 1. */
    for (uint32_t k = 0; k < count; k++) {
        const uint32_t resume_pc = k == 0u ? SR_HOST_RETURN_PC : frames[k - 1u].pc;
#ifdef SR_VERIFY
        sr_verify_suppress_direct = 1;   /* a rebuilt record is not a call to sample */
#endif
        const int refused = sr_aot_return_boundary_begin(s, resume_pc, resume_pc - 8u, 1u);
#ifdef SR_VERIFY
        sr_verify_suppress_direct = 0;
#endif
        if (refused) {
            fflush(stderr);
            exit(1);
        }
        SrAotReturnBoundary *record = sr_aot_return_boundary_top;
        record->call_sp = frames[k].tail ? frames[k].call_sp : frames[k].sp;
        record->callee = frames[k].body;
        record->flags = SR_BOUNDARY_CALLEE;
        if (frames[k].tail) {
            record->flags |= SR_BOUNDARY_TAIL;
            record->tail_sp = frames[k].sp;
            record->tail_chain = frames[k].tail;
            record->tail_restore_sp = frames[k].restore_sp;
            record->tail_release_sp = frames[k].release_sp;
            record->tail_step = frames[k].step;
            record->tail_step_restore_sp = frames[k].step_restore_sp;
            record->tail_step_release_sp = frames[k].step_release_sp;
            if (frames[k].tail & SR_RESUME_TAIL_COMPUTED) record->flags |= SR_BOUNDARY_COMPUTED;
        }
        if (k == 0u) {
            record->dispatch_owned = 1u;
            record->flags |= SR_BOUNDARY_HOST_ENTRY;
        } else {
            record->caller_body = frames[k - 1u].body;
            record->caller_sp = frames[k - 1u].sp;
            record->flags |= SR_BOUNDARY_SITE;
        }
    }
    s_resume.frames = frames;
    s_resume.count = count;
    s_resume.next = 0u;
    s_resume.inner = 0u;
    /* The rest of the host entry's dispatch_call: the outermost body's chain, its record's
     * end check and any flow it left, exactly as after an uninterrupted body. */
    const SrGuestInterpCallBoundary boundary = {
        .resume_pc = SR_HOST_RETURN_PC, .entry_sp = frames[0].tail ? frames[0].call_sp : frames[0].sp,
        .owes_entry_sp = 1u };
    const uint32_t entry = frames[0].body;
    dispatch_call_aot(NULL, s, entry, &boundary, SR_DRAIN_CHAIN);
    if (dispatch_after_aot(s, &boundary, SR_DRAIN_CHAIN) < 0) {
        sr_flight_fatal(SR_FLIGHT_KIND_FATAL_DISPATCH, entry, SR_HOST_RETURN_PC, 0u);
        fflush(stderr);
        exit(1);
    }
    return SR_RESUME_OK;
}

jmp_buf g_hle_jmp;
int g_hle_depth = 0;

void sr_hle_call(CpuState *s, uint32_t nid) {
    sr_hit_hle = 1;
    g_hle_depth++;
    s->r[2] = sr_syscall(s, nid);
    g_hle_depth--;
    s->pc = s->r[31];
}

void sr_unimplemented(uint32_t pc, const char *reason) {
    fprintf(stderr, "sr_unimplemented: function 0x%08" PRIx32 ": %s\n", pc, reason);
    sr_flight_fatal(SR_FLIGHT_KIND_FATAL_UNIMPLEMENTED, pc, 0u, 0u);
    /* A named stop, not a host crash (AGENTS.md section 6). */
    fflush(stderr);
    exit(1);
}

/* ---- tracing ---- */

static FILE *s_fp = NULL;
/* Call-site gate for the per-instruction trace hooks (see recomp.h). Mirrors "s_fp != NULL":
 * the generated code checks this inline and only calls sr_begin_impl/sr_end_impl when set. */
int sr_trace_active = 0;
static uint32_t s_r[32], s_fi[32], s_vi[128], s_hi, s_lo, s_fcr31, s_pc, s_op;
static unsigned long long s_step = 0;
/* 1 when the instruction sr_begin_impl last saw was admitted and snapshotted. An armed
 * window's sr_end_impl reads this instead of re-testing the window on s_pc, which still
 * names the last ADMITTED instruction when an out-of-window one skipped the snapshot. */
static int s_trace_admitted = 0;

int sr_trace_open(const char *path, const char *target, uint32_t start_pc) {
    s_fp = fopen(path, "wb");
    if (!s_fp) return -1;
    fprintf(s_fp, "# psp-recomp trace v1 oracle=recomp target=%s start_pc=0x%08" PRIx32 "\n",
            target ? target : "unknown", start_pc);
    s_step = 0;
    sr_trace_active = 1;
    return 0;
}

void sr_trace_close(void) {
    if (s_fp) { fflush(s_fp); fclose(s_fp); s_fp = NULL; }
    sr_trace_active = 0;
}

void sr_begin_impl(CpuState *s, uint32_t pc, uint32_t op) {
    if (!s_fp) return;
    /* An armed SR_TRACE_PC window gates the snapshot, not the other way round: the
     * gate costs one range compare per guest instruction and the snapshot runs only
     * for in-window instructions. With no window this test is a single load. */
    s_trace_admitted = 0;
    if (sr_trace_window_armed() && !sr_trace_window_begin_instruction(pc)) return;
    s_trace_admitted = 1;
    memcpy(s_r, s->r, sizeof(s_r));
    memcpy(s_fi, s->fi, sizeof(s_fi));
    memcpy(s_vi, s->v, sizeof(s_vi));
    s_hi = s->hi; s_lo = s->lo; s_fcr31 = s->fcr31;
    s_pc = pc; s_op = op;
}

void sr_end_impl(CpuState *s, uint32_t mem_addr, int mem_size) {
    if (!s_fp) return;
    /* Every emitted step -- import stubs included -- pairs sr_begin with sr_end,
     * and sr_begin_impl resets s_trace_admitted on entry. */
    if (sr_trace_window_armed() && !s_trace_admitted) return;
    char line[4096];
    size_t n = 0;
    n = sr_buf_append(line, sizeof(line), n, "%llu pc=0x%08" PRIx32 " op=0x%08" PRIx32,
                      (unsigned long long)s_step, s_pc, s_op);
    /* Emit the per-step register-write diff in the canonical TRACE_FORMAT.md order
     * (r1..r31, hi, lo, f0..f31, fcr31, v0..v127) so the recompiled-code trace is
     * byte-comparable with the reference interpreter's golden trace. Only registers
     * whose value changed since sr_begin_impl are listed. */
    for (int i = 1; i < 32; i++)
        if (s_r[i] != s->r[i])
            n = sr_buf_append(line, sizeof(line), n, " r%d=0x%08" PRIx32, i, s->r[i]);
    if (s_hi != s->hi)
        n = sr_buf_append(line, sizeof(line), n, " hi=0x%08" PRIx32, s->hi);
    if (s_lo != s->lo)
        n = sr_buf_append(line, sizeof(line), n, " lo=0x%08" PRIx32, s->lo);
    for (int i = 0; i < 32; i++)
        if (s_fi[i] != s->fi[i])
            n = sr_buf_append(line, sizeof(line), n, " f%d=0x%08" PRIx32, i, s->fi[i]);
    if (s_fcr31 != s->fcr31)
        n = sr_buf_append(line, sizeof(line), n, " fcr31=0x%08" PRIx32, s->fcr31);
    /* Compare and print the raw 32-bit register bits (the vi union view of the
     * float VFPU file): comparing the s_vi snapshot against the float view
     * converts through float, and passing a float to %x is undefined varargs
     * behavior. */
    for (int i = 0; i < 128; i++)
        if (s_vi[i] != s->vi[i])
            n = sr_buf_append(line, sizeof(line), n, " v%d=0x%08" PRIx32, i, s->vi[i]);
    /* Memory-write tokens (ascending by address), matching the interpreter. */
    if (mem_size == 1)
        n = sr_buf_append(line, sizeof(line), n, " m8[0x%08" PRIx32 "]=0x%02x",
                          mem_addr, MEM_R8(mem_addr));
    else if (mem_size == 2)
        n = sr_buf_append(line, sizeof(line), n, " m16[0x%08" PRIx32 "]=0x%04x",
                          mem_addr, MEM_R16(mem_addr));
    else if (mem_size == 4)
        n = sr_buf_append(line, sizeof(line), n, " m32[0x%08" PRIx32 "]=0x%08" PRIx32,
                          mem_addr, MEM_R32(mem_addr));
    if (n >= sizeof(line)) n = sizeof(line) - 1;
    if (sr_trace_window_armed()) {
        /* A windowed record carries the canonical line plus the ABSOLUTE value of the
         * registers the operator named, because the diff alone cannot show a value
         * that was written before the window opened. */
        const SrTraceWindowIndices *idx = sr_trace_window_indices();
        char rec[2048];
        size_t m = sr_buf_append(rec, sizeof(rec), 0, "%.*s", (int)n, line);
        for (unsigned i = 0; idx && i < idx->vn; i++)
            m = sr_buf_append(rec, sizeof(rec), m, " abs v%u=0x%08" PRIx32, idx->v[i], s->vi[idx->v[i]]);
        for (unsigned i = 0; idx && i < idx->fn; i++)
            m = sr_buf_append(rec, sizeof(rec), m, " abs f%u=0x%08" PRIx32, idx->f[i], s->fi[idx->f[i]]);
        if (m >= sizeof(rec)) m = sizeof(rec) - 1;
        rec[m] = '\0';
        sr_trace_window_record(s_pc, rec);
    } else {
        line[n] = '\n';
        fwrite(line, 1, n + 1, s_fp);
    }
    s_step++;
    /* A plain trace stops growing past 50M records: the trace closes with a comment line
     * that says so, and the run goes on untraced, as a closed SR_TRACE_PC window does. */
    if (s_step > 50000000ULL) {
        fprintf(s_fp, "# trace closed: past 50000000 records; the run continued untraced\n");
        fprintf(stderr, "sr_end: trace exceeded 50000000 records; trace closed, the run continues untraced\n");
        sr_trace_close();
    }
}

/* The VFPU sum-of-products adder, as a PSP-3000 measured it through vfad and vavg
 * (PSP-VFPU-FUNNEL-001, 2026-10-29, issue #326: 936 cells over .p/.t/.q, 26 operand
 * sets, three S prefixes, two identical passes). sum(a[i] * b[i]) is not a chain of IEEE
 * operations. Each product keeps two guard bits below its 24-bit mantissa; the products are
 * aligned to the largest exponent by truncating their magnitudes, summed as signed
 * integers, the guard bits are dropped by truncation, and only a sum wider than 24 bits is
 * rounded (to nearest, ties to even) as it is normalised. A denormal operand counts as
 * zero, a zero or underflowing sum is +0, and a NaN operand, Inf * 0 or Inf - Inf gives the
 * canonical 0x7f800001. So 2^24 - 1 sums to 2^24 - 2, and 1 - 2^-24 to 1 - 2^-23.
 * Only two FUNNEL-001 cells separate two guard bits from one, so the width rests on them.
 * An unrecorded PSP read (probe case vfpu-wide-dot-matrix, PSP-3000, 2026-11-08, issue #326)
 * returned the same words for every sum-of-products cell it ran: vdot.p, vdot.q, vhdp.q, vcrsp.t, vqmul.q, vtfm4.q, vhtfm4.q
 * and vmmul.q (identity prefixes, finite and special operands, 521 cells), and so did the
 * carry-out cells of probe case vfpu-round-sep (also unrecorded, 2026-11-09: vdot.q
 * (1 + 3 ulp) + 1 gives 2 + 2 ulp, rounded to nearest even, where truncation gives 2 + 1 ulp).
 * The other widths of those forms and every non-identity prefix are not measured.
 *
 * The model runs in 32-bit integers (issue #3997): a product with its guard bits,
 * ((am << GUARD) * (bm << GUARD)) >> (23 + GUARD), is (am * bm) >> (23 - GUARD), below 2^27,
 * so four of them sum to less than 2^29 in magnitude. The 64-bit version this replaced gives the
 * same word for every operand; tests/native/vfpu_interp_selftest.c keeps it verbatim and compares
 * the two. On a 32-bit host it was the slower one: each 64-bit shift, add and negate there takes
 * two or more instructions. */
uint32_t sr_vfpu_dot_bits(const uint32_t *a, const uint32_t *b, int n) {
    enum { GUARD = 2 };
    int32_t ex[4];
    uint32_t mt[4];
    int sg[4], inf_sign = -1, emax = 0;
    for (int i = 0; i < n; i++) {
        const uint32_t ae = (a[i] >> 23) & 0xffu, be = (b[i] >> 23) & 0xffu;
        sg[i] = (int)(((a[i] ^ b[i]) >> 31) & 1u);
        ex[i] = 0;
        mt[i] = 0;
        if (ae == 255u || be == 255u) {
            if ((ae == 255u && ((a[i] & 0x7fffffu) || be == 0u)) ||
                (be == 255u && ((b[i] & 0x7fffffu) || ae == 0u)))
                return 0x7f800001u;
            if (inf_sign >= 0 && inf_sign != sg[i]) return 0x7f800001u;
            inf_sign = sg[i];
            continue;
        }
        if (ae == 0u || be == 0u) continue;
        const uint32_t am = (a[i] & 0x7fffffu) | 0x800000u;
        const uint32_t bm = (b[i] & 0x7fffffu) | 0x800000u;
        mt[i] = (uint32_t)(((uint64_t)am * bm) >> (23 - GUARD));
        ex[i] = (int32_t)ae + (int32_t)be - 127;
    }
    if (inf_sign >= 0) return 0x7f800000u | ((uint32_t)inf_sign << 31);
    for (int i = 0; i < n; i++)
        if (mt[i] && ex[i] > emax) emax = ex[i];
    int32_t total = 0;
    for (int i = 0; i < n; i++) {
        const int d = emax - ex[i];
        const int32_t m = d >= 32 ? 0 : (int32_t)(mt[i] >> d);
        total += sg[i] ? -m : m;
    }
    uint32_t sign = 0u;
    if (total < 0) {
        sign = 0x80000000u;
        total = -total;
    }
    uint32_t mag = (uint32_t)total >> GUARD;
    if (mag == 0u || emax <= 0) return 0u;
    int width = 32 - __builtin_clz(mag);
    if (width > 24) {
        const int sh = width - 24;
        const uint32_t half = 1u << (sh - 1), low = mag & ((1u << sh) - 1u);
        if (low > half || (low == half && ((mag >> sh) & 1u))) mag += half;
        width = 32 - __builtin_clz(mag);
        mag >>= width - 24;
        emax += width - 24;
    } else {
        mag <<= 24 - width;
        emax -= 24 - width;
    }
    if (emax >= 255) return sign | 0x7f800000u;
    if (emax <= 0) return 0u;
    return sign | ((uint32_t)emax << 23) | (mag & 0x7fffffu);
}
