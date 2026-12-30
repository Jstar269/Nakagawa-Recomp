// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

//
// LLE Phase 1 (PR 3) domain-mode selftest: the per-domain HLE/LLE table and
// the sr_import_call() seam (spec section 4). Standalone host executable, no
// game inputs required:
//
//   mingw32-make CC=gcc domain-mode-selftest
//
// The harness #includes recomp.c, cpu_lle.c, and domain_mode.c for direct
// access to the same helpers the generated stubs call, and links the real
// guest_interp.c so the LLE dispatch lane is exercised, not modeled. The stub
// block below mirrors tests/native/cpu_lle_selftest.c: symbols recomp.c references
// that live in scheduler/HLE translation units we deliberately do not link.
// sr_syscall is a recording test double (not the HLE handler): the HLE-arm
// proof is that the seam tail-calls sr_syscall with identical (s, nid) and
// returns its value untouched, which the double observes exactly; the real
// unknown-NID fatal policy behind that call is owned by hle.c and pinned by
// tools/test_dispatch_fatal_policy.py, unchanged by this PR.
//
// Failing-before evidence (PR 3, spec section 11): on the base tree there is
// no domain_mode.h/.c, generated imports call sr_syscall directly, and no
// per-domain selection exists, so every assertion here fails to build.
//
// Expected stderr noise: DISPATCH_MISS_NEW / INTERP_REJECT lines from the
// deliberate dispatch-rejection cases, SR_IMPORT_FATAL lines from the
// fail-closed cases, and one SR_IMPORT_FALLBACK_HLE line. The exit code is
// the result.

#include "recomp.c"       /* arena, dispatch table, dispatch_call_try */
#include "cpu_lle.c"      /* flow enum + helpers the linked interp needs */
#include "domain_mode.c"  /* mode table and seam under test (same TU) */

/* No GE renderer is linked by this domain-mode-only harness. */
/* A renderer stand-in for the COSIM VRAM cells: while g_sr_vram_read_pending is
 * set it holds one byte newer than the host copy, and any read or write
 * preparation reads the render target back (that byte) and clears the flag, as a
 * framebuffer readback does. Commits of whole 4 KiB pages are counted. */
volatile int g_sr_vram_read_pending;
static uint32_t s_vram_truth_addr;     /* guest address of the renderer-held byte */
static uint8_t s_vram_truth_value;
static uint32_t s_vram_readbacks;
static uint32_t s_vram_page_commit_addr;
static uint32_t s_vram_page_commits;
static void vram_readback(void) {
    if (!g_sr_vram_read_pending) return;
    if (s_vram_truth_addr) *(uint8_t *)SR_HOST(s_vram_truth_addr) = s_vram_truth_value;
    g_sr_vram_read_pending = 0;
    s_vram_readbacks++;
}
void sr_ge_vram_read_prepare(uint32_t addr, uint32_t width) { (void)addr; (void)width; vram_readback(); }
void sr_ge_vram_write_prepare(uint32_t addr, uint32_t width) { (void)addr; (void)width; vram_readback(); }
void sr_ge_vram_write_commit(uint32_t addr, uint32_t width) {
    if (width == 4096u) { s_vram_page_commits++; s_vram_page_commit_addr = addr; }
}

#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <process.h>
#define DM_SELFTEST_PID() ((unsigned long)_getpid())
#else
#include <unistd.h>
#define DM_SELFTEST_PID() ((unsigned long)getpid())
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

static uint32_t s_current_uid;
uint32_t sched_current_uid(void) { return s_current_uid; }
void sched_exit_current(int32_t status) { (void)status; }
void sched_exit_current_delete(int32_t status) { (void)status; }
uint32_t sched_start_thread(uint32_t uid, uint32_t arglen, uint32_t argp) { (void)uid; (void)arglen; (void)argp; return 0; }
uint32_t sched_terminate_thread(uint32_t uid) { (void)uid; return 0; }
uint32_t sched_delete_thread(uint32_t uid) { (void)uid; return 0; }
uint32_t sched_thread_wakeup(uint32_t uid) { (void)uid; return 0; }
void sched_set_current_join_target(uint32_t uid) { (void)uid; }
void sched_clear_current_join_target(void) {}
int sched_take_current_join_result(uint32_t uid, uint32_t *result_out) { (void)uid; (void)result_out; return 0; }
uint32_t sr_get_ge_status(void) { return 0u; }
/* The late-import registry stand-in: one runtime-bound target resolves to a built-in HLE
 * handler (SR_HLE_LATE_BUILTIN), which recomp.c's sr_hle_call runs through sr_syscall. */
static uint32_t s_late_builtin_target;
uint32_t sr_hle_resolve_late_import(uint32_t nid) {
    return (s_late_builtin_target != 0u && nid == s_late_builtin_target) ? SR_HLE_LATE_BUILTIN : 0u;
}
void sr_yield(CpuState *s) { (void)s; }
int sr_vfpu_interp(CpuState *s, uint32_t op) { (void)s; (void)op; return 0; }
uint64_t SDL_GetTicksNS(void) { return 0u; }

/* Recording sr_syscall double: observes the exact (s, nid) the seam passes
 * and answers a canned value, so the HLE-arm assertions below prove the seam
 * neither rewrites arguments nor filters the handler result. */
static unsigned s_syscall_calls;
static uint32_t s_syscall_last_nid;
static CpuState *s_syscall_last_s;
static uint32_t s_syscall_canned = 0x1EAF0001u;
/* COSIM fixtures: the HLE stand-in can write one guest byte, records the a0
 * it was given, and can issue one nested seam call (a guest callback). */
static uint32_t s_syscall_last_a0;
static uint32_t s_hle_write_addr;
static uint8_t s_hle_write_value;
static uint32_t s_hle_reenter_nid;
static int s_hle_fail_flow;   /* the HLE stand-in's guest callback fails */
static int s_hle_run_end;     /* the run ends while the HLE stand-in waits */
static SrCosimResult s_run_end_result;
static uint32_t s_run_end_n;

/* The run ends while another thread than the call's runs. */
static void run_end(void) {
    const uint32_t caller = s_current_uid;
    s_current_uid = caller + 1u;
    sr_cosim_finish();   /* sr_run_end's call */
    sr_cosim_finish();   /* the exit handler's */
    s_current_uid = caller;
    sr_domain_cosim_last_result(&s_run_end_result);
    s_run_end_n = sr_domain_cosim_not_compared_count();
}

static uint32_t s_hle_wrong_v0;   /* bits a control flips in the HLE stand-in's return value */

int sr_import_call(CpuState *s, uint32_t nid, uint32_t stub_pc);

uint32_t sr_syscall(CpuState *s, uint32_t nid) {
    s_syscall_calls++;
    s_syscall_last_nid = nid;
    s_syscall_last_s = s;
    s_syscall_last_a0 = s->r[4];
    if (s_hle_write_addr != 0u) {
        MEM_W8(s_hle_write_addr, s_hle_write_value);
    }
    if (s_hle_reenter_nid != 0u && nid != s_hle_reenter_nid) {
        uint32_t inner = s_hle_reenter_nid;
        s_hle_reenter_nid = 0u;
        (void)sr_import_call(s, inner, 0x08813100u);
        s_syscall_last_nid = nid;
    }
    if (s_hle_run_end) run_end();
    if (s_hle_fail_flow) {
        s->flow_kind = SR_FLOW_FATAL;
        s->flow_target = nid;
    }
    return s_syscall_canned ^ s_hle_wrong_v0;
}

/* ---- harness ---------------------------------------------------------------------- */

static int g_failed = 0;

#define CHECK(cond, ...) do { \
    if (!(cond)) { fprintf(stderr, "FAIL L%d: ", __LINE__); \
                   fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); g_failed = 1; } \
} while (0)

#define NID_HLE     0x27A6B7CDu
#define NID_LLE     0x0C6228E4u
#define NID_LLEHIT  0x5A4E8D91u
#define NID_FB      0x3B19D3A9u
#define NID_FBHIT   0x73E3A3ABu
#define NID_COSIM   0x11223344u
#define NID_BAD     0xDEADBEEFu

#define STUB_PC      0x08813000u
#define TEST_EXPORT  0x08812000u
#define UNOWNED_ADDR 0x08820000u

static void fresh_state(CpuState *s) {
    memset(s, 0, sizeof *s);
    sr_domain_reset_defaults();
    s_syscall_calls = 0u;
    s_syscall_last_nid = 0u;
    s_syscall_last_s = NULL;
    s_syscall_last_a0 = 0u;
    s_hle_write_addr = 0u;
    s_hle_write_value = 0u;
    s_hle_reenter_nid = 0u;
    s_hle_fail_flow = 0;
    s_hle_run_end = 0;
    g_sr_vram_read_pending = 0;
    s_vram_truth_addr = 0u;
    s_vram_readbacks = 0u;
    s_vram_page_commits = 0u;
    s_vram_page_commit_addr = 0u;
    sr_cpu_clear_flow(s);
}

static int s_export_ran;

static void test_export_fn(CpuState *s) {
    s_export_ran++;
    s->r[2] = 0x5EED0001u;
}

/* Every domain defaults to HLE with zeroed accounting and no lock. */
static void test_defaults(void) {
    CpuState s;
    SrDomain d;
    uint32_t out = 0u;
    fresh_state(&s);
    for (d = SR_DOMAIN_CPU; d < SR_DOMAIN_COUNT; d = (SrDomain)(d + 1)) {
        CHECK(sr_domain_mode_get(d) == SR_MODE_HLE, "domain %d must default HLE", (int)d);
    }
    CHECK(!sr_domain_locked(), "table must start unlocked");
    CHECK(sr_domain_fallback_count() == 0u, "fallback count must start 0");
    CHECK(sr_domain_cosim_request_count() == 0u, "cosim count must start 0");
    CHECK(sr_domain_lookup_nid(NID_HLE) == SR_DOMAIN_COUNT, "no NID may be pre-bound");
    CHECK(sr_import_lookup_export(NID_HLE, &out) != 0, "no export may be pre-registered");
}

/* Set/get round-trips every domain and mode; aliases agree; reset restores. */
static void test_set_get_reset(void) {
    CpuState s;
    SrDomain d;
    fresh_state(&s);
    for (d = SR_DOMAIN_CPU; d < SR_DOMAIN_COUNT; d = (SrDomain)(d + 1)) {
        SrDomainMode m;
        for (m = SR_MODE_HLE; m <= SR_MODE_LLE_FALLBACK_HLE; m = (SrDomainMode)(m + 1)) {
            CHECK(sr_domain_mode_set(d, m) == 0, "set(%d,%d) must succeed", (int)d, (int)m);
            CHECK(sr_domain_mode_get(d) == m, "get(%d)=%d, want %d", (int)d,
                  (int)sr_domain_mode_get(d), (int)m);
        }
    }
    CHECK(sr_domain_set_mode(SR_DOMAIN_GE, SR_MODE_LLE) == 0, "alias set must work");
    CHECK(sr_domain_get_mode(SR_DOMAIN_GE) == SR_MODE_LLE, "alias get must agree");
    CHECK(sr_domain_mode_set(SR_DOMAIN_COUNT, SR_MODE_LLE) != 0, "bad domain must fail");
    CHECK(sr_domain_mode_set((SrDomain)-1, SR_MODE_LLE) != 0, "negative domain must fail");
    CHECK(sr_domain_mode_set(SR_DOMAIN_GE, (SrDomainMode)99) != 0, "bad mode must fail");
    CHECK(sr_domain_mode_get(SR_DOMAIN_GE) == SR_MODE_LLE, "failed set must keep prior mode");
    CHECK(sr_domain_mode_get(SR_DOMAIN_COUNT) == SR_MODE_HLE, "bad-domain get must answer HLE");
    sr_domain_reset_defaults();
    for (d = SR_DOMAIN_CPU; d < SR_DOMAIN_COUNT; d = (SrDomain)(d + 1)) {
        CHECK(sr_domain_mode_get(d) == SR_MODE_HLE, "reset must restore HLE on %d", (int)d);
    }
}

/* The lock freezes set/bind/register but never the read path. */
static void test_lock(void) {
    CpuState s;
    fresh_state(&s);
    CHECK(sr_domain_mode_set(SR_DOMAIN_IO, SR_MODE_LLE) == 0, "pre-lock set must succeed");
    CHECK(sr_domain_bind_nid(SR_DOMAIN_IO, NID_FB) == 0, "pre-lock bind must succeed");
    sr_domain_lock();
    CHECK(sr_domain_locked(), "lock flag must read back");
    CHECK(sr_domain_mode_set(SR_DOMAIN_IO, SR_MODE_HLE) != 0, "locked set must fail");
    CHECK(sr_domain_mode_get(SR_DOMAIN_IO) == SR_MODE_LLE, "locked set must keep prior mode");
    CHECK(sr_domain_bind_nid(SR_DOMAIN_IO, NID_HLE) != 0, "locked bind must fail");
    CHECK(sr_import_register_export(NID_HLE, TEST_EXPORT) != 0, "locked register must fail");
    CHECK(sr_domain_mode_get(SR_DOMAIN_IO) == SR_MODE_LLE, "reads still work under lock");
    sr_domain_reset_defaults();
    CHECK(!sr_domain_locked(), "reset must unlock");
    CHECK(sr_domain_mode_get(SR_DOMAIN_IO) == SR_MODE_HLE, "reset must restore HLE");
    CHECK(sr_domain_mode_set(SR_DOMAIN_IO, SR_MODE_LLE) == 0, "set must work after reset");
}

/* Library table: exact names, the scePsmf* family, and HLE-only unknowns. */
static void test_library_table(void) {
    CpuState s;
    fresh_state(&s);
    CHECK(sr_domain_for_library("ThreadManForUser") == SR_DOMAIN_THREADMAN, "ThreadManForUser");
    CHECK(sr_domain_for_library("ThreadManForKernel") == SR_DOMAIN_THREADMAN, "ThreadManForKernel");
    CHECK(sr_domain_for_library("IoFileMgrForUser") == SR_DOMAIN_IO, "IoFileMgrForUser");
    CHECK(sr_domain_for_library("IoFileMgrForKernel") == SR_DOMAIN_IO, "IoFileMgrForKernel");
    CHECK(sr_domain_for_library("sceGe_user") == SR_DOMAIN_GE, "sceGe_user");
    CHECK(sr_domain_for_library("sceAudio") == SR_DOMAIN_AUDIO, "sceAudio");
    CHECK(sr_domain_for_library("sceSasCore") == SR_DOMAIN_AUDIO, "sceSasCore");
    CHECK(sr_domain_for_library("sceAtrac3plus") == SR_DOMAIN_AUDIO, "sceAtrac3plus");
    CHECK(sr_domain_for_library("scePsmf") == SR_DOMAIN_MEDIA, "scePsmf");
    CHECK(sr_domain_for_library("scePsmfPlayer") == SR_DOMAIN_MEDIA, "scePsmfPlayer");
    CHECK(sr_domain_for_library("sceMpeg") == SR_DOMAIN_MEDIA, "sceMpeg");
    CHECK(sr_domain_for_library("sceVideocodec") == SR_DOMAIN_MEDIA, "sceVideocodec");
    CHECK(sr_domain_for_library("InterruptManager") == SR_DOMAIN_INTC, "InterruptManager");
    CHECK(sr_domain_for_library("sceSysTimer") == SR_DOMAIN_TIMER, "sceSysTimer");
    CHECK(sr_domain_for_library("SysTimerForKernel") == SR_DOMAIN_TIMER, "SysTimerForKernel");
    CHECK(sr_domain_for_library(NULL) == SR_DOMAIN_COUNT, "NULL must be unmapped");
    CHECK(sr_domain_for_library("") == SR_DOMAIN_COUNT, "empty must be unmapped");
    CHECK(sr_domain_for_library("ThreadMan") == SR_DOMAIN_COUNT, "prefix must not match");
    CHECK(sr_domain_for_library("sceGe") == SR_DOMAIN_COUNT, "sceGe is not sceGe_user");
    CHECK(sr_domain_for_library("sceKernelThread") == SR_DOMAIN_COUNT, "unknown must be unmapped");
    (void)s;
}

/* NID bindings: idempotent rebind, conflicting rebind fails closed. */
static void test_nid_bindings(void) {
    CpuState s;
    fresh_state(&s);
    CHECK(sr_domain_bind_nid(SR_DOMAIN_THREADMAN, NID_LLE) == 0, "bind must succeed");
    CHECK(sr_domain_lookup_nid(NID_LLE) == SR_DOMAIN_THREADMAN, "lookup must find the bind");
    CHECK(sr_domain_bind_nid(SR_DOMAIN_THREADMAN, NID_LLE) == 0, "same rebind must succeed");
    CHECK(sr_domain_bind_nid(SR_DOMAIN_IO, NID_LLE) != 0, "conflicting rebind must fail");
    CHECK(sr_domain_lookup_nid(NID_LLE) == SR_DOMAIN_THREADMAN, "conflict must keep original");
    CHECK(sr_domain_bind_nid(SR_DOMAIN_COUNT, NID_HLE) != 0, "bad-domain bind must fail");
    CHECK(sr_domain_bind_nid(SR_DOMAIN_IO, 0u) != 0, "zero-NID bind must fail");
    (void)s;
}

/* Export registry: idempotent same-address, conflicting address fails closed. */
static void test_export_registry(void) {
    CpuState s;
    uint32_t out = 0u;
    fresh_state(&s);
    CHECK(sr_import_register_export(NID_LLE, TEST_EXPORT) == 0, "register must succeed");
    CHECK(sr_import_lookup_export(NID_LLE, &out) == 0 && out == TEST_EXPORT,
          "lookup must return 0x%08x (got 0x%08x)", TEST_EXPORT, out);
    CHECK(sr_import_register_export(NID_LLE, TEST_EXPORT) == 0, "same-address re-register must succeed");
    CHECK(sr_import_register_export(NID_LLE, TEST_EXPORT + 4u) != 0, "conflicting address must fail");
    CHECK(sr_import_lookup_export(NID_LLE, &out) == 0 && out == TEST_EXPORT,
          "conflict must keep original (got 0x%08x)", out);
    CHECK(sr_import_register_export(0u, TEST_EXPORT) != 0, "zero NID must fail");
    CHECK(sr_import_register_export(NID_HLE, 0u) != 0, "zero address must fail");
    CHECK(sr_import_register_export(NID_HLE, TEST_EXPORT + 1u) != 0, "misaligned address must fail");
    CHECK(sr_import_lookup_export(NID_HLE, &out) != 0, "missing export must fail lookup");
    CHECK(sr_import_lookup_export(NID_HLE, NULL) != 0, "missing export must fail with NULL out");
    (void)s;
}

/* HLE mode: the seam tail-calls sr_syscall with identical (s, nid) and
 * returns its value untouched; the stub PC and bindings are irrelevant. */
static void test_hle_passthrough(void) {
    CpuState s;
    int rc;
    fresh_state(&s);
    s.r[2] = 0xAAAAAAAAu;
    rc = sr_import_call(&s, NID_HLE, 0xDEAD0000u);
    CHECK(rc == (int)s_syscall_canned, "HLE must return the handler value (got %d)", rc);
    CHECK(s_syscall_calls == 1u, "HLE must call sr_syscall exactly once");
    CHECK(s_syscall_last_nid == NID_HLE, "HLE must pass the NID through");
    CHECK(s_syscall_last_s == &s, "HLE must pass the CpuState through");
    CHECK(s.r[2] == 0xAAAAAAAAu, "seam itself must not touch registers");
    CHECK(s.flow_kind == SR_FLOW_NONE, "clean HLE traffic must not set flow");
    CHECK(sr_import_call(NULL, NID_HLE, STUB_PC) != 0, "NULL state must fail closed");
    CHECK(s_syscall_calls == 1u, "NULL state must not reach sr_syscall");
}

/* COSIM mode: HLE lane runs and the request is recorded for PR 8. */
static void test_cosim_lane(void) {
    CpuState s;
    int rc;
    fresh_state(&s);
    CHECK(sr_domain_bind_nid(SR_DOMAIN_THREADMAN, NID_COSIM) == 0, "bind the cosim NID");
    CHECK(sr_domain_mode_set(SR_DOMAIN_THREADMAN, SR_MODE_COSIM) == 0, "select COSIM");
    rc = sr_import_call(&s, NID_COSIM, STUB_PC);
    CHECK(rc == (int)s_syscall_canned, "COSIM must run the HLE lane (got %d)", rc);
    CHECK(s_syscall_calls == 1u, "COSIM must reach sr_syscall once");
    CHECK(sr_domain_cosim_request_count() == 1u, "COSIM must record the request");
    CHECK(sr_domain_last_cosim_nid() == NID_COSIM, "COSIM must record the NID");
    CHECK(s.flow_kind == SR_FLOW_NONE, "COSIM HLE lane must not set flow");
    {
        SrCosimResult r;
        sr_domain_cosim_last_result(&r);
        CHECK(r.outcome == SR_COSIM_OUTCOME_NOT_COMPARED && r.reason == SR_COSIM_REASON_UNPAIRED &&
                  r.nid == NID_COSIM,
              "a COSIM NID with no guest export is NOT_COMPARED (unpaired), never a match "
              "(outcome %d reason %d)", (int)r.outcome, (int)r.reason);
        CHECK(sr_domain_cosim_not_compared_count() == 1u && sr_domain_cosim_match_count() == 0u,
              "the unpaired call counts as not compared");
    }
    /* An unmapped NID stays on the plain HLE lane, never the cosim lane. */
    rc = sr_import_call(&s, NID_HLE, STUB_PC);
    CHECK(rc == (int)s_syscall_canned, "unmapped NID must still run HLE");
    CHECK(sr_domain_cosim_request_count() == 1u, "unmapped NID must not count as cosim");
}

/* ---- COSIM dual run (PR 8, #2148) -------------------------------------------------
 *
 * Failing-before: on the base tree COSIM runs only the HLE lane, so the guest
 * export never runs (s_export_ran stays 0) and no MATCH/DIFF/NOT_COMPARED
 * result exists; every check below fails (the result API does not build). */

#define NID_PAIR     0x6A1B2C3Du
#define NID_PAIR2    0x6A1B2C3Eu
#define NID_PAIRBAD  0x6A1B2C3Fu
#define COSIM_DATA   0x08900000u
#define COSIM_SP     0x09F00000u
#define COSIM_S0     0x00005150u
#define COSIM_A0     0x00001234u
#define EXP_SAME     (TEST_EXPORT + 0x10u)
#define EXP_BYTE     (TEST_EXPORT + 0x20u)
#define EXP_V0       (TEST_EXPORT + 0x30u)
#define EXP_REG      (TEST_EXPORT + 0x40u)
#define EXP_NESTED   (TEST_EXPORT + 0x50u)
#define EXP_VRAM     (TEST_EXPORT + 0x60u)
#define EXP_CHECKED  (TEST_EXPORT + 0x70u)
#define EXP_HELPER   (TEST_EXPORT + 0x80u)
#define EXP_CONTINUE (TEST_EXPORT + 0x90u)
#define EXP_TAIL     (TEST_EXPORT + 0xA0u)
#define EXP_NOBOUND  (TEST_EXPORT + 0xB0u)
/* Interpreted exports: guest words in the export span with no native body, so dispatch
 * runs them on the interpreter floor (#2196). */
#define EXP_MARK     (TEST_EXPORT + 0xC0u)
#define EXP_VECTOR   (TEST_EXPORT + 0xD0u)
#define EXP_LATE     (TEST_EXPORT + 0xE0u)
#define EXP_RUN_END  (TEST_EXPORT + 0xF0u)
#define LATE_TARGET  0x08830000u   /* a runtime-bound stub target: no body, no span */
#define EXP_INTERP_JAL (TEST_EXPORT + 0x200u)  /* calls EXP_HELPER, then EXP_MARK, returns */
#define EXP_INTERP_J   (TEST_EXPORT + 0x240u)  /* j EXP_HELPER; nop */
#define COSIM_VRAM_A 0x04000100u   /* the renderer holds a newer byte here */
#define COSIM_VRAM_B 0x04001000u   /* both lanes store here */

/* Same effect as the HLE stand-in, plus a dead-stack frame. */
static void exp_same(CpuState *s) {
    s_export_ran++;
    MEM_W8(COSIM_DATA, 0xA5u);
    MEM_W8(s->r[29] - 16u, 0x77u);
    s->r[4] = 0xDEADBEEFu;
    s->fi[0] = s->r[3] = 0x80000000u;
    s->r[2] = s_syscall_canned;
}

static void exp_byte(CpuState *s) {
    s_export_ran++;
    MEM_W8(COSIM_DATA, 0xA6u);
    s->r[2] = s_syscall_canned;
}

static void exp_v0(CpuState *s) {
    s_export_ran++;
    s->r[2] = 0x5EED0001u;
}

/* The run ends while the game's own copy waits. */
static void exp_run_end(CpuState *s) {
    s_export_ran++;
    run_end();
    s->r[2] = s_syscall_canned;
}

static void exp_reg(CpuState *s) {
    s_export_ran++;
    s->r[16] = 0x00000BADu;
    s->r[2] = s_syscall_canned;
}

/* Writes, then reaches an import the way a generated stub does. */
static void exp_nested(CpuState *s) {
    s_export_ran++;
    MEM_W8(COSIM_DATA, 0xEEu);
    sr_import_call(s, NID_HLE, STUB_PC);
    if (s->flow_kind != 0u) {
        return;
    }
    s->r[2] = s_syscall_canned;
}

/* An export that reaches the import through a computed call, as a generated
 * jalr site does (tools/codegen.py emit_checked_dispatch_call). */
static int s_helper_ran;
static int s_helper_continued;
static int s_checked_result;

static void exp_helper(CpuState *s) {
    s_helper_ran++;
    sr_import_call(s, NID_HLE, STUB_PC);
    if (s->flow_kind != 0u) {
        return;
    }
    s_helper_continued++;
}

static void exp_checked(CpuState *s) {
    s_export_ran++;
    MEM_W8(COSIM_DATA, 0xEEu);
    s_checked_result = dispatch_call_checked(s, EXP_HELPER, EXP_CHECKED + 8u);
    if (s_checked_result) {
        return;
    }
    s->r[2] = s_syscall_canned;
}

/* The interpreter's AOT handoff: an interpreted linked call hands its live frame
 * to a native body (dispatch_call_continue, from guest_interp.c), here one that
 * reaches an import. */
static int s_continue_result;

static void exp_continue(CpuState *s) {
    s_export_ran++;
    MEM_W8(COSIM_DATA, 0xEEu);
    const SrGuestInterpCallBoundary call = {.resume_pc = EXP_CONTINUE + 8u};
    s_continue_result = dispatch_call_continue(s, EXP_HELPER, &call);
    if (s_continue_result) {
        return;
    }
    s->r[2] = s_syscall_canned;
}

/* A computed TAIL out of the export (emit_tail_transfer in tools/codegen.py records it
 * with no body): the enclosing drain runs it as a step (dispatch_tail_step), and the
 * body it reaches calls an import (#2196). */
static void exp_tail(CpuState *s) {
    s_export_ran++;
    MEM_W8(COSIM_DATA, 0xEEu);
    sr_tail_record(s, EXP_HELPER, NULL, 0u, 0u);
}

/* A transfer with no call boundary into interpreted code (dispatch), which then runs on
 * into a native body that calls an import: the interpreter enters it with dispatch(s, pc)
 * (#2196). */
static int s_nobound_returned;

static int s_nobound_result;

static void exp_nobound(CpuState *s) {
    s_export_ran++;
    MEM_W8(COSIM_DATA, 0xEEu);
    /* dispatch() is this call plus the fail-closed stop; the result is what every boundary
     * above it sees (the interpreter's own dispatch(s, pc) inside is the boundary under test). */
    s_nobound_result = dispatch_try(s, EXP_INTERP_J);
    s_nobound_returned++;
    if (s->flow_kind != 0u) {
        return;
    }
    s->r[2] = s_syscall_canned;
}

/* The interpreted caller's continuation after its call to EXP_HELPER: it must never run
 * once the call's import was refused. */
static int s_interp_continued;

static void exp_mark(CpuState *s) {
    (void)s;
    s_interp_continued++;
}

/* An export that calls a runtime-bound import: a generated jalr site to a target the
 * late-import registry resolves to a built-in HLE handler (recomp.c, SR_HLE_LATE_BUILTIN). */
static int s_late_result;

static void exp_late(CpuState *s) {
    s_export_ran++;
    MEM_W8(COSIM_DATA, 0xEEu);
    s_late_result = dispatch_call_checked(s, LATE_TARGET, EXP_LATE + 8u);
    if (s_late_result) {
        return;
    }
    s->r[2] = s_syscall_canned;
}

/* The interrupt vector of the held-lane cell: it must never run inside the guest lane. */
static int s_vector_ran;

static void exp_vector(CpuState *s) {
    (void)s;
    s_vector_ran++;
}

static uint32_t enc_jump(uint32_t op, uint32_t target) {
    return (op << 26) | ((target >> 2) & 0x03FFFFFFu);
}

/* Same VRAM store as the HLE stand-in, made while the renderer holds newer bytes. */
static void exp_vram(CpuState *s) {
    s_export_ran++;
    MEM_W8(COSIM_VRAM_B, 0x55u);
    s->r[2] = s_syscall_canned;
}

static void cosim_fixture(CpuState *s, uint32_t export_addr) {
    fresh_state(s);
    MEM_W8(COSIM_DATA, 0u);
    MEM_W8(COSIM_SP - 16u, 0u);
    CHECK(sr_domain_bind_nid(SR_DOMAIN_MEDIA, NID_PAIR) == 0, "bind the pair NID");
    CHECK(sr_domain_mode_set(SR_DOMAIN_MEDIA, SR_MODE_COSIM) == 0, "select COSIM");
    CHECK(sr_import_register_export(NID_PAIR, export_addr) == 0, "register the pair export");
    s_hle_write_addr = COSIM_DATA;
    s_hle_write_value = 0xA5u;
    s_export_ran = 0;
    s_helper_ran = 0;
    s_helper_continued = 0;
    s_nobound_returned = 0;
    s_interp_continued = 0;
    s->pc = STUB_PC;
    s->r[31] = STUB_PC;   /* the stub's resume: an interpreted export returns there */
    s->r[29] = COSIM_SP;
    s->r[16] = COSIM_S0;
    s->r[4] = COSIM_A0;
}

static void setup_same(CpuState *s) { cosim_fixture(s, EXP_SAME); }

static void setup_vram(CpuState *s) {
    cosim_fixture(s, EXP_VRAM);
    MEM_W8(COSIM_VRAM_A, 0x11u);
    MEM_W8(COSIM_VRAM_B, 0x00u);
    s_vram_page_commits = 0u;
    s_vram_truth_addr = COSIM_VRAM_A;
    s_vram_truth_value = 0x22u;
    g_sr_vram_read_pending = 1;
    s_hle_write_addr = COSIM_VRAM_B;
    s_hle_write_value = 0x55u;
}

static void setup_reenter(CpuState *s) {
    cosim_fixture(s, EXP_SAME);
    CHECK(sr_domain_bind_nid(SR_DOMAIN_MEDIA, NID_PAIR2) == 0, "bind the inner pair");
    CHECK(sr_import_register_export(NID_PAIR2, EXP_SAME) == 0, "register the inner export");
    s_hle_reenter_nid = NID_PAIR2;
}

/* Run one pair that must MATCH. A comparison that cannot fail proves nothing (#3911), so the
 * same case first runs with a wrong HLE return value and with a wrong HLE store, and each must
 * be a DIFF that names it. This is the only place a MATCH is accepted:
 * tools/test_domain_mode.py refuses one anywhere else. */
static int cosim_expect_match(const char *name, void (*setup)(CpuState *s), CpuState *s,
                              SrCosimResult *r) {
    setup(s);
    s_hle_wrong_v0 = 1u;
    sr_import_call(s, NID_PAIR, STUB_PC);
    s_hle_wrong_v0 = 0u;
    sr_domain_cosim_last_result(r);
    const int caught_v0 = r->outcome == SR_COSIM_OUTCOME_DIFF &&
        r->first_kind == SR_COSIM_DIFF_V0 && r->guest_v0 == s_syscall_canned &&
        r->hle_v0 == (s_syscall_canned ^ 1u);
    CHECK(caught_v0, "cosim control %s: a wrong return value is not reported (outcome %d kind %d)",
          name, (int)r->outcome, (int)r->first_kind);

    setup(s);
    const uint8_t right = s_hle_write_value;
    s_hle_write_value ^= 1u;
    sr_import_call(s, NID_PAIR, STUB_PC);
    sr_domain_cosim_last_result(r);
    const int caught_store = r->outcome == SR_COSIM_OUTCOME_DIFF &&
        r->first_kind == SR_COSIM_DIFF_MEMORY && r->first_addr == SR_PHYS(s_hle_write_addr) &&
        r->guest_byte == right && r->hle_byte == (uint8_t)(right ^ 1u) && r->diff_bytes == 1u;
    CHECK(caught_store, "cosim control %s: a wrong store is not reported (outcome %d kind %d)",
          name, (int)r->outcome, (int)r->first_kind);
    if (caught_v0 && caught_store)
        printf("cosim control %s: wrong return value caught, wrong store caught\n", name);

    setup(s);
    const int rc = sr_import_call(s, NID_PAIR, STUB_PC);
    sr_domain_cosim_last_result(r);
    CHECK(r->outcome == SR_COSIM_OUTCOME_MATCH && sr_domain_cosim_match_count() == 1u,
          "%s: equal effects must MATCH (outcome %d, first 0x%08x g 0x%02x h 0x%02x, %u bytes)",
          name, (int)r->outcome, r->first_addr, (unsigned)r->guest_byte, (unsigned)r->hle_byte,
          r->diff_bytes);
    return rc;
}

static void test_cosim_dual_run(void) {
    CpuState s;
    SrCosimResult r;
    int rc;

    sr_register(EXP_SAME, exp_same);
    sr_register(EXP_BYTE, exp_byte);
    sr_register(EXP_V0, exp_v0);
    sr_register(EXP_RUN_END, exp_run_end);
    sr_register(EXP_REG, exp_reg);
    sr_register(EXP_NESTED, exp_nested);
    sr_register(EXP_VRAM, exp_vram);
    sr_register(EXP_CHECKED, exp_checked);
    sr_register(EXP_HELPER, exp_helper);
    sr_register(EXP_CONTINUE, exp_continue);
    sr_register(EXP_TAIL, exp_tail);
    sr_register(EXP_NOBOUND, exp_nobound);
    sr_register(EXP_MARK, exp_mark);
    sr_register(EXP_VECTOR, exp_vector);
    sr_register(EXP_LATE, exp_late);
    MEM_W32(EXP_INTERP_JAL + 0u, 0x03E04025u);               /* or $t0, $ra, $zero */
    MEM_W32(EXP_INTERP_JAL + 4u, enc_jump(3u, EXP_HELPER));  /* jal EXP_HELPER */
    MEM_W32(EXP_INTERP_JAL + 8u, 0u);                        /* nop */
    MEM_W32(EXP_INTERP_JAL + 12u, enc_jump(3u, EXP_MARK));   /* jal EXP_MARK */
    MEM_W32(EXP_INTERP_JAL + 16u, 0u);                       /* nop */
    MEM_W32(EXP_INTERP_JAL + 20u, 0x01000008u);              /* jr $t0 */
    MEM_W32(EXP_INTERP_JAL + 24u, 0u);                       /* nop */
    MEM_W32(EXP_INTERP_J + 0u, enc_jump(2u, EXP_HELPER));    /* j EXP_HELPER */
    MEM_W32(EXP_INTERP_J + 4u, 0u);                          /* nop */

    /* MATCH: both lanes run from the same input, the HLE lane is kept. */
    rc = cosim_expect_match("same-effects", setup_same, &s, &r);
    CHECK(s_export_ran == 1, "COSIM must run the guest export once (ran %d)", s_export_ran);
    CHECK(s_syscall_calls == 1u && rc == (int)s_syscall_canned,
          "COSIM must run the HLE lane once and return its value");
    CHECK(s_syscall_last_a0 == COSIM_A0,
          "the HLE lane must see the input a0, not the guest lane's (got 0x%08x)",
          s_syscall_last_a0);
    CHECK(MEM_R8(COSIM_DATA) == 0xA5u, "the HLE lane's write is what the guest keeps");
    CHECK(MEM_R8(COSIM_SP - 16u) == 0u,
          "the guest lane's dead-stack write is rolled back (0x%02x)", MEM_R8(COSIM_SP - 16u));
    CHECK(s.r[4] == COSIM_A0 && s.r[29] == COSIM_SP && s.flow_kind == SR_FLOW_NONE,
          "CpuState after COSIM is the HLE lane's, flow clear");

    CHECK(r.scratch_gpr == ((1u << 4) | (1u << 3)) && r.scratch_fpr == 1u,
          "the clobber and unused return registers are notes");
    /* sceKernelUSec2SysClockWide and sceDisplayGetFramePerSec write v1 and f0 respectively. */
    const uint32_t returns[] = {0xc8cd158cu, 0xdba6c4c4u};
    for (unsigned i = 0; i < 2; i++) {
        cosim_fixture(&s, EXP_SAME);
        CHECK(sr_domain_bind_nid(SR_DOMAIN_MEDIA, returns[i]) == 0 &&
              sr_import_register_export(returns[i], EXP_SAME) == 0, "bind a typed return");
        sr_import_call(&s, returns[i], STUB_PC);
        sr_domain_cosim_last_result(&r);
        CHECK(r.outcome == SR_COSIM_OUTCOME_DIFF && r.guest_reg == 0x80000000u && r.hle_reg == 0 &&
              r.first_kind == (i ? SR_COSIM_DIFF_FPR : SR_COSIM_DIFF_REGISTER) &&
              r.diff_reg == (i ? 0u : 3u), "typed return %u must count", i);
    }

    /* The dead-stack window is the only exclusion: with it off, the guest
     * lane's frame byte below $sp is a difference. */
    cosim_fixture(&s, EXP_SAME);
    sr_domain_cosim_set_dead_stack(0u);
    rc = sr_import_call(&s, NID_PAIR, STUB_PC);
    sr_domain_cosim_last_result(&r);
    CHECK(r.outcome == SR_COSIM_OUTCOME_DIFF && r.first_kind == SR_COSIM_DIFF_MEMORY &&
              r.first_addr == COSIM_SP - 16u && r.guest_byte == 0x77u && r.hle_byte == 0u &&
              r.diff_bytes == 1u,
          "without the dead-stack window the frame byte is reported (addr 0x%08x)",
          r.first_addr);

    /* A memory difference names the first byte, both values and the count;
     * the guest still sees the HLE lane's byte. */
    cosim_fixture(&s, EXP_BYTE);
    rc = sr_import_call(&s, NID_PAIR, STUB_PC);
    sr_domain_cosim_last_result(&r);
    CHECK(rc == (int)s_syscall_canned, "a DIFF still returns the HLE lane's value");
    CHECK(r.outcome == SR_COSIM_OUTCOME_DIFF && r.first_kind == SR_COSIM_DIFF_MEMORY &&
              r.first_addr == COSIM_DATA && r.guest_byte == 0xA6u && r.hle_byte == 0xA5u &&
              r.diff_bytes == 1u && r.nid == NID_PAIR && r.args[0] == COSIM_A0,
          "byte DIFF must name addr/guest/hle/count (outcome %d addr 0x%08x g 0x%02x h 0x%02x "
          "n %u)", (int)r.outcome, r.first_addr, r.guest_byte, r.hle_byte, r.diff_bytes);
    CHECK(MEM_R8(COSIM_DATA) == 0xA5u && sr_domain_cosim_diff_count() == 1u,
          "a difference never changes what the guest sees");

    /* VRAM the renderer holds newer bytes for: the snapshot reads it back first,
     * so equal stores MATCH, and the rolled-back page is committed to the
     * renderer (review S2 on #2171). Without the readback, the guest lane's
     * store pulls the renderer's byte into its kept page, the rollback puts the
     * stale byte back unseen, and the comparison reports a byte neither lane
     * wrote. */
    rc = cosim_expect_match("vram-stores", setup_vram, &s, &r);
    CHECK(s_export_ran == 1 && rc == (int)s_syscall_canned, "the VRAM pair runs both lanes");
    CHECK(MEM_R8(COSIM_VRAM_A) == 0x22u && MEM_R8(COSIM_VRAM_B) == 0x55u,
          "after COSIM the host VRAM holds the renderer's byte and the HLE lane's store "
          "(A 0x%02x B 0x%02x)", MEM_R8(COSIM_VRAM_A), MEM_R8(COSIM_VRAM_B));
    CHECK(s_vram_page_commits >= 1u && s_vram_page_commit_addr == (COSIM_VRAM_B & ~0xFFFu),
          "the rolled-back VRAM page is committed to the renderer (%u page commits)",
          s_vram_page_commits);

    /* An HLE lane that does not end normally (its guest callback failed) is
     * not compared (review N2 on #2171). */
    cosim_fixture(&s, EXP_SAME);
    s_hle_fail_flow = 1;
    rc = sr_import_call(&s, NID_PAIR, STUB_PC);
    sr_domain_cosim_last_result(&r);
    CHECK(r.outcome == SR_COSIM_OUTCOME_NOT_COMPARED && r.reason == SR_COSIM_REASON_HLE_FLOW,
          "an HLE lane with a pending flow is NOT_COMPARED (outcome %d reason %d)",
          (int)r.outcome, (int)r.reason);
    CHECK(s.flow_kind == SR_FLOW_FATAL, "the HLE lane's flow is what the caller sees");

    /* A run that ends while the host's handler waits names the open call, once, whichever thread is
     * the current one then. */
    s_current_uid = 7u;
    cosim_fixture(&s, EXP_SAME);
    s_hle_run_end = 1;
    (void)sr_import_call(&s, NID_PAIR, STUB_PC);
    CHECK(s_run_end_n == 1u && s_run_end_result.outcome == SR_COSIM_OUTCOME_NOT_COMPARED &&
              s_run_end_result.reason == SR_COSIM_REASON_HLE_FLOW && s_run_end_result.nid == NID_PAIR,
          "a run that ends inside a compared handler names the call once (%u, outcome %d reason %d)",
          s_run_end_n, (int)s_run_end_result.outcome, (int)s_run_end_result.reason);

    /* The same inside the game's own copy names that lane: the host's handler has not started. */
    cosim_fixture(&s, EXP_RUN_END);
    s_run_end_n = 0u;
    (void)sr_import_call(&s, NID_PAIR, STUB_PC);
    CHECK(s_run_end_n == 1u && s_run_end_result.outcome == SR_COSIM_OUTCOME_NOT_COMPARED &&
              s_run_end_result.reason == SR_COSIM_REASON_GUEST_FLOW && s_run_end_result.nid == NID_PAIR,
          "a run that ends inside the game's own copy names that lane (%u, outcome %d reason %d)",
          s_run_end_n, (int)s_run_end_result.outcome, (int)s_run_end_result.reason);

    /* Without guest memory there is nothing to compare. The call still gets its answer, and the
     * next one is compared again. */
    cosim_fixture(&s, EXP_V0);
    s_hle_write_addr = 0u;
    uint8_t *const arena = g_mem;
    g_mem = NULL;
    rc = sr_import_call(&s, NID_PAIR, STUB_PC);
    g_mem = arena;
    sr_domain_cosim_last_result(&r);
    CHECK(rc == (int)s_syscall_canned && r.outcome == SR_COSIM_OUTCOME_NOT_COMPARED &&
              r.reason == SR_COSIM_REASON_NO_ARENA,
          "a call without guest memory is NOT_COMPARED (outcome %d reason %d)", (int)r.outcome, (int)r.reason);
    s_hle_run_end = 1;   /* the end of the run doesn't name it again */
    g_mem = NULL;
    (void)sr_import_call(&s, NID_PAIR, STUB_PC);
    g_mem = arena;
    s_hle_run_end = 0;
    CHECK(s_run_end_n == 2u && s_run_end_result.reason == SR_COSIM_REASON_NO_ARENA,
          "a run that ends inside a call without guest memory names it once (%u, reason %d)",
          s_run_end_n, (int)s_run_end_result.reason);
    s_current_uid = 0u;
    (void)sr_import_call(&s, NID_PAIR, STUB_PC);
    sr_domain_cosim_last_result(&r);
    CHECK(r.outcome == SR_COSIM_OUTCOME_DIFF && r.first_kind == SR_COSIM_DIFF_V0,
          "the call after it is compared again (outcome %d reason %d)", (int)r.outcome, (int)r.reason);

    /* A v0 difference with equal memory. */
    cosim_fixture(&s, EXP_V0);
    s_hle_write_addr = 0u;
    rc = sr_import_call(&s, NID_PAIR, STUB_PC);
    sr_domain_cosim_last_result(&r);
    CHECK(r.outcome == SR_COSIM_OUTCOME_DIFF && r.first_kind == SR_COSIM_DIFF_V0 &&
              r.guest_v0 == 0x5EED0001u && r.hle_v0 == s_syscall_canned && r.diff_bytes == 0u,
          "v0 DIFF must carry both values (kind %d)", (int)r.first_kind);

    /* A callee-saved register the guest lane did not preserve. */
    cosim_fixture(&s, EXP_REG);
    s_hle_write_addr = 0u;
    rc = sr_import_call(&s, NID_PAIR, STUB_PC);
    sr_domain_cosim_last_result(&r);
    CHECK(r.outcome == SR_COSIM_OUTCOME_DIFF && r.first_kind == SR_COSIM_DIFF_REGISTER &&
              r.diff_reg == 16u && r.guest_reg == 0x00000BADu && r.hle_reg == COSIM_S0,
          "callee-saved DIFF must name the register (kind %d reg %u)", (int)r.first_kind,
          r.diff_reg);
    CHECK(s.r[16] == COSIM_S0, "s0 after COSIM is the HLE lane's");

    /* The guest lane reaches an import: refused (no second host effect),
     * rolled back, reported NOT_COMPARED with that import's NID. */
    cosim_fixture(&s, EXP_NESTED);
    rc = sr_import_call(&s, NID_PAIR, STUB_PC);
    sr_domain_cosim_last_result(&r);
    CHECK(s_export_ran == 1 && s_syscall_calls == 1u && s_syscall_last_nid == NID_PAIR,
          "a nested import in the guest lane must never reach HLE (%u calls, last 0x%08x)",
          s_syscall_calls, s_syscall_last_nid);
    CHECK(r.outcome == SR_COSIM_OUTCOME_NOT_COMPARED &&
              r.reason == SR_COSIM_REASON_NESTED_IMPORT && r.nested_nid == NID_HLE,
          "a nested import is NOT_COMPARED and names the import (reason %d nid 0x%08x)",
          (int)r.reason, r.nested_nid);
    CHECK(MEM_R8(COSIM_DATA) == 0xA5u && s.flow_kind == SR_FLOW_NONE &&
              rc == (int)s_syscall_canned,
          "the refused lane is rolled back and the HLE lane's result kept");

    /* The import is reached under a computed call (dispatch_call_checked, a
     * generated jalr site): the refusal unwinds through that boundary to the
     * lane's entry, the call is NOT_COMPARED and the HLE lane runs (review S1
     * on #2171). Before the fix the checked boundary ended the process. */
    cosim_fixture(&s, EXP_CHECKED);
    rc = sr_import_call(&s, NID_PAIR, STUB_PC);
    sr_domain_cosim_last_result(&r);
    CHECK(s_export_ran == 1 && s_helper_ran == 1,
          "the export and its computed callee run in the guest lane (%d, %d)", s_export_ran,
          s_helper_ran);
    CHECK(s_helper_continued == 0, "the helper does not run past the refused import");
    CHECK(s_checked_result == 1, "dispatch_call_checked tells its caller to return (got %d)",
          s_checked_result);
    CHECK(r.outcome == SR_COSIM_OUTCOME_NOT_COMPARED &&
              r.reason == SR_COSIM_REASON_NESTED_IMPORT && r.nested_nid == NID_HLE,
          "an import under a checked call is NOT_COMPARED nested-import (outcome %d reason %d)",
          (int)r.outcome, (int)r.reason);
    CHECK(s_syscall_calls == 1u && s_syscall_last_nid == NID_PAIR && rc == (int)s_syscall_canned &&
              s.flow_kind == SR_FLOW_NONE && MEM_R8(COSIM_DATA) == 0xA5u,
          "the HLE lane runs once and its result is kept (%u calls)", s_syscall_calls);
    CHECK(sr_dispatch_unwind_requested == 0, "the unwind flag is clear after the lane");

    /* The same import reached under the interpreter's handoff of a live frame to
     * a native body (dispatch_call_continue): the refusal unwinds through it too
     * (#2171 delta review N-new-2). Without its guard the process ends. */
    cosim_fixture(&s, EXP_CONTINUE);
    s_syscall_calls = 0u;
    rc = sr_import_call(&s, NID_PAIR, STUB_PC);
    sr_domain_cosim_last_result(&r);
    CHECK(s_export_ran == 1 && s_helper_ran == 1,
          "the export and its handed-off body run in the guest lane (%d, %d)", s_export_ran,
          s_helper_ran);
    CHECK(s_helper_continued == 0, "the handed-off body does not run past the refused import");
    CHECK(s_continue_result == 1, "dispatch_call_continue tells its caller to return (got %d)",
          s_continue_result);
    CHECK(r.outcome == SR_COSIM_OUTCOME_NOT_COMPARED &&
              r.reason == SR_COSIM_REASON_NESTED_IMPORT && r.nested_nid == NID_HLE,
          "an import under a handoff is NOT_COMPARED nested-import (outcome %d reason %d)",
          (int)r.outcome, (int)r.reason);
    CHECK(s_syscall_calls == 1u && s_syscall_last_nid == NID_PAIR && rc == (int)s_syscall_canned &&
              s.flow_kind == SR_FLOW_NONE && MEM_R8(COSIM_DATA) == 0xA5u,
          "the HLE lane runs once after the handoff and its result is kept (%u calls)",
          s_syscall_calls);
    CHECK(sr_dispatch_unwind_requested == 0, "the unwind flag is clear after the handoff lane");

    /* The three remaining interpreter boundaries (#2196). Each reaches the import under a
     * different one; the refusal unwinds through it to the lane's entry, the call is
     * NOT_COMPARED nested-import, and the HLE lane runs once. Before the fix each boundary
     * ended the process (exit 1). A refusal is not a rejection of the guest code, so no
     * semantic-boundary stop is written to the boot-event file the player reads. */
    {
        char events_path[512];
        const char *tmp = getenv("TEMP") ? getenv("TEMP") : getenv("TMPDIR");
        /* The process id keeps two runs started in the same second apart. */
        snprintf(events_path, sizeof events_path, "%s/nk_domain_mode_events_%lu_%lu.txt",
                 tmp ? tmp : ".", DM_SELFTEST_PID(), (unsigned long)time(NULL));
        remove(events_path);
#ifdef _WIN32
        _putenv_s("SR_BOOT_EVENT_FILE", events_path);
#else
        setenv("SR_BOOT_EVENT_FILE", events_path, 1);
#endif
        /* Positive control: the runtime's own writer must reach this file, or the
         * no-stop check after the cells would pass whatever the code does. */
        {
            dispatch_record_semantic_stop("selftest-control");
            FILE *control = fopen(events_path, "rb");
            char line[160] = {0};
            int live = control != NULL && fgets(line, sizeof line, control) != NULL &&
                       strstr(line, "boundary=selftest-control") != NULL;
            if (control) fclose(control);
            CHECK(live, "the boot-event sink is not writable, so the refusal cells cannot "
                        "prove no stop is recorded (%s)", events_path);
            remove(events_path);
        }
        static const struct { uint32_t export_addr; const char *what; } cells[] = {
            { EXP_INTERP_JAL, "an interpreted jal to a stub (the interpreter's linked call)" },
            { EXP_TAIL, "a computed TAIL to a body that calls a stub (dispatch_tail_step)" },
            { EXP_NOBOUND, "an interpreted transfer with no call boundary (dispatch)" },
        };
        for (unsigned c = 0; c < sizeof cells / sizeof cells[0]; c++) {
            cosim_fixture(&s, cells[c].export_addr);
            rc = sr_import_call(&s, NID_PAIR, STUB_PC);
            sr_domain_cosim_last_result(&r);
            CHECK(s_helper_ran == 1 && s_helper_continued == 0,
                  "%s: the body runs once and stops at the refused import (%d, %d)",
                  cells[c].what, s_helper_ran, s_helper_continued);
            CHECK(s_interp_continued == 0,
                  "%s: the interpreted caller does not run on past the refused call",
                  cells[c].what);
            CHECK(r.outcome == SR_COSIM_OUTCOME_NOT_COMPARED &&
                      r.reason == SR_COSIM_REASON_NESTED_IMPORT && r.nested_nid == NID_HLE,
                  "%s: NOT_COMPARED nested-import (outcome %d reason %d nid 0x%08x)",
                  cells[c].what, (int)r.outcome, (int)r.reason, r.nested_nid);
            CHECK(s_syscall_calls == 1u && s_syscall_last_nid == NID_PAIR &&
                      rc == (int)s_syscall_canned && s.flow_kind == SR_FLOW_NONE &&
                      MEM_R8(COSIM_DATA) == 0xA5u,
                  "%s: the HLE lane runs once and its result is kept (%u calls)",
                  cells[c].what, s_syscall_calls);
            CHECK(sr_dispatch_unwind_requested == 0 && !sr_tail_transfer.pending,
                  "%s: the unwind flag and the tail record are clear after the lane",
                  cells[c].what);
        }
        CHECK(s_nobound_result == SR_GUEST_INTERP_FLOW_FATAL,
              "a no-boundary interpreter run reports the refusal as FLOW_FATAL (got %d)",
              s_nobound_result);
        CHECK(s_nobound_returned == 1,
              "dispatch returns to its native caller with the refusal pending (%d)",
              s_nobound_returned);
        FILE *events = fopen(events_path, "rb");
        CHECK(events == NULL, "a refused import records no semantic-boundary stop (%s)",
              events_path);
        if (events) fclose(events);
        remove(events_path);
#ifdef _WIN32
        _putenv_s("SR_BOOT_EVENT_FILE", "");
#else
        unsetenv("SR_BOOT_EVENT_FILE");
#endif
    }

    /* A built-in handler reached through the late-import bridge is refused like a stub's
     * import (#2201 review S2): before, it ran inside the guest lane, so its host-side effect
     * happened in both lanes and the call could still be compared. */
    cosim_fixture(&s, EXP_LATE);
    s_late_builtin_target = LATE_TARGET;
    s_late_result = 0;
    rc = sr_import_call(&s, NID_PAIR, STUB_PC);
    sr_domain_cosim_last_result(&r);
    s_late_builtin_target = 0u;
    CHECK(s_syscall_calls == 1u && s_syscall_last_nid == NID_PAIR,
          "a late-bound built-in reached by the guest lane runs no handler (%u calls, last "
          "0x%08x)", s_syscall_calls, s_syscall_last_nid);
    CHECK(r.outcome == SR_COSIM_OUTCOME_NOT_COMPARED &&
              r.reason == SR_COSIM_REASON_NESTED_IMPORT && r.nested_nid == LATE_TARGET,
          "a late-bound built-in is NOT_COMPARED nested-import and named (outcome %d reason %d "
          "nid 0x%08x)", (int)r.outcome, (int)r.reason, r.nested_nid);
    CHECK(s_late_result == 1 && rc == (int)s_syscall_canned && s.flow_kind == SR_FLOW_NONE &&
              MEM_R8(COSIM_DATA) == 0xA5u && sr_dispatch_unwind_requested == 0,
          "the late bridge's refusal unwinds through the checked call and the HLE lane's "
          "result is kept");

    /* An interrupt that comes due inside the guest lane (#2201, widened by #2166): with the
     * LLE CPU on, an INTC configured and its source raised and enabled, the interpreter's
     * safe-point poll would take it at the lane's first instruction and run its handler
     * under the lane's import refusal and rollback. The lane holds delivery instead: the
     * handler does not run in the lane, the source stays pending, and the first safe point
     * after the lane takes it. */
    {
        const SrIntcConfig intc = { .source_count = 8u, .cpu_ip_bit = 2u };
        cosim_fixture(&s, EXP_INTERP_JAL);
        s_vector_ran = 0;
        sr_cpu_lle_set_enabled(1);
        sr_cpu_lle_set_vectors(EXP_VECTOR, EXP_VECTOR, EXP_VECTOR);
        CHECK(sr_intc_init(&intc) == 0 && sr_intc_set_enable_mask(1u) == 0 &&
                  sr_intc_raise(0u) == 0,
              "configure the synthetic INTC and raise its source");
        s.cop0[SR_CP0_STATUS] = SR_STATUS_IE | (1u << 10);   /* IE, IM2 */
        rc = sr_import_call(&s, NID_PAIR, STUB_PC);
        sr_domain_cosim_last_result(&r);
        CHECK(s_vector_ran == 0, "no interrupt handler runs inside the guest lane (%d ran)",
              s_vector_ran);
        CHECK(r.outcome == SR_COSIM_OUTCOME_NOT_COMPARED &&
                  r.reason == SR_COSIM_REASON_NESTED_IMPORT && s_syscall_calls == 1u &&
                  rc == (int)s_syscall_canned,
              "the held lane still reports its nested import and keeps the HLE lane "
              "(outcome %d reason %d)", (int)r.outcome, (int)r.reason);
        CHECK(!sr_guest_lane_hold.held && sr_guest_lane_hold.uid == 0u,
              "the hold is released when the guest lane ends");
        CHECK((sr_intc_pending_mask() & 1u) != 0u, "the source stays pending across the lane");
        CHECK(sr_cpu_poll(&s, STUB_PC) == -1 && s.flow_kind == SR_FLOW_EXCEPTION,
              "the first safe point after the lane takes the interrupt");
        sr_cpu_clear_flow(&s);
        sr_intc_reset();
        sr_cpu_lle_set_enabled(0);
        sr_cpu_lle_set_vectors(0u, 0u, 0u);
    }

    /* Dispatch refuses the guest export: NOT_COMPARED, never fatal, HLE kept. */
    cosim_fixture(&s, EXP_SAME);
    CHECK(sr_domain_bind_nid(SR_DOMAIN_MEDIA, NID_PAIRBAD) == 0, "bind the dangling pair");
    CHECK(sr_import_register_export(NID_PAIRBAD, UNOWNED_ADDR) == 0, "register it");
    rc = sr_import_call(&s, NID_PAIRBAD, STUB_PC);
    sr_domain_cosim_last_result(&r);
    CHECK(r.outcome == SR_COSIM_OUTCOME_NOT_COMPARED &&
              r.reason == SR_COSIM_REASON_GUEST_REJECTED,
          "a rejected guest export is NOT_COMPARED (reason %d)", (int)r.reason);
    CHECK(rc == (int)s_syscall_canned && s_syscall_calls == 1u && s.flow_kind == SR_FLOW_NONE,
          "a rejected guest lane leaves the HLE lane as the result");

    /* A cosim call inside the HLE lane of another is counted, not compared,
     * and leaves the outer call's result alone. */
    rc = cosim_expect_match("inner-call", setup_reenter, &s, &r);
    CHECK(s_syscall_calls == 2u && sr_domain_cosim_not_compared_count() == 1u,
          "the inner cosim call runs HLE only and counts as not compared (%u calls)",
          s_syscall_calls);
    CHECK(r.nid == NID_PAIR, "the outer result survives the inner call (nid 0x%08x)", r.nid);
    sr_domain_cosim_release();
}

/* LLE mode with a registered export: the guest body runs through the
 * production linked-call boundary and the seam reports handled. */
static void test_lle_hit(void) {
    CpuState s;
    int rc;
    fresh_state(&s);
    CHECK(sr_domain_bind_nid(SR_DOMAIN_THREADMAN, NID_LLEHIT) == 0, "bind the LLE NID");
    CHECK(sr_domain_mode_set(SR_DOMAIN_THREADMAN, SR_MODE_LLE) == 0, "select LLE");
    CHECK(sr_import_register_export(NID_LLEHIT, TEST_EXPORT) == 0, "register the export");
    sr_register(TEST_EXPORT, test_export_fn);
    s_export_ran = 0;
    s.pc = STUB_PC;
    rc = sr_import_call(&s, NID_LLEHIT, STUB_PC);
    CHECK(rc == 0, "LLE hit must report handled (got %d)", rc);
    CHECK(s_export_ran == 1, "LLE hit must run the guest export exactly once");
    CHECK(s.r[2] == 0x5EED0001u, "export result must survive (v0=0x%08x)", s.r[2]);
    CHECK(s_syscall_calls == 0u, "LLE hit must never reach HLE");
    CHECK(s.flow_kind == SR_FLOW_NONE, "clean LLE traffic must not set flow");
}

/* LLE mode without an export, and unmapped NIDs under LLE selection, fail
 * closed: negative return, FATAL flow naming the NID, HLE never reached. */
static void test_lle_miss(void) {
    CpuState s;
    int rc;
    fresh_state(&s);
    CHECK(sr_domain_bind_nid(SR_DOMAIN_THREADMAN, NID_LLE) == 0, "bind the LLE NID");
    CHECK(sr_domain_mode_set(SR_DOMAIN_THREADMAN, SR_MODE_LLE) == 0, "select LLE");
    s.pc = STUB_PC;
    rc = sr_import_call(&s, NID_LLE, STUB_PC);
    CHECK(rc != 0, "LLE miss must not report success");
    CHECK(s.flow_kind == SR_FLOW_FATAL, "LLE miss must set FATAL flow (got %u)", s.flow_kind);
    CHECK(s.flow_target == NID_LLE, "FATAL target must name the NID");
    CHECK(s_syscall_calls == 0u, "LLE miss must never reach HLE");

    /* Unmapped libraries are HLE-only even when a sibling domain runs LLE. */
    fresh_state(&s);
    CHECK(sr_domain_mode_set(SR_DOMAIN_THREADMAN, SR_MODE_LLE) == 0, "select LLE");
    rc = sr_import_call(&s, NID_HLE, STUB_PC);
    CHECK(rc == (int)s_syscall_canned, "unmapped NID must stay on HLE");
    CHECK(s.flow_kind == SR_FLOW_NONE, "HLE-only traffic must not set flow");
}

/* A registered export that dispatch rejects (no AOT body, no span) fails
 * closed instead of falling through: the interpreter lane is real here. */
static void test_lle_dispatch_reject(void) {
    CpuState s;
    int rc;
    fresh_state(&s);
    CHECK(sr_domain_bind_nid(SR_DOMAIN_THREADMAN, NID_BAD) == 0, "bind the bad NID");
    CHECK(sr_domain_mode_set(SR_DOMAIN_THREADMAN, SR_MODE_LLE) == 0, "select LLE");
    CHECK(sr_import_register_export(NID_BAD, UNOWNED_ADDR) == 0, "register the dangling export");
    s.pc = STUB_PC;
    rc = sr_import_call(&s, NID_BAD, STUB_PC);
    CHECK(rc != 0, "dispatch rejection must not report success");
    CHECK(s.flow_kind == SR_FLOW_FATAL, "dispatch rejection must set FATAL flow");
    CHECK(s.flow_target == NID_BAD, "FATAL target must name the NID");
    CHECK(s_syscall_calls == 0u, "dispatch rejection must never reach HLE");
}

/* FALLBACK mode: a miss logs once and runs HLE; a hit runs the guest with
 * no fallback accounting; a rejected dispatch fails closed (never HLE after
 * a partially executed guest body). */
static void test_fallback_lane(void) {
    CpuState s;
    int rc;
    fresh_state(&s);
    CHECK(sr_domain_bind_nid(SR_DOMAIN_IO, NID_FB) == 0, "bind the fallback NID");
    CHECK(sr_domain_bind_nid(SR_DOMAIN_IO, NID_FBHIT) == 0, "bind the fallback-hit NID");
    CHECK(sr_domain_mode_set(SR_DOMAIN_IO, SR_MODE_LLE_FALLBACK_HLE) == 0, "select fallback");
    s.pc = STUB_PC;
    rc = sr_import_call(&s, NID_FB, STUB_PC);
    CHECK(rc == (int)s_syscall_canned, "fallback miss must run HLE (got %d)", rc);
    CHECK(s_syscall_calls == 1u, "fallback miss must reach sr_syscall once");
    CHECK(sr_domain_fallback_count() == 1u, "fallback miss must be counted");
    CHECK(sr_domain_last_fallback_nid() == NID_FB, "fallback must record the NID");
    CHECK(s.flow_kind == SR_FLOW_NONE, "fallback HLE lane must not set flow");

    CHECK(sr_import_register_export(NID_FBHIT, TEST_EXPORT) == 0, "register the fallback export");
    sr_register(TEST_EXPORT, test_export_fn);
    s_export_ran = 0;
    rc = sr_import_call(&s, NID_FBHIT, STUB_PC);
    CHECK(rc == 0, "fallback hit must report handled (got %d)", rc);
    CHECK(s_export_ran == 1, "fallback hit must run the guest export");
    CHECK(s_syscall_calls == 1u, "fallback hit must never reach HLE");
    CHECK(sr_domain_fallback_count() == 1u, "fallback hit must not count as fallback");

    CHECK(sr_domain_bind_nid(SR_DOMAIN_IO, NID_BAD) == 0, "bind the dangling NID");
    CHECK(sr_import_register_export(NID_BAD, UNOWNED_ADDR) == 0, "register the dangling export");
    rc = sr_import_call(&s, NID_BAD, STUB_PC);
    CHECK(rc != 0, "fallback dispatch rejection must not report success");
    CHECK(s.flow_kind == SR_FLOW_FATAL, "fallback dispatch rejection must set FATAL flow");
    CHECK(s_syscall_calls == 1u, "fallback dispatch rejection must never reach HLE");
}

int main(void) {
    sr_mem_init();
    sr_exec_span_reset();
    /* The production lookup only resolves bodies with executable-span
     * ownership, so the synthetic export owns one span. UNOWNED_ADDR
     * deliberately owns none: that is what makes the rejection cases
     * exercise the fail-closed miss path instead of executing bytes. */
    if (!sr_exec_span_register(TEST_EXPORT, TEST_EXPORT + 0x1000u)) {
        fprintf(stderr, "FAIL: export span rejected\n");
        return 1;
    }
    test_defaults();
    test_set_get_reset();
    test_lock();
    test_library_table();
    test_nid_bindings();
    test_export_registry();
    test_hle_passthrough();
    test_cosim_lane();
    test_cosim_dual_run();
    test_lle_hit();
    test_lle_miss();
    test_lle_dispatch_reject();
    test_fallback_lane();
    sr_domain_reset_defaults();
    if (g_failed) {
        fprintf(stderr, "domain-mode selftest: FAILED\n");
        return 1;
    }
    printf("domain-mode selftest: OK\n");
    return 0;
}
