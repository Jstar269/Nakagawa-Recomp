// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors

#ifndef SR_H264_H
#define SR_H264_H

#include <stdint.h>
#include "psmf_producer.h"   /* SrPsmfOpenUnit */

/* mpeg.c feeds a movie to the host decoder in a build that carries one: the SDL3/Vulkan runtime, or
 * any host built with the FFmpeg subset (#3688). The presenter does not decide it, so a host with
 * another window or renderer still plays movies. Without it (New 3DS Lite, the portable core) the
 * access units keep their timestamp model and no picture is decoded. One exception: Media Foundation
 * is every Windows build's backend (h264_null.c), but a Windows build with neither define does not
 * feed it. No player in the tree is built that way. */
#if defined(SR_SDL3VK) || defined(SR_H264_FFMPEG)
#define SR_MPEG_HOST_DECODER 1
#endif

#define SR_H264_UNAVAILABLE_BOUNDARY "H.264 backend unavailable; in the works (#283)"

typedef enum {
    SR_H264_PIXEL_NONE = 0,
    SR_H264_PIXEL_NATIVE_NV12 = 1,
    SR_H264_PIXEL_RGBA8888 = 2,
    SR_H264_PIXEL_5650 = 3,
    SR_H264_PIXEL_5551 = 4,
    SR_H264_PIXEL_4444 = 5,
    SR_H264_PIXEL_8888 = 6,
    SR_H264_PIXEL_NATIVE_YUV420P = 7
} SrH264PixelFormat;

typedef enum {
    SR_H264_TARGET_GUEST = 0,
    SR_H264_TARGET_HOST = 1,
    /* The decoded 4:2:0 samples, unconverted: luma in host_buffer (host_stride bytes per row),
     * Cb and Cr at half width and half height in host_cb / host_cr (host_c_stride bytes per
     * row).  A backend writes at most host_width x host_height luma samples. */
    SR_H264_TARGET_HOST_YUV = 2
} SrH264TargetKind;

typedef struct {
    SrH264TargetKind kind;
    uint32_t guest_buffer;
    int frame_width;
    int pixel_mode;
    /* A host target is host_height rows of host_stride bytes; a backend writes at most
     * host_width pixels into each of at most host_height rows. */
    uint8_t *host_buffer;
    int host_width;
    int host_height;
    int host_stride;
    uint8_t *host_cb;
    uint8_t *host_cr;
    int host_c_stride;
} SrH264FrameTarget;

/* The PSP's movie colour conversion, used for sceMpegAvcCsc and for the RGBA output of
 * sceMpegAvcDecode.  MEASURED exactly on a PSP-3000 (firmware 6.61; PSP-MPEG-001, 2026-10-31,
 * every pixel of a 480x224 picture): BT.601 limited range to full-range RGB in 7-bit fixed point,
 * luma floored at 16, chroma taken from the nearest 4:2:0 sample.  The common 8-bit form
 * (298/409/100/208/516) differs on dozens of pixels of the same picture.  Clamps of luma above
 * 235 and of chroma outside 16..240 are not measured. */
static inline uint8_t sr_h264_psp_clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v; }
static inline void sr_h264_psp_rgb(int y, int cb, int cr, uint8_t *r, uint8_t *g, uint8_t *b) {
    int c = 149 * ((y < 16 ? 16 : y) - 16), du = cb - 128, dv = cr - 128;
    *r = sr_h264_psp_clamp8((c + 204 * dv + 64) >> 7);
    *g = sr_h264_psp_clamp8((c - 50 * du - 104 * dv + 64) >> 7);
    *b = sr_h264_psp_clamp8((c + 258 * du + 64) >> 7);
}

typedef struct {
    int width;
    int height;
    int stride;
    SrH264PixelFormat native_format;
    SrH264PixelFormat delivered_format;
    /* The time of the access unit this picture was decoded from (its SrH264AccessUnit.pts, 90
     * kHz), carried through the decoder's reordering.  A backend that can return pictures out of
     * submit order must report it (has_pts = 1) whenever it can name the picture's unit, because
     * the consumer otherwise knows only submit order.  FFmpeg reports the packet time it carried.
     * Media Foundation reports a time only when the output sample time matches a remembered unit
     * that had a time and every other pending unit with that sample time carries the same time;
     * an ambiguous, evicted or unmatched sample time reports none.  has_pts = 0 (pts = -1) means the backend cannot name the picture's unit, and the
     * consumer falls back to its own submit-order bookkeeping.  The time may be one the player
     * extrapolated, so it is not proof that the source packet carried a PTS; consumers that need
     * source provenance must retain the producer's AU metadata. */
    int64_t pts;
    int has_pts;
} SrH264FrameInfo;

/* Largest magnitude of a normalized 90 kHz PTS a backend accepts.  A 33-bit PSMF timestamp minus
 * any presentation base the producer opens with stays far inside it, and it keeps the Media
 * Foundation conversion to 100 ns units (x1000 / 9) from overflowing int64.  A unit whose PTS is
 * outside the range is refused like any other malformed unit. */
#define SR_H264_PTS_ABS_MAX (INT64_C(1) << 53)
static inline int sr_h264_pts_in_range(int64_t pts) {
    return pts >= -SR_H264_PTS_ABS_MAX && pts <= SR_H264_PTS_ABS_MAX;
}

typedef struct {
    /* One complete H.264 access unit in Annex-B form, beginning with a 3- or 4-byte start code. */
    const uint8_t *data;
    uint32_t size;
    int64_t pts;       /* 90 kHz time of the unit: a source PTS the producer normalized, or a
                        * time the player extrapolated for a unit whose packet carried none */
    int has_pts;       /* exactly 0 or 1; zero means the unit has no time at all */
    int closed_by_end; /* 1: the end of the feed closed this unit, so its rest can be missing */
} SrH264AccessUnit;

/* What a stream's units say about the order of its pictures, for a decoder that holds pictures back until it knows that
 * none comes before them.  An SPS can name how many can (max_num_reorder_frames); one that names nothing makes Media
 * Foundation wait for a whole group.  sr_h264_order_note takes every unit as it is submitted, all zero before the first. */
typedef struct {
    int sps_seen, unsure;          /* unsure: more than one kind of SPS, or one that is not read here */
    uint32_t sps_id, order_type;   /* pic_order_cnt_type */
    uint32_t frame_num_bits, lsb_bits;
    int named, no_b;               /* the SPS names a depth; its profile has no B slices */
    int reorders;                  /* a B slice, or a picture that comes before an earlier one */
    int whole_group;               /* a group of three or more pictures was seen up to the next IDR picture */
    uint32_t pictures;             /* in the group so far */
    int32_t highest, ref_msb, ref_lsb;
} SrH264Order;
void sr_h264_order_note(SrH264Order *order, const uint8_t *unit, uint32_t size);
/* 1 when the SPS names no depth and the stream shows that no picture is reordered: its picture order type is 2; or that
 * type is 0, no unit so far has a B slice or a picture out of order, and the profile has no B slices or a whole group had
 * none.  In the last case, and only there, a B slice can still turn up. */
int sr_h264_order_can_name(const SrH264Order *order);
#define SR_H264_UNIT_SPS 1
#define SR_H264_UNIT_IDR 2
int sr_h264_unit_kinds(const uint8_t *unit, uint32_t size);
/* A copy of the unit whose SPS names no reordered picture (max_num_reorder_frames 0); the caller frees it.  NULL without
 * memory, or without an SPS that can be changed. */
uint8_t *sr_h264_name_no_reorder(const uint8_t *unit, uint32_t size, uint32_t *size_out);

typedef struct SrH264Backend {
    const char *name;
    int (*create)(void);
    void (*destroy)(int id);
    int (*reset)(int id);
    int (*submit_au)(int id, const SrH264AccessUnit *au);
    /* eos != 0 closes backend input; the caller must submit every AU before the first EOS call.
     * After EOS, submit_au rejects further input until reset. */
    int (*frame)(int id, int eos, const SrH264FrameTarget *target,
                 SrH264FrameInfo *info);
} SrH264Backend;

int sr_h264_select_backend(const char *name);
/* Test seam: select a backend object directly (NULL = automatic).  Production never calls it. */
int sr_h264_select_backend_object(const SrH264Backend *backend);
const char *sr_h264_selected_backend(void);
int sr_h264_backend_available(void);
const char *sr_h264_backend_unavailable_reason(void);

int sr_h264_create(void);
void sr_h264_destroy(int id);
int sr_h264_reset(int id);
/* Legacy sceMpeg PS input stays in the common project-authored demux layer. */
int sr_h264_feed(int id, const uint8_t *data, uint32_t len);
int sr_h264_submit_au(int id, const uint8_t *au, uint32_t len);
int sr_h264_submit_au_timed(int id, const uint8_t *au, uint32_t len,
                            int64_t pts, int has_pts);
int sr_h264_frame_ex(int id, int eos, const SrH264FrameTarget *target,
                     SrH264FrameInfo *info);
int sr_h264_drain(int id, const SrH264FrameTarget *target,
                  SrH264FrameInfo *info);
int sr_h264_frame(int id, int eos, uint32_t buffer, int frameWidth, int pixelMode);
int sr_h264_au_take(int id, int eos, uint64_t *psConsumed, int64_t *pts);
/* The access unit still open in the demux, judged by the sizes the stream gives for its units
 * (SrPsmfOpenUnit); UNKNOWN also after the stream was told it ended. */
SrPsmfOpenUnit sr_h264_open_unit(int id);
/* sr_h264_au_take, after closing the open unit when it is whole. The stream has not ended there. */
int sr_h264_au_take_whole(int id, uint64_t *psConsumed, int64_t *pts);
/* 0 when the unit taken last came after sr_h264_reopen reset the decoder and refers to a picture from
 * before it: the decoder is not given such a unit and gives no picture for it. Else 1. */
int sr_h264_taken_unit_has_picture(int id);
/* Byte count before any parameter sets were resent, and decode time (-1 if absent). */
uint32_t sr_h264_taken_unit_size(int id, int64_t *dts);
/* The presentation time of the access unit sr_h264_au_take would hand out next: 1 with *pts
 * (-1 when the unit carries none), 0 when no complete unit is queued. */
int sr_h264_au_peek_pts(int id, int64_t *pts);
/* The bytes of a program-stream packet (a pack header, system header or PES packet) whose start
 * was fed and whose end has not arrived: the demux parses every whole packet as it is fed, so 0
 * says the fed bytes end at a packet boundary. 0 for an unknown or failed instance. Reads only. */
uint64_t sr_h264_ps_partial_packet_bytes(int id);
/* Start a stream that was told it ended over at the bytes fed next, for a movie whose feed goes
 * on after its end (mpeg.c, #3588). The demux starts over, and drops the rest of an access unit the
 * end cut off (sr_psmf_producer_restart). A decoder asked to drain since it was
 * created or reset is reset too, and the stream's last SPS and PPS of each id, byte for byte as
 * the stream gave them, go to it once, ahead of the next unit that refers to no other (after its access unit delimiter);
 * a decoder never asked to drain goes on as it is. Returns 1 when the parameter sets will be
 * sent, 0 when the decoder goes on as it is, -1 when sr_h264_can_reopen is 0 or the reset fails.
 * The caller must have taken every queued unit first (sr_h264_au_peek_pts is 0). */
int sr_h264_reopen(int id);
/* 1 when sr_h264_reopen can start the stream over: the instance works, and its decoder was not
 * asked to drain or the stream has given an SPS and a PPS to send it again. Reads only. */
int sr_h264_can_reopen(int id);
/* 1 when the decoder was asked to drain (sr_h264_frame_ex with eos) since it was created or
 * reset, so sr_h264_reopen resets it. Reads only. */
int sr_h264_drain_requested(int id);
int64_t sr_h264_first_audio_pts(int id);

#endif
