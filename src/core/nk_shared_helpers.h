/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#ifndef NK_SHARED_HELPERS_H
#define NK_SHARED_HELPERS_H

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h> /* memcpy, memset: the SHA-256 below */
#if defined(_WIN32) || defined(_WIN64)
#include <io.h> /* _write: an event line in one write */
#endif

/* Shared file-open primitive also declared by nk_platform.h for platform callers. */
FILE *nk_fopen_utf8(const char *path, const char *mode);

/* POSIX file metadata (mtime/ctime in nanoseconds, size, device, inode). Lives in
 * nk_shared_helpers.c so callers avoid Darwin st_mtimespec vs POSIX st_mtim branches.
 * On Windows, returns false (Win32 callers use GetFileAttributesExW / Handle APIs). */
bool nk_shared_posix_stat_times_ns(const char *path, bool require_regular,
                                   uint64_t *out_size, uint64_t *out_mtime_ns,
                                   uint64_t *out_ctime_ns, uint64_t *out_dev,
                                   uint64_t *out_ino);

/* Whether `path` names a Windows device rather than a file or folder: the rule
 * nk_platform_path_is_device documents in nk_platform.h, which calls this on Win32. It lives
 * here so the readers linked without a platform layer (the disc reader in nk_iso.c, which the
 * runtime's PSP_ISO reader compiles in) refuse the same paths. POSIX: always false. */
bool nk_shared_path_is_device(const char *path);

/* Tell the open file from another at its path, and from itself after a change, across the library's check of a
 * disc image and the run that mounts it: 64 hex digits, a SHA-256 of the file's identity, its size and the times
 * of its last write and change. A path and a length alone survive an edit of the same size. False where the host
 * gives none of that. Here for the same readers as the rule above. */
bool nk_shared_file_stamp(FILE *file, char out[65]);

/* What nk_read_file_bounded and nk_read_stream_bounded report. */
typedef enum NkReadFileStatus {
    NK_READ_FILE_OK = 0,
    NK_READ_FILE_OPEN_FAILED,   /* the file cannot be opened (or no path or result was given) */
    NK_READ_FILE_READ_FAILED,   /* a read failed before the end of the file */
    NK_READ_FILE_TOO_LARGE,     /* the file holds more than max bytes */
    NK_READ_FILE_OUT_OF_MEMORY  /* the buffer cannot be allocated */
} NkReadFileStatus;

/* Reads the whole file at the UTF-8 path, at most max bytes, into a new buffer. On
 * NK_READ_FILE_OK *out_data holds *out_len bytes followed by a NUL (never NULL, even for an
 * empty file) and the caller frees it; on any other status *out_data is NULL and *out_len 0.
 * A file of exactly max bytes is read; one byte more is NK_READ_FILE_TOO_LARGE. The file's size,
 * when the stream can tell it, sizes the buffer once; otherwise the buffer grows as it reads,
 * never past max bytes. */
NkReadFileStatus nk_read_file_bounded(const char *path, size_t max, unsigned char **out_data,
                                      size_t *out_len);

/* nk_read_file_bounded's reader on a stream the caller opened (and closes), from its current
 * position. A NULL stream is NK_READ_FILE_OPEN_FAILED. */
NkReadFileStatus nk_read_stream_bounded(FILE *file, size_t max, unsigned char **out_data,
                                        size_t *out_len);

/* nk_utf8_char_len flags. */
enum {
    /* U+0080 to U+009F (the C1 controls, bytes C2 80 to C2 9F) count as ill-formed. */
    NK_UTF8_REJECT_C1 = 1u << 0
};

/* The length (1 to 4) of the well-formed UTF-8 character at s, which has len bytes left, or 0
 * when len is 0 or the bytes there are not one well-formed character (Unicode table 3-7: no
 * overlong form, no surrogate, nothing past U+10FFFF, no sequence cut off by len). Any byte below
 * 0x80, NUL included, is a character of length 1. It reads no byte at or past s + len. */
size_t nk_utf8_char_len(const unsigned char *s, size_t len, unsigned int flags);

/* The NUL-terminated UTF-8 `text` as UTF-16 units, without a terminator; *count says how many. A
 * character past U+FFFF becomes a surrogate pair. False, with *count 0, when the text is not
 * well-formed (nk_utf8_char_len) or needs more than `capacity` units; strlen(text) units always
 * hold it. With surrogate_pairs a character past U+FFFF may also stand as two surrogates of three
 * bytes each, as Java's Modified UTF-8 writes it (#5130); one surrogate alone stays ill-formed. */
bool nk_utf8_to_utf16(const char *text, bool surrogate_pairs, uint16_t *out, size_t capacity,
                      size_t *count);

/* `count` UTF-16 units as NUL-terminated UTF-8. False, with out empty, for a surrogate without its
 * other half, for a NUL among the units, which would cut the text short, or when it does not fit
 * `capacity` bytes; three bytes for each unit and one more always hold it. */
bool nk_utf16_to_utf8(const uint16_t *units, size_t count, char *out, size_t capacity);

typedef enum NkSharedPathJoinMode {
    NK_SHARED_PATH_JOIN_ALWAYS,
    NK_SHARED_PATH_JOIN_IF_LEFT_NEEDS_SEPARATOR,
    NK_SHARED_PATH_JOIN_IF_BOTH_NONEMPTY
} NkSharedPathJoinMode;

enum {
    NK_SHARED_PATH_TRIM_LEFT_SEPARATORS = 1u << 0,
    NK_SHARED_PATH_NORMALIZE_FORWARD_SLASHES = 1u << 1,
    NK_SHARED_PATH_NORMALIZE_BOTH_SLASHES = 1u << 2,
    NK_SHARED_PATH_REJECT_ABSOLUTE_RIGHT = 1u << 3,
    NK_SHARED_PATH_REQUIRE_FIT = 1u << 4,
    NK_SHARED_PATH_REQUIRE_POSITIVE_LENGTH = 1u << 5
};

/* On ordinary overflow, like snprintf, writes a truncated NUL-terminated prefix.
 * REQUIRE_FIT leaves out untouched when the result does not fit. */
bool nk_shared_path_join(char *out, size_t out_capacity,
                         const char *left, const char *right, char separator,
                         NkSharedPathJoinMode mode, unsigned int flags);

/* Allocates the complete joined path, checking size arithmetic before allocation. */
char *nk_shared_path_join_alloc(const char *left, const char *right, char separator,
                                NkSharedPathJoinMode mode, unsigned int flags);

typedef enum NkSharedTextCopyMode {
    NK_SHARED_TEXT_COPY_TRUNCATE,
    NK_SHARED_TEXT_COPY_REQUIRE_FIT
} NkSharedTextCopyMode;

/* Truncating copies preserve strncpy padding; strict copies leave out untouched on failure. */
bool nk_shared_text_copy(char *out, size_t out_capacity, const char *text,
                         NkSharedTextCopyMode mode);

void nk_shared_format_size(char *out, size_t out_capacity, uint64_t bytes);

/* A complete diagnostic with a host-owned prefix and possibly guest-supplied
 * fields. Only the first line can start with the diagnostic's own prefix. */
#if defined(__MINGW_PRINTF_FORMAT)
__attribute__((format(__MINGW_PRINTF_FORMAT, 1, 2)))
#elif defined(__GNUC__)
__attribute__((format(printf, 1, 2)))
#endif
static inline void nk_guest_log(const char *format, ...) {
    char local[1024];
    char *text = local;
    va_list args;
    va_start(args, format);
    int n = vsnprintf(local, sizeof(local), format, args);
    va_end(args);
    if (n < 0) return;
    if ((size_t)n >= sizeof(local)) {
        text = (char *)malloc((size_t)n + 1u);
        if (text) {
            va_start(args, format);
            vsnprintf(text, (size_t)n + 1u, format, args);
            va_end(args);
        } else {
            text = local;  /* Still report the part that fit. */
        }
    }

    const char *p = text;
    do {
        const char *prefix = p == text ? "" : "GAMELOG: ";
        size_t length = strcspn(p, "\r\n");
        /* Leave room for the prefix and LF in the Android log pump's
         * 1023-byte payload. It would otherwise start a new line of its own. */
        size_t available = 1023u - strlen(prefix) - 1u;
        if (length > available) length = available;
        fprintf(stderr, "%s%.*s\n", prefix, (int)length, p);
        p += length;
        if (*p == '\r') ++p;
        if (*p == '\n') ++p;
    } while (*p);
    if (text != local) free(text);
}

/* The bounded-output launch capability (#3750), version 1. A launcher that reads the game's
 * stdout and stderr through a pipe and keeps the file itself sets SR_OUTPUT_RELAY to this
 * value; a runtime that knows the capability then writes every boot event to stderr only, so
 * each one reaches the launcher in order with the rest of its output, and never appends to
 * SR_BOOT_EVENT_FILE itself. The launcher asks a package's executable whether it holds this
 * text (nk_launch_runtime_relays_output) and lets one that does not write the file itself. A later,
 * incompatible version of the hand-off gets a new value. */
#define NK_OUTPUT_RELAY_ENV "SR_OUTPUT_RELAY"
#define NK_OUTPUT_RELAY_VERSION "nakagawa-output-relay-1"

/* True when the launcher relays this process's output (SR_OUTPUT_RELAY holds this version). */
bool nk_shared_output_relayed(void);

/* True for a mark in a run's log: a line that starts with "SR_MARK:" (the pause menu's "Mark a
 * problem") or "SR_MARK ". A mark only quotes, so it is no event, even when its text names one. */
bool nk_run_log_line_is_mark(const char *line);

/* Called first in the runtime's main, before it starts a thread. When the output is relayed,
 * a POSIX host ignores SIGPIPE from then on, for the rest of the process's life; nothing
 * restores it. The game then outlives its launcher as it did when it wrote the file itself
 * (#2744): a write to the pipe after the launcher has stopped reading it (the launcher ended,
 * or its final read gave up on a process that still holds the pipe) fails with EPIPE, which
 * the stream records, and that output, which has no reader, is lost. A program the runtime
 * starts with exec inherits the ignored disposition (the recorder's encoder, whose stderr is
 * the same pipe, goes on the same way); the nk_platform spawns reset it to the default for
 * their children. Nothing on Windows, where such a write fails with ERROR_NO_DATA and no
 * signal exists, nor when the output is not relayed. */
void nk_shared_output_relay_prepare(void);

/* Keep the relay check and line writer here for runtime selftests that link the
 * semantic stop writers without nk_shared_helpers.c. */
static inline bool nk_shared_output_relayed_env(void) {
    const char *value = getenv(NK_OUTPUT_RELAY_ENV);
    return value && strcmp(value, NK_OUTPUT_RELAY_VERSION) == 0;
}

/* The longest event line, its line end not counted, and the buffer that holds one: a line end
 * before it, the text, its line end and a terminator. */
#define NK_EVENT_LINE_MAX 1023u
#define NK_EVENT_LINE_BUFFER_BYTES (NK_EVENT_LINE_MAX + 3u)
/* How much of a refused event's text its replacement line quotes. */
#define NK_EVENT_LINE_HEAD_BYTES 96u

/* One whole event line in out, ready for one write (#4253): with fresh_line a line end first, so
 * the event starts a line of its own after output that did not end one; then the text, " t_ns="
 * and the timestamp when it is not 0, and the line end. Returns its length, or 0 when out is
 * smaller than NK_EVENT_LINE_BUFFER_BYTES. An event over NK_EVENT_LINE_MAX is never cut in
 * silence: the line is then
 *   BOOT_EVENT phase=event_not_written reason=too_long bytes=<n> limit=1023 event=<its start>
 * (reason=format when the text cannot be formatted at all). */
static inline size_t nk_shared_event_line_format(
    char *out, size_t out_capacity, bool fresh_line,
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

/* One line, one write. What the stream still holds goes out first, so a buffered stream has
   room for the whole line and its flush is one write too. The Windows C runtime sends the last
   byte of an odd length, here the line end, on its own when the stream is unbuffered, and another
   thread's output could land before it: there the line goes to the stream's descriptor, under the
   stream's lock. A closed stream has no descriptor. */
static inline void nk_shared_event_line_put(FILE *stream, const char *line, size_t length) {
#if defined(_WIN32) || defined(_WIN64)
    _lock_file(stream);
    (void)fflush(stream);
    if (_fileno(stream) >= 0) (void)_write(_fileno(stream), line, (unsigned)length);
    _unlock_file(stream);
#else
    (void)fflush(stream);
    (void)fwrite(line, 1u, length, stream);
    (void)fflush(stream);
#endif
}

static inline void nk_shared_event_write(FILE *stream, bool fresh_line, const char *format, ...) {
    char line[NK_EVENT_LINE_BUFFER_BYTES];
    va_list args;
    va_start(args, format);
    size_t length = nk_shared_event_line_format(line, sizeof(line), fresh_line, 0, format, args);
    va_end(args);
    if (length) nk_shared_event_line_put(stream, line, length);
}

static inline void nk_shared_relayed_stop(const char *boundary, unsigned issue) {
    if (issue)
        nk_shared_event_write(stderr, true,
            "BOOT_EVENT phase=stop reason=semantic-boundary boundary=%s issue=%u", boundary, issue);
    else
        nk_shared_event_write(stderr, true,
            "BOOT_EVENT phase=stop reason=semantic-boundary boundary=%s", boundary);
}

/* Writes the formatted line to stderr_stream and, when SR_BOOT_EVENT_FILE names a file and the
 * output is not relayed, also appends it to that file, each in one write, so no other thread's
 * output can land inside it. Relayed, the stderr line is the record (the launcher writes the
 * file). The caller supplies one timestamp for both records. */
void nk_shared_boot_event_vwrite(FILE *stderr_stream, uint64_t timestamp_ns,
                                 const char *format,
                                 va_list args);

/* The generated main image reports its verified timing inputs after startup registration. */
void nk_shared_timing_run_observed(bool timing, const char *disc_id, const char *disc_version,
                                   const char *executable_sha256, const char *declaration_id,
                                   const char *declaration_sha256, const char *symbol_map_sha256);

/* Formats the player's process/sequence-specific event pathname. Failure clears out. */
int nk_shared_boot_event_format_path(char *out, size_t out_capacity,
                                    const char *cache_dir, char separator,
                                    unsigned long process_id, unsigned int sequence);

/* How a game's picture is drawn, as the runtime set it up (#2151): which presenter shows it,
 * whether the Vulkan GE renderer draws it, and the slower path taken, if any. The runtime
 * reports it once as a boot event,
 *   BOOT_EVENT phase=render_path presenter=<vulkan|gdi> ge=<gpu|software> fallback=<name>
 * with an optional missing_features=<comma-separated names> field. Older players ignore
 * that field; the fallback names stay unchanged. Both sides use the names below. */
typedef enum NkRenderFallback {
    NK_RENDER_FALLBACK_NONE,           /* what was asked for is what draws */
    NK_RENDER_FALLBACK_GDI_PRESENTER,  /* Vulkan did not start: the Windows GDI window shows a
                                          software-drawn picture */
    NK_RENDER_FALLBACK_SOFTWARE_GE,    /* the GPU GE renderer did not start: the Vulkan window
                                          shows a software-drawn picture */
    NK_RENDER_FALLBACK_VULKAN_CPU,     /* the selected Vulkan device uses the CPU */
    NK_RENDER_FALLBACK_COUNT
} NkRenderFallback;

/* Optional Vulkan capabilities requested by this run but unavailable on its device. One bit
 * per value, independent of the startup fallback (a CPU device may also lack features).
 * Extension names are reported when the extension is absent; its unqueried feature bits are
 * not guessed. The anisotropy limit means the requested level, not the feature, is missing. */
typedef enum NkRenderFeature {
    NK_RENDER_FEATURE_SAMPLER_ANISOTROPY,
    NK_RENDER_FEATURE_ANISOTROPY_LEVEL,
    NK_RENDER_FEATURE_FLOAT_CONTROLS,
    NK_RENDER_FEATURE_DENORM_PRESERVE_F32,
    NK_RENDER_FEATURE_INTERLOCK,
    NK_RENDER_FEATURE_PIXEL_INTERLOCK,
    NK_RENDER_FEATURE_FRAGMENT_STORES_ATOMICS,
    NK_RENDER_FEATURE_RGBA8_STORAGE,
    NK_RENDER_FEATURE_COUNT
} NkRenderFeature;

typedef struct NkRenderPath {
    bool vulkan;                /* the SDL3/Vulkan presenter shows the picture (else GDI) */
    bool gpu_ge;                /* the GPU GE renderer draws it (else the software GE) */
    NkRenderFallback fallback;
    uint32_t missing_features;   /* one bit per NkRenderFeature; zero in a legacy record */
} NkRenderPath;

/* The path from what the runtime asked for and what started. A presenter or renderer that was
 * not asked for (SR_VIDEO=gdi, SR_GPU_GE unset) is no fallback. A running Vulkan
 * CPU device takes precedence over a software GE fallback. */
NkRenderPath nk_render_path_from_init(bool vulkan_asked, bool vulkan_started,
                                      bool gpu_ge_asked, bool gpu_ge_started, bool vulkan_cpu);

/* The fallback's name in the event, or NULL when out of range. */
const char *nk_render_fallback_name(NkRenderFallback fallback);

/* Stable wire names, not user-facing text. Unknown values have no name. */
const char *nk_render_feature_name(NkRenderFeature feature);
/* Comma-separated names, or "none". Returns the length, or 0 with out cleared for unknown
 * bits or insufficient space. */
int nk_render_features_format(uint32_t features, char *out, size_t out_capacity);

/* Formats the event's text (without "t_ns"); returns its length, or 0 with out cleared when it
 * does not fit. */
int nk_render_path_event_format(const NkRenderPath *path, char *out, size_t out_capacity);

/* Reads a line the runtime wrote with nk_render_path_event_format (a trailing " t_ns=" and line
 * end are allowed). False, with out untouched, for another line, an unknown base value or a
 * malformed feature list. An absent list means zero; unknown feature names are ignored so a
 * newer runtime does not hide a known fallback or known missing feature from this player. */
bool nk_render_path_event_parse(const char *line, NkRenderPath *out);
/* A requested FSR 1 pass could not start or process a frame. A supported pass
 * idle for an equal-size frame has no refusal. UNKNOWN is a reason from another
 * runtime build that we can read as a refusal but never write. */
typedef enum {
    NK_FSR1_REFUSAL_NONE = 0,
    NK_FSR1_REFUSAL_QUEUE_NO_COMPUTE,
    NK_FSR1_REFUSAL_STARTUP,
    NK_FSR1_REFUSAL_IMAGE_LIMIT,
    NK_FSR1_REFUSAL_IMAGE_ALLOCATION,
    NK_FSR1_REFUSAL_UNKNOWN,
} NkFsr1Refusal;

const char *nk_fsr1_refusal_event(NkFsr1Refusal reason);
NkFsr1Refusal nk_fsr1_refusal_event_parse(const char *line);

/* Full 32-bit colour was requested but the renderer kept native colour.
 * Stable wire reasons; the saved preset is not an effective device setting. UNKNOWN is a
 * twin_refused line whose reason this build does not know (a runtime from another build):
 * parsed so the refusal still shows, never written. */
typedef enum {
    NK_TWIN_REFUSAL_NONE = 0,
    NK_TWIN_REFUSAL_FORMAT_BLIT,
    NK_TWIN_REFUSAL_STARTUP,
    NK_TWIN_REFUSAL_ALLOCATION,
    NK_TWIN_REFUSAL_UNKNOWN,
} NkTwinRefusal;

const char *nk_twin_refusal_event(NkTwinRefusal reason);
NkTwinRefusal nk_twin_refusal_event_parse(const char *line);

/* An optional display part the session asked for: whether this display and graphics driver can do
 * it. The runtime writes one line per part it was asked for, once the window is up:
 *   BOOT_EVENT phase=display_option option=<name> state=on|unavailable
 * and the player keeps the answer for the part's row until a later session gives another. */
typedef enum NkDisplayOption {
    NK_DISPLAY_OPTION_LOW_LATENCY = 0,   /* SR_LOW_LATENCY (#2299) */
    NK_DISPLAY_OPTION_HDR,               /* SR_HDR (#2298) */
    NK_DISPLAY_OPTION_COUNT
} NkDisplayOption;
const char *nk_display_option_event(NkDisplayOption option, bool available);
/* 1 for "on", 0 for "unavailable", with the part in *option; -1 for any other line. */
int nk_display_option_event_parse(const char *line, NkDisplayOption *option);

/* A save directory the runtime's save recovery refused (#4584): it kept every file but cannot
 * use the directory, so every later load and save of it fails until it is repaired. The runtime
 * writes one line when a directory is first refused in a run, and one when a later recovery of
 * that directory in the same run succeeds:
 *   BOOT_EVENT phase=savedata_recovery_refused save=<name> refused=<count>
 *   BOOT_EVENT phase=savedata_recovered save=<name> refused=<count>
 * <name> is the save's own folder under PSP/SAVEDATA (the game's gameName and saveName), never a
 * host path, as one token: a byte outside printable ASCII, a space, '%', '=', '/' or '\' is
 * written as %XX (two upper-case hex digits), so two folders never share a token and the parser
 * gets the folder's own name back. <count> is how many save folders the run holds refused once
 * this event has happened; a folder the runtime had no memory left to keep is counted at each of
 * its refusals and never named as recovered (savedata.c), so the count can be too high, never too
 * low. After the run the player's notice names up to four of the saves still refused at its end
 * and says how many more there are. */
#define NK_SAVEDATA_EVENT_NAME_MAX 64u  /* a folder name, its NUL included */
#define NK_SAVEDATA_EVENT_LINE_MAX 320u /* a whole line, its NUL included */
typedef enum {
    NK_SAVEDATA_EVENT_NONE = 0,
    NK_SAVEDATA_EVENT_REFUSED,
    NK_SAVEDATA_EVENT_RECOVERED,
} NkSavedataEvent;

/* The line for kind, name and refused, without a newline, in out; its length, or 0 (out empty)
 * when kind is NONE, name is empty or not shorter than NK_SAVEDATA_EVENT_NAME_MAX, or out is too
 * small. */
size_t nk_savedata_event_format(NkSavedataEvent kind, const char *name, unsigned long refused,
                                char *out, size_t out_size);
/* The kind of a savedata event line, with its folder's own name in name and its count in
 * *refused (NONE, name empty and *refused 0, for any other line, or for a token that is empty,
 * badly encoded or whose name does not fit name_size, or a line with no count). */
NkSavedataEvent nk_savedata_event_parse(const char *line, char *name, size_t name_size,
                                        unsigned long *refused);


/* Local play's room (#4747): the runtime writes the first line when the room it hosts opens and
 * the second when it closes, so the player says "this device hosts the room" only while it does.
 * A line may carry the " t_ns=<digits>" suffix nk_shared_boot_event_vwrite adds. */
#define NK_LOCAL_PLAY_ROOM_OPEN_EVENT "BOOT_EVENT phase=local_play_room state=open"
#define NK_LOCAL_PLAY_ROOM_CLOSED_EVENT "BOOT_EVENT phase=local_play_room state=closed"
/* 1 for the open line, 0 for the closed line, -1 for any other line. */
int nk_local_play_room_event_parse(const char *line);
/* The message over the game when the room refuses this console because another player in it has the
 * same console ID (#5896). It has the toast's one line and two lines (ACE_UI_HOST_TOAST_LINES); a longer
 * text is cut, so ace-ui-selftest checks that every word of these shows. */
#define NK_LOCAL_PLAY_SAME_ID_HEAD "Another player has your console ID"
#define NK_LOCAL_PLAY_SAME_ID_TEXT \
    "Quit, then Settings > Online and developer > Online play > New console ID"

/* The render scales the player can pick, in order: 1x to 4x, and on a computer 8x for a 4K screen (3840 x 2176,
 * #6385). The renderer itself runs at every whole scale up to NK_RENDER_SCALE_MAX (ge_gpu.h,
 * GEGPU_RENDER_SCALE_MAX). */
#define NK_RENDER_SCALE_MAX 8
#ifdef __ANDROID__
#define NK_RENDER_SCALE_CHOICES {1, 2, 3, 4}
#define NK_RENDER_SCALE_CHOICE_COUNT 4
#else
#define NK_RENDER_SCALE_CHOICES {1, 2, 3, 4, NK_RENDER_SCALE_MAX}
#define NK_RENDER_SCALE_CHOICE_COUNT 5
#endif
/* The place of `scale` among them, or -1 for a scale the player cannot pick. */
int nk_render_scale_choice(int scale);

/* The render scale picked in the game's pause menu (#3391): the runtime writes this line once the
 * renderer runs at it, and the player keeps the last one for the game (its title_play entry).
 *   BOOT_EVENT phase=render_scale scale=<1, 2, 3, 4 or 8>
 * A line may carry the " t_ns=<digits>" suffix nk_shared_boot_event_vwrite adds. */
#define NK_RENDER_SCALE_EVENT_LINE_MAX 64u
/* The line for `scale`, without a newline, in out; its length, or 0 (out empty) for a scale the player
 * cannot pick or an out that is too small. */
size_t nk_render_scale_event_format(int scale, char *out, size_t out_size);
/* The scale of such a line, or 0 for any other line. */
int nk_render_scale_event_parse(const char *line);

/* What the GPU GE renderer, while it runs, hands to the software renderer instead of drawing it
 * (#2151), in the order of ge_gpu.h's GEGPU_FALLBACK_* reasons (ge_gpu.h checks that they
 * agree). When one of them costs enough for long enough (the rule below), the runtime reports
 * it once per run as
 *   BOOT_EVENT phase=render_fallback reason=<name> frames=<n> sw_prims=<n> gpu_prims=<n>
 *              readbacks=<n> share_pm=<n>
 * (one line): the presents the rule watched, the reason's software primitives, the primitives the
 * GPU drew, the reason's synchronous readbacks, and its share of all primitives in per mille. */
typedef enum NkRenderEffect {
    NK_RENDER_EFFECT_STENCIL,      /* stencil tests and operations the GPU path cannot match */
    NK_RENDER_EFFECT_COLOR_TEST,   /* colour tests on a colour the shader computes inexactly */
    NK_RENDER_EFFECT_LOGIC_OP,     /* logic operations */
    NK_RENDER_EFFECT_WRITE_MASK,   /* partial colour write masks */
    NK_RENDER_EFFECT_RAM_FB,       /* drawing into a frame buffer in main memory */
    NK_RENDER_EFFECT_WIDE_STRIDE,  /* frame buffers wider than 512 pixels */
    NK_RENDER_EFFECT_MIPS,         /* mipmap levels no Vulkan texture holds */
    NK_RENDER_EFFECT_LINE,         /* lines the GPU path does not draw */
    NK_RENDER_EFFECT_POINT,        /* points the GPU path does not draw */
    NK_RENDER_EFFECT_TEXTURE,      /* texture reads the GPU path does not make */
    NK_RENDER_EFFECT_COUNT
} NkRenderEffect;

typedef struct NkRenderFallbackEvent {
    NkRenderEffect reason;
    uint32_t frames;
    uint64_t sw_prims;
    uint64_t gpu_prims;
    uint64_t readbacks;
    uint32_t share_pm;
} NkRenderFallbackEvent;

/* The reason's name in the event ("stencil", "color_test", ...); NULL when out of range. */
const char *nk_render_effect_name(NkRenderEffect effect);

/* Formats the event's text (without "t_ns"); returns its length, or 0 with out cleared when the
 * reason is out of range or the text does not fit. */
int nk_render_fallback_event_format(const NkRenderFallbackEvent *event, char *out,
                                    size_t out_capacity);

/* Reads a line the runtime wrote with nk_render_fallback_event_format (a trailing " t_ns=" and
 * line end are allowed). False, with out untouched, for any other line, an unknown reason, or a
 * missing or malformed number. */
bool nk_render_fallback_event_parse(const char *line, NkRenderFallbackEvent *out);

/* The cumulative counts a GPU renderer keeps of what it hands to the software renderer
 * (gegpu_fallback_counts in src/rt/gpu_sdl3vk/ge_gpu.c fills one): ready while that renderer
 * runs, the primitives it drew itself (wrapping at 2^32), and by effect the primitives it handed
 * over and the synchronous readbacks those took. */
typedef struct NkRenderFallbackCounts {
    int ready;
    uint32_t gpu_prims;
    uint64_t sw_prims[NK_RENDER_EFFECT_COUNT];
    uint64_t readbacks[NK_RENDER_EFFECT_COUNT];
} NkRenderFallbackCounts;

/* When an effect is reported: tumbling windows of NK_RENDER_FALLBACK_WINDOW_FRAMES accepted
 * presents. An effect is over the rule in a window when its estimated cost there, its readbacks
 * times NK_RENDER_FALLBACK_READBACK_US plus its software primitives times NK_RENDER_FALLBACK_PRIM_US,
 * reaches NK_RENDER_FALLBACK_BUDGET_US (nk_render_fallback_cost_us). The budget is per effect:
 * costs of different effects do not add up, so each report names an effect that costs the budget
 * on its own. Over the rule in NK_RENDER_FALLBACK_WINDOWS windows in a row, an effect is reported
 * once per run. Each value is measured, derived (with its arithmetic) or chosen, as
 * src/rt/gpu_sdl3vk/README.md ("Software fallback report") sets out. */
#define NK_RENDER_FALLBACK_WINDOW_FRAMES 120u /* chosen: 2 s at 60 presents a second */
#define NK_RENDER_FALLBACK_WINDOWS 3u         /* chosen: at least 6 s in a row */
#define NK_RENDER_FALLBACK_BUDGET_US 96000u   /* chosen: 0.8 ms a present x 120 presents */
#define NK_RENDER_FALLBACK_READBACK_US 3200u  /* chosen in the derived 1,800-3,500 us */
#define NK_RENDER_FALLBACK_PRIM_US 24u        /* chosen in the derived 22-28 us */
/* Derived: one kind alone at the budget, 96,000 / 3,200 = 30 readbacks and 96,000 / 24 = 4,000
 * software primitives a window. */
#define NK_RENDER_FALLBACK_READBACKS (NK_RENDER_FALLBACK_BUDGET_US / NK_RENDER_FALLBACK_READBACK_US)
#define NK_RENDER_FALLBACK_MIN_PRIMS (NK_RENDER_FALLBACK_BUDGET_US / NK_RENDER_FALLBACK_PRIM_US)

/* An effect's estimated cost in a window, in microseconds: readbacks x NK_RENDER_FALLBACK_READBACK_US
 * + software primitives x NK_RENDER_FALLBACK_PRIM_US, UINT64_MAX when that does not fit. */
uint64_t nk_render_fallback_cost_us(uint64_t sw_prims, uint64_t readbacks);

/* One accepted present's share of the counts. */
typedef struct NkRenderFallbackDelta {
    uint32_t gpu_prims;
    uint64_t sw_prims[NK_RENDER_EFFECT_COUNT];
    uint64_t readbacks[NK_RENDER_EFFECT_COUNT];
} NkRenderFallbackDelta;

/* The windows over the cumulative counts; all zero to start. */
typedef struct NkRenderFallbackWindow {
    int primed;                                     /* `last` holds a sample */
    NkRenderFallbackCounts last;
    uint32_t frames;                                /* accepted presents in this window */
    uint64_t gpu, sw[NK_RENDER_EFFECT_COUNT], rb[NK_RENDER_EFFECT_COUNT];
    uint32_t streak[NK_RENDER_EFFECT_COUNT];        /* windows in a row over the rule */
    /* Those windows' sums, for the event. */
    uint64_t span_gpu[NK_RENDER_EFFECT_COUNT], span_all_sw[NK_RENDER_EFFECT_COUNT];
    uint64_t span_sw[NK_RENDER_EFFECT_COUNT], span_rb[NK_RENDER_EFFECT_COUNT];
    uint16_t reported;                              /* 1 << effect: already reported */
} NkRenderFallbackWindow;

/* One accepted present, with the counts read after it. Fills `delta` (when not NULL) with its
 * share, zero when the counts are not ready or started over (either restarts the window), and
 * returns the effects that crossed the rule now (1 << effect), each once per run. */
uint16_t nk_render_fallback_window_step(NkRenderFallbackWindow *window,
                                        const NkRenderFallbackCounts *now,
                                        NkRenderFallbackDelta *delta);

/* The event for an effect nk_render_fallback_window_step just returned: the presents of the
 * windows in a row that crossed (always NK_RENDER_FALLBACK_WINDOWS x
 * NK_RENDER_FALLBACK_WINDOW_FRAMES under this rule; written out so a reader needs no
 * constants), the effect's software primitives, the primitives the GPU drew, its readbacks,
 * and its share of all primitives in per mille (reported, not part of the rule). */
NkRenderFallbackEvent nk_render_fallback_window_event(const NkRenderFallbackWindow *window,
                                                      NkRenderEffect effect);

/* Small byte and text helpers that several core and player files share. They are static inline,
 * like the SHA-256 below, so a file that includes this header needs no change to its link line. */

/* The value (0 to 15) of one hexadecimal digit, either case, or -1 for any other character. */
static inline int nk_hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Writes count bytes as 2 * count lowercase hexadecimal digits and a NUL, so out needs room for
 * 2 * count + 1 characters (a lone NUL when count is 0). */
static inline void nk_hex_encode(const uint8_t *bytes, size_t count, char *out) {
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < count; i++) {
        out[i * 2u] = hex[bytes[i] >> 4];
        out[i * 2u + 1u] = hex[bytes[i] & 0x0Fu];
    }
    out[count * 2u] = '\0';
}

/* ASCII-only case folding and comparison. strcasecmp is POSIX and _stricmp Win32 (and under
 * -std=c99 on Linux strcasecmp is not declared at all), and both are locale-sensitive: in a
 * Turkish locale 'I' and 'i' do not fold onto each other. These fold 'A' to 'Z' only
 * and compare every other byte as it is, so they give the same answer on every host. */
static inline int nk_ascii_lower(int c) {
    return (c >= 'A' && c <= 'Z') ? c + ('a' - 'A') : c;
}

/* Like strcasecmp with ASCII folding: below zero, zero or above zero as a sorts before, equal to
 * or after b, comparing bytes as unsigned char. Two NULLs are equal; a NULL sorts before any
 * string. */
static inline int nk_ascii_casecmp(const char *a, const char *b) {
    if (!a || !b) return a == b ? 0 : (a ? 1 : -1);
    while (*a && *b) {
        int ca = nk_ascii_lower((unsigned char)*a);
        int cb = nk_ascii_lower((unsigned char)*b);
        if (ca != cb) return ca - cb;
        a++;
        b++;
    }
    return nk_ascii_lower((unsigned char)*a) - nk_ascii_lower((unsigned char)*b);
}

/* Little-endian loads from any byte address (no alignment needed). */
static inline uint16_t nk_read_le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t nk_read_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/* SHA-256 (FIPS 180-4), the one implementation the player and the runtime share: the disc,
 * package and profile identities (nk_iso.c, nk_title_manifest.c, nk_pbp_homebrew.c), the
 * imported font identities (nk_font.c), and the runtime's table, save-state, checkpoint,
 * enhancement and texture digests (src/rt/vfpu_tables.c: sr_vfpu_sha256 and
 * sr_vfpu_hmac_sha256 call it). It is defined here, static inline, rather than in
 * nk_shared_helpers.c, because src/rt/vfpu_tables.c is linked without nk_shared_helpers.c by
 * many self-test recipes and hosted CI steps; any file that includes this header gets the
 * same code. Keep it the only copy: the known
 * answers in tests/native/test_shared_helpers.c (the core side) and
 * tests/native/vfpu_tables_selftest.c (the runtime side) run through it. */
typedef struct {
    uint32_t state[8];
    uint64_t bit_count;
    uint8_t block[64];
    size_t block_len;
} NkSha256;

static inline uint32_t nk_sha256_rotr(uint32_t value, unsigned int amount) {
    return (value >> amount) | (value << (32u - amount));
}

static inline void nk_sha256_transform(NkSha256 *ctx, const uint8_t block[64]) {
    static const uint32_t k[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
        0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
        0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
        0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
        0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
        0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
        0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
        0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
        0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
    };
    uint32_t words[64];
    for (size_t i = 0; i < 16; i++) {
        words[i] = ((uint32_t)block[i * 4] << 24) |
                   ((uint32_t)block[i * 4 + 1] << 16) |
                   ((uint32_t)block[i * 4 + 2] << 8) |
                   (uint32_t)block[i * 4 + 3];
    }
    for (size_t i = 16; i < 64; i++) {
        uint32_t s0 = nk_sha256_rotr(words[i - 15], 7) ^
                      nk_sha256_rotr(words[i - 15], 18) ^ (words[i - 15] >> 3);
        uint32_t s1 = nk_sha256_rotr(words[i - 2], 17) ^
                      nk_sha256_rotr(words[i - 2], 19) ^ (words[i - 2] >> 10);
        words[i] = words[i - 16] + s0 + words[i - 7] + s1;
    }

    uint32_t a = ctx->state[0], b = ctx->state[1], c = ctx->state[2], d = ctx->state[3];
    uint32_t e = ctx->state[4], f = ctx->state[5], g = ctx->state[6], h = ctx->state[7];
    for (size_t i = 0; i < 64; i++) {
        uint32_t sum1 = nk_sha256_rotr(e, 6) ^ nk_sha256_rotr(e, 11) ^ nk_sha256_rotr(e, 25);
        uint32_t choose = (e & f) ^ (~e & g);
        uint32_t t1 = h + sum1 + choose + k[i] + words[i];
        uint32_t sum0 = nk_sha256_rotr(a, 2) ^ nk_sha256_rotr(a, 13) ^ nk_sha256_rotr(a, 22);
        uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = sum0 + majority;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    ctx->state[0] += a; ctx->state[1] += b; ctx->state[2] += c; ctx->state[3] += d;
    ctx->state[4] += e; ctx->state[5] += f; ctx->state[6] += g; ctx->state[7] += h;
}

static inline void nk_sha256_init(NkSha256 *ctx) {
    static const uint32_t initial[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    };
    memcpy(ctx->state, initial, sizeof(initial));
    ctx->bit_count = 0;
    ctx->block_len = 0;
}

/* Whole 64-byte blocks are hashed where they lie in `data`; only a partial block at either
 * end is copied into ctx->block. */
static inline void nk_sha256_update(NkSha256 *ctx, const uint8_t *data, size_t len) {
    ctx->bit_count += (uint64_t)len * 8u;
    if (len == 0) return;
    if (ctx->block_len > 0) {
        size_t room = sizeof(ctx->block) - ctx->block_len;
        size_t take = len < room ? len : room;
        memcpy(ctx->block + ctx->block_len, data, take);
        ctx->block_len += take;
        data += take;
        len -= take;
        if (ctx->block_len < sizeof(ctx->block)) return;
        nk_sha256_transform(ctx, ctx->block);
        ctx->block_len = 0;
    }
    while (len >= sizeof(ctx->block)) {
        nk_sha256_transform(ctx, data);
        data += sizeof(ctx->block);
        len -= sizeof(ctx->block);
    }
    if (len > 0) {
        memcpy(ctx->block, data, len);
        ctx->block_len = len;
    }
}

static inline void nk_sha256_finish(NkSha256 *ctx, uint8_t digest[32]) {
    uint64_t bits = ctx->bit_count;
    /* nk_sha256_update leaves less than a whole block here. GCC 14 can't see that at -O3 and warns
     * of a write past the block (-Warray-bounds), so the limit is written out. */
    size_t used = ctx->block_len % sizeof(ctx->block);
    ctx->block[used++] = 0x80;
    if (used > 56) {
        memset(ctx->block + used, 0, sizeof(ctx->block) - used);
        nk_sha256_transform(ctx, ctx->block);
        used = 0;
    }
    memset(ctx->block + used, 0, 56 - used);
    for (size_t i = 0; i < 8; i++) {
        ctx->block[63 - i] = (uint8_t)(bits >> (i * 8));
    }
    nk_sha256_transform(ctx, ctx->block);
    for (size_t i = 0; i < 8; i++) {
        digest[i * 4] = (uint8_t)(ctx->state[i] >> 24);
        digest[i * 4 + 1] = (uint8_t)(ctx->state[i] >> 16);
        digest[i * 4 + 2] = (uint8_t)(ctx->state[i] >> 8);
        digest[i * 4 + 3] = (uint8_t)ctx->state[i];
    }
}

/* Go offline (#4959): the one check in front of every connection this project makes. While it is
   true, nothing connects, listens or sends, whatever the online features' own settings say. Each
   place that opens a connection calls nk_offline() itself, in the same function, before it does
   (tools/test_prereq_fetcher.py, TestGoOffline, fails for one that does not).

   The switch is a file beside the launcher's settings.json: it is on while the file is there. Every
   launcher and every game asks for the file itself, at most every NK_OFFLINE_LOOK_MS, so a second
   launcher, a game that another launcher started and a damaged settings.json all find the same
   answer. A name that can't be looked up counts as there. Any thread may call these.

   A launcher names the file with nk_offline_use_file and follows it both ways. A process that did
   not, such as a game, takes the name from SR_OFFLINE_FILE, and once it has seen the file it stays
   offline until it ends. With no name it is never offline. */
#define NK_OFFLINE_LOOK_MS 250u
#define NK_OFFLINE_FILE_MAX 4096u   /* with its end */
bool nk_offline(void);
/* The file of this launcher, looked for at once; NULL or "" for none. False when the name is too
   long, and then there is none. */
bool nk_offline_use_file(const char *path);
/* The file in use, for the environment of a child; "" for none. Valid until the next use_file. */
const char *nk_offline_file(void);
/* Looks now, however short ago the last look was: this process just changed the file. */
bool nk_offline_look_now(void);
/* true: offline, whatever the file says. false: the file decides again. */
void nk_offline_force_for_test(bool offline);

#endif
