/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* lstat is POSIX: without this, -std=c99/c11 on glibc leaves it undeclared. */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "nk_title_manifest.h"
#include "../ui/nk_ui_text.h"
#include "nk_iso.h"
#include "nk_json.h"
#include "nk_platform.h"
#include "nk_shared_helpers.h"
#include <ctype.h>
#include <errno.h>
#include <float.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#if defined(_WIN32) || defined(_WIN64)
#include "nk_win32_path.h"
#else
#include <pthread.h>
#endif

/* Mirrors MAX_TITLE_MODULES in tools/title_manifest.py: the disc module-discovery cap. */
/* The catalog limits come from the generated nk_title_catalog.h, so a manifest
 * this parser accepts always fits the catalog's registry and snapshot copies. */
#define MAX_MODULES NK_TITLE_MAX_MODULES
#define MAX_COMPAT_DISC_IDS NK_TITLE_MAX_COMPATIBLE_DISC_IDS
#define MAX_DISC_BUILDS 16
#define MAX_LOOSE_CONTENT_ROOTS NK_TITLE_MAX_LOOSE_CONTENT_ROOTS
#define MAX_LOOSE_CONTENT_EXCLUDES NK_TITLE_MAX_LOOSE_CONTENT_EXCLUDES
#define NK_MANIFEST_MAX_OVERLAYS NK_TITLE_MAX_OVERLAYS
/* Mirrors text() in tools/title_manifest.py: limits count characters (code points). */
#define NK_MANIFEST_DISPLAY_NAME_MAX_CHARS 128
#define NK_MANIFEST_NOTES_MAX_CHARS 2048

/* The window a guest module's base must lie in: its code and data are both placed there, so a
 * base outside it lets translated code run while every data write is dropped. Mirrors
 * GUEST_MODULE_RAM_LO/HI in tools/title_manifest.py (64 MB models extend user RAM; the runtime
 * arena ends where this window ends). */
#define GUEST_MODULE_RAM_LO 0x08800000u
#define GUEST_MODULE_RAM_HI 0x0C000000u

/* Bounded storage for in-memory registered overlays */
typedef struct {
    char id[65];
    char game_name[65];
    char display_name[NK_MANIFEST_DISPLAY_NAME_MAX_CHARS * 4 + 1];
    NkTitleKind kind;
    char primary_disc_id[17];
    char compat_ids_storage[MAX_COMPAT_DISC_IDS][17];
    const char *compat_id_ptrs[MAX_COMPAT_DISC_IDS + 1];
    uint32_t executable_base;
    uint32_t executable_entry;
    bool has_executable_base;
    bool has_executable_entry;
    uint32_t run_entry;
    char bss_metadata_source[16];
    char data_root[257];
    char loose_root_paths[MAX_LOOSE_CONTENT_ROOTS][241];
    char loose_root_mounts[MAX_LOOSE_CONTENT_ROOTS][241];
    char loose_root_exclude_paths[MAX_LOOSE_CONTENT_ROOTS][MAX_LOOSE_CONTENT_EXCLUDES][241];
    const char *loose_root_exclude_ptrs[MAX_LOOSE_CONTENT_ROOTS][MAX_LOOSE_CONTENT_EXCLUDES];
    NkLooseContentRoot loose_roots[MAX_LOOSE_CONTENT_ROOTS];
    size_t loose_root_count;
    char memory_stick_root[129];
    char hle_profile[65];
    char codegen_profile[65];
    uint32_t expected_data_file_count;
    bool requires_font_firmware;
    bool requires_psmf;
    uint8_t analog_dead_zone_counts;   /* input.analog_dead_zone.counts; 0 when not declared */
    NkModuleDefinition modules[MAX_MODULES];
    char module_names[MAX_MODULES][129];
    int module_count;
    /* disc.builds (#2140), kept as text so a by-value copy of the slot stays valid. */
    char build_sha256[MAX_DISC_BUILDS][65];
    char build_status[MAX_DISC_BUILDS][16];
    char build_label[MAX_DISC_BUILDS][65];
    char build_reason[MAX_DISC_BUILDS][201];
    int build_count;
    NkTitleEntry entry;
} OverlayStorageSlot;

static OverlayStorageSlot s_overlay_slots[NK_MANIFEST_MAX_OVERLAYS];
static int s_overlay_slot_count = 0;

/* Installed into the catalog the first time an overlay is stored, so that
   nk_title_catalog_clear_overlay releases this storage as well as its own
   pointer registry. Without it a manifest reusing a cleared overlay's disc ID
   was still refused as colliding with an overlay the caller had cleared, and
   the fixed slot capacity stayed consumed for the life of the process. */
static bool nk_manifest_reset_overlay_storage(void) {
    if (!s_overlay_slot_count) return false;
    memset(s_overlay_slots, 0, sizeof(s_overlay_slots));
    s_overlay_slot_count = 0;
    return true;
}

/* Point a slot's entry (and its nested pointer arrays) at the slot's own
   storage. A slot is copied by value, so every copy must be re-anchored before
   its entry is used. */
static void overlay_slot_anchor(OverlayStorageSlot *dest) {
    dest->entry.id = dest->id;
    dest->entry.game_name = dest->game_name;
    dest->entry.display_name = dest->display_name;
    dest->entry.kind = dest->kind;
    dest->entry.primary_disc_id = dest->primary_disc_id[0] ? dest->primary_disc_id : NULL;
    for (int c = 0; dest->compat_id_ptrs[c]; c++) {
        dest->compat_id_ptrs[c] = dest->compat_ids_storage[c];
    }
    dest->entry.compatible_disc_ids = dest->compat_id_ptrs[0] ? dest->compat_id_ptrs : NULL;
    dest->entry.executable_base = dest->executable_base;
    dest->entry.executable_entry = dest->executable_entry;
    dest->entry.has_executable_base = dest->has_executable_base;
    dest->entry.has_executable_entry = dest->has_executable_entry;
    dest->entry.run_entry = dest->run_entry;
    dest->entry.bss_metadata_source = dest->bss_metadata_source;
    dest->entry.data_root = dest->data_root;
    for (size_t i = 0; i < dest->loose_root_count; i++) {
        dest->loose_roots[i].root = dest->loose_root_paths[i];
        dest->loose_roots[i].mount = dest->loose_root_mounts[i];
        for (int exclude_index = 0;
             exclude_index < dest->loose_roots[i].exclude_count; exclude_index++) {
            dest->loose_root_exclude_ptrs[i][exclude_index] =
                dest->loose_root_exclude_paths[i][exclude_index];
        }
        dest->loose_roots[i].exclude = dest->loose_roots[i].exclude_count
            ? dest->loose_root_exclude_ptrs[i] : NULL;
    }
    dest->entry.loose_content_roots = dest->loose_root_count ? dest->loose_roots : NULL;
    dest->entry.loose_content_root_count = (int)dest->loose_root_count;
    dest->entry.memory_stick_root = dest->memory_stick_root;
    dest->entry.hle_profile = dest->hle_profile;
    dest->entry.codegen_profile = dest->codegen_profile;
    dest->entry.expected_data_file_count = dest->expected_data_file_count;
    dest->entry.requires_font_firmware = dest->requires_font_firmware;
    dest->entry.requires_psmf = dest->requires_psmf;
    dest->entry.analog_dead_zone_counts = dest->analog_dead_zone_counts;
    for (int m = 0; m < dest->module_count; m++) {
        dest->modules[m].name = dest->module_names[m];
    }
    dest->entry.modules = dest->modules;
    dest->entry.module_count = dest->module_count;
}

/* -----------------------------------------------------------------------------
 * UTF-8 Validator
 * -------------------------------------------------------------------------- */
static inline bool validate_utf8(const uint8_t *s, size_t len) {
    return nk_json_validate_utf8(s, len);
}



/* -----------------------------------------------------------------------------
 * JSON Compatibility Adapters (shared parser in nk_json.h/.c)
 * -------------------------------------------------------------------------- */
static inline void json_free(JsonNode *node) {
    nk_json_free(node);
}

static inline JsonNode *json_parse(const char *src, size_t len, char *err_buf, size_t err_len) {
    return nk_json_parse(src, len, err_buf, err_len);
}

static inline JsonNode *obj_get(const JsonNode *obj, const char *key) {
    return nk_json_obj_get(obj, key);
}

static bool is_valid_identifier(const char *s) {
    if (!s || !*s) return false;
    size_t len = strlen(s);
    if (len < 1 || len > 64) return false;
    char c0 = s[0];
    if (!((c0 >= 'a' && c0 <= 'z') || (c0 >= '0' && c0 <= '9'))) return false;
    for (size_t i = 1; i < len; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')) {
            return false;
        }
    }
    return true;
}

/* Keep the native fallback identical to the generic manager's documented
 * derivation. Explicit manifest game_name values are copied by the caller;
 * this helper only handles older manifests that rely on the version suffix
 * convention. */
static void derive_game_name(const char *id, char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    out[0] = '\0';
    if (!id || !*id) return;

    snprintf(out, out_size, "%s", id);
    size_t len = strlen(out);
    size_t suffix_start = len;
    while (suffix_start > 0) {
        char c = out[suffix_start - 1];
        if (c < '0' || c > '9') break;
        suffix_start--;
    }
    if (suffix_start < len && suffix_start >= 2 &&
        out[suffix_start - 2] == '-' && out[suffix_start - 1] == 'v') {
        out[suffix_start - 2] = '\0';
    }
}

static bool is_valid_disc_id(const char *s) {
    if (!s || strlen(s) != 9) return false;
    for (int i = 0; i < 4; i++) {
        if (s[i] < 'A' || s[i] > 'Z') return false;
    }
    for (int i = 4; i < 9; i++) {
        if (s[i] < '0' || s[i] > '9') return false;
    }
    return true;
}

/* A build digest: 64 lowercase hexadecimal digits (#2140). */
static bool is_build_sha256(const char *s) {
    if (!s || strlen(s) != 64) return false;
    for (int i = 0; i < 64; i++) {
        if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) return false;
    }
    return true;
}

/* Printable ASCII with no leading or trailing space, 1..max bytes. */
static bool is_build_text(const char *s, size_t max) {
    if (!s) return false;
    size_t len = strlen(s);
    if (len < 1 || len > max || s[0] == ' ' || s[len - 1] == ' ') return false;
    for (size_t i = 0; i < len; i++) {
        if ((unsigned char)s[i] < 0x20 || (unsigned char)s[i] > 0x7E) return false;
    }
    return true;
}

static bool check_object_keys(const JsonNode *node, const char *path,
                              const char * const *allowed_keys,
                              const char * const *required_keys,
                              char *err_buf, size_t err_len);

/* disc.builds: the executable builds a title records, each named by a digest,
   a status and a label (#2140). Mirrors validate_disc_builds in
   tools/title_manifest.py. */
static bool manifest_parse_disc_builds(const JsonNode *builds, char *error_buf, size_t error_buf_len) {
    if (!builds || builds->type != JSON_ARRAY) {
        if (error_buf) snprintf(error_buf, error_buf_len, "$.disc.builds: must be an array");
        return false;
    }
    if (builds->u.arr.count < 1 || builds->u.arr.count > MAX_DISC_BUILDS) {
        if (error_buf) snprintf(error_buf, error_buf_len, "$.disc.builds: must contain 1..%d items", MAX_DISC_BUILDS);
        return false;
    }
    static const char * const build_allowed[] = {"executable_sha256", "status", "label", "reason", NULL};
    static const char * const build_required[] = {"executable_sha256", "status", "label", NULL};
    for (size_t b = 0; b < builds->u.arr.count; b++) {
        JsonNode *item = builds->u.arr.items[b];
        char item_path[48];
        snprintf(item_path, sizeof(item_path), "$.disc.builds[%zu]", b);
        if (!check_object_keys(item, item_path, build_allowed, build_required, error_buf, error_buf_len)) {
            return false;
        }
        JsonNode *digest = obj_get(item, "executable_sha256");
        const char *digest_s = nk_json_get_whole_string(digest);
        if (!digest_s || !is_build_sha256(digest_s)) {
            if (error_buf) snprintf(error_buf, error_buf_len,
                "%s.executable_sha256: must be 64 lowercase hexadecimal digits", item_path);
            return false;
        }
        for (size_t prev = 0; prev < b; prev++) {
            JsonNode *other = obj_get(builds->u.arr.items[prev], "executable_sha256");
            if (strcmp(other->u.str_val, digest_s) == 0) {
                if (error_buf) snprintf(error_buf, error_buf_len,
                    "%s.executable_sha256: duplicate build digest", item_path);
                return false;
            }
        }
        JsonNode *status = obj_get(item, "status");
        const char *status_s = nk_json_get_whole_string(status);
        if (!status_s ||
            (strcmp(status_s, "supported") != 0 &&
             strcmp(status_s, "experimental") != 0 &&
             strcmp(status_s, "known-bad") != 0)) {
            if (error_buf) snprintf(error_buf, error_buf_len, "%s.status: unsupported build status", item_path);
            return false;
        }
        JsonNode *label = obj_get(item, "label");
        const char *label_s = nk_json_get_whole_string(label);
        if (!label_s || !is_build_text(label_s, 64)) {
            if (error_buf) snprintf(error_buf, error_buf_len,
                "%s.label: must be 1..64 printable ASCII characters", item_path);
            return false;
        }
        JsonNode *reason = obj_get(item, "reason");
        const char *reason_s = reason ? nk_json_get_whole_string(reason) : NULL;
        if (reason && (!reason_s || !is_build_text(reason_s, 200))) {
            if (error_buf) snprintf(error_buf, error_buf_len,
                "%s.reason: must be 1..200 printable ASCII characters", item_path);
            return false;
        }
        if (!reason && strcmp(status_s, "known-bad") == 0) {
            if (error_buf) snprintf(error_buf, error_buf_len,
                "%s.reason: is required for a known-bad build", item_path);
            return false;
        }
    }
    return true;
}

/* A Windows device name, alone or before an extension ("NUL", "con.txt"), with
 * the blanks Windows drops before the extension ignored ("CON .iso" is CON):
 * CON, PRN, AUX, NUL, CONIN$, CONOUT$, COM1-COM9, LPT1-LPT9, and COM and LPT
 * followed by a superscript one, two or three (U+00B9, U+00B2, U+00B3). The
 * same rule as zip_reserved_device in nk_zip.c and WINDOWS_RESERVED in
 * tools/title_manifest.py. seg holds n bytes of one path component. */
static bool manifest_reserved_device(const char *seg, size_t n) {
    static const char * const names[] = {"CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$"};
    char stem[8];
    size_t len = 0;
    while (len < n && seg[len] != '.') ++len;
    while (len > 0 && seg[len - 1] == ' ') --len;
    if (len < 3 || len > 7) return false;
    for (size_t i = 0; i < len; ++i) {
        char c = seg[i];
        stem[i] = (c >= 'a' && c <= 'z') ? (char)(c - ('a' - 'A')) : c;
    }
    stem[len] = '\0';
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        if (strcmp(stem, names[i]) == 0) return true;
    }
    if (memcmp(stem, "COM", 3) != 0 && memcmp(stem, "LPT", 3) != 0) return false;
    if (len == 4) return stem[3] >= '1' && stem[3] <= '9';
    return len == 5 && (unsigned char)stem[3] == 0xC2u &&
           ((unsigned char)stem[4] == 0xB9u || (unsigned char)stem[4] == 0xB2u ||
            (unsigned char)stem[4] == 0xB3u);
}

static bool is_valid_filename(const char *s) {
    if (!s || !*s) return false;
    size_t len = strlen(s);
    if (len < 1 || len > 128) return false;
    char c0 = s[0];
    if (!isalnum((unsigned char)c0)) return false;
    for (size_t i = 0; i < len; i++) {
        char c = s[i];
        if (!isalnum((unsigned char)c) && c != '.' && c != '_' && c != '-') return false;
    }
    if (s[len - 1] == '.') return false;

    if (manifest_reserved_device(s, len)) return false;
    return true;
}

/* Shared shape rule for relative paths. */
static bool is_valid_relative_path(const char *s, bool allow_plus) {
    if (!s || !*s) return false;
    size_t len = strlen(s);
    if (len > 240) return false;
    if (s[0] == '/' || s[0] == '\\' || strchr(s, '\\') != NULL || strchr(s, ':') != NULL) return false;
    /* Repeated and trailing separators would be empty path components. Reject
       them before splitting so the native parser agrees with the schema parser
       and never normalizes an ambiguous path into a different path. */
    if (s[len - 1] == '/' || strstr(s, "//") != NULL) return false;

    char temp[256];
    snprintf(temp, sizeof(temp), "%s", s);
    /* Split in place rather than with strtok(), whose hidden state is shared by
       every thread. */
    char *token = temp;
    while (token) {
        char *slash = strchr(token, '/');
        if (slash) *slash = '\0';
        if (strcmp(token, "") == 0 || strcmp(token, ".") == 0 || strcmp(token, "..") == 0) return false;
        size_t tlen = strlen(token);
        if (token[tlen - 1] == '.' || token[tlen - 1] == ' ') return false;
        for (size_t i = 0; i < tlen; i++) {
            char c = token[i];
            if (!isalnum((unsigned char)c) && c != '.' && c != '_' && c != '-' &&
                !(allow_plus && c == '+')) return false;
        }
        if (manifest_reserved_device(token, tlen)) return false;
        token = slash ? slash + 1 : NULL;
    }
    return true;
}

/* Title-manifest "make-safe" rule: components are [A-Za-z0-9._-] only. Stays in
 * lockstep with the schema parser (assets/title_manifest.schema.json
 * relativePath) and tools/title_manifest.py portable_path(). */
static bool is_valid_portable_path(const char *s) {
    return is_valid_relative_path(s, false);
}

static bool is_valid_loose_root_path(const char *s) {
    return s && strcmp(s, ".") == 0 ? true : is_valid_portable_path(s);
}

static bool loose_root_paths_overlap(const char *a, const char *b) {
    if (strcmp(a, ".") == 0 || strcmp(b, ".") == 0) return true;
    size_t a_len = strlen(a), b_len = strlen(b);
    size_t common = a_len < b_len ? a_len : b_len;
    for (size_t i = 0; i < common; i++) {
        if (nk_ascii_lower((unsigned char)a[i]) != nk_ascii_lower((unsigned char)b[i]))
            return false;
    }
    return a_len == b_len || (a_len < b_len ? b[a_len] == '/' : a[b_len] == '/');
}

/* Host runtime package artifacts additionally allow '+' in path components
 * because GCC/MSYS2 runtime library names contain it (libstdc++-6.dll,
 * libc++.so). Mirrors _safe_relative() in tools/nk_core/package_cache.py, which
 * inventories these files into the completion manifest; traversal, separators,
 * reserved device names and a trailing dot or space stay rejected. */
static bool is_valid_artifact_path(const char *s) {
    return is_valid_relative_path(s, true);
}

/* filesystem.disc_image is only handed to the runtime (PSP_ISO), never to Make, so its
 * components may carry spaces, brackets and UTF-8 (ordinary dump names). Mirrors
 * tools/title_manifest.py disc_image_path(): Windows-forbidden and control characters,
 * empty/'.'/'..' components, a leading space, a trailing space or dot, and reserved
 * device names stay rejected. */
static bool is_valid_disc_image_path(const char *s) {
    if (!s || !*s) return false;
    size_t len = strlen(s);
    if (len > 240) return false;
    if (s[0] == '/' || s[len - 1] == '/' || strstr(s, "//") != NULL) return false;
    const char *part = s;
    while (*part) {
        const char *end = strchr(part, '/');
        size_t plen = end ? (size_t)(end - part) : strlen(part);
        if (plen == 0) return false;
        if ((plen == 1 && part[0] == '.') || (plen == 2 && part[0] == '.' && part[1] == '.')) return false;
        if (part[0] == ' ' || part[plen - 1] == ' ' || part[plen - 1] == '.') return false;
        for (size_t i = 0; i < plen; i++) {
            unsigned char c = (unsigned char)part[i];
            if (c < 0x20 || c == 0x7f || strchr("<>:\"\\|?*", (int)c) != NULL) return false;
        }
        /* Reserved device name: the text before the first '.', trailing spaces removed. */
        if (manifest_reserved_device(part, plen)) return false;
        part = end ? end + 1 : part + plen;
    }
    return true;
}

static bool is_guest_device_path(const char *s) {
    if (!s || !*s) return false;
    size_t len = strlen(s);
    if (len > 256) return false;
    const char *colon = strchr(s, ':');
    if (!colon || colon[1] != '/') return false;
    static const char * const devices[] = {"disc0", "umd0", "ms0", "flash0", "host0", NULL};
    size_t dlen = (size_t)(colon - s);
    for (int i = 0; devices[i]; i++) {
        if (strlen(devices[i]) == dlen && strncmp(s, devices[i], dlen) == 0) return true;
    }
    return false;
}

/* How a load address was established, as in assets/title_manifest.schema.json. The last class names
   the default load address of a main executable, so a module allows only the ones before it. */
static const char * const k_load_address_evidence[] = {
    "measured-hw", "measured-ppsspp", "provisional", "documented-psp-default"
};
#define EXECUTABLE_EVIDENCE_COUNT (sizeof(k_load_address_evidence) / sizeof(k_load_address_evidence[0]))
#define MODULE_EVIDENCE_COUNT (EXECUTABLE_EVIDENCE_COUNT - 1u)

/* `node` is one of the first `count` classes; if not, the error names `object`'s field and them. */
static bool check_load_address_evidence(const JsonNode *node, const char *object, size_t count,
                                        char *error_buf, size_t error_buf_len) {
    const char *whole = nk_json_get_whole_string(node);
    if (whole) {
        for (size_t i = 0; i < count; i++) {
            if (strcmp(whole, k_load_address_evidence[i]) == 0) return true;
        }
    }
    char allowed[128] = "";
    for (size_t i = 0; i < count; i++) {
        size_t used = strlen(allowed);
        snprintf(allowed + used, sizeof(allowed) - used, "%s%s", i ? ", " : "", k_load_address_evidence[i]);
    }
    if (error_buf) snprintf(error_buf, error_buf_len,
                            "%s.load_address_evidence: unsupported evidence class; allowed: %s",
                            object, allowed);
    return false;
}

static bool parse_uint32(const JsonNode *node, uint32_t *out_val) {
    if (!node) return false;
    if (node->type == JSON_NUMBER) {
        if (!node->u.num.is_integer) return false;
        if (node->u.num.int_val < 0 || node->u.num.int_val > 4294967295LL) return false;
        *out_val = (uint32_t)node->u.num.int_val;
        return true;
    }
    /* An address is a JSON integer, as in the schema and tools/title_manifest.py uint(): a
       "0x..." string is refused, so both parsers accept the same manifests. */
    return false;
}

/* tools/title_manifest.py text(): a string of min..max characters (UTF-8 code points; the JSON
   parser has already validated the encoding), with no leading or trailing space and no control
   character. Returns the reason it is refused, or NULL. */
static const char *manifest_text_problem(const JsonNode *node, size_t min_chars, size_t max_chars) {
    if (!node || node->type != JSON_STRING || !node->u.str_val) return "must be a string";
    const char *whole = nk_json_get_whole_string(node);
    if (!whole) return "must not contain control characters";
    const unsigned char *s = (const unsigned char *)whole;
    size_t len = strlen((const char *)s);
    size_t chars = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] < 0x20) return "must not contain control characters";
        if ((s[i] & 0xC0u) != 0x80u) chars++;
    }
    if (len > 0 && (s[0] == ' ' || s[len - 1] == ' ')) {
        return "must not have leading or trailing whitespace";
    }
    if (chars < min_chars || chars > max_chars) return "length is out of range";
    return NULL;
}

static bool check_object_keys(
    const JsonNode *node,
    const char *path,
    const char * const *allowed_keys,
    const char * const *required_keys,
    char *err_buf,
    size_t err_len
) {
    if (!node || node->type != JSON_OBJECT) {
        if (err_buf) snprintf(err_buf, err_len, "%s: must be an object", path);
        return false;
    }
    for (size_t i = 0; i < node->u.obj.count; i++) {
        const char *k = node->u.obj.members[i].key;
        bool ok = false;
        for (int a = 0; allowed_keys[a]; a++) {
            if (strcmp(k, allowed_keys[a]) == 0) {
                ok = true;
                break;
            }
        }
        if (!ok) {
            if (err_buf) snprintf(err_buf, err_len, "%s: unknown field(s): %s", path, k);
            return false;
        }
    }
    if (required_keys) {
        for (int r = 0; required_keys[r]; r++) {
            if (!obj_get(node, required_keys[r])) {
                if (err_buf) snprintf(err_buf, err_len, "%s: missing required field(s): %s", path, required_keys[r]);
                return false;
            }
        }
    }
    return true;
}

/* State the parse stages share. The stages fill it in order; a later stage
 * reads only what an earlier one stored. */
typedef struct ManifestParse {
    JsonNode *root;
    char *error_buf;
    size_t error_buf_len;
    JsonNode *id_node;
    JsonNode *dn_node;
    JsonNode *gn_node;
    JsonNode *disc_node;
    JsonNode *mods_node;
    JsonNode *dr_node;
    JsonNode *ms_node;
    JsonNode *hle_node;
    JsonNode *cg_node;
    NkTitleKind kind;
    uint32_t exe_base;
    uint32_t exe_entry;
    uint32_t ram_mib;
    const char *bss_src;
    char loose_root_paths[MAX_LOOSE_CONTENT_ROOTS][241];
    char loose_root_mounts[MAX_LOOSE_CONTENT_ROOTS][241];
    char loose_root_excludes[MAX_LOOSE_CONTENT_ROOTS][MAX_LOOSE_CONTENT_EXCLUDES][241];
    size_t loose_root_exclude_counts[MAX_LOOSE_CONTENT_ROOTS];
    bool loose_root_skip_primary[MAX_LOOSE_CONTENT_ROOTS];
    uint32_t loose_root_precedence[MAX_LOOSE_CONTENT_ROOTS];
    size_t loose_root_count;
    bool has_font_feature;
    bool has_psmf_feature;
    uint8_t analog_dead_zone_counts;
    uint32_t expected_file_count;
    uint32_t fallback_entry;
} ManifestParse;

/* Root keys, schema version, id, names and kind (checks 1-5). */
static bool manifest_parse_identity(ManifestParse *mp) {
    char *error_buf = mp->error_buf;
    size_t error_buf_len = mp->error_buf_len;
    JsonNode *root = mp->root;
    /* 1. Root keys validation */
    static const char * const allowed_root_keys[] = {
        "schema_version", "id", "display_name", "kind", "disc", "executable",
        "modules", "filesystem", "hle_profile", "feature_requirements",
        "compatibility_manifest", "verification_profile", "codegen_profile", "notes",
        "runtime_contract", "profile_zero", "runtime_bindings", "game_name", "input", NULL
    };
    static const char * const required_root_keys[] = {
        "schema_version", "id", "display_name", "kind", "executable",
        "modules", "filesystem", "hle_profile", "feature_requirements",
        "verification_profile", NULL
    };

    if (!check_object_keys(root, "$", allowed_root_keys, required_root_keys, error_buf, error_buf_len)) {
        return false;
    }

    /* 2. schema_version == 1 */
    JsonNode *sv_node = obj_get(root, "schema_version");
    if (sv_node->type != JSON_NUMBER || !sv_node->u.num.is_integer || sv_node->u.num.int_val != 1) {
        if (error_buf) snprintf(error_buf, error_buf_len, "$.schema_version: only schema version 1 is supported");
        return false;
    }

    /* 3. id: valid identifier */
    mp->id_node = obj_get(root, "id");
    /* A title id is one character shorter than the other identifiers: the player's
     * title_id buffers hold NK_TITLE_ID_MAX_CHARS and a terminator. */
    const char *id_s = nk_json_get_whole_string(mp->id_node);
    if (!id_s || !is_valid_identifier(id_s) ||
        strlen(id_s) > NK_TITLE_ID_MAX_CHARS) {
        if (error_buf) snprintf(error_buf, error_buf_len, "$.id: must match ^[a-z0-9][a-z0-9._-]{0,62}$");
        return false;
    }

    /* 4. display_name */
    mp->dn_node = obj_get(root, "display_name");
    const char *dn_problem = manifest_text_problem(mp->dn_node, 1, NK_MANIFEST_DISPLAY_NAME_MAX_CHARS);
    if (dn_problem) {
        if (error_buf) snprintf(error_buf, error_buf_len, "$.display_name: %s (1..%d characters)",
                                dn_problem, NK_MANIFEST_DISPLAY_NAME_MAX_CHARS);
        return false;
    }

    /* 4b. game_name: optional explicit build-name declaration (issue #196).
     * The manager accepts -GameName, this field, or a portable id derivation —
     * never an id-prefix mint. Same identifier contract as $.id. */
    mp->gn_node = obj_get(root, "game_name");
    if (mp->gn_node) {
        const char *gn_s = nk_json_get_whole_string(mp->gn_node);
        if (!gn_s || !is_valid_identifier(gn_s)) {
            if (error_buf) snprintf(error_buf, error_buf_len, "$.game_name: must match ^[a-z0-9][a-z0-9._-]{0,63}$");
            return false;
        }
    }

    /* 5. kind */
    JsonNode *kind_node = obj_get(root, "kind");
    const char *kind_s = nk_json_get_whole_string(kind_node);
    if (!kind_s) {
        if (error_buf) snprintf(error_buf, error_buf_len, "$.kind: must be a string");
        return false;
    }
    if (strcmp(kind_s, "retail") == 0) mp->kind = NK_TITLE_KIND_RETAIL;
    else if (strcmp(kind_s, "synthetic") == 0) mp->kind = NK_TITLE_KIND_SYNTHETIC;
    else if (strcmp(kind_s, "homebrew") == 0) mp->kind = NK_TITLE_KIND_HOMEBREW;
    else {
        if (error_buf) snprintf(error_buf, error_buf_len, "$.kind: unsupported title kind '%s'", kind_s);
        return false;
    }
    return true;
}

/* The disc object: required for retail, forbidden otherwise (check 6). */
static bool manifest_parse_disc(ManifestParse *mp) {
    char *error_buf = mp->error_buf;
    size_t error_buf_len = mp->error_buf_len;
    JsonNode *root = mp->root;
    JsonNode *kind_node = obj_get(root, "kind");
    /* 6. disc object validation */
    mp->disc_node = obj_get(root, "disc");
    if (mp->kind == NK_TITLE_KIND_RETAIL) {
        if (!mp->disc_node || mp->disc_node->type != JSON_OBJECT) {
            if (error_buf) snprintf(error_buf, error_buf_len, "$: retail kind requires disc object");
            return false;
        }
        static const char * const allowed_disc_keys[] = {
            "id", "region", "revision_policy", "compatible_revisions",
            "require_local_compatibility_record", "builds", NULL
        };
        static const char * const required_disc_keys[] = {"id", "region", "revision_policy", NULL};
        if (!check_object_keys(mp->disc_node, "$.disc", allowed_disc_keys, required_disc_keys, error_buf, error_buf_len)) {
            return false;
        }

        JsonNode *disc_id_node = obj_get(mp->disc_node, "id");
        const char *disc_id_s = nk_json_get_whole_string(disc_id_node);
        if (!disc_id_s || !is_valid_disc_id(disc_id_s)) {
            if (error_buf) snprintf(error_buf, error_buf_len, "$.disc.id: must match a nine-character PSP disc ID such as TEST00001");
            return false;
        }

        JsonNode *reg_node = obj_get(mp->disc_node, "region");
        const char *reg = nk_json_get_whole_string(reg_node);
        if (!reg) {
            if (error_buf) snprintf(error_buf, error_buf_len, "$.disc.region: must be a string");
            return false;
        }
        if (strcmp(reg, "JP") != 0 && strcmp(reg, "NA") != 0 && strcmp(reg, "EU") != 0 &&
            strcmp(reg, "KR") != 0 && strcmp(reg, "ASIA") != 0 && strcmp(reg, "OTHER") != 0) {
            if (error_buf) snprintf(error_buf, error_buf_len, "$.disc.region: unsupported region");
            return false;
        }

        JsonNode *pol_node = obj_get(mp->disc_node, "revision_policy");
        const char *pol = nk_json_get_whole_string(pol_node);
        if (!pol) {
            if (error_buf) snprintf(error_buf, error_buf_len, "$.disc.revision_policy: must be a string");
            return false;
        }
        if (strcmp(pol, "exact-disc-id") != 0 && strcmp(pol, "explicit-compatible-revisions") != 0) {
            if (error_buf) snprintf(error_buf, error_buf_len, "$.disc.revision_policy: unsupported revision policy");
            return false;
        }
        JsonNode *local_record_node = obj_get(mp->disc_node, "require_local_compatibility_record");
        if (local_record_node && local_record_node->type != JSON_BOOL) {
            if (error_buf) snprintf(error_buf, error_buf_len,
                "$.disc.require_local_compatibility_record: must be a boolean");
            return false;
        }

        JsonNode *builds_node = obj_get(mp->disc_node, "builds");
        if (builds_node && !manifest_parse_disc_builds(builds_node, error_buf, error_buf_len)) {
            return false;
        }

        JsonNode *cr_node = obj_get(mp->disc_node, "compatible_revisions");
        if (strcmp(pol, "exact-disc-id") == 0) {
            if (cr_node) {
                if (error_buf) snprintf(error_buf, error_buf_len, "$.disc.compatible_revisions: is forbidden for exact-disc-id policy");
                return false;
            }
        } else {
            if (!cr_node || cr_node->type != JSON_ARRAY) {
                if (error_buf) snprintf(error_buf, error_buf_len, "$.disc.compatible_revisions: is required for explicit-compatible-revisions");
                return false;
            }
            if (cr_node->u.arr.count < 1 || cr_node->u.arr.count > MAX_COMPAT_DISC_IDS) {
                if (error_buf) snprintf(error_buf, error_buf_len, "$.disc.compatible_revisions: must contain 1..%d items", MAX_COMPAT_DISC_IDS);
                return false;
            }
            for (size_t c = 0; c < cr_node->u.arr.count; c++) {
                JsonNode *citem = cr_node->u.arr.items[c];
                const char *citem_s = nk_json_get_whole_string(citem);
                if (!citem_s || !is_valid_disc_id(citem_s)) {
                    if (error_buf) snprintf(error_buf, error_buf_len, "$.disc.compatible_revisions[%zu]: must be a distinct PSP disc ID", c);
                    return false;
                }
                if (strcmp(citem_s, disc_id_s) == 0) {
                    if (error_buf) snprintf(error_buf, error_buf_len, "$.disc.compatible_revisions[%zu]: must be a distinct PSP disc ID from primary", c);
                    return false;
                }
                for (size_t prev = 0; prev < c; prev++) {
                    if (strcmp(cr_node->u.arr.items[prev]->u.str_val, citem_s) == 0) {
                        if (error_buf) snprintf(error_buf, error_buf_len, "$.disc.compatible_revisions[%zu]: duplicate disc ID", c);
                        return false;
                    }
                }
            }
        }
    } else {
        if (mp->disc_node) {
            if (error_buf) snprintf(error_buf, error_buf_len, "$.disc: disc object is forbidden for non-retail kind '%s'", kind_node->u.str_val);
            return false;
        }
    }
    return true;
}

/* The executable object and its extra spans (check 7). */
static bool manifest_parse_executable(ManifestParse *mp) {
    char *error_buf = mp->error_buf;
    size_t error_buf_len = mp->error_buf_len;
    JsonNode *root = mp->root;
    /* 7. executable validation */
    JsonNode *exe_node = obj_get(root, "executable");
    static const char * const allowed_exe_keys[] = {
        "base", "entry", "bss_metadata_source", "extra_executable_spans",
        "load_address", "load_address_evidence", "ram_mib", NULL
    };
    static const char * const required_exe_keys[] = {
        "base", "entry", "bss_metadata_source", "extra_executable_spans", NULL
    };
    if (!check_object_keys(exe_node, "$.executable", allowed_exe_keys,
                           required_exe_keys, error_buf, error_buf_len)) {
        return false;
    }
    if (!parse_uint32(obj_get(exe_node, "base"), &mp->exe_base)) {
        if (error_buf) snprintf(error_buf, error_buf_len, "$.executable.base: invalid base address");
        return false;
    }
    if (!parse_uint32(obj_get(exe_node, "entry"), &mp->exe_entry)) {
        if (error_buf) snprintf(error_buf, error_buf_len, "$.executable.entry: invalid entry address");
        return false;
    }
    JsonNode *ram = obj_get(exe_node, "ram_mib");
    mp->ram_mib = 32;
    if (ram) {
        const char *disc = mp->disc_node ? nk_json_get_whole_string(obj_get(mp->disc_node, "id")) : NULL;
        if (!parse_uint32(ram, &mp->ram_mib) ||
            (mp->ram_mib != 64 && !(mp->ram_mib == 76 && disc &&
              (!strcmp(disc, "ULJM05277") || !strcmp(disc, "ULJM05353"))))) {
            if (error_buf) snprintf(error_buf, error_buf_len, "$.executable.ram_mib: unsupported RAM size for this disc");
            return false;
        }
    }
    JsonNode *load_address_node = obj_get(exe_node, "load_address");
    JsonNode *load_address_evidence_node = obj_get(exe_node, "load_address_evidence");
    if (load_address_node) {
        uint32_t load_address = 0;
        if (!parse_uint32(load_address_node, &load_address)) {
            if (error_buf) snprintf(error_buf, error_buf_len,
                                    "$.executable.load_address: invalid address");
            return false;
        }
        if (mp->exe_base != load_address) {
            if (error_buf) snprintf(error_buf, error_buf_len,
                                    "$.executable.base: must match load_address when a main executable load binding is declared");
            return false;
        }
        if (!check_load_address_evidence(load_address_evidence_node, "$.executable",
                                         EXECUTABLE_EVIDENCE_COUNT, error_buf, error_buf_len)) {
            return false;
        }
    } else if (load_address_evidence_node) {
        if (error_buf) snprintf(error_buf, error_buf_len,
                                "$.executable.load_address_evidence: requires load_address");
        return false;
    }
    JsonNode *bss_node = obj_get(exe_node, "bss_metadata_source");
    mp->bss_src = nk_json_get_whole_string(bss_node);
    if (!mp->bss_src) {
        if (error_buf) snprintf(error_buf, error_buf_len, "$.executable.bss_metadata_source: must be a string");
        return false;
    }
    if (strcmp(mp->bss_src, "elf") != 0 && strcmp(mp->bss_src, "psp-header") != 0 && strcmp(mp->bss_src, "none") != 0) {
        if (error_buf) snprintf(error_buf, error_buf_len, "$.executable.bss_metadata_source: unsupported metadata source");
        return false;
    }
    JsonNode *spans_node = obj_get(exe_node, "extra_executable_spans");
    if (!spans_node || spans_node->type != JSON_ARRAY) {
        if (error_buf) snprintf(error_buf, error_buf_len, "$.executable.extra_executable_spans: must be an array");
        return false;
    }
    if (spans_node->u.arr.count > 64) {
        if (error_buf) snprintf(error_buf, error_buf_len, "$.executable.extra_executable_spans: contains %zu items; maximum is 64", spans_node->u.arr.count);
        return false;
    }
    for (size_t s = 0; s < spans_node->u.arr.count; s++) {
        JsonNode *span = spans_node->u.arr.items[s];
        static const char * const span_keys[] = {"start", "end", NULL};
        char span_path[64];
        snprintf(span_path, sizeof(span_path), "$.executable.extra_executable_spans[%zu]", s);
        if (!check_object_keys(span, span_path, span_keys, span_keys, error_buf, error_buf_len)) {
            return false;
        }
        uint32_t s_start = 0;
        uint32_t s_end = 0;
        if (!parse_uint32(obj_get(span, "start"), &s_start) || !parse_uint32(obj_get(span, "end"), &s_end) || s_end <= s_start) {
            if (error_buf) snprintf(error_buf, error_buf_len, "%s: end must be greater than start", span_path);
            return false;
        }
    }
    return true;
}

/* The module list (check 8). */
static bool manifest_parse_modules(ManifestParse *mp) {
    char *error_buf = mp->error_buf;
    size_t error_buf_len = mp->error_buf_len;
    JsonNode *root = mp->root;
    /* 8. modules validation */
    mp->mods_node = obj_get(root, "modules");
    if (!mp->mods_node || mp->mods_node->type != JSON_ARRAY) {
        if (error_buf) snprintf(error_buf, error_buf_len, "$.modules: must be an array");
        return false;
    }
    if (mp->mods_node->u.arr.count > MAX_MODULES) {
        if (error_buf) snprintf(error_buf, error_buf_len, "$.modules: contains %zu modules; maximum is %d", mp->mods_node->u.arr.count, MAX_MODULES);
        return false;
    }
    /* guest_path and load_address_evidence are optional schema v1 module declarations: the
       manifest names where a guest module's image lives on the PSP's own device tree, and how
       its base was established. Both are part of the schema and are validated by the Python
       parser, so they belong in the accepted set here rather than being rejected as unknown
       fields -- rejecting them made the two parsers disagree on any manifest that uses them. */
    static const char * const allowed_mod_keys[] = {"name", "load_address", "required", "role",
                                                    "guest_path", "load_address_evidence",
                                                    "placement", NULL};
    static const char * const required_mod_keys[] = {"name", "required", "role", NULL};
    for (size_t i = 0; i < mp->mods_node->u.arr.count; i++) {
        JsonNode *m = mp->mods_node->u.arr.items[i];
        char mod_path[64];
        snprintf(mod_path, sizeof(mod_path), "$.modules[%zu]", i);
        if (!check_object_keys(m, mod_path, allowed_mod_keys, required_mod_keys, error_buf, error_buf_len)) {
            return false;
        }
        JsonNode *mname = obj_get(m, "name");
        const char *mname_s = nk_json_get_whole_string(mname);
        if (!mname_s || !is_valid_filename(mname_s)) {
            if (error_buf) snprintf(error_buf, error_buf_len, "$.modules[%zu].name: must be a portable module filename without path separators", i);
            return false;
        }
        /* Check case-insensitive duplicate module names */
        for (size_t prev = 0; prev < i; prev++) {
            JsonNode *pm = mp->mods_node->u.arr.items[prev];
            JsonNode *pname = obj_get(pm, "name");
            if (pname && pname->type == JSON_STRING) {
                if (nk_ascii_casecmp(pname->u.str_val, mname_s) == 0)
                {
                    if (error_buf) snprintf(error_buf, error_buf_len, "$.modules[%zu].name: duplicate module name under case-insensitive comparison", i);
                    return false;
                }
            }
        }

        JsonNode *req_node = obj_get(m, "required");
        if (!req_node || req_node->type != JSON_BOOL) {
            if (error_buf) snprintf(error_buf, error_buf_len, "$.modules[%zu].required: must be a boolean", i);
            return false;
        }

        JsonNode *role_node = obj_get(m, "role");
        const char *role_str = nk_json_get_whole_string(role_node);
        if (!role_str) {
            if (error_buf) snprintf(error_buf, error_buf_len, "$.modules[%zu].role: must be a string", i);
            return false;
        }
        if (strcmp(role_str, "guest-prx") != 0 && strcmp(role_str, "hle-capability") != 0 && strcmp(role_str, "optional-guest-prx") != 0) {
            if (error_buf) snprintf(error_buf, error_buf_len, "$.modules[%zu].role: unsupported module role", i);
            return false;
        }
        if (strcmp(role_str, "optional-guest-prx") == 0 && req_node->u.bool_val) {
            if (error_buf) snprintf(error_buf, error_buf_len, "$.modules[%zu]: optional-guest-prx cannot be marked required", i);
            return false;
        }
        if (strcmp(role_str, "hle-capability") == 0 && !req_node->u.bool_val) {
            if (error_buf) snprintf(error_buf, error_buf_len, "$.modules[%zu]: hle-capability must be marked required", i);
            return false;
        }
        /* placement "runtime": the module carries no address; it is translated position-
           independently and laid out by the guest allocator when the game loads it. Absent
           or "fixed" keeps the manifest load_address contract below. Mirrors
           validate_modules in tools/title_manifest.py. */
        bool runtime_placed = false;
        JsonNode *placement_node = obj_get(m, "placement");
        if (placement_node) {
            const char *placement_s = nk_json_get_whole_string(placement_node);
            if (!placement_s ||
                (strcmp(placement_s, "fixed") != 0 &&
                 strcmp(placement_s, "runtime") != 0)) {
                if (error_buf) snprintf(error_buf, error_buf_len, "$.modules[%zu].placement: unsupported module placement", i);
                return false;
            }
            runtime_placed = strcmp(placement_s, "runtime") == 0;
        }
        uint32_t mod_addr = 0;
        if (runtime_placed) {
            if (strcmp(role_str, "guest-prx") != 0 && strcmp(role_str, "optional-guest-prx") != 0) {
                if (error_buf) snprintf(error_buf, error_buf_len, "$.modules[%zu].placement: only a guest module is placed by the runtime", i);
                return false;
            }
            if (obj_get(m, "load_address") || obj_get(m, "load_address_evidence")) {
                if (error_buf) snprintf(error_buf, error_buf_len, "$.modules[%zu].load_address: a runtime-placed module has no manifest load address", i);
                return false;
            }
        } else {
            if (!parse_uint32(obj_get(m, "load_address"), &mod_addr)) {
                if (error_buf) snprintf(error_buf, error_buf_len, "$.modules[%zu].load_address: invalid address", i);
                return false;
            }
            for (size_t prev = 0; prev < i; prev++) {
                uint32_t prev_addr = 0;
                if (parse_uint32(obj_get(mp->mods_node->u.arr.items[prev], "load_address"), &prev_addr)) {
                    if (prev_addr == mod_addr) {
                        if (error_buf) snprintf(error_buf, error_buf_len, "$.modules[%zu].load_address: duplicate module load address", i);
                        return false;
                    }
                }
            }
        }
        if (!runtime_placed &&
            (strcmp(role_str, "guest-prx") == 0 || strcmp(role_str, "optional-guest-prx") == 0)) {
            /* A guest module's code AND data live at load_address, so it must be real user RAM:
               a base outside it lets translated code run while every data write is dropped (the
               late-PRX bases once sat at 0x322xxxxx). The Python parser enforces the same window. */
            uint32_t end = mp->ram_mib == 76 ? 0x0cc00000u : GUEST_MODULE_RAM_HI;
            if (mod_addr < GUEST_MODULE_RAM_LO || mod_addr >= end) {
                if (error_buf) snprintf(error_buf, error_buf_len, "$.modules[%zu].load_address: guest module base must lie in user RAM [0x%08x, 0x%08x)", i, GUEST_MODULE_RAM_LO, end);
                return false;
            }
        }
        JsonNode *gpath_node = obj_get(m, "guest_path");
        if (gpath_node) {
            const char *gpath_s = nk_json_get_whole_string(gpath_node);
            if (!gpath_s || !is_guest_device_path(gpath_s)) {
                if (error_buf) snprintf(error_buf, error_buf_len, "$.modules[%zu].guest_path: must be an absolute PSP device path (e.g. disc0:/...)", i);
                return false;
            }
        }
        JsonNode *evidence_node = obj_get(m, "load_address_evidence");
        if (evidence_node && !check_load_address_evidence(evidence_node, mod_path, MODULE_EVIDENCE_COUNT,
                                                          error_buf, error_buf_len)) {
            return false;
        }
    }
    return true;
}

/* The filesystem object, without loose content roots (check 9). */
static bool manifest_parse_filesystem(ManifestParse *mp) {
    char *error_buf = mp->error_buf;
    size_t error_buf_len = mp->error_buf_len;
    JsonNode *root = mp->root;
    /* 9. filesystem validation */
    JsonNode *fs_node = obj_get(root, "filesystem");
    /* executable/module_dir/psp_header/disc_image are optional input-location declarations
     * (issue #196): a manifest declares where its private inputs live.
     * The runtime consumes only the required runtime-filesystem contract today;
     * the optional declarations are accepted (and validated) for tool parity. */
    static const char * const allowed_fs_keys[] = {"data_root", "memory_stick_root", "device_prefixes", "executable", "module_dir", "psp_header", "disc_image", "loose_content_roots", NULL};
    static const char * const required_fs_keys[] = {"data_root", "memory_stick_root", "device_prefixes", NULL};
    if (!check_object_keys(fs_node, "$.filesystem", allowed_fs_keys, required_fs_keys, error_buf, error_buf_len)) {
        return false;
    }
    mp->dr_node = obj_get(fs_node, "data_root");
    mp->ms_node = obj_get(fs_node, "memory_stick_root");
    const char *dr_s = nk_json_get_whole_string(mp->dr_node);
    if (!dr_s || (dr_s[0] && !is_valid_portable_path(dr_s))) {
        if (error_buf) snprintf(error_buf, error_buf_len,
            "$.filesystem.data_root: must be empty or a portable relative POSIX-style path");
        return false;
    }
    const char *ms_s = nk_json_get_whole_string(mp->ms_node);
    if (!ms_s || !is_valid_portable_path(ms_s)) {
        if (error_buf) snprintf(error_buf, error_buf_len, "$.filesystem.memory_stick_root: must be a portable relative POSIX-style path");
        return false;
    }
    {
        /* Paths the manager hands to Make keep the strict Make-safe component rule. */
        static const char * const optional_fs_paths[] = {"executable", "module_dir", "psp_header"};
        for (int oi = 0; oi < 3; oi++) {
            JsonNode *opt_node = obj_get(fs_node, optional_fs_paths[oi]);
            if (opt_node) {
                const char *opt_s = nk_json_get_whole_string(opt_node);
                if (!opt_s || !is_valid_portable_path(opt_s)) {
                    if (error_buf) snprintf(error_buf, error_buf_len,
                        "$.filesystem.%s: must be a portable relative POSIX-style path", optional_fs_paths[oi]);
                    return false;
                }
            }
        }
        JsonNode *disc_image_node = obj_get(fs_node, "disc_image");
        if (disc_image_node) {
            const char *disc_image_s = nk_json_get_whole_string(disc_image_node);
            if (!disc_image_s || !is_valid_disc_image_path(disc_image_s)) {
                if (error_buf) snprintf(error_buf, error_buf_len,
                    "$.filesystem.disc_image: must be a relative POSIX-style path without Windows-forbidden characters");
                return false;
            }
        }
    }
    JsonNode *pfx_node = obj_get(fs_node, "device_prefixes");
    if (!pfx_node || pfx_node->type != JSON_ARRAY) {
        if (error_buf) snprintf(error_buf, error_buf_len, "$.filesystem.device_prefixes: must be an array");
        return false;
    }
    if (pfx_node->u.arr.count > 16) {
        if (error_buf) snprintf(error_buf, error_buf_len, "$.filesystem.device_prefixes: contains %zu items; maximum is 16", pfx_node->u.arr.count);
        return false;
    }
    for (size_t p = 0; p < pfx_node->u.arr.count; p++) {
        JsonNode *item = pfx_node->u.arr.items[p];
        const char *ps = nk_json_get_whole_string(item);
        if (!ps) {
            if (error_buf) snprintf(error_buf, error_buf_len, "$.filesystem.device_prefixes[%zu]: must be a string", p);
            return false;
        }
        size_t plen = strlen(ps);
        if (plen < 2 || plen > 17 || ps[plen - 1] != ':' || !isalpha((unsigned char)ps[0])) {
            if (error_buf) snprintf(error_buf, error_buf_len, "$.filesystem.device_prefixes[%zu]: must look like host0: or ms0:", p);
            return false;
        }
        for (size_t prev = 0; prev < p; prev++) {
            if (nk_ascii_casecmp(pfx_node->u.arr.items[prev]->u.str_val, ps) == 0)
            {
                if (error_buf) snprintf(error_buf, error_buf_len, "$.filesystem.device_prefixes[%zu]: duplicate device prefix", p);
                return false;
            }
        }
    }
    return true;
}

/* The optional loose content roots, canonicalised by precedence (check 9). */
static bool manifest_parse_loose_roots(ManifestParse *mp) {
    char *error_buf = mp->error_buf;
    size_t error_buf_len = mp->error_buf_len;
    JsonNode *root = mp->root;
    JsonNode *fs_node = obj_get(root, "filesystem");
    JsonNode *loose_node = obj_get(fs_node, "loose_content_roots");
    if (loose_node) {
        if (loose_node->type != JSON_ARRAY) {
            if (error_buf) snprintf(error_buf, error_buf_len,
                                    "$.filesystem.loose_content_roots: must be an array");
            return false;
        }
        if (loose_node->u.arr.count > MAX_LOOSE_CONTENT_ROOTS) {
            if (error_buf) snprintf(error_buf, error_buf_len,
                                    "$.filesystem.loose_content_roots: contains %zu items; maximum is %d",
                                    loose_node->u.arr.count, MAX_LOOSE_CONTENT_ROOTS);
            return false;
        }
        static const char * const allowed_root_keys[] = {
            "root", "mount", "precedence", "skip_primary_root", "exclude", NULL
        };
        static const char * const required_root_keys[] = {"root", "mount", "precedence", NULL};
        for (size_t i = 0; i < loose_node->u.arr.count; i++) {
            char item_path[96];
            snprintf(item_path, sizeof(item_path), "$.filesystem.loose_content_roots[%zu]", i);
            JsonNode *item = loose_node->u.arr.items[i];
            if (!check_object_keys(item, item_path, allowed_root_keys,
                                   required_root_keys, error_buf, error_buf_len)) {
                return false;
            }
            JsonNode *root_path = obj_get(item, "root");
            JsonNode *mount = obj_get(item, "mount");
            JsonNode *priority = obj_get(item, "precedence");
            JsonNode *skip_primary_node = obj_get(item, "skip_primary_root");
            JsonNode *exclude_node = obj_get(item, "exclude");
            const char *root_s = nk_json_get_whole_string(root_path);
            if (!root_s || strlen(root_s) > 240 || !is_valid_loose_root_path(root_s)) {
                if (error_buf) snprintf(error_buf, error_buf_len,
                    "%.72s.root: must be '.' or a portable relative POSIX-style path without traversal",
                    item_path);
                return false;
            }
            const char *mount_s = nk_json_get_whole_string(mount);
            if (!mount_s || strlen(mount_s) > 240 ||
                (mount_s[0] && !is_valid_portable_path(mount_s))) {
                if (error_buf) snprintf(error_buf, error_buf_len,
                    "%.72s.mount: must be empty or a portable relative POSIX-style path",
                    item_path);
                return false;
            }
            uint32_t precedence = 0;
            if (!parse_uint32(priority, &precedence) || precedence > 65535u) {
                if (error_buf) snprintf(error_buf, error_buf_len,
                    "%.72s.precedence: must be an integer in range 0..65535", item_path);
                return false;
            }
            bool skip_primary = strcmp(root_s, ".") == 0;
            if (skip_primary_node) {
                if (skip_primary_node->type != JSON_BOOL) {
                    if (error_buf) snprintf(error_buf, error_buf_len,
                        "%.72s.skip_primary_root: must be a boolean", item_path);
                    return false;
                }
                skip_primary = skip_primary_node->u.bool_val;
            }
            if (skip_primary != (strcmp(root_s, ".") == 0)) {
                if (error_buf) snprintf(error_buf, error_buf_len,
                    "%.72s.skip_primary_root: must be true exactly when root is '.'",
                    item_path);
                return false;
            }
            if (exclude_node && exclude_node->type != JSON_ARRAY) {
                if (error_buf) snprintf(error_buf, error_buf_len,
                    "%.72s.exclude: must be an array", item_path);
                return false;
            }
            size_t exclude_count = exclude_node ? exclude_node->u.arr.count : 0u;
            if (exclude_count > MAX_LOOSE_CONTENT_EXCLUDES) {
                if (error_buf) snprintf(error_buf, error_buf_len,
                    "%.72s.exclude: contains %zu items; maximum is %d",
                    item_path, exclude_count, MAX_LOOSE_CONTENT_EXCLUDES);
                return false;
            }
            for (size_t exclude_index = 0; exclude_index < exclude_count; exclude_index++) {
                JsonNode *exclude_path = exclude_node->u.arr.items[exclude_index];
                const char *exclude_s = nk_json_get_whole_string(exclude_path);
                char exclude_item_path[128];
                snprintf(exclude_item_path, sizeof(exclude_item_path),
                         "%.64s.exclude[%zu]", item_path, exclude_index);
                if (!exclude_s || strlen(exclude_s) > 240 ||
                    !is_valid_portable_path(exclude_s)) {
                    if (error_buf) snprintf(error_buf, error_buf_len,
                        "%.120s: must be a portable relative POSIX-style path without traversal",
                        exclude_item_path);
                    return false;
                }
                for (size_t previous_exclude = 0; previous_exclude < exclude_index;
                     previous_exclude++) {
                    if (nk_ascii_casecmp(mp->loose_root_excludes[i][previous_exclude],
                                          exclude_s) == 0) {
                        if (error_buf) snprintf(error_buf, error_buf_len,
                            "%.120s: duplicate excluded path", exclude_item_path);
                        return false;
                    }
                }
                snprintf(mp->loose_root_excludes[i][exclude_index],
                         sizeof(mp->loose_root_excludes[i][exclude_index]), "%s",
                         exclude_s);
            }
            for (size_t previous = 0; previous < i; previous++) {
                if (mp->loose_root_precedence[previous] == precedence) {
                    if (error_buf) snprintf(error_buf, error_buf_len,
                        "%.72s.precedence: duplicate loose-content precedence", item_path);
                    return false;
                }
                if (nk_ascii_casecmp(mp->loose_root_paths[previous], root_s) == 0) {
                    if (error_buf) snprintf(error_buf, error_buf_len,
                        "%.72s.root: duplicate loose-content root", item_path);
                    return false;
                }
                if (loose_root_paths_overlap(mp->loose_root_paths[previous], root_s)) {
                    if (error_buf) snprintf(error_buf, error_buf_len,
                        "%.72s.root: overlapping loose-content roots", item_path);
                    return false;
                }
            }
            snprintf(mp->loose_root_paths[i], sizeof(mp->loose_root_paths[i]), "%s", root_s);
            snprintf(mp->loose_root_mounts[i], sizeof(mp->loose_root_mounts[i]), "%s", mount_s);
            mp->loose_root_exclude_counts[i] = exclude_count;
            mp->loose_root_skip_primary[i] = skip_primary;
            mp->loose_root_precedence[i] = precedence;
            mp->loose_root_count++;
        }
        /* Array order is canonicalized by numeric precedence, so every consumer
         * applies the same first-wins duplicate-file rule. */
        for (size_t i = 1; i < mp->loose_root_count; i++) {
            size_t j = i;
            while (j > 0 && mp->loose_root_precedence[j] < mp->loose_root_precedence[j - 1]) {
                char path_swap[241], mount_swap[241];
                char excludes_swap[MAX_LOOSE_CONTENT_EXCLUDES][241];
                size_t exclude_count_swap = mp->loose_root_exclude_counts[j];
                bool skip_primary_swap = mp->loose_root_skip_primary[j];
                memcpy(path_swap, mp->loose_root_paths[j], sizeof(path_swap));
                memcpy(mp->loose_root_paths[j], mp->loose_root_paths[j - 1], sizeof(path_swap));
                memcpy(mp->loose_root_paths[j - 1], path_swap, sizeof(path_swap));
                memcpy(mount_swap, mp->loose_root_mounts[j], sizeof(mount_swap));
                memcpy(mp->loose_root_mounts[j], mp->loose_root_mounts[j - 1], sizeof(mount_swap));
                memcpy(mp->loose_root_mounts[j - 1], mount_swap, sizeof(mount_swap));
                memcpy(excludes_swap, mp->loose_root_excludes[j], sizeof(excludes_swap));
                memcpy(mp->loose_root_excludes[j], mp->loose_root_excludes[j - 1], sizeof(excludes_swap));
                memcpy(mp->loose_root_excludes[j - 1], excludes_swap, sizeof(excludes_swap));
                mp->loose_root_exclude_counts[j] = mp->loose_root_exclude_counts[j - 1];
                mp->loose_root_exclude_counts[j - 1] = exclude_count_swap;
                mp->loose_root_skip_primary[j] = mp->loose_root_skip_primary[j - 1];
                mp->loose_root_skip_primary[j - 1] = skip_primary_swap;
                uint32_t priority_swap = mp->loose_root_precedence[j];
                mp->loose_root_precedence[j] = mp->loose_root_precedence[j - 1];
                mp->loose_root_precedence[j - 1] = priority_swap;
                j--;
            }
        }
    }
    return true;
}

/* The hle, verification and codegen profiles (checks 10-11). */
static bool manifest_parse_profiles(ManifestParse *mp) {
    char *error_buf = mp->error_buf;
    size_t error_buf_len = mp->error_buf_len;
    JsonNode *root = mp->root;
    /* 10. hle_profile & verification_profile */
    mp->hle_node = obj_get(root, "hle_profile");
    const char *hle_s = nk_json_get_whole_string(mp->hle_node);
    if (!hle_s || !is_valid_identifier(hle_s)) {
        if (error_buf) snprintf(error_buf, error_buf_len, "$.hle_profile: must match ^[a-z0-9][a-z0-9._-]{0,63}$");
        return false;
    }
    JsonNode *vp_node = obj_get(root, "verification_profile");
    const char *vp_s = nk_json_get_whole_string(vp_node);
    if (!vp_s || !is_valid_identifier(vp_s)) {
        if (error_buf) snprintf(error_buf, error_buf_len, "$.verification_profile: must match ^[a-z0-9][a-z0-9._-]{0,63}$");
        return false;
    }

    /* 11. codegen_profile (optional) */
    mp->cg_node = obj_get(root, "codegen_profile");
    if (mp->cg_node) {
        const char *cg_s = nk_json_get_whole_string(mp->cg_node);
        if (!cg_s) {
            if (error_buf) snprintf(error_buf, error_buf_len, "$.codegen_profile: must be a string");
            return false;
        }
        if (strcmp(cg_s, "none") != 0 && strcmp(cg_s, "hst") != 0) {
            if (error_buf) snprintf(error_buf, error_buf_len, "$.codegen_profile: unsupported codegen profile");
            return false;
        }
    }
    return true;
}

/* The feature requirements (check 12). */
static bool manifest_parse_features(ManifestParse *mp) {
    char *error_buf = mp->error_buf;
    size_t error_buf_len = mp->error_buf_len;
    JsonNode *root = mp->root;
    /* 12. feature_requirements */
    JsonNode *feats_node = obj_get(root, "feature_requirements");
    if (!feats_node || feats_node->type != JSON_ARRAY) {
        if (error_buf) snprintf(error_buf, error_buf_len, "$.feature_requirements: must be an array");
        return false;
    }
    if (feats_node->u.arr.count > 64) {
        if (error_buf) snprintf(error_buf, error_buf_len, "$.feature_requirements: contains %zu items; maximum is 64", feats_node->u.arr.count);
        return false;
    }
    for (size_t i = 0; i < feats_node->u.arr.count; i++) {
        JsonNode *fitem = feats_node->u.arr.items[i];
        const char *fitem_s = nk_json_get_whole_string(fitem);
        if (!fitem_s || !is_valid_identifier(fitem_s)) {
            if (error_buf) snprintf(error_buf, error_buf_len, "$.feature_requirements[%zu]: must match ^[a-z0-9][a-z0-9._-]{0,63}$", i);
            return false;
        }
        for (size_t j = 0; j < i; j++) {
            if (strcmp(feats_node->u.arr.items[j]->u.str_val, fitem_s) == 0) {
                if (error_buf) snprintf(error_buf, error_buf_len, "$.feature_requirements: duplicate feature requirement '%s'", fitem_s);
                return false;
            }
        }
        if (strcmp(fitem_s, "font") == 0 || strcmp(fitem_s, "font-firmware") == 0) {
            mp->has_font_feature = true;
        }
        if (strcmp(fitem_s, "psmf") == 0) {
            mp->has_psmf_feature = true;
        }
    }
    return true;
}

/* The optional compatibility manifest, notes and input (checks 13-14a). */
static bool manifest_parse_optional_fields(ManifestParse *mp) {
    char *error_buf = mp->error_buf;
    size_t error_buf_len = mp->error_buf_len;
    JsonNode *root = mp->root;
    /* 13. compatibility_manifest (optional) */
    JsonNode *compat_mf_node = obj_get(root, "compatibility_manifest");
    if (compat_mf_node) {
        const char *compat_mf_s = nk_json_get_whole_string(compat_mf_node);
        if (!compat_mf_s || !is_valid_portable_path(compat_mf_s)) {
            if (error_buf) snprintf(error_buf, error_buf_len, "$.compatibility_manifest: must be a portable relative POSIX-style path");
            return false;
        }
    }

    /* 14. notes (optional) */
    JsonNode *notes_node = obj_get(root, "notes");
    if (notes_node) {
        const char *notes_problem = manifest_text_problem(notes_node, 0, NK_MANIFEST_NOTES_MAX_CHARS);
        if (notes_problem) {
            if (error_buf) snprintf(error_buf, error_buf_len, "$.notes: %s (0..%d characters)",
                                    notes_problem, NK_MANIFEST_NOTES_MAX_CHARS);
            return false;
        }
    }

    /* 14a. input (optional): how the title reads its controls. The rules are
       tools/title_manifest.py validate_input's. An overlay carries the value in its own
       entry, as it carries every other field; nothing is merged from a public entry. An
       overlay that declares no input block has none. */
    JsonNode *input_node = obj_get(root, "input");
    if (input_node) {
        static const char * const input_keys[] = {"analog_dead_zone", NULL};
        static const char * const zone_keys[] = {"shape", "counts", NULL};
        if (!check_object_keys(input_node, "$.input", input_keys, input_keys, error_buf, error_buf_len)) {
            return false;
        }
        JsonNode *zone = obj_get(input_node, "analog_dead_zone");
        if (!check_object_keys(zone, "$.input.analog_dead_zone", zone_keys, zone_keys,
                               error_buf, error_buf_len)) {
            return false;
        }
        JsonNode *shape = obj_get(zone, "shape");
        const char *shape_s = nk_json_get_whole_string(shape);
        if (!shape_s || strcmp(shape_s, "square") != 0) {
            if (error_buf) snprintf(error_buf, error_buf_len,
                                    "$.input.analog_dead_zone.shape: unsupported dead-zone shape");
            return false;
        }
        JsonNode *counts = obj_get(zone, "counts");
        if (counts->type != JSON_NUMBER || !counts->u.num.is_integer) {
            if (error_buf) snprintf(error_buf, error_buf_len,
                                    "$.input.analog_dead_zone.counts: must be an integer");
            return false;
        }
        if (counts->u.num.int_val < 1 || counts->u.num.int_val > 126) {
            if (error_buf) snprintf(error_buf, error_buf_len,
                                    "$.input.analog_dead_zone.counts: must be in range 1..126");
            return false;
        }
        mp->analog_dead_zone_counts = (uint8_t)counts->u.num.int_val;
    }
    return true;
}

/* The optional runtime bindings (check 15). */
static bool manifest_parse_runtime_bindings(ManifestParse *mp) {
    char *error_buf = mp->error_buf;
    size_t error_buf_len = mp->error_buf_len;
    JsonNode *root = mp->root;
    /* 15. runtime_bindings (optional) */
    JsonNode *rb_node = obj_get(root, "runtime_bindings");
    if (rb_node) {
        if (rb_node->type != JSON_OBJECT) {
            if (error_buf) snprintf(error_buf, error_buf_len, "$.runtime_bindings: must be an object");
            return false;
        }
        JsonNode *retired_vf = obj_get(rb_node, "vblank_frame_counter_addr");
        if (retired_vf) {
            if (error_buf) snprintf(error_buf, error_buf_len, "$.runtime_bindings.vblank_frame_counter_addr: retired; runtime does not write guest VBLANK counters");
            return false;
        }
        JsonNode *retired_vs = obj_get(rb_node, "vblank_vsync_counter_addr");
        if (retired_vs) {
            if (error_buf) snprintf(error_buf, error_buf_len, "$.runtime_bindings.vblank_vsync_counter_addr: retired; runtime does not write guest VBLANK counters");
            return false;
        }
        JsonNode *retired_libfont = obj_get(rb_node, "libfont_ready_flag_addr");
        if (retired_libfont) {
            if (error_buf) snprintf(error_buf, error_buf_len,
                "$.runtime_bindings.libfont_ready_flag_addr: LIBFONT_READY_FLAG_RETIRED: "
                "host readiness injection is not supported yet; remove this field and "
                "provide translated guest libfont startup");
            return false;
        }
        static const char * const retired_assist_keys[] = {
            "frame_ready_latch_addr", "display_bringup", "runtime_sync", NULL
        };
        for (int r = 0; retired_assist_keys[r]; r++) {
            if (obj_get(rb_node, retired_assist_keys[r])) {
                if (error_buf) snprintf(error_buf, error_buf_len,
                    "$.runtime_bindings.%s: HLE_TITLE_ASSIST_RETIRED: the runtime no longer "
                    "replays title display bring-up, seeds runtime sync state or advances a "
                    "frame latch; remove this field and let the title's own code initialize "
                    "that state", retired_assist_keys[r]);
                return false;
            }
        }
        if (obj_get(rb_node, "callback_terminators")) {
            if (error_buf) snprintf(error_buf, error_buf_len,
                "$.runtime_bindings.callback_terminators: CALLBACK_TERMINATOR_RETIRED: the "
                "runtime no longer reports a dispatch target as a completed walk; remove "
                "this field");
            return false;
        }
        if (obj_get(rb_node, "dispatch_aliases")) {
            if (error_buf) snprintf(error_buf, error_buf_len,
                "$.runtime_bindings.dispatch_aliases: DISPATCH_ALIAS_RETIRED: the runtime no "
                "longer redirects one dispatch target into the body registered at another; "
                "remove this field (a transfer to an address with no registered body is an "
                "ordinary dispatch miss)");
            return false;
        }
        static const char * const allowed_rb_keys[] = {
            "schema_version", "fallback_entry", "worker_thread_entry", "launcher_thread_entry",
            "expected_data_file_count", NULL
        };
        static const char * const required_rb_keys[] = {"schema_version", NULL};
        if (!check_object_keys(rb_node, "$.runtime_bindings", allowed_rb_keys, required_rb_keys, error_buf, error_buf_len)) {
            return false;
        }
        JsonNode *rb_sv = obj_get(rb_node, "schema_version");
        if (rb_sv->type != JSON_NUMBER || !rb_sv->u.num.is_integer || rb_sv->u.num.int_val != 1) {
            if (error_buf) snprintf(error_buf, error_buf_len, "$.runtime_bindings.schema_version: only runtime-binding schema version 1 is supported");
            return false;
        }
        if (rb_node->u.obj.count <= 1) {
            if (error_buf) snprintf(error_buf, error_buf_len, "$.runtime_bindings: must configure at least one binding; omit the block instead");
            return false;
        }

        /* Validate scalar addresses in runtime_bindings */
        static const char * const scalar_binding_fields[] = {
            "fallback_entry", "worker_thread_entry", "launcher_thread_entry", NULL
        };
        for (int s = 0; scalar_binding_fields[s]; s++) {
            JsonNode *s_node = obj_get(rb_node, scalar_binding_fields[s]);
            if (s_node) {
                uint32_t bind_addr = 0;
                if (!parse_uint32(s_node, &bind_addr) || bind_addr == 0 || (bind_addr % 4 != 0)) {
                    if (error_buf) snprintf(error_buf, error_buf_len, "$.runtime_bindings.%s: must be a non-zero 4-byte aligned integer", scalar_binding_fields[s]);
                    return false;
                }
                if (strcmp(scalar_binding_fields[s], "fallback_entry") == 0) mp->fallback_entry = bind_addr;
            }
        }

        /* Check distinct worker and launcher */
        JsonNode *wk = obj_get(rb_node, "worker_thread_entry");
        JsonNode *ln = obj_get(rb_node, "launcher_thread_entry");
        if (wk && ln) {
            uint32_t wk_a = 0, ln_a = 0;
            parse_uint32(wk, &wk_a);
            parse_uint32(ln, &ln_a);
            if (wk_a == ln_a) {
                if (error_buf) snprintf(error_buf, error_buf_len, "$.runtime_bindings: worker and launcher must be distinct");
                return false;
            }
        }

        JsonNode *ef_node = obj_get(rb_node, "expected_data_file_count");
        if (ef_node) {
            uint32_t count = 0;
            if (!parse_uint32(ef_node, &count) || count == 0 || count > 1000000) {
                if (error_buf) snprintf(error_buf, error_buf_len, "$.runtime_bindings.expected_data_file_count: must be > 0 and <= 1000000");
                return false;
            }
            mp->expected_file_count = count;
        }
    }
    return true;
}

/* Copy the validated fields into the caller-provided slot (check 16). */
static void manifest_build_slot(const ManifestParse *mp, OverlayStorageSlot *out) {
    memset(out, 0, sizeof(*out));

    snprintf(out->id, sizeof(out->id), "%s", mp->id_node->u.str_val);
    if (mp->gn_node) {
        snprintf(out->game_name, sizeof(out->game_name), "%s", mp->gn_node->u.str_val);
    } else {
        derive_game_name(out->id, out->game_name, sizeof(out->game_name));
    }
    snprintf(out->display_name, sizeof(out->display_name), "%s", mp->dn_node->u.str_val);
    out->kind = mp->kind;

    if (mp->disc_node) {
        JsonNode *did = obj_get(mp->disc_node, "id");
        snprintf(out->primary_disc_id, sizeof(out->primary_disc_id), "%s", did->u.str_val);

        JsonNode *cr_node = obj_get(mp->disc_node, "compatible_revisions");
        if (cr_node && cr_node->type == JSON_ARRAY) {
            int c_count = 0;
            for (size_t c = 0; c < cr_node->u.arr.count && c < MAX_COMPAT_DISC_IDS; c++) {
                JsonNode *citem = cr_node->u.arr.items[c];
                if (citem && citem->type == JSON_STRING) {
                    snprintf(out->compat_ids_storage[c_count], 17, "%s", citem->u.str_val);
                    out->compat_id_ptrs[c_count] = out->compat_ids_storage[c_count];
                    c_count++;
                }
            }
            out->compat_id_ptrs[c_count] = NULL;
        }
    }

    if (mp->disc_node) {
        JsonNode *builds_node = obj_get(mp->disc_node, "builds");
        if (builds_node && builds_node->type == JSON_ARRAY) {
            for (size_t b = 0; b < builds_node->u.arr.count && b < MAX_DISC_BUILDS; b++) {
                JsonNode *item = builds_node->u.arr.items[b];
                JsonNode *reason = obj_get(item, "reason");
                snprintf(out->build_sha256[b], sizeof(out->build_sha256[b]), "%s",
                         obj_get(item, "executable_sha256")->u.str_val);
                snprintf(out->build_status[b], sizeof(out->build_status[b]), "%s",
                         obj_get(item, "status")->u.str_val);
                snprintf(out->build_label[b], sizeof(out->build_label[b]), "%s",
                         obj_get(item, "label")->u.str_val);
                snprintf(out->build_reason[b], sizeof(out->build_reason[b]), "%s",
                         reason ? reason->u.str_val : "");
                out->build_count = (int)b + 1;
            }
        }
    }

    out->entry.ram_mib = mp->ram_mib;
    out->executable_base = mp->exe_base;
    out->executable_entry = mp->exe_entry; /* Canonical projection: represents executable.entry */
    out->has_executable_base = true;
    out->has_executable_entry = true;
    /* Where a run starts: a declared fallback entry wins, as in the Python planner. */
    out->run_entry = mp->fallback_entry ? mp->fallback_entry : mp->exe_entry;
    snprintf(out->bss_metadata_source, sizeof(out->bss_metadata_source), "%s", mp->bss_src);
    snprintf(out->data_root, sizeof(out->data_root), "%s", mp->dr_node->u.str_val);
    out->loose_root_count = mp->loose_root_count;
    for (size_t i = 0; i < mp->loose_root_count; i++) {
        snprintf(out->loose_root_paths[i], sizeof(out->loose_root_paths[i]), "%s",
                 mp->loose_root_paths[i]);
        snprintf(out->loose_root_mounts[i], sizeof(out->loose_root_mounts[i]), "%s",
                 mp->loose_root_mounts[i]);
        for (size_t exclude_index = 0;
             exclude_index < mp->loose_root_exclude_counts[i]; exclude_index++) {
            snprintf(out->loose_root_exclude_paths[i][exclude_index],
                     sizeof(out->loose_root_exclude_paths[i][exclude_index]), "%s",
                     mp->loose_root_excludes[i][exclude_index]);
            out->loose_root_exclude_ptrs[i][exclude_index] =
                out->loose_root_exclude_paths[i][exclude_index];
        }
        out->loose_roots[i].root = out->loose_root_paths[i];
        out->loose_roots[i].mount = out->loose_root_mounts[i];
        out->loose_roots[i].precedence = mp->loose_root_precedence[i];
        out->loose_roots[i].skip_primary_root = mp->loose_root_skip_primary[i];
        out->loose_roots[i].exclude = mp->loose_root_exclude_counts[i]
            ? out->loose_root_exclude_ptrs[i] : NULL;
        out->loose_roots[i].exclude_count = (int)mp->loose_root_exclude_counts[i];
    }
    snprintf(out->memory_stick_root, sizeof(out->memory_stick_root), "%s", mp->ms_node->u.str_val);
    snprintf(out->hle_profile, sizeof(out->hle_profile), "%s", mp->hle_node->u.str_val);

    if (mp->cg_node && mp->cg_node->type == JSON_STRING) {
        snprintf(out->codegen_profile, sizeof(out->codegen_profile), "%s", mp->cg_node->u.str_val);
    } else {
        snprintf(out->codegen_profile, sizeof(out->codegen_profile), "none");
    }

    out->expected_data_file_count = mp->expected_file_count;
    out->requires_font_firmware = mp->has_font_feature;
    out->requires_psmf = mp->has_psmf_feature;
    out->analog_dead_zone_counts = mp->analog_dead_zone_counts;

    out->module_count = (int)mp->mods_node->u.arr.count;
    for (int i = 0; i < out->module_count; i++) {
        JsonNode *m = mp->mods_node->u.arr.items[i];
        JsonNode *mn = obj_get(m, "name");
        snprintf(out->module_names[i], sizeof(out->module_names[i]), "%s", mn->u.str_val);
        out->modules[i].name = out->module_names[i];

        /* A runtime-placed module has no load_address and records 0: its base is chosen
           when the game loads it. A fixed guest-module base always lies in user RAM, so 0
           never names a fixed placement. */
        uint32_t laddr = 0;
        parse_uint32(obj_get(m, "load_address"), &laddr);
        out->modules[i].load_address = laddr;

        JsonNode *req = obj_get(m, "required");
        out->modules[i].required = (req && req->type == JSON_BOOL) ? req->u.bool_val : false;
    }

    overlay_slot_anchor(out);
}

/* Check the new identities against the public catalog and the loaded overlays (check 17). */
static bool manifest_check_collision(const OverlayStorageSlot *temp, bool allow_override,
                                     char *error_buf, size_t error_buf_len) {
    bool collision = false;
    bool collision_is_overlay = false;
    const char *collision_id = NULL;

    for (int i = 0; i < nk_title_catalog_count; i++) {
        const NkTitleEntry *pub = &nk_title_catalog_entries[i];
        if (strcmp(pub->id, temp->entry.id) == 0) {
            collision = true;
            collision_id = pub->id;
            break;
        }
        if (temp->entry.primary_disc_id && pub->primary_disc_id) {
            if (strcmp(pub->primary_disc_id, temp->entry.primary_disc_id) == 0) {
                collision = true;
                collision_id = pub->id;
                break;
            }
        }
        if (temp->entry.primary_disc_id && pub->compatible_disc_ids) {
            for (int c = 0; pub->compatible_disc_ids[c]; c++) {
                if (strcmp(pub->compatible_disc_ids[c], temp->entry.primary_disc_id) == 0) {
                    collision = true;
                    collision_id = pub->id;
                    break;
                }
            }
            if (collision) break;
        }
        if (temp->entry.compatible_disc_ids && pub->primary_disc_id) {
            for (int c = 0; temp->entry.compatible_disc_ids[c]; c++) {
                if (strcmp(temp->entry.compatible_disc_ids[c], pub->primary_disc_id) == 0) {
                    collision = true;
                    collision_id = pub->id;
                    break;
                }
            }
            if (collision) break;
        }
        if (temp->entry.compatible_disc_ids && pub->compatible_disc_ids) {
            for (int c = 0; temp->entry.compatible_disc_ids[c]; c++) {
                for (int pc = 0; pub->compatible_disc_ids[pc]; pc++) {
                    if (strcmp(temp->entry.compatible_disc_ids[c], pub->compatible_disc_ids[pc]) == 0) {
                        collision = true;
                        collision_id = pub->id;
                        break;
                    }
                }
                if (collision) break;
            }
            if (collision) break;
        }
    }

    /* The caller holds the catalog lock: registered entries point into these
       slots, so collision checks and slot replacement must be indivisible
       with package-status snapshots. */
    /* Check against already-loaded external overlay identities */
    if (!collision) {
        for (int i = 0; i < s_overlay_slot_count; i++) {
            const OverlayStorageSlot *ov = &s_overlay_slots[i];
            /* Allow self-update if reloading the exact same overlay id */
            if (strcmp(ov->entry.id, temp->entry.id) == 0) continue;

            if (temp->entry.primary_disc_id && ov->entry.primary_disc_id) {
                if (strcmp(ov->entry.primary_disc_id, temp->entry.primary_disc_id) == 0) {
                    collision = true;
                    collision_id = ov->entry.id;
                    break;
                }
            }
            if (temp->entry.primary_disc_id && ov->entry.compatible_disc_ids) {
                for (int c = 0; ov->entry.compatible_disc_ids[c]; c++) {
                    if (strcmp(ov->entry.compatible_disc_ids[c], temp->entry.primary_disc_id) == 0) {
                        collision = true;
                        collision_id = ov->entry.id;
                        break;
                    }
                }
                if (collision) break;
            }
            if (temp->entry.compatible_disc_ids && ov->entry.primary_disc_id) {
                for (int c = 0; temp->entry.compatible_disc_ids[c]; c++) {
                    if (strcmp(temp->entry.compatible_disc_ids[c], ov->entry.primary_disc_id) == 0) {
                        collision = true;
                        collision_id = ov->entry.id;
                        break;
                    }
                }
                if (collision) break;
            }
            if (temp->entry.compatible_disc_ids && ov->entry.compatible_disc_ids) {
                for (int c = 0; temp->entry.compatible_disc_ids[c]; c++) {
                    for (int pc = 0; ov->entry.compatible_disc_ids[pc]; pc++) {
                        if (strcmp(temp->entry.compatible_disc_ids[c], ov->entry.compatible_disc_ids[pc]) == 0) {
                            collision = true;
                            collision_id = ov->entry.id;
                            break;
                        }
                    }
                    if (collision) break;
                }
                if (collision) break;
            }
        }
        collision_is_overlay = collision;
    }

    if (collision) {
        if (!allow_override) {
            if (error_buf) {
                snprintf(error_buf, error_buf_len,
                    "Overlay identity '%s' conflicts with %s '%s'; override forbidden in standard mode",
                    temp->entry.id,
                    collision_is_overlay ? "loaded overlay title" : "public canonical catalog title",
                    collision_id);
            }
            return false;
        } else {
            fprintf(stderr, "[WARNING] Overriding title definition for '%s' with external manifest (conflict: '%s')!\n", temp->entry.id, collision_id);
        }
    }
    return true;
}

/* Store the accepted manifest in the caller slot, or publish it as a catalog generation (#670). */
static bool manifest_publish_slot(const OverlayStorageSlot *temp, NkTitleEntry *out_entry,
                                  OverlayStorageSlot *validate_into,
                                  char *error_buf, size_t error_buf_len) {
    if (validate_into) {
        *validate_into = *temp;
        overlay_slot_anchor(validate_into);
        if (out_entry) *out_entry = validate_into->entry;
        return true;
    }

    /* Assign to multi-overlay storage slot */
    int target_slot = -1;
    for (int i = 0; i < s_overlay_slot_count; i++) {
        if (strcmp(s_overlay_slots[i].entry.id, temp->entry.id) == 0) {
            target_slot = i;
            break;
        }
    }
    if (target_slot == -1) {
        if (s_overlay_slot_count >= NK_MANIFEST_MAX_OVERLAYS) {
            /* Every slot holds another title (possibly a registered one). Reusing
               one would drop that title from the catalog while its registration
               showed this one, so the new identity is refused by name and the
               loaded titles stay. */
            if (error_buf) {
                snprintf(error_buf, error_buf_len,
                    "Overlay capacity reached: at most %d title manifests are loaded, "
                    "so '%s' was not loaded",
                    NK_MANIFEST_MAX_OVERLAYS, temp->entry.id);
            }
            return false;
        }
        target_slot = s_overlay_slot_count++;
    }

    nk_title_catalog_set_overlay_storage_reset_locked(nk_manifest_reset_overlay_storage);
    s_overlay_slots[target_slot] = *temp;
    /* Re-anchor self pointers for the chosen slot */
    OverlayStorageSlot *dest = &s_overlay_slots[target_slot];
    overlay_slot_anchor(dest);

    /* The parser-owned slot may back an entry already present in the catalog.
       Publish its new contents as a catalog generation before unlocking. */
    nk_title_catalog_advance_epoch_locked();

    if (out_entry) {
        *out_entry = dest->entry;
    }

    return true;
}

/* -----------------------------------------------------------------------------
 * Manifest Buffer Parser
 * -------------------------------------------------------------------------- */
/* Parse and validate one manifest. With validate_into == NULL an accepted
 * manifest is stored in a parser overlay slot and published as a new catalog
 * generation (the caller then registers it, or keeps the borrowed out_entry).
 * With validate_into set, the accepted manifest is written only to that
 * caller-owned slot: no parser slot is taken or replaced, and no catalog
 * generation is published (#670). Collision checks are identical in both modes. */
static bool nk_manifest_parse_locked(
    const char *json_str,
    size_t json_len,
    bool allow_override,
    NkTitleEntry *out_entry,
    OverlayStorageSlot *validate_into,
    char *error_buf,
    size_t error_buf_len
) {
    if (error_buf && error_buf_len > 0) error_buf[0] = '\0';

    if (json_len > NK_MANIFEST_MAX_BYTES) {
        if (error_buf) {
            snprintf(error_buf, error_buf_len,
                "Manifest size (%zu bytes) exceeds %s limit (%d bytes)",
                json_len, NK_MANIFEST_LIMIT_CLASS, NK_MANIFEST_MAX_BYTES);
        }
        return false;
    }

    JsonNode *root = json_parse(json_str, json_len, error_buf, error_buf_len);
    if (!root) return false;

    ManifestParse mp;
    memset(&mp, 0, sizeof(mp));
    mp.root = root;
    mp.error_buf = error_buf;
    mp.error_buf_len = error_buf_len;

    bool ok = manifest_parse_identity(&mp) &&
              manifest_parse_disc(&mp) &&
              manifest_parse_executable(&mp) &&
              manifest_parse_modules(&mp) &&
              manifest_parse_filesystem(&mp) &&
              manifest_parse_loose_roots(&mp) &&
              manifest_parse_profiles(&mp) &&
              manifest_parse_features(&mp) &&
              manifest_parse_optional_fields(&mp) &&
              manifest_parse_runtime_bindings(&mp);
    if (ok) {
        OverlayStorageSlot temp;
        manifest_build_slot(&mp, &temp);
        ok = manifest_check_collision(&temp, allow_override, error_buf, error_buf_len) &&
             manifest_publish_slot(&temp, out_entry, validate_into,
                                   error_buf, error_buf_len);
    }
    json_free(root);
    return ok;
}

static bool nk_title_manifest_parse_buffer_locked(
    const char *json_str,
    size_t json_len,
    bool allow_override,
    NkTitleEntry *out_entry,
    char *error_buf,
    size_t error_buf_len
) {
    return nk_manifest_parse_locked(json_str, json_len, allow_override, out_entry,
                                    NULL, error_buf, error_buf_len);
}

/* Validate a manifest that is not being registered (an experimental profile's
 * embedded manifest). The result lives in the caller-owned *scratch, which the
 * caller allocates and frees; nothing shared changes. */
static bool nk_manifest_validate_buffer_locked(
    const char *json_str,
    size_t json_len,
    bool allow_override,
    OverlayStorageSlot *scratch,
    char *error_buf,
    size_t error_buf_len
) {
    return nk_manifest_parse_locked(json_str, json_len, allow_override, NULL,
                                    scratch, error_buf, error_buf_len);
}

bool nk_title_manifest_parse_buffer(
    const char *json_data,
    size_t json_len,
    bool allow_override,
    NkTitleEntry *out_entry,
    char *error_buf,
    size_t error_buf_len
) {
    nk_title_catalog_lock();
    bool ok = nk_title_manifest_parse_buffer_locked(
        json_data, json_len, allow_override, out_entry, error_buf,
        error_buf_len);
    nk_title_catalog_unlock();
    return ok;
}

bool nk_title_manifest_load_overlay_ext(
    const char *manifest_path,
    bool allow_override,
    char *error_buf,
    size_t error_buf_len
) {
    if (error_buf && error_buf_len > 0) error_buf[0] = '\0';

    if (!manifest_path || !*manifest_path) {
        if (error_buf) snprintf(error_buf, error_buf_len, "Manifest path is NULL or empty");
        return false;
    }

    FILE *f = nk_fopen_utf8(manifest_path, "rb");
    if (!f) {
        if (error_buf) snprintf(error_buf, error_buf_len, "Could not open manifest file: %s", manifest_path);
        return false;
    }

    if (fseek(f, 0, SEEK_END) != 0) {
        if (error_buf) snprintf(error_buf, error_buf_len, "Failed to seek to end of file");
        fclose(f);
        return false;
    }
    long fsize = ftell(f);
    if (fsize < 0) {
        if (error_buf) snprintf(error_buf, error_buf_len, "Failed to determine file size");
        fclose(f);
        return false;
    }
    if (fseek(f, 0, SEEK_SET) != 0) {
        if (error_buf) snprintf(error_buf, error_buf_len, "Failed to seek to start of file");
        fclose(f);
        return false;
    }

    if (fsize > NK_MANIFEST_MAX_BYTES) {
        if (error_buf) {
            snprintf(error_buf, error_buf_len,
                "Manifest file size (%ld bytes) exceeds %s limit of %d bytes",
                fsize, NK_MANIFEST_LIMIT_CLASS, NK_MANIFEST_MAX_BYTES);
        }
        fclose(f);
        return false;
    }

    char *buf = (char *)malloc((size_t)fsize + 1);
    if (!buf) {
        if (error_buf) snprintf(error_buf, error_buf_len, "Out of memory allocating manifest buffer");
        fclose(f);
        return false;
    }

    size_t bytes_read = fread(buf, 1, (size_t)fsize, f);
    if (ferror(f) || bytes_read != (size_t)fsize) {
        if (error_buf) snprintf(error_buf, error_buf_len, "Short read or error reading manifest file");
        free(buf);
        fclose(f);
        return false;
    }
    fclose(f);
    buf[bytes_read] = '\0';

    NkTitleEntry entry;
    nk_title_catalog_lock();
    bool ok = nk_title_manifest_parse_buffer_locked(
        buf, bytes_read, allow_override, &entry, error_buf, error_buf_len);
    free(buf);

    if (ok) {
        /* Find matching slot and register with catalog */
        for (int i = 0; i < s_overlay_slot_count; i++) {
            if (strcmp(s_overlay_slots[i].entry.id, entry.id) == 0) {
                if (!nk_title_catalog_register_overlay_locked(&s_overlay_slots[i].entry)) {
                    ok = false;
                    if (error_buf) {
                        snprintf(error_buf, error_buf_len,
                            "Overlay '%s' refused: the title catalog already holds %d overlays",
                            s_overlay_slots[i].entry.id, NK_TITLE_MAX_OVERLAYS);
                    }
                }
                break;
            }
        }
    }
    nk_title_catalog_unlock();
    return ok;
}

/* Every *.json name in the folder. The list grows as the folder is read, so
   which manifests load depends only on the names, never on the order the host
   lists them in, and no name is too long to be listed. */
typedef struct {
    char **names;
    size_t count;
    size_t capacity;
    bool out_of_memory;
} OverlayDirListing;

static bool overlay_dir_collect(const char *name, void *ctx) {
    OverlayDirListing *listing = (OverlayDirListing *)ctx;
    size_t len = strlen(name);
    if (len < 6) return true;
    const char *ext = name + len - 5;
    if (!(tolower((unsigned char)ext[0]) == '.' && tolower((unsigned char)ext[1]) == 'j' &&
          tolower((unsigned char)ext[2]) == 's' && tolower((unsigned char)ext[3]) == 'o' &&
          tolower((unsigned char)ext[4]) == 'n')) return true;
    if (listing->count == listing->capacity) {
        size_t capacity = listing->capacity ? listing->capacity * 2u : 32u;
        if (capacity < listing->capacity ||
            capacity > SIZE_MAX / sizeof(listing->names[0])) {
            listing->out_of_memory = true;
            return false;
        }
        char **names = (char **)realloc(listing->names, capacity * sizeof(listing->names[0]));
        if (!names) {
            listing->out_of_memory = true;
            return false;
        }
        listing->names = names;
        listing->capacity = capacity;
    }
    char *copy = (char *)malloc(len + 1u);
    if (!copy) {
        listing->out_of_memory = true;
        return false;
    }
    memcpy(copy, name, len + 1u);
    listing->names[listing->count++] = copy;
    return true;
}

static void overlay_dir_listing_free(OverlayDirListing *listing) {
    for (size_t i = 0; i < listing->count; i++) free(listing->names[i]);
    free(listing->names);
    listing->names = NULL;
    listing->count = listing->capacity = 0;
}

static int overlay_name_compare(const void *a, const void *b) {
    return strcmp(*(const char * const *)a, *(const char * const *)b);
}

static void overlay_report_line(char *report, size_t report_len, const char *line) {
    if (!report || report_len == 0) return;
    size_t used = strlen(report);
    if (used + 1 >= report_len) return;
    snprintf(report + used, report_len - used, "%s\n", line);
}

static bool overlay_copy_disc_id(const JsonNode *node,
                                 char out_disc_id[NK_MAX_DISC_ID_LEN]) {
    if (!out_disc_id) return false;
    out_disc_id[0] = '\0';
    const char *value = node && node->type == JSON_STRING
        ? node->u.str_val : NULL;
    if (!value || strlen(value) != 9u) return false;
    for (size_t i = 0; i < 9u; i++) {
        unsigned char ch = (unsigned char)value[i];
        if (!((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
              (ch >= '0' && ch <= '9'))) {
            out_disc_id[0] = '\0';
            return false;
        }
        out_disc_id[i] = (char)((ch >= 'a' && ch <= 'z')
            ? ch - ('a' - 'A') : ch);
    }
    out_disc_id[9] = '\0';
    return true;
}

static size_t overlay_declared_disc_ids(
    const char *path,
    char disc_ids[][NK_MAX_DISC_ID_LEN],
    size_t max_disc_ids
) {
    if (!path || !disc_ids || max_disc_ids == 0) return 0;
    FILE *file = nk_fopen_utf8(path, "rb");
    if (!file) return 0;
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return 0;
    }
    long file_size = ftell(file);
    if (file_size < 0 || file_size > NK_MANIFEST_MAX_BYTES ||
        fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        return 0;
    }
    char *text = (char *)malloc((size_t)file_size + 1u);
    if (!text) {
        fclose(file);
        return 0;
    }
    size_t read_size = fread(text, 1, (size_t)file_size, file);
    fclose(file);
    if (read_size != (size_t)file_size) {
        free(text);
        return 0;
    }
    text[read_size] = '\0';
    JsonNode *root = json_parse(text, read_size, NULL, 0);
    free(text);
    if (!root) return 0;
    JsonNode *disc = obj_get(root, "disc");
    size_t count = 0;
    char candidate[NK_MAX_DISC_ID_LEN];
    if (overlay_copy_disc_id(obj_get(disc, "id"), candidate)) {
        snprintf(disc_ids[count++], NK_MAX_DISC_ID_LEN, "%s", candidate);
    }
    JsonNode *revisions = obj_get(disc, "compatible_revisions");
    if (revisions && revisions->type == JSON_ARRAY) {
        for (size_t i = 0; i < revisions->u.arr.count && count < max_disc_ids; i++) {
            if (!overlay_copy_disc_id(revisions->u.arr.items[i], candidate)) continue;
            bool duplicate = false;
            for (size_t existing = 0; existing < count; existing++) {
                if (strcmp(disc_ids[existing], candidate) == 0) {
                    duplicate = true;
                    break;
                }
            }
            if (!duplicate) {
                snprintf(disc_ids[count++], NK_MAX_DISC_ID_LEN, "%s", candidate);
            }
        }
    }
    json_free(root);
    return count;
}

int nk_title_manifest_load_overlay_dir(const char *dir, char *report, size_t report_len) {
    if (report && report_len) report[0] = '\0';
    if (!dir || !*dir || !nk_platform_dir_exists(dir)) return 0;
    OverlayDirListing listing = {0};
    bool listed = nk_platform_list_files(dir, overlay_dir_collect, &listing);
    if (listing.out_of_memory) {
        overlay_report_line(report, report_len, "manifests: out of memory listing the folder");
        overlay_dir_listing_free(&listing);
        return 0;
    }
    if (!listed) {
        overlay_report_line(report, report_len, "manifests: the folder could not be read");
        overlay_dir_listing_free(&listing);
        return 0;
    }
    if (listing.count > 1) {
        qsort(listing.names, listing.count, sizeof(listing.names[0]), overlay_name_compare);
    }
    int loaded = 0;
    char line[1024];
    for (size_t i = 0; i < listing.count; i++) {
        const char *name = listing.names[i];
        if (loaded >= NK_MANIFEST_MAX_OVERLAYS) {
            snprintf(line, sizeof(line), "%s: skipped, at most %d title manifests are loaded",
                     name, NK_MANIFEST_MAX_OVERLAYS);
            overlay_report_line(report, report_len, line);
            continue;
        }
        char path[4096];
        int written = snprintf(path, sizeof(path), "%s%c%s", dir, nk_platform_path_separator(),
                               name);
        if (written < 0 || (size_t)written >= sizeof(path)) {
            snprintf(line, sizeof(line), "%s: skipped, the path is too long", name);
            overlay_report_line(report, report_len, line);
            continue;
        }
        char error[512];
        if (nk_title_manifest_load_overlay(path, error, sizeof(error))) {
            loaded++;
        } else {
            char refused_disc_ids[MAX_COMPAT_DISC_IDS + 1][NK_MAX_DISC_ID_LEN];
            size_t refused_count = overlay_declared_disc_ids(
                path, refused_disc_ids, MAX_COMPAT_DISC_IDS + 1u);
            if (refused_count != 0) {
                for (size_t disc = 0; disc < refused_count; disc++) {
                    snprintf(line, sizeof(line), "%s (disc %s): %s",
                             name, refused_disc_ids[disc], error);
                    overlay_report_line(report, report_len, line);
                }
            } else {
                snprintf(line, sizeof(line), "%s: %s", name, error);
                overlay_report_line(report, report_len, line);
            }
        }
    }
    overlay_dir_listing_free(&listing);
    return loaded;
}

bool nk_title_manifest_load_overlay(
    const char *manifest_path,
    char *error_buf,
    size_t error_buf_len
) {
    return nk_title_manifest_load_overlay_ext(manifest_path, false, error_buf, error_buf_len);
}

/* SHA-256 (NkSha256, nk_sha256_*) is the shared one in nk_shared_helpers.c. */

static bool nk_manifest_normalize_disc_id(const char *source, char out[10]) {
    if (!source || strlen(source) != 9) return false;
    for (size_t i = 0; i < 9; i++) {
        unsigned char ch = (unsigned char)source[i];
        if (i < 4) {
            if (!isalpha(ch) || ch > 0x7f) return false;
            out[i] = (char)toupper(ch);
        } else {
            if (!isdigit(ch)) return false;
            out[i] = (char)ch;
        }
    }
    out[9] = '\0';
    return true;
}

/* The experimental profile id of a normalized disc ID: "experimental-" and the
   disc ID in lower case, 22 characters. out must hold 23 bytes. */
static void experimental_profile_id(const char normalized[10], char out[23]) {
    memcpy(out, "experimental-", 13);
    for (size_t i = 0; i < 9; i++) out[13 + i] = (char)tolower((unsigned char)normalized[i]);
    out[22] = '\0';
}

bool nk_title_manifest_enhancement_id_valid(const char *id) {
    if (!id) return false;
    size_t length = 0;
    for (const char *p = id; *p; p++, length++) {
        unsigned char ch = (unsigned char)*p;
        bool alnum = (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9');
        if (length >= NK_MAX_ENHANCEMENT_PACKAGE_ID - 1u) return false;
        if (length == 0 ? !alnum : !(alnum || ch == '.' || ch == '_' || ch == '-')) {
            return false;
        }
    }
    return length > 0;
}

bool nk_title_manifest_enhancement_variant_valid(const char *variant) {
    if (!variant) return false;
    const char *plus = strchr(variant, '+');
    if (!plus) return nk_title_manifest_enhancement_id_valid(variant);
    size_t length = strlen(variant);
    size_t first = (size_t)(plus - variant);
    if (length > NK_MAX_ENHANCEMENT_PACKAGE_ID - 1u || first == 0u ||
        first >= NK_MAX_ENHANCEMENT_PACKAGE_ID) {
        return false;
    }
    char timing[NK_MAX_ENHANCEMENT_PACKAGE_ID];
    memcpy(timing, variant, first);
    timing[first] = '\0';
    /* The second id holds no `+` either (the id check refuses it), and a build never
       carries the same package twice. */
    return nk_title_manifest_enhancement_id_valid(timing) &&
           nk_title_manifest_enhancement_id_valid(plus + 1) && strcmp(timing, plus + 1) != 0;
}

bool nk_title_manifest_package_dir_name(const char *disc_id,
                                        const char *enhancement_package_id,
                                        char *out, size_t out_size) {
    if (!out || out_size == 0) return false;
    out[0] = '\0';
    char normalized[10];
    if (!nk_manifest_normalize_disc_id(disc_id, normalized)) return false;
    int written;
    if (!enhancement_package_id || !enhancement_package_id[0]) {
        written = snprintf(out, out_size, "%s", normalized);
    } else {
        if (!nk_title_manifest_enhancement_variant_valid(enhancement_package_id)) return false;
        written = snprintf(out, out_size, "%s-enhanced-%s", normalized,
                           enhancement_package_id);
    }
    if (written <= 0 || (size_t)written >= out_size) {
        out[0] = '\0';
        return false;
    }
    return true;
}

/* "packages<sep><package folder>" for the variant, relative to the user data root. */
static bool package_variant_relative(const char *disc_id,
                                     const char *enhancement_package_id,
                                     char *out, size_t out_size) {
    char folder[NK_MAX_DISC_ID_LEN + NK_MAX_ENHANCEMENT_PACKAGE_ID + 16];
    if (!out || out_size == 0) return false;
    out[0] = '\0';
    if (!nk_title_manifest_package_dir_name(disc_id, enhancement_package_id,
                                            folder, sizeof(folder))) {
        return false;
    }
    int written = snprintf(out, out_size, "packages%c%s",
                           nk_platform_path_separator(), folder);
    return written > 0 && (size_t)written < out_size;
}

static bool nk_manifest_json_escape(const char *source, char *out, size_t out_len) {
    if (!source || !out || out_len == 0) return false;
    size_t used = 0;
    for (const unsigned char *p = (const unsigned char *)source; *p; p++) {
        if (*p == '"' || *p == '\\') {
            if (used + 2 >= out_len) return false;
            out[used++] = '\\';
            out[used++] = (char)*p;
        } else if (*p < 0x20) {
            if (used + 6 >= out_len) return false;
            int written = snprintf(out + used, out_len - used, "\\u%04x", (unsigned)*p);
            if (written != 6) return false;
            used += 6;
        } else {
            if (used + 1 >= out_len) return false;
            out[used++] = (char)*p;
        }
    }
    out[used] = '\0';
    return true;
}

static NkTitleManifestCancelFn s_manifest_cancel_check = NULL;
static void *s_manifest_cancel_user = NULL;
/* One worker's own stop, for its thread only: leaving the title page stops the inbox
 * comparison, Cancel the disc check before a build, and nothing else. */
static _Thread_local NkTitleManifestCancelFn s_thread_cancel_check = NULL;
static _Thread_local void *s_thread_cancel_user = NULL;

void nk_title_manifest_set_cancel_check(NkTitleManifestCancelFn cancelled, void *user) {
    s_manifest_cancel_check = cancelled;
    s_manifest_cancel_user = user;
}

void nk_title_manifest_set_thread_cancel_check(NkTitleManifestCancelFn cancelled, void *user) {
    s_thread_cancel_check = cancelled;
    s_thread_cancel_user = user;
}

bool nk_title_manifest_thread_cancelled(void) {
    return s_thread_cancel_check != NULL && s_thread_cancel_check(s_thread_cancel_user);
}

static bool manifest_cancelled(void) {
    if (nk_title_manifest_thread_cancelled()) return true;
    return s_manifest_cancel_check != NULL && s_manifest_cancel_check(s_manifest_cancel_user);
}

/* ---- Source media: member digests and the display memo (nk_title_manifest.h,
   NkSourceMediaCheck) ---------------------------------------------------------- */

/* A disc image member is hashed in reads of this size: a whole number of 2048-byte
   sectors, so every read starts on a sector boundary, into one buffer that a check
   reuses for every member it hashes. */
#define NK_MEDIA_HASH_CHUNK (1024u * 1024u)
/* The largest member the source-media check hashes, as before. */
#define NK_MEDIA_MAX_MEMBER_BYTES (512u * 1024u * 1024u)

/* The display memo's lock (with the validation cache's, below). */
static void media_memo_lock(void);
static void media_memo_unlock(void);

static uint64_t s_media_hash_count = 0;
#if defined(NK_TITLE_MANIFEST_TEST_SEAMS)
void (*nk_title_manifest_test_media_read)(void) = NULL;
#endif

uint64_t nk_title_manifest_source_media_hash_count(void) {
    media_memo_lock();
    uint64_t count = s_media_hash_count;
    media_memo_unlock();
    return count;
}

/* SHA-256 of one member of the image, as 64 lowercase hex digits. A member that is
   missing, a directory, empty or larger than max_bytes, or that cannot be read whole, is
   false. `chunk` is the caller's read buffer of chunk_size bytes; NULL makes the call
   use its own (NK_MEDIA_HASH_CHUNK, or 32 KiB on the stack when that cannot be had). A
   cancellable hash stops between reads once the host's cancel check is true. */
static bool media_member_sha256(NkIsoReader *reader, const char *relative_path,
                                uint32_t max_bytes, bool cancellable,
                                uint8_t *chunk, uint32_t chunk_size, char out_hex[65]) {
    if (!reader || !relative_path || !out_hex) return false;
    uint32_t lba = 0, size = 0;
    bool is_dir = false;
    if (nk_iso_reader_lookup(reader, relative_path, &lba, &size, &is_dir) != 0 ||
        is_dir || size == 0 || size > max_bytes) {
        return false;
    }
    uint8_t local[32768];
    uint8_t *owned = NULL;
    if (!chunk || chunk_size == 0) {
        owned = (uint8_t *)malloc(NK_MEDIA_HASH_CHUNK);
        chunk = owned ? owned : local;
        chunk_size = owned ? NK_MEDIA_HASH_CHUNK : (uint32_t)sizeof(local);
    }
    media_memo_lock();
    s_media_hash_count++;
    media_memo_unlock();
    NkSha256 ctx;
    nk_sha256_init(&ctx);
    bool ok = true;
    uint64_t offset = 0;
    while (offset < size) {
        uint32_t count = (uint64_t)size - offset < chunk_size
            ? (uint32_t)((uint64_t)size - offset) : chunk_size;
#if defined(NK_TITLE_MANIFEST_TEST_SEAMS)
        if (nk_title_manifest_test_media_read) nk_title_manifest_test_media_read();
#endif
        int read_count = nk_iso_reader_read(reader, lba, offset, chunk, count);
        if (read_count != (int)count || (cancellable && manifest_cancelled())) {
            ok = false;
            break;
        }
        nk_sha256_update(&ctx, chunk, count);
        offset += count;
    }
    free(owned);
    if (!ok) return false;

    uint8_t digest[32];
    static const char hex[] = "0123456789abcdef";
    nk_sha256_finish(&ctx, digest);
    for (size_t i = 0; i < sizeof(digest); i++) {
        out_hex[i * 2] = hex[digest[i] >> 4];
        out_hex[i * 2 + 1] = hex[digest[i] & 0x0f];
    }
    out_hex[64] = '\0';
    return true;
}

static bool nk_manifest_hash_iso_member_reader(NkIsoReader *reader,
                                               const char *relative_path,
                                               char out_hex[65]) {
    return media_member_sha256(reader, relative_path, NK_MEDIA_MAX_MEMBER_BYTES, true,
                               NULL, 0u, out_hex);
}

static bool nk_manifest_hash_iso_member(const char *iso_path,
                                        const char *relative_path,
                                        char out_hex[65]) {
    if (!iso_path || !relative_path || !out_hex) return false;
    NkIsoReader *reader = nk_iso_reader_open(iso_path);
    if (!reader) return false;
    bool ok = nk_manifest_hash_iso_member_reader(reader, relative_path, out_hex);
    nk_iso_reader_close(reader);
    return ok;
}

static bool nk_manifest_hash_iso_executable(const char *iso_path,
                                            const char *selected_executable,
                                            char out_hex[65]) {
    if (!selected_executable) return false;
    const char *relative_path = NULL;
    if (strcmp(selected_executable, "EBOOT.BIN") == 0) {
        relative_path = "PSP_GAME/SYSDIR/EBOOT.BIN";
    } else if (strcmp(selected_executable, "BOOT.BIN") == 0) {
        relative_path = "PSP_GAME/SYSDIR/BOOT.BIN";
    } else {
        return false;
    }
    return nk_manifest_hash_iso_member(iso_path, relative_path, out_hex);
}

static bool nk_manifest_replace_file(const char *temporary, const char *target) {
#if defined(_WIN32) || defined(_WIN64)
    WCHAR w_temporary[32768], w_target[32768];
    if (!nk_win32_path(temporary, w_temporary, 32768) ||
        !nk_win32_path(target, w_target, 32768)) return false;
    return MoveFileExW(w_temporary, w_target,
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
    return rename(temporary, target) == 0;
#endif
}

static void nk_manifest_remove_file(const char *path) {
#if defined(_WIN32) || defined(_WIN64)
    WCHAR w_path[32768];
    if (nk_win32_path(path, w_path, 32768)) {
        DeleteFileW(w_path);
    }
#else
    remove(path);
#endif
}

bool nk_title_manifest_write_experimental_profile(
    const char *iso_path,
    bool param_sfo_parsed,
    const char *disc_id,
    const char *title,
    const char *selected_executable,
    const char *user_data_root,
    char *out_profile_id,
    size_t out_profile_id_len,
    char *error_buf,
    size_t error_buf_len
) {
    if (error_buf && error_buf_len) error_buf[0] = '\0';
    if (!iso_path || !param_sfo_parsed || !user_data_root || !*user_data_root) {
        if (error_buf && error_buf_len) {
            snprintf(error_buf, error_buf_len,
                     "Experimental profiles require a readable disc and parsed PARAM.SFO.");
        }
        return false;
    }

    char normalized_id[10];
    if (!nk_manifest_normalize_disc_id(disc_id, normalized_id)) {
        if (error_buf && error_buf_len) {
            snprintf(error_buf, error_buf_len, "PARAM.SFO does not contain a valid PSP disc ID.");
        }
        return false;
    }
    char profile_id[64];
    experimental_profile_id(normalized_id, profile_id);
    if (!out_profile_id || out_profile_id_len <= strlen(profile_id)) {
        if (error_buf && error_buf_len) snprintf(error_buf, error_buf_len, "Profile ID output buffer is too small.");
        return false;
    }

    char fallback_title[64];
    snprintf(fallback_title, sizeof(fallback_title), "PSP Title (%s)", normalized_id);
    char normalized_title[129];
    const char *display_name = fallback_title;
    if (title && *title) {
        size_t source_len = strlen(title);
        size_t start = 0, end = source_len;
        while (start < end && isspace((unsigned char)title[start])) start++;
        while (end > start && isspace((unsigned char)title[end - 1])) end--;
        size_t title_len = end - start;
        bool safe_title = title_len > 0 && title_len <= 128;
        for (size_t i = start; safe_title && i < end; i++) {
            if ((unsigned char)title[i] < 0x20) safe_title = false;
        }
        if (safe_title && validate_utf8((const uint8_t *)(title + start), title_len)) {
            memcpy(normalized_title, title + start, title_len);
            normalized_title[title_len] = '\0';
            display_name = normalized_title;
        }
    }

    const char *region = "OTHER";
    if (strncmp(normalized_id, "UCUS", 4) == 0 || strncmp(normalized_id, "ULUS", 4) == 0) region = "NA";
    else if (strncmp(normalized_id, "UCES", 4) == 0 || strncmp(normalized_id, "ULES", 4) == 0) region = "EU";
    else if (strncmp(normalized_id, "UCJS", 4) == 0 || strncmp(normalized_id, "ULJS", 4) == 0) region = "JP";
    else if (strncmp(normalized_id, "UCAS", 4) == 0 || strncmp(normalized_id, "ULAS", 4) == 0) region = "ASIA";

    char escaped_title[768];
    if (!nk_manifest_json_escape(display_name, escaped_title, sizeof(escaped_title))) {
        if (error_buf && error_buf_len) snprintf(error_buf, error_buf_len, "PARAM.SFO title cannot be represented safely.");
        return false;
    }
    char manifest[2048];
    int manifest_len = snprintf(manifest, sizeof(manifest),
        "{\"schema_version\":1,\"id\":\"%s\",\"game_name\":\"%s\","
        "\"display_name\":\"%s\","
        "\"kind\":\"retail\",\"disc\":{\"id\":\"%s\",\"region\":\"%s\","
        "\"revision_policy\":\"exact-disc-id\"},"
        "\"executable\":{\"base\":0,\"entry\":0,\"bss_metadata_source\":\"none\","
        "\"extra_executable_spans\":[]},\"modules\":[],"
        "\"filesystem\":{\"data_root\":\"data\",\"memory_stick_root\":\"savedata\","
        "\"device_prefixes\":[\"disc0:\",\"ms0:\"]},\"hle_profile\":\"generic\","
        "\"feature_requirements\":[],\"verification_profile\":\"experimental-unverified\"}",
        profile_id, profile_id, escaped_title, normalized_id, region);
    if (manifest_len < 0 || (size_t)manifest_len >= sizeof(manifest)) {
        if (error_buf && error_buf_len) snprintf(error_buf, error_buf_len, "Experimental manifest exceeded its size limit.");
        return false;
    }
    /* Validate only: writing a private profile registers nothing, so it must
       neither take a parser overlay slot nor publish a catalog generation. */
    OverlayStorageSlot *validated = (OverlayStorageSlot *)calloc(1, sizeof(*validated));
    if (!validated) {
        if (error_buf && error_buf_len) snprintf(error_buf, error_buf_len, "Out of memory validating the experimental manifest.");
        return false;
    }
    nk_title_catalog_lock();
    bool manifest_valid = nk_manifest_validate_buffer_locked(
        manifest, (size_t)manifest_len, false, validated, error_buf, error_buf_len);
    nk_title_catalog_unlock();
    free(validated);
    if (!manifest_valid) return false;

    char executable_hash[65] = "";
    const char *identity_executable = "";
    bool has_executable = selected_executable && selected_executable[0];
    if (has_executable) {
        if (!nk_manifest_hash_iso_executable(iso_path, selected_executable, executable_hash)) {
            if (error_buf && error_buf_len) {
                snprintf(error_buf, error_buf_len, "Selected executable could not be hashed from the ISO safely.");
            }
            return false;
        }
        identity_executable = strcmp(selected_executable, "EBOOT.BIN") == 0
            ? "PSP_GAME/SYSDIR/EBOOT.BIN" : "PSP_GAME/SYSDIR/BOOT.BIN";
    }

    char identity_executable_json[96];
    if (!nk_manifest_json_escape(identity_executable, identity_executable_json,
                                 sizeof(identity_executable_json))) return false;
    char profile[4096];
    char hash_json[67] = "null";
    if (has_executable) {
        int hash_json_len = snprintf(hash_json, sizeof(hash_json), "\"%s\"", executable_hash);
        if (hash_json_len < 0 || (size_t)hash_json_len >= sizeof(hash_json)) return false;
    }
    int profile_len = snprintf(profile, sizeof(profile),
        "{\"schema_version\":1,\"manifest\":%s,\"input_identity\":{"
        "\"disc_id\":\"%s\",\"selected_executable\":\"%s\","
        "\"executable_sha256\":%s,\"elf_sha256\":%s}}\n",
        manifest, normalized_id, identity_executable_json,
        hash_json, hash_json);
    if (profile_len < 0 || (size_t)profile_len >= sizeof(profile)) {
        if (error_buf && error_buf_len) snprintf(error_buf, error_buf_len, "Experimental profile exceeded its size limit.");
        return false;
    }

    char experimental_root[NK_MAX_PATH];
    char profile_dir[NK_MAX_PATH];
    char profile_path[NK_MAX_PATH];
    char temporary_path[NK_MAX_PATH];
    char separator = nk_platform_path_separator();
    int written = snprintf(experimental_root, sizeof(experimental_root), "%s%cexperimental",
                           user_data_root, separator);
    if (written < 0 || (size_t)written >= sizeof(experimental_root) ||
        !nk_platform_mkdir_p_private(user_data_root) ||
        !nk_platform_mkdir_p_private(experimental_root)) {
        if (error_buf && error_buf_len) snprintf(error_buf, error_buf_len, "User data directory is unavailable for the experimental profile.");
        return false;
    }
    written = snprintf(profile_dir, sizeof(profile_dir), "%s%c%s", experimental_root,
                       separator, normalized_id);
    if (written < 0 || (size_t)written >= sizeof(profile_dir) ||
        !nk_platform_mkdir_p_private(profile_dir)) {
        if (error_buf && error_buf_len) snprintf(error_buf, error_buf_len, "Experimental profile directory could not be created.");
        return false;
    }
    written = snprintf(profile_path, sizeof(profile_path), "%s%cprofile.json", profile_dir, separator);
    if (written < 0 || (size_t)written >= sizeof(profile_path)) return false;
    /* The temporary file is a sibling, so replacement is atomic on the host. */
    written = snprintf(temporary_path, sizeof(temporary_path), "%s.tmp", profile_path);
    if (written < 0 || (size_t)written >= sizeof(temporary_path)) return false;

    FILE *f = nk_platform_fopen_private(temporary_path, "wb");
    if (!f) {
        if (error_buf && error_buf_len) snprintf(error_buf, error_buf_len, "Experimental profile could not be written to user data.");
        return false;
    }
    bool saved = fwrite(profile, 1, (size_t)profile_len, f) == (size_t)profile_len &&
                 fflush(f) == 0;
    if (fclose(f) != 0) saved = false;
    if (!saved || !nk_manifest_replace_file(temporary_path, profile_path)) {
        nk_manifest_remove_file(temporary_path);
        if (error_buf && error_buf_len) snprintf(error_buf, error_buf_len, "Experimental profile could not be committed to user data.");
        return false;
    }
    snprintf(out_profile_id, out_profile_id_len, "%s", profile_id);
    return true;
}

typedef struct {
    char *data;
    size_t length;
    size_t capacity;
    bool failed;
} NkJsonWriter;

static bool json_writer_append(NkJsonWriter *writer, const char *format, ...) {
    if (!writer || writer->failed) return false;
    va_list args;
    va_start(args, format);
    va_list measure;
    va_copy(measure, args);
    int needed = vsnprintf(NULL, 0, format, measure);
    va_end(measure);
    if (needed < 0 || (size_t)needed > SIZE_MAX - writer->length - 1) {
        writer->failed = true;
        va_end(args);
        return false;
    }
    size_t required = writer->length + (size_t)needed + 1;
    if (required > writer->capacity) {
        size_t capacity = writer->capacity ? writer->capacity : 256;
        while (capacity < required) {
            if (capacity > SIZE_MAX / 2) {
                writer->failed = true;
                va_end(args);
                return false;
            }
            capacity *= 2;
        }
        char *grown = (char *)realloc(writer->data, capacity);
        if (!grown) {
            writer->failed = true;
            va_end(args);
            return false;
        }
        writer->data = grown;
        writer->capacity = capacity;
    }
    vsnprintf(writer->data + writer->length,
              writer->capacity - writer->length, format, args);
    va_end(args);
    writer->length += (size_t)needed;
    return true;
}

static bool json_writer_string(NkJsonWriter *writer, const char *value) {
    if (!json_writer_append(writer, "\"")) return false;
    for (const unsigned char *p = (const unsigned char *)(value ? value : ""); *p; p++) {
        switch (*p) {
            case '"': if (!json_writer_append(writer, "\\\"")) return false; break;
            case '\\': if (!json_writer_append(writer, "\\\\")) return false; break;
            case '\b': if (!json_writer_append(writer, "\\b")) return false; break;
            case '\f': if (!json_writer_append(writer, "\\f")) return false; break;
            case '\n': if (!json_writer_append(writer, "\\n")) return false; break;
            case '\r': if (!json_writer_append(writer, "\\r")) return false; break;
            case '\t': if (!json_writer_append(writer, "\\t")) return false; break;
            default:
                if (*p < 0x20) {
                    if (!json_writer_append(writer, "\\u%04x", (unsigned)*p)) return false;
                } else if (!json_writer_append(writer, "%c", *p)) {
                    return false;
                }
                break;
        }
    }
    return json_writer_append(writer, "\"");
}

static bool json_writer_node(NkJsonWriter *writer, const JsonNode *node,
                             unsigned int depth) {
    if (!writer || !node || depth > NK_MANIFEST_MAX_JSON_DEPTH) return false;
    switch (node->type) {
        case JSON_NULL: return json_writer_append(writer, "null");
        case JSON_BOOL: return json_writer_append(writer, "%s", node->u.bool_val ? "true" : "false");
        case JSON_NUMBER:
            if (node->u.num.is_integer) {
                return json_writer_append(writer, "%lld", (long long)node->u.num.int_val);
            }
            return json_writer_append(writer, "%.17g", node->u.num.num_val);
        case JSON_STRING: return json_writer_string(writer, node->u.str_val);
        case JSON_ARRAY:
            if (!json_writer_append(writer, "[")) return false;
            for (size_t i = 0; i < node->u.arr.count; i++) {
                if (i && !json_writer_append(writer, ",")) return false;
                if (!json_writer_node(writer, node->u.arr.items[i], depth + 1)) return false;
            }
            return json_writer_append(writer, "]");
        case JSON_OBJECT:
            if (!json_writer_append(writer, "{")) return false;
            for (size_t i = 0; i < node->u.obj.count; i++) {
                if (i && !json_writer_append(writer, ",")) return false;
                if (!json_writer_string(writer, node->u.obj.members[i].key) ||
                    !json_writer_append(writer, ":") ||
                    !json_writer_node(writer, node->u.obj.members[i].val, depth + 1)) return false;
            }
            return json_writer_append(writer, "}");
    }
    return false;
}

static bool json_writer_canonical_node(NkJsonWriter *writer, const JsonNode *node,
                                       unsigned int depth) {
    if (!writer || !node || depth > NK_MANIFEST_MAX_JSON_DEPTH) return false;
    if (node->type == JSON_ARRAY) {
        /* Objects inside an array are canonical too, as json.dumps(sort_keys=True)
           writes them. */
        if (!json_writer_append(writer, "[")) return false;
        for (size_t i = 0; i < node->u.arr.count; i++) {
            if (i && !json_writer_append(writer, ",")) return false;
            if (!json_writer_canonical_node(writer, node->u.arr.items[i], depth + 1)) return false;
        }
        return json_writer_append(writer, "]");
    }
    if (node->type != JSON_OBJECT) return json_writer_node(writer, node, depth);
    size_t *order = NULL;
    if (node->u.obj.count > 1) {
        order = malloc(node->u.obj.count * sizeof(*order));
        if (!order) return false;
        for (size_t i = 0; i < node->u.obj.count; i++) order[i] = i;
        for (size_t i = 0; i + 1 < node->u.obj.count; i++) {
            size_t selected = i;
            for (size_t j = i + 1; j < node->u.obj.count; j++) {
                if (strcmp(node->u.obj.members[order[j]].key,
                           node->u.obj.members[order[selected]].key) < 0) {
                    selected = j;
                }
            }
            size_t temporary = order[i];
            order[i] = order[selected];
            order[selected] = temporary;
        }
    }
    bool ok = json_writer_append(writer, "{");
    for (size_t i = 0; ok && i < node->u.obj.count; i++) {
        const JsonMember *member = &node->u.obj.members[order ? order[i] : i];
        if ((i && !json_writer_append(writer, ",")) ||
            !json_writer_string(writer, member->key) ||
            !json_writer_append(writer, ":") ||
            !json_writer_canonical_node(writer, member->val, depth + 1)) {
            ok = false;
        }
    }
    free(order);
    return ok && json_writer_append(writer, "}");
}

static bool package_hash_json_node(const JsonNode *node, char out_hex[65]) {
    if (!node || !out_hex) return false;
    NkJsonWriter writer = {0};
    if (!json_writer_canonical_node(&writer, node, 0) ||
        !json_writer_append(&writer, "\n")) {
        free(writer.data);
        return false;
    }
    NkSha256 ctx;
    nk_sha256_init(&ctx);
    nk_sha256_update(&ctx, (const uint8_t *)writer.data, writer.length);
    uint8_t digest[32];
    nk_sha256_finish(&ctx, digest);
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof(digest); i++) {
        out_hex[i * 2] = hex[digest[i] >> 4];
        out_hex[i * 2 + 1] = hex[digest[i] & 0x0f];
    }
    out_hex[64] = '\0';
    free(writer.data);
    return true;
}

static bool json_nodes_equal(const JsonNode *a, const JsonNode *b) {
    if (!a || !b || a->type != b->type) return a == b;
    switch (a->type) {
        case JSON_NULL: return true;
        case JSON_BOOL: return a->u.bool_val == b->u.bool_val;
        case JSON_NUMBER:
            return a->u.num.is_integer == b->u.num.is_integer &&
                (a->u.num.is_integer ? a->u.num.int_val == b->u.num.int_val
                                     : a->u.num.num_val == b->u.num.num_val);
        case JSON_STRING: return strcmp(a->u.str_val, b->u.str_val) == 0;
        case JSON_ARRAY:
            if (a->u.arr.count != b->u.arr.count) return false;
            for (size_t i = 0; i < a->u.arr.count; i++) {
                if (!json_nodes_equal(a->u.arr.items[i], b->u.arr.items[i])) return false;
            }
            return true;
        case JSON_OBJECT:
            if (a->u.obj.count != b->u.obj.count) return false;
            for (size_t i = 0; i < a->u.obj.count; i++) {
                JsonNode *other = obj_get(b, a->u.obj.members[i].key);
                if (!other || !json_nodes_equal(a->u.obj.members[i].val, other)) return false;
            }
            return true;
    }
    return false;
}

static bool package_check_object(const JsonNode *node, const char *path,
                                 const char * const *allowed,
                                 const char * const *required,
                                 char *error, size_t error_size) {
    if (!check_object_keys(node, path, allowed, required, error, error_size)) return false;
    for (size_t i = 0; i < node->u.obj.count; i++) {
        for (size_t j = i + 1; j < node->u.obj.count; j++) {
            if (strcmp(node->u.obj.members[i].key, node->u.obj.members[j].key) == 0) {
                if (error && error_size) snprintf(error, error_size,
                    "%s: duplicate field '%s'", path, node->u.obj.members[i].key);
                return false;
            }
        }
    }
    return true;
}

static bool package_string(const JsonNode *node, const char **out) {
    if (!node || node->type != JSON_STRING || !node->u.str_val || !node->u.str_val[0]) return false;
    if (out) *out = node->u.str_val;
    return true;
}

static bool package_sha256(const JsonNode *node, const char **out) {
    const char *value = NULL;
    if (!package_string(node, &value) || strlen(value) != 64) return false;
    for (size_t i = 0; i < 64; i++) {
        if (!((value[i] >= '0' && value[i] <= '9') ||
              (value[i] >= 'a' && value[i] <= 'f'))) return false;
    }
    if (out) *out = value;
    return true;
}

/* The runtime source commit record (#2875): {"commit": 40 lowercase hex or null,
 * "origin": "install-record" | "git" | "unknown", "reason": string or null}. A known
 * commit carries no reason; an unknown one carries no commit and names why. */
static bool package_source_commit_record(const JsonNode *node, const char *path,
                                         char *error, size_t error_size) {
    static const char * const keys[] = {"commit", "origin", "reason", NULL};
    if (!package_check_object(node, path, keys, keys, error, error_size)) return false;
    const JsonNode *commit = obj_get(node, "commit");
    const JsonNode *reason = obj_get(node, "reason");
    const char *origin = NULL;
    bool ok = package_string(obj_get(node, "origin"), &origin);
    if (ok && strcmp(origin, "unknown") == 0) {
        const char *why = NULL;
        /* The reason reaches the problem report as one line: no control characters,
         * and short enough for NkRuntimePackageInfo.runtime_source_reason. */
        ok = commit->type == JSON_NULL && package_string(reason, &why) && why[0] &&
             strlen(why) < sizeof(((NkRuntimePackageInfo *)0)->runtime_source_reason);
        for (size_t i = 0; ok && why[i]; i++) {
            const unsigned char c = (unsigned char)why[i];
            ok = c >= 0x20u && c != 0x7fu;
        }
    } else if (ok && (strcmp(origin, "install-record") == 0 || strcmp(origin, "git") == 0)) {
        const char *hex = NULL;
        ok = reason->type == JSON_NULL && package_string(commit, &hex) && strlen(hex) == 40;
        for (size_t i = 0; ok && i < 40; i++) {
            ok = (hex[i] >= '0' && hex[i] <= '9') || (hex[i] >= 'a' && hex[i] <= 'f');
        }
    } else {
        ok = false;
    }
    if (!ok && error && error_size) {
        snprintf(error, error_size, "%s is not a valid runtime source commit record", path);
    }
    return ok;
}

static bool package_number(const JsonNode *node, int64_t expected) {
    return node && node->type == JSON_NUMBER && node->u.num.is_integer &&
           node->u.num.int_val == expected;
}

/* True, with the reason in `error`, when `node` holds a format number above the
 * one this player reads: a later Nakagawa built the package. It is named as
 * such, before any member check a newer layout would fail, and never mistaken
 * for a damaged package. The player does not change it; only a rebuild the user
 * asks for replaces it. */
static bool package_newer_format(const JsonNode *node, int64_t reads, const char *what,
                                 char *error, size_t error_size) {
    if (!node || node->type != JSON_NUMBER || !node->u.num.is_integer ||
        node->u.num.int_val <= reads) return false;
    if (error && error_size) {
        snprintf(error, error_size,
                 "built by a newer Nakagawa (%s format %lld; this player reads %lld); "
                 "update Nakagawa to play it, or rebuild it for this one.",
                 what, (long long)node->u.num.int_val, (long long)reads);
    }
    return true;
}

static bool package_read_json(const char *path, size_t max_bytes,
                              bool *out_exceeds_limit,
                              char **out_text, size_t *out_length,
                              char *error, size_t error_size) {
    if (out_exceeds_limit) *out_exceeds_limit = false;
    if (!path || !out_text || !out_length) return false;
    FILE *file = nk_fopen_utf8(path, "rb");
    if (!file) {
        if (error && error_size) snprintf(error, error_size, "Could not open %s", path);
        return false;
    }
    if (fseek(file, 0, SEEK_END) != 0) {
        if (error && error_size) snprintf(error, error_size, "Could not seek %s", path);
        fclose(file);
        return false;
    }
    long size = ftell(file);
    if (size < 0 || fseek(file, 0, SEEK_SET) != 0) {
        if (error && error_size) snprintf(error, error_size,
            "Could not size or rewind %s", path);
        fclose(file);
        return false;
    }
    if ((unsigned long)size > max_bytes) {
        if (out_exceeds_limit) *out_exceeds_limit = true;
        if (error && error_size) snprintf(error, error_size,
            "%s is larger than the supported JSON limit", path);
        fclose(file);
        return false;
    }
    char *text = (char *)malloc((size_t)size + 1);
    if (!text) {
        if (error && error_size) snprintf(error, error_size, "Out of memory reading %s", path);
        fclose(file);
        return false;
    }
    size_t got = fread(text, 1, (size_t)size, file);
    bool ok = got == (size_t)size && !ferror(file);
    fclose(file);
    if (!ok) {
        if (error && error_size) snprintf(error, error_size, "Short read from %s", path);
        free(text);
        return false;
    }
    text[got] = '\0';
    *out_text = text;
    *out_length = got;
    return true;
}

static bool package_join_path(char *out, size_t out_size,
                              const char *root, const char *relative) {
    if (!out || out_size == 0 || !root || !*root || !relative || !*relative) return false;
    char sep = nk_platform_path_separator();
    return nk_shared_path_join(out, out_size, root, relative,
                               sep == '/' ? '/' : '\\',
                               NK_SHARED_PATH_JOIN_IF_LEFT_NEEDS_SEPARATOR,
                               NK_SHARED_PATH_REQUIRE_POSITIVE_LENGTH);
}

bool nk_title_manifest_enhancement_declaration_path(
    const char *user_root, const char *shipped_root, const char *disc_id,
    bool code_hook, char *out, size_t out_size, bool *out_shipped
) {
    if (out_shipped) *out_shipped = false;
    if (!out || out_size == 0) return false;
    out[0] = '\0';
    char disc_key[10];
    if (!nk_manifest_normalize_disc_id(disc_id, disc_key)) return false;
    for (size_t i = 0; disc_key[i]; i++) disc_key[i] = (char)nk_ascii_lower(disc_key[i]);
    char leaf[24];
    snprintf(leaf, sizeof(leaf), "%s-%s.json", disc_key, code_hook ? "cull" : "60hz");
    char user_folder[NK_MAX_PATH];
    if (package_join_path(user_folder, sizeof(user_folder), user_root, "enhancements") &&
        package_join_path(out, out_size, user_folder, leaf) &&
        nk_platform_file_exists(out)) {
        return true;
    }
    if (package_join_path(out, out_size, shipped_root, leaf) && nk_platform_file_exists(out)) {
        if (out_shipped) *out_shipped = true;
        return true;
    }
    out[0] = '\0';
    return false;
}

static bool package_resolved_path(const char *path, char *out, size_t out_size) {
    if (!path || !out || out_size == 0) return false;
#if defined(_WIN32) || defined(_WIN64)
    /* Extended-length paths need 32K-character buffers; keep them off the stack. */
    enum { WIDE_PATH_CHARS = 32768 };
    WCHAR *input = (WCHAR *)malloc(sizeof(WCHAR) * WIDE_PATH_CHARS * 2);
    if (!input) return false;
    WCHAR *resolved = input + WIDE_PATH_CHARS;
    bool ok = false;
    if (nk_win32_path(path, input, WIDE_PATH_CHARS)) {
        HANDLE handle = CreateFileW(input, FILE_READ_ATTRIBUTES,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
        if (handle != INVALID_HANDLE_VALUE) {
            DWORD length = GetFinalPathNameByHandleW(handle, resolved, WIDE_PATH_CHARS,
                                                     FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
            CloseHandle(handle);
            ok = length > 0 && length < WIDE_PATH_CHARS &&
                 WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, resolved, -1,
                                     out, (int)out_size, NULL, NULL) > 0;
        }
    }
    free(input);
    return ok;
#else
    return nk_platform_absolute_path(path, out, out_size);
#endif
}

static bool package_path_is_within(const char *root, const char *path) {
    char abs_root[NK_MAX_PATH * 2];
    char abs_path[NK_MAX_PATH * 2];
    if (!package_resolved_path(root, abs_root, sizeof(abs_root)) ||
        !package_resolved_path(path, abs_path, sizeof(abs_path))) return false;
    size_t root_length = strlen(abs_root);
    while (root_length > 1 &&
           (abs_root[root_length - 1] == '/' || abs_root[root_length - 1] == '\\')) {
        abs_root[--root_length] = '\0';
    }
    if (nk_platform_paths_fold_case()) {
        /* NTFS names fold case: GetFinalPathNameByHandleW gives one spelling of
           the root, and a path under it may differ from that only in case. */
        for (size_t i = 0; i < root_length; i++) {
            if (nk_ascii_lower((unsigned char)abs_root[i]) !=
                nk_ascii_lower((unsigned char)abs_path[i])) return false;
        }
    } else if (strncmp(abs_root, abs_path, root_length) != 0) {
        /* realpath() names on a case-sensitive file system: a sibling that differs
           from the root only in case is a different folder, outside the package. */
        return false;
    }
    return abs_path[root_length] == '/' || abs_path[root_length] == '\\';
}

static bool package_path_is_symlink(const char *path) {
    if (!path || !*path) return true;
#if defined(_WIN32) || defined(_WIN64)
    WCHAR wide[32768];
    if (!nk_win32_path(path, wide, 32768)) return true;
    DWORD attributes = GetFileAttributesW(wide);
    return attributes == INVALID_FILE_ATTRIBUTES ||
           (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
#else
    struct stat info;
    return lstat(path, &info) != 0 || S_ISLNK(info.st_mode);
#endif
}

static bool package_direct_file(const char *package_root, const char *relative,
                                char *out_path, size_t out_size) {
    if (!relative || !is_valid_artifact_path(relative)) return false;
    char joined[NK_MAX_PATH * 2];
    if (!package_join_path(joined, sizeof(joined), package_root, relative) ||
        !nk_platform_file_exists(joined) ||
        package_path_is_symlink(joined) ||
        !package_path_is_within(package_root, joined)) return false;
    char absolute[NK_MAX_PATH * 2];
    if (!nk_platform_absolute_path(joined, absolute, sizeof(absolute)) ||
        strlen(absolute) >= out_size) return false;
    snprintf(out_path, out_size, "%s", absolute);
    return true;
}

static void package_identity_finish(NkSha256 *ctx, char out_hex[65]);

static void package_hash_bytes(const char *text, size_t length, char out_hex[65]) {
    NkSha256 ctx;
    nk_sha256_init(&ctx);
    nk_sha256_update(&ctx, (const uint8_t *)text, length);
    package_identity_finish(&ctx, out_hex);
}

#if defined(NK_TITLE_MANIFEST_TEST_SEAMS)
static size_t s_test_hashed_files = 0u;
#endif

static bool package_hash_file(const char *path, char out_hex[65]) {
    FILE *file = nk_fopen_utf8(path, "rb");
    if (!file) return false;
#if defined(NK_TITLE_MANIFEST_TEST_SEAMS)
    s_test_hashed_files++;
#endif
    NkSha256 ctx;
    nk_sha256_init(&ctx);
    uint8_t buffer[32768];
    size_t count;
    bool ok = true;
    while ((count = fread(buffer, 1, sizeof(buffer), file)) != 0) {
        if (manifest_cancelled()) {
            ok = false;
            break;
        }
        nk_sha256_update(&ctx, buffer, count);
    }
    if (ferror(file)) ok = false;
    fclose(file);
    if (!ok) return false;
    package_identity_finish(&ctx, out_hex);
    return true;
}

/* The identity of one package input file that the validation cache is keyed on.
 *
 * It is (size, write timestamp, platform change value). The change value is the
 * field that can see a same-size edit inside one write-timestamp tick. Size and
 * write timestamp alone cannot: Windows moves ftLastWriteTime in ~15.6 ms steps
 * and the POSIX timestamp is only as fine as the filesystem reports, so a
 * rewrite that lands in the same step as the state it follows is
 * indistinguishable from the bytes that were read (#683).
 *
 * The change value is NTFS `ChangeTime` (GetFileInformationByHandleEx with
 * FileBasicInfo) on Windows and st_ctim on POSIX. These are filesystem
 * timestamps, not generation counters: a write normally advances them, but
 * filesystem support and resolution vary. If the value advances, a same-size
 * edit remains visible even when the write timestamp is restored. An edit that
 * lands within both timestamp granularities can still collide and return a
 * cache hit; guaranteed byte-level detection would require hashing contents.
 *
 * This is a strict addition to the previous key: equality can only become
 * harder to satisfy, so the field can turn a false hit into a miss (which
 * revalidates the package) and never the other way round. Where a filesystem
 * does not report a change value, or the file cannot be opened for its
 * metadata, the field stays 0 and the identity degrades to exactly the old
 * (size, write timestamp) key. */
typedef struct {
    uint64_t size;
    uint64_t modified;
    uint64_t changed;
    /* For the source-media display memo only (media_file_id); the package status identity
       above keeps its three fields. `complete` is true when every field below was read. */
    uint64_t created;          /* Windows: the creation time; POSIX: 0 */
    uint64_t volume;           /* Windows: the volume serial number; POSIX: st_dev */
    uint64_t file;             /* Windows: the file index; POSIX: st_ino */
    uint64_t now;              /* the clock when it was read, in the times' units */
    uint64_t units_per_second; /* 10000000 (Windows, 100 ns) or 1000000000 (POSIX) */
    bool complete;
} PackageFileIdentity;

static void package_identity_update_u64(NkSha256 *ctx, uint64_t value);
static bool package_local_identity_file(const char *user_data_root,
                                       const char *disc_id,
                                       char out_path[NK_MAX_PATH * 2]);

static bool package_file_identity_equal(const PackageFileIdentity *left,
                                        const PackageFileIdentity *right) {
    return left && right && left->size == right->size &&
           left->modified == right->modified &&
           left->changed == right->changed;
}

typedef struct {
    bool valid;
    uint64_t catalog_epoch;
    uint32_t player_abi_version;
    char package_root[NK_MAX_PATH];
    char disc_id[NK_MAX_DISC_ID_LEN];
    char title_id[NK_TITLE_ID_MAX_CHARS + 1u];
    char identity_digest[65];
    char package_digest[65];
    char status_identity_digest[65];
    char current_input_identity_digest[65];
    char disc_version[32];
    NkRuntimePackageInfo info;
} PackageValidationCache;

static PackageValidationCache s_package_validation_cache;
#if defined(_WIN32) || defined(_WIN64)
static SRWLOCK s_package_validation_cache_lock = SRWLOCK_INIT;
static void package_validation_cache_lock(void) {
    AcquireSRWLockExclusive(&s_package_validation_cache_lock);
}
static void package_validation_cache_unlock(void) {
    ReleaseSRWLockExclusive(&s_package_validation_cache_lock);
}
static SRWLOCK s_media_memo_lock = SRWLOCK_INIT;
static void media_memo_lock(void) { AcquireSRWLockExclusive(&s_media_memo_lock); }
static void media_memo_unlock(void) { ReleaseSRWLockExclusive(&s_media_memo_lock); }
#else
static pthread_mutex_t s_package_validation_cache_lock = PTHREAD_MUTEX_INITIALIZER;
static void package_validation_cache_lock(void) {
    (void)pthread_mutex_lock(&s_package_validation_cache_lock);
}
static void package_validation_cache_unlock(void) {
    (void)pthread_mutex_unlock(&s_package_validation_cache_lock);
}
static pthread_mutex_t s_media_memo_lock = PTHREAD_MUTEX_INITIALIZER;
static void media_memo_lock(void) { (void)pthread_mutex_lock(&s_media_memo_lock); }
static void media_memo_unlock(void) { (void)pthread_mutex_unlock(&s_media_memo_lock); }
#endif

/* White-box seams (#670), compiled only into a test build that defines
   NK_TITLE_MANIFEST_TEST_SEAMS (the player-state test binary), the same shape
   as SR_CD_TEST_HOOKS and SR_PROFILER_SELFTEST. Production builds contain no
   seam storage, no setter, and no branch at the publication point. A test
   installs a checkpoint so a catalog clear/reload lands deterministically at
   the cache publication point, then reads back what was actually published:
   which catalog epoch the entry is stamped with and the status identity digest
   it carries. Without the read-back the coherence of a published entry (stamp
   epoch == digest epoch) is not observable, because the epoch field alone
   already makes a mixed entry unservable. */
#if defined(NK_TITLE_MANIFEST_TEST_SEAMS)
static NkPackageValidationCheckpointFn s_package_validation_checkpoint = NULL;
static void *s_package_validation_checkpoint_ctx = NULL;

void nk_title_manifest_test_set_validation_checkpoint(
    NkPackageValidationCheckpointFn checkpoint, void *ctx) {
    s_package_validation_checkpoint = checkpoint;
    s_package_validation_checkpoint_ctx = ctx;
}

static NkPackageValidationCheckpointFn s_android_inbox_checkpoint = NULL;
static void *s_android_inbox_checkpoint_ctx = NULL;

void nk_title_manifest_test_set_android_inbox_checkpoint(
    NkPackageValidationCheckpointFn checkpoint, void *ctx) {
    s_android_inbox_checkpoint = checkpoint;
    s_android_inbox_checkpoint_ctx = ctx;
}

size_t nk_title_manifest_test_hashed_files(void) {
    return s_test_hashed_files;
}

bool nk_title_manifest_test_package_cache_entry(uint64_t *out_catalog_epoch,
                                                char out_status_identity[65]) {
    package_validation_cache_lock();
    bool valid = s_package_validation_cache.valid;
    if (out_catalog_epoch) {
        *out_catalog_epoch = s_package_validation_cache.catalog_epoch;
    }
    if (out_status_identity) {
        snprintf(out_status_identity, 65, "%s",
                 s_package_validation_cache.status_identity_digest);
    }
    package_validation_cache_unlock();
    return valid;
}
#endif /* NK_TITLE_MANIFEST_TEST_SEAMS */

static bool package_file_identity(const char *path, PackageFileIdentity *identity) {
    if (!path || !identity) return false;
    memset(identity, 0, sizeof(*identity));
#if defined(_WIN32) || defined(_WIN64)
    WCHAR wide[32768];
    if (!nk_win32_path(path, wide, 32768)) return false;
    WIN32_FILE_ATTRIBUTE_DATA data;
    if (!GetFileAttributesExW(wide, GetFileExInfoStandard, &data) ||
        (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) return false;
    identity->size = ((uint64_t)data.nFileSizeHigh << 32) | data.nFileSizeLow;
    identity->modified = ((uint64_t)data.ftLastWriteTime.dwHighDateTime << 32) |
                         data.ftLastWriteTime.dwLowDateTime;
    /* Read-only metadata access: this must not require write rights, and it
       must not perturb what it reports. A file another process holds without
       read sharing degrades the identity to (size, write timestamp). */
    HANDLE handle = CreateFileW(wide, FILE_READ_ATTRIBUTES,
                                FILE_SHARE_READ | FILE_SHARE_WRITE |
                                    FILE_SHARE_DELETE,
                                NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (handle != INVALID_HANDLE_VALUE) {
        FILE_BASIC_INFO basic;
        BY_HANDLE_FILE_INFORMATION info;
        memset(&basic, 0, sizeof(basic));
        memset(&info, 0, sizeof(info));
        if (GetFileInformationByHandleEx(handle, FileBasicInfo, &basic,
                                         sizeof(basic))) {
            identity->changed = (uint64_t)basic.ChangeTime.QuadPart;
            if (GetFileInformationByHandle(handle, &info) &&
                (uint64_t)basic.LastWriteTime.QuadPart == identity->modified &&
                (((uint64_t)info.nFileSizeHigh << 32) | info.nFileSizeLow) ==
                    identity->size) {
                identity->created = (uint64_t)basic.CreationTime.QuadPart;
                identity->volume = info.dwVolumeSerialNumber;
                identity->file = ((uint64_t)info.nFileIndexHigh << 32) | info.nFileIndexLow;
                identity->complete = true;
            }
        }
        CloseHandle(handle);
    }
    FILETIME clock_now;
    GetSystemTimeAsFileTime(&clock_now);
    identity->now = ((uint64_t)clock_now.dwHighDateTime << 32) | clock_now.dwLowDateTime;
    identity->units_per_second = 10000000ull;
#else
    if (!nk_shared_posix_stat_times_ns(path, true, &identity->size, &identity->modified,
                                       &identity->changed, &identity->volume, &identity->file)) {
        return false;
    }
    identity->units_per_second = 1000000000ull;
    struct timespec clock_now;
    if (clock_gettime(CLOCK_REALTIME, &clock_now) == 0 && clock_now.tv_sec >= 0) {
        identity->now = (uint64_t)clock_now.tv_sec * 1000000000ull +
                        (uint64_t)clock_now.tv_nsec;
        identity->complete = true;
    }
#endif
    return true;
}

/* What the display memo keys an image by, besides its path: none of it proves content
   (nk_title_manifest.h). Times are in the host's file-time units (100 ns on Windows, 1 ns on
   POSIX); `now` and `units_per_second` are not part of the key. */
typedef PackageFileIdentity MediaFileId;

/* A digest is stored only for an image whose last-write and change times are both at least
   this many seconds old: a write within the file system's timestamp granularity (2 s on FAT)
   can leave the times as they were. */
#define MEDIA_SETTLED_SECONDS 3u
#if defined(NK_TITLE_MANIFEST_TEST_SEAMS)
unsigned nk_title_manifest_test_media_age_seconds;
#endif

/* The image's identity (package_file_identity), and in `settled` whether its times are old
   enough to store a digest under. False when any field cannot be read: such an image is never
   memoized. */
static bool media_file_id(const char *path, MediaFileId *id, bool *settled) {
    if (!path || !*path || !id || !settled) return false;
    *settled = false;
    if (!package_file_identity(path, id) || !id->complete) return false;
#if defined(NK_TITLE_MANIFEST_TEST_SEAMS)
    id->now += (uint64_t)nk_title_manifest_test_media_age_seconds * id->units_per_second;
#endif
    uint64_t margin = (uint64_t)MEDIA_SETTLED_SECONDS * id->units_per_second;
    *settled = id->now >= margin && id->modified <= id->now - margin &&
               id->changed <= id->now - margin;
    return true;
}

static bool media_file_id_equal(const MediaFileId *a, const MediaFileId *b) {
    return a->size == b->size && a->modified == b->modified && a->changed == b->changed &&
           a->created == b->created && a->volume == b->volume && a->file == b->file;
}

typedef struct {
    char *member;
    char sha256[65];
} MediaMemoDigest;

typedef struct {
    char *path;
    MediaFileId id;
    MediaMemoDigest *digests;
    size_t count;
    size_t capacity;
    uint64_t last_used;
} MediaMemoImage;

/* In memory only, never written: at most this many images (the least recently used one
   makes room), each with at most this many member digests. */
#define MEDIA_MEMO_IMAGES 256u
#define MEDIA_MEMO_DIGESTS 1024u

static MediaMemoImage s_media_memo[MEDIA_MEMO_IMAGES];
static uint64_t s_media_memo_clock = 0;

static void media_memo_free_image(MediaMemoImage *image) {
    for (size_t i = 0; i < image->count; i++) free(image->digests[i].member);
    free(image->digests);
    free(image->path);
    memset(image, 0, sizeof(*image));
}

static MediaMemoImage *media_memo_find_locked(const char *path) {
    for (size_t i = 0; i < MEDIA_MEMO_IMAGES; i++) {
        if (s_media_memo[i].path && strcmp(s_media_memo[i].path, path) == 0) {
            return &s_media_memo[i];
        }
    }
    return NULL;
}

/* The display shortcut: the digest this process computed in full for `member` of the
   image at `path`, while the image had exactly this identity. */
static bool media_memo_lookup(const char *path, const MediaFileId *id, const char *member,
                              char out_hex[65]) {
    bool found = false;
    media_memo_lock();
    MediaMemoImage *image = media_memo_find_locked(path);
    if (image && media_file_id_equal(&image->id, id)) {
        for (size_t i = 0; i < image->count; i++) {
            if (strcmp(image->digests[i].member, member) == 0) {
                memcpy(out_hex, image->digests[i].sha256, 65);
                image->last_used = ++s_media_memo_clock;
                found = true;
                break;
            }
        }
    }
    media_memo_unlock();
    return found;
}

/* A digest just computed in full. When the memo holds a different digest for the same
   member under the same identity, the identity did not show the change: the image's entry
   is dropped, so the next display check hashes it again. Otherwise the digest is stored
   when `store` (the image's identity was settled and stayed the same across the hash). */
static void media_memo_record(const char *path, const MediaFileId *id, const char *member,
                              const char hex[65], bool store) {
    media_memo_lock();
    MediaMemoImage *image = media_memo_find_locked(path);
    if (image && media_file_id_equal(&image->id, id)) {
        for (size_t i = 0; i < image->count; i++) {
            if (strcmp(image->digests[i].member, member) == 0) {
                if (strcmp(image->digests[i].sha256, hex) != 0) {
                    media_memo_free_image(image);
                } else {
                    image->last_used = ++s_media_memo_clock;
                }
                media_memo_unlock();
                return;
            }
        }
    }
    if (!store) {
        media_memo_unlock();
        return;
    }
    if (image && !media_file_id_equal(&image->id, id)) {
        media_memo_free_image(image);
        image = NULL;
    }
    if (!image) {
        /* The first free slot, else the least recently used image. */
        MediaMemoImage *slot = &s_media_memo[0];
        for (size_t i = 0; i < MEDIA_MEMO_IMAGES; i++) {
            if (!s_media_memo[i].path) {
                slot = &s_media_memo[i];
                break;
            }
            if (s_media_memo[i].last_used < slot->last_used) slot = &s_media_memo[i];
        }
        if (slot->path) media_memo_free_image(slot);
        size_t length = strlen(path);
        slot->path = (char *)malloc(length + 1u);
        if (!slot->path) {
            media_memo_unlock();
            return;
        }
        memcpy(slot->path, path, length + 1u);
        slot->id = *id;
        image = slot;
    }
    if (image->count == image->capacity) {
        size_t capacity = image->capacity ? image->capacity * 2u : 8u;
        MediaMemoDigest *grown = capacity <= MEDIA_MEMO_DIGESTS
            ? (MediaMemoDigest *)realloc(image->digests, capacity * sizeof(*grown)) : NULL;
        if (!grown) {
            media_memo_unlock();
            return;
        }
        image->digests = grown;
        image->capacity = capacity;
    }
    size_t length = strlen(member);
    char *copy = (char *)malloc(length + 1u);
    if (copy) {
        memcpy(copy, member, length + 1u);
        image->digests[image->count].member = copy;
        memcpy(image->digests[image->count].sha256, hex, 65);
        image->count++;
    }
    image->last_used = ++s_media_memo_clock;
    media_memo_unlock();
}

/* One check's view of an image: its identity before any member was hashed, the digests
   this check computed in full (recorded in the memo when the check ends), and the read
   buffer it reuses. A member the check meets twice is hashed once. */
typedef struct {
    const char *path;
    NkSourceMediaCheck check;
    MediaFileId id;
    bool id_known;
    bool settled;
    uint8_t *chunk;
    uint32_t chunk_size;
    struct {
        const char *member;
        bool ok;
        bool hashed;
        char sha256[65];
    } seen[64];
    size_t seen_count;
} MediaCheck;

static void media_check_begin(MediaCheck *check, const char *path, NkSourceMediaCheck use) {
    memset(check, 0, sizeof(*check));
    check->path = path;
    check->check = use;
    check->id_known = media_file_id(path, &check->id, &check->settled);
}

/* The member's digest: from this check if it already met the member, from the memo for a
   display check, else hashed in full. */
static bool media_check_member(MediaCheck *check, NkIsoReader *reader, const char *member,
                               uint32_t max_bytes, bool cancellable, char out_hex[65]) {
    for (size_t i = 0; i < check->seen_count; i++) {
        if (strcmp(check->seen[i].member, member) == 0) {
            if (check->seen[i].ok) memcpy(out_hex, check->seen[i].sha256, 65);
            return check->seen[i].ok;
        }
    }
    bool ok;
    bool hashed = false;
    if (check->check == NK_SOURCE_MEDIA_DISPLAY && check->id_known && check->settled &&
        media_memo_lookup(check->path, &check->id, member, out_hex)) {
        ok = true;
    } else {
        if (!check->chunk) {
            check->chunk = (uint8_t *)malloc(NK_MEDIA_HASH_CHUNK);
            check->chunk_size = check->chunk ? NK_MEDIA_HASH_CHUNK : 0u;
        }
        ok = media_member_sha256(reader, member, max_bytes, cancellable,
                                 check->chunk, check->chunk_size, out_hex);
        hashed = ok;
    }
    if (check->seen_count < sizeof(check->seen) / sizeof(check->seen[0])) {
        check->seen[check->seen_count].member = member;
        check->seen[check->seen_count].ok = ok;
        check->seen[check->seen_count].hashed = hashed;
        if (ok) memcpy(check->seen[check->seen_count].sha256, out_hex, 65);
        check->seen_count++;
    }
    return ok;
}

/* Records what the check hashed in full, then frees its buffer. A digest is stored only
   when the image's identity was settled before the first hash and is the same now. */
static void media_check_end(MediaCheck *check) {
    if (check->id_known) {
        MediaFileId after;
        bool settled_after = false;
        bool same = media_file_id(check->path, &after, &settled_after) &&
                    media_file_id_equal(&after, &check->id);
        for (size_t i = 0; i < check->seen_count; i++) {
            if (!check->seen[i].hashed) continue;
            media_memo_record(check->path, &check->id, check->seen[i].member,
                              check->seen[i].sha256, check->settled && same);
        }
    }
    free(check->chunk);
    check->chunk = NULL;
}

static void package_cache_identity_update_text(NkSha256 *ctx, const char *text) {
    const char *value = text ? text : "";
    nk_sha256_update(ctx, (const uint8_t *)value, strlen(value) + 1);
}

static void package_cache_identity_update_file(NkSha256 *ctx,
                                               const char *relative,
                                               const char *path) {
    PackageFileIdentity identity;
    bool present = package_file_identity(path, &identity);
    uint8_t present_byte = present ? 1u : 0u;
    package_cache_identity_update_text(ctx, relative);
    nk_sha256_update(ctx, &present_byte, sizeof(present_byte));
    if (present) {
        package_identity_update_u64(ctx, identity.size);
        package_identity_update_u64(ctx, identity.modified);
        package_identity_update_u64(ctx, identity.changed);
    }
}

static bool package_completion_identity(const char *package_root,
                                        char out_digest[65],
                                        char out_manifest_digest[65]);

static bool nk_title_manifest_aot_package_cache_identity_at_epoch(
    const char *user_data_root,
    const char *disc_id,
    const char *enhancement_package_id,
    const char *title_id,
    bool is_experimental,
    const char *selected_executable,
    const char *current_disc_version,
    const char *source_iso_path,
    uint32_t player_abi_version,
    uint64_t catalog_epoch,
    char out_identity[65]
) {
    if (out_identity) out_identity[0] = '\0';
    char normalized[10];
    if (!user_data_root || !*user_data_root || !title_id || !out_identity ||
        !nk_manifest_normalize_disc_id(disc_id, normalized)) return false;

    char package_relative[NK_MAX_DISC_ID_LEN + NK_MAX_ENHANCEMENT_PACKAGE_ID + 32];
    char package_root[NK_MAX_PATH * 2];
    char package_path[NK_MAX_PATH * 2];
    char report_path[NK_MAX_PATH * 2];
    char completion_path[NK_MAX_PATH * 2];
    if (!package_variant_relative(normalized, enhancement_package_id,
                                  package_relative, sizeof(package_relative)) ||
        !package_join_path(package_root, sizeof(package_root), user_data_root,
                           package_relative) ||
        !package_direct_file(package_root, "package.json", package_path,
                             sizeof(package_path)) ||
        !package_direct_file(package_root, "build-report.json", report_path,
                             sizeof(report_path)) ||
        !package_direct_file(package_root, NK_AOT_COMPLETION_MANIFEST,
                             completion_path, sizeof(completion_path))) return false;

    NkSha256 identity_ctx;
    nk_sha256_init(&identity_ctx);
    package_cache_identity_update_text(&identity_ctx, "nk-aot-package-status-v1");
    package_cache_identity_update_text(&identity_ctx, user_data_root);
    package_cache_identity_update_text(&identity_ctx, normalized);
    /* Only an enhanced build adds its id, so the authentic package's identity
       is the one it had before enhanced builds had their own folder. */
    if (enhancement_package_id && enhancement_package_id[0]) {
        package_cache_identity_update_text(&identity_ctx, "enhancement-package");
        package_cache_identity_update_text(&identity_ctx, enhancement_package_id);
    }
    package_cache_identity_update_text(&identity_ctx, title_id);
    package_cache_identity_update_text(&identity_ctx, selected_executable);
    package_cache_identity_update_text(&identity_ctx, current_disc_version);
    package_cache_identity_update_file(&identity_ctx, "source-iso", source_iso_path);
    package_identity_update_u64(&identity_ctx, is_experimental ? 1u : 0u);
    package_identity_update_u64(&identity_ctx, player_abi_version);
    package_identity_update_u64(&identity_ctx, catalog_epoch);
    package_cache_identity_update_file(&identity_ctx, "package.json", package_path);
    package_cache_identity_update_file(&identity_ctx, "build-report.json", report_path);
    package_cache_identity_update_file(&identity_ctx,
                                       NK_AOT_COMPLETION_MANIFEST,
                                       completion_path);
    char input_identity_path[NK_MAX_PATH * 2];
    char input_identity_digest[65];
    if (package_local_identity_file(user_data_root, normalized,
                                    input_identity_path) &&
        package_hash_file(input_identity_path, input_identity_digest)) {
        package_cache_identity_update_text(&identity_ctx,
                                           "current-input-identity-present");
        package_cache_identity_update_text(&identity_ctx, input_identity_digest);
    } else {
        package_cache_identity_update_text(&identity_ctx,
                                           "current-input-identity-unavailable");
    }

    char executable_relative[NK_MAX_PATH] = "";
    char executable_path[NK_MAX_PATH * 2] = "";
    char *package_text = NULL;
    size_t package_length = 0;
    char parse_error[160] = "";
    if (package_read_json(package_path, NK_MANIFEST_MAX_BYTES, NULL, &package_text,
                          &package_length, parse_error, sizeof(parse_error))) {
        JsonNode *package = json_parse(package_text, package_length, parse_error,
                                       sizeof(parse_error));
        free(package_text);
        if (package) {
            const char *relative = NULL;
            const JsonNode *executable = obj_get(package, "executable");
            if (executable && executable->type == JSON_OBJECT &&
                package_string(obj_get(executable, "path"), &relative) &&
                is_valid_portable_path(relative) &&
                package_direct_file(package_root, relative, executable_path,
                                    sizeof(executable_path))) {
                snprintf(executable_relative, sizeof(executable_relative), "%s",
                         relative);
            }
            json_free(package);
        }
    }
    package_cache_identity_update_file(&identity_ctx,
                                       executable_relative[0]
                                           ? executable_relative : "executable-unresolved",
                                       executable_path[0] ? executable_path : package_path);

    /* Bind status-cache entries to every completion artifact as well as the
       completion manifest itself. If a runtime image disappears, the
       otherwise-stable package/report metadata must not keep the old status. */
    char completion_digest[65];
    if (!package_completion_identity(package_root, completion_digest, NULL)) return false;
    package_cache_identity_update_text(&identity_ctx, completion_digest);

    /* The validator also requires the runtime image derived from the
       executable path, whether or not a future completion schema lists it. */
    if (!executable_relative[0]) return false;
    char image_relative[NK_MAX_PATH];
    const char *extension = strrchr(executable_relative, '.');
    size_t stem_length = extension && extension != executable_relative
        ? (size_t)(extension - executable_relative) : strlen(executable_relative);
    int image_name_length = snprintf(image_relative, sizeof(image_relative),
                                     "%.*s_image.bin", (int)stem_length,
                                     executable_relative);
    char image_path[NK_MAX_PATH * 2];
    if (image_name_length <= 0 ||
        (size_t)image_name_length >= sizeof(image_relative) ||
        !package_direct_file(package_root, image_relative, image_path,
                             sizeof(image_path))) return false;
    package_cache_identity_update_file(&identity_ctx, image_relative, image_path);

    if (is_experimental) {
        char profile_relative[NK_MAX_DISC_ID_LEN + 64];
        char profile_path[NK_MAX_PATH * 2];
        if (snprintf(profile_relative, sizeof(profile_relative),
                     "experimental%c%s%cprofile.json",
                     nk_platform_path_separator(), normalized,
                     nk_platform_path_separator()) < 0 ||
            !package_join_path(profile_path, sizeof(profile_path), user_data_root,
                               profile_relative)) return false;
        package_cache_identity_update_file(&identity_ctx, profile_relative,
                                           profile_path);

        char *profile_text = NULL;
        size_t profile_length = 0;
        if (package_read_json(profile_path, NK_MANIFEST_MAX_BYTES, NULL, &profile_text,
                              &profile_length, parse_error, sizeof(parse_error))) {
            JsonNode *profile = json_parse(profile_text, profile_length,
                                           parse_error, sizeof(parse_error));
            free(profile_text);
            if (profile) {
                const JsonNode *profile_identity = obj_get(profile, "input_identity");
                const char *profile_disc = NULL;
                const char *profile_executable = NULL;
                const char *profile_executable_hash = NULL;
                const char *profile_elf_hash = NULL;
                if (profile_identity && profile_identity->type == JSON_OBJECT &&
                    package_string(obj_get(profile_identity, "disc_id"), &profile_disc) &&
                    package_string(obj_get(profile_identity, "selected_executable"),
                                   &profile_executable) &&
                    package_sha256(obj_get(profile_identity, "executable_sha256"),
                                   &profile_executable_hash) &&
                    package_sha256(obj_get(profile_identity, "elf_sha256"),
                                   &profile_elf_hash)) {
                    package_cache_identity_update_text(&identity_ctx, profile_disc);
                    package_cache_identity_update_text(&identity_ctx, profile_executable);
                    package_cache_identity_update_text(&identity_ctx,
                                                       profile_executable_hash);
                    package_cache_identity_update_text(&identity_ctx, profile_elf_hash);
                } else {
                    package_cache_identity_update_text(&identity_ctx,
                                                       "profile-identity-unresolved");
                }
                json_free(profile);
            } else {
                package_cache_identity_update_text(&identity_ctx,
                                                   "profile-json-invalid");
            }
        } else {
            package_cache_identity_update_text(&identity_ctx,
                                               "profile-json-unavailable");
        }
    }

    package_identity_finish(&identity_ctx, out_identity);
    return true;
}

bool nk_title_manifest_aot_package_cache_identity(
    const char *user_data_root,
    const char *disc_id,
    const char *enhancement_package_id,
    const char *title_id,
    bool is_experimental,
    const char *selected_executable,
    const char *current_disc_version,
    const char *source_iso_path,
    uint32_t player_abi_version,
    char out_identity[65]
) {
    uint64_t catalog_epoch = nk_title_catalog_epoch();
    return nk_title_manifest_aot_package_cache_identity_at_epoch(
        user_data_root, disc_id, enhancement_package_id, title_id, is_experimental,
        selected_executable, current_disc_version, source_iso_path,
        player_abi_version,
        catalog_epoch, out_identity);
}

static void package_identity_update_u64(NkSha256 *ctx, uint64_t value) {
    uint8_t bytes[8];
    for (size_t i = 0; i < sizeof(bytes); i++) {
        bytes[i] = (uint8_t)(value >> (i * 8));
    }
    nk_sha256_update(ctx, bytes, sizeof(bytes));
}

static void declaration_tag(NkSha256 *hash, uint8_t tag) {
    nk_sha256_update(hash, &tag, 1);
}

static void declaration_string(NkSha256 *hash, const char *text) {
    size_t length = strlen(text);
    declaration_tag(hash, 's');
    package_identity_update_u64(hash, length);
    nk_sha256_update(hash, (const uint8_t *)text, length);
}

static int compare_declaration_members(const void *left, const void *right) {
    const JsonMember *const *first = left;
    const JsonMember *const *second = right;
    return strcmp((*first)->key, (*second)->key);
}

/* v1 typed source fingerprint. Keep the tags and payload encodings in sync
 * with enhancement_declaration_fingerprint in tools/nk_core/package_cache.py. */
static bool declaration_hash_node(NkSha256 *hash, const JsonNode *node) {
    switch (node->type) {
        case JSON_NULL:
            declaration_tag(hash, 'n');
            return true;
        case JSON_BOOL:
            declaration_tag(hash, node->u.bool_val ? 't' : 'f');
            return true;
        case JSON_NUMBER:
            if (node->u.num.is_integer) {
                if (node->u.num.integer_overflow) return false;
                declaration_tag(hash, 'i');
                package_identity_update_u64(hash, (uint64_t)node->u.num.int_val);
            } else {
                uint64_t bits;
                if (FLT_RADIX != 2 || DBL_MANT_DIG != 53 || DBL_MAX_EXP != 1024 ||
                    sizeof(bits) != sizeof(node->u.num.num_val) ||
                    !isfinite(node->u.num.num_val)) return false;
                memcpy(&bits, &node->u.num.num_val, sizeof(bits));
                declaration_tag(hash, 'd');
                package_identity_update_u64(hash, bits);
            }
            return true;
        case JSON_STRING:
            declaration_string(hash, node->u.str_val);
            return true;
        case JSON_ARRAY:
            declaration_tag(hash, 'a');
            package_identity_update_u64(hash, node->u.arr.count);
            for (size_t i = 0; i < node->u.arr.count; i++) {
                if (!declaration_hash_node(hash, node->u.arr.items[i])) return false;
            }
            return true;
        case JSON_OBJECT: {
            declaration_tag(hash, 'o');
            size_t count = node->u.obj.count;
            package_identity_update_u64(hash, count);
            if (count == 0) return true;
            const JsonMember **order = malloc(count * sizeof(*order));
            if (!order) return false;
            for (size_t i = 0; i < count; i++) order[i] = &node->u.obj.members[i];
            qsort(order, count, sizeof(*order), compare_declaration_members);
            bool ok = true;
            for (size_t i = 0; ok && i < count; i++) {
                declaration_string(hash, order[i]->key);
                ok = declaration_hash_node(hash, order[i]->val);
            }
            free(order);
            return ok;
        }
    }
    return false;
}

static bool declaration_symbol_map(const char *path, char out[65]) {
    const size_t length = strlen(path);
    if (length < 5 || strcmp(path + length - 5, ".json") != 0) return false;
    char sidecar[NK_MAX_PATH + sizeof(".symbols.json")];
    int written = snprintf(sidecar, sizeof(sidecar), "%.*s.symbols.json", (int)(length - 5), path);
    if (written < 0 || (size_t)written >= sizeof(sidecar)) return false;
    return !nk_platform_file_exists(sidecar) || package_hash_file(sidecar, out);
}

bool nk_title_manifest_enhancement_declaration_identity(
    const char *path, const char *id, const char *title_id, bool read_symbol_map,
    NkEnhancementDeclarationIdentity *out
) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (!id || !title_id) return false;
    char *source = NULL;
    size_t length = 0;
    if (!package_read_json(path, NK_ACE_DECLARATION_MAX_BYTES, NULL, &source, &length, NULL, 0)) {
        return false;
    }
    /* nk_json exposes C strings, so refuse decoded NULs before parsing can
     * discard their suffix. Skip escaped backslashes as a single escape. */
    for (size_t i = 0; i + 1 < length; i++) {
        if (source[i] != '\\') continue;
        i++;
        if (length - i >= 5 && memcmp(source + i, "u0000", 5) == 0) {
            free(source);
            return false;
        }
    }
    JsonNode *root = nk_json_parse_number_limit(source, length, NK_ACE_DECLARATION_MAX_BYTES,
                                                NULL, 0);
    free(source);
    const char *recorded_id = NULL;
    const char *recorded_title = NULL;
    bool matches = package_string(obj_get(root, "id"), &recorded_id) &&
                   strcmp(recorded_id, id) == 0 &&
                   package_string(obj_get(root, "target_title_id"), &recorded_title) &&
                   strcmp(recorded_title, title_id) == 0;
    NkSha256 hash;
    nk_sha256_init(&hash);
    static const uint8_t domain[] = "nakagawa-ace-declaration-v1";
    nk_sha256_update(&hash, domain, sizeof(domain));
    bool use_sidecar = read_symbol_map && obj_get(root, "published_package") == NULL;
    bool ok = matches && declaration_hash_node(&hash, root);
    json_free(root);
    if (!ok || (use_sidecar && !declaration_symbol_map(path, out->symbol_map_sha256))) return false;
    package_identity_finish(&hash, out->fingerprint);
    return true;
}

static void package_identity_update_file(NkSha256 *ctx, const char *relative,
                                         const PackageFileIdentity *identity) {
    nk_sha256_update(ctx, (const uint8_t *)relative, strlen(relative) + 1);
    package_identity_update_u64(ctx, identity->size);
    package_identity_update_u64(ctx, identity->modified);
    package_identity_update_u64(ctx, identity->changed);
}

static void package_identity_finish(NkSha256 *ctx, char out_hex[65]) {
    uint8_t digest[32];
    static const char hex[] = "0123456789abcdef";
    nk_sha256_finish(ctx, digest);
    for (size_t i = 0; i < sizeof(digest); i++) {
        out_hex[i * 2] = hex[digest[i] >> 4];
        out_hex[i * 2 + 1] = hex[digest[i] & 0x0f];
    }
    out_hex[64] = '\0';
}

static bool package_completion_identity(const char *package_root,
                                        char out_digest[65],
                                        char out_manifest_digest[65]) {
    char completion_path[NK_MAX_PATH * 2];
    if (!package_direct_file(package_root, NK_AOT_COMPLETION_MANIFEST,
                             completion_path, sizeof(completion_path))) return false;
    PackageFileIdentity completion_identity;
    if (!package_file_identity(completion_path, &completion_identity)) return false;

    char *completion_text = NULL;
    size_t completion_length = 0;
    char error[256] = "";
    if (!package_read_json(completion_path, 1024u * 1024u, NULL,
                           &completion_text, &completion_length,
                           error, sizeof(error))) return false;
    PackageFileIdentity completion_identity_after;
    if (!package_file_identity(completion_path, &completion_identity_after) ||
        !package_file_identity_equal(&completion_identity,
                                     &completion_identity_after)) {
        free(completion_text);
        return false;
    }
    JsonNode *completion = json_parse(completion_text, completion_length,
                                      error, sizeof(error));
    if (completion && out_manifest_digest) {
        package_hash_bytes(completion_text, completion_length, out_manifest_digest);
    }
    free(completion_text);
    if (!completion) return false;

    const JsonNode *artifacts = obj_get(completion, "artifacts");
    bool ok = artifacts && artifacts->type == JSON_ARRAY &&
              artifacts->u.arr.count > 0;
    NkSha256 ctx;
    nk_sha256_init(&ctx);
    if (ok) {
        package_identity_update_file(&ctx, NK_AOT_COMPLETION_MANIFEST,
                                     &completion_identity);
        package_identity_update_u64(&ctx, artifacts->u.arr.count);
        for (size_t i = 0; ok && i < artifacts->u.arr.count; i++) {
            const JsonNode *record = artifacts->u.arr.items[i];
            const char *relative = NULL;
            char artifact_path[NK_MAX_PATH * 2];
            PackageFileIdentity artifact_identity;
            ok = record && record->type == JSON_OBJECT &&
                 package_string(obj_get(record, "path"), &relative) &&
                 is_valid_artifact_path(relative) &&
                 package_direct_file(package_root, relative, artifact_path,
                                     sizeof(artifact_path)) &&
                 package_file_identity(artifact_path, &artifact_identity);
            if (ok) package_identity_update_file(&ctx, relative, &artifact_identity);
        }
    }
    if (ok) package_identity_finish(&ctx, out_digest);
    json_free(completion);
    return ok;
}

static bool package_validation_cache_get(
    const char *package_root,
    const char *disc_id,
    const char *title_id,
    const char *current_input_identity_digest,
    const char *disc_version,
    uint32_t player_abi_version,
    uint64_t catalog_epoch,
    const char *status_identity_digest,
    const char *package_digest,
    NkRuntimePackageInfo *out_info
) {
    if (!package_root || !disc_id || !title_id || !status_identity_digest ||
        !status_identity_digest[0] || !out_info) return false;
    PackageValidationCache cached;
    package_validation_cache_lock();
    cached = s_package_validation_cache;
    package_validation_cache_unlock();
    if (!cached.valid || cached.catalog_epoch != catalog_epoch ||
        cached.player_abi_version != player_abi_version ||
        strcmp(cached.package_root, package_root) != 0 ||
        strcmp(cached.disc_id, disc_id) != 0 ||
        strcmp(cached.title_id, title_id) != 0 ||
        strcmp(cached.current_input_identity_digest,
               current_input_identity_digest ? current_input_identity_digest : "") != 0 ||
        strcmp(cached.disc_version, disc_version ? disc_version : "") != 0 ||
        strcmp(cached.status_identity_digest, status_identity_digest) != 0) {
        return false;
    }
    char identity_digest[65] = "";
    char completion_digest[65] = "";
    /* A cached result only describes the metadata bytes it verified. */
    bool identity_valid = package_completion_identity(package_root,
                                                      identity_digest,
                                                      completion_digest);
    if (!identity_valid || strcmp(identity_digest, cached.identity_digest) != 0 ||
        strcmp(completion_digest, cached.info.completion_digest) != 0 ||
        strcmp(package_digest, cached.package_digest) != 0) {
        /* The package or completion this entry was validated against has changed, so the
           entry is no longer a cache hit. Drop it, but only when it is still the
           entry this read observed: a concurrent validation may have replaced
           it with a result for the current completion. */
        package_validation_cache_lock();
        PackageValidationCache *current = &s_package_validation_cache;
        if (current->valid &&
            current->catalog_epoch == cached.catalog_epoch &&
            current->player_abi_version == cached.player_abi_version &&
            strcmp(current->package_root, cached.package_root) == 0 &&
            strcmp(current->disc_id, cached.disc_id) == 0 &&
            strcmp(current->title_id, cached.title_id) == 0 &&
            strcmp(current->current_input_identity_digest,
                   cached.current_input_identity_digest) == 0 &&
            strcmp(current->disc_version, cached.disc_version) == 0 &&
            strcmp(current->status_identity_digest,
                   cached.status_identity_digest) == 0 &&
            strcmp(current->identity_digest, cached.identity_digest) == 0 &&
            strcmp(current->info.completion_digest, cached.info.completion_digest) == 0 &&
            strcmp(current->package_digest, cached.package_digest) == 0) {
            s_package_validation_cache.valid = false;
        }
        package_validation_cache_unlock();
        return false;
    }
    *out_info = cached.info;
    out_info->validation_cache_hit = true;
    return true;
}

static void package_validation_cache_put(
    const char *package_root,
    const char *disc_id,
    const char *title_id,
    const char *current_input_identity_digest,
    const char *disc_version,
    uint32_t player_abi_version,
    uint64_t catalog_epoch,
    const char *identity_digest,
    const char *status_identity_digest,
    const char *package_digest,
    const NkRuntimePackageInfo *info
) {
    if (!package_root || !disc_id || !title_id || !identity_digest ||
        !status_identity_digest || !info) return;
    package_validation_cache_lock();
    PackageValidationCache *cache = &s_package_validation_cache;
    cache->valid = true;
    cache->catalog_epoch = catalog_epoch;
    cache->player_abi_version = player_abi_version;
    snprintf(cache->package_root, sizeof(cache->package_root), "%s", package_root);
    snprintf(cache->disc_id, sizeof(cache->disc_id), "%s", disc_id);
    snprintf(cache->title_id, sizeof(cache->title_id), "%s", title_id);
    snprintf(cache->current_input_identity_digest,
             sizeof(cache->current_input_identity_digest), "%s",
             current_input_identity_digest ? current_input_identity_digest : "");
    snprintf(cache->disc_version, sizeof(cache->disc_version), "%s",
             disc_version ? disc_version : "");
    snprintf(cache->identity_digest, sizeof(cache->identity_digest), "%s",
             identity_digest);
    snprintf(cache->package_digest, sizeof(cache->package_digest), "%s", package_digest);
    snprintf(cache->status_identity_digest,
             sizeof(cache->status_identity_digest), "%s",
             status_identity_digest);
    cache->info = *info;
    cache->info.validation_cache_hit = false;
    package_validation_cache_unlock();
}

static void package_rebuild_reason(char *reason, size_t reason_size,
                                   const char *detail) {
    if (reason && reason_size) {
        snprintf(reason, reason_size,
            "%s Cache component/epoch mismatch or incomplete entry; "
            "build it from the library.",
            detail ? detail : "Runtime package needs rebuilding.");
    }
}

static bool package_check_sha_object(const JsonNode *node, const char *path,
                                     const char **out_sha, char *error,
                                     size_t error_size) {
    static const char * const keys[] = {"sha256", NULL};
    if (!package_check_object(node, path, keys, keys, error, error_size) ||
        !package_sha256(obj_get(node, "sha256"), out_sha)) {
        if (error && error_size && !error[0]) snprintf(error, error_size,
            "%s.sha256 must be a lowercase SHA-256 digest", path);
        return false;
    }
    return true;
}

static bool package_source_iso_path_valid(const char *path) {
    if (!path || !*path || strlen(path) > 512 || path[0] == '/' ||
        strchr(path, '\\') || strchr(path, ':')) return false;
    size_t components = 0;
    const char *part = path;
    for (const unsigned char *cursor = (const unsigned char *)path; ; cursor++) {
        unsigned char ch = *cursor;
        if (ch != '\0' && ch != '/') {
            if (ch < 0x20 || ch > 0x7e || ch == '?' || ch == '*' || ch == '"' ||
                ch == '<' || ch == '>' || ch == '|') return false;
            continue;
        }
        size_t length = (const char *)cursor - part;
        if (length == 0 || (length == 1 && part[0] == '.') ||
            (length == 2 && part[0] == '.' && part[1] == '.')) return false;
        if (components == 0) {
            static const char first_component[] = "PSP_GAME";
            if (length != sizeof(first_component) - 1) return false;
            for (size_t i = 0; i < length; i++) {
                if (nk_ascii_lower((unsigned char)part[i]) !=
                    nk_ascii_lower((unsigned char)first_component[i])) return false;
            }
        }
        components++;
        if (ch == '\0') break;
        part = (const char *)cursor + 1;
    }
    return components >= 3;
}

#if defined(NK_TITLE_MANIFEST_TEST_SEAMS)
bool nk_title_manifest_test_source_iso_path_valid(const char *path) {
    return package_source_iso_path_valid(path);
}
#endif

static bool package_validate_title_input_identity(const JsonNode *identity,
                                                  char *error,
                                                  size_t error_size) {
    static const char * const root_keys[] = {
        "format", "schema_version", "manifest", "disc", "param_sfo",
        "container", "main_executable", "modules", "psp_header",
        "source_media", NULL
    };
    static const char * const manifest_keys[] = {"id", "schema_version", NULL};
    static const char * const disc_keys[] = {"id", "region", "disc_version", NULL};
    static const char * const container_keys[] = {
        "format", "volume_id", "size_bytes", "pvd_sector", "sector_size", NULL
    };
    static const char * const executable_keys[] = {"name", "sha256", NULL};
    static const char * const module_keys[] = {"name", "sha256", NULL};
    static const char * const header_keys[] = {"sha256", "magic", NULL};
    static const char * const source_media_keys[] = {"executable", "modules", NULL};
    static const char * const source_executable_keys[] = {"path", "sha256", NULL};
    static const char * const source_module_keys[] = {"name", "path", "sha256", NULL};
    static const char * const sfo_keys[] = {
        "DISC_ID", "TITLE", "DISC_VERSION", "APP_VER", "PSP_SYSTEM_VER", "CATEGORY", NULL
    };
    static const char * const required[] = {
        "format", "schema_version", "manifest", "disc", "param_sfo",
        "container", "main_executable", "modules", "psp_header",
        "source_media", NULL
    };
    const char *value = NULL;
    if (!package_check_object(identity, "title_input_identity", root_keys, required,
                              error, error_size) ||
        !package_string(obj_get(identity, "format"), &value) ||
        strcmp(value, "nakagawa-title-input-identity") != 0 ||
        !package_number(obj_get(identity, "schema_version"), 2)) {
        if (error && error_size && !error[0]) {
            snprintf(error, error_size, "title input identity format or schema is unsupported");
        }
        return false;
    }
    const JsonNode *manifest = obj_get(identity, "manifest");
    if (!package_check_object(manifest, "title_input_identity.manifest",
                              manifest_keys, manifest_keys, error, error_size) ||
        !package_string(obj_get(manifest, "id"), NULL) ||
        !package_number(obj_get(manifest, "schema_version"), 1)) {
        if (error && error_size && !error[0]) {
            snprintf(error, error_size, "title input identity manifest record is invalid");
        }
        return false;
    }
    const JsonNode *disc = obj_get(identity, "disc");
    if (!package_check_object(disc, "title_input_identity.disc", disc_keys, disc_keys,
                              error, error_size)) return false;
    const JsonNode *disc_id = obj_get(disc, "id");
    const JsonNode *region = obj_get(disc, "region");
    const JsonNode *disc_version = obj_get(disc, "disc_version");
    if ((disc_id->type != JSON_NULL &&
         (disc_id->type != JSON_STRING || !is_valid_disc_id(disc_id->u.str_val))) ||
        (region->type != JSON_NULL && region->type != JSON_STRING) ||
        (disc_version->type != JSON_NULL && disc_version->type != JSON_STRING)) {
        snprintf(error, error_size, "title input identity disc revision record is invalid");
        return false;
    }
    const JsonNode *sfo = obj_get(identity, "param_sfo");
    if (sfo->type != JSON_NULL) {
        if (!package_check_object(sfo, "title_input_identity.param_sfo", sfo_keys,
                                  NULL, error, error_size)) return false;
        for (size_t i = 0; i < sfo->u.obj.count; i++) {
            if (sfo->u.obj.members[i].val->type != JSON_STRING) {
                snprintf(error, error_size, "title input identity PARAM.SFO fact is invalid");
                return false;
            }
        }
    }
    const JsonNode *container = obj_get(identity, "container");
    if (container->type != JSON_NULL) {
        if (!package_check_object(container, "title_input_identity.container",
                                  container_keys, container_keys, error, error_size) ||
            !package_string(obj_get(container, "format"), NULL) ||
            obj_get(container, "volume_id")->type != JSON_STRING) return false;
        const char * const number_fields[] = {"size_bytes", "pvd_sector", "sector_size", NULL};
        for (size_t i = 0; number_fields[i]; i++) {
            const JsonNode *number = obj_get(container, number_fields[i]);
            if (!number || number->type != JSON_NUMBER || !number->u.num.is_integer ||
                number->u.num.int_val < 0) {
                snprintf(error, error_size, "title input identity container metadata is invalid");
                return false;
            }
        }
    }
    const JsonNode *executable = obj_get(identity, "main_executable");
    const char *executable_name = NULL;
    if (!package_check_object(executable, "title_input_identity.main_executable",
                              executable_keys, executable_keys, error, error_size) ||
        !package_string(obj_get(executable, "name"), &executable_name) ||
        !package_sha256(obj_get(executable, "sha256"), NULL)) {
        if (error && error_size && !error[0]) {
            snprintf(error, error_size, "title input identity main executable record is invalid");
        }
        return false;
    }
    const JsonNode *modules = obj_get(identity, "modules");
    if (!modules || modules->type != JSON_ARRAY) {
        snprintf(error, error_size, "title input identity modules must be an array");
        return false;
    }
    for (size_t i = 0; i < modules->u.arr.count; i++) {
        const JsonNode *module = modules->u.arr.items[i];
        const char *name = NULL;
        if (!package_check_object(module, "title_input_identity.modules[]",
                                  module_keys, module_keys, error, error_size) ||
            !package_string(obj_get(module, "name"), &name) ||
            !package_sha256(obj_get(module, "sha256"), NULL)) return false;
        for (size_t j = 0; j < i; j++) {
            const char *prior = NULL;
            if (package_string(obj_get(modules->u.arr.items[j], "name"), &prior) &&
                nk_ascii_casecmp(name, prior) == 0) {
                snprintf(error, error_size, "title input identity repeats a module name");
                return false;
            }
        }
    }
    const JsonNode *header = obj_get(identity, "psp_header");
    if (header->type != JSON_NULL &&
        (!package_check_object(header, "title_input_identity.psp_header",
                               header_keys, header_keys, error, error_size) ||
         !package_sha256(obj_get(header, "sha256"), NULL) ||
         (obj_get(header, "magic")->type != JSON_NULL &&
          obj_get(header, "magic")->type != JSON_STRING))) {
        if (error && error_size && !error[0]) {
            snprintf(error, error_size, "title input identity PSP header record is invalid");
        }
        return false;
    }

    const JsonNode *source_media = obj_get(identity, "source_media");
    if (source_media->type != JSON_NULL) {
        if (!package_check_object(source_media, "title_input_identity.source_media",
                                  source_media_keys, source_media_keys,
                                  error, error_size)) return false;
        if (strcmp(executable_name, "EBOOT.BIN") != 0 &&
            strcmp(executable_name, "BOOT.BIN") != 0) {
            snprintf(error, error_size,
                     "title input identity source executable name is unsupported");
            return false;
        }
        const JsonNode *source_executable = obj_get(source_media, "executable");
        const char *source_executable_path = NULL;
        const char *source_executable_hash = NULL;
        char expected_executable_path[96];
        int expected_path_length = snprintf(expected_executable_path,
                                            sizeof(expected_executable_path),
                                            "PSP_GAME/SYSDIR/%s", executable_name);
        if (!package_check_object(source_executable,
                                  "title_input_identity.source_media.executable",
                                  source_executable_keys, source_executable_keys,
                                  error, error_size) ||
            !package_string(obj_get(source_executable, "path"),
                            &source_executable_path) ||
            !package_source_iso_path_valid(source_executable_path) ||
            expected_path_length <= 0 ||
            (size_t)expected_path_length >= sizeof(expected_executable_path) ||
            nk_ascii_casecmp(source_executable_path, expected_executable_path) != 0 ||
            !package_sha256(obj_get(source_executable, "sha256"),
                            &source_executable_hash)) {
            if (error && error_size && !error[0]) {
                snprintf(error, error_size,
                         "title input identity source executable record is invalid");
            }
            return false;
        }
        (void)source_executable_hash;

        const JsonNode *source_modules = obj_get(source_media, "modules");
        if (!source_modules || source_modules->type != JSON_ARRAY) {
            snprintf(error, error_size,
                     "title input identity source modules must be an array");
            return false;
        }
        for (size_t i = 0; i < source_modules->u.arr.count; i++) {
            const JsonNode *source_module = source_modules->u.arr.items[i];
            const char *source_name = NULL;
            const char *source_path = NULL;
            if (!package_check_object(source_module,
                                      "title_input_identity.source_media.modules[]",
                                      source_module_keys, source_module_keys,
                                      error, error_size) ||
                !package_string(obj_get(source_module, "name"), &source_name) ||
                !package_string(obj_get(source_module, "path"), &source_path) ||
                !package_source_iso_path_valid(source_path) ||
                !package_sha256(obj_get(source_module, "sha256"), NULL)) {
                if (error && error_size && !error[0]) {
                    snprintf(error, error_size,
                             "title input identity source module record is invalid");
                }
                return false;
            }
            bool matched = false;
            for (size_t j = 0; j < modules->u.arr.count; j++) {
                const char *module_name = NULL;
                if (package_string(obj_get(modules->u.arr.items[j], "name"),
                                   &module_name) &&
                    strcmp(source_name, module_name) == 0) {
                    matched = true;
                    break;
                }
            }
            if (!matched) {
                snprintf(error, error_size,
                         "title input identity source module has no matching input");
                return false;
            }
            for (size_t j = 0; j < i; j++) {
                const char *prior_name = NULL;
                if (package_string(obj_get(source_modules->u.arr.items[j], "name"),
                                   &prior_name) &&
                    strcmp(source_name, prior_name) == 0) {
                    snprintf(error, error_size,
                             "title input identity repeats a source module name");
                    return false;
                }
            }
        }
    }
    return true;
}

/* The image still holds the executable and modules the title input identity records, by
   content: every member is hashed in full for NK_SOURCE_MEDIA_FULL; a display check may take
   a digest from the memo (nk_title_manifest.h). */
static bool package_validate_live_source_media(const char *source_iso_path,
                                               const JsonNode *identity,
                                               NkSourceMediaCheck use,
                                               char *error,
                                               size_t error_size) {
    if (!source_iso_path || !*source_iso_path) return true;
    const JsonNode *source_media = obj_get(identity, "source_media");
    if (!source_media || source_media->type != JSON_OBJECT) {
        snprintf(error, error_size,
                 "Source media identity is unqualified; rebuild the package from the current inputs.");
        return false;
    }
    NkIsoReader *reader = nk_iso_reader_open(source_iso_path);
    if (!reader) {
        snprintf(error, error_size,
                 "Source media could not be verified; reconnect or relocate the selected disc image.");
        return false;
    }

    MediaCheck check;
    media_check_begin(&check, source_iso_path, use);
    bool matches = true;
    const JsonNode *source_executable = obj_get(source_media, "executable");
    const char *executable_path = NULL;
    const char *executable_hash = NULL;
    char live_hash[65] = "";
    if (!package_string(obj_get(source_executable, "path"), &executable_path) ||
        !package_sha256(obj_get(source_executable, "sha256"), &executable_hash) ||
        !media_check_member(&check, reader, executable_path, NK_MEDIA_MAX_MEMBER_BYTES, true,
                            live_hash)) {
        snprintf(error, error_size,
                 "Source executable revision could not be verified from the disc image.");
        matches = false;
    } else if (strcmp(live_hash, executable_hash) != 0) {
        snprintf(error, error_size,
                 "Source executable revision changed; rebuild the package from the current inputs.");
        matches = false;
    }

    const JsonNode *source_modules = obj_get(source_media, "modules");
    for (size_t i = 0; matches && source_modules &&
         source_modules->type == JSON_ARRAY && i < source_modules->u.arr.count; i++) {
        const JsonNode *source_module = source_modules->u.arr.items[i];
        const char *module_path = NULL;
        const char *module_hash = NULL;
        if (!package_string(obj_get(source_module, "path"), &module_path) ||
            !package_source_iso_path_valid(module_path) ||
            !package_sha256(obj_get(source_module, "sha256"), &module_hash) ||
            !media_check_member(&check, reader, module_path, NK_MEDIA_MAX_MEMBER_BYTES, true,
                                live_hash)) {
            snprintf(error, error_size,
                     "Source module revision could not be verified from the disc image.");
            matches = false;
        } else if (strcmp(live_hash, module_hash) != 0) {
            snprintf(error, error_size,
                     "Source module revision changed; rebuild the package from the current inputs.");
            matches = false;
        }
    }
    nk_iso_reader_close(reader);
    media_check_end(&check);
    return matches;
}

bool nk_title_manifest_check_source_media(const char *iso_path, const char *identity_json,
                                          size_t identity_length, NkSourceMediaCheck check,
                                          char *error, size_t error_size) {
    char parse_error[320] = "";
    if (error && error_size) error[0] = '\0';
    if (!iso_path || !*iso_path || !identity_json) {
        if (error && error_size) snprintf(error, error_size, "Source media check: no image or record.");
        return false;
    }
    JsonNode *identity = json_parse(identity_json, identity_length, parse_error,
                                    sizeof(parse_error));
    if (!identity || identity->type != JSON_OBJECT) {
        if (error && error_size) {
            snprintf(error, error_size, "Source media check: the record is not a JSON object.");
        }
        if (identity) json_free(identity);
        return false;
    }
    char local[512];
    bool ok = package_validate_live_source_media(iso_path, identity, check,
                                                 error && error_size ? error : local,
                                                 error && error_size ? error_size : sizeof(local));
    json_free(identity);
    return ok;
}

static const char *package_title_identity_change(const JsonNode *previous,
                                                const JsonNode *current,
                                                char *change,
                                                size_t change_size) {
    if (!json_nodes_equal(obj_get(previous, "manifest"), obj_get(current, "manifest"))) {
        return "manifest/profile changed";
    }
    const JsonNode *old_disc = obj_get(previous, "disc");
    const JsonNode *new_disc = obj_get(current, "disc");
    if (!json_nodes_equal(obj_get(old_disc, "id"), obj_get(new_disc, "id"))) {
        return "DISC_ID changed";
    }
    if (!json_nodes_equal(obj_get(old_disc, "region"), obj_get(new_disc, "region"))) {
        return "region changed";
    }
    const JsonNode *old_sfo = obj_get(previous, "param_sfo");
    const JsonNode *new_sfo = obj_get(current, "param_sfo");
    if (!json_nodes_equal(obj_get(old_disc, "disc_version"),
                          obj_get(new_disc, "disc_version")) ||
        !json_nodes_equal(obj_get(old_sfo, "DISC_VERSION"),
                          obj_get(new_sfo, "DISC_VERSION")) ||
        !json_nodes_equal(obj_get(old_sfo, "APP_VER"), obj_get(new_sfo, "APP_VER"))) {
        return "SFO revision changed";
    }
    if (!json_nodes_equal(old_sfo, new_sfo)) return "PARAM.SFO facts changed";
    const JsonNode *old_exe = obj_get(previous, "main_executable");
    const JsonNode *new_exe = obj_get(current, "main_executable");
    if (!json_nodes_equal(obj_get(old_exe, "sha256"), obj_get(new_exe, "sha256")) ||
        !json_nodes_equal(obj_get(old_exe, "name"), obj_get(new_exe, "name"))) {
        return "main executable changed";
    }
    const JsonNode *old_modules = obj_get(previous, "modules");
    const JsonNode *new_modules = obj_get(current, "modules");
    for (size_t i = 0; i < old_modules->u.arr.count; i++) {
        const JsonNode *old_module = old_modules->u.arr.items[i];
        const char *name = NULL;
        const char *old_hash = NULL;
        (void)package_string(obj_get(old_module, "name"), &name);
        (void)package_sha256(obj_get(old_module, "sha256"), &old_hash);
        bool found = false;
        for (size_t j = 0; j < new_modules->u.arr.count; j++) {
            const JsonNode *new_module = new_modules->u.arr.items[j];
            const char *new_name = NULL;
            const char *new_hash = NULL;
            if (package_string(obj_get(new_module, "name"), &new_name) &&
                strcmp(name, new_name) == 0 &&
                package_sha256(obj_get(new_module, "sha256"), &new_hash) &&
                strcmp(old_hash, new_hash) == 0) {
                found = true;
                break;
            }
        }
        if (!found) {
            if (change && change_size) snprintf(change, change_size, "module %s changed", name);
            return change && change_size ? change : "guest module changed";
        }
    }
    for (size_t i = 0; i < new_modules->u.arr.count; i++) {
        const JsonNode *new_module = new_modules->u.arr.items[i];
        const char *name = NULL;
        (void)package_string(obj_get(new_module, "name"), &name);
        bool found = false;
        for (size_t j = 0; j < old_modules->u.arr.count; j++) {
            const char *old_name = NULL;
            if (package_string(obj_get(old_modules->u.arr.items[j], "name"), &old_name) &&
                strcmp(name, old_name) == 0) {
                found = true;
                break;
            }
        }
        if (!found) {
            if (change && change_size) snprintf(change, change_size, "module %s changed", name);
            return change && change_size ? change : "guest module changed";
        }
    }
    if (!json_nodes_equal(obj_get(previous, "container"), obj_get(current, "container"))) {
        return "container metadata changed";
    }
    if (!json_nodes_equal(obj_get(previous, "psp_header"), obj_get(current, "psp_header"))) {
        return "PSP header changed";
    }
    return NULL;
}

static bool package_local_identity_file(const char *user_data_root,
                                       const char *disc_id,
                                       char out_path[NK_MAX_PATH * 2]) {
    char relative[NK_MAX_DISC_ID_LEN + 96];
    int written = snprintf(relative, sizeof(relative),
        "title-input-identities/%s/title-input-identity.json", disc_id);
    return written > 0 && (size_t)written < sizeof(relative) &&
           package_direct_file(user_data_root, relative, out_path,
                               NK_MAX_PATH * 2);
}

static bool package_validate_current_identity(
    const char *user_data_root,
    const char *disc_id,
    const char *title_id,
    const char *selected_executable,
    const char *current_disc_version,
    bool enhanced,
    const JsonNode *package_identity,
    char out_file_digest[65],
    char *error,
    size_t error_size
) {
    const JsonNode *package_disc = obj_get(package_identity, "disc");
    if (enhanced && current_disc_version && *current_disc_version &&
        nk_platform_host_kind() == NK_HOST_ANDROID &&
        !package_string(obj_get(package_disc, "disc_version"), NULL)) {
        snprintf(error, error_size, "The Ace build does not name its disc revision.");
        return false;
    }
    const JsonNode *package_disc_id = obj_get(package_disc, "id");
    if (package_disc_id->type == JSON_NULL) {
        out_file_digest[0] = '\0';
        return true;
    }
    const char *identity_disc_id = NULL;
    if (!package_string(package_disc_id, &identity_disc_id) ||
        strcmp(identity_disc_id, disc_id) != 0) {
        snprintf(error, error_size,
                 "Title input identity mismatch: DISC_ID changed; rebuild the package from the current inputs.");
        return false;
    }
    char identity_path[NK_MAX_PATH * 2];
    if (!package_local_identity_file(user_data_root, disc_id, identity_path)) {
        snprintf(error, error_size,
                 "Title input identity record is missing; rebuild the package from the current inputs.");
        return false;
    }
    if (!package_hash_file(identity_path, out_file_digest)) {
        snprintf(error, error_size,
                 "Title input identity record is unreadable; rebuild the package from the current inputs.");
        return false;
    }
    char *identity_text = NULL;
    size_t identity_length = 0;
    if (!package_read_json(identity_path, NK_MANIFEST_MAX_BYTES, NULL, &identity_text,
                           &identity_length, error, error_size)) {
        snprintf(error, error_size,
                 "Title input identity record is unreadable; rebuild the package from the current inputs.");
        return false;
    }
    JsonNode *current = json_parse(identity_text, identity_length, error, error_size);
    free(identity_text);
    if (!current || !package_validate_title_input_identity(current, error, error_size)) {
        if (current) json_free(current);
        snprintf(error, error_size,
                 "Title input identity record is invalid; rebuild the package from the current inputs.");
        return false;
    }
    const JsonNode *current_manifest = obj_get(current, "manifest");
    const JsonNode *current_disc = obj_get(current, "disc");
    const JsonNode *current_executable = obj_get(current, "main_executable");
    const char *current_title_id_value = NULL;
    const char *current_executable_name = NULL;
    const char *recorded_disc_version = NULL;
    if (!package_string(obj_get(current_manifest, "id"), &current_title_id_value) ||
        strcmp(current_title_id_value, title_id) != 0) {
        json_free(current);
        snprintf(error, error_size,
                 "Title input identity mismatch: manifest/profile changed; rebuild the package from the current inputs.");
        return false;
    }
    if (selected_executable && *selected_executable &&
        (!package_string(obj_get(current_executable, "name"),
                         &current_executable_name) ||
         strcmp(selected_executable, current_executable_name) != 0)) {
        json_free(current);
        snprintf(error, error_size,
                 "Title input identity mismatch: selected executable changed; rebuild the package from the current inputs.");
        return false;
    }
    if (current_disc_version && *current_disc_version &&
        package_string(obj_get(current_disc, "disc_version"), &recorded_disc_version) &&
        strcmp(current_disc_version, recorded_disc_version) != 0) {
        json_free(current);
        snprintf(error, error_size,
                 "Title input identity mismatch: SFO revision changed; rebuild the package from the current inputs.");
        return false;
    }
    const char *change = NULL;
    char module_change[192] = "";
    if (!json_nodes_equal(package_identity, current)) {
        change = package_title_identity_change(package_identity, current,
                                               module_change, sizeof(module_change));
        snprintf(error, error_size,
                 "Title input identity mismatch: %s; rebuild the package from the current inputs.",
                 change ? change : "identity record changed");
        json_free(current);
        return false;
    }
    json_free(current);
    return true;
}

static bool package_cache_text(const JsonNode *node) {
    return node && node->type == JSON_STRING;
}

/* An Android target triple, as the NDK Clang reports it (-dumpmachine:
 * "aarch64-unknown-linux-android29"): its last field is "android" and an optional API
 * level. "<CC>:unavailable", the key's name for a compiler that was not found, is not. */
static bool package_target_is_android(const char *target) {
    const char *field = strrchr(target, '-');
    field = field ? field + 1 : target;
    if (strncmp(field, "android", 7) != 0) return false;
    for (field += 7; *field; field++) {
        if (*field < '0' || *field > '9') return false;
    }
    return true;
}

static bool package_validate_cache(const JsonNode *package,
                                   const char *input_executable_hash,
                                   char *error, size_t error_size) {
    static const char * const cache_keys[] = {
        "format", "schema_version", "key", "codegen_options",
        "runtime_abi_compatibility", NULL
    };
    static const char * const key_keys[] = {"schema_version", "aot", "native", NULL};
    static const char * const aot_keys[] = {"digest", "components", NULL};
    static const char * const aot_component_keys[] = {
        "executable_sha256", "manifest_sha256", "modules_sha256",
        "title_input_identity_sha256", "psp_header_sha256",
        "analyzer_codegen_epoch", "analyzer_sha256", "codegen_sha256",
        "codegen_options_sha256", "generated_code_abi_epoch", "runtime_abi_epoch", NULL
    };
    static const char * const native_keys[] = {"digest", "components", NULL};
    static const char * const native_component_keys[] = {
        "generated_code_digest", "compiler_identity", "compiler_target",
        "runtime_source_digest", "compile_flags", "link_flags", "runtime_abi_epoch", NULL
    };
    /* sdl3_library_sha256, the libSDL3.so an Android package links (#3967), is checked
       against the target below. */
    static const char * const native_component_allowed[] = {
        "generated_code_digest", "compiler_identity", "compiler_target",
        "runtime_source_digest", "compile_flags", "link_flags", "runtime_abi_epoch",
        "sdl3_library_sha256", NULL
    };
    static const char * const compatibility_keys[] = {
        "current_epoch", "generated_code_reusable", NULL
    };
    const JsonNode *cache = obj_get(package, "cache");
    const JsonNode *key = obj_get(cache, "key");
    const JsonNode *aot = obj_get(key, "aot");
    const JsonNode *native = obj_get(key, "native");
    const JsonNode *components = obj_get(aot, "components");
    const JsonNode *native_components = obj_get(native, "components");
    const JsonNode *inputs = obj_get(package, "inputs");
    const char *value = NULL;
    const char *aot_digest = NULL;
    const char *native_digest = NULL;
    const char *manifest_digest = NULL;
    const char *codegen_options_digest = NULL;
    const char *modules_digest = NULL;
    const char *identity_digest = NULL;
    char computed_digest[65];
    if (!package_check_object(cache, "$.cache", cache_keys, cache_keys, error, error_size) ||
        !package_check_object(key, "$.cache.key", key_keys, key_keys, error, error_size) ||
        !package_check_object(aot, "$.cache.key.aot", aot_keys, aot_keys, error, error_size) ||
        !package_check_object(native, "$.cache.key.native", native_keys, native_keys, error, error_size) ||
        !package_check_object(components, "$.cache.key.aot.components", aot_component_keys,
                              aot_component_keys, error, error_size) ||
        !package_check_object(native_components, "$.cache.key.native.components",
                              native_component_allowed, native_component_keys, error,
                              error_size)) return false;
    if (!package_string(obj_get(cache, "format"), &value) ||
        strcmp(value, "nakagawa-aot-cache") != 0 ||
        !package_number(obj_get(cache, "schema_version"), NK_AOT_CACHE_SCHEMA_VERSION) ||
        !package_number(obj_get(key, "schema_version"), NK_AOT_CACHE_SCHEMA_VERSION) ||

        obj_get(cache, "codegen_options")->type != JSON_OBJECT ||
        !package_check_object(obj_get(cache, "runtime_abi_compatibility"),
                              "$.cache.runtime_abi_compatibility", compatibility_keys,
                              compatibility_keys, error, error_size) ||
        !package_number(obj_get(obj_get(cache, "runtime_abi_compatibility"), "current_epoch"),
                        NK_AOT_RUNTIME_ABI_EPOCH) ||
        obj_get(obj_get(cache, "runtime_abi_compatibility"), "generated_code_reusable")->type != JSON_BOOL) {
        snprintf(error, error_size, "package cache metadata does not match the v2 cache contract");
        return false;
    }
    if (!inputs || inputs->type != JSON_OBJECT ||
        !package_sha256(obj_get(aot, "digest"), &aot_digest) ||
        !package_sha256(obj_get(native, "digest"), &native_digest) ||
        !package_hash_json_node(components, computed_digest) ||
        strcmp(computed_digest, aot_digest) != 0 ||
        !package_hash_json_node(native_components, computed_digest) ||
        strcmp(computed_digest, native_digest) != 0 ||
        !package_sha256(obj_get(components, "executable_sha256"), &value) ||
        strcmp(value, input_executable_hash) != 0 ||
        !package_sha256(obj_get(components, "manifest_sha256"), &manifest_digest) ||
        !package_sha256(obj_get(obj_get(inputs, "manifest"), "sha256"), NULL) ||
        strcmp(manifest_digest, obj_get(obj_get(inputs, "manifest"), "sha256")->u.str_val) != 0 ||
        !package_sha256(obj_get(components, "modules_sha256"), &modules_digest) ||
        !package_hash_json_node(obj_get(inputs, "modules"), computed_digest) ||
        strcmp(computed_digest, modules_digest) != 0 ||
        !package_sha256(obj_get(components, "title_input_identity_sha256"), &identity_digest) ||
        !package_hash_json_node(obj_get(package, "title_input_identity"), computed_digest) ||
        strcmp(computed_digest, identity_digest) != 0 ||
        !package_string(obj_get(components, "analyzer_codegen_epoch"), NULL) ||
        !package_sha256(obj_get(components, "analyzer_sha256"), NULL) ||
        !package_sha256(obj_get(components, "codegen_sha256"), NULL) ||
        !package_sha256(obj_get(components, "codegen_options_sha256"), &codegen_options_digest) ||
        !package_hash_json_node(obj_get(cache, "codegen_options"), computed_digest) ||
        strcmp(computed_digest, codegen_options_digest) != 0 ||
        !package_number(obj_get(components, "generated_code_abi_epoch"),
                        NK_AOT_GENERATED_CODE_ABI_EPOCH) ||
        !package_number(obj_get(components, "runtime_abi_epoch"), NK_AOT_RUNTIME_ABI_EPOCH)) {
        snprintf(error, error_size, "package cache AOT key is invalid or incompatible");
        return false;
    }
    const JsonNode *input_psp_header = obj_get(inputs, "psp_header");
    const JsonNode *key_psp_header = obj_get(components, "psp_header_sha256");
    if ((!input_psp_header || input_psp_header->type != JSON_NULL) &&
        (!key_psp_header || key_psp_header->type != JSON_STRING ||
         !package_sha256(key_psp_header, NULL) ||
         !input_psp_header || input_psp_header->type != JSON_OBJECT ||
         !package_sha256(obj_get(input_psp_header, "sha256"), NULL) ||
         strcmp(key_psp_header->u.str_val, obj_get(input_psp_header, "sha256")->u.str_val) != 0)) {
        snprintf(error, error_size, "package PSP header digest disagrees with cache key");
        return false;
    }
    if ((input_psp_header && input_psp_header->type == JSON_NULL) &&
        (!key_psp_header || key_psp_header->type != JSON_NULL)) {
        snprintf(error, error_size, "package PSP header digest disagrees with cache key");
        return false;
    }
    if (!package_sha256(obj_get(native_components, "generated_code_digest"), NULL) ||
        !package_cache_text(obj_get(native_components, "compiler_identity")) ||
        !package_cache_text(obj_get(native_components, "compiler_target")) ||
        !package_sha256(obj_get(native_components, "runtime_source_digest"), NULL) ||
        !package_cache_text(obj_get(native_components, "compile_flags")) ||
        !package_cache_text(obj_get(native_components, "link_flags")) ||
        !package_number(obj_get(native_components, "runtime_abi_epoch"), NK_AOT_RUNTIME_ABI_EPOCH)) {
        snprintf(error, error_size, "package cache native key is invalid or incompatible");
        return false;
    }
    /* An Android package links the libSDL3.so of the APK it was built for, and its key names
       that library. One without it predates the component and may link another SDL3. */
    const JsonNode *sdl3_library = obj_get(native_components, "sdl3_library_sha256");
    const char *compiler_target = obj_get(native_components, "compiler_target")->u.str_val;
    const bool android = compiler_target && package_target_is_android(compiler_target);
    if (sdl3_library && !package_sha256(sdl3_library, NULL)) {
        snprintf(error, error_size,
                 "package cache native key sdl3_library_sha256 is not a SHA-256; rebuild the package from the current inputs.");
        return false;
    }
    if (android && !sdl3_library) {
        snprintf(error, error_size,
                 "package cache native key for an Android target names no sdl3_library_sha256 (the libSDL3.so it links); rebuild the package from the current inputs.");
        return false;
    }
    /* NakagawaHost names the APK's extracted libraries. A different SDL can break the link. */
    const char *native_dir = getenv("NK_ANDROID_NATIVE_LIB_DIR");
    if (nk_platform_host_kind() == NK_HOST_ANDROID && (!android || !native_dir || !*native_dir)) {
        snprintf(error, error_size, "This build cannot be checked against this Android app.");
        return false;
    }
    if (android && native_dir && *native_dir) {
        char path[NK_MAX_PATH], actual[65];
        if (!package_join_path(path, sizeof(path), native_dir, "libSDL3.so") ||
            !package_hash_file(path, actual) || strcmp(actual, sdl3_library->u.str_val) != 0) {
            snprintf(error, error_size, "The build does not match this app's libSDL3.so.");
            return false;
        }
    }
    if (!android && sdl3_library) {
        snprintf(error, error_size,
                 "package cache native key names sdl3_library_sha256 for a target that is not Android; rebuild the package from the current inputs.");
        return false;
    }
    return true;
}

/* Same forms as make_app_icon.read_version: X.Y.Z, -dev or -rc.N. */
static bool package_build_version(const char *s) {
    for (int part = 0; part < 3; ++part) {
        size_t digits = strspn(s, "0123456789");
        if (!digits || (digits > 1 && *s == '0')) return false;
        s += digits;
        if (part < 2 && *s++ != '.') return false;
    }
    if (!*s || !strcmp(s, "-dev")) return true;
    return !strncmp(s, "-rc.", 4) && s[4] >= '1' && s[4] <= '9' &&
           !s[4 + strspn(s + 4, "0123456789")];
}

static bool package_validate_contract(const JsonNode *package,
                                      const char *expected_title_id,
                                      uint32_t player_abi_version,
                                      const char **exe_relative,
                                      const char **exe_hash,
                                      const char **input_exe_hash,
                                      char *error, size_t error_size) {
    static const char * const root_keys[] = {
        "format", "schema_version", "title", "inputs", "title_input_identity",
        "runtime", "executable", "cache", "generated_objects",
        "required_local_assets", "build_report", NULL
    };
    static const char * const title_keys[] = {
        "id", "display_name", "kind", "manifest_sha256", "protected_digest", NULL
    };
    static const char * const title_required[] = {
        "id", "display_name", "kind", "manifest_sha256", "protected_digest", NULL
    };
    static const char * const inputs_keys[] = {"manifest", "executable", "modules", "psp_header", NULL};
    static const char * const inputs_required[] = {"manifest", "executable", "modules", "psp_header", NULL};
    static const char * const runtime_keys[] = {
        "abi", "abi_version", "abi_header_sha256", "run_entry", "runtime_contract",
        "runtime_bindings", "required_runtime_bindings", "source_commit", "version", "build_date", NULL
    };
    static const char * const runtime_required[] = {
        "abi", "abi_version", "abi_header_sha256", "run_entry", "runtime_contract",
        "runtime_bindings", "required_runtime_bindings", NULL
    };
    static const char * const executable_keys[] = {"path", "sha256", "guest_entry", NULL};
    static const char * const executable_required[] = {"path", "sha256", "guest_entry", NULL};
    static const char * const object_keys[] = {"path", "sha256", NULL};
    static const char * const object_required[] = {"path", "sha256", NULL};
    const char *value = NULL;
    if (package_newer_format(obj_get(package, "schema_version"), NK_AOT_PACKAGE_SCHEMA_VERSION,
                             "package", error, error_size) ||
        package_newer_format(obj_get(obj_get(package, "cache"), "schema_version"),
                             NK_AOT_CACHE_SCHEMA_VERSION, "package cache", error,
                             error_size)) {
        return false;
    }
    if (!package_check_object(package, "$", root_keys, root_keys, error, error_size)) return false;
    const JsonNode *package_schema = obj_get(package, "schema_version");
    bool package_v2 = package_number(package_schema, 2);
    bool package_v3 = package_number(package_schema, 3);
    if (!package_string(obj_get(package, "format"), &value) || strcmp(value, "nakagawa-aot-package") != 0 ||
        (!package_v2 && !package_v3)) {
        snprintf(error, error_size, "package format or schema_version is not v2 or v3");
        return false;
    }

    const JsonNode *title = obj_get(package, "title");
    if (!package_check_object(title, "$.title", title_keys, title_required, error, error_size)) return false;
    if (!package_string(obj_get(title, "id"), &value)) {
        snprintf(error, error_size, "$.title.id must be a string");
        return false;
    }
    if (strcmp(value, expected_title_id) != 0) {
        snprintf(error, error_size, "package title identity does not match this disc");
        return false;
    }
    if (!package_string(obj_get(title, "display_name"), NULL) ||
        !package_string(obj_get(title, "kind"), NULL) ||
        !package_sha256(obj_get(title, "manifest_sha256"), NULL) ||
        !package_sha256(obj_get(title, "protected_digest"), NULL)) {
        snprintf(error, error_size, "$.title does not match the v1 package schema");
        return false;
    }

    const JsonNode *inputs = obj_get(package, "inputs");
    if (!package_check_object(inputs, "$.inputs", inputs_keys, inputs_required, error, error_size)) return false;
    const JsonNode *title_input_identity = obj_get(package, "title_input_identity");
    if (!package_validate_title_input_identity(title_input_identity, error, error_size)) return false;
    const JsonNode *manifest_input = obj_get(inputs, "manifest");
    const JsonNode *executable_input = obj_get(inputs, "executable");
    const char *manifest_hash = NULL;
    if (!package_check_sha_object(manifest_input, "$.inputs.manifest", &manifest_hash, error, error_size) ||
        !package_check_sha_object(executable_input, "$.inputs.executable", input_exe_hash, error, error_size)) return false;
    if (strcmp(manifest_hash, obj_get(title, "manifest_sha256")->u.str_val) != 0) {
        snprintf(error, error_size, "package manifest hash disagrees with its title record");
        return false;
    }
    const JsonNode *identity_manifest = obj_get(title_input_identity, "manifest");
    const JsonNode *identity_executable = obj_get(title_input_identity, "main_executable");
    if (!package_string(obj_get(identity_manifest, "id"), &value) ||
        strcmp(value, obj_get(title, "id")->u.str_val) != 0 ||
        !package_sha256(obj_get(identity_executable, "sha256"), &value) ||
        strcmp(value, *input_exe_hash) != 0) {
        snprintf(error, error_size, "title input identity does not match the manifest/profile");
        return false;
    }
    const JsonNode *modules = obj_get(inputs, "modules");
    if (!modules || modules->type != JSON_ARRAY) {
        snprintf(error, error_size, "$.inputs.modules must be an array");
        return false;
    }
    for (size_t i = 0; i < modules->u.arr.count; i++) {
        const JsonNode *module = modules->u.arr.items[i];
        static const char * const module_keys[] = {"name", "load_address", "sha256", NULL};
        static const char * const module_required[] = {"name", "load_address", "sha256", NULL};
        if (!package_check_object(module, "$.inputs.modules[]", module_keys, module_required, error, error_size) ||
            !package_string(obj_get(module, "name"), NULL) ||
            !package_string(obj_get(module, "load_address"), NULL) ||
            !package_sha256(obj_get(module, "sha256"), NULL)) {
            if (error && error_size && !error[0]) snprintf(error, error_size, "$.inputs.modules contains an invalid record");
            return false;
        }
    }
    const JsonNode *identity_modules = obj_get(title_input_identity, "modules");
    if (identity_modules->u.arr.count != modules->u.arr.count) {
        snprintf(error, error_size, "title input identity does not match its module inputs");
        return false;
    }
    for (size_t i = 0; i < identity_modules->u.arr.count; i++) {
        const JsonNode *identity_module = identity_modules->u.arr.items[i];
        const char *identity_name = NULL;
        const char *identity_sha = NULL;
        bool matched = false;
        (void)package_string(obj_get(identity_module, "name"), &identity_name);
        (void)package_sha256(obj_get(identity_module, "sha256"), &identity_sha);
        for (size_t j = 0; j < modules->u.arr.count; j++) {
            const JsonNode *input_module = modules->u.arr.items[j];
            const char *input_name = NULL;
            const char *input_sha = NULL;
            if (package_string(obj_get(input_module, "name"), &input_name) &&
                package_sha256(obj_get(input_module, "sha256"), &input_sha) &&
                strcmp(identity_name, input_name) == 0 &&
                strcmp(identity_sha, input_sha) == 0) {
                matched = true;
                break;
            }
        }
        if (!matched) {
            snprintf(error, error_size, "title input identity does not match its module inputs");
            return false;
        }
    }
    const JsonNode *psp_header = obj_get(inputs, "psp_header");
    if (psp_header->type != JSON_NULL &&
        !package_check_sha_object(psp_header, "$.inputs.psp_header", NULL, error, error_size)) return false;
    const JsonNode *identity_header = obj_get(title_input_identity, "psp_header");
    if ((psp_header->type == JSON_NULL && identity_header->type != JSON_NULL) ||
        (psp_header->type != JSON_NULL &&
         (identity_header->type != JSON_OBJECT ||
          !json_nodes_equal(obj_get(psp_header, "sha256"),
                            obj_get(identity_header, "sha256"))))) {
        snprintf(error, error_size, "title input identity does not match the PSP header input");
        return false;
    }
    if (!package_validate_cache(package, *input_exe_hash, error, error_size)) return false;

    const JsonNode *runtime = obj_get(package, "runtime");
    if (!package_check_object(runtime, "$.runtime", runtime_keys, runtime_required, error, error_size)) return false;
    if (!package_string(obj_get(runtime, "abi"), &value) || strcmp(value, "CpuState") != 0 ||
        !package_number(obj_get(runtime, "abi_version"), player_abi_version)) {
        snprintf(error, error_size, "runtime ABI is incompatible with this player build");
        return false;
    }
    if (!package_sha256(obj_get(runtime, "abi_header_sha256"), NULL) ||
        !package_string(obj_get(runtime, "run_entry"), NULL) ||
        (obj_get(runtime, "runtime_contract")->type != JSON_NULL &&
         obj_get(runtime, "runtime_contract")->type != JSON_OBJECT) ||
        obj_get(runtime, "runtime_bindings")->type != JSON_OBJECT ||
        obj_get(runtime, "required_runtime_bindings")->type != JSON_ARRAY) {
        snprintf(error, error_size, "$.runtime does not match the v1 package schema");
        return false;
    }
    if (obj_get(runtime, "version") || obj_get(runtime, "build_date")) {
        const char *version, *date;
        if (!package_string(obj_get(runtime, "version"), &version) ||
            strlen(version) >= sizeof(((NkRuntimePackageInfo *)0)->runtime_version) ||
            !package_build_version(version) ||
            !package_string(obj_get(runtime, "build_date"), &date) ||
            strlen(date) != 8 || strspn(date, "0123456789") != 8) {
            snprintf(error, error_size, "$.runtime has an invalid build version or date");
            return false;
        }
    }
    /* Optional: packages built before #2875 do not record it. */
    if (obj_get(runtime, "source_commit") &&
        !package_source_commit_record(obj_get(runtime, "source_commit"),
                                      "$.runtime.source_commit", error, error_size)) {
        return false;
    }

    const JsonNode *executable = obj_get(package, "executable");
    if (!package_check_object(executable, "$.executable", executable_keys, executable_required, error, error_size)) return false;
    if (!package_string(obj_get(executable, "path"), exe_relative) ||
        !is_valid_artifact_path(*exe_relative) ||
        !package_sha256(obj_get(executable, "sha256"), exe_hash) ||
        !package_string(obj_get(executable, "guest_entry"), NULL)) {
        snprintf(error, error_size, "package executable path/hash is invalid or escapes its package");
        return false;
    }

    const JsonNode *objects = obj_get(package, "generated_objects");
    if (!objects || objects->type != JSON_ARRAY) {
        snprintf(error, error_size, "$.generated_objects must be an array");
        return false;
    }
    if (package_v3 && objects->u.arr.count != 0) {
        snprintf(error, error_size, "v3 runtime packages must not declare generated objects");
        return false;
    }
    for (size_t i = 0; i < objects->u.arr.count; i++) {
        const JsonNode *object = objects->u.arr.items[i];
        if (!package_check_object(object, "$.generated_objects[]", object_keys, object_required, error, error_size) ||
            !package_string(obj_get(object, "path"), &value) || !is_valid_artifact_path(value) ||
            !package_sha256(obj_get(object, "sha256"), NULL)) {
            if (error && error_size && !error[0]) snprintf(error, error_size, "$.generated_objects contains an invalid record");
            return false;
        }
    }

    const JsonNode *assets = obj_get(package, "required_local_assets");
    if (!assets || assets->type != JSON_ARRAY) {
        snprintf(error, error_size, "$.required_local_assets must be an array");
        return false;
    }
    for (size_t i = 0; i < assets->u.arr.count; i++) {
        const JsonNode *asset = assets->u.arr.items[i];
        static const char * const asset_keys[] = {
            "kind", "path", "name", "required", "provisioning", "load_address",
            "included_in_aot", "sha256", "bundled", "resolution", NULL
        };
        static const char * const asset_required[] = {"kind", "required", NULL};
        const char *kind = NULL;
        const JsonNode *required = NULL;
        if (!package_check_object(asset, "$.required_local_assets[]", asset_keys, asset_required, error, error_size) ||
            !package_string(obj_get(asset, "kind"), &kind)) return false;
        required = obj_get(asset, "required");
        if (!required || required->type != JSON_BOOL) {
            snprintf(error, error_size, "required local asset flag must be boolean");
            return false;
        }
        if ((strcmp(kind, "title-data-root") == 0 || strcmp(kind, "runtime-resource-locator") == 0) &&
            (!package_string(obj_get(asset, "path"), &value) || !is_valid_artifact_path(value) ||
             !package_string(obj_get(asset, "provisioning"), NULL))) {
            snprintf(error, error_size, "local data asset record is invalid");
            return false;
        }
        if (strcmp(kind, "guest-prx") == 0 &&
            (!package_string(obj_get(asset, "name"), NULL) ||
             !package_string(obj_get(asset, "load_address"), NULL) ||
             !package_string(obj_get(asset, "provisioning"), NULL) ||
             !obj_get(asset, "included_in_aot") || obj_get(asset, "included_in_aot")->type != JSON_BOOL ||
             (obj_get(asset, "sha256") && !package_sha256(obj_get(asset, "sha256"), NULL)))) {
            snprintf(error, error_size, "guest PRX asset record is invalid");
            return false;
        }
        if (strcmp(kind, "host-runtime-library") == 0 &&
            (!package_string(obj_get(asset, "name"), NULL) ||
             !package_string(obj_get(asset, "resolution"), NULL) ||
             (obj_get(asset, "bundled") && obj_get(asset, "bundled")->type != JSON_BOOL))) {
            snprintf(error, error_size, "host runtime library record is invalid");
            return false;
        }
        if (strcmp(kind, "title-data-root") != 0 &&
            strcmp(kind, "runtime-resource-locator") != 0 &&
            strcmp(kind, "guest-prx") != 0 &&
            strcmp(kind, "host-runtime-library") != 0) {
            snprintf(error, error_size, "unknown required_local_assets kind '%s'", kind);
            return false;
        }
    }

    if (!package_string(obj_get(package, "build_report"), &value) ||
        strcmp(value, "build-report.json") != 0) {
        snprintf(error, error_size, "$.build_report must be build-report.json");
        return false;
    }
    return true;
}

static bool package_validate_build_report(const JsonNode *report,
                                          const char *title_id,
                                          const JsonNode *package_inputs,
                                          const JsonNode *package_cache,
                                          uint32_t player_abi_version,
                                          char *error, size_t error_size) {
    static const char * const allowed_root_keys[] = {
        "format", "schema_version", "title_id", "runtime_abi", "cache", "input_hashes",
        "tools", "coverage", "unsupported", "analysis_diagnostics", "artifacts",
        "backends", "limits", "optimization", "runtime_source", NULL
    };
    static const char * const required_root_keys[] = {
        "format", "schema_version", "title_id", "runtime_abi", "cache", "input_hashes",
        "tools", "coverage", "unsupported", "analysis_diagnostics", "artifacts", NULL
    };
    static const char * const runtime_keys[] = {"name", "version", NULL};
    static const char * const runtime_required[] = {"name", "version", NULL};
    static const char * const optimization_keys[] = {"recomp_opt", "fallback_units", NULL};
    static const char * const fallback_unit_keys[] = {"unit", "body", "bytes", "level", NULL};
    const char *value = NULL;
    if (!package_check_object(report, "build-report", allowed_root_keys, required_root_keys, error, error_size) ||
        !package_string(obj_get(report, "format"), &value) || strcmp(value, "nakagawa-build-report") != 0 ||
        !package_number(obj_get(report, "schema_version"), 1) ||
        !package_string(obj_get(report, "title_id"), &value) || strcmp(value, title_id) != 0) {
        if (error && error_size && !error[0]) snprintf(error, error_size, "build report identity/schema does not match package");
        return false;
    }
    if (obj_get(report, "runtime_source") &&
        !package_source_commit_record(obj_get(report, "runtime_source"),
                                      "build-report.runtime_source", error, error_size)) {
        return false;
    }
    const JsonNode *backends = obj_get(report, "backends");
    if (backends) {
        const char *backend_mode = NULL;
        if (!package_string(backends, &backend_mode) ||
            (strcmp(backend_mode, "public") != 0 && strcmp(backend_mode, "private") != 0)) {
            if (error && error_size) snprintf(error, error_size, "build report backends mode must be 'public' or 'private'");
            return false;
        }
    }
    const JsonNode *limits = obj_get(report, "limits");
    if (limits && limits->type != JSON_ARRAY) {
        if (error && error_size) snprintf(error, error_size, "build report limits must be an array");
        return false;
    }
    const JsonNode *runtime = obj_get(report, "runtime_abi");
    if (!package_check_object(runtime, "build-report.runtime_abi", runtime_keys, runtime_required, error, error_size) ||
        !package_string(obj_get(runtime, "name"), &value) || strcmp(value, "CpuState") != 0 ||
        !package_number(obj_get(runtime, "version"), player_abi_version)) {
        if (error && error_size && !error[0]) snprintf(error, error_size, "build report ABI does not match this player");
        return false;
    }
    if (!json_nodes_equal(obj_get(report, "cache"), package_cache) ||
        !json_nodes_equal(obj_get(report, "input_hashes"), package_inputs) ||
        obj_get(report, "tools")->type != JSON_OBJECT ||
        obj_get(report, "coverage")->type != JSON_OBJECT ||
        obj_get(report, "unsupported")->type != JSON_OBJECT ||
        obj_get(report, "analysis_diagnostics")->type != JSON_ARRAY ||
        obj_get(report, "artifacts")->type != JSON_OBJECT) {
        if (error && error_size) snprintf(error, error_size, "build report inputs or v1 fields do not match package");
        return false;
    }
    const JsonNode *unsupported = obj_get(report, "unsupported");
    if (obj_get(unsupported, "imports") == NULL || obj_get(unsupported, "imports")->type != JSON_ARRAY ||
        obj_get(unsupported, "instructions") == NULL || obj_get(unsupported, "instructions")->type != JSON_ARRAY ||
        obj_get(unsupported, "regions") == NULL || obj_get(unsupported, "regions")->type != JSON_ARRAY) {
        if (error && error_size) snprintf(error, error_size, "build report unsupported boundaries must be arrays");
        return false;
    }
    /* #1730: the level the generated code compiled at, and each unit codegen compiled lower
       because it holds one body over its unit budget. Reports written before it have none. */
    const JsonNode *optimization = obj_get(report, "optimization");
    if (optimization) {
        const JsonNode *units = obj_get(optimization, "fallback_units");
        bool shape = package_check_object(optimization, "build-report.optimization",
                                          optimization_keys, optimization_keys, error, error_size) &&
                     package_string(obj_get(optimization, "recomp_opt"), &value) &&
                     units->type == JSON_ARRAY;
        for (size_t i = 0; shape && i < units->u.arr.count; i++) {
            const JsonNode *unit = units->u.arr.items[i];
            const JsonNode *bytes = obj_get(unit, "bytes");
            shape = package_check_object(unit, "build-report.optimization.fallback_units[]",
                                         fallback_unit_keys, fallback_unit_keys, error, error_size) &&
                    package_string(obj_get(unit, "unit"), &value) &&
                    package_string(obj_get(unit, "body"), &value) &&
                    package_string(obj_get(unit, "level"), &value) &&
                    bytes->type == JSON_NUMBER && bytes->u.num.is_integer && bytes->u.num.int_val > 0;
        }
        if (!shape) {
            if (error && error_size && !error[0]) snprintf(error, error_size,
                "build report optimization must name its level and each fallback unit");
            return false;
        }
    }
    return true;
}

static bool package_completion_has_path(const JsonNode *artifacts, const char *path) {
    if (!artifacts || artifacts->type != JSON_ARRAY || !path) return false;
    for (size_t i = 0; i < artifacts->u.arr.count; i++) {
        const char *value = NULL;
        const JsonNode *record = artifacts->u.arr.items[i];
        if (package_string(obj_get(record, "path"), &value) && strcmp(value, path) == 0) {
            return true;
        }
    }
    return false;
}

static bool package_validate_completion(const char *package_root,
                                        const JsonNode *package,
                                        const JsonNode *package_cache,
                                        const char *package_digest,
                                        const char *exe_relative,
                                        const char *exe_hash,
                                        char out_identity_digest[65],
                                        char out_completion_digest[65],
                                        JsonNode **out_completion,
                                        char *error, size_t error_size) {
    static const char * const allowed_keys[] = {
        "format", "schema_version", "status", "cache_key", "title_input_identity",
        "artifacts", "backends", "limits", NULL
    };
    static const char * const required_keys[] = {
        "format", "schema_version", "status", "cache_key", "title_input_identity",
        "artifacts", NULL
    };
    static const char * const artifact_keys[] = {"path", "sha256", NULL};
    char completion_path[NK_MAX_PATH * 2];
    char *completion_text = NULL;
    size_t completion_length = 0;
    if (!package_direct_file(package_root, NK_AOT_COMPLETION_MANIFEST,
                             completion_path, sizeof(completion_path))) {
        snprintf(error, error_size, "Runtime package completion manifest is missing or unreadable.");
        return false;
    }
    PackageFileIdentity completion_identity;
    if (!package_file_identity(completion_path, &completion_identity)) {
        snprintf(error, error_size, "Runtime package completion manifest identity is unavailable.");
        return false;
    }
    if (!package_read_json(completion_path, 1024u * 1024u, NULL,
                           &completion_text, &completion_length,
                           error, error_size)) {
        snprintf(error, error_size, "Runtime package completion manifest is missing or unreadable.");
        return false;
    }
    PackageFileIdentity completion_identity_after;
    if (!package_file_identity(completion_path, &completion_identity_after) ||
        !package_file_identity_equal(&completion_identity,
                                     &completion_identity_after)) {
        snprintf(error, error_size, "Runtime package completion manifest changed during validation.");
        free(completion_text);
        return false;
    }
    NkSha256 identity_ctx;
    nk_sha256_init(&identity_ctx);
    package_identity_update_file(&identity_ctx, NK_AOT_COMPLETION_MANIFEST,
                                 &completion_identity);
    package_hash_bytes(completion_text, completion_length, out_completion_digest);
    JsonNode *completion = json_parse(completion_text, completion_length, error, error_size);
    free(completion_text);
    if (!completion) {
        snprintf(error, error_size, "Runtime package completion manifest is malformed.");
        return false;
    }
    const char *value = NULL;
    if (package_newer_format(obj_get(completion, "schema_version"),
                             NK_AOT_COMPLETION_SCHEMA_VERSION, "package completion", error,
                             error_size)) {
        json_free(completion);
        return false;
    }
    if (!package_check_object(completion, "completion-manifest", allowed_keys, required_keys,
                              error, error_size) ||
        !package_string(obj_get(completion, "format"), &value) ||
        strcmp(value, "nakagawa-aot-cache-completion") != 0 ||
        !package_number(obj_get(completion, "schema_version"), NK_AOT_COMPLETION_SCHEMA_VERSION) ||
        !package_string(obj_get(completion, "status"), &value) ||
        strcmp(value, "complete") != 0 ||
        !json_nodes_equal(obj_get(completion, "cache_key"), obj_get(package_cache, "key")) ||
        !package_validate_title_input_identity(obj_get(completion, "title_input_identity"),
                                               error, error_size) ||
        !json_nodes_equal(obj_get(completion, "title_input_identity"),
                          obj_get(package, "title_input_identity"))) {
        snprintf(error, error_size, "Runtime package completion manifest does not match the cache key.");
        json_free(completion);
        return false;
    }
    const JsonNode *artifacts = obj_get(completion, "artifacts");
    if (!artifacts || artifacts->type != JSON_ARRAY || artifacts->u.arr.count == 0) {
        snprintf(error, error_size, "Runtime package completion manifest has no artifacts.");
        json_free(completion);
        return false;
    }
    package_identity_update_u64(&identity_ctx, artifacts->u.arr.count);
    bool package_seen = false;
    bool report_seen = false;
    bool executable_seen = false;
    char image_relative[NK_MAX_PATH];
    const char *extension = strrchr(exe_relative, '.');
    size_t stem_length = extension && extension != exe_relative
        ? (size_t)(extension - exe_relative) : strlen(exe_relative);
    int image_length = snprintf(image_relative, sizeof(image_relative),
                                "%.*s_image.bin", (int)stem_length, exe_relative);
    for (size_t i = 0; i < artifacts->u.arr.count; i++) {
        const JsonNode *record = artifacts->u.arr.items[i];
        const char *relative = NULL;
        const char *expected_hash = NULL;
        if (!package_check_object(record, "completion-manifest.artifacts[]", artifact_keys,
                                  artifact_keys, error, error_size) ||
            !package_string(obj_get(record, "path"), &relative) ||
            !is_valid_artifact_path(relative) ||
            !package_sha256(obj_get(record, "sha256"), &expected_hash)) {
            if (error && error_size && !error[0]) snprintf(error, error_size,
                "Runtime package completion manifest contains an invalid artifact path near '%s'.",
                relative ? relative : "(missing)");
            json_free(completion);
            return false;
        }
        for (size_t j = 0; j < i; j++) {
            const char *previous = NULL;
            if (package_string(obj_get(artifacts->u.arr.items[j], "path"), &previous) &&
                strcmp(previous, relative) == 0) {
                snprintf(error, error_size, "Runtime package completion manifest repeats an artifact.");
                json_free(completion);
                return false;
            }
        }
        char artifact_path[NK_MAX_PATH * 2];
        char actual_hash[65];
        PackageFileIdentity artifact_identity;
        PackageFileIdentity artifact_identity_after;
        bool is_package_json = strcmp(relative, "package.json") == 0;
        /* The digest from disk must also match the bytes we parsed above. */
        if (!package_direct_file(package_root, relative, artifact_path,
                                 sizeof(artifact_path)) ||
            !package_file_identity(artifact_path, &artifact_identity) ||
            !package_hash_file(artifact_path, actual_hash) ||
            !package_file_identity(artifact_path, &artifact_identity_after) ||
            !package_file_identity_equal(&artifact_identity,
                                         &artifact_identity_after) ||
            strcmp(actual_hash, expected_hash) != 0 ||
            (is_package_json && strcmp(actual_hash, package_digest) != 0) ||
            (strcmp(relative, exe_relative) == 0 &&
             strcmp(actual_hash, exe_hash) != 0)) {
            if (strcmp(relative, exe_relative) == 0) {
                snprintf(error, error_size,
                         "Package executable hash is stale; completion artifact digest mismatch: %s.", relative);
            } else {
                snprintf(error, error_size,
                         "Runtime package completion artifact digest mismatch: %s.", relative);
            }
            json_free(completion);
            return false;
        }
        package_identity_update_file(&identity_ctx, relative, &artifact_identity);
        if (is_package_json) package_seen = true;
        if (strcmp(relative, "build-report.json") == 0) report_seen = true;
        if (strcmp(relative, exe_relative) == 0) executable_seen = true;
    }
    bool image_seen = image_length > 0 && (size_t)image_length < sizeof(image_relative) &&
                      package_completion_has_path(artifacts, image_relative);
    if (!package_seen || !report_seen || !executable_seen || !image_seen) {
        snprintf(error, error_size,
                 "Runtime package completion manifest does not cover required package artifacts.");
        json_free(completion);
        return false;
    }
    const JsonNode *objects = obj_get(package, "generated_objects");
    if (!objects || objects->type != JSON_ARRAY) {
        snprintf(error, error_size, "Runtime package generated object list is invalid.");
        json_free(completion);
        return false;
    }
    for (size_t i = 0; i < objects->u.arr.count; i++) {
        const char *relative = NULL;
        if (!package_string(obj_get(objects->u.arr.items[i], "path"), &relative) ||
            !package_completion_has_path(artifacts, relative)) {
            snprintf(error, error_size,
                     "Runtime package completion manifest omits a generated object.");
            json_free(completion);
            return false;
        }
    }
    package_identity_finish(&identity_ctx, out_identity_digest);
    if (out_completion) *out_completion = completion;
    else json_free(completion);
    return true;
}

static bool nk_title_manifest_read_experimental_profile_impl(
    const char *user_data_root,
    const char *disc_id,
    const char *title_id,
    const char *selected_executable,
    bool allow_unbound_executable,
    NkTitleEntrySnapshot *out_title,
    char out_executable_sha256[65],
    char *error_buf,
    size_t error_buf_len
) {
    if (error_buf && error_buf_len) error_buf[0] = '\0';
    if (out_title) memset(out_title, 0, sizeof(*out_title));
    if (out_executable_sha256) out_executable_sha256[0] = '\0';
    if (!user_data_root || !*user_data_root || !out_executable_sha256) return false;
    char normalized[10];
    if (!nk_manifest_normalize_disc_id(disc_id, normalized)) {
        if (error_buf && error_buf_len) snprintf(error_buf, error_buf_len, "Experimental package has an invalid disc ID.");
        return false;
    }
    char expected_id[64];
    experimental_profile_id(normalized, expected_id);
    if (!title_id || strcmp(title_id, expected_id) != 0) {
        if (error_buf && error_buf_len) snprintf(error_buf, error_buf_len, "Experimental title identity does not match disc %s.", normalized);
        return false;
    }

    char relative[NK_MAX_DISC_ID_LEN + 32];
    char profile_path[NK_MAX_PATH * 2];
    snprintf(relative, sizeof(relative), "experimental%c%s%cprofile.json",
             nk_platform_path_separator(), normalized, nk_platform_path_separator());
    if (!package_join_path(profile_path, sizeof(profile_path), user_data_root, relative)) {
        if (error_buf && error_buf_len) snprintf(error_buf, error_buf_len, "Experimental profile path exceeds the supported limit.");
        return false;
    }
    char *profile_text = NULL;
    size_t profile_length = 0;
    if (!package_read_json(profile_path, NK_MANIFEST_MAX_BYTES, NULL, &profile_text,
                           &profile_length, error_buf, error_buf_len)) return false;
    JsonNode *profile = json_parse(profile_text, profile_length, error_buf, error_buf_len);
    free(profile_text);
    if (!profile) return false;

    static const char * const profile_keys[] = {"schema_version", "manifest", "input_identity", NULL};
    static const char * const profile_required[] = {"schema_version", "manifest", "input_identity", NULL};
    static const char * const identity_keys[] = {
        "disc_id", "selected_executable", "executable_sha256", "elf_sha256", NULL
    };
    static const char * const identity_required[] = {
        "disc_id", "selected_executable", "executable_sha256", "elf_sha256", NULL
    };
    bool valid = package_check_object(profile, "experimental profile", profile_keys,
                                      profile_required, error_buf, error_buf_len) &&
                 package_number(obj_get(profile, "schema_version"), 1);
    const JsonNode *identity = obj_get(profile, "input_identity");
    if (valid) valid = package_check_object(identity, "experimental input_identity",
                                             identity_keys, identity_required,
                                             error_buf, error_buf_len);
    const char *profile_disc = NULL;
    const char *profile_executable = NULL;
    const char *profile_hash = NULL;
    const char *elf_hash = NULL;
    bool unbound_executable = false;
    if (valid) {
        /* selected_executable is "" in the profile written for a disc whose
           EBOOT.BIN is encrypted (no plain executable to bind yet), so it is
           read as any string: package_string refuses an empty one, which
           made that unbound profile unreadable and its title unbuildable. */
        const JsonNode *selected_node = obj_get(identity, "selected_executable");
        valid = package_string(obj_get(identity, "disc_id"), &profile_disc) &&
                strcmp(profile_disc, normalized) == 0 &&
                selected_node && selected_node->type == JSON_STRING &&
                selected_node->u.str_val;
        if (valid) profile_executable = selected_node->u.str_val;
        if (valid && profile_executable[0] == '\0') {
            unbound_executable = allow_unbound_executable &&
                nk_json_is_null(obj_get(identity, "executable_sha256")) &&
                nk_json_is_null(obj_get(identity, "elf_sha256"));
            valid = unbound_executable;
        } else if (valid) {
            valid = package_sha256(obj_get(identity, "executable_sha256"), &profile_hash) &&
                    package_sha256(obj_get(identity, "elf_sha256"), &elf_hash) &&
                    strcmp(profile_hash, elf_hash) == 0;
        }
    }
    const char *selected_leaf = selected_executable;
    if (selected_leaf && strrchr(selected_leaf, '/')) selected_leaf = strrchr(selected_leaf, '/') + 1;
    if (valid && unbound_executable) {
        if (selected_leaf && selected_leaf[0]) valid = false;
    } else if (valid && (!selected_leaf || !*selected_leaf ||
               !(strcmp(profile_executable, "PSP_GAME/SYSDIR/EBOOT.BIN") == 0 ||
                 strcmp(profile_executable, "PSP_GAME/SYSDIR/BOOT.BIN") == 0) ||
               strcmp(strrchr(profile_executable, '/') + 1, selected_leaf) != 0)) {
        valid = false;
    }

    const JsonNode *manifest = obj_get(profile, "manifest");
    NkJsonWriter writer = {0};
    if (valid) valid = json_writer_node(&writer, manifest, 0) && !writer.failed &&
                       writer.length <= NK_MANIFEST_MAX_BYTES;
    /* Validate only (#670): reading a profile registers nothing, so the
       embedded manifest is parsed into owned scratch rather than a parser
       overlay slot, and no catalog generation is published. The caller's
       title is an owned snapshot copied from that scratch. */
    OverlayStorageSlot *validated = NULL;
    if (valid) {
        validated = (OverlayStorageSlot *)calloc(1, sizeof(*validated));
        if (!validated) {
            if (error_buf && error_buf_len) {
                snprintf(error_buf, error_buf_len,
                         "Out of memory validating the experimental profile.");
            }
            valid = false;
        }
    }
    if (valid) {
        nk_title_catalog_lock();
        bool parsed = nk_manifest_validate_buffer_locked(
            writer.data, writer.length, false, validated, error_buf,
            error_buf_len);
        const NkTitleEntry *parsed_title = &validated->entry;
        bool matches = parsed && parsed_title->id &&
            strcmp(parsed_title->id, expected_id) == 0 &&
            parsed_title->primary_disc_id &&
            strcmp(parsed_title->primary_disc_id, normalized) == 0;
        if (matches && out_title &&
            !nk_title_catalog_snapshot_copy_locked(parsed_title, out_title)) {
            if (error_buf && error_buf_len) {
                snprintf(error_buf, error_buf_len,
                         "Unable to allocate an owned snapshot for the experimental profile.");
            }
            matches = false;
        }
        nk_title_catalog_unlock();
        valid = matches;
    }
    if (!valid && error_buf && error_buf_len && !error_buf[0]) {
        snprintf(error_buf, error_buf_len,
                 "Experimental profile is stale or does not match disc %s and selected executable %s.",
                 normalized, selected_leaf && selected_leaf[0] ? selected_leaf : "(none)");
    }
    free(validated);
    if (valid && !unbound_executable) {
        snprintf(out_executable_sha256, 65, "%s", profile_hash);
    }
    json_free(profile);
    free(writer.data);
    return valid;
}

bool nk_title_manifest_read_package_title(
    const NkRuntimePackageInfo *package, const char *disc_id, const char *title_id,
    NkTitleEntrySnapshot *out_title, char *error_buf, size_t error_buf_len) {
    if (error_buf && error_buf_len) error_buf[0] = '\0';
    if (out_title) memset(out_title, 0, sizeof(*out_title));
    char normalized[10], digest[65];
    char *text = NULL;
    size_t length = 0;
    if (!package || !out_title || !title_id ||
        !nk_manifest_normalize_disc_id(disc_id, normalized) ||
        !package->launch_manifest_path[0] ||
        !package_read_json(package->launch_manifest_path, NK_MANIFEST_MAX_BYTES,
                           NULL, &text, &length, error_buf, error_buf_len)) return false;
    package_hash_bytes(text, length, digest);
    if (strcmp(digest, package->launch_manifest_sha256) != 0) {
        free(text);
        if (error_buf && error_buf_len) snprintf(error_buf, error_buf_len,
            "Packaged title manifest differs from the build input.");
        return false;
    }
    OverlayStorageSlot *validated = (OverlayStorageSlot *)calloc(1, sizeof(*validated));
    bool matches = false;
    if (validated) {
        nk_title_catalog_lock();
        bool parsed = nk_manifest_validate_buffer_locked(
            text, length, false, validated, error_buf, error_buf_len);
        const NkTitleEntry *title = &validated->entry;
        matches = parsed && title->id && strcmp(title->id, title_id) == 0 &&
            title->primary_disc_id && strcmp(title->primary_disc_id, normalized) == 0 &&
            nk_title_catalog_snapshot_copy_locked(title, out_title);
        nk_title_catalog_unlock();
    }
    free(validated);
    free(text);
    if (!matches && error_buf && error_buf_len && !error_buf[0]) {
        snprintf(error_buf, error_buf_len,
            "Packaged title manifest is invalid or does not match the library disc.");
    }
    return matches;
}

static bool package_entry_matches(const JsonNode *node, uint32_t address) {
    char expected[11];
    const char *actual = NULL;
    snprintf(expected, sizeof(expected), "0x%08x", (unsigned)address);
    return package_string(node, &actual) && strcmp(actual, expected) == 0;
}

bool nk_title_manifest_read_package_title_for_display(
    const char *user_data_root, const char *disc_id, const char *enhancement_package_id,
    const char *title_id, uint32_t player_abi_version, NkTitleEntrySnapshot *out_title,
    char *error_buf, size_t error_buf_len) {
    if (error_buf && error_buf_len) error_buf[0] = '\0';
    if (out_title) memset(out_title, 0, sizeof(*out_title));
    char normalized[10], relative[NK_MAX_PATH], root[NK_MAX_PATH * 2];
    char path[NK_MAX_PATH * 2], *text = NULL;
    size_t length = 0;
    if (!user_data_root || !out_title || !title_id ||
        !nk_manifest_normalize_disc_id(disc_id, normalized) ||
        !package_variant_relative(normalized, enhancement_package_id, relative, sizeof(relative)) ||
        !package_join_path(root, sizeof(root), user_data_root, relative) ||
        !package_path_is_within(user_data_root, root) ||
        !package_direct_file(root, "package.json", path, sizeof(path)) ||
        !package_read_json(path, NK_MANIFEST_MAX_BYTES, NULL, &text, &length,
                           error_buf, error_buf_len)) return false;
    JsonNode *package = json_parse(text, length, error_buf, error_buf_len);
    free(text);
    if (!package) return false;
    const char *exe_relative = NULL, *exe_hash = NULL, *input_exe_hash = NULL;
    NkRuntimePackageInfo info = {0};
    bool valid = package_validate_contract(package, title_id, player_abi_version,
                    &exe_relative, &exe_hash, &input_exe_hash, error_buf, error_buf_len) &&
        package_direct_file(root, "title-manifest.json", info.launch_manifest_path,
                            sizeof(info.launch_manifest_path));
    if (valid) {
        snprintf(info.launch_manifest_sha256, sizeof(info.launch_manifest_sha256), "%s",
                 obj_get(obj_get(obj_get(package, "inputs"), "manifest"), "sha256")->u.str_val);
        valid = nk_title_manifest_read_package_title(
            &info, normalized, title_id, out_title, error_buf, error_buf_len) &&
            package_entry_matches(obj_get(obj_get(package, "executable"), "guest_entry"),
                                   out_title->entry.executable_entry) &&
            package_entry_matches(obj_get(obj_get(package, "runtime"), "run_entry"),
                                   out_title->entry.run_entry);
    }
    json_free(package);
    if (!valid) nk_title_catalog_snapshot_release(out_title);
    return valid;
}

bool nk_title_manifest_read_experimental_profile(
    const char *user_data_root, const char *disc_id, const char *title_id,
    const char *selected_executable, NkTitleEntrySnapshot *out_title,
    char out_executable_sha256[65], char *error_buf, size_t error_buf_len) {
    return nk_title_manifest_read_experimental_profile_impl(
        user_data_root, disc_id, title_id, selected_executable, false,
        out_title, out_executable_sha256, error_buf, error_buf_len);
}

bool nk_title_manifest_read_unbound_experimental_profile(
    const char *user_data_root, const char *disc_id, const char *title_id,
    NkTitleEntrySnapshot *out_title, char *error_buf, size_t error_buf_len) {
    char executable_sha256[65] = "";
    return nk_title_manifest_read_experimental_profile_impl(
        user_data_root, disc_id, title_id, NULL, true,
        out_title, executable_sha256, error_buf, error_buf_len);
}

bool nk_title_manifest_experimental_profile_executable(
    const char *user_data_root,
    const char *disc_id,
    const char *title_id,
    char *out_leaf,
    size_t out_leaf_size
) {
    if (out_leaf && out_leaf_size) out_leaf[0] = '\0';
    if (!user_data_root || !*user_data_root || !out_leaf || out_leaf_size == 0) return false;
    char normalized[10];
    if (!nk_manifest_normalize_disc_id(disc_id, normalized)) return false;

    char relative[NK_MAX_DISC_ID_LEN + 32];
    char profile_path[NK_MAX_PATH * 2];
    snprintf(relative, sizeof(relative), "experimental%c%s%cprofile.json",
             nk_platform_path_separator(), normalized, nk_platform_path_separator());
    if (!package_join_path(profile_path, sizeof(profile_path), user_data_root, relative)) {
        return false;
    }
    char error[320] = "";
    char *profile_text = NULL;
    size_t profile_length = 0;
    if (!package_read_json(profile_path, NK_MANIFEST_MAX_BYTES, NULL, &profile_text,
                           &profile_length, error, sizeof(error))) return false;
    JsonNode *profile = json_parse(profile_text, profile_length, error, sizeof(error));
    free(profile_text);
    if (!profile) return false;
    const char *profile_executable = NULL;
    const char *leaf = NULL;
    if (package_string(obj_get(obj_get(profile, "input_identity"), "selected_executable"),
                       &profile_executable)) {
        if (strcmp(profile_executable, "PSP_GAME/SYSDIR/EBOOT.BIN") == 0) leaf = "EBOOT.BIN";
        else if (strcmp(profile_executable, "PSP_GAME/SYSDIR/BOOT.BIN") == 0) leaf = "BOOT.BIN";
    }
    json_free(profile);
    if (!leaf || strlen(leaf) >= out_leaf_size) return false;

    /* Adopt the leaf only when the full profile check accepts it, so the
       library never records an executable that launch would refuse. */
    char profile_hash[65];
    if (!nk_title_manifest_read_experimental_profile(
            user_data_root, normalized, title_id, leaf, NULL, profile_hash,
            error, sizeof(error))) return false;
    snprintf(out_leaf, out_leaf_size, "%s", leaf);
    return true;
}

/* ---- Executable builds (#2140) ----------------------------------------------
 * A title's runtime_bindings are addresses inside one exact executable. The
 * manifest may list the builds it knows by the SHA-256 of the executable file
 * as the disc image holds it; this names the build a user's disc holds. */

typedef struct {
    char sha256[65];
    char status[16];
    char label[65];
    char reason[201];
} BuildRow;

/* The builds recorded under a disc ID: the latest overlay naming the ID wins
   (a user's manifest replaces the built-in one), else the built-in table. */
static int title_builds_for_disc_id(const char *disc_id, BuildRow rows[MAX_DISC_BUILDS]) {
    int count = 0;
    nk_title_catalog_lock();
    for (int s = s_overlay_slot_count - 1; s >= 0; s--) {
        const OverlayStorageSlot *slot = &s_overlay_slots[s];
        bool names_id = strcmp(slot->primary_disc_id, disc_id) == 0;
        for (int c = 0; !names_id && slot->compat_id_ptrs[c]; c++) {
            names_id = strcmp(slot->compat_ids_storage[c], disc_id) == 0;
        }
        if (!names_id) continue;
        for (int b = 0; b < slot->build_count; b++) {
            snprintf(rows[b].sha256, sizeof(rows[b].sha256), "%s", slot->build_sha256[b]);
            snprintf(rows[b].status, sizeof(rows[b].status), "%s", slot->build_status[b]);
            snprintf(rows[b].label, sizeof(rows[b].label), "%s", slot->build_label[b]);
            snprintf(rows[b].reason, sizeof(rows[b].reason), "%s", slot->build_reason[b]);
        }
        count = slot->build_count;
        nk_title_catalog_unlock();
        return count;
    }
    {
        const NkTitleBuild *builtin = NULL;
        int builtin_count = nk_title_catalog_builds(disc_id, &builtin);
        for (int b = 0; b < builtin_count && b < MAX_DISC_BUILDS; b++) {
            snprintf(rows[b].sha256, sizeof(rows[b].sha256), "%s", builtin[b].executable_digest);
            snprintf(rows[b].status, sizeof(rows[b].status), "%s", builtin[b].status);
            snprintf(rows[b].label, sizeof(rows[b].label), "%s", builtin[b].label);
            snprintf(rows[b].reason, sizeof(rows[b].reason), "%s", builtin[b].reason);
            count = b + 1;
        }
    }
    nk_title_catalog_unlock();
    return count;
}

/* SHA-256 of PSP_GAME/SYSDIR/<name> as stored in the image, as 64 lowercase hex digits:
   hashed in full, or for NK_SOURCE_MEDIA_DISPLAY possibly from the display memo. */
static bool iso_executable_sha256_hex(const char *iso_path, const char *name,
                                      NkSourceMediaCheck use, char out[65]) {
    char path[64];
    if (!iso_path || !name ||
        snprintf(path, sizeof(path), "PSP_GAME/SYSDIR/%s", name) >= (int)sizeof(path)) {
        return false;
    }
    NkIsoReader *reader = nk_iso_reader_open(iso_path);
    if (!reader) return false;
    MediaCheck check;
    media_check_begin(&check, iso_path, use);
    bool ok = media_check_member(&check, reader, path, NK_TITLE_MANIFEST_MAX_EXECUTABLE_BYTES,
                                 false, out);
    nk_iso_reader_close(reader);
    media_check_end(&check);
    return ok;
}

static bool identify_build_with(const char *disc_id, const char *iso_path,
                                const char *executable_name, NkSourceMediaCheck use,
                                NkBuildIdentity *out) {
    BuildRow rows[MAX_DISC_BUILDS];
    char normalized[10];
    int count;
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (!nk_manifest_normalize_disc_id(disc_id, normalized)) return false;
    count = title_builds_for_disc_id(normalized, rows);
    if (count == 0) {
        out->status = NK_BUILD_UNTRACKED;
        return true;
    }
    snprintf(out->executable, sizeof(out->executable), "%s", executable_name ? executable_name : "");
    if (!iso_path || !executable_name) {
        out->sha256[0] = '\0';
    } else if (!iso_executable_sha256_hex(iso_path, executable_name, use, out->sha256)) {
        out->sha256[0] = '\0';
        out->unreadable = true;
    }
    for (int b = 0; b < count; b++) {
        if (strcmp(rows[b].status, "supported") == 0) {
            size_t used = strlen(out->supported);
            snprintf(out->supported + used, sizeof(out->supported) - used, "%s%s",
                     used ? "; " : "", rows[b].label);
        }
        if (out->sha256[0] && strcmp(rows[b].sha256, out->sha256) == 0) {
            snprintf(out->label, sizeof(out->label), "%s", rows[b].label);
            snprintf(out->reason, sizeof(out->reason), "%s", rows[b].reason);
            out->status = strcmp(rows[b].status, "known-bad") == 0 ? NK_BUILD_KNOWN_BAD
                        : strcmp(rows[b].status, "experimental") == 0 ? NK_BUILD_EXPERIMENTAL
                        : NK_BUILD_SUPPORTED;
        }
    }
    if (out->status == NK_BUILD_UNTRACKED) out->status = NK_BUILD_UNLISTED;
    return true;
}

bool nk_title_manifest_identify_build(const char *disc_id, const char *iso_path,
                                      const char *executable_name, NkBuildIdentity *out) {
    return identify_build_with(disc_id, iso_path, executable_name, NK_SOURCE_MEDIA_FULL, out);
}

bool nk_title_manifest_identify_build_for_display(const char *disc_id, const char *iso_path,
                                                  const char *executable_name,
                                                  NkBuildIdentity *out) {
    return identify_build_with(disc_id, iso_path, executable_name, NK_SOURCE_MEDIA_DISPLAY,
                               out);
}

void nk_title_manifest_describe_build(const NkBuildIdentity *id, char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    out[0] = '\0';
    if (!id) return;
    switch (id->status) {
    case NK_BUILD_SUPPORTED:
        snprintf(out, out_size, "Build: %s (supported).", id->label);
        break;
    case NK_BUILD_EXPERIMENTAL:
        snprintf(out, out_size, "Build: %s (experimental).", id->label);
        break;
    case NK_BUILD_KNOWN_BAD:
        snprintf(out, out_size, "Build: %s (refused). %s", id->label, id->reason);
        break;
    case NK_BUILD_UNLISTED:
        if (id->unreadable) {
            snprintf(out, out_size,
                     "This copy's executable PSP_GAME/SYSDIR/%s could not be found or read in "
                     "the disc image, so its build is unknown; it runs as experimental and the "
                     "game's recorded runtime bindings are not applied.%s%s",
                     id->executable, id->supported[0] ? " Supported build: " : "",
                     id->supported);
            break;
        }
        snprintf(out, out_size,
                 "This copy's executable is not a build Nakagawa has recorded for this game, "
                 "so it runs as experimental and the game's recorded runtime bindings are not applied.%s%s",
                 id->supported[0] ? " Supported build: " : "", id->supported);
        break;
    default:
        break;
    }
}

static bool package_catalog_identity_matches(const char *disc_id,
                                            const char *title_id,
                                            uint64_t *catalog_epoch) {
    nk_title_catalog_lock();
    const NkTitleEntry *by_disc = nk_title_catalog_find_by_disc_id_locked(disc_id);
    const NkTitleEntry *by_id = nk_title_catalog_find_by_id_locked(title_id);
    bool matches = by_disc && by_id && by_disc == by_id;
    if (catalog_epoch) {
        *catalog_epoch = nk_title_catalog_epoch_locked();
    }
    nk_title_catalog_unlock();
    return matches;
}

/* A package is the variant its folder names. A build records the enhancement
   package it applied in the cache's codegen options (enhancement_package_id,
   tools/nk_core/package_cache.py), and the code-hook package beside it
   (code_hook_package_id, section 9.9), and an authentic build records neither,
   so an enhanced build copied into the authentic folder, or one built from
   other packages, never launches as the variant the user chose. */
static bool package_optional_digest(const JsonNode *node, char out[65]) {
    if (!node) return true;
    const char *digest = NULL;
    if (!package_sha256(node, &digest)) return false;
    memcpy(out, digest, 65);
    return true;
}

/* The ids of the packages a build records, each read by itself: the enhancement package and the
   code-hook package beside it, "" for one it doesn't record. False for a value that is not the id
   of one package (two ids in one field, say), and for records that contradict each other: a
   code-hook package with no other, the same one twice, or the details of a package that no id
   names. Import's validation and the page's offer of it both read them here (#6364). */
static bool package_recorded_ids(const JsonNode *options, const char **id, const char **hook) {
    static const char *const of_any[] = {
        "enhancement_declaration_sha256_v1", "enhancement_symbol_map_sha256",
        "enhancement_explicit_symbol_map", "enhancement_explicit_symbol_map_sha256",
        "cheat_stock_sha256", "enhancement_package_epoch" };
    static const char *const of_hook[] = {
        "code_hook_declaration_sha256_v1", "code_hook_symbol_map_sha256" };
    const JsonNode *recorded = obj_get(options, "enhancement_package_id");
    const JsonNode *recorded_hook = obj_get(options, "code_hook_package_id");
    *id = *hook = "";
    if (recorded && (!package_string(recorded, id) || !nk_title_manifest_enhancement_id_valid(*id)))
        return false;
    if (recorded_hook && (!recorded || !package_string(recorded_hook, hook) ||
                          !nk_title_manifest_enhancement_id_valid(*hook) || strcmp(*id, *hook) == 0))
        return false;
    for (size_t i = 0; !recorded && i < sizeof(of_any) / sizeof(of_any[0]); ++i)
        if (obj_get(options, of_any[i])) return false;
    for (size_t i = 0; !recorded_hook && i < sizeof(of_hook) / sizeof(of_hook[0]); ++i)
        if (obj_get(options, of_hook[i])) return false;
    return true;
}

static bool package_validate_variant(const JsonNode *package,
                                     const char *enhancement_package_id,
                                     NkRuntimePackageInfo *info,
                                     char *error, size_t error_size) {
    const JsonNode *options = obj_get(obj_get(package, "cache"), "codegen_options");
    const JsonNode *declaration = obj_get(options, "enhancement_declaration_sha256_v1");
    const JsonNode *hook_declaration = obj_get(options, "code_hook_declaration_sha256_v1");
    const JsonNode *symbol_map = obj_get(options, "enhancement_symbol_map_sha256");
    const JsonNode *hook_symbol_map = obj_get(options, "code_hook_symbol_map_sha256");
    const JsonNode *explicit_symbol_map = obj_get(options, "enhancement_explicit_symbol_map");
    const JsonNode *explicit_map_digest = obj_get(options, "enhancement_explicit_symbol_map_sha256");
    const char *recorded_id, *recorded_hook_id;
    const bool known = package_recorded_ids(options, &recorded_id, &recorded_hook_id);
    if (!enhancement_package_id || !enhancement_package_id[0]) {
        if (!known || recorded_id[0]) {
            snprintf(error, error_size,
                     "The package in the authentic package folder is an enhanced build.");
            return false;
        }
        return true;
    }
    /* <timing id>+<hook id>: the timing package is the build's enhancement package and
       the code-hook package rides beside it; any other variant carries no code-hook
       package beside its one package. */
    char timing[NK_MAX_ENHANCEMENT_PACKAGE_ID];
    const char *plus = strchr(enhancement_package_id, '+');
    size_t first = plus ? (size_t)(plus - enhancement_package_id) : strlen(enhancement_package_id);
    if (first >= sizeof(timing)) first = sizeof(timing) - 1u;
    memcpy(timing, enhancement_package_id, first);
    timing[first] = '\0';
    if (known && (strcmp(recorded_id, timing) != 0 ||
                  strcmp(recorded_hook_id, plus ? plus + 1 : "") != 0)) {
        snprintf(error, error_size,
                 "The enhanced package was not built from enhancement package %s.",
                 enhancement_package_id);
        return false;
    }
    const char *map_digest = NULL;
    if (!known ||
        ((explicit_symbol_map != NULL) != (explicit_map_digest != NULL)) ||
        (explicit_map_digest && !package_sha256(explicit_map_digest, &map_digest)) ||
        (explicit_symbol_map && (explicit_symbol_map->type != JSON_BOOL ||
                                 !explicit_symbol_map->u.bool_val || symbol_map || hook_symbol_map)) ||
        !package_optional_digest(declaration, info->enhancement_declaration.fingerprint) ||
        !package_optional_digest(hook_declaration, info->code_hook_declaration.fingerprint) ||
        !package_optional_digest(symbol_map, info->enhancement_declaration.symbol_map_sha256) ||
        !package_optional_digest(hook_symbol_map, info->code_hook_declaration.symbol_map_sha256)) {
        snprintf(error, error_size, "The enhanced package records an invalid declaration identity.");
        return false;
    }
    info->enhancement_explicit_symbol_map = explicit_symbol_map != NULL;
    return true;
}

/* A validation the host cancelled fails with that reason and
   NK_RUNTIME_PACKAGE_UNKNOWN, whatever check the abandoned hash fell through
   to: it says nothing about the package. Only a valid package is ever cached. */
typedef struct {
    const char *profile_root;
    /* Judge the tree as Import's staging copy of it: only the files its completion
       record lists are there (package_import_artifacts). */
    bool staged;
    JsonNode *package;
    JsonNode *completion;
    JsonNode *report;
    char file_identity[65];
    char input_identity[65];
} PackageComparisonSnapshot;

static NkRuntimePackageStatus nk_title_manifest_validate_aot_package_checked(
    const char *package_base,
    const char *user_data_root,
    const char *disc_id,
    const char *enhancement_package_id,
    const char *title_id,
    bool is_experimental,
    const char *selected_executable,
    const char *current_disc_version,
    const char *source_iso_path,
    uint32_t player_abi_version,
    NkSourceMediaCheck media_check,
    NkRuntimePackageInfo *out_info,
    PackageComparisonSnapshot *comparison,
    char *reason,
    size_t reason_size
);

static NkRuntimePackageStatus validate_aot_package_with(
    const char *user_data_root,
    const char *disc_id,
    const char *enhancement_package_id,
    const char *title_id,
    bool is_experimental,
    const char *selected_executable,
    const char *current_disc_version,
    const char *source_iso_path,
    uint32_t player_abi_version,
    NkSourceMediaCheck media_check,
    NkRuntimePackageInfo *out_info,
    PackageComparisonSnapshot *comparison,
    char *reason,
    size_t reason_size
) {
    NkRuntimePackageStatus status = nk_title_manifest_validate_aot_package_checked(
        NULL, user_data_root, disc_id, enhancement_package_id, title_id, is_experimental,
        selected_executable,
        current_disc_version, source_iso_path, player_abi_version, media_check, out_info,
        comparison,
        reason, reason_size);
    if (status != NK_RUNTIME_PACKAGE_OK && manifest_cancelled()) {
        if (out_info) memset(out_info, 0, sizeof(*out_info));
        if (reason && reason_size) {
            snprintf(reason, reason_size, "Package validation was cancelled.");
        }
        return NK_RUNTIME_PACKAGE_UNKNOWN;
    }
    return status;
}

/* A saved package uses the current library's inputs, profile and disc. */
NkRuntimePackageStatus nk_title_manifest_validate_previous_package(
    const char *package_base, const char *user_data_root, const char *disc_id,
    const char *variant, const char *title_id, bool experimental, const char *executable,
    const char *version, const char *media, uint32_t abi, NkRuntimePackageInfo *info
) {
    char reason[512];
    return nk_title_manifest_validate_aot_package_checked(
        package_base, user_data_root, disc_id, variant, title_id, experimental, executable,
        version, media, abi, NK_SOURCE_MEDIA_FULL, info, NULL, reason, sizeof(reason));
}

/* The launch path: the source media are hashed in full (NK_SOURCE_MEDIA_FULL). */
NkRuntimePackageStatus nk_title_manifest_validate_aot_package(
    const char *user_data_root,
    const char *disc_id,
    const char *enhancement_package_id,
    const char *title_id,
    bool is_experimental,
    const char *selected_executable,
    const char *current_disc_version,
    const char *source_iso_path,
    uint32_t player_abi_version,
    NkRuntimePackageInfo *out_info,
    char *reason,
    size_t reason_size
) {
    return validate_aot_package_with(
        user_data_root, disc_id, enhancement_package_id, title_id, is_experimental,
        selected_executable, current_disc_version, source_iso_path, player_abi_version,
        NK_SOURCE_MEDIA_FULL, out_info, NULL, reason, reason_size);
}

/* A screen's status: a display shortcut, never a reason to start a game. */
NkRuntimePackageStatus nk_title_manifest_validate_aot_package_for_display(
    const char *user_data_root,
    const char *disc_id,
    const char *enhancement_package_id,
    const char *title_id,
    bool is_experimental,
    const char *selected_executable,
    const char *current_disc_version,
    const char *source_iso_path,
    uint32_t player_abi_version,
    NkRuntimePackageInfo *out_info,
    char *reason,
    size_t reason_size
) {
    return validate_aot_package_with(
        user_data_root, disc_id, enhancement_package_id, title_id, is_experimental,
        selected_executable, current_disc_version, source_iso_path, player_abi_version,
        NK_SOURCE_MEDIA_DISPLAY, out_info, NULL, reason, reason_size);
}

static NkRuntimePackageStatus nk_title_manifest_validate_aot_package_checked(
    const char *package_base,
    const char *user_data_root,
    const char *disc_id,
    const char *enhancement_package_id,
    const char *title_id,
    bool is_experimental,
    const char *selected_executable,
    const char *current_disc_version,
    const char *source_iso_path,
    uint32_t player_abi_version,
    NkSourceMediaCheck media_check,
    NkRuntimePackageInfo *out_info,
    PackageComparisonSnapshot *comparison,
    char *reason,
    size_t reason_size
) {
    if (reason && reason_size) reason[0] = '\0';
    NkRuntimePackageInfo resolved_info;
    memset(&resolved_info, 0, sizeof(resolved_info));
    if (out_info) memset(out_info, 0, sizeof(*out_info));
    uint64_t catalog_epoch = 0;
    char normalized[10];
    if (!user_data_root || !*user_data_root || !title_id || !*title_id ||
        !nk_manifest_normalize_disc_id(disc_id, normalized)) {
        if (reason && reason_size) snprintf(reason, reason_size, "Library title identity is incomplete.");
        return NK_RUNTIME_PACKAGE_INCOMPATIBLE;
    }
    bool enhanced = enhancement_package_id && enhancement_package_id[0];
    if (enhanced && !nk_title_manifest_enhancement_variant_valid(enhancement_package_id)) {
        if (reason && reason_size) snprintf(reason, reason_size,
            "The enhancement package id is not a valid package name.");
        return NK_RUNTIME_PACKAGE_INCOMPATIBLE;
    }
    if (is_experimental) {
        nk_title_catalog_lock();
        catalog_epoch = nk_title_catalog_epoch_locked();
        nk_title_catalog_unlock();
        char profile_id[64];
        experimental_profile_id(normalized, profile_id);
        if (strcmp(title_id, profile_id) != 0) {
            package_rebuild_reason(reason, reason_size,
                "Experimental package identity does not match the disc.");
            return NK_RUNTIME_PACKAGE_STALE;
        }
    } else {
        if (!package_catalog_identity_matches(normalized, title_id,
                                              &catalog_epoch)) {
            if (reason && reason_size)
                snprintf(reason, reason_size, "%s", NK_UI_STR(ERROR_PACKAGE_IDENTITY));
            return NK_RUNTIME_PACKAGE_STALE;
        }
    }

    char package_relative[NK_MAX_DISC_ID_LEN + NK_MAX_ENHANCEMENT_PACKAGE_ID + 32];
    char package_root[NK_MAX_PATH * 2];
    char package_path[NK_MAX_PATH * 2];
    /* The inbox carries one build per disc. Its metadata must still match the selected version. */
    const char *folder_variant = comparison && comparison->staged ? NULL : enhancement_package_id;
    if (!package_variant_relative(normalized, folder_variant,
                                  package_relative, sizeof(package_relative))) {
        if (reason && reason_size) snprintf(reason, reason_size,
            "The package folder name could not be formed.");
        return NK_RUNTIME_PACKAGE_INCOMPATIBLE;
    }
    if (!package_join_path(package_root, sizeof(package_root),
                           package_base ? package_base : user_data_root, package_relative) ||
        !nk_platform_dir_exists(package_root)) {
        package_rebuild_reason(reason, reason_size,
            enhanced ? "The enhanced runtime package is missing."
                     : "Runtime package is missing.");
        return NK_RUNTIME_PACKAGE_MISSING;
    }
    char resolved_package_root[NK_MAX_PATH * 2];
    if (!nk_platform_absolute_path(package_root, resolved_package_root,
                                   sizeof(resolved_package_root)) ||
        !package_path_is_within(user_data_root, resolved_package_root)) {
        package_rebuild_reason(reason, reason_size,
            "Package directory is outside the per-user data directory.");
        return NK_RUNTIME_PACKAGE_INCOMPATIBLE;
    }
    snprintf(package_root, sizeof(package_root), "%s", resolved_package_root);
    if (!package_direct_file(package_root, "package.json", package_path,
                             sizeof(package_path))) {
        package_rebuild_reason(reason, reason_size,
            "Runtime package package.json is missing.");
        return NK_RUNTIME_PACKAGE_MISSING;
    }
    char current_identity_file_digest[65] = "";
    char current_identity_path[NK_MAX_PATH * 2];
    if (package_local_identity_file(user_data_root, normalized,
                                    current_identity_path) &&
        !package_hash_file(current_identity_path, current_identity_file_digest)) {
        current_identity_file_digest[0] = '\0';
    }
    if (source_iso_path && *source_iso_path) {
        if (!current_identity_file_digest[0]) {
            package_rebuild_reason(reason, reason_size,
                "Title input identity record is missing or unreadable; source media cannot be qualified.");
            return NK_RUNTIME_PACKAGE_STALE;
        }
        char *identity_text = NULL;
        size_t identity_length = 0;
        bool identity_exceeds_limit = false;
        char identity_error[320] = "";
        if (!package_read_json(current_identity_path, NK_MANIFEST_MAX_BYTES,
                               &identity_exceeds_limit, &identity_text,
                               &identity_length,
                               identity_error, sizeof(identity_error))) {
            package_rebuild_reason(reason, reason_size,
                identity_exceeds_limit
                    ? "Title input identity record exceeds the supported JSON size limit; "
                      "source media cannot be qualified."
                    : "Title input identity record is unreadable; source media cannot be qualified.");
            return NK_RUNTIME_PACKAGE_STALE;
        }
        JsonNode *current_identity = json_parse(identity_text, identity_length,
                                                identity_error, sizeof(identity_error));
        free(identity_text);
        if (!current_identity ||
            !package_validate_title_input_identity(current_identity,
                                                   identity_error,
                                                   sizeof(identity_error)) ||
            !package_validate_live_source_media(source_iso_path,
                                                current_identity,
                                                media_check,
                                                identity_error,
                                                sizeof(identity_error))) {
            package_rebuild_reason(reason, reason_size,
                identity_error[0] ? identity_error :
                "Source media could not be qualified; rebuild the package from the current inputs.");
            if (current_identity) json_free(current_identity);
            return NK_RUNTIME_PACKAGE_STALE;
        }
        json_free(current_identity);
    }
    if (!package_direct_file(package_root, "package.json", package_path,
                             sizeof(package_path))) {
        package_rebuild_reason(reason, reason_size, "Runtime package package.json is missing.");
        return NK_RUNTIME_PACKAGE_MISSING;
    }

    char *package_text = NULL;
    size_t package_length = 0;
    char parse_error[320] = "";
    if (!package_read_json(package_path, NK_MANIFEST_MAX_BYTES, NULL, &package_text,
                           &package_length, parse_error, sizeof(parse_error))) {
        package_rebuild_reason(reason, reason_size, parse_error);
        return NK_RUNTIME_PACKAGE_INCOMPATIBLE;
    }
    char package_digest[65];
    package_hash_bytes(package_text, package_length, package_digest);
    char status_identity_digest[65] = "";
    bool status_identity_valid = !package_base && !comparison && !is_experimental &&
        nk_title_manifest_aot_package_cache_identity_at_epoch(
            user_data_root, normalized, enhancement_package_id, title_id, false,
            selected_executable,
            current_disc_version, source_iso_path, player_abi_version,
            catalog_epoch,
            status_identity_digest);
    if (status_identity_valid &&
        package_validation_cache_get(package_root, normalized, title_id,
                                     current_identity_file_digest,
                                     current_disc_version,
                                     player_abi_version, catalog_epoch,
                                     status_identity_digest, package_digest,
                                     &resolved_info)) {
        free(package_text);
        if (out_info) *out_info = resolved_info;
        if (reason && reason_size) {
            snprintf(reason, reason_size,
                     "Runtime package is valid for %s.", normalized);
        }
        return NK_RUNTIME_PACKAGE_OK;
    }
    JsonNode *package = json_parse(package_text, package_length, parse_error, sizeof(parse_error));
    free(package_text);
    if (!package) {
        package_rebuild_reason(reason, reason_size, parse_error);
        return NK_RUNTIME_PACKAGE_INCOMPATIBLE;
    }

    const char *exe_relative = NULL;
    const char *exe_hash = NULL;
    const char *input_exe_hash = NULL;
    bool contract_ok = package_validate_contract(package, title_id, player_abi_version,
                                                  &exe_relative, &exe_hash,
                                                  &input_exe_hash, parse_error,
                                                  sizeof(parse_error));
    if (!contract_ok) {
        NkRuntimePackageStatus status = strstr(parse_error, "identity")
            ? NK_RUNTIME_PACKAGE_STALE : NK_RUNTIME_PACKAGE_INCOMPATIBLE;
        package_rebuild_reason(reason, reason_size, parse_error);
        json_free(package);
        return status;
    }
    if (!package_validate_variant(package, enhancement_package_id, &resolved_info, parse_error,
                                  sizeof(parse_error))) {
        package_rebuild_reason(reason, reason_size, parse_error);
        json_free(package);
        return NK_RUNTIME_PACKAGE_STALE;
    }
    {
        /* Validated by package_validate_contract when present. */
        const JsonNode *runtime = obj_get(package, "runtime");
        const JsonNode *source = obj_get(runtime, "source_commit");
        const char *version, *date;
        if (package_string(obj_get(runtime, "version"), &version) &&
            package_string(obj_get(runtime, "build_date"), &date)) {
            snprintf(resolved_info.runtime_version, sizeof(resolved_info.runtime_version), "%s", version);
            snprintf(resolved_info.runtime_build_date, sizeof(resolved_info.runtime_build_date), "%s", date);
        }
        const char *text = NULL;
        if (source) {
            if (package_string(obj_get(source, "commit"), &text)) {
                snprintf(resolved_info.runtime_source_commit,
                         sizeof(resolved_info.runtime_source_commit), "%s", text);
            }
            if (package_string(obj_get(source, "origin"), &text)) {
                snprintf(resolved_info.runtime_source_origin,
                         sizeof(resolved_info.runtime_source_origin), "%s", text);
            }
            if (package_string(obj_get(source, "reason"), &text)) {
                snprintf(resolved_info.runtime_source_reason,
                         sizeof(resolved_info.runtime_source_reason), "%s", text);
            }
        }
    }
    char package_identity_digest[65] = "";
    if (!package_validate_completion(package_root, package, obj_get(package, "cache"),
                                     package_digest, exe_relative, exe_hash,
                                     package_identity_digest, resolved_info.completion_digest,
                                     comparison ? &comparison->completion : NULL,
                                     parse_error, sizeof(parse_error))) {
        package_rebuild_reason(reason, reason_size, parse_error);
        json_free(package);
        return NK_RUNTIME_PACKAGE_STALE;
    }

    char validated_identity_file_digest[65] = "";
    if (!package_validate_current_identity(
            user_data_root, normalized, title_id, selected_executable,
            current_disc_version, enhanced,
            obj_get(package, "title_input_identity"),
            validated_identity_file_digest, parse_error, sizeof(parse_error)) ||
        strcmp(validated_identity_file_digest, current_identity_file_digest) != 0) {
        if (!parse_error[0]) snprintf(parse_error, sizeof(parse_error),
            "Title input identity changed during validation; rebuild the package from the current inputs.");
        package_rebuild_reason(reason, reason_size, parse_error);
        json_free(package);
        return NK_RUNTIME_PACKAGE_STALE;
    }

    if (is_experimental) {
        char profile_hash[65];
        char profile_error[320] = "";
        char manifest_path[NK_MAX_PATH * 2];
        /* Import copies only the listed artifacts, so in a staged reading an unlisted
           launch manifest is not there and the profile supplies the launch (#4498). */
        bool has_manifest = (!comparison || !comparison->staged ||
                             package_completion_has_path(obj_get(comparison->completion, "artifacts"),
                                                         "title-manifest.json")) &&
                            package_join_path(manifest_path, sizeof(manifest_path),
                                              package_root, "title-manifest.json") &&
                            !nk_platform_path_missing(manifest_path);
        if (has_manifest) {
            NkTitleEntrySnapshot snapshot = {0};
            bool valid = package_direct_file(package_root, "title-manifest.json",
                                               resolved_info.launch_manifest_path,
                                               sizeof(resolved_info.launch_manifest_path));
            snprintf(resolved_info.launch_manifest_sha256,
                     sizeof(resolved_info.launch_manifest_sha256), "%s",
                     obj_get(obj_get(obj_get(package, "inputs"), "manifest"), "sha256")->u.str_val);
            valid = valid && nk_title_manifest_read_package_title(
                &resolved_info, normalized, title_id, &snapshot,
                profile_error, sizeof(profile_error));
            valid = valid && package_entry_matches(
                        obj_get(obj_get(package, "executable"), "guest_entry"),
                        snapshot.entry.executable_entry) &&
                    package_entry_matches(obj_get(obj_get(package, "runtime"), "run_entry"),
                                          snapshot.entry.run_entry);
            nk_title_catalog_snapshot_release(&snapshot);
            if (!valid) {
                package_rebuild_reason(reason, reason_size, profile_error[0] ? profile_error :
                    "Packaged title manifest is missing or its launch entries differ from the package.");
                json_free(package);
                return NK_RUNTIME_PACKAGE_STALE;
            }
        } else if (!nk_title_manifest_read_experimental_profile(
                comparison ? comparison->profile_root : user_data_root,
                normalized, title_id, selected_executable,
                NULL, profile_hash, profile_error, sizeof(profile_error))) {
            package_rebuild_reason(reason, reason_size, profile_error);
            json_free(package);
            return NK_RUNTIME_PACKAGE_STALE;
        }
        if (!has_manifest && strcmp(input_exe_hash, profile_hash) != 0) {
            package_rebuild_reason(reason, reason_size,
                "Package executable input hash is stale for the experimental profile.");
            json_free(package);
            return NK_RUNTIME_PACKAGE_STALE;
        }
    }

    /* Resolved under the package root's own bound, so a path past the player's
       limit is reported as that below, not as a missing or escaping file. */
    char resolved_executable[NK_MAX_PATH * 2];
    if (!package_direct_file(package_root, exe_relative, resolved_executable,
                              sizeof(resolved_executable))) {
        package_rebuild_reason(reason, reason_size,
            "Package executable path is missing or escapes its package directory.");
        json_free(package);
        return NK_RUNTIME_PACKAGE_INCOMPATIBLE;
    }

    char image_relative[NK_MAX_PATH];
    const char *extension = strrchr(exe_relative, '.');
    size_t stem_length = extension && extension != exe_relative
        ? (size_t)(extension - exe_relative) : strlen(exe_relative);
    int image_name_length = snprintf(image_relative, sizeof(image_relative),
                                     "%.*s_image.bin", (int)stem_length, exe_relative);
    char resolved_image[NK_MAX_PATH * 2];
    if (image_name_length <= 0 || (size_t)image_name_length >= sizeof(image_relative) ||
        !package_direct_file(package_root, image_relative, resolved_image,
                             sizeof(resolved_image))) {
        package_rebuild_reason(reason, reason_size,
            "Package runtime image is missing or outside its package directory.");
        json_free(package);
        return NK_RUNTIME_PACKAGE_MISSING;
    }

    char report_path[NK_MAX_PATH * 2];
    char *report_text = NULL;
    size_t report_length = 0;
    bool report_exceeds_limit = false;
    bool report_found = package_direct_file(package_root, "build-report.json",
                                            report_path, sizeof(report_path));
    if (!report_found ||
        !package_read_json(report_path, NK_BUILD_REPORT_MAX_BYTES,
                           &report_exceeds_limit, &report_text, &report_length,
                           parse_error, sizeof(parse_error))) {
        if (report_exceeds_limit) {
            char report_error[128];
            snprintf(report_error, sizeof(report_error),
                     "Package build-report.json exceeds the %zu MiB build-report limit.",
                     (size_t)NK_BUILD_REPORT_MAX_BYTES / (1024u * 1024u));
            package_rebuild_reason(reason, reason_size, report_error);
            json_free(package);
            return NK_RUNTIME_PACKAGE_INCOMPATIBLE;
        }
        package_rebuild_reason(reason, reason_size, "Package build-report.json is missing or unreadable.");
        json_free(package);
        return NK_RUNTIME_PACKAGE_MISSING;
    }
    JsonNode *report = json_parse(report_text, report_length, parse_error, sizeof(parse_error));
    free(report_text);
    if (!report || !package_validate_build_report(
            report, title_id, obj_get(package, "inputs"), obj_get(package, "cache"),
            player_abi_version,
            parse_error, sizeof(parse_error))) {
        package_rebuild_reason(reason, reason_size,
            parse_error[0] ? parse_error : "Package build report is invalid.");
        if (report) json_free(report);
        json_free(package);
        return NK_RUNTIME_PACKAGE_STALE;
    }
    {
        const JsonNode *ad_hoc = obj_get(obj_get(report, "coverage"), "ad_hoc_play_import_count");
        resolved_info.ad_hoc_play = ad_hoc && ad_hoc->type == JSON_NUMBER &&
                                    ad_hoc->u.num.is_integer && ad_hoc->u.num.int_val > 0;
    }
    bool cacheable = strlen(package_root) < sizeof(resolved_info.package_root) &&
                     strlen(resolved_executable) < sizeof(resolved_info.executable_path) &&
                     strlen(resolved_image) < sizeof(resolved_info.image_path);
    if (out_info && !cacheable) {
        json_free(report);
        json_free(package);
        /* A rebuild writes the same paths again, so the card names what fixes it. */
        if (reason && reason_size) {
            snprintf(reason, reason_size,
                     "Package paths exceed the player path limit. A rebuild cannot fix this: "
                     "move the Nakagawa data folder to a shorter location.");
        }
        return NK_RUNTIME_PACKAGE_INCOMPATIBLE;
    }
    if (cacheable) {
        memcpy(resolved_info.package_root, package_root, strlen(package_root) + 1);
        memcpy(resolved_info.executable_path, resolved_executable,
               strlen(resolved_executable) + 1);
        memcpy(resolved_info.image_path, resolved_image, strlen(resolved_image) + 1);
        if (!package_base && !comparison && !is_experimental) {
            /* The publication point. A catalog clear/reload landing here must
               not be absorbed into the entry: the digest below is the one that
               gets published next to `catalog_epoch`, so it has to be computed
               at the snapshot epoch rather than re-sampling the catalog. The
               checkpoint is NULL in production. */
#if defined(NK_TITLE_MANIFEST_TEST_SEAMS)
            if (s_package_validation_checkpoint) {
                s_package_validation_checkpoint(s_package_validation_checkpoint_ctx);
            }
#endif
            char status_identity_digest[65] = "";
            if (nk_title_manifest_aot_package_cache_identity_at_epoch(
                    user_data_root, normalized, enhancement_package_id, title_id, false,
                    selected_executable, current_disc_version,
                    source_iso_path, player_abi_version, catalog_epoch,
                    status_identity_digest)) {
                package_validation_cache_put(
                    package_root, normalized, title_id,
                    validated_identity_file_digest, current_disc_version,
                    player_abi_version, catalog_epoch,
                    package_identity_digest, status_identity_digest, package_digest,
                    &resolved_info);
            }
        }
    }
    if (comparison) {
        comparison->package = package;
        comparison->report = report;
        memcpy(comparison->file_identity, package_identity_digest, 65);
        memcpy(comparison->input_identity, validated_identity_file_digest, 65);
    } else {
        json_free(report);
        json_free(package);
    }
    if (out_info) *out_info = resolved_info;
    if (reason && reason_size) snprintf(reason, reason_size, "Runtime package is valid for %s.", normalized);
    return NK_RUNTIME_PACKAGE_OK;
}

#if defined(NK_TITLE_MANIFEST_TEST_SEAMS)
bool (*nk_title_manifest_test_available_bytes)(const char *path, uint64_t *available);
int nk_title_manifest_test_import_write_error;
static bool package_import_available(const char *path, uint64_t *available) {
    return nk_title_manifest_test_available_bytes
        ? nk_title_manifest_test_available_bytes(path, available)
        : nk_platform_available_disk_bytes(path, available);
}
static bool package_import_write_fails(void) {
    if (nk_title_manifest_test_import_write_error == 0) return false;
    errno = nk_title_manifest_test_import_write_error;
    return true;
}
#else
static bool package_import_available(const char *path, uint64_t *available) {
    return nk_platform_available_disk_bytes(path, available);
}
static bool package_import_write_fails(void) { return false; }
#endif

/* Whether errno says that a write failed because the volume, or the user's share of it, is full. */
static bool package_import_volume_full(void) {
#if defined(EDQUOT)
    if (errno == EDQUOT) return true;
#endif
    return errno == ENOSPC;
}

/* Copy into a new, private staging tree. The package validator hashes the
 * copied bytes, so a concurrent edit to the inbox cannot change what Play uses.
 * On false `unreadable` holds `relative` when the file to copy is the problem; it is
 * empty when the copy could not be written, and errno then says why. */
static bool package_import_copy(const char *from, const char *to, const char *relative,
                                char unreadable[NK_MAX_PATH]) {
    char source[NK_MAX_PATH * 2], destination[NK_MAX_PATH * 2], parent[NK_MAX_PATH * 2];
    snprintf(unreadable, NK_MAX_PATH, "%s", relative);
    if (!package_direct_file(from, relative, source, sizeof(source))) return false;
    int64_t size = nk_platform_get_file_size(source);
    if (size < 0) return false;
    FILE *input = nk_platform_open_regular_file(source);
    if (!input) return false;
    const char *slash = strrchr(relative, '/');
    int written = slash ? snprintf(parent, sizeof(parent), "%s/%.*s", to, (int)(slash - relative), relative)
                        : snprintf(parent, sizeof(parent), "%s", to);
    errno = 0;
    FILE *output = written > 0 && (size_t)written < sizeof(parent) &&
                           package_join_path(destination, sizeof(destination), to, relative) &&
                           (!slash || nk_platform_mkdir_p_private(parent))
                       ? nk_platform_fopen_private(destination, "wbx") : NULL;
    bool read = true, wrote = output != NULL;
    uint8_t buffer[32768];
    while (read && wrote && size > 0) {
        size_t count = size < (int64_t)sizeof(buffer) ? (size_t)size : sizeof(buffer);
        read = !manifest_cancelled() && fread(buffer, 1, count, input) == count;
        wrote = read && !package_import_write_fails() && fwrite(buffer, 1, count, output) == count;
        size -= (int64_t)count;
    }
    if (read && wrote) read = fgetc(input) == EOF && !ferror(input);
    if (read && wrote) wrote = nk_platform_sync_file(output);
    int cause = errno;
    if (output && fclose(output) != 0 && read && wrote) {
        cause = errno;
        wrote = false;
    }
    fclose(input);
    if (read && wrote && !nk_platform_sync_dir(parent)) {
        cause = errno;
        wrote = false;
    }
    if (read) unreadable[0] = '\0';
    errno = cause;
    return read && wrote;
}

/* The parsed completion record of the package in `package`, or NULL. The caller frees it. */
static JsonNode *package_import_completion(const char *package) {
    char path[NK_MAX_PATH * 2], error[128];
    char *text = NULL;
    size_t length = 0;
    /* No reason is asked for: nothing here shows one, and the callers name the record. */
    if (!package_direct_file(package, NK_AOT_COMPLETION_MANIFEST, path, sizeof(path)) ||
        !package_read_json(path, 1024u * 1024u, NULL, &text, &length, NULL, 0))
        return NULL;
    JsonNode *manifest = json_parse(text, length, error, sizeof(error));
    free(text);
    return manifest;
}

static bool package_import_artifacts(const char *source, const char *destination,
                                     char unreadable[NK_MAX_PATH]) {
    unreadable[0] = '\0';
    if (!nk_platform_mkdir_p_private(destination) ||
        !package_import_copy(source, destination, NK_AOT_COMPLETION_MANIFEST, unreadable))
        return false;
    JsonNode *manifest = package_import_completion(destination);
    const JsonNode *artifacts = manifest ? obj_get(manifest, "artifacts") : NULL;
    bool ok = artifacts && artifacts->type == JSON_ARRAY && artifacts->u.arr.count != 0;
    if (!ok) snprintf(unreadable, NK_MAX_PATH, "%s", NK_AOT_COMPLETION_MANIFEST);
    for (size_t i = 0; ok && i < artifacts->u.arr.count; i++) {
        const char *relative = NULL;
        ok = package_string(obj_get(artifacts->u.arr.items[i], "path"), &relative) &&
             is_valid_artifact_path(relative);
        /* A list with a name no package may use is itself what cannot be read. */
        if (!ok) snprintf(unreadable, NK_MAX_PATH, "%s", NK_AOT_COMPLETION_MANIFEST);
        else ok = package_import_copy(source, destination, relative, unreadable);
    }
    const int cause = errno;
    if (manifest) json_free(manifest);
    errno = cause;
    return ok && nk_platform_sync_dir(destination);
}

static void package_import_add_size(const char *root, const char *relative, uint64_t *total) {
    char path[NK_MAX_PATH * 2];
    if (!package_direct_file(root, relative, path, sizeof(path))) return;
    int64_t size = nk_platform_get_file_size(path);
    if (size > 0) *total = (uint64_t)size > UINT64_MAX - *total ? UINT64_MAX : *total + (uint64_t)size;
}

/* False only when the volume of `user_data_root` is known to have less room than the files
 * Import copies: the package's listed files, its records and, for an experimental game, the
 * profile. A file that is missing counts nothing, because the copy names it; free space that
 * cannot be read decides nothing, because a full volume then fails the copy itself. */
static bool package_import_fits(const char *source, const char *inbox, const char *identity,
                                const char *user_data_root, const char *profile) {
    uint64_t needed = 0u, available = 0u;
    if (!package_import_available(user_data_root, &available)) return true;
    package_import_add_size(source, NK_AOT_COMPLETION_MANIFEST, &needed);
    package_import_add_size(inbox, identity, &needed);
    if (profile) package_import_add_size(user_data_root, profile, &needed);
    JsonNode *manifest = package_import_completion(source);
    const JsonNode *artifacts = manifest ? obj_get(manifest, "artifacts") : NULL;
    for (size_t i = 0; artifacts && artifacts->type == JSON_ARRAY && i < artifacts->u.arr.count; i++) {
        const char *relative = NULL;
        if (package_string(obj_get(artifacts->u.arr.items[i], "path"), &relative))
            package_import_add_size(source, relative, &needed);
    }
    if (manifest) json_free(manifest);
    return needed <= available;
}

static bool package_import_is_arm64_library(const char *path) {
    static const unsigned char magic[] = {0x7f, 'E', 'L', 'F', 2, 1, 1};
    const char *extension = strrchr(path, '.');
    if (!extension || strcmp(extension, ".so") != 0) return false;
    FILE *file = nk_platform_open_regular_file(path);
    if (!file) return false;
    unsigned char header[64];
    bool ok = fread(header, 1, sizeof(header), file) == sizeof(header) &&
              memcmp(header, magic, sizeof(magic)) == 0 &&
              header[16] == 3 && header[17] == 0 && /* ET_DYN */
              header[18] == 183 && header[19] == 0; /* EM_AARCH64 */
    fclose(file);
    return ok;
}

/* Completion covers what was copied. The input identity also names the guest
 * modules the runtime needs, so an omitted module must fail the import even
 * when every listed completion artifact is intact. */
static bool package_import_modules_match(const char *package, const char *identity_path,
                                         const JsonNode *artifacts,
                                         char *reason, size_t reason_size) {
    char error[128] = "";
    char *text = NULL;
    size_t length = 0;
    if (!package_read_json(identity_path, NK_MANIFEST_MAX_BYTES, NULL, &text, &length,
                           error, sizeof(error))) return false;
    JsonNode *identity = json_parse(text, length, error, sizeof(error));
    free(text);
    if (!identity) return false;
    const JsonNode *modules = obj_get(identity, "modules");
    bool ok = modules && modules->type == JSON_ARRAY;
    for (size_t i = 0; ok && i < modules->u.arr.count; i++) {
        const JsonNode *module = modules->u.arr.items[i];
        const char *name = NULL, *expected = NULL;
        char relative[NK_MAX_PATH], path[NK_MAX_PATH * 2], actual[65];
        ok = package_string(obj_get(module, "name"), &name) &&
             is_valid_relative_path(name, false) && !strchr(name, '/') &&
             package_sha256(obj_get(module, "sha256"), &expected);
        if (ok) {
            int written = snprintf(relative, sizeof(relative), "modules/%s", name);
            ok = written > 0 && (size_t)written < sizeof(relative) &&
                 (!artifacts || package_completion_has_path(artifacts, relative)) &&
                 package_direct_file(package, relative, path, sizeof(path)) &&
                 package_hash_file(path, actual) && strcmp(actual, expected) == 0;
        }
        if (!ok && reason && reason_size) snprintf(reason, reason_size,
            "The packaged guest module is missing or differs from its input: modules/%.200s.",
            name ? name : "(unknown)");
    }
    json_free(identity);
    return ok;
}

typedef enum {
    PACKAGE_IMPORT_OK = 0,
    PACKAGE_IMPORT_INVALID,
    PACKAGE_IMPORT_IDENTITY_CONFLICT
} PackageImportCheck;

/* THE RULE for the library's identity record (#5902),
 * title-input-identities/<DISC>/title-input-identity.json under the user data root.
 * Written by a build on the PC (write_local_title_input_identity in
 * tools/nk_core/package_cache.py) and by Import here. Read to check a package against the
 * disc it was built from: by the launch validator and the inbox comparison in this file, and by
 * tools/nk_cli.py, tools/nk_doctor_checks.py and tools/nk_core/iso_inspect.py on the PC. Each of
 * them finds it by the disc ID, so one record serves packages/<DISC> and every
 * packages/<DISC>-enhanced-<variant>, whichever library entry they are used by. An Android
 * export and a staged import carry a record of their own and never read this one.
 *
 * So the record is needed while packages/ holds a folder of the disc. Remove from library
 * deletes it after the last one (nk_title_manifest_remove_unused_identity), and Import may
 * replace one that an older version left behind. Until packages/ was read to its end and
 * holds none, the record counts as needed: it stays, and a different one is refused. */
typedef struct {
    const char *disc;
    bool found;
} PackageDiscScan;

/* An entry of any kind named <DISC> or <DISC>-enhanced-..., in either case, counts. */
static bool package_disc_scan_name(const char *name, void *ctx) {
    PackageDiscScan *scan = (PackageDiscScan *)ctx;
    char head[10];
    size_t length = strlen(scan->disc);
    if (strlen(name) < length) return true;
    snprintf(head, sizeof(head), "%.9s", name);
    if (nk_ascii_casecmp(head, scan->disc) != 0) return true;
    if (name[length] == '\0') {
        scan->found = true;
    } else {
        char mark[sizeof("-enhanced-")];
        snprintf(mark, sizeof(mark), "%.10s", name + length);
        scan->found = nk_ascii_casecmp(mark, "-enhanced-") == 0;
    }
    return !scan->found;
}

static bool package_disc_scan_entry(const char *name, bool is_dir, void *ctx) {
    (void)is_dir;
    return package_disc_scan_name(name, ctx);
}

/* True only when no package of the disc is installed and all of packages/ could be read. */
static bool package_disc_has_none(const char *root, const char *disc) {
    char packages[NK_MAX_PATH * 2];
    PackageDiscScan scan = {disc, false};
    if (!package_join_path(packages, sizeof(packages), root, "packages")) return false;
    if (nk_platform_path_missing(packages)) return true;
    return nk_platform_list_dir_report_skipped(packages, package_disc_scan_entry,
                                               package_disc_scan_name, &scan) && !scan.found;
}

/* The record's own folder and file, reached through no link: MISSING when a folder on the way
 * is, OTHER when one is a link or no folder, UNKNOWN when that can't be told. */
static NkEntryKind package_identity_entry(const char *root, const char *disc,
                                          char parent[NK_MAX_PATH * 2],
                                          char file[NK_MAX_PATH * 2]) {
    char identities[NK_MAX_PATH * 2];
    uint64_t size;
    if (!package_join_path(identities, sizeof(identities), root, "title-input-identities") ||
        !package_join_path(parent, NK_MAX_PATH * 2, identities, disc) ||
        !package_join_path(file, NK_MAX_PATH * 2, parent, "title-input-identity.json"))
        return NK_ENTRY_UNKNOWN;
    const char *const folders[] = {identities, parent};
    for (size_t i = 0; i < 2u; ++i) {
        NkEntryKind kind = nk_platform_inspect_entry(folders[i], &size);
        if (kind == NK_ENTRY_FILE) return NK_ENTRY_OTHER;
        if (kind != NK_ENTRY_DIRECTORY) return kind;
    }
    return nk_platform_inspect_entry(file, &size);
}

bool nk_title_manifest_remove_unused_identity(const char *user_data_root, const char *disc_id) {
    char disc[10], parent[NK_MAX_PATH * 2], file[NK_MAX_PATH * 2];
    if (!nk_manifest_normalize_disc_id(disc_id, disc)) return true;
    NkEntryKind kind = package_identity_entry(user_data_root, disc, parent, file);
    if (kind == NK_ENTRY_UNKNOWN) return false;
    if (kind != NK_ENTRY_FILE) return true;
    if (!package_disc_has_none(user_data_root, disc)) return true;
    /* A plain file, established above. Deleted as Remove deletes a package's files, so a
     * read-only one goes on Windows too. */
    if (!nk_platform_remove_tree(file, NULL)) return false;
    /* Only an empty folder goes: anything else in it is not this record. */
    (void)nk_platform_remove_empty_dir(parent);
    return true;
}

/* Whether Import may put its record in the place of the library's different one. */
static bool package_identity_replaceable(const char *root, const char *disc) {
    char parent[NK_MAX_PATH * 2], file[NK_MAX_PATH * 2];
    return package_identity_entry(root, disc, parent, file) == NK_ENTRY_FILE &&
           package_disc_has_none(root, disc);
}

/* What Import accepts, read-only and in one place: the package and identity under
 * source_root (Import's private staging copy, or the inbox for the title page's
 * notice), and the library's identity record under user_data_root, which Import
 * replaces only when no installed package needs it (package_import_install_identity). */
static PackageImportCheck package_import_check(
    const char *source_root, const char *user_data_root, const char *disc,
    const NkGameEntry *game, NkAndroidDeclarationCheck check_declaration,
    const char *title_id, bool is_experimental, const char *selected_executable,
    const char *disc_version, const char *iso_path, uint32_t player_abi_version,
    NkSourceMediaCheck media_check, NkRuntimePackageInfo *info,
    PackageComparisonSnapshot *snapshot, char *reason, size_t reason_size) {
    char identity[NK_MAX_PATH * 2], relative[80], existing[NK_MAX_PATH * 2];
    char expected[65], actual[65];
    reason[0] = '\0';
    const char *variant = game ? game->enhancement_package_id : NULL;
    if (validate_aot_package_with(source_root, disc, variant, title_id, is_experimental,
            selected_executable, disc_version, iso_path, player_abi_version, media_check,
            info, snapshot, reason, reason_size) != NK_RUNTIME_PACKAGE_OK) {
        return PACKAGE_IMPORT_INVALID;
    }
    if (variant && variant[0]) {
        const char *problem = check_declaration(user_data_root, game, info);
        if (problem) {
            snprintf(reason, reason_size, "%s", problem);
            return PACKAGE_IMPORT_INVALID;
        }
    }
    if (!package_import_is_arm64_library(info->executable_path)) {
        snprintf(reason, reason_size,
                 "The inbox package does not contain an arm64 Android shared library.");
        return PACKAGE_IMPORT_INVALID;
    }
    reason[0] = '\0';
    if (!package_local_identity_file(source_root, disc, identity) ||
        !package_import_modules_match(info->package_root, identity,
            snapshot ? obj_get(snapshot->completion, "artifacts") : NULL, reason, reason_size)) {
        if (!reason[0]) snprintf(reason, reason_size,
            "The imported title input identity could not be read to verify its guest modules.");
        return PACKAGE_IMPORT_INVALID;
    }
    snprintf(relative, sizeof(relative), "title-input-identities/%s/title-input-identity.json", disc);
    if (!package_join_path(existing, sizeof(existing), user_data_root, relative) ||
        (!nk_platform_path_missing(existing) &&
         (!package_local_identity_file(user_data_root, disc, existing) ||
          !package_hash_file(identity, expected) || !package_hash_file(existing, actual) ||
          (strcmp(expected, actual) != 0 && !package_identity_replaceable(user_data_root, disc))))) {
        snprintf(reason, reason_size,
                 "The inbox identity could not be installed or conflicts with the library identity.");
        return PACKAGE_IMPORT_IDENTITY_CONFLICT;
    }
    return PACKAGE_IMPORT_OK;
}

static bool package_comparison_still_current(const PackageComparisonSnapshot *snapshot,
                                             const char *root, const char *disc,
                                             const NkRuntimePackageInfo *info) {
    char path[NK_MAX_PATH * 2], digest[65], completion_digest[65];
    return package_local_identity_file(root, disc, path) &&
           package_hash_file(path, digest) && strcmp(digest, snapshot->input_identity) == 0 &&
           package_completion_identity(info->package_root, digest, completion_digest) &&
           strcmp(digest, snapshot->file_identity) == 0 &&
           strcmp(completion_digest, info->completion_digest) == 0;
}

static bool package_comparison_equal(const PackageComparisonSnapshot *a,
                                     const PackageComparisonSnapshot *b) {
    if (!json_nodes_equal(a->package, b->package) || !json_nodes_equal(a->report, b->report))
        return false;
    const JsonNode *left = obj_get(a->completion, "artifacts");
    const JsonNode *right = obj_get(b->completion, "artifacts");
    if (left->u.arr.count != right->u.arr.count) return false;
    for (size_t i = 0; i < left->u.arr.count; ++i) {
        const JsonNode *record = left->u.arr.items[i];
        const char *path = obj_get(record, "path")->u.str_val;
        /* These JSON files were compared as parsed content above. For everything
         * else compare the verified artifact hashes, independent of list order. */
        bool parsed = strcmp(path, "package.json") == 0 || strcmp(path, "build-report.json") == 0;
        bool matched = false;
        for (size_t j = 0; j < right->u.arr.count; ++j) {
            if (strcmp(path, obj_get(right->u.arr.items[j], "path")->u.str_val) == 0) {
                matched = parsed || json_nodes_equal(record, right->u.arr.items[j]);
                break;
            }
        }
        if (!matched) return false;
    }
    return true;
}

/* The metadata of one tree's listed artifacts and completion record, and its identity
 * record's bytes; false while any of them is missing or unreadable. A record over the
 * JSON limit, which every check refuses, is named by its metadata and never read. */
static bool android_inbox_tree_stamp(const char *base, const char *disc, char out[65]) {
    static const uint8_t oversized[] = "oversized";
    char package[NK_MAX_PATH * 2], relative[32], identity[NK_MAX_PATH * 2];
    char files[65], manifest[65], identity_hash[65];
    PackageFileIdentity identity_file;
    snprintf(relative, sizeof(relative), "packages/%s", disc);
    if (!package_join_path(package, sizeof(package), base, relative) ||
        !package_completion_identity(package, files, manifest) ||
        !package_local_identity_file(base, disc, identity) ||
        !package_file_identity(identity, &identity_file)) return false;
    bool too_big = identity_file.size > NK_MANIFEST_MAX_BYTES;
    if (!too_big && !package_hash_file(identity, identity_hash)) return false;
    NkSha256 ctx;
    nk_sha256_init(&ctx);
    nk_sha256_update(&ctx, (const uint8_t *)files, 64);
    nk_sha256_update(&ctx, (const uint8_t *)manifest, 64);
    if (too_big) {
        nk_sha256_update(&ctx, oversized, sizeof(oversized));
        package_identity_update_file(&ctx, "identity", &identity_file);
    } else {
        nk_sha256_update(&ctx, (const uint8_t *)identity_hash, 64);
    }
    package_identity_finish(&ctx, out);
    return true;
}

/* A library record both checks read, relative to its root: 0 the disc's identity
 * record, 1 an experimental game's profile. */
static void android_library_record(const char *disc, int record, char *out, size_t size) {
    if (record == 0)
        snprintf(out, size, "title-input-identities/%s/title-input-identity.json", disc);
    else
        snprintf(out, size, "experimental/%s/profile.json", disc);
}

/* The installed side's metadata, whole or damaged: a missing or unreadable file is named
 * as missing rather than failing, so a damaged installed build still has a stamp to reuse
 * a result by, and a file that changes, goes or comes back still gives a new stamp. */
static void android_installed_stamp(const char *base, const char *disc, const char *package,
                                     NkSha256 *ctx) {
    static const uint8_t missing[] = "missing";
    char relative[96], path[NK_MAX_PATH * 2], error[128];
    char *text = NULL;
    size_t length = 0;
    PackageFileIdentity identity;
    JsonNode *manifest = NULL;
    if (package_direct_file(package, NK_AOT_COMPLETION_MANIFEST, path, sizeof(path)) &&
        package_file_identity(path, &identity) &&
        package_read_json(path, 1024u * 1024u, NULL, &text, &length, error, sizeof(error))) {
        package_identity_update_file(ctx, NK_AOT_COMPLETION_MANIFEST, &identity);
        nk_sha256_update(ctx, (const uint8_t *)text, length);
        manifest = json_parse(text, length, error, sizeof(error));
        free(text);
    } else {
        nk_sha256_update(ctx, missing, sizeof(missing));
    }
    const JsonNode *artifacts = manifest ? obj_get(manifest, "artifacts") : NULL;
    for (size_t i = 0; artifacts && artifacts->type == JSON_ARRAY && i < artifacts->u.arr.count; ++i) {
        const char *name = NULL;
        if (package_string(obj_get(artifacts->u.arr.items[i], "path"), &name) &&
            is_valid_artifact_path(name) &&
            package_direct_file(package, name, path, sizeof(path)) &&
            package_file_identity(path, &identity)) {
            package_identity_update_file(ctx, name, &identity);
        } else {
            nk_sha256_update(ctx, missing, sizeof(missing));
            package_identity_update_u64(ctx, i);
        }
    }
    if (manifest) json_free(manifest);
    /* The library's own records, which both checks read: its identity record and an
       experimental game's profile, which supplies the launch where no manifest does. */
    for (int record = 0; record < 2; ++record) {
        android_library_record(disc, record, relative, sizeof(relative));
        if (package_direct_file(base, relative, path, sizeof(path)) &&
            package_file_identity(path, &identity))
            package_identity_update_file(ctx, relative, &identity);
        else
            nk_sha256_update(ctx, missing, sizeof(missing));
    }
}

/* True when a file the decision reads is there but cannot be opened. A locked or denied
 * file says nothing about either build, so nothing read past it is final. It is opened
 * as Import's copy opens it: a link, folder, device or FIFO is refused without waiting
 * on it. A missing or escaping file is not "unreadable": the checks themselves decide
 * it (#4498 round 4 M3). */
static bool android_inbox_file_unreadable(const char *base, const char *relative) {
    char path[NK_MAX_PATH * 2];
    if (!package_direct_file(base, relative, path, sizeof(path))) return false;
    FILE *file = nk_platform_open_regular_file(path);
    if (!file) return true;
    fclose(file);
    return false;
}

#if defined(NK_TITLE_MANIFEST_TEST_SEAMS)
bool (*nk_title_manifest_test_folder_denied)(const char *folder);
#endif

/* True when the system won't say what `folder` holds under `name`: the folder, or one above
 * it, can't be searched. A name that is not there, or is there, is an answer. */
static bool android_inbox_folder_denied(const char *folder, const char *name) {
    char path[NK_MAX_PATH * 2];
    uint64_t size;
#if defined(NK_TITLE_MANIFEST_TEST_SEAMS)
    if (nk_title_manifest_test_folder_denied && nk_title_manifest_test_folder_denied(folder))
        return true;
#endif
    return package_join_path(path, sizeof(path), folder, name) &&
           nk_platform_inspect_entry(path, &size) == NK_ENTRY_UNKNOWN;
}

/* The files of one side that the decision reads, and no other: the package's completion
 * record and the files it lists, and the side's identity record. The inbox is read as
 * Import stages it, so a file its record does not list is never looked at. The installed
 * side of an experimental game also reads its launch manifest when present, and the
 * library's profile (both are read by its launch validator whether listed or not). */
static bool android_inbox_side_unreadable(const char *base, const char *disc, const char *package,
                                          bool installed, bool is_experimental) {
    char relative[96], path[NK_MAX_PATH * 2], error[128];
    char *text = NULL;
    size_t length = 0;
    android_library_record(disc, 0, relative, sizeof(relative));
    bool unreadable = android_inbox_file_unreadable(package, NK_AOT_COMPLETION_MANIFEST) ||
                      android_inbox_file_unreadable(base, relative);
    if (!unreadable && installed && is_experimental) {
        android_library_record(disc, 1, relative, sizeof(relative));
        unreadable = android_inbox_file_unreadable(package, "title-manifest.json") ||
                     android_inbox_file_unreadable(base, relative);
    }
    JsonNode *manifest = NULL;
    if (!unreadable &&
        package_direct_file(package, NK_AOT_COMPLETION_MANIFEST, path, sizeof(path)) &&
        package_read_json(path, 1024u * 1024u, NULL, &text, &length, error, sizeof(error))) {
        manifest = json_parse(text, length, error, sizeof(error));
        free(text);
    }
    const JsonNode *artifacts = manifest ? obj_get(manifest, "artifacts") : NULL;
    for (size_t i = 0; !unreadable && artifacts && artifacts->type == JSON_ARRAY &&
                       i < artifacts->u.arr.count; ++i) {
        const char *name = NULL;
        unreadable = package_string(obj_get(artifacts->u.arr.items[i], "path"), &name) &&
                     android_inbox_file_unreadable(package, name);
    }
    if (manifest) json_free(manifest);
    return unreadable;
}

static bool android_inbox_inputs_unreadable(const char *inbox, const char *root,
                                            char paths[2][NK_MAX_PATH * 2], const char *disc, const char *iso_path,
                                            bool is_experimental) {
    bool image_unreadable = false;
    if (nk_platform_file_exists(iso_path)) {
        FILE *image = nk_platform_open_regular_file(iso_path);
        image_unreadable = image == NULL;
        if (image) fclose(image);
    }
    return image_unreadable ||
           android_inbox_side_unreadable(root, disc, paths[0], true, is_experimental) ||
           android_inbox_side_unreadable(inbox, disc, paths[1], false, is_experimental);
}

/* Everything a result depends on, by metadata (the inbox identity record by its bytes):
 * the inbox tree, the installed side whole or damaged, the library's records and the
 * disc image. False while the inbox tree is incomplete; `image_ok` is false when the
 * image's metadata could not be read, and such a stamp is never reused. */
static bool android_inbox_stamp(const char *inbox, const char *root, const char *disc,
                                const char *installed,
                                const char *iso_path, char inbox_stamp[65], bool *image_ok,
                                char out[65]) {
    PackageFileIdentity image;
    NkSha256 ctx;
    if (!android_inbox_tree_stamp(inbox, disc, inbox_stamp)) return false;
    /* Metadata names a state to reuse a result for, as the validation cache's key
     * does; it never decides whether the two builds are the same. */
    nk_sha256_init(&ctx);
    nk_sha256_update(&ctx, (const uint8_t *)inbox_stamp, 64);
    nk_sha256_update(&ctx, (const uint8_t *)installed, strlen(installed) + 1u);
    android_installed_stamp(root, disc, installed, &ctx);
    nk_sha256_update(&ctx, (const uint8_t *)iso_path, strlen(iso_path) + 1u);
    *image_ok = package_file_identity(iso_path, &image);
    if (*image_ok) package_identity_update_file(&ctx, "image", &image);
    package_identity_finish(&ctx, out);
    return true;
}

/* Whether the installed package, which failed its checks, lists the inbox's build: the
 * same artifacts by path and digest, with package.json and build-report.json equal as
 * parsed content where their bytes differ. A list that cannot be read or is not a valid
 * list proves nothing either way (#4498 round 4 M2). */
typedef enum {
    ANDROID_INSTALLED_LISTS_SAME = 0,
    ANDROID_INSTALLED_LISTS_OTHER,
    ANDROID_INSTALLED_LISTS_UNREAD
} AndroidInstalledList;

/* 1 equal, 0 different, -1 the installed file could not be read as JSON. */
static int android_installed_json_equal(const char *package, const char *name,
                                        size_t limit, const JsonNode *expected) {
    char path[NK_MAX_PATH * 2], error[128];
    char *text = NULL;
    size_t length = 0;
    if (!expected || !package_direct_file(package, name, path, sizeof(path)) ||
        !package_read_json(path, limit, NULL, &text, &length, error, sizeof(error))) return -1;
    JsonNode *actual = json_parse(text, length, error, sizeof(error));
    free(text);
    if (!actual) return -1;
    int equal = json_nodes_equal(actual, expected) ? 1 : 0;
    json_free(actual);
    return equal;
}

static AndroidInstalledList android_installed_lists_build(
    const char *package, const PackageComparisonSnapshot *inbox) {
    char path[NK_MAX_PATH * 2], error[128];
    char *text = NULL;
    size_t length = 0;
    if (!package_direct_file(package, NK_AOT_COMPLETION_MANIFEST, path, sizeof(path)) ||
        !package_read_json(path, 1024u * 1024u, NULL, &text, &length, error, sizeof(error)))
        return ANDROID_INSTALLED_LISTS_UNREAD;
    JsonNode *completion = json_parse(text, length, error, sizeof(error));
    free(text);
    const JsonNode *mine = completion ? obj_get(completion, "artifacts") : NULL;
    const JsonNode *theirs = obj_get(inbox->completion, "artifacts");
    AndroidInstalledList list = mine && mine->type == JSON_ARRAY && mine->u.arr.count != 0 &&
                                theirs ? ANDROID_INSTALLED_LISTS_SAME
                                       : ANDROID_INSTALLED_LISTS_UNREAD;
    for (size_t j = 0; list == ANDROID_INSTALLED_LISTS_SAME && j < mine->u.arr.count; ++j) {
        const char *name = NULL;
        if (!package_string(obj_get(mine->u.arr.items[j], "path"), &name) ||
            !is_valid_artifact_path(name)) list = ANDROID_INSTALLED_LISTS_UNREAD;
    }
    if (list == ANDROID_INSTALLED_LISTS_SAME && mine->u.arr.count != theirs->u.arr.count)
        list = ANDROID_INSTALLED_LISTS_OTHER;
    for (size_t i = 0; list == ANDROID_INSTALLED_LISTS_SAME && i < theirs->u.arr.count; ++i) {
        const JsonNode *record = theirs->u.arr.items[i];
        const char *name = obj_get(record, "path")->u.str_val; /* checked by validation */
        const JsonNode *match = NULL;
        for (size_t j = 0; j < mine->u.arr.count && !match; ++j) {
            if (strcmp(obj_get(mine->u.arr.items[j], "path")->u.str_val, name) == 0)
                match = mine->u.arr.items[j];
        }
        if (!match) {
            list = ANDROID_INSTALLED_LISTS_OTHER;
        } else if (!json_nodes_equal(record, match)) {
            bool is_package = strcmp(name, "package.json") == 0;
            if (!is_package && strcmp(name, "build-report.json") != 0) {
                list = ANDROID_INSTALLED_LISTS_OTHER;
            } else {
                int equal = android_installed_json_equal(package, name,
                    is_package ? (size_t)NK_MANIFEST_MAX_BYTES : (size_t)NK_BUILD_REPORT_MAX_BYTES,
                    is_package ? inbox->package : inbox->report);
                if (equal < 0) list = ANDROID_INSTALLED_LISTS_UNREAD;
                else if (equal == 0) list = ANDROID_INSTALLED_LISTS_OTHER;
            }
        }
    }
    if (completion) json_free(completion);
    return list;
}

/* A result that holds for as long as its stamp does. An UNKNOWN for a read that failed
 * or a file that changed is looked at again on every check. */
static bool android_inbox_result_final(const NkAndroidInboxReport *report) {
    return report->result == NK_ANDROID_INBOX_SAME || report->result == NK_ANDROID_INBOX_DIFFERENT ||
           report->result == NK_ANDROID_INBOX_BLOCKED || report->result == NK_ANDROID_INBOX_UNUSABLE ||
           (report->result == NK_ANDROID_INBOX_UNKNOWN && report->doubt != NK_ANDROID_INBOX_DOUBT_READ);
}

/* The import record (#4942): imported-packages/<DISC>.json in the library's root holds the
 * completion record digest of the package Import last installed for the disc (schema_version 1;
 * another version names none). The title page
 * reads it to tell an inbox copy this app already imported, and has since replaced, from a
 * build it has not seen. It only names a build: no check or launch reads it, and a record
 * that is missing or cannot be read names none. Remove from library deletes it with the
 * package (player_app_plan_game_removal). */
#define ANDROID_IMPORT_RECORDS "imported-packages"
/* The unpack record (#4577), in the same form: unpacked-packages/<DISC>.json in the inbox names
 * the copy this app unpacked there from an exported file (nk_title_manifest_unpack_android_file).
 * Import removes only such a copy; one a person put there has no record, or one that names
 * another build, and stays. */
#define ANDROID_UNPACK_RECORDS "unpacked-packages"

static bool android_record_path(const char *root, const char *folder, const char *disc,
                                const char *suffix, char *out, size_t size) {
    char relative[64 + NK_MAX_ENHANCEMENT_PACKAGE_ID];
    int written = snprintf(relative, sizeof(relative), "%s/%s.json%s", folder, disc, suffix);
    return written > 0 && (size_t)written < sizeof(relative) &&
           package_join_path(out, size, root, relative);
}

static bool android_record_write(const char *root, const char *records, const char *disc,
                                 const char *digest) {
    char folder[NK_MAX_PATH * 2], path[NK_MAX_PATH * 2], temporary[NK_MAX_PATH * 2];
    if (!package_join_path(folder, sizeof(folder), root, records) ||
        !nk_platform_mkdir_p_private(folder) || !package_path_is_within(root, folder) ||
        !android_record_path(root, records, disc, "", path, sizeof(path)) ||
        !android_record_path(root, records, disc, ".tmp", temporary, sizeof(temporary)))
        return false;
    FILE *out = nk_platform_fopen_private(temporary, "wb");
    if (!out) return false;
    bool ok = fprintf(out, "{\"schema_version\":1,\"completion_sha256\":\"%s\"}\n", digest) > 0 &&
              nk_platform_sync_file(out);
    ok = fclose(out) == 0 && ok;
    ok = ok && nk_rename_utf8(temporary, path) == 0 && nk_platform_sync_dir(folder);
    if (!ok && !nk_platform_path_missing(temporary)) (void)nk_remove_utf8(temporary);
    return ok;
}

static bool android_record_names(const char *root, const char *records, const char *disc,
                                 const char *digest) {
    char path[NK_MAX_PATH * 2], error[128];
    char *text = NULL;
    size_t length = 0;
    const char *recorded = NULL;
    if (!android_record_path(root, records, disc, "", path, sizeof(path)) ||
        nk_platform_path_missing(path) ||
        !package_read_json(path, 4096u, NULL, &text, &length, error, sizeof(error))) return false;
    JsonNode *record = json_parse(text, length, error, sizeof(error));
    free(text);
    bool names = record && package_number(obj_get(record, "schema_version"), 1) &&
                 package_sha256(obj_get(record, "completion_sha256"), &recorded) &&
                 strcmp(recorded, digest) == 0;
    if (record) json_free(record);
    return names;
}

NkAndroidInboxComparison nk_title_manifest_compare_android_package(
    const char *inbox, const char *root, const NkGameEntry *game, uint32_t player_abi_version,
    NkAndroidDeclarationCheck check_declaration,
    bool (*cancel)(void *user), void (*rechecking)(void *user), void *cancel_user,
    const NkAndroidInboxReport *previous, NkAndroidInboxReport *out) {
    char disc[10], relative[32 + NK_MAX_ENHANCEMENT_PACKAGE_ID], paths[2][NK_MAX_PATH * 2];
    char name[32 + NK_MAX_ENHANCEMENT_PACKAGE_ID];
    const char *variant = game->enhancement_package_id;
    const char *iso_path = game->iso_path;
    bool is_experimental = game->is_experimental;
    char inbox_before[65], inbox_after[65], stamp_after[65], reason[1024];
    char files[65], inbox_completion[65] = "";
    bool image_after = false;
    NkAndroidInboxComparison result;
    NkAndroidInboxDoubt doubt = NK_ANDROID_INBOX_DOUBT_READ;
    bool unreadable = false;
    const char *roots[] = {root, inbox};
    memset(out, 0, sizeof(*out));
    if (!check_declaration || !nk_manifest_normalize_disc_id(game->disc_id, disc) ||
        !nk_title_manifest_package_dir_name(disc, variant, name, sizeof(name))) return out->result;
    for (size_t i = 0; i < 2; ++i) {
        if (!package_variant_relative(disc, i ? NULL : variant, relative, sizeof(relative)))
            return out->result;
        if (!package_join_path(paths[i], sizeof(paths[i]), roots[i], relative) ||
            nk_platform_path_missing(paths[i])) return out->result;
    }
    /* A folder that can't be read shows no build, so it is not one still arriving (#5902). A
       file in a folder that can be read is judged below. */
    if (android_inbox_folder_denied(inbox, relative) ||
        android_inbox_folder_denied(paths[1], NK_AOT_COMPLETION_MANIFEST)) {
        out->result = NK_ANDROID_INBOX_UNREADABLE;
        return out->result;
    }
    /* What a stopped removal left is no build to compare with: Import takes its place (#5924). */
    if (nk_title_manifest_no_variant(root, disc, variant)) return out->result;
    PackageComparisonSnapshot snapshots[2] = {0};
    NkRuntimePackageInfo packages[2];
    PackageImportCheck check;
    s_thread_cancel_check = cancel;
    s_thread_cancel_user = cancel_user;
    snapshots[0].profile_root = snapshots[1].profile_root = root;
    /* The inbox is read as Import's staging copy of it: only its listed files. */
    snapshots[1].staged = true;
    out->result = NK_ANDROID_INBOX_ARRIVING;
    /* The inbox's copy is still arriving while any listed file, its completion
     * record or its identity record is missing; one that is there but cannot be
     * opened is a failed read, not a copy still arriving (#4498 round 4 L2). */
    if (!nk_platform_dir_exists(paths[1]) || package_path_is_symlink(paths[1]) ||
        !package_path_is_within(inbox, paths[1])) goto done;
    if (!android_inbox_stamp(inbox, root, disc, paths[0], iso_path, inbox_before, &out->stamp_ok,
                             out->stamp)) {
        out->stamp_ok = false;
        /* Not the result the page shows: that result is obsolete. */
        if (rechecking) rechecking(cancel_user);
        if (android_inbox_side_unreadable(inbox, disc, paths[1], false, is_experimental))
            out->result = NK_ANDROID_INBOX_UNKNOWN;
        goto done;
    }
    /* A result is reused only once every file it was read from opens again: a reused
     * result never skips the readability check (#4498 round 4 M1). */
    unreadable = android_inbox_inputs_unreadable(inbox, root, paths, disc, iso_path, is_experimental);
    const bool same_files = !unreadable && out->stamp_ok && previous && previous->stamp_ok &&
        android_inbox_result_final(previous) && strcmp(previous->stamp, out->stamp) == 0;
    /* A local declaration or its symbol map can change independently of both packages, so an enhanced
       build is judged again. */
    if (!variant[0] && same_files) {
        *out = *previous;
        goto done;
    }
    /* Something changed since the result the page shows: that result is obsolete. With the same files
       it stands until this check ends, so the page keeps the player's choice (#6364). */
    if (rechecking && !same_files) rechecking(cancel_user);
    out->result = NK_ANDROID_INBOX_UNKNOWN;
    /* A file that is there but cannot be opened decides nothing: look again later. */
    if (unreadable) goto done;
    out->installed_plays = validate_aot_package_with(
        root, disc, variant, game->title_id, is_experimental, game->selected_executable, game->disc_version,
        iso_path, player_abi_version, NK_SOURCE_MEDIA_DISPLAY, &packages[0], &snapshots[0],
        reason, sizeof(reason)) == NK_RUNTIME_PACKAGE_OK &&
        !check_declaration(root, game, &packages[0]);
    if (manifest_cancelled()) goto cancelled;
    check = package_import_check(inbox, root, disc, game, check_declaration, game->title_id,
        is_experimental, game->selected_executable, game->disc_version, iso_path, player_abi_version,
        NK_SOURCE_MEDIA_DISPLAY, &packages[1], &snapshots[1], reason, sizeof(reason));
    if (manifest_cancelled()) goto cancelled;
    if (check == PACKAGE_IMPORT_INVALID) {
        result = NK_ANDROID_INBOX_UNUSABLE;
        /* The refusal may have come before the check read the completion record, so its digest
           is taken from the record's own bytes. The stamp below covers them. */
        if (!package_completion_identity(paths[1], files, inbox_completion)) inbox_completion[0] = '\0';
    } else if (check == PACKAGE_IMPORT_IDENTITY_CONFLICT) result = NK_ANDROID_INBOX_BLOCKED;
    else if (out->installed_plays)
        result = package_comparison_equal(&snapshots[0], &snapshots[1])
            ? NK_ANDROID_INBOX_SAME : NK_ANDROID_INBOX_DIFFERENT;
    /* An installed build that fails its checks differs only where its own record lists
       another build: a lost record or file of the same build is no different build, and
       a record that cannot be read as a list proves no difference. */
    else {
        AndroidInstalledList list = android_installed_lists_build(paths[0], &snapshots[1]);
        result = list == ANDROID_INSTALLED_LISTS_SAME ? NK_ANDROID_INBOX_SAME
               : list == ANDROID_INSTALLED_LISTS_OTHER ? NK_ANDROID_INBOX_DIFFERENT
                                                       : NK_ANDROID_INBOX_UNKNOWN;
        if (list == ANDROID_INSTALLED_LISTS_UNREAD) doubt = NK_ANDROID_INBOX_DOUBT_INSTALLED;
    }
#if defined(NK_TITLE_MANIFEST_TEST_SEAMS)
    if (s_android_inbox_checkpoint) s_android_inbox_checkpoint(s_android_inbox_checkpoint_ctx);
#endif
    /* A result is published only while every input still has the stamp it started
     * with. A refused copy that changed while it was read is still arriving. */
    if (!android_inbox_stamp(inbox, root, disc, paths[0], iso_path, inbox_after, &image_after,
                             stamp_after) || strcmp(inbox_before, inbox_after) != 0) {
        out->result = check == PACKAGE_IMPORT_INVALID ? NK_ANDROID_INBOX_ARRIVING
                                                      : NK_ANDROID_INBOX_UNKNOWN;
        goto done;
    }
    if (image_after != out->stamp_ok || strcmp(stamp_after, out->stamp) != 0 ||
        /* SAME offers Replace and play too when the installed build does not play (#5924). */
        ((result != NK_ANDROID_INBOX_SAME || !out->installed_plays) &&
         android_inbox_inputs_unreadable(inbox, root, paths, disc, iso_path, is_experimental)) ||
        (check != PACKAGE_IMPORT_INVALID &&
         !package_comparison_still_current(&snapshots[1], inbox, disc, &packages[1])) ||
        (out->installed_plays &&
         !package_comparison_still_current(&snapshots[0], root, disc, &packages[0]))) goto done;
    out->result = result;
    out->doubt = doubt;
    if (result == NK_ANDROID_INBOX_DIFFERENT)
        snprintf(inbox_completion, sizeof(inbox_completion), "%s", packages[1].completion_digest);
    /* A refused copy that the record names is the old one too, for example after an app update
       (#5423). Its files may really be damaged under an intact completion record: it is still a
       copy this app imported once and no longer needs, so it is not reported as a problem. The
       record names the installed build too until another replaces it: a refused copy of that one
       is no older build but a damaged copy, and keeps its notice. */
    out->inbox_imported = out->installed_plays && inbox_completion[0] &&
                          strcmp(inbox_completion, packages[0].completion_digest) != 0 &&
                          android_record_names(root, ANDROID_IMPORT_RECORDS, name, inbox_completion);
    goto done;
cancelled:
done:
    /* A stopped hash reads as a missing or changed file: the stop decides. */
    if (manifest_cancelled()) {
        out->result = NK_ANDROID_INBOX_CANCELLED;
        out->stamp_ok = false;
    }
    s_thread_cancel_check = NULL;
    s_thread_cancel_user = NULL;
    for (size_t i = 0; i < 2; ++i) {
        json_free(snapshots[i].package);
        json_free(snapshots[i].report);
        json_free(snapshots[i].completion);
    }
    return out->result;
}

static bool package_import_install_identity(const char *root, const char *disc,
                                            const char *source, const char *target,
                                            const char *parent) {
    char identities[NK_MAX_PATH * 2];
    if (!package_join_path(identities, sizeof(identities), root, "title-input-identities") ||
        !nk_platform_mkdir_p_private(parent) || !package_path_is_within(root, parent))
        return false;
    int moved = nk_rename_noreplace_utf8(source, target);
    if (moved < 0) return false;
    if (moved > 0) {
#if defined(NK_TITLE_MANIFEST_TEST_SEAMS)
        if (s_android_inbox_checkpoint) s_android_inbox_checkpoint(s_android_inbox_checkpoint_ctx);
#endif
        /* Also handles retry after an interrupted import published the identity
         * before its package. A differing record is replaced only when no installed
         * package needs it any more; the check is made again here, just before. */
        char existing[NK_MAX_PATH * 2], expected[65], actual[65];
        if (!package_local_identity_file(root, disc, existing) ||
            !package_hash_file(source, expected) || !package_hash_file(existing, actual))
            return false;
        if (strcmp(expected, actual) != 0 &&
            (!package_identity_replaceable(root, disc) || nk_rename_utf8(source, target) != 0))
            return false;
    }
    return nk_platform_sync_dir(parent) && nk_platform_sync_dir(identities) &&
           nk_platform_sync_dir(root);
}

typedef struct {
    const char *inbox;
    char package[32];
    char identity[48];
    bool nested;
} InboxFolders;

/* Look only one level down, and require both folders for this particular disc. */
static bool inbox_child(const char *name, bool is_dir, void *ctx) {
    InboxFolders *folders = ctx;
    char child[NK_MAX_PATH * 2], path[NK_MAX_PATH * 2];
    if (is_dir && package_join_path(child, sizeof(child), folders->inbox, name) &&
        package_join_path(path, sizeof(path), child, folders->package) &&
        nk_platform_dir_exists(path) &&
        package_join_path(path, sizeof(path), child, folders->identity) &&
        nk_platform_dir_exists(path)) {
        folders->nested = true;
        return false;
    }
    return true;
}

static NkInboxCopy inbox_records(const char *inbox, const char *disc_id, bool look_for_nested) {
    char disc[10], package[NK_MAX_PATH * 2], path[NK_MAX_PATH * 2];
    InboxFolders folders = {.inbox = inbox};
    if (!inbox || !*inbox || !nk_manifest_normalize_disc_id(disc_id, disc))
        return NK_INBOX_UNAVAILABLE;
    int p = snprintf(folders.package, sizeof(folders.package), "packages/%s", disc);
    int i = snprintf(folders.identity, sizeof(folders.identity), "title-input-identities/%s", disc);
    if (p < 0 || (size_t)p >= sizeof(folders.package) ||
        i < 0 || (size_t)i >= sizeof(folders.identity) ||
        !package_join_path(package, sizeof(package), inbox, folders.package))
        return NK_INBOX_UNAVAILABLE;
    bool manifest = package_direct_file(package, NK_AOT_COMPLETION_MANIFEST, path, sizeof(path));
    bool identity = package_local_identity_file(inbox, disc, path);
    if (manifest && identity) return NK_INBOX_READY;
    if (manifest) return NK_INBOX_MISSING_IDENTITY;
    if (identity) return NK_INBOX_MISSING_MANIFEST;
    if (!look_for_nested) return NK_INBOX_EMPTY;
    if (!nk_platform_list_dir(inbox, inbox_child, &folders) && !folders.nested)
        return NK_INBOX_UNAVAILABLE;
    if (folders.nested) return NK_INBOX_NESTED;
    if (nk_platform_dir_exists(package)) return NK_INBOX_MISSING_MANIFEST;
    if (package_join_path(path, sizeof(path), inbox, folders.identity) && nk_platform_dir_exists(path))
        return NK_INBOX_MISSING_IDENTITY;
    return NK_INBOX_EMPTY;
}

NkInboxCopy nk_title_manifest_inspect_inbox(const char *inbox, const char *disc_id) {
    return inbox_records(inbox, disc_id, true);
}

bool nk_title_manifest_inbox_ready(const char *inbox, const char *disc_id) {
    return inbox_records(inbox, disc_id, false) == NK_INBOX_READY;
}

/* The variant a build's package.json records, as package_validate_variant reads it: "" for the
   original game, <timing id>+<hook id> for both Ace parts. */
static bool package_recorded_variant(const char *path, char out[NK_MAX_ENHANCEMENT_PACKAGE_ID]) {
    char *text = NULL;
    size_t length = 0;
    const char *id, *hook;
    if (!package_read_json(path, NK_MANIFEST_MAX_BYTES, NULL, &text, &length, NULL, 0)) return false;
    JsonNode *package = json_parse(text, length, NULL, 0);
    free(text);
    const JsonNode *options = obj_get(obj_get(package, "cache"), "codegen_options");
    bool known = options && options->type == JSON_OBJECT && package_recorded_ids(options, &id, &hook);
    if (known) {
        int n = snprintf(out, NK_MAX_ENHANCEMENT_PACKAGE_ID, "%s%s%s", id, hook[0] ? "+" : "", hook);
        known = n >= 0 && n < (int)NK_MAX_ENHANCEMENT_PACKAGE_ID &&
                (!n || nk_title_manifest_enhancement_variant_valid(out));
    }
    json_free(package);
    return known;
}

NkInboxVariant nk_title_manifest_inbox_variant(const char *inbox, const char *disc_id, const char *variant) {
    static _Thread_local struct {
        char path[NK_MAX_PATH * 2], variant[NK_MAX_ENHANCEMENT_PACKAGE_ID];
        uint64_t changed, volume, file_id;
        int64_t size;
        bool known;
    } last;
    char disc[10], relative[32], package[NK_MAX_PATH * 2], path[NK_MAX_PATH * 2];
    uint64_t changed = 0, volume = 0, file_id = 0;
    if (!inbox || !*inbox || !nk_manifest_normalize_disc_id(disc_id, disc)) return NK_VARIANT_UNREADABLE;
    snprintf(relative, sizeof(relative), "packages/%s", disc);
    if (!package_join_path(package, sizeof(package), inbox, relative) ||
        !package_direct_file(package, "package.json", path, sizeof(path))) return NK_VARIANT_UNREADABLE;
    nk_platform_file_change_identity(path, &changed, &volume, &file_id);
    const int64_t size = nk_platform_get_file_size(path);
    if (!last.known || !changed || strcmp(last.path, path) != 0 || last.changed != changed || last.volume != volume ||
        last.file_id != file_id || last.size != size) {
        last.known = package_recorded_variant(path, last.variant);
        memcpy(last.path, path, sizeof(path));
        last.changed = changed;
        last.volume = volume;
        last.file_id = file_id;
        last.size = size;
    }
    if (!last.known) return NK_VARIANT_UNREADABLE;
    return strcmp(last.variant, variant ? variant : "") ? NK_VARIANT_OTHER : NK_VARIANT_MATCH;
}

bool nk_title_manifest_inbox_stamp(const char *inbox, const char *disc_id, char out[65]) {
    char disc[10];
    return inbox && *inbox && nk_manifest_normalize_disc_id(disc_id, disc) &&
           android_inbox_tree_stamp(inbox, disc, out);
}

/* A real folder at `dir` that has no package.json. One that is there but unreadable counts as
 * there. */
static bool package_dir_leftover(const char *dir) {
    char path[NK_MAX_PATH * 2];
    return !package_path_is_symlink(dir) && nk_platform_dir_exists(dir) &&
           package_join_path(path, sizeof(path), dir, "package.json") &&
           nk_platform_path_missing(path);
}

bool nk_title_manifest_no_package(const char *root, const char *disc_id) {
    return nk_title_manifest_no_variant(root, disc_id, NULL);
}

bool nk_title_manifest_no_variant(const char *root, const char *disc_id, const char *variant) {
    char relative[32 + NK_MAX_ENHANCEMENT_PACKAGE_ID], path[NK_MAX_PATH * 2];
    if (!root || !*root || !package_variant_relative(disc_id, variant, relative, sizeof(relative)))
        return false;
    return package_join_path(path, sizeof(path), root, relative) &&
           (nk_platform_path_missing(path) || package_dir_leftover(path));
}

void nk_title_manifest_retire_package(const char *package_dir) {
    char path[NK_MAX_PATH * 2];
    /* A failure is left to the deletion of the whole folder, which reports it. */
    if (!package_path_is_symlink(package_dir) && nk_platform_dir_exists(package_dir) &&
        package_join_path(path, sizeof(path), package_dir, "package.json") &&
        !nk_platform_path_missing(path)) (void)nk_remove_utf8(path);
}

/* ---- The single exported file (#4212): format in docs/ANDROID_DEVELOPMENT.md, "The exported
 * file". The file is hostile input: every length is checked against the file's real size with
 * overflow-safe arithmetic before it sizes an allocation or a read, nothing is written until the
 * whole header and table are accepted, and the inbox only ever sees a finished tree. */

#define BUNDLE_HEADER_BYTES 80u
#define BUNDLE_MAX_ENTRIES 16384u
#define BUNDLE_MAX_NAME 200u
#define BUNDLE_MAX_COMPONENTS 8u
#define BUNDLE_MAX_COMPONENT 64u
#define BUNDLE_MIN_RECORD (2u + 1u + 8u + 32u)
#define BUNDLE_MAX_RECORD (2u + BUNDLE_MAX_NAME + 8u + 32u)

typedef struct {
    char name[BUNDLE_MAX_NAME + 1u];
    uint64_t size;
    uint8_t sha[32];
} BundleEntry;

typedef enum {
    BUNDLE_OK = 0,
    BUNDLE_NOT_A_FILE,
    BUNDLE_OTHER_GAME,
    BUNDLE_TOO_LARGE,
    BUNDLE_DAMAGED,
    BUNDLE_WRITE_FAILED,
    BUNDLE_BLOCKED,       /* a folder the app may not use is in the way, and stays there */
    BUNDLE_CANCELLED
} BundleResult;

#if defined(NK_TITLE_MANIFEST_TEST_SEAMS)
static unsigned s_bundle_fail_step;
static unsigned s_bundle_step;
void nk_title_manifest_test_fail_android_file_step(unsigned step) {
    s_bundle_fail_step = step;
    s_bundle_step = 0u;
}
void (*nk_title_manifest_test_inbox_copy_moved)(const char *stage);
bool (*nk_title_manifest_test_inbox_copy_finish)(const char *folder, int step);
static bool bundle_step_fails(void) { return s_bundle_fail_step != 0u && ++s_bundle_step == s_bundle_fail_step; }
bool (*nk_title_manifest_test_folder_usable)(const char *path);
static bool bundle_folder_usable(const char *path) {
    return nk_platform_dir_usable(path) &&
           (!nk_title_manifest_test_folder_usable || nk_title_manifest_test_folder_usable(path));
}
#else
static bool bundle_step_fails(void) { return false; }
static bool bundle_folder_usable(const char *path) { return nk_platform_dir_usable(path); }
#endif

/* The steps of android_package_install's swap a test can fail, as bits
   (nk_title_manifest_test_fail_android_replace_steps). */
#define ANDROID_REPLACE_ASIDE 1u /* the installed package's move aside */
#define ANDROID_REPLACE_IN 2u    /* the new one's move into place */
#define ANDROID_REPLACE_BACK 4u  /* the old one's move back, after that fails */
#define ANDROID_REPLACE_SYNC 8u  /* the packages folder's sync after both moves */
#define ANDROID_REPLACE_CLEAN 16u /* the app stops as the staging folder is about to be deleted */

#if defined(NK_TITLE_MANIFEST_TEST_SEAMS)
static unsigned s_replace_fail_steps;
void nk_title_manifest_test_fail_android_replace_steps(unsigned steps) {
    s_replace_fail_steps = steps;
}
static bool android_replace_step_fails(unsigned step) {
    return (s_replace_fail_steps & step) != 0u;
}
#else
static bool android_replace_step_fails(unsigned step) {
    (void)step;
    return false;
}
#endif

static uint32_t bundle_le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t bundle_le64(const uint8_t *p) {
    return (uint64_t)bundle_le32(p) | (uint64_t)bundle_le32(p + 4) << 32;
}

static bool bundle_component_ok(const char *text, size_t length) {
    if (length == 0u || length > BUNDLE_MAX_COMPONENT || text[0] == '.') return false;
    for (size_t i = 0u; i < length; i++) {
        unsigned char ch = (unsigned char)text[i];
        bool ok = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                  (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' || ch == '+' ||
                  ch == '=' || ch == '-';
        if (!ok) return false;
    }
    return true;
}

/* packages/<DISC>/<rel> or title-input-identities/<DISC>/<rel>; <rel> is 1 to 8 components of
 * 1 to 64 characters from A-Za-z0-9._+=-, none starting with a dot. The writer
 * (tools/nk_cli.py, _is_valid_android_file_entry_name) applies the same rule. A module name may
 * be longer (is_valid_filename); the build then says that it makes no exported file. */
static bool bundle_name_ok(const char *name, size_t length, const char *disc) {
    static const char *const folders[] = {"packages/", "title-input-identities/"};
    if (length == 0u || length > BUNDLE_MAX_NAME || memchr(name, '\0', length) != NULL) return false;
    size_t at = 0u;
    bool folder = false;
    for (size_t i = 0u; i < 2u && !folder; i++) {
        size_t n = strlen(folders[i]);
        if (length > n && memcmp(name, folders[i], n) == 0) {
            at = n;
            folder = true;
        }
    }
    if (!folder || length < at + 9u + 2u || memcmp(name + at, disc, 9u) != 0 ||
        name[at + 9u] != '/') return false;
    at += 10u;
    size_t components = 0u;
    while (at < length) {
        const char *slash = memchr(name + at, '/', length - at);
        size_t part = slash ? (size_t)(slash - (name + at)) : length - at;
        if (++components > BUNDLE_MAX_COMPONENTS || !bundle_component_ok(name + at, part)) return false;
        at += part + (slash ? 1u : 0u);
        if (slash && at == length) return false; /* a trailing slash */
    }
    return components != 0u;
}

static int bundle_name_compare(const char *a, const char *b) {
    return strcmp(a, b); /* names hold no NUL and only ASCII: byte order */
}

static void bundle_say(char *error, size_t size, BundleResult result) {
    if (!error || size == 0u) return;
    const char *text =
        result == BUNDLE_NOT_A_FILE ? NK_UI_STR(ANDROID_FILE_NOT_A_FILE)
        : result == BUNDLE_OTHER_GAME ? NK_UI_STR(ANDROID_FILE_OTHER_GAME)
        : result == BUNDLE_TOO_LARGE ? NK_UI_STR(ANDROID_FILE_TOO_LARGE)
        : result == BUNDLE_WRITE_FAILED ? NK_UI_STR(ANDROID_FILE_WRITE_FAILED)
        : result == BUNDLE_BLOCKED ? NK_UI_STR(ANDROID_FILE_BLOCKED)
        : result == BUNDLE_CANCELLED ? NK_UI_STR(ANDROID_FILE_CANCELLED)
        : NK_UI_STR(ANDROID_FILE_DAMAGED);
    snprintf(error, size, "%s", text);
}

/* Header and table of an open file of `file_size` bytes: every field checked, the entries parsed
 * into a new array (caller frees). Nothing is written. */
static BundleResult bundle_read_table(FILE *in, uint64_t file_size, const char *disc,
                                      BundleEntry **out_entries, uint32_t *out_count,
                                      uint64_t *out_data_bytes) {
    uint8_t header[BUNDLE_HEADER_BYTES];
    uint8_t *table = NULL;
    BundleEntry *entries = NULL;
    BundleResult result = BUNDLE_NOT_A_FILE;
    *out_entries = NULL;
    if (file_size < BUNDLE_HEADER_BYTES) return BUNDLE_NOT_A_FILE;
    if (file_size > NK_ANDROID_FILE_MAX_BYTES) return BUNDLE_TOO_LARGE;
    if (fread(header, 1u, sizeof(header), in) != sizeof(header)) return BUNDLE_DAMAGED;
    if (memcmp(header, "NKANDPK\0", 8u) != 0 || bundle_le32(header + 8) != 1u) return BUNDLE_NOT_A_FILE;
    uint32_t count = bundle_le32(header + 12);
    uint64_t table_bytes = bundle_le64(header + 32);
    uint64_t total = bundle_le64(header + 40);
    if (count == 0u || count > BUNDLE_MAX_ENTRIES) return BUNDLE_DAMAGED;
    for (size_t i = 9u; i < 16u; i++) if (header[16u + i] != 0u) return BUNDLE_DAMAGED;
    if (memcmp(header + 16, disc, 9u) != 0) return BUNDLE_OTHER_GAME;
    if (total > NK_ANDROID_FILE_MAX_BYTES) return BUNDLE_TOO_LARGE;
    /* count is at most 16384, so these products fit in 64 bits. */
    if (total != file_size || table_bytes < (uint64_t)count * BUNDLE_MIN_RECORD ||
        table_bytes > (uint64_t)count * BUNDLE_MAX_RECORD ||
        table_bytes > total - BUNDLE_HEADER_BYTES) return BUNDLE_DAMAGED;
    uint64_t data_bytes = total - BUNDLE_HEADER_BYTES - table_bytes;
    table = (uint8_t *)malloc((size_t)table_bytes);
    entries = (BundleEntry *)calloc(count, sizeof(*entries));
    result = BUNDLE_DAMAGED;
    if (!table || !entries) {
        result = BUNDLE_WRITE_FAILED;
        goto done;
    }
    if (fread(table, 1u, (size_t)table_bytes, in) != (size_t)table_bytes) goto done;
    {
        NkSha256 ctx;
        char have[65], want[65];
        static const char hex[] = "0123456789abcdef";
        nk_sha256_init(&ctx);
        nk_sha256_update(&ctx, table, (size_t)table_bytes);
        package_identity_finish(&ctx, have);
        for (size_t i = 0u; i < 32u; i++) {
            want[i * 2u] = hex[header[48u + i] >> 4];
            want[i * 2u + 1u] = hex[header[48u + i] & 0x0fu];
        }
        want[64] = '\0';
        if (strcmp(have, want) != 0) goto done;
    }
    char required_manifest[BUNDLE_MAX_NAME + 1u], required_identity[BUNDLE_MAX_NAME + 1u];
    snprintf(required_manifest, sizeof(required_manifest), "packages/%s/%s", disc,
             NK_AOT_COMPLETION_MANIFEST);
    snprintf(required_identity, sizeof(required_identity),
             "title-input-identities/%s/title-input-identity.json", disc);
    bool have_manifest = false, have_identity = false;
    uint64_t pos = 0u, used = 0u;
    for (uint32_t i = 0u; i < count; i++) {
        if (table_bytes - pos < BUNDLE_MIN_RECORD) goto done;
        size_t name_length = (size_t)table[pos] | (size_t)table[pos + 1u] << 8;
        pos += 2u;
        if (name_length == 0u || name_length > BUNDLE_MAX_NAME ||
            table_bytes - pos < (uint64_t)name_length + 8u + 32u) goto done;
        const char *name = (const char *)table + pos;
        if (!bundle_name_ok(name, name_length, disc)) goto done;
        memcpy(entries[i].name, name, name_length);
        entries[i].name[name_length] = '\0';
        pos += name_length;
        entries[i].size = bundle_le64(table + pos);
        pos += 8u;
        memcpy(entries[i].sha, table + pos, 32u);
        pos += 32u;
        if (i != 0u && bundle_name_compare(entries[i - 1u].name, entries[i].name) >= 0) goto done;
        if (entries[i].size > data_bytes - used) goto done; /* never added before it is known to fit */
        used += entries[i].size;
        if (strcmp(entries[i].name, required_manifest) == 0) have_manifest = true;
        if (strcmp(entries[i].name, required_identity) == 0) have_identity = true;
    }
    if (pos != table_bytes || used != data_bytes || !have_manifest || !have_identity) goto done;
    *out_entries = entries;
    entries = NULL;
    *out_count = count;
    *out_data_bytes = data_bytes;
    result = BUNDLE_OK;
done:
    free(table);
    free(entries);
    return result;
}

/* Why `name` or its folder could not be created under `stage`, which holds this file's entries
 * and nothing else. A file where a folder belongs, or anything at the name itself, is an earlier
 * entry: the file is damaged. With nothing in the way, the device could not save it. */
static BundleResult bundle_create_failure(const char *stage, const char *name) {
    char path[NK_MAX_PATH * 2], part[BUNDLE_MAX_NAME + 1u];
    uint64_t size;
    for (const char *slash = strchr(name, '/'); slash; slash = strchr(slash + 1, '/')) {
        const size_t length = (size_t)(slash - name);
        memcpy(part, name, length);
        part[length] = '\0';
        if (!package_join_path(path, sizeof(path), stage, part)) return BUNDLE_WRITE_FAILED;
        const NkEntryKind kind = nk_platform_inspect_entry(path, &size);
        if (kind == NK_ENTRY_FILE || kind == NK_ENTRY_OTHER) return BUNDLE_DAMAGED;
    }
    if (!package_join_path(path, sizeof(path), stage, name)) return BUNDLE_WRITE_FAILED;
    const NkEntryKind kind = nk_platform_inspect_entry(path, &size);
    return kind == NK_ENTRY_MISSING || kind == NK_ENTRY_UNKNOWN ? BUNDLE_WRITE_FAILED : BUNDLE_DAMAGED;
}

/* Write every entry into `stage` (created here), hashing the bytes as they are copied. */
static BundleResult bundle_write_entries(FILE *in, const BundleEntry *entries, uint32_t count,
                                         const char *stage) {
    uint8_t buffer[32768];
    for (uint32_t i = 0u; i < count; i++) {
        char path[NK_MAX_PATH * 2], parent[NK_MAX_PATH * 2];
        if (manifest_cancelled()) return BUNDLE_CANCELLED; /* also with only empty entries left */
        if (!package_join_path(path, sizeof(path), stage, entries[i].name)) return BUNDLE_WRITE_FAILED;
        const char *slash = strrchr(entries[i].name, '/');
        char folder[BUNDLE_MAX_NAME + 1u];
        size_t folder_length = (size_t)(slash - entries[i].name);
        memcpy(folder, entries[i].name, folder_length);
        folder[folder_length] = '\0';
        if (!package_join_path(parent, sizeof(parent), stage, folder)) return BUNDLE_WRITE_FAILED;
        if (bundle_step_fails() || !nk_platform_mkdir_p_private(parent))
            return bundle_create_failure(stage, entries[i].name);
        FILE *out = bundle_step_fails() ? NULL : nk_platform_fopen_private(path, "wbx");
        if (!out) return bundle_create_failure(stage, entries[i].name);
        NkSha256 ctx;
        nk_sha256_init(&ctx);
        BundleResult result = BUNDLE_OK;
        for (uint64_t left = entries[i].size; left != 0u && result == BUNDLE_OK;) {
            size_t want = left < sizeof(buffer) ? (size_t)left : sizeof(buffer);
            if (manifest_cancelled()) result = BUNDLE_CANCELLED;
            else if (fread(buffer, 1u, want, in) != want) result = BUNDLE_DAMAGED;
            else if (bundle_step_fails() || fwrite(buffer, 1u, want, out) != want) result = BUNDLE_WRITE_FAILED;
            else {
                nk_sha256_update(&ctx, buffer, want);
                left -= want;
            }
        }
        if (result == BUNDLE_OK) {
            char have[65], want[65];
            static const char hex[] = "0123456789abcdef";
            package_identity_finish(&ctx, have);
            for (size_t k = 0u; k < 32u; k++) {
                want[k * 2u] = hex[entries[i].sha[k] >> 4];
                want[k * 2u + 1u] = hex[entries[i].sha[k] & 0x0fu];
            }
            want[64] = '\0';
            if (strcmp(have, want) != 0) result = BUNDLE_DAMAGED;
        }
        if (result == BUNDLE_OK && !nk_platform_sync_file(out)) result = BUNDLE_WRITE_FAILED;
        if (fclose(out) != 0 && result == BUNDLE_OK) result = BUNDLE_WRITE_FAILED;
        if (result != BUNDLE_OK) return result;
    }
    return fgetc(in) == EOF && !ferror(in) ? BUNDLE_OK : BUNDLE_DAMAGED;
}

/* A folder at `path` that this app may not list or change, as one copied over USB is (#5535), gets
 * another name in the same folder, "<path>-unusable-<tag>". Its content cannot be
 * read, so it cannot be deleted from here either. A usable folder stays, and so does its content. */
static bool bundle_rename_aside(const char *path, const char *tag) {
    char aside[NK_MAX_PATH * 2];
    int n = snprintf(aside, sizeof(aside), "%s-unusable-%s", path, tag);
    if (n <= 0 || (size_t)n >= sizeof(aside) || bundle_step_fails() ||
        nk_rename_noreplace_utf8(path, aside) != 0) {
        fprintf(stderr, "[PLAYER] %s cannot be used and could not be renamed.\n", path);
        return false;
    }
    printf("[PLAYER] %s cannot be used; renamed to %s.\n", path, aside);
    return true;
}

static bool bundle_set_unusable_aside(const char *path, const char *tag) {
    return !nk_platform_dir_exists(path) || bundle_folder_usable(path) || bundle_rename_aside(path, tag);
}

/* The inbox's two folders, and this disc's folder in each, out of the way when they are unusable. */
static bool bundle_clear_way(const char *inbox, const char *disc, const char *tag) {
    static const char *const kinds[2] = {"title-input-identities", "packages"};
    for (size_t i = 0u; i < 2u; i++) {
        char parent[NK_MAX_PATH * 2], own[NK_MAX_PATH * 2];
        if (!package_join_path(parent, sizeof(parent), inbox, kinds[i]) ||
            !package_join_path(own, sizeof(own), parent, disc) ||
            !bundle_set_unusable_aside(parent, tag) || !bundle_set_unusable_aside(own, tag)) return false;
    }
    return true;
}

typedef struct {
    const char *inbox, *unpack;
    bool blocked;
} BundleRecovery;

/* A pending publication has exactly one package. Don't guess if the
 * folder contains anything else. */
static bool bundle_pending_disc(const char *name, bool dir, void *ctx) {
    char *disc = ctx;
    if (*disc || !dir || !nk_manifest_normalize_disc_id(name, disc) || strcmp(name, disc)) {
        disc[0] = '?';
        return false;
    }
    return true;
}

/* The package moves last. While it is still staged, undo the earlier moves
 * in reverse order. A stop during recovery leaves another such state. */
static bool bundle_recover_entry(const char *name, bool dir, void *ctx) {
    BundleRecovery *recovery = ctx;
    char stage[NK_MAX_PATH * 2], packages[NK_MAX_PATH * 2], disc[10] = "";
    char identity[NK_MAX_PATH * 2];
    char old[2][NK_MAX_PATH * 2], final[2][NK_MAX_PATH * 2], staged[NK_MAX_PATH * 2];
    static const char *const kinds[] = {"title-input-identities", "packages"};
    size_t skipped;
    if (!dir || strlen(name) != 16 || strspn(name, "0123456789abcdef") != 16) return true;
    if (!package_join_path(stage, sizeof(stage), recovery->unpack, name) ||
        !package_join_path(old[0], sizeof(old[0]), stage, "old-title-input-identities") ||
        !package_join_path(old[1], sizeof(old[1]), stage, "old-packages")) goto blocked;
    if (nk_platform_path_missing(old[0]) && nk_platform_path_missing(old[1])) return true;
    if (!package_join_path(packages, sizeof(packages), stage, "packages")) goto blocked;
    /* Only the tidy-up after both moves removes it, and that one was stopped. */
    if (nk_platform_path_missing(packages)) return true;
    if (package_path_is_symlink(packages) ||
        !nk_platform_list_dir_counted(packages, bundle_pending_disc, disc, &skipped) ||
        skipped || disc[0] == '?')
        goto blocked;
    if (!disc[0]) return true; /* Both new folders are in place. */
    for (size_t i = 0; i < 2; ++i) {
        char parent[NK_MAX_PATH * 2];
        if (!package_join_path(parent, sizeof(parent), recovery->inbox, kinds[i]) ||
            package_path_is_symlink(parent) ||
            !package_join_path(final[i], sizeof(final[i]), parent, disc)) goto blocked;
    }
    if (!package_join_path(staged, sizeof(staged), stage, "title-input-identities") ||
        package_path_is_symlink(staged) ||
        !package_join_path(identity, sizeof(identity), staged, disc)) goto blocked;
    if (nk_platform_path_missing(identity) &&
        nk_rename_noreplace_utf8(final[0], identity) != 0) goto blocked;
    for (size_t i = 2; i-- > 0;) {
        if (!nk_platform_path_missing(old[i]) &&
            nk_rename_noreplace_utf8(old[i], final[i]) != 0) goto blocked;
    }
    return true;
blocked:
    recovery->blocked = true;
    return false;
}

static bool bundle_recover(const char *inbox, const char *unpack) {
    BundleRecovery recovery = {inbox, unpack, false};
    size_t skipped;
    if (nk_platform_path_missing(unpack) || package_path_is_symlink(unpack)) return true;
    return nk_platform_list_dir_counted(unpack, bundle_recover_entry, &recovery, &skipped) &&
           !skipped && !recovery.blocked;
}

/* Move the staged folders into the inbox, a folder already there for this disc aside first, and
 * put everything back as it was when a step fails. */
static bool bundle_publish(const char *inbox, const char *stage, const char *disc) {
    static const char *const kinds[2] = {"title-input-identities", "packages"};
    char staged[2][NK_MAX_PATH * 2], final[2][NK_MAX_PATH * 2], old[2][NK_MAX_PATH * 2];
    bool aside[2] = {false, false}, placed[2] = {false, false};
    bool ok = true;
    for (size_t i = 0u; i < 2u && ok; i++) {
        char relative[64], parent[NK_MAX_PATH * 2];
        int n = snprintf(relative, sizeof(relative), "%s/%s", kinds[i], disc);
        ok = n > 0 && (size_t)n < sizeof(relative) &&
             package_join_path(staged[i], sizeof(staged[i]), stage, relative) &&
             package_join_path(final[i], sizeof(final[i]), inbox, relative) &&
             package_join_path(parent, sizeof(parent), inbox, kinds[i]) &&
             nk_platform_mkdir_p_private(parent);
        n = snprintf(relative, sizeof(relative), "old-%s", kinds[i]);
        ok = ok && n > 0 && (size_t)n < sizeof(relative) &&
             package_join_path(old[i], sizeof(old[i]), stage, relative);
    }
    for (size_t i = 0u; i < 2u && ok; i++) {
        if (nk_platform_path_missing(final[i])) continue;
        ok = !bundle_step_fails() && nk_rename_noreplace_utf8(final[i], old[i]) == 0;
        aside[i] = ok;
    }
    for (size_t i = 0u; i < 2u && ok; i++) {
        ok = !bundle_step_fails() && nk_rename_noreplace_utf8(staged[i], final[i]) == 0;
        placed[i] = ok;
    }
    if (!ok) {
        for (size_t i = 2u; i-- > 0u;) {
            if (placed[i]) (void)nk_rename_noreplace_utf8(final[i], staged[i]);
            if (aside[i]) (void)nk_rename_noreplace_utf8(old[i], final[i]);
        }
        return false;
    }
    for (size_t i = 0u; i < 2u; i++) {
        char parent[NK_MAX_PATH * 2];
        if (package_join_path(parent, sizeof(parent), inbox, kinds[i])) (void)nk_platform_sync_dir(parent);
    }
    (void)nk_platform_sync_dir(inbox);
    return true;
}

/* A fresh name for a folder under .unpack. */
static bool bundle_stage_name(char out[24]) {
    uint8_t nonce[8];
    if (!nk_platform_random_bytes(nonce, sizeof(nonce))) return false;
    snprintf(out, 24u, "%02x%02x%02x%02x%02x%02x%02x%02x",
             (unsigned)nonce[0], (unsigned)nonce[1], (unsigned)nonce[2], (unsigned)nonce[3],
             (unsigned)nonce[4], (unsigned)nonce[5], (unsigned)nonce[6], (unsigned)nonce[7]);
    return true;
}

static bool android_unpack_record_write(const char *inbox, const char *disc) {
    char relative[64], path[NK_MAX_PATH * 2], digest[65];
    snprintf(relative, sizeof(relative), "packages/%s/%s", disc, NK_AOT_COMPLETION_MANIFEST);
    return package_direct_file(inbox, relative, path, sizeof(path)) &&
           package_hash_file(path, digest) &&
           android_record_write(inbox, ANDROID_UNPACK_RECORDS, disc, digest);
}

/* One folder of a game's inbox copy, entry by entry: `ok` ends false at the first one that is not
 * on the package's own list (`artifacts`, with the completion record itself; NULL for the
 * identity folder, which holds its one record), at a link and at anything else that is neither
 * a file nor a folder. */
typedef struct {
    const char *folder;
    const char *relative;
    const JsonNode *artifacts;
    bool ok;
} AndroidCopyWalk;

static bool android_copy_walk(AndroidCopyWalk *walk);

static bool android_copy_skipped(const char *name, void *ctx) {
    (void)name;
    ((AndroidCopyWalk *)ctx)->ok = false;
    return false;
}

static bool android_copy_entry(const char *name, bool is_dir, void *ctx) {
    AndroidCopyWalk *walk = ctx;
    char relative[NK_MAX_PATH];
    int n = snprintf(relative, sizeof(relative), "%s%s%s", walk->relative,
                     walk->relative[0] ? "/" : "", name);
    walk->ok = n > 0 && (size_t)n < sizeof(relative);
    if (walk->ok && is_dir) {
        /* A folder is on the list when a listed file is under it. */
        bool listed = false;
        for (size_t i = 0u; walk->artifacts && !listed && i < walk->artifacts->u.arr.count; i++) {
            const char *path = NULL;
            listed = package_string(obj_get(walk->artifacts->u.arr.items[i], "path"), &path) &&
                     strncmp(path, relative, (size_t)n) == 0 && path[n] == '/';
        }
        AndroidCopyWalk below = {walk->folder, relative, walk->artifacts, true};
        walk->ok = listed && android_copy_walk(&below);
    } else if (walk->ok) {
        walk->ok = walk->artifacts ? strcmp(relative, NK_AOT_COMPLETION_MANIFEST) == 0 ||
                                         package_completion_has_path(walk->artifacts, relative)
                                   : strcmp(relative, "title-input-identity.json") == 0;
    }
    return walk->ok;
}

static bool android_copy_walk(AndroidCopyWalk *walk) {
    char path[NK_MAX_PATH * 2];
    if (walk->relative[0] ? !package_join_path(path, sizeof(path), walk->folder, walk->relative)
                          : snprintf(path, sizeof(path), "%s", walk->folder) >= (int)sizeof(path))
        return false;
    return nk_platform_list_dir_report_skipped(path, android_copy_entry, android_copy_skipped, walk) &&
           walk->ok;
}

static const char *const s_android_copy_kinds[2] = {"packages", "title-input-identities"};

/* True when `base` still holds either of the disc's two folders. */
static bool android_copy_left(const char *base, const char *disc) {
    for (size_t i = 0u; i < 2u; i++) {
        char relative[48], path[NK_MAX_PATH * 2];
        snprintf(relative, sizeof(relative), "%s/%s", s_android_copy_kinds[i], disc);
        if (!package_join_path(path, sizeof(path), base, relative) || !nk_platform_path_missing(path)) return true;
    }
    return false;
}

/* True when `base` holds the disc's two folders, reached through no link, with the build whose
 * completion record has `digest` in them and nothing besides its own files. */
static bool android_copy_is_whole(const char *base, const char *disc, const char *digest) {
    char folders[2][NK_MAX_PATH * 2], path[NK_MAX_PATH * 2], error[128], actual[65];
    char *text = NULL;
    size_t length = 0u;
    for (size_t i = 0u; i < 2u; i++) {
        char parent[NK_MAX_PATH * 2];
        if (!package_join_path(parent, sizeof(parent), base, s_android_copy_kinds[i]) ||
            !package_join_path(folders[i], sizeof(folders[i]), parent, disc) ||
            package_path_is_symlink(parent) || package_path_is_symlink(folders[i]) ||
            !nk_platform_dir_exists(folders[i]) || !package_path_is_within(base, folders[i]))
            return false;
    }
    if (!package_direct_file(folders[0], NK_AOT_COMPLETION_MANIFEST, path, sizeof(path)) ||
        !package_read_json(path, 1024u * 1024u, NULL, &text, &length, error, sizeof(error)))
        return false;
    package_hash_bytes(text, length, actual);
    JsonNode *completion = json_parse(text, length, error, sizeof(error));
    free(text);
    const JsonNode *artifacts = completion ? obj_get(completion, "artifacts") : NULL;
    bool ok = artifacts && artifacts->type == JSON_ARRAY && strcmp(actual, digest) == 0;
    for (size_t i = 0u; ok && i < 2u; i++) {
        AndroidCopyWalk walk = {folders[i], "", i == 0u ? artifacts : NULL, true};
        ok = android_copy_walk(&walk);
    }
    if (completion) json_free(completion);
    return ok;
}

/* The disc's two folders from one base to another, both or neither. */
static bool android_copy_move(const char *from, const char *to, const char *disc) {
    char source[2][NK_MAX_PATH * 2], target[2][NK_MAX_PATH * 2];
    for (size_t i = 0u; i < 2u; i++) {
        char relative[48], parent[NK_MAX_PATH * 2];
        snprintf(relative, sizeof(relative), "%s/%s", s_android_copy_kinds[i], disc);
        if (!package_join_path(source[i], sizeof(source[i]), from, relative) ||
            !package_join_path(target[i], sizeof(target[i]), to, relative) ||
            !package_join_path(parent, sizeof(parent), to, s_android_copy_kinds[i]) ||
            !nk_platform_mkdir_p_private(parent)) return false;
    }
    if (nk_rename_noreplace_utf8(source[0], target[0]) != 0) return false;
    if (nk_rename_noreplace_utf8(source[1], target[1]) == 0) return true;
    (void)nk_rename_noreplace_utf8(target[0], source[0]);
    return false;
}

/* After an import that verified the build `digest` names and put it in place: the inbox's copy of
 * it goes, so the game is not stored twice (#4577), but only one this app unpacked itself (its
 * unpack record) that holds nothing except the package's own files. Any other copy stays whole,
 * and the title page says how much space it takes. The two folders leave the inbox before
 * anything in them is deleted: a killed run never leaves half a copy there, and what it leaves in
 * .unpack is cleared like an interrupted unpack's; between the two moves it leaves the small
 * identity folder, which that clearing takes too (android_copy_finish). They are checked again after
 * the move, so a file added meanwhile goes back with the rest. `stamp` is the copy's stamp from
 * before the import read it: another one now means that a file was written since, so it stays. What cannot
 * go back leaves .unpack, which the next start or file clears, for the inbox's `kept` folder,
 * which nothing clears. */
static void android_inbox_copy_remove(const char *inbox, const char *disc, const char *digest,
                                      const char *stamp) {
    char unpack[NK_MAX_PATH * 2], stage[NK_MAX_PATH * 2], record[NK_MAX_PATH * 2], leaf[24];
    char kept[NK_MAX_PATH * 2], target[NK_MAX_PATH * 2];
    if (!android_record_names(inbox, ANDROID_UNPACK_RECORDS, disc, digest)) return;
    if (!android_copy_is_whole(inbox, disc, digest)) {
        printf("[PLAYER] %s: the inbox copy holds other files too, so it stays.\n", disc);
        return;
    }
    /* Asked in the inbox, before the move: shared storage may number a moved file anew. */
    char now[65];
    if (!stamp[0] || !android_inbox_tree_stamp(inbox, disc, now) || strcmp(now, stamp) != 0) {
        printf("[PLAYER] %s: the inbox copy changed during the import, so it stays.\n", disc);
        return;
    }
    if (!package_join_path(unpack, sizeof(unpack), inbox, ".unpack") || !bundle_stage_name(leaf) ||
        !package_join_path(stage, sizeof(stage), unpack, leaf) ||
        !nk_platform_mkdir_p_private(stage)) return;
    bool whole = false;
    if (android_copy_move(inbox, stage, disc)) {
#if defined(NK_TITLE_MANIFEST_TEST_SEAMS)
        if (nk_title_manifest_test_inbox_copy_moved) nk_title_manifest_test_inbox_copy_moved(stage);
#endif
        whole = android_copy_is_whole(stage, disc, digest);
        if (whole) {
            if (android_record_path(inbox, ANDROID_UNPACK_RECORDS, disc, "", record, sizeof(record)))
                (void)nk_remove_utf8(record);
            printf("[PLAYER] %s: the inbox copy was imported and is removed.\n", disc);
        } else {
            (void)android_copy_move(stage, inbox, disc);
        }
    }
    if (!whole && android_copy_left(stage, disc)) {
        const bool out = package_join_path(kept, sizeof(kept), inbox, "kept") &&
                         package_join_path(target, sizeof(target), kept, leaf) &&
                         nk_platform_mkdir_p_private(kept) && nk_rename_noreplace_utf8(stage, target) == 0;
        fprintf(stderr, "[PLAYER] %s: the inbox copy could not be put back; it is in %s\n", disc,
                out ? target : stage);
    } else if (!nk_platform_remove_tree(stage, NULL))
        fprintf(stderr, "[PLAYER] %s: the inbox copy could not be removed.\n", disc);
    (void)nk_platform_remove_empty_dir(unpack);
}

bool nk_title_manifest_unpack_android_file(const char *file_path, const char *disc_id,
                                           const char *inbox, char *stamp, char *error,
                                           size_t error_size) {
    char disc[10], unpack[NK_MAX_PATH * 2] = "", stage[NK_MAX_PATH * 2];
    BundleEntry *entries = NULL;
    uint32_t count = 0u;
    uint64_t data_bytes = 0u;
    FILE *in = NULL;
    bool staged = false;
    BundleResult result = BUNDLE_NOT_A_FILE;
    if (error && error_size) error[0] = '\0';
    if (!file_path || !*file_path || !inbox || !*inbox ||
        !nk_manifest_normalize_disc_id(disc_id, disc)) goto done;
    int64_t size = nk_platform_get_file_size(file_path);
    in = size >= 0 ? nk_platform_open_regular_file(file_path) : NULL;
    if (!in) goto done;
    result = bundle_read_table(in, (uint64_t)size, disc, &entries, &count, &data_bytes);
    if (result != BUNDLE_OK) goto done;
    result = BUNDLE_WRITE_FAILED;
    char leaf[24];
    if (!package_join_path(unpack, sizeof(unpack), inbox, ".unpack") || !bundle_stage_name(leaf) ||
        !package_join_path(stage, sizeof(stage), unpack, leaf)) goto done;
    if (!bundle_set_unusable_aside(inbox, leaf)) {
        result = BUNDLE_BLOCKED;
        goto done;
    }
    if (!nk_platform_mkdir_p_private(inbox)) goto done;
    if (!bundle_recover(inbox, unpack)) goto done;
    /* A staging folder that cannot be deleted holds such a folder: it goes aside too. */
    if (!nk_platform_remove_tree(unpack, NULL) && !bundle_rename_aside(unpack, leaf)) goto done;
    if (!nk_platform_mkdir_p_private(stage)) goto done;
    staged = true;
    result = bundle_write_entries(in, entries, count, stage);
    if (result != BUNDLE_OK) goto done;
    /* The inbox's own reader decides that both records are there; Import's checks do the rest. */
    if (nk_title_manifest_inspect_inbox(stage, disc) != NK_INBOX_READY) {
        result = BUNDLE_DAMAGED;
        goto done;
    }
    /* Before the move, which keeps the files' metadata: in the inbox another build may already
       have taken this one's place. */
    if (stamp && !android_inbox_tree_stamp(stage, disc, stamp)) stamp[0] = '\0';
    result = !bundle_clear_way(inbox, disc, leaf) ? BUNDLE_BLOCKED
             : bundle_publish(inbox, stage, disc) ? BUNDLE_OK : BUNDLE_WRITE_FAILED;
    /* The copy is this app's own from here (#4577). Without the record it only stays in the inbox
       after Import; a record left from an earlier file names that file's build, not this one. */
    if (result == BUNDLE_OK && !android_unpack_record_write(inbox, disc))
        fprintf(stderr, "[PLAYER] The exported file's unpack record could not be written.\n");
done:
    if (in) fclose(in);
    free(entries);
    /* A failed rollback can leave the only complete copy here. */
    if (staged && (!bundle_recover(inbox, unpack) || !nk_platform_remove_tree(unpack, NULL)))
        fprintf(stderr, "[PLAYER] The exported file's staging folder could not be removed.\n");
    if (result != BUNDLE_OK) bundle_say(error, error_size, result);
    return result == BUNDLE_OK;
}

/* The game of a staged tree: the one folder in its `packages` or `title-input-identities`. */
static bool android_settle_disc(const char *name, bool is_dir, void *ctx) {
    char *disc = ctx, normalized[10];
    if (is_dir && nk_manifest_normalize_disc_id(name, normalized) && strcmp(name, normalized) == 0)
        snprintf(disc, sizeof(normalized), "%s", normalized);
    return disc[0] == '\0';
}

typedef struct {
    const char *inbox, *unpack;
    bool stopped; /* a test stopped the app here */
} AndroidCopyFinish;

static bool android_copy_finish_stops(AndroidCopyFinish *finish, const char *folder, int step) {
#if defined(NK_TITLE_MANIFEST_TEST_SEAMS)
    finish->stopped = nk_title_manifest_test_inbox_copy_finish &&
                      nk_title_manifest_test_inbox_copy_finish(folder, step);
#else
    (void)folder; (void)step;
#endif
    return finish->stopped;
}

/* A run killed between the two moves of android_inbox_copy_remove left the package here and the
 * identity folder in the inbox, where it is no use alone: it goes too. Only for the copy the unpack
 * record names, and only when nothing but its own file is in the folder. The folder is never moved
 * here, where everything is deleted: its one file goes, and then the folder if it is empty, so a
 * run killed at any point, or a file added meanwhile, takes no one else's file along. */
static bool android_copy_finish(const char *name, bool is_dir, void *ctx) {
    AndroidCopyFinish *finish = ctx;
    char stage[NK_MAX_PATH * 2], packages[NK_MAX_PATH * 2], relative[80], path[NK_MAX_PATH * 2];
    char parent[NK_MAX_PATH * 2], left[NK_MAX_PATH * 2], disc[10] = "", digest[65];
    if (!is_dir || !package_join_path(stage, sizeof(stage), finish->unpack, name) ||
        !package_join_path(packages, sizeof(packages), stage, "packages") ||
        !nk_platform_list_dir(packages, android_settle_disc, disc) || !disc[0]) return true;
    snprintf(relative, sizeof(relative), "packages/%s", disc);
    if (!package_join_path(path, sizeof(path), finish->inbox, relative) ||
        !nk_platform_path_missing(path)) return true;
    snprintf(relative, sizeof(relative), "packages/%s/%s", disc, NK_AOT_COMPLETION_MANIFEST);
    if (!package_join_path(path, sizeof(path), stage, relative) || !package_hash_file(path, digest) ||
        !android_record_names(finish->inbox, ANDROID_UNPACK_RECORDS, disc, digest)) return true;
    if (!package_join_path(parent, sizeof(parent), finish->inbox, "title-input-identities") ||
        !package_join_path(left, sizeof(left), parent, disc) || package_path_is_symlink(parent) ||
        package_path_is_symlink(left) || !nk_platform_dir_exists(left) ||
        !package_path_is_within(finish->inbox, left)) return true;
    AndroidCopyWalk walk = {left, "", NULL, true};
    if (!android_copy_walk(&walk)) return true;
    if (android_copy_finish_stops(finish, left, 1)) return false;
    if (!package_join_path(path, sizeof(path), left, "title-input-identity.json")) return true;
    (void)nk_remove_utf8(path);
    if (android_copy_finish_stops(finish, left, 2)) return false;
    if (nk_platform_remove_empty_dir(left) &&
        android_record_path(finish->inbox, ANDROID_UNPACK_RECORDS, disc, "", path, sizeof(path)))
        (void)nk_remove_utf8(path);
    return true;
}

void nk_title_manifest_clear_android_unpack(const char *inbox) {
    char unpack[NK_MAX_PATH * 2];
    if (!inbox || !*inbox || !package_join_path(unpack, sizeof(unpack), inbox, ".unpack") ||
        nk_platform_path_missing(unpack)) return;
    if (!bundle_recover(inbox, unpack)) {
        fprintf(stderr, "[PLAYER] An interrupted inbox replacement could not be put back. "
                        "Its files were kept.\n");
        return;
    }
    AndroidCopyFinish finish = {inbox, unpack, false};
    (void)nk_platform_list_dir(unpack, android_copy_finish, &finish);
    if (finish.stopped) return;
    if (!nk_platform_remove_tree(unpack, NULL))
        fprintf(stderr, "[PLAYER] An interrupted exported file's staging folder could not be removed.\n");
}

/* Import, or Replace (#4498): the inbox package is staged and checked exactly as Import checks
 * it, and the library changes only after that check passes. Replace swaps it for the installed
 * package: the old folder is moved into the staging folder (replaced), the new one into its place,
 * and the old one back if that second move fails; the staging folder, with the old build, goes last.
 * When the old build cannot be put back, staging is its only copy: it is kept, and the
 * reason names the folder. A staging folder a killed run left is settled at the next start
 * (nk_title_manifest_settle_android_imports). Saves and everything else in the library stay as
 * they are. */
#define ANDROID_IMPORT_PREFIX ".android-import-"
#define ANDROID_IMPORT_REPLACED "replaced"

/* Deletes a staging folder that holds no build anyone needs. A folder's files go in no order one can
 * rely on, and an app stopped with `replaced` still there and its game's number gone would leave up
 * to 2 GiB that no later start can judge. So the old build loses that name first, in one step:
 * from then on every later start deletes what is left. False when anything stays. */
static bool android_staging_remove(const char *staging) {
    char replaced[NK_MAX_PATH * 2], done[NK_MAX_PATH * 2];
    if (!package_join_path(replaced, sizeof(replaced), staging, ANDROID_IMPORT_REPLACED) ||
        !package_join_path(done, sizeof(done), staging, "old") ||
        (!nk_platform_path_missing(replaced) &&
         (nk_rename_noreplace_utf8(replaced, done) != 0 || !nk_platform_sync_dir(staging))))
        return false;
    return !android_replace_step_fails(ANDROID_REPLACE_CLEAN) && nk_platform_remove_tree(staging, NULL);
}

/* Take this before staging becomes visible, and keep it through the last move or
 * cleanup. A killed importer releases it even if the staging folder survives. */
typedef struct {
    NkFileLock file;
    char path[NK_MAX_PATH * 2];
    bool created;
} AndroidImportLock;

static bool android_import_lock(const char *root, AndroidImportLock *lock) {
    if (!root || !*root ||
        !package_join_path(lock->path, sizeof(lock->path), root, ".android-import.lock")) return false;
    lock->created = nk_platform_path_missing(lock->path);
    return nk_platform_file_lock_acquire(&lock->file, lock->path, 0u);
}

static void android_import_unlock(AndroidImportLock *lock) {
    /* As in disc import, remove our file while still holding the lock. */
    if (lock->created) (void)nk_remove_utf8(lock->path);
    nk_platform_file_lock_release(&lock->file);
}

static bool android_package_install(
    const char *inbox, const char *user_data_root, const char *disc_id,
    const char *title_id, bool is_experimental, const char *selected_executable,
    const char *disc_version, const char *iso_path, uint32_t player_abi_version,
    const NkGameEntry *game, NkAndroidDeclarationCheck check_declaration,
    bool replace, char *reason, size_t reason_size
) {
    const char *variant = game ? game->enhancement_package_id : "";
    char name[32 + NK_MAX_ENHANCEMENT_PACKAGE_ID];
    const char *failure = "ANDROID_IMPORT_NO_BUILD: The Android package inbox or library disc is "
                          "unavailable.";
    char disc[10], package_relative[32 + NK_MAX_ENHANCEMENT_PACKAGE_ID];
    char identity_parent_relative[40], identity_relative[80];
    char target[NK_MAX_PATH * 2], target_identity[NK_MAX_PATH * 2];
    char packages[NK_MAX_PATH * 2], identity_parent[NK_MAX_PATH * 2];
    char source[NK_MAX_PATH * 2], staging[NK_MAX_PATH] = "";
    char staged_package[NK_MAX_PATH * 2], staged_identity[NK_MAX_PATH * 2];
    char inbox_stamp[65] = "";
    uint8_t nonce[8];
    char leaf[40 + NK_MAX_ENHANCEMENT_PACKAGE_ID];
    bool created = false;
    AndroidImportLock lock;
    bool locked = false;
    bool keep_staging = false; /* it holds the only copy of the old build */
    bool placed = false; /* both of Replace's moves are done */
    char unreadable[NK_MAX_PATH] = ""; /* the file to copy that is missing or cannot be read */
    char profile[48] = "";
    if (!inbox || !*inbox || !iso_path || !*iso_path ||
        !nk_manifest_normalize_disc_id(disc_id, disc)) goto done;
    snprintf(package_relative, sizeof(package_relative), "packages/%s", disc);
    snprintf(identity_parent_relative, sizeof(identity_parent_relative), "title-input-identities/%s", disc);
    snprintf(identity_relative, sizeof(identity_relative), "%s/title-input-identity.json",
             identity_parent_relative);
    if (!package_join_path(source, sizeof(source), inbox, package_relative) ||
        !nk_platform_dir_exists(source) || package_path_is_symlink(source) ||
        !package_path_is_within(inbox, source)) goto done;
    if (!nk_title_manifest_package_dir_name(disc, variant, name, sizeof(name)) ||
        !package_variant_relative(disc, variant, package_relative, sizeof(package_relative))) goto done;
    if (!android_inbox_tree_stamp(inbox, disc, inbox_stamp)) inbox_stamp[0] = '\0';
    failure = NK_UI_STR(ADAPTER_IMPORT_STAGING);
    locked = android_import_lock(user_data_root, &lock);
    if (!locked) goto done;
    failure = replace ? NK_UI_STR(ADAPTER_REPLACE_NOTHING_INSTALLED)
                      : "ANDROID_IMPORT_INSTALLED: The Android package cannot be imported over an "
                        "existing library package.";
    if (!package_join_path(target, sizeof(target), user_data_root, package_relative) ||
        (replace ? !nk_platform_dir_exists(target) || package_path_is_symlink(target) ||
                       !package_path_is_within(user_data_root, target)
                 : !nk_title_manifest_no_variant(user_data_root, disc, variant))) goto done;
    if (is_experimental) snprintf(profile, sizeof(profile), "experimental/%s/profile.json", disc);
    failure = NK_UI_STR(ADAPTER_IMPORT_NO_SPACE);
    if (!package_import_fits(source, inbox, identity_relative, user_data_root,
                             is_experimental ? profile : NULL)) goto done;
    failure = NK_UI_STR(ADAPTER_IMPORT_STAGING);
    errno = 0; /* from here a full volume is named only by the step it stopped */
    if (!nk_platform_random_bytes(nonce, sizeof(nonce))) goto done;
    snprintf(leaf, sizeof(leaf), ANDROID_IMPORT_PREFIX "%02x%02x%02x%02x%02x%02x%02x%02x%s%s",
             (unsigned)nonce[0], (unsigned)nonce[1], (unsigned)nonce[2], (unsigned)nonce[3],
             (unsigned)nonce[4], (unsigned)nonce[5], (unsigned)nonce[6], (unsigned)nonce[7],
             variant[0] ? "-" : "", variant);
    if (!package_join_path(staging, sizeof(staging), user_data_root, leaf) ||
        !nk_platform_path_missing(staging) || !nk_platform_mkdir_p_private(staging)) goto done;
    created = true;
    failure = "ANDROID_IMPORT_COPY: Could not stage the inbox package and its title input identity.";
    if (!package_join_path(staged_package, sizeof(staged_package), staging, package_relative) ||
        !package_join_path(staged_identity, sizeof(staged_identity), staging, identity_relative) ||
        !package_import_artifacts(source, staged_package, unreadable) ||
        !package_import_copy(inbox, staging, identity_relative, unreadable))
        goto done;
    if (is_experimental) {
        failure = "ANDROID_IMPORT_PROFILE: Could not stage the library disc's experimental profile.";
        if (!package_import_copy(user_data_root, staging, profile, unreadable)) goto done;
    }
    NkRuntimePackageInfo info;
    char check_reason[1024];
    /* The title page's notice runs this same check on the inbox (#4498). */
    PackageImportCheck check = package_import_check(
        staging, user_data_root, disc, game, check_declaration, title_id, is_experimental,
        selected_executable, disc_version,
        iso_path, player_abi_version, NK_SOURCE_MEDIA_FULL, &info, NULL, check_reason,
        sizeof(check_reason));
    if (check != PACKAGE_IMPORT_OK) {
        failure = NULL; /* The shared check supplied the exact reason. */
        if (reason && reason_size && replace)
            snprintf(reason, reason_size, NK_UI_STR(ADAPTER_REPLACE_CHECK_FAILED), check_reason);
        else if (reason && reason_size)
            snprintf(reason, reason_size, "%s: %s",
                     check == PACKAGE_IMPORT_IDENTITY_CONFLICT ? "ANDROID_IMPORT_RECORD"
                                                               : "ANDROID_IMPORT_UNUSABLE",
                     check_reason);
        goto done;
    }
    failure = "ANDROID_IMPORT_SAVE: The inbox identity could not be installed.";
    errno = 0;
    if (!package_join_path(target_identity, sizeof(target_identity), user_data_root, identity_relative) ||
        !package_join_path(identity_parent, sizeof(identity_parent), user_data_root, identity_parent_relative) ||
        !package_import_install_identity(user_data_root, disc, staged_identity,
                                         target_identity, identity_parent)) goto done;
    failure = replace ? NK_UI_STR(ADAPTER_REPLACE_KEPT)
                      : "ANDROID_IMPORT_SAVE: The verified Android package could not be installed.";
    if (!package_join_path(packages, sizeof(packages), user_data_root, "packages") ||
        !nk_platform_mkdir_p_private(packages) || !package_path_is_within(user_data_root, packages) ||
        !nk_platform_sync_dir(user_data_root)) goto done;
    if (replace) {
        char replaced[NK_MAX_PATH * 2];
        if (!package_join_path(replaced, sizeof(replaced), staging, ANDROID_IMPORT_REPLACED) ||
            android_replace_step_fails(ANDROID_REPLACE_ASIDE) ||
            nk_rename_noreplace_utf8(target, replaced) != 0)
            goto done;
        if (android_replace_step_fails(ANDROID_REPLACE_IN) ||
            nk_rename_noreplace_utf8(staged_package, target) != 0) {
            /* The old build goes back where it was. */
            if (!android_replace_step_fails(ANDROID_REPLACE_BACK) &&
                nk_rename_noreplace_utf8(replaced, target) == 0) {
                (void)nk_platform_sync_dir(packages);
                goto done;
            }
            /* That failed too: the game is left without a build, the checked new one is still
               in the inbox for Import, and staging holds the only copy of the old one. Staging
               is kept, without its copy of the new build, and the reason names the folder. */
            keep_staging = true;
            (void)nk_platform_sync_dir(packages);
            (void)nk_platform_sync_dir(staging);
            if (!nk_platform_remove_tree(staged_package, NULL))
                fprintf(stderr, "[PLAYER] Android package replace: the staged new build could "
                                "not be removed.\n");
            fprintf(stderr, "[PLAYER] Android package replace: the old build is kept in %s\n",
                    replaced);
            failure = NULL;
            if (reason && reason_size)
                snprintf(reason, reason_size, NK_UI_STR(ADAPTER_REPLACE_LOST), replaced);
            goto done;
        }
        /* Both moves are done: from here the new build is in place, and a failure says so. */
        failure = NK_UI_STR(ADAPTER_REPLACE_UNCONFIRMED);
        placed = true;
        if (android_replace_step_fails(ANDROID_REPLACE_SYNC) || !nk_platform_sync_dir(packages))
            goto done;
    } else {
        /* What a stopped removal left moves into the staging folder, which goes whatever happens. */
        char leftover[NK_MAX_PATH * 2];
        if (package_dir_leftover(target) &&
            (!package_join_path(leftover, sizeof(leftover), staging, "leftover") ||
             nk_rename_noreplace_utf8(target, leftover) != 0)) goto done;
        if (nk_rename_noreplace_utf8(staged_package, target) != 0 || !nk_platform_sync_dir(packages))
            goto done;
    }
    /* The package is in place: a record that cannot be written only leaves the title page
       without it, which reads as before (#4942). */
    if (!android_record_write(user_data_root, ANDROID_IMPORT_RECORDS, name, info.completion_digest))
        fprintf(stderr, "[PLAYER] The Android package import record could not be written.\n");
    android_inbox_copy_remove(inbox, disc, info.completion_digest, inbox_stamp);
    if (reason && reason_size) reason[0] = '\0';
    if (!android_staging_remove(staging))
        fprintf(stderr, "[PLAYER] Android package import staging could not be removed.\n");
    android_import_unlock(&lock);
    return true;

done:
    if (failure && !unreadable[0] && !placed && package_import_volume_full())
        failure = NK_UI_STR(ADAPTER_IMPORT_NO_SPACE);
    if (created && !keep_staging && !android_staging_remove(staging))
        fprintf(stderr, "[PLAYER] Android package import staging could not be removed.\n");
    if (locked) android_import_unlock(&lock);
    if (failure && reason && reason_size) {
        if (unreadable[0]) snprintf(reason, reason_size, NK_UI_STR(ADAPTER_IMPORT_FILE_FORMAT), unreadable);
        else snprintf(reason, reason_size, "%s", failure);
    }
    return false;
}

typedef struct {
    char (*names)[40 + NK_MAX_ENHANCEMENT_PACKAGE_ID];
    size_t count, capacity;
} AndroidSettle;

static bool android_settle_name(const char *name, bool is_dir, void *ctx) {
    AndroidSettle *settle = ctx;
    static const char hex[] = "0123456789abcdef";
    const size_t prefix = sizeof(ANDROID_IMPORT_PREFIX) - 1u;
    if (!is_dir || strncmp(name, ANDROID_IMPORT_PREFIX, prefix) != 0 ||
        strspn(name + prefix, hex) != 16u) return true;
    /* The suffix keeps recovery tied to the version moved aside, even after the new one moved in. */
    const char *suffix = name + prefix + 16u;
    if (*suffix && (*suffix != '-' || !nk_title_manifest_enhancement_variant_valid(suffix + 1)))
        return true;
    if (settle->count == settle->capacity) {
        const size_t capacity = settle->capacity ? settle->capacity * 2u : 4u;
        void *grown = realloc(settle->names, capacity * sizeof(*settle->names));
        if (!grown) return false;
        settle->names = grown;
        settle->capacity = capacity;
    }
    snprintf(settle->names[settle->count++], sizeof(*settle->names), "%s", name);
    return true;
}

/* The build a replace had set aside in `staging` goes back when its game has none installed. The
 * game is the one folder in the staging's title-input-identities, which every import makes before
 * it moves anything. False when it is the only copy left and could not be put back. */
static bool android_settle_replaced(const char *user_data_root, const char *staging, const char *variant) {
    char name[32 + NK_MAX_ENHANCEMENT_PACKAGE_ID];
    char disc[10] = "", identities[NK_MAX_PATH * 2], replaced[NK_MAX_PATH * 2];
    char packages[NK_MAX_PATH * 2], target[NK_MAX_PATH * 2];
    if (!package_join_path(replaced, sizeof(replaced), staging, ANDROID_IMPORT_REPLACED)) return false;
    if (nk_platform_path_missing(replaced)) return true;
    if (!package_join_path(identities, sizeof(identities), staging, "title-input-identities") ||
        !nk_platform_list_dir(identities, android_settle_disc, disc) || !disc[0] ||
        !package_join_path(packages, sizeof(packages), user_data_root, "packages") ||
        !nk_title_manifest_package_dir_name(disc, variant, name, sizeof(name)) ||
        !package_join_path(target, sizeof(target), packages, name)) return false;
    if (nk_platform_dir_exists(target)) return true;   /* a build is in: the old one goes */
    if (!nk_platform_path_missing(target) || !nk_platform_mkdir_p_private(packages) ||
        nk_rename_noreplace_utf8(replaced, target) != 0) return false;
    (void)nk_platform_sync_dir(packages);
    fprintf(stderr, "[PLAYER] %s: the build an interrupted replace had set aside is back.\n", disc);
    return true;
}

void nk_title_manifest_settle_android_imports(const char *user_data_root) {
    AndroidSettle settle = {NULL, 0u, 0u};
    AndroidImportLock lock;
    if (!android_import_lock(user_data_root, &lock)) return;
    (void)nk_platform_list_dir(user_data_root, android_settle_name, &settle);
    for (size_t i = 0u; i < settle.count; ++i) {
        char staging[NK_MAX_PATH];
        if (!package_join_path(staging, sizeof(staging), user_data_root, settle.names[i])) continue;
        const char *suffix = settle.names[i] + sizeof(ANDROID_IMPORT_PREFIX) - 1u + 16u;
        if (!android_settle_replaced(user_data_root, staging, *suffix ? suffix + 1 : NULL))
            fprintf(stderr, "[PLAYER] Android package import: the old build in %s could not be put "
                            "back; it is kept there.\n", staging);
        else if (!android_staging_remove(staging))
            fprintf(stderr, "[PLAYER] An interrupted import's folder could not be removed.\n");
    }
    free(settle.names);
    android_import_unlock(&lock);
}

bool nk_title_manifest_install_android_package(
    const char *inbox, const char *root, const NkGameEntry *game, uint32_t player_abi_version,
    NkAndroidDeclarationCheck check, bool replace, char *reason, size_t reason_size) {
    if (!game || !check || !memchr(game->enhancement_package_id, '\0', sizeof(game->enhancement_package_id)))
        return false;
    return android_package_install(inbox, root, game->disc_id, game->title_id, game->is_experimental,
                                   game->selected_executable, game->disc_version, game->iso_path,
                                   player_abi_version, game, check, replace, reason, reason_size);
}

bool nk_title_manifest_import_android_package(
    const char *inbox, const char *user_data_root, const char *disc_id,
    const char *title_id, bool is_experimental, const char *selected_executable,
    const char *disc_version, const char *iso_path, uint32_t player_abi_version,
    char *reason, size_t reason_size
) {
    return android_package_install(inbox, user_data_root, disc_id, title_id, is_experimental,
                                   selected_executable, disc_version, iso_path,
                                   player_abi_version, NULL, NULL, false, reason, reason_size);
}

bool nk_title_manifest_replace_android_package(
    const char *inbox, const char *user_data_root, const char *disc_id,
    const char *title_id, bool is_experimental, const char *selected_executable,
    const char *disc_version, const char *iso_path, uint32_t player_abi_version,
    char *reason, size_t reason_size
) {
    return android_package_install(inbox, user_data_root, disc_id, title_id, is_experimental,
                                   selected_executable, disc_version, iso_path,
                                   player_abi_version, NULL, NULL, true, reason, reason_size);
}

/* -----------------------------------------------------------------------------
 * Package build identity: which Nakagawa built a package
 * -------------------------------------------------------------------------- */

/* The relative paths (forward slashes) a source-tree digest covers, collected
 * before any file is read so they can be hashed in one sorted order. */
typedef struct {
    char **paths;
    size_t count;
    size_t capacity;
    bool failed;
} PackageSourceList;

typedef struct {
    PackageSourceList *list;
    char **pending;          /* directories still to list, relative */
    size_t pending_count;
    size_t pending_capacity;
    const char *parent;      /* the relative directory being listed */
    bool all_files;          /* assets/vfpu: every file, whatever its suffix */
} PackageSourceWalk;

static char *package_source_copy(const char *text) {
    size_t length = strlen(text);
    char *copy = (char *)malloc(length + 1u);
    if (copy) memcpy(copy, text, length + 1u);
    return copy;
}

static char *package_source_join(const char *parent, const char *name) {
    return nk_shared_path_join_alloc(parent, name, '/', NK_SHARED_PATH_JOIN_ALWAYS, 0u);
}

/* Takes ownership of item, which may be NULL (an allocation that failed). */
static bool package_source_push(char ***items, size_t *count, size_t *capacity, char *item) {
    if (!item) return false;
    if (*count == *capacity) {
        size_t grown = *capacity ? *capacity * 2u : 256u;
        char **resized = (char **)realloc(*items, grown * sizeof(char *));
        if (!resized) {
            free(item);
            return false;
        }
        *items = resized;
        *capacity = grown;
    }
    (*items)[(*count)++] = item;
    return true;
}

/* Python's Path.suffix: the text from the last dot when that dot neither
 * starts nor ends the name, compared without case as source_tree_digest's
 * suffix.lower() does. */
static bool package_source_suffix_counts(const char *name) {
    static const char * const suffixes[] = {
        ".c", ".h", ".cpp", ".hpp", ".inc", ".comp", ".vert", ".frag", NULL
    };
    const char *dot = strrchr(name, '.');
    if (!dot || dot == name || dot[1] == '\0') return false;
    for (size_t i = 0; suffixes[i]; i++) {
        if (nk_ascii_casecmp(dot, suffixes[i]) == 0) return true;
    }
    return false;
}

static bool package_source_walk_entry(const char *name, bool is_dir, void *ctx) {
    PackageSourceWalk *walk = (PackageSourceWalk *)ctx;
    bool pushed;
    if (is_dir) {
        pushed = package_source_push(&walk->pending, &walk->pending_count,
                                     &walk->pending_capacity,
                                     package_source_join(walk->parent, name));
    } else if (walk->all_files || package_source_suffix_counts(name)) {
        pushed = package_source_push(&walk->list->paths, &walk->list->count,
                                     &walk->list->capacity,
                                     package_source_join(walk->parent, name));
    } else {
        return true;
    }
    if (!pushed) walk->list->failed = true;
    return pushed;
}

static bool package_source_absolute(const char *source_root, const char *relative,
                                    char *out, size_t out_size) {
    char sep = nk_platform_path_separator();
    int written = snprintf(out, out_size, "%s%c%s", source_root, sep, relative);
    if (written <= 0 || (size_t)written >= out_size) return false;
    if (sep != '/') {
        for (char *p = out; *p; p++) {
            if (*p == '/') *p = sep;
        }
    }
    return true;
}

/* Collect every counted file under source_root/base. A missing base adds
 * nothing, as the Python digest skips a directory that is not there. */
static void package_source_collect(const char *source_root, const char *base,
                                   bool all_files, PackageSourceList *list) {
    char absolute[NK_MAX_PATH * 2];
    if (list->failed) return;
    if (!package_source_absolute(source_root, base, absolute, sizeof(absolute))) {
        list->failed = true;
        return;
    }
    if (!nk_platform_dir_exists(absolute)) return;
    /* assets/vfpu counts only as a real directory (is_dir and not is_symlink). */
    if (all_files && package_path_is_symlink(absolute)) return;
    PackageSourceWalk walk;
    memset(&walk, 0, sizeof(walk));
    walk.list = list;
    walk.all_files = all_files;
    if (!package_source_push(&walk.pending, &walk.pending_count, &walk.pending_capacity,
                             package_source_copy(base))) {
        list->failed = true;
    }
    while (walk.pending_count > 0 && !list->failed) {
        char *directory = walk.pending[--walk.pending_count];
        walk.parent = directory;
        if (!package_source_absolute(source_root, directory, absolute, sizeof(absolute)) ||
            !nk_platform_list_dir(absolute, package_source_walk_entry, &walk)) {
            list->failed = true;
        }
        free(directory);
    }
    while (walk.pending_count > 0) free(walk.pending[--walk.pending_count]);
    free(walk.pending);
}

typedef struct {
    const char *source_root;
    PackageSourceList *list;
} PackageBuildRuleWalk;

/* The "mk/<name>.mk" glob: the files directly in mk/ whose name ends in .mk, symlinks left out,
 * as Path.glob gives them to source_tree_digest. */
static bool package_build_rule_entry(const char *name, bool is_dir, void *ctx) {
    PackageBuildRuleWalk *walk = (PackageBuildRuleWalk *)ctx;
    char relative[NK_MAX_PATH];
    char absolute[NK_MAX_PATH * 2];
    size_t length = strlen(name);
    if (is_dir || length <= 3u || nk_ascii_casecmp(name + length - 3u, ".mk") != 0) return true;
    int written = snprintf(relative, sizeof(relative), "mk/%s", name);
    if (written <= 0 || (size_t)written >= sizeof(relative) ||
        !package_source_absolute(walk->source_root, relative, absolute, sizeof(absolute))) {
        walk->list->failed = true;
        return false;
    }
    if (package_path_is_symlink(absolute)) return true;
    if (!package_source_push(&walk->list->paths, &walk->list->count, &walk->list->capacity,
                             package_source_copy(relative))) {
        walk->list->failed = true;
        return false;
    }
    return true;
}

static void package_source_collect_build_rules(const char *source_root, PackageSourceList *list) {
    char absolute[NK_MAX_PATH * 2];
    if (list->failed) return;
    if (!package_source_absolute(source_root, "mk", absolute, sizeof(absolute))) {
        list->failed = true;
        return;
    }
    if (!nk_platform_dir_exists(absolute)) return;
    PackageBuildRuleWalk walk = {source_root, list};
    if (!nk_platform_list_dir(absolute, package_build_rule_entry, &walk)) list->failed = true;
}

static int package_source_compare(const void *left, const void *right) {
    return strcmp(*(const char * const *)left, *(const char * const *)right);
}

/* The digest below reads the files one after another, in order. Defender scans each file it holds
 * no verdict for as it is opened (nk_platform_file_open_threads), which is seconds for the hundreds
 * of files here after an update or new definitions. So where that applies every file is opened once
 * first, side by side, and the digest then finds the verdicts made (#4820). Nothing depends on these
 * opens: a file that cannot be opened fails in the digest. Eight threads, not more: this runs while
 * the launcher starts. */
#define PACKAGE_SOURCE_OPEN_THREADS 8u

typedef struct {
    const char *source_root;
    char *const *paths;
} PackageSourceOpenAhead;

#if defined(NK_TITLE_MANIFEST_TEST_SEAMS)
static size_t s_test_source_open_threads;
static void (*s_test_source_open_hook)(bool entering);

void nk_title_manifest_test_source_opens(size_t threads, void (*hook)(bool entering)) {
    s_test_source_open_threads = threads;
    s_test_source_open_hook = hook;
}
#endif

static void package_source_open_one(void *ctx, size_t slot) {
    const PackageSourceOpenAhead *job = (const PackageSourceOpenAhead *)ctx;
    char absolute[NK_MAX_PATH * 2];
    if (manifest_cancelled() ||
        !package_source_absolute(job->source_root, job->paths[slot], absolute, sizeof(absolute))) {
        return;
    }
#if defined(NK_TITLE_MANIFEST_TEST_SEAMS)
    if (s_test_source_open_hook) s_test_source_open_hook(true);
#endif
    FILE *file = nk_fopen_utf8(absolute, "rb");
    if (file) fclose(file);
#if defined(NK_TITLE_MANIFEST_TEST_SEAMS)
    if (s_test_source_open_hook) s_test_source_open_hook(false);
#endif
}

static void package_source_open_ahead(const char *source_root, const PackageSourceList *list) {
    size_t threads = nk_platform_file_open_threads(list->count, PACKAGE_SOURCE_OPEN_THREADS);
#if defined(NK_TITLE_MANIFEST_TEST_SEAMS)
    if (s_test_source_open_threads) threads = s_test_source_open_threads;
#endif
    if (threads < 2u) return;
    PackageSourceOpenAhead job = {source_root, list->paths};
    (void)nk_platform_run_slots(list->count, threads, package_source_open_one, &job);
}

/* source_tree_digest in tools/nk_core/package_cache.py, byte for byte: the
 * sorted relative paths (code point order, which is UTF-8 byte order), each
 * followed by NUL, the file's bytes and NUL. */
static bool package_runtime_source_digest(const char *source_root, char out_hex[65]) {
    /* RUNTIME_SOURCE_DIRECTORIES and RUNTIME_BUILD_RULE_GLOBS (the Makefile and mk/<name>.mk). */
    static const char * const source_dirs[] = {"src/rt", "src/core", "src/ui", "third_party/clay",
                                               "third_party/fidelityfx_sdk",
                                               "third_party/portable-snippets",
                                               "third_party/stb", "third_party/xbrz", NULL};
    static const uint8_t nul = 0;
    PackageSourceList list;
    char absolute[NK_MAX_PATH * 2];
    memset(&list, 0, sizeof(list));
    if (package_source_absolute(source_root, "Makefile", absolute, sizeof(absolute)) &&
        nk_platform_file_exists(absolute) && !nk_platform_dir_exists(absolute) &&
        !package_path_is_symlink(absolute) &&
        !package_source_push(&list.paths, &list.count, &list.capacity,
                             package_source_copy("Makefile"))) {
        list.failed = true;
    }
    package_source_collect_build_rules(source_root, &list);
    for (size_t i = 0; source_dirs[i]; i++) {
        package_source_collect(source_root, source_dirs[i], false, &list);
    }
    package_source_collect(source_root, "assets/vfpu", true, &list);
    bool ok = !list.failed;
    if (ok && list.count > 1) {
        qsort(list.paths, list.count, sizeof(char *), package_source_compare);
    }
    if (ok) package_source_open_ahead(source_root, &list);
    NkSha256 ctx;
    nk_sha256_init(&ctx);
    uint8_t *buffer = ok ? (uint8_t *)malloc(65536u) : NULL;
    if (!buffer) ok = false;
    for (size_t i = 0; ok && i < list.count; i++) {
        FILE *file = NULL;
        if (!package_source_absolute(source_root, list.paths[i], absolute, sizeof(absolute)) ||
            (file = nk_fopen_utf8(absolute, "rb")) == NULL) {
            ok = false;
            break;
        }
        nk_sha256_update(&ctx, (const uint8_t *)list.paths[i], strlen(list.paths[i]));
        nk_sha256_update(&ctx, &nul, 1u);
        size_t count;
        while ((count = fread(buffer, 1, 65536u, file)) != 0) {
            if (manifest_cancelled()) {
                ok = false;
                break;
            }
            nk_sha256_update(&ctx, buffer, count);
        }
        if (ferror(file)) ok = false;
        fclose(file);
        nk_sha256_update(&ctx, &nul, 1u);
    }
    free(buffer);
    for (size_t i = 0; i < list.count; i++) free(list.paths[i]);
    free(list.paths);
    if (!ok) return false;
    package_identity_finish(&ctx, out_hex);
    return true;
}

/* Repository paths in package_cache.ANALYZER_SOURCES order, checked by test_title_manifest_parity. */
static const char * const PACKAGE_ANALYZER_SOURCES[] = {
    "tools/analyze.py", "tools/analyze_cfg.py", "tools/build_profile.py", "tools/code_capture.py",
    "tools/codegen_hst_stubs.py", "tools/compat_overrides.py", "tools/elf_bounds.py",
    "tools/enhancement_package.py", "tools/entry_frame_balance.py", "tools/gen_nidnames.py",
    "tools/host_stubs.py", "tools/imports.py", "tools/lowering_plan.py", "tools/miss_seeds.py",
    "tools/nid_name_proof.py", "tools/prx_reloc_model.py", "tools/prxload.py",
    "tools/psp_import_table.py", "tools/timing_package.py", "tools/title_manifest.py",
    "tools/nid_corpus.json", "src/rt/hle_evidence.h",
};

/* The digest package_cache.analyzer_sources_sha256 gives: SHA-256 over each source's name, NUL,
 * the lowercase hex SHA-256 of its bytes, NUL. False when a file is missing or unreadable. */
static bool package_analyzer_sources_digest(const char *source_root, char out_hex[65]) {
    static const uint8_t nul = 0;
    NkSha256 ctx;
    nk_sha256_init(&ctx);
    for (size_t i = 0;
         i < sizeof(PACKAGE_ANALYZER_SOURCES) / sizeof(PACKAGE_ANALYZER_SOURCES[0]); i++) {
        const char *name = PACKAGE_ANALYZER_SOURCES[i];
        char absolute[NK_MAX_PATH * 2];
        char file_hex[65];
        if (!package_source_absolute(source_root, name, absolute, sizeof(absolute)) ||
            !nk_platform_file_exists(absolute) || !package_hash_file(absolute, file_hex)) {
            return false;
        }
        nk_sha256_update(&ctx, (const uint8_t *)name, strlen(name));
        nk_sha256_update(&ctx, &nul, 1u);
        nk_sha256_update(&ctx, (const uint8_t *)file_hex, 64u);
        nk_sha256_update(&ctx, &nul, 1u);
    }
    package_identity_finish(&ctx, out_hex);
    return true;
}

bool nk_title_manifest_source_build_identity(const char *source_root,
                                             NkPackageBuildIdentity *out) {
    static const char * const tools[] = {
        "tools/codegen.py", "tools/title_codegen_plan.py"
    };
    char absolute[NK_MAX_PATH * 2];
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (!source_root || !*source_root || !nk_platform_dir_exists(source_root)) return false;
    char *const targets[] = {out->codegen_sha256, out->planner_sha256};
    for (size_t i = 0; i < sizeof(tools) / sizeof(tools[0]); i++) {
        if (!package_source_absolute(source_root, tools[i], absolute, sizeof(absolute)) ||
            !nk_platform_file_exists(absolute) || !package_hash_file(absolute, targets[i])) {
            memset(out, 0, sizeof(*out));
            return false;
        }
    }
    if (!package_analyzer_sources_digest(source_root, out->analyzer_sha256) ||
        !package_runtime_source_digest(source_root, out->runtime_source_digest)) {
        memset(out, 0, sizeof(*out));
        return false;
    }
    return true;
}

/* The package.json of one package of a game, parsed; NULL when there is none to read. */
static JsonNode *package_read_package_json(const char *user_data_root, const char *disc_id,
                                           const char *enhancement_package_id) {
    char package_relative[NK_MAX_DISC_ID_LEN + NK_MAX_ENHANCEMENT_PACKAGE_ID + 32];
    char package_root[NK_MAX_PATH * 2];
    char resolved_root[NK_MAX_PATH * 2];
    char package_path[NK_MAX_PATH * 2];
    char *text = NULL;
    size_t length = 0;
    char error[160] = "";
    if (!user_data_root || !*user_data_root ||
        !package_variant_relative(disc_id, enhancement_package_id, package_relative,
                                  sizeof(package_relative))) return NULL;
    if (!package_join_path(package_root, sizeof(package_root), user_data_root,
                           package_relative) ||
        !nk_platform_dir_exists(package_root) ||
        !nk_platform_absolute_path(package_root, resolved_root, sizeof(resolved_root)) ||
        !package_path_is_within(user_data_root, resolved_root) ||
        !package_direct_file(resolved_root, "package.json", package_path,
                             sizeof(package_path)) ||
        !package_read_json(package_path, NK_MANIFEST_MAX_BYTES, NULL, &text, &length,
                           error, sizeof(error))) return NULL;
    JsonNode *package = json_parse(text, length, error, sizeof(error));
    free(text);
    return package;
}

/* The identity of a package that records the source media it was built from, else NULL. */
static const JsonNode *package_recorded_media_identity(const JsonNode *package) {
    char error[320] = "";
    const JsonNode *identity = obj_get(package, "title_input_identity");
    const JsonNode *media = obj_get(identity, "source_media");
    return package_validate_title_input_identity(identity, error, sizeof(error)) &&
           media && media->type == JSON_OBJECT ? identity : NULL;
}

bool nk_title_manifest_aot_package_records_disc(const char *user_data_root, const char *disc_id,
                                                const char *enhancement_package_id) {
    JsonNode *package = package_read_package_json(user_data_root, disc_id, enhancement_package_id);
    if (!package) return false;
    bool recorded = package_recorded_media_identity(package) != NULL;
    json_free(package);
    return recorded;
}

bool nk_title_manifest_aot_package_source_disc(const char *user_data_root, const char *disc_id,
                                               const char *enhancement_package_id,
                                               const char *iso_path, bool *matches) {
    char error[320] = "";
    if (!matches) return false;
    *matches = false;
    if (!iso_path || !*iso_path) return false;
    JsonNode *package = package_read_package_json(user_data_root, disc_id, enhancement_package_id);
    if (!package) return false;
    const JsonNode *identity = package_recorded_media_identity(package);
    bool recorded = identity != NULL;
    if (recorded) {
        *matches = package_validate_live_source_media(iso_path, identity, NK_SOURCE_MEDIA_FULL,
                                                      error, sizeof(error));
    }
    json_free(package);
    return recorded;
}

bool nk_title_manifest_aot_package_build_identity(const char *user_data_root,
                                                  const char *disc_id,
                                                  const char *enhancement_package_id,
                                                  NkPackageBuildIdentity *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    JsonNode *package = package_read_package_json(user_data_root, disc_id, enhancement_package_id);
    if (!package) return false;
    const JsonNode *cache = obj_get(package, "cache");
    const JsonNode *key = obj_get(cache, "key");
    const JsonNode *aot = obj_get(obj_get(key, "aot"), "components");
    const JsonNode *native = obj_get(obj_get(key, "native"), "components");
    const JsonNode *options = obj_get(cache, "codegen_options");
    const char *runtime_source = NULL;
    const char *analyzer = NULL;
    const char *codegen = NULL;
    const char *planner = NULL;
    bool ok = package->type == JSON_OBJECT &&
        package_sha256(obj_get(native, "runtime_source_digest"), &runtime_source) &&
        package_sha256(obj_get(aot, "analyzer_sha256"), &analyzer) &&
        package_sha256(obj_get(aot, "codegen_sha256"), &codegen) &&
        package_sha256(obj_get(options, "planner_sha256"), &planner);
    if (ok) {
        memcpy(out->runtime_source_digest, runtime_source, 65);
        memcpy(out->analyzer_sha256, analyzer, 65);
        memcpy(out->codegen_sha256, codegen, 65);
        memcpy(out->planner_sha256, planner, 65);
    }
    json_free(package);
    return ok;
}

bool nk_package_build_identity_equal(const NkPackageBuildIdentity *a,
                                     const NkPackageBuildIdentity *b) {
    return a && b &&
        strcmp(a->runtime_source_digest, b->runtime_source_digest) == 0 &&
        strcmp(a->analyzer_sha256, b->analyzer_sha256) == 0 &&
        strcmp(a->codegen_sha256, b->codegen_sha256) == 0 &&
        strcmp(a->planner_sha256, b->planner_sha256) == 0;
}
