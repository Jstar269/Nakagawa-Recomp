/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
/* texrepl_dds.c - DDS images for texture replacement packs (#2580). See texrepl_dds.h. */
#include "texrepl_dds.h"

#include <stdio.h>
#include <string.h>

/* The file: the signature, DDS_HEADER (124 bytes, its DDS_PIXELFORMAT 32), and DDS_HEADER_DXT10 (20
 * bytes) when the FourCC is "DX10". These are byte offsets from the file's start. */
enum {
    DDS_AT_SIZE = 4, DDS_AT_FLAGS = 8, DDS_AT_HEIGHT = 12, DDS_AT_WIDTH = 16, DDS_AT_DEPTH = 24,
    DDS_AT_MIPS = 28, DDS_AT_PF_SIZE = 76, DDS_AT_PF_FLAGS = 80, DDS_AT_FOURCC = 84, DDS_AT_BITS = 88,
    DDS_AT_MASKS = 92, DDS_AT_CAPS2 = 112, DDS_HEADER_END = 128,
    DDS_AT_DXGI = 128, DDS_AT_DIMENSION = 132, DDS_AT_MISC = 136, DDS_AT_ARRAY = 140, DDS_AT_MISC2 = 144,
    DDS_HEADER10_END = 148
};
#define DDSD_DEPTH 0x800000u
#define DDPF_ALPHAPIXELS 0x1u
#define DDPF_FOURCC 0x4u
#define DDPF_RGB 0x40u
#define DDSCAPS2_CUBEMAP 0x200u
#define DDSCAPS2_VOLUME 0x200000u
#define DDS_DIMENSION_TEXTURE2D 3u
#define DDS_MISC_TEXTURECUBE 0x4u
#define DDS_ALPHA_MODE_PREMULTIPLIED 2u

static uint32_t le16(const unsigned char *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static uint32_t le32(const unsigned char *p) { return le16(p) | le16(p + 2) << 16; }

static uint32_t level_side(int side, int level) {
    const uint32_t s = (uint32_t)side >> level;
    return s ? s : 1u;
}

/* The bytes one level takes: 4x4 blocks, a partial one whole, or rows with no padding (the header's
 * pitch field is not read, as the format's description advises: writers disagree about it). */
static size_t level_bytes(const NkDdsInfo *g, int level) {
    const size_t w = level_side(g->w, level), h = level_side(g->h, level);
    if (g->format == NK_DDS_BYTES) return w * h * g->texel_bytes;
    return ((w + 3u) / 4u) * ((h + 3u) / 4u) * (g->format == NK_DDS_BC1 ? 8u : 16u);
}

static int refuse_format(char *why, size_t why_cap, const unsigned char *cc) {
    int text = 1;
    for (int i = 0; i < 4; i++) text &= cc[i] >= 0x20u && cc[i] < 0x7fu;
    if (text) snprintf(why, why_cap, "DDS format %.4s is not read here", (const char *)cc);
    else snprintf(why, why_cap, "DDS format number %lu is not read here", (unsigned long)le32(cc));
    return 0;
}

/* The byte a channel's mask names in a texel of `bytes` bytes, or -1 when it is not one whole byte. */
static int mask_byte(uint32_t mask, uint32_t bytes) {
    for (uint32_t i = 0; i < bytes; i++)
        if (mask == 0xFFu << (8u * i)) return (int)i;
    return -1;
}

static int set_bytes(NkDdsInfo *g, int r, int gr, int b, int a, uint32_t texel_bytes) {
    g->format = NK_DDS_BYTES;
    g->texel_bytes = texel_bytes;
    g->at[0] = (uint8_t)r;
    g->at[1] = (uint8_t)gr;
    g->at[2] = (uint8_t)b;
    g->at[3] = (uint8_t)a;
    return 1;
}

/* A DX10 header's DXGI_FORMAT; the odd one of each pair is its sRGB form. */
static int format_dx10(NkDdsInfo *g, uint32_t dxgi, char *why, size_t why_cap) {
    switch (dxgi) {
    case 28: case 29: return set_bytes(g, 0, 1, 2, 3, 4);   /* R8G8B8A8 */
    case 87: case 91: return set_bytes(g, 2, 1, 0, 3, 4);   /* B8G8R8A8 */
    case 88: case 93: return set_bytes(g, 2, 1, 0, 4, 4);   /* B8G8R8X8 */
    case 71: case 72: g->format = NK_DDS_BC1; return 1;
    case 74: case 75: g->format = NK_DDS_BC2; return 1;
    case 77: case 78: g->format = NK_DDS_BC3; return 1;
    default: break;
    }
    snprintf(why, why_cap, "DDS DXGI format %lu is not read here", (unsigned long)dxgi);
    return 0;
}

int nk_dds_signature(const void *data, size_t size) {
    return data && size >= 4u && memcmp(data, "DDS ", 4) == 0;
}

int nk_dds_check(const void *data, size_t size, int max_dim, NkDdsInfo *g, char *why, size_t why_cap) {
    const unsigned char *d = (const unsigned char *)data;
    memset(g, 0, sizeof(*g));
    if (!nk_dds_signature(data, size)) { snprintf(why, why_cap, "no DDS signature"); return 0; }
    if (size < DDS_HEADER_END) { snprintf(why, why_cap, "cut short in its DDS header"); return 0; }
    if (le32(d + DDS_AT_SIZE) != 124u || le32(d + DDS_AT_PF_SIZE) != 32u) {
        snprintf(why, why_cap, "its DDS header does not give the sizes 124 and 32");
        return 0;
    }
    const uint32_t w = le32(d + DDS_AT_WIDTH), h = le32(d + DDS_AT_HEIGHT);
    if (w == 0 || h == 0 || max_dim < 1 || w > (uint32_t)max_dim || h > (uint32_t)max_dim) {
        snprintf(why, why_cap, "%lux%lu is not 1 to %d texels a side", (unsigned long)w, (unsigned long)h, max_dim);
        return 0;
    }
    const uint32_t caps2 = le32(d + DDS_AT_CAPS2);
    if (caps2 & DDSCAPS2_CUBEMAP) { snprintf(why, why_cap, "a DDS cube map, not one image"); return 0; }
    if ((caps2 & DDSCAPS2_VOLUME) || ((le32(d + DDS_AT_FLAGS) & DDSD_DEPTH) && le32(d + DDS_AT_DEPTH) > 1u)) {
        snprintf(why, why_cap, "a DDS volume, not one image");
        return 0;
    }
    g->w = (int)w;
    g->h = (int)h;
    g->data_at = DDS_HEADER_END;
    const uint32_t pf = le32(d + DDS_AT_PF_FLAGS);
    const unsigned char *cc = d + DDS_AT_FOURCC;
    if (pf & DDPF_FOURCC) {
        if (!memcmp(cc, "DXT1", 4)) g->format = NK_DDS_BC1;
        else if (!memcmp(cc, "DXT3", 4)) g->format = NK_DDS_BC2;
        else if (!memcmp(cc, "DXT5", 4)) g->format = NK_DDS_BC3;
        else if (!memcmp(cc, "DXT2", 4) || !memcmp(cc, "DXT4", 4)) {
            snprintf(why, why_cap, "DDS format %.4s has premultiplied alpha, which is not read here", (const char *)cc);
            return 0;
        } else if (!memcmp(cc, "DX10", 4)) {
            if (size < DDS_HEADER10_END) { snprintf(why, why_cap, "cut short in its DX10 header"); return 0; }
            g->data_at = DDS_HEADER10_END;
            if (le32(d + DDS_AT_DIMENSION) != DDS_DIMENSION_TEXTURE2D || (le32(d + DDS_AT_MISC) & DDS_MISC_TEXTURECUBE) ||
                le32(d + DDS_AT_ARRAY) != 1u) {
                snprintf(why, why_cap, "its DX10 header names a cube map, a volume or an array, not one 2D image");
                return 0;
            }
            if ((le32(d + DDS_AT_MISC2) & 7u) == DDS_ALPHA_MODE_PREMULTIPLIED) {
                snprintf(why, why_cap, "its DX10 header says premultiplied alpha, which is not read here");
                return 0;
            }
            if (!format_dx10(g, le32(d + DDS_AT_DXGI), why, why_cap)) return 0;
        } else return refuse_format(why, why_cap, cc);
    } else if (pf & DDPF_RGB) {
        const uint32_t bits = le32(d + DDS_AT_BITS), bytes = bits / 8u;
        int at[4] = { -1, -1, -1, 4 };
        if (bits == 24u || bits == 32u) {
            for (int c = 0; c < 3; c++) at[c] = mask_byte(le32(d + DDS_AT_MASKS + 4 * c), bytes);
            if (pf & DDPF_ALPHAPIXELS) at[3] = mask_byte(le32(d + DDS_AT_MASKS + 12), bytes);
        }
        if (at[0] < 0 || at[1] < 0 || at[2] < 0 || at[3] < 0 || at[0] == at[1] || at[0] == at[2] || at[1] == at[2] ||
            at[3] == at[0] || at[3] == at[1] || at[3] == at[2]) {
            snprintf(why, why_cap, "its %lu-bit DDS channel masks are not whole bytes", (unsigned long)bits);
            return 0;
        }
        set_bytes(g, at[0], at[1], at[2], at[3], bytes);
    } else {
        snprintf(why, why_cap, "its DDS pixel format is neither RGB nor block-compressed");
        return 0;
    }
    /* A writer that stores no mip chain may leave the count 0. */
    const uint32_t mips = le32(d + DDS_AT_MIPS);
    int most = 1;
    for (uint32_t side = w > h ? w : h; side > 1u; side >>= 1) most++;
    if (mips > (uint32_t)most) {
        snprintf(why, why_cap, "%lu DDS mip levels, more than %lux%lu has", (unsigned long)mips, (unsigned long)w,
                 (unsigned long)h);
        return 0;
    }
    g->levels = mips ? (int)mips : 1;
    for (int l = 0; l < g->levels; l++) g->data_bytes += level_bytes(g, l);   /* small: w and h are capped */
    if (g->data_bytes > size - g->data_at) {
        snprintf(why, why_cap, "its DDS data is cut short: %llu bytes of %llu", (unsigned long long)(size - g->data_at),
                 (unsigned long long)g->data_bytes);
        return 0;
    }
    return 1;
}

size_t nk_dds_texels(const NkDdsInfo *g) {
    size_t n = 0;
    for (int l = 0; l < g->levels; l++) n += (size_t)level_side(g->w, l) * level_side(g->h, l);
    return n;
}

static uint32_t pack_rgba(uint32_t r, uint32_t g, uint32_t b, uint32_t a) { return r | g << 8 | b << 16 | a << 24; }

/* The eight colour bytes of a BC1, BC2 or BC3 block: two 5:6:5 colours, two more between them by the
 * rounded thirds the format's description gives, and a 2-bit index for each texel. In BC1 alone, a
 * first colour not above the second means one colour halfway and transparent black. */
static void block_colour(const unsigned char *b, int bc1, uint32_t out[16]) {
    const uint32_t c0 = le16(b), c1 = le16(b + 2);
    uint32_t ch[4][3], pal[4];
    for (int k = 0; k < 2; k++) {
        const uint32_t c = k ? c1 : c0, r = c >> 11, g = c >> 5 & 63u, bl = c & 31u;
        ch[k][0] = r << 3 | r >> 2;
        ch[k][1] = g << 2 | g >> 4;
        ch[k][2] = bl << 3 | bl >> 2;
    }
    const int four = !bc1 || c0 > c1;
    for (int c = 0; c < 3; c++) {
        const uint32_t x = ch[0][c], y = ch[1][c];
        ch[2][c] = four ? (2u * x + y + 1u) / 3u : (x + y) / 2u;
        ch[3][c] = four ? (x + 2u * y + 1u) / 3u : 0u;
    }
    for (int k = 0; k < 4; k++) pal[k] = pack_rgba(ch[k][0], ch[k][1], ch[k][2], k == 3 && !four ? 0u : 255u);
    const uint32_t idx = le32(b + 4);
    for (int i = 0; i < 16; i++) out[i] = pal[idx >> (2 * i) & 3u];
}

static void set_alpha(uint32_t *texel, uint32_t a) { *texel = (*texel & 0x00FFFFFFu) | a << 24; }

/* BC2's alpha: 4 bits a texel. */
static void block_alpha4(const unsigned char *b, uint32_t out[16]) {
    for (int i = 0; i < 16; i++) set_alpha(&out[i], (b[i / 2] >> (4 * (i & 1)) & 15u) * 17u);
}

/* BC3's alpha: two values, six more between them (or four, with 0 and 255), and a 3-bit index. */
static void block_alpha8(const unsigned char *b, uint32_t out[16]) {
    const uint32_t a0 = b[0], a1 = b[1];
    uint32_t pal[8] = { a0, a1, 0, 0, 0, 0, 0, 255 };
    if (a0 > a1) for (uint32_t k = 1; k < 7u; k++) pal[k + 1u] = ((7u - k) * a0 + k * a1 + 3u) / 7u;
    else for (uint32_t k = 1; k < 5u; k++) pal[k + 1u] = ((5u - k) * a0 + k * a1 + 2u) / 5u;
    uint64_t idx = 0;
    for (int i = 0; i < 6; i++) idx |= (uint64_t)b[2 + i] << (8 * i);
    for (int i = 0; i < 16; i++) set_alpha(&out[i], pal[idx >> (3 * i) & 7u]);
}

static void decode_blocks(const unsigned char *s, NkDdsFormat f, uint32_t w, uint32_t h, uint32_t *out) {
    uint32_t t[16];
    for (uint32_t y = 0; y < h; y += 4) {
        for (uint32_t x = 0; x < w; x += 4) {
            if (f == NK_DDS_BC1) {
                block_colour(s, 1, t);
                s += 8;
            } else {
                block_colour(s + 8, 0, t);
                if (f == NK_DDS_BC2) block_alpha4(s, t);
                else block_alpha8(s, t);
                s += 16;
            }
            /* A block at the right or bottom edge may hold texels outside the level. */
            const uint32_t bw = w - x < 4u ? w - x : 4u, bh = h - y < 4u ? h - y : 4u;
            for (uint32_t j = 0; j < bh; j++) memcpy(out + (size_t)(y + j) * w + x, t + 4u * j, bw * sizeof(uint32_t));
        }
    }
}

void nk_dds_decode(const void *data, const NkDdsInfo *g, uint32_t *rgba) {
    const unsigned char *s = (const unsigned char *)data + g->data_at;
    for (int l = 0; l < g->levels; l++) {
        const uint32_t w = level_side(g->w, l), h = level_side(g->h, l);
        const size_t n = (size_t)w * h;
        if (g->format == NK_DDS_BYTES) {
            for (size_t i = 0; i < n; i++) {
                const unsigned char *t = s + i * g->texel_bytes;
                rgba[i] = pack_rgba(t[g->at[0]], t[g->at[1]], t[g->at[2]], g->at[3] < 4u ? t[g->at[3]] : 255u);
            }
        } else {
            decode_blocks(s, g->format, w, h, rgba);
        }
        s += level_bytes(g, l);
        rgba += n;
    }
}
