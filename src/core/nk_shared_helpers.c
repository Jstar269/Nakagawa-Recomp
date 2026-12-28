/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
/* struct stat's st_mtim and st_ctim (nk_shared_posix_stat_times_ns): a strict -std=c99 build has
   them only with POSIX.1-2008 asked for; so have lstat and clock_gettime (Go offline). */
#if !defined(_WIN32) && !defined(_WIN64) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "nk_shared_helpers.h"
#include "nk_platform.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32) || defined(_WIN64)
#include <windows.h>
#else
#include <signal.h>
#include <sys/stat.h>
#if !defined(__3DS__)
#include <errno.h>
#include <time.h>
#endif
#endif

typedef struct NkSharedPathJoinPlan {
    size_t left_length;
    size_t right_length;
    size_t total_length;
    size_t separator_length;
} NkSharedPathJoinPlan;

static int path_separator_byte(char value) {
    return value == '/' || value == '\\';
}

static bool path_join_plan(const char *left, const char *right, char separator,
                           NkSharedPathJoinMode mode, unsigned int flags,
                           NkSharedPathJoinPlan *plan) {
    if (!left || !right || !plan ||
        (mode != NK_SHARED_PATH_JOIN_ALWAYS &&
         mode != NK_SHARED_PATH_JOIN_IF_LEFT_NEEDS_SEPARATOR &&
         mode != NK_SHARED_PATH_JOIN_IF_BOTH_NONEMPTY)) {
        return false;
    }
    if ((flags & NK_SHARED_PATH_REJECT_ABSOLUTE_RIGHT) != 0u &&
        (right[0] == '/' || right[0] == '\\' ||
         (right[0] != '\0' && right[1] == ':'))) {
        return false;
    }

    plan->left_length = strlen(left);
    plan->right_length = strlen(right);
    if ((flags & NK_SHARED_PATH_TRIM_LEFT_SEPARATORS) != 0u) {
        while (plan->left_length > 0u &&
               path_separator_byte(left[plan->left_length - 1u])) {
            plan->left_length--;
        }
    }

    int left_has_separator = plan->left_length > 0u &&
        path_separator_byte(left[plan->left_length - 1u]);
    switch (mode) {
        case NK_SHARED_PATH_JOIN_ALWAYS:
            plan->separator_length = 1u;
            break;
        case NK_SHARED_PATH_JOIN_IF_LEFT_NEEDS_SEPARATOR:
            plan->separator_length = left_has_separator ? 0u : 1u;
            break;
        case NK_SHARED_PATH_JOIN_IF_BOTH_NONEMPTY:
            plan->separator_length = plan->left_length > 0u &&
                plan->right_length > 0u && !left_has_separator ? 1u : 0u;
            break;
        default:
            return false;
    }

    if (plan->left_length > SIZE_MAX - plan->separator_length ||
        plan->left_length + plan->separator_length >
            SIZE_MAX - plan->right_length) {
        return false;
    }
    plan->total_length = plan->left_length + plan->separator_length + plan->right_length;
    (void)separator;
    return true;
}

static void path_join_write(char *out, size_t out_capacity,
                            const char *left, const char *right, char separator,
                            const NkSharedPathJoinPlan *plan, unsigned int flags) {
    size_t at = 0u;
    size_t limit = out_capacity - 1u;
    size_t copy_length = plan->left_length < limit ? plan->left_length : limit;
    if (copy_length > 0u) memcpy(out, left, copy_length);
    at += copy_length;

    if (plan->separator_length > 0u && at < limit) out[at++] = separator;

    size_t right_copy = plan->right_length < limit - at ? plan->right_length : limit - at;
    if (right_copy > 0u) memcpy(out + at, right, right_copy);
    at += right_copy;
    out[at] = '\0';

    if (plan->total_length >= out_capacity || plan->total_length > (size_t)INT_MAX) return;
    size_t suffix_start = plan->left_length + plan->separator_length;
    for (size_t i = suffix_start; i < plan->total_length; i++) {
        if ((flags & NK_SHARED_PATH_NORMALIZE_BOTH_SLASHES) != 0u &&
            path_separator_byte(out[i])) {
            out[i] = separator;
        } else if ((flags & NK_SHARED_PATH_NORMALIZE_FORWARD_SLASHES) != 0u &&
                   out[i] == '/') {
            out[i] = separator;
        }
    }
}

bool nk_shared_path_join(char *out, size_t out_capacity,
                         const char *left, const char *right, char separator,
                         NkSharedPathJoinMode mode, unsigned int flags) {
    NkSharedPathJoinPlan plan;
    if (!out || out_capacity == 0u ||
        !path_join_plan(left, right, separator, mode, flags, &plan)) {
        return false;
    }

    bool fits_capacity = plan.total_length < out_capacity;
    if (!fits_capacity && (flags & NK_SHARED_PATH_REQUIRE_FIT) != 0u) return false;

    path_join_write(out, out_capacity, left, right, separator, &plan, flags);
    if (!fits_capacity ||
        (plan.total_length > (size_t)INT_MAX &&
         (flags & NK_SHARED_PATH_REQUIRE_FIT) == 0u)) {
        return false;
    }
    return (flags & NK_SHARED_PATH_REQUIRE_POSITIVE_LENGTH) == 0u ||
           plan.total_length > 0u;
}

char *nk_shared_path_join_alloc(const char *left, const char *right, char separator,
                                NkSharedPathJoinMode mode, unsigned int flags) {
    NkSharedPathJoinPlan plan;
    if (!path_join_plan(left, right, separator, mode, flags, &plan) ||
        plan.total_length == SIZE_MAX) {
        return NULL;
    }
    char *out = (char *)malloc(plan.total_length + 1u);
    if (!out) return NULL;
    path_join_write(out, plan.total_length + 1u, left, right, separator, &plan, flags);
    if ((flags & NK_SHARED_PATH_REQUIRE_POSITIVE_LENGTH) != 0u &&
        plan.total_length == 0u) {
        free(out);
        return NULL;
    }
    return out;
}

bool nk_shared_text_copy(char *out, size_t out_capacity, const char *text,
                         NkSharedTextCopyMode mode) {
    if (!out || out_capacity == 0u ||
        (mode != NK_SHARED_TEXT_COPY_TRUNCATE &&
         mode != NK_SHARED_TEXT_COPY_REQUIRE_FIT)) {
        return false;
    }
    if (!text) {
        if (mode == NK_SHARED_TEXT_COPY_TRUNCATE) {
            out[0] = '\0';
            return true;
        }
        return false;
    }

    if (mode == NK_SHARED_TEXT_COPY_REQUIRE_FIT) {
        size_t length = strlen(text);
        if (length >= out_capacity) return false;
        memcpy(out, text, length + 1u);
        return true;
    }

    strncpy(out, text, out_capacity - 1u);
    out[out_capacity - 1u] = '\0';
    return true;
}

#if defined(_WIN32) || defined(_WIN64)
/* Whether the first `len` bytes of `s` equal the upper-case ASCII `upper`, ignoring ASCII
   case. Stops at the first mismatch, so it never reads past a terminator in `s`. */
static bool win32_ascii_iequal(const char *s, size_t len, const char *upper) {
    for (size_t i = 0; i < len; i++) {
        unsigned char u = (unsigned char)s[i];
        if (u >= 'a' && u <= 'z') u = (unsigned char)(u - ('a' - 'A'));
        if (upper[i] == '\0' || u != (unsigned char)upper[i]) return false;
    }
    return upper[len] == '\0';
}

/* The names Windows opens as a device in any folder: CON, PRN, AUX, NUL, CONIN$, CONOUT$,
   and COM or LPT followed by 1-9 or by the superscript digits 1, 2 or 3 (U+00B9, U+00B2,
   U+00B3, written as UTF-8). */
static bool win32_is_reserved_device_stem(const char *s, size_t len) {
    static const char *const names[] = { "CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$" };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (win32_ascii_iequal(s, len, names[i])) return true;
    }
    if (len != 4u && len != 5u) return false;
    if (!win32_ascii_iequal(s, 3u, "COM") && !win32_ascii_iequal(s, 3u, "LPT")) return false;
    unsigned char d = (unsigned char)s[3];
    if (len == 4u) return d >= '1' && d <= '9';
    unsigned char e = (unsigned char)s[4];
    return d == 0xC2u && (e == 0xB9u || e == 0xB2u || e == 0xB3u);
}

/* Whether one path component (`len` bytes, no separator) is a reserved device name: its stem,
   the text before the first '.' or ':' less trailing spaces, is one of the names above. So
   "NUL", "nul.txt", "LPT1. ", "CON :x" are devices and "CONSOLE", "COM10", "aux_data",
   ".nul" and "CON foo" are not. */
static bool win32_component_is_reserved_device(const char *comp, size_t len) {
    size_t stem_len = 0u;
    while (stem_len < len && comp[stem_len] != '.' && comp[stem_len] != ':') {
        stem_len++;
    }
    while (stem_len > 0u && comp[stem_len - 1u] == ' ') {
        stem_len--;
    }
    return win32_is_reserved_device_stem(comp, stem_len);
}
#endif

bool nk_shared_path_is_device(const char *path) {
#if defined(_WIN32) || defined(_WIN64)
    if (path == NULL || path[0] == '\0') return false;
    const char *start = path;
    /* Two separators, then '.' or '?', then a separator or the end: the device namespace
       (\\.\) or the extended-length prefix (\\?\), in any slash mix. Every device-namespace
       path is refused. An extended-length path stays allowed only in its two file forms,
       a drive (a drive letter, ':' and a separator after the prefix) and a share
       (\\?\UNC\server\...), and its components are checked below like any other path's;
       every other \\?\ target (a volume, a disk, a port, GLOBALROOT) is refused. */
    if (path_separator_byte(path[0]) &&
        path_separator_byte(path[1]) &&
        (path[2] == '.' || path[2] == '?') &&
        (path_separator_byte(path[3]) || path[3] == '\0')) {
        if (path[2] == '.' || path[3] == '\0') return true;
        const char *rest = path + 4;
        if (((rest[0] >= 'A' && rest[0] <= 'Z') || (rest[0] >= 'a' && rest[0] <= 'z')) &&
            rest[1] == ':' && path_separator_byte(rest[2])) {
            start = rest;
        } else if (win32_ascii_iequal(rest, 3u, "UNC") &&
                   path_separator_byte(rest[3]) &&
                   rest[4] != '\0' && !path_separator_byte(rest[4])) {
            start = rest + 4;
        } else {
            return true;
        }
    }
    /* \??\ is the object-manager prefix that Win32 passes through unchanged. */
    if (path_separator_byte(path[0]) && path[1] == '?' && path[2] == '?' &&
        (path_separator_byte(path[3]) || path[3] == '\0')) {
        return true;
    }
    if (((start[0] >= 'A' && start[0] <= 'Z') || (start[0] >= 'a' && start[0] <= 'z')) &&
        start[1] == ':') {
        start += 2;
    }
    /* Every component is checked, not only the last (#3631): "C:\path\NUL\disc.iso" is
       refused as well as "C:\path\NUL". Win32 opens a device only for a reserved last
       component, but a folder of that name cannot be made through Win32 paths, so a path
       through one is refused by name rather than sent to an open. What is walked: after a
       drive letter and ':' (also after \\?\), and every component of a UNC or \\?\UNC\ path,
       its server and share names included. Either separator ends a component; empty
       components (doubled or trailing separators) are skipped. */
    const char *p = start;
    for (;;) {
        while (path_separator_byte(*p)) p++;
        if (*p == '\0') return false;
        const char *comp = p;
        while (*p != '\0' && !path_separator_byte(*p)) p++;
        if (win32_component_is_reserved_device(comp, (size_t)(p - comp))) return true;
    }
#else
    /* POSIX has no Win32 device namespace or reserved DOS device path names. */
    (void)path;
    return false;
#endif
}

/* This common-source primitive is also linked by tools that do not link a host backend. */
FILE *nk_fopen_utf8(const char *path, const char *mode) {
    if (!path || !mode) return NULL;
#if defined(_WIN32) || defined(_WIN64)
    WCHAR wide_path[32768];
    WCHAR wide_mode[32];
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1,
                            wide_path, (int)(sizeof(wide_path) / sizeof(wide_path[0]))) <= 0 ||
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, mode, -1,
                            wide_mode, (int)(sizeof(wide_mode) / sizeof(wide_mode[0]))) <= 0) {
        return NULL;
    }
    return _wfopen(wide_path, wide_mode);
#else
    return fopen(path, mode);
#endif
}

/* The one bounded whole-file reader (audit 2026-11-17 F-fb975d56): the cheat file, the decrypt
 * tool's input and the prerequisite bundle record read through it. */
NkReadFileStatus nk_read_stream_bounded(FILE *file, size_t max, unsigned char **out_data,
                                        size_t *out_len) {
    unsigned char *data;
    unsigned char probe;
    size_t cap = 4096u; /* the first buffer when the stream reports no size */
    size_t size = 0u;
    long start;
    if (out_data) *out_data = NULL;
    if (out_len) *out_len = 0u;
    if (!file || !out_data || !out_len) return NK_READ_FILE_OPEN_FAILED;
    if (max == SIZE_MAX) max = SIZE_MAX - 1u; /* room for the NUL after the bytes */
    /* The size the stream reports only sizes the buffer: what is read decides the result, so a
     * stream that reports no size or a wrong one (a pipe, a directory) is read all the same. */
    start = ftell(file);
    if (start >= 0 && fseek(file, 0, SEEK_END) == 0) {
        long end = ftell(file);
        if (fseek(file, start, SEEK_SET) != 0) return NK_READ_FILE_READ_FAILED;
        if (end >= start && (unsigned long)(end - start) <= max) cap = (size_t)(end - start);
    } else {
        clearerr(file);
    }
    if (cap > max) cap = max;
    data = (unsigned char *)malloc(cap + 1u);
    if (!data) return NK_READ_FILE_OUT_OF_MEMORY;
    for (;;) {
        size_t got;
        if (size == cap) {
            /* The buffer is full: one more byte says whether the file goes on. */
            size_t next;
            unsigned char *grown;
            if (fread(&probe, 1u, 1u, file) == 0u) break;
            if (size == max) {
                free(data);
                return NK_READ_FILE_TOO_LARGE;
            }
            if (cap == 0u) next = max < 4096u ? max : 4096u;
            else next = cap <= max / 2u ? cap * 2u : max;
            grown = (unsigned char *)realloc(data, next + 1u);
            if (!grown) {
                free(data);
                return NK_READ_FILE_OUT_OF_MEMORY;
            }
            data = grown;
            cap = next;
            data[size++] = probe;
            continue;
        }
        got = fread(data + size, 1u, cap - size, file);
        size += got;
        if (got == 0u) break;
    }
    if (ferror(file)) {
        free(data);
        return NK_READ_FILE_READ_FAILED;
    }
    data[size] = '\0';
    *out_data = data;
    *out_len = size;
    return NK_READ_FILE_OK;
}

NkReadFileStatus nk_read_file_bounded(const char *path, size_t max, unsigned char **out_data,
                                      size_t *out_len) {
    FILE *file;
    NkReadFileStatus status;
    if (out_data) *out_data = NULL;
    if (out_len) *out_len = 0u;
    if (!path || !path[0] || !out_data || !out_len) return NK_READ_FILE_OPEN_FAILED;
    file = nk_fopen_utf8(path, "rb");
    if (!file) return NK_READ_FILE_OPEN_FAILED;
    status = nk_read_stream_bounded(file, max, out_data, out_len);
    fclose(file);
    return status;
}

/* The one UTF-8 character check (audit 2026-11-17 F-d415a479), by Unicode table 3-7: the lead
 * byte sets the range the second byte must fall in, which rules out overlong forms, surrogates
 * and code points past U+10FFFF; every later byte is a plain continuation byte. */
size_t nk_utf8_char_len(const unsigned char *s, size_t len, unsigned int flags) {
    unsigned char lead;
    unsigned char low = 0x80u;
    unsigned char high = 0xBFu;
    size_t extra;
    if (!s || len == 0u) return 0u;
    lead = s[0];
    if (lead < 0x80u) return 1u;
    if (lead >= 0xC2u && lead <= 0xDFu) {
        extra = 1u;
        if (lead == 0xC2u && (flags & NK_UTF8_REJECT_C1) != 0u) low = 0xA0u;
    } else if (lead >= 0xE0u && lead <= 0xEFu) {
        extra = 2u;
        if (lead == 0xE0u) low = 0xA0u;
        else if (lead == 0xEDu) high = 0x9Fu;
    } else if (lead >= 0xF0u && lead <= 0xF4u) {
        extra = 3u;
        if (lead == 0xF0u) low = 0x90u;
        else if (lead == 0xF4u) high = 0x8Fu;
    } else {
        return 0u;
    }
    if (len <= extra) return 0u;
    if (s[1] < low || s[1] > high) return 0u;
    for (size_t k = 2u; k <= extra; k++) {
        if ((s[k] & 0xC0u) != 0x80u) return 0u;
    }
    return extra + 1u;
}

/* The surrogate a three-byte sequence at s stands for (ED A0 80 to ED BF BF), or 0. */
static uint32_t utf8_surrogate(const unsigned char *s, size_t len) {
    if (len < 3u || s[0] != 0xEDu || (s[1] & 0xE0u) != 0xA0u || (s[2] & 0xC0u) != 0x80u) return 0u;
    return 0xD000u | ((uint32_t)(s[1] & 0x3Fu) << 6) | (s[2] & 0x3Fu);
}

bool nk_utf8_to_utf16(const char *text, bool surrogate_pairs, uint16_t *out, size_t capacity,
                      size_t *count) {
    const unsigned char *s = (const unsigned char *)text;
    size_t used = 0u;
    if (count) *count = 0u;
    if (!text || !out || !count) return false;
    for (size_t left = strlen(text); left > 0u;) {
        size_t length = nk_utf8_char_len(s, left, 0u);
        uint32_t code = s[0];
        if (length > 1u) {
            code &= 0x7Fu >> length;
            for (size_t k = 1u; k < length; k++) code = (code << 6) | (s[k] & 0x3Fu);
        } else if (length == 0u) {
            const uint32_t high = surrogate_pairs ? utf8_surrogate(s, left) : 0u;
            const uint32_t low = high ? utf8_surrogate(s + 3, left - 3u) : 0u;
            if (high < 0xD800u || high > 0xDBFFu || low < 0xDC00u) return false;
            code = 0x10000u + ((high - 0xD800u) << 10) + (low - 0xDC00u);
            length = 6u;
        }
        if (capacity - used < (code > 0xFFFFu ? 2u : 1u)) return false;
        if (code > 0xFFFFu) {
            code -= 0x10000u;
            out[used++] = (uint16_t)(0xD800u | (code >> 10));
            code = 0xDC00u | (code & 0x3FFu);
        }
        out[used++] = (uint16_t)code;
        s += length;
        left -= length;
    }
    *count = used;
    return true;
}

bool nk_utf16_to_utf8(const uint16_t *units, size_t count, char *out, size_t capacity) {
    size_t used = 0u;
    if (!out || capacity == 0u) return false;
    out[0] = '\0';
    if (!units && count > 0u) return false;
    for (size_t i = 0u; i < count; i++) {
        uint32_t code = units[i];
        if (code >= 0xD800u && code <= 0xDFFFu) {
            if (code > 0xDBFFu || i + 1u == count || (units[i + 1u] & 0xFC00u) != 0xDC00u) code = 0u;
            else code = 0x10000u + ((code - 0xD800u) << 10) + (units[++i] - 0xDC00u);
        }
        const size_t length = code < 0x80u ? 1u : code < 0x800u ? 2u : code < 0x10000u ? 3u : 4u;
        if (code == 0u || capacity - used <= length) {
            out[0] = '\0';
            return false;
        }
        static const unsigned char leads[] = { 0x00u, 0xC0u, 0xE0u, 0xF0u };
        for (size_t k = length; k-- > 1u; code >>= 6) out[used + k] = (char)(0x80u | (code & 0x3Fu));
        out[used] = (char)(leads[length - 1u] | code);
        used += length;
    }
    out[used] = '\0';
    return true;
}

void nk_shared_format_size(char *out, size_t out_capacity, uint64_t bytes) {
    if (bytes >= 1024ULL * 1024ULL * 1024ULL) {
        snprintf(out, out_capacity, "%.2f GB",
                 (double)bytes / (1024.0 * 1024.0 * 1024.0));
    } else if (bytes >= 1024ULL * 1024ULL) {
        snprintf(out, out_capacity, "%.2f MB", (double)bytes / (1024.0 * 1024.0));
    } else {
        snprintf(out, out_capacity, "%llu bytes", (unsigned long long)bytes);
    }
}

size_t nk_shared_event_line_format(char *out, size_t out_capacity, bool fresh_line,
                                   uint64_t timestamp_ns, const char *format, va_list args) {
    static const char prefix[] = "BOOT_EVENT ";
    const size_t start = fresh_line ? 1u : 0u;
    char stamp[32] = "";
    va_list copy;
    if (!out || out_capacity < NK_EVENT_LINE_BUFFER_BYTES) return 0u;
    if (fresh_line) out[0] = '\n';
    if (timestamp_ns != 0u) {
        snprintf(stamp, sizeof(stamp), " t_ns=%llu", (unsigned long long)timestamp_ns);
    }
    va_copy(copy, args);
    int length = vsnprintf(out + start, NK_EVENT_LINE_MAX + 1u, format, copy);
    va_end(copy);
    if (length < 0) {
        length = snprintf(out + start, NK_EVENT_LINE_MAX + 1u,
                          "BOOT_EVENT phase=event_not_written reason=format");
    } else if ((size_t)length + strlen(stamp) > NK_EVENT_LINE_MAX) {
        /* The start of the refused event says which one it was. Its own "BOOT_EVENT " is left
           out, so no reader takes this line for the event it stands for. */
        char head[NK_EVENT_LINE_HEAD_BYTES + 1u];
        const char *text = out + start;
        if (strncmp(text, prefix, sizeof(prefix) - 1u) == 0) text += sizeof(prefix) - 1u;
        size_t kept = strcspn(text, "\r\n");
        if (kept > NK_EVENT_LINE_HEAD_BYTES) kept = NK_EVENT_LINE_HEAD_BYTES;
        memcpy(head, text, kept);
        head[kept] = '\0';
        length = snprintf(out + start, NK_EVENT_LINE_MAX + 1u,
                          "BOOT_EVENT phase=event_not_written reason=too_long bytes=%llu "
                          "limit=%u event=%s",
                          (unsigned long long)((size_t)length + strlen(stamp)),
                          (unsigned)NK_EVENT_LINE_MAX, head);
    }
    size_t used = start + (size_t)length;
    memcpy(out + used, stamp, strlen(stamp));
    used += strlen(stamp);
    out[used++] = '\n';
    out[used] = '\0';
    return used;
}

/* One line, one fwrite. What the stream still holds goes out first, so a buffered stream has
   room for the whole line and its flush is one write too. */
static void event_line_put(FILE *stream, const char *line, size_t length) {
    (void)fflush(stream);
    (void)fwrite(line, 1u, length, stream);
    (void)fflush(stream);
}

/* The version text is the capability a launcher looks for in the runtime's executable, so it
   is kept in the data as a whole: read through a volatile pointer, no compiler can fold the
   comparison into instructions and drop the text. */
static const char k_output_relay_version[] = NK_OUTPUT_RELAY_VERSION;

bool nk_shared_output_relayed(void) {
    const char *volatile expected = k_output_relay_version;
    const char *value = getenv("SR_OUTPUT_RELAY"); /* NK_OUTPUT_RELAY_ENV */
    return value && strcmp(value, expected) == 0;
}

bool nk_run_log_line_is_mark(const char *line) {
    static const char mark[] = "SR_MARK";
    if (!line || strncmp(line, mark, sizeof(mark) - 1u) != 0) return false;
    const char next = line[sizeof(mark) - 1u];
    return next == ':' || next == ' ';
}

void nk_shared_output_relay_prepare(void) {
#if !defined(_WIN32) && !defined(_WIN64)
    if (nk_shared_output_relayed()) (void)signal(SIGPIPE, SIG_IGN);
#endif
}

/* The event file, opened for appending, when the output is not relayed. */
static FILE *open_boot_event_file(void) {
    if (nk_shared_output_relayed()) return NULL;
#if defined(_WIN32) || defined(_WIN64)
    /* The player hands this per-user cache path over in a Unicode environment; the narrow
       getenv/fopen pair would re-read it in the ANSI code page and lose any character outside
       it, so the variable is read and opened wide. */
    const wchar_t *path = _wgetenv(L"SR_BOOT_EVENT_FILE");
    return path && *path ? _wfopen(path, L"ab") : NULL;
#else
    const char *path = getenv("SR_BOOT_EVENT_FILE");
    return path && *path ? fopen(path, "ab") : NULL;
#endif
}

void nk_shared_boot_event_vwrite(FILE *stderr_stream, uint64_t timestamp_ns,
                                 const char *format,
                                 va_list args) {
    char line[NK_EVENT_LINE_BUFFER_BYTES];
    /* Relayed, the event starts a line of its own (nk_shared_relayed_event_begin). */
    size_t length = nk_shared_event_line_format(line, sizeof(line), nk_shared_output_relayed(),
                                                timestamp_ns, format, args);
    if (length == 0u) return;
    event_line_put(stderr_stream ? stderr_stream : stderr, line, length);
    FILE *file = open_boot_event_file();
    if (!file) return;
    event_line_put(file, line, length);
    fclose(file);
}

void nk_shared_timing_run_observed(bool timing, const char *disc_id, const char *disc_version,
                                   const char *executable_sha256, const char *declaration_id,
                                   const char *declaration_sha256, const char *symbol_map_sha256) {
    /* The player routes stderr to the boot file (relayed or not). Write this record once
       so it remains distinguishable from multiple launches in the same file. */
    FILE *file = open_boot_event_file();
    FILE *stream = file ? file : stderr;
    if (!file && nk_shared_output_relayed()) nk_shared_relayed_event_begin(stream);
    fprintf(stream, "BOOT_EVENT phase=timing_package mode=%s disc_id=%s disc_version=%s "
                    "executable_sha256=%s declaration_id=%s declaration_sha256=%s symbol_map_sha256=%s\n",
            timing ? "timing" : "stock", disc_id, disc_version, executable_sha256,
            declaration_id, declaration_sha256, symbol_map_sha256);
    if (file) fclose(file);
    else fflush(stream);
}

static const char *const k_render_fallback_names[NK_RENDER_FALLBACK_COUNT] = {
    "none", "gdi_presenter", "software_ge", "vulkan_cpu"
};

NkRenderPath nk_render_path_from_init(bool vulkan_asked, bool vulkan_started,
                                      bool gpu_ge_asked, bool gpu_ge_started, bool vulkan_cpu) {
    NkRenderPath path = {0};
    /* The GPU GE renderer draws only into the Vulkan presenter. */
    path.vulkan = vulkan_asked && vulkan_started;
    path.gpu_ge = path.vulkan && gpu_ge_asked && gpu_ge_started;
    if (vulkan_asked && !vulkan_started) {
        path.fallback = NK_RENDER_FALLBACK_GDI_PRESENTER;
    } else if (path.vulkan && vulkan_cpu) {
        path.fallback = NK_RENDER_FALLBACK_VULKAN_CPU;
    } else if (path.vulkan && gpu_ge_asked && !gpu_ge_started) {
        path.fallback = NK_RENDER_FALLBACK_SOFTWARE_GE;
    } else {
        path.fallback = NK_RENDER_FALLBACK_NONE;
    }
    return path;
}

const char *nk_render_fallback_name(NkRenderFallback fallback) {
    return (unsigned)fallback < NK_RENDER_FALLBACK_COUNT ? k_render_fallback_names[fallback]
                                                          : NULL;
}

const char *nk_render_feature_name(NkRenderFeature feature) {
    static const char *const names[NK_RENDER_FEATURE_COUNT] = {
        "samplerAnisotropy", "maxSamplerAnisotropy", "VK_KHR_shader_float_controls",
        "shaderDenormPreserveFloat32", "VK_EXT_fragment_shader_interlock",
        "fragmentShaderPixelInterlock", "fragmentStoresAndAtomics", "rgba8StorageImage"
    };
    return (unsigned)feature < NK_RENDER_FEATURE_COUNT ? names[feature] : NULL;
}

int nk_render_features_format(uint32_t features, char *out, size_t out_capacity) {
    size_t used = 0u;
    if (!out || out_capacity == 0u) return 0;
    out[0] = '\0';
    if (features & ~((1u << NK_RENDER_FEATURE_COUNT) - 1u)) return 0;
    if (features == 0u) {
        if (out_capacity < sizeof("none")) return 0;
        memcpy(out, "none", sizeof("none"));
        return 4;
    }
    for (int i = 0; i < NK_RENDER_FEATURE_COUNT; ++i) {
        if (!(features & (1u << i))) continue;
        int n = snprintf(out + used, out_capacity - used, "%s%s", used ? "," : "",
                         nk_render_feature_name((NkRenderFeature)i));
        if (n <= 0 || (size_t)n >= out_capacity - used) {
            out[0] = '\0';
            return 0;
        }
        used += (size_t)n;
    }
    return (int)used;
}

int nk_render_path_event_format(const NkRenderPath *path, char *out, size_t out_capacity) {
    const char *fallback = path ? nk_render_fallback_name(path->fallback) : NULL;
    char features[384];
    if (!out || out_capacity == 0u) return 0;
    out[0] = '\0';
    if (!fallback || !nk_render_features_format(path->missing_features, features,
                                                sizeof(features))) return 0;
    int written = snprintf(out, out_capacity,
                           "BOOT_EVENT phase=render_path presenter=%s ge=%s fallback=%s%s%s",
                           path->vulkan ? "vulkan" : "gdi", path->gpu_ge ? "gpu" : "software",
                           fallback, path->missing_features ? " missing_features=" : "",
                           path->missing_features ? features : "");
    if (written <= 0 || (size_t)written >= out_capacity) {
        out[0] = '\0';
        return 0;
    }
    return written;
}

/* The value after " key=" in line, up to the next space or line end; false when absent. */
static bool event_value(const char *line, const char *key, const char **value, size_t *length) {
    size_t key_length = strlen(key);
    for (const char *at = strchr(line, ' '); at != NULL; at = strchr(at + 1, ' ')) {
        if (strncmp(at + 1, key, key_length) == 0 && at[1 + key_length] == '=') {
            *value = at + 2 + key_length;
            *length = strcspn(*value, " \r\n");
            return true;
        }
    }
    return false;
}

static bool event_value_is(const char *value, size_t length, const char *word) {
    return length == strlen(word) && strncmp(value, word, length) == 0;
}

bool nk_render_path_event_parse(const char *line, NkRenderPath *out) {
    static const char prefix[] = "BOOT_EVENT phase=render_path ";
    const char *value;
    size_t length;
    NkRenderPath path = {0};
    if (!line || !out || strncmp(line, prefix, sizeof(prefix) - 1u) != 0) return false;
    if (!event_value(line, "presenter", &value, &length)) return false;
    if (event_value_is(value, length, "vulkan")) {
        path.vulkan = true;
    } else if (event_value_is(value, length, "gdi")) {
        path.vulkan = false;
    } else {
        return false;
    }
    if (!event_value(line, "ge", &value, &length)) return false;
    if (event_value_is(value, length, "gpu")) {
        path.gpu_ge = true;
    } else if (event_value_is(value, length, "software")) {
        path.gpu_ge = false;
    } else {
        return false;
    }
    if (!event_value(line, "fallback", &value, &length)) return false;
    path.fallback = NK_RENDER_FALLBACK_COUNT;
    for (int i = 0; i < NK_RENDER_FALLBACK_COUNT; ++i) {
        if (event_value_is(value, length, k_render_fallback_names[i])) {
            path.fallback = (NkRenderFallback)i;
        }
    }
    if (path.fallback == NK_RENDER_FALLBACK_COUNT) return false;
    if (event_value(line, "missing_features", &value, &length)) {
        if (length == 0u) return false;
        if (!event_value_is(value, length, "none")) {
            size_t at = 0u;
            while (at < length) {
                size_t end = at;
                while (end < length && value[end] != ',') ++end;
                if (end == at || event_value_is(value + at, end - at, "none")) return false;
                for (int i = 0; i < NK_RENDER_FEATURE_COUNT; ++i) {
                    if (event_value_is(value + at, end - at,
                                       nk_render_feature_name((NkRenderFeature)i))) {
                        path.missing_features |= 1u << i;
                    }
                }
                if (end == length) break;
                at = end + 1u;
                if (at == length) return false;
            }
        }
    }
    *out = path;
    return true;
}

#define NK_FSR1_REFUSAL_PREFIX "BOOT_EVENT phase=present_upscale_refused mode=fsr1 reason="
const char *nk_fsr1_refusal_event(NkFsr1Refusal reason) {
    switch (reason) {
    case NK_FSR1_REFUSAL_QUEUE_NO_COMPUTE: return NK_FSR1_REFUSAL_PREFIX "queue_no_compute";
    case NK_FSR1_REFUSAL_STARTUP: return NK_FSR1_REFUSAL_PREFIX "startup_failed";
    case NK_FSR1_REFUSAL_IMAGE_LIMIT: return NK_FSR1_REFUSAL_PREFIX "image_limit";
    case NK_FSR1_REFUSAL_IMAGE_ALLOCATION: return NK_FSR1_REFUSAL_PREFIX "image_allocation";
    default: return NULL;
    }
}

NkFsr1Refusal nk_fsr1_refusal_event_parse(const char *line) {
    const size_t prefix = sizeof(NK_FSR1_REFUSAL_PREFIX) - 1u;
    if (!line || strncmp(line, NK_FSR1_REFUSAL_PREFIX, prefix) != 0) return NK_FSR1_REFUSAL_NONE;
    const char *reason = line + prefix;
    const size_t length = strcspn(reason, " \r\n");
    if (event_value_is(reason, length, "queue_no_compute")) return NK_FSR1_REFUSAL_QUEUE_NO_COMPUTE;
    if (event_value_is(reason, length, "startup_failed")) return NK_FSR1_REFUSAL_STARTUP;
    if (event_value_is(reason, length, "image_limit")) return NK_FSR1_REFUSAL_IMAGE_LIMIT;
    if (event_value_is(reason, length, "image_allocation")) return NK_FSR1_REFUSAL_IMAGE_ALLOCATION;
    if (!length) return NK_FSR1_REFUSAL_NONE;
    for (size_t i = 0; i < length; ++i) {
        if ((unsigned char)reason[i] <= ' ' || reason[i] == '=' || reason[i] == '\x7f')
            return NK_FSR1_REFUSAL_NONE;
    }
    return NK_FSR1_REFUSAL_UNKNOWN;
}
#undef NK_FSR1_REFUSAL_PREFIX

#define NK_TWIN_REFUSAL_PREFIX "BOOT_EVENT phase=twin_refused reason="
const char *nk_twin_refusal_event(NkTwinRefusal reason) {
    switch (reason) {
    case NK_TWIN_REFUSAL_FORMAT_BLIT: return NK_TWIN_REFUSAL_PREFIX "format_blit";
    case NK_TWIN_REFUSAL_STARTUP: return NK_TWIN_REFUSAL_PREFIX "startup_failed";
    case NK_TWIN_REFUSAL_ALLOCATION: return NK_TWIN_REFUSAL_PREFIX "allocation_failed";
    default: return NULL;
    }
}

NkTwinRefusal nk_twin_refusal_event_parse(const char *line) {
    const size_t prefix = sizeof(NK_TWIN_REFUSAL_PREFIX) - 1u;
    if (!line || strncmp(line, NK_TWIN_REFUSAL_PREFIX, prefix) != 0) return NK_TWIN_REFUSAL_NONE;
    const char *reason = line + prefix;
    const size_t length = strcspn(reason, " \r\n");
    if (event_value_is(reason, length, "format_blit")) return NK_TWIN_REFUSAL_FORMAT_BLIT;
    if (event_value_is(reason, length, "startup_failed")) return NK_TWIN_REFUSAL_STARTUP;
    if (event_value_is(reason, length, "allocation_failed")) return NK_TWIN_REFUSAL_ALLOCATION;
    return NK_TWIN_REFUSAL_UNKNOWN;
}
#undef NK_TWIN_REFUSAL_PREFIX

#define NK_SAVEDATA_REFUSED_PREFIX "BOOT_EVENT phase=savedata_recovery_refused save="
#define NK_SAVEDATA_RECOVERED_PREFIX "BOOT_EVENT phase=savedata_recovered save="
#define NK_SAVEDATA_COUNT_KEY " refused="
/* A byte a save name carries in an event as it is: printable ASCII, not a space, not the escape
 * '%' and not a separator. Every other byte is written %XX. */
static bool savedata_event_name_byte(unsigned char c) {
    return c > ' ' && c < 0x7fu && c != '%' && c != '=' && c != '/' && c != '\\';
}

static int savedata_event_hex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Whether `rest` ends an event line: nothing, or the time suffix alone. */
static bool event_line_ends(const char *rest) {
    if (!*rest) return true;
    if (strncmp(rest, " t_ns=", 6u) != 0) return false;
    rest += 6u;
    const size_t digits = strspn(rest, "0123456789");
    return digits > 0u && !rest[digits];
}

/* Whether line is this fixed event, with or without nk_shared_boot_event_vwrite's time suffix. */
static bool fixed_event_is(const char *line, const char *event) {
    const size_t n = strlen(event);
    return strncmp(line, event, n) == 0 && event_line_ends(line + n);
}

int nk_local_play_room_event_parse(const char *line) {
    if (!line) return -1;
    if (fixed_event_is(line, NK_LOCAL_PLAY_ROOM_OPEN_EVENT)) return 1;
    if (fixed_event_is(line, NK_LOCAL_PLAY_ROOM_CLOSED_EVENT)) return 0;
    return -1;
}

const char *nk_display_option_event(NkDisplayOption option, bool available) {
    static const char *const events[NK_DISPLAY_OPTION_COUNT][2] = {
        [NK_DISPLAY_OPTION_LOW_LATENCY] = {
            "BOOT_EVENT phase=display_option option=low_latency state=unavailable",
            "BOOT_EVENT phase=display_option option=low_latency state=on"},
        [NK_DISPLAY_OPTION_HDR] = {
            "BOOT_EVENT phase=display_option option=hdr state=unavailable",
            "BOOT_EVENT phase=display_option option=hdr state=on"},
    };
    return (unsigned)option < NK_DISPLAY_OPTION_COUNT ? events[option][available ? 1 : 0] : NULL;
}

int nk_display_option_event_parse(const char *line, NkDisplayOption *option) {
    if (!line || !option) return -1;
    for (int i = 0; i < NK_DISPLAY_OPTION_COUNT; ++i) {
        for (int on = 0; on < 2; ++on) {
            if (!fixed_event_is(line, nk_display_option_event((NkDisplayOption)i, on != 0))) continue;
            *option = (NkDisplayOption)i;
            return on;
        }
    }
    return -1;
}

#define NK_RENDER_SCALE_PREFIX "BOOT_EVENT phase=render_scale scale="
size_t nk_render_scale_event_format(int scale, char *out, size_t out_size) {
    if (!out || !out_size) return 0u;
    out[0] = '\0';
    if (scale < 1 || scale > NK_RENDER_SCALE_MAX) return 0u;
    const int n = snprintf(out, out_size, NK_RENDER_SCALE_PREFIX "%d", scale);
    if (n > 0 && (size_t)n < out_size) return (size_t)n;
    out[0] = '\0';
    return 0u;
}

int nk_render_scale_event_parse(const char *line) {
    const size_t prefix = sizeof(NK_RENDER_SCALE_PREFIX) - 1u;
    if (!line || strncmp(line, NK_RENDER_SCALE_PREFIX, prefix) != 0) return 0;
    const char scale = line[prefix];
    if (scale < '1' || scale > '0' + NK_RENDER_SCALE_MAX || !event_line_ends(line + prefix + 1u)) return 0;
    return scale - '0';
}
#undef NK_RENDER_SCALE_PREFIX

size_t nk_savedata_event_format(NkSavedataEvent kind, const char *name, unsigned long refused,
                                char *out, size_t out_size) {
    static const char hex[] = "0123456789ABCDEF";
    if (!out || out_size == 0u) return 0u;
    out[0] = '\0';
    const char *prefix = kind == NK_SAVEDATA_EVENT_REFUSED ? NK_SAVEDATA_REFUSED_PREFIX
                       : kind == NK_SAVEDATA_EVENT_RECOVERED ? NK_SAVEDATA_RECOVERED_PREFIX : NULL;
    if (!prefix || !name || !name[0] || strlen(name) >= NK_SAVEDATA_EVENT_NAME_MAX) return 0u;
    size_t used = strlen(prefix);
    if (used >= out_size) return 0u;
    memcpy(out, prefix, used);
    for (const unsigned char *p = (const unsigned char *)name; *p; ++p) {
        const size_t need = savedata_event_name_byte(*p) ? 1u : 3u;
        if (used + need >= out_size) {
            out[0] = '\0';
            return 0u;
        }
        if (need == 1u) {
            out[used++] = (char)*p;
        } else {
            out[used++] = '%';
            out[used++] = hex[*p >> 4];
            out[used++] = hex[*p & 0x0fu];
        }
    }
    const int n = snprintf(out + used, out_size - used, NK_SAVEDATA_COUNT_KEY "%lu", refused);
    if (n < 0 || (size_t)n >= out_size - used) {
        out[0] = '\0';
        return 0u;
    }
    return used + (size_t)n;
}

NkSavedataEvent nk_savedata_event_parse(const char *line, char *name, size_t name_size,
                                        unsigned long *refused) {
    if (name && name_size) name[0] = '\0';
    if (refused) *refused = 0ul;
    if (!line || !name || name_size == 0u || !refused) return NK_SAVEDATA_EVENT_NONE;
    NkSavedataEvent kind = NK_SAVEDATA_EVENT_NONE;
    size_t prefix = 0u;
    if (strncmp(line, NK_SAVEDATA_REFUSED_PREFIX, sizeof(NK_SAVEDATA_REFUSED_PREFIX) - 1u) == 0) {
        kind = NK_SAVEDATA_EVENT_REFUSED;
        prefix = sizeof(NK_SAVEDATA_REFUSED_PREFIX) - 1u;
    } else if (strncmp(line, NK_SAVEDATA_RECOVERED_PREFIX,
                       sizeof(NK_SAVEDATA_RECOVERED_PREFIX) - 1u) == 0) {
        kind = NK_SAVEDATA_EVENT_RECOVERED;
        prefix = sizeof(NK_SAVEDATA_RECOVERED_PREFIX) - 1u;
    } else {
        return NK_SAVEDATA_EVENT_NONE;
    }
    const char *at = line + prefix;
    size_t length = 0u;
    bool bad = false;
    while (*at && *at != ' ' && *at != '\r' && *at != '\n') {
        unsigned char c = (unsigned char)*at;
        size_t step = 1u;
        if (c == '%') {
            const int hi = savedata_event_hex(at[1]);
            const int lo = hi < 0 ? -1 : savedata_event_hex(at[2]);
            if (lo < 0) {
                bad = true;
                break;
            }
            c = (unsigned char)((hi << 4) | lo);
            step = 3u;
        } else if (!savedata_event_name_byte(c)) {
            bad = true;
            break;
        }
        if (c == '\0' || length + 1u >= name_size || length + 1u >= NK_SAVEDATA_EVENT_NAME_MAX) {
            bad = true;
            break;
        }
        name[length++] = (char)c;
        at += step;
    }
    unsigned long count = 0ul;
    bool digits = false;
    if (!bad && length > 0u &&
        strncmp(at, NK_SAVEDATA_COUNT_KEY, sizeof(NK_SAVEDATA_COUNT_KEY) - 1u) == 0) {
        at += sizeof(NK_SAVEDATA_COUNT_KEY) - 1u;
        for (; *at >= '0' && *at <= '9'; ++at) {
            const unsigned long digit = (unsigned long)(*at - '0');
            if (count > (ULONG_MAX - digit) / 10ul) {
                digits = false;
                break;
            }
            count = count * 10ul + digit;
            digits = true;
        }
    }
    if (!digits || (*at && *at != ' ' && *at != '\r' && *at != '\n')) {
        name[0] = '\0';
        return NK_SAVEDATA_EVENT_NONE;
    }
    name[length] = '\0';
    *refused = count;
    return kind;
}
#undef NK_SAVEDATA_REFUSED_PREFIX
#undef NK_SAVEDATA_RECOVERED_PREFIX
#undef NK_SAVEDATA_COUNT_KEY

static const char *const k_render_effect_names[NK_RENDER_EFFECT_COUNT] = {
    "stencil", "color_test", "logic_op", "write_mask", "ram_fb", "wide_stride", "mips", "line",
    "point", "texture"
};

const char *nk_render_effect_name(NkRenderEffect effect) {
    return (unsigned)effect < NK_RENDER_EFFECT_COUNT ? k_render_effect_names[effect] : NULL;
}

int nk_render_fallback_event_format(const NkRenderFallbackEvent *event, char *out,
                                    size_t out_capacity) {
    const char *reason = event ? nk_render_effect_name(event->reason) : NULL;
    if (!out || out_capacity == 0u) return 0;
    out[0] = '\0';
    if (!reason) return 0;
    int written = snprintf(out, out_capacity,
                           "BOOT_EVENT phase=render_fallback reason=%s frames=%lu sw_prims=%llu "
                           "gpu_prims=%llu readbacks=%llu share_pm=%lu",
                           reason, (unsigned long)event->frames,
                           (unsigned long long)event->sw_prims,
                           (unsigned long long)event->gpu_prims,
                           (unsigned long long)event->readbacks,
                           (unsigned long)event->share_pm);
    if (written <= 0 || (size_t)written >= out_capacity) {
        out[0] = '\0';
        return 0;
    }
    return written;
}

/* A value of only decimal digits that fits max; false for an empty or longer one. */
static bool event_number(const char *line, const char *key, uint64_t max, uint64_t *out) {
    const char *value;
    size_t length;
    uint64_t n = 0u;
    if (!event_value(line, key, &value, &length) || length == 0u) return false;
    for (size_t i = 0u; i < length; ++i) {
        if (value[i] < '0' || value[i] > '9') return false;
        unsigned digit = (unsigned)(value[i] - '0');
        if (n > (max - digit) / 10u) return false;
        n = n * 10u + digit;
    }
    *out = n;
    return true;
}

bool nk_render_fallback_event_parse(const char *line, NkRenderFallbackEvent *out) {
    static const char prefix[] = "BOOT_EVENT phase=render_fallback ";
    const char *value;
    size_t length;
    uint64_t frames, share_pm;
    NkRenderFallbackEvent event;
    if (!line || !out || strncmp(line, prefix, sizeof(prefix) - 1u) != 0) return false;
    if (!event_value(line, "reason", &value, &length)) return false;
    event.reason = NK_RENDER_EFFECT_COUNT;
    for (int i = 0; i < NK_RENDER_EFFECT_COUNT; ++i) {
        if (event_value_is(value, length, k_render_effect_names[i])) {
            event.reason = (NkRenderEffect)i;
        }
    }
    if (event.reason == NK_RENDER_EFFECT_COUNT) return false;
    if (!event_number(line, "frames", UINT32_MAX, &frames) ||
        !event_number(line, "sw_prims", UINT64_MAX, &event.sw_prims) ||
        !event_number(line, "gpu_prims", UINT64_MAX, &event.gpu_prims) ||
        !event_number(line, "readbacks", UINT64_MAX, &event.readbacks) ||
        !event_number(line, "share_pm", 1000u, &share_pm)) {
        return false;
    }
    event.frames = (uint32_t)frames;
    event.share_pm = (uint32_t)share_pm;
    *out = event;
    return true;
}

/* Compile-time checks in the C99 form (this file is also built with -std=c99 -Wpedantic, where
 * _Static_assert is not available): the reported effects fit a uint16_t, and each kind alone
 * reaches the budget at a whole count. */
typedef char nk_render_effects_fit_u16_check[(NK_RENDER_EFFECT_COUNT <= 16) ? 1 : -1];
typedef char nk_render_fallback_whole_counts_check
    [(NK_RENDER_FALLBACK_BUDGET_US % NK_RENDER_FALLBACK_READBACK_US == 0u &&
      NK_RENDER_FALLBACK_BUDGET_US % NK_RENDER_FALLBACK_PRIM_US == 0u &&
      NK_RENDER_FALLBACK_READBACKS == 30u && NK_RENDER_FALLBACK_MIN_PRIMS == 4000u) ? 1 : -1];

uint64_t nk_render_fallback_cost_us(uint64_t sw_prims, uint64_t readbacks) {
    if (readbacks > UINT64_MAX / NK_RENDER_FALLBACK_READBACK_US) return UINT64_MAX;
    const uint64_t rb_us = readbacks * NK_RENDER_FALLBACK_READBACK_US;
    if (sw_prims > (UINT64_MAX - rb_us) / NK_RENDER_FALLBACK_PRIM_US) return UINT64_MAX;
    return rb_us + sw_prims * NK_RENDER_FALLBACK_PRIM_US;
}

uint16_t nk_render_fallback_window_step(NkRenderFallbackWindow *w,
                                        const NkRenderFallbackCounts *now,
                                        NkRenderFallbackDelta *delta) {
    NkRenderFallbackDelta d;
    memset(&d, 0, sizeof(d));
    if (delta) *delta = d;
    if (!w || !now) return 0u;
    if (!now->ready) {
        w->primed = 0;
        return 0u;
    }
    bool restart = !w->primed;
    for (int r = 0; r < NK_RENDER_EFFECT_COUNT && !restart; ++r) {
        if (now->sw_prims[r] < w->last.sw_prims[r] || now->readbacks[r] < w->last.readbacks[r]) {
            restart = true;                   /* the counts started over: so does the window */
        }
    }
    if (restart) {
        const uint16_t reported = w->reported;
        memset(w, 0, sizeof(*w));
        w->reported = reported;
        w->last = *now;
        w->primed = 1;
        return 0u;
    }
    d.gpu_prims = now->gpu_prims - w->last.gpu_prims;
    w->gpu += d.gpu_prims;
    for (int r = 0; r < NK_RENDER_EFFECT_COUNT; ++r) {
        d.sw_prims[r] = now->sw_prims[r] - w->last.sw_prims[r];
        d.readbacks[r] = now->readbacks[r] - w->last.readbacks[r];
        w->sw[r] += d.sw_prims[r];
        w->rb[r] += d.readbacks[r];
    }
    w->last = *now;
    if (delta) *delta = d;
    if (++w->frames < NK_RENDER_FALLBACK_WINDOW_FRAMES) return 0u;
    uint64_t all_sw = 0u;
    for (int r = 0; r < NK_RENDER_EFFECT_COUNT; ++r) all_sw += w->sw[r];
    uint16_t crossed = 0u;
    for (int r = 0; r < NK_RENDER_EFFECT_COUNT; ++r) {
        /* Per effect: another effect's cost never adds to this one's. */
        const bool over = nk_render_fallback_cost_us(w->sw[r], w->rb[r]) >=
                          NK_RENDER_FALLBACK_BUDGET_US;
        if (!over) {
            w->streak[r] = 0u;
            w->span_gpu[r] = w->span_all_sw[r] = w->span_sw[r] = w->span_rb[r] = 0u;
            continue;
        }
        w->streak[r]++;
        w->span_gpu[r] += w->gpu;
        w->span_all_sw[r] += all_sw;
        w->span_sw[r] += w->sw[r];
        w->span_rb[r] += w->rb[r];
        if (w->streak[r] >= NK_RENDER_FALLBACK_WINDOWS && !(w->reported & (1u << r))) {
            w->reported |= (uint16_t)(1u << r);
            crossed |= (uint16_t)(1u << r);
        }
    }
    w->frames = 0u;
    w->gpu = 0u;
    memset(w->sw, 0, sizeof(w->sw));
    memset(w->rb, 0, sizeof(w->rb));
    return crossed;
}

NkRenderFallbackEvent nk_render_fallback_window_event(const NkRenderFallbackWindow *w,
                                                      NkRenderEffect effect) {
    NkRenderFallbackEvent e;
    memset(&e, 0, sizeof(e));
    e.reason = effect;
    if (!w || (unsigned)effect >= NK_RENDER_EFFECT_COUNT) return e;
    const uint64_t all = w->span_gpu[effect] + w->span_all_sw[effect];
    e.frames = w->streak[effect] * NK_RENDER_FALLBACK_WINDOW_FRAMES;
    e.sw_prims = w->span_sw[effect];
    e.gpu_prims = w->span_gpu[effect];
    e.readbacks = w->span_rb[effect];
    e.share_pm = all ? (uint32_t)(1000u * w->span_sw[effect] / all) : 0u;
    return e;
}

int nk_shared_boot_event_format_path(char *out, size_t out_capacity,
                                    const char *cache_dir, char separator,
                                    unsigned long process_id, unsigned int sequence) {
    if (!out || out_capacity == 0u) return 0;
    if (!cache_dir) {
        out[0] = '\0';
        return 0;
    }
    int written = snprintf(out, out_capacity, "%s%cplayer-boot-%lu-%u.events",
                           cache_dir, separator, process_id, sequence);
    if (written <= 0 || (size_t)written >= out_capacity) {
        out[0] = '\0';
        return 0;
    }
    return written;
}

bool nk_shared_posix_stat_times_ns(const char *path, bool require_regular,
                                   uint64_t *out_size, uint64_t *out_mtime_ns,
                                   uint64_t *out_ctime_ns, uint64_t *out_dev,
                                   uint64_t *out_ino) {
#if defined(_WIN32) || defined(_WIN64)
    (void)path;
    (void)require_regular;
    (void)out_size;
    (void)out_mtime_ns;
    (void)out_ctime_ns;
    (void)out_dev;
    (void)out_ino;
    return false;
#else
    struct stat data;
    if (!path || !*path || stat(path, &data) != 0) return false;
    if (require_regular && !S_ISREG(data.st_mode)) return false;
    if (out_size) *out_size = (uint64_t)data.st_size;
#if defined(__APPLE__)
    if (out_mtime_ns) {
        *out_mtime_ns = (uint64_t)data.st_mtimespec.tv_sec * 1000000000ull +
                        (uint64_t)data.st_mtimespec.tv_nsec;
    }
    if (out_ctime_ns) {
        *out_ctime_ns = (uint64_t)data.st_ctimespec.tv_sec * 1000000000ull +
                        (uint64_t)data.st_ctimespec.tv_nsec;
    }
#else
    if (out_mtime_ns) {
        *out_mtime_ns = (uint64_t)data.st_mtim.tv_sec * 1000000000ull +
                        (uint64_t)data.st_mtim.tv_nsec;
    }
    if (out_ctime_ns) {
        *out_ctime_ns = (uint64_t)data.st_ctim.tv_sec * 1000000000ull +
                        (uint64_t)data.st_ctim.tv_nsec;
    }
#endif
    if (out_dev) *out_dev = (uint64_t)data.st_dev;
    if (out_ino) *out_ino = (uint64_t)data.st_ino;
    return true;
#endif
}

/* ---- Go offline (#4959) --------------------------------------------------------------------- */
#ifdef __3DS__
/* The 3DS build has no network code. */
bool nk_offline(void) { return false; }
bool nk_offline_use_file(const char *path) { (void)path; return false; }
const char *nk_offline_file(void) { return ""; }
bool nk_offline_look_now(void) { return false; }
void nk_offline_force_for_test(bool offline) { (void)offline; }
#else
/* This source is linked without a host backend too (nk_fopen_utf8 above), so it looks by itself. */
static char     s_offline_file[NK_OFFLINE_FILE_MAX];
static int      s_offline_named;      /* s_offline_file was set or read from the environment */
static int      s_offline_keep;       /* a game: once offline, offline until it ends */
static int      s_offline_busy;       /* one thread looks at a time; the others take its last answer */
static int      s_offline_answer;
static int      s_offline_forced;
static uint64_t s_offline_next_ms;    /* 0: look at the next question */

static uint64_t offline_clock_ms(void) {
#if defined(_WIN32) || defined(_WIN64)
    return GetTickCount64();
#else
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0u;
    return (uint64_t)now.tv_sec * 1000u + (uint64_t)now.tv_nsec / 1000000u;
#endif
}

/* False only when the system says that there is no such name. */
static bool offline_file_there(void) {
    if (!s_offline_file[0]) return false;
#if defined(_WIN32) || defined(_WIN64)
    WCHAR wide[sizeof(s_offline_file)];
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s_offline_file, -1, wide,
                            (int)(sizeof(wide) / sizeof(wide[0]))) <= 0) return true;
    if (GetFileAttributesW(wide) != INVALID_FILE_ATTRIBUTES) return true;
    const DWORD why = GetLastError();
    return why != ERROR_FILE_NOT_FOUND && why != ERROR_PATH_NOT_FOUND;
#else
    struct stat info;
    return lstat(s_offline_file, &info) == 0 || (errno != ENOENT && errno != ENOTDIR);
#endif
}

static void offline_read_environment(void) {
    s_offline_named = 1;
    s_offline_keep = 1;
#if defined(_WIN32) || defined(_WIN64)
    WCHAR wide[sizeof(s_offline_file)];
    const DWORD got = GetEnvironmentVariableW(L"SR_OFFLINE_FILE", wide,
                                              (DWORD)(sizeof(wide) / sizeof(wide[0])));
    if (got == 0u || got >= sizeof(wide) / sizeof(wide[0]) ||
        WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, -1, s_offline_file,
                            (int)sizeof(s_offline_file), NULL, NULL) <= 0) s_offline_file[0] = '\0';
#else
    const char *name = getenv("SR_OFFLINE_FILE");
    if (name && strlen(name) < sizeof(s_offline_file)) memcpy(s_offline_file, name, strlen(name) + 1u);
#endif
}

static bool offline_claim(void) {
    return __atomic_exchange_n(&s_offline_busy, 1, __ATOMIC_ACQUIRE) == 0;
}
static void offline_release(void) { __atomic_store_n(&s_offline_busy, 0, __ATOMIC_RELEASE); }
/* A look takes microseconds, so the few callers that must have the turn wait for it. */
static void offline_claim_wait(void) { while (!offline_claim()) { } }

/* With the turn claimed. */
static bool offline_look(void) {
    if (!s_offline_named) offline_read_environment();
    const bool on = offline_file_there() ||
                    (s_offline_keep && __atomic_load_n(&s_offline_answer, __ATOMIC_ACQUIRE) != 0);
    __atomic_store_n(&s_offline_answer, on ? 1 : 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_offline_next_ms, offline_clock_ms() + NK_OFFLINE_LOOK_MS, __ATOMIC_RELEASE);
    return on;
}

bool nk_offline(void) {
    if (__atomic_load_n(&s_offline_forced, __ATOMIC_ACQUIRE) != 0) return true;
    const uint64_t next = __atomic_load_n(&s_offline_next_ms, __ATOMIC_ACQUIRE);
    if (next != 0u && offline_clock_ms() < next)
        return __atomic_load_n(&s_offline_answer, __ATOMIC_ACQUIRE) != 0;
    if (next == 0u) offline_claim_wait();   /* there is no answer yet to take */
    else if (!offline_claim()) return __atomic_load_n(&s_offline_answer, __ATOMIC_ACQUIRE) != 0;
    const bool on = offline_look();
    offline_release();
    return on;
}

bool nk_offline_look_now(void) {
    offline_claim_wait();
    const bool on = offline_look();
    offline_release();
    return on;
}

bool nk_offline_use_file(const char *path) {
    const size_t length = path ? strlen(path) : 0u;
    const bool fits = length < sizeof(s_offline_file);
    offline_claim_wait();
    s_offline_named = 1;
    s_offline_keep = 0;
    if (fits && length) memcpy(s_offline_file, path, length + 1u);
    else s_offline_file[0] = '\0';
    (void)offline_look();
    offline_release();
    return fits;
}

const char *nk_offline_file(void) { return s_offline_file; }

void nk_offline_force_for_test(bool offline) {
    __atomic_store_n(&s_offline_forced, offline ? 1 : 0, __ATOMIC_RELEASE);
}
#endif
