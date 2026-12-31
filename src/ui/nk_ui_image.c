/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* PNG decoding for nk_ui images: the project's bundled prompt glyphs and, in
   the player, ICON0.PNG / PIC1.PNG read at run time from the user's own disc
   and the opt-in cover art downloaded from thumbnails.libretro.com and cached
   on disk (src/player/cover_art.h; at most 8 MB and 2048 px a side, see
   player_ui_art_decode_cover), and the Steam artwork the user picked from
   SteamGridDB (src/player/steam_art.h, with caps of its own). Decoding is stb_image (third_party/stb, used under its public-domain
   option), built for PNG only from memory. The limits are checked against the
   PNG header before any pixel is decoded, and every buffer stb_image allocates
   is held to what an image of the header's size can need, so a hostile or
   damaged file costs at most the caller's bounds. */

#include "nk_ui_image.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#if defined(_MSC_VER)
#include <intrin.h>
#endif

/* stb_image allocates through these. While a decode runs on a thread, every
   request it makes is held to that decode's cap (nk_ui_image_alloc_cap): its
   zlib buffer doubles for as long as the image data inflates, and stb_image
   accepts data longer than the image, so without a cap a small file of highly
   compressible data could grow it to gigabytes. Zero means no decode runs. */
#if defined(_MSC_VER)
#define NK_UI_IMAGE_THREAD_LOCAL __declspec(thread)
#else
#define NK_UI_IMAGE_THREAD_LOCAL __thread
#endif
static NK_UI_IMAGE_THREAD_LOCAL size_t g_nk_ui_image_alloc_cap;

static void *nk_ui_image_stbi_malloc(size_t size) {
    if (g_nk_ui_image_alloc_cap != 0u && size > g_nk_ui_image_alloc_cap) {
        return NULL;
    }
    return malloc(size);
}

static void *nk_ui_image_stbi_realloc(void *pointer, size_t size) {
    if (g_nk_ui_image_alloc_cap != 0u && size > g_nk_ui_image_alloc_cap) {
        return NULL;
    }
    return realloc(pointer, size);
}

#define STBI_MALLOC(size) nk_ui_image_stbi_malloc(size)
#define STBI_REALLOC(pointer, size) nk_ui_image_stbi_realloc(pointer, size)
#define STBI_FREE(pointer) free(pointer)
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#define STBI_NO_FAILURE_STRINGS
#define STBI_NO_THREAD_LOCALS
#define STBI_MAX_DIMENSIONS 8192
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#if defined(__GNUC__)
/* STB_IMAGE_STATIC declares stb_image's unused entry points static; GCC reports
   them at the end of the file, so this one stays off for the whole file. */
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wpedantic"
/* v2.34's stbi__info2_main calls stbi__err as a statement, which
   STBI_NO_FAILURE_STRINGS defines as 0: a statement with no effect. */
#pragma GCC diagnostic ignored "-Wunused-value"
#if !defined(__clang__)
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#endif
#endif
#include "../../third_party/stb/stb_image.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

static uint64_t g_nk_ui_image_serial;

static uint64_t nk_ui_image_next_serial(void) {
#if defined(_MSC_VER)
    return (uint64_t)_InterlockedIncrement64((volatile __int64 *)&g_nk_ui_image_serial);
#else
    return __atomic_add_fetch(&g_nk_ui_image_serial, 1u, __ATOMIC_RELAXED);
#endif
}

uint64_t nk_ui_image_new_serial(void) {
    return nk_ui_image_next_serial();
}

static const uint8_t g_png_signature[8] = {0x89u, 'P', 'N', 'G', '\r', '\n', 0x1Au, '\n'};

static uint32_t nk_ui_image_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) |
           (uint32_t)p[3];
}

/* Whether the first IDAT chunk is empty. stb_image v2.30 copied a zero-length
   chunk into its image-data buffer before it had allocated one, a memcpy into
   NULL (stbi__getn); v2.34 skips the zero-byte copy but still adds the offset
   to that NULL pointer, which C leaves undefined, so such a file is refused
   before it reaches stb_image.
   The walk stops at the first IDAT or a chunk that runs past the end, which
   stb_image then fails on its own. */
static bool nk_ui_image_first_idat_empty(const uint8_t *bytes, size_t size) {
    size_t at = sizeof(g_png_signature);
    while (at <= size && size - at >= 12u) {
        uint32_t length = nk_ui_image_be32(bytes + at);
        if (memcmp(bytes + at + 4, "IDAT", 4u) == 0) {
            return length == 0u;
        }
        if (length > size - at - 12u) {
            return false;
        }
        at += (size_t)length + 12u;
    }
    return false;
}

/* The largest allocation a genuine w x h PNG of size bytes asks stb_image for.
   An image row is at most 8 bytes a pixel (16-bit RGBA) plus its filter byte;
   Adam7 adds at most a filter byte and a partial byte a row in each pass, and
   the zlib buffer doubles past what it needs, hence 4 x h x (8 w + 2). The
   compressed data is gathered in a buffer that doubles from 4096 bytes, hence
   twice the file; 64 KiB covers tiny images, where the per-row costs dominate.
   w and h are at most STBI_MAX_DIMENSIONS and size below 2^31, so the sum
   fits 64 bits. */
static size_t nk_ui_image_decode_cap(int w, int h, size_t size) {
    uint64_t cap = (uint64_t)h * ((uint64_t)w * 8u + 2u) * 4u + (uint64_t)size * 2u + 65536u;
    return cap > (uint64_t)SIZE_MAX ? SIZE_MAX : (size_t)cap;
}

const char *nk_ui_image_status_name(NkUiImageStatus status) {
    switch (status) {
    case NK_UI_IMAGE_OK: return "OK";
    case NK_UI_IMAGE_EMPTY: return "EMPTY";
    case NK_UI_IMAGE_NOT_PNG: return "NOT_PNG";
    case NK_UI_IMAGE_TOO_LARGE: return "TOO_LARGE";
    case NK_UI_IMAGE_DECODE_FAILED: return "DECODE_FAILED";
    default: return "UNKNOWN";
    }
}

NkUiImageStatus nk_ui_image_decode_png(const uint8_t *bytes, size_t size,
                                       const NkUiImageLimits *limits, NkUiImage *out) {
    int w = 0;
    int h = 0;
    int channels = 0;
    unsigned char *pixels;
    size_t count;
    size_t i;
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
    }
    if (bytes == NULL || size == 0u || out == NULL || limits == NULL) {
        return NK_UI_IMAGE_EMPTY;
    }
    if (size < sizeof(g_png_signature) ||
        memcmp(bytes, g_png_signature, sizeof(g_png_signature)) != 0) {
        return NK_UI_IMAGE_NOT_PNG;
    }
    /* stb_image takes an int length. */
    if (size > limits->max_bytes || size > (size_t)0x7FFFFFFF) {
        return NK_UI_IMAGE_TOO_LARGE;
    }
    /* The first chunk of a PNG is IHDR: width and height, big-endian, at bytes
       16 and 20. Refuse oversized dimensions from them before stb_image reads
       anything else. */
    if (size >= 24u && memcmp(bytes + 12, "IHDR", 4u) == 0) {
        uint32_t header_w = ((uint32_t)bytes[16] << 24) | ((uint32_t)bytes[17] << 16) |
                            ((uint32_t)bytes[18] << 8) | (uint32_t)bytes[19];
        uint32_t header_h = ((uint32_t)bytes[20] << 24) | ((uint32_t)bytes[21] << 16) |
                            ((uint32_t)bytes[22] << 8) | (uint32_t)bytes[23];
        if (header_w > limits->max_width || header_h > limits->max_height) {
            return NK_UI_IMAGE_TOO_LARGE;
        }
    }
    if (nk_ui_image_first_idat_empty(bytes, size)) {
        return NK_UI_IMAGE_DECODE_FAILED;
    }
    if (!stbi_info_from_memory(bytes, (int)size, &w, &h, &channels) || w <= 0 || h <= 0) {
        return NK_UI_IMAGE_DECODE_FAILED;
    }
    if ((uint32_t)w > limits->max_width || (uint32_t)h > limits->max_height) {
        return NK_UI_IMAGE_TOO_LARGE;
    }
    /* Every buffer stb_image asks for is held to what this image can need, so
       data that inflates past it fails the decode instead of growing. */
    g_nk_ui_image_alloc_cap = nk_ui_image_decode_cap(w, h, size);
    pixels = stbi_load_from_memory(bytes, (int)size, &w, &h, &channels, 4);
    g_nk_ui_image_alloc_cap = 0u;
    if (pixels == NULL) {
        return NK_UI_IMAGE_DECODE_FAILED;
    }
    /* The header was read once already; the decode must agree with it. */
    if (w <= 0 || h <= 0 || (uint32_t)w > limits->max_width ||
        (uint32_t)h > limits->max_height) {
        stbi_image_free(pixels);
        return NK_UI_IMAGE_DECODE_FAILED;
    }
    /* w and h are at most STBI_MAX_DIMENSIONS, so the count fits a size_t. */
    count = (size_t)w * (size_t)h;
    for (i = 0; i < count; ++i) {
        unsigned char *p = pixels + i * 4u;
        unsigned a = p[3];
        if (a != 255u) {
            p[0] = (unsigned char)((p[0] * a + 127u) / 255u);
            p[1] = (unsigned char)((p[1] * a + 127u) / 255u);
            p[2] = (unsigned char)((p[2] * a + 127u) / 255u);
        }
    }
    out->width = (uint32_t)w;
    out->height = (uint32_t)h;
    out->rgba_pm = pixels;
    out->serial = nk_ui_image_next_serial();
    return NK_UI_IMAGE_OK;
}

bool nk_ui_image_resample(const NkUiImage *src, uint32_t w, uint32_t h, uint8_t *dst) {
    uint32_t x;
    uint32_t y;
    if (src == NULL || src->rgba_pm == NULL || src->width == 0u || src->height == 0u ||
        w == 0u || h == 0u || dst == NULL) {
        return false;
    }
    for (y = 0; y < h; ++y) {
        /* Source rows [y0, y1) map onto destination row y; at least one. */
        uint32_t y0 = (uint32_t)((uint64_t)y * src->height / h);
        uint32_t y1 = (uint32_t)((uint64_t)(y + 1u) * src->height / h);
        if (y1 <= y0) y1 = y0 + 1u;
        for (x = 0; x < w; ++x) {
            uint32_t x0 = (uint32_t)((uint64_t)x * src->width / w);
            uint32_t x1 = (uint32_t)((uint64_t)(x + 1u) * src->width / w);
            /* 64 bits: a destination pixel can average more than the 16.8 M
               source pixels whose 8-bit channels a 32-bit sum holds. */
            uint64_t sum[4] = {0u, 0u, 0u, 0u};
            uint64_t count;
            uint32_t sx;
            uint32_t sy;
            uint8_t *out = dst + ((size_t)y * w + x) * 4u;
            if (x1 <= x0) x1 = x0 + 1u;
            for (sy = y0; sy < y1; ++sy) {
                const uint8_t *row = src->rgba_pm + (size_t)sy * src->width * 4u;
                for (sx = x0; sx < x1; ++sx) {
                    sum[0] += row[sx * 4u];
                    sum[1] += row[sx * 4u + 1u];
                    sum[2] += row[sx * 4u + 2u];
                    sum[3] += row[sx * 4u + 3u];
                }
            }
            count = (uint64_t)(y1 - y0) * (x1 - x0);
            out[0] = (uint8_t)((sum[0] + count / 2u) / count);
            out[1] = (uint8_t)((sum[1] + count / 2u) / count);
            out[2] = (uint8_t)((sum[2] + count / 2u) / count);
            out[3] = (uint8_t)((sum[3] + count / 2u) / count);
        }
    }
    return true;
}

/* ICON0 is normally 144 by 80. Fade its four corners in premultiplied
   space, leaving the original on the disc untouched. */
void nk_ui_round_icon(NkUiImage *image) {
    if (!image || !image->rgba_pm || image->width < 8 || image->height < 8) return;
    uint32_t w = image->width, h = image->height;
    float radius = fminf(w, h) * (9.f / 80);
    for (uint32_t y = 0; y < radius; ++y) {
        for (uint32_t x = 0; x < radius; ++x) {
            float a = radius + .5f - hypotf(radius-x-.5f, radius-y-.5f);
            if (a >= 1) continue;
            for (unsigned corner = 0; corner < 4; ++corner) {
                size_t row = corner & 1 ? h - 1 - y : y;
                size_t col = corner & 2 ? w - 1 - x : x;
                uint8_t *p = image->rgba_pm + 4*(row*w+col);
                for (int i = 0; i < 4; ++i) p[i] = (uint8_t)(p[i] * fmaxf(0, a));
            }
        }
    }
}

bool nk_ui_image_grey(const NkUiImage *source, NkUiImage *out) {
    if (!source || !out || !source->rgba_pm || !source->width || !source->height ||
        SIZE_MAX / 4 / source->width < source->height) return false;
    size_t bytes = (size_t)source->width * source->height * 4;
    uint8_t *pixels = malloc(bytes);
    if (!pixels) return false;
    for (size_t i = 0; i < bytes; i += 4) {
        const uint8_t *p = source->rgba_pm + i;
        uint8_t grey = (uint8_t)((54 * p[0] + 183 * p[1] + 19 * p[2]) / 256);
        pixels[i] = pixels[i+1] = pixels[i+2] = grey;
        pixels[i+3] = p[3];
    }
    *out = (NkUiImage){source->width, source->height, pixels, nk_ui_image_new_serial()};
    return true;
}

typedef struct {
    float at, paper;
} NkUiShadeStop;

/* Stops in order; the last one lies past every position asked for. */
static float nk_ui_shade(const NkUiShadeStop *stop, float at) {
    while (at > stop[1].at) ++stop;
    return stop[0].paper + (stop[1].paper - stop[0].paper) * (at - stop[0].at) /
                               (stop[1].at - stop[0].at);
}

bool nk_ui_image_scene(const NkUiImage *source, uint32_t paper, float aspect,
                       NkUiSceneShade shade, float from, NkUiImage *out) {
    static const NkUiShadeStop side[] = {{0,1}, {.42f,1}, {.48f,.94f}, {.52f,.76f}, {.59f,.22f},
                                         {.67f,0}, {2,0}};
    static const NkUiShadeStop corner[] = {{0,1}, {.34f,.95f}, {.48f,.84f}, {.59f,.48f},
                                           {.74f,0}, {2,0}};
    /* The links along the bottom reach further right than the title does. */
    static const NkUiShadeStop links[] = {{0,.97f}, {.6f,.95f}, {.66f,.72f}, {.75f,0}, {2,0}};
    static const NkUiShadeStop tall[] = {{0,1}, {.5f,.96f}, {.64f,.86f}, {.8f,.34f}, {1,0}, {2,0}};
    static const NkUiShadeStop below[] = {{0,0}, {.38f,0}, {.52f,.58f}, {.63f,.9f}, {.76f,1}, {2,1}};
    /* The page's bar lies on the picture as well. */
    static const NkUiShadeStop bar[] = {{0,.78f}, {.07f,.52f}, {.15f,0}, {2,0}};
    if (!source || !out || !source->rgba_pm || !source->width || !source->height ||
        !(aspect > 0) || !isfinite(aspect)) return false;
    float full_w = (float)source->width, full_h = (float)source->height;
    uint32_t w = (uint32_t)fmaxf(1, fminf(full_w, roundf(full_h * aspect)));
    uint32_t h = (uint32_t)fmaxf(1, fminf(full_h, roundf(full_w / aspect)));
    if (SIZE_MAX / 4 / w < h) return false;
    uint8_t *pixels = malloc((size_t)w * h * 4);
    if (!pixels) return false;
    bool page = shade == NK_UI_SCENE_CORNER || shade == NK_UI_SCENE_TALL;
    size_t left = (size_t)((float)(source->width - w) * (shade == NK_UI_SCENE_BELOW ? .88f : 1));
    size_t top = page ? source->height - h : (source->height - h) / 2;
    float ink[] = {(float)(paper >> 24), (float)(paper >> 16 & 255), (float)(paper >> 8 & 255)};
    uint8_t *to = pixels;
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t *p = source->rgba_pm + 4 * ((top + y) * source->width + left);
        float v = ((float)y + .5f) / (float)h, up = (1 - v) / 1.02f;
        float row = page ? 1 - nk_ui_shade(bar, v) : 1 - nk_ui_shade(below, v);
        float low = fminf(1, fmaxf(0, (v - .82f) / .08f));
        for (uint32_t x = 0; x < w; ++x, p += 4, to += 4) {
            float u = ((float)x + .5f) / (float)w, across = u / 1.24f;
            float keep = shade == NK_UI_SCENE_CORNER
                ? row * (1 - fmaxf(nk_ui_shade(corner, sqrtf(across*across + up*up)),
                                   low * nk_ui_shade(links, u)))
                : shade == NK_UI_SCENE_TALL ? row * (1 - nk_ui_shade(tall, u))
                : shade == NK_UI_SCENE_SIDE ? 1 - nk_ui_shade(side, from + (1 - from) * u) : row;
            float under = 1 - keep * (float)p[3] / 255;
            for (int c = 0; c < 3; ++c)
                to[c] = (uint8_t)(fminf(255, (float)p[c] * keep + ink[c] * under) + .5f);
            to[3] = 255;
        }
    }
    *out = (NkUiImage){w, h, pixels, nk_ui_image_new_serial()};
    return true;
}

void nk_ui_image_free(NkUiImage *image) {
    if (image == NULL) {
        return;
    }
    if (image->rgba_pm != NULL) {
        stbi_image_free(image->rgba_pm);
    }
    memset(image, 0, sizeof(*image));
}
