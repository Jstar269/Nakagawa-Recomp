/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* The in-game overlay's page state and the frame every page shares: no top bar
   and no waves (the frozen game frame under the scrim is the background, or the
   running game's picture under the scrim drawn here), one centred card, and the
   prompt bar along the bottom. */

#include "nk_overlay.h"
#include "nk_ui_text.h"
#include "nk_ui_widgets.h"

#include <string.h>

#define OVERLAY_ID(offset) NK_UI_ID(NK_UI_ID_SCREEN_OVERLAY, (offset))
#define OVERLAY_ID_ROOT OVERLAY_ID(0x000001u)
#define OVERLAY_ID_BODY OVERLAY_ID(0x000002u)
#define OVERLAY_ID_CARD OVERLAY_ID(0x000003u)
#define OVERLAY_ID_PROMPTS OVERLAY_ID(0x000004u)
#define OVERLAY_ID_CARD_BODY OVERLAY_ID(0x000005u) /* what scrolls in a card with a foot */
#define OVERLAY_ID_CARD_FOOT OVERLAY_ID(0x000006u)

/* What one up or down move scrolls a page by: a notch of the wheel. */
#define OVERLAY_MOVE_SCROLL 48.0f

void nk_overlay_open(NkOverlayState *state, NkOverlayOpenReason reason) {
    if (state == NULL) return;
    memset(state, 0, sizeof(*state));
    state->open = true;
    state->turned = true;
    state->screen = reason == NK_OVERLAY_OPEN_PAD_LOST ? NK_OVERLAY_SCREEN_PAD_LOST
                                                       : NK_OVERLAY_SCREEN_MENU;
}

void nk_overlay_close(NkOverlayState *state) {
    if (state == NULL) return;
    memset(state, 0, sizeof(*state));
}

const char *nk_overlay_scaling_label(int scaling) {
    switch (scaling) {
    case NK_OVERLAY_SCALING_INTEGER: return NK_UI_STR(OVERLAY_SCALING_INTEGER);
    case NK_OVERLAY_SCALING_SMOOTH: return NK_UI_STR(OVERLAY_SCALING_SMOOTH);
    default: return NK_UI_STR(OVERLAY_SCALING_SHARP);
    }
}

void nk_overlay_go(NkOverlayState *state, NkOverlayScreen screen, NkUiId focus) {
    state->screen = screen;
    state->restore_focus = focus;
    state->turned = true;
}

NkOverlayAction nk_overlay_action(NkOverlayActionKind kind, int value) {
    NkOverlayAction action;
    action.kind = kind;
    action.value = value;
    return action;
}

NkUiSizing nk_overlay_grow(void) {
    NkUiSizing sizing = {NK_UI_SIZE_GROW, 0.0f, 0.0f, 0.0f};
    return sizing;
}

NkUiSizing nk_overlay_fit(void) {
    NkUiSizing sizing = {NK_UI_SIZE_FIT, 0.0f, 0.0f, 0.0f};
    return sizing;
}

NkUiSizing nk_overlay_fixed(float value) {
    NkUiSizing sizing = {NK_UI_SIZE_FIXED, value, 0.0f, 0.0f};
    return sizing;
}

NkUiLayout nk_overlay_layout(NkUiLayoutDirection direction, NkUiSizing width,
                             NkUiSizing height, float gap) {
    NkUiLayout layout;
    memset(&layout, 0, sizeof(layout));
    layout.width = width;
    layout.height = height;
    layout.direction = direction;
    layout.gap = gap;
    return layout;
}

float nk_overlay_card_room(const NkOverlayModel *model) {
    float height = model->logical_height > 80.0f ? model->logical_height : 800.0f;
    float room = height - NK_UI_PROMPT_BAR_HEIGHT - 2.0f * NK_UI_SPACE_4;
    return room > 1.0f ? room : 1.0f;
}

/* The page's scroll container: a card scrolls whole, one with a foot its body. */
static bool page_scroller(const NkUi *ui, NkUiId *id, NkUiScrollState *scroll) {
    static const NkUiId scrollers[] = {OVERLAY_ID_CARD_BODY, OVERLAY_ID_CARD};
    for (size_t i = 0u; i < sizeof(scrollers) / sizeof(scrollers[0]); ++i) {
        if (nk_ui_scroll_state(ui, scrollers[i], scroll) && scroll->max_offset > 0.5f) {
            *id = scrollers[i];
            return true;
        }
    }
    return false;
}

/* Before the page is drawn, so this frame shows it where it scrolled to. */
static void page_scroll(NkUi *ui, bool turned) {
    NkUiNavDir dir = nk_ui_move_ended(ui);
    NkUiId id;
    NkUiScrollState scroll;
    float offset;
    if (turned) {
        /* Every page is one card, so the last page's scroll would carry over (#6056). */
        nk_ui_scroll_to(ui, OVERLAY_ID_CARD_BODY, 0.0f);
        nk_ui_scroll_to(ui, OVERLAY_ID_CARD, 0.0f);
        return;
    }
    if (dir == NK_UI_DIR_NONE || !page_scroller(ui, &id, &scroll)) return;
    offset = scroll.offset + (dir == NK_UI_DIR_DOWN ? OVERLAY_MOVE_SCROLL : -OVERLAY_MOVE_SCROLL);
    if (offset > scroll.max_offset) offset = scroll.max_offset;
    if (offset < 0.0f) offset = 0.0f;
    nk_ui_scroll_to(ui, id, offset);
}

float nk_overlay_page_width(const NkOverlayModel *model, float card_width) {
    const float pad = NK_UI_DIALOG_PAD_LEFT + NK_UI_DIALOG_PAD_RIGHT;
    float width = model->logical_width > 80.0f ? model->logical_width : 1280.0f;
    float card = width - 2.0f * NK_UI_GUTTER_NARROW;
    if (card > card_width) card = card_width;
    /* An open page's inner width must stay positive: a page reads 0 or less as "nothing was
       opened" and would leave its containers open. A window just past the 80 px floor keeps a
       card one inner pixel wide instead. */
    return card > pad + 1.0f ? card - pad : 1.0f;
}

static float page_begin(NkUi *ui, const NkOverlayModel *model, float card_width, bool footed) {
    const float inner = nk_overlay_page_width(model, card_width);
    const float card = inner + NK_UI_DIALOG_PAD_LEFT + NK_UI_DIALOG_PAD_RIGHT;
    NkUiLayout layout = nk_overlay_layout(NK_UI_LAYOUT_COLUMN, nk_overlay_grow(),
                                          nk_overlay_grow(), 0.0f);
    NkUiStyle scrim;
    memset(&scrim, 0, sizeof(scrim));
    scrim.fill_rgba = nk_ui_theme(ui)->scrim;
    if (!nk_ui_begin_container(ui, OVERLAY_ID_ROOT, &layout, model->running ? &scrim : NULL)) {
        return 0.0f;
    }
    layout = nk_overlay_layout(NK_UI_LAYOUT_ROW, nk_overlay_grow(), nk_overlay_grow(), 0.0f);
    layout.align_x = NK_UI_ALIGN_CENTER;
    layout.align_y = NK_UI_ALIGN_CENTER;
    layout.padding_left = layout.padding_right = NK_UI_GUTTER_NARROW;
    layout.padding_top = layout.padding_bottom = NK_UI_SPACE_4;
    if (!nk_ui_begin_container(ui, OVERLAY_ID_BODY, &layout, NULL)) {
        nk_ui_end_container(ui);
        return 0.0f;
    }
    /* Scrolling is the last resort: a page that fits its room does not move. */
    if (!(footed ? nk_ui_dialog_begin_footed(ui, OVERLAY_ID_CARD, OVERLAY_ID_CARD_BODY, card,
                                             nk_overlay_card_room(model))
                 : nk_ui_dialog_begin_scroll(ui, OVERLAY_ID_CARD, card,
                                             nk_overlay_card_room(model)))) {
        nk_ui_end_container(ui);
        nk_ui_end_container(ui);
        return 0.0f;
    }
    return inner;
}

float nk_overlay_page_begin(NkUi *ui, const NkOverlayModel *model, float card_width) {
    return page_begin(ui, model, card_width, false);
}

float nk_overlay_page_begin_footed(NkUi *ui, const NkOverlayModel *model, float card_width) {
    return page_begin(ui, model, card_width, true);
}

bool nk_overlay_page_foot(NkUi *ui, const NkOverlayModel *model) {
    return nk_ui_dialog_foot(ui, OVERLAY_ID_CARD_FOOT, nk_overlay_card_room(model));
}

void nk_overlay_page_end(NkUi *ui, const char *hint, const NkUiPromptItem *prompts,
                         size_t count) {
    nk_ui_end_container(ui); /* card */
    nk_ui_end_container(ui); /* body */
    nk_ui_prompt_bar(ui, OVERLAY_ID_PROMPTS, hint != NULL ? hint : "", prompts, count);
    nk_ui_end_container(ui); /* root */
}

void nk_overlay_page_end_read(NkUi *ui) {
    static const NkUiPromptItem prompts[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(OVERLAY_PROMPT_SCROLL)},
        {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(OVERLAY_PROMPT_SELECT)},
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(OVERLAY_PROMPT_BACK)}
    };
    NkUiId id;
    NkUiScrollState scroll;
    const size_t skip = page_scroller(ui, &id, &scroll) ? 0u : 1u;
    nk_overlay_page_end(ui, "", prompts + skip, sizeof(prompts) / sizeof(prompts[0]) - skip);
}

bool nk_overlay_row_open(NkUi *ui, NkUiId id, const NkUiLayout *layout) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    bool focused = nk_ui_button_focused(ui, id);
    NkUiStyle style;
    memset(&style, 0, sizeof(style));
    style.corner_radius = NK_UI_RADIUS_CONTROL;
    style.fill_rgba = nk_ui_pressed(ui, id) ? theme->pressed :
                      focused || nk_ui_hovered(ui, id) ? theme->surface_high : 0u;
    nk_ui_register_button(ui, id, NK_UI_BUTTON_OWNS_HORIZONTAL);
    if (!nk_ui_begin_container(ui, id, layout, &style)) return false;
    if (focused) nk_ui_focus_ring(ui, id, NK_UI_RADIUS_CONTROL);
    return true;
}

NkOverlayRowInput nk_overlay_row_input(NkUi *ui, NkUiId id, bool focused, NkUiNavDir *dir) {
    if (focused && nk_ui_take_event(ui, NK_UI_EV_NAV, dir)) return NK_OVERLAY_ROW_STEP;
    if (nk_ui_take_activation(ui, id)) return NK_OVERLAY_ROW_ACTIVATE;
    return NK_OVERLAY_ROW_NONE;
}

/* How many of `text`'s bytes fit in `room`, cut before a whole UTF-8 sequence. */
static size_t utf8_fit(const char *text, size_t room) {
    size_t length = strlen(text);
    if (length <= room) return length;
    while (room > 0u && ((unsigned char)text[room] & 0xC0u) == 0x80u) --room;
    return room;
}

void nk_overlay_eyebrow(NkUi *ui, NkUiId id, const char *marker, const char *text,
                        uint32_t rgba) {
    char line[160];
    size_t used = 0u;
    size_t t;
    if (marker != NULL && marker[0] != '\0') {
        /* The marker, a space, and at least the terminator always fit. */
        size_t m = utf8_fit(marker, sizeof(line) - 2u);
        memcpy(line, marker, m);
        line[m] = ' ';
        used = m + 1u;
    }
    t = utf8_fit(text, sizeof(line) - 1u - used);
    memcpy(line + used, text, t);
    line[used + t] = '\0';
    nk_ui_text_role(ui, id, nk_ui_caps(ui, line), NK_UI_TYPE_EYEBROW, rgba);
}

NkOverlayAction nk_overlay_frame(NkUi *ui, NkOverlayState *state, const NkOverlayModel *model) {
    NkOverlayAction result = nk_overlay_action(NK_OVERLAY_ACT_NONE, 0);
    bool menu;
    if (ui == NULL || state == NULL || model == NULL || !state->open) {
        return result;
    }
    if (state->restore_focus != 0u) {
        nk_ui_focus(ui, state->restore_focus);
        state->restore_focus = 0u;
    }
    /* F1 and the pad's Start (the menu button) close the overlay from any page,
       as Esc does from the menu. Guide is the host's (it never reaches nk_ui). The
       page is still built: a frame without it would drop the focus it keeps. */
    menu = nk_ui_take_event(ui, NK_UI_EV_MENU, NULL);
    /* The developer pages exist only in developer mode: without it the menu is drawn, and
       the menu offers no way to them. */
    if ((state->screen == NK_OVERLAY_SCREEN_VRAM || state->screen == NK_OVERLAY_SCREEN_PROFILE) &&
        !model->developer) {
        nk_overlay_go(state, NK_OVERLAY_SCREEN_MENU, 0u);
    }
    /* The viewer reads memory a running game changes. */
    if (state->screen == NK_OVERLAY_SCREEN_VRAM && model->running) {
        nk_overlay_go(state, NK_OVERLAY_SCREEN_MENU, 0u);
    }
    page_scroll(ui, state->turned);
    state->turned = false;
    if (state->screen == NK_OVERLAY_SCREEN_MARK && !model->can_mark) {
        state->screen = NK_OVERLAY_SCREEN_MENU;
    }
    switch (state->screen) {
#ifdef NK_PORT_MENU
    case NK_OVERLAY_SCREEN_PORT_LIST:
    case NK_OVERLAY_SCREEN_PORT:
        result = nk_overlay_page_port(ui, state, model);
        break;
#endif
    case NK_OVERLAY_SCREEN_SETTINGS:
        result = nk_overlay_page_settings(ui, state, model);
        break;
    case NK_OVERLAY_SCREEN_CHEATS:
        result = nk_overlay_page_cheats(ui, state, model);
        break;
    case NK_OVERLAY_SCREEN_CONTROLS:
        result = nk_overlay_page_controls(ui, state, model);
        break;
    case NK_OVERLAY_SCREEN_QUIT:
        result = nk_overlay_page_quit(ui, state, model);
        break;
    case NK_OVERLAY_SCREEN_PAD_LOST:
        result = nk_overlay_page_pad_lost(ui, state, model);
        break;
    case NK_OVERLAY_SCREEN_MARK:
        result = nk_overlay_page_mark(ui, state, model);
        break;
    case NK_OVERLAY_SCREEN_VRAM:
        result = nk_overlay_page_vram(ui, state, model);
        break;
    case NK_OVERLAY_SCREEN_PROFILE:
        result = nk_overlay_page_profile(ui, state, model);
        break;
    case NK_OVERLAY_SCREEN_MENU:
    default:
        result = nk_overlay_page_menu(ui, state, model);
        break;
    }
    return menu ? nk_overlay_action(NK_OVERLAY_ACT_RESUME, 0) : result;
}
