// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors
//
// videorec_selftest.c - selftest for the run recorder (src/rt/videorec.c, #1273).
//
// Drives the recorder the way the runtime does (presented frames, serviced VBLANKs at guest
// times, sceAudioOutput hand-offs) with synthetic pictures and sound, then reads the files back:
//   - one video frame per VBLANK from the first presented picture on: new pictures, repeats when
//     the guest did not flip, and skipped VCOUNT steps written as gap frames in their place;
//   - the WAV holds exactly floor(frames * 44100 * 1001 / 60000) samples;
//   - sync: an impulse handed over at a frame's VBLANK lands on that frame's first sample, one
//     handed over 8 ms later lands 352 samples later, and a channel's next buffer follows its
//     previous one with no gap;
//   - channel volume (0x8000 unity), the sum of two channels, and clipping;
//   - a GE-order (RGBX) picture is written in the video's BGRX order;
//   - a kept picture (a smooth-motion in-between) keeps its VBLANK and the picture after it
//     goes to the next one, pictures behind a carried one queue and are written in order, one
//     per VBLANK, a full queue replaces its newest picture and counts it, a pending kept picture
//     is read back before it can be replaced, and without a keep the newest picture wins;
//   - a picture of another size is refused and reported, never written;
//   - the recorder never writes the pixels or samples it is handed;
//   - with FFmpeg on PATH, the FFV1 encode and the mux finish with status PASS (SKIP otherwise,
//     and the final line names the skip);
//   - recording only on the deterministic clock; a named encoder, FFmpeg or codec that cannot
//     run refuses the recording (never raw frames in its place); free space under 4 GiB
//     refuses it and under 1 GiB stops it; a used folder keeps no earlier PASS; an output name
//     another program takes after the clear is refused by name and left as it was; and an encoder
//     that fails, a mux that fails or crashes, audio far ahead and audio that never reached
//     audio.wav each FAIL the recording with its reason (a fake FFmpeg: this binary);
//   - a fatal stop (_Exit, no atexit) after sr_videorec_finish_at leaves PASS naming the stop,
//     and one without it leaves INCOMPLETE, never PASS; a clean end records its exit status
//     0, and an exit(1) that names no end records "exit_status": null through the atexit
//     fallback the recorder arms when it starts from the environment (a child process: this
//     binary);
//   - the WAV header is 16-bit stereo PCM at 44100 Hz with sizes matching the file, sound handed
//     over before the recording starts is dropped and counted, a picture is read at its row
//     pitch, and a refused start's free-space credit is the earlier run's files.
// No game data, no GPU, no window: exit 0 = every check passed.

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#ifdef _WIN32
#include <direct.h>
#include <fcntl.h>
#include <io.h>
#include <process.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__linux__) && !defined(F_GETPIPE_SZ)
#define F_GETPIPE_SZ 1032 /* F_LINUX_SPECIFIC_BASE + 8, which glibc shows only to _GNU_SOURCE */
#endif
#endif

/* The selftest seams of videorec.h; the Makefile defines this too. */
#ifndef SR_VIDEOREC_SELFTEST
#define SR_VIDEOREC_SELFTEST 1
#endif
#include "videorec.h"

#if defined(NK_HAS_SPAWN) && !NK_HAS_SPAWN
/* Host contract #3406. Even raw recording must leave the output folder alone. */
int main(int argc, char **argv) {
    struct stat info;
    if (argc != 2 || stat(argv[1], &info) == 0) return 1;
#ifdef _WIN32
    if (_putenv_s("SR_VIDEOREC_DIR", argv[1]) || _putenv_s("SR_DETERMINISTIC_CLOCK", "1") ||
        _putenv_s("SR_VIDEOREC_CODEC", "raw")) return 1;
#else
    if (setenv("SR_VIDEOREC_DIR", argv[1], 1) || setenv("SR_DETERMINISTIC_CLOCK", "1", 1) ||
        setenv("SR_VIDEOREC_CODEC", "raw", 1)) return 1;
#endif
    if (sr_videorec_active() || sr_videorec_wants_frames() || sr_videorec_finish() ||
        stat(argv[1], &info) == 0) return 1;
    puts("videorec_selftest: PASS without spawn");
    return 0;
}
#else

/* Scratch files go beneath the BUILD_ROOT the Makefile passes as -DSR_SELFTEST_BUILD_ROOT, so a
 * scratch run never writes the checkout's build/ tree. */
#ifndef SR_SELFTEST_BUILD_ROOT
#define SR_SELFTEST_BUILD_ROOT "build"
#endif

#define W 64u
#define H 36u

static int s_failures;
/* What did not run, carried into the final line: a run with a skip is never a bare PASS. */
static int s_skips;
static char s_skipped[128];
#define CHECK(cond, msg)                                              \
    do {                                                              \
        if (!(cond)) {                                                \
            fprintf(stderr, "videorec_selftest FAIL: %s (line %d)\n", \
                    (msg), __LINE__);                                 \
            s_failures++;                                             \
        }                                                             \
    } while (0)

/* Guest time of VBLANK v on an exact 60000/1001 grid, in microseconds. */
static uint64_t vtime(uint32_t v) { return (uint64_t)v * 1001000000u / 60000u; }

static void fill(uint32_t *px, uint32_t value) {
    for (uint32_t i = 0; i < W * H; i++) px[i] = value;
}

static long file_size(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fclose(f);
    return n;
}

static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t le16(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8); }

/* audio.wav's samples, or NULL unless its header is the one the recording claims: a 44-byte PCM
 * header for 16-bit stereo at 44100 Hz whose RIFF and data sizes match the file's length. */
static int16_t *read_wav(const char *path, uint32_t *samples) {
    long size = file_size(path);
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    uint8_t h[44];
    int ok = size >= 44 && fread(h, 1, 44, f) == 44 && memcmp(h, "RIFF", 4) == 0 &&
             memcmp(h + 8, "WAVEfmt ", 8) == 0 && le32(h + 16) == 16u && le16(h + 20) == 1u &&
             le16(h + 22) == 2u && le32(h + 24) == 44100u && le32(h + 28) == 44100u * 4u &&
             le16(h + 32) == 4u && le16(h + 34) == 16u && memcmp(h + 36, "data", 4) == 0;
    uint32_t bytes = ok ? le32(h + 40) : 0u;
    ok = ok && bytes % 4u == 0 && (uint64_t)bytes == (uint64_t)size - 44u &&
         le32(h + 4) == 36u + bytes;
    if (!ok) {
        fprintf(stderr, "videorec_selftest: %s is not a 44100 Hz 16-bit stereo PCM WAV whose "
                        "sizes match its length\n", path);
        fclose(f);
        return NULL;
    }
    *samples = bytes / 4u;
    int16_t *s = (int16_t *)malloc(bytes ? bytes : 4u);
    uint8_t *raw = (uint8_t *)malloc(bytes ? bytes : 4u);
    if (!s || !raw || fread(raw, 1, bytes, f) != bytes) {
        free(s);
        free(raw);
        fclose(f);
        return NULL;
    }
    for (uint32_t i = 0; i < bytes / 2u; i++)
        s[i] = (int16_t)((uint16_t)raw[i * 2u] | ((uint16_t)raw[i * 2u + 1u] << 8));
    free(raw);
    fclose(f);
    return s;
}

static void path_in(char *out, size_t n, const char *dir, const char *name) {
    snprintf(out, n, "%s/%s", dir, name);
}

static int record_says(const char *dir, const char *status, const char *reason_part);
static void read_record_text(const char *dir, char *text, size_t cap);

static void make_dir(const char *d) {
#ifdef _WIN32
    (void)_mkdir(d);
#else
    (void)mkdir(d, 0755);
#endif
}

/* The main route: 40 VBLANKs from vcount 100, flips every other VBLANK, one skipped VCOUNT. */
static void test_timeline(const char *root) {
    char dir[600], p[700];
    snprintf(dir, sizeof dir, "%s/raw", root);
    CHECK(sr_videorec_test_start(dir, "raw"), "raw recording starts");

    static uint32_t px[W * H], copy[W * H];
    static int16_t buf[1024 * 2], buf_copy[1024 * 2];
    for (int i = 0; i < 1024; i++) { buf[i * 2] = 1000; buf[i * 2 + 1] = -1000; }
    memcpy(buf_copy, buf, sizeof buf);

    /* Sound before the first picture is not part of the recording. */
    sr_videorec_audio(0, buf, 1024, 0x8000, 0x8000, vtime(99));
    sr_videorec_vblank(99, vtime(99)); /* no picture yet: nothing starts */

    /* The samples mixed into the recording below, with copies: the recorder must not write
     * them either (an in-place volume would turn imp2's -12000 at 0x4000 into -6000). */
    static int16_t imp[1024 * 2], imp_copy[1024 * 2];
    imp[0] = imp[1] = 20000;
    memcpy(imp_copy, imp, sizeof imp);
    int16_t imp2[2] = { -12000, 12000 }, next[2] = { 7000, 7000 }, one[2] = { 100, 100 };
    int16_t loud[2] = { 30000, -30000 };
    const int16_t imp2_copy[2] = { -12000, 12000 }, next_copy[2] = { 7000, 7000 };
    const int16_t one_copy[2] = { 100, 100 }, loud_copy[2] = { 30000, -30000 };

    uint32_t v = 100;
    uint32_t written_value[64];
    int written = 0;
    uint32_t last_value = 0;
    for (int step = 0; step < 40; step++, v++) {
        if (step == 20) v++; /* the host skipped a VCOUNT step: a gap frame stands in */
        if (step % 2 == 0) {
            last_value = 0x00010000u * (uint32_t)step + 0x40u;
            fill(px, last_value);
            memcpy(copy, px, sizeof px);
            sr_videorec_guest_flip();
            sr_videorec_frame(px, W, H, W * 4u, SR_CAP_ORDER_BGRX);
            CHECK(memcmp(copy, px, sizeof px) == 0, "the recorder leaves the presented pixels alone");
        }
        if (step == 20) {
            uint32_t prev = written_value[written - 1];
            written_value[written++] = prev; /* the gap repeats the picture before it */
        }
        sr_videorec_vblank(v, vtime(v));
        written_value[written++] = last_value;
        if (step == 10) {
            /* A 1024-sample buffer on channel 1 at frame 10's VBLANK, an impulse at its start,
             * and a one-sample impulse 8 ms later on channel 2. */
            sr_videorec_audio(1, imp, 1024, 0x8000, 0x8000, vtime(v));
            sr_videorec_audio(2, imp2, 1, 0x4000, 0x8000, vtime(v) + 8000u);
            /* Channel 1's next buffer, handed over while the first still plays, follows it. */
            sr_videorec_audio(1, next, 1, 0x8000, 0x8000, vtime(v) + 5000u);
            /* Channel 5 runs dry: its next buffer, handed over 12 ms on, starts then. */
            sr_videorec_audio(5, one, 1, 0x8000, 0x8000, vtime(v) + 1000u);
            sr_videorec_audio(5, one, 1, 0x8000, 0x8000, vtime(v) + 12000u);
        }
        if (step == 30) {
            /* Two channels summing past full scale clip. */
            sr_videorec_audio(3, loud, 1, 0x8000, 0x8000, vtime(v));
            sr_videorec_audio(4, loud, 1, 0x8000, 0x8000, vtime(v));
        }
    }
    CHECK(memcmp(buf, buf_copy, sizeof buf) == 0,
          "the recorder leaves the samples handed over before the recording alone");
    CHECK(memcmp(imp, imp_copy, sizeof imp) == 0 && memcmp(imp2, imp2_copy, sizeof imp2) == 0 &&
              memcmp(next, next_copy, sizeof next) == 0 && memcmp(one, one_copy, sizeof one) == 0 &&
              memcmp(loud, loud_copy, sizeof loud) == 0,
          "the recorder leaves the guest samples it mixes alone");

    /* A picture of another size is refused, not written. */
    static uint32_t big[W * 2 * H];
    sr_videorec_frame(big, W * 2u, H, W * 8u, SR_CAP_ORDER_BGRX);
    SrVideoRecStats st;
    sr_videorec_test_stats(&st);
    CHECK(st.refused_frames == 1, "a picture of another size is refused");

    CHECK(sr_videorec_finish() == 0, "a recording with a refused picture reports FAIL");
    sr_videorec_test_stats(&st);
    CHECK(st.first_vcount == 100, "the recording starts at the first presented picture");
    CHECK(st.frames == 41, "40 serviced VBLANKs plus one gap give 41 frames");
    CHECK(st.new_frames == 20, "20 flips are 20 new frames");
    CHECK(st.guest_flips == 20, "the guest's 20 flips are counted");
    CHECK(st.repeat_frames == 20, "VBLANKs without a flip repeat the picture");
    CHECK(st.gap_frames == 1, "the skipped VCOUNT step is one gap frame");
    CHECK(st.late_vblanks == 0, "an exact guest-time grid has no late VBLANKs");
    CHECK(st.width == W && st.height == H, "the first picture fixes the size");

    path_in(p, sizeof p, dir, "video.bgr0");
    CHECK(file_size(p) == (long)(41u * W * H * 4u), "video.bgr0 holds exactly 41 frames");
    FILE *f = fopen(p, "rb");
    if (f) {
        static uint32_t got[W * H];
        for (int k = 0; k < 41; k++) {
            if (fread(got, 4, W * H, f) != W * H) { CHECK(0, "frame read"); break; }
            CHECK(got[0] == written_value[k] && got[W * H - 1] == written_value[k],
                  "each frame holds the picture shown at its VBLANK");
        }
        fclose(f);
    }

    uint32_t n = 0;
    path_in(p, sizeof p, dir, "audio.wav");
    int16_t *a = read_wav(p, &n);
    CHECK(a != NULL, "audio.wav reads back");
    CHECK(n == (uint32_t)sr_videorec_frame_sample(41), "audio length equals the video's");
    CHECK(n == 30165u, "41 frames are 30165 samples at 44100 Hz");
    /* The indexed reads below need the full length; a short file already failed above. */
    if (a && n == 30165u) {
        /* The +1000/-1000 buffer handed over before the first picture is dropped, not placed at
         * the recording's start (or trimmed into it). */
        int pre_start_silent = 1;
        for (uint32_t i = 0; i < 1024u * 2u; i++) pre_start_silent &= a[i] == 0;
        CHECK(pre_start_silent, "sound handed over before the first picture is not recorded");
        uint64_t s10 = sr_videorec_frame_sample(10);
        CHECK(a[s10 * 2] == 20000 && a[s10 * 2 + 1] == 20000,
              "an impulse at frame 10's VBLANK is frame 10's first sample");
        CHECK(a[(s10 - 1) * 2] == 0, "nothing before it");
        CHECK(a[(s10 + 1) * 2] == 0, "the impulse buffer's second sample is silent");
        CHECK(a[(s10 + 1024) * 2] == 7000, "the channel's next buffer follows on without a gap");
        CHECK(a[(s10 + 1023) * 2] == 0 && a[(s10 + 1025) * 2] == 0, "and only there");
        CHECK(a[(s10 + 44) * 2] == 100 && a[(s10 + 45) * 2] == 0, "1 ms is 44 samples");
        CHECK(a[(s10 + 529) * 2] == 100, "a channel that ran dry restarts when handed over");
        CHECK(a[(s10 + 352) * 2] == -6000 && a[(s10 + 352) * 2 + 1] == 12000,
              "8 ms after the VBLANK is 352 samples later, at the channel's volume");
        /* Step 30 is frame 31: the gap frame at step 20 keeps its place on the timeline. */
        uint64_t s31 = sr_videorec_frame_sample(31);
        CHECK(a[s31 * 2] == 32767 && a[s31 * 2 + 1] == -32768, "the sum of two channels clips");
    }
    free(a);

    path_in(p, sizeof p, dir, "record.json");
    CHECK(file_size(p) > 0, "record.json is written");
    static char text[8192];
    read_record_text(dir, text, sizeof text);
    CHECK(strstr(text, "\"audio_before_start\": 1024,") != NULL,
          "record.json counts the 1024 samples handed over before the first picture");
    path_in(p, sizeof p, dir, "frames.csv");
    f = fopen(p, "r");
    int rows = 0, gaps = 0;
    if (f) {
        char line[128];
        while (fgets(line, sizeof line, f)) {
            rows++;
            if (strstr(line, ",gap")) gaps++;
        }
        fclose(f);
    }
    CHECK(rows == 42 && gaps == 1, "frames.csv has a header and one row per frame");
    path_in(p, sizeof p, dir, "logic.srt");
    f = fopen(p, "r");
    char srt[256] = { 0 };
    if (f) {
        size_t n = fread(srt, 1, sizeof srt - 1, f);
        srt[n] = 0;
        fclose(f);
    }
    /* 41 frames: one partial cue, frames 0..41, with the 20 flips. */
    CHECK(strstr(srt, "1\n00:00:00,000 --> 00:00:00,684\ngame 29.2 fps (20 frames)") != NULL,
          "logic.srt carries the game's frame rate for the recorded stretch");
}

/* A one-shot replaces what its own channel still had to play, and nothing of another channel. */
static void test_replaced_sound(const char *root) {
    char dir[600], p[700];
    static uint32_t px[W * H];
    static int16_t old[2048 * 2], other[2048 * 2], fresh[128 * 2];
    for (int i = 0; i < 2048 * 2; i++) { old[i] = 111; other[i] = 5; }
    for (int i = 0; i < 128 * 2; i++) fresh[i] = 222;
    snprintf(dir, sizeof dir, "%s/replace", root);
    CHECK(sr_videorec_test_start(dir, "raw"), "the replacement recording starts");
    fill(px, 1u);
    sr_videorec_frame(px, W, H, W * 4u, SR_CAP_ORDER_BGRX);
    sr_videorec_vblank(100, vtime(100));
    sr_videorec_audio_replace(7, vtime(100));
    sr_videorec_audio(7, old, 2048, 0x8000, 0x8000, vtime(100));
    sr_videorec_audio(3, other, 2048, 0x8000, 0x8000, vtime(100));
    sr_videorec_vblank(101, vtime(101));
    sr_videorec_audio_replace(7, vtime(101));
    sr_videorec_audio(7, fresh, 128, 0x8000, 0x8000, vtime(101));
    for (uint32_t v = 102; v < 106; v++) sr_videorec_vblank(v, vtime(v));
    CHECK(sr_videorec_finish() == 1, "a recording with a replaced sound reports PASS");
    path_in(p, sizeof p, dir, "audio.wav");
    uint32_t n = 0;
    int16_t *a = read_wav(p, &n);
    const uint32_t at = (uint32_t)sr_videorec_frame_sample(1);
    CHECK(a != NULL && n > 2048u + 128u, "the recording is longer than both sounds");
    if (a && n > 2048u + 128u) {
        int good = 1;
        for (uint32_t i = 0; i < n * 2u; i++) {
            const uint32_t f = i / 2u;
            const int want = (f < at ? 111 : f < at + 128u ? 222 : 0) + (f < 2048u ? 5 : 0);
            good &= a[i] == want;
        }
        CHECK(good, "the old sound ends where the new one starts, beside the other channel's");
    }
    free(a);
}

/* The pictures of a raw recording's frames, by their first pixel. */
static int read_firsts(const char *dir, uint32_t *out, int max) {
    char p[700];
    path_in(p, sizeof p, dir, "video.bgr0");
    FILE *f = fopen(p, "rb");
    if (!f) return 0;
    static uint32_t got[W * H];
    int n = 0;
    while (n < max && fread(got, 4, W * H, f) == W * H) out[n++] = got[0];
    fclose(f);
    return n;
}

static uint32_t s_pending_px[W * H];
static int s_resolved;
static int resolve_test_picture(void) {
    s_resolved++;
    sr_videorec_frame(s_pending_px, W, H, W * 4u, SR_CAP_ORDER_BGRX);
    return 1;
}

/* A kept picture (an Ace smooth-motion in-between) keeps its VBLANK: the picture presented after
 * it before that VBLANK goes to the next VBLANK, as the screen shows it, where newest-wins would
 * have dropped the kept one unread (a 30 Hz game with smooth motion recorded at 30 pictures a
 * second). Without a keep, the newest picture still wins. */
static void test_keep(const char *root) {
    char dir[600];
    static uint32_t px[W * H];
    uint32_t got[16];
    SrVideoRecStats st;

    /* The 30 Hz pattern: real A, then per game frame an in-between M (kept) presented after one
     * VBLANK and the held real frame presented before the next. */
    snprintf(dir, sizeof dir, "%s/keep", root);
    CHECK(sr_videorec_test_start(dir, "raw"), "the keep recording starts");
    fill(px, 0xA0u); sr_videorec_frame(px, W, H, W * 4u, SR_CAP_ORDER_BGRX);
    sr_videorec_vblank(100, vtime(100));                              /* A */
    fill(px, 0x10u); sr_videorec_frame(px, W, H, W * 4u, SR_CAP_ORDER_BGRX);
    sr_videorec_frame_keep();                                          /* M1 */
    fill(px, 0xB0u); sr_videorec_frame(px, W, H, W * 4u, SR_CAP_ORDER_BGRX); /* B, same period */
    sr_videorec_vblank(101, vtime(101));                              /* M1 */
    sr_videorec_vblank(102, vtime(102));                              /* B, carried */
    fill(px, 0x20u); sr_videorec_frame(px, W, H, W * 4u, SR_CAP_ORDER_BGRX);
    sr_videorec_frame_keep();                                          /* M2 */
    sr_videorec_vblank(103, vtime(103));                              /* M2 */
    fill(px, 0xC0u); sr_videorec_frame(px, W, H, W * 4u, SR_CAP_ORDER_BGRX);
    sr_videorec_vblank(104, vtime(104));                              /* C */
    sr_videorec_vblank(105, vtime(105));                              /* C again */
    /* A carried picture keeps its VBLANK too: D after it goes on to the next. */
    fill(px, 0x30u); sr_videorec_frame(px, W, H, W * 4u, SR_CAP_ORDER_BGRX);
    sr_videorec_frame_keep();
    fill(px, 0xD0u); sr_videorec_frame(px, W, H, W * 4u, SR_CAP_ORDER_BGRX);
    sr_videorec_vblank(106, vtime(106));                              /* M3 */
    fill(px, 0xE0u); sr_videorec_frame(px, W, H, W * 4u, SR_CAP_ORDER_BGRX);
    sr_videorec_vblank(107, vtime(107));                              /* D, carried */
    sr_videorec_vblank(108, vtime(108));                              /* E, carried in turn */
    sr_videorec_test_stats(&st);
    CHECK(sr_videorec_finish() == 1, "a recording with kept pictures reports PASS");
    static const uint32_t want[] = { 0xA0u, 0x10u, 0xB0u, 0x20u, 0xC0u, 0xC0u, 0x30u, 0xD0u, 0xE0u };
    int n = read_firsts(dir, got, 16);
    CHECK(n == 9, "one frame per VBLANK");
    for (int k = 0; k < n && k < 9; k++)
        CHECK(got[k] == want[k], "a kept picture is written at its VBLANK, the next at the next");
    CHECK(st.carried_frames == 3 && st.new_frames == 8 && st.repeat_frames == 1,
          "carried pictures are counted, and each is a new frame");

    /* The same through a GPU readback: a kept picture still pending is read back when the next
     * present registers its own, never replaced unread. */
    snprintf(dir, sizeof dir, "%s/keep-pending", root);
    CHECK(sr_videorec_test_start(dir, "raw"), "the pending keep recording starts");
    s_resolved = 0;
    fill(s_pending_px, 0xA0u); sr_videorec_frame_pending(resolve_test_picture);
    sr_videorec_vblank(200, vtime(200));                              /* A */
    fill(s_pending_px, 0x10u); sr_videorec_frame_pending(resolve_test_picture);
    sr_videorec_frame_keep();
    sr_videorec_frame_pending(resolve_test_picture);                   /* M read back here */
    CHECK(s_resolved == 2, "the kept picture is read back before the next present replaces it");
    fill(s_pending_px, 0xB0u);
    sr_videorec_vblank(201, vtime(201));                              /* M */
    sr_videorec_vblank(202, vtime(202));                              /* B */
    CHECK(sr_videorec_finish() == 1, "a recording with a pending kept picture reports PASS");
    n = read_firsts(dir, got, 16);
    CHECK(n == 3 && got[0] == 0xA0u && got[1] == 0x10u && got[2] == 0xB0u,
          "the pending kept picture keeps its VBLANK");

    /* Without a keep the newest picture wins, as before. */
    snprintf(dir, sizeof dir, "%s/keep-none", root);
    CHECK(sr_videorec_test_start(dir, "raw"), "the newest-wins recording starts");
    fill(px, 0xA0u); sr_videorec_frame(px, W, H, W * 4u, SR_CAP_ORDER_BGRX);
    sr_videorec_vblank(300, vtime(300));
    fill(px, 0x10u); sr_videorec_frame(px, W, H, W * 4u, SR_CAP_ORDER_BGRX);
    fill(px, 0xB0u); sr_videorec_frame(px, W, H, W * 4u, SR_CAP_ORDER_BGRX);
    sr_videorec_vblank(301, vtime(301));
    sr_videorec_vblank(302, vtime(302));
    sr_videorec_test_stats(&st);
    CHECK(sr_videorec_finish() == 1, "the newest-wins recording reports PASS");
    n = read_firsts(dir, got, 16);
    CHECK(n == 3 && got[1] == 0xB0u && got[2] == 0xB0u && st.carried_frames == 0,
          "without a keep, a later picture replaces the earlier one");

    /* A kept in-between presented while a carried real frame still waits goes behind it, not over
     * it: A, M1 kept with B1 after it, then M2 kept and B2 before the VBLANK that writes B1. */
    snprintf(dir, sizeof dir, "%s/keep-queue", root);
    CHECK(sr_videorec_test_start(dir, "raw"), "the carry queue recording starts");
    fill(px, 0xA0u); sr_videorec_frame(px, W, H, W * 4u, SR_CAP_ORDER_BGRX);
    sr_videorec_vblank(400, vtime(400));                              /* A */
    fill(px, 0x10u); sr_videorec_frame(px, W, H, W * 4u, SR_CAP_ORDER_BGRX);
    sr_videorec_frame_keep();                                          /* M1 */
    fill(px, 0xB0u); sr_videorec_frame(px, W, H, W * 4u, SR_CAP_ORDER_BGRX); /* B1, carried */
    sr_videorec_vblank(401, vtime(401));                              /* M1 */
    fill(px, 0x20u); sr_videorec_frame(px, W, H, W * 4u, SR_CAP_ORDER_BGRX);
    sr_videorec_frame_keep();                                          /* M2, behind B1 */
    fill(px, 0xC0u); sr_videorec_frame(px, W, H, W * 4u, SR_CAP_ORDER_BGRX); /* B2, behind M2 */
    sr_videorec_vblank(402, vtime(402));                              /* B1 */
    sr_videorec_vblank(403, vtime(403));                              /* M2 */
    sr_videorec_vblank(404, vtime(404));                              /* B2 */
    sr_videorec_test_stats(&st);
    CHECK(sr_videorec_finish() == 1, "the carry queue recording reports PASS");
    n = read_firsts(dir, got, 16);
    CHECK(n == 5 && got[0] == 0xA0u && got[1] == 0x10u && got[2] == 0xB0u && got[3] == 0x20u &&
              got[4] == 0xC0u,
          "carried pictures are written in order, one per VBLANK, none lost");
    CHECK(st.replaced_frames == 0 && st.carried_frames == 3 && st.repeat_frames == 0,
          "a queue that never filled replaces nothing");

    /* With the queue full the newest picture replaces the newest queued one, and that is counted. */
    snprintf(dir, sizeof dir, "%s/keep-full", root);
    CHECK(sr_videorec_test_start(dir, "raw"), "the full carry queue recording starts");
    fill(px, 0xA0u); sr_videorec_frame(px, W, H, W * 4u, SR_CAP_ORDER_BGRX);
    sr_videorec_vblank(500, vtime(500));                              /* A */
    fill(px, 0x10u); sr_videorec_frame(px, W, H, W * 4u, SR_CAP_ORDER_BGRX);
    sr_videorec_frame_keep();                                          /* M */
    for (uint32_t i = 1; i <= 4; i++) {                                /* P1..P4, three fit */
        fill(px, 0x20u + i); sr_videorec_frame(px, W, H, W * 4u, SR_CAP_ORDER_BGRX);
    }
    for (uint32_t v = 501; v <= 504; v++) sr_videorec_vblank(v, vtime(v));
    sr_videorec_test_stats(&st);
    CHECK(sr_videorec_finish() == 1, "the full carry queue recording reports PASS");
    n = read_firsts(dir, got, 16);
    CHECK(n == 5 && got[0] == 0xA0u && got[1] == 0x10u && got[2] == 0x21u && got[3] == 0x22u &&
              got[4] == 0x24u,
          "a full queue replaces its newest picture and the rest stay in order");
    CHECK(st.replaced_frames == 1 && st.carried_frames == 3,
          "the picture a full queue lost is counted");
    sr_videorec_test_reset();
}

/* A GE render target (RGBX) is written in BGRX order, and a clean recording reports PASS. */
static void test_order_and_pass(const char *root) {
    char dir[600], p[700];
    snprintf(dir, sizeof dir, "%s/order", root);
    CHECK(sr_videorec_test_start(dir, "raw"), "second recording starts");
    static uint8_t rgbx[W * H * 4];
    for (uint32_t i = 0; i < W * H; i++) {
        rgbx[i * 4] = 0x11; rgbx[i * 4 + 1] = 0x22; rgbx[i * 4 + 2] = 0x33; rgbx[i * 4 + 3] = 0xff;
    }
    static uint8_t rgbx_copy[W * H * 4];
    memcpy(rgbx_copy, rgbx, sizeof rgbx);
    sr_videorec_frame(rgbx, W, H, W * 4u, SR_CAP_ORDER_RGBX);
    CHECK(memcmp(rgbx, rgbx_copy, sizeof rgbx) == 0,
          "the RGBX reorder leaves the presented pixels alone");
    for (uint32_t v = 7; v < 12; v++) sr_videorec_vblank(v, vtime(v));
    /* A late host: two VBLANKs serviced at nearly the same guest instant. */
    sr_videorec_vblank(12, vtime(11) + 100u);
    CHECK(sr_videorec_finish() == 1, "a clean recording reports PASS");
    SrVideoRecStats st;
    sr_videorec_test_stats(&st);
    CHECK(st.frames == 6 && st.late_vblanks == 1, "a VBLANK serviced late is counted");
    path_in(p, sizeof p, dir, "video.bgr0");
    FILE *f = fopen(p, "rb");
    uint8_t px[4] = { 0, 0, 0, 0 };
    if (f) {
        CHECK(fread(px, 1, 4, f) == 4, "first pixel reads");
        fclose(f);
    }
    CHECK(px[0] == 0x33 && px[1] == 0x22 && px[2] == 0x11, "RGBX is written as BGRX");
    uint32_t n = 0;
    path_in(p, sizeof p, dir, "audio.wav");
    int16_t *a = read_wav(p, &n);
    CHECK(a && n == (uint32_t)sr_videorec_frame_sample(6), "a silent run still has full-length audio");
    free(a);
}

/* A picture whose rows are longer than its width (a PSP framebuffer is 480 pixels wide in a
 * 512-pixel stride) is read row by row at its row pitch in both orders: every written row is its
 * own source row, the padding past the width is never written, and the source stays as it was. */
static void test_stride(const char *root) {
    enum { PITCH = W + 8u };
    static uint8_t src[PITCH * 4u * H], src_copy[PITCH * 4u * H], got[W * H * 4u];
    static const struct { const char *name; int order; } orders[] = {
        { "stride-bgrx", SR_CAP_ORDER_BGRX },
        { "stride-rgbx", SR_CAP_ORDER_RGBX },
    };
    for (size_t o = 0; o < sizeof orders / sizeof orders[0]; o++) {
        char dir[600], p[700];
        snprintf(dir, sizeof dir, "%s/%s", root, orders[o].name);
        for (uint32_t y = 0; y < H; y++) {
            for (uint32_t x = 0; x < PITCH; x++) {
                uint8_t *q = src + ((size_t)y * PITCH + x) * 4u;
                if (x < W) {
                    q[0] = (uint8_t)y; q[1] = (uint8_t)x; q[2] = (uint8_t)(0x40u + y); q[3] = 0x7f;
                } else {
                    q[0] = q[1] = q[2] = q[3] = 0xee; /* the stride's padding */
                }
            }
        }
        memcpy(src_copy, src, sizeof src);
        CHECK(sr_videorec_test_start(dir, "raw"), orders[o].name);
        sr_videorec_frame(src, W, H, PITCH * 4u, orders[o].order);
        CHECK(memcmp(src, src_copy, sizeof src) == 0,
              "the recorder leaves a padded picture's pixels alone");
        sr_videorec_vblank(1, vtime(1));
        CHECK(sr_videorec_finish() == 1, "a padded picture's recording reports PASS");
        path_in(p, sizeof p, dir, "video.bgr0");
        CHECK(file_size(p) == (long)(W * H * 4u), "a padded picture is one frame of its own width");
        FILE *f = fopen(p, "rb");
        int read_ok = f && fread(got, 1, sizeof got, f) == sizeof got;
        if (f) fclose(f);
        CHECK(read_ok, "the padded picture's frame reads back");
        int rows_ok = read_ok;
        for (uint32_t y = 0; y < H && rows_ok; y++) {
            for (uint32_t x = 0; x < W; x++) {
                const uint8_t *s = src + ((size_t)y * PITCH + x) * 4u;
                const uint8_t *d = got + ((size_t)y * W + x) * 4u;
                int same = orders[o].order == SR_CAP_ORDER_BGRX
                               ? memcmp(d, s, 4) == 0
                               : d[0] == s[2] && d[1] == s[1] && d[2] == s[0] && d[3] == 0;
                if (!same) { rows_ok = 0; break; }
            }
        }
        CHECK(rows_ok, "each written row is its source row at the row pitch, without padding");
    }
    sr_videorec_test_reset();
}

/* SR_VIDEOREC_START: nothing before the start VBLANK, and the picture presented in the period
 * before it is the first frame. */
static void test_start(const char *root) {
    char dir[600];
    snprintf(dir, sizeof dir, "%s/start", root);
    CHECK(sr_videorec_test_start_at(dir, "raw", 50u), "a recording with a start VBLANK starts");
    static uint32_t px[W * H];
    int16_t s[2] = { 1, 1 };
    for (uint32_t v = 40; v < 60; v++) {
        CHECK(sr_videorec_wants_frames() == (v >= 50u),
              "pictures are wanted once the VBLANK before the start was serviced");
        fill(px, v);
        sr_videorec_frame(px, W, H, W * 4u, SR_CAP_ORDER_BGRX);
        sr_videorec_audio(0, s, 1, 0x8000, 0x8000, vtime(v) + 10u);
        sr_videorec_vblank(v, vtime(v));
    }
    CHECK(sr_videorec_finish() == 1, "a started recording reports PASS");
    SrVideoRecStats st;
    sr_videorec_test_stats(&st);
    CHECK(st.first_vcount == 50 && st.frames == 10, "the recording holds VBLANKs 50..59");
    char p[700];
    path_in(p, sizeof p, dir, "video.bgr0");
    FILE *f = fopen(p, "rb");
    uint32_t first = 0;
    if (f) {
        CHECK(fread(&first, 4, 1, f) == 1, "first pixel reads");
        fclose(f);
    }
    CHECK(first == 50u, "the first frame is the picture presented just before VBLANK 50");
    uint32_t n = 0;
    path_in(p, sizeof p, dir, "audio.wav");
    int16_t *a = read_wav(p, &n);
    CHECK(a && n == (uint32_t)sr_videorec_frame_sample(10), "a started recording's audio is its ten frames long");
    if (a && n == (uint32_t)sr_videorec_frame_sample(10)) {
        /* Each sample is handed over 10 us after its VBLANK, before that VBLANK is serviced: the
         * ones for VBLANKs 40..50 come before the recording starts and are dropped, and those for
         * 51..59 land on frames 1..9's first samples. Nothing else is in the file. */
        uint32_t nonzero = 0;
        for (uint32_t i = 0; i < n * 2u; i++) nonzero += a[i] != 0;
        int placed = 1;
        for (uint64_t k = 1; k <= 9; k++) {
            uint64_t s = sr_videorec_frame_sample(k);
            placed &= a[s * 2] == 1 && a[s * 2 + 1] == 1;
        }
        CHECK(placed && nonzero == 9u * 2u,
              "only the sound handed over after the start is recorded, each at its frame");
    }
    free(a);
    static char text[8192];
    read_record_text(dir, text, sizeof text);
    CHECK(strstr(text, "\"audio_before_start\": 11,") != NULL,
          "record.json counts the 11 samples handed over before the start");
}

/* With FFmpeg on PATH: the FFV1 encode and the mux. */
static void test_ffmpeg(const char *root) {
    char dir[600], p[700];
    snprintf(dir, sizeof dir, "%s/ffv1", root);
    if (!sr_videorec_test_start(dir, "ffv1")) {
        CHECK(record_says(dir, "REFUSED", "is not in any absolute PATH entry"),
              "without FFmpeg an encoded recording is refused, not written raw");
        printf("videorec_selftest: SKIP ffv1 (FFmpeg is not on PATH; the recording was refused)\n");
        s_skips++;
        snprintf(s_skipped, sizeof s_skipped, "ffv1");
        return;
    }
    static uint32_t px[W * H];
    int16_t tone[735 * 2];
    for (int i = 0; i < 735; i++) tone[i * 2] = tone[i * 2 + 1] = (int16_t)((i % 50) * 400 - 10000);
    for (uint32_t v = 1; v <= 30; v++) {
        fill(px, 0x00102030u + v);
        sr_videorec_frame(px, W, H, W * 4u, SR_CAP_ORDER_BGRX);
        sr_videorec_vblank(v, vtime(v));
        sr_videorec_audio(0, tone, 735, 0x8000, 0x8000, vtime(v));
    }
    int ok = sr_videorec_finish();
    CHECK(ok == 1, "the FFV1 recording reports PASS");
    path_in(p, sizeof p, dir, "recording.mkv");
    CHECK(file_size(p) > 0, "recording.mkv is muxed");
    printf("videorec_selftest: ffv1 encode and mux PASS\n");
}

/* ---- failure paths (#2080 review) ------------------------------------------------------------
 *
 * This binary is also the fake FFmpeg the failure tests start through SR_VIDEOREC_FFMPEG: run
 * with "-hide_banner" first (as the recorder starts FFmpeg), it acts as the encoder (input "-")
 * or the muxer (input files) as NK_VIDEOREC_FAKE_FFMPEG says, for example "enc=ok;mux=crash":
 *   enc=ok       read every frame and store the raw bytes in the output file
 *   enc=slow:MS  the same, stalling MS milliseconds inside each frame (a stalled encoder)
 *   enc=fail     exit 3 without reading     enc=dead  exit 0 without reading
 *   mux=ok       copy the first input to the output     mux=fail  exit 1
 *   mux=crash    die as a crash does: on Windows exit code 0xC0000005 (negative as an int)
 * display_smoke/generate.py starts the recorder with enc=slow to prove that a stalled encoder
 * leaves the guest timeline as it was.
 *
 * enc=slow stalls once each frame's first byte has arrived, so every stall falls inside the
 * recorder's write of that frame however fast or slow the host makes the frames (#3481): a stall
 * between frames is felt only by a recorder that is already waiting, so whether one was felt
 * depended on the host's load. The byte is read unbuffered, so the rest of the frame is still the
 * recorder's to write. Where that rest is more than the pipe holds (Linux, whose 64 KiB pipe is
 * smaller than a frame), the recorder cannot finish the write before the stall ends: that stall
 * held it. With NK_VIDEOREC_FAKE_STALLS naming a file, the encoder writes there
 * "stalls=N held=N stalled_us=N": its stalls, the ones that held the recorder, and their time on
 * the monotonic clock the recorder's encoder_write_ms also reads. On Windows the recorder sizes the
 * pipe to about two frames, so a write can finish while the encoder stalls and held stays 0. */


static void sleep_ms(unsigned ms) {
#ifdef _WIN32
    Sleep(ms);
#else
    struct timespec ts = { (time_t)(ms / 1000u), (long)(ms % 1000u) * 1000000L };
    nanosleep(&ts, NULL);
#endif
}

/* The monotonic clock videorec.c's encoder_write_ms reads (vr_now_us). */
static uint64_t fake_now_us(void) {
#ifdef _WIN32
    static LARGE_INTEGER freq;
    LARGE_INTEGER c;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&c);
    uint64_t f = (uint64_t)freq.QuadPart, t = (uint64_t)c.QuadPart;
    return t / f * 1000000u + t % f * 1000000u / f;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
#endif
}

/* How many bytes the pipe on stdin holds, or 0 where that cannot be read. */
static size_t fake_stdin_pipe_bytes(void) {
#if defined(F_GETPIPE_SZ)
    int n = fcntl(0, F_GETPIPE_SZ);
    return n > 0 ? (size_t)n : 0u;
#else
    return 0u;
#endif
}

static const char *fake_mode(const char *role, char *out, size_t n) {
    const char *spec = getenv("NK_VIDEOREC_FAKE_FFMPEG");
    out[0] = '\0';
    if (!spec) return out;
    size_t rl = strlen(role);
    for (const char *p = spec; *p;) {
        const char *end = strchr(p, ';');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        if (len > rl && strncmp(p, role, rl) == 0 && p[rl] == '=') {
            size_t m = len - rl - 1u < n - 1u ? len - rl - 1u : n - 1u;
            memcpy(out, p + rl + 1u, m);
            out[m] = '\0';
            return out;
        }
        if (!end) break;
        p = end + 1;
    }
    return out;
}

static const char *strip_file_url(const char *p) { return strncmp(p, "file:", 5) == 0 ? p + 5 : p; }

/* The mux must not read the runtime's stdin: "-nostdin" is on its command line and its stdin is
 * the null device, not the runtime's console, terminal or a harness's pipe. */
static int fake_mux_has_no_stdin(int argc, char **argv) {
    int nostdin = 0;
    for (int i = 1; i < argc; i++)
        if (strcmp(argv[i], "-nostdin") == 0) nostdin = 1;
    if (!nostdin) {
        fprintf(stderr, "fake ffmpeg: the mux was started without -nostdin\n");
        return 0;
    }
#ifdef _WIN32
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;
    int null_in = in && in != INVALID_HANDLE_VALUE && GetFileType(in) == FILE_TYPE_CHAR &&
                  !GetConsoleMode(in, &mode);
#else
    struct stat a, b;
    int null_in = fstat(0, &a) == 0 && stat("/dev/null", &b) == 0 && S_ISCHR(a.st_mode) &&
                  a.st_rdev == b.st_rdev;
#endif
    if (!null_in) fprintf(stderr, "fake ffmpeg: the mux's stdin is not the null device\n");
    return null_in;
}

static int fake_ffmpeg(int argc, char **argv) {
    const char *out = strip_file_url(argv[argc - 1]);
    const char *first_input = NULL;
    unsigned w = 0, h = 0;
    for (int i = 1; i + 1 < argc; i++) {
        if (strcmp(argv[i], "-i") == 0 && !first_input) first_input = argv[i + 1];
        if (strcmp(argv[i], "-video_size") == 0) sscanf(argv[i + 1], "%ux%u", &w, &h);
    }
    char mode[64];
    int encoder = first_input && strcmp(first_input, "-") == 0;
    fake_mode(encoder ? "enc" : "mux", mode, sizeof mode);
    if (strcmp(mode, "fail") == 0) return encoder ? 3 : 1;
    if (strcmp(mode, "dead") == 0) return 0;
    if (strcmp(mode, "crash") == 0) {
#ifdef _WIN32
        TerminateProcess(GetCurrentProcess(), 0xC0000005u);
#endif
        abort();
    }
    unsigned slow_ms = strncmp(mode, "slow:", 5) == 0 ? (unsigned)strtoul(mode + 5, NULL, 10) : 0u;
    if (strcmp(mode, "ok") != 0 && !slow_ms) {
        fprintf(stderr, "fake ffmpeg: no mode for %s in NK_VIDEOREC_FAKE_FFMPEG\n",
                encoder ? "enc" : "mux");
        return 2;
    }
    if (!encoder && !fake_mux_has_no_stdin(argc, argv)) return 6;
    FILE *in = encoder ? stdin : fopen(strip_file_url(first_input), "rb");
    FILE *o = fopen(out, "wb");
    if (!in || !o) return 4;
#ifdef _WIN32
    if (encoder) (void)_setmode(_fileno(stdin), _O_BINARY);
#endif
    size_t frame = encoder && w && h ? (size_t)w * h * 4u : (size_t)1u << 16;
    uint8_t *buf = (uint8_t *)malloc(frame);
    if (!buf) return 4;
    int stall = encoder && slow_ms;
    if (stall && setvbuf(in, NULL, _IONBF, 0) != 0) return 4;
    size_t pipe_bytes = stall ? fake_stdin_pipe_bytes() : 0u;
    uint64_t stalls = 0, held = 0, stalled_us = 0;
    for (;;) {
        size_t got = 0;
        if (stall) {
            int first = getc(in);
            if (first == EOF) break;
            buf[got++] = (uint8_t)first;
            uint64_t t0 = fake_now_us();
            sleep_ms(slow_ms);
            stalled_us += fake_now_us() - t0;
            stalls++;
            if (pipe_bytes && frame - got > pipe_bytes) held++;
        }
        got += fread(buf + got, 1, frame - got, in);
        if (got && fwrite(buf, 1, got, o) != got) return 5;
        if (got < frame) break;
    }
    free(buf);
    if (!encoder) fclose(in);
    const char *report = stall ? getenv("NK_VIDEOREC_FAKE_STALLS") : NULL;
    if (report && *report) {
        FILE *r = fopen(report, "w");
        if (!r) return 5;
        int wrote = fprintf(r, "stalls=%llu held=%llu stalled_us=%llu\n", (unsigned long long)stalls,
                            (unsigned long long)held, (unsigned long long)stalled_us) > 0;
        if (fclose(r) != 0 || !wrote) return 5;
    }
    return fclose(o) == 0 ? 0 : 5;
}

static void set_env(const char *name, const char *value) {
#ifdef _WIN32
    (void)_putenv_s(name, value ? value : "");
#else
    if (value) setenv(name, value, 1);
    else unsetenv(name);
#endif
}

static int self_path(char *out, size_t n) {
#ifdef _WIN32
    DWORD len = GetModuleFileNameA(NULL, out, (DWORD)n);
    return len > 0 && len < n;
#else
    ssize_t len = readlink("/proc/self/exe", out, n - 1u);
    if (len <= 0 || (size_t)len >= n - 1u) return 0; /* unreadable, or perhaps cut short */
    out[len] = '\0';
    return 1;
#endif
}

/* record.json's "status" and "reason" ("" when the file or the key is missing). */
static void read_record(const char *dir, char *status, size_t sn, char *reason, size_t rn) {
    char p[700], text[8192];
    status[0] = reason[0] = '\0';
    path_in(p, sizeof p, dir, "record.json");
    FILE *f = fopen(p, "rb");
    if (!f) return;
    size_t got = fread(text, 1, sizeof text - 1u, f);
    fclose(f);
    text[got] = '\0';
    const char *keys[2] = { "\"status\": \"", "\"reason\": \"" };
    char *outs[2] = { status, reason };
    size_t ns[2] = { sn, rn };
    for (int k = 0; k < 2; k++) {
        const char *at = strstr(text, keys[k]);
        if (!at) continue;
        at += strlen(keys[k]);
        size_t i = 0;
        while (at[i] && at[i] != '"' && i + 1u < ns[k]) { outs[k][i] = at[i]; i++; }
        outs[k][i] = '\0';
    }
}

static int record_says(const char *dir, const char *status, const char *reason_part) {
    char st[32], why[1200];
    read_record(dir, st, sizeof st, why, sizeof why);
    int ok = strcmp(st, status) == 0 && (!reason_part || strstr(why, reason_part) != NULL);
    if (!ok)
        fprintf(stderr, "videorec_selftest: %s/record.json says %s \"%s\"; expected %s \"%s\"\n",
                dir, st, why, status, reason_part ? reason_part : "");
    return ok;
}

/* Ten frames and their audio, then the finish. */
static int record_ten(void) {
    static uint32_t px[W * H];
    int16_t tone[735 * 2];
    for (int i = 0; i < 735; i++) tone[i * 2] = tone[i * 2 + 1] = (int16_t)(i * 7);
    for (uint32_t v = 1; v <= 10; v++) {
        fill(px, 0x00203040u + v);
        sr_videorec_frame(px, W, H, W * 4u, SR_CAP_ORDER_BGRX);
        sr_videorec_vblank(v, vtime(v));
        sr_videorec_audio(0, tone, 735, 0x8000, 0x8000, vtime(v));
    }
    return sr_videorec_finish();
}

/* Recording only on the deterministic clock; a named encoder or FFmpeg that cannot run, or a
 * full disk, refuses the recording with the reason and never falls back to raw frames. */
static void test_refusals(const char *root) {
    char dir[600], p[700];
    snprintf(dir, sizeof dir, "%s/refuse", root);
    set_env("SR_VIDEOREC_DIR", dir);
    set_env("SR_VIDEOREC_CODEC", "raw");
    set_env("SR_VIDEOREC_FFMPEG", NULL);
    set_env("SR_DETERMINISTIC_CLOCK", NULL);
    CHECK(!sr_videorec_test_start_from_env(), "no recording without SR_DETERMINISTIC_CLOCK=1");
    CHECK(record_says(dir, "REFUSED", "SR_DETERMINISTIC_CLOCK=1"),
          "the refusal names the deterministic clock");
    set_env("SR_DETERMINISTIC_CLOCK", "0");
    CHECK(!sr_videorec_test_start_from_env(), "SR_DETERMINISTIC_CLOCK=0 refuses too");
    set_env("SR_DETERMINISTIC_CLOCK", "1");
    CHECK(sr_videorec_test_start_from_env(), "the deterministic clock records");
    CHECK(record_says(dir, "INCOMPLETE", NULL), "a started recording is INCOMPLETE until finished");
    CHECK(record_ten() == 1 && record_says(dir, "PASS", NULL), "and finishes PASS");
    {
        char p[700], text[4096] = { 0 };
        path_in(p, sizeof p, dir, "record.json");
        FILE *f = fopen(p, "rb");
        if (f) { size_t got = fread(text, 1, sizeof text - 1u, f); text[got] = '\0'; fclose(f); }
        CHECK(strstr(text, "\"muxed\": null") != NULL,
              "a raw recording has no mux step, so a PASS never says muxed: false");
    }

    /* SR_VIDEOREC_START is a VBLANK number or nothing: anything else refuses by name, never a
     * start at boot (strtoul's 0) or one that never comes (a wrapped negative). */
    {
        char sdir[600];
        snprintf(sdir, sizeof sdir, "%s/refuse-start", root);
        set_env("SR_VIDEOREC_DIR", sdir);
        static const char *const bad[] = { "abc", "-1", "1e3", " 50", "50 ", "+5", "4294967296" };
        for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
            set_env("SR_VIDEOREC_START", bad[i]);
            CHECK(!sr_videorec_test_start_from_env(), "a bad SR_VIDEOREC_START refuses the recording");
            CHECK(record_says(sdir, "REFUSED", "SR_VIDEOREC_START is not a VBLANK number"),
                  "and the refusal names SR_VIDEOREC_START");
        }
        set_env("SR_VIDEOREC_START", "50");
        CHECK(sr_videorec_test_start_from_env(), "SR_VIDEOREC_START=50 records");
        CHECK(!sr_videorec_wants_frames(), "and wants no picture before VBLANK 50 is near");
        set_env("SR_VIDEOREC_START", "4294967295");
        CHECK(sr_videorec_test_start_from_env(), "the largest VBLANK number is accepted");
        set_env("SR_VIDEOREC_START", "");
        CHECK(sr_videorec_test_start_from_env() && sr_videorec_wants_frames(),
              "an empty SR_VIDEOREC_START records from the first picture");
        sr_videorec_test_reset();
        set_env("SR_VIDEOREC_START", NULL);
        set_env("SR_VIDEOREC_DIR", dir);

        uint32_t sw = 0, sh = 0;
        set_env("SR_VIDEOREC_SIZE", "640x360");
        CHECK(sr_videorec_requested_size(&sw, &sh) && sw == 640 && sh == 360, "SR_VIDEOREC_SIZE=640x360");
        set_env("SR_VIDEOREC_SIZE", "3840X2160");
        CHECK(sr_videorec_requested_size(&sw, &sh) && sw == 3840 && sh == 2160, "an upper-case X");
        static const char *const bad_size[] = { "641x360", "14x16", "16x16384x", "16386x16", "640",
                                                "640x", "x360", "-640x360" };
        for (size_t i = 0; i < sizeof bad_size / sizeof bad_size[0]; i++) {
            set_env("SR_VIDEOREC_SIZE", bad_size[i]);
            sw = sh = 7;
            CHECK(!sr_videorec_requested_size(&sw, &sh) && sw == 7 && sh == 7,
                  "an odd, out-of-range or malformed SR_VIDEOREC_SIZE is not used");
        }
        set_env("SR_VIDEOREC_SIZE", NULL);
        CHECK(!sr_videorec_requested_size(&sw, &sh), "no SR_VIDEOREC_SIZE: the window's size");
    }

    set_env("SR_VIDEOREC_CODEC", "ffv1");
    set_env("SR_VIDEOREC_FFMPEG", "ffmpeg");
    CHECK(!sr_videorec_test_start_from_env(), "a relative SR_VIDEOREC_FFMPEG refuses");
    CHECK(record_says(dir, "REFUSED", "is not an absolute path"), "and says so");
    path_in(p, sizeof p, dir, "video.bgr0");
    CHECK(file_size(p) == (long)(10u * W * H * 4u),
          "no raw frames are written in its place: the earlier raw run's video is left as it was");
#ifdef _WIN32
    set_env("SR_VIDEOREC_FFMPEG", "C:/videorec-no-such-dir/ffmpeg.exe");
#else
    set_env("SR_VIDEOREC_FFMPEG", "/videorec-no-such-dir/ffmpeg");
#endif
    CHECK(!sr_videorec_test_start_from_env(), "a missing SR_VIDEOREC_FFMPEG refuses");
    CHECK(record_says(dir, "REFUSED", "is not an executable file"), "and says so");
    {
        char text[4096] = { 0 };
        path_in(p, sizeof p, dir, "record.json");
        FILE *f = fopen(p, "rb");
        if (f) { size_t got = fread(text, 1, sizeof text - 1u, f); text[got] = '\0'; fclose(f); }
        CHECK(text[0] && strstr(text, "videorec-no-such-dir") == NULL,
              "the refusal names the key, never the user's FFmpeg path");
    }
    set_env("SR_VIDEOREC_FFMPEG", NULL);
    const char *saved = getenv("PATH");
    char *path_copy = saved ? strdup(saved) : NULL;
#ifdef _WIN32
    set_env("PATH", "C:/videorec-no-such-dir");
#else
    set_env("PATH", "/videorec-no-such-dir");
#endif
    CHECK(!sr_videorec_test_start_from_env(), "no FFmpeg on PATH refuses an encoded recording");
    CHECK(record_says(dir, "REFUSED", "is not in any absolute PATH entry"), "and says so");
    set_env("PATH", path_copy);
    free(path_copy);
    set_env("SR_VIDEOREC_CODEC", "h265");
    CHECK(!sr_videorec_test_start_from_env(), "an unknown codec refuses");
    CHECK(record_says(dir, "REFUSED", "is not ffv1, x264rgb, nvenc or raw"), "and says so");
    sr_videorec_test_reset();
    set_env("SR_VIDEOREC_DIR", NULL);
    set_env("SR_VIDEOREC_CODEC", NULL);
    set_env("SR_DETERMINISTIC_CLOCK", NULL);
}

/* Free space: under 4 GiB refuses the start, under 1 GiB during the run stops it as FAIL. */
static void test_disk_space(const char *root) {
    char dir[600];
    snprintf(dir, sizeof dir, "%s/disk", root);
    /* An earlier selftest run's files here would count as free space (a start may remove them),
     * so remove them first: the refusal must see exactly the injected value. */
    static const char *const k_left[] = { "record.json", "record.json.tmp", "recording.mkv",
                                          "video.mkv", "video.bgr0", "audio.wav", "frames.csv",
                                          "logic.srt" };
    for (size_t i = 0; i < sizeof k_left / sizeof k_left[0]; i++) {
        char p[700];
        path_in(p, sizeof p, dir, k_left[i]);
        (void)remove(p);
    }
    /* The environment route reads the free space at its first call, after the injected value. */
    set_env("SR_VIDEOREC_DIR", dir);
    set_env("SR_VIDEOREC_CODEC", "raw");
    set_env("SR_DETERMINISTIC_CLOCK", "1");
    sr_videorec_test_reset();
    sr_videorec_test_set_free_bytes(((uint64_t)4u << 30) - 1u);
    CHECK(!sr_videorec_active(), "under 4 GiB free refuses the recording");
    CHECK(record_says(dir, "REFUSED", "a recording needs at least 4096 MiB"), "and says so");
    set_env("SR_VIDEOREC_DIR", NULL);
    set_env("SR_VIDEOREC_CODEC", NULL);
    set_env("SR_DETERMINISTIC_CLOCK", NULL);

    CHECK(sr_videorec_test_start(dir, "raw"), "a recording starts with space");
    static uint32_t px[W * H];
    int16_t tone[735 * 2];
    for (int i = 0; i < 735; i++) tone[i * 2] = tone[i * 2 + 1] = (int16_t)(i * 5);
    /* The run goes on well past the stop, with sound: the stop must stop audio.wav too. */
    for (uint32_t v = 1; v <= 400; v++) {
        if (v == 70) sr_videorec_test_set_free_bytes(((uint64_t)1u << 30) - 1u);
        fill(px, v);
        sr_videorec_frame(px, W, H, W * 4u, SR_CAP_ORDER_BGRX);
        sr_videorec_vblank(v, vtime(v));
        sr_videorec_audio(0, tone, 735, 0x8000, 0x8000, vtime(v));
    }
    CHECK(sr_videorec_finish() == 0, "the disk filling up fails the recording");
    CHECK(record_says(dir, "FAIL", "under 1 GiB free"), "and says why");
    SrVideoRecStats st;
    sr_videorec_test_stats(&st);
    CHECK(st.frames == 120, "no frame is written after the check that found the disk full");
    char wav[700];
    path_in(wav, sizeof wav, dir, "audio.wav");
    CHECK(file_size(wav) == (long)(44u + 4u * sr_videorec_frame_sample(120)) &&
              st.audio_samples == sr_videorec_frame_sample(120),
          "audio.wav stops where the video stopped and does not grow after the stop");
    CHECK(st.audio_overflow == 0, "sound handed over after the stop is not mixed");
}

/* A folder an earlier run left: its PASS and its recording are gone before this run writes. */
static void test_stale_folder(const char *root) {
    char dir[600], p[700];
    snprintf(dir, sizeof dir, "%s/stale", root);
    make_dir(dir);
    path_in(p, sizeof p, dir, "record.json");
    FILE *f = fopen(p, "w");
    if (f) { fputs("{\"status\": \"PASS\"}\n", f); fclose(f); }
    path_in(p, sizeof p, dir, "recording.mkv");
    f = fopen(p, "wb");
    if (f) { fputs("old", f); fclose(f); }
    /* A refused start records nothing and deletes nothing: only record.json changes. */
    set_env("SR_VIDEOREC_DIR", dir);
    set_env("SR_VIDEOREC_CODEC", "raw");
    set_env("SR_DETERMINISTIC_CLOCK", NULL);
    CHECK(!sr_videorec_test_start_from_env(), "a start without the deterministic clock is refused");
    CHECK(file_size(p) == 3, "a refused start keeps the earlier run's recording.mkv");
    CHECK(record_says(dir, "REFUSED", "SR_DETERMINISTIC_CLOCK=1"), "and replaces its PASS with REFUSED");
    set_env("SR_DETERMINISTIC_CLOCK", "1");
    set_env("SR_VIDEOREC_CODEC", "h265");
    CHECK(!sr_videorec_test_start_from_env(), "a start with an unknown codec is refused");
    CHECK(file_size(p) == 3, "a codec refusal keeps the earlier run's recording.mkv too");

    /* A clear that fails part-way (audio.wav cannot be moved aside, as when it is open in another
     * program) puts back what it moved: the start is refused with every earlier file in place. */
    char wav[700], aside[760];
    path_in(wav, sizeof wav, dir, "audio.wav");
    f = fopen(wav, "wb");
    if (f) { fputs("wave", f); fclose(f); }
    set_env("SR_VIDEOREC_CODEC", "raw");
    sr_videorec_test_reset();
    sr_videorec_test_fail_clear_at("audio.wav");
    CHECK(!sr_videorec_active(), "a start whose clear fails is refused");
    CHECK(file_size(p) == 3 && file_size(wav) == 4,
          "and recording.mkv and audio.wav are both still there, unchanged");
    snprintf(aside, sizeof aside, "%s.videorec-old", p);
    CHECK(file_size(aside) < 0, "nothing is left moved aside");
    CHECK(record_says(dir, "REFUSED", "none was removed"), "record.json says the clear was refused");
    sr_videorec_test_fail_clear_at(NULL);

    /* The same without injection: a folder where an output file belongs (video.bgr0) cannot be
     * cleared, and the earlier recording.mkv, moved aside before it, is put back. */
    char dir2[600], p2[700], blocker[700];
    snprintf(dir2, sizeof dir2, "%s/stale-blocked", root);
    make_dir(dir2);
    path_in(p2, sizeof p2, dir2, "recording.mkv");
    f = fopen(p2, "wb");
    if (f) { fputs("old", f); fclose(f); }
    path_in(blocker, sizeof blocker, dir2, "video.bgr0");
    make_dir(blocker);
    char inner[760];
    snprintf(inner, sizeof inner, "%s/keep", blocker);
    f = fopen(inner, "wb");
    if (f) { fputs("x", f); fclose(f); }
    set_env("SR_VIDEOREC_DIR", dir2);
    CHECK(!sr_videorec_test_start_from_env(), "a folder named video.bgr0 refuses the start");
    CHECK(file_size(p2) == 3, "and the earlier recording.mkv is put back");
    CHECK(record_says(dir2, "REFUSED", "cannot be removed"), "and record.json says why");
    CHECK(record_says(dir2, "REFUSED", "video.bgr0"), "naming the file it could not clear");
    CHECK(file_size(inner) == 1, "and the folder in the way keeps what it holds");

    /* The earlier run's files count as free space, since the clear frees them: 3 bytes short of
     * 4 GiB free with a 3-byte earlier recording starts, and removes it. Only that recording is
     * left in the folder, so the start succeeds only if it is the file credited, and one byte
     * further short is refused. */
    set_env("SR_VIDEOREC_DIR", dir);
    static const char *const others[] = { "record.json", "record.json.tmp", "video.mkv",
                                          "video.bgr0", "audio.wav", "frames.csv", "logic.srt" };
    int only_mkv = file_size(p) == 3;
    for (size_t i = 0; i < sizeof others / sizeof others[0]; i++) {
        char other[700];
        path_in(other, sizeof other, dir, others[i]);
        (void)remove(other); /* this run's, or one an earlier selftest run left */
        only_mkv &= file_size(other) < 0;
    }
    CHECK(only_mkv, "only the 3-byte earlier recording.mkv is left before the free-space checks");
    char rec[700];
    path_in(rec, sizeof rec, dir, "record.json");
    sr_videorec_test_reset();
    sr_videorec_test_set_free_bytes(((uint64_t)4u << 30) - 4u);
    CHECK(!sr_videorec_active(), "4 bytes short of 4 GiB with 3 bytes to free is refused");
    CHECK(record_says(dir, "REFUSED", "a recording needs at least"), "for want of free space");
    CHECK(file_size(p) == 3, "and the refusal keeps the earlier recording.mkv");
    (void)remove(rec);
    sr_videorec_test_reset();
    sr_videorec_test_set_free_bytes(((uint64_t)4u << 30) - 3u);
    CHECK(sr_videorec_active(), "the earlier run's files count as free space at the start");
    CHECK(file_size(p) < 0, "and the start removed the earlier recording.mkv");
    sr_videorec_test_reset();
    f = fopen(p, "wb");
    if (f) { fputs("old", f); fclose(f); }
    sr_videorec_test_reset();
    set_env("SR_VIDEOREC_DIR", NULL);
    set_env("SR_VIDEOREC_CODEC", NULL);
    set_env("SR_DETERMINISTIC_CLOCK", NULL);
    CHECK(sr_videorec_test_start(dir, "raw"), "a recording starts in a used folder");
    CHECK(file_size(p) < 0, "the earlier run's recording.mkv is removed");
    CHECK(record_says(dir, "INCOMPLETE", "ended before the recording was finished"),
          "record.json says INCOMPLETE until the finish");
    sr_videorec_test_reset();
    CHECK(record_says(dir, "INCOMPLETE", NULL), "a run that never finishes stays INCOMPLETE");
}

/* An output name another program takes after the clear is never truncated or reused: each of the
 * recording's own files is created as a new file, and a name already taken fails by its name. */
static void test_name_taken(const char *root) {
    char dir[600], wav[700];
    snprintf(dir, sizeof dir, "%s/name-taken", root);
    make_dir(dir);
    path_in(wav, sizeof wav, dir, "audio.wav");
    (void)remove(wav);
    set_env("SR_VIDEOREC_DIR", dir);
    set_env("SR_VIDEOREC_CODEC", "raw");
    set_env("SR_DETERMINISTIC_CLOCK", "1");
    sr_videorec_test_reset();
    sr_videorec_test_plant_after_clear("audio.wav");
    CHECK(!sr_videorec_active(), "an audio.wav created after the clear refuses the start");
    CHECK(file_size(wav) == 7, "and the file another program created keeps its bytes");
    CHECK(record_says(dir, "REFUSED", "audio.wav cannot be created as a new file"),
          "and record.json names audio.wav");
    sr_videorec_test_reset();
    set_env("SR_VIDEOREC_DIR", NULL);
    set_env("SR_VIDEOREC_CODEC", NULL);
    set_env("SR_DETERMINISTIC_CLOCK", NULL);
    (void)remove(wav);

    /* The raw video is created at the first picture: a video.bgr0 that appears between the start
     * and then fails the recording, and is left as it was. */
    char raw[700];
    snprintf(dir, sizeof dir, "%s/name-taken-raw", root);
    path_in(raw, sizeof raw, dir, "video.bgr0");
    CHECK(sr_videorec_test_start(dir, "raw"), "a raw recording starts");
    FILE *f = fopen(raw, "wb");
    if (f) { fputs("planted", f); fclose(f); }
    static uint32_t px[W * H];
    fill(px, 0x00405060u);
    sr_videorec_frame(px, W, H, W * 4u, SR_CAP_ORDER_BGRX);
    sr_videorec_vblank(1, vtime(1));
    sr_videorec_vblank(2, vtime(2));
    CHECK(sr_videorec_finish() == 0, "a video.bgr0 that appeared after the start fails the recording");
    CHECK(file_size(raw) == 7, "and keeps the bytes another program wrote");
    CHECK(record_says(dir, "FAIL", "video.bgr0"), "and record.json names video.bgr0");
    sr_videorec_test_reset();
    (void)remove(raw);
}

/* Encoder and mux failures through a fake FFmpeg: every one is FAIL, never PASS. */
static void test_encoder_failures(const char *root, const char *self) {
    static const struct {
        const char *name, *spec, *reason;
        int pass;
    } cases[] = {
        { "enc-fail", "enc=fail;mux=ok", "encoder", 0 },
        { "enc-dead", "enc=dead;mux=ok", NULL, 0 },
        { "mux-fail", "enc=ok;mux=fail", "muxing audio and video failed", 0 },
        { "mux-crash", "enc=ok;mux=crash", "muxing audio and video failed", 0 },
        { "both-ok", "enc=ok;mux=ok", NULL, 1 },
    };
    set_env("SR_VIDEOREC_FFMPEG", self);
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char dir[600], p[700];
        snprintf(dir, sizeof dir, "%s/%s", root, cases[i].name);
        set_env("NK_VIDEOREC_FAKE_FFMPEG", cases[i].spec);
        CHECK(sr_videorec_test_start(dir, "ffv1"), cases[i].name);
        int ok = record_ten();
        CHECK(ok == cases[i].pass, cases[i].name);
        CHECK(record_says(dir, cases[i].pass ? "PASS" : "FAIL", cases[i].reason), cases[i].name);
        path_in(p, sizeof p, dir, "record.json");
        FILE *f = fopen(p, "rb");
        char text[4096] = { 0 };
        if (f) { size_t got = fread(text, 1, sizeof text - 1u, f); text[got] = '\0'; fclose(f); }
        int muxed = strstr(text, "\"muxed\": true") != NULL;
        CHECK(muxed == cases[i].pass, "PASS exactly when the recording was muxed");
        if (cases[i].pass) {
            path_in(p, sizeof p, dir, "recording.mkv");
            CHECK(file_size(p) == (long)(10u * W * H * 4u), "the fake mux holds every frame");
        }
    }
    set_env("SR_VIDEOREC_FFMPEG", NULL);
    set_env("NK_VIDEOREC_FAKE_FFMPEG", NULL);
}

/* The stalled encoder display_smoke/generate.py records through (#3481): one stall inside every
 * frame, each at least as long as asked. With frames larger than a Linux pipe each stall held the
 * recorder in that frame's write, so encoder_write_ms covers the stalls' time on any host load. */
static void test_stalled_encoder(const char *root, const char *self) {
    enum { SW = 320, SH = 240, FRAMES = 6, STALL_MS = 5 };
    static uint32_t px[SW * SH];
    int16_t tone[735 * 2] = { 0 };
    char dir[600], report[700], text[4096];
    snprintf(dir, sizeof dir, "%s/enc-slow", root);
    snprintf(report, sizeof report, "%s/enc-slow-stalls.txt", root);
    (void)remove(report);
    set_env("SR_VIDEOREC_FFMPEG", self);
    set_env("NK_VIDEOREC_FAKE_FFMPEG", "enc=slow:5;mux=ok");
    set_env("NK_VIDEOREC_FAKE_STALLS", report);
    CHECK(sr_videorec_test_start(dir, "ffv1"), "a recording through a stalled encoder starts");
    for (uint32_t v = 1; v <= FRAMES; v++) {
        for (uint32_t i = 0; i < SW * SH; i++) px[i] = 0x00203040u + v;
        sr_videorec_frame(px, SW, SH, SW * 4u, SR_CAP_ORDER_BGRX);
        sr_videorec_vblank(v, vtime(v));
        sr_videorec_audio(0, tone, 735, 0x8000, 0x8000, vtime(v));
    }
    CHECK(sr_videorec_finish() == 1, "and finishes PASS");
    CHECK(record_says(dir, "PASS", NULL), "record.json says PASS");
    unsigned long long stalls = 0, held = 0, stalled_us = 0, write_ms = 0;
    FILE *f = fopen(report, "r");
    int fields = f ? fscanf(f, "stalls=%llu held=%llu stalled_us=%llu", &stalls, &held, &stalled_us) : 0;
    if (f) fclose(f);
    CHECK(fields == 3, "the stalled encoder reports its stalls");
    CHECK(stalls == FRAMES, "one stall inside every frame");
    CHECK(stalled_us >= (unsigned long long)FRAMES * STALL_MS * 1000u, "each lasting the stall asked for");
    read_record_text(dir, text, sizeof text);
    const char *w = strstr(text, "\"encoder_write_ms\": ");
    CHECK(w && sscanf(w, "\"encoder_write_ms\": %llu", &write_ms) == 1, "record.json gives encoder_write_ms");
#ifdef __linux__
    CHECK(held == FRAMES, "each stall held the recorder in a frame write larger than the pipe");
    CHECK(write_ms >= stalled_us / 1000u, "so the recorder's writes took at least the stalls' time");
#else
    CHECK(held == 0 || held == FRAMES, "a stall holds the recorder in every frame or in none");
    if (held) CHECK(write_ms >= stalled_us / 1000u, "a held recorder's writes took at least the stalls' time");
#endif
    set_env("SR_VIDEOREC_FFMPEG", NULL);
    set_env("NK_VIDEOREC_FAKE_FFMPEG", NULL);
    set_env("NK_VIDEOREC_FAKE_STALLS", NULL);
    (void)remove(report);
}

/* A directory is not an encoder. SR_VIDEOREC_FFMPEG naming one refuses the recording with the
 * earlier run's output left in place, and the PATH search walks past an entry whose "ffmpeg" is
 * a directory instead of stopping there. The folders sit beside the selftest binary, so their
 * paths are absolute as the recorder requires. */
static void test_ffmpeg_directory(const char *root, const char *self) {
    char base[1024], fake[1100], exe_dir[1200], dir[600], p[700];
    snprintf(base, sizeof base, "%s", self);
    char *cut = strrchr(base, '/');
    char *bs = strrchr(base, '\\');
    if (bs && (!cut || bs > cut)) cut = bs;
    CHECK(cut != NULL, "the selftest path has a folder");
    if (!cut) return;
    cut[0] = 0;
    snprintf(fake, sizeof fake, "%s/videorec-ffmpeg-dir", base);
    make_dir(fake);
#ifdef _WIN32
    snprintf(exe_dir, sizeof exe_dir, "%s/ffmpeg.exe", fake);
#else
    snprintf(exe_dir, sizeof exe_dir, "%s/ffmpeg", fake);
#endif
    make_dir(exe_dir);
    snprintf(dir, sizeof dir, "%s/ffmpeg-dir", root);
    set_env("SR_VIDEOREC_DIR", dir);
    set_env("SR_VIDEOREC_CODEC", "raw");
    set_env("SR_VIDEOREC_FFMPEG", NULL);
    set_env("SR_DETERMINISTIC_CLOCK", "1");
    CHECK(sr_videorec_test_start_from_env() && record_ten() == 1 && record_says(dir, "PASS", NULL),
          "the earlier raw recording finishes PASS");
    set_env("SR_VIDEOREC_CODEC", "ffv1");
    set_env("SR_VIDEOREC_FFMPEG", exe_dir);
    CHECK(!sr_videorec_test_start_from_env(), "an SR_VIDEOREC_FFMPEG that names a directory refuses");
    CHECK(record_says(dir, "REFUSED", "is not an executable file"), "and says so");
    path_in(p, sizeof p, dir, "video.bgr0");
    CHECK(file_size(p) == (long)(10u * W * H * 4u),
          "the refusal leaves the earlier run's video as it was");
    sr_videorec_test_reset();
    set_env("SR_VIDEOREC_FFMPEG", NULL);
    const char *saved = getenv("PATH");
    char *path_copy = saved ? strdup(saved) : NULL;
    set_env("PATH", fake);
    CHECK(!sr_videorec_test_start_from_env(),
          "a PATH entry whose ffmpeg is a directory does not count as FFmpeg on PATH");
    CHECK(record_says(dir, "REFUSED", "is not in any absolute PATH entry"), "and says so");
    sr_videorec_test_reset();
    set_env("PATH", path_copy);
    free(path_copy);
    set_env("SR_VIDEOREC_DIR", NULL);
    set_env("SR_VIDEOREC_CODEC", NULL);
    set_env("SR_DETERMINISTIC_CLOCK", NULL);
}

#ifdef _WIN32
/* A recording folder whose name is not ASCII: SR_VIDEOREC_DIR arrives in the ANSI code page and
 * the recorder's own file calls use it so, so FFmpeg's command line must carry the same folder.
 * Widened as UTF-8, a byte such as 0xE9 (e-acute in code page 1252) became U+FFFD and FFmpeg was
 * told to write somewhere else. The fake FFmpeg opens exactly the paths it is given. */
static void test_ansi_folder(const char *root, const char *self) {
    char name[64], dir[700], p[800];
    BOOL lossy = FALSE;
    const UINT acp = GetACP();
    static const wchar_t wide[] = { L'v', L'i', L'd', 0x00E9, L'o', L's', 0 };
    const int n = acp == CP_UTF8
                      ? WideCharToMultiByte(CP_UTF8, 0, wide, -1, name, (int)sizeof name, NULL, NULL)
                      : WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, wide, -1, name,
                                            (int)sizeof name, NULL, &lossy);
    if (n <= 0 || lossy) {
        printf("videorec_selftest: non-ASCII folder: SKIP (code page %u has no e-acute)\n", (unsigned)acp);
        return;
    }
    snprintf(dir, sizeof dir, "%s/%s", root, name);
    set_env("SR_VIDEOREC_FFMPEG", self);
    set_env("NK_VIDEOREC_FAKE_FFMPEG", "enc=ok;mux=ok");
    CHECK(sr_videorec_test_start(dir, "ffv1"), "a non-ASCII recording folder starts");
    CHECK(record_ten() == 1 && record_says(dir, "PASS", NULL),
          "FFmpeg is given the same non-ASCII folder the recorder writes, and the recording passes");
    path_in(p, sizeof p, dir, "recording.mkv");
    CHECK(file_size(p) == (long)(10u * W * H * 4u), "the mux in the non-ASCII folder holds every frame");
    set_env("SR_VIDEOREC_FFMPEG", NULL);
    set_env("NK_VIDEOREC_FAKE_FFMPEG", NULL);
}
#endif

/* Audio that runs more than the ring ahead, and samples that never reach audio.wav, FAIL. */
static void test_audio_failures(const char *root) {
    char dir[600];
    snprintf(dir, sizeof dir, "%s/audio-overflow", root);
    CHECK(sr_videorec_test_start(dir, "raw"), "overflow recording starts");
    static uint32_t px[W * H];
    static int16_t block[4096 * 2];
    fill(px, 1);
    sr_videorec_frame(px, W, H, W * 4u, SR_CAP_ORDER_BGRX);
    sr_videorec_vblank(1, vtime(1));
    for (int i = 0; i < 300; i++) sr_videorec_audio(0, block, 4096, 0x8000, 0x8000, vtime(1));
    sr_videorec_vblank(2, vtime(2));
    CHECK(sr_videorec_finish() == 0, "audio far ahead of the picture fails");
    CHECK(record_says(dir, "FAIL", "audio ran more than 23 s ahead"), "and says why");

    snprintf(dir, sizeof dir, "%s/audio-lost", root);
    CHECK(sr_videorec_test_start(dir, "raw"), "lost-audio recording starts");
    sr_videorec_test_fail_audio_writes(1);
    CHECK(record_ten() == 0, "audio that never reached audio.wav fails");
    CHECK(record_says(dir, "FAIL", "audio.wav is shorter than the video"), "and says why");
}

/* A fatal stop ends the process with _Exit, which runs no atexit handler: hle.c's unregistered
 * NID, the watchdog, the frame-dump exit and the other stops in src/rt/hle*.c. Each calls
 * sr_videorec_finish_status first, with its exit code (tools/test_dispatch_fatal_policy.py requires
 * that of every such stop). A child records five VBLANKs and stops with _Exit(7): with the finish,
 * record.json is PASS, names the stop and records exit status 7; without it, the recording stays
 * INCOMPLETE, never PASS. */
#define FATAL_STOP_WHY "a fatal stop ended the run"
#define CLEAN_END_WHY "the run returned to the driver"

/* mode: "finish" or "skip" stop with _Exit(7); "clean" names its end and status 0 and exits 0;
 * "exit1" leaves through exit(1), which only the atexit fallback sees. That child starts from the
 * environment as the runtime does, so the fallback it reaches is the one the recorder arms itself,
 * not one the test registers. */
static int exit_child(const char *dir, const char *mode) {
    if (strcmp(mode, "exit1") == 0) {
        set_env("SR_VIDEOREC_DIR", dir);
        set_env("SR_VIDEOREC_CODEC", "raw");
        set_env("SR_VIDEOREC_START", NULL);
        set_env("SR_DETERMINISTIC_CLOCK", "1");
        if (!sr_videorec_test_start_from_env()) return 3;
    } else if (!sr_videorec_test_start(dir, "raw")) {
        return 3;
    }
    static uint32_t px[W * H];
    int16_t tone[735 * 2];
    for (int i = 0; i < 735; i++) tone[i * 2] = tone[i * 2 + 1] = (int16_t)(i * 5);
    for (uint32_t v = 1; v <= 5; v++) {
        fill(px, 0x00102030u + v);
        sr_videorec_frame(px, W, H, W * 4u, SR_CAP_ORDER_BGRX);
        sr_videorec_vblank(v, vtime(v));
        sr_videorec_audio(0, tone, 735, 0x8000, 0x8000, vtime(v));
    }
    fflush(stdout);
    fflush(stderr);
    if (strcmp(mode, "exit1") == 0) exit(1);
    if (strcmp(mode, "clean") == 0) {
        (void)sr_videorec_finish_status(CLEAN_END_WHY, 0);
        exit(0);
    }
    if (strcmp(mode, "finish") == 0) (void)sr_videorec_finish_status(FATAL_STOP_WHY, 7);
    fflush(stdout);
    fflush(stderr);
    _Exit(7);
}

#ifdef _WIN32
/* One argument quoted for the C runtime's command-line parser (the rules videorec.c's
 * vr_append_arg follows): _spawn* joins its arguments with spaces and quotes nothing, so a path
 * with a space would reach the child as two arguments. 0 when it does not fit. */
static int quote_arg(char *out, size_t cap, const char *arg) {
    size_t n = 0;
    if (cap < 3) return 0;
    out[n++] = '"';
    for (const char *a = arg;; a++) {
        size_t slashes = 0;
        while (*a == '\\') { slashes++; a++; }
        size_t need = !*a ? slashes * 2 : (*a == '"' ? slashes * 2 + 2 : slashes + 1);
        if (n + need + 2 > cap) return 0;
        if (!*a) {
            for (size_t i = 0; i < slashes * 2; i++) out[n++] = '\\';
            break;
        }
        if (*a == '"') {
            for (size_t i = 0; i < slashes * 2 + 1; i++) out[n++] = '\\';
            out[n++] = '"';
        } else {
            for (size_t i = 0; i < slashes; i++) out[n++] = '\\';
            out[n++] = *a;
        }
    }
    out[n++] = '"';
    out[n] = '\0';
    return 1;
}
#endif

/* The child's exit code, or -1 when it did not exit normally or could not be started. */
static int run_exit_child(const char *self, const char *dir, const char *mode) {
    fflush(stdout);
    fflush(stderr);
#ifdef _WIN32
    static char q[4][2200];
    const char *const args[4] = { self, "--exit-child", dir, mode };
    for (int i = 0; i < 4; i++)
        if (!quote_arg(q[i], sizeof q[i], args[i])) return -1;
    const char *const argv[] = { q[0], q[1], q[2], q[3], NULL };
    return (int)_spawnv(_P_WAIT, self, argv);
#else
    (void)self;
    pid_t pid = fork();
    if (pid == 0) _exit(exit_child(dir, mode));
    int status = 0;
    return pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
}

static void test_fatal_stop(const char *root, const char *self) {
    char dir[600], p[700], text[8192] = { 0 };
    sr_videorec_test_reset();
    snprintf(dir, sizeof dir, "%s/fatal-finish", root);
    CHECK(run_exit_child(self, dir, "finish") == 7, "the finishing child stops with _Exit(7)");
    CHECK(record_says(dir, "PASS", NULL), "a stop that finishes first leaves PASS");
    path_in(p, sizeof p, dir, "record.json");
    FILE *f = fopen(p, "rb");
    if (f) { size_t got = fread(text, 1, sizeof text - 1u, f); text[got] = '\0'; fclose(f); }
    CHECK(strstr(text, "\"run_end\": \"" FATAL_STOP_WHY "\"") != NULL, "and names the stop");
    CHECK(strstr(text, "\"frames\": 5") != NULL, "with the five frames recorded before it");
    CHECK(strstr(text, "\"exit_status\": 7") != NULL, "with the status it exits with, 7");
    snprintf(dir, sizeof dir, "%s/fatal-skip", root);
    CHECK(run_exit_child(self, dir, "skip") == 7, "the other child stops with _Exit(7)");
    CHECK(record_says(dir, "INCOMPLETE", NULL), "a stop that skips the finish never leaves PASS");

    /* A clean end names itself and its status; an exit(1) that names nothing reaches only the
     * atexit fallback, which never reads as that clean end. */
    snprintf(dir, sizeof dir, "%s/exit-clean", root);
    CHECK(run_exit_child(self, dir, "clean") == 0, "the clean child exits 0");
    CHECK(record_says(dir, "PASS", NULL), "a clean end leaves PASS");
    path_in(p, sizeof p, dir, "record.json");
    text[0] = '\0';
    f = fopen(p, "rb");
    if (f) { size_t got = fread(text, 1, sizeof text - 1u, f); text[got] = '\0'; fclose(f); }
    CHECK(strstr(text, "\"run_end\": \"" CLEAN_END_WHY "\"") != NULL, "and names its end");
    CHECK(strstr(text, "\"exit_status\": 0") != NULL, "with exit status 0");
    snprintf(dir, sizeof dir, "%s/exit-one", root);
    CHECK(run_exit_child(self, dir, "exit1") == 1, "the failing child exits 1");
    path_in(p, sizeof p, dir, "record.json");
    text[0] = '\0';
    f = fopen(p, "rb");
    if (f) { size_t got = fread(text, 1, sizeof text - 1u, f); text[got] = '\0'; fclose(f); }
    CHECK(strstr(text, "\"exit_status\": null") != NULL, "exit(1) records no exit status");
    CHECK(strstr(text, "names no end") != NULL && strstr(text, CLEAN_END_WHY) == NULL,
          "and its run_end says no route named the end, never the clean end");
}

/* record.json's text, or "" when it cannot be read. */
static void read_record_text(const char *dir, char *text, size_t cap) {
    char p[700];
    path_in(p, sizeof p, dir, "record.json");
    text[0] = '\0';
    FILE *f = fopen(p, "rb");
    if (f) { size_t got = fread(text, 1, cap - 1u, f); text[got] = '\0'; fclose(f); }
}

/* #2138: record.json names the filter that made the written frames' pictures. A repeat counts
 * under the picture it repeats; frames made two ways read "mixed"; the CPU presenters' frames at
 * their own size are "none"; an unknown filter fails the recording. */
static void test_filters(const char *root) {
    char dir[600], text[8192];
    static uint32_t px[W * H];
    fill(px, 0x00102030u);

    snprintf(dir, sizeof dir, "%s/filter-mixed", root);
    CHECK(sr_videorec_test_start(dir, "raw"), "the filter recording starts");
    sr_videorec_frame_filtered(px, W, H, W * 4u, SR_CAP_ORDER_BGRX, SR_VIDEOREC_FILTER_FSR1);
    sr_videorec_vblank(100, vtime(100));
    sr_videorec_vblank(101, vtime(101)); /* a repeat of the fsr1 picture */
    sr_videorec_frame_filtered(px, W, H, W * 4u, SR_CAP_ORDER_BGRX, SR_VIDEOREC_FILTER_SHARP);
    sr_videorec_vblank(102, vtime(102));
    SrVideoRecStats st;
    sr_videorec_test_stats(&st);
    CHECK(st.frames == 3 && st.filter_frames[SR_VIDEOREC_FILTER_FSR1] == 2 &&
          st.filter_frames[SR_VIDEOREC_FILTER_SHARP] == 1, "frames count under their picture's filter");
    CHECK(sr_videorec_finish() == 1, "a recording made two ways reports PASS");
    read_record_text(dir, text, sizeof text);
    CHECK(strstr(text, "\"filter\": \"mixed\"") != NULL, "frames made two ways read mixed");
    CHECK(strstr(text, "\"filter_frames\": {\"none\": 0, \"nearest\": 0, \"sharp\": 1, "
                       "\"linear\": 0, \"fsr1\": 2, \"anime4k\": 0}") != NULL, "and record.json counts each");

    snprintf(dir, sizeof dir, "%s/filter-fsr1", root);
    CHECK(sr_videorec_test_start(dir, "raw"), "the fsr1 recording starts");
    sr_videorec_frame_filtered(px, W, H, W * 4u, SR_CAP_ORDER_BGRX, SR_VIDEOREC_FILTER_FSR1);
    for (uint32_t v = 10; v < 14; v++) sr_videorec_vblank(v, vtime(v));
    CHECK(sr_videorec_finish() == 1, "an fsr1 recording reports PASS");
    read_record_text(dir, text, sizeof text);
    CHECK(strstr(text, "\"filter\": \"fsr1\"") != NULL &&
          strstr(text, "\"fsr1\": 4, \"anime4k\": 0}") != NULL, "a recording made through FSR 1 says so");

    snprintf(dir, sizeof dir, "%s/filter-anime4k", root);
    CHECK(sr_videorec_test_start(dir, "raw"), "the anime4k recording starts");
    sr_videorec_frame_filtered(px, W, H, W * 4u, SR_CAP_ORDER_BGRX, SR_VIDEOREC_FILTER_ANIME4K);
    for (uint32_t v = 40; v < 43; v++) sr_videorec_vblank(v, vtime(v));
    CHECK(sr_videorec_finish() == 1, "an anime4k recording reports PASS");
    read_record_text(dir, text, sizeof text);
    CHECK(strstr(text, "\"filter\": \"anime4k\"") != NULL &&
          strstr(text, "\"fsr1\": 0, \"anime4k\": 3}") != NULL,
          "a recording made through the movie upscaler says so");

    snprintf(dir, sizeof dir, "%s/filter-none", root);
    CHECK(sr_videorec_test_start(dir, "raw"), "the unscaled recording starts");
    sr_videorec_frame(px, W, H, W * 4u, SR_CAP_ORDER_BGRX);
    sr_videorec_vblank(20, vtime(20));
    CHECK(sr_videorec_finish() == 1, "an unscaled recording reports PASS");
    read_record_text(dir, text, sizeof text);
    CHECK(strstr(text, "\"filter\": \"none\"") != NULL, "a picture at its own size is none");

    snprintf(dir, sizeof dir, "%s/filter-bad", root);
    CHECK(sr_videorec_test_start(dir, "raw"), "the bad-filter recording starts");
    sr_videorec_frame_filtered(px, W, H, W * 4u, SR_CAP_ORDER_BGRX, SR_VIDEOREC_FILTER_COUNT);
    sr_videorec_frame_filtered(px, W, H, W * 4u, SR_CAP_ORDER_BGRX, -1);
    sr_videorec_vblank(30, vtime(30)); /* a picture taken under any name would be written here */
    CHECK(sr_videorec_finish() == 0, "an unknown filter fails the recording");
    CHECK(record_says(dir, "FAIL", "unknown filter"), "and record.json says why");
    CHECK(sr_videorec_filter_name(SR_VIDEOREC_FILTER_COUNT) == NULL &&
          strcmp(sr_videorec_filter_name(SR_VIDEOREC_FILTER_NEAREST), "nearest") == 0 &&
          strcmp(sr_videorec_filter_name(SR_VIDEOREC_FILTER_LINEAR), "linear") == 0,
          "filter names");
    sr_videorec_test_reset();
}

/* audio.wav past the 4 GiB a WAV header can describe fails the recording by name instead of
 * passing with a clamped header; exactly at the limit it still passes. */
static void test_wav_limit(const char *root) {
    char dir[600];
    const uint64_t limit = 0xFFFFFFD3u / 4u; /* the most samples the 32-bit sizes hold */
    snprintf(dir, sizeof dir, "%s/wav-limit", root);
    CHECK(sr_videorec_test_start(dir, "raw"), "the WAV limit recording starts");
    sr_videorec_test_wav_extra_samples(limit - sr_videorec_frame_sample(10));
    CHECK(record_ten() == 1 && record_says(dir, "PASS", NULL), "audio exactly at the WAV limit passes");
    snprintf(dir, sizeof dir, "%s/wav-over", root);
    CHECK(sr_videorec_test_start(dir, "raw"), "the over-limit recording starts");
    sr_videorec_test_wav_extra_samples(limit - sr_videorec_frame_sample(10) + 1u);
    CHECK(record_ten() == 0, "audio past the WAV limit fails the recording");
    CHECK(record_says(dir, "FAIL", "more than the 4 GiB a WAV header can describe"), "and says why");
    sr_videorec_test_reset();
}

/* A frame store that cannot be allocated in full fails the recording by that name and keeps no
 * partial store: no later present is counted as a picture of another size. */
static void test_frame_store_failure(const char *root) {
    static uint32_t px[W * H];
    for (int nth = 1; nth <= 3; nth++) {
        char dir[600];
        snprintf(dir, sizeof dir, "%s/store-fail-%d", root, nth);
        CHECK(sr_videorec_test_start(dir, "raw"), "the frame store recording starts");
        sr_videorec_test_fail_store_alloc(nth);
        for (uint32_t v = 1; v <= 4; v++) {
            fill(px, v);
            sr_videorec_frame(px, W, H, W * 4u, SR_CAP_ORDER_BGRX);
            sr_videorec_vblank(v, vtime(v));
        }
        SrVideoRecStats st;
        sr_videorec_test_stats(&st);
        CHECK(sr_videorec_finish() == 0, "a frame store that cannot be allocated fails the recording");
        CHECK(record_says(dir, "FAIL", "out of memory for the frame store"), "and says why");
        CHECK(st.refused_frames == 0 && st.width == 0 && st.frames == 0,
              "no later present is refused as a picture of another size");
    }
    sr_videorec_test_reset();
}

#ifdef _WIN32
/* FFmpeg inherits only its own handles: a file the runtime opened before the encoder started and
 * closed while it runs can be deleted, since no copy of its handle stays open in FFmpeg. */
static void test_handle_inheritance(const char *root, const char *self) {
    char dir[600], probe[700];
    snprintf(dir, sizeof dir, "%s/inherit", root);
    snprintf(probe, sizeof probe, "%s/inherit-probe.txt", root);
    (void)remove(probe);
    set_env("SR_VIDEOREC_FFMPEG", self);
    set_env("NK_VIDEOREC_FAKE_FFMPEG", "enc=ok;mux=ok");
    CHECK(sr_videorec_test_start(dir, "ffv1"), "the handle inheritance recording starts");
    FILE *f = fopen(probe, "wb"); /* a CRT handle, inheritable by default */
    CHECK(f != NULL, "the probe file opens");
    static uint32_t px[W * H];
    fill(px, 0x00102030u);
    sr_videorec_frame(px, W, H, W * 4u, SR_CAP_ORDER_BGRX);
    sr_videorec_vblank(1, vtime(1)); /* the encoder starts here, while the probe is open */
    if (f) fclose(f);
    CHECK(remove(probe) == 0, "a file the runtime closed is not held open by the encoder");
    sr_videorec_vblank(2, vtime(2));
    CHECK(sr_videorec_finish() == 1 && record_says(dir, "PASS", NULL),
          "the encoder and the mux still get their stdin, stdout and stderr");
    (void)remove(probe);
    set_env("SR_VIDEOREC_FFMPEG", NULL);
    set_env("NK_VIDEOREC_FAKE_FFMPEG", NULL);
}
#endif

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "-hide_banner") == 0) return fake_ffmpeg(argc, argv);
    if (argc > 1 && strcmp(argv[1], "--exit-child") == 0) {
        /* A child whose arguments arrived split or short stops by name, never runs the suite. */
        if (argc != 4) {
            fprintf(stderr, "videorec_selftest: --exit-child takes a folder and a mode, got %d "
                            "argument(s)\n", argc - 2);
            return 2;
        }
        return exit_child(argv[2], argv[3]);
    }
    const char *root = argc > 1 ? argv[1] : SR_SELFTEST_BUILD_ROOT "/videorec_selftest";
    make_dir(root);
    test_timeline(root);
    test_replaced_sound(root);
    test_order_and_pass(root);
    test_start(root);
    test_stride(root);
    test_ffmpeg(root);
    test_refusals(root);
    test_disk_space(root);
    test_stale_folder(root);
    test_name_taken(root);
    test_audio_failures(root);
    test_filters(root);
    test_keep(root);
    test_wav_limit(root);
    test_frame_store_failure(root);
    char self[1024] = { 0 };
    int have_self = self_path(self, sizeof self);
    CHECK(have_self, "the selftest finds its own path for the fake FFmpeg");
    /* Without its own path the fake FFmpeg and the child cannot run: that failure is counted
     * above, and nothing runs an unresolved path. */
    if (have_self) {
        test_encoder_failures(root, self);
        test_stalled_encoder(root, self);
        test_ffmpeg_directory(root, self);
#ifdef _WIN32
        test_ansi_folder(root, self);
        test_handle_inheritance(root, self);
#endif
        test_fatal_stop(root, self);
    }
    sr_videorec_test_reset();
    if (s_failures) {
        fprintf(stderr, "videorec_selftest: %d check(s) FAILED\n", s_failures);
        return 1;
    }
    if (s_skips)
        printf("videorec_selftest: PASS (%d SKIP: %s)\n", s_skips, s_skipped);
    else
        printf("videorec_selftest: PASS\n");
    return 0;
}
#endif
