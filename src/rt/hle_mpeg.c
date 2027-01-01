// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors
// Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
// Modified by Nakagawa Recomp contributors, 2026-08-11.
// See NOTICE.md for upstream lineage and modification provenance.
// Derived from PPSSPP (https://github.com/hrydgard/ppsspp), GPL-2.0-or-later
// Copyright (c) 2012- PPSSPP Project and contributors
// Modified by Nakagawa Recomp contributors, 2026-12-20: added PPSSPP-derived sceMp4Init and sceMp4Finish lifecycle handlers.

/* Video: sceMpeg and scePsmf (the PSMF player). Extracted from hle.c on 2026-10-31 (#307). */

#include "hle_internal.h"
#include "nk_jpeg.h"
#include "nk_port.h"
#include "replay_checkpoint.h"

#define PSMF_STATUS_INIT 1u
#define PSMF_STATUS_STANDBY 2u
#define PSMF_STATUS_PLAYING 4u
#define PSMF_STATUS_FINISHED 0x200u
#define PSMF_ERR_STATUS 0x80616001u
#define PSMF_ERR_STREAM 0x80616003u
#define PSMF_ERR_BUFSIZE 0x80616005u
#define PSMF_ERR_CONFIG 0x80616006u
#define PSMF_ERR_PARAM 0x80616008u
#define PSMF_ERR_NO_DATA 0x8061600cu
/* Kernel-class errors the reference player returns from the video getter; they are not
 * scePsmfPlayer codes (PPSSPP Core/HLE/ErrorCodes.h). */
#define PSMF_ERR_INVALID_POINTER 0x80000103u
#define PSMF_ERR_INVALID_VALUE 0x800001feu
#define PSMF_ERR_PRIV_REQUIRED 0x80000023u
/* scePsmfPlayerStart playMode values (PSMF_PLAYER_MODE_*). */
#define PSMF_PLAY_MODE_PLAY 0u
#define PSMF_PLAY_MODE_SLOW 1u
#define PSMF_PLAY_MODE_STEP 2u
#define PSMF_PLAY_MODE_PAUSE 3u
#define PSMF_PLAY_MODE_FORWARD 4
#define PSMF_PLAY_MODE_REWIND 5
/* Pictures the reference player always reports as "not yet" before the first frame.  Guest
 * middleware is written against this: several titles depend on the first calls failing.  Of a movie
 * without sound a PSP refuses two: PSMF_ERR_NO_DATA twice, then the picture at 0, in pspautotests
 * tests/video/psmfplayer/basic.expected (49ed32cd, recorded on a PSP), and two of 123 calls on boot 410 of
 * probe case 261 (#6094, PSP-3000; that run does not count as evidence by itself).
 * With sound it is not recorded, and stays 3. */
#define PSMF_WARMUP_FRAMES 3
#define PSMF_WARMUP_FRAMES_SILENT 2
/* A movie without sound goes on by one picture for every two scePsmfPlayerUpdate calls. */
#define PSMF_UPDATES_PER_PICTURE 2u
/* PsmfPlayerData (scePsmfPlayerStart's second argument): six words. */
#define PSMF_PLAYER_DATA_BYTES 24u
/* scePsmfPlayerSetTempBuf refuses a buffer smaller than this. */
#define PSMF_TEMP_BUF_MIN_BYTES 0x10000u
/* PsmfPlayerData codec fields: AVC video and ATRAC3+ audio. */
#define PSMF_VIDEO_CODEC_AVC 0xeu
#define PSMF_AUDIO_CODEC_ATRAC3PLUS 0xfu
/* playerVersion of a PSMF without entry points (the BASIC player). */
#define PSMF_PLAYER_VERSION_BASIC 1u
/* How long each call keeps the calling thread, in microseconds. */
#define PSMF_SET_PSMF_DELAY_US 3100
#define PSMF_STOP_DELAY_US 3000
#define PSMF_VIDEO_DATA_DELAY_US 3000
#define PSMF_AUDIO_RETRY_DELAY_US 10000
#define PSMF_AUDIO_DATA_DELAY_US 30000
#define PSMF_CREATE_DELETE_DELAY_US 20000
/* scePsmfPlayerCreate: the smallest player buffer it accepts, and its thread-priority range. */
#define PSMF_PLAYER_BUFFER_MIN_BYTES 0x00285800u
#define PSMF_PLAYER_PRIORITY_MIN 0x10u
#define PSMF_PLAYER_PRIORITY_LIMIT 0x6eu
SrPsmfPlayer s_psmf_players[4];
/* scePsmfPlayer activity counters. The no-frame watchdog reports the sceMpeg counters,
 * which are a different library; without these there is no evidence for or against the
 * player path being involved in a no-new-frame stretch. File-local: no other translation
 * unit consumes them (the watchdog that prints them lives in this file). */
unsigned long s_psmf_calls = 0, s_psmf_getvideo = 0, s_psmf_getaudio = 0;
/* How many host player slots are in use, whatever key holds them. */
unsigned psmf_live_players(void) {
    unsigned n = 0;
    for (size_t i = 0; i < sizeof(s_psmf_players) / sizeof(s_psmf_players[0]); i++)
        n += s_psmf_players[i].used != 0;
    return n;
}
#ifdef SR_HLE_THREAD_SELFTEST
unsigned sr_hle_test_psmf_players_used(void) { return psmf_live_players(); }   /* hle_thread_selftest (#286) */
#endif
static SrPsmfPlayer *psmf_slot(uint32_t guest, int create) {
    SrPsmfPlayer *freeSlot = NULL;
    for (size_t i = 0; i < sizeof(s_psmf_players) / sizeof(s_psmf_players[0]); i++) {
        if (s_psmf_players[i].used && s_psmf_players[i].guest == guest) return &s_psmf_players[i];
        if (!s_psmf_players[i].used && !freeSlot) freeSlot = &s_psmf_players[i];
    }
    if (create && guest && freeSlot) { memset(freeSlot, 0, sizeof(*freeSlot)); freeSlot->used=1; freeSlot->guest=guest; freeSlot->h264=-1; return freeSlot; }
    return NULL;
}
/* A ScePsmfPlayer is one guest word: Create stores the player's handle in it and Delete clears
 * it, and every other call names the player by that word's value, not by where the word is.  A
 * title may copy the word into its own thread structures and pass the copy, which on a PSP names
 * the same player.  The handle stored is the address Create was given, as PPSSPP
 * Core/HLE/scePsmf.cpp (3f40ddc8) does; what the PSP library stores there is unmeasured, and no
 * title is known to read it as anything but a handle. */
static SrPsmfPlayer *psmf_find(uint32_t guest, int create) {
    s_psmf_calls++;   /* every scePsmfPlayer handler resolves its control block here */
    if (create) return psmf_slot(guest, create);
    if (!guest || !sr_guest_span_readable(guest, 4u)) return NULL;
    uint32_t handle = MEM_R32(guest);
    return handle ? psmf_slot(handle, 0) : NULL;
}
static void psmf_flush(SrPsmfPlayer *p) {
    if (!p) return;
    for (unsigned t = 0; t < PSMF_TRACKS; t++) for (unsigned stage = 0; stage < PSMF_Q_STAGES; stage++) {
        SrPsmfQueue *q = &p->q[t][stage];
        for (unsigned i = 0; i < PSMF_Q_DEPTH; i++) { free(q->slot[i].hostData); q->slot[i].hostData = NULL; }
        memset(q, 0, sizeof(*q));
    }
}
/* Movie captions (ace.h, contract section 10.28), for this player and for sceMpeg (mpeg.c). They
 * only read: the picture, guest memory and every result are what they are without them. */
static void movie_caption_header(uint32_t owner, const uint8_t header[2048]) {
    uint8_t digest[32];
    if (!ace_captions_on()) return;
    sr_vfpu_sha256(header, 2048u, digest);
    ace_captions_movie(owner, digest);
}
void sr_movie_caption_start(uint32_t owner, uint32_t header) {
    uint8_t bytes[2048];
    if (!ace_captions_on() || !sr_guest_span_readable(header, sizeof(bytes))) return;
    for (uint32_t i = 0; i < sizeof(bytes); i++) bytes[i] = (uint8_t)MEM_R8(header + i);
    movie_caption_header(owner, bytes);
}
void sr_movie_caption_picture(uint32_t owner) {
    uint32_t picture = 0u;
    const uint32_t cue = ace_captions_picture(owner, &picture);
    (void)picture;   /* unused where the flight recorder is not built */
    if (cue)
        SR_FLIGHT_RECORD_CLASS(SR_FLIGHT_CLASS_MEDIA, SR_FLIGHT_KIND_MEDIA_CAPTION, cue, picture, owner, 0u);
}

static int psmf_iso_read(void *opaque, uint64_t offset, void *dst, uint32_t capacity, uint32_t *got) {
    SrPsmfPlayer *p = (SrPsmfPlayer *)opaque;
    if (!p || !dst || !got || offset >= p->source.size || offset > UINT32_MAX) { if (got) *got = 0; return SR_PSMF_SOURCE_EOF; }
    uint32_t remain = p->source.size - (uint32_t)offset;
    uint32_t want = capacity < remain ? capacity : remain;
    int n = iso_read(p->source.lba, (uint32_t)offset, dst, want);
    if (n < 0) { *got = 0; return SR_PSMF_SOURCE_ERROR; }
    *got = (uint32_t)n;
    return n ? SR_PSMF_SOURCE_DATA : SR_PSMF_SOURCE_EOF;
}
/* PSMF presentation times are six-byte big-endian values (the reference reader loads
 * buf[0]..buf[5] the same way).  The five-byte form silently reports 351 instead of 90000
 * for this title's movies, which then skews every AU timestamp the producer normalizes. */
static int64_t psmf_be_timestamp(const uint8_t *p) {
    return ((int64_t)p[0] << 36) | ((int64_t)p[1] << 32) | ((int64_t)p[2] << 24) |
           ((int64_t)p[3] << 16) | ((int64_t)p[4] << 8) | (int64_t)p[5];
}
static int psmf_log_on(void) { static int v = -1; if (v < 0) v = getenv("SR_MPEGLOG") ? 1 : 0; return v; }
void psmf_av_exit_report(void) { psmf_av_final("exit"); }

/* Bytes of a level-0 texture: bufw texels per row, h rows, at the PSM's texel size.  0 for
 * the DXT formats, whose block layout is not a picture a movie decoder writes. */
uint32_t psmf_av_texture_bytes(uint32_t bufw, uint32_t h, uint32_t fmt) {
    static const uint8_t bits[8] = {16, 16, 16, 32, 4, 8, 16, 32};
    uint32_t texels;
    if (fmt > 7u || !sr_size_mul_ok(bufw, h, &texels) || texels > 0x08000000u) return 0;
    return (uint32_t)(((uint64_t)texels * bits[fmt] + 7u) / 8u);
}

#ifdef SR_MPEG_MEDIA_SELFTEST
/* Issue #279: the media fixture asserts the exact published counter line -- the same bytes
 * a run writes on stderr -- without scraping a shared stream.  psmf_log_summary() records
 * the last line it printed here and counts them, so a test can tell a fresh line from a
 * stale one.  It also keeps the most recent PSMF_SUMMARY_LINE_HISTORY lines by publish
 * number, so a sampler that runs after several getter calls checks every line they
 * published, not only the newest.  Test-only; the production build carries neither the
 * buffers nor the count. */
#define PSMF_SUMMARY_LINE_CAPACITY 4096u
#define PSMF_SUMMARY_LINE_HISTORY 16u
#define PSMF_REJECTION_LINE_CAPACITY 512u
static char s_psmf_last_summary[PSMF_SUMMARY_LINE_CAPACITY];
static char s_psmf_summary_history[PSMF_SUMMARY_LINE_HISTORY][PSMF_SUMMARY_LINE_CAPACITY];
static uint32_t s_psmf_summary_count;
static char s_psmf_last_rejection[PSMF_REJECTION_LINE_CAPACITY];
const char *sr_hle_test_psmf_last_summary(void) { return s_psmf_last_summary; }
uint32_t sr_hle_test_psmf_summary_count(void) { return s_psmf_summary_count; }
/* The line published as number `seq` (0 is the first line of the process), or NULL when it
 * was not published yet or has already left the history. */
const char *sr_hle_test_psmf_summary_line(uint32_t seq) {
    if (seq >= s_psmf_summary_count || s_psmf_summary_count - seq > PSMF_SUMMARY_LINE_HISTORY)
        return NULL;
    return s_psmf_summary_history[seq % PSMF_SUMMARY_LINE_HISTORY];
}
#else
#define PSMF_SUMMARY_LINE_CAPACITY 4096u
#endif

/* The bounded SR_MPEGLOG counter line, printed as one summary.  Every clock on the line
 * names the stage it is measured at: vpts/apts are pipeline clocks -- the last picture
 * submitted to the decoder and the last audio block staged for delivery -- while vts/ats
 * are the two presentation points a guest actually receives (the displaypts written into
 * the getter's video struct, and the pts of the audio block copied to the guest).  avgap
 * is therefore the A/V separation measured at comparable presentation points.  vlead is the
 * time of the last submitted access unit minus the last displaypts, on the same 90 kHz
 * timeline: when the decoder returns pictures in submit order it is the video pipeline lead
 * (submitted minus delivered, in ticks); when it reorders, the submitted end is a display time
 * taken in decode order, so vlead differs from that lead by up to the stream's reorder depth in
 * picture steps.  Together they separate queue/interleave distance from synchronization error
 * in a run.  -1 means the pair has not been measured yet.  vlost is the number of
 * presentation times the ring was forced to discard; the submit gate in psmf_video_pump()
 * keeps it at zero, so vlost > 0 on a run means that rule was violated. */
static int psmf_format_summary(char *line, size_t line_size, unsigned vbl,
                               const SrPsmfProducerStats *st,
                               const SrPsmfPlayer *p) {
    int64_t avgap = (p->displayPtsValid && p->audioDisplayPtsValid)
                        ? p->displayPts - p->audioDisplayPts : -1;
    int64_t vlead = (p->videoClockValid && p->displayPtsValid)
                        ? p->videoClock - p->displayPts : -1;
    return snprintf(line, line_size, "PSMF producer vb=%u bytes=%llu packs=%llu pes=%llu video_pes=%llu audio_pes=%llu"
                    " video_aus=%llu audio_aus=%llu no_pts=%llu dts_pes=%llu resync=%llu qv=%u qa=%u eof=%d failed=%d"
                    " vsub=%llu vdec=%llu vout=%llu vhold=%llu veos=%llu vrej=%llu"
                    " asub=%llu adec=%llu aout=%llu ahold=%llu aeos=%llu arej=%llu"
                    " arejf=%u aupm=%u"
                    " fail_at=%llu frames=%u audio_blocks=%u verr=%u aerr=%u"
                    " vpts=%lld apts=%lld vts=%lld ats=%lld avgap=%lld vlead=%lld vclk=%d drained=%d vlost=%llu\n",
                    vbl,
                    (unsigned long long)st->bytes_read, (unsigned long long)st->packs,
                    (unsigned long long)st->pes_packets, (unsigned long long)st->video_pes,
                    (unsigned long long)st->audio_pes, (unsigned long long)st->video_aus,
                    (unsigned long long)st->audio_aus, (unsigned long long)st->aus_without_pts,
                    (unsigned long long)st->pes_with_dts,
                    (unsigned long long)st->audio_resync_bytes,
                    p->q[PSMF_TRACK_VIDEO][PSMF_Q_AU].count,
                    p->q[PSMF_TRACK_AUDIO][PSMF_Q_AU].count, st->eof, st->failed,
                    (unsigned long long)st->video_submitted,
                    (unsigned long long)st->video_decoded,
                    (unsigned long long)st->video_delivered,
                    (unsigned long long)st->video_warmup_held,
                    (unsigned long long)st->video_eos_drained,
                    (unsigned long long)st->video_rejected,
                    (unsigned long long)st->audio_submitted,
                    (unsigned long long)st->audio_decoded,
                    (unsigned long long)st->audio_delivered,
                    (unsigned long long)st->audio_warmup_held,
                    (unsigned long long)st->audio_eos_drained,
                    (unsigned long long)st->audio_rejected,
                    p->audioFormatRejects, p->audioUpmixBlocks,
                    (unsigned long long)st->fail_offset, p->videoFramesOut, p->audioBlocksOut,
                    p->videoErrors, p->audioErrors,
                    (long long)p->videoClock, (long long)p->audioClock,
                    (long long)p->displayPts, (long long)p->audioDisplayPts,
                    (long long)avgap, (long long)vlead,
                    p->videoClockValid, p->videoDrained,
                    (unsigned long long)p->auPtsLost);
}

static int psmf_summary_fits(int formatted, size_t capacity) {
    return formatted >= 0 && (size_t)formatted < capacity;
}

#ifdef SR_MPEG_MEDIA_SELFTEST
int sr_hle_test_psmf_summary_rejects_truncation(void) {
    SrPsmfProducerStats st;
    SrPsmfPlayer p;
    char tiny[16];
    memset(&st, 0, sizeof(st));
    memset(&p, 0, sizeof(p));
    int formatted = psmf_format_summary(tiny, sizeof(tiny), 0u, &st, &p);
    return !psmf_summary_fits(formatted, sizeof(tiny));
}
#endif

static void psmf_log_summary(SrPsmfPlayer *p) {
    if (!p || !psmf_log_on()) return;
    SrPsmfProducerStats st; sr_psmf_producer_stats(p->producer, &st);
    /* Host-stack line buffer: runs on native host thread stack (1 MB on Win32, 2+ MB on POSIX),
     * not guest MIPS stack. Shallow leaf call; reentrant across concurrent player instances
     * without static TLS overhead or per-player struct bloat when SR_MPEGLOG is off. */
    char line[PSMF_SUMMARY_LINE_CAPACITY];
    int formatted = psmf_format_summary(line, sizeof(line), sr_audio_vbl(), &st, p);
    if (!psmf_summary_fits(formatted, sizeof(line))) {
        fprintf(stderr, "PSMF_COUNTER_SUMMARY_TRUNCATED: required=%d capacity=%zu\n",
                formatted, sizeof(line));
        return;
    }
    fputs(line, stderr);
#ifdef SR_MPEG_MEDIA_SELFTEST
    memcpy(s_psmf_last_summary, line, (size_t)formatted + 1u);
    memcpy(s_psmf_summary_history[s_psmf_summary_count % PSMF_SUMMARY_LINE_HISTORY], line,
           (size_t)formatted + 1u);
    s_psmf_summary_count++;
#endif
}

/* Sampling for the counter line: the first few produce calls, then a regular interval,
 * plus one line per 16 delivered audio blocks so the presentation-boundary gap is
 * observable *through* a run instead of only at its start. */
static void psmf_log_tick(SrPsmfPlayer *p) {
    if (!p || !psmf_log_on()) return;
    int due = p->logTickCalls++ < 8u || (p->logTickCalls & 0xffu) == 0;
    if (p->audioBlocksOut / 16u != p->logTickBlocks / 16u) {
        p->logTickBlocks = p->audioBlocksOut;
        due = 1;
    }
    if (due) psmf_log_summary(p);
}

#ifdef SR_MPEG_MEDIA_SELFTEST
/* One step of the LoadExec reset (sr_hle_loadexec_reset_guest_state releases all four slots). */
void sr_hle_test_psmf_release_slot(unsigned i) {
    if (i < sizeof(s_psmf_players) / sizeof(s_psmf_players[0])) psmf_player_release(&s_psmf_players[i]);
}

void sr_hle_test_psmf_log_tick(uint32_t guest) {
    SrPsmfPlayer *p = psmf_find(guest, 1);
    if (p) psmf_log_tick(p);
}

void sr_hle_test_psmf_log_release(uint32_t guest) {
    SrPsmfPlayer *p = psmf_slot(guest, 0);
    if (!p) return;
    psmf_flush(p);
    if (p->producer) sr_psmf_producer_close(p->producer);
    memset(p, 0, sizeof(*p));
    p->h264 = -1;
}
#endif

/* A rejected stream is a product boundary, not a debug event.  The producer fails closed
 * and never reaches EOF, so without a named boundary the consumer only sees the picture
 * freeze with nothing in the log: the one thing this runtime must not do.  The message is
 * always on (SR_MPEGLOG is for counters, not for the reason playback stopped), once per
 * stream, and it states the guest-visible consequence instead of hiding it.  The same edge
 * goes to the flight recorder so a bring-up or library sweep can classify the run from a
 * structured record rather than by scraping text. */
static void psmf_name_rejection(SrPsmfPlayer *p) {
    if (!p || !p->producer || p->rejectNamed) return;
    if (!sr_psmf_producer_failed(p->producer)) return;
    p->rejectNamed = 1;
    const char *reason = sr_psmf_producer_fail_reason(p->producer);
    SrPsmfProducerStats st; sr_psmf_producer_stats(p->producer, &st);
#ifdef SR_MPEG_MEDIA_SELFTEST
    int formatted = snprintf(s_psmf_last_rejection, sizeof(s_psmf_last_rejection),
            "PSMF_CONTRACT: scePsmfPlayer: stream rejected by the demuxer: %s "
            "at source offset %llu; no further access unit is decoded and the player keeps "
            "its current status; in the works (#286)\n",
            reason ? reason : "unspecified", (unsigned long long)st.fail_offset);
    if (formatted >= 0 && (size_t)formatted < sizeof(s_psmf_last_rejection))
        fputs(s_psmf_last_rejection, stderr);
    else {
        s_psmf_last_rejection[0] = '\0';
        fprintf(stderr, "PSMF_CONTRACT: scePsmfPlayer: stream rejected by the demuxer\n");
    }
#else
    fprintf(stderr, "PSMF_CONTRACT: scePsmfPlayer: stream rejected by the demuxer: %s "
            "at source offset %llu; no further access unit is decoded and the player keeps "
            "its current status; in the works (#286)\n",
            reason ? reason : "unspecified", (unsigned long long)st.fail_offset);
#endif
    SR_FLIGHT_RECORD_CLASS(SR_FLIGHT_CLASS_MEDIA, SR_FLIGHT_KIND_MEDIA_STREAM_REJECTED,
                           (uint32_t)st.fail_offset,
                           (uint32_t)(st.fail_offset >> 32), 0u, 0u);
}

/* Move access units from the producer into the player's per-track queues.  The producer's
 * own bounded queue is the only place work is throttled: an AU is never dropped here, a full
 * player queue simply leaves the next access unit upstream until the decoder drains it. */
static void psmf_produce(SrPsmfPlayer *p) {
    if (!p || !p->producer) return;
    sr_psmf_producer_pump(p->producer, 16);
    psmf_name_rejection(p);
    for (unsigned track = 0; track < PSMF_TRACKS; track++) {
        SrPsmfQueue *q = &p->q[track][PSMF_Q_AU];
        while (q->count < PSMF_Q_DEPTH) {
            SrPsmfAu au;
            if (!sr_psmf_producer_pop(p->producer, (SrPsmfAuKind)track, &au)) break;
            SrPsmfQueueSlot *slot = &q->slot[q->tail];
            slot->state = 1;
            slot->flags = (uint8_t)(au.has_pts ? 1u : 0u);   /* presentation time known? */
            slot->bytes = au.size;
            slot->pts = au.pts;
            slot->dts = au.dts;
            slot->hostData = au.data; au.data = NULL;
            q->tail = (q->tail + 1u) % PSMF_Q_DEPTH; q->count++;
            sr_psmf_au_release(&au);
        }
    }
    psmf_log_tick(p);
}

#ifdef SR_MPEG_MEDIA_SELFTEST
/* Drive the production PSMF producer-to-player queue boundary without a decoder or retail
 * media.  A zero expected_reason means valid input; otherwise the failed parser reason and
 * the exact named PSMF_CONTRACT refusal must both be observed. */
int sr_hle_test_psmf_stream_contract(const uint8_t *data, uint32_t size,
                                     uint32_t fragment_bytes,
                                     const char *expected_reason,
                                     uint32_t minimum_video_aus) {
    if ((!data && size) || !fragment_bytes) return 0;
    SrPsmfPlayer player;
    memset(&player, 0, sizeof(player));
    player.h264 = -1;
    player.producer = sr_psmf_producer_open_stream(0);
    if (!player.producer) return 0;
    s_psmf_last_rejection[0] = '\0';

    int feed_ok = 1;
    for (uint32_t at = 0; at < size;) {
        uint32_t amount = size - at;
        if (amount > fragment_bytes) amount = fragment_bytes;
        if (sr_psmf_producer_feed_stream(player.producer, data + at, amount, 0) != 0) {
            feed_ok = 0;
            break;
        }
        at += amount;
        psmf_produce(&player);
    }
    if (feed_ok && !sr_psmf_producer_failed(player.producer) &&
        sr_psmf_producer_feed_stream(player.producer, NULL, 0, 1) != 0)
        feed_ok = 0;
    if (feed_ok) psmf_produce(&player);

    int failed = sr_psmf_producer_failed(player.producer);
    int eof = sr_psmf_producer_eof(player.producer);
    const char *reason = sr_psmf_producer_fail_reason(player.producer);
    uint32_t video_aus = player.q[PSMF_TRACK_VIDEO][PSMF_Q_AU].count;
    int passed;
    if (expected_reason) {
        passed = feed_ok && failed && !eof && player.rejectNamed && video_aus == 0 && reason &&
                 strcmp(reason, expected_reason) == 0 &&
                 strncmp(s_psmf_last_rejection, "PSMF_CONTRACT:",
                         sizeof("PSMF_CONTRACT:") - 1u) == 0 &&
                 strstr(s_psmf_last_rejection, expected_reason) != NULL;
    } else {
        passed = feed_ok && !failed && eof && !player.rejectNamed &&
                 video_aus >= minimum_video_aus && s_psmf_last_rejection[0] == '\0';
    }
    psmf_flush(&player);
    sr_psmf_producer_close(player.producer);
    return passed;
}
#endif

/* ---- decoder integration ------------------------------------------------------------ */

/* Release every decoder-owned object and reset the presentation clocks.  Called on start,
 * stop, loop restart, and teardown so no decoded output survives a stream discontinuity. */
static void psmf_media_reset(SrPsmfPlayer *p) {
    if (!p) return;
    if (p->h264 >= 0) {
        if (sr_h264_reset(p->h264) < 0) {
            sr_h264_destroy(p->h264);
            p->h264 = -1;
        }
    }
    p->h264Unavailable = 0;
    p->videoState = PSMF_VIDEO_OK;
    atrac3p_bridge_destroy(p->atrac);
    p->atrac = NULL;
    p->atracChannels = p->atracAlign = 0;
    free(p->audioPcm);
    p->audioPcm = NULL;
    p->audioPcmSampleCount = p->audioPcmValid = 0;
    p->audioPcmPts = 0; p->audioPcmPtsValid = 0;
    p->audioDisplayPts = 0; p->audioDisplayPtsValid = 0;
    p->videoClock = p->audioClock = 0;
    p->videoClockValid = p->audioClockValid = 0;
    p->auPtsHead = p->auPtsCount = 0; p->auPtsLost = 0;
    p->displayPts = 0; p->displayPtsValid = 0; p->videoDrained = 0;
    p->pictureUpdates = 0;
    free(p->heldPicture);
    p->heldPicture = NULL;
    p->heldCapacity = 0; p->heldValid = 0;
    p->videoFramesOut = p->audioBlocksOut = p->videoErrors = p->audioErrors = 0;
    ace_captions_rewind(p->guest);
    p->audioUpmixBlocks = p->audioFormatRejects = 0;
    /* Every caller resets or replaces the producer in the same breath, so the named
     * boundary goes with it: a fresh stream may be rejected, and may say so once. */
    p->rejectNamed = 0;
    free(p->againPixels);
    p->againPixels = NULL;
}

/* Give back everything a player acquired -- queued access units, the producer, the H.264
 * decoder instance and the audio decoder -- and free its slot.  Issue #279: Delete must not
 * only reset the decoder and then forget its id, or every movie keeps one of a backend's few
 * decoder instances (four for Media Foundation and FFmpeg) and the fifth movie of a session
 * gets none. */
void psmf_player_release(SrPsmfPlayer *p) {
    if (!p) return;
    /* A slot no player holds owns nothing.  One never used is still zero-filled, so its h264
     * field reads 0, a live instance id another owner (an sceMpeg context, another player) may
     * hold; the LoadExec reset releases all four slots. */
    if (!p->used) { p->h264 = -1; return; }
    sr_movie_forget_owner(p->guest);   /* its pictures are no longer movie frames (#2111) */
    ace_captions_forget(p->guest);
    psmf_flush(p);
    if (p->producer) { sr_psmf_producer_close(p->producer); p->producer = NULL; }
    if (p->h264 >= 0) { sr_h264_destroy(p->h264); p->h264 = -1; }
    psmf_media_reset(p);
    NK_PORT_EVENT(NK_PORT_PLAYER_DELETED, p->guest, 0u, NULL);
    memset(p, 0, sizeof(*p));
    p->h264 = -1;
}

/* Presentation time of one submitted picture.  A packet that carried a PTS sets the clock;
 * a packet that did not advances it by exactly one frame, and until the first PTS arrives the
 * picture's time stays unknown (-1) rather than invented.  Advances the clock and returns the
 * time; psmf_video_ring_push records it once the access unit is accepted. */
static int64_t psmf_video_clock_advance(SrPsmfPlayer *p, int has_pts, int64_t pts) {
    return sr_psmf_pts_advance(&p->videoClock, &p->videoClockValid,
                               has_pts, pts, PSMF_VIDEO_PTS_STEP);
}

static void psmf_video_ring_push(SrPsmfPlayer *p, int64_t value) {
    if ((uint32_t)p->auPtsCount < PSMF_OUT_PTS_CAPACITY) {
        p->auPts[(p->auPtsHead + p->auPtsCount) % PSMF_OUT_PTS_CAPACITY] = value;
        p->auPtsCount++;
    } else {
        p->auPts[p->auPtsHead] = value;
        p->auPtsHead = (p->auPtsHead + 1) % PSMF_OUT_PTS_CAPACITY;
        p->auPtsLost++;
    }
}

static uint32_t psmf_video_submit_limit(int producer_eof) {
    return producer_eof ? PSMF_OUT_PTS_CAPACITY : PSMF_OUT_PTS_RING;
}

/* Feed queued compressed video access units into the H.264 backend, bounded by the
 * presentation ring: a picture may only be submitted while the ring still has a slot for
 * its presentation time.  Without that bound the submit path (up to PSMF_Q_DEPTH pictures
 * per getter call) outruns the getter (one picture per call), the oldest pending entries
 * are overwritten, and the displaypts handed to the guest skips ahead of the picture
 * actually displayed -- a vpts/vts divergence with no stream-side explanation (#279).
 * With it, normal submitted-minus-delivered lead is bounded by PSMF_OUT_PTS_RING. At EOF,
 * the bounded producer/player tail may use the extra PSMF_OUT_PTS_EOS_TAIL entries so all
 * compressed input reaches the backend before EOS closes it. No submitted time is displaced
 * before a getter call pops it, and a guest that stops pulling throttles normal demux.  The
 * time the guest is handed is the decoder's own time for the picture when the backend reports
 * one, and the ring head only when it does not (psmf_video_take). */
static void psmf_video_pump(SrPsmfPlayer *p) {
    if (!p) return;
    SrPsmfQueue *q = &p->q[PSMF_TRACK_VIDEO][PSMF_Q_AU];
    uint32_t submit_limit = psmf_video_submit_limit(
        p->producer && sr_psmf_producer_eof(p->producer));
    while (q->count && (uint32_t)p->auPtsCount < submit_limit) {
        SrPsmfQueueSlot *slot = &q->slot[q->head];
        if (p->h264 < 0 && !p->h264Unavailable) {
            p->h264 = sr_h264_create();
            if (p->h264 < 0) {
                p->h264Unavailable = 1;
                fprintf(stderr, "%s\n", sr_h264_backend_unavailable_reason());
            }
        }
        if (p->h264 >= 0) {
            const int64_t clock_before = p->videoClock;
            const int valid_before = p->videoClockValid;
            const int64_t value = psmf_video_clock_advance(p, (slot->flags & 1u) != 0, slot->pts);
            if (slot->hostData && slot->bytes) {
                sr_psmf_producer_media_stage(p->producer, SR_PSMF_AU_VIDEO,
                                             SR_PSMF_MEDIA_SUBMITTED);
                /* The decoder carries the player's own time for the unit (extrapolated when the
                 * packet had none), so a picture it returns out of submit order is still handed
                 * to the guest with its own time (#279). */
                if (sr_h264_submit_au_timed(p->h264, (const uint8_t *)slot->hostData,
                                            slot->bytes, value >= 0 ? value : slot->pts,
                                            value >= 0) < 0) {
                    if (p->videoErrors++ == 0)
                        fprintf(stderr, "PSMF_PLAYER: the video decoder rejected an access unit\n");
                    p->videoClock = clock_before;
                    p->videoClockValid = valid_before;
                } else {
                    psmf_video_ring_push(p, value);
                }
            } else {
                psmf_video_ring_push(p, value);
            }
        }
        free(slot->hostData);
        slot->hostData = NULL;
        memset(slot, 0, sizeof(*slot));
        q->head = (q->head + 1u) % PSMF_Q_DEPTH; q->count--;
    }
}

/* What the video getter owes the guest now.  Play modes 1 and 2 follow the counts of one recorded
 * movie, not a measured rule (#5801): pspautotests tests/video/psmfplayer/playmode.expected
 * (49ed32cd, recorded on a PSP; corroborative, not measured by this project) sets the mode of a
 * playing movie and calls Update and GetVideoData 100 times.  Mode 1 wrote 32 pictures and the
 * movie's time changed 17 times; mode 2 wrote 3 and changed it once.  Those counts are spread
 * evenly over each 100 updates; a picture that does not advance the time is the last one again.
 *
 * Which updates gave a picture is not recorded, nor whether a PSP counts updates or time, nor what
 * a call without a picture returns (here NO_DATA, as when the decoder has none).  In mode 2 one
 * step and then a standstill fits the counts as well, but such a movie never ends.  Setting the
 * mode it already has does not start the count again.  The recording says nothing about sound: it
 * is handed out as in mode 0. */
enum { PSMF_DUE_NOTHING, PSMF_DUE_AGAIN, PSMF_DUE_NEXT };
static int psmf_mode_picture_due(const SrPsmfPlayer *p) {
    uint32_t pictures, advances;   /* per 100 updates */
    if (p->playMode == PSMF_PLAY_MODE_SLOW) { pictures = 32u; advances = 17u; }
    else if (p->playMode == PSMF_PLAY_MODE_STEP) { pictures = 3u; advances = 1u; }
    else return PSMF_DUE_NEXT;
    if (p->modePictures * 100u >= p->modeUpdates * pictures) return PSMF_DUE_NOTHING;
    if (!p->againPixels || p->modeAdvances * 100u < p->modeUpdates * advances) return PSMF_DUE_NEXT;
    return PSMF_DUE_AGAIN;
}

/* Count the picture just written at displaybuf, and keep a copy: the guest may draw over that
 * buffer or pass another one before the picture is due again. */
static void psmf_mode_picture_advanced(SrPsmfPlayer *p, uint32_t displaybuf, int bufw, int pixelMode,
                                       const SrH264FrameInfo *info) {
    if (p->playMode != PSMF_PLAY_MODE_SLOW && p->playMode != PSMF_PLAY_MODE_STEP) return;
    p->modePictures++;
    p->modeAdvances++;
    free(p->againPixels);
    p->againPixels = NULL;
    const uint32_t bpp = info->delivered_format == SR_H264_PIXEL_8888 ? 4u : 2u;
    const uint32_t width = (uint32_t)(info->width < bufw ? info->width : bufw);
    const uint32_t height = (uint32_t)info->height, row = width * bpp;
    SrGuestRectSpan span;
    if (!sr_guest_rect_geometry(displaybuf, 0u, 0u, (uint32_t)bufw, width, height, bpp, &span)) return;
    uint8_t *copy = (uint8_t *)malloc((size_t)row * height);
    if (!copy) return;
    for (uint32_t y = 0; y < height; y++) {
        if (!sr_guest_copy_in(copy + (size_t)y * row, displaybuf + y * span.row_pitch, row)) {
            free(copy);
            return;
        }
    }
    p->againPixels = copy;
    p->againWidth = width;
    p->againHeight = height;
    p->againBpp = bpp;
    p->againPixelMode = pixelMode;
}

/* Whether this player's movie runs by the count of its updates.  A PSP goes on by one picture for every two
 * scePsmfPlayerUpdate calls in the normal play mode, however often the picture is asked for:
 *  - pspautotests tests/video/psmfplayer (49ed32cd, recorded on a PSP; corroborative, not measured by this
 *    project): basic.expected calls Update twice for each GetVideoData and gets a new picture each time,
 *    and playmode.expected, "Play mode 0", calls each once, 100 times, and the time changes 49 times;
 *  - boot 410 of probe case 261 (#6094, PSP-3000; does not count as evidence by itself): with one of each, 60
 *    pictures take 123 rounds to FINISHED, and 121 of the 123 calls for a picture answer 0.
 * A call after an update that brought no new picture answers 0 with the last time and leaves the buffer alone:
 * "updates 51" in playmode.expected counts the calls of those 100 that wrote it (here 50, the new pictures; which
 * call the other one was is not recorded).  A call without an update since
 * the last picture, and one of a FINISHED player, write that picture again (getvideodata.expected, "Buffer
 * widths" and "Frame write").  The answer 0 of a call that writes nothing rests on boot 410 alone.  Both movies have no sound.  With sound a
 * PSP is not recorded, so such a movie gives a new picture for every call, as before. */
static int psmf_counts_updates(const SrPsmfPlayer *p) {
    return !p->audioStreams && p->playMode == PSMF_PLAY_MODE_PLAY;
}

/* Host policy, unmeasured on PSP. A failed pull leaves the picture pending for the next
 * request. If that fails too, release the decoder and let the producer finish any audio. */
#ifdef SR_MPEG_MEDIA_SELFTEST
static unsigned s_psmf_decoder_failures_named;
unsigned sr_hle_test_psmf_decoder_failures_named(void) { return s_psmf_decoder_failures_named; }
#endif
static int psmf_video_failure(SrPsmfPlayer *p) {
    p->videoErrors++;
    if (p->videoState == PSMF_VIDEO_OK) {
        p->videoState = PSMF_VIDEO_RETRY;
        return -1;
    }
    sr_h264_destroy(p->h264);
    p->h264 = -1;
    p->videoState = PSMF_VIDEO_FAILED;
    p->h264Unavailable = p->videoDrained = 1;
    p->auPtsCount = 0;
    if (!p->decoderFailureNamed) {
        p->decoderFailureNamed = 1;
        fprintf(stderr, "PSMF_PLAYER: the video decoder failed after %" PRIu32
                        " pictures. The retry failed and video ended.\n", p->videoFramesOut);
#ifdef SR_MPEG_MEDIA_SELFTEST
        s_psmf_decoder_failures_named++;
#endif
    }
    return -1;
}

/* The last new picture and its time once more.  1 = written, 0 = the copy does not fit this call:
 * the guest changed the pixel mode since. */
static int psmf_mode_picture_again(SrPsmfPlayer *p, uint32_t displaybuf, int bufw, int pixelMode,
                                   int64_t *pts_out) {
    if (p->againPixelMode != pixelMode) return 0;
    const uint32_t row = p->againWidth * p->againBpp;
    const uint32_t width = p->againWidth < (uint32_t)bufw ? p->againWidth : (uint32_t)bufw;
    SrGuestRectSpan span;
    if (!sr_guest_rect_geometry(displaybuf, 0u, 0u, (uint32_t)bufw, width, p->againHeight, p->againBpp,
                                &span) ||
        !sr_guest_span_writable_any_view(span.first, span.total_bytes)) return 0;
    for (uint32_t y = 0; y < p->againHeight; y++)
        sr_guest_copy_out(displaybuf + y * span.row_pitch, p->againPixels + (size_t)y * row,
                          width * p->againBpp);
    sr_video_frame_note(span.first, span.total_bytes);
    sr_movie_note_picture(p->guest, displaybuf, (uint32_t)bufw, (uint32_t)pixelMode, width, p->againHeight);
    p->modePictures++;
    *pts_out = p->displayPts;
    return 1;
}

/* Parser EOF can precede submission of producer-owned or player-owned tail AUs.  A backend's
 * first EOS call closes the decoder input; allow it only after both queues and the producer's
 * trailing video bytes have been handed to the backend. */
static int psmf_video_eos_gate(int producer_eof, uint32_t player_queue_count,
                               uint32_t producer_queue_depth, uint32_t producer_buffered) {
    return producer_eof && player_queue_count == 0u &&
           producer_queue_depth == 0u && producer_buffered == 0u;
}

static int psmf_video_eos_ready(SrPsmfPlayer *p) {
    if (!p || !p->producer) return 0;
    SrPsmfProducerStats st;
    sr_psmf_producer_stats(p->producer, &st);
    return psmf_video_eos_gate(sr_psmf_producer_eof(p->producer),
                               p->q[PSMF_TRACK_VIDEO][PSMF_Q_AU].count,
                               st.video_depth, st.video_buffered);
}

#ifdef SR_MPEG_MEDIA_SELFTEST
int sr_hle_test_psmf_video_eos_gate(int producer_eof, uint32_t player_queue_count,
                                    uint32_t producer_queue_depth,
                                    uint32_t producer_buffered) {
    return psmf_video_eos_gate(producer_eof, player_queue_count,
                               producer_queue_depth, producer_buffered);
}
uint32_t sr_hle_test_psmf_video_submit_limit(int producer_eof) {
    return psmf_video_submit_limit(producer_eof);
}
#endif

/* Keep a copy of the picture just written at displaybuf.  The guest may draw over that buffer or
 * hand in another one, so a paused player cannot go back to it.  The bytes are read where
 * sr_guest_copy_out() has just put them, so nothing needs to be read back from the GPU. */
static void psmf_picture_hold(SrPsmfPlayer *p, uint32_t displaybuf, uint32_t bufw, int pixelMode,
                              const SrH264FrameInfo *info) {
    const uint32_t bpp = info->delivered_format == SR_H264_PIXEL_8888 ? 4u : 2u;
    const uint32_t width = (uint32_t)info->width < bufw ? (uint32_t)info->width : bufw;
    const uint32_t height = (uint32_t)info->height, row = width * bpp;
    SrGuestRectSpan span;
    p->heldValid = 0;
    if (!sr_guest_rect_geometry(displaybuf, 0u, 0u, bufw, width, height, bpp, &span) ||
        !sr_guest_span_writable_any_view(span.first, span.total_bytes)) return;
    if (p->heldCapacity < row * height) {
        uint8_t *grown = (uint8_t *)realloc(p->heldPicture, (size_t)row * height);
        if (!grown) return;
        p->heldPicture = grown;
        p->heldCapacity = row * height;
    }
    uint8_t *out = p->heldPicture;
    for (uint32_t y = 0; y < height; y++) {
        for (uint32_t at = displaybuf + y * span.row_pitch, left = row; left;) {
            const uint32_t run = sr_guest_host_run(at, left);
            memcpy(out, SR_HOST(at), run);
            out += run; at += run; left -= run;
        }
    }
    p->heldWidth = width;
    p->heldHeight = height;
    p->heldBpp = bpp;
    p->heldPixelMode = pixelMode;
    p->heldValid = 1;
}

/* Tell the movie upscaler, captions and texture dump where this picture landed. */
static void psmf_picture_note(const SrPsmfPlayer *p, uint32_t displaybuf, uint32_t bufw,
                              uint32_t width, uint32_t height, uint32_t format, const SrGuestRectSpan *span) {
    if (span) sr_video_frame_note(span->first, span->total_bytes);
    sr_movie_note_picture(p->guest, displaybuf, bufw, format, width, height);
}

/* A paused player's picture: the last one again, with its own time, into the buffer of this call.
 * Nothing is decoded or taken, so playing on continues with the next picture, in step with the
 * audio getter, which gives nothing while paused.  1 = written, 0 = no copy to give (the pixel
 * mode was changed during the pause, or the host had no memory for the copy). */
static int psmf_picture_again(const SrPsmfPlayer *p, uint32_t displaybuf, uint32_t bufw, int pixelMode) {
    if (!p->heldValid || p->heldPixelMode != pixelMode) return 0;
    const uint32_t width = p->heldWidth < bufw ? p->heldWidth : bufw;
    const uint32_t held_row = p->heldWidth * p->heldBpp;
    SrGuestRectSpan span;
    if (!width || !sr_guest_rect_geometry(displaybuf, 0u, 0u, bufw, width, p->heldHeight, p->heldBpp, &span) ||
        !sr_guest_span_writable_any_view(span.first, span.total_bytes)) return 0;
    for (uint32_t y = 0; y < p->heldHeight; y++)
        sr_guest_copy_out(displaybuf + y * span.row_pitch, p->heldPicture + (size_t)y * held_row, width * p->heldBpp);
    psmf_picture_note(p, displaybuf, bufw, width, p->heldHeight, (uint32_t)pixelMode, &span);
    return 1;
}

/* One decoded picture straight into the guest display buffer.  1 = written, 0 = nothing
 * ready yet, -1 = decoder failure. */
static int psmf_video_take(SrPsmfPlayer *p, uint32_t displaybuf, int bufw,
                           int pixelMode, int64_t *pts_out) {
    if (!p || p->h264 < 0) return 0;
    const int due = psmf_mode_picture_due(p);
    if (due == PSMF_DUE_NOTHING) return 0;
    if (due == PSMF_DUE_AGAIN) return psmf_mode_picture_again(p, displaybuf, bufw, pixelMode, pts_out);
    int eos = psmf_video_eos_ready(p);
    SrH264FrameTarget target;
    SrH264FrameInfo info;
    memset(&target, 0, sizeof(target));
    target.kind = SR_H264_TARGET_GUEST;
    target.guest_buffer = displaybuf;
    target.frame_width = bufw;
    target.pixel_mode = pixelMode;
    int r = eos ? sr_h264_drain(p->h264, &target, &info) :
                  sr_h264_frame_ex(p->h264, 0, &target, &info);
    if (r < 0) return psmf_video_failure(p);
    if (r == 0) { if (eos) p->videoDrained = 1; return 0; }
    sr_psmf_producer_media_stage(p->producer, SR_PSMF_AU_VIDEO,
                                 SR_PSMF_MEDIA_DECODED);
    if (info.width <= 0 || info.height <= 0 || info.stride <= 0 ||
        info.delivered_format < SR_H264_PIXEL_5650 ||
        info.delivered_format > SR_H264_PIXEL_8888) {
        sr_psmf_producer_media_stage(p->producer, SR_PSMF_AU_VIDEO,
                                     SR_PSMF_MEDIA_REJECTED);
        return psmf_video_failure(p);
    }
    p->videoState = PSMF_VIDEO_OK;
    int64_t value = -1;
    if (p->auPtsCount) {
        value = p->auPts[p->auPtsHead];
        p->auPtsHead = (p->auPtsHead + 1) % PSMF_OUT_PTS_CAPACITY;
        p->auPtsCount--;
    }
    /* The decoder reports the time of the access unit the picture came from.  A decoder that
     * reorders (output order differs from submit order) gives each picture its own time, where
     * the submit-order ring above would hand the guest another picture's (#279).  The ring is
     * popped either way, so its bound on submitted-minus-delivered still holds. */
    if (info.has_pts && info.pts >= 0) value = info.pts;
    if (value < 0) value = p->displayPts + PSMF_VIDEO_PTS_STEP;
    p->displayPts = value;
    p->displayPtsValid = 1;
    *pts_out = value;
    sr_movie_caption_picture(p->guest);
    sr_psmf_producer_media_stage(p->producer, SR_PSMF_AU_VIDEO,
                                 eos ? SR_PSMF_MEDIA_EOS_DRAINED :
                                       SR_PSMF_MEDIA_DELIVERED);
    {
        /* Presentation-boundary measurement: remember where this picture now sits in guest
         * memory so the display present that shows it can be matched (diagnostics only). */
        SrGuestRectSpan span, *picture = NULL;
        if (bufw > 0 && sr_guest_rect_geometry(displaybuf, 0u, 0u, (uint32_t)bufw,
                                               (uint32_t)info.width, (uint32_t)info.height,
                                               info.delivered_format == SR_H264_PIXEL_8888 ? 4u : 2u,
                                               &span)) {
            psmf_av_delivered(PSMF_AV_VIDEO, span.first, span.total_bytes, value, 1);
            picture = &span;
        } else
            psmf_av_delivered(PSMF_AV_VIDEO, displaybuf, 0u, value, 1);
        /* delivered_format is one of the four SR_H264_PIXEL_* formats from 5650 on (checked
         * above), so the difference is 0..3. */
        if (bufw > 0) {
            psmf_picture_note(p, displaybuf, (uint32_t)bufw, (uint32_t)info.width, (uint32_t)info.height,
                              (uint32_t)(info.delivered_format - SR_H264_PIXEL_5650), picture);
            psmf_picture_hold(p, displaybuf, (uint32_t)bufw, pixelMode, &info);
        }
    }
    p->videoFramesOut++;
    psmf_mode_picture_advanced(p, displaybuf, bufw, pixelMode, &info);
    return 1;
}

/* Decode queued ATRAC access units until one guest block is staged.  Every frame comes from
 * a real decoder success; a malformed frame, a wrong declared channel count, or a decoder
 * error leaves the block unstaged (the getter then reports no data, never silence). */
static int psmf_audio_fill(SrPsmfPlayer *p) {
    if (!p) return 0;
    if (p->audioPcmValid) return 1;
    SrPsmfQueue *q = &p->q[PSMF_TRACK_AUDIO][PSMF_Q_AU];
    while (q->count && !p->audioPcmValid) {
        SrPsmfQueueSlot *slot = &q->slot[q->head];
        const uint8_t *frame = (const uint8_t *)slot->hostData;
        if (frame && slot->bytes > 8u && frame[0] == 0x0fu && frame[1] == 0xd0u) {
            uint32_t frame_size = sr_psmf_audio_frame_bytes(frame);
            if (frame_size == slot->bytes) {
                uint32_t data = frame_size - 8u;
                int channels = (int)p->audioChannels;
                if (channels < 1 || channels > (int)PSMF_AUDIO_MAX_CHANNELS) {
                    p->audioFormatRejects++;
                } else {
                    if (!p->atrac || p->atracAlign != (int)data || p->atracChannels != channels) {
                        atrac3p_bridge_destroy(p->atrac);
                        p->atrac = NULL;
                        if (atrac3p_bridge_create(channels, (int)data, &p->atrac) == 0) {
                            p->atracChannels = channels; p->atracAlign = (int)data;
                        } else {
                            p->atrac = NULL;
                        }
                    }
                    if (p->atrac && !p->audioPcm)
                        p->audioPcm = (int16_t *)malloc((size_t)PSMF_AUDIO_MAX_CHANNELS *
                                                        PSMF_AUDIO_SAMPLES * sizeof(int16_t));
                    if (p->atrac && p->audioPcm) {
                        int samples = 0;
                        sr_psmf_producer_media_stage(p->producer, SR_PSMF_AU_AUDIO,
                                                     SR_PSMF_MEDIA_SUBMITTED);
                        int rc = atrac3p_bridge_decode(p->atrac, frame + 8, (int)data,
                                                       p->audioPcm, &samples);
                        if (rc == 0) {
                            sr_psmf_producer_media_stage(p->producer, SR_PSMF_AU_AUDIO,
                                                         SR_PSMF_MEDIA_DECODED);
                            p->audioPcmSampleCount = 0;
                            if (samples != PSMF_AUDIO_SAMPLES) {
                                p->audioFormatRejects++;
                                sr_psmf_producer_media_stage(p->producer, SR_PSMF_AU_AUDIO,
                                                             SR_PSMF_MEDIA_REJECTED);
                            } else if (channels == 2) {
                                p->audioPcmSampleCount = samples;
                            } else if (channels == 1) {
                                /* The PSP block is stereo; a mono stream is duplicated into both
                                 * channels (what the reference player's resampler does).  The
                                 * samples are still real decoded output, not filler. */
                                for (int i = samples - 1; i >= 0; i--) {
                                    p->audioPcm[i * 2] = p->audioPcm[i];
                                    p->audioPcm[i * 2 + 1] = p->audioPcm[i];
                                }
                                p->audioPcmSampleCount = samples;
                                p->audioUpmixBlocks++;
                            } else {
                                p->audioFormatRejects++;
                                p->audioPcmSampleCount = 0;
                                sr_psmf_producer_media_stage(p->producer, SR_PSMF_AU_AUDIO,
                                                             SR_PSMF_MEDIA_REJECTED);
                            }
                            if (p->audioPcmSampleCount == PSMF_AUDIO_SAMPLES) {
                                sr_psmf_pts_advance(&p->audioClock, &p->audioClockValid,
                                                    (slot->flags & 1u) != 0, slot->pts,
                                                    PSMF_AUDIO_PTS_STEP);
                                p->audioPcmPtsValid = p->audioClockValid;
                                p->audioPcmPts = p->audioClock;
                                p->audioPcmValid = 1;
                            }
                        } else {
                            p->audioErrors++;
                        }
                    }
                }
            } else {
                p->audioFormatRejects++;      /* header size disagrees with the access unit */
            }
        } else {
            p->audioFormatRejects++;
        }
        free(slot->hostData);
        slot->hostData = NULL;
        memset(slot, 0, sizeof(*slot));
        q->head = (q->head + 1u) % PSMF_Q_DEPTH; q->count--;
    }
    return p->audioPcmValid;
}

/* A movie that runs by its updates has ended when its next picture is due and the decoder has given one for
 * every access unit: the second update after the last picture, as pspautotests update.expected and
 * getvideodata.expected ("Video sync better priority") record. */
static void psmf_note_last_picture(SrPsmfPlayer *p) {
    if (!psmf_counts_updates(p) || p->h264 < 0 || !p->displayPtsValid || p->videoDrained ||
        p->pictureUpdates < PSMF_UPDATES_PER_PICTURE || !psmf_video_eos_ready(p)) return;
    SrPsmfProducerStats st;
    sr_psmf_producer_stats(p->producer, &st);
    if (p->videoFramesOut >= st.video_aus) p->videoDrained = 1;
}

/* The stream has given everything it has and nothing decoded is left pending. */
static int psmf_reached_end(SrPsmfPlayer *p) {
    if (p && p->videoState == PSMF_VIDEO_FAILED && !p->audioStreams) return 1;
    if (!p || !p->producer || !sr_psmf_producer_eof(p->producer)) return 0;
    if (!psmf_video_eos_ready(p) || p->q[PSMF_TRACK_AUDIO][PSMF_Q_AU].count) return 0;
    SrPsmfProducerStats st;
    sr_psmf_producer_stats(p->producer, &st);
    if (st.audio_depth) return 0;
    if (p->audioPcmValid) return 0;
    /* Without a video backend the picture can never drain, so end is reported as soon as the
     * stream is consumed -- the same policy the sceMpeg path uses with a blank video output. */
    if (p->h264 >= 0 && !p->videoDrained) return 0;
    return 1;
}
static uint32_t psmf_be16(const uint8_t *p) { return ((uint32_t)p[0] << 8) | p[1]; }
static uint32_t psmf_be32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
/* Copy the selected streams' declared geometry out of the header table.  The reference
 * player resolves width/height/channels from the *chosen* stream entry, not from the first
 * entry in the table, so a movie whose first video stream is not the one Start() asks for
 * still reports the right size. */
static void psmf_select_streams(SrPsmfPlayer *p, uint32_t videoNum, uint32_t audioNum) {
    if (!p) return;
    if (videoNum < p->videoStreams && videoNum < 128u) {
        p->videoWidth = (uint32_t)p->videoStreamDim[videoNum][0] * 16u;
        p->videoHeight = (uint32_t)p->videoStreamDim[videoNum][1] * 16u;
    }
    if (audioNum < p->audioStreams && audioNum < 128u) {
        p->audioChannels = p->audioStreamChannels[audioNum];
    } else {
        p->audioChannels = 0;
    }
}
static int psmf_parse_header(SrPsmfPlayer *p, const uint8_t *h, uint32_t n) {
    if (!p || !h || n < 0x82 || psmf_be32(h) != 0x50534d46u) return 0;
    uint32_t streams = psmf_be16(h + 0x80); if (streams > 128 || 0x82u + streams * 16u > n) return 0;
    p->streamOffset=psmf_be32(h+8); p->streamSize=psmf_be32(h+12);
    p->videoStreams=p->audioStreams=0; p->playerVersion=0;
    memset(p->videoStreamDim,0,sizeof(p->videoStreamDim)); memset(p->audioStreamChannels,0,sizeof(p->audioStreamChannels));
    for (uint32_t i=0;i<streams;i++) { const uint8_t *e=h+0x82u+i*16u;
        if ((e[0]&0xe0u)==0xe0u) {
            if (p->videoStreams<128u) { p->videoStreamDim[p->videoStreams][0]=e[12]; p->videoStreamDim[p->videoStreams][1]=e[13]; }
            p->videoStreams++;
            if(!psmf_be32(e+4)||!psmf_be32(e+8))p->playerVersion=1;
        } else if ((e[0]&0xf0u)==0xb0u || (e[0]&0xf0u)==0xf0u || e[0]==0xbdu) {
            if (p->audioStreams<128u) p->audioStreamChannels[p->audioStreams]=e[14];
            p->audioStreams++;
        } }
    if (!p->videoStreams) return 0;
    psmf_select_streams(p, 0, 0);
    /* 0x54 and 0x5a are the header's first and last presentation timestamps, both six-byte
     * fields read like the PES clock; the stream's total duration is their difference. */
    p->presentationBase = psmf_be_timestamp(h + 0x54);
    p->durationPts = psmf_be_timestamp(h + 0x5a) - p->presentationBase;
    p->currentPts = 0;
    return 1;
}
int mpeg_is_init(void);   /* mpeg.c */
#define NID_SCE_MPEG_INIT 0x682a619bu
#define PSMF_ERR_NOT_YET_INIT 0x80618009u
#define PSMF_ERR_ALREADY_INIT 0x80618005u
static uint32_t h_PsmfCreate(CpuState *s) {
    /* Parameters are checked before a slot is claimed, so a refused create keeps nothing.  A refusal
     * of the parameters over a live control block clears its handle word and gives the old player's
     * decoder and producer back (issue #279).
     *
     * Then, as a PSP does: without sceMpegInit it answers 0x80618009, after the size and the priority
     * (probe case 261, #6094, PSP-3000, boot 406).  A title whose own sceMpeg module runs as guest code has
     * initialised that one, which the host does not see, so it is not refused.  And there is one player
     * at a time: a second create, over the same control block or another one, answers 0x80618005, and
     * the first player lives on (pspautotests tests/video/psmfplayer/create.expected, e37443a6, recorded on
     * a PSP: "Same duplicate" and "Different second").  That refusal leaves the caller's word alone here: over the
     * same control block the word is the first player's handle.  One run saw a PSP clear it (boot 410 of case 261,
     * which does not count as evidence by itself). */
    s_psmf_calls++;
    SrPsmfPlayer *p = psmf_slot(A0, 0);
    if (!A0 || !sr_guest_span_writable(A0, 4u)) {
        fprintf(stderr, "scePsmfPlayerCreate: unwritable handle. PARAM is unmeasured.\n");
        return PSMF_ERR_PARAM;
    }
    if (!A1 || !sr_guest_span_readable(A1, 12u)) return PSMF_ERR_PARAM;
    uint32_t b = MEM_R32(A1), sz = MEM_R32(A1 + 4), pri = MEM_R32(A1 + 8);
    if (!b || sz < PSMF_PLAYER_BUFFER_MIN_BYTES) {
        psmf_player_release(p);
        MEM_W32(A0, 0);
        return PSMF_ERR_BUFSIZE;
    }
    if (pri < PSMF_PLAYER_PRIORITY_MIN || pri >= PSMF_PLAYER_PRIORITY_LIMIT) {
        psmf_player_release(p);
        MEM_W32(A0, 0);
        return PSMF_ERR_PARAM;
    }
    if (!mpeg_is_init() && !hle_import_is_guest_code(NID_SCE_MPEG_INIT)) {
        if (psmf_live_players() == 0) MEM_W32(A0, 0);
        return PSMF_ERR_NOT_YET_INIT;
    }
    if (psmf_live_players() != 0) return PSMF_ERR_ALREADY_INIT;
    p = psmf_slot(A0, 1);
    if (!p) return PSMF_ERR_PARAM;
    p->buffer = b;
    p->bufferSize = sz;
    p->priority = pri;
    p->status = PSMF_STATUS_INIT;
    p->pixelMode = 3;
    p->loopStatus = 1;
    p->videoCodec = PSMF_VIDEO_CODEC_AVC;
    p->audioCodec = PSMF_AUDIO_CODEC_ATRAC3PLUS;
    MEM_W32(A0, A0);
    NK_PORT_EVENT(NK_PORT_PLAYER_CREATED, A0, 0u, NULL);
    sched_delay_current(PSMF_CREATE_DELETE_DELAY_US);
    return 0;
}
static uint32_t h_PsmfDelete(CpuState *s) {
    SrPsmfPlayer *p = psmf_find(A0, 0);
    if (!p) return PSMF_ERR_STATUS;
    psmf_player_release(p);
    psmf_av_final("player_delete");
    MEM_W32(A0, 0);
    sched_delay_current(PSMF_CREATE_DELETE_DELAY_US);
    return 0;
}
/* scePsmfPlayerSetTempBuf(player, buf, size).  pspautotests
 * tests/video/psmfplayer/settempbuf.expected (recorded on a PSP, rev ea71108f; corroborative, not
 * measured by this project): a player still INIT takes the buffer, a deleted player or one whose
 * PSMF is set answers 0x80616001, a size below 0x10000 answers 0x80616008, and the buffer
 * pointer is not checked: NULL and 0xDEADBEEF are both accepted.  The player never reads the
 * buffer here, so nothing is dereferenced. */
static uint32_t h_PsmfSetTempBuf(CpuState *s) {
    SrPsmfPlayer *p = psmf_find(A0, 0);
    if (!p || p->status != PSMF_STATUS_INIT) return PSMF_ERR_STATUS;
    if (A2 < PSMF_TEMP_BUF_MIN_BYTES) return PSMF_ERR_PARAM;
    p->tempBuf = A1;
    p->tempSize = A2;
    return 0;
}
/* scePsmfPlayerSetPsmf and scePsmfPlayerSetPsmfCB open the same file the same way and differ only in
 * whether the caller's callbacks may run during the call (PPSSPP Core/HLE/scePsmf.cpp 3f40ddc8,
 * _PsmfPlayerSetPsmfOffset).  Neither services callbacks here yet: the 3,100 us wait is a plain delay
 * for both. */
static uint32_t psmf_set_psmf(CpuState *s) {
    SrPsmfPlayer *p = psmf_find(A0, 0);
    if (!p || p->status != PSMF_STATUS_INIT) return PSMF_ERR_STATUS;
    if (!A1) return PSMF_ERR_PARAM;
    char path[512];
    if (!guest_cstr(A1, path, sizeof(path))) return PSMF_ERR_PARAM;
    uint32_t lba = 0, sz = 0;
    uint8_t h[2048];
    /* pspautotests tests/video/psmfplayer/setpsmf.expected (e37443a6, recorded on a PSP; issue #5681) has one
     * code for a file that does not exist (its path is on host0:; the missing file on boot 410 of probe case 261
     * too), for a directory and for a file with invalid data, and the player stays INIT. A file too short for a
     * header, one that cannot be read and any file on another device than the disc, which this player does not
     * read, get the same code; those are not recorded. */
    if (iso_lookup(path, &lba, &sz) != 0 || sz < sizeof(h) ||
        iso_read(lba, 0, h, sizeof(h)) != (int)sizeof(h) ||
        !psmf_parse_header(p, h, sizeof(h)))
        return SCE_KERNEL_ERROR_ILLEGAL_ARGUMENT;
    if (p->producer) sr_psmf_producer_close(p->producer);
    p->producer = NULL;
    p->source.lba = lba;
    p->source.size = sz;
    SrPsmfSource source = {psmf_iso_read, p, sz};
    p->producer = sr_psmf_producer_open(&source, p->presentationBase);
    if (!p->producer) return PSMF_ERR_PARAM;
    strncpy(p->path, path, sizeof(p->path) - 1);
    p->fileLba = lba;
    p->fileSize = sz;
    p->readOffset = p->streamOffset;
    movie_caption_header(p->guest, h);
    p->status = PSMF_STATUS_STANDBY;
    p->stoppedAfterStart = 0;
    p->decoderFailureNamed = 0;
    psmf_flush(p);
    psmf_media_reset(p);
    sched_delay_current(PSMF_SET_PSMF_DELAY_US);
    return 0;
}
static uint32_t h_PsmfSetPsmf(CpuState *s){return psmf_set_psmf(s);}
static uint32_t h_PsmfSetPsmfCB(CpuState *s){return psmf_set_psmf(s);}
/* scePsmfPlayerConfigPlayer(player, key, value).  pspautotests
 * tests/video/psmfplayer/configplayer.expected (recorded on a PSP, rev ea71108f; corroborative, not
 * measured by this project): any live player takes it (INIT, STANDBY, PLAYING, FINISHED) and a
 * deleted one answers 0x80616001; a key other than 0 (loop) or 1 (pixel mode) answers
 * 0x80616006; a loop value other than 0 or 1 and a pixel mode outside -1..3 answer 0x80616008;
 * pixel mode -1 gives the 8888 picture (3), and loop 0 keeps the player playing past the end of
 * the stream while loop 1 finishes it. */
static uint32_t h_PsmfConfig(CpuState *s) {
    SrPsmfPlayer *p = psmf_find(A0, 0);
    if (!p) return PSMF_ERR_STATUS;
    if (A1 == 0) {  /* loop */
        if (A2 > 1) return PSMF_ERR_PARAM;
        p->loopStatus = A2;
        return 0;
    }
    if (A1 == 1) {  /* pixel mode; -1 keeps the default, 3 */
        if ((int32_t)A2 < -1 || (int32_t)A2 > 3) return PSMF_ERR_PARAM;
        p->pixelMode = (A2 == (uint32_t)-1) ? 3 : A2;
        return 0;
    }
    return PSMF_ERR_CONFIG;
}
/* scePsmfPlayerStart(player, PsmfPlayerData *data, int initPts): initPts is the third
 * argument (a2). t0 is the fifth EABI argument, which this call never sets. */
static uint32_t h_PsmfStart(CpuState *s) {
    SrPsmfPlayer *p = psmf_find(A0, 0);
    if (!p || p->status == PSMF_STATUS_INIT) return PSMF_ERR_STATUS;
    if (!A1 || !sr_guest_span_readable(A1, PSMF_PLAYER_DATA_BYTES)) return PSMF_ERR_PARAM;
    uint32_t d = A1, vc = MEM_R32(d), vs = MEM_R32(d + 4), ac = MEM_R32(d + 8), as = MEM_R32(d + 12);
    int32_t mode = (int32_t)MEM_R32(d + 16), speed = (int32_t)MEM_R32(d + 20), pts = (int32_t)A2;
    /* pspautotests tests/video/psmfplayer/start.expected (e37443a6, recorded on a PSP; issue #5681): a play mode
     * outside 0..5 answers 0x80616008 (9 on boot 410 of case 261 too), and so do FORWARD and REWIND for a movie without
     * entry points; a movie without sound takes every audio codec and audio stream 1 (that it takes every other stream
     * number is inferred), and with sound the codec has to be 1 or 0xf.  Which of two wrong values a PSP names is not
     * recorded. */
    if (mode < 0 || mode > PSMF_PLAY_MODE_REWIND ||
        (mode >= PSMF_PLAY_MODE_FORWARD && p->playerVersion == PSMF_PLAYER_VERSION_BASIC))
        return PSMF_ERR_PARAM;
    if (vs >= p->videoStreams || (p->audioStreams && as >= p->audioStreams)) return PSMF_ERR_CONFIG;
    if (vc && vc != PSMF_VIDEO_CODEC_AVC) return PSMF_ERR_STREAM;
    /* An audio codec of 1 is the other value the reference player accepts. */
    if (p->audioStreams && ac != 1 && ac != PSMF_AUDIO_CODEC_ATRAC3PLUS) return PSMF_ERR_STREAM;
    if (p->playerVersion == PSMF_PLAYER_VERSION_BASIC && pts != 0) return PSMF_ERR_PARAM;
    p->videoCodec = vc;
    p->videoStreamNum = vs;
    p->audioCodec = ac;
    p->audioStreamNum = as;
    p->playMode = (uint32_t)mode;
    p->modeUpdates = p->modePictures = p->modeAdvances = 0;
    p->playSpeed = (uint32_t)speed;
    p->currentPts = pts;
    p->warmup = 0;
    p->breakRequested = 0;
    psmf_select_streams(p, vs, as);
    psmf_flush(p);
    if (p->producer) {
        if (!sr_psmf_producer_select_streams(p->producer, vs,
                                             p->audioStreams ? as : SR_PSMF_STREAM_NONE))
            return PSMF_ERR_CONFIG;
    }
    psmf_media_reset(p);
    p->status = PSMF_STATUS_PLAYING;
    return 0;
}
/* scePsmfPlayerChangePlayMode(player, playMode, playSpeed): checks and their order follow PPSSPP
 * Core/HLE/scePsmf.cpp (3f40ddc8).  A player that is not playing yet answers INVALID_STATUS, a mode outside
 * PLAY..REWIND (0..5) INVALID_CONFIG, and FORWARD or REWIND on a PSMF without entry points (BASIC player)
 * INVALID_STREAM; only FORWARD and REWIND take the new speed.  The mode itself is what the getters read:
 * PAUSE stops the audio getter and holds the picture, as scePsmfPlayerStart's mode does. */
static uint32_t h_PsmfChangePlayMode(CpuState *s){
    SrPsmfPlayer *p = psmf_find(A0, 0);
    if (!p || p->status < PSMF_STATUS_PLAYING) return PSMF_ERR_STATUS;
    int32_t mode = (int32_t)A1;
    if (mode < 0 || mode > 5) return PSMF_ERR_CONFIG;
    if (mode == PSMF_PLAY_MODE_FORWARD || mode == PSMF_PLAY_MODE_REWIND) {
        if (p->playerVersion == PSMF_PLAYER_VERSION_BASIC) return PSMF_ERR_STREAM;
        p->playSpeed = A2;
    }
    if (psmf_log_on())
        fprintf(stderr, "PSMF_PLAY_MODE: player=0x%08x mode %u -> %d speed=%d\n", A0, p->playMode, mode,
                (int32_t)A2);
    if (p->playMode != (uint32_t)mode) p->modeUpdates = p->modePictures = p->modeAdvances = 0;
    p->playMode = (uint32_t)mode;
    return 0;
}
static uint32_t h_PsmfStop(CpuState *s) {
    SrPsmfPlayer *p = psmf_find(A0, 0);
    if (!p || p->status < PSMF_STATUS_PLAYING) return PSMF_ERR_STATUS;
    p->status = PSMF_STATUS_STANDBY;
    p->stoppedAfterStart = 1;   /* psmf_media_reset below clears displayPtsValid; GetCurrentPts still knows */
    p->breakRequested = 0;
    psmf_flush(p);
    if (p->producer) sr_psmf_producer_reset(p->producer);
    psmf_media_reset(p);
    sched_delay_current(PSMF_STOP_DELAY_US);
    return 0;
}
/* scePsmfPlayerBreak(player).  pspautotests tests/video/psmfplayer/break.expected (recorded on a
 * PSP, rev ea71108f; corroborative, not measured by this project): any live player answers 0 and
 * keeps its status (INIT, STANDBY, PLAYING, FINISHED), a second call too, and a deleted player
 * answers 0x80616001; a playing player goes on delivering later pictures after it. */
static uint32_t h_PsmfBreak(CpuState *s) {
    SrPsmfPlayer *p = psmf_find(A0, 0);
    if (!p) return PSMF_ERR_STATUS;
    p->breakRequested = 1;
    psmf_flush(p);
    return 0;
}
static uint32_t h_PsmfRelease(CpuState *s) {
    SrPsmfPlayer *p = psmf_find(A0, 0);
    if (!p || p->status < PSMF_STATUS_STANDBY) return PSMF_ERR_STATUS;
    p->status = PSMF_STATUS_INIT;
    p->stoppedAfterStart = 0;
    p->fileLba = p->fileSize = p->streamOffset = p->streamSize = 0;
    psmf_flush(p);
    if (p->producer) {
        sr_psmf_producer_close(p->producer);
        p->producer = NULL;
    }
    psmf_media_reset(p);
    return 0;
}
static uint32_t h_PsmfStatus(CpuState *s) {
    SrPsmfPlayer *p = psmf_find(A0, 0);
    return p ? p->status : PSMF_ERR_STATUS;
}
/* scePsmfPlayerGetCurrentPts(player, u32 *pts): the displaypts of the last picture the video getter
 * delivered.  pspautotests video/psmfplayer/getcurrentpts.expected (recorded on a PSP, rev
 * f573fe8c): a player still INIT or deleted is 0x80616001; a player in STANDBY, or playing before
 * its first picture, is 0x8061600c with the output untouched; once a picture was delivered it is 0
 * and writes ONE 32-bit word, the low half of the 64-bit sentinel the test passed in (a first
 * picture at 0 leaves "1337133700000000"), and a finished player reports its last picture (low
 * word 0x8a90f = 567567 there).  The status check comes before the pointer check.  A NULL or
 * unwritable pointer once a picture exists (the hardware run crashes there), and a player that
 * scePsmfPlayerStop returned to STANDBY after playing, are not measured and stop the run by name. */
static uint32_t h_PsmfGetCurrentPts(CpuState *s) {
    SrPsmfPlayer *p = psmf_find(A0, 0);
    if (!p || p->status < PSMF_STATUS_STANDBY) return PSMF_ERR_STATUS;
    /* scePsmfPlayerStop returns a played player to STANDBY and resets the media state, so the
     * stop is keyed on that Stop, not on displayPtsValid, which the reset clears. */
    if (p->status == PSMF_STATUS_STANDBY && p->stoppedAfterStart)
        return hle_unmodelled_stop("scePsmfPlayerGetCurrentPts", "on a player stopped after playing is not measured");
    if (!p->displayPtsValid) return PSMF_ERR_NO_DATA;
    if (!A1 || !sr_guest_span_writable(A1, 4u))
        return hle_unmodelled_stop("scePsmfPlayerGetCurrentPts", "with an unwritable output 0x%08x is not measured", A1);
    MEM_W32(A1, (uint32_t)p->displayPts);
    return 0;
}
/* scePsmfPlayerGetPsmfInfo(player, PsmfInfo *info, u32 *width, u32 *height).  PsmfInfo is five
 * words: lastFrameTs, numVideoStreams, numAudioStreams, numPcmStreams, playerVersion.  Checks and
 * their order follow PPSSPP Core/HLE/scePsmf.cpp (3f40ddc8): an unusable player or info address is
 * refused with ILLEGAL_ADDR before the player is resolved (the PSP itself faults there), then an
 * unknown player or one whose PSMF is not set yet with INVALID_STATUS.  lastFrameTs is the header's
 * total duration less one picture, because the first picture is at 0: pspautotests
 * video/psmfplayer/getpsmfinfo.expected records 567567 for its 570570-tick test.pmf.  The stream
 * table classification (psmf_parse_header) has no LPCM class, so numPcmStreams is 0, which is also
 * what that hardware run reports for both of its files.  The width/height outputs exist only in the
 * 0x03090510 libpsmfplayer build (note_psmfplayer_lib_version): that build writes the video
 * stream's size (stream 0 until Start selects one) to each usable pointer, and every other build
 * keeps the two-argument contract.  LocoRoco 2 sizes its movie from them (#279). */
static uint32_t h_PsmfGetPsmfInfo(CpuState *s) {
    if (!A0 || !sr_guest_span_readable(A0, 4u) || !A1 || !sr_guest_span_writable(A1, 20u))
        return HLE_KERNEL_ERROR_ILLEGAL_ADDR;
    SrPsmfPlayer *p = psmf_find(A0, 0);
    if (!p || p->status < PSMF_STATUS_STANDBY) return PSMF_ERR_STATUS;
    MEM_W32(A1 + 0u, (uint32_t)(p->durationPts - PSMF_VIDEO_PTS_STEP));
    MEM_W32(A1 + 4u, p->videoStreams);
    MEM_W32(A1 + 8u, p->audioStreams);
    MEM_W32(A1 + 12u, 0u);
    MEM_W32(A1 + 16u, p->playerVersion);
    if (s_psmfplayer_lib_version == 0x03090510u) {
        if (A2 && sr_guest_span_writable(A2, 4u)) MEM_W32(A2, p->videoWidth);
        if (A3 && sr_guest_span_writable(A3, 4u)) MEM_W32(A3, p->videoHeight);
    }
    return 0;
}
static uint32_t h_PsmfUpdate(CpuState *s) {
    SrPsmfPlayer *p = psmf_find(A0, 0);
    if (!p || p->status < PSMF_STATUS_PLAYING) return PSMF_ERR_STATUS;
    p->modeUpdates++;
    p->pictureUpdates++;
    psmf_produce(p);
    psmf_video_pump(p);
    psmf_note_last_picture(p);
    if (p->status == PSMF_STATUS_PLAYING && psmf_reached_end(p)) {
        if (p->loopStatus == 0u && p->videoState != PSMF_VIDEO_FAILED) {
            psmf_flush(p);
            if (p->producer) sr_psmf_producer_reset(p->producer);
            psmf_media_reset(p);
        } else {
            p->status = PSMF_STATUS_FINISHED;
            psmf_log_summary(p);
        }
    }
    return 0;
}
/* scePsmfPlayerGetVideoData(player, ScePsmfPlayerVideoData *d): d->frameWidth is the
 * caller's stride in pixels (0 means 512, rounded down to even) and d->displaybuf is the
 * guest buffer the decoded picture is written into; the call fills d->displaypts and returns
 * 0 only when a decoder really produced a frame.  Field layout and error behaviour follow the
 * public PSP player contract. Its initial NO_DATA gate precedes decode, so no decoded picture
 * enters the warm-up-held disposition on this path.
 *
 * Paused, the call succeeds and gives the last picture again (#5639).  pspautotests
 * tests/video/psmfplayer at 49ed32cd5890d3817d18d253fa7ea95b7faa8279 (recorded on a PSP;
 * corroborative, not measured by this project): getvideodata.expected "Paused" returns 0 with the
 * same time and a written buffer, and playmode.expected mode 3 leaves the current time still for
 * 100 calls after one more picture; that one more picture is not reproduced.  A player paused
 * before its first picture still gives that one: unmeasured, and there is nothing to repeat. */
static uint32_t h_PsmfGetVideo(CpuState *s) {
    s_psmf_getvideo++;
    SrPsmfPlayer *p = psmf_find(A0, 0);
    if (!p || p->status < PSMF_STATUS_PLAYING) return PSMF_ERR_STATUS;
    if (!A1 || !sr_guest_span_readable(A1, 12u)) return PSMF_ERR_INVALID_POINTER;
    int32_t bufw = (int32_t)MEM_R32(A1);
    uint32_t displaybuf = MEM_R32(A1 + 4);
    if (bufw < 0) return PSMF_ERR_PRIV_REQUIRED;
    if (bufw != 0 && (uint32_t)bufw < p->videoWidth) return PSMF_ERR_INVALID_VALUE;
    if (p->warmup < (p->audioStreams ? PSMF_WARMUP_FRAMES : PSMF_WARMUP_FRAMES_SILENT)) {
        p->warmup++;
        return PSMF_ERR_NO_DATA;
    }
    p->warmup = PSMF_WARMUP_FRAMES;
    if (!displaybuf || !sr_guest_span_writable_any_view(displaybuf, 4u))
        return PSMF_ERR_INVALID_POINTER;
    const uint32_t stride = bufw == 0 ? 512u : (uint32_t)bufw & ~1u;
    int64_t pts = 0;
    const int counts = psmf_counts_updates(p) && p->displayPtsValid;
    if (counts && (p->status == PSMF_STATUS_FINISHED || p->pictureUpdates == 0u ||
                   p->videoState == PSMF_VIDEO_FAILED)) {
        if (!psmf_picture_again(p, displaybuf, stride, (int)p->pixelMode)) {
            fprintf(stderr, "scePsmfPlayerGetVideoData: cannot repeat the picture. NO_DATA is unmeasured.\n");
            return PSMF_ERR_NO_DATA;
        }
        pts = p->displayPts;
    } else if (counts && p->pictureUpdates > 0u && p->pictureUpdates < PSMF_UPDATES_PER_PICTURE) {
        pts = p->displayPts;   /* an update that brought no new picture: the buffer stays as it is */
    } else if (p->playMode == PSMF_PLAY_MODE_PAUSE && p->displayPtsValid) {
        if (!psmf_picture_again(p, displaybuf, stride, (int)p->pixelMode)) return PSMF_ERR_NO_DATA;
        pts = p->displayPts;
    } else {
        psmf_produce(p);
        psmf_video_pump(p);
        const int taken = psmf_video_take(p, displaybuf, (int)stride, (int)p->pixelMode, &pts);
        if (taken < 0) return PSMF_ERR_NO_DATA;
        if (taken > 0) {
            p->pictureUpdates = 0;
        } else {
            /* Nothing new yet, or no more: a movie that runs by its updates stays on the last one. */
            if (!counts) return PSMF_ERR_NO_DATA;
            pts = p->displayPts;
        }
    }
    sched_delay_current(PSMF_VIDEO_DATA_DELAY_US);
    MEM_W32(A1 + 4, displaybuf);
    MEM_W32(A1 + 8, (uint32_t)pts);
    return 0;
}
/* scePsmfPlayerGetAudioData(player, void *buf): buf receives one decoded ATRAC3+ frame as
 * 2048 stereo s16 samples (the size scePsmfPlayerGetAudioOutSize reports).  Returns 0 only
 * for a real decode; a frame that cannot be decoded yields NO_MORE_DATA, never silence. */
static uint32_t h_PsmfGetAudio(CpuState *s) {
    s_psmf_getaudio++;
    SrPsmfPlayer *p = psmf_find(A0, 0);
    if (!p || p->status < PSMF_STATUS_PLAYING) return PSMF_ERR_STATUS;
    if (!A1 || !sr_guest_span_writable(A1, PSMF_AUDIO_BYTES)) return PSMF_ERR_INVALID_POINTER;
    /* Audio is never handed out ahead of the first pictures the player calls
     * "still warming up", and a paused player produces nothing.  A track that has genuinely run
     * dry reports no-more-data; the reference player's trailing zero fill sits behind an
     * unassigned duration field and is not observable behaviour, so no silence is invented. */
    if (p->warmup < PSMF_WARMUP_FRAMES || p->playMode == PSMF_PLAY_MODE_PAUSE) return PSMF_ERR_NO_DATA;
    psmf_produce(p);
    psmf_video_pump(p);
    if (!psmf_audio_fill(p)) {
        sched_delay_current(PSMF_AUDIO_RETRY_DELAY_US);
        return PSMF_ERR_NO_DATA;
    }
    const uint8_t *src = (const uint8_t *)p->audioPcm;
    for (uint32_t i = 0; i < PSMF_AUDIO_BYTES; i++) MEM_W8(A1 + i, src[i]);
    sr_psmf_producer_media_stage(p->producer, SR_PSMF_AU_AUDIO,
                                 SR_PSMF_MEDIA_DELIVERED);
    psmf_av_delivered(PSMF_AV_AUDIO, A1, PSMF_AUDIO_BYTES, p->audioPcmPts, p->audioPcmPtsValid);
    p->audioDisplayPts = p->audioPcmPts;
    p->audioDisplayPtsValid = p->audioPcmPtsValid;
    p->audioPcmValid = 0;
    p->audioPcmSampleCount = 0;
    p->audioBlocksOut++;
    sched_delay_current(PSMF_AUDIO_DATA_DELAY_US);
    return 0;
}
/* scePsmfPlayerGetAudioOutSize: one GetAudioData frame, PSMF_AUDIO_BYTES (8192). */
static uint32_t h_PsmfAudioOutSize(CpuState *s) {
    return psmf_find(A0, 0) ? PSMF_AUDIO_BYTES : PSMF_ERR_STATUS;
}
/* ---- sceMpeg (PSMF video): faithful port in src/rt/mpeg.c (from PPSSPP) ----
 * These thin wrappers marshal MIPS args to the ported mpeg_* functions. The port implements the
 * real PSMF analysis, ring-buffer accounting, handle/context creation, stream registration, and
 * AU getters with timestamp progression + end-of-stream, so the movie playback loop runs and
 * completes exactly as on PPSSPP. AVC video goes through the backend-neutral decoder seam
 * (sr_h264.h): the project-authored PSMF producer forms the access units, and the registry in
 * h264_null.c picks the build's decoder, Media Foundation (h264_mf.c) on Windows or the vendored
 * FFmpeg H.264 subset (h264_ffmpeg.c, the H264_FFMPEG=1 default elsewhere). A build with
 * neither fails closed. Nothing here depends on which backend decodes. sceMpegAtracDecode
 * decodes the held ATRAC3+ frame through atrac3p_bridge into the guest's 8192-byte block and
 * advances the audio clock (mpeg_atrac_decode in mpeg.c).
 *
 * The executable HLE harness (SR_HLE_THREAD_SELFTEST) does not link mpeg.c: its own
 * tests/native/hle_thread_selftest.c defines mpeg_init, mpeg_finish, mpeg_create and
 * mpeg_delete for its interrupt-context check of sceMpegCreate. That build compiles only
 * the wrappers over those four, so it never refers to a function it does not link; the
 * rest of the family, and the registrations that use it, are left out of it. */
uint32_t mpeg_init(void);
uint32_t mpeg_create(uint32_t mpegAddr, uint32_t dataPtr, uint32_t size, uint32_t ringAddr, uint32_t frameWidth, uint32_t mode, uint32_t ddrTop);
uint32_t mpeg_delete(uint32_t mpegAddr);
#ifndef SR_HLE_THREAD_SELFTEST
uint32_t mpeg_ringbuffer_query_mem_size(uint32_t packets);
uint32_t mpeg_ringbuffer_query_pack_num(uint32_t mem_size);
uint32_t mpeg_avc_query_ycbcr_size(uint32_t mpegAddr, uint32_t mode, uint32_t width, uint32_t height, uint32_t resultAddr);
uint32_t mpeg_avc_init_ycbcr(uint32_t mpegAddr, uint32_t mode, uint32_t width, uint32_t height, uint32_t buf);
uint32_t mpeg_avc_decode_mode(uint32_t mpegAddr, uint32_t modeAddr);
uint32_t mpeg_avc_decode_ycbcr(uint32_t mpegAddr, uint32_t auAddr, uint32_t buf, uint32_t initAddr);
uint32_t mpeg_avc_decode_stop_ycbcr(uint32_t mpegAddr, uint32_t buf, uint32_t statusAddr);
uint32_t mpeg_avc_copy_ycbcr(uint32_t mpegAddr, uint32_t dst, uint32_t src);
uint32_t mpeg_avc_csc(uint32_t mpegAddr, uint32_t buf, uint32_t rangeAddr, uint32_t frameWidth, uint32_t dest);
uint32_t mpeg_query_pcm_es_size(uint32_t mpegAddr, uint32_t esSizeAddr, uint32_t outSizeAddr);
uint32_t mpeg_get_pcm_au(uint32_t mpegAddr, uint32_t sid, uint32_t auAddr, uint32_t attrAddr);
uint32_t mpeg_change_get_au_mode(uint32_t mpegAddr, uint32_t sid, uint32_t mode);
uint32_t mpeg_ringbuffer_construct(uint32_t ring, uint32_t numPackets, uint32_t data, uint32_t size, uint32_t cbAddr, uint32_t cbArg);
uint32_t mpeg_query_stream_offset(uint32_t mpegAddr, uint32_t bufferAddr, uint32_t offsetAddr);
uint32_t mpeg_query_stream_size(uint32_t bufferAddr, uint32_t sizeAddr);
uint32_t mpeg_regist_stream(uint32_t mpegAddr, uint32_t streamType, uint32_t streamNum);
uint32_t mpeg_unregist_stream(uint32_t mpegAddr, uint32_t sid);
uint32_t mpeg_ringbuffer_available_size(uint32_t ring);
uint32_t mpeg_ringbuffer_put(CpuState *s, uint32_t ring, uint32_t numPackets, uint32_t available);
uint32_t mpeg_get_avc_au(uint32_t mpegAddr, uint32_t sid, uint32_t auAddr, uint32_t attrAddr);
uint32_t mpeg_get_atrac_au(uint32_t mpegAddr, uint32_t sid, uint32_t auAddr, uint32_t attrAddr);
uint32_t mpeg_avc_decode(uint32_t mpegAddr, uint32_t auAddr, uint32_t frameWidth, uint32_t bufferAddr, uint32_t initAddr);
uint32_t mpeg_atrac_decode(uint32_t mpegAddr, uint32_t auAddr, uint32_t bufferAddr, uint32_t init);
uint32_t mpeg_avc_decode_stop(uint32_t mpegAddr, uint32_t frameWidth, uint32_t bufferAddr, uint32_t statusAddr);
uint32_t mpeg_avc_decode_detail(uint32_t mpegAddr, uint32_t detailAddr);
uint32_t mpeg_malloc_avc_es_buf(uint32_t mpegAddr);
uint32_t mpeg_free_avc_es_buf(uint32_t mpegAddr, uint32_t esBuf);
uint32_t mpeg_init_au(uint32_t mpegAddr, uint32_t esBuffer, uint32_t auAddr);
uint32_t mpeg_query_atrac_es_size(uint32_t mpegAddr, uint32_t esSizeAddr, uint32_t outSizeAddr);
uint32_t mpeg_query_userdata_es_size(uint32_t mpegAddr, uint32_t esSizeAddr, uint32_t outSizeAddr);
uint32_t mpeg_get_userdata_au(uint32_t mpegAddr, uint32_t sid, uint32_t auAddr, uint32_t resultAddr);
uint32_t mpeg_flush_all_stream(uint32_t mpegAddr);
uint32_t mpeg_flush_stream(uint32_t mpegAddr, uint32_t sid);
uint32_t mpeg_avc_decode_flush(uint32_t mpegAddr);
#endif


static uint32_t h_MpegInit(CpuState *s) { (void)s; return mpeg_init(); }
static uint32_t h_MpegFinish(CpuState *s) { (void)s; return mpeg_finish(); }
#ifndef SR_HLE_THREAD_SELFTEST
/* sceMpegQueryMemSize() takes no args and RETURNS the context size in v0 (PPSSPP MpegRequiredMem:
 * 0x10000 for lib version >= 0x0105, which ACX uses). The earlier wrapper wrote it to a pointer and
 * returned 0, so the game allocated a 0-byte mpeg buffer and sceMpegCreate failed with NO_MEMORY. */
static uint32_t h_MpegQueryMemSize(CpuState *s) { (void)s; return 0x10000u; }
#endif
/* sceMpegCreate refuses an interrupt handler with 0x80618008 and creates nothing: measured by
 * pspautotests tests/intr/delays (delays.expected:24, with valid arguments). PPSSPP 177244863 added
 * the same check, first, and names the value SCE_MPEG_ERROR_IN_INTERRUPT; that name is not from
 * the SDK. Its order against the argument checks is not measured. */
#define SCE_MPEG_ERROR_IN_INTERRUPT 0x80618008u
static uint32_t h_MpegCreate(CpuState *s) {
    if (sched_is_intr_context()) return SCE_MPEG_ERROR_IN_INTERRUPT;
    uint32_t r = mpeg_create(A0, A1, A2, A3, stack_arg(s, 0), stack_arg(s, 1), stack_arg(s, 2));
    if (getenv("SR_MPEGLOG")) fprintf(stderr, "MpegCreate mpegAddr=0x%x data=0x%x size=0x%x ring=0x%x fw=%u -> 0x%x\n",
        A0, A1, A2, A3, stack_arg(s,0), r);
    return r;
}
static uint32_t h_MpegDelete(CpuState *s) { return mpeg_delete(A0); }
#ifndef SR_HLE_THREAD_SELFTEST
static uint32_t h_MpegMallocAvcEsBuf(CpuState *s) { return mpeg_malloc_avc_es_buf(A0); }
static uint32_t h_MpegFreeAvcEsBuf(CpuState *s) { return mpeg_free_avc_es_buf(A0, A1); }
static uint32_t h_MpegInitAu(CpuState *s) { return mpeg_init_au(A0, A1, A2); }
static uint32_t h_MpegQueryAtracEsSize(CpuState *s) { return mpeg_query_atrac_es_size(A0, A1, A2); }
static uint32_t h_MpegRingbufferQueryMemSize(CpuState *s) { return mpeg_ringbuffer_query_mem_size(A0); }
static uint32_t h_MpegRingbufferQueryPackNum(CpuState *s) { return mpeg_ringbuffer_query_pack_num(A0); }
static uint32_t h_MpegAvcQueryYCbCrSize(CpuState *s) { return mpeg_avc_query_ycbcr_size(A0, A1, A2, A3, stack_arg(s, 0)); }
static uint32_t h_MpegAvcInitYCbCr(CpuState *s) { return mpeg_avc_init_ycbcr(A0, A1, A2, A3, stack_arg(s, 0)); }
static uint32_t h_MpegAvcDecodeMode(CpuState *s) { return mpeg_avc_decode_mode(A0, A1); }
/* Same decode latency (and guaranteed yield) as sceMpegAvcDecode. */
static uint32_t h_MpegAvcDecodeYCbCr(CpuState *s) {
    uint32_t r = mpeg_avc_decode_ycbcr(A0, A1, A2, A3);
    sched_delay_current(5400);
    return r;
}
static uint32_t h_MpegAvcDecodeStopYCbCr(CpuState *s) { return mpeg_avc_decode_stop_ycbcr(A0, A1, A2); }
static uint32_t h_MpegAvcCopyYCbCr(CpuState *s) { return mpeg_avc_copy_ycbcr(A0, A1, A2); }
static uint32_t h_MpegAvcCsc(CpuState *s) { return mpeg_avc_csc(A0, A1, A2, A3, stack_arg(s, 0)); }
static uint32_t h_MpegQueryPcmEsSize(CpuState *s) { return mpeg_query_pcm_es_size(A0, A1, A2); }
static uint32_t h_MpegGetPcmAu(CpuState *s) { return mpeg_get_pcm_au(A0, A1, A2, A3); }
static uint32_t h_MpegQueryUserdataEsSize(CpuState *s) { return mpeg_query_userdata_es_size(A0, A1, A2); }
static uint32_t h_MpegGetUserdataAu(CpuState *s) { return mpeg_get_userdata_au(A0, A1, A2, A3); }
static uint32_t h_MpegChangeGetAuMode(CpuState *s) { return mpeg_change_get_au_mode(A0, A1, A2); }
static uint32_t h_MpegRingbufferConstruct(CpuState *s) { return mpeg_ringbuffer_construct(A0, A1, A2, A3, stack_arg(s, 0), stack_arg(s, 1)); }
static uint32_t h_MpegRingbufferAvailable(CpuState *s) { return mpeg_ringbuffer_available_size(A0); }
static uint32_t h_MpegRingbufferPut(CpuState *s) { return mpeg_ringbuffer_put(s, A0, A1, A2); }
static uint32_t h_MpegRegistStream(CpuState *s) { return mpeg_regist_stream(A0, A1, A2); }
static uint32_t h_MpegUnRegistStream(CpuState *s) { return mpeg_unregist_stream(A0, A1); }
static uint32_t h_MpegQueryStreamOffset(CpuState *s) { return mpeg_query_stream_offset(A0, A1, A2); }
static uint32_t h_MpegQueryStreamSize(CpuState *s) {
    /* analyze reads through the six-byte timestamp at 0x5a. */
    if ((A0 && !sr_guest_span_readable(A0, 0x60u)) || (A1 && !sr_guest_span_writable_any_view(A1, 4u)))
        return hle_unmodelled_stop("sceMpegQueryStreamSize", "unmapped header or size word");
    return mpeg_query_stream_size(A0, A1);
}
/* PPSSPP returns these via hleDelayResult so the playback thread yields (it does not busy-poll the
 * ring). Mirror that: delay the calling thread a frame-ish, longer when there is no data yet, so the
 * feeder/display threads run and the movie paces instead of hanging the scheduler. */
static uint32_t h_MpegGetAvcAu(CpuState *s) {
    uint32_t r = mpeg_get_avc_au(A0, A1, A2, A3);
    sched_delay_current(r == 0x80618001u ? 8000u : 3000u);
    return r;
}
static uint32_t h_MpegGetAtracAu(CpuState *s) {
    uint32_t r = mpeg_get_atrac_au(A0, A1, A2, A3);
    sched_delay_current(r == 0x80618001u ? 8000u : 3000u);
    return r;
}
/* PPSSPP charges real decode latency (sceMpeg.cpp: avcDecodeDelayMs=5400, atracDecodeDelayMs=3000,
 * passed to hleDelayResult in microseconds). Besides pacing, the delay is a guaranteed yield. */
static uint32_t h_MpegAvcDecode(CpuState *s) {
    uint32_t r = mpeg_avc_decode(A0, A1, A2, A3, stack_arg(s, 0));
    sched_delay_current(5400);
    return r;
}
static uint32_t h_MpegAtracDecode(CpuState *s) {
    uint32_t r = mpeg_atrac_decode(A0, A1, A2, A3);
    sched_delay_current(3000);
    return r;
}
static uint32_t h_MpegAvcDecodeStop(CpuState *s) { return mpeg_avc_decode_stop(A0, A1, A2, A3); }
static uint32_t h_MpegAvcDecodeDetail(CpuState *s) { return mpeg_avc_decode_detail(A0, A1); }
#endif
/* sceMpegRingbufferDestruct(ring): drain a constructed ring buffer. The ring
 * layout is owned by src/rt/mpeg.c (RB_* field offsets); mpeg.c is not linked
 * into the executable HLE harness, so the harness-visible handler carries the
 * counter reset here against the same offsets. Only the queue accounting is
 * reset -- packetsRead/packetsWritePos/packetsAvail to zero, which is exactly
 * "reset counters, clear queued packets": the packet capacity, data span and
 * fill callback stay constructed, and the host movie progress (fedPackets)
 * is untouched. Whether firmware also detaches the ring or zeroes the
 * descriptor is UNMEASURED here. A null or partially-mapped descriptor is
 * refused with the same bad-ring code mpeg_ringbuffer_construct uses. */
#define MPEG_RB_BYTES 48u
#define MPEG_RB_PACKETS_READ 4u
#define MPEG_RB_PACKETS_WRITE_POS 8u
#define MPEG_RB_PACKETS_AVAIL 12u
static uint32_t h_MpegRingbufferDestruct(CpuState *s) {
    uint32_t ring = A0;
    if (!ring || !sr_guest_span_writable(ring, MPEG_RB_BYTES)) return 0x80020003u;
    MEM_W32(ring + MPEG_RB_PACKETS_READ, 0u);
    MEM_W32(ring + MPEG_RB_PACKETS_WRITE_POS, 0u);
    MEM_W32(ring + MPEG_RB_PACKETS_AVAIL, 0u);
    return 0;
}

/* sceMpegFlushAllStream(mpeg): flush and reset stream packets for an MPEG stream.
 * Public behaviour reference: PSPSDK pspmpeg.h and PPSSPP Core/HLE/sceMpeg.cpp.
 * mpeg.c resets the ring buffer counters (packetsRead, packetsWritePos, packetsAvail) of the
 * context's own ring and starts its demuxes over; it alone knows the ring, and a handle no
 * context has is refused with -1, as sceMpegAvcDecodeFlush refuses it.  A null or unreadable
 * descriptor is refused with the neighbouring bad-address code.  In the executable HLE harness
 * mpeg.c is not linked, so the handler only checks the descriptor there. */
static uint32_t h_MpegFlushAllStream(CpuState *s) {
    uint32_t mpegAddr = A0;
    if (!mpegAddr || !sr_guest_span_readable(mpegAddr, 4u)) return 0x80020003u;
#ifndef SR_HLE_THREAD_SELFTEST
    return mpeg_flush_all_stream(mpegAddr);   /* -1 for a handle no context has */
#else
    return 0;
#endif
}

/* sceMpegFlushStream(mpeg, stream): validates the context and the stream id (the value
 * sceMpegRegistStream returned) and returns 0, following PPSSPP (caa91b54, Core/HLE/sceMpeg.cpp),
 * whose handler does no flush.  What a PSP discards is unmeasured; the stream and ring state stay
 * as they are (sceMpegFlushAllStream clears them).  The descriptor check matches
 * sceMpegFlushAllStream.  In the executable HLE harness mpeg.c is not linked, so the handler only
 * checks the descriptor there. */
static uint32_t h_MpegFlushStream(CpuState *s) {
    uint32_t mpegAddr = A0;
    if (!mpegAddr || !sr_guest_span_readable(mpegAddr, 4u)) return 0x80020003u;
#ifndef SR_HLE_THREAD_SELFTEST
    return mpeg_flush_stream(mpegAddr, A1);
#else
    return 0;
#endif
}

/* sceMpegAvcDecodeFlush(mpeg): flush the video decoder's pending state (the AVC timestamp).
 * The ring is left alone: PPSSPP's handler (a2001917, Core/HLE/sceMpeg.cpp) does not touch it,
 * only sceMpegFlushAllStream clears its counters, and a guest PSMF player calls this on entering
 * its decode state with the whole movie already in the ring, then reads the ring's free space
 * (#286). The decoder drops the picture it owes and starts over (PSP-HLE-323, boot 538;
 * mpeg_avc_decode_flush). */
static uint32_t h_MpegAvcDecodeFlush(CpuState *s) {
    uint32_t mpegAddr = A0;
    if (!mpegAddr || !sr_guest_span_readable(mpegAddr, 4u)) return 0x80020003u;
#ifndef SR_HLE_THREAD_SELFTEST
    return mpeg_avc_decode_flush(mpegAddr);   /* -1 for a handle no context has */
#else
    return 0;
#endif
}
/* ---- sceMp4 lifecycle (PPSSPP-derived, not PSP-measured) ----
 * derived-translated from PPSSPP commit 22ceb12c0afa96a801a48feb4f9f69bcbb986d19
 * (Core/HLE/sceMp4.cpp, sceMp4Init and sceMp4Finish, GPL-2.0-or-later,
 * Copyright (c) 2012- PPSSPP Project and contributors).
 * Cross-checked against JPCSP commit 00ac4d6daedd89c0492093ae83fb0d3d819af414
 * (src/jpcsp/HLE/modules/sceMp4.java, sceMp4Init / sceMp4Finish, GPL-3.0-or-later):
 * PPSSPP takes void and JPCSP takes (boolean unk1, boolean unk2) without rejecting
 * values, and both return 0.
 * Only lifecycle init/finish state is tracked here; other sceMp4* demux/decode NIDs
 * remain unregistered visible stops (full sceMp4 playback belongs to firmware LLE
 * #4143 or PSP-measured work). */
static int s_mp4_inited = 0;
static int s_mp4_init_noted = 0;
static int s_mp4_finish_noted = 0;

static void mp4_note_first_use(int *noted, const char *api) {
    if (*noted) return;
    *noted = 1;
    fprintf(stderr, "HLE: PPSSPP-derived, not PSP-measured: %s (hrydgard/ppsspp 22ceb12c0afa, "
                    "Core/HLE/sceMp4.cpp)\n", api);
}

/* PPSSPP-derived, not PSP-measured (hrydgard/ppsspp 22ceb12c0afa, Core/HLE/sceMp4.cpp). */
static uint32_t h_Mp4Init(CpuState *s) {
    (void)s;
    mp4_note_first_use(&s_mp4_init_noted, "sceMp4Init");
    s_mp4_inited = 1;
    return 0;
}

/* PPSSPP-derived, not PSP-measured (hrydgard/ppsspp 22ceb12c0afa, Core/HLE/sceMp4.cpp). */
static uint32_t h_Mp4Finish(CpuState *s) {
    (void)s;
    mp4_note_first_use(&s_mp4_finish_noted, "sceMp4Finish");
    s_mp4_inited = 0;
    return 0;
}

void hle_mp4_guest_reset(void) {
    s_mp4_inited = 0;
}

#ifdef SR_HLE_THREAD_SELFTEST
void sr_hle_test_mp4_reset(void) {
    s_mp4_inited = 0;
    s_mp4_init_noted = 0;
    s_mp4_finish_noted = 0;
}

int sr_hle_test_mp4_is_inited(void) {
    return s_mp4_inited;
}
#endif

/* sceJpeg, pspautotests tests/jpeg (59f23c04). Delete releases the slot
 * but RGB decode still uses its pitch and height, even after Finish. */
static struct {
    int initialized, created;
    int32_t width, height;
    int csc_noted[3];
} jpeg;

int sr_jpeg_initialized(void) {
    return jpeg.initialized;
}

void hle_jpeg_guest_reset(void) {
    memset(&jpeg, 0, sizeof(jpeg));
}

static uint32_t jpeg_error(uint32_t code, const char *why) {
    fprintf(stderr, "%s: %s (0x%08x)\n", hle_import_name(sr_import_nid), why, code);
    return code;
}

static uint32_t h_JpegInitMJpeg(CpuState *s) {
    (void)s;
    if (jpeg.initialized) return jpeg_error(0x80650042, "already initialized");
    jpeg.initialized = 1;
    return 0;
}

static uint32_t h_JpegFinishMJpeg(CpuState *s) {
    (void)s;
    if (!jpeg.initialized || jpeg.created) return jpeg_error(0x80650039, "cannot finish");
    jpeg.initialized = 0;
    return 0;
}

static uint32_t h_JpegCreateMJpeg(CpuState *s) {
    if (!jpeg.initialized || jpeg.created) return jpeg_error(0x80650039, "cannot create");
    if ((int32_t)A0 > 1024) return jpeg_error(0x80650020, "width exceeds 1024");
    jpeg.created = 1;
    jpeg.width = (int32_t)A0;
    jpeg.height = (int32_t)A1;
    return 0;
}

static uint32_t h_JpegDeleteMJpeg(CpuState *s) {
    (void)s;
    if (!jpeg.created) return jpeg_error(0x80650039, "no frame to delete");
    jpeg.created = 0;
    return 0;
}

static unsigned jpeg_clip(int v) {
    return v < 0 ? 0 : v > 255 ? 255 : (unsigned)v;
}

/* Full-range JFIF conversion. csc.expected and mjpegcsc.expected differ
 * at the chroma endpoints. The PSP leaves the high byte clear. */
static void jpeg_rgb(uint32_t dst, const uint8_t *src, unsigned w, unsigned h,
                     unsigned stride, unsigned sx, unsigned sy, unsigned fmt, int mj) {
    unsigned cw = (w+sx-1)/sx, ch = (h+sy-1)/sy;
    for (unsigned y = 0; y < h; y++)
        for (unsigned x = 0; x < w; x++) {
            unsigned i = w*h + y/sy*cw + x/sx;
            int l = src ? src[y*w+x] : 0;
            int u = src ? src[i] : 0, v = src ? src[i+cw*ch] : 0;
            if (mj) {
                if (!u) u = 1;
                if (!v) v = 1;
                if (v == 255) v = 254;
            }
            u -= 128;
            v -= 128;
            int base = l * 65536 + 32768;
            unsigned r = jpeg_clip((base + 91881*v) / 65536);
            unsigned g = jpeg_clip((base - 22554*u - 46802*v) / 65536);
            unsigned b = jpeg_clip((base + 116130*u) / 65536);
            unsigned pos = y*stride + x;
            if (fmt == 3) {
                MEM_W32(dst + pos*4, r | g<<8 | b<<16);
            } else {
                unsigned pixel = fmt == 0 ? (r>>3) | (g>>2)<<5 | (b>>3)<<11 :
                                 fmt == 1 ? (r>>3) | (g>>3)<<5 | (b>>3)<<10 | 0x8000 :
                                            (r>>4) | (g>>4)<<4 | (b>>4)<<8 | 0xf000;
                MEM_W16(dst + pos*2, pixel);
            }
        }
}

static uint32_t h_JpegCsc(CpuState *s) {
    unsigned w = A2 >> 16, h = A2 & 65535, stride = A3;
    unsigned sx = 2, sy = 2, fmt = 3;
    int mj = sr_import_nid != 0x67f0ed84;
    if (mj) {
        if (!jpeg.initialized) return jpeg_error(0x80000001, "not initialized");
        if (w > 720 || h > 480 || (int32_t)stride > 1024)
            return jpeg_error(0x80650020, "unsupported dimensions or pitch");
        if (!A0) return jpeg_error(0x80000103, "null output");
        /* xerpi, sceJpegMJpegCscWithColorOption (u846zvbK), display
         * format in argument five. No PSP recording of the option bits. */
        if (sr_import_nid == 0xa06a75c4) {
            fmt = stack_arg(s, 0);
            if (fmt > 3) return hle_unmodelled_stop("sceJpegMJpegCscWithColorOption",
                                                     "unknown option 0x%x", fmt);
        }
        if ((int32_t)stride < 0) stride &= 1023;
    } else {
        if (!A0 || !A1) return jpeg_error(0x80650051, "null buffer");
        unsigned color = stack_arg(s, 0) & 0xfffff;
        if (color != 0x20202 && color != 0x20201 && color != 0x20101)
            return jpeg_error(0x80650013, "unsupported sampling");
        sx = (color >> 8) & 255;
        sy = color & 255;
        if (stride == 0x80000000) stride = 0;
    }
    /* A PSP writes pixels here too: sceJpegMJpegCsc answers 0 and 5,056 bytes changed (mjpegcsc.expected,
     * "Zero width"), with no record of which pixels. The other two calls have no recording of it. */
    if (!w) return hle_unmodelled_stop(hle_import_name(sr_import_nid), "zero width");
    unsigned rows = h ? h : 1;
    uint64_t bytes = (uint64_t)w*rows + 2ull*((w+sx-1)/sx)*((rows+sy-1)/sy);
    if (bytes > UINT32_MAX || !sr_guest_rect_writable(A0, 0, 0, stride, w, rows,
                                                      fmt == 3 ? 4 : 2, NULL) ||
        (A1 && !sr_guest_span_readable_current(A1, (uint32_t)bytes)))
        return jpeg_error(0x80000023, "invalid conversion span");
    /* The recordings give write extents, not a layout for the extra pixels. */
    unsigned variant = !mj ? 0 : sr_import_nid == 0x04b5ae02 ? 1 : 2;
    if (!jpeg.csc_noted[variant]) {
        fprintf(stderr, "%s: using planar conversion. PSP edge writes may differ.\n",
                hle_import_name(sr_import_nid));
        jpeg.csc_noted[variant] = 1;
    }
    jpeg_rgb(A0, A1 ? SR_HOST(A1) : NULL, w, rows, stride, sx, sy, fmt, mj);
    if (!mj && !h) return jpeg_error(UINT32_MAX, "zero height");
    return 0;
}

/* All recorded DHT modes accept the same self-contained JPEG. Validate
 * the entropy data before publishing even the first row or colour word. */
static uint32_t h_JpegDecode(CpuState *s) {
    int info = sr_import_nid == 0x8f2bb012;
    int planar = sr_import_nid == 0x91eed83c || sr_import_nid == 0x227662d7;
    if (!A0) return jpeg_error(sr_import_nid == 0x91eed83c ? 0x80650051 : 0x80650023, "null input");
    if (!A1) return jpeg_error(0x80650004, "empty span");
    if (!sr_guest_span_readable_current(A0, A1)) return jpeg_error(0x80000023, "invalid input span");
    const uint8_t *data = SR_HOST(A0);
    if (A1 < 2 || data[0] != 255 || data[1] != 216) return jpeg_error(0x80650023, "missing SOI");
    NkJpeg im;
    switch (nk_jpeg_decode(data, A1, &im, NULL, 0)) {
    case NK_JPEG_OK: break;
    case NK_JPEG_SAMPLING: return jpeg_error(0x80650016, "requires YCbCr 4:2:0");
    case NK_JPEG_SIZE: return jpeg_error(0x80650020, "invalid dimensions");
    case NK_JPEG_PROGRESSIVE: return jpeg_error(0x80650004, "progressive JPEG");
    case NK_JPEG_PRECISION: return jpeg_error(0x80650004, "12-bit or other non-8-bit JPEG");
    case NK_JPEG_UNSUPPORTED: return jpeg_error(0x80650004, "unsupported JPEG marker");
    default: return jpeg_error(0x80650004, "damaged baseline JPEG");
    }
    if (info) {
        if (A2 && !sr_guest_span_writable(A2, 4)) return jpeg_error(0x80000023, "invalid info word");
        if (A2) MEM_W32(A2, 0x20202);
        return im.bytes;
    }
    if (planar) {
        if ((int32_t)A3 < 0) return jpeg_error(0x80000023, "negative capacity");
        if (A3 < im.bytes) return jpeg_error(0x80650041, "short YCbCr buffer");
        if (!A2 && sr_import_nid == 0x227662d7) return jpeg_error(0x80650010, "null output");
        if (A2 && !sr_guest_span_writable(A2, A3)) return jpeg_error(0x80000023, "invalid output span");
    } else {
        if (jpeg.width < (int)im.width || jpeg.height < (int)im.height)
            return jpeg_error(0x80650020, "frame too small");
        if (!jpeg.initialized) return jpeg_error(0x80000001, "not initialized");
        if (!A2 || !sr_guest_rect_writable(A2, 0, 0, jpeg.width, im.width, im.height, 4, NULL))
            return jpeg_error(0x80000103, "invalid RGB output");
    }
    uint8_t *buf = malloc(im.bytes);
    if (!buf) return hle_unmodelled_stop(hle_import_name(sr_import_nid), "out of JPEG memory");
    uint32_t result = im.width << 16 | im.height;
    NkJpeg decoded;
    if (nk_jpeg_decode(data, A1, &decoded, buf, im.bytes) != NK_JPEG_OK ||
        decoded.width != im.width || decoded.height != im.height)
        result = jpeg_error(0x80650004, "decode failed");
    else if (!planar)
        jpeg_rgb(A2, buf, im.width, im.height, jpeg.width, 2, 2, 3, 1);
    else if (!A2)
        fprintf(stderr, "sceJpegDecodeMJpegYCbCr: null destination, PSP stray writes not modelled\n");
    else if (!sr_guest_copy_out(A2, buf, im.bytes))
        result = jpeg_error(0x80000023, "YCbCr write failed");
    free(buf);
    return result;
}

static uint32_t h_JpegUnknown(CpuState *s) {
    (void)s;
    return hle_unmodelled_stop(hle_import_name(sr_import_nid), "no recorded JPEG contract");
}

void hle_register_mpeg_shared_handlers(void) {
    sr_hle_register(0xac9e70e6u, "sceJpegInitMJpeg", h_JpegInitMJpeg);
    sr_hle_register(0x7d2f3d7fu, "sceJpegFinishMJpeg", h_JpegFinishMJpeg);
    sr_hle_register(0x9d47469cu, "sceJpegCreateMJpeg", h_JpegCreateMJpeg);
    sr_hle_register(0x48b602b7u, "sceJpegDeleteMJpeg", h_JpegDeleteMJpeg);
    sr_hle_register(0x8f2bb012u, "sceJpegGetOutputInfo", h_JpegDecode);
    sr_hle_register(0x04b93cefu, "sceJpegDecodeMJpeg", h_JpegDecode);
    sr_hle_register(0x64b6f978u, "sceJpegDecodeMJpegSuccessively", h_JpegDecode);
    sr_hle_register(0x91eed83cu, "sceJpegDecodeMJpegYCbCr", h_JpegDecode);
    sr_hle_register(0x227662d7u, "sceJpegDecodeMJpegYCbCrSuccessively", h_JpegDecode);
    sr_hle_register(0x67f0ed84u, "sceJpegCsc", h_JpegCsc);
    sr_hle_register(0x04b5ae02u, "sceJpegMJpegCsc", h_JpegCsc);
    sr_hle_register(0xa06a75c4u, "sceJpegMJpegCscWithColorOption", h_JpegCsc);
    sr_hle_register(0x0425b986u, "sceJpegDecompressAllImage", h_JpegUnknown);
    sr_hle_register(0x9b36444cu, "sceJpeg_9B36444C", h_JpegUnknown);

    /* MPEG flush/destruct family: shared between selftest harness and production. */
    sr_hle_register(0x13407f13, "sceMpegRingbufferDestruct", h_MpegRingbufferDestruct);
    sr_hle_register(0x707b7629, "sceMpegFlushAllStream", h_MpegFlushAllStream);
    sr_hle_register(0x500f0429, "sceMpegFlushStream", h_MpegFlushStream);
    sr_hle_register(0x4571cc64, "sceMpegAvcDecodeFlush", h_MpegAvcDecodeFlush);
    /* sceMp4 lifecycle init/finish: shared between selftest harness and production. */
    sr_hle_register(0x68651cbcu, "sceMp4Init", h_Mp4Init);
    sr_hle_register(0x9042b257u, "sceMp4Finish", h_Mp4Finish);
}

#ifndef SR_HLE_THREAD_SELFTEST
/* These YCbCr handlers are registered by the focused media fixture and by the full registry,
 * so the fixture reaches the same production argument marshalling through sr_syscall(). */
/* One definition for both registry branches, so the media fixture reaches mpeg_avc_decode (the
 * movie frame writer behind the VRAM mirrors, #1049) through the production handler. */
void hle_register_mpeg_avc_decode_handler(void) {
    sr_hle_register(0x0e3c2e9d, "sceMpegAvcDecode", h_MpegAvcDecode);
    sr_hle_register(0x0f6c18d7, "sceMpegAvcDecodeDetail", h_MpegAvcDecodeDetail);
}

void hle_register_mpeg_userdata_handlers(void) {
    sr_hle_register(0xc45c99cc, "sceMpegQueryUserdataEsSize", h_MpegQueryUserdataEsSize);
    sr_hle_register(0x01977054, "sceMpegGetUserdataAu", h_MpegGetUserdataAu);
}
void hle_register_mpeg_ycbcr_handlers(void) {
    sr_hle_register(0x211a057c, "sceMpegAvcQueryYCbCrSize", h_MpegAvcQueryYCbCrSize);
    sr_hle_register(0x67179b1b, "sceMpegAvcInitYCbCr", h_MpegAvcInitYCbCr);
    sr_hle_register(0xa11c7026, "sceMpegAvcDecodeMode", h_MpegAvcDecodeMode);
    sr_hle_register(0xf0eb1125, "sceMpegAvcDecodeYCbCr", h_MpegAvcDecodeYCbCr);
    sr_hle_register(0xf2930c9c, "sceMpegAvcDecodeStopYCbCr", h_MpegAvcDecodeStopYCbCr);
    sr_hle_register(0x0558b075, "sceMpegAvcCopyYCbCr", h_MpegAvcCopyYCbCr);
    sr_hle_register(0x31bd0272, "sceMpegAvcCsc", h_MpegAvcCsc);
}
#endif

void hle_register_psmf_player_handlers(void) {
    sr_hle_register(0x1078c008, "scePsmfPlayerStop", h_PsmfStop);
    sr_hle_register(0x1e57a8e7, "scePsmfPlayerConfigPlayer", h_PsmfConfig);
    sr_hle_register(0x235d8787, "scePsmfPlayerCreate", h_PsmfCreate);
    sr_hle_register(0x2beb1569, "scePsmfPlayerBreak", h_PsmfBreak);
    sr_hle_register(0x2d0e4e0a, "scePsmfPlayerSetTempBuf", h_PsmfSetTempBuf);
    sr_hle_register(0x3ea82a4b, "scePsmfPlayerGetAudioOutSize", h_PsmfAudioOutSize);
    sr_hle_register(0x46f61f8b, "scePsmfPlayerGetVideoData", h_PsmfGetVideo);
    sr_hle_register(0x3d6d25a9, "scePsmfPlayerSetPsmf", h_PsmfSetPsmf);
    sr_hle_register(0x58b83577, "scePsmfPlayerSetPsmfCB", h_PsmfSetPsmfCB);
    sr_hle_register(0xa3d81169, "scePsmfPlayerChangePlayMode", h_PsmfChangePlayMode);
    sr_hle_register(0x95a84ee5, "scePsmfPlayerStart", h_PsmfStart);
    sr_hle_register(0x9b71a274, "scePsmfPlayerDelete", h_PsmfDelete);
    sr_hle_register(0xa0b8ca55, "scePsmfPlayerUpdate", h_PsmfUpdate);
    sr_hle_register(0xb9848a74, "scePsmfPlayerGetAudioData", h_PsmfGetAudio);
    sr_hle_register(0xdf089680, "scePsmfPlayerGetPsmfInfo", h_PsmfGetPsmfInfo);
    sr_hle_register(0xe792cd94, "scePsmfPlayerReleasePsmf", h_PsmfRelease);
    sr_hle_register(0xf8ef08a6, "scePsmfPlayerGetCurrentStatus", h_PsmfStatus);
    sr_hle_register(0x3ed62233, "scePsmfPlayerGetCurrentPts", h_PsmfGetCurrentPts);
}

/* Registration runs of the shared helpers in hle.c (#307). Each holds one run of this file's
 * registrations, in their order, and is called from the helper where the run stood. */

#ifndef SR_HLE_THREAD_SELFTEST
/* Registration groups shared by hle_register_init_mpeg() and the media fixture, so its
 * end-of-feed tests reach the production handlers through sr_syscall (#286). */
static void hle_register_mpeg_stream_offset_handler(void) {
    sr_hle_register(0x21ff80e4, "sceMpegQueryStreamOffset", h_MpegQueryStreamOffset);
}
static void hle_register_mpeg_ring_handlers(void) {
    sr_hle_register(0xb240a59e, "sceMpegRingbufferPut", h_MpegRingbufferPut);
    sr_hle_register(0xb5f6dc87, "sceMpegRingbufferAvailableSize", h_MpegRingbufferAvailable);
    sr_hle_register(0xfe246728, "sceMpegGetAvcAu", h_MpegGetAvcAu);
}
static void hle_register_mpeg_stream_handlers(void) {
    sr_hle_register(0x42560f23, "sceMpegRegistStream", h_MpegRegistStream);
    sr_hle_register(0x591a4aa2, "sceMpegUnRegistStream", h_MpegUnRegistStream);
}
static void hle_register_mpeg_atrac_handlers(void) {
    sr_hle_register(0xe1ce83a7, "sceMpegGetAtracAu", h_MpegGetAtracAu);
    sr_hle_register(0x800c44df, "sceMpegAtracDecode", h_MpegAtracDecode);
}
static void hle_register_mpeg_stream_size_handlers(void) {
    sr_hle_register(0x611e9e11, "sceMpegQueryStreamSize", h_MpegQueryStreamSize);
    sr_hle_register(0xd7a29f46, "sceMpegRingbufferQueryMemSize", h_MpegRingbufferQueryMemSize);
    sr_hle_register(0x769bebb6, "sceMpegRingbufferQueryPackNum", h_MpegRingbufferQueryPackNum);
}
static void hle_register_mpeg_es_buffer_handlers(void) {
    sr_hle_register(0x740fccd1, "sceMpegAvcDecodeStop", h_MpegAvcDecodeStop);
    sr_hle_register(0xa780cf7e, "sceMpegMallocAvcEsBuf", h_MpegMallocAvcEsBuf);
    sr_hle_register(0xceb870b1, "sceMpegFreeAvcEsBuf", h_MpegFreeAvcEsBuf);
    sr_hle_register(0x167afd9e, "sceMpegInitAu", h_MpegInitAu);
    sr_hle_register(0xf8dcb679, "sceMpegQueryAtracEsSize", h_MpegQueryAtracEsSize);
}
#endif
#ifndef SR_MPEG_MEDIA_SELFTEST
/* Registration groups shared by hle_register_init_mpeg() and the thread fixture, for its
 * interrupt-context check of sceMpegCreate (hle_thread_selftest.c). */
static void hle_register_mpeg_init_finish_handlers(void) {
    sr_hle_register(0x682a619b, "sceMpegInit", h_MpegInit);
    sr_hle_register(0x874624d6, "sceMpegFinish", h_MpegFinish);
}
static void hle_register_mpeg_create_delete_handlers(void) {
    sr_hle_register(0xd8c5f121, "sceMpegCreate", h_MpegCreate);
    sr_hle_register(0x606a4649, "sceMpegDelete", h_MpegDelete);
}
#endif
#ifdef SR_HLE_THREAD_SELFTEST
/* sr_hle_init() leaves sceMpeg out of the thread selftest. Its interrupt-context check of
 * sceMpegCreate registers these production handlers itself, so the call goes through sr_syscall
 * and the real sub-interrupt delivery path. */
void sr_hle_test_register_mpeg_create_handlers(void) {
    hle_register_mpeg_init_finish_handlers();
    hle_register_mpeg_create_delete_handlers();
}
#endif
#ifdef SR_MPEG_MEDIA_SELFTEST
void sr_hle_test_register_mpeg_ring_handlers(void) {
    hle_register_mpeg_stream_offset_handler();
    hle_register_mpeg_ring_handlers();
}
/* The stream registration and ATRAC imports a whole movie needs beside the ring's (#279, #286). */
void sr_hle_test_register_mpeg_movie_handlers(void) {
    hle_register_mpeg_stream_handlers();
    hle_register_mpeg_atrac_handlers();
}
/* The ES-buffer and stream-size queries, so the fixture enters them through sr_syscall with the
 * production argument marshalling. */
void sr_hle_test_register_mpeg_es_handlers(void) {
    hle_register_mpeg_stream_size_handlers();
    hle_register_mpeg_es_buffer_handlers();
}
#endif

#ifndef SR_MPEG_MEDIA_SELFTEST
#ifndef SR_HLE_THREAD_SELFTEST
/* From sr_hle_init(). */
void hle_register_init_mpeg(void) {
    hle_register_mpeg_init_finish_handlers();
    sr_hle_register(0xc132e22f, "sceMpegQueryMemSize", h_MpegQueryMemSize);
    hle_register_mpeg_create_delete_handlers();
    hle_register_mpeg_stream_handlers();
    hle_register_mpeg_stream_offset_handler();
    hle_register_mpeg_stream_size_handlers();
    hle_register_mpeg_ycbcr_handlers();
    sr_hle_register(0xc02cf6b5, "sceMpegQueryPcmEsSize", h_MpegQueryPcmEsSize);
    sr_hle_register(0x8c1e027d, "sceMpegGetPcmAu", h_MpegGetPcmAu);
    sr_hle_register(0x9dcfb7ea, "sceMpegChangeGetAuMode", h_MpegChangeGetAuMode);
    sr_hle_register(0x37295ed8, "sceMpegRingbufferConstruct", h_MpegRingbufferConstruct);
    /* sceMpeg ringbuffer destruct and flush: shared with the executable harness
     * through hle_register_mpeg_shared_handlers(). */
    hle_register_mpeg_shared_handlers();
    hle_register_mpeg_ring_handlers();
    hle_register_mpeg_atrac_handlers();
    hle_register_mpeg_avc_decode_handler();
    hle_register_mpeg_userdata_handlers();
    hle_register_mpeg_es_buffer_handlers();
}
#endif
#endif

/* PSMF player state and the A/V measurement (#279), moved from hle.c (#307) so the media
 * self-test links this file without the rest of HLE. */
uint32_t s_psmfplayer_lib_version;
#ifdef SR_HLE_THREAD_SELFTEST
uint32_t sr_hle_test_psmfplayer_lib_version(void) { return s_psmfplayer_lib_version; }
#endif
#ifdef SR_MPEG_MEDIA_SELFTEST
void sr_hle_test_set_psmfplayer_lib_version(uint32_t version) { s_psmfplayer_lib_version = version; }
#endif

/* scePsmfPlayer model: the guest drives the real player, the host services the media
 * boundary underneath it.  The chain is
 *
 *   guest ISO path -> bounded PSMF producer (aud-delimited pictures, ATRAC frames)
 *                  -> per-track compressed-AU queues
 *                  -> H.264 backend / ATRAC3+ bridge
 *                  -> guest display buffer / PCM block
 *
 * The getters return success only when a decoder actually produced output: a compressed
 * access unit is never misreported as a decoded PSP frame or PCM block, a picture whose
 * PES packet carried no timestamp is extrapolated from the codec frame step (the reference
 * player does the same), and a missing decoder leaves the movie visibly short rather than
 * fabricating frames. */
#define PSMF_STATUS_NONE 0u
#define PSMF_AV_WINDOW_US 5000000ll          /* about 300 vblanks, like AUDIOSTAT_LEAD */
#define PSMF_AV_TIME_LIMIT_US (1ll << 40)    /* keeps every x9 sum far inside int64 */
#define PSMF_AV_PTS_LIMIT ((int64_t)1 << 48)
#define PSMF_AV_DISPLAY_ROWS 272u
#define PSMF_AV_LAT_LIMIT_US ((int64_t)1 << 32)

static struct {
    PsmfAvStream s[2];
    uint64_t seq;
    int64_t window_us, win_start_us;
    int win_started, exit_hooked;
    unsigned windows, paired;
    int64_t av_first, av_last, av_min, av_max, av_sum;   /* x9 */
    /* The audio offset splits into the guest boundary (the sceAudioOutput* submit, a time a PSP
     * shows too) and the host output lead after it (frames our queue held ahead of the block).
     * The lead of every matched block is kept, so av_submit = video offset minus the audio offset
     * at the submit is the A/V offset at guest boundaries only, comparable with a PSP's. */
    int64_t win_alead_sum_us;
    uint64_t alead_n, alead_sum_us;
    int64_t alead_max_us;
    int64_t av_submit_sum;                               /* x9, over the paired windows */
} s_psmf_av;

#ifdef SR_MPEG_MEDIA_SELFTEST
static int s_psmf_av_test_enable = -1;
int s_psmf_av_test_clock_set, s_psmf_av_test_queue_set;
static int64_t s_psmf_av_test_clock;
static char s_psmf_av_last_window[512], s_psmf_av_last_final[2048];
static unsigned s_psmf_av_window_lines, s_psmf_av_final_lines;
#endif

static int psmf_av_on(void) {
#ifdef SR_MPEG_MEDIA_SELFTEST
    if (s_psmf_av_test_enable >= 0) return s_psmf_av_test_enable;
#endif
    static int v = -1;
    if (v < 0) v = (getenv("SR_MPEGAV") || getenv("SR_MPEGLOG")) ? 1 : 0;
    return v;
}

int64_t psmf_av_now_us(void) {
#ifdef SR_MPEG_MEDIA_SELFTEST
    if (s_psmf_av_test_clock_set) return s_psmf_av_test_clock;
#endif
    uint64_t t = sched_vtime_us();
    return t > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)t;
}

static void psmf_av_clear(void) {
    int64_t window = s_psmf_av.window_us;
    int hooked = s_psmf_av.exit_hooked;
    memset(&s_psmf_av, 0, sizeof(s_psmf_av));
    s_psmf_av.window_us = window;
    s_psmf_av.exit_hooked = hooked;
}

static void psmf_av_window_close(int64_t end_us) {
    PsmfAvStream *v = &s_psmf_av.s[PSMF_AV_VIDEO], *a = &s_psmf_av.s[PSMF_AV_AUDIO];
    if (!v->win_n && !a->win_n) return;
    int64_t vm = v->win_n ? v->win_sum_x9 / (int64_t)v->win_n : 0;
    int64_t am = a->win_n ? a->win_sum_x9 / (int64_t)a->win_n : 0;
    int64_t av = vm - am;
    /* Every matched audio sample carries its lead (psmf_av_audio_play), so the window's lead and
     * its offset at the submit are means over the same samples as am. */
    int64_t alead = a->win_n ? s_psmf_av.win_alead_sum_us / (int64_t)a->win_n : 0;
    int64_t am_submit = a->win_n ? (a->win_sum_x9 - s_psmf_av.win_alead_sum_us * 9) / (int64_t)a->win_n : 0;
    int64_t av_submit = vm - am_submit;
    int paired = v->win_n && a->win_n;
    s_psmf_av.windows++;
    if (paired) {
        if (!s_psmf_av.paired) s_psmf_av.av_first = s_psmf_av.av_min = s_psmf_av.av_max = av;
        s_psmf_av.av_last = av;
        if (av < s_psmf_av.av_min) s_psmf_av.av_min = av;
        if (av > s_psmf_av.av_max) s_psmf_av.av_max = av;
        s_psmf_av.av_sum += av;
        s_psmf_av.av_submit_sum += av_submit;
        s_psmf_av.paired++;
    }
    char vo[32], ao[32], avs[32], al[32], avsub[32], line[512];
    psmf_av_fmt(vo, sizeof(vo), v->win_n != 0, vm);
    psmf_av_fmt(ao, sizeof(ao), a->win_n != 0, am);
    psmf_av_fmt(avs, sizeof(avs), paired, av);
    psmf_av_fmt(al, sizeof(al), a->win_n != 0, alead * 9);
    psmf_av_fmt(avsub, sizeof(avsub), paired, av_submit);
    int n = snprintf(line, sizeof(line),
                     "PSMF_AV_PRESENT: win=%u end_us=%lld vn=%llu an=%llu voff_us=%s aoff_us=%s av_us=%s"
                     " alead_us=%s av_submit_us=%s\n",
                     s_psmf_av.windows, (long long)end_us, (unsigned long long)v->win_n,
                     (unsigned long long)a->win_n, vo, ao, avs, al, avsub);
    if (n > 0 && (size_t)n < sizeof(line)) fputs(line, stderr);
#ifdef SR_MPEG_MEDIA_SELFTEST
    if (n > 0 && (size_t)n < sizeof(line)) {
        memcpy(s_psmf_av_last_window, line, (size_t)n + 1u);
        s_psmf_av_window_lines++;
    }
#endif
    v->win_sum_x9 = a->win_sum_x9 = 0;
    v->win_n = a->win_n = 0;
    s_psmf_av.win_alead_sum_us = 0;
}

void psmf_av_window_tick(int64_t now_us) {
    int64_t span = s_psmf_av.window_us ? s_psmf_av.window_us : PSMF_AV_WINDOW_US;
    if (!s_psmf_av.win_started) {
        s_psmf_av.win_started = 1;
        s_psmf_av.win_start_us = now_us;
        return;
    }
    if (now_us - s_psmf_av.win_start_us >= span) {
        psmf_av_window_close(now_us);
        s_psmf_av.win_start_us = now_us;
    }
}

void psmf_av_final(const char *reason);
extern void (*sr_ge_texture_sample_hook)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
                                         uint32_t, uint32_t);
static void psmf_av_texture_sampled(uint32_t tex_addr, uint32_t tex_bufw, uint32_t tex_h,
                                    uint32_t tex_fmt, uint32_t fb_addr, uint32_t fb_stride,
                                    uint32_t fb_fmt);

PsmfAvEntry *psmf_av_delivered(int stream, uint32_t first, uint32_t bytes, int64_t pts, int pts_valid) {
    if (!psmf_av_on()) return NULL;
    if (!s_psmf_av.exit_hooked) { s_psmf_av.exit_hooked = 1; atexit(psmf_av_exit_report); }
    if (stream == PSMF_AV_VIDEO) sr_ge_texture_sample_hook = psmf_av_texture_sampled;
    PsmfAvStream *st = &s_psmf_av.s[stream];
    st->delivered++;
    uint32_t lo, hi;
    if (!psmf_av_range(first, bytes, &lo, &hi)) { st->nospan++; return NULL; }
    PsmfAvEntry *slot = NULL, *oldest = NULL;
    for (unsigned i = 0; i < PSMF_AV_PENDING; i++) {
        PsmfAvEntry *e = &st->pend[i];
        if (!e->live) { if (!slot) slot = e; continue; }
        if (!e->composited && e->lo < hi && lo < e->hi) {
            if (e->content) {
                e->lo = e->hi = 0;   /* overwritten where it was written: followed by its bytes only */
            } else {
                e->live = 0; st->superseded++; if (!slot) slot = e; continue;
            }
        }
        if (!oldest || e->seq < oldest->seq) oldest = e;
    }
    if (!slot) { oldest->live = 0; st->evicted++; slot = oldest; }
    slot->seq = ++s_psmf_av.seq;
    slot->lo = lo;
    slot->hi = hi;
    slot->pts = pts;
    slot->pts_valid = pts_valid;
    slot->delivered_us = psmf_av_now_us();
    slot->live = 1;
    slot->composited = 0;
    slot->fb_lo = slot->fb_hi = 0;
    slot->content = 0;
    slot->content_bytes = 0;
    return slot;
}

/* A textured draw (GE_PRIM) samples [tex_addr, +level-0 bytes) into the render target at
 * fb_addr (fb_stride pixels, fb_fmt): a waiting picture it overlaps is composited there. */
static void psmf_av_texture_sampled(uint32_t tex_addr, uint32_t tex_bufw, uint32_t tex_h,
                                    uint32_t tex_fmt, uint32_t fb_addr, uint32_t fb_stride,
                                    uint32_t fb_fmt) {
    if (!psmf_av_on()) return;
    PsmfAvStream *st = &s_psmf_av.s[PSMF_AV_VIDEO];
    uint32_t tlo, thi, row, fbytes, flo, fhi;
    uint32_t tbytes = psmf_av_texture_bytes(tex_bufw, tex_h, tex_fmt);
    if (!tbytes || !psmf_av_range(tex_addr, tbytes, &tlo, &thi) || fb_fmt > 3u ||
        !sr_size_mul_ok(fb_stride, fb_fmt == 3u ? 4u : 2u, &row) ||
        !sr_size_mul_ok(row, PSMF_AV_DISPLAY_ROWS, &fbytes) ||
        !psmf_av_range(fb_addr, fbytes, &flo, &fhi))
        return;
    for (unsigned i = 0; i < PSMF_AV_PENDING; i++) {
        PsmfAvEntry *e = &st->pend[i];
        if (!e->live || e->composited || !(e->lo < thi && tlo < e->hi)) continue;
        e->composited = 1;
        e->fb_lo = flo;
        e->fb_hi = fhi;
        st->composited++;
    }
}

/* One delivery meets its presentation/play time.  play_ok = 0 means the time itself was not
 * measured (no host audio queue). */
void psmf_av_match(PsmfAvStream *st, PsmfAvEntry *e, int64_t play_us, int play_ok) {
    e->live = 0;
    if (!e->pts_valid || !play_ok || e->pts < 0 || e->pts >= PSMF_AV_PTS_LIMIT ||
        play_us < 0 || play_us >= PSMF_AV_TIME_LIMIT_US) {
        st->unmeasured++;
        return;
    }
    st->matched++;
    int64_t x9 = play_us * 9 - e->pts * 100;
    st->win_sum_x9 += x9;
    st->win_n++;
    int64_t lat = play_us - e->delivered_us;
    if (lat < 0) lat = 0;
    if (lat >= PSMF_AV_LAT_LIMIT_US) lat = PSMF_AV_LAT_LIMIT_US - 1;
    st->lat_sum_us += (uint64_t)lat;
    if (lat > st->lat_max_us) st->lat_max_us = lat;
}

/* An audio block meets its play time: the guest submit at submit_us, then lead_us of host
 * queue ahead of the buffer, then offset_us into it.  A matched block's lead is kept so the
 * report can give the offset at the submit as well (s_psmf_av.win_alead_sum_us). */
static void psmf_av_audio_play(PsmfAvStream *st, PsmfAvEntry *e, int64_t submit_us, int64_t lead_us,
                               int64_t offset_us, int lead_ok) {
    uint64_t before = st->matched;
    psmf_av_match(st, e, submit_us + lead_us + offset_us, lead_ok);
    if (st->matched == before) return;
    s_psmf_av.win_alead_sum_us += lead_us;
    s_psmf_av.alead_sum_us += (uint64_t)lead_us;
    s_psmf_av.alead_n++;
    if (lead_us > s_psmf_av.alead_max_us) s_psmf_av.alead_max_us = lead_us;
}

/* A framebuffer became the visible one (sceDisplaySetFrameBuf sync=0, or the VBLANK latch). */
void psmf_av_video_presented(uint32_t addr, int32_t stride, int32_t fmt) {
    if (!psmf_av_on()) return;
    PsmfAvStream *st = &s_psmf_av.s[PSMF_AV_VIDEO];
    st->boundary_calls++;
    uint32_t row, bytes, lo, hi;
    if (!addr || stride <= 0 || fmt < 0 || fmt > 3 ||
        !sr_size_mul_ok((uint32_t)stride, fmt == 3 ? 4u : 2u, &row) ||
        !sr_size_mul_ok(row, PSMF_AV_DISPLAY_ROWS, &bytes) ||
        !psmf_av_range(addr, bytes, &lo, &hi))
        return;
    int hit = 0;
    for (unsigned i = 0; i < PSMF_AV_PENDING; i++) {
        PsmfAvEntry *e = &st->pend[i];
        if (!e->live) continue;
        int own = e->lo < hi && lo < e->hi;
        int drawn = e->composited && e->fb_lo < hi && lo < e->fb_hi;
        if (!own && !drawn) continue;
        int64_t now = psmf_av_now_us();
        if (!hit) psmf_av_window_tick(now);
        hit = 1;
        if (!own) st->composited_matched++;
        psmf_av_match(st, e, now, 1);
    }
    if (hit) st->boundary_hits++;
}

/* An audio buffer reaches an sceAudioOutput* call.  rate_hz is the guest-side rate used to
 * place a block that begins part-way into the submitted buffer. */
void psmf_av_audio_submit(int ch, uint32_t buf, uint32_t bytes, uint32_t bytes_per_frame,
                                 uint32_t rate_hz) {
    if (!psmf_av_on()) return;
    PsmfAvStream *st = &s_psmf_av.s[PSMF_AV_AUDIO];
    st->boundary_calls++;
    uint32_t lo, hi;
    if (!bytes_per_frame || !rate_hz || !psmf_av_range(buf, bytes, &lo, &hi)) return;
    int any = 0;
    for (unsigned i = 0; i < PSMF_AV_PENDING; i++) {
        PsmfAvEntry *e = &st->pend[i];
        if (e->live && e->lo < hi && lo < e->hi) { any = 1; break; }
    }
    if (!any) {
        psmf_av_audio_by_content(st, ch, buf, bytes, bytes_per_frame, rate_hz);
        return;
    }
    int queued = psmf_av_queue_frames(ch);          /* lead ahead of this buffer, read before the push */
    int64_t now = psmf_av_now_us();
    int64_t lead_us = queued >= 0 ? (int64_t)queued * 1000000 / 44100 : 0;
    psmf_av_window_tick(now);
    for (unsigned i = 0; i < PSMF_AV_PENDING; i++) {
        PsmfAvEntry *e = &st->pend[i];
        if (!e->live || !(e->lo < hi && lo < e->hi)) continue;
        int64_t frames = ((int64_t)e->lo - (int64_t)lo) / (int64_t)bytes_per_frame;
        psmf_av_audio_play(st, e, now, lead_us, frames * 1000000 / (int64_t)rate_hz, queued >= 0);
    }
    st->boundary_hits++;
}

/* The sceMpeg contexts' MPEG_PICTURES lines (mpeg.c, #279).  mpeg.c registers the reporter when it
 * creates a context, so a build without mpeg.c (the HLE harness) links without it. */
static void (*s_mpeg_pictures_report)(const char *reason);
void sr_psmf_av_set_pictures_report(void (*report)(const char *reason)) { s_mpeg_pictures_report = report; }

void psmf_av_final(const char *reason) {
    if (!psmf_av_on()) return;
    if (s_mpeg_pictures_report) s_mpeg_pictures_report(reason);
    PsmfAvStream *v = &s_psmf_av.s[PSMF_AV_VIDEO], *a = &s_psmf_av.s[PSMF_AV_AUDIO];
    if (!v->delivered && !a->delivered) return;
    psmf_av_window_close(psmf_av_now_us());
    uint64_t pend[2] = {0, 0};
    for (int s = 0; s < 2; s++)
        for (unsigned i = 0; i < PSMF_AV_PENDING; i++)
            if (s_psmf_av.s[s].pend[i].live) pend[s]++;
    char vlm[32], vlx[32], alm[32], alx[32], mn[32], mx[32], mean[32], first[32], last[32], drift[32];
    psmf_av_fmt(vlm, sizeof(vlm), v->matched != 0, v->matched ? (int64_t)(v->lat_sum_us / v->matched) * 9 : 0);
    psmf_av_fmt(vlx, sizeof(vlx), v->matched != 0, v->lat_max_us * 9);
    psmf_av_fmt(alm, sizeof(alm), a->matched != 0, a->matched ? (int64_t)(a->lat_sum_us / a->matched) * 9 : 0);
    psmf_av_fmt(alx, sizeof(alx), a->matched != 0, a->lat_max_us * 9);
    int have = s_psmf_av.paired != 0;
    psmf_av_fmt(mn, sizeof(mn), have, s_psmf_av.av_min);
    psmf_av_fmt(mx, sizeof(mx), have, s_psmf_av.av_max);
    psmf_av_fmt(mean, sizeof(mean), have, have ? s_psmf_av.av_sum / (int64_t)s_psmf_av.paired : 0);
    psmf_av_fmt(first, sizeof(first), have, s_psmf_av.av_first);
    psmf_av_fmt(last, sizeof(last), have, s_psmf_av.av_last);
    psmf_av_fmt(drift, sizeof(drift), s_psmf_av.paired >= 2, s_psmf_av.av_last - s_psmf_av.av_first);
    char aleadm[32], aleadx[32], avsubm[32];
    const int lead_have = s_psmf_av.alead_n != 0;
    psmf_av_fmt(aleadm, sizeof(aleadm), lead_have,
                lead_have ? (int64_t)(s_psmf_av.alead_sum_us / s_psmf_av.alead_n) * 9 : 0);
    psmf_av_fmt(aleadx, sizeof(aleadx), lead_have, s_psmf_av.alead_max_us * 9);
    psmf_av_fmt(avsubm, sizeof(avsubm), have, have ? s_psmf_av.av_submit_sum / (int64_t)s_psmf_av.paired : 0);
    char line[2048];
    int n = snprintf(line, sizeof(line),
        "PSMF_AV_PRESENT_FINAL: reason=%s windows=%u paired=%u"
        " vdel=%llu vmatch=%llu vunmeas=%llu vsuper=%llu vevict=%llu vnospan=%llu vpend=%llu vbnd=%llu vhit=%llu"
        " vcomp=%llu vcompmatch=%llu"
        " adel=%llu amatch=%llu aunmeas=%llu asuper=%llu aevict=%llu anospan=%llu apend=%llu abnd=%llu ahit=%llu"
        " acontent=%llu"
        " vlat_mean_us=%s vlat_max_us=%s alat_mean_us=%s alat_max_us=%s"
        " av_min_us=%s av_max_us=%s av_mean_us=%s av_first_us=%s av_last_us=%s drift_us=%s"
        " alead_mean_us=%s alead_max_us=%s av_submit_mean_us=%s\n",
        reason, s_psmf_av.windows, s_psmf_av.paired,
        (unsigned long long)v->delivered, (unsigned long long)v->matched, (unsigned long long)v->unmeasured,
        (unsigned long long)v->superseded, (unsigned long long)v->evicted, (unsigned long long)v->nospan,
        (unsigned long long)pend[0], (unsigned long long)v->boundary_calls, (unsigned long long)v->boundary_hits,
        (unsigned long long)v->composited, (unsigned long long)v->composited_matched,
        (unsigned long long)a->delivered, (unsigned long long)a->matched, (unsigned long long)a->unmeasured,
        (unsigned long long)a->superseded, (unsigned long long)a->evicted, (unsigned long long)a->nospan,
        (unsigned long long)pend[1], (unsigned long long)a->boundary_calls, (unsigned long long)a->boundary_hits,
        (unsigned long long)a->content_matched,
        vlm, vlx, alm, alx, mn, mx, mean, first, last, drift, aleadm, aleadx, avsubm);
    if (n > 0 && (size_t)n < sizeof(line)) {
        fputs(line, stderr);
#ifdef SR_MPEG_MEDIA_SELFTEST
        memcpy(s_psmf_av_last_final, line, (size_t)n + 1u);
        s_psmf_av_final_lines++;
#endif
    }
    psmf_av_clear();
}

/* Entry points for the sceMpeg path in mpeg.c (a separate translation unit in production):
 * sceMpegAvcDecode/Csc pictures and sceMpegAtracDecode blocks.  A guest PSMF player copies each
 * sceMpegAtracDecode block into its own output buffer before the game plays it, so a block is
 * also followed by its bytes. */
int sr_psmf_av_active(void) { return psmf_av_on(); }
void sr_psmf_av_note_video_delivery(uint32_t first, uint32_t bytes, int64_t pts, int pts_valid) {
    (void)psmf_av_delivered(PSMF_AV_VIDEO, first, bytes, pts, pts_valid);
}
void sr_psmf_av_note_audio_delivery(uint32_t first, uint32_t bytes, int64_t pts, int pts_valid) {
    PsmfAvEntry *e = psmf_av_delivered(PSMF_AV_AUDIO, first, bytes, pts, pts_valid);
    if (e) {
        e->content = psmf_av_content(first, bytes);
        e->content_bytes = e->content ? bytes : 0u;
    }
}

#ifdef SR_MPEG_MEDIA_SELFTEST
/* Test-only controls and read-back for the presentation-boundary measurement.  The clock and
 * the host queue lead are injected because the fixture has no running scheduler and no host
 * mixer; everything between the guest call and the recorded offset is production code. */
void sr_hle_test_psmf_av_reset(void) {
    memset(&s_psmf_av, 0, sizeof(s_psmf_av));
    s_psmf_av_test_enable = -1;
    s_psmf_av_test_clock_set = s_psmf_av_test_queue_set = 0;
    s_psmf_av_last_window[0] = s_psmf_av_last_final[0] = '\0';
    s_psmf_av_window_lines = s_psmf_av_final_lines = 0;
}
void sr_hle_test_psmf_av_enable(int on) { s_psmf_av_test_enable = on; }
void sr_hle_test_psmf_av_set_window_us(int64_t us) { s_psmf_av.window_us = us; }
void sr_hle_test_psmf_av_set_clock_us(int64_t us) { s_psmf_av_test_clock = us; s_psmf_av_test_clock_set = 1; }
void sr_hle_test_psmf_av_set_queue_frames(int frames) { s_psmf_av_test_queue = frames; s_psmf_av_test_queue_set = 1; }
const char *sr_hle_test_psmf_av_last_window(void) { return s_psmf_av_last_window; }
const char *sr_hle_test_psmf_av_last_final(void) { return s_psmf_av_last_final; }
unsigned sr_hle_test_psmf_av_window_lines(void) { return s_psmf_av_window_lines; }
unsigned sr_hle_test_psmf_av_final_lines(void) { return s_psmf_av_final_lines; }
/* Live counters before the final report clears them. */
int64_t sr_hle_test_psmf_av_counter(int audio, const char *key) {
    PsmfAvStream *st = &s_psmf_av.s[audio ? PSMF_AV_AUDIO : PSMF_AV_VIDEO];
    if (!strcmp(key, "delivered")) return (int64_t)st->delivered;
    if (!strcmp(key, "matched")) return (int64_t)st->matched;
    if (!strcmp(key, "unmeasured")) return (int64_t)st->unmeasured;
    if (!strcmp(key, "superseded")) return (int64_t)st->superseded;
    if (!strcmp(key, "evicted")) return (int64_t)st->evicted;
    if (!strcmp(key, "nospan")) return (int64_t)st->nospan;
    if (!strcmp(key, "content_matched")) return (int64_t)st->content_matched;
    if (!strcmp(key, "boundary")) return (int64_t)st->boundary_calls;
    if (!strcmp(key, "hits")) return (int64_t)st->boundary_hits;
    if (!strcmp(key, "composited")) return (int64_t)st->composited;
    if (!strcmp(key, "composited_matched")) return (int64_t)st->composited_matched;
    if (!strcmp(key, "pending")) {
        int64_t n = 0;
        for (unsigned i = 0; i < PSMF_AV_PENDING; i++) if (st->pend[i].live) n++;
        return n;
    }
    return -1;
}
void sr_hle_test_psmf_av_report(void) { psmf_av_final("test"); }
#endif

/* The audio side of the A/V measurement, moved from hle_audio.c (#307). */
#define PSMF_AV_CONTENT_MAX 8192u            /* one sceMpegAtracDecode block */
#ifdef SR_MPEG_MEDIA_SELFTEST
int s_psmf_av_test_queue;
#endif

int psmf_av_queue_frames(int ch) {
#ifdef SR_MPEG_MEDIA_SELFTEST
    if (s_psmf_av_test_queue_set) return s_psmf_av_test_queue;
#endif
    return hle_audio_play_lead(ch);
}

/* FNV-1a of [addr, +bytes), 0 when the bytes are all zero or cannot be read: a silent block is
 * not told apart from any other. */
uint64_t psmf_av_content(uint32_t addr, uint32_t bytes) {
    static uint8_t block[PSMF_AV_CONTENT_MAX];
    if (!bytes || bytes > PSMF_AV_CONTENT_MAX || !sr_guest_copy_in(block, addr, bytes)) return 0;
    uint64_t h = 1469598103934665603ull;
    unsigned any = 0;
    for (uint32_t i = 0; i < bytes; i++) {
        any |= block[i];
        h = (h ^ block[i]) * 1099511628211ull;
    }
    return any ? (h ? h : 1u) : 0;
}

/* A submitted buffer that holds no pending block where it was written may hold one the guest
 * copied there: each block-sized piece of it meets the oldest pending block with the same
 * bytes. */
void psmf_av_audio_by_content(PsmfAvStream *st, int ch, uint32_t buf, uint32_t bytes,
                                     uint32_t bytes_per_frame, uint32_t rate_hz) {
    uint32_t size = 0;
    for (unsigned i = 0; i < PSMF_AV_PENDING && !size; i++)
        if (st->pend[i].live && st->pend[i].content) size = st->pend[i].content_bytes;
    if (!size || bytes < size) return;
    int ticked = 0, queued = -1;
    int64_t now = 0, lead_us = 0;
    for (uint32_t off = 0; bytes - off >= size; off += size) {
        uint64_t h = psmf_av_content(buf + off, size);
        if (!h) continue;
        PsmfAvEntry *best = NULL;
        for (unsigned i = 0; i < PSMF_AV_PENDING; i++) {
            PsmfAvEntry *e = &st->pend[i];
            if (e->live && e->content == h && e->content_bytes == size && (!best || e->seq < best->seq))
                best = e;
        }
        if (!best) continue;
        if (!ticked) {
            queued = psmf_av_queue_frames(ch);      /* lead ahead of this buffer, read before the push */
            now = psmf_av_now_us();
            lead_us = queued >= 0 ? (int64_t)queued * 1000000 / 44100 : 0;
            psmf_av_window_tick(now);
            ticked = 1;
        }
        st->content_matched++;
        psmf_av_audio_play(st, best, now, lead_us,
                           (int64_t)(off / bytes_per_frame) * 1000000 / (int64_t)rate_hz, queued >= 0);
    }
    if (ticked) st->boundary_hits++;
}
