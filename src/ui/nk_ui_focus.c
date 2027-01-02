/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#include "nk_ui_focus.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* Direction scoring: score = main + 2 * cross, lower wins.
   Horizontal moves: main is the center distance along x; cross is 0 when the rows
   overlap and the center distance along y otherwise.
   Vertical moves first choose the next row. Only controls on that row compete
   by distance and column alignment. Ties go to reading order (top, then left,
   then declaration order). An entry that names its up or down neighbour moves there
   instead, when that neighbour can take focus. An entry clipped away whole by its scroll
   container is a candidate only for moves from inside that container, and Down takes
   one cut off at the container's foot before anything under the container. */
#define NK_UI_FOCUS_EPS 0.01f
#define NK_UI_FOCUS_TIE 0.0001f
#define NK_UI_FOCUS_COLUMN_WEIGHT 0.3f
#define NK_UI_FOCUS_CROSS_WEIGHT 2.0f
/* Layouts after a focus change that bring the focused entry into view again: the one the
   change itself shapes, and the one after the scroll that answers it. */
#define NK_UI_FOCUS_REVEAL_FRAMES 2
/* A page's first layouts, which no focus scrolls (nk_ui_focus_open_page): the one its controls
   are first placed in, and the two in which text sized from the layout before it settles. */
#define NK_UI_FOCUS_OPENING_FRAMES 3
/* Entries a frame may name a context for (nk_ui_focus_reveal_with). */
#define NK_UI_FOCUS_MAX_CONTEXTS 16
/* What a scroll into view shows besides the entry: its context (#4521), and the top of a
   container whose first control it is (#5337). A move or Tab shows both, a pointer press
   neither, and focus the host or a vanished control hands over shows the context only.
   NK_UI_FOCUS_BARE leaves out the margin for the focus ring. */
#define NK_UI_FOCUS_SHOW_CONTEXT 1u
#define NK_UI_FOCUS_SHOW_TOP 2u
#define NK_UI_FOCUS_BARE 4u
#define NK_UI_FOCUS_SHOW_BY_MOVE (NK_UI_FOCUS_SHOW_CONTEXT | NK_UI_FOCUS_SHOW_TOP)

/* An entry whose scroll into view shows a larger element around it too: a card's heading and
   text with its buttons (#4521). rect is where the last layout put the context. */
typedef struct {
    NkUiId id;
    NkUiId context;
    NkUiRect rect;
    bool placed;
} NkUiFocusContext;

struct NkUiFocusGraph {
    NkUiFocusEntry *entries;
    size_t count;
    size_t capacity;
    NkUiFocusScroller *scrollers;
    size_t scroller_count;
    size_t scroller_capacity;
    NkUiId focused;
    NkUiId memory[NK_UI_FOCUS_MAX_SCOPES];
    /* The scrolls that bring the focused entry into view, innermost container first. */
    size_t scroll_count;
    NkUiFocusScrollRequest scroll[NK_UI_FOCUS_SCROLL_DEPTH];
    /* Layouts still to come after a focus change on which the entry is brought into view
       again (nk_ui_focus_place). */
    int reveal_frames;
    /* What those layouts, and the move or press before them, show with the entry
       (NK_UI_FOCUS_SHOW_CONTEXT, NK_UI_FOCUS_SHOW_TOP): nothing after a press, which must not
       move what it is on. */
    unsigned reveal_show;
    /* What a scroll into view shows around the entry (nk_ui_focus_set_reveal_margin). */
    float reveal_margin;
    /* The focused entry at the last layout: where it sat in its containers' content (its
       rect with their scrolls added, so a scroll alone does not move it), and whether that
       layout showed it whole or brought it into view (nk_ui_focus_place). */
    NkUiId placed;
    NkUiRect placed_rect;
    bool placed_shown;
    /* Where that layout put it in its innermost container, that container in the next one
       out, and so on: what a control under a pointer is held in place by. */
    float placed_top[NK_UI_FOCUS_SCROLL_DEPTH];
    /* The entry a pointer pressed, while it keeps the focus and no key has moved it. */
    NkUiId pressed;
    /* Layouts still to come in which a page that opened stays at its top. */
    int opening_frames;
    /* The focused entry as the last frame ended: what its stand-in is measured from when the
       entry goes or turns off (nk_ui_focus_stand_in). */
    NkUiId last;
    NkUiRect last_rect;
    NkUiId last_scroller;
    /* The entries inside a scroll container as the last frame ended: a page that still has
       most of them is the same page. */
    NkUiId *last_page;
    size_t last_page_count;
    size_t last_page_capacity;
    NkUiFocusContext contexts[NK_UI_FOCUS_MAX_CONTEXTS];
    size_t context_count;
};

static bool nk_ui_focus_scroll_for(const NkUiFocusScroller *s, bool top, NkUiRect *rect,
                                   NkUiFocusScrollRequest *request);
static size_t nk_ui_focus_reveal(const NkUiFocusGraph *graph, NkUiId id, unsigned show,
                                 NkUiFocusScrollRequest *out, size_t cap);
static void nk_ui_focus_commit(NkUiFocusGraph *graph, NkUiId id, int scope, unsigned show);

static bool nk_ui_focus_rect_valid(NkUiRect r) {
    return isfinite(r.x) && isfinite(r.y) && isfinite(r.w) && isfinite(r.h) &&
           r.w >= 0.0f && r.h >= 0.0f && isfinite(r.x + r.w) && isfinite(r.y + r.h);
}

static float nk_ui_focus_cx(NkUiRect r) { return r.x + r.w * 0.5f; }
static float nk_ui_focus_cy(NkUiRect r) { return r.y + r.h * 0.5f; }

/* A long caption at large type can make even a button taller than the
   viewport. Read the rest before moving on, retaining Left and Right. */
static bool nk_ui_focus_has_more(const NkUiFocusEntry *e, const NkUiFocusScroller *s) {
    return s && ((e->flags & NK_UI_FOCUS_READS) || e->rect.h > s->viewport.h);
}

/* Measure a tall control at the edge a vertical move meets or leaves.
   Its centre may lie beyond a fixed header or footer. */
static float nk_ui_focus_edge_y(const NkUiFocusEntry *e, bool foot, const NkUiFocusScroller *s) {
    if (!(e->flags & NK_UI_FOCUS_READS) && !nk_ui_focus_has_more(e, s)) {
        return nk_ui_focus_cy(e->rect);
    }
    return foot ? e->rect.y + e->rect.h : e->rect.y;
}

static bool nk_ui_focus_overlap(float a0, float a1, float b0, float b1) {
    return a0 < b1 && b0 < a1;
}

static bool nk_ui_focus_enabled(const NkUiFocusEntry *e) {
    return (e->flags & NK_UI_FOCUS_DISABLED) == 0u;
}

/* Index of the entry with this id, or -1. */
static long nk_ui_focus_find(const NkUiFocusEntry *entries, size_t count, NkUiId id) {
    size_t i;
    if (id == 0u) {
        return -1;
    }
    for (i = 0; i < count; ++i) {
        if (entries[i].id == id) {
            return (long)i;
        }
    }
    return -1;
}

/* Highest scope that holds an enabled entry, or -1. */
static int nk_ui_focus_top_scope(const NkUiFocusEntry *entries, size_t count) {
    int top = -1;
    size_t i;
    for (i = 0; i < count; ++i) {
        if (nk_ui_focus_enabled(&entries[i]) && (int)entries[i].scope > top) {
            top = (int)entries[i].scope;
        }
    }
    return top;
}

static const NkUiFocusScroller *nk_ui_focus_scroller(const NkUiFocusScroller *scrollers,
                                                     size_t scroller_count, NkUiId id) {
    size_t i;
    for (i = 0; id != 0u && scrollers != NULL && i < scroller_count; ++i) {
        if (scrollers[i].id == id) {
            return &scrollers[i];
        }
    }
    return NULL;
}

/* Whether scroll container `inner` is `outer` or sits inside it. */
static bool nk_ui_focus_scroller_inside(const NkUiFocusScroller *scrollers,
                                        size_t scroller_count, NkUiId inner, NkUiId outer) {
    int depth;
    for (depth = 0; inner != 0u && depth < NK_UI_FOCUS_SCROLL_DEPTH; ++depth) {
        const NkUiFocusScroller *s;
        if (inner == outer) {
            return true;
        }
        s = nk_ui_focus_scroller(scrollers, scroller_count, inner);
        inner = s != NULL ? s->parent : 0u;
    }
    return false;
}

static bool nk_ui_focus_in_viewport(NkUiRect rect, const NkUiFocusScroller *s) {
    return nk_ui_focus_overlap(rect.y, rect.y + rect.h, s->viewport.y,
                               s->viewport.y + s->viewport.h) &&
           nk_ui_focus_overlap(rect.x, rect.x + rect.w, s->viewport.x,
                               s->viewport.x + s->viewport.w);
}

/* Whether a move from `from` may land on `cand`: an entry that its scroll container clips
   away whole is reached only from inside that container (its neighbours scroll it into
   view), never from a control outside it, which would jump to something not on screen. A
   control in a container nested in that one is inside it: the last row of a list in a page
   that scrolls reaches the button under the list, though the page has it out of view. A
   container that shows none of its controls (a page body scrolled to a stretch of text) has
   nothing on screen to enter by, so there its clipped controls are targets as they were
   before, and the one a move lands on is scrolled into view. Each container around the
   entry is judged the same way, out to the first one that holds `from`: a row its list
   shows is still not on screen when the page the list sits in has the whole list out of
   view. */
static bool nk_ui_focus_on_screen_for(const NkUiFocusEntry *entries, size_t count,
                                      const NkUiFocusEntry *from, const NkUiFocusEntry *cand,
                                      const NkUiFocusScroller *scrollers,
                                      size_t scroller_count) {
    NkUiId container = cand->scroller;
    int depth;
    if (scrollers == NULL) {
        return true;
    }
    for (depth = 0; container != 0u && depth < NK_UI_FOCUS_SCROLL_DEPTH; ++depth) {
        const NkUiFocusScroller *s;
        size_t i;
        if (nk_ui_focus_scroller_inside(scrollers, scroller_count, from->scroller,
                                        container)) {
            return true;
        }
        s = nk_ui_focus_scroller(scrollers, scroller_count, container);
        if (s == NULL) {
            return true;
        }
        if (!nk_ui_focus_in_viewport(cand->rect, s)) {
            for (i = 0; i < count; ++i) {
                const NkUiFocusEntry *e = &entries[i];
                if (e != from && nk_ui_focus_enabled(e) && e->scope == cand->scope &&
                    (e->flags & NK_UI_FOCUS_POINTER_ONLY) == 0u &&
                    nk_ui_focus_scroller_inside(scrollers, scroller_count, e->scroller,
                                                container) &&
                    nk_ui_focus_in_viewport(e->rect, s)) {
                    return false;
                }
            }
        }
        container = s->parent;
    }
    return true;
}

/* A partially visible list row can extend behind the tabs above it. Only
   the part inside the list counts as being beside another control. */
static bool nk_ui_focus_same_row(const NkUiFocusEntry *a, const NkUiFocusEntry *b,
                                 const NkUiFocusScroller *scrollers, size_t count) {
    float top = a->rect.y > b->rect.y ? a->rect.y : b->rect.y;
    float bottom = a->rect.y + a->rect.h;
    if (bottom > b->rect.y + b->rect.h) bottom = b->rect.y + b->rect.h;
    if (top >= bottom || a->scroller == b->scroller) return top < bottom;
    for (int side = 0; side < 2; ++side) {
        NkUiId id = side ? b->scroller : a->scroller;
        for (int depth = 0; id && depth < NK_UI_FOCUS_SCROLL_DEPTH; ++depth) {
            const NkUiFocusScroller *s = nk_ui_focus_scroller(scrollers, count, id);
            if (!s) break;
            if (top < s->viewport.y) top = s->viewport.y;
            if (bottom > s->viewport.y + s->viewport.h) bottom = s->viewport.y + s->viewport.h;
            if (top >= bottom) return false;
            id = s->parent;
        }
    }
    return true;
}

/* From outside a list, its rows lie between its header and footer,
   even when the list shows only text. */
static float nk_ui_focus_list_y(float y, const NkUiFocusScroller *s) {
    return s ? fminf(s->viewport.y + s->viewport.h, fmaxf(s->viewport.y, y)) : y;
}

/* The best entry by position for a move `dir` from `current`, or -1. With `within`, only an
   entry in that scroll container counts. */
static long nk_ui_focus_nearest(const NkUiFocusEntry *entries, size_t count,
                                size_t current, NkUiNavDir dir, NkUiId within,
                                const NkUiFocusScroller *scrollers, size_t scroller_count) {
    const NkUiFocusEntry *from = &entries[current];
    float from_cx = nk_ui_focus_cx(from->rect);
    bool horizontal = dir == NK_UI_DIR_LEFT || dir == NK_UI_DIR_RIGHT;
    const NkUiFocusScroller *a = horizontal ? NULL :
        nk_ui_focus_scroller(scrollers, scroller_count, from->scroller);
    float from_cy = nk_ui_focus_edge_y(from, dir == NK_UI_DIR_DOWN, a);
    long best = -1;
    float best_score = 0.0f;
    size_t i;
    for (i = 0; i < count; ++i) {
        const NkUiFocusEntry *cand = &entries[i];
        float dx;
        float dy;
        float main_axis;
        float cross;
        float score;
        bool in_half_plane;
        if (i == current || !nk_ui_focus_enabled(cand) || cand->scope != from->scope ||
            (cand->flags & NK_UI_FOCUS_POINTER_ONLY) != 0u ||
            (within != 0u && !nk_ui_focus_scroller_inside(scrollers, scroller_count,
                                                          cand->scroller, within)) ||
            !nk_ui_focus_on_screen_for(entries, count, from, cand, scrollers, scroller_count)) {
            continue;
        }
        dx = nk_ui_focus_cx(cand->rect) - from_cx;
        const NkUiFocusScroller *b = horizontal || from->scroller == cand->scroller ? NULL :
            nk_ui_focus_scroller(scrollers, scroller_count, cand->scroller);
        dy = nk_ui_focus_list_y(nk_ui_focus_edge_y(cand, dir == NK_UI_DIR_UP, b), b) - from_cy;
        switch (dir) {
        case NK_UI_DIR_RIGHT: in_half_plane = dx > NK_UI_FOCUS_EPS; break;
        case NK_UI_DIR_LEFT: in_half_plane = dx < -NK_UI_FOCUS_EPS; break;
        case NK_UI_DIR_DOWN: in_half_plane = dy > NK_UI_FOCUS_EPS; break;
        default: in_half_plane = dy < -NK_UI_FOCUS_EPS; break;
        }
        if (!in_half_plane || (horizontal && (cand->flags & NK_UI_FOCUS_READS) != 0u)) {
            continue;
        }
        if (horizontal) {
            bool same_row = nk_ui_focus_same_row(from, cand, scrollers, scroller_count);
            /* If only the clipped part overlaps, this is not a diagonal
               neighbour either, even for a narrow button between tabs. */
            if (!same_row && ((from->flags & NK_UI_FOCUS_ROW_MEMBER) ||
                nk_ui_focus_overlap(from->rect.y, from->rect.y + from->rect.h,
                                    cand->rect.y, cand->rect.y + cand->rect.h))) {
                continue;
            }
            /* A control on another row that sits under or over the source is reached
               with up and down. Left and right must not pick it just because the
               centres differ by a few pixels, which a change of label width can do. */
            if (!same_row && nk_ui_focus_overlap(from->rect.x, from->rect.x + from->rect.w,
                                                 cand->rect.x, cand->rect.x + cand->rect.w)) {
                continue;
            }
            main_axis = fabsf(dx);
            cross = same_row ? 0.0f : fabsf(dy);
        } else {
            /* Left and Right cross parallel columns, whether they share
               a page or scroll independently. Stacked panels stay connected. */
            if ((from->flags & NK_UI_FOCUS_COLUMN_MASK) && (cand->flags & NK_UI_FOCUS_COLUMN_MASK) &&
                ((from->flags ^ cand->flags) & NK_UI_FOCUS_COLUMN_MASK)) continue;
            if (a && b && nk_ui_focus_overlap(a->viewport.y, a->viewport.y + a->viewport.h,
                                              b->viewport.y, b->viewport.y + b->viewport.h) &&
                !nk_ui_focus_overlap(a->viewport.x, a->viewport.x + a->viewport.w,
                                     b->viewport.x, b->viewport.x + b->viewport.w)) continue;
            bool same_col = nk_ui_focus_overlap(from->rect.x, from->rect.x + from->rect.w,
                                                cand->rect.x, cand->rect.x + cand->rect.w);
            /* Different button heights can put two centres on the same row
               a few pixels apart. Leave those neighbours to Left and Right. */
            if (!same_col && cand->scroller == from->scroller &&
                nk_ui_focus_overlap(from->rect.y, from->rect.y + from->rect.h,
                                    cand->rect.y, cand->rect.y + cand->rect.h)) continue;
            if (best >= 0 && !nk_ui_focus_same_row(&entries[best], cand, scrollers, scroller_count)) {
                float row = cand->rect.y, other = entries[best].rect.y;
                if (entries[best].scroller != cand->scroller) {
                    row = nk_ui_focus_list_y(row, b);
                    other = nk_ui_focus_list_y(other, nk_ui_focus_scroller(
                        scrollers, scroller_count, entries[best].scroller));
                }
                bool nearer = dir == NK_UI_DIR_DOWN ? row < other : row > other;
                if (!nearer) continue;
                best = -1;
            }
            main_axis = fabsf(dy);
            /* Within one panel a wide button may straddle two neighbours.
               Prefer the one directly under its centre. A header or
               footer can span several panels and keeps distance scoring. */
            bool aligned = from->scroller && from->scroller == cand->scroller &&
                           from_cx >= cand->rect.x && from_cx < cand->rect.x + cand->rect.w;
            cross = aligned ? 0 : same_col ? NK_UI_FOCUS_COLUMN_WEIGHT * fabsf(dx) : fabsf(dx);
        }
        score = main_axis + NK_UI_FOCUS_CROSS_WEIGHT * cross;
        if (best < 0 || score < best_score - NK_UI_FOCUS_TIE) {
            best = (long)i;
            best_score = score;
        } else if (score <= best_score + NK_UI_FOCUS_TIE) {
            const NkUiFocusEntry *best_entry = &entries[best];
            float best_cy = nk_ui_focus_cy(best_entry->rect);
            float best_cx = nk_ui_focus_cx(best_entry->rect);
            float cand_cy = nk_ui_focus_cy(cand->rect);
            float cand_cx = nk_ui_focus_cx(cand->rect);
            /* A tie in score goes to the candidate that reads first: higher, then
               further left. */
            if (cand_cy < best_cy - NK_UI_FOCUS_TIE ||
                (fabsf(cand_cy - best_cy) <= NK_UI_FOCUS_TIE &&
                 cand_cx < best_cx - NK_UI_FOCUS_TIE)) {
                best = (long)i;
                best_score = score;
            }
        }
    }
    return best;
}

static long nk_ui_focus_pick(const NkUiFocusEntry *entries, size_t count,
                             size_t current, NkUiNavDir dir,
                             const NkUiFocusScroller *scrollers, size_t scroller_count) {
    const NkUiFocusEntry *from = &entries[current];
    const bool horizontal = dir == NK_UI_DIR_LEFT || dir == NK_UI_DIR_RIGHT;
    NkUiId container = from->scroller;
    long best;
    int depth;
    if (!horizontal && dir != NK_UI_DIR_UP && dir != NK_UI_DIR_DOWN) {
        return -1;
    }
    if (horizontal && (from->flags & NK_UI_FOCUS_OWNS_HORIZONTAL) != 0u) {
        return -1;
    }
    /* A named neighbour wins over position (the tab strip's active tab, however far to the
       side it sits from a full-width row; the row beside in a second column). */
    {
        NkUiId named = dir == NK_UI_DIR_UP ? from->up : dir == NK_UI_DIR_DOWN ? from->down
                       : dir == NK_UI_DIR_LEFT ? from->left : from->right;
        long to = named != 0u ? nk_ui_focus_find(entries, count, named) : -1;
        if (to >= 0 && (size_t)to != current && nk_ui_focus_enabled(&entries[to]) &&
            entries[to].scope == from->scope &&
            (entries[to].flags & NK_UI_FOCUS_POINTER_ONLY) == 0u) {
            return to;
        }
    }
    best = nk_ui_focus_nearest(entries, count, current, dir, 0u, scrollers, scroller_count);
    /* Finish the rows clipped at either end before leaving a scrolling
       panel for its header or footer. */
    for (depth = 0; !horizontal && best >= 0 && container != 0u &&
                    depth < NK_UI_FOCUS_SCROLL_DEPTH; ++depth) {
        const NkUiFocusScroller *s = nk_ui_focus_scroller(scrollers, scroller_count, container);
        long cut;
        if (s == NULL || nk_ui_focus_scroller_inside(scrollers, scroller_count,
                                                     entries[best].scroller, container)) {
            break;
        }
        cut = nk_ui_focus_nearest(entries, count, current, dir, container, scrollers,
                                  scroller_count);
        /* From an entry scrolled out of view behind the header, Down does not go to the header, nor
           Up to the footer from one behind that. */
        if (cut >= 0 && (dir == NK_UI_DIR_DOWN
                ? entries[best].rect.y + entries[best].rect.h <= s->viewport.y + NK_UI_FOCUS_EPS
                : entries[best].rect.y >= s->viewport.y + s->viewport.h - NK_UI_FOCUS_EPS)) {
            return cut;
        }
        if (cut >= 0 && (dir == NK_UI_DIR_UP
                ? (entries[cut].scroller == container || nk_ui_focus_in_viewport(entries[cut].rect, s)) &&
                  entries[cut].rect.y < s->viewport.y - NK_UI_FOCUS_EPS
                : entries[cut].rect.y + entries[cut].rect.h >
                  s->viewport.y + s->viewport.h + NK_UI_FOCUS_EPS)) {
            return cut;
        }
        container = s->parent;
    }
    return best;
}

NkUiId nk_ui_focus_directional(const NkUiFocusEntry *entries, size_t count,
                               NkUiId current, NkUiNavDir direction) {
    long cur;
    long next;
    if (entries == NULL) {
        return current;
    }
    cur = nk_ui_focus_find(entries, count, current);
    if (cur < 0) {
        return current;
    }
    next = nk_ui_focus_pick(entries, count, (size_t)cur, direction, NULL, 0u);
    return next >= 0 ? entries[next].id : current;
}

NkUiFocusGraph *nk_ui_focus_graph_create(void) {
    return (NkUiFocusGraph *)calloc(1, sizeof(NkUiFocusGraph));
}

void nk_ui_focus_set_reveal_margin(NkUiFocusGraph *graph, float margin) {
    if (graph == NULL) {
        return;
    }
    graph->reveal_margin = isfinite(margin) && margin > 0.0f ? margin : 0.0f;
}

/* Entry idx's rect with the reveal margin around it (none with NK_UI_FOCUS_BARE): what a scroll
   into view shows. With NK_UI_FOCUS_SHOW_CONTEXT, an entry that names a context
   (nk_ui_focus_reveal_with) shows it too, or, where both do not fit every container around the
   entry, the entry and as much of the context above it as fits. */
static NkUiRect nk_ui_focus_reveal_rect(const NkUiFocusGraph *graph, long idx, unsigned show) {
    const bool context = (show & NK_UI_FOCUS_SHOW_CONTEXT) != 0u;
    NkUiRect rect = graph->entries[idx].rect;
    float m = (show & NK_UI_FOCUS_BARE) != 0u ? 0.0f : graph->reveal_margin;
    size_t i;
    for (i = 0; context && i < graph->context_count; ++i) {
        const NkUiFocusContext *c = &graph->contexts[i];
        const NkUiFocusScroller *s;
        float y0, y1;
        int depth;
        if (c->id != graph->entries[idx].id || !c->placed) {
            continue;
        }
        y0 = fminf(rect.y, c->rect.y);
        y1 = fmaxf(rect.y + rect.h, c->rect.y + c->rect.h);
        s = nk_ui_focus_scroller(graph->scrollers, graph->scroller_count,
                                 graph->entries[idx].scroller);
        for (depth = 0; s != NULL && depth < NK_UI_FOCUS_SCROLL_DEPTH; ++depth) {
            /* The entry stays whole: the context below it gives way first, then from its top. */
            float room = s->viewport.h - 2.0f * m;
            if (y1 - y0 > room) {
                y1 = rect.y + rect.h;
                if (y1 - y0 > room) y0 = fminf(rect.y, y1 - room);
            }
            s = nk_ui_focus_scroller(graph->scrollers, graph->scroller_count, s->parent);
        }
        rect.y = y0;
        rect.h = y1 - y0;
        break;
    }
    rect.x -= m;
    rect.y -= m;
    rect.w += m * 2.0f;
    rect.h += m * 2.0f;
    return rect;
}

void nk_ui_focus_graph_destroy(NkUiFocusGraph *graph) {
    if (graph == NULL) {
        return;
    }
    free(graph->entries);
    free(graph->scrollers);
    free(graph->last_page);
    free(graph);
}

void nk_ui_focus_begin_frame(NkUiFocusGraph *graph) {
    if (graph == NULL) {
        return;
    }
    graph->count = 0;
    graph->scroller_count = 0;
    graph->context_count = 0;
}

bool nk_ui_focus_register(NkUiFocusGraph *graph, const NkUiFocusEntry *entry) {
    if (graph == NULL || entry == NULL || entry->id == 0u ||
        entry->scope >= NK_UI_FOCUS_MAX_SCOPES || !nk_ui_focus_rect_valid(entry->rect) ||
        nk_ui_focus_find(graph->entries, graph->count, entry->id) >= 0) {
        return false;
    }
    if (graph->count == graph->capacity) {
        size_t capacity = graph->capacity != 0u ? graph->capacity * 2u : 32u;
        NkUiFocusEntry *grown;
        if (capacity < graph->capacity) {
            return false;
        }
        grown = (NkUiFocusEntry *)realloc(graph->entries, capacity * sizeof(*grown));
        if (grown == NULL) {
            return false;
        }
        graph->entries = grown;
        graph->capacity = capacity;
    }
    graph->entries[graph->count++] = *entry;
    return true;
}

bool nk_ui_focus_link_beside(NkUiFocusGraph *graph, NkUiId id, NkUiId left, NkUiId right) {
    long at = graph != NULL && id != 0u ? nk_ui_focus_find(graph->entries, graph->count, id) : -1;
    if (at < 0) {
        return false;
    }
    graph->entries[at].left = left;
    graph->entries[at].right = right;
    return true;
}

bool nk_ui_focus_mark_changes(NkUiFocusGraph *graph, NkUiId id) {
    long at = graph != NULL && id != 0u ? nk_ui_focus_find(graph->entries, graph->count, id) : -1;
    if (at < 0) {
        return false;
    }
    graph->entries[at].flags |= NK_UI_FOCUS_CHANGES;
    return true;
}

bool nk_ui_focus_reveal_with(NkUiFocusGraph *graph, NkUiId id, NkUiId context) {
    size_t i;
    if (graph == NULL || id == 0u || context == 0u || context == id ||
        nk_ui_focus_find(graph->entries, graph->count, id) < 0) {
        return false;
    }
    for (i = 0; i < graph->context_count; ++i) {
        if (graph->contexts[i].id == id) {
            graph->contexts[i].context = context;
            graph->contexts[i].placed = false;
            return true;
        }
    }
    if (graph->context_count == NK_UI_FOCUS_MAX_CONTEXTS) {
        return false;
    }
    graph->contexts[graph->context_count].id = id;
    graph->contexts[graph->context_count].context = context;
    graph->contexts[graph->context_count].placed = false;
    ++graph->context_count;
    return true;
}

bool nk_ui_focus_register_scroller(NkUiFocusGraph *graph, const NkUiFocusScroller *scroller) {
    size_t i;
    if (graph == NULL || scroller == NULL || scroller->id == 0u ||
        !nk_ui_focus_rect_valid(scroller->viewport) || !isfinite(scroller->scroll_x) ||
        !isfinite(scroller->scroll_y) || !isfinite(scroller->content_w) ||
        !isfinite(scroller->content_h)) {
        return false;
    }
    for (i = 0; i < graph->scroller_count; ++i) {
        if (graph->scrollers[i].id == scroller->id) {
            return false;
        }
    }
    if (graph->scroller_count == graph->scroller_capacity) {
        size_t capacity = graph->scroller_capacity != 0u ? graph->scroller_capacity * 2u : 8u;
        NkUiFocusScroller *grown = (NkUiFocusScroller *)realloc(
            graph->scrollers, capacity * sizeof(*grown));
        if (grown == NULL) {
            return false;
        }
        graph->scrollers = grown;
        graph->scroller_capacity = capacity;
    }
    graph->scrollers[graph->scroller_count++] = *scroller;
    return true;
}

/* Picks the focus for a scope with no valid focus: its remembered id, a DEFAULT
   entry, then its first enabled entry. Returns 0 when the scope is empty. */
static NkUiId nk_ui_focus_enter_scope(const NkUiFocusGraph *graph, int scope) {
    long found;
    size_t i;
    if (scope < 0) {
        return 0u;
    }
    found = nk_ui_focus_find(graph->entries, graph->count, graph->memory[scope]);
    if (found >= 0 && nk_ui_focus_enabled(&graph->entries[found]) &&
        (int)graph->entries[found].scope == scope &&
        (graph->entries[found].flags & NK_UI_FOCUS_POINTER_ONLY) == 0u) {
        return graph->entries[found].id;
    }
    for (i = 0; i < graph->count; ++i) {
        const NkUiFocusEntry *e = &graph->entries[i];
        if ((int)e->scope == scope && nk_ui_focus_enabled(e) &&
            (e->flags & NK_UI_FOCUS_DEFAULT) != 0u &&
            (e->flags & NK_UI_FOCUS_POINTER_ONLY) == 0u) {
            return e->id;
        }
    }
    for (i = 0; i < graph->count; ++i) {
        const NkUiFocusEntry *e = &graph->entries[i];
        if ((int)e->scope == scope && nk_ui_focus_enabled(e) &&
            (e->flags & (NK_UI_FOCUS_NO_DEFAULT | NK_UI_FOCUS_POINTER_ONLY)) == 0u) {
            return e->id;
        }
    }
    return 0u;
}

/* The scope's first enabled entry that keys can reach, a destructive one included. */
static NkUiId nk_ui_focus_first_enabled(const NkUiFocusGraph *graph, int scope) {
    size_t i;
    for (i = 0; i < graph->count; ++i) {
        const NkUiFocusEntry *e = &graph->entries[i];
        if ((int)e->scope == scope && nk_ui_focus_enabled(e) &&
            (e->flags & NK_UI_FOCUS_POINTER_ONLY) == 0u) {
            return e->id;
        }
    }
    return 0u;
}

/* Entry idx's rect in its containers' content: each container's scroll added back, so the
   rect changes when the layout moves the entry and not when a container scrolls. Called
   with the scrolls as registered, which are the ones the containers were laid out with: a
   scroll asked for while the frame is built reaches the layout only on the next frame, while
   nk_ui_focus_place already reads it. */
static NkUiRect nk_ui_focus_content_rect(const NkUiFocusGraph *graph, long idx) {
    NkUiRect rect = graph->entries[idx].rect;
    const NkUiFocusScroller *s = nk_ui_focus_scroller(graph->scrollers, graph->scroller_count,
                                                      graph->entries[idx].scroller);
    int depth;
    for (depth = 0; s != NULL && depth < NK_UI_FOCUS_SCROLL_DEPTH; ++depth) {
        rect.x += s->scroll_x;
        rect.y += s->scroll_y;
        s = nk_ui_focus_scroller(graph->scrollers, graph->scroller_count, s->parent);
    }
    return rect;
}

/* Where entry idx sits in its innermost container's content, that container in the next one's,
   and so on out, by this layout: the containers' rects are the new ones, their scrolls the ones
   they were laid out with. */
static void nk_ui_focus_content_tops(const NkUiFocusGraph *graph, long idx,
                                     bool (*rect_of)(void *user, NkUiId id, NkUiRect *rect),
                                     void *user, float *top) {
    const NkUiFocusScroller *s = nk_ui_focus_scroller(graph->scrollers, graph->scroller_count,
                                                      graph->entries[idx].scroller);
    float y = graph->entries[idx].rect.y;
    int depth;
    for (depth = 0; s != NULL && depth < NK_UI_FOCUS_SCROLL_DEPTH; ++depth) {
        NkUiRect view;
        if (!rect_of(user, s->id, &view) || !nk_ui_focus_rect_valid(view)) view = s->viewport;
        top[depth] = y - view.y + s->scroll_y;
        y = view.y;
        s = nk_ui_focus_scroller(graph->scrollers, graph->scroller_count, s->parent);
    }
}

static bool nk_ui_focus_rect_differs(NkUiRect a, NkUiRect b) {
    return fabsf(a.x - b.x) > NK_UI_FOCUS_EPS || fabsf(a.y - b.y) > NK_UI_FOCUS_EPS ||
           fabsf(a.w - b.w) > NK_UI_FOCUS_EPS || fabsf(a.h - b.h) > NK_UI_FOCUS_EPS;
}

/* Remembers where this layout put the focused entry in its content (laid, or none when it
   is not registered), and whether it is in view: brought into view by this layout, or
   needing no scroll to be shown whole. */
static void nk_ui_focus_note_placed(NkUiFocusGraph *graph, const NkUiRect *laid,
                                    bool revealed) {
    NkUiFocusScrollRequest unused[NK_UI_FOCUS_SCROLL_DEPTH];
    if (graph->focused == 0u || laid == NULL) {
        graph->placed = 0u;
        graph->placed_shown = false;
        return;
    }
    graph->placed = graph->focused;
    graph->placed_rect = *laid;
    graph->placed_shown = revealed ||
        nk_ui_focus_reveal(graph, graph->focused,
                           graph->focused == graph->pressed ? NK_UI_FOCUS_BARE : 0u, unused,
                           NK_UI_FOCUS_SCROLL_DEPTH) == 0u;
}

/* Asks for the scrolls that bring the focused entry into view. One a pointer pressed asks for
   none while it is whole in view, with or without room for its ring, so a press never moves
   the page under the pointer (#4833). */
static void nk_ui_focus_show(NkUiFocusGraph *graph, unsigned show) {
    if (graph->focused == graph->pressed &&
        nk_ui_focus_reveal(graph, graph->focused, NK_UI_FOCUS_BARE, graph->scroll,
                           NK_UI_FOCUS_SCROLL_DEPTH) == 0u) {
        graph->scroll_count = 0u;
        return;
    }
    graph->scroll_count = nk_ui_focus_reveal(graph, graph->focused, show, graph->scroll,
                                             NK_UI_FOCUS_SCROLL_DEPTH);
}

/* The layout moved the entry a pointer pressed in its containers' content, as a card that
   appears above it does: each container scrolls by as much, so the control stays under the
   pointer. One that would not show it whole there, because the same layout made its view
   shorter (a window or text size change), scrolls on until it does. `top` is where this layout
   has them, as placed_top. Returns 0 when the layout moved nothing. */
static size_t nk_ui_focus_hold_pressed(const NkUiFocusGraph *graph, long idx, const float *top,
                                       NkUiFocusScrollRequest *out) {
    const NkUiFocusScroller *s = nk_ui_focus_scroller(graph->scrollers, graph->scroller_count,
                                                      graph->entries[idx].scroller);
    NkUiRect rect = graph->entries[idx].rect; /* the part of it the containers so far show */
    size_t count = 0u;
    bool held = false;
    int depth;
    for (depth = 0; s != NULL && depth < NK_UI_FOCUS_SCROLL_DEPTH; ++depth) {
        const float moved = top[depth] - graph->placed_top[depth];
        const float y = fmaxf(0.0f, fminf(s->scroll_y + moved, s->content_h - s->viewport.h));
        NkUiFocusScroller at = *s;
        NkUiFocusScrollRequest request = {s->id, s->scroll_x, s->scroll_y};
        if (fabsf(moved) > NK_UI_FOCUS_EPS && fabsf(y - s->scroll_y) > NK_UI_FOCUS_EPS) {
            held = true;
            at.scroll_y = request.scroll_y = y;
            rect.y -= y - s->scroll_y;
        }
        if (rect.w > 0.0f && rect.h > 0.0f) {
            (void)nk_ui_focus_scroll_for(&at, false, &rect, &request);
        }
        if (request.scroll_x != s->scroll_x || request.scroll_y != s->scroll_y) {
            out[count++] = request;
        }
        s = nk_ui_focus_scroller(graph->scrollers, graph->scroller_count, s->parent);
    }
    return held ? count : 0u;
}

void nk_ui_focus_place(NkUiFocusGraph *graph,
                       bool (*rect_of)(void *user, NkUiId id, NkUiRect *rect),
                       bool (*scroll_of)(void *user, NkUiId id, float *scroll_y,
                                         float *content_h),
                       void *user) {
    size_t i;
    long focused;
    NkUiRect laid = {0.0f, 0.0f, 0.0f, 0.0f};
    float top[NK_UI_FOCUS_SCROLL_DEPTH] = {0.0f};
    bool held;
    if (graph == NULL || rect_of == NULL || scroll_of == NULL) {
        return;
    }
    for (i = 0; i < graph->count; ++i) {
        NkUiRect rect;
        if (rect_of(user, graph->entries[i].id, &rect) && nk_ui_focus_rect_valid(rect)) {
            graph->entries[i].rect = rect;
        }
    }
    for (i = 0; i < graph->context_count; ++i) {
        NkUiRect rect;
        graph->contexts[i].placed = rect_of(user, graph->contexts[i].context, &rect) &&
                                    nk_ui_focus_rect_valid(rect);
        if (graph->contexts[i].placed) {
            graph->contexts[i].rect = rect;
        }
    }
    /* Where this layout put the focused entry in its content, before the scrollers take
       the offsets the next layout will use. */
    focused = graph->focused != 0u ? nk_ui_focus_find(graph->entries, graph->count,
                                                      graph->focused)
                                   : -1;
    if (focused >= 0) {
        laid = nk_ui_focus_content_rect(graph, focused);
        nk_ui_focus_content_tops(graph, focused, rect_of, user, top);
    }
    held = focused >= 0 && graph->focused == graph->pressed && graph->focused == graph->placed;
    for (i = 0; i < graph->scroller_count; ++i) {
        NkUiFocusScroller *s = &graph->scrollers[i];
        NkUiRect rect;
        float scroll_y;
        float content_h;
        if (rect_of(user, s->id, &rect) && nk_ui_focus_rect_valid(rect) &&
            scroll_of(user, s->id, &scroll_y, &content_h) && isfinite(scroll_y) &&
            isfinite(content_h)) {
            s->viewport = rect;
            s->content_w = rect.w;
            s->scroll_y = scroll_y;
            s->content_h = content_h;
        }
    }
    if (graph->opening_frames > 0) {
        /* A page that opens stays at its top, wherever its first focus is. */
        --graph->opening_frames;
        graph->reveal_frames = 0;
        nk_ui_focus_note_placed(graph, focused >= 0 ? &laid : NULL, false);
        memcpy(graph->placed_top, top, sizeof(top));
        return;
    }
    if (held && (graph->reveal_frames > 0 || graph->placed_shown)) {
        size_t moved = nk_ui_focus_hold_pressed(graph, focused, top, graph->scroll);
        if (moved > 0u) {
            graph->scroll_count = moved;
            if (graph->reveal_frames > 0) --graph->reveal_frames;
            nk_ui_focus_note_placed(graph, &laid, true);
            memcpy(graph->placed_top, top, sizeof(top));
            return;
        }
    }
    memcpy(graph->placed_top, top, sizeof(top));
    /* A move is judged on the layout before it, and the layout it leads to can differ: a
       panel that describes the focused control changes height with it and pushes the
       control down the page, part of it out of view. So the layouts just after a focus
       change bring the focused entry into view again, where they put it. */
    if (graph->reveal_frames > 0) {
        --graph->reveal_frames;
        nk_ui_focus_show(graph, graph->reveal_show);
        nk_ui_focus_note_placed(graph, focused >= 0 ? &laid : NULL, true);
        return;
    }
    /* Long after the focus change, the page can still change shape under the focused entry
       on its own: a card that appears above it, or the entry moving to another row when
       what the page knows changes. An entry the last layout showed whole, which this layout
       moved in its content out of view, is brought into view again; one the user scrolled
       away from, or that did not move, stays where the user scrolled. */
    if (focused >= 0 && graph->focused == graph->placed && graph->placed_shown &&
        nk_ui_focus_rect_differs(laid, graph->placed_rect)) {
        nk_ui_focus_show(graph, 0u);
        nk_ui_focus_note_placed(graph, &laid, true);
        return;
    }
    nk_ui_focus_note_placed(graph, focused >= 0 ? &laid : NULL, false);
}

/* Whether entry e may stand in for a lost control of this scope: a stray press on it must
   change nothing. */
static bool nk_ui_focus_may_stand_in(const NkUiFocusEntry *e, int scope, uint32_t refused) {
    return (int)e->scope == scope && nk_ui_focus_enabled(e) && (e->flags & refused) == 0u;
}

/* How far apart two spans of one axis are, 0 when they overlap. */
static float nk_ui_focus_gap(float a0, float a1, float b0, float b1) {
    return a1 < b0 ? b0 - a1 : b1 < a0 ? a0 - b1 : 0.0f;
}

/* The nearest entry to where the lost one sat, among those inside `container` (0: the whole
   scope), or 0. Near is the gap between the rects, a step up or down counting twice as in a
   move, then the distance between their centres; a tie goes to the first declared. */
static NkUiId nk_ui_focus_nearest_to_lost(const NkUiFocusGraph *graph, int scope,
                                          NkUiId container) {
    const uint32_t refused = NK_UI_FOCUS_POINTER_ONLY | NK_UI_FOCUS_NO_DEFAULT |
                             NK_UI_FOCUS_NOT_FIRST | NK_UI_FOCUS_CHANGES;
    const NkUiRect from = graph->last_rect;
    NkUiId best = 0u;
    float best_gap = 0.0f;
    float best_centre = 0.0f;
    size_t i;
    for (i = 0; i < graph->count; ++i) {
        const NkUiFocusEntry *e = &graph->entries[i];
        NkUiRect to;
        float gap;
        float centre;
        if (!nk_ui_focus_may_stand_in(e, scope, refused) ||
            (container != 0u &&
             !nk_ui_focus_scroller_inside(graph->scrollers, graph->scroller_count, e->scroller,
                                          container))) {
            continue;
        }
        to = nk_ui_focus_content_rect(graph, (long)i);
        gap = nk_ui_focus_gap(from.x, from.x + from.w, to.x, to.x + to.w) +
              NK_UI_FOCUS_CROSS_WEIGHT *
                  nk_ui_focus_gap(from.y, from.y + from.h, to.y, to.y + to.h);
        centre = fabsf(nk_ui_focus_cx(to) - nk_ui_focus_cx(from)) +
                 fabsf(nk_ui_focus_cy(to) - nk_ui_focus_cy(from));
        if (best == 0u || gap < best_gap - NK_UI_FOCUS_TIE ||
            (gap <= best_gap + NK_UI_FOCUS_TIE && centre < best_centre - NK_UI_FOCUS_TIE)) {
            best = e->id;
            best_gap = gap;
            best_centre = centre;
        }
    }
    return best;
}

/* Whether this frame still draws the page control `lost` was on: the control itself, turned
   off, or at least half of the others that were in a container with it. Neither the container
   nor one control is enough: screens share container ids, and a card can have a button of the
   page before it (the pause menu's RESUME). */
static bool nk_ui_focus_same_page(const NkUiFocusGraph *graph, NkUiId lost) {
    size_t others = 0u;
    size_t kept = 0u;
    size_t i;
    if (nk_ui_focus_find(graph->entries, graph->count, lost) >= 0) {
        return true;
    }
    for (i = 0; i < graph->last_page_count; ++i) {
        if (graph->last_page[i] == lost) {
            continue;
        }
        ++others;
        if (nk_ui_focus_find(graph->entries, graph->count, graph->last_page[i]) >= 0) {
            ++kept;
        }
    }
    return kept > 0u && kept * 2u >= others;
}

/* Remembers the focused entry and its page for nk_ui_focus_stand_in. */
static void nk_ui_focus_note_last(NkUiFocusGraph *graph) {
    long cur = nk_ui_focus_find(graph->entries, graph->count, graph->focused);
    size_t i;
    graph->last = cur >= 0 ? graph->focused : 0u;
    graph->last_page_count = 0u;
    if (cur < 0) {
        return;
    }
    graph->last_rect = nk_ui_focus_content_rect(graph, cur);
    graph->last_scroller = graph->entries[cur].scroller;
    if (graph->last_page_capacity < graph->count) {
        NkUiId *grown = (NkUiId *)realloc(graph->last_page, graph->capacity * sizeof(*grown));
        if (grown == NULL) {
            return;   /* a vanished control's stand-in is then the page's default, as before */
        }
        graph->last_page = grown;
        graph->last_page_capacity = graph->capacity;
    }
    for (i = 0; i < graph->count; ++i) {
        if (graph->entries[i].scroller != 0u) {
            graph->last_page[graph->last_page_count++] = graph->entries[i].id;
        }
    }
}

/* The focus after the focused control `lost` left its page or turned off, with no move of the
   player's: the next press must not change something the player did not choose (#5914). So it
   is the nearest control that changes nothing, in the innermost container around the lost one
   that has one; else the scope's DEFAULT, then its first entry, that changes nothing. Returns
   0 when none is, or when the page is another one, which has a first focus of its own. */
static NkUiId nk_ui_focus_stand_in(const NkUiFocusGraph *graph, int scope, NkUiId lost) {
    const uint32_t refused = NK_UI_FOCUS_POINTER_ONLY | NK_UI_FOCUS_NO_DEFAULT |
                             NK_UI_FOCUS_CHANGES;
    NkUiId container = graph->last_scroller;
    NkUiId found;
    int depth;
    size_t i;
    if (lost == 0u || lost != graph->last || lost != graph->memory[scope] ||
        !nk_ui_focus_same_page(graph, lost)) {
        return 0u;
    }
    for (depth = 0; container != 0u && depth < NK_UI_FOCUS_SCROLL_DEPTH; ++depth) {
        const NkUiFocusScroller *s;
        found = nk_ui_focus_nearest_to_lost(graph, scope, container);
        if (found != 0u) {
            return found;
        }
        s = nk_ui_focus_scroller(graph->scrollers, graph->scroller_count, container);
        container = s != NULL ? s->parent : 0u;
    }
    if (nk_ui_focus_scroller(graph->scrollers, graph->scroller_count, graph->last_scroller) ==
        NULL) {
        /* It sat in no container, or its list went with it. */
        found = nk_ui_focus_nearest_to_lost(graph, scope, 0u);
        if (found != 0u) {
            return found;
        }
    }
    for (i = 0; i < graph->count; ++i) {
        const NkUiFocusEntry *e = &graph->entries[i];
        if ((e->flags & NK_UI_FOCUS_DEFAULT) != 0u &&
            nk_ui_focus_may_stand_in(e, scope, refused)) {
            return e->id;
        }
    }
    for (i = 0; i < graph->count; ++i) {
        if (nk_ui_focus_may_stand_in(&graph->entries[i], scope, refused)) {
            return graph->entries[i].id;
        }
    }
    return 0u;
}

void nk_ui_focus_end_frame(NkUiFocusGraph *graph) {
    int top;
    long cur;
    int scope;
    if (graph == NULL) {
        return;
    }
    top = nk_ui_focus_top_scope(graph->entries, graph->count);
    /* A scope above the active one has closed, so it forgets where it was. */
    for (scope = top + 1; scope < NK_UI_FOCUS_MAX_SCOPES; ++scope) {
        graph->memory[scope] = 0u;
    }
    if (top < 0) {
        graph->focused = 0u;
        return;
    }
    cur = nk_ui_focus_find(graph->entries, graph->count, graph->focused);
    if (cur < 0 || !nk_ui_focus_enabled(&graph->entries[cur]) ||
        (int)graph->entries[cur].scope != top) {
        NkUiId lost = graph->focused;
        NkUiId next = nk_ui_focus_stand_in(graph, top, lost);
        if (next == 0u) {
            next = nk_ui_focus_enter_scope(graph, top);
        }
        /* The focused control left this scope's page, or turned off, with no input: a card
           replaced or removed under it. Its stand-in is brought into view as a move would
           bring it, or focus would sit on a control the page has scrolled out of view. A
           scope entered afresh, or one a closed dialog hands back to, keeps its scroll. */
        if (lost != 0u && lost == graph->memory[top] && next != 0u && next != lost) {
            nk_ui_focus_commit(graph, next, top, NK_UI_FOCUS_SHOW_CONTEXT);
        } else {
            graph->focused = next;
        }
    }
    graph->memory[top] = graph->focused;
    nk_ui_focus_note_last(graph);
}

void nk_ui_focus_clear(NkUiFocusGraph *graph) {
    int top;
    if (graph == NULL) {
        return;
    }
    top = nk_ui_focus_top_scope(graph->entries, graph->count);
    graph->focused = 0u;
    if (top >= 0) {
        graph->memory[top] = 0u;
    }
}

NkUiId nk_ui_focus_current(const NkUiFocusGraph *graph) {
    return graph != NULL ? graph->focused : 0u;
}

int nk_ui_focus_active_scope(const NkUiFocusGraph *graph) {
    return graph != NULL ? nk_ui_focus_top_scope(graph->entries, graph->count) : -1;
}

NkUiId nk_ui_focus_remembered(const NkUiFocusGraph *graph, uint32_t scope) {
    if (graph == NULL || scope >= NK_UI_FOCUS_MAX_SCOPES) {
        return 0u;
    }
    return graph->memory[scope];
}

/* Whether no control a move can reach lies above entry idx in container s: what is above it
   there (a page's title and picture) takes no focus, so no other move would show it. */
static bool nk_ui_focus_first_in(const NkUiFocusGraph *graph, long idx,
                                 const NkUiFocusScroller *s) {
    const NkUiFocusEntry *at = &graph->entries[idx];
    size_t i;
    for (i = 0; i < graph->count; ++i) {
        const NkUiFocusEntry *e = &graph->entries[i];
        if (e != at && nk_ui_focus_enabled(e) && e->scope == at->scope &&
            (e->flags & NK_UI_FOCUS_POINTER_ONLY) == 0u &&
            e->rect.y + e->rect.h <= at->rect.y + NK_UI_FOCUS_EPS &&
            nk_ui_focus_scroller_inside(graph->scrollers, graph->scroller_count, e->scroller,
                                        s->id)) {
            return false;
        }
    }
    return true;
}

/* The scroll that shows `rect` whole in container s, or as much of it from its top left as
   fits (minimal movement). With `top`, s goes to its top instead when that shows rect whole
   too. Returns false when s need not move. *rect becomes the part of it s shows after that
   scroll. */
static bool nk_ui_focus_scroll_for(const NkUiFocusScroller *s, bool top, NkUiRect *rect,
                                   NkUiFocusScrollRequest *request) {
    float nx = s->scroll_x;
    float ny = s->scroll_y;
    float max_x = s->content_w - s->viewport.w;
    float max_y = s->content_h - s->viewport.h;
    float x0;
    float y0;
    float x1;
    float y1;
    if (rect->y < s->viewport.y || rect->h > s->viewport.h) {
        ny += rect->y - s->viewport.y;
    } else if (rect->y + rect->h > s->viewport.y + s->viewport.h) {
        ny += (rect->y + rect->h) - (s->viewport.y + s->viewport.h);
    }
    if (top && rect->y + rect->h + s->scroll_y <= s->viewport.y + s->viewport.h) {
        ny = 0.0f;
    }
    if (rect->x < s->viewport.x || rect->w > s->viewport.w) {
        nx += rect->x - s->viewport.x;
    } else if (rect->x + rect->w > s->viewport.x + s->viewport.w) {
        nx += (rect->x + rect->w) - (s->viewport.x + s->viewport.w);
    }
    /* nk_ui's scrollers are vertical (content_w is the viewport width), so nx clamps
       to 0 there; the horizontal half serves hosts that register wider content. */
    if (max_x < 0.0f) max_x = 0.0f;
    if (max_y < 0.0f) max_y = 0.0f;
    if (nx > max_x) nx = max_x;
    if (ny > max_y) ny = max_y;
    if (nx < 0.0f) nx = 0.0f;
    if (ny < 0.0f) ny = 0.0f;
    request->scroller = s->id;
    request->scroll_x = nx;
    request->scroll_y = ny;
    x0 = rect->x - (nx - s->scroll_x);
    y0 = rect->y - (ny - s->scroll_y);
    x1 = x0 + rect->w;
    y1 = y0 + rect->h;
    if (x0 < s->viewport.x) x0 = s->viewport.x;
    if (y0 < s->viewport.y) y0 = s->viewport.y;
    if (x1 > s->viewport.x + s->viewport.w) x1 = s->viewport.x + s->viewport.w;
    if (y1 > s->viewport.y + s->viewport.h) y1 = s->viewport.y + s->viewport.h;
    rect->x = x0;
    rect->y = y0;
    rect->w = x1 > x0 ? x1 - x0 : 0.0f;
    rect->h = y1 > y0 ? y1 - y0 : 0.0f;
    return nx != s->scroll_x || ny != s->scroll_y;
}

bool nk_ui_focus_scroll_into_view(const NkUiFocusGraph *graph, NkUiId id,
                                  NkUiFocusScrollRequest *request) {
    long idx;
    const NkUiFocusScroller *s;
    NkUiFocusScrollRequest found;
    NkUiRect rect;
    if (graph == NULL || request == NULL) {
        return false;
    }
    idx = nk_ui_focus_find(graph->entries, graph->count, id);
    if (idx < 0) {
        return false;
    }
    s = nk_ui_focus_scroller(graph->scrollers, graph->scroller_count,
                             graph->entries[idx].scroller);
    rect = nk_ui_focus_reveal_rect(graph, idx, NK_UI_FOCUS_SHOW_CONTEXT);
    if (s == NULL || !nk_ui_focus_scroll_for(s, false, &rect, &found)) {
        return false;
    }
    *request = found;
    return true;
}

/* The scrolls that bring entry id into view: its own container's, then the one of each
   container around that, which has to show what the container inside it shows of the
   entry. With NK_UI_FOCUS_SHOW_CONTEXT the entry's context counts as part of it, and with
   NK_UI_FOCUS_SHOW_TOP a container whose first control the entry is shows its top too, when
   all of it fits. Returns how many were written to out. */
static size_t nk_ui_focus_reveal(const NkUiFocusGraph *graph, NkUiId id, unsigned show,
                                 NkUiFocusScrollRequest *out, size_t cap) {
    long idx = nk_ui_focus_find(graph->entries, graph->count, id);
    const NkUiFocusScroller *s;
    NkUiRect rect;
    size_t count = 0u;
    int depth;
    if (idx < 0) {
        return 0u;
    }
    rect = nk_ui_focus_reveal_rect(graph, idx, show);
    s = nk_ui_focus_scroller(graph->scrollers, graph->scroller_count,
                             graph->entries[idx].scroller);
    for (depth = 0; s != NULL && count < cap && depth < NK_UI_FOCUS_SCROLL_DEPTH; ++depth) {
        if (nk_ui_focus_scroll_for(s, (show & NK_UI_FOCUS_SHOW_TOP) != 0u &&
                                          nk_ui_focus_first_in(graph, idx, s),
                                   &rect, &out[count])) {
            ++count;
        }
        if (rect.w <= 0.0f || rect.h <= 0.0f) {
            break;
        }
        s = nk_ui_focus_scroller(graph->scrollers, graph->scroller_count, s->parent);
    }
    return count;
}

/* Whether the focused entry can be read a step at a time and is in view. */
static bool nk_ui_focus_reading(const NkUiFocusGraph *graph) {
    long idx = nk_ui_focus_find(graph->entries, graph->count, graph->focused);
    const NkUiFocusScroller *s = idx >= 0
        ? nk_ui_focus_scroller(graph->scrollers, graph->scroller_count, graph->entries[idx].scroller)
        : NULL;
    return idx >= 0 && nk_ui_focus_has_more(&graph->entries[idx], s) &&
           nk_ui_focus_in_viewport(graph->entries[idx].rect, s);
}

/* A move found nowhere to go: the focused entry, which the right stick, the wheel or a drag
   may have scrolled away, comes back into view, and stays where it is when it is in view. */
static void nk_ui_focus_stay(NkUiFocusGraph *graph) {
    graph->opening_frames = 0;
    graph->scroll_count = nk_ui_focus_reveal(graph, graph->focused, 0u, graph->scroll,
                                             NK_UI_FOCUS_SCROLL_DEPTH);
    if (nk_ui_focus_reading(graph)) {
        graph->scroll_count = 0u; /* read to its end, and nothing comes after it */
    }
}

/* Asks for one scroll that moves container s by dy, and drops what the last focus change still
   had to show. False when s is at its end that way. */
static bool nk_ui_focus_scroll_by(NkUiFocusGraph *graph, const NkUiFocusScroller *s, float dy) {
    float y = fmaxf(0.0f, fminf(s->scroll_y + dy, s->content_h - s->viewport.h));
    if (fabsf(y - s->scroll_y) <= NK_UI_FOCUS_EPS) {
        return false;
    }
    graph->scroll[0].scroller = s->id;
    graph->scroll[0].scroll_x = s->scroll_x;
    graph->scroll[0].scroll_y = y;
    graph->scroll_count = 1u;
    graph->reveal_frames = 0;
    graph->opening_frames = 0; /* the player's own move */
    return true;
}

/* How far one up or down move scrolls a list to read (NK_UI_FOCUS_READS): about one of its
   rows, so each comes past whole. */
#define NK_UI_FOCUS_READ_STEP 72.0f

/* An up or down move from entry idx, a list to read: scrolls on while more of it lies that
   way, and brings one the user scrolled out of view back first. False when idx is no such
   list or shows its end that way, and the move leaves it. */
static bool nk_ui_focus_read_on(NkUiFocusGraph *graph, long idx, NkUiNavDir direction) {
    const NkUiFocusEntry *e = &graph->entries[idx];
    const NkUiFocusScroller *s = nk_ui_focus_scroller(graph->scrollers, graph->scroller_count,
                                                      e->scroller);
    float rest;
    if (!nk_ui_focus_has_more(e, s) ||
        (direction != NK_UI_DIR_UP && direction != NK_UI_DIR_DOWN)) {
        return false;
    }
    rest = direction == NK_UI_DIR_UP
        ? s->viewport.y - (e->rect.y - graph->reveal_margin)
        : e->rect.y + e->rect.h + graph->reveal_margin - (s->viewport.y + s->viewport.h);
    if (rest <= NK_UI_FOCUS_EPS) {
        return false;
    }
    if (!nk_ui_focus_reading(graph)) {
        nk_ui_focus_stay(graph);
        return true;
    }
    rest = fminf(rest, NK_UI_FOCUS_READ_STEP);
    return nk_ui_focus_scroll_by(graph, s, direction == NK_UI_DIR_UP ? -rest : rest);
}

/* What an up move from entry idx, a list to read, leaves it for: the lowest entry over it in
   its container, the leftmost of a row. By position alone a tab strip over the scrolled page
   is nearer than that entry, which the page has out of view. -1 when there is none. */
static long nk_ui_focus_over_list(const NkUiFocusGraph *graph, long idx) {
    const NkUiFocusEntry *list = &graph->entries[idx];
    long best = -1;
    size_t i;
    for (i = 0; (list->flags & NK_UI_FOCUS_READS) != 0u && i < graph->count; ++i) {
        const NkUiFocusEntry *e = &graph->entries[i];
        float below;
        if ((long)i == idx || !nk_ui_focus_enabled(e) || e->scope != list->scope ||
            (e->flags & NK_UI_FOCUS_POINTER_ONLY) != 0u || e->scroller != list->scroller ||
            e->rect.y + e->rect.h > list->rect.y + NK_UI_FOCUS_EPS) {
            continue;
        }
        below = best >= 0 ? nk_ui_focus_cy(e->rect) - nk_ui_focus_cy(graph->entries[best].rect)
                          : 1.0f;
        if (below > NK_UI_FOCUS_EPS ||
            (below >= -NK_UI_FOCUS_EPS && e->rect.x < graph->entries[best].rect.x)) {
            best = (long)i;
        }
    }
    return best;
}

/* Coming up from a footer, show the end of a tall button first.
   Within the page only a reading list changes the usual top reveal. */
static void nk_ui_focus_read_from_end(NkUiFocusGraph *graph, long idx, NkUiId from_scroller) {
    const NkUiFocusEntry *e = &graph->entries[idx];
    const NkUiFocusScroller *s = nk_ui_focus_scroller(graph->scrollers, graph->scroller_count,
                                                      e->scroller);
    if (!nk_ui_focus_has_more(e, s) ||
        (from_scroller == e->scroller && !(e->flags & NK_UI_FOCUS_READS)) ||
        e->rect.h + 2.0f * graph->reveal_margin <= s->viewport.h) {
        return;
    }
    if (!nk_ui_focus_scroll_by(graph, s, e->rect.y + e->rect.h + graph->reveal_margin -
                                             (s->viewport.y + s->viewport.h))) {
        graph->scroll_count = 0u;
        graph->reveal_frames = 0;
    }
}

/* An up move from entry idx left its containers, or found nothing above: each container
   that does not hold `next` (0: none does) goes to its top, or a title taller than the room
   above the first control would stay out of reach. */
static void nk_ui_focus_leave_up(NkUiFocusGraph *graph, long idx, NkUiId next) {
    long to = nk_ui_focus_find(graph->entries, graph->count, next);
    const NkUiFocusScroller *s = nk_ui_focus_scroller(graph->scrollers, graph->scroller_count,
                                                      graph->entries[idx].scroller);
    int depth;
    for (depth = 0; s != NULL && depth < NK_UI_FOCUS_SCROLL_DEPTH &&
                    graph->scroll_count < NK_UI_FOCUS_SCROLL_DEPTH; ++depth) {
        if (to >= 0 && nk_ui_focus_scroller_inside(graph->scrollers, graph->scroller_count,
                                                   graph->entries[to].scroller, s->id)) {
            return;
        }
        if (s->scroll_y > 0.0f) {
            NkUiFocusScrollRequest *request = &graph->scroll[graph->scroll_count++];
            request->scroller = s->id;
            request->scroll_x = s->scroll_x;
            request->scroll_y = 0.0f;
        }
        s = nk_ui_focus_scroller(graph->scrollers, graph->scroller_count, s->parent);
    }
}

static void nk_ui_focus_commit(NkUiFocusGraph *graph, NkUiId id, int scope, unsigned show) {
    if (id != graph->focused || (show & NK_UI_FOCUS_SHOW_TOP) != 0u) {
        graph->pressed = 0u;
    }
    graph->focused = id;
    if (scope >= 0 && scope < NK_UI_FOCUS_MAX_SCOPES) {
        graph->memory[scope] = id;
    }
    if ((show & NK_UI_FOCUS_SHOW_TOP) != 0u) {
        graph->opening_frames = 0; /* the player's own move */
    } else if (graph->opening_frames > 0) {
        return;
    }
    if (id == graph->pressed) {
        show = 0u;
    }
    nk_ui_focus_show(graph, show);
    graph->reveal_show = show;
    graph->reveal_frames = NK_UI_FOCUS_REVEAL_FRAMES;
}

static bool nk_ui_focus_take(NkUiFocusGraph *graph, NkUiId id, unsigned show) {
    long idx;
    int top;
    if (graph == NULL) {
        return false;
    }
    idx = nk_ui_focus_find(graph->entries, graph->count, id);
    top = nk_ui_focus_top_scope(graph->entries, graph->count);
    if (idx < 0 || !nk_ui_focus_enabled(&graph->entries[idx]) ||
        (int)graph->entries[idx].scope != top) {
        return false;
    }
    nk_ui_focus_commit(graph, id, top, show);
    return true;
}

bool nk_ui_focus_set(NkUiFocusGraph *graph, NkUiId id) {
    return nk_ui_focus_take(graph, id, NK_UI_FOCUS_SHOW_CONTEXT);
}

bool nk_ui_focus_set_still(NkUiFocusGraph *graph, NkUiId id) {
    if (!nk_ui_focus_set(graph, id)) {
        return false;
    }
    graph->scroll_count = 0u;
    graph->reveal_frames = 0;
    return true;
}

bool nk_ui_focus_press(NkUiFocusGraph *graph, NkUiId id) {
    if (!nk_ui_focus_accepts_pointer(graph, id)) {
        return false;
    }
    graph->opening_frames = 0;
    graph->focused = id;
    graph->pressed = id;
    return nk_ui_focus_take(graph, id, 0u);
}

void nk_ui_focus_open_page(NkUiFocusGraph *graph) {
    if (graph == NULL) {
        return;
    }
    graph->opening_frames = NK_UI_FOCUS_OPENING_FRAMES;
    graph->reveal_frames = 0;
    graph->scroll_count = 0u;
    graph->pressed = 0u;
}

void nk_ui_focus_page_returns(NkUiFocusGraph *graph) {
    if (graph != NULL) {
        graph->opening_frames = 0;
    }
}

bool nk_ui_focus_owns_horizontal(const NkUiFocusGraph *graph) {
    long cur;
    if (graph == NULL) {
        return false;
    }
    cur = nk_ui_focus_find(graph->entries, graph->count, graph->focused);
    return cur >= 0 && nk_ui_focus_enabled(&graph->entries[cur]) &&
           (graph->entries[cur].flags & NK_UI_FOCUS_OWNS_HORIZONTAL) != 0u;
}

bool nk_ui_focus_hold(NkUiFocusGraph *graph, NkUiId id) {
    if (!nk_ui_focus_press(graph, id)) {
        return false;
    }
    graph->scroll_count = 0u;
    graph->reveal_frames = 0;
    return true;
}

NkUiId nk_ui_focus_move(NkUiFocusGraph *graph, NkUiNavDir direction) {
    long cur;
    long next;
    int top;
    if (graph == NULL) {
        return 0u;
    }
    top = nk_ui_focus_top_scope(graph->entries, graph->count);
    cur = nk_ui_focus_find(graph->entries, graph->count, graph->focused);
    if (cur < 0 || (int)graph->entries[cur].scope != top ||
        !nk_ui_focus_enabled(&graph->entries[cur])) {
        /* Nothing usable has focus, as on a screen whose only control is
           destructive: a move lands on the scope's first focus. */
        NkUiId first = nk_ui_focus_enter_scope(graph, top);
        if (first == 0u) {
            first = nk_ui_focus_first_enabled(graph, top);
        }
        if (first == 0u) {
            return 0u;
        }
        nk_ui_focus_commit(graph, first, top, NK_UI_FOCUS_SHOW_BY_MOVE);
        return graph->focused;
    }
    if (nk_ui_focus_read_on(graph, cur, direction)) {
        return 0u;
    }
    next = direction == NK_UI_DIR_UP ? nk_ui_focus_over_list(graph, cur) : -1;
    if (next < 0) {
        next = nk_ui_focus_pick(graph->entries, graph->count, (size_t)cur, direction,
                                graph->scrollers, graph->scroller_count);
    }
    if (next < 0) {
        if (direction == NK_UI_DIR_UP) {
            graph->scroll_count = 0u;
            graph->opening_frames = 0;
            graph->reveal_frames = 0; /* the last move's would bring the control back */
            nk_ui_focus_leave_up(graph, cur, 0u);
        } else {
            nk_ui_focus_stay(graph);
        }
        return 0u;
    }
    nk_ui_focus_commit(graph, graph->entries[next].id, top, NK_UI_FOCUS_SHOW_BY_MOVE);
    if (direction == NK_UI_DIR_UP) {
        nk_ui_focus_read_from_end(graph, next, graph->entries[cur].scroller);
        nk_ui_focus_leave_up(graph, cur, graph->focused);
    }
    return graph->focused;
}

NkUiId nk_ui_focus_cycle(NkUiFocusGraph *graph, bool reverse) {
    long cur;
    int top;
    size_t i;
    size_t n;
    size_t start;
    if (graph == NULL || graph->count == 0u) {
        return 0u;
    }
    top = nk_ui_focus_top_scope(graph->entries, graph->count);
    if (top < 0) {
        return 0u;
    }
    n = graph->count;
    cur = nk_ui_focus_find(graph->entries, graph->count, graph->focused);
    /* With no usable focus, start just before the first (or after the last) entry so
       the first step lands on the first (or last) enabled one. */
    if (cur < 0) {
        start = reverse ? 0u : n - 1u;
    } else {
        start = (size_t)cur;
    }
    for (i = 1; i <= n; ++i) {
        size_t idx = reverse ? (start + n - (i % n)) % n : (start + i) % n;
        const NkUiFocusEntry *e = &graph->entries[idx];
        if (nk_ui_focus_enabled(e) && (int)e->scope == top &&
            ((e->flags & NK_UI_FOCUS_POINTER_ONLY) == 0u || (cur >= 0 && idx == (size_t)cur))) {
            if (cur >= 0 && idx == (size_t)cur) {
                nk_ui_focus_stay(graph);
                return 0u; /* the only focusable entry: nothing moves */
            }
            nk_ui_focus_commit(graph, e->id, top, NK_UI_FOCUS_SHOW_BY_MOVE);
            return e->id;
        }
    }
    return 0u;
}

size_t nk_ui_focus_containers(const NkUiFocusGraph *graph, NkUiId id, NkUiId *out, size_t cap) {
    long idx;
    const NkUiFocusScroller *s;
    size_t count = 0u;
    if (graph == NULL || out == NULL) {
        return 0u;
    }
    idx = nk_ui_focus_find(graph->entries, graph->count, id);
    s = idx >= 0 ? nk_ui_focus_scroller(graph->scrollers, graph->scroller_count,
                                        graph->entries[idx].scroller)
                 : NULL;
    while (s != NULL && count < cap) {
        out[count++] = s->id;
        s = nk_ui_focus_scroller(graph->scrollers, graph->scroller_count, s->parent);
    }
    return count;
}

bool nk_ui_focus_take_scroll(NkUiFocusGraph *graph, NkUiFocusScrollRequest *request) {
    size_t i;
    if (graph == NULL || request == NULL || graph->scroll_count == 0u) {
        return false;
    }
    *request = graph->scroll[0];
    --graph->scroll_count;
    for (i = 0; i < graph->scroll_count; ++i) {
        graph->scroll[i] = graph->scroll[i + 1u];
    }
    return true;
}

bool nk_ui_focus_scroll_pending(const NkUiFocusGraph *graph) {
    return graph != NULL && graph->scroll_count > 0u;
}

bool nk_ui_focus_accepts_pointer(const NkUiFocusGraph *graph, NkUiId id) {
    long index;
    if (graph == NULL || id == 0u) {
        return false;
    }
    index = nk_ui_focus_find(graph->entries, graph->count, id);
    return index >= 0 && nk_ui_focus_enabled(&graph->entries[index]) &&
           (graph->entries[index].flags & NK_UI_FOCUS_READS) == 0u &&
           (int)graph->entries[index].scope == nk_ui_focus_top_scope(graph->entries, graph->count);
}
