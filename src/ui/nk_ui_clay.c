/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#include "nk_ui.h"
#include "nk_ui_draw.h"

#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* Clay is vendored as upstream wrote it: C99 plus anonymous unions and empty
   initializers, with a few unused locals and mixed-sign compares. Its warnings
   are silenced here, at the one place it is compiled, and nowhere else. */
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#pragma GCC diagnostic ignored "-Wsign-compare"
#endif
#if defined(_MSC_VER)
#pragma warning(push)
/* 4244/4305 narrowing, 4201 nameless union, 4189 unused local, 4018/4389 sign. */
#pragma warning(disable: 4244 4305 4201 4189 4018 4389)
#endif
#define CLAY_IMPLEMENTATION
#include "clay.h"
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

/* How many text styles (font, letter spacing and line height) the Clay
   measure cache can tell apart at once; nk_ui_clay_begin starts over when half
   are in use, so a frame always has at least half to itself. */
#define NK_UI_CLAY_TEXT_STYLE_MAX 256u

typedef struct {
    uint16_t font;        /* the font and letter spacing (nk_ui_clay_pack_font) */
    uint16_t line_height; /* the line box Clay lays the run's lines in */
} NkUiClayTextStyle;

typedef struct {
    Clay_Context *context;
    Clay_Context *previous_context;
    char *memory;
    size_t memory_size;
    NkUiTextBackend text;
    float density;
    /* The text size (NkUiViewport.text_size_pct / 100): type is measured,
       spaced, given line heights and drawn this much larger on top of density,
       while every box, gap and padding keeps the density alone. */
    float text_scale;
    Clay_Dimensions dimensions; /* the layout's size, given to Clay as each frame begins */
    bool frame_open;
    bool failed;                /* a fatal layout error this frame */
    void (*report_error)(void *user, const NkUiLayoutError *error);
    void *report_user;
    uint32_t frame_errors;      /* one bit per Clay_ErrorType raised this frame */
    uint32_t previous_errors;   /* the same for the frame before */
    /* Where scroll containers Clay has not laid out yet start, applied as each
       opens; a request no container took is dropped when the frame ends. */
    struct {
        NkUiId id;
        float offset;
    } starts[NK_UI_SCROLL_MAX];
    size_t start_count;
    bool transitioning;         /* a transition ran in the last layout */
    /* The held pointer's drag: the scroll container it moves (a Clay element id, 0 for none),
       the pointer's y when that container last followed it, how far its content has moved with
       the pointer since the press, and whether that ever went past NK_UI_CLAY_DRAG_SLOP. */
    uint32_t drag_id;
    float drag_y;
    float drag_moved;
    bool dragged;
    /* The text styles of the runs since the measure cache was last emptied:
       a run's Clay fontId is its style's index here. */
    NkUiClayTextStyle text_styles[NK_UI_CLAY_TEXT_STYLE_MAX];
    size_t text_style_count;
} NkUiClay;

/* Clay calls a transition's handler, with no user pointer, for each element
   still transitioning while Clay_EndLayout runs; nk_ui_clay_end clears this
   before the layout and reads it after, on the thread that lays out. */
static bool g_nk_ui_clay_eased;

static bool nk_ui_clay_ease(Clay_TransitionCallbackArguments arguments) {
    g_nk_ui_clay_eased = true;
    return Clay_EaseOut(arguments);
}

/* Clay moves a scroll container 10 px per unit of wheel delta. */
#define NK_UI_CLAY_WHEEL_UNIT 10.0f
/* A press that has moved content by no more than this, in logical px, is still a click: a
   hand is never quite still. */
#define NK_UI_CLAY_DRAG_SLOP 8.0f

static Clay_ElementId nk_ui_clay_container_id(NkUiId id) {
    return Clay_GetElementIdWithIndex(CLAY_STRING("nk_ui.container"), id);
}

static NkUiPixelRect nk_ui_clay_round_box(Clay_BoundingBox box, float density) {
    NkUiRect rect = {box.x, box.y, box.width, box.height};
    return nk_ui_round_rect(rect, density);
}

/* A clip is the box as it is drawn: its edges round to the nearest device pixel,
   as every rect's do (nk_ui_round_rect). Rounded outwards instead, a scroll
   container at a fractional density let its content paint one pixel row over
   the bar beside it. */
static NkUiPixelRect nk_ui_clay_round_scissor(Clay_BoundingBox box, float density) {
    NkUiPixelRect rect;
    rect.x0 = nk_ui_round_edge(box.x, density);
    rect.y0 = nk_ui_round_edge(box.y, density);
    rect.x1 = nk_ui_round_edge(box.x + box.width, density);
    rect.y1 = nk_ui_round_edge(box.y + box.height, density);
    return rect;
}

static uint32_t nk_ui_clay_color(Clay_Color color) {
    unsigned r;
    unsigned g;
    unsigned b;
    unsigned a;
    float values[4] = {color.r, color.g, color.b, color.a};
    unsigned channels[4];
    unsigned i;
    for (i = 0; i < 4u; ++i) {
        float value = values[i];
        if (!isfinite(value) || value < 0.0f) {
            value = 0.0f;
        } else if (value > 255.0f) {
            value = 255.0f;
        }
        channels[i] = (unsigned)floorf(value + 0.5f);
    }
    r = channels[0];
    g = channels[1];
    b = channels[2];
    a = channels[3];
    return (r << 24) | (g << 16) | (b << 8) | a;
}

/* Clay stores letter spacing as a whole number, so the letter spacing travels
   beside the font instead (in eighths of a logical pixel, in the high bits) and
   Clay's own letterSpacing stays zero. A run's Clay fontId is the index of its
   whole text style (nk_ui_clay_text_style_index), not this packing. */
#define NK_UI_CLAY_FONT_BITS 4u
#define NK_UI_CLAY_FONT_MASK 0x000Fu
#define NK_UI_CLAY_SPACING_STEPS 8.0f

static uint16_t nk_ui_clay_pack_font(int font, float letter_spacing) {
    unsigned steps = 0u;
    if (font < 0) font = 0;
    if (font > (int)NK_UI_CLAY_FONT_MASK) font = (int)NK_UI_CLAY_FONT_MASK;
    if (isfinite(letter_spacing) && letter_spacing > 0.0f) {
        float scaled = floorf(letter_spacing * NK_UI_CLAY_SPACING_STEPS + 0.5f);
        steps = scaled > 4095.0f ? 4095u : (unsigned)scaled;
    }
    return (uint16_t)((steps << NK_UI_CLAY_FONT_BITS) | (unsigned)font);
}

static int nk_ui_clay_font(uint16_t packed) {
    return (int)(packed & NK_UI_CLAY_FONT_MASK);
}

static float nk_ui_clay_spacing(uint16_t packed) {
    return (float)(packed >> NK_UI_CLAY_FONT_BITS) / NK_UI_CLAY_SPACING_STEPS;
}

/* Clay keys its text-measure cache on the text, fontId, fontSize and
   letterSpacing alone, and nk_ui_clay_measure gives a run its line height, so
   the fontId names the font, the letter spacing and the line height together:
   two runs that differ only in line height are measured apart. Writes the
   style's index; false when the table is full. */
static bool nk_ui_clay_text_style_index(NkUiClay *clay, uint16_t font, uint16_t line_height,
                                        uint16_t *index) {
    size_t i;
    for (i = 0; i < clay->text_style_count; ++i) {
        if (clay->text_styles[i].font == font && clay->text_styles[i].line_height == line_height) {
            *index = (uint16_t)i;
            return true;
        }
    }
    if (clay->text_style_count >= NK_UI_CLAY_TEXT_STYLE_MAX) {
        return false;
    }
    clay->text_styles[clay->text_style_count].font = font;
    clay->text_styles[clay->text_style_count].line_height = line_height;
    *index = (uint16_t)clay->text_style_count++;
    return true;
}

/* The font and letter spacing of the style a Clay fontId names; false for an
   index this context never gave out. */
static bool nk_ui_clay_text_style_font(const NkUiClay *clay, uint16_t index, uint16_t *font) {
    if (index >= clay->text_style_count) {
        return false;
    }
    *font = clay->text_styles[index].font;
    return true;
}

/* Empties the text-style table with Clay's measure cache, which keys on its
   indices. */
static void nk_ui_clay_reset_text_styles(NkUiClay *clay) {
    clay->text_style_count = 0u;
    Clay_ResetMeasureTextCache();
}

/* A style's letter spacing as Clay lays it out (in eighths of a logical px),
   for measuring a run the way it is drawn. */
float nk_ui_clay_layout_spacing(float letter_spacing) {
    return nk_ui_clay_spacing(nk_ui_clay_pack_font(0, letter_spacing));
}

/* The device pixel size a run of `logical_px` type is measured and drawn at:
   density for the layout, text_scale on top for the type. nk_ui_text_clamp
   measures with the same rounding. */
int nk_ui_clay_device_px(int logical_px, float density, float text_scale) {
    return (int)floorf((float)logical_px * density * text_scale + 0.5f);
}

/* Letter spacing in whole device pixels, after every character. */
float nk_ui_clay_device_spacing(float spacing, float density, float text_scale) {
    return floorf(spacing * text_scale * density + 0.5f);
}

/* The logical line box a run lays out in: its line height (one font size when
   it has none, or a smaller one), grown with the text size and rounded as Clay
   stores it. */
float nk_ui_clay_line_height(float line_height, int size_px, float text_scale) {
    float base = isfinite(line_height) && line_height >= (float)size_px ? line_height
                                                                         : (float)size_px;
    float scaled = isfinite(text_scale) && text_scale > 0.0f ? base * text_scale : base;
    scaled = floorf(scaled + 0.5f);
    return scaled > 65535.0f ? 65535.0f : scaled;
}

static size_t nk_ui_clay_codepoints(const char *text, size_t length) {
    size_t count = 0u;
    size_t i;
    for (i = 0; i < length; ++i) {
        if (((unsigned char)text[i] & 0xC0u) != 0x80u) {
            ++count;
        }
    }
    return count;
}

/* How far back in its line a word is measured from, in bytes. */
#define NK_UI_CLAY_MEASURE_CONTEXT 256

/* The device-pixel width Clay counts for one word slice of a run.

   A text backend measures in whole pixels, and Clay wraps a run by adding up its words, each
   measured alone, and one lone space for every gap. Every one of those measures drops a
   fraction of a pixel: ten words of 14 px Geist added up to 326 px where the line as drawn is
   334 px wide, so Clay kept the line in a 329 px box and its end ran into the padding beside
   it (review of #2644). nk_ui_text_clamp and the renderer measure a line whole and never
   agreed with that sum.

   So a word that follows a space is measured as the growth of its line: the line up to the
   word's end, less the line up to the end of the word before it, less the lone space Clay
   adds for each space of that gap. (Clay never measures the empty slices between several
   spaces, so the word after them carries the fraction of each: #5354, the columns of the
   Controls page's live input.) The words of a line then add up to the line's own measure:
   exactly for a line that starts its paragraph, and within a pixel for a line that starts
   later, whose first word also carries the fraction of each space before it. A line break
   starts a new line, and in a long line the measuring starts at a word on a grid of half
   NK_UI_CLAY_MEASURE_CONTEXT bytes from the start of the run, so that no word is measured
   with more than that much text before it and neighbouring words share their start. The grid
   is the run's, not the line's, so finding where to start reads at most
   NK_UI_CLAY_MEASURE_CONTEXT bytes back, never back to the start of a long paragraph for
   every word (audit 2026-11-17, F-a2c8c85a). `alone` is the slice's own measure, which the
   caller has made already. With a backend whose measure is a sum of its characters
   (nk_ui_text_fixed) the result is the word's own measure, as before. */
static float nk_ui_clay_word_width(const NkUiClay *clay, int font, int device_px,
                                   Clay_StringSlice text, float alone) {
    const char *word = text.chars;
    const size_t length = (size_t)text.length;
    const size_t step = NK_UI_CLAY_MEASURE_CONTEXT / 2u;
    const char *from = word;
    size_t back = 0u;
    const char *gap = word;
    float before = 0.0f;
    float through;
    float space;
    float grown;
    if (text.baseChars == NULL || word <= text.baseChars || word[-1] != ' ' || length == 0u) {
        return alone;
    }
    /* The line's start when it is no more than the context back; past that, a grid point. */
    while (from > text.baseChars && from[-1] != '\n' && back <= NK_UI_CLAY_MEASURE_CONTEXT) {
        --from;
        ++back;
    }
    if (back > NK_UI_CLAY_MEASURE_CONTEXT) {
        /* Less than the context back, so no line break lies between it and the word. */
        from = text.baseChars + (((size_t)(word - text.baseChars) - step) / step) * step;
        while (from < word && from[-1] != ' ') ++from;
        if (from >= word) return alone;
    }
    /* word[-1] is the last space of this gap: the line before the word ends in front of them. */
    while (gap > from && gap[-1] == ' ') --gap;
    if (gap > from) {
        before = clay->text.measure(clay->text.user, font, device_px, from,
                                    (size_t)(gap - from)).width;
    }
    through = clay->text.measure(clay->text.user, font, device_px, from,
                                 (size_t)(word - from) + length).width;
    space = clay->text.measure(clay->text.user, font, device_px, " ", 1u).width;
    grown = through - before - space * (float)(word - gap);
    return isfinite(grown) && grown > 0.0f ? grown : alone;
}

/* The same for `word` in a text that starts at `text`, for the code that breaks its lines. */
float nk_ui_clay_word_px(void *opaque_clay, int font, int device_px, const char *text,
                         const char *word, size_t length, float alone) {
    const Clay_StringSlice slice = {.length = (int32_t)length, .chars = word, .baseChars = text};
    return nk_ui_clay_word_width((const NkUiClay *)opaque_clay, font, device_px, slice, alone);
}

static Clay_Dimensions nk_ui_clay_measure(Clay_StringSlice text,
                                         Clay_TextElementConfig *config,
                                         void *user_data) {
    NkUiClay *clay = (NkUiClay *)user_data;
    Clay_Dimensions result = {0.0f, 0.0f};
    int logical_px = config != NULL ? (int)config->fontSize : 16;
    int device_px;
    if (clay == NULL || clay->text.measure == NULL || text.chars == NULL ||
        text.length < 0 || logical_px <= 0 || clay->density <= 0.0f) {
        return result;
    }
    /* The type is measured at its text size; the result is in layout units. */
    device_px = nk_ui_clay_device_px(logical_px, clay->density, clay->text_scale);
    if (device_px < 1) {
        device_px = 1;
    }
    {
        uint16_t packed;
        int font;
        if (config == NULL || !nk_ui_clay_text_style_font(clay, config->fontId, &packed)) {
            return result;
        }
        font = nk_ui_clay_font(packed);
        float spacing = nk_ui_clay_spacing(packed);
        NkUiTextSize measured = clay->text.measure(clay->text.user, font, device_px,
                                                   text.chars, (size_t)text.length);
        if (isfinite(measured.width) && measured.width > 0.0f) {
            /* Clay measures a run in word slices: each is counted as it adds to its line. */
            result.width = nk_ui_clay_word_width(clay, font, device_px, text,
                                                 measured.width) / clay->density;
            /* As CSS letter-spacing: the gap follows every character,
               the last one too, snapped to whole device pixels as the
               renderer snaps it. The per-character rule keeps the slices'
               sum equal to the whole. */
            if (spacing > 0.0f) {
                size_t codepoints = nk_ui_clay_codepoints(text.chars, (size_t)text.length);
                float device_spacing = nk_ui_clay_device_spacing(spacing, clay->density,
                                                                 clay->text_scale);
                result.width += device_spacing * (float)codepoints / clay->density;
            }
        }
        if (isfinite(measured.height) && measured.height > 0.0f) {
            result.height = measured.height / clay->density;
        }
        /* A run's box is its line height, so a one-line label centres on the
           same box the renderer centres the face's line in. */
        if (config != NULL && (float)config->lineHeight > result.height) {
            result.height = (float)config->lineHeight;
        }
    }
    return result;
}

bool nk_ui_clay_text_styled(void *opaque_clay, NkUiId id, const char *text, size_t length,
                            const NkUiTextStyle *style);

/* Names a Clay error type and returns whether it is fatal. After a duplicate
   id Clay keeps the first element under that id, a floating element whose
   parent is missing is laid out from the root, and a percentage over 100% is
   laid out as given: the frame is whole. Every other type leaves elements,
   words or memory out of the layout, and a type this table does not know is
   treated the same way. */
bool nk_ui_clay_error_kind(int type, const char **kind) {
    switch (type) {
    case CLAY_ERROR_TYPE_TEXT_MEASUREMENT_FUNCTION_NOT_PROVIDED:
        *kind = "TEXT_MEASUREMENT_FUNCTION_NOT_PROVIDED";
        return true;
    case CLAY_ERROR_TYPE_ARENA_CAPACITY_EXCEEDED:
        *kind = "ARENA_CAPACITY_EXCEEDED";
        return true;
    case CLAY_ERROR_TYPE_ELEMENTS_CAPACITY_EXCEEDED:
        *kind = "ELEMENTS_CAPACITY_EXCEEDED";
        return true;
    case CLAY_ERROR_TYPE_TEXT_MEASUREMENT_CAPACITY_EXCEEDED:
        *kind = "TEXT_MEASUREMENT_CAPACITY_EXCEEDED";
        return true;
    case CLAY_ERROR_TYPE_DUPLICATE_ID:
        *kind = "DUPLICATE_ID";
        return false;
    case CLAY_ERROR_TYPE_FLOATING_CONTAINER_PARENT_NOT_FOUND:
        *kind = "FLOATING_CONTAINER_PARENT_NOT_FOUND";
        return false;
    case CLAY_ERROR_TYPE_PERCENTAGE_OVER_1:
        *kind = "PERCENTAGE_OVER_1";
        return false;
    case CLAY_ERROR_TYPE_INTERNAL_ERROR:
        *kind = "INTERNAL_ERROR";
        return true;
    case CLAY_ERROR_TYPE_UNBALANCED_OPEN_CLOSE:
        *kind = "UNBALANCED_OPEN_CLOSE";
        return true;
    case CLAY_ERROR_TYPE_HASH_MAP_CAPACITY_EXCEEDED:
        *kind = "HASH_MAP_CAPACITY_EXCEEDED";
        return true;
    default:
        *kind = "UNKNOWN";
        return true;
    }
}

/* The error bit of a render command nk_ui does not draw, beside Clay's own
   error types. */
#define NK_UI_CLAY_UNDRAWN_BIT (1u << 31)
/* A draw command the draw buffer refused (no memory, too many nested clips). */
#define NK_UI_CLAY_DRAW_BIT (1u << 30)
/* A frame with more text styles than the text-style table holds. */
#define NK_UI_CLAY_TEXT_STYLE_BIT (1u << 29)

/* Records an error for this frame and reports it once a frame, and not again
   while it repeats frame after frame. */
static void nk_ui_clay_report(NkUiClay *clay, uint32_t bit, NkUiLayoutError report) {
    bool ongoing = ((clay->frame_errors | clay->previous_errors) & bit) != 0u;
    if (report.fatal) {
        clay->failed = true;
    }
    clay->frame_errors |= bit;
    if (!ongoing && clay->report_error != NULL) {
        clay->report_error(clay->report_user, &report);
    }
}

/* An error nk_ui raises itself (a frame storage or capacity limit), reported
   as Clay's own are: once when it starts, not again while it repeats. bit
   names the error: nk_ui's own use 20 to 28, above Clay's types (29 is the
   text-style table's, 30 and 31 the draw's). */
void nk_ui_clay_report_own(void *opaque_clay, unsigned bit, const char *kind,
                           const char *text, bool fatal) {
    NkUiClay *clay = (NkUiClay *)opaque_clay;
    NkUiLayoutError report;
    if (clay == NULL || kind == NULL || text == NULL || bit < 20u || bit > 28u) {
        return;
    }
    report.kind = kind;
    report.text = text;
    report.text_length = strlen(text);
    report.fatal = fatal;
    nk_ui_clay_report(clay, 1u << bit, report);
}

static void nk_ui_clay_error(Clay_ErrorData error) {
    NkUiClay *clay = (NkUiClay *)error.userData;
    NkUiLayoutError report;
    unsigned type = (unsigned)error.errorType;
    if (clay == NULL) {
        return;
    }
    report.fatal = nk_ui_clay_error_kind((int)type, &report.kind);
    report.text = error.errorText.chars;
    report.text_length = error.errorText.length > 0 ? (size_t)error.errorText.length : 0u;
    nk_ui_clay_report(clay, type < 31u ? 1u << type : 0u, report);
}

static uint16_t nk_ui_clay_u16(float value) {
    float rounded;
    if (!isfinite(value) || value <= 0.0f) {
        return 0u;
    }
    rounded = floorf(value + 0.5f);
    if (rounded > 65535.0f) {
        rounded = 65535.0f;
    }
    return (uint16_t)rounded;
}

static Clay_SizingAxis nk_ui_clay_sizing(NkUiSizing sizing) {
    float min = isfinite(sizing.min) && sizing.min > 0.0f ? sizing.min : 0.0f;
    float max = isfinite(sizing.max) && sizing.max > min ? sizing.max : FLT_MAX;
    switch (sizing.kind) {
    case NK_UI_SIZE_FIXED:
        return CLAY_SIZING_FIXED(sizing.value > 0.0f ? sizing.value : 0.0f);
    case NK_UI_SIZE_PERCENT: {
        /* A percent axis shares its storage with the minimum and keeps no maximum of its own, yet
           Clay reads that maximum when it carries wrapped heights up the tree (Clay's height
           clamp after text wrapping). CLAY_SIZING_PERCENT leaves those four bytes unspecified:
           a build that left something there let the box's own text make its row taller, and one
           that left zeros did not, so the same layout came out a few pixels apart between
           compilers and optimisation levels (Settings > Enhanced's detail panel at 960 x 540 and
           150 % text). Zero is the maximum that keeps the box out of its row's height: the row
           is as tall as its other children. */
        Clay_SizingAxis axis;
        float percent = isfinite(sizing.value) && sizing.value > 0.0f ? sizing.value : 0.0f;
        memset(&axis, 0, sizeof(axis));
        axis.size.percent = percent > 1.0f ? 1.0f : percent;
        axis.type = CLAY__SIZING_TYPE_PERCENT;
        return axis;
    }
    case NK_UI_SIZE_GROW:
        return CLAY_SIZING_GROW(min, max);
    case NK_UI_SIZE_FIT:
    default:
        return CLAY_SIZING_FIT(min, max);
    }
}

void *nk_ui_clay_create(size_t arena_bytes, float width, float height,
                        const NkUiTextBackend *text,
                        void (*report_error)(void *user, const NkUiLayoutError *error),
                        void *report_user) {
    NkUiClay *clay;
    size_t minimum;
    Clay_Arena arena;
    Clay_ErrorHandler errors;
    Clay_Context *previous;
    minimum = (size_t)Clay_MinMemorySize();
    if (minimum == 0u) {
        return NULL;
    }
    if (arena_bytes == 0u) {
        arena_bytes = minimum;
    }
    if (arena_bytes < minimum) {
        return NULL;
    }
    clay = (NkUiClay *)calloc(1, sizeof(*clay));
    if (clay == NULL) {
        return NULL;
    }
    clay->memory = (char *)malloc(arena_bytes);
    if (clay->memory == NULL) {
        free(clay);
        return NULL;
    }
    clay->memory_size = arena_bytes;
    if (text != NULL) {
        clay->text = *text;
    }
    clay->density = 1.0f;
    clay->text_scale = 1.0f;
    clay->report_error = report_error;
    clay->report_user = report_user;
    previous = Clay_GetCurrentContext();
    arena = Clay_CreateArenaWithCapacityAndMemory(arena_bytes, clay->memory);
    errors.errorHandlerFunction = nk_ui_clay_error;
    errors.userData = clay;
    clay->dimensions = (Clay_Dimensions){width > 0.0f ? width : 1.0f,
                                         height > 0.0f ? height : 1.0f};
    clay->context = Clay_Initialize(arena, clay->dimensions, errors);
    if (clay->context == NULL) {
        Clay_SetCurrentContext(previous);
        free(clay->memory);
        free(clay);
        return NULL;
    }
    Clay_SetCurrentContext(clay->context);
    Clay_SetMeasureTextFunction(nk_ui_clay_measure, clay);
    Clay_SetCurrentContext(previous);
    return clay;
}

void nk_ui_clay_destroy(void *opaque_clay) {
    NkUiClay *clay = (NkUiClay *)opaque_clay;
    Clay_Context *current;
    if (clay == NULL) {
        return;
    }
    current = Clay_GetCurrentContext();
    if (current == clay->context) {
        Clay_SetCurrentContext(NULL);
    }
    free(clay->memory);
    free(clay);
}

bool nk_ui_clay_set_dimensions(void *opaque_clay, float width, float height, float density,
                               float text_scale) {
    NkUiClay *clay = (NkUiClay *)opaque_clay;
    Clay_Context *previous;
    if (clay == NULL || clay->context == NULL || !isfinite(width) || !isfinite(height) ||
        !isfinite(density) || density <= 0.0f || !isfinite(text_scale) || text_scale <= 0.0f) {
        return false;
    }
    previous = Clay_GetCurrentContext();
    Clay_SetCurrentContext(clay->context);
    /* Clay keys its measurements by text, font and size, not by either scale. */
    if (clay->density != density || clay->text_scale != text_scale) {
        clay->density = density;
        clay->text_scale = text_scale;
        nk_ui_clay_reset_text_styles(clay);
    }
    clay->dimensions = (Clay_Dimensions){width, height};
    Clay_SetCurrentContext(previous);
    return true;
}

bool nk_ui_clay_begin(void *opaque_clay) {
    NkUiClay *clay = (NkUiClay *)opaque_clay;
    if (clay == NULL || clay->context == NULL || clay->frame_open) {
        return false;
    }
    clay->previous_context = Clay_GetCurrentContext();
    Clay_SetCurrentContext(clay->context);
    if (clay->text_style_count >= NK_UI_CLAY_TEXT_STYLE_MAX / 2u) {
        nk_ui_clay_reset_text_styles(clay);
    }
    clay->failed = false;
    clay->previous_errors = clay->frame_errors;
    clay->frame_errors = 0u;
    clay->frame_open = true;
    /* Every frame, as Clay's lifecycle asks: Clay compares the size with the
       last frame's, and only on the frame it changes does it skip moving
       transitions (a resize moves everything at once). Given only when the
       window resized, the flag stayed set and no element ever eased. */
    Clay_SetLayoutDimensions(clay->dimensions);
    Clay_BeginLayout();
    return true;
}

static bool nk_ui_clay_open(NkUiClay *clay, NkUiId id, const NkUiLayout *layout,
                            const NkUiStyle *style, void *custom_data,
                            const NkUiFloating *floating) {
    Clay_ElementDeclaration declaration;
    if (clay == NULL || !clay->frame_open || layout == NULL) {
        return false;
    }
    Clay_SetCurrentContext(clay->context);
    memset(&declaration, 0, sizeof(declaration));
    /* The draw list names elements by their nk_ui id, not Clay's hash. */
    declaration.userData = (void *)(uintptr_t)id;
    declaration.layout.sizing.width = nk_ui_clay_sizing(layout->width);
    declaration.layout.sizing.height = nk_ui_clay_sizing(layout->height);
    declaration.layout.layoutDirection = layout->direction == NK_UI_LAYOUT_ROW ?
                                         CLAY_LEFT_TO_RIGHT : CLAY_TOP_TO_BOTTOM;
    declaration.layout.childGap = nk_ui_clay_u16(layout->gap);
    declaration.layout.padding.left = nk_ui_clay_u16(layout->padding_left);
    declaration.layout.padding.top = nk_ui_clay_u16(layout->padding_top);
    declaration.layout.padding.right = nk_ui_clay_u16(layout->padding_right);
    declaration.layout.padding.bottom = nk_ui_clay_u16(layout->padding_bottom);
    declaration.layout.childAlignment.x =
        layout->align_x == NK_UI_ALIGN_CENTER ? CLAY_ALIGN_X_CENTER :
        layout->align_x == NK_UI_ALIGN_END ? CLAY_ALIGN_X_RIGHT : CLAY_ALIGN_X_LEFT;
    declaration.layout.childAlignment.y =
        layout->align_y == NK_UI_ALIGN_CENTER ? CLAY_ALIGN_Y_CENTER :
        layout->align_y == NK_UI_ALIGN_END ? CLAY_ALIGN_Y_BOTTOM : CLAY_ALIGN_Y_TOP;
    if (layout->scroll) {
        declaration.clip.vertical = true;
    }
    if (custom_data != NULL) {
        declaration.custom.customData = custom_data;
    }
    if (floating != NULL) {
        declaration.floating.attachTo = CLAY_ATTACH_TO_PARENT;
        declaration.floating.expand = (Clay_Dimensions){floating->expand, floating->expand};
        declaration.floating.zIndex = floating->z;
        if (floating->centered) {
            declaration.floating.attachPoints.element = CLAY_ATTACH_POINT_CENTER_CENTER;
            declaration.floating.attachPoints.parent = CLAY_ATTACH_POINT_CENTER_CENTER;
        }
        declaration.floating.pointerCaptureMode = floating->passthrough
            ? CLAY_POINTER_CAPTURE_MODE_PASSTHROUGH : CLAY_POINTER_CAPTURE_MODE_CAPTURE;
        declaration.floating.clipTo = floating->clip_to_parent ? CLAY_CLIP_TO_ATTACHED_PARENT
                                                              : CLAY_CLIP_TO_NONE;
        if (floating->draw_id != 0u) {
            declaration.userData = (void *)(uintptr_t)floating->draw_id;
        }
    }
    if (style != NULL) {
        declaration.backgroundColor = (Clay_Color){
            (float)((style->fill_rgba >> 24) & 0xFFu),
            (float)((style->fill_rgba >> 16) & 0xFFu),
            (float)((style->fill_rgba >> 8) & 0xFFu),
            (float)(style->fill_rgba & 0xFFu)
        };
        {
            float radius = isfinite(style->corner_radius) && style->corner_radius > 0.0f ?
                           style->corner_radius : 0.0f;
            uint32_t square = style->square_corners;
            declaration.cornerRadius.topLeft = (square & NK_UI_CORNER_SQUARE_TL) ? 0.0f : radius;
            declaration.cornerRadius.topRight = (square & NK_UI_CORNER_SQUARE_TR) ? 0.0f : radius;
            declaration.cornerRadius.bottomRight = (square & NK_UI_CORNER_SQUARE_BR) ? 0.0f : radius;
            declaration.cornerRadius.bottomLeft = (square & NK_UI_CORNER_SQUARE_BL) ? 0.0f : radius;
        }
        declaration.border.color = (Clay_Color){
            (float)((style->border_rgba >> 24) & 0xFFu),
            (float)((style->border_rgba >> 16) & 0xFFu),
            (float)((style->border_rgba >> 8) & 0xFFu),
            (float)(style->border_rgba & 0xFFu)
        };
        declaration.border.width.left = nk_ui_clay_u16(style->border_width);
        declaration.border.width.right = nk_ui_clay_u16(style->border_width);
        declaration.border.width.top = nk_ui_clay_u16(style->border_width);
        declaration.border.width.bottom = nk_ui_clay_u16(style->border_width);
        /* A change of target eases there; an element's first frame and its
           last are cuts (no enter or exit state). */
        if (style->transition != 0u && isfinite(style->transition_s) &&
            style->transition_s > 0.0f) {
            uint32_t properties = 0u;
            if (style->transition & NK_UI_TRANSITION_COLOR) {
                properties |= CLAY_TRANSITION_PROPERTY_BACKGROUND_COLOR |
                              CLAY_TRANSITION_PROPERTY_BORDER_COLOR;
            }
            if (style->transition & NK_UI_TRANSITION_BOX) {
                properties |= CLAY_TRANSITION_PROPERTY_BOUNDING_BOX;
            }
            declaration.transition.handler = nk_ui_clay_ease;
            declaration.transition.duration = style->transition_s;
            declaration.transition.properties = (Clay_TransitionProperty)properties;
            declaration.transition.interactionHandling =
                CLAY_TRANSITION_ALLOW_INTERACTIONS_WHILE_TRANSITIONING_POSITION;
        }
    }
    /* nk_ui opens and closes a container in separate calls, which the CLAY()
       macro's scope cannot span, so the glue makes the calls the macro makes. */
    Clay__OpenElementWithId(nk_ui_clay_container_id(id));
    if (!layout->scroll) {
        Clay__ConfigureOpenElement(declaration);
        return true;
    }
    {
        /* Clay keeps the offset; the children follow it, or the start a
           screen asked for before Clay laid the container out. */
        size_t i;
        float start = -1.0f;
        for (i = 0; i < clay->start_count; ++i) {
            if (clay->starts[i].id == id) {
                start = clay->starts[i].offset;
                clay->starts[i] = clay->starts[--clay->start_count];
                break;
            }
        }
        declaration.clip.childOffset = start >= 0.0f ? (Clay_Vector2){0.0f, -start}
                                                     : Clay_GetScrollOffset();
        Clay__ConfigureOpenElement(declaration);
        if (start >= 0.0f) {
            Clay_ScrollContainerData data = Clay_GetScrollContainerData(nk_ui_clay_container_id(id));
            if (data.found) {
                data.scrollPosition->y = -start;
            }
        }
    }
    return true;
}

bool nk_ui_clay_open_element(void *opaque_clay, NkUiId id, const NkUiLayout *layout,
                             const NkUiStyle *style, void *custom_data) {
    return nk_ui_clay_open((NkUiClay *)opaque_clay, id, layout, style, custom_data, NULL);
}

bool nk_ui_clay_open_container(void *opaque_clay, NkUiId id,
                               const NkUiLayout *layout, const NkUiStyle *style) {
    return nk_ui_clay_open((NkUiClay *)opaque_clay, id, layout, style, NULL, NULL);
}

bool nk_ui_clay_open_floating(void *opaque_clay, NkUiId id, const NkUiLayout *layout,
                              const NkUiStyle *style, const NkUiFloating *floating) {
    return floating != NULL &&
           nk_ui_clay_open((NkUiClay *)opaque_clay, id, layout, style, NULL, floating);
}

void nk_ui_clay_close_container(void *opaque_clay) {
    NkUiClay *clay = (NkUiClay *)opaque_clay;
    if (clay != NULL && clay->frame_open) {
        Clay_SetCurrentContext(clay->context);
        Clay__CloseElement();
    }
}

bool nk_ui_clay_text(void *opaque_clay, NkUiId id, const char *text, size_t length,
                     int font, int size_px, uint32_t rgba) {
    NkUiTextStyle style;
    memset(&style, 0, sizeof(style));
    style.font = font;
    style.size_px = size_px;
    style.rgba = rgba;
    style.wrap = true;
    return nk_ui_clay_text_styled(opaque_clay, id, text, length, &style);
}

bool nk_ui_clay_text_styled(void *opaque_clay, NkUiId id, const char *text, size_t length,
                            const NkUiTextStyle *style) {
    int font = style != NULL ? style->font : 0;
    int size_px = style != NULL ? style->size_px : 0;
    uint32_t rgba = style != NULL ? style->rgba : 0u;
    NkUiClay *clay = (NkUiClay *)opaque_clay;
    Clay_ElementDeclaration declaration;
    Clay_TextElementConfig text_config;
    Clay_String contents;
    uint16_t font_size;
    uint16_t line_height;
    uint16_t style_index;
    if (clay == NULL || !clay->frame_open || text == NULL || size_px <= 0 ||
        length > (size_t)INT32_MAX) {
        return false;
    }
    font_size = (uint16_t)(size_px > 65535 ? 65535 : size_px);
    /* fontSize stays the style's own size (the measure and the draw scale it);
       the line box Clay stacks wrapped lines in grows with the text. */
    line_height = (uint16_t)nk_ui_clay_line_height(style->line_height, font_size,
                                                   clay->text_scale);
    if (!nk_ui_clay_text_style_index(clay, nk_ui_clay_pack_font(font, style->letter_spacing),
                                     line_height, &style_index)) {
        static const char full[] = "A frame used more text styles (font, letter spacing and "
                                   "line height) than the layout's text-style table holds.";
        NkUiLayoutError report = {"TEXT_STYLES_EXCEEDED", full, sizeof(full) - 1u, true};
        nk_ui_clay_report(clay, NK_UI_CLAY_TEXT_STYLE_BIT, report);
        return false;
    }
    Clay_SetCurrentContext(clay->context);
    memset(&declaration, 0, sizeof(declaration));
    /* A wrapping run takes the row's width so its lines break there; a
       one-line run fits its text. */
    declaration.layout.sizing.width = nk_ui_clay_sizing((NkUiSizing){
        style->wrap ? NK_UI_SIZE_GROW : NK_UI_SIZE_FIT, 0.0f, 0.0f, 0.0f});
    declaration.layout.sizing.height = nk_ui_clay_sizing((NkUiSizing){NK_UI_SIZE_FIT, 0.0f, 0.0f, 0.0f});
    declaration.layout.layoutDirection = CLAY_TOP_TO_BOTTOM;
    memset(&text_config, 0, sizeof(text_config));
    text_config.textColor = (Clay_Color){
        (float)((rgba >> 24) & 0xFFu),
        (float)((rgba >> 16) & 0xFFu),
        (float)((rgba >> 8) & 0xFFu),
        (float)(rgba & 0xFFu)
    };
    text_config.fontId = style_index;
    text_config.fontSize = font_size;
    text_config.lineHeight = line_height;
    text_config.wrapMode = style->wrap ? CLAY_TEXT_WRAP_WORDS : CLAY_TEXT_WRAP_NONE;
    text_config.userData = (void *)(uintptr_t)id;
    declaration.layout.childAlignment.x = style->center ? CLAY_ALIGN_X_CENTER : CLAY_ALIGN_X_LEFT;
    text_config.textAlignment = style->center ? CLAY_TEXT_ALIGN_CENTER : CLAY_TEXT_ALIGN_LEFT;
    contents.isStaticallyAllocated = false;
    contents.length = (int32_t)length;
    contents.chars = text;
    Clay__OpenElementWithId(Clay_GetElementIdWithIndex(CLAY_STRING("nk_ui.text"), id));
    Clay__ConfigureOpenElement(declaration);
    Clay__OpenTextElement(contents, text_config);
    Clay__CloseElement();
    return true;
}

/* The scroll data Clay keeps for element id in the current context, or NULL. */
static Clay__ScrollContainerDataInternal *nk_ui_clay_scroll_data(uint32_t id) {
    Clay__ScrollContainerDataInternalArray *all =
        &Clay_GetCurrentContext()->scrollContainerDatas;
    int32_t i;
    for (i = 0; id != 0u && i < all->length; ++i) {
        if (all->internalArray[i].elementId == id && all->internalArray[i].layoutElement != NULL) {
            return &all->internalArray[i];
        }
    }
    return NULL;
}

/* A flick on the old page must not move the new one when Clay reuses a container.
   Leave the new page's requested starting offsets alone. */
void nk_ui_clay_open_page(void *opaque_clay) {
    NkUiClay *clay = (NkUiClay *)opaque_clay;
    if (clay == NULL || clay->context == NULL) return;
    Clay__ScrollContainerDataInternalArray *all = &clay->context->scrollContainerDatas;
    for (int32_t i = 0; i < all->length; ++i) {
        Clay__ScrollContainerDataInternal *data = &all->internalArray[i];
        data->scrollPosition.y = 0.0f;
        data->scrollMomentum.y = 0.0f;
        data->pointerScrollActive = false;
    }
}

/* Where in `over`, Clay's list of what is under the pointer, the innermost
   vertical scroll container stands that has more content than room, or -1. The
   list has each element after its ancestors. */
static int32_t nk_ui_clay_scroll_target(Clay_ElementIdArray over) {
    int32_t i;
    for (i = over.length - 1; i >= 0; --i) {
        Clay_ScrollContainerData data = Clay_GetScrollContainerData(over.internalArray[i]);
        if (data.found && data.config.vertical &&
            data.contentDimensions.height > data.scrollContainerDimensions.height) break;
    }
    return i;
}

/* The scroll container the wheel and a drag move in the current context (nk_ui_clay_scroll_target,
   which nk_ui_clay_update_scroll gives Clay), or NULL. */
static Clay__ScrollContainerDataInternal *nk_ui_clay_drag_target(void) {
    const Clay_ElementIdArray over = Clay_GetPointerOverIds();
    const int32_t at = nk_ui_clay_scroll_target(over);
    return at >= 0 ? nk_ui_clay_scroll_data(over.internalArray[at].id) : NULL;
}

/* y as Clay clamps a scroll position: inside the last layout's content. */
static float nk_ui_clay_scroll_clamp(const Clay__ScrollContainerDataInternal *data, float y) {
    const float room = data->contentSize.height - data->layoutElement->dimensions.height;
    return fminf(0.0f, fmaxf(y, room > 0.0f ? -room : 0.0f));
}

/* Clay puts a dragged container where the drag began plus the pointer's travel. When something
   else has moved it since it last followed the pointer (nk_ui_clay_scroll_to), or content that
   grew leaves room for travel past the old end, the drag goes on from where the container is:
   else the next update would take that move back, or scroll on with the pointer at rest. */
static void nk_ui_clay_keep_drag(const NkUiClay *clay) {
    Clay__ScrollContainerDataInternal *data = nk_ui_clay_scroll_data(clay->drag_id);
    if (data != NULL && data->openThisFrame && data->pointerScrollActive) {
        const float at = data->scrollOrigin.y + clay->drag_y - data->pointerOrigin.y;
        if (fabsf(nk_ui_clay_scroll_clamp(data, at) - data->scrollPosition.y) > 0.01f) {
            data->scrollOrigin.y = data->scrollPosition.y;
            data->pointerOrigin.y = clay->drag_y;
            data->momentumTime = 0.0f;
        }
    }
}

/* The pointer, already at the press (nk_ui_clay_set_pointer), went down: starts measuring its
   drag, and stops every container under it that a fling still moves. Returns whether one was
   moving: that press only stops it. One whose momentum has run into its end is at rest. */
bool nk_ui_clay_press(void *opaque_clay) {
    NkUiClay *clay = (NkUiClay *)opaque_clay;
    Clay_Context *restore;
    Clay_ElementIdArray over;
    Clay__ScrollContainerDataInternal *data;
    bool stopped = false;
    int32_t i;
    if (clay == NULL || clay->context == NULL || clay->frame_open) {
        return false;
    }
    restore = Clay_GetCurrentContext();
    Clay_SetCurrentContext(clay->context);
    over = Clay_GetPointerOverIds();
    for (i = 0; i < over.length; ++i) {
        data = nk_ui_clay_scroll_data(over.internalArray[i].id);
        if (data != NULL && data->scrollMomentum.y != 0.0f) {
            const float next = data->scrollPosition.y + data->scrollMomentum.y;
            if (nk_ui_clay_scroll_clamp(data, next) != data->scrollPosition.y) stopped = true;
            data->scrollMomentum.y = 0.0f;
        }
    }
    data = nk_ui_clay_drag_target();
    clay->drag_id = data != NULL ? data->elementId : 0u;
    clay->drag_y = clay->context->pointerInfo.position.y;
    clay->drag_moved = 0.0f;
    clay->dragged = false;
    if (data != NULL) {
        /* The drag starts here, not where the pointer is at the next update, nor where one let
           go since the last update started. */
        data->pointerScrollActive = true;
        data->scrollOrigin = data->scrollPosition;
        data->pointerOrigin = clay->context->pointerInfo.position;
        data->momentumTime = 0.0f;
    }
    Clay_SetCurrentContext(restore);
    return stopped;
}

/* Whether the held pointer has scrolled something since its press, by more than
   NK_UI_CLAY_DRAG_SLOP. Counts what the next update would scroll for where the pointer is now,
   so a quick flick between two frames is a drag as it is over several. */
bool nk_ui_clay_dragged(void *opaque_clay) {
    NkUiClay *clay = (NkUiClay *)opaque_clay;
    Clay_Context *restore;
    Clay__ScrollContainerDataInternal *data;
    if (clay == NULL || clay->context == NULL || clay->frame_open || clay->dragged) {
        return clay != NULL && clay->dragged;
    }
    restore = Clay_GetCurrentContext();
    Clay_SetCurrentContext(clay->context);
    nk_ui_clay_keep_drag(clay);
    data = nk_ui_clay_drag_target();
    if (data != NULL && data->elementId == clay->drag_id && data->pointerScrollActive) {
        const float to = data->scrollOrigin.y + clay->context->pointerInfo.position.y -
                         data->pointerOrigin.y;
        const float moves = nk_ui_clay_scroll_clamp(data, to) -
                            nk_ui_clay_scroll_clamp(data, data->scrollPosition.y);
        clay->dragged = fabsf(clay->drag_moved + moves) > NK_UI_CLAY_DRAG_SLOP;
    }
    Clay_SetCurrentContext(restore);
    return clay->dragged;
}

/* Tells Clay where the pointer is, between frames, as its lifecycle asks:
   Clay finds the elements under it in the last layout, inside their clip
   containers. down is whether the primary button is held now. */
void nk_ui_clay_set_pointer(void *opaque_clay, float x, float y, bool down) {
    NkUiClay *clay = (NkUiClay *)opaque_clay;
    Clay_Context *restore;
    if (clay == NULL || clay->context == NULL || clay->frame_open ||
        !isfinite(x) || !isfinite(y)) {
        return;
    }
    restore = Clay_GetCurrentContext();
    Clay_SetCurrentContext(clay->context);
    Clay_SetPointerState((Clay_Vector2){x, y}, down);
    Clay_SetCurrentContext(restore);
}

/* Moves scroll container id to show its content from offset down: Clay's own
   offset when Clay knows the container and its content, clamped to that, or the
   start it opens at. A container's first layout can leave its content unknown, and
   clamping to that would put it back at its top. */
void nk_ui_clay_scroll_to(void *opaque_clay, NkUiId id, float offset) {
    NkUiClay *clay = (NkUiClay *)opaque_clay;
    Clay_Context *restore;
    Clay_ScrollContainerData data;
    size_t i;
    if (clay == NULL || clay->context == NULL || id == 0u || !isfinite(offset)) {
        return;
    }
    if (offset < 0.0f) {
        offset = 0.0f;
    }
    restore = Clay_GetCurrentContext();
    Clay_SetCurrentContext(clay->context);
    data = Clay_GetScrollContainerData(nk_ui_clay_container_id(id));
    Clay_SetCurrentContext(restore);
    if (data.found && data.contentDimensions.height > 0.0f) {
        float max = data.contentDimensions.height - data.scrollContainerDimensions.height;
        data.scrollPosition->y = -(offset < max ? offset : (max > 0.0f ? max : 0.0f));
        return;
    }
    i = 0;
    while (i < clay->start_count && clay->starts[i].id != id) {
        ++i;
    }
    if (i == clay->start_count) {
        if (clay->start_count == NK_UI_SCROLL_MAX) {
            return;
        }
        ++clay->start_count;
    }
    clay->starts[i].id = id;
    clay->starts[i].offset = offset;
}

bool nk_ui_clay_scroll_state(void *opaque_clay, NkUiId id, NkUiScrollState *out) {
    NkUiClay *clay = (NkUiClay *)opaque_clay;
    Clay_Context *restore;
    Clay_ScrollContainerData data;
    float max;
    if (clay == NULL || clay->context == NULL || id == 0u || out == NULL) {
        return false;
    }
    restore = Clay_GetCurrentContext();
    Clay_SetCurrentContext(clay->context);
    data = Clay_GetScrollContainerData(nk_ui_clay_container_id(id));
    Clay_SetCurrentContext(restore);
    if (!data.found) {
        return false;
    }
    max = data.contentDimensions.height - data.scrollContainerDimensions.height;
    out->offset = -data.scrollPosition->y;
    out->max_offset = max > 0.0f ? max : 0.0f;
    out->viewport = data.scrollContainerDimensions.height;
    return true;
}

bool nk_ui_clay_transitioning(void *opaque_clay) {
    const NkUiClay *clay = (const NkUiClay *)opaque_clay;
    return clay != NULL && clay->transitioning;
}

/* Whether the wheel at the pointer scrolls something: a vertical scroll
   container under it (a screen's, or one in Clay's layout inspector) has more
   content than room. */
bool nk_ui_clay_wheel_scrolls(void *opaque_clay) {
    NkUiClay *clay = (NkUiClay *)opaque_clay;
    Clay_Context *restore;
    bool scrolls;
    if (clay == NULL || clay->context == NULL) {
        return false;
    }
    restore = Clay_GetCurrentContext();
    Clay_SetCurrentContext(clay->context);
    scrolls = nk_ui_clay_scroll_target(Clay_GetPointerOverIds()) >= 0;
    Clay_SetCurrentContext(restore);
    return scrolls;
}

/* Clay's layout inspector (Clay_SetDebugModeEnabled): a panel down the
   window's right side that lists the layout and outlines the element under
   the pointer. */
void nk_ui_clay_set_debug(void *opaque_clay, bool enabled) {
    NkUiClay *clay = (NkUiClay *)opaque_clay;
    Clay_Context *restore;
    if (clay == NULL || clay->context == NULL || clay->frame_open) {
        return;
    }
    restore = Clay_GetCurrentContext();
    Clay_SetCurrentContext(clay->context);
    Clay_SetDebugModeEnabled(enabled);
    Clay_SetCurrentContext(restore);
}

/* Whether the inspector is on: the panel's own close button turns it off. */
bool nk_ui_clay_debug(void *opaque_clay) {
    NkUiClay *clay = (NkUiClay *)opaque_clay;
    Clay_Context *restore;
    bool enabled;
    if (clay == NULL || clay->context == NULL) {
        return false;
    }
    restore = Clay_GetCurrentContext();
    Clay_SetCurrentContext(clay->context);
    enabled = Clay_IsDebugModeEnabled();
    Clay_SetCurrentContext(restore);
    return enabled;
}

/* Runs Clay's scrolling for this frame, between frames as its lifecycle asks:
   the wheel (wheel_px, positive towards the top), a drag or touch with the
   pointer held, and the momentum a drag leaves. Returns how far, in logical px,
   the container in ids that moved most has moved. by_player, when not NULL, gets
   for each container in ids how far the wheel, a drag or its momentum moved it:
   Clay also pulls a container back inside content that has become shorter, and
   that pull is not counted there, nor is a held pointer's travel until it is a
   drag (nk_ui_clay_dragged).

   Of the scroll containers under the pointer Clay gives the wheel and the drag to
   the one it listed last, which can be an outer one with no room to move. So for
   this call its list holds only the innermost one that can scroll. */
float nk_ui_clay_update_scroll(void *opaque_clay, const NkUiId *ids, size_t count,
                               float wheel_px, float delta_s, float *by_player) {
    NkUiClay *clay = (NkUiClay *)opaque_clay;
    Clay_Context *restore;
    float before[NK_UI_SCROLL_MAX];
    float inside[NK_UI_SCROLL_MAX];
    bool follows[NK_UI_SCROLL_MAX];     /* the held pointer already drags it */
    float moved = 0.0f;
    bool held;
    Clay_ElementIdArray over;
    int32_t target;
    size_t i;
    if (by_player != NULL) {
        for (i = 0; ids != NULL && i < count && i < NK_UI_SCROLL_MAX; ++i) by_player[i] = 0.0f;
    }
    if (clay == NULL || clay->context == NULL || clay->frame_open || ids == NULL ||
        count > NK_UI_SCROLL_MAX || !isfinite(wheel_px) || !isfinite(delta_s)) {
        return 0.0f;
    }
    restore = Clay_GetCurrentContext();
    Clay_SetCurrentContext(clay->context);
    nk_ui_clay_keep_drag(clay);
    held = clay->context->pointerInfo.state == CLAY_POINTER_DATA_PRESSED ||
           clay->context->pointerInfo.state == CLAY_POINTER_DATA_PRESSED_THIS_FRAME;
    for (i = 0; i < count; ++i) {
        const Clay__ScrollContainerDataInternal *drag =
            nk_ui_clay_scroll_data(nk_ui_clay_container_id(ids[i]).id);
        Clay_ScrollContainerData data = Clay_GetScrollContainerData(nk_ui_clay_container_id(ids[i]));
        follows[i] = held && drag != NULL && drag->pointerScrollActive;
        before[i] = data.found ? data.scrollPosition->y : 0.0f;
        /* Where Clay's own clamp to the last layout's content puts it (as
           Clay_UpdateScrollContainers clamps): the start for the player's part. */
        inside[i] = before[i];
        if (data.found) {
            float room = data.contentDimensions.height - data.scrollContainerDimensions.height;
            float lowest = -(room > 0.0f ? room : 0.0f);
            if (inside[i] < lowest) inside[i] = lowest;
            if (inside[i] > 0.0f) inside[i] = 0.0f;
        }
    }
    over = clay->context->pointerOverIds;
    target = nk_ui_clay_scroll_target(over);
    if (target >= 0) {
        clay->context->pointerOverIds.internalArray = &over.internalArray[target];
        clay->context->pointerOverIds.length = 1;
    }
    Clay_UpdateScrollContainers(true, (Clay_Vector2){0.0f, wheel_px / NK_UI_CLAY_WHEEL_UNIT},
                                delta_s);
    clay->context->pointerOverIds = over;
    if (held) {
        for (i = 0; i < count; ++i) {
            const Clay__ScrollContainerDataInternal *drag =
                nk_ui_clay_scroll_data(nk_ui_clay_container_id(ids[i]).id);
            if (follows[i] && drag != NULL) clay->drag_moved += drag->scrollPosition.y - inside[i];
        }
        if (fabsf(clay->drag_moved) > NK_UI_CLAY_DRAG_SLOP) clay->dragged = true;
        if (target >= 0) {
            clay->drag_id = over.internalArray[target].id;
            clay->drag_y = clay->context->pointerInfo.position.y;
        }
    }
    for (i = 0; i < count; ++i) {
        Clay_ScrollContainerData data = Clay_GetScrollContainerData(nk_ui_clay_container_id(ids[i]));
        if (data.found && fabsf(data.scrollPosition->y - before[i]) > moved) {
            moved = fabsf(data.scrollPosition->y - before[i]);
        }
        if (data.found && by_player != NULL && (!follows[i] || clay->dragged)) {
            by_player[i] = fabsf(data.scrollPosition->y - inside[i]);
        }
    }
    Clay_SetCurrentContext(restore);
    return moved;
}

/* The innermost container under the pointer that accept takes, or 0. Clay
   lists each element under the pointer after its ancestors, so the list is
   walked from its end. */
NkUiId nk_ui_clay_pointer_target(void *opaque_clay, bool (*accept)(void *user, NkUiId id),
                                 void *user) {
    NkUiClay *clay = (NkUiClay *)opaque_clay;
    Clay_Context *restore;
    Clay_ElementIdArray over;
    uint32_t container;
    NkUiId target = 0u;
    int32_t i;
    if (clay == NULL || clay->context == NULL || accept == NULL) {
        return 0u;
    }
    restore = Clay_GetCurrentContext();
    Clay_SetCurrentContext(clay->context);
    over = Clay_GetPointerOverIds();
    container = Clay_GetElementId(CLAY_STRING("nk_ui.container")).baseId;
    for (i = over.length - 1; i >= 0 && target == 0u; --i) {
        Clay_ElementId element = over.internalArray[i];
        if (element.baseId == container && accept(user, (NkUiId)element.offset)) {
            target = (NkUiId)element.offset;
        }
    }
    Clay_SetCurrentContext(restore);
    return target;
}

bool nk_ui_clay_appeared(void *opaque_clay, NkUiId id) {
    NkUiClay *clay = (NkUiClay *)opaque_clay;
    const Clay_LayoutElementHashMapItem *item;
    if (clay == NULL || !clay->frame_open || id == 0u) {
        return false;
    }
    Clay_SetCurrentContext(clay->context);
    item = Clay__GetHashMapItem(nk_ui_clay_container_id(id).id);
    return item != &Clay_LayoutElementHashMapItem_DEFAULT && item->appearedThisFrame;
}

bool nk_ui_clay_element_rect(void *opaque_clay, NkUiId id, NkUiRect *out) {
    NkUiClay *clay = (NkUiClay *)opaque_clay;
    Clay_Context *restore;
    Clay_ElementData data;
    if (clay == NULL || clay->context == NULL || out == NULL || id == 0u) {
        return false;
    }
    restore = Clay_GetCurrentContext();
    Clay_SetCurrentContext(clay->context);
    data = Clay_GetElementData(nk_ui_clay_container_id(id));
    Clay_SetCurrentContext(restore);
    if (!data.found || !isfinite(data.boundingBox.x) ||
        !isfinite(data.boundingBox.y) || !isfinite(data.boundingBox.width) ||
        !isfinite(data.boundingBox.height) || data.boundingBox.width < 0.0f ||
        data.boundingBox.height < 0.0f) {
        return false;
    }
    out->x = data.boundingBox.x;
    out->y = data.boundingBox.y;
    out->w = data.boundingBox.width;
    out->h = data.boundingBox.height;
    return true;
}

/* An edge a whole number of device px from the control's is drawn exactly that many from where
   the control's own edge is drawn. Rounded on its own, an edge halfway between two px can land
   on the other one: the two sums differ by a hair in floats. */
static float nk_ui_clay_ring_edge(float edge, float control, float density) {
    const float away = (edge - control) * density;
    const float whole = floorf(away + 0.5f);
    if (!(fabsf(away - whole) < 0.01f)) return edge;
    return ((float)nk_ui_round_edge(control, density) + whole) / density;
}

/* Where a border that carries control `id`'s id is drawn. The focus ring's bands lie outside
   their control; a band still easing over from another one is at no whole distance. */
static NkUiRect nk_ui_clay_ring_rect(NkUiRect rect, uint32_t id, float density) {
    const Clay_ElementData control = Clay_GetElementData(nk_ui_clay_container_id(id));
    const Clay_BoundingBox at = control.boundingBox;
    float right;
    float bottom;
    if (!control.found) return rect;
    right = nk_ui_clay_ring_edge(rect.x + rect.w, at.x + at.width, density);
    bottom = nk_ui_clay_ring_edge(rect.y + rect.h, at.y + at.height, density);
    rect.x = nk_ui_clay_ring_edge(rect.x, at.x, density);
    rect.y = nk_ui_clay_ring_edge(rect.y, at.y, density);
    rect.w = right - rect.x;
    rect.h = bottom - rect.y;
    return rect;
}

/* The width of a border that carries control `id`'s id, in `rect` from nk_ui_clay_ring_rect. Clay
   keeps whole logical px, which can round to one device px more or less than the band was given:
   a band that fills the way to its control ends exactly at the control's drawn edge. */
static float nk_ui_clay_ring_width(float width, NkUiRect rect, uint32_t id, float density) {
    const Clay_ElementData control = Clay_GetElementData(nk_ui_clay_container_id(id));
    float away;
    if (!control.found) return width;
    away = (float)(nk_ui_round_edge(control.boundingBox.x, density) -
                   nk_ui_round_edge(rect.x, density)) / density;
    return away > 0.0f && fabsf(width - away) <= 0.501f ? away : width;
}

bool nk_ui_clay_end(void *opaque_clay, NkUiDrawBuffer *draw, float density,
                    float delta_s, NkUiClayPaint paint, NkUiClayScissorEnd on_scissor_end,
                    void *paint_user) {
    NkUiClay *clay = (NkUiClay *)opaque_clay;
    Clay_RenderCommandArray commands;
    Clay_Context *restore;
    NkUiId scissor_ids[NK_UI_DRAW_CLIP_DEPTH];
    NkUiRect scissor_boxes[NK_UI_DRAW_CLIP_DEPTH];
    uint32_t scissor_depth = 0u;
    int32_t i;
    bool ok = true;
    if (clay == NULL || !clay->frame_open || draw == NULL || density <= 0.0f) {
        return false;
    }
    Clay_SetCurrentContext(clay->context);
    g_nk_ui_clay_eased = false;
    commands = Clay_EndLayout(delta_s);
    clay->transitioning = g_nk_ui_clay_eased;
    /* Past its element limit Clay drops the elements that do not fit and
       stops closing elements, so the only error it raises is the unbalanced
       open and close that follows. Report the cause too. */
    if (clay->context->booleanWarnings.maxElementsExceeded) {
        nk_ui_clay_error((Clay_ErrorData){
            CLAY_ERROR_TYPE_ELEMENTS_CAPACITY_EXCEEDED,
            CLAY_STRING("Layout elements exceeded the maximum element count."), clay});
    }
    if (clay->failed) {
        ok = false;
    }
    /* A fatal error leaves nothing worth drawing. */
    for (i = 0; ok && i < commands.length; ++i) {
        Clay_RenderCommand *command = &commands.internalArray[i];
        Clay_BoundingBox box = command->boundingBox;
        NkUiRect rect = {box.x, box.y, box.width, box.height};
        uint32_t id = (uint32_t)(uintptr_t)command->userData;
        switch (command->commandType) {
        case CLAY_RENDER_COMMAND_TYPE_RECTANGLE: {
            const Clay_CornerRadius *corner = &command->renderData.rectangle.cornerRadius;
            const float radii[4] = {corner->topLeft, corner->topRight,
                                    corner->bottomRight, corner->bottomLeft};
            ok = nk_ui_draw_add_rect_corners(draw, rect, density, radii,
                nk_ui_clay_color(command->renderData.rectangle.backgroundColor), id);
            break;
        }
        case CLAY_RENDER_COMMAND_TYPE_BORDER: {
            const Clay_BorderWidth *width = &command->renderData.border.width;
            uint16_t thickness = width->left;
            if (width->right > thickness) thickness = width->right;
            if (width->top > thickness) thickness = width->top;
            if (width->bottom > thickness) thickness = width->bottom;
            const Clay_CornerRadius *corner = &command->renderData.border.cornerRadius;
            const float radii[4] = {corner->topLeft, corner->topRight,
                                    corner->bottomRight, corner->bottomLeft};
            rect = nk_ui_clay_ring_rect(rect, id, density);
            ok = nk_ui_draw_add_border_corners(draw, rect, density,
                nk_ui_clay_ring_width((float)thickness, rect, id, density), radii,
                nk_ui_clay_color(command->renderData.border.color), id);
            break;
        }
        case CLAY_RENDER_COMMAND_TYPE_TEXT: {
            Clay_TextRenderData *text = &command->renderData.text;
            NkUiPixelRect bounds = nk_ui_clay_round_box(box, density);
            int pixel_size = nk_ui_clay_device_px((int)text->fontSize, density,
                                                  clay->text_scale);
            uint16_t packed;
            if (!nk_ui_clay_text_style_font(clay, text->fontId, &packed)) {
                /* Every run nk_ui lays out names a style it recorded. */
                static const char unknown[] = "A text command names a text style the layout "
                                              "never recorded.";
                NkUiLayoutError report = {"UNKNOWN_TEXT_STYLE", unknown, sizeof(unknown) - 1u,
                                          true};
                nk_ui_clay_report(clay, NK_UI_CLAY_TEXT_STYLE_BIT, report);
                ok = false;
                break;
            }
            ok = nk_ui_draw_add_text_spaced(draw, bounds, text->stringContents.chars,
                (size_t)text->stringContents.length, nk_ui_clay_font(packed), pixel_size,
                nk_ui_clay_device_spacing(nk_ui_clay_spacing(packed), density,
                                          clay->text_scale),
                nk_ui_clay_color(text->textColor), id);
            break;
        }
        case CLAY_RENDER_COMMAND_TYPE_SCISSOR_START:
            if (scissor_depth < NK_UI_DRAW_CLIP_DEPTH) {
                scissor_ids[scissor_depth] = id;
                scissor_boxes[scissor_depth] = rect;
            }
            ++scissor_depth;
            ok = nk_ui_draw_add_scissor(draw, true, nk_ui_clay_round_scissor(box, density), id);
            break;
        case CLAY_RENDER_COMMAND_TYPE_SCISSOR_END:
            if (scissor_depth > 0u) {
                --scissor_depth;
                if (scissor_depth < NK_UI_DRAW_CLIP_DEPTH && scissor_ids[scissor_depth] != 0u &&
                    on_scissor_end != NULL) {
                    ok = on_scissor_end(paint_user, scissor_ids[scissor_depth],
                                        scissor_boxes[scissor_depth], density);
                }
            }
            if (ok) {
                ok = nk_ui_draw_add_scissor(draw, false, nk_ui_clay_round_scissor(box, density),
                                            id);
            }
            break;
        case CLAY_RENDER_COMMAND_TYPE_CUSTOM:
            if (paint != NULL && command->renderData.custom.customData != NULL) {
                ok = paint(paint_user, command->renderData.custom.customData, rect,
                           density, id);
            }
            break;
        case CLAY_RENDER_COMMAND_TYPE_NONE:
            break;
        default: {
            /* nk_ui declares no Clay image or overlay-colour element: pictures
               are custom elements (nk_ui_image_art). A command it cannot draw
               drops the frame, so a picture never just goes missing. */
            static const char text[] = "A render command nk_ui does not draw: an image "
                                       "or overlay-colour element.";
            NkUiLayoutError report = {"UNDRAWN_RENDER_COMMAND", text, sizeof(text) - 1u, true};
            nk_ui_clay_report(clay, NK_UI_CLAY_UNDRAWN_BIT, report);
            ok = false;
            break;
        }
        }
    }
    if (!ok && !clay->failed) {
        /* The layout was whole, but the draw list could not take a command. */
        static const char text[] = "The draw list refused a command: out of memory or "
                                   "clips nested too deep.";
        NkUiLayoutError report = {"DRAW_COMMAND_FAILED", text, sizeof(text) - 1u, true};
        nk_ui_clay_report(clay, NK_UI_CLAY_DRAW_BIT, report);
    }
    clay->start_count = 0u;
    restore = clay->previous_context;
    clay->previous_context = NULL;
    clay->frame_open = false;
    clay->failed = !ok;
    Clay_SetCurrentContext(restore);
    return ok;
}
