// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

/* ITU-T T.81, Annexes A, B, C, F. One interleaved 8-bit baseline scan. */
#include "nk_jpeg.h"
#include <math.h>
#include <string.h>

typedef struct {
    unsigned count[16];
    const uint8_t *symbols;
} Huffman;

typedef struct {
    const uint8_t *p;
    size_t left;
    unsigned bits, byte;
    Huffman table[2][2];
    const uint8_t *quant[4];
    unsigned id[3], q[3], dc[3], ac[3], interval;
    int predictor[3];
    double basis[8][8];
} Decoder;

static unsigned be16(const uint8_t *p) {
    return p[0] * 256u + p[1];
}

static int tables(Decoder *d, unsigned marker, const uint8_t *p, unsigned n) {
    if (!n) return 0;
    while (n) {
        unsigned id = *p++;
        n--;
        if (marker == 0xdb) {
            if (id >= 4 || n < 64 || memchr(p, 0, 64)) return 0;
            d->quant[id] = p;
            p += 64;
            n -= 64;
        } else {
            if ((id & ~0x11u) || n < 16) return 0;
            Huffman *t = &d->table[id >> 4][id & 1];
            unsigned total = 0, space = 1;
            for (unsigned i = 0; i < 16; i++) {
                space *= 2;
                if (p[i] >= space) return 0; /* reserve the all-ones code */
                space -= p[i];
                total += p[i];
                t->count[i] = p[i];
            }
            if (!total || total > 256 || total > n - 16) return 0;
            t->symbols = p + 16;
            p += 16 + total;
            n -= 16 + total;
        }
    }
    return 1;
}

static int bit(Decoder *d) {
    if (!d->bits) {
        if (!d->left) return -1;
        d->byte = *d->p++;
        d->left--;
        if (d->byte == 255) {
            if (!d->left || *d->p != 0) return -1;
            d->p++;
            d->left--;
        }
        d->bits = 8;
    }
    return (d->byte >> --d->bits) & 1;
}

static int symbol(Decoder *d, const Huffman *t) {
    unsigned base = 0, code = 0;
    for (int i = 0; i < 16; i++) {
        int b = bit(d);
        if (b < 0) return -1;
        code = 2 * code + b;
        if (code < t->count[i]) return t->symbols[base + code];
        base += t->count[i];
        code -= t->count[i];
    }
    return -1;
}

/* A.3.3, inverse DCT in two passes. Clip the last MCU to the plane. */
static void inverse(const Decoder *d, const int *coeff, uint8_t *plane,
                    unsigned w, unsigned h, unsigned x, unsigned y) {
    double tmp[8][8] = {{0}};
    for (unsigned v = 0; v < 8; v++)
        for (unsigned u = 0; u < 8; u++)
            if (coeff[8*v + u])
                for (unsigned i = 0; i < 8; i++)
                    tmp[v][i] += coeff[8*v + u] * d->basis[u][i];
    for (unsigned j = 0; j < 8 && y + j < h; j++)
        for (unsigned i = 0; i < 8 && x + i < w; i++) {
            double sum = 128.5;
            for (unsigned v = 0; v < 8; v++) sum += tmp[v][i] * d->basis[v][j];
            plane[(y + j)*w + x + i] = sum < 0 ? 0 : sum > 255 ? 255 : (uint8_t)sum;
        }
}

static int block(Decoder *d, unsigned c, int *coeff) {
    static const uint8_t zig[64] = {
         0, 1, 8,16, 9, 2, 3,10,17,24,32,25,18,11, 4, 5,
        12,19,26,33,40,48,41,34,27,20,13, 6, 7,14,21,28,
        35,42,49,56,57,50,43,36,29,22,15,23,30,37,44,51,
        58,59,52,45,38,31,39,46,53,60,61,54,47,55,62,63
    };
    for (unsigned k = 0; k < 64; k++) {
        int s = symbol(d, k ? &d->table[1][d->ac[c]] : &d->table[0][d->dc[c]]);
        if (s < 0) return 0;
        if (k && !s) break;
        int n = s & 15, value = 0;
        if (k) {
            if (n > 10 || (!n && s != 0xf0)) return 0;
            k += s >> 4;
            if (k >= 64) return 0;
        } else if (s > 11) return 0;
        for (int i = 0; i < n; i++) {
            int b = bit(d);
            if (b < 0) return 0;
            value = 2 * value + b;
        }
        if (2 * value < (1 << n)) value -= (1 << n) - 1;
        if (!k) {
            value += d->predictor[c];
            if (value < -1024 || value > 1023) return 0;
            d->predictor[c] = value;
        }
        coeff[zig[k]] = value * d->quant[d->q[c]][k];
    }
    return 1;
}

static int marker(Decoder *d) {
    if (d->bits && (d->byte & ((1u << d->bits) - 1)) != (1u << d->bits) - 1) return -1;
    d->bits = 0;
    if (d->left < 2 || *d->p != 255) return -1;
    while (d->left && *d->p == 255) {
        d->p++;
        d->left--;
    }
    if (!d->left) return -1;
    d->left--;
    return *d->p++;
}

static int scan(Decoder *d, const NkJpeg *im, uint8_t *out) {
    unsigned w = im->width, h = im->height, cw = (w+1)/2, ch = (h+1)/2;
    if (out)
        for (int u = 0; u < 8; u++)
            for (int x = 0; x < 8; x++)
                d->basis[u][x] = u ? 0.5 * cos((2*x+1)*u * 3.141592653589793 / 16) : sqrt(0.125);
    unsigned mcu = 0, restart = 0;
    for (unsigned y = 0; y < h; y += 16)
        for (unsigned x = 0; x < w; x += 16, mcu++) {
            if (d->interval && mcu && mcu % d->interval == 0) {
                if (marker(d) != 0xd0 + (int)(restart++ % 8)) return 0;
                memset(d->predictor, 0, sizeof(d->predictor));
            }
            for (unsigned i = 0; i < 6; i++) {
                int coeff[64] = {0};
                if (!block(d, i < 4 ? 0 : i - 3, coeff)) return 0;
                if (!out) continue;
                if (i < 4) inverse(d, coeff, out, w, h, x + 8*(i%2), y + 8*(i/2));
                else inverse(d, coeff, out + w*h + (i-4)*cw*ch, cw, ch, x/2, y/2);
            }
        }
    /* pspautotests tests/jpeg/geb.jpg ends the scan with zero fill. */
    if (!(d->byte & ((1u << d->bits) - 1))) {
        d->bits = 0;
        if (d->left && !*d->p) {
            d->p++;
            d->left--;
        }
    }
    return marker(d) == 0xd9;
}

NkJpegResult nk_jpeg_decode(const uint8_t *data, size_t len, NkJpeg *im,
                            uint8_t *out, size_t capacity) {
    if (!data || !im || len < 2 || be16(data) != 0xffd8) return NK_JPEG_BAD;
    Decoder d = {.p = data + 2, .left = len - 2};
    int frame = 0;
    while (d.left) {
        int tag = marker(&d);
        if (tag < 0 || d.left < 2) return NK_JPEG_BAD;
        unsigned n = be16(d.p);
        if (n < 2 || n > d.left) return NK_JPEG_BAD;
        const uint8_t *p = d.p + 2;
        d.p += n;
        d.left -= n;
        n -= 2;
        if (tag == 0xc4 || tag == 0xdb) {
            if (!tables(&d, tag, p, n)) return NK_JPEG_BAD;
        } else if (tag == 0xdd) {
            if (n != 2) return NK_JPEG_BAD;
            d.interval = be16(p);
        } else if (tag == 0xc2) {
            return NK_JPEG_PROGRESSIVE;
        } else if (tag == 0xc0 || tag == 0xc1) {
            if (frame || n < 6) return NK_JPEG_BAD;
            if (p[0] != 8) return NK_JPEG_PRECISION;
            if (tag != 0xc0) return NK_JPEG_UNSUPPORTED;
            if (p[5] != 3) return NK_JPEG_SAMPLING;
            if (n != 15) return NK_JPEG_BAD;
            uint64_t w = be16(p+3), h = be16(p+1);
            uint64_t bytes = w*h + 2*((w+1)/2)*((h+1)/2);
            if (!w || !h || bytes > INT32_MAX || (out && bytes > capacity)) return NK_JPEG_SIZE;
            *im = (NkJpeg){(unsigned)w, (unsigned)h, (unsigned)bytes};
            for (int i = 0; i < 3; i++) {
                d.id[i] = p[6+3*i];
                if (p[7+3*i] != (i ? 0x11 : 0x22)) return NK_JPEG_SAMPLING;
                d.q[i] = p[8+3*i];
                if (d.q[i] >= 4) return NK_JPEG_BAD;
                for (int j = 0; j < i; j++)
                    if (d.id[j] == d.id[i]) return NK_JPEG_BAD;
            }
            frame = 1;
        } else if (tag == 0xda) {
            if (!frame || n != 10 || p[0] != 3 || p[7] || p[8] != 63 || p[9])
                return NK_JPEG_BAD;
            for (int i = 0; i < 3; i++) {
                if (p[1+2*i] != d.id[i] || (p[2+2*i] & ~0x11u)) return NK_JPEG_BAD;
                d.dc[i] = p[2+2*i] >> 4;
                d.ac[i] = p[2+2*i] & 1;
                if (!d.quant[d.q[i]] || !d.table[0][d.dc[i]].symbols ||
                    !d.table[1][d.ac[i]].symbols) return NK_JPEG_BAD;
            }
            return scan(&d, im, out) ? NK_JPEG_OK : NK_JPEG_BAD;
        } else if (tag != 0xfe && (tag < 0xe0 || tag > 0xef)) {
            return NK_JPEG_UNSUPPORTED;
        }
    }
    return NK_JPEG_BAD;
}
