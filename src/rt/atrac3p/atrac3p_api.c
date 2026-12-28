/*
// SPDX-License-Identifier: LGPL-2.1-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors
//
 ** Nakagawa-authored thin C wrappers for the standalone ATRAC3+ and plain
 * ATRAC3 decoders (PR-A).
 *
 * This file is NOT imported FFmpeg code (the provenance ledger still files it
 * under the decoder import's record; see PROVENANCE.md, Authored API layer).
 * It provides:
 *  - av_log()/av_vlog(): the only libavutil symbols the imported subset
 *    calls that FFmpeg defines in libavutil/log.c (not imported). Like
 *    upstream's default av_log_level (AV_LOG_INFO), messages above
 *    AV_LOG_INFO (verbose, debug, trace) are dropped. Each kept call is
 *    written as one line: prefixed "atrac3p: ", ended with a newline when the
 *    format has none, and handed to the log sink (stderr unless
 *    atrac3p_set_log_sink() installed another).
 *  - the thin C ABI (create / decode-to-s16 / reset / flush / destroy)
 *    that PR-B (PSP HLE integration) will consume. No C++ exceptions
 *    cross this boundary, no PSP HLE state is held here, and no guest
 *    pointers ever reach the decoder.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <math.h>

#include "atrac3p_api.h"
#include "libavutil/mem.h"
#include "libavutil/error.h"
#include "libavutil/log.h"

/* ------------------------------------------------------------------ */
/* av_log()/av_vlog() implementation (see header comment)             */
/* ------------------------------------------------------------------ */

static atrac3p_log_sink g_log_sink;
static void *g_log_opaque;

void atrac3p_set_log_sink(atrac3p_log_sink sink, void *opaque)
{
    g_log_sink = sink;
    g_log_opaque = opaque;
}

void av_vlog(void *avcl, int level, const char *fmt, va_list vl)
{
    static const char prefix[] = "atrac3p: ";
    char line[512];
    size_t len;
    int n;

    (void)avcl;
    if (level > AV_LOG_INFO || !fmt)
        return;
    memcpy(line, prefix, sizeof(prefix));
    len = sizeof(prefix) - 1;
    n = vsnprintf(line + len, sizeof(line) - len - 1, fmt, vl);
    if (n < 0)
        return;
    /* vsnprintf stores at most sizeof(line) - len - 2 characters, so a
     * terminator always fits after a truncated message. */
    len = strlen(line);
    if (line[len - 1] != '\n') {
        line[len++] = '\n';
        line[len] = '\0';
    }
    if (g_log_sink)
        g_log_sink(line, g_log_opaque);
    else
        fputs(line, stderr);
}

void av_log(void *avcl, int level, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    av_vlog(avcl, level, fmt, ap);
    va_end(ap);
}

/* ------------------------------------------------------------------ */
/* Thin C ABI                                                          */
/* ------------------------------------------------------------------ */

struct Atrac3pHandle {
    AVCodecContext avctx;
    float *pcm;                          /* channels x 2048 planar float   */
    float *planes[ATRAC3P_MAX_CHANNELS]; /* per-channel pointers into pcm  */
    uint8_t *scratch;                    /* frame_size + padding, zeroed   */
    int frame_size;                      /* validated block_align          */
};

int atrac3p_create(int channels, int block_align, Atrac3pHandle **out)
{
    Atrac3pHandle *h;
    int ch, ok_channels;

    if (!out)
        return AVERROR(EINVAL);

    *out = NULL;

    switch (channels) {
    case 1:
    case 2:
    case 3:
    case 4:
    case 6:
    case 7:
    case 8:
        ok_channels = 1;
        break;
    default:
        ok_channels = 0;
        break;
    }

    if (!ok_channels)
        return AVERROR(EINVAL);

    if (block_align <= 0)
        return AVERROR(EINVAL);

    h = av_mallocz(sizeof(*h));
    if (!h)
        return AVERROR(ENOMEM);

    h->pcm = av_mallocz((size_t)channels * ATRAC3P_FRAME_SAMPLES * sizeof(float));
    if (!h->pcm)
        goto fail;

    h->scratch = av_mallocz((size_t)block_align + ATRAC3P_PADDING_SIZE);
    if (!h->scratch)
        goto fail;

    for (ch = 0; ch < channels; ch++)
        h->planes[ch] = h->pcm + (size_t)ch * ATRAC3P_FRAME_SAMPLES;

    h->avctx.priv_data = av_mallocz(atrac3p_context_size());
    if (!h->avctx.priv_data)
        goto fail;

    h->avctx.channels      = channels;
    h->avctx.block_align   = block_align;
    h->avctx.flags         = AV_CODEC_FLAG_BITEXACT;
    h->avctx.codec_id      = AV_CODEC_ID_ATRAC3P;
    h->frame_size          = block_align;

    if (atrac3p_init(&h->avctx) < 0)
        goto fail;

    *out = h;
    return 0;

fail:
    atrac3p_destroy(h);
    return AVERROR(ENOMEM);
}

/*
 * Decode one frame to interleaved signed-16 PCM.
 *
 *   frame      - exactly h->frame_size bytes of ATRAC3+ data (copied into
 *                the padded scratch buffer before decoding).
 *   pcm_out    - receives channels x ATRAC3P_FRAME_SAMPLES interleaved
 *                samples; the caller must provide capacity
 *                channels * ATRAC3P_FRAME_SAMPLES int16 values.
 *   samples_out- receives ATRAC3P_FRAME_SAMPLES on success, 0 on failure.
 *
 * Returns the number of frame bytes consumed on success (always
 * h->frame_size for well-formed input) or a negative AVERROR_* code.
 *
 * PCM conversion: float [0..1] planes are scaled by 32768, saturated to
 * int16 and rounded with lrintf() (atrac3p_pcm_sample()). Bit-exact DSP
 * (AV_CODEC_FLAG_BITEXACT) is forced at create time so output is
 * deterministic on the supported platform set; the conversion step itself is
 * integer-deterministic.
 */
int atrac3p_decode(Atrac3pHandle *h, const uint8_t *frame, int frame_size,
                   int16_t *pcm_out, int *samples_out)
{
    float *planes[ATRAC3P_MAX_CHANNELS];
    int ret, nb_samples, ch, i;
    int channels;

    /* Validate every argument BEFORE touching h: a NULL handle must be
     * rejected without dereferencing it (the previous ordering read
     * h->avctx.channels up front and segfaulted on NULL). */
    if (!h || !frame || !pcm_out || !samples_out)
        return AVERROR(EINVAL);

    channels = h->avctx.channels;
    *samples_out = 0;

    /* A zero-length "frame" must not decode as a success with 2048 phantom
     * zero samples; the PSP contract always has block_align >= 1. */
    if (frame_size <= 0 || frame_size > h->frame_size)
        return AVERROR(EINVAL);

    memset(h->scratch, 0, (size_t)h->frame_size + ATRAC3P_PADDING_SIZE);
    memcpy(h->scratch, frame, (size_t)frame_size);

    for (ch = 0; ch < channels; ch++)
        planes[ch] = h->planes[ch];

    ret = atrac3p_decode_frame(&h->avctx, planes, &nb_samples,
                               h->scratch, frame_size);
    if (ret < 0)
        return ret;

    for (ch = 0; ch < channels; ch++) {
        const float *p = h->planes[ch];
        for (i = 0; i < ATRAC3P_FRAME_SAMPLES; i++)
            pcm_out[(size_t)i * channels + ch] = atrac3p_pcm_sample(p[i]);
    }

    *samples_out = nb_samples;
    return ret;
}

/* One scaled sample to s16. The float is clamped to the int16 range before
 * lrintf(), whose result is unspecified outside the range of long (32 bits
 * on Windows) and for inf or NaN, so out-of-range decoder output saturates
 * instead of wrapping; NaN gives 0. */
static int16_t pcm_s16_from_scaled(float x)
{
    if (isnan(x))
        return 0;
    return av_clip_int16(lrintf(av_clipf(x, -32768.0f, 32767.0f)));
}

int16_t atrac3p_pcm_sample(float v)
{
    return pcm_s16_from_scaled(v * 32768.0f);
}

/*
 * Reset all decoder history/state to the post-create state. Used by the
 * PSP integration when a new stream is set up. Also exposed as
 * atrac3p_flush(); the two are the same primitive.
 */
int atrac3p_reset(Atrac3pHandle *h)
{
    if (!h)
        return AVERROR(EINVAL);

    atrac3p_flush_context(&h->avctx);
    return 0;
}

int atrac3p_flush(Atrac3pHandle *h)
{
    return atrac3p_reset(h);
}

/* The handle's own buffers (pcm, scratch) are written anew by every decode. */
int atrac3p_state(Atrac3pHandle *h, atrac3p_state_move move, void *opaque)
{
    if (!h || !move)
        return AVERROR(EINVAL);
    return atrac3p_context_state(&h->avctx, move, opaque);
}

void atrac3p_destroy(Atrac3pHandle *h)
{
    if (!h)
        return;

    if (h->avctx.priv_data)
        atrac3p_close(&h->avctx);

    av_freep(&h->avctx.priv_data);
    av_freep(&h->pcm);
    av_freep(&h->scratch);
    av_freep(&h);
}

/* ------------------------------------------------------------------ */
/* Plain ATRAC3 (AT3) API                                              */
/* ------------------------------------------------------------------ */

struct Atrac3Handle {
    AVCodecContext avctx;
    float *pcm;
    float *planes[ATRAC3_MAX_CHANNELS];
    uint8_t *scratch;
    uint8_t extradata[14];
    int frame_size;
    int decode_error;
};

static unsigned atrac3_le16(const uint8_t *p)
{
    return (unsigned)p[0] | (unsigned)p[1] << 8;
}

int atrac3_config_valid(int format_tag, int channels, int block_align,
                        const uint8_t *extradata, int extradata_size)
{
    unsigned coding_mode, frame_factor;

    /* Accept the 14-byte WAV extension exactly as the pinned FFmpeg n4.4
     * atrac3_decode_init does: words [0-1], [2-5] (samples per channel),
     * [8-9] and [12-13] are not validated there, and no PSP measurement
     * pins them, so they are not gates here either. */
    if (format_tag != 0x0270 || (channels != 1 && channels != 2) ||
        !extradata || extradata_size != 14 || block_align <= 0 ||
        block_align > 4096)
        return 0;
    coding_mode = atrac3_le16(extradata + 6);
    frame_factor = atrac3_le16(extradata + 10);
    if (frame_factor == 0u || (coding_mode && channels != 2))
        return 0;
    return block_align == 96 * channels * (int)frame_factor ||
           block_align == 152 * channels * (int)frame_factor ||
           block_align == 192 * channels * (int)frame_factor;
}

int atrac3_create(int channels, int block_align, const uint8_t *extradata,
                  Atrac3Handle **out)
{
    Atrac3Handle *h;
    int ch, ret;

    if (!out)
        return AVERROR(EINVAL);
    *out = NULL;
    if (!atrac3_config_valid(0x0270, channels, block_align, extradata, 14))
        return AVERROR(EINVAL);

    h = av_mallocz(sizeof(*h));
    if (!h)
        return AVERROR(ENOMEM);
    h->pcm = av_mallocz((size_t)channels * ATRAC3_FRAME_SAMPLES * sizeof(float));
    h->scratch = av_mallocz((size_t)block_align + ATRAC3P_PADDING_SIZE);
    h->avctx.priv_data = av_mallocz(atrac3_context_size());
    if (!h->pcm || !h->scratch || !h->avctx.priv_data) {
        ret = AVERROR(ENOMEM);
        goto fail;
    }

    for (ch = 0; ch < channels; ch++)
        h->planes[ch] = h->pcm + (size_t)ch * ATRAC3_FRAME_SAMPLES;
    memcpy(h->extradata, extradata, sizeof(h->extradata));
    h->frame_size = block_align;
    h->avctx.channels = channels;
    h->avctx.block_align = block_align;
    h->avctx.flags = AV_CODEC_FLAG_BITEXACT;
    h->avctx.codec_id = AV_CODEC_ID_ATRAC3;
    h->avctx.extradata = h->extradata;
    h->avctx.extradata_size = (int)sizeof(h->extradata);

    ret = atrac3_init(&h->avctx);
    if (ret < 0)
        goto fail;
    *out = h;
    return 0;

fail:
    atrac3_destroy(h);
    return ret;
}

/* One plain-AT3 output sample. FFmpeg's ATRAC3 core produces the PSP decoder's waveform with
 * the opposite sign: MEASURED on a PSP-3000 (firmware 6.61, #1096, probe `at3-decode`), 142 of
 * the 144 probe samples of decode calls 2-25 equal the negated host sample within 8 steps, and
 * none equals it unnegated. So the core's float is negated, then scaled like ATRAC3+ above. */
int16_t atrac3_pcm_sample(float v)
{
    return pcm_s16_from_scaled(-v * 32768.0f);
}

int atrac3_decode(Atrac3Handle *h, const uint8_t *frame, int frame_size,
                  int16_t *pcm_out, int *samples_out)
{
    int ret, samples, ch, i;

    if (!h || !frame || !pcm_out || !samples_out)
        return AVERROR(EINVAL);
    *samples_out = 0;
    if (frame_size != h->frame_size)
        return AVERROR(EINVAL);
    if (h->decode_error < 0)
        return h->decode_error;

    memset(h->scratch, 0, (size_t)h->frame_size + ATRAC3P_PADDING_SIZE);
    memcpy(h->scratch, frame, (size_t)frame_size);
    ret = atrac3_decode_frame(&h->avctx, h->planes, &samples,
                              h->scratch, frame_size);
    if (ret < 0) {
        h->decode_error = ret;
        return ret;
    }
    if (samples != ATRAC3_FRAME_SAMPLES) {
        h->decode_error = AVERROR_INVALIDDATA;
        return h->decode_error;
    }

    for (ch = 0; ch < h->avctx.channels; ch++) {
        const float *p = h->planes[ch];
        for (i = 0; i < ATRAC3_FRAME_SAMPLES; i++)
            pcm_out[(size_t)i * h->avctx.channels + ch] = atrac3_pcm_sample(p[i]);
    }
    *samples_out = samples;
    return ret;
}

int atrac3_reset(Atrac3Handle *h)
{
    int ret;
    if (!h)
        return AVERROR(EINVAL);
    atrac3_close(&h->avctx);
    memset(h->avctx.priv_data, 0, atrac3_context_size());
    ret = atrac3_init(&h->avctx);
    if (ret >= 0)
        h->decode_error = 0;
    else
        h->decode_error = ret;
    return ret;
}

int atrac3_state(Atrac3Handle *h, atrac3p_state_move move, void *opaque)
{
    int ret;
    if (!h || !move)
        return AVERROR(EINVAL);
    if ((ret = move(opaque, &h->decode_error, sizeof(h->decode_error))) < 0)
        return ret;
    if (h->decode_error > 0)
        return AVERROR_INVALIDDATA;
    if (h->decode_error < 0) /* only a reset ends this, and it begins the history again */
        return 0;
    return atrac3_context_state(&h->avctx, move, opaque);
}

void atrac3_destroy(Atrac3Handle *h)
{
    if (!h)
        return;
    if (h->avctx.priv_data)
        atrac3_close(&h->avctx);
    av_freep(&h->avctx.priv_data);
    av_freep(&h->pcm);
    av_freep(&h->scratch);
    av_freep(&h);
}
