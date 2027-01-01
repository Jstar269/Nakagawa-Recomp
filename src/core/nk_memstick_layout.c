/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* The shared Memory Stick's paths and its layout record (#2744); nk_memstick_layout.h has the
   layout and the rules. */

#include "nk_memstick_layout.h"

#include "nk_json.h"
#include "nk_platform.h"
#include "nk_shared_helpers.h"

#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MIGRATION_PREFIX NK_MEMSTICK_MIGRATION_NAME "/"
/* The first move's journal folder there, and the file it writes in it just before it puts the
   stick in place, which stays from then on. */
#define SAVEDATA_MOVE_JOURNAL "psp-savedata"
#define SAVEDATA_MOVE_PROMOTION "promotion.json"

static void layout_error(char *err, size_t err_size, const char *format, ...) {
    if (!err || err_size == 0u) return;
    va_list args;
    va_start(args, format);
    int written = vsnprintf(err, err_size, format, args);
    va_end(args);
    if (written < 0) err[0] = '\0';
}

const char *nk_memstick_layout_result_code(NkMemstickLayoutResult result) {
    switch (result) {
        case NK_MEMSTICK_LAYOUT_OK: return "SAVES_LAYOUT_OK";
        case NK_MEMSTICK_LAYOUT_ABSENT: return "SAVES_LAYOUT_ABSENT";
        case NK_MEMSTICK_LAYOUT_NEWER: return "SAVES_LAYOUT_NEWER";
        case NK_MEMSTICK_LAYOUT_DAMAGED: return "SAVES_LAYOUT_DAMAGED";
        case NK_MEMSTICK_LAYOUT_IO: return "SAVES_LAYOUT_IO";
        case NK_MEMSTICK_LAYOUT_INVALID: return "SAVES_LAYOUT_INVALID";
        case NK_MEMSTICK_LAYOUT_RECORD_MISSING: return "SAVES_LAYOUT_RECORD_MISSING";
        case NK_MEMSTICK_LAYOUT_STICK_MISSING: return "SAVES_LAYOUT_STICK_MISSING";
    }
    return "SAVES_LAYOUT_INVALID";
}

const char *nk_memstick_state_name(NkMemstickState state) {
    switch (state) {
        case NK_MEMSTICK_STATE_MOVING: return "moving";
        case NK_MEMSTICK_STATE_READY: return "ready";
    }
    return "";
}

const char *nk_memstick_source_status_name(NkMemstickSourceStatus status) {
    switch (status) {
        case NK_MEMSTICK_SOURCE_MOVED: return "moved";
        case NK_MEMSTICK_SOURCE_PENDING: return "pending";
        case NK_MEMSTICK_SOURCE_LEFT_BY_CHOICE: return "left-by-choice";
        case NK_MEMSTICK_SOURCE_CHANGED_AFTER_MOVE: return "changed-after-move";
        case NK_MEMSTICK_SOURCE_NOT_A_SLOT: return "not-a-slot";
    }
    return "";
}

static bool state_from_name(const char *name, NkMemstickState *out) {
    if (strcmp(name, "moving") == 0) *out = NK_MEMSTICK_STATE_MOVING;
    else if (strcmp(name, "ready") == 0) *out = NK_MEMSTICK_STATE_READY;
    else return false;
    return true;
}

static bool status_from_name(const char *name, NkMemstickSourceStatus *out) {
    static const NkMemstickSourceStatus all[] = {
        NK_MEMSTICK_SOURCE_MOVED, NK_MEMSTICK_SOURCE_PENDING, NK_MEMSTICK_SOURCE_LEFT_BY_CHOICE,
        NK_MEMSTICK_SOURCE_CHANGED_AFTER_MOVE, NK_MEMSTICK_SOURCE_NOT_A_SLOT};
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); ++i) {
        if (strcmp(name, nk_memstick_source_status_name(all[i])) == 0) {
            *out = all[i];
            return true;
        }
    }
    return false;
}

static bool state_known(NkMemstickState state) {
    return state == NK_MEMSTICK_STATE_MOVING || state == NK_MEMSTICK_STATE_READY;
}

static bool status_known(NkMemstickSourceStatus status) {
    return nk_memstick_source_status_name(status)[0] != '\0';
}

/* ---- Paths ---- */

static bool layout_join(const char *saves, const char *name, char out[NK_MAX_PATH]) {
    out[0] = '\0';
    return nk_shared_path_join(out, NK_MAX_PATH, saves, name, nk_platform_path_separator(),
                               NK_SHARED_PATH_JOIN_ALWAYS,
                               NK_SHARED_PATH_REJECT_ABSOLUTE_RIGHT |
                                   NK_SHARED_PATH_REQUIRE_FIT |
                                   NK_SHARED_PATH_REQUIRE_POSITIVE_LENGTH);
}

bool nk_memstick_layout_paths(const char *saves_root, NkMemstickPaths *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (!saves_root || !saves_root[0]) return false;
    size_t length = strlen(saves_root);
    if (length >= sizeof(out->saves)) return false;
    memcpy(out->saves, saves_root, length + 1u);
    bool ok = layout_join(out->saves, NK_MEMSTICK_STICK_NAME, out->stick) &&
              layout_join(out->saves, NK_MEMSTICK_STAGING_NAME, out->staging) &&
              layout_join(out->saves, NK_MEMSTICK_RECORD_NAME, out->record) &&
              layout_join(out->saves, NK_MEMSTICK_RECORD_TEMP_NAME, out->record_temp) &&
              layout_join(out->saves, NK_MEMSTICK_MIGRATION_NAME, out->migration) &&
              layout_join(out->saves, NK_MEMSTICK_KEPT_COPIES_NAME, out->kept_copies) &&
              layout_join(out->saves, NK_MEMSTICK_LOCK_NAME, out->lock) &&
              layout_join(out->saves, NK_MEMSTICK_OWNER_NAME, out->owner) &&
              layout_join(out->saves, NK_MEMSTICK_CLAIMS_NAME, out->claims);
    if (!ok) memset(out, 0, sizeof(*out));
    return ok;
}

bool nk_memstick_layout_resolve_paths(NkMemstickPaths *out) {
    if (!out) return false;
    char saves[NK_MAX_PATH];
    if (!nk_platform_resolve_path(NK_PATH_SAVES, saves, sizeof(saves))) {
        memset(out, 0, sizeof(*out));
        return false;
    }
    return nk_memstick_layout_paths(saves, out);
}

static unsigned char ascii_fold(unsigned char byte) {
    return byte >= 'A' && byte <= 'Z' ? (unsigned char)(byte + ('a' - 'A')) : byte;
}

static int ascii_compare_ignoring_case(const char *a, const char *b) {
    while (*a && ascii_fold((unsigned char)*a) == ascii_fold((unsigned char)*b)) {
        ++a;
        ++b;
    }
    return (int)ascii_fold((unsigned char)*a) - (int)ascii_fold((unsigned char)*b);
}

static bool ascii_equal_ignoring_case(const char *a, const char *b) {
    return ascii_compare_ignoring_case(a, b) == 0;
}

bool nk_memstick_layout_is_reserved_name(const char *name) {
    static const char *const reserved[] = {
        NK_MEMSTICK_STICK_NAME, NK_MEMSTICK_STAGING_NAME, NK_MEMSTICK_RECORD_NAME,
        NK_MEMSTICK_RECORD_TEMP_NAME, NK_MEMSTICK_MIGRATION_NAME, NK_MEMSTICK_KEPT_COPIES_NAME,
        NK_MEMSTICK_LOCK_NAME, NK_MEMSTICK_OWNER_NAME, NK_MEMSTICK_CLAIMS_NAME,
        NK_MEMSTICK_INSTALL_NAME};
    if (!name) return false;
    for (size_t i = 0; i < sizeof(reserved) / sizeof(reserved[0]); ++i) {
        if (ascii_equal_ignoring_case(name, reserved[i])) return true;
    }
    return false;
}

/* ---- Names ---- */

/* No C0 control byte and no DEL: a name the record holds is shown on screen and in the log. */
static bool text_printable(const char *text, size_t length) {
    for (size_t i = 0; i < length; ++i) {
        unsigned char ch = (unsigned char)text[i];
        if (ch < 0x20u || ch == 0x7fu) return false;
    }
    return nk_json_validate_utf8((const uint8_t *)text, length);
}

static bool written_by_valid(const char *text) {
    if (!text) return false;
    size_t length = strlen(text);
    if (length == 0u || length > NK_MEMSTICK_WRITTEN_BY_MAX_BYTES) return false;
    for (size_t i = 0; i < length; ++i) {
        unsigned char ch = (unsigned char)text[i];
        if (ch < 0x20u || ch > 0x7eu) return false;
    }
    return true;
}

/* A Windows device name (CON, PRN, AUX, NUL, COM1-9, LPT1-9), in any ASCII case, alone or before
   an extension: Windows opens the device, not a folder, for "nul" or "COM1.txt". The name before
   the first dot is compared with its trailing spaces dropped, as Windows drops them. */
static bool windows_device_name(const char *name) {
    static const char *const devices[] = {"CON", "PRN", "AUX", "NUL"};
    size_t stem = strcspn(name, ".");
    while (stem > 0u && name[stem - 1u] == ' ') --stem;
    if (stem < 3u || stem > 4u) return false;
    char upper[5];
    for (size_t i = 0; i < stem; ++i) {
        char ch = name[i];
        upper[i] = (ch >= 'a' && ch <= 'z') ? (char)(ch - 'a' + 'A') : ch;
    }
    upper[stem] = '\0';
    if (stem == 3u) {
        for (size_t i = 0; i < sizeof(devices) / sizeof(devices[0]); ++i) {
            if (strcmp(upper, devices[i]) == 0) return true;
        }
        return false;
    }
    return (strncmp(upper, "COM", 3u) == 0 || strncmp(upper, "LPT", 3u) == 0) &&
           upper[3] >= '1' && upper[3] <= '9';
}

/* A single portable path component with no platform separators, special names or aliases. */
static bool component_valid(const char *name) {
    if (!name) return false;
    size_t length = strlen(name);
    if (length == 0u || length > NK_MEMSTICK_SLOT_MAX_BYTES) return false;
    if (strpbrk(name, "<>:\"/\\|?*")) return false;
    if (name[length - 1u] == '.' || name[length - 1u] == ' ') return false;
    if (!text_printable(name, length)) return false;
    if (windows_device_name(name)) return false;
    return true;
}

static bool slot_valid(const char *slot) {
    return component_valid(slot) && !nk_memstick_layout_is_reserved_name(slot);
}

/* A named code: a capital letter, then capitals, digits and underscores. */
static bool reason_valid(const char *reason) {
    size_t length = strlen(reason);
    if (length == 0u || length > NK_MEMSTICK_REASON_MAX_BYTES) return false;
    if (reason[0] < 'A' || reason[0] > 'Z') return false;
    for (size_t i = 1; i < length; ++i) {
        char ch = reason[i];
        if (!((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_')) return false;
    }
    return true;
}

/* A file under .nakagawa-migration/, named with '/' whatever the host: no empty, "." or ".."
   component, no backslash, so it never reaches outside that folder. */
static bool record_path_valid(const char *record) {
    size_t length = strlen(record);
    size_t prefix = sizeof(MIGRATION_PREFIX) - 1u;
    if (length <= prefix || length > NK_MEMSTICK_RECORD_PATH_MAX_BYTES) return false;
    if (strncmp(record, MIGRATION_PREFIX, prefix) != 0) return false;
    if (strchr(record, '\\') || !text_printable(record, length)) return false;
    const char *part = record + prefix;
    for (;;) {
        const char *end = strchr(part, '/');
        size_t part_length = end ? (size_t)(end - part) : strlen(part);
        if (part_length == 0u) return false;
        if (part_length == 1u && part[0] == '.') return false;
        if (part_length == 2u && part[0] == '.' && part[1] == '.') return false;
        if (!end) return true;
        part = end + 1;
    }
}

/* Every check a source passes, in the layout or on its way in. */
static bool source_check(const char *slot, NkMemstickSourceStatus status, const char *record,
                         const char *reason, char *err, size_t err_size) {
    if (!slot_valid(slot)) {
        layout_error(err, err_size, "a source's slot is not a folder name the record can hold");
        return false;
    }
    if (!status_known(status)) {
        layout_error(err, err_size, "source %s has an unknown status", slot);
        return false;
    }
    if (record[0] && !record_path_valid(record)) {
        layout_error(err, err_size, "source %s names a record outside %s", slot,
                     NK_MEMSTICK_MIGRATION_NAME);
        return false;
    }
    if (reason[0] && !reason_valid(reason)) {
        layout_error(err, err_size, "source %s has a reason that is not a named code", slot);
        return false;
    }
    bool needs_record = status == NK_MEMSTICK_SOURCE_MOVED ||
                        status == NK_MEMSTICK_SOURCE_CHANGED_AFTER_MOVE;
    if (needs_record && !record[0]) {
        layout_error(err, err_size, "source %s is %s but names no record", slot,
                     nk_memstick_source_status_name(status));
        return false;
    }
    if (status == NK_MEMSTICK_SOURCE_PENDING && !reason[0]) {
        layout_error(err, err_size, "source %s is pending but gives no reason", slot);
        return false;
    }
    if (status == NK_MEMSTICK_SOURCE_NOT_A_SLOT && record[0]) {
        layout_error(err, err_size, "source %s is not a slot but names a record", slot);
        return false;
    }
    return true;
}

/* ---- The layout in memory ---- */

static char *copy_text(const char *text) {
    size_t length = strlen(text);
    char *copy = (char *)malloc(length + 1u);
    if (copy) memcpy(copy, text, length + 1u);
    return copy;
}

static void source_release(NkMemstickSource *source) {
    free(source->slot);
    free(source->record);
    free(source->reason);
    memset(source, 0, sizeof(*source));
}

bool nk_memstick_layout_init(NkMemstickLayout *layout, NkMemstickState state,
                             const char *written_by) {
    if (!layout) return false;
    memset(layout, 0, sizeof(*layout));
    if (!state_known(state) || !written_by_valid(written_by)) return false;
    layout->schema_version = NK_MEMSTICK_LAYOUT_SCHEMA_VERSION;
    layout->state = state;
    memcpy(layout->written_by, written_by, strlen(written_by) + 1u);
    return true;
}

void nk_memstick_layout_free(NkMemstickLayout *layout) {
    if (!layout) return;
    for (size_t i = 0; i < layout->source_count; ++i) source_release(&layout->sources[i]);
    free(layout->sources);
    memset(layout, 0, sizeof(*layout));
}

const NkMemstickSource *nk_memstick_layout_find_source(const NkMemstickLayout *layout,
                                                       const char *slot) {
    if (!layout || !slot) return NULL;
    for (size_t i = 0; i < layout->source_count; ++i) {
        if (strcmp(layout->sources[i].slot, slot) == 0) return &layout->sources[i];
    }
    return NULL;
}

/* The first of the first `count` sources whose slot is `slot` without ASCII case, or NULL: on
   NTFS and APFS "ulus99999" and "ULUS99999" are one folder, so they are one slot. */
static const NkMemstickSource *find_folded_source(const NkMemstickLayout *layout, size_t count,
                                                  const char *slot) {
    for (size_t i = 0; i < count; ++i) {
        if (ascii_equal_ignoring_case(layout->sources[i].slot, slot)) return &layout->sources[i];
    }
    return NULL;
}

NkMemstickLayoutResult nk_memstick_layout_put_source(NkMemstickLayout *layout, const char *slot,
                                                     NkMemstickSourceStatus status,
                                                     const char *record, const char *reason,
                                                     char *err, size_t err_size) {
    if (!record) record = "";
    if (!reason) reason = "";
    if (!layout || layout->schema_version != NK_MEMSTICK_LAYOUT_SCHEMA_VERSION) {
        layout_error(err, err_size, "the layout is not an initialised version-1 layout");
        return NK_MEMSTICK_LAYOUT_INVALID;
    }
    if (!source_check(slot, status, record, reason, err, err_size)) {
        return NK_MEMSTICK_LAYOUT_INVALID;
    }
    NkMemstickSource *existing = (NkMemstickSource *)nk_memstick_layout_find_source(layout, slot);
    const NkMemstickSource *folded = existing ? NULL
        : find_folded_source(layout, layout->source_count, slot);
    if (folded && folded->status == NK_MEMSTICK_SOURCE_LEFT_BY_CHOICE) {
        /* A folder the user left out can come back under another spelling of its name. */
        existing = (NkMemstickSource *)folded;
    } else if (folded) {
        layout_error(err, err_size, "source %s is source %s in another case", slot, folded->slot);
        return NK_MEMSTICK_LAYOUT_INVALID;
    }
    if (!existing && layout->source_count >= NK_MEMSTICK_LAYOUT_MAX_SOURCES) {
        layout_error(err, err_size, "the layout already holds %u sources",
                     (unsigned)NK_MEMSTICK_LAYOUT_MAX_SOURCES);
        return NK_MEMSTICK_LAYOUT_INVALID;
    }
    NkMemstickSource fresh = {0};
    fresh.status = status;
    fresh.slot = copy_text(slot);
    fresh.record = copy_text(record);
    fresh.reason = copy_text(reason);
    if (!fresh.slot || !fresh.record || !fresh.reason) {
        source_release(&fresh);
        layout_error(err, err_size, "out of memory");
        return NK_MEMSTICK_LAYOUT_IO;
    }
    if (existing) {
        source_release(existing);
        *existing = fresh;
        return NK_MEMSTICK_LAYOUT_OK;
    }
    if (layout->source_count == layout->source_capacity) {
        size_t capacity = layout->source_capacity ? layout->source_capacity * 2u : 16u;
        if (capacity > NK_MEMSTICK_LAYOUT_MAX_SOURCES) capacity = NK_MEMSTICK_LAYOUT_MAX_SOURCES;
        NkMemstickSource *grown = (NkMemstickSource *)realloc(
            layout->sources, capacity * sizeof(*grown));
        if (!grown) {
            source_release(&fresh);
            layout_error(err, err_size, "out of memory");
            return NK_MEMSTICK_LAYOUT_IO;
        }
        layout->sources = grown;
        layout->source_capacity = capacity;
    }
    layout->sources[layout->source_count++] = fresh;
    return NK_MEMSTICK_LAYOUT_OK;
}

/* A layout format and write accept: what parse would read back as the same layout. */
static bool layout_check(const NkMemstickLayout *layout, char *err, size_t err_size) {
    if (!layout || layout->schema_version != NK_MEMSTICK_LAYOUT_SCHEMA_VERSION) {
        layout_error(err, err_size, "the layout is not version %d",
                     NK_MEMSTICK_LAYOUT_SCHEMA_VERSION);
        return false;
    }
    if (!memchr(layout->written_by, '\0', sizeof(layout->written_by)) ||
        !written_by_valid(layout->written_by)) {
        layout_error(err, err_size, "written_by is not 1 to %u printable ASCII characters",
                     (unsigned)NK_MEMSTICK_WRITTEN_BY_MAX_BYTES);
        return false;
    }
    if (!state_known(layout->state)) {
        layout_error(err, err_size, "the layout's state is unknown");
        return false;
    }
    if (layout->source_count > NK_MEMSTICK_LAYOUT_MAX_SOURCES ||
        (layout->source_count && !layout->sources)) {
        layout_error(err, err_size, "the layout's sources are out of range");
        return false;
    }
    for (size_t i = 0; i < layout->source_count; ++i) {
        const NkMemstickSource *source = &layout->sources[i];
        if (!source->slot || !source->record || !source->reason) {
            layout_error(err, err_size, "source %u is incomplete", (unsigned)i);
            return false;
        }
        if (!source_check(source->slot, source->status, source->record, source->reason,
                          err, err_size)) {
            return false;
        }
        if (find_folded_source(layout, i, source->slot)) {
            layout_error(err, err_size, "source %s is listed twice (ASCII case aside)",
                         source->slot);
            return false;
        }
    }
    return true;
}

/* ---- Parse ---- */

/* The member `key` of `object`; *count is how many members have that key. */
static const NkJsonNode *object_member(const NkJsonNode *object, const char *key,
                                       size_t *count) {
    const NkJsonNode *found = NULL;
    *count = 0u;
    for (size_t i = 0; i < object->u.obj.count; ++i) {
        if (strcmp(object->u.obj.members[i].key, key) == 0) {
            if (!found) found = object->u.obj.members[i].val;
            ++*count;
        }
    }
    return found;
}

/* The string member `key`: NULL with *ok true when absent and optional; *ok false when it is
   repeated, not a string, or absent and required. */
static const char *string_member(const NkJsonNode *object, const char *key, bool required,
                                 bool *ok) {
    size_t count = 0u;
    const NkJsonNode *node = object_member(object, key, &count);
    *ok = count <= 1u && (count == 1u ? node->type == NK_JSON_STRING : !required);
    return *ok && node ? node->u.str_val : NULL;
}

static NkMemstickLayoutResult parse_source(const NkJsonNode *node, size_t index,
                                           NkMemstickLayout *out, char *err, size_t err_size) {
    if (node->type != NK_JSON_OBJECT) {
        layout_error(err, err_size, "source %u is not an object", (unsigned)index);
        return NK_MEMSTICK_LAYOUT_DAMAGED;
    }
    bool slot_ok = false, status_ok = false, record_ok = false, reason_ok = false;
    const char *slot = string_member(node, "slot", true, &slot_ok);
    const char *status_name = string_member(node, "status", true, &status_ok);
    const char *record = string_member(node, "record", false, &record_ok);
    const char *reason = string_member(node, "reason", false, &reason_ok);
    if (!slot_ok || !status_ok || !record_ok || !reason_ok) {
        layout_error(err, err_size, "source %u needs one string slot and status, and at most "
                     "one string record and reason", (unsigned)index);
        return NK_MEMSTICK_LAYOUT_DAMAGED;
    }
    NkMemstickSourceStatus status;
    if (!status_from_name(status_name, &status)) {
        layout_error(err, err_size, "source %u has an unknown status", (unsigned)index);
        return NK_MEMSTICK_LAYOUT_DAMAGED;
    }
    if (find_folded_source(out, out->source_count, slot)) {
        layout_error(err, err_size, "source %s is listed twice (ASCII case aside)", slot);
        return NK_MEMSTICK_LAYOUT_DAMAGED;
    }
    NkMemstickLayoutResult put = nk_memstick_layout_put_source(out, slot, status, record, reason,
                                                               err, err_size);
    return put == NK_MEMSTICK_LAYOUT_INVALID ? NK_MEMSTICK_LAYOUT_DAMAGED : put;
}

/* The members after schema_version, for a version-1 record. */
static NkMemstickLayoutResult parse_body(const NkJsonNode *root, NkMemstickLayout *out,
                                         char *err, size_t err_size) {
    bool kind_ok = false, stick_ok = false, state_ok = false, by_ok = false;
    const char *kind = string_member(root, "layout", true, &kind_ok);
    const char *stick = string_member(root, "stick", true, &stick_ok);
    const char *state_name = string_member(root, "state", true, &state_ok);
    const char *written_by = string_member(root, "written_by", true, &by_ok);
    if (!kind_ok || !stick_ok || !state_ok || !by_ok) {
        layout_error(err, err_size, "it needs exactly one string layout, stick, state and "
                     "written_by");
        return NK_MEMSTICK_LAYOUT_DAMAGED;
    }
    if (strcmp(kind, NK_MEMSTICK_LAYOUT_KIND) != 0 ||
        strcmp(stick, NK_MEMSTICK_STICK_NAME) != 0) {
        layout_error(err, err_size, "a version-1 record is layout \"%s\" with stick \"%s\"",
                     NK_MEMSTICK_LAYOUT_KIND, NK_MEMSTICK_STICK_NAME);
        return NK_MEMSTICK_LAYOUT_DAMAGED;
    }
    NkMemstickState state;
    if (!state_from_name(state_name, &state)) {
        layout_error(err, err_size, "its state is neither moving nor ready");
        return NK_MEMSTICK_LAYOUT_DAMAGED;
    }
    if (!nk_memstick_layout_init(out, state, written_by)) {
        layout_error(err, err_size, "written_by is not 1 to %u printable ASCII characters",
                     (unsigned)NK_MEMSTICK_WRITTEN_BY_MAX_BYTES);
        return NK_MEMSTICK_LAYOUT_DAMAGED;
    }
    size_t count = 0u;
    const NkJsonNode *sources = object_member(root, "sources", &count);
    if (count != 1u || sources->type != NK_JSON_ARRAY) {
        layout_error(err, err_size, "it needs exactly one sources array");
        return NK_MEMSTICK_LAYOUT_DAMAGED;
    }
    size_t source_count = nk_json_array_count(sources);
    if (source_count > NK_MEMSTICK_LAYOUT_MAX_SOURCES) {
        layout_error(err, err_size, "it lists more than %u sources",
                     (unsigned)NK_MEMSTICK_LAYOUT_MAX_SOURCES);
        return NK_MEMSTICK_LAYOUT_DAMAGED;
    }
    for (size_t i = 0; i < source_count; ++i) {
        NkMemstickLayoutResult result = parse_source(nk_json_array_get(sources, i), i, out,
                                                     err, err_size);
        if (result != NK_MEMSTICK_LAYOUT_OK) return result;
    }
    return NK_MEMSTICK_LAYOUT_OK;
}

NkMemstickLayoutResult nk_memstick_layout_parse(const char *text, size_t length,
                                                NkMemstickLayout *out,
                                                char *err, size_t err_size) {
    if (!out) {
        layout_error(err, err_size, "no layout to parse into");
        return NK_MEMSTICK_LAYOUT_INVALID;
    }
    memset(out, 0, sizeof(*out));
    if (!text || length == 0u) {
        layout_error(err, err_size, "it is empty");
        return NK_MEMSTICK_LAYOUT_DAMAGED;
    }
    if (length > NK_MEMSTICK_LAYOUT_MAX_BYTES) {
        layout_error(err, err_size, "it is larger than %u bytes",
                     (unsigned)NK_MEMSTICK_LAYOUT_MAX_BYTES);
        return NK_MEMSTICK_LAYOUT_DAMAGED;
    }
    char json_error[160] = "";
    NkJsonNode *root = nk_json_parse(text, length, json_error, sizeof(json_error));
    if (!root) {
        layout_error(err, err_size, "it is not JSON (%s)", json_error[0] ? json_error : "?");
        return NK_MEMSTICK_LAYOUT_DAMAGED;
    }
    NkMemstickLayoutResult result = NK_MEMSTICK_LAYOUT_DAMAGED;
    size_t count = 0u;
    const NkJsonNode *version = root->type == NK_JSON_OBJECT
        ? object_member(root, "schema_version", &count) : NULL;
    int64_t schema_version = 0;
    if (root->type != NK_JSON_OBJECT) {
        layout_error(err, err_size, "it is not a JSON object");
    } else if (count != 1u || !nk_json_get_int64(version, &schema_version)) {
        layout_error(err, err_size, "it has no single integer schema_version");
    } else if (schema_version > NK_MEMSTICK_LAYOUT_SCHEMA_VERSION) {
        layout_error(err, err_size, "it is schema_version %lld, and this Nakagawa reads %d; "
                     "a later Nakagawa wrote it", (long long)schema_version,
                     NK_MEMSTICK_LAYOUT_SCHEMA_VERSION);
        result = NK_MEMSTICK_LAYOUT_NEWER;
    } else if (schema_version < NK_MEMSTICK_LAYOUT_SCHEMA_VERSION) {
        layout_error(err, err_size, "schema_version %lld is not a version",
                     (long long)schema_version);
    } else {
        result = parse_body(root, out, err, err_size);
    }
    nk_json_free(root);
    if (result != NK_MEMSTICK_LAYOUT_OK) nk_memstick_layout_free(out);
    return result;
}

/* ---- Format ---- */

typedef struct {
    char *bytes;
    size_t length;
    size_t capacity;
    bool failed;
} LayoutText;

static void text_append(LayoutText *text, const char *bytes, size_t length) {
    if (text->failed) return;
    if (length > SIZE_MAX - text->length - 1u) {
        text->failed = true;
        return;
    }
    size_t needed = text->length + length + 1u;
    if (needed > text->capacity) {
        size_t capacity = text->capacity ? text->capacity : 1024u;
        while (capacity < needed) {
            if (capacity > SIZE_MAX / 2u) {
                capacity = needed;
                break;
            }
            capacity *= 2u;
        }
        char *grown = (char *)realloc(text->bytes, capacity);
        if (!grown) {
            text->failed = true;
            return;
        }
        text->bytes = grown;
        text->capacity = capacity;
    }
    memcpy(text->bytes + text->length, bytes, length);
    text->length += length;
    text->bytes[text->length] = '\0';
}

static void text_literal(LayoutText *text, const char *literal) {
    text_append(text, literal, strlen(literal));
}

/* A JSON string. The layout's text is valid UTF-8 with no control byte (layout_check), so only
   the quote and the backslash need an escape. */
static void text_string(LayoutText *text, const char *value) {
    text_literal(text, "\"");
    for (const char *run = value; *run;) {
        size_t plain = strcspn(run, "\"\\");
        text_append(text, run, plain);
        run += plain;
        if (*run) {
            char escaped[2] = {'\\', *run};
            text_append(text, escaped, sizeof(escaped));
            ++run;
        }
    }
    text_literal(text, "\"");
}

static void text_member(LayoutText *text, const char *key, const char *value) {
    text_string(text, key);
    text_literal(text, ": ");
    text_string(text, value);
}

NkMemstickLayoutResult nk_memstick_layout_format(const NkMemstickLayout *layout,
                                                 char **out_text, size_t *out_length,
                                                 char *err, size_t err_size) {
    if (out_text) *out_text = NULL;
    if (out_length) *out_length = 0u;
    if (!out_text || !layout_check(layout, err, err_size)) {
        if (!out_text) layout_error(err, err_size, "no buffer to format into");
        return NK_MEMSTICK_LAYOUT_INVALID;
    }
    LayoutText text = {0};
    char version[32];
    snprintf(version, sizeof(version), "{\n  \"schema_version\": %d,\n  ",
             NK_MEMSTICK_LAYOUT_SCHEMA_VERSION);
    text_literal(&text, version);
    text_member(&text, "layout", NK_MEMSTICK_LAYOUT_KIND);
    text_literal(&text, ",\n  ");
    text_member(&text, "stick", NK_MEMSTICK_STICK_NAME);
    text_literal(&text, ",\n  ");
    text_member(&text, "state", nk_memstick_state_name(layout->state));
    text_literal(&text, ",\n  ");
    text_member(&text, "written_by", layout->written_by);
    text_literal(&text, ",\n  \"sources\": [");
    for (size_t i = 0; i < layout->source_count; ++i) {
        const NkMemstickSource *source = &layout->sources[i];
        text_literal(&text, i ? ",\n    {" : "\n    {");
        text_member(&text, "slot", source->slot);
        text_literal(&text, ", ");
        text_member(&text, "status", nk_memstick_source_status_name(source->status));
        if (source->record[0]) {
            text_literal(&text, ", ");
            text_member(&text, "record", source->record);
        }
        if (source->reason[0]) {
            text_literal(&text, ", ");
            text_member(&text, "reason", source->reason);
        }
        text_literal(&text, "}");
    }
    text_literal(&text, layout->source_count ? "\n  ]\n}\n" : "]\n}\n");
    if (text.failed || !text.bytes) {
        free(text.bytes);
        layout_error(err, err_size, "out of memory");
        return NK_MEMSTICK_LAYOUT_IO;
    }
    *out_text = text.bytes;
    if (out_length) *out_length = text.length;
    return NK_MEMSTICK_LAYOUT_OK;
}

/* ---- Read and write ---- */

/* The whole file into a buffer the caller frees, held to the record's bound: *oversize when it
   is larger. False when it cannot be opened or read, or memory runs out. */
static bool read_record_file(const char *path, char **out_bytes, size_t *out_length,
                             bool *oversize) {
    *out_bytes = NULL;
    *out_length = 0u;
    *oversize = false;
    FILE *file = nk_fopen_utf8(path, "rb");
    if (!file) return false;
    LayoutText text = {0};
    char chunk[16384];
    size_t got;
    while (!text.failed && (got = fread(chunk, 1u, sizeof(chunk), file)) > 0u) {
        if (text.length + got > NK_MEMSTICK_LAYOUT_MAX_BYTES) {
            *oversize = true;
            break;
        }
        text_append(&text, chunk, got);
    }
    bool read_failed = ferror(file) != 0;
    fclose(file);
    if (text.failed || read_failed) {
        free(text.bytes);
        return false;
    }
    *out_bytes = text.bytes;
    *out_length = text.length;
    return true;
}

/* Whether something tells of a stick in this saves folder: the stick itself, or the first move's
   word that it put one in place. `trace` is its path. */
static bool layout_tells_of_a_stick(const NkMemstickPaths *paths, char trace[NK_MAX_PATH]) {
    char journal[NK_MAX_PATH];
    memcpy(trace, paths->stick, NK_MAX_PATH);
    return !nk_platform_path_missing(trace) ||
           (layout_join(paths->migration, SAVEDATA_MOVE_JOURNAL, journal) &&
            layout_join(journal, SAVEDATA_MOVE_PROMOTION, trace) &&
            !nk_platform_path_missing(trace));
}

NkMemstickLayoutResult nk_memstick_layout_read(const char *saves_root, NkMemstickLayout *out,
                                               char *err, size_t err_size) {
    if (out) memset(out, 0, sizeof(*out));
    NkMemstickPaths paths;
    if (!out || !nk_memstick_layout_paths(saves_root, &paths)) {
        layout_error(err, err_size, "SAVES_LAYOUT_INVALID: no saves folder to read from");
        return NK_MEMSTICK_LAYOUT_INVALID;
    }
    if (nk_platform_dir_exists(paths.record)) {
        layout_error(err, err_size, "SAVES_LAYOUT_DAMAGED: %s is a folder, not the layout record",
                     paths.record);
        return NK_MEMSTICK_LAYOUT_DAMAGED;
    }
    if (!nk_platform_file_exists(paths.record)) {
        char trace[NK_MAX_PATH];
        if (!layout_tells_of_a_stick(&paths, trace)) {
            layout_error(err, err_size, "SAVES_LAYOUT_ABSENT: %s does not exist", paths.record);
            return NK_MEMSTICK_LAYOUT_ABSENT;
        }
        /* The first move writes the record before it makes the stick, so a move in another
           window can finish between the two looks above: look for the record once more. Only a
           name the system says is not there is missing; any other is read below, and named
           SAVES_LAYOUT_IO when it can't be. */
        if (nk_platform_path_missing(paths.record)) {
            layout_error(err, err_size, "SAVES_LAYOUT_RECORD_MISSING: %s does not exist, but %s does",
                         paths.record, trace);
            return NK_MEMSTICK_LAYOUT_RECORD_MISSING;
        }
    }
    char *bytes = NULL;
    size_t length = 0u;
    bool oversize = false;
    if (!read_record_file(paths.record, &bytes, &length, &oversize)) {
        layout_error(err, err_size, "SAVES_LAYOUT_IO: %s cannot be read; it is left as it is",
                     paths.record);
        return NK_MEMSTICK_LAYOUT_IO;
    }
    char detail[384] = "";
    NkMemstickLayoutResult result;
    if (oversize) {
        snprintf(detail, sizeof(detail), "it is larger than %u bytes",
                 (unsigned)NK_MEMSTICK_LAYOUT_MAX_BYTES);
        result = NK_MEMSTICK_LAYOUT_DAMAGED;
    } else {
        result = nk_memstick_layout_parse(bytes, length, out, detail, sizeof(detail));
    }
    free(bytes);
    if (result != NK_MEMSTICK_LAYOUT_OK) {
        layout_error(err, err_size, "%s: %s: %s", nk_memstick_layout_result_code(result),
                     paths.record, detail);
    } else if (out->state == NK_MEMSTICK_STATE_READY && nk_platform_path_missing(paths.stick)) {
        /* The first move puts the stick in place before the record says "ready". */
        nk_memstick_layout_free(out);
        layout_error(err, err_size, "SAVES_LAYOUT_STICK_MISSING: %s says that the stick is ready, "
                     "but %s does not exist", paths.record, paths.stick);
        result = NK_MEMSTICK_LAYOUT_STICK_MISSING;
    }
    return result;
}

/* `wait`: the caller is a worker, so the record's move may wait for a program that holds it (#5900). */
static NkMemstickLayoutResult layout_write(const char *saves_root, const NkMemstickLayout *layout,
                                           bool wait, char *err, size_t err_size) {
    char detail[384] = "";
    if (!layout_check(layout, detail, sizeof(detail))) {
        layout_error(err, err_size, "SAVES_LAYOUT_INVALID: %s", detail);
        return NK_MEMSTICK_LAYOUT_INVALID;
    }
    NkMemstickPaths paths;
    if (!nk_memstick_layout_paths(saves_root, &paths)) {
        layout_error(err, err_size, "SAVES_LAYOUT_INVALID: no saves folder to write to");
        return NK_MEMSTICK_LAYOUT_INVALID;
    }
    /* The record on the disk decides whether it may be replaced. */
    NkMemstickLayout current;
    NkMemstickLayoutResult found = nk_memstick_layout_read(saves_root, &current, err, err_size);
    nk_memstick_layout_free(&current);
    if (found != NK_MEMSTICK_LAYOUT_OK && found != NK_MEMSTICK_LAYOUT_ABSENT &&
        found != NK_MEMSTICK_LAYOUT_RECORD_MISSING && found != NK_MEMSTICK_LAYOUT_STICK_MISSING) {
        size_t used = err ? strlen(err) : 0u;
        if (err && used < err_size) {
            layout_error(err + used, err_size - used, "; it is kept and not replaced");
        }
        return found;
    }
    char *text = NULL;
    size_t length = 0u;
    NkMemstickLayoutResult formatted = nk_memstick_layout_format(layout, &text, &length,
                                                                 detail, sizeof(detail));
    if (formatted != NK_MEMSTICK_LAYOUT_OK) {
        layout_error(err, err_size, "%s: %s", nk_memstick_layout_result_code(formatted), detail);
        return formatted;
    }
    FILE *file = nk_fopen_utf8(paths.record_temp, "wb");
    bool written = file != NULL;
    if (file) {
        written = fwrite(text, 1u, length, file) == length;
        written = nk_platform_sync_file(file) && written;
        written = fclose(file) == 0 && written;
    }
    free(text);
    if (!written) {
        if (file) (void)nk_remove_utf8(paths.record_temp);
        layout_error(err, err_size, "SAVES_LAYOUT_IO: %s cannot be written; the record is left "
                     "as it was", paths.record_temp);
        return NK_MEMSTICK_LAYOUT_IO;
    }
    if ((wait ? nk_replace_wait_utf8 : nk_rename_utf8)(paths.record_temp, paths.record) != 0) {
        (void)nk_remove_utf8(paths.record_temp);
        layout_error(err, err_size, "SAVES_LAYOUT_IO: %s cannot be renamed to %s; the record is "
                     "left as it was", paths.record_temp, paths.record);
        return NK_MEMSTICK_LAYOUT_IO;
    }
    if (!nk_platform_sync_dir(paths.saves)) {
        layout_error(err, err_size, "SAVES_LAYOUT_IO: %s is replaced, but %s could not be put on "
                     "the disk", paths.record, paths.saves);
        return NK_MEMSTICK_LAYOUT_IO;
    }
    if (err && err_size) err[0] = '\0';
    return NK_MEMSTICK_LAYOUT_OK;
}

NkMemstickLayoutResult nk_memstick_layout_write(const char *saves_root,
                                                const NkMemstickLayout *layout,
                                                char *err, size_t err_size) {
    return layout_write(saves_root, layout, false, err, err_size);
}

bool nk_memstick_saves_denied(const NkMemstickPaths *paths) {
    if (!nk_platform_path_missing(paths->record)) {
        FILE *record = nk_platform_open_regular_file(paths->record);
        if (!record) return nk_platform_os_error_is_denied(nk_platform_last_os_error());
        (void)fclose(record);
    }
    /* A folder in the lock file's place is in the way, whoever it belongs to. */
    NkFileLock lock;
    if (nk_platform_dir_exists(paths->lock)) return false;
    if (!nk_platform_file_lock_acquire(&lock, paths->lock, 0u))
        return lock.failure != NK_FILE_LOCK_HELD &&
               nk_platform_os_error_is_denied(nk_platform_last_os_error());
    nk_platform_file_lock_release(&lock);
    return false;
}

/* ---- The claims record ---- */

#define CLAIMS_SUFFIX ".json"
#define CLAIMS_TEMP_SUFFIX ".tmp"

const char *nk_memstick_claims_result_code(NkMemstickClaimsResult result) {
    switch (result) {
        case NK_MEMSTICK_CLAIMS_OK: return "SAVES_CLAIMS_OK";
        case NK_MEMSTICK_CLAIMS_ABSENT: return "SAVES_CLAIMS_ABSENT";
        case NK_MEMSTICK_CLAIMS_NEWER: return "SAVES_CLAIMS_NEWER";
        case NK_MEMSTICK_CLAIMS_DAMAGED: return "SAVES_CLAIMS_DAMAGED";
        case NK_MEMSTICK_CLAIMS_IO: return "SAVES_CLAIMS_IO";
        case NK_MEMSTICK_CLAIMS_INVALID: return "SAVES_CLAIMS_NAME_REFUSED";
        case NK_MEMSTICK_CLAIMS_FULL: return "SAVES_CLAIMS_FULL";
    }
    return "SAVES_CLAIMS_NAME_REFUSED";
}

/* Printable ASCII without a separator ('/', '\' or ':'), of 1 to max bytes. */
static bool claims_text_valid(const char *text, size_t length, size_t max) {
    if (length == 0u || length > max) return false;
    for (size_t i = 0; i < length; ++i) {
        unsigned char ch = (unsigned char)text[i];
        if (ch < 0x20u || ch > 0x7eu || ch == '/' || ch == '\\' || ch == ':') return false;
    }
    return true;
}

static bool claims_dot_segment(const char *text, size_t length) {
    return (length == 1u && text[0] == '.') || (length == 2u && text[0] == '.' && text[1] == '.');
}

bool nk_memstick_claims_game_name_valid(const char *name) {
    if (!name) return false;
    size_t length = strlen(name);
    return claims_text_valid(name, length, NK_MEMSTICK_CLAIMS_NAME_MAX_BYTES) &&
           !claims_dot_segment(name, length);
}

bool nk_memstick_claims_disc_id_valid(const char *disc_id) {
    return nk_memstick_claims_game_name_valid(disc_id) && component_valid(disc_id);
}

/* Component `index` of a '/' path: its start and length, false past the last one. */
static bool claims_component(const char *path, size_t index, const char **start, size_t *length) {
    const char *part = path;
    for (size_t i = 0; i < index; ++i) {
        part = strchr(part, '/');
        if (!part) return false;
        ++part;
    }
    *start = part;
    *length = strcspn(part, "/");
    return true;
}

static bool claims_component_is(const char *path, size_t index, const char *name) {
    const char *start;
    size_t length;
    if (!claims_component(path, index, &start, &length) || length != strlen(name)) return false;
    for (size_t i = 0; i < length; ++i) {
        if (ascii_fold((unsigned char)start[i]) != ascii_fold((unsigned char)name[i])) return false;
    }
    return true;
}

/* A path under PSP/SAVEDATA belongs to the game names, never to the paths list. */
static bool claims_under_savedata(const char *path) {
    return claims_component_is(path, 0u, "PSP") && claims_component_is(path, 1u, "SAVEDATA");
}

static bool claims_path_shape_valid(const char *path) {
    if (!path) return false;
    size_t length = strlen(path);
    if (length == 0u || length > NK_MEMSTICK_CLAIMS_PATH_MAX_BYTES) return false;
    for (const char *part = path;;) {
        size_t part_length = strcspn(part, "/");
        if (part_length == 0u || claims_dot_segment(part, part_length) ||
            !claims_text_valid(part, part_length, NK_MEMSTICK_CLAIMS_PATH_MAX_BYTES)) return false;
        if (!part[part_length]) return true;
        part += part_length + 1u;
    }
}

bool nk_memstick_claims_path_valid(const char *path) {
    return claims_path_shape_valid(path) && !claims_under_savedata(path);
}

bool nk_memstick_claims_disc_id_of(const char *path,
                                   char out[NK_MEMSTICK_CLAIMS_NAME_MAX_BYTES + 1u]) {
    out[0] = '\0';
    if (!path) return false;
    const char *name = path;
    for (const char *p = path; *p; ++p) {
        if (*p == '/' || *p == '\\') name = p + 1;
    }
    size_t length = strlen(name), suffix = sizeof(CLAIMS_SUFFIX) - 1u;
    if (length <= suffix || length - suffix > NK_MEMSTICK_CLAIMS_NAME_MAX_BYTES ||
        strcmp(name + length - suffix, CLAIMS_SUFFIX) != 0) return false;
    memcpy(out, name, length - suffix);
    out[length - suffix] = '\0';
    if (!nk_memstick_claims_disc_id_valid(out)) {
        out[0] = '\0';
        return false;
    }
    return true;
}

bool nk_memstick_claims_file(const char *saves_root, const char *disc_id, char out[NK_MAX_PATH]) {
    NkMemstickPaths paths;
    char name[NK_MEMSTICK_CLAIMS_NAME_MAX_BYTES + sizeof(CLAIMS_SUFFIX)];
    out[0] = '\0';
    if (!nk_memstick_claims_disc_id_valid(disc_id) ||
        !nk_memstick_layout_paths(saves_root, &paths)) return false;
    snprintf(name, sizeof(name), "%s%s", disc_id, CLAIMS_SUFFIX);
    return layout_join(paths.claims, name, out);
}

bool nk_memstick_claims_init(NkMemstickClaims *claims, const char *disc_id) {
    if (!claims) return false;
    memset(claims, 0, sizeof(*claims));
    if (!nk_memstick_claims_disc_id_valid(disc_id)) return false;
    memcpy(claims->disc_id, disc_id, strlen(disc_id) + 1u);
    return true;
}

static void claims_list_free(char **items, size_t count) {
    for (size_t i = 0; i < count; ++i) free(items[i]);
    free(items);
}

void nk_memstick_claims_free(NkMemstickClaims *claims) {
    if (!claims) return;
    claims_list_free(claims->game_names, claims->game_name_count);
    claims_list_free(claims->paths, claims->path_count);
    claims_list_free(claims->save_folders, claims->save_folder_count);
    memset(claims, 0, sizeof(*claims));
}

static NkMemstickClaimsResult claims_list_add(char ***items, size_t *count, size_t max,
                                              const char *text, bool *added) {
    *added = false;
    for (size_t i = 0; i < *count; ++i) {
        if (ascii_equal_ignoring_case((*items)[i], text)) return NK_MEMSTICK_CLAIMS_OK;
    }
    if (*count >= max) return NK_MEMSTICK_CLAIMS_FULL;
    char *copy = copy_text(text);
    char **grown = copy ? realloc(*items, (*count + 1u) * sizeof(**items)) : NULL;
    if (!grown) {
        free(copy);
        return NK_MEMSTICK_CLAIMS_IO;
    }
    grown[*count] = copy;
    *items = grown;
    ++*count;
    *added = true;
    return NK_MEMSTICK_CLAIMS_OK;
}

NkMemstickClaimsResult nk_memstick_claims_add_game_name(NkMemstickClaims *claims,
                                                        const char *name, bool *added) {
    bool ignored;
    if (!added) added = &ignored;
    *added = false;
    if (!claims || !nk_memstick_claims_game_name_valid(name)) return NK_MEMSTICK_CLAIMS_INVALID;
    return claims_list_add(&claims->game_names, &claims->game_name_count,
                           NK_MEMSTICK_CLAIMS_MAX_GAME_NAMES, name, added);
}

NkMemstickClaimsResult nk_memstick_claims_add_path(NkMemstickClaims *claims, const char *path,
                                                   bool *added) {
    bool ignored;
    if (!added) added = &ignored;
    *added = false;
    if (!claims || !nk_memstick_claims_path_valid(path)) return NK_MEMSTICK_CLAIMS_INVALID;
    return claims_list_add(&claims->paths, &claims->path_count, NK_MEMSTICK_CLAIMS_MAX_PATHS,
                           path, added);
}

NkMemstickClaimsResult nk_memstick_claims_add_save_folder(NkMemstickClaims *claims,
                                                          const char *name, bool *added) {
    bool ignored;
    if (!added) added = &ignored;
    *added = false;
    if (!claims || !nk_memstick_claims_game_name_valid(name)) return NK_MEMSTICK_CLAIMS_INVALID;
    return claims_list_add(&claims->save_folders, &claims->save_folder_count,
                           NK_MEMSTICK_CLAIMS_MAX_SAVE_FOLDERS, name, added);
}

/* Whether `path` is `folder`, `length` bytes long, or lies below it (ASCII case aside). */
static bool claims_at_or_below(const char *path, const char *folder, size_t length) {
    for (size_t i = 0; i < length; ++i) {
        if (ascii_fold((unsigned char)path[i]) != ascii_fold((unsigned char)folder[i])) return false;
    }
    return path[length] == '\0' || path[length] == '/';
}

NkMemstickClaimsResult nk_memstick_claims_rename_path(NkMemstickClaims *claims, const char *from,
                                                      const char *to, bool *changed) {
    bool ignored;
    if (!changed) changed = &ignored;
    *changed = false;
    if (!claims || !from || !to) return NK_MEMSTICK_CLAIMS_INVALID;
    NkMemstickClaimsResult result = NK_MEMSTICK_CLAIMS_OK;
    const size_t from_length = strlen(from), to_length = strlen(to);
    if (!from_length) return result;
    for (size_t i = 0; i < claims->path_count;) {
        char *path = claims->paths[i];
        if (!claims_at_or_below(path, from, from_length)) {
            ++i;
            continue;
        }
        const size_t rest = strlen(path + from_length) + 1u;
        char *moved = malloc(to_length + rest);
        if (!moved) return NK_MEMSTICK_CLAIMS_IO;
        memcpy(moved, to, to_length);
        memcpy(moved + to_length, path + from_length, rest);
        bool keep = nk_memstick_claims_path_valid(moved);
        if (!keep && !claims_under_savedata(moved)) result = NK_MEMSTICK_CLAIMS_INVALID;
        for (size_t j = 0; keep && j < claims->path_count; ++j)
            keep = j == i || !ascii_equal_ignoring_case(claims->paths[j], moved);
        if (!keep || strcmp(path, moved) != 0) *changed = true;
        free(path);
        if (keep) {
            claims->paths[i++] = moved;
        } else {
            free(moved);
            --claims->path_count;
            memmove(&claims->paths[i], &claims->paths[i + 1u],
                    (claims->path_count - i) * sizeof(*claims->paths));
        }
    }
    return result;
}

typedef NkMemstickClaimsResult (*ClaimsAdd)(NkMemstickClaims *claims, const char *text, bool *added);

/* One list member: exactly one array of at most max unique valid strings, or none when optional. */
static NkMemstickClaimsResult claims_parse_list(const NkJsonNode *root, const char *key,
                                                bool optional, size_t max, ClaimsAdd add,
                                                NkMemstickClaims *out, char *err,
                                                size_t err_size) {
    size_t count = 0u;
    const NkJsonNode *list = object_member(root, key, &count);
    if (optional && count == 0u) return NK_MEMSTICK_CLAIMS_OK;
    if (count != 1u || list->type != NK_JSON_ARRAY) {
        layout_error(err, err_size, "it needs exactly one %s array", key);
        return NK_MEMSTICK_CLAIMS_DAMAGED;
    }
    size_t items = nk_json_array_count(list);
    if (items > max) {
        layout_error(err, err_size, "it lists more than %u %s", (unsigned)max, key);
        return NK_MEMSTICK_CLAIMS_DAMAGED;
    }
    for (size_t i = 0; i < items; ++i) {
        const char *text = nk_json_get_string(nk_json_array_get(list, i));
        bool added = false;
        NkMemstickClaimsResult result = text ? add(out, text, &added) : NK_MEMSTICK_CLAIMS_INVALID;
        if (result == NK_MEMSTICK_CLAIMS_IO) {
            layout_error(err, err_size, "out of memory");
            return result;
        }
        if (result != NK_MEMSTICK_CLAIMS_OK || !added) {
            layout_error(err, err_size, "%s entry %u is not a name the record holds, or is "
                         "listed twice (ASCII case aside)", key, (unsigned)i);
            return NK_MEMSTICK_CLAIMS_DAMAGED;
        }
    }
    return NK_MEMSTICK_CLAIMS_OK;
}

NkMemstickClaimsResult nk_memstick_claims_parse(const char *text, size_t length,
                                                NkMemstickClaims *out, char *err,
                                                size_t err_size) {
    if (!out) {
        layout_error(err, err_size, "no record to parse into");
        return NK_MEMSTICK_CLAIMS_INVALID;
    }
    memset(out, 0, sizeof(*out));
    if (!text || length == 0u) {
        layout_error(err, err_size, "it is empty");
        return NK_MEMSTICK_CLAIMS_DAMAGED;
    }
    if (length > NK_MEMSTICK_CLAIMS_MAX_BYTES) {
        layout_error(err, err_size, "it is larger than %u bytes",
                     (unsigned)NK_MEMSTICK_CLAIMS_MAX_BYTES);
        return NK_MEMSTICK_CLAIMS_DAMAGED;
    }
    /* A string with \u0000 would end early in C and read as a different, shorter name. No name
       the record holds has a backslash, so any \u0000 in the text is damage. */
    for (size_t i = 0; i + 6u <= length; ++i) {
        if (memcmp(text + i, "\\u0000", 6u) == 0) {
            layout_error(err, err_size, "it holds a NUL escape");
            return NK_MEMSTICK_CLAIMS_DAMAGED;
        }
    }
    char json_error[160] = "";
    NkJsonNode *root = nk_json_parse(text, length, json_error, sizeof(json_error));
    if (!root) {
        layout_error(err, err_size, "it is not JSON (%s)", json_error[0] ? json_error : "?");
        return NK_MEMSTICK_CLAIMS_DAMAGED;
    }
    NkMemstickClaimsResult result = NK_MEMSTICK_CLAIMS_DAMAGED;
    size_t count = 0u;
    const NkJsonNode *version = root->type == NK_JSON_OBJECT
        ? object_member(root, "schema_version", &count) : NULL;
    int64_t schema_version = 0;
    bool id_ok = false;
    if (root->type != NK_JSON_OBJECT) {
        layout_error(err, err_size, "it is not a JSON object");
    } else if (count != 1u || !nk_json_get_int64(version, &schema_version)) {
        layout_error(err, err_size, "it has no single integer schema_version");
    } else if (schema_version > NK_MEMSTICK_CLAIMS_SCHEMA_VERSION) {
        layout_error(err, err_size, "it is schema_version %lld, and this Nakagawa reads %d; "
                     "a later Nakagawa wrote it", (long long)schema_version,
                     NK_MEMSTICK_CLAIMS_SCHEMA_VERSION);
        result = NK_MEMSTICK_CLAIMS_NEWER;
    } else if (schema_version < NK_MEMSTICK_CLAIMS_SCHEMA_VERSION) {
        layout_error(err, err_size, "schema_version %lld is not a version",
                     (long long)schema_version);
    } else {
        const char *disc_id = string_member(root, "disc_id", true, &id_ok);
        if (!id_ok || !nk_memstick_claims_init(out, disc_id)) {
            layout_error(err, err_size, "it needs exactly one string disc_id that is a disc ID");
        } else {
            result = claims_parse_list(root, "game_names", false, NK_MEMSTICK_CLAIMS_MAX_GAME_NAMES,
                                       nk_memstick_claims_add_game_name, out, err, err_size);
            if (result == NK_MEMSTICK_CLAIMS_OK)
                result = claims_parse_list(root, "paths", false, NK_MEMSTICK_CLAIMS_MAX_PATHS,
                                           nk_memstick_claims_add_path, out, err, err_size);
            if (result == NK_MEMSTICK_CLAIMS_OK)
                result = claims_parse_list(root, "save_folders", true,
                                           NK_MEMSTICK_CLAIMS_MAX_SAVE_FOLDERS,
                                           nk_memstick_claims_add_save_folder, out, err, err_size);
        }
    }
    nk_json_free(root);
    if (result != NK_MEMSTICK_CLAIMS_OK) nk_memstick_claims_free(out);
    return result;
}

static bool claims_list_valid(char *const *items, size_t count, size_t max,
                              bool (*valid)(const char *text)) {
    if (count > max || (count && !items)) return false;
    for (size_t i = 0; i < count; ++i) {
        if (!valid(items[i])) return false;
        for (size_t j = 0; j < i; ++j) {
            if (ascii_equal_ignoring_case(items[j], items[i])) return false;
        }
    }
    return true;
}

static bool claims_valid(const NkMemstickClaims *claims) {
    return claims && memchr(claims->disc_id, '\0', sizeof(claims->disc_id)) &&
           nk_memstick_claims_disc_id_valid(claims->disc_id) &&
           claims_list_valid(claims->game_names, claims->game_name_count,
                             NK_MEMSTICK_CLAIMS_MAX_GAME_NAMES, nk_memstick_claims_game_name_valid) &&
           claims_list_valid(claims->paths, claims->path_count, NK_MEMSTICK_CLAIMS_MAX_PATHS,
                             nk_memstick_claims_path_valid) &&
           claims_list_valid(claims->save_folders, claims->save_folder_count,
                             NK_MEMSTICK_CLAIMS_MAX_SAVE_FOLDERS, nk_memstick_claims_game_name_valid);
}

static void claims_text_list(LayoutText *text, const char *key, char *const *items, size_t count) {
    text_literal(text, ",\n  ");
    text_string(text, key);
    text_literal(text, ": [");
    for (size_t i = 0; i < count; ++i) {
        text_literal(text, i ? ",\n    " : "\n    ");
        text_string(text, items[i]);
    }
    text_literal(text, count ? "\n  ]" : "]");
}

NkMemstickClaimsResult nk_memstick_claims_format(const NkMemstickClaims *claims, char **out_text,
                                                 size_t *out_length) {
    if (out_text) *out_text = NULL;
    if (out_length) *out_length = 0u;
    if (!out_text || !claims_valid(claims)) return NK_MEMSTICK_CLAIMS_INVALID;
    LayoutText text = {0};
    char version[48];
    snprintf(version, sizeof(version), "{\n  \"schema_version\": %d,\n  ",
             NK_MEMSTICK_CLAIMS_SCHEMA_VERSION);
    text_literal(&text, version);
    text_member(&text, "disc_id", claims->disc_id);
    claims_text_list(&text, "game_names", claims->game_names, claims->game_name_count);
    claims_text_list(&text, "paths", claims->paths, claims->path_count);
    if (claims->save_folder_count > 0u)
        claims_text_list(&text, "save_folders", claims->save_folders, claims->save_folder_count);
    text_literal(&text, "\n}\n");
    /* The bounds keep a valid record far below NK_MEMSTICK_CLAIMS_MAX_BYTES; checked anyway, so
       nothing this writes is a record parse refuses. */
    if (text.failed || !text.bytes || text.length > NK_MEMSTICK_CLAIMS_MAX_BYTES) {
        bool failed = text.failed || !text.bytes;
        free(text.bytes);
        return failed ? NK_MEMSTICK_CLAIMS_IO : NK_MEMSTICK_CLAIMS_INVALID;
    }
    *out_text = text.bytes;
    if (out_length) *out_length = text.length;
    return NK_MEMSTICK_CLAIMS_OK;
}

NkMemstickClaimsResult nk_memstick_claims_read_file(const char *path, NkMemstickClaims *out,
                                                    char *err, size_t err_size) {
    char stem[NK_MEMSTICK_CLAIMS_NAME_MAX_BYTES + 1u];
    if (out) memset(out, 0, sizeof(*out));
    if (!out || !nk_memstick_claims_disc_id_of(path, stem)) {
        layout_error(err, err_size, "SAVES_CLAIMS_NAME_REFUSED: the record's file name is not "
                     "<disc ID>.json");
        return NK_MEMSTICK_CLAIMS_INVALID;
    }
    if (nk_platform_dir_exists(path)) {
        layout_error(err, err_size, "SAVES_CLAIMS_DAMAGED: %s: a folder, not a record", stem);
        return NK_MEMSTICK_CLAIMS_DAMAGED;
    }
    if (nk_platform_path_missing(path)) {
        layout_error(err, err_size, "SAVES_CLAIMS_ABSENT: %s", stem);
        return NK_MEMSTICK_CLAIMS_ABSENT;
    }
    FILE *file = nk_platform_open_regular_file(path);
    unsigned char *bytes = NULL;
    size_t length = 0u;
    NkReadFileStatus got = file ? nk_read_stream_bounded(file, NK_MEMSTICK_CLAIMS_MAX_BYTES,
                                                         &bytes, &length)
                                : NK_READ_FILE_READ_FAILED;
    bool closed = !file || fclose(file) == 0;
    if (got == NK_READ_FILE_TOO_LARGE && closed) {
        free(bytes);
        layout_error(err, err_size, "SAVES_CLAIMS_DAMAGED: %s: larger than %u bytes", stem,
                     (unsigned)NK_MEMSTICK_CLAIMS_MAX_BYTES);
        return NK_MEMSTICK_CLAIMS_DAMAGED;
    }
    if (!file || got != NK_READ_FILE_OK || !closed) {
        free(bytes);
        layout_error(err, err_size, "SAVES_CLAIMS_IO: %s cannot be read; it is left as it is",
                     stem);
        return NK_MEMSTICK_CLAIMS_IO;
    }
    char detail[256] = "";
    NkMemstickClaimsResult result = nk_memstick_claims_parse((const char *)bytes, length, out,
                                                             detail, sizeof(detail));
    free(bytes);
    if (result == NK_MEMSTICK_CLAIMS_OK && strcmp(out->disc_id, stem) != 0) {
        nk_memstick_claims_free(out);
        snprintf(detail, sizeof(detail), "it names another disc ID than its file");
        result = NK_MEMSTICK_CLAIMS_DAMAGED;
    }
    if (result != NK_MEMSTICK_CLAIMS_OK) {
        layout_error(err, err_size, "%s: %s: %s", nk_memstick_claims_result_code(result), stem,
                     detail);
    } else if (err && err_size) {
        err[0] = '\0';
    }
    return result;
}

static int claims_errno(void) {
    return errno ? errno : EIO;
}

/* The folder part of `path` (before its last separator) into out: false when there is none or
   it does not fit. */
static bool claims_folder_of(const char *path, char out[NK_MAX_PATH]) {
    size_t cut = 0u;
    for (size_t i = 0; path[i]; ++i) {
        if (path[i] == '/' || path[i] == '\\') cut = i;
    }
    if (cut == 0u || cut >= NK_MAX_PATH) return false;
    memcpy(out, path, cut);
    out[cut] = '\0';
    return true;
}

/* The folder that holds `path`, made when it is missing and its own parent is a folder. Nothing
   further up is made: a record never creates a saves folder. */
static bool claims_parent_ready(const char *path, int *os_error) {
    char parent[NK_MAX_PATH], grand[NK_MAX_PATH];
    if (!claims_folder_of(path, parent) || nk_platform_dir_exists(parent)) return true;
    if (!nk_platform_path_missing(parent)) {
        *os_error = ENOTDIR;
        return false;
    }
    if (claims_folder_of(parent, grand) && !nk_platform_dir_exists(grand)) {
        *os_error = ENOENT;
        return false;
    }
    errno = 0;
    if (!nk_platform_mkdir_p_private(parent)) {
        *os_error = claims_errno();
        return false;
    }
    return true;
}

NkMemstickClaimsResult nk_memstick_claims_write_file(const char *path,
                                                     const NkMemstickClaims *claims,
                                                     int *os_error) {
    int ignored = 0;
    if (!os_error) os_error = &ignored;
    *os_error = 0;
    char stem[NK_MEMSTICK_CLAIMS_NAME_MAX_BYTES + 1u], temp[NK_MAX_PATH];
    if (!claims_valid(claims) || !nk_memstick_claims_disc_id_of(path, stem) ||
        strcmp(stem, claims->disc_id) != 0) return NK_MEMSTICK_CLAIMS_INVALID;
    int temp_length = snprintf(temp, sizeof(temp), "%s%s", path, CLAIMS_TEMP_SUFFIX);
    if (temp_length <= 0 || (size_t)temp_length >= sizeof(temp)) {
        *os_error = ENAMETOOLONG;
        return NK_MEMSTICK_CLAIMS_IO;
    }
    /* The record on the disk decides whether it may be replaced. */
    NkMemstickClaims current;
    NkMemstickClaimsResult found = nk_memstick_claims_read_file(path, &current, NULL, 0u);
    nk_memstick_claims_free(&current);
    if (found == NK_MEMSTICK_CLAIMS_IO) *os_error = claims_errno();
    if (found != NK_MEMSTICK_CLAIMS_OK && found != NK_MEMSTICK_CLAIMS_ABSENT) return found;
    char *text = NULL;
    size_t length = 0u;
    NkMemstickClaimsResult formatted = nk_memstick_claims_format(claims, &text, &length);
    if (formatted != NK_MEMSTICK_CLAIMS_OK) {
        if (formatted == NK_MEMSTICK_CLAIMS_IO) *os_error = ENOMEM;
        return formatted;
    }
    if (!claims_parent_ready(path, os_error)) {
        free(text);
        return NK_MEMSTICK_CLAIMS_IO;
    }
    errno = 0;
    FILE *file = nk_fopen_utf8(temp, "wb");
    bool written = file != NULL;
    if (!file) *os_error = claims_errno();
    if (file) {
        errno = 0;
        written = fwrite(text, 1u, length, file) == length;
        written = nk_platform_sync_file(file) && written;
        if (!written) *os_error = claims_errno();
        errno = 0;
        if (fclose(file) != 0 && written) {
            written = false;
            *os_error = claims_errno();
        }
    }
    free(text);
    if (!written) {
        if (file) (void)nk_remove_utf8(temp);
        return NK_MEMSTICK_CLAIMS_IO;
    }
    errno = 0;
    if (nk_rename_utf8(temp, path) != 0) {
        *os_error = claims_errno();
        (void)nk_remove_utf8(temp);
        return NK_MEMSTICK_CLAIMS_IO;
    }
    /* The record is in place. A power loss before the folder reaches the disk can bring back the
       previous record, which loses names, never a save, so a failed folder sync is not a write
       failure. */
    char parent[NK_MAX_PATH];
    if (claims_folder_of(path, parent)) (void)nk_platform_sync_dir(parent);
    return NK_MEMSTICK_CLAIMS_OK;
}

/* ---- First migration: one colliding PSP/SAVEDATA unit ---- */

static bool unit_plain_directory(const char *path) {
    char resolved[NK_MAX_PATH];
    return nk_platform_dir_exists(path) &&
           nk_platform_real_path(path, resolved, sizeof(resolved)) &&
           (nk_platform_paths_fold_case() ? ascii_equal_ignoring_case(resolved, path)
                                          : strcmp(resolved, path) == 0);
}

typedef struct {
    const char *name;
    char *spelling;
    bool want_dir;
    bool found;
    bool ambiguous;
    bool skipped;
} UnitLookup;

static bool unit_lookup_entry(const char *name, bool is_dir, void *opaque) {
    UnitLookup *lookup = opaque;
    if (!ascii_equal_ignoring_case(name, lookup->name)) return true;
    if (lookup->found || is_dir != lookup->want_dir ||
        !nk_shared_text_copy(lookup->spelling, NK_MAX_PATH, name,
                                                       NK_SHARED_TEXT_COPY_REQUIRE_FIT)) {
        lookup->ambiguous = true;
        return false;
    }
    lookup->found = true;
    return true;
}

/* A skipped entry (a link, or anything else the listing will not open) is never
 * the wanted directory or file, so one with the same folded name is ambiguous. */
static bool unit_lookup_skipped(const char *name, void *opaque) {
    UnitLookup *lookup = opaque;
    lookup->skipped = true;
    if (!ascii_equal_ignoring_case(name, lookup->name)) return true;
    lookup->ambiguous = true;
    return false;
}

/* Resolve a directory or an ordinary file by PSP spelling. A skipped entry with
 * the same folded name is ambiguous even if an ordinary entry also matches, and
 * so is an entry of the other kind. When there is no match, keep the strict
 * refusal to create a path amid skipped entries. Only a directory is created. */
static bool unit_child_path(const char *parent, const char *name, bool directory, bool create,
                             char out[NK_MAX_PATH]) {
    char spelling[NK_MAX_PATH];
    UnitLookup lookup = {.name = name, .spelling = spelling, .want_dir = directory};
    if ((create && !directory) ||
        !nk_platform_list_dir_report_skipped(parent, unit_lookup_entry, unit_lookup_skipped, &lookup) ||
        lookup.ambiguous || (!lookup.found && lookup.skipped) ||
        !layout_join(parent, lookup.found ? spelling : name, out)) return false;
    if (lookup.found) {
        if (directory && !unit_plain_directory(out)) return false;
        return !create || nk_platform_sync_dir(parent);
    }
    if (!nk_platform_path_missing(out)) return false;
    return !create || (nk_platform_mkdir_p_private(out) && nk_platform_sync_dir(parent));
}

static bool unit_directory(const char *parent, const char *name, bool create,
                           char out[NK_MAX_PATH]) {
    return unit_child_path(parent, name, true, create, out);
}

/* Join a portable, component-wise relative directory through the same
   case-folded, no-links resolver used by a PSP/SAVEDATA unit. */
static bool unit_parent_path(const char *root, const char *relative, bool create,
                              char out[NK_MAX_PATH]) {
    if (!unit_plain_directory(root) ||
        !nk_shared_text_copy(out, NK_MAX_PATH, root, NK_SHARED_TEXT_COPY_REQUIRE_FIT)) return false;
    while (*relative) {
        char component[NK_MAX_PATH], next[NK_MAX_PATH];
        size_t length = strcspn(relative, "/");
        if (!length || length >= sizeof(component)) return false;
        memcpy(component, relative, length);
        component[length] = '\0';
        if (!component_valid(component) || !unit_directory(out, component, create, next) ||
            !unit_plain_directory(next)) return false;
        memcpy(out, next, strlen(next) + 1u);
        relative += length;
        if (*relative) ++relative;
    }
    return true;
}

static bool unit_savedata_directory(const char *slot, bool create, char out[NK_MAX_PATH]) {
    char psp[NK_MAX_PATH];
    return unit_directory(slot, "PSP", create, psp) &&
           unit_directory(psp, "SAVEDATA", create, out);
}

/* These folders use the exact names of the layout API. Other entries directly in
 * saves, including a refused legacy slot, do not prevent creating them. */
static bool unit_ensure_layout_directory(const char *saves, const char *path) {
    if (unit_plain_directory(path)) return nk_platform_sync_dir(saves);
    return nk_platform_path_missing(path) && nk_platform_mkdir_p_private(path) &&
           nk_platform_sync_dir(saves);
}

typedef struct {
    char *name;
    bool is_dir;
    bool odd;   /* owner_read_entries: an entry the ownership reader leaves out */
} UnitEntry;

typedef struct {
    UnitEntry *items;
    size_t count;
    size_t capacity;
    bool failed;
    const NkMemstickChangedLook *look; /* asked at each entry while the folder is listed, or NULL */
} UnitEntries;

static bool unit_add_entry(UnitEntries *entries, const char *name, bool is_dir, bool odd) {
    if (entries->count == entries->capacity) {
        size_t capacity = entries->capacity ? entries->capacity * 2u : 16u;
        UnitEntry *items = capacity <= SIZE_MAX / sizeof(*items) && capacity > entries->capacity
            ? realloc(entries->items, capacity * sizeof(*items)) : NULL;
        if (!items) {
            entries->failed = true;
            return false;
        }
        entries->items = items;
        entries->capacity = capacity;
    }
    size_t bytes = strlen(name) + 1u;
    char *copy = malloc(bytes);
    if (!copy) {
        entries->failed = true;
        return false;
    }
    memcpy(copy, name, bytes);
    entries->items[entries->count++] = (UnitEntry){copy, is_dir, odd};
    return true;
}

static bool look_stopped(const NkMemstickChangedLook *look) {
    return look && look->stop && look->stop(look->context);
}

static bool unit_collect_entry(const char *name, bool is_dir, void *opaque) {
    UnitEntries *entries = opaque;
    if (!component_valid(name) || look_stopped(entries->look)) {
        entries->failed = true;
        return false;
    }
    return unit_add_entry(entries, name, is_dir, false);
}

static int unit_compare_entries(const void *left, const void *right) {
    const UnitEntry *a = left, *b = right;
    return ascii_compare_ignoring_case(a->name, b->name);
}

static bool unit_read_entries(const char *path, UnitEntries *entries) {
    size_t skipped = 0u;
    if (!unit_plain_directory(path) ||
        !nk_platform_list_dir_counted(path, unit_collect_entry, entries, &skipped) ||
        entries->failed || skipped != 0u) return false;
    if (entries->count > 1u)
        qsort(entries->items, entries->count, sizeof(*entries->items), unit_compare_entries);
    for (size_t i = 1; i < entries->count; ++i) {
        if (unit_compare_entries(&entries->items[i - 1u], &entries->items[i]) == 0) return false;
    }
    return true;
}

static void unit_free_entries(UnitEntries *entries) {
    for (size_t i = 0; i < entries->count; ++i) free(entries->items[i].name);
    free(entries->items);
}

/* A reading walk's latest write time so far and, for a check that can be stopped, whom it asks
   before every entry and every block it reads. A stopped walk fails like an unreadable one. */
typedef struct {
    NkFileWriteTime value;
    bool present;
    const NkMemstickChangedLook *look;
    uint64_t *read; /* counts the bytes read, or NULL */
} UnitWriteTime;

static bool unit_stopped(const UnitWriteTime *latest) {
    const NkMemstickChangedLook *look = latest ? latest->look : NULL;
    return look && look->stop && look->stop(look->context);
}

static int unit_compare_times(NkFileWriteTime a, NkFileWriteTime b) {
    if (a.seconds != b.seconds) return a.seconds < b.seconds ? -1 : 1;
    if (a.nanoseconds != b.nanoseconds) return a.nanoseconds < b.nanoseconds ? -1 : 1;
    return 0;
}

#if defined(NK_SAVES_TEST_SEAMS)
static uint64_t s_test_payload_bytes;
uint64_t nk_memstick_test_take_payload_bytes(void) {
    const uint64_t bytes = s_test_payload_bytes;
    s_test_payload_bytes = 0u;
    return bytes;
}
#endif

/* Hash the bytes actually read, also writing them when we're building an unpublished copy. The
   copy keeps the source's write time: a game shows it as the save's date and opens its list on
   the newest one (#5559). Where the file system takes no such time, only the date is lost. */
static bool unit_file_digest(const char *path, const char *copy, uint8_t digest[32],
                             UnitWriteTime *latest) {
    FILE *source = nk_platform_open_regular_file(path);
    if (!source) return false;
    FILE *target = copy ? nk_fopen_utf8(copy, "wb") : NULL;
    bool ok = !copy || target;
    NkFileWriteTime modified = {0};
    const bool timed = ok && (latest || target) && nk_platform_file_write_time(source, &modified);
    if (latest) ok = ok && timed;
    NkSha256 hash;
    nk_sha256_init(&hash);
    unsigned char buffer[8192];
    while (ok) {
        if (unit_stopped(latest)) {
            ok = false;
            break;
        }
        size_t count = fread(buffer, 1u, sizeof(buffer), source);
#if defined(NK_SAVES_TEST_SEAMS)
        s_test_payload_bytes += count;
#endif
        nk_sha256_update(&hash, buffer, count);
        if (latest && latest->read) *latest->read += count;
        if (target && fwrite(buffer, 1u, count, target) != count) ok = false;
        if (count < sizeof(buffer)) break;
    }
    ok = !ferror(source) && ok;
    if (ok && latest) {
        NkFileWriteTime after;
        ok = nk_platform_file_write_time(source, &after) && !unit_compare_times(after, modified);
        if (ok && (!latest->present || unit_compare_times(modified, latest->value) > 0)) {
            latest->value = modified;
            latest->present = true;
        }
    }
    ok = fclose(source) == 0 && ok;
    if (target) {
        if (ok && timed) (void)nk_platform_set_file_write_time(target, modified);
        ok = nk_platform_sync_file(target) && ok;
        ok = fclose(target) == 0 && ok;
    }
    nk_sha256_finish(&hash, digest);
    return ok;
}

/* Each sorted directory hashes typed, NUL-terminated folded names and fixed-size
 * child digests. Empty directories and per-entry types are part of the fingerprint. */
static bool unit_tree_fingerprint(const char *path, const char *copy, uint8_t digest[32],
                                  UnitWriteTime *latest) {
    UnitEntries entries = {.look = latest ? latest->look : NULL};
    bool ok = unit_read_entries(path, &entries);
    NkSha256 hash;
    nk_sha256_init(&hash);
    for (size_t i = 0; ok && i < entries.count; ++i) {
        const UnitEntry *entry = &entries.items[i];
        char source[NK_MAX_PATH], target[NK_MAX_PATH];
        if (unit_stopped(latest) || !layout_join(path, entry->name, source) ||
            (copy && !layout_join(copy, entry->name, target))) {
            ok = false;
            break;
        }
        uint8_t child_digest[32];
        if (entry->is_dir) {
            ok = (!copy || nk_platform_mkdir_p_private(target)) &&
                 unit_tree_fingerprint(source, copy ? target : NULL, child_digest, latest);
        } else {
            ok = unit_file_digest(source, copy ? target : NULL, child_digest, latest);
        }
        if (!ok) break;
        const uint8_t type = entry->is_dir ? 'd' : 'f';
        nk_sha256_update(&hash, &type, 1u);
        const unsigned char *name = (const unsigned char *)entry->name;
        for (;;) {
            const uint8_t folded = ascii_fold(*name++);
            nk_sha256_update(&hash, &folded, 1u);
            if (folded == 0u) break;
        }
        nk_sha256_update(&hash, child_digest, sizeof(child_digest));
    }
    unit_free_entries(&entries);
    nk_sha256_finish(&hash, digest);
    return ok && (!copy || nk_platform_sync_dir(copy));
}

static bool unit_tree_digest(const char *path, const char *copy, uint8_t digest[32]) {
    return unit_tree_fingerprint(path, copy, digest, NULL);
}

/* A Bring In that is watched (NkMemstickBringWatch): asked before every entry and block it reads,
   through `look`, and told how much of the copy is done. Once stopped it stays stopped. */
typedef struct {
    const NkMemstickBringWatch *watch;
    NkMemstickChangedLook look;
    uint64_t done, total; /* of the bytes the copy reads; total 0 until it begins */
    bool stopped;
} UnitWork;

static bool unit_work_stop(void *context) {
    UnitWork *work = context;
    if (!work->stopped && work->watch && work->watch->step &&
        !work->watch->step(work->watch->context, work->done, work->total)) work->stopped = true;
    return work->stopped;
}

static UnitWriteTime unit_watched(UnitWork *work) {
    UnitWriteTime latest = {{0, 0u}, false, work ? &work->look : NULL, work ? &work->done : NULL};
    return latest;
}

static bool unit_matches_watched(const char *path, const uint8_t expected[32], UnitWork *work) {
    uint8_t actual[32];
    UnitWriteTime latest = unit_watched(work);
    return unit_tree_fingerprint(path, NULL, actual, work ? &latest : NULL) &&
           memcmp(expected, actual, sizeof(actual)) == 0;
}

static bool unit_matches(const char *path, const uint8_t expected[32]) {
    return unit_matches_watched(path, expected, NULL);
}

static bool unit_matches_kind_watched(const char *path, const uint8_t expected[32],
                                      NkMemstickUnitKind kind, UnitWork *work) {
    if (kind == NK_MEMSTICK_UNIT_TREE) return unit_matches_watched(path, expected, work);
    uint8_t actual[32];
    UnitWriteTime latest = unit_watched(work);
    return unit_file_digest(path, NULL, actual, work ? &latest : NULL) &&
           !memcmp(expected, actual, sizeof(actual));
}

static bool unit_matches_kind(const char *path, const uint8_t expected[32],
                               NkMemstickUnitKind kind) {
    return unit_matches_kind_watched(path, expected, kind, NULL);
}

static bool move_scratch_directory(const char *migration, char scratch[NK_MAX_PATH]) {
    uint8_t nonce[8];
    if (!nk_platform_random_bytes(nonce, sizeof(nonce))) return false;
    char scratch_name[6u + 2u * sizeof(nonce)];
    snprintf(scratch_name, sizeof(scratch_name), "unit-%02x%02x%02x%02x%02x%02x%02x%02x",
             (unsigned)nonce[0], (unsigned)nonce[1], (unsigned)nonce[2], (unsigned)nonce[3],
             (unsigned)nonce[4], (unsigned)nonce[5], (unsigned)nonce[6], (unsigned)nonce[7]);
    return layout_join(migration, scratch_name, scratch) && nk_platform_path_missing(scratch) &&
           nk_platform_mkdir_p_private(scratch);
}

/* Publish the complete, independently read-back unit with an atomic no-clobber rename.
 * A crash can leave an unused temporary folder in the migration area or a whole output. With
 * `work` it can be stopped until that rename, and a source that went away or changed during the
 * copy is told from a copy that could not be written. */
static NkMemstickCollisionResult unit_publish(const char *source, const uint8_t expected[32],
                                               const char *parent, const char *name,
                                               const char *migration, NkMemstickUnitKind kind,
                                               UnitWork *work) {
    char target[NK_MAX_PATH];
    const bool tree = kind == NK_MEMSTICK_UNIT_TREE;
    if (!unit_child_path(parent, name, tree, false, target))
        return NK_MEMSTICK_COLLISION_DESTINATION_CONFLICT;
    if (!nk_platform_path_missing(target)) {
        if (!unit_matches_kind(target, expected, kind))
            return NK_MEMSTICK_COLLISION_DESTINATION_CONFLICT;
        return nk_platform_sync_dir(parent) ? NK_MEMSTICK_COLLISION_COPIED
                                            : NK_MEMSTICK_COLLISION_IO;
    }
    char scratch[NK_MAX_PATH];
    if (!move_scratch_directory(migration, scratch)) return NK_MEMSTICK_COLLISION_IO;
    char scratch_file[NK_MAX_PATH];
    const char *copy = scratch;
    if (!tree) {
        if (!layout_join(scratch, "contents", scratch_file)) {
            (void)nk_platform_remove_empty_dir(scratch);
            return NK_MEMSTICK_COLLISION_IO;
        }
        copy = scratch_file;
    }
    uint8_t copied[32];
    NkMemstickCollisionResult result;
    UnitWriteTime latest = unit_watched(work);
    bool wrote = tree ? unit_tree_fingerprint(source, copy, copied, work ? &latest : NULL)
                      : unit_file_digest(source, copy, copied, work ? &latest : NULL);
    if (!wrote) {
        result = !work || work->stopped ? NK_MEMSTICK_COLLISION_IO
               : nk_platform_path_missing(source) ? NK_MEMSTICK_COLLISION_SOURCE_UNREADABLE
               : unit_matches_kind_watched(source, expected, kind, work)
                   ? NK_MEMSTICK_COLLISION_IO : NK_MEMSTICK_COLLISION_SOURCE_CHANGING;
    } else if (memcmp(expected, copied, sizeof(copied)) != 0 ||
               !unit_matches_kind_watched(source, expected, kind, work)) {
        result = NK_MEMSTICK_COLLISION_SOURCE_CHANGING;
    } else if (!unit_matches_kind_watched(copy, expected, kind, work)) {
        result = NK_MEMSTICK_COLLISION_COPY_MISMATCH;
    } else if (work && unit_work_stop(work)) {
        result = NK_MEMSTICK_COLLISION_STOPPED;
    } else {
        /* A virus scanner may still have a file of the new copy open. */
        int renamed = nk_rename_wait_utf8(copy, target);
        /* A folder needs no hard link there (nk_rename_noreplace_utf8); a loose file does. */
        if (renamed == -1 && !tree) renamed = nk_rename_noreplace_locked_utf8(copy, target);
        if (renamed == 0) {
            if (!tree) (void)nk_platform_remove_empty_dir(scratch);
            bool synced = nk_platform_sync_dir(parent) && nk_platform_sync_dir(migration);
            return synced ? NK_MEMSTICK_COLLISION_COPIED : NK_MEMSTICK_COLLISION_IO;
        }
        result = renamed == 1 || !nk_platform_path_missing(target)
            ? NK_MEMSTICK_COLLISION_DESTINATION_CONFLICT : NK_MEMSTICK_COLLISION_IO;
    }
    (void)nk_platform_remove_tree(scratch, NULL);
    return result;
}

static bool unit_source_path(const char *saves, const char *slot, const char *name,
                             char out[NK_MAX_PATH]) {
    char slot_path[NK_MAX_PATH], parent[NK_MAX_PATH];
    return layout_join(saves, slot, slot_path) && unit_plain_directory(slot_path) &&
           unit_savedata_directory(slot_path, false, parent) &&
           unit_directory(parent, name, false, out);
}

static bool unit_source(const char *saves, const char *slot, const char *name,
                        char out[NK_MAX_PATH], uint8_t digest[32]) {
    return unit_source_path(saves, slot, name, out) && unit_tree_digest(out, NULL, digest);
}

static bool unit_open_move(const char *saves_root, NkMemstickPaths *paths) {
    char saves[NK_MAX_PATH];
    if (!nk_platform_real_path(saves_root, saves, sizeof(saves)) ||
        !nk_memstick_layout_paths(saves, paths) || !nk_platform_path_missing(paths->stick))
        return false;
    NkMemstickLayout layout;
    if (nk_memstick_layout_read(saves, &layout, NULL, 0u) != NK_MEMSTICK_LAYOUT_OK) return false;
    const bool moving = layout.state == NK_MEMSTICK_STATE_MOVING;
    nk_memstick_layout_free(&layout);
    return moving;
}

/* Whether `relative` (when present) below `root` names a folder or file this system's
 * file APIs accept. A name past NK_MAX_PATH does not fit either. */
static bool unit_fits(const char *root, const char *relative, bool is_directory) {
    char path[NK_MAX_PATH];
    if (relative && relative[0]) {
        if (!layout_join(root, relative, path)) return false;
        root = path;
    }
    return !nk_platform_path_exceeds_limit(root, is_directory);
}

/* Whether the folder `relative` (when present) below `root` can be listed: its
 * listing names `<folder><separator>*`, which must itself fit as a file path. */
static bool unit_listable(const char *root, const char *relative) {
    char folder[NK_MAX_PATH];
    if (relative && relative[0]) {
        if (!layout_join(root, relative, folder)) return false;
        root = folder;
    }
    return unit_fits(root, "*", false);
}

/* Walk a whole unit and ask the platform about every folder and file in it, at its
 * path below `unit_scratch` (the scratch copy) and below `target` (where it is
 * published); either may be NULL when it could not be named. Each path is measured by
 * nk_platform_path_exceeds_limit itself, which counts what this system's file APIs
 * count (UTF-16 units on Windows), so no deepest path is guessed here. Clears *fits
 * when one does not fit; returns false only when the unit cannot be read, or when `work` (NULL
 * for none) was stopped. */
static bool unit_tree_fits(const char *path, const char *relative, const char *unit_scratch,
                           const char *target, bool *fits, UnitWork *work) {
    UnitEntries entries = {.look = work ? &work->look : NULL};
    bool ok = unit_read_entries(path, &entries);
    for (size_t i = 0; ok && i < entries.count; ++i) {
        const UnitEntry *entry = &entries.items[i];
        char child[NK_MAX_PATH], below[NK_MAX_PATH];
        ok = !(work && unit_work_stop(work)) && layout_join(path, entry->name, child) &&
             (relative[0] ? layout_join(relative, entry->name, below)
                          : nk_shared_text_copy(below, NK_MAX_PATH, entry->name,
                                                NK_SHARED_TEXT_COPY_REQUIRE_FIT));
        if (!ok) break;
        if (*fits && unit_scratch && target) {
            *fits = entry->is_dir ? unit_fits(unit_scratch, below, true) &&
                                        unit_listable(target, below)
                                  : unit_fits(unit_scratch, below, false) &&
                                        unit_fits(target, below, false);
        }
        if (entry->is_dir) ok = unit_tree_fits(child, below, unit_scratch, target, fits, work);
    }
    unit_free_entries(&entries);
    return ok;
}

/* The scratch folders are named unit-<16 hex digits>; this name has their length. */
#define UNIT_SCRATCH_NAME_SHAPE "unit-0000000000000000"

/* Every folder and file a publish of the whole save `source` to <store>/<relative>/<name>
 * would create, in its migration scratch copy and at its destination, fits this system's
 * file APIs and NK_MAX_PATH. The paths are named, not created, so a caller can check
 * both outputs of a collision before writing either. Otherwise a long saves folder (a
 * long TEMP, or a deep install on Windows without long paths) stopped part-way, after the
 * loser was already kept, with a misleading DESTINATION_CONFLICT or IO, or published a
 * copy whose deepest file no later verification could open. A folder made in place is
 * held to the creation limit; a published folder arrives by rename and must stay
 * listable. A single file (NK_MEMSTICK_UNIT_FILE, a loose file of a full legacy move) is
 * copied to <scratch>/contents and published as a file, so it has no tree to walk. */
static NkMemstickCollisionResult unit_check_publish_lengths(const NkMemstickPaths *paths,
                                                            const char *source,
                                                            const char *slot,
                                                            const char *relative,
                                                            const char *name, bool keep,
                                                            NkMemstickUnitKind kind) {
    char scratch[NK_MAX_PATH], parent[NK_MAX_PATH], next[NK_MAX_PATH], target[NK_MAX_PATH];
    const char *store = keep ? paths->kept_copies : paths->staging;
    bool named = layout_join(paths->migration, UNIT_SCRATCH_NAME_SHAPE, scratch) &&
                 nk_shared_text_copy(parent, NK_MAX_PATH, store, NK_SHARED_TEXT_COPY_REQUIRE_FIT);
    if (named && keep) {
        named = layout_join(parent, slot, next) &&
                nk_shared_text_copy(parent, NK_MAX_PATH, next, NK_SHARED_TEXT_COPY_REQUIRE_FIT);
    }
    while (named && *relative) {
        char component[NK_MAX_PATH];
        size_t length = strcspn(relative, "/");
        if (!length || length >= sizeof(component)) return NK_MEMSTICK_COLLISION_INVALID;
        memcpy(component, relative, length);
        component[length] = '\0';
        named = layout_join(parent, component, next);
        if (named) memcpy(parent, next, strlen(next) + 1u);
        relative += length;
        if (*relative) ++relative;
    }
    named = named && layout_join(parent, name, target);
    if (kind == NK_MEMSTICK_UNIT_FILE) {
        if (!named || !unit_fits(scratch, NULL, true) || !unit_fits(scratch, "contents", false) ||
            !unit_fits(parent, NULL, true) || !unit_fits(target, NULL, false))
            return NK_MEMSTICK_COLLISION_PATH_TOO_LONG;
        return NK_MEMSTICK_COLLISION_COPIED;
    }
    /* An unreadable source is reported before any length; the walk is the same either way. */
    bool tree_fits = true;
    if (!unit_tree_fits(source, "", named ? scratch : NULL, named ? target : NULL, &tree_fits,
                        NULL))
        return NK_MEMSTICK_COLLISION_SOURCE_UNREADABLE;
    /* The scratch folder and each folder above the destination are made in place; the
       deepest of those is the longest. */
    if (!named || !unit_fits(scratch, NULL, true) || !unit_fits(parent, NULL, true) ||
        !unit_listable(target, NULL) || !tree_fits)
        return NK_MEMSTICK_COLLISION_PATH_TOO_LONG;
    return NK_MEMSTICK_COLLISION_COPIED;
}

static NkMemstickCollisionResult unit_publish_to_layout(const NkMemstickPaths *paths,
                                                         const char *source,
                                                         const uint8_t expected[32],
                                                         const char *slot,
                                                         const char *relative,
                                                         const char *name,
                                                         NkMemstickUnitKind kind,
                                                         bool keep) {
    const char *store = keep ? paths->kept_copies : paths->staging;
    char kept_slot[NK_MAX_PATH], parent[NK_MAX_PATH];
    if (!unit_ensure_layout_directory(paths->saves, paths->migration) ||
        !unit_ensure_layout_directory(paths->saves, store)) return NK_MEMSTICK_COLLISION_IO;
    if (keep) {
        if (!unit_directory(store, slot, true, kept_slot)) return NK_MEMSTICK_COLLISION_IO;
        store = kept_slot;
    }
    if (!unit_parent_path(store, relative, true, parent))
        return NK_MEMSTICK_COLLISION_DESTINATION_CONFLICT;
    return unit_publish(source, expected, parent, name, paths->migration, kind, NULL);
}

NkMemstickCollisionResult nk_memstick_copy_save_collision(const char *saves_root,
                                                          const char *winner_slot,
                                                          const char *winner_name,
                                                          const char *loser_slot,
                                                          const char *loser_name) {
    if (!slot_valid(winner_slot) || !slot_valid(loser_slot) ||
        ascii_equal_ignoring_case(winner_slot, loser_slot) ||
        !component_valid(winner_name) || !component_valid(loser_name) ||
        !ascii_equal_ignoring_case(winner_name, loser_name)) return NK_MEMSTICK_COLLISION_INVALID;

    char winner[NK_MAX_PATH], loser[NK_MAX_PATH];
    uint8_t win_digest[32], lose_digest[32];
    NkMemstickPaths paths;
    if (!unit_open_move(saves_root, &paths)) return NK_MEMSTICK_COLLISION_LAYOUT_BLOCKED;

    if (!unit_source(paths.saves, winner_slot, winner_name, winner, win_digest) ||
        !unit_source(paths.saves, loser_slot, loser_name, loser, lose_digest))
        return NK_MEMSTICK_COLLISION_SOURCE_UNREADABLE;

    const bool identical = memcmp(win_digest, lose_digest, sizeof(win_digest)) == 0;
    /* Both outputs must fit before either is written: a kept loser with no staged winner
       would leave a half-done collision behind. */
    NkMemstickCollisionResult fit = identical ? NK_MEMSTICK_COLLISION_COPIED
        : unit_check_publish_lengths(&paths, loser, loser_slot, "PSP/SAVEDATA", loser_name,
                                     true, NK_MEMSTICK_UNIT_TREE);
    if (fit == NK_MEMSTICK_COLLISION_COPIED)
        fit = unit_check_publish_lengths(&paths, winner, winner_slot, "PSP/SAVEDATA", winner_name,
                                         false, NK_MEMSTICK_UNIT_TREE);
    if (fit != NK_MEMSTICK_COLLISION_COPIED) return fit;
    if (!identical) {
        NkMemstickCollisionResult kept_result = unit_publish_to_layout(&paths, loser, lose_digest,
                                                                       loser_slot, "PSP/SAVEDATA",
                                                                       loser_name,
                                                                       NK_MEMSTICK_UNIT_TREE, true);
        if (kept_result != NK_MEMSTICK_COLLISION_COPIED) return kept_result;
    }
    NkMemstickCollisionResult result = unit_publish_to_layout(&paths, winner, win_digest,
                                                              winner_slot, "PSP/SAVEDATA",
                                                              winner_name,
                                                              NK_MEMSTICK_UNIT_TREE, false);
    if (result != NK_MEMSTICK_COLLISION_COPIED) return result;
    if (!unit_matches(winner, win_digest) || !unit_matches(loser, lose_digest))
        return NK_MEMSTICK_COLLISION_SOURCE_CHANGING;
    return identical ? NK_MEMSTICK_COLLISION_IDENTICAL : NK_MEMSTICK_COLLISION_COPIED;
}

/* ---- Whole-save planning and replay ---- */

typedef struct {
    NkMemstickPlanUnit unit;
    UnitWriteTime latest;
    bool prefix_owner;
} PlanCandidate;

typedef struct {
    PlanCandidate *items;
    size_t count;
    size_t capacity;
} PlanCandidates;

static bool plan_disc_prefix(const char *name, const char *disc_id) {
    if (!disc_id || !*disc_id) return false;
    for (; *disc_id; ++name, ++disc_id) {
        if (ascii_fold((unsigned char)*name) != ascii_fold((unsigned char)*disc_id))
            return false;
    }
    return true;
}

static int plan_input_order(const void *left, const void *right) {
    const NkMemstickPlanInput *a = left, *b = right;
    return ascii_compare_ignoring_case(a->slot, b->slot);
}

static int plan_unit_path_order(const NkMemstickPlanUnit *a, const NkMemstickPlanUnit *b) {
    int parent = ascii_compare_ignoring_case(a->parent, b->parent);
    return parent ? parent : ascii_compare_ignoring_case(a->name, b->name);
}

typedef struct {
    const NkMemstickPlanInput *inputs;
    NkMemstickPlanSource *sources;
    size_t count;
} PlanSlots;

static bool plan_find_slot(const char *name, bool is_dir, void *opaque) {
    PlanSlots *slots = opaque;
    size_t low = 0u, high = slots->count;
    while (low < high) {
        size_t i = low + (high - low) / 2u;
        int order = ascii_compare_ignoring_case(name, slots->inputs[i].slot);
        if (order < 0) high = i;
        else if (order > 0) low = i + 1u;
        else {
            NkMemstickPlanSource *source = &slots->sources[i];
            if (!is_dir || source->status != NK_MEMSTICK_PLAN_SOURCE_ABSENT) {
                memcpy(source->slot, slots->inputs[i].slot, strlen(slots->inputs[i].slot) + 1u);
                source->status = NK_MEMSTICK_PLAN_SOURCE_UNREADABLE;
            } else {
                memcpy(source->slot, name, strlen(name) + 1u);
                source->status = NK_MEMSTICK_PLAN_SOURCE_READABLE;
            }
            break;
        }
    }
    return true;
}

static bool plan_find_skipped_slot(const char *name, void *opaque) {
    return plan_find_slot(name, false, opaque);
}

static int plan_candidate_order(const void *left, const void *right) {
    const PlanCandidate *a = left, *b = right;
    int by_key = plan_unit_path_order(&a->unit, &b->unit);
    if (by_key) return by_key;
    /* A save or program folder goes before a loose file of its name, however new the file is. */
    if (a->unit.kind != b->unit.kind) return a->unit.kind == NK_MEMSTICK_UNIT_TREE ? -1 : 1;
    if (a->unit.seeded_homebrew != b->unit.seeded_homebrew)
        return a->unit.seeded_homebrew ? -1 : 1;
    if (a->prefix_owner != b->prefix_owner) return a->prefix_owner ? -1 : 1;
    if (a->latest.present != b->latest.present) return a->latest.present ? -1 : 1;
    int by_age = unit_compare_times(b->latest.value, a->latest.value);
    if (by_age) return by_age;
    return ascii_compare_ignoring_case(a->unit.slot, b->unit.slot);
}

static bool plan_append(PlanCandidates *candidates, const PlanCandidate *candidate) {
    if (candidates->count == candidates->capacity) {
        size_t capacity = candidates->capacity ? candidates->capacity * 2u : 16u;
        if (capacity <= candidates->capacity || capacity > SIZE_MAX / sizeof(*candidates->items))
            return false;
        PlanCandidate *items = realloc(candidates->items, capacity * sizeof(*items));
        if (!items) return false;
        candidates->items = items;
        candidates->capacity = capacity;
    }
    candidates->items[candidates->count++] = *candidate;
    return true;
}

typedef struct {
    const NkMemstickPlanInput *input;
    const char *slot;
    const NkMemstickHomebrewOwner *homebrew;
    size_t homebrew_count;
    PlanCandidates *candidates;
    bool full;
    bool allocation_failed;
    const NkMemstickChangedLook *look; /* a check that can be stopped, or NULL */
} PlanWalk;

static bool plan_seed_owner(const PlanWalk *walk, const char *name) {
    for (size_t i = 0; i < walk->homebrew_count; ++i) {
        if (ascii_equal_ignoring_case(walk->homebrew[i].slot, walk->slot) &&
            ascii_equal_ignoring_case(walk->homebrew[i].folder, name)) return true;
    }
    return false;
}

static bool plan_scan_units(PlanWalk *walk, const char *folder, const char *relative) {
    UnitEntries entries = {0};
    bool ok = unit_read_entries(folder, &entries);
    const bool savedata = ascii_equal_ignoring_case(relative, "PSP/SAVEDATA");
    const bool game = ascii_equal_ignoring_case(relative, "PSP/GAME");
    for (size_t i = 0; ok && i < entries.count; ++i) {
        const UnitEntry *entry = &entries.items[i];
        if (!walk->full && !entry->is_dir) continue;
        char from[NK_MAX_PATH];
        if (!layout_join(folder, entry->name, from)) {
            ok = false;
        } else if (entry->is_dir && !savedata && !game) {
            char child[NK_MAX_PATH];
            const char *name = !*relative && ascii_equal_ignoring_case(entry->name, "PSP")
                ? "PSP" : entry->name;
            int len = snprintf(child, sizeof(child), "%s%s%s", relative,
                                *relative ? "/" : "", name);
            ok = len > 0 && (size_t)len < sizeof(child) && plan_scan_units(walk, from, child);
        } else {
            const char *parent = savedata ? "PSP/SAVEDATA" : game ? "PSP/GAME" : relative;
            PlanCandidate item = {0};
            item.latest.look = walk->look;
            ok = nk_shared_text_copy(item.unit.slot, sizeof(item.unit.slot), walk->slot,
                                      NK_SHARED_TEXT_COPY_REQUIRE_FIT) &&
                 nk_shared_text_copy(item.unit.parent, sizeof(item.unit.parent), parent,
                                      NK_SHARED_TEXT_COPY_REQUIRE_FIT) &&
                 nk_shared_text_copy(item.unit.name, sizeof(item.unit.name), entry->name,
                                      NK_SHARED_TEXT_COPY_REQUIRE_FIT);
            if (!ok) break;
            item.unit.kind = entry->is_dir ? NK_MEMSTICK_UNIT_TREE : NK_MEMSTICK_UNIT_FILE;
            item.unit.seeded_homebrew = game && entry->is_dir && plan_seed_owner(walk, entry->name);
            item.prefix_owner = savedata && entry->is_dir &&
                                plan_disc_prefix(entry->name, walk->input->disc_id);
            ok = entry->is_dir ? unit_tree_fingerprint(from, NULL, item.unit.digest, &item.latest)
                               : unit_file_digest(from, NULL, item.unit.digest, &item.latest);
            item.unit.has_written = ok && item.latest.present;
            if (item.unit.has_written) item.unit.written = item.latest.value;
            if (ok && !plan_append(walk->candidates, &item)) {
                walk->allocation_failed = true;
                ok = false;
            }
        }
    }
    unit_free_entries(&entries);
    return ok;
}

static bool plan_read_source(const char *saves, const NkMemstickPlanInput *input,
                             NkMemstickPlanSource *source, bool full, PlanCandidates *candidates,
                             const NkMemstickHomebrewOwner *homebrew, size_t homebrew_count,
                             const NkMemstickChangedLook *look) {
    char slot[NK_MAX_PATH], psp[NK_MAX_PATH], parent[NK_MAX_PATH];
    if (!layout_join(saves, source->slot, slot)) {
        source->status = NK_MEMSTICK_PLAN_SOURCE_UNREADABLE;
        return true;
    }
    if (source->status == NK_MEMSTICK_PLAN_SOURCE_UNREADABLE) return true;
    if (source->status == NK_MEMSTICK_PLAN_SOURCE_ABSENT) {
        /* An exact spelling may have appeared after the enumeration. */
        if (!nk_platform_path_missing(slot)) source->status = NK_MEMSTICK_PLAN_SOURCE_UNREADABLE;
        return true;
    }
    source->status = NK_MEMSTICK_PLAN_SOURCE_UNREADABLE;
    if (!unit_plain_directory(slot)) return true;
    const size_t before = candidates->count;
    PlanWalk walk = {input, source->slot, homebrew, homebrew_count, candidates, full, false, look};
    bool readable;
    if (full) {
        readable = plan_scan_units(&walk, slot, "");
    } else {
        readable = unit_directory(slot, "PSP", false, psp) &&
                   (nk_platform_path_missing(psp) ||
                    (unit_directory(psp, "SAVEDATA", false, parent) &&
                     (nk_platform_path_missing(parent) ||
                      plan_scan_units(&walk, parent, "PSP/SAVEDATA"))));
    }
    if (readable) source->status = NK_MEMSTICK_PLAN_SOURCE_READABLE;
    else candidates->count = before;
    return !walk.allocation_failed;
}

void nk_memstick_save_plan_free(NkMemstickSavePlan *plan) {
    if (!plan) return;
    free(plan->units);
    free(plan->sources);
    memset(plan, 0, sizeof(*plan));
}

/* Whether row i is the first of its path's group. */
static bool plan_starts_group(const NkMemstickSavePlan *plan, size_t i) {
    return i == 0u || plan_unit_path_order(&plan->units[i - 1u], &plan->units[i]) != 0;
}

/* The first row that lies below row i's own path, or unit_count: a file at that path can't be on
   the stick beside it, where the row needs a folder. `staged` asks for a row on the stick. Rows
   are sorted by folded parent, so the parents "<path>" and "<path>/..." are two runs. */
static size_t plan_row_below(const NkMemstickSavePlan *plan, size_t i, bool staged) {
    const NkMemstickPlanUnit *unit = &plan->units[i];
    char path[2u * NK_MAX_PATH + 2u];
    snprintf(path, sizeof(path), "%s%s%s", unit->parent, unit->parent[0] ? "/" : "", unit->name);
    size_t length = strlen(path);
    for (int nested = 0; nested < 2; ++nested) {
        if (nested) {
            path[length++] = '/';
            path[length] = '\0';
        }
        size_t low = 0u, high = plan->unit_count;
        while (low < high) {
            size_t mid = low + (high - low) / 2u;
            if (ascii_compare_ignoring_case(plan->units[mid].parent, path) < 0) low = mid + 1u;
            else high = mid;
        }
        for (; low < plan->unit_count; ++low) {
            const NkMemstickPlanUnit *row = &plan->units[low];
            if (nested ? !plan_disc_prefix(row->parent, path)
                       : !ascii_equal_ignoring_case(row->parent, path)) break;
            if (!staged || row->decision == NK_MEMSTICK_PLAN_STAGE) return low;
        }
    }
    return plan->unit_count;
}

static bool plan_elect(PlanCandidates *candidates, NkMemstickSavePlan *out) {
    if (!candidates->count) return true;
    qsort(candidates->items, candidates->count, sizeof(*candidates->items), plan_candidate_order);
    out->units = malloc(candidates->count * sizeof(*out->units));
    if (!out->units) return false;
    out->unit_count = candidates->count;
    size_t group = 0u;
    for (size_t i = 0; i < out->unit_count; ++i) {
        NkMemstickPlanUnit *row = &out->units[i];
        *row = candidates->items[i].unit;
        if (plan_unit_path_order(&out->units[group], row) != 0) group = i;
        row->decision = group == i ? NK_MEMSTICK_PLAN_STAGE : NK_MEMSTICK_PLAN_KEEP;
        row->copy_of = i;
        for (size_t prior = group; prior < i; ++prior) {
            if (out->units[prior].kind == row->kind &&
                memcmp(out->units[prior].digest, row->digest, sizeof(row->digest)) == 0) {
                row->copy_of = out->units[prior].copy_of;
                row->decision = NK_MEMSTICK_PLAN_DEDUPLICATE;
                break;
            }
        }
    }
    /* A file in one old folder where another has a folder with files: both can't be on the stick.
       The folder stays, since it can hold many saves, and every version of the file is kept. */
    for (size_t i = 0; i < out->unit_count; ++i) {
        if (out->units[i].kind == NK_MEMSTICK_UNIT_FILE && plan_starts_group(out, i) &&
            plan_row_below(out, i, false) < out->unit_count)
            out->units[i].decision = NK_MEMSTICK_PLAN_KEEP;
    }
    return true;
}

static bool plan_legacy_impl(const char *saves_root, const NkMemstickPlanInput *inputs,
                              size_t input_count, const NkMemstickHomebrewOwner *homebrew,
                              size_t homebrew_count, bool full,
                              const NkMemstickChangedLook *look, NkMemstickSavePlan *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (input_count > NK_MEMSTICK_LAYOUT_MAX_SOURCES || (input_count && !inputs)) return false;
    if (homebrew_count && !homebrew) return false;
    for (size_t i = 0; i < homebrew_count; ++i) {
        if (!slot_valid(homebrew[i].slot) || !component_valid(homebrew[i].folder)) return false;
    }
    char saves[NK_MAX_PATH];
    NkMemstickPaths paths;
    if (!nk_platform_real_path(saves_root, saves, sizeof(saves)) ||
        !nk_memstick_layout_paths(saves, &paths) || !nk_platform_dir_exists(saves)) return false;
    for (size_t i = 0; i < input_count; ++i) {
        if (!slot_valid(inputs[i].slot) || strlen(inputs[i].slot) >= NK_MAX_PATH ||
            (inputs[i].disc_id && inputs[i].disc_id[0] &&
             (!component_valid(inputs[i].disc_id) ||
              strlen(inputs[i].disc_id) >= NK_MAX_DISC_ID_LEN))) return false;
    }
    NkMemstickPlanInput *sorted = NULL;
    if (input_count) {
        sorted = malloc(input_count * sizeof(*sorted));
        out->sources = calloc(input_count, sizeof(*out->sources));
        if (!sorted || !out->sources) {
            free(sorted);
            nk_memstick_save_plan_free(out);
            return false;
        }
        memcpy(sorted, inputs, input_count * sizeof(*sorted));
        qsort(sorted, input_count, sizeof(*sorted), plan_input_order);
    }
    out->active_stick_present = !nk_platform_path_missing(paths.stick);
    out->complete_legacy_scope = full;
    out->source_count = input_count;
    PlanCandidates candidates = {0};
    bool ok = true;
    for (size_t i = 0; ok && i < input_count; ++i) {
        ok = !i || plan_input_order(&sorted[i - 1u], &sorted[i]) != 0;
        memcpy(out->sources[i].slot, sorted[i].slot, strlen(sorted[i].slot) + 1u);
        out->sources[i].status = NK_MEMSTICK_PLAN_SOURCE_ABSENT;
    }
    if (ok && input_count) {
        PlanSlots slots = {sorted, out->sources, input_count};
        ok = nk_platform_list_dir_report_skipped(saves, plan_find_slot, plan_find_skipped_slot, &slots);
    }
    for (size_t i = 0; ok && i < input_count; ++i) {
        ok = plan_read_source(saves, &sorted[i], &out->sources[i], full, &candidates,
                              homebrew, homebrew_count, look);
    }
    if (ok) ok = plan_elect(&candidates, out);
    free(candidates.items);
    free(sorted);
    if (!ok) nk_memstick_save_plan_free(out);
    return ok;
}

bool nk_memstick_plan_savedata(const char *saves_root, const NkMemstickPlanInput *inputs,
                               size_t input_count, NkMemstickSavePlan *out) {
    return plan_legacy_impl(saves_root, inputs, input_count, NULL, 0u, false, NULL, out);
}

bool nk_memstick_plan_legacy(const char *saves_root, const NkMemstickPlanInput *inputs,
                             size_t input_count, const NkMemstickHomebrewOwner *homebrew,
                             size_t homebrew_count, NkMemstickSavePlan *out) {
    return plan_legacy_impl(saves_root, inputs, input_count, homebrew, homebrew_count, true, NULL,
                            out);
}

/* ---- "Start without these saves": folders the user left out of the first move ---- */

#define LEAVE_OUT_DIRECTORY "left-by-choice"
#define LEAVE_OUT_RECORD_MAX 4096u

static void move_digest_hex(const uint8_t bytes[32], char hex[65]);
static NkMemstickCollisionResult move_read(const char *path, size_t bound,
                                            unsigned char **bytes, size_t *length);

/* The record a left-by-choice folder keeps: its name and its fingerprint now. That is the tree
   digest the planner itself computes; "absent"; or, for an entry that cannot be read as a
   folder, "unreadable" with its size and write time when they can be read (a plain file in a
   folder's place), so a change to it still shows. */
static LayoutText leave_record_text(const char *saves, const char *slot) {
    char path[NK_MAX_PATH], mark[96];
    snprintf(mark, sizeof(mark), "unreadable");
    if (layout_join(saves, slot, path)) {
        uint8_t digest[32];
        UnitWriteTime latest = {0};
        FILE *file;
        if (nk_platform_path_missing(path)) {
            snprintf(mark, sizeof(mark), "absent");
        } else if (unit_plain_directory(path) &&
                   unit_tree_fingerprint(path, NULL, digest, &latest)) {
            move_digest_hex(digest, mark);
        } else if ((file = nk_platform_open_regular_file(path)) != NULL) {
            NkFileWriteTime written;
            int64_t size = nk_platform_get_file_size(path);
            if (size >= 0 && nk_platform_file_write_time(file, &written)) {
                snprintf(mark, sizeof(mark), "unreadable:%lld:%lld.%09ld", (long long)size,
                         (long long)written.seconds, (long)written.nanoseconds);
            }
            (void)fclose(file);
        }
    }
    LayoutText text = {0};
    text_literal(&text, "{\"schema_version\":1,\"slot\":");
    text_string(&text, slot);
    text_literal(&text, ",\"fingerprint\":");
    text_string(&text, mark);
    text_literal(&text, "}\n");
    return text;
}

/* <migration>/left-by-choice, the slot's record in it, and the record's name in the layout. */
static bool leave_record_paths(const NkMemstickPaths *paths, const char *slot,
                               char directory[NK_MAX_PATH], char file[NK_MAX_PATH],
                               char relative[NK_MAX_PATH]) {
    char name[NK_MAX_PATH];
    int n = snprintf(name, NK_MAX_PATH, "%s.json", slot);
    int r = snprintf(relative, NK_MAX_PATH, "%s%s/%s", MIGRATION_PREFIX, LEAVE_OUT_DIRECTORY, name);
    return n > 0 && n < NK_MAX_PATH && r > 0 && r < NK_MAX_PATH &&
           layout_join(paths->migration, LEAVE_OUT_DIRECTORY, directory) &&
           layout_join(directory, name, file);
}

/* The layout's left-by-choice entry for `slot` (any ASCII case), or NULL. */
static const NkMemstickSource *leave_source(const NkMemstickLayout *layout, const char *slot) {
    for (size_t i = 0; layout && i < layout->source_count; ++i) {
        const NkMemstickSource *source = &layout->sources[i];
        if (source->status == NK_MEMSTICK_SOURCE_LEFT_BY_CHOICE &&
            ascii_equal_ignoring_case(source->slot, slot)) return source;
    }
    return NULL;
}

/* Whether the folder is as it was when the user left it out. */
static bool leave_still_matches(const NkMemstickPaths *paths, const NkMemstickSource *source) {
    char directory[NK_MAX_PATH], file[NK_MAX_PATH], relative[NK_MAX_PATH];
    if (!leave_record_paths(paths, source->slot, directory, file, relative) ||
        strcmp(relative, source->record) != 0) return false;
    unsigned char *bytes;
    size_t length;
    bool same = false;
    if (move_read(file, LEAVE_OUT_RECORD_MAX, &bytes, &length) == NK_MEMSTICK_COLLISION_COPIED) {
        LayoutText now = leave_record_text(paths->saves, source->slot);
        same = !now.failed && now.length == length && !memcmp(now.bytes, bytes, length);
        free(now.bytes);
    }
    free(bytes);
    return same;
}

typedef struct {
    NkMemstickPlanInput *inputs;
    size_t count;
    bool failed;
    /* Left-by-choice folders: the layout record, and whether this is a frozen plan's rescan,
       which leaves out every one it was not given, whatever its fingerprint. */
    const NkMemstickLayout *layout;
    const NkMemstickPaths *paths;
    bool rescan;
} StockSlots;

static bool stock_left_out(const StockSlots *slots, const char *name) {
    const NkMemstickSource *source = leave_source(slots->layout, name);
    return source && (slots->rescan || leave_still_matches(slots->paths, source));
}

static bool stock_known_slot(StockSlots *slots, const char *name, bool disc_owner) {
    for (size_t i = 0; i < slots->count; ++i) {
        if (ascii_equal_ignoring_case(slots->inputs[i].slot, name)) return true;
    }
    if (stock_left_out(slots, name)) return true;
    if (slots->count == NK_MEMSTICK_LAYOUT_MAX_SOURCES) return false;
    size_t length = strlen(name) + 1u;
    char *copy = malloc(length);
    if (!copy) return false;
    memcpy(copy, name, length);
    slots->inputs[slots->count++] = (NkMemstickPlanInput){copy, disc_owner ? copy : NULL};
    return true;
}

/* Whether `name` is one an older Nakagawa gives a game's own folder. *disc: it is a disc ID. */
static bool stock_slot_name(const char *name, bool *disc) {
    if (strlen(name) != 9u || !slot_valid(name)) return false;
    char prefix[5];
    for (size_t i = 0; i < 4u; ++i) {
        unsigned char c = ascii_fold((unsigned char)name[i]);
        if (c < 'a' || c > 'z') return false;
        prefix[i] = (char)c;
    }
    prefix[4] = '\0';
    for (size_t i = 4u; i < 9u; ++i) {
        if (name[i] < '0' || name[i] > '9') return false;
    }
    *disc = !strncmp(prefix, "ul", 2u) || !strncmp(prefix, "uc", 2u) ||
            !strncmp(prefix, "np", 2u) || !strcmp(prefix, "test");
    return *disc || prefix[0] == 'x';
}

static bool stock_discover_slot(const char *name, bool is_dir, void *opaque) {
    (void)is_dir;
    StockSlots *slots = opaque;
    bool disc;
    if (!stock_slot_name(name, &disc)) return true;
    if (stock_known_slot(slots, name, disc)) return true;
    slots->failed = true;
    return false;
}

/* A stock-form name the listing will not open (a link, for one) still becomes a
 * source: the plan then reports it unreadable instead of leaving its saves out
 * without saying so. */
static bool stock_discover_skipped_slot(const char *name, void *opaque) {
    return stock_discover_slot(name, false, opaque);
}

static bool stock_plan_impl(const char *saves_root, const NkMemstickPlanInput *inputs,
                            size_t input_count, const NkMemstickHomebrewOwner *homebrew,
                            size_t homebrew_count, bool rescan, NkMemstickSavePlan *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    /* The inputs may already fill the limit: a rescan passes a plan's own sources back in.
       A name that would be one more is refused where it is added. */
    if (!saves_root || input_count > NK_MEMSTICK_LAYOUT_MAX_SOURCES ||
        (input_count && !inputs)) return false;
    for (size_t i = 0; i < input_count; ++i) {
        if (!slot_valid(inputs[i].slot)) return false;
    }
    char saves[NK_MAX_PATH];
    NkMemstickPaths paths;
    NkMemstickLayout layout;
    const bool have_paths = nk_platform_real_path(saves_root, saves, sizeof(saves)) &&
                            nk_memstick_layout_paths(saves, &paths);
    const bool have_layout = have_paths &&
        nk_memstick_layout_read(saves, &layout, NULL, 0u) == NK_MEMSTICK_LAYOUT_OK;
    StockSlots slots = {calloc(NK_MEMSTICK_LAYOUT_MAX_SOURCES, sizeof(*slots.inputs)), 0u, false,
                        have_layout ? &layout : NULL, &paths, rescan};
    bool ok = slots.inputs != NULL;
    /* A rescan keeps every slot its frozen plan names. A new plan leaves out a given slot the
       user left out, while that folder is unchanged. */
    for (size_t i = 0; ok && i < input_count; ++i) {
        if (!rescan && stock_left_out(&slots, inputs[i].slot)) continue;
        slots.inputs[slots.count++] = inputs[i];
    }
    const size_t given = slots.count;
    ok = ok && stock_known_slot(&slots, "unidentified", false) &&
         nk_platform_list_dir_report_skipped(saves_root, stock_discover_slot,
                                             stock_discover_skipped_slot, &slots) &&
         !slots.failed &&
         nk_memstick_plan_legacy(saves_root, slots.inputs, slots.count,
                                  homebrew, homebrew_count, out);
    for (size_t i = given; slots.inputs && i < slots.count; ++i) free((char *)slots.inputs[i].slot);
    free(slots.inputs);
    if (have_layout) nk_memstick_layout_free(&layout);
    if (ok) out->includes_stock_discovery = true;
    return ok;
}

bool nk_memstick_plan_stock_legacy(const char *saves_root, const NkMemstickPlanInput *inputs,
                                   size_t input_count, const NkMemstickHomebrewOwner *homebrew,
                                   size_t homebrew_count, NkMemstickSavePlan *out) {
    return stock_plan_impl(saves_root, inputs, input_count, homebrew, homebrew_count, false, out);
}

static bool plan_unit_source(const NkMemstickPaths *paths, const NkMemstickPlanUnit *row,
                              char path[NK_MAX_PATH]) {
    char slot[NK_MAX_PATH], parent[NK_MAX_PATH];
    return layout_join(paths->saves, row->slot, slot) &&
           unit_parent_path(slot, row->parent, false, parent) &&
           unit_child_path(parent, row->name, row->kind == NK_MEMSTICK_UNIT_TREE, false, path);
}

static bool plan_source_matches_watched(const NkMemstickPaths *paths, const NkMemstickPlanUnit *row,
                                        char path[NK_MAX_PATH], UnitWork *work) {
    return plan_unit_source(paths, row, path) &&
           unit_matches_kind_watched(path, row->digest, row->kind, work);
}

static bool plan_source_matches(const NkMemstickPaths *paths, const NkMemstickPlanUnit *row,
                                char path[NK_MAX_PATH]) {
    return plan_source_matches_watched(paths, row, path, NULL);
}

/* Every folder and file the group plan->units[first, end) would create or publish, each
 * version in its scratch copy and at Memory Stick.moving/<parent>/<name> or Kept copies/
 * <slot>/<parent>/<name>, fits the platform limit. A deduplicated row writes nothing. */
static NkMemstickCollisionResult move_check_group_lengths(const NkMemstickPaths *paths,
                                                          const NkMemstickSavePlan *plan,
                                                          size_t first, size_t end) {
    for (size_t i = first; i < end; ++i) {
        const NkMemstickPlanUnit *row = &plan->units[i];
        if (row->decision == NK_MEMSTICK_PLAN_DEDUPLICATE) continue;
        char source[NK_MAX_PATH];
        if (!plan_unit_source(paths, row, source)) return NK_MEMSTICK_COLLISION_SOURCE_CHANGING;
        NkMemstickCollisionResult fit = unit_check_publish_lengths(
            paths, source, row->slot, row->parent, row->name,
            row->decision == NK_MEMSTICK_PLAN_KEEP, row->kind);
        if (fit != NK_MEMSTICK_COLLISION_COPIED) return fit;
    }
    return NK_MEMSTICK_COLLISION_COPIED;
}

NkMemstickCollisionResult nk_memstick_replay_savedata(const char *saves_root,
                                                      const NkMemstickSavePlan *plan,
                                                      size_t first_unit) {
    if (!plan || !plan->units || first_unit >= plan->unit_count ||
        (plan->units[first_unit].decision != NK_MEMSTICK_PLAN_STAGE &&
         (plan->units[first_unit].decision != NK_MEMSTICK_PLAN_KEEP ||
          !plan_starts_group(plan, first_unit))) ||
        (plan->source_count && !plan->sources)) return NK_MEMSTICK_COLLISION_INVALID;
    NkMemstickPaths paths;
    if (!unit_open_move(saves_root, &paths)) return NK_MEMSTICK_COLLISION_LAYOUT_BLOCKED;
    for (size_t i = 0; i < plan->source_count; ++i) {
        if (plan->sources[i].status == NK_MEMSTICK_PLAN_SOURCE_UNREADABLE)
            return NK_MEMSTICK_COLLISION_SOURCE_UNREADABLE;
    }

    const NkMemstickPlanUnit *winner = &plan->units[first_unit];
    char source[NK_MAX_PATH];
    size_t end = first_unit;
    for (; end < plan->unit_count; ++end) {
        const NkMemstickPlanUnit *row = &plan->units[end];
        if (!slot_valid(row->slot) || !component_valid(row->name))
            return NK_MEMSTICK_COLLISION_INVALID;
        if (plan_unit_path_order(row, winner) != 0) break;
        if (row->decision == NK_MEMSTICK_PLAN_DEDUPLICATE) {
            if (row->copy_of < first_unit || row->copy_of >= end ||
                plan->units[row->copy_of].decision == NK_MEMSTICK_PLAN_DEDUPLICATE ||
                row->kind != plan->units[row->copy_of].kind ||
                memcmp(row->digest, plan->units[row->copy_of].digest, sizeof(row->digest)) != 0)
                return NK_MEMSTICK_COLLISION_INVALID;
        } else if (row->copy_of != end || (end != first_unit && row->decision != NK_MEMSTICK_PLAN_KEEP)) {
            return NK_MEMSTICK_COLLISION_INVALID;
        }
        if (!plan_source_matches(&paths, row, source)) return NK_MEMSTICK_COLLISION_SOURCE_CHANGING;
    }
    /* Every version of the group must fit before any is written: a kept alternate with no
       staged winner would stop the move part-way with a misleading DESTINATION_CONFLICT or
       IO, and a copy past NK_MAX_PATH could not be verified later. */
    NkMemstickCollisionResult fit = move_check_group_lengths(&paths, plan, first_unit, end);
    if (fit != NK_MEMSTICK_COLLISION_COPIED) return fit;

    /* Publish recoverable alternates before the staged winner. Repetition uses the
       same destinations, fingerprints and no-clobber checks as the two-source copy. */
    for (size_t i = first_unit + 1u; i < end; ++i) {
        const NkMemstickPlanUnit *row = &plan->units[i];
        if (row->decision == NK_MEMSTICK_PLAN_DEDUPLICATE) continue;
        if (!plan_unit_source(&paths, row, source))
            return NK_MEMSTICK_COLLISION_SOURCE_CHANGING;
        NkMemstickCollisionResult result = unit_publish_to_layout(&paths, source, row->digest,
                                                                  row->slot, row->parent, row->name,
                                                                  row->kind, true);
        if (result != NK_MEMSTICK_COLLISION_COPIED) return result;
    }
    if (!plan_unit_source(&paths, winner, source))
        return NK_MEMSTICK_COLLISION_SOURCE_CHANGING;
    NkMemstickCollisionResult result = unit_publish_to_layout(&paths, source, winner->digest,
                                                              winner->slot, winner->parent,
                                                              winner->name, winner->kind,
                                                              winner->decision ==
                                                                  NK_MEMSTICK_PLAN_KEEP);
    if (result != NK_MEMSTICK_COLLISION_COPIED) return result;
    for (size_t i = first_unit; i < end; ++i) {
        if (!plan_source_matches(&paths, &plan->units[i], source))
            return NK_MEMSTICK_COLLISION_SOURCE_CHANGING;
    }
    return result;
}

/* ---- Durable first-move plan and checkpoint ---- */

#define SAVEDATA_MOVE_PLAN "plan.json"
#define SAVEDATA_MOVE_PROGRESS "progress.json"
/* plan.json only. Schema 1 had narrower rows and no scope flags; no reader is kept for it. */
#define SAVEDATA_MOVE_PLAN_SCHEMA 2u

/* Find the first row after this complete group. The caller has validated the
   names and group ordering. */
static size_t move_group_end(const NkMemstickSavePlan *plan, size_t first) {
    size_t end = first + 1u;
    while (end < plan->unit_count &&
           plan_unit_path_order(&plan->units[first], &plan->units[end]) == 0) ++end;
    return end;
}

static const NkMemstickPlanSource *move_find_source(const NkMemstickSavePlan *plan,
                                                    const char *slot) {
    size_t low = 0u, high = plan->source_count;
    while (low < high) {
        size_t i = low + (high - low) / 2u;
        const NkMemstickPlanSource *source = &plan->sources[i];
        int order = ascii_compare_ignoring_case(slot, source->slot);
        if (order < 0) high = i;
        else if (order > 0) low = i + 1u;
        else return source;
    }
    return NULL;
}

static bool move_known_source(const NkMemstickSavePlan *plan, const char *slot) {
    const NkMemstickPlanSource *source = move_find_source(plan, slot);
    return source && !strcmp(slot, source->slot) &&
           source->status == NK_MEMSTICK_PLAN_SOURCE_READABLE;
}

static bool move_valid_relative_parent(const char *parent) {
    while (*parent) {
        size_t length = strcspn(parent, "/");
        char component[NK_MAX_PATH];
        if (!length || length >= sizeof(component)) return false;
        memcpy(component, parent, length);
        component[length] = '\0';
        if (!component_valid(component)) return false;
        parent += length;
        if (*parent && !*++parent) return false;
    }
    return true;
}

static bool move_plan_valid(const NkMemstickSavePlan *plan) {
    if (!plan || plan->source_count > NK_MEMSTICK_LAYOUT_MAX_SOURCES ||
        plan->unit_count > NK_MEMSTICK_LAYOUT_MAX_BYTES / 70u ||
        (plan->source_count && !plan->sources) || (plan->unit_count && !plan->units) ||
        (plan->includes_stock_discovery && !plan->complete_legacy_scope)) return false;
    for (size_t i = 0; i < plan->source_count; ++i) {
        const NkMemstickPlanSource *source = &plan->sources[i];
        if (!memchr(source->slot, '\0', sizeof(source->slot)) || !slot_valid(source->slot) ||
            (source->status != NK_MEMSTICK_PLAN_SOURCE_READABLE &&
             source->status != NK_MEMSTICK_PLAN_SOURCE_ABSENT) ||
            (i && ascii_compare_ignoring_case(plan->sources[i - 1u].slot, source->slot) >= 0))
            return false;
    }
    size_t first = 0u;
    for (size_t i = 0; i < plan->unit_count; ++i) {
        const NkMemstickPlanUnit *row = &plan->units[i];
        if (!memchr(row->slot, '\0', sizeof(row->slot)) || !move_known_source(plan, row->slot) ||
            !memchr(row->name, '\0', sizeof(row->name)) || !component_valid(row->name) ||
            !memchr(row->parent, '\0', sizeof(row->parent)) ||
            !move_valid_relative_parent(row->parent) ||
            (row->kind != NK_MEMSTICK_UNIT_TREE && row->kind != NK_MEMSTICK_UNIT_FILE) ||
            (row->seeded_homebrew &&
             (row->kind != NK_MEMSTICK_UNIT_TREE || strcmp(row->parent, "PSP/GAME"))) ||
            (!plan->complete_legacy_scope &&
             (row->kind != NK_MEMSTICK_UNIT_TREE || strcmp(row->parent, "PSP/SAVEDATA"))))
            return false;
        int order = i ? plan_unit_path_order(&plan->units[i - 1u], row) : -1;
        if (order > 0) return false;
        if (order < 0) {
            if (row->decision == NK_MEMSTICK_PLAN_DEDUPLICATE || row->copy_of != i) return false;
            first = i;
        } else if (row->decision == NK_MEMSTICK_PLAN_KEEP) {
            if (row->copy_of != i) return false;
        } else if (row->decision == NK_MEMSTICK_PLAN_DEDUPLICATE) {
            if (row->copy_of < first || row->copy_of >= i ||
                plan->units[row->copy_of].decision == NK_MEMSTICK_PLAN_DEDUPLICATE ||
                row->kind != plan->units[row->copy_of].kind ||
                memcmp(plan->units[row->copy_of].digest, row->digest, sizeof(row->digest)))
                return false;
        } else {
            return false;
        }
    }
    /* A group with nothing on the stick is a file whose name a folder there needs. */
    for (size_t i = 0; i < plan->unit_count; ++i) {
        if (plan->units[i].decision == NK_MEMSTICK_PLAN_KEEP && plan_starts_group(plan, i) &&
            (plan->units[i].kind != NK_MEMSTICK_UNIT_FILE ||
             plan_row_below(plan, i, true) == plan->unit_count)) return false;
    }
    return true;
}

static void move_digest_hex(const uint8_t bytes[32], char hex[65]) {
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < 32u; ++i) {
        hex[i * 2u] = digits[bytes[i] >> 4u];
        hex[i * 2u + 1u] = digits[bytes[i] & 15u];
    }
    hex[64] = '\0';
}

static bool move_parse_digest(const char *hex, uint8_t bytes[32]) {
    static const char digits[] = "0123456789abcdef";
    if (!hex || strlen(hex) != 64u) return false;
    for (size_t i = 0; i < 32u; ++i) {
        const char *high = strchr(digits, hex[i * 2u]);
        const char *low = strchr(digits, hex[i * 2u + 1u]);
        if (!high || !low) return false;
        bytes[i] = (uint8_t)(((high - digits) << 4) | (low - digits));
    }
    return true;
}

static void move_text_size(LayoutText *text, size_t size) {
    char buffer[32];
    snprintf(buffer, sizeof(buffer), "%zu", size);
    text_literal(text, buffer);
}

/* The format is canonical. Re-encoding catches unknown members, duplicate
   keys, noncanonical numbers and any embedded NUL in a JSON string value. */
static LayoutText move_format_plan(const NkMemstickSavePlan *plan) {
    LayoutText text = {0};
    text_literal(&text, "{\"schema_version\":");
    move_text_size(&text, SAVEDATA_MOVE_PLAN_SCHEMA);
    text_literal(&text, ",\"complete_legacy_scope\":");
    text_literal(&text, plan->complete_legacy_scope ? "true" : "false");
    text_literal(&text, ",\"includes_stock_discovery\":");
    text_literal(&text, plan->includes_stock_discovery ? "true" : "false");
    text_literal(&text, ",\"sources\":[");
    for (size_t i = 0; i < plan->source_count; ++i) {
        const NkMemstickPlanSource *source = &plan->sources[i];
        text_literal(&text, i ? ",[" : "[");
        text_string(&text, source->slot);
        text_literal(&text, ",");
        move_text_size(&text, (size_t)source->status);
        text_literal(&text, "]");
    }
    text_literal(&text, "],\"units\":[");
    for (size_t i = 0; i < plan->unit_count; ++i) {
        const NkMemstickPlanUnit *unit = &plan->units[i];
        char hex[65];
        move_digest_hex(unit->digest, hex);
        text_literal(&text, i ? ",[" : "[");
        text_string(&text, unit->slot);
        text_literal(&text, ",");
        text_string(&text, unit->parent);
        text_literal(&text, ",");
        text_string(&text, unit->name);
        text_literal(&text, ",");
        text_string(&text, hex);
        text_literal(&text, ",");
        move_text_size(&text, (size_t)unit->kind);
        text_literal(&text, unit->seeded_homebrew ? ",true," : ",false,");
        move_text_size(&text, (size_t)unit->decision);
        text_literal(&text, ",");
        move_text_size(&text, unit->copy_of);
        text_literal(&text, "]");
    }
    text_literal(&text, "]}\n");
    return text;
}

static bool move_same_text(const LayoutText *expected, const unsigned char *bytes, size_t length) {
    return !expected->failed && expected->length == length &&
           memcmp(expected->bytes, bytes, length) == 0;
}

static bool move_read_index(const NkJsonNode *node, size_t limit, size_t *index) {
    int64_t parsed = 0;
    if (!nk_json_get_int64(node, &parsed) || parsed < 0 || (uint64_t)parsed > limit) return false;
    *index = (size_t)parsed;
    return true;
}

static bool move_read_string(const NkJsonNode *node, char out[NK_MAX_PATH]) {
    const char *value = nk_json_get_string(node);
    return value && nk_shared_text_copy(out, NK_MAX_PATH, value, NK_SHARED_TEXT_COPY_REQUIRE_FIT);
}

static bool move_parse_plan_arrays(const NkJsonNode *root, NkMemstickSavePlan *plan) {
    const NkJsonNode *sources = nk_json_object_get(root, "sources");
    const NkJsonNode *units = nk_json_object_get(root, "units");
    if (!nk_json_is_array(sources) || !nk_json_is_array(units)) return false;
    plan->source_count = nk_json_array_count(sources);
    plan->unit_count = nk_json_array_count(units);
    if (plan->source_count > NK_MEMSTICK_LAYOUT_MAX_SOURCES ||
        plan->unit_count > NK_MEMSTICK_LAYOUT_MAX_BYTES / 70u) return false;
    if (plan->source_count) {
        plan->sources = calloc(plan->source_count, sizeof(*plan->sources));
        if (!plan->sources) return false;
    }
    if (plan->unit_count) {
        plan->units = calloc(plan->unit_count, sizeof(*plan->units));
        if (!plan->units) return false;
    }
    for (size_t i = 0; i < plan->source_count; ++i) {
        const NkJsonNode *row = nk_json_array_get(sources, i);
        NkMemstickPlanSource *source = &plan->sources[i];
        size_t status;
        if (nk_json_array_count(row) != 2u ||
            !move_read_string(nk_json_array_get(row, 0u), source->slot) ||
            !move_read_index(nk_json_array_get(row, 1u), NK_MEMSTICK_PLAN_SOURCE_ABSENT, &status))
            return false;
        source->status = (NkMemstickPlanSourceStatus)status;
    }
    for (size_t i = 0; i < plan->unit_count; ++i) {
        const NkJsonNode *row = nk_json_array_get(units, i);
        NkMemstickPlanUnit *unit = &plan->units[i];
        size_t kind, decision;
        if (nk_json_array_count(row) != 8u ||
            !move_read_string(nk_json_array_get(row, 0u), unit->slot) ||
            !move_read_string(nk_json_array_get(row, 1u), unit->parent) ||
            !move_read_string(nk_json_array_get(row, 2u), unit->name) ||
            !move_parse_digest(nk_json_get_string(nk_json_array_get(row, 3u)), unit->digest) ||
            !move_read_index(nk_json_array_get(row, 4u), NK_MEMSTICK_UNIT_FILE, &kind) ||
            !nk_json_get_bool(nk_json_array_get(row, 5u), &unit->seeded_homebrew) ||
            !move_read_index(nk_json_array_get(row, 6u), NK_MEMSTICK_PLAN_DEDUPLICATE, &decision) ||
            !move_read_index(nk_json_array_get(row, 7u), i, &unit->copy_of)) return false;
        unit->kind = (NkMemstickUnitKind)kind;
        unit->decision = (NkMemstickPlanDecision)decision;
    }
    return true;
}

static bool move_parse_plan(const unsigned char *bytes, size_t length, NkMemstickSavePlan *plan) {
    NkJsonNode *root = nk_json_parse((const char *)bytes, length, NULL, 0u);
    size_t version;
    bool ok = root && move_read_index(nk_json_object_get(root, "schema_version"),
                                      SAVEDATA_MOVE_PLAN_SCHEMA, &version) &&
              version == SAVEDATA_MOVE_PLAN_SCHEMA &&
              nk_json_get_bool(nk_json_object_get(root, "complete_legacy_scope"),
                               &plan->complete_legacy_scope) &&
              nk_json_get_bool(nk_json_object_get(root, "includes_stock_discovery"),
                               &plan->includes_stock_discovery) &&
              move_parse_plan_arrays(root, plan) && move_plan_valid(plan);
    nk_json_free(root);
    if (ok) {
        LayoutText canonical = move_format_plan(plan);
        ok = move_same_text(&canonical, bytes, length);
        free(canonical.bytes);
    }
    return ok;
}

static NkMemstickCollisionResult move_read(const char *path, size_t bound,
                                            unsigned char **bytes, size_t *length) {
    *bytes = NULL;
    *length = 0u;
    if (nk_platform_path_missing(path)) return NK_MEMSTICK_COLLISION_JOURNAL_MISSING;
    FILE *file = nk_platform_open_regular_file(path);
    if (!file) return NK_MEMSTICK_COLLISION_IO;
    NkReadFileStatus got = nk_read_stream_bounded(file, bound, bytes, length);
    if (fclose(file) != 0) return NK_MEMSTICK_COLLISION_IO;
    if (got == NK_READ_FILE_OK) return NK_MEMSTICK_COLLISION_COPIED;
    return got == NK_READ_FILE_TOO_LARGE ? NK_MEMSTICK_COLLISION_JOURNAL_DAMAGED
                                         : NK_MEMSTICK_COLLISION_IO;
}

static int move_record(const char *from, const char *to, bool replace, bool wait) {
    if (replace) return wait ? nk_replace_wait_utf8(from, to) : nk_rename_utf8(from, to);
    const int moved = wait ? nk_rename_wait_utf8(from, to) : -1;
    /* A drive without hard links needs this one, as in unit_publish. */
    return moved == -1 ? nk_rename_noreplace_locked_utf8(from, to) : moved;
}

/* A record through a scratch folder in `directory`. `wait` as for layout_write: true in the first
   move, which a start of a game runs on its worker, and false in Bring In, which the window does. */
static NkMemstickCollisionResult move_write(const char *directory, const char *target,
                                             const LayoutText *text, bool replace, bool wait) {
    char scratch[NK_MAX_PATH], temporary[NK_MAX_PATH];
    if (text->failed || !text->length || !move_scratch_directory(directory, scratch))
        return NK_MEMSTICK_COLLISION_IO;
    bool named = layout_join(scratch, "record", temporary);
    FILE *file = named ? nk_platform_fopen_private(temporary, "wb") : NULL;
    bool ok = false;
    if (file) {
        ok = fwrite(text->bytes, 1u, text->length, file) == text->length;
        ok = nk_platform_sync_file(file) && ok;
        ok = fclose(file) == 0 && ok;
    }
    if (ok) {
        ok = move_record(temporary, target, replace, wait) == 0 && nk_platform_sync_dir(directory);
    }
    if (named) (void)nk_remove_utf8(temporary);
    (void)nk_platform_remove_empty_dir(scratch);
    return ok ? NK_MEMSTICK_COLLISION_COPIED : NK_MEMSTICK_COLLISION_IO;
}

static int move_inventory_order(const void *left, const void *right) {
    const NkMemstickPlanUnit *a = *(const NkMemstickPlanUnit *const *)left;
    const NkMemstickPlanUnit *b = *(const NkMemstickPlanUnit *const *)right;
    int slot = strcmp(a->slot, b->slot);
    if (slot) return slot;
    int parent = strcmp(a->parent, b->parent);
    return parent ? parent : strcmp(a->name, b->name);
}

static NkMemstickCollisionResult move_match_units(const NkMemstickSavePlan *plan,
                                                   const NkMemstickSavePlan *current) {
    if (plan->unit_count != current->unit_count) return NK_MEMSTICK_COLLISION_SOURCE_CHANGING;
    if (!plan->unit_count) return NK_MEMSTICK_COLLISION_COPIED;
    size_t count = plan->unit_count;
    const NkMemstickPlanUnit **snapshot = malloc(2u * count * sizeof(*snapshot));
    if (!snapshot) return NK_MEMSTICK_COLLISION_IO;
    const NkMemstickPlanUnit **now = snapshot + count;
    for (size_t i = 0; i < count; ++i) {
        snapshot[i] = &plan->units[i];
        now[i] = &current->units[i];
    }
    qsort(snapshot, count, sizeof(*snapshot), move_inventory_order);
    qsort(now, count, sizeof(*now), move_inventory_order);
    bool match = true;
    for (size_t i = 0; match && i < count; ++i) {
        match = move_inventory_order(&snapshot[i], &now[i]) == 0 &&
                snapshot[i]->kind == now[i]->kind &&
                !memcmp(snapshot[i]->digest, now[i]->digest, sizeof(snapshot[i]->digest));
    }
    free(snapshot);
    return match ? NK_MEMSTICK_COLLISION_COPIED : NK_MEMSTICK_COLLISION_SOURCE_CHANGING;
}

/* Rescan this frozen set of legacy slots. Their exact inventory and bytes must
   still match, including slots that were absent. Recency or enumeration changes
   do not replace the originally persisted election. */
/* The frozen plan's old folders, scanned again now with the plan's own inputs. */
static bool move_rescan(const NkMemstickPaths *paths, const NkMemstickSavePlan *plan,
                        NkMemstickSavePlan *current) {
    NkMemstickPlanInput *inputs = NULL;
    if (plan->source_count) {
        inputs = calloc(plan->source_count, sizeof(*inputs));
        if (!inputs) return false;
        for (size_t i = 0; i < plan->source_count; ++i) inputs[i].slot = plan->sources[i].slot;
    }
    bool scanned = plan->includes_stock_discovery
        ? stock_plan_impl(paths->saves, inputs, plan->source_count, NULL, 0u, true, current)
        : plan_legacy_impl(paths->saves, inputs, plan->source_count, NULL, 0u,
                           plan->complete_legacy_scope, NULL, current);
    free(inputs);
    return scanned;
}

static NkMemstickCollisionResult move_match_inventory_with_stick(const NkMemstickPaths *paths,
                                                                  const NkMemstickSavePlan *plan,
                                                                  bool allow_active) {
    NkMemstickSavePlan current;
    if (!move_rescan(paths, plan, &current)) return NK_MEMSTICK_COLLISION_IO;
    NkMemstickCollisionResult result = NK_MEMSTICK_COLLISION_COPIED;
    if (current.active_stick_present && !allow_active) {
        result = NK_MEMSTICK_COLLISION_LAYOUT_BLOCKED;
    } else if (current.source_count != plan->source_count) {
        result = NK_MEMSTICK_COLLISION_SOURCE_CHANGING;
    } else {
        for (size_t i = 0; i < plan->source_count; ++i) {
            if (current.sources[i].status == NK_MEMSTICK_PLAN_SOURCE_UNREADABLE) {
                result = NK_MEMSTICK_COLLISION_SOURCE_UNREADABLE;
                break;
            }
            if (plan->sources[i].status != current.sources[i].status ||
                strcmp(plan->sources[i].slot, current.sources[i].slot)) {
                result = NK_MEMSTICK_COLLISION_SOURCE_CHANGING;
                break;
            }
        }
    }
    if (result == NK_MEMSTICK_COLLISION_COPIED) result = move_match_units(plan, &current);
    nk_memstick_save_plan_free(&current);
    return result;
}

static NkMemstickCollisionResult move_match_inventory(const NkMemstickPaths *paths,
                                                       const NkMemstickSavePlan *plan) {
    return move_match_inventory_with_stick(paths, plan, false);
}

static LayoutText move_format_progress(const char *plan_hash, size_t next) {
    LayoutText text = {0};
    text_literal(&text, "{\"schema_version\":1,\"plan_sha256\":");
    text_string(&text, plan_hash);
    text_literal(&text, ",\"next_unit\":");
    move_text_size(&text, next);
    text_literal(&text, "}\n");
    return text;
}

static NkMemstickCollisionResult move_read_progress(const char *path, const char *plan_hash,
                                                     const NkMemstickSavePlan *plan, size_t *next) {
    unsigned char *bytes;
    size_t length;
    *next = 0u;
    NkMemstickCollisionResult read = move_read(path, 256u, &bytes, &length);
    if (read == NK_MEMSTICK_COLLISION_COPIED) {
        NkJsonNode *json = nk_json_parse((const char *)bytes, length, NULL, 0u);
        bool valid = json && move_read_index(nk_json_object_get(json, "next_unit"),
                                             plan->unit_count, next) &&
                     (*next == plan->unit_count || plan_starts_group(plan, *next));
        nk_json_free(json);
        LayoutText canonical = move_format_progress(plan_hash, *next);
        valid = valid && move_same_text(&canonical, bytes, length);
        free(canonical.bytes);
        if (!valid) read = NK_MEMSTICK_COLLISION_JOURNAL_DAMAGED;
    }
    free(bytes);
    return read;
}

/* Where the unit's copy is: Memory Stick.moving, or Kept copies/<slot>. */
static bool move_output_path(const NkMemstickPaths *paths, const NkMemstickPlanUnit *unit,
                             char output[NK_MAX_PATH]) {
    const char *store = unit->decision == NK_MEMSTICK_PLAN_KEEP ? paths->kept_copies : paths->staging;
    char kept_slot[NK_MAX_PATH], parent[NK_MAX_PATH];
    if (!unit_plain_directory(store)) return false;
    if (unit->decision == NK_MEMSTICK_PLAN_KEEP) {
        if (!unit_directory(store, unit->slot, false, kept_slot)) return false;
        store = kept_slot;
    }
    return unit_parent_path(store, unit->parent, false, parent) &&
           unit_child_path(parent, unit->name, unit->kind == NK_MEMSTICK_UNIT_TREE, false, output);
}

static bool move_matches_output(const NkMemstickPaths *paths, const NkMemstickPlanUnit *unit) {
    char output[NK_MAX_PATH];
    return move_output_path(paths, unit, output) &&
           unit_matches_kind(output, unit->digest, unit->kind);
}

/* Every path the first move would create, named before its journal is written: the journal
 * (.nakagawa-migration/psp-savedata with plan.json, progress.json, promotion.json and the
 * scratch folder each record is written through, the deepest of them, saves + 62), the
 * records of the moved sources (.nakagawa-migration/<slot>.json, through a scratch folder in
 * .nakagawa-migration) and every version of every group (move_check_group_lengths). Without
 * it a long saves folder (a long TEMP, or a deep install on Windows without long paths)
 * stopped the move part-way, named MIGRATION_PLAN_IO, MIGRATION_COPY_INCOMPLETE or
 * MIGRATION_DESTINATION_CONFLICT, after the journal or some outputs were written. */
static NkMemstickCollisionResult move_check_lengths(const NkMemstickPaths *paths,
                                                    const NkMemstickSavePlan *plan) {
    static const char *const journal_files[] = {SAVEDATA_MOVE_PLAN, SAVEDATA_MOVE_PROGRESS,
                                                SAVEDATA_MOVE_PROMOTION};
    char directory[NK_MAX_PATH], scratch[NK_MAX_PATH], sources_scratch[NK_MAX_PATH];
    if (!layout_join(paths->migration, SAVEDATA_MOVE_JOURNAL, directory) ||
        !layout_join(directory, UNIT_SCRATCH_NAME_SHAPE, scratch) ||
        !layout_join(paths->migration, UNIT_SCRATCH_NAME_SHAPE, sources_scratch) ||
        !unit_fits(directory, NULL, true) || !unit_fits(scratch, NULL, true) ||
        !unit_fits(scratch, "record", false) || !unit_fits(sources_scratch, NULL, true) ||
        !unit_fits(sources_scratch, "record", false))
        return NK_MEMSTICK_COLLISION_PATH_TOO_LONG;
    for (size_t i = 0; i < sizeof(journal_files) / sizeof(journal_files[0]); ++i) {
        if (!unit_fits(directory, journal_files[i], false))
            return NK_MEMSTICK_COLLISION_PATH_TOO_LONG;
    }
    for (size_t i = 0; i < plan->source_count; ++i) {
        if (plan->sources[i].status != NK_MEMSTICK_PLAN_SOURCE_READABLE) continue;
        char file[NK_MAX_PATH];
        int n = snprintf(file, sizeof(file), "%s.json", plan->sources[i].slot);
        if (n <= 0 || (size_t)n >= sizeof(file) || !unit_fits(paths->migration, file, false))
            return NK_MEMSTICK_COLLISION_PATH_TOO_LONG;
    }
    for (size_t first = 0; first < plan->unit_count; first = move_group_end(plan, first)) {
        NkMemstickCollisionResult fit = move_check_group_lengths(paths, plan, first,
                                                                 move_group_end(plan, first));
        if (fit != NK_MEMSTICK_COLLISION_COPIED) return fit;
    }
    return NK_MEMSTICK_COLLISION_COPIED;
}

NkMemstickCollisionResult nk_memstick_savedata_move_begin(const char *saves_root,
                                                          const NkMemstickSavePlan *plan) {
    if (!move_plan_valid(plan)) return NK_MEMSTICK_COLLISION_INVALID;
    NkMemstickPaths paths;
    if (!unit_open_move(saves_root, &paths)) return NK_MEMSTICK_COLLISION_LAYOUT_BLOCKED;
    char directory[NK_MAX_PATH], immutable[NK_MAX_PATH], progress[NK_MAX_PATH];
    if (!layout_join(paths.migration, SAVEDATA_MOVE_JOURNAL, directory) ||
        !layout_join(directory, SAVEDATA_MOVE_PLAN, immutable) ||
        !layout_join(directory, SAVEDATA_MOVE_PROGRESS, progress))
        return NK_MEMSTICK_COLLISION_IO;
    if ((!nk_platform_path_missing(paths.migration) && !unit_plain_directory(paths.migration)) ||
        (!nk_platform_path_missing(directory) && !unit_plain_directory(directory)))
        return NK_MEMSTICK_COLLISION_JOURNAL_DAMAGED;
    LayoutText text = move_format_plan(plan);
    NkMemstickCollisionResult result = NK_MEMSTICK_COLLISION_IO;
    if (!text.failed && text.length <= NK_MEMSTICK_LAYOUT_MAX_BYTES) {
        unsigned char *present;
        size_t length;
        result = move_read(immutable, NK_MEMSTICK_LAYOUT_MAX_BYTES, &present, &length);
        if (result == NK_MEMSTICK_COLLISION_COPIED) {
            if (!move_same_text(&text, present, length)) {
                result = NK_MEMSTICK_COLLISION_DESTINATION_CONFLICT;
            } else if (!nk_platform_sync_dir(paths.saves) ||
                       !nk_platform_sync_dir(paths.migration) ||
                       !nk_platform_sync_dir(directory)) {
                result = NK_MEMSTICK_COLLISION_IO;
            }
        } else if (result == NK_MEMSTICK_COLLISION_JOURNAL_MISSING) {
            if (!nk_platform_path_missing(progress) || !nk_platform_path_missing(paths.staging)) {
                result = NK_MEMSTICK_COLLISION_JOURNAL_DAMAGED;
            } else {
                result = move_match_inventory(&paths, plan);
                if (result == NK_MEMSTICK_COLLISION_COPIED) result = move_check_lengths(&paths, plan);
                if (result == NK_MEMSTICK_COLLISION_COPIED) {
                    result = unit_ensure_layout_directory(paths.saves, paths.migration) &&
                             unit_ensure_layout_directory(paths.migration, directory)
                        ? move_write(directory, immutable, &text, false, true) : NK_MEMSTICK_COLLISION_IO;
                }
            }
        }
        free(present);
    }
    free(text.bytes);
    return result;
}

static NkMemstickCollisionResult move_load_progress(const char *directory, const char *hash,
                                                     const NkMemstickSavePlan *plan, size_t *next) {
    char checkpoint[NK_MAX_PATH];
    if (!layout_join(directory, SAVEDATA_MOVE_PROGRESS, checkpoint)) return NK_MEMSTICK_COLLISION_IO;
    /* Only the checkpoint is optional. Even an empty move needs its promotion record. */
    NkMemstickCollisionResult read = move_read_progress(checkpoint, hash, plan, next);
    return read == NK_MEMSTICK_COLLISION_JOURNAL_MISSING ? NK_MEMSTICK_COLLISION_COPIED : read;
}

/* Read every old folder, and every copy the log counts as done, against the plan. */
static NkMemstickCollisionResult move_verify_resumed(const NkMemstickPaths *paths,
                                                      const NkMemstickSavePlan *plan,
                                                      const char *directory, size_t next) {
    NkMemstickCollisionResult result = move_match_inventory(paths, plan);
    if (result != NK_MEMSTICK_COLLISION_COPIED) return result;
    for (size_t i = 0; i < next; ++i) {
        const NkMemstickPlanUnit *unit = &plan->units[i];
        if (unit->decision != NK_MEMSTICK_PLAN_DEDUPLICATE && !move_matches_output(paths, unit))
            return NK_MEMSTICK_COLLISION_DESTINATION_CONFLICT;
    }
    /* A previous process may have exited just after renaming the plan. Make
       that directory entry durable before there can be any staged output. */
    if (!nk_platform_sync_dir(paths->saves) || !nk_platform_sync_dir(paths->migration) ||
        !nk_platform_sync_dir(directory))
        return NK_MEMSTICK_COLLISION_IO;
    return NK_MEMSTICK_COLLISION_COPIED;
}

/* Copy up to max_groups groups from *next on, each committed to the log before the next. */
static NkMemstickCollisionResult move_copy_groups(const NkMemstickPaths *paths,
                                                   const NkMemstickSavePlan *plan,
                                                   const char *directory, const char *hash,
                                                   size_t max_groups, size_t *next) {
    char checkpoint[NK_MAX_PATH];
    if (!layout_join(directory, SAVEDATA_MOVE_PROGRESS, checkpoint))
        return NK_MEMSTICK_COLLISION_IO;
    size_t groups = 0u;
    while (*next < plan->unit_count && (!max_groups || groups < max_groups)) {
        NkMemstickCollisionResult result = nk_memstick_replay_savedata(paths->saves, plan, *next);
        if (result != NK_MEMSTICK_COLLISION_COPIED) return result;
        const size_t end = move_group_end(plan, *next);
        ++groups;
        LayoutText text = move_format_progress(hash, end);
        result = move_write(directory, checkpoint, &text, true, true);
        free(text.bytes);
        if (result != NK_MEMSTICK_COLLISION_COPIED) return result;
        *next = end;
    }
    return NK_MEMSTICK_COLLISION_COPIED;
}

static NkMemstickCollisionResult move_resume_plan(const NkMemstickPaths *paths,
                                                    const NkMemstickSavePlan *plan,
                                                    const char *directory,
                                                    const char *hash,
                                                    size_t max_groups, bool *complete) {
    size_t next;
    NkMemstickCollisionResult result = move_load_progress(directory, hash, plan, &next);
    if (result == NK_MEMSTICK_COLLISION_COPIED)
        result = move_verify_resumed(paths, plan, directory, next);
    if (result == NK_MEMSTICK_COLLISION_COPIED)
        result = move_copy_groups(paths, plan, directory, hash, max_groups, &next);
    if (result == NK_MEMSTICK_COLLISION_COPIED && next == plan->unit_count) {
        result = move_match_inventory(paths, plan);
        if (result == NK_MEMSTICK_COLLISION_COPIED) *complete = true;
    }
    return result;
}

static NkMemstickCollisionResult move_load_plan(const NkMemstickPaths *paths,
                                                 char directory[NK_MAX_PATH],
                                                 NkMemstickSavePlan *plan, char hash[65]) {
    char immutable[NK_MAX_PATH];
    if (!layout_join(paths->migration, SAVEDATA_MOVE_JOURNAL, directory) ||
        !layout_join(directory, SAVEDATA_MOVE_PLAN, immutable))
        return NK_MEMSTICK_COLLISION_PATH_TOO_LONG;
    if (nk_platform_path_missing(directory)) return NK_MEMSTICK_COLLISION_JOURNAL_MISSING;
    if (!unit_plain_directory(paths->migration) || !unit_plain_directory(directory))
        return NK_MEMSTICK_COLLISION_JOURNAL_DAMAGED;
    unsigned char *bytes;
    size_t length;
    NkMemstickCollisionResult result = move_read(immutable, NK_MEMSTICK_LAYOUT_MAX_BYTES,
                                                &bytes, &length);
    if (result == NK_MEMSTICK_COLLISION_COPIED) {
        if (move_parse_plan(bytes, length, plan)) {
            NkSha256 sha;
            uint8_t digest[32];
            nk_sha256_init(&sha);
            nk_sha256_update(&sha, bytes, length);
            nk_sha256_finish(&sha, digest);
            move_digest_hex(digest, hash);
        } else {
            result = NK_MEMSTICK_COLLISION_JOURNAL_DAMAGED;
        }
    }
    free(bytes);
    return result;
}

NkMemstickCollisionResult nk_memstick_savedata_move_resume(const char *saves_root,
                                                           size_t max_groups, bool *complete) {
    if (!complete) return NK_MEMSTICK_COLLISION_INVALID;
    *complete = false;
    NkMemstickPaths paths;
    if (!unit_open_move(saves_root, &paths)) return NK_MEMSTICK_COLLISION_LAYOUT_BLOCKED;
    NkMemstickSavePlan plan = {0};
    char directory[NK_MAX_PATH], hash[65];
    NkMemstickCollisionResult result = move_load_plan(&paths, directory, &plan, hash);
    if (result == NK_MEMSTICK_COLLISION_COPIED)
        result = move_resume_plan(&paths, &plan, directory, hash, max_groups, complete);
    nk_memstick_save_plan_free(&plan);
    return result;
}

struct NkMemstickMoveRun {
    NkMemstickPaths paths;
    NkMemstickSavePlan plan;
    char directory[NK_MAX_PATH];
    char hash[65];
    size_t next;
    bool verified; /* this run has read every old folder and every copy counted in next */
    /* What the old folders look like without reading a file: the names in <saves>, and every
       name, size, identity and time in the plan's old folders. Only a hint that they changed:
       the promotion reads every byte again. */
    bool stamped;
    uint64_t stamp;
    size_t look_at; /* the row from which the next step looks at all old folders again */
};

/* How often one run looks at all old folders: at every step for a few dozen saves, and no more
   often than this for hundreds, so that the looks grow with the saves too. */
#define MOVE_RUN_LOOKS 32u

typedef struct {
    const NkMemstickSavePlan *plan;
    uint64_t sum; /* of one hash an entry, so the order of a listing does not matter */
    char path[NK_MAX_PATH];
    size_t root_length;
    bool ok;
} MoveStampWalk;

/* FNV-1a. */
static uint64_t move_stamp_mix(uint64_t hash, const void *bytes, size_t length) {
    const unsigned char *at = bytes;
    for (size_t i = 0; i < length; ++i) hash = (hash ^ at[i]) * UINT64_C(0x100000001b3);
    return hash;
}

static void move_stamp_add(MoveStampWalk *walk, const char *name, char type,
                           const NkDirSizedEntry *file) {
    const char *folder = walk->path + walk->root_length;
    uint64_t hash = move_stamp_mix(UINT64_C(0xcbf29ce484222325), folder, strlen(folder) + 1u);
    hash = move_stamp_mix(hash, name, strlen(name) + 1u);
    hash = move_stamp_mix(hash, &type, 1u);
    if (file) {
        const uint64_t facts[] = {file->bytes,  file->volume,  file->id_high,
                                  file->id_low, file->written, file->changed};
        hash = move_stamp_mix(hash, facts, sizeof(facts));
    }
    walk->sum += hash;
}

static bool move_stamp_skipped(const char *name, void *opaque) {
    MoveStampWalk *walk = opaque;
    if (walk->path[walk->root_length] || !nk_memstick_layout_is_reserved_name(name))
        move_stamp_add(walk, name, 's', NULL);
    return true;
}

static bool move_stamp_entry(const NkDirSizedEntry *entry, void *opaque) {
    MoveStampWalk *walk = opaque;
    if (entry->kind == NK_DIR_ENTRY_LINK) return move_stamp_skipped(entry->name, walk);
    const bool top = !walk->path[walk->root_length];
    /* The move's own folders and records change with every step. */
    if (top && nk_memstick_layout_is_reserved_name(entry->name)) return true;
    const bool folder = entry->kind == NK_DIR_ENTRY_DIR;
    /* Directly in <saves> only the names matter: a new one can be an old folder. */
    move_stamp_add(walk, entry->name, folder ? 'd' : 'f', folder || top ? NULL : entry);
    if (!folder || (top && !move_find_source(walk->plan, entry->name))) return true;
    char child[NK_MAX_PATH];
    const size_t length = strlen(walk->path);
    walk->ok = layout_join(walk->path, entry->name, child);
    if (walk->ok) {
        memcpy(walk->path, child, strlen(child) + 1u);
        walk->ok = nk_platform_list_dir_sized(walk->path, move_stamp_entry, move_stamp_skipped,
                                              walk) && walk->ok;
        walk->path[length] = '\0';
    }
    return walk->ok;
}

static bool move_take_stamp(const NkMemstickMoveRun *run, uint64_t *stamp) {
    MoveStampWalk walk = {.plan = &run->plan, .root_length = strlen(run->paths.saves), .ok = true};
    memcpy(walk.path, run->paths.saves, walk.root_length + 1u);
    const bool listed = nk_platform_list_dir_sized(walk.path, move_stamp_entry,
                                                   move_stamp_skipped, &walk);
    *stamp = walk.sum;
    return listed && walk.ok;
}

/* The old folders still look as they did before this run last read them. When they don't, or
   can't be listed, they are read again, and that decides. The stamp is taken before the read, so
   a change during it shows at the next step. */
static NkMemstickCollisionResult move_run_sources(NkMemstickMoveRun *run) {
    run->look_at = run->next + run->plan.unit_count / MOVE_RUN_LOOKS;
    uint64_t now;
    const bool stamped = move_take_stamp(run, &now);
    if (stamped && run->stamped && now == run->stamp)
        return NK_MEMSTICK_COLLISION_COPIED;
    NkMemstickCollisionResult result = move_match_inventory(&run->paths, &run->plan);
    run->stamp = now;
    run->stamped = stamped && result == NK_MEMSTICK_COLLISION_COPIED;
    return result;
}

NkMemstickCollisionResult nk_memstick_savedata_move_run_open(const char *saves_root,
                                                             NkMemstickMoveRun **out) {
    if (!out) return NK_MEMSTICK_COLLISION_INVALID;
    *out = NULL;
    NkMemstickMoveRun *run = calloc(1u, sizeof(*run));
    if (!run) return NK_MEMSTICK_COLLISION_IO;
    NkMemstickCollisionResult result = unit_open_move(saves_root, &run->paths)
        ? move_load_plan(&run->paths, run->directory, &run->plan, run->hash)
        : NK_MEMSTICK_COLLISION_LAYOUT_BLOCKED;
    if (result == NK_MEMSTICK_COLLISION_COPIED)
        result = move_load_progress(run->directory, run->hash, &run->plan, &run->next);
    if (result == NK_MEMSTICK_COLLISION_COPIED) *out = run;
    else nk_memstick_savedata_move_run_close(run);
    return result;
}

void nk_memstick_savedata_move_run_close(NkMemstickMoveRun *run) {
    if (!run) return;
    nk_memstick_save_plan_free(&run->plan);
    free(run);
}

NkMemstickCollisionResult nk_memstick_savedata_move_run_step(NkMemstickMoveRun *run,
                                                             size_t max_groups, bool *complete) {
    if (!run || !complete) return NK_MEMSTICK_COLLISION_INVALID;
    *complete = false;
    NkMemstickCollisionResult result;
    if (run->verified) {
        result = run->next >= run->look_at ? move_run_sources(run)
                                           : NK_MEMSTICK_COLLISION_COPIED;
    } else {
        run->look_at = 0u;
        run->stamped = move_take_stamp(run, &run->stamp);
        result = move_verify_resumed(&run->paths, &run->plan, run->directory, run->next);
    }
    if (result == NK_MEMSTICK_COLLISION_COPIED)
        result = move_copy_groups(&run->paths, &run->plan, run->directory, run->hash, max_groups,
                                  &run->next);
    if (result == NK_MEMSTICK_COLLISION_COPIED && run->next == run->plan.unit_count) {
        result = move_run_sources(run);
        *complete = result == NK_MEMSTICK_COLLISION_COPIED;
    }
    run->verified = result == NK_MEMSTICK_COLLISION_COPIED;
    return result;
}

static bool move_verify_store(const char *directory, const NkMemstickSavePlan *plan,
                              const char *slot) {
    const NkMemstickPlanInput input = {"", NULL};
    PlanCandidates found = {0};
    PlanWalk walk = {&input, "", NULL, 0u, &found, true, false, NULL};
    bool ok = plan_scan_units(&walk, directory, "");
    if (ok && found.count > 1u)
        qsort(found.items, found.count, sizeof(*found.items), plan_candidate_order);
    size_t seen = 0u;
    for (size_t i = 0; ok && i < plan->unit_count; ++i) {
        const NkMemstickPlanUnit *expected = &plan->units[i];
        if (slot ? strcmp(slot, expected->slot) != 0
                 : expected->decision != NK_MEMSTICK_PLAN_STAGE) continue;
        if (seen == found.count) {
            ok = false;
            break;
        }
        const NkMemstickPlanUnit *actual = &found.items[seen++].unit;
        ok = plan_unit_path_order(expected, actual) == 0 && expected->kind == actual->kind &&
             !memcmp(expected->digest, actual->digest, sizeof(expected->digest));
    }
    free(found.items);
    return ok && seen == found.count;
}

static bool move_write_once(const char *directory, const char *path, const LayoutText *expected) {
    unsigned char *bytes;
    size_t length;
    NkMemstickCollisionResult read = move_read(path, NK_MEMSTICK_LAYOUT_MAX_BYTES, &bytes, &length);
    bool ok = false;
    if (read == NK_MEMSTICK_COLLISION_JOURNAL_MISSING)
        ok = move_write(directory, path, expected, false, true) == NK_MEMSTICK_COLLISION_COPIED;
    else if (read == NK_MEMSTICK_COLLISION_COPIED)
        ok = move_same_text(expected, bytes, length) && nk_platform_sync_dir(directory);
    free(bytes);
    return ok;
}

/* Whether the record at `path` is `expected` with another plan's hash: a whole record of the same
   slot, which differs in its 64 hex digits only. */
static bool move_is_older_record(const char *path, const LayoutText *expected) {
    static const char end[] = "\"}\n";
    const size_t tail = sizeof(end) - 1u, digits = 64u;
    unsigned char *bytes;
    size_t length;
    bool ok = move_read(path, NK_MEMSTICK_LAYOUT_MAX_BYTES, &bytes, &length) ==
                  NK_MEMSTICK_COLLISION_COPIED &&
              !expected->failed && length == expected->length && length > digits + tail &&
              !move_same_text(expected, bytes, length);
    if (ok) {
        const size_t head = length - digits - tail;
        ok = !memcmp(bytes, expected->bytes, head) && !memcmp(bytes + head + digits, end, tail);
        for (size_t i = head; ok && i < head + digits; ++i)
            ok = (bytes[i] >= '0' && bytes[i] <= '9') || (bytes[i] >= 'a' && bytes[i] <= 'f');
    }
    free(bytes);
    return ok;
}

static bool move_record_sources(const NkMemstickPaths *paths, const NkMemstickSavePlan *plan,
                                const char *hash, NkMemstickLayout *layout) {
    for (size_t i = 0; i < plan->source_count; ++i) {
        const NkMemstickPlanSource *source = &plan->sources[i];
        if (source->status != NK_MEMSTICK_PLAN_SOURCE_READABLE) continue;
        char file[NK_MAX_PATH], relative[NK_MAX_PATH], output[NK_MAX_PATH];
        int n = snprintf(file, sizeof(file), "%s.json", source->slot);
        int r = snprintf(relative, sizeof(relative), "%s%s", MIGRATION_PREFIX, file);
        if (n <= 0 || (size_t)n >= sizeof(file) || r <= 0 || (size_t)r >= sizeof(relative) ||
            !layout_join(paths->migration, file, output)) return false;
        LayoutText text = {0};
        text_literal(&text, "{\"schema_version\":1,\"slot\":");
        text_string(&text, source->slot);
        text_literal(&text, ",\"plan_sha256\":");
        text_string(&text, hash);
        text_literal(&text, "}\n");
        bool written = move_write_once(paths->migration, output, &text);
        /* An earlier move that was cleared by hand (docs/FAILURE_CODES.md,
           MIGRATION_DESTINATION_CONFLICT) left its record here. The stick is in place and
           verified for this plan, so that record names nothing any more. */
        if (!written && move_is_older_record(output, &text))
            written = move_write(paths->migration, output, &text, true, true) ==
                      NK_MEMSTICK_COLLISION_COPIED;
        free(text.bytes);
        if (!written || nk_memstick_layout_put_source(layout, source->slot,
                         NK_MEMSTICK_SOURCE_MOVED, relative, NULL, NULL, 0u) != NK_MEMSTICK_LAYOUT_OK)
            return false;
    }
    for (size_t i = 0; i < layout->source_count; ++i) {
        if (layout->sources[i].status == NK_MEMSTICK_SOURCE_PENDING) return false;
    }
    return true;
}

static bool move_recover_promoted(const NkMemstickPaths *paths, const NkMemstickSavePlan *plan,
                                   const char *marker, const char *hash) {
    size_t sealed;
    if (!nk_platform_path_missing(paths->staging) || nk_platform_path_missing(marker) ||
        move_read_progress(marker, hash, plan, &sealed) != NK_MEMSTICK_COLLISION_COPIED ||
        sealed != plan->unit_count || !move_verify_store(paths->stick, plan, NULL)) return false;
    for (size_t i = 0; i < plan->unit_count; ++i) {
        const NkMemstickPlanUnit *unit = &plan->units[i];
        if (unit->decision == NK_MEMSTICK_PLAN_KEEP && !move_matches_output(paths, unit)) return false;
    }
    return nk_platform_sync_dir(paths->saves);
}

/* move_match_inventory_with_stick stops at the first folder that differs, so a changed one can
   hide one that can't be read. */
static bool move_sources_readable(const NkMemstickPaths *paths, const NkMemstickSavePlan *plan) {
    NkMemstickSavePlan current;
    if (!move_rescan(paths, plan, &current)) return false;
    bool readable = true;
    for (size_t i = 0; readable && i < current.source_count; ++i)
        readable = current.sources[i].status != NK_MEMSTICK_PLAN_SOURCE_UNREADABLE;
    nk_memstick_save_plan_free(&current);
    return readable;
}

static bool move_promote(const NkMemstickPaths *paths, const NkMemstickSavePlan *plan,
                          const char *directory, const char *hash, NkMemstickLayout *layout,
                          char *err, size_t err_size) {
    char marker[NK_MAX_PATH];
    if (!layout_join(directory, SAVEDATA_MOVE_PROMOTION, marker)) return false;
    if (!nk_platform_path_missing(paths->stick)) {
        if (!move_recover_promoted(paths, plan, marker, hash)) {
            layout_error(err, err_size, "MIGRATION_DESTINATION_CONFLICT");
            return false;
        }
        /* A stop after the rename, and the stick is whole. An old folder that changed since is an
           older player's later save, as after a finished move: Bring In offers it. Refusing here
           left no way on, since the stick is in place (#5572). */
        NkMemstickCollisionResult inventory = move_match_inventory_with_stick(paths, plan, true);
        if (inventory != NK_MEMSTICK_COLLISION_COPIED &&
            (inventory != NK_MEMSTICK_COLLISION_SOURCE_CHANGING ||
             !move_sources_readable(paths, plan))) {
            layout_error(err, err_size, "MIGRATION_SOURCE_UNREADABLE");
            return false;
        }
    } else {
        bool complete = false;
        NkMemstickCollisionResult result = move_resume_plan(paths, plan, directory, hash,
                                                            0u, &complete);
        if (result != NK_MEMSTICK_COLLISION_COPIED || !complete) {
            const char *name = result == NK_MEMSTICK_COLLISION_SOURCE_UNREADABLE
                ? "MIGRATION_SOURCE_UNREADABLE" : result == NK_MEMSTICK_COLLISION_SOURCE_CHANGING
                ? "MIGRATION_SOURCE_CHANGING" : result == NK_MEMSTICK_COLLISION_DESTINATION_CONFLICT
                ? "MIGRATION_DESTINATION_CONFLICT" : result == NK_MEMSTICK_COLLISION_JOURNAL_DAMAGED
                ? "MIGRATION_JOURNAL_DAMAGED" : result == NK_MEMSTICK_COLLISION_PATH_TOO_LONG
                ? "MIGRATION_PATH_TOO_LONG" : "MIGRATION_COPY_INCOMPLETE";
            layout_error(err, err_size, "%s", name);
            return false;
        }
        if (!unit_ensure_layout_directory(paths->saves, paths->staging) ||
            !move_verify_store(paths->staging, plan, NULL)) {
            layout_error(err, err_size, "MIGRATION_COPY_MISMATCH");
            return false;
        }
        LayoutText sealed = move_format_progress(hash, plan->unit_count);
        bool written = move_write_once(directory, marker, &sealed);
        free(sealed.bytes);
        if (!written || nk_rename_wait_utf8(paths->staging, paths->stick) != 0 ||
            !nk_platform_sync_dir(paths->saves)) {
            layout_error(err, err_size, "MIGRATION_PROMOTION_IO");
            return false;
        }
    }
    if (!move_record_sources(paths, plan, hash, layout)) {
        layout_error(err, err_size, "MIGRATION_SOURCE_RECORD_IO");
        return false;
    }
    layout->state = NK_MEMSTICK_STATE_READY;
    return layout_write(paths->saves, layout, true, err, err_size) == NK_MEMSTICK_LAYOUT_OK;
}

static bool move_preflight_space(const NkMemstickPaths *paths, const NkMemstickSavePlan *plan,
                                  char *err, size_t err_size) {
    uint64_t free_bytes;
    if (!nk_platform_available_disk_bytes(paths->saves, &free_bytes)) {
        layout_error(err, err_size, "MIGRATION_SPACE_UNREADABLE");
        return false;
    }
    for (size_t i = 0; i < plan->unit_count; ++i) {
        const NkMemstickPlanUnit *unit = &plan->units[i];
        if (unit->decision == NK_MEMSTICK_PLAN_DEDUPLICATE) continue;
        char source[NK_MAX_PATH];
        uint64_t required;
        NkTreeTally tally;
        bool readable;
        /* The copy writes every name of a hard-linked file as a file of its own. */
        memset(&tally, 0, sizeof(tally));
        readable = plan_unit_source(paths, unit, source) &&
                   nk_platform_tree_tally(&tally, source, NULL, 0u);
        required = tally.name_bytes;
        nk_platform_tree_tally_free(&tally);
        if (!readable) {
            layout_error(err, err_size, "MIGRATION_SOURCE_UNREADABLE");
            return false;
        }
        if (required > free_bytes) {
            layout_error(err, err_size, "MIGRATION_NO_SPACE");
            return false;
        }
        free_bytes -= required;
    }
    return true;
}

/* ---- What isn't the unfinished move's own (#5944) ---- */

#define SET_ASIDE_NAME_MAX 96u
static bool set_aside_new_folder(const NkMemstickPaths *paths, char folder[SET_ASIDE_NAME_MAX],
                                 char directory[NK_MAX_PATH]);

typedef struct {
    const NkMemstickPaths *paths;
    const NkMemstickSavePlan *plan;
    char aside[NK_MAX_PATH]; /* the set-aside folder, "" until something goes there */
} MoveTidy;

/* Rename <saves>/<relative>/<name> to the same place in this call's set-aside folder. Nothing is
   ever deleted or replaced. An entry that can't be renamed stays, and the check of the whole copy
   then refuses it by name, as before. */
static void tidy_set_aside(MoveTidy *tidy, const char *relative, const char *name) {
    char folder[SET_ASIDE_NAME_MAX], from[NK_MAX_PATH], to[NK_MAX_PATH], source[NK_MAX_PATH],
        target[NK_MAX_PATH];
    if (!tidy->aside[0] && (!set_aside_new_folder(tidy->paths, folder, tidy->aside) ||
                            !unit_ensure_layout_directory(tidy->paths->migration, tidy->aside))) {
        tidy->aside[0] = '\0';
        return;
    }
    if (!layout_join(tidy->paths->saves, relative, from) || !layout_join(from, name, source) ||
        !layout_join(tidy->aside, relative, to) || !layout_join(to, name, target) ||
        !nk_platform_mkdir_p_private(to) ||
        nk_rename_noreplace_locked_utf8(source, target) != 0) return;
    (void)nk_platform_sync_dir(to);
    (void)nk_platform_sync_dir(from);
}

static const UnitEntry *tidy_find_entry(const UnitEntries *entries, const char *name) {
    const UnitEntry key = {(char *)name, false, false};
    return entries->count ? bsearch(&key, entries->items, entries->count, sizeof(*entries->items),
                                    unit_compare_entries) : NULL;
}

/* The entries of a copied save, at <saves>/<relative>, that its old folder doesn't have. Only
   names are compared: a file both have stays, whatever its bytes, for the copy's own check.
   True when there is one; with `apply` they are set aside. */
static bool tidy_copy_strays(MoveTidy *tidy, const char *relative, const char *old, bool apply) {
    UnitEntries copied = {0}, planned = {0};
    char folder[NK_MAX_PATH], below[NK_MAX_PATH], old_below[NK_MAX_PATH];
    bool found = false;
    if (layout_join(tidy->paths->saves, relative, folder) && unit_read_entries(folder, &copied) &&
        unit_read_entries(old, &planned)) {
        for (size_t i = 0; i < copied.count; ++i) {
            const UnitEntry *entry = &copied.items[i];
            const UnitEntry *own = tidy_find_entry(&planned, entry->name);
            if (!own) {
                found = true;
                if (apply) tidy_set_aside(tidy, relative, entry->name);
            } else if (entry->is_dir && own->is_dir && layout_join(relative, entry->name, below) &&
                       layout_join(old, own->name, old_below) &&
                       tidy_copy_strays(tidy, below, old_below, apply)) {
                found = true;
            }
        }
    }
    unit_free_entries(&planned);
    unit_free_entries(&copied);
    return found;
}

/* The copy of one save, at <saves>/<relative>. Its old folder says what belongs to it, so that
   folder must still be what was planned; otherwise nothing is touched. */
static void tidy_copy(MoveTidy *tidy, const NkMemstickPlanUnit *unit, const char *relative) {
    char old[NK_MAX_PATH];
    if (unit->kind == NK_MEMSTICK_UNIT_TREE && plan_unit_source(tidy->paths, unit, old) &&
        tidy_copy_strays(tidy, relative, old, false) &&
        plan_source_matches(tidy->paths, unit, old))
        (void)tidy_copy_strays(tidy, relative, old, true);
}

/* The plan's row on the stick at <parent>/<name>, or NULL. */
static const NkMemstickPlanUnit *tidy_staged_unit(const NkMemstickSavePlan *plan,
                                                  const char *parent, const char *name) {
    size_t low = 0u, high = plan->unit_count;
    while (low < high) {
        size_t mid = low + (high - low) / 2u;
        const NkMemstickPlanUnit *unit = &plan->units[mid];
        int order = ascii_compare_ignoring_case(unit->parent, parent);
        if (!order) order = ascii_compare_ignoring_case(unit->name, name);
        if (order < 0) low = mid + 1u;
        else high = mid;
    }
    const NkMemstickPlanUnit *unit = low < plan->unit_count ? &plan->units[low] : NULL;
    return unit && ascii_equal_ignoring_case(unit->parent, parent) &&
                   ascii_equal_ignoring_case(unit->name, name) &&
                   unit->decision == NK_MEMSTICK_PLAN_STAGE ? unit : NULL;
}

/* The folder `relative` below <saves>, inside Memory Stick.moving, walked as plan_scan_units walks
   it. `parent` is the same folder as the plan names it, with '/' on every system. */
static void tidy_staging(MoveTidy *tidy, const char *relative, const char *parent) {
    char folder[NK_MAX_PATH], below[NK_MAX_PATH], child[NK_MAX_PATH];
    if (!layout_join(tidy->paths->saves, relative, folder)) return;
    const bool units = ascii_equal_ignoring_case(parent, "PSP/SAVEDATA") ||
                       ascii_equal_ignoring_case(parent, "PSP/GAME");
    UnitEntries entries = {0};
    if (unit_read_entries(folder, &entries)) {
        for (size_t i = 0; i < entries.count; ++i) {
            const UnitEntry *entry = &entries.items[i];
            const bool named = layout_join(relative, entry->name, below);
            if (entry->is_dir && !units) {
                int n = snprintf(child, sizeof(child), "%s%s%s", parent, parent[0] ? "/" : "",
                                 entry->name);
                if (named && n > 0 && (size_t)n < sizeof(child)) tidy_staging(tidy, below, child);
                continue;
            }
            const NkMemstickPlanUnit *unit = tidy_staged_unit(tidy->plan, parent, entry->name);
            if (!unit) tidy_set_aside(tidy, relative, entry->name);
            else if (entry->is_dir && named)
                tidy_copy(tidy, unit, below);
        }
    }
    unit_free_entries(&entries);
}

/* Whether `path` holds nothing but the start, or all, of what `whole` holds. */
static bool tidy_file_starts(const char *path, const char *whole) {
    FILE *part = nk_platform_open_regular_file(path), *full = nk_platform_open_regular_file(whole);
    bool ok = part && full;
    while (ok) {
        unsigned char a[8192], b[8192];
        size_t count = fread(a, 1u, sizeof(a), part);
        ok = !ferror(part) && fread(b, 1u, count, full) == count && !memcmp(a, b, count);
        if (count < sizeof(a)) break;
    }
    if (part) (void)fclose(part);
    if (full) (void)fclose(full);
    return ok;
}

static bool tidy_tree_starts(const char *path, const char *whole) {
    UnitEntries part = {0}, full = {0};
    bool ok = unit_read_entries(path, &part) && unit_read_entries(whole, &full);
    for (size_t i = 0; ok && i < part.count; ++i) {
        const UnitEntry *entry = &part.items[i], *own = tidy_find_entry(&full, entry->name);
        char a[NK_MAX_PATH], b[NK_MAX_PATH];
        ok = own && own->is_dir == entry->is_dir && layout_join(path, entry->name, a) &&
             layout_join(whole, own->name, b) &&
             (entry->is_dir ? tidy_tree_starts(a, b) : tidy_file_starts(a, b));
    }
    unit_free_entries(&full);
    unit_free_entries(&part);
    return ok;
}

/* Whether everything in the leftover copy folder is still in one old folder of the plan. */
static bool tidy_leftover_is_copy(const MoveTidy *tidy, const char *leftover) {
    char contents[NK_MAX_PATH], old[NK_MAX_PATH];
    UnitEntries entries = {0};
    const bool file = unit_read_entries(leftover, &entries) && entries.count == 1u &&
                      !entries.items[0].is_dir && !strcmp(entries.items[0].name, "contents") &&
                      layout_join(leftover, "contents", contents);
    unit_free_entries(&entries);
    for (size_t i = 0; i < tidy->plan->unit_count; ++i) {
        const NkMemstickPlanUnit *unit = &tidy->plan->units[i];
        const bool tree = unit->kind == NK_MEMSTICK_UNIT_TREE;
        if ((tree || file) && plan_unit_source(tidy->paths, unit, old) &&
            (tree ? tidy_tree_starts(leftover, old) : tidy_file_starts(contents, old))) return true;
    }
    return false;
}

/* The unit- folders a copy that was cut off (unit_publish) left behind. The stick lock is held, so
   no copy uses them. One is deleted only when all it holds is still in an old folder; any other
   stays, since it could be the last copy of something. */
static void tidy_leftovers(const MoveTidy *tidy) {
    UnitEntries entries = {0};
    bool removed = false;
    if (unit_read_entries(tidy->paths->migration, &entries)) {
        for (size_t i = 0; i < entries.count; ++i) {
            const UnitEntry *entry = &entries.items[i];
            char leftover[NK_MAX_PATH];
            if (!entry->is_dir || strlen(entry->name) != sizeof(UNIT_SCRATCH_NAME_SHAPE) - 1u ||
                strncmp(entry->name, "unit-", 5u) != 0 ||
                strspn(entry->name + 5u, "0123456789abcdef") != 16u ||
                !layout_join(tidy->paths->migration, entry->name, leftover)) continue;
            removed = nk_platform_remove_empty_dir(leftover) ||
                      (tidy_leftover_is_copy(tidy, leftover) &&
                       nk_platform_remove_tree(leftover, NULL)) || removed;
        }
    }
    unit_free_entries(&entries);
    if (removed) (void)nk_platform_sync_dir(tidy->paths->migration);
}

/* Before an unfinished move goes on, with the stick lock held: a file or folder that came into
   its copies from elsewhere (a file manager's desktop.ini, .DS_Store or .directory) is set aside,
   and what a cut-off copy left behind is cleared. What the plan names is never touched. */
static void move_tidy(const NkMemstickPaths *paths, const NkMemstickSavePlan *plan) {
    MoveTidy tidy = {paths, plan, ""};
    tidy_staging(&tidy, NK_MEMSTICK_STAGING_NAME, "");
    for (size_t i = 0; i < plan->unit_count; ++i) {
        const NkMemstickPlanUnit *unit = &plan->units[i];
        char output[NK_MAX_PATH];
        if (unit->decision == NK_MEMSTICK_PLAN_KEEP && move_output_path(paths, unit, output) &&
            !nk_platform_path_missing(output))
            tidy_copy(&tidy, unit, output + strlen(paths->saves) + 1u);
    }
    tidy_leftovers(&tidy);
}

static NkMemstickSharedResult shared_prepare(const char *saves_root,
                                             const NkMemstickSavePlan *initial,
                                             const char *written_by, bool promote,
                                             char *err, size_t err_size) {
    char saves[NK_MAX_PATH];
    NkMemstickPaths paths;
    if (err && err_size) err[0] = '\0';
    if (!nk_platform_real_path(saves_root, saves, sizeof(saves)) ||
        !nk_memstick_layout_paths(saves, &paths)) {
        layout_error(err, err_size, "SAVES_LAYOUT_IO");
        return NK_MEMSTICK_SHARED_REFUSED;
    }
    NkMemstickLayout layout;
    NkMemstickLayoutResult read = nk_memstick_layout_read(saves, &layout, err, err_size);
    if (read != NK_MEMSTICK_LAYOUT_OK && read != NK_MEMSTICK_LAYOUT_ABSENT)
        return NK_MEMSTICK_SHARED_REFUSED;
    /* An absent record is not a refusal here: drop the reader's note about it so
       a later refusal is never reported under that name. */
    if (err && err_size) err[0] = '\0';
    NkMemstickSharedResult result = NK_MEMSTICK_SHARED_REFUSED;
    if (read == NK_MEMSTICK_LAYOUT_OK && layout.state == NK_MEMSTICK_STATE_READY) {
        if (unit_plain_directory(paths.stick)) result = NK_MEMSTICK_SHARED_READY;
        else layout_error(err, err_size, "SAVES_LAYOUT_DAMAGED");
        nk_memstick_layout_free(&layout);
        return result;
    }
    /* A set-aside stopped part way is finished before anything reads the journal: its copies
       may already be gone, and only finishing it lets the move be planned again. */
    if (read == NK_MEMSTICK_LAYOUT_OK && nk_memstick_savedata_move_set_aside_pending(saves) &&
        nk_memstick_savedata_move_set_aside(saves, NULL, 0u, err, err_size) !=
            NK_MEMSTICK_LAYOUT_OK) {
        nk_memstick_layout_free(&layout);
        return NK_MEMSTICK_SHARED_REFUSED;
    }

    NkMemstickSavePlan plan = {0};
    char directory[NK_MAX_PATH], hash[65];
    NkMemstickCollisionResult journal = move_load_plan(&paths, directory, &plan, hash);
    if (journal == NK_MEMSTICK_COLLISION_JOURNAL_MISSING) {
        if (!nk_platform_path_missing(paths.stick) || !nk_platform_path_missing(paths.staging)) {
            layout_error(err, err_size, "MIGRATION_DESTINATION_CONFLICT");
        } else if (!initial) {
            result = NK_MEMSTICK_SHARED_NEEDS_PLAN;
        } else if (!initial->complete_legacy_scope || !move_plan_valid(initial)) {
            layout_error(err, err_size, "SAVES_NOT_MOVED: MIGRATION_SOURCE_UNREADABLE");
        } else {
            if (!move_preflight_space(&paths, initial, err, err_size)) goto done;
            /* Named before the first record is written, so a saves folder too deep for this
               move leaves nothing behind. nk_memstick_savedata_move_begin checks again. */
            NkMemstickCollisionResult fit = move_check_lengths(&paths, initial);
            if (fit != NK_MEMSTICK_COLLISION_COPIED) {
                layout_error(err, err_size, "SAVES_NOT_MOVED: %s",
                             fit == NK_MEMSTICK_COLLISION_PATH_TOO_LONG
                                 ? "MIGRATION_PATH_TOO_LONG"
                             : fit == NK_MEMSTICK_COLLISION_SOURCE_CHANGING
                                 ? "MIGRATION_SOURCE_CHANGING" : "MIGRATION_SOURCE_UNREADABLE");
                goto done;
            }
            if (read == NK_MEMSTICK_LAYOUT_ABSENT) {
                if (!written_by ||
                    !nk_memstick_layout_init(&layout, NK_MEMSTICK_STATE_MOVING, written_by)) {
                    layout_error(err, err_size, "SAVES_LAYOUT_INVALID: written_by");
                    goto done;
                }
                if (layout_write(saves, &layout, true, err, err_size) != NK_MEMSTICK_LAYOUT_OK)
                    goto done;
            }
            journal = nk_memstick_savedata_move_begin(saves, initial);
            if (journal == NK_MEMSTICK_COLLISION_COPIED)
                journal = move_load_plan(&paths, directory, &plan, hash);
            if (journal != NK_MEMSTICK_COLLISION_COPIED) {
                /* The caller's plan was made before this call: name a folder that changed
                   since, or can no longer be read, as that and not as a write failure. */
                layout_error(err, err_size, "SAVES_NOT_MOVED: %s",
                             journal == NK_MEMSTICK_COLLISION_SOURCE_CHANGING
                                 ? "MIGRATION_SOURCE_CHANGING"
                             : journal == NK_MEMSTICK_COLLISION_SOURCE_UNREADABLE
                                 ? "MIGRATION_SOURCE_UNREADABLE"
                             : journal == NK_MEMSTICK_COLLISION_JOURNAL_DAMAGED
                                 ? "MIGRATION_JOURNAL_DAMAGED"
                             : journal == NK_MEMSTICK_COLLISION_PATH_TOO_LONG
                                 ? "MIGRATION_PATH_TOO_LONG" : "MIGRATION_PLAN_IO");
            }
        }
    }
    if (journal == NK_MEMSTICK_COLLISION_COPIED) {
        const bool usable = layout.schema_version == NK_MEMSTICK_LAYOUT_SCHEMA_VERSION &&
                            plan.complete_legacy_scope;
        if (usable) move_tidy(&paths, &plan);
        if (!usable)
            layout_error(err, err_size, "MIGRATION_JOURNAL_DAMAGED");
        else if (!promote && nk_platform_path_missing(paths.stick))
            result = NK_MEMSTICK_SHARED_MOVING;
        else if (move_promote(&paths, &plan, directory, hash, &layout, err, err_size))
            result = NK_MEMSTICK_SHARED_READY;
    } else if (result == NK_MEMSTICK_SHARED_REFUSED && (!err || !err_size || !err[0])) {
        if (journal == NK_MEMSTICK_COLLISION_PATH_TOO_LONG)
            layout_error(err, err_size, "SAVES_NOT_MOVED: MIGRATION_PATH_TOO_LONG");
        else if (journal == NK_MEMSTICK_COLLISION_IO)
            layout_error(err, err_size, "SAVES_NOT_MOVED: MIGRATION_PLAN_IO");
        else
            layout_error(err, err_size, "MIGRATION_JOURNAL_DAMAGED");
    }
done:
    nk_memstick_save_plan_free(&plan);
    nk_memstick_layout_free(&layout);
    return result;
}

NkMemstickSharedResult nk_memstick_prepare_shared(const char *saves_root,
                                                   const NkMemstickSavePlan *initial,
                                                   const char *written_by,
                                                   char *err, size_t err_size) {
    return shared_prepare(saves_root, initial, written_by, true, err, err_size);
}

NkMemstickSharedResult nk_memstick_open_shared(const char *saves_root,
                                                const NkMemstickSavePlan *initial,
                                                const char *written_by,
                                                char *err, size_t err_size) {
    return shared_prepare(saves_root, initial, written_by, false, err, err_size);
}

static void move_count_groups(const NkMemstickSavePlan *plan, size_t next, size_t *groups_done,
                              size_t *groups_total) {
    *groups_done = *groups_total = 0u;
    for (size_t i = 0; i < plan->unit_count; ++i) {
        if (plan->units[i].decision != NK_MEMSTICK_PLAN_STAGE) continue;
        ++*groups_total;
        if (i < next) ++*groups_done;
    }
}

void nk_memstick_savedata_move_run_progress(const NkMemstickMoveRun *run, size_t *groups_done,
                                            size_t *groups_total) {
    if (run && groups_done && groups_total)
        move_count_groups(&run->plan, run->next, groups_done, groups_total);
}

NkMemstickCollisionResult nk_memstick_savedata_move_progress(const char *saves_root,
                                                             size_t *groups_done,
                                                             size_t *groups_total) {
    if (!groups_done || !groups_total) return NK_MEMSTICK_COLLISION_INVALID;
    *groups_done = *groups_total = 0u;
    char saves[NK_MAX_PATH], directory[NK_MAX_PATH], hash[65];
    NkMemstickPaths paths;
    if (!saves_root || !nk_platform_real_path(saves_root, saves, sizeof(saves)) ||
        !nk_memstick_layout_paths(saves, &paths))
        return NK_MEMSTICK_COLLISION_LAYOUT_BLOCKED;
    NkMemstickSavePlan plan = {0};
    NkMemstickCollisionResult result = move_load_plan(&paths, directory, &plan, hash);
    size_t next = 0u;
    if (result == NK_MEMSTICK_COLLISION_COPIED)
        result = move_load_progress(directory, hash, &plan, &next);
    if (result == NK_MEMSTICK_COLLISION_COPIED)
        move_count_groups(&plan, next, groups_done, groups_total);
    nk_memstick_save_plan_free(&plan);
    return result;
}

NkMemstickLayoutResult nk_memstick_leave_out_sources(const char *saves_root,
                                                     const char *const *slots, size_t count,
                                                     const char *reason, const char *written_by,
                                                     char *err, size_t err_size) {
    if (err && err_size) err[0] = '\0';
    char saves[NK_MAX_PATH], journal[NK_MAX_PATH], frozen[NK_MAX_PATH];
    NkMemstickPaths paths;
    if (!saves_root || !nk_platform_real_path(saves_root, saves, sizeof(saves)) ||
        !nk_memstick_layout_paths(saves, &paths) ||
        !layout_join(paths.migration, SAVEDATA_MOVE_JOURNAL, journal) ||
        !layout_join(journal, SAVEDATA_MOVE_PLAN, frozen)) {
        layout_error(err, err_size, "SAVES_LAYOUT_IO");
        return NK_MEMSTICK_LAYOUT_IO;
    }
    if (!count || !slots || !reason || !reason_valid(reason)) {
        layout_error(err, err_size, "SAVES_LAYOUT_INVALID: no folder or no named reason");
        return NK_MEMSTICK_LAYOUT_INVALID;
    }
    /* The plan is frozen once plan.json exists: what it leaves out is decided. The folder alone is
       a first try that stopped before it could write the plan, on a full disk for one. */
    if (!nk_platform_path_missing(frozen) || !nk_platform_path_missing(paths.stick) ||
        !nk_platform_path_missing(paths.staging)) {
        layout_error(err, err_size, "SAVES_LAYOUT_INVALID: the first move has already begun");
        return NK_MEMSTICK_LAYOUT_INVALID;
    }
    NkMemstickLayout layout;
    NkMemstickLayoutResult result = nk_memstick_layout_read(saves, &layout, err, err_size);
    if (result == NK_MEMSTICK_LAYOUT_ABSENT) {
        if (err && err_size) err[0] = '\0';
        if (!written_by || !nk_memstick_layout_init(&layout, NK_MEMSTICK_STATE_MOVING, written_by)) {
            layout_error(err, err_size, "SAVES_LAYOUT_INVALID: written_by");
            return NK_MEMSTICK_LAYOUT_INVALID;
        }
        result = NK_MEMSTICK_LAYOUT_OK;
    } else if (result != NK_MEMSTICK_LAYOUT_OK) {
        return result;
    } else if (layout.state != NK_MEMSTICK_STATE_MOVING) {
        nk_memstick_layout_free(&layout);
        layout_error(err, err_size, "SAVES_LAYOUT_INVALID: the stick is already in place");
        return NK_MEMSTICK_LAYOUT_INVALID;
    }
    char directory[NK_MAX_PATH], file[NK_MAX_PATH], relative[NK_MAX_PATH];
    for (size_t i = 0; result == NK_MEMSTICK_LAYOUT_OK && i < count; ++i) {
        if (!slots[i] || !slot_valid(slots[i]) ||
            !leave_record_paths(&paths, slots[i], directory, file, relative)) {
            layout_error(err, err_size, "SAVES_LAYOUT_INVALID: a folder name the record cannot hold");
            result = NK_MEMSTICK_LAYOUT_INVALID;
            break;
        }
        LayoutText text = leave_record_text(saves, slots[i]);
        bool written = !text.failed &&
                       unit_ensure_layout_directory(saves, paths.migration) &&
                       unit_ensure_layout_directory(paths.migration, directory) &&
                       move_write(directory, file, &text, true, true) == NK_MEMSTICK_COLLISION_COPIED;
        free(text.bytes);
        if (!written) {
            layout_error(err, err_size, "SAVES_LAYOUT_IO: the left-out folder's record");
            result = NK_MEMSTICK_LAYOUT_IO;
            break;
        }
        result = nk_memstick_layout_put_source(&layout, slots[i], NK_MEMSTICK_SOURCE_LEFT_BY_CHOICE,
                                               relative, reason, err, err_size);
    }
    if (result == NK_MEMSTICK_LAYOUT_OK) result = layout_write(saves, &layout, true, err, err_size);
    nk_memstick_layout_free(&layout);
    return result;
}

/* ---- An unfinished first move set aside, and what the finished one kept (#2744) ---- */

/* `now` as YYYYMMDD-HHMMSS in UTC, with no call that shares state between threads. */
static void set_aside_stamp(char out[64]) {
    long long seconds = (long long)time(NULL);
    long long days = seconds / 86400, rest = seconds % 86400;
    if (rest < 0) {
        rest += 86400;
        --days;
    }
    /* Civil date from days since 1970-01-01 (proleptic Gregorian). */
    long long z = days + 719468;
    long long era = (z >= 0 ? z : z - 146096) / 146097;
    long long doe = z - era * 146097;
    long long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long long doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    long long mp = (5 * doy + 2) / 153;
    long long day = doy - (153 * mp + 2) / 5 + 1;
    long long month = mp < 10 ? mp + 3 : mp - 9;
    long long year = yoe + era * 400 + (month <= 2);
    /* Each field is bounded first, so the stamp always fits its 16 bytes (YYYYMMDD-HHMMSS). */
    if (year < 0) year = 0;
    if (year > 9999) year = 9999;
    unsigned fields[6] = {(unsigned)year, (unsigned)month, (unsigned)day,
                          (unsigned)(rest / 3600), (unsigned)(rest / 60 % 60),
                          (unsigned)(rest % 60)};
    int written = snprintf(out, 64u, "%04u%02u%02u-%02u%02u%02u", fields[0] % 10000u,
                           fields[1] % 100u, fields[2] % 100u, fields[3] % 100u,
                           fields[4] % 100u, fields[5] % 100u);
    if (written < 0) out[0] = '\0';
}

/* A name and path for a new set-aside folder that no other one has. The folder isn't made. */
static bool set_aside_new_folder(const NkMemstickPaths *paths, char folder[SET_ASIDE_NAME_MAX],
                                 char directory[NK_MAX_PATH]) {
    char stamp[64];
    set_aside_stamp(stamp);
    for (unsigned n = 1u; n < 100u; ++n) {
        int written = n == 1u
            ? snprintf(folder, SET_ASIDE_NAME_MAX, "set-aside-%s", stamp)
            : snprintf(folder, SET_ASIDE_NAME_MAX, "set-aside-%s-%u", stamp, n);
        if (written > 0 && (size_t)written < SET_ASIDE_NAME_MAX &&
            layout_join(paths->migration, folder, directory) &&
            nk_platform_path_missing(directory)) return true;
    }
    folder[0] = '\0';
    return false;
}

/* The marker of a set-aside under way: the set-aside folder's name and a newline. */
#define SET_ASIDE_MARKER "set-aside.pending"

#if defined(NK_SAVES_TEST_SEAMS)
static int s_test_set_aside_stop = -1;
void nk_memstick_test_stop_set_aside_after(int renames) { s_test_set_aside_stop = renames; }
#endif

/* A set-aside stopped here in a test build, as a process ended at this point would leave it. */
static bool set_aside_test_stop(size_t renamed) {
#if defined(NK_SAVES_TEST_SEAMS)
    if (s_test_set_aside_stop >= 0 && (size_t)s_test_set_aside_stop == renamed) {
        s_test_set_aside_stop = -1;
        return true;
    }
#else
    (void)renamed;
#endif
    return false;
}

/* The folder a set-aside under way named, from its marker: "" when there is no marker. False
   when the marker cannot be read or names no set-aside folder (set-aside-<digits and dashes>). */
static bool set_aside_pending_folder(const char *marker, char folder[SET_ASIDE_NAME_MAX]) {
    folder[0] = '\0';
    if (nk_platform_path_missing(marker)) return true;
    unsigned char *bytes;
    size_t length;
    bool ok = move_read(marker, SET_ASIDE_NAME_MAX, &bytes, &length) ==
                  NK_MEMSTICK_COLLISION_COPIED &&
              length > 11u && length < SET_ASIDE_NAME_MAX && bytes[length - 1u] == '\n' &&
              memcmp(bytes, "set-aside-", 10u) == 0;
    for (size_t i = 10u; ok && i + 1u < length; ++i)
        ok = (bytes[i] >= '0' && bytes[i] <= '9') || bytes[i] == '-';
    if (ok) {
        memcpy(folder, bytes, length - 1u);
        folder[length - 1u] = '\0';
    }
    free(bytes);
    return ok;
}

bool nk_memstick_savedata_move_set_aside_pending(const char *saves_root) {
    char saves[NK_MAX_PATH], marker[NK_MAX_PATH];
    NkMemstickPaths paths;
    return saves_root && nk_platform_real_path(saves_root, saves, sizeof(saves)) &&
           nk_memstick_layout_paths(saves, &paths) &&
           layout_join(paths.migration, SET_ASIDE_MARKER, marker) &&
           !nk_platform_path_missing(marker);
}

NkMemstickLayoutResult nk_memstick_savedata_move_set_aside(const char *saves_root, char *name,
                                                           size_t name_size, char *err,
                                                           size_t err_size) {
    if (err && err_size) err[0] = '\0';
    if (name && name_size) name[0] = '\0';
    char saves[NK_MAX_PATH], journal[NK_MAX_PATH], marker[NK_MAX_PATH];
    NkMemstickPaths paths;
    if (!saves_root || !nk_platform_real_path(saves_root, saves, sizeof(saves)) ||
        !nk_memstick_layout_paths(saves, &paths) ||
        !layout_join(paths.migration, SAVEDATA_MOVE_JOURNAL, journal) ||
        !layout_join(paths.migration, SET_ASIDE_MARKER, marker)) {
        layout_error(err, err_size, "SAVES_LAYOUT_IO");
        return NK_MEMSTICK_LAYOUT_IO;
    }
    NkMemstickLayout layout;
    NkMemstickLayoutResult result = nk_memstick_layout_read(saves, &layout, err, err_size);
    if (result != NK_MEMSTICK_LAYOUT_OK) return result;
    const bool moving = layout.state == NK_MEMSTICK_STATE_MOVING;
    nk_memstick_layout_free(&layout);
    /* After promotion the stick is the saves, not a copy of them. */
    if (!moving || !nk_platform_path_missing(paths.stick)) {
        layout_error(err, err_size, "SAVES_LAYOUT_INVALID: the stick is already in place");
        return NK_MEMSTICK_LAYOUT_INVALID;
    }
    /* The staged stick and the kept copies first and the journal last, and never a staged stick
       with no journal. The marker, written before the first rename and removed after the last,
       makes the renames one step: a stop between them leaves the marker, and the next call
       finishes the same set-aside into the same folder. */
    const char *const from[] = {paths.staging, paths.kept_copies, journal};
    const char *const leaf[] = {NK_MEMSTICK_STAGING_NAME, NK_MEMSTICK_KEPT_COPIES_NAME,
                                SAVEDATA_MOVE_JOURNAL};
    char folder[SET_ASIDE_NAME_MAX], directory[NK_MAX_PATH] = "";
    if (!set_aside_pending_folder(marker, folder)) {
        layout_error(err, err_size, "MIGRATION_JOURNAL_DAMAGED: the unfinished set-aside");
        return NK_MEMSTICK_LAYOUT_DAMAGED;
    }
    if (!folder[0]) {
        bool any = false;
        for (size_t i = 0; i < sizeof(from) / sizeof(from[0]); ++i)
            any = any || !nk_platform_path_missing(from[i]);
        if (!any) return NK_MEMSTICK_LAYOUT_OK;
        if (!unit_ensure_layout_directory(saves, paths.migration)) {
            layout_error(err, err_size, "SAVES_LAYOUT_IO: the migration folder");
            return NK_MEMSTICK_LAYOUT_IO;
        }
        (void)set_aside_new_folder(&paths, folder, directory);
        LayoutText text = {0};
        if (folder[0]) {
            text_literal(&text, folder);
            text_literal(&text, "\n");
        }
        bool marked = folder[0] &&
                      move_write(paths.migration, marker, &text, false, true) ==
                          NK_MEMSTICK_COLLISION_COPIED;
        free(text.bytes);
        if (!marked) {
            layout_error(err, err_size, "SAVES_LAYOUT_IO: the set-aside folder");
            return NK_MEMSTICK_LAYOUT_IO;
        }
    }
    if (!layout_join(paths.migration, folder, directory) ||
        !unit_ensure_layout_directory(paths.migration, directory)) {
        layout_error(err, err_size, "SAVES_LAYOUT_IO: the set-aside folder");
        return NK_MEMSTICK_LAYOUT_IO;
    }
    size_t renamed = 0u;
    for (size_t i = 0; i < sizeof(from) / sizeof(from[0]); ++i) {
        if (nk_platform_path_missing(from[i])) continue;
        char target[NK_MAX_PATH];
        if (set_aside_test_stop(renamed) || !layout_join(directory, leaf[i], target) ||
            nk_rename_wait_utf8(from[i], target) != 0) {
            layout_error(err, err_size, "SAVES_LAYOUT_IO: the unfinished move could not be set "
                         "aside");
            return NK_MEMSTICK_LAYOUT_IO;
        }
        ++renamed;
    }
    if (set_aside_test_stop(renamed) || !nk_platform_sync_dir(directory) ||
        !nk_platform_sync_dir(paths.migration) || !nk_platform_sync_dir(saves) ||
        nk_remove_utf8(marker) != 0 || !nk_platform_sync_dir(paths.migration)) {
        layout_error(err, err_size, "SAVES_LAYOUT_IO: the set-aside folder");
        return NK_MEMSTICK_LAYOUT_IO;
    }
    if (name && name_size) snprintf(name, name_size, "%s", folder);
    return NK_MEMSTICK_LAYOUT_OK;
}

NkMemstickCollisionResult nk_memstick_savedata_move_rescan(const char *saves_root,
                                                           NkMemstickSavePlan *frozen,
                                                           NkMemstickSavePlan *now) {
    if (!frozen || !now) return NK_MEMSTICK_COLLISION_INVALID;
    memset(frozen, 0, sizeof(*frozen));
    memset(now, 0, sizeof(*now));
    char saves[NK_MAX_PATH], directory[NK_MAX_PATH], hash[65];
    NkMemstickPaths paths;
    if (!saves_root || !nk_platform_real_path(saves_root, saves, sizeof(saves)) ||
        !nk_memstick_layout_paths(saves, &paths))
        return NK_MEMSTICK_COLLISION_LAYOUT_BLOCKED;
    NkMemstickCollisionResult result = move_load_plan(&paths, directory, frozen, hash);
    if (result == NK_MEMSTICK_COLLISION_COPIED && !move_rescan(&paths, frozen, now)) {
        memset(now, 0, sizeof(*now));
        result = NK_MEMSTICK_COLLISION_IO;
    }
    if (result != NK_MEMSTICK_COLLISION_COPIED) nk_memstick_save_plan_free(frozen);
    return result;
}

/* Check the original again under a private name. A late change stays intact, even
   if a new folder now occupies the old name. */
static bool move_remove_old(const NkMemstickPaths *paths, const NkMemstickSavePlan *plan,
                            const char *slot) {
    char old[NK_MAX_PATH], folder[SET_ASIDE_NAME_MAX], aside[NK_MAX_PATH], saved[NK_MAX_PATH];
    if (!unit_directory(paths->saves, slot, false, old) ||
        !set_aside_new_folder(paths, folder, aside) || !layout_join(aside, slot, saved) ||
        nk_platform_mkdir_exclusive_private(aside) != 0 ||
        nk_rename_wait_utf8(old, saved) != 0) return false;
    if (!move_verify_store(saved, plan, slot)) {
        (void)nk_rename_wait_utf8(saved, old);
        return false;
    }
    return nk_platform_remove_tree(saved, NULL) && nk_platform_remove_empty_dir(aside) &&
           nk_platform_sync_dir(paths->saves) && nk_platform_sync_dir(paths->migration);
}

/* A row's bytes outside its old folder. Once a game has saved again they are only there, so
   they go to Kept copies first. A name taken there by other bytes refuses the removal. */
static bool move_keep_original(const NkMemstickPaths *paths, const NkMemstickPlanUnit *row,
                               NkMemstickPlanUnit copy) {
    char old[NK_MAX_PATH], parent[NK_MAX_PATH], source[NK_MAX_PATH];
    NkMemstickPaths ready = *paths;
    memcpy(ready.staging, paths->stick, sizeof(ready.staging));
    if (move_matches_output(&ready, &copy)) return true;
    copy.decision = NK_MEMSTICK_PLAN_KEEP;
    return move_matches_output(paths, &copy) ||
           (unit_directory(paths->saves, row->slot, false, old) &&
            unit_parent_path(old, row->parent, false, parent) &&
            unit_child_path(parent, row->name, row->kind == NK_MEMSTICK_UNIT_TREE, false, source) &&
            unit_publish_to_layout(paths, source, row->digest, row->slot, row->parent, row->name,
                                   row->kind, true) == NK_MEMSTICK_COLLISION_COPIED);
}

/* Check every old folder against the plan before the first one goes. */
static bool move_remove_verified(const NkMemstickPaths *paths, const NkMemstickLayout *layout,
                                 const NkMemstickSavePlan *plan) {
    for (size_t i = 0; i < plan->source_count; ++i) {
        const NkMemstickPlanSource *row = &plan->sources[i];
        if (row->status != NK_MEMSTICK_PLAN_SOURCE_READABLE) continue;
        const NkMemstickSource *source = nk_memstick_layout_find_source(layout, row->slot);
        char old[NK_MAX_PATH];
        if (!source || source->status != NK_MEMSTICK_SOURCE_MOVED ||
            !unit_directory(paths->saves, row->slot, false, old)) return false;
        if (!nk_platform_path_missing(old) && !move_verify_store(old, plan, row->slot)) return false;
    }
    for (size_t i = 0; i < plan->unit_count; ++i) {
        const NkMemstickPlanUnit *row = &plan->units[i];
        char old[NK_MAX_PATH];
        if (!layout_join(paths->saves, row->slot, old) ||
            (!nk_platform_path_missing(old) &&
             !move_keep_original(paths, row, plan->units[row->copy_of]))) return false;
    }
    for (size_t i = 0; i < plan->source_count; ++i) {
        const NkMemstickPlanSource *row = &plan->sources[i];
        char old[NK_MAX_PATH];
        if (row->status == NK_MEMSTICK_PLAN_SOURCE_READABLE &&
            (!layout_join(paths->saves, row->slot, old) ||
             (!nk_platform_path_missing(old) && !move_remove_old(paths, plan, row->slot))))
            return false;
    }
    return true;
}

static bool move_stage_choice(const NkMemstickPaths *paths, const NkMemstickPlanUnit *first,
                              NkMemstickPlanUnit choice, NkMemstickReplacement *swap) {
    char source[NK_MAX_PATH], parent[NK_MAX_PATH];
    choice.decision = NK_MEMSTICK_PLAN_KEEP;
    if (!move_output_path(paths, &choice, source) ||
        !unit_matches_kind(source, choice.digest, choice.kind) ||
        !unit_parent_path(paths->stick, first->parent, false, parent) ||
        !unit_child_path(parent, first->name, first->kind == NK_MEMSTICK_UNIT_TREE, false,
                         swap->live) || nk_platform_path_missing(swap->live)) return false;
    /* Keep the first version selectable too, even after the old folders go. */
    if (unit_matches_kind(swap->live, first->digest, first->kind) &&
        unit_publish_to_layout(paths, swap->live, first->digest, first->slot, first->parent,
                               first->name, first->kind, true) != NK_MEMSTICK_COLLISION_COPIED)
        return false;
    if (!move_scratch_directory(paths->migration, swap->scratch)) return false;
    if (layout_join(swap->scratch, "save", swap->copy) &&
        unit_publish(source, choice.digest, swap->scratch, "save", paths->migration,
                     choice.kind, NULL) == NK_MEMSTICK_COLLISION_COPIED) return true;
    (void)nk_platform_remove_tree(swap->scratch, NULL);
    return false;
}

static const char *move_read_error(NkMemstickCollisionResult result) {
    if (result == NK_MEMSTICK_COLLISION_JOURNAL_MISSING) return "MIGRATION_JOURNAL_MISSING";
    if (result == NK_MEMSTICK_COLLISION_JOURNAL_DAMAGED) return "MIGRATION_JOURNAL_DAMAGED";
    return "MIGRATION_PLAN_IO";
}

bool nk_memstick_review_move(const NkMemstickPaths *paths, NkMemstickMoveReview *review,
                             bool remove_old, NkMemstickReplacement *swap) {
    NkMemstickLayout layout;
    review->error_code = NULL;
    NkMemstickLayoutResult read = nk_memstick_layout_read(paths->saves, &layout, NULL, 0u);
    if (read != NK_MEMSTICK_LAYOUT_OK) {
        review->error_code = nk_memstick_layout_result_code(read);
        return false;
    }
    NkMemstickSavePlan plan = {0};
    NkMemstickMoveReview now = {0};
    char directory[NK_MAX_PATH], marker[NK_MAX_PATH];
    size_t sealed;
    bool ok = false;
    if (layout.state != NK_MEMSTICK_STATE_READY || !unit_plain_directory(paths->stick)) goto done;
    NkMemstickCollisionResult journal = move_load_plan(paths, directory, &plan, now.hash);
    if (journal == NK_MEMSTICK_COLLISION_COPIED)
        journal = layout_join(directory, SAVEDATA_MOVE_PROMOTION, marker)
            ? move_read_progress(marker, now.hash, &plan, &sealed) : NK_MEMSTICK_COLLISION_IO;
    if (journal != NK_MEMSTICK_COLLISION_COPIED) {
        review->error_code = move_read_error(journal);
        goto done;
    }
    if (!plan.complete_legacy_scope || sealed != plan.unit_count) {
        review->error_code = "MIGRATION_JOURNAL_DAMAGED";
        goto done;
    }
    if ((remove_old || swap) && strcmp(now.hash, review->hash)) goto done;
    ok = true;
    for (size_t i = 0; i < layout.source_count; ++i)
        now.skipped += layout.sources[i].status == NK_MEMSTICK_SOURCE_LEFT_BY_CHOICE;
    for (size_t i = 0; i < plan.source_count; ++i) {
        char old[NK_MAX_PATH];
        if (plan.sources[i].status == NK_MEMSTICK_PLAN_SOURCE_READABLE &&
            layout_join(paths->saves, plan.sources[i].slot, old) && !nk_platform_path_missing(old))
            ++now.folders;
    }
    now.index = review->index;
    const NkMemstickPlanUnit *winner = NULL, *selected = NULL;
    for (size_t i = 0; i < plan.unit_count;) {
        const size_t end = move_group_end(&plan, i);
        const NkMemstickPlanUnit *first = &plan.units[i];
        ++now.groups;
        bool collision = false;
        for (size_t j = i; j < end; ++j) {
            const NkMemstickPlanUnit *row = &plan.units[j];
            if (row->decision != NK_MEMSTICK_PLAN_KEEP) continue;
            ++now.kept;
            if (first->decision != NK_MEMSTICK_PLAN_STAGE || first->kind != row->kind) continue;
            collision = true;
            if (now.choices++ == now.index) {
                winner = first;
                selected = row;
            }
        }
        if (collision) {
            NkMemstickPlanUnit original = *first;
            original.decision = NK_MEMSTICK_PLAN_KEEP;
            char kept[NK_MAX_PATH];
            if (move_output_path(paths, &original, kept) && !nk_platform_path_missing(kept) &&
                now.choices++ == now.index) winner = selected = first;
        }
        i = end;
    }
    if (selected) {
        memcpy(now.slot, selected->slot, sizeof(now.slot));
        int n = snprintf(now.name, sizeof(now.name), "%s%s%s", selected->parent,
                         selected->parent[0] ? "/" : "", selected->name);
        if (n < 0 || (size_t)n >= sizeof(now.name)) {
            ok = false;
            goto done;
        }
    }
    if (swap) ok = selected && !strcmp(now.slot, review->slot) && !strcmp(now.name, review->name) &&
                   move_stage_choice(paths, winner, *selected, swap);
    else if (remove_old) ok = now.folders && move_remove_verified(paths, &layout, &plan);
    if (ok) *review = now;
done:
    nk_memstick_save_plan_free(&plan);
    nk_memstick_layout_free(&layout);
    return ok;
}

/* The unit whose copy in Kept copies holds row `index`'s version: the row itself, or the equal
 * version that was kept for both. NULL when the stick holds that version. */
static const NkMemstickPlanUnit *kept_version(const NkMemstickSavePlan *plan, size_t index) {
    const NkMemstickPlanUnit *stored = &plan->units[plan->units[index].copy_of];
    return stored->decision == NK_MEMSTICK_PLAN_KEEP ? stored : NULL;
}

NkMemstickCollisionResult nk_memstick_first_move_kept(const char *saves_root,
                                                      NkMemstickKeptCopy **out, size_t *count) {
    if (!out || !count) return NK_MEMSTICK_COLLISION_INVALID;
    *out = NULL;
    *count = 0u;
    char saves[NK_MAX_PATH], directory[NK_MAX_PATH], hash[65];
    NkMemstickPaths paths;
    if (!saves_root || !nk_platform_real_path(saves_root, saves, sizeof(saves)) ||
        !nk_memstick_layout_paths(saves, &paths))
        return NK_MEMSTICK_COLLISION_LAYOUT_BLOCKED;
    NkMemstickSavePlan plan = {0};
    NkMemstickCollisionResult result = move_load_plan(&paths, directory, &plan, hash);
    size_t kept = 0u;
    for (size_t i = 0; result == NK_MEMSTICK_COLLISION_COPIED && i < plan.unit_count; ++i)
        kept += kept_version(&plan, i) != NULL;
    if (result == NK_MEMSTICK_COLLISION_COPIED && kept) {
        *out = calloc(kept, sizeof(**out));
        if (!*out) result = NK_MEMSTICK_COLLISION_IO;
    }
    /* Each group starts with the version the stick holds, when it holds one; its kept versions
       follow it. */
    size_t stick = 0u;
    for (size_t i = 0; result == NK_MEMSTICK_COLLISION_COPIED && i < plan.unit_count; ++i) {
        const NkMemstickPlanUnit *unit = &plan.units[i];
        if (plan_starts_group(&plan, i)) {
            /* A kept file whose name is a folder on the stick: that folder's first save. */
            size_t below = unit->decision == NK_MEMSTICK_PLAN_KEEP
                ? plan_row_below(&plan, i, true) : plan.unit_count;
            stick = below < plan.unit_count ? below : i;
        }
        const NkMemstickPlanUnit *stored = kept_version(&plan, i);
        if (!stored) continue;
        NkMemstickKeptCopy *copy = &(*out)[(*count)++];
        int n = snprintf(copy->path, sizeof(copy->path), "%s%s%s", stored->parent,
                         stored->parent[0] ? "/" : "", stored->name);
        if (n < 0 || (size_t)n >= sizeof(copy->path)) result = NK_MEMSTICK_COLLISION_INVALID;
        snprintf(copy->stick_slot, sizeof(copy->stick_slot), "%s", plan.units[stick].slot);
        snprintf(copy->kept_slot, sizeof(copy->kept_slot), "%s", unit->slot);
        snprintf(copy->store_slot, sizeof(copy->store_slot), "%s", stored->slot);
    }
    if (result != NK_MEMSTICK_COLLISION_COPIED) {
        free(*out);
        *out = NULL;
        *count = 0u;
    }
    nk_memstick_save_plan_free(&plan);
    return result;
}

/* A confirmed version keeps its intent until the matching receipt is durable.
 * The title's next intent can replace it only after that point. A generation
 * identifies one folded unit name and its content, independent of timestamps. */
#define BRING_IN_JOURNAL "bring-in"
#define BRING_IN_INTENT "intent.json"
#define BRING_IN_KEPT "Bring In"
#define BRING_IN_PARENT "PSP/SAVEDATA"
#define BRING_IN_RECORD_MAX 8192u

static NkMemstickCollisionResult bring_open(const char *saves_root, NkMemstickPaths *paths,
                                            NkMemstickLayout *layout) {
    char saves[NK_MAX_PATH];
    if (!saves_root || !nk_platform_real_path(saves_root, saves, sizeof(saves)) ||
        !nk_memstick_layout_paths(saves, paths))
        return NK_MEMSTICK_COLLISION_LAYOUT_BLOCKED;
    if (nk_memstick_layout_read(saves, layout, NULL, 0u) != NK_MEMSTICK_LAYOUT_OK)
        return NK_MEMSTICK_COLLISION_LAYOUT_BLOCKED;
    if (layout->state == NK_MEMSTICK_STATE_READY && unit_plain_directory(paths->stick))
        return NK_MEMSTICK_COLLISION_COPIED;
    nk_memstick_layout_free(layout);
    return NK_MEMSTICK_COLLISION_LAYOUT_BLOCKED;
}

static bool bring_unit_same(const NkMemstickPlanUnit *a, const NkMemstickPlanUnit *b) {
    return a->kind == b->kind && ascii_equal_ignoring_case(a->parent, b->parent) &&
           ascii_equal_ignoring_case(a->slot, b->slot) &&
           ascii_equal_ignoring_case(a->name, b->name) &&
           memcmp(a->digest, b->digest, sizeof(a->digest)) == 0;
}

static void bring_generation(const NkMemstickPlanUnit *unit, char key[65]) {
    NkSha256 sha;
    uint8_t digest[32], byte;
    nk_sha256_init(&sha);
    for (const char *p = unit->name; *p; ++p) {
        byte = ascii_fold((unsigned char)*p);
        nk_sha256_update(&sha, &byte, 1u);
    }
    byte = 0u;
    nk_sha256_update(&sha, &byte, 1u);
    nk_sha256_update(&sha, unit->digest, sizeof(unit->digest));
    nk_sha256_finish(&sha, digest);
    move_digest_hex(digest, key);
}

static LayoutText bring_record(const NkMemstickPlanUnit *unit) {
    LayoutText text = {0};
    char hex[65];
    move_digest_hex(unit->digest, hex);
    text_literal(&text, "{\"schema_version\":1,\"slot\":");
    text_string(&text, unit->slot);
    text_literal(&text, ",\"unit\":");
    text_string(&text, unit->name);
    text_literal(&text, ",\"sha256\":");
    text_string(&text, hex);
    text_literal(&text, ",\"destination\":");
    move_text_size(&text, (size_t)unit->decision);
    text_literal(&text, "}\n");
    return text;
}

static NkMemstickCollisionResult bring_read_record(const char *path, NkMemstickPlanUnit *unit) {
    unsigned char *bytes;
    size_t length, decision;
    NkMemstickCollisionResult result = move_read(path, BRING_IN_RECORD_MAX, &bytes, &length);
    memset(unit, 0, sizeof(*unit));
    if (result == NK_MEMSTICK_COLLISION_COPIED) {
        NkJsonNode *json = nk_json_parse((const char *)bytes, length, NULL, 0u);
        bool ok = json && move_read_string(nk_json_object_get(json, "slot"), unit->slot) &&
                  slot_valid(unit->slot) &&
                  move_read_string(nk_json_object_get(json, "unit"), unit->name) &&
                  component_valid(unit->name) &&
                  move_parse_digest(nk_json_get_string(nk_json_object_get(json, "sha256")),
                                    unit->digest) &&
                  move_read_index(nk_json_object_get(json, "destination"),
                                  NK_MEMSTICK_PLAN_DEDUPLICATE, &decision);
        if (ok) {
            /* A Bring In record names a whole PSP/SAVEDATA folder and nothing else. */
            memcpy(unit->parent, BRING_IN_PARENT, sizeof(BRING_IN_PARENT));
            unit->kind = NK_MEMSTICK_UNIT_TREE;
            unit->decision = (NkMemstickPlanDecision)decision;
            LayoutText canonical = bring_record(unit);
            ok = move_same_text(&canonical, bytes, length);
            free(canonical.bytes);
        }
        nk_json_free(json);
        if (!ok) result = NK_MEMSTICK_COLLISION_JOURNAL_DAMAGED;
    }
    free(bytes);
    return result;
}

/* Names <migration>/bring-in/<folded slot> without looking at it. False only when the name
 * does not fit NK_MAX_PATH (#3862): that is a path the host cannot hold, not damage. */
static bool bring_directory_name(const NkMemstickPaths *paths, const char *slot,
                                 char root[NK_MAX_PATH], char out[NK_MAX_PATH]) {
    char folded[NK_MAX_PATH];
    size_t length = strlen(slot);
    for (size_t i = 0; i <= length; ++i) folded[i] = (char)ascii_fold((unsigned char)slot[i]);
    return layout_join(paths->migration, BRING_IN_JOURNAL, root) && layout_join(root, folded, out);
}

static bool bring_directory(const NkMemstickPaths *paths, const char *slot, bool create,
                            char out[NK_MAX_PATH]) {
    char root[NK_MAX_PATH];
    if (!bring_directory_name(paths, slot, root, out)) return false;
    if (create)
        return unit_ensure_layout_directory(paths->saves, paths->migration) &&
               unit_ensure_layout_directory(paths->migration, root) &&
               unit_ensure_layout_directory(root, out);
    return (nk_platform_path_missing(paths->migration) || unit_plain_directory(paths->migration)) &&
           (nk_platform_path_missing(root) || unit_plain_directory(root)) &&
           (nk_platform_path_missing(out) || unit_plain_directory(out));
}

static bool bring_receipt_path(const char *directory, const NkMemstickPlanUnit *unit,
                               char path[NK_MAX_PATH]) {
    char key[65], name[70];
    bring_generation(unit, key);
    snprintf(name, sizeof(name), "%s.json", key);
    return layout_join(directory, name, path);
}

static NkMemstickCollisionResult bring_receipt(const char *directory,
                                               const NkMemstickPlanUnit *unit, bool pending) {
    char path[NK_MAX_PATH];
    NkMemstickPlanUnit receipt;
    if (!bring_receipt_path(directory, unit, path)) return NK_MEMSTICK_COLLISION_PATH_TOO_LONG;
    NkMemstickCollisionResult result = bring_read_record(path, &receipt);
    if (result == NK_MEMSTICK_COLLISION_COPIED &&
        (!bring_unit_same(unit, &receipt) || (pending && unit->decision != receipt.decision)))
        return NK_MEMSTICK_COLLISION_JOURNAL_DAMAGED;
    return result;
}

/* The first move's frozen plan, which names every unit the move copied from each old folder. */
static NkMemstickCollisionResult bring_read_history(const NkMemstickPaths *paths,
                                                    NkMemstickSavePlan *history) {
    char directory[NK_MAX_PATH], path[NK_MAX_PATH];
    if (!layout_join(paths->migration, SAVEDATA_MOVE_JOURNAL, directory) ||
        !layout_join(directory, SAVEDATA_MOVE_PLAN, path))
        return NK_MEMSTICK_COLLISION_IO;
    if (nk_platform_path_missing(directory)) return NK_MEMSTICK_COLLISION_JOURNAL_MISSING;
    if (!unit_plain_directory(directory)) return NK_MEMSTICK_COLLISION_JOURNAL_DAMAGED;
    unsigned char *bytes;
    size_t length;
    NkMemstickCollisionResult result = move_read(path, NK_MEMSTICK_LAYOUT_MAX_BYTES,
                                                &bytes, &length);
    if (result == NK_MEMSTICK_COLLISION_COPIED && !move_parse_plan(bytes, length, history))
        result = NK_MEMSTICK_COLLISION_JOURNAL_DAMAGED;
    free(bytes);
    return result;
}

static NkMemstickCollisionResult bring_history(const NkMemstickPaths *paths,
                                               const NkMemstickLayout *layout, const char *slot,
                                               NkMemstickSavePlan *history) {
    for (size_t i = 0u; i < layout->source_count; ++i) {
        const NkMemstickSource *source = &layout->sources[i];
        if (!ascii_equal_ignoring_case(source->slot, slot)) continue;
        if (source->status != NK_MEMSTICK_SOURCE_MOVED &&
            source->status != NK_MEMSTICK_SOURCE_CHANGED_AFTER_MOVE)
            break;
        NkMemstickCollisionResult result = bring_read_history(paths, history);
        if (result == NK_MEMSTICK_COLLISION_COPIED && !move_known_source(history, source->slot))
            result = NK_MEMSTICK_COLLISION_JOURNAL_DAMAGED;
        return result;
    }
    return NK_MEMSTICK_COLLISION_COPIED;
}

static bool bring_was_moved(const NkMemstickSavePlan *history, const NkMemstickPlanUnit *unit) {
    /* The frozen plan is ordered by folded parent, then folded name. */
    size_t lo = 0u, hi = history->unit_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        if (plan_unit_path_order(&history->units[mid], unit) < 0) lo = mid + 1u;
        else hi = mid;
    }
    for (; lo < history->unit_count; ++lo) {
        if (plan_unit_path_order(&history->units[lo], unit) != 0) break;
        if (bring_unit_same(&history->units[lo], unit)) return true;
    }
    return false;
}

static NkMemstickCollisionResult bring_choose_destination(const NkMemstickPaths *paths,
                                                          NkMemstickPlanUnit *unit,
                                                          UnitWork *work) {
    char psp[NK_MAX_PATH], saves[NK_MAX_PATH], target[NK_MAX_PATH];
    if (!unit_directory(paths->stick, "PSP", false, psp))
        return NK_MEMSTICK_COLLISION_DESTINATION_CONFLICT;
    if (nk_platform_path_missing(psp)) return NK_MEMSTICK_COLLISION_COPIED;
    if (!unit_directory(psp, "SAVEDATA", false, saves))
        return NK_MEMSTICK_COLLISION_DESTINATION_CONFLICT;
    if (nk_platform_path_missing(saves)) return NK_MEMSTICK_COLLISION_COPIED;
    if (!unit_directory(saves, unit->name, false, target)) {
        /* An occupied name may be a file, a link, or ambiguous in FAT spelling.
           All are left intact. The legacy unit has a separate retained path. */
        unit->decision = NK_MEMSTICK_PLAN_KEEP;
    } else if (!nk_platform_path_missing(target)) {
        unit->decision = unit_matches_watched(target, unit->digest, work)
            ? NK_MEMSTICK_PLAN_DEDUPLICATE : NK_MEMSTICK_PLAN_KEEP;
    }
    return NK_MEMSTICK_COLLISION_COPIED;
}

static NkMemstickCollisionResult bring_new_offer(const NkMemstickPaths *paths,
                                                 const NkMemstickLayout *layout,
                                                 const char *slot, const char *directory,
                                                 NkMemstickPlanUnit *offer, UnitWork *work) {
    NkMemstickSavePlan current = {0}, history = {0};
    NkMemstickPlanInput input = {.slot = slot};
    NkMemstickCollisionResult result = bring_history(paths, layout, slot, &history);
    if (result == NK_MEMSTICK_COLLISION_COPIED &&
        (!plan_legacy_impl(paths->saves, &input, 1u, NULL, 0u, false, work ? &work->look : NULL,
                           &current) ||
         current.sources[0].status == NK_MEMSTICK_PLAN_SOURCE_UNREADABLE))
        result = NK_MEMSTICK_COLLISION_SOURCE_UNREADABLE;
    if (result == NK_MEMSTICK_COLLISION_COPIED) {
        for (size_t i = 0u; i < current.unit_count; ++i) {
            NkMemstickPlanUnit *unit = &current.units[i];
            if (bring_was_moved(&history, unit)) continue;
            result = bring_receipt(directory, unit, false);
            if (result == NK_MEMSTICK_COLLISION_COPIED) continue;
            if (result == NK_MEMSTICK_COLLISION_JOURNAL_MISSING) {
                result = bring_choose_destination(paths, unit, work);
                if (result == NK_MEMSTICK_COLLISION_COPIED) *offer = *unit;
            }
            break;
        }
    }
    nk_memstick_save_plan_free(&history);
    nk_memstick_save_plan_free(&current);
    return result;
}

/* A read-only lookup can name a missing subtree without creating its parents.
 * Present components are still resolved with the same case and link checks. */
static bool bring_child(const char *parent, const char *name, bool create, char out[NK_MAX_PATH]) {
    if (!create && nk_platform_path_missing(parent)) return layout_join(parent, name, out);
    return unit_directory(parent, name, create, out);
}

static bool bring_target_parent(const NkMemstickPaths *paths, const NkMemstickPlanUnit *unit,
                                bool create, char out[NK_MAX_PATH]) {
    const char *store = paths->stick;
    char generation[NK_MAX_PATH], psp[NK_MAX_PATH];
    if (unit->decision == NK_MEMSTICK_PLAN_KEEP) {
        char slot[NK_MAX_PATH], kept[NK_MAX_PATH], key[65];
        bring_generation(unit, key);
        if (create) {
            if (!unit_ensure_layout_directory(paths->saves, paths->kept_copies)) return false;
        } else if (!nk_platform_path_missing(paths->kept_copies) &&
                   !unit_plain_directory(paths->kept_copies)) {
            return false;
        }
        if (!bring_child(paths->kept_copies, unit->slot, create, slot) ||
            !bring_child(slot, BRING_IN_KEPT, create, kept) ||
            !bring_child(kept, key, create, generation)) return false;
        store = generation;
    }
    return bring_child(store, "PSP", create, psp) && bring_child(psp, "SAVEDATA", create, out);
}

/* Never discard an intent if its target still exists or cannot be inspected.
 * Confirmation verifies that output. When the target is definitely absent,
 * the old intent can proceed only if its original source is still available. */
static bool bring_can_resume(const NkMemstickPaths *paths, const NkMemstickPlanUnit *pending,
                             UnitWork *work) {
    char parent[NK_MAX_PATH], target[NK_MAX_PATH], source[NK_MAX_PATH];
    if (!bring_target_parent(paths, pending, false, parent) ||
        !bring_child(parent, pending->name, false, target) || !nk_platform_path_missing(target))
        return true;
    return plan_source_matches_watched(paths, pending, source, work);
}

static NkMemstickCollisionResult bring_offer(const char *saves_root, const char *slot,
                                             NkMemstickPlanUnit *unit, UnitWork *work) {
    if (!unit) return NK_MEMSTICK_COLLISION_INVALID;
    memset(unit, 0, sizeof(*unit));
    if (!slot_valid(slot) || strlen(slot) >= NK_MAX_PATH) return NK_MEMSTICK_COLLISION_INVALID;
    NkMemstickPaths paths;
    NkMemstickLayout layout;
    NkMemstickCollisionResult result = bring_open(saves_root, &paths, &layout);
    if (result != NK_MEMSTICK_COLLISION_COPIED) return result;
    char root[NK_MAX_PATH], directory[NK_MAX_PATH], intent[NK_MAX_PATH];
    /* A journal folder or intent this host cannot name is a path past the limit (#3862), the
       same cause as a receipt it cannot name; a folder that can be named but is not a plain
       folder is damage. */
    if (!bring_directory_name(&paths, slot, root, directory) ||
        !layout_join(directory, BRING_IN_INTENT, intent)) {
        nk_memstick_layout_free(&layout);
        return NK_MEMSTICK_COLLISION_PATH_TOO_LONG;
    }
    if (!bring_directory(&paths, slot, false, directory)) {
        nk_memstick_layout_free(&layout);
        return NK_MEMSTICK_COLLISION_JOURNAL_DAMAGED;
    }
    NkMemstickPlanUnit pending;
    result = bring_read_record(intent, &pending);
    if (result == NK_MEMSTICK_COLLISION_COPIED) {
        if (!ascii_equal_ignoring_case(slot, pending.slot)) {
            result = NK_MEMSTICK_COLLISION_JOURNAL_DAMAGED;
        } else {
            result = bring_receipt(directory, &pending, true);
            if (result == NK_MEMSTICK_COLLISION_JOURNAL_MISSING) {
                result = NK_MEMSTICK_COLLISION_COPIED;
                if (pending.decision != NK_MEMSTICK_PLAN_KEEP) {
                    /* An active save can change between attempts. Show the new
                       destination before accepting another confirmation. An
                       already published active copy keeps its original intent. */
                    NkMemstickPlanUnit current = pending;
                    current.decision = NK_MEMSTICK_PLAN_STAGE;
                    result = bring_choose_destination(&paths, &current, work);
                    if (current.decision != NK_MEMSTICK_PLAN_DEDUPLICATE)
                        pending.decision = current.decision;
                }
                if (result != NK_MEMSTICK_COLLISION_COPIED ||
                    bring_can_resume(&paths, &pending, work)) {
                    if (result == NK_MEMSTICK_COLLISION_COPIED) *unit = pending;
                    nk_memstick_layout_free(&layout);
                    return result;
                }
                /* No output and no matching source survive. The regular scan
                   can offer the current version. Only Confirm replaces intent. */
            }
        }
    }
    if (result == NK_MEMSTICK_COLLISION_COPIED || result == NK_MEMSTICK_COLLISION_JOURNAL_MISSING)
        result = bring_new_offer(&paths, &layout, slot, directory, unit, work);
    nk_memstick_layout_free(&layout);
    return result;
}

NkMemstickCollisionResult nk_memstick_savedata_bring_in_offer(const char *saves_root,
                                                             const char *slot,
                                                             NkMemstickPlanUnit *unit) {
    return bring_offer(saves_root, slot, unit, NULL);
}

/* ---- Saves an older Nakagawa wrote after the first move (#4585) ---- */

static NkMemstickCollisionResult changed_file_time(const char *path, NkFileWriteTime *written_at) {
    if (nk_platform_path_missing(path)) return NK_MEMSTICK_COLLISION_JOURNAL_MISSING;
    FILE *file = nk_platform_open_regular_file(path);
    if (!file) return NK_MEMSTICK_COLLISION_JOURNAL_DAMAGED;
    bool ok = nk_platform_file_write_time(file, written_at);
    ok = fclose(file) == 0 && ok;
    return ok ? NK_MEMSTICK_COLLISION_COPIED : NK_MEMSTICK_COLLISION_IO;
}

/* When the move finished with `source`: the write time of the record it names under
 * .nakagawa-migration/, which the move writes once, at the promotion, and never rewrites. When
 * the move stopped before that record and a later start wrote it, the promotion's marker is
 * the older one and counts (#5572): saves written in between are later than the move. */
static NkMemstickCollisionResult changed_moved_at(const NkMemstickPaths *paths,
                                                  const NkMemstickSource *source,
                                                  NkFileWriteTime *moved_at) {
    char path[NK_MAX_PATH], next[NK_MAX_PATH], name[NK_MAX_PATH];
    memcpy(path, paths->migration, sizeof(path));
    /* The layout's parser held the record to MIGRATION_PREFIX and plain components. */
    for (const char *part = source->record + sizeof(MIGRATION_PREFIX) - 1u; *part;) {
        size_t length = strcspn(part, "/");
        if (length >= sizeof(name)) return NK_MEMSTICK_COLLISION_PATH_TOO_LONG;
        memcpy(name, part, length);
        name[length] = '\0';
        if (!layout_join(path, name, next)) return NK_MEMSTICK_COLLISION_PATH_TOO_LONG;
        memcpy(path, next, sizeof(path));
        part += length + (part[length] == '/');
    }
    NkMemstickCollisionResult result = changed_file_time(path, moved_at);
    NkFileWriteTime promoted;
    if (result == NK_MEMSTICK_COLLISION_COPIED &&
        layout_join(paths->migration, SAVEDATA_MOVE_JOURNAL, path) &&
        layout_join(path, SAVEDATA_MOVE_PROMOTION, next) &&
        changed_file_time(next, &promoted) == NK_MEMSTICK_COLLISION_COPIED &&
        unit_compare_times(promoted, *moved_at) < 0) *moved_at = promoted;
    return result;
}

/* The latest write of any file in the unit, or none for an empty folder. */
static bool changed_unit_written(const NkMemstickPaths *paths, const NkMemstickPlanUnit *unit,
                                 const NkMemstickChangedLook *look, UnitWriteTime *latest) {
    char path[NK_MAX_PATH];
    uint8_t digest[32];
    *latest = (UnitWriteTime){{0, 0u}, false, look, NULL};
    if (!plan_unit_source(paths, unit, path)) return false;
    /* The scan that found the unit read all of it already. */
    if (unit->has_written) {
        latest->value = unit->written;
        latest->present = true;
        return true;
    }
    return unit->kind == NK_MEMSTICK_UNIT_TREE ? unit_tree_fingerprint(path, NULL, digest, latest)
                                               : unit_file_digest(path, NULL, digest, latest);
}

/* An old folder made after the move has no record of its own. The look gives it the file the
 * move writes once, just before the stick is in place. */
#define CHANGED_NEW_FOLDER_RECORD \
    MIGRATION_PREFIX SAVEDATA_MOVE_JOURNAL "/" SAVEDATA_MOVE_PROMOTION

static bool changed_folder_is_new(const NkMemstickSource *source) {
    return !strcmp(source->record, CHANGED_NEW_FOLDER_RECORD);
}

typedef struct {
    NkMemstickLayout *layout;
    bool ok;
} ChangedNewFolders;

/* A file or a link in a game folder's place is none: Bring In does not read it either. */
static bool changed_add_new_folder(const char *name, bool is_dir, void *opaque) {
    ChangedNewFolders *folders = opaque;
    bool disc;
    if (!is_dir || !stock_slot_name(name, &disc) ||
        find_folded_source(folders->layout, folders->layout->source_count, name))
        return true;
    folders->ok = nk_memstick_layout_put_source(folders->layout, name, NK_MEMSTICK_SOURCE_MOVED,
                                                CHANGED_NEW_FOLDER_RECORD, NULL, NULL, 0u) ==
                  NK_MEMSTICK_LAYOUT_OK;
    return folders->ok;
}

/* One moved or new old folder: its saves that the move did not copy, that Bring In has not taken,
 * and that were written after the move. *changed is false when it has none. */
static NkMemstickCollisionResult changed_source(const NkMemstickPaths *paths,
                                                const NkMemstickSource *source,
                                                const NkMemstickSavePlan *history,
                                                const NkMemstickChangedLook *look,
                                                NkMemstickChangedSource *entry, bool *changed) {
    *changed = false;
    memset(entry, 0, sizeof(*entry));
    if (strlen(source->slot) >= sizeof(entry->slot)) return NK_MEMSTICK_COLLISION_PATH_TOO_LONG;
    if (!changed_folder_is_new(source) && !move_known_source(history, source->slot))
        return NK_MEMSTICK_COLLISION_JOURNAL_DAMAGED;
    NkFileWriteTime moved_at, newest = {0, 0u};
    NkMemstickCollisionResult result = changed_moved_at(paths, source, &moved_at);
    if (result != NK_MEMSTICK_COLLISION_COPIED) return result;
    char root[NK_MAX_PATH], directory[NK_MAX_PATH];
    if (!bring_directory_name(paths, source->slot, root, directory))
        return NK_MEMSTICK_COLLISION_PATH_TOO_LONG;
    if (!bring_directory(paths, source->slot, false, directory))
        return NK_MEMSTICK_COLLISION_JOURNAL_DAMAGED;
    NkMemstickSavePlan current = {0};
    const NkMemstickPlanInput input = {.slot = source->slot};
    if (!plan_legacy_impl(paths->saves, &input, 1u, NULL, 0u, false, look, &current) ||
        current.sources[0].status == NK_MEMSTICK_PLAN_SOURCE_UNREADABLE) {
        nk_memstick_save_plan_free(&current);
        return NK_MEMSTICK_COLLISION_SOURCE_UNREADABLE;
    }
    for (size_t i = 0u; i < current.unit_count; ++i) {
        const NkMemstickPlanUnit *unit = &current.units[i];
        if (bring_was_moved(history, unit)) continue;
        result = bring_receipt(directory, unit, false);
        if (result == NK_MEMSTICK_COLLISION_COPIED) continue;
        if (result != NK_MEMSTICK_COLLISION_JOURNAL_MISSING) break;
        result = NK_MEMSTICK_COLLISION_COPIED;
        UnitWriteTime latest;
        if (!changed_unit_written(paths, unit, look, &latest)) {
            result = NK_MEMSTICK_COLLISION_SOURCE_UNREADABLE;
            break;
        }
        /* Other bytes with an earlier time are not a later save (a copy that kept its time):
           Bring In still offers them, but nothing here calls them saved after the move. */
        if (!latest.present || unit_compare_times(latest.value, moved_at) <= 0) continue;
        ++entry->count;
        if (*changed && unit_compare_times(latest.value, newest) <= 0) continue;
        newest = latest.value;
        *changed = true;
        memcpy(entry->name, unit->name, sizeof(entry->name));
    }
    nk_memstick_save_plan_free(&current);
    if (result != NK_MEMSTICK_COLLISION_COPIED) {
        *changed = false;
        return result;
    }
    if (*changed) {
        memcpy(entry->slot, source->slot, strlen(source->slot) + 1u);
        entry->saved_at = newest.seconds;
    }
    return NK_MEMSTICK_COLLISION_COPIED;
}

NkMemstickCollisionResult nk_memstick_find_changed_after_move(const char *saves_root,
                                                              NkMemstickChangedSource **out,
                                                              size_t *count,
                                                              bool *record_current) {
    return nk_memstick_look_changed_after_move(saves_root, NULL, out, count, record_current);
}

NkMemstickCollisionResult nk_memstick_look_changed_after_move(const char *saves_root,
                                                              const NkMemstickChangedLook *look,
                                                              NkMemstickChangedSource **out,
                                                              size_t *count,
                                                              bool *record_current) {
    if (!out || !count) return NK_MEMSTICK_COLLISION_INVALID;
    *out = NULL;
    *count = 0u;
    if (record_current) *record_current = true;
    if (look && look->passed_over) *look->passed_over = 0u;
    NkMemstickPaths paths;
    NkMemstickLayout layout;
    NkMemstickCollisionResult result = bring_open(saves_root, &paths, &layout);
    if (result != NK_MEMSTICK_COLLISION_COPIED) return result;
    NkMemstickSavePlan history = {0};
    bool history_read = false;
    NkMemstickChangedSource *found = NULL;
    size_t found_count = 0u;
    bool current = true;
    /* The folders the move never saw join the layout read here, never its record on the disk. */
    ChangedNewFolders added = {&layout, true};
    if (!nk_platform_list_dir(paths.saves, changed_add_new_folder, &added) || !added.ok)
        result = NK_MEMSTICK_COLLISION_IO;
    for (size_t i = 0u; result == NK_MEMSTICK_COLLISION_COPIED && i < layout.source_count; ++i) {
        const NkMemstickSource *source = &layout.sources[i];
        if (source->status != NK_MEMSTICK_SOURCE_MOVED &&
            source->status != NK_MEMSTICK_SOURCE_CHANGED_AFTER_MOVE)
            continue;
        if (look && look->slot && !ascii_equal_ignoring_case(source->slot, look->slot)) continue;
        if (look && look->stop && look->stop(look->context)) {
            result = NK_MEMSTICK_COLLISION_SOURCE_UNREADABLE;
            break;
        }
        if (!history_read) {
            result = bring_read_history(&paths, &history);
            history_read = true;
            if (result != NK_MEMSTICK_COLLISION_COPIED) break;
        }
        NkMemstickChangedSource entry;
        bool changed;
        result = changed_source(&paths, source, &history, look, &entry, &changed);
        if (result != NK_MEMSTICK_COLLISION_COPIED && look && look->stop &&
            look->stop(look->context)) {
            /* Stopped inside this folder: nothing is wrong with it, and nothing is known. */
            result = NK_MEMSTICK_COLLISION_SOURCE_UNREADABLE;
            break;
        }
        if (result != NK_MEMSTICK_COLLISION_COPIED && changed_folder_is_new(source) &&
            !(look && look->slot)) {
            /* The move read every folder it lists, and never this one: whatever is wrong with it
               hides no other game's save. */
            fprintf(stderr, "[nakagawa] OLDER_SAVES_FOLDER_SKIPPED: %s: the old save folder %s, "
                    "made after the move, could not be checked\n",
                    nk_memstick_bring_in_result_code(result), source->slot);
            if (look && look->passed_over) ++*look->passed_over;
            result = NK_MEMSTICK_COLLISION_COPIED;
            continue;
        }
        if (result != NK_MEMSTICK_COLLISION_COPIED) break;
        if (!changed_folder_is_new(source) &&
            changed != (source->status == NK_MEMSTICK_SOURCE_CHANGED_AFTER_MOVE)) current = false;
        if (!changed) continue;
        NkMemstickChangedSource *grown = realloc(found, (found_count + 1u) * sizeof(*found));
        if (!grown) {
            result = NK_MEMSTICK_COLLISION_IO;
            break;
        }
        found = grown;
        found[found_count++] = entry;
    }
    nk_memstick_save_plan_free(&history);
    nk_memstick_layout_free(&layout);
    if (result != NK_MEMSTICK_COLLISION_COPIED) {
        free(found);
        return result;
    }
    *out = found;
    *count = found_count;
    if (record_current) *record_current = current;
    return NK_MEMSTICK_COLLISION_COPIED;
}

NkMemstickLayoutResult nk_memstick_mark_changed_after_move(const char *saves_root,
                                                           const NkMemstickChangedSource *changed,
                                                           size_t count, char *err,
                                                           size_t err_size) {
    if (count && !changed) {
        layout_error(err, err_size, "SAVES_LAYOUT_INVALID: no list of changed folders");
        return NK_MEMSTICK_LAYOUT_INVALID;
    }
    NkMemstickLayout layout;
    NkMemstickLayoutResult result = nk_memstick_layout_read(saves_root, &layout, err, err_size);
    if (result != NK_MEMSTICK_LAYOUT_OK) return result;
    if (layout.state != NK_MEMSTICK_STATE_READY) {
        nk_memstick_layout_free(&layout);
        layout_error(err, err_size, "SAVES_LAYOUT_INVALID: the shared Memory Stick is not ready");
        return NK_MEMSTICK_LAYOUT_INVALID;
    }
    bool dirty = false;
    for (size_t i = 0u; i < layout.source_count; ++i) {
        NkMemstickSource *source = &layout.sources[i];
        if (source->status != NK_MEMSTICK_SOURCE_MOVED &&
            source->status != NK_MEMSTICK_SOURCE_CHANGED_AFTER_MOVE)
            continue;
        bool listed = false;
        for (size_t c = 0u; !listed && c < count; ++c)
            listed = ascii_equal_ignoring_case(changed[c].slot, source->slot);
        /* Both statuses name the same record of the move, so only the status changes. */
        NkMemstickSourceStatus status = listed ? NK_MEMSTICK_SOURCE_CHANGED_AFTER_MOVE
                                               : NK_MEMSTICK_SOURCE_MOVED;
        if (source->status != status) {
            source->status = status;
            dirty = true;
        }
    }
    if (dirty) result = nk_memstick_layout_write(saves_root, &layout, err, err_size);
    nk_memstick_layout_free(&layout);
    return result;
}

/* The unit's latest write, in Unix seconds; 0 for an empty folder. */
static bool bring_written_seconds(const char *path, NkMemstickUnitKind kind, UnitWork *work,
                                  int64_t *seconds) {
    uint8_t digest[32];
    UnitWriteTime latest = unit_watched(work);
    bool ok = kind == NK_MEMSTICK_UNIT_TREE ? unit_tree_fingerprint(path, NULL, digest, &latest)
                                            : unit_file_digest(path, NULL, digest, &latest);
    *seconds = ok && latest.present ? latest.value.seconds : 0;
    return ok;
}

static NkMemstickCollisionResult bring_times(const char *saves_root,
                                             const NkMemstickPlanUnit *offer, UnitWork *work,
                                             int64_t *offered_at, int64_t *stick_at) {
    if (!offer || !offered_at || !stick_at || !offer->name[0])
        return NK_MEMSTICK_COLLISION_INVALID;
    *offered_at = 0;
    *stick_at = 0;
    NkMemstickPaths paths;
    NkMemstickLayout layout;
    NkMemstickCollisionResult result = bring_open(saves_root, &paths, &layout);
    if (result != NK_MEMSTICK_COLLISION_COPIED) return result;
    nk_memstick_layout_free(&layout);
    char path[NK_MAX_PATH], psp[NK_MAX_PATH], saves[NK_MAX_PATH];
    /* The look that found the offer read all of it already. */
    if (offer->has_written)
        *offered_at = offer->written.seconds;
    else if (!plan_unit_source(&paths, offer, path) ||
             !bring_written_seconds(path, offer->kind, work, offered_at))
        return NK_MEMSTICK_COLLISION_SOURCE_UNREADABLE;
    /* The stick's save of the same name, found as bring_choose_destination finds it. */
    if (!unit_directory(paths.stick, "PSP", false, psp) ||
        (!nk_platform_path_missing(psp) && !unit_directory(psp, "SAVEDATA", false, saves)))
        return NK_MEMSTICK_COLLISION_DESTINATION_CONFLICT;
    if (nk_platform_path_missing(psp) || nk_platform_path_missing(saves))
        return NK_MEMSTICK_COLLISION_COPIED;
    if (!unit_directory(saves, offer->name, false, path))
        return NK_MEMSTICK_COLLISION_DESTINATION_CONFLICT;
    if (nk_platform_path_missing(path)) return NK_MEMSTICK_COLLISION_COPIED;
    return bring_written_seconds(path, NK_MEMSTICK_UNIT_TREE, work, stick_at)
               ? NK_MEMSTICK_COLLISION_COPIED
               : NK_MEMSTICK_COLLISION_DESTINATION_CONFLICT;
}

NkMemstickCollisionResult nk_memstick_bring_in_times(const char *saves_root,
                                                     const NkMemstickPlanUnit *offer,
                                                     int64_t *offered_at, int64_t *stick_at) {
    return bring_times(saves_root, offer, NULL, offered_at, stick_at);
}

NkMemstickCollisionResult nk_memstick_bring_in_look(const char *saves_root, const char *slot,
                                                    const NkMemstickBringWatch *watch,
                                                    NkMemstickBringLook *look) {
    if (!look) return NK_MEMSTICK_COLLISION_INVALID;
    memset(look, 0, sizeof(*look));
    UnitWork work = {.watch = watch, .look = {NULL, unit_work_stop, NULL, NULL}};
    work.look.context = &work;
    look->result = bring_offer(saves_root, slot, &look->offer, &work);
    if (look->result == NK_MEMSTICK_COLLISION_COPIED && look->offer.name[0])
        look->dated = bring_times(saves_root, &look->offer, &work, &look->offered_at,
                                  &look->stick_at) == NK_MEMSTICK_COLLISION_COPIED;
    if (work.stopped) {
        memset(look, 0, sizeof(*look));
        look->result = NK_MEMSTICK_COLLISION_STOPPED;
    }
    return look->result;
}

/* Whether the place this Bring In publishes to already holds exactly the recorded bytes, as when
 * it stopped before its receipt. */
static bool bring_is_published(const NkMemstickPaths *paths, const NkMemstickPlanUnit *unit,
                               UnitWork *work) {
    char parent[NK_MAX_PATH], target[NK_MAX_PATH];
    return bring_target_parent(paths, unit, false, parent) &&
           bring_child(parent, unit->name, false, target) && !nk_platform_path_missing(target) &&
           unit_matches_watched(target, unit->digest, work);
}

/* Every folder and file this Bring In would create or publish, at its final path and in
 * the scratch copy, fits the platform limit (#3854). The paths are named, not created:
 * a later step would otherwise stop part-way with a misleading DESTINATION_CONFLICT, or
 * publish files that no later verification could open. A folder made in place is held
 * to the creation limit; a published folder arrives by rename and must stay listable. */
static NkMemstickCollisionResult bring_check_lengths(const NkMemstickPaths *paths,
                                                     const char *directory,
                                                     const NkMemstickPlanUnit *unit,
                                                     UnitWork *work) {
    char key[65], intent[NK_MAX_PATH], receipt[NK_MAX_PATH], scratch[NK_MAX_PATH];
    char source[NK_MAX_PATH], record[NK_MAX_PATH];
    char unit_scratch[NK_MAX_PATH], parent[NK_MAX_PATH], target[NK_MAX_PATH];
    char slot[NK_MAX_PATH], kept[NK_MAX_PATH], generation[NK_MAX_PATH], psp[NK_MAX_PATH];
    static const char scratch_name[] = UNIT_SCRATCH_NAME_SHAPE;
    bring_generation(unit, key);
    const char *store = paths->stick;
    bool named = layout_join(directory, BRING_IN_INTENT, intent) &&
                 bring_receipt_path(directory, unit, receipt) &&
                 layout_join(directory, scratch_name, scratch) &&
                 layout_join(scratch, "record", record) &&
                 layout_join(paths->migration, scratch_name, unit_scratch);
    if (named && unit->decision == NK_MEMSTICK_PLAN_KEEP) {
        named = layout_join(paths->kept_copies, unit->slot, slot) &&
                layout_join(slot, BRING_IN_KEPT, kept) && layout_join(kept, key, generation);
        store = generation;
    }
    named = named && layout_join(store, "PSP", psp) && layout_join(psp, "SAVEDATA", parent) &&
            layout_join(parent, unit->name, target);
    /* An unreadable source is reported before any length; the walk is the same either way.
       Nothing is copied from it when the save is already in place: it may be gone by then. */
    bool tree_fits = true;
    if (!bring_is_published(paths, unit, work) &&
        (!plan_unit_source(paths, unit, source) ||
         !unit_tree_fits(source, "", named ? unit_scratch : NULL, named ? target : NULL,
                         &tree_fits, work)))
        return NK_MEMSTICK_COLLISION_SOURCE_UNREADABLE;
    if (!named || !unit_fits(directory, NULL, true) || !unit_fits(intent, NULL, false) ||
        !unit_fits(receipt, NULL, false) ||
        !unit_fits(scratch, NULL, true) || !unit_fits(record, NULL, false) ||
        !unit_fits(parent, NULL, true))
        return NK_MEMSTICK_COLLISION_PATH_TOO_LONG;
    if (!unit_fits(unit_scratch, NULL, true) || !unit_listable(target, NULL) || !tree_fits)
        return NK_MEMSTICK_COLLISION_PATH_TOO_LONG;
    return NK_MEMSTICK_COLLISION_COPIED;
}

typedef struct {
    const char *folder;
    uint64_t bytes;
    UnitWork *work;
} BringSize;

/* The size of the files below `folder`: how much of the copy is left is all it is for, so a file
 * that cannot be asked counts as empty. Asks before each entry whether to go on. */
static bool bring_add_size(const char *name, bool is_dir, void *opaque) {
    BringSize *size = opaque;
    BringSize below = {NULL, 0u, size->work};
    char path[NK_MAX_PATH];
    if (unit_work_stop(size->work)) return false;
    if (!layout_join(size->folder, name, path)) return true;
    below.folder = path;
    if (is_dir) (void)nk_platform_list_dir(path, bring_add_size, &below);
    else if (nk_platform_inspect_entry(path, &below.bytes) != NK_ENTRY_FILE) below.bytes = 0u;
    size->bytes += below.bytes;
    return !size->work->stopped;
}

static uint64_t bring_size(const char *folder, UnitWork *work) {
    BringSize size = {folder, 0u, work};
    (void)nk_platform_list_dir(folder, bring_add_size, &size);
    return size.bytes;
}

static NkMemstickCollisionResult bring_publish(const NkMemstickPaths *paths,
                                               const NkMemstickPlanUnit *unit, UnitWork *work) {
    char parent[NK_MAX_PATH], target[NK_MAX_PATH], from[NK_MAX_PATH];
    bool create = unit->decision != NK_MEMSTICK_PLAN_DEDUPLICATE;
    if (!bring_target_parent(paths, unit, create, parent) ||
        !bring_child(parent, unit->name, false, target))
        return NK_MEMSTICK_COLLISION_DESTINATION_CONFLICT;
    if (unit->decision == NK_MEMSTICK_PLAN_DEDUPLICATE)
        return unit_matches_watched(target, unit->digest, work)
            ? NK_MEMSTICK_COLLISION_COPIED : NK_MEMSTICK_COLLISION_DESTINATION_CONFLICT;
    if (!nk_platform_path_missing(target)) {
        /* Recovery only needs the already verified whole output. The older
           player may have written a new revision since this intent. */
        if (!unit_matches_watched(target, unit->digest, work))
            return NK_MEMSTICK_COLLISION_DESTINATION_CONFLICT;
        return nk_platform_sync_dir(parent) ? NK_MEMSTICK_COLLISION_COPIED
                                            : NK_MEMSTICK_COLLISION_IO;
    }
    /* The old folder's save is read here, while it is copied and once more after that, and then
       its copy. */
    if (work->watch && plan_unit_source(paths, unit, from)) {
        work->done = 0u;
        work->total = 4u * bring_size(from, work);
    }
    if (!plan_source_matches_watched(paths, unit, from, work))
        return NK_MEMSTICK_COLLISION_SOURCE_CHANGING;
    return unit_publish(from, unit->digest, parent, unit->name, paths->migration,
                        NK_MEMSTICK_UNIT_TREE, work);
}

/* Whether this Bring In has put nothing at its place. False too when that can't be told. */
static bool bring_left_nothing(const NkMemstickPaths *paths, const NkMemstickPlanUnit *unit) {
    char parent[NK_MAX_PATH], target[NK_MAX_PATH];
    return bring_target_parent(paths, unit, false, parent) &&
           bring_child(parent, unit->name, false, target) && nk_platform_path_missing(target);
}

/* The folders of the stick's saves that are not there before a Bring In puts one in them. */
typedef struct {
    char psp[NK_MAX_PATH], savedata[NK_MAX_PATH];
    bool no_psp, no_savedata;
} BringFresh;

static void bring_look_fresh(const NkMemstickPaths *paths, BringFresh *fresh) {
    memset(fresh, 0, sizeof(*fresh));
    fresh->no_psp = bring_child(paths->stick, "PSP", false, fresh->psp) &&
                    nk_platform_path_missing(fresh->psp);
    fresh->no_savedata = bring_child(fresh->psp, "SAVEDATA", false, fresh->savedata) &&
                         nk_platform_path_missing(fresh->savedata);
}

/* After a Bring In that put nothing at its place, stopped or failed: take back its intent and the
 * folders it made for the copy, each only while it is empty. What cannot go is harmless: the next
 * one replaces the intent and uses the folders. */
static void bring_undo(const NkMemstickPaths *paths, const char *slot, const char *directory,
                       const char *intent, const NkMemstickPlanUnit *unit,
                       const BringFresh *fresh) {
    char root[NK_MAX_PATH], named[NK_MAX_PATH], kept[NK_MAX_PATH];
    if (!nk_platform_path_missing(intent) && nk_remove_utf8(intent) == 0)
        (void)nk_platform_sync_dir(directory);
    if (nk_platform_remove_empty_dir(directory) && bring_directory_name(paths, slot, root, named))
        (void)nk_platform_remove_empty_dir(root);
    if (unit->decision == NK_MEMSTICK_PLAN_STAGE) {
        if (fresh->no_savedata) (void)nk_platform_remove_empty_dir(fresh->savedata);
        if (fresh->no_psp) (void)nk_platform_remove_empty_dir(fresh->psp);
    }
    if (unit->decision != NK_MEMSTICK_PLAN_KEEP || !bring_target_parent(paths, unit, false, kept))
        return;
    /* Kept copies/<slot>/Bring In/<generation>/PSP/SAVEDATA, from the inside out. */
    const size_t top = strlen(paths->kept_copies);
    while (strlen(kept) >= top &&
           (nk_platform_path_missing(kept) || nk_platform_remove_empty_dir(kept))) {
        size_t cut = strlen(kept);
        while (cut > 0u && kept[cut - 1u] != '/' && kept[cut - 1u] != '\\') --cut;
        if (cut == 0u) break;
        kept[cut - 1u] = '\0';
    }
}

static NkMemstickCollisionResult bring_apply(const NkMemstickPaths *paths, const char *slot,
                                             const NkMemstickPlanUnit *offer, UnitWork *work) {
    char root[NK_MAX_PATH], directory[NK_MAX_PATH], intent[NK_MAX_PATH], receipt[NK_MAX_PATH];
    if (!bring_directory_name(paths, slot, root, directory))
        return NK_MEMSTICK_COLLISION_PATH_TOO_LONG;
    if (!bring_directory(paths, slot, false, directory)) return NK_MEMSTICK_COLLISION_JOURNAL_DAMAGED;
    NkMemstickCollisionResult result = bring_receipt(directory, offer, true);
    if (result != NK_MEMSTICK_COLLISION_JOURNAL_MISSING) return result;
    NkMemstickPlanUnit current;
    result = bring_offer(paths->saves, slot, &current, work);
    if (unit_work_stop(work)) return NK_MEMSTICK_COLLISION_STOPPED;
    if (result != NK_MEMSTICK_COLLISION_COPIED) return result;
    if (!bring_unit_same(&current, offer) || current.decision != offer->decision)
        return NK_MEMSTICK_COLLISION_SOURCE_CHANGING;
    result = bring_check_lengths(paths, directory, &current, work);
    if (work->stopped) return NK_MEMSTICK_COLLISION_STOPPED;
    if (result != NK_MEMSTICK_COLLISION_COPIED) return result;
    /* A folder the host cannot make is an I/O failure; a name it cannot hold is not (#3862).
     * layout_join and bring_receipt_path fail only on the length of the name they build. */
    if (!layout_join(directory, BRING_IN_INTENT, intent) ||
        !bring_receipt_path(directory, &current, receipt))
        return NK_MEMSTICK_COLLISION_PATH_TOO_LONG;
    BringFresh fresh;
    bring_look_fresh(paths, &fresh);
    if (!bring_directory(paths, slot, true, directory)) {
        if (bring_left_nothing(paths, &current))
            bring_undo(paths, slot, directory, intent, &current, &fresh);
        return NK_MEMSTICK_COLLISION_IO;
    }
    LayoutText record = bring_record(&current);
    result = move_write(directory, intent, &record, true, false);
    if (result == NK_MEMSTICK_COLLISION_COPIED) result = bring_publish(paths, &current, work);
    if (result != NK_MEMSTICK_COLLISION_COPIED) {
        if (work->stopped) result = NK_MEMSTICK_COLLISION_STOPPED;
        /* The save that is already there (DEDUPLICATE) isn't this one's work either. */
        if (current.decision == NK_MEMSTICK_PLAN_DEDUPLICATE || bring_left_nothing(paths, &current))
            bring_undo(paths, slot, directory, intent, &current, &fresh);
    }
    if (result == NK_MEMSTICK_COLLISION_COPIED) result = move_write(directory, receipt, &record, false, false);
    free(record.bytes);
    return result;
}

NkMemstickCollisionResult nk_memstick_savedata_bring_in(const char *saves_root,
                                                       const char *slot,
                                                       const NkMemstickPlanUnit *offer) {
    return nk_memstick_savedata_bring_in_watched(saves_root, slot, offer, NULL);
}

NkMemstickCollisionResult nk_memstick_savedata_bring_in_watched(const char *saves_root,
                                                               const char *slot,
                                                               const NkMemstickPlanUnit *offer,
                                                               const NkMemstickBringWatch *watch) {
    if (!slot_valid(slot) || strlen(slot) >= NK_MAX_PATH || !offer ||
        !memchr(offer->slot, '\0', sizeof(offer->slot)) ||
        !memchr(offer->name, '\0', sizeof(offer->name)) ||
        !ascii_equal_ignoring_case(slot, offer->slot) || !component_valid(offer->name) ||
        offer->decision < NK_MEMSTICK_PLAN_STAGE || offer->decision > NK_MEMSTICK_PLAN_DEDUPLICATE)
        return NK_MEMSTICK_COLLISION_INVALID;
    NkMemstickPaths paths;
    NkMemstickLayout layout;
    NkMemstickCollisionResult result = bring_open(saves_root, &paths, &layout);
    if (result != NK_MEMSTICK_COLLISION_COPIED) return result;
    nk_memstick_layout_free(&layout);
    bool plain = true;
    if (!nk_platform_path_missing(paths.lock)) {
        FILE *file = nk_platform_open_regular_file(paths.lock);
        plain = file != NULL;
        if (file) (void)fclose(file);
    }
    /* Only another holder is "in use", as for a start of a game. On Windows a held lock file
       refuses the read above too, so the lock itself says which it is. */
    NkFileLock lock;
    if (!nk_platform_file_lock_acquire(&lock, paths.lock, 0u))
        return lock.failure == NK_FILE_LOCK_HELD ? NK_MEMSTICK_COLLISION_STICK_IN_USE
                                                 : NK_MEMSTICK_COLLISION_LOCK_IO;
    UnitWork work = {.watch = watch, .look = {NULL, unit_work_stop, NULL, NULL}};
    work.look.context = &work;
    result = plain ? bring_apply(&paths, slot, offer, &work) : NK_MEMSTICK_COLLISION_LOCK_IO;
    nk_platform_file_lock_release(&lock);
    return result;
}

const char *nk_memstick_bring_in_result_code(NkMemstickCollisionResult result) {
    switch (result) {
    case NK_MEMSTICK_COLLISION_COPIED:
    case NK_MEMSTICK_COLLISION_IDENTICAL: return "BRING_IN_OK";
    case NK_MEMSTICK_COLLISION_INVALID: return "BRING_IN_INVALID";
    case NK_MEMSTICK_COLLISION_LAYOUT_BLOCKED: return "BRING_IN_LAYOUT_BLOCKED";
    case NK_MEMSTICK_COLLISION_SOURCE_UNREADABLE: return "BRING_IN_SOURCE_UNREADABLE";
    case NK_MEMSTICK_COLLISION_SOURCE_CHANGING: return "BRING_IN_SOURCE_CHANGING";
    case NK_MEMSTICK_COLLISION_DESTINATION_CONFLICT: return "BRING_IN_DESTINATION_CONFLICT";
    case NK_MEMSTICK_COLLISION_COPY_MISMATCH: return "BRING_IN_COPY_MISMATCH";
    case NK_MEMSTICK_COLLISION_JOURNAL_MISSING: return "BRING_IN_JOURNAL_MISSING";
    case NK_MEMSTICK_COLLISION_JOURNAL_DAMAGED: return "BRING_IN_JOURNAL_DAMAGED";
    case NK_MEMSTICK_COLLISION_STICK_IN_USE: return "STICK_IN_USE";
    case NK_MEMSTICK_COLLISION_LOCK_IO: return "SAVES_LAYOUT_IO";
    case NK_MEMSTICK_COLLISION_PATH_TOO_LONG: return "BRING_IN_PATH_TOO_LONG";
    case NK_MEMSTICK_COLLISION_STOPPED: return "BRING_IN_STOPPED";
    case NK_MEMSTICK_COLLISION_IO: return "BRING_IN_IO";
    }
    return "BRING_IN_IO";
}

/* ---- Ownership of a READY stick's units ---- */

const char *nk_memstick_ownership_result_code(NkMemstickOwnershipResult result) {
    switch (result) {
    case NK_MEMSTICK_OWNERSHIP_OK: return "SAVES_OWNERSHIP_OK";
    case NK_MEMSTICK_OWNERSHIP_INVALID: return "SAVES_OWNERSHIP_INVALID";
    case NK_MEMSTICK_OWNERSHIP_NOT_READY: return "SAVES_STICK_NOT_READY";
    case NK_MEMSTICK_OWNERSHIP_PLAN_UNREADABLE: return "MIGRATION_PLAN_UNREADABLE";
    case NK_MEMSTICK_OWNERSHIP_CLAIMS_NEWER: return "SAVES_CLAIMS_NEWER";
    case NK_MEMSTICK_OWNERSHIP_CLAIMS_DAMAGED: return "SAVES_CLAIMS_DAMAGED";
    case NK_MEMSTICK_OWNERSHIP_CLAIMS_UNREADABLE: return "SAVES_CLAIMS_IO";
    case NK_MEMSTICK_OWNERSHIP_STICK_UNREADABLE: return "SAVES_STICK_UNREADABLE";
    case NK_MEMSTICK_OWNERSHIP_IO: return "SAVES_OWNERSHIP_IO";
    }
    return "SAVES_OWNERSHIP_IO";
}

typedef struct {
    NkMemstickOwnedUnit *items;
    size_t count;
    size_t capacity;
} OwnerUnits;

static bool owner_append(OwnerUnits *units, const NkMemstickOwnedUnit *unit) {
    if (units->count == units->capacity) {
        size_t capacity = units->capacity ? units->capacity * 2u : 16u;
        if (capacity <= units->capacity || capacity > SIZE_MAX / sizeof(*units->items))
            return false;
        NkMemstickOwnedUnit *items = realloc(units->items, capacity * sizeof(*items));
        if (!items) return false;
        units->items = items;
        units->capacity = capacity;
    }
    units->items[units->count++] = *unit;
    return true;
}

static bool owner_collect_entry(const char *name, bool is_dir, void *opaque) {
    UnitEntries *entries = opaque;
    if (look_stopped(entries->look)) {
        entries->failed = true;
        return false;
    }
    return unit_add_entry(opaque, name, is_dir, !component_valid(name));
}

/* A link, or anything else the listing will not open. */
static bool owner_collect_skipped(const char *name, void *opaque) {
    return unit_add_entry(opaque, name, false, true);
}

/* A folder's entries, sorted, with the odd ones marked: one the listing will not open, a name the
   first move refuses, and every one of the names that differ only in ASCII case, since a PSP
   could not tell which of them a game means. False when the folder cannot be read. */
static bool owner_read_entries(const char *path, UnitEntries *entries) {
    if (!unit_plain_directory(path) ||
        !nk_platform_list_dir_report_skipped(path, owner_collect_entry, owner_collect_skipped,
                                             entries) || entries->failed) return false;
    if (entries->count > 1u)
        qsort(entries->items, entries->count, sizeof(*entries->items), unit_compare_entries);
    for (size_t i = 1; i < entries->count; ++i) {
        if (unit_compare_entries(&entries->items[i - 1u], &entries->items[i]) == 0)
            entries->items[i - 1u].odd = entries->items[i].odd = true;
    }
    return true;
}

/* The folders every save and program lies in. An odd entry in place of one hides them all. */
static bool owner_path_holds_units(const char *path) {
    return ascii_equal_ignoring_case(path, "PSP") ||
           ascii_equal_ignoring_case(path, "PSP/SAVEDATA") ||
           ascii_equal_ignoring_case(path, "PSP/GAME");
}

/* `path` as a line of text can show it: a control byte, and in a name that is not UTF-8 every
   byte outside ASCII, becomes '?'. */
static void owner_printable(char *path) {
    const bool utf8 = nk_json_validate_utf8((const uint8_t *)path, strlen(path));
    for (; *path; ++path) {
        unsigned char ch = (unsigned char)*path;
        if (ch < 0x20u || ch == 0x7fu || (ch >= 0x80u && !utf8)) *path = '?';
    }
}

/* The stick's units, by the first move's walk (plan_scan_units over a whole old stick): each
   entry of PSP/SAVEDATA and PSP/GAME is one unit, and every other file is one. An odd entry
   (owner_read_entries, or a path too long to record) is no unit and goes to `odd` instead, so
   one of them does not hide every other save. The walk stops only where units could be missing
   without a word: a folder it cannot list, or an odd PSP, PSP/SAVEDATA or PSP/GAME. */
static NkMemstickOwnershipResult owner_walk(const char *folder, const char *relative,
                                            OwnerUnits *units, OwnerUnits *odd,
                                            const NkMemstickChangedLook *look, char *err,
                                            size_t err_size) {
    UnitEntries entries = {.look = look};
    if (!owner_read_entries(folder, &entries)) {
        unit_free_entries(&entries);
        layout_error(err, err_size, "SAVES_STICK_UNREADABLE: %s cannot be listed",
                     *relative ? relative : NK_MEMSTICK_STICK_NAME);
        return NK_MEMSTICK_OWNERSHIP_STICK_UNREADABLE;
    }
    const bool savedata = ascii_equal_ignoring_case(relative, "PSP/SAVEDATA");
    const bool game = ascii_equal_ignoring_case(relative, "PSP/GAME");
    NkMemstickOwnershipResult result = NK_MEMSTICK_OWNERSHIP_OK;
    for (size_t i = 0; result == NK_MEMSTICK_OWNERSHIP_OK && i < entries.count; ++i) {
        const UnitEntry *entry = &entries.items[i];
        char from[NK_MAX_PATH];
        NkMemstickOwnedUnit unit = {0};
        int length = snprintf(unit.path, sizeof(unit.path), "%s%s%s", relative,
                              *relative ? "/" : "", entry->name);
        const bool left_out = entry->odd || length <= 0 || (size_t)length >= sizeof(unit.path) ||
                              !layout_join(folder, entry->name, from);
        OwnerUnits *list = left_out ? odd : units;
        if (left_out && owner_path_holds_units(unit.path)) {
            layout_error(err, err_size, "SAVES_STICK_UNREADABLE: %s is a link, or is there twice",
                         unit.path);
            result = NK_MEMSTICK_OWNERSHIP_STICK_UNREADABLE;
        } else if (!left_out && entry->is_dir && !savedata && !game) {
            result = owner_walk(from, unit.path, units, odd, look, err, err_size);
        } else if (list->count >= NK_MEMSTICK_LAYOUT_MAX_BYTES / 70u) {
            /* The first move's own bound on a plan's units. */
            layout_error(err, err_size, "SAVES_STICK_UNREADABLE: too many files");
            result = NK_MEMSTICK_OWNERSHIP_STICK_UNREADABLE;
        } else {
            unit.kind = entry->is_dir ? NK_MEMSTICK_UNIT_TREE : NK_MEMSTICK_UNIT_FILE;
            unit.owner = NK_MEMSTICK_OWNER_UNCLAIMED;
            if (!owner_append(list, &unit)) result = NK_MEMSTICK_OWNERSHIP_IO;
        }
    }
    unit_free_entries(&entries);
    return result;
}

/* Split a unit's path into the plan's parent and name. */
static void owner_split(const char *path, NkMemstickPlanUnit *key) {
    const char *slash = strrchr(path, '/');
    const char *name = slash ? slash + 1 : path;
    size_t parent = slash ? (size_t)(slash - path) : 0u;
    memcpy(key->parent, path, parent);
    key->parent[parent] = '\0';
    memcpy(key->name, name, strlen(name) + 1u);
}

static bool owner_has_name(const char *const *names, size_t count, const char *name) {
    for (size_t i = 0; i < count; ++i) {
        if (ascii_equal_ignoring_case(names[i], name)) return true;
    }
    return false;
}

/* Rule (a): the frozen plan put this unit on the stick from one of the game's old folders. A row
   is on the stick when it was staged, or when it is identical to the staged row and so kept
   once; a differing version went to Kept copies instead. */
static bool owner_rule_plan(const NkMemstickSavePlan *plan, const NkMemstickPlanUnit *key,
                            NkMemstickUnitKind kind, const NkMemstickOwnerGame *game) {
    size_t lo = 0u, hi = plan->unit_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        if (plan_unit_path_order(&plan->units[mid], key) < 0) lo = mid + 1u;
        else hi = mid;
    }
    for (; lo < plan->unit_count && plan_unit_path_order(&plan->units[lo], key) == 0; ++lo) {
        const NkMemstickPlanUnit *row = &plan->units[lo];
        bool on_stick = row->decision == NK_MEMSTICK_PLAN_STAGE ||
                        (row->decision == NK_MEMSTICK_PLAN_DEDUPLICATE &&
                         plan->units[row->copy_of].decision == NK_MEMSTICK_PLAN_STAGE);
        if (on_stick && row->kind == kind &&
            owner_has_name(game->slots, game->slot_count, row->slot)) return true;
    }
    return false;
}

/* The unit a claimed path lies in: PSP/GAME/<folder> for a path inside one, else the path. */
static size_t owner_claimed_unit_length(const char *path) {
    const char *start;
    size_t length;
    if (claims_component_is(path, 0u, "PSP") && claims_component_is(path, 1u, "GAME") &&
        claims_component(path, 2u, &start, &length))
        return (size_t)(start - path) + length;
    return strlen(path);
}

static bool owner_rule_claims(const NkMemstickClaims *claims, const NkMemstickOwnedUnit *unit,
                              const NkMemstickPlanUnit *key, bool savedata) {
    for (size_t i = 0; savedata && i < claims->game_name_count; ++i) {
        if (plan_disc_prefix(key->name, claims->game_names[i])) return true;
    }
    if (savedata && owner_has_name((const char *const *)claims->save_folders,
                                   claims->save_folder_count, key->name)) return true;
    size_t unit_length = strlen(unit->path);
    for (size_t i = 0; i < claims->path_count; ++i) {
        const char *path = claims->paths[i];
        if (owner_claimed_unit_length(path) != unit_length) continue;
        bool same = true;
        for (size_t j = 0; same && j < unit_length; ++j)
            same = ascii_fold((unsigned char)path[j]) == ascii_fold((unsigned char)unit->path[j]);
        if (same) return true;
    }
    return false;
}

typedef struct {
    char **names;
    size_t count;
} OwnerNames;

/* The PSP/SAVEDATA folders Bring In confirmed for one game's old folders. */
typedef struct {
    OwnerNames copied;  /* put on the active stick */
    OwnerNames same;    /* already there with the same bytes */
} OwnerBrought;

static unsigned owner_rules(const NkMemstickSavePlan *plan, const NkMemstickOwnerGame *game,
                            const NkMemstickClaims *claims, const OwnerBrought *brought,
                            const NkMemstickOwnedUnit *unit, const NkMemstickPlanUnit *key) {
    const bool savedata = ascii_equal_ignoring_case(key->parent, "PSP/SAVEDATA");
    unsigned rules = 0u;
    if (owner_rule_plan(plan, key, unit->kind, game)) rules |= NK_MEMSTICK_RULE_PLAN;
    /* Rule (a) also covers a unit Bring In copied onto the stick from the game's old folder. */
    if (savedata && unit->kind == NK_MEMSTICK_UNIT_TREE && brought &&
        owner_has_name((const char *const *)brought->copied.names, brought->copied.count,
                       key->name))
        rules |= NK_MEMSTICK_RULE_PLAN;
    if (savedata && unit->kind == NK_MEMSTICK_UNIT_TREE && brought &&
        owner_has_name((const char *const *)brought->same.names, brought->same.count, key->name))
        rules |= NK_MEMSTICK_RULE_SAME;
    if (savedata && plan_disc_prefix(key->name, game->disc_id))
        rules |= NK_MEMSTICK_RULE_DISC_PREFIX;
    if (claims && owner_rule_claims(claims, unit, key, savedata)) rules |= NK_MEMSTICK_RULE_CLAIMS;
    if (unit->kind == NK_MEMSTICK_UNIT_TREE && ascii_equal_ignoring_case(key->parent, "PSP/GAME") &&
        owner_has_name(game->homebrew_folders, game->homebrew_folder_count, key->name))
        rules |= NK_MEMSTICK_RULE_HOMEBREW;
    return rules;
}

/* Whether `path` lies below the folder `folder`, ASCII case aside. */
static bool owner_path_below(const char *path, const char *folder) {
    while (*folder && ascii_fold((unsigned char)*path) == ascii_fold((unsigned char)*folder)) {
        ++path;
        ++folder;
    }
    return !*folder && *path == '/';
}

/* An odd entry's rules. What a link or a doubled name is cannot be told, so either kind counts,
   and so does what lies below it: a path the game's record claims, and a unit the first move put
   there, which only the plan knows. */
static unsigned owner_odd_rules(const NkMemstickSavePlan *plan, const NkMemstickOwnerGame *game,
                                const NkMemstickClaims *claims, const OwnerBrought *brought,
                                const NkMemstickOwnedUnit *odd, const NkMemstickPlanUnit *key) {
    NkMemstickOwnedUnit unit = *odd;
    unit.kind = NK_MEMSTICK_UNIT_TREE;
    unsigned rules = owner_rules(plan, game, claims, brought, &unit, key);
    unit.kind = NK_MEMSTICK_UNIT_FILE;
    rules |= owner_rules(plan, game, claims, brought, &unit, key);
    for (size_t i = 0; claims && i < claims->path_count; ++i) {
        if (owner_path_below(claims->paths[i], unit.path)) rules |= NK_MEMSTICK_RULE_CLAIMS;
    }
    for (size_t i = 0; !(rules & NK_MEMSTICK_RULE_PLAN) && i < plan->unit_count; ++i) {
        const NkMemstickPlanUnit *row = &plan->units[i];
        if ((ascii_equal_ignoring_case(row->parent, unit.path) ||
             owner_path_below(row->parent, unit.path)) &&
            owner_rule_plan(plan, row, row->kind, game)) rules |= NK_MEMSTICK_RULE_PLAN;
    }
    return rules;
}

static bool owner_game_valid(const NkMemstickOwnerGame *game) {
    if ((game->slot_count && !game->slots) ||
        (game->homebrew_folder_count && !game->homebrew_folders) ||
        game->slot_count > NK_MEMSTICK_LAYOUT_MAX_SOURCES ||
        game->homebrew_folder_count > NK_MEMSTICK_LAYOUT_MAX_SOURCES) return false;
    if (game->claims_id && game->claims_id[0] && !nk_memstick_claims_disc_id_valid(game->claims_id))
        return false;
    if (game->disc_id && game->disc_id[0] &&
        (!component_valid(game->disc_id) || strlen(game->disc_id) >= NK_MAX_DISC_ID_LEN))
        return false;
    for (size_t i = 0; i < game->slot_count; ++i) {
        if (!slot_valid(game->slots[i])) return false;
    }
    for (size_t i = 0; i < game->homebrew_folder_count; ++i) {
        if (!component_valid(game->homebrew_folders[i])) return false;
    }
    return true;
}

void nk_memstick_game_units_free(NkMemstickGameUnits *units) {
    if (!units) return;
    free(units->units);
    free(units->unclaimed);
    free(units->left_out);
    claims_list_free(units->names, units->name_count);
    memset(units, 0, sizeof(*units));
}

static bool owner_add_name(NkMemstickGameUnits *out, const char *name) {
    for (size_t i = 0; i < out->name_count; ++i) {
        if (ascii_equal_ignoring_case(out->names[i], name)) return true;
    }
    char *copy = copy_text(name);
    char **grown = copy ? realloc(out->names, (out->name_count + 1u) * sizeof(*out->names)) : NULL;
    if (!grown) {
        free(copy);
        return false;
    }
    grown[out->name_count++] = copy;
    out->names = grown;
    return true;
}

/* Every library game's claims record. A newer, damaged or unreadable record, or a claims folder
   that is not a plain folder, is a refusal: it could hide an owner. */
static NkMemstickOwnershipResult owner_read_claims(const NkMemstickPaths *paths,
                                                   const NkMemstickOwnerGame *games,
                                                   size_t game_count,
                                                   const NkMemstickChangedLook *look,
                                                   NkMemstickClaims *claims, bool *present,
                                                   char *err, size_t err_size) {
    const bool folder_missing = nk_platform_path_missing(paths->claims);
    if (!folder_missing && !unit_plain_directory(paths->claims)) {
        layout_error(err, err_size, "SAVES_CLAIMS_DAMAGED: %s is not a plain folder",
                     NK_MEMSTICK_CLAIMS_NAME);
        return NK_MEMSTICK_OWNERSHIP_CLAIMS_DAMAGED;
    }
    for (size_t i = 0; !folder_missing && i < game_count; ++i) {
        const char *id = games[i].claims_id;
        if (look_stopped(look)) return NK_MEMSTICK_OWNERSHIP_IO;
        if (!id || !id[0]) continue;
        char file[NK_MAX_PATH];
        if (!nk_memstick_claims_file(paths->saves, id, file)) {
            layout_error(err, err_size, "SAVES_OWNERSHIP_INVALID: no claims record path for %s", id);
            return NK_MEMSTICK_OWNERSHIP_INVALID;
        }
        NkMemstickClaimsResult read = nk_memstick_claims_read_file(file, &claims[i], err, err_size);
        if (read == NK_MEMSTICK_CLAIMS_OK) {
            present[i] = true;
            continue;
        }
        if (read == NK_MEMSTICK_CLAIMS_ABSENT) continue;
        return read == NK_MEMSTICK_CLAIMS_NEWER ? NK_MEMSTICK_OWNERSHIP_CLAIMS_NEWER
             : read == NK_MEMSTICK_CLAIMS_DAMAGED ? NK_MEMSTICK_OWNERSHIP_CLAIMS_DAMAGED
             : NK_MEMSTICK_OWNERSHIP_CLAIMS_UNREADABLE;
    }
    if (err && err_size) err[0] = '\0';
    return NK_MEMSTICK_OWNERSHIP_OK;
}

static void owner_brought_free(OwnerBrought *brought) {
    if (!brought) return;
    claims_list_free(brought->copied.names, brought->copied.count);
    claims_list_free(brought->same.names, brought->same.count);
    memset(brought, 0, sizeof(*brought));
}

static bool owner_brought_add(OwnerNames *list, const char *name) {
    if (owner_has_name((const char *const *)list->names, list->count, name)) return true;
    /* The first move's own bound on a plan's units bounds the receipts too. */
    if (list->count >= NK_MEMSTICK_LAYOUT_MAX_BYTES / 70u) return false;
    char *copy = copy_text(name);
    char **grown = copy ? realloc(list->names, (list->count + 1u) * sizeof(*grown)) : NULL;
    if (!grown) {
        free(copy);
        return false;
    }
    grown[list->count++] = copy;
    list->names = grown;
    return true;
}

/* A completion receipt's file name: 64 lowercase hex digits and ".json". */
static bool owner_receipt_name(const char *name) {
    if (strlen(name) != 69u || strcmp(name + 64, ".json") != 0) return false;
    for (size_t i = 0; i < 64u; ++i) {
        if (!((name[i] >= '0' && name[i] <= '9') || (name[i] >= 'a' && name[i] <= 'f')))
            return false;
    }
    return true;
}

/* Rule (a), Bring In's half: every completion receipt under .nakagawa-migration/bring-in for
   one of the game's old folders whose unit is on the active stick. STAGE put it there. DEDUPLICATE
   found the same bytes there already: the game uses that save, but did not put it there, so its
   receipt alone never lets a removal delete it (NK_MEMSTICK_OWNER_USED). KEEP went to Kept
   copies and gives nothing. A journal folder that
   is not a plain folder, or a receipt that cannot be read or names another folder, refuses the
   reading: it could hide an owner. Other entries (intent.json, a scratch folder) are skipped. */
static NkMemstickOwnershipResult owner_read_brought(const NkMemstickPaths *paths,
                                                    const NkMemstickOwnerGame *game,
                                                    const NkMemstickChangedLook *look,
                                                    OwnerBrought *out, char *err,
                                                    size_t err_size) {
    for (size_t s = 0; s < game->slot_count; ++s) {
        const char *slot = game->slots[s];
        char directory[NK_MAX_PATH];
        if (look_stopped(look)) return NK_MEMSTICK_OWNERSHIP_IO;
        if (!bring_directory(paths, slot, false, directory)) {
            layout_error(err, err_size, "MIGRATION_PLAN_UNREADABLE: the Bring In journal of %s",
                         slot);
            return NK_MEMSTICK_OWNERSHIP_PLAN_UNREADABLE;
        }
        if (nk_platform_path_missing(directory)) continue;
        UnitEntries entries = {.look = look};
        NkMemstickOwnershipResult result = NK_MEMSTICK_OWNERSHIP_OK;
        if (!unit_read_entries(directory, &entries)) result = NK_MEMSTICK_OWNERSHIP_PLAN_UNREADABLE;
        for (size_t i = 0; result == NK_MEMSTICK_OWNERSHIP_OK && i < entries.count; ++i) {
            if (entries.items[i].is_dir || !owner_receipt_name(entries.items[i].name)) continue;
            if (look_stopped(look)) {
                result = NK_MEMSTICK_OWNERSHIP_IO;
                break;
            }
            char path[NK_MAX_PATH], expected[NK_MAX_PATH];
            NkMemstickPlanUnit receipt;
            if (!layout_join(directory, entries.items[i].name, path) ||
                bring_read_record(path, &receipt) != NK_MEMSTICK_COLLISION_COPIED ||
                !ascii_equal_ignoring_case(receipt.slot, slot) ||
                !bring_receipt_path(directory, &receipt, expected) || strcmp(expected, path) != 0) {
                result = NK_MEMSTICK_OWNERSHIP_PLAN_UNREADABLE;
            } else if (receipt.decision != NK_MEMSTICK_PLAN_KEEP &&
                       !owner_brought_add(receipt.decision == NK_MEMSTICK_PLAN_STAGE
                                              ? &out->copied : &out->same, receipt.name)) {
                result = NK_MEMSTICK_OWNERSHIP_IO;
            }
        }
        unit_free_entries(&entries);
        if (result != NK_MEMSTICK_OWNERSHIP_OK) {
            layout_error(err, err_size, "%s: the Bring In journal of %s",
                         result == NK_MEMSTICK_OWNERSHIP_IO ? "SAVES_OWNERSHIP_IO"
                                                            : "MIGRATION_PLAN_UNREADABLE",
                         slot);
            return result;
        }
    }
    return NK_MEMSTICK_OWNERSHIP_OK;
}

/* Sort `units`, or with `odd` the entries the walk left out, into the queried game's (`mine`) and
   the ones no game owns. */
static NkMemstickOwnershipResult owner_sort(const NkMemstickSavePlan *plan,
                                            const NkMemstickOwnerGame *games, size_t game_count,
                                            size_t game, const NkMemstickClaims *claims,
                                            const bool *present, const OwnerBrought *brought,
                                            const OwnerUnits *units, bool odd, OwnerUnits *mine,
                                            OwnerUnits *unclaimed) {
    NkMemstickPlanUnit key;
    for (size_t u = 0; u < units->count; ++u) {
        NkMemstickOwnedUnit unit = units->items[u];
        memset(&key, 0, sizeof(key));
        owner_split(unit.path, &key);
        unsigned rules = 0u;
        bool others = false;
        for (size_t g = 0; g < game_count; ++g) {
            unsigned found = (odd ? owner_odd_rules : owner_rules)(
                plan, &games[g], present[g] ? &claims[g] : NULL, &brought[g], &unit, &key);
            if (g == game) rules = found;
            else if (found) others = true;
        }
        if (!rules && others) continue;
        unit.rules = rules;
        unit.owner = !rules ? NK_MEMSTICK_OWNER_UNCLAIMED
                     : others ? NK_MEMSTICK_OWNER_SHARED
                     : rules == NK_MEMSTICK_RULE_SAME ? NK_MEMSTICK_OWNER_USED
                                                      : NK_MEMSTICK_OWNER_OWN;
        if (odd) owner_printable(unit.path);
        if (!owner_append(rules ? mine : unclaimed, &unit)) return NK_MEMSTICK_OWNERSHIP_IO;
    }
    return NK_MEMSTICK_OWNERSHIP_OK;
}

static NkMemstickOwnershipResult owner_classify(const NkMemstickSavePlan *plan,
                                                const NkMemstickOwnerGame *games,
                                                size_t game_count, size_t game,
                                                const NkMemstickClaims *claims,
                                                const bool *present, const OwnerBrought *brought,
                                                const OwnerUnits *units, const OwnerUnits *odd,
                                                NkMemstickGameUnits *out) {
    OwnerUnits mine = {0}, unclaimed = {0}, left_out = {0};
    NkMemstickOwnershipResult sorted = owner_sort(plan, games, game_count, game, claims, present,
                                                  brought, units, false, &mine, &unclaimed);
    if (sorted == NK_MEMSTICK_OWNERSHIP_OK)
        sorted = owner_sort(plan, games, game_count, game, claims, present, brought, odd, true,
                            &left_out, &left_out);
    if (sorted != NK_MEMSTICK_OWNERSHIP_OK) {
        free(mine.items);
        free(unclaimed.items);
        free(left_out.items);
        return sorted;
    }
    out->left_out = left_out.items;
    out->left_out_count = left_out.count;
    out->names_recorded = present[game] && claims[game].game_name_count > 0u;
    out->units = mine.items;
    out->unit_count = mine.count;
    out->unclaimed = unclaimed.items;
    out->unclaimed_count = unclaimed.count;
    const NkMemstickOwnerGame *queried = &games[game];
    bool named = !queried->disc_id || !queried->disc_id[0] || owner_add_name(out, queried->disc_id);
    for (size_t i = 0; named && present[game] && i < claims[game].game_name_count; ++i)
        named = owner_add_name(out, claims[game].game_names[i]);
    return named ? NK_MEMSTICK_OWNERSHIP_OK : NK_MEMSTICK_OWNERSHIP_IO;
}

NkMemstickOwnershipResult nk_memstick_look_own_folder(const char *folder,
                                                      const NkMemstickChangedLook *look,
                                                      NkMemstickGameUnits *out, char *err,
                                                      size_t err_size) {
    OwnerUnits units = {0}, odd = {0};
    NkMemstickOwnershipResult result = NK_MEMSTICK_OWNERSHIP_OK;
    if (err && err_size) err[0] = '\0';
    if (!out || !folder) return NK_MEMSTICK_OWNERSHIP_INVALID;
    memset(out, 0, sizeof(*out));
    if (!nk_platform_path_missing(folder))
        result = owner_walk(folder, "", &units, &odd, look, err, err_size);
    for (size_t i = 0; i < units.count; ++i) {
        units.items[i].owner = NK_MEMSTICK_OWNER_OWN;
        units.items[i].rules = NK_MEMSTICK_RULE_PLAN;
    }
    for (size_t i = 0; i < odd.count; ++i) {
        odd.items[i].rules = NK_MEMSTICK_RULE_PLAN;
        owner_printable(odd.items[i].path);
    }
    out->units = units.items;
    out->unit_count = units.count;
    out->left_out = odd.items;
    out->left_out_count = odd.count;
    if (result != NK_MEMSTICK_OWNERSHIP_OK) nk_memstick_game_units_free(out);
    return result;
}

NkMemstickOwnershipResult nk_memstick_read_game_units(const char *saves_root,
                                                      const NkMemstickOwnerGame *games,
                                                      size_t game_count, size_t game,
                                                      NkMemstickGameUnits *out, char *err,
                                                      size_t err_size) {
    return nk_memstick_look_game_units(saves_root, games, game_count, game, NULL, out, err, err_size);
}

NkMemstickOwnershipResult nk_memstick_look_game_units(const char *saves_root,
                                                      const NkMemstickOwnerGame *games,
                                                      size_t game_count, size_t game,
                                                      const NkMemstickChangedLook *look,
                                                      NkMemstickGameUnits *out, char *err,
                                                      size_t err_size) {
    if (err && err_size) err[0] = '\0';
    if (out) memset(out, 0, sizeof(*out));
    if (!out || !saves_root || !games || game >= game_count ||
        game_count > NK_MEMSTICK_LAYOUT_MAX_SOURCES) {
        layout_error(err, err_size, "SAVES_OWNERSHIP_INVALID: no saves folder or game");
        return NK_MEMSTICK_OWNERSHIP_INVALID;
    }
    for (size_t i = 0; i < game_count; ++i) {
        if (!owner_game_valid(&games[i])) {
            layout_error(err, err_size, "SAVES_OWNERSHIP_INVALID: library game %u", (unsigned)i);
            return NK_MEMSTICK_OWNERSHIP_INVALID;
        }
    }
    char saves[NK_MAX_PATH];
    NkMemstickPaths paths;
    NkMemstickLayout layout;
    if (!nk_platform_real_path(saves_root, saves, sizeof(saves)) ||
        !nk_memstick_layout_paths(saves, &paths)) {
        layout_error(err, err_size, "SAVES_STICK_NOT_READY: the saves folder cannot be resolved");
        return NK_MEMSTICK_OWNERSHIP_NOT_READY;
    }
    NkMemstickLayoutResult read = nk_memstick_layout_read(saves, &layout, NULL, 0u);
    bool ready = read == NK_MEMSTICK_LAYOUT_OK && layout.state == NK_MEMSTICK_STATE_READY &&
                 unit_plain_directory(paths.stick);
    nk_memstick_layout_free(&layout);
    if (!ready) {
        layout_error(err, err_size, "SAVES_STICK_NOT_READY: %s",
                     read == NK_MEMSTICK_LAYOUT_OK ? "the stick is not ready"
                                                   : nk_memstick_layout_result_code(read));
        return NK_MEMSTICK_OWNERSHIP_NOT_READY;
    }
    NkMemstickSavePlan plan = {0};
    char directory[NK_MAX_PATH], hash[65];
    NkMemstickCollisionResult journal = move_load_plan(&paths, directory, &plan, hash);
    if (journal != NK_MEMSTICK_COLLISION_COPIED) {
        nk_memstick_save_plan_free(&plan);
        layout_error(err, err_size, "MIGRATION_PLAN_UNREADABLE: %s", move_read_error(journal));
        return NK_MEMSTICK_OWNERSHIP_PLAN_UNREADABLE;
    }
    NkMemstickClaims *claims = calloc(game_count, sizeof(*claims));
    bool *present = calloc(game_count, sizeof(*present));
    OwnerBrought *brought = calloc(game_count, sizeof(*brought));
    OwnerUnits units = {0}, odd = {0};
    NkMemstickOwnershipResult result = claims && present && brought ? NK_MEMSTICK_OWNERSHIP_OK
                                                                    : NK_MEMSTICK_OWNERSHIP_IO;
    if (result == NK_MEMSTICK_OWNERSHIP_OK)
        result = owner_read_claims(&paths, games, game_count, look, claims, present, err, err_size);
    for (size_t i = 0; result == NK_MEMSTICK_OWNERSHIP_OK && i < game_count; ++i)
        result = owner_read_brought(&paths, &games[i], look, &brought[i], err, err_size);
    if (result == NK_MEMSTICK_OWNERSHIP_OK)
        result = owner_walk(paths.stick, "", &units, &odd, look, err, err_size);
    if (result == NK_MEMSTICK_OWNERSHIP_OK) {
        result = owner_classify(&plan, games, game_count, game, claims, present, brought,
                                &units, &odd, out);
        if (result != NK_MEMSTICK_OWNERSHIP_OK) {
            nk_memstick_game_units_free(out);
            layout_error(err, err_size, "%s", nk_memstick_ownership_result_code(result));
        }
    }
    if (result == NK_MEMSTICK_OWNERSHIP_IO && err && err_size && !err[0])
        layout_error(err, err_size, "SAVES_OWNERSHIP_IO");
    for (size_t i = 0; claims && i < game_count; ++i) nk_memstick_claims_free(&claims[i]);
    for (size_t i = 0; brought && i < game_count; ++i) owner_brought_free(&brought[i]);
    free(claims);
    free(present);
    free(brought);
    free(units.items);
    free(odd.items);
    nk_memstick_save_plan_free(&plan);
    return result;
}
