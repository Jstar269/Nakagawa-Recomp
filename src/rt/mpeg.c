// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors
// Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
// Modified by Nakagawa Recomp contributors, 2026-08-10.
// See NOTICE.md for upstream lineage and modification provenance.
// Derived from PPSSPP (https://github.com/hrydgard/ppsspp), GPL-2.0-or-later
// Copyright (c) 2012- PPSSPP Project and contributors

/* *
 * This is a faithful port of PPSSPP's sceMpeg control flow: PSMF header analysis, ring-buffer
 * packet accounting, MPEG handle/context creation, stream registration, and the access-unit
 * getters with timestamp progression and end-of-stream detection. PPSSPP's MediaEngine is not
 * ported: the media-engine timestamp is modelled directly (video advances by videoTimestampStep
 * per decoded frame and ends at the stream's last timestamp), so a game's movie-playback loop
 * runs and *completes* identically. AVC pictures are decoded through the backend-neutral
 * sr_h264.h seam by whichever decoder the build selected; sceMpegAvcDecode clears the
 * destination until the first picture arrives, and without a usable decoder it fails closed
 * with the backend-unavailable error. The registered ATRAC3+ stream is demultiplexed from the
 * same ring packets and decoded by the project's ATRAC3+ bridge, one frame per sceMpegAtracDecode
 * (see "ATRAC3+ access units" below); the audio AU clock stays the media-engine model.
 *
 * This file is GPL-2.0-or-later because it is derived from PPSSPP; that licence covers this
 * runtime source only and says nothing about the user's game.
 */

#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "recomp.h"
#include "sr_h264.h"
#include "ge_shared.h"       /* movie provenance (#2111) */
#include "psmf_producer.h"
#include "ace.h"             /* movie captions (contract section 10.28) */
#include "nk_port.h"
#include "atrac3p_bridge.h"
/* Outside every host guard on purpose: call_guest3() is unconditional, so a
 * declaration that only exists in the SDL3 build is an implicit-declaration
 * error in every other one (portable-core caught exactly that). */
#include "nested_frames.h" /* per-owner/per-depth frames for nested guest calls */
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

/* ---- constants (PPSSPP sceMpeg.cpp/.h) ---- */
#define PSMF_MAGIC                 0x464D5350u
#define PSMF_STREAM_VERSION_OFFSET 0x4
#define PSMF_STREAM_OFFSET_OFFSET  0x8
#define PSMF_STREAM_SIZE_OFFSET    0xC
#define PSMF_FIRST_TIMESTAMP_OFFSET 0x54
#define PSMF_LAST_TIMESTAMP_OFFSET  0x5A
#define PSMF_AVC_WIDTH_OFFSET       142u
#define PSMF_AVC_HEIGHT_OFFSET      143u

#define MPEG_AVC_STREAM   0
#define MPEG_ATRAC_STREAM 1
#define MPEG_PCM_STREAM   2
#define MPEG_AUDIO_STREAM 15
#define MPEG_DATA_STREAM  16

#define MPEG_AVC_ES_SIZE   2048
#define MPEG_ATRAC_ES_SIZE 2112
#define MPEG_ATRAC_ES_OUTPUT_SIZE 8192u   /* 2048 stereo s16 samples per sceMpegAtracDecode */
#define MPEG_PCM_ES_SIZE   320
#define MPEG_PCM_OUTPUT_SIZE 320
#define MPEG_DATA_ES_SIZE 0xA0000
#define MPEG_DATA_OUTPUT_SIZE 0xA0000

static int s_mpeglog_enabled = -1;
#ifdef SR_MPEG_MEDIA_SELFTEST
static unsigned s_mpeglog_env_reads;
#endif

static int mpeg_log_on(void) {
    if (s_mpeglog_enabled < 0) {
#ifdef SR_MPEG_MEDIA_SELFTEST
        s_mpeglog_env_reads++;
#endif
        s_mpeglog_enabled = getenv("SR_MPEGLOG") != NULL;
    }
    return s_mpeglog_enabled;
}

#ifdef SR_MPEG_MEDIA_SELFTEST
void sr_mpeg_test_log_switch_reset(void) { s_mpeglog_enabled = -1; s_mpeglog_env_reads = 0; }
unsigned sr_mpeg_test_log_env_reads(void) { return s_mpeglog_env_reads; }
#endif

/* Public MPEG constants and return families are recorded in PSPSDK's src/mpeg/pspmpeg.h.  The
 * mode-1 YCbCr buffer is measured (the YCbCr section below); the other modes remain a #302
 * physical-PSP hardware-oracle gap. */
#define MPEG_MEMSIZE_0105 0x10000u
#define MPEG_MAX_DIMENSION 4096u
#define MPEG_AU_MODE_DECODE 0u
#define MPEG_AU_MODE_SKIP   1u

#define SCE_MPEG_ERROR_INVALID_VALUE 0x806101FEu   /* MEASURED (PSP-MPEG-001); was 0x806100FE */
#define SCE_MPEG_ERROR_BAD_VERSION   0x806100A0u
#define SCE_MPEG_ERROR_NO_DATA       0x80618001u
#define SCE_MPEG_ERROR_NO_MEMORY     0x80610022u
#define SCE_MPEG_ERROR_NOT_YET_INIT  0x80618009u   /* MEASURED: pspautotests video/mpeg/ringbuffer/avail.expected:10 */

static const int videoTimestampStep = 3003;   /* mpegTimestampPerSecond / 29.97 */
static const int audioTimestampStep = 4180;   /* 2048 samples / 44100 Hz */

/* ---- ring-buffer field offsets (SceMpegRingBuffer, all 32-bit) ---- */
enum {
    RB_packets = 0, RB_packetsRead = 4, RB_packetsWritePos = 8, RB_packetsAvail = 12,
    RB_packetSize = 16, RB_data = 20, RB_callback_addr = 24, RB_callback_args = 28,
    RB_dataUpperBound = 32, RB_semaID = 36, RB_mpeg = 40, RB_gp = 44,
};
#define RB_BYTES                 (RB_gp + 4u)
#define MPEG_PACKET_SIZE         2048u
#define MPEG_RING_BYTES_PER_PKT  (104u + MPEG_PACKET_SIZE)
static uint32_t rb_get(uint32_t ring, int f) { return MEM_R32(ring + (uint32_t)f); }
static void rb_set(uint32_t ring, int f, uint32_t v) { MEM_W32(ring + (uint32_t)f, v); }

static int u32_mul_checked(uint32_t a, uint32_t b, uint32_t *out) {
    uint64_t value = (uint64_t)a * b;
    if (value > UINT32_MAX) return 0;
    if (out) *out = (uint32_t)value;
    return 1;
}

static int u32_add_checked(uint32_t a, uint32_t b, uint32_t *out) {
    if (a > UINT32_MAX - b) return 0;
    if (out) *out = a + b;
    return 1;
}

typedef struct {
    uint32_t packets, packetsRead, writePos, avail, packetSize;
    uint32_t data, dataUpper, callback, callbackArgs, mpeg;
} RingState;

/* Read and validate every ring invariant before a caller can invoke the fill callback or
 * publish metadata.  The callback writes packet bytes, and the H.264 bridge reads them, so the
 * complete data span must be valid for both operations before either side is touched. */
static int rb_read_valid(uint32_t ring, RingState *out, int writable) {
    if (!ring || !out || !(writable ? sr_guest_span_writable(ring, RB_BYTES)
                                   : sr_guest_span_readable(ring, RB_BYTES)))
        return 0;
    RingState r = {
        rb_get(ring, RB_packets), rb_get(ring, RB_packetsRead),
        rb_get(ring, RB_packetsWritePos), rb_get(ring, RB_packetsAvail),
        rb_get(ring, RB_packetSize), rb_get(ring, RB_data),
        rb_get(ring, RB_dataUpperBound), rb_get(ring, RB_callback_addr),
        rb_get(ring, RB_callback_args), rb_get(ring, RB_mpeg),
    };
    uint32_t dataBytes, expectedUpper;
    if (r.packets == 0 || r.packetSize != MPEG_PACKET_SIZE ||
        r.avail > r.packets || r.writePos >= r.packets ||
        !u32_mul_checked(r.packets, r.packetSize, &dataBytes) ||
        !u32_add_checked(r.data, dataBytes, &expectedUpper) ||
        expectedUpper != r.dataUpper ||
        !sr_guest_span_writable(r.data, dataBytes))
        return 0;
    *out = r;
    return 1;
}

/* ---- host-side MPEG context, keyed by guest mpeg handle ---- */
#define MPEG_ATRAC_FIFO_DEPTH 64u   /* demuxed ATRAC3+ frames waiting for GetAtracAu (~3 s) */
typedef struct {
    int used;
    uint32_t handle;            /* the value stored at *mpegAddr (dataPtr+0x30) */
    uint32_t guestAddr;         /* descriptor address used by the HLE entry points */
    uint32_t ringAddr;
    uint32_t magic, rawVersion; int version;
    uint32_t offset, streamSize;
    int64_t firstTimestamp, lastTimestamp;
    int h264DemuxFailed, h264DemuxErrorReported;
    int64_t videoPts, audioPts;  /* media-engine timestamp model */
    int videoEnd;
    uint32_t totalPackets;       /* streamSize/packetSize: whole-movie packet count */
    uint32_t fedPackets;         /* cumulative packets the game has put into the ring */
    int streamEnded;             /* the feed stopped (mpeg_feed_stopped): nothing follows */
    /* A put whose fill callback returned fewer packets than it was asked for, and fedPackets after
     * it: with no stream size known, that and no put since is the end of the feed (#286). */
    int feedShort;
    uint32_t feedShortAt;
    /* A put of no packets while the ring had room, and fedPackets at it: with the stream size
     * known, that and no put since closes the feed short of the header's count (#3386). */
    int feedEmptyPut;
    uint32_t feedEmptyPutAt;
    /* The feed ran short at or in an access unit whose size the stream gives: since when, in guest
     * time, it waits for more (mpeg_feed_waits). */
    int feedWaits;
    uint64_t feedWaitsFrom;
    uint32_t videoDryAt, audioDryAt; /* fedPackets when a getter last found nothing to hand out */
    int h264;                    /* host H.264 backend id (-1 = none) */
    int h264Init, h264Frames;
    int h264Units;               /* access units handed out for decoding */
    int h264Pictureless;         /* units handed out, not in h264Units, that no picture comes of
                                  * (sr_h264_taken_unit_has_picture) and no decode call has had yet */
    int h264Undecoded;           /* units in h264Units that no decode call has had yet */
    int h264Again;               /* units handed out again to decode out what the decoder holds; no decode call has
                                  * had them yet */
    int feedKeepsHeld;           /* the stream ended in a unit that was cut off, and the decoder is not asked for what
                                  * it holds back yet; 0: a stream that ended is drained */
    int avcFrameStatus;         /* 1 when the last AVC decode call produced a picture */
    int defaultFrameWidth, pixelMode;
    uint32_t streamWidth, streamHeight;
    int ycbcrWant;   /* pictures requested through sceMpegAvcDecodeYCbCr */
    int ycbcrLag;    /* pictures the PSP decoder holds back on this path (MPEG_YCBCR_DECODE_LAG) */
    int directLag;   /* one picture for sceMpegAvcDecodeStop */
    int ycbcrStale;  /* host pictures of units taken before a stop or flush, dropped as they come */
    /* The picture of the last unit before an end, taken out of the decoder before a reopen reset
     * it (ycbcr_carry_held), and its size; NULL when none. */
    uint8_t *ycbcrCarry;
    SrH264FrameInfo ycbcrCarryInfo;
    int feedUnitsWrittenOff;   /* units a reopen wrote off with no picture, each one named */
    /* The times of the access units sceMpegAvcDecodeYCbCr took whose pictures have not come out,
     * oldest first: a picture carries the time of the unit it was decoded from (SR_MPEGAV). */
    int64_t ycbcrAuPts[8];
    uint32_t ycbcrAuHead, ycbcrAuCount;
    uint32_t auPacketsDone;   /* ring packets released by real access units */
    int64_t lastAuPts;        /* presentation time of the last real access unit (-1 before any) */
    /* The times of the access units handed out whose pictures have not come out, in the order they
     * were taken (mpeg_unit_time_push), and the time of the last picture sceMpegAvcDecode gave. */
    int64_t unitPts[32];
    int unitPtsCount;
    int64_t lastPicturePts;
    /* The movie's first video time (0 before any), and 1 from a flush until the audio clock has
     * followed the video to the new position (mpeg_audio_follow_video). */
    int64_t videoStartPts;
    int audioFollowsVideo;
    int esBuffers[2];           /* MPEG_DATA_ES_BUFFERS: allocated-flag per ES buffer */
    /* stream map: small fixed table sid -> (type,num,auMode) */
    struct { int used, type, num, auMode; uint32_t sid; } streams[8];
    /* The last ids this context unregistered (0 = empty), oldest overwritten first. */
    uint32_t retiredSids[8];
    uint32_t retiredNext;
    /* ATRAC3+ access units: an audio-only demux of the fed ring bytes, its frames waiting in a
     * FIFO, the frame GetAtracAu holds for the next AtracDecode, and the decoder. */
    int audioStreamNum;          /* the registered ATRAC stream (its PS1 sub-stream id) */
    SrPsmfProducer *audioDemux;
    int audioDemuxFailed, audioDemuxEos;
    /* This stream's first ATRAC failure, and its first dropped backlog, have been named (one line
     * each per registration or flush, not one per process). */
    int audioReported, audioDropReported;
    uint32_t audioFedPackets;    /* ring packets fed to the demux since it (re)started */
    struct { uint8_t *data; uint32_t bytes; } audioFifo[MPEG_ATRAC_FIFO_DEPTH];
    uint32_t audioFifoHead, audioFifoCount;
    uint8_t *audioHeld;
    uint32_t audioHeldBytes;
    Atrac3pBridge *atrac;
    int atracAlign, atracChannels;
    int16_t *audioPcm;
    /* What became of each ATRAC access unit the demux gave (audioAusOut), #279: decoded into the
     * guest's block, refused by the decode, skipped (another stream's, or dropped from a full
     * backlog), or thrown away undecoded when the stream restarted or closed.  With the units still
     * queued or held (mpeg_audio_queued) they add up to audioAusOut. */
    uint64_t audioAusOut, audioDecoded, audioRejected, audioSkipped, audioFlushed;
    /* What became of each picture the host decoder gave (h264Frames), #279: handed to the guest,
     * overwritten by a newer one in the same catching-up call, dropped as a unit taken before a
     * stop or flush, or decoded but refused by the guest-visible checks.  The four add up to
     * h264Frames. */
    uint64_t picDelivered, picSuperseded, picStale, picRejected;
    int unitsNoPicture;   /* units written off, no longer in h264Units: the decoder gave no picture */
} Mpeg;

static Mpeg s_mpeg[8];
static int s_mpegInit = 0;
static uint32_t s_streamIdGen = 1;
static void ycbcr_reset_mpeg(uint32_t mpegAddr);

static Mpeg *mpeg_find(uint32_t mpegAddr) {
    if (!mpegAddr || !sr_guest_span_readable(mpegAddr, 4)) return 0;
    uint32_t h = MEM_R32(mpegAddr);
    for (int i = 0; i < 8; i++) if (s_mpeg[i].used && s_mpeg[i].handle == h) return &s_mpeg[i];
    return 0;
}

/* The MPEG ring-refill callback is a nested host->guest call and shares the
 * frame policy with hle.c's GE marshallers: a per-owner, per-depth frame out of
 * the reserved region. The rest of the marshalling is zeroed state, inherited
 * $gp, $ra = 0, 0xe4 VFPU prefixes and a full caller restore. */
/* ---- ATRAC3+ access units (sceMpegGetAtracAu / sceMpegAtracDecode) ----
 * Registering an ATRAC stream opens an audio-only streaming PSMF producer over the ring packets
 * the game feeds: RingbufferPut hands it the same bytes as the H.264 demux.  Its frames (one
 * ATRAC3+ frame per access unit: an 8-byte 0x0FD0 header, then the frame) wait in a bounded FIFO.
 * GetAtracAu holds the next one for the following AtracDecode, which decodes it with the
 * project's ATRAC3+ bridge into the guest's 8192-byte block (2048 stereo s16 samples; a mono
 * stream is duplicated into both channels, as the host player does).  With no frame ready
 * GetAtracAu reports NO_DATA, and AtracDecode without a held frame, or with a frame the decoder
 * refuses, returns an error: no block is filled with silence that no decoder produced.  The AU
 * clock is the media-engine model as before (firstTimestamp + 4180 per decoded block). */
void sr_psmf_av_note_audio_delivery(uint32_t first, uint32_t bytes, int64_t pts, int pts_valid);
static uint32_t mpeg_contract_error(const char *api, const char *boundary, uint32_t error);

#ifdef SR_MPEG_MEDIA_SELFTEST
static unsigned s_mpeg_atrac_reports;
unsigned sr_mpeg_test_atrac_reports(void) { return s_mpeg_atrac_reports; }
#endif

static void mpeg_audio_report(Mpeg *ctx, const char *what) {
    if (ctx) {
        if (ctx->audioReported) return;
        ctx->audioReported = 1;
    }
#ifdef SR_MPEG_MEDIA_SELFTEST
    s_mpeg_atrac_reports++;
#endif
    const char *why = ctx && ctx->audioDemux ? sr_psmf_producer_fail_reason(ctx->audioDemux) : NULL;
    fprintf(stderr, "MPEG_ATRAC: %s%s%s\n", what, why ? ": " : "", why ? why : "");
}

/* The demultiplexed units the guest has not decoded: those in the FIFO and the held one. */
static uint32_t mpeg_audio_queued(const Mpeg *ctx) {
    return ctx->audioFifoCount + (ctx->audioHeld ? 1u : 0u);
}

static void mpeg_audio_fifo_clear(Mpeg *ctx) {
    ctx->audioFlushed += mpeg_audio_queued(ctx);
    while (ctx->audioFifoCount) {
        free(ctx->audioFifo[ctx->audioFifoHead].data);
        ctx->audioFifo[ctx->audioFifoHead].data = NULL;
        ctx->audioFifoHead = (ctx->audioFifoHead + 1u) % MPEG_ATRAC_FIFO_DEPTH;
        ctx->audioFifoCount--;
    }
    ctx->audioFifoHead = 0;
    free(ctx->audioHeld);
    ctx->audioHeld = NULL;
    ctx->audioHeldBytes = 0;
}

static void mpeg_audio_close(Mpeg *ctx) {
    if (!ctx) return;
    mpeg_audio_fifo_clear(ctx);
    sr_psmf_producer_close(ctx->audioDemux);
    ctx->audioDemux = NULL;
    atrac3p_bridge_destroy(ctx->atrac);
    ctx->atrac = NULL;
    ctx->atracAlign = ctx->atracChannels = 0;
    free(ctx->audioPcm);
    ctx->audioPcm = NULL;
    ctx->audioDemuxFailed = ctx->audioDemuxEos = 0;
    ctx->audioReported = ctx->audioDropReported = 0;
    ctx->audioFedPackets = 0;
}

/* The registered stream's frames carry PS1 sub-stream id 0x00 + its number.  The demux keeps
 * only that sub-stream: a movie with a second ATRAC stream interleaves its packets with the
 * registered one's, and a frame that straddles two packets would otherwise take the other
 * stream's bytes in between. */
static void mpeg_audio_open(Mpeg *ctx, int streamNum) {
    mpeg_audio_close(ctx);
    ctx->audioStreamNum = streamNum;
    ctx->audioDemux = sr_psmf_producer_open_stream(0);
    if (streamNum < 0 || streamNum > 0x0f || !ctx->audioDemux ||
        !sr_psmf_producer_select_streams(ctx->audioDemux, SR_PSMF_STREAM_NONE, 0) ||
        !sr_psmf_producer_select_audio_substream(ctx->audioDemux, (uint8_t)streamNum)) {
        ctx->audioDemuxFailed = 1;
        mpeg_audio_report(ctx, "the registered ATRAC stream cannot be demultiplexed");
    }
}

/* The game refills the ring from another position (sceMpegFlushAllStream). */
static void mpeg_audio_restart(Mpeg *ctx) {
    if (!ctx || !ctx->audioDemux) return;
    mpeg_audio_fifo_clear(ctx);
    sr_psmf_producer_reset(ctx->audioDemux);
    if (ctx->atrac) (void)atrac3p_bridge_reset(ctx->atrac);
    ctx->audioDemuxFailed = sr_psmf_producer_failed(ctx->audioDemux);
    ctx->audioDemuxEos = 0;
    ctx->audioReported = ctx->audioDropReported = 0;
    ctx->audioFedPackets = 0;
}

/* Parse what the demux holds and move the registered stream's frames into the FIFO until it is
 * full; the demux keeps the remaining bytes until GetAtracAu makes room.  Each round parses a
 * bounded number of elements and stops once the parser makes no progress. */
static void mpeg_audio_pump(Mpeg *ctx) {
    if (!ctx->audioDemux || ctx->audioDemuxFailed) return;
    while (ctx->audioFifoCount < MPEG_ATRAC_FIFO_DEPTH) {
        SrPsmfAu au;
        if (sr_psmf_producer_pop(ctx->audioDemux, SR_PSMF_AU_AUDIO, &au)) {
            ctx->audioAusOut++;
            if (au.stream_id != (uint8_t)ctx->audioStreamNum || !au.data || !au.size) {
                ctx->audioSkipped++;
                sr_psmf_au_release(&au);
                continue;
            }
            /* The FIFO takes the access unit's own heap buffer (emit_au allocated it). */
            uint32_t tail = (ctx->audioFifoHead + ctx->audioFifoCount) % MPEG_ATRAC_FIFO_DEPTH;
            ctx->audioFifo[tail].data = au.data;
            ctx->audioFifo[tail].bytes = au.size;
            au.data = NULL;
            au.size = 0;
            ctx->audioFifoCount++;
            sr_psmf_au_release(&au);
            continue;
        }
        uint64_t before = sr_psmf_producer_stream_cursor(ctx->audioDemux);
        int produced = sr_psmf_producer_pump(ctx->audioDemux, 64u);
        if (sr_psmf_producer_failed(ctx->audioDemux)) {
            ctx->audioDemuxFailed = 1;
            mpeg_audio_report(ctx, "the ATRAC stream could not be demultiplexed");
            return;
        }
        if (produced <= 0 && sr_psmf_producer_stream_cursor(ctx->audioDemux) == before) return;
    }
}

/* Bytes put into the audio demux that it has not parsed yet (it parses as far as the FIFO has
 * room, and keeps the rest). */
static uint64_t mpeg_audio_backlog(const Mpeg *ctx) {
    uint64_t fed = sr_psmf_producer_stream_bytes(ctx->audioDemux);
    uint64_t parsed = sr_psmf_producer_stream_cursor(ctx->audioDemux);
    return fed > parsed ? fed - parsed : 0u;
}

static void mpeg_audio_feed(Mpeg *ctx, const uint8_t *bytes, uint32_t len) {
    if (!ctx->audioDemux || ctx->audioDemuxFailed || ctx->audioDemuxEos) return;
    /* A guest that takes no ATRAC unit (the stream is in skip mode, or GetAtracAu is never
     * called) leaves the FIFO full, and the demux then stops parsing while the video keeps the
     * ring moving.  Before the unparsed bytes would reach the demux's buffer limit, which ends
     * the stream for good, the oldest queued frames go (counted as skipped, named once) and the
     * demux parses on, so the audio resumes near the video when the guest takes units again.
     * UNMEASURED MODEL: what a PSP keeps of an untaken audio stream is not measured.  A normal
     * movie's backlog is the ring's packets ahead of the audio, far below this bound. */
    while (ctx->audioFifoCount && (uint64_t)len > SR_PSMF_MAX_PS_BUFFER_BYTES - mpeg_audio_backlog(ctx)) {
        if (!ctx->audioDropReported) {
            ctx->audioDropReported = 1;
            fprintf(stderr, "MPEG_ATRAC: the guest takes no ATRAC unit and the stream's unparsed "
                            "packets reached %u bytes; the oldest queued frames are dropped\n",
                    (unsigned)SR_PSMF_MAX_PS_BUFFER_BYTES);
        }
        free(ctx->audioFifo[ctx->audioFifoHead].data);
        ctx->audioFifo[ctx->audioFifoHead].data = NULL;
        ctx->audioFifoHead = (ctx->audioFifoHead + 1u) % MPEG_ATRAC_FIFO_DEPTH;
        ctx->audioFifoCount--;
        ctx->audioSkipped++;
        mpeg_audio_pump(ctx);
        if (ctx->audioDemuxFailed) return;
    }
    if (sr_psmf_producer_feed_stream(ctx->audioDemux, bytes, len, 0) < 0) {
        ctx->audioDemuxFailed = 1;
        mpeg_audio_report(ctx, "the ATRAC stream demux refused the fed packets");
        return;
    }
    ctx->audioFedPackets += len / MPEG_PACKET_SIZE;
    mpeg_audio_pump(ctx);
}

/* UNMEASURED MODEL (#3386). A title that knows the movie's size can still put fewer packets than
 * the header counts: Patapon 3 puts 4474 of a movie whose header counts 4475, as the pataport
 * project found, and then puts nothing. Its sceMpegRingbufferPut of no packets while the ring has
 * room says the source has run out, as a fill callback that returns fewer packets than it was asked
 * for says it when the size is unknown (#286). With no put since, the feed is closed short of the
 * header's count. A put of nothing into a full ring says only that the ring is full, and one
 * before any packet has been put says only that the title has not started. The signal is this
 * project's reading of that call; no PSP measurement covers it.
 *
 * Nor does a put of nothing close a feed whose bytes end inside a program-stream packet
 * (#3588): the rest of that packet is still to come, so the movie has not ended there, and
 * ending it would cut the packet off in the demuxes. */
static int mpeg_feed_inside_packet(const Mpeg *ctx) {
#if defined(SR_MPEG_HOST_DECODER) || defined(SR_MPEG_MEDIA_SELFTEST)
    /* The video demux parses every whole packet as it is fed. */
    if (ctx->h264Init && ctx->h264 >= 0) return sr_h264_ps_partial_packet_bytes(ctx->h264) != 0;
#endif
    /* The audio demux parses only as far as its FIFO has room, so unparsed bytes there may be
     * whole packets: they count as a packet not yet ended, which keeps the feed open. */
    return ctx->audioDemux && !ctx->audioDemuxFailed && mpeg_audio_backlog(ctx) != 0;
}

static int mpeg_feed_closed_short(const Mpeg *ctx) {
    return ctx->totalPackets && ctx->fedPackets && ctx->fedPackets < ctx->totalPackets &&
           ctx->feedEmptyPut && ctx->feedEmptyPutAt == ctx->fedPackets &&
           !mpeg_feed_inside_packet(ctx);
}

/* A movie that ends short of its header is named once per run, so an early end can be traced. */
static int s_mpeg_feed_closed_short_reported;
static void mpeg_report_feed_closed_short(const Mpeg *ctx) {
    if (s_mpeg_feed_closed_short_reported) return;
    s_mpeg_feed_closed_short_reported = 1;
    fprintf(stderr, "MPEG_FEED: a movie ends at %" PRIu32 " of the %" PRIu32 " packets its header counts, "
                    "after a sceMpegRingbufferPut of no packets with room in the ring "
                    "(unmeasured model, #3386)\n", ctx->fedPackets, ctx->totalPackets);
}

/* The feed of a movie whose size is unknown has run short: the last put's fill callback returned fewer
 * packets than it was asked for, and no packet has been put since (mpeg_feed_stopped). As above, a feed
 * whose bytes end inside a program-stream packet has not ended. */
static int mpeg_feed_ran_short(const Mpeg *ctx) {
    return !ctx->totalPackets && ctx->feedShort && ctx->feedShortAt == ctx->fedPackets &&
           !mpeg_feed_inside_packet(ctx);
}

/* How long a movie waits for the rest of its data before it is over, in guest time. Not measured:
 * it is longer than a read that is only slow, and a file that stops inside a picture holds its last
 * whole one that long. */
#define MPEG_FEED_WAIT_US 1000000u

/* UNMEASURED MODEL. The PSP takes the size of every access unit from the stream (psmf_producer.c),
 * so it can tell a picture that is not all there yet, and a decoder is not asked for what it holds
 * back while more may come. Here a feed that has run short waits MPEG_FEED_WAIT_US for more before it
 * is over, when the stream gives those sizes. 1 while it waits. */
static int s_mpeg_feed_waits_reported;   /* named once per run */
static int mpeg_feed_waits(Mpeg *ctx) {
    const uint64_t now = sched_vtime_us();
    if (!ctx->feedWaits) {
        if (!s_mpeg_feed_waits_reported) {
            s_mpeg_feed_waits_reported = 1;
            fprintf(stderr, "MPEG_FEED: a movie ran short at %" PRIu32 " packets and waits for more: the "
                            "sizes its stream gives tell whether its last picture is whole (unmeasured model)\n",
                    ctx->fedPackets);
        }
        ctx->feedWaits = 1;
        ctx->feedWaitsFrom = now;
    }
    return now - ctx->feedWaitsFrom < MPEG_FEED_WAIT_US;
}

/* The last unit of a stream stays open in the demux, since only the next one would end it. Every
 * packet the header counts being in says nothing yet: a title that loops a movie keeps putting
 * packets past that count, from the start of the file, as slowly as it likes. The stream has ended
 * once a title that was told there is no data comes back without having put anything. */
static int mpeg_feed_stopped(const Mpeg *ctx, uint32_t *dryAt) {
    /* UNMEASURED MODEL (#286). A guest PSMF player that parses the header with its own psmf
     * module never calls sceMpegQueryStreamOffset, so the stream size stays unknown. Its feed has
     * ended when the last put's fill callback returned fewer packets than it was asked for (the
     * source ran out) and no packet has been put since; the caller asks only after a
     * sceMpegGetAvcAu found no complete access unit. The demux then closes its last unit and the
     * ring's last packets leave with it, so the ring reads empty, which such a player waits for.
     * Reference: PPSSPP reads end of data as end of stream (its MediaEngine read callback returns
     * 0 bytes and FFmpeg's demuxer takes that as EOF). No PSP measurement covers this yet: a probe
     * of the last-unit behaviour needs a game-context AV load on the PSP. */
    if (!ctx->totalPackets) return mpeg_feed_ran_short(ctx);
    if (ctx->fedPackets < ctx->totalPackets && !mpeg_feed_closed_short(ctx)) return 0;
    if (*dryAt == ctx->fedPackets) return 1;
    *dryAt = ctx->fedPackets;
    return 0;
}

/* Every complete frame is out and the feed has stopped with the whole movie put since the demux
 * (re)started, or closed short of it: the demux may close its last frame. Audio runs out long
 * before the video does, with the ring full and no room to put, so a movie's video says when it
 * has ended. */
static void mpeg_audio_close_stream(Mpeg *ctx) {
    if (!ctx->audioDemux || ctx->audioDemuxFailed || ctx->audioDemuxEos || ctx->audioFifoCount ||
        !ctx->totalPackets ||
        (ctx->audioFedPackets < ctx->totalPackets && !mpeg_feed_closed_short(ctx))) return;
    if (ctx->h264Init && ctx->h264 >= 0 ? !ctx->streamEnded : !mpeg_feed_stopped(ctx, &ctx->audioDryAt))
        return;
    if (mpeg_feed_closed_short(ctx)) mpeg_report_feed_closed_short(ctx);
    ctx->audioDemuxEos = 1;
    if (sr_psmf_producer_feed_stream(ctx->audioDemux, NULL, 0, 1) < 0) {
        ctx->audioDemuxFailed = 1;
        mpeg_audio_report(ctx, "the ATRAC stream ended inside an incomplete packet");
        return;
    }
    mpeg_audio_pump(ctx);
}

/* Decode one held frame into ctx->audioPcm as 2048 stereo samples.  Returns 0 or the error the
 * caller reports. */
static uint32_t mpeg_audio_decode_frame(Mpeg *ctx, const uint8_t *frame, uint32_t bytes, uint32_t init) {
    if (bytes <= 8u || frame[0] != 0x0fu || frame[1] != 0xd0u)
        return mpeg_contract_error("sceMpegAtracDecode", "the access unit is not an ATRAC3+ frame",
                                   SCE_MPEG_ERROR_INVALID_VALUE);
    uint32_t frame_size = sr_psmf_audio_frame_bytes(frame);
    if (frame_size != bytes)
        return mpeg_contract_error("sceMpegAtracDecode", "the frame header disagrees with the access unit",
                                   SCE_MPEG_ERROR_INVALID_VALUE);
    /* Bytes 2-3 are the low half of the ATRAC3+ codec word (sample-rate code, channel id, frame
     * size; PSMF movies carry 0x285C, 44.1 kHz stereo), so the decoder is set up from the frame
     * itself.  A guest PSMF player never hands sceMpeg the PSMF header, so the stream table is
     * not available here. */
    int channels = (frame[2] >> 2) & 7;
    if (channels < 1 || channels > 2)
        return mpeg_contract_error("sceMpegAtracDecode", "the frame header names no mono or stereo layout",
                                   SCE_MPEG_ERROR_INVALID_VALUE);
    int data = (int)(frame_size - 8u);
    if (!ctx->atrac || ctx->atracAlign != data || ctx->atracChannels != channels) {
        atrac3p_bridge_destroy(ctx->atrac);
        ctx->atrac = NULL;
        if (atrac3p_bridge_create(channels, data, &ctx->atrac) != 0) {
            ctx->atrac = NULL;
            return mpeg_contract_error("sceMpegAtracDecode", "no ATRAC3+ decoder for this frame size",
                                       SCE_MPEG_ERROR_INVALID_VALUE);
        }
        ctx->atracAlign = data;
        ctx->atracChannels = channels;
    } else if (init) {
        (void)atrac3p_bridge_reset(ctx->atrac);
    }
    if (!ctx->audioPcm &&
        !(ctx->audioPcm = (int16_t *)malloc(MPEG_ATRAC_ES_OUTPUT_SIZE)))
        return mpeg_contract_error("sceMpegAtracDecode", "no host memory for the decoded block",
                                   SCE_MPEG_ERROR_NO_MEMORY);
    int samples = 0;
    if (atrac3p_bridge_decode(ctx->atrac, frame + 8, data, ctx->audioPcm, &samples) != 0 ||
        samples != (int)(MPEG_ATRAC_ES_OUTPUT_SIZE / 4u))
        return mpeg_contract_error("sceMpegAtracDecode", "the ATRAC3+ frame did not decode to one block",
                                   SCE_MPEG_ERROR_INVALID_VALUE);
    if (channels == 1)
        for (int i = samples - 1; i >= 0; i--) {
            ctx->audioPcm[i * 2] = ctx->audioPcm[i];
            ctx->audioPcm[i * 2 + 1] = ctx->audioPcm[i];
        }
    return 0;
}

/* *stopped is set when the callback did not run to a result the caller may use: no CPU state to
 * run it on, no nested guest-call frame (nested_frames.h: "do not dispatch"), or a callback that
 * ended the run.  Its 0 is then no answer from the guest, and the run stops by name. */
static uint32_t call_guest3(CpuState *s, uint32_t fn, uint32_t a0, uint32_t a1, uint32_t a2,
                            int *stopped) {
    uint32_t frame_sp = 0;
    int frame = -1;
    *stopped = 0;
    if (!s || !fn) {
        fprintf(stderr, "MPEG_CALL_GUEST: fn=0x%08" PRIx32 " has no CPU state to run on; "
                        "it is not called\n", fn);
        *stopped = 1;
        return 0;
    }
    if (!sr_nested_frame_acquire(sched_current_uid(), &frame_sp, &frame)) {
        fprintf(stderr, "MPEG_CALL_GUEST: fn=0x%08" PRIx32 " refused -- no nested guest-call frame "
                        "available (cur_uid=0x%" PRIx32 "); the run stops here\n",
                fn, sched_current_uid());
        s->flow_kind = SR_FLOW_FATAL;
        s->flow_target = fn;
        *stopped = 1;
        return 0;
    }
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
    s->pc = fn;   /* the callback's first pc is its entry */
    atomic_store_explicit(&sr_timeslice, 20000, memory_order_relaxed);
    SrAotReturnBoundaryScope boundary_scope;
    sr_aot_return_boundary_scope_begin(&boundary_scope, save.r[29], frame_sp);
    dispatch_from_host(s, fn);
    uint32_t ret = s->r[2];
    int boundary_scope_failed = sr_aot_return_boundary_scope_end(
        s, &boundary_scope, "MPEG guest callback");
    uint32_t callback_flow_kind = s->flow_kind;
    uint32_t callback_flow_target = s->flow_target;
    memcpy(s, &save, sizeof(CpuState));
    if (boundary_scope_failed || callback_flow_kind == SR_FLOW_FATAL) {
        s->flow_kind = SR_FLOW_FATAL;
        s->flow_target = callback_flow_target;
        *stopped = 1;
    }
    /* Returning to the interrupted context ends any ll..sc window it had open. */
    sr_cpu_link_clear(s);
    atomic_store_explicit(&sr_timeslice, save_slice, memory_order_relaxed);
    (void)sr_nested_frame_release(frame);
    return ret;
}

/* big-endian 32 read from guest memory (PSMF header is big-endian) */
static uint32_t be32(uint32_t a) {
    return ((uint32_t)MEM_R8(a) << 24) | ((uint32_t)MEM_R8(a+1) << 16) | ((uint32_t)MEM_R8(a+2) << 8) | MEM_R8(a+3);
}
/* PSMF 6-byte timestamp: all six bytes, the low five big-endian and the first at bit 36, as
 * PPSSPP getMpegTimeStamp and hle_mpeg.c psmf_be_timestamp read it (00 00 00 01 5F 90 is 90000). */
static int64_t mpeg_ts(uint32_t a) {
    return ((int64_t)MEM_R8(a) << 36) | ((int64_t)MEM_R8(a+1) << 32) | ((int64_t)MEM_R8(a+2) << 24) |
           ((int64_t)MEM_R8(a+3) << 16) | ((int64_t)MEM_R8(a+4) << 8) | (int64_t)MEM_R8(a+5);
}

static uint32_t mpeg_contract_error(const char *api, const char *boundary, uint32_t error) {
    fprintf(stderr, "MPEG_CONTRACT: %s: %s; in the works (#302)\n", api, boundary);
    return error;
}

static uint32_t h264_backend_error(const char *api) {
    fprintf(stderr, "H264_CONTRACT: %s: %s\n", api,
            sr_h264_backend_unavailable_reason());
    return SCE_MPEG_ERROR_NO_DATA;
}

static int getMpegVersion(uint32_t raw) {
    switch (raw) {
        case 0x32313030: return 0; case 0x33313030: return 1;
        case 0x34313030: return 2; case 0x35313030: return 3; default: return -1;
    }
}

/* AnalyzeMpeg: parse the PSMF header at bufferAddr into the context. */
static void analyze(uint32_t buffer, Mpeg *ctx) {
    /* The same header again is the same movie: a title that seeks can ask for it on either side of
     * its flush, and the audio still follows the video from the movie's start (#279). */
    const int sameMovie = ctx->magic == MEM_R32(buffer) &&
        ctx->rawVersion == MEM_R32(buffer + PSMF_STREAM_VERSION_OFFSET) &&
        ctx->offset == be32(buffer + PSMF_STREAM_OFFSET_OFFSET) &&
        ctx->streamSize == be32(buffer + PSMF_STREAM_SIZE_OFFSET) &&
        ctx->firstTimestamp == mpeg_ts(buffer + PSMF_FIRST_TIMESTAMP_OFFSET) &&
        ctx->lastTimestamp == mpeg_ts(buffer + PSMF_LAST_TIMESTAMP_OFFSET);
    /* magic is stored little-endian in memory but compared as PSMF_MAGIC ('PSMF' LE) */
    ctx->magic = MEM_R32(buffer);
    ctx->rawVersion = MEM_R32(buffer + PSMF_STREAM_VERSION_OFFSET);
    ctx->version = getMpegVersion(ctx->rawVersion);
    ctx->offset = be32(buffer + PSMF_STREAM_OFFSET_OFFSET);
    ctx->streamSize = be32(buffer + PSMF_STREAM_SIZE_OFFSET);
    ctx->firstTimestamp = mpeg_ts(buffer + PSMF_FIRST_TIMESTAMP_OFFSET);
    ctx->lastTimestamp = mpeg_ts(buffer + PSMF_LAST_TIMESTAMP_OFFSET);
    ctx->videoPts = 0; ctx->audioPts = 0; ctx->videoEnd = 0;
    if (!sameMovie) { ctx->videoStartPts = 0; ctx->audioFollowsVideo = 0; }
    ctx->streamWidth = 0; ctx->streamHeight = 0;
    if (sr_guest_span_readable(buffer, PSMF_AVC_HEIGHT_OFFSET + 1u)) {
        uint32_t macroblocksWide = MEM_R8(buffer + PSMF_AVC_WIDTH_OFFSET);
        uint32_t macroblocksHigh = MEM_R8(buffer + PSMF_AVC_HEIGHT_OFFSET);
        if (!(macroblocksWide && macroblocksHigh &&
              u32_mul_checked(macroblocksWide, 16u, &ctx->streamWidth) &&
              u32_mul_checked(macroblocksHigh, 16u, &ctx->streamHeight) &&
              ctx->streamWidth <= MPEG_MAX_DIMENSION && ctx->streamHeight <= MPEG_MAX_DIMENSION))
            ctx->streamWidth = ctx->streamHeight = 0;
    }
    ctx->fedPackets = 0;
    /* Whole-movie packet count from the PSMF stream size; the movie ends when the game has fed
     * this many packets into the ring and they have been consumed (real EOF, not a header
     * timestamp which only covers the first segment). */
    ctx->totalPackets = ctx->streamSize / 2048u;
    ctx->streamEnded = 0;
    ctx->feedShort = 0;
    ctx->feedEmptyPut = 0;
    ctx->feedWaits = 0;
    ctx->videoDryAt = ctx->audioDryAt = 0;
}

/* ---- SceMpegAu (auAddr): pts/dts stored as 32-bit-word-swapped s64 ---- */
static void au_write_pts(uint32_t auAddr, int off, int64_t v) {
    /* PPSSPP write(): pts = (lo<<32)|hi, then store. i.e. swap the two 32-bit halves. */
    uint32_t lo = (uint32_t)v, hi = (uint32_t)((uint64_t)v >> 32);
    MEM_W32(auAddr + (uint32_t)off, hi);          /* swapped: high word first */
    MEM_W32(auAddr + (uint32_t)off + 4, lo);
}

/* The presentation time the guest holds for an access unit (the inverse of au_write_pts);
 * -1 when the AU carries none. */
static int64_t au_read_pts(uint32_t auAddr) {
    uint64_t v = ((uint64_t)MEM_R32(auAddr) << 32) | MEM_R32(auAddr + 4u);
    return (int64_t)v;
}

/* Presentation-boundary measurement (hle.c, SR_MPEGAV): a decoded picture now sits in guest
 * memory at [first, first + bytes) with this 90 kHz presentation time. */
void sr_psmf_av_note_video_delivery(uint32_t first, uint32_t bytes, int64_t pts, int pts_valid);
int sr_psmf_av_active(void);   /* SR_MPEGAV: the picture hashes below are kept only for it */
/* Movie captions (ace.h, hle_mpeg.c): decoder `owner` starts the movie whose PSMF header is at
 * `header` in guest memory; it delivered its next picture. Both do nothing without captions=on. */
void sr_movie_caption_start(uint32_t owner, uint32_t header);
void sr_movie_caption_picture(uint32_t owner);
/* A movie picture now sits at [first, first + bytes) (ge_shared.h): the texture dump skips it. */
void sr_video_frame_note(uint32_t first, uint32_t bytes);

static uint32_t h264_demux_error(Mpeg *ctx, uint32_t auAddr) {
    if (ctx && !ctx->h264DemuxErrorReported) {
        ctx->h264DemuxErrorReported = 1;
        fprintf(stderr, "H264_CONTRACT: sceMpegGetAvcAu: program-stream demux rejected input\n");
    }
    au_write_pts(auAddr, 0, -1);
    au_write_pts(auAddr, 8, -1);
    return SCE_MPEG_ERROR_NO_DATA;
}

/* ================= exported handlers (called from hle.c) ================= */
/* Each returns the v0 value; out-params are written to guest memory directly. */

/* PSP-HLE-MPEG-LIFECYCLE-001, case 260. A refused Finish changes nothing. */
int hle_mpeg_ready(void);
unsigned psmf_live_players(void);
static uint32_t mpeg_not_ready(const char *api, const char *why) {
    fprintf(stderr, "%s: %s (0x80618009)\n", api, why);
    return SCE_MPEG_ERROR_NOT_YET_INIT;
}

uint32_t mpeg_init(void) {
    if (s_mpegInit) {
        fprintf(stderr, "sceMpegInit: already initialised (0x80618005)\n");
        return 0x80618005u;
    }
    s_mpegInit = 1;
    return 0;
}
int mpeg_is_init(void) { return s_mpegInit; }

uint32_t mpeg_finish(void) {
    if (!s_mpegInit) return mpeg_not_ready("sceMpegFinish", "not initialised");
    for (int i = 0; i < 8; i++)
        if (s_mpeg[i].used) return mpeg_not_ready("sceMpegFinish", "live handle");
    /* Inferred from PSP-HLE-PSMF-PLAYER-001. The host player has no separate MPEG handle. */
    if (psmf_live_players()) return mpeg_not_ready("sceMpegFinish", "live player");
    s_mpegInit = 0;
    return 0;
}

/* LoadExec and module unload discard the library even with handles still open. */
static void mpeg_release(Mpeg *ctx, const char *reason);
void mpeg_reset(void) {
    for (int i = 0; i < 8; i++) if (s_mpeg[i].used) mpeg_release(&s_mpeg[i], "reset");
    memset(s_mpeg, 0, sizeof(s_mpeg));
    s_mpegInit = 0;
}

uint32_t mpeg_query_mem_size(uint32_t outAddr) {
    if (outAddr) MEM_W32(outAddr, MPEG_MEMSIZE_0105);
    return 0;
}
uint32_t mpeg_ringbuffer_query_mem_size(uint32_t packets) {
    uint32_t bytes;
    return u32_mul_checked(packets, MPEG_RING_BYTES_PER_PKT, &bytes) ? bytes : UINT32_MAX;
}

/* Inverse of mpeg_ringbuffer_query_mem_size: how many whole packets a buffer of
 * `mem_size` bytes holds. */
uint32_t mpeg_ringbuffer_query_pack_num(uint32_t mem_size) {
    return mem_size / MPEG_RING_BYTES_PER_PKT;
}

uint32_t mpeg_ringbuffer_construct(uint32_t ring, uint32_t numPackets, uint32_t data, uint32_t size,
                                   uint32_t cbAddr, uint32_t cbArg) {
    uint32_t dataBytes, requiredBytes, dataUpper;
    if (!ring || !sr_guest_span_writable(ring, RB_BYTES)) return 0x80020003u;
    if ((int32_t)size < 0) return SCE_MPEG_ERROR_NO_MEMORY;
    if (!u32_mul_checked(numPackets, MPEG_PACKET_SIZE, &dataBytes) ||
        !u32_mul_checked(numPackets, MPEG_RING_BYTES_PER_PKT, &requiredBytes) ||
        !u32_add_checked(data, dataBytes, &dataUpper) ||
        (dataBytes && !sr_guest_span_writable(data, dataBytes)) ||
        requiredBytes > size)
        return SCE_MPEG_ERROR_NO_MEMORY;
    rb_set(ring, RB_packets, numPackets);
    rb_set(ring, RB_packetsRead, 0);
    rb_set(ring, RB_packetsWritePos, 0);
    rb_set(ring, RB_packetsAvail, 0);
    rb_set(ring, RB_packetSize, 2048);
    rb_set(ring, RB_data, data);
    rb_set(ring, RB_callback_addr, cbAddr);
    rb_set(ring, RB_callback_args, cbArg);
    rb_set(ring, RB_dataUpperBound, dataUpper);
    rb_set(ring, RB_mpeg, 0);
    return 0;
}

static void mpeg_pictures_report_all(const char *reason);
void sr_psmf_av_set_pictures_report(void (*report)(const char *reason));
static void mpeg_pictures_report(const Mpeg *ctx, const char *reason);

/* Tear a live context down and free its slot (sceMpegDelete, reset, or a create
 * over its handle). */
static void mpeg_release(Mpeg *ctx, const char *reason) {
    mpeg_pictures_report(ctx, reason);
    sr_movie_forget_owner(ctx->guestAddr);   /* its pictures are no longer movie frames (#2111) */
    ace_captions_forget(ctx->guestAddr);
#if defined(SR_MPEG_HOST_DECODER) || defined(SR_MPEG_MEDIA_SELFTEST)   /* the guard of the create in Put */
    if (ctx->h264 >= 0) { sr_h264_destroy(ctx->h264); ctx->h264 = -1; }
#endif
    ycbcr_reset_mpeg(ctx->guestAddr);
    free(ctx->ycbcrCarry);
    ctx->ycbcrCarry = NULL;
    mpeg_audio_close(ctx);
    ctx->used = 0;
    NK_PORT_EVENT(NK_PORT_MOVIE_DELETED, ctx->guestAddr, 0u, NULL);
}

uint32_t mpeg_create(uint32_t mpegAddr, uint32_t dataPtr, uint32_t size, uint32_t ringAddr,
                     uint32_t frameWidth, uint32_t mode, uint32_t ddrTop) {
    (void)mode; (void)ddrTop;
    if (!hle_mpeg_ready()) return mpeg_not_ready("sceMpegCreate", "not initialised");
    if (!mpegAddr) return (uint32_t)-1;
    if (size < MPEG_MEMSIZE_0105) return SCE_MPEG_ERROR_NO_MEMORY;

    RingState ring;
    if (ringAddr && !rb_read_valid(ringAddr, &ring, 1)) return SCE_MPEG_ERROR_INVALID_VALUE;

    /* handle = dataPtr + 0x30.  The host context is found before any guest write, so a create
     * refused for want of one leaves *mpegAddr, the struct and the ring as they were.  A live
     * context with the same handle is the same guest object made again: it is torn down and its
     * slot reused, so one handle never names two contexts. */
    uint32_t h = dataPtr + 0x30;
    Mpeg *ctx = 0;
    for (int i = 0; i < 8; i++) if (s_mpeg[i].used && s_mpeg[i].handle == h) { ctx = &s_mpeg[i]; break; }
    if (ctx) {
        fprintf(stderr, "MPEG: sceMpegCreate over the live context of handle 0x%08" PRIx32
                        " (mpeg=0x%08" PRIx32 "): that context is deleted first\n", h, ctx->guestAddr);
        mpeg_release(ctx, "re-create");
    } else {
        for (int i = 0; i < 8; i++) if (!s_mpeg[i].used) { ctx = &s_mpeg[i]; break; }
    }
    if (!ctx) return SCE_MPEG_ERROR_NO_MEMORY;

    if (ringAddr) {
        rb_set(ringAddr, RB_packetsAvail,
               ring.packets - (ring.dataUpper - ring.data) / ring.packetSize);
        rb_set(ringAddr, RB_mpeg, mpegAddr);
    }
    /* Write the handle at *mpegAddr and lay down the fake struct. */
    MEM_W32(mpegAddr, h);
    const char *lib = "LIBMPEG\0"; for (int i = 0; i < 8; i++) MEM_W8(h + (uint32_t)i, (uint8_t)lib[i]);
    const char *v = "001\0"; for (int i = 0; i < 4; i++) MEM_W8(h + 8 + (uint32_t)i, (uint8_t)v[i]);
    MEM_W32(h + 12, (uint32_t)-1);
    if (ringAddr) { MEM_W32(h + 16, ringAddr); MEM_W32(h + 20, rb_get(ringAddr, RB_dataUpperBound)); }

    memset(ctx, 0, sizeof(*ctx));
    ctx->used = 1; ctx->handle = h; ctx->guestAddr = mpegAddr; ctx->ringAddr = ringAddr;
    ctx->defaultFrameWidth = (int)frameWidth; ctx->pixelMode = 3;
    ctx->lastAuPts = -1;
    ctx->h264 = -1;
    sr_psmf_av_set_pictures_report(mpeg_pictures_report_all);
    NK_PORT_EVENT(NK_PORT_MOVIE_CREATED, mpegAddr, 0u, NULL);
    return 0;
}

/* #279: one line per context with what became of its access units and pictures.  units: video
 * units handed out to be decoded, each one decoded, held or no_picture; decoded: pictures the host
 * decoder gave, each delivered, superseded, stale or rejected (see the Mpeg fields); held: units
 * whose picture the decoder had not given (a host decoder's own delay, or the held unit at a stop);
 * no_picture: units written off at an end because the decoder gave none.  audio_units: ATRAC access
 * units demultiplexed, each one decoded, rejected, skipped, flushed or still queued. */
static int mpeg_pictures_line(const Mpeg *ctx, const char *reason, char *line, size_t cap) {
    const int held = ctx->h264Units > ctx->h264Frames ? ctx->h264Units - ctx->h264Frames : 0;
    return snprintf(line, cap,
                    "MPEG_PICTURES: reason=%s mpeg=0x%08" PRIx32 " units=%d decoded=%d delivered=%llu"
                    " superseded=%llu stale=%llu rejected=%llu held=%d no_picture=%d audio_units=%llu"
                    " audio_decoded=%llu audio_rejected=%llu audio_skipped=%llu audio_flushed=%llu"
                    " audio_queued=%" PRIu32 "\n",
                    reason, ctx->guestAddr, ctx->h264Units + ctx->unitsNoPicture, ctx->h264Frames,
                    (unsigned long long)ctx->picDelivered, (unsigned long long)ctx->picSuperseded,
                    (unsigned long long)ctx->picStale, (unsigned long long)ctx->picRejected, held,
                    ctx->unitsNoPicture, (unsigned long long)ctx->audioAusOut,
                    (unsigned long long)ctx->audioDecoded, (unsigned long long)ctx->audioRejected,
                    (unsigned long long)ctx->audioSkipped, (unsigned long long)ctx->audioFlushed,
                    mpeg_audio_queued(ctx));
}

#ifdef SR_MPEG_MEDIA_SELFTEST
static unsigned s_mpeg_picture_lines;
unsigned sr_mpeg_test_picture_lines(void) { return s_mpeg_picture_lines; }
static char s_mpeg_last_picture_line[512];
const char *sr_mpeg_test_last_picture_line(void) { return s_mpeg_last_picture_line; }
#endif

/* Printed with SR_MPEGAV (the presentation-boundary measurement), for a context that decoded or
 * handed out anything. */
static void mpeg_pictures_report(const Mpeg *ctx, const char *reason) {
    if (!ctx || !ctx->used || !sr_psmf_av_active()) return;
    if (!ctx->h264Units && !ctx->unitsNoPicture && !ctx->h264Frames && !ctx->audioAusOut) return;
    char line[512];
    int n = mpeg_pictures_line(ctx, reason, line, sizeof(line));
    if (n > 0 && (size_t)n < sizeof(line)) fputs(line, stderr);
#ifdef SR_MPEG_MEDIA_SELFTEST
    s_mpeg_picture_lines++;
    memcpy(s_mpeg_last_picture_line, line, sizeof(line));
#endif
}

/* Every live context's line, from the end-of-run A/V report (hle_mpeg.c psmf_av_final, which
 * mpeg_create registers this with). */
static void mpeg_pictures_report_all(const char *reason) {
    for (int i = 0; i < 8; i++) mpeg_pictures_report(&s_mpeg[i], reason);
}

#ifdef SR_MPEG_HOST_DECODER   /* the guard of the decode calls */
/* The decoder is drained at the end of the stream: the units it gave no picture for never will. */
static void mpeg_units_write_off(Mpeg *ctx) {
    if (ctx->h264Units > ctx->h264Frames) ctx->unitsNoPicture += ctx->h264Units - ctx->h264Frames;
    ctx->h264Units = ctx->h264Frames;
    ctx->directLag = ctx->h264Undecoded = 0;
    ctx->ycbcrStale = 0;
    ctx->unitPtsCount = 0;
}
#endif

/* A decode call took the unit the game got last. One that is handed out again is no new one, unless the game
 * never decoded the first. */
static void mpeg_unit_decoded(Mpeg *ctx) {
    if (!ctx->h264Again) ctx->videoPts += videoTimestampStep;
    if (!ctx->h264Pictureless && ctx->h264Undecoded) ctx->h264Undecoded--;
}

uint32_t mpeg_delete(uint32_t mpegAddr) {
    Mpeg *ctx = mpeg_find(mpegAddr);
    if (!ctx) return (uint32_t)-1;
    mpeg_release(ctx, "delete");
    return 0;
}

uint32_t mpeg_query_stream_offset(uint32_t mpegAddr, uint32_t bufferAddr, uint32_t offsetAddr) {
    Mpeg *ctx = mpeg_find(mpegAddr);
    if (!ctx || !bufferAddr || !offsetAddr) return (uint32_t)-1;
    analyze(bufferAddr, ctx);
    if (ctx->magic != PSMF_MAGIC) { MEM_W32(offsetAddr, 0); return SCE_MPEG_ERROR_INVALID_VALUE; }
    if (ctx->version < 0) { MEM_W32(offsetAddr, 0); return SCE_MPEG_ERROR_BAD_VERSION; }
    if ((ctx->offset & 2047) != 0 || ctx->offset == 0) { MEM_W32(offsetAddr, 0); return SCE_MPEG_ERROR_INVALID_VALUE; }
    MEM_W32(offsetAddr, ctx->offset);
    sr_movie_caption_start(ctx->guestAddr, bufferAddr);
    return 0;
}

uint32_t mpeg_query_stream_size(uint32_t bufferAddr, uint32_t sizeAddr) {
    if (!bufferAddr || !sizeAddr) return (uint32_t)-1;
    Mpeg tmp; memset(&tmp, 0, sizeof(tmp));
    analyze(bufferAddr, &tmp);
    if (tmp.magic != PSMF_MAGIC) { MEM_W32(sizeAddr, 0); return SCE_MPEG_ERROR_INVALID_VALUE; }
    if ((tmp.offset & 2047) != 0) { MEM_W32(sizeAddr, 0); return SCE_MPEG_ERROR_INVALID_VALUE; }
    MEM_W32(sizeAddr, tmp.streamSize);
    return 0;
}

uint32_t mpeg_regist_stream(uint32_t mpegAddr, uint32_t streamType, uint32_t streamNum) {
    Mpeg *ctx = mpeg_find(mpegAddr);
    if (!ctx) return (uint32_t)-1;
    if (streamType == MPEG_ATRAC_STREAM || streamType == MPEG_AUDIO_STREAM)
        mpeg_audio_open(ctx, (int)streamNum);
    uint32_t sid = s_streamIdGen++;
    for (int i = 0; i < 8; i++) if (!ctx->streams[i].used) {
        ctx->streams[i].used = 1; ctx->streams[i].type = (int)streamType;
        ctx->streams[i].num = (int)streamNum; ctx->streams[i].sid = sid;
        ctx->streams[i].auMode = MPEG_AU_MODE_DECODE;
        break;
    }
    return sid;
}
/* sceMpegMallocAvcEsBuf: PPSSPP keeps a couple of flags rather than really allocating; returns a
 * 1-based ES-buffer index (non-zero) the game treats as a valid handle, or 0 if none is free.
 * A game reads 0 as a failed allocation and tears the movie down. */
uint32_t mpeg_malloc_avc_es_buf(uint32_t mpegAddr) {
    Mpeg *ctx = mpeg_find(mpegAddr);
    if (!ctx) return (uint32_t)-1;
    for (int i = 0; i < 2; i++) if (!ctx->esBuffers[i]) { ctx->esBuffers[i] = 1; return (uint32_t)(i + 1); }
    return 0;
}
/* sceMpegFreeAvcEsBuf: index 0, which Malloc never returns, is refused with INVALID_VALUE; any
 * other index outside 1..2 is ignored and answered 0 (hrydgard/ppsspp
 * caa91b54b53585811b0fd84405ea04aec72a952b, Core/HLE/sceMpeg.cpp, sceMpegFreeAvcEsBuf;
 * PPSSPP-derived, not PSP-measured). */
uint32_t mpeg_free_avc_es_buf(uint32_t mpegAddr, uint32_t esBuf) {
    Mpeg *ctx = mpeg_find(mpegAddr);
    if (!ctx) return (uint32_t)-1;
    if (esBuf == 0) return SCE_MPEG_ERROR_INVALID_VALUE;
    if (esBuf >= 1 && esBuf <= 2) ctx->esBuffers[esBuf - 1] = 0;
    return 0;
}
/* sceMpegInitAu(mpeg, esBuffer, auAddr): initialise the SceMpegAu at auAddr. AVC buffers get
 * esSize=2048/dts=0; the others (Atrac) get esSize=2112/dts=-1. esBuffer is zeroed (PPSSPP abuses
 * it for the stream id later). pts/dts are stored 32-bit-word-swapped (au_write_pts). */
/* sceMpegQueryAtracEsSize(mpeg, esSizeAddr, outSizeAddr): ES packet size 2112, decoded output
 * size 8192 (PPSSPP MPEG_ATRAC_ES_SIZE / MPEG_ATRAC_ES_OUTPUT_SIZE; pspautotests
 * tests/video/mpeg/basic.expected, rev ea71108f, records 0x840 and 0x2000 on a PSP).  Either
 * output word missing, unwritable or not 4-aligned is refused with -1 before the handle is looked
 * at, and nothing is written (hrydgard/ppsspp caa91b54b53585811b0fd84405ea04aec72a952b,
 * Core/HLE/sceMpeg.cpp, sceMpegQueryAtracEsSize; PPSSPP-derived, not PSP-measured). */
uint32_t mpeg_query_atrac_es_size(uint32_t mpegAddr, uint32_t esSizeAddr, uint32_t outSizeAddr) {
    if ((esSizeAddr & 3u) || (outSizeAddr & 3u) || !esSizeAddr || !outSizeAddr ||
        !sr_guest_span_writable(esSizeAddr, 4u) || !sr_guest_span_writable(outSizeAddr, 4u))
        return (uint32_t)-1;
    Mpeg *ctx = mpeg_find(mpegAddr);
    if (!ctx) return (uint32_t)-1;
    MEM_W32(esSizeAddr, MPEG_ATRAC_ES_SIZE);
    MEM_W32(outSizeAddr, MPEG_ATRAC_ES_OUTPUT_SIZE);
    return 0;
}
uint32_t mpeg_init_au(uint32_t mpegAddr, uint32_t esBuffer, uint32_t auAddr) {
    Mpeg *ctx = mpeg_find(mpegAddr);
    if (!ctx) return (uint32_t)-1;
    int isAvc = (esBuffer >= 1 && esBuffer <= 2 && ctx->esBuffers[esBuffer - 1]);
    au_write_pts(auAddr, 0, 0);                             /* pts = 0 */
    au_write_pts(auAddr, 8, isAvc ? 0 : -1);                /* dts: AVC 0, Atrac UNKNOWN(-1) */
    MEM_W32(auAddr + 16, 0);                                /* esBuffer */
    MEM_W32(auAddr + 20, isAvc ? MPEG_AVC_ES_SIZE : MPEG_ATRAC_ES_SIZE);
    return 0;
}
static int mpeg_stream_is_audio(int type) {
    return type == MPEG_ATRAC_STREAM || type == MPEG_AUDIO_STREAM;
}
uint32_t mpeg_unregist_stream(uint32_t mpegAddr, uint32_t sid) {
    Mpeg *ctx = mpeg_find(mpegAddr);
    if (ctx) for (int i = 0; i < 8; i++) if (ctx->streams[i].used && ctx->streams[i].sid == sid) {
        /* The audio demux belongs to the last registered ATRAC stream (mpeg_audio_open): it closes
         * only when the stream going away is that one and no other registration of it remains. */
        if (mpeg_stream_is_audio(ctx->streams[i].type) && ctx->streams[i].num == ctx->audioStreamNum) {
            int owner_left = 0;
            for (int j = 0; j < 8; j++)
                if (j != i && ctx->streams[j].used && mpeg_stream_is_audio(ctx->streams[j].type) &&
                    ctx->streams[j].num == ctx->audioStreamNum)
                    owner_left = 1;
            if (!owner_left) mpeg_audio_close(ctx);
        }
        ctx->retiredSids[ctx->retiredNext] = sid;
        ctx->retiredNext = (ctx->retiredNext + 1u) % 8u;
        ctx->streams[i].used = 0;
        ctx->streams[i].auMode = MPEG_AU_MODE_DECODE;
    }
    return 0;
}

uint32_t mpeg_ringbuffer_available_size(uint32_t ring) {
    RingState state;
    /* A ring that fails its layout checks is refused by name with the same error sceMpegCreate
     * gives it, not answered as a full ring (0 free) a title would poll forever. */
    if (!rb_read_valid(ring, &state, 0))
        return mpeg_contract_error("sceMpegRingbufferAvailableSize", "the ring fails its layout checks",
                                   SCE_MPEG_ERROR_INVALID_VALUE);
    /* The PSP answers through the ring's sceMpeg context: once that context is deleted it returns
     * NOT_YET_INIT (pspautotests video/mpeg/ringbuffer/avail.expected:10), as PPSSPP does through
     * getMpegCtx. A ring never handed to sceMpegCreate crashes the PSP (avail.cpp); it is refused
     * here the same way rather than answered from its counters. */
    if (!mpeg_find(rb_get(ring, RB_mpeg))) return SCE_MPEG_ERROR_NOT_YET_INIT;
    return state.packets - state.avail;
}

/* UNMEASURED MODEL (#3588). A feed mpeg_feed_closed_short closed has had its end: the last
 * access unit and audio frame are out and the demuxes were told the stream ended. A put of
 * packets after that says the source had not run out after all, as a title whose loader stalls
 * can put nothing with room in mid-movie and then go on. Such a feed closed at a program-stream
 * packet boundary (mpeg_feed_inside_packet), so it opens again cleanly at those packets: each
 * demux that was told the stream ended starts over there. A video decoder that drained at the end
 * starts over too and is given the stream's own SPS and PPS again, the last of each id
 * (sr_h264_reopen); one that did not drain goes on as it is. The ring keeps its packets and the
 * movie its counts, its queued audio frames and its audio decoder. A full ring, a put before the
 * first packet and a put of nothing inside a packet close no feed, so they open none either.
 *
 * A movie whose size is unknown ends at the first dry sceMpegGetAvcAu after its reader ran short
 * (mpeg_feed_ran_short). A reader that was only slow puts more, so that feed opens again the same
 * way; without this the rest of the movie was refused and its picture stood still. The unit that lay
 * open at that end was closed there, so what comes of it later is dropped (sr_h264_reopen). A stream
 * that gives the sizes of its units ends only after mpeg_feed_waits, so a slow read costs it nothing. */
static int mpeg_feed_reopens(const Mpeg *ctx) {
    return (mpeg_feed_closed_short(ctx) || mpeg_feed_ran_short(ctx)) &&
           (ctx->streamEnded || ctx->audioDemuxEos);
}

/* What reopening the feed now would lose, or NULL when it loses nothing the guest has not had:
 * an access unit the end closed that is still queued, pictures the decoder still owes for units
 * the end let out (GetAvcAu hands those units out again to be decoded out), or audio frames the
 * full FIFO left in the audio demux. The one picture the YCbCr path holds back
 * (MPEG_YCBCR_DECODE_LAG) is not lost: the reopen carries it across (ycbcr_carry_held). */
static const char *mpeg_feed_reopen_loses(const Mpeg *ctx) {
#if defined(SR_MPEG_HOST_DECODER) || defined(SR_MPEG_MEDIA_SELFTEST)
    if (ctx->streamEnded && ctx->h264Init && ctx->h264 >= 0) {
        if (sr_h264_au_peek_pts(ctx->h264, NULL)) return "an access unit is still queued";
        if (ctx->h264Frames + ctx->ycbcrStale + ctx->ycbcrLag < ctx->h264Units)
            return "the decoder still owes pictures of the last units";
    }
#endif
    if (ctx->audioDemux && ctx->audioDemuxEos && !ctx->audioDemuxFailed &&
        (ctx->audioFifoCount >= MPEG_ATRAC_FIFO_DEPTH || mpeg_audio_backlog(ctx)))
        return "audio frames are still in the audio demux";
    return NULL;
}

/* Named once per run each, as the early end is. */
static int s_mpeg_feed_reopen_reported, s_mpeg_feed_reopen_held_reported,
    s_mpeg_feed_reopen_refused_reported, s_mpeg_feed_reopen_failed_reported,
    s_mpeg_feed_inside_packet_reported;

#if defined(SR_MPEG_HOST_DECODER) || defined(SR_MPEG_MEDIA_SELFTEST)
static int ycbcr_carry_held(Mpeg *ctx);     /* below, with the YCbCr path */
#endif
static int64_t ycbcr_au_pop(Mpeg *ctx);

/* Whether the feed cannot open again at all: its decoder drained at the end and its stream
 * gave no SPS and PPS to send it again (sr_h264_can_reopen). */
static int mpeg_feed_cannot_reopen(const Mpeg *ctx) {
#if defined(SR_MPEG_HOST_DECODER) || defined(SR_MPEG_MEDIA_SELFTEST)
    return ctx->streamEnded && ctx->h264Init && ctx->h264 >= 0 && !ctx->h264DemuxFailed &&
           !sr_h264_can_reopen(ctx->h264);
#else
    (void)ctx;
    return 0;
#endif
}

static void mpeg_feed_reopen(Mpeg *ctx) {
    int sets = 0;   /* sr_h264_reopen: 1 when the parameter sets go to the decoder again */
    char counted[64] = "";
    if (ctx->totalPackets)
        snprintf(counted, sizeof(counted), " of the %" PRIu32 " packets its header counts", ctx->totalPackets);
    else
        snprintf(counted, sizeof(counted), " packets, its length unknown,");
#if defined(SR_MPEG_HOST_DECODER) || defined(SR_MPEG_MEDIA_SELFTEST)
    if (ctx->streamEnded && ctx->h264Init && ctx->h264 >= 0) {
        const int carried = sr_h264_drain_requested(ctx->h264) ? ycbcr_carry_held(ctx) : 1;
        if (carried <= 0) {
            /* Written off with its time, as the end writes off a unit whose picture never came,
             * so each later picture keeps its own unit's time. */
            ctx->h264Units--;
            ctx->unitsNoPicture++;
            ctx->ycbcrWant--;
            (void)ycbcr_au_pop(ctx);
            ctx->feedUnitsWrittenOff++;
            fprintf(stderr, "MPEG_FEED: a movie closed short at %" PRIu32 " packets opens again "
                            "without the picture of its last unit before the end: %s, so that unit "
                            "is written off with its time (unmeasured model, #3588)\n",
                    ctx->fedPackets,
                    carried < 0 ? "there was no memory to keep it across the decoder's reset"
                                : "the decoder gave none");
        }
        sets = sr_h264_reopen(ctx->h264);
        if (sets < 0) ctx->h264DemuxFailed = 1;
        ctx->auPacketsDone = 0;   /* the demux's offsets start at these packets */
        ctx->h264Again = 0;
        ctx->directLag = 0;
    }
#endif
    if (sets < 0) {
        if (!s_mpeg_feed_reopen_failed_reported) {
            s_mpeg_feed_reopen_failed_reported = 1;
            fprintf(stderr, "MPEG_FEED: a movie closed short at %" PRIu32 "%s cannot open again: its "
                            "H.264 demux and decoder could not start over, so its video stops there "
                            "(unmeasured model, #3588)\n",
                    ctx->fedPackets, counted);
        }
    } else if (!s_mpeg_feed_reopen_reported) {
        s_mpeg_feed_reopen_reported = 1;
        fprintf(stderr, "MPEG_FEED: a movie closed short at %" PRIu32 "%s goes on: packets were put "
                        "after its end, so its feed opens again there%s (unmeasured model, #3588)\n",
                ctx->fedPackets, counted,
                sets > 0 ? ", and the SPS and PPS its stream gave go to the decoder again ahead "
                           "of the next unit"
                         : "");
    }
    if (ctx->audioDemux && ctx->audioDemuxEos && !ctx->audioDemuxFailed) {
        sr_psmf_producer_reset(ctx->audioDemux);
        ctx->audioDemuxFailed = sr_psmf_producer_failed(ctx->audioDemux);
        ctx->audioDemuxEos = 0;
    }
    ctx->feedEmptyPut = 0;
    ctx->streamEnded = 0;
    ctx->videoEnd = 0;
    ctx->videoDryAt = ctx->audioDryAt = 0;
}

unsigned long g_mpeg_put = 0, g_mpeg_getavc = 0, g_mpeg_avcdec = 0, g_mpeg_nodata = 0;
/* RingbufferPut(ring, numPackets, available): call the game's fill callback, then feed the bytes
 * it wrote into PPSSPP's MediaEngine bridge. */
uint32_t mpeg_ringbuffer_put(CpuState *s, uint32_t ring, uint32_t numPackets, uint32_t available) {
    g_mpeg_put++;
    RingState state;
    /* A refusal is named and returns sceMpegCreate's error for a bad ring (PPSSPP's Put returns
     * the same error for a ring with no packets); 0 stays the answer for a request of no packets
     * or a full ring.  UNMEASURED: the PSP's own result for a malformed ring is not measured. */
    if (!rb_read_valid(ring, &state, 1))
        return mpeg_contract_error("sceMpegRingbufferPut", "the ring fails its layout checks",
                                   SCE_MPEG_ERROR_INVALID_VALUE);
    if (numPackets == 0 || available == 0) {
        Mpeg *idle = numPackets == 0 && state.avail < state.packets && state.mpeg
            ? mpeg_find(state.mpeg) : 0;
        if (idle) {   /* nothing to put, with room for it: mpeg_feed_closed_short */
            idle->feedEmptyPut = 1;
            idle->feedEmptyPutAt = idle->fedPackets;
            if (!s_mpeg_feed_inside_packet_reported && idle->totalPackets && idle->fedPackets &&
                idle->fedPackets < idle->totalPackets && mpeg_feed_inside_packet(idle)) {
                s_mpeg_feed_inside_packet_reported = 1;
                fprintf(stderr, "MPEG_FEED: a sceMpegRingbufferPut of no packets with room comes at "
                                "%" PRIu32 " of the %" PRIu32 " packets the header counts, inside a "
                                "program-stream packet: the rest of that packet is still to come, so "
                                "the movie goes on (unmeasured model, #3588)\n",
                        idle->fedPackets, idle->totalPackets);
            }
        }
        return 0;
    }
    uint32_t avail = state.avail;
    uint32_t total = state.packets;
    uint32_t mpegAddr = state.mpeg;
    Mpeg *ctx = mpegAddr ? mpeg_find(mpegAddr) : 0;
    uint32_t addWanted = numPackets;
    if (addWanted > available) addWanted = available;
    if (addWanted > total - avail) addWanted = total - avail;
    if (addWanted == 0) return 0;

    /* The metadata counters are guest-visible state.  Reject an unrepresentable request before
     * the callback can write any packet bytes, rather than publishing a wrapped counter later. */
    uint32_t checked;
    if (!u32_add_checked(state.packetsRead, addWanted, &checked) ||
        (ctx && !u32_add_checked(ctx->fedPackets, addWanted, &checked)))
        return mpeg_contract_error("sceMpegRingbufferPut", "the ring's packet counters would overflow",
                                   SCE_MPEG_ERROR_INVALID_VALUE);

    /* A put into a feed closed short opens it again with its first packets (#3588). While that
     * would lose something the guest has not had yet, the put takes no packet, as a put into a
     * full ring takes none, before the fill callback writes any: the decode thread then takes or
     * decodes out what is left, and the next put opens the feed. A feed that can never open again
     * is refused. */
    int reopen = ctx && mpeg_feed_reopens(ctx);
    if (reopen && mpeg_feed_cannot_reopen(ctx)) {
        if (!s_mpeg_feed_reopen_refused_reported) {
            s_mpeg_feed_reopen_refused_reported = 1;
            fprintf(stderr, "MPEG_FEED: a put into a movie closed short at %" PRIu32 " packets is "
                            "refused: its decoder drained at the end and its stream gave no SPS and "
                            "PPS to send it again (unmeasured model, #3588)\n", ctx->fedPackets);
        }
        return SCE_MPEG_ERROR_INVALID_VALUE;
    }
    const char *reopenLoses = reopen ? mpeg_feed_reopen_loses(ctx) : NULL;
    if (reopenLoses) {
        if (!s_mpeg_feed_reopen_held_reported) {
            s_mpeg_feed_reopen_held_reported = 1;
            fprintf(stderr, "MPEG_FEED: a put into a movie closed short at %" PRIu32 " packets takes "
                            "none yet: %s (unmeasured model, #3588)\n",
                    ctx->fedPackets, reopenLoses);
        }
        return 0;
    }

    uint32_t cb = state.callback;
    uint32_t cbArg = state.callbackArgs;
    uint32_t packetSize = state.packetSize;
    if (cb && !sr_lookup(cb)) {
        static int warned = 0;
        if (!warned) {
            warned = 1;
            fprintf(stderr, "mpeg: ring fill callback 0x%08" PRIx32 " is not recompiled code "
                    "(ring=0x%08" PRIx32 " data=0x%08" PRIx32 " cbArg=0x%08" PRIx32 " mpeg=0x%08" PRIx32 ") -- runtime-loaded code?\n",
                    cb, ring, rb_get(ring, RB_data), cbArg, mpegAddr);
        }
    }

    uint32_t addedTotal = 0;
    uint32_t writePos = state.writePos;
    int callbackShort = 0;   /* the fill callback returned fewer packets than it was asked for */
    while (addedTotal < addWanted) {
        uint32_t chunk = addWanted - addedTotal;
        if (total && chunk > total - writePos) chunk = total - writePos;
        if (chunk == 0) break;

        uint32_t byteOffset, chunkBytes, dst;
        if (!u32_mul_checked(writePos, packetSize, &byteOffset) ||
            !u32_mul_checked(chunk, packetSize, &chunkBytes) ||
            !u32_add_checked(state.data, byteOffset, &dst) ||
            !sr_guest_span_writable(dst, chunkBytes)) {
            uint32_t err = mpeg_contract_error("sceMpegRingbufferPut", "the next packets' span is not writable",
                                               SCE_MPEG_ERROR_INVALID_VALUE);
            return addedTotal ? addedTotal : err;
        }
        int stopped = 0;
        uint32_t got = cb ? call_guest3(s, cb, dst, chunk, cbArg, &stopped) : chunk;
        /* A callback that never ran, or ended the run, gave no count: nothing more is counted
         * and the feed is not taken for one that ran short (call_guest3 named the stop). */
        if (stopped) return addedTotal;
        if ((int32_t)got < 0) {
            if (addedTotal == 0) return got;
            break;
        }
        if (got > chunk) got = chunk;
        if (cb && got < chunk) callbackShort = 1;
        if (got == 0) break;

        uint32_t gotBytes;
        if (!u32_mul_checked(got, packetSize, &gotBytes) ||
            !sr_guest_span_readable_current(dst, gotBytes)) {
            uint32_t err = mpeg_contract_error("sceMpegRingbufferPut", "the filled packets cannot be read back",
                                               SCE_MPEG_ERROR_INVALID_VALUE);
            return addedTotal ? addedTotal : err;
        }

        /* The callback is guest code that another thread can preempt at any yield
         * (nested_frames.h): a decode thread's GetAvcAu may have released packets meanwhile, or a
         * flush zeroed the counters. Count this chunk against the ring as it reads now, as
         * PPSSPP's PostPutAction does, never against the copy taken before the callback. A ring
         * whose layout or write position moved, or whose context went away, no longer says where
         * these packets are: the put stops by name and counts none of them. */
        RingState now;
        uint32_t nowRead = 0u, nowFed = 0u;
        if (!rb_read_valid(ring, &now, 1) || now.packets != total || now.data != state.data ||
            now.packetSize != packetSize || now.writePos != writePos || now.mpeg != mpegAddr ||
            (mpegAddr ? mpeg_find(mpegAddr) : 0) != ctx || now.avail > now.packets - got ||
            !u32_add_checked(now.packetsRead, got, &nowRead) ||
            (ctx && !u32_add_checked(ctx->fedPackets, got, &nowFed))) {
            fprintf(stderr, "MPEG_CONTRACT: sceMpegRingbufferPut: ring 0x%08" PRIx32 " or its context "
                            "changed while the fill callback ran; its %" PRIu32 " packets are not counted\n",
                    ring, got);
            return addedTotal;
        }

        if (ctx && got && reopen) {
            mpeg_feed_reopen(ctx);
            reopen = 0;
        }
#if defined(SR_MPEG_HOST_DECODER) || defined(SR_MPEG_MEDIA_SELFTEST)
        if (ctx && got) {
            if (!ctx->h264Init) { ctx->h264Init = 1; ctx->h264 = sr_h264_create(); }
            if (ctx->h264 >= 0 &&
                sr_h264_feed(ctx->h264, (const uint8_t *)SR_HOST(dst), gotBytes) < 0)
                ctx->h264DemuxFailed = 1;
        }
#endif
        if (ctx && got) mpeg_audio_feed(ctx, (const uint8_t *)SR_HOST(dst), gotBytes);

        addedTotal += got;
        writePos = (got == total - writePos) ? 0 : writePos + got;
        rb_set(ring, RB_packetsAvail, now.avail + got);
        rb_set(ring, RB_packetsRead, nowRead);
        rb_set(ring, RB_packetsWritePos, writePos);
        if (ctx) {
            ctx->fedPackets = nowFed;
            ctx->feedWaits = 0;
        }
        if (got < chunk) break;
    }
    if (ctx && callbackShort) {
        ctx->feedShort = 1;
        ctx->feedShortAt = ctx->fedPackets;
    } else if (ctx && addedTotal) {
        ctx->feedShort = 0;
    }
    if (mpeg_log_on()) {
        static int n = 0;
        if (n++ < 32 || addedTotal != addWanted)
            fprintf(stderr, "MpegRingbufferPut ring=0x%" PRIx32 " want=%" PRIu32 "/%" PRIu32 " cb=0x%" PRIx32 " -> %" PRIu32 " avail=%" PRIu32 "/%" PRIu32 "\n",
                    ring, numPackets, available, cb, addedTotal, rb_get(ring, RB_packetsAvail), total);
    }
    return addedTotal;
}

static int mpeg_stream_index(const Mpeg *ctx, uint32_t sid);
static int mpeg_stream_retired(const Mpeg *ctx, uint32_t sid);
/* sceMpegChangeGetAuMode(..., MPEG_AU_MODE_SKIP): the stream's AU getters hand out the clock and
 * consume no stream data until the mode returns to decode (PPSSPP's streamIgnoreMap, c9e2afb6).
 * UNMEASURED on this project's PSP; a guest PSMF player switches its streams this way when it
 * resets its decoders. */
static int mpeg_stream_skipped(const Mpeg *ctx, uint32_t sid) {
    int index = mpeg_stream_index(ctx, sid);
    return index >= 0 && ctx->streams[index].auMode == (int)MPEG_AU_MODE_SKIP;
}

/* The registered stream number of sid in ctx, or 0 for an id the context does not hold. */
static int au_stream_num(const Mpeg *ctx, uint32_t sid) {
    for (int i = 0; i < 8; i++) if (ctx->streams[i].used && ctx->streams[i].sid == sid)
        return ctx->streams[i].num;
    return 0;
}

#if defined(SR_MPEG_HOST_DECODER) || defined(SR_MPEG_MEDIA_SELFTEST)
/* Keep the newest `owed` unit times: the older ones belong to units whose picture came out another
 * way (sceMpegAvcDecodeYCbCr), was written off, or was flushed. */
static void mpeg_unit_times_trim(Mpeg *ctx, int owed) {
    const int drop = ctx->unitPtsCount - (owed > 0 ? owed : 0);
    if (drop <= 0) return;
    ctx->unitPtsCount -= drop;
    memmove(ctx->unitPts, ctx->unitPts + drop, (size_t)ctx->unitPtsCount * sizeof(ctx->unitPts[0]));
}

/* A unit was just handed out and counted in h264Units. */
static void mpeg_unit_time_push(Mpeg *ctx, int64_t pts) {
    const int cap = (int)(sizeof(ctx->unitPts) / sizeof(ctx->unitPts[0]));
    int before = ctx->h264Units - ctx->h264Frames - 1;
    if (before > cap - 1) before = cap - 1;
    mpeg_unit_times_trim(ctx, before);
    ctx->unitPts[ctx->unitPtsCount++] = pts;
}

/* After a flush the audio clock starts at the new position with the video.  pts is the own time of
 * the next video unit there: what it is past the time the unit would have at the movie's start is
 * how far into the movie the position is.  A unit without a time of its own leaves this to the next
 * one, as the video's clock does. */
static void mpeg_audio_follow_video(Mpeg *ctx, int64_t pts) {
    if (!ctx->audioFollowsVideo || pts < 0) return;
    ctx->audioPts += pts - (ctx->lastAuPts >= 0 ? ctx->lastAuPts + videoTimestampStep : ctx->videoStartPts);
    ctx->audioFollowsVideo = 0;
}
#endif

#ifdef SR_MPEG_HOST_DECODER
/* The time of the picture sceMpegAvcDecode is about to count in h264Frames.  The time of the unit
 * passed to that call is not the picture's: the decoder is fed from the ring ahead of the units the
 * game takes, so in a movie with B-frames it gives a picture whose own unit is still to be taken,
 * and a host decoder can also give a picture calls after its unit (Media Foundation keeps one until
 * more input arrives).  The decoder names the picture's unit when that unit had a time of its own
 * (SrH264FrameInfo.pts), and that is the picture's time.  Pictures come out in presentation order,
 * so an earlier time taken before that unit belongs to a unit that gives no picture and goes too.
 * Without a named time the picture's is the earliest one still owed; -1 when none is known. */
static int64_t mpeg_unit_time_take(Mpeg *ctx, const SrH264FrameInfo *info) {
    mpeg_unit_times_trim(ctx, ctx->h264Units - ctx->h264Frames);
    if (info->has_pts && info->pts >= 0) {
        int kept = 0, reached = 0;
        for (int i = 0; i < ctx->unitPtsCount; i++) {
            const int64_t pts = ctx->unitPts[i];
            if (reached || pts > info->pts) ctx->unitPts[kept++] = pts;
            else reached = pts == info->pts;
        }
        ctx->unitPtsCount = kept;
        return info->pts;
    }
    if (!ctx->unitPtsCount) return -1;
    int at = 0;
    for (int i = 1; i < ctx->unitPtsCount; i++) if (ctx->unitPts[i] < ctx->unitPts[at]) at = i;
    const int64_t pts = ctx->unitPts[at];
    ctx->unitPtsCount--;
    memmove(ctx->unitPts + at, ctx->unitPts + at + 1, (size_t)(ctx->unitPtsCount - at) * sizeof(ctx->unitPts[0]));
    return pts;
}
#endif

/* Leave one picture for Stop. A direct feed that can reopen still has to give
 * out every picture before the host decoder resets (#3588). */
static int mpeg_more_pictures(const Mpeg *ctx) {
    int lag = ctx->ycbcrLag;
    if (ctx->directLag && ctx->totalPackets && ctx->fedPackets >= ctx->totalPackets) lag = 1;
    return ctx->streamEnded && ctx->h264Frames + ctx->ycbcrStale + lag < ctx->h264Units;
}

#ifdef SR_MPEG_HOST_DECODER
static void ycbcr_scratch_target(SrH264FrameTarget *target);

/* The next picture for a direct call. The pictures of units decoded before a sceMpegAvcDecodeStopYCbCr or a
 * sceMpegAvcDecodeFlush come out of the host decoder first, and the guest no longer gets them (ycbcr_drop_held). */
static int mpeg_direct_picture(Mpeg *ctx, int eos, const SrH264FrameTarget *target, SrH264FrameInfo *info) {
    while (ctx->ycbcrStale > 0) {
        SrH264FrameTarget scratch;
        SrH264FrameInfo old;
        ycbcr_scratch_target(&scratch);
        const int r = sr_h264_frame_ex(ctx->h264, eos, &scratch, &old);
        if (r <= 0) return r;
        (void)mpeg_unit_time_take(ctx, &old);
        ctx->h264Frames++;
        ctx->ycbcrStale--;
        ctx->picStale++;
    }
    return sr_h264_frame_ex(ctx->h264, eos, target, info);
}
#endif

/* The attribute word of a unit is optional; a pointer the game does give must reach four bytes it owns. */
static int mpeg_attribute_pointer_ok(uint32_t attrAddr) {
    return !attrAddr || (!(attrAddr & 3u) && sr_guest_span_writable(attrAddr, 4u));
}

uint32_t mpeg_get_avc_au(uint32_t mpegAddr, uint32_t sid, uint32_t auAddr, uint32_t attrAddr) {
    g_mpeg_getavc++;
    Mpeg *ctx = mpeg_find(mpegAddr);
    if (!ctx) return (uint32_t)-1;
    uint32_t ring = ctx->ringAddr;
    if (!ring) return (uint32_t)-1;
    /* The AU is checked before anything is written to it, as GetAtracAu checks it, and the id as
     * ChangeGetAuMode checks it: one this context holds, or one it unregistered. */
    if (!auAddr || (auAddr & 3u) || !sr_guest_span_writable(auAddr, 24u))
        return mpeg_contract_error("sceMpegGetAvcAu", "invalid AU pointer", (uint32_t)-1);
    if (!mpeg_attribute_pointer_ok(attrAddr))
        return mpeg_contract_error("sceMpegGetAvcAu", "invalid attribute pointer", (uint32_t)-1);
    if (mpeg_stream_index(ctx, sid) < 0 && !mpeg_stream_retired(ctx, sid))
        return mpeg_contract_error("sceMpegGetAvcAu", "unknown stream", SCE_MPEG_ERROR_INVALID_VALUE);
    if (ctx->h264DemuxFailed) return h264_demux_error(ctx, auAddr);
    /* Real end-of-stream: the game has fed the whole movie (fedPackets >= totalPackets) and the
     * ring has drained. This mirrors PPSSPP's mediaengine->IsVideoEnd() without ffmpeg -- the movie
     * runs for the full file then ends, instead of stopping at the (segment-only) header timestamp. */
    /* A host decoder can give a picture up access units late, so the stream's end finds it
     * holding some. Their access units have left the ring: each is handed out again to be
     * decoded out, apart from the picture left for Stop. */
#if defined(SR_MPEG_HOST_DECODER) || defined(SR_MPEG_MEDIA_SELFTEST)
    /* A feed that ran short after its last whole unit went out has an empty ring: it is over once it
     * has waited. */
    if (ctx->feedWaits && !ctx->streamEnded && ctx->h264Init && ctx->h264 >= 0 &&
        rb_get(ring, RB_packetsAvail) == 0 && mpeg_feed_stopped(ctx, &ctx->videoDryAt) && !mpeg_feed_waits(ctx)) {
        if (mpeg_feed_closed_short(ctx)) mpeg_report_feed_closed_short(ctx);
        ctx->streamEnded = 1;
        ctx->feedKeepsHeld = 0;
    }
#endif
    int held = mpeg_more_pictures(ctx);
    /* With no stream size known, or a feed closed short of it, the feed's end is the one
     * mpeg_feed_stopped found (#286, #3386). */
    if (!held && ((ctx->totalPackets && ctx->fedPackets >= ctx->totalPackets) || ctx->streamEnded) &&
        rb_get(ring, RB_packetsAvail) == 0) ctx->videoEnd = 1;
    if (!held && (rb_get(ring, RB_packetsRead) == 0 || rb_get(ring, RB_packetsAvail) == 0)) {
        g_mpeg_nodata++;
        au_write_pts(auAddr, 0, -1); au_write_pts(auAddr, 8, -1);
        return SCE_MPEG_ERROR_NO_DATA;
    }
    int num = au_stream_num(ctx, sid);
    if (mpeg_stream_skipped(ctx, sid)) {
        int64_t clock = ctx->videoPts + ctx->firstTimestamp;
        au_write_pts(auAddr, 0, clock);
        au_write_pts(auAddr, 8, clock - videoTimestampStep);
        MEM_W32(auAddr + 16, (uint32_t)num);
        if (attrAddr) MEM_W32(attrAddr, 1);
        return 0;
    }
    uint32_t release = 1;   /* timestamp model: one packet per access unit */
#if defined(SR_MPEG_HOST_DECODER) || defined(SR_MPEG_MEDIA_SELFTEST)
    /* With a decoder, an access unit is one real picture of the demuxed stream: hand it out only
     * once it has been fed completely, and release exactly the ring packets it consumed. */
    if (ctx->h264Init && ctx->h264 >= 0) {
        uint64_t psConsumed = 0;
        int64_t auPts = -1;
        int r = sr_h264_au_take(ctx->h264, 0, &psConsumed, &auPts);
        if (r == 0 && !ctx->streamEnded && mpeg_feed_stopped(ctx, &ctx->videoDryAt)) {
            /* A movie put whole ends here. One that ran short does too when nothing says whether its
             * open unit is whole. */
            const SrPsmfOpenUnit open = mpeg_feed_closed_short(ctx) || mpeg_feed_ran_short(ctx)
                ? sr_h264_open_unit(ctx->h264) : SR_PSMF_UNIT_UNKNOWN;
            const int waits = open != SR_PSMF_UNIT_UNKNOWN && mpeg_feed_waits(ctx);
            if (open == SR_PSMF_UNIT_WHOLE) {
                r = sr_h264_au_take_whole(ctx->h264, &psConsumed, &auPts);
            } else if (!waits) {
                if (mpeg_feed_closed_short(ctx)) mpeg_report_feed_closed_short(ctx);
                ctx->streamEnded = 1;
                /* What refers to the pictures before a drain is lost after it. So where the stream says
                 * that a unit was cut off, the decoder is drained only if it holds pictures back. */
                ctx->feedKeepsHeld = open != SR_PSMF_UNIT_UNKNOWN;
                r = sr_h264_au_take(ctx->h264, 1, &psConsumed, &auPts);
            }
        }
        int64_t auDts = -1;
        uint32_t auSize = 0;
        if (r > 0) {
            auSize = sr_h264_taken_unit_size(ctx->h264, &auDts);
            int fresh = sr_h264_taken_unit_has_picture(ctx->h264);
            if (fresh) {
                ctx->h264Units++;
                ctx->h264Undecoded++;
            } else {
                ctx->h264Pictureless++;
            }
            /* Only a real unit advances the clock. Interpolate missing times for playback
             * alone (PSP-MPEG-YCBCR-001, boot 416). */
            mpeg_audio_follow_video(ctx, auPts);
            if (auPts >= 0 && ctx->lastAuPts < 0 && !ctx->videoStartPts) ctx->videoStartPts = auPts;
            if (auPts >= 0) ctx->lastAuPts = auPts;
            else if (ctx->lastAuPts >= 0) ctx->lastAuPts += videoTimestampStep;
            else ctx->lastAuPts = ctx->firstTimestamp;
            if (!ctx->firstTimestamp && auPts >= 0) ctx->firstTimestamp = auPts;
            if (fresh) mpeg_unit_time_push(ctx, ctx->lastAuPts);
        } else if (r == 0 && mpeg_more_pictures(ctx)) {
            /* `held` as it is now: the feed can have ended just above, with nothing but sound since the
             * last unit. */
            ctx->feedKeepsHeld = 0;
            ctx->h264Again++;
            r = 1;
        }
        if (r == 0) {
            if (ctx->streamEnded) {
                ctx->videoEnd = 1;
                /* What the ring still holds then is no unit: the rest of one that an earlier end cut
                 * off. A player waits for the ring to read empty. */
                rb_set(ring, RB_packetsAvail, 0u);
            }
            g_mpeg_nodata++;
            au_write_pts(auAddr, 0, -1); au_write_pts(auAddr, 8, -1);
            return SCE_MPEG_ERROR_NO_DATA;
        }
        if (r < 0) {
            ctx->h264DemuxFailed = 1;
            return h264_demux_error(ctx, auAddr);
        }
        if (r > 0) {
            uint64_t done = psConsumed / MPEG_PACKET_SIZE;
            release = done > ctx->auPacketsDone ? (uint32_t)(done - ctx->auPacketsDone) : 0u;
            ctx->auPacketsDone += release;
            au_write_pts(auAddr, 0, auPts);
            au_write_pts(auAddr, 8, auDts);
            MEM_W32(auAddr + 16, (uint32_t)num);
            MEM_W32(auAddr + 20, auSize);
            uint32_t av = rb_get(ring, RB_packetsAvail);
            rb_set(ring, RB_packetsAvail, av > release ? av - release : 0u);
            if (attrAddr) MEM_W32(attrAddr, 1);
            if (ctx->videoEnd) return SCE_MPEG_ERROR_NO_DATA;
            return 0;
        }
    }
#endif
    int64_t pts = ctx->videoPts + ctx->firstTimestamp;
    au_write_pts(auAddr, 0, pts);
    au_write_pts(auAddr, 8, pts - videoTimestampStep);
    MEM_W32(auAddr + 16, (uint32_t)num);            /* esBuffer abused as stream num */
    uint32_t avail = rb_get(ring, RB_packetsAvail);
    rb_set(ring, RB_packetsAvail, avail > release ? avail - release : 0u);
    if (attrAddr) MEM_W32(attrAddr, 1);
    if (mpeg_log_on()) {
        static int n = 0;
        if (n++ < 32 || (n & 0xFF) == 0)
            fprintf(stderr, "MpegGetAvcAu #%d pts=%lld avail=%" PRIu32 " end=%d\n",
                    n, (long long)pts, rb_get(ring, RB_packetsAvail), ctx->videoEnd);
    }
    if (ctx->videoEnd) return SCE_MPEG_ERROR_NO_DATA;
    return 0;
}

uint32_t mpeg_get_atrac_au(uint32_t mpegAddr, uint32_t sid, uint32_t auAddr, uint32_t attrAddr) {
    Mpeg *ctx = mpeg_find(mpegAddr);
    if (!ctx) return (uint32_t)-1;
    uint32_t ring = ctx->ringAddr;
    if (!ring) return (uint32_t)-1;
    if (!auAddr || (auAddr & 3u) || !sr_guest_span_writable(auAddr, 24u))
        return mpeg_contract_error("sceMpegGetAtracAu", "invalid AU pointer", (uint32_t)-1);
    if (!mpeg_attribute_pointer_ok(attrAddr))
        return mpeg_contract_error("sceMpegGetAtracAu", "invalid attribute pointer", (uint32_t)-1);
    int num = au_stream_num(ctx, sid);
    /* PSP/PPSSPP's libmpeg clock uses the PSMF presentation origin for ATRAC AUs.  In
     * particular, PPSSPP's sceMpeg implementation documents audioFirstTimestamp as 90000,
     * matching the PSMF first timestamp and the first AVC AU.  A raw private-stream PES PTS is
     * not the player clock origin: using it here made the audio clock title-dependent and moved
     * it ahead of the first video AU, which can make libpsmfplayer reject the video as too early.
     * Keep the demuxer's firstAudioPts for diagnostics, but do not substitute it for the public
     * sceMpeg AU time base. */
#if defined(SR_MPEG_HOST_DECODER) || defined(SR_MPEG_MEDIA_SELFTEST)
    /* A context that never saw the PSMF header (a guest PSMF player parses it with scePsmf) takes
     * its presentation origin from the stream's first video picture, as its first sceMpegGetAvcAu
     * would.  Without it the ATRAC units handed out before that carried a clock from 0: title X's
     * guest libpsmfplayer drops audio frames timed more than one block before the movie's start,
     * so its audio began late and every picture was then dropped as too slow. */
    if (!ctx->firstTimestamp && ctx->h264Init && ctx->h264 >= 0) {
        int64_t first = -1;
        if (sr_h264_au_peek_pts(ctx->h264, &first) && first > 0) ctx->firstTimestamp = first;
    }
    if (ctx->audioFollowsVideo && ctx->h264Init && ctx->h264 >= 0) {
        int64_t next = -1;
        if (sr_h264_au_peek_pts(ctx->h264, &next)) mpeg_audio_follow_video(ctx, next);
    }
#endif
    int64_t pts = ctx->audioPts + ctx->firstTimestamp;
    if (mpeg_stream_skipped(ctx, sid)) {
        au_write_pts(auAddr, 0, pts);
        au_write_pts(auAddr, 8, pts);
        MEM_W32(auAddr + 16, (uint32_t)num);
        MEM_W32(auAddr + 20, MPEG_ATRAC_ES_SIZE);
        if (attrAddr) MEM_W32(attrAddr, 0);
        return 0;
    }
    if (!ctx->audioHeld) {
        mpeg_audio_pump(ctx);
        mpeg_audio_close_stream(ctx);
        if (ctx->audioFifoCount) {
            ctx->audioHeld = ctx->audioFifo[ctx->audioFifoHead].data;
            ctx->audioHeldBytes = ctx->audioFifo[ctx->audioFifoHead].bytes;
            ctx->audioFifo[ctx->audioFifoHead].data = NULL;
            ctx->audioFifoHead = (ctx->audioFifoHead + 1u) % MPEG_ATRAC_FIFO_DEPTH;
            ctx->audioFifoCount--;
        }
    }
    if (!ctx->audioHeld) {
        /* No frame is demultiplexed yet, the stream has ended, or there is no ATRAC stream to
         * demultiplex: PPSSPP's no-audio-data result, the clock as the pts and no decode time. */
        au_write_pts(auAddr, 0, pts);
        au_write_pts(auAddr, 8, -1);
        if (attrAddr) MEM_W32(attrAddr, 0);
        if (!ctx->audioDemux || ctx->audioDemuxFailed)
            mpeg_audio_report(ctx, "sceMpegGetAtracAu has no demultiplexed ATRAC stream; reporting no data");
        return SCE_MPEG_ERROR_NO_DATA;
    }
    au_write_pts(auAddr, 0, pts);
    au_write_pts(auAddr, 8, pts);
    MEM_W32(auAddr + 20, MPEG_ATRAC_ES_SIZE);
    if (attrAddr) MEM_W32(attrAddr, 0);
    if (mpeg_log_on()) {
        static int n = 0;
        if (n++ < 16 || (n & 0xFF) == 0)
            fprintf(stderr, "MpegGetAtracAu #%d pts=%lld frame=%" PRIu32 " queued=%" PRIu32 "\n",
                    n, (long long)pts, ctx->audioHeldBytes, ctx->audioFifoCount);
    }
    return 0;
}

static int video_geometry(const Mpeg *ctx, uint32_t requestedWidth,
                          uint32_t *outWidth, uint32_t *outHeight) {
    if (!ctx || !outWidth || !outHeight) return 0;
    uint32_t width = requestedWidth ? requestedWidth : (uint32_t)ctx->defaultFrameWidth;
    uint32_t height = ctx->streamHeight;
    if (!width || !height || width > MPEG_MAX_DIMENSION || height > MPEG_MAX_DIMENSION ||
        (width & 15u) || (height & 15u)) return 0;
    *outWidth = width;
    *outHeight = height;
    return 1;
}

static uint32_t video_buffer_bytes(uint32_t width, uint32_t height, int pixelMode) {
    if (!width || !height || width > MPEG_MAX_DIMENSION || height > MPEG_MAX_DIMENSION ||
        (pixelMode < 0 || pixelMode > 3)) return 0;
    uint32_t bpp = pixelMode == 3 ? 4u : 2u;
    uint32_t pixels, bytes;
    if (!u32_mul_checked(width, height, &pixels) || !u32_mul_checked(pixels, bpp, &bytes)) return 0;
    return bytes;
}

static int clear_video_buffer(uint32_t ptr, uint32_t width, uint32_t height, int pixelMode) {
    uint32_t bytes = video_buffer_bytes(width, height, pixelMode);
    if (!ptr || !bytes || !sr_guest_span_writable_any_view(ptr, bytes)) return 0;
    /* sr_guest_fill prepares and commits each piece it writes, and splits the span
     * where a swizzled VRAM mirror stops being host-contiguous (#1049). */
    return sr_guest_fill(ptr, 0u, bytes);
}

/* AvcDecode(mpeg, auAddr, frameWidth, bufferAddr, initAddr): decode one AVC frame into
 * *bufferAddr. The output geometry comes from the guest stride and the analysed stream. */
uint32_t mpeg_avc_decode(uint32_t mpegAddr, uint32_t auAddr, uint32_t frameWidth, uint32_t bufferAddr, uint32_t initAddr) {
    Mpeg *ctx = mpeg_find(mpegAddr);
    if (!ctx) return (uint32_t)-1;
    if (!sr_guest_span_readable(auAddr, 24u) || !sr_guest_span_readable(bufferAddr, 4u) ||
        !sr_guest_span_writable(initAddr, 4u) || (bufferAddr & 3u) || (initAddr & 3u))
        return mpeg_contract_error("sceMpegAvcDecode", "invalid AU or output pointer", (uint32_t)-1);
    uint32_t width, height;
    if (!video_geometry(ctx, frameWidth, &width, &height))
        return mpeg_contract_error("sceMpegAvcDecode", "missing or unsupported stream geometry", SCE_MPEG_ERROR_INVALID_VALUE);
    uint32_t buffer = MEM_R32(bufferAddr);
    uint32_t bytes = video_buffer_bytes(width, height, ctx->pixelMode);
    if (!buffer || (buffer & 3u) ||
        (height && (!bytes || !sr_guest_span_writable_any_view(buffer, bytes))))
        return mpeg_contract_error("sceMpegAvcDecode", "invalid destination span", SCE_MPEG_ERROR_INVALID_VALUE);

    g_mpeg_avcdec++;
    if (!ctx->h264Init || ctx->h264 < 0) {
        MEM_W32(initAddr, 0u);
        return h264_backend_error("sceMpegAvcDecode");
    }
    mpeg_unit_decoded(ctx);
    int gotFrame = 0;
    int64_t picPts = -1;
#ifdef SR_MPEG_HOST_DECODER
    {
        int eos = ctx->streamEnded && !ctx->feedKeepsHeld;
        SrH264FrameTarget target;
        SrH264FrameInfo info;
        memset(&target, 0, sizeof(target));
        target.kind = SR_H264_TARGET_GUEST;
        target.guest_buffer = buffer;
        target.frame_width = (int)width;
        target.pixel_mode = ctx->pixelMode;
        memset(&info, 0, sizeof(info));
        /* The first direct call has no picture, even when the host already has one ready, and Stop gives the one
         * that is left. MEASURED after StopYCbCr (PSP-MPEG-YCBCR-001, boot 416) and for a fresh context (a public
         * recording, pspautotests c7536502 tests/video/mpeg/decodeend.expected: 190 units, 189 pictures, the
         * first at unit 1). MEASURED too after a DecodeStop that gave its picture and after a flush with a
         * picture owed (PSP-HLE-323, boot 538): the first call answers 0 and leaves the buffer alone. After a feed
         * that opened again (mpeg_feed_reopen) or a flush with nothing owed the same rule is this model's
         * choice, not a measurement. */
        const int owed = ctx->h264Units - ctx->h264Frames - ctx->ycbcrStale;
        if (!ctx->directLag && !ctx->h264Again && !ctx->h264Pictureless && owed > 0 &&
            (!eos || (owed == 1 && !sr_h264_drain_requested(ctx->h264)))) {
            ctx->directLag = 1;
            ctx->avcFrameStatus = 0;
            MEM_W32(initAddr, 0u);
            return 0;
        }
        if (ctx->h264Again) ctx->h264Again--;
        if (ctx->h264Pictureless) {
            ctx->h264Pictureless--;
        } else {
            /* A short feed may reopen. Take a ready picture before a drain
             * would cost the next group its reference pictures (#3588). */
            if (eos && ctx->feedWaits && !sr_h264_drain_requested(ctx->h264))
                gotFrame = mpeg_direct_picture(ctx, 0, &target, &info);
            if (!gotFrame) gotFrame = mpeg_direct_picture(ctx, eos, &target, &info);
            if (eos && gotFrame <= 0) mpeg_units_write_off(ctx);
        }
        if (gotFrame > 0) {
            picPts = mpeg_unit_time_take(ctx, &info);
            ctx->h264Frames++;
            ctx->picDelivered++;
            sr_movie_caption_picture(ctx->guestAddr);
        }
        /* The picture now in the buffer, for the movie upscaler and captions. */
        if (gotFrame > 0 && info.width > 0 && info.height > 0 &&
            info.delivered_format >= SR_H264_PIXEL_5650 && info.delivered_format <= SR_H264_PIXEL_8888)
            sr_movie_note_picture(ctx->guestAddr, buffer, width,
                                  (uint32_t)(info.delivered_format - SR_H264_PIXEL_5650),
                                  (uint32_t)info.width, (uint32_t)info.height);
    }
#endif
    if (gotFrame <= 0 && !ctx->h264Frames) {
        if (!height) {
            MEM_W32(initAddr, 0u);
            return mpeg_contract_error("sceMpegAvcDecode", "stream height is unavailable for a blank frame", SCE_MPEG_ERROR_NO_DATA);
        }
        if (!clear_video_buffer(buffer, width, height, ctx->pixelMode))
            return mpeg_contract_error("sceMpegAvcDecode", "destination changed during validation", SCE_MPEG_ERROR_INVALID_VALUE);
    }
    MEM_W32(initAddr, gotFrame > 0 ? 1u : 0u);
    ctx->avcFrameStatus = gotFrame > 0;
    if (gotFrame > 0) {
        if (picPts < 0) picPts = au_read_pts(auAddr);
        ctx->lastPicturePts = picPts;
        sr_psmf_av_note_video_delivery(buffer, bytes, picPts, picPts >= 0);
        sr_video_frame_note(buffer, bytes);
    }
    if (mpeg_log_on()) {
        static int n = 0;
        if (n++ < 32 || (n & 0xFF) == 0)
            fprintf(stderr, "MpegAvcDecode #%d buf=0x%" PRIx32 " fw=%" PRIu32 " pts=%lld picture_pts=%lld dec=%d frames=%d\n",
                    n, buffer, width, (long long)ctx->videoPts, (long long)picPts, gotFrame, ctx->h264Frames);
    }
    /* Longer waits for the host decoder are PPSSPP-derived, not PSP-measured (#5854,
     * hrydgard/ppsspp caa91b54b53585811b0fd84405ea04aec72a952b,
     * Core/HLE/sceMpeg.cpp, sceMpegAvcDecode).  The error stays for a decoder that failed (below
     * 0), one drained at the end of the stream, and a call with no access unit owed a picture. */
    if (gotFrame == 0 && !ctx->streamEnded && ctx->h264Frames < ctx->h264Units) {
        static int noted;
        if (!noted) {
            noted = 1;
            fprintf(stderr, "HLE: PPSSPP-derived, not PSP-measured: sceMpegAvcDecode returns 0 with no "
                            "picture while the decoder waits for more of the movie\n");
        }
        return 0;
    }
    return gotFrame > 0 ? 0 : SCE_MPEG_ERROR_NO_DATA;
}
/* sceMpegAvcDecodeDetail(mpeg, detail), MEASURED on a PSP-3000 (6.61, 2026-10-31, PSP-MPEG-001,
 * after one picture): 13 words -- 0, 1 (the pictures decoded so far, as PPSSPP has it; only one
 * picture was measured), the frame width and height (the PSMF header's macroblock counts times 16,
 * 480 x 224 there), four zero crop words, 1 (the last decode produced a picture), 0, a guest address
 * the probe could not identify (written 0 here), 0, 0.  PPSSPP (c9e2afb6) writes nine words with a
 * decode result of 1 in word 0. */
uint32_t mpeg_avc_decode_detail(uint32_t mpegAddr, uint32_t detailAddr) {
    if (!detailAddr || (detailAddr & 3u) || !sr_guest_span_writable(detailAddr, 52u))
        return mpeg_contract_error("sceMpegAvcDecodeDetail", "invalid detail pointer", (uint32_t)-1);
    Mpeg *ctx = mpeg_find(mpegAddr);
    if (!ctx) return (uint32_t)-1;
    MEM_W32(detailAddr + 0u, 0u);
    MEM_W32(detailAddr + 4u, (uint32_t)ctx->h264Frames);
    MEM_W32(detailAddr + 8u, ctx->streamWidth);
    MEM_W32(detailAddr + 12u, ctx->streamHeight);
    for (uint32_t off = 16u; off < 32u; off += 4u) MEM_W32(detailAddr + off, 0u);
    MEM_W32(detailAddr + 32u, ctx->avcFrameStatus ? 1u : 0u);
    for (uint32_t off = 36u; off < 52u; off += 4u) MEM_W32(detailAddr + off, 0u);
    return 0;
}

/* ---- YCbCr decode path (sceMpegAvc*YCbCr / sceMpegAvcCsc) ----
 * MEASURED on a PSP-3000 (firmware 6.61; PSP-MPEG-001, 2026-10-31: mode 1, a 480x224 stream in a
 * 480x272 allocation; every sample of the dumped picture matched a reference decode).  The YCbCr
 * buffer is guest data.  Its 128-byte header holds, once a picture is decoded, the picture height
 * / 16 in word 0 and its width / 16 in word 1, and in words 4..11 eight plane pointers into the
 * buffer; sceMpegAvcInitYCbCr writes only the header (words 0..3 zero) and leaves the planes as
 * they are.  The planes hold the picture as 16-pixel column strips stored one after another: luma
 * plane (s & 1) + 2 * (y & 1) holds the lines of parity y & 1 of the strips of parity s & 1, 16
 * bytes per line and h / 2 lines per strip; chroma planes 4..7 do the same at half height with 8
 * chroma samples per strip line, Cb and Cr byte-interleaved.  A decode writes only the picture's
 * share of each plane.  sceMpegAvcCsc reads the planes through the header pointers (exchanging
 * two pointers exchanges the output) and converts with sr_h264_psp_rgb.  Only mode 1 is mapped,
 * the strip length from the decoded height rests on this one geometry, and an odd number of
 * strips is not measured.  The host keeps only the sceMpegAvcInitYCbCr geometry of each buffer (a
 * bound on the decode) and the presentation time of each decoded picture (the A/V measurement),
 * keyed by a hash of its plane bytes: a guest PSMF player converts another buffer it filled from
 * the decoded one, so the picture's bytes, not the buffer, name it.  Neither gates
 * sceMpegAvcCsc. */
#define YCBCR_HEADER_BYTES 128u
#define YCBCR_ALIGNMENT 16u
#define YCBCR_MODE2_PLANE 2u    /* what a mode-2 header holds where mode 1 has its plane pointers */
#define YCBCR_SLOT_COUNT 64    /* the buffers are the game's memory, so the PSP has no such limit; one game sets up over 16 (#4937) */
#define YCBCR_MODE1_MAX_W 480u
#define YCBCR_MODE1_MAX_H 272u
#define YCBCR_SCRATCH_W 512u   /* wide enough to see a picture past the mode-1 limit */
/* MEASURED (PSP-MPEG-001, PSP-3000 firmware 6.61): the PSP's decoder runs one access unit behind on
 * the YCbCr path. The first sceMpegAvcDecodeYCbCr after the decoder starts returned 0 with init 0
 * and wrote no picture; every later call returned the picture of the access unit before it, init
 * 1; sceMpegAvcDecodeStopYCbCr after the last unit handed over the one still held, status 1. */
#define MPEG_YCBCR_DECODE_LAG 1
#define YCBCR_LUMA_PLANE_MAX ((YCBCR_MODE1_MAX_W / 32u) * 8u * YCBCR_MODE1_MAX_H)
#define YCBCR_CHROMA_PLANE_MAX ((YCBCR_MODE1_MAX_W / 32u) * 4u * YCBCR_MODE1_MAX_H)
/* MEASURED (PSP-MPEG-001): sceMpegAvcCsc's refusal of a zeroed header, of a range outside the
 * picture and of a destination narrower than the range. */
#define MPEG_ERROR_CSC_REFUSED 0x800001FEu

typedef struct {
    uint32_t mpeg, buf, width, height;   /* the sceMpegAvcInitYCbCr geometry; 0 when unknown */
    uint32_t mode;                       /* the sceMpegAvcInitYCbCr mode: 1, 2 or 3 */
    uint8_t *picture;                    /* mode 2: the last decoded picture as scratch planes, NULL = none */
    uint32_t pic_width, pic_height;      /* its size in the header's 16-pixel units */
    uint64_t caption, caption_hash;      /* identify the planes when converted later */
} YcbcrBuf;
static YcbcrBuf s_ycbcr[YCBCR_SLOT_COUNT];
typedef struct {
    uint32_t mpeg;
    uint64_t bytes;          /* FNV-1a of the picture's planes; 0 = free */
    int64_t pts;             /* its access unit's presentation time, -1 when it carried none */
} YcbcrPicture;
static YcbcrPicture s_ycbcr_pictures[YCBCR_SLOT_COUNT];
static unsigned s_ycbcr_picture_next;
/* The decoder's picture, and the guest planes while they are assembled or read. */
static uint8_t s_ycbcr_y[YCBCR_SCRATCH_W * YCBCR_MODE1_MAX_H];
static uint8_t s_ycbcr_cb[(YCBCR_SCRATCH_W / 2u) * (YCBCR_MODE1_MAX_H / 2u)];
static uint8_t s_ycbcr_cr[(YCBCR_SCRATCH_W / 2u) * (YCBCR_MODE1_MAX_H / 2u)];
static uint8_t s_ycbcr_planes[4u * YCBCR_LUMA_PLANE_MAX + 4u * YCBCR_CHROMA_PLANE_MAX];

/* What a header describes: the plane pointers and the decoded geometry of words 0 and 1. */
typedef struct {
    uint32_t plane[8];
    uint32_t width, height;     /* multiples of 16; 0 before the first decode */
} YcbcrLayout;

static YcbcrBuf *ycbcr_find(uint32_t mpegAddr, uint32_t buf) {
    for (int i = 0; i < YCBCR_SLOT_COUNT; i++)
        if (buf && s_ycbcr[i].buf == buf && s_ycbcr[i].mpeg == mpegAddr) return &s_ycbcr[i];
    return NULL;
}

static void ycbcr_clear_slot(YcbcrBuf *b) {
    if (!b) return;
    free(b->picture);
    memset(b, 0, sizeof(*b));
}

static void ycbcr_reset_mpeg(uint32_t mpegAddr) {
    for (int i = 0; i < YCBCR_SLOT_COUNT; i++) {
        if (s_ycbcr[i].mpeg == mpegAddr) ycbcr_clear_slot(&s_ycbcr[i]);
        if (s_ycbcr_pictures[i].mpeg == mpegAddr) memset(&s_ycbcr_pictures[i], 0, sizeof(s_ycbcr_pictures[i]));
    }
}

/* The time of each access unit sceMpegAvcDecodeYCbCr takes, kept until its picture comes out
 * (one call later, MPEG_YCBCR_DECODE_LAG, or later still behind a host decoder's own delay). */
static void ycbcr_au_push(Mpeg *ctx, int64_t pts) {
    /* The guest can fetch several units before decoding. A missing stamp
     * uses the playback time queued for this unit. */
    const int later = ctx->h264Units - ctx->ycbcrWant;
    if (pts < 0 && later >= 0 && later < ctx->unitPtsCount)
        pts = ctx->unitPts[ctx->unitPtsCount - 1 - later];
    const uint32_t cap = (uint32_t)(sizeof(ctx->ycbcrAuPts) / sizeof(ctx->ycbcrAuPts[0]));
    if (ctx->ycbcrAuCount == cap) {          /* a unit whose picture never came: its time goes */
        ctx->ycbcrAuHead = (ctx->ycbcrAuHead + 1u) % cap;
        ctx->ycbcrAuCount--;
    }
    ctx->ycbcrAuPts[(ctx->ycbcrAuHead + ctx->ycbcrAuCount) % cap] = pts;
    ctx->ycbcrAuCount++;
}

/* After sceMpegAvcDecodeStopYCbCr or sceMpegAvcDecodeFlush the decoder holds no picture of an
 * access unit decoded before the call.  MEASURED for a flush between two sceMpegAvcDecode calls
 * (PSP-HLE-323, boot 538: picture 3 was owed and never came) and for a flush before
 * sceMpegAvcDecodeStop, which then has none to give (PSP-MPEG-REST-001, boot 486).
 * UNMEASURED MODEL (#279, #286) for sceMpegAvcDecodeYCbCr: the next one is a first call after the
 * decoder starts: 0 with init 0 (PSP-MPEG-001 measured that for a fresh decoder), and the picture
 * after it is the first unit taken after the call.  A host decoder can still hold pictures of
 * earlier units (Media Foundation keeps one until more input arrives): those are counted here and
 * dropped as they come, with their times.  The model uses only the guest's own calls.  What a PSP
 * does when a sceMpegAvcDecodeYCbCr follows a stop or a flush in mid-stream is not measured, nor is
 * either call in a movie with B pictures: there the pictures dropped are the next ones in the order
 * they are shown. */
static void ycbcr_carry_drop(Mpeg *ctx);

#ifdef SR_MPEG_HOST_DECODER   /* the guard of its callers */
/* A drained decoder that gives nothing more owes nothing: a unit whose picture is still missing was damaged. */
static void ycbcr_decoder_is_empty(Mpeg *ctx) {
    mpeg_units_write_off(ctx);
    ctx->ycbcrWant = ctx->h264Frames;
}
#endif

static void ycbcr_drop_held(Mpeg *ctx) {
    ctx->ycbcrLag = 0;
    const int owed = ctx->ycbcrWant - ctx->h264Frames;
    ctx->ycbcrStale = owed > 0 ? owed : 0;
    ctx->ycbcrAuCount = 0u;
    ycbcr_carry_drop(ctx);   /* a carried picture of a unit taken before the call goes too */
}

/* Drop the picture a reopen carried (ycbcr_carry_held), counted as stale: it is a picture of a
 * unit taken before a stop or a flush, which the guest no longer gets. */
static void ycbcr_carry_drop(Mpeg *ctx) {
    if (!ctx->ycbcrCarry) return;
    free(ctx->ycbcrCarry);
    ctx->ycbcrCarry = NULL;
    ctx->picStale++;
}

#ifdef SR_MPEG_HOST_DECODER
/* The scratch planes as the target a YCbCr picture is pulled into. */
static void ycbcr_scratch_target(SrH264FrameTarget *target) {
    memset(target, 0, sizeof(*target));
    target->kind = SR_H264_TARGET_HOST_YUV;
    target->host_buffer = s_ycbcr_y;
    target->host_width = (int)YCBCR_SCRATCH_W;
    target->host_height = (int)YCBCR_MODE1_MAX_H;
    target->host_stride = (int)YCBCR_SCRATCH_W;
    target->host_cb = s_ycbcr_cb;
    target->host_cr = s_ycbcr_cr;
    target->host_c_stride = (int)(YCBCR_SCRATCH_W / 2u);
}
#endif

/* UNMEASURED MODEL (#3588). On the YCbCr path the PSP's decoder runs a unit behind
 * (MPEG_YCBCR_DECODE_LAG), so at the end of a feed closed short the drained host decoder still
 * holds the picture of the last unit, which the next sceMpegAvcDecodeYCbCr or
 * sceMpegAvcDecodeStopYCbCr hands over. A reopen resets that decoder (sr_h264_reopen), so the
 * picture is taken out first and kept here until one of those calls hands it over: no picture is
 * lost, and every later one keeps its own unit's time. Returns 1 when no picture was owed or it
 * is kept, 0 when the decoder gave none, and -1 when there was no memory to keep it (the picture
 * is then dropped and not counted, so the unit the caller writes off leaves frames and units
 * level). Pictures of units taken before a stop or a flush are dropped here, also when that was the
 * last call: none may be left to count against a picture of the opened feed. */
#if defined(SR_MPEG_HOST_DECODER) || defined(SR_MPEG_MEDIA_SELFTEST)
static int ycbcr_carry_held(Mpeg *ctx) {
    if (ctx->h264Frames >= ctx->h264Units || (!ctx->ycbcrLag && !ctx->ycbcrStale)) return 1;
#ifdef SR_MPEG_HOST_DECODER
    SrH264FrameTarget target;
    SrH264FrameInfo info;
    ycbcr_scratch_target(&target);
    while ((ctx->ycbcrLag || ctx->ycbcrStale > 0) && sr_h264_frame_ex(ctx->h264, 1, &target, &info) > 0) {
        ctx->h264Frames++;
        if (ctx->ycbcrStale > 0) {   /* a unit taken before a stop or flush */
            ctx->ycbcrStale--;
            ctx->picStale++;
            continue;
        }
        uint8_t *carry = (uint8_t *)malloc(sizeof(s_ycbcr_y) + sizeof(s_ycbcr_cb) + sizeof(s_ycbcr_cr));
        if (!carry) {
            ctx->h264Frames--;
            return -1;
        }
        memcpy(carry, s_ycbcr_y, sizeof(s_ycbcr_y));
        memcpy(carry + sizeof(s_ycbcr_y), s_ycbcr_cb, sizeof(s_ycbcr_cb));
        memcpy(carry + sizeof(s_ycbcr_y) + sizeof(s_ycbcr_cb), s_ycbcr_cr, sizeof(s_ycbcr_cr));
        ctx->ycbcrCarry = carry;
        ctx->ycbcrCarryInfo = info;
        return 1;
    }
    /* The drained decoder has nothing for a dropped unit: that unit gives no picture. */
    ctx->h264Units -= ctx->ycbcrStale;
    ctx->unitsNoPicture += ctx->ycbcrStale;
    ctx->ycbcrWant -= ctx->ycbcrStale;
    ctx->ycbcrStale = 0;
    if (!ctx->ycbcrLag) return 1;
#endif
    return 0;
}
#endif

/* Put the carried picture back in the scratch planes, for the call that hands it over. */
static void ycbcr_carry_restore(Mpeg *ctx, SrH264FrameInfo *info) {
    memcpy(s_ycbcr_y, ctx->ycbcrCarry, sizeof(s_ycbcr_y));
    memcpy(s_ycbcr_cb, ctx->ycbcrCarry + sizeof(s_ycbcr_y), sizeof(s_ycbcr_cb));
    memcpy(s_ycbcr_cr, ctx->ycbcrCarry + sizeof(s_ycbcr_y) + sizeof(s_ycbcr_cb), sizeof(s_ycbcr_cr));
    *info = ctx->ycbcrCarryInfo;
    free(ctx->ycbcrCarry);
    ctx->ycbcrCarry = NULL;
}

static int64_t ycbcr_au_pop(Mpeg *ctx) {
    const uint32_t cap = (uint32_t)(sizeof(ctx->ycbcrAuPts) / sizeof(ctx->ycbcrAuPts[0]));
    if (!ctx->ycbcrAuCount) return -1;
    int64_t pts = ctx->ycbcrAuPts[ctx->ycbcrAuHead];
    ctx->ycbcrAuHead = (ctx->ycbcrAuHead + 1u) % cap;
    ctx->ycbcrAuCount--;
    return pts;
}

/* Every decoded picture is an entry of its own; the oldest entry gives way to a new one. */
static void ycbcr_picture_set(uint32_t mpegAddr, uint64_t bytes, int64_t pts) {
    if (!bytes) return;
    YcbcrPicture *p = &s_ycbcr_pictures[s_ycbcr_picture_next++ % YCBCR_SLOT_COUNT];
    p->mpeg = mpegAddr;
    p->bytes = bytes;
    p->pts = pts;
}

static void ycbcr_caption(uint32_t owner, uint32_t mpegAddr, uint32_t buf, uint64_t bytes) {
    sr_movie_caption_picture(owner);
    YcbcrBuf *slot = ace_captions_on() ? ycbcr_find(mpegAddr, buf) : NULL;
    if (slot) {
        slot->caption = ace_captions_current(owner);
        slot->caption_hash = bytes;
    }
}

/* The time of the decoded picture with these bytes, or -1 when there is none, or when identical
 * pictures with different times are recorded (a still scene): which one is shown is unknown. */
static int64_t ycbcr_picture_pts(uint32_t mpegAddr, uint64_t bytes) {
    int64_t pts = -1;
    int found = 0;
    for (int i = 0; i < YCBCR_SLOT_COUNT; i++) {
        const YcbcrPicture *p = &s_ycbcr_pictures[i];
        if (!bytes || p->bytes != bytes || p->mpeg != mpegAddr) continue;
        if (found && p->pts != pts) return -1;
        pts = p->pts;
        found = 1;
    }
    return pts;
}

/* The slot of (mpeg, buf), taking a free one when there is none. */
static YcbcrBuf *ycbcr_slot(uint32_t mpegAddr, uint32_t buf) {
    YcbcrBuf *b = ycbcr_find(mpegAddr, buf);
    if (b) return b;
    for (int i = 0; i < YCBCR_SLOT_COUNT; i++)
        if (!s_ycbcr[i].buf) {
            b = &s_ycbcr[i];
            b->mpeg = mpegAddr;
            b->buf = buf;
            return b;
        }
    return NULL;
}

static int ycbcr_header_read(uint32_t buf, YcbcrLayout *l) {
    memset(l, 0, sizeof(*l));
    if (!buf || (buf & 3u) || !sr_guest_span_readable(buf, YCBCR_HEADER_BYTES)) return 0;
    uint32_t rows = MEM_R32(buf), cols = MEM_R32(buf + 4u);
    if (rows <= MPEG_MAX_DIMENSION / 16u && cols <= MPEG_MAX_DIMENSION / 16u) {
        l->height = rows * 16u;
        l->width = cols * 16u;
    }
    for (uint32_t i = 0; i < 8u; i++) l->plane[i] = MEM_R32(buf + 16u + 4u * i);
    return 1;
}

/* Bytes plane i (luma 0..3, chroma 4..7) holds of a width x height picture. */
static uint32_t ycbcr_plane_bytes(int i, uint32_t width, uint32_t height) {
    uint32_t strips = width / 16u;
    uint32_t mine = (strips + 1u - (uint32_t)(i & 1)) / 2u;
    return mine * (i < 4 ? 8u : 4u) * height;
}

static uint8_t *ycbcr_scratch_plane(int i) {
    return s_ycbcr_planes + (i < 4 ? (uint32_t)i * YCBCR_LUMA_PLANE_MAX
                                   : 4u * YCBCR_LUMA_PLANE_MAX + (uint32_t)(i - 4) * YCBCR_CHROMA_PLANE_MAX);
}

/* Plane and byte offset of luma sample (x, y) and of chroma pair (cx, cy) (Cb, then Cr). */
static uint32_t ycbcr_luma_at(uint32_t x, uint32_t y, uint32_t height, int *plane) {
    uint32_t s = x >> 4;
    *plane = (int)((s & 1u) + 2u * (y & 1u));
    return (s >> 1) * 8u * height + (y >> 1) * 16u + (x & 15u);
}
static uint32_t ycbcr_chroma_at(uint32_t cx, uint32_t cy, uint32_t height, int *plane) {
    uint32_t s = cx >> 3;
    *plane = 4 + (int)((s & 1u) + 2u * (cy & 1u));
    return (s >> 1) * 4u * height + (cy >> 1) * 16u + (cx & 7u) * 2u;
}

/* Copy the picture's share of every plane between guest memory and the scratch planes. The value a mode-2
 * header has for a plane is no address, and guest address 2 would pass for one. */
static int ycbcr_planes_in(const YcbcrLayout *l, uint32_t width, uint32_t height) {
    for (int i = 0; i < 8; i++) {
        uint32_t n = ycbcr_plane_bytes(i, width, height);
        if (n && (l->plane[i] <= YCBCR_MODE2_PLANE || !sr_guest_copy_in(ycbcr_scratch_plane(i), l->plane[i], n))) return 0;
    }
    return 1;
}
static int ycbcr_planes_writable(const YcbcrLayout *l, uint32_t width, uint32_t height) {
    for (int i = 0; i < 8; i++) {
        uint32_t n = ycbcr_plane_bytes(i, width, height);
        if (n && (l->plane[i] <= YCBCR_MODE2_PLANE || !sr_guest_span_writable_any_view(l->plane[i], n))) return 0;
    }
    return 1;
}
static void ycbcr_planes_out(const YcbcrLayout *l, uint32_t width, uint32_t height) {
    for (int i = 0; i < 8; i++) {
        uint32_t n = ycbcr_plane_bytes(i, width, height);
        if (n) sr_guest_copy_out(l->plane[i], ycbcr_scratch_plane(i), n);
    }
}

/* FNV-1a of the picture's share of the scratch planes (never 0). */
static uint64_t ycbcr_planes_hash(uint32_t width, uint32_t height) {
    uint64_t h = 1469598103934665603ull;
    for (int i = 0; i < 8; i++) {
        const uint8_t *p = ycbcr_scratch_plane(i);
        for (uint32_t n = ycbcr_plane_bytes(i, width, height), k = 0; k < n; k++)
            h = (h ^ p[k]) * 1099511628211ull;
    }
    return h ? h : 1u;
}

static int ycbcr_mode1_geometry(uint32_t width, uint32_t height) {
    return width && height && !(width & 15u) && !(height & 15u) &&
           width <= YCBCR_MODE1_MAX_W && height <= YCBCR_MODE1_MAX_H;
}

static int ycbcr_pointer_valid(uint32_t addr, uint32_t size, uint32_t alignment) {
    return addr && !(addr & (alignment - 1u)) && sr_guest_span_writable(addr, size);
}

/* MEASURED (PSP-MPEG-001): mode 1 needs a width and height that are multiples of 16 within
 * 480x272 and gives 128 + 1.5 w h; mode 2 gives 128 whatever the size; mode 3 gives 1.5 w h with
 * no header (15x16 gives 360, 0x0 gives 0).  Every other mode, and mode 1 outside its limits, is
 * refused with SCE_MPEG_ERROR_INVALID_VALUE and a size of 0.  The PSMF stream's own geometry is
 * not checked. On boot 416 only 496x272 needed padding. Rounding every row to 32
 * would also pad 720x480, which the PSP did not do. */
uint32_t mpeg_avc_query_ycbcr_size(uint32_t mpegAddr, uint32_t mode, uint32_t width,
                                   uint32_t height, uint32_t resultAddr) {
    Mpeg *ctx = mpeg_find(mpegAddr);
    if (!ctx) return (uint32_t)-1;
    if (!resultAddr || (resultAddr & 3u) || !sr_guest_span_writable(resultAddr, 4u))
        return mpeg_contract_error("sceMpegAvcQueryYCbCrSize", "unaligned or invalid result pointer", SCE_MPEG_ERROR_INVALID_VALUE);
    uint64_t size;
    if (mode == 1u && ycbcr_mode1_geometry(width, height)) {
        size = (uint64_t)width * height * 3u / 2u + YCBCR_HEADER_BYTES;
    } else if (mode == 2u) {
        size = YCBCR_HEADER_BYTES;
    } else if (mode == 3u) {
        if (height == YCBCR_MODE1_MAX_H && (width == 496u || width == 512u)) {
            width = 512u;
        } else if ((width > YCBCR_MODE1_MAX_W && !(width == 720u && height == 480u)) ||
                   height > MPEG_MAX_DIMENSION) {
            MEM_W32(resultAddr, 0);
            return mpeg_contract_error("sceMpegAvcQueryYCbCrSize", "this mode 3 size was not measured",
                                       SCE_MPEG_ERROR_INVALID_VALUE);
        }
        size = (uint64_t)width * height * 3u / 2u;
    } else {
        MEM_W32(resultAddr, 0);
        return SCE_MPEG_ERROR_INVALID_VALUE;
    }
    MEM_W32(resultAddr, (uint32_t)size);
    return 0;
}

static void ycbcr_forget_picture(YcbcrBuf *b) {
    b->caption = 0;
    free(b->picture);
    b->picture = NULL;
    b->pic_width = b->pic_height = 0u;
}

/* A mode-2 buffer's 128 bytes: the picture's size in words 0 and 1 (0 before a decode) and 2 where mode 1
 * has its plane pointers. */
static void ycbcr_mode2_header(uint32_t buf, uint32_t width, uint32_t height) {
    for (uint32_t off = 0; off < YCBCR_HEADER_BYTES; off += 4u)
        MEM_W32(buf + off, off == 0u ? height / 16u : off == 4u ? width / 16u : (off >= 16u && off < 48u) ? YCBCR_MODE2_PLANE : 0u);
}

/* Mode 1: its header is MEASURED (above); a buffer of Wa x Ha gets the pointers, in memory
 * order, P0 = buf + 128, P2, P4 (luma, Wa Ha / 4 bytes each), P6 (chroma, Wa Ha / 8), P1, P3, P5
 * (luma), P7 (chroma).  The PSP's own Init limits are not measured; the query's mode-1 limits are
 * applied.
 * Mode 2 (MEASURED, PSP-MPEG-001 boot 145 and probe case 262 boot 416, 480x272): the call returns 0, writes the
 * queried 128 bytes and leaves every byte past them alone (boot 145).  Words 0 to 3 and 12 to 15 are 0 and words 4 to 11
 * are 2; the words after them were not listed before a decode and are 0 here, as they are after one.
 * Mode 3 (MEASURED, boot 416, 480x272): the call returns 0 and fills the buffer with a black frame, Y 0x10 for
 * w h bytes, then 0x80 for w h / 2.  A decode is refused (mpeg_avc_decode_ycbcr).
 * Only 480x272 was passed to Init in modes 2 and 3, so any other size is refused past the mode-1 limits. */
uint32_t mpeg_avc_init_ycbcr(uint32_t mpegAddr, uint32_t mode, uint32_t width, uint32_t height,
                             uint32_t buf) {
    Mpeg *ctx = mpeg_find(mpegAddr);
    if (!ctx) return (uint32_t)-1;
    if (mpeg_log_on())
        fprintf(stderr, "MpegAvcInitYCbCr mode=%" PRIu32 " %" PRIu32 "x%" PRIu32 " buf=0x%" PRIx32 "\n",
                mode, width, height, buf);
    if (mode == 2u || mode == 3u) {
        const uint32_t size = mode == 2u ? YCBCR_HEADER_BYTES : width * height * 3u / 2u;
        /* UNMEASURED: only 480x272 was passed to Init in modes 2 and 3; the mode-1 limits stand in. */
        if (!ycbcr_mode1_geometry(width, height))
            return mpeg_contract_error("sceMpegAvcInitYCbCr", "a mode 2 or 3 size other than a multiple of 16 within 480x272 is not measured",
                                       SCE_MPEG_ERROR_INVALID_VALUE);
        if (!ycbcr_pointer_valid(buf, size, YCBCR_ALIGNMENT))
            return mpeg_contract_error("sceMpegAvcInitYCbCr", "unaligned or truncated guest allocation", SCE_MPEG_ERROR_INVALID_VALUE);
        YcbcrBuf *m = ycbcr_slot(mpegAddr, buf);
        if (!m)
            return mpeg_contract_error("sceMpegAvcInitYCbCr", "no host slot for another YCbCr buffer", SCE_MPEG_ERROR_NO_MEMORY);
        m->width = width;
        m->height = height;
        m->mode = mode;
        ycbcr_forget_picture(m);
        if (mode == 2u) {
            ycbcr_mode2_header(buf, 0u, 0u);
        } else {
            sr_guest_fill(buf, 0x10, width * height);
            sr_guest_fill(buf + width * height, 0x80, width * height / 2u);
        }
        return 0;
    }
    if (mode != 1u)
        return mpeg_contract_error("sceMpegAvcInitYCbCr", "only modes 1 to 3 are measured", SCE_MPEG_ERROR_INVALID_VALUE);
    if (!ycbcr_mode1_geometry(width, height)) return SCE_MPEG_ERROR_INVALID_VALUE;
    if ((width / 16u) & 1u)
        return mpeg_contract_error("sceMpegAvcInitYCbCr", "the layout of an odd number of 16-pixel strips is not measured",
                                   SCE_MPEG_ERROR_INVALID_VALUE);
    uint32_t size = width * height * 3u / 2u + YCBCR_HEADER_BYTES;
    if (!ycbcr_pointer_valid(buf, size, YCBCR_ALIGNMENT))
        return mpeg_contract_error("sceMpegAvcInitYCbCr", "unaligned or truncated guest allocation", SCE_MPEG_ERROR_INVALID_VALUE);
    for (int i = 0; i < YCBCR_SLOT_COUNT; i++)
        if (s_ycbcr[i].buf == buf && s_ycbcr[i].mpeg != mpegAddr) ycbcr_clear_slot(&s_ycbcr[i]);
    YcbcrBuf *b = ycbcr_slot(mpegAddr, buf);
    if (!b)
        return mpeg_contract_error("sceMpegAvcInitYCbCr", "no host slot for another YCbCr buffer", SCE_MPEG_ERROR_NO_MEMORY);
    b->width = width;
    b->height = height;
    b->mode = 1u;
    ycbcr_forget_picture(b);
    const uint32_t q = width * height / 4u, e = width * height / 8u;
    uint32_t p[8];
    p[0] = buf + YCBCR_HEADER_BYTES;
    p[2] = p[0] + q;
    p[4] = p[2] + q;
    p[6] = p[4] + e;
    p[1] = p[6] + e;
    p[3] = p[1] + q;
    p[5] = p[3] + q;
    p[7] = p[5] + e;
    for (uint32_t off = 0; off < YCBCR_HEADER_BYTES; off += 4u)
        MEM_W32(buf + off, off >= 16u && off < 48u ? p[(off - 16u) / 4u] : 0u);
    return 0;
}

/* sceMpegAvcDecodeMode(mpeg, mode*): mode[1] is the output pixel format (0..3). */
uint32_t mpeg_avc_decode_mode(uint32_t mpegAddr, uint32_t modeAddr) {
    Mpeg *ctx = mpeg_find(mpegAddr);
    if (!ctx) return (uint32_t)-1;
    if (!modeAddr || (modeAddr & 3u) || !sr_guest_span_readable(modeAddr, 8u))
        return mpeg_contract_error("sceMpegAvcDecodeMode", "unaligned or truncated mode pointer", SCE_MPEG_ERROR_INVALID_VALUE);
    uint32_t pm = MEM_R32(modeAddr + 4u);
    if (pm > 3u)
        return mpeg_contract_error("sceMpegAvcDecodeMode", "unsupported pixel mode", SCE_MPEG_ERROR_INVALID_VALUE);
    ctx->pixelMode = (int)pm;
    return 0;
}

/* The decoder's picture (pw x ph samples) into the scratch planes, in the strip layout of h lines. */
static void ycbcr_scratch_lay_out(uint32_t pw, uint32_t ph, uint32_t h) {
    int plane;
    for (uint32_t y = 0; y < ph; y++)
        for (uint32_t x = 0; x < pw; x++) {
            uint32_t off = ycbcr_luma_at(x, y, h, &plane);
            ycbcr_scratch_plane(plane)[off] = s_ycbcr_y[y * YCBCR_SCRATCH_W + x];
        }
    for (uint32_t cy = 0; cy < (ph + 1u) / 2u; cy++)
        for (uint32_t cx = 0; cx < (pw + 1u) / 2u; cx++) {
            uint32_t off = ycbcr_chroma_at(cx, cy, h, &plane);
            ycbcr_scratch_plane(plane)[off] = s_ycbcr_cb[cy * (YCBCR_SCRATCH_W / 2u) + cx];
            ycbcr_scratch_plane(plane)[off + 1u] = s_ycbcr_cr[cy * (YCBCR_SCRATCH_W / 2u) + cx];
        }
}

/* Write the decoded picture (pw x ph samples in the scratch planes) through buf's header.  A mode-2
 * buffer gets its 128-byte header, and the picture stays with the runtime (YcbcrBuf.picture). */
static uint32_t ycbcr_store_picture(uint32_t mpegAddr, uint32_t buf, const YcbcrLayout *l, int pw, int ph,
                                    uint64_t *bytes) {
    if (pw <= 0 || ph <= 0 || (uint32_t)pw > YCBCR_MODE1_MAX_W || (uint32_t)ph > YCBCR_MODE1_MAX_H)
        return mpeg_contract_error("sceMpegAvcDecodeYCbCr", "a picture larger than 480x272 is beyond the measured layout",
                                   SCE_MPEG_ERROR_INVALID_VALUE);
    const uint32_t w = ((uint32_t)pw + 15u) & ~15u, h = ((uint32_t)ph + 15u) & ~15u;
    YcbcrBuf *slot = ycbcr_find(mpegAddr, buf);
    if (slot && slot->mode == 2u) {
        /* MEASURED: after the decode the 128 bytes hold word 0 = height / 16, word 1 = width / 16, words
         * 4..11 = 2 and every other listed one 0 (PSP-MPEG-001 boot 145, 480x224; probe case 262 boot 416, 480x272),
         * and the bytes past them are untouched (boot 145).  So the picture is not in guest memory, and sceMpegAvcCsc still
         * converts it (boot 416).  It is kept here per buffer.  UNMEASURED: whether a PSP keeps one picture for each
         * buffer or only the decoder's last one. */
        if (!slot->picture && !(slot->picture = (uint8_t *)malloc(sizeof(s_ycbcr_planes))))
            return mpeg_contract_error("sceMpegAvcDecodeYCbCr", "no host memory for a mode-2 picture", SCE_MPEG_ERROR_NO_MEMORY);
        memset(s_ycbcr_planes, 0x10, 4u * YCBCR_LUMA_PLANE_MAX);   /* what a cropped picture leaves is black */
        memset(s_ycbcr_planes + 4u * YCBCR_LUMA_PLANE_MAX, 0x80, 4u * YCBCR_CHROMA_PLANE_MAX);
        ycbcr_scratch_lay_out((uint32_t)pw, (uint32_t)ph, h);
        memcpy(slot->picture, s_ycbcr_planes, sizeof(s_ycbcr_planes));
        slot->pic_width = w;
        slot->pic_height = h;
        ycbcr_mode2_header(buf, w, h);
        *bytes = sr_psmf_av_active() || ace_captions_on() ? ycbcr_planes_hash(w, h) : 0u;
        return 0;
    }
    if ((w / 16u) & 1u)
        return mpeg_contract_error("sceMpegAvcDecodeYCbCr", "the layout of an odd number of 16-pixel strips is not measured",
                                   SCE_MPEG_ERROR_INVALID_VALUE);
    if (slot && slot->width && (w / 32u) * h > (slot->width / 32u) * slot->height)
        return mpeg_contract_error("sceMpegAvcDecodeYCbCr", "the picture is larger than the YCbCr allocation",
                                   SCE_MPEG_ERROR_INVALID_VALUE);
    if (!ycbcr_planes_writable(l, w, h) || !ycbcr_planes_in(l, w, h))
        return mpeg_contract_error("sceMpegAvcDecodeYCbCr", "the header's plane pointers do not reach guest memory",
                                   SCE_MPEG_ERROR_INVALID_VALUE);
    ycbcr_scratch_lay_out((uint32_t)pw, (uint32_t)ph, h);
    ycbcr_planes_out(l, w, h);
    MEM_W32(buf, h / 16u);
    MEM_W32(buf + 4u, w / 16u);
    *bytes = sr_psmf_av_active() || ace_captions_on() ? ycbcr_planes_hash(w, h) : 0u;
    return 0;
}

/* sceMpegAvcDecodeYCbCr(mpeg, au, ycbcr*, init*): the buffer argument points at the YCbCr
 * allocation address, and init is the guest-visible picture-ready result. */
uint32_t mpeg_avc_decode_ycbcr(uint32_t mpegAddr, uint32_t auAddr, uint32_t bufPtr, uint32_t initAddr) {
    Mpeg *ctx = mpeg_find(mpegAddr);
    if (!ctx) return (uint32_t)-1;
    if (!sr_guest_span_readable(auAddr, 24u) || !sr_guest_span_readable(bufPtr, 4u) ||
        !sr_guest_span_writable(initAddr, 4u) || (bufPtr & 3u) || (initAddr & 3u))
        return mpeg_contract_error("sceMpegAvcDecodeYCbCr", "invalid AU, buffer, or init pointer", (uint32_t)-1);
    uint32_t buf = MEM_R32(bufPtr);
    YcbcrLayout layout;
    if (!ycbcr_header_read(buf, &layout))
        return mpeg_contract_error("sceMpegAvcDecodeYCbCr", "unaligned or unreadable YCbCr header", SCE_MPEG_ERROR_INVALID_VALUE);
    const YcbcrBuf *target_slot = ycbcr_find(mpegAddr, buf);
    if (target_slot && target_slot->mode == 3u) {
        /* On the PSP the first call on a mode-3 buffer returned 0 and wrote a 16-byte {h/16, w/16, 0, 0}
         * header over a black frame (Y 0x10 for w*h bytes, then 0x80 for w*h/2; the header overlays the
         * start of Y), and the second never returned (PSP-MPEG-001 boots 145 and 152).  Probe case 262
         * (boot 416) made one decode: 0, no picture, and the buffer as Init left it, with no header.  A real
         * picture's layout was never observed, so none is invented. */
        MEM_W32(initAddr, 0u);
        return mpeg_contract_error("sceMpegAvcDecodeYCbCr", "decoding into a mode-3 YCbCr buffer is not measured (it blocked the PSP)",
                                   SCE_MPEG_ERROR_INVALID_VALUE);
    }
    g_mpeg_avcdec++;
    if (!ctx->h264Init || ctx->h264 < 0) {
        MEM_W32(initAddr, 0u);
        return h264_backend_error("sceMpegAvcDecodeYCbCr");
    }
    mpeg_unit_decoded(ctx);
    ctx->ycbcrLag = MPEG_YCBCR_DECODE_LAG;
    if (ctx->h264Pictureless) {
        ctx->h264Pictureless--;
    } else if (ctx->h264Again && ctx->ycbcrWant >= ctx->h264Units) {
        ctx->h264Again--;   /* no new unit, so no further picture is owed */
    } else {
        /* A new unit, or one that is handed out again in place of one the game took and never decoded: that one's
         * picture is still owed, or the movie would not end. */
        if (ctx->h264Again) ctx->h264Again--;
        ctx->ycbcrWant++;
        ycbcr_au_push(ctx, au_read_pts(auAddr));
    }
    /* The picture of the access unit before this one (MPEG_YCBCR_DECODE_LAG). */
    const int want = ctx->ycbcrWant - ctx->ycbcrLag;
    const int owed = ctx->h264Frames + ctx->ycbcrStale < want;
    int got = 0;
    SrH264FrameInfo info = {0};
    int eos = ctx->streamEnded && !ctx->feedKeepsHeld;
    if (ctx->ycbcrCarry) {   /* the picture a reopen took out of the decoder (ycbcr_carry_held) */
        ycbcr_carry_restore(ctx, &info);
        got = 1;
    }
#ifdef SR_MPEG_HOST_DECODER
    /* A host decoder can hold pictures back for longer than the PSP's one unit: Media Foundation gives a group of
     * pictures only when the next group begins, or when it is drained.  Then a call may find none, and later calls
     * find several.  Each call hands over one, in order, as sceMpegAvcDecode does: a picture that comes late is late,
     * not lost.  What is still owed when the movie ends is decoded out (`held` in mpeg_get_avc_au).  Each pull has
     * its own info: one that finds no picture clears only its own. */
    while (!got && ctx->h264Frames < want) {
        SrH264FrameTarget target;
        SrH264FrameInfo pulled;
        ycbcr_scratch_target(&target);
        int r = sr_h264_frame_ex(ctx->h264, eos, &target, &pulled);
        if (r > 0) {
            ctx->h264Frames++;
            if (ctx->ycbcrStale > 0) {   /* a unit taken before a stop or flush */
                ctx->ycbcrStale--;
                ctx->picStale++;
                continue;
            }
            info = pulled;
            got = r;
        } else if (r < 0) {
            MEM_W32(initAddr, 0u);
            return mpeg_contract_error("sceMpegAvcDecodeYCbCr", "H.264 backend rejected the access unit", SCE_MPEG_ERROR_NO_DATA);
        } else {
            if (eos) ycbcr_decoder_is_empty(ctx);
            break;
        }
    }
#endif
    ctx->avcFrameStatus = got > 0;
    if (got <= 0) {
        MEM_W32(initAddr, 0u);
        if (eos && owed)
            return mpeg_contract_error("sceMpegAvcDecodeYCbCr", "no decoded picture at end of stream", SCE_MPEG_ERROR_NO_DATA);
        return 0;
    }
    const int64_t pts = ycbcr_au_pop(ctx);
    uint64_t bytes = 0;
    uint32_t stored = ycbcr_store_picture(mpegAddr, buf, &layout, info.width, info.height, &bytes);
    if (stored) {
        ctx->picRejected++;
        MEM_W32(initAddr, 0u);
        return stored;
    }
    ctx->picDelivered++;
    ycbcr_caption(ctx->guestAddr, mpegAddr, buf, bytes);
    ycbcr_picture_set(mpegAddr, bytes, pts);
    MEM_W32(initAddr, 1u);
    if (mpeg_log_on()) {
        static int n = 0;
        if (n++ < 32 || (n & 0xFF) == 0)
            fprintf(stderr, "MpegAvcDecodeYCbCr #%d au=0x%" PRIx32 " ycbcr=0x%" PRIx32 " dec=%d frames=%d pts=%lld\n",
                    n, auAddr, buf, got, ctx->h264Frames, (long long)ctx->videoPts);
    }
    return 0;
}

/* sceMpegAvcDecodeStopYCbCr(mpeg, ycbcr*, status*): like sceMpegAvcDecodeYCbCr it takes the
 * address of the buffer pointer, and it hands over the picture the decoder still holds.
 * MEASURED (PSP-MPEG-001): given the buffer itself the call never returned; given the address
 * of the buffer pointer after the last access unit it returned 0 with status 1, and the
 * sceMpegAvcDecodeStop that followed returned status 0.  The PSP decoder runs one access unit
 * behind (the first sceMpegAvcDecodeYCbCr gives no picture), so it holds one.  Here a picture
 * the decoder can still give for an access unit the game took is written through the buffer's
 * header with status 1; otherwise the status is 0 and nothing is written.  As in
 * sceMpegAvcDecodeYCbCr the decoder is drained only once the whole stream has been fed: a
 * decoder that holds its last picture until it is drained (Media Foundation) gives none before
 * that, and what the PSP does after a stop in mid-stream is not measured.  After the call the
 * decoder holds nothing (ycbcr_drop_held). */
uint32_t mpeg_avc_decode_stop_ycbcr(uint32_t mpegAddr, uint32_t bufPtr, uint32_t statusAddr) {
    Mpeg *ctx = mpeg_find(mpegAddr);
    if (!ctx) return (uint32_t)-1;
    if (!statusAddr || (statusAddr & 3u) || !sr_guest_span_writable(statusAddr, 4u) ||
        !bufPtr || (bufPtr & 3u) || !sr_guest_span_readable(bufPtr, 4u))
        return mpeg_contract_error("sceMpegAvcDecodeStopYCbCr", "invalid buffer or status pointer", (uint32_t)-1);
    uint32_t buf = MEM_R32(bufPtr);
    YcbcrLayout layout;
    if (!ycbcr_header_read(buf, &layout))
        return mpeg_contract_error("sceMpegAvcDecodeStopYCbCr", "unaligned or unreadable YCbCr header", SCE_MPEG_ERROR_INVALID_VALUE);
    const YcbcrBuf *stop_slot = ycbcr_find(mpegAddr, buf);
    if (stop_slot && stop_slot->mode == 3u)
        return mpeg_contract_error("sceMpegAvcDecodeStopYCbCr", "a mode-3 YCbCr buffer is not measured (its decode blocked the PSP)",
                                   SCE_MPEG_ERROR_INVALID_VALUE);
    int got = 0;
    SrH264FrameInfo info = {0};
    if (ctx->ycbcrCarry) {   /* the picture a reopen took out of the decoder (ycbcr_carry_held) */
        ycbcr_carry_restore(ctx, &info);
        got = 1;
    }
#ifdef SR_MPEG_HOST_DECODER
    if (!got && ctx->h264Init && ctx->h264 >= 0) {
        SrH264FrameTarget target;
        SrH264FrameInfo pulled;
        ycbcr_scratch_target(&target);
    pull:
        /* The picture of the last unit the game decoded, as on a PSP: one that a host decoder held back before it
         * can't be shown any more. */
        while ((!got || ctx->h264Frames < ctx->ycbcrWant) &&
               sr_h264_frame_ex(ctx->h264, ctx->streamEnded, &target, &pulled) > 0) {
            ctx->h264Frames++;
            if (ctx->ycbcrStale > 0) {   /* a unit taken before an earlier stop or flush */
                ctx->ycbcrStale--;
                ctx->picStale++;
                continue;
            }
            if (got) {                          /* the picture this one overwrote, and its time */
                (void)ycbcr_au_pop(ctx);
                ctx->picSuperseded++;
            }
            info = pulled;
            got = 1;
        }
        if (ctx->streamEnded && (!got || ctx->h264Frames < ctx->ycbcrWant)) ycbcr_decoder_is_empty(ctx);
        /* A feed that ran short and waits (mpeg_feed_waits) is over for a game that stops here, when the
         * decoder holds a picture back until it is drained. A later put opens the feed again. Every whole
         * unit is out, so what the ring still holds is one that was cut off. */
        if ((!got || ctx->h264Frames < ctx->ycbcrWant) && ctx->feedWaits && !ctx->streamEnded &&
            ctx->h264Frames < ctx->h264Units) {
            ctx->streamEnded = 1;
            ctx->feedKeepsHeld = 0;
            if (ctx->ringAddr && sr_guest_span_writable(ctx->ringAddr, RB_BYTES)) rb_set(ctx->ringAddr, RB_packetsAvail, 0u);
            goto pull;
        }
    }
#endif
    const int64_t pts = got ? ycbcr_au_pop(ctx) : -1;
    ycbcr_drop_held(ctx);
    if (got) {
        uint64_t bytes = 0;
        uint32_t stored = ycbcr_store_picture(mpegAddr, buf, &layout, info.width, info.height, &bytes);
        if (stored) {
            ctx->picRejected++;
            MEM_W32(statusAddr, 0u);
            return stored;
        }
        ctx->picDelivered++;
        ycbcr_caption(ctx->guestAddr, mpegAddr, buf, bytes);
        ycbcr_picture_set(mpegAddr, bytes, pts);
    }
    MEM_W32(statusAddr, got ? 1u : 0u);
    return 0;
}

static int ycbcr_ranges_overlap(uint32_t a, uint32_t asize, uint32_t b, uint32_t bsize) {
    uint64_t a0 = a, a1 = a0 + asize, b0 = b, b1 = b0 + bsize;
    return asize && bsize && a0 < b1 && b0 < a1;
}

/* sceMpegAvcCopyYCbCr(mpeg, dst, src) is not measured: the decoded share of every plane and
 * words 0 and 1 are copied through the two headers. */
uint32_t mpeg_avc_copy_ycbcr(uint32_t mpegAddr, uint32_t dst, uint32_t src) {
    Mpeg *ctx = mpeg_find(mpegAddr);
    if (!ctx) return (uint32_t)-1;
    if (!dst || !src || (dst & (YCBCR_ALIGNMENT - 1u)) || (src & (YCBCR_ALIGNMENT - 1u)))
        return mpeg_contract_error("sceMpegAvcCopyYCbCr", "unaligned source or destination", SCE_MPEG_ERROR_INVALID_VALUE);
    YcbcrLayout from, to;
    if (!ycbcr_header_read(src, &from) || !ycbcr_header_read(dst, &to))
        return mpeg_contract_error("sceMpegAvcCopyYCbCr", "unreadable YCbCr header", SCE_MPEG_ERROR_INVALID_VALUE);
    const uint32_t w = from.width, h = from.height;
    if (!w || !h || w > YCBCR_MODE1_MAX_W || h > YCBCR_MODE1_MAX_H || ((w / 16u) & 1u))
        return mpeg_contract_error("sceMpegAvcCopyYCbCr", "the source holds no decoded picture", SCE_MPEG_ERROR_INVALID_VALUE);
    if (dst == src) return 0;
    if (from.plane[0] == YCBCR_MODE2_PLANE || to.plane[0] == YCBCR_MODE2_PLANE)
        return mpeg_contract_error("sceMpegAvcCopyYCbCr", "a copy from or into a mode-2 buffer is not measured",
                                   SCE_MPEG_ERROR_INVALID_VALUE);
    YcbcrBuf *toInit = ycbcr_find(mpegAddr, dst);
    if (toInit && toInit->width && (w / 32u) * h > (toInit->width / 32u) * toInit->height)
        return mpeg_contract_error("sceMpegAvcCopyYCbCr", "the picture is larger than the destination allocation",
                                   SCE_MPEG_ERROR_INVALID_VALUE);
    for (int i = 0; i < 8; i++)
        for (int j = 0; j < 8; j++)
            if (ycbcr_ranges_overlap(from.plane[i], ycbcr_plane_bytes(i, w, h),
                                     to.plane[j], ycbcr_plane_bytes(j, w, h)) ||
                ycbcr_ranges_overlap(dst, YCBCR_HEADER_BYTES, from.plane[i], ycbcr_plane_bytes(i, w, h)))
                return mpeg_contract_error("sceMpegAvcCopyYCbCr", "overlapping planes are not modeled", SCE_MPEG_ERROR_INVALID_VALUE);
    if (!ycbcr_planes_writable(&to, w, h) || !ycbcr_planes_in(&from, w, h))
        return mpeg_contract_error("sceMpegAvcCopyYCbCr", "the header's plane pointers do not reach guest memory",
                                   SCE_MPEG_ERROR_INVALID_VALUE);
    ycbcr_planes_out(&to, w, h);
    if (toInit && ace_captions_on()) {
        const YcbcrBuf *source = ycbcr_find(mpegAddr, src);
        toInit->caption = source ? source->caption : 0;
        toInit->caption_hash = source ? source->caption_hash : 0;
    }
    MEM_W32(dst, h / 16u);
    MEM_W32(dst + 4u, w / 16u);
    if (mpeg_log_on()) {
        static int n = 0;
        if (n++ < 32 || (n & 0xFF) == 0)
            fprintf(stderr, "MpegAvcCopyYCbCr #%d dst=0x%" PRIx32 " src=0x%" PRIx32 " %ux%u\n", n, dst, src,
                    (unsigned)w, (unsigned)h);
    }
    return 0;
}

/* How many pixels a 16-bit sceMpegAvcCsc writes in one piece from pixel `at` of a range's row on (its rule is
 * below): up to the end of the picture's 32-pixel column, or, when the range has the picture's whole height and
 * the piece starts with a column, up to the end of the row. */
static uint32_t csc16_piece(uint32_t x, uint32_t w, int whole, uint32_t at) {
    const uint32_t left = w - at, column = 32u - (x + at) % 32u;
    return left < column || (whole && column == 32u) ? left : column;
}

/* sceMpegAvcCsc(mpeg, ycbcr, range*, frameWidth, dest): range is {x, y, w, h} in pixels.
 * MEASURED (PSP-MPEG-001, picture 480x224): an odd x or w is refused with
 * SCE_MPEG_ERROR_INVALID_VALUE; a negative origin, a range past the picture (w 496, h 240), a
 * frame width narrower than the range (256) or a zeroed header with MPEG_ERROR_CSC_REFUSED; an
 * empty range succeeds.  The range {16, 16, 64, 64} wrote the destination from its first pixel
 * with source columns 16..79 and rows 0..63: x selects the source columns, and y had no effect in
 * that one case, so rows are taken from the top.  The same dump was identical for y 0, 16, 32 and
 * 160 (h 64, picture 480x224), so y never selects source rows; a range with y + h past the picture
 * (y 16, h 224) is refused with MPEG_ERROR_CSC_REFUSED.  MEASURED (PSP-MPEG-001 boot 145, 480x224
 * picture, range {16, y, 64, h}): y 1, 161 and 200 and h 63 return SCE_MPEG_ERROR_INVALID_VALUE
 * (0x806101FE), a y of -16 returns MPEG_ERROR_CSC_REFUSED.  Every y that was accepted is a multiple
 * of 16 and every refused-as-invalid y is not, so a y that is not a multiple of 16 is refused here
 * (inferred: y 2..15 and 17..31 were not probed, and neither were even h values that are not
 * multiples of 16); an odd h is refused the same way.
 * MEASURED, 16-bit pixel modes (PSP-MPEG-CSC16-001, boot 503, 480x272 picture): the colour bits are
 * those of the 8888 conversion, cut off and not rounded (5650, 5551 and 4444 packing as modeled
 * below), and the alpha bit or nibble is 0.  A range of the picture's whole height gives plain rows,
 * whatever its width.  A lower one is written in pieces that end with the source's 32-pixel columns
 * and lie where they would if a pixel had four bytes: whole columns start 64 pixels apart, and {16, 0,
 * 64, 64} gives 16 pixels at 0, 32 at 32 and 16 at 96 (PSP-MPEG-REST-001, boot 486).  The pixels between
 * the pieces keep their old bytes.  A piece that starts past the stride lies in a later row, and where
 * two meet the one further right in the source stays.  A range of the whole height that starts at x 16,
 * inside a column, has that one gap: 16 pixels, 16 left alone, then the rest of the row.
 * NOT MEASURED: a picture of another height converted whole, which gives plain rows too (a game that
 * does it shows a picture). */
uint32_t mpeg_avc_csc(uint32_t mpegAddr, uint32_t buf, uint32_t rangeAddr, uint32_t frameWidth,
                      uint32_t dest) {
    Mpeg *ctx = mpeg_find(mpegAddr);
    if (!ctx) return (uint32_t)-1;
    if (!rangeAddr || (rangeAddr & 3u) || !sr_guest_span_readable(rangeAddr, 16u) ||
        !dest || (dest & 3u))
        return mpeg_contract_error("sceMpegAvcCsc", "unaligned or truncated range/destination pointer", SCE_MPEG_ERROR_INVALID_VALUE);
    if (frameWidth == 0) frameWidth = (uint32_t)ctx->defaultFrameWidth;
    if (!frameWidth || frameWidth > MPEG_MAX_DIMENSION || ctx->pixelMode < 0 || ctx->pixelMode > 3)
        return mpeg_contract_error("sceMpegAvcCsc", "invalid stride or pixel mode", SCE_MPEG_ERROR_INVALID_VALUE);
    YcbcrLayout l;
    if (!ycbcr_header_read(buf, &l))
        return mpeg_contract_error("sceMpegAvcCsc", "unaligned or unreadable YCbCr header", SCE_MPEG_ERROR_INVALID_VALUE);
    if (!l.width || !l.height) return MPEG_ERROR_CSC_REFUSED;
    if (l.width > YCBCR_MODE1_MAX_W || l.height > YCBCR_MODE1_MAX_H || ((l.width / 16u) & 1u))
        return mpeg_contract_error("sceMpegAvcCsc", "the header describes a picture beyond the measured layout",
                                   MPEG_ERROR_CSC_REFUSED);
    const int64_t x = (int32_t)MEM_R32(rangeAddr), y = (int32_t)MEM_R32(rangeAddr + 4u);
    const int64_t w = (int32_t)MEM_R32(rangeAddr + 8u), h = (int32_t)MEM_R32(rangeAddr + 12u);
    if ((x & 1) || (w & 1) || (y & 15) || (h & 1)) return SCE_MPEG_ERROR_INVALID_VALUE;
    if (x < 0 || y < 0 || w < 0 || h < 0 || x + w > (int64_t)l.width || y + h > (int64_t)l.height)
        return MPEG_ERROR_CSC_REFUSED;
    if (w == 0 || h == 0) return 0;
    if ((uint64_t)w > frameWidth) return MPEG_ERROR_CSC_REFUSED;
    /* A mode-2 buffer holds no plane pointers, and its picture converts like a mode-1 one: MEASURED (probe case 262
     * boot 416, 8888, {0, 0, 480, 272}: the picture the decode gave, pixel for pixel).  Boot 145 read zero pixels
     * from a private movie, whose picture is not known.  The 16-bit modes were not measured. */
    const YcbcrBuf *csc_slot = ycbcr_find(mpegAddr, buf);
    /* A game can put a mode-1 picture there itself, with its header and planes: then that one counts. */
    const int mode2 = csc_slot && csc_slot->mode == 2u && l.plane[0] == YCBCR_MODE2_PLANE;
    if (mode2 && ctx->pixelMode != 3)
        return mpeg_contract_error("sceMpegAvcCsc", "a 16-bit CSC of a mode-2 buffer is not measured", MPEG_ERROR_CSC_REFUSED);
    if (mode2) {
        if (!csc_slot->picture || csc_slot->pic_width != l.width || csc_slot->pic_height != l.height)
            return mpeg_contract_error("sceMpegAvcCsc", "the mode-2 buffer's header names a picture that was not decoded into it",
                                       MPEG_ERROR_CSC_REFUSED);
        memcpy(s_ycbcr_planes, csc_slot->picture, sizeof(s_ycbcr_planes));
    } else if (!ycbcr_planes_in(&l, l.width, l.height)) {
        return mpeg_contract_error("sceMpegAvcCsc", "the header's plane pointers do not reach guest memory",
                                   MPEG_ERROR_CSC_REFUSED);
    }
    uint32_t bpp = ctx->pixelMode == 3 ? 4u : 2u;
    /* The pieces of a row: 8888 is one piece, and each 16-bit one lies `at` * 4 bytes into the row. */
    const int whole = h == (int64_t)l.height;
    uint32_t pieces = 0u, reach = 0u;   /* their number, and the pixel the last one ends at */
    for (uint32_t at = 0u, n; at < (uint32_t)w; at += n, pieces++) {
        n = bpp == 4u ? (uint32_t)w : csc16_piece((uint32_t)x, (uint32_t)w, whole, at);
        reach = at * 4u / bpp + n;
    }
    if (bpp == 2u && whole && l.height != YCBCR_MODE1_MAX_H) {
        static int noted = 0;
        if (!noted++)
            fprintf(stderr, "MPEG_CSC: a whole %" PRIu32 "x%" PRIu32 " picture in 16 bits gets plain rows, as one 272 rows high was "
                            "measured (unmeasured model, #302)\n", l.width, l.height);
    }
    SrGuestRectSpan span;
    /* The destination may be a swizzled VRAM mirror view (#1049), so each row is built in a
     * host scratch row and written with sr_guest_copy_out(), which translates it piece by
     * piece and prepares/commits the VRAM span of every piece. */
    if (!sr_guest_rect_geometry(dest, 0u, 0u, frameWidth, reach, (uint32_t)h, bpp, &span) ||
        !sr_guest_span_writable_any_view(span.first, span.total_bytes))
        return mpeg_contract_error("sceMpegAvcCsc", "destination rectangle is out of bounds", SCE_MPEG_ERROR_INVALID_VALUE);
    uint8_t *out = (uint8_t *)calloc(1u, span.row_bytes);
    if (!out)
        return mpeg_contract_error("sceMpegAvcCsc", "no scratch row for the destination", SCE_MPEG_ERROR_INVALID_VALUE);
    /* From the last row to the first: a piece further right in the source stays on top where two meet. */
    for (uint32_t row = (uint32_t)h; row-- > 0u;) {
        uint32_t rowAddr = span.first + row * span.row_pitch;
#ifdef SR_MPEG_CSC_NO_WRITE_MUTANT
        (void)out;
        (void)rowAddr;
#else
        for (uint32_t col = 0; col < (uint32_t)w; col++) {
            const uint32_t sx = (uint32_t)x + col, sy = row;
            int lp, cp;
            uint32_t lo = ycbcr_luma_at(sx, sy, l.height, &lp);
            uint32_t co = ycbcr_chroma_at(sx >> 1, sy >> 1, l.height, &cp);
            const uint8_t *chroma = ycbcr_scratch_plane(cp) + co;
            uint8_t r, g, bl;
            sr_h264_psp_rgb(ycbcr_scratch_plane(lp)[lo], chroma[0], chroma[1], &r, &g, &bl);
            uint16_t v16;
            switch (ctx->pixelMode) {
                case 0:
                    v16 = (uint16_t)((r >> 3) | ((g >> 2) << 5) | ((bl >> 3) << 11));
                    memcpy(out + col * 2u, &v16, 2u);
                    break;
                case 1:   /* alpha bit 0, as measured */
                    v16 = (uint16_t)((r >> 3) | ((g >> 3) << 5) | ((bl >> 3) << 10));
                    memcpy(out + col * 2u, &v16, 2u);
                    break;
                case 2:   /* alpha nibble 0, as measured */
                    v16 = (uint16_t)((r >> 4) | ((g >> 4) << 4) | ((bl >> 4) << 8));
                    memcpy(out + col * 2u, &v16, 2u);
                    break;
                default:   /* 8888: R, G, B and alpha 0 */
                    out[col * 4u + 0] = r;
                    out[col * 4u + 1] = g;
                    out[col * 4u + 2] = bl;
                    out[col * 4u + 3] = 0u;
                    break;
            }
        }
        for (uint32_t at = 0u, n; at < (uint32_t)w; at += n) {
            n = bpp == 4u ? (uint32_t)w : csc16_piece((uint32_t)x, (uint32_t)w, whole, at);
            sr_guest_copy_out(rowAddr + at * 4u, out + at * bpp, n * bpp);
        }
#endif
    }
    free(out);
    /* Movie provenance (#2111, ge_shared.h): a conversion in one piece writes w x h pixels of the picture
     * at dest. Its rows are the ones the header's plane pointers name, whatever y is, so conversions whose
     * luma pointers each start 8 bytes a row below the last (ycbcr_luma_at) are strips of one picture;
     * 16-bit pieces with gaps between them are no picture a texture or a framebuffer shows whole, so
     * they are not noted. */
    if (pieces == 1u) {
        uint64_t caption = csc_slot ? csc_slot->caption : 0;
        if (caption && csc_slot->caption_hash != ycbcr_planes_hash(l.width, l.height)) caption = 0;
        int luma;
        const uint32_t column = ycbcr_luma_at((uint32_t)x, 0u, l.height, &luma);
        const uint32_t at = l.plane[luma] + column;
        const SrMovieRows rows = { at, at + (uint32_t)h * 8u, l.height };
        /* A mode-2 picture is not in guest memory: no plane pointer says which of its rows these are, and
         * a conversion always starts at its first row. So it is a picture that no strip extends. */
        sr_movie_note_strip(ctx->guestAddr, span.first, frameWidth, (uint32_t)ctx->pixelMode, (uint32_t)w,
                            (uint32_t)h, mode2 ? NULL : &rows, caption);
    }
    if (mpeg_log_on()) {
        static int n = 0;
        if (n++ < 32 || (n & 0xFF) == 0)
            fprintf(stderr, "MpegAvcCsc #%d ycbcr=0x%" PRIx32 " dest=0x%" PRIx32 " fw=%" PRIu32 " range=%d,%d %dx%d\n",
                    n, buf, dest, frameWidth, (int)x, (int)y, (int)w, (int)h);
    }
    const int64_t pts = !sr_psmf_av_active() ? -1
        : ycbcr_picture_pts(mpegAddr, ycbcr_planes_hash(l.width, l.height));
    sr_psmf_av_note_video_delivery(span.first, span.total_bytes, pts, pts >= 0);
    sr_video_frame_note(span.first, span.total_bytes);
    return 0;
}

static int mpeg_stream_index(const Mpeg *ctx, uint32_t sid) {
    if (!ctx) return -1;
    for (int i = 0; i < 8; i++) if (ctx->streams[i].used && ctx->streams[i].sid == sid) return i;
    return -1;
}

/* LPCM ES and output sizes are public constants; PCM access-unit production remains unsupported. */
uint32_t mpeg_query_pcm_es_size(uint32_t mpegAddr, uint32_t esSizeAddr, uint32_t outSizeAddr) {
    if (!mpeg_find(mpegAddr)) return (uint32_t)-1;
    if (!esSizeAddr || !outSizeAddr || (esSizeAddr & 3u) || (outSizeAddr & 3u) ||
        !sr_guest_span_writable(esSizeAddr, 4u) || !sr_guest_span_writable(outSizeAddr, 4u))
        return mpeg_contract_error("sceMpegQueryPcmEsSize", "unaligned or truncated size pointer", SCE_MPEG_ERROR_INVALID_VALUE);
    MEM_W32(esSizeAddr, MPEG_PCM_ES_SIZE);
    MEM_W32(outSizeAddr, MPEG_PCM_OUTPUT_SIZE);
    return 0;
}

uint32_t mpeg_get_pcm_au(uint32_t mpegAddr, uint32_t sid, uint32_t auAddr, uint32_t attrAddr) {
    Mpeg *ctx = mpeg_find(mpegAddr);
    if (!ctx) return (uint32_t)-1;
    if (!auAddr || (auAddr & 3u) || !sr_guest_span_writable(auAddr, 24u) ||
        !attrAddr || (attrAddr & 3u) || !sr_guest_span_writable(attrAddr, 4u))
        return mpeg_contract_error("sceMpegGetPcmAu", "unaligned or truncated AU pointer", SCE_MPEG_ERROR_INVALID_VALUE);
    int index = mpeg_stream_index(ctx, sid);
    if (index < 0 || ctx->streams[index].type != MPEG_PCM_STREAM)
        return mpeg_contract_error("sceMpegGetPcmAu", "unknown or non-PCM stream", SCE_MPEG_ERROR_INVALID_VALUE);
    au_write_pts(auAddr, 0, -1);
    au_write_pts(auAddr, 8, -1);
    MEM_W32(auAddr + 16u, 0u);
    MEM_W32(auAddr + 20u, MPEG_PCM_ES_SIZE);
    MEM_W32(attrAddr, 0u);
    return mpeg_contract_error("sceMpegGetPcmAu", "PCM decode is not implemented", SCE_MPEG_ERROR_NO_DATA);
}

/* sceMpegQueryUserdataEsSize(mpeg, esSizeAddr, outSizeAddr): 0xA0000 for both sizes (PPSSPP
 * MPEG_DATA_ES_SIZE / MPEG_DATA_ES_OUTPUT_SIZE at c9e2afb6), not measured on a PSP. */
uint32_t mpeg_query_userdata_es_size(uint32_t mpegAddr, uint32_t esSizeAddr, uint32_t outSizeAddr) {
    if (!mpeg_find(mpegAddr)) return (uint32_t)-1;
    if (!esSizeAddr || !outSizeAddr || (esSizeAddr & 3u) || (outSizeAddr & 3u) ||
        !sr_guest_span_writable(esSizeAddr, 4u) || !sr_guest_span_writable(outSizeAddr, 4u))
        return mpeg_contract_error("sceMpegQueryUserdataEsSize", "unaligned or truncated size pointer", (uint32_t)-1);
    MEM_W32(esSizeAddr, MPEG_DATA_ES_SIZE);
    MEM_W32(outSizeAddr, MPEG_DATA_OUTPUT_SIZE);
    return 0;
}

/* sceMpegGetUserdataAu(mpeg, stream, au, result): the demuxer does not extract userdata, so every
 * call is NO_DATA and the au is left alone. The two result words are cleared as PPSSPP clears them
 * for Phantasy Star Portable 2 (c9e2afb6). A movie polls this every frame, so the gap is said once. */
uint32_t mpeg_get_userdata_au(uint32_t mpegAddr, uint32_t sid, uint32_t auAddr, uint32_t resultAddr) {
    static int reported;
    (void)sid; (void)auAddr;
    if (!mpeg_find(mpegAddr)) return (uint32_t)-1;
    if (sr_guest_span_writable(resultAddr, 8u)) {
        MEM_W32(resultAddr, 0u);
        MEM_W32(resultAddr + 4u, 0u);
    }
    if (reported) return SCE_MPEG_ERROR_NO_DATA;
    reported = 1;
    return mpeg_contract_error("sceMpegGetUserdataAu", "userdata demux is not implemented", SCE_MPEG_ERROR_NO_DATA);
}

/* An id this context registered and has since unregistered (one of its last 8). */
static int mpeg_stream_retired(const Mpeg *ctx, uint32_t sid) {
    if (!sid) return 0;
    for (int i = 0; i < 8; i++) if (ctx->retiredSids[i] == sid) return 1;
    return 0;
}

/* sceMpegChangeGetAuMode(mpeg, stream, mode): the mode applies to a registered stream.  A stream
 * this context registered and has since unregistered takes the call and nothing changes, as
 * PPSSPP's unregister keeps the id in that context's stream map: a guest PSMF player keeps its
 * stream ids across a movie change and resets them all, and it treats a refusal here as a failed
 * reset.  Any other id stays refused: one another context registered, one this context was given
 * with every stream slot full, one never issued.  The context remembers its last 8 unregistered
 * ids; an older one is refused.  Unmeasured on this project's PSP. */
uint32_t mpeg_change_get_au_mode(uint32_t mpegAddr, uint32_t sid, uint32_t mode) {
    Mpeg *ctx = mpeg_find(mpegAddr);
    if (!ctx) return (uint32_t)-1;
    if (mode != MPEG_AU_MODE_DECODE && mode != MPEG_AU_MODE_SKIP)
        return mpeg_contract_error("sceMpegChangeGetAuMode", "unsupported AU mode", SCE_MPEG_ERROR_INVALID_VALUE);
    int index = mpeg_stream_index(ctx, sid);
    if (index < 0) {
        if (mpeg_stream_retired(ctx, sid)) return 0;
        return mpeg_contract_error("sceMpegChangeGetAuMode", "unknown stream", SCE_MPEG_ERROR_INVALID_VALUE);
    }
    ctx->streams[index].auMode = (int)mode;
    return 0;
}

/* sceMpegAtracDecode(mpeg, au, buffer, init): decode the frame the last GetAtracAu held into the
 * 8192-byte block at buffer; init (nonzero on a stream's first call) resets the decoder. */
uint32_t mpeg_atrac_decode(uint32_t mpegAddr, uint32_t auAddr, uint32_t bufferAddr, uint32_t init) {
    (void)auAddr;
    Mpeg *ctx = mpeg_find(mpegAddr);
    if (!ctx) return (uint32_t)-1;
    if (!bufferAddr || (bufferAddr & 3u) ||
        !sr_guest_span_writable_any_view(bufferAddr, MPEG_ATRAC_ES_OUTPUT_SIZE))
        return mpeg_contract_error("sceMpegAtracDecode", "invalid output buffer", (uint32_t)-1);
    if (!ctx->audioHeld)
        return mpeg_contract_error("sceMpegAtracDecode", "no ATRAC access unit is held for decoding",
                                   SCE_MPEG_ERROR_NO_DATA);
    uint8_t *frame = ctx->audioHeld;
    uint32_t bytes = ctx->audioHeldBytes;
    ctx->audioHeld = NULL;
    ctx->audioHeldBytes = 0;
    uint32_t refused = mpeg_audio_decode_frame(ctx, frame, bytes, init);
    free(frame);
    if (refused) {
        ctx->audioRejected++;
        return refused;
    }
    int64_t pts = ctx->audioPts + ctx->firstTimestamp;
    sr_guest_copy_out(bufferAddr, ctx->audioPcm, MPEG_ATRAC_ES_OUTPUT_SIZE);
    sr_psmf_av_note_audio_delivery(bufferAddr, MPEG_ATRAC_ES_OUTPUT_SIZE, pts, 1);
    ctx->audioPts += audioTimestampStep;
    ctx->audioDecoded++;
    if (mpeg_log_on()) {
        static int n = 0;
        if (n++ < 16 || (n & 0xFF) == 0)
            fprintf(stderr, "MpegAtracDecode #%d pts=%lld audioPts=%lld decoded=%llu\n", n,
                    (long long)pts, (long long)ctx->audioPts, (unsigned long long)ctx->audioDecoded);
    }
    return 0;
}
/* sceMpegAvcDecodeStop(mpeg, frameWidth, buffer*, status*): hands over a picture the decoder still
 * owes for an access unit the game took, with status 1; with none owed the status is 0 and no
 * buffer is written (#5854).
 * Measured with no picture (PSP-MPEG-001) and with one (PSP-MPEG-YCBCR-001, boot 416,
 * yc-direct-stop), and with none after a flush (PSP-MPEG-REST-001, mr-direct-stop). The original
 * handover is JPCSP-derived (jpcsp/jpcsp 00ac4d6daedd89c0492093ae83fb0d3d819af414, src/jpcsp/HLE/modules/sceMpeg.java,
 * sceMpegAvcDecodeStop): the status is the number of pictures and the argument holds the address of
 * the buffer's address, as in sceMpegAvcDecode.  sceMpegAvcDecodeStopYCbCr was measured to do both.
 * One picture is handed over in a call: a second destination is not modeled.
 * As in sceMpegAvcDecodeStopYCbCr the decoder is drained only once the whole stream was fed.  A
 * context on the YCbCr path (ycbcrLag) keeps its held picture for its own calls, and one that
 * sceMpegAvcDecodeStopYCbCr or sceMpegAvcDecodeFlush dropped is owed to nobody, nor is the picture
 * of a unit that no decode call has had.
 * An unusable buffer or status address, then a handle no context has, is refused with -1 and
 * nothing is written (hrydgard/ppsspp caa91b54b53585811b0fd84405ea04aec72a952b,
 * Core/HLE/sceMpeg.cpp, sceMpegAvcDecodeStop; PPSSPP-derived, not PSP-measured).  With a picture
 * owed, a destination that cannot take the whole of it is refused with a status of 0 before the
 * decoder is asked: nothing is written and the decoder keeps the picture. */
uint32_t mpeg_avc_decode_stop(uint32_t mpegAddr, uint32_t frameWidth, uint32_t bufferAddr, uint32_t statusAddr) {
    if (!bufferAddr || !sr_guest_span_writable_any_view(bufferAddr, 1u) ||
        !statusAddr || !sr_guest_span_writable(statusAddr, 4u))
        return (uint32_t)-1;
    Mpeg *ctx = mpeg_find(mpegAddr);
    if (!ctx) return (uint32_t)-1;
    MEM_W32(statusAddr, 0);
#ifdef SR_MPEG_HOST_DECODER
    if (!ctx->h264Init || ctx->h264 < 0 || ctx->ycbcrLag ||
        ctx->h264Frames + ctx->ycbcrStale + ctx->h264Undecoded >= ctx->h264Units) return 0;
    uint32_t width, height;
    if (!video_geometry(ctx, frameWidth, &width, &height))
        return mpeg_contract_error("sceMpegAvcDecodeStop", "missing or unsupported stream geometry", SCE_MPEG_ERROR_INVALID_VALUE);
    const uint32_t buffer = !(bufferAddr & 3u) && sr_guest_span_readable(bufferAddr, 4u) ? MEM_R32(bufferAddr) : 0u;
    const uint32_t bytes = video_buffer_bytes(width, height, ctx->pixelMode);
    if (!buffer || (buffer & 3u) || !bytes || !sr_guest_span_writable_any_view(buffer, bytes))
        return mpeg_contract_error("sceMpegAvcDecodeStop", "invalid destination span", SCE_MPEG_ERROR_INVALID_VALUE);
    SrH264FrameTarget target;
    SrH264FrameInfo info;
    memset(&target, 0, sizeof(target));
    target.kind = SR_H264_TARGET_GUEST;
    target.guest_buffer = buffer;
    target.frame_width = (int)width;
    target.pixel_mode = ctx->pixelMode;
    if (mpeg_direct_picture(ctx, ctx->streamEnded, &target, &info) <= 0) {
        if (ctx->streamEnded) mpeg_units_write_off(ctx);   /* drained: no picture will come */
        return 0;
    }
    ctx->lastPicturePts = mpeg_unit_time_take(ctx, &info);
    ctx->directLag = 0;
    ctx->h264Frames++;
    ctx->picDelivered++;
    sr_movie_caption_picture(ctx->guestAddr);
    if (info.width > 0 && info.height > 0 &&
        info.delivered_format >= SR_H264_PIXEL_5650 && info.delivered_format <= SR_H264_PIXEL_8888)
        sr_movie_note_picture(ctx->guestAddr, buffer, width,
                              (uint32_t)(info.delivered_format - SR_H264_PIXEL_5650),
                              (uint32_t)info.width, (uint32_t)info.height);
    sr_psmf_av_note_video_delivery(buffer, bytes, ctx->lastPicturePts, ctx->lastPicturePts >= 0);
    sr_video_frame_note(buffer, bytes);
    MEM_W32(statusAddr, 1u);
#else
    (void)frameWidth;
#endif
    return 0;
}

/* sceMpegFlushAllStream(mpeg): clear the queued packets and start the audio and video demuxes
 * over; the registered streams, their ids and AU modes stay. Public behaviour reference: PSPSDK
 * pspmpeg.h and PPSSPP Core/HLE/sceMpeg.cpp. */
uint32_t mpeg_flush_all_stream(uint32_t mpegAddr) {
    Mpeg *ctx = mpeg_find(mpegAddr);
    if (!ctx) return (uint32_t)-1;
    ctx->feedShort = 0;   /* the game refills from a new position */
    ctx->feedEmptyPut = 0;
    ctx->feedWaits = 0;
    if (ctx->ringAddr && sr_guest_span_writable(ctx->ringAddr, RB_BYTES)) {
        rb_set(ctx->ringAddr, RB_packetsRead, 0);
        rb_set(ctx->ringAddr, RB_packetsWritePos, 0);
        rb_set(ctx->ringAddr, RB_packetsAvail, 0);
    }
    /* The game refills the ring from a new position, so the video starts over: RingbufferPut feeds
     * the H.264 demux at put time, so it still holds the packets of the old position, and the feed's
     * end and its packet accounting belong to the old position too.  PPSSPP reloads its media engine
     * at the first put after a flush (its packetsRead is 0 again).  The per-position counters of the
     * pictures report start over, after a line for the position that ends (SR_MPEGAV).  A picture a
     * reopen carried (ycbcr_carry_held) belongs to the old position: it is dropped and counted in
     * that line, so the first sceMpegAvcDecodeYCbCr after the flush is a first call after the decoder
     * starts. */
    ycbcr_carry_drop(ctx);
    mpeg_pictures_report(ctx, "flush");
    mpeg_audio_restart(ctx);   /* the audio demux too, after the line counted what it still held */
    ace_captions_rewind(ctx->guestAddr);
#if defined(SR_MPEG_HOST_DECODER) || defined(SR_MPEG_MEDIA_SELFTEST)
    if (ctx->h264Init && ctx->h264 >= 0 && sr_h264_reset(ctx->h264) < 0) ctx->h264DemuxFailed = 1;
#endif
    ctx->fedPackets = 0;
    ctx->streamEnded = 0;
    ctx->videoEnd = 0;
    ctx->videoDryAt = ctx->audioDryAt = 0;
    ctx->auPacketsDone = 0;
    ctx->lastAuPts = -1;
    ctx->directLag = ctx->h264Undecoded = ctx->unitPtsCount = 0;
    /* The clocks start over with the position, or a movie played again has its audio timed after its
     * video by all that was played before (#279).  PPSSPP-derived, not PSP-measured
     * (hrydgard/ppsspp caa91b54b53585811b0fd84405ea04aec72a952b, Core/HW/MediaEngine.cpp): the first
     * put after a flush calls MediaEngine::loadStream, which zeroes both clocks, and
     * MediaEngine::getNextAudioFrame then takes the audio time from the stream's own packets.  This
     * port does not use the audio packets' times (mpeg_get_atrac_au), so after a flush into another
     * part of the movie its audio clock starts from the first video time there instead
     * (mpeg_audio_follow_video, an UNMEASURED MODEL).  Audio units taken before a video unit with a
     * time has been fed still count from the movie's start.  With no video unit taken yet there is
     * no position to leave, and the audio starts as it does at first. */
    static int clocks_reported;
    if ((ctx->videoPts || ctx->audioPts) && !clocks_reported) {
        clocks_reported = 1;
        fprintf(stderr, "MPEG_FLUSH: sceMpegFlushAllStream in mid-movie starts the video and audio clocks "
                        "over (PPSSPP-derived, not PSP-measured); the audio starts from the new position's "
                        "first video time (this project's own model, not measured)\n");
    }
    ctx->audioFollowsVideo = ctx->videoStartPts != 0;
    ctx->videoPts = ctx->audioPts = 0;
    ctx->h264Units = ctx->h264Frames = ctx->h264Pictureless = ctx->h264Again = ctx->unitsNoPicture = 0;
    ctx->ycbcrWant = ctx->ycbcrStale = 0;
    ctx->ycbcrAuHead = ctx->ycbcrAuCount = 0u;
    ctx->picDelivered = ctx->picSuperseded = ctx->picStale = ctx->picRejected = 0;
    ctx->audioAusOut = ctx->audioDecoded = ctx->audioRejected = ctx->audioSkipped = ctx->audioFlushed = 0;
    return 0;
}

/* sceMpegFlushStream(mpeg, stream): checks its arguments and changes nothing, as PPSSPP does
 * (hrydgard/ppsspp caa91b54, Core/HLE/sceMpeg.cpp, sceMpegFlushStream, NID 0x500f0429: the flush
 * itself is commented out there; it returns -1 for an invalid address in its second argument or an
 * unknown context, and 0 otherwise).  What a PSP discards here is not measured.  The ring
 * counters, the queued frames and the stream state stay as they are; sceMpegFlushAllStream
 * clears them.  PPSSPP's address test on the stream argument is not copied: this port hands out
 * small stream ids from sceMpegRegistStream, which are not guest addresses, so the stream is
 * checked against the ids this context issued.  A stream this context registered and has since
 * unregistered takes the call, as in sceMpegChangeGetAuMode; any other id is refused. */
uint32_t mpeg_flush_stream(uint32_t mpegAddr, uint32_t sid) {
    Mpeg *ctx = mpeg_find(mpegAddr);
    if (!ctx) return (uint32_t)-1;
    if (mpeg_stream_index(ctx, sid) < 0 && !mpeg_stream_retired(ctx, sid))
        return mpeg_contract_error("sceMpegFlushStream", "unknown stream", SCE_MPEG_ERROR_INVALID_VALUE);
    return 0;
}

/* sceMpegAvcDecodeFlush(mpeg): the video decoder drops the pictures it holds (ycbcr_drop_held) and
 * starts over, and the video timestamp goes back to the stream's start.  MEASURED for a movie that
 * sceMpegAvcDecode decodes (PSP-HLE-323, boot 538): with picture 3 owed, the decode of unit 4 gave
 * none and left the buffer alone, and the next one gave picture 4.  A unit that the game took and
 * has not decoded yet is not in the decoder, so its picture still comes (not measured).  The ring
 * is left alone.  A guest PSMF player calls this from its start and restart path, not once a frame.
 * Public behaviour reference: PSPSDK pspmpeg.h and PPSSPP Core/HLE/sceMpeg.cpp. */
uint32_t mpeg_avc_decode_flush(uint32_t mpegAddr) {
    Mpeg *ctx = mpeg_find(mpegAddr);
    if (!ctx) return (uint32_t)-1;
    ctx->videoPts = 0;   /* an offset from firstTimestamp, as analyze() sets it */
    ace_captions_rewind(ctx->guestAddr);
    ctx->videoEnd = 0;
    ycbcr_drop_held(ctx);
    /* ycbcrWant does not count the units sceMpegAvcDecode took: their pictures are dropped here. */
    const int owed = ctx->h264Units - ctx->h264Undecoded - ctx->h264Frames;
    if (ctx->ycbcrStale < owed) ctx->ycbcrStale = owed;
    ctx->directLag = 0;
    return 0;
}
