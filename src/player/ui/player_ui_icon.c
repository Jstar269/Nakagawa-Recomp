/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* One silent ICON1.PMF. Publish only a complete loop. */
#include "player_ui_art.h"
#include "../../rt/sr_h264.h"
#include "../../rt/h264_ffmpeg_sub/nk_h264_api.h"

#include <stdlib.h>
#include <string.h>

struct PlayerUiIcon {
    size_t count;
    NkUiImage frames[360]; /* at most 16 MiB of decoded pixels */
};

void player_ui_icon_free(PlayerUiIcon *clip) {
    if (!clip) return;
    for (size_t i = 0; i < clip->count; ++i) nk_ui_image_free(&clip->frames[i]);
    free(clip);
}

const NkUiImage *player_ui_icon_frame(const PlayerUiIcon *clip, double elapsed) {
    if (!clip || elapsed < 0) return NULL;
    uint64_t frame = (uint64_t)(elapsed * 90000 / PSMF_VIDEO_PTS_STEP);
    return &clip->frames[frame % clip->count];
}

typedef struct {
    const uint8_t *bytes;
    size_t size;
} IconSource;

static int icon_read(void *user, uint64_t at, void *dst, uint32_t size, uint32_t *got) {
    const IconSource *source = user;
    *got = 0;
    if (at > source->size || size > source->size - at) return SR_PSMF_SOURCE_ERROR;
    memcpy(dst, source->bytes + at, size);
    *got = size;
    return SR_PSMF_SOURCE_DATA;
}

static bool icon_receive(PlayerUiIcon *clip, NkH264Decoder *decoder, bool draining) {
    NkH264Picture pic;
    int result;
    while ((result = nk_h264_receive(decoder, &pic)) == NK_H264_OK) {
        if (clip->count == sizeof(clip->frames) / sizeof(clip->frames[0]) ||
            pic.width != 144 || pic.height != 80 || pic.format != NK_H264_FMT_YUV420P ||
            !pic.data[0] || !pic.data[1] || !pic.data[2] ||
            pic.linesize[0] < 144 || pic.linesize[1] < 72 || pic.linesize[2] < 72) return false;
        uint8_t *pixels = malloc(144 * 80 * 4);
        if (!pixels) return false;
        NkUiImage *image = &clip->frames[clip->count++];
        *image = (NkUiImage){144, 80, pixels, nk_ui_image_new_serial()};
        for (int y = 0; y < 80; ++y) {
            for (int x = 0; x < 144; ++x, pixels += 4) {
                sr_h264_psp_rgb(pic.data[0][y * pic.linesize[0] + x],
                                pic.data[1][y/2 * pic.linesize[1] + x/2],
                                pic.data[2][y/2 * pic.linesize[2] + x/2],
                                pixels, pixels + 1, pixels + 2);
                pixels[3] = 255;
            }
        }
        nk_ui_round_icon(image);
    }
    return result == (draining ? NK_H264_EOF : NK_H264_AGAIN);
}

PlayerUiIcon *player_ui_icon_decode(const uint8_t *bytes, size_t size,
                                    bool (*cancel)(void *), void *user) {
    if (!bytes || size > PLAYER_UI_ICON_MAX_BYTES) return NULL;
    IconSource input = {bytes, size};
    SrPsmfSource source = {icon_read, &input, size};
    SrPsmfProducer *producer = sr_psmf_producer_open(&source, 0);
    NkH264Decoder *decoder = NULL;
    PlayerUiIcon *clip = NULL;
    if (!sr_psmf_producer_select_streams(producer, 0, SR_PSMF_STREAM_NONE)) goto fail;
    /* Allow the decoder to align a 144-pixel row. Check the visible size above. */
    decoder = nk_h264_open_limited(0, 256 * 80);
    clip = calloc(1, sizeof(*clip));
    if (!decoder || !clip) goto fail;
    while (!sr_psmf_producer_eof(producer)) {
        SrPsmfAu au;
        sr_psmf_producer_pump(producer, SR_PSMF_QUEUE_DEPTH);
        if (sr_psmf_producer_failed(producer) || (cancel && cancel(user))) goto fail;
        while (sr_psmf_producer_pop(producer, SR_PSMF_AU_VIDEO, &au)) {
            int sent = nk_h264_send(decoder, au.data, au.size, au.pts, au.has_pts);
            sr_psmf_au_release(&au);
            if (sent != NK_H264_OK || !icon_receive(clip, decoder, false)) goto fail;
        }
    }
    if (nk_h264_send_eos(decoder) != NK_H264_OK ||
        !icon_receive(clip, decoder, true) || clip->count < 2) goto fail;
    goto done;
fail:
    player_ui_icon_free(clip);
    clip = NULL;
done:
    nk_h264_close(decoder);
    sr_psmf_producer_close(producer);
    return clip;
}
