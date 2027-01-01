/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

#include "setup_staging.h"
#include "../ui/nk_ui_text.h"

#include "nk_disc_expand.h"
#include "nk_iso.h"
#include "nk_library.h"
#include "nk_json.h"
#include "nk_platform.h"
#include "nk_shared_helpers.h"
#include "nk_xb.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_MSC_VER)
#include <strings.h>
#endif

#if defined(_WIN32) || defined(_WIN64)
#include "nk_win32_path.h"
#include <wchar.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#if defined(_MSC_VER)
#define strcasecmp _stricmp
#endif

#define PLAYER_STAGE_MAX_PRX_BYTES (256u * 1024u * 1024u)

typedef struct {
    const char *staging_root;
    PlayerStageCallbacks callbacks;
    PlayerStageSummary *summary;
    size_t iso_files_complete;
    size_t iso_total_files;
    size_t last_iso_files_complete;
    char current_archive[4096];
    int last_percent;
    NkResult callback_result;
    char error_message[256];
} PlayerStageContext;

static void stage_error(PlayerStageContext *context, NkResult result,
                        const char *format, ...);

/* What a too-long path runs into, named for the user. */
#if defined(_WIN32) || defined(_WIN64)
#define STAGE_PATH_LIMIT_OWNER "Windows"
#else
#define STAGE_PATH_LIMIT_OWNER "this system"
#endif

static bool stage_path_suffix_ci(const char *path, const char *suffix) {
    if (!path || !suffix) return false;
    size_t path_len = strlen(path);
    size_t suffix_len = strlen(suffix);
    if (path_len < suffix_len) return false;
    return strcasecmp(path + path_len - suffix_len, suffix) == 0;
}

static bool stage_path_contains_ci(const char *path, const char *needle) {
    if (!path || !needle || !needle[0]) return false;
    size_t needle_len = strlen(needle);
    for (const char *at = path; *at; at++) {
        size_t i = 0;
        while (i < needle_len && at[i]) {
            unsigned char a = (unsigned char)at[i];
            unsigned char b = (unsigned char)needle[i];
            if (a >= 'A' && a <= 'Z') a = (unsigned char)(a + ('a' - 'A'));
            if (b >= 'A' && b <= 'Z') b = (unsigned char)(b + ('a' - 'A'));
            if (a != b) break;
            i++;
        }
        if (i == needle_len) return true;
    }
    return false;
}

static void stage_note_asset(PlayerStageContext *context, const NkXbEntry *entry) {
    if (!context || !context->summary || !entry) return;
    if (context->summary->extracted_asset_count == UINT32_MAX) {
        stage_error(context, NK_ERROR_INVALID_XB, "staged asset count overflow");
        return;
    }
    context->summary->extracted_asset_count++;
    if (stage_path_suffix_ci(entry->path, ".sgd") ||
        stage_path_suffix_ci(entry->path, ".sgh") ||
        stage_path_suffix_ci(entry->path, ".sgb") ||
        stage_path_suffix_ci(entry->path, ".vag") ||
        stage_path_suffix_ci(entry->path, ".at3")) {
        if (context->summary->extracted_audio_count == UINT32_MAX) {
            stage_error(context, NK_ERROR_INVALID_XB, "staged audio count overflow");
            return;
        }
        context->summary->extracted_audio_count++;
    }
    if (stage_path_suffix_ci(entry->path, ".gim")) {
        if (context->summary->extracted_visual_count == UINT32_MAX) {
            stage_error(context, NK_ERROR_INVALID_XB, "staged visual count overflow");
            return;
        }
        context->summary->extracted_visual_count++;
    }
    /* Menu members are the UI/layout side of the packed VFS. This records a
     * path class only; decoding proprietary menu bytes remains separate. */
    if (stage_path_contains_ci(entry->path, "/menu/") ||
        strncmp(entry->path, "menu/", 5) == 0) {
        if (context->summary->extracted_layout_count == UINT32_MAX) {
            stage_error(context, NK_ERROR_INVALID_XB, "staged layout count overflow");
            return;
        }
        context->summary->extracted_layout_count++;
    }
}

static void stage_error(PlayerStageContext *context, NkResult result,
                        const char *format, ...) {
    if (!context) return;
    context->callback_result = result;
    if (format) {
        va_list args;
        va_start(args, format);
        vsnprintf(context->error_message, sizeof(context->error_message), format, args);
        va_end(args);
        context->error_message[sizeof(context->error_message) - 1] = '\0';
    }
}

static const char *stage_default_error(NkResult result) {
    switch (result) {
        case NK_ERROR_GENERIC:
            return "[STAGE_FAILED] A staging step failed without a more specific result code; review the staging log and retry.";
        case NK_ERROR_FILE_NOT_FOUND:
            return "[STAGE_REQUIRED_FILE_MISSING] The ISO or PSP_GAME/SYSDIR/EBOOT.BIN is missing.";
        case NK_ERROR_INVALID_ISO:
            return "[STAGE_ISO_INVALID] The ISO has a malformed or incomplete PSP directory layout.";
        case NK_ERROR_UNSUPPORTED_TITLE:
            return "[STAGE_TITLE_UNSUPPORTED] This title is not supported by its current manifest.";
        case NK_ERROR_IO:
            return "[STAGE_STORAGE_IO] Could not read the ISO or write staged files; check access and free space.";
        case NK_ERROR_OUT_OF_MEMORY:
            return "[STAGE_MEMORY] The ISO staging operation ran out of memory.";
        case NK_ERROR_PROCESS_SPAWN:
            return "[STAGE_PROCESS] A required staging process could not be started.";
        case NK_ERROR_PERMISSION:
            return "[STAGE_PERMISSION] Permission was denied while staging the ISO.";
        case NK_ERROR_CANCELLED:
            return "[STAGE_CANCELLED] Asset staging was canceled; the title was not added.";
        case NK_ERROR_ALREADY_EXISTS:
            return "[STAGE_ALREADY_EXISTS] A staging folder already exists; retry after cleanup.";
        case NK_ERROR_INVALID_XB:
            return "[STAGE_XB_INVALID] A companion XB asset archive could not be decoded.";
        case NK_ERROR_INVALID_EXECUTABLE:
            return "[STAGE_EXECUTABLE_INVALID] The PSP executable in the ISO is invalid.";
        case NK_ERROR_PATH_TOO_LONG:
            return "[STAGE_PATH_TOO_LONG] A staged file's path is longer than " STAGE_PATH_LIMIT_OWNER " allows.";
        case NK_OK:
        default:
            return "[STAGE_FAILED] Native ISO staging failed; verify the selected image and retry.";
    }
}

/* A disc image path that names a Windows device (nk_platform_path_is_device) is refused by
   name before it is looked up or opened (#3337). */
static const char k_stage_device_path_message[] =
    "[DISC_PATH_IS_DEVICE] This game's disc image path names a Windows device, not a file, "
    "so its files were not set up. Add the disc again from its disc image.";

static bool stage_cancelled(PlayerStageContext *context) {
    if (!context || !context->callbacks.is_cancelled) return false;
    if (!context->callbacks.is_cancelled(context->callbacks.userdata)) return false;
    stage_error(context, NK_ERROR_CANCELLED, "Asset staging was canceled.");
    return true;
}

static void stage_emit(PlayerStageContext *context, const char *path,
                       int percent, size_t files, size_t total) {
    if (!context || !context->callbacks.on_progress) return;
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    context->last_percent = percent;
    context->callbacks.on_progress(path ? path : "", percent, files, total,
                                   context->callbacks.userdata);
}

static bool make_staged_path(const char *root, const char *relative,
                             char *out_path, size_t out_size) {
    if (!root || !root[0] || !relative || !relative[0] || !out_path || out_size == 0) return false;
    return nk_shared_path_join(out_path, out_size, root, relative,
                               nk_platform_path_separator(), NK_SHARED_PATH_JOIN_ALWAYS,
                               NK_SHARED_PATH_TRIM_LEFT_SEPARATORS);
}

static bool staging_root_name_is_safe(const char *staging_root) {
    if (!staging_root || !staging_root[0]) return false;
    const char *base = strrchr(staging_root, '/');
    const char *backslash = strrchr(staging_root, '\\');
    if (backslash && (!base || backslash > base)) base = backslash;
    base = base ? base + 1 : staging_root;
    return strncmp(base, ".staging_", 9) == 0 && base[9] != '\0';
}

#if defined(_WIN32) || defined(_WIN64)
static bool discard_missing_error_wide(DWORD error) {
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ||
           error == ERROR_DELETE_PENDING;
}

static HANDLE discard_open_wide(const WCHAR *path) {
    const DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    const DWORD flags = FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT;

    /* GENERIC_READ supplies FILE_LIST_DIRECTORY for ordinary directories. A
     * reparse point may only grant attribute/delete access, so retry with the
     * narrower request; the handle is still the object that will be deleted.
     * FILE_WRITE_ATTRIBUTES lets discard_delete_handle_wide clear a read-only
     * attribute where the delete cannot ignore it; an object that refuses it
     * is opened without it. */
    static const DWORD access[] = {
        GENERIC_READ | DELETE | FILE_WRITE_ATTRIBUTES,
        GENERIC_READ | DELETE,
        FILE_READ_ATTRIBUTES | DELETE | FILE_WRITE_ATTRIBUTES,
        FILE_READ_ATTRIBUTES | DELETE,
    };
    HANDLE handle = INVALID_HANDLE_VALUE;
    for (size_t i = 0; i < sizeof(access) / sizeof(access[0]); i++) {
        handle = CreateFileW(path, access[i], share, NULL, OPEN_EXISTING, flags, NULL);
        if (handle != INVALID_HANDLE_VALUE) break;
    }
    return handle;
}

/* FileDispositionInfoEx and its flags (Windows 10 1607 and later; the
 * read-only flag from 1809), spelled out so older SDK headers still build
 * this file. */
#define DISCARD_FILE_DISPOSITION_INFO_EX ((FILE_INFO_BY_HANDLE_CLASS)21)
#define DISCARD_DISPOSITION_FLAG_DELETE 0x00000001u
#define DISCARD_DISPOSITION_FLAG_POSIX_SEMANTICS 0x00000002u
#define DISCARD_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE 0x00000010u

typedef struct {
    DWORD Flags;
} DiscardDispositionInfoEx;

static bool discard_delete_handle_wide(HANDLE handle) {
    /* POSIX semantics take the name out of its folder at once, even while
     * another program (an antivirus scanner, an indexer) still holds the file
     * open with delete sharing, so the folder above it can be removed next.
     * The legacy disposition below leaves such a file delete-pending, and its
     * folder then refuses to go as not empty. File systems and Windows
     * versions without POSIX deletes refuse the request; they keep the
     * legacy disposition.
     *
     * A read-only attribute (set by the user, a backup tool or a sync client)
     * makes a delete fail with access denied, and every later staging of the
     * title would then stop on a cleanup that closing programs cannot fix.
     * The first request ignores the attribute; where that flag is refused,
     * the attribute is cleared before the legacy disposition, as
     * nk_platform_remove_tree does. */
    static const DWORD ex_flags[] = {
        DISCARD_DISPOSITION_FLAG_DELETE | DISCARD_DISPOSITION_FLAG_POSIX_SEMANTICS |
            DISCARD_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE,
        DISCARD_DISPOSITION_FLAG_DELETE | DISCARD_DISPOSITION_FLAG_POSIX_SEMANTICS,
    };
    bool deleted = false;
    DWORD error = ERROR_SUCCESS;
    for (size_t i = 0; i < sizeof(ex_flags) / sizeof(ex_flags[0]); i++) {
        DiscardDispositionInfoEx posix_disposition;
        posix_disposition.Flags = ex_flags[i];
        deleted = SetFileInformationByHandle(handle, DISCARD_FILE_DISPOSITION_INFO_EX,
                                             &posix_disposition,
                                             sizeof(posix_disposition)) != 0;
        error = deleted ? ERROR_SUCCESS : GetLastError();
        if (deleted || discard_missing_error_wide(error)) break;
    }
    if (!deleted && !discard_missing_error_wide(error)) {
        FILE_BASIC_INFO basic;
        if (GetFileInformationByHandleEx(handle, FileBasicInfo, &basic, sizeof(basic)) &&
            (basic.FileAttributes & FILE_ATTRIBUTE_READONLY) != 0) {
            /* Zero times leave the timestamps as they are. */
            basic.CreationTime.QuadPart = 0;
            basic.LastAccessTime.QuadPart = 0;
            basic.LastWriteTime.QuadPart = 0;
            basic.ChangeTime.QuadPart = 0;
            basic.FileAttributes &= ~(DWORD)FILE_ATTRIBUTE_READONLY;
            if (basic.FileAttributes == 0) basic.FileAttributes = FILE_ATTRIBUTE_NORMAL;
            (void)SetFileInformationByHandle(handle, FileBasicInfo, &basic, sizeof(basic));
        }
        FILE_DISPOSITION_INFO disposition;
        disposition.DeleteFile = TRUE;
        deleted = SetFileInformationByHandle(handle, FileDispositionInfo,
                                             &disposition, sizeof(disposition)) != 0;
        error = deleted ? ERROR_SUCCESS : GetLastError();
    }
    CloseHandle(handle);
    return deleted || discard_missing_error_wide(error);
}

static bool discard_child_path_wide(const WCHAR *parent_path, const WCHAR *name,
                                    size_t name_length, WCHAR *child,
                                    size_t child_count) {
    if (!parent_path || !name || name_length == 0 || !child || child_count == 0) return false;
    size_t parent_length = wcslen(parent_path);
    bool has_separator = parent_length > 0 &&
                         (parent_path[parent_length - 1] == L'\\' ||
                          parent_path[parent_length - 1] == L'/');
    int written = _snwprintf(child, child_count, has_separator ? L"%ls%.*ls" : L"%ls\\%.*ls",
                             parent_path, (int)name_length, name);
    return written >= 0 && (size_t)written < child_count;
}

static bool discard_directory_wide(HANDLE directory, const WCHAR *directory_path);
static bool discard_entry_path_wide(const WCHAR *child_path,
                                    const FILE_ID_BOTH_DIR_INFO *entry);

static bool discard_entry_wide(const WCHAR *directory_path,
                               const FILE_ID_BOTH_DIR_INFO *entry) {
    if ((entry->FileNameLength % sizeof(WCHAR)) != 0) return false;
    size_t name_length = (size_t)entry->FileNameLength / sizeof(WCHAR);
    if (name_length == 0 || name_length > 32767u) return false;
    if ((name_length == 1 && entry->FileName[0] == L'.') ||
        (name_length == 2 && entry->FileName[0] == L'.' && entry->FileName[1] == L'.')) {
        return true;
    }

    /* Each directory level holds its child path and its enumeration buffer.
     * On the stack those were 128 KiB per level, so an archive disc's
     * thirteen-level staging tree overflowed the 1 MiB thread stack
     * (0xC00000FD) while the staging transaction discarded it. */
    /* Sized for this entry (parent, separator, name, terminator) and capped
     * at the 32767-character Win32 path limit. */
    size_t parent_length = wcslen(directory_path);
    if (parent_length > 32767u || name_length > 32767u - parent_length) return false;
    size_t child_count = parent_length + 1u + name_length + 1u;
    if (child_count > 32768u) child_count = 32768u;
    WCHAR *child_path = (WCHAR *)malloc(child_count * sizeof(WCHAR));
    if (!child_path) return false;
    if (!discard_child_path_wide(directory_path, entry->FileName, name_length,
                                 child_path, child_count)) {
        free(child_path);
        return false;
    }
    bool result = discard_entry_path_wide(child_path, entry);
    free(child_path);
    return result;
}

static bool discard_entry_path_wide(const WCHAR *child_path,
                                    const FILE_ID_BOTH_DIR_INFO *entry) {

    /* The directory is enumerated through its handle. Opening the name again
     * is only a way to obtain a delete handle on Win32, so bind that handle to
     * the enumerated object before inspecting or deleting it. */
    HANDLE child = discard_open_wide(child_path);
    if (child == INVALID_HANDLE_VALUE) return discard_missing_error_wide(GetLastError());
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(child, &info)) {
        CloseHandle(child);
        return false;
    }
    ULONGLONG actual_id = ((ULONGLONG)info.nFileIndexHigh << 32) |
                          (ULONGLONG)info.nFileIndexLow;
    if (actual_id != (ULONGLONG)entry->FileId.QuadPart) {
        CloseHandle(child);
        return false;
    }
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        return discard_delete_handle_wide(child);
    }

    bool okay = discard_directory_wide(child, child_path);
    if (!okay) {
        CloseHandle(child);
        return false;
    }
    return discard_delete_handle_wide(child);
}

#define DISCARD_ENUMERATION_BYTES (64u * 1024u)

static bool discard_directory_wide(HANDLE directory, const WCHAR *directory_path) {
    if (!directory || !directory_path) return false;
    /* Heap, not stack: see discard_entry_wide. The buffer is 8-byte aligned
     * by malloc, as FILE_ID_BOTH_DIR_INFO requires. */
    BYTE *buffer = (BYTE *)malloc(DISCARD_ENUMERATION_BYTES);
    if (!buffer) return false;
    bool result = false;
    for (;;) {
        if (!GetFileInformationByHandleEx(directory, FileIdBothDirectoryInfo,
                                           buffer, DISCARD_ENUMERATION_BYTES)) {
            DWORD error = GetLastError();
            result = error == ERROR_NO_MORE_FILES;
            break;
        }

        BYTE *cursor = buffer;
        bool entries_ok = true;
        for (;;) {
            const FILE_ID_BOTH_DIR_INFO *entry = (const FILE_ID_BOTH_DIR_INFO *)cursor;
            if (!discard_entry_wide(directory_path, entry)) {
                entries_ok = false;
                break;
            }
            if (entry->NextEntryOffset == 0) break;
            if (entry->NextEntryOffset >= DISCARD_ENUMERATION_BYTES ||
                entry->NextEntryOffset >
                    DISCARD_ENUMERATION_BYTES - (size_t)(cursor - buffer)) {
                entries_ok = false;
                break;
            }
            cursor += entry->NextEntryOffset;
        }
        if (!entries_ok) break;
    }
    free(buffer);
    return result;
}

static bool discard_tree_wide(const WCHAR *path) {
    HANDLE root = discard_open_wide(path);
    if (root == INVALID_HANDLE_VALUE) return discard_missing_error_wide(GetLastError());

    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(root, &info)) {
        CloseHandle(root);
        return false;
    }
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        return discard_delete_handle_wide(root);
    }

    WCHAR directory_path[32768];
    DWORD path_length = GetFinalPathNameByHandleW(root, directory_path,
                                                   (DWORD)(sizeof(directory_path) / sizeof(directory_path[0])),
                                                   FILE_NAME_NORMALIZED);
    if (path_length == 0 || path_length >= sizeof(directory_path) / sizeof(directory_path[0])) {
        CloseHandle(root);
        return false;
    }
    if (!discard_directory_wide(root, directory_path)) {
        CloseHandle(root);
        return false;
    }
    return discard_delete_handle_wide(root);
}
#else
static bool discard_tree_posix_at(int parent_fd, const char *name);

static bool discard_open_directory_fd_posix(int dir_fd) {
    int iter_fd = dup(dir_fd);
    if (iter_fd < 0) return false;

    DIR *directory = fdopendir(iter_fd);
    if (!directory) {
        close(iter_fd);
        return false;
    }

    bool okay = true;
    struct dirent *entry;
    while (okay && (entry = readdir(directory)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        okay = discard_tree_posix_at(dir_fd, entry->d_name);
    }

    closedir(directory);
    return okay;
}

static bool discard_tree_posix_at(int parent_fd, const char *name) {
    struct stat info;
    if (fstatat(parent_fd, name, &info, AT_SYMLINK_NOFOLLOW) != 0) return errno == ENOENT;

    if (!S_ISDIR(info.st_mode)) return unlinkat(parent_fd, name, 0) == 0 || errno == ENOENT;

    int child_fd = openat(parent_fd, name,
                          O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (child_fd < 0) return errno == ENOENT;

    bool okay = discard_open_directory_fd_posix(child_fd);
    close(child_fd);
    if (!okay) return false;

    return unlinkat(parent_fd, name, AT_REMOVEDIR) == 0 || errno == ENOENT;
}

static bool discard_tree_posix(const char *path) {
    if (unlink(path) == 0) return true;
    if (errno == ENOENT) return true;
    if (errno != EISDIR && errno != EPERM) return false;

    int root_fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (root_fd < 0) return errno == ENOENT;

    bool okay = discard_open_directory_fd_posix(root_fd);
    close(root_fd);
    if (!okay) return false;

    return rmdir(path) == 0 || errno == ENOENT;
}
#endif

bool player_stage_discard(const char *staging_root) {
    if (!staging_root_name_is_safe(staging_root)) return false;
#if defined(_WIN32) || defined(_WIN64)
    WCHAR wide[32768];
    if (!nk_win32_path(staging_root, wide, 32768) || !nk_win32_extend(wide, 32768, true)) return false;
    return discard_tree_wide(wide);
#else
    return discard_tree_posix(staging_root);
#endif
}

static bool make_prx_tree_path(const char *root, const char *layout,
                               const char *file_name, bool include_prx_directory,
                               char *out_path, size_t out_size) {
    if (!root || !root[0] || !layout || !layout[0] || !file_name || !file_name[0] ||
        !out_path || out_size == 0) return false;
    const char *suffix = include_prx_directory
        ? "PSP/SYSTEM/DUMP/PRX/%s" : "PSP/SYSTEM/DUMP/%s";
    int written = snprintf(out_path, out_size, "%s%c%s%c%s", root,
                           nk_platform_path_separator(), layout,
                           nk_platform_path_separator(), "");
    if (written < 0 || (size_t)written >= out_size) return false;
    int remaining = (int)(out_size - (size_t)written);
    int suffix_written = snprintf(out_path + written, (size_t)remaining,
                                  suffix, file_name);
    return suffix_written >= 0 && (size_t)suffix_written < (size_t)remaining;
}

static bool try_prx_tree(const char *root, const char *layout,
                         const char *file_name, char *out_path,
                         size_t out_size) {
    if (!make_prx_tree_path(root, layout, file_name, false,
                            out_path, out_size)) return false;
    if (nk_platform_file_exists(out_path)) return true;
    if (!make_prx_tree_path(root, layout, file_name, true,
                            out_path, out_size)) return false;
    return nk_platform_file_exists(out_path);
}

static bool find_prx_source(const char *file_name, char *out_path,
                            size_t out_size) {
    if (!file_name || !file_name[0] || !out_path || out_size == 0) return false;
#if defined(_WIN32) || defined(_WIN64)
    /* As UTF-8: the narrow getenv gives an account name outside plain English in code-page
       bytes, and then neither folder is found (#5558). */
    char folder[NK_MAX_PATH];
    if (nk_platform_env_utf8("APPDATA", folder, sizeof(folder)) == 1 && folder[0] &&
        try_prx_tree(folder, "PPSSPP", file_name, out_path, out_size)) return true;
    if (nk_platform_env_utf8("USERPROFILE", folder, sizeof(folder)) == 1 && folder[0] &&
        try_prx_tree(folder, "Documents/PPSSPP", file_name, out_path, out_size)) return true;
#else
    const char *home = getenv("HOME");
    const char *xdg_data = getenv("XDG_DATA_HOME");
    const char *xdg_config = getenv("XDG_CONFIG_HOME");
    if (xdg_data && try_prx_tree(xdg_data, "PPSSPP", file_name, out_path, out_size)) return true;
    if (xdg_data && try_prx_tree(xdg_data, "ppsspp", file_name, out_path, out_size)) return true;
    if (xdg_config && try_prx_tree(xdg_config, "PPSSPP", file_name, out_path, out_size)) return true;
    if (xdg_config && try_prx_tree(xdg_config, "ppsspp", file_name, out_path, out_size)) return true;
    if (home) {
        static const char *const layouts[] = {
            ".local/share/PPSSPP", ".local/share/ppsspp",
            ".config/PPSSPP", ".config/ppsspp",
            "Library/Application Support/PPSSPP", "Documents/PPSSPP",
            "PPSSPP"
        };
        for (size_t i = 0; i < sizeof(layouts) / sizeof(layouts[0]); i++) {
            if (try_prx_tree(home, layouts[i], file_name, out_path, out_size)) return true;
        }
    }
    /* Keep the legacy variables as a compatibility fallback for test fixtures
     * and existing portable installs; POSIX discovery above is the normal path. */
    const char *appdata = getenv("APPDATA");
    const char *userprofile = getenv("USERPROFILE");
    if (appdata && try_prx_tree(appdata, "PPSSPP", file_name, out_path, out_size)) return true;
    if (userprofile && try_prx_tree(userprofile, "Documents/PPSSPP", file_name,
                                    out_path, out_size)) return true;
#endif
    out_path[0] = '\0';
    return false;
}

static bool copy_prx_file(PlayerStageContext *context, const char *source_path,
                          const char *destination_path) {
    if (!context || !source_path || !destination_path) return false;
    int64_t source_size = nk_platform_get_file_size(source_path);
    if (source_size <= 0 || (uint64_t)source_size > PLAYER_STAGE_MAX_PRX_BYTES) {
        stage_error(context, NK_ERROR_IO, "PRX source is empty or exceeds the size budget");
        return false;
    }
    char parent[4096];
    size_t destination_length = strlen(destination_path);
    if (destination_length >= sizeof(parent)) return false;
    memcpy(parent, destination_path, destination_length + 1);
    char *slash = strrchr(parent, '/');
    char *backslash = strrchr(parent, '\\');
    if (backslash && (!slash || backslash > slash)) slash = backslash;
    if (!slash) return false;
    *slash = '\0';
    if (!nk_platform_mkdir_p_private(parent)) {
        stage_error(context, NK_ERROR_IO, "cannot create decrypted PRX staging directory");
        return false;
    }

    FILE *source = nk_fopen_utf8(source_path, "rb");
    FILE *destination = nk_platform_fopen_private(destination_path, "wb");
    if (!source || !destination) {
        if (source) fclose(source);
        if (destination) fclose(destination);
        nk_remove_utf8(destination_path);
        stage_error(context, NK_ERROR_IO, "cannot open PRX staging file");
        return false;
    }
    uint8_t buffer[64 * 1024];
    uint64_t remaining = (uint64_t)source_size;
    bool okay = true;
    while (remaining > 0) {
        size_t requested = remaining < sizeof(buffer) ? (size_t)remaining : sizeof(buffer);
        size_t read_count = fread(buffer, 1, requested, source);
        if (read_count == 0 || fwrite(buffer, 1, read_count, destination) != read_count) {
            okay = false;
            break;
        }
        remaining -= read_count;
        if (stage_cancelled(context)) {
            okay = false;
            break;
        }
    }
    int source_close_failed = fclose(source) != 0;
    int destination_close_failed = fclose(destination) != 0;
    if (!okay || remaining != 0 || source_close_failed || destination_close_failed) {
        nk_remove_utf8(destination_path);
        if (context->callback_result == NK_ERROR_CANCELLED) return false;
        stage_error(context, NK_ERROR_IO, "failed while copying decrypted PRX");
        return false;
    }
    return true;
}

/* The support PRXs are an optional local bridge: one that cannot be copied
 * (an empty or oversized dump, a locked file, a path that does not fit) is
 * left out with a named note, and setup goes on without it. */
static void stage_skip_support_prx(PlayerStageContext *context, const char *name,
                                   const char *reason) {
    fprintf(stderr, "[STAGE_SUPPORT_PRX_SKIPPED] %s from the PPSSPP dump folder was not "
                    "copied (%s); setup continues without it.\n", name, reason);
    context->callback_result = NK_OK;
    context->error_message[0] = '\0';
}

static bool discover_prx_for_stage(PlayerStageContext *context) {
    if (!context || !context->staging_root) return false;
    const char *names[] = {
        "libfont.prx",
        "scePsmf_library.prx",
        "scePsmfP_library.prx"
    };
    size_t discovered = 0;
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (stage_cancelled(context)) return false;
        char source_path[4096];
        if (!find_prx_source(names[i], source_path, sizeof(source_path))) continue;

        char relative_destination[256];
        int relative_written = snprintf(relative_destination,
                                        sizeof(relative_destination),
                                        "EXTRACTED/decrypted/%s", names[i]);
        if (relative_written < 0 || (size_t)relative_written >= sizeof(relative_destination)) {
            stage_error(context, NK_ERROR_IO, "PRX destination path is too long");
            return false;
        }
        char destination_path[4096];
        if (!make_staged_path(context->staging_root, relative_destination,
                              destination_path, sizeof(destination_path))) {
            stage_skip_support_prx(context, names[i], "its staged path is too long");
            continue;
        }
        if (!copy_prx_file(context, source_path, destination_path)) {
            if (context->callback_result == NK_ERROR_CANCELLED) return false;
            nk_remove_utf8(destination_path);
            stage_skip_support_prx(context, names[i], context->error_message[0]
                                       ? context->error_message : "it could not be copied");
            continue;
        }
        discovered++;
        if (context->callbacks.on_progress) {
            int percent = 95 + (int)((discovered * 5u) / 3u);
            context->callbacks.on_progress(relative_destination, percent,
                                           context->iso_files_complete,
                                           context->iso_total_files,
                                           context->callbacks.userdata);
        }
    }
    return true;
}

static bool xb_progress(const NkXbEntry *entry, size_t completed_entries,
                        size_t total_entries, void *userdata) {
    PlayerStageContext *context = (PlayerStageContext *)userdata;
    if (!context || !entry || total_entries == 0) return false;
    if (stage_cancelled(context)) return false;
    (void)completed_entries;
    /* File counts describe the stable source-disc inventory. XB members are
     * derived files, so including each current archive's count would make the
     * denominator change as archives are unpacked. */
    char current_path[4096];
    /* A progress label only: a very long name is shortened, never an error. */
    snprintf(current_path, sizeof(current_path), "%.2048s.d/%s",
             context->current_archive, entry->path);
    stage_emit(context, current_path, context->last_percent,
               context->iso_files_complete, context->iso_total_files);
    stage_note_asset(context, entry);
    if (context->callback_result != NK_OK) return false;
    return true;
}

static bool iso_progress(const char *relative_path, uint64_t bytes_complete,
                         uint64_t bytes_total, size_t files_complete,
                         size_t total_files, void *userdata) {
    PlayerStageContext *context = (PlayerStageContext *)userdata;
    if (!context || !relative_path) return false;
    if (stage_cancelled(context)) return false;
    context->iso_files_complete = files_complete;
    context->iso_total_files = total_files;
    /* Overall progress follows the disc bytes copied (0-95%), so it never
     * moves backwards between files and archives; the optional support-PRX
     * copy finishes the last 5%. */
    int percent = bytes_total == 0 ? 0 : (int)((bytes_complete * 95u) / bytes_total);
    if (percent > 95) percent = 95;
    stage_emit(context, relative_path, percent, files_complete, total_files);

    /* NkIsoProgressCallback's final callback is the only one whose completed
     * file count advances. Decode an archive only after its bytes have been
     * closed successfully, so the XB parser never reads a partial file. */
    if (files_complete <= context->last_iso_files_complete) return true;
    context->last_iso_files_complete = files_complete;
    if (!nk_xb_is_archive_name(relative_path)) return true;

    char archive_path[4096];
    if (!make_staged_path(context->staging_root, relative_path,
                          archive_path, sizeof(archive_path))) {
        stage_error(context, NK_ERROR_IO, "staged archive path is too long");
        return false;
    }
    /* Keep the archive identity in the extracted tree. The runtime asset
     * index intentionally consumes
     *   <data-root>/<archive>.xb[0-9].d/<member>
     * so two archives may contain the same guest-relative key without one
     * silently overwriting the other. */
    char unpack_relative[4096];
    int unpack_relative_written = snprintf(unpack_relative,
                                           sizeof(unpack_relative),
                                           "%s.d", relative_path);
    if (unpack_relative_written < 0 ||
        (size_t)unpack_relative_written >= sizeof(unpack_relative)) {
        stage_error(context, NK_ERROR_IO, "XB output path is too long");
        return false;
    }
    char unpack_root[4096];
    if (!make_staged_path(context->staging_root, unpack_relative,
                          unpack_root, sizeof(unpack_root))) {
        stage_error(context, NK_ERROR_IO, "XB output path is too long");
        return false;
    }
    snprintf(context->current_archive, sizeof(context->current_archive), "%s",
             relative_path);
    char xb_error[256];
    NkResult result = nk_xb_unpack(archive_path, unpack_root, xb_progress,
                                   context, xb_error, sizeof(xb_error));
    if (result != NK_OK) {
        stage_error(context, result, "%s", xb_error[0] ? xb_error : "XB archive unpack failed.");
        return false;
    }
    return true;
}

NkResult player_stage_game_with_summary(const char *iso_path,
                                        const char *staging_root,
                                        const char *const *loose_content_roots,
                                        size_t loose_content_root_count,
                                        const PlayerStageCallbacks *callbacks,
                                        PlayerStageSummary *summary,
                                        char *error_message,
                                        size_t error_message_size) {
    if (error_message && error_message_size > 0) error_message[0] = '\0';
    if (summary) memset(summary, 0, sizeof(*summary));
    if (!iso_path || !iso_path[0] || !staging_root || !staging_root[0]) {
        if (error_message && error_message_size > 0) {
            snprintf(error_message, error_message_size, "%s",
                     "[STAGE_REQUEST_INVALID] Select an ISO and a valid staging destination.");
        }
        return NK_ERROR_GENERIC;
    }
    /* Before the staging folder is made or the disc image opened (#3337). */
    if (nk_platform_path_is_device(iso_path)) {
        if (error_message && error_message_size > 0) {
            (void)nk_shared_text_copy(error_message, error_message_size,
                                      k_stage_device_path_message,
                                      NK_SHARED_TEXT_COPY_TRUNCATE);
        }
        return NK_ERROR_INVALID_ISO;
    }
    if (nk_platform_dir_exists(staging_root)) {
        if (error_message && error_message_size > 0) {
            snprintf(error_message, error_message_size, "%s",
                     stage_default_error(NK_ERROR_ALREADY_EXISTS));
        }
        return NK_ERROR_ALREADY_EXISTS;
    }
    if (!nk_platform_mkdir_p_private(staging_root)) {
        NkResult failure = nk_platform_path_exceeds_limit(staging_root, true)
            ? NK_ERROR_PATH_TOO_LONG : NK_ERROR_IO;
        if (error_message && error_message_size > 0) {
            snprintf(error_message, error_message_size, "%s",
                     stage_default_error(failure));
        }
        return failure;
    }

    PlayerStageContext context;
    memset(&context, 0, sizeof(context));
    context.staging_root = staging_root;
    context.summary = summary;
    context.callback_result = NK_OK;
    if (callbacks) context.callbacks = *callbacks;

    NkResult result = nk_iso_extract_game(iso_path, staging_root,
                                          loose_content_roots,
                                          loose_content_root_count,
                                          iso_progress, &context);
    if (result != NK_OK && context.callback_result != NK_OK) {
        result = context.callback_result;
    }
    if (result != NK_OK && error_message && error_message_size > 0) {
        snprintf(error_message, error_message_size, "%s",
                 context.error_message[0] ? context.error_message : stage_default_error(result));
    }
    if (result == NK_OK && !discover_prx_for_stage(&context)) {
        result = context.callback_result != NK_OK ? context.callback_result : NK_ERROR_IO;
        if (error_message && error_message_size > 0) {
            snprintf(error_message, error_message_size, "%s",
                     context.error_message[0] ? context.error_message :
                         stage_default_error(result));
        }
    }
    if (result != NK_OK) {
        player_stage_discard(staging_root);
    }
    return result;
}

/* ------------------------------------------------------------------------- */
/* Title staging transaction                                                  */
/* ------------------------------------------------------------------------- */

#define PLAYER_STAGE_PATH_MAX 4096
#define PLAYER_STAGE_RECORD_RELATIVE "EXTRACTED/staging-record.txt"
#define PLAYER_STAGE_RECORD_MAGIC "nakagawa-staged-title 1\n"
#define PLAYER_STAGE_RECORD_MAX_BYTES 8192u
#define PLAYER_STAGE_TIME_KEY "iso_time="
#define PLAYER_STAGE_TIME_LINE_MAX 64u

typedef struct {
    char games_root[PLAYER_STAGE_PATH_MAX];
    char staging_root[PLAYER_STAGE_PATH_MAX];
    char final_root[PLAYER_STAGE_PATH_MAX];
    char retired_root[PLAYER_STAGE_PATH_MAX];
    char lock_path[PLAYER_STAGE_PATH_MAX];
} PlayerStageTitlePaths;

typedef struct {
#if defined(_WIN32) || defined(_WIN64)
    HANDLE handle;
#else
    int fd;
    int games_fd;
    const char *path;
#endif
    bool held;
} PlayerStageLock;

static void stage_title_message(char *message, size_t message_size,
                                const char *format, ...) {
    if (!message || message_size == 0) return;
    va_list args;
    va_start(args, format);
    vsnprintf(message, message_size, format, args);
    va_end(args);
    message[message_size - 1] = '\0';
}

/* Disc IDs name directories here, so only the characters PARAM.SFO disc IDs
 * use are accepted; '.' in particular stays reserved for the transaction's
 * own sibling names. */
static bool stage_title_disc_id_valid(const char *disc_id) {
    if (!disc_id || !disc_id[0] || strlen(disc_id) > 32u) return false;
    for (const unsigned char *p = (const unsigned char *)disc_id; *p; p++) {
        bool ok = (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
                  (*p >= '0' && *p <= '9') || *p == '_' || *p == '-';
        if (!ok) return false;
    }
    return true;
}

/* Record fields are newline-delimited, so no field may carry a control byte. */
static bool stage_title_field_valid(const char *value, size_t max_length) {
    if (!value) return true;
    size_t length = strlen(value);
    if (length > max_length) return false;
    for (size_t i = 0; i < length; i++) {
        if ((unsigned char)value[i] < 0x20u || value[i] == 0x7f) return false;
    }
    return true;
}

static bool stage_title_join(char *out, size_t out_size, const char *root,
                             const char *relative) {
    if (!root || !root[0] || !relative || !relative[0] || !out || out_size == 0u) return false;
    return nk_shared_path_join(out, out_size, root, relative,
                               nk_platform_path_separator(), NK_SHARED_PATH_JOIN_ALWAYS,
                               NK_SHARED_PATH_TRIM_LEFT_SEPARATORS |
                                   NK_SHARED_PATH_NORMALIZE_BOTH_SLASHES |
                                   NK_SHARED_PATH_REQUIRE_POSITIVE_LENGTH);
}

static bool stage_title_paths(const char *user_data_root, const char *disc_id,
                              PlayerStageTitlePaths *paths) {
    char name[64];
    if (!stage_title_join(paths->games_root, sizeof(paths->games_root),
                          user_data_root, "games")) return false;
    snprintf(name, sizeof(name), ".staging_%s", disc_id);
    if (!stage_title_join(paths->staging_root, sizeof(paths->staging_root),
                          paths->games_root, name)) return false;
    if (!stage_title_join(paths->final_root, sizeof(paths->final_root),
                          paths->games_root, disc_id)) return false;
    /* '.' never appears in a valid disc ID, so neither sibling below can be
     * another title's staging tree. Both keep the `.staging_` prefix that
     * player_stage_discard requires. */
    snprintf(name, sizeof(name), ".staging_%s.retired", disc_id);
    if (!stage_title_join(paths->retired_root, sizeof(paths->retired_root),
                          paths->games_root, name)) return false;
    snprintf(name, sizeof(name), ".staging_%s.lock", disc_id);
    return stage_title_join(paths->lock_path, sizeof(paths->lock_path),
                            paths->games_root, name);
}

/* 1 = acquired, 0 = held by another staging of this title, -1 = error. The
 * operating system releases the lock when its holder exits, so a crashed or
 * killed staging never blocks the next attempt. */
static int stage_lock_acquire(const char *games_root, const char *path,
                              PlayerStageLock *lock) {
    memset(lock, 0, sizeof(*lock));
#if defined(_WIN32) || defined(_WIN64)
    (void)games_root;
    WCHAR wide[32768];
    if (!nk_win32_path(path, wide, 32768)) return -1;
    /* No sharing: a second open of the same lock file fails while this handle
     * is open, in this process or any other. */
    /* Delete-on-close: the lock file goes when its handle does, on a crash
       too, so no stale .staging_<DISC>.lock stays in the games folder (#1278). */
    HANDLE handle = CreateFileW(wide, GENERIC_READ | GENERIC_WRITE | DELETE, 0, NULL,
                                OPEN_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, NULL);
    if (handle == INVALID_HANDLE_VALUE) {
        DWORD error = GetLastError();
        return (error == ERROR_SHARING_VIOLATION || error == ERROR_LOCK_VIOLATION) ? 0 : -1;
    }
    lock->handle = handle;
#else
    /* Hold the games-directory flock only while opening or removing the
     * per-title lock. Without this short guard, unlinking a held lock file
     * would let another process lock a new inode at the same pathname. */
    int games_fd = open(games_root, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (games_fd < 0) return -1;
    if (flock(games_fd, LOCK_EX) != 0) {
        close(games_fd);
        return -1;
    }
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) {
        flock(games_fd, LOCK_UN);
        close(games_fd);
        return -1;
    }
    /* flock, not an fcntl record lock: an fcntl lock belongs to the process,
     * so a second staging of this title in the same process would take it
     * again and share the tree. A flock belongs to this open file, so every
     * other open of the lock file is refused, in this process or another. */
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        int error = errno;
        close(fd);
        flock(games_fd, LOCK_UN);
        close(games_fd);
        return (error == EWOULDBLOCK || error == EAGAIN) ? 0 : -1;
    }
    if (flock(games_fd, LOCK_UN) != 0) {
        close(fd);
        close(games_fd);
        return -1;
    }
    lock->fd = fd;
    lock->games_fd = games_fd;
    lock->path = path;
#endif
    lock->held = true;
    return 1;
}

static void stage_lock_release(PlayerStageLock *lock) {
    if (!lock || !lock->held) return;
#if defined(_WIN32) || defined(_WIN64)
    CloseHandle(lock->handle);
#else
    if (flock(lock->games_fd, LOCK_EX) == 0) {
        if (lock->path) (void)unlink(lock->path);
        close(lock->fd);
        flock(lock->games_fd, LOCK_UN);
    } else {
        close(lock->fd);
    }
    close(lock->games_fd);
#endif
    lock->held = false;
}

/* Move a directory to a name that must not exist yet. The rename is not
 * flushed to disk before returning: MOVEFILE_WRITE_THROUGH only applies when
 * a move is done as a copy across volumes, and the POSIX rename has no fsync
 * of the games folder. A power loss soon after may leave the earlier names;
 * the next player_stage_title then puts back the tree an interrupted
 * replacement set aside, or stages the disc again. */
static bool stage_rename_directory(const char *from, const char *to) {
    if (!from || !to || nk_platform_dir_exists(to) || nk_platform_file_exists(to)) return false;
#if defined(_WIN32) || defined(_WIN64)
    return nk_rename_wait_utf8(from, to) == 0;
#else
    return rename(from, to) == 0;
#endif
}

bool player_stage_title_takes_data_from_disc(const PlayerStageTitleRequest *request) {
    if (!request || !request->data_root || !request->data_root[0] ||
        (request->loose_content_root_count != 0 && !request->loose_content_roots)) {
        return false;
    }
    size_t data_length = strlen(request->data_root);
    for (size_t i = 0; i < request->loose_content_root_count; i++) {
        const char *root = request->loose_content_roots[i];
        if (!root) continue;
        if (strcmp(root, ".") == 0) return true;
        size_t root_length = strlen(root);
        if (data_length >= root_length &&
            strncmp(request->data_root, root, root_length) == 0 &&
            (data_length == root_length || request->data_root[root_length] == '/')) {
            return true;
        }
    }
    return false;
}

/* Names the first required entry the tree lacks; NULL when it is complete. */
static const char *stage_tree_missing_entry(const char *tree,
                                            const PlayerStageTitleRequest *request) {
    char path[PLAYER_STAGE_PATH_MAX];
    if (!stage_title_join(path, sizeof(path), tree, "EBOOT.BIN") ||
        !nk_platform_file_exists(path)) {
        return "EBOOT.BIN";
    }
    for (size_t i = 0; i < request->loose_content_root_count; i++) {
        const char *root = request->loose_content_roots[i];
        if (strcmp(root, ".") == 0) continue;
        if (!stage_title_join(path, sizeof(path), tree, root) ||
            !nk_platform_dir_exists(path)) return root;
    }
    if (player_stage_title_takes_data_from_disc(request) &&
        (!stage_title_join(path, sizeof(path), tree, request->data_root) ||
         !nk_platform_dir_exists(path))) {
        return request->data_root;
    }
    return NULL;
}

/* The image's write time as the record's line, or "" when it can't be read. */
static void stage_image_time_line(const char *iso_path, char line[PLAYER_STAGE_TIME_LINE_MAX]) {
    NkFileWriteTime written;
    FILE *image = nk_fopen_utf8(iso_path, "rb"); /* as the copy opens it, through a link too */
    line[0] = '\0';
    if (!image) return;
    if (nk_platform_file_write_time(image, &written)) {
        snprintf(line, PLAYER_STAGE_TIME_LINE_MAX, PLAYER_STAGE_TIME_KEY "%lld.%09lu\n",
                 (long long)written.seconds, (unsigned long)written.nanoseconds);
    }
    fclose(image);
}

static bool stage_record_identity(const PlayerStageTitleRequest *request, int64_t iso_size,
                                  const char *image_time, char *out, size_t out_size) {
    int written = snprintf(out, out_size,
                           PLAYER_STAGE_RECORD_MAGIC
                           "disc_id=%s\ndisc_version=%s\niso_size=%lld\n%sdata_root=%s\n",
                           request->disc_id,
                           request->disc_version ? request->disc_version : "",
                           (long long)iso_size, image_time,
                           request->data_root ? request->data_root : "");
    if (written < 0 || (size_t)written >= out_size) return false;
    size_t used = (size_t)written;
    for (size_t i = 0; i < request->loose_content_root_count; i++) {
        written = snprintf(out + used, out_size - used, "root=%s\n",
                           request->loose_content_roots[i]);
        if (written < 0 || (size_t)written >= out_size - used) return false;
        used += (size_t)written;
    }
    return true;
}

/* Bind the record to every name and byte setup leaves behind. Sort the hashes
 * because the host may list the same folder in a different order next time. */
typedef struct {
    char path[PLAYER_STAGE_PATH_MAX];
    size_t root, used, count, capacity;
    uint8_t (*entries)[32];
    bool failed;
} StageFiles;

static int stage_hash_order(const void *a, const void *b) {
    return memcmp(a, b, 32);
}

static bool stage_files_entry(const char *name, bool dir, void *ctx);

static bool stage_files_walk(StageFiles *files) {
    size_t skipped = 0;
    return nk_platform_list_dir_counted(files->path, stage_files_entry, files, &skipped) &&
           !skipped && !files->failed;
}

static bool stage_files_entry(const char *name, bool dir, void *ctx) {
    StageFiles *files = ctx;
    size_t start = files->used;
    if (dir && start == files->root && strcmp(name, "memstick") == 0) return true;
    if (strlen(name) + 2 > sizeof(files->path) - start) goto fail;
    files->path[start] = '/';
    strcpy(files->path + start + 1, name);
    files->used += 1 + strlen(name);
    const char *relative = files->path + files->root + 1;
    if (dir || strcmp(relative, PLAYER_STAGE_RECORD_RELATIVE) != 0) {
        NkSha256 hash;
        nk_sha256_init(&hash);
        nk_sha256_update(&hash, (const uint8_t *)relative, strlen(relative) + 1);
        if (dir) {
            if (!stage_files_walk(files)) goto fail;
        } else {
            char identity[NK_DISC_IDENTITY_CHARS + 1];
            if (!nk_disc_file_identity(files->path, NULL, identity, NULL, NULL)) goto fail;
            nk_sha256_update(&hash, (const uint8_t *)identity, strlen(identity));
        }
        if (files->count == files->capacity) {
            size_t capacity = files->capacity ? files->capacity * 2 : 64;
            if (capacity > SIZE_MAX / sizeof(*files->entries)) goto fail;
            void *entries = realloc(files->entries, capacity * sizeof(*files->entries));
            if (!entries) goto fail;
            files->entries = entries;
            files->capacity = capacity;
        }
        nk_sha256_finish(&hash, files->entries[files->count++]);
    }
    files->used = start;
    files->path[start] = '\0';
    return true;
fail:
    files->failed = true;
    return false;
}

static bool stage_files_hash(const char *tree, const char *record, char hex[65], bool *empty) {
    StageFiles files = {0};
    files.root = files.used = strlen(tree);
    if (files.root >= sizeof(files.path)) return false;
    strcpy(files.path, tree);
    bool ok = stage_files_walk(&files);
    if (ok) {
        NkSha256 hash;
        uint8_t digest[32];
        nk_sha256_init(&hash);
        nk_sha256_update(&hash, (const uint8_t *)record, strlen(record));
        if (files.count) {
            qsort(files.entries, files.count, sizeof(*files.entries), stage_hash_order);
            nk_sha256_update(&hash, (const uint8_t *)files.entries, files.count * sizeof(*files.entries));
        }
        nk_sha256_finish(&hash, digest);
        nk_hex_encode(digest, sizeof(digest), hex);
        if (empty) *empty = files.count == 0;
    }
    free(files.entries);
    return ok;
}

static bool stage_record_write(const char *tree, const char *identity,
                               const PlayerStageSummary *summary) {
    char record_path[PLAYER_STAGE_PATH_MAX];
    char record_dir[PLAYER_STAGE_PATH_MAX];
    if (!stage_title_join(record_path, sizeof(record_path), tree,
                          PLAYER_STAGE_RECORD_RELATIVE) ||
        !stage_title_join(record_dir, sizeof(record_dir), tree, "EXTRACTED") ||
        !nk_platform_mkdir_p_private(record_dir)) return false;
    char record[PLAYER_STAGE_RECORD_MAX_BYTES], hex[65];
    int length = snprintf(record, sizeof(record), "%sassets=%lu\naudio=%lu\nvisual=%lu\nlayout=%lu\n",
                          identity, (unsigned long)summary->extracted_asset_count,
                          (unsigned long)summary->extracted_audio_count,
                          (unsigned long)summary->extracted_visual_count,
                          (unsigned long)summary->extracted_layout_count);
    if (length < 0 || (size_t)length >= sizeof(record) ||
        !stage_files_hash(tree, record, hex, NULL)) return false;
    FILE *file = nk_platform_fopen_private(record_path, "wbx");
    if (!file) return false;
    bool okay = fprintf(file, "%sfiles=%s\n", record, hex) > 0;
    if (fclose(file) != 0) okay = false;
    if (!okay) nk_remove_utf8(record_path);
    return okay;
}

static bool stage_record_parse_count(const char **cursor, const char *key,
                                     uint32_t *value) {
    size_t key_length = strlen(key);
    if (strncmp(*cursor, key, key_length) != 0) return false;
    const char *p = *cursor + key_length;
    uint64_t parsed = 0;
    if (*p < '0' || *p > '9') return false;
    while (*p >= '0' && *p <= '9') {
        parsed = parsed * 10u + (uint64_t)(*p - '0');
        if (parsed > UINT32_MAX) return false;
        p++;
    }
    if (*p != '\n') return false;
    *value = (uint32_t)parsed;
    *cursor = p + 1;
    return true;
}

static bool stage_record_read(const char *tree,
                              char contents[PLAYER_STAGE_RECORD_MAX_BYTES + 1u]) {
    char record_path[PLAYER_STAGE_PATH_MAX];
    if (!stage_title_join(record_path, sizeof(record_path), tree,
                          PLAYER_STAGE_RECORD_RELATIVE)) return false;
    FILE *file = nk_platform_open_regular_file(record_path);
    if (!file) return false;
    size_t length = fread(contents, 1, PLAYER_STAGE_RECORD_MAX_BYTES + 1u, file);
    bool read_failed = ferror(file) != 0;
    fclose(file);
    if (read_failed || length > PLAYER_STAGE_RECORD_MAX_BYTES ||
        memchr(contents, 0, length)) return false;
    contents[length] = '\0';
    return true;
}

bool player_stage_image_changed(const char *prepared_root, const char *iso_path) {
    char contents[PLAYER_STAGE_RECORD_MAX_BYTES + 1u];
    char now[PLAYER_STAGE_TIME_LINE_MAX];
    if (!prepared_root || !prepared_root[0] || !iso_path || !iso_path[0] ||
        nk_platform_path_is_device(iso_path) || !stage_record_read(prepared_root, contents)) {
        return false;
    }
    const char *line = strstr(contents, "\n" PLAYER_STAGE_TIME_KEY);
    if (!line) return false;
    stage_image_time_line(iso_path, now);
    return now[0] && strncmp(line + 1, now, strlen(now)) != 0;
}

bool player_stage_tree_is_of(const char *prepared_root, const char *disc_id,
                             const char *disc_version, uint64_t iso_size) {
    char contents[PLAYER_STAGE_RECORD_MAX_BYTES + 1u];
    char identity[256];
    const int length = snprintf(identity, sizeof(identity),
                                PLAYER_STAGE_RECORD_MAGIC "disc_id=%s\ndisc_version=%s\niso_size=%llu\n",
                                disc_id, disc_version, (unsigned long long)iso_size);
    return length > 0 && (size_t)length < sizeof(identity) &&
           stage_record_read(prepared_root, contents) &&
           strncmp(contents, identity, (size_t)length) == 0;
}

/* A tree is reused only when its record names this exact disc, revision,
 * image size and write time, data root and loose-content roots. A tree staged
 * without a record cannot be reused. A record without a write time is one
 * an older version wrote: undated_identity
 * is this disc's without it, and such a tree is still reused. */
static bool stage_record_matches(const char *tree, const char *identity,
                                 const char *undated_identity, PlayerStageSummary *summary) {
    char contents[PLAYER_STAGE_RECORD_MAX_BYTES + 1u];
    if (!stage_record_read(tree, contents)) return false;
    size_t identity_length = strlen(identity);
    if (strncmp(contents, identity, identity_length) != 0) {
        identity_length = strlen(undated_identity);
        if (strncmp(contents, undated_identity, identity_length) != 0) return false;
    }
    PlayerStageSummary parsed;
    memset(&parsed, 0, sizeof(parsed));
    const char *cursor = contents + identity_length;
    if (!stage_record_parse_count(&cursor, "assets=", &parsed.extracted_asset_count) ||
        !stage_record_parse_count(&cursor, "audio=", &parsed.extracted_audio_count) ||
        !stage_record_parse_count(&cursor, "visual=", &parsed.extracted_visual_count) ||
        !stage_record_parse_count(&cursor, "layout=", &parsed.extracted_layout_count) ||
        (*cursor && (strncmp(cursor, "files=", 6) != 0 ||
                     strspn(cursor + 6, "0123456789abcdef") != 64 ||
                     strcmp(cursor + 70, "\n") != 0))) {
        return false;
    }
    if (summary) *summary = parsed;
    return true;
}

/* Plain words for a failed extraction. The extractor's own technical detail
 * follows the sentence when it adds something. */
const char *player_stage_extraction_text(NkHostKind host, NkResult result) {
    switch (result) {
        case NK_ERROR_CANCELLED:
            return "[STAGE_CANCELLED] Setup was canceled before the game's files were in place, so nothing was added. Start setup again whenever you are ready.";
        case NK_ERROR_FILE_NOT_FOUND:
            return "[STAGE_REQUIRED_FILE_MISSING] The disc image or the game program on it could not be found. Check that the disc image file is still there and complete, then try again.";
        case NK_ERROR_INVALID_ISO:
            return "[STAGE_ISO_INVALID] This file does not look like a complete PSP disc image. Make a fresh copy of your disc and try again.";
        case NK_ERROR_INVALID_XB:
            return "[STAGE_XB_INVALID] One of the game's data archives on the disc could not be read. The disc image may be damaged; make a fresh copy of your disc and try again.";
        case NK_ERROR_PATH_TOO_LONG:
            /* Not the disc: the folder the files go into is too deep. */
            return "[STAGE_PATH_TOO_LONG] The path to Nakagawa's data folder is too long for " STAGE_PATH_LIMIT_OWNER ", so this game's deepest files could not be copied into it. Nothing is wrong with the disc. Start Nakagawa with a shorter data folder (--user-data-root=<a short folder>) and try again.";
        case NK_ERROR_IO:
            return host == NK_HOST_ANDROID ? NK_UI_STR(WIZARD_STORAGE_IO_DEVICE)
                                           : NK_UI_STR(WIZARD_STORAGE_IO);
        case NK_ERROR_PERMISSION:
            return "[STAGE_PERMISSION] Permission was denied while writing the game's files. Check the permissions of Nakagawa's data folder, then try again.";
        case NK_ERROR_OUT_OF_MEMORY:
            return NK_UI_STR(WIZARD_MEMORY);
        default:
            return "[STAGE_FAILED] The game's files could not be set up. Try again; if it keeps happening, the details below say what stopped it.";
    }
}

static void stage_title_extraction_message(NkResult result, const char *detail,
                                           char *message, size_t message_size) {
    const char *sentence = player_stage_extraction_text(nk_platform_host_kind(), result);
    if (result != NK_ERROR_CANCELLED && detail && detail[0] && detail[0] != '[') {
        stage_title_message(message, message_size, "%s Details: %s", sentence, detail);
    } else {
        stage_title_message(message, message_size, "%s", sentence);
    }
}

static bool stage_title_cancelled(const PlayerStageCallbacks *callbacks) {
    return callbacks && callbacks->is_cancelled &&
           callbacks->is_cancelled(callbacks->userdata);
}

/* The saves of a game started without a package are in the staged tree itself (nk_launch.c puts
 * its Memory Stick at <tree>/memstick). They go with the tree that takes its place, and no tree
 * that holds any is ever discarded (#5614). */
static bool stage_has_saves(const char *tree) {
    char stick[PLAYER_STAGE_PATH_MAX];
    return !stage_title_join(stick, sizeof(stick), tree, "memstick") ||
           !nk_platform_path_missing(stick);
}

/* False when the saves are still in `from`: they could not be moved, or `to` has some too. */
static bool stage_move_saves(const char *from, const char *to) {
    char old_stick[PLAYER_STAGE_PATH_MAX];
    char new_stick[PLAYER_STAGE_PATH_MAX];
    if (!stage_has_saves(from)) return true;
    return stage_title_join(old_stick, sizeof(old_stick), from, "memstick") &&
           stage_title_join(new_stick, sizeof(new_stick), to, "memstick") &&
           stage_rename_directory(old_stick, new_stick);
}

/* Older records give counts and roots, not the names of the files. They
 * still allow reuse, but cannot authorize deleting anything. */
static bool stage_can_replace(const char *tree, const char *iso_path) {
    char image[PLAYER_STAGE_PATH_MAX], folder[PLAYER_STAGE_PATH_MAX];
    char contents[PLAYER_STAGE_RECORD_MAX_BYTES + 1u], hex[65];
    bool empty;
    uint64_t size;
    if (nk_platform_inspect_entry(tree, &size) != NK_ENTRY_DIRECTORY ||
        !nk_platform_real_path(tree, folder, sizeof(folder)) ||
        !nk_platform_real_path(iso_path, image, sizeof(image))) return false;
    for (char *p = image; (p = strchr(p, nk_platform_path_separator())) != NULL; ++p) {
        *p = '\0';
        if (nk_platform_compare_file_names(folder, image) == 0) return false;
        *p = nk_platform_path_separator();
    }
    if (!stage_record_read(tree, contents))
        return stage_files_hash(tree, "", hex, &empty) && empty;
    char *line = strstr(contents, "\nfiles=");
    if (!line || strncmp(contents, PLAYER_STAGE_RECORD_MAGIC, strlen(PLAYER_STAGE_RECORD_MAGIC)) != 0)
        return false;
    const char *recorded = line + strlen("\nfiles=");
    line[1] = '\0';
    return stage_files_hash(tree, contents, hex, NULL) &&
           strncmp(recorded, hex, 64) == 0 && strcmp(recorded + 64, "\n") == 0;
}

static void stage_keep_folder(const char *tree, char *message, size_t message_size) {
    stage_title_message(message, message_size,
        "[STAGE_PATH_BLOCKED] Setup can't safely replace this folder. "
        "Check it for your disc image or other files you want to keep. %s", tree);
}

/* Why what an earlier setup left stops this one: the path to the saves in it is over the system's
 * limit (#6040), so they can't be moved, or a program holds the folder. */
static NkResult stage_leftover_blocks(const PlayerStageTitlePaths *paths, const char *in_use,
                                      char *message, size_t message_size) {
    const char *const leftovers[] = {paths->staging_root, paths->retired_root};
    for (size_t i = 0; i < sizeof(leftovers) / sizeof(leftovers[0]); i++) {
        char stick[PLAYER_STAGE_PATH_MAX];
        if (stage_title_join(stick, sizeof(stick), leftovers[i], "memstick") &&
            nk_platform_path_exceeds_limit(stick, false) && !nk_platform_path_missing(stick)) {
            stage_title_extraction_message(NK_ERROR_PATH_TOO_LONG, NULL, message, message_size);
            return NK_ERROR_PATH_TOO_LONG;
        }
    }
    stage_title_message(message, message_size, "%s", in_use);
    return NK_ERROR_IO;
}

/* Discards a transaction tree, its staging record first: a discard that stops
 * part way (a file another program holds) then leaves a tree that no later
 * staging takes for a complete one. */
static bool stage_tree_discard(const char *tree) {
    char record_path[PLAYER_STAGE_PATH_MAX];
    if (stage_has_saves(tree)) return false;
    if (stage_title_join(record_path, sizeof(record_path), tree,
                         PLAYER_STAGE_RECORD_RELATIVE)) {
        nk_remove_utf8(record_path);
    }
    return player_stage_discard(tree);
}

/* Ends a failed transaction: the unpromoted tree goes, the lock is released,
 * and no counts are reported for work that did not land. */
static NkResult stage_title_fail(PlayerStageLock *lock, const char *staging_root,
                                 PlayerStageSummary *summary, NkResult result) {
    if (staging_root) (void)stage_tree_discard(staging_root);
    stage_lock_release(lock);
    memset(summary, 0, sizeof(*summary));
    return result;
}

/* The title's manifest names a data folder that is not where staging looks for
   it. The folder may come from an older setup that unpacked the game's
   archives, which staging cannot recreate from a disc image, so the user is
   told what to check rather than to copy the disc again (#1278). */
static void stage_title_data_folder_message(char *message, size_t message_size,
                                            const char *folder) {
    stage_title_message(message, message_size,
        "[STAGE_DATA_FOLDER_MISSING] This game's title manifest asks for a '%.64s' folder "
        "that is not on this disc image, so its files could not be set up from it, and no "
        "files were kept. If you added a title manifest for this game, update it to the "
        "current manifest format; otherwise this game cannot be set up from a disc image "
        "in this version.",
        folder ? folder : "");
}

/* Whether the disc has the data folder a title that takes its data from the disc
   needs. Folders staging makes itself (an unpacked archive, "<name>.d") are not
   looked for; the check after the copy still covers them. True when the disc
   cannot be read here, so the copy reports that itself. */
static bool stage_iso_has_data_folder(const PlayerStageTitleRequest *request) {
    if (!player_stage_title_takes_data_from_disc(request)) return true;
    char path[PLAYER_STAGE_PATH_MAX];
    int written = snprintf(path, sizeof(path), "PSP_GAME/USRDIR/%s", request->data_root);
    if (written < 0 || (size_t)written >= sizeof(path)) return true;
    for (char *component = path; *component;) {
        char *end = strchr(component, '/');
        size_t length = end ? (size_t)(end - component) : strlen(component);
        if (length >= 2u && component[length - 2u] == '.' && component[length - 1u] == 'd') {
            if (component > path) component[-1] = '\0';
            break;
        }
        if (!end) break;
        component = end + 1;
    }
    NkIsoReader *reader = nk_iso_reader_open(request->iso_path);
    if (!reader) return true;
    bool is_dir = false;
    bool found = nk_iso_reader_lookup(reader, path, NULL, NULL, &is_dir) == 0 && is_dir;
    nk_iso_reader_close(reader);
    return found;
}

NkResult player_stage_title(const PlayerStageTitleRequest *request,
                            const PlayerStageCallbacks *callbacks,
                            PlayerStageSummary *summary,
                            PlayerStageTitleOutcome *outcome,
                            char *prepared_root, size_t prepared_root_size,
                            char *message, size_t message_size) {
    PlayerStageSummary local_summary;
    if (!summary) summary = &local_summary;
    memset(summary, 0, sizeof(*summary));
    if (outcome) *outcome = PLAYER_STAGE_TITLE_STAGED;
    if (prepared_root && prepared_root_size) prepared_root[0] = '\0';
    if (message && message_size) message[0] = '\0';

    bool request_valid = request && request->iso_path && request->iso_path[0] &&
        request->user_data_root && request->user_data_root[0] &&
        stage_title_disc_id_valid(request->disc_id) &&
        stage_title_field_valid(request->disc_version, 64u) &&
        stage_title_field_valid(request->data_root, 256u) &&
        prepared_root && prepared_root_size > 0 &&
        (request->loose_content_root_count == 0 || request->loose_content_roots);
    for (size_t i = 0; request_valid && i < request->loose_content_root_count; i++) {
        const char *root = request->loose_content_roots[i];
        request_valid = root && root[0] && stage_title_field_valid(root, 256u);
    }
    if (!request_valid) {
        stage_title_message(message, message_size, "%s",
            "[STAGE_REQUEST_INVALID] This game's setup details are incomplete, so its files were not set up. Add the disc again from the library.");
        return NK_ERROR_GENERIC;
    }
    /* Before anything looks the path up or opens it (#3337). */
    if (nk_platform_path_is_device(request->iso_path)) {
        stage_title_message(message, message_size, "%s", k_stage_device_path_message);
        return NK_ERROR_INVALID_ISO;
    }

    PlayerStageTitlePaths paths;
    if (!stage_title_paths(request->user_data_root, request->disc_id, &paths) ||
        strlen(paths.final_root) >= prepared_root_size) {
        stage_title_message(message, message_size, "%s",
            "[STAGE_PATH_TOO_LONG] Nakagawa's data folder path is too long to hold this game's files. Use a shorter data folder location and try again.");
        return NK_ERROR_IO;
    }

    int64_t iso_size = nk_platform_get_file_size(request->iso_path);
    if (iso_size <= 0) {
        stage_title_extraction_message(NK_ERROR_FILE_NOT_FOUND, NULL, message, message_size);
        return NK_ERROR_FILE_NOT_FOUND;
    }
    char identity[PLAYER_STAGE_RECORD_MAX_BYTES / 2u];
    char undated_identity[PLAYER_STAGE_RECORD_MAX_BYTES / 2u];
    char image_time[PLAYER_STAGE_TIME_LINE_MAX];
    stage_image_time_line(request->iso_path, image_time);
    if (!stage_record_identity(request, iso_size, image_time, identity, sizeof(identity)) ||
        !stage_record_identity(request, iso_size, "", undated_identity, sizeof(undated_identity))) {
        stage_title_message(message, message_size, "%s",
            "[STAGE_REQUEST_INVALID] This game's setup details are too large to record. Add the disc again from the library.");
        return NK_ERROR_GENERIC;
    }

    if (!nk_platform_mkdir_p_private(paths.games_root)) {
        NkResult failure = nk_platform_path_exceeds_limit(paths.games_root, true)
            ? NK_ERROR_PATH_TOO_LONG : NK_ERROR_IO;
        stage_title_extraction_message(failure, NULL, message, message_size);
        return failure;
    }
    PlayerStageLock lock;
    int lock_state = stage_lock_acquire(paths.games_root, paths.lock_path, &lock);
    if (lock_state == 0) {
        stage_title_message(message, message_size, "%s",
            "[STAGE_BUSY] This game is already being set up by another Nakagawa window or command. Let that finish, then try again.");
        return NK_ERROR_ALREADY_EXISTS;
    }
    if (lock_state < 0) {
        stage_title_extraction_message(NK_ERROR_IO, NULL, message, message_size);
        return NK_ERROR_IO;
    }

    /* An interruption between the two promotion renames below leaves no
     * games/<disc>: the previous tree waits in .retired and, when the new one
     * was complete, the new tree with its staging record in .staging. Put one
     * of them back before anything is discarded: the new tree when its record
     * matches this request, otherwise the previous tree. The saves are in one
     * of the two and go with the one that is put back; with neither, a
     * leftover that holds saves is put back for them alone. */
    if (!nk_platform_dir_exists(paths.final_root) &&
        !nk_platform_file_exists(paths.final_root)) {
        PlayerStageSummary recovered;
        const char *survivor = NULL;
        if (nk_platform_dir_exists(paths.staging_root) &&
            stage_record_matches(paths.staging_root, identity, undated_identity, &recovered) &&
            !stage_tree_missing_entry(paths.staging_root, request)) {
            survivor = paths.staging_root;
        } else if (nk_platform_dir_exists(paths.retired_root)) {
            survivor = paths.retired_root;
        } else if (nk_platform_dir_exists(paths.staging_root) &&
                   stage_has_saves(paths.staging_root)) {
            survivor = paths.staging_root;
        }
        const char *other = survivor == paths.staging_root ? paths.retired_root
                                                           : paths.staging_root;
        if (survivor && (!stage_move_saves(other, survivor) ||
                         !stage_rename_directory(survivor, paths.final_root))) {
            const NkResult blocked = stage_leftover_blocks(&paths,
                "[STAGE_CLEANUP_BLOCKED] An unfinished earlier setup of this game could not be put back in place. Close any program that is using the game's folder, then try again.",
                message, message_size);
            return stage_title_fail(&lock, NULL, summary, blocked);
        }
    }

    bool replace_existing = false;
    if (nk_platform_dir_exists(paths.final_root)) {
        if (stage_record_matches(paths.final_root, identity, undated_identity, summary) &&
            !stage_tree_missing_entry(paths.final_root, request)) {
            /* The complete tree is in place, so a leftover beside it is only
             * tidied up here; one that cannot go yet blocks nothing and is
             * tried again by the next staging. */
            const char *const leftovers[] = {paths.staging_root, paths.retired_root};
            for (size_t i = 0; i < sizeof(leftovers) / sizeof(leftovers[0]); i++) {
                if (!nk_platform_dir_exists(leftovers[i])) continue;
                if (stage_move_saves(leftovers[i], paths.final_root)) {
                    (void)stage_tree_discard(leftovers[i]);
                } else if (stage_has_saves(paths.final_root)) {
                    fprintf(stderr, "[STAGE] SAVES_KEPT: %s has saves too and is kept\n",
                            leftovers[i]);
                } else {
                    /* The game would start without them. */
                    const NkResult blocked = stage_leftover_blocks(&paths,
                        "[STAGE_CLEANUP_BLOCKED] An earlier setup of this game couldn't be removed. Close any program that uses the game's folder, then try again.",
                        message, message_size);
                    return stage_title_fail(&lock, NULL, summary, blocked);
                }
            }
            snprintf(prepared_root, prepared_root_size, "%s", paths.final_root);
            if (outcome) *outcome = PLAYER_STAGE_TITLE_REUSED;
            stage_lock_release(&lock);
            return NK_OK;
        }
        memset(summary, 0, sizeof(*summary));
        if (!stage_can_replace(paths.final_root, request->iso_path)) {
            stage_keep_folder(paths.final_root, message, message_size);
            return stage_title_fail(&lock, NULL, summary, NK_ERROR_ALREADY_EXISTS);
        }
        replace_existing = true;
    } else if (nk_platform_file_exists(paths.final_root)) {
        stage_title_message(message, message_size, "%s",
            "[STAGE_PATH_BLOCKED] A file is in the way of this game's folder in Nakagawa's data folder. Move that file elsewhere, then try again.");
        return stage_title_fail(&lock, NULL, summary, NK_ERROR_ALREADY_EXISTS);
    }

    /* Whatever an interrupted attempt left behind is never promoted from here
     * on: an unpromoted extraction is redone, and a replaced tree is finished
     * off. Both names are needed for the extraction and the replacement, so a
     * leftover that cannot be cleared stops this staging. A .retired tree is
     * reached here only while games/<disc> exists (the recovery above put it
     * back otherwise), so the last complete tree is never the one discarded. */
    if ((nk_platform_dir_exists(paths.staging_root) &&
         (!stage_move_saves(paths.staging_root, paths.final_root) ||
          !stage_tree_discard(paths.staging_root))) ||
        (nk_platform_dir_exists(paths.retired_root) &&
         (!stage_move_saves(paths.retired_root, paths.final_root) ||
          !stage_tree_discard(paths.retired_root)))) {
        const NkResult blocked = stage_leftover_blocks(&paths,
            "[STAGE_CLEANUP_BLOCKED] An earlier setup of this game couldn't be removed. Close any program that uses the game's folder, then try again.",
            message, message_size);
        return stage_title_fail(&lock, NULL, summary, blocked);
    }

    /* A data folder the disc does not have cannot appear by copying it, so say
       so before the copy instead of after it (#1278). */
    if (!stage_iso_has_data_folder(request)) {
        stage_title_data_folder_message(message, message_size, request->data_root);
        return stage_title_fail(&lock, NULL, summary, NK_ERROR_INVALID_ISO);
    }

    char detail[256];
    NkResult result = player_stage_game_with_summary(
        request->iso_path, paths.staging_root, request->loose_content_roots,
        request->loose_content_root_count, callbacks, summary, detail,
        sizeof(detail));
    if (result != NK_OK) {
        stage_title_extraction_message(result, detail, message, message_size);
        return stage_title_fail(&lock, NULL, summary, result);
    }

    const char *missing = stage_tree_missing_entry(paths.staging_root, request);
    if (missing && strcmp(missing, "EBOOT.BIN") == 0) {
        stage_title_extraction_message(NK_ERROR_FILE_NOT_FOUND, NULL,
                                       message, message_size);
        return stage_title_fail(&lock, paths.staging_root, summary,
                                NK_ERROR_FILE_NOT_FOUND);
    }
    if (missing) {
        stage_title_data_folder_message(message, message_size, missing);
        return stage_title_fail(&lock, paths.staging_root, summary,
                                NK_ERROR_INVALID_ISO);
    }
    if (!stage_record_write(paths.staging_root, identity, summary)) {
        stage_title_extraction_message(NK_ERROR_IO, NULL, message, message_size);
        return stage_title_fail(&lock, paths.staging_root, summary, NK_ERROR_IO);
    }
    if (stage_title_cancelled(callbacks)) {
        stage_title_extraction_message(NK_ERROR_CANCELLED, NULL, message, message_size);
        return stage_title_fail(&lock, paths.staging_root, summary, NK_ERROR_CANCELLED);
    }

    /* The copy can take minutes. Check again for files added while it ran. */
    if (replace_existing && !stage_can_replace(paths.final_root, request->iso_path)) {
        stage_keep_folder(paths.final_root, message, message_size);
        return stage_title_fail(&lock, paths.staging_root, summary, NK_ERROR_ALREADY_EXISTS);
    }
    if (replace_existing &&
        !stage_rename_directory(paths.final_root, paths.retired_root)) {
        stage_title_message(message, message_size, "%s",
            "[STAGE_PROMOTE_FAILED] This game's old files couldn't be replaced. Close any program that uses the game's folder, then try again.");
        return stage_title_fail(&lock, paths.staging_root, summary, NK_ERROR_IO);
    }
    /* Its saves go into the new tree before that takes its place, so games/<disc>
     * never exists without them: a stop here leaves no games/<disc>, and the
     * next setup puts the two together. */
    if (replace_existing && !stage_move_saves(paths.retired_root, paths.staging_root)) {
        (void)stage_rename_directory(paths.retired_root, paths.final_root);
        stage_title_message(message, message_size, "%s",
            "[STAGE_PROMOTE_FAILED] This game's old files couldn't be replaced. Close any program that uses the game's folder, then try again.");
        return stage_title_fail(&lock, paths.staging_root, summary, NK_ERROR_IO);
    }
    if (!stage_rename_directory(paths.staging_root, paths.final_root)) {
        if (replace_existing && stage_move_saves(paths.staging_root, paths.retired_root)) {
            (void)stage_rename_directory(paths.retired_root, paths.final_root);
        }
        stage_title_message(message, message_size, "%s",
            "[STAGE_PROMOTE_FAILED] The game's files were extracted but could not be moved into place. Close any program that is using the game's folder and check free space, then try again.");
        return stage_title_fail(&lock, paths.staging_root, summary, NK_ERROR_IO);
    }
    /* A replaced tree that cannot be removed now is removed by the next
     * staging of this title; the new tree is already complete and in place. */
    if (replace_existing) (void)stage_tree_discard(paths.retired_root);

    snprintf(prepared_root, prepared_root_size, "%s", paths.final_root);
    stage_lock_release(&lock);
    return NK_OK;
}

/* ---- Android content:// document import (#3444, stage 4) ------------------ */

#define STAGE_IMPORT_NAME_MAX 243u /* 255 bytes minus "." and ".sha256.tmp" */

bool player_stage_is_content_uri(const char *path) {
    return path != NULL && strncmp(path, "content://", 10) == 0;
}

static int stage_hex_value(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

static bool stage_import_byte_refused(unsigned char ch) {
    return ch < 0x20 || ch == 0x7f || strchr("/\\:*?\"<>|", ch) != NULL;
}

static bool stage_import_filename_safe(const char *name) {
    if (!name || !name[0] || name[0] == '.') return false;
    size_t len = strlen(name);
    if (!nk_json_validate_utf8((const uint8_t *)name, len) ||
        name[len - 1] == '.' || name[len - 1] == ' ') return false;
    for (const unsigned char *p = (const unsigned char *)name; *p; ++p) {
        if (stage_import_byte_refused(*p)) return false;
    }
    /* Win32 device aliases also reserve the stem when an extension is present. */
    char stem[6] = {0};
    size_t stem_len = strcspn(name, ".");
    while (stem_len && name[stem_len - 1] == ' ') --stem_len;
    if (stem_len >= 3 && stem_len <= 5) {
        for (size_t i = 0; i < stem_len; ++i) {
            char ch = name[i];
            stem[i] = (ch >= 'A' && ch <= 'Z') ? (char)(ch - 'A' + 'a') : ch;
        }
        if (strcmp(stem, "con") == 0 || strcmp(stem, "prn") == 0 ||
            strcmp(stem, "aux") == 0 || strcmp(stem, "nul") == 0 ||
            ((strncmp(stem, "com", 3) == 0 || strncmp(stem, "lpt", 3) == 0) &&
             ((stem_len == 4 && stem[3] >= '0' && stem[3] <= '9') ||
              (stem_len == 5 && (strcmp(stem + 3, "\xc2\xb9") == 0 ||
                                 strcmp(stem + 3, "\xc2\xb2") == 0 ||
                                 strcmp(stem + 3, "\xc2\xb3") == 0))))) return false;
    }
    return true;
}

static bool stage_import_refuse(char *error, size_t error_size, const char *message) {
    if (error && error_size) snprintf(error, error_size, "%s", message);
    return false;
}

/* A file over the import's limit: the import's own sentence, else one that names the limit from
   max_bytes (#4872). */
static bool stage_import_too_large(char *error, size_t error_size,
                                   const PlayerStageImportOptions *options) {
    const uint64_t max_bytes = options->max_bytes;
    const uint64_t mb = 1024ULL * 1024ULL, gb = mb * 1024ULL;
    char limit[32];
    if (options->too_large) return stage_import_refuse(error, error_size, options->too_large);
    /* A whole number reads as one: "2 GB", not "2.00 GB". */
    if (max_bytes >= gb && max_bytes % gb == 0u) {
        snprintf(limit, sizeof(limit), "%llu GB", (unsigned long long)(max_bytes / gb));
    } else if (max_bytes >= mb && max_bytes % mb == 0u) {
        snprintf(limit, sizeof(limit), "%llu MB", (unsigned long long)(max_bytes / mb));
    } else {
        nk_shared_format_size(limit, sizeof(limit), max_bytes);
    }
    if (error && error_size) {
        snprintf(error, error_size, NK_UI_STR(ERROR_IMPORT_TOO_LARGE_FORMAT), limit);
    }
    return false;
}

static bool stage_import_document_filename(const char *uri, const char *display_name,
                                          const char *fallback_name, char *out_name,
                                          size_t out_size, char *error, size_t error_size) {
    if (!out_name || out_size == 0) return false;
    out_name[0] = '\0';
    if (error && error_size) error[0] = '\0';
    const char *fallback = stage_import_filename_safe(fallback_name)
        ? fallback_name : "picked-image.iso";
    const char *raw = "";
    size_t raw_len = 0;
    if (display_name && *display_name) {
        raw = display_name;
        raw_len = strlen(display_name);
    } else if (player_stage_is_content_uri(uri)) {
        /* Strip query/fragment, then skip the authority and earlier path parts. */
        const char *path = uri + 10;
        size_t len = strcspn(path, "?#");
        for (size_t i = 0; i < len; ++i) {
            if (path[i] == '/') {
                raw = path + i + 1;
                raw_len = len - i - 1;
            }
        }
    }
    char *decoded = (char *)malloc(raw_len + 1);
    if (!decoded) return stage_import_refuse(error, error_size, "Not enough memory to read the file name.");
    size_t used = 0;
    for (size_t i = 0; i < raw_len; ++i) {
        char ch = raw[i];
        if (!display_name && ch == '%' && raw_len - i > 2) {
            int hi = stage_hex_value(raw[i + 1]);
            int lo = stage_hex_value(raw[i + 2]);
            if (hi >= 0 && lo >= 0) {
                ch = (char)((hi << 4) | lo);
                i += 2;
            }
        }
        /* Some document IDs embed an encoded path and volume name. */
        if (!display_name && (ch == '/' || ch == '\\' || ch == ':')) used = 0;
        else if (ch != '\0') decoded[used++] = ch;
    }
    decoded[used] = '\0';
    if (!nk_json_validate_utf8((const uint8_t *)decoded, used)) {
        free(decoded);
        return stage_import_refuse(error, error_size, "The file name has characters Nakagawa can't read.");
    }

    size_t clean = 0;
    for (size_t i = 0; i < used; ++i) {
        if (!stage_import_byte_refused((unsigned char)decoded[i]) &&
            (clean || decoded[i] != '.')) decoded[clean++] = decoded[i];
    }
    while (clean && (decoded[clean - 1] == ' ' || decoded[clean - 1] == '.')) --clean;
    decoded[clean] = '\0';
    const char *name = stage_import_filename_safe(decoded) ? decoded : fallback;
    size_t len = strlen(name);
    size_t limit = out_size - 1 < STAGE_IMPORT_NAME_MAX ? out_size - 1 : STAGE_IMPORT_NAME_MAX;
    const char *extension = strrchr(name, '.');
    if (!extension) extension = name + len;
    size_t suffix = strlen(extension);
    if (len > limit && suffix < limit) {
        size_t stem = limit - suffix;
        /* Back up to a code point boundary before adding the extension. */
        while (stem && ((unsigned char)name[stem] & 0xc0) == 0x80) --stem;
        while (stem && (name[stem - 1] == ' ' || name[stem - 1] == '.')) --stem;
        if (stem) {
            memcpy(out_name, name, stem);
            memcpy(out_name + stem, extension, suffix + 1);
        }
    } else if (len <= limit) {
        memcpy(out_name, name, len + 1);
    }
    free(decoded);
    if (stage_import_filename_safe(out_name)) return true;
    out_name[0] = '\0';
    return stage_import_refuse(error, error_size, "The file name is too long to import.");
}

bool player_stage_content_uri_filename(const char *uri, const char *fallback_name,
                                       char *out_name, size_t out_size,
                                       char *error, size_t error_size) {
    return stage_import_document_filename(uri, NULL, fallback_name, out_name, out_size,
                                          error, error_size);
}

static bool stage_import_pgf_name(const char *name) {
    size_t len = strlen(name);
    return len >= 5 && name[len - 4] == '.' &&
        tolower((unsigned char)name[len - 3]) == 'p' &&
        tolower((unsigned char)name[len - 2]) == 'g' &&
        tolower((unsigned char)name[len - 1]) == 'f';
}

bool player_stage_prepare_document(const char *uri, const char *display_name, int64_t provider_size,
                                   bool font, PlayerStageImportOptions *options,
                                   char *name, size_t name_size, char *error, size_t error_size) {
    options->expected_bytes = provider_size;
    if (display_name && !*display_name) display_name = NULL;
    if (!stage_import_document_filename(uri, display_name, NULL, name, name_size,
                                        error, error_size)) return false;
    if (!font || stage_import_pgf_name(name)) return true;
    if (error && error_size) {
        /* At most 100 bytes of the name, cut at a whole character. */
        char shown[101];
        player_stage_document_label(name, shown, sizeof(shown));
        snprintf(error, error_size,
                 "The provider's file name \"%s\" does not identify a .pgf font. "
                 "Choose it from a location that supplies its .pgf name.", shown);
    }
    name[0] = '\0';
    return false;
}

void player_stage_document_label(const char *display_name, char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    out[0] = '\0';
    if (!display_name) return;
    size_t len = strlen(display_name);
    if (!nk_json_validate_utf8((const uint8_t *)display_name, len)) return;
    /* A provider's name may carry a path: the last part names the file. */
    const char *start = display_name;
    for (const char *p = display_name; *p; ++p) {
        if (*p == '/' || *p == '\\') start = p + 1;
    }
    size_t used = 0;
    for (const char *p = start; *p; ++p) {
        const unsigned char ch = (unsigned char)*p;
        if (ch < 0x20 || ch == 0x7f) continue;
        /* Stop at the last whole character that fits. */
        size_t width = ch < 0x80 ? 1u : ch < 0xe0 ? 2u : ch < 0xf0 ? 3u : 4u;
        if (used + width > out_size - 1u) break;
        memcpy(out + used, p, width);
        used += width;
        p += width - 1u;
    }
    out[used] = '\0';
}

bool player_stage_content_uri_font_filename(const char *uri, char *name, size_t name_size,
                                            char *error, size_t error_size) {
    PlayerStageImportOptions options = {0};
    return player_stage_prepare_document(uri, NULL, -1, true, &options,
                                         name, name_size, error, error_size);
}

static void stage_format_sha256_hex(const uint8_t digest[32], char out_hex[65]) {
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < 32; ++i) {
        out_hex[i * 2] = hex[(digest[i] >> 4) & 0x0f];
        out_hex[i * 2 + 1] = hex[digest[i] & 0x0f];
    }
    out_hex[64] = '\0';
}

typedef struct {
    const char *dir;
    bool fonts;
    const char *copy;   /* only this file and its temporary one are swept: PLAYER_STAGE_INBOX_COPY */
} StageImportSweep;

/* The lock files an inbox can hold: a running copy's, and the window's that took the inbox. */
#define STAGE_INBOX_LOCK ".inbox.lock"

static bool stage_import_lock_name(const char *name) {
    return strcmp(name, ".import.lock") == 0 || strcmp(name, STAGE_INBOX_LOCK) == 0;
}

/* `name` is `copy`, or the ".<copy>.tmp" it is written as (stage_import_receipt_path). */
static bool stage_import_copy_name(const char *name, const char *copy) {
    const size_t len = strlen(copy);
    return strcmp(name, copy) == 0 ||
           (name[0] == '.' && strncmp(name + 1, copy, len) == 0 && strcmp(name + 1 + len, ".tmp") == 0);
}

static bool stage_import_sweep_entry(const char *name, bool is_dir, void *ctx) {
    const StageImportSweep *sweep = (const StageImportSweep *)ctx;
    size_t len = strlen(name);
    bool temp = name[0] == '.' && len > 5u && strcmp(name + len - 4, ".tmp") == 0;
    /* The font inbox holds only unpublished copies, including a copy left by
     * a crash during font-cache import. The same lock guards consumption. */
    const bool swept = sweep->copy ? stage_import_copy_name(name, sweep->copy)
                                   : temp || (sweep->fonts && !stage_import_lock_name(name));
    if (!is_dir && swept) {
        char path[NK_MAX_PATH];
        if (stage_title_join(path, sizeof(path), sweep->dir, name)) (void)nk_remove_utf8(path);
    }
    return true;
}

static bool stage_import_left_entry(const char *name, bool is_dir, void *ctx) {
    if (!is_dir && stage_import_copy_name(name, PLAYER_STAGE_INBOX_COPY)) *(bool *)ctx = true;
    return true;
}

/* Deletes the copy a crash left; false when it is still there or the folder can't be read. */
static bool stage_inbox_empty(const char *dir) {
    char lock_path[NK_MAX_PATH];
    PlayerStageLock lock;
    if (!stage_title_join(lock_path, sizeof(lock_path), dir, ".import.lock") ||
        stage_lock_acquire(dir, lock_path, &lock) != 1) return false;
    StageImportSweep sweep = { dir, false, PLAYER_STAGE_INBOX_COPY };
    bool left = false;
    bool ok = nk_platform_list_dir(dir, stage_import_sweep_entry, &sweep) &&
              nk_platform_list_dir(dir, stage_import_left_entry, &left);
    stage_lock_release(&lock);
    return ok && !left;
}

struct PlayerStageInbox {
    PlayerStageLock lock;
    char lock_path[NK_MAX_PATH];   /* the lock points here until it is released */
};

PlayerStageInbox *player_stage_take_inbox(const char *dir, bool *in_use) {
    *in_use = false;
    PlayerStageInbox *inbox = (PlayerStageInbox *)calloc(1, sizeof(*inbox));
    if (!inbox) return NULL;
    if (!nk_platform_mkdir_p_private(dir) ||
        !stage_title_join(inbox->lock_path, sizeof(inbox->lock_path), dir, STAGE_INBOX_LOCK)) {
        free(inbox);
        return NULL;
    }
    int taken = stage_lock_acquire(dir, inbox->lock_path, &inbox->lock);
    if (taken == 1 && stage_inbox_empty(dir)) return inbox;
    *in_use = taken >= 0;
    player_stage_release_inbox(inbox);
    return NULL;
}

void player_stage_release_inbox(PlayerStageInbox *inbox) {
    if (!inbox) return;
    stage_lock_release(&inbox->lock);
    free(inbox);
}

bool player_stage_clear_inbox(const char *dir) {
    bool in_use;
    if (nk_platform_path_missing(dir)) return true;
    PlayerStageInbox *inbox = player_stage_take_inbox(dir, &in_use);
    player_stage_release_inbox(inbox);
    return inbox != NULL;
}

bool player_stage_inbox_blocked(const char *dir, char path[NK_MAX_PATH]) {
    return (stage_title_join(path, NK_MAX_PATH, dir, PLAYER_STAGE_INBOX_COPY) &&
            !nk_platform_path_missing(path)) ||
           (stage_title_join(path, NK_MAX_PATH, dir, "." PLAYER_STAGE_INBOX_COPY ".tmp") &&
            !nk_platform_path_missing(path));
}

bool player_stage_is_inbox_copy(const char *dir, const char *path) {
    char copy[NK_MAX_PATH], temp[NK_MAX_PATH];
    return (stage_title_join(copy, sizeof(copy), dir, PLAYER_STAGE_INBOX_COPY) &&
            player_stage_same_import_path(path, copy)) ||
           (stage_title_join(temp, sizeof(temp), dir, "." PLAYER_STAGE_INBOX_COPY ".tmp") &&
            player_stage_same_import_path(path, temp));
}

static bool stage_import_cancelled(const PlayerStageImportOptions *options) {
    return options->cancelled && options->cancelled(options->callback_ctx);
}

#ifdef NK_PLAYER_STATE_TEST_SEAMS
static unsigned s_import_sync_fail_at;
static unsigned s_import_sync_calls;

void player_stage_import_test_fail_sync(unsigned nth) {
    s_import_sync_fail_at = nth;
    s_import_sync_calls = 0;
}

static bool s_import_disk_full;

void player_stage_import_test_fill_disk(void) {
    s_import_disk_full = true;
}

static bool stage_import_sync_allowed(void) {
    if (s_import_disk_full) {
        s_import_disk_full = false;
        errno = ENOSPC;
        return false;
    }
    return !s_import_sync_fail_at || ++s_import_sync_calls != s_import_sync_fail_at;
}
#else
#define stage_import_sync_allowed() true
#endif

/* What a failed write says: a small file on a full disk fails only when its bytes are flushed,
 * by the sync or the close, so those name the space too. */
#define STAGE_IMPORT_WRITE_FAILED \
    "Nakagawa could not write the imported file. Check free space and try again."

static const char *stage_import_write_failure(const char *otherwise) {
    return errno == ENOSPC ? STAGE_IMPORT_WRITE_FAILED : otherwise;
}

static bool stage_import_copy(PlayerStageReadFn read_fn, void *read_ctx,
                              const PlayerStageImportOptions *options, const char *tmp_path,
                              char sha[65], uint64_t *bytes, char *error, size_t error_size) {
    const size_t chunk_size = 65536u;
    uint8_t *buf = (uint8_t *)malloc(chunk_size);
    if (!buf) return stage_import_refuse(error, error_size, "Out of memory while importing the file.");
    FILE *out = nk_fopen_utf8(tmp_path, "wbx");
    if (!out) {
        free(buf);
        return stage_import_refuse(error, error_size, "Nakagawa could not create a temporary import file.");
    }

    const char *failure = NULL;
    char too_large[160];
    uint64_t total = 0;
    NkSha256 written;
    nk_sha256_init(&written);
    while (!stage_import_cancelled(options)) {
        ptrdiff_t got = read_fn(read_ctx, buf, chunk_size);
        if (got < 0 || (size_t)got > chunk_size) {
            failure = "The picked file could not be read completely. Try choosing it again.";
            break;
        }
        if (got == 0) break;
        if ((uint64_t)got > options->max_bytes - total) {
            (void)stage_import_too_large(too_large, sizeof(too_large), options);
            failure = too_large;
            break;
        }
        if (fwrite(buf, 1, (size_t)got, out) != (size_t)got) {
            failure = STAGE_IMPORT_WRITE_FAILED;
            break;
        }
        nk_sha256_update(&written, buf, (size_t)got);
        total += (uint64_t)got;
        if (options->progress) options->progress(options->callback_ctx, total, options->expected_bytes);
    }
    if (!failure && options->expected_bytes >= 0 && total != (uint64_t)options->expected_bytes) {
        failure = "The picked file did not match the size reported by its provider.";
    }
    if (!failure && total == 0) failure = "The picked file is empty.";
    errno = 0;
    if (!failure && !stage_import_cancelled(options) &&
        (!stage_import_sync_allowed() || !nk_platform_sync_file(out))) {
        failure = stage_import_write_failure("Nakagawa could not sync the copied file to storage.");
    }
    if (fclose(out) != 0 && !failure) {
        failure = stage_import_write_failure("Nakagawa could not finish writing the imported file.");
    }

    uint8_t write_digest[32];
    nk_sha256_finish(&written, write_digest);
    /* Check the local copy against the received bytes before promotion. */
    if (!failure && !stage_import_cancelled(options)) {
        FILE *verify = nk_fopen_utf8(tmp_path, "rb");
        if (!verify) {
            failure = "Nakagawa could not reopen the copied file for its write check.";
        } else {
            NkSha256 read_sha;
            nk_sha256_init(&read_sha);
            uint64_t count = 0;
            size_t got;
            while (!stage_import_cancelled(options) && count <= total &&
                   (got = fread(buf, 1, chunk_size, verify)) > 0) {
                nk_sha256_update(&read_sha, buf, got);
                count += got;
            }
            bool read_err = ferror(verify) != 0;
            fclose(verify);
            uint8_t read_digest[32];
            nk_sha256_finish(&read_sha, read_digest);
            if (read_err || count != total || memcmp(write_digest, read_digest, sizeof(write_digest)) != 0) {
                failure = "The copied file failed its write check. Try choosing it again.";
            }
        }
    }
    free(buf);
    if (stage_import_cancelled(options)) failure = "Import canceled.";
    if (failure) {
        (void)nk_remove_utf8(tmp_path);
        return stage_import_refuse(error, error_size, failure);
    }
    *bytes = total;
    stage_format_sha256_hex(write_digest, sha);
    return true;
}

typedef struct {
    uint64_t bytes;
    uint64_t volume;
    uint64_t file_id;
    char sha[65];
    char name[STAGE_IMPORT_NAME_MAX + 1];
} StageImportRecord;

/* Where one import lies. A picked disc has a folder of its own, imports/<key>/<file name>, and its
 * records lie beside that folder (imports/.<key>.sha256), so the folder holds the file alone: a
 * homebrew program takes its whole folder along (#5922). An import made before that lies in imports
 * itself: its key is its file name, and folder is empty. */
typedef struct {
    char folder[NK_MAX_PATH];
    char path[NK_MAX_PATH];
    char pending[NK_MAX_PATH];
    char record[NK_MAX_PATH];
} StageImportPlace;

struct PlayerStageImportLease {
    PlayerStageLock lock;
    char lock_path[NK_MAX_PATH];
    char dir[NK_MAX_PATH];
    StageImportPlace place;
    bool reused; /* the file was imported before: an abandoned pick leaves it */
    char library_path[NK_MAX_PATH];
};

static bool stage_import_receipt_path(char path[NK_MAX_PATH], const char *dir,
                                      const char *name, const char *suffix) {
    int n = snprintf(path, NK_MAX_PATH, "%s%c.%s%s", dir, nk_platform_path_separator(),
                     name, suffix);
    return n > 0 && n < NK_MAX_PATH;
}

#define STAGE_IMPORT_PENDING ".pending"
#define STAGE_IMPORT_RECORD ".sha256"
#define STAGE_IMPORT_INCOMING ".incoming"

/* A folder name this file makes: the first 12 hex digits of the copy's SHA-256, and "-1" to "-9"
 * when that name is taken. It is short because the disc's path has a limit, and it comes from the
 * bytes so that a homebrew program added again keeps its folder's name on the Memory Stick. */
#define STAGE_IMPORT_KEY_DIGITS 12u
#define STAGE_IMPORT_KEY_LONGEST "000000000000-9"

static bool stage_import_key_valid(const char *key) {
    size_t digits = strspn(key, "0123456789abcdef");
    if (digits != STAGE_IMPORT_KEY_DIGITS) return false;
    const char *rest = key + digits;
    return !*rest || (rest[0] == '-' && rest[1] >= '1' && rest[1] <= '9' && !rest[2]);
}

static bool stage_import_place(StageImportPlace *place, const char *dir, const char *key,
                               const char *name) {
    place->folder[0] = '\0';
    if (nk_platform_compare_file_names(key, name) == 0) {
        if (!stage_title_join(place->path, sizeof(place->path), dir, name)) return false;
    } else if (!stage_import_key_valid(key) ||
               !stage_title_join(place->folder, sizeof(place->folder), dir, key) ||
               !stage_title_join(place->path, sizeof(place->path), place->folder, name)) {
        return false;
    }
    return stage_import_receipt_path(place->pending, dir, key, STAGE_IMPORT_PENDING) &&
           stage_import_receipt_path(place->record, dir, key, STAGE_IMPORT_RECORD);
}

/* The key of a hidden record name (".<key><suffix>"). */
static bool stage_import_record_key(const char *name, const char *suffix,
                                    char key[STAGE_IMPORT_NAME_MAX + 1]) {
    size_t len = strlen(name), tail = strlen(suffix);
    if (name[0] != '.' || len <= tail + 1 || len - tail - 1 > STAGE_IMPORT_NAME_MAX ||
        strcmp(name + len - tail, suffix) != 0) return false;
    memcpy(key, name + 1, len - tail - 1);
    key[len - tail - 1] = '\0';
    return stage_import_filename_safe(key);
}

/* The import's own folder is a real folder of dir, not a link to another place. */
static bool stage_import_folder_real(const char *dir, const StageImportPlace *place) {
    char real_dir[NK_MAX_PATH], real[NK_MAX_PATH], expected[NK_MAX_PATH];
    if (!place->folder[0]) return true;
    const char *key = strrchr(place->folder, nk_platform_path_separator()) + 1;
    return nk_platform_real_path(dir, real_dir, sizeof(real_dir)) &&
           nk_platform_real_path(place->folder, real, sizeof(real)) &&
           stage_title_join(expected, sizeof(expected), real_dir, key) &&
           nk_platform_compare_file_names(expected, real) == 0;
}

static bool stage_import_save_digest(const char *tmp, const char *final,
                                     const StageImportRecord *record) {
    FILE *out = nk_fopen_utf8(tmp, "wbx");
    if (!out) return false;
    bool ok = fprintf(out, "NKIMPORT1 %llu %llu %llu %s\n%s\n",
                      (unsigned long long)record->bytes, (unsigned long long)record->volume,
                      (unsigned long long)record->file_id, record->sha, record->name) > 0 &&
              nk_platform_sync_file(out);
    if (fclose(out) != 0) ok = false;
    if (ok) ok = nk_rename_noreplace_utf8(tmp, final) == 0;
    if (!ok) (void)nk_remove_utf8(tmp);
    return ok;
}

static bool stage_import_read_digest(const char *receipt, StageImportRecord *record) {
    FILE *f = nk_platform_open_regular_file(receipt);
    if (!f) return false;
    char header[160], name[sizeof(record->name) + 1];
    unsigned long long bytes, volume, file_id;
    int used = 0;
    bool ok = fgets(header, sizeof(header), f) &&
              sscanf(header, "NKIMPORT1 %llu %llu %llu %64[0-9a-f]%n",
                     &bytes, &volume, &file_id, record->sha, &used) == 4 &&
              strcmp(header + used, "\n") == 0 && strlen(record->sha) == 64 &&
              fgets(name, sizeof(name), f) && fgetc(f) == EOF && !ferror(f);
    fclose(f);
    if (!ok || bytes == 0 || file_id == 0) return false;
    size_t len = strlen(name);
    if (!len || name[len - 1] != '\n') return false;
    name[len - 1] = '\0';
    if (!stage_import_filename_safe(name)) return false;
    memcpy(record->name, name, len);
    record->bytes = bytes;
    record->volume = volume;
    record->file_id = file_id;
    return true;
}

typedef enum {
    STAGE_IMPORT_OTHER_FILE,
    STAGE_IMPORT_MATCHED_FILE,
    STAGE_IMPORT_UNREADABLE_FILE
} StageImportMatch;

/* What tells the recorded file from another without reading it: the file's identity on its
 * volume and its size. A match is not proof (the file may have been written over in place):
 * only stage_import_match_record allows a deletion. proof, when given, takes what the file is
 * now. */
static StageImportMatch stage_import_match_identity(const char *path, const StageImportRecord *record,
                                                    PlayerStageImportProof *proof) {
    if (nk_platform_path_missing(path)) return STAGE_IMPORT_OTHER_FILE;
    PlayerStageImportProof now;
    nk_platform_file_change_identity(path, &now.change, &now.volume, &now.file_id);
    if (now.file_id == 0) return STAGE_IMPORT_UNREADABLE_FILE;
    /* A no-replace collision can leave the record beside someone else's file,
     * even when that file happens to have the same bytes. */
    if (now.volume != record->volume || now.file_id != record->file_id) return STAGE_IMPORT_OTHER_FILE;
    int64_t size = nk_platform_get_file_size(path);
    if (size >= 0 && (uint64_t)size != record->bytes) return STAGE_IMPORT_OTHER_FILE;
    FILE *regular = nk_platform_open_regular_file(path);
    if (!regular) return STAGE_IMPORT_UNREADABLE_FILE;
    fclose(regular);
    if (proof) *proof = now;
    return STAGE_IMPORT_MATCHED_FILE;
}

#ifdef NK_PLAYER_STATE_TEST_SEAMS
static uint64_t s_stage_import_hashed;
uint64_t player_stage_test_hashed_bytes(void) { return s_stage_import_hashed; }
#endif

typedef struct {
    PlayerStageImportStepFn step;
    void *ctx;
    bool stopped;
#ifdef NK_PLAYER_STATE_TEST_SEAMS
    uint64_t counted;
#endif
} StageImportHash;

static void stage_import_hashed(uint64_t done, uint64_t total, void *ctx) {
    StageImportHash *hash = (StageImportHash *)ctx;
#ifdef NK_PLAYER_STATE_TEST_SEAMS
    s_stage_import_hashed += done - hash->counted;
    hash->counted = done;
#endif
    if (hash->step && !hash->step(hash->ctx, done, total)) hash->stopped = true;
}

static bool stage_import_hash_stopped(void *ctx) {
    return ((const StageImportHash *)ctx)->stopped;
}

/* The full check: the recorded file by its identity, then by every byte. Reads the whole
 * file, up to 2 GB, so never on the thread that draws (#5531). */
static StageImportMatch stage_import_match_record(const char *path, const StageImportRecord *record,
                                                  PlayerStageImportStepFn step, void *step_ctx,
                                                  PlayerStageImportProof *proof) {
    PlayerStageImportProof before, after;
    StageImportMatch match = stage_import_match_identity(path, record, &before);
    if (match != STAGE_IMPORT_MATCHED_FILE) return match;
    uint64_t bytes;
    char sha[65];
    StageImportHash hash = { .step = step, .ctx = step_ctx };
    NkDiscExpandCallbacks callbacks = { stage_import_hashed, stage_import_hash_stopped, &hash };
    if (!nk_disc_file_identity(path, &callbacks, sha, &bytes, NULL)) return STAGE_IMPORT_UNREADABLE_FILE;
    nk_platform_file_change_identity(path, &after.change, &after.volume, &after.file_id);
    if (after.file_id != before.file_id || after.volume != before.volume ||
        after.change != before.change) {
        return STAGE_IMPORT_UNREADABLE_FILE;
    }
    if (bytes != record->bytes || strcmp(sha, record->sha) != 0) return STAGE_IMPORT_OTHER_FILE;
    if (proof) *proof = before;
    return STAGE_IMPORT_MATCHED_FILE;
}

bool player_stage_same_import_path(const char *left, const char *right) {
    if (!left || !*left || !right || !*right) return false;
    if (nk_platform_compare_file_names(left, right) == 0) return true;
    char a[NK_MAX_PATH], b[NK_MAX_PATH];
    return nk_platform_real_path(left, a, sizeof(a)) &&
           nk_platform_real_path(right, b, sizeof(b)) &&
           nk_platform_compare_file_names(a, b) == 0;
}

static bool stage_import_library_uses(const NkLibrary *library, const char *path) {
    for (int i = 0; i < library->count; ++i) {
        if (strcmp(path, library->entries[i].iso_path) == 0 ||
            strcmp(path, library->entries[i].source_image_path) == 0) return true;
    }
    for (int i = 0; i < library->count; ++i) {
        const NkGameEntry *entry = &library->entries[i];
        if (player_stage_same_import_path(path, entry->iso_path) ||
            player_stage_same_import_path(path, entry->source_image_path)) return true;
    }
    return false;
}

static bool stage_import_resolve(const char *dir, const StageImportPlace *place, bool keep) {
    StageImportRecord receipt;
    const char *name = strrchr(place->path, nk_platform_path_separator()) + 1;
    if (!stage_import_read_digest(place->pending, &receipt) ||
        nk_platform_compare_file_names(name, receipt.name) != 0) return false;
    if (keep) {
        int renamed = nk_rename_noreplace_utf8(place->pending, place->record);
        if (renamed == 1) {
            /* POSIX no-replace promotion may have linked the new name
             * just before the previous process died. */
            uint64_t pending_volume, pending_id, record_volume, record_id;
            nk_platform_file_change_identity(place->pending, NULL, &pending_volume, &pending_id);
            nk_platform_file_change_identity(place->record, NULL, &record_volume, &record_id);
            if (pending_id == 0 || pending_id != record_id || pending_volume != record_volume ||
                nk_remove_utf8(place->pending) != 0) return false;
        } else if (renamed != 0) return false;
    } else {
        StageImportMatch match = stage_import_match_record(place->path, &receipt, NULL, NULL, NULL);
        if (match == STAGE_IMPORT_UNREADABLE_FILE ||
            (match == STAGE_IMPORT_MATCHED_FILE && nk_remove_utf8(place->path) != 0)) return false;
        /* A folder that holds anything else stays. */
        if (place->folder[0]) (void)nk_platform_remove_empty_dir(place->folder);
        if (!nk_platform_sync_dir(dir) || nk_remove_utf8(place->pending) != 0) return false;
    }
    return nk_platform_sync_dir(dir);
}

typedef struct {
    const char *dir;
    NkLibrary *library;
    bool ok;
} StageImportRecovery;

static bool stage_import_recover_entry(const char *name, bool is_dir, void *ctx) {
    StageImportRecovery *recovery = (StageImportRecovery *)ctx;
    char key[STAGE_IMPORT_NAME_MAX + 1], pending[NK_MAX_PATH];
    if (is_dir || !stage_import_record_key(name, STAGE_IMPORT_PENDING, key)) return true;
    StageImportRecord receipt;
    StageImportPlace place;
    if (!stage_title_join(pending, sizeof(pending), recovery->dir, name) ||
        !stage_import_read_digest(pending, &receipt) ||
        !stage_import_place(&place, recovery->dir, key, receipt.name) ||
        !stage_import_resolve(recovery->dir, &place,
                              stage_import_library_uses(recovery->library, place.path))) {
        recovery->ok = false;
    }
    return true;
}

static NkLibrary *stage_import_load_library(const char *library_path) {
    NkLibrary *library = (NkLibrary *)malloc(sizeof(*library));
    if (library && nk_library_load(library, library_path && *library_path ? library_path : NULL) != NK_OK) {
        free(library);
        library = NULL;
    }
    return library;
}

static bool stage_import_recover_locked(const char *dir, const char *library_path) {
    StageImportRecovery recovery = { dir, stage_import_load_library(library_path), true };
    if (!recovery.library) return false;
    bool listed = nk_platform_list_dir(dir, stage_import_recover_entry, &recovery);
    free(recovery.library);
    char incoming[NK_MAX_PATH], real_incoming[NK_MAX_PATH], real_dir[NK_MAX_PATH];
    char expected[NK_MAX_PATH];
    if (!listed || !recovery.ok ||
        !stage_title_join(incoming, sizeof(incoming), dir, STAGE_IMPORT_INCOMING)) return false;
    if (nk_platform_path_missing(incoming)) return true;
    if (!nk_platform_real_path(dir, real_dir, sizeof(real_dir)) ||
        !stage_title_join(expected, sizeof(expected), real_dir, STAGE_IMPORT_INCOMING) ||
        !nk_platform_real_path(incoming, real_incoming, sizeof(real_incoming)) ||
        nk_platform_compare_file_names(expected, real_incoming) != 0) return false;
    StageImportSweep sweep = { incoming, false, NULL };
    return nk_platform_list_dir(incoming, stage_import_sweep_entry, &sweep);
}

static bool stage_import_owned(const StageImportPlace *place) {
    StageImportRecord record;
    const char *name = strrchr(place->path, nk_platform_path_separator()) + 1;
    return stage_import_read_digest(place->record, &record) &&
           nk_platform_compare_file_names(name, record.name) == 0 &&
           stage_import_match_record(place->path, &record, NULL, NULL, NULL) == STAGE_IMPORT_MATCHED_FILE;
}

/* Delete an import, its folder and then its record, so a stop part way leaves the record, from
 * which the next cleanup goes on. */
static bool stage_import_delete(const char *dir, const StageImportPlace *place) {
    if (!nk_platform_path_missing(place->path) && nk_remove_utf8(place->path) != 0) return false;
    if (place->folder[0]) (void)nk_platform_remove_empty_dir(place->folder);
    return nk_platform_sync_dir(dir) && nk_remove_utf8(place->record) == 0 &&
           nk_platform_sync_dir(dir);
}

typedef struct {
    const char *dir;
    const NkLibrary *library;
    PlayerStageImportWantedFn wanted;
    void *ctx;
    bool ok;
} StageImportCleanup;

static bool stage_import_clean_entry(const char *name, bool is_dir, void *ctx) {
    StageImportCleanup *cleanup = (StageImportCleanup *)ctx;
    char key[STAGE_IMPORT_NAME_MAX + 1], receipt[NK_MAX_PATH];
    StageImportRecord record;
    StageImportPlace place;
    if (is_dir || !stage_import_record_key(name, STAGE_IMPORT_RECORD, key) ||
        !stage_title_join(receipt, sizeof(receipt), cleanup->dir, name) ||
        !stage_import_read_digest(receipt, &record) ||
        !stage_import_place(&place, cleanup->dir, key, record.name) ||
        stage_import_library_uses(cleanup->library, place.path)) return true;
    if (cleanup->wanted && cleanup->wanted(cleanup->ctx, place.path)) {
        cleanup->ok = false;
        return true;
    }
    /* The whole file is read only here, for a copy that nothing names. A record without its file is
     * what a stopped removal leaves. */
    if ((nk_platform_path_missing(place.path) || player_stage_path_is_imported_disc(place.path)) &&
        !stage_import_delete(cleanup->dir, &place)) {
        fprintf(stderr, "[PLAYER] An unused disc copy could not be deleted; the next cleanup tries "
                        "again.\n");
        cleanup->ok = false;
    }
    return true;
}

/* Under the imports lock, so no copy is running or waiting for the library. A library that cannot
 * be read, is missing or was only restored from its backup names nothing for certain: nothing is
 * deleted then. */
static bool stage_import_clean_locked(const char *dir, const char *library_path,
                                      PlayerStageImportWantedFn wanted, void *ctx) {
    NkLibrary *library = (NkLibrary *)malloc(sizeof(*library));
    if (!library || nk_library_load_primary(library, library_path && *library_path
                                                         ? library_path : NULL) != NK_OK) {
        free(library);
        return false;
    }
    StageImportCleanup cleanup = { dir, library, wanted, ctx, true };
    bool listed = nk_platform_list_dir(dir, stage_import_clean_entry, &cleanup);
    free(library);
    return listed && cleanup.ok;
}

static bool stage_import_directory_owned(const char *dir) {
    char root[NK_MAX_PATH], real_root[NK_MAX_PATH], real_dir[NK_MAX_PATH], expected[NK_MAX_PATH];
    return nk_platform_get_app_data_dir(root, sizeof(root)) &&
           nk_platform_real_path(root, real_root, sizeof(real_root)) &&
           stage_title_join(expected, sizeof(expected), real_root, "imports") &&
           nk_platform_real_path(dir, real_dir, sizeof(real_dir)) &&
           nk_platform_compare_file_names(expected, real_dir) == 0;
}

static bool stage_import_inbox_path(const char *name, char *out, size_t out_size) {
    char root[NK_MAX_PATH], imports[NK_MAX_PATH];
    return nk_platform_get_app_data_dir(root, sizeof(root)) &&
           stage_title_join(imports, sizeof(imports), root, "imports") &&
           stage_title_join(out, out_size, imports, name);
}

bool player_stage_program_inbox(char *out, size_t out_size) {
    return stage_import_inbox_path("program-files", out, out_size);
}

bool player_stage_android_file_inbox(char *out, size_t out_size) {
    return stage_import_inbox_path("android-file", out, out_size);
}

/* Deletes the files of a folder that holds only copies on their way, unless an import uses it. */
static void stage_import_empty_inbox(const char *dir) {
    char lock_path[NK_MAX_PATH];
    PlayerStageLock lock;
    if (nk_platform_path_missing(dir) ||
        !stage_title_join(lock_path, sizeof(lock_path), dir, ".import.lock") ||
        stage_lock_acquire(dir, lock_path, &lock) != 1) return;
    StageImportSweep sweep = { dir, true, NULL };
    (void)nk_platform_list_dir(dir, stage_import_sweep_entry, &sweep);
    stage_lock_release(&lock);
}

static void stage_import_empty_inboxes(void) {
    char dir[NK_MAX_PATH];
    if (player_stage_program_inbox(dir, sizeof(dir))) stage_import_empty_inbox(dir);
    if (player_stage_android_file_inbox(dir, sizeof(dir))) stage_import_empty_inbox(dir);
}

/* Lock the player's own imports folder: 1 when locked, 0 when another import holds it, -1 when it
 * cannot be, and 2 when there is no folder. */
static int stage_import_lock_folder(char dir[NK_MAX_PATH], char lock_path[NK_MAX_PATH],
                                    PlayerStageLock *lock) {
    char root[NK_MAX_PATH];
    if (!nk_platform_get_app_data_dir(root, sizeof(root)) ||
        !stage_title_join(dir, NK_MAX_PATH, root, "imports")) return -1;
    if (nk_platform_path_missing(dir)) return 2;
    if (!stage_import_directory_owned(dir) ||
        !stage_title_join(lock_path, NK_MAX_PATH, dir, ".import.lock")) return -1;
    return stage_lock_acquire(dir, lock_path, lock);
}

bool player_stage_recover_imports(const char *library_path) {
    char dir[NK_MAX_PATH], lock_path[NK_MAX_PATH];
    PlayerStageLock lock;
    int acquired = stage_import_lock_folder(dir, lock_path, &lock);
    /* The folder is the player's own. The program files' inbox in it has a lock of its own. */
    if (acquired == 0 || acquired == 1) stage_import_empty_inboxes();
    if (acquired != 1) return acquired >= 0; /* The live importer owns recovery. */
    bool ok = stage_import_recover_locked(dir, library_path);
    if (ok) (void)stage_import_clean_locked(dir, library_path, NULL, NULL);
    stage_lock_release(&lock);
    return ok;
}

bool player_stage_clean_unused_imports(const char *library_path, PlayerStageImportWantedFn wanted,
                                       void *ctx) {
    char dir[NK_MAX_PATH], lock_path[NK_MAX_PATH];
    PlayerStageLock lock;
    int acquired = stage_import_lock_folder(dir, lock_path, &lock);
    if (acquired != 1) return acquired == 2;
    bool ok = stage_import_clean_locked(dir, library_path, wanted, ctx);
    stage_lock_release(&lock);
    return ok;
}

bool player_stage_finish_import(PlayerStageImportLease *lease, bool committed) {
    if (!lease) return true;
    NkLibrary *library = committed || lease->reused
        ? NULL : stage_import_load_library(lease->library_path);
    bool ok = lease->reused ||
              ((committed || library) &&
               stage_import_resolve(lease->dir, &lease->place, committed ||
                                    stage_import_library_uses(library, lease->place.path)));
    free(library);
    player_stage_release_import_lease(lease);
    return ok;
}

void player_stage_release_import_lease(PlayerStageImportLease *lease) {
    if (!lease) return;
    stage_lock_release(&lease->lock);
    free(lease);
}

/* The place for a checked copy: its own import of the same bytes when it has one (*reused), else a
 * folder name that is free. */
static bool stage_import_choose_place(const char *dir, const char *filename,
                                      const StageImportRecord *copy, StageImportPlace *place,
                                      bool *reused) {
    *reused = false;
    for (int n = 0; n < 10; ++n) {
        char key[sizeof(STAGE_IMPORT_KEY_LONGEST)];
        StageImportRecord earlier;
        int size = (int)STAGE_IMPORT_KEY_DIGITS;
        if (n == 0) snprintf(key, sizeof(key), "%.*s", size, copy->sha);
        else snprintf(key, sizeof(key), "%.*s-%c", size, copy->sha, (char)('0' + n));
        /* A file with the folder's own name would read as an import from before the folders. */
        if (nk_platform_compare_file_names(key, filename) == 0) continue;
        if (!stage_import_place(place, dir, key, filename)) return false;
        if (!nk_platform_path_missing(place->pending)) continue;
        if (nk_platform_path_missing(place->record)) {
            /* An empty folder is what a stopped import left. */
            if (nk_platform_path_missing(place->folder) ||
                nk_platform_remove_empty_dir(place->folder)) return true;
        } else if (stage_import_read_digest(place->record, &earlier) &&
                   earlier.bytes == copy->bytes && strcmp(earlier.sha, copy->sha) == 0 &&
                   stage_import_place(place, dir, key, earlier.name) && place->folder[0] &&
                   stage_import_folder_real(dir, place) && stage_import_owned(place)) {
            *reused = true;
            return true;
        }
    }
    return false;
}

bool player_stage_import_stream_verified(PlayerStageReadFn read_fn, void *read_ctx,
                                         const char *dest_dir, const char *filename,
                                         const PlayerStageImportOptions *options,
                                         char *out_path, size_t out_path_size, char out_sha256[65],
                                         char *error, size_t error_size) {
    if (options && options->lease) *options->lease = NULL;
    if (out_path && out_path_size) out_path[0] = '\0';
    if (out_sha256) out_sha256[0] = '\0';
    if (error && error_size) error[0] = '\0';
    if (options && options->save_as) filename = options->save_as;
    if (!read_fn || !dest_dir || !*dest_dir || !options || options->max_bytes == 0 ||
        !stage_import_filename_safe(filename) || (options->keep_digest && options->consume) ||
        (options->lease && !options->keep_digest)) {
        return stage_import_refuse(error, error_size, "The picked file name or destination folder is invalid.");
    }
    if (options->expected_bytes >= 0 && (uint64_t)options->expected_bytes > options->max_bytes) {
        return stage_import_too_large(error, error_size, options);
    }

    StageImportPlace place;
    const char *final = place.path;
    char temp[NK_MAX_PATH], digest_temp[NK_MAX_PATH];
    char lock_path[NK_MAX_PATH], incoming_dir[NK_MAX_PATH];
    const char *temp_dir = dest_dir;
    if (options->lease) {
        if (!stage_title_join(incoming_dir, sizeof(incoming_dir), dest_dir, STAGE_IMPORT_INCOMING)) {
            return stage_import_refuse(error, error_size, "The imports folder path is too long.");
        }
        temp_dir = incoming_dir;
    }
    /* A picked disc's folder is named after the copy is checked; the longest name must fit. */
    if (strlen(filename) > STAGE_IMPORT_NAME_MAX ||
        !stage_import_place(&place, dest_dir, options->lease ? STAGE_IMPORT_KEY_LONGEST : filename,
                            filename) ||
        (out_path && strlen(final) >= out_path_size)) {
        return stage_import_refuse(error, error_size, "The imported file name or path is too long.");
    }
    if (!stage_import_receipt_path(temp, temp_dir, filename, ".tmp") ||
        !stage_import_receipt_path(digest_temp, temp_dir, filename, ".sha256.tmp") ||
        !stage_title_join(lock_path, sizeof(lock_path), dest_dir, ".import.lock")) {
        return stage_import_refuse(error, error_size, "The imported file path is too long.");
    }
    if (!nk_platform_mkdir_p_private(dest_dir)) {
        return stage_import_refuse(error, error_size, "Nakagawa could not create its imports folder.");
    }
    if (options->lease && !stage_import_directory_owned(dest_dir)) {
        return stage_import_refuse(error, error_size, "Nakagawa's imports folder is redirected.");
    }
    PlayerStageImportLease *lease = options->lease ? calloc(1, sizeof(*lease)) : NULL;
    if (options->lease && !lease) {
        return stage_import_refuse(error, error_size, "Out of memory starting the disc import.");
    }
    PlayerStageLock local_lock;
    PlayerStageLock *lock = lease ? &lease->lock : &local_lock;
    if (lease) {
        snprintf(lease->lock_path, sizeof(lease->lock_path), "%s", lock_path);
        snprintf(lease->library_path, sizeof(lease->library_path), "%s",
                 options->library_path ? options->library_path : "");
    }
    if (stage_lock_acquire(dest_dir, lease ? lease->lock_path : lock_path, lock) != 1) {
        free(lease);
        return stage_import_refuse(error, error_size, "The imports folder is in use or could not be locked.");
    }
    if (!lease) snprintf(place.pending, sizeof(place.pending), "%s", place.record);
    const char *receipt = place.pending;
    /* Resolve pending receipts before sweeping their temporary names. */
    StageImportSweep sweep = { dest_dir, options->consume != NULL, options->save_as };
    const char *failure = NULL;
    if (lease ? !stage_import_recover_locked(dest_dir, options->library_path)
              : !nk_platform_list_dir(dest_dir, stage_import_sweep_entry, &sweep)) {
        failure = "An interrupted import could not be recovered.";
    }
    StageImportRecord record = {0};
    bool copied = false, saved_digest = false, promoted = false, reused = false;
    if (!failure && !lease && !nk_platform_path_missing(final)) {
        failure = "An import with that file name already exists. Choose a file with a different name.";
    }
    if (!failure && !lease && options->keep_digest && !nk_platform_path_missing(receipt)) {
        failure = "A write record already exists for that import name.";
    }
    if (!failure && lease && !nk_platform_mkdir_p_private(temp_dir)) {
        failure = "Nakagawa could not create the pending imports folder.";
    }
    if (!failure) {
        copied = stage_import_copy(read_fn, read_ctx, options, temp, record.sha, &record.bytes,
                                   error, error_size);
    }
    if (copied && stage_import_cancelled(options)) failure = "Import canceled.";
    if (copied && !failure && lease &&
        !stage_import_choose_place(dest_dir, filename, &record, &place, &reused)) {
        failure = "Nakagawa could not create its imports folder.";
    }
    if (reused && !failure) {
        (void)nk_remove_utf8(temp);
        copied = false;
    }
    if (copied && !failure && options->keep_digest) {
        snprintf(record.name, sizeof(record.name), "%s", filename);
        nk_platform_file_change_identity(temp, NULL, &record.volume, &record.file_id);
        saved_digest = record.file_id != 0 && stage_import_save_digest(digest_temp, receipt, &record);
        if (!saved_digest || !nk_platform_sync_dir(dest_dir)) {
            failure = "Nakagawa could not save the copy's SHA-256 write record.";
        }
    }
    if (copied && !failure && lease && nk_platform_mkdir_exclusive_private(place.folder) != 0) {
        failure = "Nakagawa could not create its imports folder.";
    }
    if (copied && !failure) {
        int moved = nk_rename_noreplace_utf8(temp, final);
        promoted = moved == 0;
        if (moved == 1) failure = "An import with that file name already exists. Choose a file with a different name.";
        else if (moved != 0) failure = "Nakagawa could not move the imported file into place.";
        else if (!stage_import_sync_allowed() || (lease && !nk_platform_sync_dir(place.folder)) ||
                 !nk_platform_sync_dir(dest_dir)) failure = "Nakagawa could not sync the imports folder to storage.";
    }

    bool consumed = true;
    if (promoted && !failure && options->consume) {
        if (stage_import_cancelled(options)) {
            failure = "Import canceled.";
        } else {
            consumed = options->consume(options->callback_ctx, final, filename, error, error_size);
            /* The consumer's result stands: what it added stays added when only the copy it
             * read cannot be cleared (#5575). The next import into this folder sweeps it. */
            bool removed = nk_platform_path_missing(final) || nk_remove_utf8(final) == 0;
            bool synced = stage_import_sync_allowed() && nk_platform_sync_dir(dest_dir);
            if (!removed || !synced) {
                fprintf(stderr, "[STAGE_IMPORT_LEFTOVER] The temporary copy of %s %s; the "
                                "next import tries again.\n", filename,
                        removed ? "was removed, but its folder could not be synced"
                                : "could not be removed");
            }
        }
    }
    if (failure) {
        if (copied && !promoted) (void)nk_remove_utf8(temp);
        if (promoted && saved_digest) {
            /* Retain the pending record when rollback is blocked so the next launch can retry. */
            (void)stage_import_resolve(dest_dir, &place, false);
        } else {
            if (promoted) (void)nk_remove_utf8(final);
            if (lease && saved_digest) (void)nk_platform_remove_empty_dir(place.folder);
            if (saved_digest) (void)nk_remove_utf8(receipt);
            if (promoted || saved_digest) (void)nk_platform_sync_dir(dest_dir);
        }
        stage_import_refuse(error, error_size, failure);
    }
    if (lease && (promoted || reused) && !failure) {
        snprintf(lease->dir, sizeof(lease->dir), "%s", dest_dir);
        lease->place = place;
        lease->reused = reused;
        *options->lease = lease;
    } else {
        stage_lock_release(lock);
        free(lease);
    }
    if ((!promoted && !reused) || failure || !consumed) return false;
    if (out_path && !options->consume) snprintf(out_path, out_path_size, "%s", final);
    if (out_sha256) memcpy(out_sha256, record.sha, sizeof(record.sha));
    return true;
}

/* Match an import in the player's own imports directory, or in its own folder there. Resolve the
 * parent's aliases, but require imports itself to be under the real app-data
 * root so a redirected imports directory does not grant deletion rights. */
static bool stage_import_disc_path(const char *path, char dir[NK_MAX_PATH],
                                   StageImportPlace *place) {
    if (!path || !*path || !place) return false;
    const char *name = strrchr(path, '/');
    if (nk_platform_path_separator() == '\\') {
        const char *backslash = strrchr(path, '\\');
        if (backslash && (!name || backslash > name)) name = backslash;
    }
    if (!name || !stage_import_filename_safe(name + 1)) return false;
    size_t parent_len = (size_t)(name - path);
    char root[NK_MAX_PATH], real_root[NK_MAX_PATH], parent[NK_MAX_PATH], real_parent[NK_MAX_PATH];
    if (parent_len == 0 || parent_len >= sizeof(parent)) return false;
    memcpy(parent, path, parent_len);
    parent[parent_len] = '\0';
    if (!nk_platform_get_app_data_dir(root, sizeof(root)) ||
        !nk_platform_real_path(root, real_root, sizeof(real_root)) ||
        !stage_title_join(dir, NK_MAX_PATH, real_root, "imports") ||
        !nk_platform_real_path(parent, real_parent, sizeof(real_parent))) return false;
    if (nk_platform_compare_file_names(dir, real_parent) == 0)
        return stage_import_place(place, dir, name + 1, name + 1);
    const char *key = strrchr(real_parent, nk_platform_path_separator());
    return key && nk_platform_compare_file_names(key + 1, name + 1) != 0 &&
           stage_import_place(place, dir, key + 1, name + 1) &&
           nk_platform_compare_file_names(place->folder, real_parent) == 0;
}

/* A name and identity may identify an owned copy without hashing it on the UI thread. */
static bool stage_import_record_of(const StageImportPlace *place, StageImportRecord *record) {
    const char *name = strrchr(place->path, nk_platform_path_separator()) + 1;
    return stage_import_read_digest(place->record, record) &&
           nk_platform_compare_file_names(name, record->name) == 0;
}

bool player_stage_path_is_imported_disc(const char *path) {
    char dir[NK_MAX_PATH];
    StageImportPlace place;
    StageImportRecord record;
    return stage_import_disc_path(path, dir, &place) &&
           stage_import_folder_real(dir, &place) &&
           stage_import_record_of(&place, &record) &&
           stage_import_match_identity(place.path, &record, NULL) == STAGE_IMPORT_MATCHED_FILE;
}

bool player_stage_check_imported_disc(const char *path, PlayerStageImportStepFn step, void *step_ctx,
                                      PlayerStageImportProof *proof) {
    char dir[NK_MAX_PATH];
    StageImportPlace place;
    StageImportRecord record;
    return proof && stage_import_disc_path(path, dir, &place) &&
           stage_import_folder_real(dir, &place) &&
           stage_import_record_of(&place, &record) &&
           stage_import_match_record(place.path, &record, step, step_ctx, proof) ==
               STAGE_IMPORT_MATCHED_FILE;
}

struct PlayerStageImportHold {
    PlayerStageLock lock;
    char lock_path[NK_MAX_PATH]; /* the lock keeps a pointer to it */
};

#define STAGE_IMPORT_HOLD_POLL_MS 20u

int player_stage_hold_imports(PlayerStageImportHold **hold, unsigned wait_ms,
                              bool (*go_on)(void *ctx), void *go_on_ctx) {
    char root[NK_MAX_PATH], dir[NK_MAX_PATH];
    if (!hold) return -1;
    *hold = NULL;
    if (!nk_platform_get_app_data_dir(root, sizeof(root)) ||
        !stage_title_join(dir, sizeof(dir), root, "imports") ||
        !stage_import_directory_owned(dir)) return -1;
    PlayerStageImportHold *held = calloc(1, sizeof(*held));
    if (!held) return -1;
    int acquired = -1;
    if (stage_title_join(held->lock_path, sizeof(held->lock_path), dir, ".import.lock")) {
        unsigned waited = 0u;
        while ((acquired = stage_lock_acquire(dir, held->lock_path, &held->lock)) == 0 &&
               waited < wait_ms && (!go_on || go_on(go_on_ctx))) {
            nk_platform_sleep_ms(STAGE_IMPORT_HOLD_POLL_MS);
            waited += STAGE_IMPORT_HOLD_POLL_MS;
        }
    }
    if (acquired == 1) *hold = held;
    else free(held);
    return acquired;
}

void player_stage_release_imports(PlayerStageImportHold *hold) {
    if (!hold) return;
    stage_lock_release(&hold->lock);
    free(hold);
}

bool player_stage_remove_imported_disc(const char *path) {
    PlayerStageImportProof proof;
    PlayerStageImportHold *hold = NULL;
    if (!player_stage_path_is_imported_disc(path) ||
        player_stage_hold_imports(&hold, 0u, NULL, NULL) != 1) return false;
    bool ok = player_stage_check_imported_disc(path, NULL, NULL, &proof) &&
              player_stage_remove_checked_import(path, &proof, hold);
    player_stage_release_imports(hold);
    return ok;
}

bool player_stage_remove_checked_import(const char *path, const PlayerStageImportProof *proof,
                                        const PlayerStageImportHold *hold) {
    char dir[NK_MAX_PATH];
    StageImportPlace place;
    if (!proof || !hold || !stage_import_disc_path(path, dir, &place) ||
        !stage_import_folder_real(dir, &place)) return false;
    StageImportRecord record;
    PlayerStageImportProof now;
    bool same = stage_import_record_of(&place, &record) &&
                (proof->change != 0
                     ? stage_import_match_identity(place.path, &record, &now) ==
                           STAGE_IMPORT_MATCHED_FILE &&
                           now.change == proof->change && now.volume == proof->volume &&
                           now.file_id == proof->file_id
                     : stage_import_match_record(place.path, &record, NULL, NULL, NULL) ==
                           STAGE_IMPORT_MATCHED_FILE);
    if (!same || nk_remove_utf8(place.path) != 0) return false;
    if (place.folder[0]) (void)nk_platform_remove_empty_dir(place.folder);
    return nk_platform_sync_dir(dir) && nk_remove_utf8(place.record) == 0 &&
           nk_platform_sync_dir(dir);
}
