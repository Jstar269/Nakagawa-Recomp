/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
/*
 * nk_port.c - runs a port's start function and hands it the read-only events (nk_port.h, #3400).
 * Compiled only into a build that names NK_PORT_SOURCES (mk/runtime_sources.mk).
 */
#include "nk_port.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "recomp.h"
#include "sr_coro.h"
#ifdef NK_PORT_MENU
#include "nk_platform.h"
#include "nk_types.h"
void flash0_user_data_root(char *dst, size_t capacity);
#endif

static struct { NkPortListener listener; void *user; } s_listeners[NK_PORT_LISTENERS_MAX];
static unsigned s_listener_count;
static int s_starting;

static int port_listen(NkPortListener listener, void *user) {
    if (!s_starting || !listener || s_listener_count == NK_PORT_LISTENERS_MAX) return 0;
    s_listeners[s_listener_count].listener = listener;
    s_listeners[s_listener_count].user = user;
    s_listener_count++;
    return 1;
}

#ifdef NK_PORT_CHECK
/* `make NK_PORT_CHECK=1`, for a port's author: guest memory is compared around each call into the
 * port. It costs a copy of guest memory each time, so it is no part of an ordinary build. */
static struct { uint32_t address, bytes; uint8_t *before; } s_checked[] = {
    { SR_RAM_BASE, SR_GUEST_RAM_SIZE, NULL },
    { SR_VRAM_CPU_BASE, 0x00200000u, NULL },   /* video memory; its other views show the same bytes */
    { 0x00010000u, 0x00004000u, NULL },        /* the scratchpad */
};
#define CHECKED_COUNT (sizeof s_checked / sizeof s_checked[0])

static void check_before(void) {
    for (size_t i = 0; i < CHECKED_COUNT; i++) {
        if (!s_checked[i].before) s_checked[i].before = (uint8_t *)malloc(s_checked[i].bytes);
        if (!s_checked[i].before) {
            fprintf(stderr, "PORT_CHECK_UNAVAILABLE: no memory for a copy of guest memory\n");
            exit(2);
        }
        memcpy(s_checked[i].before, SR_HOST(s_checked[i].address), s_checked[i].bytes);
    }
}

static void check_after(const char *where) {
    for (size_t i = 0; i < CHECKED_COUNT; i++) {
        const uint8_t *now = SR_HOST(s_checked[i].address);
        if (memcmp(s_checked[i].before, now, s_checked[i].bytes) == 0) continue;
        uint32_t at = 0u;
        while (s_checked[i].before[at] == now[at]) at++;
        fprintf(stderr, "PORT_WROTE_GUEST_MEMORY: the port's code changed guest memory at 0x%08x during %s; "
                        "the events are read-only\n", (unsigned)(s_checked[i].address + at), where);
        fflush(stderr);
        exit(1);
    }
}
#else
static void check_before(void) {}
static void check_after(const char *where) { (void)where; }
#endif

#if NK_PORT_API_VERSION >= 2
static const char *refuse(const char *reason) {
    fprintf(stderr, "%s: the port menu request was refused\n", reason);
    return reason;
}

#ifdef NK_PORT_MENU
static NkPortPage s_pages[NK_PORT_PAGES];
static int s_defaults[NK_PORT_PAGES][NK_PORT_ROWS];
static char s_paths[NK_PORT_PAGES][NK_MAX_PATH];
static unsigned s_count;
static int s_changing;

unsigned nk_port_pages(const NkPortPage **pages) {
    if (pages) *pages = s_pages;
    return s_count;
}

static int label(const char *s, size_t capacity) {
    for (size_t i = 0; i < capacity; ++i) {
        if (!s[i]) return i && s[0] != ' ' && s[i - 1] != ' ';
        if (s[i] < ' ' || s[i] > '~') return 0;
    }
    return 0;
}

static int fits(const NkPortRow *r, int value) {
    if (r->kind == NK_PORT_TOGGLE) return value == 0 || value == 1;
    if (r->kind == NK_PORT_CHOICE) return value >= 0 && (unsigned)value < r->count;
    return r->kind == NK_PORT_NUMBER && value >= r->min && value <= r->max &&
           ((int64_t)value - r->min) % r->step == 0;
}

static const char *validate(const NkPortPage *p) {
    if (!p || !p->id || !p->changed) return "PORT_PAGE_INVALID";
    if (s_count == NK_PORT_PAGES) return "PORT_PAGES_FULL";
    if (!label(p->name, sizeof p->name) ||
        strspn(p->name, "abcdefghijklmnopqrstuvwxyz0123456789") != strlen(p->name) ||
        (s_count && strcmp(p->name, s_pages[0].name))) return "PORT_NAME_INVALID";
    if (!label(p->title, sizeof p->title)) return "PORT_TITLE_INVALID";
    for (unsigned i = 0; i < s_count; ++i)
        if (p->id == s_pages[i].id || !strcmp(p->title, s_pages[i].title)) return "PORT_PAGE_DUPLICATE";
    /* PLAYER_UI_DESIGN.md: paper, muted and accent meet the text target on surface_raised. */
    if (p->heading == NK_PORT_INK || p->text == NK_PORT_INK) return "PORT_LOW_CONTRAST";
    if ((unsigned)p->heading > NK_PORT_ACCENT || (unsigned)p->text > NK_PORT_ACCENT)
        return "PORT_COLOUR_INVALID";
    if (!p->count || p->count > NK_PORT_ROWS) return "PORT_ROW_COUNT";
    for (unsigned i = 0; i < p->count; ++i) {
        const NkPortRow *r = &p->rows[i];
        if (!r->id || (unsigned)r->kind > NK_PORT_ACTION) return "PORT_ROW_INVALID";
        for (unsigned j = 0; j < i; ++j)
            if (r->id == p->rows[j].id) return "PORT_ROW_DUPLICATE";
        if (!label(r->label, sizeof r->label)) return "PORT_LABEL_INVALID";
        if (r->kind == NK_PORT_CHOICE) {
            if (r->count < 2 || r->count > NK_PORT_CHOICES) return "PORT_CHOICE_COUNT";
            for (unsigned j = 0; j < r->count; ++j) {
                if (!label(r->choices[j], sizeof r->choices[j])) return "PORT_CHOICE_INVALID";
                for (unsigned k = 0; k < j; ++k)
                    if (!strcmp(r->choices[k], r->choices[j])) return "PORT_CHOICE_DUPLICATE";
            }
        } else if (r->count) return "PORT_CHOICE_COUNT";
        if (r->kind == NK_PORT_NUMBER) {
            if (r->min >= r->max || r->step <= 0 || !fits(r, r->max)) return "PORT_RANGE_INVALID";
        } else if (r->min || r->max || r->step) return "PORT_RANGE_INVALID";
        if (r->kind == NK_PORT_TEXT || r->kind == NK_PORT_ACTION) {
            if (r->value) return "PORT_DEFAULT_INVALID";
        } else if (!fits(r, r->value)) return "PORT_DEFAULT_INVALID";
    }
    return NULL;
}

/* One leaf directly in the user's data folder. Accept ABCD12345 or ABCD-12345. */
static int value_path(char *path, const NkPortPage *p) {
    const char *disc = getenv("SR_DISC_ID");
    char root[NK_MAX_PATH];
    if (!disc) return 0;
    for (int i = 0; i < 4; ++i)
        if (disc[i] < 'A' || disc[i] > 'Z') return 0;
    const char *digits = disc + 4 + (disc[4] == '-');
    for (int i = 0; i < 5; ++i)
        if (digits[i] < '0' || digits[i] > '9') return 0;
    if (digits[5]) return 0;
    uint64_t size;
    flash0_user_data_root(root, sizeof root);
    if (!nk_platform_path_is_absolute(root) || !nk_platform_mkdir_p_private(root) ||
        nk_platform_inspect_entry(root, &size) != NK_ENTRY_DIRECTORY) return 0;
    int n = snprintf(path, NK_MAX_PATH, "%s/port-%.4s%s-%s-%u.ini", root, disc, digits, p->name, p->id);
    return n > 0 && (size_t)n + sizeof ".tmp" <= NK_MAX_PATH;
}

/* A version line, one line per override (32-bit id, kind and signed value), then an end marker
 * so a cut after a whole row also fails. Parse into scratch until the entire file checks out. */
#define VALUE_LINE sizeof("4294967295 4 -2147483648\n")
#define VALUE_BYTES (sizeof("NK1\nend\n") - 1 + NK_PORT_ROWS * (VALUE_LINE - 1))

static int read_values(const char *path, NkPortPage *p) {
    uint64_t size;
    NkEntryKind kind = nk_platform_inspect_entry(path, &size);
    if (kind == NK_ENTRY_MISSING) return 1;
    if (kind != NK_ENTRY_FILE || size > VALUE_BYTES) return 0;
    FILE *f = nk_platform_open_regular_file(path);
    if (!f) return 0;
    char data[VALUE_BYTES + 1];
    int ok = nk_platform_file_has_one_name(f) && fread(data, 1, sizeof data, f) == size && !ferror(f);
    if (fclose(f) || !ok || memchr(data, 0, size)) return 0;
    data[size] = 0;
    if (strncmp(data, "NK1\n", 4)) return 0;
    int values[NK_PORT_ROWS], seen[NK_PORT_ROWS] = {0};
    const char *line = data + 4;
    while (strcmp(line, "end\n")) {
        unsigned long long id;
        unsigned type;
        long long value;
        char copy[VALUE_LINE];
        if (sscanf(line, "%10llu %1u %11lld", &id, &type, &value) != 3 ||
            value < INT32_MIN || value > INT32_MAX) return 0;
        unsigned i = 0;
        while (i < p->count && p->rows[i].id != id) ++i;
        if (i == p->count || seen[i] || type != (unsigned)p->rows[i].kind ||
            type == NK_PORT_TEXT || type == NK_PORT_ACTION) return 0;
        snprintf(copy, sizeof copy, "%u %u %d\n", p->rows[i].id, type, (int)value);
        if (strncmp(line, copy, strlen(copy))) return 0;
        line += strlen(copy);
        seen[i] = 1;
        values[i] = (int)value;
    }
    for (unsigned i = 0; i < p->count; ++i) {
        if (!seen[i]) continue;
        if (fits(&p->rows[i], values[i])) p->rows[i].value = values[i];
        else fprintf(stderr, "PORT_VALUE_RANGE: page %u row %u uses its default\n", p->id, p->rows[i].id);
    }
    return 1;
}

static int save_values(unsigned page) {
    const char *path = s_paths[page];
    const NkPortPage *p = &s_pages[page];
    char tmp[NK_MAX_PATH + sizeof ".tmp"];
    if (!*path) return 0;
    uint64_t size;
    if (nk_platform_inspect_entry(path, &size) != NK_ENTRY_MISSING) {
        FILE *old = nk_platform_open_regular_file(path);
        if (!old) return 0;
        int plain = nk_platform_file_has_one_name(old);
        if (fclose(old) || !plain) return 0;
    }
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = nk_platform_fopen_private(tmp, "wbx");
    if (!f) return 0;
    int ok = fputs("NK1\n", f) >= 0;
    for (unsigned i = 0; ok && i < p->count; ++i) {
        const NkPortRow *r = &p->rows[i];
        if (r->value != s_defaults[page][i])
            ok = fprintf(f, "%u %u %d\n", r->id, (unsigned)r->kind, r->value) > 0;
    }
    ok = ok && fputs("end\n", f) >= 0;
    if (!fclose(f) && ok && !nk_rename_utf8(tmp, path)) return 1;
    nk_remove_utf8(tmp);
    return 0;
}

static const char *port_page(NkPortPage *p) {
    if (!s_starting) return refuse("PORT_MENU_CLOSED");
    const char *accept = getenv("SR_HEADLESS_ACCEPT_PRESENTED_FRAMES");
    if (accept && *accept) return refuse("PORT_MENU_DISABLED");
    const char *why = validate(p);
    if (why) return refuse(why);
    for (unsigned i = 0; i < p->count; ++i) s_defaults[s_count][i] = p->rows[i].value;
    if (!value_path(s_paths[s_count], p)) {
        s_paths[s_count][0] = 0;
        fprintf(stderr, "PORT_NO_STORAGE: check the disc ID and data folder\n");
    } else if (!read_values(s_paths[s_count], p)) {
        fprintf(stderr, "PORT_VALUES_INVALID: page %u uses its defaults\n", p->id);
    }
    s_pages[s_count++] = *p;
    return NULL;
}

const char *nk_port_change(unsigned index, int direction) {
    unsigned page = index / NK_PORT_ROWS, row = index % NK_PORT_ROWS;
    if (s_changing || s_starting) return refuse("PORT_MENU_BUSY");
    if (page >= s_count || row >= s_pages[page].count || direction < -1 || direction > 1)
        return refuse("PORT_INPUT_INVALID");
    NkPortPage *p = &s_pages[page];
    NkPortRow *r = &p->rows[row];
    if (r->kind == NK_PORT_TEXT || (r->kind == NK_PORT_ACTION && direction))
        return refuse("PORT_INPUT_INVALID");
    if (r->kind != NK_PORT_ACTION) {
        int step = r->kind == NK_PORT_NUMBER ? r->step : 1;
        int64_t next = r->value + (int64_t)(direction ? direction : 1) * step;
        if (next < INT32_MIN || next > INT32_MAX || !fits(r, (int)next)) {
            if (direction) return NULL;
            next = r->min;
        }
        r->value = (int)next;
        if (!save_values(page)) fprintf(stderr, "PORT_SAVE_FAILED: the change lasts for this run only\n");
    }
    s_changing = 1;
    check_before();
    p->changed(p->id, r->id, r->value);
    check_after("a menu change");
    s_changing = 0;
    return NULL;
}
#else
static const char *port_page(NkPortPage *p) {
    (void)p;
    return refuse("PORT_MENU_DISABLED");
}
#endif
#endif

static void run_start(void *result) {
    const NkPort port = { sizeof port, NK_PORT_API_VERSION, port_listen
#if NK_PORT_API_VERSION >= 2
        , port_page
#endif
    };
    *(int *)result = nk_port_start(&port);
}

int nk_port_run_start(void) {
    int result = 1;
    fprintf(stderr, "PORT_CODE: this build has a port's own code (NK_PORT_API %d); it doesn't go online\n",
            NK_PORT_API_VERSION);
    s_starting = 1;
    check_before();
    sr_coro_call_on_thread_stack(run_start, &result);
    check_after("nk_port_start");
    s_starting = 0;
    if (result != 0)
        fprintf(stderr, "PORT_START_REFUSED: the port's nk_port_start gave %d; the game doesn't start\n", result);
    return result;
}

void nk_port_refuse_direct_run(void) {
    fprintf(stderr, "PORT_NEEDS_SCHEDULER: this build has a port's own code, and only a run with --sched or "
                    "--gui can start it; the game doesn't start\n");
}

typedef struct { NkPortListener listener; void *user; NkPortEvent event; } PortCall;

static void run_listener(void *call) {
    PortCall *c = (PortCall *)call;
    c->listener(&c->event, c->user);
}

void nk_port_event(NkPortEventKind kind, uint32_t address, uint32_t bytes, const char *name) {
    NkPortEvent event;
    memset(&event, 0, sizeof event);
    event.size = sizeof event;
    event.kind = (uint32_t)kind;
    event.address = address;
    event.bytes = bytes;
    if (name) {
        const size_t length = strlen(name), room = sizeof event.name - 1u;
        if (length > room) {
            name += length - room;
            while (((unsigned char)*name & 0xC0u) == 0x80u) name++;   /* the rest of a cut character */
        }
        snprintf(event.name, sizeof event.name, "%s", name);
    }
    for (unsigned i = 0; i < s_listener_count; i++) {
        /* A copy each: what one listener does to it, the next one doesn't see. */
        PortCall call = { s_listeners[i].listener, s_listeners[i].user, event };
        check_before();
        sr_coro_call_on_thread_stack(run_listener, &call);
        check_after("an event");
    }
}
