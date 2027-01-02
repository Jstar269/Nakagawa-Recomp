// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors
// Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
// Modified by Nakagawa Recomp contributors, 2026-08-11.
// See NOTICE.md for upstream lineage and modification provenance.
// Derived from PPSSPP (https://github.com/hrydgard/ppsspp), GPL-2.0-or-later
// Copyright (c) 2012- PPSSPP Project and contributors

/* Host data: the data-root lookup that serves files extracted from XB archives (#223, #298), and
 * the /DATA/FONT list. Extracted from hle.c on 2026-10-31 (#307). */

#include "hle_internal.h"
#include "nk_psp_keystore.h"
#include "replay_checkpoint.h" /* sr_savestate_user_write (#2146) */
#include "ge_scene.h"
#include "nk_memstick_layout.h"   /* the saves claims record (#2744) */
#include "../ui/nk_ui_text.h"

/* The SR_IOLOG and SR_FONTLOG switches, read once (hle_env_switch): sceIoOpen and sceIoIoctl
 * test them on every call. */
static int data_io_log_on(void) {
    static int enabled = -1;
    return hle_env_switch(&enabled, "SR_IOLOG");
}
static int data_font_log_on(void) {
    static int enabled = -1;
    return hle_env_switch(&enabled, "SR_FONTLOG");
}

#define SREG_OVERLAY_MAX_BYTES (1024u * 1024u)

static int sreg_add_font_int(int cat, const char *name, uint32_t value) {
    int node = sreg_add(cat, name, SREG_TYPE_INT, 4u, SREG_NODE_DEFAULT | SREG_NODE_READONLY);
    if (node >= 0) sreg_put_le32(s_sreg_nodes[node].value, value);
    return node;
}

static int sreg_add_font_str(int cat, const char *name, const char *value) {
    size_t bytes = strlen(value) + 1u; /* a string key's size is its value and the NUL */
    int node = sreg_add(cat, name, SREG_TYPE_STR, (uint32_t)bytes, SREG_NODE_DEFAULT | SREG_NODE_READONLY);
    if (node >= 0) memcpy(s_sreg_nodes[node].value, value, bytes);
    return node;
}

static int sreg_add_font_info(int prop, uint32_t index, const SrFontRegistryInfo *f) {
    char name[SREG_NAME_BYTES];
    int cat;
    snprintf(name, sizeof(name), "INFO%u", index);
    cat = sreg_add(prop, name, SREG_TYPE_DIR, 0u, SREG_NODE_DEFAULT | SREG_NODE_READONLY);
    return cat >= 0 &&
           sreg_add_font_int(cat, "h_size", (uint32_t)f->h_size) >= 0 &&
           sreg_add_font_int(cat, "v_size", (uint32_t)f->v_size) >= 0 &&
           sreg_add_font_int(cat, "h_resolution", (uint32_t)f->h_resolution) >= 0 &&
           sreg_add_font_int(cat, "v_resolution", (uint32_t)f->v_resolution) >= 0 &&
           sreg_add_font_int(cat, "weight", f->weight) >= 0 &&
           sreg_add_font_int(cat, "family_code", f->family_code) >= 0 &&
           sreg_add_font_int(cat, "style", f->style) >= 0 &&
           sreg_add_font_int(cat, "sub_style", f->sub_style) >= 0 &&
           sreg_add_font_int(cat, "language_code", f->language_code) >= 0 &&
           sreg_add_font_int(cat, "region_code", f->region_code) >= 0 &&
           sreg_add_font_int(cat, "country_code", f->country_code) >= 0 &&
           sreg_add_font_str(cat, "font_name", f->font_name) >= 0 &&
           sreg_add_font_str(cat, "file_name", f->file_name) >= 0 &&
           sreg_add_font_int(cat, "extra_attributes", f->extra_attributes) >= 0 &&
           sreg_add_font_int(cat, "expire_date", f->expire_date) >= 0;
}

void sreg_build_font_registry(void) {
    const uint8_t flags = SREG_NODE_DEFAULT | SREG_NODE_READONLY;
    Flash0Sources sources;
    uint32_t err = 0, absent_named = 0;
    int font, prop = -1, ok;
    flash0_font_sources(&sources);
    font = sreg_walk("/DATA/FONT", 1, flags, &err, NULL);
    ok = font >= 0 &&
         sreg_add_font_str(font, "path_name", sr_flash0_font_registry_path_name()) >= 0 &&
         sreg_add_font_int(font, "num_fonts", SR_FONT_REGISTRY_COUNT) >= 0 &&
         (prop = sreg_add(font, "PROPERTY", SREG_TYPE_DIR, 0u, flags)) >= 0;
    for (uint32_t index = 0; ok && index < SR_FONT_REGISTRY_COUNT; index++) {
        SrFontRegistryInfo info;
        SrFontRegistryStatus status = sr_flash0_font_registry_info(&sources, index, &info);
        if (status != SR_FONT_REGISTRY_PRESENT) {
            /* One line per slot: a missing Latin slot would otherwise name sixteen indices. */
            NkFontSlot slot = NK_FONT_SLOT_JAPANESE;
            if (sr_flash0_font_registry_slot(index, &slot) && !(absent_named & (1u << (unsigned)slot))) {
                absent_named |= 1u << (unsigned)slot;
                fprintf(stderr, "sceReg: the font indices of the %s slot (from %u) are absent from "
                                "/DATA/FONT: %s\n", sr_flash0_font_slot_label(slot), index,
                        sr_flash0_font_registry_status_text(status));
            }
            continue;
        }
        if (data_font_log_on())
            fprintf(stderr, "sceReg: font index %u is served from the %s source as %s%s%s\n", index,
                    info.source, info.file_name,
                    info.served_as_regular ? " (its measured bold or italic style is served as regular)" : "",
                    info.served_as_other_family
                        ? " (its measured family is served by a face of the other family)" : "");
        ok = sreg_add_font_info(prop, index, &info);
    }
    if (!ok) {
        /* A partial list would tell the guest a different story than the served fonts: serve none. */
        for (uint32_t i = 0; i < SREG_MAX_NODES; i++)
            if (s_sreg_nodes[i].id && (s_sreg_nodes[i].flags & SREG_NODE_READONLY)) sreg_free_node((int)i);
        fprintf(stderr, "sceReg: /DATA/FONT could not be built (no free registry nodes); the font "
                        "list is not served\n");
    }
}

/* The overlay file: SR_SYSTEM_REGISTRY when set, else <data root>/registry/system.json, where the
 * data root is SR_USER_DATA_ROOT (the root the launcher resolved, so portable mode and
 * --user-data-root reach the game process) or, with that unset or empty, the platform's per-user
 * directory. NULL when neither resolves, or when a variable is set but unusable (unreadable, or a
 * relative SR_USER_DATA_ROOT): falling back to the default file then would silently write somewhere
 * the user did not choose. */
char *sreg_overlay_path(void) {
    char *env = NULL, *path, *root_utf8 = NULL;
    wchar_t *configured = NULL, *root = NULL;
    char dir[4096];
    char sep = nk_platform_path_separator();
    int present = 0, root_present = 0;
    size_t need;
    if (!sr_utf8_env_alloc(L"SR_SYSTEM_REGISTRY", &env, &present)) return NULL;
    if (present && env && env[0]) return env;
    free(env);
    if (sr_vsh_model) return NULL;  /* Never inherit a game's generated identity. */
    if (!sr_wide_env_alloc(L"SR_USER_DATA_ROOT", &configured, &root_present)) return NULL;
    if (root_present && configured && configured[0]) {
        int valid = sr_wide_configured_root_wide_alloc(configured, &root) &&
                    sr_wide_to_utf8_alloc(root, &root_utf8) && strlen(root_utf8) < sizeof(dir);
        free(configured);
        free(root);
        if (!valid) {
            free(root_utf8);
            return NULL;
        }
        snprintf(dir, sizeof(dir), "%s", root_utf8);
        free(root_utf8);
    } else {
        free(configured);
        if (!nk_platform_resolve_app_data_dir(dir, sizeof(dir))) return NULL;
    }
    need = strlen(dir) + sizeof("/registry/system.json");
    path = (char *)malloc(need);
    if (!path) return NULL;
    snprintf(path, need, "%s%cregistry%csystem.json", dir, sep, sep);
    return path;
}

/* Read the overlay file: SREG_READ_OK with a NUL-terminated copy, SREG_READ_ABSENT when there is
 * no file, SREG_READ_INVALID when it is larger than the size bound, and SREG_READ_UNREADABLE when
 * it cannot be opened or read now (or there is no memory to read it). *why names the last two. */
SregReadResult sreg_read_file(const char *path, char **out, size_t *len_out, char *why, size_t why_len) {
    FILE *f;
    char *buf;
    size_t got;
    int failed;
    *out = NULL;
    *len_out = 0;
    if (!nk_platform_file_exists(path)) return SREG_READ_ABSENT;
    f = nk_fopen_utf8(path, "rb");
    if (!f) {
        snprintf(why, why_len, "the file cannot be opened");
        return SREG_READ_UNREADABLE;
    }
    buf = (char *)malloc((size_t)SREG_OVERLAY_MAX_BYTES + 1u);
    if (!buf) {
        fclose(f);
        snprintf(why, why_len, "no memory to read it");
        return SREG_READ_UNREADABLE;
    }
    got = fread(buf, 1u, (size_t)SREG_OVERLAY_MAX_BYTES + 1u, f);
    failed = ferror(f);
    fclose(f);
    if (failed) {
        free(buf);
        snprintf(why, why_len, "the file cannot be read");
        return SREG_READ_UNREADABLE;
    }
    if (got > SREG_OVERLAY_MAX_BYTES) {
        free(buf);
        snprintf(why, why_len, "the file is larger than 1 MiB");
        return SREG_READ_INVALID;
    }
    buf[got] = '\0';
    *out = buf;
    *len_out = got;
    return SREG_READ_OK;
}

int sreg_hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

uint32_t sreg_type_from_name(const char *name) {
    if (strcmp(name, "int") == 0) return SREG_TYPE_INT;
    if (strcmp(name, "str") == 0) return SREG_TYPE_STR;
    if (strcmp(name, "bin") == 0) return SREG_TYPE_BIN;
    return 0;
}

const char *sreg_type_name(uint32_t type) {
    return type == SREG_TYPE_INT ? "int" : type == SREG_TYPE_STR ? "str" : "bin";
}

/* ---- Data-root lookup: serve files extracted from XB archives ------------------------
 *
 * The development workflow extracts packed XB archive members under
 * <SR_DATAROOT>/<archive>.xb[0-9].d/<relative-path>. To serve those files through
 * h_IoOpen / h_IoGetstat we build a sorted relative-path -> host-path cache by
 * walking the explicitly configured data root. Lookup is then O(log N).
 * The cache is published only after the walk, sort, expected-count, and
 * enumerated-size checks succeed; an enumeration or allocation failure destroys
 * the temporary table and permanently fails the data-root route. The actual
 * file open is deferred until the guest requests an entry and fails closed if
 * the indexed host path is no longer readable.
 *
 * SR_DATAROOT is supplied by the native launcher's validated title filesystem
 * binding. Without it, the generic runtime does not infer a title directory.
 */

SrAssetIndex s_data_index;
SrArchiveVfs s_archive_vfs;
char *s_data_root_utf8;
int s_data_archive_mode;
atomic_int s_data_state;

/* Extracted-data route states. The historical numeric values 0-3 are part of
 * the observable behavior of this file; DISABLED (4) is the terminal state for
 * runs whose profile declares no extracted-data census and for which no
 * operator configured SR_DATAROOT.
 *
 * Production order is: sr_host_data_prepare() runs ONCE, synchronously, on the
 * startup thread BEFORE any guest execution exists (see driver.c). Guest-time
 * lookups therefore only ever consume a TERMINAL state; a non-terminal
 * observation after guest start means preparation was skipped or is still
 * running, and the lookup fails closed with ONE bounded diagnostic rather than
 * building the index on the scheduler thread (the historical early-boot stall)
 * or spinning. */
#define SR_DATA_STATE_UNINITIALIZED 0
#define SR_DATA_STATE_INITIALIZING  1
#define SR_DATA_STATE_FAILED        3
#define SR_DATA_STATE_DISABLED      4

/* SR_DATA_EXPECTED_COUNT is now title_config owned; see runtime_bindings.expected_data_file_count */

#ifdef SR_HLE_THREAD_SELFTEST
/* Test-build-only white-box counters for the preparation contract. Production
 * builds compile none of this. */
static unsigned long s_data_test_walk_calls;         /* directories enumerated */
static unsigned long s_data_test_build_attempts;     /* census attempts total */
static unsigned long s_data_test_builds_after_guest; /* attempts after guest start */
/* Enumeration WORK, counted rather than timed. `names` is every directory entry
 * the census retrieved (".", ".." and real children alike); `probes` is the
 * per-file readability open that precedes publication. With the walk count these
 * are the deterministic O(n) evidence for the census: a wall clock measures the
 * host filesystem and the machine's load, so a load-sensitive scaling bound is a
 * flaky correctness gate rather than a scaling proof. */
static unsigned long long s_data_test_scan_names;    /* directory entries read */
static atomic_ullong s_data_test_scan_probes;        /* per-file readability opens, on any thread */
static int s_data_test_guest_started;
static int s_data_test_pace_ms;                      /* per-directory pacing hook */
/* Archive discovery calls this with each directory it is about to open, so a test can
 * remove one between the walk pushing it and opening it, as a concurrent delete would. */
static void (*s_data_test_archive_walk_hook)(const wchar_t *dir);
/* The loose read's last refusal (#3744), so a test can tell a file proven outside the root
 * from one whose final path could not be read; and the Windows queries of that path to fail
 * (SR_DATA_FINAL_PATH_*, #4483). */
static int s_data_test_loose_refusal;
static int s_data_test_fail_final_path;
/* The Windows opens of archive discovery (#4813) and of the walk's readability check (#4820): a
 * pause inside each open, so a test can see opens overlap, and the most seen in flight at once. */
#ifdef _WIN32
static int s_data_test_open_pace_ms;
static volatile LONG s_data_test_opens_active;
static volatile LONG s_data_test_opens_peak;
static int s_data_test_open_threads;        /* 0: chosen from the processor count */
static int s_data_test_fail_parallel_open;  /* 1-based slot a parallel open reports as out of memory */
static int s_data_test_fail_helper_start;   /* 1: no helper thread starts */
static long s_data_test_helpers_started;    /* helpers the last parallel open started */
static long s_data_test_retry_held;         /* archives still held when one-at-a-time took over; -1 none */
static long s_data_test_retry_mounts;       /* mounts in the index when it took over */
static long s_data_test_retry_capacity;     /* mount and index slots allocated when it took over */
#endif
#endif
/* Per-phase wall time of the one-time index preparation, reported on one stderr line in
 * every build. The developer route has measured 77-270 s here on a real ~59k-file tree
 * while a synthetic 60k tree takes about 2.5 s, so the phase split is the evidence needed
 * to tell an algorithmic cost from a host filesystem cost. Six tick reads, once per boot. */
enum {
    SR_DATA_TEST_PHASE_ARCHIVE_DISCOVER,
    SR_DATA_TEST_PHASE_PRIMARY_WALK,
    SR_DATA_TEST_PHASE_LOOSE_WALK,
    SR_DATA_TEST_PHASE_FINALIZE,
    SR_DATA_TEST_PHASE_VALIDATE,
    SR_DATA_TEST_PHASE_PUBLISH,
    SR_DATA_TEST_PHASE_COUNT
};
static uint64_t s_data_test_phase_ms[SR_DATA_TEST_PHASE_COUNT];
#define SR_DATA_TEST_PHASE_START(name) ((name) = sr_host_monotonic_ms())
#define SR_DATA_TEST_PHASE_STOP(phase, name) \
    (s_data_test_phase_ms[(phase)] += sr_host_monotonic_ms() - (name))
static void data_report_phases(void) {
    const uint64_t *ms = s_data_test_phase_ms;
    fprintf(stderr, "host_data: phase_ms archive_discover=%llu walk=%llu loose_walk=%llu "
                    "finalize=%llu validate=%llu publish=%llu\n",
            (unsigned long long)ms[SR_DATA_TEST_PHASE_ARCHIVE_DISCOVER],
            (unsigned long long)ms[SR_DATA_TEST_PHASE_PRIMARY_WALK],
            (unsigned long long)ms[SR_DATA_TEST_PHASE_LOOSE_WALK],
            (unsigned long long)ms[SR_DATA_TEST_PHASE_FINALIZE],
            (unsigned long long)ms[SR_DATA_TEST_PHASE_VALIDATE],
            (unsigned long long)ms[SR_DATA_TEST_PHASE_PUBLISH]);
}
/* SR_DATA_EXPECTED_COUNT legacy define removed: use sr_title_config_expected_data_file_count() */

static char *data_rel_join(const char *prefix, const char *name) {
    return sr_utf8_join_alloc(prefix, name, '/');
}

#define SR_DATA_MAX_LOOSE_ROOTS 16u
#define SR_DATA_MAX_LOOSE_ROOT_EXCLUDES 2u
typedef struct {
    wchar_t *host_wide;
    char *host_utf8;
    char *mount;
    uint32_t precedence;
    int skip_primary_root;
    char exclude[SR_DATA_MAX_LOOSE_ROOT_EXCLUDES][241];
    size_t exclude_count;
} SrDataLooseRoot;

static SrDataLooseRoot s_data_loose_roots[SR_DATA_MAX_LOOSE_ROOTS];
static size_t s_data_loose_root_count;

static int data_relative_path_equal(const char *a, const char *b) {
    return a && b && strlen(a) == strlen(b) &&
           sr_vfs_strnicmp(a, b, strlen(a)) == 0;
}

static void data_loose_roots_clear(void) {
    for (size_t i = 0; i < s_data_loose_root_count; i++) {
        free(s_data_loose_roots[i].host_wide);
        free(s_data_loose_roots[i].host_utf8);
        free(s_data_loose_roots[i].mount);
        memset(&s_data_loose_roots[i], 0, sizeof(s_data_loose_roots[i]));
    }
    s_data_loose_root_count = 0;
}

static int data_loose_mount_valid(const char *mount) {
    if (!mount) return 0;
    if (!mount[0]) return 1;
    const char *part = mount;
    for (const char *p = mount;; p++) {
        if (*p == '/' || *p == '\0') {
            size_t len = (size_t)(p - part);
            if (len == 0u || (len == 1u && part[0] == '.') ||
                (len == 2u && part[0] == '.' && part[1] == '.')) return 0;
            for (size_t i = 0; i < len; i++) {
                char c = part[i];
                if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                      (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')) return 0;
            }
            if (!*p) break;
            part = p + 1;
        }
    }
    return 1;
}

static int data_wide_path_overlaps(const wchar_t *a, const wchar_t *b) {
    size_t a_len = wcslen(a), b_len = wcslen(b);
    while (a_len > 1u && (a[a_len - 1u] == L'/' || a[a_len - 1u] == L'\\')) a_len--;
    while (b_len > 1u && (b[b_len - 1u] == L'/' || b[b_len - 1u] == L'\\')) b_len--;
    size_t common = a_len < b_len ? a_len : b_len;
    for (size_t i = 0; i < common; i++) {
        wchar_t ca = a[i], cb = b[i];
        if (ca == L'/') ca = L'\\';
        if (cb == L'/') cb = L'\\';
        if (ca >= L'A' && ca <= L'Z') ca = (wchar_t)(ca + (L'a' - L'A'));
        if (cb >= L'A' && cb <= L'Z') cb = (wchar_t)(cb + (L'a' - L'A'));
        if (ca != cb) return 0;
    }
    if (a_len == b_len) return 1;
    return a_len < b_len ? (b[common] == L'/' || b[common] == L'\\')
                         : (a[common] == L'/' || a[common] == L'\\');
}

static int data_wide_path_equal(const wchar_t *a, const wchar_t *b) {
    if (!a || !b) return a == b;
    size_t a_len = wcslen(a), b_len = wcslen(b);
    while (a_len > 1u && (a[a_len - 1u] == L'/' || a[a_len - 1u] == L'\\')) a_len--;
    while (b_len > 1u && (b[b_len - 1u] == L'/' || b[b_len - 1u] == L'\\')) b_len--;
    if (a_len != b_len) return 0;
    for (size_t i = 0; i < a_len; i++) {
        wchar_t ca = a[i], cb = b[i];
        if (ca == L'/') ca = L'\\';
        if (cb == L'/') cb = L'\\';
        if (ca >= L'A' && ca <= L'Z') ca = (wchar_t)(ca + (L'a' - L'A'));
        if (cb >= L'A' && cb <= L'Z') cb = (wchar_t)(cb + (L'a' - L'A'));
        if (ca != cb) return 0;
    }
    return 1;
}

static int data_parse_precedence(const wchar_t *text, uint32_t *out) {
    if (!text || !text[0] || !out) return 0;
    uint32_t value = 0;
    for (const wchar_t *p = text; *p; p++) {
        if (*p < L'0' || *p > L'9') return 0;
        uint32_t digit = (uint32_t)(*p - L'0');
        if (value > (65535u - digit) / 10u) return 0;
        value = value * 10u + digit;
    }
    *out = value;
    return 1;
}

static int data_parse_boolean_flag(const wchar_t *text, int *out) {
    if (!text || !out) return 0;
    if (wcscmp(text, L"0") == 0) *out = 0;
    else if (wcscmp(text, L"1") == 0) *out = 1;
    else return 0;
    return 1;
}

static int data_loose_root_parse(const wchar_t *primary_root) {
    data_loose_roots_clear();
    wchar_t *serialized = NULL;
    int present = 0;
    if (!sr_wide_env_alloc(L"SR_LOOSE_CONTENT_ROOTS", &serialized, &present)) return 0;
    if (!present || !serialized || !serialized[0]) {
        free(serialized);
        return 1;
    }
    size_t serialized_len = wcslen(serialized);
    if (serialized_len > 32767u || !primary_root) {
        fprintf(stderr, "host_data: loose-content binding exceeds its limit\n");
        free(serialized);
        return 0;
    }
    wchar_t *primary_parent = NULL;
    if (!sr_wide_parent_alloc(primary_root, &primary_parent)) {
        free(serialized);
        return 0;
    }
    int ok = 1;
    wchar_t *cursor = serialized;
    wchar_t *serialized_end = serialized + serialized_len;
    while (cursor < serialized_end && ok) {
        wchar_t *line_end = wcschr(cursor, L'\n');
        if (!line_end) line_end = serialized_end;
        wchar_t saved_end = *line_end;
        *line_end = L'\0';
        if (line_end > cursor && line_end[-1] == L'\r') line_end[-1] = L'\0';
        wchar_t *fields[5u + SR_DATA_MAX_LOOSE_ROOT_EXCLUDES] = {0};
        size_t field_count = 1u;
        fields[0] = cursor;
        for (wchar_t *p = cursor; *p; p++) {
            if (*p == L'\t') {
                *p = L'\0';
                if (field_count >= sizeof(fields) / sizeof(fields[0])) {
                    ok = 0;
                    break;
                }
                fields[field_count++] = p + 1;
            }
        }
        if (!ok || !cursor[0] || (field_count != 3u && field_count < 5u)) {
            ok = 0;
        } else {
            uint32_t precedence = 0;
            size_t mount_len = wcslen(fields[1]);
            char mount[241];
            if (mount_len > 240u || !data_parse_precedence(fields[2], &precedence)) {
                ok = 0;
            } else {
                for (size_t i = 0; i < mount_len; i++) {
                    if ((uint32_t)fields[1][i] > 0x7fu) { ok = 0; break; }
                    mount[i] = (char)fields[1][i];
                }
                mount[mount_len] = '\0';
                if (ok && !data_loose_mount_valid(mount)) ok = 0;
            }
            int legacy_row = field_count == 3u;
            int skip_primary = 0;
            char excludes[SR_DATA_MAX_LOOSE_ROOT_EXCLUDES][241] = {{0}};
            size_t exclude_count = 0u;
            if (!legacy_row) {
                uint32_t declared_excludes = 0u;
                if (!data_parse_boolean_flag(fields[3], &skip_primary) ||
                    !data_parse_precedence(fields[4], &declared_excludes) ||
                    declared_excludes > SR_DATA_MAX_LOOSE_ROOT_EXCLUDES ||
                    field_count != 5u + declared_excludes) {
                    ok = 0;
                } else {
                    exclude_count = declared_excludes;
                    for (size_t exclude_index = 0; exclude_index < exclude_count; exclude_index++) {
                        const wchar_t *field = fields[5u + exclude_index];
                        size_t exclude_len = wcslen(field);
                        if (exclude_len == 0u || exclude_len > 240u) { ok = 0; break; }
                        for (size_t char_index = 0; char_index < exclude_len; char_index++) {
                            if ((uint32_t)field[char_index] > 0x7fu) { ok = 0; break; }
                            excludes[exclude_index][char_index] = (char)field[char_index];
                        }
                        excludes[exclude_index][exclude_len] = '\0';
                        if (ok && !data_loose_mount_valid(excludes[exclude_index])) ok = 0;
                        for (size_t previous = 0; previous < exclude_index && ok; previous++) {
                            if (data_relative_path_equal(excludes[previous],
                                                         excludes[exclude_index]))
                                ok = 0;
                        }
                        if (!ok) break;
                    }
                }
            }
            wchar_t *host_wide = NULL;
            char *host_utf8 = NULL;
            if (ok && (!cursor[0] || wcschr(cursor, L'\t') ||
                       !sr_wide_configured_root_wide_alloc(cursor, &host_wide) ||
                       !sr_wide_to_utf8_alloc(host_wide, &host_utf8))) ok = 0;
            if (ok) {
#ifdef _WIN32
                DWORD attributes = GetFileAttributesW(host_wide);
                if (attributes == INVALID_FILE_ATTRIBUTES ||
                    !(attributes & FILE_ATTRIBUTE_DIRECTORY) ||
                    (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) ok = 0;
#else
                struct stat st, link;
                if (lstat(host_utf8, &link) != 0 || S_ISLNK(link.st_mode) ||
                    stat(host_utf8, &st) != 0 || !S_ISDIR(st.st_mode)) ok = 0;
#endif
            }
            if (ok) {
                int same_parent = data_wide_path_equal(host_wide, primary_parent);
                int overlaps_primary = data_wide_path_overlaps(host_wide, primary_root);
                if (legacy_row) skip_primary = same_parent;
                if ((overlaps_primary && !same_parent) ||
                    (skip_primary && !same_parent) || (same_parent && !skip_primary)) ok = 0;
                for (size_t i = 0; i < s_data_loose_root_count && ok; i++) {
                    if (data_wide_path_overlaps(host_wide, s_data_loose_roots[i].host_wide))
                        ok = 0;
                    if (s_data_loose_roots[i].precedence == precedence) ok = 0;
                }
            }
            if (ok && s_data_loose_root_count < SR_DATA_MAX_LOOSE_ROOTS) {
                SrDataLooseRoot *root = &s_data_loose_roots[s_data_loose_root_count++];
                root->host_wide = host_wide; host_wide = NULL;
                root->host_utf8 = host_utf8; host_utf8 = NULL;
                root->mount = sr_asset_index_strdup(mount);
                root->precedence = precedence;
                root->skip_primary_root = skip_primary;
                root->exclude_count = exclude_count;
                memcpy(root->exclude, excludes, sizeof(root->exclude));
                if (!root->mount) ok = 0;
            } else if (ok) {
                ok = 0;
            }
            free(host_wide);
            free(host_utf8);
        }
        if (!ok) {
            fprintf(stderr, "host_data: loose-content binding is malformed, overlapping, or unavailable\n");
            break;
        }
        cursor = (saved_end == L'\n') ? line_end + 1 : serialized_end;
    }
    free(primary_parent);
    free(serialized);
    if (!ok) {
        data_loose_roots_clear();
        return 0;
    }
    for (size_t i = 1; i < s_data_loose_root_count; i++) {
        size_t j = i;
        while (j > 0 && s_data_loose_roots[j].precedence <
                            s_data_loose_roots[j - 1].precedence) {
            SrDataLooseRoot swap = s_data_loose_roots[j];
            s_data_loose_roots[j] = s_data_loose_roots[j - 1];
            s_data_loose_roots[j - 1] = swap;
            j--;
        }
    }
    return 1;
}

typedef struct {
    wchar_t *host;
    char *rel;
} DataWalkDir;

static int data_walk_push(DataWalkDir **stack, size_t *count, size_t *capacity,
                          wchar_t *host, char *rel) {
    if (!stack || !count || !capacity || !host || *count == SIZE_MAX) return 0;
    if (*count == *capacity) {
        size_t next = *capacity ? *capacity : 16u;
        while (next <= *count) {
            if (next > SIZE_MAX / 2u) return 0;
            next *= 2u;
        }
        if (next > SIZE_MAX / sizeof(**stack)) return 0;
        DataWalkDir *grown = (DataWalkDir *)realloc(*stack, next * sizeof(**stack));
        if (!grown) return 0;
        *stack = grown;
        *capacity = next;
    }
    (*stack)[(*count)++] = (DataWalkDir){host, rel};
    return 1;
}

#ifdef _WIN32
#define DATA_OPEN_THREADS_MAX 16u

/* The threads to open `count` files on (nk_platform_file_open_threads). */
static size_t data_open_threads(size_t count) {
    size_t threads = nk_platform_file_open_threads(count, DATA_OPEN_THREADS_MAX);
#ifdef SR_HLE_THREAD_SELFTEST
    if (s_data_test_open_threads > 0) threads = (size_t)s_data_test_open_threads;
#endif
    return threads;
}

static void data_open_all(size_t count, size_t threads, void (*open_one)(void *ctx, size_t slot),
                          void *ctx) {
#ifdef SR_HLE_THREAD_SELFTEST
    if (s_data_test_fail_helper_start) threads = 1u;
#endif
    size_t started = nk_platform_run_slots(count, threads, open_one, ctx);
#ifdef SR_HLE_THREAD_SELFTEST
    s_data_test_helpers_started = (long)started;
#else
    (void)started;
#endif
}

#ifdef SR_HLE_THREAD_SELFTEST
static void data_test_open_enter(void) {
    LONG active = InterlockedIncrement(&s_data_test_opens_active);
    for (LONG peak = InterlockedCompareExchange(&s_data_test_opens_peak, 0, 0); active > peak;
         peak = InterlockedCompareExchange(&s_data_test_opens_peak, 0, 0)) {
        if (InterlockedCompareExchange(&s_data_test_opens_peak, active, peak) == peak) break;
    }
    if (s_data_test_open_pace_ms > 0) sr_host_sleep_ms(s_data_test_open_pace_ms);
}
static void data_test_open_leave(void) { InterlockedDecrement(&s_data_test_opens_active); }
#endif

/* The regular files a walk found, opened once each before the index is published so that one the
 * guest could not open refuses the whole index. They are opened together after the walk: one at a
 * time, a tree of thousands of files Defender has no verdict for costs about 10 ms each (#4820). */
typedef struct {
    wchar_t **paths;
    DWORD *errors;
    size_t count, capacity;
} DataProbeList;

static int data_probe_push(DataProbeList *list, wchar_t *path) {
    if (list->count == list->capacity) {
        size_t next = list->capacity ? list->capacity * 2u : 64u;
        if (next > SIZE_MAX / sizeof(*list->paths) || next < list->capacity) return 0;
        wchar_t **grown = (wchar_t **)realloc(list->paths, next * sizeof(*grown));
        if (!grown) return 0;
        list->paths = grown;
        list->capacity = next;
    }
    list->paths[list->count++] = path;
    return 1;
}

static void data_probe_one(void *ctx, size_t slot) {
    DataProbeList *list = (DataProbeList *)ctx;
#ifdef SR_HLE_THREAD_SELFTEST
    data_test_open_enter();
    atomic_fetch_add_explicit(&s_data_test_scan_probes, 1u, memory_order_relaxed);
#endif
    HANDLE probe = CreateFileW(list->paths[slot], GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    list->errors[slot] = probe == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
    if (probe != INVALID_HANDLE_VALUE) CloseHandle(probe);
#ifdef SR_HLE_THREAD_SELFTEST
    data_test_open_leave();
#endif
}

/* 1 when every listed file opened. */
static int data_probe_all(DataProbeList *list) {
    if (list->count == 0u) return 1;
    list->errors = (DWORD *)calloc(list->count, sizeof(*list->errors));
    if (!list->errors) {
        fprintf(stderr, "host_data: readability-check allocation failed\n");
        return 0;
    }
    data_open_all(list->count, data_open_threads(list->count), data_probe_one, list);
    for (size_t i = 0; i < list->count; i++) {
        if (list->errors[i] == ERROR_SUCCESS) continue;
        fprintf(stderr, "host_data: indexed file readability check failed (entry=%zu error=%lu)\n",
                i, list->errors[i]);
        return 0;
    }
    return 1;
}

static void data_probe_free(DataProbeList *list) {
    for (size_t i = 0; i < list->count; i++) free(list->paths[i]);
    free(list->paths);
    free(list->errors);
}
#endif

static int data_loose_path_excluded(const char *relative,
                                   const char exclude_paths[][241],
                                   size_t exclude_count) {
    if (!relative || !exclude_paths) return 0;
    for (size_t i = 0; i < exclude_count; i++) {
        if (data_relative_path_equal(relative, exclude_paths[i])) return 1;
    }
    return 0;
}

/* Iterative depth-first walk of `root`, recording every regular file's relative
 * path and absolute host path.  An explicit heap stack keeps a crafted 32k
 * extended path from consuming the host thread's call stack.
 *
 * `skip_top_name` (optional) names the primary root directly under `root`.
 * `exclude_paths` name additional root-relative paths that are not entered.
 * `mount` affects guest keys only; the walk stack always keeps host-relative
 * paths so exclusions do not depend on the guest namespace prefix. */
#ifdef _WIN32
static int data_walk(const wchar_t *root, const char *mount,
                     const wchar_t *skip_top_name,
                     const char exclude_paths[][241], size_t exclude_count,
                     SrAssetIndex *index, uint32_t precedence) {
    if (!root || !mount || !index || exclude_count > SR_DATA_MAX_LOOSE_ROOT_EXCLUDES ||
        (exclude_count != 0u && !exclude_paths)) return 0;
    DataWalkDir *stack = NULL;
    size_t stack_count = 0, stack_capacity = 0;
    size_t root_len = wcslen(root);
    if (root_len == SIZE_MAX || root_len + 1u > SIZE_MAX / sizeof(wchar_t)) return 0;
    wchar_t *initial_host = (wchar_t *)malloc((root_len + 1u) * sizeof(*initial_host));
    char *initial_rel = sr_asset_index_strdup("");
    if (!initial_host || !initial_rel) {
        free(initial_host);
        free(initial_rel);
        return 0;
    }
    memcpy(initial_host, root, (root_len + 1u) * sizeof(*initial_host));
    if (!data_walk_push(&stack, &stack_count, &stack_capacity, initial_host, initial_rel)) {
        free(initial_host);
        free(initial_rel);
        free(stack);
        return 0;
    }

    int ok = 1;
    DataProbeList probes = {0};
    while (ok && stack_count != 0u) {
        DataWalkDir current = stack[--stack_count];
#ifdef SR_HLE_THREAD_SELFTEST
        /* Test-only pacing: proves the census COMPLETES before the guest-start
         * boundary when the hook placement is correct (a placement proof, not a
         * speed proof). Production builds never pace. */
        if (s_data_test_pace_ms > 0) sr_host_sleep_ms(s_data_test_pace_ms);
        s_data_test_walk_calls++;
#endif
        wchar_t *pattern = NULL;
        if (!sr_wide_join_alloc(current.host, L"*", &pattern)) {
            fprintf(stderr, "host_data: failed to construct enumeration pattern\n");
            free(current.host);
            free(current.rel);
            ok = 0;
            break;
        }
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(pattern, &fd);
        DWORD first_error = h == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
        free(pattern);
        if (h == INVALID_HANDLE_VALUE) {
            fprintf(stderr, "host_data: enumeration failed (error=%lu)\n", first_error);
            free(current.host);
            free(current.rel);
            ok = 0;
            break;
        }

        for (;;) {
#ifdef SR_HLE_THREAD_SELFTEST
            s_data_test_scan_names++;
#endif
            if (!(fd.cFileName[0] == L'.' && (fd.cFileName[1] == L'\0' ||
                                              (fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0')))) {
                char *name = NULL;
                char *child_rel = NULL;
                wchar_t *child_host = NULL;
                char *host_utf8 = NULL;
                char *key = NULL;
                if (!sr_wide_to_utf8_alloc(fd.cFileName, &name) ||
                    !(child_rel = data_rel_join(current.rel, name)) ||
                    !sr_wide_join_alloc(current.host, fd.cFileName, &child_host)) {
                    fprintf(stderr, "host_data: path conversion/join failed during enumeration\n");
                    ok = 0;
                } else if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                    if (skip_top_name && current.rel[0] == '\0' &&
                        _wcsicmp(fd.cFileName, skip_top_name) == 0) {
                        /* The primary data root is walked separately. */
                    } else if (data_loose_path_excluded(child_rel, exclude_paths,
                                                        exclude_count)) {
                        /* Excluded directories are never pushed onto the walk stack. */
                    } else if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
                        fprintf(stderr, "host_data: refusing reparse-point directory\n");
                        ok = 0;
                    } else if (!data_walk_push(&stack, &stack_count, &stack_capacity,
                                               child_host, child_rel)) {
                        fprintf(stderr, "host_data: directory-stack allocation failed\n");
                        ok = 0;
                    } else {
                        child_host = NULL;
                        child_rel = NULL;
                    }
                } else if (data_loose_path_excluded(child_rel, exclude_paths,
                                                    exclude_count)) {
                    /* An excluded file is not indexed or opened. */
                } else if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
                    fprintf(stderr, "host_data: refusing reparse-point file\n");
                    ok = 0;
                } else if (!sr_wide_to_utf8_alloc(child_host, &host_utf8)) {
                    fprintf(stderr, "host_data: host-path conversion failed during enumeration\n");
                    ok = 0;
                } else if (!data_probe_push(&probes, child_host)) {
                    fprintf(stderr, "host_data: readability-check allocation failed\n");
                    ok = 0;
                } else {
                    child_host = NULL;
                }
                if (ok && host_utf8) {
                    int variant = -1;
                    uint64_t file_size = ((uint64_t)fd.nFileSizeHigh << 32) |
                                         (uint64_t)fd.nFileSizeLow;
                    char *key_relative = mount[0]
                        ? data_rel_join(mount, child_rel)
                        : sr_asset_index_strdup(child_rel);
                    if (file_size > UINT32_MAX) {
                        fprintf(stderr, "host_data: indexed file exceeds guest size limit\n");
                        ok = 0;
                    } else if (!key_relative ||
                               !sr_asset_index_key_from_rel(key_relative, &key, &variant)) {
                        fprintf(stderr, "host_data: index-key conversion failed after %zu files\n",
                                index->count);
                        ok = 0;
                    } else if (!sr_asset_index_add_sized_precedence(
                                   index, key, host_utf8, variant, file_size, precedence)) {
                        fprintf(stderr, "host_data: index allocation failed after %zu files\n",
                                index->count);
                        ok = 0;
                    }
                    free(key_relative);
                }
                free(name);
                free(child_rel);
                free(child_host);
                free(host_utf8);
                free(key);
            }
            if (!ok) break;
            if (!FindNextFileW(h, &fd)) {
                DWORD error = GetLastError();
                if (error != ERROR_NO_MORE_FILES) {
                    fprintf(stderr, "host_data: enumeration terminated with error=%lu\n", error);
                    ok = 0;
                }
                break;
            }
        }
        FindClose(h);
        free(current.host);
        free(current.rel);
    }
    while (stack_count != 0u) {
        DataWalkDir pending = stack[--stack_count];
        free(pending.host);
        free(pending.rel);
    }
    free(stack);
    if (ok) ok = data_probe_all(&probes);
    data_probe_free(&probes);
    return ok;
}
#elif defined(SR_CD_BACKEND_3DS) && !defined(SR_CD_FAT)
static int data_walk(const wchar_t *root, const char *mount, const wchar_t *skip_top_name,
                     const char exclude_paths[][241], size_t exclude_count,
                     SrAssetIndex *index, uint32_t precedence) {
    (void)root; (void)mount; (void)skip_top_name; (void)exclude_paths;
    (void)exclude_count; (void)index; (void)precedence;
    fputs("LITE_HOST_DATA_CENSUS_UNAVAILABLE: descriptor-relative scan unavailable\n", stderr);
    return 0;
}
#else /* !_WIN32: the same index census over the POSIX directory primitives ---
 * The walk below is the identical algorithm -- iterative heap stack, same
 * relative-key construction, same refusals -- reading each directory with
 * opendir/readdir and classifying an entry with lstat. A symbolic link is this
 * host's redirect, so it is refused exactly where the Windows walk refuses a
 * reparse point, and a regular file is still read-open probed so a race cannot
 * publish an entry the guest cannot later open. */
static int data_walk(const wchar_t *root, const char *mount,
                     const wchar_t *skip_top_name,
                     const char exclude_paths[][241], size_t exclude_count,
                     SrAssetIndex *index, uint32_t precedence) {
    if (!root || !mount || !index || exclude_count > SR_DATA_MAX_LOOSE_ROOT_EXCLUDES ||
        (exclude_count != 0u && !exclude_paths)) return 0;
    DataWalkDir *stack = NULL;
    size_t stack_count = 0, stack_capacity = 0;
    size_t root_len = wcslen(root);
    if (root_len == SIZE_MAX || root_len + 1u > SIZE_MAX / sizeof(wchar_t)) return 0;
    wchar_t *initial_host = (wchar_t *)malloc((root_len + 1u) * sizeof(*initial_host));
    char *initial_rel = sr_asset_index_strdup("");
    if (!initial_host || !initial_rel) {
        free(initial_host);
        free(initial_rel);
        return 0;
    }
    memcpy(initial_host, root, (root_len + 1u) * sizeof(*initial_host));
    if (!data_walk_push(&stack, &stack_count, &stack_capacity, initial_host, initial_rel)) {
        free(initial_host);
        free(initial_rel);
        free(stack);
        return 0;
    }

    int ok = 1;
    while (ok && stack_count != 0u) {
        DataWalkDir current = stack[--stack_count];
#ifdef SR_HLE_THREAD_SELFTEST
        /* The Windows walk's test-only pacing hook and work counters, at the same points. */
        if (s_data_test_pace_ms > 0) sr_host_sleep_ms(s_data_test_pace_ms);
        s_data_test_walk_calls++;
#endif
        char *host_utf8 = NULL;
        if (!sr_wide_to_utf8_alloc(current.host, &host_utf8)) {
            fprintf(stderr, "host_data: host-path conversion failed during enumeration\n");
            free(current.host);
            free(current.rel);
            ok = 0;
            break;
        }
        DIR *dir = opendir(host_utf8);
        if (!dir) {
            fprintf(stderr, "host_data: enumeration failed (errno=%d)\n", errno);
            free(host_utf8);
            free(current.host);
            free(current.rel);
            ok = 0;
            break;
        }
        for (;;) {
            errno = 0;
            struct dirent *entry = readdir(dir);
            if (!entry) {
                if (errno != 0) {
                    fprintf(stderr, "host_data: enumeration terminated with errno=%d\n", errno);
                    ok = 0;
                }
                break;
            }
#ifdef SR_HLE_THREAD_SELFTEST
            s_data_test_scan_names++;
#endif
            if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
            wchar_t *name = NULL;
            wchar_t *child_host = NULL;
            char *child_rel = NULL;
            char *child_utf8 = NULL;
            char *key = NULL;
            if (!sr_utf8_to_wide_alloc(entry->d_name, &name) ||
                !sr_wide_join_alloc(current.host, name, &child_host) ||
                !(child_rel = data_rel_join(current.rel, entry->d_name)) ||
                !sr_wide_to_utf8_alloc(child_host, &child_utf8)) {
                fprintf(stderr, "host_data: path conversion/join failed during enumeration\n");
                ok = 0;
            } else {
                struct stat st;
                /* Classify and probe the entry relative to the open directory, so no path is
                 * re-resolved between the check and the open. */
#ifdef SR_CD_FAT
                const bool classified = sr_cd_rel_is_acceptable(child_rel) &&
                                        sr_cd__fat_inspect(child_utf8, &st) == SR_CD_OK;
#else
                const bool classified =
                    fstatat(dirfd(dir), entry->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0;
#endif
                if (!classified) {
                    fprintf(stderr, "host_data: entry could not be classified (errno=%d)\n", errno);
                    ok = 0;
                } else if (data_loose_path_excluded(child_rel, exclude_paths,
                                                    exclude_count)) {
                    /* An excluded entry, of any type, is neither entered, indexed nor
                     * opened, as in the Win32 walk, which tests exclusion before its
                     * reparse-point refusals. */
                } else if (S_ISLNK(st.st_mode)) {
                    /* This host's reparse point: a link can redirect the walk
                     * outside the root, so it is refused, not followed. */
                    fprintf(stderr, "host_data: refusing symbolic link %s\n", child_utf8);
                    ok = 0;
                } else if (S_ISDIR(st.st_mode)) {
                    if (skip_top_name && current.rel[0] == '\0' &&
                        sr_wide_stricmp(name, skip_top_name) == 0) {
                        /* Already enumerated from its own root; do not pay for
                         * it twice. */
                    } else if (!data_walk_push(&stack, &stack_count, &stack_capacity,
                                               child_host, child_rel)) {
                        fprintf(stderr, "host_data: directory-stack allocation failed\n");
                        ok = 0;
                    } else {
                        child_host = NULL;
                        child_rel = NULL;
                    }
                } else if (!S_ISREG(st.st_mode)) {
                    fprintf(stderr, "host_data: refusing non-regular entry %s\n", child_utf8);
                    ok = 0;
                } else {
#ifdef SR_HLE_THREAD_SELFTEST
                    s_data_test_scan_probes++;
#endif
#ifdef SR_CD_FAT
                    int probe_fd = open(child_utf8, O_RDONLY);
#else
                    int probe_fd = openat(dirfd(dir), entry->d_name,
                                          O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
#endif
                    struct stat probe_st;
                    int probe_ok = probe_fd >= 0 && fstat(probe_fd, &probe_st) == 0 &&
                                   S_ISREG(probe_st.st_mode) &&
                                   probe_st.st_dev == st.st_dev && probe_st.st_ino == st.st_ino;
                    if (probe_fd >= 0) close(probe_fd);
                    if (!probe_ok) {
                        fprintf(stderr, "host_data: indexed file readability check failed "
                                        "(entry=%zu errno=%d)\n", index->count, errno);
                        ok = 0;
                    } else {
                        int variant = -1;
                        char *key_relative = mount[0]
                            ? data_rel_join(mount, child_rel)
                            : sr_asset_index_strdup(child_rel);
                        if ((uint64_t)st.st_size > UINT32_MAX) {
                            fprintf(stderr, "host_data: indexed file exceeds guest size limit\n");
                            ok = 0;
                        } else if (!key_relative ||
                                   !sr_asset_index_key_from_rel(key_relative, &key, &variant)) {
                            fprintf(stderr, "host_data: index-key conversion failed after %zu files\n",
                                    index->count);
                            ok = 0;
                        } else if (!sr_asset_index_add_sized_precedence(
                                       index, key, child_utf8, variant,
                                       (uint64_t)st.st_size, precedence)) {
                            fprintf(stderr, "host_data: index allocation failed after %zu files\n",
                                    index->count);
                            ok = 0;
                        }
                        free(key_relative);
                    }
                }
            }
            free(name);
            free(child_rel);
            free(child_host);
            free(child_utf8);
            free(key);
            if (!ok) break;
        }
        closedir(dir);
        free(host_utf8);
        free(current.host);
        free(current.rel);
    }
    while (stack_count != 0u) {
        DataWalkDir pending = stack[--stack_count];
        free(pending.host);
        free(pending.rel);
    }
    free(stack);
    return ok;
}
#endif /* _WIN32 */

typedef struct {
    char *path;
    int variant;
} ArchiveCandidate;

static int archive_candidate_cmp(const void *left, const void *right) {
    const ArchiveCandidate *a = (const ArchiveCandidate *)left;
    const ArchiveCandidate *b = (const ArchiveCandidate *)right;
    return strcmp(a->path, b->path);
}

static int archive_candidate_push(ArchiveCandidate **items, size_t *count,
                                  size_t *capacity, char *path, int variant) {
    if (!items || !count || !capacity || !path) return 0;
    if (*count == SIZE_MAX) return 0;
    if (*count == *capacity) {
        size_t next = *capacity ? *capacity : 8u;
        while (next <= *count) {
            if (next > SIZE_MAX / 2u) return 0;
            next *= 2u;
        }
        if (next > SIZE_MAX / sizeof(**items)) return 0;
        ArchiveCandidate *grown = (ArchiveCandidate *)realloc(
            *items, next * sizeof(**items));
        if (!grown) return 0;
        *items = grown;
        *capacity = next;
    }
    (*items)[*count].path = path;
    (*items)[*count].variant = variant;
    (*count)++;
    return 1;
}

static void archive_candidates_destroy(ArchiveCandidate *items, size_t count) {
    if (!items) return;
    for (size_t i = 0; i < count; i++) free(items[i].path);
    free(items);
}

/* Archive discovery does not descend into an unpack folder: a directory named
 * "<archive>.d" beside the archive file "<archive>" it was unpacked from (the
 * layout setup staging and tools/extract_xb.py write,
 * <data-root>/<archive>.xb[0-9].d/<member>). Its files are copies of members the
 * mounted outer archive already serves, and on the disc a member inside an archive
 * is never a top-level archive, so an archive among them is not mounted. Walking
 * them was most of the discovery time on a staged title: a player staging of HST
 * holds its 2354 archives in 35 directories and their unpacked members in about
 * 17,400 more. Only this walk skips them. In archive mode no file under the primary
 * root's unpack folders is served (a loose root may not overlap the primary root),
 * and the loose-content walk (data_walk) still indexes and serves the unpack folders
 * of loose roots exactly as before. A ".d" directory with no archive file of that
 * name beside it is walked as any other directory. */
#ifdef _WIN32
static int archive_unpack_folder_skipped(const wchar_t *child) {
    size_t length = child ? wcslen(child) : 0u;
    if (length < 3u || child[length - 2u] != L'.' ||
        (child[length - 1u] != L'd' && child[length - 1u] != L'D')) return 0;
    if (length - 1u > SIZE_MAX / sizeof(wchar_t)) return 0;
    wchar_t *stem = (wchar_t *)malloc((length - 1u) * sizeof(*stem));
    if (!stem) return 0;
    memcpy(stem, child, (length - 2u) * sizeof(*stem));
    stem[length - 2u] = L'\0';
    char *stem_utf8 = NULL;
    int variant = -1;
    int skipped = 0;
    if (sr_wide_to_utf8_alloc(stem, &stem_utf8) &&
        sr_archive_variant_from_name(stem_utf8, &variant)) {
        DWORD attributes = GetFileAttributesW(stem);
        skipped = attributes != INVALID_FILE_ATTRIBUTES &&
                  !(attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT));
    }
    free(stem_utf8);
    free(stem);
    return skipped;
}

/* Discovery opens every archive before the guest starts. Microsoft Defender scans a file
 * it holds no current verdict for when it is opened, which after a definition update or a
 * restart cost about 10 ms per archive on the reference PC (an NVMe SSD, the bytes already
 * in the system cache) against 0.2-0.5 ms with a verdict: 13-25 s for the 2354 archives
 * of a staged Hot Shots Tennis, opened one at a time. Those scans run side by side, so
 * discovery opens the archives on several threads (8 threads: 2.4 ms each, 16: 1.5 ms)
 * and then mounts them on this thread in the sorted order, one by one, exactly as the
 * single-threaded loop did: the index, its precedence and the refusal on a bad archive
 * are the same (#4813). From the first archive in sorted order whose parallel open failed, every
 * archive opened ahead of it is closed and the rest are mounted one at a time as the loop
 * before #4813 did, holding only the earlier mounts. If instead adding an opened archive
 * to the index failed, the index may have grown before the failure, so it is emptied and
 * every archive is mounted again by that loop from the first. Either way a failure that
 * came only from several parses holding memory at once does not refuse an archive set
 * that loop accepted, and a bad archive fails again and is refused with the same message. */
typedef struct {
    const ArchiveCandidate *candidates;
    NkXbArchive *archives;
    NkResult *results;
} ArchiveOpenJob;

static void archive_open_one(void *ctx, size_t slot) {
    ArchiveOpenJob *job = (ArchiveOpenJob *)ctx;
#ifdef SR_HLE_THREAD_SELFTEST
    if (s_data_test_fail_parallel_open > 0 && slot + 1u == (size_t)s_data_test_fail_parallel_open) {
        job->results[slot] = NK_ERROR_OUT_OF_MEMORY;
        return;
    }
    data_test_open_enter();
#endif
    job->results[slot] = nk_xb_open_file_lazy(job->candidates[slot].path, false, NULL,
                                              &job->archives[slot], NULL, 0);
#ifdef SR_HLE_THREAD_SELFTEST
    data_test_open_leave();
#endif
}

#ifdef SR_HLE_THREAD_SELFTEST
static void archive_test_note_takeover(const SrArchiveVfs *vfs, const NkXbArchive *archives,
                                       size_t count) {
    long held = 0;
    for (size_t i = 0; i < count; i++) held += archives[i].entries != NULL;
    s_data_test_retry_held = held;
    s_data_test_retry_mounts = (long)vfs->mount_count;
    s_data_test_retry_capacity = (long)(vfs->mount_capacity + vfs->index_capacity);
}
#endif

/* Mount the sorted candidates into an empty index: 1 when all mounted, 0 after the first
 * that failed (in sorted order, as before), -1 when the caller is to mount them all one at
 * a time (the parallel open could not be set up, or the index was emptied after a failed
 * mount). Every archive opened and not mounted is closed. */
static int archive_mount_parallel(SrArchiveVfs *vfs, const ArchiveCandidate *candidates,
                                  size_t count) {
    if (vfs->mount_count != 0u || vfs->index_count != 0u) return -1;
    size_t threads = data_open_threads(count);
    if (threads < 2u) return -1;
    NkXbArchive *archives = (NkXbArchive *)calloc(count, sizeof(*archives));
    NkResult *results = (NkResult *)calloc(count, sizeof(*results));
    if (!archives || !results) {
        free(archives);
        free(results);
        return -1;
    }
    ArchiveOpenJob job = { candidates, archives, results };
    data_open_all(count, threads, archive_open_one, &job);
    size_t first_failed = 0;
    int mount_failed = 0;
    for (; first_failed < count; first_failed++) {
        size_t i = first_failed;
        if (results[i] != NK_OK) break;
        /* On failure this closes the archive and leaves the entries as they were. */
        if (sr_archive_vfs_mount_opened(vfs, &archives[i], candidates[i].variant) != NK_OK) {
            mount_failed = 1;
            break;
        }
    }
    for (size_t i = first_failed; i < count; i++) {
        if (results[i] == NK_OK) nk_xb_close(&archives[i]);
    }
    if (mount_failed) {
        size_t max_cache_bytes = vfs->max_cache_bytes;
        size_t max_cache_entries = vfs->max_cache_entries;
        sr_archive_vfs_destroy(vfs);
        (void)sr_archive_vfs_configure(vfs, max_cache_bytes, max_cache_entries);
    }
#ifdef SR_HLE_THREAD_SELFTEST
    if (first_failed < count) archive_test_note_takeover(vfs, archives, count);
#endif
    free(archives);
    free(results);
    if (mount_failed) return -1;
    for (size_t i = first_failed; i < count; i++) {
        NkResult result = sr_archive_vfs_mount_file(vfs, candidates[i].path, false,
                                                    candidates[i].variant, NULL);
        if (result != NK_OK) {
            fprintf(stderr, "host_data: archive mount failed for %s (%d); refusing archive route\n",
                    candidates[i].path, (int)result);
            return 0;
        }
    }
    return 1;
}

static int archive_data_discover(const wchar_t *root, SrArchiveVfs *vfs,
                                 size_t *archive_count_out) {
    if (!root || !vfs || !archive_count_out) return -1;
    *archive_count_out = 0;
    DataWalkDir *stack = NULL;
    size_t stack_count = 0, stack_capacity = 0;
    size_t root_len = wcslen(root);
    if (root_len == SIZE_MAX || root_len + 1u > SIZE_MAX / sizeof(wchar_t)) return -1;
    wchar_t *initial = (wchar_t *)malloc((root_len + 1u) * sizeof(*initial));
    if (!initial) return -1;
    memcpy(initial, root, (root_len + 1u) * sizeof(*initial));
    if (!data_walk_push(&stack, &stack_count, &stack_capacity, initial, NULL)) {
        free(initial);
        return -1;
    }

    ArchiveCandidate *candidates = NULL;
    size_t candidate_count = 0, candidate_capacity = 0;
    int ok = 1;
    int found = 0;
    int walking_root = 1;
    while (ok && stack_count != 0u) {
        DataWalkDir current = stack[--stack_count];
        const int is_root = walking_root;
        walking_root = 0;
#ifdef SR_HLE_THREAD_SELFTEST
        if (s_data_test_pace_ms > 0) sr_host_sleep_ms(s_data_test_pace_ms);
        s_data_test_walk_calls++;
        if (s_data_test_archive_walk_hook) s_data_test_archive_walk_hook(current.host);
#endif
        wchar_t *pattern = NULL;
        if (!sr_wide_join_alloc(current.host, L"*", &pattern)) {
            ok = 0;
            free(current.host);
            continue;
        }
        WIN32_FIND_DATAW fd;
        HANDLE handle = FindFirstFileW(pattern, &fd);
        DWORD first_error = handle == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
        free(pattern);
        if (handle == INVALID_HANDLE_VALUE) {
            /* A missing root has no archives. A directory that vanished after the walk
             * pushed it (a concurrent delete) holds none now; the rest are still walked. */
            if (first_error == ERROR_FILE_NOT_FOUND || first_error == ERROR_PATH_NOT_FOUND) {
                free(current.host);
                if (is_root) break;
                continue;
            }
            ok = 0;
            free(current.host);
            break;
        }
        for (;;) {
#ifdef SR_HLE_THREAD_SELFTEST
            s_data_test_scan_names++;
#endif
            if (!(fd.cFileName[0] == L'.' &&
                  (fd.cFileName[1] == L'\0' ||
                   (fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0')))) {
                wchar_t *child = NULL;
                if (!sr_wide_join_alloc(current.host, fd.cFileName, &child)) {
                    ok = 0;
                } else if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                    if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
                        ok = 0;
                    } else if (archive_unpack_folder_skipped(child)) {
                        /* An unpack folder beside its archive: not walked here. */
                    } else if (!data_walk_push(&stack, &stack_count, &stack_capacity,
                                               child, NULL)) {
                        ok = 0;
                    } else {
                        child = NULL;
                    }
                } else if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
                    ok = 0;
                } else {
                    char *path = NULL;
                    if (!sr_wide_to_utf8_alloc(child, &path)) {
                        ok = 0;
                    } else {
                        int variant = -1;
                        if (sr_archive_variant_from_name(path, &variant)) {
                            if (!archive_candidate_push(&candidates, &candidate_count,
                                                        &candidate_capacity, path, variant)) {
                                ok = 0;
                            } else {
                                path = NULL;
                                found = 1;
                            }
                        }
                        free(path);
                    }
                }
                free(child);
            }
            if (!ok) break;
            if (!FindNextFileW(handle, &fd)) {
                DWORD error = GetLastError();
                if (error != ERROR_NO_MORE_FILES) ok = 0;
                break;
            }
        }
        FindClose(handle);
        free(current.host);
    }
    while (stack_count != 0u) {
        DataWalkDir pending = stack[--stack_count];
        free(pending.host);
    }
    free(stack);
    if (ok && found && candidate_count != 0u) {
        qsort(candidates, candidate_count, sizeof(*candidates), archive_candidate_cmp);
        int parallel = archive_mount_parallel(vfs, candidates, candidate_count);
        if (parallel == 0) ok = 0;
        for (size_t i = 0; parallel < 0 && i < candidate_count; i++) {
            NkResult result = sr_archive_vfs_mount_file(
                vfs, candidates[i].path, false, candidates[i].variant, NULL);
            if (result != NK_OK) {
                fprintf(stderr, "host_data: archive mount failed for %s (%d); refusing archive route\n",
                        candidates[i].path, (int)result);
                ok = 0;
                break;
            }
        }
        /* Mounting only appends to the index; sort it once here, at the end of
         * discovery, so the first guest lookup does not pay for (or mutate
         * state for) finalization. Lookups still finalize a late mount. */
        if (ok && !sr_archive_vfs_finalize(vfs)) ok = 0;
    }
    archive_candidates_destroy(candidates, candidate_count);
    if (!ok) return -1;
    *archive_count_out = candidate_count;
    return candidate_count != 0u;
}

static int data_root_validate(const wchar_t *root, int configured) {
    if (!root) return 0;
    DWORD attributes = GetFileAttributesW(root);
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        DWORD error = GetLastError();
        fprintf(stderr, "host_data: root attributes failed (error=%lu)\n", error);
        return 0;
    }
    if (!(attributes & FILE_ATTRIBUTE_DIRECTORY)) {
        fprintf(stderr, "host_data: data root is not a directory\n");
        return 0;
    }
    /* An explicitly supplied root is an operator-owned path and may be a
     * lawful junction used to stage a long-path fixture.  The executable-
     * anchored default must not silently follow a junction outside the repo. */
    if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) && !configured) {
        fprintf(stderr, "host_data: executable-relative root is a reparse point\n");
        return 0;
    }
    return 1;
}
#else /* !_WIN32: archive discovery and root validation over POSIX stat ----- */
static int archive_unpack_folder_skipped(const char *child) {
    size_t length = child ? strlen(child) : 0u;
    if (length < 3u || child[length - 2u] != '.' ||
        (child[length - 1u] != 'd' && child[length - 1u] != 'D')) return 0;
    char *stem = (char *)malloc(length - 1u);
    if (!stem) return 0;
    memcpy(stem, child, length - 2u);
    stem[length - 2u] = '\0';
    int variant = -1;
    struct stat st;
    int skipped = sr_archive_variant_from_name(stem, &variant) &&
                  lstat(stem, &st) == 0 && S_ISREG(st.st_mode);
    free(stem);
    return skipped;
}

static int archive_data_discover(const wchar_t *root, SrArchiveVfs *vfs,
                                 size_t *archive_count_out) {
    if (!root || !vfs || !archive_count_out) return -1;
    *archive_count_out = 0;
    DataWalkDir *stack = NULL;
    size_t stack_count = 0, stack_capacity = 0;
    size_t root_len = wcslen(root);
    if (root_len == SIZE_MAX || root_len + 1u > SIZE_MAX / sizeof(wchar_t)) return -1;
    wchar_t *initial = (wchar_t *)malloc((root_len + 1u) * sizeof(*initial));
    char *initial_utf8 = NULL;
    if (!initial || !sr_wide_to_utf8_alloc(root, &initial_utf8)) {
        free(initial);
        return -1;
    }
    memcpy(initial, root, (root_len + 1u) * sizeof(*initial));
    if (!data_walk_push(&stack, &stack_count, &stack_capacity, initial, NULL)) {
        free(initial);
        free(initial_utf8);
        return -1;
    }
    free(initial_utf8);

    ArchiveCandidate *candidates = NULL;
    size_t candidate_count = 0, candidate_capacity = 0;
    int ok = 1;
    int found = 0;
    int walking_root = 1;
    while (ok && stack_count != 0u) {
        DataWalkDir current = stack[--stack_count];
        const int is_root = walking_root;
        walking_root = 0;
#ifdef SR_HLE_THREAD_SELFTEST
        if (s_data_test_pace_ms > 0) sr_host_sleep_ms(s_data_test_pace_ms);
        s_data_test_walk_calls++;
        if (s_data_test_archive_walk_hook) s_data_test_archive_walk_hook(current.host);
#endif
        char *host_utf8 = NULL;
        if (!sr_wide_to_utf8_alloc(current.host, &host_utf8)) {
            ok = 0;
            free(current.host);
            break;
        }
        DIR *dir = opendir(host_utf8);
        if (!dir) {
            /* A missing root has no archives. A directory that vanished after the walk
             * pushed it (a concurrent delete) holds none now; the rest are still walked. */
            if (errno == ENOENT) {
                free(host_utf8);
                free(current.host);
                if (is_root) break;
                continue;
            }
            ok = 0;
            free(host_utf8);
            free(current.host);
            break;
        }
        for (;;) {
            errno = 0;
            struct dirent *entry = readdir(dir);
            if (!entry) {
                if (errno != 0) ok = 0;
                break;
            }
#ifdef SR_HLE_THREAD_SELFTEST
            s_data_test_scan_names++;
#endif
            if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
            wchar_t *name = NULL;
            wchar_t *child = NULL;
            char *child_utf8 = NULL;
            if (!sr_utf8_to_wide_alloc(entry->d_name, &name) ||
                !sr_wide_join_alloc(current.host, name, &child) ||
                !sr_wide_to_utf8_alloc(child, &child_utf8)) {
                ok = 0;
            } else {
                struct stat st;
                if (lstat(child_utf8, &st) != 0) {
                    ok = 0;
                } else if (S_ISLNK(st.st_mode)) {
                    ok = 0;
                } else if (S_ISDIR(st.st_mode)) {
                    if (archive_unpack_folder_skipped(child_utf8)) {
                        /* An unpack folder beside its archive: not walked here. */
                    } else if (!data_walk_push(&stack, &stack_count, &stack_capacity, child, NULL)) {
                        ok = 0;
                    } else {
                        child = NULL;
                    }
                } else if (!S_ISREG(st.st_mode)) {
                    ok = 0;
                } else {
                    int variant = -1;
                    if (sr_archive_variant_from_name(child_utf8, &variant)) {
                        if (!archive_candidate_push(&candidates, &candidate_count,
                                                    &candidate_capacity, child_utf8, variant)) {
                            ok = 0;
                        } else {
                            child_utf8 = NULL;
                            found = 1;
                        }
                    }
                }
            }
            free(name);
            free(child);
            free(child_utf8);
            if (!ok) break;
        }
        closedir(dir);
        free(host_utf8);
        free(current.host);
    }
    while (stack_count != 0u) {
        DataWalkDir pending = stack[--stack_count];
        free(pending.host);
    }
    free(stack);
    if (ok && found && candidate_count != 0u) {
        qsort(candidates, candidate_count, sizeof(*candidates), archive_candidate_cmp);
        for (size_t i = 0; i < candidate_count; i++) {
            NkResult result = sr_archive_vfs_mount_file(
                vfs, candidates[i].path, false, candidates[i].variant, NULL);
            if (result != NK_OK) {
                fprintf(stderr, "host_data: archive mount failed for %s (%d); refusing archive route\n",
                        candidates[i].path, (int)result);
                ok = 0;
                break;
            }
        }
        if (ok && !sr_archive_vfs_finalize(vfs)) ok = 0;
    }
    archive_candidates_destroy(candidates, candidate_count);
    if (!ok) return -1;
    *archive_count_out = candidate_count;
    return candidate_count != 0u;
}

static int data_root_validate(const wchar_t *root, int configured) {
    if (!root) return 0;
    char *utf8 = NULL;
    if (!sr_wide_to_utf8_alloc(root, &utf8)) return 0;
    struct stat st;
    int present = stat(utf8, &st) == 0;
    if (!present) {
        fprintf(stderr, "host_data: root attributes failed (errno=%d)\n", errno);
        free(utf8);
        return 0;
    }
    if (!S_ISDIR(st.st_mode)) {
        fprintf(stderr, "host_data: data root is not a directory\n");
        free(utf8);
        return 0;
    }
    /* An explicitly supplied root is an operator-owned path and may be a
     * lawful link used to stage a long-path fixture. The executable-anchored
     * default must not silently follow a link outside the repo. */
    struct stat link;
    int is_link = lstat(utf8, &link) == 0 && S_ISLNK(link.st_mode);
    free(utf8);
    if (is_link && !configured) {
        fprintf(stderr, "host_data: executable-relative root is a symbolic link\n");
        return 0;
    }
    return 1;
}
#endif /* _WIN32 */

/* Enumeration is the transactional completeness boundary.  WIN32_FIND_DATAW
 * supplies each regular file's checked size, while the walk's read-open probe
 * catches ACL/deletion races before the table is published.  The real open
 * remains fail-closed in h_IoOpen when the guest requests a file. */
/* `primary_count` is the number of files the CONFIGURED root alone yielded, taken
 * before any additional root was folded in.  The declared census describes that
 * root -- the extracted-archive tree the operator prepared and counted -- so the
 * check keeps its exact fail-closed meaning: a truncated or wrong-title archive
 * tree still mismatches and still refuses the index, no matter what sits beside
 * it.  Comparing `index->count` instead would have made the declared number
 * depend on the route's root list, which is not what it declares. */
static int data_validate_index(const SrAssetIndex *index, size_t primary_count) {
    if (!index || index->count == 0) return 0;
{
        uint32_t expected = sr_title_config_expected_data_file_count();
        if (primary_count == 0 || primary_count > index->count) {
            fprintf(stderr, "host_data: primary-root census unavailable; refusing index\n");
            return 0;
        }
        if (expected != 0 && primary_count != (size_t)expected) {
            fprintf(stderr, "host_data: expected %u files but enumerated %zu; refusing index\n",
                    (unsigned)expected, primary_count);
            return 0;
        }
    }
    for (size_t i = 0; i < index->count; i++) {
        if (index->entries[i].size > UINT32_MAX) {
            fprintf(stderr, "host_data: indexed file metadata exceeds guest size limit (entry=%zu)\n", i);
            return 0;
        }
    }
    return 1;
}

static int data_validate_archive_index(size_t primary_count) {
    if (primary_count == 0u) {
        fprintf(stderr, "host_data: archive index is empty; refusing archive route\n");
        return 0;
    }
    uint32_t expected = sr_title_config_expected_data_file_count();
    if (expected != 0u && primary_count != (size_t)expected) {
        fprintf(stderr, "host_data: expected %u archive members but indexed %zu; refusing index\n",
                (unsigned)expected, primary_count);
        return 0;
    }
    return 1;
}

static const char *data_index_root_for_precedence(uint32_t precedence,
                                                  const char *primary_root_utf8) {
    if (precedence == 0u) return primary_root_utf8;
    for (size_t i = 0; i < s_data_loose_root_count; i++) {
        if (s_data_loose_roots[i].precedence + 1u == precedence)
            return s_data_loose_roots[i].host_utf8;
    }
    return NULL;
}

static const char *data_index_relative_path(const SrAssetIndexEntry *entry,
                                           const char *primary_root_utf8) {
    const char *base = entry
        ? data_index_root_for_precedence(entry->precedence, primary_root_utf8)
        : NULL;
    const char *relative = NULL;
    if (entry && entry->host && base) {
        size_t base_len = strlen(base);
        size_t host_len = strlen(entry->host);
        while (base_len > 1u && (base[base_len - 1u] == '/' || base[base_len - 1u] == '\\'))
            base_len--;
        if (host_len >= base_len && sr_vfs_strnicmp(entry->host, base, base_len) == 0 &&
            (entry->host[base_len] == '\0' || entry->host[base_len] == '/' ||
             entry->host[base_len] == '\\')) {
            relative = entry->host + base_len;
            while (*relative == '/' || *relative == '\\') relative++;
        }
    }
    return relative;
}

static void data_duplicate_relative_path(const SrAssetIndexEntry *entry,
                                         const char *primary_root_utf8,
                                         char output[161]) {
    const char *relative = data_index_relative_path(entry, primary_root_utf8);
    if (!relative) relative = "<root-relative-unavailable>";
    size_t length = strlen(relative);
    if (length < 161u) {
        for (size_t i = 0; i < length; i++)
            output[i] = relative[i] == '\\' ? '/' : relative[i];
        output[length] = '\0';
        return;
    }
    for (size_t i = 0; i < 157u; i++)
        output[i] = relative[i] == '\\' ? '/' : relative[i];
    memcpy(output + 157u, "...", 4u);
}

/* Return the separator after the first archive-extraction marker recognized by
 * sr_asset_index_key_from_rel(). The preceding root-relative prefix identifies
 * one extracted archive; bytewise path comparison matches the finalized index. */
static const char *data_extracted_archive_relative_end(const char *relative) {
    if (!relative) return NULL;
    for (const char *scan = relative;;) {
        const char *xb = sr_asset_index_find_ci(scan, ".xb");
        if (!xb) return NULL;
        const char *suffix = xb + 3;
        uint64_t parsed_variant = 0;
        int variant_overflow = 0;
        while (*suffix >= '0' && *suffix <= '9') {
            uint64_t digit = (uint64_t)(*suffix - '0');
            if (parsed_variant > (UINT64_MAX - digit) / 10u)
                variant_overflow = 1;
            else
                parsed_variant = parsed_variant * 10u + digit;
            suffix++;
        }
        if (!variant_overflow && parsed_variant <= (uint64_t)INT_MAX &&
            suffix[0] == '.' &&
            (suffix[1] == 'd' || suffix[1] == 'D') &&
            (suffix[2] == '/' || suffix[2] == '\\')) {
            return suffix + 2;
        }
        scan = xb + 3;
    }
}

static int data_extracted_archive_prefix_equal(const char *left,
                                               const char *left_end,
                                               const char *right,
                                               const char *right_end) {
    size_t left_length = (size_t)(left_end - left);
    size_t right_length = (size_t)(right_end - right);
    if (left_length != right_length) return 0;
    for (size_t i = 0; i < left_length; i++) {
        char left_char = left[i] == '\\' ? '/' : left[i];
        char right_char = right[i] == '\\' ? '/' : right[i];
        if (left_char != right_char) return 0;
    }
    return 1;
}

static int data_primary_duplicate_is_cross_archive(
    const SrAssetIndexEntry *previous, const SrAssetIndexEntry *entry,
    const char *primary_root_utf8) {
    /* The finalized index orders equal key/variant/root entries by host path.
     * A shared extracted-archive prefix is therefore contiguous in that run. */
    if (!previous || !entry || previous->precedence != 0u ||
        entry->precedence != 0u) return 0;
    const char *previous_relative = data_index_relative_path(previous, primary_root_utf8);
    const char *entry_relative = data_index_relative_path(entry, primary_root_utf8);
    const char *previous_end = data_extracted_archive_relative_end(previous_relative);
    const char *entry_end = data_extracted_archive_relative_end(entry_relative);
    return previous_end && entry_end &&
           !data_extracted_archive_prefix_equal(previous_relative, previous_end,
                                                entry_relative, entry_end);
}

/* Exact guest-file collisions across manifest roots are intentional overlays:
 * the lower precedence value wins. A collision within one root is ambiguous
 * after guest-key case folding and refuses the whole index. The primary root is
 * the compatibility exception: different extracted-XB subtrees may expose the
 * same key, and the index's host-path sort chooses the stable legacy winner. */
static int data_validate_duplicate_policy(const SrAssetIndex *index,
                                          const wchar_t *primary_root_wide) {
    if (!index || !index->finalized || !primary_root_wide) return 0;
    char *primary_root_utf8 = NULL;
    if (!sr_wide_to_utf8_alloc(primary_root_wide, &primary_root_utf8)) return 0;
    int ok = 1;
    for (size_t i = 0; i < index->count; i++) {
        const SrAssetIndexEntry *entry = &index->entries[i];
        if (i > 0u) {
            const SrAssetIndexEntry *previous = &index->entries[i - 1u];
            if (strcmp(previous->key, entry->key) == 0 &&
                previous->variant == entry->variant &&
                previous->precedence == entry->precedence &&
                !data_primary_duplicate_is_cross_archive(previous, entry,
                                                         primary_root_utf8)) {
                char previous_path[161], current_path[161];
                data_duplicate_relative_path(previous, primary_root_utf8, previous_path);
                data_duplicate_relative_path(entry, primary_root_utf8, current_path);
                fprintf(stderr,
                        "host_data: duplicate guest-file key '%.*s' within root %u at '%s' and '%s'; refusing index\n",
                        120, entry->key, (unsigned)entry->precedence,
                        previous_path, current_path);
                ok = 0;
                break;
            }
        }
        size_t key_len = strlen(entry->key);
        size_t first = sr_asset_index_lower_bound(index, entry->key);
        size_t after = first;
        while (after < index->count &&
               strcmp(index->entries[after].key, entry->key) == 0) after++;
        if (after < index->count &&
            strncmp(index->entries[after].key, entry->key, key_len) == 0 &&
            index->entries[after].key[key_len] == '/') {
            fprintf(stderr, "host_data: guest file/directory key collision; refusing index\n");
            ok = 0;
            break;
        }
    }
    free(primary_root_utf8);
    return ok;
}

/* Enumerate only roots carried by the validated title filesystem binding.
 * The manifest default is an empty set; generic HLE performs no directory
 * discovery. Lower precedence numbers win duplicate guest-file keys. */
static int data_loose_content_walk(const wchar_t *primary_root, SrAssetIndex *index) {
    for (size_t i = 0; i < s_data_loose_root_count; i++) {
        SrDataLooseRoot *root = &s_data_loose_roots[i];
        wchar_t *primary_name = NULL;
        const wchar_t *skip = NULL;
        if (root->skip_primary_root) {
            if (!sr_wide_basename_alloc(primary_root, &primary_name)) return 0;
            skip = primary_name;
        }
        /* The manifest rank orders loose roots after the primary data root;
         * primary is 0 and declared ranks occupy 1..65536. */
        int ok = data_walk(root->host_wide, root->mount, skip,
                           root->exclude, root->exclude_count, index,
                           root->precedence + 1u);
        free(primary_name);
        if (!ok) {
            fprintf(stderr, "host_data: configured loose-content root failed; refusing partial index\n");
            return 0;
        }
    }
    return 1;
}

char *data_loose_path_alloc(const char *root_utf8, const char *key) {
    if (!root_utf8 || !key) return NULL;
    if (!key[0]) return sr_asset_index_strdup(root_utf8);
    size_t root_len = strlen(root_utf8);
    size_t key_len = strlen(key);
    if (root_len > SIZE_MAX - key_len - 2u) return NULL;
    size_t capacity = root_len + key_len + 2u;
    char *path = (char *)malloc(capacity);
    if (!path) return NULL;
    if (sr_vfs_host_dir_path(root_utf8, key, path, capacity, SR_HOST_PATH_SEP) <= 0) {
        free(path);
        return NULL;
    }
    return path;
}

/* What opening one file of a data root gave. The two failures are apart because an indexed
 * file the host merely could not open may still come from the disc; a refused one may not. */
enum {
    SR_DATA_OPEN_NO_SIZE = -3, /* its size could not be read or is above the guest limit; refused */
    SR_DATA_OPEN_FAILED = -2,  /* the host could not open it */
    SR_DATA_OPEN_REFUSED = -1, /* not a file of the root that the guest may read */
    SR_DATA_OPEN_MISSING = 0,
    SR_DATA_OPEN_OK = 1
};

#ifndef SR_CD_BACKEND_3DS
/* Why a read refused a file of a data root; each has its own named stderr line. */
enum {
    SR_DATA_LOOSE_REFUSED_NONE = 0,
    SR_DATA_LOOSE_REFUSED_NOT_REGULAR = 1,
    SR_DATA_LOOSE_REFUSED_UNVERIFIED = 2,      /* the file's final path could not be read */
    SR_DATA_LOOSE_REFUSED_OUTSIDE = 3,
    SR_DATA_LOOSE_REFUSED_ROOT_UNVERIFIED = 4  /* the data root's could not */
};
#endif

#ifdef _WIN32
/* Whose final path is asked for. */
enum { SR_DATA_FINAL_PATH_ROOT = 1, SR_DATA_FINAL_PATH_FILE = 2 };

/* The handle's final path, links and junctions resolved (malloc'd), or NULL with the thread's
 * last error set. The size is asked first, so a long path is read whole, never judged on a
 * truncated prefix. */
static wchar_t *data_handle_final_path_alloc(HANDLE h, int whose) {
#ifdef SR_HLE_THREAD_SELFTEST
    if (s_data_test_fail_final_path & whose) {
        SetLastError(ERROR_ACCESS_DENIED);
        return NULL;
    }
#else
    (void)whose;
#endif
    const DWORD flags = FILE_NAME_NORMALIZED | VOLUME_NAME_DOS;
    DWORD need = GetFinalPathNameByHandleW(h, NULL, 0, flags);
    if (need == 0 || need > (DWORD)(SIZE_MAX / sizeof(wchar_t)) - 1u) return NULL;
    wchar_t *out = (wchar_t *)malloc(((size_t)need + 1u) * sizeof(*out));
    if (!out) return NULL;
    DWORD got = GetFinalPathNameByHandleW(h, out, need + 1u, flags);
    if (got == 0 || got > need) {
        free(out);
        return NULL;
    }
    return out;
}

/* The data root's final path, without a trailing separator (a drive root's own '\'). The root
 * may itself be reached through a link: its resolved target is the root a file must lie in. */
static wchar_t *data_root_final_path_alloc(const char *root_utf8) {
    wchar_t *wide = NULL;
    if (!sr_wide_path_alloc(root_utf8, &wide)) return NULL;
    HANDLE h = CreateFileW(wide, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    free(wide);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    wchar_t *root = data_handle_final_path_alloc(h, SR_DATA_FINAL_PATH_ROOT);
    DWORD error = GetLastError();
    CloseHandle(h);
    if (!root) {
        SetLastError(error);
        return NULL;
    }
    size_t n = wcslen(root);
    while (n > 0 && root[n - 1u] == L'\\') root[--n] = L'\0';
    return root;
}

/* Strictly below the root, on a component boundary, compared exactly. Both sides come from
 * GetFinalPathNameByHandleW with FILE_NAME_NORMALIZED, which gives each folder its name as stored
 * on disk, so one folder has one spelling in both, whatever case the root was configured in, and
 * both carry the same \\?\ or \\?\UNC\ form. A case-insensitive match would be wrong on a folder
 * with per-directory case sensitivity, where Data and data are two folders. A root renamed only in
 * case between the two queries is refused, not let through. */
static int data_final_path_inside(const wchar_t *root, const wchar_t *final) {
    size_t n = wcslen(root);
    if (n == 0 || wcslen(final) <= n + 1u) return 0;
    return wmemcmp(final, root, n) == 0 && final[n] == L'\\';
}

/* What the refusal lines say of the volume an open file is on: its file system's name, and that
 * it is a network share. The final paths themselves can hold a person's name, so they are not
 * logged. */
static const char *data_handle_volume(HANDLE h, char out[96]) {
    wchar_t wide[MAX_PATH + 1] = L"";
    char name[64] = "unknown";
    FILE_REMOTE_PROTOCOL_INFO remote;
    if (GetVolumeInformationByHandleW(h, NULL, 0, NULL, NULL, NULL, wide, MAX_PATH + 1) && wide[0]) {
        size_t n = 0;
        for (; wide[n] && n + 1u < sizeof(name); n++)
            name[n] = wide[n] >= 0x20 && wide[n] < 0x7f ? (char)wide[n] : '?';
        name[n] = '\0';
    }
    int is_remote = GetFileInformationByHandleEx(h, FileRemoteProtocolInfo, &remote, sizeof(remote));
    snprintf(out, 96, "file system %s%s", name, is_remote ? ", network share" : "");
    return out;
}

/* The Win32 calls below leave errno alone, and the callers' failure lines print it. */
static int data_errno_from_win32(DWORD error) {
    switch (error) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND: return ENOENT;
    case ERROR_ACCESS_DENIED:
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION: return EACCES;
    case ERROR_TOO_MANY_OPEN_FILES: return EMFILE;
    default: return EIO;
    }
}

/* Open `path`, a name under `root_utf8`, for reading: the file the opened handle names must lie
 * in the root. */
static int data_file_open_below(const char *root_utf8, const char *path,
                                FILE **file_out, uint32_t *size_out) {
    wchar_t *wide = NULL;
    if (!sr_wide_path_alloc(path, &wide)) return SR_DATA_OPEN_FAILED;
    WIN32_FILE_ATTRIBUTE_DATA attributes;
    if (!GetFileAttributesExW(wide, GetFileExInfoStandard, &attributes)) {
        const DWORD error = GetLastError();
        free(wide);
        errno = data_errno_from_win32(error);
        return SR_DATA_OPEN_MISSING;
    }
    if (attributes.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) {
        const int is_link = (attributes.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
        free(wide);
#ifdef SR_HLE_THREAD_SELFTEST
        s_data_test_loose_refusal = is_link ? SR_DATA_LOOSE_REFUSED_OUTSIDE
                                            : SR_DATA_LOOSE_REFUSED_NOT_REGULAR;
#endif
        fputs(is_link
                  ? "host_data: LOOSE_DATA_OUTSIDE_ROOT: a link or other reparse point stands in a "
                    "loose file's place; refused\n"
                  : "host_data: LOOSE_DATA_NOT_REGULAR: a loose file is not a regular disk file; "
                    "refused\n",
              stderr);
        return SR_DATA_OPEN_REFUSED;
    }
    /* The name check above sees only the last part. A link in a middle folder is judged on the
     * opened handle: its final path must lie inside the root's final path (#3744). */
    HANDLE h = CreateFileW(wide, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
                           NULL);
    const DWORD open_error = h == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
    free(wide);
    if (h == INVALID_HANDLE_VALUE) {
        errno = data_errno_from_win32(open_error);
        return SR_DATA_OPEN_FAILED;
    }
    BY_HANDLE_FILE_INFORMATION info;
    wchar_t *root = NULL, *final = NULL;
    char volume[96];
    int refusal = SR_DATA_LOOSE_REFUSED_NONE;
    if (GetFileType(h) != FILE_TYPE_DISK || !GetFileInformationByHandle(h, &info) ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        refusal = SR_DATA_LOOSE_REFUSED_NOT_REGULAR;
        fputs("host_data: LOOSE_DATA_NOT_REGULAR: a loose file is not a regular disk file; refused\n",
              stderr);
    } else if (!(root = data_root_final_path_alloc(root_utf8)) ||
               !(final = data_handle_final_path_alloc(h, SR_DATA_FINAL_PATH_FILE))) {
        /* Could not check is not proof of outside: its own line, the same fail-closed result. On a
         * share this is an account that may read the file but not ask a folder above it for its
         * name (GetFinalPathNameByHandleW asks for each one over SMB). */
        DWORD error = GetLastError();
        refusal = root ? SR_DATA_LOOSE_REFUSED_UNVERIFIED : SR_DATA_LOOSE_REFUSED_ROOT_UNVERIFIED;
        fprintf(stderr, "host_data: LOOSE_DATA_PATH_UNVERIFIED: the final path of %s could not be "
                        "read (error=%lu, %s); refused\n",
                root ? "a loose file" : "a loose file's data root", error,
                data_handle_volume(h, volume));
    } else if (!data_final_path_inside(root, final)) {
        refusal = SR_DATA_LOOSE_REFUSED_OUTSIDE;
        fprintf(stderr, "host_data: LOOSE_DATA_OUTSIDE_ROOT: a loose file's final path is not inside "
                        "its data root (%s); refused\n", data_handle_volume(h, volume));
    }
    free(root);
    free(final);
#ifdef SR_HLE_THREAD_SELFTEST
    s_data_test_loose_refusal = refusal;
#endif
    if (refusal != SR_DATA_LOOSE_REFUSED_NONE) {
        CloseHandle(h);
        return SR_DATA_OPEN_REFUSED;
    }
    /* The handle checked is the one read: no second open by name. */
    int fd = _open_osfhandle((intptr_t)h, _O_RDONLY | _O_BINARY);
    if (fd < 0) {
        CloseHandle(h);
        return SR_DATA_OPEN_FAILED;
    }
    FILE *file = _fdopen(fd, "rb");
    if (!file) {
        _close(fd);
        return SR_DATA_OPEN_FAILED;
    }
    uint32_t size = 0;
    if (!sr_stream_size_u32(file, &size)) {
        fclose(file);
        return SR_DATA_OPEN_NO_SIZE;
    }
    if (file_out) *file_out = file;
    else fclose(file);
    if (size_out) *size_out = size;
    return SR_DATA_OPEN_OK;
}
#elif defined(SR_CD_FAT)
static int data_file_open_below(const char *root_utf8, const char *path,
                                FILE **file_out, uint32_t *size_out) {
    sr_cd_root root;
    char parent[SR_CD_REL_MAX], leaf[SR_CD_NAME_MAX];
    size_t n = strlen(root_utf8);
    if (!n || n >= sizeof(root.path) || strncmp(path, root_utf8, n) ||
        (root_utf8[n - 1] != '/' && path[n++] != '/') ||
        !sr_cd_rel_split(path + n, parent, sizeof(parent), leaf, sizeof(leaf)))
        return SR_DATA_OPEN_REFUSED;
    strcpy(root.path, root_utf8);
    FILE *file = NULL;
    sr_cd_status st = sr_cd_open_file(&root, parent, leaf, SR_CD_FILE_READ, &file);
    if (st == SR_CD_NOT_FOUND) return SR_DATA_OPEN_MISSING;
    if (st != SR_CD_OK) return SR_DATA_OPEN_REFUSED;
    uint32_t size;
    if (!sr_stream_size_u32(file, &size)) {
        fclose(file);
        return SR_DATA_OPEN_NO_SIZE;
    }
    if (file_out) *file_out = file;
    else fclose(file);
    if (size_out) *size_out = size;
    return SR_DATA_OPEN_OK;
}
#elif defined(SR_CD_BACKEND_3DS)
static int data_file_open_below(const char *root_utf8, const char *path,
                                FILE **file_out, uint32_t *size_out) {
    (void)root_utf8; (void)path; (void)file_out; (void)size_out;
    fputs("LITE_LOOSE_DATA_OPEN_UNAVAILABLE: contained host open unavailable\n", stderr);
    return SR_DATA_OPEN_REFUSED;
}
#else /* !_WIN32: the same rule, kept by opening one part of the path at a time ------------- */
static int data_loose_refuse(int refusal) {
#ifdef SR_HLE_THREAD_SELFTEST
    s_data_test_loose_refusal = refusal;
#endif
    fputs(refusal == SR_DATA_LOOSE_REFUSED_OUTSIDE
              ? "host_data: LOOSE_DATA_OUTSIDE_ROOT: a symbolic link stands in a loose file's path "
                "below its data root; refused\n"
              : "host_data: LOOSE_DATA_NOT_REGULAR: a loose file is not a regular disk file; refused\n",
          stderr);
    return SR_DATA_OPEN_REFUSED;
}

/* Open `path`, a name under `root_utf8`, for reading. Every part below the root is opened from
 * the folder before it without following a link, and the last one is judged on the descriptor
 * that is read, so no part is resolved a second time (#4465). The root may itself be reached
 * through a link: the operator chose it. */
static int data_file_open_below(const char *root_utf8, const char *path,
                                FILE **file_out, uint32_t *size_out) {
    size_t root_len = strlen(root_utf8);
    if (strncmp(path, root_utf8, root_len) != 0) return SR_DATA_OPEN_REFUSED;
    char *parts = sr_asset_index_strdup(path + root_len);
    if (!parts) return SR_DATA_OPEN_FAILED;
    int fd = open(root_utf8, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int result = SR_DATA_OPEN_OK;
    if (fd < 0) result = errno == ENOENT ? SR_DATA_OPEN_MISSING : SR_DATA_OPEN_FAILED;
    char *part = parts + strspn(parts, "/");
    if (result == SR_DATA_OPEN_OK && !*part) result = SR_DATA_OPEN_MISSING;
    while (result == SR_DATA_OPEN_OK && *part) {
        char *end = part + strcspn(part, "/");
        char *next = end + strspn(end, "/");
        *end = '\0';
        /* "." names the folder already open, as Windows reads it; it is no link. */
        if (!strcmp(part, ".")) {
            part = next;
            continue;
        }
        if (!strcmp(part, "..")) {
            result = data_loose_refuse(SR_DATA_LOOSE_REFUSED_OUTSIDE);
            break;
        }
        /* O_NONBLOCK: a planted FIFO is refused below instead of holding the open. */
        int flags = O_RDONLY | O_NOFOLLOW | O_CLOEXEC | (*next ? O_DIRECTORY : O_NONBLOCK);
        int child = openat(fd, part, flags);
        if (child < 0) {
            int open_errno = errno;
            struct stat st;
            result = SR_DATA_OPEN_FAILED;
            if (open_errno == ENOENT) {
                result = SR_DATA_OPEN_MISSING;
            } else if (open_errno == ELOOP || open_errno == ENOTDIR) {
                /* Nothing was opened; this only tells a link from a file that stands where the
                 * path needs a folder, which is a missing file. */
                result = fstatat(fd, part, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(st.st_mode)
                    ? data_loose_refuse(SR_DATA_LOOSE_REFUSED_OUTSIDE) : SR_DATA_OPEN_MISSING;
            }
        } else {
            close(fd);
            fd = child;
        }
        part = next;
    }
    free(parts);
    struct stat st;
    if (result == SR_DATA_OPEN_OK && (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)))
        result = data_loose_refuse(SR_DATA_LOOSE_REFUSED_NOT_REGULAR);
    if (result != SR_DATA_OPEN_OK) {
        if (fd >= 0) close(fd);
        return result;
    }
#ifdef SR_HLE_THREAD_SELFTEST
    s_data_test_loose_refusal = SR_DATA_LOOSE_REFUSED_NONE;
#endif
    FILE *file = fdopen(fd, "rb");
    if (!file) {
        close(fd);
        return SR_DATA_OPEN_FAILED;
    }
    uint32_t size = 0;
    if (!sr_stream_size_u32(file, &size)) {
        fclose(file);
        return SR_DATA_OPEN_NO_SIZE;
    }
    if (file_out) *file_out = file;
    else fclose(file);
    if (size_out) *size_out = size;
    return SR_DATA_OPEN_OK;
}
#endif /* _WIN32 */

static int data_loose_file_open_at(const char *root_utf8, const char *key,
                                   FILE **file_out, uint32_t *size_out) {
    if (!root_utf8 || !key || !key[0]) return SR_DATA_OPEN_MISSING;
    char *path = data_loose_path_alloc(root_utf8, key);
    if (!path) return SR_DATA_OPEN_FAILED;
    int result = data_file_open_below(root_utf8, path, file_out, size_out);
    free(path);
    return result;
}

/* The indexed file opened under the root it was found in, by the same rule: a link planted after
 * the index was built is refused, not followed (#4465). */
int data_indexed_file_open(const SrAssetIndexEntry *entry, FILE **file_out,
                           uint32_t *size_out, int *refused_out) {
    if (file_out) *file_out = NULL;
    if (size_out) *size_out = 0;
    if (refused_out) *refused_out = 0;
    const char *root = entry
        ? data_index_root_for_precedence(entry->precedence, s_data_root_utf8) : NULL;
    if (!root || !entry->host) return 0;
    int result = data_file_open_below(root, entry->host, file_out, size_out);
    if (refused_out)
        *refused_out = result == SR_DATA_OPEN_REFUSED ? SR_DATA_REFUSED_FILE
                     : result == SR_DATA_OPEN_NO_SIZE ? SR_DATA_REFUSED_SIZE : 0;
    return result == SR_DATA_OPEN_OK;
}

/* The guest log line for a refused indexed file, one for open and stat. No errno: a refusal is a
 * decision, not a failed call. */
void data_indexed_refusal_log(const char *path, int refused) {
    nk_guest_log(refused == SR_DATA_REFUSED_SIZE
                     ? "host_data: indexed asset size is unavailable or exceeds guest limit for %s\n"
                     : "host_data: indexed asset is refused for %s\n", path);
}

static const char *data_loose_key_for_mount(const char *key, const char *mount) {
    if (!key || !mount) return NULL;
    if (!mount[0]) return key;
    size_t mount_len = strlen(mount);
    if (sr_vfs_strnicmp(key, mount, mount_len) != 0) return NULL;
    if (key[mount_len] == '\0') return "";
    return key[mount_len] == '/' ? key + mount_len + 1u : NULL;
}

/* Open a loose file by the disc's name for it. Setup stores a name outside ASCII in its escaped
 * form (sr_vfs_host_name_from_disc); a file someone put there under the name itself is still
 * found, where the host can spell that name. */
static int data_loose_stored_file_open(const char *root_utf8, const char *key,
                                       FILE **file_out, uint32_t *size_out) {
    if (!root_utf8 || !key || !key[0]) return 0;
    char *stored = NULL;
    int storable = sr_vfs_host_path_from_disc_alloc(key, &stored);
    if (storable < 0) return -1;
    int result = storable ? data_loose_file_open_at(root_utf8, stored, file_out, size_out) : 0;
    free(stored);
    if (result == 0 && sr_vfs_has_plain_host_spelling(key))
        result = data_loose_file_open_at(root_utf8, key, file_out, size_out);
    return result;
}

int data_loose_file_open(const char *key, FILE **file_out,
                                uint32_t *size_out) {
    if (file_out) *file_out = NULL;
    if (size_out) *size_out = 0;
    if (!key || !key[0]) return 0;
    int primary_result = data_loose_stored_file_open(s_data_root_utf8, key,
                                                  file_out, size_out);
    if (primary_result != 0) return primary_result;
    for (size_t i = 0; i < s_data_loose_root_count; i++) {
        const char *relative = data_loose_key_for_mount(key,
                                                        s_data_loose_roots[i].mount);
        if (!relative || !relative[0]) continue;
        int result = data_loose_stored_file_open(s_data_loose_roots[i].host_utf8,
                                             relative, file_out, size_out);
        if (result != 0) return result;
    }
    return 0;
}

/* The folder stored as `relative` below the primary data root; data_loose_folder_find's results. */
static int data_loose_folder_find_at(const char *relative, char **path_out, int *fd_out) {
    static const char outside[] =
        "host_data: LOOSE_DATA_OUTSIDE_ROOT: a link leads a loose folder's path out of its data root; "
        "refused\n";
    char *path = data_loose_path_alloc(s_data_root_utf8, relative);
    if (!path) return SR_DATA_FOLDER_REFUSED;
    int result = SR_DATA_FOLDER_FOUND;
#ifdef _WIN32
    (void)fd_out;
    wchar_t *wide = NULL;
    WIN32_FILE_ATTRIBUTE_DATA attributes;
    if (!sr_wide_path_alloc(path, &wide)) {
        result = SR_DATA_FOLDER_REFUSED;
    } else if (!GetFileAttributesExW(wide, GetFileExInfoStandard, &attributes)) {
        result = SR_DATA_FOLDER_MISSING;
    } else if (!(attributes.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        result = SR_DATA_FOLDER_NOT_FOLDER;
    } else if (attributes.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
        fputs(outside, stderr);
        result = SR_DATA_FOLDER_REFUSED;
    } else {
        /* The attributes are the last part's; a link in a middle folder shows in the final path. */
        wchar_t *root = data_root_final_path_alloc(s_data_root_utf8);
        wchar_t *final = root ? data_root_final_path_alloc(path) : NULL;
        if (!final) {
            fputs("host_data: LOOSE_DATA_PATH_UNVERIFIED: the final path of a loose folder or of its "
                  "data root could not be read; refused\n", stderr);
            result = SR_DATA_FOLDER_REFUSED;
        } else if (wcscmp(root, final) != 0 && !data_final_path_inside(root, final)) {
            fputs(outside, stderr);
            result = SR_DATA_FOLDER_REFUSED;
        }
        free(root);
        free(final);
    }
    free(wide);
#elif defined(SR_CD_BACKEND_3DS)
    /* The SD card's FAT has no links. */
    struct stat st;
    (void)outside;
    (void)fd_out;
    if (stat(path, &st) != 0) result = SR_DATA_FOLDER_MISSING;
    else if (!S_ISDIR(st.st_mode)) result = SR_DATA_FOLDER_NOT_FOLDER;
#else
    /* The root itself may be reached through a link: the operator chose it. */
    int fd = open(s_data_root_utf8, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) result = errno == ENOENT ? SR_DATA_FOLDER_MISSING : SR_DATA_FOLDER_REFUSED;
    const char *rest = path + strlen(s_data_root_utf8);
    while (result == SR_DATA_FOLDER_FOUND && *(rest += strspn(rest, "/"))) {
        char part[NAME_MAX + 1];
        const size_t length = strcspn(rest, "/");
        if (length >= sizeof(part)) {
            result = SR_DATA_FOLDER_MISSING;
            break;
        }
        memcpy(part, rest, length);
        part[length] = '\0';
        rest += length;
        const int child = openat(fd, part, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (child >= 0) {
            close(fd);
            fd = child;
        } else if (errno == ENOENT) {
            result = SR_DATA_FOLDER_MISSING;
        } else if (errno == ELOOP || errno == ENOTDIR) {
            struct stat st;
            if (fstatat(fd, part, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(st.st_mode)) {
                fputs(outside, stderr);
                result = SR_DATA_FOLDER_REFUSED;
            } else {
                result = rest[strspn(rest, "/")] ? SR_DATA_FOLDER_MISSING : SR_DATA_FOLDER_NOT_FOLDER;
            }
        } else {
            result = SR_DATA_FOLDER_REFUSED;
        }
    }
    if (result == SR_DATA_FOLDER_FOUND && fd_out) *fd_out = fd;
    else if (fd >= 0) close(fd);
#endif
    if (result == SR_DATA_FOLDER_FOUND && path_out) *path_out = path;
    else free(path);
    return result;
}

/* The folder the guest calls `key` in the primary data root, reached as a loose file is: by its
 * stored name first, then by the name itself (data_loose_stored_file_open), and a link below the
 * root is refused, never followed. `path_out` (malloc'd) and `fd_out` may be NULL and are set only
 * for SR_DATA_FOLDER_FOUND. On POSIX the descriptor is the folder that was checked, for the caller
 * to read and close; elsewhere it is -1. */
int data_loose_folder_find(const char *key, char **path_out, int *fd_out) {
    if (path_out) *path_out = NULL;
    if (fd_out) *fd_out = -1;
    if (!key) key = "";
    char *stored = NULL;
    const int storable = sr_vfs_host_path_from_disc_alloc(key, &stored);
    if (storable < 0) return SR_DATA_FOLDER_REFUSED;
    int found = storable ? data_loose_folder_find_at(stored, path_out, fd_out) : SR_DATA_FOLDER_MISSING;
    free(stored);
    if (found == SR_DATA_FOLDER_MISSING && sr_vfs_has_plain_host_spelling(key))
        found = data_loose_folder_find_at(key, path_out, fd_out);
    return found;
}

/* 1 when the unpacked files or the archives have a folder at `path`, looked for where sceIoDopen
 * lists it and in the same order; 0 when they have none, or a file of that name comes first;
 * -1 when the folder is refused. The disc and the Memory Stick are the caller's to ask before. */
int data_guest_folder(const char *path) {
    if (sr_ms0_device_path(path) || !io_path_device_known(path) ||
        atomic_load_explicit(&s_data_state, memory_order_acquire) != SR_DATA_STATE_READY) return 0;
    int variant = -2;
    char *key = data_normalize_guest_key(path, &variant);
    if (!key) return 0;
    const int archives = s_data_archive_mode && data_archive_guest_path_allowed(path);
    int found = archives ? data_loose_folder_find(key, NULL, NULL) : SR_DATA_FOLDER_MISSING;
    if (found == SR_DATA_FOLDER_MISSING) {
        SrArchiveFile file;
        found = sr_asset_index_has_dir(&s_data_index, key) ||
                (archives && sr_archive_vfs_has_dir(&s_archive_vfs, key) && !host_data_lookup(path) &&
                 !sr_archive_vfs_lookup(&s_archive_vfs, key, variant, &file));
    }
    free(key);
    return found == SR_DATA_FOLDER_NOT_FOLDER ? 0 : found;
}

/* Build the extracted-data index ONCE, before guest execution starts.
 *
 * Applicability predicate: the route applies iff an operator explicitly
 * configured SR_DATAROOT, OR the build profile declares an expected census
 * (sr_title_config_expected_data_file_count() > 0, set only when a title manifest configures expected_data_file_count). A generic profile
 * without SR_DATAROOT terminates DISABLED with ZERO filesystem enumeration --
 * a tree staged for one title can no longer be enumerated on behalf of another
 * build or a synthetic guest. Census internals (walk, normalization, sort,
 * publication checks, diagnostics) are unchanged from the historical lazy
 * implementation; only WHEN it runs and WHO may trigger it changed. */
int sr_host_data_prepare(void) {
#ifdef SR_HLE_THREAD_SELFTEST
    s_data_test_build_attempts++;
    if (s_data_test_guest_started &&
        atomic_load_explicit(&s_data_state, memory_order_acquire) != SR_DATA_STATE_READY)
        s_data_test_builds_after_guest++;
#endif
    int expected = SR_DATA_STATE_UNINITIALIZED;
    if (!atomic_compare_exchange_strong_explicit(&s_data_state, &expected,
                                                 SR_DATA_STATE_INITIALIZING,
                                                 memory_order_acq_rel,
                                                 memory_order_acquire)) {
        /* Idempotent for repeat calls (selftests, future callers): a route
         * already terminal or being prepared is never re-scanned here. */
        return atomic_load_explicit(&s_data_state, memory_order_acquire);
    }
    data_loose_roots_clear();
    wchar_t *configured_root = NULL;
    int configured_present = 0;
    int env_ok = sr_wide_env_alloc(L"SR_DATAROOT", &configured_root, &configured_present);
    if (!configured_present && sr_title_config_expected_data_file_count() == 0) {
        free(configured_root);
        data_loose_roots_clear();
        atomic_store_explicit(&s_data_state, SR_DATA_STATE_DISABLED, memory_order_release);
        fprintf(stderr, "host_data: disabled (no SR_DATAROOT configured and this profile "
                        "declares no extracted-data census); guest lookups will fall back "
                        "to disc/VFS\n");
        return SR_DATA_STATE_DISABLED;
    }
#if defined(SR_CD_BACKEND_3DS) && !defined(SR_CD_FAT)
    /* A directory census needs descriptor-relative probes. Reject the
     * configured census before inspecting any names on the SD card. */
    free(configured_root);
    atomic_store_explicit(&s_data_state, SR_DATA_STATE_FAILED, memory_order_release);
    fputs("LITE_HOST_DATA_CENSUS_UNAVAILABLE: descriptor-relative scan unavailable\n", stderr);
    return SR_DATA_STATE_FAILED;
#endif
    SrAssetIndex temporary;
    sr_asset_index_init(&temporary);
    sr_archive_vfs_destroy(&s_archive_vfs);
    sr_archive_vfs_init(&s_archive_vfs);
    free(s_data_root_utf8);
    s_data_root_utf8 = NULL;
    s_data_archive_mode = 0;
    const char *root_label = "<configured SR_DATAROOT>";
    fprintf(stderr, "host_data: scanning %s ...\n", root_label);
    wchar_t *root_wide = NULL;
    int root_ok = env_ok && configured_present && configured_root && configured_root[0] &&
                  sr_wide_configured_root_wide_alloc(configured_root, &root_wide);
    if (!root_ok) {
        if (!env_ok)
            fprintf(stderr, "host_data: SR_DATAROOT could not be read\n");
        else if (configured_present)
            fprintf(stderr, "host_data: SR_DATAROOT is configured but is not a valid absolute path\n");
        else
            fprintf(stderr, "host_data: extracted-data census requires a configured SR_DATAROOT\n");
    }
    free(configured_root);
    if (root_ok && !data_root_validate(root_wide, 1)) root_ok = 0;
    if (root_ok && !data_loose_root_parse(root_wide)) root_ok = 0;
    size_t primary_count = 0;
    size_t archive_count = 0;
    int archive_mode = 0;
    uint64_t phase_started = 0;
    if (root_ok) {
        SR_DATA_TEST_PHASE_START(phase_started);
        archive_mode = archive_data_discover(root_wide, &s_archive_vfs, &archive_count);
        SR_DATA_TEST_PHASE_STOP(SR_DATA_TEST_PHASE_ARCHIVE_DISCOVER, phase_started);
        if (archive_mode < 0) root_ok = 0;
    }
    int walk_ok = root_ok;
    if (walk_ok && archive_mode > 0) {
        s_data_archive_mode = 1;
        if (!sr_wide_to_utf8_alloc(root_wide, &s_data_root_utf8)) walk_ok = 0;
        primary_count = sr_archive_vfs_entry_count(&s_archive_vfs);
        SR_DATA_TEST_PHASE_START(phase_started);
        if (!data_validate_archive_index(primary_count)) walk_ok = 0;
        SR_DATA_TEST_PHASE_STOP(SR_DATA_TEST_PHASE_VALIDATE, phase_started);
        if (walk_ok) {
            SR_DATA_TEST_PHASE_START(phase_started);
            walk_ok = data_loose_content_walk(root_wide, &temporary);
            SR_DATA_TEST_PHASE_STOP(SR_DATA_TEST_PHASE_LOOSE_WALK, phase_started);
            SR_DATA_TEST_PHASE_START(phase_started);
            if (walk_ok && temporary.count != 0u &&
                !sr_asset_index_finalize(&temporary)) walk_ok = 0;
            if (walk_ok && temporary.count != 0u &&
                !data_validate_duplicate_policy(&temporary, root_wide)) walk_ok = 0;
            SR_DATA_TEST_PHASE_STOP(SR_DATA_TEST_PHASE_FINALIZE, phase_started);
        }
    } else if (walk_ok) {
        sr_archive_vfs_destroy(&s_archive_vfs);
        sr_archive_vfs_init(&s_archive_vfs);
        SR_DATA_TEST_PHASE_START(phase_started);
        /* The root the indexed reads are checked against. */
        walk_ok = sr_wide_to_utf8_alloc(root_wide, &s_data_root_utf8) &&
                  data_walk(root_wide, "", NULL, NULL, 0u, &temporary, 0u);
        SR_DATA_TEST_PHASE_STOP(SR_DATA_TEST_PHASE_PRIMARY_WALK, phase_started);
        if (walk_ok) {
            primary_count = temporary.count;
            SR_DATA_TEST_PHASE_START(phase_started);
            walk_ok = data_loose_content_walk(root_wide, &temporary);
            SR_DATA_TEST_PHASE_STOP(SR_DATA_TEST_PHASE_LOOSE_WALK, phase_started);
        }
        SR_DATA_TEST_PHASE_START(phase_started);
        if (walk_ok && !sr_asset_index_finalize(&temporary)) walk_ok = 0;
        if (walk_ok && !data_validate_duplicate_policy(&temporary, root_wide)) walk_ok = 0;
        SR_DATA_TEST_PHASE_STOP(SR_DATA_TEST_PHASE_FINALIZE, phase_started);
        SR_DATA_TEST_PHASE_START(phase_started);
        if (walk_ok && !data_validate_index(&temporary, primary_count)) walk_ok = 0;
        SR_DATA_TEST_PHASE_STOP(SR_DATA_TEST_PHASE_VALIDATE, phase_started);
    }
    if (!walk_ok) {
        fprintf(stderr, "host_data: index initialization failed; refusing partial index\n");
        free(root_wide);
        sr_asset_index_destroy(&temporary);
        sr_archive_vfs_destroy(&s_archive_vfs);
        free(s_data_root_utf8);
        s_data_root_utf8 = NULL;
        data_loose_roots_clear();
        s_data_archive_mode = 0;
        atomic_store_explicit(&s_data_state, SR_DATA_STATE_FAILED, memory_order_release);
        return SR_DATA_STATE_FAILED;
    }
    free(root_wide);
    if (archive_mode > 0) {
        int loose_index_present = temporary.count != 0u;
        SR_DATA_TEST_PHASE_START(phase_started);
        if (loose_index_present &&
            !sr_asset_index_publish(&s_data_index, &temporary)) {
            fprintf(stderr, "host_data: failed to publish loose-content index\n");
            sr_asset_index_destroy(&temporary);
            sr_asset_index_destroy(&s_data_index);
            sr_asset_index_init(&s_data_index);
            sr_archive_vfs_destroy(&s_archive_vfs);
            free(s_data_root_utf8);
            s_data_root_utf8 = NULL;
            data_loose_roots_clear();
            s_data_archive_mode = 0;
            atomic_store_explicit(&s_data_state, SR_DATA_STATE_FAILED, memory_order_release);
            return SR_DATA_STATE_FAILED;
        }
        SR_DATA_TEST_PHASE_STOP(SR_DATA_TEST_PHASE_PUBLISH, phase_started);
        if (!loose_index_present) {
            sr_asset_index_destroy(&s_data_index);
            sr_asset_index_init(&s_data_index);
        }
        sr_asset_index_destroy(&temporary);
        atomic_store_explicit(&s_data_state, SR_DATA_STATE_READY, memory_order_release);
        fprintf(stderr, "host_data: mounted %zu archives with %zu members under %s\n",
                archive_count, primary_count, root_label);
        data_report_phases();
        return SR_DATA_STATE_READY;
    }
    SR_DATA_TEST_PHASE_START(phase_started);
    if (!sr_asset_index_publish(&s_data_index, &temporary)) {
        fprintf(stderr, "host_data: failed to publish finalized index\n");
        sr_asset_index_destroy(&temporary);
        sr_archive_vfs_destroy(&s_archive_vfs);
        free(s_data_root_utf8);
        s_data_root_utf8 = NULL;
        data_loose_roots_clear();
        atomic_store_explicit(&s_data_state, SR_DATA_STATE_FAILED, memory_order_release);
        return SR_DATA_STATE_FAILED;
    }
    SR_DATA_TEST_PHASE_STOP(SR_DATA_TEST_PHASE_PUBLISH, phase_started);
    atomic_store_explicit(&s_data_state, SR_DATA_STATE_READY, memory_order_release);
    fprintf(stderr, "host_data: indexed %zu files under %s\n", s_data_index.count, root_label);
    if (s_data_index.count != primary_count) {
        fprintf(stderr, "host_data: configured root contributed %zu of them; %zu came from "
                        "configured loose roots\n",
                primary_count, s_data_index.count - primary_count);
    }
    data_report_phases();
    return SR_DATA_STATE_READY;
}

/* Entry count of the published index; only meaningful after READY. Used by the
 * driver's BOOT_EVENT index_prepare_end record so a boot log states how much
 * was prepared without exposing internal structures. */
size_t sr_host_data_entry_count(void) {
    if (atomic_load_explicit(&s_data_state, memory_order_acquire) != SR_DATA_STATE_READY)
        return 0u;
    return s_data_archive_mode ? sr_archive_vfs_entry_count(&s_archive_vfs)
                               : s_data_index.count;
}

#ifdef SR_HLE_THREAD_SELFTEST
/* Test-build-only white-box accessors for the preparation contract. Production
 * builds compile none of this. */
void sr_hle_test_data_mark_guest_start(void) { s_data_test_guest_started = 1; }
unsigned long sr_hle_test_data_walk_calls(void) { return s_data_test_walk_calls; }
unsigned long sr_hle_test_data_build_attempts(void) { return s_data_test_build_attempts; }
unsigned long sr_hle_test_data_builds_after_guest(void) { return s_data_test_builds_after_guest; }
unsigned long long sr_hle_test_data_phase_ms(unsigned int phase) {
    return phase < SR_DATA_TEST_PHASE_COUNT ?
        (unsigned long long)s_data_test_phase_ms[phase] : 0u;
}
/* Enumeration work counters: how many directory entries the census read and how
 * many per-file metadata opens it made. Deterministic, so a scaling assertion
 * can be proved by them instead of by the wall clock. */
unsigned long long sr_hle_test_data_scan_names(void) { return s_data_test_scan_names; }
unsigned long long sr_hle_test_data_scan_probes(void) { return s_data_test_scan_probes; }
int sr_hle_test_data_state(void) {
    return atomic_load_explicit(&s_data_state, memory_order_acquire);
}
size_t sr_hle_test_data_entry_count(void) {
    return s_data_archive_mode ? sr_archive_vfs_entry_count(&s_archive_vfs)
                               : s_data_index.count;
}

/* Test-build-only: does any published entry's key begin with `key_prefix`?  Lets a
 * test prove that a route addition did NOT re-index a root it was told to skip
 * (a count alone cannot tell a skipped root from a de-duplicated one). */
int sr_hle_test_data_key_seen(const char *key_prefix) {
    if (!key_prefix ||
        atomic_load_explicit(&s_data_state, memory_order_acquire) != SR_DATA_STATE_READY) {
        return 0;
    }
    size_t prefix_len = strlen(key_prefix);
    for (size_t i = 0; i < s_data_index.count; i++) {
        if (strncmp(s_data_index.entries[i].key, key_prefix, prefix_len) == 0) return 1;
    }
    return 0;
}

/* The Windows opens of archive discovery (#4813) and of the walk's readability check (#4820):
 * pace each open by `ms`, and the most opens seen in flight at once since the last reset (-1 on
 * POSIX, which opens them in turn). */
void sr_hle_test_data_archive_open_pace(int ms) {
#ifdef _WIN32
    s_data_test_open_pace_ms = ms;
#else
    (void)ms;
#endif
}
/* Force the number of threads Windows opens those files on (0: automatic, 1: one at a
 * time), and make the parallel open of the 1-based `slot` report out of memory (0: none). */
void sr_hle_test_data_archive_open_threads(int threads, int fail_slot) {
#ifdef _WIN32
    s_data_test_open_threads = threads;
    s_data_test_fail_parallel_open = fail_slot;
#else
    (void)threads;
    (void)fail_slot;
#endif
}
/* Start no helper thread (`no_helpers`). */
void sr_hle_test_data_archive_open_faults(int no_helpers) {
#ifdef _WIN32
    s_data_test_fail_helper_start = no_helpers;
#else
    (void)no_helpers;
#endif
}
/* The helpers the last parallel open started, and, when the one-at-a-time mount took over,
 * how many archives it still held and how many mounts and allocated mount and index slots
 * the index had (each -1 when it did not take over; all -1 on POSIX). */
void sr_hle_test_data_archive_open_stats(long *helpers_started, long *retry_held,
                                         long *retry_mounts, long *retry_capacity) {
#ifdef _WIN32
    if (helpers_started) *helpers_started = s_data_test_helpers_started;
    if (retry_held) *retry_held = s_data_test_retry_held;
    if (retry_mounts) *retry_mounts = s_data_test_retry_mounts;
    if (retry_capacity) *retry_capacity = s_data_test_retry_capacity;
#else
    if (helpers_started) *helpers_started = -1;
    if (retry_held) *retry_held = -1;
    if (retry_mounts) *retry_mounts = -1;
    if (retry_capacity) *retry_capacity = -1;
#endif
}
long sr_hle_test_data_archive_opens_peak(void) {
#ifdef _WIN32
    return (long)InterlockedCompareExchange(&s_data_test_opens_peak, 0, 0);
#else
    return -1;
#endif
}

void sr_hle_test_data_reset(int pace_ms) {
    sr_asset_index_destroy(&s_data_index);
    sr_asset_index_init(&s_data_index);
    sr_archive_vfs_destroy(&s_archive_vfs);
    sr_archive_vfs_init(&s_archive_vfs);
    sr_archive_vfs_test_fail_adopt(0);
    free(s_data_root_utf8);
    s_data_root_utf8 = NULL;
    data_loose_roots_clear();
    s_data_archive_mode = 0;
    atomic_store_explicit(&s_data_state, SR_DATA_STATE_UNINITIALIZED, memory_order_release);
    s_data_test_walk_calls = 0;
    s_data_test_build_attempts = 0;
    s_data_test_builds_after_guest = 0;
    s_data_test_scan_names = 0;
    s_data_test_scan_probes = 0;
    s_data_test_guest_started = 0;
    s_data_test_pace_ms = pace_ms;
    s_data_test_archive_walk_hook = NULL;
    s_data_test_loose_refusal = 0;
    s_data_test_fail_final_path = 0;
#ifdef _WIN32
    s_data_test_open_pace_ms = 0;
    s_data_test_opens_active = 0;
    s_data_test_opens_peak = 0;
    s_data_test_open_threads = 0;
    s_data_test_fail_parallel_open = 0;
    s_data_test_fail_helper_start = 0;
    s_data_test_helpers_started = 0;
    s_data_test_retry_held = -1;
    s_data_test_retry_mounts = -1;
    s_data_test_retry_capacity = -1;
#endif
    memset(s_data_test_phase_ms, 0, sizeof(s_data_test_phase_ms));
}

/* The loose read's last refusal (SR_DATA_LOOSE_REFUSED_*; 0 after a checked read), the Windows
 * final-path queries to fail (1 the data root's, 2 the file's, 3 both), and its containment rule on two given final
 * paths. POSIX needs no final path: the switch does nothing there and the rule is 0. */
int sr_hle_test_data_loose_refusal(void) { return s_data_test_loose_refusal; }
void sr_hle_test_data_fail_final_path(int whose) { s_data_test_fail_final_path = whose; }
int sr_hle_test_data_final_path_inside(const wchar_t *root, const wchar_t *final) {
#ifdef _WIN32
    return data_final_path_inside(root, final);
#else
    (void)root; (void)final;
    return 0;
#endif
}

void sr_hle_test_data_set_archive_walk_hook(void (*hook)(const wchar_t *dir)) {
    s_data_test_archive_walk_hook = hook;
}
#endif

/* A "." part names the folder it stands in, as the disc reader takes it (iso_resolve). */
static void data_key_drop_dots(char *key) {
    char *out = key;
    for (const char *part = key; *part;) {
        const size_t length = strcspn(part, "/");
        const size_t step = length + (part[length] == '/');
        if (length != 1u || part[0] != '.') {
            memmove(out, part, step);
            out += step;
        }
        part += step;
    }
    *out = '\0';
}

char *data_normalize_guest_key(const char *guest_path, int *wanted_variant) {
    if (!guest_path || !wanted_variant) return NULL;
    /* Strip device prefix the same way iso_lookup does. */
    const char *p = guest_path;
    const char *c = strchr(p, ':');
    if (c) p = c + 1;
    while (*p == '/' || *p == '\\') p++;
    /* Cache keys are relative to an archive output directory (e.g. "data/menu/text/x.to"), but
     * the game may request the same file by its full "PSP_GAME/USRDIR/..." path. Strip
     * those leading segments so the binary search matches regardless of which form the
     * guest passes. */
    /* Each test must strip the separator along with the name, which means the
     * count has to include it: "PSP_GAME/" is nine characters, "USRDIR/" is seven.
     * A PSP_GAME test that compares and advances eight -- the name without its
     * separator -- leaves `p` as "/USRDIR/<rel>", so the USRDIR test cannot
     * match and the key comes out as "/usrdir/<rel>".  Every
     * `disc0:/PSP_GAME/USRDIR/<rel>` lookup would then miss the index and fall
     * through to the ISO route. That is an implementation off-by-one, not a
     * property of the PSP path grammar. */
    if (sr_vfs_strnicmp(p, "PSP_GAME/", 9) == 0 || sr_vfs_strnicmp(p, "PSP_GAME\\", 9) == 0) p += 9;
    if (sr_vfs_strnicmp(p, "USRDIR/", 7) == 0 || sr_vfs_strnicmp(p, "USRDIR\\", 7) == 0) p += 7;
    /* The folder itself, named without a slash at the end. */
    else if (io_path_equals_ci(p, "USRDIR")) p += 6;
    /* Localized roots are selected by the game itself.  For this build the table is
     * data_00_USE, data_02_FRE, data_03_SPA, ... and the matching archives are .xb0,
     * .xb2, .xb3, ... with internal paths rooted at plain data/. */
    *wanted_variant = -2;          /* -2 = unqualified path */
    const char *localized_tail = NULL;
    size_t guest_key_length = strlen(p);
    if (guest_key_length >= 8u && sr_vfs_strnicmp(p, "data_", 5) == 0 &&
        p[5] >= '0' && p[5] <= '9' && p[6] >= '0' && p[6] <= '9' &&
        p[7] == '_') {
        const char *slash = strpbrk(p + 8, "/\\");
        if (slash) {
            *wanted_variant = (p[5] - '0') * 10 + (p[6] - '0');
            localized_tail = slash;
        }
    }
    /* Lowercase fold. guest_path is NUL-terminated by guest_cstr, so take its
     * length up front and only read defined bytes (avoids reading uninitialized
     * tail bytes / garbage past the terminator). */
    char *localized = NULL;
    if (localized_tail) {
        size_t tail_len = strlen(localized_tail);
        if (tail_len > SIZE_MAX - 5u) return NULL;
        localized = (char *)malloc(tail_len + 5u);
        if (!localized) return NULL;
        memcpy(localized, "data", 4u);
        memcpy(localized + 4u, localized_tail, tail_len + 1u);
        p = localized;
    }
    size_t length = strlen(p);
    char *key = (char *)malloc(length + 1u);
    if (!key) { free(localized); return NULL; }
    memcpy(key, p, length + 1u);
    /* A Shift-JIS pair keeps its trail byte, so 0x83 0x41 and 0x83 0x61 are two keys
     * (audit 2026-11-17 F-27cbd9cd). */
    sr_vfs_fold_guest_key(key);
    data_key_drop_dots(key);
    free(localized);
    return key;
}

/* Case-fold the guest key and binary-search the complete cache.
 *
 * Guest-time consumption contract: only a TERMINAL route state is consumed.
 * A non-terminal observation means preparation never ran (or has not finished)
 * before guest execution reached a lookup -- the exact early-boot stall this
 * seam exists to prevent. The lookup therefore refuses with ONE bounded
 * diagnostic and never begins, resumes, or waits on a census here.
 *
 * The unpacked files stand for the disc's, and the key drops the device name, so a Memory Stick
 * name or an unknown device is refused first: a missing ms0: or ef0: file never finds the disc's
 * (#5928, #6285). */
const SrAssetIndexEntry *host_data_lookup(const char *guest_path) {
    if (sr_ms0_device_path(guest_path) || !io_path_device_known(guest_path)) return NULL;
    int state = atomic_load_explicit(&s_data_state, memory_order_acquire);
    if (state != SR_DATA_STATE_READY) {
        static atomic_int s_data_lookup_warned;
        if (!atomic_exchange_explicit(&s_data_lookup_warned, 1, memory_order_acq_rel)) {
            fprintf(stderr, "host_data: lookup refused before preparation reached a "
                            "terminal state (state=%d); disc/VFS fallback stays active\n",
                    state);
        }
        return NULL;
    }
    int wanted_variant = -2;
    char *key = data_normalize_guest_key(guest_path, &wanted_variant);
    if (!key) return NULL;
    size_t first = sr_asset_index_lower_bound(&s_data_index, key);
    const SrAssetIndexEntry *chosen = NULL;
    for (size_t i = first; i < s_data_index.count &&
                           strcmp(s_data_index.entries[i].key, key) == 0; i++) {
        const SrAssetIndexEntry *candidate = &s_data_index.entries[i];
        /* Same selection rule enumeration uses, so a name sceIoDread reported
         * is a name sceIoOpen resolves under the identical variant. */
        if (!sr_asset_index_variant_selected(candidate->variant, wanted_variant)) continue;
        if (wanted_variant >= 0) { chosen = candidate; break; }
        if (!chosen ||
            (candidate->variant == -1 && chosen->variant != -1) ||
            (candidate->variant == chosen->variant &&
             candidate->precedence < chosen->precedence) ||
            (chosen->variant != -1 && candidate->variant < chosen->variant)) {
            chosen = candidate;
        }
    }
    free(key);
    return chosen;
}

int io_path_equals_ci(const char *path, const char *expected) {
    size_t length = strlen(expected);
    return path && strlen(path) == length && sr_vfs_strnicmp(path, expected, length) == 0;
}

int io_path_is_disc_device(const char *path) {
    return path && (sr_vfs_strnicmp(path, "disc0:", 6) == 0 ||
                    sr_vfs_strnicmp(path, "umd:", 4) == 0);
}

IoRawDevicePath io_raw_device_path(const char *path) {
    if (io_path_equals_ci(path, "umd0:") || io_path_equals_ci(path, "umd0:/"))
        return IO_RAW_DEVICE_UMD0;
    if (io_path_equals_ci(path, "umd1:") || io_path_equals_ci(path, "umd1:/"))
        return IO_RAW_DEVICE_UMD1;
    if (io_path_equals_ci(path, "umd:"))
        return IO_RAW_DEVICE_UMD_ALIAS;
    if (io_path_equals_ci(path, "msstor0p1:/"))
        return IO_RAW_DEVICE_MSSTOR0P1;
    return IO_RAW_DEVICE_NONE;
}

int data_archive_guest_path_allowed(const char *guest_path) {
    if (!guest_path || !guest_path[0]) return 0;
    if (!strchr(guest_path, ':')) return 1;
    return io_path_is_disc_device(guest_path) ||
           (sr_vfs_strnicmp(guest_path, "host", 4) == 0 &&
            guest_path[4] >= '0' && guest_path[4] <= '9' && guest_path[5] == ':');
}

/* ---- The saves claims record (#2744, nk_memstick_layout.h) ----
 *
 * With SR_SAVES_CLAIMS naming <saves>/.nakagawa-claims/<DISC_ID>.json, the runtime records the
 * names this game uses on the shared Memory Stick: each savedata gameName of a save it wrote
 * (hle_utility.c) and each file it creates on ms0: outside PSP/SAVEDATA
 * (h_io_open_path_stock), under its new name once the game renames it or a folder above it
 * (h_IoRename). Names only, never save contents. The record is read once, and rewritten only when
 * a name appears or changes. Unset or empty, nothing is recorded and nothing is printed.
 *
 * Nothing here changes what the guest's call returns: every outcome is a note on stderr, printed
 * once per run for each code and never holding a path or a save name. A newer or damaged record
 * (SAVES_CLAIMS_NEWER, SAVES_CLAIMS_DAMAGED), or one that cannot be read (SAVES_CLAIMS_IO), is
 * never replaced: the run records nothing more. A name the record cannot hold is left out
 * (SAVES_CLAIMS_NAME_REFUSED, SAVES_CLAIMS_FULL). A write that fails (SAVES_CLAIMS_WRITE_FAILED,
 * with the error number) is tried again with the game's next save and the next Memory Stick file
 * it opens for writing, whatever their names, until the record is written (#5945). */
#if defined(__3DS__) || defined(NK_NEWLIB_DATA)
/* The Lite 3DS build (mk/lite_3ds.mk) links neither the claims record
 * (src/core/nk_memstick_layout.c) nor the file platform it needs, and nothing there sets
 * SR_SAVES_CLAIMS. A value set anyway is refused by name, once a run (SAVES_CLAIMS_UNSUPPORTED),
 * and nothing is recorded; the guest's call returns what it would without the variable. */
static atomic_int s_claims_read;   /* 0 not read yet, 1 read */

static int claims_active(void) {
    if (atomic_exchange(&s_claims_read, 1) == 0) {
        char *env = NULL;
        int present = 0;
        if (sr_utf8_env_alloc(L"SR_SAVES_CLAIMS", &env, &present) && present && env && env[0])
            fprintf(stderr, "SAVES_CLAIMS_UNSUPPORTED: this build keeps no saves claims record; "
                    "this run records no names\n");
        free(env);
    }
    return 0;
}

void sr_saves_claims_game_name(const char *game_name) {
    (void)game_name;
    (void)claims_active();
}

/* Never reached: claims_active() is false here. */
static void claims_created_file(const char *guest_path) {
    (void)guest_path;
}

void sr_saves_claims_renamed(const char *old_guest, const char *new_guest) {
    (void)old_guest;
    (void)new_guest;
    (void)claims_active();
}

void sr_hle_test_saves_claims_reset(void) {
    atomic_store(&s_claims_read, 0);
}
#else
enum {
    CLAIMS_NOTE_NEWER = 1u << 0,
    CLAIMS_NOTE_DAMAGED = 1u << 1,
    CLAIMS_NOTE_IO = 1u << 2,
    CLAIMS_NOTE_REFUSED = 1u << 3,
    CLAIMS_NOTE_FULL = 1u << 4,
    CLAIMS_NOTE_WRITE = 1u << 5
};
static atomic_flag s_claims_lock = ATOMIC_FLAG_INIT;
static int s_claims_state;        /* 0 not read yet, 1 recording, -1 off for this run */
static char *s_claims_path;
static NkMemstickClaims s_claims;
static unsigned s_claims_noted;
static bool s_claims_unwritten;   /* a write failed: s_claims holds names the file lacks */

static void claims_note(unsigned bit, const char *text, int os_error) {
    if (s_claims_noted & bit) return;
    s_claims_noted |= bit;
    if (bit == CLAIMS_NOTE_WRITE)
        fprintf(stderr, "%s (error %d)\n", text, os_error);
    else
        fprintf(stderr, "%s\n", text);
}

static void claims_note_result(NkMemstickClaimsResult result, int os_error) {
    switch (result) {
    case NK_MEMSTICK_CLAIMS_NEWER:
        claims_note(CLAIMS_NOTE_NEWER, "SAVES_CLAIMS_NEWER: a later Nakagawa wrote the saves "
                    "claims record; it is kept as it is and this run records no names", 0);
        break;
    case NK_MEMSTICK_CLAIMS_DAMAGED:
        claims_note(CLAIMS_NOTE_DAMAGED, "SAVES_CLAIMS_DAMAGED: the saves claims record is "
                    "damaged; it is kept as it is and this run records no names", 0);
        break;
    case NK_MEMSTICK_CLAIMS_INVALID:
        claims_note(CLAIMS_NOTE_REFUSED, "SAVES_CLAIMS_NAME_REFUSED: a name the game used is "
                    "not one the saves claims record can hold; it is not recorded", 0);
        break;
    case NK_MEMSTICK_CLAIMS_FULL:
        claims_note(CLAIMS_NOTE_FULL, "SAVES_CLAIMS_FULL: the saves claims record holds as many "
                    "names as it may; a new one is not recorded", 0);
        break;
    default:
        s_claims_unwritten = true;
        claims_note(CLAIMS_NOTE_WRITE, "SAVES_CLAIMS_WRITE_FAILED: the saves claims record "
                    "could not be written", os_error);
        break;
    }
}

/* Caller holds s_claims_lock. Write the record again after a write that failed. One that fails
 * again is not noted again, and leaves the next call to try. */
static void claims_retry_locked(void) {
    int os_error = 0;
    s_claims_unwritten = false;
    NkMemstickClaimsResult result = nk_memstick_claims_write_file(s_claims_path, &s_claims, &os_error);
    if (result == NK_MEMSTICK_CLAIMS_OK) return;
    claims_note_result(result, os_error);
    if (result == NK_MEMSTICK_CLAIMS_NEWER || result == NK_MEMSTICK_CLAIMS_DAMAGED)
        s_claims_state = -1;
}

/* Caller holds s_claims_lock. Whether this run records names, reading the record the first
 * time and writing one that an earlier write could not. */
static int claims_ready_locked(void) {
    if (s_claims_state > 0 && s_claims_unwritten) claims_retry_locked();
    if (s_claims_state) return s_claims_state > 0;
    s_claims_state = -1;
    char *env = NULL, disc_id[NK_MEMSTICK_CLAIMS_NAME_MAX_BYTES + 1u];
    int present = 0;
    if (!sr_utf8_env_alloc(L"SR_SAVES_CLAIMS", &env, &present) || !present || !env || !env[0]) {
        free(env);
        return 0;
    }
    if (!nk_memstick_claims_disc_id_of(env, disc_id)) {
        free(env);
        claims_note_result(NK_MEMSTICK_CLAIMS_IO, EINVAL);
        return 0;
    }
    NkMemstickClaimsResult read = nk_memstick_claims_read_file(env, &s_claims, NULL, 0u);
    if (read == NK_MEMSTICK_CLAIMS_ABSENT && nk_memstick_claims_init(&s_claims, disc_id))
        read = NK_MEMSTICK_CLAIMS_OK;
    if (read != NK_MEMSTICK_CLAIMS_OK) {
        free(env);
        nk_memstick_claims_free(&s_claims);
        if (read == NK_MEMSTICK_CLAIMS_IO)
            claims_note(CLAIMS_NOTE_IO, "SAVES_CLAIMS_IO: the saves claims record cannot be "
                        "read; it is kept as it is and this run records no names", 0);
        else
            claims_note_result(read, 0);
        return 0;
    }
    s_claims_path = env;
    s_claims_state = 1;
    return 1;
}

/* Whether this run records names (SR_SAVES_CLAIMS is set and its record can be kept). */
static int claims_active(void) {
    while (atomic_flag_test_and_set_explicit(&s_claims_lock, memory_order_acquire)) { }
    const int active = claims_ready_locked();
    atomic_flag_clear_explicit(&s_claims_lock, memory_order_release);
    return active;
}

/* Caller holds s_claims_lock and the record is in use. Write it, or name why it is not. */
static void claims_write_locked(void) {
    int os_error = 0;
    NkMemstickClaimsResult result = nk_memstick_claims_write_file(s_claims_path, &s_claims, &os_error);
    if (result == NK_MEMSTICK_CLAIMS_NEWER || result == NK_MEMSTICK_CLAIMS_DAMAGED) {
        /* Another program changed the record since it was read: it stays as it is. */
        claims_note_result(result, 0);
        s_claims_state = -1;
    } else if (result != NK_MEMSTICK_CLAIMS_OK) {
        claims_note_result(NK_MEMSTICK_CLAIMS_IO, os_error);
    }
}

/* Record one name: a game name, or a stick path. */
static void claims_record(int path, const char *name) {
    while (atomic_flag_test_and_set_explicit(&s_claims_lock, memory_order_acquire)) { }
    if (claims_ready_locked()) {
        bool added = false;
        NkMemstickClaimsResult result = path ? nk_memstick_claims_add_path(&s_claims, name, &added)
                                             : nk_memstick_claims_add_game_name(&s_claims, name, &added);
        if (result != NK_MEMSTICK_CLAIMS_OK) claims_note_result(result, 0);
        else if (added) claims_write_locked();
    }
    atomic_flag_clear_explicit(&s_claims_lock, memory_order_release);
}

/* A savedata call's gameName, read by the caller from the call's own parameter block. */
void sr_saves_claims_game_name(const char *game_name) {
    if (game_name && game_name[0]) claims_record(0, game_name);
}

/* The stick path of `guest_path` (ms0: or fatms0:): the part after the device, with '/' between
 * non-empty components, and empty when it is too long for the record. 0 when it is on another
 * device; else 1, or 2 for a path under PSP/SAVEDATA. */
static int claims_stick_path(const char *guest_path,
                             char path[NK_MEMSTICK_CLAIMS_PATH_MAX_BYTES + 2u]) {
    const char *rel = NULL;
    if (sr_ms0_classify(guest_path, &rel) != SR_MS0_OWNED || !rel) return 0;
    const size_t capacity = NK_MEMSTICK_CLAIMS_PATH_MAX_BYTES + 2u;
    size_t length = 0u, components = 0u;
    int too_long = 0, savedata = 0;
    for (const char *part = rel; *part;) {
        size_t span = strcspn(part, "/\\");
        if (span) {
            if (length + (length ? 1u : 0u) + span >= capacity) {
                too_long = 1;
                break;
            }
            if (length) path[length++] = '/';
            memcpy(path + length, part, span);
            length += span;
            if (components == 0u && span == 3u && sr_vfs_strnicmp(part, "PSP", 3u) == 0)
                savedata = 1;
            else if (components == 1u && savedata && span == 8u &&
                     sr_vfs_strnicmp(part, "SAVEDATA", 8u) == 0)
                savedata = 2;
            else if (components <= 1u)
                savedata = 0;
            components++;
        }
        part += span;
        if (*part) part++;
    }
    path[length] = '\0';
    if (too_long) path[0] = '\0';   /* the record refuses it by name, never cut to another path */
    return savedata == 2 && components > 2u ? 2 : 1;
}

/* A file the guest just created at `guest_path`. One under PSP/SAVEDATA belongs to a save and is
 * not recorded here. */
static void claims_created_file(const char *guest_path) {
    char path[NK_MEMSTICK_CLAIMS_PATH_MAX_BYTES + 2u];
    if (claims_stick_path(guest_path, path) == 1) claims_record(1, path);
}

/* The guest renamed a file or a folder. What the record lists there moves with it; a file it does
 * not list is not taken over (nk_memstick_claims_rename_path has the rule). */
void sr_saves_claims_renamed(const char *old_guest, const char *new_guest) {
    char from[NK_MEMSTICK_CLAIMS_PATH_MAX_BYTES + 2u], to[NK_MEMSTICK_CLAIMS_PATH_MAX_BYTES + 2u];
    if (!claims_stick_path(old_guest, from) || !claims_stick_path(new_guest, to)) return;
    while (atomic_flag_test_and_set_explicit(&s_claims_lock, memory_order_acquire)) { }
    if (claims_ready_locked()) {
        bool changed = false;
        NkMemstickClaimsResult result = nk_memstick_claims_rename_path(&s_claims, from, to, &changed);
        if (result != NK_MEMSTICK_CLAIMS_OK) claims_note_result(result, 0);
        if (changed) claims_write_locked();
    }
    atomic_flag_clear_explicit(&s_claims_lock, memory_order_release);
}

/* Forget this run's record and notes (the self-test runs several cases in one process). */
void sr_hle_test_saves_claims_reset(void) {
    while (atomic_flag_test_and_set_explicit(&s_claims_lock, memory_order_acquire)) { }
    nk_memstick_claims_free(&s_claims);
    free(s_claims_path);
    s_claims_path = NULL;
    s_claims_state = 0;
    s_claims_noted = 0u;
    s_claims_unwritten = false;
    atomic_flag_clear_explicit(&s_claims_lock, memory_order_release);
}
#endif /* __3DS__ */

/* sceIoOpen with PSP_O_CREAT | PSP_O_EXCL found an existing file (#1380): EEXIST
 * (0x80010011), and the file is left as it was (not truncated), measured on a PSP-3000 6.61
 * Memory Stick by PSP-KERNEL-SEM-001 io-excl-existing (2026-10-31, probe 0c3cf0da), with and
 * without PSP_O_TRUNC. PSP_O_EXCL without PSP_O_CREAT opens the existing file. */
static uint32_t io_open_exclusive_existing(const char *path) {
    if (data_io_log_on())
        nk_guest_log("sceIoOpen: %s exists; PSP_O_CREAT|PSP_O_EXCL answers EEXIST\n", path);
    return 0x80010011u;
}

/* PSP_O_TRUNC on a PSP's Memory Stick, measured on a PSP-3000 (#1892): the file is empty from
 * the open on, for sceIoGetstat, a seek to the end, a read and any other descriptor. But a write
 * past the end does not leave zeros below it: the old bytes come back. So a game that installs a
 * file in chunks can reopen it with PSP_O_TRUNC for each chunk, seek to the chunk and write it.
 * The host file is cut at open, and the descriptor keeps the bytes for such a write. */
static uint8_t *io_truncate_keeping_bytes(FILE *host, uint32_t size) {
    uint8_t *bytes = (uint8_t *)malloc(size);
    if (!bytes) return NULL;
    rewind(host);
    int failed = fread(bytes, 1, size, host) != size;
    if (!failed) {
        rewind(host);
#ifdef _WIN32
        failed = _chsize_s(_fileno(host), 0) != 0;
#else
        failed = ftruncate(fileno(host), 0) != 0;
#endif
    }
    if (failed) {
        free(bytes);
        return NULL;
    }
    rewind(host);
    return bytes;
}

/* Before a write at f->off: the bytes PSP_O_TRUNC kept that a gap below it brings back. */
int io_restore_truncated_gap(Fd *f) {
    uint32_t end = 0;
    if (!sr_stream_size_u32(f->host, &end)) return 0;
    const uint32_t stop = f->off < f->truncated_size ? f->off : f->truncated_size;
    if (end >= stop) return 1;
    if (io_host_seek(f->host, end) != 0) return 0;
    clearerr(f->host);
    const uint32_t restored = (uint32_t)fwrite(f->truncated_bytes + end, 1, stop - end, f->host);
    /* The gap itself can have made partial host progress before the guest payload. */
    f->size = end + restored;
    if (restored != stop - end) {
        clearerr(f->host);
        return 0;
    }
    return 1;
}

/* Host-serve a guest file from the extracted-XB data root (SR_DATAROOT).
 *
 * This is the long-term groundwork for the text-loader (.to) fix and any other
 * game file whose bytes live inside an XB archive that the recomp's VFS/HLE
 * never reads off the disc. The normal sceIoOpen path handles files present in
 * the extracted tree
 * we open the host file here and return a real fd that is indistinguishable
 * from one h_IoOpen produced (same s_fds slot, same read/seek/close semantics),
 * so the downstream sceIoRead/sceIoSeek/sceIoClose thunks just work.
 *
 * Path normalization strips a device prefix (disc0:) and any leading
 * PSP_GAME/USRDIR or USRDIR segment, because the extracted cache keys are
 * relative (e.g. "data/menu/text/commonttext_acce.to") while the guest may pass
 * a full "disc0:/PSP_GAME/USRDIR/..." path. Returns the fd (>=1) on success or
 * -1 if the path is not in the extracted set (caller should fall through to the
 * real opener). The returned entry is owned by the immutable cache. */
/* sceIoOpen with PSP_O_CREAT and without write access on the Memory Stick, in a combination no
 * hardware cell measures (#2811): PSP_O_APPEND or PSP_O_TRUNC under a missing directory, or two of
 * PSP_O_APPEND, PSP_O_TRUNC and PSP_O_EXCL together. Nothing is opened, created or cut. */
static uint32_t io_open_read_only_create_boundary(const char *path) {
    static atomic_flag reported = ATOMIC_FLAG_INIT;
    if (!atomic_flag_test_and_set_explicit(&reported, memory_order_acq_rel))
        nk_guest_log(
                "SEMANTIC_BOUNDARY: IO_OPEN_READ_ONLY_CREATE: sceIoOpen(%s) with PSP_O_CREAT and "
                "without write access, in a case no PSP cell measures (PSP_O_APPEND or "
                "PSP_O_TRUNC under a missing directory, or two of PSP_O_APPEND, PSP_O_TRUNC and "
                "PSP_O_EXCL together), is not supported yet (0x80010086)\n", path);
    return 0x80010086u;
}

/* sceIoOpen with PSP_O_TRUNC on a Memory Stick file, without write access (no PSP_O_CREAT) or
 * together with PSP_O_APPEND, in a case no PSP cell measures. #1892 measured PSP_O_TRUNC with
 * write access and without PSP_O_APPEND (the kept-bytes rule in io_truncate_keeping_bytes);
 * PSP-HLE-IO-OPEN-001 measured PSP_O_RDONLY | PSP_O_TRUNC, and on ms0: PSP_O_RDWR | PSP_O_TRUNC |
 * PSP_O_APPEND, on an existing file. A plain host truncation would empty the file on disk, so
 * nothing is opened or cut. */
static uint32_t io_open_trunc_boundary(const char *path) {
    static atomic_flag reported = ATOMIC_FLAG_INIT;
    if (!atomic_flag_test_and_set_explicit(&reported, memory_order_acq_rel))
        nk_guest_log(
                "SEMANTIC_BOUNDARY: IO_OPEN_TRUNC_UNMEASURED: sceIoOpen(%s) with PSP_O_TRUNC "
                "without write access or with PSP_O_APPEND, in a case no PSP cell measures, is "
                "not supported yet (0x80010086)\n", path);
    return 0x80010086u;
}

/* Whether nothing answers to Memory Stick path `path` (hp, its joined host path), and whether the
 * directory that would hold it exists. The POSIX backend asks its contained walk, so that both
 * agree with the open about letter case. */
#ifdef SR_CD_BACKEND_POSIX_AT
static int io_memstick_path_missing(const char *path, const char *hp) {
    (void)hp;
    char rel[SR_CD_REL_MAX], spelled[SR_CD_REL_MAX];
    sr_cd_root root;
    if (ms0_posix_guest_relpath(path, rel, sizeof(rel)) != SR_CD_OK ||
        ms0_posix_root_open(&root) != SR_CD_OK) return 0;
    const sr_cd_status st = sr_cd_spell(&root, rel, spelled);
    sr_cd_root_close(&root);
    return st == SR_CD_NOT_FOUND;
}

static int io_memstick_parent_exists(const char *path, const char *hp) {
    (void)hp;
    char rel[SR_CD_REL_MAX], parent[SR_CD_REL_MAX], leaf[SR_CD_NAME_MAX];
    sr_cd_root root;
    if (ms0_posix_guest_relpath(path, rel, sizeof(rel)) != SR_CD_OK ||
        !sr_cd_rel_split(rel, parent, sizeof(parent), leaf, sizeof(leaf)) ||
        ms0_posix_root_open(&root) != SR_CD_OK) return 0;
    const int exists = !parent[0] || sr_cd_dir_is_contained(&root, parent) == SR_CD_OK;
    sr_cd_root_close(&root);
    return exists;
}
#else
static int io_memstick_path_missing(const char *path, const char *hp) {
    (void)path;
    return nk_platform_path_missing(hp);
}

static int io_memstick_parent_exists(const char *path, const char *hp) {
    (void)path;
    char parent[1024];
    size_t len = strlen(hp);
    if (len >= sizeof(parent)) return 0;
    memcpy(parent, hp, len + 1u);
    char *cut = NULL;
    for (char *p = parent; *p; p++)
        if (*p == '/' || *p == '\\') cut = p;
    if (!cut || cut == parent) return 0;
    *cut = '\0';
    return nk_platform_dir_exists(parent);
}
#endif

#ifdef SR_HLE_THREAD_SELFTEST
/* Test-only seam: runs once between sceIoOpen's failed first try on a Memory Stick file and what
 * it does next, so a test can change the file there as another program would. */
static void (*s_test_open_miss_hook)(void);
void sr_hle_test_set_open_miss_hook(void (*hook)(void)) { s_test_open_miss_hook = hook; }
static void io_open_missed(void) {
    void (*hook)(void) = s_test_open_miss_hook;
    s_test_open_miss_hook = NULL;
    if (hook) hook();
}
#else
static void io_open_missed(void) {}
#endif

static uint32_t h_io_open_path_stock(const char *path, uint32_t flags, int forced_slot) {
    /* PSP flags: WRONLY=2, RDWR=3, APPEND=0x100, CREAT=0x200, TRUNC=0x400. */
    if (!path) return 0x80010016u;
    if (data_io_log_on())
        nk_guest_log("HLE_IoOpen: opening '%s' flags=0x%x\n", path, flags);
    if (!io_path_device_known(path)) {
        nk_guest_log("sceIoOpen: no such device: %s\n", path);
        return HLE_KERNEL_ERROR_NO_SUCH_DEVICE;
    }
    IoRawDevicePath raw_device = io_raw_device_path(path);
    if (raw_device != IO_RAW_DEVICE_NONE && flags != 0x00000001u &&
        flags != 0x000f0001u)
        return hle_io_raw_device_boundary(IO_RAW_BOUNDARY_OPEN_FLAGS, "sceIoOpen",
                                          path, UINT32_MAX);
    if (io_path_equals_ci(path, "disc0:") && flags == 0x00000001u)
        return 0x80010016u;
    int slot = forced_slot;
    if (slot < 0) slot = hle_fd_allocate();
    if (slot < 3 || slot >= (int)(sizeof(s_fds) / sizeof(s_fds[0]))) slot = -1;
    if (slot < 0) return SCE_ERROR_KERNEL_TOO_MANY_OPEN_FILES;  /* too many open files */
    memset(&s_fds[slot], 0, sizeof(s_fds[slot]));
    s_fds[slot].kind = raw_device != IO_RAW_DEVICE_NONE ?
                       FD_KIND_RAW_DEVICE : FD_KIND_FILE;
    if (strlen(path) < sizeof(s_fds[slot].guest_path))
        memcpy(s_fds[slot].guest_path, path, strlen(path) + 1u);
    s_closed_res[slot] = 0;
    s_closed_async_state[slot] = IO_ASYNC_IDLE;

    if (raw_device != IO_RAW_DEVICE_NONE) {
        /* The UMD block device sizes itself from the open disc image; with no image its data
         * operations stay at the raw-device boundary. */
        if (raw_device != IO_RAW_DEVICE_MSSTOR0P1) {
            uint32_t sectors = 0;
            s_fds[slot].raw_umd = 1;
            s_fds[slot].on_umd = 1;
            if (iso_sector_count(&sectors) == 0) s_fds[slot].size = sectors;
        }
        s_fds[slot].used = 1;
        return (uint32_t)slot;
    }

    /* flash0: is the read-only font device. It is decided before the disc, memory-stick and
     * data-root paths, which never see it. A refused open leaves the slot unused. */
    if (sr_flash0_font_is_device_path(path)) {
        Flash0Sources sources;
        FILE *font = NULL;
        uint32_t font_size = 0;
        flash0_font_sources(&sources);
        uint32_t font_rc = sr_flash0_font_open(path, flags, &sources, &font, &font_size);
        if (font_rc != 0u) {
            memset(&s_fds[slot], 0, sizeof(s_fds[slot]));
            return font_rc;
        }
        s_fds[slot].used = 1; s_fds[slot].host = font; s_fds[slot].lba = 0;
        s_fds[slot].size = font_size; s_fds[slot].off = 0;
        s_fds[slot].writable = 0; s_fds[slot].flash0 = 1;
        return (uint32_t)slot;
    }

    int writing = (flags & 0x0002) != 0;        /* WRONLY or RDWR */
    int creating = (flags & 0x0200) != 0;
    int exclusive = creating && (flags & 0x0800) != 0;  /* CREAT | EXCL */
    /* Memory Stick opens (ms0: or fatms0:) a PSP answers without opening, creating or cutting
     * anything, for these exact flags:
     *  - PSP_O_RDONLY | PSP_O_CREAT with PSP_O_APPEND or PSP_O_TRUNC, on an existing or a missing
     *    file, PSP_O_RDONLY | PSP_O_TRUNC on an existing file, and on ms0: PSP_O_RDWR |
     *    PSP_O_TRUNC | PSP_O_APPEND on an existing file: 0x80010016;
     *  - PSP_O_RDONLY | PSP_O_CREAT | PSP_O_EXCL: 0x80010011 on an existing file, 0x80010016 on a
     *    missing name in an existing directory, 0x80010002 under a missing directory.
     * Measured by PSP-HLE-IO-SEEK-002 and PSP-HLE-IO-OPEN-001. PSP_O_RDONLY | PSP_O_CREAT alone
     * opens an existing file read-only and answers 0x80010016 for a missing one (both devices).
     * Every other read-only create stops at the named boundary. */
    const int memstick_device = sr_ms0_device_path(path);
    const int read_only_create = creating && !writing && memstick_device;
    enum { ANSWER_NONE, ANSWER_REFUSE, ANSWER_EXCLUSIVE } answer = ANSWER_NONE;
    if (memstick_device) {
        if (flags == 0x0301u || flags == 0x0601u || flags == 0x0401u ||
            (flags == 0x0503u && sr_vfs_strnicmp(path, "ms0:", 4u) == 0))
            answer = ANSWER_REFUSE;
        else if (flags == 0x0a01u)
            answer = ANSWER_EXCLUSIVE;
    }
    if (answer != ANSWER_NONE) {
        /* Open read-only to inspect existence; no create, append or truncate reaches the host. */
        flags = 0x0001u;
        writing = creating = exclusive = 0;
    } else if (read_only_create) {
        if (flags & 0x0D00u) return io_open_read_only_create_boundary(path);
        creating = exclusive = 0;
    }
#ifndef _WIN32
    sr_cd_status open_status = SR_CD_NOT_FOUND;
#endif
    uint32_t lba, size;
    /* The ISO lookup answers only names on a disc device (disc0:, umd0:, umd1:, umd:) or on
     * none, so an ms0: or fatms0: name is never a disc file. A Memory Stick open never consults
     * the disc either: the answers above come from the Memory Stick file alone, and a plain read
     * never gets a same-named disc file in place of the Memory Stick file, or of the not-found
     * answer for a missing one. */
    /* Only the Memory Stick reaches a host file. PSP_O_TRUNC that would cut an existing file
     * outside the measured kept-bytes rule stops before any host open. */
    if (memstick_device && (flags & 0x0400u) && !exclusive &&
        (!writing || (flags & 0x0100u)))
        return io_open_trunc_boundary(path);
    /* PSP_O_TRUNC on a file that is still open is refused, and the file keeps its bytes. Measured on a
     * PSP-3000 with PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC beside a read-only descriptor
     * (PSP-IO-ORDER-001 trunc-beside-read, #6499) and a read/write one (PSP-HLE-IO-TRUNC-001
     * two-fd-view). Other flags of the second open and fatms0: are inferred. Beside a descriptor that
     * only writes or is being closed, which no cell measures, the open still cuts the file. */
    if (memstick_device && (flags & 0x0400u) && !exclusive && io_memstick_file_is_open(path, 1)) {
        nk_guest_log("sceIoOpen: %s is still open; PSP_O_TRUNC answers 0x8001000d, the file keeps its bytes\n", path);
        return 0x8001000du;
    }
    int in_iso = !memstick_device && iso_lookup(path, &lba, &size) == 0;

    if (writing || creating || !in_iso) {
        /* Host-backed file (writable storage). Without CREAT the file must already exist,
         * and TRUNC or APPEND change it; with CREAT | EXCL only a new file opens (#1380). */
        char *hp = host_path_alloc(path);
        const wchar_t *mode;
        /* A written file is cut below, once its bytes are kept (io_truncate_keeping_bytes). */
        const int truncate_keeping = (flags & 0x0400) && writing && !exclusive &&
                                     !(flags & 0x0100);
        if ((flags & 0x0400) && !truncate_keeping) mode = L"w+b";  /* TRUNC */
        else if (flags & 0x0100) mode = L"a+b";       /* APPEND */
        else if (writing || creating) mode = L"r+b"; /* update; CREAT falls back to create below */
        else mode = L"rb";                           /* read-only host file (e.g. a prior save) */
        Ms0OpenExistence existence = exclusive ? MS0_OPEN_NEW :
                                     creating ? MS0_OPEN_BY_MODE : MS0_OPEN_EXISTING;
        int exclusive_found = 0;
        /* A create that makes a new Memory Stick file goes into the saves claims record once
         * the open succeeds; opening a file that exists adds nothing, but claims_active then
         * writes a record that could not be written before. */
        const int claims_on = memstick_device && (writing || creating) && hp && claims_active();
        const int claims_new_file = claims_on && creating && io_memstick_path_missing(path, hp);
#ifdef _WIN32
        FILE *fp = hp ? ms0_fopen_existence_utf8(hp, mode, existence) : NULL;
        if (!fp) io_open_missed();
        if (!fp && creating && !exclusive && hp) {
            /* Only a missing file is made. The first try also fails on a file another program
             * holds, which must keep its bytes (#5629); it may be free again now. */
            fp = ms0_fopen_existence_utf8(hp, L"w+b", MS0_OPEN_NEW);
            if (!fp) fp = ms0_fopen_existence_utf8(hp, mode, existence);
        }
        if (!fp && exclusive && hp) {
            FILE *existing = ms0_fopen_utf8(hp, L"rb");
            exclusive_found = existing != NULL;
            if (existing) fclose(existing);
        }
        if (!fp && !writing && !creating && !read_only_create && answer == ANSWER_NONE && hp &&
            ms0_try_legacy_flat_import(path, hp))
            fp = ms0_fopen_existence_utf8(hp, mode, existence);
#else
        FILE *fp = sr_ms0_classify(path, NULL) == SR_MS0_OWNED ?
                   ms0_fopen_guest_utf8(path, mode, existence, &open_status) : NULL;
        if (!fp) io_open_missed();
        if (!fp && creating && !exclusive && open_status == SR_CD_NOT_FOUND &&
            sr_ms0_classify(path, NULL) == SR_MS0_OWNED) {
            /* As above: a file another program made since then keeps its bytes. */
            fp = ms0_fopen_guest_utf8(path, L"w+b", MS0_OPEN_NEW, &open_status);
            if (!fp && open_status == SR_CD_ALREADY_EXISTS)
                fp = ms0_fopen_guest_utf8(path, mode, existence, &open_status);
        }
        exclusive_found = !fp && exclusive && open_status == SR_CD_ALREADY_EXISTS;
#ifndef SR_CD_BACKEND_3DS
        if (!fp && !writing && !creating && !read_only_create && answer == ANSWER_NONE &&
            open_status == SR_CD_NOT_FOUND && hp && ms0_try_legacy_flat_import(path, hp))
            fp = ms0_fopen_guest_utf8(path, mode, existence, &open_status);
#endif
#endif
        if (answer != ANSWER_NONE) {
            const int found = fp != NULL;
            if (fp) fclose(fp);
#ifdef _WIN32
            const int missing = !found && hp && nk_platform_path_missing(hp);
#else
            const int missing = !found && hp && open_status == SR_CD_NOT_FOUND;
#endif
            const int parent_exists = missing && io_memstick_parent_exists(path, hp);
            free(hp);
            memset(&s_fds[slot], 0, sizeof(s_fds[slot]));
            if (answer == ANSWER_EXCLUSIVE) {
                if (found) return io_open_exclusive_existing(path);
                if (missing) return parent_exists ? 0x80010016u : 0x80010002u;
                return io_open_read_only_create_boundary(path);
            }
            if (found || (read_only_create && parent_exists)) return 0x80010016u;
            return read_only_create ? io_open_read_only_create_boundary(path)
                                    : io_open_trunc_boundary(path);
        }
        free(hp);
        if (exclusive_found) return io_open_exclusive_existing(path);
        if (!fp && writing && memstick_device && io_memstick_open_denied(path, 1))
            return 0x8001000du;
        /* For ordinary writable files, count accepted bytes at fwrite. Keep
         * append and read-only streams on their existing policy. */
        const int write_counted = fp && (writing || creating) && !(flags & 0x0100u);
        if (write_counted && setvbuf(fp, NULL, _IONBF, 0u) != 0) {
            nk_guest_log("sceIoOpen: cannot configure counted host writes: %s\n", path);
            fclose(fp);
            return 0x80010005u;
        }
        if (!fp) {
#ifndef _WIN32
            if (sr_ms0_classify(path, NULL) == SR_MS0_OWNED &&
                open_status != SR_CD_NOT_FOUND) {
                /* A DOS device component is a not-found open here, not a path refusal:
                 * 0x80010002 is what Windows sceIoOpen returns for the same name (the
                 * join refuses it and the open falls through to not-found). Remove, mkdir,
                 * rename, rmdir and chmod return 0x80010016 for it on both hosts. Every
                 * other refusal keeps its code. */
                if (open_status == SR_CD_INVALID_PATH && sr_cd_ms0_guest_has_dos_device(path))
                    return 0x80010002u;
                nk_guest_log("sceIoOpen: contained Memory Stick path refused (%s): %s\n",
                        path, sr_cd_status_name(open_status));
                return ms0_posix_psp_error(open_status);
            }
#endif
            if (read_only_create) return 0x80010016u;   /* missing: EINVAL, nothing made */
            if (!writing && !creating && s_data_archive_mode &&
                data_archive_guest_path_allowed(path)) {
                int wanted_variant = -2;
                char *key = data_normalize_guest_key(path, &wanted_variant);
                if (key) {
                    FILE *loose = NULL;
                    uint32_t loose_size = 0;
                    int loose_result = data_loose_file_open(key, &loose, &loose_size);
                    if (loose_result < 0) {
                        nk_guest_log("host_data: loose override is unsafe for %s\n", path);
                        free(key);
                        return 0x80010005;
                    }
                    if (loose_result > 0 && loose) {
                        s_fds[slot].used = 1; s_fds[slot].host = loose; s_fds[slot].lba = 0;
                        s_fds[slot].size = loose_size; s_fds[slot].off = 0;
                        s_fds[slot].writable = writing || creating;
                        s_fds[slot].on_umd = 1;
                        if (data_io_log_on()) nk_guest_log("Open(%s) -> loose archive override size=%u\n",
                                                        path, (unsigned)loose_size);
                        free(key);
                        return (uint32_t)slot;
                    }
                    free(key);
                }
            }
            /* Try the extracted-XB data-root cache (game asks for "data/menu/text/<X>.to"
             * but those files only exist on the ISO inside XB archives; dev workflow
             * extracts them under SR_DATAROOT/<sub>/<arc>.xb.d/<relpath>). */
            const SrAssetIndexEntry *entry = !writing && !creating ? host_data_lookup(path) : NULL;
            if (entry) {
                FILE *dfp = NULL;
                uint32_t actual_size = 0;
                int refused = 0;
                if (data_indexed_file_open(entry, &dfp, &actual_size, &refused)) {
                    if (data_io_log_on()) nk_guest_log("Open(%s) -> data-root %s size=%u\n",
                                                    path, entry->host, (unsigned)actual_size);
                    s_fds[slot].used = 1; s_fds[slot].host = dfp; s_fds[slot].lba = 0;
                    s_fds[slot].size = actual_size;
                    s_fds[slot].off = 0;
                    s_fds[slot].writable = writing || creating;
                    s_fds[slot].on_umd = 1;
                    return (uint32_t)slot;
                }
                if (refused) {
                    data_indexed_refusal_log(path, refused);
                    return 0x80010005;
                }
                /* An indexed extracted asset must not silently fall through to an
                 * unrelated ISO or synthetic host path.  Enumeration was complete;
                 * an access-time open failure is a hard, attributed VFS error. */
                nk_guest_log("host_data: indexed asset open failed for %s (errno=%d)\n",
                        path, errno);
                if (in_iso) goto from_iso;
                return 0x80010002;
            }
            if (!writing && !creating && s_data_archive_mode &&
                data_archive_guest_path_allowed(path)) {
                int wanted_variant = -2;
                char *key = data_normalize_guest_key(path, &wanted_variant);
                if (key) {
                    SrArchiveFile archive_file;
                    if (sr_archive_vfs_lookup(&s_archive_vfs, key, wanted_variant,
                                              &archive_file)) {
                        s_fds[slot].used = 1; s_fds[slot].host = NULL; s_fds[slot].lba = 0;
                        s_fds[slot].size = (uint32_t)archive_file.size; s_fds[slot].off = 0;
                        s_fds[slot].archive_vfs = &s_archive_vfs;
                        s_fds[slot].archive_mount = archive_file.mount_index;
                        s_fds[slot].archive_entry = archive_file.entry_index;
                        s_fds[slot].on_umd = 1;
                        if (data_io_log_on()) nk_guest_log("Open(%s) -> XB member size=%u\n",
                                                        path, (unsigned)archive_file.size);
                        free(key);
                        return (uint32_t)slot;
                    }
                    free(key);
                }
            }
            if (in_iso) goto from_iso;
            nk_guest_log("sceIoOpen: not found: %s\n", path);
            return 0x80010002;
        }
        /* Count an append's progress at fwrite, before a later flush can hide
         * an accepted prefix. Ordinary files keep their existing stream policy. */
        if ((writing || creating) && (flags & 0x0100u) &&
            setvbuf(fp, NULL, _IONBF, 0u) != 0) {
            nk_guest_log("sceIoOpen: cannot configure counted append: %s\n", path);
            fclose(fp);
            return 0x80010005u;
        }
        uint32_t host_size = 0;
        if (!sr_stream_size_u32(fp, &host_size)) {
            fclose(fp);
            nk_guest_log("sceIoOpen: host file size is unavailable or exceeds guest limit: %s\n",
                    path);
            return 0x80010005;
        }
        uint8_t *truncated_bytes = NULL;
        const uint32_t truncated_size = host_size;
        if (truncate_keeping && host_size) {
            truncated_bytes = io_truncate_keeping_bytes(fp, host_size);
            if (!truncated_bytes) {
                fclose(fp);
                nk_guest_log("sceIoOpen: PSP_O_TRUNC failed on the host file: %s\n", path);
                return 0x80010005;
            }
            host_size = 0;
        }
        s_fds[slot].used = 1; s_fds[slot].host = fp; s_fds[slot].lba = 0;
        s_fds[slot].write_counted = write_counted;
        s_fds[slot].size = host_size; s_fds[slot].off = 0;
        s_fds[slot].writable = writing || creating;
        s_fds[slot].write_only = (flags & 0x0003u) == 0x0002u;
        s_fds[slot].append = (writing || creating) && (flags & 0x0100u) != 0u;
        /* The position after the open is the end of the file (PSP-3000, PSP-IO-ORDER-001, #6407). */
        if (s_fds[slot].append) s_fds[slot].off = host_size;
        s_fds[slot].truncated_bytes = truncated_bytes;
        s_fds[slot].truncated_size = truncated_bytes ? truncated_size : 0u;
        if (claims_new_file) claims_created_file(path);
        return (uint32_t)slot;
    }
from_iso:
    s_fds[slot].used = 1; s_fds[slot].host = NULL;
    s_fds[slot].lba = lba; s_fds[slot].size = size; s_fds[slot].off = 0;
    s_fds[slot].on_umd = 1;
    return (uint32_t)slot;
}

/* Enhancement data files (docs/ENHANCEMENT_CONTRACT.md section 9.6). An enhancement build
 * registers, only while SR_EXPERIMENTAL_60HZ=1, the rewritten bytes of disc files with the
 * SHA-256 of the stock file each replaces. Opening a registered path reads the stock bytes
 * first; matching bytes are then served rewritten, and any other bytes stop the run. Without
 * a registration nothing here runs. */
typedef struct {
    char key[256];               /* disc path, lower case, as data_normalize_guest_key folds it */
    uint8_t stock_sha256[32];
    const uint8_t *data;
    uint32_t size;
    int served;                  /* opened by path and served rewritten at least once */
} HleEnhancementFile;

static HleEnhancementFile s_enhancement_files[128];
static size_t s_enhancement_file_count;
/* Set the first time a file registers: the report is added to the end-of-process list once per
 * process, so a test reset of the file list never adds it a second time. */
static int s_enhancement_report_registered;

/* End of run: a title that reads its data through raw UMD sectors or its own archive reader
 * never opens these paths, so their rewrites never apply. Each such file is named. */
static void hle_enhancement_report(void) {
    unsigned served = 0;
    for (size_t i = 0; i < s_enhancement_file_count; i++) {
        if (s_enhancement_files[i].served)
            served++;
        else
            fprintf(stderr, "ENHANCEMENT_DATA_NOT_SERVED: %s was never opened by path, so the title "
                            "read none of its rewritten bytes\n", s_enhancement_files[i].key);
    }
    fprintf(stderr, "ENHANCEMENT_DATA_REPORT: served=%u/%u\n", served, (unsigned)s_enhancement_file_count);
}

int sr_enhancement_file_register(const char *disc_path, const uint8_t stock_sha256[32],
                                 const uint8_t *data, uint32_t size) {
    if (!disc_path || !stock_sha256 || !data) return 0;
    size_t length = strlen(disc_path);
    size_t capacity = sizeof(s_enhancement_files) / sizeof(s_enhancement_files[0]);
    if (length == 0u || length >= sizeof(s_enhancement_files[0].key) ||
        s_enhancement_file_count >= capacity)
        return 0;
    HleEnhancementFile *entry = &s_enhancement_files[s_enhancement_file_count++];
    memcpy(entry->key, disc_path, length + 1u);
    sr_vfs_fold_guest_key(entry->key);
    memcpy(entry->stock_sha256, stock_sha256, 32u);
    entry->data = data;
    entry->size = size;
    entry->served = 0;
    if (!iso_mods_keep_disc_file(entry->key)) {   /* its stock bytes are the disc's */
        s_enhancement_file_count--;
        return 0;
    }
    if (!s_enhancement_report_registered) {
        s_enhancement_report_registered = 1;
        sr_at_process_end(hle_enhancement_report);
    }
    return 1;
}

/* The whole stock content behind a freshly opened read descriptor. */
static int hle_enhancement_read_stock(Fd *f, uint8_t *buf, uint32_t size) {
    if (f->pgd) return 0;
    if (f->archive_vfs) {
        SrArchiveFile archive_file = {f->archive_mount, f->archive_entry, f->size, -1};
        uint32_t done = 0;
        while (done < size) {
            size_t got = 0;
            if (sr_archive_vfs_read(f->archive_vfs, &archive_file, done, buf + done,
                                    size - done, &got) != NK_OK || got == 0u ||
                got > size - done)
                return 0;
            done += (uint32_t)got;
        }
        return 1;
    }
    if (f->host) {
        if (fseek(f->host, 0, SEEK_SET) != 0) return 0;
        return fread(buf, 1, size, f->host) == size;
    }
    uint32_t done = 0;
    while (done < size) {
        int got = iso_read(f->lba, done, buf + done, size - done);
        if (got <= 0) return 0;
        done += (uint32_t)got;
    }
    return 1;
}

/* Serve a registered data file rewritten, after checking the stock bytes it replaces.
 * Returns 1 when the descriptor now serves rewritten bytes, 0 when the path is not
 * registered, and -1 when a registered path does not hold the stock bytes. */
static int hle_enhancement_attach(int slot, const char *path, uint32_t flags) {
    if (s_enhancement_file_count == 0u || (flags & 0x3u) != 0x1u) return 0;
    Fd *f = &s_fds[slot];
    if (f->kind != FD_KIND_FILE || f->raw_umd || f->flash0) return 0;
    int variant = -2;
    char *key = data_normalize_guest_key(path, &variant);
    if (!key) return 0;
    int registered = 0;
    for (size_t i = 0; i < s_enhancement_file_count; i++)
        registered |= strcmp(s_enhancement_files[i].key, key) == 0;
    if (!registered) { free(key); return 0; }
    uint8_t digest[32];
    uint8_t *stock = (uint8_t *)malloc(f->size ? f->size : 1u);
    int read_ok = stock && hle_enhancement_read_stock(f, stock, f->size);
    if (read_ok) sr_vfpu_sha256(stock, f->size, digest);
    free(stock);
    for (size_t i = 0; read_ok && i < s_enhancement_file_count; i++) {
        HleEnhancementFile *entry = &s_enhancement_files[i];
        if (strcmp(entry->key, key) != 0 || memcmp(entry->stock_sha256, digest, 32u) != 0)
            continue;
        f->enhancement_data = entry->data;
        f->size = entry->size;
        f->off = 0;
        entry->served = 1;
        if (data_io_log_on())
            nk_guest_log("Open(%s) -> enhancement data file size=%u\n", path, entry->size);
        free(key);
        return 1;
    }
    nk_guest_log("ENHANCEMENT_DATA_MISMATCH: %s (%s) does not hold the stock bytes the "
                    "enhancement package rewrites\n",
            path, read_ok ? "digest differs" : "read failed");
    free(key);
    return -1;
}

/* sceIoOpen of a folder of the disc for reading gives a descriptor, and sceIoClose of it 0; the
 * disc's root gives 0x80010002 (PSP-UMDIO-001, io-open for disc0:/PSP_GAME, its SYSDIR and
 * disc0:/). A folder that only the unpacked files or the archives have stands for one of the disc.
 * Nothing else was measured on such a descriptor, so every other call stops at a named boundary
 * (hle_io_raw_fd_boundary). 1 with the call's result in *rc, 0 when `path` is no such folder. */
static int io_open_disc_folder(const char *path, uint32_t flags, int forced_slot, uint32_t *rc) {
    if (flags != 0x00000001u || !io_path_is_disc_device(path) ||
        io_raw_device_path(path) != IO_RAW_DEVICE_NONE) return 0;
    const char *name = strchr(path, ':') + 1;
    if (!name[strspn(name, "/\\")]) return 0;
    uint32_t lba, size;
    IsoDirEntry first;
    if (iso_lookup(path, &lba, &size) == 0 ||
        (iso_list(path, 0u, &first) < 0 && data_guest_folder(path) <= 0)) return 0;
    const int slot = forced_slot >= 0 ? forced_slot : hle_fd_allocate();
    if (slot < 3 || slot >= (int)(sizeof(s_fds) / sizeof(s_fds[0]))) {
        *rc = SCE_ERROR_KERNEL_TOO_MANY_OPEN_FILES;
        return 1;
    }
    Fd *f = &s_fds[slot];
    memset(f, 0, sizeof(*f));
    f->used = 1;
    f->kind = FD_KIND_RAW_DEVICE;
    if (strlen(path) < sizeof(f->guest_path)) memcpy(f->guest_path, path, strlen(path) + 1u);
    s_closed_res[slot] = 0;
    s_closed_async_state[slot] = IO_ASYNC_IDLE;
    *rc = (uint32_t)slot;
    return 1;
}

/* Sparse file patches (docs/ENHANCEMENT_CONTRACT.md section 9.6.1, recomp.h sr_file_patch_register).
 * The bytes are laid over the disc image's reads (iso.h iso_set_overlay), so every route to the
 * file sees them: descriptors, bytes fetched ahead, raw sectors, named extents, fonts and movies. */
enum { FILE_PATCHES_MAX = 128, FILE_PATCH_RANGES_MAX = 4096 };
#define FILE_PATCH_ROOT "PSP_GAME/USRDIR/"
typedef struct {
    uint64_t at;                 /* position in the disc image */
    uint32_t size;
    const uint8_t *bytes;
    unsigned file;
} FilePatchSpan;
static const SrFilePatch *s_file_patches[FILE_PATCHES_MAX];
static uint32_t s_file_patch_lba[FILE_PATCHES_MAX];
static atomic_int s_file_patch_served[FILE_PATCHES_MAX];   /* a patched byte reached a read */
static unsigned s_file_patch_count, s_file_patch_ranges;
static FilePatchSpan *s_file_patch_spans;                  /* sorted; NULL while nothing is active */
static size_t s_file_patch_span_count;

static int file_patch_refuse(const SrFilePatch *p, const char *reason) {
    fprintf(stderr, "ENHANCEMENT_DATA_MISMATCH: package=%s file=%s reason=%s\n",
            p && p->package_id ? p->package_id : "?", p && p->file_id ? p->file_id : "?", reason);
    return 0;
}

int sr_file_patch_register(const SrFilePatch *p) {
    static const char root[] = FILE_PATCH_ROOT;
    if (!p || !p->package_id || !p->file_id || !p->disc_path || !p->ranges || p->range_count == 0u)
        return file_patch_refuse(p, "incomplete");
    const size_t length = strlen(p->disc_path);
    size_t same = 0;
    while (same < sizeof(root) - 1u && nk_ascii_lower((unsigned char)p->disc_path[same]) ==
                                           nk_ascii_lower((unsigned char)root[same]))
        same++;
    if (same != sizeof(root) - 1u || length == same || length > 255u || strchr(p->disc_path, ':') ||
        strchr(p->disc_path, '\\') || strstr(p->disc_path, ".."))
        return file_patch_refuse(p, "path_not_game_data");
    if (s_file_patch_count >= FILE_PATCHES_MAX) return file_patch_refuse(p, "too_many_files");
    if (p->range_count > FILE_PATCH_RANGES_MAX - s_file_patch_ranges)
        return file_patch_refuse(p, "too_many_ranges");
    for (unsigned i = 0; i < s_file_patch_count; i++)
        if (nk_ascii_casecmp(s_file_patches[i]->disc_path, p->disc_path) == 0)
            return file_patch_refuse(p, "file_patched_twice");
    uint32_t end = 0u;
    for (uint32_t i = 0; i < p->range_count; i++) {
        const SrFilePatchRange *r = &p->ranges[i];
        if (!r->bytes || r->size == 0u) return file_patch_refuse(p, "range_empty");
        if (r->offset >= p->stock_size || r->size > p->stock_size - r->offset)
            return file_patch_refuse(p, "range_past_end");
        if (r->offset < end) return file_patch_refuse(p, "range_overlaps");
        end = r->offset + r->size;
    }
    s_file_patch_ranges += p->range_count;
    s_file_patches[s_file_patch_count++] = p;
    return 1;
}

/* IsoOverlay: the patched bytes that fall in [at, at + bytes). The spans do not overlap. */
static void file_patch_overlay(uint64_t at, uint8_t *dst, uint32_t bytes) {
    const uint64_t end = at + bytes;
    size_t lo = 0, hi = s_file_patch_span_count;
    while (lo < hi) {                                  /* the first span that ends past `at` */
        const size_t mid = lo + (hi - lo) / 2u;
        if (s_file_patch_spans[mid].at + s_file_patch_spans[mid].size > at) hi = mid;
        else lo = mid + 1u;
    }
    for (; lo < s_file_patch_span_count && s_file_patch_spans[lo].at < end; lo++) {
        const FilePatchSpan *span = &s_file_patch_spans[lo];
        const uint64_t from = span->at > at ? span->at : at;
        const uint64_t to = span->at + span->size < end ? span->at + span->size : end;
        memcpy(dst + (from - at), span->bytes + (from - span->at), (size_t)(to - from));
        atomic_store_explicit(&s_file_patch_served[span->file], 1, memory_order_relaxed);
    }
}

static int file_patch_span_order(const void *a, const void *b) {
    const uint64_t x = ((const FilePatchSpan *)a)->at, y = ((const FilePatchSpan *)b)->at;
    return x < y ? -1 : x > y;
}

/* Finds one file on the disc image and streams it once: the bytes as they are against
 * stock_sha256, and with the ranges laid over them against patched_sha256. */
static int file_patch_verify(const SrFilePatch *p, uint32_t *lba) {
    char path[300];
    uint32_t size = 0u;
    int variant = -2;
    snprintf(path, sizeof(path), "disc0:/%s", p->disc_path);
    char *key = data_normalize_guest_key(path, &variant);
    for (size_t i = 0; key && i < s_enhancement_file_count; i++)
        if (strcmp(s_enhancement_files[i].key, key) == 0) {
            free(key);
            return file_patch_refuse(p, "file_also_replaced_whole");
        }
    free(key);
    if (iso_lookup(path, lba, &size) != 0) return file_patch_refuse(p, "file_not_on_disc");
    if (iso_physical_lba(*lba) != *lba) return file_patch_refuse(p, "file_in_several_extents");
    if (size != p->stock_size) return file_patch_refuse(p, "stock_size_mismatch");
    enum { CHUNK = 65536 };
    uint8_t *buf = (uint8_t *)malloc(CHUNK);
    if (!buf) return file_patch_refuse(p, "out_of_memory");
    NkSha256 stock, patched;
    uint8_t digest[32];
    const char *reason = NULL;
    uint32_t next = 0u;
    nk_sha256_init(&stock);
    nk_sha256_init(&patched);
    for (uint32_t done = 0u; done < size && !reason;) {
        const uint32_t n = size - done < CHUNK ? size - done : CHUNK;
        if (iso_read(*lba, done, buf, n) != (int)n) { reason = "read_failed"; break; }
        /* Code is translated ahead of time and a PGD member carries its own MAC: patching
         * either could only fail later. */
        if (done == 0u && n >= 4u &&
            (memcmp(buf, "\x7f" "ELF", 4) == 0 || memcmp(buf, "~PSP", 4) == 0 ||
             memcmp(buf, "~SCE", 4) == 0))
            reason = "file_is_a_program";
        else if (done == 0u && n >= 4u && memcmp(buf, "\0PGD", 4) == 0)
            reason = "file_is_encrypted";
        nk_sha256_update(&stock, buf, n);
        while (next < p->range_count && p->ranges[next].offset + p->ranges[next].size <= done) next++;
        for (uint32_t i = next; i < p->range_count && p->ranges[i].offset < done + n; i++) {
            const SrFilePatchRange *r = &p->ranges[i];
            const uint32_t from = r->offset > done ? r->offset : done;
            const uint32_t to = r->offset + r->size < done + n ? r->offset + r->size : done + n;
            memcpy(buf + (from - done), r->bytes + (from - r->offset), to - from);
        }
        nk_sha256_update(&patched, buf, n);
        done += n;
    }
    free(buf);
    if (reason) return file_patch_refuse(p, reason);
    nk_sha256_finish(&stock, digest);
    if (memcmp(digest, p->stock_sha256, sizeof(digest)) != 0)
        return file_patch_refuse(p, "stock_sha256_mismatch");
    nk_sha256_finish(&patched, digest);
    if (memcmp(digest, p->patched_sha256, sizeof(digest)) != 0)
        return file_patch_refuse(p, "patched_sha256_mismatch");
    return 1;
}

static void file_patch_report(void) {
    unsigned served = 0;
    for (unsigned i = 0; i < s_file_patch_count; i++) {
        if (atomic_load_explicit(&s_file_patch_served[i], memory_order_relaxed)) served++;
        else
            fprintf(stderr, "FILE_PATCH_NOT_READ: package=%s file=%s: the game read none of its "
                            "patched bytes\n", s_file_patches[i]->package_id, s_file_patches[i]->file_id);
    }
    fprintf(stderr, "FILE_PATCH_REPORT: read=%u/%u\n", served, s_file_patch_count);
}

int sr_file_patches_start(int wanted) {
    if (!wanted || s_file_patch_count == 0u || s_file_patch_spans) return 0;
    /* A mod of one of these files is left out (iso_mods.c), or the check below would find the mod's
     * bytes and stop the run. Said before the first lookup, which opens the image and reads the mods. */
    for (unsigned f = 0; f < s_file_patch_count; f++)
        if (!iso_mods_keep_disc_file(s_file_patches[f]->disc_path + sizeof(FILE_PATCH_ROOT) - 1u)) {
            file_patch_refuse(s_file_patches[f], "out_of_memory");
            return -1;
        }
    FilePatchSpan *spans = (FilePatchSpan *)malloc(s_file_patch_ranges * sizeof(*spans));
    size_t count = 0;
    if (!spans) { file_patch_refuse(s_file_patches[0], "out_of_memory"); return -1; }
    for (unsigned f = 0; f < s_file_patch_count; f++) {
        const SrFilePatch *p = s_file_patches[f];
        if (!file_patch_verify(p, &s_file_patch_lba[f])) { free(spans); return -1; }
        for (uint32_t i = 0; i < p->range_count; i++)
            spans[count++] = (FilePatchSpan){(uint64_t)s_file_patch_lba[f] * 2048u + p->ranges[i].offset,
                                             p->ranges[i].size, p->ranges[i].bytes, f};
    }
    qsort(spans, count, sizeof(*spans), file_patch_span_order);
    for (size_t i = 1; i < count; i++)
        if (spans[i].at < spans[i - 1].at + spans[i - 1].size) {
            file_patch_refuse(s_file_patches[spans[i].file], "files_share_disc_sectors");
            free(spans);
            return -1;
        }
    s_file_patch_spans = spans;
    s_file_patch_span_count = count;
    iso_set_overlay(file_patch_overlay);
    sr_at_process_end(file_patch_report);
    fprintf(stderr, "FILE_PATCH: %u disc file(s) patched in %u place(s)\n", s_file_patch_count,
            (unsigned)count);
    return (int)s_file_patch_count;
}

/* Whether an open for reading found a patched disc file somewhere other than on the disc image (a
 * file of the data root or an archive member): its bytes would be the unpatched ones. */
static int file_patch_bypassed(const Fd *f, const char *path) {
    uint32_t lba = 0u, size = 0u;
    if (!s_file_patch_spans || f->kind != FD_KIND_FILE || (!f->host && !f->archive_vfs) ||
        !f->on_umd || iso_lookup(path, &lba, &size) != 0)
        return 0;
    for (unsigned i = 0; i < s_file_patch_count; i++)
        if (s_file_patch_lba[i] == lba) return 1;
    return 0;
}

uint32_t h_io_open_path(const char *path, uint32_t flags, int forced_slot) {
    uint32_t folder_rc;
    if (io_open_disc_folder(path, flags, forced_slot, &folder_rc)) return folder_rc;
    /* Write access, append, create or truncate (PSP_O_WRONLY 0x2, PSP_O_APPEND 0x100,
     * PSP_O_CREAT 0x200, PSP_O_TRUNC 0x400) can change a user file (save states, #2146). */
    if (flags & 0x0702u) sr_savestate_user_write("sceIoOpen-write");
    uint32_t rc = h_io_open_path_stock(path, flags, forced_slot);
    if (flags & 0x0400u) io_memstick_changed();   /* a cut file gives its space back */
    if (rc < (uint32_t)(sizeof(s_fds) / sizeof(s_fds[0])) && s_fds[rc].used &&
        hle_enhancement_attach((int)rc, path, flags) < 0) {
        fprintf(stderr, "ENHANCEMENT_DATA_MISMATCH: the run stops here\n");
        sr_run_end(1, "enhancement_data_mismatch", "ENHANCEMENT_DATA_MISMATCH");
    }
    if (rc < (uint32_t)(sizeof(s_fds) / sizeof(s_fds[0])) && s_fds[rc].used &&
        file_patch_bypassed(&s_fds[rc], path)) {
        fprintf(stderr, "ENHANCEMENT_DATA_MISMATCH: %s is patched, but a file outside the disc image "
                        "was opened for it; the run stops here\n", path);
        sr_run_end(1, "file_patch_bypassed", "ENHANCEMENT_DATA_MISMATCH");
    }
    return rc;
}

/* A read-only open of path that is closed again at once: 0 when the open succeeds, or the
 * error sceIoOpen returns. sceKernelLoadModule opens its file this way before it reads a
 * byte, so a path that opens nothing fails with the open's error (uofw modulemgr,
 * src/kd/modulemgr/loadModule.c, sceKernelLoadModule). */
uint32_t hle_io_probe_open(const char *path) {
    uint32_t rc = h_io_open_path_stock(path, 1u, -1);
    if (rc >= (uint32_t)(sizeof(s_fds) / sizeof(s_fds[0]))) return rc;
    if (s_fds[rc].used) hle_fd_release(&s_fds[rc], 0);
    s_closed_res[rc] = 0;
    return 0u;
}
int io_host_seek(FILE *host, uint32_t offset) {
#ifdef _WIN32
    return _fseeki64(host, (int64_t)offset, SEEK_SET);
#else
    return fseeko(host, (off_t)offset, SEEK_SET);
#endif
}
/* A host file opened through either Memory Stick name. fatms0: refuses a seek as ms0: does
 * (PSP-HLE-IO-OPEN-001 io-seek-fat-*). Measured with a slash after the colon; a path without one
 * names the same file and takes the same answer, which is inferred. */
static int io_fd_on_memory_stick(const Fd *f) {
    return f->host && sr_ms0_device_path(f->guest_path);
}
uint32_t io_seek_destination(const Fd *f, int64_t offset, uint32_t whence,
                                    const char *api, uint32_t *position, uint32_t *error_high) {
    static atomic_flag reported = ATOMIC_FLAG_INIT;
    int64_t base = whence == 1u ? (int64_t)f->off : whence == 2u ? (int64_t)f->size : 0;
    if (error_high) *error_high = 0xffffffffu;
    if (f->flash0) {
        /* A flash0: file (read-only) refuses a destination before the start or past the end with
         * 0x80010016 and keeps its position, from any whence and through sceIoLseek, sceIoLseek32
         * and both asynchronous calls. The high word of the 64-bit answer is 0 exactly when the
         * refused destination is 0x80000000 or more. Measured on ltn0.pgf (PSP-HLE-IO-SEEK-001
         * and -002, asynchronous calls PSP-HLE-IO-OPEN-001); PSP-HLE-IO-OPEN-001 measured the
         * same low words and position on ltn8.pgf, jpn0.pgf and kr0.pgf through sceIoLseek, and did
         * not record their high words. Inferred, not measured: those three fonts' high words and
         * other calls, and every other flash0: file. */
        if (offset < -base) return 0x80010016u;
        if (offset <= (int64_t)f->size - base) {
            *position = (uint32_t)(base + offset);
            return 0u;
        }
        if (error_high && offset >= (int64_t)0x80000000u - base) *error_high = 0u;
        return 0x80010016u;
    }
    if (sr_vfs_strnicmp(f->guest_path, "disc0:", 6) == 0) {
        /* A UMD file's position stays inside [0, size]: a destination before the start or past
         * the end, through sceIoLseek or sceIoLseek32 and from any whence, answers 0x80010005
         * with the position unchanged (PSP-IO-EOF-002, measured). */
        if (offset < -base || offset > (int64_t)f->size - base) return 0x80010005u;
        *position = (uint32_t)(base + offset);
        return 0u;
    }
    if (offset < -base)   /* before the start: EINVAL on the Memory Stick (measured) */
        return io_fd_on_memory_stick(f) ? 0x80010016u : 0xffffffffu;
    if (offset <= (int64_t)UINT32_MAX - base) {
        *position = (uint32_t)(base + offset);
        return 0u;
    }
    if (io_fd_on_memory_stick(f)) return 0x80010016u;   /* EINVAL */
    if (!atomic_flag_test_and_set_explicit(&reported, memory_order_acq_rel))
        fprintf(stderr,
                "SEMANTIC_BOUNDARY: IO_LSEEK_OUT_OF_RANGE: %s to a destination beyond the "
                "descriptor's 32-bit position is not supported yet (0x80010086)\n", api);
    return 0x80010086u;
}

/* The UMD file driver's sceIoIoctl commands on a regular ms0: Memory Stick file: the PSP answered
 * 0x80020325 and changed nothing for every one of these commands (PSP-HLE-IO-SEEK-001
 * io-seek-ms-ioctl-*, PSP-HLE-IO-OPEN-001 io-ioctl-ms-*). 0x01010005, 0x01020004, 0x01020007 and
 * 0x01030008 were measured in several forms, the others in one form each. Refusing every other form
 * (whence, reserved word, buffers, an unreadable pointer) is inferred, not measured. sceIoIoctlAsync
 * hands the same command to the same driver, so its completion takes the same rule, also inferred. The PGD commands (0x0410xxxx) answered the same on a file that is
 * not a PGD, opened without the protected-file flag; they keep the switch below, because no cell
 * measures them on a file opened with it. */
static int io_ms0_file_ioctl_refused(const Fd *f, uint32_t cmd) {
    if (!f || !f->host || sr_vfs_strnicmp(f->guest_path, "ms0:", 4u) != 0) return 0;
    switch (cmd) {
    case 0x01010005: case 0x01020001: case 0x01020002: case 0x01020003: case 0x01020004:
    case 0x01020006: case 0x01020007: case 0x01030008: case 0x01d20001: case 0x01f100a6:
    case 0x01f30003:
        return 1;
    default:
        return 0;
    }
}

static uint32_t io_ioctl_args_mode(uint32_t fd, uint32_t cmd, uint32_t in, uint32_t inlen,
                                   uint32_t out, uint32_t outlen, int asynchronous);

/* Every PGD setup failure, a failed MAC or a wrong key included, reaches the guest as the
 * invalid-header error, as PPSSPP's sceIoIoctl does (PPSSPP-derived, not PSP-measured). The
 * named SEMANTIC_BOUNDARY line keeps the distinct cause. */
static uint32_t pgd_setup_error(SrPgdError cause, int asynchronous) {
    static const char *const names[SR_PGD_ERROR_COUNT] = {
        "PGD_HEADER_INVALID", "PGD_MAC_MISMATCH", "PGD_KEY_WRONG", "PGD_TRUNCATED",
        "PGD_CONTEXT_REQUIRED", "PGD_SETUP_UNAVAILABLE", "PGD_DISC_REQUIRED", "PGD_KEY_INVALID",
        "EDATA_NOT_DATA", "EDATA_SOURCE_UNSUPPORTED"
    };
    static atomic_uint reported;
    const uint32_t error = 0x80510204u;
    unsigned bit = 1u << cause;
    if (!(atomic_fetch_or_explicit(&reported, bit, memory_order_relaxed) & bit))
        fprintf(stderr, "SEMANTIC_BOUNDARY: %s: %s command 0x04100001 (0x%08x)\n",
                names[cause], asynchronous ? "sceIoIoctlAsync" : "sceIoIoctl", error);
    return error;
}

/* A setup that fails on a descriptor that already has a PGD view first drops that view, as
 * PPSSPP's __IoIoctl frees the earlier one before it opens the new one (PPSSPP-derived, not
 * PSP-measured): the member then reads as its plain bytes from offset 0, and the game gets the
 * invalid-header error (SCE_ERROR_PGD_INVALID_HEADER, PPSSPP Core/HLE/ErrorCodes.h). A first
 * setup that fails changes nothing but the start the game set (0x04100002), which goes back to 0
 * as in PPSSPP. The dropped view is said once per run, by name in the log
 * and on screen (#4939). */
static uint32_t pgd_setup_failed(Fd *f, SrPgdError cause, int asynchronous) {
    const uint32_t error = pgd_setup_error(cause, asynchronous);
    f->pgd_start = 0u;
    if (!f->pgd) return error;
    f->size = sr_pgd_member_size(f->pgd);
    sr_pgd_free(f->pgd);
    f->pgd = NULL;
    f->off = 0;
    static atomic_flag dropped = ATOMIC_FLAG_INIT;
    if (!atomic_flag_test_and_set_explicit(&dropped, memory_order_relaxed)) {
        fprintf(stderr, "SEMANTIC_BOUNDARY: PGD_RESETUP_FAILED: %s command 0x04100001 failed on a "
                "file that was already open as protected; its earlier view is dropped and it "
                "reads as plain bytes from offset 0 (0x%08x)\n",
                asynchronous ? "sceIoIoctlAsync" : "sceIoIoctl", error);
        gui_toast(NK_UI_STR(RUNTIME_TOAST_DISC_READ), NK_UI_STR(RUNTIME_TOAST_DISC_OPEN_TEXT));
    }
    return error;
}

/* sceIoIoctl (NID 0x63632449): device control on an open fd. First hit live
 * 2026-07-18, right after the first real savegame started existing (boot now
 * takes the save-read path). Reference semantics: PPSSPP Core/HLE/sceIo.cpp
 * __IoIoctl (pinned sparse clone, optional local reverse-engineering notes).
 * Implements the plain-file
 * command set and PGD setup in a disc member. Unknown commands
 * print one loud line per unique cmd and return FUNCTION_NOT_SUPPORTED
 * (0x80010086) exactly like the reference fallback. */
uint32_t h_io_ioctl_args(uint32_t fd, uint32_t cmd, uint32_t in,
                                uint32_t inlen, uint32_t out, uint32_t outlen) {
    return io_ioctl_args_mode(fd, cmd, in, inlen, out, outlen, 0);
}

/* sceIoIoctlAsync's completion: sceIoIoctl's rules, with the boundary naming the async call. */
uint32_t io_ioctl_async_complete(uint32_t fd, uint32_t cmd, uint32_t in,
                                 uint32_t inlen, uint32_t out, uint32_t outlen) {
    return io_ioctl_args_mode(fd, cmd, in, inlen, out, outlen, 1);
}

/* The PPSSPP-derived sceIoIoctl seek cells, each noted once per run (Section 7). */
enum { IO_SEEK_NOTE_RECORD, IO_SEEK_NOTE_WHENCE, IO_SEEK_NOTE_COUNT };
static int s_io_seek_noted[IO_SEEK_NOTE_COUNT];
static void io_seek_derived_note(int cell, int asynchronous, const char *what) {
    if (s_io_seek_noted[cell]) return;
    s_io_seek_noted[cell] = 1;
    fprintf(stderr, "HLE: PPSSPP-derived, not PSP-measured: %s seek (0x01010005) %s\n",
            asynchronous ? "sceIoIoctlAsync" : "sceIoIoctl", what);
}
void sr_hle_test_io_seek_note_reset(void) { memset(s_io_seek_noted, 0, sizeof(s_io_seek_noted)); }

static uint32_t io_ioctl_args_mode(uint32_t fd, uint32_t cmd, uint32_t in, uint32_t inlen,
                                   uint32_t out, uint32_t outlen, int asynchronous) {
    if (fd < 3 && s_fds[fd].used && s_fds[fd].kind == FD_KIND_STD)
        return 0x80010009; /* baseline behavior preserved for standard streams */
    uint32_t raw_error = hle_io_raw_fd_boundary(fd, IO_RAW_BOUNDARY_IOCTL,
                                               "sceIoIoctl");
    if (raw_error != 0u) return raw_error;
    if (!hle_fd_is_file(fd)) return SCE_ERROR_KERNEL_BAD_FILE_DESCRIPTOR;
    Fd *f = &s_fds[fd];
    if (io_async_busy(fd)) return SCE_ERROR_KERNEL_ASYNC_BUSY;
    if (io_ms0_file_ioctl_refused(f, cmd)) return 0x80020325u;
    if (data_io_log_on())
        fprintf(stderr, "Ioctl fd=%u cmd=0x%08x in=0x%08x/%u out=0x%08x/%u\n",
                fd, cmd, in, inlen, out, outlen);
    switch (cmd) {
    case 0x01020003:  /* get sector size: ISOs always use 2048-byte sectors */
        if (!out || outlen < 4) return 0x80010016;
        MEM_W32(out, 2048u);
        return 0;
    case 0x01020004:  /* get current byte offset */
        if (!out || outlen < 4) return 0x80010016;
        MEM_W32(out, f->off);
        return 0;
    case 0x01010005: { /* seek: indata = { u64 offset; u32 unk; u32 whence } */
        /* PPSSPP-derived, not PSP-measured (hrydgard/ppsspp
         * 3bc60270eae3069f13dfbfdb7292a7e1375de6f6, Core/HLE/sceIo.cpp, __IoIoctl 0x01010005 and
         * __IoLseekDest): an inlen of 4 or more still reads the whole 16-byte record, so the
         * record must be readable guest memory (else EINVAL), a whence other than 0-2 answers
         * the I/O error, and the destination stays inside [0, size]. The two derived answers
         * are each noted once per run. */
        if (!in || inlen < 4) return 0x80010016;
        if (!sr_guest_span_readable(in, 16u)) {
            io_seek_derived_note(IO_SEEK_NOTE_RECORD, asynchronous,
                                 "answers EINVAL (0x80010016) for a 16-byte record that is not "
                                 "readable guest memory");
            return 0x80010016;
        }
        int64_t off = (int64_t)(((uint64_t)MEM_R32(in + 4) << 32) | MEM_R32(in));
        uint32_t whence = MEM_R32(in + 12);
        if (whence > 2u) {
            io_seek_derived_note(IO_SEEK_NOTE_WHENCE, asynchronous,
                                 "answers the I/O error (0x80010005) for a whence above 2");
            return 0x80010005;
        }
        int64_t base = whence == 1 ? f->off : (whence == 2 ? f->size : 0);
        /* Compare against the bounds, so base + off is never formed out of range. */
        if (off < -base || off > (int64_t)f->size - base)
            return 0x80010005;  /* can't seek past EOF here */
        f->off = (uint32_t)(base + off);
        return 0;
    }
    case 0x01020006:  /* get start sector (ISO-backed fds; host files report 0) */
        if (!out || outlen < 4) return 0x80010016;
        MEM_W32(out, f->host ? 0u : iso_physical_lba(f->lba));
        return 0;
    case 0x01020007:  /* get file size, written as 64-bit */
        if (!out || outlen < 8) return 0x80010016;
        MEM_W32(out, f->size);
        MEM_W32(out + 4, 0u);
        return 0;
    case 0x01030008: { /* read: indata = u32 byte count, destination = outdata */
        if (!in || inlen < 4) return 0x80010016;
        uint32_t count = MEM_R32(in);
        if (!out || count > outlen) return 0x80010016;
        if (f->off >= f->size) return 0u;
        if (count > f->size - f->off) count = f->size - f->off;
        /* The whole destination is checked before any byte moves, so a bad buffer is EINVAL
         * and not a partial write reported as complete. The read itself is sceIoRead's
         * (io_read_now), as in PPSSPP 3bc60270 __IoIoctl 0x01030008: a PGD descriptor is
         * decrypted through the same blocks, never served as its raw ciphertext. */
        if (!sr_guest_span_writable(out, count)) return 0x80010016u;
        CpuState read_cpu;
        memset(&read_cpu, 0, sizeof(read_cpu));
        read_cpu.r[4] = fd;
        read_cpu.r[5] = out;
        read_cpu.r[6] = count;
        return io_read_now(&read_cpu);
    }
    case 0x01d20001:  /* tell (PPSSPP writes the raw seek position here too) */
        if (!out || outlen < 4) return 0x80010016;
        MEM_W32(out, f->off);
        return 0;
    case 0x04100001: { /* PGD protected-file setup */
        if (!in || inlen != 16u || !sr_guest_span_readable(in, 16u))
            return pgd_setup_failed(f, SR_PGD_KEY_INVALID, asynchronous);
        if (!sr_pgd_keys_available())
            return pgd_setup_failed(f, SR_PGD_SETUP_UNAVAILABLE, asynchronous);
        /* on_umd includes host replacements and archives for drive timing.
         * Only an actual ISO member can supply PGD ciphertext. */
        if (!f->on_umd || f->host || f->archive_vfs || f->enhancement_data ||
            f->flash0 || f->raw_umd || f->kind != FD_KIND_FILE)
            return pgd_setup_failed(f, SR_PGD_DISC_REQUIRED, asynchronous);
        uint8_t header[0x90], vkey[16];
        uint32_t size = f->pgd ? sr_pgd_member_size(f->pgd) : f->size;
        const uint32_t start = f->pgd_start;
        if (size < sizeof(header) || start > size - (uint32_t)sizeof(header) ||
            iso_read(f->lba, start, header, sizeof(header)) != sizeof(header))
            return pgd_setup_failed(f, SR_PGD_TRUNCATED, asynchronous);
        for (uint32_t i = 0; i < sizeof(vkey); i++) vkey[i] = (uint8_t)MEM_R8(in + i);
        SrPgdError error;
        SrPgd *p = sr_pgd_open(header, vkey, start, size, &error);
        nk_secure_zero(vkey, sizeof(vkey));
        if (!p) return pgd_setup_failed(f, error, asynchronous);
        sr_pgd_free(f->pgd);
        f->pgd = p;
        f->size = sr_pgd_data_size(p);
        f->off = 0;
        static atomic_flag announced = ATOMIC_FLAG_INIT;
        if (!atomic_flag_test_and_set_explicit(&announced, memory_order_relaxed))
            fprintf(stderr, "HLE: PPSSPP-derived, not PSP-measured: disc PGD setup (0x04100001)\n");
        return 0;
    }
    case 0x04100002:  /* set where the protected data starts, for the next 0x04100001 */
        /* PPSSPP-derived, not PSP-measured (hrydgard/ppsspp
         * 3bc60270eae3069f13dfbfdb7292a7e1375de6f6, Core/HLE/sceIo.cpp, __IoIoctl): an input of
         * 4 readable bytes holds the start; any other input is the start itself. The setup reads
         * the header there, so a start outside the file stops as PGD_TRUNCATED. */
        f->pgd_start = inlen == 4u && sr_guest_span_readable(in, 4u) ? MEM_R32(in) : in;
        return 0;
    case 0x04100010:  /* get PGD data size */
        return f->pgd ? sr_pgd_data_size(f->pgd) : f->size;
    default: {
        static uint32_t seen[16]; static int nseen = 0;
        int new_cmd = 1;
        for (int i = 0; i < nseen; i++) if (seen[i] == cmd) { new_cmd = 0; break; }
        if (new_cmd && nseen < 16) {
            seen[nseen++] = cmd;
            fprintf(stderr,
                    "SEMANTIC_BOUNDARY: IO_IOCTL_COMMAND: sceIoIoctl command "
                    "0x%08x is not supported yet (fd=%u in=0x%08x/%u "
                    "out=0x%08x/%u; 0x80010086)\n",
                    cmd, fd, in, inlen, out, outlen);
        }
        return 0x80010086;  /* SCE_KERNEL_ERROR_ERRNO_FUNCTION_NOT_SUPPORTED */
    }
    }
}

/* sceNpDrmEdataSetupKey's failures (#5124). Like a PGD setup failure, each reaches the guest as
 * the invalid-header error, which PPSSPP's sceNpDrmEdataSetupKey passes on from the PGD ioctl
 * (PPSSPP-derived, not PSP-measured), and is named once per cause. */
static uint32_t edata_setup_error(SrPgdError cause) {
    static const char *const names[SR_PGD_ERROR_COUNT] = {
        "EDATA_HEADER_INVALID", "EDATA_MAC_MISMATCH", "EDATA_KEY_WRONG", "EDATA_TRUNCATED",
        "EDATA_CONTEXT_REQUIRED", "EDATA_SETUP_UNAVAILABLE", "EDATA_DISC_REQUIRED",
        "EDATA_KEY_INVALID", "EDATA_NOT_DATA", "EDATA_SOURCE_UNSUPPORTED"
    };
    static atomic_uint reported;
    const uint32_t error = 0x80510204u;
    unsigned bit = 1u << cause;
    if (!(atomic_fetch_or_explicit(&reported, bit, memory_order_relaxed) & bit))
        fprintf(stderr, "SEMANTIC_BOUNDARY: %s: sceNpDrmEdataSetupKey (0x%08x)\n",
                names[cause], error);
    return error;
}

/* sceNpDrmEdataSetupKey(fd) (#5124): a PSP-EDAT file the game opened is decrypted in memory, the
 * way a disc PGD file is, and nothing decrypted is written. The file is a 0x90-byte "\0PSPEDAT"
 * header and then a PGD whose version key comes from its own MAC_70, as PPSSPP's
 * sceNpDrmEdataSetupKey opens it (the 0x04100002/0x04100001 ioctl pair with no key):
 * PPSSPP-derived, not PSP-measured. From PPSSPP too: a file without the magic is left as it is
 * and the call returns 0, and an EDAT needs the game to have set its licensee key first
 * (0x80550901). Unlike PPSSPP, an EDAT that wraps no PGD stops by name instead of being read
 * as plain bytes. The ciphertext comes only from the game's own disc member or a Memory Stick
 * file opened read-only. A missing console ID for type 2 gives EDATA_CONTEXT_REQUIRED. */
uint32_t hle_io_edata_setup(uint32_t fd, int licensee_key_set) {
    uint32_t raw_error = hle_io_raw_fd_boundary(fd, IO_RAW_BOUNDARY_IOCTL, "sceNpDrmEdataSetupKey");
    if (raw_error != 0u) return raw_error;
    if (!hle_fd_is_file(fd)) return SCE_ERROR_KERNEL_BAD_FILE_DESCRIPTOR;
    Fd *f = &s_fds[fd];
    if (f->kind != FD_KIND_FILE) return SCE_ERROR_KERNEL_BAD_FILE_DESCRIPTOR;
    if (f->async.state == IO_ASYNC_PENDING) return SCE_ERROR_KERNEL_ASYNC_BUSY;
    const int stored_bytes = !f->archive_vfs && !f->enhancement_data && !f->flash0 && !f->raw_umd;
    const int disc_member = stored_bytes && f->on_umd && !f->host;
    const int host_file = stored_bytes && f->host;
    const int memory_stick = host_file && !f->on_umd && sr_ms0_device_path(f->guest_path);
    /* Only a file stored as it is, on the disc or on the host, can be looked at; anything else
     * (an archive member, rewritten enhancement data, the font device) is named rather than
     * guessed to be plain. A host file served in place of a disc member is read for its magic,
     * but it is not decrypted below. */
    if (!disc_member && !host_file) return edata_setup_error(SR_PGD_EDATA_SOURCE);
    /* The stored size, also when an earlier setup left the decrypted view on the descriptor. */
    const uint32_t stored = f->pgd ? sr_pgd_member_size(f->pgd) : f->size;
    uint8_t head[SR_EDATA_PROBE_BYTES];
    if (stored < 8u) return 0u;
    if (hle_io_pgd_read_at(f, 0u, head, 8u) != 8) return edata_setup_error(SR_PGD_TRUNCATED);
    if (!sr_pgd_is_edata(head, 8u)) return 0u;
    if (!licensee_key_set) {
        static atomic_flag noted = ATOMIC_FLAG_INIT;
        if (!atomic_flag_test_and_set_explicit(&noted, memory_order_relaxed))
            fprintf(stderr, "SEMANTIC_BOUNDARY: EDATA_LICENSEE_KEY_UNSET: sceNpDrmEdataSetupKey "
                            "before sceNpDrmSetLicenseeKey (0x80550901)\n");
        return 0x80550901u;
    }
    if (!disc_member && (!memory_stick || f->writable))
        return edata_setup_error(SR_PGD_EDATA_SOURCE);
    if (!sr_pgd_keys_available()) return edata_setup_error(SR_PGD_SETUP_UNAVAILABLE);
    if (stored < sizeof(head) ||
        hle_io_pgd_read_at(f, 0u, head, (uint32_t)sizeof(head)) != (int)sizeof(head))
        return edata_setup_error(SR_PGD_TRUNCATED);
    SrPgdError error;
    SrPgd *p = sr_pgd_open_edata(head, stored, NULL, &error);
    nk_secure_zero(head, sizeof(head));
    if (!p) return edata_setup_error(error);
    sr_pgd_free(f->pgd);
    f->pgd = p;
    f->size = sr_pgd_data_size(p);
    f->off = 0;
    static atomic_flag announced = ATOMIC_FLAG_INIT;
    if (!atomic_flag_test_and_set_explicit(&announced, memory_order_relaxed))
        fprintf(stderr, "HLE: PPSSPP-derived, not PSP-measured: PSP-EDAT setup "
                        "(sceNpDrmEdataSetupKey)\n");
    return 0u;
}

#ifdef SR_HLE_THREAD_SELFTEST
/* Test-only seam: mode 0 measures the host volume, mode 1 reports `bytes`,
 * any other mode makes the query fail, so savedata's shortfall and
 * host-failure paths can be driven without filling a real volume. */
static int s_test_memstick_free_mode;
static uint64_t s_test_memstick_free_bytes;
void sr_hle_test_set_memstick_free_bytes(int mode, uint64_t bytes) {
    s_test_memstick_free_mode = mode;
    s_test_memstick_free_bytes = bytes;
}
#endif

/* Free bytes of the Memory Stick card, from the same figures as the capacity
 * devctl (hle_io.c), so the value stays below 2^31 and is never more than a
 * write can still use. Savedata SIZES/GETSIZE re-express it in their own 32 KiB
 * sectors. Returns 0 when the card or the host volume cannot be queried. */
int sr_hle_memstick_free_bytes(uint64_t *free_bytes) {
    if (!free_bytes) return 0;
#ifdef SR_HLE_THREAD_SELFTEST
    if (s_test_memstick_free_mode == 1) {
        *free_bytes = s_test_memstick_free_bytes;
        return 1;
    }
    if (s_test_memstick_free_mode != 0) return 0;
#endif
    uint32_t info[5];
    if (!io_memstick_capacity(info)) return 0;
    *free_bytes = (uint64_t)info[1] * info[3] * info[4];
    return 1;
}

static int64_t io_async_result_u32(uint32_t result) {
    return (result & 0x80000000u) ? (int64_t)(int32_t)result : (int64_t)result;
}

uint32_t io_async_complete_fd(uint32_t fd) {
    if (fd >= sizeof(s_fds) / sizeof(s_fds[0]))
        return SCE_ERROR_KERNEL_BAD_FILE_DESCRIPTOR;
    Fd *entry = &s_fds[fd];
    IoAsyncRequest request = entry->async;
    if (request.state != IO_ASYNC_PENDING) return SCE_ERROR_KERNEL_NO_ASYNC;
    int64_t result = (int64_t)(int32_t)SCE_ERROR_KERNEL_BAD_FILE_DESCRIPTOR;
    if (request.op == IO_ASYNC_CLOSE) {
        hle_fd_release(entry, entry->kind == FD_KIND_STD);
        result = 0;
        s_closed_res[fd] = result;
        s_closed_async_state[fd] = IO_ASYNC_COMPLETE;
    } else {
        entry->async.state = IO_ASYNC_IDLE;
        s_io_async_pending--;
        CpuState cpu;
        memset(&cpu, 0, sizeof(cpu));
        cpu.r[4] = fd;
        if (request.op == IO_ASYNC_READ) {
            cpu.r[5] = request.a1;
            cpu.r[6] = request.a2;
            result = io_async_result_u32(io_read_now(&cpu));
        } else if (request.op == IO_ASYNC_WRITE) {
            cpu.r[5] = request.a1;
            cpu.r[6] = request.a2;
            result = io_async_result_u32(h_IoWrite(&cpu));
        } else if (request.op == IO_ASYNC_LSEEK32) {
            cpu.r[5] = request.a1;
            cpu.r[6] = request.a2;
            result = io_async_result_u32(io_lseek32_async_complete(&cpu));
        } else if (request.op == IO_ASYNC_LSEEK64 && hle_fd_is_raw_umd(fd)) {
            int64_t offset = (int64_t)(((uint64_t)request.a2 << 32) | request.a1);
            uint32_t position = 0;
            uint32_t refused = hle_io_raw_umd_seek(&s_fds[fd], offset, request.stack0,
                                                   &position);
            result = refused != 0u ? (int64_t)(int32_t)refused : (int64_t)position;
        } else if (request.op == IO_ASYNC_LSEEK64) {
            if (!hle_fd_is_file(fd)) result = (int64_t)(int32_t)SCE_ERROR_KERNEL_BAD_FILE_DESCRIPTOR;
            else if (request.stack0 >= 3u)
                result = (int64_t)(int32_t)SCE_ERROR_KERNEL_INVALID_ARGUMENT;
            else {
                int64_t offset = (int64_t)(((uint64_t)request.a2 << 32) | request.a1);
                Fd *file = &s_fds[fd];
                uint32_t position = 0, error_high = 0xffffffffu;
                uint32_t refused = io_seek_destination(file, offset, request.stack0,
                                                       "sceIoLseekAsync", &position, &error_high);
                if (refused != 0u) {
                    result = (int64_t)(((uint64_t)error_high << 32) | refused);
                } else {
                    file->off = position;
                    result = position;
                }
            }
        } else if (request.op == IO_ASYNC_IOCTL) {
            result = (int64_t)(int32_t)io_ioctl_async_complete(fd, request.a1, request.a2,
                                                               request.a3, request.stack0,
                                                               request.stack1);
        } else if (request.op == IO_ASYNC_OPEN) {
            /* The host lookup ran at submission. Deliver the descriptor or its signed error. */
            result = io_async_result_u32(request.a1);
        }
        entry = &s_fds[fd];
        entry->async.state = IO_ASYNC_COMPLETE;
        entry->async.result = result;
        entry->async.op = request.op;
        entry->async.sequence = request.sequence;
    }
    if (request.callback_uid && sr_callback_is_valid(request.callback_uid))
        (void)sr_callback_notify(request.callback_uid, request.callback_arg);
    if (fd < 64u && s_fds[fd].used && s_fds[fd].async.state == IO_ASYNC_COMPLETE)
        s_fds[fd].async_res = result;
    return 0u;
}

#ifdef SR_HLE_THREAD_SELFTEST
static uint64_t s_io_async_scans;   /* ticks that looked through the descriptors */
#endif

/* Runs at every import. The epoch counts every one, since a request completes two epochs after its
 * submission; the descriptors are looked through only while one has a request pending (#4665). */
void io_async_dispatch_tick(void) {
    s_io_dispatch_epoch++;
    if (!s_io_async_pending) return;
#ifdef SR_HLE_THREAD_SELFTEST
    s_io_async_scans++;
#endif
    uint32_t selected = UINT32_MAX;
    int32_t selected_priority = INT32_MAX;
    uint64_t selected_sequence = UINT64_MAX;
    for (uint32_t fd = 0; fd < sizeof(s_fds) / sizeof(s_fds[0]); fd++) {
        IoAsyncRequest *request = &s_fds[fd].async;
        if (request->state != IO_ASYNC_PENDING ||
            s_io_dispatch_epoch - request->submitted_epoch < 2u)
            continue;
        /* On a PSP-3000 (PSP-IO-ORDER-001, #6092) a request without a priority of its own came after one with
         * 0x18 and before a later one with 0x20; the thread that asked had 0x20. That it counts with that
         * thread's priority is inferred. Known difference (#6504): there a request stronger than its caller
         * starts at once and isn't overtaken, so 0x18 ends before a later 0x10; here the later one goes first. */
        const int32_t priority = request->priority ? request->priority : request->thread_priority;
        if (selected == UINT32_MAX || priority < selected_priority ||
            (priority == selected_priority && request->sequence < selected_sequence)) {
            selected = fd;
            selected_priority = priority;
            selected_sequence = request->sequence;
        }
    }
    if (selected != UINT32_MAX) (void)io_async_complete_fd(selected);
}
#ifdef SR_HLE_THREAD_SELFTEST
/* Open read-only without the run-stopping mismatch exit: the attach result (1, 0 or -1),
 * with the descriptor in *fd. */
int sr_hle_test_io_open_enhanced(const char *path, uint32_t *fd) {
    uint32_t rc = h_io_open_path_stock(path, 1u, -1);
    *fd = rc;
    if (rc >= (uint32_t)(sizeof(s_fds) / sizeof(s_fds[0])) || !s_fds[rc].used) return 0;
    return hle_enhancement_attach((int)rc, path, 1u);
}
void sr_hle_test_enhancement_files_reset(void) { s_enhancement_file_count = 0u; }
void sr_hle_test_file_patches_reset(void) {
    iso_set_overlay(NULL);
    free(s_file_patch_spans);
    s_file_patch_spans = NULL;
    s_file_patch_span_count = 0u;
    s_file_patch_count = s_file_patch_ranges = 0u;
    for (unsigned i = 0; i < FILE_PATCHES_MAX; i++) atomic_store(&s_file_patch_served[i], 0);
}
uint32_t sr_hle_test_io_devctl_callback_count(void) {
    return s_memstick_callback_count;
}
uint32_t sr_hle_test_io_devctl_callback_at(uint32_t index) {
    return index < s_memstick_callback_count ? s_memstick_callbacks[index] : 0u;
}
void sr_hle_test_io_async_import_boundary(void) { io_async_dispatch_tick(); }
uint64_t sr_hle_test_io_async_scans(void) { return s_io_async_scans; }
/* The number of pending requests, or UINT32_MAX when the count and the descriptors disagree. */
uint32_t sr_hle_test_io_async_pending(void) {
    uint32_t pending = 0u;
    for (size_t i = 0; i < sizeof(s_fds) / sizeof(s_fds[0]); i++)
        pending += s_fds[i].async.state == IO_ASYNC_PENDING;
    return pending == s_io_async_pending ? pending : UINT32_MAX;
}
int sr_hle_test_fd_kind(uint32_t fd) {
    return fd < (uint32_t)(sizeof(s_fds) / sizeof(s_fds[0])) ? (int)s_fds[fd].kind : -1;
}
/* Put `host` in place of a file descriptor's host stream; the previous stream, or NULL. */
FILE *sr_hle_test_io_replace_host(uint32_t fd, FILE *host) {
    if (!hle_fd_is_file(fd)) return NULL;
    FILE *previous = s_fds[fd].host;
    s_fds[fd].host = host;
    return previous;
}
#endif
#ifdef SR_HLE_THREAD_SELFTEST
uint32_t sr_hle_test_ms0_legacy_import_count(void) {
    return (uint32_t)atomic_load_explicit(&s_ms0_legacy_import_count,
                                          memory_order_acquire);
}
#endif
