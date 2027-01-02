// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif


/*
 * nkstate selftest (#2146, #2147): the state container round trip and every refusal.
 *
 * The round trip runs real guest code through production dispatch (dispatch_call_try into
 * an analyzer-owned span with no translated body, so the interpreter floor runs it). The
 * guest is a small decoder with history: each call ("frame") advances an LCG, folds it into
 * a filter whose history lives in guest RAM, writes 16 output words, and keeps a running
 * checksum in $v1 across calls, so its next frame depends on both registers and memory.
 *
 *   uninterrupted   2N frames from a fixed start;
 *   interrupted     N frames, capture to a file, clobber the registers and the data
 *                   window, restore from the file, N more frames.
 *
 * The per-frame trace, the final CpuState and the final data window must be identical.
 * A control continues from the clobbered state without restoring and must differ, so the
 * comparison is not vacuous. No game inputs are needed.
 *
 * Recording and replay (SR_RECORD / SR_REPLAY) run the same decoder in fresh child
 * processes, with on-screen-keyboard requests answered by a fake person: a replay must end in
 * the recorded state without asking the person, and every way it can go wrong (a changed
 * word, an extra poll, an early stop, an edited or truncated file, the host clock) must end
 * in its own named verdict.
 *
 * Save states (#2146 stage 1, SR_SAVESTATE_DIR / SR_LOADSTATE) run in the same children: a
 * run saves at frame 12 and goes on to frame 24; a fresh process loads the state, is checked
 * at frame 12 and plays on to frame 24; both end in the uninterrupted run's state with the same
 * checkpoint stream, and every way a load can be refused or fail is named.
 */

#include "recomp.c"   /* arena, dispatch table, dispatch_call_try */
#include "cpu_lle.c"  /* flow helpers the linked interpreter needs */

#include "nkstate.h"
#include "nk_platform.h"
#include "osk_text_entry.h" /* SR_OSK_TEXT_PENDING */
#include "replay_checkpoint.h"
#include "vfpu_tables.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h> /* CreateProcessW: the record/replay children */
#else
#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h> /* setrlimit: a recording the disk has no room for */
#include <sys/wait.h>
#include <unistd.h>
#endif
#include <wchar.h>
#include <dirent.h>

/* No GE renderer is linked by this harness. A test may stand one in: while it holds VRAM
 * bytes not yet written back (g_sr_vram_read_pending), a CPU read first materializes them,
 * as ge.c's sr_ge_vram_read_prepare does. */
volatile int g_sr_vram_read_pending;
#define TEST_RENDERER_VRAM 0x04000100u
static const uint8_t k_test_renderer_bytes[8] = {0x5a, 0xa5, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
static int g_test_renderer_owns_vram;
static unsigned g_test_renderer_readbacks;
void sr_ge_vram_read_prepare(uint32_t addr, uint32_t width) {
    if (!g_test_renderer_owns_vram) return;
    if (addr > TEST_RENDERER_VRAM ||
        (uint64_t)addr + width < (uint64_t)TEST_RENDERER_VRAM + sizeof k_test_renderer_bytes)
        return;
    memcpy(SR_HOST_LINEAR(TEST_RENDERER_VRAM), k_test_renderer_bytes, sizeof k_test_renderer_bytes);
    g_test_renderer_owns_vram = 0;
    g_test_renderer_readbacks++;
    g_sr_vram_read_pending = 0;
}
void sr_ge_vram_write_prepare(uint32_t addr, uint32_t width) { (void)addr; (void)width; }
void sr_ge_vram_write_commit(uint32_t addr, uint32_t width) { (void)addr; (void)width; }

#include <stdlib.h>
#include <string.h>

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

uint32_t sched_current_uid(void) { return 0u; }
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
uint32_t sr_hle_resolve_late_import(uint32_t nid) { (void)nid; return 0u; }
uint32_t sr_syscall(CpuState *s, uint32_t nid) { (void)s; (void)nid; return 0u; }
void sr_yield(CpuState *s) { (void)s; }
int sr_vfpu_interp(CpuState *s, uint32_t op) { (void)s; (void)op; return 0; }
uint64_t SDL_GetTicksNS(void) { return 0u; }

/* The scheduler side of the checkpoint stream: one thread, the test machine, plus
 * g_visit_crowd more that share its state (the child's crowd=<frame> option). */
static CpuState *g_visit_cpu;
static unsigned g_visit_crowd;
void sched_for_each_thread_cpu(SrSchedThreadVisit visit, void *ctx) {
    if (!g_visit_cpu) return;
    visit(ctx, 1u, 2, 0x20, 0u, g_visit_cpu);
    for (unsigned i = 0; i < g_visit_crowd; i++) visit(ctx, 0x100u + i, 2, 0x20, 0u, g_visit_cpu);
}
uint64_t sched_vtime_us(void) { return 1234u; }
static int g_child_host_clock; /* the record/replay child's host-clock case */
int sched_clock_deterministic(void) { return !g_child_host_clock; }
/* The scheduler's host pacing for save-state play (sched.c); this harness has no scheduler. */
static int g_host_paced;
void sched_set_savestate_host_paced(int on) { g_host_paced = on; }

/* ---- harness ---------------------------------------------------------------------- */

#ifndef SR_SELFTEST_BUILD_ROOT
#define SR_SELFTEST_BUILD_ROOT "build"
#endif

static int g_failed = 0;
static unsigned g_checks = 0;

#define CHECK(cond, ...) do { \
    g_checks++; \
    if (!(cond)) { fprintf(stderr, "FAIL L%d: ", __LINE__); \
                   fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); g_failed = 1; } \
} while (0)

#define CODE_BASE   0x08810000u
#define CODE_END    0x08811000u
#define DATA_BASE   0x08900000u
#define DATA_SIZE   0x00004000u
#define STATE_ADDR  DATA_BASE            /* h, x, frame counter */
#define OUT_ADDR    (DATA_BASE + 0x100u) /* 16 words per frame */
#define FRAMES      24u                  /* N; the uninterrupted run is 2N */

enum { ZERO = 0, V1 = 3, A0 = 4, A1 = 5, T0 = 8, T1, T2, T3, T4, T5, T6, RA = 31 };

static uint32_t i_type(unsigned op, unsigned rs, unsigned rt, uint16_t imm) {
    return (op << 26) | (rs << 21) | (rt << 16) | imm;
}
static uint32_t r_type(unsigned rs, unsigned rt, unsigned rd, unsigned sa, unsigned funct) {
    return (rs << 21) | (rt << 16) | (rd << 11) | (sa << 6) | funct;
}

/* The decoder: a0 = state block, a1 = output base. */
static void install_program(void) {
    const uint32_t prog[] = {
        i_type(0x23, A0, T0, 0),            /*  0 lw    t0, 0(a0)     h            */
        i_type(0x23, A0, T1, 4),            /*  4 lw    t1, 4(a0)     x            */
        i_type(0x23, A0, T2, 8),            /*  8 lw    t2, 8(a0)     frame        */
        i_type(0x0F, 0, T3, 0x41C6),        /* 12 lui   t3, 0x41c6                 */
        i_type(0x0D, T3, T3, 0x4E6D),       /* 16 ori   t3, t3, 0x4e6d  (LCG mult) */
        i_type(0x09, ZERO, T4, 16),         /* 20 addiu t4, zero, 16               */
        r_type(0, T2, T5, 6, 0x00),         /* 24 sll   t5, t2, 6                  */
        r_type(T5, A1, T5, 0, 0x21),        /* 28 addu  t5, t5, a1                 */
        r_type(T1, T3, 0, 0, 0x19),         /* 32 multu t1, t3          loop:      */
        r_type(0, 0, T1, 0, 0x12),          /* 36 mflo  t1                         */
        i_type(0x09, T1, T1, 12345),        /* 40 addiu t1, t1, 12345              */
        r_type(0, T0, T6, 1, 0x02),         /* 44 srl   t6, t0, 1                  */
        r_type(T6, T1, T0, 0, 0x21),        /* 48 addu  t0, t6, t1    h = h/2 + x  */
        r_type(V1, T0, V1, 0, 0x26),        /* 52 xor   v1, v1, t0    running sum  */
        i_type(0x2B, T5, T0, 0),            /* 56 sw    t0, 0(t5)                  */
        i_type(0x09, T5, T5, 4),            /* 60 addiu t5, t5, 4                  */
        i_type(0x09, T4, T4, 0xFFFF),       /* 64 addiu t4, t4, -1                 */
        i_type(0x05, T4, ZERO, 0xFFF6),     /* 68 bne   t4, zero, loop             */
        0u,                                 /* 72 nop                              */
        i_type(0x09, T2, T2, 1),            /* 76 addiu t2, t2, 1                  */
        i_type(0x2B, A0, T0, 0),            /* 80 sw    t0, 0(a0)                  */
        i_type(0x2B, A0, T1, 4),            /* 84 sw    t1, 4(a0)                  */
        i_type(0x2B, A0, T2, 8),            /* 88 sw    t2, 8(a0)                  */
        0x03E00008u,                        /* 92 jr    ra                         */
        0u,                                 /* 96 nop                              */
    };
    for (uint32_t i = 0; i < sizeof prog / sizeof prog[0]; i++)
        MEM_W32_PC(CODE_BASE + i * 4u, prog[i], CODE_BASE + i * 4u);
}

static uint8_t *data_host(void) { return g_mem + (DATA_BASE - SR_RAM_BASE); }

static void fresh_machine(CpuState *s) {
    memset(s, 0, sizeof *s);
    sr_cpu_clear_flow(s);
    s->r[V1] = 0x55AA55AAu;
    memset(data_host(), 0, DATA_SIZE);
    MEM_W32(STATE_ADDR + 0u, 1u);
    MEM_W32(STATE_ADDR + 4u, 0x01234567u);
    MEM_W32(STATE_ADDR + 8u, 0u);
}

typedef struct {
    uint32_t v1, hi, lo, h, x, frame;
} FrameTrace;

static int run_frame(CpuState *s, FrameTrace *trace) {
    s->r[A0] = STATE_ADDR;
    s->r[A1] = OUT_ADDR;
    s->r[RA] = SR_HOST_RETURN_PC;
    s->pc = CODE_BASE;
    int rc = dispatch_call_try(s, CODE_BASE, SR_HOST_RETURN_PC);
    if (rc != SR_GUEST_INTERP_CALL_RETURN) {
        fprintf(stderr, "frame did not return to the host: rc=%d (%s)\n", rc,
                sr_guest_interp_result_name((SrGuestInterpResult)rc));
        return 0;
    }
    trace->v1 = s->r[V1];
    trace->hi = s->hi;
    trace->lo = s->lo;
    trace->h = MEM_R32(STATE_ADDR + 0u);
    trace->x = MEM_R32(STATE_ADDR + 4u);
    trace->frame = MEM_R32(STATE_ADDR + 8u);
    return 1;
}

/* ---- exporters for the round trip -------------------------------------------------- */

typedef struct {
    NkStateThread threads[1];
} CpuCtx;

typedef struct {
    NkStateMemRegion regions[1];
} MemCtx;

static NkStateStatus cpu_save(void *ctx, NkStateBuf *out, char *detail, size_t cap) {
    CpuCtx *c = (CpuCtx *)ctx;
    return nkstate_cpu_save(c->threads, 1u, out, detail, cap);
}
static NkStateStatus cpu_load(void *ctx, const uint8_t *p, size_t len, char *detail, size_t cap) {
    CpuCtx *c = (CpuCtx *)ctx;
    return nkstate_cpu_load(c->threads, 1u, p, len, detail, cap);
}
/* A loader that drops a field: restore must catch it. */
static NkStateStatus cpu_load_lossy(void *ctx, const uint8_t *p, size_t len, char *detail, size_t cap) {
    CpuCtx *c = (CpuCtx *)ctx;
    NkStateStatus st = nkstate_cpu_load(c->threads, 1u, p, len, detail, cap);
    if (st == NKSTATE_OK) c->threads[0].cpu->hi ^= 1u;
    return st;
}
static NkStateStatus mem_save(void *ctx, NkStateBuf *out, char *detail, size_t cap) {
    MemCtx *m = (MemCtx *)ctx;
    return nkstate_mem_save(m->regions, 1u, out, detail, cap);
}
static NkStateStatus mem_load(void *ctx, const uint8_t *p, size_t len, char *detail, size_t cap) {
    MemCtx *m = (MemCtx *)ctx;
    return nkstate_mem_load(m->regions, 1u, p, len, detail, cap);
}
static NkStateStatus ge_busy_save(void *ctx, NkStateBuf *out, char *detail, size_t cap) {
    (void)ctx; (void)out;
    snprintf(detail, cap, "a display list is mid-execution");
    return NKSTATE_NOT_QUIET;
}
static NkStateStatus never_load(void *ctx, const uint8_t *p, size_t len, char *detail, size_t cap) {
    (void)ctx; (void)p; (void)len; (void)detail; (void)cap;
    return NKSTATE_OK;
}

static NkStateIdentity test_identity(void) {
    NkStateIdentity id;
    memset(&id, 0, sizeof id);
    id.kind = NKSTATE_KIND_STATE;
    for (unsigned i = 0; i < 32u; i++) id.executable[i] = (uint8_t)(0xA0u + i);
    memcpy(id.runtime, "4f1d2c3b4a5968778695a4b3c2d1e0f001122334", 40);
    memcpy(id.disc_id, "NKTEST00001", 11);
    id.flags = NKSTATE_FLAG_DETERMINISTIC_CLOCK;
    return id;
}

static const NkStateRequirement k_required[] = {
    {"CPU ", "cpu"},
    {"MEM ", "guest memory"},
};

static CpuCtx g_cpu_ctx;
static MemCtx g_mem_ctx;

static void bind_exporters(CpuState *s, NkStateExporter ex[2]) {
    g_cpu_ctx.threads[0].uid = 1u;
    g_cpu_ctx.threads[0].cpu = s;
    g_mem_ctx.regions[0].addr = DATA_BASE;
    g_mem_ctx.regions[0].size = DATA_SIZE;
    g_mem_ctx.regions[0].host = data_host();
    NkStateExporter cpu = {"CPU ", "cpu", 1u, cpu_save, cpu_load, &g_cpu_ctx};
    NkStateExporter mem = {"MEM ", "guest memory", 1u, mem_save, mem_load, &g_mem_ctx};
    ex[0] = cpu;
    ex[1] = mem;
}

static void clobber(CpuState *s) {
    memset(s, 0xA5, sizeof *s);
    memset(data_host(), 0x5A, DATA_SIZE);
}

/* ---- the round trip ---------------------------------------------------------------- */

static void test_round_trip_continues_identically(void) {
    CpuState s;
    FrameTrace want[2u * FRAMES], got[2u * FRAMES];
    uint8_t want_data[DATA_SIZE];
    CpuState want_cpu;
    char detail[256];

    /* Uninterrupted. */
    fresh_machine(&s);
    for (uint32_t i = 0; i < 2u * FRAMES; i++)
        CHECK(run_frame(&s, &want[i]), "uninterrupted frame %u", i);
    memcpy(want_data, data_host(), DATA_SIZE);
    want_cpu = s;
    CHECK(want[2u * FRAMES - 1u].frame == 2u * FRAMES, "the guest counted %u frames",
          want[2u * FRAMES - 1u].frame);

    /* Interrupted: N frames, capture, write, clobber, read, restore, N more. */
    fresh_machine(&s);
    for (uint32_t i = 0; i < FRAMES; i++) CHECK(run_frame(&s, &got[i]), "first-half frame %u", i);

    NkStateExporter ex[2];
    bind_exporters(&s, ex);
    NkStateIdentity self = test_identity();
    static NkCheckpoint at_save, after_load;
    nk_ckpt_begin(&at_save, FRAMES);
    nk_ckpt_add_cpu(&at_save, 1u, &s);
    nk_ckpt_add_chunks(&at_save, "ram", DATA_BASE, data_host(), DATA_SIZE, 0x1000u);
    NkStateBuf image = {0};
    NkStateStatus st = nkstate_capture(&self, k_required, 2u, ex, 2u, &image, detail, sizeof detail);
    CHECK(st == NKSTATE_OK, "capture: %s %s", nkstate_status_name(st), detail);
    const char *path = SR_SELFTEST_BUILD_ROOT "/nkstate_selftest.nkstate";
    st = nkstate_write_file(path, &image, detail, sizeof detail);
    CHECK(st == NKSTATE_OK, "write: %s %s", nkstate_status_name(st), detail);
    nkstate_buf_free(&image);

    /* Control: continuing from a clobbered machine without a restore must differ. */
    {
        CpuState c;
        uint8_t keep[DATA_SIZE];
        memcpy(keep, data_host(), DATA_SIZE);
        c = s;
        clobber(&c);
        memset(data_host(), 0x5A, DATA_SIZE);
        MEM_W32(STATE_ADDR + 8u, FRAMES); /* keep the output pointer in the window */
        FrameTrace t;
        int ran = run_frame(&c, &t);
        CHECK(!ran || t.v1 != want[FRAMES].v1 || t.h != want[FRAMES].h,
              "a clobbered machine continued like the original, so the round trip proves nothing");
        memcpy(data_host(), keep, DATA_SIZE);
    }

    clobber(&s);
    NkStateBuf read = {0};
    st = nkstate_read_file(path, &read, detail, sizeof detail);
    CHECK(st == NKSTATE_OK, "read: %s %s", nkstate_status_name(st), detail);
    NkStateExpect expect = {&self, 1, ex, 2u};
    st = nkstate_restore(read.data, read.len, &expect, detail, sizeof detail);
    CHECK(st == NKSTATE_OK, "restore: %s %s", nkstate_status_name(st), detail);
    /* The restored machine digests exactly as it did when it was saved. */
    nk_ckpt_begin(&after_load, FRAMES);
    nk_ckpt_add_cpu(&after_load, 1u, &s);
    nk_ckpt_add_chunks(&after_load, "ram", DATA_BASE, data_host(), DATA_SIZE, 0x1000u);
    {
        NkCkptMismatch m;
        CHECK(nk_ckpt_compare(&at_save, &after_load, &m) == NK_CKPT_SAME,
              "the restored machine's checkpoint differs at '%s'", m.name);
    }

    for (uint32_t i = FRAMES; i < 2u * FRAMES; i++) CHECK(run_frame(&s, &got[i]), "second-half frame %u", i);
    for (uint32_t i = 0; i < 2u * FRAMES; i++)
        CHECK(memcmp(&got[i], &want[i], sizeof got[i]) == 0,
              "frame %u differs: v1 0x%08x/0x%08x h 0x%08x/0x%08x x 0x%08x/0x%08x hi 0x%08x/0x%08x", i,
              got[i].v1, want[i].v1, got[i].h, want[i].h, got[i].x, want[i].x, got[i].hi, want[i].hi);
    CHECK(memcmp(data_host(), want_data, DATA_SIZE) == 0, "the data window differs after the round trip");
    CHECK(memcmp(&s, &want_cpu, sizeof s) == 0, "the final CpuState differs after the round trip");

    /* A lossy loader is caught by the save-back check before the guest would run. */
    {
        NkStateExporter lossy[2];
        bind_exporters(&s, lossy);
        lossy[0].load = cpu_load_lossy;
        NkStateExpect e2 = {&self, 1, lossy, 2u};
        st = nkstate_restore(read.data, read.len, &e2, detail, sizeof detail);
        CHECK(st == NKSTATE_RESTORE_VERIFY, "a lossy CPU loader gave %s", nkstate_status_name(st));
        CHECK(strstr(detail, "CPU ") != NULL, "restore-verify does not name the segment: %s", detail);
    }

    /* A refusal before the first load leaves the target untouched. */
    {
        uint8_t before_data[DATA_SIZE];
        CpuState before_cpu;
        clobber(&s);
        memcpy(before_data, data_host(), DATA_SIZE);
        before_cpu = s;
        read.data[read.len - 40u] ^= 0x01u; /* inside the last payload */
        st = nkstate_restore(read.data, read.len, &expect, detail, sizeof detail);
        CHECK(st == NKSTATE_SEGMENT_HASH, "a tampered payload gave %s", nkstate_status_name(st));
        CHECK(memcmp(data_host(), before_data, DATA_SIZE) == 0 && memcmp(&s, &before_cpu, sizeof s) == 0,
              "a refused restore changed the target");
    }
    nkstate_buf_free(&read);
}

/* ---- refusals ---------------------------------------------------------------------- */

static uint8_t g_seg_a[] = "segment-a";
static uint8_t g_seg_b[] = "segment-b-longer";

static NkStateStatus buf_save(void *ctx, NkStateBuf *out, char *detail, size_t cap) {
    const uint8_t *p = (const uint8_t *)ctx;
    (void)detail; (void)cap;
    return nkstate_buf_put(out, p, strlen((const char *)p)) ? NKSTATE_OK : NKSTATE_NO_MEMORY;
}

static NkStateBuf make_image(const NkStateIdentity *id, NkStateExporter *ex, size_t n) {
    NkStateBuf image = {0};
    char detail[256];
    NkStateStatus st = nkstate_capture(id, NULL, 0u, ex, n, &image, detail, sizeof detail);
    CHECK(st == NKSTATE_OK, "make_image: %s %s", nkstate_status_name(st), detail);
    return image;
}

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

/* Recompute the file hash after editing the header or table, so a test reaches the check
 * it means to reach. */
static void rehash(NkStateBuf *b) {
    sr_vfpu_sha256(b->data, b->len - 32u, b->data + b->len - 32u);
}

static void expect_refusal(const char *what, const uint8_t *data, size_t len, const NkStateExpect *e,
                           NkStateStatus want) {
    NkStateFile f;
    char detail[256] = {0};
    NkStateStatus st = nkstate_parse(data, len, e, &f, detail, sizeof detail);
    CHECK(st == want, "%s: got %s (%s), want %s", what, nkstate_status_name(st), detail, nkstate_status_name(want));
    CHECK(st == NKSTATE_OK || detail[0] != '\0', "%s: refusal %s has no detail", what, nkstate_status_name(st));
    if (st == NKSTATE_OK) nkstate_file_free(&f);
}

#define OFF_FORMAT   8u
#define OFF_KIND     12u
#define OFF_ABI      16u
#define OFF_CPUSIZE  20u
#define OFF_EXE      24u
#define OFF_RUNTIME  56u
#define OFF_DISC     120u
#define OFF_FLAGS    136u
#define OFF_COUNT    140u
#define OFF_TABLE    144u

static void test_refusals(void) {
    NkStateIdentity self = test_identity();
    NkStateExporter ex[2] = {
        {"SEGA", "a", 1u, buf_save, never_load, g_seg_a},
        {"SEGB", "b", 2u, buf_save, never_load, g_seg_b},
    };
    NkStateExpect expect = {&self, 1, ex, 2u};
    NkStateBuf good = make_image(&self, ex, 2u);
    NkStateBuf b = {0};
    char detail[256];
    NkStateFile f;

    /* The normal and extended PSP profiles have equal backing, but different stacks. */
    NkStateExporter ram = {NKSTATE_PAGES_TAG, "guest memory", 64u, buf_save, never_load, g_seg_a};
    NkStateBuf saved = make_image(&self, &ram, 1u);
    NkStateExpect other = {&self, 1, &ram, 1u};
    for (unsigned i = 0; i < 2; i++) {
        ram.version = i ? 76u : 1u;
        CHECK(nkstate_parse(saved.data, saved.len, &other, &f, detail, sizeof detail) ==
              NKSTATE_SEGMENT_VERSION && strstr(detail, "guest RAM size mismatch"),
              "wrong RAM profile: %s", detail);
    }
    nkstate_buf_free(&saved);

    /* #6245. CPU sorts before CTRL. A rejected pad layout must not even load the CPU. */
    {
        CpuState cpu = {0};
        NkStateExporter state[3];
        bind_exporters(&cpu, state);
        state[2] = (NkStateExporter){"CTRL", "pad", 1u, buf_save, never_load, g_seg_a};
        NkStateBuf old = make_image(&self, state, 3u);
        state[2].version = NKSTATE_CTRL_VERSION;
        NkStateExpect current = {&self, 1, state, 3u};
        cpu.hi = 42u;
        NkStateStatus st = nkstate_restore(old.data, old.len, &current, detail, sizeof detail);
        CHECK(st == NKSTATE_SEGMENT_VERSION && strstr(detail, "'CTRL' version 1") && cpu.hi == 42u,
              "old pad state gave %s (%s), hi=%u", nkstate_status_name(st), detail, cpu.hi);
        nkstate_buf_free(&old);
    }

    CHECK(NKSTATE_HEADER_SIZE == OFF_TABLE, "header size %u", NKSTATE_HEADER_SIZE);
    {
        NkStateStatus st = nkstate_parse(good.data, good.len, &expect, &f, detail, sizeof detail);
        CHECK(st == NKSTATE_OK, "the good image was refused: %s %s", nkstate_status_name(st), detail);
        if (st == NKSTATE_OK) {
            CHECK(f.segment_count == 2u && memcmp(f.segments[1].payload, g_seg_b, f.segments[1].length) == 0,
                  "parsed segments differ");
            nkstate_file_free(&f);
        }
    }

#define MUTATE(label, edit, want) do { \
        nkstate_buf_put(&b, good.data, good.len); \
        { uint8_t *d = b.data; (void)d; edit; } \
        expect_refusal(label, b.data, b.len, &expect, want); \
        b.len = 0u; \
    } while (0)

    MUTATE("bad magic", d[0] = 'X', NKSTATE_BAD_MAGIC);
    MUTATE("format version", put32(d + OFF_FORMAT, 2u), NKSTATE_FORMAT_VERSION_MISMATCH);
    MUTATE("kind", put32(d + OFF_KIND, NKSTATE_KIND_RECORDING), NKSTATE_KIND_MISMATCH);
    MUTATE("abi version", put32(d + OFF_ABI, SR_CPUSTATE_ABI_VERSION + 1u), NKSTATE_ABI_VERSION);
    MUTATE("cpustate size", put32(d + OFF_CPUSIZE, (uint32_t)sizeof(CpuState) + 4u), NKSTATE_CPUSTATE_SIZE);
    MUTATE("executable", d[OFF_EXE + 31u] ^= 1u, NKSTATE_EXECUTABLE_IDENTITY);
    MUTATE("runtime", d[OFF_RUNTIME] = 'f', NKSTATE_RUNTIME_IDENTITY);
    MUTATE("disc id", d[OFF_DISC + 10u] = '2', NKSTATE_DISC_ID);
    MUTATE("unknown flag", put32(d + OFF_FLAGS, 0x3u), NKSTATE_FLAGS);
    MUTATE("not deterministic", put32(d + OFF_FLAGS, 0u), NKSTATE_CLOCK_NOT_DETERMINISTIC);
    MUTATE("too many segments", put32(d + OFF_COUNT, NKSTATE_MAX_SEGMENTS + 1u), NKSTATE_TOO_MANY_SEGMENTS);
    MUTATE("bad tag", d[OFF_TABLE] = 0x01u, NKSTATE_BAD_TAG);
    MUTATE("duplicate", memcpy(d + OFF_TABLE + NKSTATE_TABLE_ENTRY_SIZE, "SEGA", 4), NKSTATE_DUPLICATE_SEGMENT);
    MUTATE("unknown segment", memcpy(d + OFF_TABLE, "SEGZ", 4), NKSTATE_UNKNOWN_SEGMENT);
    MUTATE("segment version", put32(d + OFF_TABLE + 4u, 9u), NKSTATE_SEGMENT_VERSION);
    MUTATE("segment hash", d[OFF_TABLE + 2u * NKSTATE_TABLE_ENTRY_SIZE] ^= 1u, NKSTATE_SEGMENT_HASH);
    MUTATE("segment hash after rehash", (d[OFF_TABLE + 2u * NKSTATE_TABLE_ENTRY_SIZE] ^= 1u, rehash(&b)),
           NKSTATE_SEGMENT_HASH);
    MUTATE("file hash", d[b.len - 1u] ^= 1u, NKSTATE_FILE_HASH);
    MUTATE("hash in the table", d[OFF_TABLE + 16u] ^= 1u, NKSTATE_SEGMENT_HASH);
    {
        /* Flags bit 0 is not an identity check when the reader does not require the
         * deterministic clock, so only the file hash catches the edit. */
        NkStateExpect lax = expect;
        lax.require_deterministic_clock = 0;
        nkstate_buf_put(&b, good.data, good.len);
        put32(b.data + OFF_FLAGS, 0u);
        expect_refusal("flags edited, file hash", b.data, b.len, &lax, NKSTATE_FILE_HASH);
        b.len = 0u;
    }
    {
        /* A build with no runtime identity loads nothing, not even a file whose runtime
         * field is empty too: the two empty fields would compare equal. */
        NkStateIdentity anon = self;
        memset(anon.runtime, 0, sizeof anon.runtime);
        NkStateExpect anon_expect = expect;
        anon_expect.self = &anon;
        nkstate_buf_put(&b, good.data, good.len);
        memset(b.data + OFF_RUNTIME, 0, NKSTATE_RUNTIME_ID_LEN);
        rehash(&b);
        expect_refusal("identity-less build", b.data, b.len, &anon_expect, NKSTATE_NO_RUNTIME_IDENTITY);
        b.len = 0u;
    }
    {
        nkstate_buf_put(&b, good.data, good.len);
        nkstate_buf_put(&b, "x", 1u);
        expect_refusal("trailing bytes", b.data, b.len, &expect, NKSTATE_TRAILING_BYTES);
        b.len = 0u;
    }
    {
        /* A segment length past the end. */
        nkstate_buf_put(&b, good.data, good.len);
        put32(b.data + OFF_TABLE + 8u, 0x7FFFFFFFu);
        expect_refusal("segment length", b.data, b.len, &expect, NKSTATE_TRUNCATED);
        put32(b.data + OFF_TABLE + 8u, 0u);
        put32(b.data + OFF_TABLE + 12u, 0x80000000u); /* high word of the u64 length */
        expect_refusal("segment length high word", b.data, b.len, &expect, NKSTATE_TRUNCATED);
        b.len = 0u;
    }
    /* Every prefix of a good file is refused, never accepted and never read past. */
    for (size_t n = 0; n < good.len; n++) {
        NkStateStatus st = nkstate_parse(good.data, n, &expect, &f, detail, sizeof detail);
        if (st == NKSTATE_OK) nkstate_file_free(&f);
        CHECK(st == NKSTATE_TRUNCATED,
              "prefix of %zu bytes gave %s", n, nkstate_status_name(st));
    }
    /* The reader requires every segment it loads, and refuses one it cannot load. */
    {
        NkStateExporter three[3] = {ex[0], ex[1], {"SEGC", "c", 1u, buf_save, never_load, g_seg_a}};
        NkStateExpect more = {&self, 1, three, 3u};
        expect_refusal("missing segment", good.data, good.len, &more, NKSTATE_MISSING_SEGMENT);
        NkStateExpect fewer = {&self, 1, ex, 1u};
        expect_refusal("segment this build cannot load", good.data, good.len, &fewer, NKSTATE_UNKNOWN_SEGMENT);
    }
    nkstate_buf_free(&b);
    nkstate_buf_free(&good);
}

static NkStateStatus changing_save(void *ctx, NkStateBuf *out, char *detail, size_t cap) {
    (void)detail; (void)cap;
    return nkstate_buf_put_u32(out, ++*(uint32_t *)ctx) ? NKSTATE_OK : NKSTATE_NO_MEMORY;
}

static void test_capture_refusals(void) {
    NkStateIdentity self = test_identity();
    NkStateBuf out = {0};
    char detail[256];
    NkStateExporter ex[2] = {
        {"CPU ", "cpu", 1u, buf_save, never_load, g_seg_a},
        {"MEM ", "guest memory", 1u, buf_save, never_load, g_seg_b},
    };
    const NkStateRequirement with_ge[] = {{"CPU ", "cpu"}, {"MEM ", "guest memory"}, {"GE  ", "ge"}};
    NkStateStatus st = nkstate_capture(&self, with_ge, 3u, ex, 2u, &out, detail, sizeof detail);
    CHECK(st == NKSTATE_MISSING_EXPORTER, "a required subsystem with no exporter gave %s", nkstate_status_name(st));
    CHECK(strstr(detail, "'ge'") != NULL, "missing-exporter does not name the subsystem: %s", detail);
    CHECK(out.data == NULL && out.len == 0u, "a refused capture produced bytes");

    NkStateExporter half[2] = {ex[0], ex[1]};
    half[1].load = NULL;
    st = nkstate_capture(&self, k_required, 2u, half, 2u, &out, detail, sizeof detail);
    CHECK(st == NKSTATE_MISSING_EXPORTER && strstr(detail, "load") != NULL,
          "an exporter with no load gave %s (%s)", nkstate_status_name(st), detail);

    NkStateExporter busy[3] = {ex[0], ex[1], {"GE  ", "ge", 1u, ge_busy_save, never_load, NULL}};
    st = nkstate_capture(&self, with_ge, 3u, busy, 3u, &out, detail, sizeof detail);
    CHECK(st == NKSTATE_NOT_QUIET && strstr(detail, "mid-execution") != NULL && strstr(detail, "'ge'") != NULL,
          "a busy subsystem gave %s (%s)", nkstate_status_name(st), detail);
    CHECK(out.data == NULL, "a not-quiet capture produced bytes");

    uint32_t calls = 0;
    NkStateExporter changing = {"TEST", "changing", 1u, changing_save, never_load, &calls};
    st = nkstate_capture(&self, NULL, 0u, &changing, 1u, &out, detail, sizeof detail);
    CHECK(st == NKSTATE_NOT_HELD && calls == 2 && !out.data && strstr(detail, "TEST"),
          "a segment changed between saves: %s (%s)", nkstate_status_name(st), detail);
    nkstate_buf_free(&out);

    NkStateIdentity anon = self;
    memset(anon.runtime, 0, sizeof anon.runtime);
    st = nkstate_capture(&anon, k_required, 2u, ex, 2u, &out, detail, sizeof detail);
    CHECK(st == NKSTATE_NO_RUNTIME_IDENTITY, "a build with no runtime identity gave %s", nkstate_status_name(st));

    NkStateExporter dup[2] = {ex[0], ex[0]};
    st = nkstate_capture(&self, NULL, 0u, dup, 2u, &out, detail, sizeof detail);
    CHECK(st == NKSTATE_DUPLICATE_SEGMENT, "two exporters with one tag gave %s", nkstate_status_name(st));
}

/* The table order is the load order (nkstate_restore runs loaders in it), so a capture puts
 * the required subsystems first, in required[] order, whatever order exporters[] lists them. */
static void test_capture_writes_required_first(void) {
    NkStateIdentity self = test_identity();
    NkStateBuf out = {0};
    char detail[256];
    static uint8_t opt[] = "optional";
    NkStateExporter ex[3] = {
        {"OPT ", "optional", 1u, buf_save, never_load, opt},
        {"MEM ", "guest memory", 1u, buf_save, never_load, g_seg_b},
        {"CPU ", "cpu", 1u, buf_save, never_load, g_seg_a},
    };
    const NkStateRequirement req[] = {{"CPU ", "cpu"}, {"MEM ", "guest memory"}, {"CPU ", "cpu"}};
    NkStateStatus st = nkstate_capture(&self, req, 3u, ex, 3u, &out, detail, sizeof detail);
    CHECK(st == NKSTATE_OK, "capture with required tags last: %s %s", nkstate_status_name(st), detail);
    if (st != NKSTATE_OK) return;
    NkStateExpect expect = {&self, 1, ex, 3u};
    NkStateFile f;
    st = nkstate_parse(out.data, out.len, &expect, &f, detail, sizeof detail);
    CHECK(st == NKSTATE_OK, "parse of the ordered capture: %s %s", nkstate_status_name(st), detail);
    if (st == NKSTATE_OK) {
        static const char *want[3] = {"CPU ", "MEM ", "OPT "};
        CHECK(f.segment_count == 3u, "the capture wrote %u segments", f.segment_count);
        for (uint32_t i = 0; i < f.segment_count && i < 3u; i++)
            CHECK(memcmp(f.segments[i].tag, want[i], NKSTATE_TAG_LEN) == 0,
                  "table entry %u is '%.4s', want '%s'", i, f.segments[i].tag, want[i]);
        nkstate_file_free(&f);
    }
    nkstate_buf_free(&out);
}

static void test_segment_payload_refusals(void) {
    CpuState a, b2;
    memset(&a, 0x11, sizeof a);
    memset(&b2, 0, sizeof b2);
    NkStateThread t1[1] = {{1u, &a}}, t2[1] = {{2u, &b2}};
    NkStateBuf out = {0};
    char detail[256];
    CHECK(nkstate_cpu_save(t1, 1u, &out, detail, sizeof detail) == NKSTATE_OK, "cpu save");
    CHECK(out.len == 4u + 4u + sizeof(CpuState), "CPU segment is %zu bytes", out.len);
    CHECK(nkstate_cpu_load(t2, 1u, out.data, out.len, detail, sizeof detail) == NKSTATE_SEGMENT_PAYLOAD,
          "a state for another thread uid was loaded");
    CHECK(nkstate_cpu_load(t1, 1u, out.data, out.len - 1u, detail, sizeof detail) == NKSTATE_TRUNCATED,
          "a short CPU segment was loaded");
    nkstate_buf_free(&out);

    uint8_t src[64], dst[64];
    memset(src, 7, sizeof src);
    memset(dst, 0, sizeof dst);
    NkStateMemRegion r1[1] = {{0x08900000u, 64u, src}}, r2[1] = {{0x08900040u, 64u, dst}};
    CHECK(nkstate_mem_save(r1, 1u, &out, detail, sizeof detail) == NKSTATE_OK, "mem save");
    CHECK(nkstate_mem_load(r2, 1u, out.data, out.len, detail, sizeof detail) == NKSTATE_SEGMENT_PAYLOAD,
          "a region at another address was loaded");
    CHECK(dst[0] == 0u, "a refused region load wrote bytes");
    NkStateMemRegion r3[1] = {{0x08900000u, 64u, dst}};
    CHECK(nkstate_mem_load(r3, 1u, out.data, out.len, detail, sizeof detail) == NKSTATE_OK, "mem load");
    CHECK(memcmp(src, dst, sizeof src) == 0, "mem load copied different bytes");
    nkstate_buf_free(&out);
}

/* ---- "PAGE": the guest arena, only its pages that hold anything ------------------------ */

static void test_pages_segment(void) {
    enum { PAGES = 5 };
    static uint8_t src[PAGES * NKSTATE_PAGE_BYTES], dst[sizeof src], before[sizeof src];
    const size_t entry = 4u + (size_t)NKSTATE_PAGE_BYTES;
    NkStateBuf seg = {0}, back = {0};
    char detail[256] = "";
    memset(src, 0, sizeof src);
    src[1u * NKSTATE_PAGE_BYTES] = 1u;                        /* a page's first byte */
    src[4u * NKSTATE_PAGE_BYTES + NKSTATE_PAGE_BYTES - 1u] = 2u; /* the arena's last byte */
    memset(dst, 0xA5, sizeof dst);
    memcpy(before, dst, sizeof dst);
    CHECK(nkstate_pages_save(src, sizeof src, &seg, detail, sizeof detail) == NKSTATE_OK, "pages save: %s", detail);
    CHECK(seg.len == 12u + 2u * entry, "two held pages make a segment of %zu bytes", seg.len);

    /* Every refusal comes before a byte is written. */
    CHECK(nkstate_pages_load(dst, sizeof dst - NKSTATE_PAGE_BYTES, seg.data, seg.len, detail, sizeof detail) ==
              NKSTATE_SEGMENT_PAYLOAD, "an arena of another size was loaded");
    CHECK(nkstate_pages_load(dst, sizeof dst, seg.data, seg.len - 1u, detail, sizeof detail) ==
              NKSTATE_SEGMENT_PAYLOAD, "a short segment was loaded");
    CHECK(nkstate_pages_load(dst, sizeof dst, seg.data, 11u, detail, sizeof detail) == NKSTATE_SEGMENT_PAYLOAD,
          "a segment with no whole header was loaded");
    const uint8_t second = seg.data[12u + entry];
    seg.data[12u + entry] = 1u;   /* the first held page again */
    CHECK(nkstate_pages_load(dst, sizeof dst, seg.data, seg.len, detail, sizeof detail) == NKSTATE_SEGMENT_PAYLOAD,
          "a page named twice was loaded");
    seg.data[12u + entry] = PAGES;
    CHECK(nkstate_pages_load(dst, sizeof dst, seg.data, seg.len, detail, sizeof detail) == NKSTATE_SEGMENT_PAYLOAD,
          "a page past the arena was loaded");
    seg.data[12u + entry] = second;
    CHECK(memcmp(dst, before, sizeof dst) == 0, "a refused pages load wrote bytes");

    /* A page the segment does not hold is zero, whatever was there. */
    CHECK(nkstate_pages_load(dst, sizeof dst, seg.data, seg.len, detail, sizeof detail) == NKSTATE_OK,
          "pages load: %s", detail);
    CHECK(memcmp(src, dst, sizeof src) == 0, "the loaded arena differs");
    CHECK(nkstate_pages_save(dst, sizeof dst, &back, detail, sizeof detail) == NKSTATE_OK && back.len == seg.len &&
              memcmp(back.data, seg.data, seg.len) == 0, "the loaded arena saves back differently");
    CHECK(nkstate_pages_save(src, sizeof src - 1u, &back, detail, sizeof detail) == NKSTATE_SEGMENT_PAYLOAD,
          "an arena of a page and a part was saved");
    nkstate_buf_free(&seg);
    nkstate_buf_free(&back);
}

/* ---- "FRMS": resume frames are bound to the build that wrote them (#2172) ------------- */

typedef struct {
    NkStateThreadFrames threads[2];
    unsigned loads;
} FramesCtx;

static NkStateStatus frames_save(void *ctx, NkStateBuf *out, char *detail, size_t cap) {
    FramesCtx *c = (FramesCtx *)ctx;
    return nkstate_frames_save(c->threads, 2u, out, detail, cap);
}
static NkStateStatus frames_load(void *ctx, const uint8_t *p, size_t len, char *detail, size_t cap) {
    FramesCtx *c = (FramesCtx *)ctx;
    c->loads++;
    return nkstate_frames_load(c->threads, 2u, p, len, detail, cap);
}

static void test_frames_segment(void) {
    /* Two threads: one three frames deep, parked at a loop edge; one parked at its entry. */
    SrResumeFrame deep[3] = {
        {0x08804000u, 0x08804020u, SR_RESUME_POINT_CALL, 0x09fff000u, 0u, 0u, 0u, 0u, 0u, 0u, 0u},
        /* This body was reached by a tail transfer. */
        {0x08804100u, 0x08804118u, SR_RESUME_POINT_CALL, 0x09ffefe0u, SR_RESUME_TAIL | SR_RESUME_TAIL_COMPUTED | 3u,
         0x09ffefe8u, 0x09ffeff0u, 0x09ffefd0u, SR_RESUME_TAIL | 3u, 0x09ffefe4u, 0x09ffefd4u},
        {0x08804200u, 0x08804210u, SR_RESUME_POINT_YIELD, 0x09ffefc0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u},
    };
    SrResumeFrame shallow[1] = {{0x08804300u, 0x08804300u, SR_RESUME_POINT_ENTRY, 0x09ffd000u, 0u, 0u, 0u, 0u, 0u, 0u, 0u}};
    FramesCtx saved = {{{0x101u, 3u, 3u, deep}, {0x102u, 1u, 1u, shallow}}, 0u};
    SrResumeFrame got_deep[4], got_shallow[4];
    FramesCtx loaded = {{{0x101u, 0u, 4u, got_deep}, {0x102u, 0u, 4u, got_shallow}}, 0u};
    char detail[256];

    NkStateIdentity self = test_identity();
    const NkStateRequirement required[] = {{NKSTATE_FRAMES_TAG, "resume frames"}};
    NkStateExporter writer[1] = {{NKSTATE_FRAMES_TAG, "resume frames", NKSTATE_FRAMES_VERSION,
                                  frames_save, frames_load, &saved}};
    NkStateBuf file = {0};
    NkStateStatus st = nkstate_capture(&self, required, 1u, writer, 1u, &file, detail, sizeof detail);
    CHECK(st == NKSTATE_OK, "a state with a FRMS segment was not written: %s (%s)",
          nkstate_status_name(st), detail);
    if (st != NKSTATE_OK) return;

    /* The same build loads it, and it saves back to the same bytes. */
    NkStateExporter reader[1] = {{NKSTATE_FRAMES_TAG, "resume frames", NKSTATE_FRAMES_VERSION,
                                  frames_save, frames_load, &loaded}};
    NkStateExpect expect = {&self, 1, reader, 1u};
    st = nkstate_restore(file.data, file.len, &expect, detail, sizeof detail);
    CHECK(st == NKSTATE_OK && loaded.loads == 1u, "the writing build did not load its frames: %s (%s)",
          nkstate_status_name(st), detail);
    CHECK(loaded.threads[0].count == 3u && loaded.threads[1].count == 1u &&
          memcmp(got_deep, deep, sizeof deep) == 0 && memcmp(got_shallow, shallow, sizeof shallow) == 0,
          "the loaded frames differ from the saved ones");

    /* Another build: the generated code differs, so a body address and a point in it mean
     * something else. Refused by the file's identity before the frames loader runs. */
    NkStateIdentity other = self;
    other.executable[7] ^= 0x40u;
    memset(got_deep, 0, sizeof got_deep);
    loaded.threads[0].count = loaded.threads[1].count = 0u;
    loaded.loads = 0u;
    NkStateExpect foreign = {&other, 1, reader, 1u};
    st = nkstate_restore(file.data, file.len, &foreign, detail, sizeof detail);
    CHECK(st == NKSTATE_EXECUTABLE_IDENTITY, "frames from another build gave %s (%s)",
          nkstate_status_name(st), detail);
    CHECK(loaded.loads == 0u && loaded.threads[0].count == 0u && got_deep[0].body == 0u,
          "frames from another build reached the loader");

    /* The same build with another frame layout: refused by the segment's version. */
    NkStateExporter newer[1] = {{NKSTATE_FRAMES_TAG, "resume frames", NKSTATE_FRAMES_VERSION + 1u,
                                 frames_save, frames_load, &loaded}};
    NkStateExpect versioned = {&self, 1, newer, 1u};
    st = nkstate_restore(file.data, file.len, &versioned, detail, sizeof detail);
    CHECK(st == NKSTATE_SEGMENT_VERSION && loaded.loads == 0u, "frames of another version gave %s (%s)",
          nkstate_status_name(st), detail);
    nkstate_buf_free(&file);

    /* The payload itself: another thread, too many frames, a short payload, trailing bytes.
     * Each is refused whole. */
    NkStateBuf seg = {0};
    CHECK(nkstate_frames_save(saved.threads, 2u, &seg, detail, sizeof detail) == NKSTATE_OK, "frames save");
    CHECK(seg.len == 4u + (8u + 3u * 44u) + (8u + 44u), "FRMS segment is %zu bytes", seg.len);
    NkStateThreadFrames wrong_uid[2] = {{0x101u, 0u, 4u, got_deep}, {0x1ffu, 0u, 4u, got_shallow}};
    memset(got_deep, 0, sizeof got_deep);
    CHECK(nkstate_frames_load(wrong_uid, 2u, seg.data, seg.len, detail, sizeof detail) == NKSTATE_SEGMENT_PAYLOAD,
          "frames for another thread uid were loaded");
    CHECK(wrong_uid[0].count == 0u && got_deep[0].body == 0u, "a refused frames load wrote a frame");
    NkStateThreadFrames small[2] = {{0x101u, 0u, 2u, got_deep}, {0x102u, 0u, 4u, got_shallow}};
    CHECK(nkstate_frames_load(small, 2u, seg.data, seg.len, detail, sizeof detail) == NKSTATE_SEGMENT_PAYLOAD,
          "three frames were loaded into room for two");
    NkStateThreadFrames room[2] = {{0x101u, 0u, 4u, got_deep}, {0x102u, 0u, 4u, got_shallow}};
    CHECK(nkstate_frames_load(room, 2u, seg.data, seg.len - 4u, detail, sizeof detail) == NKSTATE_TRUNCATED,
          "a short FRMS segment was loaded");
    CHECK(nkstate_frames_load(room, 1u, seg.data, seg.len, detail, sizeof detail) == NKSTATE_SEGMENT_PAYLOAD,
          "a FRMS segment for two threads was loaded as one");
    CHECK(room[0].count == 0u && got_deep[0].body == 0u, "a refused frames load wrote a frame");
    CHECK(nkstate_buf_put_u32(&seg, 0u), "append");
    CHECK(nkstate_frames_load(room, 2u, seg.data, seg.len, detail, sizeof detail) == NKSTATE_TRUNCATED,
          "a FRMS segment with trailing bytes was loaded");
    nkstate_buf_free(&seg);
}

/* One fixed file that tools/test_nkstate.py builds byte for byte too: the same identity,
 * one segment "TEST" version 1 holding "nakagawa-state". */
#define GOLDEN_SHA256 "2be4fb0c0c28c07cc701b8a1ba35283fcaad29bee3fa8b590b9a8ac2f8555a2d"

static void test_golden(void) {
    NkStateIdentity self = test_identity();
    static uint8_t payload[] = "nakagawa-state";
    NkStateExporter ex[1] = {{"TEST", "test", 1u, buf_save, never_load, payload}};
    NkStateBuf image = make_image(&self, ex, 1u);
    uint8_t digest[32];
    char hex[65];
    sr_vfpu_sha256(image.data, image.len, digest);
    for (unsigned i = 0; i < 32u; i++) snprintf(hex + i * 2u, 3, "%02x", digest[i]);
    CHECK(SR_CPUSTATE_ABI_VERSION == 3u && sizeof(CpuState) == 1000u,
          "the golden file assumes CpuState ABI 3 and 1000 bytes; update GOLDEN_SHA256 here "
          "and in tools/test_nkstate.py together");
    CHECK(strcmp(hex, GOLDEN_SHA256) == 0, "golden file digest %s, want %s", hex, GOLDEN_SHA256);
    nkstate_buf_free(&image);
}

/* ---- checkpoints (#2147) ------------------------------------------------------------ */

#define CKPT_CHUNK 0x1000u
#define CKPT_LINE_CAP 4096u

typedef enum { INJECT_NONE, INJECT_RAM, INJECT_REG } Inject;

static void checkpoint_machine(const CpuState *s, uint64_t frame, NkCheckpoint *c) {
    nk_ckpt_begin(c, frame);
    nk_ckpt_add_cpu(c, 1u, s);
    nk_ckpt_add_chunks(c, "ram", DATA_BASE, data_host(), DATA_SIZE, CKPT_CHUNK);
}

/* 2N frames from the fixed start, one checkpoint line after each frame. */
static void run_with_checkpoints(char lines[][CKPT_LINE_CAP], Inject inject, uint32_t at) {
    CpuState s;
    static NkCheckpoint c;
    FrameTrace t;
    fresh_machine(&s);
    for (uint32_t i = 0; i < 2u * FRAMES; i++) {
        CHECK(run_frame(&s, &t), "checkpointed frame %u", i);
        if (i == at && inject == INJECT_RAM) MEM_W8(DATA_BASE + 0x2005u, (uint8_t)(MEM_R8(DATA_BASE + 0x2005u) ^ 1u));
        if (i == at && inject == INJECT_REG) s.r[V1] ^= 1u;
        checkpoint_machine(&s, i, &c);
        CHECK(nk_ckpt_format(&c, lines[i], CKPT_LINE_CAP) != 0u, "checkpoint %u did not format", i);
    }
}

/* The first differing checkpoint between two runs, as a replay reports it. */
static int first_mismatch(char a[][CKPT_LINE_CAP], char b[][CKPT_LINE_CAP], NkCkptMismatch *m) {
    static NkCheckpoint ca, cb;
    char detail[128];
    for (uint32_t i = 0; i < 2u * FRAMES; i++) {
        CHECK(nk_ckpt_parse(a[i], &ca, detail, sizeof detail), "parse a[%u]: %s", i, detail);
        CHECK(nk_ckpt_parse(b[i], &cb, detail, sizeof detail), "parse b[%u]: %s", i, detail);
        if (nk_ckpt_compare(&ca, &cb, m) != NK_CKPT_SAME) return (int)i;
    }
    return -1;
}

static void test_checkpoints(void) {
    static char a[2u * FRAMES][CKPT_LINE_CAP], b[2u * FRAMES][CKPT_LINE_CAP];
    NkCkptMismatch m;
    char detail[128];

    run_with_checkpoints(a, INJECT_NONE, 0u);
    run_with_checkpoints(b, INJECT_NONE, 0u);
    CHECK(first_mismatch(a, b, &m) == -1, "two identical runs differ at a checkpoint");
    CHECK(strncmp(a[0], "NKCKPT v=1 frame=0 n=5 cpu.00000001=", 36) == 0, "line shape: %.60s", a[0]);

    /* A memory difference is named by its chunk, at the frame it happened. */
    run_with_checkpoints(b, INJECT_RAM, 7u);
    CHECK(first_mismatch(a, b, &m) == 7 && m.kind == NK_CKPT_DIGEST && strcmp(m.name, "ram.08902000") == 0,
          "a RAM difference at frame 7 was reported as %s '%s' at frame %llu", nk_ckpt_diff_name(m.kind), m.name,
          (unsigned long long)m.frame);

    /* A register difference is named by its thread, and spreads into memory later. */
    run_with_checkpoints(b, INJECT_REG, 11u);
    CHECK(first_mismatch(a, b, &m) == 11 && m.kind == NK_CKPT_DIGEST && strcmp(m.name, "cpu.00000001") == 0,
          "a register difference at frame 11 was reported as %s '%s'", nk_ckpt_diff_name(m.kind), m.name);

    /* Lines round-trip, and a malformed one is refused with a reason. */
    {
        static NkCheckpoint c, back;
        char line[CKPT_LINE_CAP];
        CHECK(nk_ckpt_parse(a[3], &c, detail, sizeof detail), "parse: %s", detail);
        CHECK(nk_ckpt_format(&c, line, sizeof line) != 0u && strcmp(line, a[3]) == 0, "format(parse(x)) != x");
        CHECK(nk_ckpt_parse(line, &back, detail, sizeof detail) && nk_ckpt_compare(&c, &back, NULL) == NK_CKPT_SAME,
              "a parsed line compares differently");
        const char *bad[] = {
            "NKCKPT v=2 frame=0 n=0\n",
            "NKCKPT v=1 frame=0 n=1\n",
            "NKCKPT v=1 frame=0 n=0 extra\n",
            "NKCKPT v=1 frame=0 n=1 a b=00\n",
            "NKCKPT v=1 frame=x n=0\n",
        };
        for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
            CHECK(!nk_ckpt_parse(bad[i], &c, detail, sizeof detail) && detail[0], "accepted bad line %zu", i);
        CHECK(nk_ckpt_compare(&c, &c, NULL) == NK_CKPT_SAME, "a checkpoint differs from itself");
    }

    /* The line tools/test_nkstate.py parses (SHA-256 of "abc"). */
    {
        static NkCheckpoint c;
        char line[256];
        nk_ckpt_begin(&c, 42u);
        nk_ckpt_add(&c, "sched", "abc", 3u);
        CHECK(nk_ckpt_format(&c, line, sizeof line) != 0u &&
                  strcmp(line, "NKCKPT v=1 frame=42 n=1 "
                               "sched=ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad\n") == 0,
              "the pinned checkpoint line differs: %s", line);
    }

    /* Names: invalid or too long names mark the checkpoint unusable rather than truncating. */
    {
        static NkCheckpoint c;
        char line[64];
        nk_ckpt_begin(&c, 1u);
        CHECK(!nk_ckpt_add(&c, "has space", "x", 1u) && c.overflow, "a name with a space was accepted");
        CHECK(nk_ckpt_format(&c, line, sizeof line) == 0u, "an overflowed checkpoint was formatted");
        nk_ckpt_begin(&c, 1u);
        CHECK(!nk_ckpt_add(&c, "abcdefghijklmnopqrstuvwx", "x", 1u), "a 24-character name was accepted");
        nk_ckpt_begin(&c, 1u);
        CHECK(nk_ckpt_add(&c, "abcdefghijklmnopqrstuvw", "x", 1u), "a 23-character name was refused");
        static NkCheckpoint d;
        nk_ckpt_begin(&d, 1u);
        CHECK(nk_ckpt_compare(&c, &d, &m) == NK_CKPT_NAMES && strcmp(m.name, "abcdefghijklmnopqrstuvw") == 0,
              "a missing digest was not reported by name");
        /* An actual list longer than the expected one: the extra digest is named from the
         * actual list, as replay_checkpoint.h and tools/nkstate.py ckpt-diff say. */
        CHECK(nk_ckpt_compare(&d, &c, &m) == NK_CKPT_NAMES && strcmp(m.name, "abcdefghijklmnopqrstuvw") == 0,
              "an extra actual digest was not reported by its actual name (got '%s')", m.name);
        nk_ckpt_begin(&d, 2u);
        CHECK(nk_ckpt_compare(&c, &d, &m) == NK_CKPT_FRAME, "different frames were not reported");
    }
}

static void set_env(const char *name, const char *value) {
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

/* The runtime stream: SR_REPLAY_CHECKPOINTS through the VBLANK entry point hle_display.c calls. */
static void test_checkpoint_stream(void) {
    const char *path = SR_SELFTEST_BUILD_ROOT "/nkstate_selftest_checkpoints.txt";
    static const uint32_t vcounts[] = {0u, 1u, 3u, 4u, 5u, 8u}; /* windows of 2: 0 0 1 2 2 4 */
    static const uint32_t want_frames[] = {0u, 3u, 4u, 8u};
    static char text[1u << 16];
    static NkCheckpoint c;
    CpuState s;
    FrameTrace t;
    char detail[128];

    /* No file from an earlier run may stand in for the stream this run writes. */
    remove(path);
    set_env("SR_REPLAY_CHECKPOINTS", path);
    set_env("SR_REPLAY_CHECKPOINT_EVERY", "2");
    fresh_machine(&s);
    g_visit_cpu = &s;
    for (size_t i = 0; i < sizeof vcounts / sizeof vcounts[0]; i++) {
        CHECK(run_frame(&s, &t), "stream frame %zu", i);
        sr_replay_checkpoint_vblank(vcounts[i]);
    }
    g_visit_cpu = NULL;

    FILE *fp = fopen(path, "rb");
    CHECK(fp != NULL, "the checkpoint stream %s was not written", path);
    if (!fp) return;
    size_t got = fread(text, 1, sizeof text - 1u, fp);
    fclose(fp);
    text[got] = '\0';
    CHECK(strncmp(text, "NKCKPT_RUN v=1 every=2 clock=deterministic\n", 43) == 0, "stream header: %.60s", text);

    char *line = strchr(text, '\n');
    size_t n = 0;
    while (line && line[1]) {
        char *next = strchr(line + 1, '\n');
        if (next) *next = '\0';
        CHECK(nk_ckpt_parse(line + 1, &c, detail, sizeof detail), "stream line %zu: %s", n, detail);
        if (n < sizeof want_frames / sizeof want_frames[0])
            CHECK(c.frame == want_frames[n], "stream checkpoint %zu is frame %llu, want %u", n,
                  (unsigned long long)c.frame, want_frames[n]);
        /* cpu, sched, 2 VRAM chunks and 64 RAM chunks of 1 MiB. */
        CHECK(c.count == 68u && strcmp(c.digests[0].name, "cpu.00000001") == 0 &&
                  strcmp(c.digests[1].name, "sched") == 0 && strcmp(c.digests[2].name, "vram.04000000") == 0 &&
                  strcmp(c.digests[4].name, "ram.08000000") == 0 && strcmp(c.digests[67].name, "ram.0bf00000") == 0,
              "stream checkpoint %zu has %u digests starting '%s'", n, c.count, c.digests[0].name);
        n++;
        line = next;
    }
    CHECK(n == sizeof want_frames / sizeof want_frames[0], "the stream holds %zu checkpoints, want %zu", n,
          sizeof want_frames / sizeof want_frames[0]);

    /* VRAM the renderer still owns is the VRAM the guest would read: the checkpoint
     * materializes it before hashing, as every other bulk VRAM reader does, rather than
     * hashing host bytes that are not yet written back. */
    {
        static uint8_t want_chunk[1u << 20];
        static NkCheckpoint want;
        memcpy(want_chunk, SR_HOST_LINEAR(0x04000000u), sizeof want_chunk);
        memcpy(want_chunk + (TEST_RENDERER_VRAM - 0x04000000u), k_test_renderer_bytes,
               sizeof k_test_renderer_bytes);
        nk_ckpt_begin(&want, 10u);
        nk_ckpt_add(&want, "vram.04000000", want_chunk, sizeof want_chunk);
        g_test_renderer_owns_vram = 1;
        g_test_renderer_readbacks = 0;
        g_sr_vram_read_pending = 1;
        g_visit_cpu = &s;
        sr_replay_checkpoint_vblank(10u); /* window 5: a new checkpoint */
        g_visit_cpu = NULL;
        const int materialized = g_test_renderer_readbacks == 1u && !g_sr_vram_read_pending;
        g_test_renderer_owns_vram = 0;
        g_sr_vram_read_pending = 0;
        fp = fopen(path, "rb");
        got = fp ? fread(text, 1, sizeof text - 1u, fp) : 0u;
        if (fp) fclose(fp);
        text[got] = '\0';
        char *last = NULL;
        for (char *l = strchr(text, '\n'); l && l[1]; l = strchr(l + 1, '\n')) last = l + 1;
        if (last && strchr(last, '\n')) *strchr(last, '\n') = '\0';
        const int parsed = last && nk_ckpt_parse(last, &c, detail, sizeof detail);
        CHECK(materialized, "the checkpoint did not materialize renderer-owned VRAM (readbacks=%u)",
              g_test_renderer_readbacks);
        CHECK(parsed && c.frame == 10u && c.count > 2u && strcmp(c.digests[2].name, "vram.04000000") == 0 &&
                  memcmp(c.digests[2].sha256, want.digests[0].sha256, 32u) == 0,
              "the frame-10 checkpoint's vram.04000000 digest is not the renderer's VRAM contents");
    }
}

/* ---- recording and replay in fresh processes (SR_RECORD / SR_REPLAY) ------------------ */

/* The child is this binary run with --rr-child[:<option>,...]. It runs the decoder for 24
 * frames (frames=<n>) and, between frames, asks the on-screen keyboard three times:
 *   request 0 from frame 2: the person answers HELLO (text=<word>) after 3 polls;
 *   request 1 from frame 9: the person cancels after 1 poll;
 *   request 2 at frames 14-16: nobody answers, and the guest abandons it at frame 17
 *   (extra: it polls once more at frame 17 and abandons at 18).
 * After each VBLANK it takes a pad sample whose buttons and stick follow pad=<seed> (default
 * 1); pause=<frame> skips that frame's sample, as sr_ctrl_sample does when a pause is
 * requested.
 * Each answer is folded into guest memory, so it decides the rest of the run. person=<n> starts
 * the fake person at request n, as a person who answered the earlier requests before a state was
 * saved would be. Test-only
 * options: userwrite=<frame> writes a user file through the save-state gate before that frame's
 * VBLANK, and userwrite2=<frame> a second one; novblank=<frame> skips that frame's VBLANK, as a
 * runtime that falls behind does; perturb=<frame> writes one guest word after that frame; hostclock reports the host
 * clock; hardexit=<frame> stops with _Exit after that frame's VBLANK; crowd=<frame> makes the
 * scheduler report 300 more threads after that frame, more than a checkpoint holds.
 * dialogs asks the game window for six dialogs as hle_utility.c does (dialog_frame); nowindow
 * is a host that has no window for them. date=<tick> starts the guest's calendar at that host
 * date; quit=<frame> is the person asking to quit before that frame's VBLANK; filemax=<bytes>
 * is a disk that takes no more of the recording than that (POSIX); fulldisk=<frame> is one that
 * is full from that frame's VBLANK on and took a part of the next line (Windows).
 * At a normal end it prints CHILD_FINAL with the machine's state and the live keyboard calls. */

#define RR_SCRATCH (DATA_BASE + 0x3000u)
#define RR_PERTURB (DATA_BASE + 0x2000u)

/* Stand in for the HLE library in the replay child. */
static int g_jpeg_open;
int sr_jpeg_initialized(void) { return g_jpeg_open; }

static unsigned g_live_polls, g_live_abandons, g_live_request, g_live_request_polls;

typedef struct {
    unsigned frames;
    int perturb, hard_exit, osk_extra, osk_unavailable;
    char text[16];
    unsigned pad_seed;
    int pause;
    int crowd;
    int user_write;
    int user_write2;
    int no_vblank;
    int dialogs, no_window;
    unsigned date;
    int quit;
    unsigned file_max;
    int full_disk;
} ChildOptions;

static ChildOptions g_child = {24u, -1, -1, 0, 0, "HELLO", 1u, -1, -1, -1, -1, -1, 0, 0, 0u, -1, 0u, -1};

/* "--rr-child" alone, or followed by ":" and comma-separated options. Returns 0 on a bad one. */
static int parse_child_options(const char *arg) {
    static const char prefix[] = "--rr-child";
    if (strncmp(arg, prefix, sizeof prefix - 1u) != 0) return 0;
    arg += sizeof prefix - 1u;
    if (!*arg) return 1;
    if (*arg++ != ':') return 0;
    while (*arg) {
        char opt[32];
        size_t n = strcspn(arg, ",");
        if (n == 0 || n >= sizeof opt) return 0;
        memcpy(opt, arg, n);
        opt[n] = '\0';
        arg += n + (arg[n] == ',');
        if (strncmp(opt, "frames=", 7) == 0) g_child.frames = (unsigned)atoi(opt + 7);
        else if (strncmp(opt, "perturb=", 8) == 0) g_child.perturb = atoi(opt + 8);
        else if (strncmp(opt, "hardexit=", 9) == 0) g_child.hard_exit = atoi(opt + 9);
        else if (strncmp(opt, "crowd=", 6) == 0) g_child.crowd = atoi(opt + 6);
        else if (strncmp(opt, "userwrite=", 10) == 0) g_child.user_write = atoi(opt + 10);
        else if (strncmp(opt, "userwrite2=", 11) == 0) g_child.user_write2 = atoi(opt + 11);
        else if (strncmp(opt, "novblank=", 9) == 0) g_child.no_vblank = atoi(opt + 9);
        else if (strcmp(opt, "dialogs") == 0) g_child.dialogs = 1;
        else if (strcmp(opt, "nowindow") == 0) g_child.no_window = 1;
        else if (strncmp(opt, "date=", 5) == 0) g_child.date = (unsigned)atoi(opt + 5);
        else if (strncmp(opt, "quit=", 5) == 0) g_child.quit = atoi(opt + 5);
        else if (strncmp(opt, "filemax=", 8) == 0) g_child.file_max = (unsigned)atoi(opt + 8);
        else if (strncmp(opt, "fulldisk=", 9) == 0) g_child.full_disk = atoi(opt + 9);
        else if (strcmp(opt, "jpeg") == 0) g_jpeg_open = 1;
        else if (strcmp(opt, "extra") == 0) g_child.osk_extra = 1;
        else if (strcmp(opt, "osk-unavailable") == 0) g_child.osk_unavailable = 1;
        else if (strncmp(opt, "pad=", 4) == 0) g_child.pad_seed = (unsigned)atoi(opt + 4);
        else if (strncmp(opt, "pause=", 6) == 0) g_child.pause = atoi(opt + 6);
        else if (strcmp(opt, "hostclock") == 0) g_child_host_clock = 1;
        else if (strncmp(opt, "person=", 7) == 0) g_live_request = (unsigned)atoi(opt + 7);
        else if (strncmp(opt, "text=", 5) == 0 && strlen(opt + 5) < sizeof g_child.text) strcpy(g_child.text, opt + 5);
        else return 0;
    }
    return 1;
}

static int fake_live(const wchar_t *desc, const wchar_t *initial, wchar_t *out, int cap, uint32_t input_type) {
    (void)desc; (void)initial; (void)input_type;
    g_live_polls++;
    g_live_request_polls++;
    if (g_live_request == 0u && g_live_request_polls == 4u) {
        if (g_child.osk_unavailable) {
            /* A host that can show no keyboard answers at once, and the HLE declines the field
             * as a cancel (hle_utility.c, osk_decline_field). */
            g_live_request++;
            g_live_request_polls = 0;
            return SR_OSK_TEXT_UNAVAILABLE;
        }
        const char *text = g_child.text;
        int n = 0;
        for (; text[n] && n < cap - 1; n++) out[n] = (wchar_t)(unsigned char)text[n];
        out[n] = L'\0';
        g_live_request++;
        g_live_request_polls = 0;
        return 1;
    }
    if (g_live_request == 1u && g_live_request_polls == 2u) {
        g_live_request++;
        g_live_request_polls = 0;
        return 0;
    }
    return SR_OSK_TEXT_PENDING;
}

static void fake_abandon(void) {
    g_live_abandons++;
    g_live_request++;
    g_live_request_polls = 0;
}

static void fold_answer(int answer, const wchar_t *text) {
    uint32_t x = MEM_R32(STATE_ADDR + 4u);
    x = x * 33u + (uint32_t)(answer + 2);
    for (uint32_t i = 0; answer == 1 && text[i] && i < 32u; i++) {
        MEM_W16(RR_SCRATCH + 2u * i, (uint16_t)text[i]);
        x = x * 31u + (uint32_t)text[i];
    }
    MEM_W32(STATE_ADDR + 4u, x);
}

/* The fake game window's six dialogs, by number: 0 a save list, where the person picks SLOT-2
 * after 2 polls; 1 one nobody is there to answer; 2 a question answered No after 1; 3 one the
 * guest closes after 3; 4 one the window loses, failing to draw it, after 1; 5 one it then
 * cannot show. */
#define DIALOGS 6u
static unsigned g_dialog, g_dialog_polls, g_dialog_live_calls;

static int fake_dialog_host(void) {
    g_dialog_live_calls++;
    if (g_child.no_window || g_dialog == 1u) return SR_DIALOG_HOST_NONE;
    return g_dialog == 5u ? SR_DIALOG_HOST_FAILED : SR_DIALOG_HOST_SHOWN;
}

static int fake_dialog_poll(char *name, int cap) {
    static const unsigned waits[DIALOGS] = {2u, 0u, 1u, 99u, 1u, 0u};
    g_dialog_live_calls++;
    if (g_dialog_polls++ < waits[g_dialog]) return SR_DIALOG_PENDING;
    if (g_dialog != 0u) return g_dialog == 4u ? SR_DIALOG_LOST : 2;
    snprintf(name, (size_t)cap, "SLOT-2");
    return 1;
}

static void fake_dialog_abandon(void) {}

/* One frame of the guest's side, from frame 2 on: open the next dialog, or poll the open one. */
static void dialog_frame(void) {
    static int open;
    char name[SR_REPLAY_DIALOG_NAME] = "";
    int answer = 0;
    if (g_dialog >= DIALOGS) return;
    if (!open) {
        const int host = sr_replay_dialog_host(fake_dialog_host);
        g_dialog_polls = 0u;
        open = host == SR_DIALOG_HOST_SHOWN &&
               sr_replay_dialog_opened(sr_replay_dialog_served() || !g_child.no_window);
        if (open) return;
        answer = 10 + host;
    } else if (g_dialog == 3u && g_dialog_polls == 3u) {
        sr_replay_dialog_abandon(fake_dialog_abandon);
        answer = 20;
    } else {
        /* The guest counts its own polls too: g_dialog_polls is the live window's. */
        const unsigned polls = g_dialog_polls;
        answer = sr_replay_dialog_poll(name, (int)sizeof name, fake_dialog_poll);
        g_dialog_polls = polls + 1u;
        if (answer == SR_DIALOG_PENDING) return;
    }
    open = 0;
    g_dialog++;
    uint32_t x = MEM_R32(STATE_ADDR + 4u) * 41u + (uint32_t)answer;
    for (size_t i = 0; name[i]; i++) x = x * 31u + (uint8_t)name[i];
    MEM_W32(STATE_ADDR + 4u, x);
}

#ifdef _WIN32
/* Windows has no limit on a file's size to set. A second handle leaves what a filling disk took of
 * the next line at the end of the recording, and locks the file from the recorder's end on, so
 * the recorder's next write fails. The handle stays open for the rest of the run. */
static int fill_disk(void) {
    static const char part[] = "NKPAD v=1 first=";
    const HANDLE file = CreateFileA(getenv("SR_RECORD"), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    LARGE_INTEGER end;
    OVERLAPPED at = {0};
    DWORD wrote = 0;
    if (file == INVALID_HANDLE_VALUE || !GetFileSizeEx(file, &end)) return 0;
    at.Offset = end.LowPart;
    at.OffsetHigh = (DWORD)end.HighPart;
    return LockFileEx(file, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1u << 20, 0, &at) &&
           SetFilePointerEx(file, end, NULL, FILE_BEGIN) &&
           WriteFile(file, part, (DWORD)(sizeof part - 1u), &wrote, NULL) && wrote == sizeof part - 1u;
}
#endif

static unsigned long this_pid(void) {
#ifdef _WIN32
    return (unsigned long)GetCurrentProcessId();
#else
    return (unsigned long)getpid();
#endif
}

static int rr_child(void) {
    const unsigned frames = g_child.frames;
    const int perturb = g_child.perturb;
    const int hard_exit = g_child.hard_exit;
    const unsigned abandon_at = g_child.osk_extra ? 18u : 17u;
    unsigned request = 0;
    CpuState s;
    FrameTrace t;
    fresh_machine(&s);
    g_visit_cpu = &s;
    SrDirectStateConfig direct;
    if (getenv("SR_DIRECT_STATE") && sr_direct_state_config(&direct)) {
        printf("direct path %s\n", direct.save_path);
        return 0;
    }
    sr_flight_init(); /* as the runtime's startup does; inert while SR_FLIGHT is unset */
#ifndef _WIN32
    if (g_child.file_max) {
        const struct rlimit limit = {g_child.file_max, g_child.file_max};
        signal(SIGXFSZ, SIG_IGN); /* the write fails, as on a full disk */
        if (setrlimit(RLIMIT_FSIZE, &limit) != 0) return 91;
    }
#endif
    if (g_child.date) {
        uint64_t tick = g_child.date;
        if (!sr_replay_calendar(&tick)) tick = 2012u; /* the deterministic clock's fixed date */
        MEM_W32(STATE_ADDR + 4u, MEM_R32(STATE_ADDR + 4u) + (uint32_t)tick);
    }
    for (unsigned f = 0; f < frames; f++) {
        if (!run_frame(&s, &t)) return 90;
        /* One flight event per frame, standing in for the scheduler's picks: the record a
         * replay mismatch freezes. It reads nothing and changes no guest state. */
        sr_flight_record(SR_FLIGHT_CLASS_SCHED, SR_FLIGHT_KIND_SCHED_PICK, f, 0u, 0u, 0u);
        if ((int)f == perturb) MEM_W32(RR_PERTURB, 0xDEADBEEFu);
        if ((int)f == g_child.crowd) g_visit_crowd = 300u;
        wchar_t out[64] = L"init";
        if ((request == 0u && f >= 2u) || (request == 1u && f >= 9u)) {
            int r = sr_replay_osk_poll(L"name", L"init", out, 64, 0u, fake_live);
            if (r == SR_OSK_TEXT_UNAVAILABLE) {
                fputs("CHILD_OSK_UNAVAILABLE\n", stderr);
                r = 0; /* declined: the guest is told the field was cancelled */
            }
            if (r != SR_OSK_TEXT_PENDING) {
                fold_answer(r, out);
                request++;
            }
        } else if (request == 2u && f >= 14u) {
            if (f == abandon_at) {
                sr_replay_osk_abandon(fake_abandon);
                fold_answer(-1, out);
                request++;
            } else {
                (void)sr_replay_osk_poll(L"name", L"init", out, 64, 0u, fake_live);
            }
        }
        if (g_child.dialogs && f >= 2u) dialog_frame();
        if ((int)f == g_child.quit) {
            sr_replay_quit_requested();
            MEM_W32(RR_PERTURB, 0xDEADBEEFu); /* the exit callback runs, in this run only */
        }
        /* userwrite=<frame>: the guest writes a user file before this VBLANK, through the gate
         * every Memory Stick, savedata and registry write passes (replay_checkpoint.h). */
        if ((int)f == g_child.user_write) sr_savestate_user_write("test-write");
        if ((int)f == g_child.user_write2) sr_savestate_user_write("test-write-2");
#ifdef _WIN32
        if ((int)f == g_child.full_disk && !fill_disk()) return 92;
#endif
        if ((int)f != g_child.no_vblank) sr_replay_checkpoint_vblank(f);
        if ((int)f == hard_exit) {
            fflush(stderr);
            _Exit(0);
        }
        /* This VBLANK's pad sample, taken as sr_ctrl_sample takes it: skipped while a pause is
         * requested, otherwise final once the keyboard has had its say, then folded into the
         * decoder's state so every later frame depends on it. */
        {
            uint32_t b = ((f / 3u) * g_child.pad_seed * 0x1111u) & 0xF3F9u;
            uint8_t lx = (uint8_t)(128u + f / 4u), ly = (uint8_t)(100u + g_child.pad_seed);
            int kb = (f % 7u) == 6u;
            if (!sr_replay_pad_skip((int)f == g_child.pause)) {
                sr_replay_pad_sample(&b, &lx, &ly, &kb);
                MEM_W32(STATE_ADDR + 4u, MEM_R32(STATE_ADDR + 4u) * 37u + b + ((uint32_t)lx << 16) +
                                             ((uint32_t)ly << 24) + (uint32_t)kb);
            }
        }
    }
    fprintf(stderr, "CHILD_FINAL v1=%08x h=%08x x=%08x frame=%u live_polls=%u live_abandons=%u pid=%lu\n", s.r[V1],
            MEM_R32(STATE_ADDR), MEM_R32(STATE_ADDR + 4u), MEM_R32(STATE_ADDR + 8u), g_live_polls, g_live_abandons,
            this_pid());
    fprintf(stderr, "CHILD_HOST paced=%d dialog_calls=%u dialogs=%u\n", g_host_paced, g_dialog_live_calls, g_dialog);
    fflush(stderr);
    exit(0);
}

/* Run this binary with one argument, its stdout and stderr in errpath; the exit status, or
 * -1 when it could not be started or waited for. */
static int run_child(const char *mode, const char *errpath) {
#ifdef _WIN32
    wchar_t self[2048], command[2560], werr[1024], wmode[256];
    DWORD n = GetModuleFileNameW(NULL, self, 2048);
    if (n == 0 || n >= 2048) return -1;
    if (MultiByteToWideChar(CP_UTF8, 0, errpath, -1, werr, 1024) <= 0) return -1;
    if (MultiByteToWideChar(CP_UTF8, 0, mode, -1, wmode, 256) <= 0) return -1;
    if (swprintf(command, 2560, L"\"%ls\" %ls", self, wmode) < 0) return -1;
    SECURITY_ATTRIBUTES sa;
    ZeroMemory(&sa, sizeof sa);
    sa.nLength = sizeof sa;
    sa.bInheritHandle = TRUE;
    HANDLE out = CreateFileW(werr, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, CREATE_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, NULL);
    if (out == INVALID_HANDLE_VALUE) return -1;
    STARTUPINFOW startup;
    PROCESS_INFORMATION child;
    ZeroMemory(&startup, sizeof startup);
    startup.cb = sizeof startup;
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = out;
    startup.hStdError = out;
    if (!CreateProcessW(NULL, command, NULL, NULL, TRUE, 0, NULL, NULL, &startup, &child)) {
        CloseHandle(out);
        return -1;
    }
    CloseHandle(out);
    DWORD status = 0;
    const int waited = WaitForSingleObject(child.hProcess, INFINITE) == WAIT_OBJECT_0 &&
                       GetExitCodeProcess(child.hProcess, &status);
    CloseHandle(child.hThread);
    CloseHandle(child.hProcess);
    return waited ? (int)status : -1;
#else
    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid == 0) {
        int fd = open(errpath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) _exit(126);
        dup2(fd, 1);
        dup2(fd, 2);
        close(fd);
        execl("/proc/self/exe", "nkstate_selftest", mode, (char *)NULL);
        _exit(127);
    }
    if (pid < 0) return -1;
    int status = 0;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) return -1;
    return WEXITSTATUS(status);
#endif
}

static char *slurp(const char *path, size_t *len_out) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    size_t cap = 1u << 16, len = 0;
    char *buf = (char *)malloc(cap + 1u);
    size_t got;
    while (buf && (got = fread(buf + len, 1, cap - len, fp)) > 0) {
        len += got;
        if (len == cap) {
            char *n = (char *)realloc(buf, cap * 2u + 1u);
            if (!n) { free(buf); buf = NULL; break; }
            buf = n;
            cap *= 2u;
        }
    }
    fclose(fp);
    if (buf) buf[len] = '\0';
    if (len_out) *len_out = len;
    return buf;
}

static int spit(const char *path, const char *text, size_t len) {
    FILE *fp = fopen(path, "wb");
    if (!fp) return 0;
    const int ok = fwrite(text, 1, len, fp) == len;
    return fclose(fp) == 0 && ok;
}

#define RR_REC   SR_SELFTEST_BUILD_ROOT "/nkstate_rr_record.txt"
#define RR_CUT   SR_SELFTEST_BUILD_ROOT "/nkstate_rr_cut.txt"
#define RR_EDIT  SR_SELFTEST_BUILD_ROOT "/nkstate_rr_edited.txt"
#define RR_OUT   SR_SELFTEST_BUILD_ROOT "/nkstate_rr_child.log"
#define RR_FLIGHT     SR_SELFTEST_BUILD_ROOT "/nkstate_rr_flight.json"
#define RR_FLIGHT_REF SR_SELFTEST_BUILD_ROOT "/nkstate_rr_flight_armed.json"

static char g_child_args[128]; /* the next child's options, comma-separated */

static void rr_opt(const char *opt) {
    if (g_child_args[0]) strcat(g_child_args, ",");
    strcat(g_child_args, opt);
}

static void rr_env(const char *record, const char *replay) {
    set_env("SR_RECORD", record);
    set_env("SR_RECORD_PLAYED", "");
    set_env("SR_REPLAY", replay);
    set_env("SR_REPLAY_CHECKPOINTS", "");
    set_env("SR_REPLAY_CHECKPOINT_EVERY", "4");
    set_env("SR_DISC_ID", "");
    set_env("SR_FLIGHT", "");
    set_env("SR_FLIGHT_TRIGGER", "");
    set_env("SR_FLIGHT_OUTPUT", "");
    set_env("SR_DIRECT_STATE", "");
    set_env("SR_SAVESTATE_DIR", "");
    set_env("SR_SAVESTATE_AT", "");
    set_env("SR_LOADSTATE", "");
    g_child_args[0] = '\0';
}

/* Run the child; returns its log (caller frees) and stores its status. */
static char *rr_run(int *status) {
    char mode[160] = "--rr-child";
    if (g_child_args[0]) {
        strcat(mode, ":");
        strcat(mode, g_child_args);
    }
    *status = run_child(mode, RR_OUT);
    char *log = slurp(RR_OUT, NULL);
    if (!log) return calloc(1, 1);
    /* The child's stderr is a text stream: on Windows its lines end in CR LF. */
    char *w = log;
    for (const char *r = log; *r; r++)
        if (*r != '\r') *w++ = *r;
    *w = '\0';
    return log;
}

static const char *final_line(const char *log, char *out, size_t cap) {
    const char *p = strstr(log, "CHILD_FINAL ");
    out[0] = '\0';
    if (!p) return out;
    size_t n = 0;
    while (p[n] && p[n] != '\n' && p[n] != '\r' && n + 1u < cap) n++;
    memcpy(out, p, n);
    out[n] = '\0';
    return out;
}

/* The pid= field of CHILD_FINAL, or 0. */
static unsigned long final_pid(const char *log) {
    char line[200];
    const char *p = strstr(final_line(log, line, sizeof line), " pid=");
    return p ? strtoul(p + 5, NULL, 10) : 0ul;
}

/* The state part of CHILD_FINAL, without the live-call counts. */
static void final_state(const char *log, char *out, size_t cap) {
    final_line(log, out, cap);
    char *live = strstr(out, " live_polls=");
    if (live) *live = '\0';
}

/* A file's text with CR removed (caller frees), or an empty string. */
static char *slurp_text(const char *path) {
    char *text = slurp(path, NULL);
    if (!text) return calloc(1, 1);
    char *w = text;
    for (const char *r = text; *r; r++)
        if (*r != '\r') *w++ = *r;
    *w = '\0';
    return text;
}

/* The flight recorder at the first divergent checkpoint (#2147). The perturbed replay (one
 * guest word changed after frame 6) mismatches at the frame-8 checkpoint. The child records
 * one sched-pick per frame before that frame's VBLANK, so the newest event at the mismatch
 * is pick 9 (frame 8), and the newest at the last matching checkpoint (frame 4) is pick 5.
 * A ring of 4 cannot hold the five picks from 5 to 9; a ring of 8 can. */
static void test_replay_mismatch_flight(void) {
    int st;
    char *log, *bundle, *armed;

    /* The mismatch arms the checkpoint trigger at the newest event and freezes the record
     * there: terminal "trigger", not the "exit" a mismatch used to leave. The ring lost pick 5,
     * so stderr names the next run's trigger, anchored there. */
    rr_env("", RR_REC);
    rr_opt("perturb=6");
    set_env("SR_FLIGHT", "sched;4");
    set_env("SR_FLIGHT_OUTPUT", RR_FLIGHT);
    remove(RR_FLIGHT);
    log = rr_run(&st);
    CHECK(st == 1 && strstr(log, "REPLAY_MISMATCH frame=8 index=2 kind=digest digest=ram.08900000\n") != NULL,
          "perturbed replay under SR_FLIGHT: exit %d: %.300s", st, log);
    CHECK(strstr(log, "SR_FLIGHT: the replay mismatch froze the record at event 9 (SR_FLIGHT_TRIGGER=checkpoint:3:9:0)\n") != NULL,
          "the mismatch did not freeze the flight record at its newest event: %.400s", log);
    CHECK(strstr(log, "SR_FLIGHT: to keep the events after the last matching checkpoint (frame 4), replay again with "
                      "the same SR_FLIGHT and SR_FLIGHT_TRIGGER=checkpoint:3:5:3\n") != NULL,
          "the mismatch did not name the next run's trigger: %.400s", log);
    free(log);
    bundle = slurp_text(RR_FLIGHT);
    CHECK(strstr(bundle, "\"enabled_classes\": [\"sched\"], \"limit\": 4, \"recorded\": 9, \"dropped\": 5, ") != NULL,
          "the frozen record does not end at pick 9: %.600s", bundle);
    CHECK(strstr(bundle, "\"mode\": \"checkpoint\", \"pc\": null, \"ge_draw\": null, "
                         "\"checkpoint\": {\"kind\": 3, \"occurrence\": 9, \"after\": 0}, \"fired\": 1}") != NULL,
          "the bundle's policy is not checkpoint:3:9:0: %.600s", bundle);
    CHECK(strstr(bundle, "\"reason\": \"trigger\", \"sequence\": 9, \"kind\": 3, \"arg0\": 9") != NULL &&
              strstr(bundle, "\"reason\": \"exit\"") == NULL,
          "the bundle's terminal is not the trigger at pick 9: %.600s", bundle);

    /* A run armed with that spec from the start writes the same bundle: the mismatch armed the
     * production checkpoint mode; it did not make up a record. (Byte equality holds here because
     * this fixture has no thread table and no refusals, which are read when a bundle is written.) */
    rr_env("", RR_REC);
    rr_opt("perturb=6");
    set_env("SR_FLIGHT", "sched;4");
    set_env("SR_FLIGHT_TRIGGER", "checkpoint:3:9:0");
    set_env("SR_FLIGHT_OUTPUT", RR_FLIGHT_REF);
    remove(RR_FLIGHT_REF);
    log = rr_run(&st);
    CHECK(st == 1 && strstr(log, "SR_FLIGHT: the replay mismatch left the armed SR_FLIGHT_TRIGGER mode in charge\n") != NULL,
          "a mismatch overrode the armed mode: exit %d: %.400s", st, log);
    free(log);
    armed = slurp_text(RR_FLIGHT_REF);
    CHECK(armed[0] != '\0' && strcmp(bundle, armed) == 0,
          "the mismatch's bundle differs from a run armed with checkpoint:3:9:0:\n%.600s\n---\n%.600s", bundle, armed);
    free(armed);
    free(bundle);

    /* The next run, armed as the mismatch said, opens its window at pick 5 and keeps the three
     * picks after it, the first events after the last matching checkpoint: the window fills
     * and freezes the record at pick 8, before the mismatch. */
    rr_env("", RR_REC);
    rr_opt("perturb=6");
    set_env("SR_FLIGHT", "sched;4");
    set_env("SR_FLIGHT_TRIGGER", "checkpoint:3:5:3");
    set_env("SR_FLIGHT_OUTPUT", RR_FLIGHT);
    remove(RR_FLIGHT);
    log = rr_run(&st);
    CHECK(st == 1 && strstr(log, "REPLAY_MISMATCH frame=8 index=2 ") != NULL &&
              strstr(log, "SR_FLIGHT: the replay mismatch left the armed SR_FLIGHT_TRIGGER mode in charge\n") != NULL &&
              strstr(log, "replay again") == NULL,
          "next run: exit %d: %.400s", st, log);
    free(log);
    bundle = slurp_text(RR_FLIGHT);
    CHECK(strstr(bundle, "\"checkpoint\": {\"kind\": 3, \"occurrence\": 5, \"after\": 3}, \"fired\": 1}") != NULL &&
              strstr(bundle, "\"reason\": \"trigger\", \"sequence\": 5, \"kind\": 3, \"arg0\": 5") != NULL &&
              strstr(bundle, "\"limit\": 4, \"recorded\": 8, \"dropped\": 4, ") != NULL,
          "the next run did not keep picks 5 to 8: %.800s", bundle);
    free(bundle);

    /* A ring of 8 already holds every pick since the last matching checkpoint, so the mismatch
     * freezes it and names no next run. */
    rr_env("", RR_REC);
    rr_opt("perturb=6");
    set_env("SR_FLIGHT", "sched;8");
    set_env("SR_FLIGHT_OUTPUT", RR_FLIGHT);
    remove(RR_FLIGHT);
    log = rr_run(&st);
    CHECK(st == 1 && strstr(log, "SR_FLIGHT: the replay mismatch froze the record at event 9 (SR_FLIGHT_TRIGGER=checkpoint:3:9:0)\n") != NULL &&
              strstr(log, "replay again") == NULL,
          "ring of 8: exit %d: %.400s", st, log);
    free(log);
    bundle = slurp_text(RR_FLIGHT);
    CHECK(strstr(bundle, "\"limit\": 8, \"recorded\": 9, \"dropped\": 1, ") != NULL &&
              strstr(bundle, "\"reason\": \"trigger\", \"sequence\": 9, \"kind\": 3, \"arg0\": 9") != NULL,
          "ring of 8: the record is not frozen at pick 9: %.600s", bundle);
    free(bundle);

    /* Without SR_FLIGHT the mismatch says nothing about the recorder. */
    rr_env("", RR_REC);
    rr_opt("perturb=6");
    log = rr_run(&st);
    CHECK(st == 1 && strstr(log, "SR_FLIGHT") == NULL, "a mismatch without SR_FLIGHT mentioned it: %.300s", log);
    free(log);
    rr_env("", "");
}

static void test_record_replay(void) {
    int st;
    char *log, *rec;
    char want[160], got[160], line[200];
    size_t rec_len = 0;

    /* Record, with a pause requested at frame 11. The file is removed first, so a recording
     * left by an earlier run cannot stand in for one this child never wrote. */
    remove(RR_REC);
    rr_env(RR_REC, "");
    rr_opt("pause=11");
    log = rr_run(&st);
    CHECK(st == 0, "record child exit %d: %.300s", st, log);
    final_state(log, want, sizeof want);
    CHECK(want[0] != '\0', "record child printed no final state: %.300s", log);
    const unsigned long record_pid = final_pid(log);
    free(log);
    rec = slurp(RR_REC, &rec_len);
    CHECK(rec != NULL, "SR_RECORD wrote no file");
    if (!rec) return;
    CHECK(strncmp(rec, "NKREC v=1 every=4 clock=deterministic exe=", 42) == 0, "record header: %.120s", rec);
    CHECK(strstr(rec, " disc=- abi=") != NULL, "record header disc field: %.200s", rec);
    CHECK(strstr(rec, "\nNKANSW v=1 call=osk request=0 pending=3 result=ok units=00000048000000450000004c0000004c0000004f\n") != NULL,
          "request 0 (HELLO after 3 polls) not recorded");
    CHECK(strstr(rec, "\nNKANSW v=1 call=osk request=1 pending=1 result=cancel units=-\n") != NULL,
          "request 1 (cancel after 1 poll) not recorded");
    CHECK(strstr(rec, "\nNKANSW v=1 call=osk request=2 pending=3 result=open units=-\n") != NULL,
          "request 2 was not written as open at the frame-16 checkpoint");
    CHECK(strstr(rec, "\nNKANSW v=1 call=osk request=2 pending=3 result=abandoned units=-\n") != NULL,
          "request 2's abandon not recorded");
    CHECK(strstr(rec, "\nNKPAD v=1 first=0 count=3 value=00000000.128.101.0\n") != NULL,
          "the first pad run (frames 0-2) not recorded");
    CHECK(strstr(rec, "\nNKPAD v=1 first=11 count=1 value=skip\n") != NULL, "the pause at frame 11 not recorded");
    CHECK(strstr(rec, ".1\n") != NULL, "no pad sample the keyboard took was recorded");
    CHECK(rec_len > 20u && strcmp(rec + rec_len - 20u, "\nNKREC_END frame=23\n") == 0, "record end line: %s",
          rec_len > 40u ? rec + rec_len - 40u : rec);
    {
        unsigned ckpts = 0;
        for (const char *p = rec; (p = strstr(p, "\nNKCKPT v=1 frame=")) != NULL; p++) ckpts++;
        CHECK(ckpts == 6u, "the recording holds %u checkpoints, want 6 (frames 0,4,..,20)", ckpts);
    }

    /* Replay in a fresh process, with a person who would type something else. */
    rr_env("", RR_REC);
    rr_opt("text=WORLD");
    rr_opt("pad=2");
    rr_opt("pause=5");
    log = rr_run(&st);
    final_state(log, got, sizeof got);
    CHECK(st == 0, "replay child exit %d: %.300s", st, log);
    CHECK(strstr(log, "REPLAY_COMPLETE frame=23 checkpoints=6 answers=3\n") != NULL, "no REPLAY_COMPLETE: %.300s", log);
    CHECK(strstr(log, "REPLAY_NOT_RUN") == NULL && strstr(log, "REPLAY_MISMATCH") == NULL, "replay verdicts: %.300s", log);
    CHECK(strcmp(got, want) == 0, "replay ended in a different state:\n  record %s\n  replay %s", want, got);
    CHECK(strstr(final_line(log, line, sizeof line), " live_polls=0 live_abandons=0") != NULL,
          "the replay asked the live keyboard: %s", line);
    /* The recording was made in one child process and replayed in another, each started from
     * the executable (run_child), the second after the first had exited; neither is this test
     * process. The two children's pids are not compared: a pid may be reused once its process
     * has exited. */
    {
        const unsigned long replay_pid = final_pid(log);
        CHECK(record_pid != 0ul && replay_pid != 0ul && record_pid != this_pid() && replay_pid != this_pid(),
              "record pid %lu, replay pid %lu, test pid %lu: a side ran in the test process", record_pid, replay_pid,
              this_pid());
    }
    free(log);

    /* Control: the same live run with the other person's text ends elsewhere, so the answer
     * the replay served is what made it match. */
    rr_env("", "");
    rr_opt("text=WORLD");
    rr_opt("pad=2");
    log = rr_run(&st);
    final_state(log, got, sizeof got);
    CHECK(st == 0 && got[0] && strcmp(got, want) != 0, "control run (no replay, WORLD) matched the recording: %s", got);
    free(log);

    /* Control: the recording's own person and pad, without the pause, end elsewhere, so the
     * skipped sample the replay reproduced is part of what made it match. */
    rr_env("", "");
    log = rr_run(&st);
    final_state(log, got, sizeof got);
    CHECK(st == 0 && got[0] && strcmp(got, want) != 0, "control run (no pause) matched the recording: %s", got);
    free(log);

    /* One guest word changed after frame 6: the frame-8 checkpoint names its chunk. */
    rr_env("", RR_REC);
    rr_opt("perturb=6");
    log = rr_run(&st);
    CHECK(st == 1 && strstr(log, "REPLAY_MISMATCH frame=8 index=2 kind=digest digest=ram.08900000\n") != NULL,
          "perturbed replay: exit %d: %.300s", st, log);
    CHECK(strstr(log, "REPLAY_NOT_RUN") == NULL && strstr(log, "CHILD_FINAL") == NULL,
          "a mismatch did not stop the run with one verdict: %.300s", log);
    free(log);
    test_replay_mismatch_flight();

    /* 300 more threads after frame 6: the frame-8 checkpoint cannot hold them. The verdict
     * keeps the documented shape, with the frame and index where the replay stopped. */
    rr_env("", RR_REC);
    rr_opt("crowd=6");
    log = rr_run(&st);
    CHECK(st == 1 && strstr(log, "REPLAY_MISMATCH frame=8 index=2 kind=overflow digest=-\n") != NULL,
          "overflowing replay checkpoint: exit %d: %.300s", st, log);
    CHECK(strstr(log, "reason=checkpoint-overflow") == NULL && strstr(log, "REPLAY_NOT_RUN") == NULL &&
              strstr(log, "CHILD_FINAL") == NULL,
          "an overflowing replay checkpoint did not stop with one documented verdict: %.300s", log);
    free(log);

    /* The guest polls a request the recording abandoned. */
    rr_env("", RR_REC);
    rr_opt("extra");
    log = rr_run(&st);
    CHECK(st == 1 && strstr(log, "REPLAY_MISSING_ANSWER call=osk request=2 frame=16 detail=polled-after-abandon\n") != NULL,
          "extra poll: exit %d: %.300s", st, log);
    free(log);

    /* A replay that stops early is not a pass. */
    rr_env("", RR_REC);
    rr_opt("frames=10");
    log = rr_run(&st);
    CHECK(strstr(log, "REPLAY_NOT_RUN reached=9 end=23 checkpoints=3/6\n") != NULL && strstr(log, "REPLAY_COMPLETE") == NULL,
          "short replay: exit %d: %.300s", st, log);
    free(log);

    /* Refusals, each before the guest runs. */
    {
        static const struct {
            const char *what, *find, *replace, *want;
        } edits[] = {
            {"another executable", " exe=", " exe=0", "REPLAY_REFUSED reason=executable-identity line=1\n"},
            {"another disc", " disc=- ", " disc=ULUS10000 ", "REPLAY_REFUSED reason=disc-id line=1\n"},
            {"another CpuState ABI", " abi=", " abi=9", "REPLAY_REFUSED reason=abi-version line=1\n"},
            {"a host-clock recording", "clock=deterministic", "clock=host", "REPLAY_REFUSED reason=clock-not-deterministic line=1\n"},
            {"an unknown line", "\nNKREC_END", "\nNKWHAT x=1\nNKREC_END", "REPLAY_REFUSED reason=unknown-line line="},
            {"a request out of order", "request=1 pending=1", "request=4 pending=1", "REPLAY_REFUSED reason=answer-order line="},
            /* request + 1 wraps to 0 in 32 bits, which once matched an empty answer list. */
            {"the largest request first", "call=osk request=0 ", "call=osk request=4294967295 ",
             "REPLAY_REFUSED reason=answer-order line="},
            {"a bad answer unit", "units=00000048", "units=0000004G", "REPLAY_REFUSED reason=malformed-answer line="},
            {"a not-a-recording file", "NKREC v=1 ", "NKREX v=1 ", "REPLAY_REFUSED reason=bad-magic line=1\n"},
            {"a gap in the pad samples", "NKPAD v=1 first=0 count=", "NKPAD v=1 first=1 count=", "REPLAY_REFUSED reason=pad-order line="},
            {"a bad pad value", "value=skip", "value=skop", "REPLAY_REFUSED reason=malformed-pad line="},
        };
        for (size_t i = 0; i < sizeof edits / sizeof edits[0]; i++) {
            const char *at = strstr(rec, edits[i].find);
            CHECK(at != NULL, "edit '%s' found no '%s'", edits[i].what, edits[i].find);
            if (!at) continue;
            const size_t head = (size_t)(at - rec), fl = strlen(edits[i].find), rl = strlen(edits[i].replace);
            char *ed = (char *)malloc(rec_len + rl + 1u);
            memcpy(ed, rec, head);
            memcpy(ed + head, edits[i].replace, rl);
            memcpy(ed + head + rl, at + fl, rec_len - head - fl + 1u);
            /* " exe=0" adds a 65th hex digit; keep the field 64 long so the identity check, not
             * the parser, refuses it. */
            if (strcmp(edits[i].replace, " exe=0") == 0) memmove(ed + head + 6u + 63u, ed + head + 6u + 64u, strlen(ed + head + 6u + 64u) + 1u);
            CHECK(spit(RR_EDIT, ed, strlen(ed)), "write %s", RR_EDIT);
            free(ed);
            rr_env("", RR_EDIT);
            log = rr_run(&st);
            CHECK(st == 1 && strstr(log, edits[i].want) != NULL && strstr(log, "CHILD_FINAL") == NULL,
                  "%s: exit %d: %.300s", edits[i].what, st, log);
            free(log);
        }
        /* A power cut leaves the last line cut off, or zeros after it. That line is never read, and
         * the recording replays to its last checkpoint, frame 20. A cut first line, zeros in the
         * middle and something after the end line are still refused. */
        {
            static const char zeros[40] = "";
            const char *const end_line = strstr(rec, "\nNKREC_END") + 1;
            const char *checkpoint = NULL;
            for (const char *at = rec; (at = strstr(at, "\nNKCKPT ")) != NULL; at++) checkpoint = at + 1;
            const size_t end = (size_t)(end_line - rec);
            CHECK(checkpoint != NULL && checkpoint < end_line, "no checkpoint before the end line");
            const size_t cut = checkpoint ? (size_t)(checkpoint - rec) + 40u : 0u;
            const struct {
                const char *what;
                size_t len, tail;
                const char *want;
            } cuts[] = {
                {"the end line without its newline", rec_len - 1u, 0u, "REPLAY_COMPLETE frame=20 checkpoints=6 "},
                {"the end line cut in its name", end + 5u, 0u, "REPLAY_COMPLETE frame=20 checkpoints=6 "},
                {"zeros in place of the end line", end, sizeof zeros, "REPLAY_COMPLETE frame=20 checkpoints=6 "},
                {"a cut line and zeros", end + 5u, sizeof zeros, "REPLAY_COMPLETE frame=20 checkpoints=6 "},
                {"the last checkpoint cut", cut, 0u, "REPLAY_COMPLETE frame=16 checkpoints=5 "},
                {"the first line cut", 20u, 0u, "REPLAY_REFUSED reason=truncated line=1\n"},
                {"zeros after the end line", rec_len, sizeof zeros, "REPLAY_REFUSED reason=malformed line=0\n"},
            };
            char *ed = (char *)malloc(rec_len + sizeof zeros + 1u);
            for (size_t i = 0; ed && i < sizeof cuts / sizeof cuts[0]; i++) {
                memcpy(ed, rec, cuts[i].len);
                memcpy(ed + cuts[i].len, zeros, cuts[i].tail);
                CHECK(spit(RR_EDIT, ed, cuts[i].len + cuts[i].tail), "write %s", RR_EDIT);
                rr_env("", RR_EDIT);
                log = rr_run(&st);
                const int replays = strncmp(cuts[i].want, "REPLAY_COMPLETE", 15) == 0;
                CHECK(st == !replays && strstr(log, cuts[i].want) != NULL &&
                          (strstr(log, "that line is left out\n") != NULL) == replays &&
                          (strstr(log, "CHILD_FINAL") != NULL) == replays,
                      "%s: exit %d: %.400s", cuts[i].what, st, strstr(log, "REPLAY_") ? strstr(log, "REPLAY_") : log);
                free(log);
            }
            if (ed) {
                memcpy(ed, rec, rec_len);
                memcpy(ed + rec_len, "NKPAD", 5u);
                CHECK(spit(RR_EDIT, ed, rec_len + 5u), "write %s", RR_EDIT);
                rr_env("", RR_EDIT);
                log = rr_run(&st);
                CHECK(st == 1 && strstr(log, "REPLAY_REFUSED reason=truncated") != NULL,
                      "a cut line after the end line: exit %d: %.300s", st, log);
                free(log);
                memcpy(ed, rec, end);
                ed[end / 2u] = '\0';
                CHECK(spit(RR_EDIT, ed, end), "write %s", RR_EDIT);
                rr_env("", RR_EDIT);
                log = rr_run(&st);
                CHECK(st == 1 && strstr(log, "REPLAY_REFUSED reason=malformed line=0\n") != NULL,
                      "a zero in the middle: exit %d: %.300s", st, log);
                free(log);
            }
            free(ed);
        }
    }

    /* The deterministic clock is required on both sides. */
    rr_env("", RR_REC);
    rr_opt("hostclock");
    log = rr_run(&st);
    CHECK(st == 1 && strstr(log, "REPLAY_REFUSED reason=clock-not-deterministic line=0") != NULL,
          "replay on the host clock: exit %d: %.300s", st, log);
    free(log);
    rr_env(RR_EDIT, "");
    rr_opt("hostclock");
    log = rr_run(&st);
    CHECK(st == 1 && strstr(log, "SR_RECORD needs SR_DETERMINISTIC_CLOCK=1") != NULL, "record on the host clock: exit %d: %.300s",
          st, log);
    free(log);
    rr_env(RR_EDIT, RR_REC);
    log = rr_run(&st);
    CHECK(st == 1 && strstr(log, "SR_RECORD and SR_REPLAY are both set") != NULL, "record+replay: exit %d: %.300s", st, log);
    free(log);
    free(rec);

    /* A recording cut by _Exit right after the frame-16 checkpoint has no end line: it replays
     * to that checkpoint, request 2's polls before it are answered from the open line, and
     * the abandon at frame 17 is the live run's. */
    remove(RR_CUT);
    rr_env(RR_CUT, "");
    rr_opt("hardexit=16");
    log = rr_run(&st);
    CHECK(st == 0, "cut record exit %d: %.300s", st, log);
    free(log);
    rec = slurp(RR_CUT, &rec_len);
    CHECK(rec && !strstr(rec, "NKREC_END") && !strstr(rec, "result=abandoned"),
          "the cut recording has an end line or the later abandon");
    free(rec);
    rr_env("", RR_CUT);
    log = rr_run(&st);
    CHECK(st == 0 && strstr(log, "has no NKREC_END line") != NULL &&
              strstr(log, "REPLAY_COMPLETE frame=16 checkpoints=5 answers=3\n") != NULL,
          "replay of the cut recording: exit %d: %.300s", st, log);
    CHECK(strstr(final_line(log, line, sizeof line), " live_polls=0 live_abandons=1") != NULL,
          "after the cut recording the abandon should be live: %s", line);
    free(log);
    rr_env("", "");
}

/* A run a person plays (SR_RECORD_PLAYED=1, #4969): the window's dialogs, the date and the end of
 * the run are in the recording, and a disk that fills up ends the recording, never the game. */
static void test_played_recording(void) {
    int st;
    char *log, *rec;
    char want[160], got[160];

    remove(RR_REC);
    rr_env(RR_REC, "");
    set_env("SR_RECORD_PLAYED", "1");
    rr_opt("dialogs");
    rr_opt("date=5555");
    log = rr_run(&st);
    CHECK(st == 0, "played record exit %d: %.300s", st, log);
    CHECK(strstr(log, "CHILD_HOST paced=1 ") != NULL && strstr(log, " dialogs=6\n") != NULL,
          "a played run is not paced by the host, or did not finish its dialogs: %.400s", log);
    final_state(log, want, sizeof want);
    free(log);
    rec = slurp_text(RR_REC);
    CHECK(strstr(rec, "\nNKCLK v=1 tick=5555\n") != NULL, "the date is not recorded: %.300s", rec);
    CHECK(strstr(rec, "\nNKDLG v=1 request=0 pending=2 result=yes name=534c4f542d32\n") != NULL,
          "the chosen save (SLOT-2 after 2 polls) is not recorded");
    CHECK(strstr(rec, "\nNKDLG v=1 request=1 pending=0 result=at-once name=-\n") != NULL,
          "a dialog nobody could answer is not recorded");
    CHECK(strstr(rec, "\nNKDLG v=1 request=2 pending=1 result=no name=-\n") != NULL, "the No is not recorded");
    CHECK(strstr(rec, " result=open name=-\n") != NULL, "no dialog was written as open at a checkpoint");
    CHECK(strstr(rec, "\nNKDLG v=1 request=3 pending=3 result=abandoned name=-\n") != NULL,
          "the dialog the guest closed is not recorded");
    CHECK(strstr(rec, "\nNKDLG v=1 request=4 pending=1 result=lost name=-\n") != NULL &&
              strstr(rec, "\nNKDLG v=1 request=5 pending=0 result=failed name=-\n") != NULL,
          "the dialog the window lost, or the one it then could not show, is not recorded");

    /* A replay on a host with no window and another date ends in the same state. */
    rr_env("", RR_REC);
    rr_opt("dialogs");
    rr_opt("date=9999");
    rr_opt("nowindow");
    log = rr_run(&st);
    final_state(log, got, sizeof got);
    CHECK(st == 0 && strstr(log, "REPLAY_COMPLETE frame=23 checkpoints=6 ") != NULL, "played replay: exit %d: %.400s", st, log);
    CHECK(strcmp(got, want) == 0, "the played replay ended elsewhere:\n  record %s\n  replay %s", want, got);
    CHECK(strstr(log, "CHILD_HOST paced=0 dialog_calls=0 dialogs=6\n") != NULL,
          "the replay asked the live window: %.400s", log);
    free(log);

    /* A guest that asks for a dialog the recording does not hold gets no invented answer. */
    {
        char *cut = strstr(rec, "\nNKDLG v=1 request=1 ");
        CHECK(cut != NULL, "no request 1 to cut");
        if (cut) {
            char *next = strchr(cut + 1, '\n');
            memmove(cut, next, strlen(next) + 1u);
            CHECK(spit(RR_EDIT, rec, strlen(rec)), "write %s", RR_EDIT);
            rr_env("", RR_EDIT);
            rr_opt("dialogs");
            log = rr_run(&st);
            CHECK(st == 1 && strstr(log, "REPLAY_REFUSED reason=dialog-order line=") != NULL,
                  "a missing dialog line: exit %d: %.300s", st, log);
            free(log);
        }
    }
    free(rec);
    rr_env(RR_REC, "");
    log = rr_run(&st);
    CHECK(st == 0, "record without dialogs: exit %d: %.300s", st, log);
    free(log);
    rr_env("", RR_REC);
    rr_opt("dialogs");
    log = rr_run(&st);
    CHECK(st == 1 && strstr(log, "REPLAY_MISSING_ANSWER call=dialog request=0 frame=1 detail=no-recorded-request\n") != NULL,
          "a dialog the recording does not hold: exit %d: %.300s", st, log);
    free(log);

    /* Without SR_RECORD_PLAYED a recording keeps the fixed date and the host's own speed. */
    rr_env(RR_REC, "");
    rr_opt("date=5555");
    log = rr_run(&st);
    rec = slurp_text(RR_REC);
    CHECK(st == 0 && strstr(log, "CHILD_HOST paced=0 ") != NULL && strstr(rec, "NKCLK") == NULL,
          "an unplayed recording took the host's date or pace: exit %d: %.300s", st, log);
    free(rec);
    free(log);

    /* The person asks to quit at frame 14; the guest's exit callback then changes the run. The
     * recording ends at the quit, so the replay ends there too, with every checkpoint matched. */
    rr_env(RR_REC, "");
    set_env("SR_RECORD_PLAYED", "1");
    rr_opt("quit=14");
    log = rr_run(&st);
    CHECK(st == 0, "quit record exit %d: %.300s", st, log);
    free(log);
    rec = slurp_text(RR_REC);
    CHECK(strlen(rec) > 20u && strcmp(rec + strlen(rec) - 20u, "\nNKREC_END frame=13\n") == 0,
          "the recording does not end at the quit: %s", strlen(rec) > 60u ? rec + strlen(rec) - 60u : rec);
    free(rec);
    rr_env("", RR_REC);
    log = rr_run(&st);
    CHECK(st == 0 && strstr(log, "REPLAY_COMPLETE frame=13 checkpoints=4 ") != NULL, "quit replay: exit %d: %.300s", st, log);
    free(log);

    /* More threads than a checkpoint holds end a played recording, not the game. */
    rr_env(RR_REC, "");
    set_env("SR_RECORD_PLAYED", "1");
    rr_opt("crowd=6");
    log = rr_run(&st);
    CHECK(st == 0 && strstr(log, "RECORDING_STOPPED: a checkpoint did not fit (too many threads) after frame 8;") != NULL &&
              strstr(log, "CHILD_FINAL ") != NULL,
          "a crowded played run: exit %d: %.300s", st, log);
    free(log);

    /* A file that cannot be created costs a played run its recording and any other run its start. */
    rr_env(SR_SELFTEST_BUILD_ROOT "/no-such-folder/run.nkrec", "");
    log = rr_run(&st);
    CHECK(st == 1 && strstr(log, "SR_RECORD: cannot create that file") != NULL && strstr(log, "CHILD_FINAL ") == NULL,
          "a recording with no folder: exit %d: %.300s", st, log);
    free(log);
    set_env("SR_RECORD_PLAYED", "1");
    log = rr_run(&st);
    CHECK(st == 0 && strstr(log, "RECORDING_STOPPED: the recording did not start;") != NULL &&
              strstr(log, "CHILD_FINAL ") != NULL,
          "a played run with no folder: exit %d: %.300s", st, log);
    CHECK(!strstr(log, "no-such-folder"), "the played run logged its private recording path");
    free(log);

    rr_env("", "");
    set_env("SR_RECORD_PLAYED", "1");
    log = rr_run(&st);
    CHECK(st == 1 && strstr(log, "SR_RECORD_PLAYED needs SR_RECORD") != NULL, "played without a file: exit %d: %.300s", st, log);
    free(log);
    rr_env(RR_REC, "");
    set_env("SR_RECORD_PLAYED", "yes");
    log = rr_run(&st);
    CHECK(st == 1 && strstr(log, "SR_RECORD_PLAYED: invalid value") != NULL, "played=yes: exit %d: %.300s", st, log);
    free(log);

    /* A disk with no room for the third checkpoint: one line says so, the game plays on to the
     * same end, and what the file holds is whole lines that replay to the last checkpoint. */
    {
        rr_env("", "");
        log = rr_run(&st);
        final_state(log, want, sizeof want);
        free(log);
#ifdef _WIN32
        const char *const room = "fulldisk=8";
#else
        rr_env(RR_REC, "");
        log = rr_run(&st);
        free(log);
        rec = slurp_text(RR_REC);
        const char *third = rec;
        for (int i = 0; i < 3 && third; i++) third = strstr(third + 1, "\nNKCKPT ");
        CHECK(third != NULL, "no third checkpoint in the recording");
        char room[32];
        snprintf(room, sizeof room, "filemax=%u", (unsigned)(third ? third - rec + 100 : 100));
        free(rec);
#endif
        rr_env(RR_REC, "");
        rr_opt(room);
        log = rr_run(&st);
        final_state(log, got, sizeof got);
        CHECK(st == 0 && strstr(log, "RECORDING_STOPPED: the recording could not be written (is the disk full?) after "
                                     "frame 8; the game goes on without recording\n") != NULL,
              "a full disk: exit %d: %.300s", st, log);
        CHECK(want[0] && strcmp(got, want) == 0, "a full disk changed the game:\n  want %s\n  got  %s", want, got);
        free(log);
        rec = slurp_text(RR_REC);
        CHECK(rec[0] && rec[strlen(rec) - 1u] == '\n' && strstr(rec, "NKREC_END") == NULL,
              "the stopped recording ends in a broken line or claims an end");
        free(rec);
        rr_env("", RR_REC);
        log = rr_run(&st);
        CHECK(st == 0 && strstr(log, "REPLAY_COMPLETE frame=4 checkpoints=2 ") != NULL,
              "replay of the stopped recording: exit %d: %.300s", st, log);
        free(log);
    }
    rr_env("", "");
}

static void check_temporaries(const char *live) {
    const char prefix[] = "nkstate_selftest_replace.nkstate.tmp.";
    DIR *dir = opendir(SR_SELFTEST_BUILD_ROOT);
    CHECK(dir != NULL, "cannot check temporary files");
    if (!dir) return;
    struct dirent *entry;
    while ((entry = readdir(dir)))
        if (!strncmp(entry->d_name, prefix, strlen(prefix)))
            CHECK(!strcmp(entry->d_name, live), "left temporary file %s", entry->d_name);
    closedir(dir);
}

/* A failed write never truncates a good state (audit F-243a2741): the writer goes through
 * an exclusive temporary and replaces the target only after the write, flush, flush to the disk and close
 * succeed. A write that stops part way, or a failed flush to the disk, is NKSTATE_IO_ERROR, the
 * earlier state stays byte for byte, and no temp file is left; a later good write replaces the
 * state whole. */
static void test_write_file_keeps_a_good_state(void) {
    const char *path = SR_SELFTEST_BUILD_ROOT "/nkstate_selftest_replace.nkstate";
    const char *tmp = SR_SELFTEST_BUILD_ROOT "/nkstate_selftest_replace.nkstate.tmp";
    char detail[160];
    NkStateBuf good = {0}, next = {0}, read = {0};
    static const char good_bytes[] = "the good state, every byte of which must survive a failed write";
    static const char next_bytes[] = "a newer state that a fault stops after 7 bytes, then is written whole";
    CHECK(nkstate_buf_put(&good, good_bytes, sizeof good_bytes - 1u) &&
              nkstate_buf_put(&next, next_bytes, sizeof next_bytes - 1u),
          "replace: buffers");
    (void)remove(path);
    char live[192], owner[128];
#ifdef _WIN32
    unsigned long pid = GetCurrentProcessId();
#else
    unsigned long pid = (unsigned long)getpid();
#endif
    snprintf(owner, sizeof owner, "nkstate_selftest_replace.nkstate.tmp.%lu.123", pid);
    snprintf(live, sizeof live, "%s/%s", SR_SELFTEST_BUILD_ROOT, owner);
    const char *stale = SR_SELFTEST_BUILD_ROOT "/nkstate_selftest_replace.nkstate.tmp.2147483647.123";
    const char *files[] = {tmp, live, stale};
    for (unsigned i = 0; i < 3; ++i) {
        FILE *f = fopen(files[i], "wb");
        CHECK(f != NULL, "seed temporary");
        if (f) { fputc('X', f); fclose(f); }
    }

    NkStateStatus st = nkstate_write_file(path, &good, detail, sizeof detail);
    CHECK(st == NKSTATE_OK, "replace: first write: %s %s", nkstate_status_name(st), detail);

    nkstate_test_set_write_fault(7);
    st = nkstate_write_file(path, &next, detail, sizeof detail);
    nkstate_test_set_write_fault(-1);
    CHECK(st == NKSTATE_IO_ERROR, "replace: a write that stops after 7 bytes gave %s, want io-error",
          nkstate_status_name(st));
    st = nkstate_read_file(path, &read, detail, sizeof detail);
    CHECK(st == NKSTATE_OK && read.len == good.len && memcmp(read.data, good.data, good.len) == 0,
          "replace: the good state did not survive a failed write (%s, %zu bytes, want %zu)",
          nkstate_status_name(st), read.len, good.len);
    nkstate_buf_free(&read);
    check_temporaries(owner);

    /* Every byte written, but the flush to the disk fails: still no replace. */
    nkstate_test_set_sync_fault(1);
    st = nkstate_write_file(path, &next, detail, sizeof detail);
    nkstate_test_set_sync_fault(0);
    CHECK(st == NKSTATE_IO_ERROR, "replace: a failed flush to the disk gave %s, want io-error",
          nkstate_status_name(st));
    st = nkstate_read_file(path, &read, detail, sizeof detail);
    CHECK(st == NKSTATE_OK && read.len == good.len && memcmp(read.data, good.data, good.len) == 0,
          "replace: the good state did not survive a failed flush to the disk (%s, %zu bytes, want %zu)",
          nkstate_status_name(st), read.len, good.len);
    nkstate_buf_free(&read);
    check_temporaries(owner);

    st = nkstate_write_file(path, &next, detail, sizeof detail);
    CHECK(st == NKSTATE_OK, "replace: the second write: %s %s", nkstate_status_name(st), detail);
    st = nkstate_read_file(path, &read, detail, sizeof detail);
    CHECK(st == NKSTATE_OK && read.len == next.len && memcmp(read.data, next.data, next.len) == 0,
          "replace: a good write did not replace the state whole (%zu bytes, want %zu)", read.len, next.len);
    check_temporaries(owner);

    nkstate_buf_free(&read);
    nkstate_buf_free(&good);
    nkstate_buf_free(&next);
    for (unsigned i = 0; i < 2; ++i) {
        FILE *f = fopen(files[i], "rb");
        CHECK(f && fgetc(f) == 'X', "another writer lost its temporary");
        if (f) fclose(f);
        (void)remove(files[i]);
    }
    (void)remove(stale);
    (void)remove(path);
}

/* #306: a host that can show no keyboard declines the field, and the guest is told it was
 * cancelled. The recording keeps that cancel, so a replay in a fresh process, where a person
 * would answer, serves the same cancel and ends in the same state without asking anyone. */
static void test_record_unavailable_keyboard(void) {
    int status;
    char want[160], got[160], line[200];
    remove(RR_REC);
    rr_env(RR_REC, "");
    rr_opt("osk-unavailable");
    char *log = rr_run(&status);
    CHECK(status == 0 && strstr(log, "CHILD_OSK_UNAVAILABLE") != NULL,
          "host-unavailable child exit %d: %.300s", status, log);
    final_state(log, want, sizeof want);
    free(log);

    char *recording = slurp_text(RR_REC);
    CHECK(strstr(recording, "\nNKANSW v=1 call=osk request=0 pending=3 result=cancel units=-\n") != NULL &&
              strstr(recording, "result=ok") == NULL,
          "an unavailable keyboard must be recorded as the cancel the guest was told: %.600s",
          recording);
    free(recording);

    rr_env("", RR_REC);
    log = rr_run(&status);
    final_state(log, got, sizeof got);
    CHECK(status == 0 && strstr(log, "REPLAY_COMPLETE") != NULL && strstr(log, "REPLAY_MISMATCH") == NULL &&
              strstr(log, "CHILD_OSK_UNAVAILABLE") == NULL,
          "the declined keyboard's recording replays: exit %d: %.300s", status, log);
    CHECK(want[0] != '\0' && strcmp(got, want) == 0,
          "the replay of a declined keyboard ended in a different state:\n  record %s\n  replay %s", want, got);
    CHECK(strstr(final_line(log, line, sizeof line), " live_polls=0 ") != NULL,
          "the replay of a declined keyboard asked the live keyboard: %s", line);
    free(log);
    rr_env("", "");
}

/* ---- save states in fresh processes (#2146 stage 1: SR_SAVESTATE_DIR / SR_LOADSTATE) ------ */

#define SS_DIR       SR_SELFTEST_BUILD_ROOT
#define SS_FILE      SR_SELFTEST_BUILD_ROOT "/NODISC.nkstate"
#define SS_STATE12   SR_SELFTEST_BUILD_ROOT "/nkstate_ss_frame12.nkstate"
#define SS_STATE20   SR_SELFTEST_BUILD_ROOT "/nkstate_ss_frame20.nkstate"
#define SS_EDIT      SR_SELFTEST_BUILD_ROOT "/nkstate_ss_edited.nkstate"
#define SS_STREAM_A  SR_SELFTEST_BUILD_ROOT "/nkstate_ss_stream_uninterrupted.txt"
#define SS_STREAM_B  SR_SELFTEST_BUILD_ROOT "/nkstate_ss_stream_saved.txt"
#define SS_STREAM_C  SR_SELFTEST_BUILD_ROOT "/nkstate_ss_stream_loaded.txt"
#define SS_MISSING_DIR SR_SELFTEST_BUILD_ROOT "/nkstate_ss_no_such_folder"

/* Where an NKSTATE1 file keeps its fields (nkstate.h): the offsets the edits below change. */
#define SS_OFF_ABI      16u
#define SS_OFF_EXE      24u
#define SS_OFF_RUNTIME  56u
#define SS_OFF_TABLE    NKSTATE_HEADER_SIZE
#define SS_OFF_PAYLOAD  (NKSTATE_HEADER_SIZE + NKSTATE_TABLE_ENTRY_SIZE)

/* A state file's one RPLY payload (a copy, NUL-terminated; caller frees), or NULL when the file is
 * not a one-segment state whose segment is RPLY. */
static char *ss_payload(const char *path) {
    size_t len = 0;
    char *file = slurp(path, &len);
    char *out = NULL;
    if (file && len > SS_OFF_PAYLOAD + 32u && memcmp(file, NKSTATE_MAGIC, NKSTATE_MAGIC_LEN) == 0 &&
        (uint8_t)file[NKSTATE_HEADER_SIZE - 4u] == 1u && memcmp(file + SS_OFF_TABLE, "RPLY", 4u) == 0) {
        uint64_t n = 0;
        for (unsigned i = 0; i < 8u; i++) n |= (uint64_t)(uint8_t)file[SS_OFF_TABLE + 8u + i] << (8u * i);
        if (n == len - SS_OFF_PAYLOAD - 32u && (out = (char *)malloc((size_t)n + 1u)) != NULL) {
            memcpy(out, file + SS_OFF_PAYLOAD, (size_t)n);
            out[n] = '\0';
        }
    }
    free(file);
    return out;
}

/* Copy src to dst with the byte at `offset` changed (offset past the end: the last byte). */
static int ss_flip(const char *src, const char *dst, size_t offset) {
    size_t len = 0;
    char *file = slurp(src, &len);
    if (!file || len == 0u) {
        free(file);
        return 0;
    }
    if (offset >= len) offset = len - 1u;
    file[offset] ^= 0x01;
    const int ok = spit(dst, file, len);
    free(file);
    return ok;
}

/* The live-call counts of a child's CHILD_FINAL line (" live_polls=.. live_abandons=.."). */
static void ss_live_part(const char *log, char *out, size_t cap) {
    char line[200];
    const char *live = strstr(final_line(log, line, sizeof line), " live_polls=");
    out[0] = '\0';
    if (!live) return;
    snprintf(out, cap, "%s", live);
    char *pid = strstr(out, " pid=");
    if (pid) *pid = '\0';
}

/* A state's RPLY payload rewritten under the same identity, with valid segment and file hashes,
 * so that only the replay's own checks of the payload can refuse it. */
typedef struct {
    const uint8_t *data;
    size_t len;
} SsBytes;

static NkStateStatus ss_bytes_save(void *ctx, NkStateBuf *out, char *detail, size_t detail_cap) {
    const SsBytes *b = (const SsBytes *)ctx;
    (void)detail;
    (void)detail_cap;
    return nkstate_buf_put(out, b->data, b->len) ? NKSTATE_OK : NKSTATE_NO_MEMORY;
}

static NkStateStatus ss_bytes_load(void *ctx, const uint8_t *payload, size_t len, char *detail, size_t detail_cap) {
    (void)ctx;
    (void)payload;
    (void)len;
    (void)detail;
    (void)detail_cap;
    return NKSTATE_OK;
}

static uint32_t ss_rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int ss_restate(const char *src, const char *dst, const char *payload, size_t len) {
    size_t flen = 0;
    char *file = slurp(src, &flen);
    NkStateIdentity id;
    char detail[160];
    if (!file || flen < NKSTATE_HEADER_SIZE) {
        free(file);
        return 0;
    }
    memset(&id, 0, sizeof id);
    id.kind = ss_rd32((const uint8_t *)file + 12u);
    memcpy(id.executable, file + SS_OFF_EXE, 32u);
    memcpy(id.runtime, file + SS_OFF_RUNTIME, NKSTATE_RUNTIME_ID_LEN);
    memcpy(id.disc_id, file + SS_OFF_RUNTIME + NKSTATE_RUNTIME_ID_LEN, NKSTATE_DISC_ID_LEN);
    id.flags = ss_rd32((const uint8_t *)file + SS_OFF_RUNTIME + NKSTATE_RUNTIME_ID_LEN + NKSTATE_DISC_ID_LEN);
    free(file);
    SsBytes bytes = {(const uint8_t *)(len ? payload : ""), len};
    const NkStateExporter rply = {NKSTATE_RPLY_TAG, "replay", NKSTATE_RPLY_VERSION, ss_bytes_save, ss_bytes_load, &bytes};
    const NkStateRequirement required = {NKSTATE_RPLY_TAG, "replay"};
    NkStateBuf image = {0};
    if (nkstate_capture(&id, &required, 1u, &rply, 1u, &image, detail, sizeof detail) != NKSTATE_OK) return 0;
    const int ok = spit(dst, (const char *)image.data, image.len);
    nkstate_buf_free(&image);
    return ok;
}

static unsigned ss_count(const char *text, const char *needle) {
    unsigned n = 0;
    for (const char *p = text; (p = strstr(p, needle)) != NULL; p++) n++;
    return n;
}

/* #6407. A backslash can be part of the folder name. */
static void test_state_folder(void) {
    if (nk_platform_is_path_separator('\\')) return;
    static const char dir[] = SS_DIR "/nkstate-slot\\";
    static const char inside[] = SS_DIR "/nkstate-slot\\/NODISC.nkstate";
    static const char sibling[] = SS_DIR "/nkstate-slot\\NODISC.nkstate";
    int st;
    CHECK(nk_platform_mkdir_p(dir) && spit(sibling, "keep", 4u), "prepare the state folder");
    remove(inside);
    rr_env("", "");
    set_env("SR_SAVESTATE_DIR", dir);
    set_env("SR_SAVESTATE_AT", "12");
    char *log = rr_run(&st);
    size_t len = 0;
    char *bytes = slurp(sibling, &len);
    CHECK(st == 0 && strstr(log, "SAVESTATE_SAVED frame=12") && nk_platform_file_exists(inside) &&
              bytes && len == 4u && !memcmp(bytes, "keep", 4u), "#6407 save inside and keep the sibling");
    free(bytes);
    free(log);
    set_env("SR_DIRECT_STATE", "1");
    log = rr_run(&st);
    CHECK(st == 0 && strstr(log, "/nkstate-slot\\/NODISC-direct.nkstate"),
          "#6407 direct path stays inside the folder: %.300s", log);
    free(log);
    remove(inside);
    remove(sibling);
    CHECK(nk_platform_remove_empty_dir(dir), "remove the state folder");
}

static void test_save_load(void) {
    int st;
    char *log, *payload, *stream_a, *stream;
    char want[160], got[160], line[200], want_live[96], got_live[96];

    /* The uninterrupted run, with its checkpoint stream every 4 frames. */
    remove(SS_STREAM_A);
    rr_env("", "");
    set_env("SR_REPLAY_CHECKPOINTS", SS_STREAM_A);
    log = rr_run(&st);
    final_state(log, want, sizeof want);
    ss_live_part(log, want_live, sizeof want_live);
    CHECK(st == 0 && want[0] && want_live[0], "uninterrupted child exit %d: %.300s", st, log);
    free(log);
    stream_a = slurp_text(SS_STREAM_A);
    CHECK(ss_count(stream_a, "NKCKPT v=1 frame=") == 6u, "the uninterrupted stream holds %u checkpoints, want 6",
          ss_count(stream_a, "NKCKPT v=1 frame="));

    /* Run N = 12 frames, save, run M = 12 more. Saving changes nothing the guest sees: the same
     * end state and the same checkpoint stream as the uninterrupted run. */
    remove(SS_FILE);
    remove(SS_STREAM_B);
    rr_env("", "");
    set_env("SR_REPLAY_CHECKPOINTS", SS_STREAM_B);
    set_env("SR_SAVESTATE_DIR", SS_DIR);
    set_env("SR_SAVESTATE_AT", "12");
    log = rr_run(&st);
    final_state(log, got, sizeof got);
    CHECK(st == 0 && strstr(log, "SAVESTATE_SAVED frame=12 bytes=") != NULL &&
              strstr(log, "SAVESTATE_REFUSED") == NULL,
          "save child exit %d: %.400s", st, log);
    CHECK(strcmp(got, want) == 0, "saving changed the run:\n  uninterrupted %s\n  saved         %s", want, got);
    ss_live_part(log, got_live, sizeof got_live);
    CHECK(strcmp(got_live, want_live) == 0, "the saving run asked the person otherwise:%s, uninterrupted%s",
          got_live, want_live);
    free(log);
    stream = slurp_text(SS_STREAM_B);
    CHECK(strcmp(stream, stream_a) == 0, "saving changed the checkpoint stream");
    free(stream);

    /* The file: one RPLY segment holding the recording since boot, this build's header, the two
     * answers before frame 12, the pad samples 0-11, the frame-12 checkpoint and the end line. */
    (void)remove(SS_STATE12);
    CHECK(rename(SS_FILE, SS_STATE12) == 0, "no state at %s", SS_FILE);
    payload = ss_payload(SS_STATE12);
    CHECK(payload != NULL, "%s is not a one-segment RPLY state", SS_STATE12);
    if (!payload) payload = (char *)calloc(1, 1);
    CHECK(strncmp(payload, "NKREC v=1 every=4 clock=deterministic exe=", 42) == 0, "state header: %.120s", payload);
    CHECK(ss_count(payload, "\nNKANSW v=1 ") == 2u && strstr(payload, "request=1 pending=1 result=cancel") != NULL,
          "the state does not hold exactly the answers before frame 12");
    CHECK(strstr(payload, "\nNKPAD v=1 first=0 count=3 value=00000000.128.101.0\n") != NULL &&
              strstr(payload, "\nNKPAD v=1 first=12 ") == NULL,
          "the state's pad samples are not 0-11");
    CHECK(ss_count(payload, "\nNKCKPT v=1 frame=") == 1u && strstr(payload, "\nNKCKPT v=1 frame=12 ") != NULL,
          "the state holds no frame-12 checkpoint, or more checkpoints than it");
    {
        const size_t n = strlen(payload);
        CHECK(n > 20u && strcmp(payload + n - 20u, "\nNKREC_END frame=12\n") == 0, "the state does not end at frame 12");
    }
    free(payload);

    /* Load in a fresh process and run M = 12 frames: checked at frame 12, then live; the same end
     * state and the same checkpoint stream, frames 0-8 replayed and 12-20 played. The person and
     * the pad say something else before frame 12; the state's input is what counts there. */
    remove(SS_STREAM_C);
    rr_env("", "");
    set_env("SR_REPLAY_CHECKPOINTS", SS_STREAM_C);
    set_env("SR_LOADSTATE", SS_STATE12);
    rr_opt("person=2");
    rr_opt("text=WORLD");
    rr_opt("pause=5");
    log = rr_run(&st);
    final_state(log, got, sizeof got);
    CHECK(st == 0 && strstr(log, "LOADSTATE: replaying to frame 12 (1 checkpoint to check)\n") != NULL &&
              strstr(log, "LOADSTATE_COMPLETE frame=12 checkpoints=1 answers=2\n") != NULL,
          "load child exit %d: %.400s", st, log);
    CHECK(strstr(log, "LOADSTATE_NOT_RUN") == NULL && strstr(log, "LOADSTATE_MISMATCH") == NULL &&
              strstr(log, "REPLAY_") == NULL,
          "load verdicts: %.400s", log);
    CHECK(strcmp(got, want) == 0, "the loaded run ended elsewhere:\n  uninterrupted %s\n  loaded        %s", want, got);
    CHECK(strstr(final_line(log, line, sizeof line), " live_polls=3 live_abandons=1") != NULL,
          "after the load only request 2 should reach the person: %s", line);
    free(log);
    stream = slurp_text(SS_STREAM_C);
    CHECK(strcmp(stream, stream_a) == 0, "the loaded run's checkpoint stream differs from the uninterrupted run's");
    free(stream);

    /* Control: the same process without the state ends elsewhere, so the state's input made it. */
    rr_env("", "");
    rr_opt("person=2");
    rr_opt("text=WORLD");
    rr_opt("pause=5");
    log = rr_run(&st);
    final_state(log, got, sizeof got);
    CHECK(st == 0 && got[0] && strcmp(got, want) != 0, "control run (no state) matched the uninterrupted run: %s", got);
    free(log);

    /* Load, play on, save again at frame 20 (a save at frame 8, while the load replays, is
     * refused): the second state holds the whole run from boot and both checkpoints, and loading
     * it checks both. */
    remove(SS_FILE);
    rr_env("", "");
    set_env("SR_LOADSTATE", SS_STATE12);
    set_env("SR_SAVESTATE_DIR", SS_DIR);
    set_env("SR_SAVESTATE_AT", "8,20");
    rr_opt("person=2");
    log = rr_run(&st);
    final_state(log, got, sizeof got);
    CHECK(st == 0 && strstr(log, "SAVESTATE_REFUSED reason=not-quiet frame=8 detail=a state is still loading") != NULL &&
              strstr(log, "LOADSTATE_COMPLETE frame=12 ") != NULL && strstr(log, "SAVESTATE_SAVED frame=20 bytes=") != NULL,
          "load-and-save child exit %d: %.400s", st, log);
    CHECK(strcmp(got, want) == 0, "the load-and-save run ended elsewhere: %s", got);
    free(log);
    (void)remove(SS_STATE20);
    CHECK(rename(SS_FILE, SS_STATE20) == 0, "no second state at %s", SS_FILE);
    payload = ss_payload(SS_STATE20);
    CHECK(payload && ss_count(payload, "\nNKANSW v=1 ") == 3u && ss_count(payload, "\nNKCKPT v=1 frame=") == 2u &&
              strstr(payload, "request=2 pending=3 result=abandoned") != NULL,
          "the second state does not hold the three answers and both checkpoints");
    free(payload);
    rr_env("", "");
    set_env("SR_LOADSTATE", SS_STATE20);
    log = rr_run(&st);
    final_state(log, got, sizeof got);
    CHECK(st == 0 && strstr(log, "LOADSTATE_COMPLETE frame=20 checkpoints=2 answers=3\n") != NULL,
          "second load exit %d: %.400s", st, log);
    CHECK(strcmp(got, want) == 0, "the second load ended elsewhere: %s", got);
    CHECK(strstr(final_line(log, line, sizeof line), " live_polls=0 live_abandons=0") != NULL,
          "the second load asked the person: %s", line);
    free(log);

    /* A save on the frame where a load ends: that frame's checkpoint was noted when the load
     * checked it, and the save writes it once, not twice. */
    remove(SS_FILE);
    rr_env("", "");
    set_env("SR_LOADSTATE", SS_STATE12);
    set_env("SR_SAVESTATE_DIR", SS_DIR);
    set_env("SR_SAVESTATE_AT", "12");
    rr_opt("person=2");
    log = rr_run(&st);
    CHECK(st == 0 && strstr(log, "LOADSTATE_COMPLETE frame=12 ") != NULL && strstr(log, "SAVESTATE_SAVED frame=12 bytes=") != NULL,
          "save on the load's last frame: exit %d: %.400s", st, log);
    free(log);
    payload = ss_payload(SS_FILE);
    CHECK(payload && ss_count(payload, "\nNKCKPT v=1 frame=") == 1u,
          "a save on the load's last frame holds its checkpoint %u times",
          payload ? ss_count(payload, "\nNKCKPT v=1 frame=") : 0u);
    free(payload);
    (void)remove(SS_FILE);

    /* A load of a state that holds an abandoned request keeps that abandon in its own recording,
     * so a state saved from it still holds it. */
    rr_env("", "");
    set_env("SR_LOADSTATE", SS_STATE20);
    set_env("SR_SAVESTATE_DIR", SS_DIR);
    set_env("SR_SAVESTATE_AT", "22");
    log = rr_run(&st);
    CHECK(st == 0 && strstr(log, "LOADSTATE_COMPLETE frame=20 ") != NULL && strstr(log, "SAVESTATE_SAVED frame=22 bytes=") != NULL,
          "save after loading the frame-20 state: exit %d: %.400s", st, log);
    free(log);
    payload = ss_payload(SS_FILE);
    CHECK(payload && strstr(payload, "request=2 pending=3 result=abandoned") != NULL,
          "a state saved after a load lost the loaded state's abandon");
    free(payload);
    (void)remove(SS_FILE);

    /* Two save frames a skipped VBLANK passed over are one save, at the VBLANK that follows. */
    rr_env("", "");
    set_env("SR_SAVESTATE_DIR", SS_DIR);
    set_env("SR_SAVESTATE_AT", "5,6");
    rr_opt("novblank=5");
    log = rr_run(&st);
    CHECK(st == 0 && strstr(log, "SAVESTATE_SAVED frame=6 bytes=") != NULL &&
              strstr(log, "SAVESTATE_SAVED frame=7 ") == NULL,
          "two save frames over a skipped VBLANK: exit %d: %.400s", st, log);
    free(log);
    (void)remove(SS_FILE);
    rr_env("", "");

    /* A save while the on-screen keyboard is open is refused, and the run goes on unchanged. */
    remove(SS_FILE);
    rr_env("", "");
    set_env("SR_SAVESTATE_DIR", SS_DIR);
    set_env("SR_SAVESTATE_AT", "15");
    log = rr_run(&st);
    final_state(log, got, sizeof got);
    CHECK(st == 0 && strstr(log, "SAVESTATE_REFUSED reason=not-quiet frame=15 detail=the on-screen keyboard is open\n") != NULL &&
              strstr(log, "SAVESTATE_SAVED") == NULL && strcmp(got, want) == 0,
          "save with the keyboard open: exit %d: %.400s", st, log);
    free(log);
    {
        FILE *left = fopen(SS_FILE, "rb");
        CHECK(left == NULL, "a refused save wrote %s", SS_FILE);
        if (left) fclose(left);
    }

    /* So is a save while a dialog is open in the window: its answer is not in the recording yet, so
     * the state could never load. One saved after the dialogs loads and is served their answers. */
    {
        char with_dialogs[160];
        rr_env("", "");
        set_env("SR_SAVESTATE_DIR", SS_DIR);
        set_env("SR_SAVESTATE_AT", "12,20");
        rr_opt("dialogs");
        log = rr_run(&st);
        final_state(log, with_dialogs, sizeof with_dialogs);
        CHECK(st == 0 && strstr(log, "SAVESTATE_REFUSED reason=not-quiet frame=12 detail=a dialog is open\n") != NULL &&
                  strstr(log, "SAVESTATE_SAVED frame=12 ") == NULL && strstr(log, "SAVESTATE_SAVED frame=20 ") != NULL,
              "save with a dialog open: exit %d: %.400s", st, log);
        free(log);
        rr_env("", "");
        set_env("SR_LOADSTATE", SS_FILE);
        rr_opt("dialogs");
        rr_opt("nowindow");
        log = rr_run(&st);
        final_state(log, got, sizeof got);
        CHECK(st == 0 && strstr(log, "LOADSTATE_COMPLETE frame=20 ") != NULL && strcmp(got, with_dialogs) == 0,
              "load of a state saved after dialogs: exit %d: %.400s", st, log);
        free(log);
        (void)remove(SS_FILE);
    }

    /* The replay checkpoint cannot verify an open JPEG library. */
    rr_env("", "");
    set_env("SR_SAVESTATE_DIR", SS_DIR);
    set_env("SR_SAVESTATE_AT", "12");
    rr_opt("jpeg");
    log = rr_run(&st);
    final_state(log, got, sizeof got);
    CHECK(st == 0 && strstr(log, "SAVESTATE_REFUSED reason=not-quiet frame=12 detail=sceJpeg is open") != NULL &&
              strstr(log, "SAVESTATE_SAVED") == NULL && strcmp(got, want) == 0,
          "save with sceJpeg open: exit %d: %.400s", st, log);
    free(log);

    /* A folder that is not there: io-error, named, and the run goes on. */
    rr_env("", "");
    set_env("SR_SAVESTATE_DIR", SS_MISSING_DIR);
    set_env("SR_SAVESTATE_AT", "12");
    log = rr_run(&st);
    final_state(log, got, sizeof got);
    CHECK(st == 0 && strstr(log, "SAVESTATE_REFUSED reason=io-error frame=12 ") != NULL && strcmp(got, want) == 0,
          "save into a missing folder: exit %d: %.400s", st, log);
    free(log);

    /* Loads that are refused before anything is replayed, each with its field's name. */
    {
        static const struct {
            const char *what;
            size_t offset;
            const char *want;
        } edits[] = {
            {"another CpuState ABI", SS_OFF_ABI, "LOADSTATE_REFUSED reason=abi-version "},
            {"another executable", SS_OFF_EXE, "LOADSTATE_REFUSED reason=executable-identity "},
            {"another runtime build", SS_OFF_RUNTIME, "LOADSTATE_REFUSED reason=runtime-identity "},
            {"another segment version", SS_OFF_TABLE + 4u, "LOADSTATE_REFUSED reason=segment-version "},
            {"a changed recording", SS_OFF_PAYLOAD + 40u, "LOADSTATE_REFUSED reason=segment-hash "},
            {"a changed file hash", (size_t)-1, "LOADSTATE_REFUSED reason=file-hash "},
        };
        for (size_t i = 0; i < sizeof edits / sizeof edits[0]; i++) {
            CHECK(ss_flip(SS_STATE12, SS_EDIT, edits[i].offset), "write %s", SS_EDIT);
            rr_env("", "");
            set_env("SR_LOADSTATE", SS_EDIT);
            log = rr_run(&st);
            CHECK(st == 1 && strstr(log, edits[i].want) != NULL && strstr(log, "LOADSTATE: replaying") == NULL &&
                      strstr(log, "CHILD_FINAL") == NULL,
                  "%s: exit %d: %.300s", edits[i].what, st, log);
            free(log);
        }
    }
    rr_env("", "");
    set_env("SR_LOADSTATE", SS_STATE12);
    set_env("SR_DISC_ID", "ULUS10000");
    log = rr_run(&st);
    CHECK(st == 1 && strstr(log, "LOADSTATE_REFUSED reason=disc-id ") != NULL && strstr(log, "CHILD_FINAL") == NULL,
          "load under another disc: exit %d: %.300s", st, log);
    free(log);
    rr_env("", "");
    set_env("SR_LOADSTATE", RR_REC);
    log = rr_run(&st);
    CHECK(st == 1 && strstr(log, "LOADSTATE_REFUSED reason=bad-magic ") != NULL, "a recording is not a state: exit %d: %.300s",
          st, log);
    free(log);
    rr_env("", "");
    set_env("SR_LOADSTATE", SS_STATE12);
    rr_opt("hostclock");
    log = rr_run(&st);
    CHECK(st == 1 && strstr(log, "LOADSTATE_REFUSED reason=clock-not-deterministic ") != NULL &&
              strstr(log, "CHILD_FINAL") == NULL,
          "load on the host clock: exit %d: %.300s", st, log);
    free(log);

    /* A load that does not reach the saved state stops by name and never runs live; one that
     * stops before the save frame is not a pass. */
    rr_env("", "");
    set_env("SR_LOADSTATE", SS_STATE12);
    rr_opt("perturb=6");
    log = rr_run(&st);
    CHECK(st == 1 && strstr(log, "LOADSTATE_MISMATCH frame=12 index=0 kind=digest digest=ram.08900000\n") != NULL &&
              strstr(log, "LOADSTATE_COMPLETE") == NULL && strstr(log, "CHILD_FINAL") == NULL,
          "perturbed load: exit %d: %.300s", st, log);
    free(log);
    rr_env("", "");
    set_env("SR_LOADSTATE", SS_STATE12);
    rr_opt("frames=10");
    log = rr_run(&st);
    CHECK(strstr(log, "LOADSTATE_NOT_RUN reached=9 end=12 checkpoints=0/1\n") != NULL &&
              strstr(log, "LOADSTATE_COMPLETE") == NULL,
          "short load: exit %d: %.300s", st, log);
    free(log);

    /* The Memory Stick and the user's other files (#2146 review): a session that wrote one cannot be
     * saved, since loading it would replay the write; and a load's replay stops by name at the first
     * such write, before the host file changes. A write after LOADSTATE_COMPLETE is the live game's. */
    remove(SS_FILE);
    rr_env("", "");
    set_env("SR_SAVESTATE_DIR", SS_DIR);
    set_env("SR_SAVESTATE_AT", "12");
    rr_opt("userwrite=5");
    log = rr_run(&st);
    CHECK(st == 0 && strstr(log, "SAVESTATE_REFUSED reason=user-file-write frame=12 detail=the game wrote the Memory "
                                 "Stick or a user file (test-write) at frame 4;") != NULL &&
              strstr(log, "SAVESTATE_SAVED") == NULL,
          "save after a user-file write: exit %d: %.400s", st, log);
    free(log);
    rr_opt("userwrite2=8");
    log = rr_run(&st);
    CHECK(st == 0 && strstr(log, "SAVESTATE_REFUSED reason=user-file-write frame=12 detail=the game wrote the Memory "
                                 "Stick or a user file (test-write) at frame 4;") != NULL,
          "save after two user-file writes names the first: exit %d: %.400s", st, log);
    free(log);
    {
        FILE *left = fopen(SS_FILE, "rb");
        CHECK(left == NULL, "a save refused for a user-file write wrote %s", SS_FILE);
        if (left) fclose(left);
    }
    rr_env("", "");
    set_env("SR_LOADSTATE", SS_STATE12);
    rr_opt("person=2");
    rr_opt("userwrite=5");
    log = rr_run(&st);
    CHECK(st == 1 && strstr(log, "LOADSTATE_STOPPED reason=user-file-write frame=4 op=test-write ") != NULL &&
              strstr(log, "LOADSTATE_COMPLETE") == NULL && strstr(log, "LOADSTATE_NOT_RUN") == NULL &&
              strstr(log, "CHILD_FINAL") == NULL,
          "a user-file write during a load's replay: exit %d: %.400s", st, log);
    free(log);
    rr_env("", "");
    set_env("SR_LOADSTATE", SS_STATE12);
    rr_opt("person=2");
    rr_opt("userwrite=15");
    log = rr_run(&st);
    CHECK(st == 0 && strstr(log, "LOADSTATE_COMPLETE frame=12 ") != NULL && strstr(log, "LOADSTATE_STOPPED") == NULL &&
              strstr(log, "CHILD_FINAL") != NULL,
          "a user-file write after the load completed: exit %d: %.400s", st, log);
    free(log);

    /* Payloads the container accepts (valid hashes) that the load must still refuse: an empty one,
     * one with a NUL inside, and a recording that ends after its last checkpoint, which would replay
     * unchecked frames and then go live. */
    payload = ss_payload(SS_STATE12);
    CHECK(payload != NULL, "no payload in %s", SS_STATE12);
    if (payload) {
        const size_t n = strlen(payload);
        static const char end12[] = "\nNKREC_END frame=12\n";
        char *edited = (char *)malloc(n + 1u);
        CHECK(edited != NULL, "payload copy");
        if (edited) {
            static const struct {
                const char *what, *want;
            } cases[] = {
                {"an empty recording", "LOADSTATE_REFUSED reason=segment-payload "},
                {"a NUL inside the recording", "LOADSTATE_REFUSED reason=segment-payload "},
                {"a recording that ends after its last checkpoint", "LOADSTATE_REFUSED reason=not-a-state "},
                {"a recording with no end line", "LOADSTATE_REFUSED reason=not-a-state "},
            };
            for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
                size_t len = n;
                memcpy(edited, payload, n + 1u);
                if (i == 0u) len = 0u;
                else if (i == 1u) edited[n / 2u] = '\0';
                else {
                    CHECK(n > sizeof end12 && strcmp(edited + n - (sizeof end12 - 1u), end12) == 0,
                          "the state does not end at frame 12");
                    if (i == 2u) edited[n - 3u] = '2'; /* "frame=12\n" -> "frame=22\n" */
                    else {
                        len = n - (sizeof end12 - 2u); /* the recording without its NKREC_END line */
                        edited[len] = '\0';
                    }
                }
                CHECK(ss_restate(SS_STATE12, SS_EDIT, edited, len), "restate %s", cases[i].what);
                rr_env("", "");
                set_env("SR_LOADSTATE", SS_EDIT);
                log = rr_run(&st);
                CHECK(st == 1 && strstr(log, cases[i].want) != NULL && strstr(log, "LOADSTATE_COMPLETE") == NULL &&
                          strstr(log, "CHILD_FINAL") == NULL,
                      "%s: exit %d: %.300s", cases[i].what, st, log);
                free(log);
            }
            free(edited);
        }
        free(payload);
    }

    /* What save-state mode refuses at the start. */
    rr_env("", "");
    set_env("SR_SAVESTATE_DIR", SS_DIR);
    rr_opt("hostclock");
    log = rr_run(&st);
    CHECK(st == 1 && strstr(log, "SAVESTATE_REFUSED reason=clock-not-deterministic frame=start ") != NULL &&
              strstr(log, "CHILD_FINAL") == NULL,
          "save-state mode on the host clock: exit %d: %.300s", st, log);
    free(log);
    rr_env(RR_EDIT, "");
    set_env("SR_SAVESTATE_DIR", SS_DIR);
    log = rr_run(&st);
    CHECK(st == 1 && strstr(log, "SR_RECORD and SR_REPLAY cannot be combined with them") != NULL,
          "save-state mode with SR_RECORD: exit %d: %.300s", st, log);
    free(log);
    rr_env("", "");
    set_env("SR_SAVESTATE_AT", "12");
    log = rr_run(&st);
    CHECK(st == 1 && strstr(log, "SR_SAVESTATE_AT needs SR_SAVESTATE_DIR") != NULL, "SR_SAVESTATE_AT alone: exit %d: %.300s",
          st, log);
    free(log);
    rr_env("", "");
    set_env("SR_SAVESTATE_DIR", SS_DIR);
    set_env("SR_SAVESTATE_AT", "12,9");
    log = rr_run(&st);
    CHECK(st == 1 && strstr(log, "SR_SAVESTATE_AT: invalid value '12,9'") != NULL, "a descending SR_SAVESTATE_AT: exit %d: %.300s",
          st, log);
    free(log);
    set_env("SR_SAVESTATE_AT", "12,12");
    log = rr_run(&st);
    CHECK(st == 1 && strstr(log, "SR_SAVESTATE_AT: invalid value '12,12'") != NULL,
          "a repeated SR_SAVESTATE_AT frame: exit %d: %.300s", st, log);
    free(log);
    /* Eight frames is the most it takes; all eight here fall after the run ends. */
    set_env("SR_SAVESTATE_AT", "900001,900002,900003,900004,900005,900006,900007,900008");
    log = rr_run(&st);
    CHECK(st == 0 && strstr(log, "SR_SAVESTATE_AT: invalid value") == NULL,
          "eight SR_SAVESTATE_AT frames: exit %d: %.300s", st, log);
    free(log);
    set_env("SR_SAVESTATE_AT", "900001,900002,900003,900004,900005,900006,900007,900008,900009");
    log = rr_run(&st);
    CHECK(st == 1 && strstr(log, "SR_SAVESTATE_AT: invalid value") != NULL,
          "nine SR_SAVESTATE_AT frames: exit %d: %.300s", st, log);
    free(log);

    free(stream_a);
    (void)remove(SS_EDIT);
    (void)remove(SS_FILE);
    rr_env("", "");
}

int main(int argc, char **argv) {
    sr_mem_init();
    sr_exec_span_reset();
    if (!sr_exec_span_register(CODE_BASE, CODE_END)) {
        fprintf(stderr, "FAIL: code span rejected\n");
        return 1;
    }
    install_program();
    /* The player-state test launches this decoder as its synthetic package (#4969). */
    if (argc > 1 && strcmp(argv[1], "--image") == 0) {
        const char *clock = getenv("SR_DETERMINISTIC_CLOCK");
        const char *replay = getenv("SR_REPLAY");
        g_child_host_clock = !clock || strcmp(clock, "1") != 0;
        g_child.dialogs = 1;
        g_child.no_window = replay && *replay;
        g_child.date = g_child.no_window ? 9999u : 5555u;
        g_child.pad_seed = g_child.no_window ? 2u : 1u;
        return rr_child();
    }
    if (argc == 2 && strncmp(argv[1], "--rr-child", 10) == 0) {
        if (!parse_child_options(argv[1])) {
            fprintf(stderr, "nkstate_selftest: bad child option '%s'\n", argv[1]);
            return 2;
        }
        return rr_child();
    }
    if (argc != 1) {
        fprintf(stderr, "usage: nkstate_selftest\n");
        return 2;
    }
    test_round_trip_continues_identically();
    test_write_file_keeps_a_good_state();
    test_refusals();
    test_capture_refusals();
    test_capture_writes_required_first();
    test_segment_payload_refusals();
    test_pages_segment();
    test_frames_segment();
    test_golden();
    test_checkpoints();
    test_checkpoint_stream();
    test_record_replay();
    test_played_recording();
    test_record_unavailable_keyboard();
    test_state_folder();
    test_save_load();
    if (g_failed) {
        fprintf(stderr, "NKSTATE SELFTEST FAILED\n");
        return 1;
    }
    printf("ALL NKSTATE TESTS PASSED (%u checks)\n", g_checks);
    return 0;
}
