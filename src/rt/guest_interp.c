// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

#include "guest_interp.h"
#include "nk_port.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* mtvc rt, VFPU_CC by its fields: tools/purity_gate.py takes the whole word for an address in user RAM. */
#define OP_MTVC_CC ((0x12u << 26) | (7u << 21) | 131u)

#define SR_EVIDENCE_NO_NIDS /* this file reads the VFPU form table only */
#include "hle_evidence.h"  /* generated: VFPU forms with no recorded evidence (docs/HLE_COVERAGE.md) */

/* ---- Unverified VFPU forms (#1877) -------------------------------------------------
 * A form with no recorded evidence is named once in the run log. Two sources report it:
 *  - The interpreter floor reports the first word it executes in a pattern of the generated
 *    table, but only for the VFPU loads and stores it runs under --lle-cpu (primary opcodes
 *    0x32, 0x35, 0x36, 0x3a, 0x3d, 0x3e). The table's patterns for opcodes 0x34 and 0x3f are
 *    not memory operations and are never reached here.
 *  - Translated code reports from the build, for every pattern (codegen lists the first word
 *    it translated per pattern, and the generated start-up code passes the list to
 *    sr_vfpu_report_unverified_uses), so no check runs on the hot path.
 * Output goes to stderr only: no result or state changes. */
static _Atomic(uint32_t) s_vfpu_floor_noted[SR_VFPU_UNVERIFIED_FORM_COUNT + 1u];
static _Atomic(uint32_t) s_vfpu_built_noted[SR_VFPU_UNVERIFIED_FORM_COUNT + 1u];

FILE *sr_vfpu_evidence_log; /* a test seam: NULL logs to stderr */
void sr_vfpu_evidence_reset(void) { /* a test seam: forget which patterns were already named */
    for (unsigned i = 0u; i <= SR_VFPU_UNVERIFIED_FORM_COUNT; i++) {
        atomic_store_explicit(&s_vfpu_floor_noted[i], 0u, memory_order_relaxed);
        atomic_store_explicit(&s_vfpu_built_noted[i], 0u, memory_order_relaxed);
    }
}
static FILE *vfpu_evidence_stream(void) {
    return sr_vfpu_evidence_log ? sr_vfpu_evidence_log : stderr;
}

static int vfpu_unverified_pattern(uint32_t word) {
    for (unsigned i = 0u; i < SR_VFPU_UNVERIFIED_FORM_COUNT; i++) {
        if ((word & sr_vfpu_unverified_forms[i].mask) == sr_vfpu_unverified_forms[i].match) {
            return (int)i;
        }
    }
    return -1;
}

int sr_vfpu_note_unverified(uint32_t word, uint32_t pc) {
    int i = vfpu_unverified_pattern(word);
    if (i < 0) return 0;
    if (atomic_load_explicit(&s_vfpu_floor_noted[i], memory_order_relaxed) ||
        atomic_exchange_explicit(&s_vfpu_floor_noted[i], 1u, memory_order_acq_rel)) {
        return 1;
    }
    fprintf(vfpu_evidence_stream(),
            "VFPU: unverified: first use of %s (word 0x%08" PRIx32 ") at 0x%08" PRIx32
            ": no recorded evidence (docs/HLE_COVERAGE.md)\n",
            sr_vfpu_unverified_forms[i].forms, word, pc);
    return 1;
}

void sr_vfpu_report_unverified_uses(const SrVfpuUse *uses, uint32_t count) {
    for (uint32_t k = 0u; uses && k < count; k++) {
        int i = vfpu_unverified_pattern(uses[k].word);
        if (i < 0 || atomic_exchange_explicit(&s_vfpu_built_noted[i], 1u, memory_order_acq_rel)) {
            continue;
        }
        fprintf(vfpu_evidence_stream(),
                "VFPU: unverified: translated code uses %s (word 0x%08" PRIx32 ") at 0x%08" PRIx32
                ": no recorded evidence (docs/HLE_COVERAGE.md)\n",
                sr_vfpu_unverified_forms[i].forms, uses[k].word, uses[k].pc);
    }
}

/* Installed by the scheduler (sched.c) when it owns the guest fibers; see recomp.h. */
int (*sr_dispatch_host_stack_remaining)(size_t *remaining_out) = NULL;
int (*sr_dispatch_host_stack_top)(uintptr_t *top_out) = NULL;
/* The direct-call host-stack window (#855; see SR_HOST_STACK_CHECK in recomp.h). */
SrHostStackWindow sr_host_stack_window;

/* The TAIL transfer slot and its drain (#855; see recomp.h). They live here because every
 * build that links generated code or the dispatcher links this file. */
SrTailTransfer sr_tail_transfer;
/* Tail drains on the running fiber that run a body no call record describes. A drain keeps its
 * chain's restore and release on the host stack. For a body run right under a call of a
 * state-resumable body or under the host entry's own, the call's record names both (#2172). For any
 * other, a computed step or a call of the runtime or the interpreter, a thread inside is not
 * described (sr_resume_describe). Swapped with the fiber's return-boundary stack. */
size_t sr_tail_drains_live;
uint32_t sr_tail_drain_body;
int sr_resume_build;
/* The innermost call record of the running fiber (recomp.c keeps it): the drain writes to it. */
SrAotReturnBoundary *sr_aot_return_boundary_top;
void (*sr_interp_linked_call)(CpuState *s);
SrInlineCalls sr_inline_calls;

void sr_tail_fatal(const char *what, uint32_t target) {
    fprintf(stderr, "TAIL_TRANSFER_FAULT: %s target=0x%08" PRIx32 "\n", what, target);
    sr_flight_fatal(SR_FLIGHT_KIND_FATAL_DISPATCH, target, 0u, 0u);
    fflush(stderr);
    exit(1);
}

/* What a tail chain owes so far (#1935): its first restore, and the release that reaches past
 * it to whoever ran the chain. */
typedef struct {
    uint32_t restore_sp;
    uint32_t release_sp;
    int restores;
    int released;
} SrTailChain;

/* A body that loaded $sp out of its frame left every frame entered before it in the chain
 * whose restore is at or below `bound`: their restores no longer apply. A load that stays
 * inside the frame the first restore gives back (an alloca free in a piece) leaves the
 * restore, and the frames of whoever ran the chain, which lie outside it. */
static inline __attribute__((always_inline)) void sr_tail_chain_release(SrTailChain *chain,
                                                                        uint32_t bound) {
    if (chain->restores && bound < chain->restore_sp) return;
    chain->restores = 0;
    if (!chain->released || bound > chain->release_sp) chain->release_sp = bound;
    chain->released = 1;
}

static inline __attribute__((always_inline)) uint32_t sr_tail_chain_bits(const SrTailChain *chain) {
    return SR_RESUME_TAIL | (chain->restores ? SR_TAIL_OWES : 0u) | (chain->released ? SR_TAIL_RELEASES : 0u);
}

/* The record of the call this drain completes names the body about to run and the chain (`target` 0: a
 * computed one, which the dispatcher names when it enters it). 0 when that record's caller is not
 * generated code that a restored thread can enter again. `segment`: the drain of a computed step,
 * whose outer drain has marked the record. */
static int sr_tail_describe(CpuState *s, uint32_t target, const SrTailChain *chain, int segment) {
    SrAotReturnBoundary *call = sr_aot_return_boundary_top;
    if (call == NULL || call->state != s) return 0;
    if (segment) {
        if (target == 0u || (call->flags & SR_BOUNDARY_COMPUTED) == 0u) return 0;
        call->tail_step = sr_tail_chain_bits(chain);
        call->tail_step_restore_sp = chain->restores ? chain->restore_sp : 0u;
        call->tail_step_release_sp = chain->released ? chain->release_sp : 0u;
    } else {
        if ((call->flags & (SR_BOUNDARY_SITE | SR_BOUNDARY_HOST_ENTRY)) == 0u) return 0;
        call->tail_chain = sr_tail_chain_bits(chain) | (target == 0u ? SR_RESUME_TAIL_COMPUTED : 0u);
        call->tail_restore_sp = chain->restores ? chain->restore_sp : 0u;
        call->tail_release_sp = chain->released ? chain->release_sp : 0u;
        call->tail_step = call->tail_step_restore_sp = call->tail_step_release_sp = 0u;
        call->flags |= SR_BOUNDARY_TAIL | (target == 0u ? SR_BOUNDARY_COMPUTED : 0u);
        call->flags &= ~SR_BOUNDARY_CALLEE;
    }
    if (target != 0u) {
        call->callee = target;
        call->tail_sp = s->r[29];
        call->flags |= SR_BOUNDARY_CALLEE;
    }
    return 1;
}

static void sr_tail_undescribe(CpuState *s, int segment) {
    SrAotReturnBoundary *call = sr_aot_return_boundary_top;
    if (call == NULL || call->state != s) return;
    call->flags &= ~(segment ? SR_BOUNDARY_CALLEE
                             : SR_BOUNDARY_CALLEE | SR_BOUNDARY_TAIL | SR_BOUNDARY_COMPUTED);
}

static inline __attribute__((always_inline)) void sr_tail_after_body(CpuState *s, SrTailChain *chain) {
    /* A body leaves either through a transfer or through exception flow, never both. */
    if (s->flow_kind != SR_FLOW_NONE && sr_tail_transfer.pending)
        sr_tail_fatal("tail-transfer-with-pending-flow", sr_tail_transfer.target);
    /* The body returned out of its frame, or the computed step's segment ended so. */
    if (sr_tail_transfer.released) {
        sr_tail_transfer.released = 0u;
        sr_tail_chain_release(chain, sr_tail_transfer.release_sp);
    }
}

/* Inlined into both drains so a drain is one native frame at every CALL site (#855). */
static inline __attribute__((always_inline)) void sr_tail_drain_run(CpuState *s, int segment,
                                                                    SrTailChain chain,
                                                                    void (*enter)(CpuState *s)) {
    while (enter != NULL || sr_tail_transfer.pending) {
        if (enter != NULL) {
            /* A restored thread: the body is entered at its resume point, and the call's record,
             * rebuilt before, names it. What follows the body is as after any other. */
            void (*const resume)(CpuState *) = enter;
            enter = NULL;
            resume(s);
            sr_tail_undescribe(s, segment);
            sr_tail_after_body(s, &chain);
            continue;
        }
        if (segment && !sr_tail_transfer.fn) {
            /* The next computed transfer belongs to the enclosing drain. Its target runs at
             * the live SP, as it did nested; the segment's part of the chain, the record's own
             * included, travels with it so the enclosing chain applies what it would have
             * applied to each body in turn: the release that reaches past the segment, then
             * its outermost restore. */
            if (sr_tail_transfer.has_restore & SR_TAIL_RELEASES)
                sr_tail_chain_release(&chain, sr_tail_transfer.release_sp);
            if ((sr_tail_transfer.has_restore & SR_TAIL_OWES) && !chain.restores) {
                chain.restore_sp = sr_tail_transfer.restore_sp;
                chain.restores = 1;
            }
            sr_tail_transfer.restore_sp = chain.restores ? chain.restore_sp : 0u;
            sr_tail_transfer.release_sp = chain.released ? chain.release_sp : 0u;
            sr_tail_transfer.has_restore =
                (uint8_t)((chain.restores ? SR_TAIL_OWES : 0u) |
                          (chain.released ? SR_TAIL_RELEASES : 0u));
            return;
        }
        const SrTailTransfer next = sr_tail_transfer;
        sr_note_stack_handoff(s, next.has_restore == SR_TAIL_OWES);
        memset(&sr_tail_transfer, 0, sizeof sr_tail_transfer);
        if (next.state != s) sr_tail_fatal("tail-transfer-foreign-state", next.target);
        if (next.has_restore & SR_TAIL_RELEASES) sr_tail_chain_release(&chain, next.release_sp);
        /* The nested returns restored each callable body's entry SP in turn, innermost
         * first, with no guest instruction in between; only the outermost survived. */
        if ((next.has_restore & SR_TAIL_OWES) && !chain.restores) {
            chain.restore_sp = next.restore_sp;
            chain.restores = 1;
        }
        const uint32_t outer_body = sr_tail_drain_body;
        const int described = __builtin_expect(sr_resume_build, 0) &&
                              sr_tail_describe(s, next.fn ? next.target : 0u, &chain, segment);
        if (!described) {
            sr_tail_drains_live++;
            if (__builtin_expect(sr_resume_build, 0)) sr_tail_drain_body = next.target;
        }
        if (next.fn) {
            const SrModuleEntry image = sr_module_enter(next.target);
            next.fn(s);
            sr_module_leave(image);
        } else {
            dispatch_tail_step(s, next.target);
        }
        if (described) {
            sr_tail_undescribe(s, segment);
        } else {
            sr_tail_drains_live--;
            if (__builtin_expect(sr_resume_build, 0)) sr_tail_drain_body = outer_body;
        }
        sr_tail_after_body(s, &chain);
    }
    sr_note_stack_return(s);
    /* The native pieces of a frame handed on live were entered below the outermost body's
     * entry SP and returned there; the restore gives that frame back. A chain that ends
     * above it left through a longjmp or an unwind, or freed a frame that a body owing no
     * restore (one that switched stacks) allocated and handed on, and the guest's SP stands
     * (#1935). */
    if (chain.restores && s->r[29] < chain.restore_sp) s->r[29] = chain.restore_sp;
    /* A chain whose release reaches past it says so to whoever ran it, as its last body would
     * have: the enclosing drain of a computed step, or an interpreted caller's continuation
     * (dispatch_call_continue), which void their restores at or below the bound. This drain
     * applied its own restore above. Other invokers clear it. */
    if (chain.released) {
        sr_tail_transfer.released = 1u;
        sr_tail_transfer.release_sp = chain.release_sp;
    }
}

void sr_tail_drain(CpuState *s) {
    sr_tail_drain_run(s, 0, (SrTailChain){ 0u, 0u, 0, 0 }, NULL);
}

void sr_tail_drain_resumed(CpuState *s, uint32_t chain, uint32_t restore_sp, uint32_t release_sp,
                           void (*enter)(CpuState *s)) {
    const SrTailChain owed = { restore_sp, release_sp, (chain & SR_TAIL_OWES) != 0u,
                               (chain & SR_TAIL_RELEASES) != 0u };
    sr_tail_drain_run(s, 0, owed, enter);
}

void sr_tail_segment_resumed(CpuState *s, uint32_t chain, uint32_t restore_sp, uint32_t release_sp,
                             void (*enter)(CpuState *s)) {
    const SrTailChain owed = { restore_sp, release_sp, (chain & SR_TAIL_OWES) != 0u,
                               (chain & SR_TAIL_RELEASES) != 0u };
    sr_tail_drain_run(s, 1, owed, enter);
}

void sr_tail_drain_segment(CpuState *s) {
    sr_tail_drain_run(s, 1, (SrTailChain){ 0u, 0u, 0, 0 }, NULL);
}

/* recomp.h: advanced by every change sr_lookup's answer depends on (#3986). Starts at 1, so
 * an empty lookup-cache entry (key 0) never matches. */
atomic_int_least32_t sr_code_generation = 1;

void sr_code_tables_changed(void) {
    atomic_fetch_add_explicit(&sr_code_generation, 1, memory_order_release);
}

typedef struct SrExecSpan {
    uint32_t start;
    uint32_t end;
} SrExecSpan;

/* Sorted by start, then end. s_exec_span_reach[i] is the largest end of spans 0..i, so a
 * lookup walks back from the last span starting at or below a PC only while an earlier span
 * can still reach it: spans may come in any order and overlap (the primary image and each
 * extra module register their own), and a lookup stays a binary search however many spans
 * an image's withdrawn words split it into. */
static SrExecSpan *s_exec_spans;
static uint32_t *s_exec_span_reach;
static size_t s_exec_span_count;
static size_t s_exec_span_capacity;

/* Two distinct qualifications keep guest control flow lawful:
 *
 * 1. EXECUTABLE AUTHORITY -- membership in an analyzer-owned, end-exclusive
 *    span registered below. Codegen derives these spans from the primary image
 *    and every extra module it actually translated. Authority is structural:
 *    alignment and a complete four-byte fetch slot. It deliberately does NOT
 *    require the flat interpreter arena to back the bytes: extra modules are
 *    translated at build time from their own files and are never copied into
 *    guest RAM, so their addresses (e.g. 0x32200000-class load slots) are
 *    owned here while being unreachable through SR_PHYS/SR_HOST.
 * 2. INTERPRETER FETCH BACKING -- sr_guest_span_readable() over the actual
 *    instruction word. Only interpreting bytes needs this; entering an already
 *    translated native body does not.
 *
 * Mapped RAM alone grants neither tier, and native registration alone grants
 * neither tier. */
void sr_exec_span_reset(void) {
    free(s_exec_spans);
    free(s_exec_span_reach);
    s_exec_spans = NULL;
    s_exec_span_reach = NULL;
    s_exec_span_count = 0;
    s_exec_span_capacity = 0;
    sr_code_tables_changed();
}

int sr_exec_span_register(uint32_t start, uint32_t end) {
    if ((start & 3u) != 0u || end <= start) {
        return 0;
    }

    for (size_t i = 0; i < s_exec_span_count; i++) {
        if (s_exec_spans[i].start == start && s_exec_spans[i].end == end) {
            return 1;
        }
    }

    if (s_exec_span_count == s_exec_span_capacity) {
        size_t next_capacity = s_exec_span_capacity == 0u ? 4u : s_exec_span_capacity * 2u;
        if (next_capacity < s_exec_span_capacity ||
            next_capacity > SIZE_MAX / sizeof(*s_exec_spans)) {
            return 0;
        }
        SrExecSpan *next = realloc(s_exec_spans, next_capacity * sizeof(*next));
        if (!next) {
            return 0;
        }
        s_exec_spans = next;
        uint32_t *next_reach = realloc(s_exec_span_reach, next_capacity * sizeof(*next_reach));
        if (!next_reach) {
            return 0;
        }
        s_exec_span_reach = next_reach;
        s_exec_span_capacity = next_capacity;
    }

    size_t at = s_exec_span_count;
    while (at > 0u && (s_exec_spans[at - 1u].start > start ||
                       (s_exec_spans[at - 1u].start == start && s_exec_spans[at - 1u].end > end))) {
        s_exec_spans[at] = s_exec_spans[at - 1u];
        at--;
    }
    s_exec_spans[at].start = start;
    s_exec_spans[at].end = end;
    s_exec_span_count++;
    for (size_t i = at; i < s_exec_span_count; i++) {
        uint32_t before = i == 0u ? 0u : s_exec_span_reach[i - 1u];
        s_exec_span_reach[i] = s_exec_spans[i].end > before ? s_exec_spans[i].end : before;
    }
    return 1;
}

/* 1 when a registered span holds the complete four-byte fetch slot at `pc`. `touches`, when
 * not NULL, receives whether some span has start <= pc <= end (a fetch at a span's end is a
 * boundary fault, not an unowned address). */
static int exec_span_find(uint32_t pc, int *touches) {
    size_t lo = 0u, hi = s_exec_span_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        if (s_exec_spans[mid].start <= pc) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    int touched = 0;
    for (size_t i = lo; i-- > 0u;) {
        if (s_exec_span_reach[i] < pc) {
            break;
        }
        const SrExecSpan *span = &s_exec_spans[i];
        if (pc <= span->end) {
            touched = 1;
            if (pc < span->end && span->end - pc >= 4u) {
                if (touches) {
                    *touches = 1;
                }
                return 1;
            }
        }
    }
    if (touches) {
        *touches = touched;
    }
    return 0;
}

static _Atomic(uint32_t) s_module_bound_count;

/* Authority tier: the PC is 4-byte aligned and one registered span covers its
 * complete fetch slot. This is the predicate sr_lookup() applies before
 * entering a native body; whether the arena can actually supply those bytes
 * matters only when the interpreter itself must fetch them.
 *
 * A bound runtime-placed module (below) is the only authority for its own
 * image range: a static span that happens to cover those addresses (another
 * module translated at a fixed base that is not loaded) grants nothing there. */
int sr_exec_span_owns_fetch(uint32_t pc) {
    if ((pc & 3u) != 0u) {
        return 0;
    }
    /* Fast path: bypass runtime module authority query when no modules are bound. */
    if (atomic_load_explicit(&s_module_bound_count, memory_order_acquire) != 0u) {
        int module_authority = sr_module_code_fetch_authority(pc);
        if (module_authority >= 0) {
            return module_authority;
        }
    }
    return sr_exec_span_owns_static_fetch(pc);
}

/* The static tier alone: for a caller that has already found `pc` outside every
 * bound module image (sr_lookup), so the module-authority query above would scan
 * the bindings again only to answer "none". */
int sr_exec_span_owns_static_fetch(uint32_t pc) {
    if ((pc & 3u) != 0u) {
        return 0;
    }
    /* Fast path: single registered span check (common case for recompiled titles). */
    if (s_exec_span_count == 1u) {
        const SrExecSpan *span = &s_exec_spans[0];
        return (pc >= span->start && pc < span->end && (span->end - pc) >= 4u) ? 1 : 0;
    }
    return exec_span_find(pc, NULL);
}

/* ---- Runtime-placed guest modules (issue #704) ------------------------------
 *
 * Executable authority for a module the game loads at run time. The generated
 * program registers one SrModuleCode descriptor per runtime-placed module at
 * startup (sr_register_all); the descriptor owns no guest addresses until the
 * module loader, having checked the file's identity and laid the image out,
 * binds it at the base the guest allocator chose. A binding makes
 * [base + link_low, base + link_high) dispatch to the module's translated bodies
 * and grants fetch authority to its analyzer-owned spans; unbinding withdraws
 * both and forgets the module's stale-code expectations, so a different module
 * later placed at the same addresses never meets this one's translations.
 *
 * Bindings are published with release stores and read with acquire loads, the
 * contract src/rt/dispatch_table.h uses for its own lock-free readers; binding
 * and unbinding themselves happen one at a time from the module loader. */

typedef struct SrModuleRegistration {
    const SrModuleCode *code;
    const struct SrModuleBinding *overlap;
} SrModuleRegistration;

static SrModuleRegistration *s_module_codes;
static size_t s_module_code_count;
static size_t s_module_code_capacity;

typedef struct SrModuleBinding {
    const SrModuleCode *code;
    uint32_t base;
    uint32_t start;   /* guest image range [start, end) */
    uint32_t end;
} SrModuleBinding;

static SrModuleBinding s_module_bindings[SR_MODULE_CODE_MAX_BOUND];
static _Atomic(uint32_t) s_module_binding_live[SR_MODULE_CODE_MAX_BOUND];

static int module_name_equal(const char *a, const char *b) {
    for (; *a && *b; a++, b++) {
        char x = *a, y = *b;
        if (x >= 'A' && x <= 'Z') x = (char)(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = (char)(y - 'A' + 'a');
        if (x != y) return 0;
    }
    return *a == *b;
}

void sr_module_code_register(const SrModuleCode *code) {
    if (!code || !code->name || !code->name[0] || !code->base) {
        fprintf(stderr, "sr_module_code_register: malformed generated module descriptor\n");
        abort();
    }
    for (uint32_t i = 1; i < code->nspans; i++) {
        if (code->spans[i].start < code->spans[i - 1u].end) {
            fprintf(stderr, "sr_module_code_register: %s: spans out of address order or "
                    "overlapping at 0x%08" PRIx32 "\n", code->name, code->spans[i].start);
            abort();
        }
    }
    for (size_t i = 0; i < s_module_code_count; i++) {
        if (s_module_codes[i].code == code) return;
        if (module_name_equal(s_module_codes[i].code->name, code->name)) {
            fprintf(stderr, "sr_module_code_register: two translated modules are named %s\n",
                    code->name);
            abort();
        }
    }
    if (s_module_code_count == s_module_code_capacity) {
        size_t next = s_module_code_capacity ? s_module_code_capacity * 2u : 8u;
        SrModuleRegistration *grown = realloc(s_module_codes, next * sizeof(*grown));
        if (!grown) {
            fprintf(stderr, "sr_module_code_register: out of memory\n");
            abort();
        }
        s_module_codes = grown;
        s_module_code_capacity = next;
    }
    s_module_codes[s_module_code_count++] = (SrModuleRegistration){code, NULL};
}

const SrModuleCode *sr_module_code_find(const char *name) {
    if (!name) return NULL;
    for (size_t i = 0; i < s_module_code_count; i++) {
        if (module_name_equal(s_module_codes[i].code->name, name)) return s_module_codes[i].code;
    }
    return NULL;
}

unsigned sr_module_code_count(void) { return (unsigned)s_module_code_count; }

const SrModuleCode *sr_module_code_at(unsigned index) {
    return index < s_module_code_count ? s_module_codes[index].code : NULL;
}

#define MODULE_FNV1A64_BASIS 0xcbf29ce484222325ull

/* One FNV-1a 64 step over one byte. */
static uint64_t module_fnv1a64_byte(uint64_t h, unsigned char byte) {
    return (h ^ byte) * 0x100000001b3ull;
}

/* FNV-1a over bytes, 64-bit. tools/codegen.py records the same digest of an overlay's
 * leading bytes; the shared vectors are pinned by both test suites. */
uint64_t sr_module_code_fnv1a64(const void *bytes, size_t size) {
    const unsigned char *p = (const unsigned char *)bytes;
    uint64_t h = MODULE_FNV1A64_BASIS;
    for (size_t i = 0; i < size; i++) h = module_fnv1a64_byte(h, p[i]);
    return h;
}

const char *sr_module_bind_result_name(SrModuleBindResult result) {
    switch (result) {
    case SR_MODULE_BIND_OK: return "bound";
    case SR_MODULE_BIND_UNSUPPORTED: return "translation-unavailable";
    case SR_MODULE_BIND_ALREADY_BOUND: return "second-instance";
    case SR_MODULE_BIND_BAD_BASE: return "invalid-base";
    case SR_MODULE_BIND_OVERLAP: return "image-overlap";
    case SR_MODULE_BIND_IMAGE_UNREADABLE: return "image-not-guest-memory";
    case SR_MODULE_BIND_TABLE_FULL: return "binding-table-full";
    default: return "unknown";
    }
}

static int module_binding_slot(const SrModuleCode *code) {
    for (unsigned i = 0; i < SR_MODULE_CODE_MAX_BOUND; i++) {
        if (atomic_load_explicit(&s_module_binding_live[i], memory_order_acquire) &&
            s_module_bindings[i].code == code) {
            return (int)i;
        }
    }
    return -1;
}

/* The modules that have had two images at once (recomp.h, #3974), in the order it happened. An
 * entry stays for the run, so a switched-out thread's SrModuleBases keep their places.
 * first_base is what the base variable held until then: the first image's base. */
typedef struct SrModuleShared {
    const SrModuleCode *code;
    uint32_t first_base;
} SrModuleShared;
static SrModuleShared s_module_shared[SR_MODULE_SHARED_MAX];
uint32_t sr_module_shared_count;

const SrModuleCode *sr_module_shared_first(void) { return sr_module_shared_count ? s_module_shared[0].code : NULL; }

static int module_is_shared(const SrModuleCode *code) {
    for (uint32_t i = 0; i < sr_module_shared_count; i++)
        if (s_module_shared[i].code == code) return 1;
    return 0;
}

int sr_module_code_admits_image(const SrModuleCode *code) {
    if (module_binding_slot(code) < 0) return 1;
    return code->relocatable &&
           (module_is_shared(code) || sr_module_shared_count < SR_MODULE_SHARED_MAX);
}

static uint32_t module_live_word(uint32_t address) {
    return sr_r32(address);
}

static void unbind_overlay(const SrModuleCode *code) {
    sr_module_code_unbind(code);
    fprintf(stderr, "CODE_OVERLAY_UNBOUND: %s [0x%08" PRIx32 ",0x%08" PRIx32 ")\n",
            code->name, code->link_low, code->link_high);
    NK_PORT_EVENT(NK_PORT_CODE_UNBOUND, code->link_low, code->link_high - code->link_low, code->name);
}

/* Captures have fixed addresses. Their spans and entries are in address order.
 * A zero-word stop stub supplies no entry. */
static int capture_covers(const SrModuleCode *next, const SrModuleCode *old) {
    uint32_t i = 0;
    for (uint32_t j = 0; j < old->nspans; j++) {
        uint32_t pc = old->spans[j].start;
        while (pc < old->spans[j].end) {
            while (i < next->nspans && next->spans[i].end <= pc) i++;
            if (i == next->nspans || next->spans[i].start > pc) return 0;
            pc = next->spans[i].end;
        }
    }
    i = 0;
    for (uint32_t j = 0; j < old->nfuncs; j++) {
        if (!old->funcs[j].nwords) continue;
        uint32_t entry = old->funcs[j].offset;
        while (i < next->nfuncs && next->funcs[i].offset < entry) i++;
        if (i == next->nfuncs || next->funcs[i].offset != entry || !next->funcs[i].nwords) return 0;
    }
    return 1;
}

static int captures_disjoint(const SrModuleCode *a, const SrModuleCode *b) {
    uint32_t i = 0, j = 0;
    while (i < a->nspans && j < b->nspans) {
        if (a->spans[i].end <= b->spans[j].start) i++;
        else if (b->spans[j].end <= a->spans[i].start) j++;
        else return 0;
    }
    return 1;
}

static SrModuleBindResult module_bind(const SrModuleCode *code, uint32_t base,
                                      SrModuleBindDetail *detail, uint32_t *changed,
                                      const SrModuleBinding **overlap) {
    SrModuleBindDetail scratch;
    if (!detail) detail = &scratch;
    memset(detail, 0, sizeof(*detail));
    if (!code || code->unsupported_reason) return SR_MODULE_BIND_UNSUPPORTED;
    if (!sr_module_code_admits_image(code)) return SR_MODULE_BIND_ALREADY_BOUND;
    const int first = module_binding_slot(code);
    if (!code->relocatable && base != 0u) {
        detail->address = base;
        return SR_MODULE_BIND_BAD_BASE;
    }
    uint64_t start = (uint64_t)base + code->link_low;
    uint64_t end = (uint64_t)base + code->link_high;
    if (code->link_high <= code->link_low || end > 0x100000000ull) {
        detail->address = base;
        return SR_MODULE_BIND_BAD_BASE;
    }
    if (!sr_guest_span_readable_current((uint32_t)start, (uint32_t)(end - start))) {
        detail->address = (uint32_t)start;
        return SR_MODULE_BIND_IMAGE_UNREADABLE;
    }
    const SrModuleCode *replace[SR_MODULE_CODE_MAX_BOUND];
    unsigned count = 0;
    int free_slot = -1;
    for (unsigned i = 0; i < SR_MODULE_CODE_MAX_BOUND; i++) {
        if (!atomic_load_explicit(&s_module_binding_live[i], memory_order_acquire)) {
            if (free_slot < 0) free_slot = (int)i;
            continue;
        }
        const SrModuleBinding *other = &s_module_bindings[i];
        if (start < other->end && other->start < end) {
            if (code->is_capture && other->code->is_capture) {
                if (captures_disjoint(code, other->code)) continue;
                if (changed && capture_covers(other->code, code)) return SR_MODULE_BIND_ALREADY_BOUND;
                if (changed && capture_covers(code, other->code)) {
                    replace[count++] = other->code;
                    if (free_slot < 0) free_slot = (int)i;
                    continue;
                }
            }
            detail->address = other->start;
            if (overlap) *overlap = other;
            return SR_MODULE_BIND_OVERLAP;
        }
    }
    if (free_slot < 0) return SR_MODULE_BIND_TABLE_FULL;

    /* All checks passed, including conflicts beyond the captures we replace. */
    for (unsigned i = 0; i < count; i++) {
        unbind_overlay(replace[i]);
        (*changed)++;
    }

    /* The base variable of a module that has had two images is the running thread's: a body
     * names its image as it is entered, never the bind. */
    if (!module_is_shared(code)) {
        if (first < 0)
            *code->base = base;
        else
            s_module_shared[sr_module_shared_count++] =
                (SrModuleShared){code, s_module_bindings[first].base};
    }
    SrModuleBinding *binding = &s_module_bindings[free_slot];
    binding->code = code;
    binding->base = base;
    binding->start = (uint32_t)start;
    binding->end = (uint32_t)end;
    /* The translation now names exactly these guest words. Under SR_STALE_DETECT,
     * record each translated run as it was loaded, so a later overwrite of this
     * module's code is detected at cache maintenance like the primary image's. */
    if (sr_stale_enabled()) {
        for (uint32_t i = 0; i < code->nfuncs; i++) {
            const SrModuleFunc *f = &code->funcs[i];
            uint64_t f_end = (uint64_t)f->offset + (uint64_t)f->nwords * 4u;
            if (f->nwords == 0u || f->offset < code->link_low || f_end > code->link_high)
                continue;
            /* Hash the live words in place: no copy, so no allocation can stop the
             * registration part way through the module. */
            uint32_t at = base + f->offset;
            uint32_t h = SR_STALE_FNV1A_BASIS;
            for (uint32_t w = 0; w < f->nwords; w++)
                h = sr_stale_fnv1a_step(h, module_live_word(at + 4u * w));
            sr_stale_register_block(at, f->nwords, h);
        }
    }
    atomic_store_explicit(&s_module_binding_live[free_slot], 1u, memory_order_release);
    atomic_fetch_add_explicit(&s_module_bound_count, 1u, memory_order_release);
    sr_code_tables_changed();
    return SR_MODULE_BIND_OK;
}

SrModuleBindResult sr_module_code_bind(const SrModuleCode *code, uint32_t base,
                                       SrModuleBindDetail *detail) {
    return module_bind(code, base, detail, NULL, NULL);
}

static void module_unbind_slot(int slot) {
    SrModuleBinding binding = s_module_bindings[slot];
    atomic_store_explicit(&s_module_binding_live[slot], 0u, memory_order_release);
    atomic_fetch_sub_explicit(&s_module_bound_count, 1u, memory_order_release);
    sr_code_tables_changed();
    /* A new image in this slot starts a new conflict, even at the same address. */
    for (size_t i = 0; i < s_module_code_count; i++) {
        if (s_module_codes[i].overlap == &s_module_bindings[slot]) s_module_codes[i].overlap = NULL;
    }
    if (binding.code->is_capture) {
        for (uint32_t i = 0; i < binding.code->nspans; i++) {
            const SrModuleSpan *span = &binding.code->spans[i];
            sr_stale_forget_range(span->start, span->end - span->start);
        }
    } else {
        sr_stale_forget_range(binding.start, binding.end - binding.start);
    }
    memset(&s_module_bindings[slot], 0, sizeof(s_module_bindings[slot]));
}

void sr_module_code_unbind_at(const SrModuleCode *code, uint32_t base) {
    for (unsigned i = 0; i < SR_MODULE_CODE_MAX_BOUND; i++) {
        if (atomic_load_explicit(&s_module_binding_live[i], memory_order_acquire) &&
            s_module_bindings[i].code == code && s_module_bindings[i].base == base) {
            module_unbind_slot((int)i);
            return;
        }
    }
}

void sr_module_code_unbind(const SrModuleCode *code) {
    int slot = module_binding_slot(code);
    if (slot >= 0) module_unbind_slot(slot);
}

int sr_module_code_is_bound(const SrModuleCode *code, uint32_t *base_out) {
    int slot = module_binding_slot(code);
    if (slot < 0) return 0;
    if (base_out) *base_out = s_module_bindings[slot].base;
    return 1;
}

static int module_span_owns(const SrModuleCode *code, uint32_t link_pc);

static const SrModuleBinding *module_binding_for(uint32_t pc) {
    const SrModuleBinding *gap = NULL;
    if (atomic_load_explicit(&s_module_bound_count, memory_order_acquire) == 0u) return NULL;
    for (unsigned i = 0; i < SR_MODULE_CODE_MAX_BOUND; i++) {
        if (!atomic_load_explicit(&s_module_binding_live[i], memory_order_acquire)) continue;
        const SrModuleBinding *binding = &s_module_bindings[i];
        if (pc < binding->start || pc >= binding->end) continue;
        if (!binding->code->is_capture || module_span_owns(binding->code, pc)) return binding;
        gap = binding;
    }
    return gap;  /* Still a named miss when no other capture owns this word. */
}

SrModuleEntry sr_module_enter_shared(uint32_t target) {
    const SrModuleBinding *binding = module_binding_for(target);
    if (!binding || !module_is_shared(binding->code)) return (SrModuleEntry){NULL, 0u};
    const SrModuleEntry entry = {binding->code->base, *binding->code->base};
    *entry.base = binding->base;
    return entry;
}

void sr_module_bases_swap(SrModuleBases *other) {
    const SrModuleBases next = *other;
    other->count = sr_module_shared_count;
    for (uint32_t i = 0; i < sr_module_shared_count; i++) {
        uint32_t *base = s_module_shared[i].code->base;
        other->base[i] = *base;
        *base = i < next.count ? next.base[i] : s_module_shared[i].first_base;
    }
}

/* The spans are in address order and disjoint (sr_module_code_register refuses others), so
 * only the last span starting at or below link_pc can hold it: a binary search finds it. A
 * module whose analysis withdrew non-code has a span per run of code between the withdrawn
 * words, often hundreds, and this runs on every lookup and fetch-authority query. */
static int module_span_owns(const SrModuleCode *code, uint32_t link_pc) {
    uint32_t lo = 0, hi = code->nspans;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        if (code->spans[mid].start <= link_pc) lo = mid + 1u;
        else hi = mid;
    }
    if (lo == 0u) return 0;
    const SrModuleSpan *span = &code->spans[lo - 1u];
    return link_pc < span->end && span->end - link_pc >= 4u;
}

RecompFn sr_module_code_lookup(uint32_t pc, int *in_bound_image) {
    const SrModuleBinding *binding = module_binding_for(pc);
    if (in_bound_image) *in_bound_image = binding != NULL;
    if (!binding || (pc & 3u) != 0u) return NULL;
    const SrModuleCode *code = binding->code;
    uint32_t link_pc = pc - binding->base;
    if (!module_span_owns(code, link_pc)) return NULL;
    uint32_t lo = 0, hi = code->nfuncs;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        if (code->funcs[mid].offset < link_pc) lo = mid + 1u;
        else hi = mid;
    }
    return lo < code->nfuncs && code->funcs[lo].offset == link_pc ? code->funcs[lo].fn : NULL;
}

/* sr_module_code_fnv1a64 continued over guest words, each in little-endian byte order. */
static uint64_t overlay_hash_words(uint64_t h, uint32_t address, uint32_t nwords) {
    for (uint32_t i = 0; i < nwords; i++) {
        uint32_t word = sr_r32(address + 4u * i);
        for (unsigned b = 0; b < 4u; b++)
            h = module_fnv1a64_byte(h, (unsigned char)(word >> (8u * b)));
    }
    return h;
}

/* Whether guest memory holds the words of a code overlay's check ranges
 * (overlay_check_spans), which add up to overlay_check_len bytes. */
static int overlay_spans_resident(const SrModuleCode *code) {
    uint64_t total = 0, h = MODULE_FNV1A64_BASIS;
    for (uint32_t i = 0; i < code->noverlay_check_spans; i++) {
        const SrModuleSpan *span = &code->overlay_check_spans[i];
        if (span->end <= span->start || ((span->start | span->end) & 3u) != 0u ||
            span->start < code->link_low || span->end > code->link_high ||
            !sr_guest_span_readable_current(span->start, span->end - span->start))
            return 0;
        h = overlay_hash_words(h, span->start, (span->end - span->start) / 4u);
        total += span->end - span->start;
    }
    return total != 0u && total == code->overlay_check_len && h == code->overlay_check_fnv1a64;
}

/* Whether guest memory holds a code overlay's identifying bytes at its link address. The
 * length is whole words (a header of 0x40 bytes plus word-aligned text). */
static int overlay_resident(const SrModuleCode *code) {
    if (code->overlay_check_spans) return overlay_spans_resident(code);
    uint64_t end = (uint64_t)code->link_low + code->overlay_check_len;
    if ((code->overlay_check_len & 3u) != 0u || end > code->link_high ||
        !sr_guest_span_readable_current(code->link_low, code->overlay_check_len))
        return 0;
    return overlay_hash_words(MODULE_FNV1A64_BASIS, code->link_low,
                              code->overlay_check_len / 4u) == code->overlay_check_fnv1a64;
}

uint32_t sr_module_code_sync_overlays(uint32_t lo, uint32_t hi) {
    uint32_t changed = 0;
    /* Unbind first, so the overlay now in memory can take the range the old one held. */
    for (size_t i = 0; i < s_module_code_count; i++) {
        const SrModuleCode *code = s_module_codes[i].code;
        if (!code->overlay_check_len || code->link_high <= lo || code->link_low >= hi) continue;
        if (module_binding_slot(code) >= 0 && !overlay_resident(code)) {
            unbind_overlay(code);
            changed++;
        }
    }
    for (size_t i = 0; i < s_module_code_count; i++) {
        SrModuleRegistration *entry = &s_module_codes[i];
        const SrModuleCode *code = entry->code;
        if (!code->overlay_check_len || code->link_high <= lo || code->link_low >= hi) continue;
        const SrModuleBinding *previous = entry->overlap;
        entry->overlap = NULL;
        if (module_binding_slot(code) >= 0 || !overlay_resident(code)) continue;
        SrModuleBindDetail detail;
        SrModuleBindResult result = module_bind(code, 0u, &detail, &changed, &entry->overlap);
        if (result == SR_MODULE_BIND_OVERLAP && entry->overlap == previous) continue;
        if (result == SR_MODULE_BIND_ALREADY_BOUND) continue;
        if (result == SR_MODULE_BIND_OK) {
            fprintf(stderr, "CODE_OVERLAY_BOUND: %s [0x%08" PRIx32 ",0x%08" PRIx32 ")\n",
                    code->name, code->link_low, code->link_high);
            NK_PORT_EVENT(NK_PORT_CODE_BOUND, code->link_low, code->link_high - code->link_low, code->name);
            changed++;
        } else {
            /* Left unbound: a call into its range misses and stops by name. */
            fprintf(stderr, "CODE_OVERLAY_BIND_FAILED: %s: %s at 0x%08" PRIx32 "\n", code->name,
                    sr_module_bind_result_name(result), detail.address);
        }
    }
    return changed;
}

int sr_module_code_capture_covers(uint32_t pc) {
    const SrModuleBinding *binding = module_binding_for(pc);
    return binding != NULL && binding->code->is_capture;
}

int sr_module_code_fetch_authority(uint32_t pc) {
    const SrModuleBinding *binding = module_binding_for(pc);
    if (!binding) return -1;
    if ((pc & 3u) != 0u) return 0;
    return module_span_owns(binding->code, pc - binding->base);
}

/* 1 when any byte of [addr, addr + size) is code the recompiler translated: a registered span,
 * or a span of a module bound over the range. It answers a writer, not a fetch (cheats.h): a
 * span of a fixed-base module that is not loaded counts too, so the answer errs towards "code".
 * Compared as registered; guest RAM's code is registered at its user-mode addresses. */
int sr_exec_span_overlaps(uint32_t addr, uint32_t size) {
    if (size == 0u) return 0;
    const uint64_t lo = addr, hi = (uint64_t)addr + size;
    if (atomic_load_explicit(&s_module_bound_count, memory_order_acquire) != 0u) {
        for (unsigned i = 0; i < SR_MODULE_CODE_MAX_BOUND; i++) {
            if (!atomic_load_explicit(&s_module_binding_live[i], memory_order_acquire)) continue;
            const SrModuleBinding *binding = &s_module_bindings[i];
            if (lo >= binding->end || hi <= binding->start) continue;
            for (uint32_t n = 0; n < binding->code->nspans; n++) {
                const uint64_t start = (uint64_t)binding->base + binding->code->spans[n].start;
                const uint64_t end = (uint64_t)binding->base + binding->code->spans[n].end;
                if (lo < end && start < hi) return 1;
            }
        }
    }
    /* The static spans are sorted by start: only those starting below hi can overlap, and
     * s_exec_span_reach says when no earlier one reaches lo. */
    size_t first = 0u, last = s_exec_span_count;
    while (first < last) {
        size_t mid = first + (last - first) / 2u;
        if (s_exec_spans[mid].start < hi) first = mid + 1u;
        else last = mid;
    }
    for (size_t i = first; i-- > 0u;) {
        if (s_exec_span_reach[i] <= lo) break;
        if (s_exec_spans[i].end > lo) return 1;
    }
    return 0;
}

static const SrModuleNonCode **s_module_non_code;
static size_t s_module_non_code_count;
static size_t s_module_non_code_capacity;

void sr_module_code_non_code_register(const SrModuleNonCode *record) {
    if (!record || !record->code || (record->nspans && !record->spans)) {
        fprintf(stderr, "sr_module_code_non_code_register: malformed generated record\n");
        abort();
    }
    for (size_t i = 0; i < s_module_non_code_count; i++)
        if (s_module_non_code[i] == record) return;
    if (s_module_non_code_count == s_module_non_code_capacity) {
        size_t next = s_module_non_code_capacity ? s_module_non_code_capacity * 2u : 4u;
        const SrModuleNonCode **grown =
            realloc((void *)s_module_non_code, next * sizeof(*grown));
        if (!grown) {
            fprintf(stderr, "sr_module_code_non_code_register: out of memory\n");
            abort();
        }
        s_module_non_code = grown;
        s_module_non_code_capacity = next;
    }
    s_module_non_code[s_module_non_code_count++] = record;
}

int sr_module_code_non_code(uint32_t pc, const char **name_out, uint32_t *link_out) {
    const SrModuleBinding *binding = module_binding_for(pc);
    if (!binding) return 0;
    uint32_t link_pc = pc - binding->base;
    for (size_t r = 0; r < s_module_non_code_count; r++) {
        const SrModuleNonCode *record = s_module_non_code[r];
        if (record->code != binding->code) continue;
        for (uint32_t i = 0; i < record->nspans; i++) {
            if (link_pc >= record->spans[i].start && link_pc < record->spans[i].end) {
                if (name_out) *name_out = binding->code->name;
                if (link_out) *link_out = link_pc;
                return 1;
            }
        }
    }
    return 0;
}

static const SrModuleResume **s_module_resume;
static size_t s_module_resume_count;

void sr_module_code_resume_register(const SrModuleResume *record) {
    if (!record || !record->code || (record->count && !record->offsets)) {
        fprintf(stderr, "sr_module_code_resume_register: malformed generated record\n");
        abort();
    }
    for (size_t i = 0; i < s_module_resume_count; i++)
        if (s_module_resume[i] == record) return;
    if (record->count) sr_resume_build = 1;
    const SrModuleResume **grown =
        realloc((void *)s_module_resume, (s_module_resume_count + 1u) * sizeof(*grown));
    if (!grown) {
        fprintf(stderr, "sr_module_code_resume_register: out of memory\n");
        abort();
    }
    s_module_resume = grown;
    s_module_resume[s_module_resume_count++] = record;
}

int sr_module_code_resumable(uint32_t body) {
    const SrModuleBinding *binding = module_binding_for(body);
    if (!binding) return 0;
    const uint32_t link = body - binding->base;
    for (size_t r = 0; r < s_module_resume_count; r++) {
        const SrModuleResume *record = s_module_resume[r];
        if (record->code != binding->code) continue;
        uint32_t lo = 0, hi = record->count;
        while (lo < hi) {
            const uint32_t mid = lo + (hi - lo) / 2u;
            if (record->offsets[mid] < link) lo = mid + 1u;
            else hi = mid;
        }
        return lo < record->count && record->offsets[lo] == link;
    }
    return 0;
}

void sr_module_code_reset(void) {
    for (unsigned i = 0; i < SR_MODULE_CODE_MAX_BOUND; i++) {
        if (atomic_load_explicit(&s_module_binding_live[i], memory_order_acquire)) {
            const SrModuleBinding *binding = &s_module_bindings[i];
            sr_stale_forget_range(binding->start, binding->end - binding->start);
        }
        atomic_store_explicit(&s_module_binding_live[i], 0u, memory_order_release);
        memset(&s_module_bindings[i], 0, sizeof(s_module_bindings[i]));
    }
    atomic_store_explicit(&s_module_bound_count, 0u, memory_order_release);
    memset(s_module_shared, 0, sizeof(s_module_shared));
    sr_module_shared_count = 0;
    sr_code_tables_changed();
    free(s_module_codes);
    s_module_codes = NULL;
    s_module_code_count = 0;
    s_module_code_capacity = 0;
    free((void *)s_module_non_code);
    s_module_non_code = NULL;
    s_module_non_code_count = 0;
    s_module_non_code_capacity = 0;
    free((void *)s_module_resume);
    s_module_resume = NULL;
    s_module_resume_count = 0;
}

static void set_fault(
    SrGuestInterpFault *fault,
    uint32_t pc,
    uint32_t opcode,
    uint32_t address,
    int opcode_valid) {
    if (!fault) {
        return;
    }
    fault->pc = pc;
    fault->opcode = opcode;
    fault->address = address;
    fault->opcode_valid = opcode_valid;
}

/* Translate a cpu_lle helper return (<0, flow metadata set) into an
 * interpreter result. Only called when the helper reported a transfer. */
static SrGuestInterpResult map_flow_result(
    CpuState *s,
    int helper_rc,
    SrGuestInterpFault *fault,
    uint32_t pc,
    uint32_t opcode) {
    (void)helper_rc;
    switch (s->flow_kind) {
    case SR_FLOW_EXCEPTION:
        return SR_GUEST_INTERP_EXCEPTION;
    case SR_FLOW_ERET:
        return SR_GUEST_INTERP_ERET;
    default:
        set_fault(fault, pc, opcode, s->flow_target, 1);
        return SR_GUEST_INTERP_FLOW_FATAL;
    }
}

/* Fetch tier: interpretation needs the actual instruction word, so this is the
 * only place that couples executable authority with arena-backed readability.
 * An owned but unbacked PC fails closed here as a precise memory fault instead
 * of reading fabricated or out-of-arena bytes. */
static SrGuestInterpResult fetch_instruction(
    uint32_t pc,
    uint32_t *opcode,
    SrGuestInterpFault *fault) {
    if ((pc & 3u) != 0u) {
        set_fault(fault, pc, 0u, pc, 0);
        return SR_GUEST_INTERP_MISALIGNED_PC;
    }

    /* A bound runtime-placed module is the only authority for its own image range, for
     * the interpreter as for sr_lookup (sr_exec_span_owns_fetch): its translated spans are
     * analyzer-owned code, so an entry the analysis missed there is interpreted. */
    if (atomic_load_explicit(&s_module_bound_count, memory_order_acquire) != 0u) {
        int module_authority = sr_module_code_fetch_authority(pc);
        if (module_authority == 1) {
            if (!sr_inrange_n(pc, 4u)) {
                set_fault(fault, pc, 0u, pc, 0);
                return SR_GUEST_INTERP_MEMORY_FAULT;
            }
            *opcode = MEM_R32(pc);
            return SR_GUEST_INTERP_AOT_HANDOFF;
        }
        if (module_authority == 0) {
            set_fault(fault, pc, 0u, pc, 0);
            return SR_GUEST_INTERP_NOT_EXECUTABLE;
        }
    }

    int touches_span_boundary = 0;
    if (exec_span_find(pc, &touches_span_boundary)) {
        if (!sr_inrange_n(pc, 4u)) {
            set_fault(fault, pc, 0u, pc, 0);
            return SR_GUEST_INTERP_MEMORY_FAULT;
        }
        *opcode = MEM_R32(pc);
        return SR_GUEST_INTERP_AOT_HANDOFF;
    }

    set_fault(fault, pc, 0u, pc, 0);
    return touches_span_boundary ? SR_GUEST_INTERP_FETCH_BOUNDARY
                                 : SR_GUEST_INTERP_NOT_EXECUTABLE;
}

static uint32_t read_gpr(const CpuState *s, uint32_t index) {
    return index == 0u ? 0u : s->r[index];
}

static void write_gpr(CpuState *s, uint32_t index, uint32_t value) {
    if (index != 0u) {
        s->r[index] = value;
    }
}

static uint32_t sign_extend_16(uint32_t opcode) {
    uint32_t value = opcode & 0xffffu;
    return (value & 0x8000u) != 0u ? value | 0xffff0000u : value;
}

/* Every control-transfer encoding this file recognises, plus every control
 * encoding it deliberately does NOT implement.
 *
 * Both sets matter. The first drives the branch machinery below; the second
 * keeps an unimplemented transfer OUT of the straight-line executor, where its
 * bit fields would otherwise be decoded as some unrelated arithmetic form. A
 * control instruction is never "an opcode we happen not to know" -- misreading
 * one silently rewrites the program's shape. */
static int is_control_opcode(uint32_t opcode) {
    const uint32_t primary = opcode >> 26;
    if (primary == 0u) {
        const uint32_t funct = opcode & 0x3fu;
        /* syscall/break trap without a delay slot; they still classify as
         * control so the straight-line executor cannot misread them as
         * arithmetic (spec 3.5). eret is recognized by its exact encoding. */
        return funct == 0x08u || funct == 0x09u ||
               funct == 0x0cu || funct == 0x0du;
    }
    if (opcode == SR_OPCODE_ERET) {
        return 1;
    }
    switch (primary) {
    case 0x01u:                                     /* REGIMM b*z / b*zal */
    case 0x02u: case 0x03u:                         /* j, jal */
    case 0x04u: case 0x05u: case 0x06u: case 0x07u: /* beq, bne, blez, bgtz */
    case 0x14u: case 0x15u: case 0x16u: case 0x17u: /* the *l likely forms */
        return 1;
    case 0x11u: case 0x12u:                         /* the COP1/COP2 branch group */
        return ((opcode >> 21) & 31u) == 8u;
    default:
        return 0;
    }
}

/* Bounded guest memory access.
 *
 * Alignment is checked before the bounds test and both are checked before any
 * architectural effect, so a rejected access leaves CpuState and guest memory
 * exactly as they were. Sub-word widths use the same rule as the word forms
 * that already existed here: this layer is strictly more fail-closed than the
 * MEM_* accessors the generated code uses, which absorb an out-of-range access
 * through sr_oor() instead of stopping. */
static int aligned_for(uint32_t address, unsigned width) {
    return (address & (width - 1u)) == 0u;
}

/* Execute one non-control instruction.
 *
 * `store_address`/`store_size` report the instruction's guest store so the
 * caller can hand it to sr_end() -- the same (address, size) pair the generated
 * code passes -- keeping both execution lanes' instruction traces in the one
 * canonical format. */
static SrGuestInterpResult execute_noncontrol(
    CpuState *s, uint32_t visible_cc,
    uint32_t pc,
    uint32_t opcode,
    uint32_t *store_address,
    int *store_size,
    SrGuestInterpFault *fault) {
    const uint32_t primary = opcode >> 26;
    const uint32_t rs = (opcode >> 21) & 31u;
    const uint32_t rt = (opcode >> 16) & 31u;
    const uint32_t rd = (opcode >> 11) & 31u;
    const uint32_t shift = (opcode >> 6) & 31u;

    *store_address = 0u;
    *store_size = 0;

    /* A transfer reaching the straight-line executor -- a branch in a delay
     * slot, or a form this file does not implement -- is rejected as itself,
     * never decoded as arithmetic. The two trap forms are exempt: they are
     * classified as control for fetch ordering, but a delay-slot occurrence
     * still executes here under the caller's delay context (spec 3.5). */
    if (is_control_opcode(opcode) &&
        !(primary == 0x00u &&
          (((opcode & 0x3fu) == 0x0cu) || ((opcode & 0x3fu) == 0x0du)))) {
        set_fault(fault, pc, opcode, pc, 1);
        return SR_GUEST_INTERP_UNSUPPORTED;
    }

    if (primary == 0x00u) { /* SPECIAL */
        const uint32_t funct = opcode & 0x3fu;
        if (funct == 0x0cu || funct == 0x0du) {
            /* Delay-slot trap (straight-line traps classify as control and
             * never arrive here). EPC/BD come from the delay context the
             * branch path installed; with the LLE gate off this keeps the
             * historical UNSUPPORTED result. */
            if (!sr_cpu_lle_enabled()) {
                set_fault(fault, pc, opcode, pc, 1);
                return SR_GUEST_INTERP_UNSUPPORTED;
            }
            {
                uint32_t exception_pc = s->in_delay_slot != 0u ? s->next_pc : pc;
                unsigned delay = s->in_delay_slot != 0u ? 1u : 0u;
                unsigned code = funct == 0x0cu ? SR_EXC_SYS : SR_EXC_BP;
                int rc = sr_cpu_raise_exception(
                    s, code, pc, exception_pc, 0u, delay, 0u);
                return map_flow_result(s, rc, fault, pc, opcode);
            }
        }
        switch (funct) {
        case 0x00u: write_gpr(s, rd, read_gpr(s, rt) << shift); break;   /* sll */
        case 0x02u: /* srl; Allegrex rs=1 is the rotate rotr, other rs values are reserved */
            if (rs == 1u) {
                const uint32_t v = read_gpr(s, rt);
                write_gpr(s, rd, shift == 0u ? v : (v >> shift) | (v << (32u - shift)));
            } else if (rs == 0u) {
                write_gpr(s, rd, read_gpr(s, rt) >> shift);
            } else {
                set_fault(fault, pc, opcode, pc, 1);
                return SR_GUEST_INTERP_UNSUPPORTED;
            }
            break;
        case 0x03u: /* sra */
            write_gpr(s, rd, (uint32_t)(sr_u32_as_s32(read_gpr(s, rt)) >> shift));
            break;
        case 0x04u: /* sllv */
            write_gpr(s, rd, read_gpr(s, rt) << (read_gpr(s, rs) & 31u));
            break;
        case 0x06u: { /* srlv; Allegrex sa=1 is the rotate rotrv, other sa values are reserved */
            const uint32_t v = read_gpr(s, rt);
            const uint32_t amount = read_gpr(s, rs) & 31u;
            if (shift == 1u) {
                write_gpr(s, rd, amount == 0u ? v : (v >> amount) | (v << (32u - amount)));
            } else if (shift == 0u) {
                write_gpr(s, rd, v >> amount);
            } else {
                set_fault(fault, pc, opcode, pc, 1);
                return SR_GUEST_INTERP_UNSUPPORTED;
            }
            break;
        }
        case 0x07u: /* srav */
            write_gpr(s, rd, (uint32_t)(sr_u32_as_s32(read_gpr(s, rt)) >>
                                        (read_gpr(s, rs) & 31u)));
            break;
        case 0x0au: /* movz rd, rs, rt */
            if (read_gpr(s, rt) == 0u) write_gpr(s, rd, read_gpr(s, rs));
            break;
        case 0x0bu: /* movn rd, rs, rt */
            if (read_gpr(s, rt) != 0u) write_gpr(s, rd, read_gpr(s, rs));
            break;
        case 0x10u: write_gpr(s, rd, s->hi); break;                      /* mfhi */
        case 0x11u: s->hi = read_gpr(s, rs); break;                      /* mthi */
        case 0x12u: write_gpr(s, rd, s->lo); break;                      /* mflo */
        case 0x13u: s->lo = read_gpr(s, rs); break;                      /* mtlo */
        case 0x16u: { /* clz (Allegrex) */
            const uint32_t v = read_gpr(s, rs);
            uint32_t count = 0u;
            while (count < 32u && (v & (UINT32_C(0x80000000) >> count)) == 0u) count++;
            write_gpr(s, rd, count);
            break;
        }
        case 0x17u: { /* clo (Allegrex) */
            const uint32_t v = read_gpr(s, rs);
            uint32_t count = 0u;
            while (count < 32u && (v & (UINT32_C(0x80000000) >> count)) != 0u) count++;
            write_gpr(s, rd, count);
            break;
        }
        case 0x18u: { /* mult */
            const int64_t product = (int64_t)sr_u32_as_s32(read_gpr(s, rs)) *
                                    (int64_t)sr_u32_as_s32(read_gpr(s, rt));
            s->lo = (uint32_t)((uint64_t)product & 0xffffffffu);
            s->hi = (uint32_t)((uint64_t)product >> 32);
            break;
        }
        case 0x19u: { /* multu */
            const uint64_t product = (uint64_t)read_gpr(s, rs) * (uint64_t)read_gpr(s, rt);
            s->lo = (uint32_t)(product & 0xffffffffu);
            s->hi = (uint32_t)(product >> 32);
            break;
        }
        case 0x1au: { /* div: the PSP's results for overflow and a zero divisor */
            const int32_t a = sr_u32_as_s32(read_gpr(s, rs));
            const int32_t b = sr_u32_as_s32(read_gpr(s, rt));
            if (a == INT32_MIN && b == -1) {
                /* Tested before / and %, which are undefined here. HI is 0 on the PSP
                 * (pspautotests tests/cpu/cpu_alu/cpu_div.expected at 257cfb5ad7, #3031). */
                s->lo = 0x80000000u;
                s->hi = 0u;
            } else if (b != 0) {
                s->lo = (uint32_t)(a / b);
                s->hi = (uint32_t)(a % b);
            } else {
                s->lo = a < 0 ? 1u : 0xffffffffu;
                s->hi = (uint32_t)a;
            }
            break;
        }
        case 0x1bu: { /* divu */
            const uint32_t a = read_gpr(s, rs);
            const uint32_t b = read_gpr(s, rt);
            if (b != 0u) {
                s->lo = a / b;
                s->hi = a % b;
            } else {
                s->lo = a <= 0xffffu ? 0xffffu : 0xffffffffu;
                s->hi = a;
            }
            break;
        }
        case 0x1cu: case 0x1du: case 0x2eu: case 0x2fu: {
            /* madd / maddu / msub / msubu (Allegrex, in the SPECIAL table) */
            uint64_t acc = ((uint64_t)s->hi << 32) | s->lo;
            const uint64_t product = (funct == 0x1cu || funct == 0x2eu)
                ? (uint64_t)((int64_t)sr_u32_as_s32(read_gpr(s, rs)) *
                             (int64_t)sr_u32_as_s32(read_gpr(s, rt)))
                : (uint64_t)read_gpr(s, rs) * (uint64_t)read_gpr(s, rt);
            acc = funct <= 0x1du ? acc + product : acc - product;
            s->lo = (uint32_t)acc;
            s->hi = (uint32_t)(acc >> 32);
            break;
        }
        case 0x20u: /* add: the PSP's add does not trap on overflow */
        case 0x21u: write_gpr(s, rd, read_gpr(s, rs) + read_gpr(s, rt)); break;  /* addu */
        case 0x22u: /* sub: likewise */
        case 0x23u: write_gpr(s, rd, read_gpr(s, rs) - read_gpr(s, rt)); break;  /* subu */
        case 0x24u: write_gpr(s, rd, read_gpr(s, rs) & read_gpr(s, rt)); break;  /* and */
        case 0x25u: write_gpr(s, rd, read_gpr(s, rs) | read_gpr(s, rt)); break;  /* or */
        case 0x26u: write_gpr(s, rd, read_gpr(s, rs) ^ read_gpr(s, rt)); break;  /* xor */
        case 0x27u: write_gpr(s, rd, ~(read_gpr(s, rs) | read_gpr(s, rt))); break;  /* nor */
        case 0x2au: /* slt */
            write_gpr(s, rd,
                      sr_u32_as_s32(read_gpr(s, rs)) < sr_u32_as_s32(read_gpr(s, rt))
                          ? 1u : 0u);
            break;
        case 0x2bu: /* sltu */
            write_gpr(s, rd, read_gpr(s, rs) < read_gpr(s, rt) ? 1u : 0u);
            break;
        case 0x2cu: { /* max (Allegrex) */
            const int32_t a = sr_u32_as_s32(read_gpr(s, rs));
            const int32_t b = sr_u32_as_s32(read_gpr(s, rt));
            write_gpr(s, rd, (uint32_t)(a > b ? a : b));
            break;
        }
        case 0x2du: { /* min (Allegrex) */
            const int32_t a = sr_u32_as_s32(read_gpr(s, rs));
            const int32_t b = sr_u32_as_s32(read_gpr(s, rt));
            write_gpr(s, rd, (uint32_t)(a < b ? a : b));
            break;
        }
        default:
            set_fault(fault, pc, opcode, pc, 1);
            return SR_GUEST_INTERP_UNSUPPORTED;
        }
        s->r[0] = 0u;
        return SR_GUEST_INTERP_AOT_HANDOFF;
    }

    if (primary == 0x1fu) { /* SPECIAL3: Allegrex ext/ins/seb/seh */
        const uint32_t funct = opcode & 0x3fu;
        if (funct == 0x00u) { /* ext: rd encodes size-1, sa encodes pos */
            const uint32_t pos = shift;
            const uint32_t size = rd + 1u;
            if (pos + size > 32u) {
                set_fault(fault, pc, opcode, pc, 1);
                return SR_GUEST_INTERP_UNSUPPORTED;
            }
            const uint32_t value_mask = size == 32u
                ? UINT32_MAX : (UINT32_C(1) << size) - 1u;
            write_gpr(s, rt, (read_gpr(s, rs) >> pos) & value_mask);
        } else if (funct == 0x04u) { /* ins: rd encodes msb, sa encodes pos */
            const uint32_t pos = shift;
            const uint32_t msb = rd;
            if (msb < pos) {
                set_fault(fault, pc, opcode, pc, 1);
                return SR_GUEST_INTERP_UNSUPPORTED;
            }
            const uint32_t size = msb - pos + 1u;
            const uint32_t value_mask = size == 32u
                ? UINT32_MAX : (UINT32_C(1) << size) - 1u;
            const uint32_t field_mask = value_mask << pos;
            const uint32_t old_value = read_gpr(s, rt);
            const uint32_t inserted = (read_gpr(s, rs) << pos) & field_mask;
            write_gpr(s, rt, (old_value & ~field_mask) | inserted);
        } else if (funct == 0x20u && rs == 0u &&
                   (shift == 0x02u || shift == 0x03u || shift == 0x10u ||
                    shift == 0x14u || shift == 0x18u)) {
            const uint32_t value = read_gpr(s, rt);
            if (shift == 0x02u) { /* wsbh */
                write_gpr(s, rd, ((value & 0x00ff00ffu) << 8) | ((value >> 8) & 0x00ff00ffu));
            } else if (shift == 0x03u) { /* wsbw */
                write_gpr(s, rd, (value << 24) | ((value & 0x0000ff00u) << 8) |
                                 ((value >> 8) & 0x0000ff00u) | (value >> 24));
            } else if (shift == 0x14u) { /* bitrev (Allegrex) */
                uint32_t reversed = 0u;
                for (unsigned bit = 0u; bit < 32u; bit++)
                    reversed |= ((value >> bit) & 1u) << (31u - bit);
                write_gpr(s, rd, reversed);
            } else if (shift == 0x10u) { /* seb */
                const uint32_t byte = value & 0xffu;
                write_gpr(s, rd, (byte & 0x80u) != 0u ? byte | 0xffffff00u : byte);
            } else { /* seh */
                const uint32_t half = value & 0xffffu;
                write_gpr(s, rd, (half & 0x8000u) != 0u ? half | 0xffff0000u : half);
            }
        } else {
            set_fault(fault, pc, opcode, pc, 1);
            return SR_GUEST_INTERP_UNSUPPORTED;
        }
        s->r[0] = 0u;
        return SR_GUEST_INTERP_AOT_HANDOFF;
    }

    if (primary == 0x10u) { /* COP0 (spec 3.5) */
        /* With the LLE gate off every COP0 shape keeps the historical
         * UNSUPPORTED result. ERET never executes here: it classifies as
         * control, so reaching this path means a delay-slot occurrence,
         * which is unpredictable on MIPS hardware and fails closed. */
        if (!sr_cpu_lle_enabled() || opcode == SR_OPCODE_ERET) {
            set_fault(fault, pc, opcode, pc, 1);
            return SR_GUEST_INTERP_UNSUPPORTED;
        }
        {
            const uint32_t cop_rs = (opcode >> 21) & 31u;
            const uint32_t cop_rt = (opcode >> 16) & 31u;
            const uint32_t cop_rd = (opcode >> 11) & 31u;
            const uint32_t sel = opcode & 7u;
            int rc;
            /* Like the COP1 move-shape check above, MFC0/MTC0 require their
             * reserved bits (10:3) to be zero; anything else is not a move. */
            if ((cop_rs != 0x00u && cop_rs != 0x04u) ||
                (opcode & 0x000007F8u) != 0u) {
                set_fault(fault, pc, opcode, pc, 1);
                return SR_GUEST_INTERP_UNSUPPORTED;
            }
            if (cop_rs == 0x00u) {
                rc = sr_cp0_mfc0(s, cop_rt, cop_rd, sel, pc);
            } else {
                rc = sr_cp0_mtc0(s, cop_rt, cop_rd, sel, pc);
            }
            if (rc == 0) {
                s->r[0] = 0u;
                return SR_GUEST_INTERP_AOT_HANDOFF;
            }
            return map_flow_result(s, rc, fault, pc, opcode);
        }
    }

    if (primary == 0x11u) { /* COP1 -- scalar FPU */
        const uint32_t fmt = rs;
        const uint32_t ft = rt;
        const uint32_t fs = rd;
        const uint32_t fd = shift;
        const uint32_t funct = opcode & 0x3fu;
        /* mfc1/mtc1 carry no function field: bits 10:0 are defined zero. Testing
         * `fmt` alone would decode every reserved COP1 encoding that happens to
         * share the fmt as a register move -- the precise "misreading one
         * silently rewrites the program" failure this file refuses elsewhere.
         * Found by the interpreter form census in tests/fixtures/cosim. */
        const int move_shape = (opcode & 0x7ffu) == 0u;
        if (fmt == 0x00u && move_shape) {         /* mfc1 rt, fs */
            write_gpr(s, ft, s->fi[fs]);
        } else if (fmt == 0x02u && move_shape) {  /* cfc1 */
            write_gpr(s, ft, fs == 31u ? s->fcr31 : (fs == 0u ? SR_FCR0_FIR : 0u));
        } else if (fmt == 0x06u && move_shape) {  /* ctc1 */
            if (fs == 31u) {
                s->fcr31 = read_gpr(s, ft) & ~SR_FCR31_CTC1_UNWRITABLE;
                s->fpcond = (s->fcr31 >> 23) & 1u;
            }
        } else if (fmt == 0x04u && move_shape) {  /* mtc1 rt, fs */
            s->fi[fs] = read_gpr(s, ft);
        } else if (fmt == 0x10u && funct == 0x06u && ft == 0u) { /* mov.s fd,fs */
            /* MOV.S is a non-arithmetic register copy.  Preserve every bit,
             * including signaling NaN payloads and denormals, independently
             * of FCR31.FS and the host floating-point environment. */
            s->fi[fd] = s->fi[fs];
        } else if (fmt == 0x10u && funct == 0x00u) {   /* add.s */
            SR_NAN_TRAP_STORE_F2(pc, "add.s", fd, fs, ft,
                                 sr_fpu_add_s(s->f[fs], s->f[ft], s->fcr31));
        } else if (fmt == 0x10u && funct == 0x01u) {   /* sub.s */
            SR_NAN_TRAP_STORE_F2(pc, "sub.s", fd, fs, ft,
                                 sr_fpu_sub_s(s->f[fs], s->f[ft], s->fcr31));
        } else if (fmt == 0x10u && funct == 0x03u) {   /* div.s */
            SR_NAN_TRAP_STORE_F2(pc, "div.s", fd, fs, ft,
                                 sr_fpu_div_s(s->f[fs], s->f[ft], s->fcr31));
        } else if (fmt == 0x10u && funct == 0x04u) {   /* sqrt.s */
            SR_NAN_TRAP_STORE_F1(pc, "sqrt.s", fd, fs, sr_fpu_sqrt_s(s->f[fs], s->fcr31));
        } else if (fmt == 0x10u && funct == 0x05u) {   /* abs.s */
            SR_NAN_TRAP_STORE_F1(pc, "abs.s", fd, fs, fabsf(s->f[fs]));
        } else if (fmt == 0x10u && funct == 0x07u) {   /* neg.s */
            SR_NAN_TRAP_STORE_F1(pc, "neg.s", fd, fs, -s->f[fs]);
        } else if (fmt == 0x10u && funct == 0x02u) {   /* mul.s */
            /* Classify the inf*0 case from RAW bits, exactly as the generated
             * code does: a floating precheck would itself be a guest-sensitive
             * comparison outside the scoped FP window (see fp_convert.h). */
            const uint32_t a_bits = s->fi[fs];
            const uint32_t b_bits = s->fi[ft];
            if (((a_bits & 0x7fffffffu) == 0x7f800000u && (b_bits & 0x7fffffffu) == 0u) ||
                ((b_bits & 0x7fffffffu) == 0x7f800000u && (a_bits & 0x7fffffffu) == 0u)) {
                /* Hardware-mandated inf*0 NaN, and one of the operands is not
                 * finite, so SR_NAN_TRAP correctly stays silent about it. */
                s->fi[fd] = 0x7fc00000u;
            } else {
                SR_NAN_TRAP_STORE_F2(pc, "mul.s", fd, fs, ft,
                                     sr_fpu_mul_s(s->f[fs], s->f[ft], s->fcr31));
            }
        } else if (fmt == 0x10u && (funct == 0x24u || (funct >= 0x0cu && funct <= 0x0fu))) { /* word conversions */
            s->fi[fd] = sr_fpu_to_word(s->f[fs], funct, s->fcr31);
        } else if (fmt == 0x10u && funct >= 0x30u) {   /* c.cond.s */
            s->fpcond = sr_fpu_condition_s(funct & 0x0fu, s->fi[fs], s->fi[ft]);
            /* Allegrex exposes FCC0; PSP-FPU-CC-001 measured that condition
             * code selectors alias this bit for both compare and branch. */
            s->fcr31 = (s->fcr31 & ~0x00800000u) | (s->fpcond << 23);
        } else if (fmt == 0x14u && funct == 0x20u) {   /* cvt.s.w */
            s->f[fd] = sr_fpu_cvt_s_w(sr_u32_as_s32(s->fi[fs]), s->fcr31);
        } else {
            set_fault(fault, pc, opcode, pc, 1);
            return SR_GUEST_INTERP_UNSUPPORTED;
        }
        s->r[0] = 0u;
        return SR_GUEST_INTERP_AOT_HANDOFF;
    }

    /* Immediate ALU. */
    if (primary == 0x08u) {        /* addi: the PSP's addi does not trap on overflow */
        write_gpr(s, rt, read_gpr(s, rs) + sign_extend_16(opcode));
        s->r[0] = 0u;
        return SR_GUEST_INTERP_AOT_HANDOFF;
    }
    if (primary == 0x0au) {        /* slti rt, rs, immediate */
        write_gpr(s, rt, sr_u32_as_s32(read_gpr(s, rs)) <
                             sr_u32_as_s32(sign_extend_16(opcode)) ? 1u : 0u);
        s->r[0] = 0u;
        return SR_GUEST_INTERP_AOT_HANDOFF;
    }
    if (primary == 0x0bu) {        /* sltiu: an unsigned compare with the sign-extended immediate */
        write_gpr(s, rt, read_gpr(s, rs) < sign_extend_16(opcode) ? 1u : 0u);
        s->r[0] = 0u;
        return SR_GUEST_INTERP_AOT_HANDOFF;
    }
    if (primary == 0x0cu) {        /* andi rt, rs, immediate (zero extended) */
        write_gpr(s, rt, read_gpr(s, rs) & (opcode & 0xffffu));
        s->r[0] = 0u;
        return SR_GUEST_INTERP_AOT_HANDOFF;
    }
    if (primary == 0x0eu) {        /* xori rt, rs, immediate (zero extended) */
        write_gpr(s, rt, read_gpr(s, rs) ^ (opcode & 0xffffu));
        s->r[0] = 0u;
        return SR_GUEST_INTERP_AOT_HANDOFF;
    }
    if (primary == 0x09u) {        /* addiu rt, rs, immediate */
        write_gpr(s, rt, read_gpr(s, rs) + sign_extend_16(opcode));
        s->r[0] = 0u;
        return SR_GUEST_INTERP_AOT_HANDOFF;
    }
    if (primary == 0x0du) {        /* ori rt, rs, immediate (zero extended) */
        write_gpr(s, rt, read_gpr(s, rs) | (opcode & 0xffffu));
        s->r[0] = 0u;
        return SR_GUEST_INTERP_AOT_HANDOFF;
    }
    if (primary == 0x0fu) {        /* lui rt, immediate */
        write_gpr(s, rt, (opcode & 0xffffu) << 16);
        s->r[0] = 0u;
        return SR_GUEST_INTERP_AOT_HANDOFF;
    }

    /* Loads and stores. Width, signedness and the FPU register file are all
     * selected here so one bounds/alignment contract covers every form. */
    {
        unsigned width = 0u;
        int is_store = 0;
        switch (primary) {
        case 0x20u: case 0x24u: case 0x28u: width = 1u; is_store = primary == 0x28u; break;
        case 0x21u: case 0x25u: case 0x29u: width = 2u; is_store = primary == 0x29u; break;
        case 0x23u: case 0x2bu: case 0x31u: case 0x39u:
        case 0x30u: case 0x38u:    /* ll / sc: word access plus the MIPS32 LLbit */
            width = 4u;
            is_store = primary == 0x2bu || primary == 0x39u || primary == 0x38u;
            break;
        default: break;
        }
        if (width != 0u) {
            const uint32_t address = read_gpr(s, rs) + sign_extend_16(opcode);
            /* With the LLE gate on, an address error is the guest's to handle:
             * it enters the exception vector with BadVAddr set, exactly as the
             * hardware oracle measured (PSP-A3-01). With the gate off this stays
             * the historical fail-closed abort, so default behaviour is
             * unchanged. The gate also covers user-mode kernel-segment access,
             * which the range check below cannot see: sr_inrange_n() masks the
             * address into RAM and would accept it. */
            if (sr_cpu_lle_enabled()) {
                const unsigned access_fault =
                    sr_cpu_data_access_fault(s, address, width, is_store);
                if (access_fault != 0u) {
                    int rc;
                    sr_begin(s, pc, opcode);
                    rc = sr_cpu_raise_data_fault(s, access_fault, address, pc);
                    if (rc == 0) {
                        /* An address error always transfers; a zero return
                         * would mean the load or store completed inline. */
                        set_fault(fault, pc, opcode, address, 1);
                        return SR_GUEST_INTERP_UNSUPPORTED;
                    }
                    sr_end(s, 0u, 0);
                    return map_flow_result(s, rc, fault, pc, opcode);
                }
            }
            if (!aligned_for(address, width)) {
                set_fault(fault, pc, opcode, address, 1);
                return SR_GUEST_INTERP_MISALIGNED_DATA;
            }
            if (is_store) {
                if (!sr_inrange_n(address, width)) {
                    set_fault(fault, pc, opcode, address, 1);
                    return SR_GUEST_INTERP_MEMORY_FAULT;
                }
                if (primary == 0x38u) {
                    /* sc: store and report 1 only while the link is set, else
                     * store nothing and report 0. The address checks above ran
                     * first, as for every store, so they do not depend on the
                     * link. LLbit itself is left as found; only the events
                     * that end an atomic window clear it (sr_cpu_link_clear). */
                    const uint32_t linked = s->llbit != 0u ? 1u : 0u;
                    if (linked) {
                        MEM_W32_PC(address, read_gpr(s, rt), pc);
                        *store_address = address;
                        *store_size = (int)width;
                    }
                    write_gpr(s, rt, linked);
                    s->r[0] = 0u;
                    return SR_GUEST_INTERP_AOT_HANDOFF;
                }
                switch (primary) {
                case 0x28u: MEM_W8_PC(address, read_gpr(s, rt), pc); break;
                case 0x29u: MEM_W16_PC(address, read_gpr(s, rt), pc); break;
                case 0x2bu: MEM_W32_PC(address, read_gpr(s, rt), pc); break;
                default:    MEM_W32_PC(address, s->fi[rt], pc); break;  /* swc1 */
                }
                *store_address = address;
                *store_size = (int)width;
            } else {
                if (!sr_inrange_n(address, width)) {
                    set_fault(fault, pc, opcode, address, 1);
                    return SR_GUEST_INTERP_MEMORY_FAULT;
                }
                switch (primary) {
                case 0x20u: /* lb -- sign extended */
                    write_gpr(s, rt, (uint32_t)(int32_t)(int8_t)MEM_R8(address));
                    break;
                case 0x24u: /* lbu */
                    write_gpr(s, rt, MEM_R8(address));
                    break;
                case 0x21u: /* lh -- sign extended */
                    write_gpr(s, rt, (uint32_t)(int32_t)(int16_t)MEM_R16(address));
                    break;
                case 0x25u: /* lhu */
                    write_gpr(s, rt, MEM_R16(address));
                    break;
                case 0x23u: /* lw */
                    write_gpr(s, rt, MEM_R32(address));
                    break;
                case 0x30u: /* ll: load the word and set the link */
                    write_gpr(s, rt, MEM_R32(address));
                    s->llbit = 1u;
                    break;
                default:    /* lwc1 */
                    s->fi[rt] = MEM_R32(address);
                    break;
                }
            }
            s->r[0] = 0u;
            return SR_GUEST_INTERP_AOT_HANDOFF;
        }
    }

    /* The left/right word forms merge bytes within the aligned containing
     * word.  Reuse the runtime accessors so their byte selection, aliasing and
     * write instrumentation stay identical to generated code.  Stores are
     * read-modify-write operations, so require the complete word to be both
     * readable and writable before either accessor runs. */
    if (primary == 0x22u || primary == 0x26u ||
        primary == 0x2Au || primary == 0x2Eu) {
        const uint32_t address = read_gpr(s, rs) + sign_extend_16(opcode);
        const uint32_t word_address = address & ~3u;
        const int is_store = primary == 0x2Au || primary == 0x2Eu;
        if (is_store) {
            if (!sr_inrange_n(word_address, 4u)) {
                set_fault(fault, pc, opcode, word_address, 1);
                return SR_GUEST_INTERP_MEMORY_FAULT;
            }
            if (primary == 0x2Au) {
                sr_swl_pc(address, read_gpr(s, rt), pc);
            } else {
                sr_swr_pc(address, read_gpr(s, rt), pc);
            }
            *store_address = word_address;
            *store_size = 4;
        } else {
            if (!sr_inrange_n(word_address, 4u)) {
                set_fault(fault, pc, opcode, word_address, 1);
                return SR_GUEST_INTERP_MEMORY_FAULT;
            }
            if (primary == 0x22u) {
                write_gpr(s, rt, sr_lwl(read_gpr(s, rt), address));
            } else {
                write_gpr(s, rt, sr_lwr(read_gpr(s, rt), address));
            }
        }
        s->r[0] = 0u;
        return SR_GUEST_INTERP_AOT_HANDOFF;
    }

    /* Only the condition transfers, vcmp and the measured prefix barriers. */
    if ((opcode & 0xffe0ffffu) == 0x48600083u) {
        write_gpr(s, rt, visible_cc);
        return SR_GUEST_INTERP_AOT_HANDOFF;
    }
    if ((opcode & 0xffe0ffffu) == OP_MTVC_CC || (opcode & 0xff800000u) == 0x6c000000u ||
        opcode == 0xffff0000u || opcode == 0xffff0320u || opcode == 0xffff040du) {
        if (sr_vfpu_interp(s, opcode) != SR_VFPU_OTHER) return SR_GUEST_INTERP_AOT_HANDOFF;
        set_fault(fault, pc, opcode, pc, 1);
        return SR_GUEST_INTERP_UNSUPPORTED;
    }

    /* VFPU loads and stores under --lle-cpu (runs PSP-A3-08..15). Widths mirror
     * the codegen guard: lv.s/sv.s width 4, lv.q/sv.q width 16, lvl/lvr/svl/svr
     * width 0 (never guarded, like lwl/lwr/swl/swr). With the gate off this
     * stays the historical UNSUPPORTED so default behaviour and the cosim form
     * census are unchanged. With the gate on, a faulting access enters the
     * exception vector exactly like a scalar fault; otherwise the authoritative
     * sr_vfpu_interp performs the access at the same point the scalar lane
     * performs its MEM_* access. PSP-A3-12 (sv.s+2 AdES), PSP-A3-13 (sv.q+8
     * AdES), PSP-A3-14 (lv.q in a delay slot: BD 1, EPC = branch) and PSP-A3-15
     * (lvl.q at odd completes) confirm this guard; no VFPU alignment cell
     * remains synthetic. */
    {
        int is_vfpu_mem = 0;
        unsigned vfpu_width = 0u;
        int vfpu_is_store = 0;
        switch (primary) {
        case 0x32u: vfpu_width = 4u; vfpu_is_store = 0; is_vfpu_mem = 1; break;
        case 0x3au: vfpu_width = 4u; vfpu_is_store = 1; is_vfpu_mem = 1; break;
        case 0x36u: vfpu_width = 16u; vfpu_is_store = 0; is_vfpu_mem = 1; break;
        case 0x3eu: vfpu_width = 16u; vfpu_is_store = 1; is_vfpu_mem = 1; break;
        case 0x35u: case 0x3du: is_vfpu_mem = 1; vfpu_width = 0u; break;
        default: break;
        }
        if (is_vfpu_mem) {
            if (!sr_cpu_lle_enabled()) {
                set_fault(fault, pc, opcode, pc, 1);
                return SR_GUEST_INTERP_UNSUPPORTED;
            }
            (void)sr_vfpu_note_unverified(opcode, pc); /* log only; before any fault */
            if (vfpu_width != 0u) {
                const uint32_t vfpu_address =
                    read_gpr(s, rs) + sign_extend_16(opcode & 0xFFFCu);
                const unsigned vfpu_fault =
                    sr_cpu_data_access_fault(s, vfpu_address, vfpu_width, vfpu_is_store);
                if (vfpu_fault != 0u) {
                    int rc;
                    sr_begin(s, pc, opcode);
                    rc = sr_cpu_raise_data_fault(s, vfpu_fault, vfpu_address, pc);
                    if (rc == 0) {
                        set_fault(fault, pc, opcode, vfpu_address, 1);
                        return SR_GUEST_INTERP_UNSUPPORTED;
                    }
                    sr_end(s, 0u, 0);
                    return map_flow_result(s, rc, fault, pc, opcode);
                }
            }
            {
                uint32_t saved_pc = s->pc;
                int vfpu_rc;
                s->pc = pc;
                uint64_t perf_started = sr_perf_now_ns();
                vfpu_rc = sr_vfpu_interp(s, opcode);
                if (perf_started) sr_perf_vfpu(opcode, perf_started, vfpu_rc);
                if (s->flow_kind != 0u) {
                    int rc = -1;
                    return map_flow_result(s, rc, fault, pc, opcode);
                }
                s->pc = saved_pc;
                if (vfpu_rc == SR_VFPU_OTHER) {
                    set_fault(fault, pc, opcode, pc, 1);
                    return SR_GUEST_INTERP_UNSUPPORTED;
                }
                if (vfpu_rc == SR_VFPU_ACCESS_REFUSED) {
                    /* Out-of-range span, as for a scalar store: nothing was accessed. */
                    set_fault(fault, pc, opcode,
                              read_gpr(s, rs) + sign_extend_16(opcode & 0xFFFCu), 1);
                    return SR_GUEST_INTERP_MEMORY_FAULT;
                }
                if (primary == 0x3au) {
                    *store_address = read_gpr(s, rs) + sign_extend_16(opcode & 0xFFFCu);
                    *store_size = 4;
                } else if (primary == 0x3eu || primary == 0x3du) {
                    *store_address = read_gpr(s, rs) + sign_extend_16(opcode & 0xFFFCu);
                    *store_size = 16;
                } else {
                    *store_address = 0u;
                    *store_size = 0;
                }
                s->r[0] = 0u;
                return SR_GUEST_INTERP_AOT_HANDOFF;
            }
        }
    }

    set_fault(fault, pc, opcode, pc, 1);
    return SR_GUEST_INTERP_UNSUPPORTED;
}

/* One decoded control transfer.
 *
 * `taken` is resolved from the register file AS IT STANDS AT THE BRANCH, before
 * the link write and before the delay slot runs. `target` is likewise read at
 * the branch: a delay slot that overwrites a jr/jalr target register must not
 * change where control goes. Both are architectural requirements, and both are
 * only expressible by decoding the transfer before its slot -- which is why
 * this is a separate step rather than part of the executor above. */
typedef struct SrGuestInterpTransfer {
    uint32_t target;
    int link_register;   /* -1 when the form does not link */
    int taken;
    int likely;          /* annul the delay slot when not taken */
    int computed;        /* jr/jalr: the target is a code pointer read from a register */
    unsigned exc_code;   /* valid only for SR_CTL_EXCEPTION */
} SrGuestInterpTransfer;

typedef enum SrGuestInterpCtl {
    SR_CTL_NONE     = 0,   /* straight-line instruction */
    SR_CTL_TRANSFER = 1,   /* decoded, with or without the branch taken */
    SR_CTL_REJECT   = 2,   /* a control form this file does not implement */
    SR_CTL_EXCEPTION = 3,  /* trap: raises without a delay slot (spec 3.5) */
    SR_CTL_ERET     = 4,   /* eret: returns without a delay slot (spec 3.5) */
} SrGuestInterpCtl;

static SrGuestInterpCtl classify_control(
    const CpuState *s, uint32_t fcc, uint32_t cc,
    uint32_t pc,
    uint32_t opcode,
    SrGuestInterpTransfer *out) {
    const uint32_t primary = opcode >> 26;
    const uint32_t rs = (opcode >> 21) & 31u;
    const uint32_t rt = (opcode >> 16) & 31u;
    const uint32_t rd = (opcode >> 11) & 31u;

    out->target = 0u;
    out->link_register = -1;
    out->taken = 0;
    out->likely = 0;
    out->computed = 0;
    out->exc_code = 0u;

    if (!is_control_opcode(opcode)) {
        return SR_CTL_NONE;
    }

    /* LLE traps (spec 3.5). With the gate off they stay rejected, preserving
     * the historical UNSUPPORTED result and the cosim form census. Traps
     * have no delay slot: the run loop raises before fetching pc+4. */
    if (primary == 0x00u && ((opcode & 0x3fu) == 0x0cu || (opcode & 0x3fu) == 0x0du)) {
        if (!sr_cpu_lle_enabled()) {
            return SR_CTL_REJECT;
        }
        out->exc_code = ((opcode & 0x3fu) == 0x0cu) ? SR_EXC_SYS : SR_EXC_BP;
        out->taken = 1;
        return SR_CTL_EXCEPTION;
    }
    if (opcode == SR_OPCODE_ERET) {
        if (!sr_cpu_lle_enabled()) {
            return SR_CTL_REJECT;
        }
        out->taken = 1;
        return SR_CTL_ERET;
    }

    if (primary == 0x00u) {
        const uint32_t funct = opcode & 0x3fu;
        /* The PSP ignores bits 1:0 of a jr/jalr target: a jump to an aligned address + 1,
         * + 2 or + 3 runs the aligned word, links next+0, and the PC carries no low bits
         * (pspautotests e37443a6 tests/cpu/jump/unaligned.expected, recorded on a PSP:
         * `ran=003`, `link=next+0`, `bal ra=next+0`). The latched target is the aligned
         * one, so the null, ownership and return-boundary checks below judge that address,
         * as generated code does (emit_latched_target in tools/codegen.py). */
        if (funct == 0x08u && (opcode & 0x001fffc0u) == 0u) {  /* jr rs */
            out->target = read_gpr(s, rs) & ~3u;
            out->taken = 1;
            out->computed = 1;
            return SR_CTL_TRANSFER;
        }
        if (funct == 0x09u && (opcode & 0x001f07c0u) == 0u) {  /* jalr rd, rs */
            out->target = read_gpr(s, rs) & ~3u;
            out->computed = 1;
            /* rd == 0 links nowhere; the generated code omits the write for the
             * same encoding, so the two lanes agree by construction. */
            out->link_register = rd == 0u ? -1 : (int)rd;
            out->taken = 1;
            return SR_CTL_TRANSFER;
        }
        return SR_CTL_REJECT;
    }

    if (primary == 0x02u || primary == 0x03u) {  /* j / jal */
        out->target = ((pc + 4u) & 0xf0000000u) | ((opcode & 0x03ffffffu) << 2);
        out->link_register = primary == 0x03u ? 31 : -1;
        out->taken = 1;
        return SR_CTL_TRANSFER;
    }

    if (primary == 0x04u || primary == 0x05u ||
        primary == 0x14u || primary == 0x15u) {  /* beq/bne and likely forms */
        const uint32_t left = read_gpr(s, rs);
        const uint32_t right = read_gpr(s, rt);
        out->target = pc + 4u + (sign_extend_16(opcode) << 2);
        out->taken = (primary == 0x04u || primary == 0x14u)
            ? (left == right) : (left != right);
        out->likely = primary == 0x14u || primary == 0x15u;
        return SR_CTL_TRANSFER;
    }

    if (primary == 0x06u || primary == 0x07u) {  /* blez/bgtz */
        if (rt != 0u) return SR_CTL_REJECT;
        const int32_t value = sr_u32_as_s32(read_gpr(s, rs));
        out->target = pc + 4u + (sign_extend_16(opcode) << 2);
        out->taken = primary == 0x06u ? value <= 0 : value > 0;
        return SR_CTL_TRANSFER;
    }

    if (primary == 0x01u && (rt <= 3u || (rt >= 0x10u && rt <= 0x13u))) {
        /* bltz / bgez, and bltzal / bgezal, which link $ra = pc + 8 whether or not
         * they are taken, exactly as generated code writes it. */
        const int32_t value = sr_u32_as_s32(read_gpr(s, rs));
        out->target = pc + 4u + (sign_extend_16(opcode) << 2);
        out->taken = (rt & 1u) == 0u ? value < 0 : value >= 0;
        out->link_register = rt >= 0x10u ? 31 : -1;
        out->likely = (rt & 2u) != 0u;
        return SR_CTL_TRANSFER;
    }

    if (primary == 0x16u || primary == 0x17u) {  /* blezl/bgtzl */
        if (rt != 0u) return SR_CTL_REJECT;
        const int32_t value = sr_u32_as_s32(read_gpr(s, rs));
        out->target = pc + 4u + (sign_extend_16(opcode) << 2);
        out->taken = primary == 0x16u
            ? value <= 0 : value > 0;
        out->likely = 1;
        return SR_CTL_TRANSFER;
    }

    if ((primary == 0x11u || primary == 0x12u) && rs == 8u) {
        const uint32_t tf = (opcode >> 16) & 1u;
        const uint32_t condition = primary == 0x11u ? fcc : (cc >> (rt >> 2)) & 1u;
        out->target = pc + 4u + (sign_extend_16(opcode) << 2);
        out->taken = tf != 0u ? condition : !condition;
        out->likely = ((opcode >> 17) & 1u) != 0u;
        return SR_CTL_TRANSFER;
    }

    return SR_CTL_REJECT;
}

/* A load of $sp that keeps it within the stack the run's frame allocated, between where $sp
 * was and `frame_sp`, where the frame was entered, frees only that frame's own space, as an
 * alloca free does. Any other load of $sp moves to another frame: a longjmp or a context
 * switch (#1935). `frame_sp` is a linked call's entry $sp or a TAIL step's own (NULL: the run
 * has no frame of its own, and every load leaves). Generated code makes the same check
 * against the body's entry $sp (_sp_load_check in tools/codegen.py). An adjustment by a register
 * leaves only at or above `frame_sp`, and a subtraction (`adds` 0) only when it moved $sp up:
 * an alloca of no bytes at the entry $sp stays. Generated code checks a subtraction only when
 * its frame walk knows the register, so for any other one the tiers can differ. */
static int sp_load_leaves_frame(int loads, int adjusts, int adds, uint32_t before, uint32_t after,
                                const uint32_t *frame_sp) {
    if (adjusts) return frame_sp == NULL || (after >= *frame_sp && (adds || after > before));
    if (!loads) return 0;
    return frame_sp == NULL || after < before || after >= *frame_sp;
}

/* The words a run holds in registers that it loaded from memory, or copies of them, each with
 * the value it had. Any write to the register ends it, whatever the value written (an
 * `addiu a1, sp, -0x40` after `lw a1` is an alloca's arithmetic even when it computes the word
 * the load gave), and so does a call for every register the callee need not preserve: the same
 * rule as generated code's walk (_frame_step and the call branch in tools/codegen.py). A move of
 * one into $sp (`lw a1, 0(t9); move sp, a1`) is a load of $sp in two steps, as a stack-swapping
 * switch makes it; generated code counts it the same way (_moves_into_sp in tools/codegen.py).
 * A copy of $sp taken while the run is on another stack counts as a loaded word too: moved back
 * into $sp once the run is in its own frame again, it leaves that frame again (#5961). */
typedef struct SrLoadedWords {
    uint32_t mask;          /* bit r: GPR r holds a loaded word */
    uint32_t value[32];
} SrLoadedWords;

/* The GPRs `opcode` writes, as a mask, read as generated code's walk reads them
 * (_gpr_writes in tools/analyze.py, and _frame_step's answer for an encoding it does not
 * classify): mfv and mfvc write rt, the other VFPU encodings no GPR, and any other encoding the
 * decoder leaves out, or a transfer stepped as a delay slot, every GPR. */
static uint32_t gpr_writes_mask(uint32_t opcode) {
    const uint32_t op = opcode >> 26, fn = opcode & 0x3Fu;
    const uint32_t rs = (opcode >> 21) & 31u, rt = (opcode >> 16) & 31u, rd = (opcode >> 11) & 31u;
    const uint32_t every = 0xFFFFFFFFu;
    if (op == 0x01u) {   /* tgei, tgeiu, tlti, tltiu, teqi, tnei trap; the rest are transfers */
        return rt == 0x08u || rt == 0x09u || rt == 0x0Au || rt == 0x0Bu || rt == 0x0Cu ||
               rt == 0x0Eu ? 0u : every;
    }
    if (op == 0x00u) {
        if (fn == 0x08u || fn == 0x09u) return every;   /* jr, jalr */
        if (fn == 0x0Cu || fn == 0x0Du || fn == 0x0Fu || fn == 0x11u || fn == 0x13u ||
            (fn >= 0x18u && fn <= 0x1Fu))
            return 0u;   /* syscall, break, sync, mthi, mtlo, mult, div, madd, msub */
        return 1u << rd;
    }
    if ((op >= 0x02u && op <= 0x07u) || (op >= 0x14u && op <= 0x17u)) return every;
    if ((op >= 0x08u && op <= 0x0Fu) || (op >= 0x20u && op <= 0x26u) || op == 0x30u || op == 0x38u)
        return 1u << rt;   /* ALU immediates, loads, ll, sc */
    if ((op >= 0x28u && op <= 0x2Fu) || op == 0x31u || op == 0x32u || op == 0x35u ||
        op == 0x36u || op == 0x39u || op == 0x3Au || op == 0x3Du || op == 0x3Eu)
        return 0u;   /* stores, cache, FPU and VFPU loads and stores */
    if (op == 0x11u) {
        if (rs == 0x08u) return every;   /* bc1 */
        return rs == 0x00u || rs == 0x02u ? 1u << rt : 0u;   /* mfc1, cfc1 */
    }
    if (op == 0x1Fu && (fn == 0x00u || fn == 0x04u)) return 1u << rt;   /* ext, ins */
    if (op == 0x1Fu && fn == 0x20u) return 1u << rd;   /* seb, seh, wsbh, bitrev */
    if (op == 0x12u) return 1u << rt;
    if (op == 0x18u || op == 0x19u || op == 0x1Bu || op == 0x34u || op == 0x36u || op == 0x37u ||
        op == 0x3Cu || op == 0x3Fu)
        return 0u;
    return every;
}

/* The registers a callee may leave changed: all but s0..s7, $sp and $fp (_CALL_SAVED_GPRS in
 * tools/codegen.py). */
#define SR_LOADED_CALL_CLOBBERED (~((0xFFu << 16) | (1u << 29) | (1u << 30)))

/* Whether `opcode`, executed with `words` as they were before it, loads $sp: `lw sp`, or a
 * move into $sp of a loaded word (the two-step load). */
static int loads_sp(uint32_t opcode, const SrLoadedWords *words) {
    if ((opcode >> 26) == 0x23u && ((opcode >> 16) & 31u) == 29u) return 1;
    uint32_t dest = 0u;
    const uint32_t source = sr_copy_source(opcode, &dest);
    return dest == 29u && source != 0u && source != 29u && (words->mask >> source & 1u) != 0u;
}

/* Whether `opcode`, about to run, copies a loaded word: a register `words` marks, or $sp itself
 * while the run may be on another stack that it left its frame for (`loaded_sp`, note_sp_load). */
static int copies_loaded_word(const CpuState *s, uint32_t opcode, const SrLoadedWords *words,
                              const uint32_t *frame_sp, int loaded_sp, uint32_t release_sp) {
    uint32_t dest = 0u;
    const uint32_t source = sr_copy_source(opcode, &dest);
    if (source == 29u)
        return loaded_sp && frame_sp != NULL && sr_sp_may_be_away(*frame_sp, s->r[29], release_sp);
    return source != 0u && (words->mask >> source & 1u) != 0u;
}

/* After `opcode` ran: drop each loaded word whose register it wrote, then add the word a `lw`
 * loaded and a copy of a loaded word. `source_was_loaded` is copies_loaded_word() of the
 * instruction, taken before it ran. A register that holds another value than its word is dropped too:
 * only a write the decoder above did not name could change it, and that is no loaded word. */
static void note_loaded_words(SrLoadedWords *words, const CpuState *s, uint32_t opcode,
                              int source_was_loaded) {
    const uint32_t written = gpr_writes_mask(opcode);
    for (uint32_t r = 1u; r < 32u && words->mask >> r != 0u; r++) {
        if ((words->mask >> r & 1u) != 0u &&
            ((written >> r & 1u) != 0u || s->r[r] != words->value[r]))
            words->mask &= ~(1u << r);
    }
    uint32_t dest = 0u;
    const uint32_t source = sr_copy_source(opcode, &dest);
    if ((opcode >> 26) == 0x23u) {
        dest = (opcode >> 16) & 31u;
    } else if (source == 0u || !source_was_loaded) {
        return;
    }
    if (dest == 0u || dest == 29u) return;
    words->mask |= 1u << dest;
    words->value[dest] = s->r[dest];
}

typedef enum {
    SR_SP_WRITE_NONE,
    SR_SP_WRITE_REPLACE,
    SR_SP_WRITE_ADJUST,
} SrRegisterSpWrite;

/* The register forms of ADD, ADDU, SUB and SUBU can replace $sp or adjust it.
 * Adding to $sp, in either order, and subtracting from it keep the frame on
 * downward moves and partial frees. A replacement follows the load rule. */
static SrRegisterSpWrite register_sp_write(uint32_t opcode) {
    const unsigned op = opcode >> 26;
    const unsigned rs = (opcode >> 21) & 31u;
    const unsigned rt = (opcode >> 16) & 31u;
    const unsigned rd = (opcode >> 11) & 31u;
    const unsigned fn = opcode & 63u;
    if (op != 0u || fn < 0x20u || fn > 0x23u || rd != 29u || !rs || !rt)
        return SR_SP_WRITE_NONE;
    if (rs == 29u || (fn <= 0x21u && rt == 29u)) return SR_SP_WRITE_ADJUST;
    return SR_SP_WRITE_REPLACE;
}

/* Whether `opcode`, which ran, set $sp from memory or from other registers rather than moving it
 * by an amount: the writes that can bring a run back to a stack it left. `write` is its
 * register_sp_write(), and `*from` the word it set $sp from, before the distance that an `addiu`
 * or a sum adds. */
static int sets_sp(const CpuState *s, uint32_t opcode, SrRegisterSpWrite write, uint32_t *from) {
    const uint32_t rs = (opcode >> 21) & 31u, rt = (opcode >> 16) & 31u;
    if (write == SR_SP_WRITE_REPLACE) {
        *from = sr_sp_sum_from(s->r[29], s->r[rs], s->r[rt]);
        return 1;
    }
    uint32_t dest = 0u;
    const uint32_t source = sr_copy_source(opcode, &dest);
    const int moves = dest == 29u && source != 0u && source != 29u;
    *from = s->r[moves ? source : 29u];
    return moves || ((opcode >> 26) == 0x23u && rt == 29u);
}

/* What `opcode`, which ran, makes of the run's frame. `loads` is the result of loads_sp()
 * before it ran, and `left_sp` where $sp was when the run left its frame, 0 while it is in it.
 * Away from its frame a write that sets $sp may bring the run back (sr_sp_set_away in recomp.h,
 * generated code's rule too). In it, downward loads and register replacements release every
 * frame, and at or above the entry $sp they release the restores at or below the new $sp. A move
 * above the entry $sp from a register the run did not load is an ordinary adjustment and
 * releases nothing, but the run is away until it comes back. */
static void note_sp_load(const CpuState *s, uint32_t opcode, int loads, uint32_t before,
                         const uint32_t *frame_sp, int *loaded_sp, uint32_t *release_sp,
                         uint32_t *left_sp, int tracked, int *set_sp) {
    /* Any other instruction leaves $sp alone, or moves it by a constant or to align it. loads_sp() and
     * sets_sp() name only writes that sr_replaces_sp() counts. */
    const SrRegisterSpWrite write = register_sp_write(opcode);
    const int replaced = sr_replaces_sp(opcode);
    if (!replaced && write == SR_SP_WRITE_NONE) return;
    const uint32_t after = s->r[29];
    const int replaces = loads || write == SR_SP_WRITE_REPLACE;
    uint32_t from = 0u;
    const int sets = sets_sp(s, opcode, write, &from) && frame_sp;
    if (replaced) *set_sp = 1;
    if (tracked && frame_sp && replaced) sr_note_stack_set(s, before);
    if (sets) {
        uint32_t verdict = SR_TAIL_OWES;
        if (*loaded_sp) verdict = SR_TAIL_RELEASES;
        const int away = sr_sp_set_away(*frame_sp, before, from, after, replaces, left_sp, &verdict, release_sp);
        *loaded_sp = verdict == SR_TAIL_RELEASES;
        if (away) return;
    }
    /* `addiu $sp, reg, -n` from a register that points into the frame, or above it, moves down on
     * the run's own stack, whatever the register holds (generated code: _leaves_frame). A sum of
     * two other registers keeps the verdict of a load. */
    if (sets && write != SR_SP_WRITE_REPLACE && (from >= before || from >= *frame_sp) &&
        after < before && after < *frame_sp) return;
    const int adds = (opcode & 2u) == 0u;   /* ADD and ADDU, not SUB and SUBU */
    if (!sp_load_leaves_frame(replaces, write == SR_SP_WRITE_ADJUST, adds, before, after, frame_sp)) {
        if (sets && after > *frame_sp) *left_sp = before;
        return;
    }
    if (*left_sp == 0u) *left_sp = before;
    const uint32_t bound = frame_sp == NULL || after < *frame_sp ? SR_TAIL_RELEASES_ALL : after;
    if (!*loaded_sp || bound > *release_sp) *release_sp = bound;
    *loaded_sp = 1;
}

/* A TAIL step that loaded $sp out of its frame returns as a native body's guest exit does
 * (sr_tail_note_exit): the drain's earlier restores at or below its release's bound are void
 * (#1935). That holds for a return past its call too, which is how one from a stack above
 * reads (interp_returns_past_its_call, #5992). */
static void note_step_return(int tail_step, int loaded_sp, uint32_t release_sp) {
#if defined(SR_STACK_CENSUS_ENABLED)
    (void)tail_step; (void)loaded_sp; (void)release_sp;
#else
    if (tail_step && loaded_sp) sr_tail_note_exit(SR_TAIL_RELEASES, release_sp);
#endif
}

/* A `jr $ra` that returns past the call this run is part of (#2016): to the resume PC of an
 * enclosing live native linked call, with $sp back at or above that call's entry $sp, so the
 * callee of that call has released its frame. A longjmp into a native frame ends this way:
 * the interpreter runs the rest of that frame, then returns from it to its caller, a call
 * the interpreter's own boundary does not name. So does one out of a callback or an interrupt
 * handler, into the code it interrupted, by a run that left its frame (`left_frame`): a throw or
 * a longjmp, whose target no resume PC names (#4301). Any other target is ordinary guest control
 * flow, which the interpreter follows: a callee that points $ra at a trampoline, or the
 * return of a call the interpreter ran inline. */
static int interp_returns_past_its_call(CpuState *s, const SrGuestInterpCallBoundary *boundary,
                                        uint32_t target, uint32_t sp, int left_frame, int set_sp) {
    if (boundary != NULL && target == boundary->resume_pc) return 0;
    return sr_aot_return_boundary_encloses_resume(s, target, sp) ||
           ((left_frame || set_sp) && sr_aot_return_boundary_in_interrupted_code(
                              s, boundary != NULL ? boundary->entry_sp : UINT32_MAX, sp, left_frame));
}

/* SR_DISPLOG, read once: the interpreter is entered on every interpreted dispatch, so it
 * does not scan the environment each time (recomp.c caches the same switch). */
static int guest_interp_displog(void) {
    static int s_displog = -1;
    if (s_displog < 0) s_displog = getenv("SR_DISPLOG") != NULL ? 1 : 0;
    return s_displog;
}

/* Keep inline return addresses for module unload, separate from native
 * continuations. Nested runs share storage but cannot retire a caller's links. */
/* Each interpreter run indexes its own links by PC. Positions are one based
 * so the index survives realloc and an empty bucket is zero. */
#define INLINE_BUCKET(pc) (((pc) >> 2) & 31u)
static void inline_call(uint32_t pc, uint32_t sp, size_t *heads) {
    SrInlineCalls *calls = &sr_inline_calls;
    if (calls->count == calls->capacity) {
        size_t capacity = calls->capacity ? calls->capacity * 2u : 16u;
        void *links = capacity > calls->capacity && capacity <= SIZE_MAX / sizeof(*calls->links)
            ? realloc(calls->links, capacity * sizeof(*calls->links)) : NULL;
        if (!links) sr_tail_fatal("inline-return-tracking-unavailable", pc);
        calls->links = links;
        calls->capacity = capacity;
    }
    calls->links[calls->count].pc = pc;
    calls->links[calls->count].sp = sp;
    calls->links[calls->count].previous = heads[INLINE_BUCKET(pc)];
    heads[INLINE_BUCKET(pc)] = ++calls->count;
}

/* Execution is at `pc` by a jump or by running on. An inline call of this run that returns to `pc`
 * on this $sp has ended, and so have those made under it. A computed jump also ends one whose
 * callee came back on another stack. So does any other jump to the newest call's link that had
 * that call's $sp until its delay slot changed it (`slot_sp`): an older call at another depth is
 * no evidence of a return. */
static int end_inline_call(uint32_t pc, uint32_t sp, size_t *heads, int computed, const uint32_t *slot_sp) {
    SrInlineCalls *calls = &sr_inline_calls;
    size_t ends = 0u;
    for (size_t i = heads[INLINE_BUCKET(pc)]; i; i = calls->links[i - 1u].previous) {
        if (calls->links[i - 1u].pc != pc) continue;
        if (calls->links[i - 1u].sp == sp) {
            ends = i;
            break;
        }
        if (!ends && (computed || (slot_sp && i == calls->count && calls->links[i - 1u].sp == *slot_sp))) ends = i;
    }
    if (!ends) return 0;
    const int matched = calls->links[ends - 1u].sp == sp;
    while (calls->count >= ends) {
        const size_t i = --calls->count;
        heads[INLINE_BUCKET(calls->links[i].pc)] = calls->links[i].previous;
    }
    return matched;
}

static SrGuestInterpResult interp_loop(
    CpuState *s,
    uint32_t entry,
    const SrGuestInterpCallBoundary *boundary,
    int tail_step,
    SrGuestInterpFault *fault) {
    uint32_t pc = entry;
    size_t heads[32] = {0};
    int arrived_by_jump = 0;
    unsigned long long instruction_count = 0u;
    uint32_t previous = 0u, old_fcc = 0u, old_cc = 0u;
    unsigned mtvc_age = 0u;
    const int log_dispatch = guest_interp_displog();
    /* Whether this run has loaded $sp out of the stack its frame allocated (#1935), and has not
     * come back to it. */
    int loaded_sp = 0, set_sp = 0;
    uint32_t release_sp = 0u;
    uint32_t left_sp = 0u;   /* where $sp was when it left, 0 in its frame (note_sp_load) */
    SrLoadedWords loaded_words;
    loaded_words.mask = 0u;
    /* A TAIL step's frame is the $sp it was entered at, as a native body's _sp_entry is. */
    const uint32_t tail_entry_sp = s->r[29];
    const uint32_t *frame_sp = boundary != NULL ? &boundary->entry_sp
                               : tail_step ? &tail_entry_sp : NULL;
    const int tracked = boundary ? boundary->site_boundary : tail_step;
    /* Whether `pc` was reached by a computed transfer (jr/jalr), not a static one or by
     * running on: a TAIL step's record keeps the target's body only for the latter. */
    int reached_by_computed = 0;
    /* Whether `pc` was reached by a `jr $ra`, and how many linked calls this run made inline at
     * the call site whose return its boundary waits for (see the check at the loop's top). */
    int reached_by_return = 0;
    uint32_t inline_site_calls = 0u;
    set_fault(fault, entry, 0u, entry, 0);
    /* Establish the COP0 delay-slot contract (spec 3.5): straight-line code
     * runs with in_delay_slot clear; the branch path below sets it around
     * the slot. Seeded states already hold zero, so this is a no-op there. */
    s->in_delay_slot = 0u;

    if (boundary && (boundary->resume_pc & 3u) != 0u) {
        set_fault(fault, boundary->resume_pc, 0u, boundary->resume_pc, 0);
        return SR_GUEST_INTERP_MISALIGNED_PC;
    }

    if (log_dispatch) {
        fprintf(stderr,
                "GUEST_INTERP_ENTER entry=0x%08" PRIx32 " caller_pc=0x%08" PRIx32 " ra=0x%08" PRIx32 "\n",
                entry, s->pc, s->r[31]);
    }

    for (;;) {
        /* A CALL boundary names the resume PC and the call's entry $sp, and a transfer to
         * that PC is the call's return under generated code's two rules: a `jr $ra` at any
         * $sp, because a callee may switch stacks (sr_aot_return_boundary_end), and anything
         * else at exactly the entry $sp (sr_aot_return_boundary_capture_tail_return). The live
         * $ra decides nothing: the target is compared with the PC the call site named. When
         * this run reached that same call site and made its call inline, a `jr $ra` on another
         * $sp is the inner call's return first.
         * Check it before AOT lookup/fetch so a continuation that is
         * itself registered is handed back to the still-live native caller rather
         * than entered a second time. The instruction count guard keeps a malformed
         * self-call from returning before its callee executes any instruction. */
        const int at_resume_pc = boundary && instruction_count != 0u && pc == boundary->resume_pc;
        const int at_entry_sp = at_resume_pc && s->r[29] == boundary->entry_sp;
        const int inner_return = at_resume_pc && !at_entry_sp && reached_by_return && inline_site_calls != 0u;
        if (inner_return) inline_site_calls--;
        if (at_entry_sp || (at_resume_pc && reached_by_return && !inner_return)) {
            s->pc = pc;
            if (log_dispatch) {
                fprintf(stderr,
                        "GUEST_INTERP_CALL_RETURN pc=0x%08" PRIx32 " instructions=%llu\n",
                        pc, instruction_count);
            }
            return SR_GUEST_INTERP_CALL_RETURN;
        }
        /* Without a boundary of its own (a TAIL step out of a native body), a transfer to the
         * resume PC of the innermost live native linked call is that call's return, the host
         * entry's SR_HOST_RETURN_PC included (#1375): the native caller runs the continuation. */
        if (!boundary && instruction_count != 0u &&
            sr_aot_return_boundary_capture_resume(s, pc)) {
            s->pc = pc;
            note_step_return(tail_step, loaded_sp, release_sp);
            if (log_dispatch) {
                fprintf(stderr,
                        "GUEST_INTERP_NATIVE_RETURN pc=0x%08" PRIx32 " instructions=%llu\n",
                        pc, instruction_count);
            }
            return SR_GUEST_INTERP_CALL_RETURN;
        }

        if ((pc & 3u) != 0u) {
            set_fault(fault, pc, 0u, pc, 0);
            return SR_GUEST_INTERP_MISALIGNED_PC;
        }
        if (!arrived_by_jump && heads[INLINE_BUCKET(pc)])
            end_inline_call(pc, s->r[29], heads, 0, NULL);
        arrived_by_jump = 0;

        /* Safe-point poll (spec 3.5): before each instruction, never between
         * a branch and its delay slot (the slot below runs without polling).
         * The poll takes a deliverable interrupt here (cpu_lle.c, issue #325:
         * only with the LLE CPU on and an INTC configured), so this site is
         * where host-side controller changes reach interpreted code; the flow
         * it sets enters the interrupt vector. Do not remove or reorder it. */
        if (sr_cpu_poll(s, pc) < 0) {
            return map_flow_result(s, -1, fault, pc, 0u);
        }

        /* Tier selection precedes byte fetching. sr_lookup() requires complete
         * executable ownership, so a registered native body may be entered even
         * when no arena bytes back the PC: the translation itself embodies those
         * instructions (build-time-translated modules). Only the interpreted tier
         * below needs readable bytes.
         *
         * TD-27 stale redirect (see src/rt/stale_code.h "Dispatch hook"): a
         * block the guest has overwritten since translation keeps interpreting
         * instead of handing its stale pc back to dispatch, which would
         * redirect here again and recurse. Gate off, the query is one
         * cached-flag branch returning 0, so this stays exactly on the
         * current path. */
        if (sr_lookup(pc) && !sr_stale_block_is_stale(pc)) {
            s->pc = pc;
            if (log_dispatch) {
                fprintf(stderr,
                        "GUEST_INTERP_AOT_HANDOFF pc=0x%08" PRIx32 " instructions=%llu\n",
                        pc, instruction_count);
            }
            if (boundary == NULL && tail_step) {
                /* A TAIL step out of a drain (dispatch_tail_step) leaves as a native body
                 * entered there does (emit_tail_transfer in tools/codegen.py): it records the
                 * transfer for the drain, with the entry $sp it owes once the chain completes
                 * while every $sp load it ran stayed in its frame, or else the release of the
                 * restores recorded before it at or below its bound (note_sp_load). The drain
                 * keeps the first restore of the chain since the last release that voided one,
                 * so an owed restore matters only when no earlier body owes one: a head that
                 * switched stacks or longjmped (#1935). As in generated code, a
                 * static transfer or a fall-through keeps its target's body, so the target
                 * runs in this drain; a computed one is dispatched by address, a step of its
                 * own. Under the stack census a native body records no restore, and its
                 * wrapper restores instead. */
                RecompFn const next_fn = reached_by_computed ? NULL : sr_lookup(pc);
#if defined(SR_STACK_CENSUS_ENABLED)
                sr_tail_record(s, pc, next_fn, 0u, 0u);
#else
                sr_tail_record(s, pc, next_fn, loaded_sp ? release_sp : tail_entry_sp,
                               loaded_sp ? SR_TAIL_RELEASES : SR_TAIL_OWES);
#endif
                return SR_GUEST_INTERP_AOT_HANDOFF;
            }
            if (boundary == NULL) {
                /* A COSIM guest-lane refusal under it returns here with the fatal flow
                 * pending (#2196), which this run's caller reports to the lane. */
                dispatch(s, pc);
                return SR_GUEST_INTERP_AOT_HANDOFF;
            }
            /* A called body that hands its live frame on by a TAIL owes its caller the $sp
             * it was called with once the chain completes, as a native body records it
             * (sr_tail_record); the native body it hands to was entered at a lowered $sp and
             * owes nobody. One that loaded $sp out of that stack (sp_load_leaves_frame), a
             * longjmp or a context switch, leaves it to the guest, and so does a chain whose
             * return went elsewhere, a longjmp in native code, or that loaded $sp out of the
             * frame the restore gives back (a release whose bound reaches entry_sp), as a later
             * native body's release voids a native caller's record (#1935). */
            const int owes = boundary->owes_entry_sp && !loaded_sp &&
                             s->r[29] != boundary->entry_sp;
            const uint32_t entry_sp = owes ? boundary->entry_sp : 0u;
            sr_tail_transfer.released = 0u;
            if (tracked) sr_note_stack_handoff(s, owes);
            const int returned_elsewhere = dispatch_call_continue(s, pc, boundary);
            const int released = sr_tail_transfer.released != 0u &&
                                  sr_tail_transfer.release_sp >= entry_sp;
            sr_tail_transfer.released = 0u;
            if (owes && !returned_elsewhere && !released) s->r[29] = entry_sp;
            return SR_GUEST_INTERP_AOT_HANDOFF;
        }

        uint32_t opcode = 0u;
        SrGuestInterpResult fetch_result = fetch_instruction(pc, &opcode, fault);
        if (fetch_result < 0) {
            return fetch_result;
        }

        SrGuestInterpTransfer transfer;
        /* pspautotests fpu_branch_hazard and vbranch_hazard. A compare is
         * immediately visible to cfc1 and bv, but not to bc1 and mfvc. */
        const int after_vcmp = (previous & 0xff800000u) == 0x6c000000u;
        const uint32_t fcc = (previous & 0xffe00030u) == 0x46000030u ? old_fcc : s->fpcond;
        if (mtvc_age > 3u && opcode >> 21 == 0x248u) {
            set_fault(fault, pc, opcode, pc, 1);
            return SR_GUEST_INTERP_UNSUPPORTED;
        }
        const SrGuestInterpCtl control = classify_control(
            s, fcc, mtvc_age ? old_cc : s->vfpuCtrl[3], pc, opcode, &transfer);
        const uint32_t visible_cc = after_vcmp ? old_cc : s->vfpuCtrl[3];
        old_fcc = s->fpcond;
        if ((opcode & 0xff800000u) == 0x6c000000u || (opcode & 0xffe0ffffu) == OP_MTVC_CC) {
            old_cc = s->vfpuCtrl[3];
            mtvc_age = (opcode >> 26 == 0x12u && !after_vcmp) ? 1u : 0u;
        } else if (mtvc_age) {
            mtvc_age = mtvc_age == 6u || control == SR_CTL_TRANSFER ? 0u : mtvc_age + 1u;
        }
        previous = opcode;
        if (control == SR_CTL_REJECT) {
            set_fault(fault, pc, opcode, pc, 1);
            return SR_GUEST_INTERP_UNSUPPORTED;
        }

        if (control == SR_CTL_EXCEPTION || control == SR_CTL_ERET) {
            /* Traps and eret have no delay slot: transfer at once. The
             * helpers own EPC/Cause/flow updates; the loop only maps the
             * resulting flow to a result (spec 3.5). */
            int rc;
            sr_begin(s, pc, opcode);
            if (control == SR_CTL_EXCEPTION) {
                rc = sr_cpu_raise_exception(
                    s, transfer.exc_code, pc, pc, 0u, 0u, 0u);
            } else {
                rc = sr_cpu_eret(s, pc);
            }
            if (rc == 0) {
                /* Helpers always transfer; a zero return would mean the
                 * instruction completed inline, which traps never do. */
                set_fault(fault, pc, opcode, pc, 1);
                return SR_GUEST_INTERP_UNSUPPORTED;
            }
            sr_end(s, 0u, 0);
            return map_flow_result(s, rc, fault, pc, opcode);
        }

        if (control == SR_CTL_TRANSFER) {
            /* The branch owns its delay slot: the AOT tier is NOT reconsulted at
             * pc+4, and a handoff is permitted only once the slot has completed.
             * A control transfer inside the slot is rejected by the executor
             * before any effect is applied. No decoded form has a misaligned target
             * (classify_control clears bits 1:0 of a jr/jalr one); this stays the
             * floor's check on that. */
            if (transfer.taken && (transfer.target & 3u) != 0u) {
                set_fault(fault, pc, opcode, transfer.target, 1);
                return SR_GUEST_INTERP_MISALIGNED_PC;
            }
            /* A code pointer of 0 is null (#1375). A static j/jal or branch to offset 0
             * of a zero-based image is an ordinary transfer and is not refused here. */
            if (transfer.taken && transfer.computed && transfer.target == 0u) {
                set_fault(fault, pc, opcode, 0u, 1);
                return SR_GUEST_INTERP_NULL_CODE_POINTER;
            }
            if (pc > UINT32_MAX - 8u) {
                set_fault(fault, pc, opcode, pc, 1);
                return SR_GUEST_INTERP_FETCH_BOUNDARY;
            }

            if (!transfer.computed && transfer.link_register == 31 && transfer.target == pc + 8u)
                sr_note_pc_read(s, pc + 8u);
            if (transfer.likely && !transfer.taken) {
                /* A not-taken branch-likely nullifies pc+4 completely: do not
                 * fetch it, trace it, or apply any store/register/FPU effect. */
                sr_begin(s, pc, opcode);
                if (transfer.link_register == 31) {
                    write_gpr(s, 31u, pc + 8u);
                    loaded_words.mask &= ~(1u << 31);
                }
                sr_end(s, 0u, 0);
                instruction_count++;
                if (sr_perf_enabled) sr_perf_interp_instruction();
                sr_exec_interp_instructions++;
                pc += 8u;
                reached_by_computed = 0;
                reached_by_return = 0;
                s->pc = pc;
                continue;
            }

            uint32_t delay_opcode = 0u;
            SrGuestInterpResult delay_fetch =
                fetch_instruction(pc + 4u, &delay_opcode, fault);
            if (delay_fetch < 0) {
                return delay_fetch;
            }

            /* Emission order matches the generated code exactly -- the branch
             * reports (with its link write) before its delay slot -- so the two
             * lanes produce byte-comparable instruction traces. */
            sr_begin(s, pc, opcode);
            if (transfer.link_register >= 0) {
                const uint32_t link_reg = (uint32_t)transfer.link_register;
                write_gpr(s, link_reg, pc + 8u);
                loaded_words.mask &= ~(1u << link_reg);
                s->r[0] = 0u;
            }
            sr_end(s, 0u, 0);

            uint32_t delay_store_address = 0u;
            int delay_store_size = 0;
            sr_begin(s, pc + 4u, delay_opcode);
            /* Delay context for COP0/trap faults: EPC names this branch on a
             * slot fault (spec 3.3). Both fields are restored once the slot
             * completes or unwinds: they are a calling convention into the
             * fault helpers, not lane state the AOT side maintains. */
            uint32_t saved_next_pc = s->next_pc;
            s->in_delay_slot = 1u;
            s->next_pc = pc;
            const uint32_t delay_sp = s->r[29];
            const int delay_loads_sp = loads_sp(delay_opcode, &loaded_words);
            const int delay_source_loaded =
                copies_loaded_word(s, delay_opcode, &loaded_words, frame_sp, loaded_sp, release_sp);
            SrGuestInterpResult delay_result = execute_noncontrol(
                s, s->vfpuCtrl[3], pc + 4u, delay_opcode, &delay_store_address, &delay_store_size, fault);
            note_sp_load(s, delay_opcode, delay_loads_sp, delay_sp, frame_sp,
                         &loaded_sp, &release_sp, &left_sp, tracked, &set_sp);
            note_loaded_words(&loaded_words, s, delay_opcode, delay_source_loaded);
            s->in_delay_slot = 0u;
            s->next_pc = saved_next_pc;
            if (delay_result != SR_GUEST_INTERP_AOT_HANDOFF) {
                if (delay_result == SR_GUEST_INTERP_EXCEPTION ||
                    delay_result == SR_GUEST_INTERP_ERET) {
                    sr_end(s, delay_store_address, delay_store_size);
                }
                return delay_result;
            }
            sr_end(s, delay_store_address, delay_store_size);

            instruction_count += 2u;
            if (sr_perf_enabled) sr_perf_interp_instruction();
            if (sr_perf_enabled) sr_perf_interp_instruction();
            sr_exec_interp_instructions += 2u;
            /* A linked transfer into a registered native body is a CALL, exactly as
             * generated code treats `jal`/`jalr`: the callee runs as a nested native
             * frame and this interpreted caller resumes at its link address. Handing
             * off through the loop-top AOT check below would return AOT_HANDOFF once
             * the callee returned and silently drop the rest of the interpreted
             * caller. An unlinked transfer keeps the TAIL handoff. So does a JAL or
             * linking REGIMM branch to its own link address. It just reads the PC, here as
             * in generated code. A native return to that link must still be checked (#6332). */
            const int link_pc_read = !transfer.computed && transfer.target == pc + 8u;
            const int linked_call = transfer.taken && transfer.link_register >= 0 && !link_pc_read;
            if (linked_call && sr_lookup(transfer.target) &&
                !sr_stale_block_is_stale(transfer.target)) {
                const uint32_t resume_pc = pc + 8u;
                s->pc = transfer.target;
                if (log_dispatch) {
                    fprintf(stderr,
                            "GUEST_INTERP_AOT_CALL target=0x%08" PRIx32
                            " resume=0x%08" PRIx32 "\n",
                            transfer.target, resume_pc);
                }
                /* As for a `jr $ra` past this run (below): under a TAIL step, or under a call
                 * a checked generated site began, the invoker honours an unwind, so the call
                 * is checked and a callee that returns past this run ends it. */
                const int called = dispatch_call_interp(
                    s, transfer.target, resume_pc, boundary == NULL || boundary->site_boundary);
                if (called == 2) {
                    if (log_dispatch) {
                        fprintf(stderr,
                                "GUEST_INTERP_CALL_RETURNED_PAST target=0x%08" PRIx32
                                " resume=0x%08" PRIx32 "\n", transfer.target, resume_pc);
                    }
                    return SR_GUEST_INTERP_CALL_RETURN;
                }
                if (called) {
                    /* The COSIM guest lane refused an import under the call: none of this
                     * caller's continuation runs, and the fatal flow goes to the lane's
                     * entry (#2196). */
                    return map_flow_result(s, -1, fault, pc, opcode);
                }
                /* The callee may have written every register it need not preserve, so none
                 * of them holds a loaded word any more, as after a call in generated code. */
                loaded_words.mask &= ~SR_LOADED_CALL_CLOBBERED;
                pc = resume_pc;
                reached_by_computed = 0;
                reached_by_return = 0;
                s->pc = pc;
                continue;
            }
            int inline_return = 0;
            arrived_by_jump = transfer.taken;
            if (linked_call) {
                inline_call(pc + 8u, s->r[29], heads);
            } else if (transfer.taken) {
                inline_return = end_inline_call(transfer.target, s->r[29], heads, transfer.computed, &delay_sp);
            }
            if (linked_call && sr_interp_linked_call) sr_interp_linked_call(s);
            /* `jr $ra` past this run's call (#2016). Running on from the target would run the
             * continuation of a native caller that is still on the host stack and will run it
             * again, and a return the interpreter cannot hand back loops. Under a TAIL step, or
             * under a call a checked generated site began, the return is captured on that
             * native linked call, whose end check resolves it as it resolves a native `jr $ra`:
             * it unwinds the frames in between, or stops by name at a call whose caller runs
             * its own continuation. Under any other call boundary that caller is this run's
             * own, so it is the named mismatch stop a native callee of that call gets. */
            if ((opcode >> 21) == 31u && (opcode & 0x3fu) == 0x08u &&
                interp_returns_past_its_call(s, boundary, transfer.target, s->r[29], loaded_sp, set_sp && !inline_return)) {
                if (log_dispatch) {
                    fprintf(stderr,
                            "GUEST_INTERP_RETURN_ELSEWHERE pc=0x%08" PRIx32 " target=0x%08" PRIx32
                            " sp=0x%08" PRIx32 "\n",
                            pc, transfer.target, s->r[29]);
                }
                /* A checked generated site (dispatch_call_checked) began this call's own
                 * boundary, whose caller honours its end check as at a direct call: the return
                 * is captured there, and the site's end resolves it as a native callee's. */
                const int captures = boundary == NULL || boundary->site_boundary;
                if (captures && sr_aot_return_boundary_capture_return(
                        s, transfer.target, boundary != NULL ? &boundary->resume_pc : NULL)) {
                    s->pc = transfer.target;
                    note_step_return(tail_step, loaded_sp, release_sp);
                    return SR_GUEST_INTERP_CALL_RETURN;
                }
                set_fault(fault, pc, opcode, transfer.target, 1);
                return SR_GUEST_INTERP_RETURN_TARGET_MISMATCH;
            }
            if (boundary && linked_call && transfer.link_register == 31 &&
                pc + 8u == boundary->resume_pc) inline_site_calls++;
            /* A taken backward transfer is a yield point, as a loop edge of generated code is
             * (#5640): every loop that stays in this run takes one, so none can hold the CPU
             * from the other threads, the interrupts and the window. It comes after the delay
             * slot, where nothing of the transfer is left to do, and the loop top then checks
             * ownership, staleness and the poll afresh: another thread may have run. */
            const int backward = transfer.taken && transfer.target <= pc;
            pc = transfer.taken ? transfer.target : pc + 8u;
            reached_by_computed = transfer.taken && transfer.computed;
            reached_by_return = (opcode >> 21) == 31u && (opcode & 0x3fu) == 0x08u;   /* jr $ra */
            s->pc = pc;
            if (backward) SR_YIELD_UNPROFILED(s, pc);
            continue;
        }

        uint32_t store_address = 0u;
        int store_size = 0;
        sr_begin(s, pc, opcode);
        const uint32_t sp_before = s->r[29];
        const int step_loads_sp = loads_sp(opcode, &loaded_words);
        const int step_source_loaded =
            copies_loaded_word(s, opcode, &loaded_words, frame_sp, loaded_sp, release_sp);
        SrGuestInterpResult result = execute_noncontrol(
            s, visible_cc, pc, opcode, &store_address, &store_size, fault);
        note_sp_load(s, opcode, step_loads_sp, sp_before, frame_sp,
                     &loaded_sp, &release_sp, &left_sp, tracked, &set_sp);
        note_loaded_words(&loaded_words, s, opcode, step_source_loaded);
        if (result != SR_GUEST_INTERP_AOT_HANDOFF) {
            if (result == SR_GUEST_INTERP_EXCEPTION ||
                result == SR_GUEST_INTERP_ERET) {
                sr_end(s, store_address, store_size);
            }
            return result;
        }
        sr_end(s, store_address, store_size);
        instruction_count++;
        if (sr_perf_enabled) sr_perf_interp_instruction();
        sr_exec_interp_instructions++;
        pc += 4u;
        reached_by_computed = 0;
        reached_by_return = 0;
        s->pc = pc;
    }
}

static SrGuestInterpResult sr_guest_interp_run_internal(
    CpuState *s, uint32_t entry, const SrGuestInterpCallBoundary *boundary,
    int tail_step, SrGuestInterpFault *fault) {
    const size_t base = sr_inline_calls.count;
    SrGuestInterpResult result = interp_loop(s, entry, boundary, tail_step, fault);
    sr_inline_calls.count = base;
    return result;
}

SrGuestInterpResult sr_guest_interp_run(
    CpuState *s,
    uint32_t entry,
    SrGuestInterpFault *fault) {
    int exec_previous = sr_exec_enter(SR_EXEC_TIER_INTERP);
    unsigned previous_run = sr_exec_interp_entry(entry);
    if (sr_perf_enabled) sr_perf_interp_begin(entry);
    SrGuestInterpResult result = sr_guest_interp_run_internal(s, entry, NULL, 0, fault);
    if (sr_perf_enabled) sr_perf_interp_end(s->pc, (int)result);
    sr_exec_interp_exit(result == SR_GUEST_INTERP_AOT_HANDOFF || result == SR_GUEST_INTERP_CALL_RETURN,
                        result == SR_GUEST_INTERP_CALL_RETURN, previous_run);
    sr_exec_leave(exec_previous);
    return result;
}

SrGuestInterpResult sr_guest_interp_run_tail_step(
    CpuState *s,
    uint32_t entry,
    SrGuestInterpFault *fault) {
    int exec_previous = sr_exec_enter(SR_EXEC_TIER_INTERP);
    unsigned previous_run = sr_exec_interp_entry(entry);
    if (sr_perf_enabled) sr_perf_interp_begin(entry);
    SrGuestInterpResult result = sr_guest_interp_run_internal(s, entry, NULL, 1, fault);
    if (sr_perf_enabled) sr_perf_interp_end(s->pc, (int)result);
    sr_exec_interp_exit(result == SR_GUEST_INTERP_AOT_HANDOFF || result == SR_GUEST_INTERP_CALL_RETURN,
                        result == SR_GUEST_INTERP_CALL_RETURN, previous_run);
    sr_exec_leave(exec_previous);
    return result;
}

SrGuestInterpResult sr_guest_interp_run_with_boundary(
    CpuState *s,
    uint32_t entry,
    const SrGuestInterpCallBoundary *boundary,
    SrGuestInterpFault *fault) {
    int exec_previous = sr_exec_enter(SR_EXEC_TIER_INTERP);
    unsigned previous_run = sr_exec_interp_entry(entry);
    if (sr_perf_enabled) sr_perf_interp_begin(entry);
    SrGuestInterpResult result = sr_guest_interp_run_internal(s, entry, boundary, 0, fault);
    if (sr_perf_enabled) sr_perf_interp_end(s->pc, (int)result);
    sr_exec_interp_exit(result == SR_GUEST_INTERP_AOT_HANDOFF || result == SR_GUEST_INTERP_CALL_RETURN,
                        result == SR_GUEST_INTERP_CALL_RETURN, previous_run);
    sr_exec_leave(exec_previous);
    return result;
}

const char *sr_guest_interp_result_name(SrGuestInterpResult result) {
    switch (result) {
    case SR_GUEST_INTERP_AOT_HANDOFF: return "aot-handoff";
    case SR_GUEST_INTERP_CALL_RETURN: return "call-return";
    case SR_GUEST_INTERP_EXCEPTION: return "exception";
    case SR_GUEST_INTERP_ERET: return "eret";
    case SR_GUEST_INTERP_NOT_EXECUTABLE: return "not-executable";
    case SR_GUEST_INTERP_MISALIGNED_PC: return "misaligned-pc";
    case SR_GUEST_INTERP_FETCH_BOUNDARY: return "fetch-boundary";
    case SR_GUEST_INTERP_UNSUPPORTED: return "unsupported-opcode";
    case SR_GUEST_INTERP_MEMORY_FAULT: return "memory-fault";
    case SR_GUEST_INTERP_MISALIGNED_DATA: return "misaligned-data";
    case SR_GUEST_INTERP_FLOW_FATAL: return "flow-fatal";
    case SR_GUEST_INTERP_HOST_STACK_EXHAUSTED: return "host-stack-exhausted";
    case SR_GUEST_INTERP_HOST_STACK_BOUNDS_UNAVAILABLE:
        return "host-stack-bounds-unavailable";
    case SR_GUEST_INTERP_NULL_CODE_POINTER: return "null-code-pointer";
    case SR_GUEST_INTERP_RETURN_TARGET_MISMATCH: return "return-target-mismatch";
    default: return "unknown";
    }
}
