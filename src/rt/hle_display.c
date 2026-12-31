// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors
// Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
// Modified by Nakagawa Recomp contributors, 2026-08-11.
// See NOTICE.md for upstream lineage and modification provenance.
// Derived from PPSSPP (https://github.com/hrydgard/ppsspp), GPL-2.0-or-later
// Copyright (c) 2012- PPSSPP Project and contributors

/* The display: sceDisplay, the vblank tick and frame presentation. Extracted from hle.c on
 * 2026-10-31 (#307). */

#include "hle_internal.h"
#include "state_direct.h" /* direct save states: the scanout (#2146) */
#include "ge_scene.h"
#include "replay_checkpoint.h" /* SR_REPLAY_CHECKPOINTS (#2147) */
#include "cheats.h"            /* the user's cheats at each VBLANK (#2639) */
#include <time.h>

#if defined(SR_GE_RENDERER_SEAM) && defined(SR_SDL3VK)
#include "ge_renderer.h"
#define DISPLAY_SYNC_GUEST_FB(desc) ge_renderer_get()->sync_guest_fb(desc)
#define DISPLAY_NOTE_GUEST_FLIP() ge_renderer_get()->note_guest_flip()
#elif defined(SR_SOFTWARE_ONLY)
/* The software GE writes guest VRAM directly. */
#define DISPLAY_SYNC_GUEST_FB(desc) ((void)(desc), GEGPU_SYNC_NO_TARGET)
#define DISPLAY_NOTE_GUEST_FLIP() ((void)0)
#else
#define DISPLAY_SYNC_GUEST_FB(desc) gegpu_sync_guest_fb(desc)
#define DISPLAY_NOTE_GUEST_FLIP() gegpu_note_guest_flip()
#endif

#ifdef _WIN32
uint64_t sr_host_monotonic_ms(void) { return GetTickCount64(); }
#else
uint64_t sr_host_monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0u;
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}
#endif

static int hle_present_trace_on(void) {
    static int enabled = -1;
    return hle_env_switch(&enabled, "SR_PRESENT_TRACE");
}
int      s_route_cols = 12, s_route_rows = 8;
int      s_route_learn;


int route_sig_bytes(void) { return s_route_cols * s_route_rows * 3; }
/* Test hook: run one observer sample exactly as the periodic sampler does and
 * report whether it produced an observation.  Exposed so the ownership rule --
 * the observer does not read the scanout until the guest owns it -- is testable
 * without a title, a route file or a GPU.  route_sample() is defined later in
 * this file, so the hook body lives beside it. */
int sr_route_test_sample(uint8_t *out);

/* sceDisplay: remember the framebuffer; vblank waits block until the next delivered vblank. */
static void dump_fb_fmt(const char *path, uint32_t fbaddr, int fmt, uint32_t stride);
static void dump_edram(const char *path);

/* The PSP keeps the current scanout state separate from the next-frame
 * request.  The host presentation path is an additional, rate-limited layer;
 * it must not be confused with the guest's display latch or VBLANK state. */
DisplayFrameState s_display_active = { 0x04000000u, 512, 3 };
DisplayFrameState s_display_latched = { 0x04000000u, 512, 3 };
int s_display_latched_pending;
/* Has the guest ever established a COMPLETE scanout state -- address, stride and
 * format all supplied by sceDisplaySetFrameBuf and applied to the active state?
 *
 * Until it has, the initializers above are the only thing s_display_active holds,
 * and they are a placeholder rather than an observation of anything.  The GE can
 * (and does) register a render target at 0x04000000 before the guest's first
 * SetFrameBuf, in whatever pixel format the display list asked for -- so a reader
 * that trusts the initializer's format decodes the buffer wrongly, and a reader
 * that hands the initializer to the GPU coherence boundary trips a mismatch alarm
 * that exists to catch genuine disagreements.
 *
 * Set only where s_display_active receives a complete guest-provided state: the
 * immediate (sync=0) path, and the VBLANK that applies a latched request.  A
 * latched request alone is not enough -- it publishes stride and format at once
 * but leaves the previous scanout address in place until the latch lands. */
int s_display_configured;
uint32_t s_last_flip_vcount = 0;   /* no-frame watchdog clock (see sr_vblank_tick) */

/* sceDisplaySetFrameBuf outcome accounting.
 *
 * A stretch with no presented frame has two completely different causes, and the
 * no-frame watchdog cannot distinguish them from the flip counter alone:
 *   - the guest never asks for a flip (its render/present loop is not reaching the
 *     call), or
 *   - the guest does ask and this handler refuses the request.
 * Those point at opposite subsystems, so record which one actually happened rather
 * than leaving the diagnosis to inference. Counters only; no behavior depends on
 * them, and the cost is a few increments per call. */
static struct {
    unsigned long calls, immediate, latched, rejected;
    uint32_t last_vcount, last_addr, last_sync;
    int32_t  last_stride, last_fmt;
    uint32_t last_err, last_err_vcount, last_err_addr, last_err_sync;
    int32_t  last_err_stride, last_err_fmt;
} s_setfb;
/* Highest 600-period bucket already reported for the current no-flip stretch.
 * VCOUNT advances by whole elapsed display periods at the scheduler source
 * latch (sr_display_advance_vcount), so a single serviced tick can carry the
 * no-flip distance across a 600 boundary without ever landing on a multiple of
 * 600 -- 598 -> 602 must still report exactly once.  Comparing bucket indices
 * detects the crossing; an exact-modulus test cannot.  Reset wherever
 * s_last_flip_vcount is reset so a fresh stretch starts at bucket 0. */
static uint32_t s_watchdog_bucket = 0;

/* Dark-picture watch (fbcap.h): the VBLANK of the latest picture probe, and the open dark
 * stretch. Probes ride on presents (display_present_active); reports are made per VBLANK
 * (sr_vblank_tick), beside the no-frame watchdog. */
uint32_t s_picture_probe_vcount = 0;
SrPictureWatch s_picture_watch;

/* A resumed frame closes one observed no-frame stretch. stderr is redirected
 * to the per-run boot-event log by the native launcher, so the parent player
 * can consume this event while the game is still running. */
static void hle_watchdog_note_present(void) {
    if (s_watchdog_bucket > 0u) {
        uint32_t diff = s_vcount - s_last_flip_vcount;
        fprintf(stderr,
                "BOOT_EVENT phase=resumed observation=frame_present "
                "no_frame_vblanks=%u\n", diff);
        fflush(stderr);
    }
    s_last_flip_vcount = s_vcount;
    s_watchdog_bucket = 0;
}

#ifdef SR_HLE_THREAD_SELFTEST
/* White-box view of the flip accounting for the conformance harness. The counters are
 * file-static because nothing outside this file may steer display state; the regression
 * needs to read them to prove a refused request is recorded rather than silently lost. */
void sr_display_test_flip_counts(unsigned long *calls, unsigned long *immediate,
                                 unsigned long *latched, unsigned long *rejected,
                                 uint32_t *last_err);
#endif

/* Record a refused sceDisplaySetFrameBuf and return the PSP error unchanged, so
 * every rejection path is accounted for in exactly one place. */
static uint32_t display_setframebuf_reject(uint32_t err, uint32_t addr, int32_t stride,
                                           int32_t fmt, uint32_t sync) {
    s_setfb.rejected++;
    s_setfb.last_err = err;
    s_setfb.last_err_vcount = s_vcount;
    s_setfb.last_err_addr = addr;
    s_setfb.last_err_stride = stride;
    s_setfb.last_err_fmt = fmt;
    s_setfb.last_err_sync = sync;
    return err;
}

/* A guest-VRAM dump is a publication boundary, not an ordinary present. The Vulkan
 * presenter deliberately queues its readback, so materialize only this display target
 * before exposing the legacy dump and refuse the artifact if the target cannot be made
 * current. NO_TARGET is a validated answer: it means guest memory is authoritative. */
static int snapshot_sync_ok(uint32_t fbaddr, uint32_t fmt, uint32_t stride, const char *what) {
    GeGpuFbDescriptor d = { fbaddr, fmt, stride, 480u, 272u };
    int rc = DISPLAY_SYNC_GUEST_FB(&d);
    if (rc == GEGPU_SYNC_OK || rc == GEGPU_SYNC_NO_TARGET) return 1;
    fprintf(stderr,
            "%s: snapshot synchronisation FAILED (rc=%d) for addr=0x%08x fmt=%u stride=%u "
            "480x272 -- refusing to publish stale or misread guest VRAM\n",
            what, rc, fbaddr, fmt, stride);
    return 0;
}
/* Which frame addresses a PSP takes (pspautotests c7536502bdaacb085d696e89ecfc079a9d508050,
 * tests/display/pointers.expected, 25 addresses): in the user and the kernel segments, cached or not,
 * all four views of video memory and everything from 0x08000000 to 0x0fffffff, memory or not. The host
 * shows only what display_host_span_valid takes; a present of anything else says so. */
static int display_address_valid(uint32_t addr) {
    const uint32_t segment = addr >> 28, place = addr & 0x0fffffffu;
    if (segment != 0u && segment != 4u && segment != 8u && segment != 0xau) return 0;
    return (place >= 0x04000000u && place < 0x04800000u) || place >= SR_RAM_BASE;
}

/* Validate the complete host-read span before the presenter dereferences it.
 * Negative PSP strides are accepted by the syscall contract but are not a
 * safe source for the top-left host read, so the host presentation is skipped
 * for those synthetic cases while the guest-visible state remains intact. */
static int display_host_span_valid(const DisplayFrameState *fb) {
    if (!fb->addr) return 1;
    if (fb->stride <= 0 || fb->fmt < 0 || fb->fmt > 3) return 0;
    uint32_t bpp = fb->fmt == 3 ? 4u : 2u;
    /* The readers (gui.c convert_fb_pixels, fb_decode_px, dump_fb_fmt, route_sample) take
     * 480 pixels from each of the 272 rows, so a legal stride narrower than 480 still reads
     * 480 pixels on the last row: the span is 271 strides plus the wider of one stride and
     * 480 pixels. For a stride of 480 or more this is the 272 strides it always was. */
    uint32_t stride = (uint32_t)fb->stride;
    uint32_t last_row_px = stride > 480u ? stride : 480u;
    uint32_t px, bytes, last;
    if (!sr_size_mul_ok(stride, 271u, &px) || !sr_size_add_ok(px, last_row_px, &px) ||
        !sr_size_mul_ok(px, bpp, &bytes) || bytes == 0u)
        return 0;
    uint32_t phys = (uint32_t)SR_PHYS(fb->addr);
    if (!sr_size_add_ok(phys, bytes - 1u, &last)) return 0;
    /* The readers take the bytes at the address itself. Those of video memory's other views lie
     * in the first 2 MB (sr_vram_cpu_address). */
    if (phys >= 0x04000000u && phys < 0x04800000u)
        if (last >= 0x04200000u) return 0;
    if (phys >= SR_RAM_BASE && phys < SR_GUEST_RAM_END)
        if (last >= SR_GUEST_RAM_END) return 0;
    return sr_guest_span_readable(fb->addr, bytes);
}

/* The last accepted CPU-backed image supplies a byte baseline. An accepted
 * GPU-resident image instead watches commits to its visible VRAM rows. Its
 * guest backing bytes can be stale, so no comparison or readback is needed. */
enum { SCANOUT_WIDTH = 480, SCANOUT_HEIGHT = 272 };
static struct {
    DisplayFrameState frame;
    int gpu;
    uint8_t pixels[SCANOUT_HEIGHT][SCANOUT_WIDTH * 4];
} s_shown_scanout;
static int s_present_used_gpu;

void sr_display_note_gpu_present(void) {
    s_present_used_gpu = 1;
}

#if defined(__3DS__) && defined(__arm__) && !defined(__thumb__)
/* Both rows were validated by the display path and live in separate allocations.
 * The caller checks 4-byte alignment and whole 32-byte blocks. */
static void display_copy_aligned_row(uint8_t *dst, const uint8_t *src, size_t bytes) {
    const uint8_t *end = src + bytes;
    __asm__ volatile (
        "1: ldmia %[src]!, {r4-r11}\n\t"
        "stmia %[dst]!, {r4-r11}\n\t"
        "cmp %[src], %[end]\n\t"
        "bne 1b"
        : [dst] "+&r" (dst), [src] "+&r" (src)
        : [end] "r" (end)
        : "r4", "r5", "r6", "r7", "r8", "r9", "r10", "r11", "memory", "cc");
}
#endif

static void display_remember_scanout(void) {
    const int previous_gpu = s_shown_scanout.gpu;
    const uint32_t bpp = s_display_active.fmt == 3 ? 4u : 2u;
    const uint32_t pitch = (uint32_t)s_display_active.stride * bpp;
    const uint32_t row_bytes = SCANOUT_WIDTH * bpp;
    s_shown_scanout.frame = s_display_active;
    s_shown_scanout.gpu = s_present_used_gpu;
    if (s_present_used_gpu) {
        /* The descriptor passed display_host_span_valid above. Watch only
         * the pixels the host displays, including when VRAM writes are aliased. */
        const uint32_t first = SR_PHYS(s_display_active.addr);
        const uint32_t end = first + (SCANOUT_HEIGHT - 1u) * pitch + row_bytes;
        ge_watch_cpu_scanout(first, end, pitch, row_bytes);
        return;
    }
    if (previous_gpu) ge_watch_cpu_scanout(0, 0, 0, 0);
    const uint8_t *src = SR_HOST_LINEAR(s_display_active.addr);
#if defined(__3DS__) && defined(__arm__) && !defined(__thumb__)
    if ((((uintptr_t)s_shown_scanout.pixels | (uintptr_t)src | pitch) & 3u) == 0u && row_bytes % 32u == 0u) {
        for (unsigned row = 0; row < SCANOUT_HEIGHT; row++)
            display_copy_aligned_row(s_shown_scanout.pixels[row], src + row * pitch, row_bytes);
    } else
#endif
    {
        for (unsigned row = 0; row < SCANOUT_HEIGHT; row++)
            memcpy(s_shown_scanout.pixels[row], src + row * pitch, row_bytes);
    }
#if defined(__3DS__) || defined(SR_HLE_THREAD_SELFTEST)
    sched_scanout_mark_clean();
#endif
}

static int display_scanout_matches(void) {
    const DisplayFrameState *fb = &s_display_active;
    const DisplayFrameState *shown = &s_shown_scanout.frame;
    return fb->addr == shown->addr && fb->fmt == shown->fmt && fb->stride == shown->stride;
}

#ifdef __3DS__
/* Full visible-row equality. The fallback also handles unaligned guest
 * backing and any size that would leave a partial eight-word block. */
typedef uint32_t ScanoutWord __attribute__((may_alias));

static int display_scanout_row_differs(const uint8_t *shown, const uint8_t *src, size_t bytes) {
    if (!bytes || (((uintptr_t)shown | (uintptr_t)src) & 3u) != 0u || bytes % 32u != 0u)
        return memcmp(shown, src, bytes) != 0;
#if defined(__arm__) && !defined(__thumb__)
    const uint8_t *end = shown + bytes;
    uint32_t different;
    __asm__ volatile (
        "1: ldmia %[a]!, {r4-r7}\n\t"
        "ldmia %[b]!, {r8-r11}\n\t"
        /* Once a lane differs, the later conditional tests preserve Z. */
        "teq r4, r8\n\t"
        "teqeq r5, r9\n\t"
        "teqeq r6, r10\n\t"
        "teqeq r7, r11\n\t"
        /* The second half is inside the validated 32-byte block. */
        "ldmeq %[a]!, {r4-r7}\n\t"
        "ldmeq %[b]!, {r8-r11}\n\t"
        "teqeq r4, r8\n\t"
        "teqeq r5, r9\n\t"
        "teqeq r6, r10\n\t"
        "teqeq r7, r11\n\t"
        "bne 2f\n\t"
        "cmp %[a], %[end]\n\t"
        "bne 1b\n\t"
        "mov %[different], #0\n\t"
        "b 3f\n\t"
        "2: mov %[different], #1\n\t"
        "3:\n\t"
        : [a] "+&r" (shown), [b] "+&r" (src), [different] "=&r" (different)
        : [end] "r" (end)
        : "r4", "r5", "r6", "r7", "r8", "r9", "r10", "r11", "memory", "cc");
    return different != 0;
#else
    const ScanoutWord *a = (const ScanoutWord *)(const void *)shown;
    const ScanoutWord *b = (const ScanoutWord *)(const void *)src;
    for (const ScanoutWord *end = a + bytes / sizeof *a; a != end; a += 8, b += 8) {
        if (((a[0] ^ b[0]) | (a[1] ^ b[1]) | (a[2] ^ b[2]) | (a[3] ^ b[3]) |
             (a[4] ^ b[4]) | (a[5] ^ b[5]) | (a[6] ^ b[6]) | (a[7] ^ b[7])) != 0u)
            return 1;
    }
    return 0;
#endif
}
#endif

#ifdef SR_HLE_THREAD_SELFTEST
unsigned sr_test_scanout_comparisons;
#endif

static int display_static_scanout_changed(void) {
    const DisplayFrameState *fb = &s_display_active;
    if (!s_display_configured || !fb->addr || !display_scanout_matches() || !gui_on())
        return 0;
    if (s_shown_scanout.gpu)
        return ge_scanout_written();
#if defined(__3DS__) || defined(SR_HLE_THREAD_SELFTEST)
    if (sched_scanout_batch_clean()) return 0;
#endif
#ifdef SR_HLE_THREAD_SELFTEST
    sr_test_scanout_comparisons++;
#endif
    /* The exact descriptor passed the host-read span check at presentation.
     * Check guest backing bytes, without syncing or changing GE ownership. */
    const uint32_t bpp = fb->fmt == 3 ? 4u : 2u;
    const size_t pitch = (size_t)fb->stride * bpp;
    const uint8_t *src = SR_HOST_LINEAR(fb->addr);
    for (unsigned row = 0; row < SCANOUT_HEIGHT; row++)
#ifdef __3DS__
        if (display_scanout_row_differs(s_shown_scanout.pixels[row], src + row * pitch, SCANOUT_WIDTH * bpp))
#else
        if (memcmp(s_shown_scanout.pixels[row], src + row * pitch, SCANOUT_WIDTH * bpp) != 0)
#endif
            return 1;
#if defined(__3DS__) || defined(SR_HLE_THREAD_SELFTEST)
    sched_scanout_mark_clean();
#endif
    return 0;
}

/* The keyboard as the window last showed it. It is taken before the present: the present hands the
 * window's keys to the keyboard after drawing it. */
static OskOverlay s_osk_shown;

/* Bytes of the visible picture, 272 rows of the stride. */
static uint32_t display_scanout_bytes(const DisplayFrameState *fb) {
    return (uint32_t)fb->stride * (fb->fmt == 3 ? 4u : 2u) * SCANOUT_HEIGHT;
}

/* A present of the active buffer that the display did not take: it was busy, or the output slot
 * was already used. The window then still shows an older picture, so sr_vblank_tick presents the
 * buffer again until the display takes it or the guest sets another one (#5631).
 *
 * A guest that sets a picture with sync=0 in every VBLANK period replaces the refused one before
 * the period is over. A retry at the VBLANK would show the older picture first and use up the
 * output slot of the newer one, which would be refused in turn and shown a VBLANK late, and so
 * on for as long as the guest keeps that pace. So the retry of such a flip lets one VBLANK pass:
 * it runs only once a whole period brought no new picture.
 *
 * Paced runs and save-state runs retry. A direct load presents the restored buffer to a new
 * window (hle_display_state_present), so the old window's refusal stays with that window. */
static struct {
    int pending;           /* the active buffer's present was refused */
    int let_pass;          /* VBLANKs to let pass before the first retry */
    int flipped;           /* a sync=0 flip since the last VBLANK */
    int flipped_before;    /* a sync=0 flip in the VBLANK period before that one */
} s_refused_present;

static int display_retries_refused_present(void) {
    extern int sched_vbl_paced(void);
    return sched_vbl_paced() || sr_savestate_mode();
}

/* Whether this VBLANK, which applied no new flip, presents the refused buffer again. */
static int display_refused_present_due(void) {
    if (!s_refused_present.pending) return 0;
    if (s_refused_present.let_pass) {
        s_refused_present.let_pass--;
        return 0;
    }
    /* Smooth motion holds this very picture and shows it itself (gui_ace_vblank). */
    if (ace_smooth_holds_newest()) {
        s_refused_present.pending = 0;
        return 0;
    }
    return 1;
}

/* Returns 1 when the presenter accepted the active framebuffer (the frame a present trace
 * reports as HOST_PRESENT_SUBMITTED), 0 when nothing was presented. */
static int display_present_frame(void) {
    s_refused_present.pending = 0;
    if (!display_scanout_matches()) {
        if (s_shown_scanout.gpu) ge_watch_cpu_scanout(0, 0, 0, 0);
        s_shown_scanout.frame.addr = 0;
        s_shown_scanout.gpu = 0;
    }
    if (!gui_on() || !s_display_active.addr) return 0;
    if (!display_host_span_valid(&s_display_active)) {
        fprintf(stderr, "DISPLAY_PRESENT: refusing invalid span addr=0x%08x stride=%d fmt=%d\n",
                s_display_active.addr, s_display_active.stride, s_display_active.fmt);
        return 0;
    }
    /* The same buffer shown again is a new game frame when the CPU wrote it since the last present
     * (the GE's own drawing is noted at the draw): the shown-scanout baseline is read before it
     * is replaced below. */
    if (sr_perf_enabled && display_static_scanout_changed()) sr_perf_note_render(s_display_active.addr, 1u);
    s_present_used_gpu = 0;
    const OskOverlay osk = *sr_osk_overlay_view();
    int presented = gui_present(s_display_active.addr, s_display_active.fmt,
                                (uint32_t)s_display_active.stride);
    s_refused_present.pending = !presented && display_retries_refused_present();
    if (presented) {
        display_remember_scanout();
        s_osk_shown = osk;
        if (sr_perf_enabled) sr_perf_present_frame(s_display_active.addr, display_scanout_bytes(&s_display_active),
                                                   s_vcount);
        SR_FLIGHT_RECORD_CLASS(SR_FLIGHT_CLASS_PRESENT, SR_FLIGHT_KIND_PRESENT_FRAME,
                               s_display_active.addr, (uint32_t)s_display_active.fmt,
                               (uint32_t)s_display_active.stride, s_vcount);
        if (hle_present_trace_on())
            fprintf(stderr, "HOST_PRESENT_SUBMITTED f=%u buf=0x%08x fmt=%d stride=%d\n",
                    s_vcount, s_display_active.addr, s_display_active.fmt,
                    s_display_active.stride);
        ge_transition_trace_check("present", s_vcount);
    }
    return presented != 0;
}

/* A probe verdict that ends a reported dark stretch is a boot event for the player. */
static void picture_probe_resumed(int verdict, uint32_t brightest) {
    /* The first visible probe of the run, once, on the CPU and the GPU path alike (the probe
     * reads the presented frame back from either): the content evidence tools/boot_gate.py
     * accepts when the first frame was black. It is sampled, so the vblank is the probe's. */
    uint32_t content_vblank = 0u, content_brightest = 0u;
    if (sr_picture_watch_take_first_content(&s_picture_watch, &content_vblank, &content_brightest)) {
        fprintf(stderr, "BOOT_EVENT phase=first_content vblank=%u brightest=%u\n",
                content_vblank, content_brightest);
        fflush(stderr);
    }
    if (verdict != SR_PICTURE_WATCH_RESUMED) return;
    fprintf(stderr, "BOOT_EVENT phase=resumed observation=picture brightest=%u\n", brightest);
    fflush(stderr);
}

/* Feed the result of a probe whose readback was still on the GPU when its present returned
 * (fbcap.h, deferred probe results), under the VBLANK the probe was taken. With block, wait
 * for the GPU: only when the result could change what the watch does next. */
static void picture_probe_collect(int block) {
    uint32_t brightest = 0u;
    int verdict = sr_picture_watch_collect(&s_picture_watch, block, &brightest);
    picture_probe_resumed(verdict, brightest);
}

/* Late pad sampling's input latency (ace.h), host-side only and kept only while the run's line
 * asks for pad=late: a frame was set since the last present, the
 * controller's read count (ctrl_read_seq) and the poll time of the newest sample read when it
 * was set, and the read count the last measured frame was charged with. A read is charged to the
 * first new frame set after it: a read after a frame's SetFrameBuf cannot be in that frame, and
 * one whose frame was presented never ages into a later one. A flip of a latched frame or of the
 * frame already shown leaves the read for the next new frame.
 *
 * Only a present the presenter took is counted. A new frame it refused is kept with its own read
 * (s_flip_unshown): the next present it takes shows that frame for the first time, unless a newer
 * frame replaced it. */
static int s_flip_set;
static uint64_t s_flip_read_seq;
static uint64_t s_flip_input_ns;
static uint64_t s_flip_counted_seq;
static int s_flip_unshown;
static uint64_t s_flip_unshown_read_seq;
static uint64_t s_flip_unshown_input_ns;

/* A flip is being submitted: the frame it shows, if new, is the one to measure. */
static void display_latency_flip(int new_frame) {
    if (!s_flip_set) return;
    s_flip_set = 0;
    if (!new_frame) return;
    s_flip_unshown = 1;
    s_flip_unshown_read_seq = s_flip_read_seq;
    s_flip_unshown_input_ns = s_flip_input_ns;
}

/* The presenter took the frame submitted at now_ns. A new frame set after a read no earlier frame
 * was charged with is measured from that read's poll. Any other present, a repeat of the frame
 * shown, pixels the CPU changed in it, or a new frame set with no read since the last measured
 * one, is counted, not measured: the age of an older read is not that frame's latency. */
static void display_latency_shown(uint64_t now_ns) {
    if (s_flip_unshown && s_flip_unshown_read_seq != s_flip_counted_seq) {
        s_flip_counted_seq = s_flip_unshown_read_seq;
        if (now_ns > s_flip_unshown_input_ns) ace_note_input_latency(now_ns - s_flip_unshown_input_ns);
    } else {
        ace_note_frame_without_read();
    }
    s_flip_unshown = 0;
}

/* Present the active framebuffer, then close this frame's capture (fbcap.h): the presenter
 * that showed the frame has already serviced an armed capture, and an arm nobody serviced
 * (a skipped output slot, a presenter that declined the frame) resolves here as "nothing
 * attempted", so a later present can never publish this frame's path with newer pixels.
 * Returns whether the presenter accepted the frame (display_present_frame). */
static int display_present_active(int guest_flip) {
    ge_thread_gate(GE_THREAD_WAIT_PRESENT);
    /* Dark-picture watch (fbcap.h): every SR_PICTURE_PROBE_EVERY VBLANKs, a present no file
     * capture wanted carries a picture probe. A presenter that serves it from host memory
     * does so inside this present, so its result is taken right after; one that reads it
     * back from the GPU leaves it in flight, and its result is collected without waiting by
     * a later present or VBLANK. A probe still in flight when the next one is due (a GPU
     * more than SR_PICTURE_PROBE_EVERY VBLANKs behind) is waited for, so the cadence holds. */
    picture_probe_collect(0);
    if (s_picture_watch.pending && s_vcount - s_picture_probe_vcount >= SR_PICTURE_PROBE_EVERY)
        picture_probe_collect(1);
    int probe = 0;
    if (!s_picture_watch.pending && !sr_capture_is_armed() && gui_on() &&
        s_display_active.addr &&
        s_vcount - s_picture_probe_vcount >= SR_PICTURE_PROBE_EVERY &&
        display_host_span_valid(&s_display_active))
        probe = sr_capture_arm_probe();
    /* The game's own rate (ace.h) and Ace Mode's 30 Hz detector see every flip here, before the
     * presenter's own slot rule can drop a second flip in one VBLANK. With Ace off, only the
     * buffer's address and the VBLANK are read. */
    int new_frame = 0;
    if (guest_flip && s_display_active.addr) ace_note_title_flip(s_display_active.addr, s_vcount);
    if (guest_flip && g_ace_on && s_display_active.addr) {
        uint32_t bytes = (uint32_t)(s_display_active.stride > 0 ? s_display_active.stride : 512) *
                         272u * (s_display_active.fmt == 3 ? 4u : 2u);
        new_frame = ace_flip(s_display_active.addr & 0x1FFFFFu, bytes, s_vcount,
                             sr_host_monotonic_ms() * 1000000ull);
    }
    const int measure = ace_pad_requested();
    const uint64_t submitted_ns = measure ? sched_host_now_ns() : 0u;
    if (measure && guest_flip) display_latency_flip(new_frame);
    if (guest_flip) {
        /* The recording and host mip-chain windows count the guest's flips
         * before the presenter's slot rule can drop any. */
        sr_videorec_guest_flip();
        DISPLAY_NOTE_GUEST_FLIP();
    }
    const int presented = display_present_frame();
    if (presented && measure) display_latency_shown(submitted_ns);
    sr_capture_cancel();
    uint32_t brightest;
    if (probe && sr_capture_probe_take(&brightest)) {
        s_picture_probe_vcount = s_vcount;
        picture_probe_resumed(sr_picture_watch_probe(&s_picture_watch, s_vcount, brightest),
                              brightest);
    } else if (probe && sr_capture_probe_in_flight()) {
        s_picture_probe_vcount = s_vcount;
        sr_picture_watch_probe_sent(&s_picture_watch, s_vcount);
    }
    return presented;
}

/* ---- route observation (issue #64) ------------------------------------------------
 *
 * Decode one presented pixel. fmt: 0=5650, 1=5551, 2=4444, 3=8888 -- the same table
 * dump_fb_fmt writes its PPMs from, factored out so the route signature and the capture
 * files can never disagree about what a frame looked like. */
static void fb_decode_px(uint32_t fbaddr, int fmt, uint32_t stride, int x, int y,
                         unsigned char rgb[3]) {
    if (fmt == 3) {
        /* The pixel's own bytes: a 32-bit load of 0x04084000 is answered with the GE status
         * word (sr_r32), which replaced pixel (0,264) of the usual stride-512 framebuffer at
         * 0x04000000 in every snapshot and route sample. The presenter reads VRAM literally
         * for the same reason (gui.c convert_fb_pixels). */
        uint32_t a = fbaddr + (uint32_t)(y * (int)stride + x) * 4;
        rgb[0] = MEM_R8(a); rgb[1] = MEM_R8(a + 1u); rgb[2] = MEM_R8(a + 2u);
        return;
    }
    uint16_t p = MEM_R16(fbaddr + (uint32_t)(y * (int)stride + x) * 2);
    if (fmt == 1) {
        rgb[0] = (unsigned char)(((p) & 0x1F) * 255 / 31);
        rgb[1] = (unsigned char)(((p >> 5) & 0x1F) * 255 / 31);
        rgb[2] = (unsigned char)(((p >> 10) & 0x1F) * 255 / 31);
    } else if (fmt == 2) {
        rgb[0] = (unsigned char)(((p) & 0xF) * 17);
        rgb[1] = (unsigned char)(((p >> 4) & 0xF) * 17);
        rgb[2] = (unsigned char)(((p >> 8) & 0xF) * 17);
    } else {
        rgb[0] = (unsigned char)(((p) & 0x1F) * 255 / 31);
        rgb[1] = (unsigned char)(((p >> 5) & 0x3F) * 255 / 63);
        rgb[2] = (unsigned char)(((p >> 11) & 0x1F) * 255 / 31);
    }
}

/* The presenter queues its readback, so guest VRAM has to be made current before it can
 * be believed -- the same boundary snapshot_sync_ok() enforces for published captures.
 * Reporting is bounded because a route samples repeatedly and a systematic sync failure
 * would otherwise bury the ROUTE_FAIL that follows it. */
static int route_sync_fb(void) {
    GeGpuFbDescriptor d = { s_display_active.addr, (uint32_t)s_display_active.fmt,
                            (uint32_t)s_display_active.stride, 480u, 272u };
    int rc = DISPLAY_SYNC_GUEST_FB(&d);
    if (rc == GEGPU_SYNC_OK || rc == GEGPU_SYNC_NO_TARGET) return 1;
    static int warned = 0;
    if (warned < 3) {
        warned++;
        fprintf(stderr, "ROUTE: framebuffer synchronisation failed (rc=%d); no observation "
                        "this sample\n", rc);
    }
    return 0;
}

/* Mean R/G/B of a fixed 4x4 subgrid of each cell. Subsampling rather than averaging every
 * pixel keeps the observation cheap enough that it cannot pace the run it is measuring:
 * at the default 12x8 grid this reads 1536 pixels, once every SAMPLE_EVERY vblanks, and
 * only while a WAIT or EXPECT is pending. */
int route_sample(uint8_t *out) {
    /* Nothing to observe before the guest owns the scanout state: see
     * s_display_configured.  This is deliberately checked ahead of
     * route_sync_fb() so the observer never hands the GPU coherence boundary a
     * placeholder descriptor -- doing so raised a `snapshot sync refused'
     * mismatch during ordinary boot, which reads exactly like the genuine
     * disagreement that check exists to report. */
    if (!s_display_configured) return 0;
    if (!s_display_active.addr || !display_host_span_valid(&s_display_active)) return 0;
    if (!route_sync_fb()) return 0;
    uint32_t stride = (uint32_t)s_display_active.stride;
    if (!stride) stride = 512;
    int fmt = s_display_active.fmt;
    int k = 0;
    for (int cy = 0; cy < s_route_rows; cy++)
        for (int cx = 0; cx < s_route_cols; cx++) {
            unsigned sum[3] = { 0, 0, 0 };
            for (int sy = 0; sy < 4; sy++)
                for (int sx = 0; sx < 4; sx++) {
                    int x = (cx * 480) / s_route_cols + (sx * (480 / s_route_cols)) / 4;
                    int y = (cy * 272) / s_route_rows + (sy * (272 / s_route_rows)) / 4;
                    if (x > 479) x = 479;
                    if (y > 271) y = 271;
                    unsigned char rgb[3];
                    fb_decode_px(s_display_active.addr, fmt, stride, x, y, rgb);
                    sum[0] += rgb[0]; sum[1] += rgb[1]; sum[2] += rgb[2];
                }
            out[k++] = (uint8_t)(sum[0] / 16);
            out[k++] = (uint8_t)(sum[1] / 16);
            out[k++] = (uint8_t)(sum[2] / 16);
        }
    return 1;
}

int sr_route_test_sample(uint8_t *out) { return route_sample(out); }

/* SR_ROUTE_LEARN: print the signature of one frame. Authoring a checkpoint means looking
 * at a captured frame and deciding what screen it is, so the signature has to be emitted
 * for exactly the vblanks that are captured -- otherwise the author is transcribing a
 * signature from a frame they never saw. Called from the periodic sampler and again from
 * the capture path, deduplicated by vblank. */
void route_learn_emit(uint32_t v, const uint8_t *sig) {
    static uint32_t last = UINT32_MAX;
    uint8_t local[ROUTE_SIG_MAX];
    char hex[ROUTE_SIG_MAX * 2 + 1];
    int n = route_sig_bytes();
    if (v == last) return;
    if (!sig) {
        if (!route_sample(local)) return;
        sig = local;
    }
    last = v;
    for (int i = 0; i < n; i++) snprintf(hex + i * 2, 3, "%02x", sig[i]);
    fprintf(stderr, "ROUTE_SIG v=%u %s\n", v, hex);
}

/* ---- present-truthful frame capture (issue #57) -----------------------------------
 *
 * The capture-slot policy (fbcap_policy.h) decides who owns the next present:
 *   - SR_FBDUMP owns the first present whose vblank reaches the SR_FBDUMP threshold and
 *     publishes "present_source.ppm"; the FBDUMP block below then exits with a policy
 *     verdict (success only if the capture was actually published).
 *   - SR_FBSNAP owns every present selected by the <N>/<AFTER>/<WINDOWS> gates and
 *     publishes build/snapshots/frame_%04u.ppm (rotating) or frame_v<vcount>.ppm
 *     (windows). The legacy VRAM-side snap_*.ppm oracle file is kept beside it with its
 *     exact historical naming, so existing routes and tooling are unaffected.
 *
 * The arm MUST run before the present call so the recorded frame is exactly the one
 * being presented. Whichever presenter shows the frame (Vulkan window, GDI window or the
 * headless offscreen sink) publishes it through the presenter-neutral capture service
 * (fbcap.h), and display_present_active() resolves an arm no presenter serviced, so a
 * published capture always corresponds to a presented frame. */
#define SR_FBSNAP_MAX_WINDOWS 8
static uint32_t s_fbsnap_win_lo[SR_FBSNAP_MAX_WINDOWS], s_fbsnap_win_hi[SR_FBSNAP_MAX_WINDOWS];
static int s_fbsnap_win_n = 0;
static int s_fbsnap_win_parsed;  /* SR_FBSNAP_WINDOWS is read once per process */
static int s_fbsnap_every = -1;  /* cadence latched by the first FBSNAP-owned present */
static uint32_t s_fbsnap_after;  /* SR_FBSNAP_AFTER, latched with the cadence */
static uint32_t s_fbsnap_last;   /* vcount of the last accepted FBSNAP arm */
static char s_fbcap_armed[128];  /* path armed for the CURRENT frame's present ("" = none) */
static char s_fbcap_legacy[64];  /* legacy snap_*.ppm path for the same frame ("" = none) */
uint32_t s_vramdump_vblanks[SR_VRAMDUMP_MAX_VBLANKS];
unsigned s_vramdump_count;
_Static_assert(SR_VRAMDUMP_MAX_VBLANKS <= GE_VRAM_CAPTURE_MAX,
               "the VRAM viewer's Capture row can offer every SR_VRAMDUMP capture");
unsigned s_vramdump_done;
static char s_vramdump_dir[768];

void vramdump_init_once(void) {
    static int initialized;
    const char *selection, *directory;
    const char *cursor;
    if (initialized) return;
    initialized = 1;
    selection = getenv("SR_VRAMDUMP");
    if (!selection || !selection[0]) return;
    directory = getenv("SR_VRAMDUMP_DIR");
    if (!directory || !directory[0] || strlen(directory) >= sizeof s_vramdump_dir) {
        fprintf(stderr, "VRAMDUMP CONFIG_FAIL (SR_VRAMDUMP_DIR must name an existing output directory)\n");
        return;
    }
    memcpy(s_vramdump_dir, directory, strlen(directory) + 1u);
    cursor = selection;
    while (*cursor) {
        char *end = NULL;
        unsigned long value;
        if (s_vramdump_count >= SR_VRAMDUMP_MAX_VBLANKS || *cursor < '0' || *cursor > '9')
            goto invalid;
        errno = 0;
        value = strtoul(cursor, &end, 10);
        if (errno == ERANGE || end == cursor || value > UINT32_MAX || (*end && *end != ','))
            goto invalid;
        for (unsigned i = 0; i < s_vramdump_count; i++)
            if (s_vramdump_vblanks[i] == (uint32_t)value) goto invalid;
        s_vramdump_vblanks[s_vramdump_count++] = (uint32_t)value;
        if (!*end) break;
        cursor = end + 1;
        if (!*cursor) goto invalid;
    }
    if (!s_vramdump_count) goto invalid;
    fprintf(stderr, "VRAMDUMP enabled selections=%u\n", s_vramdump_count);
    return;

invalid:
    s_vramdump_count = 0;
    fprintf(stderr, "VRAMDUMP CONFIG_FAIL (expected up to %u unique decimal vblank values)\n",
            SR_VRAMDUMP_MAX_VBLANKS);
}

/* Called right after display_present_active() with its answer. PASS must only ever mean a
 * presented frame, and only the presenter knows whether it took this one: it may decline
 * after every check made here (an output slot already used in this scanout, a busy display),
 * which can drop most flips on the deterministic clock without a recording (#3650). The capture is
 * written only for a present the presenter accepted, from the framebuffer it was handed; no
 * guest code has run since. Every present counts, a repeat of a changed static scanout too: it
 * can take the vblank's slot, and the guest's own flip is then declined. A selected vblank with
 * no accepted present stays selected, and vramdump_note_vblank() reports it NOT_CAPTURED once
 * it has passed. */
static void vramdump_after_present(uint32_t vcount, const DisplayFrameState *fb, int presented) {
    vramdump_init_once();
    if (!s_vramdump_count || !fb || !presented) return;
    if (!fb->addr || !display_host_span_valid(fb)) return;
    for (unsigned i = 0; i < s_vramdump_count; i++) {
        unsigned bit = 1u << i;
        if (s_vramdump_vblanks[i] != vcount || (s_vramdump_done & bit)) continue;
        s_vramdump_done |= bit;
        if (ge_vramdump_write(s_vramdump_dir, vcount, fb->addr,
                              (uint32_t)fb->stride, (uint32_t)fb->fmt))
            fprintf(stderr, "VRAMDUMP vblank=%u PASS\n", vcount);
        else
            fprintf(stderr, "VRAMDUMP vblank=%u FAIL (see diagnostic above)\n", vcount);
        break;
    }
}

static void fbcap_parse_windows_once(void) {
    if (s_fbsnap_win_parsed) return;
    s_fbsnap_win_parsed = 1;
    const char *w = getenv("SR_FBSNAP_WINDOWS");
    if (!w || !w[0]) return;
    const char *p = w;
    while (*p && s_fbsnap_win_n < SR_FBSNAP_MAX_WINDOWS) {
        char *end = NULL;
        unsigned long lo = strtoul(p, &end, 10);
        if (end == p) break;
        if (*end != '-') { p = end; while (*p == ',') p++; continue; }
        p = end + 1;
        unsigned long hi = strtoul(p, &end, 10);
        if (end == p) break;
        p = end;
        s_fbsnap_win_lo[s_fbsnap_win_n] = (uint32_t)lo;
        s_fbsnap_win_hi[s_fbsnap_win_n] = (uint32_t)hi;
        s_fbsnap_win_n++;
        while (*p == ',') p++;
    }
    for (int i = 0; i < s_fbsnap_win_n; i++)
        fprintf(stderr, "FBSNAP_WINDOW[%d] = %u..%u\n", i, s_fbsnap_win_lo[i], s_fbsnap_win_hi[i]);
    if (s_fbsnap_win_n == 0)
        fprintf(stderr, "FBSNAP_WINDOWS: could not parse '%s' -- no windows active\n", w);
}

/* Screenshot key (fbcap.h): a pending request arms this present as a PNG under
 * <user data>/screenshots/, named by sr_screenshot_name() from the disc ID the launcher exports
 * and the local time. It arms only a frame a presenter will be handed, and only while no developer
 * capture owns the slot; a present nobody serviced leaves the request pending for the next one. */
static char s_shot_path[1024];

/* Through the platform layer's wide-path call: a user data folder on a non-ASCII path (an accented
   or Japanese user name) still finds a screenshot already saved in this second. */
static int shot_file_exists(const char *path) {
    return nk_platform_file_exists(path) ? 1 : 0;
}

static void screenshot_arm_for_present(const DisplayFrameState *fb, int framebuf_set) {
    s_shot_path[0] = '\0';
    if (!sr_screenshot_pending()) return;
    if (!gui_on() || !framebuf_set || !display_host_span_valid(fb)) return;
    char root[768];
    flash0_user_data_root(root, sizeof root);
    if (!root[0]) {
        sr_screenshot_clear();
        fprintf(stderr, "SCREENSHOT: not saved (no user data folder)\n");
        return;
    }
    time_t now = time(NULL);
    const struct tm *lt = localtime(&now);
    if (!lt) {
        sr_screenshot_clear();
        fprintf(stderr, "SCREENSHOT: not saved (no local time)\n");
        return;
    }
    const struct tm t = *lt;
    for (int seq = 1; seq <= 99 && !s_shot_path[0]; seq++) {
        char name[96];
        if (!sr_screenshot_name(getenv("SR_DISC_ID"), t.tm_year + 1900, t.tm_mon + 1, t.tm_mday,
                                t.tm_hour, t.tm_min, t.tm_sec, seq, name, sizeof name))
            break;
        if (!sr_screenshot_path(root, name, s_shot_path, sizeof s_shot_path) ||
            shot_file_exists(s_shot_path))
            s_shot_path[0] = '\0';
    }
    if (!s_shot_path[0]) {
        sr_screenshot_clear();
        fprintf(stderr, "SCREENSHOT: not saved (no free file name)\n");
        return;
    }
    if (!sr_capture_arm(s_shot_path)) s_shot_path[0] = '\0';   /* slot busy: the next present */
}

int sr_texdump_folder_for_run(char *out, size_t outsz) {
    char root[768];
    flash0_user_data_root(root, sizeof root);
    return sr_texdump_folder(root, getenv("SR_DISC_ID"), out, outsz);
}

/* After the present: report and take the request once a presenter published or failed it. */
static void screenshot_after_present(void) {
    if (!s_shot_path[0]) return;
    int result = sr_capture_result();
    if (result != 0) {
        sr_screenshot_clear();
        const char *base = strrchr(s_shot_path, '/');
        fprintf(stderr, "SCREENSHOT: %s %s\n", result > 0 ? "saved" : "failed",
                base ? base + 1 : s_shot_path);
    }
    s_shot_path[0] = '\0';
}

/* Decide per present whether the NEXT present must be recorded, and arm it before the
 * present call. Host-side gate only: no guest work is skipped, no timing is changed,
 * and the frames that do get captured are byte-identical to an ungated run. */
static const char *fbcap_arm_for_present(uint32_t vcount, const DisplayFrameState *fb,
                                         int guest_flip, int framebuf_set) {
    s_fbcap_armed[0] = '\0';
    s_fbcap_legacy[0] = '\0';
    /* SR_FBSNAP_WINDOWS alone selects FBSNAP (every present inside the windows), so the
     * windows are parsed before the capture-owner decision (sr_fbcap_owner()), which uses
     * the same effective cadence as the gate below (sr_fbcap_snap_every). */
    fbcap_parse_windows_once();
    int fbsnap_every = sr_fbcap_snap_every(getenv("SR_FBSNAP"), s_fbsnap_win_n > 0);
    int owner = sr_fbcap_owner(sr_fbcap_env_on("SR_FBDUMP"), fbsnap_every > 0);
    /* FBSNAP observes submitted pictures. FBDUMP and screenshots keep their
     * explicit guest flip boundaries. The usual per-VBLANK cadence still applies. */
    if (!guest_flip && owner != SR_FBCAP_FBSNAP) return NULL;
    if (owner == SR_FBCAP_NONE) {
        screenshot_arm_for_present(fb, framebuf_set);
        return NULL;
    }
    if (sr_screenshot_pending()) {
        /* A developer capture owns the slot for the whole run: say so instead of holding the
         * request until a present that never comes. */
        sr_screenshot_clear();
        fprintf(stderr, "SCREENSHOT: not saved (SR_FBDUMP or SR_FBSNAP owns the capture slot)\n");
    }
    /* Arm only a frame display_present_active() will hand to a presenter. With no presenter
     * (no --gui, or none initialised) there is nothing to capture, so neither the capture nor
     * its legacy VRAM-side snapshot is taken. */
    if (!gui_on() || !framebuf_set || !display_host_span_valid(fb)) return NULL;
    if (owner == SR_FBCAP_FBDUMP) {
        const char *fd = getenv("SR_FBDUMP");
        if (!fd || vcount < (uint32_t)atoi(fd)) return NULL;
        if (!sr_fbcap_path(SR_FBCAP_FBDUMP, 0, s_fbcap_armed, sizeof s_fbcap_armed))
            return NULL;
        if (!sr_capture_arm(s_fbcap_armed)) {
            /* A refused arm must not leave a path behind: the report below would
             * otherwise print a stale result from an earlier capture. */
            s_fbcap_armed[0] = '\0';
            s_fbcap_legacy[0] = '\0';
            return NULL;
        }
        return s_fbcap_armed;
    }
    /* SR_FBSNAP: <N> every / AFTER / WINDOWS gates. */
    {
        if (s_fbsnap_every < 0) {    /* only an FBSNAP owner gets here: fbsnap_every >= 1 */
            s_fbsnap_every = fbsnap_every;
            const char *a = getenv("SR_FBSNAP_AFTER");
            unsigned long av = a && a[0] ? strtoul(a, NULL, 10) : 0ul;
            s_fbsnap_after = av > UINT32_MAX ? UINT32_MAX : (uint32_t)av;
        }
        const int fs = s_fbsnap_every;
        int in_window = 1;
        if (s_fbsnap_win_n > 0) {
            in_window = 0;
            for (int i = 0; i < s_fbsnap_win_n; i++)
                if (vcount >= s_fbsnap_win_lo[i] && vcount <= s_fbsnap_win_hi[i]) {
                    in_window = 1; break;
                }
        }
        if (!in_window || vcount < s_fbsnap_after || vcount - s_fbsnap_last < (uint32_t)fs)
            return NULL;
        if (s_fbsnap_win_n > 0)
            snprintf(s_fbcap_armed, sizeof s_fbcap_armed, "frame_v%u.ppm", vcount);
        else if (!sr_fbcap_path(SR_FBCAP_FBSNAP, vcount, s_fbcap_armed, sizeof s_fbcap_armed))
            return NULL;
        if (s_fbsnap_win_n > 0)
            snprintf(s_fbcap_legacy, sizeof s_fbcap_legacy, "snap_v%u.ppm", vcount);
        else
            snprintf(s_fbcap_legacy, sizeof s_fbcap_legacy, "snap_%u.ppm",
                     (vcount / (uint32_t)fs) % 8u);
        if (!sr_capture_arm(s_fbcap_armed)) {
            /* Say so, and leave the cadence where it was: the next present asks again, so a busy
             * capture slot delays this capture instead of silently losing it (#3902). */
            fprintf(stderr, "FBSNAP f=%u swapchain capture -> SKIPPED (the capture slot is busy)\n",
                    vcount);
            s_fbcap_armed[0] = '\0';
            s_fbcap_legacy[0] = '\0';
            return NULL;
        }
        s_fbsnap_last = vcount;
        return s_fbcap_armed;
    }
}

#ifdef SR_HLE_THREAD_SELFTEST
/* Selftest-only: forget the latched SR_FBSNAP configuration (windows, cadence, AFTER and
 * the last armed vcount) so the executable regression can drive a fresh configuration
 * through the production arm path. Production latches it once per process. */
void sr_fbcap_test_reset_config(void) {
    s_fbsnap_win_parsed = 0;
    s_fbsnap_win_n = 0;
    s_fbsnap_every = -1;
    s_fbsnap_after = 0;
    s_fbsnap_last = 0;
}
#endif

/* After a present: the SR_FBSNAP report and the SR_FBDUMP verdict for the frame just shown,
 * armed at armed_vcount. Both presents call it: sceDisplaySetFrameBuf's immediate (sync=0)
 * flip, and sr_vblank_tick's NEXTFRAME (sync=1) flip, which was armed and presented there
 * but reported only at the next SetFrameBuf, with a later vcount, and never reached the
 * SR_FBDUMP=N exit (audit 2026-11-17, F-8972ffa6). */
static void display_after_present(uint32_t armed_vcount) {
    /* SR_FBSNAP report (issue #57): fbcap_arm_for_present() above already armed the
     * present-truthful capture for this frame (path in s_fbcap_armed); the presenter
     * resolved it before display_present_active() returned. The
     * legacy VRAM-side oracle keeps its exact historical naming: rotating snap_%u.ppm
     * (8 most recent kept) without windows, snap_v<vcount>.ppm when windows are set, so
     * existing routes and tooling are unaffected. Host-side gate only: no guest work is
     * skipped, no timing changes, and the frames that are captured are byte-identical
     * to an ungated run. The report below clears the arm, so whether this present was armed
     * is kept for the SR_FBDUMP verdict after it. */
    const int capture_armed = s_fbcap_armed[0] != '\0';
    if (s_fbcap_armed[0]) {
        if (s_fbcap_legacy[0]) {
            if (snapshot_sync_ok(s_display_active.addr, (uint32_t)s_display_active.fmt,
                                  (uint32_t)s_display_active.stride, "FBSNAP")) {
                dump_fb_fmt(s_fbcap_legacy, s_display_active.addr, s_display_active.fmt,
                            (uint32_t)s_display_active.stride);
                fprintf(stderr, "FBSNAP f=%u -> %s\n", armed_vcount, s_fbcap_legacy);
                /* Issue #64: pair the captured frame with its route signature so a new
                 * checkpoint is transcribed from the frame the author actually looked at. */
                if (s_route_learn) route_learn_emit(armed_vcount, NULL);
            } else {
                fprintf(stderr, "FBSNAP f=%u -> SKIPPED (synchronisation failed)\n", armed_vcount);
            }
        }
        int cres = sr_capture_result();
        if (cres != 0) {
            fprintf(stderr, "FBSNAP f=%u swapchain capture -> %s (result=%d)\n",
                    armed_vcount, s_fbcap_armed, cres);
        } else {
            /* No presenter serviced this frame's arm (the output cap dropped the present):
             * display_present_active() cancelled it, so it can neither be serviced by a
             * later frame nor reported with a stale result. */
            fprintf(stderr, "FBSNAP f=%u swapchain capture -> SKIPPED (no present serviced this frame)\n",
                    armed_vcount);
        }
        s_fbcap_armed[0] = '\0';
        s_fbcap_legacy[0] = '\0';
    }
    /* The buffer handed to SetFrameBuf is a freshly-completed frame. With SR_FBDUMP=<N>, once N
     * frames have elapsed, the pre-present arm above recorded exactly this presented buffer in
     * present_source.ppm and the process exits with a policy verdict (issue #57): success(0)
     * only if the present-truthful capture really was published, failure(1) otherwise. */
    {
        static int fbdu = -1; static int fbdu_n = 0;
        if (fbdu < 0) {
            const char *fd = getenv("SR_FBDUMP");
            fbdu = sr_fbcap_env_on("SR_FBDUMP");
            fbdu_n = fd ? atoi(fd) : 0;
        }
        if (fbdu && capture_armed && s_framebuf &&
            armed_vcount >= (uint32_t)fbdu_n &&
            display_host_span_valid(&s_display_active)) {
            int snap_ok = snapshot_sync_ok(s_display_active.addr,
                                            (uint32_t)s_display_active.fmt,
                                            (uint32_t)s_display_active.stride, "SR_FBDUMP");
            if (snap_ok)
                dump_fb_fmt("fb_present.ppm", s_display_active.addr, s_display_active.fmt,
                            (uint32_t)s_display_active.stride);
            dump_edram("edram.bin");
            sr_trace_close();
            fprintf(stderr, "presented frame %u: buf=0x%08x fmt=%u stride=%u ge_pixels=%lu tex_samples=%lu tex_nonzero=%lu\n",
                    armed_vcount, s_display_active.addr, s_display_active.fmt,
                    (uint32_t)s_display_active.stride, g_ge_pixels, g_tex_samples, g_tex_nonzero);
            { extern unsigned long g_mpeg_put, g_mpeg_getavc, g_mpeg_avcdec, g_mpeg_nodata;
              fprintf(stderr, "mpeg: ringPut=%lu getAvcAu=%lu avcDecode=%lu noData=%lu\n",
                      g_mpeg_put, g_mpeg_getavc, g_mpeg_avcdec, g_mpeg_nodata); }
            sr_dump_calls();
            sched_dump_threads();
            /* Only a capture serviced by this frame's present may affect the exit
             * verdict. An unserviced arm is a failed attempt, never a stale success. */
            int cres = sr_capture_result();
            fprintf(stderr, "present capture result=%d (source=%s)%s\n", cres,
                    sr_capture_source_label(),
                    cres == 0 ? " (not serviced: no present this frame)" : "");
            if (!snap_ok) {
                fprintf(stderr, "SR_FBDUMP: no trustworthy framebuffer snapshot was written\n");
                sr_flight_fatal(SR_FLIGHT_KIND_FATAL_HOST, 0u, 0u, 1u);
                sr_run_end(1, "capture_refused", "SR_FBDUMP found no trustworthy framebuffer");
            }
            {
                int capture_exit_status = sr_fbcap_exit_status(SR_FBCAP_FBDUMP, cres);
                sr_flight_exit((uint32_t)capture_exit_status);
                sr_run_end(capture_exit_status, "capture_exit", "SR_FBDUMP capture exit");
            }
        }
    }
}

static int s_fbdiag = -1;
#ifdef SR_HLE_THREAD_SELFTEST
void sr_hle_test_fbdiag(int on) { s_fbdiag = on; }
#endif

static uint32_t h_DisplaySetFrameBuf(CpuState *s) {
    static int first_present = 1;
    uint32_t addr = A0;
    int32_t stride = (int32_t)A1;
    int32_t fmt = (int32_t)A2;
    uint32_t sync = A3;
    SR_FLIGHT_RECORD_CLASS(SR_FLIGHT_CLASS_PRESENT, SR_FLIGHT_KIND_PRESENT_SET_FRAMEBUF,
                           addr, (uint32_t)fmt, (uint32_t)stride, s_vcount);
    if (ge_log_on())
        fprintf(stderr, "DISPLAY_SET_FB: buf=0x%08x stride=%d fmt=%d sync=%u vcount=%u\n",
                addr, stride, fmt, sync, s_vcount);

    s_setfb.calls++;
    s_setfb.last_vcount = s_vcount;
    s_setfb.last_addr = addr;
    s_setfb.last_stride = stride;
    s_setfb.last_fmt = fmt;
    s_setfb.last_sync = sync;

    if (sync > 1u)                           /* SCE_KERNEL_ERROR_INVALID_MODE */
        return display_setframebuf_reject(0x80000107u, addr, stride, fmt, sync);
    if (addr && !display_address_valid(addr)) /* SCE_KERNEL_ERROR_ILLEGAL_ADDR */
        return display_setframebuf_reject(0x80000103u, addr, stride, fmt, sync);
    if ((addr & 0x0fu) != 0u)                /* SCE_KERNEL_ERROR_ILLEGAL_ADDR */
        return display_setframebuf_reject(0x80000103u, addr, stride, fmt, sync);
    if (((uint32_t)stride & 0x3fu) != 0u || (stride == 0 && addr != 0u))
        return display_setframebuf_reject(0x80000104u, addr, stride, fmt, sync);
    if (fmt < 0 || fmt > 3)                  /* SCE_KERNEL_ERROR_INVALID_FORMAT */
        return display_setframebuf_reject(0x80000108u, addr, stride, fmt, sync);
    if (sync == 0u &&
        (stride != s_display_latched.stride || fmt != s_display_latched.fmt))
        return display_setframebuf_reject(0x80000107u, addr, stride, fmt, sync);

    DisplayFrameState requested = { addr, stride, fmt };
    if (ace_pad_requested()) {
        s_flip_set = 1;
        s_flip_read_seq = ctrl_read_seq();
        s_flip_input_ns = ctrl_last_read_poll_ns();
    }
    if (sync == 0u) {
        s_setfb.immediate++;
        /* PSP names sync=0 IMMEDIATE.  The host has no scanline clock, so this
         * updates the guest-visible/current state immediately; sync=1 remains
         * the modeled next-frame latch applied at VBLANK. */
        s_display_active = requested;
        s_display_latched = requested;
        s_display_latched_pending = 0;
        s_display_configured = 1;
        s_framebuf = addr;
        hle_watchdog_note_present();
        /* Issue #57: arm any due present capture BEFORE the present so the recorded
         * frame is exactly the one being presented. */
        fbcap_arm_for_present(s_vcount, &s_display_active, 1, s_framebuf != 0);
        psmf_av_video_presented(s_display_active.addr, s_display_active.stride, s_display_active.fmt);
        s_refused_present.flipped = 1;
        vramdump_after_present(s_vcount, &s_display_active, display_present_active(1));
        s_refused_present.let_pass = s_refused_present.flipped_before;
        screenshot_after_present();
    } else {
        s_setfb.latched++;
        s_display_latched = requested;
        s_display_latched_pending = 1;
        /* PSP autotests observe format/stride immediately, but the address
         * remains the active scanout address until VBLANK starts. */
        s_display_active.stride = stride;
        s_display_active.fmt = fmt;
    }
    if (first_present) {
        first_present = 0;
        fprintf(stderr, "BOOT_EVENT phase=display_flip vcount=%u buffer=0x%08x stride=%u format=%u\n",
                s_vcount, A0, A1, A2);
    }
    /* Frame-delivery diagnostic (improvement #1): the buffer the game presents should be
     * the one the GE just drew into. A mismatch means the presented framebuffer holds
     * stale/empty VRAM (black screen) while the real scene sits in another buffer. */
    {
        if (s_fbdiag < 0) s_fbdiag = getenv("SR_FBDIAG") != NULL;
        if (s_fbdiag) {
            ge_thread_gate(GE_THREAD_WAIT_STATE);
            uint32_t ge_fb = ge_framebuffer();
            if (ge_fb && ge_fb != s_framebuf)
                fprintf(stderr, "FRAMEBUF MISMATCH: presented=0x%08x ge_draw_target=0x%08x\n", s_framebuf, ge_fb);
        }
    }
    /* SR_GEWATCH: interleave presents with GELIST lines to expose draw-vs-present ordering. */
    {
        static int gw = -1, gwa = 0;
        if (gw < 0) { gw = getenv("SR_GEWATCH") ? 1 : 0;
                      const char *p = getenv("SR_GEWATCH_AFTER"); gwa = p ? atoi(p) : 0; }
        if (gw && sync == 0u && s_vcount >= (uint32_t)gwa)
            fprintf(stderr, "PRESENT f=%u buf=0x%08x fmt=%d stride=%d\n",
                    s_vcount, s_display_active.addr, s_display_active.fmt,
                    s_display_active.stride);
    }
    /* The active state was presented above. A sync=1 request is intentionally
     * deferred until sr_vblank_tick applies the pending scanout state, which reports that
     * present itself (display_after_present). */
    if (sync == 0u) display_after_present(s_vcount);
    return 0;
}
/* A game's pointer with bit 31 set is a kernel address. A PSP answers 0x80000023 to one and writes no
 * output (pspautotests c7536502bdaacb085d696e89ecfc079a9d508050, tests/display/pointers.expected). */
static int display_kernel_pointer(uint32_t a, uint32_t b, uint32_t c) {
    return ((a | b | c) & 0x80000000u) != 0u;
}

static uint32_t display_kernel_pointer_error(const char *name, int *noted) {
    if (!*noted) {
        *noted = 1;
        fprintf(stderr, "HLE: %s: kernel output pointer (0x80000023)\n", name);
    }
    return 0x80000023u;
}

/* The same recording: without a pointer for the address the call answers 0x80000103 and writes neither
 * the stride nor the format. Those two pointers may be null. */
static uint32_t h_DisplayGetFrameBuf(CpuState *s) {
    if (A3 > 1u) return 0x80000107u;
    const DisplayFrameState *fb = A3 == 1u ? &s_display_latched : &s_display_active;
    static int kernel_noted;
    if (display_kernel_pointer(A0, A1, A2))
        return display_kernel_pointer_error("sceDisplayGetFrameBuf", &kernel_noted);
    if (!A0 || !sr_guest_span_writable(A0, 4u)) {
        static int address_noted;
        if (!address_noted) {
            address_noted = 1;
            fprintf(stderr, "HLE: sceDisplayGetFrameBuf: invalid address pointer (0x80000103)\n");
        }
        return 0x80000103u;
    }
    if (A1 && !sr_guest_span_writable(A1, 4u)) return 0x80000103u;
    if (A2 && !sr_guest_span_writable(A2, 4u)) return 0x80000103u;
    MEM_W32(A0, fb->addr);
    if (A1) MEM_W32(A1, (uint32_t)fb->stride);
    if (A2) MEM_W32(A2, (uint32_t)fb->fmt);
    return 0;
}

/* The whole 2 MB eDRAM, as it is (SR_FBDUMP): any rendered region can be found in it, regardless of
 * which buffer, stride or format the game settled on. Read as halfwords, because a 32-bit load of
 * 0x04084000 is answered with the GE status word (fb_decode_px). */
static void dump_edram(const char *path) {
    FILE *raw = fopen(path, "wb");
    if (!raw) return;
    for (uint32_t a = 0x04000000u; a < 0x04200000u; a += 2u) {
        const uint16_t half = MEM_R16(a);
        fwrite(&half, sizeof half, 1, raw);
    }
    fclose(raw);
}
#ifdef SR_HLE_THREAD_SELFTEST
void sr_hle_test_dump_edram(const char *path) { dump_edram(path); }
#endif

/* Dump a PSP framebuffer to a binary PPM. fmt: 0=5650, 1=5551, 2=4444, 3=8888. */
static void dump_fb_fmt(const char *path, uint32_t fbaddr, int fmt, uint32_t stride) {
    FILE *f = fopen(path, "wb");
    if (!f) return;
    if (!stride) stride = 512;
    /* One buffered write instead of 480*272 three-byte fwrite calls (130,560 stdio
     * round-trips per capture). Byte-for-byte the same file: same header, same pixel
     * order, same three bytes per pixel -- fb_decode_px writes all three on every
     * branch, so no byte of the buffer is left stale from a previous capture.
     * The extents are named once so the buffer and the loops cannot drift apart. */
    enum { FB_CAP_W = 480, FB_CAP_H = 272 };
    static unsigned char ppm_buf[FB_CAP_W * FB_CAP_H * 3];
    _Static_assert(sizeof(ppm_buf) == (size_t)FB_CAP_W * FB_CAP_H * 3,
                   "PPM buffer must hold exactly one RGB frame");
    unsigned char *dst = ppm_buf;
    for (int y = 0; y < FB_CAP_H; y++) {
        for (int x = 0; x < FB_CAP_W; x++) {
            fb_decode_px(fbaddr, fmt, stride, x, y, dst);
            dst += 3;
        }
    }
    /* The loops filled exactly the buffer; nothing short-writes a partial frame. */
    if (dst != ppm_buf + sizeof(ppm_buf)) { fclose(f); return; }
    fprintf(f, "P6\n%d %d\n255\n", FB_CAP_W, FB_CAP_H);
    fwrite(ppm_buf, 1, sizeof(ppm_buf), f);
    fclose(f);
    fprintf(stderr, "dumped framebuffer 0x%08x fmt=%d stride=%u -> %s\n", fbaddr, fmt, stride, path);
}
/* (dump_fb wrapper dropped -- dump_fb_fmt handles all paths.) */

/* The two display waits, split according to what hardware actually does.
 *
 * Measured on PSP-3001/6.61-ARK (probe case `display-wait-late`, record
 * PSP-DISPLAY-002). At every phase OUTSIDE the vblank interval -- including
 * 1.25, 1.75 and 2.5 periods late, so with whole edges already missed -- the two
 * calls are indistinguishable: 240/240 trials each blocked to the next start
 * edge, advanced VCOUNT by exactly 1, and returned 0. They differ in exactly one
 * cell: called from INSIDE the vblank interval, sceDisplayWaitVblank returns in
 * 3..5 us (syscall overhead, no block) with the value 1, while
 * sceDisplayWaitVblankStart waits a full 16.669..16.693 ms period and returns 0.
 *
 * Where the caller cannot wait, only WaitVblank[CB] inside VBLANK can return 1.
 * WaitVblankStart always needs the next edge (pspautotests display/waitcontext.expected).
 * The callback variants below use the same measured wait split, while the
 * scheduler keeps servicing callbacks until a delivered VBLANK satisfies it. */
static uint32_t h_DisplayWaitVblankStart(CpuState *s) {
    (void)s;
    if (ge_log_on()) fprintf(stderr, "HLE: WaitVblankStart (vcount=%u)\n", s_vcount);
    const uint32_t refused = hle_wait_refused();
    if (refused) {
        /* Both flip-wait skips fall back here when waiting is forbidden. Reaching the call
         * ends the caller's pad measurement even though it never enters sched_vblank_block. */
        sr_enhancement_update_waits();
        return refused;
    }
    sched_wait_vblank_start();
    return 0;
}

/* A vblank_wait_skip site of a package's Ace load part (ENHANCEMENT_CONTRACT.md sections 9.8 and
 * 11.3.10), from generated code at the site's jal to sceDisplayWaitVblankStart, after its delay
 * slot. Nonzero means the call is skipped and $v0 is 0. It skips only a call the stock handler
 * above would block in: where waits are not permitted that handler returns CAN_NOT_WAIT without
 * blocking, so it returns 0 and the stock call runs, unskipped and uncounted; so it does in an
 * interrupt handler, which has no thread to delay. Otherwise it skips
 * while the run's load=fast is in effect (nk_ace_load_fast(), which counts the skip) and its pacing
 * guard has not fired (src/rt/ace.h: once a skip has happened in ACE_LOAD_PACING_UPDATES logic
 * updates in a row, every declared wait runs its stock call for the rest of the run). site and pc
 * are the declared site's id and its jal's address, which the guard's line names.
 *
 * A skipped wait still blocks, for the shortest delay that does: 1 us, sceKernelDelayThread(1)'s
 * wait, through sched_delay_current_dispatching: even when that deadline is already over at the
 * decision the block causes, that decision runs another ready thread first. Ready threads of any
 * priority, lower ones included, run then, as during the stock wait, and the caller resumes at
 * its next scheduling point instead of the next VBLANK. Neither a zero delay nor a ready-queue rotation would do: on the PSP (#340, h_DelayThread
 * in hle_kernel_thread.c) sceKernelDelayThread(0) does not yield, and a rotation yields only to
 * threads of equal or higher priority, so a loading loop that waits for a lower-priority loader
 * would spin. $v0 is then the 0 the stock call returns after its wait. */
static int display_wait_skipped(CpuState *s);

int nk_ace_load_skip_wait(CpuState *s, const char *site, uint32_t pc) {
    if (!sched_wait_permitted() || sched_is_intr_context()) return 0;
    if (!nk_ace_load_fast(site, pc)) return 0;
    return display_wait_skipped(s);
}

/* An accepted skip of either kind (above and below). The caller has reached its display wait, so
 * its logic update ends here as at a wait that blocks: late pad sampling (ace.h) measures it now,
 * as sched_vblank_block does, and before the block, which can run another thread, so the cost is
 * the update's own. A late verdict triggers back-off and margin growth even when the skip avoids
 * waiting for another edge. A refused skip leaves accounting to h_DisplayWaitVblankStart. */
static int display_wait_skipped(CpuState *s) {
    sr_enhancement_update_waits();
    sched_delay_current_dispatching(1u);
    s->r[2] = 0u;
    return 1;
}

/* vblank_wait_test_first (docs/ENHANCEMENT_CONTRACT.md section 9.2): the generated site has found
 * a delivered VBLANK in the title's counter. An edge still pending service cannot trigger this
 * skip. The ordinary wait services it before registering for the next edge. For example, 17 ms
 * of work from a VBLANK then takes two periods (33.4 ms) including the wait. The block is the load
 * skip's (above), for the same reason: a title may release a lock just before this wait (Hot Shots
 * Tennis signals a semaphore there), and a thread waiting on it, of any priority, must run as it
 * would during the stock wait. In an interrupt handler there is no thread to delay, so the stock
 * call runs. */
int sr_enhancement_wait_skip(CpuState *s, const char *site, uint32_t pc) {
    (void)site;
    (void)pc;
    if (!sched_wait_permitted() || sched_is_intr_context()) return 0;
    return display_wait_skipped(s);
}

/* The multi-period wait: the requested number of VBLANK periods, counted from the end of the
 * thread's last VBLANK wait (sched_wait_vblank_periods). The CB form also services the caller's
 * callbacks in each period. */
static uint32_t display_wait_vblank_start_periods(uint32_t periods, int callbacks) {
    if ((int32_t)periods <= 0) {
        /* The waits-matrix transcription records INVALID_VALUE (0x800001fe)
         * for an invalid count before the blocking-context result; pspautotests
         * tests/display/vblankmulti.expected adds -1 and 0x80000000: the count is a signed int. */
        return 0x800001feu;
    }
    const uint32_t refused = hle_wait_refused();
    if (refused) return refused;
    if (sched_current_uid() == 0u) return SCE_KERNEL_ERROR_CAN_NOT_WAIT;
    return sched_wait_vblank_periods(periods, callbacks) < 0 ? SCE_KERNEL_ERROR_CAN_NOT_WAIT : 0u;
}

static uint32_t h_DisplayWaitVblankStartMulti(CpuState *s) {
    return display_wait_vblank_start_periods(A0, 0);
}

static uint32_t h_DisplayWaitVblankStartMultiCB(CpuState *s) {
    return display_wait_vblank_start_periods(A0, 1);
}

static uint32_t display_wait_vblank_restricted(const char *name, uint32_t refused) {
    if (sched_display_is_vblank()) return 1u;
    if (ge_signal_handler_running())
        return hle_unmodelled_stop(name, "called outside the vblank interval while a GE signal "
                                         "handler runs has no measured result");
    return refused;
}

static uint32_t h_DisplayWaitVblank(CpuState *s) {
    (void)s;
    if (ge_log_on()) fprintf(stderr, "HLE: WaitVblank (vcount=%u)\n", s_vcount);
    const uint32_t refused = hle_wait_refused();
    if (refused) return display_wait_vblank_restricted("sceDisplayWaitVblank", refused);
    /* 1 when the caller was already inside the interval and did not block. */
    return (uint32_t)sched_wait_vblank();
}

static uint32_t h_DisplayWaitVblankStartCB(CpuState *s) {
    (void)s;
    const uint32_t refused = hle_wait_refused();
    if (refused) return refused;
    int result = sched_wait_vblank_cb(1);
    return result < 0 ? SCE_KERNEL_ERROR_CAN_NOT_WAIT : 0u;
}

static uint32_t h_DisplayWaitVblankCB(CpuState *s) {
    (void)s;
    const uint32_t refused = hle_wait_refused();
    if (refused) return display_wait_vblank_restricted("sceDisplayWaitVblankCB", refused);
    int result = sched_wait_vblank_cb(0);
    return result < 0 ? SCE_KERNEL_ERROR_CAN_NOT_WAIT : (uint32_t)result;
}
/* JPCSP-derived, not PSP-measured (jpcsp/jpcsp 00ac4d6daedd89c0492093ae83fb0d3d819af414,
 * src/jpcsp/HLE/modules/sceDisplay.java sceDisplayGetMode, whose three outputs are
 * @CanBeNull TPointer32, and src/jpcsp/Allegrex/compiler/CompilerContext.java loadParameter):
 * a non-null output that is not valid guest memory answers ERROR_INVALID_POINTER (0x80000103)
 * before the function runs, so no output is written. PPSSPP 3bc60270 skips such an output and
 * returns 0 instead; no PSP measurement settles which. Noted once per run. */
static int s_display_get_mode_bad_span_noted;
void sr_hle_test_display_get_mode_note_reset(void) { s_display_get_mode_bad_span_noted = 0; }
static uint32_t display_get_mode_bad_span(uint32_t addr) {
    if (!s_display_get_mode_bad_span_noted) {
        s_display_get_mode_bad_span_noted = 1;
        fprintf(stderr, "HLE: JPCSP-derived, not PSP-measured: sceDisplayGetMode output 0x%08x is not "
                        "4 writable bytes of guest memory, answers 0x80000103 and writes no output\n",
                addr);
    }
    return 0x80000103u;
}

static uint32_t h_DisplayGetMode(CpuState *s) {
    /* Every output is checked before any is written. */
    static int kernel_noted;
    if (display_kernel_pointer(A0, A1, A2))
        return display_kernel_pointer_error("sceDisplayGetMode", &kernel_noted);
    if (A0 && !sr_guest_span_writable(A0, 4u)) return display_get_mode_bad_span(A0);
    if (A1 && !sr_guest_span_writable(A1, 4u)) return display_get_mode_bad_span(A1);
    if (A2 && !sr_guest_span_writable(A2, 4u)) return display_get_mode_bad_span(A2);
    if (A0) MEM_W32(A0, 0);  /* mode 0 */
    if (A1) MEM_W32(A1, 480); /* width */
    if (A2) MEM_W32(A2, 272); /* height */
    return 0;
}
uint32_t sr_get_ge_status(void) {
    /* Real PSP GE_STATUS layout (PPSSPP GPU.h GE_STATUS_*):
     *   bit 0x01  BUSY        -- 0 = GE is idle, ready to accept a new list
     *   bit 0x02  DOFLUSH     -- last DRAW op had a flush flag
     *   bit 0x04  DRAWEND     -- a DRAW semantics reached the GE end-of-list
     *   bit 0x08  FINISHEND   -- last FINISH/END command reached by the streamer
     *   bit 0x10  BP2 / intr  -- interrupt pending
     *   bit 0x20  VBLANK      -- currently inside the vsync interval
     *
     * The PSP command-streamer thread (uid 0x115 in our boot) polls this register and gates
     * workload submission on bits 0..4, NOT just on VBLANK. Returning 0x00 outside vblank
     * told the streamer "GE is busy / nothing finished", so it spun forever waiting for a
     * BUSY-clear handshake that only a real HW-cleared FINISH would issue.
     *
     * We bake on the "ready/IDLE" mask (bits 0x08 FINISHEND + 0x10 BP2           = 0x18)
     * and OR in VBLANK on the 1.5 ms cycle. bit 0x01 BUSY stays cleared, so any future
     * "is the GE idle?" check passes. If the guest ever reads this register mid-frame
     * the FINISHEND flag stays set; the previous-frame-finished-so-flip semantics that the
     * driver relies on keep working. */
    uint32_t vblank   = sched_display_is_vblank() ? 0x20u : 0x0u;
    return 0x18u | vblank;
}
static uint32_t h_DisplayIsVsync(CpuState *s) {
    (void)s;
    return sched_display_is_vsync();
}

static uint32_t h_DisplayIsVblank(CpuState *s) {
    (void)s;
    return (sr_get_ge_status() & 0x20) ? 1 : 0;
}
/* sceDisplayIsForeground(): 1 while the application's scanout framebuffer address is non-zero.
 * pspautotests display/isstate.expected (rev 1a9e6c31, recorded on a PSP): 0 after
 * sceDisplaySetFrameBuf(0, 0, 0, 0); 1 after sceDisplaySetFrameBuf(0x04000000, 512, 3, 0), at the
 * start, after the vblank and during vsync; and still 1 after a latched (sync 1) request for
 * address 0, because the address leaves the scanout only at the next vblank.  That is the active
 * address, not the latched one.  Before sceDisplaySetMode or any framebuffer the state is not
 * measured; the active address is 0 there, so it reports 0. */
static uint32_t h_DisplayIsForeground(CpuState *s) {
    (void)s;
    return s_display_active.addr != 0u ? 1u : 0u;
}
/* sceDisplayGetFramePerSec returns the PSP display refresh rate as a
 * single-precision float through $f0 (the MIPS float-return convention); the
 * integer $v0 status is what the handler returns.  The value is the same
 * 60000/1001 rational the scheduler uses for its display phase, evaluated as
 * float == 0x426fc29f bits (59.9400599f, PSP-3001/6.61-ARK measured anchor).
 * The previous h_ok registration returned 0 in $v0 but left $f0 stale, so a
 * guest reading the float received poisoned state (issue #80). */
static uint32_t h_DisplayGetFramePerSec(CpuState *s) {
    (void)s;
    s->f[0] = 60000.0f / 1001.0f;
    return 0;
}
/* Direct save states (state_direct.h). The watchdog's place is held too, so a restored run reports
 * a stretch without a new frame where the saved one would. The picture probe, the captures and
 * the shown-scanout baseline are the host's. */
static uint32_t s_hcount_offset, s_resume_mode;

void hle_display_state_walk(SrStateIo *io) {
    SR_STATE_FIELD(io, s_hcount_offset);
    SR_STATE_FIELD(io, s_resume_mode);
    SR_STATE_FIELD(io, s_display_active);
    SR_STATE_FIELD(io, s_display_latched);
    SR_STATE_FIELD(io, s_display_latched_pending);
    SR_STATE_FIELD(io, s_display_configured);
    SR_STATE_FIELD(io, s_framebuf);
    SR_STATE_FIELD(io, s_vcount);
    SR_STATE_FIELD(io, s_vcount_fwd);
    SR_STATE_FIELD(io, s_last_flip_vcount);
    SR_STATE_FIELD(io, s_watchdog_bucket);
    SR_STATE_FIELD(io, s_setfb);
}

/* sceKernelLoadExec starts the PSP's system anew. A program that set neither reads resume mode 0
 * (pspautotests display/pointers) and a line count without the last program's offset. */
void hle_display_loadexec_reset(void) {
    s_hcount_offset = s_resume_mode = 0u;
}

void hle_display_state_present(void) {
    if (s_display_configured && s_display_active.addr)
        vramdump_after_present(s_vcount, &s_display_active, display_present_active(0));
}

void ge_set_frame(uint32_t frame);

/* A system dialog is drawn with a picture, and a title may show no new one while it waits for the
 * answer. So while the window does not show the dialog or keyboard as it stands (it opened, its cursor
 * or text changed, or it closed), the current picture is presented again at this VBLANK, and at the
 * next ones until the window took it (#5907). Without a change nothing more is presented. This is no
 * picture of the title's: no flip, frame or capture is counted, and the baseline of the shown
 * scanout stays (gui_present_again). */
static void display_show_waiting_dialog(void) {
    const OskOverlay *osk = sr_osk_overlay_view();
    if (osk_overlay_same_picture(osk, &s_osk_shown) && !sr_dialog_ui_awaiting_draw()) return;
    if (!gui_on() || !s_display_configured || !s_display_active.addr ||
        !display_host_span_valid(&s_display_active)) return;
    const OskOverlay drawn = *osk;
    if (gui_present_again(s_display_active.addr, s_display_active.fmt, (uint32_t)s_display_active.stride))
        s_osk_shown = drawn;
}

void sr_vblank_tick(void) {
    /* The GE thread's one regular stop (#4276): everything below may read the picture a list draws
     * or the GE's own state (the static-scanout comparison, a present, the per-VBLANK statistics,
     * checkpoints and samples), and reads it as it would after the synchronous call. */
    ge_thread_gate(GE_THREAD_WAIT_VBLANK);
    s_refused_present.flipped_before = s_refused_present.flipped;
    s_refused_present.flipped = 0;
    if (s_display_latched_pending) {
        s_display_active = s_display_latched;
        s_display_latched_pending = 0;
        s_display_configured = 1;
        s_framebuf = s_display_active.addr;
        hle_watchdog_note_present();
        /* Same arm as the sync=0 immediate flip: a NEXTFRAME (sync=1) flip is presented
         * here, so the capture must be armed before this present or the recorded frame
         * is not the presented one. Arming only in the sync=0 branch left every
         * double-buffering title (which flips at VBLANK, not synchronously) with no
         * present-truthful capture at all. */
        fbcap_arm_for_present(s_vcount, &s_display_active, 1, s_framebuf != 0);
        psmf_av_video_presented(s_display_active.addr, s_display_active.stride, s_display_active.fmt);
        vramdump_after_present(s_vcount, &s_display_active, display_present_active(1));
        s_refused_present.let_pass = 0;
        screenshot_after_present();
        display_after_present(s_vcount);
    } else if (display_static_scanout_changed() || display_refused_present_due()) {
        /* A guest may change the visible pixels without another SetFrameBuf, and a refused
         * host present leaves the old baseline for the next VBLANK. A buffer whose own flip
         * was refused has no baseline: s_refused_present keeps it due. */
        static int scanout_snapshots = -1;
        if (scanout_snapshots < 0)
            scanout_snapshots = getenv("SR_FBSNAP") != NULL || getenv("SR_FBSNAP_WINDOWS") != NULL;
        if (scanout_snapshots)
            fbcap_arm_for_present(s_vcount, &s_display_active, 0, s_framebuf != 0);
        vramdump_after_present(s_vcount, &s_display_active, display_present_active(0));
        if (scanout_snapshots)
            display_after_present(s_vcount);
    }
    if (g_ace_on) gui_ace_vblank(s_vcount);
    display_show_waiting_dialog();
    /* SR_VIDEOREC_DIR (videorec.h): this VBLANK's video frame is the newest picture presented
     * above, and the audio up to it is final. Host-side only; off, nothing is read. */
    sr_videorec_vblank(s_vcount, sched_vtime_us());
    /* Periodic VCOUNT cadences are boundary crossings, not an exact modulus: a serviced
     * tick can step over a multiple or repeat one (see sr_vcount_window_crossed). */
    static uint32_t tick_log_window = 0;
    if (ge_log_on() && sr_vcount_window_crossed(s_vcount, 64u, &tick_log_window))
        fprintf(stderr, "VBLANK tick %u\n", s_vcount);
    vramdump_note_vblank(s_vcount);
    /* Full guest-PC dumps contain thousands of rows and synchronous five-second cadence
     * materially distorts the route being profiled. Keep periodic capture opt-in and let the
     * canonical manager choose a bounded default for runs that may be force-stopped before
     * atexit. Direct SR_PROFILE users otherwise get the normal exit dump only. */
    static uint32_t profile_dump_period = UINT32_MAX;
    if (profile_dump_period == UINT32_MAX) {
        const char *period = getenv("SR_PROFILE_DUMP_VBLANKS");
        unsigned long parsed = period && period[0] ? strtoul(period, NULL, 10) : 0;
        profile_dump_period = parsed > UINT32_MAX ? UINT32_MAX - 1u : (uint32_t)parsed;
    }
    static uint32_t profile_dump_window = 0;
    if (profile_dump_period > 0 &&
        sr_vcount_window_crossed(s_vcount, profile_dump_period, &profile_dump_window)) {
        sr_profile_dump();
    }
    ge_set_frame(s_vcount);
    /* SR_REPLAY_CHECKPOINTS (replay_checkpoint.h): digests of the guest state at this VBLANK,
     * before the controller sample is latched. Reads only; off, it returns at once. */
    sr_replay_checkpoint_vblank(s_vcount);

    /* Issue #64: advance the state-qualified route before the controller sample is
     * latched, so a checkpoint observed on this vblank releases its press on this vblank
     * rather than one frame late. */
    route_tick(s_vcount_fwd);
    sr_ctrl_sample();   /* latch one controller sample per frame (PPSSPP ring semantics) */
    /* The user's cheats (cheats.h, #2639), after the latch so a button condition reads this
     * VBLANK's sample. Off, it is one branch and touches nothing. */
    sr_cheats_vblank();
#if defined(__3DS__) || defined(SR_HLE_THREAD_SELFTEST)
    {
        SrCheatsStatus cheats;
        sr_cheats_status(&cheats);
        if (cheats.applying) sched_scanout_invalidate();
    }
#endif
    /* No-frame watchdog: vblanks keep being delivered even when every game thread is
     * blocked, so a stretch with no new sceDisplaySetFrameBuf is a NO-NEW-FLIP
     * observation. It is not by itself a hang, scheduler-stall, or scene-transition
     * verdict: a legitimately static scene (e.g. a save-confirmation modal waiting for
     * user input) also stops presenting. The display-outcome counters, thread wait
     * state, and movie-stack activity below are the facts that let a human classify
     * the stretch.
     * SR_WATCHDOG_EXIT=<N>: abort after N vblanks with no new frame (default: no abort). */
    uint32_t diff = s_vcount - s_last_flip_vcount;
    /* s_vcount is monotonic for the life of the process and s_last_flip_vcount
     * is only ever assigned from it, so this unsigned difference is a true
     * elapsed-period count (it cannot wrap short of 2^32 periods, ~2.2 years at
     * 60 Hz) and the bucket index below is monotonic within a stretch. */
    uint32_t bucket = diff / 600u;
    if (bucket > s_watchdog_bucket) {
        s_watchdog_bucket = bucket;
        s_watchdog_fires++;
        fprintf(stderr,
                "WATCHDOG: no new frame presented for %u vblanks (~%us) - neutral "
                "NO-NEW-FLIP observation, not by itself a hang/stall verdict\n",
                diff, diff / 60);
        SrSchedWatchdogSummary summary;
        char sched_fields[256];
        sched_watchdog_summary(&summary);
        (void)sched_watchdog_summary_format(&summary, sched_fields, sizeof sched_fields);
        fprintf(stderr,
                "BOOT_EVENT phase=stalled observation=no_new_flip "
                "no_frame_vblanks=%u seconds=%u %s\n",
                diff, diff / 60u, sched_fields);
        fflush(stderr);
        /* Which side of the display handoff stopped presenting: did the guest stop
         * asking for flips, or are its requests being refused? last_vcount vs
         * s_last_flip_vcount separates "no call since the last flip" from "calls
         * that did not present". */
        fprintf(stderr,
                "WATCHDOG_DISPLAY: calls=%lu immediate=%lu latched=%lu rejected=%lu "
                "last_call_v=%u last_req=0x%08x/%d/%d sync=%u "
                "last_err=0x%08x@v%u req=0x%08x/%d/%d sync=%u pending=%d active=0x%08x/%d/%d\n",
                s_setfb.calls, s_setfb.immediate, s_setfb.latched, s_setfb.rejected,
                s_setfb.last_vcount, s_setfb.last_addr, s_setfb.last_stride,
                s_setfb.last_fmt, s_setfb.last_sync,
                s_setfb.last_err, s_setfb.last_err_vcount, s_setfb.last_err_addr,
                s_setfb.last_err_stride, s_setfb.last_err_fmt, s_setfb.last_err_sync,
                s_display_latched_pending, s_display_active.addr,
                s_display_active.stride, s_display_active.fmt);
        /* Thread wait state: a parked thread's reason is read from the dump (wait
         * reason/deadline/callback/wakeup/join columns), not from a stale wait_obj. */
        sched_dump_threads();
        /* Movie-stack activity: sceMpeg and scePsmfPlayer are separate libraries; these
         * counters say whether either stack was being fed. */
        fprintf(stderr, "WATCHDOG_MPEG: put=%lu getavc=%lu avcdec=%lu nodata=%lu\n",
                g_mpeg_put, g_mpeg_getavc, g_mpeg_avcdec, g_mpeg_nodata);
        fprintf(stderr, "WATCHDOG_PSMF: player_calls=%lu getvideo=%lu getaudio=%lu\n",
                s_psmf_calls, s_psmf_getvideo, s_psmf_getaudio);
        fflush(stderr);
        { static int wde = -1;
          if (wde < 0) { const char *e = getenv("SR_WATCHDOG_EXIT"); wde = e ? atoi(e) : 0; }
          if (wde > 0 && diff >= (uint32_t)wde) {
              fprintf(stderr, "WATCHDOG: aborting after %u vblanks with no new frame (SR_WATCHDOG_EXIT=%d)\n", diff, wde);
              sr_flight_hang(diff, (uint32_t)wde);
              sr_run_end(1, "watchdog_exit", "SR_WATCHDOG_EXIT");
          }
        }
    }
    /* Dark-picture watch: flips keep arriving, but every probed frame since the stretch began
     * was dark. Like the no-frame watchdog, a neutral observation for the player and a
     * person to classify, not a hang verdict. */
    {
        uint32_t dark = 0u;
        /* A probe still being read back is collected first, without waiting; it is waited
         * for only when this tick's report could depend on its result. */
        picture_probe_collect(0);
        if (sr_picture_watch_tick_needs_probe(&s_picture_watch, s_vcount))
            picture_probe_collect(1);
        if (sr_picture_watch_tick(&s_picture_watch, s_vcount, &dark) == SR_PICTURE_WATCH_REPORT) {
            SrSchedWatchdogSummary summary;
            char sched_fields[256];
            sched_watchdog_summary(&summary);
            (void)sched_watchdog_summary_format(&summary, sched_fields, sizeof sched_fields);
            fprintf(stderr,
                    "BOOT_EVENT phase=stalled observation=dark_picture "
                    "dark_vblanks=%u seconds=%u %s\n",
                    dark, dark / 60u, sched_fields);
            fflush(stderr);
        }
    }
    /* Frame capture happens at sceDisplaySetFrameBuf (the instant a finished frame is presented),
     * which is the correct moment -- snapshotting here at an arbitrary vblank catches a buffer the
     * game has already begun clearing for the next frame. */

    /* SR_EXIT_AT_VBLANK=<V>: terminate cleanly once the guest has delivered V vblanks.
     *
     * A scripted route's useful work ends at its last press plus a settle window, but the only
     * stop control was -Duration, a wall-clock guess. Guessing low silently truncates the route
     * before its last inputs fire; guessing high burns minutes replaying a finished scene. This
     * makes the stop condition the same quantity the route is written in, so a route that ends
     * at vblank 41,200 stops there on every machine regardless of how fast it ran.
     *
     * PLACEMENT (exact, not "fully accounted"): this is the LAST statement of the tick, so
     * vblank V is complete in every respect this function is responsible for -- the frame
     * counter is advanced, ge_set_frame(V) has run, sr_ctrl_sample() has latched V's controller
     * sample (so a pad-script press scheduled for V is delivered before the exit), and the latch
     * assist and no-frame watchdog have run. What it does NOT wait for is work that happens outside
     * sr_vblank_tick: guest threads resumed by this vblank run after it returns, and a frame
     * whose sceDisplaySetFrameBuf lands later in vblank V is neither presented nor captured. So
     * a route's last input must be scheduled comfortably before V -- a settle window of a few
     * hundred vblanks -- and the last capture of interest must come from an earlier vblank.
     *
     * It ends the process; it never skips guest work, changes pacing, or touches rendering.
     * Exit status 0 -- reaching the requested vblank is success, unlike the watchdog abort. */
    hle_state_sample_vblank(s_vcount);
    hle_debug_commands_vblank(s_vcount);
    hle_enhancement_speed_vblank(s_vcount);
#if defined(__3DS__) || defined(SR_HLE_THREAD_SELFTEST)
    if (ge_finish_masked_pending()) sched_scanout_invalidate();
#endif
    {
        static uint32_t exit_at = 0; static int exit_init = 0;
        if (!exit_init) {
            exit_init = 1;
            const char *e = getenv("SR_EXIT_AT_VBLANK");
            unsigned long v = e && e[0] ? strtoul(e, NULL, 10) : 0ul;
            exit_at = v > UINT32_MAX ? UINT32_MAX : (uint32_t)v;
        }
        if (exit_at && s_vcount >= exit_at) {
            fprintf(stderr, "BOOT_EVENT phase=exit_at_vblank vblanks=%u (SR_EXIT_AT_VBLANK=%u)\n",
                    s_vcount, exit_at);
            sr_flight_budget(s_vcount);
            /* _Exit skips atexit, so the run end runs every finalizer itself: the audio
             * statistics and the SR_AUDIODUMP close, the texture dump and the recording, the
             * PSMF A/V and scene reports, the presenter release (the SR_PERF summary first), the
             * profile, the SR_SAMPLE_OUT tail and Ace Mode's report. Status 0. */
            sr_run_end(0, "exit_at_vblank", "SR_EXIT_AT_VBLANK");
        }
    }
}
static uint32_t h_DisplayGetVcount(CpuState *s) {
    (void)s;
    sched_vtime_refresh();
    return s_vcount;
}
/* The PSP scans hCountPerVblank=286 lines per frame (PPSSPP Core/HW/Display.cpp). The
 * scheduler owns the rational 59.94-Hz phase, so these observations advance with
 * elapsed guest time and remain unchanged when a game polls them repeatedly. */
static uint32_t h_DisplayGetCurrentHcount(CpuState *s) {
    (void)s;
    return sched_display_current_hcount();
}
/* pspautotests display/hcount. Only the accumulated count moves. */
static uint32_t h_DisplayGetAccumulatedHcount(CpuState *s) {
    (void)s;
    return (sched_display_accumulated_hcount() + s_hcount_offset) & 0x7fffffffu;
}
static uint32_t h_DisplayAdjustAccumulatedHcount(CpuState *s) {
    if (A0 > 0x7fffffffu) return 0x800001feu;
    s_hcount_offset = A0 - sched_display_accumulated_hcount();
    return 0;
}

/* display/pointers records both outputs and the error, but not the brightness.
 * PPSSPP-derived, not PSP-measured: hrydgard/ppsspp 5116eb3416142fde2efa8252701d5e893cb9bbe8,
 * sceDisplay.cpp, brightnessLevel and sceDisplayGetBrightness. */
static uint32_t h_DisplayGetBrightness(CpuState *s) {
    static int noted;
    static int kernel_noted;
    if (display_kernel_pointer(A0, A1, 0u))
        return display_kernel_pointer_error("sceDisplayGetBrightness", &kernel_noted);
    if (!A0 || !A1 || !sr_guest_span_writable(A0, 4u) || !sr_guest_span_writable(A1, 4u))
        return hle_unmodelled_stop("sceDisplayGetBrightness", "cannot write both values");
    if (!noted) {
        noted = 1;
        fprintf(stderr, "HLE: PPSSPP-derived, not PSP-measured: sceDisplayGetBrightness uses level 84\n");
    }
    MEM_W32(A0, 84);
    MEM_W32(A1, 0);
    return 0;
}

/* pspautotests display/pointers records the initial mode and kernel address error.
 * PPSSPP-derived, not PSP-measured: hrydgard/ppsspp 5116eb3416142fde2efa8252701d5e893cb9bbe8,
 * sceDisplay.cpp, sceDisplaySetResumeMode and sceDisplayGetResumeMode. */
static uint32_t h_DisplaySetResumeMode(CpuState *s) {
    static int noted;
    if (!noted) {
        noted = 1;
        fprintf(stderr, "HLE: PPSSPP-derived, not PSP-measured: sceDisplaySetResumeMode stores the mode for sceDisplayGetResumeMode\n");
    }
    s_resume_mode = A0;
    return 0;
}
static uint32_t h_DisplayGetResumeMode(CpuState *s) {
    static int kernel_noted;
    if (display_kernel_pointer(A0, 0u, 0u))
        return display_kernel_pointer_error("sceDisplayGetResumeMode", &kernel_noted);
    if (!A0 || !sr_guest_span_writable(A0, 4u))
        return hle_unmodelled_stop("sceDisplayGetResumeMode", "cannot write the mode");
    MEM_W32(A0, s_resume_mode);
    return 0;
}

/* sceDisplaySetMode(mode, width, height). PSPAutotests tests/display/setmode.expected (recorded on a
 * PSP): only mode 0 at 480x272 is accepted. Any other mode returns 0x80000107 (mode 1, 2, -1, and
 * mode 1 at 720x480 or 720x503), and mode 0 at any other size returns 0x80000104 (0x0, 512x272,
 * 960x544, 240x136); the accepted size is the one sceDisplayGetMode reports. The mode check wins
 * when both are wrong (mode 1 at 720x480). The call does not wait for a vblank as the PSP does
 * ("Vblank after set: 1"); the runtime replays no title display-driver bring-up: a title
 * initializes its own display state through its own code (#363). */
static uint32_t h_DisplaySetMode(CpuState *s) {
    uint32_t mode = s->r[4], width = s->r[5], height = s->r[6];
    if (mode != 0u) return 0x80000107u;                  /* SCE_DISPLAY_ERROR_INVALID_MODE */
    if (width != 480u || height != 272u) return 0x80000104u; /* SCE_DISPLAY_ERROR_INVALID_VALUE */
    fprintf(stderr, "DISPLAY_SET_MODE: mode=%u %ux%u (title %s)\n", mode, width, height,
            sr_title_config()->source_id);
    fflush(stderr);
    return 0; /* SCE_DISPLAY_SET_MODE_SUCCESS */
}

/* sceDisplaySetHoldMode(holdMode). No uOFW source pins it, and the PSPSDK headers do not declare
 * it. Three cells, each with its own evidence:
 *  - Mode 0 from a guest thread returns 0: PSP-measured (project oracle, PSP-KERNEL-MISC-001
 *    display-basic, tools/psp_oracle/manifest.json).
 *  - Any other mode from a guest thread records the mode and returns 0: PPSSPP-derived, not
 *    PSP-measured (hrydgard/ppsspp 77106069bf68fd80d4a7a5a519ae9d06b5677c4b,
 *    Core/HLE/sceDisplay.cpp sceDisplaySetHoldMode, "seems to do nothing in tests and accept all
 *    values").
 *  - A call from an interrupt handler answers SCE_KERNEL_ERROR_ILLEGAL_CONTEXT and records
 *    nothing: JPCSP-derived, not PSP-measured (jpcsp/jpcsp
 *    00ac4d6daedd89c0492093ae83fb0d3d819af414, src/jpcsp/HLE/modules/sceDisplay.java
 *    sceDisplaySetHoldMode, checkInsideInterrupt = true).
 * Each emulator-derived cell is noted on its first use in a run. What a hold does to the picture is
 * not measured, so the mode changes nothing else in this runtime; it is kept, from 0 at process
 * start as PPSSPP's display init sets it, for the display code to read once a measurement gives it
 * a meaning. */
static int32_t s_display_hold_mode;
static int s_display_hold_mode_noted;
static int s_display_hold_mode_intr_noted;

static uint32_t h_DisplaySetHoldMode(CpuState *s) {
    if (sched_is_intr_context()) {
        if (!s_display_hold_mode_intr_noted) {
            s_display_hold_mode_intr_noted = 1;
            fprintf(stderr, "HLE: JPCSP-derived, not PSP-measured: sceDisplaySetHoldMode from an "
                            "interrupt handler returns 0x80020064 and records nothing\n");
        }
        return SCE_KERNEL_ERROR_ILLEGAL_CONTEXT;
    }
    if ((int32_t)A0 != 0 && !s_display_hold_mode_noted) {
        s_display_hold_mode_noted = 1;
        fprintf(stderr, "HLE: PPSSPP-derived, not PSP-measured: sceDisplaySetHoldMode(%d) records "
                        "the mode and returns 0; a hold has no modeled effect on the picture\n",
                (int)A0);
    }
    s_display_hold_mode = (int32_t)A0;
    return 0;
}

int32_t sr_display_hold_mode(void) { return s_display_hold_mode; }

#ifdef SR_HLE_THREAD_SELFTEST
/* Test-build-only call-through to the production DisplaySetMode handler. */
uint32_t sr_hle_test_display_set_mode(CpuState *s) { return h_DisplaySetMode(s); }
void sr_hle_test_display_hold_mode_reset(void) {
    s_display_hold_mode = 0;
    s_display_hold_mode_noted = 0;
    s_display_hold_mode_intr_noted = 0;
}
#endif
#ifdef SR_HLE_THREAD_SELFTEST

/* See the forward declaration next to the counters themselves. */
void sr_display_test_flip_counts(unsigned long *calls, unsigned long *immediate,
                                 unsigned long *latched, unsigned long *rejected,
                                 uint32_t *last_err) {
    if (calls)     *calls     = s_setfb.calls;
    if (immediate) *immediate = s_setfb.immediate;
    if (latched)   *latched   = s_setfb.latched;
    if (rejected)  *rejected  = s_setfb.rejected;
    if (last_err)  *last_err  = s_setfb.last_err;
}
#endif /* SR_HLE_THREAD_SELFTEST */

/* The flip handler on its own: the media selftest registers just this display call so a
 * delivered picture reaches the production present path (issue #279). */
void hle_register_display_setframebuf_handler(void) {
    sr_hle_register(0x289d82fe, "sceDisplaySetFrameBuf", h_DisplaySetFrameBuf);
}

void hle_register_display_handlers(void) {
    hle_register_display_setframebuf_handler();
    sr_hle_register(0xeeda2e54, "sceDisplayGetFrameBuf", h_DisplayGetFrameBuf);
    /* The vblank waits -- 0x36cdfade sceDisplayWaitVblank (issue #83), its CB variant
     * 0x8eb9ec49, and the Start pair 0x984c27e7 / 0x46f186c3 -- are registered in
     * hle_register_wait_conformance_display. */
    sr_hle_register(0x0e20f177, "sceDisplaySetMode", h_DisplaySetMode);
    sr_hle_register(0x9c6eaad7, "sceDisplayGetVcount", h_DisplayGetVcount);
    sr_hle_register(0x773dd3a3, "sceDisplayGetCurrentHcount", h_DisplayGetCurrentHcount);
    sr_hle_register(0xa83ef139u, "sceDisplayAdjustAccumulatedHcount", h_DisplayAdjustAccumulatedHcount);
    sr_hle_register(0x21038913u, "sceDisplayIsVsync", h_DisplayIsVsync);
    sr_hle_register(0x31c4baa8u, "sceDisplayGetBrightness", h_DisplayGetBrightness);
    sr_hle_register(0xbf79f646u, "sceDisplayGetResumeMode", h_DisplayGetResumeMode);
    sr_hle_register(0xa544c486u, "sceDisplaySetResumeMode", h_DisplaySetResumeMode);
    sr_hle_register(0x210eab3a, "sceDisplayGetAccumulatedHcount", h_DisplayGetAccumulatedHcount);
    sr_hle_register(0x4d4e10ec, "sceDisplayIsVblank", h_DisplayIsVblank);
    sr_hle_register(0xb4f378fa, "sceDisplayIsForeground", h_DisplayIsForeground);
    sr_hle_register(0xdea197d4, "sceDisplayGetMode", h_DisplayGetMode);
    sr_hle_register(0xdba6c4c4, "sceDisplayGetFramePerSec", h_DisplayGetFramePerSec);
}

/* Registration runs of the shared helpers in hle.c (#307). Each holds one run of this file's
 * registrations, in their order, and is called from the helper where the run stood. */

/* From hle_register_kernel_import_sweep_handlers(). */
void hle_register_kernel_import_sweep_display(void) {
    sr_hle_register(0x40f1469c, "sceDisplayWaitVblankStartMulti", h_DisplayWaitVblankStartMulti);
    sr_hle_register(0x77ed8b3a, "sceDisplayWaitVblankStartMultiCB", h_DisplayWaitVblankStartMultiCB);
}

/* From hle_register_unregistered_import_batch(). */
void hle_register_unregistered_import_display(void) {
    sr_hle_register(0x7ed59bc4u, "sceDisplaySetHoldMode", h_DisplaySetHoldMode);
}

/* From hle_register_wait_conformance_handlers(). */
void hle_register_wait_conformance_display(void) {
    sr_hle_register(0x36cdfade, "sceDisplayWaitVblank", h_DisplayWaitVblank);
    sr_hle_register(0x984c27e7, "sceDisplayWaitVblankStart", h_DisplayWaitVblankStart);
    sr_hle_register(0x8eb9ec49, "sceDisplayWaitVblankCB", h_DisplayWaitVblankCB);
    sr_hle_register(0x46f186c3, "sceDisplayWaitVblankStartCB", h_DisplayWaitVblankStartCB);
}
