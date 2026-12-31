/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#include "nk_ui_theme.h"
#include "nk_ui_image.h"

#include <math.h>

static const NkUiTheme g_n1_theme = {
    0x071927FFu, /* ink */
    0xF5F8FFFFu, /* paper */
    0xE3EAF2FFu, /* welcome_intro */
    0x8A95A5FFu, /* welcome_edge */
    0x081222FFu, /* page / surface */
    0x14243BFFu,
    0x21354DFFu,
    0x80F6DAFFu, /* dark surface accent */
    0x2F6FD0FFu, /* light surface accent */
    0x59CBB5FFu,
    0x2DD4BFFFu, /* Ready */
    0xFFDA87FFu, /* warning */
    0xC29AF4FFu, /* info */
    0xFF9D97FFu,
    0xB5C5DAFFu,
    0x80F6DAFFu, /* focus */
    0x34455DFFu, /* line */
    0x536780FFu, /* line_strong */
    0x98A7BCFFu, /* dim */
    0x21354DFFu, /* pressed */
    0x2A1A1CFFu, /* pressed_danger */
    0x081222C7u, /* scrim, 78% */
    0x081222B8u, /* art_scrim, 72% */
    0xC9D6E3FFu, /* art_label */
    0x3A4552FFu, /* placeholder */
    0x223046FFu, /* capture */
    0xACFFEBFFu, /* accent_hover */
    0x889DB5FFu, /* selected_neutral_edge */
    0x778AA3FFu  /* selected_neutral_edge_dimmed */
};

const NkUiTheme *nk_ui_theme_n1(void) {
    return &g_n1_theme;
}

static const char *const g_font_paths[NK_UI_FONT_COUNT] = {
    "assets/fonts/ui/geist/Geist-Regular.ttf",
    "assets/fonts/ui/chakra-petch/ChakraPetch-SemiBold.ttf",
    "assets/fonts/ui/geist-mono/GeistMono-Regular.ttf",
    "assets/fonts/ui/noto-sans-jp/NotoSansJP-Regular.ttf",
    "assets/fonts/ui/geist/Geist-SemiBold.ttf",
    "assets/fonts/ui/geist/Geist-Medium.ttf",
    "assets/fonts/ui/geist-mono/GeistMono-Medium.ttf",
    "assets/fonts/ui/chakra-petch/ChakraPetch-Bold.ttf",
    "assets/fonts/ui/noto-sans-kr/NotoSansKR-Regular.otf"
};

const char *nk_ui_font_path(int font) {
    if (font < 0 || font >= NK_UI_FONT_COUNT) {
        return NULL;
    }
    return g_font_paths[font];
}

/* tracking_em is never negative: the measure and the draw apply only extra
   space after each character (nk_ui_clay_pack_font, nk_ui_draw_add_text_spaced),
   so a negative value would be listed here and never drawn. */
typedef struct {
    int font;
    int size_px;
    float tracking_em;
    float line_height;
} NkUiTypeSpec;

static const NkUiTypeSpec g_type_scale[NK_UI_TYPE_COUNT] = {
    {NK_UI_FONT_DISPLAY_BOLD, 40, 0.04f, 44.0f},   /* display-xl */
    {NK_UI_FONT_DISPLAY_BOLD, 30, 0.04f, 32.0f},   /* display */
    {NK_UI_FONT_DISPLAY_BOLD, 18, 0.06f, 20.0f},   /* wordmark */
    {NK_UI_FONT_BODY_SEMIBOLD, 30, 0.0f, 34.0f},   /* title-xl */
    {NK_UI_FONT_DISPLAY_BOLD, 22, 0.0f, 28.0f},   /* title */
    {NK_UI_FONT_BODY_SEMIBOLD, 17, 0.0f, 24.0f},   /* heading */
    {NK_UI_FONT_BODY_SEMIBOLD, 15, 0.0f, 18.0f},   /* tile title */
    {NK_UI_FONT_BODY, 17, 0.0f, 26.0f},            /* body-l */
    {NK_UI_FONT_BODY, 15, 0.0f, 22.0f},            /* body */
    {NK_UI_FONT_BODY, 14, 0.0f, 21.0f},            /* body-s */
    {NK_UI_FONT_BODY, 13, 0.0f, 19.0f},            /* caption */
    {NK_UI_FONT_BODY, 12, 0.0f, 16.0f},            /* footnote */
    {NK_UI_FONT_BODY_SEMIBOLD, 12, 0.0f, 16.0f},    /* label */
    {NK_UI_FONT_BODY_SEMIBOLD, 14, 0.0f, 18.0f},    /* label-l */
    {NK_UI_FONT_BODY_SEMIBOLD, 11, 0.0f, 14.0f},    /* label-s */
    {NK_UI_FONT_BODY_SEMIBOLD, 11, 0.0f, 14.0f},    /* eyebrow */
    {NK_UI_FONT_MONO_MEDIUM, 10, 0.08f, 12.0f},    /* micro */
    {NK_UI_FONT_MONO, 12, 0.0f, 16.0f},            /* data */
    {NK_UI_FONT_BODY_SEMIBOLD, 17, 0.0f, 22.0f},
    {NK_UI_FONT_BODY_SEMIBOLD, 20, 0.0f, 24.0f},
    {NK_UI_FONT_DISPLAY_BOLD, 20, 0.06f, 24.0f},
    {NK_UI_FONT_DISPLAY_BOLD, 24, 0.06f, 28.0f}
};

NkUiTextStyle nk_ui_type(NkUiTypeRole role, uint32_t rgba) {
    NkUiTextStyle style;
    const NkUiTypeSpec *spec;
    if ((unsigned)role >= (unsigned)NK_UI_TYPE_COUNT) {
        role = NK_UI_TYPE_BODY;
    }
    spec = &g_type_scale[role];
    style.font = spec->font;
    style.size_px = spec->size_px;
    style.rgba = rgba;
    style.letter_spacing = spec->tracking_em * (float)spec->size_px;
    style.line_height = spec->line_height;
    style.center = false;
    style.wrap = role >= NK_UI_TYPE_TITLE_XL && role <= NK_UI_TYPE_FOOTNOTE;
    return style;
}

NkUiPageSize nk_ui_page(float w, float h, float z) {
    NkUiPageSize p;
    p.portrait = w < .96f * h;
    p.short_page = h < 490;
    p.large = z >= 1.4f;
    p.base = p.portrait ? 1 : fmaxf(.925f, fminf(1.2f, fminf(w / 1140,
             fminf(h / 720, fmaxf(1, h / 900)))));
    p.inset = p.portrait ? 20 : roundf(.0435f * w);
    p.bar = p.portrait ? 66 : p.short_page ? 54 : h > 800 ? roundf(68 * p.base) : 68;
    p.target = p.portrait ? 48 : h > 800 ? roundf(46 * p.base) : 44;
    p.gap = p.portrait || p.short_page ? 12 : roundf(16 * p.base);
    p.launch = p.portrait ? (p.large ? 176 : 90) : h <= 600 ? 84 : roundf(122 * p.base);
    p.shortcuts = p.large && h < 620 ? 96 : p.short_page ? 74 : h <= 600 ? 100 : roundf(124 * p.base);
    if (z > 1.5f) {
        p.launch = p.portrait ? 226 : 132;
        p.shortcuts = 128;
    }
    p.panel = p.portrait ? w : fmaxf(fminf(.52f * w, 670), fminf(.66f * w, 596 * p.base * z));
    p.body = (int)roundf(16 * p.base);
    p.caption = (int)fmaxf(13, roundf(13 * p.base));
    p.heading = (int)roundf((p.portrait ? 26 : 34) * p.base);
    p.name = p.portrait ? 18 : (int)roundf((h <= 600 ? 24 : 30) * p.base);
    p.game_name = p.portrait ? 30 : (int)roundf(53 * p.base);
    /* Buttons grow with the type. Tile pitch grows more slowly, since
       a name has room to wrap under its picture. */
    p.play_width = p.portrait ? 80*z : roundf(7.6f * p.body * z);
    p.more_width = p.portrait ? p.target : roundf(9.4f * p.body * z);
    p.game_play_width = roundf(9.25f * p.body * z);
    p.options_width = roundf(8 * p.body * z);
    p.tile_pitch = w >= 1140 ? 177 * powf(z, .84f) : 158 * powf(z, .65f);
    p.column_gap = p.portrait ? 14 : w >= 1140 ? NK_UI_TILE_GAP : 16;
    p.row_gap = p.large ? 12 : p.portrait ? 18 : NK_UI_TILE_ROW_GAP;
    return p;
}

NkUiTheme nk_ui_game_theme(const NkUiImage *scene) {
    NkUiTheme t = g_n1_theme;
    if (!scene || !scene->rgba_pm || !scene->width || !scene->height) return t;
    /* Each sample votes once. Near-grey pixels do not dictate hue. */
    enum { GREY, SKY, GREEN, RED, GOLD, COLOURS };
    unsigned votes[COLOURS] = {0}, samples = 0;
    unsigned side[3] = {0}, side_samples = 0;   /* the part the text lies on */
    for (size_t y = 0; y < scene->height; y += 1 + scene->height/12) {
        for (size_t x = 0; x < scene->width; x += 1 + scene->width/20) {
            const uint8_t *p = scene->rgba_pm + 4 * (y * scene->width + x);
            if (p[3] < 192) continue;
            unsigned r = p[0], g = p[1], b = p[2];
            ++samples;
            if (x * 12 < scene->width * 5) {
                side[0] += r, side[1] += g, side[2] += b;
                ++side_samples;
            }
            if (fmaxf(r,fmaxf(g,b)) - fminf(r,fminf(g,b)) < 26) continue;
            ++votes[g > b && g >= r ? GREEN : r > b && r > g ? (g > .73f*r ? GOLD : RED) : SKY];
        }
    }
    if (!samples) return t;
    unsigned hue = GREY;
    votes[GREY] = samples/12;
    for (unsigned i = 1; i < COLOURS; ++i)
        if (votes[i] > votes[hue]) hue = i;
    static const uint32_t backgrounds[] = {0x10121FFF,0x09162AFF,0x0A1C1BFF,0x20141BFF,0x1B1713FF};
    static const uint32_t accents[] = {0xACCAFAFF,0x82E1FFFF,0xC3F77BFF,0xFFB993FF,0xFFDA86FF};
    t.surface = backgrounds[hue];
    t.accent_dark = accents[hue];
    /* A bright side keeps its light, with dark type on a leaf, sand or ice paper. */
    if (25*side[0] + 65*side[1] + 10*side[2] >= 12500 * side_samples && side_samples) {
        static const struct {
            uint32_t surface, paper, muted, line, line_strong, raised, accent, hover, pressed;
        } day[] = {
            {0xE8F5DBFF,0x152918FF,0x354E39FF,0xB9CDB1FF,0x5C715EFF,0xD8EAC9FF,0x366600FF,0x274D00FF,0x1B3900FF},
            {0xFFF0DCFF,0x301F10FF,0x674823FF,0xDCC5AAFF,0x86694AFF,0xF4DBBCFF,0x8D390DFF,0x702B07FF,0x542004FF},
            {0xDEF7FAFF,0x0B2336FF,0x355266FF,0xA6CBD7FF,0x52717FFF,0xBCEAF4FF,0x025679FF,0x01415CFF,0x013044FF}};
        int k = side[0] > side[1] ? 1 : side[2] > side[1] ? 2 : 0;
        t.surface = day[k].surface;
        t.paper = day[k].paper;
        t.muted = day[k].muted;
        t.line = t.pressed = day[k].line;
        t.line_strong = day[k].line_strong;
        t.surface_raised = t.surface_high = day[k].raised;
        t.ink = 0xFFFFFFFF;
        t.accent_dark = day[k].accent;
        t.accent_hover = day[k].hover;
        t.accent_pressed = day[k].pressed;
        t.warning = 0x814217FF;
        t.error = 0x941F1AFF;
    }
    t.focus = t.accent_dark;
    return t;
}
