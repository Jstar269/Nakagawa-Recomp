/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
/*
 * tex_scale.c - see tex_scale.h.
 *
 * Jobs live in a fixed table of NK_TEX_SCALE_QUEUE slots, each FREE, QUEUED, RUNNING or DONE,
 * with a sequence number that keeps them first in, first out. The worker threads
 * (nk_tex_scale_worker_count) take QUEUED slots; the renderer thread submits and takes. Nothing
 * here waits for a worker except nk_tex_scale_wait_idle and shutdown. A slot holds a scale or a work job (the texture dump's
 * encode and write); each kind is taken only by its own take call.
 */
#include "tex_scale.h"
#include "tex_mips.h"   /* a level's size, and the levels a texture pack's image does not bring */

#include "../../../third_party/xbrz/xbrz.h"
#include "../vfpu_tables.h"   /* sr_vfpu_hmac_sha256: the soft-shadow texture digest */

#include <SDL3/SDL_atomic.h>   /* a worker a stop leaves behind */
#include <SDL3/SDL_cpuinfo.h>
#include <SDL3/SDL_mutex.h>
#include <SDL3/SDL_thread.h>
#include <SDL3/SDL_timer.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- settings --------------------------------------------------------------------------- */

static NkTexScaleConfig s_cfg;   /* all off until configured */

static void set_why(char *why, size_t cap, const char *text) {
    if (why && cap) snprintf(why, cap, "%s", text);
}

int nk_tex_scale_parse(int factor, int smart2d, const char *budget_mb,
                       NkTexScaleConfig *out, char *why, size_t why_cap) {
    NkTexScaleConfig c = { 0, 0, (uint64_t)NK_TEX_SCALE_DEFAULT_BUDGET_MB << 20 };
    memset(out, 0, sizeof(*out));
    out->budget_bytes = c.budget_bytes;
    if (factor != 0 && (factor < 2 || factor > NK_TEX_SCALE_MAX)) {
        set_why(why, why_cap, "texscale takes off, 2, 3, 4, 5 or 6");
        return 0;
    }
    c.factor = factor;
    if (smart2d != 0 && smart2d != 1) {
        set_why(why, why_cap, "smart2d takes off or on");
        return 0;
    }
    c.smart2d = smart2d;
    if (budget_mb && budget_mb[0]) {
        char *end = NULL;
        unsigned long v = strtoul(budget_mb, &end, 10);
        if (!end || *end || budget_mb[0] < '0' || budget_mb[0] > '9' || v < 1ul || v > 8192ul) {
            set_why(why, why_cap, "SR_TEX_SCALE_BUDGET_MB takes 1 to 8192");
            return 0;
        }
        c.budget_bytes = (uint64_t)v << 20;
    }
    *out = c;
    return 1;
}

void nk_tex_scale_configure(const NkTexScaleConfig *cfg) {
    if (cfg) s_cfg = *cfg;
    else memset(&s_cfg, 0, sizeof(s_cfg));
}

const NkTexScaleConfig *nk_tex_scale_config(void) { return &s_cfg; }

size_t nk_tex_scale_guest_visible_line(const NkTexScaleConfig *cfg, char *out, size_t cap) {
    if (!out || cap == 0) return 0;
    out[0] = '\0';
    if (!cfg || (!cfg->factor && !cfg->smart2d)) return 0;
    const int n = snprintf(out, cap,
                           "TEX_SCALE: guest-visible (contract section 11.3.3): each present commits the frame, "
                           "with its scaled copies and nearest 2D draws in it, to guest VRAM");
    return n < 0 ? 0 : ((size_t)n < cap ? (size_t)n : cap - 1);
}

uint64_t nk_tex_scale_budget_for_vram(uint64_t device_local_bytes) {
    if (!device_local_bytes) return (uint64_t)NK_TEX_SCALE_DEFAULT_BUDGET_MB << 20;
    uint64_t mb = (device_local_bytes / 8u) >> 20;
    if (mb < NK_TEX_SCALE_VRAM_BUDGET_MIN_MB) mb = NK_TEX_SCALE_VRAM_BUDGET_MIN_MB;
    if (mb > NK_TEX_SCALE_VRAM_BUDGET_MAX_MB) mb = NK_TEX_SCALE_VRAM_BUDGET_MAX_MB;
    return mb << 20;
}

static uint64_t s_device_vram;   /* the renderer device's largest device-local heap; 0 = unknown */

void nk_tex_scale_set_device_vram(uint64_t device_local_bytes) { s_device_vram = device_local_bytes; }

uint64_t nk_tex_scale_default_budget_bytes(void) { return nk_tex_scale_budget_for_vram(s_device_vram); }

static char s_start_line[384];   /* what the last nk_tex_scale_init printed */

static void start_line(const char *text) {
    const size_t used = strlen(s_start_line);
    if (used + 1 < sizeof(s_start_line)) snprintf(s_start_line + used, sizeof(s_start_line) - used, "%s\n", text);
    fprintf(stderr, "%s\n", text);
}

const char *nk_tex_scale_start_lines(void) { return s_start_line; }

const NkTexScaleConfig *nk_tex_scale_init(int enhanced, int factor, int smart2d, char *refused,
                                          size_t refused_cap) {
    memset(&s_cfg, 0, sizeof(s_cfg));
    s_start_line[0] = '\0';
    set_why(refused, refused_cap, "");
    const int asked = factor != 0 || smart2d != 0;
#ifdef NK_TEX_SCALE_MUTANT_NO_ACE_GATE
    enhanced = 1;   /* tex-scale-gate-mutant: the Ace gate removed; the settings cell must fail */
#endif
    if (!enhanced) {
        /* Authentic: nothing is read further, and a request is named, not obeyed. */
        if (asked) start_line("TEX_SCALE: off (texture scaling and the smart 2D filter need Enhanced or Ace)");
        return &s_cfg;
    }
    const char *budget = getenv("SR_TEX_SCALE_BUDGET_MB");
    char why[96], line[256];
    NkTexScaleConfig c;
    if (!nk_tex_scale_parse(factor, smart2d, budget, &c, why, sizeof(why))) {
        snprintf(line, sizeof(line), "TEX_SCALE: refused (%s)", why);
        start_line(line);
        set_why(refused, refused_cap, why);
        return &s_cfg;
    }
    if (!budget || !budget[0]) c.budget_bytes = nk_tex_scale_default_budget_bytes();
    s_cfg = c;
    if (c.factor || c.smart2d) {
        char f[8];
        if (c.factor) snprintf(f, sizeof(f), "%d", c.factor); else snprintf(f, sizeof(f), "off");
        snprintf(line, sizeof(line), "TEX_SCALE: on (xbrz=%s, smart2d=%s, budget_mb=%llu)", f,
                 c.smart2d ? "on" : "off", (unsigned long long)(c.budget_bytes >> 20));
        start_line(line);
        if (nk_tex_scale_guest_visible_line(&c, line, sizeof(line))) start_line(line);
    }
    return &s_cfg;
}

int nk_tex_scale_factor_for(int want, int w, int h) {
    if (want < 2 || w <= 0 || h <= 0) return 0;
    int side = w > h ? w : h;
    int f = want > NK_TEX_SCALE_MAX ? NK_TEX_SCALE_MAX : want;
    while (f >= 2 && side * f > NK_TEX_SCALE_MAX_DIM) f--;
    return f >= 2 ? f : 0;
}

/* ---- budget ------------------------------------------------------------------------------ */

static uint64_t s_budget_used, s_budget_peak;

int nk_tex_scale_budget_take(uint64_t bytes) {
    if (s_budget_used + bytes > s_cfg.budget_bytes) return 0;
    s_budget_used += bytes;
    if (s_budget_used > s_budget_peak) s_budget_peak = s_budget_used;
    return 1;
}

void nk_tex_scale_budget_give(uint64_t bytes) {
    s_budget_used = bytes > s_budget_used ? 0 : s_budget_used - bytes;
}

uint64_t nk_tex_scale_budget_used(void) { return s_budget_used; }

/* ---- the pure scale ----------------------------------------------------------------------- */

#define PAD 2   /* xBRZ reads two texels past each output texel's own (its 4x4 kernels) */

/* RGBA (R low) <-> ARGB (B low): the two orders differ only in bytes 0 and 2. */
static inline uint32_t swap_rb(uint32_t p) {
    return (p & 0xFF00FF00u) | ((p & 0xFFu) << 16) | ((p >> 16) & 0xFFu);
}

static inline int edge(int i, int n, int clamp) {
    if (clamp) return i < 0 ? 0 : (i >= n ? n - 1 : i);
    i %= n;
    return i < 0 ? i + n : i;
}

/* Stack the levels vertically. Each has its own two rows and columns of neighbours
 * on every side, so the one xBRZ pass sees each level as if it were alone. */
static int atlas_height(int h, unsigned levels) {
    int rows = 0;
    for (unsigned l = 0; l < levels; l++) rows += nk_tex_mips_dim(h, l) + 2 * PAD;
    return rows;
}

size_t nk_tex_scale_texels(int w, int h, unsigned levels) {
    size_t n = 0;
    for (unsigned l = 0; l < levels; l++)
        n += (size_t)nk_tex_mips_dim(w, l) * nk_tex_mips_dim(h, l);
    return n;
}

static int scale_chain(const uint32_t *rgba, int w, int h, int factor, int clamp_u, int clamp_v,
                       unsigned levels, uint32_t *out) {
    if (factor < 2 || factor > NK_TEX_SCALE_MAX || w <= 0 || h <= 0) return 0;
    const int pw = w + 2 * PAD, ph = atlas_height(h, levels);
    uint32_t *src = (uint32_t *)calloc((size_t)pw * ph, sizeof(uint32_t));
    uint32_t *big = (uint32_t *)malloc((size_t)pw * (size_t)ph * (size_t)factor * (size_t)factor *
                                       sizeof(uint32_t));
    if (!src || !big) {
        free(src);
        free(big);
        return 0;
    }
    int top = 0;
    for (unsigned l = 0; l < levels; l++) {
        const int lw = nk_tex_mips_dim(w, l), lh = nk_tex_mips_dim(h, l);
        for (int y = 0; y < lh + 2 * PAD; y++) {
            const uint32_t *row = rgba + (size_t)edge(y - PAD, lh, clamp_v) * lw;
            for (int x = 0; x < lw + 2 * PAD; x++)
                src[(size_t)(top + y) * pw + x] = swap_rb(row[edge(x - PAD, lw, clamp_u)]);
        }
        rgba += (size_t)lw * lh;
        top += lh + 2 * PAD;
    }
    int ok = nk_xbrz_scale(factor, src, big, pw, ph, NULL, PAD, ph - PAD);
    top = PAD;
    for (unsigned l = 0; ok && l < levels; l++) {
        /* Vulkan halves the scaled size. Once a guest axis reaches one texel,
         * its repeated copies may need fewer than factor samples. */
        const unsigned ow = nk_tex_mips_dim(w * factor, l), oh = nk_tex_mips_dim(h * factor, l);
        const size_t bw = (size_t)pw * factor;
        for (unsigned y = 0; y < oh; y++) {
            const uint32_t *in = big + (y + (size_t)top * factor) * bw + PAD * factor;
            for (unsigned x = 0; x < ow; x++) *out++ = swap_rb(in[x]);
        }
        top += nk_tex_mips_dim(h, l) + 2 * PAD;
    }
    free(src);
    free(big);
    return ok;
}

int nk_tex_scale_image(const uint32_t *rgba, int w, int h, int factor, int clamp_u, int clamp_v,
                       uint32_t *out) {
    return scale_chain(rgba, w, h, factor, clamp_u, clamp_v, 1, out);
}

/* ---- jobs ---------------------------------------------------------------------------------- */

enum { JOB_FREE, JOB_QUEUED, JOB_RUNNING, JOB_DONE };

typedef struct {
    int state;
    uint64_t seq;
    uint64_t serial, hash;
    int w, h, factor, clamp_u, clamp_v;
    int image_w, image_h, levels;   /* the result: a scale's w*factor x h*factor */
    int given;       /* an image job (nk_tex_scale_submit_image): the levels dst holds from the start */
    uint32_t *src;   /* the texture's levels, one after another, owned while QUEUED/RUNNING; NULL for an image job */
    uint32_t *dst;   /* the result, owned while DONE; an image job's from the start */
    int failed;
    uint64_t host;   /* host bytes counted against NK_TEX_SCALE_HOST_MB while the slot is not FREE */
    /* A work job (nk_tex_scale_submit_work): run(ctx) on a worker; ctx stays the caller's. */
    NkTexScaleWorkFn run;
    void *ctx;
} Job;

static Job s_jobs[NK_TEX_SCALE_QUEUE];
static uint64_t s_seq;
static SDL_Mutex *s_mx;
static SDL_Condition *s_work_cv, *s_idle_cv;
static SDL_Thread *s_threads[NK_TEX_SCALE_WORKERS_MAX];
static int s_workers;          /* threads in s_threads that started */
static int s_report_workers;   /* the most that started in this process, for the exit line */
static int s_started, s_quit, s_hold, s_sync;
static NkTexScaleStats s_stats;
/* Host bytes the jobs not FREE hold or will hold, under s_mx (nk_tex_scale_job_bytes for a scale). */
static uint64_t s_host_bytes;

/* The curve the missing levels of an image are made with, set up under s_mx before the first such job
 * is queued and only read after. */
static NkTexMipsCurve s_curve;
static int s_curve_ready;

/* A side of mip level `level`, at least 1. */
static int level_side(int side, int level) { return side >> level > 0 ? side >> level : 1; }

uint64_t nk_tex_scale_image_bytes(int w, int h, int levels) {
    if (w < 1 || h < 1 || w > NK_TEX_SCALE_MAX_DIM || h > NK_TEX_SCALE_MAX_DIM || levels < 1 ||
        levels > NK_TEX_SCALE_MAX_LEVELS || (w > h ? w : h) >> (levels - 1) == 0)
        return 0;
    uint64_t texels = 0;
    for (int l = 0; l < levels; l++) texels += (uint64_t)level_side(w, l) * (uint64_t)level_side(h, l);
    return texels * 4u;
}

/* Host bytes of a scale's job: its texture, its result, and scale_chain's two padded buffers, live while it runs. */
static uint64_t chain_bytes(int w, int h, int factor, unsigned levels) {
    if (factor < 2 || factor > NK_TEX_SCALE_MAX || w <= 0 || h <= 0 ||
        w > NK_TEX_SCALE_MAX_DIM / factor || h > NK_TEX_SCALE_MAX_DIM / factor ||
        !levels || (levels > 1 && levels > nk_tex_mips_levels(w, h)))
        return 0;
    const uint64_t padded = (uint64_t)(w + 2 * PAD) * atlas_height(h, levels);
    return 4u * (nk_tex_scale_texels(w, h, levels) + nk_tex_scale_texels(w * factor, h * factor, levels) +
                 padded * (1u + factor * factor));
}

uint64_t nk_tex_scale_job_bytes(int w, int h, int factor) {
    return chain_bytes(w, h, factor, 1);
}

/* A scale job's work, touching no shared state (a worker runs it outside s_mx): the result, or
 * NULL when it failed, and the time it took. */
static uint32_t *scale_job_pixels(const Job *j, uint64_t *spent) {
    const uint64_t t0 = SDL_GetTicksNS();
    if (j->given) {   /* an image: the levels it was not given, each from the one above */
        uint32_t *above = j->dst;
        for (int l = 1; l < j->levels; l++) {
            const int aw = level_side(j->image_w, l - 1), ah = level_side(j->image_h, l - 1);
            uint32_t *level = above + (size_t)aw * (size_t)ah;
            if (l >= j->given) nk_tex_mips_halve(&s_curve, above, (uint32_t)aw, (uint32_t)ah, level);
            above = level;
        }
        *spent = SDL_GetTicksNS() - t0;
        return j->dst;
    }
    const size_t n = nk_tex_scale_texels(j->w * j->factor, j->h * j->factor, j->levels);
    uint32_t *dst = (uint32_t *)malloc(n * sizeof(uint32_t));
    if (dst && !scale_chain(j->src, j->w, j->h, j->factor, j->clamp_u, j->clamp_v, j->levels, dst)) {
        free(dst);
        dst = NULL;
    }
    *spent = SDL_GetTicksNS() - t0;
    return dst;
}

/* Publish a scale job's result (NULL: it failed), under s_mx. */
static void scale_job_done(Job *j, uint32_t *dst, uint64_t spent) {
    free(j->src);
    j->src = NULL;
    j->dst = dst;
    j->failed = dst == NULL;
    j->state = JOB_DONE;
    s_stats.scale_ns += spent;
    if (dst && !j->given) s_stats.scaled++;
}

/* The oldest slot in `state`; `scale_only` skips work jobs. */
static Job *oldest_of(int state, int scale_only) {
    Job *best = NULL;
    for (int i = 0; i < NK_TEX_SCALE_QUEUE; i++) {
        const Job *j = &s_jobs[i];
        if (j->state != state || (scale_only && j->run)) continue;
        if (!best || j->seq < best->seq) best = &s_jobs[i];
    }
    return best;
}

static Job *oldest(int state) { return oldest_of(state, 0); }

/* A worker's own block, which outlives the pool when a stop leaves the worker inside a work job:
 * WORKER_IN_WORK is set under s_mx before the job runs; afterwards the worker swaps it back to
 * WORKER_OTHER, unless the stop swapped it to WORKER_LEFT first. Then the pool, its lock and the
 * job's slot may be gone, so the worker frees the block and returns without touching them. */
enum { WORKER_OTHER, WORKER_IN_WORK, WORKER_LEFT };
typedef struct {
    SDL_AtomicInt state;
} WorkerCtl;
static WorkerCtl *s_ctl[NK_TEX_SCALE_WORKERS_MAX];

static int worker(void *arg) {
    WorkerCtl *ctl = (WorkerCtl *)arg;
    SDL_LockMutex(s_mx);
    for (;;) {
        Job *j = NULL;
        while (!s_quit && (s_hold || !(j = oldest(JOB_QUEUED)))) SDL_WaitCondition(s_work_cv, s_mx);
        if (s_quit) break;
        j->state = JOB_RUNNING;
        if (j->run) {
            /* A work job: the caller's function, outside the lock, then done. */
            SDL_SetAtomicInt(&ctl->state, WORKER_IN_WORK);
            SDL_UnlockMutex(s_mx);
            j->run(j->ctx);
            if (!SDL_CompareAndSwapAtomicInt(&ctl->state, WORKER_IN_WORK, WORKER_OTHER)) {
                free(ctl);   /* left by nk_tex_scale_shutdown: nothing here is this worker's now */
                return 0;
            }
            SDL_LockMutex(s_mx);
            j->state = JOB_DONE;
            s_stats.work_done++;
            SDL_BroadcastCondition(s_idle_cv);
            continue;
        }
        SDL_UnlockMutex(s_mx);
        uint64_t spent = 0;
        uint32_t *dst = scale_job_pixels(j, &spent);
        SDL_LockMutex(s_mx);
        scale_job_done(j, dst, spent);
        SDL_BroadcastCondition(s_idle_cv);
    }
    SDL_UnlockMutex(s_mx);
    return 0;
}

int nk_tex_scale_worker_count(int logical_cpus) {
    const int spare = logical_cpus - 2;
    if (spare < NK_TEX_SCALE_WORKERS_MIN) return NK_TEX_SCALE_WORKERS_MIN;
    return spare > NK_TEX_SCALE_WORKERS_MAX ? NK_TEX_SCALE_WORKERS_MAX : spare;
}

int nk_tex_scale_workers(void) { return s_started ? s_workers : 0; }

static int s_start_fault;   /* nk_tex_scale_set_start_fault */
static int s_sync_live;     /* the mutexes and conditions made here and not destroyed yet */
/* No worker started this time: the caller runs every job (as nk_tex_scale_set_sync does), until
 * the shutdown that ends this start. */
static int s_no_workers;

static void count_made(const void *obj) { if (obj) s_sync_live++; }

/* Destroy the mutex and conditions that exist and forget them. */
static void sync_destroy(void) {
    if (s_work_cv) { SDL_DestroyCondition(s_work_cv); s_sync_live--; }
    if (s_idle_cv) { SDL_DestroyCondition(s_idle_cv); s_sync_live--; }
    if (s_mx) { SDL_DestroyMutex(s_mx); s_sync_live--; }
    s_work_cv = s_idle_cv = NULL;
    s_mx = NULL;
}

static int ensure_started(void) {
    if (s_started) return 1;
    s_mx = SDL_CreateMutex();
    count_made(s_mx);
    s_work_cv = SDL_CreateCondition();
    count_made(s_work_cv);
    s_idle_cv = s_start_fault == NK_TEX_SCALE_FAULT_SYNC ? NULL : SDL_CreateCondition();
    count_made(s_idle_cv);
    if (!s_mx || !s_work_cv || !s_idle_cv) {
        sync_destroy();   /* a later call tries again from nothing */
        return 0;
    }
    s_started = 1;
    s_quit = 0;
    s_workers = 0;
    s_no_workers = 0;
    const int want = nk_tex_scale_worker_count(SDL_GetNumLogicalCPUCores());
    for (int i = 0; i < want; i++) {
        WorkerCtl *ctl = (WorkerCtl *)calloc(1, sizeof(*ctl));
        s_threads[i] = !ctl || s_start_fault == NK_TEX_SCALE_FAULT_THREAD
                           ? NULL : SDL_CreateThread(worker, "nk-texscale", ctl);
        if (!s_threads[i]) {
            /* The workers that started run every job; with none a queued job would never run, so
             * the caller scales instead. */
            fprintf(stderr, "TEX_SCALE: worker thread %d of %d unavailable (%s)%s\n", i + 1, want,
                    ctl ? SDL_GetError() : "no memory", i ? "" : "; scaling on the renderer thread");
            free(ctl);
            if (!i) s_no_workers = 1;
            break;
        }
        s_ctl[i] = ctl;
        s_workers++;
    }
    if (s_workers > s_report_workers) s_report_workers = s_workers;
    return 1;
}

/* Room for a job holding `host` bytes, under s_mx: a free slot, and the jobs' host memory stays
 * within NK_TEX_SCALE_HOST_MB (one job is always accepted, so the largest copy can be made). The
 * one test for nk_tex_scale_can_submit and nk_tex_scale_submit, so a caller told there is room is
 * never refused (a refused retry would decode again on every hit). A scale is counted with the
 * scratch it makes while it runs (nk_tex_scale_job_bytes), so the cap bounds the memory however
 * many workers run at once. */
static Job *room_for(uint64_t host) {
    Job *j = oldest(JOB_FREE);
    if (!j) return NULL;
    int empty = 1;   /* no job at all: a job of 0 host bytes still makes the table not empty */
    for (int i = 0; i < NK_TEX_SCALE_QUEUE && empty; i++) empty = s_jobs[i].state == JOB_FREE;
    if (!empty && s_host_bytes + host > ((uint64_t)NK_TEX_SCALE_HOST_MB << 20)) return NULL;
    return j;
}

int nk_tex_scale_can_submit(int w, int h, int factor) {
    return nk_tex_scale_can_submit_chain(w, h, factor, 1);
}

int nk_tex_scale_can_submit_chain(int w, int h, int factor, unsigned levels) {
    const uint64_t host = chain_bytes(w, h, factor, levels);
    return host && nk_tex_scale_can_submit_work(host);
}

int nk_tex_scale_submit(uint64_t serial, uint64_t hash, const uint32_t *rgba, int w, int h,
                        int factor, int clamp_u, int clamp_v) {
    return nk_tex_scale_submit_chain(serial, hash, rgba, w, h, factor, clamp_u, clamp_v, 1);
}

int nk_tex_scale_submit_chain(uint64_t serial, uint64_t hash, const uint32_t *rgba, int w, int h,
                              int factor, int clamp_u, int clamp_v, unsigned levels) {
    const uint64_t host = chain_bytes(w, h, factor, levels);
    if (!host || !rgba || !ensure_started()) return 0;
    SDL_LockMutex(s_mx);
    Job *j = room_for(host);
    if (!j) {
        s_stats.refused_full++;
        SDL_UnlockMutex(s_mx);
        return 0;
    }
    const size_t bytes = nk_tex_scale_texels(w, h, levels) * sizeof(uint32_t);
    j->src = (uint32_t *)malloc(bytes);
    if (!j->src) {
        SDL_UnlockMutex(s_mx);
        return 0;
    }
    s_host_bytes += host;
    j->host = host;
    j->run = NULL;
    j->ctx = NULL;
    memcpy(j->src, rgba, bytes);
    j->serial = serial;
    j->hash = hash;
    j->w = w; j->h = h; j->factor = factor;
    j->clamp_u = clamp_u; j->clamp_v = clamp_v;
    j->image_w = w * factor; j->image_h = h * factor;
    j->levels = (int)levels;
    j->given = 0;
    j->dst = NULL;
    j->failed = 0;
    j->seq = ++s_seq;
    s_stats.submitted++;
    if (s_sync || s_no_workers) {
        j->state = JOB_RUNNING;
        uint64_t spent = 0;
        uint32_t *dst = scale_job_pixels(j, &spent);
        scale_job_done(j, dst, spent);
    } else {
        j->state = JOB_QUEUED;
        SDL_SignalCondition(s_work_cv);
    }
    SDL_UnlockMutex(s_mx);
    return 1;
}

int nk_tex_scale_can_submit_image(uint64_t bytes) {
    if (!bytes || !ensure_started()) return 0;
    SDL_LockMutex(s_mx);
    const int room = room_for(bytes) != NULL;
    SDL_UnlockMutex(s_mx);
    return room;
}

int nk_tex_scale_submit_image(uint64_t serial, uint64_t hash, int w, int h, const NkTexScaleImage *img) {
    const uint64_t host = img ? nk_tex_scale_image_bytes(img->w, img->h, img->levels) : 0;
    if (!host || w <= 0 || h <= 0 || img->factor < 1 || img->given < 1 || img->given > img->levels) return 0;
    if (!ensure_started()) return 0;
    SDL_LockMutex(s_mx);
    Job *j = room_for(host);
    if (!j) {
        s_stats.refused_full++;
        SDL_UnlockMutex(s_mx);
        return 0;
    }
    uint32_t *dst = (uint32_t *)malloc((size_t)host);
    if (!dst) {
        SDL_UnlockMutex(s_mx);
        return 0;
    }
    uint32_t *at = dst;
    for (int l = 0; l < img->given; l++) {
        const size_t n = (size_t)level_side(img->w, l) * (size_t)level_side(img->h, l);
        memcpy(at, img->px[l], n * sizeof(uint32_t));
        at += n;
    }
    memset(j, 0, sizeof(*j));
    j->dst = dst;
    j->serial = serial;
    j->hash = hash;
    j->w = w; j->h = h; j->factor = img->factor;
    j->image_w = img->w; j->image_h = img->h;
    j->levels = img->levels;
    j->given = img->given;
    j->seq = ++s_seq;
    j->host = host;
    s_host_bytes += host;
    s_stats.submitted++;
    if (j->given == j->levels) {
        j->state = JOB_DONE;
    } else {
        if (!s_curve_ready) { nk_tex_mips_curve_init(&s_curve); s_curve_ready = 1; }
        if (s_sync || s_no_workers) {
            j->state = JOB_RUNNING;
            uint64_t spent = 0;
            uint32_t *made = scale_job_pixels(j, &spent);
            scale_job_done(j, made, spent);
        } else {
            j->state = JOB_QUEUED;
            SDL_SignalCondition(s_work_cv);
        }
    }
    SDL_UnlockMutex(s_mx);
    return 1;
}

int nk_tex_scale_submit_ready(uint64_t serial, uint64_t hash, const uint32_t *rgba, int w, int h,
                              int factor) {
    if (factor < 2 || factor > NK_TEX_SCALE_MAX || w <= 0 || h <= 0 || !rgba) return 0;
    NkTexScaleImage img = { .w = w * factor, .h = h * factor, .levels = 1, .given = 1, .factor = factor };
    img.px[0] = rgba;
    return nk_tex_scale_submit_image(serial, hash, w, h, &img);
}

int nk_tex_scale_can_submit_work(uint64_t host_bytes) {
    if (!ensure_started()) return 0;
    SDL_LockMutex(s_mx);
    const int room = room_for(host_bytes) != NULL;
    SDL_UnlockMutex(s_mx);
    return room;
}

int nk_tex_scale_submit_work(NkTexScaleWorkFn run, void *ctx, uint64_t host_bytes) {
    if (!run) return 0;
    if (!ensure_started()) return 0;
    SDL_LockMutex(s_mx);
    Job *j = room_for(host_bytes);
    if (!j) {
        s_stats.work_refused++;
        SDL_UnlockMutex(s_mx);
        return 0;
    }
    memset(j, 0, sizeof(*j));
    j->run = run;
    j->ctx = ctx;
    j->host = host_bytes;
    j->seq = ++s_seq;
    s_host_bytes += host_bytes;
    s_stats.work_submitted++;
    if (s_sync || s_no_workers) {
        /* No worker (or a test's sync mode): run it here, as a scale is run here. */
        j->state = JOB_RUNNING;
        run(ctx);
        j->state = JOB_DONE;
        s_stats.work_done++;
    } else {
        j->state = JOB_QUEUED;
        SDL_SignalCondition(s_work_cv);
    }
    SDL_UnlockMutex(s_mx);
    return 1;
}

int nk_tex_scale_take_work(NkTexScaleWorkFn run, void **ctx) {
    *ctx = NULL;
    if (!s_started || !run) return 0;
    SDL_LockMutex(s_mx);
    Job *j = NULL;
    for (int i = 0; i < NK_TEX_SCALE_QUEUE; i++)
        if (s_jobs[i].state == JOB_DONE && s_jobs[i].run == run && (!j || s_jobs[i].seq < j->seq)) j = &s_jobs[i];
    if (j) {
        *ctx = j->ctx;
        s_host_bytes = j->host > s_host_bytes ? 0 : s_host_bytes - j->host;
        memset(j, 0, sizeof(*j));   /* JOB_FREE */
    }
    SDL_UnlockMutex(s_mx);
    return j != NULL;
}

int nk_tex_scale_work_pending(NkTexScaleWorkFn run) {
    if (!s_started) return 0;
    SDL_LockMutex(s_mx);
    int n = 0;
    for (int i = 0; i < NK_TEX_SCALE_QUEUE; i++)
        if (s_jobs[i].run && s_jobs[i].run == run && (s_jobs[i].state == JOB_QUEUED || s_jobs[i].state == JOB_RUNNING)) n++;
    SDL_UnlockMutex(s_mx);
    return n;
}

int nk_tex_scale_wait_work(NkTexScaleWorkFn run, uint32_t timeout_ms) {
    if (!s_started || !run) return 1;
    const uint64_t end = SDL_GetTicks() + timeout_ms;
    SDL_LockMutex(s_mx);
    s_stats.waits++;
    for (;;) {
        int busy = 0;
        for (int i = 0; i < NK_TEX_SCALE_QUEUE && !busy; i++)
            busy = s_jobs[i].run == run && (s_jobs[i].state == JOB_QUEUED || s_jobs[i].state == JOB_RUNNING);
        const uint64_t now = SDL_GetTicks();
        if (!busy || now >= end) {
            SDL_UnlockMutex(s_mx);
            return !busy;
        }
        (void)SDL_WaitConditionTimeout(s_idle_cv, s_mx, (Sint32)(end - now));
    }
}

int nk_tex_scale_on_worker(void) {
    if (!s_started) return 0;
    const SDL_ThreadID me = SDL_GetCurrentThreadID();
    for (int i = 0; i < s_workers; i++)
        if (s_threads[i] && SDL_GetThreadID(s_threads[i]) == me) return 1;
    return 0;
}

int nk_tex_scale_take(NkTexScaleResult *out) { return nk_tex_scale_take_fit(out, UINT64_MAX); }

int nk_tex_scale_take_fit(NkTexScaleResult *out, uint64_t limit) {
    memset(out, 0, sizeof(*out));
    if (!s_started) return 0;
    int larger = 0;
    SDL_LockMutex(s_mx);
    for (;;) {
        Job *j = oldest_of(JOB_DONE, 1);
        if (!j) break;
        larger = !j->failed && j->dst && nk_tex_scale_image_bytes(j->image_w, j->image_h, j->levels) > limit;
        if (larger) break;
        j->state = JOB_FREE;
        const uint64_t host = j->host;
        s_host_bytes = host > s_host_bytes ? 0 : s_host_bytes - host;
        if (j->failed || !j->dst) {
            s_stats.discarded++;
            continue;
        }
        out->serial = j->serial;
        out->hash = j->hash;
        out->w = j->w; out->h = j->h; out->factor = j->factor;
        out->image_w = j->image_w; out->image_h = j->image_h;
        out->levels = j->levels;
        out->rgba = j->dst;
        j->dst = NULL;
        s_stats.taken++;
        SDL_UnlockMutex(s_mx);
        return 1;
    }
    SDL_UnlockMutex(s_mx);
    return -larger;
}

void nk_tex_scale_release(NkTexScaleResult *res) {
    if (!res) return;
    free(res->rgba);
    res->rgba = NULL;
}

void nk_tex_scale_set_sync(int on) { s_sync = on ? 1 : 0; }

void nk_tex_scale_set_start_fault(int fault) { s_start_fault = fault; }

int nk_tex_scale_sync_objects(void) { return s_sync_live; }

void nk_tex_scale_set_hold(int on) {
    if (!ensure_started()) return;
    SDL_LockMutex(s_mx);
    s_hold = on ? 1 : 0;
    SDL_BroadcastCondition(s_work_cv);
    SDL_UnlockMutex(s_mx);
}

void nk_tex_scale_wait_idle(void) {
    if (!s_started) return;
    SDL_LockMutex(s_mx);
    s_stats.waits++;
    while (oldest(JOB_RUNNING) || (!s_hold && oldest(JOB_QUEUED))) SDL_WaitCondition(s_idle_cv, s_mx);
    SDL_UnlockMutex(s_mx);
}

void nk_tex_scale_shutdown(void) {
    if (!s_started) return;
    SDL_LockMutex(s_mx);
    s_quit = 1;
    SDL_BroadcastCondition(s_work_cv);
    SDL_UnlockMutex(s_mx);
    /* With s_quit set no worker starts another job. One inside a work job (a texture dump's write
     * to a stalled drive) may never finish, and its owner's bounded wait has already given up on
     * it, so it is left running, not joined: it frees its own block and touches nothing here once
     * the job returns. A worker inside a scale, or about to stop, is joined. */
    int left = 0;
    for (int i = 0; i < s_workers; i++) {
        if (s_threads[i] && SDL_CompareAndSwapAtomicInt(&s_ctl[i]->state, WORKER_IN_WORK, WORKER_LEFT)) {
            SDL_DetachThread(s_threads[i]);
            left++;
        } else {
            if (s_threads[i]) SDL_WaitThread(s_threads[i], NULL);
            free(s_ctl[i]);
        }
        s_threads[i] = NULL;
        s_ctl[i] = NULL;
    }
    s_workers = 0;
    if (left) {
        s_stats.workers_left += (uint64_t)left;
        fprintf(stderr, "TEX_SCALE: shutdown left %d workers inside a work job that had not finished; they "
                        "are not waited for\n", left);
    }
    /* A work job's context is its owner's, which takes every one before this (the texture dump
     * does); one left here is said, never dropped in silence. */
    int untaken = 0;
    for (int i = 0; i < NK_TEX_SCALE_QUEUE; i++)
        if (s_jobs[i].run && s_jobs[i].state != JOB_FREE) untaken++;
    if (untaken) fprintf(stderr, "TEX_SCALE: shutdown with %d work jobs not taken by their owner\n", untaken);
    for (int i = 0; i < NK_TEX_SCALE_QUEUE; i++) {
        free(s_jobs[i].src);
        free(s_jobs[i].dst);
        memset(&s_jobs[i], 0, sizeof(s_jobs[i]));
    }
    sync_destroy();
    s_started = 0;
    s_no_workers = 0;
    s_hold = 0;
    s_host_bytes = 0;
}

void nk_tex_scale_stats(NkTexScaleStats *out) {
    if (s_started) SDL_LockMutex(s_mx);
    *out = s_stats;
    if (s_started) SDL_UnlockMutex(s_mx);
    out->budget_used = s_budget_used;
    out->budget_peak = s_budget_peak;
}

void nk_tex_scale_report(void) {
    if (!s_cfg.factor && !s_cfg.smart2d) return;
    NkTexScaleStats st;
    nk_tex_scale_stats(&st);
    fprintf(stderr, "TEX_SCALE: exit (scaled=%llu, queue_full=%llu, discarded=%llu, budget_peak_mb=%llu, "
                    "worker_ms=%llu, workers=%d)\n",
            (unsigned long long)st.scaled, (unsigned long long)st.refused_full,
            (unsigned long long)st.discarded, (unsigned long long)(st.budget_peak >> 20),
            (unsigned long long)(st.scale_ns / 1000000ull), s_report_workers);
}

/* ---- smart 2D filter ------------------------------------------------------------------- */

/* Texture coordinates are floats the guest wrote as integers, so a 1:1 draw may sit a little off
 * the texel lattice. The two filters agree at 1x only where the coordinate a pixel centre samples
 * is at or just above a texel centre: the linear rule (psp.frag) floors u - 0.5 to a 1/16 step,
 * so a centre even 1/4096 below takes 1/16 of the texel before, while nearest takes the texel
 * itself. The shader first rounds the coordinate to 1/4096, which lifts a value up to 1/8192
 * below a centre onto it. So every pixel centre's coordinate must lie in
 * [centre - S2D_BELOW, centre + S2D_ABOVE]. S2D_BELOW covers only this test's own float rounding,
 * so the shader's whole 1/8192 rounding margin is left for a host's interpolation error (at
 * u >= 512 one float step is already 1/16384, so a value accepted lower would leave the host one
 * or two steps). S2D_ABOVE stays well inside the 1/16 step. The map may also drift at most
 * S2D_EPS over the whole span: a bound on the slope alone would let a wide draw drift by texels
 * (480 pixels over 487 texels). The coordinate is linear across the draw, so the first and last
 * pixel centres bound every one between them. */
#define S2D_EPS   (1.0f / 64.0f)
#define S2D_BELOW (1.0f / 65536.0f)
#define S2D_ABOVE (1.0f / 32.0f)

static int on_centre(float u) {
    const float t = u - 0.5f, d = t - floorf(t + 0.5f);   /* signed offset from the nearest centre */
    return d >= -S2D_BELOW && d <= S2D_ABOVE;
}

int nk_smart2d_sprite(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1) {
    const float w = fabsf(x1 - x0), h = fabsf(y1 - y0);
    if (!(w >= 1.0f && h >= 1.0f)) return 0;
    /* one texel per pixel, either direction, over the whole span ... */
    if (fabsf(fabsf(u1 - u0) - w) > S2D_EPS || fabsf(fabsf(v1 - v0) - h) > S2D_EPS) return 0;
    /* ... and the first and last pixel centres (half a pixel in from each edge) on a texel centre */
    const float hu = (u1 - u0) * (0.5f / w), hv = (v1 - v0) * (0.5f / h);
    return on_centre(u0 + hu) && on_centre(u1 - hu) && on_centre(v0 + hv) && on_centre(v1 - hv);
}

int nk_smart2d_triangle(const float x[3], const float y[3], const float u[3], const float v[3],
                        const float rw[3]) {
    /* The same 1/w at all three vertices, bit for bit. The shader divides the interpolated u * rw
     * by the interpolated rw at each pixel, so unequal values make the map projective: it bows
     * between the vertices, where the checks below do not look (a 7.2e-7 difference over a
     * 480-texel span moved 989 of 3,840 pixels off a texel). */
    for (int i = 0; i < 3; i++)
        if (!(rw[i] != 0.0f) || rw[i] != rw[0]) return 0;
    float tu[3], tv[3];
    for (int i = 0; i < 3; i++) { tu[i] = u[i] / rw[i]; tv[i] = v[i] / rw[i]; }
    const float dx1 = x[1] - x[0], dx2 = x[2] - x[0];
    const float dy1 = y[1] - y[0], dy2 = y[2] - y[0];
    const float det = dx1 * dy2 - dx2 * dy1;
    if (fabsf(det) < 0.5f) return 0;               /* degenerate or under a pixel */
    const float du1 = tu[1] - tu[0], du2 = tu[2] - tu[0];
    const float dv1 = tv[1] - tv[0], dv2 = tv[2] - tv[0];
    const float dudx = (du1 * dy2 - du2 * dy1) / det, dudy = (dx1 * du2 - dx2 * du1) / det;
    const float dvdx = (dv1 * dy2 - dv2 * dy1) / det, dvdy = (dx1 * dv2 - dx2 * dv1) / det;
    /* The drift from a +/-1 map, summed over the bounding box, as for a sprite. */
    float xmin = x[0], xmax = x[0], ymin = y[0], ymax = y[0];
    for (int i = 1; i < 3; i++) {
        xmin = fminf(xmin, x[i]); xmax = fmaxf(xmax, x[i]);
        ymin = fminf(ymin, y[i]); ymax = fmaxf(ymax, y[i]);
    }
    const float bw = xmax - xmin, bh = ymax - ymin;
    if (fabsf(fabsf(dudx) - 1.0f) * bw + fabsf(dudy) * bh > S2D_EPS ||
        fabsf(dvdx) * bw + fabsf(fabsf(dvdy) - 1.0f) * bh > S2D_EPS)
        return 0;
    /* The pixel centres the box can hold span [cx0, cx1] x [cy0, cy1]; u and v are linear, so
     * their values at those four corners bound every centre the triangle covers. */
    const float cx0 = ceilf(xmin - 0.5f) + 0.5f, cx1 = floorf(xmax - 0.5f) + 0.5f;
    const float cy0 = ceilf(ymin - 0.5f) + 0.5f, cy1 = floorf(ymax - 0.5f) + 0.5f;
    if (cx1 < cx0 || cy1 < cy0) return 0;          /* covers no pixel centre */
    const float cx[2] = { cx0, cx1 }, cy[2] = { cy0, cy1 };
    for (int i = 0; i < 2; i++)
        for (int j = 0; j < 2; j++) {
            const float ex = cx[i] - x[0], ey = cy[j] - y[0];
            if (!on_centre(tu[0] + dudx * ex + dudy * ey) || !on_centre(tv[0] + dvdx * ex + dvdy * ey)) return 0;
        }
    return 1;
}

/* ---- soft shadows ------------------------------------------------------------------------ */

#define SOFT_AXIS_MAX (NK_TEX_SOFT_MAX_DIM * NK_TEX_SOFT_FACTOR_MAX)

/* The bilinear taps of one axis (tex_scale.h): output texel i reads texels a[i] and b[i], b with
 * weight wb[i] and a with 2 * factor - wb[i], both clamped to 0..n-1. */
static void soft_axis(uint32_t n, uint32_t factor, uint16_t *a, uint16_t *b, uint16_t *wb) {
    const int32_t d = 2 * (int32_t)factor;
    for (uint32_t i = 0; i < n * factor; i++) {
        const int32_t t = 2 * (int32_t)i + 1 - (int32_t)factor;   /* the coordinate times 2 * factor */
        const int32_t lo = t >= 0 ? t / d : -((-t + d - 1) / d);    /* floor */
        int32_t x0 = lo, x1 = lo + 1;
        if (x0 < 0) x0 = 0;
        if (x1 < 0) x1 = 0;
        if (x0 > (int32_t)n - 1) x0 = (int32_t)n - 1;
        if (x1 > (int32_t)n - 1) x1 = (int32_t)n - 1;
        a[i] = (uint16_t)x0;
        b[i] = (uint16_t)x1;
        wb[i] = (uint16_t)(t - lo * d);
    }
}

static inline uint32_t soft_clamp(int32_t v, uint32_t n) {
    return v < 0 ? 0u : (v >= (int32_t)n ? n - 1u : (uint32_t)v);
}

int nk_tex_soften_alpha_edge(const uint32_t *src, uint32_t w, uint32_t h, uint32_t factor,
                             uint32_t edge_texels, uint32_t *dst) {
    if (!src || !dst || w < 1u || h < 1u || w > NK_TEX_SOFT_MAX_DIM || h > NK_TEX_SOFT_MAX_DIM ||
        factor < NK_TEX_SOFT_FACTOR_MIN || factor > NK_TEX_SOFT_FACTOR_MAX ||
        edge_texels < NK_TEX_SOFT_EDGE_MIN || edge_texels > NK_TEX_SOFT_EDGE_MAX)
        return 0;
    const uint32_t ow = w * factor, oh = h * factor, d = 2u * factor, dd = d * d;
    const int32_t r = (int32_t)(edge_texels * factor);
    const uint32_t k = 2u * (uint32_t)r + 1u;
    /* The largest sum is 255 * dd * k * k (255 * 64 * 33 * 33 at factor 4, edge 4), under 2^25. */
    uint16_t ax[SOFT_AXIS_MAX], bx[SOFT_AXIS_MAX], wx[SOFT_AXIS_MAX];
    uint16_t ay[SOFT_AXIS_MAX], by[SOFT_AXIS_MAX], wy[SOFT_AXIS_MAX];
    uint32_t *up = (uint32_t *)malloc(sizeof(uint32_t) * (size_t)ow * oh);
    uint32_t *hs = (uint32_t *)malloc(sizeof(uint32_t) * (size_t)ow * oh);
    uint32_t *rgb = (uint32_t *)malloc(sizeof(uint32_t) * (size_t)ow * oh);
    if (!up || !hs || !rgb) { free(up); free(hs); free(rgb); return 0; }
    soft_axis(w, factor, ax, bx, wx);
    soft_axis(h, factor, ay, by, wy);
    /* Bilinear: colour rounded to 8 bits, alpha kept times dd in `up`. */
    for (uint32_t y = 0; y < oh; y++) {
        const uint32_t *ra = src + (size_t)ay[y] * w, *rb = src + (size_t)by[y] * w;
        const uint32_t vb = wy[y], va = d - vb;
        for (uint32_t x = 0; x < ow; x++) {
            const uint32_t ub = wx[x], ua = d - ub;
            const uint32_t p00 = ra[ax[x]], p01 = ra[bx[x]], p10 = rb[ax[x]], p11 = rb[bx[x]];
            uint32_t out = 0;
            for (uint32_t c = 0; c < 4u; c++) {
                const uint32_t sh = 8u * c;
                const uint32_t v = va * (ua * ((p00 >> sh) & 0xFFu) + ub * ((p01 >> sh) & 0xFFu)) +
                                   vb * (ua * ((p10 >> sh) & 0xFFu) + ub * ((p11 >> sh) & 0xFFu));
                if (c < 3u) out |= ((v + dd / 2u) / dd) << sh;
                else up[(size_t)y * ow + x] = v;
            }
            rgb[(size_t)y * ow + x] = out;
        }
    }
    /* The box blur of the alpha: rows, then columns, each window clamped to the image. Each window
     * is a running sum: the next one drops its first texel and adds the one past its end (both
     * clamped), so a pass costs O(pixels) whatever the radius, with the same integer sums. */
    for (uint32_t y = 0; y < oh; y++) {
        const uint32_t *row = up + (size_t)y * ow;
        uint32_t sum = 0;
        for (int32_t i = -r; i <= r; i++) sum += row[soft_clamp(i, ow)];
        for (uint32_t x = 0; x < ow; x++) {
            hs[(size_t)y * ow + x] = sum;
            sum += row[soft_clamp((int32_t)x + r + 1, ow)] - row[soft_clamp((int32_t)x - r, ow)];
        }
    }
    const uint32_t den = dd * k * k;
    uint32_t col[SOFT_AXIS_MAX];
    for (uint32_t x = 0; x < ow; x++) {
        col[x] = 0;
        for (int32_t i = -r; i <= r; i++) col[x] += hs[(size_t)soft_clamp(i, oh) * ow + x];
    }
    for (uint32_t y = 0; y < oh; y++) {
        const uint32_t *drop = hs + (size_t)soft_clamp((int32_t)y - r, oh) * ow;
        const uint32_t *add = hs + (size_t)soft_clamp((int32_t)y + r + 1, oh) * ow;
        for (uint32_t x = 0; x < ow; x++) {
            dst[(size_t)y * ow + x] = rgb[(size_t)y * ow + x] | (((col[x] + den / 2u) / den) << 24);
            col[x] += add[x] - drop[x];
        }
    }
    free(up);
    free(hs);
    free(rgb);
    return 1;
}

int nk_tex_soft_shadow_digest(const uint8_t key[32], const uint32_t *rgba, uint32_t w, uint32_t h,
                              uint8_t digest[32]) {
    static const char k_domain[] = "soft shadow texture v1";   /* with its zero byte: 23 bytes */
    uint8_t head[4], texels[NK_TEX_SOFT_MAX_DIM * NK_TEX_SOFT_MAX_DIM * 4];
    if (!key || !rgba || !digest || w < 1u || h < 1u || w > NK_TEX_SOFT_MAX_DIM || h > NK_TEX_SOFT_MAX_DIM)
        return 0;
    head[0] = (uint8_t)w; head[1] = (uint8_t)(w >> 8);
    head[2] = (uint8_t)h; head[3] = (uint8_t)(h >> 8);
    const size_t n = (size_t)w * h;   /* at most 64 x 64: widened before any product */
    for (size_t i = 0; i < n; i++) {
        texels[i * 4u] = (uint8_t)rgba[i];
        texels[i * 4u + 1u] = (uint8_t)(rgba[i] >> 8);
        texels[i * 4u + 2u] = (uint8_t)(rgba[i] >> 16);
        texels[i * 4u + 3u] = (uint8_t)(rgba[i] >> 24);
    }
    const uint8_t *parts[3] = { (const uint8_t *)k_domain, head, texels };
    const size_t lens[3] = { sizeof(k_domain), sizeof(head), n * 4u };
    sr_vfpu_hmac_sha256(key, 32u, parts, lens, 3u, digest);
    return 1;
}

size_t nk_tex_soft_candidate_line(char *out, size_t cap, uint32_t w, uint32_t h, const uint8_t digest[32]) {
    static const char k_hex[] = "0123456789abcdef";
    char hex[65];
    if (!out || !digest) return 0;
    for (size_t i = 0; i < 32u; i++) {
        hex[2u * i] = k_hex[digest[i] >> 4];
        hex[2u * i + 1u] = k_hex[digest[i] & 15u];
    }
    hex[64] = '\0';
    const int n = snprintf(out, cap, "SOFT_SHADOW: candidate %ux%u digest=%s", (unsigned)w, (unsigned)h, hex);
    if (n < 0 || (size_t)n >= cap) {
        if (cap) out[0] = '\0';
        return 0;
    }
    return (size_t)n;
}

int nk_tex_soft_candidate_first(NkTexSoftCandidates *seen, const uint8_t digest[32]) {
    if (!seen || !digest) return 0;
    for (uint32_t i = 0; i < seen->count; i++)
        if (memcmp(seen->digest[i], digest, 32) == 0) return 0;
    if (seen->count >= NK_TEX_SOFT_CANDIDATES_MAX) return -1;
    memcpy(seen->digest[seen->count++], digest, 32);
    return 1;
}
