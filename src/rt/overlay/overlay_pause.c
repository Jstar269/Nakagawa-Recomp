/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* The pause menu and its controls page. The menu is one card: GAME PAUSED, the
   game's name, then RESUME (the default) over SETTINGS, CONTROLS, MARK A PROBLEM
   HERE where a problem report can list the mark (#3404), and QUIT TO LIBRARY, with
   VRAM VIEWER and PROFILE before QUIT in developer mode. Back resumes.
   In a window too short for that card at its full spacing (the default 960 x 544
   game window in developer mode, say) the menu is compact: tighter gaps, the
   game's name on one line, RESUME at the standard control height and the other
   entries at the small one. Only a window too short even for that (480 x 272)
   scrolls the card, with RESUME shown first and focused.
   In a room the game goes on behind the menu (model->running, #5853): the menu says so,
   RESUME is BACK TO GAME, and VRAM VIEWER is off with the reason.
   The controls page lists what drives each PSP control, read from the bindings the game
   is using. Its rows are read, not chosen: BACK stays in view under them, and up and down scroll
   a list taller than the card. */

#include "nk_overlay.h"
#include "nk_nickname.h"
#include "nk_ui_text.h"
#include "nk_ui_widgets.h"

#include <stdio.h>
#include <string.h>

#define MENU_ID(offset) NK_UI_ID(NK_UI_ID_SCREEN_OVERLAY, (offset))
#define MENU_ID_EYEBROW MENU_ID(0x001001u)
#define MENU_ID_TITLE MENU_ID(0x001002u)
#define MENU_ID_DISC MENU_ID(0x001003u)
#define MENU_ID_ACTIONS MENU_ID(0x001004u)
#define MENU_ID_HEAD MENU_ID(0x001005u)
#define MENU_ID_FOOT MENU_ID(0x001007u)
#define MENU_ID_ACE MENU_ID(0x001006u)      /* Ace Mode's caption */
#define MENU_ID_ACE_LINE MENU_ID(0x001040u) /* + line, below MENU_ACE_LINES: a caption on more than one */
#define MENU_ID_ACE_LINE_SPAN 0x20u
/* The most lines the caption takes, in a window with room for them: one id each. */
#define MENU_ACE_LINES ((int)MENU_ID_ACE_LINE_SPAN)

#define CONTROLS_ID(offset) NK_UI_ID(NK_UI_ID_SCREEN_OVERLAY, (offset))
#define CONTROLS_ID_EYEBROW CONTROLS_ID(0x003001u)
#define CONTROLS_ID_TITLE CONTROLS_ID(0x003002u)
#define CONTROLS_ID_TABLES CONTROLS_ID(0x003003u)
#define CONTROLS_ID_TABLE CONTROLS_ID(0x003010u)    /* + 0x100 per table */
#define CONTROLS_ID_TABLE_SPAN 0x200u
#define CONTROLS_ID_NOTE CONTROLS_ID(0x003004u)
#define CONTROLS_ID_FOOT CONTROLS_ID(0x003005u)

#ifdef NK_PORT_MENU
#define MENU_ID_BRAND MENU_ID(0x001008u)
#define MENU_ID_PORT_TITLE MENU_ID(0x00100Au)

static bool has_port(const NkOverlayModel *model) {
    return !model->running && model->pages && model->page_count && model->page_count <= NK_PORT_PAGES;
}
#endif

#define OVERLAY_DASH "\xE2\x80\x94"

static const char *nonempty(const char *text) {
    return text != NULL && text[0] != '\0' ? text : NULL;
}

/* How many lines Ace Mode's caption takes at `inner`: one when it fits there as
   it is, else its words as a list wrapped between its items (nk_ui_list_line). */
static int menu_ace_lines(NkUi *ui, const NkOverlayModel *model, float inner) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiTextStyle caption = nk_ui_type(NK_UI_TYPE_CAPTION, theme->muted);
    const char *words = nonempty(model->ace_caption);
    int lines;
    if (words == NULL) return 0;
    if (nk_ui_text_width(ui, words, &caption) <= inner) return 1;
    lines = nk_ui_list_line_count(ui, words, &caption, inner);
    return lines > MENU_ACE_LINES ? MENU_ACE_LINES : lines;
}

/* How tall the menu card lays out at its full spacing: the heading (with the
   game's name on as many lines as it takes, two at most, and the caption on
   `ace_lines`) over the entries, and `foot` (NULL for none), two lines at most, under them. */
static float menu_full_height(NkUi *ui, const NkOverlayModel *model, float inner, int ace_lines,
                              const char *foot) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiTextStyle eyebrow = nk_ui_type(NK_UI_TYPE_EYEBROW, theme->muted);
    NkUiTextStyle title = nk_ui_type(NK_UI_TYPE_TITLE, theme->paper);
    NkUiTextStyle data = nk_ui_type(NK_UI_TYPE_DATA, theme->muted);
    NkUiTextStyle caption = nk_ui_type(NK_UI_TYPE_CAPTION, theme->muted);
    const char *name = nonempty(model->title_name);
    float title_lines = name != NULL && nk_ui_text_width(ui, name, &title) > inner ? 2.0f : 1.0f;
    float head = nk_ui_line_height(ui, &eyebrow) + NK_UI_SPACE_1 +
                 title_lines * nk_ui_line_height(ui, &title);
    float entries = (model->developer ? 5.0f : 3.0f) + (model->can_mark ? 1.0f : 0.0f);
    const NkUiDialogSpace card = nk_ui_dialog_space(nk_overlay_card_room(model));
    if (model->cheat_count) entries++;
    if (model->invite) {
        entries++;
        head += (model->invite_home + (model->invite_name != NULL) + (model->invite_note != NULL)) *
                (NK_UI_SPACE_3 + nk_ui_type(NK_UI_TYPE_BODY_S, theme->paper).line_height);
    }
#ifdef NK_PORT_MENU
    if (has_port(model)) {
        entries++;
        head += NK_UI_SPACE_1 + nk_ui_line_height(ui, &eyebrow);
    }
#endif
    if (nonempty(model->disc_id) != NULL) head += NK_UI_SPACE_1 + nk_ui_line_height(ui, &data);
    if (foot != NULL) head += card.gap + 2.0f * nk_ui_type(NK_UI_TYPE_FOOTNOTE, 0u).line_height;
    if (ace_lines > 0) {
        head += NK_UI_SPACE_1 + (float)ace_lines * nk_ui_line_height(ui, &caption);
    }
    return card.top + card.bottom + head + card.gap + NK_UI_SPACE_2 +
           NK_UI_CONTROL_HEIGHT_LARGE + entries * (NK_UI_SPACE_3 + NK_UI_CONTROL_HEIGHT);
}

/* How many of the caption's lines a compact card has room for with the game's
   name and RESUME in view under them: the rest of the card may scroll, those two
   and the caption do not. At least one. */
static int menu_compact_ace_lines(NkUi *ui, const NkOverlayModel *model, float room) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiTextStyle eyebrow = nk_ui_type(NK_UI_TYPE_EYEBROW, theme->muted);
    NkUiTextStyle title = nk_ui_type(NK_UI_TYPE_TITLE, theme->paper);
    NkUiTextStyle data = nk_ui_type(NK_UI_TYPE_DATA, theme->muted);
    NkUiTextStyle caption = nk_ui_type(NK_UI_TYPE_CAPTION, theme->muted);
    const NkUiDialogSpace card = nk_ui_dialog_space(room);
    float line = nk_ui_line_height(ui, &caption);
    float rest = card.top + card.bottom + nk_ui_line_height(ui, &eyebrow) +
                 nk_ui_line_height(ui, &title) + card.gap + NK_UI_CONTROL_HEIGHT;
    int lines;
    if (nonempty(model->disc_id) != NULL) rest += nk_ui_line_height(ui, &data);
    lines = line > 0.0f && room > rest ? (int)((room - rest) / line) : 0;
    return lines > 1 ? lines : 1;
}

NkOverlayAction nk_overlay_page_menu(NkUi *ui, NkOverlayState *state, const NkOverlayModel *model) {
    const NkUiPromptItem prompts[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(OVERLAY_PROMPT_MOVE)},
        {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(OVERLAY_PROMPT_SELECT)},
        {NK_UI_PROMPT_ACT_BACK, NK_OVERLAY_STR(model, OVERLAY_PROMPT_RESUME)}
    };
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkOverlayAction result = nk_overlay_action(NK_OVERLAY_ACT_NONE, 0);
    /* Said in the prompt bar, or where that has no room for it, at the end of the card. */
    const char *hint = model->running ? NK_UI_STR(OVERLAY_MENU_HINT_RUNNING) : "";
    const char *foot = nk_ui_prompt_bar_hint_fits(ui, hint, prompts, sizeof(prompts) / sizeof(prompts[0]))
                           ? NULL : hint;
    float inner = nk_overlay_page_begin(ui, model, 480.0f);
    bool compact;
    uint32_t entry_size;
    int ace_lines;
    if (inner <= 0.0f) return result;
    ace_lines = menu_ace_lines(ui, model, inner);
    compact = menu_full_height(ui, model, inner, ace_lines, foot) > nk_overlay_card_room(model);
    if (compact) {
        int room = menu_compact_ace_lines(ui, model, nk_overlay_card_room(model));
        if (ace_lines > room) ace_lines = room;
    }
    entry_size = compact ? NK_UI_BUTTON_SMALL : 0u;
    {
        NkUiLayout head = nk_overlay_layout(NK_UI_LAYOUT_COLUMN, nk_overlay_grow(),
                                            nk_overlay_fit(), compact ? 0.0f : NK_UI_SPACE_1);
        if (nk_ui_begin_container(ui, MENU_ID_HEAD, &head, NULL)) {
#ifdef NK_PORT_MENU
            if (has_port(model)) nk_ui_eyebrow(ui, MENU_ID_BRAND, NK_UI_STR(SHARED_LAUNCHER_WORDMARK));
#endif
            nk_ui_eyebrow(ui, MENU_ID_EYEBROW, NK_OVERLAY_STR(model, OVERLAY_MENU_EYEBROW));
            if (nonempty(model->title_name) != NULL) {
                NkUiTextStyle title = nk_ui_type(NK_UI_TYPE_TITLE, theme->paper);
                title.wrap = true;
                nk_ui_text(ui, MENU_ID_TITLE,
                           nk_ui_text_clamp(ui, model->title_name, &title, inner,
                                            compact ? 1 : 2),
                           &title);
            } else {
                nk_ui_text_role(ui, MENU_ID_TITLE, NK_OVERLAY_STR(model, OVERLAY_MENU_TITLE_UNNAMED),
                                NK_UI_TYPE_TITLE, theme->paper);
            }
            if (nonempty(model->disc_id) != NULL) {
                nk_ui_text_role(ui, MENU_ID_DISC, model->disc_id, NK_UI_TYPE_DATA, theme->muted);
            }
            /* Enhanced or Ace is on for this run: its name and what it does. Nothing when Authentic.
               Words too long for one line are a list on as many lines as it takes; a card
               short of room for them counts the rest on its last line ("and N more"). */
            if (nonempty(model->ace_caption) != NULL) {
                NkUiTextStyle caption = nk_ui_type(NK_UI_TYPE_CAPTION, theme->muted);
                NkUiLayout lines = nk_overlay_layout(NK_UI_LAYOUT_COLUMN, nk_overlay_grow(),
                                                     nk_overlay_fit(), 0.0f);
                if (nk_ui_text_width(ui, model->ace_caption, &caption) <= inner) {
                    nk_ui_text(ui, MENU_ID_ACE,
                               nk_ui_text_clamp(ui, model->ace_caption, &caption, inner, 1), &caption);
                } else if (nk_ui_begin_container(ui, MENU_ID_ACE, &lines, NULL)) {
                    const char *rest = model->ace_caption;
                    caption.wrap = false;
                    for (int line = 0; line < ace_lines && rest[0] != '\0'; ++line) {
                        nk_ui_text(ui, MENU_ID_ACE_LINE + (NkUiId)line,
                                   nk_ui_list_line(ui, &rest, &caption, inner, line + 1 == ace_lines),
                                   &caption);
                    }
                    nk_ui_end_container(ui);
                }
            }
            nk_ui_end_container(ui);
        }
    }
    {
        NkUiLayout column = nk_overlay_layout(NK_UI_LAYOUT_COLUMN, nk_overlay_grow(),
                                              nk_overlay_fit(),
                                              compact ? NK_UI_SPACE_2 : NK_UI_SPACE_3);
        column.padding_top = compact ? 0.0f : NK_UI_SPACE_2;
        if (nk_ui_begin_container(ui, MENU_ID_ACTIONS, &column, NULL)) {
            if (nk_ui_button(ui, NK_OVERLAY_ID_RESUME, NK_OVERLAY_STR(model, OVERLAY_BUTTON_RESUME),
                             NK_UI_BUTTON_PRIMARY | NK_UI_BUTTON_GROW |
                                 (compact ? 0u : NK_UI_BUTTON_LARGE))) {
                result = nk_overlay_action(NK_OVERLAY_ACT_RESUME, 0);
            }
            if (nk_ui_button(ui, NK_OVERLAY_ID_SETTINGS, NK_UI_STR(OVERLAY_MENU_SETTINGS),
                             NK_UI_BUTTON_GROW | entry_size)) {
                nk_overlay_go(state, NK_OVERLAY_SCREEN_SETTINGS, 0u);
            }
            if (nk_ui_button(ui, NK_OVERLAY_ID_CONTROLS, NK_UI_STR(OVERLAY_MENU_CONTROLS),
                             NK_UI_BUTTON_GROW | entry_size)) {
                nk_overlay_go(state, NK_OVERLAY_SCREEN_CONTROLS, 0u);
            }
            if (!model->running && model->cheat_count && nk_ui_button(ui, NK_OVERLAY_ID_CHEATS, NK_UI_STR(TITLE_CHEATS),
                                                    NK_UI_BUTTON_GROW | entry_size)) {
                nk_overlay_go(state, NK_OVERLAY_SCREEN_CHEATS, 0u);
            }
            if (model->invite) {
                if (model->invite_name) {
                    char name[NK_NICKNAME_MAX_BYTES + sizeof(NK_UI_STR(INVITE_NAME))];
                    snprintf(name, sizeof(name), NK_UI_STR(INVITE_NAME), model->invite_name);
                    NkUiTextStyle style = nk_ui_type(NK_UI_TYPE_BODY_S, theme->paper);
                    nk_ui_text(ui, NK_OVERLAY_ID(0x00010Cu), nk_ui_text_break(ui, name, &style, inner), &style);
                }
                if (model->invite_home)
                    nk_ui_text_role(ui, NK_OVERLAY_ID(0x000109u), NK_UI_STR(INVITE_HOME),
                                    NK_UI_TYPE_BODY_S, nk_ui_theme(ui)->warning);
                if (nk_ui_button(ui, NK_OVERLAY_ID(0x00010Au), NK_UI_STR(INVITE_COPY),
                                 NK_UI_BUTTON_GROW | entry_size))
                    result = nk_overlay_action(NK_OVERLAY_ACT_COPY_INVITE, 0);
                if (model->invite_note)
                    nk_ui_text_role(ui, NK_OVERLAY_ID(0x00010Bu), model->invite_note,
                                    NK_UI_TYPE_BODY_S, nk_ui_theme(ui)->paper);
            }
            if (model->can_mark && nk_ui_button(ui, NK_OVERLAY_ID_MARK, NK_UI_STR(OVERLAY_MENU_MARK),
                                                NK_UI_BUTTON_GROW | entry_size)) {
                state->marked = false;
                nk_overlay_go(state, NK_OVERLAY_SCREEN_MARK, 0u);
            }
            if (model->developer && nk_ui_button(ui, NK_OVERLAY_ID_VRAM,
                                                 NK_OVERLAY_STR(model, OVERLAY_MENU_VRAM),
                                                 NK_UI_BUTTON_GROW | entry_size |
                                                     (model->running ? NK_UI_BUTTON_DISABLED : 0u))) {
                nk_overlay_go(state, NK_OVERLAY_SCREEN_VRAM, 0u);
            }
            if (model->developer && nk_ui_button(ui, NK_OVERLAY_ID_PROFILE, NK_UI_STR(OVERLAY_MENU_PROFILE),
                                                 NK_UI_BUTTON_GROW | entry_size)) {
                nk_overlay_go(state, NK_OVERLAY_SCREEN_PROFILE, 0u);
            }
#ifdef NK_PORT_MENU
            if (has_port(model)) {
                char name[NK_PORT_NAME + sizeof NK_UI_STR(OVERLAY_MENU_PORT)];
                snprintf(name, sizeof name, NK_UI_STR(OVERLAY_MENU_PORT), model->pages[0].name);
                if (nk_ui_button(ui, NK_OVERLAY_ID_PORT, nk_ui_frame_text(ui, name),
                                 NK_UI_BUTTON_GROW | entry_size))
                    nk_overlay_go(state, NK_OVERLAY_SCREEN_PORT_LIST, 0u);
            }
#endif
            if (nk_ui_button(ui, NK_OVERLAY_ID_QUIT, NK_UI_STR(OVERLAY_MENU_QUIT),
                             NK_UI_BUTTON_GROW | entry_size)) {
                nk_overlay_go(state, NK_OVERLAY_SCREEN_QUIT, 0u);
            }
            nk_ui_end_container(ui);
        }
    }
    if (foot != NULL) nk_ui_text_role(ui, MENU_ID_FOOT, foot, NK_UI_TYPE_FOOTNOTE, theme->muted);
    if (result.kind == NK_OVERLAY_ACT_NONE && nk_ui_take_event(ui, NK_UI_EV_BACK, NULL)) {
        result = nk_overlay_action(NK_OVERLAY_ACT_RESUME, 0);
    }
    nk_overlay_page_end(ui, foot == NULL ? hint : "", prompts, sizeof(prompts) / sizeof(prompts[0]));
    return result;
}

#ifdef NK_PORT_MENU
static uint32_t port_colour(const NkUiTheme *theme, NkPortColour name) {
    return name == NK_PORT_MUTED ? theme->muted : name == NK_PORT_ACCENT ? theme->accent_dark : theme->paper;
}

static void port_row(NkUi *ui, const NkPortRow *row, unsigned index, uint32_t colour,
                     NkOverlayAction *result) {
    NkUiId id = NK_OVERLAY_ID_PORT_ROW + index % NK_PORT_ROWS;
    NkUiTextStyle label = nk_ui_type(NK_UI_TYPE_BODY, colour);
    label.wrap = true;
    if (row->kind == NK_PORT_TEXT) {
        nk_ui_text(ui, id, row->label, &label);
        return;
    }
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiLayout layout = nk_overlay_layout(NK_UI_LAYOUT_ROW, nk_overlay_grow(), nk_overlay_fit(),
                                          NK_UI_SPACE_3);
    layout.align_y = NK_UI_ALIGN_CENTER;
    layout.padding_left = layout.padding_right = NK_UI_SPACE_3;
    layout.padding_top = layout.padding_bottom = NK_UI_SPACE_1;
    layout.height.min = NK_UI_CONTROL_HEIGHT;
    bool focused = nk_ui_button_focused(ui, id);
    if (nk_overlay_row_open(ui, id, &layout)) {
        label.rgba = theme->paper;
        nk_ui_text(ui, nk_ui_child_id(id, 1), row->label, &label);
        if (row->kind == NK_PORT_TOGGLE) {
            nk_ui_toggle_content(ui, id, NULL, row->value != 0, false);
        } else if (row->kind != NK_PORT_ACTION) {
            char number[sizeof "-2147483648"];
            snprintf(number, sizeof number, "%d", row->value);
            const char *value = row->kind == NK_PORT_CHOICE ? row->choices[row->value]
                                                            : nk_ui_frame_text(ui, number);
            nk_ui_text(ui, nk_ui_child_id(id, 2), value, &label);
        }
        nk_ui_end_container(ui);
    }
    NkUiNavDir dir = NK_UI_DIR_NONE;
    NkOverlayRowInput input = nk_overlay_row_input(ui, id, focused, &dir);
    if (input == NK_OVERLAY_ROW_ACTIVATE)
        *result = nk_overlay_action(NK_OVERLAY_ACT_PORT, (int)index);
    else if (input == NK_OVERLAY_ROW_STEP && row->kind != NK_PORT_ACTION &&
             (dir == NK_UI_DIR_LEFT || dir == NK_UI_DIR_RIGHT))
        *result = nk_overlay_action(dir == NK_UI_DIR_LEFT ? NK_OVERLAY_ACT_PORT_LEFT :
                                                          NK_OVERLAY_ACT_PORT_RIGHT, (int)index);
}

NkOverlayAction nk_overlay_page_port(NkUi *ui, NkOverlayState *state, const NkOverlayModel *model) {
    const bool list = state->screen == NK_OVERLAY_SCREEN_PORT_LIST;
    const NkUiPromptItem prompts[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(OVERLAY_PROMPT_MOVE)},
        {NK_UI_PROMPT_ACT_CONFIRM, list ? NK_UI_STR(OVERLAY_PROMPT_SELECT) : NK_UI_STR(OVERLAY_PROMPT_CHANGE)},
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(OVERLAY_PROMPT_BACK)}
    };
    NkOverlayAction result = nk_overlay_action(NK_OVERLAY_ACT_NONE, 0);
    if (!has_port(model) || state->port_page >= model->page_count) {
        nk_overlay_go(state, NK_OVERLAY_SCREEN_MENU, 0u);
        return nk_overlay_page_menu(ui, state, model);
    }
    if (nk_overlay_page_begin(ui, model, 640.0f) <= 0.0f) return result;
    const NkPortPage *p = &model->pages[state->port_page];
    const NkUiTheme *theme = nk_ui_theme(ui);
    if (list) {
        nk_ui_eyebrow(ui, MENU_ID_BRAND, NK_UI_STR(SHARED_LAUNCHER_WORDMARK));
        nk_ui_text_role(ui, MENU_ID_PORT_TITLE, p->name, NK_UI_TYPE_TITLE, theme->paper);
        for (unsigned i = 0; i < model->page_count; ++i) {
            if (nk_ui_button(ui, NK_OVERLAY_ID_PORT_PAGE + i, model->pages[i].title, NK_UI_BUTTON_GROW)) {
                state->port_page = i;
                nk_overlay_go(state, NK_OVERLAY_SCREEN_PORT, 0u);
            }
        }
    } else {
        nk_overlay_eyebrow(ui, MENU_ID_BRAND, NK_UI_STR(SHARED_LAUNCHER_WORDMARK), p->name, theme->muted);
        NkUiTextStyle title = nk_ui_type(NK_UI_TYPE_TITLE, port_colour(theme, p->heading));
        title.wrap = true;
        nk_ui_text(ui, MENU_ID_PORT_TITLE, p->title, &title);
        for (unsigned i = 0; i < p->count; ++i)
            port_row(ui, &p->rows[i], state->port_page * NK_PORT_ROWS + i, port_colour(theme, p->text), &result);
    }
    if (nk_ui_button(ui, list ? NK_OVERLAY_ID_PORT_INDEX_BACK : NK_OVERLAY_ID_PORT_BACK,
                     NK_UI_STR(OVERLAY_BUTTON_BACK), 0u) ||
        nk_ui_take_event(ui, NK_UI_EV_BACK, NULL)) {
        if (list) nk_overlay_go(state, NK_OVERLAY_SCREEN_MENU, NK_OVERLAY_ID_PORT);
        else nk_overlay_go(state, NK_OVERLAY_SCREEN_PORT_LIST, NK_OVERLAY_ID_PORT_PAGE + state->port_page);
    }
    nk_overlay_page_end(ui, "", prompts, sizeof prompts / sizeof prompts[0]);
    return result;
}
#endif

/* The PSP column's width and the gap between a controls row's cells. */
#define CONTROLS_PSP_WIDTH 96.0f
#define CONTROLS_CELL_GAP NK_UI_SPACE_3

/* The least a binding's cell has with two tables side by side: a pad's longest names in one
   line. A card without that much shows one table, and scrolls (#6056). */
#define CONTROLS_CELL_MIN_WIDTH 120.0f

/* How wide the keyboard and controller cells are: they share what the PSP column leaves. */
static float controls_cell_width(float table_width) {
    return (table_width - CONTROLS_PSP_WIDTH - 2.0f * CONTROLS_CELL_GAP) / 2.0f;
}

/* One mapping table `table_width` px wide: a header row and one row per control,
   hairlines between. A binding longer than its cell goes on in the next line, so every one can be
   read; its row grows with it. */
static void controls_table(NkUi *ui, NkUiId id, const NkOverlayControlRow *rows, size_t count,
                           float row_height, float table_width) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiLayout table = nk_overlay_layout(NK_UI_LAYOUT_COLUMN, nk_overlay_grow(), nk_overlay_fit(),
                                         0.0f);
    float cell_width = controls_cell_width(table_width);
    static const char *const heads[3] = {
        NK_UI_STR(OVERLAY_CONTROLS_HEAD_PSP), NK_UI_STR(OVERLAY_CONTROLS_HEAD_KEYBOARD),
        NK_UI_STR(OVERLAY_CONTROLS_HEAD_CONTROLLER)
    };
    size_t i;
    if (!nk_ui_begin_container(ui, id, &table, NULL)) return;
    for (i = 0; i <= count; ++i) {
        NkUiId row_id = (NkUiId)(id + 1u + (NkUiId)i * 8u);
        NkUiLayout row = nk_overlay_layout(NK_UI_LAYOUT_ROW, nk_overlay_grow(),
                                           i == 0u ? nk_overlay_fixed(30.0f) : nk_overlay_fit(),
                                           CONTROLS_CELL_GAP);
        const char *cells[3];
        int c;
        row.align_y = NK_UI_ALIGN_CENTER;
        if (i > 0u) row.height.min = row_height;
        if (i == 0u) {
            cells[0] = heads[0];
            cells[1] = heads[1];
            cells[2] = heads[2];
        } else {
            const NkOverlayControlRow *r = &rows[i - 1u];
            cells[0] = nonempty(r->psp) != NULL ? r->psp : OVERLAY_DASH;
            cells[1] = nonempty(r->keyboard) != NULL ? r->keyboard : OVERLAY_DASH;
            cells[2] = nonempty(r->controller) != NULL ? r->controller : OVERLAY_DASH;
            nk_ui_divider(ui, (NkUiId)(row_id + 7u), true);
        }
        if (!nk_ui_begin_container(ui, row_id, &row, NULL)) continue;
        for (c = 0; c < 3; ++c) {
            NkUiLayout cell = nk_overlay_layout(NK_UI_LAYOUT_ROW,
                                                nk_overlay_fixed(c == 0 ? CONTROLS_PSP_WIDTH
                                                                        : cell_width),
                                                nk_overlay_fit(), 0.0f);
            if (!nk_ui_begin_container(ui, (NkUiId)(row_id + 1u + (NkUiId)c), &cell, NULL)) {
                continue;
            }
            if (i == 0u) {
                nk_ui_eyebrow(ui, (NkUiId)(row_id + 4u + (NkUiId)c), cells[c]);
            } else if (c == 0) {
                nk_ui_text_role(ui, (NkUiId)(row_id + 4u), cells[0], NK_UI_TYPE_BODY_S,
                                theme->paper);
            } else {
                NkUiTextStyle data = nk_ui_type(NK_UI_TYPE_DATA,
                                                c == 1 ? theme->muted : theme->paper);
                data.wrap = true;
                nk_ui_text(ui, (NkUiId)(row_id + 4u + (NkUiId)c), cells[c], &data);
            }
            nk_ui_end_container(ui);
        }
        nk_ui_end_container(ui);
    }
    nk_ui_end_container(ui);
}

NkOverlayAction nk_overlay_page_controls(NkUi *ui, NkOverlayState *state,
                                         const NkOverlayModel *model) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    const bool tight = nk_overlay_card_room(model) < NK_UI_DIALOG_TIGHT_BELOW;
    NkOverlayAction result = nk_overlay_action(NK_OVERLAY_ACT_NONE, 0);
    float height = model->logical_height > 80.0f ? model->logical_height : 800.0f;
    size_t count = model->controls != NULL ? model->control_count : 0u;
    /* Short windows put the list in two tables side by side so the card fits, where both have
       room. */
    bool split = height < 720.0f && count > 6u &&
                 controls_cell_width((nk_overlay_page_width(model, 880.0f) - NK_UI_SPACE_6) / 2.0f) >=
                     CONTROLS_CELL_MIN_WIDTH;
    float row_height = tight ? 26.0f : height < 720.0f ? 34.0f : 38.0f;
    bool back = false;
    float inner;
    if (count > NK_OVERLAY_MAX_CONTROL_ROWS) count = NK_OVERLAY_MAX_CONTROL_ROWS;
    inner = nk_overlay_page_begin_footed(ui, model, split ? 880.0f : 640.0f);
    if (inner <= 0.0f) return result;
    nk_ui_eyebrow(ui, CONTROLS_ID_EYEBROW, NK_OVERLAY_STR(model, OVERLAY_CONTROLS_EYEBROW));
    /* The line above names the page too: a tight card gives the title's room to the list. */
    if (!tight) {
        nk_ui_text_role(ui, CONTROLS_ID_TITLE, NK_UI_STR(OVERLAY_CONTROLS_TITLE), NK_UI_TYPE_TITLE,
                        theme->paper);
    }
    if (count == 0u) {
        nk_ui_text_role(ui, CONTROLS_ID_NOTE, NK_UI_STR(OVERLAY_CONTROLS_NONE),
                        NK_UI_TYPE_BODY, theme->muted);
    } else if (split) {
        NkUiLayout tables = nk_overlay_layout(NK_UI_LAYOUT_ROW, nk_overlay_grow(),
                                              nk_overlay_fit(), NK_UI_SPACE_6);
        size_t first = (count + 1u) / 2u;
        if (nk_ui_begin_container(ui, CONTROLS_ID_TABLES, &tables, NULL)) {
            float half = (inner - NK_UI_SPACE_6) / 2.0f;
            controls_table(ui, CONTROLS_ID_TABLE, model->controls, first, row_height, half);
            controls_table(ui, CONTROLS_ID_TABLE + 0x100u, model->controls + first,
                           count - first, row_height, half);
            nk_ui_end_container(ui);
        }
    } else {
        controls_table(ui, CONTROLS_ID_TABLE, model->controls, count, row_height, inner);
    }
    {
        NkUiTextStyle foot = nk_ui_type(NK_UI_TYPE_FOOTNOTE, theme->muted);
        foot.wrap = true;
        nk_ui_text(ui, CONTROLS_ID_FOOT, NK_UI_STR(OVERLAY_CONTROLS_FOOT), &foot);
    }
    if (nk_overlay_page_foot(ui, model)) {
        back = nk_ui_button(ui, NK_OVERLAY_ID_CONTROLS_BACK, NK_UI_STR(OVERLAY_BUTTON_BACK), 0u);
        nk_ui_end_container(ui);
    }
    if (back || nk_ui_take_event(ui, NK_UI_EV_BACK, NULL)) {
        nk_overlay_go(state, NK_OVERLAY_SCREEN_MENU, NK_OVERLAY_ID_CONTROLS);
    }
    nk_overlay_page_end_read(ui);
    return result;
}

/* One entry at a time leaves room for the whole refusal on a small screen. */
NkOverlayAction nk_overlay_page_cheats(NkUi *ui, NkOverlayState *state, const NkOverlayModel *model) {
    const NkUiPromptItem prompts[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(OVERLAY_PROMPT_MOVE)},
        {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(OVERLAY_PROMPT_SELECT)},
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(OVERLAY_PROMPT_BACK)}
    };
    NkOverlayAction result = nk_overlay_action(NK_OVERLAY_ACT_NONE, 0);
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiTextStyle body = nk_ui_type(NK_UI_TYPE_BODY_S, theme->paper);
    size_t i = state->cheat_index;
    NkCheatInfo row;
    char text[384];
    float width;
    if (model->running || i >= model->cheat_count || !model->cheat_info(i, &row)) {
        nk_overlay_go(state, NK_OVERLAY_SCREEN_MENU, 0u);
        return nk_overlay_page_menu(ui, state, model);
    }
    width = nk_overlay_page_begin(ui, model, 640.0f);
    if (width <= 0) return result;
    body.wrap = true;
    snprintf(text, sizeof(text), NK_UI_STR(OVERLAY_CHEATS_PAGE_FORMAT),
             (unsigned long)i + 1, (unsigned long)model->cheat_count);
    nk_ui_eyebrow(ui, MENU_ID(0x001201u), text);
    nk_ui_text(ui, MENU_ID(0x001202u), nk_ui_text_break(ui, row.name, &body, width), &body);
    if (row.refused_line || row.held) {
        body.rgba = theme->warning;
        if (row.refused_line)
            snprintf(text, sizeof(text), NK_UI_STR(ADAPTER_CHEATS_ROW_REASON_FORMAT),
                     (unsigned long)row.refused_line, row.reason);
        else   /* a hold's cause is a sentence of its own ("its pointer leads to ...") */
            snprintf(text, sizeof(text), NK_UI_STR(OVERLAY_CHEATS_HELD_FORMAT),
                     (unsigned long)row.held_line, row.reason);
        nk_ui_text(ui, MENU_ID(0x001203u), nk_ui_text_break(ui, text, &body, width), &body);
    }
    unsigned flags = NK_UI_BUTTON_GROW | NK_UI_BUTTON_SMALL;
    if (row.refused_line && !row.over_frame_limit) {
        nk_ui_text_role(ui, MENU_ID(0x001204u), NK_UI_STR(ADAPTER_CHEATS_ROW_CANNOT_RUN),
                        NK_UI_TYPE_DATA, theme->warning);
    } else if (nk_ui_button(ui, MENU_ID(0x001205u), row.state == NK_CHEAT_OFF ?
                            NK_UI_STR(REMOVE_CHEATS_TURN_ON) : NK_UI_STR(REMOVE_CHEATS_TURN_OFF), flags)) {
        result = nk_overlay_action(NK_OVERLAY_ACT_TOGGLE_CHEAT, (int)i);
    }
    if (i + 1 < model->cheat_count &&
        nk_ui_button(ui, MENU_ID(0x001206u), NK_UI_STR(REMOVE_CHEATS_NEXT), flags))
        state->cheat_index++;
    if (i && nk_ui_button(ui, MENU_ID(0x001207u), NK_UI_STR(REMOVE_CHEATS_PREVIOUS), flags))
        state->cheat_index--;
    if (state->cheat_index != i) state->turned = true;
    if (nk_ui_button(ui, MENU_ID(0x001208u), NK_UI_STR(OVERLAY_BUTTON_BACK), flags) ||
        nk_ui_take_event(ui, NK_UI_EV_BACK, NULL))
        nk_overlay_go(state, NK_OVERLAY_SCREEN_MENU, NK_OVERLAY_ID_CHEATS);
    nk_overlay_page_end(ui, "", prompts, sizeof(prompts) / sizeof(prompts[0]));
    return result;
}
