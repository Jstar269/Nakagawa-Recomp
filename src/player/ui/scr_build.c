/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* Building the package: the live stages, the elapsed time, the log and the
   outcome, in one centred dialog card; and the build queue's card. */

#include "player_ui_nk.h"
#include "nk_ui_text.h"
#include "nk_ui_widgets.h"
#include "scr_shared.h"
#include "package_builder.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

/* Output line i's row: a container around its text, so the card can find where the line
   is (a text run has no layout rect of its own). */
#define BUILD_LOG_ROW(i) ((NkUiId)(FLOW_ID_LOG + 9u + (NkUiId)(i)))

/* What the card shows of an output line. The builder marks the lines it knows
   (package_builder_get_output_mark): a known stage's step that starts, passes or fails,
   and the player's own start of a build. Such a line shows its sentence after its mark, a
   failure in the danger colour. Every other line is shown as it is: the screen never reads
   a mark out of a line's text, so an unknown or malformed stage that looks like a known one
   stays raw. The ring is left alone. */
static const char *build_display_line(const char *raw, PlayerUiBuildLineMark kind,
                                      const char *sentence, char marked[PACKAGE_BUILD_LINE_LEN],
                                      NkUiTextStyle *text, const NkUiTheme *theme) {
    const char *mark;
    if (sentence == NULL || sentence[0] == '\0' || sentence[0] == ' ' || sentence[0] == '\t') {
        return raw;
    }
    switch (kind) {
    case PLAYER_UI_BUILD_LINE_PASSED: mark = FLOW_MARK_CHECK; break;
    case PLAYER_UI_BUILD_LINE_STARTED: mark = FLOW_MARK_DIAMOND " "; break;
    case PLAYER_UI_BUILD_LINE_FAILED: mark = FLOW_MARK_CROSS " "; break;
    case PLAYER_UI_BUILD_LINE_RAW:
    default: return raw;
    }
    int n = snprintf(marked, PACKAGE_BUILD_LINE_LEN, "%s%s", mark, sentence);
    if (n < 0 || n >= PACKAGE_BUILD_LINE_LEN) return raw;
    if (kind == PLAYER_UI_BUILD_LINE_FAILED) text->rgba = theme->error;
    return marked;
}

/* The log grows with long lines, and at a small window or a large text size the card
   scrolls. The card follows the newest line, whole when it fits, else from its start,
   unless the player has moved it away from that line. Following is a state of its own
   (PlayerUiBuildScroll.held), and only the player's input changes it: Page Up or Down
   (the keys, the pad's triggers), the wheel, or a drag and its momentum
   (nk_ui_scrolled_by_player). A move that leaves the newest line out of view holds the
   card where the player put it, frame after frame; one that brings it into view, or
   reaches the end of the card, follows again. Nothing else turns following off: not the
   card pulled back inside content that got shorter, a new size or text size, a line that
   wraps differently, several lines in one frame, focus brought into view, or the card
   opened again. Page Up and Page Down move it a view less one line, with no control to
   focus first.
   Called before the card opens, so a scroll shows this frame; the rects are the last
   layout's, laid out where the last frame left the card, so a new line's own room is
   followed a frame later, as the developer log does. */
static void build_card_scroll(NkUi *ui, PlayerUiBuildScroll *keep, size_t line_count) {
    PlayerUiBuildScroll none = {0.0f, false, false};
    PlayerUiBuildScroll *s = keep != NULL ? keep : &none;
    NkUiTextStyle data = nk_ui_type(NK_UI_TYPE_DATA, 0u);
    const float margin = 10.0f; /* the log box's padding, so its edge shows too */
    NkUiScrollState state;
    NkUiRect view;
    NkUiRect row;
    NkUiNavDir page;
    /* The newest line's row (BUILD_LOG_ROW), or the box while it waits for output. */
    NkUiId newest = line_count == 0u ? FLOW_ID_LOG
                  : BUILD_LOG_ROW((line_count < 4u ? line_count : 4u) - 1u);
    float offset;
    float laid;
    float line;
    bool input;
    data.line_height = 20.0f;
    line = nk_ui_line_height(ui, &data);
    if (!nk_ui_scroll_state(ui, FLOW_ID_BUILD_CONTENT, &state)) {
        /* Not laid out yet: a new card, or the card opened again. Following, it finds
           the newest line once laid out; held, it opens where the player left it. */
        while (nk_ui_take_event(ui, NK_UI_EV_PAGE, &page)) {
        }
        if (s->held) nk_ui_scroll_to(ui, FLOW_ID_BUILD_CONTENT, s->offset);
        s->known = false;
        return;
    }
    /* The last layout put the rows with the card where the last frame left it; the wheel,
       a drag, a clamp or a focus scroll may have moved it since. */
    laid = s->known ? s->offset : state.offset;
    offset = state.offset;
    input = nk_ui_scrolled_by_player(ui, FLOW_ID_BUILD_CONTENT);
    while (nk_ui_take_event(ui, NK_UI_EV_PAGE, &page)) {
        float step = state.viewport > 2.0f * line ? state.viewport - line : line;
        offset += page == NK_UI_DIR_RIGHT ? step : -step;
        input = true;
    }
    if (offset > state.max_offset) offset = state.max_offset;
    if (offset < 0.0f) offset = 0.0f;
    if (nk_ui_element_rect(ui, newest, &row) && nk_ui_element_rect(ui, FLOW_ID_BUILD_CONTENT, &view)) {
        /* Where the newest line is with the card at `offset`: the rects were laid out
           with it at `laid`. lowest shows its foot at the card's foot, highest its head
           at the card's head; between them it is in view (whole, or filling the card). */
        float top = row.y - (offset - laid);
        float lowest = offset + (top + row.h) - (view.y + view.h - margin);
        float highest = offset + top - (view.y + margin);
        float low = lowest < highest ? lowest : highest;
        float high = lowest < highest ? highest : lowest;
        bool shown = offset >= low - 0.5f && offset <= high + 0.5f;
        /* At the end of the card nothing newer lies below, so the player who scrolls
           there follows again, whatever the newest line's height, and the card stays at
           the end the player chose, frame after frame, until something else moves it (a
           new line grows the content, and the card follows that line from there). The
           newest line is in view there while its end is: one taller than the card, or
           than the room above the card's own controls, shows its end above them. A card
           that something else put at the end (pulled back inside shorter content) follows
           the newest line as before. */
        bool at_end = offset >= state.max_offset - 0.5f;
        if (at_end && (input || fabsf(offset - laid) < 0.5f) &&
            top + row.h >= view.y + margin - 0.5f) {
            shown = true;
        }
        if (input) s->held = !shown && !at_end;
        if (!s->held && !shown) offset = offset < low ? low : high;
    }
    if (offset > state.max_offset) offset = state.max_offset;
    if (offset < 0.0f) offset = 0.0f;
    if (fabsf(offset - state.offset) >= 0.5f) nk_ui_scroll_to(ui, FLOW_ID_BUILD_CONTENT, offset);
    /* Where Clay put the card, which a scroll past the last layout's content clamps. */
    if (nk_ui_scroll_state(ui, FLOW_ID_BUILD_CONTENT, &state)) offset = state.offset;
    s->offset = offset;
    s->known = true;
}

/* Back and the progress card's button open the same question. */
PlayerUiAction scr_cancel_job(NkUi *ui, float width, float height, bool download) {
    const char *keep = download ? NK_UI_STR(DOWNLOAD_KEEP) : NK_UI_STR(BUILD_KEEP);
    const char *cancel = download ? NK_UI_STR(DOWNLOAD_CANCEL) : NK_UI_STR(BUILD_CANCEL_BUILD);
    const NkUiPromptItem prompts[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(BUILD_MOVE)},
        {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(BUILD_SELECT)},
        {NK_UI_PROMPT_ACT_BACK, keep}
    };
    const NkUiTheme *theme = nk_ui_theme(ui);
    PlayerUiAction result = action(PLAYER_UI_ACTION_NONE, 0u, PLAYER_UI_PRIMARY_NONE);
    float inner = scr_flow_begin(ui, width, height, 720.0f);
    if (inner <= 0.0f) return result;
    scr_flow_eyebrow(ui, FLOW_MARK_TRIANGLE, cancel, theme->warning);
    nk_ui_text_role(ui, FLOW_ID_TITLE,
                    download ? NK_UI_STR(DOWNLOAD_CANCEL_QUESTION) : NK_UI_STR(BUILD_CANCEL_QUESTION),
                    NK_UI_TYPE_TITLE, theme->paper);
    nk_ui_text_role(ui, FLOW_ID_LEAD,
                    download ? NK_UI_STR(DOWNLOAD_CANCEL_NOTE) : NK_UI_STR(BUILD_CANCEL_NOTE),
                    NK_UI_TYPE_BODY_S, theme->muted);
    NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
    NkUiFlowRow flow;
    row.padding_top = NK_UI_SPACE_1;
    if (nk_ui_flow_begin(ui, &flow, FLOW_ID_ACTIONS, &row, inner)) {
        nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, keep, 0u));
        if (nk_ui_button(ui, PLAYER_UI_ID_JOB_KEEP, keep, 0u))
            result.kind = PLAYER_UI_ACTION_KEEP_JOB;
        nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, cancel, NK_UI_BUTTON_DANGER));
        if (nk_ui_button(ui, PLAYER_UI_ID_JOB_CANCEL, cancel, NK_UI_BUTTON_DANGER))
            result.kind = PLAYER_UI_ACTION_CONFIRM_CANCEL_JOB;
        nk_ui_flow_end(ui, &flow);
    }
    scr_flow_end(ui, "", prompts, 3u);
    return result;
}

PlayerUiAction player_ui_screen_build(NkUi *ui, const PlayerUiBuildModel *model) {
    static const char *const stages[4] = {NK_UI_STR(BUILD_PREFLIGHT), NK_UI_STR(BUILD_EXTRACT), NK_UI_STR(BUILD_COMPILE), NK_UI_STR(BUILD_PACKAGE)};
    static const NkUiPromptItem prompts_running[] = {
        {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(BUILD_SELECT)}, {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(BUILD_CANCEL_BUILD)}
    };
    static const NkUiPromptItem prompts_done[] = {
        {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(BUILD_SELECT)}, {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(BUILD_BACK)}
    };
    /* A written build with output has two buttons: Back to library and the details one. */
    static const NkUiPromptItem prompts_details[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(BUILD_MOVE)}, {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(BUILD_SELECT)},
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(BUILD_BACK)}
    };
    const NkUiTheme *theme;
    PlayerUiAction result = action(PLAYER_UI_ACTION_NONE, 0u, PLAYER_UI_PRIMARY_NONE);
    float inner;
    char elapsed[48];
    if (ui == NULL || model == NULL) return result;
    bool has_details = model->built && model->line_count > 0u;
    const NkUiPromptItem *prompts = has_details ? prompts_details
                                  : model->built ? prompts_done : prompts_running;
    size_t prompt_count = has_details ? 3u : 2u;
    if (!model->built && model->asking_cancel)
        return scr_cancel_job(ui, model->logical_width, model->logical_height, false);
    theme = nk_ui_theme(ui);
    /* Once the package is written the compiler's lines say nothing about the check that
       runs, so one line stands for them until the player asks for them (#5357). */
    bool compiled = model->built && !(model->details && has_details);
    /* Written with no check running (it ended while the card was away, or a build for
       Android, which has none): the card says finished, and nothing about a check. */
    bool finished = model->built && !model->checking;
    build_card_scroll(ui, model->scroll, compiled ? 0u : model->line_count);
    float height = model->logical_height > 80.0f ? model->logical_height : 800.0f;
    inner = scr_flow_begin(ui, model->logical_width > 80.0f ? model->logical_width : 1280.0f,
                           height, 720.0f);
    if (inner <= 0.0f) return result;
    /* Only the progress scrolls. Reserve the action's measured height before layout so
       even the first frame of incoming output cannot push focused Cancel out of view. */
    uint32_t flags = model->built ? NK_UI_BUTTON_PRIMARY : NK_UI_BUTTON_DANGER;
    NkUiLayout button;
    NkUiStyle look;
    nk_ui_button_configuration(ui, flags, &button, &look);
    NkUiLayout content = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(),
                                     NK_UI_DIALOG_GAP);
    content.scroll = true;
    content.height.max = height - NK_UI_TOP_BAR_HEIGHT - NK_UI_PROMPT_BAR_HEIGHT -
                         2.0f * NK_UI_SPACE_4 - NK_UI_DIALOG_PAD_TOP - NK_UI_DIALOG_PAD_BOTTOM -
                         NK_UI_DIALOG_GAP - NK_UI_SPACE_1 - button.height.value;
    if (!nk_ui_begin_container(ui, FLOW_ID_BUILD_CONTENT, &content, NULL)) {
        scr_flow_end(ui, NK_UI_STR(BUILD_BUILD_HELP), prompts, prompt_count);
        return result;
    }
    scr_flow_eyebrow(ui, finished ? FLOW_MARK_DOT : FLOW_MARK_DIAMOND,
                     finished ? NK_UI_STR(BUILD_PACKAGE_BUILT)
                     : model->built ? NK_UI_STR(BUILD_CHECKING) : NK_UI_STR(BUILD_BUILDING_PACKAGE),
                     finished ? theme->ready : theme->accent_dark);
    scr_flow_title(ui, safe_text(model->title_line, NK_UI_STR(BUILD_PACKAGE_BUILD)), inner);
    {
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(),
                                     NK_UI_SPACE_2);
        if (nk_ui_begin_container(ui, FLOW_ID_STAGES, &row, NULL)) {
            for (int i = 0; i < 4; ++i) {
                bool done = model->built || model->stage > i;
                bool current = !model->built && model->stage == i;
                NkUiLayout chip = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(),
                                              sizing_fixed(NK_UI_CHIP_HEIGHT + 4.0f), 6.0f);
                NkUiStyle style;
                char label[48];
                memset(&style, 0, sizeof(style));
                style.corner_radius = NK_UI_RADIUS_CHIP;
                style.border_width = NK_UI_BORDER_HAIRLINE;
                style.fill_rgba = current ? theme->accent_dark : theme->surface_high;
                style.border_rgba = current ? theme->accent_dark
                                            : done ? theme->ready : theme->line_strong;
                chip.align_x = NK_UI_ALIGN_CENTER;
                chip.align_y = NK_UI_ALIGN_CENTER;
                (void)snprintf(label, sizeof(label), NK_UI_STR(BUILD_STAGE_LABEL_FORMAT), done ? FLOW_MARK_CHECK : "",
                               stages[i]);
                if (nk_ui_begin_container(ui, (NkUiId)(FLOW_ID_STAGES + 1u + (NkUiId)i),
                                          &chip, &style)) {
                    nk_ui_text_role(ui, (NkUiId)(FLOW_ID_STAGE_LABELS + (NkUiId)i),
                                    nk_ui_caps(ui, label), NK_UI_TYPE_LABEL_S,
                                    current ? theme->ink : done ? theme->ready : theme->muted);
                    nk_ui_end_container(ui);
                }
            }
            nk_ui_end_container(ui);
        }
    }
    /* Determinate while the compile stage counts its parts; a sweep otherwise. */
    nk_ui_progress_bar(ui, FLOW_ID_BAR, inner, model->built ? 1.0f : model->fraction,
                       model->now_s);
    {
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(),
                                     NK_UI_SPACE_4);
        row.align_y = NK_UI_ALIGN_CENTER;
        if (nk_ui_begin_container(ui, FLOW_ID_STATUS, &row, NULL)) {
            NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_BODY_S, theme->paper);
            nk_ui_text(ui, FLOW_ID_MESSAGE,
                       nk_ui_text_clamp(ui, finished ? NK_UI_STR(BUILD_COMPILING_FINISHED)
                           : model->built ? NK_UI_STR(BUILD_CHECKING_PACKAGE)
                           : safe_text(model->message, NK_UI_STR(BUILD_PROGRESS_FALLBACK)),
                           &text, inner - 140.0f, 2), &text);
            nk_ui_spacer(ui, FLOW_ID_STATUS_SPACER, sizing_grow(), sizing_fixed(1.0f));
            (void)snprintf(elapsed, sizeof(elapsed), NK_UI_STR(BUILD_ELAPSED_SECONDS_FORMAT),
                           model->elapsed_ms / 1000u, (model->elapsed_ms % 1000u) / 100u);
            nk_ui_text_role(ui, FLOW_ID_ELAPSED, elapsed, NK_UI_TYPE_DATA, theme->muted);
            nk_ui_end_container(ui);
        }
    }
    if (!model->built && model->speed_line != NULL && model->speed_line[0] != '\0') {
        /* The build speed from Settings, the job count it gave and what bound it: data,
           in the muted colour, so it reads as a fact about the build. */
        NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_BODY_S, theme->muted);
        nk_ui_text(ui, FLOW_ID_SPEED, nk_ui_text_clamp(ui, model->speed_line, &text, inner, 2),
                   &text);
    }
    if (!model->built && model->notice != NULL && model->notice[0] != '\0') {
        /* A calm note that other apps may feel slower: muted body text, no warning
           colour or mark, because nothing is wrong. */
        NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_BODY_S, theme->muted);
        nk_ui_text(ui, FLOW_ID_NOTICE, nk_ui_text_clamp(ui, model->notice, &text, inner, 2),
                   &text);
    }
    if (!model->built && model->queue_line != NULL && model->queue_line[0] != '\0') {
        /* The build queue goes on after this build (the library's Queue shows it). */
        NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_BODY_S, theme->muted);
        nk_ui_text(ui, FLOW_ID_QUEUE_LINE,
                   nk_ui_text_clamp(ui, model->queue_line, &text, inner, 1), &text);
    }
    if (compiled && finished) {
        /* Its message already says that compiling finished. */
    } else if (compiled) {
        NkUiLayout line = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(), 0.0f);
        if (nk_ui_begin_container(ui, FLOW_ID_LOG, &line, NULL)) {
            nk_ui_text_role(ui, FLOW_ID_COMPILED, NK_UI_STR(BUILD_COMPILING_FINISHED),
                            NK_UI_TYPE_BODY_S, theme->muted);
            nk_ui_end_container(ui);
        }
    } else {
        NkUiLayout log = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(),
                                     2.0f);
        NkUiStyle style = scr_flow_box_style(theme, 0x080B0FFFu);
        /* Keep the four-line box, growing inside the scrolling dialog for long output. */
        log.height.min = 104.0f;
        log.padding_top = log.padding_bottom = 10.0f;
        log.padding_left = log.padding_right = 14.0f;
        if (nk_ui_begin_container(ui, FLOW_ID_LOG, &log, &style)) {
            NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_DATA, theme->muted);
            text.line_height = 20.0f;
            for (size_t i = 0u; i < model->line_count && i < 4u; ++i) {
                char marked[PACKAGE_BUILD_LINE_LEN];
                NkUiTextStyle row = text;
                row.wrap = true;
                NkUiLayout cell = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(),
                                              0.0f);
                const char *line = build_display_line(safe_text(model->lines[i], " "),
                                                      model->marks[i], model->sentences[i],
                                                      marked, &row, theme);
                if (!nk_ui_begin_container(ui, BUILD_LOG_ROW(i), &cell, NULL)) continue;
                nk_ui_text(ui, (NkUiId)(FLOW_ID_LOG + 1u + (NkUiId)i),
                           nk_ui_text_break(ui, line, &row, inner - 28.0f), &row);
                nk_ui_end_container(ui);
            }
            if (model->line_count == 0u) {
                nk_ui_text(ui, FLOW_ID_LOG + 8u, NK_UI_STR(BUILD_WAITING_FOR_OUTPUT), &text);
            }
            nk_ui_end_container(ui);
        }
    }
    nk_ui_end_container(ui); /* scrolling progress */
    {
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
        row.padding_top = NK_UI_SPACE_1;
        if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &row, NULL)) {
            if (nk_ui_button(ui, PLAYER_UI_ID_BUILD_ACTION,
                             model->built ? NK_UI_STR(BUILD_BACK_TO_LIBRARY) : NK_UI_STR(BUILD_CANCEL_BUILD),
                             flags)) {
                result = action(model->built ? PLAYER_UI_ACTION_LEAVE_BUILD
                                             : PLAYER_UI_ACTION_CANCEL_BUILD,
                                0u, PLAYER_UI_PRIMARY_NONE);
            }
            if (has_details &&
                nk_ui_button(ui, PLAYER_UI_ID_BUILD_DETAILS,
                             model->details ? NK_UI_STR(BUILD_HIDE_DETAILS)
                                            : NK_UI_STR(BUILD_SHOW_DETAILS),
                             NK_UI_BUTTON_NOT_DEFAULT)) {
                result = action(PLAYER_UI_ACTION_BUILD_DETAILS, 0u, PLAYER_UI_PRIMARY_NONE);
            }
            nk_ui_end_container(ui);
        }
    }
    scr_flow_end(ui, NK_UI_STR(BUILD_BUILD_HELP), prompts, prompt_count);
    return result;
}

/* The build queue: what builds, in order, a page at a time. The one building
   leads with its progress; each game that waits has Up, Down and Remove, kept
   in their columns (a first or last game's Up or Down is off, not gone). One
   button pauses the queue and resumes it; a paused queue says so in its title,
   its lead and its hint. A build cannot stop halfway, so Pause lets the one
   that runs finish. The page opens on Back, and the focus goes there when its
   button leaves the page: no other button is the default, so a press too many
   changes nothing (#5910). */
PlayerUiAction player_ui_screen_queue(NkUi *ui, const PlayerUiQueueModel *model) {
    static const NkUiPromptItem prompts[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(BUILD_MOVE)}, {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(BUILD_SELECT)},
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(BUILD_BACK)}
    };
    const NkUiTheme *theme;
    PlayerUiAction result = action(PLAYER_UI_ACTION_NONE, 0u, PLAYER_UI_PRIMARY_NONE);
    float inner;
    char text[160];
    size_t shown;
    bool stopped;
    bool tools_cancelled;
    const char *lead;
    if (ui == NULL || model == NULL) return result;
    stopped = model->total > 0u && (model->paused || model->held);
    tools_cancelled = model->total > 0u && model->paused && model->tools_cancelled;
    theme = nk_ui_theme(ui);
    shown = model->rows != NULL ? model->row_count : 0u;
    if (shown > PLAYER_UI_QUEUE_ROW_CAP) shown = PLAYER_UI_QUEUE_ROW_CAP;
    float height = model->logical_height > 80.0f ? model->logical_height : 800.0f;
    float width = model->logical_width > 80.0f ? model->logical_width : 1280.0f;
    bool pin = nk_ui_bar_status(ui)->has_page;
    inner = pin ? scr_flow_begin_footed(ui, width, height, 720.0f) : scr_flow_begin(ui, width, height, 720.0f);
    if (inner <= 0.0f) return result;
    scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND, NK_UI_STR(BUILD_QUEUE_HEADING), theme->accent_dark);
    if (model->total == 0u) {
        (void)snprintf(text, sizeof(text), NK_UI_STR(BUILD_QUEUE_EMPTY_FORMAT), NK_UI_STR(BUILD_QUEUE_EMPTY));
    } else if (model->total == 1u) {
        (void)snprintf(text, sizeof(text), NK_UI_STR(BUILD_QUEUE_SINGLE_FORMAT),
                       stopped ? NK_UI_STR(BUILD_QUEUE_PAUSED_SINGLE) : NK_UI_STR(BUILD_QUEUE_SINGLE));
    } else {
        (void)snprintf(text, sizeof(text), NK_UI_STR(BUILD_QUEUE_COUNT_FORMAT),
                       stopped ? NK_UI_STR(BUILD_QUEUE_PAUSED_PREFIX) : "", (unsigned long)model->total);
    }
    nk_ui_text_role(ui, FLOW_ID_TITLE, nk_ui_frame_text(ui, text), NK_UI_TYPE_TITLE,
                    theme->paper);
    if (model->total == 0u) {
        lead = NK_UI_STR(BUILD_QUEUE_ADD_HELP);
    } else if (tools_cancelled) {
        lead = model->tools_packed ? NK_UI_STR(BUILD_QUEUE_UNPACK_CANCELLED)
                                   : NK_UI_STR(BUILD_QUEUE_TOOLS_CANCELLED);
    } else if (model->paused) {
        lead = NK_UI_STR(BUILD_QUEUE_START_FAILED);
    } else if (model->held && model->building) {
        lead = NK_UI_STR(BUILD_QUEUE_ACTIVE_PAUSE_HELP);
    } else if (model->held) {
        lead = NK_UI_STR(BUILD_QUEUE_PAUSED_HELP);
    } else {
        lead = NK_UI_STR(BUILD_QUEUE_RUNNING_HELP);
    }
    nk_ui_text_role(ui, FLOW_ID_LEAD, lead, NK_UI_TYPE_BODY_S,
                    model->total > 0u && model->paused ? theme->warning : theme->muted);
    if (shown > 0u) {
        NkUiLayout rows = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(), 6.0f);
        NkUiStyle style = scr_flow_box_style(theme, theme->surface);
        rows.padding_top = rows.padding_bottom = 10.0f;
        rows.padding_left = rows.padding_right = 14.0f;
        if (nk_ui_begin_container(ui, FLOW_ID_ROWS, &rows, &style)) {
            for (size_t i = 0u; i < shown; ++i) {
                const PlayerUiQueueRow *row = &model->rows[i];
                NkUiLayout line = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(),
                                              NK_UI_SPACE_3);
                NkUiTextStyle name = nk_ui_type(NK_UI_TYPE_BODY_S, theme->paper);
                uint32_t small = NK_UI_BUTTON_SMALL | NK_UI_BUTTON_ROW | NK_UI_BUTTON_NOT_DEFAULT;
                float buttons = row->building ? 0.0f
                    : nk_ui_button_width(ui, NK_UI_STR(BUILD_QUEUE_MOVE_UP), small) +
                      nk_ui_button_width(ui, NK_UI_STR(BUILD_QUEUE_MOVE_DOWN), small) +
                      nk_ui_button_width(ui, NK_UI_STR(BUILD_QUEUE_REMOVE), small) + 3.0f * NK_UI_SPACE_3;
                const char *status = safe_text(row->status, NK_UI_STR(BUILD_QUEUE_STATUS_FALLBACK));
                NkUiTextStyle state = nk_ui_type(NK_UI_TYPE_LABEL_S, 0);
                float name_width = inner - 28.0f - buttons - ceilf(nk_ui_text_width(ui, status, &state))
                                   - 2 * NK_UI_SPACE_3;
                bool stack = name_width < 140 * nk_ui_text_scale(ui);
                if (stack) {
                    line = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(), NK_UI_SPACE_1);
                    name_width = inner - 28.0f;
                } else {
                    line.align_y = NK_UI_ALIGN_CENTER;
                }
                if (!nk_ui_begin_container(ui, (NkUiId)(FLOW_ID_ITEMS + (NkUiId)i), &line,
                                           NULL)) {
                    continue;
                }
                nk_ui_text(ui, (NkUiId)(FLOW_ID_ITEMS + 0x10u + (NkUiId)i),
                           nk_ui_text_clamp(ui, safe_text(row->title, NK_UI_STR(BUILD_QUEUE_GAME_FALLBACK)), &name,
                                            name_width, stack ? 2 : 1), &name);
                nk_ui_text_role(ui, (NkUiId)(FLOW_ID_ITEMS + 0x20u + (NkUiId)i), status,
                                NK_UI_TYPE_LABEL_S,
                                row->building ? theme->accent_dark : theme->muted);
                NkUiLayout actions = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_2);
                NkUiId tail = (NkUiId)(FLOW_ID_ITEMS + 0x30u + (NkUiId)i);
                if (!stack) nk_ui_spacer(ui, tail, sizing_grow(), sizing_fixed(1.0f));
                if (!row->building && (!stack || nk_ui_begin_container(ui, tail, &actions, NULL))) {
                    if (nk_ui_button(ui, (NkUiId)(PLAYER_UI_ID_QUEUE_UP_BASE + (NkUiId)i), NK_UI_STR(BUILD_QUEUE_MOVE_UP),
                                     small | (row->can_move_up ? 0u : NK_UI_BUTTON_DISABLED))) {
                        result = action(PLAYER_UI_ACTION_QUEUE, row->title_index,
                                        (PlayerUiPrimaryAction)PLAYER_UI_QUEUE_EARLIER);
                    }
                    if (nk_ui_button(ui, (NkUiId)(PLAYER_UI_ID_QUEUE_DOWN_BASE + (NkUiId)i),
                                     NK_UI_STR(BUILD_QUEUE_MOVE_DOWN),
                                     small | (row->can_move_down ? 0u : NK_UI_BUTTON_DISABLED))) {
                        result = action(PLAYER_UI_ACTION_QUEUE, row->title_index,
                                        (PlayerUiPrimaryAction)PLAYER_UI_QUEUE_LATER);
                    }
                    if (nk_ui_button(ui, (NkUiId)(PLAYER_UI_ID_QUEUE_REMOVE_BASE + (NkUiId)i),
                                     NK_UI_STR(BUILD_QUEUE_REMOVE), small)) {
                        result = action(PLAYER_UI_ACTION_QUEUE, row->title_index,
                                        (PlayerUiPrimaryAction)PLAYER_UI_QUEUE_REMOVE);
                    }
                    const char *game = safe_text(row->title, NK_UI_STR(BUILD_QUEUE_GAME_FALLBACK));
                    access_row(ui, (NkUiId)(PLAYER_UI_ID_QUEUE_UP_BASE + (NkUiId)i), game, NULL,
                               NK_UI_STR(BUILD_QUEUE_MOVE_UP));
                    access_row(ui, (NkUiId)(PLAYER_UI_ID_QUEUE_DOWN_BASE + (NkUiId)i), game, NULL,
                               NK_UI_STR(BUILD_QUEUE_MOVE_DOWN));
                    access_row(ui, (NkUiId)(PLAYER_UI_ID_QUEUE_REMOVE_BASE + (NkUiId)i), game, NULL,
                               NK_UI_STR(BUILD_QUEUE_REMOVE));
                    if (stack) nk_ui_end_container(ui);
                }
                nk_ui_end_container(ui);
            }
            nk_ui_end_container(ui);
        }
        if (model->total > shown) {
            (void)snprintf(text, sizeof(text), NK_UI_STR(BUILD_QUEUE_PAGE_FORMAT),
                           (unsigned long)(model->first_row + 1u),
                           (unsigned long)(model->first_row + shown),
                           (unsigned long)model->total);
            nk_ui_text_role(ui, FLOW_ID_TOTAL, text, NK_UI_TYPE_LABEL_S,
                            theme->muted);
        }
    }
    if (!pin || scr_flow_foot(ui)) {
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
        NkUiFlowRow flow;
        bool earlier = model->first_row > 0u;
        bool later = model->first_row + shown < model->total;
        row.padding_top = NK_UI_SPACE_1;
        if (nk_ui_flow_begin(ui, &flow, FLOW_ID_ACTIONS, &row, inner)) {
            if (model->total > 0u) {
                /* One button, so the focus stays on it: Pause, then Resume. */
                const char *label = stopped ? NK_UI_STR(BUILD_QUEUE_RESUME) : NK_UI_STR(BUILD_QUEUE_PAUSE);
                uint32_t look = NK_UI_BUTTON_NOT_DEFAULT | (stopped ? NK_UI_BUTTON_PRIMARY : 0u);
                nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, label, look));
                if (nk_ui_button(ui, PLAYER_UI_ID_QUEUE_PAUSE, label, look)) {
                    result = action(PLAYER_UI_ACTION_QUEUE, 0u,
                                    (PlayerUiPrimaryAction)(stopped ? PLAYER_UI_QUEUE_RESUME
                                                                    : PLAYER_UI_QUEUE_PAUSE));
                }
            }
            if (earlier || later) {
                uint32_t back = NK_UI_BUTTON_NOT_DEFAULT | (earlier ? 0u : NK_UI_BUTTON_DISABLED);
                uint32_t next = NK_UI_BUTTON_NOT_DEFAULT | (later ? 0u : NK_UI_BUTTON_DISABLED);
                nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, NK_UI_STR(BUILD_QUEUE_EARLIER), back));
                if (nk_ui_button(ui, PLAYER_UI_ID_QUEUE_PAGE_BACK, NK_UI_STR(BUILD_QUEUE_EARLIER), back)) {
                    result = action(PLAYER_UI_ACTION_QUEUE, 0u,
                                    (PlayerUiPrimaryAction)PLAYER_UI_QUEUE_PAGE_BACK);
                }
                nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, NK_UI_STR(BUILD_QUEUE_LATER), next));
                if (nk_ui_button(ui, PLAYER_UI_ID_QUEUE_PAGE_NEXT, NK_UI_STR(BUILD_QUEUE_LATER), next)) {
                    result = action(PLAYER_UI_ACTION_QUEUE, 0u,
                                    (PlayerUiPrimaryAction)PLAYER_UI_QUEUE_PAGE_NEXT);
                }
            }
            nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, NK_UI_STR(BUILD_BACK), 0u));
            if (nk_ui_button(ui, PLAYER_UI_ID_QUEUE_BACK, NK_UI_STR(BUILD_BACK), 0u)) {
                result = action(PLAYER_UI_ACTION_BACK, 0u, PLAYER_UI_PRIMARY_NONE);
            }
            nk_ui_flow_end(ui, &flow);
        }
        if (pin) nk_ui_end_container(ui);
    }
    /* The usual paused hint promises the next game, but Resume asks again first. */
    if (tools_cancelled) {
        scr_flow_end(ui, "", prompts, 3u);
        return result;
    }
    scr_flow_end(ui, !stopped ? NK_UI_STR(BUILD_QUEUE_FOOTER_RUNNING)
                     : model->held && model->building
                         ? NK_UI_STR(BUILD_QUEUE_FOOTER_ACTIVE_PAUSE)
                         : NK_UI_STR(BUILD_QUEUE_FOOTER_PAUSED),
                 prompts, 3u);
    return result;
}
