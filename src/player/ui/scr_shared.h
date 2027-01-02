/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* What the screens split out of scr_title.c share. Each screen is one file
   (scr_<screen>.c); what two or more of them use lives here and in
   scr_flow.c (the one-card frame, the files-a-disc-needs box) and
   scr_form.c (the setting rows the wizard and Settings share). The ids of
   the one-card flow pages are the FLOW screen's (nk_ui.h), so their macros
   are here; every other screen keeps its own in its own file. */

#ifndef NK_PLAYER_UI_SCR_SHARED_H
#define NK_PLAYER_UI_SCR_SHARED_H

#include "player_ui_nk.h"
#include "nk_ui_text.h"
#include "nk_ui_widgets.h"
#include "nk_achievements.h" /* NK_ACH_HOST, NK_ACH_BADGE_HOST: the consent card's hosts */

#include <ctype.h>
#include <string.h>

/* Whether `text` holds `query`, ignoring ASCII case. */
static inline bool player_ui_contains(const char *text, const char *query) {
    size_t length = strlen(query);
    for (const char *start = text; *start != '\0'; ++start) {
        size_t i = 0u;
        while (i < length && start[i] != '\0' &&
               tolower((unsigned char)start[i]) == tolower((unsigned char)query[i])) {
            ++i;
        }
        if (i == length) return true;
    }
    return length == 0u;
}

/* For a list that draws only the rows near the screen: whether the player scrolled away from control
   `id`. Else it was in view in the last frame, or never drawn, and the list has to go to it. */
static inline bool scr_scrolled_away(const NkUi *ui, NkUiId scroller, NkUiId id) {
    NkUiRect view, at;
    return nk_ui_element_rect(ui, scroller, &view) && nk_ui_element_rect(ui, id, &at) &&
           (nk_ui_scrolled_by_player(ui, scroller) || at.y + at.h <= view.y || at.y >= view.y + view.h);
}

static inline NkUiSizing sizing_grow(void) {
    NkUiSizing sizing = {NK_UI_SIZE_GROW, 0.0f, 0.0f, 0.0f};
    return sizing;
}

static inline NkUiSizing sizing_fit(void) {
    NkUiSizing sizing = {NK_UI_SIZE_FIT, 0.0f, 0.0f, 0.0f};
    return sizing;
}

static inline NkUiSizing sizing_fixed(float value) {
    NkUiSizing sizing = {NK_UI_SIZE_FIXED, value, 0.0f, 0.0f};
    return sizing;
}

static inline NkUiLayout layout_make(NkUiLayoutDirection direction, NkUiSizing width,
                              NkUiSizing height, float gap) {
    NkUiLayout layout;
    memset(&layout, 0, sizeof(layout));
    layout.width = width;
    layout.height = height;
    layout.direction = direction;
    layout.gap = gap;
    return layout;
}

static inline PlayerUiAction action(PlayerUiActionKind kind, size_t title_index,
                             PlayerUiPrimaryAction primary) {
    PlayerUiAction result;
    result.kind = kind;
    result.primary = primary;
    result.title_index = title_index;
    result.choice_index = -1;
    return result;
}

static inline const char *safe_text(const char *text, const char *fallback) {
    return text != NULL && text[0] != '\0' ? text : fallback;
}

/* What a screen reader is told of a control whose name stands beside it: the row's name, its
   value (NULL: none) and what the control does (NULL: the name says it). */
static inline void access_row(NkUi *ui, NkUiId id, const char *name, const char *value,
                              const char *does) {
    nk_ui_access_set(ui, id, name);
    nk_ui_access_add(ui, id, value);
    nk_ui_access_add(ui, id, does);
}

/* Common launcher parts. A tool is a quiet header action. A command is
   a primary or outlined button. Only destinations have an arrow. */
typedef enum {
    SCR_NONE, SCR_BACK, SCR_NEXT, SCR_PLAY, SCR_MORE, SCR_FIND, SCR_ADD,
    SCR_SETTINGS, SCR_MENU, SCR_LIST, SCR_GRID, SCR_SORT, SCR_FILTER, SCR_BOX, SCR_INFO,
    SCR_SOUND, SCR_MUTE, SCR_DEVICE, SCR_SAVE, SCR_PAD, SCR_CUP, SCR_GAMES, SCR_ACCESS, SCR_GLOBE,
    SCR_KEY, SCR_PICTURE, SCR_BIN, SCR_CLOCK, SCR_RECORD
} ScrSymbol;

NkUiTextStyle scr_type(int font, int size, uint32_t color);
NkUiShapeArt scr_symbol_art(ScrSymbol symbol);
void scr_symbol(NkUi *ui, NkUiId id, ScrSymbol symbol, float size, uint32_t color);
/* Format a local library timestamp against the host calendar. */
const char *scr_date_label(NkUi *ui, const char *stamp);
bool scr_local_date(NkUi *ui, const char *stamp, char *out, size_t cap, const char *seconds);
bool scr_last_played(NkUi *ui, const char *stamp, char *out, size_t cap);
void scr_brand(NkUi *ui, NkUiId id, const NkUiPageSize *page, bool word, bool light);
PlayerUiActionKind scr_mast(NkUi *ui, NkUiId id, const NkUiPageSize *page, float width,
                            PlayerUiRoute route, bool games, bool light, int music);
void scr_rule(NkUi *ui, NkUiId id, bool vertical, uint32_t color);
bool scr_command(NkUi *ui, NkUiId id, const NkUiPageSize *page, ScrSymbol symbol,
                 const char *name, float width, uint32_t flags, bool tool);
typedef enum { SCR_VALUE, SCR_SELECTED, SCR_LINK, SCR_OFF, SCR_ON } ScrRowEnd;
bool scr_row(NkUi *ui, NkUiId id, const NkUiPageSize *page, const char *label,
             const char *hint, const char *value, float width, ScrRowEnd end_kind, uint32_t flags,
             ScrSymbol icon);
PlayerUiActionKind scr_menu_links(NkUi *ui, const NkUiPageSize *page, float width);
void scr_name(NkUi *ui, NkUiId id, const char *name, float width, int size, int least,
              uint32_t color, bool centered);

/* A page's body between the top bar and the prompt bar is a scroll container at
   every text size: content taller than that room (a title page with its
   starting card, recording and Enhancements in a 1280 x 720 window, say)
   scrolls there, with the focused control brought into view, instead of
   pushing the prompt bar off the window or being squeezed under it. Content
   that fits leaves nothing to scroll, so the page looks and behaves as before. */
#define SCR_PAGE_BODY_SCROLLS true

PlayerUiAction player_ui_news_card(NkUi *ui, const PlayerUiAboutModel *model, float width);

/* An outcome line's colour: only a warning is amber, and only a failure red. */
static inline uint32_t note_rgba(const NkUiTheme *theme, PlayerUiNoteKind kind) {
    switch (kind) {
    case PLAYER_UI_NOTE_DONE: return theme->ready;
    case PLAYER_UI_NOTE_WARNING: return theme->warning;
    case PLAYER_UI_NOTE_ERROR: return theme->error;
    case PLAYER_UI_NOTE_NEUTRAL:
    default: return theme->muted;
    }
}

#define FLOW_ID(offset) NK_UI_ID(NK_UI_ID_SCREEN_FLOW, (offset))
#define FLOW_ID_ROOT FLOW_ID(0x000001u)
#define FLOW_ID_TOP FLOW_ID(0x000010u)
#define FLOW_ID_BODY FLOW_ID(0x000020u)
#define FLOW_ID_CARD FLOW_ID(0x000021u)
#define FLOW_ID_EYEBROW FLOW_ID(0x000022u)
#define FLOW_ID_TITLE FLOW_ID(0x000023u)
#define FLOW_ID_LEAD FLOW_ID(0x000024u)
#define FLOW_ID_BUILD_CONTENT FLOW_ID(0x000025u)
#define FLOW_ID_FRAME FLOW_ID(0x000026u)  /* the card around FLOW_ID_CARD and its foot */
#define FLOW_ID_FOOT FLOW_ID(0x000027u)
#define FLOW_ID_FIT FLOW_ID(0x000028u)
#define FLOW_ID_TEXT_END FLOW_ID(0x000029u)  /* under the text of a page without buttons */
#define FLOW_ID_HEADER_BACK FLOW_ID(0x000011u)
#define FLOW_ID_HEADER_SPACE FLOW_ID(0x000012u)
#define FLOW_ID_HEADER_RULE FLOW_ID(0x000013u)
#define FLOW_ID_HEADER_MARK FLOW_ID(0x000018u)
#define FLOW_ID_STAGES FLOW_ID(0x000030u)
#define FLOW_ID_STAGES_SPAN 0x10u
#define FLOW_ID_STAGE_LABELS FLOW_ID(0x000130u)
#define FLOW_ID_STAGE_LABELS_SPAN 0x10u
#define FLOW_ID_BAR FLOW_ID(0x000040u)
#define FLOW_ID_IMPORT FLOW_ID(0x000048u)      /* a picked file's copy: line and Cancel */
#define FLOW_ID_IMPORT_TEXT FLOW_ID(0x000049u)
#define FLOW_ID_INPUT_NOTE FLOW_ID(0x00004Au)  /* what a pick of a game's files left out */
#define FLOW_ID_STATUS FLOW_ID(0x000041u)
#define FLOW_ID_STATUS_SPACER FLOW_ID(0x000141u)
#define FLOW_ID_MESSAGE FLOW_ID(0x000042u)
#define FLOW_ID_ELAPSED FLOW_ID(0x000043u)
#define FLOW_ID_NOTICE FLOW_ID(0x000044u)
#define FLOW_ID_SPEED FLOW_ID(0x000045u)          /* the build card's Build speed line */
#define FLOW_ID_QUEUE_LINE FLOW_ID(0x000046u)  /* the build card's build queue line */
#define FLOW_ID_COMPILED FLOW_ID(0x000047u)    /* a built card's line in place of the log */
#define FLOW_ID_LOG FLOW_ID(0x000050u)
#define FLOW_ID_LOG_SPAN 0x10u
#define FLOW_ID_ROWS FLOW_ID(0x000060u)
#define FLOW_ID_ROWS_SPAN 0x10u
#define FLOW_ID_ROWS_MORE FLOW_ID(0x000150u)       /* "and 3 more" under the rows */
#define FLOW_ID_ITEMS FLOW_ID(0x000200u)           /* Remove: + 0x10 * part + item */
#define FLOW_ID_ITEMS_SPAN 0x50u                   /* parts 0-3: a row; part 4: an imported disc */
#define FLOW_ID_ASIDE FLOW_ID(0x000260u)           /* Saves: the refused saves (#4850) */
#define FLOW_ID_ASIDE_SPAN 0x20u
#define FLOW_ID_TOTAL FLOW_ID(0x000070u)
#define FLOW_ID_ACTIONS FLOW_ID(0x000080u)
#define FLOW_ID_DETAILS FLOW_ID(0x000090u)
#define FLOW_ID_DETAILS_SPAN 0x8u
#define FLOW_ID_REPORT_TEXT FLOW_ID(0x000098u)
#define FLOW_ID_REPORT_ROW FLOW_ID(0x000099u)
#define FLOW_ID_PROMPTS FLOW_ID(0x0000A0u)
#define FLOW_ID_WAVES FLOW_ID(0x0000B0u)
#define FLOW_ID_NICKNAME_FIELD FLOW_ID(0x000300u)  /* the nickname editor's box (#2197) */
#define FLOW_ID_NICKNAME_TEXT FLOW_ID(0x000301u)
#define FLOW_ID_NICKNAME_NOTE FLOW_ID(0x000302u)   /* why Done was refused */
#define FLOW_ID_NICKNAME_ENTRY FLOW_ID(0x000304u)  /* the box, its count and that note */
#define FLOW_ID_NICKNAME_COUNT FLOW_ID(0x000303u)  /* "12 / 32 bytes" */
#define FLOW_ID_NICKNAME_KEYS FLOW_ID(0x000310u)   /* its keyboard's rows (ui_keyboard.h) */
#define FLOW_ID_NICKNAME_KEYS_SPAN 0x10u           /* UI_KEYBOARD_PART_COUNT */

#define FLOW_MARK_DIAMOND "\xE2\x97\x86"
#define FLOW_MARK_DOT "\xE2\x97\x8F"
#define FLOW_MARK_CROSS "\xC3\x97" /* multiplication sign: in every UI face */
#define FLOW_MARK_TRIANGLE "\xE2\x96\xB2"
#define FLOW_MARK_CHECK "\xE2\x9C\x93 "
#define FLOW_MIDDOT " \xC2\xB7 "

/* What one setting row shows: its button reads "name: value". */
typedef struct {
    const char *name;
    const char *value;
    const char *sentence;
} WizardRow;

/* The Nickname row in Settings (#2197): its button opens the nickname editor. */
#define SCR_NICKNAME_SENTENCE NK_UI_STR(SHARED_NICKNAME_DESCRIPTION)
/* Discord status (#2259) on Settings > Online and developer. */
#define SCR_DISCORD_SENTENCE NK_UI_STR(SHARED_DISCORD_DESCRIPTION)
/* RetroAchievements (#1316) on Settings > Online and developer: the switch, the reason it is
   missing where sign-in cannot be stored, and the account row's name, spelled out in full. */
#define SCR_ACHIEVEMENTS_SENTENCE NK_UI_STR(SHARED_ACHIEVEMENTS_DESCRIPTION)
#define SCR_ACHIEVEMENTS_UNAVAILABLE_SENTENCE(host) \
    ((host) == NK_HOST_WINDOWS ? NK_UI_STR(SHARED_ACHIEVEMENTS_CREDENTIALS_UNAVAILABLE) \
                               : NK_UI_STR(SHARED_ACHIEVEMENTS_SIGN_IN_UNAVAILABLE))
#define SCR_ACHIEVEMENTS_ACCOUNT_NAME NK_UI_STR(SHARED_ACHIEVEMENTS_ACCOUNT_NAME)
/* The two hosts its consent card names: the bridge's own (src/core/nk_achievements.h), so the
   card can never name a host the client does not use, or miss one it does. */
#define SCR_ACHIEVEMENTS_HOST NK_ACH_HOST
#define SCR_ACHIEVEMENTS_BADGE_HOST NK_ACH_BADGE_HOST
/* A build that cannot show Discord status (no application ID, or no local pipes) hides the
   row, except for a stored On, which it shows with this sentence so it can be turned off. */
#define SCR_DISCORD_STORED_ON_SENTENCE NK_UI_STR(SHARED_DISCORD_STORED_ON)
/* The developer switch in Settings. */
#define WIZARD_DEVELOPER_SENTENCE NK_UI_STR(SHARED_DEVELOPER_DESCRIPTION)
/* Opt-in ad hoc online play (#1139) on Settings > Online and its own subpage. */
#define SCR_ONLINE_PLAY_ROW_SENTENCE NK_UI_STR(SHARED_ONLINE_PLAY_DESCRIPTION)
#define SCR_ONLINE_PLAY_LEAD NK_UI_STR(SHARED_ONLINE_PLAY_INTRO)
#define SCR_ONLINE_PLAY_OFF_SENTENCE NK_UI_STR(SHARED_ONLINE_PLAY_OFF)
#define SCR_ONLINE_PLAY_ON_SENTENCE NK_UI_STR(SHARED_ONLINE_PLAY_ON)
#define SCR_ONLINE_PLAY_PORT_SENTENCE NK_UI_STR(SHARED_ONLINE_PLAY_PORT)
#define SCR_ONLINE_PLAY_SERVERS_LEAD NK_UI_STR(SHARED_ONLINE_PLAY_SERVERS_INTRO)
/* The picker's hint under its intro (owner, 2026-11-20). */
#define SCR_ONLINE_PLAY_SERVERS_HINT NK_UI_STR(SHARED_ONLINE_PLAY_SERVERS_HINT)
#define SCR_ONLINE_PLAY_OWN_SENTENCE NK_UI_STR(SHARED_ONLINE_PLAY_CUSTOM_SERVER)
/* What to type for one's own server, on its row until one is in use. */
#define SCR_ONLINE_PLAY_OWN_FORMAT "host[:lobby_port[,data_port]]"
#define SCR_ONLINE_PLAY_LIST_OFF_LINE NK_UI_STR(SHARED_ONLINE_PLAY_LIST_OFF)
#define SCR_ONLINE_PLAY_RELAY_ONLY_CAPTION NK_UI_STR(SHARED_ONLINE_PLAY_RELAY_ONLY)

/* Frame and box helpers (scr_flow.c). */
PlayerUiAction scr_cancel_job(NkUi *ui, float width, float height, bool download);
float scr_flow_begin(NkUi *ui, float width, float height, float card_width);
float scr_flow_begin_footed(NkUi *ui, float width, float height, float card_width);
float scr_question_begin(NkUi *ui, float width, float height, float card_width);
float scr_question_begin_footed(NkUi *ui, float width, float height, float card_width);
float scr_flow_box_room(float inner);
bool scr_flow_foot(NkUi *ui);
float scr_flow_room(float height);
bool scr_flow_fit_begin(NkUi *ui, NkUiId text);
float scr_flow_text_max(NkUi *ui, NkUiId text, NkUiTypeRole role);
void scr_question_end(NkUi *ui, const NkUiPromptItem *prompts, size_t count);
void scr_flow_end(NkUi *ui, const char *hint, const NkUiPromptItem *prompts, size_t count);
void scr_flow_eyebrow(NkUi *ui, const char *marker, const char *text, uint32_t rgba);
bool scr_flow_back(NkUiId id);
float scr_flow_title(NkUi *ui, const char *text);
void scr_flow_notice(NkUi *ui, NkUiId id, const char *text);
float scr_flow_text_room(void);
float scr_text_height(NkUi *ui, const char *text, NkUiTypeRole role, float width);
void scr_flow_game_title(NkUi *ui, const char *page, const char *game);
NkUiStyle scr_flow_box_style(const NkUiTheme *theme, uint32_t fill);
/* A box to tick, as one button across the card: remove's and factory reset's. */
bool scr_choice_button(NkUi *ui, NkUiId id, const char *label, float width, unsigned flags);
/* The answers of a question, in one row that fills the card `inner` wide: all equally wide, or one under the
   other where the longest label doesn't fit its share. Returns the pressed one, counted from 1, or 0. */
typedef struct ScrAnswer { NkUiId id; const char *label; unsigned flags; } ScrAnswer;
int scr_answers(NkUi *ui, const ScrAnswer *answers, size_t count, float inner);
void scr_flow_bytes(char *out, size_t cap, unsigned long long bytes);
void scr_input_note(NkUi *ui, const char *note, float width);
bool scr_import_line(NkUi *ui, const char *line, float width);
bool scr_input_guide_present(const PlayerUiInputGuide *guide);
void scr_input_guide_box(NkUi *ui, NkUiId base, const PlayerUiInputGuide *guide, float width,
                         size_t max_rows);

/* Setting rows (scr_form.c). */
float scr_check_column_width(NkUi *ui, const PlayerUiCheckRow *checks, size_t count, bool status,
                             NkUiTypeRole role, const char *fallback, float design);
void scr_wizard_steps(NkUi *ui, int step, unsigned omitted, float inner);
bool scr_wizard_box_begin(NkUi *ui, uint32_t edge);
bool scr_wizard_value(NkUi *ui, NkUiId id, NkUiId text_id, const char *name, const char *value,
                      const char *sentence, bool on, float width, NkUiId down);
bool scr_wizard_value_state(NkUi *ui, NkUiId id, NkUiId text_id, const char *name,
                            const char *value, const char *sentence, bool on, bool disabled, bool final,
                            float width, NkUiId down);
bool scr_wizard_switch(NkUi *ui, NkUiId id, NkUiId text_id, const char *name,
                       const char *sentence, bool on, float width, NkUiId down);
/* A switch that changes network access without another question. The press that permits a
   connection waits a moment (NK_UI_BUTTON_FINAL). */
bool scr_wizard_online_switch(NkUi *ui, NkUiId id, NkUiId text_id, const char *name,
                              const char *sentence, bool on, bool turn_on_connects, float width,
                              NkUiId down);

#endif /* NK_PLAYER_UI_SCR_SHARED_H */
