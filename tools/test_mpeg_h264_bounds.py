# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Contracts for issues #170, #283, #286, and #302.

The common PS demux is portable and the Media Foundation decoder backend is Windows-only.
TestMpegH264Bounds pins both production boundaries by source shape only. It does not execute
src/rt/mpeg.c, so the u32_mul_checked/u32_add_checked overflow refusals are not exercised
here; native compilation and private title acceptance remain separate evidence labels.
TestMediaFoundationOrder runs src/rt/h264_mf.c off Windows against a stand-in for the decoder. It shows
what the back end sends and gives back, not what Windows does with it.

One test compiles mpeg.c: the movie code of a host with a decoder and another presenter is the
SDL3/Vulkan runtime's (#3688).
"""

from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

CC = shutil.which("gcc") or shutil.which("cc") or shutil.which("clang")
ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

MPEG = (ROOT / "src" / "rt" / "mpeg.c").read_text(encoding="utf-8")
H264 = (ROOT / "src" / "rt" / "h264_mf.c").read_text(encoding="utf-8")
PSMF_MEDIA = (ROOT / "tests" / "native" / "psmf_media_selftest.c").read_text(encoding="utf-8")
PSMF_PRODUCER = (ROOT / "src" / "rt" / "psmf_producer.c").read_text(encoding="utf-8")


class TestMpegH264Bounds(unittest.TestCase):
    def test_ring_snapshot_validates_metadata_before_callback(self) -> None:
        self.assertIn("#define RB_BYTES", MPEG)
        self.assertIn("u32_mul_checked", MPEG)
        self.assertIn("u32_add_checked", MPEG)
        put = MPEG[MPEG.index("uint32_t mpeg_ringbuffer_put") : MPEG.index("static int au_stream_num")]
        self.assertLess(put.index("rb_read_valid"), put.index("call_guest3"))
        self.assertIn("r.avail > r.packets", MPEG)
        self.assertIn("r.writePos >= r.packets", MPEG)
        self.assertIn("r.packetSize != MPEG_PACKET_SIZE", MPEG)
        self.assertIn("expectedUpper != r.dataUpper", MPEG)
        self.assertIn("sr_guest_span_writable(r.data, dataBytes)", MPEG)

    def test_ring_feed_span_is_preflighted_before_h264(self) -> None:
        put = MPEG[MPEG.index("uint32_t mpeg_ringbuffer_put") : MPEG.index("static int au_stream_num")]
        self.assertIn("sr_guest_span_writable(dst, chunkBytes)", put)
        self.assertIn("sr_guest_span_readable_current(dst, gotBytes)", put)
        self.assertIn("sr_h264_feed(ctx->h264, (const uint8_t *)SR_HOST(dst), gotBytes)", put)
        self.assertNotIn("got * packetSize);", put)

    def test_construct_rejects_packet_and_data_extent_overflow(self) -> None:
        construct = MPEG[MPEG.index("uint32_t mpeg_ringbuffer_construct") : MPEG.index("uint32_t mpeg_create")]
        self.assertIn("!u32_mul_checked(numPackets, MPEG_PACKET_SIZE", construct)
        self.assertIn("!u32_add_checked(data, dataBytes", construct)
        self.assertIn("requiredBytes > size", construct)
        self.assertNotIn("data + numPackets * 2048u", construct)

    @unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
    def test_the_decoder_and_not_the_presenter_turns_movies_on(self) -> None:
        """A host built with the FFmpeg decoder and without SDL3/Vulkan compiles the same movie code.

        A port with its own window had to edit mpeg.c to play a movie: every feed and picture pull
        hung on SR_SDL3VK. psmf-media-selftest runs that code; here the assembly must be the same
        text with either define, and different with neither (the timestamp model of #283).
        """
        assert CC is not None

        def assembly(*defines: str) -> str:
            built = subprocess.run(
                [CC, "-std=c11", "-D_GNU_SOURCE", "-O1", "-w", "-Isrc/rt", "-Isrc/core", *defines,
                 "-S", "src/rt/mpeg.c", "-o", "-"],
                capture_output=True, text=True, cwd=ROOT, timeout=300,
            )
            self.assertEqual(built.returncode, 0, built.stderr)
            return built.stdout

        desktop = assembly("-DSR_SDL3VK")
        self.assertIn("sr_h264_feed", desktop)
        self.assertTrue(assembly("-DSR_H264_FFMPEG") == desktop,
                        "mpeg.c differs between a build with the FFmpeg decoder and the SDL3/Vulkan runtime")
        self.assertNotIn("sr_h264_feed", assembly())

    def test_common_demux_and_decoder_accumulators_have_caps_and_checked_growth(self) -> None:
        for cap in ("H264_MAX_ES_BYTES", "H264_MAX_ES_CHUNKS", "H264_MAX_OUTPUT_BYTES"):
            self.assertIn(cap, H264)
        self.assertIn("SR_PSMF_MAX_PS_BUFFER_BYTES", PSMF_PRODUCER)
        self.assertIn("p->failed = 1", PSMF_PRODUCER)
        self.assertIn("au->size > H264_MAX_ES_BYTES - d->esLen", H264)
        self.assertIn("len > SR_PSMF_MAX_PS_BUFFER_BYTES - p->ps_input_len", PSMF_PRODUCER)
        self.assertIn("c->off > d->esLen || c->len > d->esLen - c->off", H264)

    def test_decoder_timestamp_presence_is_not_inferred_from_pts_value(self) -> None:
        self.assertIn("int has_pts;", H264)
        self.assertIn("c->has_pts ? (LONGLONG)c->pts * 1000 / 9 : d->fakeTime", H264)

    def test_atrac_au_uses_the_psmf_presentation_origin(self) -> None:
        """The public sceMpeg clock is not the raw private-PES diagnostic clock.

        PPSSPP's public sceMpeg model defines audioFirstTimestamp as 90000.  The
        raw first private-stream PTS is useful for demux diagnostics, but using it
        as the AU origin makes A/V sync title-dependent and can make a player
        reject the first video AU as too early.
        """
        atrac = MPEG[MPEG.index("uint32_t mpeg_get_atrac_au") : MPEG.index("static uint32_t video_buffer_bytes")]
        self.assertIn("int64_t pts = ctx->audioPts + ctx->firstTimestamp;", atrac)
        self.assertNotIn("sr_h264_first_audio_pts", atrac)

    def test_h264_conversion_preflights_source_and_all_destination_rows(self) -> None:
        convert = H264[H264.index("static int convert_frame") : H264.index("/* Try to pull one decoded frame")]
        self.assertIn("uint64_t srcNeed", convert)
        self.assertIn("srcNeed > srcLen", convert)
        self.assertIn("uint64_t rowAddr", convert)
        # #1049: the destination may sit behind a swizzled VRAM mirror, so every row is
        # validated with the any-view predicate and written through the piecewise helper.
        self.assertIn("sr_guest_span_writable_any_view((uint32_t)rowAddr, (uint32_t)rowBytes64)", convert)
        self.assertIn("sr_guest_copy_out(buffer + (uint32_t)y * pitchBytes, row, rowBytes)", convert)
        self.assertNotIn("SR_HOST(", convert)
        self.assertNotIn("stride * h + stride * h / 2", convert)

    def test_h264_conversion_reports_delivery_rather_than_production(self) -> None:
        """A converted picture is only claimed when it was actually written.

        The converter returns 1 for a delivered picture and 0 for every refusal
        (malformed NV12 extent, unusable destination row, out-of-range geometry),
        and the pump distinguishes "produced but not delivered" (2) from a real
        decoder failure -- so an unwritable destination can never be reported as a
        successful frame, and it must not poison the decoder either.
        """
        convert = H264[H264.index("static int convert_frame") : H264.index("/* Try to pull one decoded frame")]
        # Every refusal class returns 0 explicitly, and the only success return is
        # the one after the whole picture has been converted and marked dirty.
        for refusal in (
            "if (!buffer || !src || frameWidth <= 0 || pixelMode < 0 || pixelMode > 3) return 0;",
            "if (stride <= 0 || w <= 0 || h <= 0 || w > stride) return 0;",
            "if (srcNeed < yBytes || srcNeed > srcLen) return 0;",
            "!sr_guest_span_writable_any_view((uint32_t)rowAddr, (uint32_t)rowBytes64)) return 0;",
        ):
            self.assertIn(refusal, convert)
        self.assertEqual(convert.count("return 1;"), 1)
        pump = H264[H264.index("static int pump_out") : H264.index("static int pull_frame")]
        self.assertIn("return delivered ? 1 : 2;", pump)
        pull = H264[H264.index("static int pull_frame") : H264.index("int sr_h264_frame(")]
        self.assertIn("if (r > 0) return r == 1 ? 1 : -1;", pull)
        self.assertIn("if (r < 0) { d->failed = 1; return -1; }", pull)


class TestMpegYcbcrContracts(unittest.TestCase):
    """The YCbCr buffer is guest data in the layout measured on a PSP (#302, PSP-MPEG-001)."""

    BLOCK = MPEG[MPEG.index("/* ---- YCbCr decode path") : MPEG.index("/* LPCM ES")]

    def test_ycbcr_geometry_is_guest_supplied_or_a_measured_limit(self) -> None:
        block = self.BLOCK
        self.assertNotIn("frameWidth ? 512", MPEG)
        self.assertNotIn("frameWidth ? (uint32_t)ctx->defaultFrameWidth : 512u", MPEG)
        # The only fixed picture sizes are the measured mode-1 limits.
        self.assertEqual(MPEG.count("272u"), 1)
        self.assertIn("#define YCBCR_MODE1_MAX_H 272u", block)
        self.assertIn("#define YCBCR_MODE1_MAX_W 480u", block)
        # A picture's geometry is read from the guest header's words 0 and 1.
        header = block[block.index("static int ycbcr_header_read") : block.index("static uint32_t ycbcr_plane_bytes")]
        self.assertIn("l->height = rows * 16u;", header)
        self.assertIn("l->width = cols * 16u;", header)
        self.assertIn("l->plane[i] = MEM_R32(buf + 16u + 4u * i);", header)

    def test_ycbcr_has_no_hidden_picture(self) -> None:
        block = self.BLOCK
        for hidden in ("rgba", "ycbcr_fingerprint", "guest_tag", "ycbcr_state_usable"):
            self.assertNotIn(hidden, block)
        init = block[block.index("uint32_t mpeg_avc_init_ycbcr") : block.index("uint32_t mpeg_avc_decode_mode")]
        self.assertNotIn("memset(SR_HOST", init)
        decode = block[block.index("uint32_t mpeg_avc_decode_ycbcr") : block.index("uint32_t mpeg_avc_decode_stop_ycbcr")]
        # The decoder writes the 4:2:0 planes into the scratch planes, the target one helper sets up.
        scratch = block[block.index("static void ycbcr_scratch_target") : block.index("static int ycbcr_carry_held(Mpeg *ctx) {")]
        self.assertIn("target->kind = SR_H264_TARGET_HOST_YUV;", scratch)
        self.assertIn("ycbcr_scratch_target(&target);", decode)
        # A picture a reopen carried out of the decoder is handed over first (#3588).
        self.assertIn("ycbcr_carry_restore(ctx, &info);", decode)
        self.assertIn("ycbcr_store_picture(mpegAddr, buf, &layout, info.width, info.height, &bytes)", decode)
        # A picture carries the time of the access unit it was decoded from, one call earlier
        # (MPEG_YCBCR_DECODE_LAG, measured in PSP-MPEG-001).
        self.assertIn("ycbcr_au_push(ctx, au_read_pts(auAddr));", decode)
        self.assertIn("const int want = ctx->ycbcrWant - ctx->ycbcrLag;", decode)
        self.assertIn("ycbcr_picture_set(mpegAddr, bytes, pts);", decode)
        self.assertIn("#define MPEG_YCBCR_DECODE_LAG 1", block)
        self.assertIn("MEM_W32(initAddr, 1u);", decode)
        store = block[block.index("static uint32_t ycbcr_store_picture") : block.index("uint32_t mpeg_avc_decode_ycbcr")]
        self.assertIn("MEM_W32(buf, h / 16u);", store)
        self.assertIn("MEM_W32(buf + 4u, w / 16u);", store)
        csc = block[block.index("uint32_t mpeg_avc_csc") :]
        self.assertIn("ycbcr_header_read(buf, &l)", csc)
        self.assertIn("ycbcr_planes_in(&l, l.width, l.height)", csc)
        self.assertIn("sr_h264_psp_rgb(", csc)
        for test in ("test_mpeg_ycbcr_measured_contract", "test_mpeg_ycbcr_guest_decode",
                     "CSC reads the planes through the header: exchanging P0 and P2 exchanges what it reads",
                     "every decoded sample sits where the measured strip layout puts it",
                     "sr_syscall(&cpu, nid)"):
            self.assertIn(test, PSMF_MEDIA)

    def test_ycbcr_operations_preflight_ranges_and_modes(self) -> None:
        block = self.BLOCK
        for contract in (
            "sr_guest_span_writable_any_view(span.first, span.total_bytes)",
            "sr_guest_rect_geometry(dest, 0u, 0u, frameWidth, reach, (uint32_t)h, bpp, &span)",
            "sr_guest_copy_out(rowAddr + at * 4u, out + at * bpp, n * bpp)",
            "rangeAddr & 3u",
            "frameWidth == 0",
            "ctx->pixelMode < 0 || ctx->pixelMode > 3",
            "if ((x & 1) || (w & 1) || (y & 15) || (h & 1)) return SCE_MPEG_ERROR_INVALID_VALUE;",
            "x + w > (int64_t)l.width || y + h > (int64_t)l.height",
            "if ((uint64_t)w > frameWidth) return MPEG_ERROR_CSC_REFUSED;",
            "#define MPEG_ERROR_CSC_REFUSED 0x800001FEu",
            "ycbcr_planes_writable(l, w, h)",
        ):
            self.assertIn(contract, block)

    def test_the_psp_conversion_is_shared_by_both_backends(self) -> None:
        header = (ROOT / "src" / "rt" / "sr_h264.h").read_text(encoding="utf-8")
        ffmpeg = (ROOT / "src" / "rt" / "h264_ffmpeg.c").read_text(encoding="utf-8")
        for constant in ("149 *", "204 * dv", "50 * du", "104 * dv", "258 * du", "+ 64) >> 7"):
            self.assertIn(constant, header)
        for backend in (H264, ffmpeg):
            self.assertIn("sr_h264_psp_rgb(", backend)
            self.assertNotIn("298 *", backend)
            self.assertIn("SR_H264_TARGET_HOST_YUV", backend)

    def test_mpeg_nid_statuses_are_explicit(self) -> None:
        import hle_registry_meta as meta

        expected = {
            "h_MpegAvcQueryYCbCrSize": "partial",
            "h_MpegAvcInitYCbCr": "partial",
            "h_MpegAvcDecodeYCbCr": "partial",
            "h_MpegAvcDecodeStopYCbCr": "partial",
            "h_MpegAvcCopyYCbCr": "partial",
            "h_MpegAvcCsc": "partial",
            "h_MpegQueryPcmEsSize": "partial",
            "h_MpegGetPcmAu": "controlled_unsupported",
            "h_MpegQueryUserdataEsSize": "partial",
            "h_MpegGetUserdataAu": "controlled_unsupported",
            "h_MpegChangeGetAuMode": "partial",
        }
        self.assertEqual({k: meta.HANDLER_STATUS.get(k) for k in expected}, expected)
        self.assertIn("MEASURED mode-1 strip layout",
                      meta.HANDLER_METADATA["h_MpegAvcDecodeYCbCr"]["limitation"])
        self.assertIn("MEASURED PSP matrix",
                      meta.HANDLER_METADATA["h_MpegAvcCsc"]["limitation"])

    def test_mpeg_au_mode_note_matches_the_runtime(self) -> None:
        import hle_registry_meta as meta

        note = meta.HANDLER_METADATA["h_MpegChangeGetAuMode"]["limitation"]
        self.assertIn("accepts DECODE and SKIP", note)
        self.assertIn("unmeasured", note)
        self.assertNotIn("fails closed", note)


# Enough of the Windows headers for h264_mf.c, with a stand-in decoder that behaves as counted on Windows 11: with an SPS
# as the stream gives it, a group's pictures come, in display order, when the next group begins or at a drain; with a
# changed one each comes at once, in decode order. A unit ends in 0xEE, its number and its place in display order, each
# plus 16. One that lacks them was cut off: its picture is the oldest one again.
FAKE_WINDOWS = r"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef struct { uint32_t a; uint16_t b, c; uint8_t d[8]; } GUID;
typedef int32_t HRESULT; typedef int BOOL; typedef uint32_t DWORD, UINT32; typedef uint64_t UINT64;
typedef int64_t LONGLONG; typedef uint8_t BYTE;
#define SUCCEEDED(x) ((x) >= 0)
#define FAILED(x) ((x) < 0)
#define RPC_E_CHANGED_MODE ((HRESULT)0x80010106)
#define MF_E_TRANSFORM_NEED_MORE_INPUT ((HRESULT)0xC00D6D72L)
#define MF_E_TRANSFORM_STREAM_CHANGE ((HRESULT)0xC00D6D61L)
#define MF_E_NOTACCEPTING ((HRESULT)0xC00D36B5L)
enum { COINIT_MULTITHREADED, CLSCTX_INPROC_SERVER, MFSTARTUP_LITE, MFT_MESSAGE_NOTIFY_BEGIN_STREAMING,
       MFT_MESSAGE_NOTIFY_START_OF_STREAM, MFT_MESSAGE_NOTIFY_END_OF_STREAM, MFT_MESSAGE_COMMAND_DRAIN };
#define IsEqualGUID(x, y) (!memcmp((x), (y), sizeof(GUID)))
enum { FAKE_W = 64, FAKE_H = 64, FAKE_BYTES = FAKE_W * FAKE_H * 3 / 2 };
typedef struct { int refs; uint32_t len; BYTE d[FAKE_BYTES + 4096]; } IMFMediaBuffer;
typedef struct { IMFMediaBuffer *b; LONGLONG t; UINT32 damaged; } IMFSample;
typedef struct { int unused; } IMFMediaType, IMFAttributes, IUnknown;
typedef struct { LONGLONG t; int number, place; } FakePicture;
typedef struct { FakePicture held[64], out[64]; int nheld, nout, holds, draining, fed; } IMFTransform;
typedef struct { IMFSample *pSample; IUnknown *pEvents; } MFT_OUTPUT_DATA_BUFFER;
typedef struct { DWORD cbSize; } MFT_OUTPUT_STREAM_INFO;
extern const uint8_t *g_sps; extern uint32_t g_sps_len; extern int g_wrong, g_drains, g_marks;
static IMFTransform s_fake;
static HRESULT CoInitializeEx(void *p, int f) { (void)p; (void)f; return 0; }
static HRESULT MFStartup(uint32_t v, int f) { (void)v; (void)f; return 0; }
static HRESULT CoCreateInstance(const GUID *c, void *o, int k, const GUID *i, void **out) {
    (void)c; (void)o; (void)k; (void)i;
    memset(&s_fake, 0, sizeof(s_fake));
    *out = &s_fake;
    return 0;
}
static HRESULT MFCreateMediaType(IMFMediaType **t) { static IMFMediaType one; *t = &one; return 0; }
#define IMFMediaType_SetGUID(t, k, v) ((void)(t), (void)(k), (void)(v))
#define IMFMediaType_GetGUID(t, k, v) ((void)(t), (void)(k), *(v) = L_MFVideoFormat_NV12, 0)
#define IMFMediaType_GetUINT64(t, k, v) ((void)(t), (void)(k), *(v) = (UINT64)FAKE_W << 32 | FAKE_H, 0)
#define IMFMediaType_GetUINT32(t, k, v) ((void)(t), (void)(k), *(v) = FAKE_W, 0)
#define IMFMediaType_Release(t) ((void)(t))
#define IMFAttributes_SetUINT32(a, k, v) ((void)(a), (void)(k), (void)(v))
#define IMFAttributes_Release(a) ((void)(a))
#define IUnknown_Release(a) ((void)(a))
#define IMFTransform_GetAttributes(x, a) ((void)(x), *(a) = NULL, 0)
#define IMFTransform_GetOutputAvailableType(x, s, i, t) ((void)(x), (i) ? -1 : MFCreateMediaType(t))
#define IMFTransform_SetOutputType(x, s, t, f) ((void)(x), (void)(t), 0)
#define IMFTransform_SetInputType(x, s, t, f) ((void)(x), (void)(t), 0)
#define IMFTransform_Release(x) ((void)(x))
#define IMFTransform_GetOutputStreamInfo(x, s, i) ((void)(x), (i)->cbSize = FAKE_BYTES, 0)
static HRESULT MFCreateMemoryBuffer(DWORD n, IMFMediaBuffer **b) {
    if (n > sizeof((*b)->d)) return -1;
    *b = (IMFMediaBuffer *)calloc(1, sizeof(**b));
    (*b)->refs = 1;
    return 0;
}
static HRESULT MFCreateSample(IMFSample **s) { *s = (IMFSample *)calloc(1, sizeof(**s)); return 0; }
static void IMFMediaBuffer_Release(IMFMediaBuffer *b) { if (!--b->refs) free(b); }
static void IMFSample_Release(IMFSample *s) { if (s->b) IMFMediaBuffer_Release(s->b); free(s); }
static void IMFSample_AddBuffer(IMFSample *s, IMFMediaBuffer *b) { s->b = b; b->refs++; }
#define IMFSample_SetSampleTime(s, v) ((s)->t = (v))
#define IMFSample_GetSampleTime(s, v) (*(v) = (s)->t, 0)
#define IMFSample_GetUINT32(s, k, v) ((void)(k), (s)->damaged ? (*(v) = (s)->damaged & 1u, 0) : -1)
#define IMFSample_ConvertToContiguousBuffer(s, o) ((s)->b->refs++, *(o) = (s)->b, 0)
#define IMFMediaBuffer_Lock(b_, p, m, c) fake_lock(b_, p, c)
static HRESULT fake_lock(IMFMediaBuffer *b, BYTE **p, DWORD *cur) { *p = b->d; if (cur) *cur = b->len; return 0; }
#define IMFMediaBuffer_Unlock(b) ((void)(b))
#define IMFMediaBuffer_SetCurrentLength(b_, n) ((b_)->len = (n))
static void fake_give_held(IMFTransform *x) {
    while (x->nheld) {
        int first = 0;
        for (int i = 1; i < x->nheld; i++) if (x->held[i].place < x->held[first].place) first = i;
        x->out[x->nout++] = x->held[first];
        memmove(x->held + first, x->held + first + 1, (size_t)(--x->nheld - first) * sizeof(x->held[0]));
    }
}
static void IMFTransform_ProcessMessage(IMFTransform *x, int m, uint64_t p) {
    (void)p;
    if (m == MFT_MESSAGE_NOTIFY_START_OF_STREAM) x->draining = 0;
    if (m != MFT_MESSAGE_COMMAND_DRAIN) return;
    fake_give_held(x);
    x->draining = 1;
    x->fed = 0;
    g_drains++;
}
static HRESULT IMFTransform_ProcessInput(IMFTransform *x, int s, IMFSample *smp, int f) {
    const BYTE *d = smp->b->d;
    const uint32_t n = smp->b->len;
    int idr = 0;
    (void)s; (void)f;
    if (x->draining) g_wrong |= 1;                      /* input while it is being emptied */
    for (uint32_t i = 0; i + 4u < n; i++) {
        if (d[i] || d[i + 1] || d[i + 2] != 1u) continue;
        idr |= (d[i + 3] & 0x1fu) == 5u;
        if ((d[i + 3] & 0x1fu) != 7u) continue;
        const int holds = !memcmp(d + i + 3, g_sps, g_sps_len);
        if (x->fed && holds != x->holds) g_wrong |= 2;  /* another SPS while pictures were held */
        x->holds = holds;
    }
    if (idr) fake_give_held(x);
    const int whole = n > 3u && d[n - 3u] == 0xeeu;
    const FakePicture pic = {smp->t, whole ? d[n - 2u] - 16 : -1, whole ? d[n - 1u] - 16 : 99};
    if (x->holds) x->held[x->nheld++] = pic;
    else x->out[x->nout++] = pic;
    x->fed = 1;
    return 0;
}
static HRESULT IMFTransform_ProcessOutput(IMFTransform *x, int f, int n, MFT_OUTPUT_DATA_BUFFER *o, DWORD *st) {
    (void)f; (void)n; (void)st;
    if (!x->nout) return MF_E_TRANSFORM_NEED_MORE_INPUT;
    const FakePicture pic = x->out[0];
    memmove(x->out, x->out + 1, (size_t)--x->nout * sizeof(x->out[0]));
    const int cut = pic.number < 0;
    memset(o->pSample->b->d, cut && g_marks ? 200 : 32 + (cut ? 0 : pic.number), FAKE_BYTES);
    o->pSample->b->len = FAKE_BYTES;
    o->pSample->t = pic.t;
    o->pSample->damaged = !g_marks ? 0u : cut ? 1u : 2u;   /* it says nothing, damaged or whole */
    return 0;
}
"""

FAKE_RECOMP = """#include <stdint.h>
static inline int sr_guest_span_writable_any_view(uint32_t a, uint32_t n) { (void)a; (void)n; return 0; }
static inline void sr_guest_copy_out(uint32_t a, const void *p, uint32_t n) { (void)a; (void)p; (void)n; }
"""

# Submits the movie `step` units at a time and takes what comes after each, then the end. `last`: every so manieth unit is
# one that the end of the feed closed; 0: none.
ORDER_MAIN = r"""
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "sr_h264.h"
extern const SrH264Backend sr_h264_mf_backend;
const uint8_t *g_sps; uint32_t g_sps_len; int g_wrong, g_drains, g_marks;
static void take(int id, int eos) {
    static uint8_t y[64 * 64], cb[32 * 32], cr[32 * 32];
    SrH264FrameTarget t;
    SrH264FrameInfo info;
    memset(&t, 0, sizeof(t));
    t.kind = SR_H264_TARGET_HOST_YUV;
    t.host_buffer = y; t.host_cb = cb; t.host_cr = cr;
    t.host_width = t.host_height = t.host_stride = 64;
    t.host_c_stride = 32;
    int r;
    while ((r = sr_h264_mf_backend.frame(id, eos, &t, &info)) > 0) printf(" %d@%d", y[0] - 32, (int)info.pts);
    if (r < 0) printf(" FAILED");
}
int main(int argc, char **argv) {
    static uint8_t movie[65536];
    FILE *f = argc == 5 ? fopen(argv[1], "rb") : NULL;
    if (!f) return 2;
    const uint32_t size = (uint32_t)fread(movie, 1, sizeof(movie), f);
    fclose(f);
    const int step = atoi(argv[2]), last = atoi(argv[3]);
    g_marks = atoi(argv[4]);
    g_sps_len = movie[0];
    g_sps = movie + 1;
    const int id = sr_h264_mf_backend.create();
    int k = 0;
    for (uint32_t at = 1u + g_sps_len; at < size; k++) {
        const uint32_t n = movie[at];
        SrH264AccessUnit au = {movie + at + 1u, n, k * 9, 1, last && k % last == last - 1};
        if (sr_h264_mf_backend.submit_au(id, &au) < 0) printf(" REFUSED");
        at += 1u + n;
        if (k % step == step - 1) { take(id, 0); printf(" |"); }
    }
    take(id, 1);
    printf(" drains %d wrong %d\n", g_drains, g_wrong);
    sr_h264_mf_backend.destroy(id);
    return 0;
}
"""


class Bits:
    def __init__(self) -> None:
        self.bits = ""

    def u(self, value: int, size: int) -> "Bits":
        self.bits += format(value, f"0{size}b")
        return self

    def ue(self, *values: int) -> "Bits":
        for value in values:
            text = format(value + 1, "b")
            self.bits += "0" * (len(text) - 1) + text
        return self

    def data(self) -> bytes:
        bits = self.bits + "1"
        bits += "0" * (-len(bits) % 8)
        out = bytearray()
        for i in range(0, len(bits), 8):
            byte = int(bits[i : i + 8], 2)
            if len(out) >= 2 and out[-1] == out[-2] == 0 and byte <= 3:
                out.append(3)
            out.append(byte)
        return bytes(out)


def sps(profile: int, order_type: int) -> bytes:
    bits = Bits().u(profile, 8).u(0x40 if profile == 77 else 0, 8).u(30, 8).ue(0, 0, order_type)
    if order_type == 0:
        bits.ue(4)
    return b"\x67" + bits.ue(1).u(0, 1).ue(3, 3).u(3, 2).u(0, 2).data()


def movie(profile: int, order_type: int, groups: list[str], sets: bytes | None = None) -> bytes:
    """Each letter of a group is a unit in decode order: I, P, or B, which comes before the P ahead of it."""
    head = sets or sps(profile, order_type)
    out, number = bytes([len(head)]) + head, 0
    for group in groups:
        first, place, gap = number, 0, 0
        for i, kind in enumerate(group):
            if kind == "B":
                shown, gap = gap, gap + 1
            else:
                bees = len(group[i + 1 :]) - len(group[i + 1 :].lstrip("B"))
                shown, gap = place + bees, place
                place = shown + 1
            bits = Bits().ue(0, {"P": 0, "B": 1, "I": 2}[kind], 0).u(min(i, 15), 4)
            if kind == "I":
                bits.ue(first % 2)
            if order_type == 0:
                bits.u(2 * shown, 8)
            unit = b"\0\0\0\1\x09\x10" + (b"\0\0\0\1" + head + b"\0\0\0\1\x68\xce" if kind == "I" else b"")
            unit += b"\0\0\1" + (b"\x65" if kind == "I" else b"\x01" if kind == "B" else b"\x41") + bits.data()
            unit += bytes([0xFF, 0xEE, 16 + first + shown, 16 + shown])
            out += bytes([len(unit)]) + unit
            number += 1
    return out


@unittest.skipIf(sys.platform == "win32", "Windows runs the real decoder in psmf-media-selftest")
class TestMediaFoundationOrder(unittest.TestCase):
    """The pictures h264_mf.c gives after each unit ("|" ends a step), each as number@time."""

    folder: tempfile.TemporaryDirectory[str]
    program: Path

    @classmethod
    def setUpClass(cls) -> None:
        compiler = shutil.which("gcc") or shutil.which("clang")
        if compiler is None:
            raise unittest.SkipTest("TOOLCHAIN_MISSING: no C compiler")
        cls.folder = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.folder.cleanup)
        work = Path(cls.folder.name)
        (work / "windows.h").write_text("#pragma once\n" + FAKE_WINDOWS, encoding="utf-8")
        for name in ("mfapi.h", "mftransform.h", "mferror.h"):
            (work / name).write_text("", encoding="utf-8")
        (work / "recomp.h").write_text(FAKE_RECOMP, encoding="utf-8")
        (work / "h264_mf.c").write_text(H264, encoding="utf-8")
        (work / "main.c").write_text(ORDER_MAIN, encoding="utf-8")
        cls.program = work / "order"
        source = ROOT / "src" / "rt"
        flags = [compiler, "-std=c11", "-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                 "-ffunction-sections", "-Wl,--gc-sections", f"-I{work}", f"-I{source}"]
        subprocess.run([*flags, "-D_WIN32", "-Wall", "-Wextra", "-Werror", "-Wno-unused-value", "-c",
                        str(work / "h264_mf.c"), "-o", str(work / "mf.o")], check=True)
        subprocess.run([*flags, "-D_WIN32", "-c", str(source / "h264_null.c"), "-o", str(work / "null.o")], check=True)
        subprocess.run([*flags, str(work / "main.c"), str(work / "mf.o"), str(work / "null.o"),
                        str(source / "psmf_producer.c"), "-lm", "-o", str(cls.program)], check=True)

    def play(self, data: bytes, step: int = 1, last: int = 0, marks: int = 0) -> tuple[str, str]:
        path = Path(self.folder.name) / "movie"
        path.write_bytes(data)
        run = subprocess.run([str(self.program), str(path), str(step), str(last), str(marks)],
                             capture_output=True, text=True, timeout=60)
        self.assertEqual(run.returncode, 0, run.stderr)
        return run.stdout.strip(), run.stderr

    def at_once(self, count: int) -> str:
        return " ".join(f"{i}@{9 * i} |" for i in range(count))

    def test_order_type_2_and_a_profile_without_b_slices_come_at_once(self) -> None:
        for profile, order_type in ((77, 2), (66, 2), (66, 0)):
            with self.subTest(profile=profile, order_type=order_type):
                out, _ = self.play(movie(profile, order_type, ["IPPP", "IPPP"]))
                self.assertEqual(out, self.at_once(8) + " drains 1 wrong 0")

    def test_a_movie_that_may_have_b_pictures_is_left_as_it_is(self) -> None:
        # Nothing is known in the first group; a whole group with no B picture then settles it, and the
        # decoder is emptied before the SPS changes, so the first group's pictures all come.
        out, _ = self.play(movie(77, 0, ["IPPP", "IPP", "IPP"]))
        held = "| | | | 0@0 1@9 2@18 3@27 4@36 | "
        self.assertEqual(out, held + " ".join(f"{i}@{9 * i} |" for i in range(5, 10)) + " drains 2 wrong 0")
        # Pictures out of order from the start: held for the whole movie, and in display order.
        out, _ = self.play(movie(77, 0, ["IPB", "IPB"]))
        self.assertEqual(out, "| | | 0@0 1@18 2@9 | | | 3@27 4@45 5@36 drains 1 wrong 0")
        # The same when several units are known at once: the B picture is seen before the SPS goes in.
        out, _ = self.play(movie(77, 0, ["IPPP", "IPB"]), step=7)
        self.assertEqual(out, "0@0 1@9 2@18 3@27 | 4@36 5@54 6@45 drains 1 wrong 0")

    def test_a_late_b_picture_is_said_and_ends_it(self) -> None:
        out, err = self.play(movie(77, 0, ["IPP", "IPB", "IPB"]))
        # The second group comes in decode order, with the right times; the third is held and in order again.
        self.assertEqual(out, "| | | 0@0 1@9 2@18 3@27 | 5@36 | 4@45 | | | | 6@54 7@72 8@63 drains 3 wrong 0")
        self.assertEqual(err.count("H264_ORDER: "), 1)

    def test_order_type_1_and_an_sps_that_says_so_itself_stay(self) -> None:
        self.assertIn("order->order_type == 1u) return 0;", (ROOT / "src/rt/h264_null.c").read_text(encoding="utf-8"))
        bits = Bits().u(66, 8).u(0, 8).u(30, 8).ue(0, 0, 0, 4, 1).u(0, 1).ue(3, 3).u(3, 2).u(0, 1).u(1, 1).u(0, 8)
        named = b"\x67" + bits.u(3, 2).ue(0, 0, 15, 15, 1, 2).data()
        out, _ = self.play(movie(66, 0, ["IPP"], named))
        self.assertEqual(out, "| | | 0@0 1@9 2@18 drains 1 wrong 0")

    def test_the_picture_of_a_unit_that_was_cut_off_is_the_last_one_again(self) -> None:
        whole = movie(66, 0, ["IPPP", "I"])
        size = len(whole) - 5
        cut = bytearray(whole[:size])
        cut[len(movie(66, 0, ["IPPP"]))] -= 5        # the last unit's size
        for marks in (0, 1):                         # an old picture, or one marked as damaged
            with self.subTest(marks=marks):
                out, _ = self.play(bytes(cut), last=5, marks=marks)
                self.assertEqual(out, self.at_once(4) + " 3@36 | drains 1 wrong 0")
        # A last unit that is whole is shown as it is.
        out, _ = self.play(whole, last=5)
        self.assertEqual(out, self.at_once(5) + " drains 1 wrong 0")
        # So is one that looks like an earlier picture, where the decoder says that it is whole.
        again = whole[:-2] + bytes([16]) + whole[-1:]
        out, _ = self.play(again, last=5, marks=1)
        self.assertEqual(out, self.at_once(4) + " 0@36 | drains 1 wrong 0")
        out, _ = self.play(again, last=5)
        self.assertEqual(out, self.at_once(4) + " 3@36 | drains 1 wrong 0")

    def test_a_short_movie_that_starts_over_shows_its_last_picture_each_time(self) -> None:
        once = movie(66, 0, ["IPP"])
        out, _ = self.play(once + once[1 + once[0] :], last=3)
        self.assertEqual(out, "0@0 | 1@9 | 2@18 | 0@27 | 1@36 | 2@45 | drains 1 wrong 0")

    def test_an_sps_that_cannot_be_changed_goes_in_as_it_is(self) -> None:
        def unit(data: bytes) -> bytes:
            return bytes([len(data)]) + data

        high = b"\x67" + Bits().u(100, 8).u(0, 8).u(30, 8).ue(1, 1, 0, 0, 0).u(0, 2).ue(0, 0, 0, 1).data()
        for profile, order_type in ((77, 2), (66, 0), (77, 0)):
            head = sps(profile, order_type)
            first = movie(profile, order_type, ["IPP", "IPP"])
            units = first[1 + len(head) :]
            # The feed ends inside an SPS, and goes on with the next group: the unit that was cut off gives the last
            # picture again, and the rest is held back, since a broken SPS leaves the order open.
            cut = unit(b"\0\0\0\1\x09\x10\0\0\0\1" + head[:5])
            # A unit without an IDR picture brings another SPS along.
            other = unit(b"\0\0\0\1" + high + b"\0\0\1\x41" + Bits().ue(0, 0, 0).u(3, 4).u(6, 8).data() + bytes([0xFF, 0xEE, 22, 19]))
            for name, odd, number in (("cut", cut, 5), ("other", other, 6)):
                with self.subTest(profile=profile, order_type=order_type, unit=name):
                    out, _ = self.play(first + odd + units, last=7)
                    held = profile == 77 and order_type == 0      # as the first group of a main profile movie is
                    start = "| | | 0@0 1@9 2@18 3@27 | 4@36 | 5@45 |" if held else self.at_once(6)
                    self.assertEqual(out, f"{start} {number}@54 | | | | 0@63 1@72 2@81 | | | 3@90 4@99 5@108 "
                                          f"drains {3 if held else 2} wrong 0")


if __name__ == "__main__":
    unittest.main()
