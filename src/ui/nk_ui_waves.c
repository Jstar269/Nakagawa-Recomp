/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#include "nk_ui_waves.h"
#include "nk_ui.h"
#include "nk_ui_image.h"
#include "nk_ui_theme.h"

#include <math.h>
#include <stdint.h>
#include <string.h>

/* The ribbons run from a steel blue to the brand's blues; the months tint
   them along an arc from winter steel through spring teal-blue to the summer
   accent, then autumn periwinkle and dusk slate. */
static const uint32_t g_base_colors[NK_UI_WAVES_RIBBON_COUNT] = {
    0x5E9CC2FFu, 0x2F6FD0FFu, 0x6B9FF0FFu, 0xA9C8F7FFu
};

static const uint32_t g_month_tints[NK_UI_WAVES_TINT_COUNT] = {
    0x5E8CB8FFu, 0x5894C4FFu, 0x4F9CCBFFu, 0x4BA3C9FFu,
    0x59A9DDFFu, 0x6AA9ECFFu, 0x6B9FF0FFu, 0x84AEF2FFu,
    0x7C96DEFFu, 0x6F86C8FFu, 0x6479AEFFu, 0x5F7F9FFFu
};

static const double g_ribbon_base[NK_UI_WAVES_RIBBON_COUNT] = {
    0.64, 0.73, 0.80, 0.70
};
static const double g_ribbon_width[NK_UI_WAVES_RIBBON_COUNT] = {
    0.17, 0.12, 0.085, 0.055
};
static const double g_ribbon_depth[NK_UI_WAVES_RIBBON_COUNT] = {
    0.30, 0.55, 0.80, 1.00
};
static const double g_ribbon_seed[NK_UI_WAVES_RIBBON_COUNT] = {
    0.6, 2.1, 4.0, 5.3
};
static const double g_wave_amplitude[3] = {0.055, 0.030, 0.014};
static const double g_wave_frequency[3] = {0.32, 0.71, 1.37};
static const double g_wave_speed[3] = {0.090, -0.140, 0.230};
static const double g_wave_seed_factor[3] = {1.0, 1.7, 2.9};
static const double g_tau = 6.28318530717958647692;

static uint32_t nk_ui_mix_half(uint32_t a, uint32_t b) {
    uint32_t r = (((a >> 24) & 0xFFu) + ((b >> 24) & 0xFFu) + 1u) / 2u;
    uint32_t g = (((a >> 16) & 0xFFu) + ((b >> 16) & 0xFFu) + 1u) / 2u;
    uint32_t blue = (((a >> 8) & 0xFFu) + ((b >> 8) & 0xFFu) + 1u) / 2u;
    return (r << 24) | (g << 16) | (blue << 8) | 0xFFu;
}

static void nk_ui_color_float(uint32_t rgba, float out[4]) {
    out[0] = (float)((rgba >> 24) & 0xFFu) / 255.0f;
    out[1] = (float)((rgba >> 16) & 0xFFu) / 255.0f;
    out[2] = (float)((rgba >> 8) & 0xFFu) / 255.0f;
    out[3] = (float)(rgba & 0xFFu) / 255.0f;
}

static float nk_ui_srgb_to_linear(float channel) {
    if (channel <= 0.04045f) {
        return channel / 12.92f;
    }
    return powf((channel + 0.055f) / 1.055f, 2.4f);
}

static float nk_ui_luminance(float r, float g, float b) {
    return 0.2126f * nk_ui_srgb_to_linear(r) +
           0.7152f * nk_ui_srgb_to_linear(g) +
           0.0722f * nk_ui_srgb_to_linear(b);
}

static float nk_ui_composite_luminance(uint32_t surface, uint32_t color, float alpha) {
    float s[4];
    float c[4];
    nk_ui_color_float(surface, s);
    nk_ui_color_float(color, c);
    return nk_ui_luminance(s[0] * (1.0f - alpha) + c[0] * alpha,
                           s[1] * (1.0f - alpha) + c[1] * alpha,
                           s[2] * (1.0f - alpha) + c[2] * alpha);
}

bool nk_ui_waves_palette(unsigned tint_index, NkUiWavePalette *out) {
    unsigned i;
    uint32_t tint;
    if (out == NULL || tint_index > NK_UI_WAVES_TINT_COUNT) {
        return false;
    }
    tint = tint_index == 0 ? 0u : g_month_tints[tint_index - 1u];
    for (i = 0; i < NK_UI_WAVES_RIBBON_COUNT; ++i) {
        out->rgba[i] = tint_index == 0 ? g_base_colors[i] :
                       nk_ui_mix_half(g_base_colors[i], tint);
    }
    /* The waves sit on the N1 page; its theme token is the one surface they are
       solved against, never a second copy of the colour. */
    uint32_t surface = nk_ui_theme_n1()->surface;
    out->cap = nk_ui_waves_compute_cap(out, surface, NK_UI_WAVES_LUMINANCE_MAX,
                                       NK_UI_WAVES_ALPHA_CAP_MAX);
    out->welcome_cap = nk_ui_waves_compute_cap(out, surface, NK_UI_WAVES_WELCOME_MAX, 0.6f);
    return true;
}

float nk_ui_waves_compute_cap(const NkUiWavePalette *palette, uint32_t surface_rgba,
                              float limit, float high) {
    float low = 0.0f;
    unsigned iteration;
    unsigned i;
    if (palette == NULL) {
        return 0.0f;
    }
    for (iteration = 0; iteration < 28u; ++iteration) {
        float middle = (low + high) * 0.5f;
        bool within_limit = true;
        for (i = 0; i < NK_UI_WAVES_RIBBON_COUNT; ++i) {
            if (nk_ui_composite_luminance(surface_rgba, palette->rgba[i], middle) > limit) {
                within_limit = false;
                break;
            }
        }
        if (within_limit) {
            low = middle;
        } else {
            high = middle;
        }
    }
    return low;
}

/* The launcher backdrop's scrim (nk_ui_backdrop_scrim in nk_ui.h): its worst case is a
   white picture fading in over waves as bright as their limit allows. */
static float nk_ui_backdrop_channel(float wave, float surface, float fade, float scrim) {
    return (wave * (1.0f - fade) + fade) * (1.0f - scrim) + surface * scrim;
}

float nk_ui_backdrop_scrim(float fade) {
    float surface[3];
    uint32_t surface_rgba = nk_ui_theme_n1()->surface;
    float wave = 0.0f;
    float low;
    float high;
    unsigned i;
    if (!(fade > 0.0f)) return 0.0f;
    surface[0] = (float)((surface_rgba >> 24) & 0xFFu) / 255.0f;
    surface[1] = (float)((surface_rgba >> 16) & 0xFFu) / 255.0f;
    surface[2] = (float)((surface_rgba >> 8) & 0xFFu) / 255.0f;
    if (fade > 1.0f) fade = 1.0f;
    /* The grey whose luminance is the limit. */
    low = 0.0f;
    high = 1.0f;
    for (i = 0u; i < 28u; ++i) {
        float middle = (low + high) * 0.5f;
        if (nk_ui_luminance(middle, middle, middle) > NK_UI_WAVES_LUMINANCE_MAX) {
            high = middle;
        } else {
            low = middle;
        }
    }
    wave = low;
    /* The least scrim that brings the worst case to the limit. */
    low = 0.0f;
    high = 1.0f;
    for (i = 0u; i < 28u; ++i) {
        float middle = (low + high) * 0.5f;
        float l = nk_ui_luminance(nk_ui_backdrop_channel(wave, surface[0], fade, middle),
                                  nk_ui_backdrop_channel(wave, surface[1], fade, middle),
                                  nk_ui_backdrop_channel(wave, surface[2], fade, middle));
        if (l > NK_UI_WAVES_LUMINANCE_MAX) {
            low = middle;
        } else {
            high = middle;
        }
    }
    return high;
}

bool nk_ui_waves_contrast_ok(const NkUiWavePalette *palette, uint32_t surface_rgba,
                             float luminance_limit) {
    float cap;
    unsigned i;
    if (palette == NULL || !isfinite(luminance_limit) || luminance_limit <= 0.0f) {
        return false;
    }
    cap = nk_ui_waves_compute_cap(palette, surface_rgba, NK_UI_WAVES_LUMINANCE_MAX,
                                  NK_UI_WAVES_ALPHA_CAP_MAX);
    if (cap < 0.0f || cap > NK_UI_WAVES_ALPHA_CAP_MAX + 1e-6f) {
        return false;
    }
    for (i = 0; i < NK_UI_WAVES_RIBBON_COUNT; ++i) {
        if (nk_ui_composite_luminance(surface_rgba, palette->rgba[i], cap) > luminance_limit) {
            return false;
        }
    }
    return true;
}

static double nk_ui_wrap_phase(double phase) {
    phase = fmod(phase, g_tau);
    if (phase < 0.0) {
        phase += g_tau;
    }
    return phase;
}

void nk_ui_waves_command(double now_s, float width_px, float height_px,
                         const NkUiWavePalette *palette, NkUiWavesCommand *out) {
    unsigned i;
    unsigned j;
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (!isfinite(now_s)) {
        now_s = NK_UI_STILL_TIME_S;
    }
    out->width_px = width_px > 0.0f ? width_px : 0.0f;
    out->height_px = height_px > 0.0f ? height_px : 0.0f;
    if (palette == NULL) {
        return;
    }
    out->cap = palette->cap;
    for (i = 0; i < NK_UI_WAVES_RIBBON_COUNT; ++i) {
        for (j = 0; j < 3u; ++j) {
            out->phase[i][j] = nk_ui_wrap_phase(
                g_wave_speed[j] * g_ribbon_depth[i] * now_s +
                g_wave_seed_factor[j] * g_ribbon_seed[i]);
        }
        out->width_phase[i] = nk_ui_wrap_phase(
            0.05 * g_ribbon_depth[i] * now_s + 1.3 * g_ribbon_seed[i]);
        nk_ui_color_float(palette->rgba[i], out->color_rgba[i]);
    }
}

static float nk_ui_smoothstep(float value) {
    float t = value;
    if (t < 0.0f) {
        t = 0.0f;
    } else if (t > 1.0f) {
        t = 1.0f;
    }
    return t * t * (3.0f - 2.0f * t);
}

static uint8_t nk_ui_to_byte(float value) {
    float scaled = value * 255.0f;
    if (scaled < 0.0f) {
        scaled = 0.0f;
    } else if (scaled > 255.0f) {
        scaled = 255.0f;
    }
    return (uint8_t)(scaled + 0.5f);
}

bool nk_ui_waves_render_rgba(const NkUiWavePalette *palette, double now_s,
                             uint32_t width, uint32_t height, uint8_t *pixels,
                             size_t stride) {
    NkUiWavesCommand command;
    if (palette == NULL) {
        return false;
    }
    nk_ui_waves_command(now_s, (float)width, (float)height, palette, &command);
    return nk_ui_waves_render_command(&command, width, height, pixels, stride);
}

/* Shapes are measured in target heights, so a smaller target draws the same
   picture at lower resolution; the backend scales it up with a linear filter. */
bool nk_ui_waves_render_command(const NkUiWavesCommand *source, uint32_t width,
                                uint32_t height, uint8_t *pixels, size_t stride) {
    NkUiWavesCommand command;
    enum { steps = 2048, rows = 256 };
    float profile[steps + 1];
    float peak[NK_UI_WAVES_RIBBON_COUNT];
    uint32_t x;
    uint32_t y;
    if (source == NULL || pixels == NULL || width == 0u || height == 0u ||
#if SIZE_MAX < UINT64_MAX
        (size_t)width > SIZE_MAX / 4u ||
#endif
        stride < (size_t)width * 4u ||
        (size_t)height > SIZE_MAX / stride) {
        return false;
    }
    command = *source;
    /* All ribbons share one profile. Sample it once per picture so concurrent
       renders need no shared state. Beyond its edge even the bell is below 1e-13. */
    for (unsigned k = 0; k <= steps; ++k) {
        double d = (double)k / steps;
        double body = 1.0 - nk_ui_smoothstep((float)d);
        profile[k] = (float)(0.45 * body * body + 0.55 * exp(-30.0 * d * d));
    }
    for (unsigned i = 0; i < NK_UI_WAVES_RIBBON_COUNT; ++i) {
        peak[i] = (float)((0.12 + 0.07 * g_ribbon_depth[i]) * (1.0 + 2.0 * command.level));
        command.color_rgba[i][3] = 1.0f;
    }
    for (x = 0; x < width; ++x) {
        double horizontal = (double)x / (double)height;
        double centers[NK_UI_WAVES_RIBBON_COUNT];
        double scales[NK_UI_WAVES_RIBBON_COUNT];
        uint32_t first[NK_UI_WAVES_RIBBON_COUNT], end[NK_UI_WAVES_RIBBON_COUNT];
        unsigned i;
        for (i = 0; i < NK_UI_WAVES_RIBBON_COUNT; ++i) {
            double wave = 0.0;
            double depth_scale = 0.6 + 0.4 * g_ribbon_depth[i];
            double width_breath;
            unsigned j;
            for (j = 0; j < 3u; ++j) {
                wave += g_wave_amplitude[j] *
                        sin(g_tau * g_wave_frequency[j] * horizontal +
                            command.phase[i][j]);
            }
            centers[i] = (g_ribbon_base[i] + depth_scale * wave) * height;
            width_breath = 1.0 + 0.25 *
                sin(g_tau * 0.23 * horizontal + command.width_phase[i]);
            double radius = g_ribbon_width[i] * width_breath * height;
            if (!isfinite(centers[i]) || !isfinite(radius)) return false;
            scales[i] = steps / radius;
            first[i] = (uint32_t)fmax(0, ceil(centers[i] - radius));
            end[i] = (uint32_t)fmin(height, ceil(centers[i] + radius));
        }
        /* Blend in ribbon order. Work in short column sections even on tall targets. */
        for (uint32_t top = 0; top < height; ) {
            uint32_t bottom = height - top > rows ? top + rows : height;
            float column[rows][4];
            memset(column, 0, (bottom - top) * sizeof(column[0]));
            for (i = 0; i < NK_UI_WAVES_RIBBON_COUNT; ++i) {
                uint32_t stop = end[i] < bottom ? end[i] : bottom;
                for (y = first[i] > top ? first[i] : top; y < stop; ++y) {
                    unsigned k = (unsigned)(fabs(y - centers[i]) * scales[i] + 0.5);
                    float a = peak[i] * profile[k];
                    float *rgba = column[y - top];
                    for (unsigned c = 0; c < 4; ++c) {
                        rgba[c] = rgba[c] * (1.0f - a) + command.color_rgba[i][c] * a;
                    }
                }
            }
            for (y = top; y < bottom; ++y) {
                float *rgba = column[y - top];
                uint8_t *pixel = pixels + (size_t)y * stride + (size_t)x * 4u;
                if (rgba[3] == 0.0f) {
                    memset(pixel, 0, 4);
                    continue;
                }
                if (rgba[3] > command.cap && rgba[3] > 0.0f) {
                    float reduction = command.cap / rgba[3];
                    rgba[0] *= reduction;
                    rgba[1] *= reduction;
                    rgba[2] *= reduction;
                    rgba[3] = command.cap;
                }
                for (unsigned c = 0; c < 4; ++c) pixel[c] = nk_ui_to_byte(rgba[c]);
            }
            top = bottom;
        }
    }
    return true;
}

/* A still for the library. Solve each cubic once per column, then paint
   the layers together. Both sizes stay valid across resizes and fades. */
static float wave_curve(float a, float b, float c, float d, float t) {
    float s = 1 - t;
    return s*s*s*a + 3*s*t*(s*b + t*c) + t*t*t*d;
}

static float wave_at(float x, float b, float c, float y0, float y1, float y2, float y3) {
    float lo = 0, hi = 1;
    for (int i = 0; i < 12; ++i) {
        float t = (lo + hi) * .5f;
        if (wave_curve(0, b, c, 1200, t) < x) lo = t;
        else hi = t;
    }
    return wave_curve(y0, y1, y2, y3, lo);
}

const NkUiImage *nk_ui_shelf_wave(bool portrait) {
    enum { W = 960, H = 540 };
    static uint8_t pixels[2][W * H * 4];
    static NkUiImage cache[2];
    NkUiImage *image = &cache[portrait];
    if (image->serial) return image;
    int w = portrait ? H : W, h = portrait ? W : H;
    *image = (NkUiImage){w, h, pixels[portrait], nk_ui_image_new_serial()};
    for (int i = 0; i < w; ++i) {
        float x = 1200.f * i / w;
        float first = wave_at(x, 350, 420, 60, 60, 315, 18);
        float last = wave_at(x, 300, 923, 176, 344, -23, 107);
        float crest = wave_at(x, 535, 825, 151, 310, -13, 111);
        float foot = wave_at(x, 312, 890, 155, 360, 48, 140);
        float line[7];
        for (int k = 0; k < 7; ++k)
            line[k] = wave_at(x, 540, 842, 152+7*k, 338+7*k, -45+10*k, 105+2*k);
        for (int j = 0; j < h; ++j) {
            float y = 380 * ((float)j/h - (portrait ? .47f : .46f)) / (portrait ? .36f : .60f);
            float light = fminf(1, fmaxf(0, (float)j/h + .25f*i/w - .1f));
            float back = fminf(1, fmaxf(0, y-first+.5f));
            float front = fminf(1, fmaxf(0, y-last+.5f));
            float blue = (back + front * (1 - .55f*back)) * fminf(1, fmaxf(0, (295-y)/210));
            float foam = fminf(1, fmaxf(0, fminf(y-crest, foot-y)+.5f)) * .20f;
            for (int k = 0; k < 7; ++k) {
                float edge = fmaxf(0, 1 - fabsf(y-line[k])) * (.85f-.1f*k);
                foam = fmaxf(foam, edge);
            }
            foam *= (.16f + .84f*i/w) * .65f;
            float a = portrait ? .65f : 1;
            uint8_t *p = image->rgba_pm + 4*(j*w+i);
            p[0] = (uint8_t)(7 + 9*light + a*(13*blue + 20*foam));
            p[1] = (uint8_t)(19 + 18*light + a*(42*blue + 88*foam));
            p[2] = (uint8_t)(33 + 44*light + a*(68*blue + 82*foam));
            /* The brightest possible pixel under a transparent tile must
               still contrast with its smaller copy label. */
            for (int channel = 0; channel < 3; ++channel) {
                uint8_t limit = (uint8_t)(NK_UI_SHELF_LIMIT >> (24 - 8*channel));
                if (p[channel] > limit) p[channel] = limit;
            }
            p[3] = 255;
        }
    }
    return image;
}
