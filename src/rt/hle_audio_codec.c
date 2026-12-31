// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors
// Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
// Modified by Nakagawa Recomp contributors, 2026-08-11.
// See NOTICE.md for upstream lineage and modification provenance.
// Derived from PPSSPP (https://github.com/hrydgard/ppsspp), GPL-2.0-or-later
// Copyright (c) 2012- PPSSPP Project and contributors
// Modified by Nakagawa Recomp contributors, 2026-11-23: ATRAC3+ DecodeData refill errors (#2875).

/* Audio decoders: sceAtrac, sceAudiocodec and sceMp3. Extracted from hle.c on 2026-10-31 (#307). */

#include "hle_internal.h"
#include "state_direct.h" /* direct save states: the ATRAC tracks and their decoders (#2146) */

/* sceAtrac3plus: control-flow model with the real streaming contract. The game feeds a track in
 * chunks: SetData installs the first chunk (buffer + size), then the audio thread polls
 * sceAtracGetStreamDataInfo for the ring write pointer/free bytes, reads the next file chunk into
 * it, and calls sceAtracAddStreamData. DecodeData consumes one codec-specific frame (2048 samples
 * for ATRAC3+, 1024 for plain AT3; bytesPerFrame bytes) per call and only advances while data is
 * available. GetRemainFrame and
 * GetStreamDataInfo report the honest ring state so the feed loop can advance. The earlier model
 * prevented the guest from streaming most of the track: it claimed ALLDATA_IS_ON_MEMORY with zero
 * writable bytes, so the guest starved at ~8% of the track. The streaming contract is now modeled
 * sufficiently for the guest to feed the complete ATRAC stream (the title BGM feeds end-to-end and
 * reaches DecodeData repeatedly). ATRAC3+ and plain AT3 (0x1001) use separate FFmpeg n4.4 decoder
 * paths through src/rt/atrac3p_bridge.h. Ported semantics from PPSSPP
 * Core/HLE/sceAtrac.cpp + AtracCtx.cpp (stream bookkeeping), minus the media engine. */
#define ATRAC_SAMPLES_PER_FRAME 2048
#define ATRAC3_SAMPLES_PER_FRAME 1024
#define ATRAC_CODEC_AT3PLUS 0x1000u
#define ATRAC_CODEC_AT3 0x1001u
/* Maintainer report, boot 462: ATRAC3 frame without sound units. The old #1096 stream returned
 * this at offset 500. A bad first frame there is inferred, not confirmed. */
#define ATRAC_ERROR_API_FAIL 0x80630002u
#define ATRAC_ERROR_NO_ATRACID 0x80630003u
#define ATRAC_ERROR_INVALID_CODECTYPE 0x80630004u
#define ATRAC_ERROR_BAD_ATRACID 0x80630005u
#define ATRAC_ERROR_UNKNOWN_FORMAT 0x80630006u
#define ATRAC_ERROR_WRONG_CODECTYPE 0x80630007u
#define ATRAC_ERROR_ALLDATA_LOADED 0x80630009u
#define ATRAC_ERROR_NO_DATA 0x80630010u
#define ATRAC_ERROR_SIZE_TOO_SMALL 0x80630011u
#define ATRAC_ERROR_SECOND_BUFFER_NEEDED 0x80630012u
#define ATRAC_ERROR_ADD_DATA_IS_TOO_BIG 0x80630018u
/* Measured on a PSP-3000 (#1096): sceAtracDecodeData of a streamed AT3 track
 * after its last buffered frame, with file data still to stream. */
#define ATRAC_ERROR_BUFFER_IS_EMPTY 0x80630023u
#define ATRAC_ERROR_DECODE_DATA_AFTER_END 0x80630024u
#define ATRAC_PSP_ALLDATA_IS_ON_MEMORY 0xFFFFFFFFu
#define ATRAC_PSP_NONLOOP_STREAM_IS_ON_MEMORY 0xFFFFFFFEu
#define ATRAC_PSP_LOOP_STREAM_IS_ON_MEMORY 0xFFFFFFFDu
#define ATRAC_STATE_ALL_DATA_LOADED 2
#define ATRAC_STATE_HALFWAY_BUFFER 3
#define ATRAC_STATE_STREAMED_NO_LOOP 4
#define ATRAC_STATE_STREAMED_LOOP_END 5
#define ATRAC_STATE_STREAMED_LOOP_TRAILER 6
#define ATRAC_RIFF_SCAN_MAX 0x00100000u
Atrac s_atrac[8];
static int atrac_streamed_state(const Atrac *a);
static uint32_t atrac_stream_buffer_end(const Atrac *a);
static uint32_t atrac_remaining_frames(const Atrac *a);
static int atrac_reset_decoder(Atrac *a);
static int atrac_samples_per_frame(const Atrac *a) {
    return a->codecType == ATRAC_CODEC_AT3 ? ATRAC3_SAMPLES_PER_FRAME
                                           : ATRAC_SAMPLES_PER_FRAME;
}

/* Where a track's sound starts (#5685, #5634, #5686).  A file begins with samples that only warm up
 * the decoder: the fact chunk's sample offset (0 counts as one frame) and the decoder's own delay,
 * 69 samples for ATRAC3 and 368 for ATRAC3+.  The PSP library numbers samples in the decoded file
 * ("file samples") from that first real sample, and every row below follows from it.
 *
 * PSP-recorded: hrydgard/pspautotests 49ed32cd5890d3817d18d253fa7ea95b7faa8279,
 * tests/audio/atrac/<name>.expected (a behaviour reference; no code is taken from it).
 *   headerfields  the first call returns 1680 samples for ATRAC3+ offset 0x800 or 0, 656 for 0x400,
 *                 and 955 for ATRAC3 offset 0x400 or 0.
 *   decode, stream  frame 0 is decoded and dropped also in a whole track, and the last call returns
 *                 what is left (61 samples of 247501) with the end flag.
 *   resetting, resetpos  a seek's refill starts one frame before the one that holds
 *                 sample + offset, reaches the frame that holds the sample, and playback then starts
 *                 at the sample itself (12288 for a seek to 12288).
 *   sas           plain ATRAC3 loaded whole, offset 1024: before the first decode the library is at
 *                 sample 1093 (0x445) and its file position is already past frame 0, so the first call
 *                 returns file frame 1 from its sample 69 on.
 *   stream        a loop does the same: the refill starts at frame 10 for a loop start in frame 11,
 *                 frame 10 is decoded and dropped, and the next call returns the 1424 samples of
 *                 frame 11 from the loop start on.  An smpl loop point counts from the fact offset.
 * The seek and loop rows above are ATRAC3+ with offset 0x800.
 *
 * #3703 (PSP-AT3-003, 2026-12-23, whole plain ATRAC3 tracks with sound) measured which frames are
 * heard at delays 0 .. 3072 and calls the first one at 955 "frame 0".  It matched the frames of one
 * delay with those of another, so its numbers are relative: with the sas row above, its frame 0 is
 * file frame 1, and its table (one frame more from 1979, two from 3003) is the rule here.
 *
 * PSP-3000 capture, boot 458: the offset is fact word 3 when present, else word 2.
 * Missing or zero means 1024. A decodable frame 0 plays at offsets 1 .. 954 (455 samples
 * at 500). ATRAC3+ was skipped on boot 458. With no sound units, frame 0 fails at
 * decode there, or during SetData priming at 955 and 1024 (maintainer report, boot 462). */
#define ATRAC3PLUS_DECODER_DELAY 368u
static uint32_t atrac_decoder_delay(const Atrac *a) {
    return a->codecType == ATRAC_CODEC_AT3 ? 69u : ATRAC3PLUS_DECODER_DELAY;
}
/* The file sample of playback position `pos` (posSample's scale). */
static uint32_t atrac_file_sample(const Atrac *a, int pos) {
    if (a->leadSamples) pos += a->leadSamples - a->at3SkipApplied;
    return pos > 0 ? (uint32_t)pos : 0u;
}
/* Whether the calls return exactly the track's samples, the last one what is left: every track whose
 * start is known.  posSample then counts the samples returned, not the decoder's (#3776). */
static int atrac_counts_output(const Atrac *a) { return a->leadSamples != 0; }
/* The first frame to decode for output from track sample `sample`: the frames from it up to the one
 * that holds the sample only warm up the decoder. */
static uint32_t atrac_warm_frame(const Atrac *a, int sample) {
    const int64_t at = (int64_t)sample + a->leadSamples - atrac_decoder_delay(a);
    const int64_t frame = at / atrac_samples_per_frame(a) - 1;
    return frame > 0 ? (uint32_t)frame : 0u;
}
static uint32_t atrac_frame_offset(const Atrac *a, uint32_t frame) {
    const uint64_t off = (uint64_t)a->dataByteOffset + (uint64_t)frame * a->bytesPerFrame;
    return off > 0xffffffffu ? 0xffffffffu : (uint32_t)off;
}
/* The file offset after the frame that holds the loop end: where the second buffer starts (second/
 * getinfo: loop ends 200335 and 200336 give 0x9094 and 0x920c). */
static uint32_t atrac_loop_end_offset(const Atrac *a) {
    const uint32_t lead = a->leadSamples ? (uint32_t)a->leadSamples : atrac_decoder_delay(a);
    const uint32_t at = (a->loopEndSample > 0 ? (uint32_t)a->loopEndSample : 0u) + lead;
    return atrac_frame_offset(a, at / (uint32_t)atrac_samples_per_frame(a) + 1u);
}
/* The sample a loop goes back to.  A loop start before the first or past the last sample names none
 * to play: the track's start then. */
static int atrac_loop_start(const Atrac *a) {
    return a->loopStartSample > 0 && a->loopStartSample < a->endSample ? a->loopStartSample : 0;
}
/* Whether the last pass of a track that goes on after its loop end is in the ring or on its way once
 * `wraps` loop refills are queued: no loop comes after it. */
static int atrac_last_pass(const Atrac *a, int wraps) {
    return a->leadSamples && a->bufferState == ATRAC_STATE_STREAMED_LOOP_TRAILER && a->streamLoops >= 0 &&
           a->streamLoops <= wraps;
}
/* Where the ring's file data ends once `wraps` loop refills are queued.  While a loop is still to
 * come, a track that goes on after its loop end is fed only up to that end (stream.expected).  A pass
 * that is past the loop end already (a count set late, a seek, a loop start after the loop end) plays
 * the frame of its next sample before it loops, so it is fed that frame too. */
static uint32_t atrac_feed_end(const Atrac *a, int wraps) {
    if (!a->leadSamples || a->bufferState != ATRAC_STATE_STREAMED_LOOP_TRAILER ||
        atrac_last_pass(a, wraps))
        return a->fileSize;
    const uint32_t loopEnd = atrac_loop_end_offset(a);
    const int next = (wraps ? atrac_loop_start(a) : a->posSample - a->at3SkipApplied) + a->leadSamples;
    const uint32_t played = atrac_frame_offset(a, (uint32_t)(next / atrac_samples_per_frame(a)) + 1u);
    const uint32_t end = played > loopEnd ? played : loopEnd;
    return end < a->fileSize ? end : a->fileSize;
}
/* Where a loop refill starts in the file: the first frame to decode for the loop start. */
static uint32_t atrac_loop_refill_offset(const Atrac *a) {
    return atrac_frame_offset(a, atrac_warm_frame(a, atrac_loop_start(a)));
}
/* The bytes of the ring's last `count` loop refills: the last may be part of the way in, those before
 * it are whole. */
static uint32_t atrac_refill_bytes(const Atrac *a, int count) {
    if (count <= 0) return 0u;
    const uint32_t from = atrac_loop_refill_offset(a);
    return a->size - from + (uint32_t)(count - 1) * (atrac_feed_end(a, -1) - from);
}

void atrac_stream_window_free(Atrac *a) {
    free(a->streamWindow);
    a->streamWindow = NULL;
    a->streamWindowSize = 0;
    a->streamWindowRead = 0;
    a->streamWindowWrite = 0;
    a->streamWindowQueued = 0;
}
static int atrac_stream_window_init(Atrac *a) {
    atrac_stream_window_free(a);
    if (!atrac_streamed_state(a) || a->bufferMaxSize == 0u)
        return 1;
    a->streamWindow = (uint8_t *)calloc(1u, a->bufferMaxSize);
    if (!a->streamWindow) return 0;
    a->streamWindowSize = a->bufferMaxSize;
    a->streamWindowRead = 0;
    a->streamWindowWrite = 0;
    a->streamWindowQueued = 0;
    for (uint32_t i = 0; i < a->bufferValidBytes; i++) {
        uint32_t phys = a->bufferMaxSize ?
            (a->bufferPos + i) % a->bufferMaxSize : 0u;
        a->streamWindow[a->streamWindowWrite] =
            (uint8_t)MEM_R8(a->buf + phys);
        a->streamWindowWrite++;
        if (a->streamWindowWrite == a->streamWindowSize)
            a->streamWindowWrite = 0;
        a->streamWindowQueued++;
    }
    return 1;
}
static int atrac_stream_window_append(Atrac *a, uint32_t physical,
                                      uint32_t bytes) {
    if (!bytes) return 1;
    if (!a->streamWindow || !a->streamWindowSize ||
        bytes > a->streamWindowSize - a->streamWindowQueued)
        return 0;
    for (uint32_t i = 0; i < bytes; i++) {
        uint32_t phys = a->bufferMaxSize ?
            (physical + i) % a->bufferMaxSize : physical + i;
        a->streamWindow[a->streamWindowWrite] =
            (uint8_t)MEM_R8(a->buf + phys);
        a->streamWindowWrite++;
        if (a->streamWindowWrite == a->streamWindowSize)
            a->streamWindowWrite = 0;
    }
    a->streamWindowQueued += bytes;
    return 1;
}
static int atrac_stream_window_peek(const Atrac *a, uint8_t *out,
                                    uint32_t bytes) {
    if (!bytes || !a->streamWindow ||
        bytes > a->streamWindowQueued)
        return 0;
    for (uint32_t i = 0; i < bytes; i++) {
        uint32_t p = a->streamWindowRead + i;
        if (p >= a->streamWindowSize) p -= a->streamWindowSize;
        out[i] = a->streamWindow[p];
    }
    return 1;
}
static void atrac_stream_window_consume(Atrac *a, uint32_t bytes) {
    if (!bytes || !a->streamWindow) return;
    if (bytes > a->streamWindowQueued) bytes = a->streamWindowQueued;
    a->streamWindowRead += bytes;
    a->streamWindowRead %= a->streamWindowSize;
    a->streamWindowQueued -= bytes;
}
#define ATRAC_ERROR_BAD_CODEC_PARAMS 0x80630008u
/* ATRAC3, maintainer report, boot 462 (#6158): sceAtracSetData, SetDataAndGetID,
 * SetHalfwayBuffer and SetHalfwayBufferAndGetID refuse a first piece below 44 bytes
 * with 0x80630011. INFERRED for ATRAC3+ and the MOut calls. */
#define ATRAC_FIRST_PIECE_MIN 44u
/* Whether a track's first piece, of 44 bytes or more, ends before the header of its data chunk, though the
 * file goes on: the Set calls refuse it with 0x80630011 (#5930).  INFERRED: setdata.expected has that code
 * for no bytes at all, and #6158 names it for fewer than 44 (ATRAC_FIRST_PIECE_MIN). */
static int atrac_piece_too_short(uint32_t buf, uint32_t size) {
    if (size < ATRAC_FIRST_PIECE_MIN || !sr_guest_span_readable(buf, size) || MEM_R32(buf) != 0x46464952u /* 'RIFF' */ ||
        MEM_R32(buf + 8u) != 0x45564157u /* 'WAVE' */)
        return 0;
    const uint64_t file_end = 8u + (uint64_t)MEM_R32(buf + 4u);
    uint64_t off = 12u;
    while (off + 8u <= size && off < ATRAC_RIFF_SCAN_MAX) {
        const uint32_t sz = MEM_R32(buf + (uint32_t)off + 4u);
        if (MEM_R32(buf + (uint32_t)off) == 0x61746164u /* 'data' */) return 0;
        off += 8u + (uint64_t)sz + (sz & 1u);
    }
    /* The next header is still to come, unless a broken chunk runs past the file. */
    return off + 8u > size && off + 8u <= file_end;
}
static unsigned s_at3plus_fact_noted;
static int atrac_parse_track(Atrac *a, uint32_t buf, uint32_t size, uint32_t capacity, uint32_t *refusal) {
    /* Scan the RIFF for "fmt " (frame size / blockAlign), "fact" (total samples),
     * "data" (frame payload offset) and "smpl" (loop points). The input is
     * guest-controlled: validate the complete supplied span first, then do all
     * chunk arithmetic in checked offsets so a hostile size cannot wrap the
     * cursor or make a malformed buffer look valid. Everything is parsed into
     * locals and committed only on success so a rejected buffer leaves the
     * previously configured context untouched. */
    if (size < 44u || !sr_guest_span_readable(buf, size)) return 0;
    if (MEM_R32(buf) != 0x46464952u /* 'RIFF' */ ||
        MEM_R32(buf + 8u) != 0x45564157u /* 'WAVE' */) return 0;

    const int at3 = a->codecType == ATRAC_CODEC_AT3;
    uint32_t riff_end = 0;
    if (!at3 && !sr_size_add_ok(8u, MEM_R32(buf + 4u), &riff_end)) return 0;
    uint32_t scan_end = size;
    if (scan_end > ATRAC_RIFF_SCAN_MAX) scan_end = ATRAC_RIFF_SCAN_MAX;

    uint32_t fileSize = riff_end;
    uint32_t dataByteOffset = 0, dataChunkSize = 0;
    uint32_t bytesPerFrame = 0;
    uint32_t avgBytesPerSec = 0;
    int channels = 0;
    uint16_t formatTag = 0;
    uint8_t at3Extradata[14] = {0};
    int hasFmt = 0, fact8 = 0;
    uint32_t factOffset = 0, factBytes = 0;
    int factOffsetKnown = at3;
    int endSample = 0;
    int loopStartSample = -1, loopEndSample = -1;
    for (uint32_t off = 12u; off <= scan_end - 8u;) {
        uint32_t p;
        uint32_t next;
        uint32_t chunk_bytes;
        if (!sr_size_add_ok(buf, off, &p)) return 0;
        uint32_t id = MEM_R32(p), sz = MEM_R32(p + 4u);
        /* Bytes of this chunk's payload actually inside the validated span
         * (off+8 <= scan_end <= size by the loop condition). Chunks whose
         * payload we read must fit fully, or the buffer is rejected; a chunk
         * header may still be followed by data beyond the fed prefix, which
         * the 'data' handling below tolerates. */
        uint32_t avail = scan_end - (off + 8u);
        if (id == 0x74636166u /* 'fact' */) {
            if (sz < 4u || sz > avail) return 0;
            if (at3 && sz != 4u && sz != 8u && sz < 12u) return 0;
            uint32_t samples = MEM_R32(p + 8u);
            if (samples == 0u || samples > 0x7fffffffu) return 0;
            endSample = (int)samples;
            factBytes = sz;
            fact8 = sz == 8u;
            factOffsetKnown = at3 || fact8 || (sz == 12u && MEM_R32(p + 12u) == MEM_R32(p + 16u));
            factOffset = sz >= 12u ? MEM_R32(p + 16u) : fact8 ? MEM_R32(p + 12u) : 0u;
        } else if (id == 0x20746d66u /* 'fmt ' */) {
            if (sz < 16u || sz > avail) return 0;
            if (hasFmt && a->codecType == ATRAC_CODEC_AT3) return 0;
            hasFmt = 1;
            formatTag = MEM_R16(p + 8u);
            uint32_t ch = MEM_R16(p + 10u);      /* channels */
            uint32_t align = MEM_R16(p + 20u);   /* blockAlign = bytes per frame */
            uint32_t rate = MEM_R32(p + 16u);    /* nAvgBytesPerSec = declared byte rate */
            /* Mono or stereo only: sceAtracDecodeData fills a buffer sized for at most
             * two channels, and the public PPSSPP reference (GPL-2.0-or-later,
             * Core/Util/AtracTrack.cpp at 06893a55, AnalyzeTrack) refuses any other
             * count as UNKNOWN_FORMAT. UNMEASURED on a PSP (#969). */
            if (ch < 1u || ch > 2u) return 0;
            if (align < 1u || align > 0x10000u) return 0;
            if (a->codecType == ATRAC_CODEC_AT3) {
                if (sz < 18u || MEM_R16(p + 24u) != sizeof(at3Extradata) ||
                    sz < 18u + sizeof(at3Extradata))
                    return 0;
                for (uint32_t i = 0; i < sizeof(at3Extradata); i++)
                    at3Extradata[i] = (uint8_t)MEM_R8(p + 26u + i);
                if (!atrac3_config_valid(formatTag, (int)ch, (int)align,
                                         at3Extradata, (int)sizeof(at3Extradata)))
                    return 0;
            }
            channels = (int)ch;
            bytesPerFrame = align;
            avgBytesPerSec = rate;
        } else if (id == 0x61746164u /* 'data' */) {
            if (!sr_size_add_ok(off, 8u, &dataByteOffset)) return 0;
            dataChunkSize = sz;
            break;   /* Nothing after the audio can redefine the track. */
        } else if (id == 0x6c706d73u /* 'smpl' */) {
            /* payload: manufacturer, product, samplePeriod, MIDIUnityNote,
             * MIDIPitchFraction, SMPTEFormat, SMPTEOffset, numSampleLoops(28),
             * samplerData(32), then 24-byte loop records at 36+. */
            if (sz > avail) return 0;
            if (sz >= 36u + 24u) {
                uint32_t numLoops = MEM_R32(p + 36u);
                if (numLoops >= 1u) {
                    uint32_t start = MEM_R32(p + 52u), end = MEM_R32(p + 56u);
                    if (start < 0x80000000u && end <= 0x7fffffffu &&
                        (start != 0u || end != 0u)) {
                        loopStartSample = (int)start;
                        loopEndSample = (int)end;
                    }
                }
            }
        }
        if (!sr_size_add_ok(sz, sz & 1u, &chunk_bytes) ||
            !sr_size_add_ok(off, 8u, &next) ||
            !sr_size_add_ok(next, chunk_bytes, &next))
            return 0;
        /* A chunk payload may legitimately extend past the currently fed
         * prefix of a streamed track (the 'data' chunk covers the whole audio).
         * Only the next chunk header must be inside the fed bytes; stop the
         * scan when the payload runs past them. */
        if (next > scan_end) break;
        off = next;
    }
    /* Boot 482 refused the probe's ATRAC3+ frames before it could measure
     * these offsets. Keep the existing answers and name the gap (#6158). */
    if (dataByteOffset && !factOffsetKnown) {
        const unsigned kind = !factBytes ? 1u : factBytes == 4u ? 2u : factBytes == 12u ? 4u : 8u;
        if (!(s_at3plus_fact_noted & kind)) {
            s_at3plus_fact_noted |= kind;
            fprintf(stderr, "ATRAC3PLUS_FACT_UNMEASURED: unknown start offset (%u fact bytes)\n", factBytes);
        }
    }
    if ((at3 && !hasFmt) || (!at3 && !endSample)) return 0;
    if (dataByteOffset == 0u) return 0;   /* a whole file with nothing to play (atrac_piece_too_short) */
    /* For ATRAC3 (at3-starts) and an 8-byte ATRAC3+ fact chunk, the Set calls take the track
     * exactly when fact samples + sample offset + decoder delay (69 for ATRAC3, 368 for ATRAC3+) are
     * at most data frames x samples per frame, and an offset of 0 counts as one whole frame.  One
     * sample over is refused with 0x80630008 and leaves no data (the DecodeData that follows returns
     * 0x80630010).
     *
     * PSP-recorded: hrydgard/pspautotests 49ed32cd5890d3817d18d253fa7ea95b7faa8279,
     * tests/audio/atrac/headerfields.expected (a behaviour reference; no code is taken from it):
     * the exact fit and one sample more, through sceAtracSetDataAndGetID and
     * sceAtracSetHalfwayBufferAndGetID, for ATRAC3 offsets 0, 1, 0x200, 0x400, 0x500 and 0x1000 and
     * ATRAC3+ offsets 0, 1, 0x400, 0x800, 0x900 and 0x1000.  MEASURED too for ATRAC3 through
     * sceAtracSetData on a PSP-3000 at offsets 1387 .. 3072 (6.61, XMB context; #3703, PSP-AT3-002,
     * https://github.com/Jstar269/Nakagawa-Recomp/issues/3703#issuecomment-7420436404), and the
     * tracks of #1096 agree.  The #3703 tracks with offset 0 that were refused fit this rule if they
     * had less than one frame to spare; their sample counts were not written down.
     *
     * The data chunk's own size counts, not what the RIFF or the buffer holds: headerfields and
     * c0mono.expected accept an ATRAC3 track that claims more data than its file has, and one whose
     * RIFF size says 1.
     *
     * A partial last frame counts as a frame, INFERRED: a 52964-byte track (173.97 frames of 304
     * bytes) was accepted at 1797 (#1096), where rounding down would refuse it. The MOut calls
     * share this check, UNMEASURED. */
    int leadSamples = 0;
    if (factOffsetKnown && bytesPerFrame != 0u) {
        const uint32_t spf = (uint32_t)atrac_samples_per_frame(a);
        const uint32_t offset = factOffset ? factOffset : spf;
        const uint64_t lead = (uint64_t)offset + atrac_decoder_delay(a);
        const uint64_t frames = (uint64_t)(dataChunkSize / bytesPerFrame) +
                                (dataChunkSize % bytesPerFrame != 0u);
        const uint64_t capacitySamples = frames * spf;
        if (!endSample) {   /* No fact chunk: play to the end of the data. */
            if (capacitySamples <= lead || capacitySamples - lead > 0x7fffffffu) return 0;
            endSample = (int)(capacitySamples - lead);
        }
        const uint64_t span = lead + (uint32_t)endSample;
        if ((at3 || fact8) && span > capacitySamples) {
            if (refusal) *refusal = ATRAC_ERROR_BAD_CODEC_PARAMS;
            return 0;
        }
        /* Leave room for one frame in the signed decoder position. */
        if (span <= capacitySamples && span + spf <= 0x7fffffffu) {
            leadSamples = (int)lead;
            if (loopEndSample >= 0) {   /* smpl points count from the fact offset */
                loopStartSample -= (int)offset;
                loopEndSample -= (int)offset;
            }
        } else if (at3) return 0;
    }
    /* Maintainer report, boot 462: the data chunk determines the playable extent.
     * Keep the previous recovery rule for ATRAC3+, which was not measured. */
    const uint64_t dataEnd = (uint64_t)dataByteOffset + dataChunkSize;
    if (at3) {
        if (dataEnd > UINT32_MAX) return 0;
        fileSize = (uint32_t)dataEnd;
    } else {
        if (dataByteOffset > riff_end && dataEnd > size) return 0;
        if (size > fileSize && dataEnd > fileSize) fileSize = dataEnd < size ? (uint32_t)dataEnd : size;
    }
    /* A buffer that holds neither the whole file nor three of its frames is refused with 0x80630011.  MEASURED
     * for ATRAC3 through sceAtracSetData (PSP-AT3-004, 304-byte frames): the header and 0, 303, 304 or 608 bytes
     * of an 8-frame track are refused, 912 are taken.  For the other Set calls the buffer's size counts, not what
     * is in it yet, INFERRED.  Not measured for ATRAC3+, so not refused there. */
    if (at3 && bytesPerFrame != 0u && capacity < fileSize &&
        (uint64_t)capacity < (uint64_t)dataByteOffset + 3u * (uint64_t)bytesPerFrame) {
        if (refusal) *refusal = ATRAC_ERROR_SIZE_TOO_SMALL;
        return 0;
    }
    a->fileSize = fileSize;
    a->dataByteOffset = dataByteOffset;
    a->bytesPerFrame = bytesPerFrame;
    a->avgBytesPerSec = avgBytesPerSec;
    a->channels = channels;
    a->formatTag = formatTag;
    memcpy(a->at3Extradata, at3Extradata, sizeof(a->at3Extradata));
    a->at3FactDelay = at3 ? factOffset : 0u;
    a->leadSamples = leadSamples;
    a->endSample = endSample;
    a->loopStartSample = loopStartSample;
    a->loopEndSample = loopEndSample;
    a->dataOverrun = dataEnd > fileSize;
    a->riffTooSmall = !at3 && dataEnd > riff_end;
    return 1;
}
static int atrac_streamed_state(const Atrac *a) {
    return a->bufferState == ATRAC_STATE_STREAMED_NO_LOOP ||
           a->bufferState == ATRAC_STATE_STREAMED_LOOP_END ||
           a->bufferState == ATRAC_STATE_STREAMED_LOOP_TRAILER;
}
static void atrac_update_buffer_state(Atrac *a) {
    if (a->bufferMaxSize >= a->fileSize) {
        a->bufferState = a->size < a->fileSize ? ATRAC_STATE_HALFWAY_BUFFER
                                               : ATRAC_STATE_ALL_DATA_LOADED;
    } else if (a->loopEndSample <= 0) {
        a->bufferState = ATRAC_STATE_STREAMED_NO_LOOP;
    } else if ((uint32_t)a->loopEndSample + (a->leadSamples ? 1u : 0u) >= (uint32_t)a->endSample) {
        a->bufferState = ATRAC_STATE_STREAMED_LOOP_END;
    } else {
        a->bufferState = ATRAC_STATE_STREAMED_LOOP_TRAILER;
    }
}
static uint32_t atrac_stream_buffer_end(const Atrac *a) {
    /* Ring end: frame-aligned capacity after the optional RIFF header. */
    if (a->bufferMaxSize <= a->bufferHeaderSize || a->bytesPerFrame == 0u)
        return a->bufferMaxSize;
    uint32_t frames = (a->bufferMaxSize - a->bufferHeaderSize) /
                      a->bytesPerFrame;
    return frames * a->bytesPerFrame + a->bufferHeaderSize;
}
static uint32_t atrac_stream_buffer_base(const Atrac *a) {
    return a->bufferHeaderSize;
}
static uint32_t atrac_file_offset_by_sample(const Atrac *a, int sample) {
    if (a->leadSamples) sample = (int)atrac_file_sample(a, sample);
    if (sample < 0) sample = 0;
    /* Frame*bytesPerFrame can exceed 32 bits for hostile RIFF metadata
     * (huge 'fact' sample count combined with a large blockAlign); clamp
     * so callers see an offset beyond any real file instead of a wrap. */
    uint64_t frame = (uint32_t)sample / (uint32_t)atrac_samples_per_frame(a);
    uint64_t byteOff = (uint64_t)a->dataByteOffset + frame * a->bytesPerFrame;
    return byteOff > 0xffffffffu ? 0xffffffffu : (uint32_t)byteOff;
}
static void atrac_calculate_stream_info(const Atrac *a, uint32_t *outOffset,
                                        uint32_t *outWritable, uint32_t *outReadOffset) {
    uint32_t readOffset = a->size;   /* file offset of the end of fed data */
    uint32_t offset = 0, writable = 0;
    if (a->bufferState == ATRAC_STATE_ALL_DATA_LOADED) {
        readOffset = 0; offset = 0; writable = 0;
    } else if (a->bufferState == ATRAC_STATE_HALFWAY_BUFFER) {
        offset = readOffset;
        writable = a->fileSize - readOffset;
    } else {
        uint32_t bufferEnd = atrac_stream_buffer_end(a);
        uint32_t validExtended = a->bufferPos + a->bufferValidBytes;
        if (validExtended < bufferEnd) {
            offset = validExtended;
            writable = bufferEnd - validExtended;
        } else {
            /* After the first lap the header prefix is gone and the physical
             * ring starts at zero, exactly as on the PSP/PPSSPP model. */
            uint32_t startUsed = validExtended - bufferEnd;
            offset = startUsed;
            writable = a->bufferPos > startUsed ? a->bufferPos - startUsed : 0;
        }
        int wraps = a->streamWraps;
        if (readOffset >= atrac_feed_end(a, wraps)) {
            if (a->bufferState == ATRAC_STATE_STREAMED_NO_LOOP || atrac_last_pass(a, wraps)) {
                /* Complete: nothing more to read (UNMEASURED once the last loop is queued). */
                readOffset = 0; offset = 0; writable = 0;
            } else if (a->leadSamples) {
                readOffset = atrac_loop_refill_offset(a);
                wraps++;
            } else {
                /* Loop from end: re-read from just before the loop point. */
                int loopOff = a->loopStartSample - atrac_samples_per_frame(a) * 2;
                readOffset = atrac_file_offset_by_sample(a, loopOff);
            }
        }
        {
            uint32_t endCheck;
            const uint32_t feedEnd = atrac_feed_end(a, wraps);
            if (!sr_size_add_ok(readOffset, writable, &endCheck) ||
                endCheck > feedEnd)
                writable = feedEnd > readOffset ? feedEnd - readOffset : 0u;
        }
        if (offset + writable > a->bufferMaxSize) {
            offset = 0;
            writable = a->bufferMaxSize;
        }
    }
    if (outOffset) *outOffset = offset;
    if (outWritable) *outWritable = writable;
    if (outReadOffset) *outReadOffset = readOffset;
}
static void atrac_consume_frame(Atrac *a) {
    if (atrac_streamed_state(a))
        atrac_stream_window_consume(a, a->bytesPerFrame);
    a->bufferPos += a->bytesPerFrame;
    if (atrac_streamed_state(a)) {
        if (a->bufferValidBytes > a->bytesPerFrame)
            a->bufferValidBytes -= a->bytesPerFrame;
        else
            a->bufferValidBytes = 0;
    }
    uint32_t end = atrac_stream_buffer_end(a);
    if (a->bufferPos >= end) {
        a->bufferPos -= end;
        /* The data offset is a one-time header prefix. Once the read cursor
         * reaches the frame-aligned end, subsequent laps use the whole
         * physical buffer. */
        a->bufferHeaderSize = 0;
    }
}
/* Every division by an ID's frame size goes through this check. A track whose frame size is 0
 * (an ATRAC3+ prefix with a fact chunk and no fmt chunk, or an ID with no track) has no frame
 * grid, so frame counts and ring sizes are not defined for it: the call that needs one stops
 * the run by name (#322). Returns 1 when it stopped. */
static int atrac_no_frame_size(const Atrac *a) {
    if (a->bytesPerFrame != 0u) return 0;
    (void)hle_unmodelled_stop(hle_import_name(sr_last_nid), "ID %u: the track has no frame size "
                              "(no fmt chunk, or no track), so its frame arithmetic is not "
                              "defined", (unsigned)(a - s_atrac));
    return 1;
}
static uint32_t atrac_remaining_frames(const Atrac *a) {
    if (a->bufferState == ATRAC_STATE_ALL_DATA_LOADED)
        return ATRAC_PSP_ALLDATA_IS_ON_MEMORY;
    uint32_t currentFileOffset =
        atrac_file_offset_by_sample(a, a->posSample - atrac_samples_per_frame(a));
    if (a->size >= a->fileSize) {
        if (a->bufferState == ATRAC_STATE_STREAMED_NO_LOOP)
            return ATRAC_PSP_NONLOOP_STREAM_IS_ON_MEMORY;
        if (a->bufferState == ATRAC_STATE_STREAMED_LOOP_TRAILER &&
            a->posSample > a->loopEndSample)
            return ATRAC_PSP_NONLOOP_STREAM_IS_ON_MEMORY;
        if (atrac_streamed_state(a) && a->loopNum == 0)
            return ATRAC_PSP_LOOP_STREAM_IS_ON_MEMORY;
    }
    if (atrac_no_frame_size(a)) return 0u;   /* the run has stopped */
    if (atrac_streamed_state(a))
        return a->bufferValidBytes / a->bytesPerFrame;
    /* getremainframe.expected, stream.expected: the frames from the next one to be returned on. */
    if (a->leadSamples) currentFileOffset = atrac_file_offset_by_sample(a, a->posSample);
    int remainingBytes = (int)(a->size - currentFileOffset);
    if (remainingBytes < 0) remainingBytes = 0;
    return (uint32_t)remainingBytes / a->bytesPerFrame;
}
static unsigned s_atrac_prime_decodes;
static void atrac_ensure_decoder(Atrac *a);
static int atrac_copy_linear_frame(Atrac *a, uint32_t off);
static int atrac_decode_to_host(Atrac *a, int *decoded);

/* Configure `a` from the first `size` bytes of a track held in a guest buffer
 * of `bufSize` bytes (the ring or the whole-file buffer). sceAtracSetData passes
 * size == bufSize; the halfway calls pass the filled prefix separately. */
static int atrac_set_track(Atrac *a, uint32_t buf, uint32_t size, uint32_t bufSize,
                           uint32_t *refusal) {
    /* Keep the previous decoder and ring until the replacement passes priming. */
    Atrac old = *a;
    if (!atrac_parse_track(a, buf, size, bufSize, refusal)) return 0;
    a->buf = buf;
    a->size = size;
    a->bufferMaxSize = bufSize;
    if (a->codecType == ATRAC_CODEC_AT3) {
        a->dec_at3 = NULL;
        a->host_frame = NULL;
        a->host_pcm = NULL;
        atrac_ensure_decoder(a);
        if (!a->dec_at3) {
            *a = old;
            return 0;
        }
        a->at3Primed = 0;
        if (a->leadSamples >= atrac_samples_per_frame(a) && atrac_copy_linear_frame(a, a->dataByteOffset)) {
            if (atrac_decode_to_host(a, NULL) < 0) {
                atrac_release_decoder(a);
                *a = old;
                *refusal = ATRAC_ERROR_API_FAIL;
                return 0;
            }
            a->at3Primed = 1;
            s_atrac_prime_decodes++;
        }
        atrac_release_decoder(&old);
    } else {
        (void)atrac_reset_decoder(a);
    }
    a->posSample = a->loopNum = a->streamLoops = a->at3SkipApplied = 0;
    a->bufferPos = a->bufferValidBytes = a->bufferHeaderSize = 0;
    a->secondBuf = a->secondBufSize = a->sasToken = 0;
    a->at3FirstFramePending = 1;
    a->internalError = 0;
    a->decodeFailureReported = 0;
    atrac_stream_window_free(a);
    if (a->size > a->fileSize) a->size = a->fileSize;
    if (a->bytesPerFrame == 0u) {
        /* No frame size (an ATRAC3+ track with no fmt chunk): the ring cannot be
         * sized, so treat the track as linear all-data; the call that needs its
         * frames stops the run by name (atrac_no_frame_size). */
        a->bufferState = ATRAC_STATE_ALL_DATA_LOADED;
        a->bufferPos = 0;
        a->bufferValidBytes = 0;
        a->bufferHeaderSize = 0;
        return 1;
    }
    atrac_update_buffer_state(a);
    a->streamWraps = 0;
    a->ringWarmFrames = 0;
    a->linearWarmPending = a->leadSamples != 0;
    if (atrac_streamed_state(a)) {
        a->bufferHeaderSize = a->dataByteOffset;
        /* Keep a partial AT3 frame zero in the ring until warm-up can decode it. */
        const uint32_t firstFrame = (uint32_t)a->leadSamples / (uint32_t)atrac_samples_per_frame(a);
        const uint32_t skip = a->codecType == ATRAC_CODEC_AT3 ? a->at3Primed : !a->leadSamples || firstFrame;
        a->bufferPos = a->dataByteOffset + skip * a->bytesPerFrame;
        if (firstFrame > skip) a->ringWarmFrames = firstFrame - skip;
        a->bufferValidBytes =
            a->size > a->bufferPos ? a->size - a->bufferPos : 0;
        (void)atrac_stream_window_init(a);
    }
    return 1;
}
static int atrac_log_on(void);   /* defined below; used by decoder lifecycle */
static void atrac_report_decode_failure(Atrac *a) {
    if (a->decodeFailureReported) return;
    a->decodeFailureReported = 1;
    fprintf(stderr, "ATRAC_DECODE_REFUSED: %s: "
            "%s decoder did not produce PCM; decoding of this stream stopped.\n",
            a->internalError ? "ATRAC_ERROR_API_FAIL" : "ATRAC_ERROR_UNKNOWN_FORMAT",
            a->codecType == ATRAC_CODEC_AT3 ? "ATRAC3" : "ATRAC3+");
}
unsigned long g_atrac_frames, g_atrac_frames_nonzero;
int g_atrac_peak;
uint32_t g_atrac_out_bufs[4];
int      g_atrac_out_nbufs;
static void audio_note_atrac_out(uint32_t buf) {
    hle_note_buf(g_atrac_out_bufs, &g_atrac_out_nbufs, 4, buf);
}

/* Decoder lifecycle. Plain ATRAC3 (0x1001) and ATRAC3+ (0x1000) have separate
 * FFmpeg n4.4 instances and separate format/frame contracts. */
void atrac_release_decoder(Atrac *a) {
    atrac3p_bridge_destroy(a->dec);
    a->dec = NULL;
    atrac3_bridge_destroy(a->dec_at3);
    a->dec_at3 = NULL;
    a->dec_codec_type = 0;
    a->dec_channels = 0;
    a->dec_align = 0;
    memset(a->dec_at3_extradata, 0, sizeof(a->dec_at3_extradata));
    free(a->host_frame);
    a->host_frame = NULL;
    a->host_frame_cap = 0;
    free(a->host_pcm);
    a->host_pcm = NULL;
}
static int atrac_reset_decoder(Atrac *a) {
    int ret = 0;
    if (a->dec)
        ret = atrac3p_bridge_reset(a->dec);
    else if (a->dec_at3)
        ret = atrac3_bridge_reset(a->dec_at3);
    if (ret >= 0) {
        a->internalError = 0;
        a->decodeFailureReported = 0;
    }
    return ret;
}
static void atrac_ensure_decoder(Atrac *a) {
    if (a->dec || a->dec_at3) {
        /* A reused slot (h_AtracSetData on an existing id) may carry a decoder
         * created for a previous track config; recreate when the RIFF changed. */
        int same = a->dec_codec_type == a->codecType &&
                   a->dec_channels == a->channels &&
                   a->dec_align == (int)a->bytesPerFrame;
        if (same && a->codecType == ATRAC_CODEC_AT3)
            same = memcmp(a->dec_at3_extradata, a->at3Extradata,
                          sizeof(a->at3Extradata)) == 0;
        if (same)
            return;
        atrac_release_decoder(a);
    }
    if (a->bytesPerFrame == 0u) return;
    int ret;
    if (a->codecType == ATRAC_CODEC_AT3PLUS) {
        if (a->channels > ATRAC3P_MAX_CHANNELS) return;
        ret = atrac3p_bridge_create(a->channels, (int)a->bytesPerFrame, &a->dec);
    } else if (a->codecType == ATRAC_CODEC_AT3) {
        ret = atrac3_bridge_create(a->channels, (int)a->bytesPerFrame,
                                   a->at3Extradata, &a->dec_at3);
    } else {
        return;
    }
    if (ret < 0) {
        a->dec = NULL;
        a->dec_at3 = NULL;
        if (atrac_log_on())
            fprintf(stderr, "ATRAC_DECODER: create failed codec=0x%04x ch=%d align=%u ret=%d\n",
                    a->codecType, a->channels, a->bytesPerFrame, ret);
        return;
    }
    a->dec_codec_type = a->codecType;
    a->dec_channels = a->channels;
    a->dec_align = (int)a->bytesPerFrame;
    if (a->codecType == ATRAC_CODEC_AT3)
        memcpy(a->dec_at3_extradata, a->at3Extradata,
               sizeof(a->dec_at3_extradata));
    a->host_frame_cap = (int)a->bytesPerFrame;
    a->host_frame = malloc((size_t)a->bytesPerFrame + ATRAC3P_PADDING_SIZE);
    a->host_pcm = malloc((size_t)a->channels * ATRAC_SAMPLES_PER_FRAME * sizeof(int16_t));
    if (!a->host_frame || !a->host_pcm) {
        atrac_release_decoder(a);
        return;
    }
    if (atrac_log_on())
        fprintf(stderr, "ATRAC_DECODER: id=%d codec=0x%04x ch=%d align=%u ready\n",
                (int)(a - s_atrac), a->codecType, a->channels, a->bytesPerFrame);
}

/* Decode one frame into host_pcm. Warm-up callers use only the decoder history. */
static int atrac_decode_to_host(Atrac *a, int *decoded) {
    int n = 0;
    const uint8_t *frame = a->host_frame;
    int ret = a->codecType == ATRAC_CODEC_AT3
        ? atrac3_bridge_decode(a->dec_at3, frame, (int)a->bytesPerFrame, a->host_pcm, &n)
        : atrac3p_bridge_decode(a->dec, frame, (int)a->bytesPerFrame, a->host_pcm, &n);
    if (decoded) *decoded = n;
    if (ret >= 0 && n != atrac_samples_per_frame(a)) ret = -1;
    /* Maintainer report, boot 462: 386 for missing sound units. INFERRED for other AT3 errors.
     * PSP-recorded: hrydgard/pspautotests c7536502, tests/audio/atrac/stream.expected: 0x20b for a
     * broken ATRAC3+ frame. */
    if (ret < 0) a->internalError = a->codecType == ATRAC_CODEC_AT3 ? 386u : 0x20bu;
    return ret;
}
static int atrac_decoder_ready(const Atrac *a) {
    return (a->dec || a->dec_at3) && a->host_frame && a->host_pcm &&
           a->bytesPerFrame <= (uint32_t)a->host_frame_cap;
}
static int atrac_copy_linear_frame(Atrac *a, uint32_t off) {
    uint32_t end;
    if (!sr_size_add_ok(off, a->bytesPerFrame, &end) || end > a->size ||
        !sr_guest_span_readable(a->buf + off, a->bytesPerFrame))
        return 0;
    for (uint32_t i = 0u; i < a->bytesPerFrame; i++)
        a->host_frame[i] = (uint8_t)MEM_R8(a->buf + off + i);
    return 1;
}
/* A new ATRAC3+ stream decodes frame 0 at once: the guest may refill the ring before the first
 * sceAtracDecodeData. What a PSP does with a bad ATRAC3+ frame 0 is unmeasured. The stream
 * then starts without its history. */
static void atrac_prime_new_stream(Atrac *a) {
    if (a->codecType != ATRAC_CODEC_AT3PLUS || !atrac_streamed_state(a) ||
        a->leadSamples < ATRAC_SAMPLES_PER_FRAME || !atrac_decoder_ready(a) ||
        !atrac_copy_linear_frame(a, a->dataByteOffset))
        return;
    if (atrac_decode_to_host(a, NULL) < 0) {
        (void)atrac_reset_decoder(a);
        fprintf(stderr, "ATRAC_WARM_UP: ATRAC3+ ID %u: the first frame does not decode; the track "
                        "starts without it\n", (unsigned)(a - s_atrac));
    }
}
/* Decode and drop the frames that lead up to the next output (atrac_warm_frame).  Returns 1 when
 * the decoder is warm, 0 when the ring does not hold the next frame yet, -1 when a frame does not
 * decode. */
static int atrac_warm_up(Atrac *a) {
    if (!atrac_decoder_ready(a)) return 1;   /* the caller reports the missing decoder */
    if (atrac_streamed_state(a)) {
        for (; a->ringWarmFrames != 0u; a->ringWarmFrames--) {
            if (a->bufferValidBytes < a->bytesPerFrame) return 0;
            if (!atrac_stream_window_peek(a, a->host_frame, a->bytesPerFrame)) return -1;
            if (atrac_decode_to_host(a, NULL) < 0) return -1;
            atrac_consume_frame(a);
        }
        return 1;
    }
    if (!a->linearWarmPending) return 1;
    const uint32_t spf = (uint32_t)atrac_samples_per_frame(a);
    const uint32_t target = atrac_file_sample(a, a->posSample) / spf;
    if ((uint64_t)atrac_frame_offset(a, target) + a->bytesPerFrame > a->size) return 0;
    uint32_t first = atrac_warm_frame(a, a->posSample - a->at3SkipApplied);
    if (!first && a->at3Primed) first++;
    for (uint32_t f = first; f < target; f++)
        if (!atrac_copy_linear_frame(a, atrac_frame_offset(a, f)) ||
            atrac_decode_to_host(a, NULL) < 0)
            return -1;
    a->linearWarmPending = 0;
    return 1;
}
static void atrac_drop_ring_bytes(Atrac *a, uint32_t bytes) {
    if (bytes > a->bufferValidBytes) bytes = a->bufferValidBytes;
    atrac_stream_window_consume(a, bytes);
    a->bufferValidBytes -= bytes;
    a->bufferPos += bytes;
    for (uint32_t end = atrac_stream_buffer_end(a); a->bufferPos >= end && end != 0u;
         end = atrac_stream_buffer_end(a)) {
        a->bufferPos -= end;
        a->bufferHeaderSize = 0;
    }
}
/* Playback jumped to posSample (a seek or a loop): warm the decoder up again from the frame that
 * atrac_warm_frame names, which a ring's next bytes start with. */
static void atrac_restart_warm_up(Atrac *a) {
    a->at3SkipApplied = 0;
    a->at3FirstFramePending = 0;
    a->at3Primed = 0;
    a->linearWarmPending = 1;
    a->ringWarmFrames = atrac_streamed_state(a)
        ? atrac_file_sample(a, a->posSample) / (uint32_t)atrac_samples_per_frame(a) -
          atrac_warm_frame(a, a->posSample) : 0u;
}
/* A loop rewound posSample.  A ring that already holds the loop refill plays on from it, past
 * whatever is queued before it; otherwise what is left belongs after the loop, and the refill is asked
 * for next. */
static void atrac_loop_rewound(Atrac *a) {
    if (atrac_streamed_state(a)) {
        if (a->streamWraps > 0) {
            const uint32_t refills = atrac_refill_bytes(a, a->streamWraps);
            if (a->bufferValidBytes > refills) atrac_drop_ring_bytes(a, a->bufferValidBytes - refills);
            a->streamWraps--;
            a->streamWrapEnd = atrac_feed_end(a, -1);   /* where the refill just reached ends */
        } else {
            atrac_drop_ring_bytes(a, a->bufferValidBytes);
            a->size = atrac_frame_offset(a, atrac_warm_frame(a, a->posSample));
        }
    }
    a->streamLoops = a->loopNum;
    atrac_restart_warm_up(a);
}
/* Take back the last `bytes` bytes fed to the ring; the file goes on at `size` then. */
static void atrac_take_back(Atrac *a, uint32_t bytes, uint32_t size) {
    if (bytes > a->bufferValidBytes) bytes = a->bufferValidBytes;
    a->size = size;
    a->bufferValidBytes -= bytes;
    a->streamWindowQueued -= bytes;
    a->streamWindowWrite = (a->streamWindowWrite + a->streamWindowSize - bytes) % a->streamWindowSize;
}
/* At a pass boundary, drop surplus refills or a trailer that will not play. */
static void atrac_refit_ring(Atrac *a) {
    a->streamLoops = a->loopNum;
    if (!a->leadSamples || a->bufferState != ATRAC_STATE_STREAMED_LOOP_TRAILER || !a->streamWindow)
        return;
    if (a->loopNum >= 0 && a->loopNum < a->streamWraps) {
        atrac_take_back(a, atrac_refill_bytes(a, a->streamWraps - a->loopNum),
                        a->loopNum == 0 ? a->streamWrapEnd : atrac_feed_end(a, -1));
        a->streamWraps = a->loopNum;
    }
    const uint32_t end = atrac_feed_end(a, a->streamWraps);
    if (a->size > end && a->size - end <= a->bufferValidBytes) atrac_take_back(a, a->size - end, end);
}
/* PSP-AT3-006, t-lower and t-raise (#6158): while playing, the new count
 * applies to playback at once but file requests keep their old course
 * through the frame containing the loop end. Context writes are inferred. */
static void atrac_set_loops(Atrac *a, int loops) {
    a->loopNum = loops;
    if (!a->posSample || a->posSample > a->loopEndSample) atrac_refit_ring(a);
}
/* Whether the file holds no further frame for the decoder to take (#5432).  Loop refills that wait
 * behind the file's last bytes are not part of this pass. */
static int atrac_data_used_up(const Atrac *a) {
    if (a->dataOverrun) return 0;
    if (atrac_streamed_state(a)) {
        uint64_t left = a->bufferValidBytes;
        if (a->leadSamples && a->bufferState == ATRAC_STATE_STREAMED_LOOP_END && a->streamWraps > 0)
            left -= atrac_refill_bytes(a, a->streamWraps);
        else
            left += a->fileSize - a->size;
        return left < a->bytesPerFrame;
    }
    if (a->size < a->fileSize) return 0;
    return (uint64_t)atrac_file_offset_by_sample(a, a->posSample) + a->bytesPerFrame > a->size;
}
/* End a track whose data ran out before its fact sample count, so that a game waiting for the end
 * gets it.  UNMEASURED: with an 8-byte fact chunk such a track is refused before it plays
 * (atrac_parse_track); this is for a 12-byte one, which no recording judges, and a cut last frame. */
static void atrac_end_early(Atrac *a) {
    static int noted;
    if (!noted) {
        noted = 1;
        fprintf(stderr, "ATRAC_DATA_SHORT: ID %u: the file ends before its sample count; the track "
                        "ends with its last frame (UNMEASURED)\n", (unsigned)(a - s_atrac));
    }
    a->posSample = a->endSample;
    a->at3SkipApplied = 0;
}
/* Whether the track returned its last sample and no loop is to come. */
static int atrac_track_ended(const Atrac *a) {
    return a->posSample >= a->endSample && a->loopNum == 0;
}
/* A track at its last sample with a loop to go: its data ran out before that sample, or the game wrote the
 * count into the ID's context after the end.  The next call starts with the loop, UNMEASURED.
 * sceAtracSetLoopNum cannot lead here: it is refused after the end. */
static int atrac_loop_after_end(const Atrac *a) {
    return a->leadSamples && a->loopNum != 0 && a->posSample - a->at3SkipApplied >= a->endSample;
}
static void atrac_rewind_after_end(Atrac *a) {
    a->posSample = atrac_loop_start(a);
    if (a->loopNum > 0) a->loopNum--;
    (void)atrac_reset_decoder(a);
    atrac_loop_rewound(a);
}

static int atrac_log_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("SR_ATRACLOG") != NULL;
    return on;
}
/* Per-codec context capacity (#1379). sceAtracReinit(at3Count, at3plusCount)
 * reserves each context slot for one codec: ATRAC3+ slots first, then ATRAC3,
 * as ids 0, 1, ... in that order. sceAtracGetAtracID and every *AndGetID call
 * take a free slot reserved for the codec they need, and report
 * ATRAC_ERROR_NO_ATRACID once those are used up. Before the first Reinit there
 * are two of each: ATRAC3+ has the ids 0 and 1, ATRAC3 has 2 and 3, and a
 * third is refused. MEASURED on a PSP-3000 in the game context (PSP-AT3-004,
 * at3-calls-ids); PSPAutotests tests/audio/atrac/ids.expected (49ed32cd,
 * recorded on a PSP) has the same ids. */
int s_atrac_caps_configured;
uint32_t s_atrac_slot_codec[8];   /* 0 = reserved for no codec */
static uint32_t atrac_slot_codec(int i) {
    if (s_atrac_caps_configured) return s_atrac_slot_codec[i];
    return i < 2 ? ATRAC_CODEC_AT3PLUS : i < 4 ? ATRAC_CODEC_AT3 : 0u;
}
static int atrac_alloc_slot(uint32_t codec) {
    static int noted;
    for (int i = 0; i < 8; i++)
        if (!s_atrac[i].used && atrac_slot_codec(i) == codec) return i;
    if (!noted) {
        noted = 1;
        fprintf(stderr, "HLE: ATRAC_IDS_USED_UP: the game asked for one more %s ID than there are%s -> 0x%08x, as on "
                        "a PSP\n", codec == ATRAC_CODEC_AT3PLUS ? "ATRAC3+" : "ATRAC3",
                s_atrac_caps_configured ? " after its sceAtracReinit" : " (two, without a sceAtracReinit)",
                ATRAC_ERROR_NO_ATRACID);
    }
    return -1;
}
static uint32_t h_AtracGetAtracID(CpuState *s) {
    uint32_t codecType = A0;
    if (codecType != ATRAC_CODEC_AT3PLUS && codecType != ATRAC_CODEC_AT3)
        return ATRAC_ERROR_INVALID_CODECTYPE;
    {
        int i = atrac_alloc_slot(codecType);
        if (i < 0) return ATRAC_ERROR_NO_ATRACID;
        memset(&s_atrac[i], 0, sizeof(s_atrac[i]));
        s_atrac[i].used = 1;
        s_atrac[i].codecType = codecType;
        if (atrac_log_on())
            fprintf(stderr, "ATRAC_GETID: id=%d codec=0x%08x\n", i, codecType);
        return (uint32_t)i;
    }
}
/* The sceAtracSet*Data and sceAtracSet*HalfwayBuffer family (PSPSDK
 * pspatrac3.h). A data call hands over a buffer whose bufSize bytes all hold
 * the track's start; a halfway call hands over a bufSize-byte buffer of which
 * only the first readSize bytes are filled, and the guest adds the rest
 * through sceAtracGetStreamDataInfo and sceAtracAddStreamData. The calls that
 * take an ID configure that context; the *AndGetID calls allocate one for the
 * codec the RIFF fmt chunk names. The MOut calls ask for mono output, which
 * the HLE models for mono tracks only. The validation order and the two
 * refusal codes below are upstream-derived and unmeasured: they follow the
 * public PPSSPP reference (GPL-2.0-or-later, Core/HLE/sceAtrac.cpp), not a
 * PSP measurement, and stay so labelled until a probe pins them (#1096). */
#define ATRAC_ERROR_INCORRECT_READ_SIZE 0x80630013u
#define ATRAC_ERROR_NOT_MONO 0x80630019u
/* Codec named by the fmt chunk of the RIFF prefix: tag 0x0270 is ATRAC3 and
 * WAVE_FORMAT_EXTENSIBLE (0xFFFE) is ATRAC3+. 0 for any other tag, or when the
 * prefix has no fmt chunk. */
static uint32_t atrac_riff_codec(uint32_t buf, uint32_t size) {
    if (size < 44u || !sr_guest_span_readable(buf, size) ||
        MEM_R32(buf) != 0x46464952u /* 'RIFF' */ ||
        MEM_R32(buf + 8u) != 0x45564157u /* 'WAVE' */)
        return 0u;
    uint32_t end = size < ATRAC_RIFF_SCAN_MAX ? size : ATRAC_RIFF_SCAN_MAX;
    for (uint32_t off = 12u; off <= end - 10u;) {
        uint32_t sz = MEM_R32(buf + off + 4u);
        if (MEM_R32(buf + off) == 0x61746164u) break;
        if (MEM_R32(buf + off) == 0x20746d66u /* 'fmt ' */) {
            uint32_t tag = MEM_R16(buf + off + 8u);
            return tag == 0x0270u ? ATRAC_CODEC_AT3
                 : tag == 0xFFFEu ? ATRAC_CODEC_AT3PLUS : 0u;
        }
        uint64_t next = (uint64_t)off + 8u + sz + (sz & 1u);
        if (next > end) break;
        off = (uint32_t)next;
    }
    return 0u;
}
/* Channel count of the RIFF prefix as the codec `codec` parses it, without
 * touching any context; -1 when the prefix does not parse. */
static int atrac_riff_channels(uint32_t codec, uint32_t buf, uint32_t size,
                               uint32_t *refusal) {
    Atrac probe;
    memset(&probe, 0, sizeof(probe));
    probe.codecType = codec;
    return atrac_parse_track(&probe, buf, size, UINT32_MAX, refusal) ? probe.channels : -1;
}
static void atrac_log_setdata(const Atrac *a, const char *call) {
    if (!atrac_log_on()) return;
    fprintf(stderr, "ATRAC_SETDATA: %s id=%d buf=0x%08x size=%u bufSize=%u fileSize=%u frame=%u dataOff=%u endSample=%d state=%d\n",
            call, (int)(a - s_atrac), a->buf, a->size, a->bufferMaxSize, a->fileSize,
            a->bytesPerFrame, a->dataByteOffset, a->endSample, a->bufferState);
}
/* The refusal codes already named without SR_ATRACLOG.  The table's size bounds the lines a run can
 * log; the Set* calls below return fewer codes than it holds.  The AA3 calls have codes of their own, but
 * for two they share with the RIFF calls. */
#define ATRAC_REFUSAL_KINDS 16u
static uint32_t s_atrac_refusals_named[ATRAC_REFUSAL_KINDS];
static uint32_t s_atrac_refusals_named_count;
static int s_atrac_aa3_named;            /* ATRAC_AA3_UNSUPPORTED was logged */
static int atrac_refusal_first(uint32_t code) {
    for (uint32_t i = 0; i < s_atrac_refusals_named_count; i++)
        if (s_atrac_refusals_named[i] == code) return 0;
    if (s_atrac_refusals_named_count >= ATRAC_REFUSAL_KINDS) return 0;
    s_atrac_refusals_named[s_atrac_refusals_named_count++] = code;
    return 1;
}
#ifdef SR_HLE_THREAD_SELFTEST
void sr_hle_test_atrac_refusals_reset(void) {
    s_atrac_refusals_named_count = 0u;
    s_at3plus_fact_noted = 0u;
    s_atrac_aa3_named = 0;
}
#endif
/* A Set* call the HLE refused, with its code, so a title whose track never reaches a context
 * shows why: every one with SR_ATRACLOG, else the first of each code in a run (#5930). */
static uint32_t atrac_log_set_refusal(uint32_t ret, const char *call, uint32_t buf,
                                      uint32_t readSize, uint32_t bufSize) {
    if (ret >= 0x80000000u && (atrac_log_on() || atrac_refusal_first(ret)))
        fprintf(stderr, "ATRAC_SETDATA_REFUSED: %s buf=0x%08x readSize=%u bufSize=%u -> 0x%08x\n",
                call, buf, readSize, bufSize, ret);
    return ret;
}
/* Shared body of the *AndGetID calls. */
static uint32_t atrac_set_new_body(uint32_t buf, uint32_t readSize, uint32_t bufSize,
                                   int mono, const char *call) {
    if (readSize > bufSize) return ATRAC_ERROR_INCORRECT_READ_SIZE;
    if (readSize < ATRAC_FIRST_PIECE_MIN || (bufSize > readSize && !sr_guest_span_readable(buf, bufSize)) ||
        atrac_piece_too_short(buf, readSize))
        return ATRAC_ERROR_SIZE_TOO_SMALL;
    uint32_t codec = atrac_riff_codec(buf, readSize);
    uint32_t refusal = 0;
    int channels = codec ? atrac_riff_channels(codec, buf, readSize, &refusal) : -1;
    if (channels < 0) return refusal ? refusal : ATRAC_ERROR_UNKNOWN_FORMAT;
    if (mono && channels != 1) return ATRAC_ERROR_NOT_MONO;
    int id = atrac_alloc_slot(codec);
    if (id < 0) return ATRAC_ERROR_NO_ATRACID;
    Atrac *a = &s_atrac[id];
    memset(a, 0, sizeof(*a));
    a->used = 1; a->codecType = codec;
    a->outputChannels = mono ? 1 : 2;
    if (!atrac_set_track(a, buf, readSize, bufSize, &refusal)) {
        /* The ID was never handed out: do not leave a half-configured slot
         * behind that later calls could mistake for a valid context. */
        a->used = 0;
        return refusal ? refusal : ATRAC_ERROR_UNKNOWN_FORMAT;
    }
    atrac_ensure_decoder(a);
    atrac_prime_new_stream(a);
    if (a->codecType == ATRAC_CODEC_AT3 && !a->dec_at3) {
        atrac_release_decoder(a);
        atrac_stream_window_free(a);
        a->used = 0;
        return ATRAC_ERROR_UNKNOWN_FORMAT;
    }
    atrac_log_setdata(a, call);
    return (uint32_t)id;
}
static uint32_t atrac_set_new(uint32_t buf, uint32_t readSize, uint32_t bufSize,
                              int mono, const char *call) {
    return atrac_log_set_refusal(atrac_set_new_body(buf, readSize, bufSize, mono, call),
                                 call, buf, readSize, bufSize);
}
/* _sceAtracGetContextAddress: the guest-visible context (#322).
 *
 * A game may ask for the address of an ID's context and read (or write) its fields directly; a
 * SAS ATRAC3 voice is bound to one by that address. The runtime keeps its ATRAC state on the
 * host, so the context is a guest copy, written from that state after every call that changes
 * it, and read back where a game may write it.
 *
 * Derived-translated from PPSSPP (GPL-2.0-or-later, revision
 * 3bc60270eae3069f13dfbfdb7292a7e1375de6f6; src/rt/PROVENANCE.md): the SceAtracContext and
 * SceAtracIdInfo layout and the AtracStatus values of Core/HLE/AtracBase.h; the field-by-field
 * write and the loopNum read-back of PPSSPP's legacy Atrac class in Core/HLE/AtracCtx.cpp
 * (Atrac::WriteContextToPSPMem, Atrac::UpdateContextFromPSPMem, Atrac::NotifyGetContextAddress);
 * and the read-back before every call of Core/HLE/sceAtrac.cpp (getAtrac). Layout: 0x100 bytes
 * per ID, the codec block in the first 0x80 (left zero: no Media Engine here) and the
 * SceAtracIdInfo block after it, with the ID at +0xfc. The offsets below are into the info block.
 * None of it is measured on a PSP (UNMEASURED).
 *
 * Where it lives: on a PSP the contexts sit in the ATRAC library module's data, in the user
 * partition, as PPSSPP's default Atrac2 path places them: contiguous, at g_atracBSS + id * 0x100
 * in the module's BSS (sceAtrac.cpp, GetAtracContextAddress and AllocAndRegisterAtrac; the legacy
 * Atrac class allocates one context per ID instead). sceUtilityLoadModule records module state
 * only and reserves no memory (hle_utility.c), so the eight contexts are one user-partition
 * block, allocated by the first _sceAtracGetContextAddress. A title that never calls it keeps
 * the partition layout it had.
 *
 * Written: buffer, bufferByte, secondBuffer, secondBufferByte, state, numChan, sampleSize, codec,
 * dataOff, fileDataEnd and loopNum, which map one to one onto the runtime's state. Not modelled,
 * and left as they are: the sample-domain fields (decodePos, endSample, loopStart, loopEnd,
 * firstValidSample, numSkipFrames), and the streaming cursors (curFileOff,
 * secondStreamOff, curBuffer), whose PSP meaning differs from the runtime's ring view.
 * Read back: loopNum, before every call on the ID, as PPSSPP's UpdateContextFromPSPMem does; a
 * game may keep its own loop count there. PPSSPP also takes back a state the game writes; this
 * runtime does not. Its buffer bookkeeping (ring or linear cursors, the stream window) belongs to
 * the state it set, so a written state would decode under the wrong model, and what a PSP does
 * with one is unmeasured. Before every call the state byte is compared with the one the runtime
 * would write (an ID with no track holds 0 where the context says NO_DATA, 1); when they differ,
 * the call stops the run by name. A guest write to any other field is overwritten by the next
 * call that changes the context. */
#define ATRAC_CTX_SIZE 0x100u
#define ATRAC_CTX_INFO 0x80u              /* SceAtracIdInfo inside SceAtracContext */
#define ATRAC_CTX_STATE 0x15u             /* u8 */
#define ATRAC_CTX_NUM_CHAN 0x17u          /* u8 */
#define ATRAC_CTX_SAMPLE_SIZE 0x18u       /* u16: bytes per encoded frame */
#define ATRAC_CTX_CODEC 0x1au             /* u16: 0x1000 ATRAC3+, 0x1001 ATRAC3 */
#define ATRAC_CTX_DATA_OFF 0x1cu
#define ATRAC_CTX_FILE_DATA_END 0x24u
#define ATRAC_CTX_LOOP_NUM 0x28u
#define ATRAC_CTX_STREAM_BYTES 0x2cu
#define ATRAC_CTX_STREAM_OFF 0x30u
#define ATRAC_CTX_BUFFER 0x38u
#define ATRAC_CTX_SECOND_BUFFER 0x3cu
#define ATRAC_CTX_BUFFER_BYTE 0x40u
#define ATRAC_CTX_SECOND_BUFFER_BYTE 0x44u
#define ATRAC_CTX_ID 0xfcu                /* from the context start */
#define ATRAC_CTX_STATUS_NO_DATA 1u       /* the PSP's state for an ID with no track yet */
static uint32_t s_atrac_ctx_uid;          /* partition block of the eight contexts, 0 = none */

/* The state byte the runtime writes for an ID. */
static uint32_t atrac_ctx_state(const Atrac *a) {
    return a->bufferState ? (uint32_t)a->bufferState : ATRAC_CTX_STATUS_NO_DATA;
}
static void atrac_ctx_push(const Atrac *a) {
    if (!a->ctxAddr) return;
    const uint32_t info = a->ctxAddr + ATRAC_CTX_INFO;
    MEM_W8(info + ATRAC_CTX_STATE, atrac_ctx_state(a));
    MEM_W8(info + ATRAC_CTX_NUM_CHAN, (uint32_t)a->channels);
    MEM_W16(info + ATRAC_CTX_SAMPLE_SIZE, a->bytesPerFrame);
    MEM_W16(info + ATRAC_CTX_CODEC, a->codecType);
    MEM_W32(info + ATRAC_CTX_DATA_OFF, a->dataByteOffset);
    MEM_W32(info + ATRAC_CTX_FILE_DATA_END, a->fileSize);
    MEM_W32(info + ATRAC_CTX_LOOP_NUM, (uint32_t)a->loopNum);
    /* audio/atrac/sas and sasstream: the caller adds streamOff to buffer after binding. */
    const uint32_t off = atrac_streamed_state(a) ? a->bufferPos : a->dataByteOffset;
    MEM_W32(info + ATRAC_CTX_STREAM_OFF, off);
    MEM_W32(info + ATRAC_CTX_STREAM_BYTES, a->size > off ? a->size - off : 0);
    MEM_W32(info + ATRAC_CTX_BUFFER, a->buf);
    MEM_W32(info + ATRAC_CTX_SECOND_BUFFER, a->secondBuf);
    MEM_W32(info + ATRAC_CTX_BUFFER_BYTE, a->bufferMaxSize);
    MEM_W32(info + ATRAC_CTX_SECOND_BUFFER_BYTE, a->secondBufSize);
    MEM_W32(a->ctxAddr + ATRAC_CTX_ID, (uint32_t)(a - s_atrac));
}
/* PSP-SAS-004. Binding leaves the context alone. The caller sets state 0x10 and uses
 * secondBuffer as a one-entry queue (pspautotests 49ed32cd audio/atrac/sasstream). */
static int atrac_sas_state(uint32_t id) {
    return id < 8 && s_atrac[id].used && s_atrac[id].sasToken && s_atrac[id].ctxAddr &&
           MEM_R8(s_atrac[id].ctxAddr + ATRAC_CTX_INFO + ATRAC_CTX_STATE) == 0x10;
}

uint32_t hle_atrac_sas_bind(SasAtrac *v, uint32_t ctx) {
    static uint32_t next;
    for (Atrac *a = s_atrac; a < s_atrac + 8; a++) {
        if (!ctx || !a->used || a->ctxAddr != ctx) continue;
        if (!a->sasToken) a->sasToken = ++next;
        *v = (SasAtrac){.id = a, .token = a->sasToken};
        return 0;
    }
    return hle_unmodelled_stop("__sceSasSetVoiceATRAC3", "unknown context 0x%08x", ctx);
}

uint32_t hle_atrac_sas_queue(SasAtrac *v, uint32_t addr, uint32_t size) {
    const Atrac *a = v->id;
    if (!a->used || !a->ctxAddr || a->sasToken != v->token)
        return hle_unmodelled_stop("__sceSasConcatenateATRAC3", "the track changed");
    const uint32_t info = a->ctxAddr + ATRAC_CTX_INFO;
    if (MEM_R32(info + ATRAC_CTX_SECOND_BUFFER) != UINT32_MAX) return 0x80420042u;
    MEM_W32(info + ATRAC_CTX_SECOND_BUFFER, addr);
    MEM_W32(info + ATRAC_CTX_SECOND_BUFFER_BYTE, size);
    return 0;
}

/* A split frame stays in the ID's staging buffer until the next part arrives.
 * Starvation supplies silence to the mixer without ending the envelope. */
int hle_atrac_sas_sample(SasAtrac *v, int *pos, int *count, int *sample) {
    Atrac *a = v->id;
    const uint32_t info = a->ctxAddr + ATRAC_CTX_INFO;
    if (!a->used || !a->ctxAddr || a->sasToken != v->token || !atrac_decoder_ready(a) ||
        !a->bytesPerFrame || a->channels != 1 || MEM_R8(info + ATRAC_CTX_STATE) != 0x10) {
        hle_unmodelled_stop("__sceSasCore", "SAS ATRAC needs the bound mono track in state 0x10");
        return 0;
    }
    if (*pos >= *count) {
        const int first = !v->started;
        if (first) {
            static int noted;
            if (a->codecType == ATRAC_CODEC_AT3PLUS && !noted) {
                noted = 1;
                fputs("SAS_ATRAC3PLUS: using ATRAC3 timing with the plus decoder delay (unmeasured)\n", stderr);
            }
            v->addr = MEM_R32(info + ATRAC_CTX_BUFFER);
            v->left = MEM_R32(info + ATRAC_CTX_STREAM_BYTES);
            if (v->addr == a->buf) {
                uint32_t off = atrac_streamed_state(a) ? a->bufferPos : a->dataByteOffset;
                if (off > a->size) {
                    hle_unmodelled_stop("__sceSasCore", "missing SAS ATRAC data");
                    return 0;
                }
                v->addr += off;
            }
            MEM_W32(info + ATRAC_CTX_BUFFER, 0);
            v->started = 1;
            if (atrac_reset_decoder(a) < 0) {
                hle_unmodelled_stop("__sceSasCore", "SAS ATRAC decoder reset failed");
                return 0;
            }
        }
        while (v->filled < a->bytesPerFrame) {
            if (!v->left) {
                v->addr = MEM_R32(info + ATRAC_CTX_SECOND_BUFFER);
                if (!v->addr) return 0;   /* explicit end */
                if (v->addr == UINT32_MAX) {
                    *sample = *pos = *count = 0;
                    return 1;
                }
                v->left = MEM_R32(info + ATRAC_CTX_SECOND_BUFFER_BYTE);
                MEM_W32(info + ATRAC_CTX_SECOND_BUFFER, UINT32_MAX);
            }
            if (!v->addr || !sr_guest_span_readable(v->addr, v->left)) {
                hle_unmodelled_stop("__sceSasCore", "unreadable SAS ATRAC buffer");
                return 0;
            }
            uint32_t n = a->bytesPerFrame - v->filled;
            if (n > v->left) n = v->left;
            for (uint32_t i = 0; i < n; i++) a->host_frame[v->filled++] = MEM_R8(v->addr + i);
            v->addr += n;
            v->left -= n;
        }
        v->filled = 0;
        if (atrac_decode_to_host(a, NULL) < 0) {
            atrac_report_decode_failure(a);
            return 0;
        }
        *count = atrac_samples_per_frame(a);
        *pos = first ? (a->at3FactDelay + atrac_decoder_delay(a) - 1u) % (uint32_t)*count : 0;
    }
    *sample = a->host_pcm[*pos];
    return 1;
}

static void atrac_ctx_clear(uint32_t addr) {
    for (uint32_t off = 0; off < ATRAC_CTX_SIZE; off += 4u) MEM_W32(addr + off, 0u);
}
/* The check and read-back before a call (above). Returns 0 when the game wrote the state byte;
 * the run has stopped by name then, and nothing of the ID has changed. */
static int atrac_ctx_pull(Atrac *a, uint32_t id) {
    const uint32_t info = a->ctxAddr + ATRAC_CTX_INFO;
    const uint32_t state = MEM_R8(info + ATRAC_CTX_STATE);
    const uint32_t held = atrac_ctx_state(a);
    if (state != held) {
        (void)hle_unmodelled_stop(hle_import_name(sr_last_nid), "ID %u: the context's state is "
                                  "0x%x where the runtime holds 0x%x; honouring a state the game "
                                  "writes is unmeasured", id, state, held);
        return 0;
    }
    const int loops = (int)MEM_R32(info + ATRAC_CTX_LOOP_NUM);
    if (loops != a->loopNum) atrac_set_loops(a, loops);
    return 1;
}
static Atrac *atrac_of(uint32_t id) {
    Atrac *a = id < 8 && s_atrac[id].used ? &s_atrac[id] : 0;
    if (a && a->ctxAddr && !atrac_ctx_pull(a, id)) return 0;
    return a;
}
/* A new program (sceKernelLoadExec) starts with an empty user partition and restarts UIDs, so
 * the old table's UID may name one of the new program's blocks: forget it, and every live ID's
 * context address with it (hle_utility.c, and the selftest's partition reset in hle.c). */
void hle_atrac_context_reset(void) {
    s_atrac_ctx_uid = 0u;
    for (unsigned i = 0; i < 8u; i++) s_atrac[i].ctxAddr = s_atrac[i].sasToken = 0u;
}
/* The calls that change an ID's state publish it to its context before they return: the ID is
 * their first argument, read before the call's work. */
static uint32_t atrac_published(uint32_t id, uint32_t ret) {
    if (ret && atrac_sas_state(id)) return ret;
    if (id < 8u && s_atrac[id].used) atrac_ctx_push(&s_atrac[id]);
    return ret;
}
/* _sceAtracGetContextAddress(id): the context's guest address. An ID that is not in use is
 * refused with ATRAC_ERROR_NO_ATRACID, the code every call returned before the context existed;
 * PPSSPP returns 0 there instead (UNMEASURED). On a PSP the contexts are part of the library
 * module's data, so the call cannot fail for lack of memory; when the runtime's partition cannot
 * hold them, no PSP result fits and the run stops by name (ATRAC_CONTEXT_NO_MEMORY). */
static uint32_t h_AtracGetContextAddress(CpuState *s) {
    const uint32_t id = A0;
    Atrac *a = atrac_of(id);
    if (!a) return ATRAC_ERROR_NO_ATRACID;
    if (!a->ctxAddr) {
        uint32_t table = s_atrac_ctx_uid ? block_addr(s_atrac_ctx_uid) : 0u;
        if (!table) {
            /* No table yet, or a new program (sceKernelLoadExec) emptied the partition and
             * hle_atrac_context_reset forgot the old table's UID: allocate one. */
            const uint32_t uid = alloc_block(8u * ATRAC_CTX_SIZE);
            table = uid != 0xFFFFFFFFu ? block_addr(uid) : 0u;
            if (!table)
                return hle_unmodelled_stop(hle_import_name(sr_last_nid), "ATRAC_CONTEXT_NO_MEMORY: "
                                           "ID %u: the user partition cannot hold the 0x%x bytes "
                                           "of ATRAC contexts", id, 8u * ATRAC_CTX_SIZE);
            s_atrac_ctx_uid = uid;
            for (uint32_t i = 0; i < 8u; i++) {
                s_atrac[i].ctxAddr = 0u;
                atrac_ctx_clear(table + i * ATRAC_CTX_SIZE);
            }
        }
        a->ctxAddr = table + id * ATRAC_CTX_SIZE;
        atrac_ctx_clear(a->ctxAddr);
    }
    atrac_ctx_push(a);
    return a->ctxAddr;
}
/* Shared body of the calls that configure an existing ID. A MOut call on a
 * track that is not mono returns NOT_MONO; the public reference keeps the
 * data in that case, but its stereo-to-mono output is not modelled here, so
 * the HLE refuses before touching the context. */
static uint32_t atrac_set_existing_body(uint32_t id, uint32_t buf, uint32_t readSize,
                                        uint32_t bufSize, int mono, const char *call) {
    Atrac *a = atrac_sas_state(id) ? &s_atrac[id] : atrac_of(id);
    if (!a) return ATRAC_ERROR_BAD_ATRACID;
    if (readSize > bufSize) return ATRAC_ERROR_INCORRECT_READ_SIZE;
    if (!buf || readSize < ATRAC_FIRST_PIECE_MIN || !sr_guest_span_readable(buf, bufSize) || atrac_piece_too_short(buf, readSize))
        return ATRAC_ERROR_SIZE_TOO_SMALL;
    /* A track of the other codec.  MEASURED for an ATRAC3 track on an ATRAC3+ ID (PSP-AT3-004); PSPAutotests
     * tests/audio/atrac/setdata.expected (49ed32cd, recorded on a PSP) has an ATRAC3+ track on an ATRAC3 ID. */
    const uint32_t codec = atrac_riff_codec(buf, readSize);
    if (codec && codec != a->codecType) return ATRAC_ERROR_WRONG_CODECTYPE;
    uint32_t refusal = 0;
    if (mono) {
        int channels = atrac_riff_channels(a->codecType, buf, readSize, &refusal);
        if (channels < 0) return refusal ? refusal : ATRAC_ERROR_UNKNOWN_FORMAT;
        if (channels != 1) return ATRAC_ERROR_NOT_MONO;
    }
    if (!atrac_set_track(a, buf, readSize, bufSize, &refusal))
        return refusal ? refusal : ATRAC_ERROR_UNKNOWN_FORMAT;
    a->outputChannels = mono ? 1 : 2;
    atrac_ensure_decoder(a);
    atrac_prime_new_stream(a);
    if (a->codecType == ATRAC_CODEC_AT3 && !a->dec_at3)
        return ATRAC_ERROR_UNKNOWN_FORMAT;
    atrac_log_setdata(a, call);
    return 0;
}
static uint32_t atrac_set_existing(uint32_t id, uint32_t buf, uint32_t readSize,
                                   uint32_t bufSize, int mono, const char *call) {
    uint32_t ret = atrac_set_existing_body(id, buf, readSize, bufSize, mono, call);
    /* Maintainer report, boot 462: a refused sample count rewinds the previous track. SAS and
     * streaming are inferred. Leave SAS alone and request overwritten ring bytes again. */
    if (ret == ATRAC_ERROR_BAD_CODEC_PARAMS && !atrac_sas_state(id)) {
        Atrac *a = &s_atrac[id];
        if (a->codecType == ATRAC_CODEC_AT3 && a->bufferState) {
            a->posSample = 0;
            (void)atrac_reset_decoder(a);
            atrac_restart_warm_up(a);
            a->at3FirstFramePending = 1;
            if (atrac_streamed_state(a)) {
                uint32_t from = atrac_frame_offset(a, atrac_warm_frame(a, 0));
                if (a->bufferHeaderSize && !a->streamWraps && a->size <= atrac_stream_buffer_end(a) &&
                    from < a->size) {
                    a->bufferPos = from;
                    a->bufferValidBytes = a->size - from;
                } else {
                    a->size = from;
                    a->bufferPos = a->bufferValidBytes = a->bufferHeaderSize = 0;
                }
                a->streamWraps = 0;
                a->streamLoops = a->loopNum;
                (void)atrac_stream_window_init(a);
            }
        }
    }
    return atrac_log_set_refusal(ret, call, buf, readSize, bufSize);
}
/* sceAtracSetDataAndGetID(buf, bufSize) */
static uint32_t h_AtracSetDataAndGetID(CpuState *s) {
    return atrac_set_new(A0, A1, A1, 0, "SetDataAndGetID");
}
/* sceAtracSetHalfwayBufferAndGetID(buf, readSize, bufSize) */
static uint32_t h_AtracSetHalfwayBufferAndGetID(CpuState *s) {
    return atrac_set_new(A0, A1, A2, 0, "SetHalfwayBufferAndGetID");
}
/* sceAtracSetMOutDataAndGetID(buf, bufSize) */
static uint32_t h_AtracSetMOutDataAndGetID(CpuState *s) {
    return atrac_set_new(A0, A1, A1, 1, "SetMOutDataAndGetID");
}
/* sceAtracSetMOutHalfwayBufferAndGetID(buf, readSize, bufSize) */
static uint32_t h_AtracSetMOutHalfwayBufferAndGetID(CpuState *s) {
    return atrac_set_new(A0, A1, A2, 1, "SetMOutHalfwayBufferAndGetID");
}
/* sceAtracSetData(id, buf, bufSize) */
static uint32_t h_AtracSetData(CpuState *s) {
    return atrac_published(A0, atrac_set_existing(A0, A1, A2, A2, 0, "SetData"));
}
/* sceAtracSetHalfwayBuffer(id, buf, readSize, bufSize) */
static uint32_t h_AtracSetHalfwayBuffer(CpuState *s) {
    return atrac_published(A0, atrac_set_existing(A0, A1, A2, A3, 0, "SetHalfwayBuffer"));
}
/* sceAtracSetMOutData(id, buf, bufSize) */
static uint32_t h_AtracSetMOutData(CpuState *s) {
    return atrac_published(A0, atrac_set_existing(A0, A1, A2, A2, 1, "SetMOutData"));
}
/* sceAtracSetMOutHalfwayBuffer(id, buf, readSize, bufSize) */
static uint32_t h_AtracSetMOutHalfwayBuffer(CpuState *s) {
    return atrac_published(A0, atrac_set_existing(A0, A1, A2, A3, 1, "SetMOutHalfwayBuffer"));
}
/* sceAtracSetAA3DataAndGetID(buf, bufSize, fileSize, metadataSizeAddr) and
 * sceAtracSetAA3HalfwayBufferAndGetID(buf, readSize, bufSize, fileSize) take
 * an OMA/AA3 file: an ID3-style tag whose magic is "ea3", then an "EA3" header
 * whose codec byte and parameters name the codec, frame size and channels.
 * The header checks and their error codes below follow the public PPSSPP
 * reference (GPL-2.0-or-later, Core/Util/AtracTrack.cpp AnalyzeAA3Track);
 * none of them is measured on a PSP (UNMEASURED). This runtime parses RIFF
 * only: the AA3 frame layout, the codec parameters (the decoder extradata
 * comes from the RIFF fmt chunk today) and the metadata-size output are not
 * modelled, so a well-formed AA3 header fails closed with
 * ATRAC_ERROR_UNKNOWN_FORMAT and an ATRAC_AA3_UNSUPPORTED stderr line instead
 * of a made-up context. No ID is allocated and metadataSizeAddr is not
 * written. Until the AA3 parser exists, a title that streams AA3 stays
 * silent and visibly so. */
#define ATRAC_ERROR_AA3_INVALID_DATA 0x80631003u
#define ATRAC_ERROR_AA3_SIZE_TOO_SMALL 0x80631004u
static uint32_t atrac_aa3_refusal(uint32_t buf, uint32_t readSize, uint32_t bufSize,
                                  uint32_t fileSize, const char *call) {
    if (readSize > bufSize) return ATRAC_ERROR_INCORRECT_READ_SIZE;
    if (readSize < 10u || !sr_guest_span_readable(buf, readSize))
        return ATRAC_ERROR_AA3_SIZE_TOO_SMALL;
    if (MEM_R8(buf) != 'e' || MEM_R8(buf + 1u) != 'a' || MEM_R8(buf + 2u) != '3')
        return ATRAC_ERROR_AA3_INVALID_DATA;
    uint32_t tag = (uint32_t)MEM_R8(buf + 9u) | ((uint32_t)MEM_R8(buf + 8u) << 7) |
                   ((uint32_t)MEM_R8(buf + 7u) << 14) | ((uint32_t)MEM_R8(buf + 6u) << 21);
    if ((uint64_t)readSize < (uint64_t)tag + 46u)
        return ATRAC_ERROR_AA3_SIZE_TOO_SMALL;
    uint32_t ea3 = buf + 10u + tag;
    if (MEM_R8(ea3) != 'E' || MEM_R8(ea3 + 1u) != 'A' || MEM_R8(ea3 + 2u) != '3')
        return ATRAC_ERROR_AA3_INVALID_DATA;
    uint32_t codec = MEM_R8(ea3 + 32u);
    if (codec != 0u && codec != 1u)
        return ATRAC_ERROR_AA3_INVALID_DATA;
    if (s_atrac_aa3_named && !atrac_log_on()) return ATRAC_ERROR_UNKNOWN_FORMAT;
    s_atrac_aa3_named = 1;
    fprintf(stderr,
            "ATRAC_AA3_UNSUPPORTED: %s buf=0x%08x readSize=%u bufSize=%u fileSize=%u "
            "codec byte %u: the OMA/AA3 container is not modelled; refused with "
            "ATRAC_ERROR_UNKNOWN_FORMAT.\n",
            call, buf, readSize, bufSize, fileSize, codec);
    return ATRAC_ERROR_UNKNOWN_FORMAT;
}
static uint32_t atrac_aa3_refuse(uint32_t buf, uint32_t readSize, uint32_t bufSize,
                                 uint32_t fileSize, const char *call) {
    const uint32_t ret = atrac_aa3_refusal(buf, readSize, bufSize, fileSize, call);
    /* A well-formed track has named itself above. */
    return ret == ATRAC_ERROR_UNKNOWN_FORMAT ? ret : atrac_log_set_refusal(ret, call, buf, readSize, bufSize);
}
static uint32_t h_AtracSetAA3DataAndGetID(CpuState *s) {
    return atrac_aa3_refuse(A0, A1, A1, A2, "SetAA3DataAndGetID");
}
static uint32_t h_AtracSetAA3HalfwayBufferAndGetID(CpuState *s) {
    return atrac_aa3_refuse(A0, A1, A2, A3, "SetAA3HalfwayBufferAndGetID");
}
static uint32_t h_AtracReleaseAtracID(CpuState *s) {
    if (atrac_sas_state(A0)) return ATRAC_ERROR_BAD_ATRACID;
    Atrac *a = A0 < 8 && s_atrac[A0].used ? &s_atrac[A0] : NULL;
    /* sasstream releases the ID after the guest writes NO_DATA. */
    if (a && !(a->sasToken && a->ctxAddr && MEM_R8(a->ctxAddr + ATRAC_CTX_INFO + ATRAC_CTX_STATE) == 1))
        a = atrac_of(A0);
    if (!a) return ATRAC_ERROR_BAD_ATRACID;
    atrac_release_decoder(a);
    atrac_stream_window_free(a);
    /* The context goes with the ID: cleared, and the next owner of the slot asks again. */
    if (a->ctxAddr) atrac_ctx_clear(a->ctxAddr);
    a->ctxAddr = 0u;
    a->used = 0;
    return 0;
}
#ifdef SR_HLE_THREAD_SELFTEST
/* Streamed-ring geometry probe for the #32 wrap regression. No PSP API
 * exposes the ring's internal read cursor, and the defect is precisely that
 * the cursor leaves the frame grid after a wrap -- so the regression needs to
 * see the cursor to assert the invariant. Test builds only; reads state, never
 * changes it (no context read-back, unlike atrac_of). */
int sr_hle_test_atrac_ring(uint32_t id, uint32_t *pos, uint32_t *base,
                           uint32_t *end, uint32_t *frame, uint32_t *valid) {
    if (id >= 8u || !s_atrac[id].used) return 0;
    const Atrac *a = &s_atrac[id];
    if (pos) *pos = a->bufferPos;
    if (base) *base = atrac_stream_buffer_base(a);
    if (end) *end = atrac_stream_buffer_end(a);
    if (frame) *frame = a->bytesPerFrame;
    if (valid) *valid = a->bufferValidBytes;
    return 1;
}
/* Retained second-buffer probe for the TD-24 batch 4 regression. Test builds
 * only; reads state, never changes it (no context read-back, unlike atrac_of). */
int sr_hle_test_atrac_second_buffer(uint32_t id, uint32_t *addr, uint32_t *size) {
    if (id >= 8u || !s_atrac[id].used) return 0;
    const Atrac *a = &s_atrac[id];
    if (addr) *addr = a->secondBuf;
    if (size) *size = a->secondBufSize;
    return 1;
}
#endif
/* Decode the next frame through its codec-specific bridge into guest `out`,
 * dropping its first `skip` samples. *samples_out is the decoder frame length;
 * (frame - skip) samples are written. Returns
 *   1  frame decoded and written (channels*(samplesPerFrame-skip) interleaved s16),
 *   0  no frame available right now (streamed ring empty or frame not yet fed),
 *  -1  permanent failure (no decoder, or the frame failed to decode).
 * A -1 is a visible gap: the caller returns an error code instead of
 * fabricating PCM (no fake audio). */
/* The channels sceAtracDecodeData writes. A track set by a MOut call (mono tracks only here)
 * is written mono; every other call's track is written as stereo, a mono track's samples on
 * both channels. PPSSPP-derived, not PSP-measured: hrydgard/ppsspp
 * 22ceb12c0afa96a801a48feb4f9f69bcbb986d19 (GPL-2.0-or-later), Core/HLE/sceAtrac.cpp: every
 * SetData / SetHalfwayBuffer form passes 2 output channels and only the sceAtracSetMOut* forms
 * pass 1; Core/HLE/AtracCtx2.cpp (Atrac2::SetData, Atrac2::DecodeInternal) decodes to that
 * count, and Core/HW/Atrac3Standalone.cpp (Atrac3Audio::Decode) writes a mono frame's samples
 * to both channels. The first such decode is logged once per run. Writing a mono track mono
 * hands a game that plays the buffer as stereo half the samples it expects: the voice sounds
 * an octave high at twice the speed.  Mega Man: Maverick Hunter X (ULUS10068) imports only
 * sceAtracSetDataAndGetID and carries hundreds of mono ATRAC3plus tracks beside its stereo music. */
static int atrac_output_channels(const Atrac *a) {
    return a->outputChannels == 1 && a->channels == 1 ? 1 : (a->channels == 1 ? 2 : a->channels);
}
/* How long sceAtracDecodeData keeps its caller waiting after a call that returned samples.
 * MEASURED on a PSP-3000 (6.61, probe at3-decode, two boots, 48 calls): a plain AT3 track,
 * 2 channels, 304-byte frames, 1024 samples a call, takes 1,152-1,203 us (median 1,177) and a
 * lower-priority peer runs for about 1 ms of it, as during a 1 ms sceKernelDelayThread; the
 * buffer-empty call (0x80630023) returns in 7 us. An ATRAC3+ track, 2 channels, 744-byte frames,
 * 2048 samples a call, takes 2,964-3,113 us (median 3,055 over 8 calls, one boot) with the peer
 * running for about 3 ms of it; its buffer-empty call returns in 8 us. Every other codec and
 * frame size is UNMEASURED and keeps returning at once, as before. */
static uint32_t s_atrac_last_block_us;
static uint32_t atrac_decode_block_us_for(uint32_t codec, int channels, uint32_t bytes_per_frame) {
    if (codec == ATRAC_CODEC_AT3 && channels == 2 && bytes_per_frame == 304u) return 1177u;
    if (codec == ATRAC_CODEC_AT3PLUS && channels == 2 && bytes_per_frame == 744u) return 3055u;
    return 0u;
}
static uint32_t atrac_measured_decode_block_us(const Atrac *a) {
    return atrac_decode_block_us_for(a->codecType, a->channels, a->bytesPerFrame);
}
#ifdef SR_HLE_THREAD_SELFTEST
uint32_t sr_hle_test_atrac_last_block_us(void) { return s_atrac_last_block_us; }
uint32_t sr_hle_test_atrac_block_us_for(uint32_t codec, int channels, uint32_t bytes_per_frame) {
    return atrac_decode_block_us_for(codec, channels, bytes_per_frame);
}
unsigned sr_hle_test_atrac_prime_decodes(int reset) {
    unsigned n = s_atrac_prime_decodes;
    if (reset) s_atrac_prime_decodes = 0u;
    return n;
}
#endif
static int atrac_decode_frame(Atrac *a, uint32_t out, int skip, int *samples_out) {
    uint32_t src;
    int streamed = atrac_streamed_state(a);
    if (samples_out) *samples_out = 0;
    if (skip < 0 || skip >= atrac_samples_per_frame(a)) return -1;
    if (a->bytesPerFrame == 0u) return 0;   /* ring not sized yet (streaming refill) */
    const int warm = atrac_warm_up(a);
    if (warm <= 0) return warm;
    if (streamed) {
        if (a->bufferValidBytes < a->bytesPerFrame) return 0;
        if (!a->streamWindow || a->streamWindowQueued < a->bytesPerFrame)
            return -1;
        src = a->buf + a->bufferPos;
    } else {
        /* ALL_DATA_LOADED / HALFWAY_BUFFER: linear buffer, frame by posSample. */
        uint32_t off = atrac_file_offset_by_sample(a, a->posSample);
        if (a->size < a->bytesPerFrame || off > a->size - a->bytesPerFrame)
            return 0;   /* fed bytes do not reach this frame yet */
        src = a->buf + off;
    }
    if ((!a->dec && !a->dec_at3) || !a->host_frame || !a->host_pcm) return -1;
    if (a->bytesPerFrame > (uint32_t)a->host_frame_cap) return -1;
    if (streamed) {
        if (!atrac_stream_window_peek(a, a->host_frame, a->bytesPerFrame))
            return -1;
    } else {
        if (!sr_guest_span_readable(src, a->bytesPerFrame)) return -1;
        for (uint32_t i = 0u; i < a->bytesPerFrame; i++)
            a->host_frame[i] = (uint8_t)MEM_R8(src + i);
    }
    int n = 0;
    const int ret = atrac_decode_to_host(a, &n);
    if (ret < 0) {
        /* Keep the offset with the codec error: a streamed-ring frame can be
         * pointed at incorrectly and a frame decoder genuinely cannot handle
         * may produce the same error; only the offset distinguishes them (#32). */
        if (atrac_log_on())
            fprintf(stderr, "ATRAC_DECODE: frame decode failed ret=%d n=%d src=0x%08x pos=%u base=%u end=%u frame=%u\n",
                    ret, n, src, a->bufferPos, atrac_stream_buffer_base(a),
                    atrac_stream_buffer_end(a), a->bytesPerFrame);
        atrac_report_decode_failure(a);
        return -1;
    }
    /* Whole-span preflight before the bulk guest write (AGENTS.md guest-memory
     * hardening): the complete outputChannels*kept*2 writable span must be valid,
     * and a rejected output address must not leave partial PCM behind. */
    int kept = n - skip;
    /* The last call returns what is left of the track, and writes no more than that: a game may have
     * given the sound a buffer of just its size.  (What a PSP leaves behind the returned samples is
     * not measured.) */
    if (atrac_counts_output(a) && kept > a->endSample - a->posSample) kept = a->endSample - a->posSample;
    const int out_ch = atrac_output_channels(a);
    const int16_t *pcm = a->host_pcm + skip * a->channels;
    if (out && !sr_guest_span_writable(out, (uint32_t)kept * (uint32_t)out_ch * 2u))
        return -1;
    /* host_pcm is already interleaved channels*n s16 (PR-A contract). A mono track set
     * without a MOut call is written as stereo, each sample on both channels
     * (atrac_output_channels). */
    if (out) {
        if (out_ch == a->channels) {
            for (int i = 0; i < kept * a->channels; i++)
                MEM_W16(out + (uint32_t)i * 2u, (uint16_t)pcm[i]);
        } else {
            static int noted;
            if (!noted) {
                noted = 1;
                fprintf(stderr, "HLE: PPSSPP-derived, not PSP-measured: sceAtracDecodeData writes "
                                "mono ID %u as stereo, each sample on both channels (hrydgard/ppsspp "
                                "22ceb12c0afa, Core/HLE/AtracCtx2.cpp, Core/HW/Atrac3Standalone.cpp)\n",
                        (unsigned)(a - s_atrac));
            }
            for (int i = 0; i < kept; i++) {
                MEM_W16(out + (uint32_t)i * 4u, (uint16_t)pcm[i]);
                MEM_W16(out + (uint32_t)i * 4u + 2u, (uint16_t)pcm[i]);
            }
        }
    }
    if (audio_stat_on()) {
        int pk = 0;
        for (int i = 0; i < kept * a->channels; i++) {
            int v = pcm[i];
            if (v < 0) v = -v;
            if (v > pk) pk = v;
        }
        g_atrac_frames++;
        if (pk) g_atrac_frames_nonzero++;
        if (pk > g_atrac_peak) g_atrac_peak = pk;
        audio_note_atrac_out(out);
    }
    if (samples_out) *samples_out = n;
    return 1;
}

/* The short read must be recoverable through AddStreamData. A ring uses the
 * refill offset it exposes to the guest, including a reread after a loop rewind.
 * A halfway buffer uses the missing frame's own file offset. */
static int atrac_missing_frame_can_refill(const Atrac *a) {
    if (atrac_streamed_state(a)) {
        uint32_t writable, read_offset;
        atrac_calculate_stream_info(a, NULL, &writable, &read_offset);
        return writable != 0u && read_offset < a->fileSize &&
               a->bufferValidBytes < a->bytesPerFrame &&
               a->bytesPerFrame - a->bufferValidBytes <= a->fileSize - read_offset;
    }
    if (a->bufferState != ATRAC_STATE_HALFWAY_BUFFER || a->size >= a->fileSize ||
        a->fileSize < a->bytesPerFrame)
        return 0;
    return atrac_file_offset_by_sample(a, a->posSample) <= a->fileSize - a->bytesPerFrame;
}

static uint32_t atrac_decode_data(CpuState *s) {
    /* a0=id, a1=outSamples, a2=*decodedSamples, a3=*finishFlag, t0=*remainFrames. */
    s_atrac_last_block_us = 0u;
    Atrac *a = atrac_of(A0); if (!a) return ATRAC_ERROR_BAD_ATRACID;
    /* MEASURED on a PSP-3000 (#1096, `at3-decode`): the DecodeData after a
     * refused sceAtracSetData (fact delay 2048) returns 0x80630010. The
     * context holds no data, so a context that never received a track reports
     * the same. The output words were not recorded and are left untouched. The
     * measurement is plain AT3; ATRAC3+ follows the same context state here,
     * UNMEASURED. */
    if (a->bufferState == 0) return ATRAC_ERROR_NO_DATA;
    /* A track with no frame size is classed ALL_DATA_LOADED by atrac_set_track. Decoding it is not
     * defined: there is no frame to hand the decoder. The call stops the run by name instead of
     * reporting 0 samples as success (#322). */
    if (atrac_no_frame_size(a)) return HLE_KERNEL_ERROR_NOT_IMPLEMENTED;   /* stopped */
    uint32_t out = A1, decAddr = A2, finAddr = A3, remAddr = stack_arg(s, 0);
    int n = 0, finished = 0;
    /* Past the end of a track that does not loop, the call is refused and nothing is decoded:
     * 0x80630024 with 0 samples and end flag 1 on every such call, and the remaining-frames output
     * is left as the caller set it.  MEASURED for ATRAC3, in memory and streamed (PSP-AT3-004).
     * PSP-recorded for ATRAC3+, streamed, halfway and after its last loop: pspautotests 49ed32cd,
     * tests/audio/atrac/stream.expected, whose remaining frames read as after the call before. */
    if (atrac_track_ended(a)) {
        if (decAddr) MEM_W32(decAddr, 0u);
        if (finAddr) MEM_W32(finAddr, 1u);
        return ATRAC_ERROR_DECODE_DATA_AFTER_END;
    }
    /* Streamed music that loops in the middle of its file does not start without its second buffer: the call
     * writes nothing and changes nothing.  MEASURED for ATRAC3 with one loop to go (PSP-AT3-004, s-loop);
     * ATRAC3+ follows, INFERRED.  With no loop to go it is not measured, and plays. */
    if (a->bufferState == ATRAC_STATE_STREAMED_LOOP_TRAILER && !a->secondBuf && a->loopNum != 0) {
        static int noted;
        if (!noted) {
            noted = 1;
            fprintf(stderr, "HLE: ATRAC_SECOND_BUFFER_MISSING: ID %u loops in the middle of its file and has no "
                            "second buffer: sceAtracDecodeData -> 0x%08x, as on a PSP\n",
                    (unsigned)(a - s_atrac), ATRAC_ERROR_SECOND_BUFFER_NEEDED);
        }
        return ATRAC_ERROR_SECOND_BUFFER_NEEDED;
    }
    const uint32_t spf = (uint32_t)atrac_samples_per_frame(a);
    if (atrac_loop_after_end(a)) atrac_rewind_after_end(a);
    const uint32_t file_sample = atrac_file_sample(a, a->posSample);
    const int first_call = a->at3FirstFramePending;
    int played_to = 0;
    /* The part of the frame before the sample to play: the lead-in, a seek or a loop start. */
    const int skip = a->leadSamples ? (int)(file_sample % spf) : 0;
    int decoded_samples = 0;
    int st = atrac_decode_frame(a, out, skip, &decoded_samples);
    if (st < 0) {
        if (a->internalError) {
            atrac_report_decode_failure(a);
            if (decAddr) MEM_W32(decAddr, 0u);
            if (finAddr) MEM_W32(finAddr, 0u);
            return ATRAC_ERROR_API_FAIL;
        }
        /* Honest gap: this track cannot produce PCM in this build (unsupported
         * codec, decoder allocation failure, or a frame that failed to decode).
         * Report the failure rather than fabricate silence. */
        if (decAddr) MEM_W32(decAddr, 0u);
        if (finAddr) MEM_W32(finAddr, 1u);
        if (remAddr) MEM_W32(remAddr, 0u);
        atrac_report_decode_failure(a);
        return ATRAC_ERROR_UNKNOWN_FORMAT;
    }
    if (st == 0 && a->codecType == ATRAC_CODEC_AT3 && !a->dataOverrun &&
        !(atrac_streamed_state(a) && a->size < a->fileSize) && !atrac_missing_frame_can_refill(a)) {
        /* No frame is left and none can be fed: past the end, not 0 samples for ever (#5432). */
        atrac_end_early(a);
        if (decAddr) MEM_W32(decAddr, 0u);
        if (finAddr) MEM_W32(finAddr, 0u);
        if (remAddr) MEM_W32(remAddr, atrac_remaining_frames(a));
        return ATRAC_ERROR_DECODE_DATA_AFTER_END;
    }
    if (st == 0 && a->codecType == ATRAC_CODEC_AT3) {
        /* MEASURED on a PSP-3000 (#1096; tests/fixtures/psp_oracle/README.md
         * `at3-decode`): once the buffered frames of a streamed AT3 track are
         * used up and file data remains to be added, DecodeData returns
         * 0x80630023 with 0 samples and end flag 0, and leaves the remaining-frames
         * output as the caller set it (the probe pre-set -1 and read -1 back).
         * Nothing is consumed, so sceAtracAddStreamData resumes decoding.
         * PSP-recorded too for a file whose data chunk claims more frames than the buffer
         * holds (pspautotests 49ed32cd, tests/audio/atrac/c0mono.expected). */
        if (decAddr) MEM_W32(decAddr, 0u);
        if (finAddr) MEM_W32(finAddr, 0u);
        return ATRAC_ERROR_BUFFER_IS_EMPTY;
    }
    if (st == 0 && a->codecType == ATRAC_CODEC_AT3PLUS) {
        /* A data chunk that claims more than the file holds keeps asking for data, as ATRAC3 does
         * above; for ATRAC3+ INFERRED from that record.  So does one whose RIFF size is too small, after
         * the last frame that is there, as it did before those frames were played (#5930). */
        if (!a->dataOverrun && !a->riffTooSmall && !atrac_missing_frame_can_refill(a)) {
            return hle_unmodelled_stop(hle_import_name(sr_last_nid),
                                       "ATRAC3PLUS_FRAME_NOT_REFILLABLE: ID %u cannot supply "
                                       "a complete next frame in buffer state %d",
                                       (unsigned)(a - s_atrac), a->bufferState);
        }
        /* Derived-translated, PPSSPP-derived, not PSP-measured (#2875).
         * hrydgard/ppsspp 3bc60270eae3069f13dfbfdb7292a7e1375de6f6 (GPL-2.0-or-later):
         * Core/HLE/AtracCtx2.cpp Atrac2::DecodeInternal / DecodeData refuse a missing
         * ring or halfway frame while the file can supply it. Core/HLE/sceAtrac.cpp
         * sceAtracDecodeData writes zero samples and finish 0, leaves remain alone,
         * and takes no decode delay. The existing Nakagawa buffer accounting stays intact. */
        static int noted;
        if (!noted) {
            noted = 1;
            fprintf(stderr, "HLE: PPSSPP-derived, not PSP-measured: sceAtracDecodeData on "
                            "ATRAC3+ ID %u needs a refill (0x%08x)\n",
                    (unsigned)(a - s_atrac), ATRAC_ERROR_BUFFER_IS_EMPTY);
        }
        if (decAddr) MEM_W32(decAddr, 0u);
        if (finAddr) MEM_W32(finAddr, 0u);
        return ATRAC_ERROR_BUFFER_IS_EMPTY;
    }
    if (st > 0) {
        n = decoded_samples - skip;
        if (a->at3FirstFramePending) a->at3SkipApplied = skip;
        a->at3FirstFramePending = 0;
        if (atrac_streamed_state(a)) atrac_consume_frame(a);
        if (atrac_counts_output(a)) {
            /* The call that reaches the end returns the rest of the track, also when the track then
             * loops (stream.expected: 61 samples; #3703 for a play-once ATRAC3 track). */
            const int pos = first_call ? 0 : a->posSample;
            if (n > a->endSample - pos) n = a->endSample - pos;
            a->posSample = pos + n;
            a->at3SkipApplied = 0;
        } else {   /* the start is not known: the position stays the decoder's */
            a->posSample += decoded_samples;
        }
        if ((a->leadSamples || a->codecType == ATRAC_CODEC_AT3) &&
            a->posSample - a->at3SkipApplied < a->endSample && atrac_data_used_up(a))
            atrac_end_early(a);
        if (a->streamLoops != a->loopNum && a->posSample > a->loopEndSample)
            atrac_refit_ring(a);
        played_to = a->posSample;
        /* The loop end rewinds only while loops remain (loopNum != 0), in every buffer state, so
         * a play-once track with a loop chunk reaches its end and a looped linear track does
         * not play its trailer. PPSSPP-derived, not PSP-measured: hrydgard/ppsspp
         * 3bc60270eae3069f13dfbfdb7292a7e1375de6f6, Core/HLE/AtracCtx2.cpp
         * Atrac2::DecodeInternal rewinds when loopEnd != 0 && loopNum != 0 && decodePos >
         * loopEnd, whatever the state. */
        if (a->loopNum != 0 && a->loopEndSample > 0 && a->posSample > a->loopEndSample) {
            static int noted;
            if (!noted) {
                noted = 1;
                fprintf(stderr, "HLE: PPSSPP-derived, not PSP-measured: sceAtracDecodeData "
                                "rewinds ID %u at its loop end while loopNum != 0\n",
                        (unsigned)(a - s_atrac));
            }
            a->posSample = a->loopStartSample >= 0 ? a->loopStartSample : 0;
            if (a->loopNum > 0) a->loopNum--;
            (void)atrac_reset_decoder(a);   /* loop rewind: no cross-frame leak */
        } else if (a->posSample >= a->endSample) {
            if (a->loopNum == 0) finished = 1;
            else {
                a->posSample = a->loopStartSample >= 0 ? a->loopStartSample : 0;
                if (a->loopNum > 0) a->loopNum--;
                (void)atrac_reset_decoder(a);
            }
        }
    }
    if (st > 0 && a->leadSamples && !finished && a->posSample != played_to) {
        a->posSample = atrac_loop_start(a);
        atrac_loop_rewound(a);
    }
    if (decAddr) MEM_W32(decAddr, (uint32_t)n);
    if (finAddr) MEM_W32(finAddr, (uint32_t)finished);
    if (remAddr) MEM_W32(remAddr, atrac_remaining_frames(a));
    if (atrac_log_on()) {
        static uint32_t call;
        call++;
        if (call <= 16u || (call & (call - 1u)) == 0u)
            fprintf(stderr, "ATRAC_DECODE: id=%u call=%u posSample=%d endSample=%d decoded=%d finished=%d state=%d avail=%u out=0x%08x out0=%04x out1=%04x out2=%04x out3=%04x\n",
                    A0, call, a->posSample, a->endSample, n, finished, a->bufferState, a->bufferValidBytes, out,
                    out ? MEM_R16(out + 0u) : 0, out ? MEM_R16(out + 2u) : 0,
                    out ? MEM_R16(out + 4u) : 0, out ? MEM_R16(out + 6u) : 0);
    }
    /* The decode takes time on the PSP and its caller gives up the CPU meanwhile, so threads of
     * the same priority run during it (#1296: HST's audio-output thread starved behind its
     * ATRAC decode threads when this returned at once). */
    const uint32_t block_us = st > 0 ? atrac_measured_decode_block_us(a) : 0u;
    s_atrac_last_block_us = block_us;
    if (block_us) sched_delay_parked(block_us, SR_PARK_ATRAC, A0, 0u);
    return 0;
}
static uint32_t h_AtracDecodeData(CpuState *s) {
    if (atrac_sas_state(A0)) return 0x80630040u;
    const uint32_t id = A0;
    return atrac_published(id, atrac_decode_data(s));
}
/* sceAtracGetNextSample(id, *outN): how many samples the NEXT DecodeData call
 * will produce. It must not use the generic success handler, which leaves the
 * caller's output variable untouched -- the game would read whatever was
 * already there and get a truthful-looking answer by accident or not at all.
 * It is the most frequently called stub on the boot route (4049 calls).
 *
 * No new state is needed: h_AtracDecodeData advances posSample by the
 * codec-specific samples-per-frame value only when a frame is consumed and stops at
 * endSample, so the honest answer is exactly what that path will do next.
 * Reporting anything else here would contradict the decoder's own bookkeeping. */
/* sceAtracGetMaxSample(id, *outMax): codec-specific samples per decode frame.
 * Plain AT3 is 1024 samples/channel; ATRAC3+ is 2048. */
static uint32_t h_AtracGetMaxSample(CpuState *s) {
    Atrac *a = atrac_of(A0); if (!a) return ATRAC_ERROR_BAD_ATRACID;
    if (!A1 || !sr_guest_span_writable(A1, 4u)) return 0x80000103u;   /* ILLEGAL_ADDR */
    MEM_W32(A1, (uint32_t)atrac_samples_per_frame(a));
    return 0;
}
/* sceAtracGetChannel(id, *outChannels): active audio channel count (1 = mono,
 * 2 = stereo). Public behaviour reference: the PSPSDK ATRAC3+ interface and
 * PPSSPP Core/HLE/sceAtrac.cpp. The honest answer is the parsed fmt header's
 * channel count retained on the context (a->channels); a fact-only prefix
 * that never carried a fmt chunk honestly reports 0. Errors reuse the
 * neighbouring Atrac codes. */
static uint32_t h_AtracGetChannel(CpuState *s) {
    Atrac *a = atrac_of(A0); if (!a) return ATRAC_ERROR_BAD_ATRACID;
    if (!A1 || !sr_guest_span_writable(A1, 4u)) return 0x80000103u;   /* ILLEGAL_ADDR */
    MEM_W32(A1, (uint32_t)(a->channels < 0 ? 0 : a->channels));
    return 0;
}
/* sceAtracGetOutputChannel(id, *outChannels): the channel count of the PCM DecodeData writes.
 * Public behaviour reference: the PSPSDK ATRAC3+ interface and PPSSPP Core/HLE/sceAtrac.cpp.
 * The answer is what atrac_decode_frame writes (atrac_output_channels): 1 for the mono track a
 * MOut call set, 2 otherwise, a mono track set by any other call included, so this answer and
 * the PCM stay consistent with each other. An ID with no track yet answers 0. Errors reuse the
 * neighbouring Atrac codes. */
static uint32_t h_AtracGetOutputChannel(CpuState *s) {
    Atrac *a = atrac_of(A0); if (!a) return ATRAC_ERROR_BAD_ATRACID;
    if (!A1 || !sr_guest_span_writable(A1, 4u)) return 0x80000103u;   /* ILLEGAL_ADDR */
    MEM_W32(A1, (uint32_t)(a->channels <= 0 ? 0 : atrac_output_channels(a)));
    return 0;
}
/* sceAtracGetBitrate(id, *outBitrate): stream bitrate in kbps. Public
 * behaviour reference: the PSPSDK ATRAC3+ interface and PPSSPP
 * Core/HLE/sceAtrac.cpp. The container's own declared rate is the fmt
 * nAvgBytesPerSec field the parser already retains (a->avgBytesPerSec), so
 * the honest answer is that rate converted to kilobits per second; no other
 * bitrate source exists in the track. Whether firmware derives the value
 * from this field or from blockAlign and the sample rate is UNMEASURED here.
 * Errors reuse the neighbouring Atrac codes. */
static uint32_t h_AtracGetBitrate(CpuState *s) {
    Atrac *a = atrac_of(A0); if (!a) return ATRAC_ERROR_BAD_ATRACID;
    if (!A1 || !sr_guest_span_writable(A1, 4u)) return 0x80000103u;   /* ILLEGAL_ADDR */
    MEM_W32(A1, (uint32_t)((uint64_t)a->avgBytesPerSec * 8u / 1000u));
    return 0;
}
/* Maintainer report, boot 462: a frame without sound units leaves 386. */
static uint32_t h_AtracGetInternalErrorInfo(CpuState *s) {
    Atrac *a = atrac_of(A0); if (!a) return ATRAC_ERROR_BAD_ATRACID;
    if (!A1 || !sr_guest_span_writable(A1, 4u)) return 0x80000103u;   /* ILLEGAL_ADDR */
    MEM_W32(A1, a->internalError);
    return 0;
}
/* The second buffer (#5686).  Streamed music that loops in the middle of its file needs one for what
 * follows the loop; no other track does.  PSP-recorded: hrydgard/pspautotests
 * 49ed32cd5890d3817d18d253fa7ea95b7faa8279, tests/audio/atrac/second/needed.expected,
 * getinfo.expected and setbuffer.expected (ATRAC3+; plain ATRAC3 follows, INFERRED).  An ID with no
 * track answers 0x80630010 to all three calls. */
#define ATRAC_ERROR_SECOND_BUFFER_NOT_NEEDED 0x80630022u
/* sceAtracIsSecondBufferNeeded(id): 1 for such music, also once the buffer is set, else 0. */
static uint32_t h_AtracIsSecondBufferNeeded(CpuState *s) {
    Atrac *a = atrac_of(A0); if (!a) return ATRAC_ERROR_BAD_ATRACID;
    if (a->bufferState == 0) return ATRAC_ERROR_NO_DATA;
    return a->bufferState == ATRAC_STATE_STREAMED_LOOP_TRAILER ? 1u : 0u;
}
/* sceAtracSetSecondBuffer(id, secondBuffer, secondBufferSize).  The size is checked first: three
 * frames, or what is left after the loop end when that is less, else 0x80630011.  Then a track that
 * needs no second buffer is refused with 0x80630022.  A null buffer of a sufficient size is
 * accepted; it sets no buffer here.  The stored buffer is not played from: the runtime reads what
 * follows the loop through the ring.  A buffer the guest cannot read is refused with 0x80630011,
 * UNMEASURED. */
static uint32_t atrac_set_second_buffer(CpuState *s) {
    Atrac *a = atrac_of(A0); if (!a) return ATRAC_ERROR_BAD_ATRACID;
    uint32_t buf = A1, size = A2;
    if (a->bufferState == 0) return ATRAC_ERROR_NO_DATA;
    const int needed = a->bufferState == ATRAC_STATE_STREAMED_LOOP_TRAILER;
    uint64_t least = 3u * (uint64_t)a->bytesPerFrame;
    if (needed) {
        const uint32_t from = atrac_loop_end_offset(a);
        const uint32_t left = a->fileSize > from ? a->fileSize - from : 0u;
        if (left < least) least = left;
    }
    if (size < least) return ATRAC_ERROR_SIZE_TOO_SMALL;
    if (!needed) return ATRAC_ERROR_SECOND_BUFFER_NOT_NEEDED;
    if (buf && !sr_guest_span_readable(buf, size)) return ATRAC_ERROR_SIZE_TOO_SMALL;
    a->secondBuf = buf;
    a->secondBufSize = buf ? size : 0u;
    return 0;
}
static uint32_t h_AtracSetSecondBuffer(CpuState *s) {
    const uint32_t id = A0;
    return atrac_published(id, atrac_set_second_buffer(s));
}
/* An ID without a track answers 0x80630010 to sceAtracGetNextSample, sceAtracGetRemainFrame,
 * sceAtracGetNextDecodePosition and sceAtracGetSoundSample.  MEASURED after a refused sceAtracSetData
 * (#3703, plain ATRAC3); getsoundsample.expected and getremainframe.expected record the same for two
 * of them (ATRAC3+), and the other two follow for ATRAC3+, INFERRED. */
static uint32_t h_AtracGetNextSample(CpuState *s) {
    if (atrac_sas_state(A0)) return 0x80630040u;
    Atrac *a = atrac_of(A0); if (!a) return ATRAC_ERROR_BAD_ATRACID;
    if (a->bufferState == 0) return ATRAC_ERROR_NO_DATA;
    if (!A1 || !sr_guest_span_writable(A1, 4u)) return 0x80000103u;   /* ILLEGAL_ADDR */
    if (atrac_loop_after_end(a)) {   /* the next call starts with the loop */
        const int frame = atrac_samples_per_frame(a), start = atrac_loop_start(a);
        const int left = a->endSample - start, whole = frame - (start + a->leadSamples) % frame;
        MEM_W32(A1, (uint32_t)(left < whole ? left : whole));
        return 0;
    }
    int remain = a->endSample - a->posSample;
    if (remain < 0) remain = 0;
    /* At most the rest of the frame that holds the next sample. */
    const int spf = atrac_samples_per_frame(a);
    const int room = a->leadSamples ? spf - (int)(atrac_file_sample(a, a->posSample) % (uint32_t)spf) : spf;
    if (remain > room) remain = room;
    MEM_W32(A1, (uint32_t)remain);
    return 0;
}
static uint32_t h_AtracGetRemainFrame(CpuState *s) {
    if (atrac_sas_state(A0)) return 0x80630040u;
    Atrac *a = atrac_of(A0); if (!a) return ATRAC_ERROR_BAD_ATRACID;
    if (a->bufferState == 0) return ATRAC_ERROR_NO_DATA;
    if (!A1 || !sr_guest_span_writable(A1, 4u)) return 0x80000103u;
    MEM_W32(A1, atrac_remaining_frames(a));
    return 0;
}
static uint32_t h_AtracGetStreamDataInfo(CpuState *s) {
    /* a1=*writePointer (buf + ring offset), a2=*writableBytes, a3=*readOffset (file). */
    Atrac *a = atrac_of(A0); if (!a) return ATRAC_ERROR_BAD_ATRACID;
    if (a->bufferState == 0) return ATRAC_ERROR_NO_DATA;
    uint32_t offset = 0, writable = 0, readOffset = 0;
    atrac_calculate_stream_info(a, &offset, &writable, &readOffset);
    if (A1 && sr_guest_span_writable(A1, 4u))
        MEM_W32(A1, a->buf + offset);
    if (A2 && sr_guest_span_writable(A2, 4u))
        MEM_W32(A2, writable);
    if (A3 && sr_guest_span_writable(A3, 4u))
        MEM_W32(A3, readOffset);
    return 0;
}
static uint32_t atrac_add_stream_data(CpuState *s) {
    /* sceAtracAddStreamData(id, bytesToAdd): the public call has no third argument. */
    Atrac *a = atrac_of(A0); if (!a) return ATRAC_ERROR_BAD_ATRACID;
    if (a->bufferState == 0) return ATRAC_ERROR_NO_DATA;
    uint32_t n = A1, writeOffset = 0, maxWritable = 0, readOffset = 0;
    atrac_calculate_stream_info(a, &writeOffset, &maxWritable, &readOffset);
    if (a->bufferState == ATRAC_STATE_ALL_DATA_LOADED)
        return ATRAC_ERROR_ALLDATA_LOADED;
    if (n > maxWritable) return ATRAC_ERROR_ADD_DATA_IS_TOO_BIG;
    uint32_t newSize;
    if (!sr_size_add_ok(readOffset, n, &newSize) || newSize > a->fileSize)
        return ATRAC_ERROR_ADD_DATA_IS_TOO_BIG;
    uint32_t newValid = a->bufferValidBytes;
    if (atrac_streamed_state(a) &&
        (!sr_size_add_ok(a->bufferValidBytes, n, &newValid) ||
         newValid > a->bufferMaxSize))
        return ATRAC_ERROR_ADD_DATA_IS_TOO_BIG;
    /* Keep a logical FIFO view of the guest ring.  The physical write span can
     * begin at the tail of the old header-prefixed lap and continue at offset
     * zero (or, after the first lap, at any wrapped offset).  The decoder must
     * see those bytes in file order, not as one host-contiguous guest span. */
    if (atrac_streamed_state(a) &&
        !atrac_stream_window_append(a, writeOffset, n))
        return ATRAC_ERROR_ADD_DATA_IS_TOO_BIG;
    if (atrac_streamed_state(a) && n != 0u && readOffset != a->size) {
        if (a->streamWraps == 0) a->streamWrapEnd = a->size;   /* the first bytes of a loop refill */
        a->streamWraps++;
    }
    if (n != 0u) a->size = newSize;   /* no bytes: the file goes on where it was */
    if (atrac_streamed_state(a)) a->bufferValidBytes = newValid;
    atrac_update_buffer_state(a);
    if (atrac_log_on())
        fprintf(stderr, "ATRAC_STREAM_DATA: id=%u n=%u size=%u writable=%u state=%d avail=%u pos=%u\n",
                A0, n, a->size, maxWritable, a->bufferState, a->bufferValidBytes, a->bufferPos);
    return 0;
}
static uint32_t h_AtracAddStreamData(CpuState *s) {
    const uint32_t id = A0;
    return atrac_published(id, atrac_add_stream_data(s));
}
/* MEASURED (#1096, PSP-AT3-002): after a shortened first AT3 call the position is the samples
 * the guest has received (955 after a 955-sample call, then 1979, 3003, ...), so the dropped
 * leading samples are taken off the decoder position. After the call that sets the end flag it
 * answers 0x80630024 (MEASURED, #3703, plain AT3; ATRAC3+ follows, INFERRED). */
static uint32_t h_AtracGetNextDecodePosition(CpuState *s) {
    Atrac *a = atrac_of(A0); if (!a) return ATRAC_ERROR_BAD_ATRACID;
    if (a->bufferState == 0) return ATRAC_ERROR_NO_DATA;
    if (a->posSample >= a->endSample) return ATRAC_ERROR_DECODE_DATA_AFTER_END;
    int pos = a->posSample - a->at3SkipApplied;
    if (A1) MEM_W32(A1, (uint32_t)(pos > 0 ? pos : 0));
    return 0;
}
/* sceAtracGetSoundSample(id, *endSample, *loopStart, *loopEnd).  The end sample is the number of the
 * last sample, one less than the fact chunk's count.  PSP-recorded: hrydgard/pspautotests
 * 49ed32cd5890d3817d18d253fa7ea95b7faa8279, tests/audio/atrac (a behaviour reference; no code is
 * taken from it): headerfields.expected, counts 60000 (ATRAC3) and 200000 (ATRAC3+) give 59999 and
 * 199999.  MEASURED for ATRAC3 on a PSP-3000 too (#1096: 176256 gives 176255; #3703).  An ID with
 * no track answers 0x80630010 and writes nothing (getsoundsample.expected, ATRAC3+; plain ATRAC3
 * follows, INFERRED). */
static uint32_t h_AtracGetSoundSample(CpuState *s) {
    Atrac *a = atrac_of(A0); if (!a) return ATRAC_ERROR_BAD_ATRACID;
    if (a->bufferState == 0) return ATRAC_ERROR_NO_DATA;
    if (A1) MEM_W32(A1, (uint32_t)(a->endSample - 1));    /* the last sample */
    /* A loop start before the first real sample is reported below 0: getsoundsample.expected gives
     * 0xfffff800 for an smpl start of 0 with offset 0x800. */
    if (A2) MEM_W32(A2, a->loopEndSample >= 0 ? (uint32_t)a->loopStartSample : 0xFFFFFFFFu);
    if (A3) MEM_W32(A3, a->loopEndSample >= 0 ? (uint32_t)a->loopEndSample : 0xFFFFFFFFu);
    return 0;
}
/* sceAtracGetLoopStatus(id, *loopsLeft, *status).  The status is 1 for a track with a loop until the position has
 * gone past the loop's end on the last pass, then 0.  MEASURED for ATRAC3 (PSP-AT3-004), a streamed track that
 * loops in the middle included; PSPAutotests tests/audio/atrac/stream.expected (49ed32cd, recorded on a PSP)
 * shows the same for ATRAC3+.  An ID without a track answers 0x80630010 to it, and to sceAtracSetLoopNum,
 * sceAtracGetStreamDataInfo and sceAtracAddStreamData (PSP-AT3-004; ATRAC3+ follows, INFERRED). */
static uint32_t h_AtracGetLoopStatus(CpuState *s) {
    Atrac *a = atrac_of(A0); if (!a) return ATRAC_ERROR_BAD_ATRACID;
    if (a->bufferState == 0) return ATRAC_ERROR_NO_DATA;
    if (A1) MEM_W32(A1, (uint32_t)a->loopNum);
    if (A2) MEM_W32(A2, a->loopEndSample > 0 && a->posSample - a->at3SkipApplied <= a->loopEndSample ? 1u : 0u);
    return 0;
}
/* An ID that is out of range, not in use or stopped is refused like every sibling call, so a
 * game that sets the loop count on a released ID is not told it succeeded.
 * A track without a loop is refused with 0x80630021, whatever the count (0 included), and plays once.
 * PSP-recorded for ATRAC3+: pspautotests 49ed32cd, tests/audio/atrac/stream.expected, replay.expected
 * (count 0, streamed and halfway) and atractest.expected (count 2, loaded whole).  MEASURED for ATRAC3 with
 * count 0 (PSP-AT3-004); every other count follows, INFERRED.  Tracks with a loop take their count while they
 * play. After the end they too give 0x80630021 and stay ended (maintainer report, boot 462,
 * whole ATRAC3 track, count 1, #6158). INFERRED for streams, ATRAC3+ and other counts. */
#define ATRAC_ERROR_NO_LOOP_INFORMATION 0x80630021u
static uint32_t h_AtracSetLoopNum(CpuState *s) {
    Atrac *a = atrac_of(A0); if (!a) return ATRAC_ERROR_BAD_ATRACID;
    if (a->bufferState == 0) return ATRAC_ERROR_NO_DATA;
    if (a->loopEndSample < 0) {
        static int noted;
        if (!noted && A1 != 0u) {
            noted = 1;
            fprintf(stderr, "HLE: sceAtracSetLoopNum(%d) on ID %u returns 0x%08x: the track has no "
                            "loop and plays once\n", (int)A1, (unsigned)(a - s_atrac),
                    ATRAC_ERROR_NO_LOOP_INFORMATION);
        }
        return ATRAC_ERROR_NO_LOOP_INFORMATION;
    }
    if (atrac_track_ended(a)) {
        static int noted;
        if (!noted && A1 != 0u) {
            noted = 1;
            fprintf(stderr, "HLE: sceAtracSetLoopNum(%d) on ID %u returns 0x%08x: the track has ended, "
                            "and stays so, as on a PSP\n", (int)A1, (unsigned)(a - s_atrac),
                    ATRAC_ERROR_NO_LOOP_INFORMATION);
        }
        return ATRAC_ERROR_NO_LOOP_INFORMATION;
    }
    atrac_set_loops(a, (int)A1);
    atrac_ctx_push(a);
    return 0;
}
/* sceAtracGetBufferInfoForResetting and sceAtracResetPlayPosition share one
 * description of the refill that a reset to `sample` needs: one span of the
 * 32-byte PSPSDK pspatrac3.h PspBufferInfo (write address, bytes the guest
 * may write, bytes it must write, file offset of the first byte). */
typedef struct {
    uint32_t writePos, writable, minWrite, filePos;
} AtracResetSpan;
/* Error codes of the reset pair. They follow the public PPSSPP reference
 * (Core/HLE/ErrorCodes.h) and are not measured on a PSP here (#1096). */
#define ATRAC_ERROR_BAD_SAMPLE 0x80630015u
#define ATRAC_ERROR_BAD_FIRST_RESET_SIZE 0x80630016u
#define ATRAC_ERROR_BAD_SECOND_RESET_SIZE 0x80630017u
/* The refill for a reset to `sample`, or the error both reset calls return.
 * A streamed track is refilled from the ring start with the warm-up frames
 * before the one that holds the sample (atrac_warm_frame); the guest may write
 * the frame-aligned ring capacity (at most the rest of the file) and must
 * write up to the sample's frame, two or three frames. A halfway buffer
 * continues after its fed prefix through the sample's frame. A track whose
 * start is not known (leadSamples 0) keeps the earlier two-frame refill. The
 * reset never needs the second buffer. */
static uint32_t atrac_reset_buffer_info(const Atrac *a, uint32_t sample,
                                        AtracResetSpan *first,
                                        AtracResetSpan *second) {
    if (a->bufferState != ATRAC_STATE_ALL_DATA_LOADED &&
        a->bufferState != ATRAC_STATE_HALFWAY_BUFFER && !atrac_streamed_state(a))
        return ATRAC_ERROR_NO_DATA;
    if (a->bufferState == ATRAC_STATE_STREAMED_LOOP_TRAILER && !a->secondBuf)
        return ATRAC_ERROR_SECOND_BUFFER_NEEDED;
    /* resetting.expected: the last sample is accepted and the one after it refused (ATRAC3+). */
    if (sample > (uint32_t)a->endSample ||
        (sample == (uint32_t)a->endSample && a->leadSamples && a->codecType == ATRAC_CODEC_AT3PLUS))
        return ATRAC_ERROR_BAD_SAMPLE;
    uint32_t spf = (uint32_t)atrac_samples_per_frame(a);
    const uint32_t frame = (sample + (uint32_t)a->leadSamples) / spf;   /* when leadSamples != 0 */
    first->writePos = a->buf;
    first->writable = 0u;
    first->minWrite = 0u;
    first->filePos = 0u;
    if (a->bufferState == ATRAC_STATE_HALFWAY_BUFFER) {
        uint64_t needed = (uint64_t)a->dataByteOffset +
                          (uint64_t)(a->leadSamples ? frame + 1u : sample / spf) * a->bytesPerFrame;
        uint64_t missing = needed > a->size ? needed - a->size : 0u;
        first->writePos = a->buf + a->size;
        first->writable = a->fileSize > a->size ? a->fileSize - a->size : 0u;
        first->minWrite = missing > 0xffffffffu ? 0xffffffffu : (uint32_t)missing;
        first->filePos = a->size;
    } else if (atrac_streamed_state(a)) {
        if (atrac_no_frame_size(a)) return HLE_KERNEL_ERROR_NOT_IMPLEMENTED;   /* stopped */
        uint64_t off = a->dataByteOffset;
        const uint32_t from = atrac_warm_frame(a, (int)sample);
        if (a->leadSamples)
            off += (uint64_t)from * a->bytesPerFrame;
        else if (sample >= spf)
            off += (uint64_t)((sample - spf) / spf) * a->bytesPerFrame;
        uint32_t fileOff = off > 0xffffffffu ? 0xffffffffu : (uint32_t)off;
        uint32_t ringBytes = a->bufferMaxSize / a->bytesPerFrame * a->bytesPerFrame;
        uint32_t rest = a->fileSize > fileOff ? a->fileSize - fileOff : 0u;
        first->writable = rest < ringBytes ? rest : ringBytes;
        first->minWrite = a->bytesPerFrame * 2u;
        if (a->leadSamples) {
            const uint64_t warm = (uint64_t)(frame - from + 1u) * a->bytesPerFrame;
            first->minWrite = warm < rest ? (uint32_t)warm : rest;
        }
        first->filePos = fileOff;
    }
    second->writePos = a->secondBuf ? a->secondBuf : a->buf;
    second->writable = 0u;
    second->minWrite = 0u;
    second->filePos = 0u;
    return 0;
}
/* sceAtracResetPlayPosition(id, sample, writtenFirstBuf, writtenSecondBuf).
 * PSPSDK pspatrac3.h contract: the guest first asks
 * sceAtracGetBufferInfoForResetting where to write, writes the file bytes from
 * the reported file position to the reported write position, and then passes
 * the byte counts it wrote here. The library continues from that refill, so a
 * streamed context drops its old ring contents: the refill sits at the start
 * of the buffer (no RIFF prefix), the file read position continues after it,
 * and the decode cursor skips the refill's state-loading first frame exactly
 * as sceAtracSetData does for sample 0. Keeping the old ring (#1291) made the
 * next frames mix the stale ring with the guest's refill, which the decoder
 * rejects. A halfway buffer gains the bytes written after its fed prefix.
 * Counts outside what sceAtracGetBufferInfoForResetting offered are refused
 * and leave the context unchanged. The warm-up frames are decoded here, as on a
 * PSP: resetpos.expected shows them used up when the call returns, and one that
 * does not decode fails the call with 0x80630002. */
static uint32_t atrac_reset_play_position(CpuState *s) {
    Atrac *a = atrac_of(A0);
    if (!a) return ATRAC_ERROR_BAD_ATRACID;
    uint32_t sample = A1, wroteFirst = A2, wroteSecond = A3;
    AtracResetSpan first, second;
    uint32_t err = atrac_reset_buffer_info(a, sample, &first, &second);
    if (err) return err;
    if (wroteFirst < first.minWrite || wroteFirst > first.writable)
        return ATRAC_ERROR_BAD_FIRST_RESET_SIZE;
    if (wroteSecond < second.minWrite || wroteSecond > second.writable)
        return ATRAC_ERROR_BAD_SECOND_RESET_SIZE;
    if (atrac_streamed_state(a)) {
        /* first.writable bounds the refill by the ring and the file end. */
        a->size = first.filePos + wroteFirst;
        a->bufferHeaderSize = 0;
        a->bufferPos = a->leadSamples ? 0u : a->bytesPerFrame;
        a->bufferValidBytes = wroteFirst - a->bufferPos;
        a->streamWraps = 0;
        (void)atrac_stream_window_init(a);
        atrac_update_buffer_state(a);
    } else if (a->bufferState == ATRAC_STATE_HALFWAY_BUFFER) {
        a->size += wroteFirst;   /* first.writable is the rest of the file */
        atrac_update_buffer_state(a);
    }
    a->posSample = (int)sample;
    (void)atrac_reset_decoder(a);
    if (a->leadSamples) {
        atrac_restart_warm_up(a);
        atrac_refit_ring(a);
        if (atrac_streamed_state(a) && atrac_warm_up(a) < 0) return ATRAC_ERROR_API_FAIL;
    }
    if (atrac_log_on())
        fprintf(stderr, "ATRAC_RESET: id=%u sample=%u wrote=%u size=%u pos=%u avail=%u state=%d\n",
                A0, sample, wroteFirst, a->size, a->bufferPos, a->bufferValidBytes, a->bufferState);
    return 0;
}
static uint32_t h_AtracResetPlayPosition(CpuState *s) {
    const uint32_t id = A0;
    return atrac_published(id, atrac_reset_play_position(s));
}

/* sceAtracGetSecondBufferInfo(id, *puiPosition, *puiDataByte): second-buffer
 * streaming position and required size. Public behaviour reference: PSPSDK
 * pspatrac3.h and PPSSPP Core/HLE/sceAtrac.cpp (AtracCtx::GetSecondBufferInfo).
 * Only streamed contexts with a loop trailer need a second buffer; otherwise
 * zero is reported with ATRAC_ERROR_SECOND_BUFFER_NOT_NEEDED (0x80630022).
 * When needed, reports the file offset after the frame that holds the loop end
 * (atrac_loop_end_offset, PSP-recorded) and the bytes from there to the end of
 * the file. */
static uint32_t h_AtracGetSecondBufferInfo(CpuState *s) {
    Atrac *a = atrac_of(A0); if (!a) return ATRAC_ERROR_BAD_ATRACID;
    if (!A1 || !sr_guest_span_writable(A1, 4u) || !A2 || !sr_guest_span_writable(A2, 4u))
        return 0x80000103u; /* ILLEGAL_ADDR */
    if (a->bufferState == 0) return ATRAC_ERROR_NO_DATA;
    if (a->bufferState != ATRAC_STATE_STREAMED_LOOP_TRAILER) {
        MEM_W32(A1, 0u);
        MEM_W32(A2, 0u);
        return ATRAC_ERROR_SECOND_BUFFER_NOT_NEEDED;
    }
    uint32_t fileOffset = a->bytesPerFrame > 0 ? atrac_loop_end_offset(a) : 0u;
    uint32_t desiredSize = (a->fileSize > fileOffset) ? (a->fileSize - fileOffset) : 0u;
    MEM_W32(A1, fileOffset);
    MEM_W32(A2, desiredSize);
    return 0;
}

/* sceAtracGetBufferInfoForResetting / sceAtracGetBufferInfoForReseting:
 * obtains the buffer information required to seek to a sample position before
 * sceAtracResetPlayPosition. Public behaviour reference: PSPSDK pspatrac3.h
 * (PspBufferInfo, 32 bytes) and PPSSPP Core/HLE/sceAtrac.cpp.
 * Fills the 8-word PspBufferInfo describing the first and second buffer spans;
 * h_AtracResetPlayPosition accepts exactly the refill reported here. */
static uint32_t h_AtracGetBufferInfoForResetting(CpuState *s) {
    Atrac *a = atrac_of(A0); if (!a) return ATRAC_ERROR_BAD_ATRACID;
    if (!A2 || !sr_guest_span_writable(A2, 32u)) return 0x80000103u; /* ILLEGAL_ADDR */
    AtracResetSpan first, second;
    uint32_t err = atrac_reset_buffer_info(a, A1, &first, &second);
    if (err) return err;
    const AtracResetSpan *spans[2] = { &first, &second };
    for (uint32_t i = 0; i < 2u; i++) {
        MEM_W32(A2 + i * 16u + 0u, spans[i]->writePos);
        MEM_W32(A2 + i * 16u + 4u, spans[i]->writable);
        MEM_W32(A2 + i * 16u + 8u, spans[i]->minWrite);
        MEM_W32(A2 + i * 16u + 12u, spans[i]->filePos);
    }
    return 0;
}

/* sceAtracReinit(at3Count, at3plusCount): reserve context slots per codec.
 * Refuses with SCE_KERNEL_ERROR_BUSY (0x80000021) while any context is in use.
 * Counts are signed ints; a count of zero or below reserves nothing for that
 * codec ((0, 0) reserves nothing at all, so every sceAtracGetAtracID then
 * reports ATRAC_ERROR_NO_ATRACID). Slot cost and budget follow the public
 * PPSSPP reference (GPL-2.0-or-later, Core/HLE/sceAtrac.cpp sceAtracReinit):
 * an ATRAC3+ context costs two units, an ATRAC3 context one, against a budget
 * of six (four for the oldest ATRAC library, whose SDK version this runtime
 * does not track). Requests are granted in order, ATRAC3+ first; those that do
 * not fit are dropped and the call returns 0x80000022 after granting the ones
 * that fit. MEASURED for a budget of six with (8, 0), which leaves six ATRAC3
 * IDs, and for the seven other pairs of PSP-AT3-004. A negative count returns
 * 0 and leaves no ID of either kind: MEASURED for (-1, 1); PSPAutotests
 * tests/audio/atrac/ids.expected (49ed32cd, recorded on a PSP) has (0, -1). */
#define ATRAC_ERROR_REINIT_BUDGET 0x80000022u
#define ATRAC_REINIT_BUDGET 6
static uint32_t s_atrac_reinit_count = 0u;
static uint32_t h_AtracReinit(CpuState *s) {
    int at3 = (int)A0, at3plus = (int)A1;
    for (int i = 0; i < 8; i++) {
        if (s_atrac[i].used) return 0x80000021u; /* SCE_KERNEL_ERROR_BUSY */
    }
    memset(s_atrac_slot_codec, 0, sizeof(s_atrac_slot_codec));
    int next = 0, space = ATRAC_REINIT_BUDGET;
    if (at3 < 0 || at3plus < 0) at3 = at3plus = 0;
    for (int i = 0; i < at3plus && space >= 0; i++) {
        space -= 2;
        if (space >= 0) s_atrac_slot_codec[next++] = ATRAC_CODEC_AT3PLUS;
    }
    for (int i = 0; i < at3 && space >= 0; i++) {
        space -= 1;
        if (space >= 0) s_atrac_slot_codec[next++] = ATRAC_CODEC_AT3;
    }
    s_atrac_caps_configured = 1;
    s_atrac_reinit_count++;
    return space >= 0 ? 0u : ATRAC_ERROR_REINIT_BUDGET;
}

/* sceAtracEndEntry(): the ATRAC3plus library's module-stop entry, which releases the codec's
 * EDRAM if any was allocated. PPSSPP registers it as sceAtracReleaseResources. */
static uint32_t s_atrac_release_count = 0u;
static uint32_t h_AtracEndEntry(CpuState *s) {
    (void)s;
    s_atrac_release_count++;
    return 0;
}

#ifdef SR_HLE_THREAD_SELFTEST
uint32_t sr_hle_test_atrac_reinit_count(void) { return s_atrac_reinit_count; }
void sr_hle_test_atrac_reinit_reset(void) { s_atrac_reinit_count = 0u; }
/* Back to the default pool (no sceAtracReinit yet): eight slots, either codec. */
void sr_hle_test_atrac_caps_reset(void) {
    s_atrac_caps_configured = 0;
    memset(s_atrac_slot_codec, 0, sizeof(s_atrac_slot_codec));
}
uint32_t sr_hle_test_atrac_release_count(void) { return s_atrac_release_count; }
void sr_hle_test_atrac_release_reset(void) { s_atrac_release_count = 0u; }
#endif

/* ---- direct save states (state_direct.h) ---- */

/* The thread was in the time a decode takes, which has just ended. */
uint32_t hle_atrac_decode_restored(void) {
    uint64_t id;
    uint32_t released;
    (void)sched_finish_parked_delay(&id, &released);   /* as above, a released call keeps its answer */
    return atrac_published((uint32_t)id, 0u);
}

static int atrac_state_count(void *total, void *bytes, size_t size) {
    (void)bytes;
    *(uint32_t *)total += (uint32_t)size;
    return 0;
}
static int atrac_state_move(void *io, void *bytes, size_t size) {
    sr_state_bytes((SrStateIo *)io, bytes, size);
    return ((SrStateIo *)io)->failed ? -1 : 0;
}

/* The counts and sizes a load allocates or indexes by. */
static int atrac_state_ok(const Atrac *v, int window, int decoder) {
    if (v->streamWindow || v->dec || v->dec_at3 || v->host_frame || v->host_pcm) return 0;   /* the host's, never a file's */
    if (window != 0 && window != 1) return 0;
    if (window && (v->streamWindowSize == 0u || v->streamWindowSize != v->bufferMaxSize ||
                   v->streamWindowSize > SR_GUEST_ARENA_SIZE || v->streamWindowRead >= v->streamWindowSize ||
                   v->streamWindowWrite >= v->streamWindowSize || v->streamWindowQueued > v->streamWindowSize))
        return 0;
    if (window && v->bufferValidBytes != v->streamWindowQueued) return 0;   /* both count what the ring still holds */
    if (!window && (v->streamWindowSize | v->streamWindowRead | v->streamWindowWrite | v->streamWindowQueued))
        return 0;
    if (decoder != 0 && decoder != (int)ATRAC_CODEC_AT3PLUS && decoder != (int)ATRAC_CODEC_AT3) return 0;
    if (v->channels < 0 || v->channels > 8) return 0;
    if (v->at3Primed != 0 && v->at3Primed != 1) return 0;   /* the frames that SetData has decoded */
    /* The decoder is the track's: the calls that set a track replace another one (atrac_ensure_decoder), and a
     * decode counts by the track in buffers of the decoder's size. */
    if (decoder && (v->codecType != v->dec_codec_type || v->channels != v->dec_channels ||
                    v->bytesPerFrame != (uint32_t)v->dec_align))
        return 0;
    return decoder ? v->dec_codec_type == (uint32_t)decoder && v->dec_channels >= 1 && v->dec_channels <= 8 &&
                         v->dec_align > 0 && v->dec_align <= 0x10000 && v->host_frame_cap == v->dec_align
                   : v->host_frame_cap == 0;
}

static void atrac_track_state_walk(SrStateIo *io, Atrac *a) {
    Atrac v = *a;
    int window = v.streamWindow != NULL;
    int decoder = v.dec ? (int)ATRAC_CODEC_AT3PLUS : v.dec_at3 ? (int)ATRAC_CODEC_AT3 : 0;
    v.streamWindow = NULL;
    v.dec = NULL;
    v.dec_at3 = NULL;
    /* These two are filled again before each decode. Only a mixer voice keeps a part in them, and a state
     * refuses such a voice (hle_sound_state_walk). */
    v.host_frame = NULL;
    v.host_pcm = NULL;
    SR_STATE_FIELD(io, v);
    SR_STATE_FIELD(io, window);
    SR_STATE_FIELD(io, decoder);
    if (io->failed) return;
    if (!atrac_state_ok(&v, window, decoder)) {
        sr_state_fail(io, "ATRAC ID %u: its buffer or its decoder is not one's", (unsigned)(a - s_atrac));
        return;
    }
    if (io->loading) {
        atrac_stream_window_free(a);
        atrac_release_decoder(a);
        v.streamWindow = window ? (uint8_t *)malloc(v.streamWindowSize) : NULL;
        *a = v;
        if (decoder) atrac_ensure_decoder(a);   /* made anew from the track; its history follows */
        if ((window && !a->streamWindow) || (decoder && !atrac_decoder_ready(a))) {
            sr_state_fail(io, "ATRAC ID %u: its decoder cannot be made", (unsigned)(a - s_atrac));
            return;
        }
    }
    if (window) sr_state_bytes(io, a->streamWindow, a->streamWindowSize);
    if (io->failed || !decoder) return;
    /* Its length first: a reader of the file can then find the next track. */
    uint32_t bytes = 0u;
    int moved = a->dec ? atrac3p_bridge_state(a->dec, atrac_state_count, &bytes)
                       : atrac3_bridge_state(a->dec_at3, atrac_state_count, &bytes);
    SR_STATE_FIELD(io, bytes);
    if (moved == 0 && !io->failed)
        moved = a->dec ? atrac3p_bridge_state(a->dec, atrac_state_move, io)
                       : atrac3_bridge_state(a->dec_at3, atrac_state_move, io);
    if (moved < 0 && !io->failed)
        sr_state_fail(io, "ATRAC ID %u: the decoder's history is not one a decoded frame leaves",
                      (unsigned)(a - s_atrac));
}

#ifdef SR_HLE_THREAD_SELFTEST
/* Whether a state takes the last track with this priming mark and nothing else. */
int sr_hle_test_atrac_priming_held(int primed) {
    const Atrac before = s_atrac[7];
    SrStateIo saved = {0};
    memset(&s_atrac[7], 0, sizeof s_atrac[7]);
    s_atrac[7].at3Primed = primed;
    atrac_track_state_walk(&saved, &s_atrac[7]);
    s_atrac[7] = before;
    free(saved.out);
    return !saved.failed;
}
/* How many of a track's five host pointers a load takes from the state. */
int sr_hle_test_atrac_pointers_loaded(void) {
    static const size_t at[] = {offsetof(Atrac, streamWindow), offsetof(Atrac, dec), offsetof(Atrac, dec_at3),
                                offsetof(Atrac, host_frame), offsetof(Atrac, host_pcm)};
    const Atrac before = s_atrac[7];
    int taken = 0;
    for (size_t i = 0; i < sizeof at / sizeof at[0]; i++) {
        SrStateIo saved = {0};
        memset(&s_atrac[7], 0, sizeof s_atrac[7]);
        atrac_track_state_walk(&saved, &s_atrac[7]);
        saved.out[at[i]] = 1u;   /* the record comes first */
        SrStateIo loaded = {.loading = 1, .in = saved.out, .in_len = saved.out_len};
        atrac_track_state_walk(&loaded, &s_atrac[7]);
        taken += !loaded.failed;
        free(saved.out);
    }
    s_atrac[7] = before;
    return taken;
}
/* How many of four changed records a load takes: a mono track's with another codec, a second channel or a
 * larger frame than its decoder was made for, or with more bytes to play than its ring holds. -1: not even the
 * unchanged one. */
int sr_hle_test_atrac_misfits_loaded(void) {
    static const size_t at[] = {offsetof(Atrac, codecType), offsetof(Atrac, channels), offsetof(Atrac, bytesPerFrame),
                                offsetof(Atrac, bufferValidBytes)};
    enum { CHANGES = sizeof at / sizeof at[0] };
    const Atrac before = s_atrac[7];
    int taken = 0;
    for (size_t i = 0; i <= CHANGES; i++) {
        SrStateIo saved = {0};
        s_atrac[7] = (Atrac){.codecType = ATRAC_CODEC_AT3PLUS, .channels = 1, .bytesPerFrame = 0x178u,
                             .bufferMaxSize = 64u, .streamWindowSize = 64u};
        s_atrac[7].streamWindow = (uint8_t *)calloc(1u, 64u);
        atrac_ensure_decoder(&s_atrac[7]);
        atrac_track_state_walk(&saved, &s_atrac[7]);
        if (i < CHANGES) saved.out[at[i]]++;   /* the record comes first; ATRAC3 is the next codec */
        SrStateIo loaded = {.loading = 1, .in = saved.out, .in_len = saved.out_len};
        atrac_track_state_walk(&loaded, &s_atrac[7]);
        if (i < CHANGES) taken += !loaded.failed;
        else if (loaded.failed) taken = -1;
        free(saved.out);
        atrac_release_decoder(&s_atrac[7]);
        atrac_stream_window_free(&s_atrac[7]);
    }
    s_atrac[7] = before;
    return taken;
}
#endif

void hle_atrac_state_walk(SrStateIo *io) {
    uint32_t record = sizeof(Atrac);
    SR_STATE_FIELD(io, record);
    if (!io->failed && record != sizeof(Atrac)) {
        sr_state_fail(io, "an ATRAC track of %u bytes", record);
        return;
    }
    SR_STATE_FIELD(io, s_atrac_ctx_uid);
    SR_STATE_FIELD(io, s_atrac_caps_configured);
    SR_STATE_FIELD(io, s_atrac_slot_codec);
    for (int i = 0; i < 8 && !io->failed; i++) atrac_track_state_walk(io, &s_atrac[i]);
}

/* ---- sceMp3 ---------------------------------------------------------------------------------
 * The PSP MP3 library (libmp3.prx, loaded with sceUtilityLoadAvModule(PSP_AV_MODULE_MP3)). A game
 * reserves a handle over a guest stream buffer and a guest PCM buffer, feeds the file through
 * sceMp3GetInfoToAddStreamData/sceMp3NotifyAddStreamData, calls sceMp3Init once the first frame is
 * in, and then each sceMp3Decode returns one frame of interleaved stereo s16 in the next half of
 * its PCM buffer.
 *
 * derived-translated: the handle lifecycle, per-call error codes and their precedence, the stream
 * buffer geometry (a 0x5c0-byte work area, then two halves the game refills in turn), the end and
 * loop rules, the header parse and the frame-count/seek arithmetic are translated from PPSSPP
 * Core/HLE/sceMp3.cpp and Core/HW/SimpleAudioDec.cpp (AuCtx) at hrydgard/ppsspp
 * 0028f30da6784570264a41ef6cce1c3963692ea7 (GPL-2.0-or-later, Copyright (c) 2012- PPSSPP
 * Project), whose comments cite the pspautotests audio/mp3 hardware tests for those rules.
 * Modified for this runtime: frames are decoded by the vendored minimp3 through src/rt/mp3_bridge.c
 * instead of FFmpeg; guest spans are validated when the handle is reserved; a frame still
 * incomplete in the buffer is kept for the next call (PPSSPP drops the buffer) unless the whole
 * file has been added; seeks reset the decoder history and use 64-bit offset arithmetic; after a
 * seek by frame the two halves restart at the seek position (PPSSPP keeps them tied to the file
 * start, so the next refill it asks for runs past the end of the stream buffer); the
 * non-44.1 kHz refusal follows the libmp3 SDK-version threshold PPSSPP documents instead of its
 * deliberate leniency. Nothing here is PSP-measured by this project.
 *
 * sceMp3LowLevelInit/sceMp3LowLevelDecode are the PPSSPP-derived second tier described above
 * h_Mp3LowLevelInit. The module entry points are refused by name (see hle_register_mp3_handlers):
 * their contracts are not established. */
#define MP3_MAX_HANDLES 2u
#define MP3_AU_BUF_MIN_SIZE 8192
#define MP3_PCM_BUF_MIN_SIZE 9216
#define MP3_STREAM_WORKAREA 0x5c0u     /* stream bytes start this far into the stream buffer */
#define MP3_HEADER_SEARCH 1440u        /* sceMp3Init looks this far past the work area for a sync */
#define MP3_INIT_MIN_BYTES_SDK6 156    /* SDK 6+: bytes that must be added before sceMp3Init */
#define SCE_MP3_ERROR_INVALID_HANDLE 0x80671001u
#define SCE_MP3_ERROR_BAD_ADDR 0x80671002u
#define SCE_MP3_ERROR_BAD_SIZE 0x80671003u
#define SCE_MP3_ERROR_UNRESERVED_HANDLE 0x80671102u
#define SCE_MP3_ERROR_NOT_YET_INIT_HANDLE 0x80671103u
#define SCE_MP3_ERROR_NO_RESOURCE_AVAIL 0x80671201u
#define SCE_MP3_ERROR_BAD_SAMPLE_RATE 0x80671302u
#define SCE_MP3_ERROR_BAD_RESET_FRAME 0x80671501u
#define SCE_MP3_AVCODEC_ERROR_INVALID_DATA 0x807f00fdu
#define SCE_MP3_KERNEL_ERROR_INVALID_POINTER 0x80000103u
#define SCE_MP3_KERNEL_ERROR_INVALID_VALUE 0x800001feu

typedef struct Mp3Ctx {
    int used;
    uint64_t startPos, endPos;     /* file offsets from the reserve argument */
    uint32_t auBuf, auBufSize;     /* guest stream buffer (0 for an argument-less handle) */
    uint32_t pcmBuf, pcmBufSize;   /* guest PCM buffer, used in two halves */
    int64_t readPos;               /* file offset of the next byte the game adds */
    int64_t ringBase;              /* file offset that lands at the start of the first half */
    int64_t available;             /* bytes added but not yet consumed by the decoder */
    uint8_t *src;                  /* host copy of the added bytes; src[srcHead..] are unconsumed */
    uint32_t srcHead, srcLen, srcCap;
    int version;                   /* MPEG version bits once sceMp3Init succeeded, else -1 */
    int channels, bitRate, samplingRate;
    uint32_t maxOutputSample;
    int frameNum;
    uint32_t sumDecodedSamples;
    int loopNum;                   /* -1: loop forever (the default) */
    int nextOutputHalf;
    Mp3Bridge *dec;
} Mp3Ctx;
static Mp3Ctx s_mp3[MP3_MAX_HANDLES];
static int s_mp3_resource_inited;
static uint32_t s_mp3_notify_dropped;   /* notified spans not taken (each reported by name) */

static Mp3Ctx *mp3_ctx(uint32_t handle) {
    return handle < MP3_MAX_HANDLES && s_mp3[handle].used ? &s_mp3[handle] : NULL;
}
/* An out-of-range handle is always INVALID_HANDLE; an unused in-range one gets the call's code. */
static uint32_t mp3_missing(uint32_t handle, uint32_t code) {
    return handle >= MP3_MAX_HANDLES ? SCE_MP3_ERROR_INVALID_HANDLE : code;
}
static void mp3_free(Mp3Ctx *c) {
    mp3_bridge_destroy(c->dec);
    free(c->src);
    memset(c, 0, sizeof(*c));
}

/* Low-level contexts (sceMp3LowLevelInit): a decoder under a handle number the caller chose. */
typedef struct Mp3LowLevel {
    uint32_t handle;
    Mp3Bridge *dec;
} Mp3LowLevel;
static Mp3LowLevel *s_mp3_ll;
static uint32_t s_mp3_ll_count, s_mp3_ll_cap;

static Mp3LowLevel *mp3_ll_find(uint32_t handle) {
    for (uint32_t i = 0; i < s_mp3_ll_count; i++)
        if (s_mp3_ll[i].handle == handle) return &s_mp3_ll[i];
    return NULL;
}
static void mp3_ll_remove(Mp3LowLevel *e) {
    mp3_bridge_destroy(e->dec);
    *e = s_mp3_ll[--s_mp3_ll_count];
}
static void mp3_ll_free_all(void) {
    for (uint32_t i = 0; i < s_mp3_ll_count; i++) mp3_bridge_destroy(s_mp3_ll[i].dec);
    free(s_mp3_ll);
    s_mp3_ll = NULL;
    s_mp3_ll_count = s_mp3_ll_cap = 0u;
}
/* The decoder consumes from src + srcHead; the unconsumed bytes move down only when an append
 * needs the room (h_Mp3NotifyAddStreamData), not after every frame. */
static void mp3_drop_source(Mp3Ctx *c, uint32_t n) {
    if (n > c->srcLen) n = c->srcLen;
    c->srcHead += n;
    c->srcLen -= n;
    if (c->srcLen == 0u) c->srcHead = 0u;
    c->available -= n;
}
static int32_t mp3_stream_half(const Mp3Ctx *c) {
    return ((int32_t)c->auBufSize - (int32_t)MP3_STREAM_WORKAREA) / 2;
}
/* The game may write ahead to the end of the half after the one the decoder is reading, so a
 * half opens up only once the decoder has consumed past its end. Not clamped to the buffer size:
 * PPSSPP reports the hardware asking for 6721 bytes of an 8192-byte buffer after a notify of -1. */
static int32_t mp3_bytes_needed(const Mp3Ctx *c) {
    if (c->readPos >= (int64_t)c->endPos) return 0;
    int32_t half = mp3_stream_half(c);
    if (half <= 0) return 0;
    int64_t written = c->readPos - c->ringBase;
    int64_t consumed = written - c->available;
    int64_t halves_done = consumed / half - ((consumed % half < 0) ? 1 : 0);
    int64_t need = (halves_done + 2) * half - written;
    return need > 0 ? (int32_t)need : 0;
}
/* Where the next added bytes go, past the work area: it walks the two halves and wraps. */
static int32_t mp3_write_offset(const Mp3Ctx *c) {
    int64_t size = (int64_t)mp3_stream_half(c) * 2;
    if (size <= 0) return 0;
    int64_t pos = (c->readPos - c->ringBase) % size;
    return (int32_t)(pos < 0 ? pos + size : pos);
}
/* Header fields as libmp3 reports them: kbps (0 for free format, -1 when invalid) and Hz. */
static int mp3_header_bitrate(int version, int layer, int index) {
    static const int16_t v1[3][16] = {
        {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, -1},     /* Layer III */
        {0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, -1},    /* Layer II */
        {0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448, -1}, /* Layer I */
    };
    static const int16_t v2[2][16] = {
        {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, -1},         /* Layer II/III */
        {0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256, -1},    /* Layer I */
    };
    if (layer == 0) return -1;
    if (version == 3) return v1[layer - 1][index];
    if (version == 2 || version == 0) return v2[layer == 3][index];
    return -1;
}
static int mp3_header_sample_rate(int version, int index) {
    static const int32_t rates[4][4] = {
        {11025, 12000, 8000, -1}, {-1, -1, -1, -1}, {22050, 24000, 16000, -1}, {44100, 48000, 32000, -1},
    };
    return rates[version & 3][index & 3];
}

static uint32_t h_Mp3InitResource(CpuState *s) {
    (void)s;
    if (s_mp3_resource_inited) return 0;
    s_mp3_resource_inited = 1;
    sched_delay_current(200);
    return 0;
}

static uint32_t h_Mp3TermResource(CpuState *s) {
    (void)s;
    if (!s_mp3_resource_inited) return 0;
    for (uint32_t i = 0; i < MP3_MAX_HANDLES; i++)
        if (s_mp3[i].used) mp3_free(&s_mp3[i]);
    mp3_ll_free_all(); /* PPSSPP frees every context, the low-level ones included */
    s_mp3_resource_inited = 0;
    sched_delay_current(100);
    return 0;
}

/* sceMp3ReserveMp3Handle(SceMp3InitArg *arg): u64 stream start, u64 stream end, stream buffer
 * and size, PCM buffer and size (32 bytes). A NULL arg reserves a handle with no buffers, which
 * every stream call then reports as UNRESERVED. */
static uint32_t h_Mp3ReserveMp3Handle(CpuState *s) {
    uint32_t arg = A0;
    if (!s_mp3_resource_inited) return SCE_MP3_ERROR_NO_RESOURCE_AVAIL;
    uint32_t handle = MP3_MAX_HANDLES;
    /* The lowest number held by no context: a low-level one keeps its number too (PPSSPP). */
    for (uint32_t i = 0; i < MP3_MAX_HANDLES; i++)
        if (!s_mp3[i].used && !mp3_ll_find(i)) { handle = i; break; }
    if (handle == MP3_MAX_HANDLES) return SCE_MP3_ERROR_NO_RESOURCE_AVAIL;
    /* The PSP crashes on a bad pointer; this is PPSSPP's error for it. */
    if (arg && !sr_guest_span_readable(arg, 32u)) return SCE_MP3_KERNEL_ERROR_INVALID_POINTER;

    Mp3Ctx c;
    memset(&c, 0, sizeof(c));
    if (arg) {
        c.startPos = (uint64_t)MEM_R32(arg) | ((uint64_t)MEM_R32(arg + 4u) << 32);
        c.endPos = (uint64_t)MEM_R32(arg + 8u) | ((uint64_t)MEM_R32(arg + 12u) << 32);
        c.auBuf = MEM_R32(arg + 16u);
        c.auBufSize = MEM_R32(arg + 20u);
        c.pcmBuf = MEM_R32(arg + 24u);
        c.pcmBufSize = MEM_R32(arg + 28u);
        if (c.startPos >= c.endPos) return SCE_MP3_ERROR_BAD_SIZE;
        if (!c.auBuf || !c.pcmBuf) return SCE_MP3_ERROR_BAD_ADDR;
        if ((int32_t)c.auBufSize < MP3_AU_BUF_MIN_SIZE || (int32_t)c.pcmBufSize < MP3_PCM_BUF_MIN_SIZE)
            return SCE_MP3_ERROR_BAD_SIZE;
        /* Runtime safety choice (unmeasured on hardware): both buffers must be mapped guest
         * memory before any host access is formed over them. */
        if (!sr_guest_span_writable(c.auBuf, c.auBufSize) ||
            !sr_guest_span_writable(c.pcmBuf, c.pcmBufSize))
            return SCE_MP3_ERROR_BAD_ADDR;
        /* Following the needed-bytes protocol keeps at most two halves unconsumed. */
        c.srcCap = c.auBufSize;
        c.src = (uint8_t *)malloc(c.srcCap);
    }
    if ((arg && !c.src) || mp3_bridge_create(&c.dec) != 0) {
        fprintf(stderr, "MP3: host allocation failed reserving handle %u\n", handle);
        free(c.src);
        return SCE_MP3_ERROR_NO_RESOURCE_AVAIL;
    }
    c.used = 1;
    c.readPos = (int64_t)c.startPos;
    c.ringBase = c.readPos;
    c.version = -1;
    c.samplingRate = -1;
    c.loopNum = -1;
    s_mp3[handle] = c;
    return handle;
}

static uint32_t h_Mp3ReleaseMp3Handle(CpuState *s) {
    uint32_t handle = A0;
    Mp3Ctx *c = mp3_ctx(handle);
    if (c) { mp3_free(c); return 0; }
    /* PPSSPP-derived, not PSP-measured: a low-level context is released like a reserved one. */
    Mp3LowLevel *e = mp3_ll_find(handle);
    if (e) { mp3_ll_remove(e); return 0; }
    if (handle >= MP3_MAX_HANDLES) return SCE_MP3_ERROR_INVALID_HANDLE;
    return 0; /* releasing an unused handle number is not an error */
}

/* sceMp3Init(handle): parse the first frame header found within MP3_HEADER_SEARCH bytes of the
 * stream area (skipping, say, an ID3 tag) and fix the stream's format. */
static uint32_t h_Mp3Init(CpuState *s) {
    uint32_t handle = A0;
    Mp3Ctx *c = mp3_ctx(handle);
    if (!c) return mp3_missing(handle, SCE_MP3_ERROR_UNRESERVED_HANDLE);
    if (!c->auBuf) return SCE_MP3_ERROR_UNRESERVED_HANDLE;
    uint32_t area = c->auBuf + MP3_STREAM_WORKAREA;
    uint32_t hdr = 0;
    int found = 0;
    /* Inside the stream buffer validated at reserve (at least 8192 bytes). */
    for (uint32_t off = 0; off < MP3_HEADER_SEARCH; off++) {
        if (MEM_R8(area + off) == 0xffu && (MEM_R8(area + off + 1u) & 0xc0u) == 0xc0u) {
            hdr = 0xff000000u | ((uint32_t)MEM_R8(area + off + 1u) << 16) |
                  ((uint32_t)MEM_R8(area + off + 2u) << 8) | MEM_R8(area + off + 3u);
            found = 1;
            break;
        }
    }
    sched_delay_current(500);
    if (!found) return SCE_MP3_AVCODEC_ERROR_INVALID_DATA;
    int layer = (int)(hdr >> 17) & 3;
    int version = (int)(hdr >> 19) & 3;
    int bitrate = mp3_header_bitrate(version, layer, (int)(hdr >> 12) & 0xf);
    int rate = mp3_header_sample_rate(version, (int)(hdr >> 10) & 3);
    int channels = ((hdr >> 6) & 3) == 3 ? 1 : 2;
    if (bitrate <= 0 || rate < 0) return SCE_MP3_AVCODEC_ERROR_INVALID_DATA;
    uint32_t sdk = sr_sdkver_get(&g_sdk_version);
    if (sdk >= 0x06000000u && c->readPos < MP3_INIT_MIN_BYTES_SDK6)
        return SCE_MP3_KERNEL_ERROR_INVALID_VALUE;
    /* libmp3 accepts a rate other than 44.1 kHz only from a game compiled with SDK 3.09.05 or
     * later (it compares against 0x030904FF); 48 and 32 kHz otherwise come back as BAD_SAMPLE_RATE. */
    if (rate != 44100 && sdk <= 0x030904ffu) return SCE_MP3_ERROR_BAD_SAMPLE_RATE;
    c->samplingRate = rate;
    c->channels = channels;
    c->bitRate = bitrate;
    c->maxOutputSample = layer == 3 ? 384u : (layer == 2 || version == 3) ? 1152u : 576u;
    /* Frame count from the nominal frame size; like the PSP, padding slots are ignored and the
     * upper halves of the 64-bit positions are not used. */
    uint64_t bytes_per_second = (uint64_t)(c->maxOutputSample / 8u) * (uint64_t)bitrate * 1000u;
    uint64_t total = (c->endPos & 0xffffffffu) - (c->startPos & 0xffffffffu);
    c->frameNum = (int)((total * (uint64_t)rate) / bytes_per_second);
    c->version = version;
    return 0;
}

/* Decode the next frame into the next PCM half. Returns the PCM bytes reported (0 at the end of
 * the stream). */
static uint32_t mp3_decode_half(Mp3Ctx *c, uint32_t pcmAddr) {
    uint32_t half = c->pcmBufSize / 2u;
    uint32_t out = c->pcmBuf + (uint32_t)c->nextOutputHalf * half;
    if (pcmAddr) MEM_W32(pcmAddr, out);

    int16_t pcm[MP3_BRIDGE_MAX_PCM_VALUES];
    uint32_t pcm_bytes = 0;
    int all_added = c->readPos >= (int64_t)c->endPos;
    int end = c->readPos - c->available >= (int64_t)c->endPos;
    while (!end && c->srcLen) {
        int consumed = 0, samples = 0;
        int r = mp3_bridge_decode(c->dec, c->src + c->srcHead, (int)c->srcLen, pcm, &consumed,
                                  &samples, NULL);
        mp3_drop_source(c, (uint32_t)consumed);
        if (r == MP3_BRIDGE_OK) {
            c->sumDecodedSamples += (uint32_t)samples;
            pcm_bytes = (uint32_t)samples * 4u;
            break;
        }
        if (r == MP3_BRIDGE_BAD_FRAME && consumed > 0) continue;
        /* No complete frame left. Once the whole file has been added nothing can complete it,
         * so the remainder is not audio and the stream is over. */
        if (all_added) mp3_drop_source(c, c->srcLen);
        break;
    }
    /* The hardware rewinds in the same call that decodes the last frame. */
    end = c->readPos - c->available >= (int64_t)c->endPos;
    if (end && c->loopNum != 0) {
        c->sumDecodedSamples = 0;
        c->readPos = (int64_t)c->startPos;
        c->ringBase = c->readPos;
        if (c->loopNum > 0) c->loopNum--;
    }
    /* Inside the PCM buffer validated at reserve; a half holds a whole 1152-sample frame. */
    for (uint32_t i = 0; i < pcm_bytes / 2u; i++) MEM_W16(out + i * 2u, (uint16_t)pcm[i]);
    for (uint32_t i = pcm_bytes; i < half; i++) MEM_W8(out + i, 0u);
    c->nextOutputHalf ^= 1;
    if (pcm_bytes == 0 && !end) {
        /* Underrun: no frame is buffered. Like PPSSPP, the half is silence and counts as
         * decoded; what the PSP returns here is not measured. */
        static unsigned underruns;
        if (++underruns <= 8u) fprintf(stderr, "MP3: decode underrun, returned a half of silence\n");
        return half;
    }
    return pcm_bytes;
}

/* sceMp3Decode(handle, s16 **pcm): *pcm receives the address of the half just written. */
static uint32_t h_Mp3Decode(CpuState *s) {
    uint32_t handle = A0, pcmAddr = A1;
    Mp3Ctx *c = mp3_ctx(handle);
    if (!c) return mp3_missing(handle, SCE_MP3_ERROR_NOT_YET_INIT_HANDLE);
    if (c->version < 0 || !c->auBuf) return SCE_MP3_ERROR_NOT_YET_INIT_HANDLE;
    /* The PSP faults on a bad out-pointer; refuse before decoding instead (unmeasured). */
    if (pcmAddr && !sr_guest_span_writable(pcmAddr, 4u)) return SCE_MP3_ERROR_BAD_ADDR;
    uint32_t bytes = mp3_decode_half(c, pcmAddr);
    if (bytes) sched_delay_current(2400);
    return bytes;
}

static uint32_t h_Mp3CheckStreamDataNeeded(CpuState *s) {
    uint32_t handle = A0;
    Mp3Ctx *c = mp3_ctx(handle);
    if (!c) return mp3_missing(handle, SCE_MP3_ERROR_UNRESERVED_HANDLE);
    if (!c->auBuf) return SCE_MP3_ERROR_UNRESERVED_HANDLE;
    return mp3_bytes_needed(c) > 0 ? 1u : 0u;
}

/* sceMp3GetInfoToAddStreamData(handle, u8 **dst, int *towrite, int *srcpos). */
static uint32_t h_Mp3GetInfoToAddStreamData(CpuState *s) {
    uint32_t handle = A0, dstPtr = A1, sizePtr = A2, posPtr = A3;
    Mp3Ctx *c = mp3_ctx(handle);
    if (!c) return mp3_missing(handle, SCE_MP3_ERROR_UNRESERVED_HANDLE);
    if (!c->auBuf) return SCE_MP3_ERROR_UNRESERVED_HANDLE;
    int32_t need = mp3_bytes_needed(c);
    uint32_t dst = need ? c->auBuf + MP3_STREAM_WORKAREA + (uint32_t)mp3_write_offset(c) : 0u;
    uint32_t pos = need ? (uint32_t)c->readPos : 0u;
    /* Each out-pointer is optional: an unmapped one is skipped, as in PPSSPP. */
    if (dstPtr && sr_guest_span_writable(dstPtr, 4u)) MEM_W32(dstPtr, dst);
    if (sizePtr && sr_guest_span_writable(sizePtr, 4u)) MEM_W32(sizePtr, (uint32_t)need);
    if (posPtr && sr_guest_span_writable(posPtr, 4u)) MEM_W32(posPtr, pos);
    return 0;
}

/* sceMp3NotifyAddStreamData(handle, int size): the game wrote size bytes where
 * sceMp3GetInfoToAddStreamData pointed it. */
static uint32_t h_Mp3NotifyAddStreamData(CpuState *s) {
    uint32_t handle = A0;
    int32_t size = (int32_t)A1;
    Mp3Ctx *c = mp3_ctx(handle);
    if (!c) return mp3_missing(handle, SCE_MP3_ERROR_UNRESERVED_HANDLE);
    if (!c->auBuf) return SCE_MP3_ERROR_UNRESERVED_HANDLE;
    int32_t write_offset = mp3_write_offset(c);
    c->readPos += size;
    c->available += size;
    /* The positions follow the game's size even when it is negative or overruns the buffer;
     * only bytes that really sit in the stream area are taken. A span that is not taken is
     * reported by name, since the positions now count bytes the decoder does not hold. */
    if (size > 0 && (int64_t)MP3_STREAM_WORKAREA + write_offset + size > (int64_t)c->auBufSize) {
        s_mp3_notify_dropped++;
        fprintf(stderr, "MP3: handle %u added %d bytes at stream offset %d, past the stream area's "
                        "end at %d; not taken\n",
                handle, size, write_offset, (int)c->auBufSize - (int)MP3_STREAM_WORKAREA);
    } else if (size > 0) {
        if (c->srcLen + (uint32_t)size > c->srcCap) {
            s_mp3_notify_dropped++;
            fprintf(stderr, "MP3: handle %u added %d bytes past two unconsumed halves; not taken\n",
                    handle, size);
        } else {
            uint32_t from = c->auBuf + MP3_STREAM_WORKAREA + (uint32_t)write_offset;
            if (c->srcHead > c->srcCap - c->srcLen - (uint32_t)size) {
                memmove(c->src, c->src + c->srcHead, c->srcLen);
                c->srcHead = 0u;
            }
            uint8_t *tail = c->src + c->srcHead + c->srcLen;
            for (int32_t i = 0; i < size; i++)
                tail[i] = (uint8_t)MEM_R8(from + (uint32_t)i);
            c->srcLen += (uint32_t)size;
        }
    }
    return 0;
}

static uint32_t h_Mp3ResetPlayPosition(CpuState *s) {
    uint32_t handle = A0;
    Mp3Ctx *c = mp3_ctx(handle);
    if (!c) return mp3_missing(handle, SCE_MP3_ERROR_NOT_YET_INIT_HANDLE);
    if (c->version < 0 || !c->auBuf) return SCE_MP3_ERROR_NOT_YET_INIT_HANDLE;
    mp3_drop_source(c, c->srcLen);
    c->readPos = (int64_t)c->startPos;
    c->ringBase = c->readPos;
    c->available = 0;
    c->sumDecodedSamples = 0;
    mp3_bridge_reset(c->dec);
    return 0;
}

/* sceMp3ResetPlayPositionByFrame(handle, frame): seek to the nominal byte offset of frame. PPSSPP
 * reports the PSP landing one byte early for any frame but 0; the sync search covers it. */
static uint32_t h_Mp3ResetPlayPositionByFrame(CpuState *s) {
    uint32_t handle = A0, frame = A1;
    Mp3Ctx *c = mp3_ctx(handle);
    if (!c) return mp3_missing(handle, SCE_MP3_ERROR_NOT_YET_INIT_HANDLE);
    if (c->version < 0 || !c->auBuf) return SCE_MP3_ERROR_NOT_YET_INIT_HANDLE;
    if (frame >= (uint32_t)c->frameNum) return SCE_MP3_ERROR_BAD_RESET_FRAME;
    uint64_t bytes_per_second = (uint64_t)(c->maxOutputSample / 8u) * (uint64_t)c->bitRate * 1000u;
    mp3_drop_source(c, c->srcLen);
    c->readPos = (int64_t)c->startPos +
                 (int64_t)(((uint64_t)frame * bytes_per_second) / (uint64_t)c->samplingRate);
    if (frame) c->readPos -= 1;
    c->ringBase = c->readPos;
    c->available = 0;
    c->sumDecodedSamples = frame * c->maxOutputSample;
    mp3_bridge_reset(c->dec);
    return 0;
}

/* Stream counters: an unused handle is UNRESERVED. */
static Mp3Ctx *mp3_stream_ctx(uint32_t handle, uint32_t *err) {
    Mp3Ctx *c = mp3_ctx(handle);
    if (!c) { *err = mp3_missing(handle, SCE_MP3_ERROR_UNRESERVED_HANDLE); return NULL; }
    if (!c->auBuf) { *err = SCE_MP3_ERROR_UNRESERVED_HANDLE; return NULL; }
    return c;
}
static uint32_t h_Mp3GetSumDecodedSample(CpuState *s) {
    uint32_t err = 0;
    Mp3Ctx *c = mp3_stream_ctx(A0, &err);
    return c ? c->sumDecodedSamples : err;
}
static uint32_t h_Mp3GetLoopNum(CpuState *s) {
    uint32_t err = 0;
    Mp3Ctx *c = mp3_stream_ctx(A0, &err);
    return c ? (uint32_t)c->loopNum : err;
}
static uint32_t h_Mp3SetLoopNum(CpuState *s) {
    uint32_t err = 0;
    Mp3Ctx *c = mp3_stream_ctx(A0, &err);
    if (!c) return err;
    c->loopNum = (int32_t)A1 < 0 ? -1 : (int32_t)A1;
    return 0;
}

/* Format getters: an unused handle, or one before sceMp3Init, is NOT_YET_INIT; an argument-less
 * handle has no format and reads 0. */
static uint32_t mp3_format_value(uint32_t handle, int which) {
    Mp3Ctx *c = mp3_ctx(handle);
    if (!c) return mp3_missing(handle, SCE_MP3_ERROR_NOT_YET_INIT_HANDLE);
    if (c->version < 0) return SCE_MP3_ERROR_NOT_YET_INIT_HANDLE;
    if (!c->auBuf) return 0;
    switch (which) {
    case 0: return c->maxOutputSample;
    case 1: return (uint32_t)c->channels;
    case 2: return (uint32_t)c->bitRate;
    default: return (uint32_t)c->samplingRate;
    }
}
static uint32_t h_Mp3GetMaxOutputSample(CpuState *s) { return mp3_format_value(A0, 0); }
static uint32_t h_Mp3GetMp3ChannelNum(CpuState *s) { return mp3_format_value(A0, 1); }
static uint32_t h_Mp3GetBitRate(CpuState *s) { return mp3_format_value(A0, 2); }
static uint32_t h_Mp3GetSamplingRate(CpuState *s) { return mp3_format_value(A0, 3); }

static uint32_t h_Mp3GetFrameNum(CpuState *s) {
    uint32_t handle = A0;
    Mp3Ctx *c = mp3_ctx(handle);
    if (!c) return mp3_missing(handle, SCE_MP3_ERROR_NOT_YET_INIT_HANDLE);
    if (c->version < 0 || !c->auBuf) return SCE_MP3_ERROR_NOT_YET_INIT_HANDLE;
    return (uint32_t)c->frameNum;
}

/* Before sceMp3Init this reports UNRESERVED rather than NOT_YET_INIT; PPSSPP keeps that code
 * from the hardware tests while noting it looks wrong. */
static uint32_t h_Mp3GetMPEGVersion(CpuState *s) {
    uint32_t handle = A0;
    Mp3Ctx *c = mp3_ctx(handle);
    if (!c) return mp3_missing(handle, SCE_MP3_ERROR_UNRESERVED_HANDLE);
    if (c->version < 0) return SCE_MP3_ERROR_UNRESERVED_HANDLE;
    if (!c->auBuf) return 0;
    return (uint32_t)c->version;
}

/* ---- sceMp3 low-level pair (#2640) ---------------------------------------------------------
 * sceMp3LowLevelInit(handle, unknown) and sceMp3LowLevelDecode(handle, src, u32 *srcUsed,
 * s16 *pcm, u32 *pcmBytes): a game that manages its own stream decodes one frame at a time from
 * its own buffer.
 *
 * PPSSPP-derived, not PSP-measured: hrydgard/ppsspp 0028f30da6784570264a41ef6cce1c3963692ea7,
 * Core/HLE/sceMp3.cpp, sceMp3LowLevelInit and sceMp3LowLevelDecode (GPL-2.0-or-later, Copyright
 * (c) 2012- PPSSPP Project). Taken from there:
 *   - Init accepts any handle number the caller chooses, needs no sceMp3InitResource, replaces a
 *     context already held under that number (a reserved one included), ignores its second
 *     argument, and returns 0 after a 600 us delay.
 *   - Decode on a number with no context is INVALID_HANDLE (0x80671001); a bad argument pointer
 *     is -1; otherwise it decodes 4096 source bytes into interleaved stereo s16 (a mono frame on
 *     both channels), writes the source bytes used and the PCM bytes (samples * 4), and returns
 *     0, also when no frame came out. A reserved handle with no low-level Init decodes with its
 *     own decoder.
 *   - Release and sceMp3TermResource free low-level contexts; a reserve skips their numbers.
 * The per-call bytes come from the decoder PPSSPP ships with: its bundled FFmpeg (submodule at
 * b87f7c6d522d, libavcodec 57.24.102, which takes the avcodec_decode_audio4 path of
 * Core/HW/SimpleAudioDec.cpp FFmpegAudioDecoder::Decode), libavcodec/mpegaudiodec_template.c
 * decode_frame: leading zero bytes are skipped; the frame that starts after them is decoded and
 * the zeros plus that frame are the bytes used; fewer than 4 bytes left, or a non-zero start that
 * is no valid header (an ID3v2 tag, a free-format frame), is a decoder failure (0 used, no PCM);
 * an ID3v1 "TAG" start is discarded with the rest of the window after the zeros (no PCM); a frame
 * that decodes to an error is consumed with no PCM. (A PPSSPP build against a system libavcodec
 * of 57.48.101 or later reports the whole 4096-byte window instead; the bundled build is the
 * reference here.)
 * JPCSP 00ac4d6daedd89c0492093ae83fb0d3d819af414 (src/jpcsp/HLE/modules/sceMp3.java and
 * media/codec/mp3/Mp3Decoder.java) agrees on the stereo output, on the bytes used for a frame after
 * leading zeros, on decoding with a reserved handle's context and on the 0 result for a frame; it
 * differs elsewhere: it takes only a reserved handle 0 or 1 (the caller-chosen number here follows
 * PPSSPP, as #2640 asks), reads up to 10000 bytes, and returns 0x80672001 where PPSSPP's decoder
 * fails or discards a tag. Where the two disagree this code follows PPSSPP's bundled build.
 * Not modelled, a named stop: a frame that starts inside the window but ends past it (the
 * reference decodes it truncated).
 * Local differences, not measured: the 4096 source bytes and 4608 PCM bytes (the largest frame)
 * must be mapped guest memory before anything is read or written, where PPSSPP checks the first
 * byte of each (each refusal is noted once); a low-level context does not count against the two
 * reserved handles, and the stream and format calls answer a low-level number as an unused one,
 * where PPSSPP finds the context in its one map. */
#define MP3_LOW_LEVEL_WINDOW 4096u
#define MP3_LOW_LEVEL_PCM_MAX ((uint32_t)MP3_BRIDGE_MAX_PCM_VALUES * 2u)

static void mp3_ll_note_first_use(int *noted, const char *api) {
    if (*noted) return;
    *noted = 1;
    fprintf(stderr, "HLE: PPSSPP-derived, not PSP-measured: %s (hrydgard/ppsspp 0028f30da678, "
                    "Core/HLE/sceMp3.cpp)\n", api);
}

static uint32_t h_Mp3LowLevelInit(CpuState *s) {
    static int noted;
    uint32_t handle = A0; /* A1 is not used */
    mp3_ll_note_first_use(&noted, "sceMp3LowLevelInit");
    if (handle < MP3_MAX_HANDLES && s_mp3[handle].used) mp3_free(&s_mp3[handle]);
    Mp3LowLevel *e = mp3_ll_find(handle);
    if (e) {
        mp3_bridge_reset(e->dec); /* PPSSPP replaces the context: a fresh decoder */
    } else {
        Mp3Bridge *dec = NULL;
        if (s_mp3_ll_count == s_mp3_ll_cap) {
            uint32_t cap = s_mp3_ll_cap ? s_mp3_ll_cap * 2u : 4u;
            Mp3LowLevel *grown = (Mp3LowLevel *)realloc(s_mp3_ll, cap * sizeof(*grown));
            if (!grown) {
                fprintf(stderr, "MP3: host allocation failed for low-level handle 0x%x\n", handle);
                return SCE_MP3_ERROR_NO_RESOURCE_AVAIL;
            }
            s_mp3_ll = grown;
            s_mp3_ll_cap = cap;
        }
        if (mp3_bridge_create(&dec) != 0) {
            fprintf(stderr, "MP3: host allocation failed for low-level handle 0x%x\n", handle);
            return SCE_MP3_ERROR_NO_RESOURCE_AVAIL;
        }
        s_mp3_ll[s_mp3_ll_count].handle = handle;
        s_mp3_ll[s_mp3_ll_count].dec = dec;
        s_mp3_ll_count++;
    }
    sched_delay_current(600);
    return 0;
}

static uint32_t h_Mp3LowLevelDecode(CpuState *s) {
    static int noted, bad_span_noted;
    static unsigned misses;
    uint32_t handle = A0, src = A1, usedAddr = A2, pcmAddr = A3, bytesAddr = stack_arg(s, 0);
    mp3_ll_note_first_use(&noted, "sceMp3LowLevelDecode");
    Mp3LowLevel *e = mp3_ll_find(handle);
    Mp3Bridge *dec = e ? e->dec : NULL;
    if (!dec && handle < MP3_MAX_HANDLES && s_mp3[handle].used) dec = s_mp3[handle].dec;
    if (!dec) return SCE_MP3_ERROR_INVALID_HANDLE;
    if (!src || !usedAddr || !pcmAddr || !bytesAddr ||
        !sr_guest_span_readable(src, MP3_LOW_LEVEL_WINDOW) || !sr_guest_span_writable(usedAddr, 4u) ||
        !sr_guest_span_writable(pcmAddr, MP3_LOW_LEVEL_PCM_MAX) || !sr_guest_span_writable(bytesAddr, 4u)) {
        if (!bad_span_noted) {
            bad_span_noted = 1;
            fprintf(stderr, "HLE: sceMp3LowLevelDecode handle 0x%x: an argument span is not mapped "
                            "guest memory (src 0x%08x, used 0x%08x, pcm 0x%08x, bytes 0x%08x); "
                            "returned -1 (PPSSPP-derived, not PSP-measured)\n",
                    handle, src, usedAddr, pcmAddr, bytesAddr);
        }
        return 0xffffffffu;
    }

    uint8_t in[MP3_LOW_LEVEL_WINDOW];
    for (uint32_t i = 0; i < MP3_LOW_LEVEL_WINDOW; i++) in[i] = (uint8_t)MEM_R8(src + i);
    /* libavcodec decode_frame, as PPSSPP's bundled FFmpeg runs it (see the block comment). */
    uint32_t skipped = 0;
    while (skipped < MP3_LOW_LEVEL_WINDOW && in[skipped] == 0u) skipped++;
    const uint32_t left = MP3_LOW_LEVEL_WINDOW - skipped;
    uint32_t used = 0, pcm_bytes = 0;
    const char *why = NULL;
    int16_t pcm[MP3_BRIDGE_MAX_PCM_VALUES];
    Mp3BridgeHeader h;
    if (left < 4u) {
        why = "no frame header after the leading zero bytes";
    } else if (in[skipped] == 'T' && in[skipped + 1u] == 'A' && in[skipped + 2u] == 'G') {
        used = left;
        why = "an ID3v1 tag is discarded with the rest of the window";
    } else if (mp3_bridge_parse_header(in + skipped, &h) != 0) {
        why = "the bytes after the leading zeros are no frame header";
    } else if ((uint32_t)h.frame_bytes > left) {
        return hle_unmodelled_stop(hle_import_name(sr_last_nid),
                                   "handle 0x%x: the %d-byte frame at window offset %u runs past "
                                   "the 4096-byte window; the reference decodes it truncated, "
                                   "which is not modelled",
                                   handle, h.frame_bytes, skipped);
    } else {
        int took = 0, samples = 0;
        /* Exactly the frame: the bridge then decodes it without looking for a next header. */
        int r = mp3_bridge_decode(dec, in + skipped, h.frame_bytes, pcm, &took, &samples, NULL);
        if (r == MP3_BRIDGE_OK || r == MP3_BRIDGE_BAD_FRAME) used = skipped + (uint32_t)h.frame_bytes;
        if (r == MP3_BRIDGE_OK) pcm_bytes = (uint32_t)samples * 4u;
        else why = "the frame decoded to no samples";
    }
    if (why && ++misses <= 8u)
        fprintf(stderr, "MP3: sceMp3LowLevelDecode handle 0x%x: %s (%u bytes used, no PCM)\n",
                handle, why, used);
    /* Inside the PCM span validated above. */
    for (uint32_t i = 0; i < pcm_bytes / 2u; i++) MEM_W16(pcmAddr + i * 2u, (uint16_t)pcm[i]);
    MEM_W32(usedAddr, used);
    MEM_W32(bytesAddr, pcm_bytes);
    return 0;
}

/* sceKernelLoadExec: the next program starts with the library uninitialized and no handle
 * reserved. A handle's buffers lie in the old program's partition, which the next program
 * reuses, so its decoder and source copy go with it. */
void hle_mp3_guest_reset(void) {
    for (uint32_t i = 0; i < MP3_MAX_HANDLES; i++)
        if (s_mp3[i].used) mp3_free(&s_mp3[i]);
    mp3_ll_free_all();
    s_mp3_resource_inited = 0;
}

#ifdef SR_HLE_THREAD_SELFTEST
/* Test builds only: put the library back to its boot state between cases. */
void sr_hle_test_mp3_reset(void) {
    hle_mp3_guest_reset();
    s_mp3_notify_dropped = 0u;
}
uint32_t sr_hle_test_mp3_notify_dropped(void) { return s_mp3_notify_dropped; }
#endif

void hle_register_mp3_handlers(void) {
    /* sceMp3: the stream/handle lifecycle above. */
    sr_hle_register(0x35750070u, "sceMp3InitResource", h_Mp3InitResource);
    sr_hle_register(0x3c2fa058u, "sceMp3TermResource", h_Mp3TermResource);
    sr_hle_register(0x07ec321au, "sceMp3ReserveMp3Handle", h_Mp3ReserveMp3Handle);
    sr_hle_register(0xf5478233u, "sceMp3ReleaseMp3Handle", h_Mp3ReleaseMp3Handle);
    sr_hle_register(0x44e07129u, "sceMp3Init", h_Mp3Init);
    sr_hle_register(0xd021c0fbu, "sceMp3Decode", h_Mp3Decode);
    sr_hle_register(0xd0a56296u, "sceMp3CheckStreamDataNeeded", h_Mp3CheckStreamDataNeeded);
    sr_hle_register(0xa703fe0fu, "sceMp3GetInfoToAddStreamData", h_Mp3GetInfoToAddStreamData);
    sr_hle_register(0x0db149f4u, "sceMp3NotifyAddStreamData", h_Mp3NotifyAddStreamData);
    sr_hle_register(0x2a368661u, "sceMp3ResetPlayPosition", h_Mp3ResetPlayPosition);
    sr_hle_register(0x0840e808u, "sceMp3ResetPlayPositionByFrame", h_Mp3ResetPlayPositionByFrame);
    sr_hle_register(0x354d27eau, "sceMp3GetSumDecodedSample", h_Mp3GetSumDecodedSample);
    sr_hle_register(0xd8f54a51u, "sceMp3GetLoopNum", h_Mp3GetLoopNum);
    sr_hle_register(0x3cef484fu, "sceMp3SetLoopNum", h_Mp3SetLoopNum);
    sr_hle_register(0x87c263d1u, "sceMp3GetMaxOutputSample", h_Mp3GetMaxOutputSample);
    sr_hle_register(0x7f696782u, "sceMp3GetMp3ChannelNum", h_Mp3GetMp3ChannelNum);
    sr_hle_register(0x87677e40u, "sceMp3GetBitRate", h_Mp3GetBitRate);
    sr_hle_register(0x8f450998u, "sceMp3GetSamplingRate", h_Mp3GetSamplingRate);
    sr_hle_register(0x3548aec8u, "sceMp3GetFrameNum", h_Mp3GetFrameNum);
    sr_hle_register(0xae6d2027u, "sceMp3GetMPEGVersion", h_Mp3GetMPEGVersion);
    /* The low-level pair: PPSSPP-derived, not PSP-measured (see h_Mp3LowLevelInit). */
    sr_hle_register(0x1b839b83u, "sceMp3LowLevelInit", h_Mp3LowLevelInit);
    sr_hle_register(0xe3ee2c81u, "sceMp3LowLevelDecode", h_Mp3LowLevelDecode);
    /* Not modelled: the module entry points are not called by games. Refused by name with the
     * non-kernel library code (SCE_KERNEL_ERROR_ERRNO_FUNCTION_NOT_SUPPORTED) rather than faked. */
    sr_hle_register_unsupported(0x8ab81558u, "sceMp3StartEntry", 0x80010086u);
    sr_hle_register_unsupported(0x732b042au, "sceMp3EndEntry", 0x80010086u);
}

void hle_register_atrac_handlers(void) {
    /* sceAtrac3plus (control flow only; silence output). */
    sr_hle_register(0x7a20e7af, "sceAtracSetDataAndGetID", h_AtracSetDataAndGetID);
    sr_hle_register(0x61eb33f5, "sceAtracReleaseAtracID", h_AtracReleaseAtracID);
    sr_hle_register(0x6a8c3cd5, "sceAtracDecodeData", h_AtracDecodeData);
    sr_hle_register(0x9ae849a7, "sceAtracGetRemainFrame", h_AtracGetRemainFrame);
    sr_hle_register(0x5d268707, "sceAtracGetStreamDataInfo", h_AtracGetStreamDataInfo);
    sr_hle_register(0x7db31251, "sceAtracAddStreamData", h_AtracAddStreamData);
    sr_hle_register(0xe23e3a35, "sceAtracGetNextDecodePosition", h_AtracGetNextDecodePosition);
    sr_hle_register(0xa2bba8be, "sceAtracGetSoundSample", h_AtracGetSoundSample);
    sr_hle_register(0xfaa4f89b, "sceAtracGetLoopStatus", h_AtracGetLoopStatus);
    sr_hle_register(0x868120b5, "sceAtracSetLoopNum", h_AtracSetLoopNum);
    sr_hle_register(0x644e5607, "sceAtracResetPlayPosition", h_AtracResetPlayPosition);
    /* Additional sceAtrac handlers (TD-24 batch 4) */
    sr_hle_register(0x132f1eca, "sceAtracReinit", h_AtracReinit);
    sr_hle_register(0x0fae370e, "sceAtracSetHalfwayBufferAndGetID", h_AtracSetHalfwayBufferAndGetID);
    sr_hle_register(0x3f6e26b5, "sceAtracSetHalfwayBuffer", h_AtracSetHalfwayBuffer);
    sr_hle_register(0x0e2a73ab, "sceAtracSetData", h_AtracSetData);
    sr_hle_register(0x780f88d1, "sceAtracGetAtracID", h_AtracGetAtracID);
    sr_hle_register(0x2dd3e298, "sceAtracGetBufferInfoForResetting", h_AtracGetBufferInfoForResetting);
    sr_hle_register(0xca3ca3d2, "sceAtracGetBufferInfoForReseting", h_AtracGetBufferInfoForResetting);
    /* The NID is 0x31668baa (the canonical NID in src/rt/nid_names.h,
     * reproducible as sha1(name)[0:4]), not 0x31668bba, a single-nibble
     * transcription error: no guest import carries that typo, so registering
     * it would leave a real sceAtracGetChannel call an unhandled-NID miss.
     * TD-24 batch 3 models it with h_AtracGetChannel (parsed fmt channels);
     * sceAtracGetOutputChannel reports the channels DecodeData writes (#286
     * tracks the remaining mono-to-stereo output mapping). */
    sr_hle_register(0x31668baa, "sceAtracGetChannel", h_AtracGetChannel);
    sr_hle_register(0x36faabfb, "sceAtracGetNextSample", h_AtracGetNextSample);
    sr_hle_register(0xa554a158, "sceAtracGetBitrate", h_AtracGetBitrate);
    sr_hle_register(0xb3b5d042, "sceAtracGetOutputChannel", h_AtracGetOutputChannel);
    sr_hle_register(0xd6a5f2f7, "sceAtracGetMaxSample", h_AtracGetMaxSample);
    sr_hle_register(0x5622b7c1, "sceAtracSetAA3DataAndGetID", h_AtracSetAA3DataAndGetID);
    sr_hle_register(0x5dd66588, "sceAtracSetAA3HalfwayBufferAndGetID", h_AtracSetAA3HalfwayBufferAndGetID);
    sr_hle_register(0x472e3825, "sceAtracSetMOutDataAndGetID", h_AtracSetMOutDataAndGetID);
    sr_hle_register(0x5cf9d852, "sceAtracSetMOutHalfwayBuffer", h_AtracSetMOutHalfwayBuffer);
    sr_hle_register(0x9cd7de03, "sceAtracSetMOutHalfwayBufferAndGetID", h_AtracSetMOutHalfwayBufferAndGetID);
    sr_hle_register(0xf6837a1a, "sceAtracSetMOutData", h_AtracSetMOutData);
    sr_hle_register(0x83bf7afd, "sceAtracSetSecondBuffer", h_AtracSetSecondBuffer);
    sr_hle_register(0x83e85ea0, "sceAtracGetSecondBufferInfo", h_AtracGetSecondBufferInfo);
    sr_hle_register(0xd5c28cc0, "sceAtracEndEntry", h_AtracEndEntry);
    sr_hle_register_unsupported(0xd1f59fdb, "sceAtracStartEntry", 0x80630004u); /* ATRAC invalid codec type */
    sr_hle_register(0xeca32a99, "sceAtracIsSecondBufferNeeded", h_AtracIsSecondBufferNeeded);
    sr_hle_register(0xe88f759b, "sceAtracGetInternalErrorInfo", h_AtracGetInternalErrorInfo);
    sr_hle_register(0x231fc6b7, "_sceAtracGetContextAddress", h_AtracGetContextAddress);
    sr_hle_register_unsupported(0x1575d64b, "sceAtracLowLevelInitDecoder", 0x80630004u); /* ATRAC invalid codec type */
    sr_hle_register_unsupported(0x0c116e1b, "sceAtracLowLevelDecode", 0x80630004u); /* ATRAC invalid codec type */
}
