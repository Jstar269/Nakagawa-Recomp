/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#ifndef NK_UI_THEME_H
#define NK_UI_THEME_H

/* The player's design system: colour tokens (one struct per theme), and the
   spacing, radius, type, layout and motion scales every screen draws with.
   docs/PLAYER_UI_DESIGN.md is the written spec; change both together. Sizes are
   logical px: the core multiplies by the UI scale and rounds rects, borders and
   rings to whole device pixels. */

#include "nk_ui.h"
#include "../core/nk_display_size.h" /* the hero art's aspect is the PSP screen's */

/* Colors use 0xRRGGBBAA sRGB bytes. The first fourteen fields are the original
   C3 set; the rest were added with the C5 design pass. */
struct NkUiTheme {
    uint32_t ink;            /* #071927 text and icons on an accent fill */
    uint32_t paper;          /* #F5F8FF primary text */
    uint32_t welcome_intro;
    uint32_t welcome_edge;
    uint32_t surface;        /* #081222 window ground (page) */
    uint32_t surface_raised; /* #14243B bars, cards, panels */
    uint32_t surface_high;   /* #21354D controls, focused rows, chips */
    uint32_t accent_dark;    /* #80F6DA mint: focus, primary action */
    uint32_t accent_light;   /* #2F6FD0 accent on a light surface (reserved) */
    uint32_t accent_pressed; /* #59CBB5 pressed primary button */
    uint32_t ready;          /* #2DD4BF Ready; never the accent */
    uint32_t warning;        /* #FFDA87 needs setup */
    uint32_t info;           /* #C29AF4 experimental (violet, apart from the accent) */
    uint32_t error;          /* #FF9D97 unsupported, failed, remove */
    uint32_t muted;          /* #B5C5DA secondary text */
    uint32_t focus;          /* #80F6DA focus ring */
    uint32_t line;           /* #34455D hairlines and card edges */
    uint32_t line_strong;    /* #536780 control and chip borders */
    uint32_t dim;            /* #98A7BC disabled text and footnotes only */
    uint32_t pressed;        /* #21354D pressed secondary button */
    uint32_t pressed_danger; /* #2A1A1C pressed danger button */
    uint32_t scrim;          /* page at 78% over the game */
    uint32_t art_scrim;      /* page at 72% under a badge on title art */
    uint32_t art_label;      /* #C9D6E3 labels drawn over title art */
    uint32_t placeholder;    /* #3A4552 outline of an art placeholder */
    uint32_t capture;        /* #223046 a row waiting for a button press */
    uint32_t accent_hover;   /* #ACFFEB primary button under the pointer (mint) */
    uint32_t selected_neutral_edge; /* #889DB5 selected Off and scrollbar */
    uint32_t selected_neutral_edge_dimmed; /* #778AA3 weaker edge on an inert row */
};

/* nk_ui_theme_n1() is declared in nk_ui.h. */

/* Launcher measurements, in logical pixels. The toolkit applies the user's
   text scale when it measures a style. Keep that separate from device size. */
typedef struct {
    bool portrait, short_page, large;
    float base, inset, bar, target, gap, launch, shortcuts, panel;
    float tile_pitch, column_gap, row_gap;
    float play_width, more_width, game_play_width, options_width;
    int body, caption, heading, name, game_name;
} NkUiPageSize;

/* Pick a readable paper/ink pair from a small sample of the picture. */
NkUiTheme nk_ui_game_theme(const struct NkUiImage *scene);
NkUiPageSize nk_ui_page(float width, float height, float text_scale);
#define NK_UI_PAGE_RADIUS 12.0f
#define NK_UI_COMMAND_HEIGHT_EM 3.05f
#define NK_UI_ICON_RADIUS 9.0f
#define NK_UI_MARK_PAPER 0xF5F8FFFFu
#define NK_UI_MARK_MINT 0x80F6DAFFu
#define NK_UI_MARK_INK 0x0D223EFFu
#define NK_UI_SHELF_LIMIT 0x244C9BFFu
#define NK_UI_DOCK_COLOR 0x081427FFu
#define NK_UI_ACTION_EDGE 0x8193A9FFu
#define NK_UI_DEVICE_BACKDROP 0x0A1B1AFFu
#define NK_UI_ACTION_FILL 0x101E33FFu
#define NK_UI_SETUP_RAIL 0x557087FFu

/* ---- Spacing: 4 px steps ------------------------------------------------ */
#define NK_UI_SPACE_1 4.0f
#define NK_UI_SPACE_2 8.0f
#define NK_UI_SPACE_3 12.0f
#define NK_UI_SPACE_4 16.0f
#define NK_UI_SPACE_5 20.0f
#define NK_UI_SPACE_6 24.0f
#define NK_UI_SPACE_7 32.0f
#define NK_UI_SPACE_8 48.0f
#define NK_UI_SPACE_9 64.0f

/* ---- Radii --------------------------------------------------------------- */
#define NK_UI_RADIUS_CHIP 4.0f     /* status pills, badges, keycap glyphs */
#define NK_UI_RADIUS_CONTROL 8.0f  /* buttons, rows, segmented controls */
#define NK_UI_RADIUS_TILE 12.0f    /* game cards, panels, the hero */
#define NK_UI_RADIUS_DIALOG 16.0f  /* dialogs and sheets */
#define NK_UI_RADIUS_PILL 999.0f   /* fully round ends (clamped to half the height) */

/* ---- Borders, elevation and focus ---------------------------------------- */
/* Elevation is a step in surface colour plus a 1 px edge; there are no shadows.
   Level 0 page (surface), 1 card (surface_raised + line), 2 control or focused
   row (surface_high + line_strong), 3 dialog (surface_raised + line_strong over
   the scrim). */
#define NK_UI_BORDER_HAIRLINE 1.0f
#define NK_UI_FOCUS_RING_WIDTH 3.0f
#define NK_UI_FOCUS_RING_GAP 3.0f        /* between the element and the ring, in the edge's colour */
#define NK_UI_FOCUS_RING_EDGE 1.0f       /* the dark edge outside the ring */
#define NK_UI_FOCUS_HC_RING_WIDTH 4.0f   /* high contrast: white ring ... */
#define NK_UI_FOCUS_HC_KEYLINE 2.0f      /* ... between black keylines */
/* How far the wider of the two rings reaches outside its control: a scroll that brings a
   control into view shows this much around it, so its ring is never cut. */
#define NK_UI_FOCUS_RING_OUTSET 8.0f     /* high contrast's 2 + 4 + 2; the standard ring's 3 + 3 + 1, or 4 device px at half size */

/* ---- Control sizes -------------------------------------------------------- */
#define NK_UI_CONTROL_HEIGHT 44.0f       /* the minimum touch and pointer target */
#define NK_UI_CONTROL_HEIGHT_LARGE 52.0f
#define NK_UI_CONTROL_HEIGHT_SMALL 34.0f
#define NK_UI_CHIP_HEIGHT 26.0f
#define NK_UI_BADGE_HEIGHT 20.0f
#define NK_UI_GLYPH_SIZE 24.0f           /* prompt glyphs */

/* ---- Layout grid ---------------------------------------------------------- */
#define NK_UI_TOP_BAR_HEIGHT 64.0f
#define NK_UI_PROMPT_BAR_HEIGHT 56.0f
#define NK_UI_GUTTER 32.0f               /* page side margin; 16 below 900 px wide */
#define NK_UI_GUTTER_NARROW 16.0f
#define NK_UI_NARROW_WIDTH 900.0f
#define NK_UI_BODY_PAD_TOP 24.0f
#define NK_UI_BODY_PAD_BOTTOM 16.0f
#define NK_UI_TILE_MIN_PITCH 124.0f  /* minimum pitch to save a third shelf row */
#define NK_UI_TILE_GAP 20.0f  /* gap between game cards */
#define NK_UI_TILE_ROW_GAP 16.0f  /* gap between rows */
#define NK_UI_TILE_ASPECT 1.8f  /* disc icon width over height */
#define NK_UI_TILE_MAX_ART 216.0f  /* maximum icon width on the main grid of a 1280 x 800 window */
#define NK_UI_TILE_DOUBLE_HEIGHT 160.0f  /* twice the disc icon: the tallest when all games fit in that window */
#define NK_UI_TILE_TITLE_LINES 3u  /* nominal page pitch, never a caption limit */
#define NK_UI_DETAIL_ASIDE_WIDTH 520.0f  /* Title detail: hero column */
#define NK_UI_DETAIL_GAP 32.0f
#define NK_UI_HERO_ASPECT (NK_PSP_DISPLAY_HEIGHT_F / NK_PSP_DISPLAY_WIDTH_F)
#define NK_UI_SAFE_AREA_MIN 16.0f        /* never closer to a window edge */

/* ---- Motion (seconds) ------------------------------------------------------ */
/* Reduce motion (prefs or the system) turns every duration into a cut. The
   waves hold one still frame; nothing in the UI ever needs motion to be read. */
#define NK_UI_MOTION_INSTANT 0.0
#define NK_UI_MOTION_FAST 0.12           /* focus ring move, button press */
#define NK_UI_MOTION_BASE 0.20           /* toast in, tab underline */
#define NK_UI_MOTION_SLOW 0.50           /* art crossfade */
#define NK_UI_MOTION_ART_REST 0.60       /* rest on a tile before its art shows */
#define NK_UI_MOTION_MUSIC_REST 1.10     /* rest before preview music starts */
#define NK_UI_MOTION_MUSIC_FADE_IN 1.00
#define NK_UI_MOTION_MUSIC_FADE_OUT 0.45
#define NK_UI_MOTION_WAVE_FRAME (1.0 / 30.0) /* waves redraw at most at 30 Hz */
#define NK_UI_MOTION_FRAME (1.0 / 60.0)      /* one frame where the display's rate is not known */

/* ---- Fonts ----------------------------------------------------------------- */
/* Font slots the host registers (assets/fonts/ui, all SIL OFL 1.1). Slots 4-7
   are the extra weights the type scale needs; slot 8 is the second fallback,
   for the Hangul no other face has. */
enum {
    NK_UI_FONT_BODY = 0,           /* Geist Regular */
    NK_UI_FONT_DISPLAY = 1,        /* Chakra Petch SemiBold */
    NK_UI_FONT_MONO = 2,           /* Geist Mono Regular */
    NK_UI_FONT_CJK = 3,            /* Noto Sans JP Regular (fallback) */
    NK_UI_FONT_BODY_SEMIBOLD = 4,  /* Geist SemiBold */
    NK_UI_FONT_BODY_MEDIUM = 5,    /* Geist Medium */
    NK_UI_FONT_MONO_MEDIUM = 6,    /* Geist Mono Medium */
    NK_UI_FONT_DISPLAY_BOLD = 7,   /* Chakra Petch Bold */
    NK_UI_FONT_KOREAN = 8,         /* Noto Sans KR Regular (fallback after NK_UI_FONT_CJK) */
    NK_UI_FONT_COUNT = 9
};

/* Relative font-file paths for each slot, indexed by the enum above. */
const char *nk_ui_font_path(int font);

/* ---- Type scale ------------------------------------------------------------ */
typedef enum {
    NK_UI_TYPE_DISPLAY_XL = 0, /* Chakra Petch 700 40/44, caps, +0.04em */
    NK_UI_TYPE_DISPLAY,        /* Chakra Petch 700 30/32, caps, +0.04em: screen names */
    NK_UI_TYPE_WORDMARK,       /* Chakra Petch 700 18, caps, +0.06em */
    NK_UI_TYPE_TITLE_XL,       /* Geist 600 30/34: a game's name on its page */
    NK_UI_TYPE_TITLE,          /* Chakra Petch 700 22/28: dialog and panel titles */
    NK_UI_TYPE_HEADING,        /* Geist 600 17/24: card headings */
    NK_UI_TYPE_TILE_TITLE,     /* Geist 600 15/18: game card names */
    NK_UI_TYPE_BODY_L,         /* Geist 400 17/26: lead paragraphs */
    NK_UI_TYPE_BODY,           /* Geist 400 15/22 */
    NK_UI_TYPE_BODY_S,         /* Geist 400 14/21: card paragraphs */
    NK_UI_TYPE_CAPTION,        /* Geist 400 13/19: hints, counts */
    NK_UI_TYPE_FOOTNOTE,       /* Geist 400 12/16, dim */
    NK_UI_TYPE_LABEL,          /* Geist 600 12: buttons, prompts */
    NK_UI_TYPE_LABEL_L,        /* Geist 600 14: the large button */
    NK_UI_TYPE_LABEL_S,        /* Geist 600 11: chips, meta rows */
    NK_UI_TYPE_EYEBROW,        /* Geist 600 11: section headers */
    NK_UI_TYPE_MICRO,          /* Geist Mono 500 10, caps, +0.08em: art badges */
    NK_UI_TYPE_DATA,           /* Geist Mono 400 12/16: disc IDs, figures */
    NK_UI_TYPE_TAB,
    NK_UI_TYPE_TAB_WIDE,
    NK_UI_TYPE_BRAND,
    NK_UI_TYPE_BRAND_WIDE,
    NK_UI_TYPE_COUNT
} NkUiTypeRole;

/* The style for one role. rgba 0 inherits the container's text colour; callers
   usually pass a theme colour. Letter spacing is already in logical px. */
NkUiTextStyle nk_ui_type(NkUiTypeRole role, uint32_t rgba);

#endif /* NK_UI_THEME_H */
