// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

/* Replay checkpoints, recording and replay (#2146, #2147), and the save states built on them
 * (#2146 stage 1). The format and the rules are in replay_checkpoint.h. */

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L /* fileno and ftruncate under -std=c11 */
#endif

#include "replay_checkpoint.h"
#include "ace.h"
#include "nkstate.h"         /* save states: the container (#2146) */
#include "osk_text_entry.h" /* SR_OSK_TEXT_PENDING */
#include "vfpu_tables.h"    /* sr_vfpu_sha256: the runtime's SHA-256 */

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h> /* GetModuleFileNameW: the executable's identity */
#include <io.h>      /* _chsize_s: a recording cut back to its last whole line */
#else
#include <unistd.h>  /* ftruncate: the same */
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
#endif

static int name_ok(const char *name) {
    size_t n = 0;
    if (!name) return 0;
    for (; name[n]; n++) {
        const char c = name[n];
        if (n + 1u >= NK_CKPT_NAME_LEN) return 0;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '.' || c == '_' || c == '-'))
            return 0;
    }
    return n > 0u;
}

void nk_ckpt_begin(NkCheckpoint *ckpt, uint64_t frame) {
    ckpt->frame = frame;
    ckpt->count = 0u;
    ckpt->overflow = 0;
}

static NkCkptDigest *next_slot(NkCheckpoint *ckpt, const char *name) {
    if (ckpt->overflow || !name_ok(name) || ckpt->count >= NK_CKPT_MAX_DIGESTS) {
        ckpt->overflow = 1;
        return NULL;
    }
    NkCkptDigest *d = &ckpt->digests[ckpt->count++];
    memset(d->name, 0, sizeof d->name);
    memcpy(d->name, name, strlen(name));
    return d;
}

int nk_ckpt_add(NkCheckpoint *ckpt, const char *name, const void *bytes, size_t len) {
    NkCkptDigest *d = next_slot(ckpt, name);
    if (!d) return 0;
    sr_vfpu_sha256(len ? (const uint8_t *)bytes : (const uint8_t *)"", len, d->sha256);
    return 1;
}

int nk_ckpt_add_cpu(NkCheckpoint *ckpt, uint32_t uid, const CpuState *cpu) {
    uint8_t le[sizeof(CpuState)];
    const uint32_t *words = (const uint32_t *)(const void *)cpu;
    char name[NK_CKPT_NAME_LEN];
    for (size_t w = 0; w < sizeof(CpuState) / 4u; w++) {
        le[w * 4u] = (uint8_t)words[w];
        le[w * 4u + 1u] = (uint8_t)(words[w] >> 8);
        le[w * 4u + 2u] = (uint8_t)(words[w] >> 16);
        le[w * 4u + 3u] = (uint8_t)(words[w] >> 24);
    }
    snprintf(name, sizeof name, "cpu.%08" PRIx32, uid);
    return nk_ckpt_add(ckpt, name, le, sizeof le);
}

int nk_ckpt_add_chunks(NkCheckpoint *ckpt, const char *prefix, uint32_t guest_addr,
                       const uint8_t *host, size_t size, size_t chunk) {
    char name[NK_CKPT_NAME_LEN];
    if (chunk == 0u || !prefix || strlen(prefix) > NK_CKPT_NAME_LEN - 10u) {
        ckpt->overflow = 1;
        return 0;
    }
    for (size_t off = 0; off < size; off += chunk) {
        const size_t n = size - off < chunk ? size - off : chunk;
        if ((uint64_t)guest_addr + off > UINT32_MAX) {
            ckpt->overflow = 1;
            return 0;
        }
        snprintf(name, sizeof name, "%s.%08" PRIx32, prefix, (uint32_t)(guest_addr + off));
        if (!nk_ckpt_add(ckpt, name, host + off, n)) return 0;
    }
    return 1;
}

size_t nk_ckpt_format(const NkCheckpoint *ckpt, char *out, size_t cap) {
    static const char hex[] = "0123456789abcdef";
    size_t len;
    int n;
    if (ckpt->overflow || cap == 0u) return 0u;
    n = snprintf(out, cap, NK_CKPT_LINE_PREFIX "frame=%" PRIu64 " n=%" PRIu32, ckpt->frame, ckpt->count);
    if (n < 0 || (size_t)n >= cap) return 0u;
    len = (size_t)n;
    for (uint32_t i = 0; i < ckpt->count; i++) {
        const size_t name_len = strlen(ckpt->digests[i].name);
        if (cap - len < 1u + name_len + 1u + 64u + 2u) return 0u;
        out[len++] = ' ';
        memcpy(out + len, ckpt->digests[i].name, name_len);
        len += name_len;
        out[len++] = '=';
        for (unsigned b = 0; b < 32u; b++) {
            out[len++] = hex[ckpt->digests[i].sha256[b] >> 4];
            out[len++] = hex[ckpt->digests[i].sha256[b] & 15u];
        }
    }
    if (cap - len < 2u) return 0u;
    out[len++] = '\n';
    out[len] = '\0';
    return len;
}

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static int fail(char *detail, size_t cap, const char *why) {
    if (detail && cap) snprintf(detail, cap, "%s", why);
    return 0;
}

int nk_ckpt_parse(const char *line, NkCheckpoint *out, char *detail, size_t detail_cap) {
    const size_t prefix_len = strlen(NK_CKPT_LINE_PREFIX);
    const char *p;
    char *end;
    unsigned long long frame, count;

    nk_ckpt_begin(out, 0u);
    if (strncmp(line, NK_CKPT_LINE_PREFIX, prefix_len) != 0) return fail(detail, detail_cap, "not an NKCKPT v=1 line");
    p = line + prefix_len;
    if (strncmp(p, "frame=", 6) != 0) return fail(detail, detail_cap, "no frame=");
    p += 6;
    if (*p < '0' || *p > '9') return fail(detail, detail_cap, "bad frame");
    frame = strtoull(p, &end, 10);
    p = end;
    if (strncmp(p, " n=", 3) != 0) return fail(detail, detail_cap, "no n=");
    p += 3;
    if (*p < '0' || *p > '9') return fail(detail, detail_cap, "bad n");
    count = strtoull(p, &end, 10);
    p = end;
    if (count > NK_CKPT_MAX_DIGESTS) return fail(detail, detail_cap, "too many digests");
    out->frame = (uint64_t)frame;
    for (unsigned long long i = 0; i < count; i++) {
        char name[NK_CKPT_NAME_LEN];
        size_t n = 0;
        if (*p++ != ' ') return fail(detail, detail_cap, "digest list is short");
        while (*p && *p != '=' && n + 1u < NK_CKPT_NAME_LEN) name[n++] = *p++;
        name[n] = '\0';
        if (*p++ != '=' || !name_ok(name)) return fail(detail, detail_cap, "bad digest name");
        NkCkptDigest *d = next_slot(out, name);
        if (!d) return fail(detail, detail_cap, "bad digest name");
        for (unsigned b = 0; b < 32u; b++) {
            const int hi = hexval(p[0]), lo = hi < 0 ? -1 : hexval(p[1]);
            if (hi < 0 || lo < 0) return fail(detail, detail_cap, "bad digest hex");
            d->sha256[b] = (uint8_t)((hi << 4) | lo);
            p += 2;
        }
    }
    if (*p == '\n') p++;
    if (*p != '\0') return fail(detail, detail_cap, "trailing text after the digests");
    return 1;
}

NkCkptDiff nk_ckpt_compare(const NkCheckpoint *expected, const NkCheckpoint *actual, NkCkptMismatch *out) {
    NkCkptMismatch m;
    memset(&m, 0, sizeof m);
    m.frame = expected->frame;
    if (expected->frame != actual->frame) {
        m.kind = NK_CKPT_FRAME;
    } else {
        for (uint32_t i = 0; i < expected->count || i < actual->count; i++) {
            if (i >= expected->count || i >= actual->count ||
                strcmp(expected->digests[i].name, actual->digests[i].name) != 0) {
                m.kind = NK_CKPT_NAMES;
                if (i < expected->count) memcpy(m.name, expected->digests[i].name, NK_CKPT_NAME_LEN);
                else memcpy(m.name, actual->digests[i].name, NK_CKPT_NAME_LEN);
                break;
            }
            if (memcmp(expected->digests[i].sha256, actual->digests[i].sha256, 32u) != 0) {
                m.kind = NK_CKPT_DIGEST;
                memcpy(m.name, expected->digests[i].name, NK_CKPT_NAME_LEN);
                break;
            }
        }
    }
    if (out) *out = m;
    return m.kind;
}

/* ---- taking a checkpoint of the running guest ------------------------------------------ */

#define CKPT_CHUNK ((size_t)1u << 20)
#define CKPT_VRAM_BASE 0x04000000u
#define CKPT_VRAM_SIZE 0x00200000u

static NkCheckpoint s_ckpt;
static int s_ckpt_taken;          /* s_ckpt holds this VBLANK's checkpoint */
static uint32_t s_ckpt_taken_vcount;
static char s_ckpt_line[NK_CKPT_MAX_DIGESTS * (NK_CKPT_NAME_LEN + 66u) + 64u];

typedef struct {
    NkCheckpoint *ckpt;
    uint8_t sched[16u + 16u * 256u];
    size_t sched_len;
    int sched_overflow;
} CkptVisit;

static void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void ckpt_visit_thread(void *ctx, uint32_t uid, int state, int priority, uint32_t wait_obj,
                              const CpuState *cpu) {
    CkptVisit *v = (CkptVisit *)ctx;
    nk_ckpt_add_cpu(v->ckpt, uid, cpu);
    if (v->sched_len + 16u > sizeof v->sched) {
        v->sched_overflow = 1;
        return;
    }
    put_le32(v->sched + v->sched_len, uid);
    put_le32(v->sched + v->sched_len + 4u, (uint32_t)state);
    put_le32(v->sched + v->sched_len + 8u, (uint32_t)priority);
    put_le32(v->sched + v->sched_len + 12u, wait_obj);
    v->sched_len += 16u;
}

/* This VBLANK's checkpoint in s_ckpt, taken once however many consumers want it. Returns 0
 * when it overflowed (more threads than a checkpoint holds). */
static int ckpt_take(uint32_t vcount) {
    if (s_ckpt_taken && s_ckpt_taken_vcount == vcount) return !s_ckpt.overflow;
    static CkptVisit visit;
    visit.ckpt = &s_ckpt;
    visit.sched_len = 16u;
    visit.sched_overflow = 0;
    nk_ckpt_begin(&s_ckpt, vcount);
    {
        const uint64_t vtime = sched_vtime_us();
        put_le32(visit.sched, (uint32_t)vtime);
        put_le32(visit.sched + 4u, (uint32_t)(vtime >> 32));
        put_le32(visit.sched + 8u, vcount);
        put_le32(visit.sched + 12u, 0u);
    }
    sched_for_each_thread_cpu(ckpt_visit_thread, &visit);
    if (visit.sched_overflow) s_ckpt.overflow = 1;
    nk_ckpt_add(&s_ckpt, "sched", visit.sched, visit.sched_len);
    /* VRAM a renderer or the depth surface still owns is materialized first, as for every
     * bulk VRAM reader, so the digest is the VRAM the guest would read
     * (sr_ge_vram_read_prepare stops the run by name when it cannot be). */
    if (g_sr_vram_read_pending)
        sr_ge_vram_read_prepare(sr_vram_cpu_address(CKPT_VRAM_BASE), CKPT_VRAM_SIZE);
    nk_ckpt_add_chunks(&s_ckpt, "vram", CKPT_VRAM_BASE, SR_HOST_LINEAR(CKPT_VRAM_BASE), CKPT_VRAM_SIZE, CKPT_CHUNK);
    nk_ckpt_add_chunks(&s_ckpt, "ram", SR_RAM_BASE, g_mem, SR_GUEST_RAM_SIZE, CKPT_CHUNK);
    s_ckpt_taken = 1;
    s_ckpt_taken_vcount = vcount;
    return !s_ckpt.overflow;
}

/* Each consumer takes a checkpoint at the first VBLANK of each window of `every`, so a tick
 * that steps over a multiple still takes one. */
typedef struct {
    uint32_t every;
    uint32_t last_window;
    int have_window;
} CkptCadence;

static int cadence_due(CkptCadence *c, uint32_t vcount) {
    const uint32_t window = vcount / c->every;
    if (c->have_window && window == c->last_window) return 0;
    c->have_window = 1;
    c->last_window = window;
    return 1;
}

typedef enum {
    RR_UNREAD = -1,
    RR_OFF = 0,
    RR_RECORD,
    RR_REPLAY,   /* serving the recording and checking its checkpoints */
    RR_COMPLETE, /* the recording is used up; the run is live from here */
} RrMode;

static RrMode s_rr = RR_UNREAD;

/* Stop the run with one line. The exit handler then writes nothing more: a recording keeps
 * its last checkpoint as its end, and a failed replay prints no second verdict. */
static void die(const char *line) {
    s_rr = RR_OFF;
    fprintf(stderr, "%s\n", line);
    fflush(stderr);
    exit(1);
}

/* SR_REPLAY_CHECKPOINT_EVERY, 1..100000; another value stops the run. */
static uint32_t read_every(void) {
    const char *every = getenv("SR_REPLAY_CHECKPOINT_EVERY");
    if (!every || !every[0]) return 60u;
    char *end = NULL;
    unsigned long v = strtoul(every, &end, 10);
    if (*end != '\0' || v < 1ul || v > 100000ul) {
        fprintf(stderr, "SR_REPLAY_CHECKPOINT_EVERY: invalid value '%s'; must be 1..100000\n", every);
        fflush(stderr);
        exit(1);
    }
    return (uint32_t)v;
}

/* ---- SR_REPLAY_CHECKPOINTS: the plain checkpoint stream -------------------------------- */

static int s_stream_on = -1; /* -1 not read yet, 0 off, 1 on */
static FILE *s_stream_fp;
static CkptCadence s_stream_cadence;

static void stream_setup(void) {
    const char *path = getenv("SR_REPLAY_CHECKPOINTS");
    s_stream_on = 0;
    if (!path || !path[0]) return;
    s_stream_cadence.every = read_every();
    s_stream_fp = fopen(path, "wb");
    if (!s_stream_fp) {
        fprintf(stderr, "SR_REPLAY_CHECKPOINTS: cannot create '%s'\n", path);
        fflush(stderr);
        exit(1);
    }
    fprintf(s_stream_fp, "NKCKPT_RUN v=1 every=%" PRIu32 " clock=%s\n", s_stream_cadence.every,
            sched_clock_deterministic() ? "deterministic" : "host");
    fflush(s_stream_fp);
    s_stream_on = 1;
}

static void stream_vblank(uint32_t vcount) {
    if (s_stream_on < 0) stream_setup();
    if (!s_stream_on || !cadence_due(&s_stream_cadence, vcount)) return;
    if (!ckpt_take(vcount) || !nk_ckpt_format(&s_ckpt, s_ckpt_line, sizeof s_ckpt_line)) {
        /* Never a silent gap: the stream ends here, and a diff reports it as ended early. */
        fprintf(stderr, "SR_REPLAY_CHECKPOINTS: checkpoint at vcount %" PRIu32 " did not fit; stream stopped\n",
                vcount);
        fflush(stderr);
        fclose(s_stream_fp);
        s_stream_fp = NULL;
        s_stream_on = 0;
        return;
    }
    fputs(s_ckpt_line, s_stream_fp);
    fflush(s_stream_fp);
}

/* ---- SR_DIRECT_STATE_IMAGE: the process's own variables, for a test --------------------------- */

#if defined(__linux__) && !defined(__ANDROID__)
extern char __data_start[], _end[];   /* the linker's */
static int image_write(FILE *fp) {
    const size_t len = (size_t)((uintptr_t)_end - (uintptr_t)__data_start);
    return fwrite(__data_start, 1u, len, fp) == len;
}
#else
static int image_write(FILE *fp) { (void)fp; return 0; }
#endif

/* "<file>": this executable's .data and .bss as they stand when a direct state was just taken, or was
 * just loaded and no guest instruction has run since. "stop:<file>" also ends the run there. The gate of
 * direct states compares the two, variable by variable (display_smoke/generate.py): a field a walk forgot
 * has not been set again yet. */
void sr_direct_state_image(void) {
    static int written_once;   /* a loaded run that saves again keeps the image of its load */
    const char *path = getenv("SR_DIRECT_STATE_IMAGE");
    if (!path || !path[0] || written_once) return;
    written_once = 1;
    const int stop = strncmp(path, "stop:", 5u) == 0;
    if (stop) path += 5;
    FILE *fp = fopen(path, "wb");
    const int written = fp != NULL && image_write(fp);
    if ((fp && fclose(fp) != 0) || !written) {
        fprintf(stderr, "SR_DIRECT_STATE_IMAGE: cannot write '%s' on this system\n", path);
        fflush(stderr);
        exit(1);
    }
    if (stop) exit(0);
}

/* ---- SR_RECORD / SR_REPLAY ------------------------------------------------------------- */

#define REC_DISC_LEN 16u /* the nkstate disc ID field: 15 characters and a terminator */

/* A growable byte buffer. */
typedef struct {
    uint8_t *data;
    size_t len, cap;
} RecBuf;

static int rec_buf_put(RecBuf *b, const void *bytes, size_t n) {
    if (n > SIZE_MAX - b->len) return 0;
    if (b->len + n > b->cap) {
        size_t ncap = b->cap ? b->cap : 4096u;
        while (ncap < b->len + n) {
            if (ncap > SIZE_MAX / 2u) return 0;
            ncap *= 2u;
        }
        uint8_t *p = (uint8_t *)realloc(b->data, ncap);
        if (!p) return 0;
        b->data = p;
        b->cap = ncap;
    }
    if (n) memcpy(b->data + b->len, bytes, n);
    b->len += n;
    return 1;
}

typedef enum { ANSW_OK, ANSW_CANCEL, ANSW_ABANDONED, ANSW_OPEN } AnswResult;

static const char *const k_answ_result[] = {"ok", "cancel", "abandoned", "open"};

typedef struct {
    uint32_t request;
    uint32_t pending;
    AnswResult result;
    uint32_t nunits;
    wchar_t units[SR_REPLAY_OSK_UNITS];
} OskAnswer;

/* The recorded answer to one question to the game window: whether a dialog opens there for a
 * person, and what ended it. */
typedef enum {
    DLG_YES,       /* answer 1: Yes, OK, or the save named by name= */
    DLG_NO,        /* answer 2: No, or a cancelled save list */
    DLG_ABANDONED, /* the guest closed it first */
    DLG_OPEN,      /* still open when the line was written */
    DLG_GONE,      /* the window lost it without an answer */
    DLG_LOST,      /* the same, because the window failed to draw it */
    DLG_AT_ONCE,   /* never shown: nobody at the window */
    DLG_FAILED     /* never shown: the window cannot draw dialogs */
} DlgResult;

static const char *const k_dlg_result[] = {"yes",  "no",   "abandoned", "open",
                                           "gone", "lost", "at-once",   "failed"};
#define DLG_RESULTS (sizeof k_dlg_result / sizeof k_dlg_result[0])

typedef struct {
    uint32_t request;
    uint32_t pending;
    DlgResult result;
    char name[SR_REPLAY_DIALOG_NAME]; /* the chosen save, or "" */
} DlgAnswer;

static CkptCadence s_rr_cadence;
static uint32_t s_rr_vcount;        /* the last VBLANK the hook saw */
static int s_rr_seen_vblank;

/* Recording. The recorder writes SR_RECORD's file or, in save-state mode (SR_SAVESTATE_DIR), the
 * run's own recording in memory; the two never run together. Each line is written whole, and the
 * file is flushed after it, as it always was. */
static FILE *s_rec_fp;
static uint64_t s_rec_len;   /* the file's length up to its last whole line */
static int s_rec_played;     /* SR_RECORD_PLAYED: a person plays the recorded run */
static int s_ss_on;          /* SR_SAVESTATE_DIR: the run keeps its recording in memory */
static int s_direct;         /* SR_DIRECT_STATE=1: state_direct.c saves and loads, nothing here does */
static RecBuf s_ss_rec;      /* that recording, every line since boot */
static int s_ss_rec_failed;  /* it ran out of memory: no state can be written from this run */

static int recording(void) { return s_rec_fp != NULL || s_ss_on; }

/* The recording ends here and the game goes on. What the file holds up to its last whole line
 * stays, without an end line, so it still replays that far. */
static void rec_stop(const char *why) {
    FILE *fp = s_rec_fp;
    if (!fp) return;
    s_rec_fp = NULL;
    s_rr = RR_OFF;
#ifdef _WIN32
    const int cut = _chsize_s(_fileno(fp), (__int64)s_rec_len) == 0;
#else
    const int cut = ftruncate(fileno(fp), (off_t)s_rec_len) == 0;
#endif
    fclose(fp);
    fprintf(stderr, "RECORDING_STOPPED: %s after frame %" PRIu32 "; the game goes on without recording%s\n", why,
            s_rr_vcount, cut ? "" : ", and the file may end in a broken line");
    fflush(stderr);
}

/* The file is unbuffered (record_setup), so a line is either on its way to the disk whole or
 * known to have failed here. */
static void rec_put(const char *text, size_t n) {
    if (s_rec_fp) {
        if (fwrite(text, 1, n, s_rec_fp) == n)
            s_rec_len += n;
        else
            rec_stop("the recording could not be written (is the disk full?)");
    } else if (s_ss_on && !s_ss_rec_failed && !rec_buf_put(&s_ss_rec, text, n)) {
        s_ss_rec_failed = 1;
    }
}

/* One short line (a header, a pad run, an end line), formatted and written whole. */
static void rec_line(const char *fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof line) die("recording: a line did not fit; the recording stops here");
    rec_put(line, (size_t)n);
}

/* The keyboard request in progress, both modes: requests are numbered from 0 in call order,
 * and `pending` counts the polls this request has answered "still open". */
static uint32_t s_osk_request;
static uint32_t s_osk_pending;

/* The question to the game window in progress, both modes, numbered from 0 in call order.
 * s_dlg_shown is set while its dialog is open, and s_dlg_pending counts the polls that found
 * the person still choosing. */
static uint32_t s_dlg_request;
static uint32_t s_dlg_pending;
static int s_dlg_shown;

/* One recorded pad sample, or a run of equal ones: `skip` is a sample sr_ctrl_sample did not
 * take (a pause request); otherwise the buttons, stick and whether the keyboard took it. */
typedef struct {
    uint64_t first, count;
    int skip;
    uint32_t buttons;
    uint8_t lx, ly, keyboard;
} PadRun;

/* Replay. */
static PadRun *s_rep_pad;           /* the recorded pad runs, contiguous from sample 0 */
static size_t s_rep_pad_count;
static size_t s_rep_pad_next;
static char *s_rep_text;
static char **s_rep_ckpt;           /* the recorded checkpoint lines, in order */
static uint64_t *s_rep_ckpt_frame;  /* and the frame of each */
static size_t s_rep_ckpt_count;
static size_t s_rep_ckpt_next;
static OskAnswer *s_rep_answ;       /* indexed by request number */
static size_t s_rep_answ_count;
static DlgAnswer *s_rep_dlg;        /* indexed by request number */
static size_t s_rep_dlg_count;
static uint64_t s_rep_calendar;     /* NKCLK: the recorded run's date, when it has one */
static int s_rep_have_calendar;
static uint64_t s_rep_end;          /* the recording's last frame */
/* The flight record's newest event at the last matching checkpoint, when there is one: the
 * position a next run arms to keep the events from there on (#2147). */
static SrFlightMark s_rep_flight;
static int s_rep_flight_ok;
static uint32_t s_rep_flight_frame;
static int s_rep_have_end_line;
static NkCheckpoint s_rep_expect;
/* SR_LOADSTATE: the recording is a save state's. Its checkpoints are checked at their own
 * frames, not on the cadence, and its verdicts are LOADSTATE_*, not REPLAY_*. */
static int s_rep_state;
static const char *s_verdict = "REPLAY";

/* The executable's identity: SHA-256 over its size (8 bytes, little-endian) followed by the
 * SHA-256 of each 1 MiB block of the file, so it is computed without holding the file. It is
 * read once and kept. */
static int exe_identity(char hex[65]) {
    static char s_hex[65];
    static int s_known = -1;
    if (s_known >= 0) {
        if (s_known) memcpy(hex, s_hex, sizeof s_hex);
        return s_known;
    }
    s_known = 0;
    FILE *fp = NULL;
#if defined(_WIN32)
    wchar_t path[4096];
    DWORD n = GetModuleFileNameW(NULL, path, (DWORD)(sizeof path / sizeof path[0]));
    if (n == 0 || n >= sizeof path / sizeof path[0]) return 0;
    fp = _wfopen(path, L"rb");
#elif defined(__linux__)
    fp = fopen("/proc/self/exe", "rb");
#elif defined(__APPLE__)
    {
        uint32_t cap = 0;
        (void)_NSGetExecutablePath(NULL, &cap);
        if (cap > 0) {
            char *exe = (char *)malloc(cap);
            if (exe) {
                if (_NSGetExecutablePath(exe, &cap) == 0) fp = fopen(exe, "rb");
                free(exe);
            }
        }
    }
#endif
    if (!fp) return 0;
    const size_t block = (size_t)1u << 20;
    uint8_t *buf = (uint8_t *)malloc(block);
    RecBuf digests = {0};
    uint8_t size_le[8] = {0};
    uint64_t total = 0;
    int ok = buf != NULL && rec_buf_put(&digests, size_le, sizeof size_le);
    while (ok) {
        size_t got = fread(buf, 1, block, fp);
        if (got == 0) break;
        uint8_t d[32];
        sr_vfpu_sha256(buf, got, d);
        ok = rec_buf_put(&digests, d, sizeof d);
        total += got;
    }
    if (ferror(fp)) ok = 0;
    fclose(fp);
    free(buf);
    if (ok) {
        for (unsigned i = 0; i < 8u; i++) digests.data[i] = (uint8_t)(total >> (8u * i));
        uint8_t d[32];
        sr_vfpu_sha256(digests.data, digests.len, d);
        for (unsigned i = 0; i < 32u; i++) snprintf(s_hex + 2u * i, 3u, "%02x", d[i]);
        memcpy(hex, s_hex, sizeof s_hex);
        s_known = 1;
    }
    free(digests.data);
    return ok;
}

/* SR_DISC_ID as a recording field: "-" when unset, else 1..15 of [A-Za-z0-9_-]. */
static int disc_field(char out[REC_DISC_LEN]) {
    const char *disc = getenv("SR_DISC_ID");
    if (!disc || !disc[0]) {
        strcpy(out, "-");
        return 1;
    }
    size_t n = strlen(disc);
    if (n >= REC_DISC_LEN) return 0;
    for (size_t i = 0; i < n; i++) {
        const char c = disc[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return 0;
    }
    memcpy(out, disc, n + 1u);
    return 1;
}

static void rr_exit(void);
static void pad_flush(void);

static void record_header(const char *exe, const char *disc) {
    const char *ids = ace_requested()->tweaks;
    rec_line("NKREC v=1 every=%" PRIu32 " clock=deterministic exe=%s disc=%s abi=%u cpustate=%u%s%s\n",
             s_rr_cadence.every, exe, disc, (unsigned)SR_CPUSTATE_ABI_VERSION, (unsigned)sizeof(CpuState),
             *ids ? " tweaks=" : "", ids);
}

/* Open the file a variable names. Windows reads the name as UTF-16, so a user folder outside
 * the ANSI code page works; `path` is the same value as getenv gave it. */
static FILE *rr_fopen(const char *variable, const char *path, const char *mode) {
#ifdef _WIN32
    wchar_t wname[32], wmode[8];
    size_t i = 0;
    (void)path;
    for (; variable[i] && i + 1u < sizeof wname / sizeof wname[0]; i++) wname[i] = (wchar_t)variable[i];
    wname[i] = L'\0';
    for (i = 0; mode[i] && i + 1u < sizeof wmode / sizeof wmode[0]; i++) wmode[i] = (wchar_t)mode[i];
    wmode[i] = L'\0';
    const DWORD need = GetEnvironmentVariableW(wname, NULL, 0);
    wchar_t *wide = need ? (wchar_t *)malloc(need * sizeof *wide) : NULL;
    const DWORD got = wide ? GetEnvironmentVariableW(wname, wide, need) : 0;
    FILE *fp = got && got < need ? _wfopen(wide, wmode) : NULL;
    free(wide);
    return fp;
#else
    (void)variable;
    return fopen(path, mode);
#endif
}

/* The recording cannot start. A run a person plays goes on without one; any other stops. */
static void record_refused(const char *line) {
    if (!s_rec_played) die(line);
    s_rr = RR_OFF;
    fprintf(stderr, "%s\nRECORDING_STOPPED: the recording did not start; the game goes on without it\n", line);
    fflush(stderr);
}

static void record_setup(const char *path) {
    char exe[65], disc[REC_DISC_LEN];
    if (!exe_identity(exe)) {
        record_refused("SR_RECORD: this executable's identity could not be read; nothing is recorded");
        return;
    }
    if (!disc_field(disc)) {
        record_refused("SR_RECORD: SR_DISC_ID is not 1..15 of [A-Za-z0-9_-]; nothing is recorded");
        return;
    }
    s_rec_fp = rr_fopen("SR_RECORD", path, "wb");
    if (!s_rec_fp) {
        if (!s_rec_played) fprintf(stderr, "SR_RECORD: '%s'\n", path);
        record_refused("SR_RECORD: cannot create that file");
        return;
    }
    setvbuf(s_rec_fp, NULL, _IONBF, 0);
    record_header(exe, disc);
}

static void refuse(const char *reason, size_t line) {
    s_rr = RR_OFF;
    fprintf(stderr, "%s_REFUSED reason=%s line=%zu\n", s_verdict, reason, line);
    fflush(stderr);
    exit(1);
}

/* "key=" at *p: returns the value's start and moves *p past the value and one space. */
static const char *field(char **p, const char *key) {
    const size_t n = strlen(key);
    if (strncmp(*p, key, n) != 0) return NULL;
    char *v = *p + n;
    char *end = strchr(v, ' ');
    if (end) {
        *end = '\0';
        *p = end + 1;
    } else {
        *p = v + strlen(v);
    }
    return v;
}

static int parse_u64(const char *s, uint64_t *out) {
    if (!s || !*s) return 0;
    uint64_t v = 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9') return 0;
        if (v > (UINT64_MAX - 9u) / 10u) return 0;
        v = v * 10u + (uint64_t)(*s - '0');
    }
    *out = v;
    return 1;
}

static int parse_u32(const char *s, uint32_t *out) {
    uint64_t v;
    if (!parse_u64(s, &v) || v > UINT32_MAX) return 0;
    *out = (uint32_t)v;
    return 1;
}

static int push_ptr(char ***arr, size_t *count, size_t *cap, char *p) {
    if (*count == *cap) {
        size_t ncap = *cap ? *cap * 2u : 64u;
        char **n = (char **)realloc(*arr, ncap * sizeof **arr);
        if (!n) return 0;
        *arr = n;
        *cap = ncap;
    }
    (*arr)[(*count)++] = p;
    return 1;
}

static int parse_answer(char *p, OskAnswer *a) {
    const char *call = field(&p, "call=");
    const char *request = field(&p, "request=");
    const char *pending = field(&p, "pending=");
    const char *result = field(&p, "result=");
    const char *units = field(&p, "units=");
    if (!call || strcmp(call, "osk") != 0 || !parse_u32(request, &a->request) ||
        !parse_u32(pending, &a->pending) || !result || !units || *p)
        return 0;
    int r = -1;
    for (int i = 0; i < 4; i++)
        if (strcmp(result, k_answ_result[i]) == 0) r = i;
    if (r < 0) return 0;
    a->result = (AnswResult)r;
    a->nunits = 0;
    if (strcmp(units, "-") == 0) {
        a->units[0] = L'\0';
        return 1; /* no text: cancelled, abandoned, open, or confirmed empty */
    }
    if (a->result != ANSW_OK) return 0;
    const size_t len = strlen(units);
    if (len % 8u != 0 || len / 8u >= SR_REPLAY_OSK_UNITS) return 0;
    for (size_t i = 0; i < len / 8u; i++) {
        uint32_t v = 0;
        for (size_t k = 0; k < 8u; k++) {
            const int h = hexval(units[i * 8u + k]);
            if (h < 0 || (units[i * 8u + k] >= 'A' && units[i * 8u + k] <= 'F')) return 0;
            v = (v << 4) | (uint32_t)h;
        }
        if (v == 0u || v > (uint32_t)WCHAR_MAX) return 0;
        a->units[i] = (wchar_t)v;
    }
    a->nunits = (uint32_t)(len / 8u);
    a->units[a->nunits] = L'\0';
    return 1;
}

static int parse_dialog(char *p, DlgAnswer *a) {
    const char *request = field(&p, "request=");
    const char *pending = field(&p, "pending=");
    const char *result = field(&p, "result=");
    const char *name = field(&p, "name=");
    if (!parse_u32(request, &a->request) || !parse_u32(pending, &a->pending) || !result || !name || *p) return 0;
    size_t r = 0;
    while (r < DLG_RESULTS && strcmp(result, k_dlg_result[r]) != 0) r++;
    if (r == DLG_RESULTS) return 0;
    a->result = (DlgResult)r;
    memset(a->name, 0, sizeof a->name);
    if (strcmp(name, "-") == 0) return 1;
    const size_t len = strlen(name);
    if (a->result != DLG_YES || len == 0u || len % 2u != 0 || len / 2u >= sizeof a->name) return 0;
    for (size_t i = 0; i < len / 2u; i++) {
        const int hi = hexval(name[2u * i]), lo = hexval(name[2u * i + 1u]);
        if (hi < 0 || lo < 0 || (hi | lo) == 0) return 0;
        a->name[i] = (char)(hi << 4 | lo);
    }
    return 1;
}

/* "skip", or "<8 hex buttons>.<lx>.<ly>.<keyboard 0|1>". */
static int parse_pad_value(const char *v, PadRun *r) {
    if (strcmp(v, "skip") == 0) {
        r->skip = 1;
        return 1;
    }
    uint32_t b = 0;
    for (int i = 0; i < 8; i++) {
        const int h = hexval(v[i]);
        if (h < 0 || (v[i] >= 'A' && v[i] <= 'F')) return 0;
        b = (b << 4) | (uint32_t)h;
    }
    if (v[8] != '.') return 0;
    char tmp[16];
    const size_t n = strlen(v + 9);
    if (n >= sizeof tmp) return 0;
    memcpy(tmp, v + 9, n + 1u);
    char *lx = tmp, *ly = strchr(lx, '.');
    if (!ly) return 0;
    *ly++ = '\0';
    char *kb = strchr(ly, '.');
    if (!kb) return 0;
    *kb++ = '\0';
    uint32_t x, y, k;
    if (!parse_u32(lx, &x) || !parse_u32(ly, &y) || !parse_u32(kb, &k) || x > 255u || y > 255u || k > 1u)
        return 0;
    r->buttons = b;
    r->lx = (uint8_t)x;
    r->ly = (uint8_t)y;
    r->keyboard = (uint8_t)k;
    return 1;
}

/* Parse the recording in s_rep_text (NUL-terminated, every line ending in its newline) into the
 * replay's tables. Each line is cut at its newline in place. */
static void replay_parse(void) {
    char exe[65], disc[REC_DISC_LEN];
    size_t ckpt_cap = 0;
    size_t answ_cap = 0;
    size_t dlg_cap = 0;
    size_t pad_cap = 0;
    size_t line_no = 0;
    char *line = s_rep_text;
    while (*line) {
        char *nl = strchr(line, '\n');
        if (!nl) refuse("truncated", line_no + 1u); /* every line ends with its newline */
        *nl = '\0';
        line_no++;
        char *p = line;
        if (line_no == 1u) {
            if (strncmp(p, "NKREC v=1 ", 10) != 0) refuse("bad-magic", line_no);
            p += 10;
            const char *every = field(&p, "every=");
            const char *clock = field(&p, "clock=");
            const char *rec_exe = field(&p, "exe=");
            const char *rec_disc = field(&p, "disc=");
            const char *abi = field(&p, "abi=");
            const char *size = field(&p, "cpustate=");
            const char *ids = "";
            if (*p) {
                ids = field(&p, "tweaks=");
                if (!ids || !*ids || *p) refuse("malformed", line_no);
            }
            if (strcmp(ids, ace_requested()->tweaks)) refuse("title-switches", line_no);
            uint32_t v;
            if (!every || !clock || !rec_exe || !rec_disc || !abi || !size || *p) refuse("malformed", line_no);
            if (!parse_u32(every, &v) || v < 1u || v > 100000u) refuse("malformed", line_no);
            s_rr_cadence.every = v;
            if (strcmp(clock, "deterministic") != 0) refuse("clock-not-deterministic", line_no);
            if (!parse_u32(abi, &v) || v != SR_CPUSTATE_ABI_VERSION) refuse("abi-version", line_no);
            if (!parse_u32(size, &v) || v != sizeof(CpuState)) refuse("cpustate-size", line_no);
            if (!exe_identity(exe)) refuse("no-executable-identity", line_no);
            if (strcmp(rec_exe, exe) != 0) refuse("executable-identity", line_no);
            if (!disc_field(disc) || strcmp(rec_disc, disc) != 0) refuse("disc-id", line_no);
        } else if (strncmp(p, NK_CKPT_LINE_PREFIX, strlen(NK_CKPT_LINE_PREFIX)) == 0) {
            char detail[96];
            if (!nk_ckpt_parse(p, &s_rep_expect, detail, sizeof detail)) refuse("malformed-checkpoint", line_no);
            if (s_rep_ckpt_count && s_rep_expect.frame <= s_rep_end) refuse("checkpoint-order", line_no);
            if (s_rep_have_end_line) refuse("after-end", line_no);
            s_rep_end = s_rep_expect.frame;
            const size_t index = s_rep_ckpt_count;
            if (!push_ptr(&s_rep_ckpt, &s_rep_ckpt_count, &ckpt_cap, line)) refuse("out-of-memory", line_no);
            /* The frames array grows with the lines array: ckpt_cap is its capacity too. */
            uint64_t *frames = (uint64_t *)realloc(s_rep_ckpt_frame, ckpt_cap * sizeof *frames);
            if (!frames) refuse("out-of-memory", line_no);
            s_rep_ckpt_frame = frames;
            s_rep_ckpt_frame[index] = s_rep_expect.frame;
        } else if (strncmp(p, "NKANSW v=1 ", 11) == 0) {
            static OskAnswer a;
            if (s_rep_have_end_line) refuse("after-end", line_no);
            if (!parse_answer(p + 11, &a)) refuse("malformed-answer", line_no);
            /* In size_t: a 32-bit request + 1 wraps to 0 and matched an empty answer list. */
            if (s_rep_answ_count != 0u && (size_t)a.request == s_rep_answ_count - 1u &&
                s_rep_answ[a.request].result == ANSW_OPEN &&
                a.pending >= s_rep_answ[a.request].pending) {
                s_rep_answ[a.request] = a; /* a later line for a request still open */
            } else if (a.request == s_rep_answ_count) {
                if (s_rep_answ_count == answ_cap) {
                    size_t ncap = answ_cap ? answ_cap * 2u : 8u;
                    OskAnswer *n = (OskAnswer *)realloc(s_rep_answ, ncap * sizeof *n);
                    if (!n) refuse("out-of-memory", line_no);
                    s_rep_answ = n;
                    answ_cap = ncap;
                }
                s_rep_answ[s_rep_answ_count++] = a;
            } else {
                refuse("answer-order", line_no);
            }
        } else if (strncmp(p, "NKDLG v=1 ", 10) == 0) {
            DlgAnswer a;
            if (s_rep_have_end_line) refuse("after-end", line_no);
            if (!parse_dialog(p + 10, &a)) refuse("malformed-dialog", line_no);
            if (s_rep_dlg_count != 0u && (size_t)a.request == s_rep_dlg_count - 1u &&
                s_rep_dlg[a.request].result == DLG_OPEN && a.pending >= s_rep_dlg[a.request].pending &&
                a.result != DLG_AT_ONCE && a.result != DLG_FAILED) {
                s_rep_dlg[a.request] = a; /* a later line for a dialog still open */
            } else if (a.request == s_rep_dlg_count) {
                if (s_rep_dlg_count == dlg_cap) {
                    const size_t ncap = dlg_cap ? dlg_cap * 2u : 8u;
                    DlgAnswer *n = (DlgAnswer *)realloc(s_rep_dlg, ncap * sizeof *n);
                    if (!n) refuse("out-of-memory", line_no);
                    s_rep_dlg = n;
                    dlg_cap = ncap;
                }
                s_rep_dlg[s_rep_dlg_count++] = a;
            } else {
                refuse("dialog-order", line_no);
            }
        } else if (strncmp(p, "NKCLK v=1 ", 10) == 0) {
            p += 10;
            const char *tick = field(&p, "tick=");
            if (s_rep_have_end_line) refuse("after-end", line_no);
            if (s_rep_have_calendar || !parse_u64(tick, &s_rep_calendar) || *p) refuse("malformed-clock", line_no);
            s_rep_have_calendar = 1;
        } else if (strncmp(p, "NKPAD v=1 ", 10) == 0) {
            if (s_rep_have_end_line) refuse("after-end", line_no);
            p += 10;
            const char *first = field(&p, "first=");
            const char *count = field(&p, "count=");
            const char *value = field(&p, "value=");
            PadRun r = {0u, 0u, 0, 0u, 0u, 0u, 0u};
            if (!parse_u64(first, &r.first) || !parse_u64(count, &r.count) || r.count == 0u || !value || *p ||
                !parse_pad_value(value, &r))
                refuse("malformed-pad", line_no);
            const uint64_t want = s_rep_pad_count ? s_rep_pad[s_rep_pad_count - 1u].first +
                                                        s_rep_pad[s_rep_pad_count - 1u].count
                                                  : 0u;
            if (r.first != want || r.count > UINT64_MAX - r.first) refuse("pad-order", line_no);
            if (s_rep_pad_count == pad_cap) {
                size_t ncap = pad_cap ? pad_cap * 2u : 64u;
                PadRun *n = (PadRun *)realloc(s_rep_pad, ncap * sizeof *n);
                if (!n) refuse("out-of-memory", line_no);
                s_rep_pad = n;
                pad_cap = ncap;
            }
            s_rep_pad[s_rep_pad_count++] = r;
        } else if (strncmp(p, "NKREC_END ", 10) == 0) {
            p += 10;
            const char *frame = field(&p, "frame=");
            uint64_t f;
            if (s_rep_have_end_line || !parse_u64(frame, &f) || *p || f < s_rep_end) refuse("malformed", line_no);
            s_rep_end = f;
            s_rep_have_end_line = 1;
        } else {
            refuse("unknown-line", line_no);
        }
        line = nl + 1;
    }
    if (line_no == 0u) refuse("bad-magic", 0);
    if (s_rep_ckpt_count == 0u) refuse("no-checkpoints", line_no);
}

/* A power cut can stop a run inside a line, or leave zeros after it. That last line is left out, so
 * the recording still replays to its last checkpoint; a program that ended by itself wrote whole
 * lines. Anything else is refused as before: a cut first line, or something after the end line. */
static void replay_drop_cut_line(RecBuf *text, const char *path) {
    static const char end_line[] = "NKREC_END ";
    const size_t len = text->len - 1u; /* without its terminator */
    size_t whole = len;
    while (whole > 0u && text->data[whole - 1u] == 0u) whole--;
    while (whole > 0u && text->data[whole - 1u] != (uint8_t)'\n') whole--;
    if (whole == 0u || whole == len) return;
    size_t last = whole - 1u;
    while (last > 0u && text->data[last - 1u] != (uint8_t)'\n') last--;
    if (whole - last >= sizeof end_line && memcmp(text->data + last, end_line, sizeof end_line - 1u) == 0) return;
    text->data[whole] = 0u;
    text->len = whole + 1u;
    fprintf(stderr, "replay: '%s' stops inside a line, as after a power cut; that line is left out\n", path);
}

static void replay_setup(const char *path) {
    FILE *fp = rr_fopen("SR_REPLAY", path, "rb");
    if (!fp) {
        s_rr = RR_OFF;
        fprintf(stderr, "REPLAY_REFUSED reason=io-error path='%s'\n", path);
        fflush(stderr);
        exit(1);
    }
    RecBuf text = {0};
#ifdef SR_LITE_COMPACT_MEMORY
    /* The complete record grows in text. This buffer only stages one read
     * and must fit inside the Lite coroutine's stack preflight margin. */
    uint8_t chunk[4096];
#else
    uint8_t chunk[65536];
#endif
    size_t got;
    while ((got = fread(chunk, 1, sizeof chunk, fp)) > 0)
        if (!rec_buf_put(&text, chunk, got)) refuse("out-of-memory", 0);
    const int read_error = ferror(fp);
    fclose(fp);
    if (read_error || !rec_buf_put(&text, "", 1u)) refuse("io-error", 0);
    replay_drop_cut_line(&text, path);
    s_rep_text = (char *)text.data;
    if (strlen(s_rep_text) != text.len - 1u) refuse("malformed", 0); /* a NUL inside */
    replay_parse();
    /* A run stopped by _Exit (a capture or a vblank budget) leaves no end line; it then
     * replays to its last checkpoint, which is where its record is known to be complete. */
    if (!s_rep_have_end_line)
        fprintf(stderr, "replay: '%s' has no NKREC_END line; it replays to its last checkpoint, frame %llu\n",
                path, (unsigned long long)s_rep_end);
}

/* ---- save states (#2146 stage 1; replay_checkpoint.h) ------------------------------------ */

/* The RPLY segment's two sides (nkstate.h): a capture saves the recording it is given; a load
 * keeps a copy, NUL-terminated for the parser. Either saves it back unchanged, which is what
 * nkstate_restore's save-back check compares. */
typedef struct {
    const uint8_t *data;
    size_t len;
    uint8_t *owned; /* the load's copy */
} RplySegment;

static NkStateStatus rply_save(void *ctx, NkStateBuf *out, char *detail, size_t detail_cap) {
    const RplySegment *seg = (const RplySegment *)ctx;
    (void)detail;
    (void)detail_cap;
    return nkstate_buf_put(out, seg->data, seg->len) ? NKSTATE_OK : NKSTATE_NO_MEMORY;
}

static NkStateStatus rply_load(void *ctx, const uint8_t *payload, size_t len, char *detail, size_t detail_cap) {
    RplySegment *seg = (RplySegment *)ctx;
    if (len == 0u || memchr(payload, '\0', len) != NULL) {
        if (detail && detail_cap) snprintf(detail, detail_cap, "the recording is empty or not text");
        return NKSTATE_SEGMENT_PAYLOAD;
    }
    uint8_t *copy = (uint8_t *)malloc(len + 1u);
    if (!copy) return NKSTATE_NO_MEMORY;
    memcpy(copy, payload, len);
    copy[len] = 0u;
    free(seg->owned);
    seg->owned = copy;
    seg->data = copy;
    seg->len = len;
    return NKSTATE_OK;
}

/* What a state binds itself to, for this run: the executable (the digest SR_RECORD's exe= also
 * names), the runtime build (SR_BUILD_ID), the disc ID and the deterministic clock. */
static NkStateIdentity s_self;
static char s_self_exe[65];
static char s_self_disc[REC_DISC_LEN];

/* Returns NULL, or the refusal's name when the executable cannot be read or SR_DISC_ID is not a
 * disc ID. A build without SR_BUILD_ID leaves the runtime field empty: the container refuses it
 * as no-runtime-identity on both sides. */
static const char *self_identity(void) {
    memset(&s_self, 0, sizeof s_self);
    if (!exe_identity(s_self_exe)) return "no-executable-identity";
    if (!disc_field(s_self_disc)) return "disc-id";
    for (unsigned i = 0; i < 32u; i++)
        s_self.executable[i] = (uint8_t)((hexval(s_self_exe[2u * i]) << 4) | hexval(s_self_exe[2u * i + 1u]));
    s_self.kind = NKSTATE_KIND_STATE;
    const char *build = sr_flight_build_id();
    const size_t n = build ? strlen(build) : 0u;
    if (n <= NKSTATE_RUNTIME_ID_LEN) memcpy(s_self.runtime, build, n);
    if (strcmp(s_self_disc, "-") != 0) memcpy(s_self.disc_id, s_self_disc, strlen(s_self_disc));
    s_self.flags = NKSTATE_FLAG_DETERMINISTIC_CLOCK;
    return NULL;
}

static char *s_ss_dir;             /* SR_SAVESTATE_DIR */
#define SS_AT_MAX 8u
static uint32_t s_ss_at[SS_AT_MAX]; /* SR_SAVESTATE_AT */
static size_t s_ss_at_count, s_ss_at_next;
static volatile int s_ss_key;      /* the save key: save at the next VBLANK */
static int s_ss_wrote;             /* the run wrote a user file (sr_savestate_user_write) */
static uint32_t s_ss_wrote_vcount;
static char s_ss_wrote_what[32];
static int s_ss_have_ckpt;         /* the recording holds a checkpoint line, the last at: */
static uint64_t s_ss_last_ckpt;

/* SR_SAVESTATE_AT: up to SS_AT_MAX ascending VBLANK numbers, comma-separated. */
static void savestate_parse_at(const char *at) {
    const char *p = at;
    if (!at || !at[0]) return;
    for (;;) {
        char num[16];
        const size_t n = strcspn(p, ",");
        uint32_t v;
        if (n == 0u || n >= sizeof num || s_ss_at_count == SS_AT_MAX) break;
        memcpy(num, p, n);
        num[n] = '\0';
        if (!parse_u32(num, &v) || (s_ss_at_count && v <= s_ss_at[s_ss_at_count - 1u])) break;
        s_ss_at[s_ss_at_count++] = v;
        p += n;
        if (*p == '\0') return;
        p++;
    }
    fprintf(stderr, "SR_SAVESTATE_AT: invalid value '%s'; must be 1 to %u ascending VBLANK numbers, "
                    "comma-separated\n", at, SS_AT_MAX);
    fflush(stderr);
    exit(1);
}

static void savestate_setup(const char *dir, const char *at) {
    const size_t n = strlen(dir);
    if (!s_self.runtime[0])
        die("SAVESTATE_REFUSED reason=no-runtime-identity frame=start detail=this build carries no "
            "SR_BUILD_ID, so nothing could tell its states from another build's");
    savestate_parse_at(at);
    s_ss_dir = (char *)malloc(n + 1u);
    if (!s_ss_dir) die("SAVESTATE_REFUSED reason=out-of-memory frame=start detail=the folder's name");
    memcpy(s_ss_dir, dir, n + 1u);
    s_ss_on = 1;
    record_header(s_self_exe, s_self_disc);
}

static void load_refused(const char *reason, const char *detail) {
    s_rr = RR_OFF;
    fprintf(stderr, "LOADSTATE_REFUSED reason=%s detail=%s\n", reason, detail && detail[0] ? detail : "-");
    fflush(stderr);
    exit(1);
}

/* SR_LOADSTATE: every check the container makes, then the recording becomes this run's replay. */
static void loadstate_setup(const char *path) {
    static RplySegment s_loaded;
    char detail[256] = "";
    NkStateBuf file = {0};
    s_verdict = "LOADSTATE";
    s_rep_state = 1;
    NkStateStatus status = nkstate_read_file(path, &file, detail, sizeof detail);
    if (status == NKSTATE_OK) {
        const NkStateExporter rply = {NKSTATE_RPLY_TAG, "replay", NKSTATE_RPLY_VERSION, rply_save, rply_load,
                                      &s_loaded};
        const NkStateExpect expect = {&s_self, 1, &rply, 1u};
        status = nkstate_restore(file.data, file.len, &expect, detail, sizeof detail);
    }
    nkstate_buf_free(&file);
    if (status != NKSTATE_OK) load_refused(nkstate_status_name(status), detail);
    s_rep_text = (char *)s_loaded.owned;
    s_loaded.owned = NULL;
    replay_parse();
    /* A state's own shape: the recording ends at the frame of its last checkpoint. */
    if (!s_rep_have_end_line || s_rep_ckpt_frame[s_rep_ckpt_count - 1u] != s_rep_end) refuse("not-a-state", 0);
    fprintf(stderr, "LOADSTATE: replaying to frame %llu (%zu checkpoint%s to check)\n",
            (unsigned long long)s_rep_end, s_rep_ckpt_count, s_rep_ckpt_count == 1u ? "" : "s");
    fflush(stderr);
}

/* ---- the mode ------------------------------------------------------------------------------ */

/* SR_DIRECT_STATE: unset, empty and 0 are off, 1 is on; another value stops the run. */
static int direct_asked(void) {
    const char *v = getenv("SR_DIRECT_STATE");
    if (!v || !v[0] || strcmp(v, "0") == 0) return 0;
    if (strcmp(v, "1") == 0) return 1;
    fprintf(stderr, "SR_DIRECT_STATE: invalid value '%s'; must be unset, empty, '0' or '1'\n", v);
    fflush(stderr);
    exit(1);
}

static char *s_direct_path;        /* the file a direct state is saved to, or NULL */
static const char *s_direct_load;  /* the one to load, or NULL */

/* Direct states (state_direct.h) use the same variables and the same identity, and none of the
 * recording: the scheduler's hooks do the work. */
static void direct_setup(const char *dir, const char *load, const char *at) {
    if (at && at[0] && !dir) die("SR_SAVESTATE_AT needs SR_SAVESTATE_DIR, the folder states are saved to");
    if (!dir && !load) die("SR_DIRECT_STATE=1 needs SR_SAVESTATE_DIR (save) or SR_LOADSTATE (load)");
    if (!sched_clock_deterministic())
        die("DIRECTSTATE_REFUSED reason=clock-not-deterministic frame=start detail=set "
            "SR_DETERMINISTIC_CLOCK=1: a direct state holds the guest's clock, not the host's");
    const char *why = self_identity();
    if (!why && !s_self.runtime[0]) why = "no-runtime-identity";
    if (why) {
        fprintf(stderr, "DIRECTSTATE_REFUSED reason=%s frame=start detail=this build cannot be told from "
                        "another\n", why);
        fflush(stderr);
        exit(1);
    }
    s_direct_load = load;
    if (dir) {
        static const char suffix[] = "-direct.nkstate";
        const char *disc = strcmp(s_self_disc, "-") != 0 ? s_self_disc : "NODISC";
        const size_t n = strlen(dir);
        const int slash = n && dir[n - 1u] != '/' && dir[n - 1u] != '\\';
        const size_t cap = n + 1u + strlen(disc) + sizeof suffix;
        savestate_parse_at(at);
        s_direct_path = (char *)malloc(cap);
        if (!s_direct_path) die("DIRECTSTATE_REFUSED reason=out-of-memory frame=start detail=the file's name");
        snprintf(s_direct_path, cap, "%s%s%s%s", dir, slash ? "/" : "", disc, suffix);
    }
    s_direct = 1;
    sched_set_savestate_host_paced(1);
}

static void rr_setup(void) {
    const char *rec = getenv("SR_RECORD");
    const char *rep = getenv("SR_REPLAY");
    const char *dir = getenv("SR_SAVESTATE_DIR");
    const char *load = getenv("SR_LOADSTATE");
    const char *at = getenv("SR_SAVESTATE_AT");
    const char *played = getenv("SR_RECORD_PLAYED");
    const int recording_file = rec && rec[0];
    const int replaying = rep && rep[0];
    const int saving = dir && dir[0];
    const int loading = load && load[0];
    s_rr = RR_OFF;
    if (played && played[0] && strcmp(played, "0") != 0) {
        if (strcmp(played, "1") != 0) die("SR_RECORD_PLAYED: invalid value; must be unset, empty, '0' or '1'");
        if (!recording_file) die("SR_RECORD_PLAYED needs SR_RECORD, the file the played run is recorded to");
        s_rec_played = 1;
    }
    if (direct_asked()) {
        if (recording_file || replaying)
            die("SR_DIRECT_STATE=1 cannot be combined with SR_RECORD or SR_REPLAY");
        direct_setup(saving ? dir : NULL, loading ? load : NULL, at);
        return;
    }
    if (at && at[0] && !saving) die("SR_SAVESTATE_AT needs SR_SAVESTATE_DIR, the folder states are saved to");
    if (!recording_file && !replaying && !saving && !loading) return;
    if (recording_file && replaying) die("SR_RECORD and SR_REPLAY are both set; a run does one or the other");
    if ((saving || loading) && (recording_file || replaying))
        die("SR_SAVESTATE_DIR and SR_LOADSTATE keep their own recording; SR_RECORD and SR_REPLAY cannot be "
            "combined with them");
    if (!sched_clock_deterministic()) {
        if (recording_file || replaying)
            die(recording_file ? "SR_RECORD needs SR_DETERMINISTIC_CLOCK=1: a run paced by the host clock cannot be replayed"
                               : "REPLAY_REFUSED reason=clock-not-deterministic line=0 (set SR_DETERMINISTIC_CLOCK=1)");
        die(loading ? "LOADSTATE_REFUSED reason=clock-not-deterministic detail=set SR_DETERMINISTIC_CLOCK=1"
                    : "SAVESTATE_REFUSED reason=clock-not-deterministic frame=start detail=SR_SAVESTATE_DIR needs "
                      "SR_DETERMINISTIC_CLOCK=1: a run paced by the host clock cannot be replayed");
    }
    if (recording_file) {
        s_rr_cadence.every = read_every();
        s_rr = RR_RECORD; /* first: a header that cannot be written stops the recording */
        record_setup(rec);
        if (s_rec_played) sched_set_savestate_host_paced(1);
    } else if (replaying) {
        replay_setup(rep);
        s_rr = RR_REPLAY;
    } else {
        const char *why = self_identity();
        if (why) {
            if (loading) load_refused(why, "this executable's identity or SR_DISC_ID could not be read");
            fprintf(stderr, "SAVESTATE_REFUSED reason=%s frame=start detail=this executable's identity or "
                            "SR_DISC_ID could not be read\n", why);
            fflush(stderr);
            exit(1);
        }
        if (loading) {
            loadstate_setup(load);
            s_rr = RR_REPLAY;
        }
        /* The header's cadence: a state's recording takes no periodic checkpoints. */
        s_rr_cadence.every = read_every();
        if (saving) savestate_setup(dir, at);
        /* A run that loads a state is paced from LOADSTATE_COMPLETE on (rr_complete). */
        if (saving && !loading) sched_set_savestate_host_paced(1);
    }
    if (atexit(rr_exit) != 0) die("replay: could not register the exit handler");
}

static void rr_complete(uint32_t vcount) {
    fprintf(stderr, "%s_COMPLETE frame=%" PRIu32 " checkpoints=%zu answers=%zu\n", s_verdict, vcount,
            s_rep_ckpt_count, s_rep_answ_count);
    fflush(stderr);
    s_rr = RR_COMPLETE;
    if (s_rep_state) sched_set_savestate_host_paced(1);
}

static void record_answer(uint32_t request, uint32_t pending, AnswResult result, const wchar_t *text, int cap) {
    char line[96u + 8u * SR_REPLAY_OSK_UNITS];
    int n = snprintf(line, sizeof line, "NKANSW v=1 call=osk request=%" PRIu32 " pending=%" PRIu32 " result=%s units=",
                     request, pending, k_answ_result[result]);
    if (n < 0) return;
    size_t len = (size_t)n;
    int units = 0;
    if (result == ANSW_OK)
        for (; units < cap - 1 && units < (int)SR_REPLAY_OSK_UNITS - 1 && text[units]; units++) {
            snprintf(line + len, 9u, "%08" PRIx32, (uint32_t)text[units]);
            len += 8u;
        }
    if (units == 0) line[len++] = '-'; /* cancelled, abandoned, open, or confirmed with no text */
    line[len++] = '\n';
    rec_put(line, len);
}

static void record_dialog(DlgResult result, const char *name) {
    char hex[2u * SR_REPLAY_DIALOG_NAME] = "-";
    if (result == DLG_YES && name)
        for (size_t i = 0; name[i] && i + 1u < SR_REPLAY_DIALOG_NAME; i++)
            snprintf(hex + 2u * i, 3u, "%02x", (unsigned)(unsigned char)name[i]);
    rec_line("NKDLG v=1 request=%" PRIu32 " pending=%" PRIu32 " result=%s name=%s\n", s_dlg_request, s_dlg_pending,
             k_dlg_result[result], hex);
}

/* The first divergent checkpoint arms the flight recorder, when SR_FLIGHT records (#2147): with
 * no SR_FLIGHT_TRIGGER mode armed, the record freezes at its newest event, so the bundle keeps
 * the events just before the divergence. One line says what happened. When it froze the record
 * and the ring no longer holds the newest event before the last matching checkpoint, a second
 * line names the trigger that makes the next run keep the first events after that checkpoint.
 * A mode the user armed is theirs: no second line. Without SR_FLIGHT it says nothing. */
static void flight_divergence(void) {
    SrFlightMark at;
    const int armed = sr_flight_replay_divergence(&at);
    if (armed == SR_FLIGHT_DIVERGENCE_OFF) return;
    if (armed == SR_FLIGHT_DIVERGENCE_FROZE)
        fprintf(stderr,
                "SR_FLIGHT: the replay mismatch froze the record at event %llu "
                "(SR_FLIGHT_TRIGGER=checkpoint:%" PRIu32 ":%" PRIu32 ":0)\n",
                (unsigned long long)at.sequence, at.kind, at.occurrence);
    else if (armed == SR_FLIGHT_DIVERGENCE_MODE)
        fputs("SR_FLIGHT: the replay mismatch left the armed SR_FLIGHT_TRIGGER mode in charge\n", stderr);
    else
        fputs("SR_FLIGHT: the record had stopped or held no event; the replay mismatch armed nothing\n", stderr);
    /* The frozen ring holds the last after + 1 events, so it still has the mark when they span it. */
    if (armed == SR_FLIGHT_DIVERGENCE_FROZE && s_rep_flight_ok && at.sequence - s_rep_flight.sequence > s_rep_flight.after)
        fprintf(stderr,
                "SR_FLIGHT: to keep the events after the last matching checkpoint (frame %" PRIu32 "), replay "
                "again with the same SR_FLIGHT and SR_FLIGHT_TRIGGER=checkpoint:%" PRIu32 ":%" PRIu32 ":%" PRIu32 "\n",
                s_rep_flight_frame, s_rep_flight.kind, s_rep_flight.occurrence, s_rep_flight.after);
}

/* This VBLANK's checkpoint (s_ckpt, just taken) goes into the save-state recording, after every
 * pad sample before it, so a state saved later checks it too. */
static void ss_note_checkpoint(uint32_t vcount) {
    if (!nk_ckpt_format(&s_ckpt, s_ckpt_line, sizeof s_ckpt_line)) return; /* checked by the caller */
    pad_flush();
    if (s_ss_have_ckpt && s_ss_last_ckpt == vcount) return;
    rec_put(s_ckpt_line, strlen(s_ckpt_line));
    s_ss_have_ckpt = 1;
    s_ss_last_ckpt = vcount;
}

static void rr_vblank(uint32_t vcount) {
    s_rr_vcount = vcount;
    s_rr_seen_vblank = 1;
    if (s_rr == RR_RECORD) {
        if (!cadence_due(&s_rr_cadence, vcount)) return;
        /* A keyboard request still open is written as far as it got, so a recording cut short
         * by _Exit still answers every poll before its last checkpoint. */
        if (s_osk_pending) record_answer(s_osk_request, s_osk_pending, ANSW_OPEN, NULL, 0);
        if (s_dlg_shown) record_dialog(DLG_OPEN, NULL);
        pad_flush(); /* every sample before this VBLANK's own */
        if (!ckpt_take(vcount) || !nk_ckpt_format(&s_ckpt, s_ckpt_line, sizeof s_ckpt_line)) {
            /* A person's game is not stopped for its recording. */
            if (s_rec_played) {
                rec_stop("a checkpoint did not fit (too many threads)");
                return;
            }
            die("SR_RECORD: a checkpoint did not fit (too many threads); the recording stops here");
        }
        rec_put(s_ckpt_line, strlen(s_ckpt_line));
        return;
    }
    if (s_rr != RR_REPLAY) return;
    /* A recording's checkpoints are checked on its cadence; a state's at their own frames, since
     * the last one is the save VBLANK, wherever it fell. */
    const int due = s_rep_state ? s_rep_ckpt_next < s_rep_ckpt_count && vcount >= s_rep_ckpt_frame[s_rep_ckpt_next]
                                : cadence_due(&s_rr_cadence, vcount);
    if (due && s_rep_ckpt_next < s_rep_ckpt_count) {
        char detail[96];
        NkCkptMismatch m;
        const size_t index = s_rep_ckpt_next;
        if (!nk_ckpt_parse(s_rep_ckpt[index], &s_rep_expect, detail, sizeof detail))
            refuse("malformed-checkpoint", 0);
        /* A replay checkpoint that does not fit (more threads than a checkpoint holds)
         * means the run has diverged from the recording here: this checkpoint's mismatch,
         * kind=overflow, in the one documented verdict shape. */
        const int taken = ckpt_take(vcount);
        const NkCkptDiff diff = taken ? nk_ckpt_compare(&s_rep_expect, &s_ckpt, &m) : NK_CKPT_SAME;
        if (!taken || diff != NK_CKPT_SAME) {
            fprintf(stderr, "%s_MISMATCH frame=%" PRIu32 " index=%zu kind=%s digest=%s\n", s_verdict, vcount, index,
                    taken ? nk_ckpt_diff_name(diff) : "overflow",
                    !taken || diff == NK_CKPT_FRAME ? "-" : m.name);
            flight_divergence();
            fflush(stderr);
            s_rr = RR_OFF;
            exit(1);
        }
        s_rep_ckpt_next++;
        s_rep_flight_ok = sr_flight_mark(&s_rep_flight);
        s_rep_flight_frame = vcount;
        if (s_ss_on) ss_note_checkpoint(vcount);
    }
    if (s_rep_ckpt_next == s_rep_ckpt_count && vcount >= s_rep_end) rr_complete(vcount);
}

/* Write the end of the recording. Any line can fail and stop it (rec_put). */
static void rec_finish(void) {
    if (s_osk_pending) record_answer(s_osk_request, s_osk_pending, ANSW_OPEN, NULL, 0);
    if (s_dlg_shown && s_rec_fp) record_dialog(DLG_OPEN, NULL);
    pad_flush();
    if (s_rr_seen_vblank && s_rec_fp) rec_line("NKREC_END frame=%" PRIu32 "\n", s_rr_vcount);
    if (!s_rec_fp) return;
    FILE *fp = s_rec_fp;
    s_rec_fp = NULL;
    s_rr = RR_OFF;
    if (fclose(fp) != 0) fputs("RECORDING_STOPPED: closing the recording failed; its end may be missing\n", stderr);
}

void sr_replay_quit_requested(void) {
    if (s_rr == RR_RECORD && s_rec_fp) rec_finish();
}

int sr_replay_played(void) {
    if (s_rr == RR_UNREAD) rr_setup();
    return s_rec_played;
}

int sr_replay_calendar(uint64_t *tick) {
    if (s_rr == RR_UNREAD) rr_setup();
    if (s_rep_have_calendar) {
        *tick = s_rep_calendar;
        return 1;
    }
    if (!s_rec_played) return 0;
    if (recording()) rec_line("NKCLK v=1 tick=%llu\n", (unsigned long long)*tick);
    return 1;
}

static void rr_exit(void) {
    if (s_rr == RR_RECORD && s_rec_fp) {
        rec_finish();
    } else if (s_rr == RR_REPLAY) {
        /* Not a pass: the run stopped before the recording was used up. */
        fprintf(stderr, "%s_NOT_RUN reached=%" PRIu32 " end=%llu checkpoints=%zu/%zu\n", s_verdict, s_rr_vcount,
                (unsigned long long)s_rep_end, s_rep_ckpt_next, s_rep_ckpt_count);
        fflush(stderr);
    }
}

/* ---- saving a state ------------------------------------------------------------------------ */

static void ss_refused(const char *reason, uint32_t vcount, const char *detail) {
    fprintf(stderr, "SAVESTATE_REFUSED reason=%s frame=%" PRIu32 " detail=%s\n", reason, vcount,
            detail && detail[0] ? detail : "-");
    fflush(stderr);
}

/* Save at this VBLANK, before its pad sample: the recording so far, this VBLANK's checkpoint and
 * the end line, in one RPLY segment. Reads guest state only; a refusal writes nothing. */
static void ss_save(uint32_t vcount) {
    char detail[320] = "";
    if (s_rr == RR_REPLAY) {
        snprintf(detail, sizeof detail, "a state is still loading; the run is live from frame %llu",
                 (unsigned long long)s_rep_end);
        ss_refused("not-quiet", vcount, detail);
        return;
    }
    if (s_osk_pending) {
        ss_refused("not-quiet", vcount, "the on-screen keyboard is open");
        return;
    }
    if (s_dlg_shown) {
        ss_refused("not-quiet", vcount, "a dialog is open");
        return;
    }
    if (sr_jpeg_initialized()) {
        ss_refused("not-quiet", vcount, "sceJpeg is open");
        return;
    }
    if (s_ss_wrote) {
        snprintf(detail, sizeof detail,
                 "the game wrote the Memory Stick or a user file (%s) at frame %" PRIu32 "; a load would "
                 "have to replay that write, which stage 1 never does", s_ss_wrote_what, s_ss_wrote_vcount);
        ss_refused("user-file-write", vcount, detail);
        return;
    }
    if (!ckpt_take(vcount) || !nk_ckpt_format(&s_ckpt, s_ckpt_line, sizeof s_ckpt_line)) {
        ss_refused("too-many-threads", vcount, "this VBLANK's checkpoint does not fit");
        return;
    }
    ss_note_checkpoint(vcount);
    if (s_ss_rec_failed) {
        ss_refused("out-of-memory", vcount, "the recording since boot did not fit in memory");
        return;
    }
    char end[48];
    const int end_len = snprintf(end, sizeof end, "NKREC_END frame=%" PRIu32 "\n", vcount);
    RecBuf payload = {0};
    if (end_len < 0 || !rec_buf_put(&payload, s_ss_rec.data, s_ss_rec.len) ||
        !rec_buf_put(&payload, end, (size_t)end_len)) {
        free(payload.data);
        ss_refused("out-of-memory", vcount, "copying the recording");
        return;
    }
    RplySegment seg = {payload.data, payload.len, NULL};
    const NkStateExporter rply = {NKSTATE_RPLY_TAG, "replay", NKSTATE_RPLY_VERSION, rply_save, rply_load, &seg};
    const NkStateRequirement required = {NKSTATE_RPLY_TAG, "replay"};
    NkStateBuf image = {0};
    NkStateStatus status = nkstate_capture(&s_self, &required, 1u, &rply, 1u, &image, detail, sizeof detail);
    free(payload.data);
    const char *disc = s_self_disc[0] && strcmp(s_self_disc, "-") != 0 ? s_self_disc : "NODISC";
    const size_t dir_len = strlen(s_ss_dir);
    const int slash = dir_len && s_ss_dir[dir_len - 1u] != '/' && s_ss_dir[dir_len - 1u] != '\\';
    const size_t path_cap = dir_len + 1u + strlen(disc) + sizeof ".nkstate";
    char *path = (char *)malloc(path_cap);
    if (status == NKSTATE_OK && !path) {
        status = NKSTATE_NO_MEMORY;
        snprintf(detail, sizeof detail, "the file's name");
    }
    if (status == NKSTATE_OK) {
        snprintf(path, path_cap, "%s%s%s.nkstate", s_ss_dir, slash ? "/" : "", disc);
        status = nkstate_write_file(path, &image, detail, sizeof detail);
    }
    if (status != NKSTATE_OK) {
        ss_refused(nkstate_status_name(status), vcount, detail);
    } else {
        fprintf(stderr, "SAVESTATE_SAVED frame=%" PRIu32 " bytes=%zu path=%s\n", vcount, image.len, path);
        fflush(stderr);
    }
    nkstate_buf_free(&image);
    free(path);
}

/* The save key or SR_SAVESTATE_AT asks for a state at this VBLANK. */
static int ss_asked(uint32_t vcount) {
    int want = 0;
    if (s_ss_key) {
        s_ss_key = 0;
        want = 1;
    }
    while (s_ss_at_next < s_ss_at_count && vcount >= s_ss_at[s_ss_at_next]) {
        s_ss_at_next++;
        want = 1;
    }
    return want;
}

static void ss_vblank(uint32_t vcount) {
    if (ss_asked(vcount)) ss_save(vcount);
}

int sr_direct_state_config(SrDirectStateConfig *out) {
    if (s_rr == RR_UNREAD) rr_setup();
    if (!s_direct) return 0;
    out->save_path = s_direct_path;
    out->load_path = s_direct_load;
    out->self = s_self;
    return 1;
}

int sr_direct_state_asked(uint32_t vcount) { return s_direct_path != NULL && ss_asked(vcount); }

uint32_t sr_direct_state_unreached(void) {
    return s_direct_path != NULL && s_ss_at_next < s_ss_at_count ? s_ss_at[s_ss_at_next] : 0u;
}

#if defined(SR_HLE_THREAD_SELFTEST)
static jmp_buf *s_test_stop;
void sr_replay_test_set_loading(int on) {
    s_rr = on ? RR_REPLAY : RR_OFF;
    s_rep_state = on != 0;
    s_verdict = on ? "LOADSTATE" : "REPLAY";
}
void sr_replay_test_set_stop(jmp_buf *stop) { s_test_stop = stop; }
#endif

void sr_savestate_user_write(const char *what) {
    if (s_rr == RR_UNREAD) rr_setup();
    if (s_rr == RR_REPLAY && s_rep_state) {
        /* Nothing is proven until the state's checkpoint matches: stop before the host file
         * changes. */
        s_rr = RR_OFF;
        fprintf(stderr, "LOADSTATE_STOPPED reason=user-file-write frame=%" PRIu32 " op=%s detail=the replay "
                        "reached a write to the Memory Stick or a user file before its check; nothing was "
                        "written\n", s_rr_vcount, what && what[0] ? what : "-");
        fflush(stderr);
#if defined(SR_HLE_THREAD_SELFTEST)
        if (s_test_stop) longjmp(*s_test_stop, 1);
#endif
        exit(1);
    }
    if (s_ss_on && !s_ss_wrote) {
        s_ss_wrote = 1;
        s_ss_wrote_vcount = s_rr_vcount;
        snprintf(s_ss_wrote_what, sizeof s_ss_wrote_what, "%s", what && what[0] ? what : "-");
    }
}

void sr_savestate_request(void) {
    if (s_rr == RR_UNREAD) rr_setup();
    if (!s_ss_on && !s_direct_path) {
        static int told;
        if (!told) {
            told = 1;
            ss_refused("off", s_rr_vcount,
                       "save states are off: start the run with SR_SAVESTATE_DIR and SR_DETERMINISTIC_CLOCK=1");
        }
        return;
    }
    s_ss_key = 1;
}

int sr_savestate_mode(void) {
    if (s_rr == RR_UNREAD) rr_setup();
    return s_ss_on || s_rep_state || s_direct;
}

void sr_replay_checkpoint_vblank(uint32_t vcount) {
    s_ckpt_taken = 0; /* the guest ran since the last call */
    if (s_stream_on != 0) stream_vblank(vcount);
    if (s_rr == RR_UNREAD) rr_setup();
    if (s_rr != RR_OFF || s_ss_on) rr_vblank(vcount);
    if (s_ss_on) ss_vblank(vcount);
}

/* After REPLAY_COMPLETE the recording may still hold input taken after its last checkpoint (the
 * last VBLANK's pad sample, a keyboard answer): it is served while it lasts, and each channel
 * goes live for good at the first input the recording does not hold. */
static int s_osk_live, s_dlg_live, s_pad_live;

static int serving_osk(void) { return s_rr == RR_REPLAY || (s_rr == RR_COMPLETE && !s_osk_live); }
static int serving_dialog(void) { return s_rr == RR_REPLAY || (s_rr == RR_COMPLETE && !s_dlg_live); }
static int serving_pad(void) { return s_rr == RR_REPLAY || (s_rr == RR_COMPLETE && !s_pad_live); }

static void missing(const char *call, uint32_t request, const char *what) {
    s_rr = RR_OFF;
    fprintf(stderr, "%s_MISSING_ANSWER call=%s request=%" PRIu32 " frame=%" PRIu32 " detail=%s\n", s_verdict, call,
            request, s_rr_vcount, what);
    fflush(stderr);
    exit(1);
}

static void missing_answer(const char *what) { missing("osk", s_osk_request, what); }

int sr_replay_osk_poll(const wchar_t *desc, const wchar_t *initial, wchar_t *out, int cap, uint32_t input_type,
                       SrReplayOskLive live) {
    /* The live contract's first answer, which opens no request: never counted or recorded. */
    if (!out || cap < 2) return 0;
    if (s_rr == RR_UNREAD) rr_setup();
    if (serving_osk()) {
        const char *why = NULL;
        const OskAnswer *a = s_osk_request < s_rep_answ_count ? &s_rep_answ[s_osk_request] : NULL;
        if (!a) {
            why = "no-recorded-request";
        } else if (s_osk_pending < a->pending) {
            s_osk_pending++;
            return SR_OSK_TEXT_PENDING;
        } else if (a->result == ANSW_OK) {
            const uint32_t n = a->nunits;
            if (n > (uint32_t)(cap > SR_REPLAY_OSK_UNITS ? SR_REPLAY_OSK_UNITS : cap) - 1u) {
                why = "answer-longer-than-field";
            } else {
                memcpy(out, a->units, (size_t)n * sizeof *out);
                out[n] = L'\0';
            }
        } else if (a->result != ANSW_CANCEL) {
            why = a->result == ANSW_OPEN ? "polled-past-recording" : "polled-after-abandon";
        }
        if (!why) {
            /* A save-state recording keeps the answer it served, so a later state holds it. */
            if (recording()) record_answer(s_osk_request, s_osk_pending, a->result, out, cap);
            s_osk_request++;
            s_osk_pending = 0;
            return a->result == ANSW_OK;
        }
        if (s_rr == RR_REPLAY) missing_answer(why);
        s_osk_live = 1; /* used up: the person answers from here */
    }
    const int answer = live(desc, initial, out, cap, input_type);
    if (!recording()) return answer;
    if (answer == SR_OSK_TEXT_PENDING) {
        s_osk_pending++;
        return answer;
    }
    /* A host that cannot show the keyboard declines the field, and the guest is told it was
     * cancelled (hle_utility.c, osk_decline_field): that is the answer the recording keeps, so a
     * replay serves the same cancel. The caller still gets SR_OSK_TEXT_UNAVAILABLE, to name it. */
    record_answer(s_osk_request, s_osk_pending, answer == 1 ? ANSW_OK : ANSW_CANCEL, out, cap);
    s_osk_request++;
    s_osk_pending = 0;
    return answer;
}

void sr_replay_osk_abandon(void (*live_abandon)(void)) {
    if (s_rr == RR_UNREAD) rr_setup();
    if (serving_osk()) {
        if (s_osk_pending == 0u) {
            if (s_rr == RR_REPLAY) return; /* no request open: nothing to abandon, as live */
        } else if (s_osk_request < s_rep_answ_count && s_rep_answ[s_osk_request].result == ANSW_ABANDONED &&
                   s_rep_answ[s_osk_request].pending == s_osk_pending) {
            if (recording()) record_answer(s_osk_request, s_osk_pending, ANSW_ABANDONED, NULL, 0);
            s_osk_request++;
            s_osk_pending = 0;
            return;
        } else if (s_rr == RR_REPLAY) {
            missing_answer("abandoned-unlike-recording");
        } else {
            s_osk_live = 1;
        }
    }
    if (recording() && s_osk_pending) {
        record_answer(s_osk_request, s_osk_pending, ANSW_ABANDONED, NULL, 0);
        s_osk_request++;
        s_osk_pending = 0;
    }
    live_abandon();
}

/* ---- the dialogs in the game window (hle_utility.c) --------------------------------------- */

static void dialog_next(void) {
    s_dlg_request++;
    s_dlg_pending = 0;
    s_dlg_shown = 0;
}

/* The recorded answer to the question in progress, or NULL past the recording. */
static const DlgAnswer *dialog_recorded(void) {
    return s_dlg_request < s_rep_dlg_count ? &s_rep_dlg[s_dlg_request] : NULL;
}

int sr_replay_dialog_host(int (*live)(void)) {
    if (s_rr == RR_UNREAD) rr_setup();
    if (serving_dialog()) {
        const DlgAnswer *a = dialog_recorded();
        if (a) {
            if (a->result != DLG_AT_ONCE && a->result != DLG_FAILED) return SR_DIALOG_HOST_SHOWN;
            if (recording()) record_dialog(a->result, NULL);
            dialog_next();
            return a->result == DLG_FAILED ? SR_DIALOG_HOST_FAILED : SR_DIALOG_HOST_NONE;
        }
        if (s_rr == RR_REPLAY) missing("dialog", s_dlg_request, "no-recorded-request");
        s_dlg_live = 1; /* used up: the window answers from here */
    }
    const int host = live();
    if (recording() && host != SR_DIALOG_HOST_SHOWN) {
        record_dialog(host == SR_DIALOG_HOST_FAILED ? DLG_FAILED : DLG_AT_ONCE, NULL);
        dialog_next();
    }
    return host;
}

int sr_replay_dialog_served(void) { return serving_dialog(); }

int sr_replay_dialog_opened(int opened) {
    if (opened) {
        s_dlg_shown = 1;
        s_dlg_pending = 0;
    } else if (serving_dialog()) {
        if (s_rr == RR_REPLAY) missing("dialog", s_dlg_request, "not-opened");
        s_dlg_live = 1;
    } else if (recording()) {
        record_dialog(DLG_AT_ONCE, NULL);
        dialog_next();
    }
    return opened;
}

int sr_replay_dialog_poll(char *name, int cap, SrReplayDialogLive live) {
    int answer;
    if (s_dlg_shown && serving_dialog()) {
        const DlgAnswer *a = dialog_recorded();
        if (a && s_dlg_pending < a->pending) {
            s_dlg_pending++;
            return SR_DIALOG_PENDING;
        }
        if (a && a->result == DLG_YES) {
            if (name && cap > 0) snprintf(name, (size_t)cap, "%s", a->name);
            answer = 1;
        } else if (a && a->result == DLG_NO) {
            answer = 2;
        } else if (a && (a->result == DLG_GONE || a->result == DLG_LOST)) {
            answer = a->result == DLG_LOST ? SR_DIALOG_LOST : SR_DIALOG_GONE;
        } else {
            if (s_rr == RR_REPLAY) missing("dialog", s_dlg_request, "polled-past-recording");
            /* The recording ended while the dialog was open. This run's window never opened
             * it, so it ends without an answer; the next one is the person's. */
            s_dlg_live = 1;
            answer = SR_DIALOG_GONE;
        }
    } else {
        answer = live(name, cap);
        if (answer == SR_DIALOG_PENDING) {
            s_dlg_pending++;
            return answer;
        }
    }
    if (recording())
        record_dialog(answer == 1 ? DLG_YES : answer == 2 ? DLG_NO : answer == SR_DIALOG_LOST ? DLG_LOST : DLG_GONE,
                      name);
    dialog_next();
    return answer;
}

void sr_replay_dialog_abandon(void (*live)(void)) {
    if (s_dlg_shown) {
        if (serving_dialog()) {
            const DlgAnswer *a = dialog_recorded();
            if (!a || a->result != DLG_ABANDONED || a->pending != s_dlg_pending) {
                if (s_rr == RR_REPLAY) missing("dialog", s_dlg_request, "abandoned-unlike-recording");
                s_dlg_live = 1;
            }
        }
        if (recording()) record_dialog(DLG_ABANDONED, NULL);
        dialog_next();
    }
    live();
}

/* ---- the pad sample (sr_ctrl_sample, hle_route.c) ---------------------------------------- */

/* Pad samples are numbered from 0 in call order. A run of equal samples is one NKPAD line. The
 * recorder and the replay keep their own count: a loaded state's run does both. */
static PadRun s_pad_run;          /* record: the run being built */
static int s_pad_run_open;
static uint64_t s_rec_pad_ordinal; /* record: the next sample's number */
static uint64_t s_pad_ordinal;     /* replay: the next sample's number */

static void pad_flush(void) {
    if (!s_pad_run_open || !recording()) return;
    if (s_pad_run.skip)
        rec_line("NKPAD v=1 first=%llu count=%llu value=skip\n", (unsigned long long)s_pad_run.first,
                 (unsigned long long)s_pad_run.count);
    else
        rec_line("NKPAD v=1 first=%llu count=%llu value=%08" PRIx32 ".%u.%u.%u\n",
                 (unsigned long long)s_pad_run.first, (unsigned long long)s_pad_run.count, s_pad_run.buttons,
                 (unsigned)s_pad_run.lx, (unsigned)s_pad_run.ly, (unsigned)s_pad_run.keyboard);
    s_pad_run_open = 0;
}

static int pad_same(const PadRun *a, const PadRun *b) {
    if (a->skip || b->skip) return a->skip && b->skip;
    return a->buttons == b->buttons && a->lx == b->lx && a->ly == b->ly && a->keyboard == b->keyboard;
}

static void pad_record(const PadRun *v) {
    if (s_pad_run_open && pad_same(&s_pad_run, v)) {
        s_pad_run.count++;
    } else {
        pad_flush();
        s_pad_run = *v;
        s_pad_run.first = s_rec_pad_ordinal;
        s_pad_run.count = 1u;
        s_pad_run_open = 1;
    }
    s_rec_pad_ordinal++;
}

/* Replay: the recorded run holding the next sample, or NULL past the recording. */
static const PadRun *pad_recorded(void) {
    while (s_rep_pad_next < s_rep_pad_count &&
           s_pad_ordinal >= s_rep_pad[s_rep_pad_next].first + s_rep_pad[s_rep_pad_next].count)
        s_rep_pad_next++;
    return s_rep_pad_next < s_rep_pad_count ? &s_rep_pad[s_rep_pad_next] : NULL;
}

static void pad_missing(const char *what) {
    s_rr = RR_OFF;
    fprintf(stderr, "%s_MISSING_ANSWER call=pad sample=%llu frame=%" PRIu32 " detail=%s\n", s_verdict,
            (unsigned long long)s_pad_ordinal, s_rr_vcount, what);
    fflush(stderr);
    exit(1);
}

int sr_replay_pad_live(void) {
    if (s_rr == RR_UNREAD) rr_setup();
    return s_rr == RR_OFF && !s_ss_on;
}

int sr_replay_pad_skip(int live_skip) {
    static const PadRun skip_run = {0u, 0u, 1, 0u, 0u, 0u, 0u};
    if (s_rr == RR_UNREAD) rr_setup();
    int skip = live_skip;
    if (serving_pad()) {
        const PadRun *r = pad_recorded();
        if (!r) {
            if (s_rr == RR_REPLAY) pad_missing("no-recorded-sample");
            s_pad_live = 1; /* used up: the pad is live from here */
        } else if (r->skip) {
            s_pad_ordinal++;
            skip = 1; /* the recorded run skipped this sample (a pause request), so this one does */
        } else {
            skip = 0;
        }
    }
    if (skip && recording()) pad_record(&skip_run);
    return skip;
}

int sr_replay_pad_sample(uint32_t *buttons, uint8_t *lx, uint8_t *ly, int *keyboard_took) {
    int replaced = 0;
    if (s_rr == RR_UNREAD) rr_setup();
    if (serving_pad()) {
        const PadRun *r = pad_recorded();
        if (!r || r->skip) {
            if (s_rr == RR_REPLAY) pad_missing(r ? "sampled-where-recording-skipped" : "no-recorded-sample");
            s_pad_live = 1;
        } else {
            *buttons = r->buttons;
            *lx = r->lx;
            *ly = r->ly;
            *keyboard_took = r->keyboard;
            s_pad_ordinal++;
            replaced = 1;
        }
    }
    if (recording()) {
        const PadRun v = {0u, 0u, 0, *buttons, *lx, *ly, (uint8_t)(*keyboard_took != 0)};
        pad_record(&v);
    }
    return replaced;
}

#if defined(SR_HLE_THREAD_SELFTEST)
void sr_replay_test_restart(void) {
    if (s_rec_fp) fclose(s_rec_fp);
    s_rec_fp = NULL;
    s_rec_len = 0u;
    s_rec_played = 0;
    s_rr = RR_UNREAD;
    memset(&s_rr_cadence, 0, sizeof s_rr_cadence);
    s_rr_vcount = 0u;
    s_rr_seen_vblank = 0;
    s_osk_request = s_osk_pending = s_dlg_request = s_dlg_pending = 0u;
    s_dlg_shown = s_osk_live = s_dlg_live = s_pad_live = 0;
    s_pad_run_open = 0;
    s_rec_pad_ordinal = s_pad_ordinal = 0u;
    free(s_rep_pad);
    free(s_rep_text);
    free(s_rep_ckpt);
    free(s_rep_ckpt_frame);
    free(s_rep_answ);
    free(s_rep_dlg);
    s_rep_pad = NULL;
    s_rep_text = NULL;
    s_rep_ckpt = NULL;
    s_rep_ckpt_frame = NULL;
    s_rep_answ = NULL;
    s_rep_dlg = NULL;
    s_rep_pad_count = s_rep_pad_next = s_rep_ckpt_count = s_rep_ckpt_next = s_rep_answ_count = s_rep_dlg_count = 0u;
    s_rep_have_calendar = s_rep_have_end_line = 0;
    s_rep_end = 0u;
}
#endif

#if defined(SR_HLE_THREAD_SELFTEST)
void sr_replay_test_serve_pad(const uint8_t stick[2]) {
    static PadRun run;
    run = (PadRun){0u, UINT32_MAX, 0, 0u, stick ? stick[0] : 128u, stick ? stick[1] : 128u, 0u};
    s_rep_pad = stick ? &run : NULL;
    s_rep_pad_count = stick ? 1u : 0u;
    s_rep_pad_next = 0u;
    s_pad_ordinal = 0u;
    s_rr = stick ? RR_REPLAY : RR_OFF;
}
#endif

const char *nk_ckpt_diff_name(NkCkptDiff diff) {
    switch (diff) {
    case NK_CKPT_SAME: return "same";
    case NK_CKPT_FRAME: return "frame";
    case NK_CKPT_NAMES: return "names";
    case NK_CKPT_DIGEST: return "digest";
    }
    return "unknown";
}
