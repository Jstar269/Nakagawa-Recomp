/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
/*
 * texrepl_dds.h - DDS images for texture replacement packs (#2580): the header checks and the
 * decoder to R, G, B, A. Written from Microsoft's published DDS format description (the DDS_HEADER,
 * DDS_PIXELFORMAT and DDS_HEADER_DXT10 structures and the block compression pages). No GPU, no file
 * access and no allocation: the pack reader (texrepl.c) reads the file and owns the buffers.
 *
 * Read: one 2D image with its mip chain, as
 *   - DXT1, DXT3 and DXT5 (BC1, BC2 and BC3), named by FourCC or by a DX10 header, and BC7, by DX10;
 *   - 24 and 32-bit RGB whose channel masks are whole bytes (BGRA, BGRX, RGBA, BGR and so on), or
 *     DX10's R8G8B8A8, B8G8R8A8 and B8G8R8X8.
 * An sRGB format is read as its plain one: a pack's PNG carries no transfer curve to the renderer
 * either. Everything else is refused by name: a cube map, a volume, an array, premultiplied alpha
 * (DXT2, DXT4, or a DX10 header that says so) and any other pixel format.
 */
#ifndef NK_TEXREPL_DDS_H
#define NK_TEXREPL_DDS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { NK_DDS_BC1, NK_DDS_BC2, NK_DDS_BC3, NK_DDS_BC7, NK_DDS_BYTES } NkDdsFormat;

typedef struct NkDdsInfo {
    int w, h;
    int levels;              /* mip levels in the file, 1 or more; level n is w >> n by h >> n, at least 1 */
    NkDdsFormat format;
    uint32_t texel_bytes;    /* NK_DDS_BYTES: 3 or 4 */
    uint8_t at[4];           /* NK_DDS_BYTES: the byte of R, G, B and A in a texel; A 4: opaque */
    size_t data_at;          /* where level 0's data starts */
    size_t data_bytes;       /* what every level takes together, all of it inside the file */
} NkDdsInfo;

/* 1 when the bytes start with the DDS signature. */
int nk_dds_signature(const void *data, size_t size);
/* Checks a DDS file's header and that the data of every level it declares is in the file, and fills
 * `out`. Returns 0 with a reason in `why` when it is not an image this module reads or a side is not
 * 1 to `max_dim`. Bytes after the last level are ignored. */
int nk_dds_check(const void *data, size_t size, int max_dim, NkDdsInfo *out, char *why, size_t why_cap);
/* The texels of all levels together: what nk_dds_decode writes. */
size_t nk_dds_texels(const NkDdsInfo *info);
/* Decodes every level of a file nk_dds_check passed (the same bytes, the same `info`) to R, G, B, A
 * with R in the low byte, level after level from level 0. */
void nk_dds_decode(const void *data, const NkDdsInfo *info, uint32_t *rgba);

#ifdef __cplusplus
}
#endif

#endif
