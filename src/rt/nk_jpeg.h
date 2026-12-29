// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

#ifndef NK_JPEG_H
#define NK_JPEG_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    unsigned width, height, bytes;
} NkJpeg;

typedef enum {
    NK_JPEG_OK, NK_JPEG_BAD, NK_JPEG_PROGRESSIVE, NK_JPEG_PRECISION,
    NK_JPEG_SAMPLING, NK_JPEG_SIZE, NK_JPEG_UNSUPPORTED
} NkJpegResult;

/* A NULL output validates the stream without computing pixels. Otherwise
 * supply space for Y, Cb and Cr, with chroma dimensions rounded up. */
NkJpegResult nk_jpeg_decode(const uint8_t *data, size_t len, NkJpeg *image,
                            uint8_t *output, size_t capacity);

#endif
