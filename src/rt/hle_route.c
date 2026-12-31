// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors
// Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
// Modified by Nakagawa Recomp contributors, 2026-08-11.
// See NOTICE.md for upstream lineage and modification provenance.
// Derived from PPSSPP (https://github.com/hrydgard/ppsspp), GPL-2.0-or-later
// Copyright (c) 2012- PPSSPP Project and contributors

/* Acceptance routes and route observation (#64), and present-truthful frame capture (#57).
 * Extracted from hle.c on 2026-10-31 (#307). */

#include "hle_internal.h"
#include "state_direct.h" /* direct save states: input and GE callbacks (#2146) */
#if defined(__3DS__) && defined(SR_LITE_COMPACT_MEMORY)
#include "../platform/n3ds/lite_log.h"
#endif
#include "../core/nk_shared_helpers.h"
#include <float.h>
#include "ge_scene.h"
#include "nid_names.h"   /* sr_nid_name(): names unknown NIDs in the trap below */
#include "replay_checkpoint.h" /* sr_replay_pad_skip, sr_replay_pad_sample */
#include "ace.h"         /* g_ace_on, ace_stick_sample: Ace's stick dead-zone remap */

#define ROUTE_MAX_CP     32
#define ROUTE_MAX_ALT    4
#define ROUTE_MIN_ACTIVE_BYTES 12
/* A route program is refused at load, with its line, once it has more steps than this, never cut
 * short. 256 held a hand-written menu route but not a walked level: a level route repeats short
 * move-and-jump blocks, and the first LittleBigPlanet level ran past 256 before its first
 * obstacle. A recorded session uses the table form (ROUTE_MAX_LEGACY). */
#define ROUTE_MAX_STEPS  4096
/* A bare pad script is one line per press, so a timed sweep script runs to hundreds of lines
 * (the v0.0.1 sweep's has 453); past this many the file is refused, never cut short. */
#define ROUTE_MAX_LEGACY 4096
#define ROUTE_NAME_MAX   32
#define ROUTE_FAIL_EXIT  86

enum { ROUTE_OP_WAIT = 1, ROUTE_OP_EXPECT, ROUTE_OP_PRESS, ROUTE_OP_DELAY, ROUTE_OP_UNTIL,
       ROUTE_OP_WHILE, ROUTE_OP_NID, ROUTE_OP_UNTIL_NID, ROUTE_OP_END };
enum { ROUTE_OFF = 0, ROUTE_LEGACY, ROUTE_RUNNING, ROUTE_DONE, ROUTE_FAILED };

/* One named screen. Parts of a screen legitimately vary between otherwise identical
 * replays -- HST redraws its menus over a club backdrop that is not the same every run --
 * so a whole-frame comparison rejects the right screen. Recording the same screen twice
 * under different variable content solves this without a hand-authored region mask: bytes
 * that disagree between the alternates carry the variation, not the identity, and are
 * dropped from the comparison. Measured on the two menu backdrops seen here that leaves
 * about half the frame informative, and the Main Menu still sits ~8x closer to itself than
 * to the submenu it was being confused with. A checkpoint recorded once compares whole. */
typedef struct {
    char    name[ROUTE_NAME_MAX];
    int     tol;
    int     nsig;
    int     nactive;
    uint8_t sig[ROUTE_MAX_ALT][ROUTE_SIG_MAX];
    uint8_t active[ROUTE_SIG_MAX];   /* 1 = this byte takes part in the comparison */
} RouteCheckpoint;

typedef struct {
    int      op;
    char     name[ROUTE_NAME_MAX];   /* WAIT / EXPECT / PRESS_UNTIL */
    uint32_t a, b, c, d;             /* PRESS: mask,width   DELAY/WAIT: vblanks
                                      * PRESS_UNTIL: mask,width,period,timeout */
    int      line;                   /* source line, for diagnostics */
    int      reads;                  /* the widths above count guest reads, not vblanks
                                      * (WIDTHS READS, or a READS line); the timeouts never do */
    uint32_t nid;                    /* PRESS_UNTIL_NID: the import whose call completes the step */
    uint32_t stick;                  /* STICK <lx> <ly>: the left stick its presses hold
                                      * (SR_INPUT_STICK); 0 leaves the stick centred */
} RouteStep;

static RouteCheckpoint s_route_cp[ROUTE_MAX_CP];
static int      s_route_ncp;
static RouteStep s_route_prog[ROUTE_MAX_STEPS];
static int      s_route_nsteps;
static int      s_route_pc;
static uint32_t s_route_step_start;
static int      s_route_step_started;
static int      s_route_state = ROUTE_OFF;
static int      s_route_tol = 12;
static int      s_route_sample_every = 20;
static uint32_t s_route_keys;
/* A step held the stick while the guest sampled in digital mode, which reads it centred; said
 * once per route so a route that moves nothing names why. */
static int      s_route_stick_digital_noted;
/* Elapsed-cadence bookkeeping for the route observer (#109): the delivered
 * VCOUNT of the last due sampling attempt and whether one has happened since
 * the route (re)started. Reset by sr_route_reset and sr_route_load so a fresh
 * route always gets its first pending observation immediately. */
static uint32_t s_route_last_attempt;
static int      s_route_have_attempt;
static struct { uint32_t f, mask, w, stick; } s_route_legacy[ROUTE_MAX_LEGACY];
static int      s_route_nlegacy;
static int      s_route_loaded;
/* WIDTHS VBLANKS|READS: the unit the widths of a route program's PRESS, DELAY, PRESS_UNTIL and
 * PRESS_WHILE steps count in when the step does not say otherwise. Vblanks until a file says
 * WIDTHS READS, so a route written before the keyword existed is exactly the route it was. */
static int      s_route_widths_reads;
static int      s_route_widths_set;
static uint32_t       s_input_budget = SR_INPUT_DEFAULT_READ_BUDGET;
/* The legacy table as the segment list that reproduces it (2 * rows + 1 always suffices). */
static SrInputSegment s_route_legacy_seg[ROUTE_MAX_LEGACY * 2 + 1];
static int            s_route_legacy_nseg;
static int            s_route_legacy_pos;
static int            s_route_legacy_reported;   /* the "delivered" line has been printed */
/* The auto-START pulse's schedule (see auto_pulse_keys): the configuration it was armed
 * with and the nominal VCOUNT of its next press. */
static struct {
    int      armed;
    uint32_t mask, period, width, start;
    uint32_t next;
} s_pulse;
static void auto_pulse_disarm(void) { s_pulse.armed = 0; }

/* SR_PADSCRIPT_READ_BUDGET=<vblanks>: how long a scripted press may wait for the guest to
 * read it before the run fails. Unset or empty keeps the default; anything that is not a
 * whole vblank count >= 1 is refused rather than read as some other budget. */
static int input_read_budget_from_env(uint32_t *out) {
    const char *e = getenv("SR_PADSCRIPT_READ_BUDGET");
    *out = SR_INPUT_DEFAULT_READ_BUDGET;
    if (!e || !e[0]) return 0;
    char *end = NULL;
    unsigned long v = strtoul(e, &end, 10);
    if (!end || *end || e[0] == '-' || v < 1ul || v > UINT32_MAX) return -1;
    *out = (uint32_t)v;
    return 0;
}

/* WAIT_NID: gate a step on a guest-visible EVENT rather than on what a screen looks like.
 *
 * A screen signature has to be recorded from a run that is already on that screen, and until
 * a route can reach a screen it cannot record one: the step before any checkpoint is the one
 * that needs a screen nobody has a signature for. What the guest does, on the other hand, is
 * observable from the first boot -- a module load, a savedata status poll, a display mode
 * change -- and it is the same for every title, so a route file can name it and the runtime
 * stays title-neutral.
 *
 * sr_syscall() is the single point every guest import passes through, so the observation is
 * one compare there. Set while the running step is a WAIT_NID or a PRESS_UNTIL_NID, so a build
 * with no route pays one predictable branch per import. */
static unsigned long s_route_nid_pos;      /* total dispatches observed, ever */
int      s_route_watch_nid;         /* a running step waits for an import */
static unsigned long s_route_nid_start;    /* dispatch count when that step began */

/* The import a running WAIT_NID or PRESS_UNTIL_NID step waits for, and whether the guest has called
 * it since that step was armed. A flag of its own, set at the call, so it does not matter how many
 * imports the guest makes before the next route tick: Hot Shots Tennis makes about 62 per VBLANK,
 * and a look back over the last 64 at each tick missed some of the calls it waited for.
 * route_note_nid sets it; that runs only while the NID watch is on, and both steps turn the watch
 * on when they arm. Guest threads are coroutines on the scheduler's host thread (sr_coro.h), so the
 * import hook and the route tick never run at once and the flag needs no lock. */
static int      s_route_await_armed;       /* a running step is waiting */
static uint32_t s_route_await_nid;         /* the import it waits for */
static int      s_route_await_seen;        /* that import was called since the step was armed */

/* The one place the flag is set, so the dispatcher's gate and the selftest's feed are the same
 * code. */
void route_note_nid(uint32_t nid) {
    s_route_nid_pos++;
    if (s_route_await_armed && nid == s_route_await_nid) s_route_await_seen = 1;
}

static void route_nid_watch(int on) {
    s_route_watch_nid = on;
    s_route_nid_start = s_route_nid_pos;
}

/* Arm the flag for the WAIT_NID or PRESS_UNTIL_NID step that is starting (`on` set, `nid` its
 * import), or clear it when a step begins or ends without one. Arming resets the flag, so a call
 * made before the step began, or during an earlier step, never counts. */
static void route_await_nid_arm(int on, uint32_t nid) {
    s_route_await_armed = on;
    s_route_await_nid = nid;
    s_route_await_seen = 0;
}

/* The SR_AUDIOSTAT statistics that both _Exit paths print before they finalise the SR_AUDIODUMP
 * file: the ATRAC and SAS counters, the buffer identities, then the host backend line. The
 * SR_EXIT_AT_VBLANK exit and route_fail share this block, so a failed route reports the same audio
 * statistics a clean vblank-budget exit reports (#827). Nothing prints without SR_AUDIOSTAT. */
void hle_exit_audio_stats(void) {
    if (!audio_stat_on()) return;
    fprintf(stderr,
            "AUDIOSTAT_ATRAC: frames=%lu nonzero=%lu peak=%d\n",
            g_atrac_frames, g_atrac_frames_nonzero, g_atrac_peak);
    fprintf(stderr,
            "AUDIOSTAT_SAS: calls=%lu withmix=%lu pre_nonzero=%lu post_nonzero=%lu erased=%lu pre_peak=%d post_peak=%d no_voice=%lu no_voice_overwrite=%lu\n",
            g_sas_calls, g_sas_calls_add, g_sas_pre_nonzero,
            g_sas_post_nonzero, g_sas_erased, g_sas_pre_peak, g_sas_post_peak,
            g_sas_no_voice, g_sas_no_voice_overwrite);
    fprintf(stderr, "AUDIOSTAT_BUF: atrac_out n=%d", g_atrac_out_nbufs);
    for (int i = 0; i < g_atrac_out_nbufs; i++)
        fprintf(stderr, " 0x%08x", g_atrac_out_bufs[i]);
    fprintf(stderr, "\nAUDIOSTAT_BUF: sas_out n=%d", g_sas_nbufs);
    for (int i = 0; i < g_sas_nbufs; i++)
        fprintf(stderr, " 0x%08x", g_sas_bufs[i]);
    fprintf(stderr, "\n");
    for (uint32_t c = 0; c < 9u; c++) {
        if (!g_audio_nbufs[c]) continue;
        fprintf(stderr, "AUDIOSTAT_BUF: ch=%u n=%d", c, g_audio_nbufs[c]);
        for (int i = 0; i < g_audio_nbufs[c]; i++)
            fprintf(stderr, " 0x%08x", g_audio_bufs[c][i]);
        fprintf(stderr, "\n");
    }
#ifndef SR_HLE_THREAD_SELFTEST
    /* audio.c is not linked into the executable HLE harness. */
    sr_audio_dump_stats();
#endif
}

/* _Exit skips atexit, so a hard exit closes the SR_AUDIODUMP file itself, which finalises
 * its WAV header. The SR_EXIT_AT_VBLANK exit and route_fail both call this outside any
 * SR_AUDIOSTAT gate; a second close is a no-op. Only the public audio backend exports it. */
void hle_exit_close_audio_dump(void) {
#if !defined(SR_HLE_THREAD_SELFTEST) && defined(SR_PUBLIC_SAFE)
    sr_audio_dump_finish();
#endif
}

/* The one end of a run the runtime stops itself (audit 2026-11-17, F-1ee85ec7). _Exit skips
 * atexit, so every finalizer an atexit hook would run is run here, in the order the
 * SR_EXIT_AT_VBLANK exit established, and every stop that ends the process calls this instead of
 * repeating the list: the SR_TRACE tail lands first (the evidence closest to the stop), the audio
 * statistics print and the SR_AUDIODUMP header is finalised, the texture dump's files land, the
 * recording is finished with this exit status, the PSMF A/V and scene reports print, the
 * presenter is released (it writes the SR_PERF summary first, so the shutdown after it is a
 * no-op), the profile and verifier reports print, the SR_SAMPLE_OUT tail lands, and Ace Mode
 * writes its report. The scheduler's thread leaves its MMCSS task right after the trace, so the
 * finalizers do not run in it (#4275). Each step is idempotent and a no-op when its feature is
 * off. A stop keeps its own leading lines (its message, the flight-recorder event) before the call.
 * label is one token ([a-z0-9_]+): it is the reason= value of the space-separated key=value
 * PSMF_AV_PRESENT_FINAL and MPEG_PICTURES lines. reason is the sentence the recording's
 * run_end="..." field quotes. */
void (*sr_run_end_note)(void);
_Noreturn void sr_run_end(int status, const char *label, const char *reason) {
    ge_thread_gate(GE_THREAD_WAIT_END);
    if (sr_run_end_note) sr_run_end_note();   /* what an exit handler would have said */
    sr_cosim_finish();
#if defined(__3DS__) && defined(SR_LITE_COMPACT_MEMORY)
    nk_lite_exit_reason(label, status != 0);
#endif
    sr_trace_close();
    sched_host_thread_end();
    hle_exit_audio_stats();
    hle_exit_close_audio_dump();
    sr_texdump_exit_finish();   /* the texture dump's files land and its exit line prints */
    sr_savedata_install_cancel();
    (void)sr_videorec_finish_status(reason, status);
    sr_dump_calls();
    fflush(stderr);
    fflush(stdout);
    psmf_av_final(label);
    ge_scene_dump_finish();
    sr_compat_report();
    gui_shutdown();
    sr_perf_shutdown();
    sr_profile_dump_final();
    SR_VERIFY_REPORT_NOW();
    hle_state_sample_close();   /* _Exit flushes no stdio stream: land the SR_SAMPLE_OUT tail */
    ace_finish();               /* Ace Mode's exit stamp and report (an atexit hook otherwise) */
    fflush(stderr); fflush(stdout);
    _Exit(status);
}

/* A route that cannot be trusted must not be allowed to look like one that can. Every
 * failure path lands here: it names the step, the vblank and what was actually on screen,
 * then terminates with a distinct status so the manager's verdict cannot record the run
 * as complete. Tests set SR_ROUTE_NO_EXIT to inspect the terminal state instead. */
static void route_fail(const char *fmt, ...) {
    va_list ap;
    s_route_state = ROUTE_FAILED;
    route_nid_watch(0);
    route_await_nid_arm(0, 0u);
    fputs("ROUTE_FAIL: ", stderr);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    fflush(stderr);
    if (!getenv("SR_ROUTE_NO_EXIT")) {
        sr_flight_fatal(SR_FLIGHT_KIND_FATAL_HOST, 0u, 0u, ROUTE_FAIL_EXIT);
        sr_run_end(ROUTE_FAIL_EXIT, "route_fail", "a route check failed");
    }
}

static int route_hex_nib(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* The pad bits a route can name, in the order they are listed in the layout the guest
 * reads (NK_PSP_BTN_*_BIT, shared with both host front-ends). A route that presses the
 * wrong bit does not fail: the game receives a button the screen ignores and the run
 * looks exactly like a frozen game, which is the most expensive way to learn that a
 * mask was one bit out. Naming the button removes the counting, and an unknown name is
 * refused rather than read as a mask that happens to parse. */
static const struct { const char *name; uint32_t bit; } s_route_btn[] = {
    { "SELECT",   NK_PSP_BTN_SELECT_BIT   },
    { "START",    NK_PSP_BTN_START_BIT    },
    { "UP",       NK_PSP_BTN_UP_BIT       },
    { "RIGHT",    NK_PSP_BTN_RIGHT_BIT    },
    { "DOWN",     NK_PSP_BTN_DOWN_BIT     },
    { "LEFT",     NK_PSP_BTN_LEFT_BIT     },
    { "L",        NK_PSP_BTN_LTRIGGER_BIT },
    { "R",        NK_PSP_BTN_RTRIGGER_BIT },
    { "TRIANGLE", NK_PSP_BTN_TRIANGLE_BIT },
    { "CIRCLE",   NK_PSP_BTN_CIRCLE_BIT   },
    { "CROSS",    NK_PSP_BTN_CROSS_BIT    },
    { "SQUARE",   NK_PSP_BTN_SQUARE_BIT   },
    { "HOME",     NK_PSP_BTN_HOME_BIT     },
    { "HOLD",     NK_PSP_BTN_HOLD_BIT     },
};
#define ROUTE_NBTN ((int)(sizeof s_route_btn / sizeof s_route_btn[0]))

static int route_casecmp(const char *a, const char *b) {
    for (;; a++, b++) {
        int ca = (unsigned char)*a, cb = (unsigned char)*b;
        if (ca >= 'a' && ca <= 'z') ca -= 32;
        if (cb >= 'a' && cb <= 'z') cb -= 32;
        if (ca != cb || ca == 0) return ca - cb;
    }
}

/* A press mask is either a hex literal (as every route written before this existed, with
 * or without the 0x prefix the legacy table accepts) or one or more button names joined by
 * '+'. A token is read as hex only when every one of its characters is a hex digit, because
 * several names begin with one (CROSS, CIRCLE) and a prefix test would swallow them whole.
 * The hex form is bounded: at most 8 digits and at least one, because `strtoul` reports
 * neither a value too wide for the mask nor a bare "0x", and both would arrive as a
 * different mask than the route asked for.
 * Returns 0 on success, -1 for anything else, so an unreadable token -- an unknown button
 * included -- fails the route at load instead of pressing nothing for the rest of the run.
 * "The press never arrived" is indistinguishable from a hang from outside
 * (docs/DEBUGGING.md, "A press that arrives and is ignored"). */
static int route_parse_mask(const char *tok, uint32_t *out) {
    if (!tok || !tok[0]) return -1;
    const char *digits = (tok[0] == '0' && (tok[1] == 'x' || tok[1] == 'X')) ? tok + 2 : tok;
    int all_hex = digits[0] != 0;
    for (const char *p = digits; *p; p++)
        if (route_hex_nib((unsigned char)*p) < 0) { all_hex = 0; break; }
    if (all_hex) {
        int n = 0;
        uint32_t v = 0;
        for (const char *p = digits; *p; p++, n++) {
            if (n >= 8) return -1;              /* wider than the mask: refuse, do not truncate */
            v = (v << 4) | (uint32_t)route_hex_nib((unsigned char)*p);
        }
        if (n == 0) return -1;                  /* a bare "0x" names no button */
        *out = v;
        return 0;
    }
    uint32_t mask = 0;
    const char *p = tok;
    for (;;) {
        char name[16];
        int n = 0;
        while (p[n] && p[n] != '+' && n < (int)sizeof name - 1) { name[n] = p[n]; n++; }
        name[n] = 0;
        if (n == 0 || (size_t)n >= sizeof name) return -1;
        int found = -1;
        for (int i = 0; i < ROUTE_NBTN; i++)
            if (route_casecmp(name, s_route_btn[i].name) == 0) { found = i; break; }
        if (found < 0) return -1;
        mask |= s_route_btn[found].bit;
        if (p[n] == 0) break;
        p += n + 1;                     /* skip the '+' */
    }
    *out = mask;
    return 0;
}

/* An import named as the runtime names it, or as raw hex. The hex form exists so a route
 * never depends on a name being in the table: the NID is the guest-visible fact, the name is
 * a convenience. */
static int route_nid_from_token(const char *tok, uint32_t *out) {
    if (tok[0] == '0' && (tok[1] == 'x' || tok[1] == 'X')) return route_parse_mask(tok, out);
    for (size_t i = 0; i < sr_nid_table_count; i++)
        if (strcmp(sr_nid_table[i].name, tok) == 0) { *out = sr_nid_table[i].nid; return 0; }
    return -1;
}

/* What a mask presses, in words. Printed once per press step at load so any run's own
 * log says which buttons the route asked for: "the route pressed START and the screen
 * ignored it" is a one-line diagnosis, while the same fact spread across a hex mask is
 * a puzzle. */
static void route_describe_mask(uint32_t mask, char *out, size_t n) {
    size_t used = 0;
    out[0] = 0;
    for (int i = 0; i < ROUTE_NBTN; i++) {
        if (!(mask & s_route_btn[i].bit)) continue;
        int w = snprintf(out + used, n - used, "%s%s", used ? "+" : "", s_route_btn[i].name);
        if (w < 0 || (size_t)w >= n - used) return;
        used += (size_t)w;
    }
    if (used == 0 && n > 8) snprintf(out, n, "0x%04x", mask);
}

/* What a press holds, in words: its buttons, then the left stick when it holds one, so an
 * unread stick-only press names the position the guest never saw. */
static void route_describe_press(uint32_t mask, uint32_t stick, char *out, size_t n) {
    char buttons[64];
    route_describe_mask(mask, buttons, sizeof buttons);
    if (!stick) { snprintf(out, n, "%s", buttons); return; }
    if (mask) snprintf(out, n, "%s with the left stick at %u,%u", buttons,
                       (stick >> 8) & 0xffu, stick & 0xffu);
    else snprintf(out, n, "the left stick at %u,%u", (stick >> 8) & 0xffu, stick & 0xffu);
}

/* One stick axis: decimal 0-255 and nothing else (128 is centred). */
static int route_parse_axis(const char *t, uint32_t *out) {
    char *end = NULL;
    unsigned long v = t && t[0] >= '0' && t[0] <= '9' ? strtoul(t, &end, 10) : 256ul;
    if (!end || *end || v > 255ul) return -1;
    *out = (uint32_t)v;
    return 0;
}

/* A route count: plain decimal digits in [lo, hi] and nothing after them. strtoul and atol
 * alone read '12x' as 12, 'abc' as 0 and '-1' as UINT32_MAX, so a typo ran a different
 * schedule than the file says; every count a route line carries is read here instead. */
static int route_parse_u32(const char *t, uint32_t lo, uint32_t hi, uint32_t *out) {
    char *end = NULL;
    if (!t || t[0] < '0' || t[0] > '9') return -1;
    unsigned long long v = strtoull(t, &end, 10);
    if (!end || *end || v < lo || v > hi) return -1;
    *out = (uint32_t)v;
    return 0;
}

/* route_parse_u32 over the whole uint32_t range, naming the field and the token it refuses;
 * the caller keeps its own range check and message. */
static int route_count(const char *t, uint32_t *out, const char *path, int lineno, const char *field) {
    if (route_parse_u32(t, 0u, UINT32_MAX, out) == 0) return 0;
    fprintf(stderr, "ROUTE_PARSE: %s:%d: %s: '%s' is not a decimal count\n", path, lineno, field,
            t ? t : "");
    return -1;
}

/* The names a mask argument may use, for the refusal that has to teach the fix. */
static const char *route_button_names(void) {
    return "SELECT START UP RIGHT DOWN LEFT L R TRIANGLE CIRCLE CROSS SQUARE HOME HOLD, "
           "joinable with '+'";
}

/* Exactly `want` bytes of hex and nothing else: a truncated signature would silently
 * compare only its prefix and match screens it has never seen. */
static int route_parse_sig(const char *hex, uint8_t *out, int want) {
    int n = 0;
    while (hex[0] && hex[1] && n < want) {
        int hi = route_hex_nib((unsigned char)hex[0]);
        int lo = route_hex_nib((unsigned char)hex[1]);
        if (hi < 0 || lo < 0) return -1;
        out[n++] = (uint8_t)((hi << 4) | lo);
        hex += 2;
    }
    return (n == want && *hex == '\0') ? 0 : -1;
}

/* Mean absolute difference over the checkpoint's informative bytes, taking the closest
 * recorded alternate. */
static int route_distance(const RouteCheckpoint *cp, const uint8_t *sig) {
    int n = route_sig_bytes(), best = 255;
    if (cp->nactive <= 0) return 255;
    for (int k = 0; k < cp->nsig; k++) {
        long sum = 0;
        for (int i = 0; i < n; i++) {
            if (!cp->active[i]) continue;
            int d = (int)cp->sig[k][i] - (int)sig[i];
            sum += d < 0 ? -d : d;
        }
        int mean = (int)(sum / cp->nactive);
        if (mean < best) best = mean;
    }
    return best;
}

/* Closest defined checkpoint to what is on screen. A failure that can say "this looks
 * like SINGLE_PLAYER_MENU (d=3)" is a diagnosis; "not MAIN_MENU" is only a complaint. */
static int route_best_match(const uint8_t *sig, int *out_d) {
    int best = -1, best_d = 255;
    for (int i = 0; i < s_route_ncp; i++) {
        int d = route_distance(&s_route_cp[i], sig);
        if (d < best_d) { best_d = d; best = i; }
    }
    if (out_d) *out_d = best_d;
    return best;
}

/* What the run last actually saw. A failure diagnosed only from the vblank it fired on is
 * usually blank -- observations are periodic and a timeout rarely lands on one -- so the
 * last observation is kept and named instead. */
static char s_route_seen[96] = "no screen was observed at all";
static int  s_route_while_seen;   /* PRESS_WHILE has seen its screen at least once */

static const char *route_seen_desc(void) { return s_route_seen; }

static int route_find(const char *name) {
    for (int i = 0; i < s_route_ncp; i++)
        if (strcmp(s_route_cp[i].name, name) == 0) return i;
    return -1;
}

static int route_matches(const char *name, const uint8_t *sig, int *out_d) {
    int i = route_find(name);
    if (i < 0) { if (out_d) *out_d = 255; return 0; }
    int d = route_distance(&s_route_cp[i], sig);
    if (out_d) *out_d = d;
    return d <= s_route_cp[i].tol;
}

/* Decide which bytes of a checkpoint carry its identity. With one recorded signature that
 * is the whole frame; with several it is the bytes they agree on. */
static int route_finalize_checkpoints(const char *path) {
    int n = route_sig_bytes();
    for (int c = 0; c < s_route_ncp; c++) {
        RouteCheckpoint *cp = &s_route_cp[c];
        cp->nactive = 0;
        for (int i = 0; i < n; i++) {
            int lo = 255, hi = 0;
            for (int k = 0; k < cp->nsig; k++) {
                int v = cp->sig[k][i];
                if (v < lo) lo = v;
                if (v > hi) hi = v;
            }
            cp->active[i] = (uint8_t)(hi - lo <= cp->tol);
            cp->nactive += cp->active[i];
        }
        if (cp->nactive < ROUTE_MIN_ACTIVE_BYTES) {
            fprintf(stderr,
                    "ROUTE_PARSE: %s: checkpoint '%s' has only %d of %d bytes in common across "
                    "its %d recorded signatures; there is not enough left to identify a screen\n",
                    path, cp->name, cp->nactive, n, cp->nsig);
            return -1;
        }
        if (cp->nsig > 1)
            fprintf(stderr, "ROUTE: checkpoint %s uses %d of %d bytes (%d signatures, tol=%d)\n",
                    cp->name, cp->nactive, n, cp->nsig, cp->tol);
    }
    /* The real requirement is not how much of a frame survives masking -- a title screen is
     * mostly backdrop and legitimately keeps a fifth of it -- but that the checkpoints can
     * still be told apart. Two that match each other make every assertion between them
     * vacuous, and a route that cannot fail is worse than no route, so refuse it here rather
     * than let it report success. */
    for (int a = 0; a < s_route_ncp; a++)
        for (int b = 0; b < s_route_ncp; b++) {
            if (a == b) continue;
            for (int k = 0; k < s_route_cp[b].nsig; k++) {
                int d = route_distance(&s_route_cp[a], s_route_cp[b].sig[k]);
                if (d <= s_route_cp[a].tol) {
                    fprintf(stderr,
                            "ROUTE_PARSE: %s: checkpoint '%s' also matches a recording of '%s' "
                            "(d=%d, tol=%d); the route could not tell them apart\n",
                            path, s_route_cp[a].name, s_route_cp[b].name, d, s_route_cp[a].tol);
                    return -1;
                }
            }
        }
    return 0;
}

/* Route files are authored by hand beside the private run inputs, so every parse error is
 * reported with its line and refuses the route rather than running a partial program. */
static int route_parse_line(char *line, int lineno, const char *path) {
    char *tok = strtok(line, " \t\r\n");
    if (!tok || tok[0] == '#') return 0;

    if (tok[0] >= '0' && tok[0] <= '9') {
        if (s_route_nsteps > 0 || s_route_ncp > 0) {
            fprintf(stderr, "ROUTE_PARSE: %s:%d: bare frame line inside a route program\n", path, lineno);
            return -1;
        }
        if (s_route_nlegacy >= ROUTE_MAX_LEGACY) {
            fprintf(stderr, "ROUTE_PARSE: %s:%d: more than %d pad-script lines\n",
                    path, lineno, ROUTE_MAX_LEGACY);
            return -1;
        }
        char *m = strtok(NULL, " \t\r\n");
        char *w = strtok(NULL, " \t\r\n");
        if (!m || !w) {
            fprintf(stderr, "ROUTE_PARSE: %s:%d: expected '<frame> <hexmask> <width> [<lx> <ly>]'\n",
                    path, lineno);
            return -1;
        }
        /* An optional left stick after the width, as padscript_from_log records it: the row
         * holds the stick there for its width. A row without one leaves the stick centred, so
         * a three-column table reads exactly as before. Anything after the width that is not a
         * comment is read as the stick and refused if it is not one: a mistyped column must not
         * replay as a centred stick. */
        uint32_t row_stick = 0u;
        char *xs = strtok(NULL, " \t\r\n");
        if (xs && xs[0] != '#') {
            char *ys = strtok(NULL, " \t\r\n");
            char *rest = strtok(NULL, " \t\r\n");
            uint32_t lx = 0u, ly = 0u;
            if (route_parse_axis(xs, &lx) != 0 || route_parse_axis(ys, &ly) != 0 ||
                (rest && rest[0] != '#')) {
                fprintf(stderr, "ROUTE_PARSE: %s:%d: a pad-script row's stick is '<lx> <ly>' after the "
                                "width (decimal 0-255, 128 centred), then nothing but a comment\n",
                        path, lineno);
                return -1;
            }
            row_stick = SR_INPUT_STICK(lx, ly);
        }
        uint32_t lmask = 0;
        if (route_parse_mask(m, &lmask) != 0) {
            fprintf(stderr, "ROUTE_PARSE: %s:%d: '%s' is not a hex mask or a button name (%s)\n",
                    path, lineno, m, route_button_names());
            return -1;
        }
        uint32_t lf = 0u, lw = 0u;
        if (route_count(tok, &lf, path, lineno, "pad-script frame") != 0 ||
            route_count(w, &lw, path, lineno, "pad-script width") != 0)
            return -1;
        s_route_legacy[s_route_nlegacy].f    = lf;
        s_route_legacy[s_route_nlegacy].mask = lmask;
        s_route_legacy[s_route_nlegacy].w    = lw;
        s_route_legacy[s_route_nlegacy].stick = row_stick;
        s_route_nlegacy++;
        return 0;
    }

    if (s_route_nlegacy > 0) {
        fprintf(stderr, "ROUTE_PARSE: %s:%d: route program mixed with bare frame lines\n", path, lineno);
        return -1;
    }

    /* WIDTHS names the unit for the whole file, so it must come before any step it would apply
     * to, and only once: a second setting would silently change what the earlier steps meant. */
    if (strcmp(tok, "WIDTHS") == 0) {
        char *unit = strtok(NULL, " \t\r\n");
        if (!unit || (strcmp(unit, "VBLANKS") != 0 && strcmp(unit, "READS") != 0)) {
            fprintf(stderr, "ROUTE_PARSE: %s:%d: WIDTHS VBLANKS or WIDTHS READS\n", path, lineno);
            return -1;
        }
        if (s_route_widths_set) {
            fprintf(stderr, "ROUTE_PARSE: %s:%d: WIDTHS may be given once\n", path, lineno);
            return -1;
        }
        if (s_route_nsteps > 0) {
            fprintf(stderr, "ROUTE_PARSE: %s:%d: WIDTHS must precede every step\n", path, lineno);
            return -1;
        }
        s_route_widths_set = 1;
        s_route_widths_reads = unit[0] == 'R';
        return 0;
    }

    /* STICK <lx> <ly> comes first on a line and holds the left analog stick at that position
     * (0-255 on each axis, 128 centred) for as long as the step that follows presses: the press
     * itself, and each pressed half of a repeated press. Released stretches and every other
     * step leave the stick centred, as they leave the buttons released. Existing lines never
     * begin with the word, so they parse exactly as before. Only the steps that press take it:
     * anything else would hold nothing and ignore the stick silently. */
    uint32_t line_stick = 0u;
    if (strcmp(tok, "STICK") == 0) {
        char *xs = strtok(NULL, " \t\r\n"), *ys = strtok(NULL, " \t\r\n");
        unsigned long axis[2];
        const char *given[2] = { xs, ys };
        for (int i = 0; i < 2; i++) {
            const char *t = given[i];
            uint32_t v = 0u;
            if (route_parse_axis(t, &v) != 0) {
                fprintf(stderr, "ROUTE_PARSE: %s:%d: STICK <lx> <ly> <step>: '%s' is not a stick "
                                "position (decimal 0-255, 128 centred)\n",
                        path, lineno, t ? t : "");
                return -1;
            }
            axis[i] = v;
        }
        tok = strtok(NULL, " \t\r\n");
        if (!tok || tok[0] == '#') {
            fprintf(stderr, "ROUTE_PARSE: %s:%d: STICK <lx> <ly> must be followed by PRESS, PRESS_UNTIL, "
                            "PRESS_WHILE or PRESS_UNTIL_NID\n", path, lineno);
            return -1;
        }
        line_stick = SR_INPUT_STICK(axis[0], axis[1]);
    }

    /* READS and VBLANKS come first on a line (after a STICK) and state the unit of that one
     * step. Existing lines never begin with either word, so they parse exactly as before. Only
     * the four steps whose widths can differ accept one; anything else would ignore the unit
     * silently. */
    int line_reads = s_route_widths_reads;
    if (strcmp(tok, "READS") == 0 || strcmp(tok, "VBLANKS") == 0) {
        line_reads = tok[0] == 'R';
        tok = strtok(NULL, " \t\r\n");
        if (!tok || tok[0] == '#') {
            fprintf(stderr, "ROUTE_PARSE: %s:%d: READS and VBLANKS must be followed by PRESS, DELAY, "
                            "PRESS_UNTIL or PRESS_WHILE\n", path, lineno);
            return -1;
        }
        if (strcmp(tok, "PRESS") != 0 && strcmp(tok, "DELAY") != 0 &&
            strcmp(tok, "PRESS_UNTIL") != 0 && strcmp(tok, "PRESS_WHILE") != 0 &&
            strcmp(tok, "PRESS_UNTIL_NID") != 0) {
            fprintf(stderr, "ROUTE_PARSE: %s:%d: READS and VBLANKS apply to PRESS, DELAY, PRESS_UNTIL "
                            "and PRESS_WHILE, and PRESS_UNTIL_NID, not '%s'\n", path, lineno, tok);
            return -1;
        }
    }
    if (line_stick && strcmp(tok, "PRESS") != 0 && strcmp(tok, "PRESS_UNTIL") != 0 &&
        strcmp(tok, "PRESS_WHILE") != 0 && strcmp(tok, "PRESS_UNTIL_NID") != 0) {
        fprintf(stderr, "ROUTE_PARSE: %s:%d: STICK applies to PRESS, PRESS_UNTIL, PRESS_WHILE and "
                        "PRESS_UNTIL_NID, not '%s'\n", path, lineno, tok);
        return -1;
    }

    if (strcmp(tok, "SIGGRID") == 0) {
        char *c = strtok(NULL, " \t\r\n"), *r = strtok(NULL, " \t\r\n");
        if (!c || !r) { fprintf(stderr, "ROUTE_PARSE: %s:%d: SIGGRID <cols> <rows>\n", path, lineno); return -1; }
        /* Each axis is bounded before the product is formed, so no pair of values can wrap the
         * cols*rows check and size a grid larger than the signature buffers. */
        char *c_end = NULL, *r_end = NULL;
        long cols = strtol(c, &c_end, 10), rows = strtol(r, &r_end, 10);
        if (c_end == c || *c_end != '\0' || r_end == r || *r_end != '\0' ||
            cols < 1 || rows < 1 || cols > ROUTE_MAX_CELLS || rows > ROUTE_MAX_CELLS ||
            cols > ROUTE_MAX_CELLS / rows) {
            fprintf(stderr, "ROUTE_PARSE: %s:%d: SIGGRID %s %s out of range (cols*rows <= %d)\n",
                    path, lineno, c, r, ROUTE_MAX_CELLS);
            return -1;
        }
        if (s_route_ncp > 0) {
            fprintf(stderr, "ROUTE_PARSE: %s:%d: SIGGRID must precede every CHECKPOINT\n", path, lineno);
            return -1;
        }
        s_route_cols = (int)cols; s_route_rows = (int)rows;
        return 0;
    }
    if (strcmp(tok, "SAMPLE_EVERY") == 0 || strcmp(tok, "TOLERANCE") == 0) {
        char *v = strtok(NULL, " \t\r\n");
        uint32_t nv = 0u;
        if (route_parse_u32(v, 1u, (uint32_t)INT32_MAX, &nv) != 0) {
            fprintf(stderr, "ROUTE_PARSE: %s:%d: %s <n>, n a decimal >= 1\n", path, lineno, tok);
            return -1;
        }
        int n = (int)nv;
        if (tok[0] == 'S') { s_route_sample_every = n; return 0; }
        /* A checkpoint takes the tolerance in force when it is parsed, and its tolerance
         * also decides which bytes are informative. A later TOLERANCE would silently mean
         * something different for the checkpoints above it than the file appears to say. */
        if (s_route_ncp > 0) {
            fprintf(stderr, "ROUTE_PARSE: %s:%d: TOLERANCE must precede every CHECKPOINT\n", path, lineno);
            return -1;
        }
        s_route_tol = n;
        return 0;
    }
    if (strcmp(tok, "CHECKPOINT") == 0) {
        char *name = strtok(NULL, " \t\r\n");
        char *next = name ? strtok(NULL, " \t\r\n") : NULL;
        int tol = s_route_tol;
        if (!name || !next) { fprintf(stderr, "ROUTE_PARSE: %s:%d: CHECKPOINT <NAME> [tol=<n>] <hex>\n", path, lineno); return -1; }
        if (strncmp(next, "tol=", 4) == 0) {
            uint32_t tv = 0u;
            const int tol_ok = route_parse_u32(next + 4, 0u, (uint32_t)INT32_MAX, &tv) == 0;
            tol = (int)tv;
            next = strtok(NULL, " \t\r\n");
            if (!tol_ok || !next) { fprintf(stderr, "ROUTE_PARSE: %s:%d: bad tol= or missing signature\n", path, lineno); return -1; }
        }
        if (strlen(name) >= ROUTE_NAME_MAX) { fprintf(stderr, "ROUTE_PARSE: %s:%d: checkpoint name too long\n", path, lineno); return -1; }
        int idx = route_find(name);
        if (idx < 0) {
            if (s_route_ncp >= ROUTE_MAX_CP) { fprintf(stderr, "ROUTE_PARSE: %s:%d: more than %d checkpoints\n", path, lineno, ROUTE_MAX_CP); return -1; }
            idx = s_route_ncp++;
            memset(&s_route_cp[idx], 0, sizeof s_route_cp[idx]);
            snprintf(s_route_cp[idx].name, ROUTE_NAME_MAX, "%s", name);
        }
        /* All recordings of one checkpoint share one tolerance, which sets both its mask and its
         * match threshold. An alternate line that carries another one (its own tol=, or the
         * TOLERANCE default without one) would silently replace what the earlier line asked for. */
        if (s_route_cp[idx].nsig > 0 && s_route_cp[idx].tol != tol) {
            fprintf(stderr, "ROUTE_PARSE: %s:%d: '%s' already has tolerance %d and this recording asks for "
                            "%d; give every recording of one checkpoint the same tol= (or none)\n",
                    path, lineno, name, s_route_cp[idx].tol, tol);
            return -1;
        }
        if (s_route_cp[idx].nsig >= ROUTE_MAX_ALT) {
            fprintf(stderr, "ROUTE_PARSE: %s:%d: more than %d signatures for '%s'\n", path, lineno, ROUTE_MAX_ALT, name);
            return -1;
        }
        if (route_parse_sig(next, s_route_cp[idx].sig[s_route_cp[idx].nsig], route_sig_bytes()) != 0) {
            fprintf(stderr, "ROUTE_PARSE: %s:%d: signature must be exactly %d hex bytes for a %dx%d grid\n",
                    path, lineno, route_sig_bytes(), s_route_cols, s_route_rows);
            return -1;
        }
        s_route_cp[idx].nsig++;
        s_route_cp[idx].tol = tol;
        return 0;
    }

    {
        RouteStep st;
        memset(&st, 0, sizeof st);
        st.line = lineno;
        st.reads = line_reads;
        st.stick = line_stick;
        if (strcmp(tok, "WAIT") == 0 || strcmp(tok, "EXPECT") == 0) {
            st.op = tok[0] == 'W' ? ROUTE_OP_WAIT : ROUTE_OP_EXPECT;
            char *name = strtok(NULL, " \t\r\n");
            if (!name || strlen(name) >= ROUTE_NAME_MAX) { fprintf(stderr, "ROUTE_PARSE: %s:%d: %s <NAME>\n", path, lineno, tok); return -1; }
            snprintf(st.name, ROUTE_NAME_MAX, "%s", name);
            if (st.op == ROUTE_OP_WAIT) {
                char *t = strtok(NULL, " \t\r\n");
                if (route_parse_u32(t, 1u, UINT32_MAX, &st.a) != 0) {
                    fprintf(stderr, "ROUTE_PARSE: %s:%d: WAIT <NAME> <timeout_vblanks>, a decimal >= 1\n",
                            path, lineno);
                    return -1;
                }
            }
        } else if (strcmp(tok, "PRESS_UNTIL") == 0 || strcmp(tok, "PRESS_WHILE") == 0) {
            /* The boot prefix is the one part of a route that genuinely has to repeat an
             * input until something happens: the warning screens and the intro movie each
             * need their own START and there is no way to know in advance how many. Written
             * as a fixed table it is the worst kind of timed route -- every extra press is
             * one that lands on whatever comes next if the run is faster than the recording.
             * Written as a repeat-until-observed it stops the moment the screen arrives.
             *
             * PRESS_WHILE is the other half of that problem. Some screens accept an input
             * only once the work behind them finishes -- the title screen draws its NEW
             * GAME / CONTINUE options long before it will act on one, and no pixel says
             * which. Repeating until the *next* screen appears leaves a window in which a
             * press can still be latched by it; repeating only while the current screen is
             * on show ends the input well before anything else can receive it. */
            st.op = tok[6] == 'U' ? ROUTE_OP_UNTIL : ROUTE_OP_WHILE;
            char *name = strtok(NULL, " \t\r\n");
            char *m = strtok(NULL, " \t\r\n"), *w = strtok(NULL, " \t\r\n");
            char *p = strtok(NULL, " \t\r\n"), *t = strtok(NULL, " \t\r\n");
            if (!name || strlen(name) >= ROUTE_NAME_MAX || !m || !w || !p || !t) {
                fprintf(stderr, "ROUTE_PARSE: %s:%d: %s <NAME> <hexmask> <width> <period> <timeout>\n", path, lineno, tok);
                return -1;
            }
            snprintf(st.name, ROUTE_NAME_MAX, "%s", name);
            if (route_parse_mask(m, &st.a) != 0) {
                fprintf(stderr, "ROUTE_PARSE: %s:%d: %s: '%s' is not a hex mask or a button name "
                                "(%s)\n", path, lineno, tok, m, route_button_names());
                return -1;
            }
            if (route_count(w, &st.b, path, lineno, tok) != 0 || route_count(p, &st.c, path, lineno, tok) != 0 ||
                route_count(t, &st.d, path, lineno, tok) != 0)
                return -1;
            if (st.reads) {
                /* The width and the period are reads; the timeout is still vblanks, so the
                 * one comparison that would mix the two units is not made. */
                if (st.b < 1 || st.c <= st.b || st.d < 1) {
                    fprintf(stderr, "ROUTE_PARSE: %s:%d: %s with READS needs width >= 1, period > width "
                                    "(both in reads), timeout >= 1 vblank\n", path, lineno, tok);
                    return -1;
                }
            } else if (st.b < 1 || st.c <= st.b || st.d < st.c) {
                fprintf(stderr, "ROUTE_PARSE: %s:%d: %s needs width >= 1, period > width, timeout >= period\n", path, lineno, tok);
                return -1;
            }
        } else if (strcmp(tok, "PRESS_UNTIL_NID") == 0) {
            /* Repeat the press until the guest calls an import. PRESS_UNTIL repeats until a
             * screen is observed, and a screen can only be recorded from a run that has already
             * reached it. Some prompts (the savedata message boxes, the Yes/No that follows
             * them) do not change the screen when a press is taken, so no screen says that the
             * press landed. The import the guest calls next does say so, and it is the same in
             * every title. */
            st.op = ROUTE_OP_UNTIL_NID;
            char *nid = strtok(NULL, " \t\r\n");
            char *m = strtok(NULL, " \t\r\n"), *w = strtok(NULL, " \t\r\n");
            char *p = strtok(NULL, " \t\r\n"), *t = strtok(NULL, " \t\r\n");
            if (!nid || !m || !w || !p || !t) {
                fprintf(stderr, "ROUTE_PARSE: %s:%d: PRESS_UNTIL_NID <import|0xNID> <hexmask> <width> "
                                "<period> <timeout>\n", path, lineno);
                return -1;
            }
            if (route_nid_from_token(nid, &st.nid) != 0) {
                fprintf(stderr, "ROUTE_PARSE: %s:%d: PRESS_UNTIL_NID: '%s' is not an import name and not "
                                "a 0x-prefixed NID (the runtime's own table is src/rt/nid_names.h; a name "
                                "it does not carry can be written as hex)\n", path, lineno, nid);
                return -1;
            }
            if (route_parse_mask(m, &st.a) != 0) {
                fprintf(stderr, "ROUTE_PARSE: %s:%d: PRESS_UNTIL_NID: '%s' is not a hex mask or a button name "
                                "(%s)\n", path, lineno, m, route_button_names());
                return -1;
            }
            if (route_count(w, &st.b, path, lineno, tok) != 0 || route_count(p, &st.c, path, lineno, tok) != 0 ||
                route_count(t, &st.d, path, lineno, tok) != 0)
                return -1;
            if (st.reads) {
                if (st.b < 1 || st.c <= st.b || st.d < 1) {
                    fprintf(stderr, "ROUTE_PARSE: %s:%d: PRESS_UNTIL_NID with READS needs width >= 1, period > "
                                    "width (both in reads), timeout >= 1 vblank\n", path, lineno);
                    return -1;
                }
            } else if (st.b < 1 || st.c <= st.b || st.d < st.c) {
                fprintf(stderr, "ROUTE_PARSE: %s:%d: PRESS_UNTIL_NID needs width >= 1, period > width, "
                                "timeout >= period\n", path, lineno);
                return -1;
            }
        } else if (strcmp(tok, "PRESS") == 0) {
            st.op = ROUTE_OP_PRESS;
            char *m = strtok(NULL, " \t\r\n"), *w = strtok(NULL, " \t\r\n");
            if (!m || !w) { fprintf(stderr, "ROUTE_PARSE: %s:%d: PRESS <hexmask> <width>\n", path, lineno); return -1; }
            if (route_parse_mask(m, &st.a) != 0) {
                fprintf(stderr, "ROUTE_PARSE: %s:%d: PRESS: '%s' is not a hex mask or a button name (%s)\n",
                        path, lineno, m, route_button_names());
                return -1;
            }
            if (route_count(w, &st.b, path, lineno, tok) != 0) return -1;
            if (st.b < 1) { fprintf(stderr, "ROUTE_PARSE: %s:%d: PRESS width must be >= 1\n", path, lineno); return -1; }
        } else if (strcmp(tok, "WAIT_NID") == 0) {
            st.op = ROUTE_OP_NID;
            char *nid = strtok(NULL, " \t\r\n"), *to = strtok(NULL, " \t\r\n");
            if (!nid || !to) {
                fprintf(stderr, "ROUTE_PARSE: %s:%d: WAIT_NID <import|0xNID> <timeout>\n", path, lineno);
                return -1;
            }
            if (route_nid_from_token(nid, &st.b) != 0) {
                fprintf(stderr, "ROUTE_PARSE: %s:%d: WAIT_NID: '%s' is not an import name and not "
                                "a 0x-prefixed NID (the runtime's own table is "
                                "src/rt/nid_names.h; a name it does not carry can be written as hex)\n",
                        path, lineno, nid);
                return -1;
            }
            if (route_count(to, &st.a, path, lineno, tok) != 0) return -1;
            if (st.a < 1u) {
                fprintf(stderr, "ROUTE_PARSE: %s:%d: WAIT_NID timeout must be >= 1 vblank\n", path, lineno);
                return -1;
            }
        } else if (strcmp(tok, "DELAY") == 0) {
            st.op = ROUTE_OP_DELAY;
            char *n = strtok(NULL, " \t\r\n");
            if (route_parse_u32(n, 0u, UINT32_MAX, &st.a) != 0) {
                fprintf(stderr, "ROUTE_PARSE: %s:%d: DELAY <vblanks>, a decimal >= 0\n", path, lineno);
                return -1;
            }
        } else if (strcmp(tok, "END") == 0) {
            st.op = ROUTE_OP_END;
        } else {
            fprintf(stderr, "ROUTE_PARSE: %s:%d: unknown route keyword '%s'\n", path, lineno, tok);
            return -1;
        }
        if (s_route_nsteps >= ROUTE_MAX_STEPS) { fprintf(stderr, "ROUTE_PARSE: %s:%d: more than %d steps\n", path, lineno, ROUTE_MAX_STEPS); return -1; }
        s_route_prog[s_route_nsteps++] = st;
    }
    return 0;
}

/* The settings a route file may set (SIGGRID, TOLERANCE, SAMPLE_EVERY), the NID watch and the
 * last screen seen, back at their defaults: a route file that leaves one unset gets the default,
 * never the value a previously loaded file chose. */
static void route_file_settings_reset(void) {
    s_route_cols = 12; s_route_rows = 8;
    s_route_tol = 12;
    s_route_sample_every = 20;
    route_nid_watch(0);
    snprintf(s_route_seen, sizeof s_route_seen, "no screen was observed at all");
}

/* Discard every loaded route. Only the executable regression tests call this; a run loads
 * its route once. */
void sr_route_reset(void) {
    s_route_ncp = s_route_nsteps = s_route_nlegacy = 0;
    s_route_pc = 0;
    s_route_step_start = 0;
    s_route_step_started = 0;
    s_route_state = ROUTE_OFF;
    route_file_settings_reset();
    s_route_widths_reads = 0;
    s_route_widths_set = 0;
    s_route_keys = 0;
    s_route_stick_digital_noted = 0;
    s_route_while_seen = 0;
    s_route_last_attempt = 0;
    s_route_have_attempt = 0;
    route_await_nid_arm(0, 0u);
    s_route_loaded = 0;
    sr_input_reset(&s_input);
    s_route_legacy_nseg = s_route_legacy_pos = s_route_legacy_reported = 0;
    s_input_budget = SR_INPUT_DEFAULT_READ_BUDGET;
    auto_pulse_disarm();
}

int sr_route_load(const char *path) {
    char line[4096];
    int lineno = 0, bad = 0;
    FILE *fp;
    int trace_route = sr_perf_windows_enabled;
    NkSha256 route_sha;
    uint64_t hashed_bytes = 0u;

    s_route_ncp = s_route_nsteps = s_route_nlegacy = 0;
    s_route_pc = 0;
    s_route_step_started = 0;
    route_file_settings_reset();
    route_await_nid_arm(0, 0u);
    s_route_keys = 0;
    s_route_stick_digital_noted = 0;
    s_route_while_seen = 0;
    s_route_last_attempt = 0;
    s_route_have_attempt = 0;
    s_route_widths_reads = 0;
    s_route_widths_set = 0;
    s_route_state = ROUTE_OFF;
    s_route_loaded = 1;
    sr_input_reset(&s_input);
    s_route_legacy_nseg = s_route_legacy_pos = s_route_legacy_reported = 0;
    if (!path || !path[0]) return 0;
    if (input_read_budget_from_env(&s_input_budget) != 0) {
        route_fail("SR_PADSCRIPT_READ_BUDGET='%s' is not a vblank count >= 1; refusing to run "
                   "a pad script with an unknown read budget", getenv("SR_PADSCRIPT_READ_BUDGET"));
        return 0;
    }
    /* Hash the same bytes passed to the route parser, preserving CRLF as bytes.
     * The parser already uses both CR and LF as token delimiters. */
    fp = fopen(path, trace_route ? "rb" : "r");
    if (!fp) {
        /* A named route that cannot be read must not become an unscripted run on the default
         * START pulse: the run fails like any other unusable route file. */
        route_fail("cannot open route file '%s'; refusing to run without the route it names", path);
        return 0;
    }
    if (trace_route) nk_sha256_init(&route_sha);
    while (fgets(line, sizeof line, fp)) {
        if (trace_route) {
            size_t length = strlen(line);
            nk_sha256_update(&route_sha, (const uint8_t *)line, length);
            hashed_bytes += length;
        }
        lineno++;
        if (route_parse_line(line, lineno, path) != 0) { bad = 1; break; }
    }
    long source_bytes = trace_route ? ftell(fp) : 0;
    int matched_source = trace_route && !ferror(fp) && source_bytes >= 0 && (uint64_t)source_bytes == hashed_bytes;
    fclose(fp);
    if (bad) {
        route_fail("route file '%s' is not usable; refusing to run an unverified route", path);
        return 0;
    }
    if (s_route_nsteps > 0) {
        for (int i = 0; i < s_route_nsteps; i++) {
            RouteStep *st = &s_route_prog[i];
            if ((st->op == ROUTE_OP_WAIT || st->op == ROUTE_OP_EXPECT || st->op == ROUTE_OP_UNTIL ||
                 st->op == ROUTE_OP_WHILE) && route_find(st->name) < 0) {
                fprintf(stderr, "ROUTE_PARSE: %s:%d: no CHECKPOINT defines '%s'\n", path, st->line, st->name);
                route_fail("route file '%s' names undefined checkpoints", path);
                return 0;
            }
        }
        if (route_finalize_checkpoints(path) != 0) {
            route_fail("route file '%s' has checkpoints that cannot be told apart", path);
            return 0;
        }
        if (trace_route) {
            uint32_t observable_steps = 0;
            while (observable_steps < (uint32_t)s_route_nsteps && s_route_prog[observable_steps].op != ROUTE_OP_END)
                observable_steps++;
            uint8_t digest[32];
            if (matched_source) nk_sha256_finish(&route_sha, digest);
            sr_perf_window_route_loaded(matched_source ? digest : NULL, observable_steps);
        }
        s_route_state = ROUTE_RUNNING;
        fprintf(stderr, "ROUTE: program loaded from %s (%d steps, %d checkpoints, grid %dx%d, "
                        "sample_every=%d, tolerance=%d)\n",
                path, s_route_nsteps, s_route_ncp, s_route_cols, s_route_rows,
                s_route_sample_every, s_route_tol);
        /* Say what each press asks for, in button names. The guest is given the same bits
         * a player produces, so "the route pressed START and the title ignored it" is a
         * fact this log can state outright instead of leaving a reader to decode a mask. */
        for (int i = 0; i < s_route_nsteps; i++) {
            RouteStep *st = &s_route_prog[i];
            if (st->op != ROUTE_OP_PRESS && st->op != ROUTE_OP_UNTIL && st->op != ROUTE_OP_WHILE)
                continue;
            char what[64];
            route_describe_mask(st->a, what, sizeof what);
            fprintf(stderr, "ROUTE: step %d (%s) presses %s%s\n", i,
                    st->op == ROUTE_OP_PRESS ? "PRESS" :
                    st->op == ROUTE_OP_UNTIL ? "PRESS_UNTIL" : "PRESS_WHILE", what,
                    st->reads ? " (widths in guest reads)" : "");
        }
        /* And where each step that holds the stick holds it. */
        for (int i = 0; i < s_route_nsteps; i++) {
            RouteStep *st = &s_route_prog[i];
            if (!st->stick) continue;
            fprintf(stderr, "ROUTE: step %d holds the left stick at %u,%u while it presses\n", i,
                    (unsigned)((st->stick >> 8) & 0xffu), (unsigned)(st->stick & 0xffu));
        }
        /* And say what each WAIT_NID is waiting for, the same way: a route that stalls on an
         * event names the event in the log instead of leaving a reader to guess. */
        for (int i = 0; i < s_route_nsteps; i++) {
            RouteStep *st = &s_route_prog[i];
            if (st->op != ROUTE_OP_NID && st->op != ROUTE_OP_UNTIL_NID) continue;
            uint32_t nid = st->op == ROUTE_OP_NID ? st->b : st->nid;
            uint32_t to = st->op == ROUTE_OP_NID ? st->a : st->d;
            const char *nm = sr_nid_name(nid);
            fprintf(stderr, "ROUTE: step %d (%s) %s %s (0x%08x) for %u vblanks\n",
                    i, st->op == ROUTE_OP_NID ? "WAIT_NID" : "PRESS_UNTIL_NID",
                    st->op == ROUTE_OP_NID ? "waits for" : "presses until the guest calls",
                    nm ? nm : "an unnamed import", nid, to);
        }
        return 1;
    }
    if (trace_route) sr_perf_window_route_loaded(NULL, 0u);
    if (s_route_nlegacy > 0) {
#ifdef SR_LITE_COMPACT_MEMORY
        /* The parser accepts at most ROUTE_MAX_LEGACY rows. Keep this
         * temporary conversion off the native coroutine stack. */
        size_t n = (size_t)s_route_nlegacy;
        uint32_t *rf = malloc(4u * n * sizeof *rf);
        if (!rf) {
            route_fail("LITE_ROUTE_ALLOCATION_FAILED: %d rows in '%s'", s_route_nlegacy, path);
            return 0;
        }
        uint32_t *rm = rf + n, *rw = rm + n, *rs = rw + n;
#else
        uint32_t rf[ROUTE_MAX_LEGACY], rm[ROUTE_MAX_LEGACY], rw[ROUTE_MAX_LEGACY], rs[ROUTE_MAX_LEGACY];
#endif
        int stick_rows = 0;
        for (int i = 0; i < s_route_nlegacy; i++) {
            rf[i] = s_route_legacy[i].f;
            rm[i] = s_route_legacy[i].mask;
            rw[i] = s_route_legacy[i].w;
            rs[i] = s_route_legacy[i].stick;
            stick_rows += rs[i] != 0u;
        }
        s_route_legacy_nseg = sr_input_from_rows(
            rf, rm, rw, rs, s_route_nlegacy, s_input_budget, s_route_legacy_seg,
            (int)(sizeof s_route_legacy_seg / sizeof s_route_legacy_seg[0]));
#ifdef SR_LITE_COMPACT_MEMORY
        free(rf);
#endif
        if (s_route_legacy_nseg < 0) {
            s_route_legacy_nseg = 0;
            route_fail("pad script '%s' does not fit the segment table", path);
            return 0;
        }
        s_route_legacy_pos = 0;
        s_route_state = ROUTE_LEGACY;
        fprintf(stderr, "ROUTE: pad script loaded from %s (%d rows as %d segments, delivered in "
                        "guest time; a press may wait %u vblanks for the guest to read it)\n",
                path, s_route_nlegacy, s_route_legacy_nseg, s_input_budget);
        if (stick_rows)
            fprintf(stderr, "ROUTE: %d of its rows hold the left stick\n", stick_rows);
        return 1;
    }
    if (s_route_ncp > 0) {
        /* Checkpoints with no program is an unfinished route file. Running it would leave
         * the pad on its default START pulse, which is not what the file asks for. */
        route_fail("route file '%s' defines checkpoints but no steps", path);
        return 0;
    }
    /* Nothing at all, for the same reason: an empty or comment-only file is not a route. */
    route_fail("route file '%s' has no steps; refusing to run it as an unscripted run", path);
    return 0;
}

/* A scripted press the guest never read. Before guest-time delivery the press simply ended
 * on schedule and the run carried on as if it had been made; now the run fails here, naming
 * the buttons, how long they were held and what the step was. */
static void route_input_overdue(const char *what_step, uint32_t v) {
    char what[96];
    route_describe_press(s_input.seg.mask, s_input.seg.stick, what, sizeof what);
    if (s_input.seg.reads) {
        route_fail("%s: the guest read the controller only %u of the %u reads %s was held for, "
                   "within its budget (from vblank %u to %u); a read-width press is held until the "
                   "guest has read it that many times, for at most SR_PADSCRIPT_READ_BUDGET=%u vblanks",
                   what_step, s_input.reads, s_input.seg.reads, what, s_input.since, v,
                   s_input.seg.budget);
    } else {
        route_fail("%s: the guest did not read the controller while %s was held for %u vblanks "
                   "(from vblank %u to %u); a scripted press is held until the guest reads it, for "
                   "at most SR_PADSCRIPT_READ_BUDGET=%u vblanks",
                   what_step, what, v - s_input.since, s_input.since, v, s_input.seg.budget);
    }
    sr_input_idle(&s_input);
}

/* The segment a step starts: `mask` held (or released, when mask is 0) for `width` of the
 * step's unit, with the left stick at `stick` (0 = centred). A vblank width is controller
 * samples. A read width is guest reads, and the sample count is left at its minimum, because a
 * read-width segment is delivered by its reads. */
static SrInputSegment route_segment(uint32_t mask, uint32_t width, int reads, uint32_t not_before,
                                    uint32_t budget, uint32_t stick) {
    SrInputSegment s;
    s.mask = mask;
    s.samples = reads ? 1u : width;
    s.not_before = not_before;
    s.budget = budget;
    s.reads = reads ? width : 0u;
    s.stick = stick;
    return s;
}

/* One vblank of a legacy pad script: advance its segment list in guest time and return the
 * pad state for this vblank's sample. */
static uint32_t route_legacy_tick(uint32_t v) {
    int r = sr_input_list_tick(&s_input, s_route_legacy_seg, s_route_legacy_nseg,
                               &s_route_legacy_pos, v);
    if (r < 0) {
        char step[64];
        snprintf(step, sizeof step, "pad script segment %d of %d", s_route_legacy_pos,
                 s_route_legacy_nseg);
        route_input_overdue(step, v);
        return 0u;
    }
    if (r == 1 && !s_route_legacy_reported) {
        s_route_legacy_reported = 1;
        fprintf(stderr, "ROUTE: pad script delivered (%d segments) by vblank %u\n",
                s_route_legacy_nseg, v);
    }
    return sr_input_mask(&s_input);
}

static void route_load_once(void) {
    if (s_route_loaded) return;
    s_route_loaded = 1;
    s_route_learn = getenv("SR_ROUTE_LEARN") ? 1 : 0;
    const char *sp = getenv("SR_PADSCRIPT");
    if (sp && sp[0]) sr_route_load(sp);
}

/* A finished step disarms its PRESS_UNTIL_NID flag, so its call cannot complete the next step. */
static void route_advance(uint32_t v) {
    s_route_pc++;
    if (sr_perf_windows_enabled) {
        extern int sched_vbl_paced(void);
        int paced = sched_vbl_paced() && !sched_clock_deterministic() && !sched_fast_forward_on();
        sr_perf_window_step((uint32_t)s_route_pc, v, sched_vtime_us(), g_ge_vertex_cache_hits,
                            paced, sched_fast_forward_epoch());
    }
    s_route_step_started = 0;
    route_await_nid_arm(0, 0u);
}

/* The repeated press of PRESS_UNTIL / PRESS_WHILE in guest time: `width` samples pressed
 * until the guest has read it, then released for the rest of the `period` until the guest
 * has read the release, and again. These pulses carry no read budget of their own: the
 * step's screen test ends them, and the step's own timeout bounds a guest that never
 * reads (the boot prefix they exist for can legitimately ignore the pad for a while). */
static uint32_t route_pulse(const RouteStep *st, uint32_t v) {
    if (sr_input_delivered(&s_input)) {
        /* A press that holds only the stick is still the pressed half, so it is released next. */
        SrInputSegment next = (s_input.seg.mask || s_input.seg.stick)
            ? route_segment(0u, st->c - st->b, st->reads, v, 0u, 0u)
            : route_segment(st->a, st->b, st->reads, v, 0u, st->stick);
        sr_input_start(&s_input, &next, v);
    }
    return sr_input_mask(&s_input);
}

/* One vblank of the route program. `sig` is the observed screen signature, or NULL when
 * no observation was taken this vblank. Returns the button mask for this vblank. */
uint32_t sr_route_step(uint32_t v, const uint8_t *sig) {
    uint32_t keys = 0;
    if (s_route_state != ROUTE_RUNNING) return 0;
    if (sig) {
        int bd = 255, bi = route_best_match(sig, &bd);
        if (bi >= 0 && bd <= s_route_cp[bi].tol)
            snprintf(s_route_seen, sizeof s_route_seen, "last saw %s at vblank %u (d=%d)",
                     s_route_cp[bi].name, v, bd);
        else
            snprintf(s_route_seen, sizeof s_route_seen,
                     "last saw an unrecorded screen at vblank %u (closest %s d=%d)", v,
                     bi >= 0 ? s_route_cp[bi].name : "-", bd);
    }
    for (int guard = 0; guard <= ROUTE_MAX_STEPS; guard++) {
        if (s_route_pc >= s_route_nsteps) {
            s_route_state = ROUTE_DONE;
            route_nid_watch(0);
            route_await_nid_arm(0, 0u);
            if (sr_perf_windows_enabled) sr_perf_window_route_done();
            fprintf(stderr, "ROUTE_OK: %d steps completed by vblank %u\n", s_route_nsteps, v);
            return keys;
        }
        RouteStep *st = &s_route_prog[s_route_pc];
        if (!s_route_step_started) {
            s_route_step_start = v;
            s_route_step_started = 1;
            /* The NID watch is armed by the step that wants it, so "called since this step
             * began" is measured from this vblank and not from the start of the route. */
            route_nid_watch(st->op == ROUTE_OP_NID || st->op == ROUTE_OP_UNTIL_NID);
            route_await_nid_arm(st->op == ROUTE_OP_NID || st->op == ROUTE_OP_UNTIL_NID,
                                st->op == ROUTE_OP_NID ? st->b : st->nid);
            /* Input belongs to the step that makes it: a pressing step starts its first
             * segment here, every other step leaves the pad released. */
            if (st->op == ROUTE_OP_PRESS || st->op == ROUTE_OP_UNTIL || st->op == ROUTE_OP_WHILE ||
                st->op == ROUTE_OP_UNTIL_NID) {
                SrInputSegment press = route_segment(st->a, st->b, st->reads, v,
                                                     st->op == ROUTE_OP_PRESS ? s_input_budget : 0u,
                                                     st->stick);
                sr_input_start(&s_input, &press, v);
            } else if (st->op == ROUTE_OP_DELAY && st->a > 0u) {
                SrInputSegment gap = route_segment(0u, st->a, st->reads, v, 0u, 0u);
                sr_input_start(&s_input, &gap, v);
            } else {
                sr_input_idle(&s_input);
            }
        }
        uint32_t el = v - s_route_step_start;
        switch (st->op) {
        case ROUTE_OP_PRESS:
            /* Held for `width` samples and until the guest has read it (scripted_input.h). */
            if (sr_input_overdue(&s_input, v)) {
                char step[32];
                snprintf(step, sizeof step, "line %d: PRESS", st->line);
                route_input_overdue(step, v);
                return keys;
            }
            if (!sr_input_delivered(&s_input)) return keys | st->a;
            route_advance(v);
            continue;
        case ROUTE_OP_DELAY:
            /* Released for `n` samples and until the guest has read the release, so the
             * press before it and the press after it reach the guest as two presses. */
            if (st->a > 0u && !sr_input_delivered(&s_input)) return keys;
            route_advance(v);
            continue;
        case ROUTE_OP_UNTIL: {
            int d = 255;
            if (sig && route_matches(st->name, sig, &d)) {
                fprintf(stderr, "ROUTE: reached %s at vblank %u (step %d, d=%d, after %u vblanks)\n",
                        st->name, v, s_route_pc, d, el);
                route_advance(v);
                continue;
            }
            if (el >= st->d) {
                route_fail("line %d: PRESS_UNTIL %s gave up after %u vblanks (from vblank %u); %s",
                           st->line, st->name, el, s_route_step_start, route_seen_desc());
                return keys;
            }
            return keys | route_pulse(st, v);
        }
        case ROUTE_OP_UNTIL_NID: {
            /* The press repeats until the guest calls the import, measured from the vblank the
             * step began; an import that happened before then does not count (the flag is armed
             * with the step, and route_note_nid sets it only for a call made after that). */
            const char *nm = sr_nid_name(st->nid);
            if (s_route_await_seen) {
                fprintf(stderr, "ROUTE: guest called %s (0x%08x) at vblank %u (step %d, after %u "
                                "vblanks; the press repeated until then)\n",
                        nm ? nm : "an unnamed import", st->nid, v, s_route_pc, el);
                route_advance(v);
                continue;
            }
            if (el >= st->d) {
                route_fail("line %d: PRESS_UNTIL_NID %s (0x%08x) was not called within %u vblanks "
                           "(from vblank %u to %u); the guest made %lu imports in that time, "
                           "none of them this one",
                           st->line, nm ? nm : "?", st->nid, el, s_route_step_start, v,
                           s_route_nid_pos - s_route_nid_start);
                return keys;
            }
            return keys | route_pulse(st, v);
        }
        case ROUTE_OP_WHILE: {
            int d = 255;
            if (sig && !route_matches(st->name, sig, &d)) {
                if (s_route_while_seen) {
                    fprintf(stderr, "ROUTE: left %s at vblank %u (step %d, after %u vblanks)\n",
                            st->name, v, s_route_pc, el);
                    s_route_while_seen = 0;
                    route_advance(v);
                    continue;
                }
            } else if (sig) {
                /* Do not let the step complete before its screen was ever on show: entering
                 * it one vblank early would otherwise skip the input entirely. */
                s_route_while_seen = 1;
            }
            if (el >= st->d) {
                int ever = s_route_while_seen;
                s_route_while_seen = 0;
                route_fail("line %d: PRESS_WHILE %s gave up after %u vblanks (from vblank %u); "
                           "the screen %s; %s",
                           st->line, st->name, el, s_route_step_start,
                           ever ? "never went away" : "was never on show", route_seen_desc());
                return keys;
            }
            return keys | route_pulse(st, v);
        }
        case ROUTE_OP_WAIT: {
            int d = 255;
            if (sig && route_matches(st->name, sig, &d)) {
                fprintf(stderr, "ROUTE: reached %s at vblank %u (step %d, d=%d)\n",
                        st->name, v, s_route_pc, d);
                route_advance(v);
                continue;
            }
            if (el >= st->a) {
                int wi = route_find(st->name);
                route_fail("line %d: WAIT %s timed out after %u vblanks (from vblank %u to %u); "
                           "%s (a match needs d<=%d)",
                           st->line, st->name, el, s_route_step_start, v, route_seen_desc(),
                           wi >= 0 ? s_route_cp[wi].tol : s_route_tol);
                return keys;
            }
            return keys;
        }
        case ROUTE_OP_EXPECT: {
            if (!sig) {
                /* An EXPECT that never receives an observation must not stall forever: the
                 * framebuffer sync can fail, and a silent stall would look like progress. */
                if (el >= (uint32_t)(s_route_sample_every * 8 + 60)) {
                    route_fail("line %d: EXPECT %s had no framebuffer observation for %u vblanks "
                               "from vblank %u", st->line, st->name, el, s_route_step_start);
                    return keys;
                }
                return keys;
            }
            int d = 255;
            if (route_matches(st->name, sig, &d)) {
                fprintf(stderr, "ROUTE: confirmed %s at vblank %u (step %d, d=%d)\n",
                        st->name, v, s_route_pc, d);
                route_advance(v);
                continue;
            }
            {
                int bd = 255, bi = route_best_match(sig, &bd);
                int wi = route_find(st->name);
                route_fail("line %d: EXPECT %s at vblank %u, but the screen is %s d=%d "
                           "(%s d=%d, match needs d<=%d)",
                           st->line, st->name, v,
                           bi >= 0 ? s_route_cp[bi].name : "<unknown>", bd, st->name, d,
                           wi >= 0 ? s_route_cp[wi].tol : s_route_tol);
            }
            return keys;
        }
        case ROUTE_OP_NID: {
            const char *nm = sr_nid_name(st->b);
            if (s_route_await_seen) {
                fprintf(stderr, "ROUTE: guest called %s (0x%08x) at vblank %u (step %d, after "
                                "%u vblanks)\n",
                        nm ? nm : "an unnamed import", st->b, v, s_route_pc, el);
                route_advance(v);
                continue;
            }
            if (el >= st->a) {
                route_fail("line %d: WAIT_NID %s (0x%08x) was not called within %u vblanks "
                           "(from vblank %u to %u); the guest made %lu imports in that time, "
                           "none of them this one",
                           st->line, nm ? nm : "?", st->b, el, s_route_step_start, v,
                           s_route_nid_pos - s_route_nid_start);
                return keys;
            }
            return keys;
        }
        case ROUTE_OP_END:
            s_route_state = ROUTE_DONE;
            route_nid_watch(0);
            route_await_nid_arm(0, 0u);
            if (sr_perf_windows_enabled) sr_perf_window_route_done();
            fprintf(stderr, "ROUTE_OK: %d steps completed by vblank %u\n", s_route_pc + 1, v);
            return keys;
        default:
            route_fail("line %d: corrupt route step", st->line);
            return keys;
        }
    }
    return keys;
}

int sr_route_status(void) { return s_route_state; }
int sr_route_sig_bytes(void) { return route_sig_bytes(); }

/* sceCtrl: sticks centred. To drive past the skippable intro movie and confirmation prompts
 * without a human, pulse START/CROSS/CIRCLE for a few frames on a periodic cadence (edge presses,
 * so the game sees press+release). Disable with SR_NOINPUT for a truly neutral pad. */
/* Sticky live-input latch for the auto-START pulse gate below. File-scope (rather than
 * function-static) so the selftest can reset and query it; production semantics are the
 * same either way. */
static int s_live_input_seen = 0;
/* The user asked for synthetic pad input by name: SR_PAD (the mask) or one of the pulse's
 * cadence knobs. An empty value is not a request. */
static int ctrl_pulse_requested(void) {
    static const char *const knobs[] = { "SR_PAD", "SR_PADPERIOD", "SR_PADWIDTH", "SR_PADSTART" };
    for (size_t i = 0; i < sizeof knobs / sizeof knobs[0]; i++) {
        const char *v = getenv(knobs[i]);
        if (v && v[0]) return 1;
    }
    return 0;
}
/* One-directional evidence gate: any nonzero live key mask proves a human is driving,
 * while a quiet frame proves nothing. Returns nonzero when the synthetic pulse must be
 * suppressed. Reads SR_NOINPUT and gui_pad_present() on every call so hotplug and
 * keyboard-first/gamepad-later sequences need no extra state.
 *
 * A person at a real window (gui_interactive(): not the offscreen sink, a headless host or an
 * acceptance launch) never gets a pulse they did not ask for, even before their first key:
 * the pulse is fake input there, and a demo that quits on START closes on its first frame. */
static int ctrl_pulse_suppressed(uint32_t keys) {
    if (keys) s_live_input_seen = 1;
    if (getenv("SR_NOINPUT") || gui_pad_present() || s_live_input_seen) return 1;
    if (gui_interactive() && !ctrl_pulse_requested()) return 1;
    return 0;
}
/* The same gate, read only: whether a sample built from these keys now would carry no pulse.
 * Late pad sampling asks it before it holds or refreshes; only a sample it then builds
 * (ctrl_host_sample) records the live-input evidence, as the next latch of those keys would. */
static int ctrl_pulse_would_be_suppressed(uint32_t keys) {
    if (keys || getenv("SR_NOINPUT") || gui_pad_present() || s_live_input_seen) return 1;
    return gui_interactive() && !ctrl_pulse_requested();
}
#ifdef SR_HLE_THREAD_SELFTEST
void sr_ctrl_test_reset_live_input(void) {
    s_live_input_seen = 0;
    s_ctrl_dialog_held = 0u;
}
int sr_ctrl_test_live_input_seen(void) { return s_live_input_seen; }
/* Exercise the exact production gate with synthetic key masks (the harness stubs
 * gui_on()/gui_buttons() to neutral, so production keys are always 0 there). */
int sr_ctrl_test_pulse_suppressed(uint32_t keys) { return ctrl_pulse_suppressed(keys); }
#endif
/* The headless auto-START pulse in guest time, like every scripted input: `mask` is pressed
 * from each nominal period boundary (none before `start`) for `width` samples and until the
 * guest has read it, then released until the guest has read the release and the next
 * boundary is due. On a host that keeps up this is the old `vcount % period < width` cadence;
 * on a starved one the guest still sees every pulse as a press and a release. A width that
 * covers the whole period is a constant hold. Called once per latched sample. */
static uint32_t auto_pulse_keys(uint32_t mask, uint32_t period, uint32_t width, uint32_t start,
                                uint32_t v) {
    if (width >= period) { sr_input_idle(&s_input); return v >= start ? mask : 0u; }
    if (!s_pulse.armed || s_pulse.mask != mask || s_pulse.period != period ||
        s_pulse.width != width || s_pulse.start != start) {
        /* The first pulse is the window the old cadence would be in now (or next): the
         * boundary at or before max(start, v) if that window is still open, else the next. */
        uint32_t base = v > start ? v : start;
        uint32_t boundary = base - base % period;
        s_pulse.armed = 1;
        s_pulse.mask = mask; s_pulse.period = period; s_pulse.width = width; s_pulse.start = start;
        s_pulse.next = base - boundary < width ? boundary : boundary + period;
        sr_input_idle(&s_input);
    }
    if (s_input.current) {
        if (!sr_input_delivered(&s_input)) return sr_input_mask(&s_input);
        if (s_input.seg.mask) {               /* the press was read: release it */
            SrInputSegment gap = { 0u, 1u, v, 0u, 0u, 0u };
            sr_input_start(&s_input, &gap, v);
            return 0u;
        }
    }
    if (v < s_pulse.next || v < start) return 0u;
    SrInputSegment press = { mask, width, v, 0u, 0u, 0u };
    sr_input_start(&s_input, &press, v);
    s_pulse.next = (v / period + 1u) * period;  /* the boundary after this press */
    return mask;
}

/* Direct save states (state_direct.h). An input script is a list that starts at boot: a state holds the
 * place in it and a SHA-256 of the script, so a load goes on with the same script or is refused. */
int hle_ctrl_state_quiet(char *why, size_t cap) {
    route_load_once();
    if (!s_route_learn) return 1;
    snprintf(why, cap, "a route is being recorded (SR_ROUTE_LEARN)");
    return 0;
}

/* All zero without a script. What is read is what runs: the parsed steps, screens and table rows. */
static void route_digest(uint8_t digest[32]) {
    memset(digest, 0, 32u);
    if (s_route_state == ROUTE_OFF) return;
    const struct { const void *bytes; size_t size; } parts[] = {
        { s_route_prog, (size_t)s_route_nsteps * sizeof s_route_prog[0] },
        { s_route_cp, (size_t)s_route_ncp * sizeof s_route_cp[0] },
        { s_route_legacy, (size_t)s_route_nlegacy * sizeof s_route_legacy[0] },
        { &s_route_tol, sizeof s_route_tol }, { &s_route_sample_every, sizeof s_route_sample_every },
        { &s_input_budget, sizeof s_input_budget },
    };
    enum { PARTS = sizeof parts / sizeof parts[0] };
    uint8_t each[PARTS][32];
    for (size_t i = 0; i < PARTS; i++)
        sr_vfpu_sha256((const uint8_t *)parts[i].bytes, parts[i].size, each[i]);
    sr_vfpu_sha256(each[0], sizeof each, digest);
}

static void route_state_walk(SrStateIo *io) {
    static const uint8_t none[32];
    uint8_t digest[32], held[32];
    route_load_once();
    route_digest(digest);
    memcpy(held, digest, sizeof held);
    sr_state_bytes(io, held, sizeof held);
    if (!io->failed && memcmp(held, digest, sizeof held) != 0) {
        sr_state_fail(io, memcmp(held, none, sizeof none) == 0 ? "a pad script (SR_PADSCRIPT) runs here and none did when it was saved" :
                          memcmp(digest, none, sizeof none) == 0 ? "it was saved with a pad script (SR_PADSCRIPT), and none runs here" :
                          "the pad script (SR_PADSCRIPT) here is not the one it was saved with");
        return;
    }
    if (io->failed || memcmp(digest, none, sizeof none) == 0) return;
    SR_STATE_FIELD(io, s_route_state);
    SR_STATE_FIELD(io, s_route_pc);
    SR_STATE_FIELD(io, s_route_step_start);
    SR_STATE_FIELD(io, s_route_step_started);
    SR_STATE_FIELD(io, s_route_keys);
    SR_STATE_FIELD(io, s_route_last_attempt);
    SR_STATE_FIELD(io, s_route_have_attempt);
    SR_STATE_FIELD(io, s_route_while_seen);
    SR_STATE_FIELD(io, s_route_seen);
    SR_STATE_FIELD(io, s_route_legacy_pos);
    SR_STATE_FIELD(io, s_route_legacy_reported);
    SR_STATE_FIELD(io, s_route_nid_pos);
    SR_STATE_FIELD(io, s_route_nid_start);
    SR_STATE_FIELD(io, s_route_watch_nid);
    SR_STATE_FIELD(io, s_route_await_armed);
    SR_STATE_FIELD(io, s_route_await_nid);
    SR_STATE_FIELD(io, s_route_await_seen);
    if (!io->failed && (s_route_state <= ROUTE_OFF || s_route_state > ROUTE_FAILED || s_route_pc < 0 ||
                        s_route_pc > s_route_nsteps || s_route_legacy_pos < 0 ||
                        s_route_legacy_pos > s_route_legacy_nseg ||
                        memchr(s_route_seen, 0, sizeof s_route_seen) == NULL))
        sr_state_fail(io, "a place in the pad script that it has not");
}

void hle_route_pulse_state_walk(SrStateIo *io) {
    SR_STATE_FIELD(io, s_pulse);
    SR_STATE_FIELD(io, s_live_input_seen);
    route_state_walk(io);
}

static uint32_t h_CtrlButtons(void) {
    /* Live keyboard (windowed mode) is OR'd with the auto-input pulse below -- in this headless
     * window environment no key is ever pressed, so without the pulse the intro movie never gets
     * its START and loops forever. SR_NOINPUT disables the pulse for a neutral pad. */
    uint32_t keys = gui_on() ? gui_buttons() : 0;
    /* SR_PADSCRIPT=<file>: either a route program (issue #64: state-qualified steps) or the
     * original absolute table of "frame hexmask width" lines -- press mask at frame for width
     * frames. Either way it replaces the default START pulse entirely, and either way its pad
     * state for this vblank was computed by route_tick() in guest time (scripted_input.h)
     * before the sample was latched. */
    route_load_once();
    if (s_route_state != ROUTE_OFF) return keys | s_route_keys;
    /* The auto-START pulse below only exists to advance the intro/attract in headless or no-input
     * runs. When a real controller is connected the player drives input themselves, so suppress the
     * pulse (otherwise a phantom START every few seconds would keep opening the pause menu).
     *
     * The same holds from the first vblank in a real window (gui_interactive()): the pulse
     * starts at vblank 0 and fires for 4 vblanks every 240, so a player who has not yet touched a
     * key would still be handed a phantom START -- the "Test this device" demos quit on START and
     * closed on their first frame (walkthrough B16, reproduced with a plain mouse click). There
     * the pulse runs only when the user named it (SR_PAD, SR_PADPERIOD, SR_PADWIDTH or
     * SR_PADSTART). Headless runs (the offscreen sink, a dummy video driver, an acceptance
     * launch) and runs with an explicit SR_PAD or a route/pad script keep the pulse.
     *
     * A connected pad is not the only way a human drives this runtime: the keyboard path is
     * equally live, and gui_pad_present() is false for it (it reports gamepad presence only;
     * the GDI fallback sets it to 0 unconditionally while read_keys() still delivers live
     * keyboard state, and the SDL3 path likewise ORs keyboard state into the buttons while
     * s_pad_present tracks the gamepad alone). Without a latch a keyboard player would get a
     * synthesised START for `width` vblanks every `period` -- 4.00 s on the defaults --
     * which opens the pause menu over and over and makes the session unplayable. So latch
     * the first live input from ANY source and stop synthesising from then on. The latch
     * is sticky because the evidence is one-directional: a press proves a human is present,
     * while a quiet frame proves nothing (players pause, read menus, and watch cutscenes
     * without touching anything, and that is exactly when a phantom START does the most
     * damage). Headless runs never set it (keys stays 0 there), so bootstrap pulsing is
     * preserved exactly where it is needed.
     *
     * `keys` cannot contain the pulse itself here -- the pulse is OR'd into the return
     * value below this point and never feeds back in -- so the latch cannot be
     * self-triggering. Route-script keys likewise never reach it: the route branch returns
     * above, so synthetic route playback neither sets the latch nor is gated by it. */
    if (ctrl_pulse_suppressed(keys)) { sr_input_idle(&s_input); return keys; }
    /* Pulse START only, briefly, on a slow cadence to skip the (minutes-long) intro movie and the
     * "press start" prompt. Pressing CROSS/CIRCLE as well drove the menus into bad states (it
     * confirmed things the game was not ready for); START alone advances the intro without that.
     * SR_PAD=<hex> overrides the mask; SR_PADPERIOD/SR_PADWIDTH tune the cadence. */
    const char *m = getenv("SR_PAD");
    uint32_t mask = m ? (uint32_t)strtoul(m, NULL, 16) : 0x0008u;   /* START */
    const char *pe = getenv("SR_PADPERIOD"); int period = pe ? atoi(pe) : 240;
    const char *pw = getenv("SR_PADWIDTH");  int width  = pw ? atoi(pw) : 4;
    const char *ps = getenv("SR_PADSTART");  int startf = ps ? atoi(ps) : 0;  /* hold input until frame */
    if (period <= 0) period = 240;
    if (width <= 0) return keys;
    return keys | auto_pulse_keys(mask, (uint32_t)period, (uint32_t)width,
                                  startf > 0 ? (uint32_t)startf : 0u, s_vcount_fwd);
}

/* The live host part of a pad sample: the buttons (the window's, OR'd with a route's keys or
 * the headless START pulse, h_CtrlButtons) and, in analog mode, the window's stick as the guest
 * gets it. *remapped says whether Ace's stick remap shaped that stick. Digital mode reads the
 * stick centred whatever holds it (measured, see hle.c). The
 * VBLANK latch and late pad sampling's refresh both build their sample from this, so a refreshed
 * sample holds what a latch of the same host input would. */
static int ctrl_host_sample(uint32_t *buttons, uint8_t *lx, uint8_t *ly, int *remapped) {
    const int analog = s_ctrl_sampling_mode == 1u;
    int stick_active = 0;
    *remapped = 0;
    *lx = 128u;
    *ly = 128u;
    if (analog || sched_auto_load_enabled()) {
        if (gui_on()) {
            gui_analog(lx, ly);
            stick_active = *lx != 128u || *ly != 128u;
            /* Ace's stick dead-zone remap (stick=<counts>, contract 11.3.11) reshapes the live host
             * stick only. It does nothing unless the run's line asked for it, so every other run
             * latches the bytes the window gave. A route's stick and a replay's recorded sample
             * are already the guest's bytes and pass through unchanged (sr_ctrl_sample). */
            if (analog && g_ace_on) *remapped = ace_stick_sample(lx, ly, gui_stick_dead_zone());
        }
#ifdef SR_HLE_THREAD_SELFTEST
        if (s_ctrl_test_stick) {
            *lx = s_ctrl_test_lx;
            *ly = s_ctrl_test_ly;
            *remapped = 0;
            stick_active = *lx != 128u || *ly != 128u;
        }
#endif
    }
    if (!analog) *lx = *ly = 128u; /* the PSP's digital sample is still centred */
    *buttons = h_CtrlButtons();
    return stick_active || *buttons;
}

void sr_ctrl_sample(void) {
    /* The pause request is already a scheduler rendezvous. Do not commit a pad
     * sample at the request boundary; the first post-resume sample owns that
     * guest-time input transition. */
    if (sr_replay_pad_skip(sched_pause_pending())) return; /* SR_RECORD/SR_REPLAY: replay_checkpoint.h */
#ifdef __3DS__
    /* Host-time GUI pumps may bracket a virtual VBlank differently across
     * builds. Latch one fresh pad poll at the virtual edge instead. */
    if (sched_clock_deterministic()) nk_lite_poll_pad();
#endif
    /* The left stick. In analog mode the live stick is the window's pad (a test build's stand-in
     * replaces it), and a route step that holds the stick replaces both for the samples it holds
     * it, then hands the stick back. A route takes the stick outright rather than mixing with it,
     * as buttons are OR'd, because a pad at rest is not at 128,128 (a PSP's reads 0x75,0x7c) and
     * any mix would move the scripted position by however far that pad sits off centre. */
    uint8_t lx = 128u, ly = 128u;
    uint32_t buttons = 0u;
    uint8_t route_lx = 128u, route_ly = 128u;
    int route_stick = s_route_state != ROUTE_OFF && sr_input_stick(&s_input, &route_lx, &route_ly);
    int remapped = 0;   /* the sample's stick is the live one, through Ace's remap */
    const int live_input = ctrl_host_sample(&buttons, &lx, &ly, &remapped);
    if (s_ctrl_sampling_mode == 1u) {
        if (route_stick) { lx = route_lx; ly = route_ly; remapped = 0; }
    } else if (route_stick && !s_route_stick_digital_noted) {
        s_route_stick_digital_noted = 1;
        fprintf(stderr, "ROUTE: vblank %u: a step holds the left stick at %u,%u, but the guest samples "
                        "the pad in digital mode (sceCtrlSetSamplingMode 0), which reads the stick "
                        "centred\n", s_vcount_fwd, route_lx, route_ly);
    }
    /* The on-screen keyboard is a system dialog: while it is open the title's pad reads
     * nothing, and the keyboard takes the pad instead. The scripted route reaches it as the
     * held mask; a live gamepad as its press events (gui.c). The auto-START pulse never does,
     * so a headless run cannot confirm a name it did not type. The held state is tracked
     * whether or not the keyboard is open, so a button already down does not act on it. */
    uint32_t pulses = gui_pad_pulses_take();
    const uint32_t scripted_keys = s_route_state != ROUTE_OFF ? s_route_keys : 0u;
    int keyboard_took_sample = sr_osk_overlay_active();   /* open before this sample's press */
    sr_osk_overlay_pad(scripted_keys, pulses);
    /* The message dialog and the savedata list in the window (#3389, dialog_ui.h) are system
     * dialogs too and take the pad the same way (the flow is pataport's). The utility slot
     * lets one dialog run at a time, so one press cannot answer two. */
    const int dialog_took_sample = sr_dialog_ui_active();
    sr_dialog_ui_pad(scripted_keys, pulses);
    if (sr_dialog_ui_msg_scrolls()) {
        /* A long message moves with the stick too (#5931), also in a game that reads none. */
        uint8_t stick_x = lx, stick_y = ly;
        if (route_stick) stick_y = route_ly;
        else if (s_ctrl_sampling_mode != 1u && gui_on()) gui_analog(&stick_x, &stick_y);
        sr_dialog_ui_scroll_held(buttons, stick_y);
    }
    /* The keyboard owns every sample taken while it is open, including the one whose press
     * confirms or cancels it: that press closed the dialog and must not reach the title as a
     * START or CIRCLE. Masking the pad while the keyboard is open is a project choice, not yet
     * measured on hardware. A button still held when the dialog closes stays the dialog's until
     * it is released (#5246): the title read nothing while the dialog was open, so the held
     * button would reach it as a new press. Assumed, not measured: on a PSP the title keeps
     * reading the pad under a utility dialog, so a button held across the close is no new press. */
    keyboard_took_sample = keyboard_took_sample || dialog_took_sample || sr_osk_overlay_active() ||
                           sr_dialog_ui_active();
    if (keyboard_took_sample) {
        s_ctrl_dialog_held = buttons;
        buttons = 0u;
    } else {
        s_ctrl_dialog_held &= buttons;
        buttons &= ~s_ctrl_dialog_held;
    }
    /* Late pad sampling (ace.h): a button pulse a refresh consumed into the previous sample, which
     * no guest call was handed, would without the part still be pending here, so this sample
     * carries it, and keeps it as a tap if it is refreshed in turn. 0 unless a refresh ran. */
    uint32_t refresh_taps = keyboard_took_sample ? 0u : ctrl_unread_refresh_taps();
    if (refresh_taps && s_ctrl_sampling_cycle) {
        /* A due cycle sample already takes the refreshed input. Carry only what remains
         * pending after it latches. */
        ctrl_cycle_catch_up();
        refresh_taps = ctrl_unread_refresh_taps();
    }
    buttons |= refresh_taps;
    /* So does a tap no guest call was handed yet: every sample of a catch-up has it (#5637). */
    if (keyboard_took_sample) ctrl_taps_drop();
    const uint32_t unread_taps = ctrl_unread_taps();
    buttons |= unread_taps;
    /* The sample is final here: SR_RECORD writes it down and SR_REPLAY hands back the recorded
     * one, before anything below reads it (replay_checkpoint.h). */
    if (sr_replay_pad_sample(&buttons, &lx, &ly, &keyboard_took_sample)) remapped = 0;
    sched_auto_load_input(live_input || buttons || lx != 128u || ly != 128u ||
                          (route_stick && (route_lx != 128u || route_ly != 128u)) ||
                          keyboard_took_sample || pulses);
    /* A line per change of what the guest is handed, the stick included: padscript_from_log
     * rebuilds a replay from these lines, so a stick that moved with no button change has to
     * appear here, or the replay would hold the stick where the last button left it. */
    if (hle_inlog_on()) {
        static uint32_t previous;
        static uint8_t previous_lx = 128u, previous_ly = 128u;
        if (buttons != previous || lx != previous_lx || ly != previous_ly) {
            fprintf(stderr, "ctrl_latch: vcount=%u buttons 0x%04x -> 0x%04x lx=%u ly=%u\n",
                    s_vcount_fwd, previous, buttons, lx, ly);
            previous = buttons;
            previous_lx = lx;
            previous_ly = ly;
        }
    }
    uint32_t input_id = sr_input_latch(&s_input);
    /* The on-screen keyboard reads every sample while it is open, as the system keyboard
     * polls the pad on a PSP, so a scripted press it took counts as read and the route moves
     * on; without this the route would wait for a guest read that the keyboard now holds back. */
    if (keyboard_took_sample) (void)sr_input_read(&s_input, input_id);
    /* With a sampling cycle the samples due before this VBLANK keep the previous input, and
     * the VBLANK itself latches none. */
    if (s_ctrl_sampling_cycle) ctrl_cycle_catch_up();
    s_ctrl_live = (CtrlSample){ buttons, 0u, lx, ly, input_id };
    s_ctrl_live_remapped = remapped;   /* counted when a guest sample takes it (hle_input.c) */
    /* Host-side only (late pad sampling, ace.h): when the host input behind this sample was
     * polled, whether the keyboard took it, and the buttons it carries from the pulses consumed
     * here, which a refresh of this sample must keep. */
    s_ctrl_live_poll_ns = gui_on() ? gui_input_poll_ns() : sched_host_now_ns();
    s_ctrl_live_keyboard = keyboard_took_sample;
    const uint32_t new_taps = (gui_on() ? buttons & gui_consume_button_pulses() : 0u) | refresh_taps;
    s_ctrl_live_taps = new_taps | unread_taps;
    ctrl_taps_latched(new_taps, sched_vblank_more_owed());
    if (s_ctrl_sampling_cycle) return;
    /* Stamped with the low 32 bits of the guest microsecond clock at latch. */
    ctrl_push(&s_ctrl_live, (uint32_t)sched_vtime_us());
    sched_wake(CTRL_WAIT_OBJ);
}
uint32_t s_framebuf = 0x04000000u, s_vcount = 0;

/* Number of no-frame watchdog observations emitted (see sr_vblank_tick). The
 * threshold alone is a NO-NEW-FLIP observation, not a hang verdict, so this
 * counter only says how often the threshold was crossed. File-local: the
 * selftest reads it through the accessor below, nothing else consumes it. */
unsigned long s_watchdog_fires = 0;

/* Test-only: restore the display statics to the values a fresh process starts
 * with.  sr_hle_init() latches once per process, so a suite that runs many
 * cases in one executable has no other way to isolate display state -- and
 * without it a case that changes the latched pixel format silently rejects the
 * next case's immediate flip.  Production never calls this. */
void sr_display_test_reset(void) {
    DisplayFrameState boot = { 0x04000000u, 512, 3 };
    s_display_active = boot;
    s_display_latched = boot;
    s_display_latched_pending = 0;
    s_display_configured = 0;
    s_framebuf = 0x04000000u;
    s_picture_probe_vcount = 0;
    memset(&s_picture_watch, 0, sizeof s_picture_watch);
}
#define GE_ENQUEUE_TRACE_THREADS 64

static GeEnqueueTraceHle s_ge_trace_hle[GE_ENQUEUE_TRACE_THREADS];
static GeEnqueueTraceCallback s_ge_trace_callback[GE_ENQUEUE_TRACE_THREADS];
uint64_t s_ge_trace_seq;

uint32_t ge_enqueue_trace_call_pc(const CpuState *s) {
    return s->r[31] >= 8u ? s->r[31] - 8u : 0u;
}

int ge_enqueue_trace_enabled(void) {
    static int enabled = -1;
    if (enabled < 0) enabled = getenv("SR_GE_ENQUEUE_TRACE") != NULL;
    return enabled;
}

GeEnqueueTraceHle *ge_enqueue_trace_hle_slot(uint32_t uid) {
    GeEnqueueTraceHle *free_slot = NULL;
    for (int i = 0; i < GE_ENQUEUE_TRACE_THREADS; i++) {
        if (s_ge_trace_hle[i].uid == uid) return &s_ge_trace_hle[i];
        if (!s_ge_trace_hle[i].uid && !free_slot) free_slot = &s_ge_trace_hle[i];
    }
    return free_slot ? free_slot : &s_ge_trace_hle[uid % GE_ENQUEUE_TRACE_THREADS];
}

GeEnqueueTraceCallback *ge_enqueue_trace_callback_slot(uint32_t uid) {
    GeEnqueueTraceCallback *free_slot = NULL;
    for (int i = 0; i < GE_ENQUEUE_TRACE_THREADS; i++) {
        if (s_ge_trace_callback[i].uid == uid) return &s_ge_trace_callback[i];
        if (!s_ge_trace_callback[i].uid && !free_slot) free_slot = &s_ge_trace_callback[i];
    }
    return free_slot ? free_slot : &s_ge_trace_callback[uid % GE_ENQUEUE_TRACE_THREADS];
}

/* Once per delivered vblank, before the controller sample is latched, so a checkpoint
 * reached on this vblank can release its press on this vblank. */
void route_tick(uint32_t v) {
    route_load_once();
    if (s_route_state == ROUTE_LEGACY && !s_route_learn) { s_route_keys = route_legacy_tick(v); return; }
    /* A finished or failed program presses nothing more. (The auto-START pulse shares the
     * player only when no route is loaded, so ROUTE_OFF must not idle it here.) */
    if (s_route_state == ROUTE_DONE || s_route_state == ROUTE_FAILED) sr_input_idle(&s_input);
    if (s_route_state != ROUTE_RUNNING && !s_route_learn) { s_route_keys = 0; return; }

    uint8_t sig[ROUTE_SIG_MAX];
    const uint8_t *observed = NULL;
    /* Which steps need to see the screen, stated as "everything except the ones that do
     * not". A step that needs an observation and never gets one cannot make progress and
     * only reveals itself at its timeout, so the default is deliberately to sample: adding
     * a new state-gated step must not be able to silently disable its own observations. */
    int pending = 0;
    if (s_route_state == ROUTE_RUNNING && s_route_pc < s_route_nsteps) {
        int op = s_route_prog[s_route_pc].op;
        /* WAIT_NID is the one gated step that watches the guest rather than the screen, so it
         * needs no signature: sampling the framebuffer for it would cost the observer's ~20%
         * of vblank rate (measured) to learn nothing. */
        pending = !(op == ROUTE_OP_PRESS || op == ROUTE_OP_DELAY || op == ROUTE_OP_END ||
                    op == ROUTE_OP_NID || op == ROUTE_OP_UNTIL_NID);
    }
    /* Elapsed-delivered-VCOUNT cadence (#109 reconstruction): delivered VCOUNT is
     * elapsed-period accounting and may jump over every exact residue of
     * SAMPLE_EVERY, so sampling only when v % SAMPLE_EVERY == 0 could starve a
     * pending route of its whole observation budget despite valid frame
     * delivery. Instead: the FIRST pending attempt samples immediately, and
     * every later attempt whose unsigned elapsed VCOUNT reached SAMPLE_EVERY
     * samples again. The due attempt is recorded BEFORE framebuffer readback so
     * failed coherence/readback attempts stay cadence-bounded instead of
     * retrying every vblank. */
    int due = !s_route_have_attempt ||
              (uint32_t)(v - s_route_last_attempt) >= (uint32_t)s_route_sample_every;
    if ((pending || s_route_learn) && due) {
        s_route_last_attempt = v;
        s_route_have_attempt = 1;
        if (route_sample(sig)) {
            observed = sig;
            if (s_route_learn) route_learn_emit(v, sig);
        }
    }
    s_route_keys = s_route_state == ROUTE_LEGACY ? route_legacy_tick(v) : sr_route_step(v, observed);
}

#ifdef SR_HLE_THREAD_SELFTEST
/* Selftest-only entry into the real route_tick path: lets the executable
 * regression drive production sampling/cadence/state-machine behavior without
 * a scheduler, a title, or a GPU. Production builds compile none of this. */
void sr_route_test_tick(uint32_t v) { route_tick(v); }
/* Feed the import ring exactly as sr_syscall() does, gate included, and resolve a route's
 * name-or-hex token through the production resolver. A step that waits on a guest event is
 * only trustworthy if the observation it reads is the one the dispatcher writes. */
void sr_route_test_import(uint32_t nid) { if (s_route_watch_nid) route_note_nid(nid); }
uint32_t sr_route_test_nid(const char *tok) {
    uint32_t nid = 0;
    return route_nid_from_token(tok, &nid) == 0 ? nid : 0u;
}
/* Read-only view of the cadence bookkeeping: whether an attempt was recorded
 * and which delivered VCOUNT it holds. Pins the record-BEFORE-readback order
 * (a failed readback must still consume its cadence slot). */
int sr_route_test_cadence_state(uint32_t *last_attempt) {
    if (last_attempt) *last_attempt = s_route_last_attempt;
    return s_route_have_attempt;
}
#endif

void vramdump_note_vblank(uint32_t vcount) {
    vramdump_init_once();
    if (!s_vramdump_count) return;
    for (unsigned i = 0; i < s_vramdump_count; i++) {
        unsigned bit = 1u << i;
        if (!(s_vramdump_done & bit) && s_vramdump_vblanks[i] < vcount) {
            s_vramdump_done |= bit;
            fprintf(stderr, "VRAMDUMP vblank=%u NOT_CAPTURED (no frame was presented at that vblank)\n",
                    s_vramdump_vblanks[i]);
        }
    }
}

/* Called once per delivered VBLANK... */
void sr_ctrl_sample(void);

/* Guest-visible VCOUNT advances by elapsed display periods at scheduler
 * source-latch boundaries, decoupled from VBLANK service -- it is not the count
 * of delivered/serviced VBLANK episodes.  Reads remain observational: this is
 * deliberately not described as a strictly free-running register.  The source
 * latch advances the counter by the number of periods it just coalesced.
 * deliver_vblank() keeps calling sr_vblank_tick() exactly once per serviced
 * event; that service path must not also increment VCOUNT or a coalesced burst
 * would be double-counted. */
void sr_display_advance_vcount(uint32_t elapsed_periods) {
    s_vcount += elapsed_periods;
    s_vcount_fwd = s_vcount;
}
uint32_t sr_display_vcount(void) { return s_vcount; }

/* SR_SAMPLE_SPEC=<file>: a per-vblank record of guest state, for timing comparisons such as
 * an authentic run against an enhancement build of the same scripted route
 * (docs/DEBUGGING.md, "Sampling guest state per vblank"). Each spec line is
 * `<label> <type> <address> [<offset>...]`: start at <address>, and for each <offset> read the
 * guest word there as a pointer and add <offset>. <type> is u8, s8, u16, s16, u32, s32 or f32.
 * At the end of every serviced vblank one CSV row `vblank,<value>...` is appended to
 * SR_SAMPLE_OUT (default samples.csv); a value is left empty when any of its reads leaves
 * readable guest memory or touches VRAM, which could make the renderer read the GPU back. A spec the reader cannot use stops the run before it starts. Unset,
 * nothing is read or written. */
enum { HLE_SAMPLE_MAX = 32, HLE_SAMPLE_MAX_OFFSETS = 6 };
typedef struct {
    char label[48];
    char type[4];
    uint32_t base;
    uint32_t offsets[HLE_SAMPLE_MAX_OFFSETS];
    int offset_count;
} HleStateSample;
static HleStateSample s_samples[HLE_SAMPLE_MAX];
static int s_sample_count = -1;
static FILE *s_sample_out;

static void hle_state_sample_refuse(const char *path, int line, const char *why) {
    fprintf(stderr, "SR_SAMPLE_SPEC: %s line %d: %s; the run stops here\n", path, line, why);
    sr_run_end(2, "sample_spec_refused", "SR_SAMPLE_SPEC was refused");
}

static void hle_state_sample_init(void) {
    s_sample_count = 0;
    const char *path = getenv("SR_SAMPLE_SPEC");
    if (!path || !path[0]) return;
    FILE *spec = fopen(path, "r");
    if (!spec) hle_state_sample_refuse(path, 0, "cannot be read");
    char text[512];
    int line = 0;
    while (fgets(text, sizeof(text), spec)) {
        line++;
        char *hash = strchr(text, '#');
        if (hash) *hash = '\0';
        /* Exactly room for label, type, address and HLE_SAMPLE_MAX_OFFSETS offsets, so one more
         * token is refused before values[] and offsets[] could be written past their ends. */
        char *tokens[3 + HLE_SAMPLE_MAX_OFFSETS];
        int n = 0;
        for (char *t = strtok(text, " \t\r\n"); t; t = strtok(NULL, " \t\r\n")) {
            if (n == (int)(sizeof(tokens) / sizeof(tokens[0]))) hle_state_sample_refuse(path, line, "too many offsets");
            tokens[n++] = t;
        }
        if (n == 0) continue;
        if (n < 3) hle_state_sample_refuse(path, line, "expected <label> <type> <address> [<offset>...]");
        if (s_sample_count == HLE_SAMPLE_MAX) hle_state_sample_refuse(path, line, "more than 32 samples");
        HleStateSample *sample = &s_samples[s_sample_count];
        if (strlen(tokens[0]) >= sizeof(sample->label)) hle_state_sample_refuse(path, line, "label too long");
        for (const char *c = tokens[0]; *c; c++)
            if (!((*c >= 'A' && *c <= 'Z') || (*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') ||
                  *c == '_' || *c == '.'))
                hle_state_sample_refuse(path, line, "label must be [A-Za-z0-9_.]");
        static const char *const types[] = {"u8", "s8", "u16", "s16", "u32", "s32", "f32"};
        int known = 0;
        for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++) known |= strcmp(tokens[1], types[i]) == 0;
        if (!known) hle_state_sample_refuse(path, line, "unknown type");
        uint32_t values[1 + HLE_SAMPLE_MAX_OFFSETS];
        for (int i = 2; i < n; i++) {
            char *end = NULL;
            unsigned long long v = strtoull(tokens[i], &end, 0);
            if (!end || *end || v > UINT32_MAX) hle_state_sample_refuse(path, line, "bad address or offset");
            values[i - 2] = (uint32_t)v;
        }
        snprintf(sample->label, sizeof(sample->label), "%s", tokens[0]);
        snprintf(sample->type, sizeof(sample->type), "%s", tokens[1]);
        sample->base = values[0];
        sample->offset_count = n - 3;
        for (int i = 0; i < sample->offset_count; i++) sample->offsets[i] = values[1 + i];
        s_sample_count++;
    }
    fclose(spec);
    if (s_sample_count == 0) hle_state_sample_refuse(path, line, "names no samples");
    const char *out = getenv("SR_SAMPLE_OUT");
    if (!out || !out[0]) out = "samples.csv";
    s_sample_out = fopen(out, "w");
    if (!s_sample_out) hle_state_sample_refuse(out, 0, "SR_SAMPLE_OUT cannot be written");
    fputs("vblank", s_sample_out);
    for (int i = 0; i < s_sample_count; i++) fprintf(s_sample_out, ",%s", s_samples[i].label);
    fputc('\n', s_sample_out);
}

void hle_state_sample_vblank(uint32_t vcount) {
    if (s_sample_count < 0) hle_state_sample_init();
    if (!s_sample_out) return;
    fprintf(s_sample_out, "%u", vcount);
    for (int i = 0; i < s_sample_count; i++) {
        const HleStateSample *sample = &s_samples[i];
        uint32_t addr = sample->base;
        int ok = 1;
        for (int k = 0; ok && k < sample->offset_count; k++) {
            ok = sr_guest_span_readable(addr, 4u) && !sr_vram_cpu_span_touches(addr, 4u);
            if (ok) addr = MEM_R32(addr) + sample->offsets[k];
        }
        uint32_t width = sample->type[1] == '8' ? 1u : sample->type[1] == '1' ? 2u : 4u;
        if (!ok || !sr_guest_span_readable(addr, width) || sr_vram_cpu_span_touches(addr, width)) {
            fputc(',', s_sample_out);
            continue;
        }
        if (strcmp(sample->type, "u8") == 0) fprintf(s_sample_out, ",%u", (unsigned)MEM_R8(addr));
        else if (strcmp(sample->type, "s8") == 0) fprintf(s_sample_out, ",%d", (int)(int8_t)MEM_R8(addr));
        else if (strcmp(sample->type, "u16") == 0) fprintf(s_sample_out, ",%u", (unsigned)MEM_R16(addr));
        else if (strcmp(sample->type, "s16") == 0) fprintf(s_sample_out, ",%d", (int)(int16_t)MEM_R16(addr));
        else if (strcmp(sample->type, "u32") == 0) fprintf(s_sample_out, ",%u", (unsigned)MEM_R32(addr));
        else if (strcmp(sample->type, "s32") == 0) fprintf(s_sample_out, ",%d", (int)(int32_t)MEM_R32(addr));
        else {
            uint32_t bits = MEM_R32(addr);
            float f;
            memcpy(&f, &bits, sizeof(f));
            fprintf(s_sample_out, ",%.9g", (double)f);
        }
    }
    fputc('\n', s_sample_out);
}

void hle_state_sample_close(void) {
    if (s_sample_out) {
        fclose(s_sample_out);
        s_sample_out = NULL;
    }
}

/* SR_DEBUG_COMMANDS=<file>: read-only debug commands for a running game (#2809,
 * docs/DEBUGGING.md, "Looking at guest memory while the game runs"). The file is read as it
 * grows: each complete line added to it runs once, at the end of the next serviced vblank. No
 * command writes guest state. Results go to logs/debug_commands.txt and dumps to
 * logs/debug-<name>.bin, never to stderr, because a game's log can reach a problem report and
 * guest memory must not. A command that cannot run says why there and the run goes on. Unset,
 * nothing is read or written. */
enum { HLE_DEBUG_LINE_MAX = 256, HLE_DEBUG_TOKENS = 6, HLE_DEBUG_SHOWN = 32 };
#define HLE_DEBUG_LOG "logs/debug_commands.txt"
typedef struct {
    char name[4];
    uint32_t width;
    double min, max;
} HleDebugType;
static const HleDebugType s_debug_types[] = {
    {"u8", 1u, 0.0, 255.0},          {"s8", 1u, -128.0, 127.0},
    {"u16", 2u, 0.0, 65535.0},       {"s16", 2u, -32768.0, 32767.0},
    {"u32", 4u, 0.0, 4294967295.0},  {"s32", 4u, -2147483648.0, 2147483647.0},
    {"f32", 4u, -FLT_MAX, FLT_MAX},
};
static struct {
    int state;                 /* 0 not configured, 1 reading, -1 off */
    const char *path;
    FILE *log;
    long offset;               /* bytes of the command file already read */
    char line[HLE_DEBUG_LINE_MAX];
    size_t length;
    int unusable;              /* the line being read is too long or not plain ASCII */
    /* The last find: the values it saw and one bit per value that still matches. */
    const HleDebugType *type;
    uint32_t start, count;
    uint8_t *seen, *matches;
} s_debug_cmd;

/* Every type is exact in a double. Guest memory is little-endian on every host. */
static double debug_value(const HleDebugType *type, const uint8_t *bytes) {
    uint32_t raw = 0u;
    for (uint32_t i = 0; i < type->width; i++) raw |= (uint32_t)bytes[i] << (8u * i);
    if (type->name[0] == 'f') {
        float value;
        memcpy(&value, &raw, sizeof value);
        return (double)value;
    }
    if (type->name[0] == 'u') return (double)raw;
    return type->width == 1u ? (double)(int8_t)raw
         : type->width == 2u ? (double)(int16_t)raw : (double)(int32_t)raw;
}

static int debug_number(const char *text, uint32_t *out) {
    char *end = NULL;
    errno = 0;
    unsigned long long value = strtoull(text, &end, 0);
    if (text[0] < '0' || text[0] > '9' || *end || errno || value > UINT32_MAX) return 0;
    *out = (uint32_t)value;
    return 1;
}

static int debug_typed_value(const HleDebugType *type, const char *text, double *out) {
    char *end = NULL;
    double value;
    errno = 0;
    if (type->name[0] == 'f') {
        value = strtod(text, &end);
        if (value >= type->min && value <= type->max) value = (double)(float)value;
    } else {
        value = (double)strtoll(text, &end, 0);
    }
    if (end == text || *end || errno || !(value >= type->min && value <= type->max)) return 0;
    *out = value;
    return 1;
}

static const HleDebugType *debug_type(const char *name) {
    for (size_t i = 0; i < sizeof s_debug_types / sizeof s_debug_types[0]; i++)
        if (strcmp(name, s_debug_types[i].name) == 0) return &s_debug_types[i];
    return NULL;
}

/* A host copy of guest bytes, or NULL after naming the reason in the log. */
static uint8_t *debug_copy(uint32_t address, uint32_t length) {
    if (length == 0u || !sr_inrange_n(address, length)) {
        fprintf(s_debug_cmd.log, "  error: 0x%08x to 0x%08llx is not readable guest memory\n",
                (unsigned)address, (unsigned long long)address + length);
        return NULL;
    }
    uint8_t *copy = malloc(length);
    if (!copy || !sr_guest_copy_in(copy, address, length)) {
        fprintf(s_debug_cmd.log, "  error: %u bytes could not be copied\n", (unsigned)length);
        free(copy);
        return NULL;
    }
    return copy;
}

static void debug_print_value(uint32_t address, const HleDebugType *type, const uint8_t *bytes) {
    fprintf(s_debug_cmd.log, "  0x%08x %s %.9g 0x", (unsigned)address, type->name,
            debug_value(type, bytes));
    for (uint32_t i = type->width; i > 0u; i--) fprintf(s_debug_cmd.log, "%02x", bytes[i - 1u]);
    fputc('\n', s_debug_cmd.log);
}

static void debug_find_forget(void) {
    free(s_debug_cmd.seen);
    free(s_debug_cmd.matches);
    s_debug_cmd.seen = s_debug_cmd.matches = NULL;
    s_debug_cmd.count = 0u;
}

/* Prints how many values still match and the first of them. */
static void debug_find_report(void) {
    uint32_t matches = 0u;
    const HleDebugType *type = s_debug_cmd.type;
    for (uint32_t i = 0; i < s_debug_cmd.count; i++) {
        if (!(s_debug_cmd.matches[i / 8u] >> (i % 8u) & 1u)) continue;
        if (matches++ < HLE_DEBUG_SHOWN)
            debug_print_value(s_debug_cmd.start + i * type->width, type,
                              s_debug_cmd.seen + (size_t)i * type->width);
    }
    fprintf(s_debug_cmd.log, "  matches: %u%s\n", (unsigned)matches,
            matches > HLE_DEBUG_SHOWN ? " (the first 32 are listed)" : "");
}

static const char *debug_find(char **tokens, int count) {
    const HleDebugType *type = count == 5 ? debug_type(tokens[1]) : NULL;
    uint32_t address, length;
    double wanted = 0.0;
    if (!type) return "expected find <type> <value|any> <address> <length>";
    int any = strcmp(tokens[2], "any") == 0;
    if (!any && !debug_typed_value(type, tokens[2], &wanted)) return "the value does not fit the type";
    if (!debug_number(tokens[3], &address) || !debug_number(tokens[4], &length) ||
        address % type->width || length < type->width)
        return "the address must be aligned to the type, and the length hold one value";
    length -= length % type->width;
    uint8_t *seen = debug_copy(address, length);
    if (!seen) return NULL;
    uint32_t values = length / type->width;
    uint8_t *matches = calloc(values / 8u + 1u, 1u);
    if (!matches) {
        free(seen);
        return "not enough memory";
    }
    for (uint32_t i = 0; i < values; i++)
        if (any || debug_value(type, seen + (size_t)i * type->width) == wanted)
            matches[i / 8u] |= (uint8_t)(1u << (i % 8u));
    debug_find_forget();
    s_debug_cmd.type = type;
    s_debug_cmd.start = address;
    s_debug_cmd.count = values;
    s_debug_cmd.seen = seen;
    s_debug_cmd.matches = matches;
    debug_find_report();
    return NULL;
}

/* Keeps the matches whose value now compares as asked with the value the last find or compare
 * saw, or equals the given value. */
static const char *debug_compare(char **tokens, int count) {
    enum { SAME, CHANGED, LESS, GREATER, VALUE } how;
    const HleDebugType *type = s_debug_cmd.type;
    double wanted = 0.0;
    if (count != 2) return "expected compare <same|changed|less|greater|value>";
    if (!s_debug_cmd.seen) return "nothing to compare: run find first";
    if (strcmp(tokens[1], "same") == 0) how = SAME;
    else if (strcmp(tokens[1], "changed") == 0) how = CHANGED;
    else if (strcmp(tokens[1], "less") == 0) how = LESS;
    else if (strcmp(tokens[1], "greater") == 0) how = GREATER;
    else if (debug_typed_value(type, tokens[1], &wanted)) how = VALUE;
    else return "expected compare <same|changed|less|greater|value>";
    uint8_t *now = debug_copy(s_debug_cmd.start, s_debug_cmd.count * type->width);
    if (!now) return NULL;
    for (uint32_t i = 0; i < s_debug_cmd.count; i++) {
        const uint8_t *new_bytes = now + (size_t)i * type->width;
        const uint8_t *old_bytes = s_debug_cmd.seen + (size_t)i * type->width;
        int same = memcmp(new_bytes, old_bytes, type->width) == 0;
        double value = debug_value(type, new_bytes), old = debug_value(type, old_bytes);
        int keep = how == SAME ? same : how == CHANGED ? !same
                 : how == LESS ? value < old : how == GREATER ? value > old : value == wanted;
        if (!keep) s_debug_cmd.matches[i / 8u] &= (uint8_t)~(1u << (i % 8u));
    }
    free(s_debug_cmd.seen);
    s_debug_cmd.seen = now;
    debug_find_report();
    return NULL;
}

static const char *debug_peek(char **tokens, int count) {
    const HleDebugType *type = count == 3 || count == 4 ? debug_type(tokens[1]) : NULL;
    uint32_t address, values = 1u;
    if (!type) return "expected peek <type> <address> [<count>]";
    if (!debug_number(tokens[2], &address) || address % type->width)
        return "the address must be aligned to the type";
    if (count == 4 && (!debug_number(tokens[3], &values) || values == 0u || values > 256u))
        return "the count must be 1 to 256";
    uint8_t *bytes = debug_copy(address, values * type->width);
    if (!bytes) return NULL;
    for (uint32_t i = 0; i < values; i++)
        debug_print_value(address + i * type->width, type, bytes + (size_t)i * type->width);
    free(bytes);
    return NULL;
}

static const char *debug_dump(char **tokens, int count) {
    uint32_t address, length;
    char path[96];
    if (count != 4 || !debug_number(tokens[1], &address) || !debug_number(tokens[2], &length))
        return "expected dump <address> <length> <name>";
    /* The name is one file name in the logs folder, whatever the command says. */
    size_t named = strspn(tokens[3], "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-");
    if (tokens[3][named] || named > 48u) return "the name may hold only letters, digits, - and _ (at most 48)";
    snprintf(path, sizeof path, "logs/debug-%s.bin", tokens[3]);
    FILE *out = fopen(path, "rb");
    if (out) {
        fclose(out);
        return "that dump exists already; choose another name";
    }
    uint8_t *bytes = debug_copy(address, length);
    if (!bytes) return NULL;
    out = fopen(path, "wb");
    int written = out && fwrite(bytes, 1, length, out) == length;
    if (out && fclose(out) != 0) written = 0;
    free(bytes);
    if (!written) return "the dump could not be written";
    fprintf(s_debug_cmd.log, "  wrote %u bytes to %s\n", (unsigned)length, path);
    return NULL;
}

static const char *debug_watch(char **tokens, int count) {
    uint32_t address, length;
    if (count != 3 || !debug_number(tokens[1], &address) || !debug_number(tokens[2], &length))
        return "expected watch <address> <length>";
    int moved = sr_watch_repoint(address, length);
    if (moved == 0) return "no watch is armed: start the run with SR_WATCH";
    if (moved == -2) return "SR_FLIGHT records the watch, and a recording holds one range";
    if (moved < 0) return "the watch cannot hold that range";
    fprintf(s_debug_cmd.log, "  the watch covers 0x%08x to 0x%08llx\n", (unsigned)address,
            (unsigned long long)address + length);
    return NULL;
}

static void debug_run_line(uint32_t vcount) {
    static const struct {
        const char *name;
        const char *(*run)(char **tokens, int count);
    } commands[] = {{"find", debug_find}, {"compare", debug_compare}, {"peek", debug_peek},
                    {"dump", debug_dump}, {"watch", debug_watch}};
    const char *error = "unknown command; expected find, compare, peek, dump or watch";
    char *tokens[HLE_DEBUG_TOKENS];
    int count = 0;
    s_debug_cmd.line[s_debug_cmd.length] = '\0';
    if (s_debug_cmd.unusable) {
        fprintf(s_debug_cmd.log, "vblank %u: a line was not run\n", (unsigned)vcount);
        error = "it is longer than 255 characters or not plain ASCII text";
    } else {
        char *hash = strchr(s_debug_cmd.line, '#');
        if (hash) *hash = '\0';
        if (!s_debug_cmd.line[strspn(s_debug_cmd.line, " \t")]) return;
        fprintf(s_debug_cmd.log, "vblank %u: %s\n", (unsigned)vcount, s_debug_cmd.line);
        for (char *t = strtok(s_debug_cmd.line, " \t"); t && count < HLE_DEBUG_TOKENS;
             t = strtok(NULL, " \t"))
            tokens[count++] = t;
        for (size_t i = 0; i < sizeof commands / sizeof commands[0]; i++)
            if (strcmp(tokens[0], commands[i].name) == 0) error = commands[i].run(tokens, count);
    }
    if (error) fprintf(s_debug_cmd.log, "  error: %s\n", error);
    fflush(s_debug_cmd.log);
}

static void debug_commands_open(void) {
    s_debug_cmd.state = -1;
    const char *path = getenv("SR_DEBUG_COMMANDS");
    if (!path || !path[0]) return;
    const char *why = NULL;
    FILE *in = fopen(path, "rb");
    if (in) fclose(in);
    else why = "the command file cannot be read";
    if (!why && (!nk_platform_mkdir_p("logs") || !(s_debug_cmd.log = fopen(HLE_DEBUG_LOG, "w"))))
        why = HLE_DEBUG_LOG " cannot be written";
    if (why) {
        fprintf(stderr, "SR_DEBUG_COMMANDS: %s; the run stops here\n", why);
        sr_run_end(2, "debug_commands_refused", "SR_DEBUG_COMMANDS was refused");
    }
    s_debug_cmd.path = path;
    s_debug_cmd.state = 1;
    fprintf(stderr, "SR_DEBUG_COMMANDS: reading commands; results go to " HLE_DEBUG_LOG "\n");
}

void hle_debug_commands_vblank(uint32_t vcount) {
    if (s_debug_cmd.state == 0) debug_commands_open();
    if (s_debug_cmd.state < 0) return;
    /* Opened anew each time, so a buffer never answers for a file that was replaced. One that
     * cannot be opened now, say while an editor saves it, is read at a later vblank. */
    FILE *in = fopen(s_debug_cmd.path, "rb");
    if (!in) return;
    long size = fseek(in, 0, SEEK_END) == 0 ? ftell(in) : -1;
    if (size >= 0 && size < s_debug_cmd.offset) {   /* shorter than what was read: a new file */
        s_debug_cmd.offset = 0;
        s_debug_cmd.length = 0u;
        s_debug_cmd.unusable = 0;
    }
    if (size > s_debug_cmd.offset && fseek(in, s_debug_cmd.offset, SEEK_SET) == 0) {
        int ch;
        while (s_debug_cmd.offset < size && (ch = getc(in)) != EOF) {
            s_debug_cmd.offset++;
            if (ch == '\n') {
                debug_run_line(vcount);
                s_debug_cmd.length = 0u;
                s_debug_cmd.unusable = 0;
            } else if (ch == '\r') {
                continue;
            } else if (((ch >= 0x20 && ch < 0x7f) || ch == '\t') &&
                       s_debug_cmd.length + 1u < sizeof s_debug_cmd.line) {
                s_debug_cmd.line[s_debug_cmd.length++] = (char)ch;
            } else {
                s_debug_cmd.unusable = 1;
            }
        }
    }
    fclose(in);
}

/* 60 FPS logic speed (docs/ENHANCEMENT_CONTRACT.md section 9.5). An enhancement build with
 * the toggle on registers its logic-update counter. Every 60 guest VBLANKs (about a second at normal
 * speed, a third of one in fast forward) the runtime counts the updates of that window: logic that
 * runs but stays under 57 for three windows in a row plays slower than the original game (its
 * per-update steps were halved), so it is reported on stderr and through
 * sr_enhancement_logic_slowed() for the presenter to show. The game falls behind its own VBLANKs,
 * not the host's clock, so this is no rate per real second (#4293). A window with no update at all
 * (a load, a pause) is not a slowdown and clears the state. */
enum { HLE_ENH_WINDOW = 60, HLE_ENH_SLOW_BELOW = 57, HLE_ENH_SLOW_WINDOWS = 3 };
static const volatile uint32_t *s_enh_updates;
#ifdef SR_SDL3VK
/* Guest thread only. Data-only timing packages register a counter too, but never begin
 * an update. Only the generated boundary proves that this counter measures updates. */
static int s_enh_boundary_seen;
/* The HUD's count is wider than the generated 32-bit counter, so it never falls back to zero
 * when the counter wraps within one program. s_enh_hud_last is the counter at the last
 * observation; the generator adds exactly one right before each boundary call. */
static uint64_t s_enh_hud_total;
static uint32_t s_enh_hud_last;
#endif
static uint32_t s_enh_updates_last;
static uint32_t s_enh_vblank_mark;
static uint32_t s_enh_slow_windows;
static atomic_uint s_enh_slow_rate;   /* updates per 60 VBLANKs while slowed, else 0 */

/* Late pad sampling (docs/ENHANCEMENT_CONTRACT.md section 11.3.9, ace.h). The generated update
 * boundary calls sr_enhancement_update_begin() once per logic update while 60 FPS game logic is
 * on. Without a line that asks for pad=late (Authentic, or Enhanced or Ace without the key or
 * with pad=off) it returns at once and nothing is planned, held, refreshed or measured. With
 * pad=late the plan measures every update: from the end of the boundary to its thread's first
 * VBLANK wait (sr_enhancement_update_waits, from the scheduler or display handler), and it may hold
 * the thread in an ordinary delay, so the title's other threads run as they would while it
 * waits for the VBLANK, and when the delay ends the window is pumped and the newest pad sample,
 * which no read has been handed yet, takes the host's input of that moment.
 *
 * The refresh is for a person's input only. Under a pad script or route, SR_RECORD or
 * SR_REPLAY, the headless START pulse, a sampling cycle, the on-screen keyboard (also the sample
 * whose press closed it), with no window or with a pause requested, the sample keeps what the
 * VBLANK latched. Those are checked before the hold too: where no refresh can follow, the
 * update is not held at all, so a scripted run keeps the timing it has with the part off. */
static uint32_t s_pad_update_uid;   /* the thread that passed the boundary; 0: no update open */
static uint64_t s_pad_update_pauses;   /* sched_pause_count() at that boundary */
static uint32_t s_pad_update_speed;    /* sched_fast_forward_speed() at that boundary */
static uint32_t s_pad_update_epoch;    /* sched_fast_forward_epoch() at that boundary */

/* Whether a refresh could take live input now: a window a person is at (gui_interactive: not
 * the offscreen sink or a headless presenter). ctrl_pulse_would_be_suppressed is the evidence
 * gate the VBLANK sample runs on these buttons, read without recording anything: false while the
 * headless START pulse owns the pad. */
static int pad_refresh_possible(void) {
    route_load_once();
    return s_route_state == ROUTE_OFF && gui_on() && gui_interactive() && sr_replay_pad_live() &&
           !sr_osk_overlay_active() && !sr_dialog_ui_active() && !sched_pause_pending() &&
           ctrl_refresh_allowed() &&
           ctrl_pulse_would_be_suppressed(gui_buttons());
}

static int pad_refresh_live(void) {
    if (!pad_refresh_possible()) return 0;
    const uint64_t polled_before = gui_input_poll_ns();
    const uint64_t pauses_before = sched_pause_count();
    gui_pump();
    /* Only a pump that polled the host input has anything to refresh with: the GDI window reads
     * its keys when it presents, not here. */
    if (gui_input_poll_ns() == polled_before) return 0;
    /* A pause inside this very pump (a window hold, #4335, counts as one): its input is from after
     * the pause, so the sample keeps what the VBLANK latched, as for a pause during the hold. */
    if (sched_pause_count() != pauses_before) return 0;
    /* The pump can take a pause request (gui.c): the sample is then left as the VBLANK latched
     * it, as sr_ctrl_sample commits none at a pause request. Then every gate again on the
     * buttons the pump read. */
    if (!pad_refresh_possible()) return 0;
    /* The sample a VBLANK latch would build from this host input: buttons, and the stick with
     * Ace's dead-zone remap (stick=<counts>) applied as the latch applies it. */
    uint32_t buttons = 0u;
    uint8_t lx = 128u, ly = 128u;
    int remapped = 0;
    const int live_input = ctrl_host_sample(&buttons, &lx, &ly, &remapped);
    const uint64_t poll_ns = gui_input_poll_ns();
    /* The pulses in these buttons go to this sample, as they would to the next one without the
     * part, and it keeps them if it is refreshed again. */
    const uint32_t taps = buttons & gui_consume_button_pulses();
    if (live_input || taps) sched_auto_load_input(1);
    if (!ctrl_refresh_newest(buttons, lx, ly, poll_ns, taps)) return 0;
    if (remapped) ctrl_refresh_note_remap();
    if (hle_inlog_on())
        fprintf(stderr, "ctrl_refresh: vcount=%u buttons 0x%04x lx=%u ly=%u\n", s_vcount_fwd,
                s_ctrl_live.btn, lx, ly);
    return 1;
}

void sr_enhancement_update_begin(void) {
#ifdef SR_SDL3VK
    /* Generated code just incremented the registered counter, even without late pad sampling. */
    if (g_timing_package_on && s_enh_updates) {
        const uint32_t now = *s_enh_updates;
        /* One step, UINT32_MAX -> 0 included, is one more update. Any other change was written
         * outside the boundary, a genuine reset, and is shown as it is. */
        if (s_enh_boundary_seen && now == s_enh_hud_last + 1u) s_enh_hud_total++;
        else if (!s_enh_boundary_seen || now != s_enh_hud_last) s_enh_hud_total = now;
        s_enh_hud_last = now;
        s_enh_boundary_seen = 1;
        sr_perf_hud_publish_updates(1, s_enh_hud_total);
    }
#endif
    /* Before a late pad hold: a VBLANK the hold runs across is one this update crossed. */
    if (sr_perf_enabled) sr_perf_update_begin(sched_current_uid());
    if (!ace_pad_requested()) return;
    AcePadPlan *plan = ace_pad_plan();
    const int late = ace_effective()->pad != 0;
    if (late) ace_confirm(ACE_FEATURE_PAD);   /* the title's boundary runs */
    const uint32_t uid = sched_current_uid();
    /* A delay is an ordinary thread wait: only where the thread could wait anyway, and only
     * where a refresh could follow it. Not in fast forward, where guest time (the delay's
     * clock) runs ahead of the host time the plan measures, so a hold would end at no
     * predictable point of the period. Not inside the COSIM guest lane, where a fiber switch
     * is a stop (sched.c). */
    const int can_wait = late && uid != 0u && sched_wait_permitted() && !sched_is_intr_context() &&
                         !sr_tail_transfer.pending && !sched_pause_pending() && !sched_fast_forward_on() &&
                         !sr_guest_lane_hold.held && pad_refresh_possible();
    uint64_t now = sched_host_now_ns();
    const uint64_t hold = ace_pad_plan_begin(plan, now, sched_vblank_deadline_ns(), sched_vblank_period_ns(),
                                             can_wait);
    s_pad_update_uid = uid ? uid : UINT32_MAX;
    const uint64_t pauses = sched_pause_count();   /* this update's own: another thread's boundary
                                                  * may overwrite s_pad_update_pauses during the hold */
    s_pad_update_pauses = pauses;
    s_pad_update_speed = sched_fast_forward_speed();
    s_pad_update_epoch = sched_fast_forward_epoch();
    if (hold >= 1000u) {
        sched_delay_current(hold / 1000u);
        /* A pause that opened and closed during the hold leaves the sample as latched: its input
         * would be from after the pause, in a sample stamped before it. */
        if (sched_pause_count() == pauses && pad_refresh_live()) plan->refreshed++;
        now = sched_host_now_ns();
    }
    ace_pad_plan_release(plan, now);
}

void sr_enhancement_update_waits(void) {
    if (!ace_pad_requested() || !s_pad_update_uid) return;
    const uint32_t uid = sched_current_uid();
    if ((uid ? uid : UINT32_MAX) != s_pad_update_uid) return;
    s_pad_update_uid = 0u;
    /* A pause, or a change of speed (fast forward on or off, or both in turn: a return to a fast
     * speed is a new epoch), between the boundary and this wait moved the VBLANK schedule under
     * the update: its host time is neither its cost nor a miss of
     * the deadline it had, so the plan drops it (ace_pad_plan_interrupt) and keeps its costs,
     * back-off and margin as they were. */
    if (sched_pause_count() != s_pad_update_pauses || sched_fast_forward_speed() != s_pad_update_speed ||
        sched_fast_forward_epoch() != s_pad_update_epoch) {
        ace_pad_plan_interrupt(ace_pad_plan());
        return;
    }
    (void)ace_pad_plan_wait(ace_pad_plan(), sched_host_now_ns());
}

/* The logic update in which a guest call was last handed a new button press (contract section
 * 9.2, runs_on_press). Host state only: nothing the guest reads changes. */
static uint32_t s_enh_press_update;
static int s_enh_press_seen;

void sr_enhancement_pad_press_handed(void) {
    if (!s_enh_updates) return;
    s_enh_press_update = *s_enh_updates;
    s_enh_press_seen = 1;
}

int sr_enhancement_pad_press(void) {
    return s_enh_press_seen && s_enh_updates && s_enh_press_update == *s_enh_updates;
}

void sr_enhancement_register_updates(const volatile uint32_t *counter) {
    s_enh_press_seen = 0;
#ifdef SR_SDL3VK
    /* Re-registering the same observed counter can legitimately expose a reset to zero. */
    if (counter != s_enh_updates || !g_timing_package_on) s_enh_boundary_seen = 0;
#endif
    s_enh_updates = counter;
    s_enh_updates_last = counter ? *counter : 0u;
#ifdef SR_SDL3VK
    /* Registration counts no update: an unchanged counter keeps the wider total (also after a
     * wrap), and a changed one is a genuine reset. */
    if (s_enh_boundary_seen && s_enh_updates_last != s_enh_hud_last) {
        s_enh_hud_total = s_enh_updates_last;
        s_enh_hud_last = s_enh_updates_last;
    }
    sr_perf_hud_publish_updates(s_enh_boundary_seen, s_enh_boundary_seen ? s_enh_hud_total : 0u);
#endif
    s_enh_vblank_mark = s_vcount;
    s_enh_slow_windows = 0u;
    atomic_store(&s_enh_slow_rate, 0u);
}

/* The run's boot events go through the shared writer, as driver.c's do, so the player's
 * SR_BOOT_EVENT_FILE side channel sees them too. */
static void hle_route_boot_event(const char *format, ...) {
    uint64_t timestamp_ns = sr_perf_now_ns();
    va_list args;
    va_start(args, format);
    nk_shared_boot_event_vwrite(stderr, timestamp_ns, format, args);
    va_end(args);
}

void sr_timing_package_activate(const char *package_id) {
    const char *id = package_id && package_id[0] ? package_id : "unknown";
    g_timing_package_on = 1;
    sr_flight_set_timing_package(id);
    hle_route_boot_event("BOOT_EVENT phase=timing_active package=%s", id);
}

int sr_enhancement_logic_slowed(unsigned *rate) {
    unsigned r = atomic_load(&s_enh_slow_rate);
    if (rate) *rate = r;
    return r != 0u;
}

void hle_enhancement_speed_vblank(uint32_t vcount) {
    const uint32_t vblanks = vcount - s_enh_vblank_mark;
    if (!s_enh_updates || vblanks < HLE_ENH_WINDOW) return;
    s_enh_vblank_mark = vcount;
    uint32_t now = *s_enh_updates;
    const uint32_t delta = now - s_enh_updates_last;
    s_enh_updates_last = now;
    /* A tick after a stall credits several VBLANKs at once, so the window can be longer than 60:
     * its count is scaled to 60, and stays above 0 when there was an update at all. */
    unsigned rate = (unsigned)(((uint64_t)delta * HLE_ENH_WINDOW + vblanks / 2u) / vblanks);
    if (delta && !rate) rate = 1u;
    unsigned was = atomic_load(&s_enh_slow_rate);
    if (rate > 0u && rate < HLE_ENH_SLOW_BELOW) {
        if (++s_enh_slow_windows >= HLE_ENH_SLOW_WINDOWS) {
            if (!was)
                fprintf(stderr, "ENHANCEMENT_LOGIC_SLOWED: 60 FPS logic is running at %u updates per 60 VBLANKs; "
                                "the game plays slower than the original\n", rate);
            atomic_store(&s_enh_slow_rate, rate);
        }
        return;
    }
    if (was) fprintf(stderr, "ENHANCEMENT_LOGIC_SLOWED: cleared (%u updates per 60 VBLANKs)\n", rate);
    s_enh_slow_windows = 0u;
    atomic_store(&s_enh_slow_rate, 0u);
}

/* Self-test seams: one sample row, and a reset that re-reads SR_SAMPLE_SPEC. */
void sr_hle_test_state_sample_vblank(uint32_t vcount) { hle_state_sample_vblank(vcount); }
void sr_hle_test_state_sample_reset(void) {
    hle_state_sample_close();
    s_sample_count = -1;
}
void sr_hle_test_debug_commands_vblank(uint32_t vcount) { hle_debug_commands_vblank(vcount); }
/* Forgets the command file, so the next vblank reads SR_DEBUG_COMMANDS again. */
void sr_hle_test_debug_commands_reset(void) {
    if (s_debug_cmd.log) fclose(s_debug_cmd.log);
    debug_find_forget();
    memset(&s_debug_cmd, 0, sizeof s_debug_cmd);
}
void sr_hle_test_enhancement_speed_vblank(uint32_t vcount) { hle_enhancement_speed_vblank(vcount); }
GeCallback s_ge_cb[16];

/* Every nested guest call this runtime makes -- GE callbacks here and the MPEG
 * ring-refill callback in mpeg.c -- runs on a guest stack that is NOT the
 * calling thread's own $sp.  nested_frames.c gives each a per-owner, per-depth
 * frame out of a reserved region, not one hard-coded address (0x09df8000)
 * shared by every such call, on every thread, at every depth.
 *
 * Only $sp changes here.  The zeroed CpuState, the inherited $gp, $ra = 0, the
 * 0xe4 VFPU prefix seeds and the full caller-state restore are unchanged, and
 * whether they match the PSP remains NOT_ESTABLISHED -- see the callback-ABI
 * regression in hle_thread_selftest.c, which measures what this runtime does. */
static void ge_call_guest(CpuState *s, uint32_t fn, uint32_t a0, uint32_t a1, uint32_t a2) {
    uint32_t frame_sp = 0;
    int frame = -1;
    if (!fn) { fprintf(stderr, "GE_CALL_GUEST: fn=0x0 (null, skipping)\n"); return; }
    /* Fail closed BEFORE any caller state is touched: with no frame of its own
     * there is no correct stack to hand the callee, and dispatching onto a frame
     * another owner holds is the defect this replaced. */
    if (!sr_nested_frame_acquire(sched_current_uid(), &frame_sp, &frame)) {
        /* The callback cannot run, and the guest may be waiting on what it would have done; a
         * run that carried on would hang or drop a frame with nothing to say why. Stop by name. */
        fprintf(stderr, "GE_CALL_GUEST: fn=0x%08x refused -- no nested guest-call frame "
                        "available (cur_uid=0x%x); stopping the run\n", fn, sched_current_uid());
        s->flow_kind = SR_FLOW_FATAL;
        s->flow_target = fn;
        return;
    }
    if (ge_log_on())
        fprintf(stderr, "GE_CALL_GUEST: fn=0x%08x a0=0x%08x a1=0x%08x a2=0x%08x cur_uid=0x%x sp=0x%08x\n",
                fn, a0, a1, a2, sched_current_uid(), frame_sp);
    CpuState save;
    memcpy(&save, s, sizeof(CpuState));
    int32_t save_slice = atomic_load_explicit(&sr_timeslice, memory_order_relaxed);
    memset(s, 0, sizeof(CpuState));
    s->r[4] = a0;
    s->r[5] = a1;
    s->r[6] = a2;
    s->r[28] = save.r[28];
    s->r[29] = frame_sp;
    s->r[31] = SR_HOST_RETURN_PC;
    s->vfpuCtrl[0] = 0xe4; s->vfpuCtrl[1] = 0xe4;
    s->pc = fn;
    atomic_store_explicit(&sr_timeslice, 20000, memory_order_relaxed);
    uint32_t callback_fatal_target = 0u;
    int callback_fatal = hle_dispatch_guest_scoped(
        s, fn, "GE guest callback", &callback_fatal_target);
    if (ge_log_on())
        fprintf(stderr, "GE_CALL_GUEST: fn=0x%08x returned, v0=0x%08x\n", fn, s->r[2]);
    memcpy(s, &save, sizeof(CpuState));
    if (callback_fatal) {
        s->flow_kind = SR_FLOW_FATAL;
        s->flow_target = callback_fatal_target;
    }
    /* Returning to the interrupted context ends any ll..sc window it had open. */
    sr_cpu_link_clear(s);
    atomic_store_explicit(&sr_timeslice, save_slice, memory_order_relaxed);
    (void)sr_nested_frame_release(frame);
}

#ifdef SR_HLE_THREAD_SELFTEST
/* Reach the production nested-guest-call marshalling from the executable
 * selftest.  ge_call_guest_rv() is static and its callers all need real GE or
 * MPEG state, so without this hook the only way to characterise the callback
 * ABI would be to re-implement it in the test -- which would measure the copy,
 * not the contract.  This adds no production behaviour: it is a call-through,
 * compiled only into the test executable. */
uint32_t sr_hle_test_call_guest(CpuState *s, uint32_t fn,
                                uint32_t a0, uint32_t a1, uint32_t a2) {
    return ge_call_guest_rv(s, fn, a0, a1, a2);
}
/* Reach the void-returning marshaller too: it carries its own acquire/release
 * pair, so "both wrappers isolate" is a claim the regression has to test rather
 * than infer from the one it can already call. */
void sr_hle_test_call_guest_void(CpuState *s, uint32_t fn,
                                 uint32_t a0, uint32_t a1, uint32_t a2) {
    ge_call_guest(s, fn, a0, a1, a2);
}
#endif /* SR_HLE_THREAD_SELFTEST */

/* A list with no usable finish callback is reported once per callback ID, not once per list:
 * a title that enqueues lists against an unregistered ID does so every frame, and one line per
 * list grew a log by about 85 MB an hour. Bit i is ID i; bit 16 is any ID past the table. */
static uint32_t s_ge_finish_reported;
static unsigned s_ge_finish_report_lines;

static int ge_finish_report_once(unsigned bit) {
    if (s_ge_finish_reported & (1u << bit)) return 0;
    s_ge_finish_reported |= 1u << bit;
    s_ge_finish_report_lines++;
    return 1;
}

#ifdef SR_HLE_THREAD_SELFTEST
/* Test-build-only view of the finish-callback diagnostics: the lines printed so far. */
unsigned sr_hle_test_ge_finish_reports(int reset) {
    unsigned lines = s_ge_finish_report_lines;
    if (reset) s_ge_finish_reported = 0u, s_ge_finish_report_lines = 0u;
    return lines;
}
#endif

/* PSP-GE-SIGNAL-002: an unset SDK uses the modern callback ABI. */
static int ge_old_sdk(void) {
    const uint32_t sdk = sr_sdkver_get(&g_sdk_version);
    return sdk != 0u && sdk <= 0x02000010u;
}

/* user_arg carries the third callback argument through both completion queues. */
static void ge_finish_callback_run(CpuState *s, uint32_t cbid, uint32_t finish_id, uint32_t user_arg) {
    const size_t cb_max = sizeof(s_ge_cb) / sizeof(s_ge_cb[0]);
    /* sceGeListEnQueue's callback ID is a signed int, and a negative one (the SDK's -1) is a
     * list enqueued with no callback, so there is nothing to run and nothing to report. */
    if ((int32_t)cbid < 0) return;
    if (cbid >= (uint32_t)cb_max) {
        if (ge_finish_report_once(16u))
            fprintf(stderr, "GE_FINISH_CB: cbid=%u OUT OF RANGE (max %zu) -- no guest cb "
                    "(reported once)\n", cbid, cb_max);
        return;
    }
    GeCallback *cb = &s_ge_cb[cbid];
    if (!cb->used || !cb->finish_func) {
        if (ge_finish_report_once((unsigned)cbid))
            fprintf(stderr, "GE_FINISH_CB: cbid=%u used=%d fn=0x%08x (SKIPPED - %s) "
                    "(reported once per cbid)\n",
                    cbid, cb->used, cb->finish_func, !cb->used ? "not registered" : "no function");
        return;
    }
    if (ge_log_on())
        fprintf(stderr, "GE_FINISH_CB: cbid=%u id=0x%04x fn=0x%08x arg=0x%08x\n",
                cbid, finish_id, cb->finish_func, cb->finish_arg);
    ge_call_guest(s, cb->finish_func, finish_id, cb->finish_arg, user_arg);
    if (ge_log_on())
        fprintf(stderr, "GE_FINISH_CB: callback fn=0x%08x returned\n", cb->finish_func);
}

/* Finish callbacks run one at a time on each thread. On a PSP the finish callback runs from the
 * GE driver's finish interrupt, and an interrupt handler is not entered again by its own
 * interrupt while it runs, so a list that completes while a finish callback is still running
 * has its callback run after that one returns (inferred from the interrupt model; not measured).
 * Here an enqueued list runs at once, on the enqueuing thread, so a callback that enqueues the
 * next list (a common way to chain frames) would otherwise run that list's callback inside
 * itself, one guest-call frame deeper per list, until the thread has no frame left and the
 * callback is refused.
 *
 * So the first finish callback a thread runs opens a run for that thread; completions the
 * thread raises before the run ends wait in it and run, first-in first-out, after the running
 * callback returns. The run belongs to its thread, not to the process: a callback that blocks
 * (it runs in thread context here) leaves other threads' callbacks free to run, as they did
 * before, and a thread that ends inside a callback gives its run back through
 * ge_finish_release_owner(). Each list is marked complete, and its waiters woken, before its
 * waiting callback runs; whether a PSP wakes them before or after the callback is UNMEASURED.
 *
 * Both bounds are this runtime's, not the PSP's: a run holds up to GE_LIST_MAX waiting
 * completions (a waiting completion no longer holds a list slot) and up to
 * GE_FINISH_RUNS_MAX contexts (threads, and owner 0 for interrupt or no-thread context) may be
 * inside a finish callback at once. Past either bound the run stops by name; the compatibility
 * report records the import that completed the list. */
enum { GE_FINISH_PENDING_MAX = GE_LIST_MAX, GE_FINISH_RUNS_MAX = 8 };
typedef struct {
    int active;
    uint32_t owner;
    unsigned head, count;
    struct {
        uint32_t cbid, finish_id, user_arg, gp;
    } pending[GE_FINISH_PENDING_MAX];
} GeFinishRun;
static GeFinishRun s_ge_finish_runs[GE_FINISH_RUNS_MAX];

static GeFinishRun *ge_finish_run_of(uint32_t owner) {
    for (int i = 0; i < GE_FINISH_RUNS_MAX; i++)
        if (s_ge_finish_runs[i].active && s_ge_finish_runs[i].owner == owner) return &s_ge_finish_runs[i];
    return NULL;
}

/* A list that completes while the CPU cannot take an interrupt has its finish callback run once
 * it can, not now:
 *   - While the guest holds the CPU's interrupts suspended (sceKernelCpuSuspendIntr). MEASURED on a
 *     PSP (CASE=display-ge-mask, docs/ARCHITECTURE.md): a stall-gated list released under the mask
 *     ran to its end, and its finish callback ran in 0 of 12 trials during the mask and in 12 of
 *     12 right after the resume.
 *   - While an interrupt handler runs (scheduler_service_pending()). UNMEASURED: inferred from the
 *     PSP's interrupt model, in which a handler runs with the CPU's interrupts off.
 *   - The order of a waiting completion against other interrupts owed at the same resume is
 *     UNMEASURED: this runtime runs the waiting completions after each owed VBLANK episode, so
 *     between owed VBLANKs, then as a GE interrupt ahead of any due alarm or VTimer, and again
 *     after an alarm or VTimer episode whose handler raised one (scheduler_service_pending()).
 *     When the masked window itself owes a VBLANK and none was owed before it, the alarms and
 *     VTimers due at the resume run first, one call each, as a PSP runs an alarm before that
 *     VBLANK (PSP-HLE-INTR-002); the completions still follow the VBLANK, so they come after
 *     those timers (scheduler_service_window_timers()).
 * Here the list runs at once inside sceGeListEnQueue, so without this a guest that keeps
 * interrupts off around its own GE queue bookkeeping (enqueue a list, then advance its queue) had
 * the callback run inside that bookkeeping: a callback that runs the same queue again found the
 * entry not yet consumed, enqueued it a second time and advanced the queue twice, and the entry
 * after it was never run.
 *
 * The completion waits here, first-in first-out, and the list itself is complete at once, as
 * before (its waiters are woken now). The scheduler delivers the waiting completions as a GE
 * interrupt (ge_timing_next_deadline_us reports them as due, ge_timing_service_due runs them;
 * after each owed VBLANK episode the waiting hook, ge_finish_deliver_waiting, runs them too), so
 * they run from scheduler_service_pending(), in interrupt context: at the resume, after the
 * handler that raised them returns, or at the next scheduler boundary with interrupts enabled. A
 * completion raised while its thread is inside a finish callback joins that callback's run
 * instead (ge_finish_callback_now), so it never runs inside it; a run that ends while the
 * interrupts are suspended puts its remaining completions back at the front of the wait, so they
 * too run at the resume. While completions wait, every new one waits behind them, so the
 * callbacks run in completion order. A completion the GE interrupt itself raises (the
 * SR_GE_TIMING=1 model's, from ge_timing_service_due) is that interrupt and runs at once, unless
 * completions already wait or a callback before it left the interrupts suspended. A list
 * with no callback (a negative ID) owes nothing. When a callback or handler stops the run, the
 * completions still waiting are reported and dropped, as a stopped run drops its own; a LoadExec
 * drops them too (the new program owes the old one's callbacks nothing). The bound is this
 * runtime's: past GE_LIST_MAX waiting completions the run stops by name.
 *
 * A waiting completion keeps the $gp of the context that raised it (the handler's s_gp inside
 * an interrupt handler, the thread's otherwise), and its callback runs with that $gp, as it did
 * when it ran inline there; the state it runs in is otherwise the delivering context's
 * (interrupt context, owner 0). That keeps this runtime's inline behaviour; it is not measured
 * on a PSP, whose interrupt manager may instead use a $gp recorded when the callback was
 * registered (sceGeSetCallback): inferred, not checked. A completion the SR_GE_TIMING=1 model's
 * GE interrupt raises keeps the $gp of the context that interrupt interrupted, as before this
 * wait existed. Under the mask the list reads complete at once, while the
 * SR_GE_TIMING model (hle.c, ge-timing C3) reads it drawing until its finish interrupt is
 * taken; only the masking thread or the handler itself can see the difference. */
static struct {
    uint32_t cbid, finish_id, user_arg, gp;
} s_ge_finish_masked[GE_LIST_MAX];
static unsigned s_ge_finish_masked_head, s_ge_finish_masked_count;

static int s_ge_finish_from_ge_interrupt;
/* A GE signal handler is running (1 at most), on the thread s_ge_signal_owner: see
 * ge_signal_callback_run below. */
static int s_ge_signal_depth;
static int s_ge_old_suspend;
static uint32_t s_ge_signal_owner;

int ge_finish_masked_pending(void) { return s_ge_finish_masked_count || ge_signal_masked_pending(); }

/* No GE callback runs, waits or is owed (hle_ge_state_quiet). */
int hle_ge_finish_state_quiet(void) {
    for (int i = 0; i < GE_FINISH_RUNS_MAX; i++)
        if (s_ge_finish_runs[i].active) return 0;
    return !ge_finish_masked_pending() && s_ge_signal_depth == 0 && !s_ge_finish_from_ge_interrupt;
}

/* The next ge_finish_callback() is raised by the GE finish interrupt itself (the SR_GE_TIMING=1
 * model's completion service), not by a list that ran to its end inside the guest's own call. */
void ge_finish_from_ge_interrupt(void) { s_ge_finish_from_ge_interrupt = 1; }

/* LoadExec: the replacement program owes nothing to the old one's finish callbacks. */
void ge_finish_masked_reset_for_loadexec(void) {
    if (s_ge_finish_masked_count)
        fprintf(stderr, "GE_FINISH_CB: %u waiting finish callbacks dropped at LoadExec\n",
                s_ge_finish_masked_count);
    s_ge_finish_masked_head = s_ge_finish_masked_count = 0u;
    s_ge_finish_from_ge_interrupt = 0;
}

static int ge_finish_masked_push(uint32_t cbid, uint32_t finish_id, uint32_t user_arg, uint32_t gp,
                                 int front) {
    if (s_ge_finish_masked_count == GE_LIST_MAX) {
        (void)hle_unmodelled_stop("GE finish callback",
                                  "with %d list completions already waiting for an "
                                  "interrupt to be taken has no measured result",
                                  GE_LIST_MAX);
        return 0;
    }
    unsigned slot;
    if (front) {
        s_ge_finish_masked_head = (s_ge_finish_masked_head + GE_LIST_MAX - 1u) % GE_LIST_MAX;
        slot = s_ge_finish_masked_head;
    } else {
        slot = (s_ge_finish_masked_head + s_ge_finish_masked_count) % GE_LIST_MAX;
    }
    s_ge_finish_masked[slot].cbid = cbid;
    s_ge_finish_masked[slot].finish_id = finish_id;
    s_ge_finish_masked[slot].user_arg = user_arg;
    s_ge_finish_masked[slot].gp = gp;
    s_ge_finish_masked_count++;
    return 1;
}

static void ge_finish_callback_now(CpuState *s, uint32_t cbid, uint32_t finish_id, uint32_t user_arg);

/* Run the completions that waited for an interrupt to be taken, in completion order, while the
 * CPU's interrupts stay enabled; a callback that suspends them leaves the rest waiting. */
void ge_finish_deliver_masked(CpuState *s) {
    ge_signal_deliver_masked(s);
    /* A GE interrupt handler (a signal handler) is running: when the PSP takes the finish
     * interrupt behind it is not measured, so the run stops by name instead of nesting it. */
    if (s_ge_finish_masked_count && s_ge_signal_depth && s->flow_kind != SR_FLOW_FATAL) {
        (void)hle_unmodelled_stop("GE finish callback",
                                  "delivered while a GE signal handler runs has no measured result");
        s->flow_kind = SR_FLOW_FATAL;
        s->flow_target = 0u;
    }
    while (s_ge_finish_masked_count && sched_interrupts_enabled() && s->flow_kind != SR_FLOW_FATAL) {
        unsigned head = s_ge_finish_masked_head;
        s_ge_finish_masked_head = (head + 1u) % GE_LIST_MAX;
        s_ge_finish_masked_count--;
        const uint32_t gp_save = s->r[28];
        s->r[28] = s_ge_finish_masked[head].gp;   /* the raiser's $gp, as inline */
        ge_finish_callback_now(s, s_ge_finish_masked[head].cbid, s_ge_finish_masked[head].finish_id,
                               s_ge_finish_masked[head].user_arg);
        s->r[28] = gp_save;
    }
    /* Nothing more runs once the run stops; left waiting, they would stay due for ever. */
    if (s_ge_finish_masked_count && s->flow_kind == SR_FLOW_FATAL) {
        fprintf(stderr, "GE_FINISH_CB: %u waiting finish callbacks not run: a finish callback or "
                        "handler stopped the run\n", s_ge_finish_masked_count);
        s_ge_finish_masked_count = 0u;
    }
}

#ifdef SR_HLE_THREAD_SELFTEST
/* Test-build-only: drop the waiting completions, as at boot. */
void sr_hle_test_ge_finish_masked_reset(void) {
    s_ge_finish_masked_head = s_ge_finish_masked_count = 0u;
    s_ge_finish_from_ge_interrupt = 0;
}
#endif

void ge_finish_callback(CpuState *s, uint32_t cbid, uint32_t finish_id, uint32_t user_arg) {
    if (ge_old_sdk()) user_arg = 0u;
    const int ge_interrupt = s_ge_finish_from_ge_interrupt;
    s_ge_finish_from_ge_interrupt = 0;
    if ((int32_t)cbid < 0) {
        ge_finish_callback_now(s, cbid, finish_id, user_arg);
        return;
    }
    if (s_ge_signal_depth) {
        /* A finish interrupt must not nest inside the signal handler. */
        (void)hle_unmodelled_stop("GE finish callback",
                                  "raised while a GE signal handler runs has no measured result");
        return;
    }
    const char *why = NULL;
    if (s_ge_finish_masked_count)
        why = "behind earlier waiting completions";
    else if (!ge_finish_run_of(sched_current_uid()) && !sched_interrupts_enabled())
        why = "interrupts suspended";
    else if (!ge_finish_run_of(sched_current_uid()) && sched_servicing_interrupts() && !ge_interrupt)
        why = "in a handler";
    if (why) {
        if (!ge_finish_masked_push(cbid, finish_id, user_arg, s->r[28], 0)) return;
        if (ge_log_on())
            fprintf(stderr, "GE_FINISH_CB: cbid=%u id=0x%04x waits until an interrupt can be taken "
                            "(uid=0x%x, %s)\n", cbid, finish_id, sched_current_uid(), why);
        return;
    }
    ge_finish_callback_now(s, cbid, finish_id, user_arg);
}

static void ge_finish_callback_now(CpuState *s, uint32_t cbid, uint32_t finish_id, uint32_t user_arg) {
    const uint32_t owner = sched_current_uid();
    GeFinishRun *run = ge_finish_run_of(owner);
    if (run) {
        if (run->count == GE_FINISH_PENDING_MAX) {
            (void)hle_unmodelled_stop("GE finish callback",
                                      "with %d list completions already waiting for the running "
                                      "finish callback to return has no measured result",
                                      GE_FINISH_PENDING_MAX);
            return;
        }
        unsigned tail = (run->head + run->count) % GE_FINISH_PENDING_MAX;
        run->pending[tail].cbid = cbid;
        run->pending[tail].finish_id = finish_id;
        run->pending[tail].user_arg = user_arg;
        run->pending[tail].gp = s->r[28];
        run->count++;
        if (ge_log_on())
            fprintf(stderr, "GE_FINISH_CB: cbid=%u id=0x%04x waits for the running finish callback "
                            "(uid=0x%x)\n", cbid, finish_id, owner);
        return;
    }
    for (int i = 0; i < GE_FINISH_RUNS_MAX && !run; i++)
        if (!s_ge_finish_runs[i].active) run = &s_ge_finish_runs[i];
    if (!run) {
        (void)hle_unmodelled_stop("GE finish callback",
                                  "while %d other contexts are inside finish callbacks "
                                  "has no measured result", GE_FINISH_RUNS_MAX);
        return;
    }
    run->active = 1;
    run->owner = owner;
    run->head = run->count = 0u;
    ge_finish_callback_run(s, cbid, finish_id, user_arg);
    for (;;) {
        /* A thread that ended inside the callback gave this run back, and the slot may be
         * another thread's by now; a scheduler that resumed it here must not touch the slot. */
        if (!run->active || run->owner != owner) {
            (void)hle_unmodelled_stop("GE finish callback",
                                      "returned on uid 0x%x after its thread's run was given back "
                                      "has no measured result", owner);
            return;
        }
        if (!run->count || s->flow_kind == SR_FLOW_FATAL) break;
        if (!sched_interrupts_enabled()) {
            /* The callback returned with the interrupts suspended: the rest of the run waits for
             * the resume, ahead of anything that waits already (they completed first). This
             * runtime keeps one interrupt-enable state, so a callback can leave it suspended; on a
             * PSP the return from the finish interrupt presumably restores the interrupted state
             * (inferred, UNMEASURED), and a guest that does this has no measured result. */
            while (run->count) {
                unsigned last = (run->head + run->count - 1u) % GE_FINISH_PENDING_MAX;
                if (!ge_finish_masked_push(run->pending[last].cbid, run->pending[last].finish_id,
                                           run->pending[last].user_arg, run->pending[last].gp, 1))
                    break;
                run->count--;
            }
            break;
        }
        unsigned head = run->head;
        run->head = (head + 1u) % GE_FINISH_PENDING_MAX;
        run->count--;
        const uint32_t gp_save = s->r[28];
        s->r[28] = run->pending[head].gp;
        ge_finish_callback_run(s, run->pending[head].cbid, run->pending[head].finish_id,
                               run->pending[head].user_arg);
        s->r[28] = gp_save;
    }
    if (run->count)
        fprintf(stderr, "GE_FINISH_CB: %u waiting finish callbacks not run: a finish callback "
                        "stopped the run\n", run->count);
    run->count = 0u;
    run->active = 0;
}

/* PSP-GE-SIGNAL-002: signal_func(id, signal_arg, after_end).
 * The PSP runs the handler in the GE interrupt, and a thread it readies runs only after the
 * interrupt: uofw f7b06231 (MIT, reference only, UNMEASURED) calls the signal function from the GE
 * interrupt (src/kd/ge/ge.c _sceGeListInterrupt, sceKernelCallSubIntrHandler), and its interrupt
 * manager asks for another thread's context only where the outermost interrupt returns
 * (src/kd/interruptman/start.S, the hook at mod_0400). The finish callback of the same interrupt
 * gets the interrupt-context code from a GE wait on a PSP (pspautotests tests/gpu/ge/intrsuspend).
 * Here it runs on the host stack of the thread that ran the list, but as an interrupt episode
 * (sched_interrupt_handler_enter): no thread switch and no other interrupt before it returns, and a
 * call that would wait is refused as in any interrupt handler (hle.c hle_wait_refused).
 * The queue holds a masked signal until resume. Nested callbacks still stop by name. */
int ge_signal_handler_running(void) { return s_ge_signal_depth != 0; }
int ge_signal_old_suspend(void) { return s_ge_signal_depth && s_ge_old_suspend; }

/* 1 when the caller is inside an interrupt handler as a PSP counts one: an interrupt episode, or a
 * GE finish or signal handler, which a PSP runs in the GE interrupt and this runtime runs on the
 * thread that ran the list. The records: a finish handler waits for the CPU's interrupts
 * (display-ge-mask, docs/ARCHITECTURE.md) and gets the interrupt-context code 0x80020064 from both
 * GE waits (pspautotests tests/gpu/ge/intrsuspend, as read in the review of issue #5681). That a
 * signal handler counts too is inferred: the GE driver calls it from the same interrupt. Another
 * thread that runs while such a handler blocks is not inside it. */
int hle_in_interrupt_handler(void) {
    const uint32_t uid = sched_current_uid();
    return sched_servicing_interrupts() || ge_finish_run_of(uid) != NULL ||
           (s_ge_signal_depth && s_ge_signal_owner == uid);
}

static int s_ge_signal_from_ge_interrupt;
void ge_signal_from_ge_interrupt(void) { s_ge_signal_from_ge_interrupt = 1; }

int ge_signal_callback_run(CpuState *s, uint32_t cbid, uint32_t behaviour, uint32_t id, uint32_t a2) {
    const int ge_interrupt = s_ge_signal_from_ge_interrupt;
    s_ge_signal_from_ge_interrupt = 0;
    if (ge_old_sdk()) a2 = 0u;
    const char *name = behaviour == 1u ? "GE SIGNAL HANDLER_SUSPEND" :
                       behaviour == 2u ? "GE SIGNAL HANDLER_CONTINUE" : "GE SIGNAL HANDLER_PAUSE";
    const size_t cb_max = sizeof(s_ge_cb) / sizeof(s_ge_cb[0]);
    const uint32_t owner = sched_current_uid();
    const char *why = NULL;
    if ((int32_t)cbid < 0 || cbid >= (uint32_t)cb_max || !s_ge_cb[cbid].used || !s_ge_cb[cbid].signal_func)
        why = "names a callback with no signal function";
    else if (s_ge_signal_depth)
        why = "while another GE signal handler runs";
    else if (!sched_interrupts_enabled())
        why = "while the CPU's interrupts are suspended";
    else if (sched_servicing_interrupts() && !ge_interrupt)
        why = "inside an interrupt handler";
    else if (ge_finish_run_of(owner) || (s_ge_finish_masked_count && !ge_interrupt))
        why = "inside a GE finish callback or with finish completions waiting";
    if (why) {
        (void)hle_unmodelled_stop(name, "handler dispatch %s has no measured result", why);
        return 0;
    }
    const uint32_t fn = s_ge_cb[cbid].signal_func;
    const uint32_t arg = s_ge_cb[cbid].signal_arg;
    if (ge_log_on())
        fprintf(stderr, "GE_SIGNAL_CB: cbid=%u behaviour=0x%02x id=0x%04x fn=0x%08x arg=0x%08x a2=0x%08x\n",
                cbid, behaviour, id, fn, arg, a2);
    s_ge_old_suspend = behaviour == 1u && ge_old_sdk();
    s_ge_signal_depth = 1;
    s_ge_signal_owner = owner;
    const SrSchedHandlerFrame frame = sched_interrupt_handler_enter();
    ge_call_guest(s, fn, id, arg, a2);
    sched_interrupt_handler_leave(frame);
    s_ge_signal_depth = 0;
    return s->flow_kind != SR_FLOW_FATAL;
}

/* The thread `owner` is ending (exit, termination, or an unwind out of a finish callback that
 * skipped the end of ge_finish_callback): give its run back. Completions still waiting in it
 * have no thread left to run their callbacks on. A PSP runs these callbacks in interrupt context,
 * which is not expected to end a thread (inferred, not measured), so this state has no PSP
 * counterpart and the run stops by name rather than dropping them. A thread that ends inside a
 * GE signal handler stops the run by name for the same reason. */
void ge_finish_release_owner(uint32_t owner) {
    if (s_ge_signal_depth && s_ge_signal_owner == owner) {
        s_ge_signal_depth = 0;
        (void)hle_unmodelled_stop("GE SIGNAL handler",
                                  "from a thread that ended inside it has no measured result");
    }
    GeFinishRun *run = ge_finish_run_of(owner);
    if (!run) return;
    const unsigned waiting = run->count;
    run->count = 0u;
    run->active = 0;
    if (waiting)
        (void)hle_unmodelled_stop("GE finish callback",
                                  "from a thread that ended inside it with %u list completions "
                                  "waiting has no measured result", waiting);
}

#ifdef SR_HLE_THREAD_SELFTEST
/* Test-build-only view: threads with an open finish-callback run. */
unsigned sr_hle_test_ge_finish_runs(void) {
    unsigned n = 0;
    for (int i = 0; i < GE_FINISH_RUNS_MAX; i++) n += s_ge_finish_runs[i].active != 0;
    return n;
}
#endif

void ge_sync_wake(void) { sched_wake(GE_SYNC_WAIT_OBJ); }

GeListInfo s_ge_lists[GE_LIST_MAX];
uint64_t s_ge_list_done_bits = UINT64_MAX; /* completion bit per slot */
uint8_t s_ge_free_slots[GE_LIST_MAX];      /* FIFO of free slots */
unsigned s_ge_free_head, s_ge_free_count;

void ge_free_push(int slot) {
    s_ge_free_slots[(s_ge_free_head + s_ge_free_count) % GE_LIST_MAX] = (uint8_t)slot;
    s_ge_free_count++;
}

uint64_t ge_slot_bit(int slot) { return (uint64_t)1 << slot; }

/* A list completed: its slot joins the free FIFO, its waiters are released. */
void ge_list_completed(int slot) {
    s_ge_lists[slot].status = GE_LIST_COMPLETED;
    ge_free_push(slot);
    s_ge_list_done_bits |= ge_slot_bit(slot);
    ge_sync_wake();
}
