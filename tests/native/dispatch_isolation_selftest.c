// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif


/*
 * Executable isolation tests for dispatch(): every target is treated by the generic
 * rules alone, whatever address it is. The retired title bindings (a dispatch alias and
 * two forced-completion sites) are checked as ordinary dispatch-miss traffic.
 *
 * Standalone host executable, no game inputs required. The harness #includes recomp.c
 * and drives the real production dispatch core. The executable-span case enters the
 * public dispatch() wrapper itself; expected rejection cases use dispatch_try() so the
 * harness can assert the state that the wrapper would otherwise terminate on. Setup and
 * entry are test-specific (a synthetic CpuState, synthetic registered bodies), so this
 * is production-helper/white-box evidence, tier 2.
 *
 * The source is built against the generic title configuration only. dispatch() reads no
 * title configuration since #363 removed the dispatch-alias collection, so a build
 * against a title fixture would behave exactly as this one and prove nothing;
 * test_selftest_is_built_generic refuses such a build by name. A change that gives
 * recomp.c a title-configuration read again must bring the generic/fixture-a/fixture-b
 * matrix back with a test of that binding (tools/test_title_runtime_config.py,
 * DispatchReadsNoTitleConfiguration, fails until it does).
 *
 * The retired-binding test names the guest addresses generic dispatch hardcoded before
 * title configuration existed. Nothing declares them any more, so they must be ordinary
 * traffic -- that is the zero-collision claim, and it can only be stated by naming the
 * numbers. They appear HERE, in a test that proves they are inert, and nowhere in
 * generic runtime code; tools/test_title_runtime_config.py enforces both halves of that
 * sentence.
 *
 * dispatch() writes diagnostics to stderr on the miss and null-call paths. That output
 * is expected; the exit code is the result.
 */

#include <stdint.h>
/* recomp.c's lookup-cache seam: test_lookup_cache_entry_survives_aba replays the review's ABA
 * interleaving between one reader's loads (#3986). */
static void lookup_cache_read_step(int step, uint32_t addr);
#define SR_LOOKUP_CACHE_READ_STEP(step, addr) lookup_cache_read_step((step), (addr))

#include "sr_coro.h"
#include "recomp.c"   /* white-box: the real dispatch() and its hook tables */
#include "title_config.h"   /* this harness names its build's configuration; recomp.c reads none */

/* No GE renderer is linked by this dispatch-only harness. */
volatile int g_sr_vram_read_pending;
void sr_ge_vram_read_prepare(uint32_t addr, uint32_t width) { (void)addr; (void)width; }
void sr_ge_vram_write_prepare(uint32_t addr, uint32_t width) { (void)addr; (void)width; }
void sr_ge_vram_write_commit(uint32_t addr, uint32_t width) { (void)addr; (void)width; }

#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <io.h>
#include <process.h>
#include <windows.h>
#include <wchar.h>
#else
#include <pthread.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

/* ---- stubs for runtime symbols recomp.c references -------------------------------- */

uint32_t g_sr_debug = 0;
SrMemWatch g_sr_mem_watches[SR_MAX_MEM_WATCHES];
int g_sr_mem_watch_count_storage = 0;
atomic_uint_least32_t g_sr_store_armed;
int g_sr_metadata_watch = 0;
uint32_t g_sr_mem_watch_context_pc = 0;
unsigned g_sr_mem_watch_context_limit = 0;
unsigned g_sr_mem_watch_context_count = 0;
int g_sr_mem_watch_context_fpr = -1;
uint32_t g_sr_mem_watch_context_fpr_value = 0;
uint32_t g_sr_store_context_pc_storage = 0;
unsigned g_sr_store_context_count = 0;
unsigned g_sr_store_context_limit = 0;
int g_sr_store_context_mem_gpr = -1;
uint32_t g_sr_store_context_mem_offset = 0;
unsigned g_sr_store_context_mem_words = 0;
int g_sr_last_writer_enabled_storage = 0;
void sr_note_mem_write(uint32_t addr, uint32_t width, uint32_t val, uint32_t pc) {
    (void)addr; (void)width; (void)val; (void)pc;
}
CpuState *s_cpu = NULL;
int sr_sched_on = 0;
atomic_int_least32_t sr_timeslice;
atomic_int_least32_t sr_preempt_due;

/* A test may name a current guest thread; the dispatch core must never stop it on its own. */
static uint32_t g_current_uid = 0u;
static int g_thread_stops = 0;
uint32_t sched_current_uid(void) { return g_current_uid; }
void sched_exit_current(int32_t status) { (void)status; g_thread_stops++; }
void sched_exit_current_delete(int32_t status) { (void)status; g_thread_stops++; }
uint32_t sched_start_thread(uint32_t uid, uint32_t arglen, uint32_t argp) { (void)uid; (void)arglen; (void)argp; return 0; }
uint32_t sched_terminate_thread(uint32_t uid) { (void)uid; g_thread_stops++; return 0; }
uint32_t sched_delete_thread(uint32_t uid) { (void)uid; return 0; }
uint32_t sched_thread_wakeup(uint32_t uid) { (void)uid; return 0; }
void sched_set_current_join_target(uint32_t uid) { (void)uid; }
void sched_clear_current_join_target(void) {}
int sched_take_current_join_result(uint32_t uid, uint32_t *result_out) { (void)uid; (void)result_out; return 0; }
uint32_t sr_get_ge_status(void) { return 0u; }
/* Synthetic registry inputs for the real dispatch bridge (#593). Retirement
 * changes the resolver answer, as the HLE lifecycle does; this harness does
 * not claim to exercise the module-unload syscall itself. */
#define LATE_STUB_A 0x007b0000u
#define LATE_STUB_B 0x007b0010u
#define LATE_EXPORT_A 0x006b0000u
#define LATE_EXPORT_B 0x006b0010u
static uint32_t g_late_export_a;
static uint32_t g_late_export_b;
static unsigned g_late_resolutions;
uint32_t sr_hle_resolve_late_import(uint32_t target) {
    if (target == LATE_STUB_A || target == LATE_STUB_B) {
        g_late_resolutions++;
        return target == LATE_STUB_A ? g_late_export_a : g_late_export_b;
    }
    return 0u;
}
uint32_t sr_syscall(CpuState *s, uint32_t nid) { (void)s; (void)nid; return 0u; }
/* What a test's sr_yield does while the scheduler flag is up; NULL does nothing. */
static void (*g_on_yield)(CpuState *s);
void sr_yield(CpuState *s) { if (g_on_yield) g_on_yield(s); }
int sr_vfpu_interp(CpuState *s, uint32_t op) { (void)s; (void)op; return 0; }
uint64_t SDL_GetTicksNS(void) { return 0u; }

/* ---- harness ---------------------------------------------------------------------- */

static int g_failures = 0;

#define CHECK(cond, ...) do {                                            \
    if (!(cond)) {                                                       \
        g_failures++;                                                    \
        fprintf(stderr, "FAIL %s:%d: ", __func__, __LINE__);             \
        fprintf(stderr, __VA_ARGS__);                                    \
        fprintf(stderr, "\n");                                           \
    }                                                                    \
} while (0)

/* A synthetic call site far from every hook key, PLT window and diagnostic PC in
 * dispatch(), so a probe measures the binding under test and nothing else. */
#define PROBE_PC 0x00500000u
#define PROBE_RA 0x00500040u

/* Source-owned executable bytes for the production interpreter-floor regression.
 * This range is disjoint from every public title fixture and from PROBE_PC/PROBE_RA.
 * The program writes a value through guest memory, reads it back, returns through
 * `jr $ra`, and increments v0 in the return delay slot:
 *
 *   addiu t0, zero, 0x1234
 *   sw    t0, 0(a0)
 *   lw    v0, 0(a0)
 *   jr    ra
 *   addiu v0, v0, 1
 *
 * Before the interpreter floor exists, dispatch() fabricates v0=0 and advances the
 * caller PC by eight, so this test is an executable FAILING_BEFORE. The future span
 * registry defines SR_HAS_EXEC_SPAN_REGISTRY and must require this explicit range;
 * interpreting arbitrary arena bytes is not an acceptable way to make the test pass. */
#define INTERP_EXEC_START 0x00600000u
#define INTERP_EXEC_END   (INTERP_EXEC_START + 20u)
#define INTERP_DATA_ADDR  0x00601000u
#define WATCH_AOT_PC      0x00608004u
#define WATCH_RAM_ADDR    0x08801000u

/* The ADDR:LEN this run asked SR_WATCH to arm, or NULL when it asked for none. */
static const char *watch_requested(void) {
    const char *spec = getenv("SR_WATCH");
    return spec && spec[0] ? spec : NULL;
}

/* The SR_WATCH reports one store of `width` bytes at `addr` makes: 1 when the requested
 * ADDR:LEN range overlaps it, else 0. The expectation comes from the request alone, never
 * from the runtime's own armed flag: a watch that failed to arm must miss these counts
 * (test_store_watch_is_armed_when_requested names that failure). */
static uint64_t watch_hits(uint32_t addr, uint32_t width) {
    const char *spec = watch_requested();
    if (!spec) return 0u;
    char *end = NULL;
    const unsigned long long start = strtoull(spec, &end, 0);
    if (!end || *end != ':') return 0u;
    const unsigned long long len = strtoull(end + 1, NULL, 0);
    return (uint64_t)addr < start + len && (uint64_t)addr + width > start ? 1u : 0u;
}
#define INTERP_REJECT_ADDR 0x00602000u
#define INTERP_UNOWNED_AOT_ADDR 0x00603000u
#define INTERP_PARTIAL_AOT_ADDR 0x00604000u

/* A production CALL regression: the native caller owns a live frame while the
 * interpreted callee returns to an interior continuation. The callee also owns a
 * small frame and changes $ra in its return delay slot, so matching the live $ra
 * after the delay slot is intentionally not sufficient. */
#define INTERP_CALL_EXEC_START 0x00610000u
#define INTERP_CALL_RESUME     (INTERP_CALL_EXEC_START + 0x24u)
#define INTERP_CALL_EXEC_END   (INTERP_CALL_EXEC_START + 0x3cu)
#define INTERP_CALL_DATA_ADDR  0x00611000u
#define INTERP_CALL_STACK      0x00410000u
#define INTERP_CALLER_AOT_ADDR 0x00620000u

/* Disjoint interpreter-owned tail-transfer cells. */
#define INTERP_TAIL_EXEC_START 0x00640000u
#define INTERP_TAIL_EXEC_END   (INTERP_TAIL_EXEC_START + 0x3cu)
#define INTERP_TAIL_J_TARGET   (INTERP_TAIL_EXEC_START + 0x10u)
#define INTERP_TAIL_JR_ENTRY   (INTERP_TAIL_EXEC_START + 0x20u)
#define INTERP_TAIL_JR_TARGET  (INTERP_TAIL_EXEC_START + 0x30u)

/* Source-owned high virtual executable module: the architectural class of a
 * build-time-translated extra PSP module (analyzer-owned load slots such as
 * 0x32200000) whose bytes exist only inside its own file, never in the flat
 * guest arena. Ownership of this range is lawful; interpreter fetch backing is
 * not present and must never be fabricated. Disjoint from every other fixture
 * range, probe address, and public title fixture family in this file. */
#define INTERP_HIGH_EXEC_START  0x32200000u
#define INTERP_HIGH_EXEC_END    (INTERP_HIGH_EXEC_START + 0x20u)
#define INTERP_HIGH_AOT_ADDR    (INTERP_HIGH_EXEC_START + 0x08u)
#define INTERP_HIGH_MISS_ADDR   (INTERP_HIGH_EXEC_START + 0x10u)
/* A low mapped-RAM neighbour used to prove that registering an out-of-arena
 * module span leaves ordinary low execution tiers fully working. */
#define INTERP_LOW_NEIGHBOR     0x00605000u

/* How many times a registered synthetic body was entered. */
static int g_body_hits = 0;
static void synthetic_body(CpuState *s) { (void)s; g_body_hits++; }

#define ABI_CALL_TARGET 0x00670000u
#define ABI_CALL_SITE   0x00670004u
#define ABI_CALL_RESUME 0x00670008u

static void synthetic_callee_clobbers_saved_gprs(CpuState *s) {
    for (unsigned reg = 16u; reg <= 23u; reg++)
        s->r[reg] = 0xcccc0000u + reg;
    s->r[30] = 0xcccc0030u;
}

#define FATAL_AOT_TARGET 0x00680000u

static unsigned g_fatal_body_calls;
static unsigned g_fatal_body_fallthroughs;

static void synthetic_fatal_body(CpuState *s) {
    g_fatal_body_calls++;
    if (sr_cpu_raise_exception(s, SR_EXC_SYS, s->pc, s->pc,
                               0u, 0u, 0u) < 0)
        return;
    g_fatal_body_fallthroughs++;
}

static void own_synthetic_aot_word(uint32_t address) {
    MEM_W32(address, 0u);
    CHECK(sr_exec_span_register(address, address + 4u),
          "synthetic AOT executable ownership failed at 0x%08x", address);
}

static int g_interp_handoff_hits = 0;
static uint32_t g_interp_handoff_v0 = 0;
static uint32_t g_interp_handoff_pc = 0;
static uint32_t g_interp_handoff_mem = 0;
static void interp_handoff_body(CpuState *s) {
    g_interp_handoff_hits++;
    g_interp_handoff_v0 = s->r[2];
    g_interp_handoff_pc = s->pc;
    g_interp_handoff_mem = MEM_R32(INTERP_DATA_ADDR);
}

typedef struct {
    int      body_ran;    /* a registered body was entered through dispatch */
    uint32_t v0;          /* s->r[2] afterwards */
    uint32_t pc;          /* s->pc afterwards */
    uint32_t pc_before;
    uint32_t ra;
    int      dispatch_result;
} Probe;

/* Run one dispatch through a freshly initialized CpuState. */
static Probe probe(uint32_t target, uint32_t pc, uint32_t ra) {
    CpuState s;
    memset(&s, 0, sizeof s);
    s.pc = pc;
    s.r[29] = 0x00400000u;   /* a plausible stack pointer; nothing reads through it here */
    s.r[31] = ra;
    s.r[2] = 0xdeadbeefu;    /* poison: every path under test must overwrite v0 */
    int before = g_body_hits;
    int dispatch_result = dispatch_try(&s, target);
    Probe out;
    out.body_ran = (g_body_hits != before);
    out.v0 = s.r[2];
    out.pc = s.pc;
    out.pc_before = pc;
    out.ra = ra;
    out.dispatch_result = dispatch_result;
    return out;
}

/* The runtime no longer reports a dispatch target as a completed callback walk
 * (v0 = 1, pc = ra); the retired-site checks assert that no probe looks like one. */
static int completed_walk(Probe p) { return p.v0 == 1u && p.pc == p.ra; }

/* The generic outcome for a target no binding claims: reject it without fabricated
 * register/PC progress. This includes null, data-looking, historical resource-handle,
 * unresolved-PLT and module-table values. dispatch() turns that negative result into
 * process termination. */
static int generic_outcome(Probe p, uint32_t target) {
    (void)target;
    if (p.body_ran) return 0;
    return p.dispatch_result < 0 && p.v0 == 0xdeadbeefu && p.pc == p.pc_before;
}

static void late_body_a(CpuState *s) {
    g_body_hits++;
    s->r[2] = 0xa1u;
    s->pc = s->r[31];
}

static void late_body_reloaded(CpuState *s) {
    g_body_hits++;
    s->r[2] = 0xa2u;
    s->pc = s->r[31];
}

static void late_body_b(CpuState *s) {
    g_body_hits++;
    s->r[2] = 0xb1u;
    s->pc = s->r[31];
}

/* ---- runtime-placed module bindings (issue #704) ---------------------------------
 * Two synthetic module translations share link addresses, as every relocatable PSP
 * module does. Each is bound only while "loaded", at whatever base the test chooses,
 * with its relocated words laid out exactly as the runtime loader would write them.
 * The proof: a bound image is the only dispatch and fetch authority for its range
 * (a static registration at the same address does not run there), unbinding hands the
 * range back, a different module bound at the same addresses runs its own bodies, the
 * same translation runs at a base with nonzero low bits, and a fixed-address
 * translation binds only at its link addresses. */
#define MODULE_BASE_LOW   0x08A00000u
#define MODULE_BASE_ODD   0x08A08100u   /* low 16 bits nonzero: exercises the HI16 carry */
#define MODULE_STATIC_OFF 0x40u
#define MODULE_GAP_OFF    0x80u          /* inside the image, outside every span */
#define MODULE_FIXED_LINK 0x08B00000u

static uint32_t g_module_a_base, g_module_b_base, g_module_fixed_base;
static int g_module_a_entry_hits, g_module_a_second_hits, g_module_b_hits;
static int g_module_static_hits;

static void module_a_entry(CpuState *s) { g_body_hits++; g_module_a_entry_hits++; s->r[2] = 0xa0u; s->pc = s->r[31]; }
static void module_a_second(CpuState *s) { g_body_hits++; g_module_a_second_hits++; s->r[2] = 0xa1u; s->pc = s->r[31]; }
static void module_b_entry(CpuState *s) { g_body_hits++; g_module_b_hits++; s->r[2] = 0xb0u; s->pc = s->r[31]; }
static void module_static_body(CpuState *s) { g_body_hits++; g_module_static_hits++; s->r[2] = 0x5au; s->pc = s->r[31]; }

static const SrModuleFunc k_module_a_funcs[] = {
    { 0x00u, 4u, module_a_entry }, { MODULE_STATIC_OFF, 2u, module_a_second },
};
static const SrModuleFunc k_module_b_funcs[] = {
    { 0x00u, 4u, module_b_entry }, { MODULE_STATIC_OFF, 2u, module_b_entry },
};
static const SrModuleSpan k_module_spans[] = { { 0x00u, 0x60u } };
static const SrModuleCode k_module_a = {
    "overlay_a.prx", 0x200u, NULL, 0x00u, 0x100u, 0x10u, 1u, NULL, &g_module_a_base,
    k_module_a_funcs, 2u, k_module_spans, 1u, 0u, 0u, NULL, 0u, NULL, 0u,
};
static const SrModuleCode k_module_b = {
    "overlay_b.prx", 0x300u, NULL, 0x00u, 0x200u, 0x10u, 1u, NULL, &g_module_b_base,
    k_module_b_funcs, 2u, k_module_spans, 1u, 0u, 0u, NULL, 0u, NULL, 0u,
};
static const SrModuleFunc k_module_fixed_funcs[] = { { MODULE_FIXED_LINK, 2u, module_a_entry } };
static const SrModuleSpan k_module_fixed_spans[] = { { MODULE_FIXED_LINK, MODULE_FIXED_LINK + 0x20u } };
static const SrModuleCode k_module_fixed = {
    "fixed.prx", 0x80u, NULL, MODULE_FIXED_LINK, MODULE_FIXED_LINK + 0x40u, 0x4u, 0u, NULL,
    &g_module_fixed_base, k_module_fixed_funcs, 1u, k_module_fixed_spans, 1u, 0u, 0u, NULL, 0u, NULL, 0u,
};
static const SrModuleCode k_module_unsupported = {
    "untranslatable.prx", 0x80u, NULL, 0x00u, 0x40u, 0x4u, 1u,
    "relocations cannot be translated: synthetic", &g_module_fixed_base,
    NULL, 0u, NULL, 0u, 0u, 0u, NULL, 0u, NULL, 0u,
};

/* Two code overlays translated for the same link range. Each is bound only while guest
 * memory holds its identifying bytes (header and text, the first OVERLAY_CHECK_BYTES),
 * which the synthetic images below fill with a per-overlay tag. */
#define OVERLAY_LINK        0x08B10000u
#define OVERLAY_CHECK_BYTES 0x50u
#define OVERLAY_ENTRY       (OVERLAY_LINK + 0x40u)
#define OVERLAY_TAG_A       0xa5a50000u
#define OVERLAY_TAG_B       0x5b5b0000u

static uint32_t g_overlay_a_base, g_overlay_b_base;
static void overlay_a_body(CpuState *s) { g_body_hits++; s->r[2] = 0x0au; s->pc = s->r[31]; }
static void overlay_b_body(CpuState *s) { g_body_hits++; s->r[2] = 0x0bu; s->pc = s->r[31]; }
static const SrModuleFunc k_overlay_a_funcs[] = { { OVERLAY_ENTRY, 4u, overlay_a_body } };
static const SrModuleFunc k_overlay_b_funcs[] = { { OVERLAY_ENTRY, 4u, overlay_b_body } };
/* The span runs past the identifying bytes, so it also covers OVERLAY_UNTRANSLATED: code
 * the analysis did not find, which the interpreter runs inside the bound overlay. */
#define OVERLAY_UNTRANSLATED (OVERLAY_LINK + 0x60u)
static const SrModuleSpan k_overlay_spans[] = { { OVERLAY_ENTRY, OVERLAY_LINK + 0x70u } };
static SrModuleCode k_overlay_a = {
    "A.ovl", OVERLAY_CHECK_BYTES, NULL, OVERLAY_LINK, OVERLAY_LINK + 0x80u, 0x4u, 0u, NULL,
    &g_overlay_a_base, k_overlay_a_funcs, 1u, k_overlay_spans, 1u, OVERLAY_CHECK_BYTES, 0u, NULL, 0u, NULL, 0u,
};
static SrModuleCode k_overlay_b = {
    "B.ovl", OVERLAY_CHECK_BYTES, NULL, OVERLAY_LINK, OVERLAY_LINK + 0x80u, 0x4u, 0u, NULL,
    &g_overlay_b_base, k_overlay_b_funcs, 1u, k_overlay_spans, 1u, OVERLAY_CHECK_BYTES, 0u, NULL, 0u, NULL, 0u,
};

static uint32_t overlay_word(uint32_t tag, uint32_t off) { return tag | off; }

static void write_overlay_image(uint32_t tag) {
    for (uint32_t off = 0; off < OVERLAY_CHECK_BYTES; off += 4u)
        MEM_W32(OVERLAY_LINK + off, overlay_word(tag, off));
}

static uint64_t overlay_image_digest(uint32_t tag) {
    unsigned char bytes[OVERLAY_CHECK_BYTES];
    for (uint32_t off = 0; off < OVERLAY_CHECK_BYTES; off += 4u) {
        uint32_t word = overlay_word(tag, off);
        for (unsigned b = 0; b < 4u; b++) bytes[off + b] = (unsigned char)(word >> (8u * b));
    }
    return sr_module_code_fnv1a64(bytes, sizeof bytes);
}

static void test_code_overlays_follow_guest_memory(void) {
    sr_module_code_reset();
    sr_exec_span_reset();
    k_overlay_a.overlay_check_fnv1a64 = overlay_image_digest(OVERLAY_TAG_A);
    k_overlay_b.overlay_check_fnv1a64 = overlay_image_digest(OVERLAY_TAG_B);
    sr_module_code_register(&k_overlay_a);
    sr_module_code_register(&k_overlay_b);

    write_overlay_image(0x12340000u);
    CHECK(sr_module_code_sync_overlays(0u, 0xffffffffu) == 0u &&
              !sr_module_code_is_bound(&k_overlay_a, NULL) &&
              !sr_module_code_is_bound(&k_overlay_b, NULL),
          "memory that holds neither overlay binds neither");
    Probe none = probe(OVERLAY_ENTRY, PROBE_PC, PROBE_RA);
    CHECK(!none.body_ran && none.dispatch_result < 0,
          "a call into an unbound overlay range misses instead of running a translation");

    write_overlay_image(OVERLAY_TAG_A);
    CHECK(sr_module_code_sync_overlays(0u, 0xffffffffu) == 1u &&
              sr_module_code_is_bound(&k_overlay_a, NULL) &&
              !sr_module_code_is_bound(&k_overlay_b, NULL),
          "the overlay whose header and text are in memory is bound");
    Probe a = probe(OVERLAY_ENTRY, PROBE_PC, PROBE_RA);
    CHECK(a.body_ran && a.v0 == 0x0au, "the bound overlay's translation runs");
    CHECK(sr_module_code_sync_overlays(0u, 0xffffffffu) == 0u,
          "a second invalidate with the same code changes nothing");
    MEM_W32(OVERLAY_UNTRANSLATED, 0x24020077u);       /* addiu v0, zero, 0x77 */
    MEM_W32(OVERLAY_UNTRANSLATED + 4u, 0x03e00008u);  /* jr ra */
    MEM_W32(OVERLAY_UNTRANSLATED + 8u, 0x00000000u);  /* nop */
    /* The interpreted code returns to a translated body, as test_valid_aot_miss does. */
    own_synthetic_aot_word(PROBE_RA);
    sr_register(PROBE_RA, interp_handoff_body);
    g_interp_handoff_hits = 0;
    g_interp_handoff_v0 = 0u;
    Probe interp = probe(OVERLAY_UNTRANSLATED, PROBE_PC, PROBE_RA);
    CHECK(interp.dispatch_result >= 0 && g_interp_handoff_hits == 1 &&
              g_interp_handoff_v0 == 0x77u,
          "code the analysis missed inside a bound overlay's span is interpreted");
    MEM_W32(OVERLAY_LINK + 0x74u, 0xdeadbeefu);
    CHECK(sr_module_code_sync_overlays(0u, 0xffffffffu) == 0u &&
              sr_module_code_is_bound(&k_overlay_a, NULL),
          "a write past the identifying bytes (the overlay's data) keeps it bound");

    write_overlay_image(OVERLAY_TAG_B);
    CHECK(sr_module_code_sync_overlays(0x08000000u, 0x08001000u) == 0u &&
              sr_module_code_is_bound(&k_overlay_a, NULL),
          "an invalidate that does not cover the overlay leaves its binding alone");
    CHECK(sr_module_code_sync_overlays(OVERLAY_ENTRY, OVERLAY_ENTRY + 4u) == 2u &&
              !sr_module_code_is_bound(&k_overlay_a, NULL) &&
              sr_module_code_is_bound(&k_overlay_b, NULL),
          "loading another overlay over the range swaps the binding");
    Probe b = probe(OVERLAY_ENTRY, PROBE_PC, PROBE_RA);
    CHECK(b.body_ran && b.v0 == 0x0bu, "the newly bound overlay's translation runs");

    sr_module_code_reset();
}

/* A fixed-address ELF overlay mixes code and data in one segment, so its identity is a
 * list of code ranges (overlay_check_spans) with data between them, not leading bytes. */
#define MIXED_LINK      0x08B20000u
#define MIXED_FIRST     MIXED_LINK
#define MIXED_DATA      (MIXED_LINK + 0x10u)
#define MIXED_SECOND    (MIXED_LINK + 0x20u)
#define MIXED_CHECK_LEN 0x20u

static uint32_t g_mixed_base;
static void mixed_body(CpuState *s) { g_body_hits++; s->r[2] = 0x0cu; s->pc = s->r[31]; }
static const SrModuleFunc k_mixed_funcs[] = {
    { MIXED_FIRST, 4u, mixed_body }, { MIXED_SECOND, 4u, mixed_body },
};
/* Codegen gives the module its analysed code as spans and checks its translated words;
 * here both are the two functions. */
static const SrModuleSpan k_mixed_check_spans[] = {
    { MIXED_FIRST, MIXED_FIRST + 0x10u }, { MIXED_SECOND, MIXED_SECOND + 0x10u },
};
static SrModuleCode k_mixed = {
    "OVL_MIXED.ELF", 0x100u, NULL, MIXED_LINK, MIXED_LINK + 0x40u, 0x4u, 0u, NULL,
    &g_mixed_base, k_mixed_funcs, 2u, k_mixed_check_spans, 2u, MIXED_CHECK_LEN, 0u, NULL, 0u,
    k_mixed_check_spans, 2u,
};

static uint32_t mixed_word(uint32_t address) { return 0x27bd0000u | (address & 0xffffu); }

static void write_mixed_image(void) {
    for (uint32_t address = MIXED_LINK; address < MIXED_LINK + 0x40u; address += 4u)
        MEM_W32(address, mixed_word(address));
}

static uint64_t mixed_digest(void) {
    unsigned char bytes[MIXED_CHECK_LEN];
    size_t n = 0;
    for (unsigned i = 0; i < 2u; i++) {
        for (uint32_t address = k_mixed_check_spans[i].start;
             address < k_mixed_check_spans[i].end; address += 4u) {
            uint32_t word = mixed_word(address);
            for (unsigned b = 0; b < 4u; b++) bytes[n++] = (unsigned char)(word >> (8u * b));
        }
    }
    return sr_module_code_fnv1a64(bytes, n);
}

static void test_mixed_overlay_is_identified_by_its_code_ranges(void) {
    sr_module_code_reset();
    sr_exec_span_reset();
    k_mixed.overlay_check_fnv1a64 = mixed_digest();
    sr_module_code_register(&k_mixed);

    write_mixed_image();
    MEM_W32(MIXED_SECOND + 4u, 0u);
    CHECK(sr_module_code_sync_overlays(0u, 0xffffffffu) == 0u &&
              !sr_module_code_is_bound(&k_mixed, NULL),
          "a mixed overlay whose second code range differs is not bound");

    write_mixed_image();
    CHECK(sr_module_code_sync_overlays(0u, 0xffffffffu) == 1u &&
              sr_module_code_is_bound(&k_mixed, NULL),
          "a mixed overlay whose code ranges are all in memory is bound");
    Probe bound = probe(MIXED_SECOND, PROBE_PC, PROBE_RA);
    CHECK(bound.body_ran && bound.v0 == 0x0cu, "the bound mixed overlay's translation runs");

    MEM_W32(MIXED_DATA, 0x24020077u);       /* data that decodes as addiu v0, zero, 0x77 */
    MEM_W32(MIXED_DATA + 4u, 0x03e00008u);  /* jr ra */
    MEM_W32(MIXED_DATA + 8u, 0x00000000u);  /* nop */
    MEM_W32(MIXED_LINK + 0x30u, 0xfeedfaceu);
    CHECK(sr_module_code_sync_overlays(0u, 0xffffffffu) == 0u &&
              sr_module_code_is_bound(&k_mixed, NULL),
          "writes to the data between and after its code ranges keep it bound");

    /* Its spans are the analysed code only: a jump into the data is a miss, never an
     * interpretation of the data words. */
    own_synthetic_aot_word(PROBE_RA);
    sr_register(PROBE_RA, interp_handoff_body);
    g_interp_handoff_hits = 0;
    Probe into_data = probe(MIXED_DATA, PROBE_PC, PROBE_RA);
    CHECK(!into_data.body_ran && into_data.dispatch_result < 0 && g_interp_handoff_hits == 0,
          "a jump into a bound mixed overlay's data misses instead of being interpreted "
          "(result %d, handoffs %d)", into_data.dispatch_result, g_interp_handoff_hits);

    MEM_W32(MIXED_FIRST + 8u, 0u);
    CHECK(sr_module_code_sync_overlays(0u, 0xffffffffu) == 1u &&
              !sr_module_code_is_bound(&k_mixed, NULL),
          "a write to a code range unbinds it");

    sr_module_code_reset();
}

/* Words a module's analysis withdrew as non-code (tools/analyze.py) lie outside its spans and
 * are named: a transfer into one stops with NON_CODE_WITHDRAWN (dispatch_run_interp), so a
 * wrong withdrawal is one line in the log. */
static const SrModuleSpan k_module_a_non_code_spans[] = { { MODULE_GAP_OFF, MODULE_GAP_OFF + 0x10u } };
static const SrModuleNonCode k_module_a_non_code = {
    &k_module_a, k_module_a_non_code_spans, 1u, 1u, 4u,
};

/* The stderr of one call, for a test that asserts the line a stop prints. */
static FILE *s_capture;
static int s_capture_fd = -1;

static int stderr_capture_begin(void) {
    s_capture = tmpfile();
    if (!s_capture) return 0;
    fflush(stderr);
    s_capture_fd = dup(fileno(stderr));
    if (s_capture_fd < 0 || dup2(fileno(s_capture), fileno(stderr)) < 0) {
        if (s_capture_fd >= 0) close(s_capture_fd);
        s_capture_fd = -1;
        fclose(s_capture);
        s_capture = NULL;
        return 0;
    }
    return 1;
}

/* Restores stderr, replays what was captured (so the run log keeps it) and returns it. */
static const char *stderr_capture_end(char *out, size_t size) {
    out[0] = '\0';
    if (!s_capture) return out;
    fflush(stderr);
    rewind(s_capture);
    size_t n = fread(out, 1u, size - 1u, s_capture);
    out[n] = '\0';
    dup2(s_capture_fd, fileno(stderr));
    close(s_capture_fd);
    s_capture_fd = -1;
    fclose(s_capture);
    s_capture = NULL;
    fputs(out, stderr);
    return out;
}

/* A module whose analysis withdrew non-code has a span per run of code between the
 * withdrawn words. The lookup and the fetch-authority query find the span by a binary
 * search: every span answers for its own words, and no gap, word before the first span or
 * word past the last one is owned. */
static uint32_t g_module_c_base;
static const SrModuleFunc k_module_c_funcs[] = {
    { 0x08u, 2u, module_a_entry }, { 0x20u, 2u, module_a_entry }, { 0x40u, 1u, module_a_entry },
    { 0x60u, 2u, module_a_entry }, { 0x80u, 2u, module_a_entry },
};
static const SrModuleSpan k_module_c_spans[] = {
    { 0x08u, 0x10u }, { 0x20u, 0x30u }, { 0x40u, 0x44u }, { 0x60u, 0x70u }, { 0x80u, 0x90u },
};
static const SrModuleCode k_module_c = {
    "overlay_c.prx", 0x200u, NULL, 0x00u, 0x100u, 0x10u, 1u, NULL, &g_module_c_base,
    k_module_c_funcs, 5u, k_module_c_spans, 5u, 0u, 0u, NULL, 0u, NULL, 0u,
};

static void test_runtime_module_spans_are_searched(void) {
    SrModuleBindDetail detail;
    static const uint32_t owned[] = { 0x08u, 0x0cu, 0x20u, 0x2cu, 0x40u, 0x60u, 0x6cu, 0x80u, 0x8cu };
    static const uint32_t gaps[] = { 0x00u, 0x04u, 0x10u, 0x1cu, 0x30u, 0x44u, 0x5cu, 0x70u, 0x90u, 0xfcu };
    sr_module_code_reset();
    sr_exec_span_reset();
    sr_module_code_register(&k_module_c);
    CHECK(sr_module_code_bind(&k_module_c, MODULE_BASE_LOW, &detail) == SR_MODULE_BIND_OK,
          "module C binds (address 0x%08x)", detail.address);
    for (size_t i = 0; i < sizeof owned / sizeof owned[0]; i++)
        CHECK(sr_module_code_fetch_authority(MODULE_BASE_LOW + owned[i]) == 1,
              "a word of a span is executable (link 0x%02x)", owned[i]);
    for (size_t i = 0; i < sizeof gaps / sizeof gaps[0]; i++) {
        int in_bound = 0;
        CHECK(sr_module_code_fetch_authority(MODULE_BASE_LOW + gaps[i]) == 0 &&
                  sr_module_code_lookup(MODULE_BASE_LOW + gaps[i], &in_bound) == NULL && in_bound,
              "a word outside every span is neither executable nor a body (link 0x%02x)", gaps[i]);
    }
    for (size_t i = 0; i < sizeof k_module_c_funcs / sizeof k_module_c_funcs[0]; i++)
        CHECK(sr_module_code_lookup(MODULE_BASE_LOW + k_module_c_funcs[i].offset, NULL) ==
                  k_module_c_funcs[i].fn,
              "each span's entry is found (link 0x%02x)", k_module_c_funcs[i].offset);
    sr_module_code_unbind(&k_module_c);
    sr_module_code_reset();
}

/* A --state-resume build says which functions of a module can be entered in their middle, by link
 * address: they answer at the base the module is bound at, and at no other time. */
static const uint32_t k_module_c_resumable[] = { 0x08u, 0x40u, 0x80u };
static const SrModuleResume k_module_c_resume = { &k_module_c, k_module_c_resumable, 3u };

static void test_runtime_module_resumable_functions(void) {
    static const uint32_t bases[] = { MODULE_BASE_LOW, MODULE_BASE_LOW + 0x100u };
    SrModuleBindDetail detail;
    sr_module_code_reset();
    sr_exec_span_reset();
    sr_module_code_register(&k_module_c);
    sr_module_code_resume_register(&k_module_c_resume);
    sr_module_code_resume_register(&k_module_c_resume);   /* registers once */
    CHECK(!sr_module_code_resumable(MODULE_BASE_LOW + 0x08u), "an unbound module has no resumable function");
    for (size_t b = 0; b < sizeof bases / sizeof bases[0]; b++) {
        CHECK(sr_module_code_bind(&k_module_c, bases[b], &detail) == SR_MODULE_BIND_OK,
              "module C binds (address 0x%08x)", detail.address);
        unsigned answered = 0u;
        for (uint32_t link = 0u; link < 0x100u; link += 4u)
            if (sr_module_code_resumable(bases[b] + link)) answered++;
        CHECK(answered == 3u && sr_module_code_resumable(bases[b] + 0x08u) &&
                  sr_module_code_resumable(bases[b] + 0x40u) && sr_module_code_resumable(bases[b] + 0x80u),
              "the three listed functions answer and nothing else (%u)", answered);
        sr_module_code_unbind(&k_module_c);
        CHECK(!sr_module_code_resumable(bases[b] + 0x40u), "an unloaded module has no resumable function");
    }
    sr_module_code_reset();
    sr_module_code_register(&k_module_c);
    CHECK(sr_module_code_bind(&k_module_c, MODULE_BASE_LOW, &detail) == SR_MODULE_BIND_OK &&
              !sr_module_code_resumable(MODULE_BASE_LOW + 0x40u),
          "a reset drops the record with the modules");
    sr_module_code_reset();
}

static void test_runtime_module_non_code_is_named(void) {
    SrModuleBindDetail detail;
    const char *name = NULL;
    uint32_t link = 0u;
    char log[8192];
    sr_module_code_reset();
    sr_exec_span_reset();
    sr_module_code_register(&k_module_a);
    sr_module_code_non_code_register(&k_module_a_non_code);
    sr_module_code_non_code_register(&k_module_a_non_code);   /* registers once */
    CHECK(!sr_module_code_non_code(MODULE_BASE_LOW + MODULE_GAP_OFF + 4u, &name, &link),
          "an unbound module names nothing");
    CHECK(sr_module_code_bind(&k_module_a, MODULE_BASE_LOW, &detail) == SR_MODULE_BIND_OK,
          "module A binds (address 0x%08x)", detail.address);
    CHECK(sr_module_code_non_code(MODULE_BASE_LOW + MODULE_GAP_OFF + 4u, &name, &link) &&
              name && strcmp(name, "overlay_a.prx") == 0 && link == MODULE_GAP_OFF + 4u,
          "a withdrawn word of a bound module is named with its module and link address");
    CHECK(sr_module_code_fetch_authority(MODULE_BASE_LOW + MODULE_GAP_OFF + 4u) == 0,
          "a withdrawn word is not executable");
    int capturing = stderr_capture_begin();
    CHECK(capturing, "stderr capture for the withdrawn-word stop");
    Probe stop = probe(MODULE_BASE_LOW + MODULE_GAP_OFF + 4u, PROBE_PC, PROBE_RA);
    stderr_capture_end(log, sizeof log);
    CHECK(!stop.body_ran && stop.dispatch_result < 0,
          "a transfer into a withdrawn word runs nothing and fails");
    CHECK(strstr(log, "NON_CODE_WITHDRAWN") && strstr(log, "overlay_a.prx@0x"),
          "the stop names the withdrawn word with its module (NON_CODE_WITHDRAWN)");
    CHECK(!sr_module_code_non_code(MODULE_BASE_LOW + 0x20u, NULL, NULL) &&
              !sr_module_code_non_code(MODULE_BASE_LOW + MODULE_GAP_OFF + 0x10u, NULL, NULL),
          "span words and words past the withdrawn range are not named");
    sr_module_code_unbind(&k_module_a);
    CHECK(!sr_module_code_non_code(MODULE_BASE_LOW + MODULE_GAP_OFF + 4u, NULL, NULL),
          "an unbound module's withdrawn words are not named");
    sr_module_code_reset();
    sr_module_code_register(&k_module_a);
    CHECK(sr_module_code_bind(&k_module_a, MODULE_BASE_LOW, &detail) == SR_MODULE_BIND_OK,
          "module A binds again after a reset");
    CHECK(!sr_module_code_non_code(MODULE_BASE_LOW + MODULE_GAP_OFF + 4u, NULL, NULL),
          "a reset drops the non-code records with the modules");
    sr_module_code_reset();
}

/* #3986: sr_lookup answers a repeated target from its cache, and every table change that can
 * take a found body away or replace it retires the cached answer. Each lookup below repeats
 * one the cache already holds. MUTANT: drop sr_code_tables_changed() in sr_module_code_bind
 * -- the static body is still returned over the bound module. In sr_module_code_unbind, or in
 * sr_module_code_reset -- the unbound module's body is returned. In sr_exec_span_reset -- a
 * body is returned with no span owning it. In sr_register -- the replaced body is returned. */
static void module_static_body_2(CpuState *s) { g_body_hits++; s->r[2] = 0x5bu; s->pc = s->r[31]; }

static void test_lookup_cache_follows_every_table_change(void) {
    SrModuleBindDetail detail;
    const uint32_t at = MODULE_BASE_LOW + MODULE_STATIC_OFF;
    sr_module_code_reset();
    sr_exec_span_reset();
    sr_module_code_register(&k_module_a);
    own_synthetic_aot_word(at);
    sr_register(at, module_static_body);
    CHECK(sr_lookup(at) == module_static_body && sr_lookup(at) == module_static_body,
          "an unbound range's static body is found, and found again");
    CHECK(sr_module_code_bind(&k_module_a, MODULE_BASE_LOW, &detail) == SR_MODULE_BIND_OK,
          "module A binds (address 0x%08x)", detail.address);
    CHECK(sr_lookup(at) == module_a_second && sr_lookup(at) == module_a_second,
          "a module bound over a cached static body takes its range at once");
    sr_module_code_unbind(&k_module_a);
    CHECK(sr_lookup(at) == module_static_body, "an unbound module's cached body is retired");
    CHECK(sr_module_code_bind(&k_module_a, MODULE_BASE_LOW, &detail) == SR_MODULE_BIND_OK &&
              sr_lookup(at) == module_a_second,
          "module A binds again");
    sr_module_code_reset();
    CHECK(sr_lookup(at) == module_static_body, "a module reset retires the bound module's body");
    sr_exec_span_reset();
    CHECK(sr_lookup(at) == NULL, "a span reset retires a body no span owns any more");
    own_synthetic_aot_word(at);
    CHECK(sr_lookup(at) == module_static_body, "the span registered again owns the body again");
    sr_register(at, module_static_body_2);
    CHECK(sr_lookup(at) == module_static_body_2, "a re-registration replaces the cached body");
    sr_register(at, module_static_body);
    sr_module_code_reset();
}

/* #3986 review: X and Y share one lookup-cache entry. A reader for X matches the entry; before
 * it loads the body, a lookup of Y claims the entry and publishes Y's body; before the reader
 * checks again, a lookup of X publishes X's. A key checked before and after reads as X's both
 * times, so that protocol handed the reader Y's body for X. The entry's sequence has moved on,
 * so the reader must fall back to the tables. MUTANT: drop the reader's second sequence check,
 * or compare it with the address instead of the sequence -- Y's body is returned for X. */
#define LOOKUP_SHARED_X 0x08b00000u
#define LOOKUP_SHARED_Y (LOOKUP_SHARED_X + 4u * SR_LOOKUP_CACHE_SIZE)
static void lookup_shared_x(CpuState *s) { s->r[2] = 0x58u; s->pc = s->r[31]; }
static void lookup_shared_y(CpuState *s) { s->r[2] = 0x59u; s->pc = s->r[31]; }
static int s_lookup_aba_armed;
static int s_lookup_aba_steps;

static void lookup_cache_read_step(int step, uint32_t addr) {
    if (!s_lookup_aba_armed || addr != LOOKUP_SHARED_X) return;
    s_lookup_aba_steps++;
    if (step == 1) {
        (void)sr_lookup(LOOKUP_SHARED_Y);   /* a miss: claims the entry, publishes Y's body */
    } else {
        s_lookup_aba_armed = 0;
        (void)sr_lookup(LOOKUP_SHARED_X);   /* a miss: publishes X's body again */
    }
}

static void lookup_shared_pair_register(void) {
    sr_module_code_reset();
    sr_exec_span_reset();
    own_synthetic_aot_word(LOOKUP_SHARED_X);
    own_synthetic_aot_word(LOOKUP_SHARED_Y);
    sr_register(LOOKUP_SHARED_X, lookup_shared_x);
    sr_register(LOOKUP_SHARED_Y, lookup_shared_y);
}

static void test_lookup_cache_entry_survives_aba(void) {
    lookup_shared_pair_register();
    CHECK(&s_lookup_cache[(LOOKUP_SHARED_X >> 2) & (SR_LOOKUP_CACHE_SIZE - 1u)] ==
              &s_lookup_cache[(LOOKUP_SHARED_Y >> 2) & (SR_LOOKUP_CACHE_SIZE - 1u)],
          "the two addresses share one cache entry");
    CHECK(sr_lookup(LOOKUP_SHARED_X) == lookup_shared_x, "X is found and cached");
    s_lookup_aba_steps = 0;
    s_lookup_aba_armed = 1;
    RecompFn got = sr_lookup(LOOKUP_SHARED_X);
    s_lookup_aba_armed = 0;
    CHECK(s_lookup_aba_steps == 2, "the reader reached both of its loads (%d)", s_lookup_aba_steps);
    CHECK(got == lookup_shared_x, "a reader whose entry changed hands twice returned %s",
          got == lookup_shared_y ? "Y's body for X" : "another body");
    CHECK(sr_lookup(LOOKUP_SHARED_X) == lookup_shared_x &&
              sr_lookup(LOOKUP_SHARED_Y) == lookup_shared_y,
          "both addresses still find their own bodies");
    sr_exec_span_reset();
}

/* The same race between threads, as the review measured it (#3986): readers look up X and Y in
 * turn, so their misses keep claiming the shared entry, and every answer must be the address's
 * own body. Before the sequence lock, three readers got the other address's body 43 to 1115
 * times in about 22 million lookups; the tables alone, 0. */
#define LOOKUP_RACE_READERS 3
static atomic_int s_lookup_race_go;
static atomic_uint_fast64_t s_lookup_race_wrong;
static uint32_t s_lookup_race_rounds;

#ifdef _WIN32
static unsigned __stdcall lookup_race_reader(void *arg)
#else
static void *lookup_race_reader(void *arg)
#endif
{
    (void)arg;
    while (!atomic_load_explicit(&s_lookup_race_go, memory_order_acquire)) {}
    uint64_t wrong = 0;
    for (uint32_t i = 0; i < s_lookup_race_rounds; i++) {
        wrong += sr_lookup(LOOKUP_SHARED_X) != lookup_shared_x;
        wrong += sr_lookup(LOOKUP_SHARED_Y) != lookup_shared_y;
    }
    atomic_fetch_add_explicit(&s_lookup_race_wrong, wrong, memory_order_relaxed);
    return 0;
}

static uint64_t lookup_race_run(uint32_t rounds) {
    lookup_shared_pair_register();
    s_lookup_race_rounds = rounds;
    atomic_store(&s_lookup_race_go, 0);
    atomic_store(&s_lookup_race_wrong, 0u);
    int started = 0;
#ifdef _WIN32
    HANDLE threads[LOOKUP_RACE_READERS];
    for (int i = 0; i < LOOKUP_RACE_READERS; i++) {
        threads[i] = (HANDLE)_beginthreadex(NULL, 0, lookup_race_reader, NULL, 0, NULL);
        if (threads[i]) started++;
    }
#else
    pthread_t threads[LOOKUP_RACE_READERS];
    for (int i = 0; i < LOOKUP_RACE_READERS; i++)
        if (pthread_create(&threads[started], NULL, lookup_race_reader, NULL) == 0) started++;
#endif
    CHECK(started == LOOKUP_RACE_READERS, "started %d of %d lookup readers", started,
          LOOKUP_RACE_READERS);
    atomic_store_explicit(&s_lookup_race_go, 1, memory_order_release);
#ifdef _WIN32
    for (int i = 0; i < LOOKUP_RACE_READERS; i++) {
        if (!threads[i]) continue;
        WaitForSingleObject(threads[i], INFINITE);
        CloseHandle(threads[i]);
    }
#else
    for (int i = 0; i < started; i++) pthread_join(threads[i], NULL);
#endif
    sr_exec_span_reset();
    return (uint64_t)atomic_load(&s_lookup_race_wrong);
}

static void test_lookup_cache_concurrent_readers(void) {
    const uint32_t rounds = 200000u;
    const uint64_t wrong = lookup_race_run(rounds);
    CHECK(wrong == 0u, "%llu of %llu concurrent lookups returned another address's body",
          (unsigned long long)wrong,
          (unsigned long long)rounds * 2u * LOOKUP_RACE_READERS);
}

static void test_runtime_module_binding_is_the_authority_for_its_range(void) {
    SrModuleBindDetail detail;
    sr_module_code_reset();
    sr_exec_span_reset();
    sr_module_code_register(&k_module_a);
    sr_module_code_register(&k_module_b);
    sr_module_code_register(&k_module_fixed);
    sr_module_code_register(&k_module_unsupported);
    sr_module_code_register(&k_module_a);   /* the same descriptor registers once */
    CHECK(sr_module_code_count() == 4u, "four module descriptors are registered");
    CHECK(sr_module_code_find("OVERLAY_A.PRX") == &k_module_a,
          "module descriptors are found by case-insensitive file name");
    CHECK(sr_module_code_find("overlay_c.prx") == NULL, "an absent module is not found");

    /* A stale fixed-address registration over the same addresses: before any module is
     * bound it is the ordinary owner of its word. */
    own_synthetic_aot_word(MODULE_BASE_LOW + MODULE_STATIC_OFF);
    sr_register(MODULE_BASE_LOW + MODULE_STATIC_OFF, module_static_body);
    /* ...and one where the module's span has bytes but no translated entry. */
    own_synthetic_aot_word(MODULE_BASE_LOW + 0x20u);
    sr_register(MODULE_BASE_LOW + 0x20u, module_static_body);
    CHECK(sr_lookup(MODULE_BASE_LOW + 0x20u) == module_static_body,
          "the static registration is reachable while no module is bound");
    g_module_static_hits = 0;
    Probe before = probe(MODULE_BASE_LOW + MODULE_STATIC_OFF, PROBE_PC, PROBE_RA);
    CHECK(before.body_ran && g_module_static_hits == 1, "an unbound range keeps its static owner");
    CHECK(sr_module_code_fetch_authority(MODULE_BASE_LOW) == -1,
          "no module owns a range before it is bound");

    CHECK(sr_module_code_bind(&k_module_a, MODULE_BASE_LOW, &detail) == SR_MODULE_BIND_OK,
          "module A binds at its loaded base (address 0x%08x)", detail.address);
    CHECK(g_module_a_base == MODULE_BASE_LOW, "binding publishes the base to the generated code");
    g_module_a_entry_hits = g_module_a_second_hits = g_module_static_hits = 0;
    Probe entry = probe(MODULE_BASE_LOW, PROBE_PC, PROBE_RA);
    Probe second = probe(MODULE_BASE_LOW + MODULE_STATIC_OFF, PROBE_PC, PROBE_RA);
    CHECK(entry.body_ran && entry.v0 == 0xa0u && g_module_a_entry_hits == 1,
          "dispatch at base + link address runs the module's translation");
    CHECK(second.body_ran && second.v0 == 0xa1u && g_module_a_second_hits == 1 &&
          g_module_static_hits == 0,
          "the bound module, not the static registration, owns its range");
    CHECK(sr_module_code_fetch_authority(MODULE_BASE_LOW + 0x10u) == 1 &&
          sr_module_code_fetch_authority(MODULE_BASE_LOW + MODULE_GAP_OFF) == 0 &&
          sr_module_code_fetch_authority(MODULE_BASE_LOW + 0x12u) == 0,
          "fetch authority covers exactly the module's aligned span words");
    CHECK(sr_lookup(MODULE_BASE_LOW + MODULE_GAP_OFF) == NULL &&
          !sr_exec_span_owns_fetch(MODULE_BASE_LOW + MODULE_GAP_OFF),
          "an image word outside every span is not executable");
    CHECK(sr_lookup(MODULE_BASE_LOW + 0x20u) == NULL &&
          sr_exec_span_owns_fetch(MODULE_BASE_LOW + 0x20u),
          "a span word with no translated entry is interpreter-owned, never the static body");
    /* A static registration over the image's gap word (+0x80, outside the bound module's
     * span) is no authority there: the bound module decides, and it says no. */
    own_synthetic_aot_word(MODULE_BASE_LOW + MODULE_GAP_OFF);
    CHECK(sr_lookup(MODULE_BASE_LOW + MODULE_GAP_OFF) == NULL &&
          !sr_exec_span_owns_fetch(MODULE_BASE_LOW + MODULE_GAP_OFF),
          "a static span over a bound module's gap word must not own that fetch");
    CHECK(sr_module_code_bind(&k_module_a, MODULE_BASE_LOW, &detail) ==
              SR_MODULE_BIND_OVERLAP && detail.address == MODULE_BASE_LOW,
          "a second image of the same module may not overlap the first");
    CHECK(sr_module_code_bind(&k_module_b, MODULE_BASE_LOW + 0x80u, &detail) ==
              SR_MODULE_BIND_OVERLAP && detail.address == MODULE_BASE_LOW,
          "a second image may not overlap a bound one");

    uint32_t stale_before = sr_stale_entry_count();
    sr_stale_register_block(MODULE_BASE_LOW, 4u, 0x12345678u);
    sr_module_code_unbind(&k_module_a);
    CHECK(sr_stale_entry_count() == stale_before,
          "unbinding forgets the stale-code expectations of the module's range");
    CHECK(!sr_module_code_is_bound(&k_module_a, NULL), "module A is unbound");
    g_module_static_hits = 0;
    Probe after = probe(MODULE_BASE_LOW + MODULE_STATIC_OFF, PROBE_PC, PROBE_RA);
    CHECK(after.body_ran && g_module_static_hits == 1 && g_module_a_second_hits == 1,
          "unbinding hands the range back; the unloaded module's bodies are unreachable");

    /* A different module at the same addresses runs its own translation. */
    CHECK(sr_module_code_bind(&k_module_b, MODULE_BASE_LOW, &detail) == SR_MODULE_BIND_OK,
          "module B binds where module A was");
    g_module_b_hits = 0;
    Probe reused = probe(MODULE_BASE_LOW + MODULE_STATIC_OFF, PROBE_PC, PROBE_RA);
    CHECK(reused.body_ran && reused.v0 == 0xb0u && g_module_b_hits == 1 &&
          g_module_a_second_hits == 1 && g_module_static_hits == 1,
          "address reuse by another module dispatches to that module only");
    sr_module_code_unbind(&k_module_b);

    /* The same translation at a base whose low half is nonzero. */
    CHECK(sr_module_code_bind(&k_module_a, MODULE_BASE_ODD, &detail) == SR_MODULE_BIND_OK &&
          g_module_a_base == MODULE_BASE_ODD,
          "the same translation binds at a base with nonzero low bits");
    Probe moved = probe(MODULE_BASE_ODD + MODULE_STATIC_OFF, PROBE_PC, PROBE_RA);
    CHECK(moved.body_ran && moved.v0 == 0xa1u, "the module runs at its new base");
    sr_module_code_unbind(&k_module_a);

    CHECK(sr_module_code_bind(&k_module_fixed, 0x100u, &detail) == SR_MODULE_BIND_BAD_BASE,
          "a fixed-address translation binds only at its link addresses");
    CHECK(sr_module_code_bind(&k_module_fixed, 0u, &detail) == SR_MODULE_BIND_OK,
          "a fixed-address translation binds at base 0");
    CHECK(!sr_module_code_admits_image(&k_module_fixed) &&
              sr_module_code_bind(&k_module_fixed, 0u, &detail) == SR_MODULE_BIND_ALREADY_BOUND,
          "a fixed-address translation has one address, so it has at most one image");
    Probe fixed = probe(MODULE_FIXED_LINK, PROBE_PC, PROBE_RA);
    CHECK(fixed.body_ran && fixed.v0 == 0xa0u, "a fixed-address module dispatches at its link address");
    sr_module_code_unbind(&k_module_fixed);
    CHECK(sr_module_code_bind(&k_module_unsupported, MODULE_BASE_LOW, &detail) ==
              SR_MODULE_BIND_UNSUPPORTED,
          "a module the build could not translate is refused at bind");
    CHECK(sr_module_code_bind(&k_module_a, 0x0BFFFF80u, &detail) ==
              SR_MODULE_BIND_IMAGE_UNREADABLE && detail.address == 0x0BFFFF80u &&
          sr_module_code_fetch_authority(0x0BFFFF80u) == -1,
          "an image range beyond guest memory is refused and owns nothing");
    CHECK(strcmp(sr_module_bind_result_name(SR_MODULE_BIND_ALREADY_BOUND),
                 "second-instance") == 0,
          "bind results have stable semantic-boundary names");
    CHECK(sr_module_code_fnv1a64("", 0u) == 0xcbf29ce484222325ull &&
          sr_module_code_fnv1a64("a", 1u) == 0xaf63dc4c8601ec8cull,
          "the module identity digest matches the shared FNV-1a/64 vectors");
    sr_module_code_reset();
}

/* #3974: a module loaded twice has two images and one translation. Its bodies name every address
 * of their image through one base variable, so each of these reads that variable, as generated
 * code does, and reports what it held.
 * MUTANT: drop sr_module_enter in dispatch_call_aot -- a body of the second image names the first.
 * MUTANT: drop it in sr_tail_drain_run -- a static tail in the second image does.
 * MUTANT: drop sr_module_leave in dispatch_call_aot -- a caller names the image it called.
 * MUTANT: drop sr_module_bases_swap in sr_aot_return_boundary_stack_swap -- a resumed thread names
 *   the image the thread before it ran in. MUTANT: load 0 instead of first_base there -- a thread
 *   switched out before the second load does. MUTANT: publish the base in sr_module_code_bind for
 *   a second image -- the loading body names the image it loaded. */
#define TWIN_NAME_OFF 0x00u
#define TWIN_CALL_OFF 0x10u
#define TWIN_TAIL_OFF 0x20u
#define TWIN_JUMP_OFF 0x30u
#define TWIN_GAP_OFF  0x50u    /* in the span, with no translated body: the interpreter runs it */
#define TWIN_FIRST    MODULE_BASE_LOW
#define TWIN_SECOND   MODULE_BASE_ODD
#define TWIN_THIRD    0x08A10000u

static uint32_t g_twin_base;
static uint32_t g_twin_before_call, g_twin_after_call;

static void twin_name(CpuState *s) { g_body_hits++; s->r[2] = g_twin_base; s->pc = s->r[31]; }
/* A linked call to $a0, which may lie in the other image. */
static void twin_call(CpuState *s) {
    const uint32_t ra = s->r[31];
    g_body_hits++;
    g_twin_before_call = g_twin_base;
    s->r[31] = g_twin_base + TWIN_CALL_OFF + 8u;
    if (dispatch_call_checked(s, s->r[4], g_twin_base + TWIN_CALL_OFF + 8u)) return;
    g_twin_after_call = g_twin_base;
    s->r[31] = ra;
    s->pc = ra;
}
/* A static tail transfer to a body of the same module, and a computed one to $a0. */
static void twin_tail(CpuState *s) {
    g_body_hits++;
    sr_tail_record(s, g_twin_base + TWIN_NAME_OFF, twin_name, 0u, 0u);
}
static void twin_jump(CpuState *s) {
    g_body_hits++;
    sr_tail_record(s, s->r[4], NULL, 0u, 0u);
}
static const SrModuleFunc k_twin_funcs[] = {
    { TWIN_NAME_OFF, 2u, twin_name }, { TWIN_CALL_OFF, 2u, twin_call },
    { TWIN_TAIL_OFF, 2u, twin_tail }, { TWIN_JUMP_OFF, 2u, twin_jump },
};
static const SrModuleCode k_twin = {
    "twin.prx", 0x200u, NULL, 0x00u, 0x100u, 0x10u, 1u, NULL, &g_twin_base,
    k_twin_funcs, 4u, k_module_spans, 1u, 0u, 0u, NULL, 0u, NULL, 0u,
};

/* Dispatch to `target` with $a0 = `argument`; returns $v0. */
static uint32_t twin_run(uint32_t target, uint32_t argument) {
    CpuState s;
    memset(&s, 0, sizeof s);
    s.pc = PROBE_PC;
    s.r[4] = argument;
    s.r[29] = 0x00400000u;
    s.r[31] = PROBE_RA;
    s.r[2] = 0xdeadbeefu;
    return dispatch_try(&s, target) < 0 ? 0xbadbadbau : s.r[2];
}

static void test_a_module_loaded_twice_runs_in_both_images(void) {
    SrModuleBindDetail detail;
    uint32_t base = 0u;
    sr_module_code_reset();
    sr_exec_span_reset();
    sr_module_code_register(&k_twin);
    CHECK(sr_module_code_bind(&k_twin, TWIN_FIRST, &detail) == SR_MODULE_BIND_OK &&
              sr_module_shared_count == 0u,
          "the first image binds, and one image costs nothing");
    /* A guest thread is switched out while the module still has one image. */
    SrAotReturnBoundaryStack early;
    memset(&early, 0, sizeof early);
    sr_aot_return_boundary_stack_swap(&early);
    CHECK(sr_module_code_admits_image(&k_twin) &&
              sr_module_code_bind(&k_twin, TWIN_SECOND, &detail) == SR_MODULE_BIND_OK &&
              sr_module_shared_count == 1u,
          "the second image binds beside it");
    CHECK(g_twin_base == TWIN_FIRST, "the load leaves the running body in its image (0x%08x)",
          g_twin_base);
    CHECK(sr_lookup(TWIN_FIRST) == twin_name && sr_lookup(TWIN_SECOND) == twin_name &&
              sr_module_code_fetch_authority(TWIN_SECOND + 0x10u) == 1 &&
              sr_module_code_fetch_authority(TWIN_SECOND + MODULE_GAP_OFF) == 0 &&
              sr_exec_span_overlaps(TWIN_FIRST, 4u) && sr_exec_span_overlaps(TWIN_SECOND, 4u),
          "each image dispatches to the module's bodies and owns its own spans");

    static const uint32_t images[2] = { TWIN_FIRST, TWIN_SECOND };
    for (unsigned i = 0; i < 2u; i++) {
        const uint32_t here = images[i], there = images[1u - i];
        CHECK(twin_run(here + TWIN_NAME_OFF, 0u) == here,
              "a body dispatched in the image at 0x%08x names that image", here);
        CHECK(twin_run(here + TWIN_TAIL_OFF, 0u) == here,
              "a static tail in the image at 0x%08x stays in it", here);
        CHECK(twin_run(here + TWIN_JUMP_OFF, there + TWIN_NAME_OFF) == there,
              "a computed tail out of the image at 0x%08x names the other one", here);
        g_twin_before_call = g_twin_after_call = 0u;
        CHECK(twin_run(here + TWIN_CALL_OFF, there + TWIN_NAME_OFF) == there &&
                  g_twin_before_call == here && g_twin_after_call == here,
              "a call from the image at 0x%08x runs in the other one and returns into it "
              "(before 0x%08x, after 0x%08x)", here, g_twin_before_call, g_twin_after_call);
        g_twin_before_call = g_twin_after_call = 0u;
        CHECK(twin_run(here + TWIN_CALL_OFF, there + TWIN_TAIL_OFF) == there &&
                  g_twin_after_call == here,
              "so does a call whose callee tail-transfers");
        /* `j <image>+0`, with its delay slot: the interpreter runs the image's own words. */
        MEM_W32(here + TWIN_GAP_OFF, 0x08000000u | ((here & 0x0FFFFFFFu) >> 2));
        MEM_W32(here + TWIN_GAP_OFF + 4u, 0u);
        CHECK(twin_run(here + TWIN_GAP_OFF, 0u) == here,
              "an interpreted gap of the image at 0x%08x hands on to a body of that image", here);
        CHECK(g_twin_base == TWIN_FIRST, "every entry gives the outer image back (0x%08x)",
              g_twin_base);
    }

    /* The thread of before the second load resumes while another one is inside the second image,
     * then the other one goes on. */
    SrModuleEntry inside = sr_module_enter(TWIN_SECOND + TWIN_CALL_OFF);
    CHECK(g_twin_base == TWIN_SECOND, "a thread enters the second image");
    sr_aot_return_boundary_stack_swap(&early);
    CHECK(g_twin_base == TWIN_FIRST,
          "a thread switched out before the second load resumes in the first image (0x%08x)",
          g_twin_base);
    SrModuleEntry early_inside = sr_module_enter(TWIN_SECOND + TWIN_NAME_OFF);
    sr_module_leave(early_inside);
    sr_aot_return_boundary_stack_swap(&early);
    CHECK(g_twin_base == TWIN_SECOND,
          "the thread that was inside the second image resumes there (0x%08x)", g_twin_base);
    sr_module_leave(inside);
    CHECK(g_twin_base == TWIN_FIRST, "and leaves it for the image it came from");
    sr_aot_return_boundary_stack_destroy(&early);

    /* Unloading either image leaves the other one working, and a later load binds anew. */
    sr_module_code_unbind_at(&k_twin, TWIN_FIRST);
    CHECK(sr_lookup(TWIN_FIRST) == NULL && sr_module_code_is_bound(&k_twin, &base) &&
              base == TWIN_SECOND && twin_run(TWIN_SECOND + TWIN_NAME_OFF, 0u) == TWIN_SECOND,
          "unbinding the first image leaves the second one working (0x%08x)", base);
    CHECK(sr_module_code_bind(&k_twin, TWIN_THIRD, &detail) == SR_MODULE_BIND_OK &&
              twin_run(TWIN_THIRD + TWIN_TAIL_OFF, 0u) == TWIN_THIRD &&
              twin_run(TWIN_SECOND + TWIN_CALL_OFF, TWIN_THIRD + TWIN_NAME_OFF) == TWIN_THIRD &&
              g_twin_after_call == TWIN_SECOND,
          "a third load binds beside the second image");
    sr_module_code_unbind_at(&k_twin, TWIN_SECOND);
    CHECK(sr_lookup(TWIN_SECOND) == NULL && twin_run(TWIN_THIRD + TWIN_NAME_OFF, 0u) == TWIN_THIRD,
          "unbinding the second image leaves the third one working");
    sr_module_code_unbind_at(&k_twin, TWIN_FIRST);
    CHECK(sr_lookup(TWIN_THIRD) == twin_name, "unbinding a base with no image changes nothing");
    sr_module_code_unbind_at(&k_twin, TWIN_THIRD);
    CHECK(!sr_module_code_is_bound(&k_twin, NULL) && sr_lookup(TWIN_THIRD) == NULL &&
              sr_module_code_bind(&k_twin, TWIN_SECOND, &detail) == SR_MODULE_BIND_OK &&
              twin_run(TWIN_SECOND + TWIN_CALL_OFF, TWIN_SECOND + TWIN_NAME_OFF) == TWIN_SECOND &&
              g_twin_after_call == TWIN_SECOND,
          "a module that had two images still names its image when it has one again");
    sr_module_code_reset();
    CHECK(sr_module_shared_count == 0u, "a reset forgets the modules loaded twice");
}

/* The number of modules that can have two images in one run is bounded; the one past it keeps
 * its first image, and its second is refused. */
static void test_modules_loaded_twice_are_bounded(void) {
    static uint32_t bases[SR_MODULE_SHARED_MAX + 1u];
    static char names[SR_MODULE_SHARED_MAX + 1u][16];
    static SrModuleCode codes[SR_MODULE_SHARED_MAX + 1u];
    SrModuleBindDetail detail;
    unsigned second_images = 0u;
    sr_module_code_reset();
    sr_exec_span_reset();
    for (unsigned i = 0; i <= SR_MODULE_SHARED_MAX; i++) {
        snprintf(names[i], sizeof names[i], "twin%u.prx", i);
        codes[i] = k_twin;
        codes[i].name = names[i];
        codes[i].base = &bases[i];
        sr_module_code_register(&codes[i]);
        CHECK(sr_module_code_bind(&codes[i], TWIN_FIRST + i * 0x200u, &detail) == SR_MODULE_BIND_OK,
              "module %u binds its first image", i);
        const SrModuleBindResult second =
            sr_module_code_bind(&codes[i], TWIN_FIRST + i * 0x200u + 0x100u, &detail);
        if (second == SR_MODULE_BIND_OK) second_images++;
        else CHECK(i == SR_MODULE_SHARED_MAX && second == SR_MODULE_BIND_ALREADY_BOUND &&
                       !sr_module_code_admits_image(&codes[i]) &&
                       bases[i] == TWIN_FIRST + i * 0x200u,
                   "only the module past the bound is refused a second image (module %u: %s)", i,
                   sr_module_bind_result_name(second));
    }
    CHECK(second_images == SR_MODULE_SHARED_MAX && sr_module_shared_count == SR_MODULE_SHARED_MAX,
          "%u modules have two images", second_images);
    CHECK(sr_module_code_admits_image(&codes[0]), "a module that had two images may have a third");
    sr_module_code_reset();
}

static void test_late_import_retirement_is_visible_after_warm_dispatch(void) {
    sr_exec_span_reset();
    own_synthetic_aot_word(LATE_EXPORT_A);
    own_synthetic_aot_word(LATE_EXPORT_B);
    /* The caller's import stub remains executable when the exporting module
     * retires. Without stub ownership, sr_lookup's fetch guard masks the alias
     * defect. Unsupported source-owned stub bytes make fallback fail closed. */
    own_synthetic_aot_word(LATE_STUB_A);
    own_synthetic_aot_word(LATE_STUB_B);
    MEM_W32(LATE_STUB_A, 0xffffffffu);
    MEM_W32(LATE_STUB_B, 0xffffffffu);
    sr_register(LATE_EXPORT_A, late_body_a);
    sr_register(LATE_EXPORT_B, late_body_b);
    g_late_export_a = LATE_EXPORT_A;
    g_late_export_b = LATE_EXPORT_B;
    g_late_resolutions = 0u;

    for (unsigned call = 0; call < 2u; call++) {
        Probe p = probe(LATE_STUB_A, PROBE_PC, PROBE_RA);
        CHECK(p.body_ran && p.v0 == 0xa1u && p.pc == PROBE_RA,
              "live late import did not execute its current export");
    }
    Probe neighbor = probe(LATE_STUB_B, PROBE_PC, PROBE_RA);
    CHECK(neighbor.body_ran && neighbor.v0 == 0xb1u,
          "unrelated late-import module failed to warm");
    CHECK(g_late_resolutions == 3u,
          "warm late import bypassed the live registry");
    CHECK(sr_lookup(LATE_STUB_A) == NULL && sr_lookup(LATE_STUB_B) == NULL,
          "late import installed a persistent dispatch alias");

    /* Retired bindings resolve to zero. Repeated attempts must reject without
     * touching guest state, even while the old body is registered. */
    g_late_export_a = 0u;
    for (unsigned retired = 0; retired < 2u; retired++) {
        Probe p = probe(LATE_STUB_A, PROBE_PC, PROBE_RA);
        CHECK(generic_outcome(p, LATE_STUB_A),
              "retired late import executed a stale body or changed guest state");
    }
    neighbor = probe(LATE_STUB_B, PROBE_PC, PROBE_RA);
    CHECK(neighbor.body_ran && neighbor.v0 == 0xb1u,
          "retiring one late import invalidated an unrelated module");

    /* Same-address reload replaces the export's body. KSEG normalization must
     * still select it, and a later remap must follow the new registry answer. */
    sr_register(LATE_EXPORT_A, late_body_reloaded);
    g_late_export_a = LATE_EXPORT_A | 0x80000000u;
    Probe reloaded = probe(LATE_STUB_A, PROBE_PC, PROBE_RA);
    CHECK(reloaded.body_ran && reloaded.v0 == 0xa2u && reloaded.pc == PROBE_RA,
          "same-address late-import reload called the retired body");
    g_late_export_a = LATE_EXPORT_B;
    Probe remapped = probe(LATE_STUB_A, PROBE_PC, PROBE_RA);
    CHECK(remapped.body_ran && remapped.v0 == 0xb1u,
          "late-import remap ignored the current registry answer");

    CpuState s;
    memset(&s, 0, sizeof s);
    s.pc = PROBE_PC;
    s.r[31] = PROBE_RA;
    g_late_export_a = LATE_EXPORT_A;
    CHECK(dispatch_call_try(&s, LATE_STUB_A, PROBE_RA) == SR_GUEST_INTERP_AOT_HANDOFF
          && s.r[2] == 0xa2u && s.pc == PROBE_RA,
          "typed CALL did not resolve the current late export");
    g_late_export_a = 0u;
    s.pc = PROBE_PC;
    CpuState before = s;
    CHECK(dispatch_call_try(&s, LATE_STUB_A, PROBE_RA) < 0
          && memcmp(&s, &before, sizeof s) == 0,
          "typed CALL to a retired late import did not fail closed");
    g_late_export_b = 0u;
    sr_exec_span_reset();
}

static void test_historical_call_target_fails_at_named_boundary(void) {
    CpuState s;
    CpuState before;
    memset(&s, 0, sizeof s);
    s.pc = PROBE_PC;
    s.r[29] = 0x00400000u;
    s.r[31] = PROBE_RA;
    s.r[2] = 0xdeadbeefu;
    before = s;

    int result = dispatch_call_try(&s, 0x33000010u, PROBE_RA);
    CHECK(result == SR_GUEST_INTERP_NOT_EXECUTABLE,
          "historical resource-shaped CALL target must fail at the named "
          "not-executable boundary (got %s)",
          sr_guest_interp_result_name((SrGuestInterpResult)result));
    CHECK(strcmp(dispatch_semantic_boundary_name((SrGuestInterpResult)result),
                 "target-not-executable") == 0,
          "rejected CALL target did not map to the product boundary name");
    CHECK(memcmp(&s, &before, sizeof s) == 0,
          "rejected historical CALL target changed guest state");
}

/* Real hardware does not restore $s0-$s7/$fp for a callee: honoring the ABI is the
 * callee's own job, so every title sees every register write its callee makes. The
 * title-configured restore that one profile used to arm is retired (#363). */
static void test_call_boundary_keeps_callee_register_writes(void) {
    sr_mem_init();
    sr_exec_span_reset();
    own_synthetic_aot_word(ABI_CALL_TARGET);
    sr_register(ABI_CALL_TARGET, synthetic_callee_clobbers_saved_gprs);

    CpuState s;
    memset(&s, 0, sizeof s);
    s.pc = ABI_CALL_SITE;
    for (unsigned reg = 16u; reg <= 23u; reg++)
        s.r[reg] = 0x11110000u + reg;
    s.r[30] = 0x11110030u;

    int result = dispatch_call_try(&s, ABI_CALL_TARGET, ABI_CALL_RESUME);
    CHECK(result == SR_GUEST_INTERP_AOT_HANDOFF,
          "registered synthetic CALL did not complete through AOT (result=%d)", result);
    for (unsigned reg = 16u; reg <= 23u; reg++)
        CHECK(s.r[reg] == 0xcccc0000u + reg,
              "CALL boundary hid the callee's write to r[%u] (got 0x%08x)",
              reg, s.r[reg]);
    CHECK(s.r[30] == 0xcccc0030u,
          "CALL boundary hid the callee's write to fp/s8 (got 0x%08x)", s.r[30]);
    sr_exec_span_reset();
}

/* ---- valid executable AOT miss: production interpreter floor ---------------------- */

static void test_valid_aot_miss_executes_guest_bytes(void) {
    static const uint32_t program[] = {
        0x24081234u, /* addiu t0, zero, 0x1234 */
        0xac880000u, /* sw    t0, 0(a0) */
        0x8c820000u, /* lw    v0, 0(a0) */
        0x03e00008u, /* jr    ra */
        0x24420001u, /* addiu v0, v0, 1 -- return delay slot */
    };
    for (size_t i = 0; i < sizeof program / sizeof program[0]; i++)
        MEM_W32(INTERP_EXEC_START + (uint32_t)(i * 4u), program[i]);
    MEM_W32(INTERP_DATA_ADDR, 0xfeedfaceu);
    const uint64_t watch_before = sr_watch_match_count();

#ifdef SR_HAS_EXEC_SPAN_REGISTRY
    /* The implementation slice must add this explicit contract. Keeping the call
     * conditional lets the exact same source compile and fail on the pre-change tree. */
    sr_exec_span_reset();
    CHECK(sr_exec_span_register(INTERP_EXEC_START, INTERP_EXEC_END),
          "source-owned executable span registration failed");
    own_synthetic_aot_word(PROBE_RA);
#endif

    g_interp_handoff_hits = 0;
    g_interp_handoff_v0 = 0u;
    g_interp_handoff_pc = 0u;
    g_interp_handoff_mem = 0u;
    sr_register(PROBE_RA, interp_handoff_body);

    CpuState s;
    memset(&s, 0, sizeof s);
    s.pc = PROBE_PC;
    s.r[4] = INTERP_DATA_ADDR;
    s.r[29] = 0x00400000u;
    s.r[31] = PROBE_RA;
    s.r[2] = 0xdeadbeefu;

    dispatch(&s, INTERP_EXEC_START);

    CHECK(MEM_R32(INTERP_DATA_ADDR) == 0x00001234u,
          "valid executable miss did not perform the guest store (mem=0x%08x)",
          MEM_R32(INTERP_DATA_ADDR));
    CHECK(sr_watch_match_count() == watch_before + watch_hits(INTERP_DATA_ADDR, 4u),
          "interpreter store did not trigger exactly the SR_WATCH hits its range implies");
    CHECK(s.r[2] == 0x00001235u,
          "valid executable miss did not execute load + return delay slot (v0=0x%08x)",
          s.r[2]);
    CHECK(s.pc == PROBE_RA,
          "interpreted jr-ra did not leave the architectural resume PC at ra "
          "(pc=0x%08x ra=0x%08x)", s.pc, PROBE_RA);
    CHECK(g_interp_handoff_hits == 1,
          "interpreter did not hand control to the registered AOT destination "
          "(hits=%d)", g_interp_handoff_hits);
    CHECK(g_interp_handoff_v0 == 0x00001235u &&
          g_interp_handoff_pc == PROBE_RA &&
          g_interp_handoff_mem == 0x00001234u,
          "AOT handoff observed wrong state (v0=0x%08x pc=0x%08x mem=0x%08x)",
          g_interp_handoff_v0, g_interp_handoff_pc, g_interp_handoff_mem);
    sr_exec_span_reset();
}

/* Failing before: nothing asserted that SR_WATCH armed, and the expected hit counts were 0
 * whenever it had not, so a watch that never armed passed every store-watch check. A run that
 * asks for a watch must get one; a build without the flight recorder has no store watch, and
 * a request for one there is a named failure, not a pass. */
static void test_store_watch_is_armed_when_requested(void) {
    const char *spec = watch_requested();
    if (!spec) return;
#if defined(SR_FLIGHT_RECORDER_LINKED) && !defined(SR_FLIGHT_RECORDER_STANDALONE)
    CHECK(SR_WATCH_ACTIVE(), "SR_WATCH=%s was requested but sr_watch_configure did not arm it", spec);
#else
    CHECK(0, "SR_WATCH=%s was requested but this build has no store watch "
          "(the flight recorder is not linked)", spec);
#endif
}

/* This native body is the source-owned AOT side of the watchpoint regression:
 * codegen emits this same MEM_W32_PC helper for a translated `sw`. */
static void synthetic_aot_watch_body(CpuState *s) {
    (void)s;
    MEM_W32_PC(INTERP_DATA_ADDR, 0x89abcdefu, WATCH_AOT_PC);
}

static void test_aot_store_watch_synthetic_guest(void) {
    const uint64_t watch_before = sr_watch_match_count();
    CpuState s;
    memset(&s, 0, sizeof s);
    synthetic_aot_watch_body(&s);
    CHECK(MEM_R32(INTERP_DATA_ADDR) == 0x89abcdefu,
          "synthetic AOT body did not perform its guest store");
    CHECK(sr_watch_match_count() == watch_before + watch_hits(INTERP_DATA_ADDR, 4u),
          "AOT store did not trigger exactly the SR_WATCH hits its range implies");
}

/* A store to main RAM takes the accessors' inline path unless store instrumentation is armed
 * (recomp.h sr_store_plain). An armed SR_WATCH must still see every such store, of every width,
 * and no store beside the range. memory-watch-selftest arms WATCH_RAM_ADDR:4. */
static void test_ram_store_watch_every_width(void) {
    CHECK(sr_ram_offset(WATCH_RAM_ADDR) < 0x04000000u,
          "WATCH_RAM_ADDR must be main RAM, where the inline store path applies");
    MEM_W32(WATCH_RAM_ADDR, 0u);
    MEM_W32(WATCH_RAM_ADDR + 4u, 0u);
    const uint64_t before = sr_watch_match_count();
    MEM_W8_PC(WATCH_RAM_ADDR + 3u, 0x5au, WATCH_AOT_PC);
    const uint64_t after8 = sr_watch_match_count();
    MEM_W16_PC(WATCH_RAM_ADDR, 0x1234u, WATCH_AOT_PC);
    const uint64_t after16 = sr_watch_match_count();
    MEM_W32_PC(WATCH_RAM_ADDR, 0x89abcdefu, WATCH_AOT_PC);
    const uint64_t after32 = sr_watch_match_count();
    MEM_W32_PC(WATCH_RAM_ADDR + 4u, 0x01020304u, WATCH_AOT_PC);
    const uint64_t after_beside = sr_watch_match_count();
    CHECK(after8 == before + watch_hits(WATCH_RAM_ADDR + 3u, 1u),
          "a byte store to watched RAM went unreported (hits=%llu)",
          (unsigned long long)(after8 - before));
    CHECK(after16 == after8 + watch_hits(WATCH_RAM_ADDR, 2u),
          "a halfword store to watched RAM went unreported (hits=%llu)",
          (unsigned long long)(after16 - after8));
    CHECK(after32 == after16 + watch_hits(WATCH_RAM_ADDR, 4u),
          "a word store to watched RAM went unreported (hits=%llu)",
          (unsigned long long)(after32 - after16));
    CHECK(after_beside == after32 + watch_hits(WATCH_RAM_ADDR + 4u, 4u),
          "a store beside the watched range was reported");
    CHECK(MEM_R32(WATCH_RAM_ADDR) == 0x89abcdefu && MEM_R32(WATCH_RAM_ADDR + 4u) == 0x01020304u,
          "watched RAM stores did not land");
}

/* #2809: a watch hit names the running thread's $ra (r[31]) and $sp (r[29]), the thread, and
 * the bytes the store replaced. Failing before: the hit carried pc, address, value and width
 * only. memory-watch-selftest's second run arms WATCH_RAM_ADDR:4. */
#define WATCH_CONTEXT_RA     0x08804abcu
#define WATCH_CONTEXT_SP     0x09ffe0c0u
#define WATCH_CONTEXT_THREAD 0x0415u

static void test_store_watch_hit_names_its_context(void) {
    if (watch_hits(WATCH_RAM_ADDR, 4u) == 0u) return;
#if !defined(SR_FLIGHT_RECORDER_LINKED) || defined(SR_FLIGHT_RECORDER_STANDALONE)
    return; /* test_store_watch_is_armed_when_requested names this build's failure */
#elif !defined(SR_WATCH_HIT_CONTEXT)
    CHECK(0, "an SR_WATCH hit names no $ra, $sp, thread or old value");
#else
    CpuState cpu;
    memset(&cpu, 0, sizeof cpu);
    cpu.r[31] = WATCH_CONTEXT_RA;
    cpu.r[29] = WATCH_CONTEXT_SP;
    CpuState *saved_cpu = s_cpu;
    const uint32_t saved_uid = g_current_uid;
    s_cpu = &cpu;
    g_current_uid = WATCH_CONTEXT_THREAD;

    MEM_W32(WATCH_RAM_ADDR, 0x11223344u);
    MEM_W16_PC(WATCH_RAM_ADDR + 2u, 0xbeefu, WATCH_AOT_PC);
    SrWatchHit half;
    memset(&half, 0, sizeof half);
    const int have_half = sr_watch_last_hit(&half);

    s_cpu = NULL;
    g_current_uid = 0u;
    MEM_W8_PC(WATCH_RAM_ADDR, 0x5au, WATCH_AOT_PC);
    SrWatchHit byte;
    memset(&byte, 0, sizeof byte);
    const int have_byte = sr_watch_last_hit(&byte);
    s_cpu = saved_cpu;
    g_current_uid = saved_uid;

    CHECK(have_half && half.pc == WATCH_AOT_PC && half.addr == WATCH_RAM_ADDR + 2u &&
          half.value == 0xbeefu && half.width == 2u,
          "the halfword hit lost its store (pc=0x%08x addr=0x%08x val=0x%08x width=%u)",
          half.pc, half.addr, half.value, half.width);
    CHECK(half.has_cpu && half.ra == WATCH_CONTEXT_RA && half.sp == WATCH_CONTEXT_SP,
          "the hit did not name the running thread's $ra and $sp (ra=0x%08x sp=0x%08x)",
          half.ra, half.sp);
    CHECK(half.thread == WATCH_CONTEXT_THREAD, "the hit did not name the thread (0x%x)",
          half.thread);
    /* The word 0x11223344 is little-endian: bytes +2..+3 hold 0x1122. */
    CHECK(half.old_value == 0x1122u, "the hit did not name the replaced bytes (old=0x%08x)",
          half.old_value);
    CHECK(have_byte && byte.addr == WATCH_RAM_ADDR && byte.old_value == 0x44u,
          "the byte hit did not name the replaced byte (old=0x%08x)", byte.old_value);
    CHECK(!byte.has_cpu && byte.ra == 0u && byte.sp == 0u && byte.thread == 0u,
          "a store with no current register file reported registers (ra=0x%08x sp=0x%08x)",
          byte.ra, byte.sp);
    CHECK(MEM_R32(WATCH_RAM_ADDR) == 0xbeef335au, "the watched stores did not land (0x%08x)",
          MEM_R32(WATCH_RAM_ADDR));
#endif
}

/* #2809: a debug command moves an armed watch. The old range falls silent, the new one reports,
 * and a range the watch cannot hold leaves it where it was. */
static void test_store_watch_moves_to_another_range(void) {
    if (watch_hits(WATCH_RAM_ADDR, 4u) == 0u) return;
#if defined(SR_FLIGHT_RECORDER_LINKED) && !defined(SR_FLIGHT_RECORDER_STANDALONE)
    const uint32_t moved = WATCH_RAM_ADDR + 0x40u;
    CHECK(sr_watch_repoint(moved, 4u) == 1, "an armed watch did not move");
    CHECK(sr_watch_repoint(moved, 0u) == -1 && sr_watch_repoint(0xfffffffcu, 8u) == -1,
          "an empty or overflowing range was accepted");
    const uint64_t before = sr_watch_match_count();
    MEM_W32_PC(WATCH_RAM_ADDR, 1u, WATCH_AOT_PC);
    CHECK(sr_watch_match_count() == before, "the watch still reports its old range");
    MEM_W32_PC(moved, 2u, WATCH_AOT_PC);
    CHECK(sr_watch_match_count() == before + 1u, "the watch does not report its new range");
    CHECK(sr_watch_repoint(WATCH_RAM_ADDR, 4u) == 1, "the watch did not move back");
#endif
}

/* The interpreter's `sw` reaches the same context: the production shape runs guest code on the
 * scheduler's register file, so s_cpu is the dispatched state. The first memory-watch-selftest
 * run arms INTERP_DATA_ADDR:4. */
static void test_interpreter_store_watch_hit_names_its_context(void) {
    if (watch_hits(INTERP_DATA_ADDR, 4u) == 0u) return;
#if !defined(SR_FLIGHT_RECORDER_LINKED) || defined(SR_FLIGHT_RECORDER_STANDALONE)
    return;
#elif !defined(SR_WATCH_HIT_CONTEXT)
    CHECK(0, "an interpreted store's SR_WATCH hit names no $ra, $sp, thread or old value");
#else
    static const uint32_t program[] = {
        0x24081234u, /* addiu t0, zero, 0x1234 */
        0xac880000u, /* sw    t0, 0(a0) */
        0x8c820000u, /* lw    v0, 0(a0) */
        0x03e00008u, /* jr    ra */
        0x24420001u, /* addiu v0, v0, 1 -- return delay slot */
    };
    for (size_t i = 0; i < sizeof program / sizeof program[0]; i++)
        MEM_W32(INTERP_EXEC_START + (uint32_t)(i * 4u), program[i]);
    MEM_W32(INTERP_DATA_ADDR, 0xfeedfaceu);
    sr_exec_span_reset();
    CHECK(sr_exec_span_register(INTERP_EXEC_START, INTERP_EXEC_END),
          "source-owned executable span registration failed");
    own_synthetic_aot_word(PROBE_RA);
    g_interp_handoff_hits = 0;
    sr_register(PROBE_RA, interp_handoff_body);

    CpuState s;
    memset(&s, 0, sizeof s);
    s.pc = PROBE_PC;
    s.r[4] = INTERP_DATA_ADDR;
    s.r[29] = WATCH_CONTEXT_SP;
    s.r[31] = PROBE_RA;
    CpuState *saved_cpu = s_cpu;
    const uint32_t saved_uid = g_current_uid;
    s_cpu = &s;
    g_current_uid = WATCH_CONTEXT_THREAD;
    dispatch(&s, INTERP_EXEC_START);
    SrWatchHit hit;
    memset(&hit, 0, sizeof hit);
    const int have = sr_watch_last_hit(&hit);
    s_cpu = saved_cpu;
    g_current_uid = saved_uid;
    sr_exec_span_reset();

    CHECK(have && hit.pc == INTERP_EXEC_START + 4u && hit.addr == INTERP_DATA_ADDR &&
          hit.value == 0x1234u && hit.width == 4u,
          "the interpreted sw hit lost its store (pc=0x%08x addr=0x%08x val=0x%08x)",
          hit.pc, hit.addr, hit.value);
    CHECK(hit.has_cpu && hit.ra == PROBE_RA && hit.sp == WATCH_CONTEXT_SP &&
          hit.thread == WATCH_CONTEXT_THREAD,
          "the interpreted sw hit did not name $ra, $sp and the thread "
          "(ra=0x%08x sp=0x%08x thread=0x%x)", hit.ra, hit.sp, hit.thread);
    CHECK(hit.old_value == 0xfeedfaceu, "the interpreted sw hit did not name the old word "
          "(old=0x%08x)", hit.old_value);
#endif
}

static int g_call_continuation_hits = 0;
static int g_call_outer_handoff_hits = 0;
static uint32_t g_call_ra_after_callee = 0u;

static void call_outer_return_body(CpuState *s) {
    (void)s;
    g_call_outer_handoff_hits++;
}

/* This is an AOT caller-shaped production body. Its continuation is deliberately
 * native C, while the callee is fetched and executed by the production interpreter. */
static void synthetic_aot_call_body(CpuState *s) {
    const uint32_t entry_sp = s->r[29];

    s->r[29] = entry_sp - 16u;
    MEM_W32(s->r[29] + 12u, s->r[31]);
    s->r[2] = 2u;
    s->r[31] = INTERP_CALL_RESUME;
#ifdef SR_HAS_GUEST_CALL_BOUNDARY
    dispatch_call(s, INTERP_CALL_EXEC_START, INTERP_CALL_RESUME);
#else
    /* Failing-before path: the old untyped dispatch lets the interpreter run the
     * native caller continuation from the guest image before returning here. */
    dispatch(s, INTERP_CALL_EXEC_START);
#endif
    g_call_ra_after_callee = s->r[31];

    /* Interior AOT continuation: read the callee's store and perform the caller's
     * one-time tail. The same operations are present in the guest bytes at RESUME
     * so an unbounded interpreter is observably wrong, not merely differently traced. */
    s->r[3] += 0x10u;
    s->r[5] = MEM_R32(s->r[4]);
    s->r[2] += 0x100u;
    s->r[31] = MEM_R32(s->r[29] + 12u);
    s->r[29] += 16u;
    g_call_continuation_hits++;
}

static void test_aot_call_returns_before_native_continuation(void) {
    static const uint32_t program[] = {
        0x27bdfff8u, /* addiu sp, sp, -8       -- callee frame */
        0xafbf0004u, /* sw    ra, 4(sp)        -- preserve call link */
        0x240905a5u, /* addiu t1, zero, 0x5a5  -- caller-saved register */
        0xac890000u, /* sw    t1, 0(a0)        -- cross-tier store */
        0x24420007u, /* addiu v0, v0, 7        -- accumulator */
        0x8fbf0004u, /* lw    ra, 4(sp)        -- restore call link */
        0x27bd0008u, /* addiu sp, sp, 8        -- restore callee frame */
        0x03e00008u, /* jr    ra               -- return */
        0x27ff0004u, /* addiu ra, ra, 4        -- return delay mutates $ra */
        0x24630010u, /* addiu v1, v1, 0x10     -- AOT continuation */
        0x8c850000u, /* lw    a1, 0(a0)        -- AOT reads callee store */
        0x24420100u, /* addiu v0, v0, 0x100    -- AOT continuation */
        0x8fbf000cu, /* lw    ra, 12(sp)       -- restore caller link */
        0x03e00008u, /* jr    ra               -- caller return */
        0x27bd0010u, /* addiu sp, sp, 16       -- caller return delay */
    };
    const uint32_t initial_sp = INTERP_CALL_STACK;

    for (size_t i = 0; i < sizeof program / sizeof program[0]; i++)
        MEM_W32(INTERP_CALL_EXEC_START + (uint32_t)(i * 4u), program[i]);
    MEM_W32(INTERP_CALL_DATA_ADDR, 0u);

    sr_exec_span_reset();
    CHECK(sr_exec_span_register(INTERP_CALL_EXEC_START, INTERP_CALL_EXEC_END),
          "CALL regression executable span registration failed");
    own_synthetic_aot_word(PROBE_RA);
    own_synthetic_aot_word(INTERP_CALLER_AOT_ADDR);
    sr_register(PROBE_RA, call_outer_return_body);
    sr_register(INTERP_CALLER_AOT_ADDR, synthetic_aot_call_body);

    CpuState s;
    memset(&s, 0, sizeof s);
    s.pc = PROBE_PC;
    s.r[4] = INTERP_CALL_DATA_ADDR;
    s.r[29] = initial_sp;
    s.r[31] = PROBE_RA;
    s.r[2] = 0xdeadbeefu;
    s.r[3] = 0u;
    s.r[5] = 0xfeedfaceu;

    g_call_continuation_hits = 0;
    g_call_outer_handoff_hits = 0;
    g_call_ra_after_callee = 0u;
    dispatch(&s, INTERP_CALLER_AOT_ADDR);

    CHECK(g_call_continuation_hits == 1,
          "AOT continuation ran %d times instead of exactly once",
          g_call_continuation_hits);
    CHECK(g_call_outer_handoff_hits == 0,
          "CALL boundary handed the interpreted callee through the native outer return "
          "(%d handoff(s))", g_call_outer_handoff_hits);
    CHECK(MEM_R32(INTERP_CALL_DATA_ADDR) == 0x000005a5u,
          "interpreted CALL callee did not commit its store (mem=0x%08x)",
          MEM_R32(INTERP_CALL_DATA_ADDR));
    CHECK(s.r[5] == 0x000005a5u && s.r[3] == 0x00000010u,
          "AOT continuation observed wrong caller-saved/store state "
          "(a1=0x%08x v1=0x%08x)", s.r[5], s.r[3]);
    CHECK(s.r[2] == 0x00000109u,
          "CALL accumulator ran the wrong number of times (v0=0x%08x)", s.r[2]);
    CHECK(g_call_ra_after_callee == INTERP_CALL_RESUME + 4u,
          "return delay slot did not execute exactly once before boundary handoff "
          "(ra=0x%08x expected=0x%08x)",
          g_call_ra_after_callee, INTERP_CALL_RESUME + 4u);
    CHECK(s.r[29] == initial_sp && s.r[31] == PROBE_RA,
          "CALL frame/outer return state was not restored exactly "
          "(sp=0x%08x ra=0x%08x)", s.r[29], s.r[31]);
    sr_exec_span_reset();
}

static void test_interpreter_tail_transfers_remain_untyped(void) {
    sr_exec_span_reset();
    CHECK(sr_exec_span_register(INTERP_TAIL_EXEC_START, INTERP_TAIL_EXEC_END),
          "tail-transfer executable span registration failed");
    own_synthetic_aot_word(PROBE_RA);
    sr_register(PROBE_RA, call_outer_return_body);

    /* j target; delay slot; target body returns through the seeded outer $ra. */
    MEM_W32(INTERP_TAIL_EXEC_START, 0x08190004u);
    MEM_W32(INTERP_TAIL_EXEC_START + 4u, 0x24030011u);
    MEM_W32(INTERP_TAIL_J_TARGET, 0x24020022u);
    MEM_W32(INTERP_TAIL_J_TARGET + 4u, 0x03e00008u);
    MEM_W32(INTERP_TAIL_J_TARGET + 8u, 0x24000000u); /* addiu zero, zero, 0 */

    CpuState s;
    memset(&s, 0, sizeof s);
    s.pc = PROBE_PC;
    s.r[29] = INTERP_CALL_STACK;
    s.r[31] = PROBE_RA;
    s.r[2] = 0xdeadbeefu;
    g_call_outer_handoff_hits = 0;
    dispatch(&s, INTERP_TAIL_EXEC_START);
    CHECK(s.r[2] == 0x22u && s.r[3] == 0x11u &&
              g_call_outer_handoff_hits == 1,
          "tail j did not execute its delay/target/outer return exactly once "
          "(v0=0x%08x v1=0x%08x handoffs=%d)",
          s.r[2], s.r[3], g_call_outer_handoff_hits);

    /* jr t0 is the computed tail counterpart; it must not inherit CALL semantics. */
    MEM_W32(INTERP_TAIL_JR_ENTRY, 0x01000008u);
    MEM_W32(INTERP_TAIL_JR_ENTRY + 4u, 0x24030033u);
    MEM_W32(INTERP_TAIL_JR_TARGET, 0x24020044u);
    MEM_W32(INTERP_TAIL_JR_TARGET + 4u, 0x03e00008u);
    MEM_W32(INTERP_TAIL_JR_TARGET + 8u, 0x24000000u); /* addiu zero, zero, 0 */

    memset(&s, 0, sizeof s);
    s.pc = PROBE_PC;
    s.r[8] = INTERP_TAIL_JR_TARGET;
    s.r[29] = INTERP_CALL_STACK;
    s.r[31] = PROBE_RA;
    s.r[2] = 0xdeadbeefu;
    g_call_outer_handoff_hits = 0;
    dispatch(&s, INTERP_TAIL_JR_ENTRY);
    CHECK(s.r[2] == 0x44u && s.r[3] == 0x33u &&
              g_call_outer_handoff_hits == 1,
          "tail jr did not execute its delay/target/outer return exactly once "
          "(v0=0x%08x v1=0x%08x handoffs=%d)",
          s.r[2], s.r[3], g_call_outer_handoff_hits);
    sr_exec_span_reset();
}

/* A loop in the interpreter is preempted at its backward edge (#5640). The slice is spent by
 * the loop alone, and the stand-in sr_yield does what another thread would: it writes the word
 * the loop waits for. The loop also gives up after LOOP_LIMIT passes, so an interpreter with no
 * yield point fails here instead of hanging.
 *
 * MUTANT: drop the SR_YIELD_UNPROFILED at the interpreter's transfer -- every loop runs to its
 *   limit. MUTANT: yield on forward transfers too -- the straight run counts yield points.
 * MUTANT: yield only when the target is below the jump (`<`) -- the branch to itself, a wait
 *   for an interrupt, runs to its limit. */
#define INTERP_LOOP_EXEC_START 0x00641000u
#define INTERP_LOOP_FLAG       0x00642000u
enum { LOOP_SLICE = 50, LOOP_LIMIT = 4000 };
static unsigned g_loop_yields;
static uint32_t g_loop_yield_pc;
static void loop_on_yield(CpuState *s) {
    g_loop_yields++;
    g_loop_yield_pc = s->pc;
    if (g_loop_yields > 1u) s->r[8] = 0u;   /* ends a loop whose delay slot does not count */
    MEM_W32(INTERP_LOOP_FLAG, 1u);
    atomic_store_explicit(&sr_timeslice, 1000000, memory_order_relaxed);
}

/* Runs `program` as a linked call that returns at the word after it. */
static CpuState run_yield_program(const uint32_t *program, size_t words, int32_t slice) {
    const uint32_t end = INTERP_LOOP_EXEC_START + 4u * (uint32_t)words;
    sr_exec_span_reset();
    CHECK(sr_exec_span_register(INTERP_LOOP_EXEC_START, end),
          "interpreted loop span registration failed");
    for (size_t i = 0; i < words; i++)
        MEM_W32(INTERP_LOOP_EXEC_START + 4u * (uint32_t)i, program[i]);
    MEM_W32(INTERP_LOOP_FLAG, 0u);
    CpuState s;
    memset(&s, 0, sizeof s);
    s.pc = PROBE_PC;
    s.r[4] = INTERP_LOOP_FLAG;
    s.r[8] = LOOP_LIMIT;
    s.r[9] = INTERP_LOOP_EXEC_START;
    s.r[29] = INTERP_CALL_STACK;
    s.r[31] = end;
    SrGuestInterpCallBoundary boundary;
    memset(&boundary, 0, sizeof boundary);
    boundary.resume_pc = end;
    boundary.entry_sp = INTERP_CALL_STACK;
    SrGuestInterpFault fault;
    g_loop_yields = 0;
    g_loop_yield_pc = 0u;
    g_on_yield = loop_on_yield;
    atomic_store_explicit(&sr_timeslice, slice, memory_order_relaxed);
    sr_sched_on = 1;
    const SrGuestInterpResult result =
        sr_guest_interp_run_with_boundary(&s, INTERP_LOOP_EXEC_START, &boundary, &fault);
    sr_sched_on = 0;
    g_on_yield = NULL;
    CHECK(result == SR_GUEST_INTERP_CALL_RETURN && s.pc == end,
          "the interpreted program returned %s at pc=0x%08x",
          sr_guest_interp_result_name(result), s.pc);
    sr_exec_span_reset();
    return s;
}

static void test_interpreter_loop_edges_are_yield_points(void) {
    /* loop: lw v0, 0(a0); bne v0, zero, end; addiu t0, t0, -1; beq t0, zero, end; nop;
     *       <back edge>; addiu v1, v1, 1
     * end: */
    static const struct { const char *name; uint32_t edge; } edges[] = {
        { "bgtz", 0x1d00fffau },                                              /* bgtz t0, loop */
        { "bnel", 0x5500fffau },                                        /* bnel t0, zero, loop */
        { "j", 0x08000000u | (INTERP_LOOP_EXEC_START >> 2) },                        /* j loop */
        { "jr", 0x01200008u },                                                        /* jr t1 */
    };
    for (size_t i = 0; i < sizeof edges / sizeof edges[0]; i++) {
        const uint32_t program[] = {
            0x8c820000u, 0x14400005u, 0x2508ffffu, 0x11000003u, 0u, edges[i].edge, 0x24630001u,
        };
        const CpuState s = run_yield_program(program, sizeof program / sizeof program[0],
                                             LOOP_SLICE);
        CHECK(g_loop_yields == 1u && g_loop_yield_pc == INTERP_LOOP_EXEC_START,
              "%s loop: %u yields, the last at pc=0x%08x", edges[i].name, g_loop_yields,
              g_loop_yield_pc);
        CHECK(s.r[2] == 1u, "%s loop never saw the word another thread wrote", edges[i].name);
        /* The delay slot ran on every pass, the yielding one included, and one more pass saw
         * the word. */
        CHECK(s.r[3] == LOOP_SLICE && s.r[8] == LOOP_LIMIT - LOOP_SLICE - 1u,
              "%s loop passes: %u, count left %u", edges[i].name, s.r[3], s.r[8]);
    }

    /* A branch to itself. Its delay slot counts, so it ends without a yield point, and a second
     * yield ends it in an interpreter that skips the slot (M5 of test_dispatch_call_boundary):
     * loop: bgtz t0, loop; addiu t0, t0, -1 */
    static const uint32_t self[] = { 0x1d00ffffu, 0x2508ffffu };
    (void)run_yield_program(self, sizeof self / sizeof self[0], LOOP_SLICE);
    CHECK(g_loop_yields == 1u && g_loop_yield_pc == INTERP_LOOP_EXEC_START,
          "a branch to itself: %u yields, the last at pc=0x%08x", g_loop_yields,
          g_loop_yield_pc);

    /* A taken forward branch and a not-taken backward one are no yield points:
     * b +2; nop; addiu v1, zero, 1; bgtz zero, back; nop. */
    static const uint32_t straight[] = { 0x10000002u, 0u, 0x24030001u, 0x1c00fffcu, 0u };
    (void)run_yield_program(straight, sizeof straight / sizeof straight[0], LOOP_SLICE);
    const int32_t left = atomic_load_explicit(&sr_timeslice, memory_order_relaxed);
    CHECK(g_loop_yields == 0u && left == LOOP_SLICE,
          "a straight interpreted run counted %d yield points", LOOP_SLICE - left);
}

static CpuState reject_state(void) {
    CpuState s;
    memset(&s, 0, sizeof s);
    s.pc = PROBE_PC;
    s.r[2] = 0xdeadbeefu;
    s.r[4] = INTERP_DATA_ADDR;
    s.r[29] = 0x00400000u;
    s.r[31] = PROBE_RA;
    return s;
}


/* ---------------------------------------------------------------------------
 * $ra = 0 at the interpreter floor is a null code pointer (#1375).
 *
 * The host used to enter nested guest calls (src/rt/hle.c, src/rt/mpeg.c, the
 * scheduler) with $ra = 0 and relied on the callee being an AOT body whose C
 * epilogue simply returns. An interpreted callee's architectural `jr $ra` then
 * read 0 and stopped as a null code pointer, so the two tiers disagreed. The host
 * now hands every entry SR_HOST_RETURN_PC as a linked call's resume PC
 * (dispatch_from_host; test_host_entries_return_through_the_host_return_address),
 * and a return address of 0 is a null code pointer in both tiers. This record keeps
 * the interpreter's half of that rule.
 * --------------------------------------------------------------------------- */
#define NESTED_RA0_EXEC_START 0x00650000u
#define NESTED_RA0_EXEC_END   (NESTED_RA0_EXEC_START + 0x10u)

static void test_nested_call_ra_zero_cannot_return_from_the_interpreter_floor(void) {
    /* addiu v0, zero, 0x1234 ; jr ra ; nop -- the smallest translated-body shape. */
    static const uint32_t program[] = {
        0x24021234u, /* addiu v0, zero, 0x1234 */
        0x03e00008u, /* jr    ra */
        0x00000000u, /* nop (delay slot) */
        0x00000000u,
    };
    SrGuestInterpFault fault;
    CpuState s;
    SrGuestInterpResult result;
    int dispatch_result;

    for (size_t i = 0; i < sizeof program / sizeof program[0]; i++)
        MEM_W32(NESTED_RA0_EXEC_START + (uint32_t)(i * 4u), program[i]);

    sr_exec_span_reset();
    CHECK(sr_exec_span_register(NESTED_RA0_EXEC_START, NESTED_RA0_EXEC_END),
          "nested-call ra=0 span registration failed");

    /* The state the host used to hand a nested callee: zeroed, a frame $sp,
     * $ra = 0, pc = the entry. */
    memset(&s, 0, sizeof s);
    s.r[29] = 0x09f0fd00u;
    s.r[31] = 0u;
    s.pc = NESTED_RA0_EXEC_START;
    s.vfpuCtrl[0] = 0xe4u; s.vfpuCtrl[1] = 0xe4u;

    result = sr_guest_interp_run(&s, NESTED_RA0_EXEC_START, &fault);
    CHECK(s.r[2] == 0x00001234u,
          "the interpreted nested callee did not execute its body (v0=0x%08x)", s.r[2]);
    CHECK(result != SR_GUEST_INTERP_AOT_HANDOFF && result != SR_GUEST_INTERP_CALL_RETURN,
          "an interpreted callee returned cleanly through $ra=0 (%s)",
          sr_guest_interp_result_name(result));
    CHECK(result == SR_GUEST_INTERP_NULL_CODE_POINTER &&
              fault.pc == NESTED_RA0_EXEC_START + 4u,
          "the floor did not stop at the jr that reads $ra=0 as a null code "
          "pointer (#1375; fault_pc=0x%08x, result=%s)",
          fault.pc, sr_guest_interp_result_name(result));

    /* The same shape through the production dispatch core.  dispatch_try() is
     * used rather than dispatch() because the public wrapper terminates the
     * process on this rejection. */
    memset(&s, 0, sizeof s);
    s.r[29] = 0x09f0fd00u;
    s.r[31] = 0u;
    s.pc = NESTED_RA0_EXEC_START;
    dispatch_result = dispatch_try(&s, NESTED_RA0_EXEC_START);
    CHECK(dispatch_result < 0,
          "the dispatch core accepted an interpreted return through $ra=0 "
          "(result=%d); the public dispatch() wrapper terminates on a negative result",
          dispatch_result);

    /* Control: the identical body with a real return address resumes normally,
     * so the stop is about $ra = 0 and not about the interpreter floor. */
    g_interp_handoff_hits = 0;
    own_synthetic_aot_word(PROBE_RA);
    sr_register(PROBE_RA, interp_handoff_body);
    memset(&s, 0, sizeof s);
    s.r[29] = 0x09f0fd00u;
    s.r[31] = PROBE_RA;
    s.pc = NESTED_RA0_EXEC_START;
    result = sr_guest_interp_run(&s, NESTED_RA0_EXEC_START, &fault);
    CHECK(result == SR_GUEST_INTERP_AOT_HANDOFF && s.pc == PROBE_RA &&
              g_interp_handoff_hits == 1,
          "CONTROL: the same body with a non-zero $ra did not resume at it "
          "(%s, pc=0x%08x, hits=%d)",
          sr_guest_interp_result_name(result), s.pc, g_interp_handoff_hits);

    sr_exec_span_reset();
}

/* The executable's spans, registered out of order and overlapping (the primary image and
 * extra images each register their own, and withdrawn words split them), are searched as a
 * sorted set: every word is owned exactly when some span holds its whole fetch slot, and a
 * word that is not owned is a fetch boundary exactly when some span has start <= pc <= end.
 * A seeded random set checks the same against a linear oracle. */
#define EXEC_SPAN_BASE 0x00700000u
typedef struct { uint32_t start, end; } ExecSpanCase;

static void exec_span_oracle(const ExecSpanCase *spans, size_t count, uint32_t pc,
                             int *owned, int *touched) {
    *owned = 0;
    *touched = 0;
    for (size_t i = 0; i < count; i++) {
        if (pc >= spans[i].start && pc <= spans[i].end) {
            *touched = 1;
            if (pc < spans[i].end && spans[i].end - pc >= 4u) *owned = 1;
        }
    }
}

static void check_exec_spans(const ExecSpanCase *spans, size_t count, uint32_t lo, uint32_t hi,
                             const char *what) {
    sr_exec_span_reset();
    for (size_t i = 0; i < count; i++)
        CHECK(sr_exec_span_register(spans[i].start, spans[i].end),
              "%s: span %zu [0x%08x, 0x%08x) registers", what, i, spans[i].start, spans[i].end);
    int wrong = 0;
    for (uint32_t pc = lo; pc < hi && wrong < 4; pc += 4u) {
        int owned, touched;
        exec_span_oracle(spans, count, pc, &owned, &touched);
        if (sr_exec_span_owns_fetch(pc) != owned) {
            CHECK(0, "%s: 0x%08x owned %d, expected %d", what, pc, !owned, owned);
            wrong++;
            continue;
        }
        if (owned) continue;
        SrGuestInterpFault fault;
        CpuState state = reject_state();
        SrGuestInterpResult result = sr_guest_interp_run(&state, pc, &fault);
        SrGuestInterpResult expected =
            touched ? SR_GUEST_INTERP_FETCH_BOUNDARY : SR_GUEST_INTERP_NOT_EXECUTABLE;
        if (result != expected) {
            CHECK(0, "%s: interpreter fetch at 0x%08x returned %s, expected %s", what, pc,
                  sr_guest_interp_result_name(result), sr_guest_interp_result_name(expected));
            wrong++;
        }
    }
    sr_exec_span_reset();
}

static void test_executable_spans_are_searched(void) {
    const uint32_t b = EXEC_SPAN_BASE;
    /* Out of order; nested; overlapping; one sharing a start; an exact duplicate; one whose
     * end cuts its last word (end - pc < 4); gaps between. */
    const ExecSpanCase fixed[9] = {
        { b + 0x200u, b + 0x240u }, { b + 0x000u, b + 0x100u }, { b + 0x020u, b + 0x040u },
        { b + 0x0f0u, b + 0x180u }, { b + 0x200u, b + 0x210u }, { b + 0x300u, b + 0x306u },
        { b + 0x000u, b + 0x100u }, { b + 0x400u, b + 0x404u }, { b + 0x180u, b + 0x1a0u },
    };
    check_exec_spans(fixed, 9u, b - 0x20u, b + 0x440u, "fixed set");

    /* A long earlier span must still be found behind many later, shorter ones. */
    static ExecSpanCase shadowed[66];
    shadowed[0].start = b;
    shadowed[0].end = b + 0x1000u;
    for (size_t i = 1; i < 66; i++) {
        shadowed[i].start = b + 0x1100u + 0x10u * (uint32_t)(65u - i);
        shadowed[i].end = shadowed[i].start + 8u;
    }
    shadowed[65].start = b + 0x10u;   /* a short span inside the long one */
    shadowed[65].end = b + 0x18u;
    check_exec_spans(shadowed, 66u, b - 0x10u, b + 0x1520u, "a long span behind short ones");

    static ExecSpanCase random_set[200];
    uint32_t x = 0x2564u;
    for (unsigned round = 0; round < 8u; round++) {
        size_t count = 2u + (size_t)(round * 25u);
        for (size_t i = 0; i < count; i++) {
            x = x * 1103515245u + 12345u;
            uint32_t start = b + ((x >> 8) % 0x400u) * 4u;
            x = x * 1103515245u + 12345u;
            uint32_t length = 1u + (x >> 8) % ((round & 1u) ? 0x40u : 0x200u);
            random_set[i].start = start;
            random_set[i].end = start + length;
        }
        char what[32];
        snprintf(what, sizeof what, "random set %u", round);
        check_exec_spans(random_set, count, b - 0x10u, b + 0x1a00u, what);
    }
}

static void test_interpreter_rejects_unowned_and_invalid_fetches(void) {
    SrGuestInterpFault fault;
    CpuState s;
    CpuState before;
    SrGuestInterpResult result;

    /* Valid bytes in mapped RAM are data until an explicit executable span owns them. */
    sr_exec_span_reset();
    MEM_W32(INTERP_REJECT_ADDR, 0x24021234u); /* addiu v0, zero, 0x1234 */
    s = reject_state();
    before = s;
    result = sr_guest_interp_run(&s, INTERP_REJECT_ADDR, &fault);
    CHECK(result == SR_GUEST_INTERP_NOT_EXECUTABLE,
          "mapped unregistered RAM returned %s",
          sr_guest_interp_result_name(result));
    CHECK(memcmp(&s, &before, sizeof s) == 0,
          "mapped unregistered RAM changed CpuState");

    s = reject_state();
    before = s;
    int dispatch_result = dispatch_try(&s, INTERP_REJECT_ADDR);
    CHECK(dispatch_result == SR_GUEST_INTERP_NOT_EXECUTABLE,
          "production dispatch core did not reject mapped unregistered RAM (result=%d)",
          dispatch_result);
    CHECK(memcmp(&s, &before, sizeof s) == 0,
          "production dispatch rejection changed CpuState");

    CHECK(sr_exec_span_register(INTERP_REJECT_ADDR, INTERP_REJECT_ADDR + 8u),
          "misalignment test span registration failed");
    s = reject_state();
    before = s;
    result = sr_guest_interp_run(&s, INTERP_REJECT_ADDR + 2u, &fault);
    CHECK(result == SR_GUEST_INTERP_MISALIGNED_PC,
          "misaligned PC returned %s", sr_guest_interp_result_name(result));
    CHECK(memcmp(&s, &before, sizeof s) == 0,
          "misaligned PC changed CpuState");

    sr_exec_span_reset();
    CHECK(sr_exec_span_register(INTERP_REJECT_ADDR, INTERP_REJECT_ADDR + 2u),
          "incomplete-fetch test span registration failed");
    s = reject_state();
    before = s;
    result = sr_guest_interp_run(&s, INTERP_REJECT_ADDR, &fault);
    CHECK(result == SR_GUEST_INTERP_FETCH_BOUNDARY,
          "incomplete instruction fetch returned %s",
          sr_guest_interp_result_name(result));
    CHECK(memcmp(&s, &before, sizeof s) == 0,
          "incomplete instruction fetch changed CpuState");

    sr_exec_span_reset();
    MEM_W32(INTERP_PARTIAL_AOT_ADDR, 0u);
    CHECK(sr_exec_span_register(
              INTERP_PARTIAL_AOT_ADDR, INTERP_PARTIAL_AOT_ADDR + 2u),
          "partial AOT-fetch test span registration failed");
    sr_register(INTERP_PARTIAL_AOT_ADDR, interp_handoff_body);
    CHECK(sr_lookup(INTERP_PARTIAL_AOT_ADDR) == NULL,
          "AOT lookup accepted a span without one complete instruction");
    g_interp_handoff_hits = 0;
    s = reject_state();
    before = s;
    result = sr_guest_interp_run(&s, INTERP_PARTIAL_AOT_ADDR, &fault);
    CHECK(result == SR_GUEST_INTERP_FETCH_BOUNDARY,
          "registered partial-fetch AOT address returned %s",
          sr_guest_interp_result_name(result));
    CHECK(g_interp_handoff_hits == 0 && memcmp(&s, &before, sizeof s) == 0,
          "partial-fetch AOT rejection ran a body or changed CpuState");

    sr_exec_span_reset();
    CHECK(sr_exec_span_register(INTERP_REJECT_ADDR, INTERP_REJECT_ADDR + 4u),
          "end-boundary test span registration failed");
    s = reject_state();
    before = s;
    result = sr_guest_interp_run(&s, INTERP_REJECT_ADDR + 4u, &fault);
    CHECK(result == SR_GUEST_INTERP_FETCH_BOUNDARY,
          "end-of-span instruction fetch returned %s",
          sr_guest_interp_result_name(result));
    CHECK(memcmp(&s, &before, sizeof s) == 0,
          "end-of-span instruction fetch changed CpuState");

    MEM_W32(INTERP_REJECT_ADDR, 0xfc000000u); /* reserved primary opcode */
    s = reject_state();
    before = s;
    uint32_t data_before = MEM_R32(INTERP_DATA_ADDR);
    result = sr_guest_interp_run(&s, INTERP_REJECT_ADDR, &fault);
    CHECK(result == SR_GUEST_INTERP_UNSUPPORTED,
          "unsupported opcode returned %s", sr_guest_interp_result_name(result));
    CHECK(fault.opcode_valid && fault.pc == INTERP_REJECT_ADDR &&
          fault.opcode == 0xfc000000u,
          "unsupported opcode fault metadata is imprecise "
          "(valid=%d pc=0x%08x op=0x%08x)",
          fault.opcode_valid, fault.pc, fault.opcode);
    CHECK(memcmp(&s, &before, sizeof s) == 0 &&
          MEM_R32(INTERP_DATA_ADDR) == data_before,
          "unsupported opcode applied partial architectural side effects");

    /* AOT address registration selects a tier only after explicit executable
     * ownership. Reach a mapped, registered-but-unowned target after a normal
     * instruction and a delay slot: neither address equality nor mapped RAM may
     * let the native body run. The delay slot remains interpreter-owned. */
    sr_exec_span_reset();
    MEM_W32(INTERP_REJECT_ADDR, 0x24000001u); /* addiu zero, zero, 1 */
    MEM_W32(INTERP_REJECT_ADDR + 4u,
            0x08000000u | ((INTERP_UNOWNED_AOT_ADDR >> 2) & 0x03ffffffu));
    MEM_W32(INTERP_REJECT_ADDR + 8u, 0x24080055u); /* addiu t0, zero, 0x55 (delay) */
    CHECK(sr_exec_span_register(INTERP_REJECT_ADDR, INTERP_REJECT_ADDR + 12u),
          "registered-but-unowned AOT test span registration failed");
    sr_register(INTERP_UNOWNED_AOT_ADDR, interp_handoff_body);
    g_interp_handoff_hits = 0;
    s = reject_state();
    result = sr_guest_interp_run(&s, INTERP_REJECT_ADDR, &fault);
    CHECK(result == SR_GUEST_INTERP_NOT_EXECUTABLE,
          "registered AOT address outside executable ownership returned %s",
          sr_guest_interp_result_name(result));
    CHECK(g_interp_handoff_hits == 0,
          "AOT registration alone authorized execution (hits=%d)",
          g_interp_handoff_hits);
    CHECK(s.r[0] == 0u && s.r[8] == 0x55u && s.pc == INTERP_UNOWNED_AOT_ADDR,
          "interpreter delay/r0/target state is wrong before unowned handoff rejection "
          "(r0=0x%08x t0=0x%08x pc=0x%08x)",
          s.r[0], s.r[8], s.pc);

    s = reject_state();
    before = s;
    result = (SrGuestInterpResult)dispatch_try(&s, INTERP_UNOWNED_AOT_ADDR);
    CHECK(result == SR_GUEST_INTERP_NOT_EXECUTABLE,
          "direct dispatch treated unowned AOT registration as executable (result=%s)",
          sr_guest_interp_result_name(result));
    CHECK(g_interp_handoff_hits == 0 && memcmp(&s, &before, sizeof s) == 0,
          "direct unowned AOT rejection ran a body or changed CpuState");
    sr_exec_span_reset();
}

/* ---- high virtual module: authority without interpreter backing --------------------- */

static void test_high_virtual_module_authority_is_fail_closed(void) {
    SrGuestInterpFault fault;
    CpuState s;
    CpuState before;

    sr_exec_span_reset();

    /* Precondition: this architectural class of span lies outside the flat
     * interpreter arena. A mutant that aliases high addresses onto SR_PHYS
     * arena offsets, or enlarges the arena bound to cover them, fails here. */
    CHECK(!sr_guest_span_readable(INTERP_HIGH_EXEC_START, 4u),
          "precondition broken: 0x%08x is interpreter-readable in this build",
          INTERP_HIGH_EXEC_START);

    /* Structural ownership only: an analyzer-owned span whose bytes are never
     * copied into guest RAM must register, or every build carrying such a
     * module dies in sr_register_all() before guest dispatch. */
    CHECK(sr_exec_span_register(INTERP_HIGH_EXEC_START, INTERP_HIGH_EXEC_END),
          "analyzer-owned out-of-arena executable span was rejected");
    CHECK(sr_exec_span_register(INTERP_HIGH_EXEC_START, INTERP_HIGH_EXEC_END),
          "exact duplicate executable-span registration must stay idempotent");
    CHECK(!sr_exec_span_register(INTERP_HIGH_EXEC_START + 2u, INTERP_HIGH_EXEC_END),
          "misaligned out-of-arena span registration was accepted");

    /* Authority tier: a registered native body inside the owned high span is a
     * lawful dispatch destination. The build-time translation embodies those
     * instructions, so entering it requires ownership, not arena backing. */
    sr_register(INTERP_HIGH_AOT_ADDR, synthetic_body);
    CHECK(sr_lookup(INTERP_HIGH_AOT_ADDR) != NULL,
          "AOT lookup rejected a fully owned registered high-module entry");
    int high_hits_before = g_body_hits;
    Probe p = probe(INTERP_HIGH_AOT_ADDR, PROBE_PC, PROBE_RA);
    CHECK(p.body_ran && p.dispatch_result == SR_GUEST_INTERP_AOT_HANDOFF,
          "owned high-module AOT dispatch did not run its native body "
          "(ran=%d result=%d)", p.body_ran, p.dispatch_result);
    CHECK(g_body_hits == high_hits_before + 1,
          "owned high-module AOT body ran %d times instead of exactly once",
          g_body_hits - high_hits_before);
    CHECK(p.v0 == 0xdeadbeefu && p.pc == PROBE_PC,
          "high-module AOT body disturbed caller state (v0=0x%08x pc=0x%08x)",
          p.v0, p.pc);

    /* Registering an out-of-arena module span must not poison ordinary tiers:
     * startup-equivalent registration survives and low execution keeps working. */
    own_synthetic_aot_word(INTERP_LOW_NEIGHBOR);
    sr_register(INTERP_LOW_NEIGHBOR, synthetic_body);
    Probe low = probe(INTERP_LOW_NEIGHBOR, PROBE_PC, PROBE_RA);
    CHECK(low.body_ran && low.dispatch_result == SR_GUEST_INTERP_AOT_HANDOFF,
          "low execution broke while a high module span was registered "
          "(ran=%d result=%d)", low.body_ran, low.dispatch_result);

    /* Fetch tier: an owned high address with NO registered body and no readable
     * bytes fails closed precisely instead of reading fabricated bytes. */
    s = reject_state();
    before = s;
    int miss_result = dispatch_try(&s, INTERP_HIGH_MISS_ADDR);
    CHECK(miss_result == SR_GUEST_INTERP_MEMORY_FAULT,
          "owned unbacked unregistered fetch returned %s (result=%d)",
          sr_guest_interp_result_name((SrGuestInterpResult)miss_result),
          miss_result);
    CHECK(memcmp(&s, &before, sizeof s) == 0,
          "unbacked fetch rejection changed CpuState");

    s = reject_state();
    SrGuestInterpResult interp_result =
        sr_guest_interp_run(&s, INTERP_HIGH_MISS_ADDR, &fault);
    CHECK(interp_result == SR_GUEST_INTERP_MEMORY_FAULT,
          "interpreter returned %s for an owned unbacked fetch",
          sr_guest_interp_result_name(interp_result));
    CHECK(!fault.opcode_valid && fault.pc == INTERP_HIGH_MISS_ADDR &&
              fault.address == INTERP_HIGH_MISS_ADDR,
          "unbacked-fetch fault metadata is imprecise (valid=%d pc=0x%08x addr=0x%08x)",
          fault.opcode_valid, fault.pc, fault.address);

    /* Current static first-slice union behavior only: exact duplicates are
     * idempotent (asserted above), while a distinct overlapping analyzer span is
     * recorded alongside the first and neither range loses authority. This is
     * not a future module/segment/instance overlap contract. */
    CHECK(sr_exec_span_register(INTERP_HIGH_MISS_ADDR, INTERP_HIGH_EXEC_END),
          "distinct overlapping executable-span registration was rejected");
    CHECK(sr_exec_span_owns_fetch(INTERP_HIGH_MISS_ADDR),
          "complete fetch inside overlapping spans lost ownership");
    CHECK(sr_lookup(INTERP_HIGH_AOT_ADDR) != NULL,
          "overlapping registration invalidated the first span's owner");

    sr_exec_span_reset();
}

/* Drive production dispatch recursion on the same reserved host stack as a guest
 * thread. The preflight must stop new AOT entries with the diagnostic reserve left. */
#define STACK_GUARD_TARGET 0x007c0000u
#define STACK_GUARD_RESUME 0x007c0100u
#define STACK_GUARD_EXPECTED_MARGIN ((size_t)64u << 10)
static SrCoro *g_stack_guard_main;
static int g_stack_guard_result;
static size_t g_stack_guard_remaining;
static unsigned g_stack_guard_calls;

static void stack_guard_recursive_body(CpuState *s) {
    g_stack_guard_calls++;
    int result = dispatch_call_try(s, STACK_GUARD_TARGET, STACK_GUARD_RESUME);
    if (result == SR_GUEST_INTERP_HOST_STACK_EXHAUSTED ||
        result == SR_GUEST_INTERP_HOST_STACK_BOUNDS_UNAVAILABLE) {
        g_stack_guard_result = result;
        if (!sr_coro_stack_remaining(&g_stack_guard_remaining))
            g_stack_guard_remaining = 0;
    }
}

static void stack_guard_coro_body(void *arg) {
    CpuState *s = (CpuState *)arg;
    size_t initial_remaining = 0;
    if (sr_coro_stack_remaining(&initial_remaining))
        g_stack_guard_remaining = initial_remaining;
    (void)dispatch_call_try(s, STACK_GUARD_TARGET, STACK_GUARD_RESUME);
    sr_coro_switch(g_stack_guard_main);
    for (;;) sr_coro_switch(g_stack_guard_main);
}

static int run_host_stack_guard_child(void) {
    g_stack_guard_main = sr_coro_main();
    if (!g_stack_guard_main) return 10;
    CpuState s;
    memset(&s, 0, sizeof s);
    s.pc = 0x00500000u;
    s.r[31] = 0x00500008u;
    g_stack_guard_result = 0;
    g_stack_guard_remaining = 0;
    g_stack_guard_calls = 0;
    own_synthetic_aot_word(STACK_GUARD_TARGET);
    sr_register(STACK_GUARD_TARGET, stack_guard_recursive_body);
    sr_dispatch_host_stack_remaining = sr_coro_stack_remaining;
    sr_sched_on = 1;
    SrCoro *fiber = sr_coro_create(stack_guard_coro_body, &s,
                                   SR_GUEST_CORO_STACK_SIZE);
    if (!fiber) return 11;
    sr_coro_switch(fiber);
    sr_sched_on = 0;
    sr_dispatch_host_stack_remaining = NULL;
    sr_coro_destroy(fiber);
    if (g_stack_guard_result != SR_GUEST_INTERP_HOST_STACK_EXHAUSTED ||
        g_stack_guard_calls == 0 ||
        g_stack_guard_remaining < STACK_GUARD_EXPECTED_MARGIN ||
        g_stack_guard_remaining > SR_GUEST_CORO_STACK_SIZE) {
        fprintf(stderr,
                "stack guard child: result=%d calls=%u remaining=%zu margin=%zu\n",
                g_stack_guard_result, g_stack_guard_calls, g_stack_guard_remaining,
                (size_t)STACK_GUARD_EXPECTED_MARGIN);
        return 12;
    }
    fprintf(stderr,
            "stack guard child: calls=%u remaining=%zu margin=%zu\n",
            g_stack_guard_calls, g_stack_guard_remaining,
            (size_t)STACK_GUARD_EXPECTED_MARGIN);
    return 0;
}

#ifdef _WIN32
#define CHILD_SPAWN_CAP 4096

/* Quote one argument into *out* with the CommandLineToArgvW rule: a run of
 * backslashes is doubled only where it precedes a quote or the closing quote,
 * and every argument is wrapped. Returns the number of wide characters written,
 * or 0 when *cap* cannot hold the result. */
static size_t append_quoted_argument(wchar_t *out, size_t cap, const wchar_t *arg) {
    size_t n = 0;
    size_t backslashes = 0;
    if (cap < 3) return 0;
    out[n++] = L'"';
    for (const wchar_t *p = arg; *p; ++p) {
        if (*p == L'\\') {
            backslashes++;
            continue;
        }
        if (*p == L'"') {
            size_t escapes = backslashes * 2 + 1;
            if (n + escapes + 2 > cap) return 0;
            while (escapes-- > 0) out[n++] = L'\\';
            out[n++] = L'"';
            backslashes = 0;
            continue;
        }
        if (n + backslashes + 2 > cap) return 0;
        while (backslashes-- > 0) out[n++] = L'\\';
        backslashes = 0;
        out[n++] = *p;
    }
    if (n + backslashes * 2 + 2 > cap) return 0;
    while (backslashes-- > 0) {
        out[n++] = L'\\';
        out[n++] = L'\\';
    }
    out[n++] = L'"';
    out[n] = L'\0';
    return n;
}
#endif /* _WIN32 */

/* Respawn this binary as the unregistered-dispatch child and return its exit
 * status, or -1 when it could not be spawned or waited for.
 *
 * Win32 cannot use the CRT's _spawnv() here: it joins argv into the child
 * command line without quoting, so a self path containing a space is re-parsed
 * as two arguments, the flag is lost and the child re-runs this whole matrix
 * sweep instead of the one case the check is about -- while the top level still
 * reports "OK (configuration ...)" and exits 0. The command line is built here
 * with both arguments quoted, and the wait and the exit-code read are checked
 * so a failed wait cannot read as a child status. */
static int run_dispatch_child(const char *self_path, const char *mode) {
#ifdef _WIN32
    wchar_t wide_path[CHILD_SPAWN_CAP];
    wchar_t resolved[CHILD_SPAWN_CAP];
    wchar_t wide_mode[CHILD_SPAWN_CAP];
    wchar_t command[CHILD_SPAWN_CAP];
    /* argv[0] arrives from the CRT as the narrow form of this process's
       command line, so its bytes are the active ANSI code page's, and CP_ACP
       is its inverse. Converting them as UTF-8 instead replaces every
       non-ASCII byte with U+FFFD, GetFullPathNameW then resolves a path that
       names no file, and the child never starts. Measured on this host
       (code page 1252) from a directory whose name holds U+00E9: CP_UTF8 here
       produced "status=-1" and a 1 FAILURE(S) verdict, with CP_ACP none, from
       the same binary and directory. */
    if (MultiByteToWideChar(CP_ACP, 0, self_path, -1, wide_path,
                            CHILD_SPAWN_CAP) <= 0) return -1;
    if (MultiByteToWideChar(CP_ACP, 0, mode, -1, wide_mode,
                            CHILD_SPAWN_CAP) <= 0) return -1;
    /* CreateProcessW is given the program through the command line, and it does
       not resolve every way argv[0] can be spelled: a relative path written with
       forward slashes fails with ERROR_FILE_NOT_FOUND, which is how this binary
       is normally started (the Makefile runs
       build/mygame/dispatch_isolation_selftest_generic.exe). Resolve to the
       absolute native form first. */
    DWORD resolved_length = GetFullPathNameW(wide_path, CHILD_SPAWN_CAP,
                                            resolved, NULL);
    if (resolved_length == 0 || resolved_length >= CHILD_SPAWN_CAP) return -1;
    size_t written = append_quoted_argument(command, CHILD_SPAWN_CAP, resolved);
    if (written == 0) return -1;
    /* The separator belongs between the arguments: without it the two quoted
       arguments parse as one, the program is not found, and CreateProcessW
       fails. */
    if (written + 1 >= CHILD_SPAWN_CAP) return -1;
    command[written++] = L' ';
    if (append_quoted_argument(command + written, CHILD_SPAWN_CAP - written,
                               wide_mode) == 0) return -1;

    STARTUPINFOW startup;
    PROCESS_INFORMATION child;
    ZeroMemory(&startup, sizeof(startup));
    startup.cb = sizeof(startup);
    if (!CreateProcessW(NULL, command, NULL, NULL, TRUE, 0, NULL, NULL,
                        &startup, &child)) {
        return -1;
    }
    DWORD status = 0;
    if (WaitForSingleObject(child.hProcess, INFINITE) != WAIT_OBJECT_0 ||
        !GetExitCodeProcess(child.hProcess, &status)) {
        CloseHandle(child.hThread);
        CloseHandle(child.hProcess);
        return -1;
    }
    CloseHandle(child.hThread);
    CloseHandle(child.hProcess);
    return (int)status;
#else
    pid_t child = fork();
    if (child == 0) {
        execl(self_path, self_path, mode, (char *)NULL);
        _exit(127);
    }
    if (child < 0) return -1;
    int status = 0;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status)) return -1;
    return WEXITSTATUS(status);
#endif
}

static int boot_event_file_names(const char *path, const char *needle);
static void set_boot_event_file(const char *path);

/* The status alone cannot tell this rejection from any other exit(1) in the child, so the
 * child's boot event must name the target-not-executable boundary as well. */
static void test_public_dispatch_wrapper_terminates_rejection(const char *self_path) {
    char event_path[512];
    snprintf(event_path, sizeof event_path, "%s.unregistered-events.txt", self_path);
    remove(event_path);
    set_boot_event_file(event_path);
    int child_status = run_dispatch_child(self_path, "--unregistered-dispatch-child");
    set_boot_event_file("");
    CHECK(child_status == 1,
          "public dispatch wrapper did not terminate an unregistered executable attempt "
          "with status 1 (status=%d)", child_status);
    CHECK(boot_event_file_names(event_path, "boundary=target-not-executable issue=308"),
          "unregistered executable attempt did not stop at the target-not-executable boundary");
    remove(event_path);
}

static void test_host_stack_exhaustion_is_a_named_boundary(const char *self_path) {
    int child_status = run_dispatch_child(self_path, "--host-stack-boundary-child");
    CHECK(child_status == 0,
          "recursive dispatch did not stop at the host-stack boundary with the "
          "production fiber reserve (status=%d)", child_status);
}

/* ---- the retired numbers: inert in every configuration ----------------------------- */

/* Guest addresses that generic dispatch hardcoded before title configuration existed,
 * and that a title manifest then declared until #363 retired each binding. No manifest
 * can declare one now, so every build must treat them as ordinary traffic. */
static void test_retired_bindings_are_inert(void) {
    const uint32_t retired_alias_from = 0x00030950u;
    const uint32_t retired_alias_to   = 0x00030948u;

    {
        /* Register the body the retired alias used to redirect INTO. If dispatch still
         * carried a redirect, this body would run. */
        own_synthetic_aot_word(retired_alias_to);
        sr_register(retired_alias_to, synthetic_body);
        Probe p = probe(retired_alias_from, PROBE_PC, PROBE_RA);
        CHECK(!p.body_ran, "retired tail-call alias 0x%08x still redirects into 0x%08x",
              retired_alias_from, retired_alias_to);
        CHECK(generic_outcome(p, retired_alias_from),
              "retired alias source 0x%08x is not an ordinary dispatch miss "
              "(v0=0x%08x pc=0x%08x)", retired_alias_from, p.v0, p.pc);
    }

    /* Null is a data pointer, never a generic success return. */
    {
        Probe p = probe(0u, PROBE_PC, 0x0003e06cu);
        CHECK(!completed_walk(p), "null target (ra=0x0003e06c) reports completion "
              "in configuration \"%s\"", sr_title_config()->source_id);
        CHECK(generic_outcome(p, 0u), "target 0 at the retired site is not ordinary "
              "null-call policy (v0=0x%08x pc=0x%08x)", p.v0, p.pc);
    }

    /* The retired -1 forced completion: target UINT32_MAX at pc = 0x00292fa0,
     * ra = 0x00047a0c. The runtime no longer reports a dispatch target as a completed
     * walk, so this is an ordinary dispatch miss in every configuration. */
    {
        Probe p = probe(UINT32_MAX, 0x00292fa0u, 0x00047a0cu);
        CHECK(!completed_walk(p), "retired -1 terminator (pc=0x00292fa0 ra=0x00047a0c) still "
              "reports completion in configuration \"%s\"", sr_title_config()->source_id);
        CHECK(generic_outcome(p, UINT32_MAX), "target -1 at the retired site is not an "
              "ordinary dispatch miss (v0=0x%08x pc=0x%08x)", p.v0, p.pc);
    }
}

/* Historical HST-era target shapes are hostile inputs, not dispatch contracts.  This
 * source-owned matrix is deliberately kept outside the title configuration so a broad
 * pattern reintroduced into recomp.c fails immediately. */
static void test_historical_target_shapes_fail_closed(void) {
    static const uint32_t targets[] = {
        0x33000010u, 0x44000010u, 0x55000010u, 0x88000010u,
        0x5b0ca3f8u, 0x27dfcb14u, 0x656a6f72u, 0x32305f34u,
        0x002cf338u, 0x0b000100u, 0x0000100cu, 0xdeadbeefu,
        0u,
    };
    for (size_t i = 0; i < sizeof targets / sizeof targets[0]; ++i) {
        Probe p = probe(targets[i], PROBE_PC, PROBE_RA);
        CHECK(generic_outcome(p, targets[i]),
              "historical/data-looking target 0x%08x was swallowed or advanced "
              "instead of failing closed (result=%d v0=0x%08x pc=0x%08x)",
              targets[i], p.dispatch_result, p.v0, p.pc);
    }
}

/* ---- diagnostic exact hooks are fall-through, never a consume path (#362) ---------- */

/* HFILL (0x0001b584) and FMT_TRACE (0x00018130) are diagnostic entries in
 * g_exact_hooks[]. The pre-revision helpers looked each target up themselves
 * and returned 0 (CONSUMED), so an UNREGISTERED exact key became apparent
 * success while the poisoned v0/pc were left in place. Both directions of the
 * corrected contract are pinned here, in every configuration:
 *   - unregistered key: the diagnostic hook must not bless the dispatch; the
 *     ordinary miss floor rejects it with poisoned state preserved;
 *   - registered key: normal dispatch performs the single authoritative
 *     lookup and executes the body exactly once (a helper that both
 *     self-delegated AND fell through would double-execute here). */
static void test_diagnostic_exact_hooks_never_consume(void) {
    static const uint32_t keys[] = { 0x0001b584u, 0x00018130u };
    sr_mem_init();
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; ++i) {
        uint32_t key = keys[i];

        Probe p = probe(key, PROBE_PC, PROBE_RA);
        CHECK(generic_outcome(p, key),
              "unregistered diagnostic key 0x%08x was consumed as apparent success "
              "by its hook instead of failing closed (result=%d v0=0x%08x pc=0x%08x)",
              key, p.dispatch_result, p.v0, p.pc);

        int before = g_body_hits;
        own_synthetic_aot_word(key);
        sr_register(key, synthetic_body);
        Probe q = probe(key, PROBE_PC, PROBE_RA);
        CHECK(g_body_hits == before + 1,
              "registered diagnostic key 0x%08x must execute its body exactly once "
              "(hits %d -> %d, result=%d)",
              key, before, g_body_hits, q.dispatch_result);
        CHECK(q.body_ran && q.dispatch_result == SR_GUEST_INTERP_AOT_HANDOFF,
              "registered diagnostic key 0x%08x did not complete through normal "
              "dispatch (result=%d ran=%d)",
              key, q.dispatch_result, q.body_ran);
    }
}

/* ---- a fatal transfer raised by an AOT body survives dispatch ----------------------- */

/* A fatal LLE transfer raised by a registered AOT body must not be converted to a
 * successful handoff by the dispatch call path. */
static void test_fatal_aot_flow_survives_dispatch(void) {
    own_synthetic_aot_word(FATAL_AOT_TARGET);
    sr_cpu_lle_set_vectors(0x09000000u, 0x09000000u, 0x09000000u);
    sr_register(FATAL_AOT_TARGET, synthetic_fatal_body);
    CpuState fatal_state;
    memset(&fatal_state, 0, sizeof fatal_state);
    fatal_state.pc = PROBE_PC;
    fatal_state.r[31] = PROBE_RA;
    g_fatal_body_calls = 0u;
    g_fatal_body_fallthroughs = 0u;
    int fatal_result = dispatch_call_try(&fatal_state, FATAL_AOT_TARGET, PROBE_RA);
    CHECK(fatal_result == SR_GUEST_INTERP_FLOW_FATAL,
          "dispatch to 0x%08x swallowed fatal AOT flow (result=%d)",
          FATAL_AOT_TARGET, fatal_result);
    CHECK(g_fatal_body_calls == 1u && g_fatal_body_fallthroughs == 0u,
          "fatal AOT body did not transfer exactly once (calls=%u fallthroughs=%u)",
          g_fatal_body_calls, g_fatal_body_fallthroughs);
    CHECK(fatal_state.flow_kind == SR_FLOW_FATAL &&
              fatal_state.flow_target == 0x09000000u,
          "dispatch changed fatal flow (kind=%u target=0x%08x)",
          fatal_state.flow_kind, fatal_state.flow_target);
    sr_cpu_lle_reset_config();
}

/* ---- this harness is built against the generic configuration ------------------------ */

/* dispatch() reads no title configuration (#363), so this source is built against the
 * generic configuration only: built against a title fixture it would pass while proving
 * nothing about that title. If recomp.c gains a title-configuration read, restore the
 * fixture builds in mk/selftests.mk together with a test of that binding, and re-aim
 * this check. */
static void test_selftest_is_built_generic(void) {
    const SrTitleRuntimeConfig *cfg = sr_title_config();
    CHECK(strcmp(cfg->source_id, "none") == 0 && cfg->valid == 0u,
          "built against title configuration \"%s\" (valid=0x%x); dispatch() reads no "
          "title configuration, so only the generic build means anything here",
          cfg->source_id, cfg->valid);
}

/* ---- TD-27 stale dispatch redirect ------------------------------------------------
 *
 * Synthetic self-modifying program. STALE_EXEC owns a registered AOT body and
 * codegen-shaped translation-time stale records naming the ORIGINAL guest
 * words. After the guest overwrites a word and the invalidate-time check
 * fires, production dispatch must run the NEW bytes through the interpreter;
 * after the bytes are restored and the check runs silent again, dispatch
 * returns to the AOT body. Gate off, every dispatch takes the AOT path
 * (zero behaviour change); that direction is asserted here too. Disjoint
 * from every other fixture range, probe address, and public title fixture
 * family in this file. */
#define STALE_EXEC       0x00650000u
#define STALE_EXEC_END   (STALE_EXEC + 0x0cu)
#define STALE_RESUME     (STALE_EXEC + 0x0cu)
#define STALE_ORIG_IMM   0x1111u
#define STALE_NEW_IMM    0x2222u
#define STALE_AOT_VALUE  0x51a1e000u
#define STALE_ADDIU_V0(imm) (0x24020000u | ((uint32_t)(imm) & 0xffffu))

static int g_stale_aot_hits = 0;

static void stale_aot_body(CpuState *s) {
    g_stale_aot_hits++;
    s->r[2] = STALE_AOT_VALUE;
    s->pc = s->r[31];
}

/* Production-shaped reader: the HLE invalidate handlers read guest memory
 * exactly this way (see h_CacheInvalidateAll in hle.c). */
static int stale_test_mem_read(uint32_t addr, uint32_t *word_out, void *ctx) {
    (void)ctx;
    if (!sr_guest_span_readable(addr, 4u)) {
        return 0;
    }
    *word_out = MEM_R32(addr);
    return 1;
}

static int run_stale_call(CpuState *s) {
    memset(s, 0, sizeof *s);
    s->pc = PROBE_PC;
    s->r[29] = 0x00400000u;
    s->r[31] = STALE_RESUME;
    s->r[2] = 0xdeadbeefu;
    return dispatch_call_try(s, STALE_EXEC, STALE_RESUME);
}

static void test_stale_hook_redirects_to_interpreter(void) {
    const int gate = sr_stale_enabled();
    const uint32_t orig_words[3] = {
        STALE_ADDIU_V0(STALE_ORIG_IMM), 0x03e00008u, 0x00000000u,
    };
    uint32_t bad = 0u, exp = 0u, act = 0u;
    CpuState s;
    int rc;

    sr_stale_reset();
    sr_exec_span_reset();
    MEM_W32(STALE_EXEC, orig_words[0]);
    MEM_W32(STALE_EXEC + 4u, orig_words[1]);
    MEM_W32(STALE_EXEC + 8u, orig_words[2]);
    /* Codegen-shaped registration: entry word plus head-run block. */
    sr_stale_register_word(STALE_EXEC, orig_words[0]);
    sr_stale_register_block(STALE_EXEC, 3u, sr_stale_fnv1a(orig_words, 3u));
    CHECK(sr_exec_span_register(STALE_EXEC, STALE_EXEC_END),
          "stale executable span registration failed");
    sr_register(STALE_EXEC, stale_aot_body);

    /* Pristine: the check is silent, the query is clean, dispatch takes AOT. */
    CHECK(sr_stale_check_range(STALE_EXEC, 12u, stale_test_mem_read, NULL,
                               &bad, &exp, &act) == 0,
          "pristine stale invalidate must be silent");
    CHECK(sr_stale_block_is_stale(STALE_EXEC) == 0,
          "pristine stale block must not be stale");
    g_stale_aot_hits = 0;
    rc = run_stale_call(&s);
    CHECK(rc == SR_GUEST_INTERP_AOT_HANDOFF && g_stale_aot_hits == 1 &&
          s.r[2] == STALE_AOT_VALUE && s.pc == STALE_RESUME,
          "pristine stale dispatch must take the AOT body "
          "(rc=%d hits=%d v0=0x%08x pc=0x%08x)",
          rc, g_stale_aot_hits, s.r[2], s.pc);

    /* Overwrite one guest word, then run the cache op: gate on, the check
     * fires and the interpreted result follows the new bytes while the
     * stale AOT value still names the old ones. Gate off, the check stays
     * silent and dispatch stays on the AOT path. */
    MEM_W32(STALE_EXEC, STALE_ADDIU_V0(STALE_NEW_IMM));
    CHECK(sr_stale_check_range(STALE_EXEC, 12u, stale_test_mem_read, NULL,
                               &bad, &exp, &act) == (gate ? 1 : 0),
          "patched stale invalidate must %s",
          gate ? "fire" : "stay silent");
    CHECK(sr_stale_block_is_stale(STALE_EXEC) == (gate ? 1 : 0),
          "patched stale query must read %s", gate ? "stale" : "clean");
    g_stale_aot_hits = 0;
    rc = run_stale_call(&s);
    if (gate) {
        CHECK(rc == SR_GUEST_INTERP_CALL_RETURN,
              "stale dispatch must return through the interpreter boundary "
              "(rc=%d)", rc);
        CHECK(g_stale_aot_hits == 0,
              "stale dispatch must not enter the AOT body");
        CHECK(s.r[2] == STALE_NEW_IMM && s.pc == STALE_RESUME,
              "stale dispatch must follow the NEW bytes "
              "(v0=0x%08x pc=0x%08x)", s.r[2], s.pc);
        CHECK(s.r[2] != STALE_AOT_VALUE,
              "interpreted result must differ from stale AOT");
    } else {
        CHECK(rc == SR_GUEST_INTERP_AOT_HANDOFF && g_stale_aot_hits == 1 &&
              s.r[2] == STALE_AOT_VALUE,
              "gate off: patched stale dispatch must stay on the AOT path "
              "(rc=%d hits=%d v0=0x%08x)", rc, g_stale_aot_hits, s.r[2]);
    }

    /* Restore the bytes, then run the cache op again: silent, flag cleared,
     * dispatch returns to the AOT path. */
    MEM_W32(STALE_EXEC, orig_words[0]);
    CHECK(sr_stale_check_range(STALE_EXEC, 12u, stale_test_mem_read, NULL,
                               &bad, &exp, &act) == 0,
          "restored stale invalidate must be silent");
    CHECK(sr_stale_block_is_stale(STALE_EXEC) == 0,
          "restored bytes must clear the flag");
    g_stale_aot_hits = 0;
    rc = run_stale_call(&s);
    CHECK(rc == SR_GUEST_INTERP_AOT_HANDOFF && g_stale_aot_hits == 1 &&
          s.r[2] == STALE_AOT_VALUE && s.pc == STALE_RESUME,
          "restored stale dispatch must return to the AOT value "
          "(rc=%d hits=%d v0=0x%08x pc=0x%08x)",
          rc, g_stale_aot_hits, s.r[2], s.pc);

    sr_stale_reset();
    sr_exec_span_reset();
}

/* Portable environment setter for the child cases below; "" removes the variable. */
static void set_env_var(const char *name, const char *value) {
#ifdef _WIN32
    _putenv_s(name, value);
#else
    if (value[0]) setenv(name, value, 1);
    else unsetenv(name);
#endif
}

/* ---- direct dispatch honours the TD-27 stale redirect with the gate armed -----------
 *
 * Runs in a child started with SR_STALE_DETECT=1 (the gate is read once per process):
 * the gate-on direction of the direct-dispatch test above. Returns 0 when every check
 * holds. */
static int run_stale_gate_child(void) {
    if (!sr_stale_enabled()) {
        fprintf(stderr, "stale gate child: SR_STALE_DETECT did not arm the gate\n");
        return 2;
    }
    test_stale_hook_redirects_to_interpreter();
    return g_failures ? 1 : 0;
}

static void test_dispatch_honours_stale_redirect_with_the_gate_armed(const char *self_path) {
    int status = run_dispatch_child(self_path, "--stale-gate-child");
    CHECK(status == 0, "direct dispatch ignored the stale redirect with SR_STALE_DETECT=1 "
          "(child status=%d)", status);
}

/* ---- named stops end the run with status 1, never a host crash ----------------------
 *
 * AGENTS.md: no host crash to signal a gap. An unsupported form (sr_unimplemented) and a
 * raw MIPS syscall (sr_raw_syscall) are named stops like every other boundary in
 * recomp.c: the child prints its line and exits with status 1. abort() instead reads as
 * status 3 on Windows and as a signal (status -1 here) on POSIX hosts. */
static void test_named_stops_exit_instead_of_crashing(const char *self_path) {
    static const char *const modes[] = { "--unimplemented-child", "--raw-syscall-child" };
    for (size_t i = 0; i < sizeof modes / sizeof modes[0]; i++) {
        int status = run_dispatch_child(self_path, modes[i]);
        CHECK(status == 1, "%s did not stop with status 1 (status=%d)", modes[i], status);
    }
}

/* ---- SR_TRACE_PC: only in-window instructions write records -------------------------
 *
 * The child arms a window around TRACE_IN_PC and runs one in-window instruction, then two
 * out of the window, through the production hooks sr_begin_impl/sr_end_impl. The window
 * file must hold exactly the one in-window record: an out-of-window instruction must
 * write nothing, rather than a record labelled with the last in-window pc.
 *
 * The window is the flight recorder's (flight_recorder.c). A build of this file without the
 * recorder gets flight_recorder.h's stand-ins, which never arm a window, so it has nothing to
 * record and says so by name instead of running the cell (tools/test_dispatch_call_boundary.py
 * builds this file that way; the dispatch-isolation-selftest make target links the recorder). */
#define TRACE_IN_PC  0x00651000u
#define TRACE_OUT_PC 0x00652000u

static int run_trace_window_child(const char *self_path) {
    char stream_path[512];
    snprintf(stream_path, sizeof stream_path, "%s.trace-stream.txt", self_path);
    sr_trace_window_configure();
    if (!sr_trace_window_armed() || sr_trace_open(stream_path, "selftest", TRACE_IN_PC) != 0) {
        fprintf(stderr, "trace window child: the window or the trace stream did not open\n");
        return 2;
    }
    CpuState s;
    memset(&s, 0, sizeof s);
    sr_begin_impl(&s, TRACE_IN_PC, STALE_ADDIU_V0(1u));
    s.r[2] = 1u;
    sr_end_impl(&s, 0u, 0);
    sr_begin_impl(&s, TRACE_OUT_PC, STALE_ADDIU_V0(2u));
    s.r[2] = 2u;
    sr_end_impl(&s, 0u, 0);
    sr_begin_impl(&s, TRACE_OUT_PC + 4u, STALE_ADDIU_V0(3u));
    s.r[2] = 3u;
    sr_end_impl(&s, 0u, 0);
    sr_trace_close();
    remove(stream_path);
    return 0;
}

static void test_trace_window_records_only_in_window_instructions(const char *self_path) {
#if !defined(SR_FLIGHT_RECORDER_LINKED) || defined(SR_FLIGHT_RECORDER_STANDALONE)
    (void)self_path;
    fprintf(stderr, "dispatch-isolation-selftest: SKIP the SR_TRACE_PC window cell: this build has "
            "no trace window (the flight recorder is not linked)\n");
#else
    char window_path[512], window[64];
    snprintf(window_path, sizeof window_path, "%s.trace-window.txt", self_path);
    snprintf(window, sizeof window, "0x%08x:0x%08x", TRACE_IN_PC, TRACE_IN_PC + 3u);
    remove(window_path);
    set_env_var("SR_TRACE_PC", window);
    set_env_var("SR_TRACE", window_path);
    int status = run_dispatch_child(self_path, "--trace-window-child");
    set_env_var("SR_TRACE_PC", "");
    set_env_var("SR_TRACE", "");
    CHECK(status == 0, "trace window child failed (status=%d)", status);

    unsigned records = 0u, in_window = 0u;
    char line[4096];
    FILE *fp = fopen(window_path, "rb");
    CHECK(fp != NULL, "trace window file was not written");
    while (fp && fgets(line, sizeof line, fp)) {
        if (line[0] == '#' || line[0] == '\n' || line[0] == '\0') continue;
        records++;
        if (strstr(line, "pc=0x00651000 ") && strstr(line, " r2=0x00000001")) in_window++;
    }
    if (fp) fclose(fp);
    remove(window_path);
    CHECK(records == 1u && in_window == 1u,
          "the window holds %u record(s), %u of them the in-window instruction; "
          "out-of-window instructions must write none", records, in_window);
#endif
}

/* ---- an unwindowed trace that reaches its step limit closes and the run goes on ------
 *
 * AGENTS.md: no deliberate host crash to signal a limit. The child opens a plain trace
 * (no SR_TRACE_PC window), stands at the 50M-step limit and traces one more instruction:
 * the trace must close with a closing comment line, and the child must keep running and
 * exit 0. Before, sr_end_impl called abort() there. */
#define TRACE_CAP_STEPS 50000000ULL

static int run_trace_cap_child(const char *self_path) {
    char path[512];
    snprintf(path, sizeof path, "%s.trace-cap.txt", self_path);
    if (sr_trace_open(path, "selftest", TRACE_IN_PC) != 0) {
        fprintf(stderr, "trace cap child: the trace stream did not open\n");
        return 2;
    }
    s_step = TRACE_CAP_STEPS;   /* white-box: the instruction about to be traced is the last */
    CpuState s;
    memset(&s, 0, sizeof s);
    sr_begin_impl(&s, TRACE_IN_PC, STALE_ADDIU_V0(1u));
    s.r[2] = 1u;
    sr_end_impl(&s, 0u, 0);
    if (sr_trace_active) {
        fprintf(stderr, "trace cap child: the trace stayed open past its step limit\n");
        return 3;
    }
    /* The run goes on untraced. */
    sr_begin_impl(&s, TRACE_IN_PC + 4u, STALE_ADDIU_V0(2u));
    s.r[2] = 2u;
    sr_end_impl(&s, 0u, 0);
    return 0;
}

static void test_trace_step_limit_closes_the_trace(const char *self_path) {
    char path[512], line[4096], last[4096] = "";
    snprintf(path, sizeof path, "%s.trace-cap.txt", self_path);
    remove(path);
    int status = run_dispatch_child(self_path, "--trace-cap-child");
    CHECK(status == 0, "a trace reaching its step limit did not close and keep running "
          "(child status=%d)", status);
    FILE *fp = fopen(path, "rb");
    CHECK(fp != NULL, "the step-limit trace file was not written");
    unsigned records = 0u;
    while (fp && fgets(line, sizeof line, fp)) {
        if (line[0] != '#') records++;
        snprintf(last, sizeof last, "%s", line);
    }
    if (fp) fclose(fp);
    remove(path);
    CHECK(records == 1u && strncmp(last, "# trace closed: ", 16) == 0,
          "the step-limit trace holds %u record(s) and ends with '%s' (expected one record "
          "and the closing comment)", records, last);
}

/* ---- SR_PROFILE: a dispatch credits no block to the stale s->pc ----------------------
 *
 * s->pc at a dispatch is the last return or yield point, not the target, and the entered
 * body's own entry yield counts its entry. Before, the dispatch site's SR_YIELD credited a
 * block to whatever s->pc held, creating a table entry for an unrelated address. */
#define PROFILE_STALE_PC 0x00777000u

static const SrProfEntry *profile_entry_for(uint32_t pc) {
    for (uint32_t i = 0; i < PROF_HASH_SIZE; i++)
        if (g_prof_table[i].used && g_prof_table[i].pc == pc) return &g_prof_table[i];
    return NULL;
}

static void test_dispatch_profiles_no_stale_pc(void) {
    sr_exec_span_reset();
    own_synthetic_aot_word(PROBE_RA);
    sr_register(PROBE_RA, interp_handoff_body);
    memset(g_prof_table, 0, sizeof g_prof_table);
    g_prof_enabled = 1;
    CpuState s;
    memset(&s, 0, sizeof s);
    s.pc = PROFILE_STALE_PC;
    s.r[29] = 0x00400000u;
    s.r[31] = PROBE_RA;
    g_interp_handoff_hits = 0;
    int result = dispatch_try(&s, PROBE_RA);
    g_prof_enabled = 0;
    const SrProfEntry *stale = profile_entry_for(PROFILE_STALE_PC);
    const SrProfEntry *target = profile_entry_for(PROBE_RA);
    CHECK(result == SR_GUEST_INTERP_AOT_HANDOFF && g_interp_handoff_hits == 1,
          "the profiled dispatch did not enter its registered body (result=%d hits=%d)",
          result, g_interp_handoff_hits);
    CHECK(stale == NULL, "a dispatch credited %llu block(s) to the stale s->pc 0x%08x",
          stale ? (unsigned long long)stale->block_count : 0ull, PROFILE_STALE_PC);
    CHECK(target != NULL && target->call_count == 1u && target->block_count == 0u,
          "the dispatched target's profile is calls=%llu blocks=%llu (expected 1 call; its "
          "body's own entry yield counts the block)",
          target ? (unsigned long long)target->call_count : 0ull,
          target ? (unsigned long long)target->block_count : 0ull);
    memset(g_prof_table, 0, sizeof g_prof_table);
    sr_exec_span_reset();
}

/* ---- SR_MEM_WATCH: a store that overlaps a watched range is reported ------------------
 *
 * The match is an overlap of the store's bytes with the range, not a test of its first
 * byte alone: a word store two bytes below the range changes two watched bytes. The watch
 * context logger counts each reported hit at its writer pc. */
#define MEM_WATCH_ADDR 0x08803000u
#define MEM_WATCH_PC   0x00608100u

static void test_mem_watch_reports_overlapping_stores(void) {
    CpuState cpu;
    memset(&cpu, 0, sizeof cpu);
    CpuState *saved_cpu = s_cpu;
    s_cpu = &cpu;
    memset(&g_sr_mem_watches[0], 0, sizeof g_sr_mem_watches[0]);
    g_sr_mem_watches[0].start = MEM_WATCH_ADDR + 2u;
    g_sr_mem_watches[0].end = MEM_WATCH_ADDR + 4u;
    g_sr_mem_watches[0].label = "overlap";
    sr_set_mem_watch_count(1);
    g_sr_mem_watch_context_pc = MEM_WATCH_PC;
    g_sr_mem_watch_context_limit = 16u;
    g_sr_mem_watch_context_count = 0u;
    g_sr_mem_watch_context_fpr = -1;

    MEM_W32_PC(MEM_WATCH_ADDR, 0x11223344u, MEM_WATCH_PC);       /* bytes +0..+3: overlaps */
    const unsigned after_word = g_sr_mem_watch_context_count;
    MEM_W16_PC(MEM_WATCH_ADDR, 0x5566u, MEM_WATCH_PC);           /* bytes +0..+1: beside */
    const unsigned after_low_half = g_sr_mem_watch_context_count;
    MEM_W16_PC(MEM_WATCH_ADDR + 1u, 0x7788u, MEM_WATCH_PC);      /* bytes +1..+2: overlaps */
    const unsigned after_straddle = g_sr_mem_watch_context_count;
    MEM_W8_PC(MEM_WATCH_ADDR + 4u, 0x99u, MEM_WATCH_PC);         /* byte +4: beside */
    const unsigned after_beside = g_sr_mem_watch_context_count;

    sr_set_mem_watch_count(0);
    g_sr_mem_watch_context_pc = 0u;
    g_sr_mem_watch_context_limit = 0u;
    g_sr_mem_watch_context_count = 0u;
    s_cpu = saved_cpu;
    CHECK(after_word == 1u, "a word store over the start of a watched range was not reported");
    CHECK(after_low_half == 1u, "a halfword store beside the watched range was reported");
    CHECK(after_straddle == 2u, "a halfword store straddling the range start was not reported");
    CHECK(after_beside == 2u, "a byte store past the watched range was reported");
}

/* ---- #1375: a null code pointer vs. the offset-0 function of a zero-based image ----
 *
 * The synthetic image is based at 0: its offset-0 function is registered at guest
 * address 0 and owns that word, as a zero-based PRX's first function does. A computed
 * transfer (jalr/jr) whose register holds 0 is a null code pointer and must stop at the
 * transfer, before its link write and delay slot, without entering that function. A
 * static `jal 0` reaches the same function as an ordinary CALL, and the dispatch core
 * still resolves address 0 for static targets. */
#define NULLPTR_EXEC_START 0x00660000u
#define NULLPTR_EXEC_END   (NULLPTR_EXEC_START + 0x40u)
#define NULLPTR_JR_ENTRY   (NULLPTR_EXEC_START + 0x10u)
#define NULLPTR_JAL_ENTRY  (NULLPTR_EXEC_START + 0x20u)

static int g_offset0_hits = 0;
static void offset0_body(CpuState *s) { g_offset0_hits++; s->r[2] = 0x70u; }

static CpuState nullptr_state(uint32_t pc) {
    CpuState s;
    memset(&s, 0, sizeof s);
    s.pc = pc;
    s.r[2] = 0xdeadbeefu;
    s.r[3] = 0xdeadbeefu;
    s.r[29] = INTERP_CALL_STACK;
    s.r[31] = PROBE_RA;
    return s;
}

static int boot_event_file_names(const char *path, const char *needle) {
    char text[4096];
    FILE *events = fopen(path, "rb");
    if (!events) return 0;
    size_t n = fread(text, 1, sizeof text - 1u, events);
    fclose(events);
    text[n] = '\0';
    return strstr(text, needle) != NULL;
}

static void set_boot_event_file(const char *path) {
#ifdef _WIN32
    _putenv_s("SR_BOOT_EVENT_FILE", path);
#else
    if (path[0]) setenv("SR_BOOT_EVENT_FILE", path, 1);
    else unsetenv("SR_BOOT_EVENT_FILE");
#endif
}

/* The stop events in the file: the player names a run's end from them. */
static int boot_event_file_stops(const char *path) {
    static const char stop[] = "BOOT_EVENT phase=stop ";
    char line[256];
    int stops = 0;
    FILE *events = fopen(path, "rb");
    if (!events) return 0;
    while (fgets(line, sizeof line, events)) stops += strncmp(line, stop, sizeof stop - 1u) == 0;
    fclose(events);
    return stops;
}

static void test_null_code_pointer_is_not_the_offset0_function(const char *self_path) {
    sr_mem_init();
    sr_exec_span_reset();
    char event_path[512];
    snprintf(event_path, sizeof event_path, "%s.nullptr-events.txt", self_path);

    /* No code at address 0 yet: a dispatch there is a null code pointer, whatever s->pc
     * holds. A host entry handed a null guest handler seeds s->pc with that 0, which the
     * old "collapsed thread" guard read as lost state: it zeroed Status, terminated the
     * current thread and reported success. It must stop the run by name instead, with
     * the thread and its registers untouched. */
    g_offset0_hits = 0;
    g_thread_stops = 0;
    g_current_uid = 0x0414u;
    CpuState s = nullptr_state(0u);
    s.cop0[SR_CP0_STATUS] = 0x00000001u;
    CpuState before = s;
    remove(event_path);
    set_boot_event_file(event_path);
    int dispatch_result = dispatch_try(&s, 0u);
    set_boot_event_file("");
    g_current_uid = 0u;
    CHECK(dispatch_result == SR_GUEST_INTERP_NULL_CODE_POINTER,
          "a dispatch to address 0 with no code there was not refused as a null code pointer "
          "(result=%d)", dispatch_result);
    CHECK(g_thread_stops == 0 && s.cop0[SR_CP0_STATUS] == before.cop0[SR_CP0_STATUS] &&
              s.r[2] == before.r[2] && s.r[31] == before.r[31],
          "a dispatch to address 0 stopped the current thread or changed its state "
          "(stops=%d status=0x%08x v0=0x%08x)",
          g_thread_stops, s.cop0[SR_CP0_STATUS], s.r[2]);
    CHECK(boot_event_file_names(event_path, "boundary=null-code-pointer issue=1375"),
          "a dispatch to address 0 did not record its boot event naming #1375");
    remove(event_path);

    own_synthetic_aot_word(PROBE_RA);
    sr_register(PROBE_RA, interp_handoff_body);

    /* Address 0 owned by an analyzer span with no native body (an AOT gap on a zero-based
     * image): a dispatch there is no null code pointer. The interpreter floor runs the
     * words at 0 (jr ra ; addiu v0, zero, 0x5a) and hands back to the native resume. */
    CHECK(sr_exec_span_register(0u, 8u), "address-0 executable span registration failed");
    MEM_W32(0u, 0x03e00008u);
    MEM_W32(4u, 0x2402005au);
    g_interp_handoff_hits = 0;
    g_interp_handoff_v0 = 0u;
    s = nullptr_state(PROBE_PC);
    s.r[31] = PROBE_RA;
    const int misses_before = g_miss_count;
    dispatch_result = dispatch_try(&s, 0u);
    /* Guest address 0 is a real miss target here, not the miss table's empty slot. */
    CHECK(g_miss_count == misses_before + 1,
          "the miss at span-owned address 0 was not recorded in the dispatch-miss table "
          "(misses %d -> %d)", misses_before, g_miss_count);
    CHECK(dispatch_result != SR_GUEST_INTERP_NULL_CODE_POINTER,
          "a dispatch to span-owned address 0 with no native body was refused as a null "
          "code pointer");
    CHECK(g_interp_handoff_hits == 1 && g_interp_handoff_v0 == 0x5au,
          "the interpreter did not run span-owned address 0 and resume at its return "
          "(result=%d handoffs=%d v0=0x%08x)",
          dispatch_result, g_interp_handoff_hits, g_interp_handoff_v0);

    own_synthetic_aot_word(0u);
    sr_register(0u, offset0_body);
    CHECK(sr_exec_span_register(NULLPTR_EXEC_START, NULLPTR_EXEC_END),
          "null-code-pointer executable span registration failed");

    /* jalr t9 ; addiu v1, zero, 0x55 */
    MEM_W32(NULLPTR_EXEC_START, 0x0320f809u);
    MEM_W32(NULLPTR_EXEC_START + 4u, 0x24030055u);
    /* jr t0 ; addiu v1, zero, 0x66 */
    MEM_W32(NULLPTR_JR_ENTRY, 0x01000008u);
    MEM_W32(NULLPTR_JR_ENTRY + 4u, 0x24030066u);
    /* jal 0 ; nop ; addiu v0, v0, 1 ; jr t1 ; nop */
    MEM_W32(NULLPTR_JAL_ENTRY, 0x0c000000u);
    MEM_W32(NULLPTR_JAL_ENTRY + 4u, 0x00000000u);
    MEM_W32(NULLPTR_JAL_ENTRY + 8u, 0x24420001u);
    MEM_W32(NULLPTR_JAL_ENTRY + 12u, 0x01200008u);
    MEM_W32(NULLPTR_JAL_ENTRY + 16u, 0x00000000u);

    /* The static path the null rule must leave alone: address 0 resolves to the
     * offset-0 function, and a static CALL of it runs that function. */
    CHECK(sr_lookup(0u) == offset0_body, "address 0 does not resolve to the offset-0 function");
    g_offset0_hits = 0;
    s = nullptr_state(PROBE_PC);
    CHECK(dispatch_call_try(&s, 0u, PROBE_RA) == SR_GUEST_INTERP_AOT_HANDOFF &&
              g_offset0_hits == 1 && s.r[2] == 0x70u,
          "a static CALL to address 0 did not run the offset-0 function (hits=%d v0=0x%08x)",
          g_offset0_hits, s.r[2]);

    /* Interpreted jalr through a null register: stops before its link and slot. */
    SrGuestInterpFault fault;
    g_offset0_hits = 0;
    s = nullptr_state(NULLPTR_EXEC_START);
    s.r[25] = 0u;
    SrGuestInterpResult result = sr_guest_interp_run(&s, NULLPTR_EXEC_START, &fault);
    CHECK(result == SR_GUEST_INTERP_NULL_CODE_POINTER && fault.pc == NULLPTR_EXEC_START,
          "null jalr was not refused as a null code pointer at the jalr "
          "(result=%s fault_pc=0x%08x)", sr_guest_interp_result_name(result), fault.pc);
    CHECK(g_offset0_hits == 0, "null jalr entered the offset-0 function");
    CHECK(s.r[31] == PROBE_RA && s.r[3] == 0xdeadbeefu,
          "null jalr applied its link write or delay slot (ra=0x%08x v1=0x%08x)",
          s.r[31], s.r[3]);

    /* A static jal 0 from interpreted code is not a code pointer, so the null rule
     * must not claim it. The interpreter seeds s->pc with the CALL's target, 0, and the
     * dispatch core must not read that as a collapsed thread either: the offset-0
     * function runs, the interpreted caller resumes after the call (v0 + 1) and leaves
     * through `jr t1`, and the current thread and its Status are untouched. */
    g_offset0_hits = 0;
    g_interp_handoff_hits = 0;
    g_interp_handoff_v0 = 0u;
    g_thread_stops = 0;
    g_current_uid = 0x0414u;
    s = nullptr_state(NULLPTR_JAL_ENTRY);
    s.r[9] = PROBE_RA;
    s.cop0[SR_CP0_STATUS] = 0x00000001u;
    result = sr_guest_interp_run(&s, NULLPTR_JAL_ENTRY, &fault);
    g_current_uid = 0u;
    CHECK(result != SR_GUEST_INTERP_NULL_CODE_POINTER,
          "static jal 0 from interpreted code was refused as a null code pointer");
    CHECK(result == SR_GUEST_INTERP_AOT_HANDOFF && g_offset0_hits == 1 &&
              g_interp_handoff_hits == 1 && g_interp_handoff_v0 == 0x71u,
          "static jal 0 from interpreted code did not run the offset-0 function and resume "
          "its caller (result=%s hits=%d handoffs=%d v0=0x%08x)",
          sr_guest_interp_result_name(result), g_offset0_hits, g_interp_handoff_hits,
          g_interp_handoff_v0);
    CHECK(g_thread_stops == 0 && s.cop0[SR_CP0_STATUS] == 0x00000001u,
          "static jal 0 from interpreted code was treated as a collapsed thread "
          "(stops=%d status=0x%08x)", g_thread_stops, s.cop0[SR_CP0_STATUS]);

    /* Interpreted jr through a null register, through the production dispatch core:
     * the named boundary and its event line. */
    remove(event_path);
    set_boot_event_file(event_path);
    g_offset0_hits = 0;
    s = nullptr_state(PROBE_PC);
    s.r[8] = 0u;
    before = s;
    dispatch_result = dispatch_try(&s, NULLPTR_JR_ENTRY);
    set_boot_event_file("");
    CHECK(dispatch_result == SR_GUEST_INTERP_NULL_CODE_POINTER && g_offset0_hits == 0,
          "null jr did not stop the dispatch core as a null code pointer "
          "(result=%d hits=%d)", dispatch_result, g_offset0_hits);
    CHECK(s.r[3] == before.r[3] && s.r[2] == before.r[2],
          "null jr ran its delay slot or fabricated a result");
    CHECK(strcmp(dispatch_semantic_boundary_name((SrGuestInterpResult)dispatch_result),
                 "null-code-pointer") == 0,
          "null code pointer did not map to its product boundary name");
    CHECK(boot_event_file_names(event_path, "boundary=null-code-pointer issue=1375"),
          "null code pointer stop did not record its boot event naming #1375");
    remove(event_path);

    /* Generated code's check: a nonzero pointer passes, and 0 ends the process. */
    SR_CODE_POINTER(&s, PROBE_RA, NULLPTR_EXEC_START);
    remove(event_path);
    set_boot_event_file(event_path);
    int child_status = run_dispatch_child(self_path, "--null-code-pointer-child");
    set_boot_event_file("");
    CHECK(child_status == 1,
          "generated-code null code pointer check did not stop the run with status 1 "
          "(status=%d)", child_status);
    CHECK(boot_event_file_names(event_path, "boundary=null-code-pointer issue=1375"),
          "generated-code null code pointer stop did not record its boot event naming #1375");

    /* #363: a zero-based image's generated data access. An address past the PSP's unmapped
     * range passes, and a null base plus a field offset ends the process by name. */
    CHECK(sr_null_page_checked(SR_PSP_UNMAPPED_END, __func__) == SR_PSP_UNMAPPED_END,
          "the first mapped address did not pass the null-page guard");
    remove(event_path);
    set_boot_event_file(event_path);
    child_status = run_dispatch_child(self_path, "--null-data-pointer-child");
    set_boot_event_file("");
    CHECK(child_status == 1,
          "generated-code null data pointer check did not stop the run with status 1 "
          "(status=%d)", child_status);
    CHECK(boot_event_file_names(event_path, "boundary=null-data-pointer issue=363"),
          "null data pointer stop did not record its boot event naming #363");
    /* A native fill or copy standing in for a translated loop: an empty span at a null base
     * touches nothing and passes, and any other stops before a byte moves. */
    CHECK(sr_null_span_checked(0u, 0u, __func__) == 0u,
          "an empty span at a null base did not pass the null-page guard");
    remove(event_path);
    set_boot_event_file(event_path);
    child_status = run_dispatch_child(self_path, "--null-data-span-child");
    set_boot_event_file("");
    CHECK(child_status == 1,
          "generated-code null span check did not stop the run with status 1 "
          "(status=%d)", child_status);
    CHECK(boot_event_file_names(event_path, "boundary=null-data-pointer issue=363"),
          "null span stop did not record its boot event naming #363");

    sr_exec_span_reset();
}

/* ---- #1375: the host return address, null entries, and dispatch normalizations ------
 *
 * The host enters guest code as a linked call that returns to SR_HOST_RETURN_PC
 * (dispatch_from_host), never with $ra = 0. A body's `jr $ra` back to the host is that
 * call's return in both tiers, including after a TAIL step into interpreted code, and a
 * return address of 0 is the same null code pointer in both. A guest callback of 0 stops
 * before any guest code runs, and no dispatch normalization turns a nonzero target into
 * address 0 -- on this zero-based layout each would otherwise run the offset-0 function. */
#define HOSTRET_AOT_ENTRY    0x00670000u
#define HOSTRET_STRAY_ENTRY  0x00670010u
#define HOSTRET_TAIL_ENTRY   0x00670020u
#define HOSTRET_CALLER_ENTRY 0x00670030u
#define HOSTRET_EXEC_START   0x00670100u
#define HOSTRET_INTERP       (HOSTRET_EXEC_START + 0x00u)  /* addiu v0, zero, 0x1234 ; jr ra ; nop */
#define HOSTRET_INTERP_RET   (HOSTRET_EXEC_START + 0x10u)  /* jr ra ; nop */
#define HOSTRET_CALL_PC      (HOSTRET_EXEC_START + 0x20u)  /* the caller's jal (its bytes are not run) */
#define HOSTRET_RESUME       (HOSTRET_CALL_PC + 8u)        /* addiu v1, v1, 1 ; jr t1 ; nop */
#define HOSTRET_PAST_ENTRY   0x00670040u
/* #2016: release a frame and return to the resume PC in t3: addiu sp, sp, 0x10 ;
 * addu ra, t3, zero ; jr ra ; nop */
#define HOSTRET_PAST_INTERP  (HOSTRET_EXEC_START + 0x40u)
/* The outer caller's site: jal HOSTRET_INTERP_RET ; nop. Only the recursive check runs it. */
#define HOSTRET_OUTER_CALL_PC (HOSTRET_EXEC_START + 0x50u)
#define HOSTRET_OUTER_RESUME (HOSTRET_OUTER_CALL_PC + 8u)   /* addiu v1, v1, 0x100 ; jr t1 ; nop */
/* #5913: an interpreted caller of the stray body: jal HOSTRET_STRAY_ENTRY ; nop. */
#define HOSTRET_STRAY_CALL_PC (HOSTRET_EXEC_START + 0x70u)
/* #5913: an interpreted caller of a native body with a frame: jal HOSTRET_FRAME_ENTRY ; nop.
 * Its callee returns past the span or to code that stops: HOSTRET_FRAME_BAD (no instruction),
 * HOSTRET_FRAME_NULL (jr zero ; nop) or HOSTRET_PAST_INTERP.
 * HOSTRET_LOST_CALL_PC calls a native body that loses its call: jal HOSTRET_LOST_ENTRY ; nop. */
#define HOSTRET_FRAME_ENTRY   0x00670050u
#define HOSTRET_LOST_ENTRY    0x00670060u
#define HOSTRET_FRAME_CALL_PC (HOSTRET_EXEC_START + 0x80u)
#define HOSTRET_FRAME_BAD     (HOSTRET_EXEC_START + 0x90u)
#define HOSTRET_FRAME_NULL    (HOSTRET_EXEC_START + 0xa0u)
#define HOSTRET_LOST_CALL_PC  (HOSTRET_EXEC_START + 0xb0u)
#define HOSTRET_EXEC_END      (HOSTRET_EXEC_START + 0xc0u)

static void hostret_aot_body(CpuState *s) {
    s->r[2] = 0x11u;
    SR_AOT_RETURN_CAPTURE(s, s->r[31]);
}

static void hostret_stray_body(CpuState *s) {
    SR_AOT_RETURN_CAPTURE(s, PROBE_RA);
}

/* A native caller with a stack frame, whose callee returns to an address that is no live call's
 * resume. The frame is live again there, so the interpreted caller's boundary runs that address as
 * the frame's continuation (sr_aot_return_boundary_end, unwinding 3), which stops. */
static uint32_t hostret_frame_target;

static void hostret_frame_body(CpuState *s) {
    s->r[29] -= 0x10u;
    s->r[31] = HOSTRET_RESUME;
    if (sr_aot_return_boundary_begin(s, HOSTRET_RESUME, HOSTRET_CALL_PC, 1u)) return;
    SR_AOT_RETURN_CAPTURE(s, hostret_frame_target);
    if (sr_aot_return_boundary_end(s)) return;
    s->r[3] += 1u;
}

/* A body that ends its caller's boundary: that end is AOT_RETURN_TRACKING_CORRUPT, whose fatal
 * flow records no stop of its own. */
static void hostret_lost_body(CpuState *s) {
    (void)sr_aot_return_boundary_end(s);
}

/* A computed TAIL transfer out of a native body (emit_tail_transfer, resume form). */
static void hostret_tail_body(CpuState *s) {
    sr_tail_record(s, HOSTRET_INTERP, NULL, 0u, 0u);
}

static void hostret_callee_body(CpuState *s) {
    sr_tail_record(s, HOSTRET_INTERP_RET, NULL, 0u, 0u);
}

/* The generated shape of a direct jal (emit_checked_body_call): the link, the boundary, the
 * callee and its drain, the end check, then the caller's native continuation, which counts
 * its runs in v1. */
static void hostret_caller_body(CpuState *s) {
    const uint32_t caller_ra = s->r[31];
    s->r[31] = HOSTRET_RESUME;
    if (sr_aot_return_boundary_begin(s, HOSTRET_RESUME, HOSTRET_CALL_PC, 1u)) return;
    hostret_callee_body(s);
    SR_TAIL_DRAIN(s);
    if (sr_aot_return_boundary_end(s)) return;
    s->r[3] += 1u;
    s->r[31] = caller_ra;
    SR_AOT_RETURN_CAPTURE(s, s->r[31]);
}

/* #2016: O calls C, C lowers $sp and calls D, and D TAIL-steps into interpreted code that
 * releases C's frame and returns to O's resume PC, past C. Both calls have the generated
 * shape of a direct jal. C's continuation adds 1 to v1 and O's adds 0x10; the interpreted
 * bytes at O's resume add 0x100 and hand off to t1's native body, which counts its runs. */
static void hostret_past_d_body(CpuState *s) {
    sr_tail_record(s, HOSTRET_PAST_INTERP, NULL, 0u, 0u);
}

static void hostret_past_c_body(CpuState *s) {
    s->r[29] -= 0x10u;
    s->r[31] = HOSTRET_RESUME;
    if (sr_aot_return_boundary_begin(s, HOSTRET_RESUME, HOSTRET_CALL_PC, 1u)) return;
    hostret_past_d_body(s);
    SR_TAIL_DRAIN(s);
    if (sr_aot_return_boundary_end(s)) return;
    s->r[3] += 1u;
}

static void hostret_past_o_body(CpuState *s) {
    const uint32_t caller_ra = s->r[31];
    s->r[31] = HOSTRET_OUTER_RESUME;
    if (sr_aot_return_boundary_begin(s, HOSTRET_OUTER_RESUME, HOSTRET_OUTER_CALL_PC, 1u)) return;
    hostret_past_c_body(s);
    SR_TAIL_DRAIN(s);
    if (sr_aot_return_boundary_end(s)) return;
    s->r[3] += 0x10u;
    s->r[31] = caller_ra;
    SR_AOT_RETURN_CAPTURE(s, s->r[31]);
}

static void hostret_setup(void) {
    sr_exec_span_reset();
    own_synthetic_aot_word(HOSTRET_AOT_ENTRY);
    own_synthetic_aot_word(HOSTRET_STRAY_ENTRY);
    own_synthetic_aot_word(HOSTRET_TAIL_ENTRY);
    own_synthetic_aot_word(HOSTRET_CALLER_ENTRY);
    own_synthetic_aot_word(HOSTRET_PAST_ENTRY);
    own_synthetic_aot_word(HOSTRET_FRAME_ENTRY);
    own_synthetic_aot_word(HOSTRET_LOST_ENTRY);
    own_synthetic_aot_word(PROBE_RA);
    sr_register(HOSTRET_AOT_ENTRY, hostret_aot_body);
    sr_register(HOSTRET_STRAY_ENTRY, hostret_stray_body);
    sr_register(HOSTRET_TAIL_ENTRY, hostret_tail_body);
    sr_register(HOSTRET_CALLER_ENTRY, hostret_caller_body);
    sr_register(HOSTRET_PAST_ENTRY, hostret_past_o_body);
    sr_register(HOSTRET_FRAME_ENTRY, hostret_frame_body);
    sr_register(HOSTRET_LOST_ENTRY, hostret_lost_body);
    sr_register(PROBE_RA, interp_handoff_body);
    MEM_W32(HOSTRET_INTERP, 0x24021234u);
    MEM_W32(HOSTRET_INTERP + 4u, 0x03e00008u);
    MEM_W32(HOSTRET_INTERP + 8u, 0x00000000u);
    MEM_W32(HOSTRET_INTERP_RET, 0x03e00008u);
    MEM_W32(HOSTRET_INTERP_RET + 4u, 0x00000000u);
    MEM_W32(HOSTRET_RESUME, 0x24630001u);
    MEM_W32(HOSTRET_RESUME + 4u, 0x01200008u);
    MEM_W32(HOSTRET_RESUME + 8u, 0x00000000u);
    MEM_W32(HOSTRET_PAST_INTERP, 0x27bd0010u);
    MEM_W32(HOSTRET_PAST_INTERP + 4u, 0x0160f821u);
    MEM_W32(HOSTRET_PAST_INTERP + 8u, 0x03e00008u);
    MEM_W32(HOSTRET_PAST_INTERP + 12u, 0x00000000u);
    MEM_W32(HOSTRET_OUTER_CALL_PC, 0x0c000000u | ((HOSTRET_INTERP_RET >> 2) & 0x03ffffffu));
    MEM_W32(HOSTRET_OUTER_CALL_PC + 4u, 0x00000000u);
    MEM_W32(HOSTRET_OUTER_RESUME, 0x24630100u);
    MEM_W32(HOSTRET_OUTER_RESUME + 4u, 0x01200008u);
    MEM_W32(HOSTRET_OUTER_RESUME + 8u, 0x00000000u);
    MEM_W32(HOSTRET_STRAY_CALL_PC, 0x0c000000u | ((HOSTRET_STRAY_ENTRY >> 2) & 0x03ffffffu));
    MEM_W32(HOSTRET_STRAY_CALL_PC + 4u, 0x00000000u);
    MEM_W32(HOSTRET_FRAME_CALL_PC, 0x0c000000u | ((HOSTRET_FRAME_ENTRY >> 2) & 0x03ffffffu));
    MEM_W32(HOSTRET_FRAME_CALL_PC + 4u, 0x00000000u);
    MEM_W32(HOSTRET_FRAME_BAD, 0xffffffffu);
    MEM_W32(HOSTRET_FRAME_NULL, 0x00000008u);
    MEM_W32(HOSTRET_FRAME_NULL + 4u, 0x00000000u);
    MEM_W32(HOSTRET_LOST_CALL_PC, 0x0c000000u | ((HOSTRET_LOST_ENTRY >> 2) & 0x03ffffffu));
    MEM_W32(HOSTRET_LOST_CALL_PC + 4u, 0x00000000u);
    CHECK(sr_exec_span_register(HOSTRET_EXEC_START, HOSTRET_EXEC_END),
          "host-return executable span registration failed");
}

static CpuState hostret_state(void) {
    CpuState s = nullptr_state(PROBE_PC);
    s.r[2] = 0u;
    s.r[3] = 0u;
    s.r[9] = PROBE_RA;
    s.r[31] = SR_HOST_RETURN_PC;
    return s;
}

/* Child: a host entry whose native body TAIL-steps into interpreted code that returns. */
static int run_host_tail_return_child(void) {
    hostret_setup();
    CpuState s = hostret_state();
    dispatch_from_host(&s, HOSTRET_TAIL_ENTRY);
    return s.r[2] == 0x1234u && s.flow_kind == SR_FLOW_NONE &&
           sr_aot_return_boundary_top == NULL ? 0 : 98;
}

/* The stops of the linked-call tracking itself. Each native body breaks the tracking one way and
 * goes on as a generated body does. */
#define TRACKING_AOT_ENTRY  0x00672000u   /* 0x10 apart, in tracking_stops' order */
#define TRACKING_EXEC_START 0x00672100u   /* 0x10 apart: jal the body ; nop */

/* A call ends that nothing began: its caller's record is gone at the caller's own end. */
static void tracking_lost_body(CpuState *s) {
    s->pc = s->r[31];
    (void)sr_aot_return_boundary_end(s);
}

/* The record on top belongs to another CPU state. */
static void tracking_other_state_body(CpuState *s) {
    static CpuState other;
    CHECK(!sr_aot_return_boundary_begin(&other, PROBE_RA, PROBE_PC, 1u), "the call did not begin");
    (void)sr_aot_return_boundary_end(s);
}

/* A callback ends the interrupted code's call. */
static void tracking_scope_pop_body(CpuState *s) {
    SrAotReturnBoundaryScope scope;
    sr_aot_return_boundary_scope_begin(&scope);
    (void)sr_aot_return_boundary_end(s);
    (void)sr_aot_return_boundary_scope_end(s, &scope, "synthetic callback");
}

/* A callback returns with a call of its own still open. */
static void tracking_scope_corrupt_body(CpuState *s) {
    SrAotReturnBoundaryScope scope;
    sr_aot_return_boundary_scope_begin(&scope);
    CHECK(!sr_aot_return_boundary_begin(s, PROBE_RA, PROBE_PC, 1u), "the call did not begin");
    (void)sr_aot_return_boundary_scope_end(s, &scope, "synthetic callback");
}

/* A full record stack that cannot grow: twice its capacity is past any allocation. The enclosing
 * call then misses the record the stop discarded, which is the same stop. */
static void tracking_unavailable_body(CpuState *s) {
    SrAotReturnBoundaryStack full = { 0 };
    full.depth = full.capacity = SIZE_MAX / 2u + 1u;
    sr_aot_return_boundary_stack_swap(&full);
    CHECK(sr_aot_return_boundary_begin(s, PROBE_RA, PROBE_PC, 1u), "a full record stack grew");
    CHECK(sr_aot_return_boundary_end(s), "the enclosing call went on after a stop");
    sr_aot_return_boundary_stack_swap(&full);
}

static const struct {
    RecompFn body;
    const char *event;
} tracking_stops[] = {
    { tracking_lost_body, "boundary=aot-return-tracking-corrupt issue=1034\n" },
    { tracking_other_state_body, "boundary=aot-return-tracking-corrupt issue=1034\n" },
    { tracking_scope_pop_body, "boundary=aot-return-scope-pop issue=1034\n" },
    { tracking_scope_corrupt_body, "boundary=aot-return-scope-corrupt issue=1034\n" },
    { tracking_unavailable_body, "boundary=aot-return-tracking-unavailable issue=1034\n" },
};

/* The stop events in the file, and whether the first one ends in `want`. */
static int tracking_stop_events(const char *path, const char *want, int *first_is) {
    static const char stop[] = "BOOT_EVENT phase=stop reason=semantic-boundary ";
    char line[256];
    int stops = 0;
    *first_is = 0;
    FILE *events = fopen(path, "rb");
    if (!events) return 0;
    while (fgets(line, sizeof line, events)) {
        if (strncmp(line, stop, sizeof stop - 1u) != 0) continue;
        if (stops++ == 0) *first_is = strcmp(line + sizeof stop - 1u, want) == 0;
    }
    fclose(events);
    return stops;
}

enum { TRACKING_STOPS = sizeof tracking_stops / sizeof tracking_stops[0] };

/* Child: stop n under a translated host entry, or under an interpreted jal (n + TRACKING_STOPS).
 * The run ends with status 1, here or where the interpreter's call finds the fatal flow. */
static int run_tracking_stop_child(uint32_t n) {
    sr_exec_span_reset();
    for (uint32_t i = 0; i < TRACKING_STOPS; i++) {
        const uint32_t entry = TRACKING_AOT_ENTRY + i * 0x10u;
        own_synthetic_aot_word(entry);
        sr_register(entry, tracking_stops[i].body);
        MEM_W32(TRACKING_EXEC_START + i * 0x10u, 0x0c000000u | ((entry >> 2) & 0x03ffffffu));
        MEM_W32(TRACKING_EXEC_START + i * 0x10u + 4u, 0x00000000u);
    }
    if (!sr_exec_span_register(TRACKING_EXEC_START, TRACKING_EXEC_START + TRACKING_STOPS * 0x10u))
        return 97;
    CpuState s = nullptr_state(PROBE_PC);
    s.r[31] = SR_HOST_RETURN_PC;
    const int result = n >= TRACKING_STOPS
        ? dispatch_try(&s, TRACKING_EXEC_START + (n - TRACKING_STOPS) * 0x10u)
        : dispatch_call_try(&s, TRACKING_AOT_ENTRY + n * 0x10u, SR_HOST_RETURN_PC);
    return result == SR_GUEST_INTERP_FLOW_FATAL && s.flow_kind == SR_FLOW_FATAL &&
           g_failures == 0 ? 1 : 98;
}

static void test_tracking_stops_reach_the_launcher_by_name(const char *self_path) {
    char event_path[512];
    snprintf(event_path, sizeof event_path, "%s.tracking-events.txt", self_path);
    for (uint32_t i = 0; i < 2u * TRACKING_STOPS; i++) {
        const int interpreted = i >= TRACKING_STOPS;
        const char *event = tracking_stops[i % TRACKING_STOPS].event;
        char mode[40];
        snprintf(mode, sizeof mode, "--tracking-stop-child=%u", (unsigned)i);
        remove(event_path);
        set_boot_event_file(event_path);
        const int child = run_dispatch_child(self_path, mode);
        set_boot_event_file("");
        int first_is = 0;
        const int stops = tracking_stop_events(event_path, event, &first_is);
        /* The first event is the stop's name. An interpreted caller's dispatch may add its own. */
        CHECK(child == 1 && first_is && (interpreted || stops == 1),
              "stop %u under %s caller: status=%d, %d stop event(s), the first is%s %s",
              (unsigned)(i % TRACKING_STOPS), interpreted ? "an interpreted" : "a translated",
              child, stops, first_is ? "" : " not", event);
    }

    /* A resume that finds another body than its frame names. */
    remove(event_path);
    set_boot_event_file(event_path);
    const int child_status = run_dispatch_child(self_path, "--resume-fault-child");
    set_boot_event_file("");
    int first_is = 0;
    const int stops = tracking_stop_events(event_path, "boundary=resume-fault issue=2172\n",
                                           &first_is);
    CHECK(child_status == 1 && stops == 1 && first_is,
          "a resume fault was not recorded by name (status=%d stops=%d)", child_status, stops);
    remove(event_path);
}

static void test_host_entries_return_through_the_host_return_address(const char *self_path) {
    sr_mem_init();
    hostret_setup();
    char event_path[512];
    snprintf(event_path, sizeof event_path, "%s.hostret-events.txt", self_path);

    /* The host return address names no code, even with address 0 executable. */
    own_synthetic_aot_word(0u);
    sr_register(0u, offset0_body);
    CHECK(sr_lookup(SR_HOST_RETURN_PC) == NULL && !sr_exec_span_owns_fetch(SR_HOST_RETURN_PC) &&
              !sr_exec_span_owns_fetch(SR_PHYS(SR_HOST_RETURN_PC)),
          "SR_HOST_RETURN_PC resolves to guest code");

    /* Native body: `jr $ra` to the host is the host entry's return. */
    CpuState s = hostret_state();
    int result = dispatch_call_try(&s, HOSTRET_AOT_ENTRY, SR_HOST_RETURN_PC);
    CHECK(result >= 0 && s.r[2] == 0x11u && s.flow_kind == SR_FLOW_NONE &&
              sr_aot_return_boundary_top == NULL,
          "a native host-entered body did not return to the host (result=%d v0=0x%08x flow=%u)",
          result, s.r[2], s.flow_kind);

    /* A native body that returns anywhere but the host is the named mismatch. */
    s = hostret_state();
    result = dispatch_call_try(&s, HOSTRET_STRAY_ENTRY, SR_HOST_RETURN_PC);
    CHECK(result < 0 && s.flow_kind == SR_FLOW_FATAL && sr_aot_return_boundary_top == NULL,
          "a host-entered body that returned past the host was accepted (result=%d flow=%u)",
          result, s.flow_kind);
    sr_cpu_clear_flow(&s);

    /* #5913: the same bad return under an interpreted caller is one stop with one name. The
     * interpreter hands the fatal flow on, and its dispatch recorded that as a second stop,
     * invalid-control-flow, which was the name left at the end. */
    remove(event_path);
    set_boot_event_file(event_path);
    s = hostret_state();
    result = dispatch_try(&s, HOSTRET_STRAY_CALL_PC);
    CHECK(result == SR_GUEST_INTERP_FLOW_FATAL && s.flow_kind == SR_FLOW_FATAL &&
              s.flow_target == PROBE_RA && sr_aot_return_boundary_top == NULL,
          "a bad return under an interpreted caller did not stop (result=%d flow=%u target=0x%08x)",
          result, s.flow_kind, s.flow_target);
    CHECK(boot_event_file_stops(event_path) == 1 &&
              boot_event_file_names(event_path, "boundary=aot-return-target-mismatch issue=1034"),
          "one bad return recorded %d stops", boot_event_file_stops(event_path));
    /* Two separate stops are both seen, the second one with the same target too. */
    sr_cpu_clear_flow(&s);
    s = hostret_state();
    result = dispatch_try(&s, HOSTRET_STRAY_CALL_PC);
    CHECK(result < 0 && boot_event_file_stops(event_path) == 2,
          "a second, separate bad return left %d stops", boot_event_file_stops(event_path));
    sr_cpu_clear_flow(&s);
    /* And a stop of another kind after a named one keeps its own name. */
    s = hostret_state();
    result = dispatch_try(&s, HOSTRET_EXEC_END + 0x100u);
    set_boot_event_file("");
    CHECK(result == SR_GUEST_INTERP_NOT_EXECUTABLE && boot_event_file_stops(event_path) == 3 &&
              boot_event_file_names(event_path, "boundary=target-not-executable issue=308"),
          "a later stop was not recorded under its own name (result=%d stops=%d)", result,
          boot_event_file_stops(event_path));
    remove(event_path);

    /* A native caller with a frame: the bad return runs the frame's continuation, which stops and
     * names the stop before the fatal flow goes on to the interpreted caller. That is one stop too. */
    static const struct { uint32_t target, flow_target; const char *event; } frame_stops[] = {
        { HOSTRET_EXEC_END + 0x100u, HOSTRET_EXEC_END + 0x100u,
          "boundary=target-not-executable issue=308" },
        { HOSTRET_FRAME_BAD, HOSTRET_FRAME_BAD, "boundary=unsupported-interpreter-form issue=308" },
        { HOSTRET_FRAME_NULL, HOSTRET_FRAME_NULL, "boundary=null-code-pointer issue=" },
    };
    for (size_t i = 0; i < sizeof frame_stops / sizeof frame_stops[0]; i++) {
        hostret_frame_target = frame_stops[i].target;
        set_boot_event_file(event_path);
        s = hostret_state();
        /* A live call around it all, which must not go on after the stop. */
        CHECK(!sr_aot_return_boundary_begin(&s, HOSTRET_OUTER_RESUME, HOSTRET_OUTER_CALL_PC, 1u),
              "the enclosing call did not begin");
        result = dispatch_try(&s, HOSTRET_FRAME_CALL_PC);
        CHECK(sr_aot_return_boundary_end(&s), "the enclosing call went on after a stop");
        set_boot_event_file("");
        CHECK(result == SR_GUEST_INTERP_FLOW_FATAL && s.flow_kind == SR_FLOW_FATAL &&
                  s.flow_target == frame_stops[i].flow_target && s.r[3] == 0u &&
                  sr_aot_return_boundary_top == NULL,
              "a bad return into a live frame did not stop (target=0x%08x result=%d flow=%u "
              "flow_target=0x%08x)",
              hostret_frame_target, result, s.flow_kind, s.flow_target);
        CHECK(boot_event_file_stops(event_path) == 1 &&
                  boot_event_file_names(event_path, frame_stops[i].event),
              "a bad return into a live frame recorded %d stops, not one with %s",
              boot_event_file_stops(event_path), frame_stops[i].event);
        sr_cpu_clear_flow(&s);
        remove(event_path);
    }
    /* #4301: a continuation that returns past its own call, to where the live call around it all
     * resumes, is no stop: a cleanup pad returns so through _Unwind_Resume. The frames in between
     * end and that call goes on. Before, the record of the call whose frame ran was gone meanwhile,
     * and this return was an aot-return-target-mismatch. */
    hostret_frame_target = HOSTRET_PAST_INTERP;
    set_boot_event_file(event_path);
    s = hostret_state();
    s.r[11] = HOSTRET_OUTER_RESUME;
    const uint32_t enclosing_sp = s.r[29];
    CHECK(!sr_aot_return_boundary_begin(&s, HOSTRET_OUTER_RESUME, HOSTRET_OUTER_CALL_PC, 1u),
          "the enclosing call did not begin");
    result = dispatch_try(&s, HOSTRET_FRAME_CALL_PC);
    const int goes_on = !sr_aot_return_boundary_end(&s);
    set_boot_event_file("");
    CHECK(result == SR_GUEST_INTERP_CALL_RETURN && goes_on && s.flow_kind == SR_FLOW_NONE &&
              s.r[3] == 0u && s.r[29] == enclosing_sp && sr_aot_return_boundary_top == NULL,
          "a return out of a live frame did not reach the enclosing call (result=%d goes_on=%d "
          "flow=%u sp=0x%08x)", result, goes_on, s.flow_kind, s.r[29]);
    CHECK(boot_event_file_stops(event_path) == 0, "a good return recorded %d stops",
          boot_event_file_stops(event_path));
    remove(event_path);
    /* A later flow with another target is recorded once, under its own name and not the last. */
    set_boot_event_file(event_path);
    s = hostret_state();
    result = dispatch_try(&s, HOSTRET_LOST_CALL_PC);
    set_boot_event_file("");
    CHECK(result == SR_GUEST_INTERP_FLOW_FATAL && s.flow_target == HOSTRET_LOST_ENTRY &&
              boot_event_file_stops(event_path) == 1 &&
              boot_event_file_names(event_path,
                                    "boundary=aot-return-tracking-corrupt issue=1034"),
          "a lost call was not recorded once under its own name (result=%d stops=%d)", result,
          boot_event_file_stops(event_path));
    sr_cpu_clear_flow(&s);
    remove(event_path);

    /* Interpreted body (an AOT gap at the entry): the same return, at the call boundary. */
    s = hostret_state();
    result = dispatch_call_try(&s, HOSTRET_INTERP, SR_HOST_RETURN_PC);
    CHECK(result == SR_GUEST_INTERP_CALL_RETURN && s.r[2] == 0x1234u &&
              s.pc == SR_HOST_RETURN_PC,
          "an interpreted host-entered body did not return to the host (result=%d v0=0x%08x "
          "pc=0x%08x)", result, s.r[2], s.pc);

    /* #2016: interpreted code that returns past the call it runs for, to an enclosing call's
     * resume PC. Under a TAIL step out of D, the return is D's call's, whose end check unwinds
     * C's frame: O's continuation runs once, natively, and C's never. Before, the interpreter
     * ran on into O's continuation (v1 + 0x100, then t1's body) and the native C and O ran
     * theirs as well. */
    g_interp_handoff_hits = 0;
    const uint64_t unwinds_before = sr_aot_return_unwind_count();
    s = hostret_state();
    s.r[11] = HOSTRET_OUTER_RESUME;
    const uint32_t past_entry_sp = s.r[29];
    result = dispatch_call_try(&s, HOSTRET_PAST_ENTRY, SR_HOST_RETURN_PC);
    CHECK(result >= 0 && s.r[3] == 0x10u && g_interp_handoff_hits == 0 &&
              s.r[29] == past_entry_sp && s.flow_kind == SR_FLOW_NONE &&
              sr_aot_return_boundary_top == NULL &&
              sr_aot_return_unwind_count() == unwinds_before + 1u,
          "an interpreted return past its call did not unwind to the enclosing call "
          "(result=%d v1=0x%08x handoffs=%d sp=0x%08x flow=%u)",
          result, s.r[3], g_interp_handoff_hits, s.r[29], s.flow_kind);

    /* The same return made under the interpreter's own call boundary, which a caller that runs
     * its own continuation began (dispatch_call_try): that caller cannot be abandoned, so it
     * is the named mismatch stop. Before, the interpreter ran the enclosing call's
     * continuation and handed off to t1's body. */
    g_interp_handoff_hits = 0;
    s = hostret_state();
    s.r[11] = HOSTRET_OUTER_RESUME;
    CHECK(!sr_aot_return_boundary_begin(&s, HOSTRET_OUTER_RESUME, HOSTRET_OUTER_CALL_PC, 1u),
          "the enclosing boundary was refused");
    s.r[29] -= 0x10u;
    result = dispatch_call_try(&s, HOSTRET_PAST_INTERP, HOSTRET_RESUME);
    const int outer_end = sr_aot_return_boundary_end(&s);
    CHECK(result == SR_GUEST_INTERP_RETURN_TARGET_MISMATCH && s.flow_kind == SR_FLOW_FATAL &&
              s.flow_target == HOSTRET_OUTER_RESUME && g_interp_handoff_hits == 0 &&
              s.r[3] == 0u && outer_end == 1 && sr_aot_return_boundary_top == NULL,
          "an interpreted return past an unchecked call was accepted "
          "(result=%d flow=%u target=0x%08x handoffs=%d v1=0x%08x end=%d)",
          result, s.flow_kind, s.flow_target, g_interp_handoff_hits, s.r[3], outer_end);
    sr_cpu_clear_flow(&s);

    /* A recursive shape: the interpreter runs the enclosing call's own site again, one frame
     * deeper, and its inline callee returns to that site's resume PC. The target matches the
     * enclosing call's resume, but $sp is below the $sp that call was made at, so this is the
     * inline call's return, not one past the interpreter's call: it is followed (v1 + 0x100,
     * then t1's body). Without the $sp condition it was taken for a return past the call and
     * stopped by name. */
    g_interp_handoff_hits = 0;
    s = hostret_state();
    CHECK(!sr_aot_return_boundary_begin(&s, HOSTRET_OUTER_RESUME, HOSTRET_OUTER_CALL_PC, 1u),
          "the enclosing boundary was refused");
    s.r[29] -= 0x10u;
    result = dispatch_call_try(&s, HOSTRET_OUTER_CALL_PC, HOSTRET_RESUME);
    const int deeper_flow = (int)s.flow_kind;
    (void)sr_aot_return_boundary_end(&s);
    CHECK(result >= 0 && deeper_flow == SR_FLOW_NONE && s.r[3] == 0x100u &&
              g_interp_handoff_hits == 1 && sr_aot_return_boundary_top == NULL,
          "a deeper frame's inline return to an enclosing call's resume PC was not followed "
          "(result=%d flow=%d v1=0x%08x handoffs=%d)",
          result, deeper_flow, s.r[3], g_interp_handoff_hits);
    sr_cpu_clear_flow(&s);

    /* A native body that TAIL-steps into interpreted code, which then returns to the host:
     * the interpreter must hand back instead of fetching from SR_HOST_RETURN_PC. A failed
     * TAIL step ends the process, so it runs in a child. */
    int child_status = run_dispatch_child(self_path, "--host-tail-return-child");
    CHECK(child_status == 0,
          "interpreted code entered by a TAIL step did not return to the host (status=%d)",
          child_status);

    /* The same TAIL-step return one level down: interpreted code returning to a native
     * linked call's resume PC hands back, so the caller's continuation runs once. Without
     * that the interpreter runs the continuation (v1 + 1, then on to the handoff) and the
     * native caller runs it again. */
    g_interp_handoff_hits = 0;
    s = hostret_state();
    result = dispatch_call_try(&s, HOSTRET_CALLER_ENTRY, SR_HOST_RETURN_PC);
    CHECK(result >= 0 && s.r[3] == 1u && g_interp_handoff_hits == 0 &&
              s.flow_kind == SR_FLOW_NONE && sr_aot_return_boundary_top == NULL,
          "a TAIL-stepped return to a native caller ran its continuation %u time(s) "
          "(result=%d handoffs=%d flow=%u)", s.r[3], result, g_interp_handoff_hits, s.flow_kind);

    /* A return address of 0 is a null code pointer in the native tier too, as it is in the
     * interpreter (test_nested_call_ra_zero_cannot_return_from_the_interpreter_floor). */
    remove(event_path);
    set_boot_event_file(event_path);
    child_status = run_dispatch_child(self_path, "--null-return-child");
    set_boot_event_file("");
    CHECK(child_status == 1,
          "a generated jr $ra with $ra = 0 did not stop the run with status 1 (status=%d)",
          child_status);
    CHECK(boot_event_file_names(event_path, "boundary=null-code-pointer issue=1375"),
          "the null return address stop did not record its boot event naming #1375");

    /* A callback registered with function 0 stops before guest code runs; on this
     * zero-based layout it would otherwise run the offset-0 function. */
    remove(event_path);
    set_boot_event_file(event_path);
    child_status = run_dispatch_child(self_path, "--null-callback-child");
    set_boot_event_file("");
    CHECK(child_status == 1,
          "a callback with function 0 did not stop the run with status 1 (status=%d)",
          child_status);
    CHECK(boot_event_file_names(event_path, "boundary=null-code-pointer issue=1375"),
          "the null callback stop did not record its boot event naming #1375");
    remove(event_path);

    /* No normalization produces address 0: each of these is address 0 with offset or
     * segment bits set, a null code pointer, and must not reach the offset-0 function. */
    static const uint32_t normalized_nulls[] = {
        0x08000000u,                                                  /* RELOC_FIXUP */
        0x20000000u, 0x60000000u, 0x80000000u, 0xA0000000u, 0xC0000000u, 0xE0000000u, /* KSEG */
    };
    for (size_t i = 0; i < sizeof normalized_nulls / sizeof normalized_nulls[0]; i++) {
        g_offset0_hits = 0;
        s = nullptr_state(PROBE_PC);
        result = dispatch_try(&s, normalized_nulls[i]);
        CHECK(result == SR_GUEST_INTERP_NULL_CODE_POINTER && g_offset0_hits == 0,
              "dispatch to 0x%08x normalized onto address 0 (result=%d offset-0 runs=%d)",
              normalized_nulls[i], result, g_offset0_hits);
    }
    /* A late import whose export resolves to a kernel-segment alias of address 0. */
    const uint32_t saved_export = g_late_export_a;
    g_late_export_a = 0x80000000u;
    g_offset0_hits = 0;
    s = nullptr_state(PROBE_PC);
    result = dispatch_try(&s, LATE_STUB_A);
    g_late_export_a = saved_export;
    CHECK(result == SR_GUEST_INTERP_NULL_CODE_POINTER && g_offset0_hits == 0,
          "a late import resolving to 0x80000000 ran the offset-0 function (result=%d runs=%d)",
          result, g_offset0_hits);

    sr_exec_span_reset();
}

int main(int argc, char **argv) {
    /* The stale-code gate is read once per process, so its child arms it first. */
    if (argc == 2 && strcmp(argv[1], "--stale-gate-child") == 0)
        set_env_var("SR_STALE_DETECT", "1");
    sr_mem_init();
    /* `--watch ADDR:LEN` arms SR_WATCH for this run (and the children it starts), so
     * memory-watch-selftest can run one binary under two ranges without a sub-make. */
    if (argc == 3 && strcmp(argv[1], "--watch") == 0) {
#ifdef _WIN32
        _putenv_s("SR_WATCH", argv[2]);
#else
        setenv("SR_WATCH", argv[2], 1);
#endif
    }
    sr_watch_configure();
    sr_watch_note_vblank(7u);
#ifdef SR_WATCH_HIT_CONTEXT
    sr_watch_set_thread_source(sched_current_uid); /* as sched_init registers it */
#endif
    atomic_store(&sr_timeslice, 0);

    /* `--lookup-race ROUNDS`: the concurrent-reader race alone, longer, with its count. */
    if (argc == 3 && strcmp(argv[1], "--lookup-race") == 0) {
        const uint32_t rounds = (uint32_t)strtoul(argv[2], NULL, 0);
        const uint64_t wrong = lookup_race_run(rounds);
        printf("lookup race: %llu wrong of %llu lookups\n", (unsigned long long)wrong,
               (unsigned long long)rounds * 2u * LOOKUP_RACE_READERS);
        return wrong == 0u && g_failures == 0 ? 0 : 1;
    }
    if (argc == 2 && strcmp(argv[1], "--unregistered-dispatch-child") == 0) {
        CpuState s = reject_state();
        sr_exec_span_reset();
        MEM_W32(INTERP_REJECT_ADDR, 0x24021234u);
        dispatch(&s, INTERP_REJECT_ADDR);
        return 99; /* fail-open: dispatch() must never return from this rejection */
    }
    if (argc == 2 && strcmp(argv[1], "--host-stack-boundary-child") == 0)
        return run_host_stack_guard_child();
    if (argc == 2 && strcmp(argv[1], "--null-code-pointer-child") == 0) {
        sr_exec_span_reset();
        own_synthetic_aot_word(0u);
        sr_register(0u, offset0_body);
        CpuState s = nullptr_state(NULLPTR_EXEC_START);
        SR_CODE_POINTER(&s, s.r[25], NULLPTR_EXEC_START);
        return 99; /* fail-open: a null code pointer must never fall through */
    }
    if (argc == 2 && strcmp(argv[1], "--null-data-pointer-child") == 0) {
        (void)sr_null_page_checked(8u, "null_data_pointer_child");
        return 99; /* fail-open: a null base must never reach image bytes */
    }
    if (argc == 2 && strcmp(argv[1], "--null-data-span-child") == 0) {
        (void)sr_null_span_checked(0u, 8u, "null_data_span_child");
        return 99; /* fail-open: a bulk pass must never start at a null base */
    }
    if (argc == 2 && strcmp(argv[1], "--host-tail-return-child") == 0)
        return run_host_tail_return_child();
    if (argc == 2 && strcmp(argv[1], "--stale-gate-child") == 0)
        return run_stale_gate_child();
    if (argc == 2 && strcmp(argv[1], "--trace-window-child") == 0)
        return run_trace_window_child(argv[0]);
    if (argc == 2 && strcmp(argv[1], "--trace-cap-child") == 0)
        return run_trace_cap_child(argv[0]);
    if (argc == 2 && strcmp(argv[1], "--unimplemented-child") == 0) {
        sr_unimplemented(PROBE_PC, "synthetic unsupported form");
        return 99; /* fail-open: a named stop must never return */
    }
    if (argc == 2 && strcmp(argv[1], "--raw-syscall-child") == 0) {
        CpuState s = nullptr_state(PROBE_PC);
        sr_raw_syscall(&s, 0x1u, PROBE_PC);
        return 99; /* fail-open: a named stop must never return */
    }
    if (argc == 2 && strcmp(argv[1], "--null-return-child") == 0) {
        CpuState s = nullptr_state(PROBE_PC);
        SR_AOT_RETURN_CAPTURE(&s, 0u);
        return 99; /* fail-open: generated code returned to address 0 */
    }
    if (argc == 2 && strncmp(argv[1], "--tracking-stop-child=", 22) == 0)
        return run_tracking_stop_child((uint32_t)strtoul(argv[1] + 22, NULL, 10));
    if (argc == 2 && strcmp(argv[1], "--resume-fault-child") == 0) {
        CpuState s = nullptr_state(PROBE_PC);
        const SrResumeFrame frame = { .body = PROBE_RA, .pc = PROBE_RA };
        sr_resume_request = &frame;
        (void)sr_resume_take(&s, PROBE_PC);
        return 99; /* fail-open: the wrong body took the frame */
    }
    if (argc == 2 && strcmp(argv[1], "--null-callback-child") == 0) {
        sr_exec_span_reset();
        own_synthetic_aot_word(0u);
        sr_register(0u, offset0_body);
        CpuState s = nullptr_state(PROBE_PC);
        (void)sr_callback_dispatch_one(&s, 0u, 1, 0u, 0u, dispatch_from_host);
        return 99; /* fail-open: the callback ran (offset-0 runs=g_offset0_hits) */
    }

    const SrTitleRuntimeConfig *cfg = sr_title_config();
    fprintf(stderr, "dispatch-isolation-selftest: configuration \"%s\"\n", cfg->source_id);

    test_selftest_is_built_generic();
    test_store_watch_is_armed_when_requested();
    test_valid_aot_miss_executes_guest_bytes();
    test_aot_store_watch_synthetic_guest();
    test_ram_store_watch_every_width();
    test_store_watch_hit_names_its_context();
    test_store_watch_moves_to_another_range();
    test_interpreter_store_watch_hit_names_its_context();
    test_aot_call_returns_before_native_continuation();
    test_interpreter_tail_transfers_remain_untyped();
    test_interpreter_loop_edges_are_yield_points();
    test_interpreter_rejects_unowned_and_invalid_fetches();
    test_nested_call_ra_zero_cannot_return_from_the_interpreter_floor();
    test_high_virtual_module_authority_is_fail_closed();
    test_public_dispatch_wrapper_terminates_rejection(argv[0]);
    test_host_stack_exhaustion_is_a_named_boundary(argv[0]);
    test_retired_bindings_are_inert();
    test_call_boundary_keeps_callee_register_writes();
    test_historical_call_target_fails_at_named_boundary();
    test_lookup_cache_follows_every_table_change();
    test_lookup_cache_entry_survives_aba();
    test_lookup_cache_concurrent_readers();
    test_runtime_module_binding_is_the_authority_for_its_range();
    test_a_module_loaded_twice_runs_in_both_images();
    test_modules_loaded_twice_are_bounded();
    test_runtime_module_non_code_is_named();
    test_runtime_module_resumable_functions();
    test_runtime_module_spans_are_searched();
    test_executable_spans_are_searched();
    test_code_overlays_follow_guest_memory();
    test_mixed_overlay_is_identified_by_its_code_ranges();
    test_late_import_retirement_is_visible_after_warm_dispatch();
    test_historical_target_shapes_fail_closed();
    test_diagnostic_exact_hooks_never_consume();
    test_fatal_aot_flow_survives_dispatch();
    test_stale_hook_redirects_to_interpreter();
    test_dispatch_honours_stale_redirect_with_the_gate_armed(argv[0]);
    test_named_stops_exit_instead_of_crashing(argv[0]);
    test_trace_window_records_only_in_window_instructions(argv[0]);
    test_trace_step_limit_closes_the_trace(argv[0]);
    test_dispatch_profiles_no_stale_pc();
    test_mem_watch_reports_overlapping_stores();
    test_null_code_pointer_is_not_the_offset0_function(argv[0]);
    test_tracking_stops_reach_the_launcher_by_name(argv[0]);
    test_host_entries_return_through_the_host_return_address(argv[0]);

    if (g_failures != 0) {
        fprintf(stderr, "dispatch-isolation-selftest: %d FAILURE(S) in configuration \"%s\"\n",
                g_failures, cfg->source_id);
        return 1;
    }
    fprintf(stderr, "dispatch-isolation-selftest: OK (configuration \"%s\")\n", cfg->source_id);
    return 0;
}
