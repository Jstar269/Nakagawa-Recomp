/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* The overlay's settings page: the settings a person changes with the game in front
   of them: fullscreen, game scaling, frame pacing and the performance HUD (and, in an
   Enhanced or Ace run, the render scale, the speed readout and the texture dump). Each is a focusable row
   (docs/PLAYER_UI_DESIGN.md, Settings rows): the two scales and frame pacing are segmented
   controls that left and right move along, the others toggles. Changes apply at once
   and last until the game closes; the launcher keeps the render scale for the game. */

#include "nk_overlay.h"
#include "nk_ui_text.h"
#include "nk_ui_widgets.h"

#include <stdio.h>
#include <string.h>

#define QUICK_ID(offset) NK_UI_ID(NK_UI_ID_SCREEN_OVERLAY, (offset))
#define QUICK_ID_EYEBROW QUICK_ID(0x002001u)
#define QUICK_ID_TITLE QUICK_ID(0x002002u)
#define QUICK_ID_ROWS QUICK_ID(0x002003u)
#define QUICK_ID_FOOT QUICK_ID(0x002004u)
#define QUICK_ID_PART QUICK_ID(0x002100u)    /* + 0x40 per row, + k per part */
#define QUICK_ID_PART_SPAN 0x800u

#define QUICK_ROW_HEIGHT 64.0f
/* Under QUICK_COMPACT_BELOW logical pixels high (the Controls page's split rule), every row
   fits: rows are 48 px with a one-line description, on a wider card so the line holds, and
   QUICK_ROW_GAP_COMPACT apart, so all seven rows of an Enhanced run fit a 960x600 window above the
   prompt bar (test_overlay_screens checks it). A description that needs more lines gets them:
   its row grows and is never cut. */
#define QUICK_COMPACT_BELOW 720.0f
#define QUICK_ROW_HEIGHT_COMPACT 48.0f
#define QUICK_ROW_GAP_COMPACT 2.0f
#define QUICK_CARD_WIDTH 640.0f
#define QUICK_CARD_WIDTH_COMPACT 880.0f
/* In a card with less inner width than this, a description beside the widest control would be a
   narrow column many lines tall: it goes under both, across the row (#6056). */
#define QUICK_STACKED_BELOW 580.0f
#define QUICK_SEGMENT_HEIGHT 30.0f
#define QUICK_TRACK_RADIUS 9.0f

static NkUiId part_id(unsigned row, unsigned k) {
    return (NkUiId)(QUICK_ID_PART + row * 0x40u + k);
}

static NkUiTextStyle row_label_style(const NkUiTheme *theme) {
    NkUiTextStyle style;
    memset(&style, 0, sizeof(style));
    style.font = NK_UI_FONT_BODY_MEDIUM;
    style.size_px = 15;
    style.rgba = theme->paper;
    style.line_height = 22.0f;
    return style;
}

static NkUiTextStyle row_description_style(const NkUiTheme *theme) {
    NkUiTextStyle style;
    memset(&style, 0, sizeof(style));
    style.font = NK_UI_FONT_BODY;
    style.size_px = 12;
    style.rgba = theme->muted;
    style.line_height = 16.0f;
    style.wrap = true;
    return style;
}

/* How the page's rows are laid out in the window it has. */
typedef enum {
    ROWS_ROOMY,   /* the label over its description, the control beside them */
    ROWS_COMPACT, /* the same, in lower rows */
    ROWS_STACKED  /* the label and the control, the description under both */
} RowForm;

static void row_description(NkUi *ui, unsigned row, const char *description) {
    NkUiTextStyle style = row_description_style(nk_ui_theme(ui));
    nk_ui_text(ui, part_id(row, 2u), nk_ui_frame_text(ui, description), &style);
}

/* Opens a settings row: focusable, filled while focused, with its label and, unless stacked,
   its description on the left. Returns true when opened; the caller adds the control
   and closes it with row_end. */
static bool row_begin(NkUi *ui, NkUiId id, unsigned row, const char *label,
                      const char *description, RowForm form) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    const bool compact = form != ROWS_ROOMY;
    NkUiLayout layout = nk_overlay_layout(NK_UI_LAYOUT_ROW, nk_overlay_grow(), nk_overlay_fit(),
                                          NK_UI_SPACE_4);
    NkUiLayout text = nk_overlay_layout(NK_UI_LAYOUT_COLUMN, nk_overlay_grow(),
                                        nk_overlay_fit(), 2.0f);
    layout.height.min = compact ? QUICK_ROW_HEIGHT_COMPACT : QUICK_ROW_HEIGHT;
    layout.align_y = NK_UI_ALIGN_CENTER;
    layout.padding_left = layout.padding_right = NK_UI_SPACE_4;
    layout.padding_top = layout.padding_bottom = compact ? NK_UI_SPACE_1 : NK_UI_SPACE_2;
    if (form == ROWS_STACKED) {
        NkUiLayout head = nk_overlay_layout(NK_UI_LAYOUT_ROW, nk_overlay_grow(), nk_overlay_fit(),
                                            NK_UI_SPACE_3);
        layout.direction = NK_UI_LAYOUT_COLUMN;
        layout.align_y = NK_UI_ALIGN_START;
        layout.gap = NK_UI_SPACE_1;
        layout.padding_left = layout.padding_right = NK_UI_SPACE_3;
        head.align_y = NK_UI_ALIGN_CENTER;
        if (!nk_overlay_row_open(ui, id, &layout)) return false;
        if (!nk_ui_begin_container(ui, part_id(row, 4u), &head, NULL)) {
            nk_ui_end_container(ui);
            return false;
        }
    } else if (!nk_overlay_row_open(ui, id, &layout)) {
        return false;
    }
    if (nk_ui_begin_container(ui, part_id(row, 0u), &text, NULL)) {
        NkUiTextStyle label_style = row_label_style(theme);
        nk_ui_text(ui, part_id(row, 1u), label, &label_style);
        if (form != ROWS_STACKED) row_description(ui, row, description);
        nk_ui_end_container(ui);
    }
    return true;
}

static void row_end(NkUi *ui, unsigned row, const char *description, RowForm form) {
    if (form == ROWS_STACKED) {
        nk_ui_end_container(ui); /* the label and the control */
        row_description(ui, row, description);
    }
    nk_ui_end_container(ui);
}

/* The segmented control: a ground-filled track with one segment per option; the
   chosen one is raised, with an accent edge while its row has focus. */
static void segmented(NkUi *ui, unsigned row, NkUiId first_option, const char *const *options,
                      int count, int chosen, bool row_focused) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiLayout track = nk_overlay_layout(NK_UI_LAYOUT_ROW, nk_overlay_fit(),
                                         nk_overlay_fit(), 0.0f);
    NkUiStyle track_style;
    int i;
    memset(&track_style, 0, sizeof(track_style));
    track_style.fill_rgba = theme->surface;
    track_style.border_rgba = theme->line_strong;
    track_style.border_width = NK_UI_BORDER_HAIRLINE;
    track_style.corner_radius = QUICK_TRACK_RADIUS;
    track.padding_left = track.padding_right = 3.0f;
    track.padding_top = track.padding_bottom = 3.0f;
    if (!nk_ui_begin_container(ui, part_id(row, 3u), &track, &track_style)) return;
    for (i = 0; i < count; ++i) {
        bool on = i == chosen;
        NkUiLayout segment = nk_overlay_layout(NK_UI_LAYOUT_ROW, nk_overlay_fit(),
                                               nk_overlay_fixed(QUICK_SEGMENT_HEIGHT), 0.0f);
        NkUiStyle style;
        NkUiTextStyle text;
        memset(&style, 0, sizeof(style));
        memset(&text, 0, sizeof(text));
        segment.align_x = NK_UI_ALIGN_CENTER;
        segment.align_y = NK_UI_ALIGN_CENTER;
        segment.padding_left = segment.padding_right = NK_UI_SPACE_3;
        style.corner_radius = QUICK_TRACK_RADIUS - 3.0f;
        if (on) {
            style.fill_rgba = theme->surface_high;
            if (row_focused) {
                style.border_rgba = theme->accent_dark;
                style.border_width = 2.0f;
            }
        }
        text.font = NK_UI_FONT_BODY_MEDIUM;
        text.size_px = 13;
        text.rgba = on ? theme->paper : theme->muted;
        text.line_height = 18.0f;
        if (nk_ui_begin_container(ui, (NkUiId)(first_option + (NkUiId)i), &segment, &style)) {
            nk_ui_text(ui, part_id(row, 8u + (unsigned)i), options[i], &text);
            nk_ui_end_container(ui);
        }
    }
    nk_ui_end_container(ui);
}

/* A toggle row: Confirm flips it; right turns it on and left off, and a direction that
   matches the value changes nothing. The action carries 1 for on, 0 for off. */
static void toggle_row(NkUi *ui, NkUiId id, unsigned row, const char *label,
                       const char *description, RowForm form, bool on,
                       NkOverlayActionKind kind, NkOverlayAction *result) {
    bool focused = nk_ui_button_focused(ui, id);
    NkUiNavDir dir = NK_UI_DIR_NONE;
    if (row_begin(ui, id, row, label, description, form)) {
        nk_ui_toggle_content(ui, id, NULL, on, false);
        row_end(ui, row, description, form);
    }
    switch (nk_overlay_row_input(ui, id, focused, &dir)) {
    case NK_OVERLAY_ROW_STEP:
        if ((dir == NK_UI_DIR_RIGHT) != on &&
            (dir == NK_UI_DIR_LEFT || dir == NK_UI_DIR_RIGHT)) {
            *result = nk_overlay_action(kind, dir == NK_UI_DIR_RIGHT);
        }
        break;
    case NK_OVERLAY_ROW_ACTIVATE:
        *result = nk_overlay_action(kind, on ? 0 : 1);
        break;
    default:
        break;
    }
}

/* A segmented row: left and right step along the options and stop at the ends; Confirm
   steps on, wrapping to the first. The action carries the new option's index. */
static void segmented_row(NkUi *ui, NkUiId id, unsigned row, const char *label,
                          const char *description, RowForm form,
                          const char *const *options, int count, int chosen,
                          NkOverlayActionKind kind, NkOverlayAction *result) {
    bool focused = nk_ui_button_focused(ui, id);
    NkUiNavDir dir = NK_UI_DIR_NONE;
    if (row_begin(ui, id, row, label, description, form)) {
        segmented(ui, row, (NkUiId)(id + 1u), options, count, chosen, focused);
        row_end(ui, row, description, form);
    }
    switch (nk_overlay_row_input(ui, id, focused, &dir)) {
    case NK_OVERLAY_ROW_STEP: {
        int next = chosen + (dir == NK_UI_DIR_RIGHT ? 1 : dir == NK_UI_DIR_LEFT ? -1 : 0);
        if (next >= 0 && next < count && next != chosen) {
            *result = nk_overlay_action(kind, next);
        }
        break;
    }
    case NK_OVERLAY_ROW_ACTIVATE:
        *result = nk_overlay_action(kind, (chosen + 1) % count);
        break;
    default:
        break;
    }
}

NkOverlayAction nk_overlay_page_settings(NkUi *ui, NkOverlayState *state,
                                         const NkOverlayModel *model) {
    static const NkUiPromptItem prompts[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(OVERLAY_PROMPT_MOVE)},
        {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(OVERLAY_PROMPT_CHANGE)},
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(OVERLAY_PROMPT_BACK)}
    };
    const char *scalings[NK_OVERLAY_SCALING_COUNT];
    static const char *const pacings[NK_OVERLAY_PACING_COUNT] = {
        NK_UI_STR(OVERLAY_SETTINGS_PACING_PSP), NK_UI_STR(OVERLAY_SETTINGS_PACING_UNCAPPED)
    };
    static const char *const render_scales[NK_OVERLAY_RENDER_SCALE_COUNT] = {
        NK_UI_STR(OVERLAY_SETTINGS_RENDER_SCALE_1X), NK_UI_STR(OVERLAY_SETTINGS_RENDER_SCALE_2X),
        NK_UI_STR(OVERLAY_SETTINGS_RENDER_SCALE_3X), NK_UI_STR(OVERLAY_SETTINGS_RENDER_SCALE_4X),
#ifndef __ANDROID__
        NK_UI_STR(OVERLAY_SETTINGS_RENDER_SCALE_8X)
#endif
    };
    static const int render_scale_values[NK_OVERLAY_RENDER_SCALE_COUNT] = NK_OVERLAY_RENDER_SCALES;
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkOverlayAction result = nk_overlay_action(NK_OVERLAY_ACT_NONE, 0);
    int scaling = model->scaling >= 0 && model->scaling < NK_OVERLAY_SCALING_COUNT
        ? model->scaling : NK_OVERLAY_SCALING_SHARP;
    bool compact = model->logical_height > 0.0f && model->logical_height < QUICK_COMPACT_BELOW;
    float inner = nk_overlay_page_begin(ui, model,
                                        compact ? QUICK_CARD_WIDTH_COMPACT : QUICK_CARD_WIDTH);
    const RowForm form = inner < QUICK_STACKED_BELOW ? ROWS_STACKED
                         : compact ? ROWS_COMPACT : ROWS_ROOMY;
    if (inner <= 0.0f) return result;
    for (int i = 0; i < NK_OVERLAY_SCALING_COUNT; ++i) scalings[i] = nk_overlay_scaling_label(i);
    nk_ui_eyebrow(ui, QUICK_ID_EYEBROW, NK_OVERLAY_STR(model, OVERLAY_SETTINGS_EYEBROW));
    nk_ui_text_role(ui, QUICK_ID_TITLE, NK_UI_STR(OVERLAY_SETTINGS_TITLE), NK_UI_TYPE_TITLE, theme->paper);
    {
        NkUiLayout rows = nk_overlay_layout(NK_UI_LAYOUT_COLUMN, nk_overlay_grow(),
                                            nk_overlay_fit(),
                                            form == ROWS_STACKED ? NK_UI_SPACE_2 :
                                            compact ? QUICK_ROW_GAP_COMPACT : NK_UI_SPACE_1);
        if (nk_ui_begin_container(ui, QUICK_ID_ROWS, &rows, NULL)) {
            /* The rows' part ids (the second argument) keep the numbers the first three rows
               had before fullscreen and frame pacing joined, so a page without the new rows
               lays out exactly as it did. */
            if (model->fullscreen > 0) {
                toggle_row(ui, NK_OVERLAY_ID_FULLSCREEN, 3u, NK_UI_STR(OVERLAY_SETTINGS_FULLSCREEN),
                           NK_UI_STR(OVERLAY_SETTINGS_FULLSCREEN_DESCRIPTION),
                           form, model->fullscreen == 2,
                           NK_OVERLAY_ACT_SET_FULLSCREEN, &result);
            }
            segmented_row(ui, NK_OVERLAY_ID_SCALING, 0u, NK_UI_STR(OVERLAY_SETTINGS_SCALING),
                          NK_UI_STR(OVERLAY_SETTINGS_SCALING_DESCRIPTION), form, scalings,
                          NK_OVERLAY_SCALING_COUNT, scaling, NK_OVERLAY_ACT_SET_SCALING, &result);
            /* The render scale (ge_gpu.h), in an Enhanced or Ace run on the Vulkan renderer: a
               refused change says what the player can do. A scale the row doesn't offer (a developer's
               SR_GPU_SCALE) shows the next lower one. */
            if (model->render_scale > 0) {
                NkOverlayAction pick = nk_overlay_action(NK_OVERLAY_ACT_NONE, 0);
                int chosen = 0;
                while (chosen + 1 < NK_OVERLAY_RENDER_SCALE_COUNT &&
                       render_scale_values[chosen + 1] <= model->render_scale) chosen++;
                const char *description =
                    model->render_scale_note != NULL && model->render_scale_note[0] != '\0'
                        ? model->render_scale_note
                    : model->render_scale_saved
                        ? NK_UI_STR(OVERLAY_SETTINGS_RENDER_SCALE_SAVED_DESCRIPTION)
                        : NK_UI_STR(OVERLAY_SETTINGS_RENDER_SCALE_DESCRIPTION);
                segmented_row(ui, NK_OVERLAY_ID_RENDER_SCALE, 6u, NK_UI_STR(OVERLAY_SETTINGS_RENDER_SCALE),
                              description, form, render_scales,
                              NK_OVERLAY_RENDER_SCALE_COUNT, chosen, NK_OVERLAY_ACT_SET_RENDER_SCALE, &pick);
                if (pick.kind != NK_OVERLAY_ACT_NONE)
                    result = nk_overlay_action(pick.kind, render_scale_values[pick.value]);
            }
            if (model->pacing > 0) {
                int pacing = model->pacing - 1 < NK_OVERLAY_PACING_COUNT
                    ? model->pacing - 1 : NK_OVERLAY_PACING_PSP;
                segmented_row(ui, NK_OVERLAY_ID_PACING, 4u, NK_UI_STR(OVERLAY_SETTINGS_PACING),
                              NK_UI_STR(OVERLAY_SETTINGS_PACING_DESCRIPTION), form, pacings,
                              NK_OVERLAY_PACING_COUNT, pacing,
                              NK_OVERLAY_ACT_SET_PACING, &result);
            }
            toggle_row(ui, NK_OVERLAY_ID_HUD, 1u, NK_UI_STR(OVERLAY_SETTINGS_HUD),
                       NK_UI_STR(OVERLAY_SETTINGS_HUD_DESCRIPTION), form, model->hud_on,
                       NK_OVERLAY_ACT_SET_HUD, &result);
            /* The Enhanced speed readout (src/rt/ace.h), in an Enhanced or Ace run that can draw it. */
            if (model->ace_readout > 0) {
                toggle_row(ui, NK_OVERLAY_ID_READOUT, 2u, NK_UI_STR(OVERLAY_SETTINGS_READOUT),
                           NK_UI_STR(OVERLAY_SETTINGS_READOUT_DESCRIPTION), form,
                           model->ace_readout == 2, NK_OVERLAY_ACT_SET_READOUT, &result);
            }
            /* The texture dump (ge_gpu.h), in an Enhanced or Ace run on the Vulkan renderer: a
               refused start says why; while on, the files saved, and why it stopped if it did. */
            if (model->texdump > 0) {
                char status[200];
                const char *description = NK_UI_STR(OVERLAY_SETTINGS_TEXDUMP_DESCRIPTION);
                if (model->texdump_note != NULL && model->texdump_note[0] != '\0') {
                    description = model->texdump_note;
                } else if (model->texdump == 2) {
                    const unsigned long long saved = model->texdump_saved;
                    const char *files = saved == 1u ? NK_UI_STR(OVERLAY_SETTINGS_TEXDUMP_FILE)
                                                    : NK_UI_STR(OVERLAY_SETTINGS_TEXDUMP_FILES);
                    if (model->texdump_stopped != NULL && model->texdump_stopped[0] != '\0') {
                        snprintf(status, sizeof(status), NK_UI_STR(OVERLAY_SETTINGS_TEXDUMP_STOPPED),
                                 model->texdump_stopped, saved, files);
                    } else if (model->texdump_changing > 0u) {
                        snprintf(status, sizeof(status),
                                 NK_UI_STR(OVERLAY_SETTINGS_TEXDUMP_CHANGING), saved,
                                 files, model->texdump_changing,
                                 model->texdump_changing == 1u ? NK_UI_STR(OVERLAY_SETTINGS_TEXDUMP_TEXTURE)
                                                              : NK_UI_STR(OVERLAY_SETTINGS_TEXDUMP_TEXTURES));
                    } else {
                        snprintf(status, sizeof(status), NK_UI_STR(OVERLAY_SETTINGS_TEXDUMP_SAVING),
                                 saved, files);
                    }
                    description = status;
                }
                toggle_row(ui, NK_OVERLAY_ID_TEXDUMP, 5u, NK_UI_STR(OVERLAY_SETTINGS_TEXDUMP), description,
                           form, model->texdump == 2,
                           NK_OVERLAY_ACT_SET_TEXDUMP, &result);
            }
            nk_ui_end_container(ui);
        }
    }
    {
        NkUiTextStyle foot = nk_ui_type(NK_UI_TYPE_FOOTNOTE, theme->muted);
        foot.wrap = true;
        nk_ui_text(ui, QUICK_ID_FOOT, NK_UI_STR(OVERLAY_SETTINGS_FOOT), &foot);
    }
    if (nk_ui_button(ui, NK_OVERLAY_ID_SETTINGS_BACK, NK_UI_STR(OVERLAY_BUTTON_BACK), 0u) ||
        nk_ui_take_event(ui, NK_UI_EV_BACK, NULL)) {
        nk_overlay_go(state, NK_OVERLAY_SCREEN_MENU, NK_OVERLAY_ID_SETTINGS);
    }
    nk_overlay_page_end(ui, "", prompts, sizeof(prompts) / sizeof(prompts[0]));
    return result;
}
