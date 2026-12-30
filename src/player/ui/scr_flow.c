/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* The one-card frame the build, remove, stop, rebuild, prerequisite and error
   pages share (the launcher background, the top bar, the dialog card and the
   prompt bar), and the box that lists the files a disc needs. */

#include "player_ui_nk.h"
#include "nk_ui_text.h"
#include "nk_ui_widgets.h"
#include "scr_shared.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

/* Files a disc needs (#308): why the files are needed, one row per file (still needed, or
   a copy to replace; the file to add; what it is a copy of), a count and the folder. The
   title page, the game-found card and the wizard's Verify step share it; each keeps its
   own buttons (Check again, Open folder). The guide shows only when built-in decryption
   (#295) stopped; its words never ask for a key and never say how to decrypt. */

/* A picked file being copied (#4917): its progress and Cancel, the same on every page the picker
   opens from; true when Cancel was chosen. Never the default focus, so a second Enter from the
   picker does not stop the copy. */
bool scr_import_line(NkUi *ui, const char *line, float width) {
    NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
    NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_BODY_S, nk_ui_theme(ui)->paper);
    const char *label = NK_UI_STR(WIZARD_CANCEL_COPY);
    const uint32_t flags = NK_UI_BUTTON_SMALL | NK_UI_BUTTON_NOT_DEFAULT;
    bool chosen;
    if (line == NULL || line[0] == '\0') return false;
    row.align_y = NK_UI_ALIGN_CENTER;
    if (!nk_ui_begin_container(ui, FLOW_ID_IMPORT, &row, NULL)) return false;
    nk_ui_text(ui, FLOW_ID_IMPORT_TEXT,
               nk_ui_text_clamp(ui, line, &text,
                                width - nk_ui_button_width(ui, label, flags) - NK_UI_SPACE_3, 2),
               &text);
    chosen = nk_ui_button(ui, PLAYER_UI_ID_IMPORT_CANCEL, label, flags);
    nk_ui_end_container(ui);
    return chosen;
}

/* What a pick of the game's own files left out (#4871). A file name in it may have no space. */
void scr_input_note(NkUi *ui, const char *note, float width) {
    NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_BODY_S, nk_ui_theme(ui)->warning);
    if (note == NULL || note[0] == '\0') return;
    nk_ui_text(ui, FLOW_ID_INPUT_NOTE, nk_ui_text_break(ui, note, &text, width), &text);
}

bool scr_input_guide_present(const PlayerUiInputGuide *guide) {
    return guide != NULL && guide->file_count > 0u;
}

/* max_rows bounds the listed files on a short window; the count line says how
   many are not shown. A short window (max_rows of 2 or fewer) also gets the
   compact form: no eyebrow, two lines of the reason, one of the folder, and the
   Replace marks without their sentence. */
void scr_input_guide_box(NkUi *ui, NkUiId base, const PlayerUiInputGuide *guide,
                            float width, size_t max_rows) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiLayout box = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(), 6.0f);
    NkUiStyle style;
    NkUiTextStyle lead = nk_ui_type(NK_UI_TYPE_BODY_S, theme->paper);
    NkUiTextStyle data = nk_ui_type(NK_UI_TYPE_DATA, theme->muted);
    float inner = width - 28.0f;
    size_t shown;
    bool replace = false;
    bool compact = max_rows > 0u && max_rows <= 2u;
    if (!scr_input_guide_present(guide)) return;
    if (inner < 120.0f) inner = 120.0f;
    style = scr_flow_box_style(theme, theme->surface);
    box.padding_top = box.padding_bottom = compact ? 8.0f : 12.0f;
    box.padding_left = box.padding_right = 14.0f;
    if (compact) box.gap = 4.0f;
    if (!nk_ui_begin_container(ui, base, &box, &style)) return;
    if (!compact) nk_ui_eyebrow(ui, base + 1u, NK_UI_STR(FLOW_INPUT_FILES_HEADING));
    nk_ui_text(ui, base + 2u,
               nk_ui_text_clamp(ui, guide->choose_files ? NK_UI_STR(FLOW_INPUT_GUIDE_LEAD_CHOOSE)
                                                    : NK_UI_STR(FLOW_INPUT_GUIDE_LEAD), &lead, inner, compact ? 2 : 3), &lead);
    shown = guide->file_count < PLAYER_UI_INPUT_FILES ? guide->file_count : PLAYER_UI_INPUT_FILES;
    if (max_rows > 0u && shown > max_rows) shown = max_rows;
    for (size_t i = 0u; i < guide->file_count && i < PLAYER_UI_INPUT_FILES; ++i) {
        if (guide->files[i].replace) replace = true;
    }
    for (size_t i = 0u; i < shown; ++i) {
        const PlayerUiInputFile *file = &guide->files[i];
        NkUiId row_id = (NkUiId)(base + 0x10u + (NkUiId)i * 8u);
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(), NK_UI_SPACE_3);
        row.align_y = NK_UI_ALIGN_CENTER;
        if (nk_ui_begin_container(ui, row_id, &row, NULL)) {
            NkUiLayout cell = layout_make(NK_UI_LAYOUT_ROW, sizing_fixed(84.0f), sizing_fit(), 0.0f);
            NkUiTextStyle name = nk_ui_type(NK_UI_TYPE_DATA, theme->paper);
            NkUiTextStyle source = nk_ui_type(NK_UI_TYPE_CAPTION, theme->muted);
            char copy_of[200];
            float rest = inner - 84.0f - 150.0f - 2.0f * NK_UI_SPACE_3;
            if (nk_ui_begin_container(ui, row_id + 1u, &cell, NULL)) {
                nk_ui_text_role(ui, row_id + 4u,
                                file->replace ? NK_UI_STR(FLOW_INPUT_FILE_REPLACE)
                                              : NK_UI_STR(FLOW_INPUT_FILE_NEEDED),
                                NK_UI_TYPE_LABEL_S, file->replace ? theme->error : theme->warning);
                nk_ui_end_container(ui);
            }
            cell.width = sizing_fixed(150.0f);
            if (nk_ui_begin_container(ui, row_id + 2u, &cell, NULL)) {
                nk_ui_text(ui, row_id + 5u,
                           nk_ui_text_clamp(ui, safe_text(file->name, "?"), &name, 150.0f, 1),
                           &name);
                nk_ui_end_container(ui);
            }
            (void)snprintf(copy_of, sizeof(copy_of), NK_UI_STR(FLOW_INPUT_FILE_COPY_FORMAT),
                           safe_text(file->source, NK_UI_STR(FLOW_INPUT_FILE_SOURCE_FALLBACK)));
            if (rest < 60.0f) rest = 60.0f;
            nk_ui_text(ui, row_id + 3u, nk_ui_text_clamp(ui, copy_of, &source, rest, 1), &source);
            nk_ui_end_container(ui);
        }
    }
    {
        char count[192];
        size_t hidden = guide->file_count > shown ? guide->file_count - shown : 0u;
        if (hidden > 0u) {
            (void)snprintf(count, sizeof(count), NK_UI_STR(FLOW_INPUT_FILES_MORE_FORMAT),
                           safe_text(guide->summary, ""), (unsigned)hidden);
        } else {
            (void)snprintf(count, sizeof(count), NK_UI_STR(FLOW_INPUT_FILES_SUMMARY_FORMAT),
                           safe_text(guide->summary, ""));
        }
        if (count[0] != '\0') {
            NkUiTextStyle caption = nk_ui_type(NK_UI_TYPE_CAPTION, theme->muted);
            nk_ui_text(ui, base + 3u, nk_ui_text_clamp(ui, count, &caption, inner, 1), &caption);
        }
    }
    if (replace && !compact) {
        NkUiTextStyle caption = nk_ui_type(NK_UI_TYPE_CAPTION, theme->error);
        nk_ui_text(ui, base + 4u,
                   nk_ui_text_clamp(ui,
                                    guide->choose_files
                                        ? NK_UI_STR(FLOW_INPUT_REPLACE_CHOOSE)
                                        : NK_UI_STR(FLOW_INPUT_REPLACE_EXPLANATION),
                                    &caption, inner, 2),
                   &caption);
    }
    if (guide->folder != NULL && guide->folder[0] != '\0') {
        data.wrap = true;
        nk_ui_text(ui, base + 5u,
                   nk_ui_text_clamp_path(ui, guide->folder, &data, inner, compact ? 1 : 2), &data);
    }
    nk_ui_end_container(ui);
}

/* The tallest the card may be: the room between the bars. */
float scr_flow_room(float height) {
    return height - NK_UI_TOP_BAR_HEIGHT - NK_UI_PROMPT_BAR_HEIGHT - 2.0f * NK_UI_SPACE_4;
}

/* The least room for a card with a foot: in a shorter window its text would be left with a
   few lines, so the card scrolls whole there, buttons and all. */
#define FLOW_FOOT_ROOM 400.0f

/* Whether the card being drawn has a foot of its own. Pages are drawn from one thread. */
static bool s_flow_footed;
static float s_flow_room; /* what nk_ui_dialog_begin_footed was given */

/* At the largest type size let the question use the masthead's space.
   A running build keeps its live Activity control. */
static float flow_room(NkUi *ui, float height) {
    const NkUiBarStatus *bar = nk_ui_bar_status(ui);
    bool short_dialog = bar->dialog && scr_flow_room(height) < FLOW_FOOT_ROOM;
    return (nk_ui_text_scale(ui) > 1.5f || short_dialog) && !bar->build
        ? height - NK_UI_PROMPT_BAR_HEIGHT - 2 * NK_UI_SPACE_1 : scr_flow_room(height);
}

static float flow_begin(NkUi *ui, float width, float height, float card_width, bool footed) {
    NkUiLayout layout;
    float card;
    NkUiBarStatus *bar = nk_ui_bar_status(ui);
    bar->dialog = bar->has_page;
    nk_ui_page_background(ui, FLOW_ID_WAVES, (NkUiRect){0, 0, width, height},
                          bar->dialog ? nk_ui_theme(ui)->scrim : nk_ui_theme(ui)->surface,
                          NULL, false);
    layout = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_grow(), 0.0f);
    if (!nk_ui_begin_container(ui, FLOW_ID_ROOT, &layout, NULL)) {
        return 0.0f;
    }
    const bool full = flow_room(ui, height) > scr_flow_room(height);
    if (!bar->dialog && !full) {
        (void)nk_ui_top_bar(ui, FLOW_ID_TOP, NULL, 0u, NULL, false);
    } else if (!full) {
        /* The source page already carries the mark. Keep Activity live. */
        layout = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fixed(NK_UI_TOP_BAR_HEIGHT), 0);
        layout.align_x = NK_UI_ALIGN_END;
        layout.align_y = NK_UI_ALIGN_CENTER;
        layout.padding_right = NK_UI_GUTTER_NARROW;
        if (nk_ui_begin_container(ui, FLOW_ID_TOP, &layout, NULL)) {
            if (bar->build) {
                char percent[32] = "";
                if (bar->progress >= 0)
                    snprintf(percent, sizeof(percent), NK_UI_STR(ADAPTER_INTERFACE_SIZE_PERCENT), bar->progress);
                nk_ui_bar_build(ui, bar, percent);
            }
            nk_ui_end_container(ui);
        }
    }
    layout = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_grow(), 0.0f);
    layout.align_x = NK_UI_ALIGN_CENTER;
    layout.align_y = NK_UI_ALIGN_CENTER;
    layout.padding_left = layout.padding_right = NK_UI_GUTTER_NARROW;
    layout.padding_top = layout.padding_bottom = full ? NK_UI_SPACE_1 : NK_UI_SPACE_4;
    if (!nk_ui_begin_container(ui, FLOW_ID_BODY, &layout, NULL)) {
        nk_ui_end_container(ui);
        return 0.0f;
    }
    card = width - 2.0f * NK_UI_GUTTER_NARROW;
    if (nk_ui_text_scale(ui) > 1.5f) card_width *= nk_ui_text_scale(ui);
    if (card > card_width) card = card_width;
    s_flow_footed = footed && (flow_room(ui, height) >= FLOW_FOOT_ROOM || nk_ui_bar_status(ui)->compact);
    s_flow_room = flow_room(ui, height);
    /* The card fits its content up to the room between the bars; a taller one
       scrolls there (SCR_PAGE_BODY_SCROLLS) instead of covering them. */
    if (!(s_flow_footed
              ? nk_ui_dialog_begin_footed(ui, FLOW_ID_FRAME, FLOW_ID_CARD, card,
                                          flow_room(ui, height))
              : nk_ui_dialog_begin_scroll(ui, FLOW_ID_CARD, card, flow_room(ui, height)))) {
        nk_ui_end_container(ui);
        nk_ui_end_container(ui);
        return 0.0f;
    }
    return card - 56.0f;
}

/* Opens the shared frame and the dialog card; returns the card's inner width,
   or 0 when nothing was opened (then nothing must be closed). */
float scr_flow_begin(NkUi *ui, float width, float height, float card_width) {
    return flow_begin(ui, width, height, card_width, false);
}

/* scr_flow_begin for a card whose buttons stay in view under what scrolls (#4817). The page
   opens the foot once, with scr_flow_foot, before its buttons, and ends that container before
   scr_flow_end. A card without a foot is for text that has its own scrolling box, or buttons
   that lead the card. */
float scr_flow_begin_footed(NkUi *ui, float width, float height, float card_width) {
    return flow_begin(ui, width, height, card_width, true);
}

bool scr_flow_foot(NkUi *ui) {
    const NkUiLayout column = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(),
                                          NK_UI_DIALOG_GAP);
    return s_flow_footed ? nk_ui_dialog_foot(ui, FLOW_ID_FOOT, s_flow_room)
                         : nk_ui_begin_container(ui, FLOW_ID_FOOT, &column, NULL);
}

/* A column that holds a card whose long text (`text`) scrolls in its own box between the title
   and the buttons. The text's room comes from the last layout (scr_flow_text_max); in a card's
   first frame there is none, so the column is held to the card's room and the layout itself
   shrinks the box, the only part that can give way. The first frame then has the buttons where
   the next ones do (#4837). Only for a card that draws `text`: without it the column would be held
   in every frame, and what runs past it could not be scrolled to. Ends with
   nk_ui_end_container. */
bool scr_flow_fit_begin(NkUi *ui, NkUiId text, float height) {
    NkUiLayout column = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(),
                                    NK_UI_DIALOG_GAP);
    NkUiScrollState state;
    if (!nk_ui_scroll_state(ui, text, &state)) {
        column.height.max = flow_room(ui, height) - NK_UI_DIALOG_PAD_TOP - NK_UI_DIALOG_PAD_BOTTOM;
    }
    return nk_ui_begin_container(ui, FLOW_ID_FIT, &column, NULL);
}

/* The most a card's scrolling text may take: what the card, at most the room between the bars,
   leaves after its other lines and buttons, as the last layout measured them (the card's
   content less the text's own height). No limit before a first layout, whose column
   (scr_flow_fit_begin) sets it. Never under three lines of `role`, so a window too small for
   that scrolls the card too. */
float scr_flow_text_max(NkUi *ui, NkUiId text, float height, NkUiTypeRole role) {
    const NkUiTextStyle style = nk_ui_type(role, 0u);
    const float least = 3.0f * nk_ui_line_height(ui, &style);
    NkUiScrollState card;
    NkUiScrollState box;
    float room;
    if (!nk_ui_scroll_state(ui, text, &box) || !nk_ui_scroll_state(ui, FLOW_ID_CARD, &card)) {
        return 0.0f;
    }
    room = flow_room(ui, height) - (card.viewport + card.max_offset - box.viewport);
    return room > least ? floorf(room) : least;
}

/* Page Up and Page Down (the pad's triggers) that the page has no use for scroll its card a view
   less one line, so all of a card can be read by keyboard or controller though its text takes
   no focus. */
static void flow_card_pages(NkUi *ui) {
    const NkUiTextStyle body = nk_ui_type(NK_UI_TYPE_BODY_S, 0u);
    const float line = nk_ui_line_height(ui, &body);
    NkUiScrollState card;
    NkUiNavDir page;
    float offset;
    if (!nk_ui_scroll_state(ui, FLOW_ID_CARD, &card) || card.max_offset <= 0.5f) return;
    offset = card.offset;
    while (nk_ui_take_event(ui, NK_UI_EV_PAGE, &page)) {
        const float step = card.viewport > 2.0f * line ? card.viewport - line : line;
        offset += page == NK_UI_DIR_RIGHT ? step : -step;
    }
    offset = fmaxf(0.0f, fminf(offset, card.max_offset));
    if (fabsf(offset - card.offset) >= 0.5f) nk_ui_scroll_to(ui, FLOW_ID_CARD, offset);
}

void scr_flow_end(NkUi *ui, const char *hint, const NkUiPromptItem *prompts, size_t count) {
    flow_card_pages(ui);
    nk_ui_end_container(ui); /* card */
    nk_ui_end_container(ui); /* body */
    nk_ui_prompt_bar(ui, FLOW_ID_PROMPTS, hint, prompts, count);
    nk_ui_end_container(ui); /* root */
}

/* A question with its own Cancel button needs no duplicate touch action.
   Keep the pad legend and the prompts on a stand-alone page. */
void scr_question_end(NkUi *ui, const NkUiPromptItem *prompts, size_t count) {
    if (!nk_ui_bar_status(ui)->dialog ||
        (!nk_ui_touch_input(ui) && nk_ui_prompt_style(ui) != NK_UI_PROMPT_KEYCAPS)) {
        scr_flow_end(ui, "", prompts, count);
        return;
    }
    flow_card_pages(ui);
    nk_ui_end_container(ui); /* card */
    nk_ui_end_container(ui); /* body */
    nk_ui_spacer(ui, FLOW_ID_PROMPTS, sizing_grow(), sizing_fixed(NK_UI_PROMPT_BAR_HEIGHT));
    nk_ui_end_container(ui); /* root */
}

void scr_flow_eyebrow(NkUi *ui, const char *marker, const char *text, uint32_t rgba) {
    char line[160];
    (void)snprintf(line, sizeof(line), NK_UI_STR(FLOW_EYEBROW_FORMAT), marker, text);
    nk_ui_text_role(ui, FLOW_ID_EYEBROW, line, NK_UI_TYPE_EYEBROW,
                    rgba == nk_ui_theme(ui)->info ? nk_ui_theme(ui)->accent_dark : rgba);
}

/* A card's title that holds a game's name. A name can have no spaces (most Japanese ones), so
   one wider than the card is broken across lines and shown whole. */
void scr_flow_title(NkUi *ui, const char *text, float inner) {
    const NkUiTextStyle title = nk_ui_type(NK_UI_TYPE_TITLE, nk_ui_theme(ui)->paper);
    nk_ui_text(ui, FLOW_ID_TITLE, nk_ui_text_break(ui, text, &title, inner), &title);
}

NkUiStyle scr_flow_box_style(const NkUiTheme *theme, uint32_t fill) {
    NkUiStyle style;
    memset(&style, 0, sizeof(style));
    style.fill_rgba = fill;
    style.border_rgba = theme->line;
    style.border_width = NK_UI_BORDER_HAIRLINE;
    style.corner_radius = 10.0f;
    return style;
}

/* A choice that fits is the ordinary control. One wider than the card, as at a larger text
   size, breaks across lines and grows down, clear of the card's scroll bar, and keeps its
   action and focus ID. */
bool scr_choice_button(NkUi *ui, NkUiId id, const char *label, float width, unsigned flags) {
    NkUiLayout layout;
    NkUiStyle style;
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiTextStyle text = nk_ui_type(nk_ui_button_role(flags), nk_ui_button_text_rgba(ui, flags));
    bool focused;
    float min_height;
    if (nk_ui_button_width(ui, label, flags) <= width) {
        return nk_ui_button(ui, id, label, flags);
    }
    nk_ui_button_configuration(ui, flags, &layout, &style);
    min_height = layout.height.value;
    layout.width = sizing_fixed(width);
    layout.height = sizing_fit();
    layout.height.min = min_height;
    layout.padding_top = layout.padding_bottom = NK_UI_SPACE_2;
    layout.align_x = NK_UI_ALIGN_START;
    nk_ui_register_button(ui, id, flags);
    focused = nk_ui_button_focused(ui, id);
    if (nk_ui_pressed(ui, id)) style.fill_rgba = theme->pressed;
    else if (focused || nk_ui_hovered(ui, id)) style.fill_rgba = theme->surface_high;
    style.transition = NK_UI_TRANSITION_COLOR;
    style.transition_s = (float)NK_UI_MOTION_FAST;
    if (!nk_ui_begin_container(ui, id, &layout, &style)) return false;
    if (focused) nk_ui_focus_ring(ui, id, NK_UI_RADIUS_CONTROL);
    text.wrap = true;
    nk_ui_text(ui, id, nk_ui_text_break(ui, label, &text,
                                       width - layout.padding_left - layout.padding_right), &text);
    nk_ui_end_container(ui);
    return nk_ui_take_activation(ui, id);
}

void scr_flow_bytes(char *out, size_t cap, unsigned long long bytes) {
    static const char *const units[] = {
        NK_UI_STR(FLOW_UNIT_KB), NK_UI_STR(FLOW_UNIT_MB), NK_UI_STR(FLOW_UNIT_GB)
    };
    const size_t last = sizeof(units) / sizeof(units[0]) - 1u;
    double value = (double)bytes / 1024.0;
    size_t unit = 0u;
    if (bytes < 1024ull) {
        (void)snprintf(out, cap, NK_UI_STR(FLOW_BYTES_FORMAT), bytes);
        return;
    }
    /* The unit follows the figure as shown: from 1023.95, which %.1f rounds to
       1024.0, a size reads 1.0 of the next unit. */
    while (unit < last && value >= 1023.95) {
        value /= 1024.0;
        ++unit;
    }
    (void)snprintf(out, cap, NK_UI_STR(FLOW_SIZE_FORMAT), value, units[unit]);
}
