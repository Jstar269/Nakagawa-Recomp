/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* Game found: the card a disc gets when it is added from the library (#1302): the game's
   name, one sentence on what Nakagawa can do with it, every check in plain words, and Add
   to library when the disc can be added. Only a check that keeps the disc out of the
   library reads as an error. */

#include "player_ui_nk.h"
#include "nk_ui_text.h"
#include "nk_ui_widgets.h"
#include "scr_shared.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DISC_ID(offset) NK_UI_ID(NK_UI_ID_SCREEN_DISC, (offset))
#define DISC_ID_CHIPS DISC_ID(0x000001u)
#define DISC_ID_CHIPS_SPAN 0x8u
#define DISC_ID_BOX DISC_ID(0x000010u)
#define DISC_ID_ROWS DISC_ID(0x000100u)
#define DISC_ID_ROWS_SPAN 0x200u
#define DISC_ID_DETAILS DISC_ID(0x000020u)
#define DISC_ID_DETAILS_SPAN 0x8u
#define DISC_ID_TEXT DISC_ID(0x001000u)
#define DISC_ID_TEXT_SPAN 0x1000u
#define DISC_ID_GUIDE DISC_ID(0x000300u)

#define DISC_ID_COLLECTION DISC_ID(0x003000u)
#define DISC_ID_COLLECTION_SPAN 0x100u
#define DISC_ID_COLLECTION_ROWS DISC_ID(0x100000u) /* sixteen for each row of the list */
#define DISC_ID_COLLECTION_ROWS_SPAN 0xF00000u

static PlayerUiAction disc_op(PlayerUiDiscOp op) {
    PlayerUiAction result;
    result.kind = PLAYER_UI_ACTION_DISC;
    result.primary = (PlayerUiPrimaryAction)op;
    result.title_index = 0u;
    return result;
}

static void disc_text(NkUi *ui, uint32_t k, const char *text, NkUiTypeRole role, uint32_t rgba) {
    if (text != NULL && text[0] != '\0') {
        nk_ui_text_role(ui, (NkUiId)(DISC_ID_TEXT + k), text, role, rgba);
    }
}

/* The explanation wraps. Short windows use tighter spacing. */
static void disc_rows(NkUi *ui, const PlayerUiDiscModel *model, float inner, bool roomy) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiLayout box = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(), 4.0f);
    NkUiStyle style = scr_flow_box_style(theme, theme->surface);
    size_t rows = model->check_count < PLAYER_UI_DISC_CHECKS ? model->check_count
                                                              : PLAYER_UI_DISC_CHECKS;
    float status_w = scr_check_column_width(ui, model->checks, rows, true, NK_UI_TYPE_LABEL,
                                        NK_UI_STR(DISC_CHECKED), 132.0f);
    float name_w = scr_check_column_width(ui, model->checks, rows, false, NK_UI_TYPE_BODY_S, NK_UI_STR(DISC_CHECK),
                                      124.0f);
    float message = inner - 32.0f - status_w - name_w - 2.0f * NK_UI_SPACE_3;
    box.padding_top = box.padding_bottom = roomy ? 12.0f : 8.0f;
    box.padding_left = box.padding_right = 16.0f;
    if (!roomy) box.gap = 2.0f;
    if (model->check_count == 0u || !nk_ui_begin_container(ui, DISC_ID_BOX, &box, &style)) return;
    for (size_t i = 0u; i < rows; ++i) {
        const PlayerUiCheckRow *check = &model->checks[i];
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(), NK_UI_SPACE_3);
        NkUiId base = (NkUiId)(DISC_ID_ROWS + (NkUiId)i * 8u);
        if (nk_ui_begin_container(ui, base, &row, NULL)) {
            NkUiLayout cell = layout_make(NK_UI_LAYOUT_ROW, sizing_fixed(status_w), sizing_fit(),
                                          0.0f);
            NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_BODY_S, theme->paper);
            cell.padding_top = 2.0f;
            if (nk_ui_begin_container(ui, base + 1u, &cell, NULL)) {
                nk_ui_text_role(ui, base + 4u, nk_ui_caps(ui, safe_text(check->status, NK_UI_STR(DISC_CHECKED))),
                                NK_UI_TYPE_LABEL, check->rgba);
                nk_ui_end_container(ui);
            }
            cell.width = sizing_fixed(name_w);
            cell.padding_top = 0.0f;
            if (nk_ui_begin_container(ui, base + 2u, &cell, NULL)) {
                nk_ui_text_role(ui, base + 5u, safe_text(check->name, NK_UI_STR(DISC_CHECK)), NK_UI_TYPE_BODY_S,
                                theme->paper);
                nk_ui_end_container(ui);
            }
            text.rgba = theme->muted;
            nk_ui_text(ui, base + 3u,
                       nk_ui_text_break(ui, safe_text(check->message, ""), &text, message),
                       &text);
            nk_ui_end_container(ui);
        }
    }
    nk_ui_end_container(ui);
}

PlayerUiAction player_ui_screen_disc(NkUi *ui, const PlayerUiDiscModel *model) {
    static const NkUiPromptItem prompts[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(DISC_MOVE)}, {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(DISC_SELECT)},
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(DISC_BACK_TO_LIBRARY)}
    };
    const NkUiTheme *theme;
    PlayerUiAction result = action(PLAYER_UI_ACTION_NONE, 0u, PLAYER_UI_PRIMARY_NONE);
    const char *marker = FLOW_MARK_DOT;
    const char *badge = NK_UI_STR(DISC_GAME_FOUND);
    const char *lead = NULL;
    uint32_t tone;
    float inner;
    float height;
    bool guided;
    if (ui == NULL || model == NULL) return result;
    theme = nk_ui_theme(ui);
    guided = model->kind == PLAYER_UI_DISC_BLOCKED && scr_input_guide_present(&model->input_guide);
    height = model->logical_height > 80.0f ? model->logical_height : 800.0f;
    inner = scr_flow_begin_footed(ui, model->logical_width > 80.0f ? model->logical_width : 1280.0f,
                       height, 820.0f);
    if (inner <= 0.0f) return result;
    tone = theme->ready;
    switch (model->kind) {
        case PLAYER_UI_DISC_CHECKING:
            marker = FLOW_MARK_DIAMOND;
            badge = NK_UI_STR(DISC_CHECKING_BADGE);
            tone = theme->accent_dark;
            if (model->import_line == NULL) lead = NK_UI_STR(DISC_CHECKING_DETAILS);
            break;
        case PLAYER_UI_DISC_SUPPORTED:
            /* Nothing to do after it is added: it builds by itself, or no game is built here. */
            lead = model->build_unavailable || model->builds_when_added
                       ? NK_UI_STR(DISC_SUPPORTED_DETAILS_DEVICE) : NK_UI_STR(DISC_SUPPORTED_DETAILS);
            break;
        case PLAYER_UI_DISC_UNTESTED:
            marker = "?";
            badge = NK_UI_STR(DISC_UNTESTED_BADGE);
            tone = theme->muted;
            lead = NK_UI_STR(DISC_UNTESTED_DETAILS);
            break;
        case PLAYER_UI_DISC_BLOCKED:
            marker = guided ? FLOW_MARK_TRIANGLE : FLOW_MARK_CROSS;
            badge = guided ? NK_UI_STR(DISC_NEEDS_FILES_BADGE) : NK_UI_STR(DISC_BLOCKED_BADGE);
            tone = guided ? theme->warning : theme->error;
            lead = NK_UI_STR(DISC_BLOCKED_DETAILS);
            break;
        case PLAYER_UI_DISC_UNSUPPORTED:
        default:
            marker = FLOW_MARK_CROSS;
            badge = NK_UI_STR(DISC_UNSUPPORTED_BADGE);
            tone = theme->error;
            lead = model->profile_details != NULL && model->profile_details[0] != '\0'
                ? NK_UI_STR(DISC_INVALID_PROFILE_DETAILS)
                : NK_UI_STR(DISC_UNSUPPORTED_DETAILS);
            break;
    }
    if (model->kind != PLAYER_UI_DISC_CHECKING) scr_flow_back(PLAYER_UI_ID_DISC_SECOND);
    scr_flow_title(ui, model->kind == PLAYER_UI_DISC_CHECKING
                           ? NK_UI_STR(DISC_CHECKING_HEADING)
                           : safe_text(model->title_name, NK_UI_STR(DISC_GAME_FALLBACK)));
    {
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_2);
        if (nk_ui_begin_container(ui, DISC_ID_CHIPS, &row, NULL)) {
            nk_ui_status_pill(ui, DISC_ID_CHIPS + 1u, marker, badge, tone);
            if (model->disc_id != NULL && model->disc_id[0] != '\0') {
                nk_ui_tag(ui, DISC_ID_CHIPS + 2u, model->disc_id);
            }
            if (model->kind != PLAYER_UI_DISC_CHECKING) {
                nk_ui_tag(ui, DISC_ID_CHIPS + 3u, safe_text(model->badge, NK_UI_STR(DISC_YOUR_DISC)));
            }
            nk_ui_end_container(ui);
        }
    }
    if (model->kind != PLAYER_UI_DISC_CHECKING && model->document_name && model->document_name[0]) {
        NkUiTextStyle file = nk_ui_type(NK_UI_TYPE_DATA, theme->muted);
        nk_ui_text(ui, DISC_ID_TEXT + 4u, nk_ui_text_break(ui, model->document_name, &file, inner), &file);
    }
    if (guided) {
        /* Encrypted program files the user can supply (#308): the next step,
           not a dead end. */
        lead = NK_UI_STR(DISC_NEEDS_FILES_DETAILS);
    }
    disc_text(ui, 1u, lead, NK_UI_TYPE_BODY, model->kind == PLAYER_UI_DISC_BLOCKED && !guided
                                                 ? theme->error : theme->muted);
    if (guided) {
        scr_input_guide_box(ui, DISC_ID_GUIDE, &model->input_guide, inner,
                        height >= 680.0f ? PLAYER_UI_INPUT_FILES : 2u);
    } else if (model->kind == PLAYER_UI_DISC_BLOCKED && model->reason != NULL) {
        /* The reason names the folder a file goes in, so it is kept whole. */
        NkUiTextStyle reason = nk_ui_type(NK_UI_TYPE_BODY_S, theme->paper);
        nk_ui_text(ui, DISC_ID_TEXT + 2u,
                   nk_ui_text_clamp(ui, model->reason, &reason, inner, 5), &reason);
    }
    scr_input_note(ui, model->input_note, inner);
    disc_text(ui, 3u, model->profile_note, NK_UI_TYPE_BODY_S, theme->warning);
    {
        if (model->profile_details != NULL && model->profile_details[0] != '\0') {
            NkUiLayout box = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(), 4.0f);
            NkUiStyle style = scr_flow_box_style(theme, theme->surface);
            box.padding_top = box.padding_bottom = 10.0f;
            box.padding_left = box.padding_right = 14.0f;
            if (nk_ui_begin_container(ui, DISC_ID_DETAILS, &box, &style)) {
                NkUiTextStyle data = nk_ui_type(NK_UI_TYPE_DATA, theme->muted);
                data.wrap = true;
                nk_ui_eyebrow(ui, DISC_ID_DETAILS + 1u, NK_UI_STR(DISC_DETAILS_HEADING));
                nk_ui_text(ui, DISC_ID_DETAILS + 2u,
                           nk_ui_text_clamp(ui, model->profile_details, &data, inner - 28.0f, 2),
                           &data);
                nk_ui_end_container(ui);
            }
        }
    }
    if (model->kind == PLAYER_UI_DISC_CHECKING) {
        NkUiTextStyle path = nk_ui_type(NK_UI_TYPE_DATA, theme->muted);
        path.wrap = true;
        if (model->iso_path != NULL && model->iso_path[0] != '\0') {
            nk_ui_text(ui, DISC_ID_TEXT + 4u,
                       nk_ui_text_clamp_path(ui, model->iso_path, &path, inner, 2), &path);
        }
        nk_ui_progress_bar(ui, DISC_ID_TEXT + 5u, inner, -1.0f, model->now_s);
    } else if (!guided && (model->kind != PLAYER_UI_DISC_BLOCKED || height >= 680.0f)) {
        /* A guided card gives the room to the files it needs; the other checks
           come back once Check again lets the disc in. */
        disc_rows(ui, model, inner, height >= 680.0f);
    }
    if (scr_import_line(ui, model->import_line, inner)) {
        result = action(PLAYER_UI_ACTION_CANCEL_IMPORT, 0u, PLAYER_UI_PRIMARY_NONE);
    }
    const char *note = "";
    char copy_note[192];
    if (model->kind == PLAYER_UI_DISC_SUPPORTED || model->kind == PLAYER_UI_DISC_UNTESTED) {
        if (model->fonts_hint) {
            disc_text(ui, 6u, NK_UI_STR(DISC_FONTS_HINT), NK_UI_TYPE_CAPTION, theme->muted);
        }
        note = NK_UI_STR(DISC_PRIVACY_NOTE);
        if (model->copied) {
            note = NK_UI_STR(DISC_COPY_NOTE);
            if (model->copy_size[0]) {
                int n = snprintf(copy_note, sizeof(copy_note), NK_UI_STR(DISC_COPY_NOTE_FORMAT),
                                 model->copy_size);
                if (n > 0 && (size_t)n < sizeof(copy_note)) note = copy_note;
            }
            disc_text(ui, 7u, NK_UI_STR(DISC_DELETE_ORIGINAL), NK_UI_TYPE_CAPTION, theme->muted);
        }
    }
    if (scr_flow_foot(ui)) {
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
        row.padding_top = NK_UI_SPACE_1;
        if (nk_ui_begin_container(ui, DISC_ID_TEXT + 0x40u, &row, NULL)) {
            switch (model->kind) {
                case PLAYER_UI_DISC_CHECKING:
                    /* A copy has its own Cancel, on its line. */
                    if (model->import_line == NULL &&
                        nk_ui_button(ui, PLAYER_UI_ID_DISC_PRIMARY, NK_UI_STR(DISC_CANCEL), 0u)) {
                        result = disc_op(PLAYER_UI_DISC_BACK);
                    }
                    break;
                case PLAYER_UI_DISC_SUPPORTED:
                case PLAYER_UI_DISC_UNTESTED:
                    if (nk_ui_button(ui, PLAYER_UI_ID_DISC_PRIMARY, NK_UI_STR(DISC_ADD_TO_LIBRARY),
                                     NK_UI_BUTTON_PRIMARY)) {
                        result = disc_op(PLAYER_UI_DISC_ADD);
                    }
                    break;
                case PLAYER_UI_DISC_BLOCKED:
                    /* Adding it would only fail later, at build time (#1280).
                       Files the user can supply get Check again, which reads
                       the same disc again, and the folder they go in (#308). */
                    if (guided) {
                        if (nk_ui_button(ui, PLAYER_UI_ID_DISC_PRIMARY, NK_UI_STR(DISC_CHECK_AGAIN),
                                         NK_UI_BUTTON_PRIMARY)) {
                            result = disc_op(PLAYER_UI_DISC_CHECK_AGAIN);
                        }
                        if (model->input_guide.folder != NULL &&
                            model->input_guide.folder[0] != '\0' &&
                            nk_ui_button(ui, PLAYER_UI_ID_DISC_OPEN_FOLDER, NK_UI_STR(DISC_OPEN_FOLDER), 0u)) {
                            result = disc_op(PLAYER_UI_DISC_OPEN_FOLDER);
                        }
                        /* Not while the files are copied: that line has their Cancel. */
                        if (model->input_guide.choose_files && model->import_line == NULL &&
                            nk_ui_button(ui, PLAYER_UI_ID_DISC_CHOOSE_FILES,
                                         NK_UI_STR(FLOW_INPUT_CHOOSE_FILES), 0u)) {
                            result = disc_op(PLAYER_UI_DISC_CHOOSE_FILES);
                        }
                    } else if (nk_ui_button(ui, PLAYER_UI_ID_DISC_PRIMARY, NK_UI_STR(DISC_CHOOSE_ANOTHER),
                                            NK_UI_BUTTON_PRIMARY)) {
                        result = disc_op(PLAYER_UI_DISC_CHOOSE_ANOTHER);
                    }
                    break;
                case PLAYER_UI_DISC_UNSUPPORTED:
                default:
                    if (nk_ui_button(ui, PLAYER_UI_ID_DISC_PRIMARY, NK_UI_STR(DISC_CHOOSE_ANOTHER),
                                     NK_UI_BUTTON_PRIMARY)) {
                        result = disc_op(PLAYER_UI_DISC_CHOOSE_ANOTHER);
                    }
                    break;
            }
            nk_ui_end_container(ui);
        }
        nk_ui_end_container(ui); /* the foot */
    }
    scr_flow_end(ui, note, prompts, 3u);
    return result;
}

static PlayerUiAction collection_action(PlayerUiCollectionOp op, size_t index) {
    PlayerUiAction answer = {0};
    answer.kind = PLAYER_UI_ACTION_COLLECTION;
    answer.choice_index = op;
    answer.title_index = index;
    return answer;
}

#define COLLECTION_ROW_ID(i) ((NkUiId)(DISC_ID_COLLECTION_ROWS + (uint32_t)(i) * 16u))
#define COLLECTION_MAX_ROWS (DISC_ID_COLLECTION_ROWS_SPAN / 16u)
#define COLLECTION_ROW_PAD 9.0f

/* The list's measures. Games have rows of one height, side by side where one column cannot show
   them all. A file that was not added has its whole path, so its height is its own. */
typedef struct {
    size_t columns;
    float column, gap, width, height; /* height: one game's row, with its rule */
} CollectionGrid;

static float collection_icon(const NkUiPageSize *p) { return p->portrait ? 72 : 90; }
static float collection_box(NkUi *ui) { return fmaxf(24, nk_ui_text_scale(ui) * 20); }

static CollectionGrid collection_grid(NkUi *ui, const PlayerUiCollectionModel *m, const NkUiPageSize *p) {
    const float z = sqrtf(nk_ui_text_scale(ui)), room = m->width - 2 * p->inset;
    NkUiTextStyle name = scr_type(NK_UI_FONT_BODY_SEMIBOLD, p->body, 0);
    CollectionGrid g = {.columns = 1, .gap = roundf(24 * p->base)};
    g.width = g.column = fminf(room, 760 * p->base * z);
    g.height = 1 + 2 * COLLECTION_ROW_PAD +
               ceilf(fmaxf(collection_icon(p) * 5 / 9,
                           fmaxf(collection_box(ui), 2 * nk_ui_line_height(ui, &name))));
    /* What the bar, the heading, its buttons and the foot leave. */
    const float shown = m->height - 2 * p->bar - 2 * p->target - 4 * p->gap;
    if (!p->portrait && !m->details && m->count * g.height > shown) {
        const float columns = floorf((room + g.gap) / (360 * p->base * z + g.gap));
        if (columns > 1) {
            g.columns = (size_t)columns;
            g.column = floorf((room + g.gap) / columns - g.gap);
            g.width = columns * (g.column + g.gap) - g.gap;
        }
    }
    return g;
}

/* The top of each row of files, and the end of the last. A row counts as two lines high until it
   has been drawn once: the layout knows best how a path breaks. */
typedef struct {
    size_t capacity, first, drawn;
    float width, scale;
    struct { float top, height; uint32_t key; } row[];
} CollectionTops;

static void collection_free_tops(void *tops) { free(tops); }

static uint32_t collection_key(const PlayerUiCollectionRow *item) {
    uint32_t key = 2166136261u;
    for (const char *c = item->file; c && *c; ++c) key = (key ^ (uint8_t)*c) * 16777619u;
    for (const char *c = item->reason; c && *c; ++c) key = (key ^ (uint8_t)*c) * 16777619u;
    return key | 1u;
}

static CollectionTops *collection_tops(NkUi *ui, const PlayerUiCollectionModel *m, const NkUiPageSize *p,
                                       float width) {
    CollectionTops *tops = nk_ui_screen_cache_of(ui, collection_free_tops);
    if (!tops || tops->capacity < m->count) {
        const size_t room = m->count + m->count / 2 + 16;
        CollectionTops *grown = calloc(1, sizeof(*grown) + (room + 1) * sizeof(grown->row[0]));
        if (!grown) {
            nk_ui_report_screen_cache_error(ui);
            return NULL;
        }
        if (tops) memcpy(grown, tops, sizeof(*tops) + (tops->capacity + 1) * sizeof(tops->row[0]));
        grown->capacity = room;
        nk_ui_set_screen_cache(ui, grown, collection_free_tops);
        tops = grown;
    }
    if (tops->width != width || tops->scale != nk_ui_text_scale(ui)) {
        memset(tops->row, 0, (tops->capacity + 1) * sizeof(tops->row[0]));
        tops->width = width;
        tops->scale = nk_ui_text_scale(ui);
        tops->drawn = 0;
    }
    NkUiTextStyle file = scr_type(NK_UI_FONT_BODY, p->caption, 0);
    NkUiTextStyle reason = scr_type(NK_UI_FONT_BODY_SEMIBOLD, p->body, 0);
    const float guess = ceilf(nk_ui_line_height(ui, &reason) + nk_ui_line_height(ui, &file)) +
                        4 + 2 * COLLECTION_ROW_PAD + 1;
    for (size_t i = 0; i < m->count; ++i) {
        const uint32_t key = collection_key(&m->rows[i]);
        NkUiRect rect;
        if (tops->row[i].key != key) {
            tops->row[i].key = key;
            tops->row[i].height = guess;
        } else if (i >= tops->first && i - tops->first < tops->drawn &&
                   nk_ui_element_rect(ui, COLLECTION_ROW_ID(i), &rect)) {
            tops->row[i].height = rect.h + 1;
        }
        tops->row[i + 1].top = tops->row[i].top + tops->row[i].height;
    }
    return tops;
}

/* How far down the list row `line` starts. */
static float collection_top(const CollectionTops *tops, const CollectionGrid *g, size_t line) {
    return tops ? tops->row[line].top : line * g->height;
}

/* The row with the focus, or SIZE_MAX. */
static size_t collection_focused(const NkUi *ui) {
    const NkUiId focus = nk_ui_focused(ui);
    return focus >= DISC_ID_COLLECTION_ROWS ? (focus - DISC_ID_COLLECTION_ROWS) / 16u : SIZE_MAX;
}

/* The lines on the screen at `offset`, and half a screen more on either side, so that a fast scroll
   and a held key meet rows. */
static void collection_range(const PlayerUiCollectionModel *m, const CollectionGrid *g, const CollectionTops *tops,
                             size_t total, float offset, float above, size_t *from, size_t *to) {
    const float top = offset - above - m->height / 2, bottom = offset + 1.5f * m->height;
    *from = 0;
    if (tops) {
        while (*from + 1 < total && tops->row[*from + 1].top <= top) ++*from;
        for (*to = *from + 1; *to < total && tops->row[*to].top < bottom;) ++*to;
        return;
    }
    if (top > 0) *from = (size_t)(top / g->height);
    if (*from >= total) *from = total - 1;
    *to = (size_t)(bottom / g->height) + 1;
    if (*to > total) *to = total;
}

/* Page Down and the pad's triggers go through the list a screen at a time, and past its end to the
   button under it. Home and End go to its first and its last row. Returns the row to go to. */
static size_t collection_turn(NkUi *ui, const PlayerUiCollectionModel *m, const CollectionGrid *g, float shown) {
    size_t at = collection_focused(ui);
    const size_t page = (size_t)fmaxf(1, floorf(shown / g->height)) * g->columns;
    size_t to = SIZE_MAX;
    NkUiNavDir dir = NK_UI_DIR_NONE;
    bool edge;
    while ((edge = nk_ui_take_event(ui, NK_UI_EV_EDGE, &dir)) || nk_ui_take_event(ui, NK_UI_EV_PAGE, &dir)) {
        const bool down = dir == NK_UI_DIR_DOWN || dir == NK_UI_DIR_RIGHT;
        if (edge) to = down ? m->count - 1 : 0;
        else if (at >= m->count) to = down ? 0 : m->count - 1;
        else if (!down) to = at > page ? at - page : 0;
        else if (at / g->columns < (m->count - 1) / g->columns) to = at + page < m->count ? at + page : m->count - 1;
        else {
            nk_ui_focus(ui, m->button || !m->looking ? PLAYER_UI_ID_DISC_PRIMARY : DISC_ID_COLLECTION + 169);
            return SIZE_MAX;
        }
        at = to;
    }
    return to;
}

void player_ui_collection_window(NkUi *ui, PlayerUiCollectionModel *m) {
    m->first = m->visible = 0;
    if (m->count > COLLECTION_MAX_ROWS) m->count = COLLECTION_MAX_ROWS;
    if (!m->rows) m->count = 0;
    if (!m->count) return;
    const NkUiPageSize p = nk_ui_page(m->width, m->height, nk_ui_text_scale(ui));
    const CollectionGrid g = collection_grid(ui, m, &p);
    CollectionTops *tops = m->details ? collection_tops(ui, m, &p, g.width) : NULL;
    if (m->details && !tops) {
        m->count = 0;
        return;
    }
    /* The rows start under the heading, and both scroll together. */
    NkUiRect content, rows;
    NkUiScrollState scroll = {0};
    float above = 0;
    if (nk_ui_scroll_state(ui, DISC_ID_COLLECTION + 128, &scroll) &&
        nk_ui_element_rect(ui, DISC_ID_COLLECTION + 117, &content) &&
        nk_ui_element_rect(ui, DISC_ID_COLLECTION + 120, &rows))
        above = rows.y - content.y;
    const size_t turned = collection_turn(ui, m, &g, scroll.viewport);
    if (turned < m->count) {
        /* Its row is drawn in this frame, so it can take the focus. */
        const size_t line = turned / g.columns;
        scroll.offset = line ? fminf(above + collection_top(tops, &g, line), scroll.max_offset) : 0;
        nk_ui_scroll_to(ui, DISC_ID_COLLECTION + 128, scroll.offset);
        nk_ui_focus(ui, COLLECTION_ROW_ID(turned));
    }
    const size_t total = (m->count + g.columns - 1) / g.columns;
    size_t from, to, at = collection_focused(ui);
    collection_range(m, &g, tops, total, scroll.offset, above, &from, &to);
    if (at != SIZE_MAX) {
        /* A row with the focus is always drawn, and so is the next one each way, for a move to find. */
        const bool gone = at >= m->count;
        if (gone) at = m->count - 1;
        const size_t line = at / g.columns;
        const bool out = line < from + (from > 0) || line + (to < total) >= to;
        if (out && !gone && scr_scrolled_away(ui, DISC_ID_COLLECTION + 128, COLLECTION_ROW_ID(at))) {
            /* A row in the middle of the screen takes the focus. */
            const float middle = scroll.offset - above + scroll.viewport / 2;
            size_t mid = from;
            while (mid + 1 < to && collection_top(tops, &g, mid + 1) <= middle) ++mid;
            mid = mid * g.columns + at % g.columns;
            nk_ui_focus_scrolled(ui, COLLECTION_ROW_ID(mid < m->count ? mid : m->count - 1));
        } else if (out || gone) {
            /* Another window or text size, or a shorter list: the list goes to it. */
            if (out) {
                scroll.offset = above + collection_top(tops, &g, line);
                nk_ui_scroll_to(ui, DISC_ID_COLLECTION + 128, scroll.offset);
                collection_range(m, &g, tops, total, scroll.offset, above, &from, &to);
            }
            nk_ui_focus_on_page(ui, COLLECTION_ROW_ID(at));
        }
    }
    if (tops) {
        tops->first = from;
        tops->drawn = to - from;
    }
    m->first = from * g.columns;
    m->visible = (to < total ? to * g.columns : m->count) - m->first;
}

/* Keep the whole row tappable. The image comes from the same ICON0 cache as the library. */
static bool collection_row(NkUi *ui, NkUiId id, const NkUiPageSize *p, float width, float height,
                           const PlayerUiCollectionRow *item, bool looking) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fixed(width),
                                 item->reason ? sizing_fit() : sizing_fixed(height), 12);
    row.align_y = NK_UI_ALIGN_CENTER;
    row.padding_left = row.padding_right = 8;
    row.padding_top = row.padding_bottom = COLLECTION_ROW_PAD;
    if (item->reason) {
        row.direction = NK_UI_LAYOUT_COLUMN;
        row.align_y = NK_UI_ALIGN_START;
        row.gap = 4;
        if (nk_ui_begin_container(ui, id, &row, NULL)) {
            nk_ui_register_button(ui, id, NK_UI_BUTTON_READS);
            nk_ui_focus_ring(ui, id, NK_UI_RADIUS_CONTROL);
            NkUiTextStyle file = scr_type(NK_UI_FONT_BODY, p->caption, theme->muted);
            file.wrap = true;
            NkUiTextStyle reason = scr_type(NK_UI_FONT_BODY_SEMIBOLD, p->body, theme->paper);
            reason.wrap = true;
            nk_ui_text(ui, id + 1, item->reason, &reason);
            nk_ui_text(ui, id + 2, nk_ui_text_break_path(ui, item->file, &file, width - 16), &file);
            nk_ui_access_set(ui, id, item->file);
            nk_ui_access_add(ui, id, item->reason);
            nk_ui_end_container(ui);
        }
        return false;
    }
    nk_ui_register_button(ui, id, looking ? NK_UI_BUTTON_READS : NK_UI_BUTTON_NOT_DEFAULT);
    bool focus = nk_ui_button_focused(ui, id);
    NkUiStyle style = {.corner_radius = 8, .fill_rgba =
        !looking && (focus || nk_ui_hovered(ui, id)) ? theme->surface_high : 0};
    if (!nk_ui_begin_container(ui, id, &row, &style)) return false;
    if (focus) nk_ui_focus_ring(ui, id, 8);
    float icon = collection_icon(p);
    NkUiImageArt art = {NULL, item->icon, 1};
    nk_ui_image_art(ui, id + 1, sizing_fixed(icon), sizing_fixed(icon * 5 / 9), &art);
    float box = collection_box(ui);
    float room = width - icon - 28 - (looking ? 0 : box + row.gap);
    NkUiLayout name = layout_make(NK_UI_LAYOUT_COLUMN, sizing_fixed(room), sizing_fit(), 0);
    if (nk_ui_begin_container(ui, id + 2, &name, NULL)) {
        NkUiTextStyle text = scr_type(NK_UI_FONT_BODY_SEMIBOLD, p->body, theme->paper);
        text.wrap = true;
        nk_ui_text(ui, id + 3, nk_ui_text_clamp(ui, item->title, &text, room, 2), &text);
        nk_ui_end_container(ui);
    }
    NkUiLayout check = layout_make(NK_UI_LAYOUT_ROW, sizing_fixed(box), sizing_fixed(box), 0);
    check.align_x = check.align_y = NK_UI_ALIGN_CENTER;
    NkUiStyle mark = {.corner_radius = 5, .border_width = 1,
                      .border_rgba = item->ticked ? theme->accent_dark : theme->muted,
                      .fill_rgba = item->ticked ? theme->accent_dark : theme->surface};
    if (!looking && nk_ui_begin_container(ui, id + 4, &check, &mark)) {
        if (item->ticked) {
            /* A fallback font can leave a narrow checkmark against the left edge. */
            static const NkUiShape strokes[] = {
                {NK_UI_SHAPE_POLY, 0, 0, 4, {3,12, 5,10, 11,16, 9,18}},
                {NK_UI_SHAPE_POLY, 0, 0, 4, {7,16, 19,4, 21,6, 9,18}}
            };
            static const NkUiShapeArt tick = {0, 0, 24, 24, strokes, 2};
            nk_ui_symbol(ui, id + 5, &tick, box, theme->ink);
        }
        nk_ui_end_container(ui);
    }
    nk_ui_end_container(ui);
    nk_ui_access_set(ui, id, item->title);
    if (!looking) nk_ui_access_add(ui, id, item->ticked ? NK_UI_STR(LIBRARY_SELECTED) : NK_UI_STR(COLLECTION_NOT_SELECTED));
    nk_ui_access_add(ui, id, item->file);
    return !looking && nk_ui_take_activation(ui, id);
}

PlayerUiAction player_ui_screen_collection(NkUi *ui, const PlayerUiCollectionModel *model) {
    PlayerUiCollectionModel view = *model;
    const PlayerUiCollectionModel *m = &view;
    if (!view.visible) player_ui_collection_window(ui, &view);
    const NkUiTheme *theme = nk_ui_theme(ui);
    PlayerUiAction answer = {0};
    const NkUiId base = DISC_ID_COLLECTION;
    float z = nk_ui_text_scale(ui);
    NkUiPageSize p = nk_ui_page(m->width, m->height, z);
    const CollectionGrid g = collection_grid(ui, m, &p);
    float width = g.width;
    /* Keep a press that began on Cancel out of Add when the search finishes. */
    const NkUiId close = m->looking || m->button || m->choose ? base + 169 : PLAYER_UI_ID_DISC_PRIMARY;
    nk_ui_page_background(ui, base + 112, (NkUiRect){0,0,m->width,m->height},
                          theme->surface, NULL, !m->performance);
    NkUiLayout page = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_grow(), 0);
    page.align_x = NK_UI_ALIGN_CENTER;
    if (!nk_ui_begin_container(ui, base + 113, &page, NULL)) return answer;
    NkUiLayout bar = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fixed(p.bar), 0);
    bar.padding_left = p.inset;
    bar.align_y = NK_UI_ALIGN_CENTER;
    if (nk_ui_begin_container(ui, base + 114, &bar, NULL)) {
        scr_brand(ui, base + 115, &p, m->width > 260 * z, false);
        nk_ui_end_container(ui);
    }
    scr_rule(ui, base + 116, false, theme->line);
    NkUiLayout body = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_grow(), p.gap);
    body.align_x = NK_UI_ALIGN_CENTER;
    body.scroll = body.scroll_bar = true;
    body.padding_top = body.padding_bottom = p.gap;
    if (!m->count && !m->button) body.align_y = NK_UI_ALIGN_CENTER;
    if (nk_ui_begin_container(ui, base + 128, &body, NULL)) {
        NkUiLayout content = layout_make(NK_UI_LAYOUT_COLUMN, sizing_fixed(width), sizing_fit(), p.gap);
        if (nk_ui_begin_container(ui, base + 117, &content, NULL)) {
            NkUiTextStyle heading = scr_type(NK_UI_FONT_DISPLAY_BOLD, p.name, theme->paper);
            heading.wrap = true;
            if (p.portrait && nk_ui_text_width(ui, m->line, &heading) > width)
                heading = scr_type(NK_UI_FONT_DISPLAY_BOLD, p.body, theme->paper);
            nk_ui_text(ui, base + 118, m->line, &heading);
            if (m->choose) {
                if (scr_command(ui, PLAYER_UI_ID_DISC_PRIMARY, &p, SCR_ADD, NK_UI_STR(COLLECTION_FOLDER),
                                width, NK_UI_BUTTON_PRIMARY, false))
                    answer = collection_action(PLAYER_UI_COLLECTION_FOLDER, 0);
                if (scr_command(ui, base + 160, &p, SCR_GAMES, NK_UI_STR(FLOW_INPUT_CHOOSE_FILES),
                                width, 0, false))
                    answer = collection_action(PLAYER_UI_COLLECTION_FILES, 0);
                if (m->drop_hint) {
                    NkUiTextStyle hint = scr_type(NK_UI_FONT_BODY, p.body, theme->muted);
                    hint.wrap = true;
                    nk_ui_text(ui, base + 119, NK_UI_STR(LIBRARY_DROP_DISC_HINT), &hint);
                }
                if (m->again && scr_row(ui, base + 161, &p, NK_UI_STR(COLLECTION_AGAIN),
                                        NULL, NULL, width, SCR_LINK, 0, SCR_FIND))
                    answer = collection_action(PLAYER_UI_COLLECTION_AGAIN, 0);
                if (m->pending && scr_row(ui, base + 162, &p, NK_UI_STR(COLLECTION_PENDING),
                                          NULL, NULL, width, SCR_LINK, 0, SCR_BOX))
                    answer = collection_action(PLAYER_UI_COLLECTION_PENDING, 0);
            }
            if (m->summary && m->selected &&
                scr_row(ui, base + 163, &p, NK_UI_STR(COLLECTION_PENDING), NULL, NULL,
                        width, SCR_LINK, 0, SCR_BOX))
                answer = collection_action(PLAYER_UI_COLLECTION_PICK_SETUP, 0);
            struct Choice { PlayerUiCollectionOp op; const char *label; } choices[] = {
                {PLAYER_UI_COLLECTION_TICK, m->button ? (m->selected ? NK_UI_STR(COLLECTION_CLEAR) :
                                                                      NK_UI_STR(COLLECTION_SELECT)) : NULL},
                {PLAYER_UI_COLLECTION_DETAILS, m->has_details ? (m->details ? NK_UI_STR(BUILD_HIDE_DETAILS) :
                                                                             NK_UI_STR(ERROR_DETAILS)) : NULL}
            };
            NkUiLayout tools = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), 8);
            NkUiFlowRow flow;
            if ((m->button || m->has_details) &&
                nk_ui_flow_begin(ui, &flow, base + 176, &tools, width)) {
                for (size_t i = 0; i < sizeof(choices)/sizeof(choices[0]); i++) {
                    if (!choices[i].label) continue;
                    NkUiTextStyle label = scr_type(NK_UI_FONT_BODY_SEMIBOLD, p.body, theme->paper);
                    float button = fminf(width, ceilf(nk_ui_text_width(ui, choices[i].label, &label)) + 18);
                    nk_ui_flow_item(ui, &flow, button);
                    if (scr_command(ui, base + 164 + i, &p, SCR_NONE, choices[i].label, button, 0, false))
                        answer = collection_action(choices[i].op, SIZE_MAX);
                }
                nk_ui_flow_end(ui, &flow);
            }
            NkUiLayout rows = layout_make(NK_UI_LAYOUT_COLUMN, sizing_fixed(width), sizing_fit(), 0);
            if (m->count && nk_ui_begin_container(ui, base + 120, &rows, NULL)) {
                const CollectionTops *tops = m->details ? nk_ui_screen_cache_of(ui, collection_free_tops) : NULL;
                const size_t end = m->first + m->visible, last = (m->count + g.columns - 1) / g.columns;
                if (m->first)
                    nk_ui_spacer(ui, base + 123, sizing_fixed(1),
                                 sizing_fixed(collection_top(tops, &g, m->first / g.columns)));
                for (size_t line = m->first; line < end; line += g.columns) {
                    NkUiLayout across = layout_make(NK_UI_LAYOUT_ROW, sizing_fixed(width), sizing_fit(), g.gap);
                    if (!nk_ui_begin_container(ui, COLLECTION_ROW_ID(line) + 8, &across, NULL)) continue;
                    for (size_t i = line; i < end && i < line + g.columns; ++i) {
                        const NkUiId id = COLLECTION_ROW_ID(i);
                        NkUiLayout cell = layout_make(NK_UI_LAYOUT_COLUMN, sizing_fixed(g.column), sizing_fit(), 0);
                        if (!nk_ui_begin_container(ui, id + 7, &cell, NULL)) continue;
                        scr_rule(ui, id + 6, false, theme->line);
                        if (collection_row(ui, id, &p, g.column, g.height - 1, &m->rows[i], m->looking))
                            answer = collection_action(PLAYER_UI_COLLECTION_TICK, m->rows[i].index);
                        nk_ui_end_container(ui);
                    }
                    nk_ui_end_container(ui);
                }
                if (end < m->count)
                    nk_ui_spacer(ui, base + 124, sizing_fixed(1),
                                 sizing_fixed(collection_top(tops, &g, last) - collection_top(tops, &g, end / g.columns)));
                nk_ui_end_container(ui);
            }
            nk_ui_end_container(ui);
        }
        nk_ui_end_container(ui);
    }
    if (!m->saving) {
        scr_rule(ui, base + 121, false, theme->line);
        width = fminf(width, 760 * p.base * sqrtf(z));
        bool stack = m->button && width < 250 * z;
        NkUiLayout foot = layout_make(stack ? NK_UI_LAYOUT_COLUMN : NK_UI_LAYOUT_ROW,
                                      sizing_fixed(width), sizing_fit(), 10);
        foot.padding_top = foot.padding_bottom = p.gap;
        foot.align_x = NK_UI_ALIGN_CENTER;
        if (nk_ui_begin_container(ui, base + 122, &foot, NULL)) {
            if (m->button && scr_command(ui, PLAYER_UI_ID_DISC_PRIMARY, &p, SCR_NONE, m->button,
                                        stack ? width : width * .62f, m->selected ? NK_UI_BUTTON_PRIMARY :
                                        NK_UI_BUTTON_DISABLED, false))
                answer = collection_action(m->result ? PLAYER_UI_COLLECTION_SETUP : PLAYER_UI_COLLECTION_ADD, 0);
            if (scr_command(ui, close, &p, SCR_NONE, m->result ? NK_UI_STR(LIBRARY_DONE) : NK_UI_STR(DISC_CANCEL),
                            m->button && !stack ? width * .38f - 10 : width,
                            m->result && !m->button ? NK_UI_BUTTON_PRIMARY : 0, false))
                answer = collection_action(PLAYER_UI_COLLECTION_CLOSE, 0);
            nk_ui_access_add(ui, close, m->line);
            nk_ui_end_container(ui);
        }
    }
    nk_ui_end_container(ui);
    return answer;
}
