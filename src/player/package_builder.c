/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/*
 * Builds a title's runtime package when the user presses BUILD PACKAGE. It
 * finds Python and the build tools (bundled with the player, already
 * installed, or downloaded once the user agrees on the consent card, the only
 * network use the player has), runs `tools/nk_cli.py build-package <disc id>`,
 * and turns the JSON progress lines that command prints into the stages and
 * progress bar the launcher shows.
 */

/* The downloader and bootstrapper are Windows-only, but the Linux strict-C gate still compiles this
 * file with -std=c99; this exposes POSIX declarations to it and to the headers it includes. */
#if !defined(_WIN32) && !defined(_WIN64) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "package_builder.h"
#include "nk_achievements.h"
#include "nk_json.h"
#include "nk_launch.h"
#include "nk_platform.h"
#include "nk_shared_helpers.h"
#include "nk_zip.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>

#if defined(NK_PLAYER_UI_REGRESSION_TEST) && defined(NK_UI_WITH_SDL3)
#define PACKAGE_HTTP_TEST_LOOPBACK 1   /* the scripted player's own server (#4757) */
#else
#define PACKAGE_HTTP_TEST_LOOPBACK 0
#endif

#if defined(_WIN32) || defined(_WIN64)
#if PACKAGE_HTTP_TEST_LOOPBACK
#include <winsock2.h>   /* before windows.h */
typedef SOCKET TestSocket;
static bool test_sockets_begin(void) {
    WSADATA data;
    return WSAStartup(MAKEWORD(2, 2), &data) == 0;
}
static void test_socket_end(TestSocket fd) {
    closesocket(fd);
    WSACleanup();
}
#endif
#include <windows.h>
#include <winhttp.h>
#define PACKAGE_HTTP_WINHTTP 1
#else
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#if PACKAGE_HTTP_TEST_LOOPBACK
#include <netinet/in.h>
#include <sys/socket.h>
typedef int TestSocket;
static bool test_sockets_begin(void) { return true; }
static void test_socket_end(TestSocket fd) { close(fd); }
#endif
#define PACKAGE_HTTP_WINHTTP 0
#endif

/* Desktop Linux reaches HTTPS through the system's libcurl, looked for at run time
   (package_http_curl_system): nothing links it, so the player builds and starts without it. */
#if defined(__linux__) && !defined(__ANDROID__)
#include <dlfcn.h>
#include <sched.h>
#include <signal.h>
#include <sys/stat.h>
#include <time.h>
#define PACKAGE_HTTP_SYSTEM_CURL 1
#else
#define PACKAGE_HTTP_SYSTEM_CURL 0
#endif

static uint64_t s_package_build_session_generation;

static inline void safe_str_copy(char *dest, size_t dest_size, const char *src);

static bool package_builder_developer_log_path(char *out_path, size_t out_size) {
    char log_dir[NK_MAX_PATH];
    if (!out_path || out_size == 0 ||
        !nk_platform_get_path(NK_PATH_LOGS, log_dir, sizeof(log_dir)) ||
        !nk_platform_mkdir_p(log_dir)) return false;
    int written = snprintf(out_path, out_size, "%s%cdeveloper-log.txt", log_dir,
                           nk_platform_path_separator());
    return written > 0 && (size_t)written < out_size;
}

static bool copy_json_string(const NkJsonNode *object, const char *key,
                             char *out, size_t out_size) {
    NkJsonNode *node = nk_json_obj_get(object, key);
    const char *value = nk_json_get_string(node);
    if (!node || !nk_json_is_string(node) || !value || !out || out_size == 0 ||
        strlen(value) >= out_size) return false;
    memcpy(out, value, strlen(value) + 1);
    return true;
}

static bool source_root_for_cli(const char *cli_path, char *out, size_t out_size) {
    char source_root[NK_MAX_PATH];
    size_t len;
    if (!cli_path || !cli_path[0] || !out || out_size == 0) return false;
    len = strlen(cli_path);
    if (len >= sizeof(source_root)) return false;
    memcpy(source_root, cli_path, len + 1);
    char *last = strrchr(source_root, '/');
    char *back = strrchr(source_root, '\\');
    if (!last || (back && back > last)) last = back;
    if (!last) return false;
    *last = '\0'; /* tools */
    last = strrchr(source_root, '/');
    back = strrchr(source_root, '\\');
    if (!last || (back && back > last)) last = back;
    if (last) *last = '\0'; /* source root */
    if (strlen(source_root) >= out_size) return false;
    memcpy(out, source_root, strlen(source_root) + 1);
    return true;
}

static bool manifest_path_for_cli(const char *cli_path, char *out, size_t out_size) {
    char source_root[NK_MAX_PATH];
    if (!source_root_for_cli(cli_path, source_root, sizeof(source_root))) return false;
    int n = snprintf(out, out_size, "%s%cassets%cprereq_manifest.json",
                     source_root, nk_platform_path_separator(), nk_platform_path_separator());
    return n > 0 && (size_t)n < out_size;
}

static bool prerequisite_url_host(const char *url, char *out, size_t out_size) {
    const char *host, *end;
    size_t len;
    if (!url || strncmp(url, "https://", 8) != 0) return false;
    host = url + 8;
    end = host;
    while (*end && *end != '/' && *end != '?' && *end != '#') end++;
    if (end == host || memchr(host, '@', (size_t)(end - host)) != NULL ||
        memchr(host, ':', (size_t)(end - host)) != NULL) return false;
    len = (size_t)(end - host);
    if (len >= out_size) return false;
    for (size_t i = 0; i < len; i++) {
        char c = host[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '.' || c == '-')) return false;
        out[i] = (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
    }
    out[len] = '\0';
    return true;
}

bool package_builder_load_prerequisites(const char *cli_path,
                                        PackagePrerequisiteList *out_list,
                                        char *error, size_t error_size) {
    char path[NK_MAX_PATH];
    char *contents = NULL;
    long file_size;
    FILE *file = NULL;
    NkJsonNode *root = NULL;
    bool ok = false;
    if (error && error_size) error[0] = '\0';
    if (!out_list || !manifest_path_for_cli(cli_path, path, sizeof(path))) {
        if (error && error_size) snprintf(error, error_size, "PREREQUISITE_MANIFEST_NOT_FOUND: cannot locate the pinned manifest.");
        return false;
    }
    memset(out_list, 0, sizeof(*out_list));
    file = nk_fopen_utf8(path, "rb");
    if (!file || fseek(file, 0, SEEK_END) != 0 || (file_size = ftell(file)) <= 0 ||
        file_size > 2 * 1024 * 1024 || fseek(file, 0, SEEK_SET) != 0) {
        if (error && error_size) snprintf(error, error_size, "PREREQUISITE_MANIFEST_NOT_FOUND: cannot read %s.", path);
        goto done;
    }
    contents = (char *)malloc((size_t)file_size);
    if (!contents || fread(contents, 1, (size_t)file_size, file) != (size_t)file_size) {
        if (error && error_size) snprintf(error, error_size, "PREREQUISITE_MANIFEST_INVALID: cannot read the pinned manifest.");
        goto done;
    }
    char parse_error[160];
    root = nk_json_parse(contents, (size_t)file_size, parse_error, sizeof(parse_error));
    NkJsonNode *artifacts = nk_json_obj_get(root, "artifacts");
    if (!root || !nk_json_is_object(root) || !artifacts || !nk_json_is_array(artifacts)) {
        if (error && error_size) snprintf(error, error_size, "PREREQUISITE_MANIFEST_INVALID: artifacts list is missing.");
        goto done;
    }
    size_t count = nk_json_array_count(artifacts);
    for (size_t i = 0; i < count; i++) {
        NkJsonNode *item = nk_json_array_get(artifacts, i);
        NkJsonNode *status_node = nk_json_obj_get(item, "status");
        const char *status = nk_json_get_string(status_node);
        if (!status || strcmp(status, "ready") != 0) continue;
        if (out_list->count >= PACKAGE_BUILDER_MAX_PREREQUISITES) {
            if (error && error_size) snprintf(error, error_size, "PREREQUISITE_MANIFEST_INVALID: too many artifacts.");
            goto done;
        }
        PackagePrerequisite *entry = &out_list->items[out_list->count];
        NkJsonNode *url_node = nk_json_obj_get(item, "url");
        const char *url = nk_json_get_string(url_node);
        NkJsonNode *hosts = nk_json_obj_get(item, "allowed_hosts");
        NkJsonNode *size_node = nk_json_obj_get(item, "size_bytes");
        int64_t size = 0;
        char url_host[128];
        if (!nk_json_is_object(item) || !copy_json_string(item, "id", entry->id, sizeof(entry->id)) ||
            !copy_json_string(item, "name", entry->name, sizeof(entry->name)) ||
            !copy_json_string(item, "version", entry->version, sizeof(entry->version)) ||
            !copy_json_string(item, "url", entry->url, sizeof(entry->url)) ||
            !copy_json_string(item, "sha256", entry->sha256, sizeof(entry->sha256)) ||
            !copy_json_string(item, "filename", entry->filename, sizeof(entry->filename)) ||
            !copy_json_string(item, "license", entry->license, sizeof(entry->license)) ||
            !nk_json_is_array(hosts) || nk_json_array_count(hosts) == 0 ||
            !nk_json_get_int64(size_node, &size) || size <= 0 || !url ||
            !prerequisite_url_host(url, url_host, sizeof(url_host)) ||
            strlen(entry->sha256) != 64 ||
            out_list->total_bytes > UINT64_MAX - (uint64_t)size) {
            if (error && error_size) snprintf(error, error_size, "PREREQUISITE_MANIFEST_INVALID: an artifact is missing valid pinned metadata.");
            goto done;
        }
        for (size_t h = 0; h < nk_json_array_count(hosts); h++) {
            const char *allowed = nk_json_get_string(nk_json_array_get(hosts, h));
            char normalized[128];
            if (!allowed || !allowed[0] || strlen(allowed) >= sizeof(normalized)) {
                if (error && error_size) snprintf(error, error_size, "PREREQUISITE_MANIFEST_INVALID: an allow-listed host is malformed.");
                goto done;
            }
            size_t host_len = strlen(allowed);
            for (size_t c = 0; c < host_len; c++) {
                char ch = allowed[c];
                if (!((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                      (ch >= '0' && ch <= '9') || ch == '.' || ch == '-')) {
                    if (error && error_size) snprintf(error, error_size, "PREREQUISITE_MANIFEST_INVALID: an allow-listed host is malformed.");
                    goto done;
                }
                normalized[c] = (ch >= 'A' && ch <= 'Z') ? (char)(ch + ('a' - 'A')) : ch;
            }
            normalized[host_len] = '\0';
            if (h > 0) {
                size_t used = strlen(entry->allowed_hosts);
                if (used + 1 >= sizeof(entry->allowed_hosts)) {
                    if (error && error_size) snprintf(error, error_size, "PREREQUISITE_MANIFEST_INVALID: the allow-listed hosts are too long.");
                    goto done;
                }
                entry->allowed_hosts[used++] = ';';
                entry->allowed_hosts[used] = '\0';
            }
            size_t used = strlen(entry->allowed_hosts);
            if (used + host_len >= sizeof(entry->allowed_hosts)) {
                if (error && error_size) snprintf(error, error_size, "PREREQUISITE_MANIFEST_INVALID: the allow-listed hosts are too long.");
                goto done;
            }
            memcpy(entry->allowed_hosts + used, normalized, host_len + 1);
            if (strcmp(normalized, url_host) == 0) {
                snprintf(entry->host, sizeof(entry->host), "%s", normalized);
            }
        }
        if (!entry->host[0]) {
            if (error && error_size) snprintf(error, error_size, "PREREQUISITE_MANIFEST_INVALID: the artifact URL host is not allow-listed.");
            goto done;
        }
        for (size_t c = 0; c < 64; c++) {
            char ch = entry->sha256[c];
            if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') ||
                  (ch >= 'A' && ch <= 'F'))) {
                if (error && error_size) snprintf(error, error_size, "PREREQUISITE_MANIFEST_INVALID: an artifact SHA-256 is malformed.");
                goto done;
            }
        }
        entry->size_bytes = (uint64_t)size;
        out_list->total_bytes += entry->size_bytes;
        out_list->count++;
    }
    if (out_list->count == 0) {
        if (error && error_size) snprintf(error, error_size, "PREREQUISITE_MANIFEST_INVALID: no ready artifacts are available.");
        goto done;
    }
    {
        NkJsonNode *total_node = nk_json_obj_get(root, "total_download_bytes");
        int64_t total = 0;
        if (!nk_json_get_int64(total_node, &total) || total < 0 ||
            (uint64_t)total != out_list->total_bytes) {
            if (error && error_size) snprintf(error, error_size, "PREREQUISITE_MANIFEST_INVALID: declared download total does not match the artifact sizes.");
            goto done;
        }
    }
    ok = true;
done:
    if (root) nk_json_free(root);
    free(contents);
    if (file) fclose(file);
    return ok;
}

/* An MSYS2 package archive (.pkg.tar.*) must carry a "package" object in
 * installed.json (#3457, #3480), written by prereq_fetcher.py so the notices
 * step can identify copied LGPL/GPL DLLs without a pacman database. */
static bool prerequisite_needs_package_record(const PackagePrerequisite *item) {
    return item && strstr(item->filename, ".pkg.tar.") != NULL;
}

static bool bundle_join(char *out, size_t out_size, const char *root, const char *relative);
static bool bundle_relative_path_safe(const char *path);
static bool bundle_is_packed(const char *bundle_root);

#ifdef NK_PLAYER_STATE_TEST_SEAMS
NkEntryKind (*package_builder_inspect_entry)(const char *, uint64_t *) = nk_platform_inspect_entry;
#else
#define package_builder_inspect_entry nk_platform_inspect_entry
#endif

#ifdef NK_PLAYER_STATE_TEST_SEAMS
bool (*package_builder_folder_read_only)(const char *path) = nk_platform_folder_is_read_only;
#else
#define package_builder_folder_read_only nk_platform_folder_is_read_only
#endif

/* What the unpacking of a packed ZIP asks for the free space, and what puts a written file on
   the disk. */
#if defined(NK_PLAYER_UI_REGRESSION_TEST) || defined(NK_PLAYER_STATE_TEST_SEAMS)
bool (*package_builder_unpack_free_space)(const char *, uint64_t *) = nk_platform_available_disk_bytes;
bool (*package_builder_unpack_flush)(FILE *) = nk_platform_sync_file;
#else
#define package_builder_unpack_free_space nk_platform_available_disk_bytes
#define package_builder_unpack_flush nk_platform_sync_file
#endif

/* The default MSYS2 UCRT64 install (docs/SETUP.md, "PATH order"): on Windows the build
   and its preflight look in it after MSYS_PATH. Only their Windows branches read it. A test's
   own build of the player may define it, as NULL for none; no released build does (#5505). */
#ifndef PACKAGE_MSYS_DEFAULT_PREFIX
#define PACKAGE_MSYS_DEFAULT_PREFIX "C:/msys64/ucrt64"
#endif
#ifdef NK_PLAYER_STATE_TEST_SEAMS
const char *package_builder_msys_default_prefix = PACKAGE_MSYS_DEFAULT_PREFIX;
#else
#define package_builder_msys_default_prefix PACKAGE_MSYS_DEFAULT_PREFIX
#endif

/* Keep the worst finding, and the first one at that status. */
#if defined(__GNUC__)
static PackageToolsStatus tools_note(PackagePrerequisiteList *list, PackageToolsStatus status,
                                     const char *format, ...) __attribute__((format(printf, 3, 4)));
#endif
static PackageToolsStatus tools_note(PackagePrerequisiteList *list, PackageToolsStatus status,
                                     const char *format, ...) {
    if (status > list->status) {
        va_list args;
        va_start(args, format);
        vsnprintf(list->problem, sizeof(list->problem), format, args);
        va_end(args);
        list->status = status;
        list->cause = PACKAGE_TOOLS_CAUSE_NONE;
    }
    return status;
}

/* tools_note for a finding whose likely cause is known (#4562). */
static PackageToolsStatus tools_note_cause(PackagePrerequisiteList *list,
                                           PackageToolsStatus status, PackageToolsCause cause,
                                           const char *problem) {
    bool recorded = status > list->status;
    tools_note(list, status, "%s", problem);
    if (recorded) list->cause = cause;
    return status;
}

/* The size the download recorded for a file (prereq_fetcher.py, _checked_file_sizes), from
   the "file_sizes" of any pinned tool: a program a build runs belongs to another tool than
   the one whose check reads it. A record written before #5224 has none, and the file is
   checked for presence alone. prerequisite_inventory_valid has checked every value. */
static bool prerequisite_recorded_size(const PackagePrerequisiteList *list,
                                       const NkJsonNode *installed, const char *relative,
                                       uint64_t *out) {
    for (size_t i = 0; i < list->count; ++i) {
        const NkJsonNode *sizes = nk_json_obj_get(nk_json_obj_get(installed, list->items[i].id),
                                                  "file_sizes");
        if (!nk_json_is_object(sizes)) continue;
        for (size_t j = 0; j < sizes->u.obj.count; ++j) {
            int64_t value = 0;
            if (nk_platform_compare_file_names(sizes->u.obj.members[j].key, relative) == 0 &&
                nk_json_get_int64(sizes->u.obj.members[j].val, &value)) {
                *out = (uint64_t)value;
                return true;
            }
        }
    }
    return false;
}

/* One listed file below the tools root. Every folder on its way is inspected without
   following a link or junction, so a file that passes is inside the root. The download
   (tools/nk_core/prereq_fetcher.py, _merge_staged_tree) replaces a missing or empty file
   and makes a missing folder, so those are INCOMPLETE. It refuses a folder where a file
   belongs and a file where a folder belongs (INSTALL_PATH_CONFLICT), and it writes through
   a link, so the same link would be found again: those are BLOCKED. A file whose size
   differs from the one the download recorded was cut short or changed since, and the
   download replaces it too (#5224). */
static PackageToolsStatus prerequisite_file(PackagePrerequisiteList *list, const char *root,
                                            const char *relative, const NkJsonNode *installed) {
    char path[NK_MAX_PATH];
    if (!bundle_relative_path_safe(relative))
        return tools_note(list, PACKAGE_TOOLS_INCOMPLETE,
                          "installed.json lists a file outside the build tools: %.200s",
                          relative ? relative : "(not a name)");
    if (!bundle_join(path, sizeof(path), root, relative))
        return tools_note(list, PACKAGE_TOOLS_UNCHECKED, "the path of %.200s is too long", relative);
    char sep = nk_platform_path_separator();
    char *start = path + strlen(root) + 1;
    char *part = start;
    for (;;) {
        char *end = strchr(part, sep);
        if (end) *end = '\0';
        int shown = (int)strlen(start);
        uint64_t size = 0;
        NkEntryKind kind = package_builder_inspect_entry(path, &size);
        if (kind == NK_ENTRY_UNKNOWN)
            return tools_note(list, PACKAGE_TOOLS_UNCHECKED, "%.*s could not be read", shown, relative);
        if (kind == NK_ENTRY_MISSING)
            return tools_note(list, PACKAGE_TOOLS_INCOMPLETE, "%.*s is missing", shown, relative);
        if (!end) {
            if (kind == NK_ENTRY_FILE) {
                uint64_t recorded = 0;
                if (!size)
                    return tools_note(list, PACKAGE_TOOLS_INCOMPLETE, "%s is empty", relative);
                if (prerequisite_recorded_size(list, installed, relative, &recorded) &&
                    size != recorded)
                    return tools_note(list, PACKAGE_TOOLS_INCOMPLETE, "%s has the wrong size",
                                      relative);
                return PACKAGE_TOOLS_OK;
            }
            return tools_note(list, PACKAGE_TOOLS_BLOCKED, kind == NK_ENTRY_DIRECTORY
                              ? "%s is a folder where a file belongs"
                              : "%s is a link, junction or special file where a file belongs",
                              relative);
        }
        if (kind != NK_ENTRY_DIRECTORY)
            return tools_note(list, PACKAGE_TOOLS_BLOCKED, kind == NK_ENTRY_FILE
                              ? "%.*s is a file where a folder belongs"
                              : "%.*s is a link or junction; only the whole build tools folder "
                                "may be moved", shown, relative);
        *end = sep;
        part = end + 1;
    }
}

/* Bound the complete inventory before any payload lookup. The JSON reader
   already rejects duplicate keys in the DLL map. A record the installer could not
   have written is damaged, and the download writes a new one; a record past the
   player's own limits is not damage (a download would write it again), so it is
   UNCHECKED, never a download offer. */
static bool prerequisite_inventory_valid(const NkJsonNode *installed,
                                          PackagePrerequisiteList *list) {
    size_t total = 0;
    for (size_t i = 0; i < list->count; ++i) {
        const char *id = list->items[i].id;
        const NkJsonNode *record = nk_json_obj_get(installed, id);
        const NkJsonNode *dlls = nk_json_obj_get(nk_json_obj_get(record, "package"), "dlls");
        const NkJsonNode *notices = nk_json_obj_get(record, "notices");
        size_t count = nk_json_array_count(notices);
        size_t entries = count + (nk_json_is_object(dlls) ? dlls->u.obj.count : 0);
        total += entries;
        if (entries > 64 || total > 256) {
            tools_note_cause(list, PACKAGE_TOOLS_UNCHECKED, PACKAGE_TOOLS_CAUSE_RECORD_UNCHECKABLE,
                             "installed.json lists more files than the player checks (64 a "
                             "tool, 256 in all)");
            return false;
        }
        if (notices && !nk_json_is_array(notices)) {
            tools_note(list, PACKAGE_TOOLS_INCOMPLETE, "installed.json is damaged: %s", id);
            return false;
        }
        const NkJsonNode *sizes = nk_json_obj_get(record, "file_sizes");
        bool sizes_bad = sizes && !nk_json_is_object(sizes);
        for (size_t j = 0; !sizes_bad && sizes && j < sizes->u.obj.count; ++j) {
            int64_t value = 0;
            sizes_bad = !nk_json_get_int64(sizes->u.obj.members[j].val, &value) || value < 0;
        }
        if (sizes_bad) {
            tools_note(list, PACKAGE_TOOLS_INCOMPLETE, "installed.json is damaged: %s", id);
            return false;
        }
        for (size_t j = 0; j < count; ++j) {
            const char *name = nk_json_get_string(nk_json_array_get(notices, j));
            bool bad = !name || strncmp(name, "notices/", 8) || strncmp(name + 8, id, strlen(id)) ||
                       name[8 + strlen(id)] != '/' || !bundle_relative_path_safe(name);
            for (size_t k = 0; !bad && k < j; ++k) {
                const char *other = nk_json_get_string(nk_json_array_get(notices, k));
                bad = nk_platform_compare_file_names(name, other) == 0;
            }
            if (bad) {
                tools_note(list, PACKAGE_TOOLS_INCOMPLETE,
                           "installed.json is damaged: a notice of %s", id);
                return false;
            }
        }
    }
    return true;
}

#define PACKAGE_GCC_PATH "msys64/ucrt64/bin/gcc"
#define PACKAGE_MAKE_PATH "msys64/ucrt64/bin/mingw32-make"

bool package_builder_gcc_version_folder(const char *package_version, char *out, size_t out_size) {
    if (!package_version || !out || !out_size) return false;
    const char *version = package_version;
    size_t epoch = strspn(version, "0123456789");
    if (epoch && (version[epoch] == '~' || version[epoch] == ':')) version += epoch + 1;
    size_t len = strcspn(version, "-");
    if (!len || len >= out_size || strspn(version, "0123456789.") != len ||
        version[0] == '.' || version[len - 1] == '.') return false;
    for (size_t i = 1; i < len; ++i)
        if (version[i] == '.' && version[i - 1] == '.') return false;
    memcpy(out, version, len);
    out[len] = '\0';
    return true;
}

/* Every file one tool's record lists, then, for a download, the programs a C build runs:
   the MSYS2 record inventories DLLs, not those. The check goes on past a missing file, so
   something a download cannot replace is found even behind one it can. */
static PackageToolsStatus prerequisite_files(PackagePrerequisiteList *list, const char *root,
                                              const PackagePrerequisite *item,
                                              const NkJsonNode *installed,
                                              const NkJsonNode *record, bool downloaded,
                                              bool packed) {
    PackageToolsStatus worst = PACKAGE_TOOLS_OK;
#define PREREQUISITE_FILE_CHECK(relative) do { \
        PackageToolsStatus found_ = prerequisite_file(list, root, (relative), installed); \
        if (found_ > worst) worst = found_; \
        if (worst == PACKAGE_TOOLS_UNCHECKED) return worst; \
    } while (0)
    const NkJsonNode *pkg = nk_json_obj_get(record, "package");
    if (pkg || prerequisite_needs_package_record(item)) {
        const NkJsonNode *dlls = nk_json_obj_get(pkg, "dlls");
        if (!nk_json_is_object(dlls))
            return tools_note(list, PACKAGE_TOOLS_INCOMPLETE,
                              "installed.json has no file list for %s", item->id);
        for (size_t i = 0; i < dlls->u.obj.count; ++i) {
            char relative[NK_MAX_PATH];
            int n = snprintf(relative, sizeof(relative), "msys64/%s", dlls->u.obj.members[i].key);
            if (n < 0 || (size_t)n >= sizeof(relative))
                return tools_note(list, PACKAGE_TOOLS_INCOMPLETE,
                                  "installed.json is damaged: a file of %s", item->id);
            /* Packed (#4266): package_builder_unpack_tools checks each one. */
            if (!packed) PREREQUISITE_FILE_CHECK(relative);
        }
    }
    const NkJsonNode *notices = nk_json_obj_get(record, "notices");
    for (size_t i = 0; i < nk_json_array_count(notices); ++i)
        PREREQUISITE_FILE_CHECK(nk_json_get_string(nk_json_array_get(notices, i)));
    if (downloaded && !strcmp(item->id, "mingw-w64-ucrt-x86_64-gcc")) {
        const char *version = nk_json_get_string(nk_json_obj_get(record, "version"));
        if (!version) version = item->version;
        char folder[sizeof(item->version)];
        /* The pinned version always reads (test_package_builder ties the two), so one
           that does not is no reason to download the same version again. */
        if (!package_builder_gcc_version_folder(version, folder, sizeof(folder))) {
            char problem[128];
            snprintf(problem, sizeof(problem),
                     "installed.json gives GCC version %.47s, which the player cannot read",
                     version);
            return tools_note_cause(list, PACKAGE_TOOLS_UNCHECKED,
                                    PACKAGE_TOOLS_CAUSE_RECORD_UNCHECKABLE, problem);
        }
        char cc1[160], collect[160];
        const char *dir = "msys64/ucrt64/lib/gcc/x86_64-w64-mingw32";
        snprintf(cc1, sizeof(cc1), "%s/%s/cc1.exe", dir, folder);
        snprintf(collect, sizeof(collect), "%s/%s/collect2.exe", dir, folder);
        const char *programs[] = {
            PACKAGE_GCC_PATH ".exe", cc1, collect,
            "msys64/ucrt64/x86_64-w64-mingw32/bin/as.exe",
            "msys64/ucrt64/x86_64-w64-mingw32/bin/ld.exe",
            PACKAGE_MAKE_PATH ".exe"
        };
        for (size_t i = 0; i < sizeof(programs) / sizeof(programs[0]); ++i)
            PREREQUISITE_FILE_CHECK(programs[i]);
    }
#undef PREREQUISITE_FILE_CHECK
    return worst;
}

/* A folder the record says holds the payload, inspected when the record is gone. */
static void prerequisite_payload_folder(PackagePrerequisiteList *list, const char *root_path,
                                        const char *name) {
    char path[NK_MAX_PATH];
    uint64_t size = 0;
    if (!bundle_join(path, sizeof(path), root_path, name)) {
        tools_note(list, PACKAGE_TOOLS_UNCHECKED, "%s could not be read", name);
        return;
    }
    NkEntryKind kind = package_builder_inspect_entry(path, &size);
    if (kind == NK_ENTRY_UNKNOWN) tools_note(list, PACKAGE_TOOLS_UNCHECKED, "%s could not be read", name);
    else if (kind == NK_ENTRY_DIRECTORY)
        tools_note(list, PACKAGE_TOOLS_INCOMPLETE, "installed.json is missing beside %s", name);
    else if (kind != NK_ENTRY_MISSING)
        tools_note(list, PACKAGE_TOOLS_BLOCKED, kind == NK_ENTRY_FILE
                   ? "%s is a file where a folder belongs"
                   : "%s is a link or junction; only the whole build tools folder may be moved",
                   name);
}

static void mark_prerequisites(PackagePrerequisiteList *list, const char *root_path,
                               bool downloaded) {
    const bool packed = !downloaded && bundle_is_packed(root_path);
    list->status = PACKAGE_TOOLS_OK;
    list->problem[0] = '\0';
    list->cause = PACKAGE_TOOLS_CAUSE_NONE;
    for (size_t i = 0; i < list->count; i++) list->items[i].installed = false;
    char path[NK_MAX_PATH];
    uint64_t size = 0;
    NkEntryKind kind = package_builder_inspect_entry(root_path, &size);
    if (kind == NK_ENTRY_OTHER) {
        /* A player who moved the whole tools folder to another drive leaves a link or
           junction in its place. The build and the download both go through it, so the
           folder it names is the tools folder, and below it nothing is followed: every file
           the check passes is inside that folder. */
        kind = nk_platform_inspect_target(root_path, &size);
        if (kind == NK_ENTRY_MISSING) {
            tools_note_cause(list, PACKAGE_TOOLS_BLOCKED, PACKAGE_TOOLS_CAUSE_LINK_TARGET_MISSING,
                             "the build tools folder is a link or junction to a folder that "
                             "cannot be found; is its drive connected?");
            return;
        }
        if (kind == NK_ENTRY_FILE) kind = NK_ENTRY_OTHER;
    }
    if (kind == NK_ENTRY_UNKNOWN) {
        tools_note(list, PACKAGE_TOOLS_UNCHECKED, "the build tools folder could not be read");
        return;
    }
    if (kind == NK_ENTRY_MISSING) return;
    if (kind != NK_ENTRY_DIRECTORY) {
        tools_note(list, PACKAGE_TOOLS_BLOCKED, "the build tools folder is not a folder");
        return;
    }
    if (!bundle_join(path, sizeof(path), root_path, "installed.json")) {
        tools_note(list, PACKAGE_TOOLS_UNCHECKED, "the build tools folder's path is too long");
        return;
    }
    kind = package_builder_inspect_entry(path, &size);
    if (kind == NK_ENTRY_UNKNOWN) {
        tools_note(list, PACKAGE_TOOLS_UNCHECKED, "installed.json could not be read");
        return;
    }
    if (kind == NK_ENTRY_MISSING) {
        /* A partial removal may lose the record first. No payload at all
           leaves a clean system-toolchain install alone. */
        prerequisite_payload_folder(list, root_path, "msys64");
        if (list->status != PACKAGE_TOOLS_UNCHECKED)
            prerequisite_payload_folder(list, root_path, "python");
        return;
    }
    if (kind != NK_ENTRY_FILE) {
        /* The download replaces the record with os.replace, which cannot replace a folder. */
        tools_note(list, PACKAGE_TOOLS_BLOCKED, kind == NK_ENTRY_DIRECTORY
                   ? "installed.json is a folder where a file belongs"
                   : "installed.json is a link, junction or special file where a file belongs");
        return;
    }
    if (!size || size > 2 * 1024 * 1024) {
        tools_note(list, PACKAGE_TOOLS_INCOMPLETE, size ? "installed.json is too large"
                                                        : "installed.json is empty");
        return;
    }
    FILE *file = nk_platform_open_regular_file(path);
    if (!file) {
        tools_note(list, PACKAGE_TOOLS_UNCHECKED, "installed.json could not be read");
        return;
    }
    char *contents = (char *)malloc((size_t)size);
    bool read_ok = contents && fread(contents, 1, (size_t)size, file) == size &&
                   fgetc(file) == EOF && !ferror(file);
    fclose(file);
    if (!read_ok) {
        free(contents);
        tools_note(list, PACKAGE_TOOLS_UNCHECKED, "installed.json could not be read");
        return;
    }
    char parse_error[128];
    NkJsonNode *root = nk_json_parse(contents, (size_t)size, parse_error, sizeof(parse_error));
    free(contents);
    NkJsonNode *installed = nk_json_obj_get(root, "installed");
    if (!nk_json_is_object(installed)) {
        tools_note(list, PACKAGE_TOOLS_INCOMPLETE, "installed.json is damaged");
        if (root) nk_json_free(root);
        return;
    }
    if (!prerequisite_inventory_valid(installed, list)) {
        nk_json_free(root);
        return;
    }
    for (size_t i = 0; i < list->count; i++) {
        PackagePrerequisite *item = &list->items[i];
        NkJsonNode *record = nk_json_obj_get(installed, item->id);
        PackageToolsStatus status = nk_json_is_object(record)
            ? prerequisite_files(list, root_path, item, installed, record, downloaded, packed)
            : tools_note(list, PACKAGE_TOOLS_INCOMPLETE, "installed.json has no entry for %s",
                         item->id);
        if (status == PACKAGE_TOOLS_UNCHECKED) break;
        if (status != PACKAGE_TOOLS_OK) continue;
        item->installed = true;
        NkJsonNode *version = nk_json_obj_get(record, "version");
        NkJsonNode *license = nk_json_obj_get(record, "license");
        const char *version_value = nk_json_get_string(version);
        const char *license_value = nk_json_get_string(license);
        if (version_value && strlen(version_value) < sizeof(item->version))
            snprintf(item->version, sizeof(item->version), "%s", version_value);
        if (license_value && strlen(license_value) < sizeof(item->license))
            snprintf(item->license, sizeof(item->license), "%s", license_value);
        NkJsonNode *notices = nk_json_obj_get(record, "notices");
        const char *notice = nk_json_get_string(nk_json_array_get(notices, 0));
        if (notice && strlen(notice) < sizeof(item->notice_path)) {
            snprintf(item->notice_path, sizeof(item->notice_path), "%s", notice);
        }
    }
    nk_json_free(root);
}

void package_builder_mark_prerequisites_installed_at(PackagePrerequisiteList *list,
                                                      const char *prerequisites_root) {
    if (list && prerequisites_root && *prerequisites_root)
        mark_prerequisites(list, prerequisites_root, false);
}

void package_builder_mark_prerequisites_installed(PackagePrerequisiteList *list,
                                                   const char *data_root) {
    if (!list || !data_root || !data_root[0]) return;
    char root[NK_MAX_PATH];
    if (!bundle_join(root, sizeof(root), data_root, "prerequisites")) {
        for (size_t i = 0; i < list->count; i++) list->items[i].installed = false;
        list->status = PACKAGE_TOOLS_OK;
        tools_note(list, PACKAGE_TOOLS_UNCHECKED, "the build tools folder's path is too long");
        return;
    }
    mark_prerequisites(list, root, true);
}

PackageToolsStatus package_builder_per_user_tools_status(const char *cli_path, const char *data_root,
                                                         char *problem, size_t problem_size,
                                                         PackageToolsCause *cause) {
    PackagePrerequisiteList list;
    if (problem && problem_size) problem[0] = '\0';
    if (cause) *cause = PACKAGE_TOOLS_CAUSE_NONE;
    if (!cli_path || !*cli_path || !data_root || !*data_root ||
        !package_builder_load_prerequisites(cli_path, &list, NULL, 0)) return PACKAGE_TOOLS_OK;
    package_builder_mark_prerequisites_installed(&list, data_root);
    if (problem && problem_size) snprintf(problem, problem_size, "%s", list.problem);
    if (cause) *cause = list.cause;
    return list.status;
}

/* ---- Bundled prerequisites (#1285) ---------------------------------------
 * A release zip carries the pinned tree in prereqs/ beside bin/ and source/.
 * It is checked against the pinned manifest the same release ships: no file
 * contents are hashed here (about 730 files and 130 MB), so a build starts at
 * once, but every inventory entry must exist with its exact size, which catches
 * a partial extraction, a quarantined or truncated file and a tree left over
 * from another release. */

#define PACKAGE_BUNDLE_RECORD "installed.json"
#define PACKAGE_BUNDLE_INVENTORY "bundle-inventory.txt"
/* In the prereqs/ of a ZIP that holds its tools packed (#4266): what is packed, file by file. */
#define UNPACK_LIST "unpack-list.txt"
#define PACKAGE_BUNDLE_FIX " Extract the release zip again into a short folder path and keep its bin, source and prereqs folders together."
/* The bundle's MSYS2 UCRT64 prefix, which a bundle build names as its VULKAN_SDK
 * (#4199), and the Vulkan header and loader import library the title build needs
 * there: the mingw-w64-ucrt-x86_64-vulkan-headers and -vulkan-loader packages. */
#define PACKAGE_BUNDLE_UCRT64_PREFIX "msys64/ucrt64"
#define PACKAGE_BUNDLE_VULKAN_HEADER PACKAGE_BUNDLE_UCRT64_PREFIX "/include/vulkan/vulkan.h"
#define PACKAGE_BUNDLE_VULKAN_IMPORT_LIB PACKAGE_BUNDLE_UCRT64_PREFIX "/lib/libvulkan-1.dll.a"

static PackageBundleStatus bundle_invalid(char *error, size_t error_size,
                                          const char *detail, const char *subject) {
    if (error && error_size) {
        snprintf(error, error_size, "PREREQUISITE_BUNDLE_INVALID: %s%s%s.%s",
                 detail, subject ? ": " : "", subject ? subject : "", PACKAGE_BUNDLE_FIX);
    }
    return PACKAGE_BUNDLE_INVALID;
}

static bool bundle_join(char *out, size_t out_size, const char *root, const char *relative) {
    char separator = nk_platform_path_separator();
    unsigned int flags = separator != '/' ?
        NK_SHARED_PATH_NORMALIZE_FORWARD_SLASHES : 0u;
    return nk_shared_path_join(out, out_size, root, relative, separator,
                               NK_SHARED_PATH_JOIN_ALWAYS, flags);
}

static bool bundle_is_packed(const char *bundle_root) {
    char path[NK_MAX_PATH];
    return bundle_join(path, sizeof(path), bundle_root, UNPACK_LIST) && nk_platform_file_exists(path);
}

/* Relative, '/'-separated, with no empty, "." or ".." segment. */
static bool relative_path_plain(const char *path) {
    const char *segment = path;
    for (;;) {
        const char *end = strchr(segment, '/');
        size_t len = end ? (size_t)(end - segment) : strlen(segment);
        if (!len || segment[len - 1] == '.' || segment[len - 1] == ' ') return false;
        for (size_t i = 0; i < len; i++) {
            unsigned char ch = (unsigned char)segment[i];
            if (ch < 0x20 || ch == 0x7f || ch == '\\' || ch == ':') return false;
        }
        if (!end) return true;
        segment = end + 1;
    }
}

/* An inventory path is a plain one inside python/, msys64/ or notices/. */
static bool bundle_relative_path_safe(const char *path) {
    return (strncmp(path, "python/", 7) == 0 || strncmp(path, "msys64/", 7) == 0 ||
            strncmp(path, "notices/", 8) == 0) && relative_path_plain(path);
}

static bool bundle_sha256_equal(const char *left, const char *right) {
    if (!left || !right || strlen(left) != 64 || strlen(right) != 64) return false;
    for (size_t i = 0; i < 64; i++) {
        if (tolower((unsigned char)left[i]) != tolower((unsigned char)right[i])) return false;
    }
    return true;
}

static char *bundle_read_file(const char *path, long max_size, long *out_size) {
    unsigned char *contents = NULL;
    size_t size = 0;
    if (max_size <= 0 ||
        nk_read_file_bounded(path, (size_t)max_size, &contents, &size) != NK_READ_FILE_OK) {
        return NULL;
    }
    if (size == 0) {
        free(contents);
        return NULL;
    }
    *out_size = (long)size;
    return (char *)contents;
}

bool package_builder_bundled_prerequisites_root(const char *install_root,
                                                char *out_root, size_t out_size) {
    char candidate[NK_MAX_PATH];
    if (out_root && out_size) out_root[0] = '\0';
    if (!install_root || !install_root[0] || !out_root || out_size == 0) return false;
    size_t len = strlen(install_root);
    bool has_sep = install_root[len - 1] == '/' || install_root[len - 1] == '\\';
    char sep[2] = { nk_platform_path_separator(), '\0' };
    int n = snprintf(candidate, sizeof(candidate), "%s%s..%cprereqs", install_root,
                     has_sep ? "" : sep, nk_platform_path_separator());
    if (n < 0 || (size_t)n >= sizeof(candidate)) return false;
    if (nk_platform_absolute_path(candidate, out_root, out_size)) return true;
    if ((size_t)n >= out_size) return false;
    memcpy(out_root, candidate, (size_t)n + 1);
    return true;
}

static PackageBundleStatus bundle_check_inventory(const char *bundle_root,
                                                  int64_t expected_files,
                                                  int64_t expected_bytes,
                                                  char *error, size_t error_size) {
    char path[NK_MAX_PATH];
    char line[1024];
    char subject[300];
    int64_t files = 0;
    uint64_t bytes = 0;
    if (!bundle_join(path, sizeof(path), bundle_root, PACKAGE_BUNDLE_INVENTORY)) {
        return bundle_invalid(error, error_size, "the folder path is too long", NULL);
    }
    FILE *inventory = nk_fopen_utf8(path, "rb");
    if (!inventory) {
        return bundle_invalid(error, error_size, "the file inventory is missing",
                              PACKAGE_BUNDLE_INVENTORY);
    }
    PackageBundleStatus status = PACKAGE_BUNDLE_VALID;
    while (fgets(line, sizeof(line), inventory)) {
        size_t len = strlen(line);
        if (len == sizeof(line) - 1 && line[len - 1] != '\n') {
            status = bundle_invalid(error, error_size, "an inventory line is too long", NULL);
            break;
        }
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        /* "<64 hex SHA-256> <decimal size> <relative path>" */
        char *size_text = line + 64;
        char *end = NULL;
        bool hex_ok = len > 66 && *size_text == ' ';
        for (size_t i = 0; hex_ok && i < 64; i++) hex_ok = isxdigit((unsigned char)line[i]) != 0;
        unsigned long long size = 0;
        if (hex_ok && isdigit((unsigned char)size_text[1])) {
            errno = 0;
            size = strtoull(size_text + 1, &end, 10);
        }
        if (!hex_ok || !end || errno != 0 || *end != ' ' || !bundle_relative_path_safe(end + 1)) {
            snprintf(subject, sizeof(subject), "line %lld", (long long)files + 1);
            status = bundle_invalid(error, error_size, "an inventory line is malformed", subject);
            break;
        }
        const char *relative = end + 1;
        snprintf(subject, sizeof(subject), "%s", relative);
        if (!bundle_join(path, sizeof(path), bundle_root, relative)) {
            status = bundle_invalid(error, error_size, "a bundled path is too long", subject);
            break;
        }
        int64_t actual = nk_platform_get_file_size(path);
        /* A directory reports size 0, so only an empty file needs the type check. */
        if (actual < 0 || (size == 0 && !nk_platform_file_exists(path))) {
            status = bundle_invalid(error, error_size, "a bundled file is missing", subject);
            break;
        }
        if ((unsigned long long)actual != size) {
            status = bundle_invalid(error, error_size, "a bundled file has the wrong size", subject);
            break;
        }
        if (bytes > UINT64_MAX - size) {
            status = bundle_invalid(error, error_size, "the inventory byte total overflows", NULL);
            break;
        }
        bytes += size;
        files++;
    }
    if (status == PACKAGE_BUNDLE_VALID && ferror(inventory)) {
        status = bundle_invalid(error, error_size, "the file inventory could not be read",
                                PACKAGE_BUNDLE_INVENTORY);
    }
    fclose(inventory);
    if (status == PACKAGE_BUNDLE_VALID &&
        (files != expected_files || expected_bytes < 0 || bytes != (uint64_t)expected_bytes)) {
        snprintf(subject, sizeof(subject), "%lld files and %llu bytes listed, %lld and %lld recorded",
                 (long long)files, (unsigned long long)bytes,
                 (long long)expected_files, (long long)expected_bytes);
        status = bundle_invalid(error, error_size, "the file inventory does not match its record", subject);
    }
    return status;
}

PackageBundleStatus package_builder_check_bundled_prerequisites(
    const char *bundle_root, const PackagePrerequisiteList *pinned,
    char *error, size_t error_size) {
    char path[NK_MAX_PATH];
    char parse_error[160];
    long size = 0;
    if (error && error_size) error[0] = '\0';
    if (!bundle_root || !bundle_root[0] || !nk_platform_dir_exists(bundle_root)) {
        return PACKAGE_BUNDLE_ABSENT;
    }
    if (!pinned || pinned->count == 0) {
        return bundle_invalid(error, error_size, "the pinned manifest lists no artifacts", NULL);
    }
    if (!bundle_join(path, sizeof(path), bundle_root, PACKAGE_BUNDLE_RECORD)) {
        return bundle_invalid(error, error_size, "the folder path is too long", NULL);
    }
    char *contents = bundle_read_file(path, 2L * 1024L * 1024L, &size);
    if (!contents) {
        return bundle_invalid(error, error_size, "the bundle record is missing or unreadable",
                              PACKAGE_BUNDLE_RECORD);
    }
    NkJsonNode *root = nk_json_parse(contents, (size_t)size, parse_error, sizeof(parse_error));
    free(contents);
    NkJsonNode *bundle = nk_json_obj_get(root, "bundle");
    NkJsonNode *installed = nk_json_obj_get(root, "installed");
    int64_t schema = 0;
    int64_t bundle_schema = 0;
    int64_t file_count = 0;
    int64_t unpacked_bytes = 0;
    PackageBundleStatus status = PACKAGE_BUNDLE_VALID;
    if (!root || !nk_json_is_object(root) ||
        !nk_json_get_int64(nk_json_obj_get(root, "schema_version"), &schema) || schema != 1 ||
        !nk_json_is_object(bundle) ||
        !nk_json_get_int64(nk_json_obj_get(bundle, "schema_version"), &bundle_schema) ||
        bundle_schema != 1 ||
        !nk_json_get_string(nk_json_obj_get(bundle, "inventory")) ||
        strcmp(nk_json_get_string(nk_json_obj_get(bundle, "inventory")), PACKAGE_BUNDLE_INVENTORY) != 0 ||
        !nk_json_get_int64(nk_json_obj_get(bundle, "file_count"), &file_count) || file_count <= 0 ||
        !nk_json_get_int64(nk_json_obj_get(bundle, "unpacked_bytes"), &unpacked_bytes) ||
        unpacked_bytes <= 0 || !nk_json_is_object(installed)) {
        status = bundle_invalid(error, error_size, "the bundle record is not a schema 1 bundle record",
                                PACKAGE_BUNDLE_RECORD);
    }
    /* Exactly the pinned artifacts, each with the pinned version, size and SHA-256. */
    if (status == PACKAGE_BUNDLE_VALID && installed->u.obj.count != pinned->count) {
        status = bundle_invalid(error, error_size,
                                "the bundle does not hold exactly the pinned artifacts", PACKAGE_BUNDLE_RECORD);
    }
    for (size_t i = 0; status == PACKAGE_BUNDLE_VALID && i < pinned->count; i++) {
        const PackagePrerequisite *item = &pinned->items[i];
        NkJsonNode *record = nk_json_obj_get(installed, item->id);
        const char *version = nk_json_get_string(nk_json_obj_get(record, "version"));
        const char *digest = nk_json_get_string(nk_json_obj_get(record, "sha256"));
        int64_t record_size = 0;
        if (!nk_json_is_object(record)) {
            status = bundle_invalid(error, error_size, "a pinned artifact is not bundled", item->id);
        } else if (!version || strcmp(version, item->version) != 0 ||
                   !bundle_sha256_equal(digest, item->sha256) ||
                   !nk_json_get_int64(nk_json_obj_get(record, "size_bytes"), &record_size) ||
                   record_size < 0 || (uint64_t)record_size != item->size_bytes) {
            status = bundle_invalid(error, error_size,
                                    "a bundled artifact differs from the pinned manifest", item->id);
        }
    }
    if (root) nk_json_free(root);
    if (status != PACKAGE_BUNDLE_VALID) return status;
    /* The files of a packed ZIP are checked as they are unpacked (#4266), and again below in the
       unpacked folder, which holds the inventory. */
    if (bundle_is_packed(bundle_root)) return PACKAGE_BUNDLE_VALID;
    return bundle_check_inventory(bundle_root, file_count, unpacked_bytes, error, error_size);
}

static int ascii_ncasecmp(const char *left, const char *right, size_t count) {
    for (size_t i = 0; i < count; i++) {
        unsigned char a = (unsigned char)left[i];
        unsigned char b = (unsigned char)right[i];
        if (a >= 'A' && a <= 'Z') a = (unsigned char)(a + ('a' - 'A'));
        if (b >= 'A' && b <= 'Z') b = (unsigned char)(b + ('a' - 'A'));
        if (a != b) return (int)a - (int)b;
        if (!a) return 0;
    }
    return 0;
}

bool package_http_type_matches(const PackageHttpResponse *response, const char *expected) {
    const char *type = response->media_type;
    if (!*type) return true;
    type += strspn(type, " \t");
    size_t n = strcspn(type, ";");
    while (n && (type[n - 1] == ' ' || type[n - 1] == '\t')) n--;
    return n == strlen(expected) && ascii_ncasecmp(type, expected, n) == 0;
}

static bool allowed_url(const char *url, const char *allowed_hosts) {
    char host[128];
    if (!prerequisite_url_host(url, host, sizeof(host)) || !allowed_hosts) return false;
    const char *cur = allowed_hosts;
    while (*cur) {
        const char *end = strchr(cur, ';');
        size_t len = end ? (size_t)(end - cur) : strlen(cur);
        if (len == strlen(host) && ascii_ncasecmp(cur, host, len) == 0) return true;
        if (!end) break;
        cur = end + 1;
    }
    return false;
}

bool package_builder_url_allowed(const char *url, const char *allowed_hosts) {
    return allowed_url(url, allowed_hosts);
}

/* The answer package_http_open_following hands back: the hop it ended on, and the URL that
   hop answered or redirected to, which response->final_url points into. */
typedef struct {
    PackageHttpHop hop;
    char final_url[2048];   /* the size WinHTTP's transport keeps */
} PackageHttpFollowed;

static bool followed_read(void *context, unsigned char *buffer, size_t capacity,
                          size_t *bytes_read) {
    PackageHttpFollowed *followed = (PackageHttpFollowed *)context;
    if (!followed || !followed->hop.read) {
        if (bytes_read) *bytes_read = 0;
        return false;
    }
    return followed->hop.read(followed->hop.context, buffer, capacity, bytes_read);
}

static void hop_close(PackageHttpHop *hop) {
    if (hop->close) hop->close(hop->context);
    memset(hop, 0, sizeof(*hop));
}

static void followed_close(void *context) {
    PackageHttpFollowed *followed = (PackageHttpFollowed *)context;
    if (!followed) return;
    hop_close(&followed->hop);
    free(followed);
}

/* Hands followed back as the response: the caller reads and closes it. */
static bool followed_response(PackageHttpFollowed *followed, PackageHttpResponse *response,
                              bool has_content_length) {
    response->final_url = followed->final_url;
    response->http_status = followed->hop.status;
    memcpy(response->media_type, followed->hop.media_type, sizeof(response->media_type));
    response->has_content_length = has_content_length && followed->hop.has_content_length;
    response->content_length = response->has_content_length ? followed->hop.content_length : 0u;
    response->context = followed;
    response->read = followed_read;
    response->close = followed_close;
    return true;
}

static const char k_request_cancelled[] = "refused: the request was canceled";
/* A cancel that came after the request may have been sent: no refusal, which means that nothing was. */
static const char k_request_ended[] = "the request was cancelled";
static bool http_cancel_requested(PackageHttpCancel *cancel);

/* WinHTTP's error numbers, from Microsoft's "Error Messages (Winhttp.h)" reference: written here
   so that a host without WinHTTP can test the words, and checked against winhttp.h where the
   transport is built. */
enum {
    NK_WINHTTP_TIMEOUT = 12002,
    NK_WINHTTP_NAME_NOT_RESOLVED = 12007,
    NK_WINHTTP_CANNOT_CONNECT = 12029,
    NK_WINHTTP_CONNECTION_ERROR = 12030,
    NK_WINHTTP_SECURE_CERT_DATE_INVALID = 12037,
    NK_WINHTTP_SECURE_CERT_CN_INVALID = 12038,
    NK_WINHTTP_SECURE_INVALID_CA = 12045,
    NK_WINHTTP_SECURE_CERT_REV_FAILED = 12057,
    NK_WINHTTP_SECURE_INVALID_CERT = 12169,
    NK_WINHTTP_SECURE_CERT_REVOKED = 12170,
    NK_WINHTTP_SECURE_FAILURE = 12175,
    NK_WINHTTP_SECURE_CERT_WRONG_USAGE = 12179
};

const char *package_http_winhttp_failure(uint32_t error, char *text, size_t text_size) {
    switch (error) {
        case NK_WINHTTP_TIMEOUT:
            return "the request timed out";
        case NK_WINHTTP_NAME_NOT_RESOLVED:
            return "the host name was not found";
        case NK_WINHTTP_CANNOT_CONNECT:
            return "the connection was refused or the host could not be reached";
        case NK_WINHTTP_CONNECTION_ERROR:
            return "the connection was closed";
        case NK_WINHTTP_SECURE_CERT_DATE_INVALID:
        case NK_WINHTTP_SECURE_CERT_CN_INVALID:
        case NK_WINHTTP_SECURE_INVALID_CA:
        case NK_WINHTTP_SECURE_CERT_REV_FAILED:
        case NK_WINHTTP_SECURE_INVALID_CERT:
        case NK_WINHTTP_SECURE_CERT_REVOKED:
        case NK_WINHTTP_SECURE_FAILURE:
        case NK_WINHTTP_SECURE_CERT_WRONG_USAGE:
            return "the host's certificate was not accepted";
        default:
            break;
    }
    if (!text || text_size == 0u) return "WinHTTP failed";
    snprintf(text, text_size, "WinHTTP error %lu", (unsigned long)error);
    return text;
}

void package_http_winhttp_open_failure(PackageHttpResponse *response, bool cancelled,
                                       int http_status, uint32_t error) {
    if (cancelled) {
        /* The request may already have been sent. */
        response->failure = k_request_ended;
    } else if (http_status != 0) {
        response->http_status = http_status;
    } else {
        response->failure = package_http_winhttp_failure(error, response->failure_text,
                                                         sizeof(response->failure_text));
    }
}

/* The rule of package_http_open_following (follow, and 200 required), of
   package_http_open_following_any (follow) and of package_http_open_once. */
static bool http_open_hops(PackageHttpGetOnce get_once, void *get_context,
                           const PackageHttpOptions *options, const char *url,
                           const char *allowed_hosts, PackageHttpResponse *response,
                           bool follow, bool require_success) {
    static const char k_default_user_agent[] = "NakagawaRecomp/PrerequisiteBootstrap";
    const char *user_agent = options && options->user_agent ? options->user_agent
                                                            : k_default_user_agent;
    PackageHttpFollowed *followed;
    const char *refused = NULL;
    const char *failure = NULL;
    int failed_status = 0;
    if (!response) return false;
    memset(response, 0, sizeof(*response));
    if (strlen(user_agent) >= NK_ACH_USER_AGENT_MAX) {
        response->refused = "refused: the user agent is longer than the transport carries";
        return false;
    }
    if (nk_offline()) {
        response->refused = PACKAGE_HTTP_REFUSED_OFFLINE;
        return false;
    }
    if (!get_once || !allowed_url(url, allowed_hosts)) return false;
    followed = (PackageHttpFollowed *)calloc(1u, sizeof(*followed));
    if (!followed) return false;
    if (strlen(url) >= sizeof(followed->final_url)) {
        free(followed);
        return false;
    }
    snprintf(followed->final_url, sizeof(followed->final_url), "%s", url);
    for (int redirects = 0; redirects <= (follow ? 5 : 0); redirects++) {
        PackageHttpHop *hop = &followed->hop;
        int status;
        memset(hop, 0, sizeof(*hop));
        /* A redirect or retry is another connection. Recheck the shared off marker and this
           request's cancellation before the transport can contact its next host. */
        if (nk_offline() || http_cancel_requested(options ? options->cancel : NULL)) {
            if (nk_offline()) response->refused = PACKAGE_HTTP_REFUSED_OFFLINE;
            else if (redirects > 0) response->failure = k_request_ended;   /* the one before it was sent */
            else response->refused = k_request_cancelled;
            free(followed);
            return false;
        }
        if (!get_once(get_context, followed->final_url, user_agent, hop)) {
            refused = hop->refused;
            failure = hop->failure;
            if (redirects > 0 && refused == k_request_cancelled) {
                refused = NULL;
                failure = k_request_ended;
                failed_status = 0;
            } else if (redirects > 0 && refused) {
                /* The client did not take the address the redirect named, but the request that
                   got the redirect was sent: the redirect's status is what failed. */
                refused = NULL;
            } else {
                failed_status = hop->status;
            }
            memset(hop, 0, sizeof(*hop));   /* no answer: nothing to close */
            break;
        }
        status = hop->status;
        /* The single request hands back whatever answered, a redirect included. */
        if (!follow) return followed_response(followed, response, true);
        failed_status = status;
        if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
            if (!hop->location || !hop->location[0] ||
                strlen(hop->location) >= sizeof(followed->final_url)) {
                hop_close(hop);
                break;
            }
            snprintf(followed->final_url, sizeof(followed->final_url), "%s", hop->location);
            if (!allowed_url(followed->final_url, allowed_hosts)) {
                /* Not followed: the redirect's own answer comes back with the target it named,
                   so the caller's check of final_url refuses it and can name the host. */
                return followed_response(followed, response, false);
            }
            hop_close(hop);
            continue;
        }
        if (status != 200 && require_success) {
            hop_close(hop);
            break;
        }
        return followed_response(followed, response, true);
    }
    free(followed);
    response->http_status = failed_status;
    response->refused = refused;
    response->failure = failure;
    return false;
}

#ifdef NK_PLAYER_UI_REGRESSION_TEST
static unsigned short s_http_test_port;

void package_builder_test_http_loopback(unsigned short port) {
    s_http_test_port = port;
}
#endif

#if PACKAGE_HTTP_TEST_LOOPBACK
/* The scripted player's HTTP fixtures (#4757). Only the port is configurable. Use the
   normal host and redirect checks, with one plain TCP exchange per hop on this PC. */
typedef struct {
    const char *method, *type;
    const void *body;
    size_t size;
} TestRequest;

typedef struct {
    TestSocket fd;
    char location[512];
} TestConnection;

static void test_http_close(void *context) {
    TestConnection *c = context;
    test_socket_end(c->fd);
    free(c);
}

static bool test_http_read(void *context, unsigned char *buffer, size_t capacity, size_t *got) {
    TestConnection *c = context;
    int n = recv(c->fd, (char *)buffer, (int)capacity, 0);
    if (n < 0) return false;
    *got = (size_t)n;
    return true;
}

static bool test_http_hop(void *context, const char *url, const char *agent, PackageHttpHop *hop) {
    TestRequest *r = context;
    const char *host = url + strlen("https://"), *path = strchr(host, '/');
    const char *port = getenv("NK_UI_TEST_HTTP_PORT");
    long number = port ? strtol(port, NULL, 10) : 0;
    struct sockaddr_in addr = {0};
    char line[4096];
    if (nk_offline() || !path || number < 1 || number > 65535) return false;
    int n = snprintf(line, sizeof(line), "%s %s HTTP/1.1\r\nHost: %.*s\r\nUser-Agent: %s\r\n"
                     "Connection: close\r\n", r->method, path, (int)(path - host), host, agent);
    if (n < 0 || (size_t)n >= sizeof(line)) return false;
    if (r->type) {
        int more = snprintf(line + n, sizeof(line) - n, "Content-Type: %s\r\nContent-Length: %zu\r\n",
                            r->type, r->size);
        if (more < 0 || (size_t)more >= sizeof(line) - n) return false;
        n += more;
    }
    if ((size_t)n + 2u > sizeof(line) || r->size > sizeof(line) - n - 2u) return false;
    memcpy(line + n, "\r\n", 2);
    if (r->size) memcpy(line + n + 2, r->body, r->size);
    n += 2 + (int)r->size;
    TestConnection *c = calloc(1, sizeof(*c));
    if (!c) return false;
    if (!test_sockets_begin()) {
        free(c);
        return false;
    }
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)number);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    c->fd = socket(AF_INET, SOCK_STREAM, 0);
    if (connect(c->fd, (struct sockaddr *)&addr, sizeof(addr)) ||
        send(c->fd, line, n, 0) != n) goto failed;
    /* Only the headers the test writes. Leave the body for the feature's own reader. */
    for (;;) {
        size_t used = 0;
        do {
            if (used == sizeof(line) - 1 || recv(c->fd, line + used, 1, 0) != 1) goto failed;
        } while (line[used++] != '\n');
        line[used] = '\0';
        line[strcspn(line, "\r\n")] = '\0';
        if (!line[0]) break;
        if (sscanf(line, "HTTP/1.1 %d", &hop->status) == 1) continue;
        if (!strncmp(line, "Content-Length: ", 16)) {
            hop->has_content_length = true;
            hop->content_length = strtoull(line + 16, NULL, 10);
        } else if (!strncmp(line, "Content-Type: ", 14)) {
            safe_str_copy(hop->media_type, sizeof(hop->media_type), line + 14);
        } else if (!strncmp(line, "Location: ", 10)) {
            safe_str_copy(c->location, sizeof(c->location), line + 10);
            hop->location = c->location;
        }
    }
    hop->context = c;
    hop->read = test_http_read;
    hop->close = test_http_close;
    return true;
failed:
    test_http_close(c);
    return false;
}

bool package_http_test_loopback(const PackageHttpOptions *options, const char *url,
                                const char *hosts, const char *method, const char *type,
                                const void *body, size_t size, PackageHttpResponse *out) {
    /* Only achievements supplies a method. Linux has no native POST. */
    if (method && s_http_test_port &&
        (PACKAGE_HTTP_WINHTTP || (PACKAGE_HTTP_SYSTEM_CURL && strcmp(method, "GET") == 0))) {
        PackageHttpOptions native = options ? *options : (PackageHttpOptions){0};
        return package_builder_native_transport_request(&native, url, hosts, method, type,
                                                        body, size, out);
    }
    TestRequest request = {method ? method : "GET", type, body, size};
    return http_open_hops(test_http_hop, &request, options, url, hosts, out, !method, false);
}
#endif

bool package_http_open_following(PackageHttpGetOnce get_once, void *get_context,
                                 const PackageHttpOptions *options, const char *url,
                                 const char *allowed_hosts, PackageHttpResponse *response) {
    return http_open_hops(get_once, get_context, options, url, allowed_hosts, response, true,
                          true);
}

bool package_http_open_following_any(PackageHttpGetOnce get_once, void *get_context,
                                     const PackageHttpOptions *options, const char *url,
                                     const char *allowed_hosts, PackageHttpResponse *response) {
    return http_open_hops(get_once, get_context, options, url, allowed_hosts, response, true,
                          false);
}

bool package_http_open_once(PackageHttpGetOnce get_once, void *get_context,
                            const PackageHttpOptions *options, const char *url,
                            const char *allowed_hosts, PackageHttpResponse *response) {
    return http_open_hops(get_once, get_context, options, url, allowed_hosts, response, false,
                          false);
}

/* A key fit for one Authorization header: visible ASCII only, so it can neither end the header
   nor start another. */
static bool bearer_key_sendable(const char *key) {
    size_t length = 0u;
    if (!key) return false;
    for (; key[length]; length++) {
        if (length >= PACKAGE_HTTP_KEY_MAX || (unsigned char)key[length] <= 0x20u ||
            (unsigned char)key[length] >= 0x7fu) return false;
    }
    return length > 0u;
}

/* A cancel is one flag (package_builder.h). It closes nothing: the thread that owns a request
   reads the flag between its short waits and closes the request itself. Microsoft's page on
   WinHttpCloseHandle says that a synchronous request must never be closed from another thread,
   so WinHTTP's requests are asynchronous here and wait as libcurl's do. The flag is read and
   written whole (off Windows with the compiler's atomic built-ins; this file is also built as
   C99, which has no <stdatomic.h>). */
struct PackageHttpCancel {
#if PACKAGE_HTTP_WINHTTP
    volatile LONG cancelled;
#else
    int cancelled;
#endif
};

PackageHttpCancel *package_http_cancel_create(void) {
    return (PackageHttpCancel *)calloc(1u, sizeof(PackageHttpCancel));
}

void package_http_cancel(PackageHttpCancel *cancel) {
    if (!cancel) return;
#if PACKAGE_HTTP_WINHTTP
    InterlockedExchange(&cancel->cancelled, 1);
#else
    __atomic_store_n(&cancel->cancelled, 1, __ATOMIC_SEQ_CST);
#endif
}

void package_http_cancel_destroy(PackageHttpCancel *cancel) {
    free(cancel);
}

static bool http_cancel_requested(PackageHttpCancel *cancel) {
    if (nk_offline()) return true;
    if (!cancel) return false;
#if PACKAGE_HTTP_WINHTTP
    return InterlockedCompareExchange(&cancel->cancelled, 0, 0) != 0;
#else
    return __atomic_load_n(&cancel->cancelled, __ATOMIC_SEQ_CST) != 0;
#endif
}

/* The slot's handle is only ever its own request's to close; a cancel stops further calls. */
bool package_http_call_begin(PackageHttpCancel *cancel, PackageHttpCallSlot *slot) {
    return slot && slot->handle && !slot->closed_by_cancel && !http_cancel_requested(cancel);
}

bool package_http_call_end(PackageHttpCancel *cancel, PackageHttpCallSlot *slot) {
    return slot && !slot->closed_by_cancel && !http_cancel_requested(cancel);
}

void package_http_call_release(PackageHttpCancel *cancel, PackageHttpCallSlot *slot) {
    (void)cancel;
    if (!slot) return;
    if (slot->handle && !slot->closed_by_cancel && slot->close) slot->close(slot->handle);
    slot->handle = NULL;
    slot->closed_by_cancel = false;
}

#if defined(_WIN32) || defined(_WIN64)
bool package_http_call_finish(PackageHttpCancel *cancel, PackageHttpCallSlot *slot, bool worked,
                              uint32_t *error) {
    *error = worked ? 0u : (uint32_t)GetLastError(); /* before anything else can change it */
    const bool open = package_http_call_end(cancel, slot);
    return worked && open;
}

/* How long the request's thread waits for WinHTTP before it looks at the cancel again. */
#define NK_WINHTTP_WAIT_MS 100u
/* The most one read asks WinHTTP for: the size of the request's own buffer. */
#define NK_WINHTTP_READ_MAX 65536u

/* What one asynchronous request shares with WinHTTP's callback. It lives while the request's
   thread uses it and until WinHTTP has said that the handle is gone
   (WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING, the last callback a handle makes), whichever comes
   later: WinHTTP can still call back after WinHttpCloseHandle has returned, and can still write
   into the buffers of a call it had started. So the bytes a read fills and the body a request
   sends are kept here, never with the caller, who may have gone on after a cancel. */
typedef struct WinHttpCall {
    volatile LONG refs; /* the request's thread, and the handle from the moment it knows this */
    HANDLE done;        /* set by the callback when the call in progress has ended */
    /* Written by the callback before it sets done, and read by the request's thread after. */
    DWORD ended;        /* the WINHTTP_CALLBACK_STATUS_ that ended the call */
    DWORD error;        /* WinHTTP's number when that is REQUEST_ERROR */
    DWORD count;        /* the bytes there are to read, or the bytes that were read */
    void *body;         /* the request's body, or NULL */
    unsigned char buffer[NK_WINHTTP_READ_MAX];
} WinHttpCall;

static volatile LONG s_winhttp_calls_alive;

static WinHttpCall *winhttp_call_create(const void *body, size_t body_size) {
    WinHttpCall *call = (WinHttpCall *)calloc(1u, sizeof *call);
    if (!call) return NULL;
    call->done = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (body_size != 0u) call->body = malloc(body_size);
    if (!call->done || (body_size != 0u && !call->body)) {
        if (call->done) CloseHandle(call->done);
        free(call->body);
        free(call);
        return NULL;
    }
    if (body_size != 0u) memcpy(call->body, body, body_size);
    call->refs = 1;
    InterlockedIncrement(&s_winhttp_calls_alive);
    return call;
}

static void winhttp_call_unref(WinHttpCall *call) {
    if (InterlockedDecrement(&call->refs) != 0) return;
    CloseHandle(call->done);
    free(call->body);
    free(call);
    InterlockedDecrement(&s_winhttp_calls_alive);
}

/* True, after counting the handle's own reference: called once WinHTTP has taken the call as the
   handle's context, so that it is counted exactly when HANDLE_CLOSING will give it back. */
static BOOL winhttp_call_bound(WinHttpCall *call) {
    InterlockedIncrement(&call->refs);
    return TRUE;
}

/* WinHTTP's callback, on a thread of WinHTTP's or inside the call that started the operation.
   It only notes how the operation ended and wakes the request's thread. */
static void CALLBACK winhttp_status(HINTERNET handle, DWORD_PTR context, DWORD status,
                                    LPVOID information, DWORD information_size) {
    WinHttpCall *call = (WinHttpCall *)context;
    (void)handle;
    if (!call) return;
    switch (status) {
        case WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING:
            winhttp_call_unref(call); /* the handle's: nothing calls with it after this */
            return;
        case WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE:
        case WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE:
            break;
        case WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE:
            call->count = information && information_size >= sizeof(DWORD)
                              ? *(const DWORD *)information : 0u;
            break;
        case WINHTTP_CALLBACK_STATUS_READ_COMPLETE:
            call->count = information_size;
            break;
        case WINHTTP_CALLBACK_STATUS_REQUEST_ERROR:
            call->error = information && information_size >= sizeof(WINHTTP_ASYNC_RESULT)
                              ? ((const WINHTTP_ASYNC_RESULT *)information)->dwError
                              : (DWORD)ERROR_WINHTTP_INTERNAL_ERROR;
            break;
        default:
            return;
    }
    call->ended = status;
    SetEvent(call->done);
}

#ifdef NK_PLAYER_UI_REGRESSION_TEST
static volatile LONG s_winhttp_test_close_thread;

unsigned long package_builder_test_winhttp_close_thread(void) {
    return (unsigned long)InterlockedExchange(&s_winhttp_test_close_thread, 0);
}

long package_builder_test_winhttp_calls_alive(void) {
    return (long)InterlockedCompareExchange(&s_winhttp_calls_alive, 0, 0);
}
#endif

static void winhttp_close_handle(void *handle) {
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    InterlockedExchange(&s_winhttp_test_close_thread, (LONG)GetCurrentThreadId());
#endif
    WinHttpCloseHandle((HINTERNET)handle);
}

typedef struct WinHttpDownload {
    HINTERNET session;
    HINTERNET connection;
    PackageHttpCallSlot request; /* WinHTTP's request handle, used only between a begin and an end */
    WinHttpCall *call;           /* what that request shares with WinHTTP's callback */
    char final_url[2048];
    PackageHttpCancel *cancel; /* the options', or NULL; may be shared by requests */
    uint32_t error; /* WinHTTP's number for the last call on the request; 0 when it worked */
    struct WinHttpDownload *next_open;
} WinHttpDownload;

#define WINHTTP_ERROR_IS(name) (NK_WINHTTP_##name == ERROR_WINHTTP_##name)
typedef char winhttp_error_numbers_match[
    WINHTTP_ERROR_IS(TIMEOUT) && WINHTTP_ERROR_IS(NAME_NOT_RESOLVED) &&
    WINHTTP_ERROR_IS(CANNOT_CONNECT) && WINHTTP_ERROR_IS(CONNECTION_ERROR) &&
    WINHTTP_ERROR_IS(SECURE_CERT_DATE_INVALID) && WINHTTP_ERROR_IS(SECURE_CERT_CN_INVALID) &&
    WINHTTP_ERROR_IS(SECURE_INVALID_CA) && WINHTTP_ERROR_IS(SECURE_CERT_REV_FAILED) &&
    WINHTTP_ERROR_IS(SECURE_INVALID_CERT) && WINHTTP_ERROR_IS(SECURE_CERT_REVOKED) &&
    WINHTTP_ERROR_IS(SECURE_FAILURE) && WINHTTP_ERROR_IS(SECURE_CERT_WRONG_USAGE) ? 1 : -1];
#undef WINHTTP_ERROR_IS

/* The list protects each state's call pointer while Go offline wakes an active wait. */
static SRWLOCK s_winhttp_open_lock = SRWLOCK_INIT;
static WinHttpDownload *s_winhttp_open;

static void winhttp_list_add(WinHttpDownload *state) {
    AcquireSRWLockExclusive(&s_winhttp_open_lock);
    state->next_open = s_winhttp_open;
    s_winhttp_open = state;
    ReleaseSRWLockExclusive(&s_winhttp_open_lock);
}

static void winhttp_list_remove(WinHttpDownload *state) {
    AcquireSRWLockExclusive(&s_winhttp_open_lock);
    for (WinHttpDownload **link = &s_winhttp_open; *link; link = &(*link)->next_open) {
        if (*link != state) continue;
        *link = state->next_open;
        break;
    }
    ReleaseSRWLockExclusive(&s_winhttp_open_lock);
}

void package_http_end_all(void) {
    AcquireSRWLockExclusive(&s_winhttp_open_lock);
    for (WinHttpDownload *state = s_winhttp_open; state; state = state->next_open) {
        if (state->call) SetEvent(state->call->done);
    }
    ReleaseSRWLockExclusive(&s_winhttp_open_lock);
}

/* One WinHTTP call on the request, between package_http_call_begin and _end: false when it was
   not made, failed, or a cancel came. `call` is evaluated only after the begin succeeded. A
   call that WinHTTP finishes later (send, receive, the two of a read) has only started when
   this is true: winhttp_await waits for its end. */
#define WINHTTP_REQUEST_CALL(state, call)                                             \
    (package_http_call_begin((state)->cancel, &(state)->request) &&                   \
     package_http_call_finish((state)->cancel, &(state)->request, (call) != FALSE,    \
                              &(state)->error))
#define WINHTTP_REQUEST(state) ((HINTERNET)(state)->request.handle)

/* Closes the request on the thread that owns it, which also ends whatever WinHTTP had in
   progress on it, and lets go of what it shared with the callback. */
static void winhttp_close_request(WinHttpDownload *state) {
    AcquireSRWLockExclusive(&s_winhttp_open_lock);
    WinHttpCall *call = state->call;
    state->call = NULL;
    ReleaseSRWLockExclusive(&s_winhttp_open_lock);
    package_http_call_release(state->cancel, &state->request);
    if (call) winhttp_call_unref(call);
}

/* Waits for the call just started on the request to end as `expected`, looking at the cancel
   every NK_WINHTTP_WAIT_MS. False when a cancel came, and the request is then closed here, by
   its own thread; or when the call failed, and state->error is WinHTTP's number for it. */
static bool winhttp_await(WinHttpDownload *state, DWORD expected) {
    WinHttpCall *call = state->call;
    for (;;) {
        if (http_cancel_requested(state->cancel)) {
            winhttp_close_request(state);
            return false;
        }
        const DWORD waited = WaitForSingleObject(call->done, NK_WINHTTP_WAIT_MS);
        if (http_cancel_requested(state->cancel)) {
            winhttp_close_request(state);
            return false;
        }
        if (waited == WAIT_OBJECT_0) break;
        if (waited != WAIT_TIMEOUT) {
            state->error = (uint32_t)GetLastError();
            winhttp_close_request(state); /* nothing can be waited for: it ends here */
            return false;
        }
    }
    if (call->ended != expected) {
        state->error = call->ended == WINHTTP_CALLBACK_STATUS_REQUEST_ERROR
                           ? (uint32_t)call->error : (uint32_t)ERROR_WINHTTP_INTERNAL_ERROR;
        return false;
    }
    state->error = 0u;
    return true;
}

static bool winhttp_url_parts(const char *url, wchar_t *host, size_t host_count,
                              wchar_t *path, size_t path_count) {
    wchar_t wide_url[2048];
    URL_COMPONENTS parts;
    if (!url || MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, url, -1,
                                    wide_url, (int)(sizeof(wide_url) / sizeof(wide_url[0]))) <= 0) return false;
    memset(&parts, 0, sizeof(parts));
    parts.dwStructSize = sizeof(parts);
    parts.dwSchemeLength = (DWORD)-1;
    parts.dwHostNameLength = (DWORD)-1;
    parts.dwUrlPathLength = (DWORD)-1;
    parts.dwExtraInfoLength = (DWORD)-1;
    if (!WinHttpCrackUrl(wide_url, 0, 0, &parts) || parts.nScheme != INTERNET_SCHEME_HTTPS ||
        !parts.lpszHostName || !parts.dwHostNameLength ||
        (size_t)parts.dwHostNameLength + 1 > host_count) return false;
    wcsncpy(host, parts.lpszHostName, parts.dwHostNameLength);
    host[parts.dwHostNameLength] = L'\0';
    size_t used = 0;
    if (parts.dwUrlPathLength) {
        if ((size_t)parts.dwUrlPathLength >= path_count) return false;
        wcsncpy(path, parts.lpszUrlPath, parts.dwUrlPathLength);
        used = parts.dwUrlPathLength;
    } else {
        if (path_count < 2) return false;
        path[used++] = L'/';
    }
    if (parts.dwExtraInfoLength) {
        if (used + (size_t)parts.dwExtraInfoLength >= path_count) return false;
        wcsncpy(path + used, parts.lpszExtraInfo, parts.dwExtraInfoLength);
        used += parts.dwExtraInfoLength;
    }
    path[used] = L'\0';
    return true;
}

static bool winhttp_read(void *context, unsigned char *buffer, size_t capacity,
                         size_t *bytes_read) {
    WinHttpDownload *state = (WinHttpDownload *)context;
    if (!state || !buffer || !bytes_read || capacity > UINT32_MAX || !state->call ||
        !WINHTTP_REQUEST_CALL(state, WinHttpQueryDataAvailable(WINHTTP_REQUEST(state), NULL)) ||
        !winhttp_await(state, WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE)) return false;
    /* A false above may have closed the request: the call is read only after a true. */
    WinHttpCall *call = state->call;
    DWORD want = call->count < (DWORD)capacity ? call->count : (DWORD)capacity;
    if (want > NK_WINHTTP_READ_MAX) want = NK_WINHTTP_READ_MAX;
    if (want == 0) {
        *bytes_read = 0;
        return true;
    }
    if (!WINHTTP_REQUEST_CALL(state, WinHttpReadData(WINHTTP_REQUEST(state), call->buffer, want,
                                                     NULL)) ||
        !winhttp_await(state, WINHTTP_CALLBACK_STATUS_READ_COMPLETE) ||
        call->count > want) return false;
    memcpy(buffer, call->buffer, call->count);
    *bytes_read = (size_t)call->count;
    return true;
}

static void winhttp_close(void *context) {
    WinHttpDownload *state = (WinHttpDownload *)context;
    if (!state) return;
    winhttp_list_remove(state);
    winhttp_close_request(state);
    if (state->connection) WinHttpCloseHandle(state->connection);
    if (state->session) WinHttpCloseHandle(state->session);
    free(state);
}

/* The user agent a WinHTTP session carries: NK_ACH_USER_AGENT_MAX UTF-16 units, as UTF-8
   never takes more units than bytes. The options' text, converted whole, or the default;
   else the refusal, which names why. */
typedef wchar_t WinHttpUserAgent[NK_ACH_USER_AGENT_MAX];

static const char *winhttp_user_agent(const PackageHttpOptions *options,
                                      WinHttpUserAgent user_agent) {
    static const wchar_t k_default[] = L"NakagawaRecomp/PrerequisiteBootstrap";
    memcpy(user_agent, k_default, sizeof k_default);
    if (!options || !options->user_agent) return NULL;
    if (strlen(options->user_agent) >= NK_ACH_USER_AGENT_MAX)
        return "refused: the user agent is longer than the transport carries";
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, options->user_agent, -1, user_agent,
                            (int)NK_ACH_USER_AGENT_MAX) <= 0)
        return "refused: the user agent is not UTF-8";
    return NULL;
}

/* The proxy the person set in Windows Settings, a configuration script included, else none
   (#5666). DEFAULT_PROXY read only the machine-wide one (netsh winhttp), and Microsoft deprecates
   it from Windows 8.1 on, where this one starts; the names stay NO_PROXY for both. What follows
   from it:
    - Fetching and running a script can take time. Requests run on worker threads, the timeouts set
      on the session still hold for the request itself, and its own thread closes after a cancel.
    - A proxy that asks for a sign-in answers 407. No name or password is set or asked for, so it is
      a refused request whose http_status is 407, never the host's answer.
    - The proxy only carries the TLS connection. The certificate is checked against the host's name,
      and the redirect rule and allowed hosts below do not depend on a proxy. */
static HINTERNET winhttp_open_session(const WinHttpUserAgent user_agent) {
    DWORD access = WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    if (s_http_test_port) access = WINHTTP_ACCESS_TYPE_NO_PROXY;
#endif
    return WinHttpOpen(user_agent, access, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS,
                       WINHTTP_FLAG_ASYNC);
}

const char *package_builder_native_session_user_agent(const PackageHttpOptions *options,
                                                      char *agent, size_t agent_size) {
    WinHttpUserAgent user_agent;
    wchar_t carried[NK_ACH_USER_AGENT_MAX];
    DWORD carried_size = sizeof(carried);
    bool read = false;
    if (!agent || agent_size == 0u || agent_size > INT_MAX)
        return "refused: no room for the user agent";
    agent[0] = '\0';
    const char *refused = winhttp_user_agent(options, user_agent);
    if (refused) return refused;
    HINTERNET session = winhttp_open_session(user_agent);
    if (!session) return "refused: WinHTTP opened no session";
    read = WinHttpQueryOption(session, WINHTTP_OPTION_USER_AGENT, carried, &carried_size) &&
           WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, carried, -1, agent,
                               (int)agent_size, NULL, NULL) > 0;
    WinHttpCloseHandle(session);
    if (!read) {
        agent[0] = '\0';
        return "refused: the session's user agent could not be read back";
    }
    return NULL;
}

/* Closes a request that gave no usable answer and says why in the response
   (package_http_winhttp_open_failure). False, for the caller to return. */
static bool winhttp_open_failed(WinHttpDownload *state, PackageHttpResponse *response,
                                int http_status, DWORD error) {
    PackageHttpCancel *cancel = state->cancel;
    winhttp_close(state);
    if (nk_offline()) response->refused = PACKAGE_HTTP_REFUSED_OFFLINE;
    else package_http_winhttp_open_failure(response, http_cancel_requested(cancel), http_status,
                                           (uint32_t)error);
    return false;
}

static bool winhttp_open_request(void *context, const char *url, const char *allowed_hosts,
                                 PackageHttpResponse *response, const char *method,
                                 const char *content_type, const void *body, size_t body_size,
                                 bool follow_redirects, bool require_success, const char *key) {
    const PackageHttpOptions *options = (const PackageHttpOptions *)context;
    WinHttpUserAgent user_agent;
    WCHAR wide_method[16];
    WCHAR headers[256];
    const WCHAR *header_ptr = NULL;
    DWORD request_body_size;
    if (!response) return false;
    memset(response, 0, sizeof(*response));
    /* First, so a refused user agent is named whatever else the request holds. */
    response->refused = winhttp_user_agent(options, user_agent);
    if (response->refused) return false;
    if (nk_offline()) {
        response->refused = PACKAGE_HTTP_REFUSED_OFFLINE;
        return false;
    }
    PackageHttpCancel *cancel = options ? options->cancel : NULL;
    if (http_cancel_requested(cancel)) {
        response->refused = k_request_cancelled;
        return false;
    }
    if (!allowed_url(url, allowed_hosts) || !method ||
        (strcmp(method, "GET") != 0 && strcmp(method, "POST") != 0) ||
        (body_size != 0u && !body) || body_size > UINT32_MAX ||
        (strcmp(method, "POST") == 0 && body_size != 0u && (!content_type || !*content_type))) {
        return false;
    }
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, method, -1, wide_method,
                            (int)(sizeof(wide_method) / sizeof(wide_method[0]))) <= 0) {
        return false;
    }
    if (content_type && content_type[0]) {
        char header_text[192];
        if (strchr(content_type, '\r') || strchr(content_type, '\n')) return false;
        const int header_chars = snprintf(header_text, sizeof(header_text),
                                          "Content-Type: %s\r\n", content_type);
        if (header_chars <= 0 || (size_t)header_chars >= sizeof(header_text) ||
            MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, header_text, -1, headers,
                                (int)(sizeof(headers) / sizeof(headers[0]))) <= 0) {
            return false;
        }
        header_ptr = headers;
    }
    if (key) {
        /* The header and the request end here: a key never follows a redirect. */
        static const WCHAR k_prefix[] = L"Authorization: Bearer ";
        size_t at = sizeof(k_prefix) / sizeof(k_prefix[0]) - 1u;
        if (follow_redirects || header_ptr != WINHTTP_NO_ADDITIONAL_HEADERS ||
            !bearer_key_sendable(key)) return false;
        memcpy(headers, k_prefix, sizeof(k_prefix));
        for (const char *c = key; *c; c++) headers[at++] = (WCHAR)(unsigned char)*c;
        headers[at] = L'\0';
        header_ptr = headers;
    }
    request_body_size = (DWORD)body_size;
    WinHttpDownload *state = (WinHttpDownload *)calloc(1, sizeof(*state));
    if (!state) return false;
    if (strlen(url) >= sizeof(state->final_url)) {
        free(state);
        return false;
    }
    snprintf(state->final_url, sizeof(state->final_url), "%s", url);
    state->cancel = cancel;
    state->request.close = winhttp_close_handle;
    winhttp_list_add(state);
    state->session = winhttp_open_session(user_agent);
    if (!state->session) return winhttp_open_failed(state, response, 0, GetLastError());
    WinHttpSetTimeouts(state->session, 15000, 15000, 30000, 30000);
    int redirect_status = 0; /* the last redirect's; 0 before one */
    for (int redirects = 0; redirects <= (follow_redirects ? 5 : 0); redirects++) {
        wchar_t host[256];
        wchar_t path[2048];
        wchar_t location[2048];
        DWORD status = 0;
        DWORD status_size = sizeof(status);
        if (nk_offline() || http_cancel_requested(cancel)) {
            const bool offline = nk_offline();
            (void)winhttp_open_failed(state, response, redirect_status, 0u);
            if (offline) response->refused = PACKAGE_HTTP_REFUSED_OFFLINE;
            return false;
        }
        if (!winhttp_url_parts(state->final_url, host, sizeof(host) / sizeof(host[0]),
                               path, sizeof(path) / sizeof(path[0]))) {
            return winhttp_open_failed(state, response, redirect_status,
                                       ERROR_WINHTTP_INVALID_URL);
        }
        const wchar_t *connect_host = host;
        INTERNET_PORT connect_port = INTERNET_DEFAULT_HTTPS_PORT;
        DWORD request_flags = WINHTTP_FLAG_SECURE;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
        if (s_http_test_port) {
            connect_host = L"127.0.0.1";
            connect_port = s_http_test_port;
            request_flags = 0u;
        }
#endif
        state->connection = WinHttpConnect(state->session, connect_host, connect_port, 0);
        if (!state->connection) return winhttp_open_failed(state, response, 0, GetLastError());
        state->request.handle = WinHttpOpenRequest(state->connection, wide_method, path,
                                                   NULL, WINHTTP_NO_REFERER,
                                                   WINHTTP_DEFAULT_ACCEPT_TYPES,
                                                   request_flags);
        if (!state->request.handle) {
            return winhttp_open_failed(state, response, 0, GetLastError());
        }
        /* What the request shares with WinHTTP's callback, with its own copy of the body. */
        WinHttpCall *call = winhttp_call_create(body, body_size);
        if (!call) return winhttp_open_failed(state, response, 0, ERROR_NOT_ENOUGH_MEMORY);
        AcquireSRWLockExclusive(&s_winhttp_open_lock);
        state->call = call;
        ReleaseSRWLockExclusive(&s_winhttp_open_lock);
        DWORD_PTR call_context = (DWORD_PTR)call;
        DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
        if (s_http_test_port) {
            wchar_t header[272];
            if (swprintf(header, 272, L"Host: %ls\r\n", host) < 0 ||
                !WINHTTP_REQUEST_CALL(state, WinHttpAddRequestHeaders(WINHTTP_REQUEST(state),
                        header, (DWORD)-1, WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE)))
                return winhttp_open_failed(state, response, 0, state->error);
        }
#endif
        /* Each call starts only while no cancel came (WINHTTP_REQUEST_CALL), and each wait ends
           the request when one comes (winhttp_await); a cancel before the send means nothing
           was sent. The callback is set before the handle is told the call, so that the handle
           counts the call exactly when its last callback will give it back. The header is
           added to the request, which keeps its own copy. */
        if (!WINHTTP_REQUEST_CALL(state, WinHttpSetStatusCallback(
                                             WINHTTP_REQUEST(state), winhttp_status,
                                             WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS |
                                                 WINHTTP_CALLBACK_FLAG_HANDLES,
                                             0) != WINHTTP_INVALID_STATUS_CALLBACK) ||
            !WINHTTP_REQUEST_CALL(state, WinHttpSetOption(WINHTTP_REQUEST(state),
                                                          WINHTTP_OPTION_CONTEXT_VALUE,
                                                          &call_context, sizeof(call_context)) &&
                                             winhttp_call_bound(call)) ||
            !WINHTTP_REQUEST_CALL(state, WinHttpSetOption(WINHTTP_REQUEST(state),
                                                          WINHTTP_OPTION_REDIRECT_POLICY,
                                                          &redirect_policy,
                                                          sizeof(redirect_policy))) ||
            (header_ptr &&
             !WINHTTP_REQUEST_CALL(state, WinHttpAddRequestHeaders(WINHTTP_REQUEST(state),
                                                                   header_ptr, (DWORD)-1,
                                                                   WINHTTP_ADDREQ_FLAG_ADD))) ||
            !WINHTTP_REQUEST_CALL(state, WinHttpSendRequest(WINHTTP_REQUEST(state),
                                                            WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                                            call->body ? call->body
                                                                       : WINHTTP_NO_REQUEST_DATA,
                                                            request_body_size,
                                                            request_body_size, call_context)) ||
            !winhttp_await(state, WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE) ||
            !WINHTTP_REQUEST_CALL(state, WinHttpReceiveResponse(WINHTTP_REQUEST(state), NULL)) ||
            !winhttp_await(state, WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE) ||
            !WINHTTP_REQUEST_CALL(state, WinHttpQueryHeaders(
                                             WINHTTP_REQUEST(state),
                                             WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size,
                                             WINHTTP_NO_HEADER_INDEX))) {
            return winhttp_open_failed(state, response, 0, state->error);
        }
        if (follow_redirects &&
            (status == 301 || status == 302 || status == 303 || status == 307 || status == 308)) {
            DWORD location_size = sizeof(location);
            redirect_status = (int)status;
            if (!WINHTTP_REQUEST_CALL(state, WinHttpQueryHeaders(
                                                 WINHTTP_REQUEST(state), WINHTTP_QUERY_LOCATION,
                                                 WINHTTP_HEADER_NAME_BY_INDEX, location,
                                                 &location_size, WINHTTP_NO_HEADER_INDEX)) ||
                !location[0]) {
                return winhttp_open_failed(state, response, redirect_status, 0u);
            }
            int converted = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, location,
                                                 -1, state->final_url,
                                                 sizeof(state->final_url), NULL, NULL);
            if (converted <= 0) {
                return winhttp_open_failed(state, response, redirect_status, 0u);
            }
            if (!allowed_url(state->final_url, allowed_hosts)) {
                /* Not a download: the response carries the rejected redirect target so the caller's
                 * allowed_url(final_url) check refuses it and can name the host in its error. */
                response->final_url = state->final_url;
                response->http_status = (int)status;
                response->context = state;
                response->read = winhttp_read;
                response->close = winhttp_close;
                response->has_content_length = false;
                response->content_length = 0;
                return true;
            }
            winhttp_close_request(state);
            WinHttpCloseHandle(state->connection);
            state->connection = NULL;
            continue;
        }
        if (status != 200 && require_success) {
            winhttp_close(state);
            response->http_status = (int)status;
            return false;
        }
        response->http_status = (int)status;
        wchar_t type[96];
        DWORD type_size = sizeof(type);
        if (WINHTTP_REQUEST_CALL(state, WinHttpQueryHeaders(
                WINHTTP_REQUEST(state), WINHTTP_QUERY_CONTENT_TYPE, WINHTTP_HEADER_NAME_BY_INDEX,
                type, &type_size, WINHTTP_NO_HEADER_INDEX))) {
            if (!type[0] || !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, type, -1,
                    response->media_type, sizeof(response->media_type), NULL, NULL))
                strcpy(response->media_type, "?");
        } else if (state->error == ERROR_INSUFFICIENT_BUFFER) {
            strcpy(response->media_type, "?");
        }
        response->has_content_length = false;
        response->content_length = 0;
        ULONGLONG content_length = 0;
        DWORD content_size = sizeof(content_length);
        if (WINHTTP_REQUEST_CALL(state, WinHttpQueryHeaders(
                                            WINHTTP_REQUEST(state),
                                            WINHTTP_QUERY_CONTENT_LENGTH |
                                                WINHTTP_QUERY_FLAG_NUMBER64,
                                            WINHTTP_HEADER_NAME_BY_INDEX, &content_length,
                                            &content_size, WINHTTP_NO_HEADER_INDEX))) {
            response->has_content_length = true;
            response->content_length = (uint64_t)content_length;
        }
        response->final_url = state->final_url;
        response->context = state;
        response->read = winhttp_read;
        response->close = winhttp_close;
        return true;
    }
    return winhttp_open_failed(state, response, redirect_status, 0u); /* one redirect too many */
}

static bool winhttp_open(void *context, const char *url, const char *allowed_hosts,
                         PackageHttpResponse *response) {
    return winhttp_open_request(context, url, allowed_hosts, response, "GET", NULL, NULL, 0u,
                                true, true, NULL);
}
#endif

#if !PACKAGE_HTTP_WINHTTP
/* The clients here (libcurl, and Android's HttpsGet) read the cancel flag and Go offline between
   their short waits: nothing to end. */
void package_http_end_all(void) {
}

const char *package_builder_native_session_user_agent(const PackageHttpOptions *options,
                                                      char *agent, size_t agent_size) {
    if (agent && agent_size) agent[0] = '\0';
#if defined(__ANDROID__)
    /* The agent each request of package_http_open_following sends, refused the same way. */
    const char *user_agent = options && options->user_agent ? options->user_agent
                                                            : "NakagawaRecomp/PrerequisiteBootstrap";
    if (strlen(user_agent) >= NK_ACH_USER_AGENT_MAX) {
        return "refused: the user agent is longer than the transport carries";
    }
    if (!agent || agent_size <= strlen(user_agent)) return "refused: no room for the user agent";
    snprintf(agent, agent_size, "%s", user_agent);
    return NULL;
#else
    (void)options;
    return "refused: this build's transport has no session to read back";
#endif
}
#endif

/* ---- The one-request client over libcurl (package_builder.h) ---------------------------
   libcurl's own numbers, as its public header curl/curl.h defines them; its ABI ("libcurl.so.4")
   keeps them. Written here because nothing of libcurl is present at build time. */
enum {
    NK_CURLOPT_WRITEDATA = 10001,
    NK_CURLOPT_URL = 10002,
    NK_CURLOPT_USERAGENT = 10018,
    NK_CURLOPT_LOW_SPEED_LIMIT = 19,
    NK_CURLOPT_LOW_SPEED_TIME = 20,
    NK_CURLOPT_HEADERDATA = 10029,
    NK_CURLOPT_FOLLOWLOCATION = 52,
    NK_CURLOPT_SSL_VERIFYPEER = 64,
    NK_CURLOPT_SSL_VERIFYHOST = 81,
    NK_CURLOPT_NOSIGNAL = 99,
    NK_CURLOPT_HTTPAUTH = 107,
    NK_CURLOPT_CONNECTTIMEOUT_MS = 156,
    NK_CURLOPT_PROTOCOLS = 181,
    NK_CURLOPT_SUPPRESS_CONNECT_HEADERS = 265,
    NK_CURLOPT_XOAUTH2_BEARER = 10220,
    NK_CURLOPT_PROTOCOLS_STR = 10318,
    NK_CURLOPT_WRITEFUNCTION = 20011,
    NK_CURLOPT_HEADERFUNCTION = 20079,
    NK_CURLINFO_RESPONSE_CODE = 0x200002,
    NK_CURLINFO_HTTP_CONNECTCODE = 0x200016,
    NK_CURLINFO_CONTENT_LENGTH_DOWNLOAD_T = 0x60000F,
    NK_CURLPROTO_HTTPS = 2,
    NK_CURLAUTH_BEARER = 64,
    NK_CURLPAUSE_CONT = 0,
    NK_CURLMSG_DONE = 1,
    NK_CURL_GLOBAL_DEFAULT = 3,
    NK_CURLE_UNKNOWN_OPTION = 48
};
/* What a write callback returns to keep its bytes for later (CURL_WRITEFUNC_PAUSE). */
#define NK_CURL_WRITEFUNC_PAUSE ((size_t)0x10000001u)
/* The most one body callback may hand over: libcurl's own receive buffer is far smaller. */
#define NK_CURL_CHUNK_MAX ((size_t)1024u * 1024u)
/* How long one wait for the network lasts before a cancel is looked at again. */
#define NK_CURL_WAIT_MS 100

/* libcurl's CURLMsg, read only: what a finished transfer reports. */
typedef struct {
    int msg;
    void *easy_handle;
    union {
        void *whatever;
        int result;
    } data;
} PackageCurlMessage;

typedef struct {
    const PackageCurlApi *api;
    PackageHttpCancel *cancel;
    void *multi;
    void *easy;
    bool added;             /* easy is in multi */
    bool answered;          /* the hop was handed out: later header lines are not its headers */
    bool headers_ended;     /* a header block ended since the last look */
    bool body_started;
    bool paused;            /* the body callback kept a chunk back until the last one is read */
    bool done;              /* the transfer ended, with result */
    int result;             /* libcurl's code for it; 0 is success */
    unsigned char *chunk;   /* the body bytes not yet read */
    size_t chunk_size;
    size_t chunk_capacity;
    size_t chunk_taken;
    bool has_location;
    char location[2048];    /* the size the redirect rule carries; "" when it was longer */
    char media_type[96];
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    /* CURLOPT_CONNECT_TO borrows this one-entry curl_slist until cleanup. */
    struct TestCurlList { char *data; struct TestCurlList *next; } connect_to;
    char destination[32];
#endif
} PackageCurlRequest;

typedef char package_curl_pointer_sizes_match[sizeof(void *) == sizeof(void (*)(void)) ? 1 : -1];

bool package_http_curl_bind(PackageCurlApi *api,
                            void *(*lookup)(void *context, const char *symbol), void *context) {
    static const struct {
        const char *name;
        size_t offset;
    } k_symbols[] = {
        {"curl_global_init", offsetof(PackageCurlApi, global_init)},
        {"curl_easy_init", offsetof(PackageCurlApi, easy_init)},
        {"curl_easy_setopt", offsetof(PackageCurlApi, easy_setopt)},
        {"curl_easy_getinfo", offsetof(PackageCurlApi, easy_getinfo)},
        {"curl_easy_pause", offsetof(PackageCurlApi, easy_pause)},
        {"curl_easy_cleanup", offsetof(PackageCurlApi, easy_cleanup)},
        {"curl_easy_strerror", offsetof(PackageCurlApi, easy_strerror)},
        {"curl_multi_init", offsetof(PackageCurlApi, multi_init)},
        {"curl_multi_add_handle", offsetof(PackageCurlApi, multi_add_handle)},
        {"curl_multi_remove_handle", offsetof(PackageCurlApi, multi_remove_handle)},
        {"curl_multi_perform", offsetof(PackageCurlApi, multi_perform)},
        {"curl_multi_poll", offsetof(PackageCurlApi, multi_poll)},
        {"curl_multi_info_read", offsetof(PackageCurlApi, multi_info_read)},
        {"curl_multi_cleanup", offsetof(PackageCurlApi, multi_cleanup)},
    };
    if (!api) return false;
    memset(api, 0, sizeof(*api));
    if (!lookup) return false;
    for (size_t i = 0; i < sizeof(k_symbols) / sizeof(k_symbols[0]); i++) {
        void *symbol = lookup(context, k_symbols[i].name);
        if (!symbol) {
            memset(api, 0, sizeof(*api));
            return false;
        }
        memcpy((char *)api + k_symbols[i].offset, &symbol, sizeof(symbol));
    }
    return true;
}

#if PACKAGE_HTTP_SYSTEM_CURL
static const char *const k_curl_names[] = {"libcurl.so.4", "libcurl-gnutls.so.4"};
/* Use literal directories so the candidate can be resolved before dlopen. The
   same list constrains the resolved parent; a link cannot make another directory trusted. */
static const char *const k_system_dirs[] = {
#if defined(__x86_64__) && !defined(__ILP32__)
    "/usr/lib/x86_64-linux-gnu", "/lib/x86_64-linux-gnu",
#elif defined(__aarch64__)
    "/usr/lib/aarch64-linux-gnu", "/lib/aarch64-linux-gnu",
#endif
    "/usr/lib64", "/lib64", "/usr/lib", "/lib"
};

static bool curl_system_path_allowed(const char *resolved) {
    const char *basename = strrchr(resolved, '/');
    if (!basename) return false;
    size_t parent_len = (size_t)(basename - resolved);
    for (size_t i = 0; i < sizeof(k_system_dirs) / sizeof(k_system_dirs[0]); i++) {
        if (strlen(k_system_dirs[i]) == parent_len &&
            memcmp(resolved, k_system_dirs[i], parent_len) == 0) return true;
    }
    return false;
}

static void *curl_system_open(const char *path) {
    return dlopen(path, RTLD_NOW | RTLD_LOCAL);
}

static void *curl_system_symbol(void *library, const char *symbol) {
    return dlsym(library, symbol);
}

bool package_http_curl_load(PackageCurlApi *api, const PackageCurlOpener *opener) {
    memset(api, 0, sizeof(*api));
    /* Resolve distro soname links first. Open only the approved absolute filename,
       outside the loader's RUNPATH and LD_LIBRARY_PATH search for libcurl itself. */
    for (size_t i = 0; i < sizeof(k_curl_names) / sizeof(k_curl_names[0]); i++) {
        for (size_t j = 0; j < sizeof(k_system_dirs) / sizeof(k_system_dirs[0]); j++) {
            char path[64];
            char resolved[PATH_MAX];
            void *library;
            snprintf(path, sizeof(path), "%s/%s", k_system_dirs[j], k_curl_names[i]);
            if (!opener->resolve(path, resolved, sizeof(resolved)) ||
                !curl_system_path_allowed(resolved)) continue;
            library = opener->open(resolved);
            if (!library) continue;
            if (package_http_curl_bind(api, opener->lookup, library) &&
                api->global_init((long)NK_CURL_GLOBAL_DEFAULT) == 0) return true;
            memset(api, 0, sizeof(*api));
            (void)opener->close(library);
        }
    }
    return false;
}

typedef enum {
    CURL_SYSTEM_UNTRIED, CURL_SYSTEM_LOADING, CURL_SYSTEM_BOUND, CURL_SYSTEM_MISSING,
    CURL_SYSTEM_SIDECAR
} CurlSystemState;

static CurlSystemState curl_system_load(PackageCurlApi *api) {
    static const PackageCurlOpener opener = {nk_platform_real_path, curl_system_open,
                                             curl_system_symbol, dlclose};
    char executable[PATH_MAX];
    char *basename;

    if (!nk_platform_get_executable_path(executable, sizeof(executable)) ||
        !(basename = strrchr(executable, '/'))) return CURL_SYSTEM_MISSING;
    basename++;
    for (size_t i = 0; i < sizeof(k_curl_names) / sizeof(k_curl_names[0]); i++) {
        struct stat entry;
        size_t remaining = sizeof(executable) - (size_t)(basename - executable);
        size_t length = strlen(k_curl_names[i]);
        if (length >= remaining) return CURL_SYSTEM_MISSING;
        memcpy(basename, k_curl_names[i], length + 1u);
        /* Check even broken symlinks. Looking after dlopen would let initializers run. */
        if (lstat(executable, &entry) == 0) return CURL_SYSTEM_SIDECAR;
        if (errno != ENOENT) return CURL_SYSTEM_MISSING;
    }
    return package_http_curl_load(api, &opener) ? CURL_SYSTEM_BOUND : CURL_SYSTEM_MISSING;
}

static const PackageCurlApi *curl_system_api(bool *sidecar) {
    static int state = CURL_SYSTEM_UNTRIED;
    static PackageCurlApi api;
    int untried = CURL_SYSTEM_UNTRIED;
    int result;
    if (__atomic_compare_exchange_n(&state, &untried, CURL_SYSTEM_LOADING, false, __ATOMIC_SEQ_CST,
                                    __ATOMIC_SEQ_CST)) {
        result = curl_system_load(&api);
        __atomic_store_n(&state, result, __ATOMIC_SEQ_CST);
    } else {
        while ((result = __atomic_load_n(&state, __ATOMIC_SEQ_CST)) == CURL_SYSTEM_LOADING) {
            sched_yield();
        }
    }
    if (sidecar) *sidecar = result == CURL_SYSTEM_SIDECAR;
    return result == CURL_SYSTEM_BOUND ? &api : NULL;
}
#endif

const PackageCurlApi *package_http_curl_system(void) {
#if PACKAGE_HTTP_SYSTEM_CURL
    return curl_system_api(NULL);
#else
    return NULL;
#endif
}

static size_t curl_on_header(char *data, size_t size, size_t count, void *userdata) {
    PackageCurlRequest *request = (PackageCurlRequest *)userdata;
    size_t length = size * count;
    size_t start = 9u;
    size_t end = length;
    /* Lines after the answer was handed out are a body's trailers, not its headers. */
    if (request->answered) return length;
    if (length >= 5u && memcmp(data, "HTTP/", 5u) == 0) {
        /* A new status line: what an interim answer (a 1xx) said is not this answer's. */
        request->has_location = false;
        request->media_type[0] = '\0';
        request->location[0] = '\0';
        return length;
    }
    if (length == 0u || data[0] == '\r' || data[0] == '\n') {
        request->headers_ended = true;
        return length;
    }
    bool type = length >= 13u && ascii_ncasecmp(data, "content-type:", 13u) == 0;
    if (type) start = 13u;
    else if (length <= start || ascii_ncasecmp(data, "location:", start) != 0) return length;
    while (start < end && (data[start] == ' ' || data[start] == '\t')) start++;
    while (end > start && (data[end - 1u] == '\r' || data[end - 1u] == '\n' ||
                           data[end - 1u] == ' ' || data[end - 1u] == '\t')) end--;
    if (type) {
        if (request->media_type[0] || end == start || end - start >= sizeof(request->media_type))
            strcpy(request->media_type, "?");
        else {
            memcpy(request->media_type, data + start, end - start);
            request->media_type[end - start] = '\0';
        }
        return length;
    }
    request->has_location = true;
    request->location[0] = '\0';   /* one too long to carry stays empty, and so is refused */
    if (end - start < sizeof(request->location)) {
        memcpy(request->location, data + start, end - start);
        request->location[end - start] = '\0';
    }
    return length;
}

static size_t curl_on_body(char *data, size_t size, size_t count, void *userdata) {
    PackageCurlRequest *request = (PackageCurlRequest *)userdata;
    size_t length = size * count;
    request->body_started = true;
    if (request->chunk_taken < request->chunk_size) {
        /* The last chunk is not read yet: libcurl keeps this one and gives it again. */
        request->paused = true;
        return NK_CURL_WRITEFUNC_PAUSE;
    }
    if (length == 0u) return 0u;
    if (length > request->chunk_capacity) {
        unsigned char *grown;
        if (length > NK_CURL_CHUNK_MAX) return 0u;   /* not the whole chunk: the transfer fails */
        grown = (unsigned char *)realloc(request->chunk, length);
        if (!grown) return 0u;
        request->chunk = grown;
        request->chunk_capacity = length;
    }
    memcpy(request->chunk, data, length);
    request->chunk_size = length;
    request->chunk_taken = 0u;
    return length;
}

static void curl_request_fail(PackageCurlRequest *request) {
    request->done = true;
    request->result = -1;
}

/* Lets libcurl work on the transfer once, without waiting, and notes when it ended. */
static void curl_request_step(PackageCurlRequest *request) {
    const PackageCurlApi *api = request->api;
    int running = 0;
    int queued = 0;
    /* A positive code is an error; -1 (call again) is a libcurl of long ago, and harmless. */
    if (api->multi_perform(request->multi, &running) > 0) {
        curl_request_fail(request);
        return;
    }
    for (;;) {
        const PackageCurlMessage *message =
            (const PackageCurlMessage *)api->multi_info_read(request->multi, &queued);
        if (!message) break;
        if (message->msg == NK_CURLMSG_DONE && message->easy_handle == request->easy) {
            request->done = true;
            request->result = message->data.result;
        }
    }
    /* Nothing running and no result: never read as a finished answer. */
    if (!request->done && running == 0) curl_request_fail(request);
}

/* Waits for the network a moment, so that a cancel is seen soon. */
static void curl_request_wait(PackageCurlRequest *request) {
    if (request->api->multi_poll(request->multi, NULL, 0u, NK_CURL_WAIT_MS, NULL) > 0) {
        curl_request_fail(request);
    }
}

static bool curl_request_read(PackageCurlRequest *request, unsigned char *buffer,
                              size_t capacity, size_t *bytes_read) {
    if (bytes_read) *bytes_read = 0u;
    if (!request || !buffer || !bytes_read || capacity == 0u) return false;
    for (;;) {
        if (request->chunk_taken < request->chunk_size) {
            size_t left = request->chunk_size - request->chunk_taken;
            size_t take = left < capacity ? left : capacity;
            memcpy(buffer, request->chunk + request->chunk_taken, take);
            request->chunk_taken += take;
            *bytes_read = take;
            return true;
        }
        /* The end of the body, or libcurl's failure: a body cut short, a stall, a TLS error. */
        if (request->done) return request->result == 0;
        if (http_cancel_requested(request->cancel)) return false;
        if (request->paused) {
            request->paused = false;
            if (request->api->easy_pause(request->easy, NK_CURLPAUSE_CONT) != 0) {
                curl_request_fail(request);
            }
            continue;
        }
        curl_request_step(request);
        if (!request->done && !request->paused && request->chunk_taken == request->chunk_size) {
            curl_request_wait(request);
        }
    }
}

static void curl_request_free(PackageCurlRequest *request) {
    if (!request) return;
    if (request->added) request->api->multi_remove_handle(request->multi, request->easy);
    if (request->easy) request->api->easy_cleanup(request->easy);
    if (request->multi) request->api->multi_cleanup(request->multi);
    free(request->chunk);
    free(request);
}

/* https only, and no space or control character: the text is a server's (a Location). */
static bool curl_url_sendable(const char *url) {
    if (!url || strncmp(url, "https://", 8u) != 0) return false;
    for (const unsigned char *p = (const unsigned char *)url; *p; p++) {
        if (*p <= 0x20u || *p == 0x7fu) return false;
    }
    return true;
}

static bool curl_user_agent_sendable(const char *user_agent) {
    if (!user_agent || !user_agent[0]) return false;
    for (const unsigned char *p = (const unsigned char *)user_agent; *p; p++) {
        if (*p < 0x20u || *p == 0x7fu) return false;   /* a line break would start a header */
    }
    return true;
}

/* Every option must be taken: one libcurl refuses is a request that is not made. */
static bool curl_request_configure(PackageCurlRequest *request, const char *url,
                                   const char *user_agent) {
    const PackageCurlApi *api = request->api;
    void *easy = request->easy;
    int protocols;
    if (api->easy_setopt(easy, NK_CURLOPT_URL, url) != 0 ||
        api->easy_setopt(easy, NK_CURLOPT_USERAGENT, user_agent) != 0 ||
        /* The redirect rule is the caller's (package_http_open_following), never libcurl's. */
        api->easy_setopt(easy, NK_CURLOPT_FOLLOWLOCATION, 0L) != 0 ||
        /* libcurl's defaults, asked for by name: the certificate chain and the host name are
           checked against the system's trust store. Nothing here turns either off. */
        api->easy_setopt(easy, NK_CURLOPT_SSL_VERIFYPEER, 1L) != 0 ||
        api->easy_setopt(easy, NK_CURLOPT_SSL_VERIFYHOST, 2L) != 0 ||
        /* No signal handler in a threaded program: libcurl leaves signals alone, and the
           calling thread holds SIGPIPE back itself (curl_sigpipe_hold). */
        api->easy_setopt(easy, NK_CURLOPT_NOSIGNAL, 1L) != 0 ||
        /* With NOSIGNAL, a synchronous DNS lookup can outlast CONNECTTIMEOUT.
           LOW_SPEED measures transfer speed over time, as opposed to receive idle time. */
        api->easy_setopt(easy, NK_CURLOPT_CONNECTTIMEOUT_MS, 15000L) != 0 ||
        api->easy_setopt(easy, NK_CURLOPT_LOW_SPEED_LIMIT, 1L) != 0 ||
        api->easy_setopt(easy, NK_CURLOPT_LOW_SPEED_TIME, 30L) != 0 ||
        /* A proxy's own answer to CONNECT is not the server's: its headers stay out. */
        api->easy_setopt(easy, NK_CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L) != 0 ||
        api->easy_setopt(easy, NK_CURLOPT_HEADERFUNCTION, curl_on_header) != 0 ||
        api->easy_setopt(easy, NK_CURLOPT_HEADERDATA, (void *)request) != 0 ||
        api->easy_setopt(easy, NK_CURLOPT_WRITEFUNCTION, curl_on_body) != 0 ||
        api->easy_setopt(easy, NK_CURLOPT_WRITEDATA, (void *)request) != 0) {
        return false;
    }
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    if (s_http_test_port) {
        /* Keep the logical host, including on each redirect. Map every connection to
           loopback and ignore proxy settings. curl_url_sendable already checked HTTPS. */
        enum { NK_CURLOPT_PROXY = 10004, NK_CURLOPT_CONNECT_TO = 10243 };
        char local[2048];
        int n = snprintf(local, sizeof local, "%.4s%s", url, url + strlen("https"));
        snprintf(request->destination, sizeof request->destination, "::127.0.0.1:%u",
                 (unsigned)s_http_test_port);
        request->connect_to.data = request->destination;
        return n > 0 && (size_t)n < sizeof local &&
               api->easy_setopt(easy, NK_CURLOPT_PROXY, "") == 0 &&
               api->easy_setopt(easy, NK_CURLOPT_CONNECT_TO, &request->connect_to) == 0 &&
               api->easy_setopt(easy, NK_CURLOPT_URL, local) == 0 &&
               api->easy_setopt(easy, NK_CURLOPT_PROTOCOLS, 1L) == 0; /* CURLPROTO_HTTP */
    }
#endif
    /* HTTPS and nothing else: by name where libcurl has that option (7.85), by bit before. */
    protocols = api->easy_setopt(easy, NK_CURLOPT_PROTOCOLS_STR, "https");
    if (protocols == NK_CURLE_UNKNOWN_OPTION) {
        protocols = api->easy_setopt(easy, NK_CURLOPT_PROTOCOLS, (long)NK_CURLPROTO_HTTPS);
    }
    return protocols == 0;
}

static bool curl_read(void *context, unsigned char *buffer, size_t capacity,
                      size_t *bytes_read);
static void curl_close(void *context);

/* A request that ended without an answer: by a cancel, named as WinHTTP's transport names it
   (package_http_winhttp_open_failure), else in the given words. */
static bool curl_request_unanswered(PackageCurlRequest *request, PackageHttpHop *hop,
                                    const char *failure) {
    hop->failure = http_cancel_requested(request->cancel) ? k_request_ended : failure;
    curl_request_free(request);
    return false;
}

static bool curl_request_open(const PackageCurlClient *client, const char *url,
                              const char *user_agent, PackageHttpHop *hop) {
    const PackageCurlApi *api = client ? client->api : NULL;
    PackageCurlRequest *request;
    long status = 0;
    long long announced = -1;
    if (!hop) return false;
    memset(hop, 0, sizeof(*hop));
    if (nk_offline()) {
        hop->refused = PACKAGE_HTTP_REFUSED_OFFLINE;
        return false;
    }
    if (client && http_cancel_requested(client->cancel)) {
        hop->refused = k_request_cancelled;
        return false;
    }
    if (!api) {
        hop->refused = PACKAGE_HTTP_REFUSED_NO_CLIENT;
        return false;
    }
    if (!curl_url_sendable(url)) {
        hop->refused = "refused: the address is not one to send";
        return false;
    }
    if (!curl_user_agent_sendable(user_agent)) {
        hop->refused = "refused: the user agent holds a control character";
        return false;
    }
    request = (PackageCurlRequest *)calloc(1u, sizeof(*request));
    if (!request) return false;
    request->api = api;
    request->cancel = client->cancel;
    request->easy = api->easy_init();
    request->multi = api->multi_init();
    if (!request->easy || !request->multi || !curl_request_configure(request, url, user_agent) ||
        /* The key as "Authorization: Bearer", from libcurl's own option for it: sent to the
           server only, never to a proxy, and no redirect is followed. */
        (client->key &&
         (!bearer_key_sendable(client->key) ||
          api->easy_setopt(request->easy, NK_CURLOPT_HTTPAUTH, (long)NK_CURLAUTH_BEARER) != 0 ||
          api->easy_setopt(request->easy, NK_CURLOPT_XOAUTH2_BEARER, client->key) != 0)) ||
        api->multi_add_handle(request->multi, request->easy) != 0) {
        hop->failure = "libcurl did not take the request";
        curl_request_free(request);
        return false;
    }
    request->added = true;
    /* Until the answer's headers are whole: a status of 200 or more, body bytes, or the end. */
    for (;;) {
        curl_request_step(request);
        if (request->done || request->body_started) break;
        if (request->headers_ended) {
            long interim = 0;
            request->headers_ended = false;
            if (api->easy_getinfo(request->easy, NK_CURLINFO_RESPONSE_CODE, &interim) != 0) {
                curl_request_fail(request);
                break;
            }
            if (interim >= 200) break;
        }
        if (http_cancel_requested(request->cancel)) {
            return curl_request_unanswered(request, hop, NULL);
        }
        curl_request_wait(request);
        if (request->done) break;
    }
    if (request->done && request->result != 0) {
        /* No answer: no connection, a timeout, or a certificate libcurl did not accept. */
        const char *words = request->result > 0 ? api->easy_strerror(request->result) : NULL;
        long tunnel = 0;
        if (api->easy_getinfo(request->easy, NK_CURLINFO_HTTP_CONNECTCODE, &tunnel) == 0 && tunnel == 407)
            hop->status = 407;
        return curl_request_unanswered(request, hop, words && words[0] ? words
                                       : "libcurl ended the request without an answer");
    }
    if (api->easy_getinfo(request->easy, NK_CURLINFO_RESPONSE_CODE, &status) != 0 ||
        status < 200 || status > 599) {
        return curl_request_unanswered(request, hop, "libcurl gave no HTTP status");
    }
    if (api->easy_getinfo(request->easy, NK_CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &announced) != 0) {
        announced = -1;
    }
    request->answered = true;
    hop->status = (int)status;
    hop->location = request->has_location ? request->location : NULL;
    hop->has_content_length = announced >= 0;
    memcpy(hop->media_type, request->media_type, sizeof(hop->media_type));
    hop->content_length = announced >= 0 ? (uint64_t)announced : 0u;
    hop->context = request;
    hop->read = curl_read;
    hop->close = curl_close;
    return true;
}

#if PACKAGE_HTTP_SYSTEM_CURL
/* A TLS library may write to a connection the server has already closed, which raises SIGPIPE
   in the writing thread, and a SIGPIPE nobody handles ends the player. libcurl is told to
   leave signals alone (NOSIGNAL), so the thread that calls it holds SIGPIPE back for the
   length of the call and takes the one the call raised before it lets signals through again.
   On Linux the mask is the calling thread's own: no other thread and no handler is touched. */
typedef struct {
    sigset_t saved;
    bool held;
    bool pending_before;
} CurlSigpipeHold;

static void curl_sigpipe_hold(CurlSigpipeHold *hold) {
    sigset_t only_pipe;
    sigset_t pending;
    sigemptyset(&only_pipe);
    sigaddset(&only_pipe, SIGPIPE);
    hold->pending_before = sigpending(&pending) == 0 && sigismember(&pending, SIGPIPE) == 1;
    hold->held = sigprocmask(SIG_BLOCK, &only_pipe, &hold->saved) == 0;
}

static void curl_sigpipe_release(CurlSigpipeHold *hold) {
    if (!hold->held) return;
    if (!hold->pending_before) {
        const struct timespec at_once = {0, 0};
        sigset_t only_pipe;
        sigemptyset(&only_pipe);
        sigaddset(&only_pipe, SIGPIPE);
        while (sigtimedwait(&only_pipe, NULL, &at_once) == SIGPIPE) {
        }
    }
    (void)sigprocmask(SIG_SETMASK, &hold->saved, NULL);
}
#else
typedef struct {
    char unused;
} CurlSigpipeHold;

static void curl_sigpipe_hold(CurlSigpipeHold *hold) {
    hold->unused = 0;
}

static void curl_sigpipe_release(CurlSigpipeHold *hold) {
    (void)hold;
}
#endif

static bool curl_read(void *context, unsigned char *buffer, size_t capacity,
                      size_t *bytes_read) {
    CurlSigpipeHold hold;
    bool ok;
    curl_sigpipe_hold(&hold);
    ok = curl_request_read((PackageCurlRequest *)context, buffer, capacity, bytes_read);
    curl_sigpipe_release(&hold);
    return ok;
}

static void curl_close(void *context) {
    CurlSigpipeHold hold;
    curl_sigpipe_hold(&hold);
    curl_request_free((PackageCurlRequest *)context);
    curl_sigpipe_release(&hold);
}

bool package_http_curl_get_once(void *context, const char *url, const char *user_agent,
                                PackageHttpHop *hop) {
    CurlSigpipeHold hold;
    bool ok;
    curl_sigpipe_hold(&hold);
    ok = curl_request_open((const PackageCurlClient *)context, url, user_agent, hop);
    curl_sigpipe_release(&hold);
    return ok;
}

/* The native senders behind the two entry points below, or none where this build has no
   native HTTPS client. */
typedef bool (*PackageNativeRequest)(void *context, const char *url, const char *allowed_hosts,
                                     PackageHttpResponse *response, const char *method,
                                     const char *content_type, const void *body,
                                     size_t body_size, bool follow_redirects,
                                     bool require_success, const char *key);
#if PACKAGE_HTTP_WINHTTP
static const PackageHttpOpen k_native_open = winhttp_open;
static const PackageNativeRequest k_native_request = winhttp_open_request;
#elif PACKAGE_HTTP_SYSTEM_CURL
static bool curl_native(void *context, const char *url, const char *allowed_hosts,
                        PackageHttpResponse *response, bool follow, bool require_success,
                        const char *key) {
    const PackageHttpOptions *options = (const PackageHttpOptions *)context;
    PackageCurlClient client;
    bool sidecar;
    if (!response) return false;
    client.api = curl_system_api(&sidecar);
    client.cancel = options ? options->cancel : NULL;
    client.key = key;
    if (sidecar && !http_cancel_requested(client.cancel)) {
        memset(response, 0, sizeof(*response));
        response->refused = PACKAGE_HTTP_REFUSED_LOCAL_CURL;
        return false;
    }
    return http_open_hops(package_http_curl_get_once, &client, options, url, allowed_hosts,
                          response, follow, require_success);
}

static bool curl_open(void *context, const char *url, const char *allowed_hosts,
                      PackageHttpResponse *response) {
    return curl_native(context, url, allowed_hosts, response, true, true, NULL);
}

/* GET only, in the shapes its callers use: redirects followed, or one request, and the answer
   comes back whatever its status. One request that must answer 200 has no caller, and sends
   nothing, like any other method. */
static bool curl_open_request(void *context, const char *url, const char *allowed_hosts,
                              PackageHttpResponse *response, const char *method,
                              const char *content_type, const void *body, size_t body_size,
                              bool follow_redirects, bool require_success, const char *key) {
    (void)content_type;
    (void)body;
    if (!response) return false;
    memset(response, 0, sizeof(*response));
    if (!method || strcmp(method, "GET") != 0 || body_size != 0u ||
        (require_success && !follow_redirects) || (key && follow_redirects)) {
        return false;
    }
    return curl_native(context, url, allowed_hosts, response, follow_redirects, require_success,
                       key);
}

static const PackageHttpOpen k_native_open = curl_open;
static const PackageNativeRequest k_native_request = curl_open_request;
#elif defined(__ANDROID__)
/* The system's own HTTPS client (HttpsGet.java through nk_platform_android_https_get), one GET
   at a time, under the redirect rule every host keeps (http_open_hops). It serves the GET-only
   features (#5102): the update check and download, cover art, the server list, news and the
   cheat database, each behind its own switch. A request with a body, or with a key (Add to
   Steam's pictures, which no Android build offers), is refused.
   The request's own thread owns the Java answer: it reads the cancel and Go offline between
   its short waits for the network, and closes the answer itself (#5211). */
typedef struct {
    NkAndroidHttps *answer;
    NkAndroidHttpsHead head;   /* hop->location points into it */
    PackageHttpCancel *cancel;
} AndroidHop;

static bool android_http_go_on(void *context) {
    return !http_cancel_requested((PackageHttpCancel *)context);
}

static bool android_hop_read(void *context, unsigned char *buffer, size_t capacity,
                             size_t *bytes_read) {
    AndroidHop *hop = (AndroidHop *)context;
    if (!http_cancel_requested(hop->cancel) &&
        nk_platform_android_https_read(hop->answer, buffer, capacity, bytes_read) &&
        !http_cancel_requested(hop->cancel)) {
        return true;
    }
    if (bytes_read) *bytes_read = 0;
    return false;
}

static void android_hop_close(void *context) {
    AndroidHop *hop = (AndroidHop *)context;
    nk_platform_android_https_close(hop->answer);
    free(hop);
}

static bool android_get_once(void *context, const char *url, const char *user_agent,
                             PackageHttpHop *hop) {
    PackageHttpCancel *cancel = (PackageHttpCancel *)context;
    memset(hop, 0, sizeof(*hop));
    if (http_cancel_requested(cancel)) {
        hop->refused = nk_offline() ? PACKAGE_HTTP_REFUSED_OFFLINE : k_request_cancelled;
        return false;
    }
    AndroidHop *state = (AndroidHop *)calloc(1u, sizeof(*state));
    if (!state) return false;
    state->cancel = cancel;
    const bool answered = nk_platform_android_https_get(url, user_agent, android_http_go_on, cancel,
                                                        &state->head, &state->answer);
    if (!answered || http_cancel_requested(cancel)) {
        /* It may have been sent, so a cancel is a failure here and no refusal. */
        if (http_cancel_requested(cancel)) hop->failure = k_request_ended;
        if (answered) android_hop_close(state);
        else free(state);
        return false;
    }
    hop->status = state->head.status;
    hop->location = state->head.location[0] ? state->head.location : NULL;
    hop->has_content_length = state->head.has_length;
    hop->content_length = state->head.length;
    snprintf(hop->media_type, sizeof(hop->media_type), "%s", state->head.media_type);
    hop->context = state;
    hop->read = android_hop_read;
    hop->close = android_hop_close;
    return true;
}

static bool android_open(void *context, const char *url, const char *allowed_hosts,
                         PackageHttpResponse *response) {
    const PackageHttpOptions *options = (const PackageHttpOptions *)context;
    return http_open_hops(android_get_once, options ? options->cancel : NULL, options, url,
                          allowed_hosts, response, true, true);
}

/* The request form the news and cheat database use: GET only, redirects followed, or one
   request whose answer comes back whatever its status, as curl_open_request's. */
static bool android_request(void *context, const char *url, const char *allowed_hosts,
                            PackageHttpResponse *response, const char *method,
                            const char *content_type, const void *body, size_t body_size,
                            bool follow_redirects, bool require_success, const char *key) {
    const PackageHttpOptions *options = (const PackageHttpOptions *)context;
    (void)content_type;
    if (!response) return false;
    memset(response, 0, sizeof(*response));
    if (!method || strcmp(method, "GET") != 0 || body || body_size != 0u || key) return false;
    return http_open_hops(android_get_once, options ? options->cancel : NULL, options, url,
                          allowed_hosts, response, follow_redirects, require_success);
}

static const PackageHttpOpen k_native_open = android_open;
static const PackageNativeRequest k_native_request = android_request;
#else
static const PackageHttpOpen k_native_open = NULL;
static const PackageNativeRequest k_native_request = NULL;
#endif

PackageHttpOpen package_builder_native_transport(void) {
    return k_native_open;
}

bool package_builder_can_download(void) {
#if PACKAGE_HTTP_SYSTEM_CURL
    return package_http_curl_system() != NULL;
#else
    return k_native_open != NULL;
#endif
}

bool package_builder_native_transport_request(
    void *options, const char *url, const char *allowed_hosts,
    const char *method, const char *content_type,
    const void *body, size_t body_size, PackageHttpResponse *response) {
    if (!k_native_request) {
        if (response) memset(response, 0, sizeof(*response));
        return false;
    }
    return k_native_request(options, url, allowed_hosts, response, method, content_type,
                            body, body_size, false, false, NULL);
}

bool package_builder_native_transport_get_with_key(
    void *options, const char *url, const char *key_host, const char *key,
    PackageHttpResponse *response) {
    if (response) memset(response, 0, sizeof(*response));
    if (!k_native_request || !response || !key_host || strchr(key_host, ';') ||
        !allowed_url(url, key_host) || !bearer_key_sendable(key)) return false;
    return k_native_request(options, url, key_host, response, "GET", NULL, NULL, 0u, false, false,
                            key);
}

bool package_builder_native_transport_get_following(
    void *options, const char *url, const char *allowed_hosts, PackageHttpResponse *response) {
    if (!k_native_request) {
        if (response) memset(response, 0, sizeof(*response));
        return false;
    }
    return k_native_request(options, url, allowed_hosts, response, "GET", NULL, NULL, 0u,
                            true, false, NULL);
}

/* What a canceled download of the build tools says, wherever the cancel reached it. */
static const char k_download_cancelled[] =
    "The download was canceled. Temporary bytes were discarded.";

static void prereq_path_too_long(char *code, size_t code_size, char *message,
                                 size_t message_size) {
    if (code && code_size) snprintf(code, code_size, "PATH_TOO_LONG");
    if (message && message_size) snprintf(message, message_size,
        "The path to Nakagawa's data folder is too long for the build tools. Use a shorter data folder location, then try again.");
}

/* A folder or file the build tools install could not make or write (#5411). The card says the
   disk is full, or the path too long, only when the OS said so; any other cause is `other_code`
   with the OS's own reason. `action` completes "Nakagawa couldn't". */
static void prereq_storage_failure(int os_error, const char *action, const char *other_code,
                                   char *code, size_t code_size, char *message,
                                   size_t message_size) {
    if (nk_platform_os_error_is_path_too_long(os_error)) {
        prereq_path_too_long(code, code_size, message, message_size);
        return;
    }
    if (nk_platform_os_error_is_disk_full(os_error)) {
        if (code && code_size) snprintf(code, code_size, "DISK_FULL");
        if (message && message_size) snprintf(message, message_size,
            "The disk is full, so Nakagawa couldn't %s. Free some disk space, then try again.",
            action);
        return;
    }
    char reason[160] = "";
    (void)nk_platform_describe_os_error(os_error, reason, sizeof(reason));
    /* Windows ends its reasons with a full stop; the sentence has its own. */
    size_t len = strlen(reason);
    if (len > 0u && reason[len - 1u] == '.') reason[len - 1u] = '\0';
    if (code && code_size) snprintf(code, code_size, "%s", other_code);
    if (message && message_size) snprintf(message, message_size,
        "Nakagawa couldn't %s%s%s. Check that Nakagawa can write to its data folder, then try again.",
        action, reason[0] ? ": " : "", reason);
}

/* Makes <parent>/<name>, or `parent` itself when name is NULL, and writes its path to `out`. */
static bool prereq_make_folder(char *out, size_t out_size, const char *parent, const char *name,
                               const char *action, char *code, size_t code_size, char *message,
                               size_t message_size) {
    int n = name ? snprintf(out, out_size, "%s%c%s", parent, nk_platform_path_separator(), name)
                 : snprintf(out, out_size, "%s", parent);
    if (n < 0 || (size_t)n >= out_size) {
        prereq_path_too_long(code, code_size, message, message_size);
        return false;
    }
    if (nk_platform_mkdir_p(out)) return true;
    int os_error = nk_platform_last_os_error();
    if (nk_platform_path_exceeds_limit(out, true)) {
        prereq_path_too_long(code, code_size, message, message_size);
    } else {
        prereq_storage_failure(os_error, action, "DISK_WRITE_FAILED", code, code_size, message,
                               message_size);
    }
    return false;
}

static const char k_save_tools_action[] = "save the downloaded tools";

bool package_builder_download_verified(
    const PackagePrerequisite *item, const char *destination,
    PackageHttpOpen transport, void *transport_context,
    PackageDownloadContinue progress, void *progress_context,
    char *error_code, size_t error_code_size,
    char *error_message, size_t error_message_size) {
    PackageHttpResponse response;
    PackageHttpOpen open_transport = transport;
    FILE *partial_file = NULL;
    char partial_path[NK_MAX_PATH];
    unsigned char buffer[64 * 1024];
    uint64_t received = 0;
    bool ok = false;
    bool response_open = false;
    /* The project's own SHA-256 (nk_shared_helpers.h), the same on every host: the download
       no longer depends on Windows CNG (#5102). */
    NkSha256 hash;
    uint8_t digest[32];
    if (error_code && error_code_size) error_code[0] = '\0';
    if (error_message && error_message_size) error_message[0] = '\0';
    memset(&response, 0, sizeof(response));
    if (!item || !destination || !item->size_bytes ||
        strlen(item->sha256) != 64 || !allowed_url(item->url, item->allowed_hosts)) {
        if (error_code && error_code_size) snprintf(error_code, error_code_size, "MANIFEST_INVALID");
        if (error_message && error_message_size) snprintf(error_message, error_message_size,
            "The list of build tools to download is damaged. Reinstall Nakagawa to restore it.");
        return false;
    }
#if defined(_WIN32) || defined(_WIN64)
    if (!open_transport) open_transport = winhttp_open;
#else
    if (!open_transport) {
        if (error_code && error_code_size) snprintf(error_code, error_code_size, "PLATFORM_UNSUPPORTED");
        if (error_message && error_message_size) snprintf(error_message, error_message_size,
            "Downloading the build tools works on 64-bit Windows only. Linux isn't supported yet.");
        return false;
    }
#endif
    int partial_len = snprintf(partial_path, sizeof(partial_path), "%s.part", destination);
    if (partial_len < 0 || (size_t)partial_len >= sizeof(partial_path)) {
        prereq_path_too_long(error_code, error_code_size, error_message, error_message_size);
        return false;
    }
    if (!open_transport(transport_context, item->url, item->allowed_hosts, &response)) {
        if (error_code && error_code_size) snprintf(error_code, error_code_size, "OFFLINE_OR_NETWORK_ERROR");
        if (error_message && error_message_size) snprintf(error_message, error_message_size,
            "Could not reach %s. Check the connection and retry.", item->host);
        goto done;
    }
    response_open = true;
    if (!response.final_url || !allowed_url(response.final_url, item->allowed_hosts)) {
        if (error_code && error_code_size) snprintf(error_code, error_code_size, "REDIRECT_REJECTED");
        if (error_message && error_message_size) snprintf(error_message, error_message_size,
            "The download redirected outside the approved HTTPS hosts (%s). Retry from the official source.", item->allowed_hosts);
        goto done;
    }
    if (!response.read || (response.has_content_length && response.content_length != item->size_bytes)) {
        if (error_code && error_code_size) snprintf(error_code, error_code_size, "SIZE_MISMATCH");
        if (error_message && error_message_size) snprintf(error_message, error_message_size,
            "The server reported the wrong size for %s. Retry the download.", item->name);
        goto done;
    }
    nk_platform_clear_stream_error();
    partial_file = nk_fopen_utf8(partial_path, "wb");
    if (!partial_file) {
        int os_error = nk_platform_last_stream_error();
        if (nk_platform_path_exceeds_limit(partial_path, false)) {
            prereq_path_too_long(error_code, error_code_size, error_message, error_message_size);
        } else {
            prereq_storage_failure(os_error, k_save_tools_action, "DISK_WRITE_FAILED", error_code,
                                   error_code_size, error_message, error_message_size);
        }
        goto done;
    }
    nk_sha256_init(&hash);
    for (;;) {
        size_t count = 0;
        if (!response.read(response.context, buffer, sizeof(buffer), &count)) {
            if (error_code && error_code_size) snprintf(error_code, error_code_size, "OFFLINE_OR_NETWORK_ERROR");
            if (error_message && error_message_size) snprintf(error_message, error_message_size,
                "The connection stopped while downloading %s. Retry the download.", item->name);
            goto done;
        }
        if (count == 0) break;
        if (received > item->size_bytes || count > item->size_bytes - received) {
            if (error_code && error_code_size) snprintf(error_code, error_code_size, "SIZE_MISMATCH");
            if (error_message && error_message_size) snprintf(error_message, error_message_size,
                "The download for %s is larger than expected, so it was discarded.", item->name);
            goto done;
        }
        nk_platform_clear_stream_error();
        if (fwrite(buffer, 1, count, partial_file) != count) {
            prereq_storage_failure(nk_platform_last_stream_error(), k_save_tools_action,
                                   "DISK_WRITE_FAILED", error_code, error_code_size, error_message,
                                   error_message_size);
            goto done;
        }
        nk_sha256_update(&hash, buffer, count);
        received += count;
        if (progress && !progress(progress_context, received, item->size_bytes)) {
            if (error_code && error_code_size) snprintf(error_code, error_code_size, "INSTALL_CANCELLED");
            if (error_message && error_message_size) snprintf(error_message, error_message_size,
                "%s", k_download_cancelled);
            goto done;
        }
    }
    if (received != item->size_bytes) {
        if (error_code && error_code_size) snprintf(error_code, error_code_size, "TRUNCATED_BODY");
        if (error_message && error_message_size) snprintf(error_message, error_message_size,
            "The download ended at %llu of %llu bytes for %s. Retry the download.",
            (unsigned long long)received, (unsigned long long)item->size_bytes, item->name);
        goto done;
    }
    nk_sha256_finish(&hash, digest);
    {
        static const char hex[] = "0123456789abcdef";
        char actual[65];
        for (size_t i = 0; i < sizeof(digest); i++) {
            actual[i * 2] = hex[digest[i] >> 4];
            actual[i * 2 + 1] = hex[digest[i] & 15];
        }
        actual[64] = '\0';
        /* The manifest's digest may be written in either case (64 characters, checked above). */
        if (ascii_ncasecmp(actual, item->sha256, sizeof(actual)) != 0) {
            if (error_code && error_code_size) snprintf(error_code, error_code_size, "HASH_MISMATCH");
            if (error_message && error_message_size) snprintf(error_message, error_message_size,
                "The download for %s didn't match its checksum, so it was discarded. Try again.", item->name);
            goto done;
        }
    }
    nk_platform_clear_stream_error();
    if (fflush(partial_file) != 0) {
        prereq_storage_failure(nk_platform_last_stream_error(), k_save_tools_action,
                               "DISK_WRITE_FAILED", error_code, error_code_size, error_message,
                               error_message_size);
        goto done;
    }
    nk_platform_clear_stream_error();
    if (fclose(partial_file) != 0) {
        partial_file = NULL;
        prereq_storage_failure(nk_platform_last_stream_error(), k_save_tools_action,
                               "DISK_WRITE_FAILED", error_code, error_code_size, error_message,
                               error_message_size);
        goto done;
    }
    partial_file = NULL;
    if (nk_replace_wait_utf8(partial_path, destination) != 0) {
        prereq_storage_failure(nk_platform_last_os_error(), k_save_tools_action,
                               "DESTINATION_WRITE_FAILED", error_code, error_code_size,
                               error_message, error_message_size);
        goto done;
    }
    ok = true;
done:
    if (partial_file) fclose(partial_file);
    if (!ok) nk_remove_utf8(partial_path);
    if (response_open && response.close) response.close(response.context);
    return ok;
}

#if defined(_WIN32) || defined(_WIN64)
static bool bootstrap_path_is_link(const char *path) {
    uint64_t size;
    return nk_platform_inspect_entry(path, &size) == NK_ENTRY_OTHER;
}

static bool bootstrap_remove_tree(const char *path) {
    return nk_platform_remove_tree(path, NULL);
}

static bool bootstrap_cancel_requested(PackageBootstrapSession *session) {
    return InterlockedCompareExchange((volatile LONG *)&session->cancel_requested, 0, 0) != 0;
}

static bool bootstrap_report_progress(void *context, uint64_t received,
                                       uint64_t expected) {
    PackageBootstrapSession *session = (PackageBootstrapSession *)context;
    (void)expected;
    InterlockedExchange64((volatile LONG64 *)&session->received_bytes, (LONG64)received);
    return !bootstrap_cancel_requested(session);
}

static bool bootstrap_expand_python(PackageBootstrapSession *session) {
    WCHAR system_directory_w[MAX_PATH];
    char system_directory[NK_MAX_PATH];
    char tar_exe[NK_MAX_PATH];
    char log_path[NK_MAX_PATH];
    DWORD len = GetSystemDirectoryW(system_directory_w,
                                    sizeof(system_directory_w) / sizeof(system_directory_w[0]));
    if (!len || len >= sizeof(system_directory_w) / sizeof(system_directory_w[0]) ||
        WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, system_directory_w, -1,
                            system_directory, sizeof(system_directory), NULL, NULL) <= 0) {
        return false;
    }
    int n = snprintf(tar_exe, sizeof(tar_exe), "%s\\tar.exe", system_directory);
    if (n < 0 || (size_t)n >= sizeof(tar_exe) ||
        !package_builder_developer_log_path(log_path, sizeof(log_path))) return false;
    const char *argv[] = {
        tar_exe, "-xf", session->archive_path, "-C", session->staging_path,
        NULL
    };
    NkProcessHandle process;
    if (!nk_platform_spawn_tool(tar_exe, argv, NULL, NULL, log_path, &process)) return false;
    while (process.is_active && nk_platform_is_process_running(&process)) {
        if (bootstrap_cancel_requested(session)) {
            nk_platform_terminate_process(&process);
            break;
        }
        (void)nk_platform_wait_process(&process, 250);
    }
    int exit_code = nk_platform_wait_process(&process, 10000);
    nk_platform_close_process(&process);
    return exit_code == 0 && !bootstrap_cancel_requested(session);
}

static DWORD WINAPI bootstrap_python_thread(void *context) {
    PackageBootstrapSession *session = (PackageBootstrapSession *)context;
    char download_dir[NK_MAX_PATH];
    char item_dir[NK_MAX_PATH];
    char final_python_dir[NK_MAX_PATH];
    char staged_python[NK_MAX_PATH];
    char code[48] = "";
    char message[512] = "";
    int n;
    bool succeeded = false;
    memset(final_python_dir, 0, sizeof(final_python_dir));
    memset(staged_python, 0, sizeof(staged_python));
    if (bootstrap_cancel_requested(session)) {
        snprintf(code, sizeof(code), "INSTALL_CANCELLED");
        snprintf(message, sizeof(message), "The download was canceled before it started.");
        goto finished;
    }
    /* The root first, so a failure names it and not the folder for the download inside it. */
    if (!prereq_make_folder(download_dir, sizeof(download_dir), session->prerequisites_root, NULL,
                            "make a folder for the build tools", code, sizeof(code), message,
                            sizeof(message)) ||
        !prereq_make_folder(download_dir, sizeof(download_dir), session->prerequisites_root,
                            "downloads", "make a folder for the download", code, sizeof(code),
                            message, sizeof(message)) ||
        !prereq_make_folder(item_dir, sizeof(item_dir), download_dir, session->item.id,
                            "make a folder for the download", code, sizeof(code), message,
                            sizeof(message))) {
        goto finished;
    }
    n = snprintf(session->archive_path, sizeof(session->archive_path), "%s\\%s",
                 item_dir, session->item.filename);
    if (n < 0 || (size_t)n >= sizeof(session->archive_path)) {
        snprintf(code, sizeof(code), "PATH_TOO_LONG");
        snprintf(message, sizeof(message), "The app-data path is too long for the CPython archive.");
        goto finished;
    }
    n = snprintf(session->staging_path, sizeof(session->staging_path), "%s\\python.pending",
                 session->prerequisites_root);
    if (n < 0 || (size_t)n >= sizeof(session->staging_path)) {
        snprintf(code, sizeof(code), "PATH_TOO_LONG");
        snprintf(message, sizeof(message), "The app-data path is too long for CPython staging.");
        goto finished;
    }
    n = snprintf(final_python_dir, sizeof(final_python_dir), "%s\\python",
                 session->prerequisites_root);
    if (n < 0 || (size_t)n >= sizeof(final_python_dir)) {
        snprintf(code, sizeof(code), "PATH_TOO_LONG");
        snprintf(message, sizeof(message), "The app-data path is too long for the CPython install.");
        goto finished;
    }
    if (!bootstrap_remove_tree(session->staging_path) || !nk_platform_mkdir_p(session->staging_path)) {
        snprintf(code, sizeof(code), "DISK_WRITE_FAILED");
        snprintf(message, sizeof(message), "The CPython staging folder could not be prepared. Close files in app data and retry.");
        goto finished;
    }
    char verify_code[48];
    char verify_message[512];
    /* The session's cancel ends the request itself, so a download that has stalled does not
       keep Cancel, or the launcher's closing, waiting for WinHTTP's own limits. */
    PackageHttpOptions download_options = {NULL, session->http_cancel};
    if (!package_builder_download_verified(&session->item, session->archive_path,
            NULL, &download_options, bootstrap_report_progress, session,
            verify_code, sizeof(verify_code), verify_message, sizeof(verify_message))) {
        if (bootstrap_cancel_requested(session)) {
            /* The cancel ended it, whatever the request said as it ended. */
            snprintf(code, sizeof(code), "INSTALL_CANCELLED");
            snprintf(message, sizeof(message), "%s", k_download_cancelled);
            goto finished;
        }
        snprintf(code, sizeof(code), "%s", verify_code[0] ? verify_code : "OFFLINE_OR_NETWORK_ERROR");
        snprintf(message, sizeof(message), "%s", verify_message[0] ? verify_message :
                 "The CPython download did not pass verification. Check the connection and retry.");
        goto finished;
    }
    if (bootstrap_cancel_requested(session)) {
        snprintf(code, sizeof(code), "INSTALL_CANCELLED");
        snprintf(message, sizeof(message), "The download was canceled. Temporary extraction data was discarded.");
        goto finished;
    }
    if (!bootstrap_expand_python(session)) {
        if (bootstrap_cancel_requested(session)) {
            snprintf(code, sizeof(code), "INSTALL_CANCELLED");
            snprintf(message, sizeof(message), "The CPython extraction was canceled and its staging folder was removed.");
        } else {
            snprintf(code, sizeof(code), "PYTHON_ARCHIVE_EXTRACT_FAILED");
            snprintf(message, sizeof(message), "Windows couldn't unpack the downloaded Python. Check that Nakagawa can write to its data folder, then try again.");
        }
        goto finished;
    }
    n = snprintf(staged_python, sizeof(staged_python), "%s\\python.exe", session->staging_path);
    if (n < 0 || (size_t)n >= sizeof(staged_python) || !nk_platform_file_exists(staged_python)) {
        snprintf(code, sizeof(code), "PYTHON_ARCHIVE_INVALID");
        snprintf(message, sizeof(message), "The downloaded Python is incomplete. Download the build tools again.");
        goto finished;
    }
    if (!package_builder_replace_tree(session->staging_path, final_python_dir)) {
        snprintf(code, sizeof(code), "DISK_WRITE_FAILED");
        snprintf(message, sizeof(message), "Nakagawa couldn't install the downloaded Python. Check that it can write to its data folder, then try again.");
        goto finished;
    }
    succeeded = true;
finished:
    if (!succeeded && session->staging_path[0]) (void)bootstrap_remove_tree(session->staging_path);
    snprintf(session->error_code, sizeof(session->error_code), "%s", code);
    snprintf(session->error_message, sizeof(session->error_message), "%s", message);
    session->succeeded = succeeded;
    InterlockedExchange((volatile LONG *)&session->done, 1);
    return 0;
}
#else
static bool bootstrap_path_is_link(const char *path) {
    char byte;
    return readlink(path, &byte, 1) > 0;
}

static bool bootstrap_remove_tree(const char *path) {
    /* Act first, then classify the failure: no stat precedes the removal.
     * unlink() removes a file or symlink as itself and fails on a directory
     * (EISDIR on Linux, EPERM on BSD/macOS). */
    if (unlink(path) == 0 || errno == ENOENT) return true;
    if (errno != EISDIR && errno != EPERM) return false;
    /* O_NOFOLLOW refuses a symlink swapped in for the directory. */
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (fd < 0) return errno == ENOENT;
    DIR *dir = fdopendir(fd);
    if (!dir) {
        close(fd);
        return false;
    }
    struct dirent *ent;
    bool ok = true;
    while ((ent = readdir(dir)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        char child[NK_MAX_PATH];
        int n = snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
        if (n < 0 || (size_t)n >= sizeof(child) || !bootstrap_remove_tree(child)) {
            ok = false;
            break;
        }
    }
    closedir(dir);
    if (!ok) return false;
    return rmdir(path) == 0 || errno == ENOENT;
}
#endif

bool package_builder_replace_tree(const char *staged_dir, const char *final_dir) {
    char old_dir[NK_MAX_PATH + 8];
    if (!staged_dir || !staged_dir[0] || !final_dir || !final_dir[0]) return false;
    int written = snprintf(old_dir, sizeof(old_dir), "%s.old", final_dir);
    if (written < 0 || (size_t)written >= sizeof(old_dir)) return false;
    if (nk_platform_path_missing(final_dir) && !nk_platform_path_missing(old_dir)) {
        /* The only whole tree there is: when it can't go back, it stays where it is. */
        if (nk_rename_wait_utf8(old_dir, final_dir) != 0) return false;
    }
    if (!bootstrap_remove_tree(old_dir)) return false;
    const bool replaces = !nk_platform_path_missing(final_dir);
    if (replaces && nk_rename_wait_utf8(final_dir, old_dir) != 0) return false;
    if (nk_rename_wait_utf8(staged_dir, final_dir) != 0) {
        if (replaces) (void)nk_rename_wait_utf8(old_dir, final_dir);
        return false;
    }
    /* What can't be removed now goes with the next replacement. */
    (void)bootstrap_remove_tree(old_dir);
    return true;
}

/* A build in another process (#4456): nk_cli.py build-package holds
   <data>/locks/build-package-<DISC>.lock while it builds (flock on POSIX, a lock on
   byte 0 on Windows: the same locks nk_platform_file_lock_acquire takes). */
typedef enum {
    PACKAGE_LOCK_SCAN_CLEAR = 0,
    PACKAGE_LOCK_SCAN_LIST_FAILED,   /* the locks folder could not be listed to the end */
    PACKAGE_LOCK_SCAN_OPEN_FAILED,   /* a build lock could not be opened and tested */
    PACKAGE_LOCK_SCAN_NOT_EXAMINED   /* a build lock is a link, or its details cannot be read */
} PackageBuildLockProblem;

typedef struct {
    char locks_dir[NK_MAX_PATH];
    bool held;
    PackageBuildLockProblem problem; /* the first one; a held lock still wins */
    bool problem_is_file;            /* problem_path is the lock itself, not its folder */
    char problem_path[NK_MAX_PATH];
    char disc_id[16];
} PackageBuildLockScan;

#ifdef NK_PLAYER_UI_REGRESSION_TEST
static void (*s_lock_probe_hook)(const char *lock_path, void *ctx);
static void *s_lock_probe_hook_ctx;

void package_builder_test_set_lock_probe_hook(void (*hook)(const char *lock_path, void *ctx),
                                              void *ctx) {
    s_lock_probe_hook = hook;
    s_lock_probe_hook_ctx = ctx;
}
#endif

/* Every spelling the building side can lock through: on case-insensitive storage (Windows,
   and macOS by default) Python's open of build-package-<DISC>.lock reaches a file stored as
   BUILD-PACKAGE-<DISC>.LOCK, so the name is compared without case on every host. */
static bool package_build_lock_name(const char *name, size_t *id_start, size_t *id_len) {
    static const char prefix[] = "build-package-";
    static const char suffix[] = ".lock";
    const size_t pre = sizeof(prefix) - 1u;
    const size_t suf = sizeof(suffix) - 1u;
    size_t len = strlen(name);
    if (len <= pre + suf) return false;
    for (size_t i = 0; i < pre + suf; i++) {
        char want = i < pre ? prefix[i] : suffix[i - pre];
        char ch = i < pre ? name[i] : name[len - suf + (i - pre)];
        if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
        if (ch != want) return false;
    }
    *id_start = pre;
    *id_len = len - pre - suf;
    return true;
}

static void package_build_lock_problem(PackageBuildLockScan *scan,
                                       PackageBuildLockProblem problem, const char *path,
                                       bool is_file) {
    if (scan->problem != PACKAGE_LOCK_SCAN_CLEAR) return;
    scan->problem = problem;
    scan->problem_is_file = is_file;
    snprintf(scan->problem_path, sizeof(scan->problem_path), "%s", path);
}

/* If the lock's path won't fit in Details, name its folder instead. */
static void package_build_lock_card(const PackageBuildLockScan *scan, char *out, size_t size,
                                    char *details, size_t details_size) {
    const char *file_text;
    const char *folder_text;
    /* One step each (#5056), one that works for every cause of its case. */
    if (scan->problem == PACKAGE_LOCK_SCAN_LIST_FAILED) {
        file_text = folder_text =
            "Nakagawa couldn't read the list of build locks, so no files were removed. Check "
            "that you can open this folder, then try again.";
    } else if (scan->problem == PACKAGE_LOCK_SCAN_NOT_EXAMINED) {
        /* A link, or a locks folder that can be listed but not searched: the scan cannot
           tell which. Deleting the lock clears a link, but no file can be deleted from a
           folder the account cannot search, so the folder check comes first. */
        file_text =
            "Nakagawa couldn't check a build lock, so no files were removed. Check that you "
            "can open its folder. Then, if no build is running, delete this lock file and try "
            "again.";
        folder_text =
            "Nakagawa couldn't check a build lock in this folder, so no files were removed. "
            "Check that you can open this folder. Then, if no build is running, delete the "
            "build-package lock files in it and try again.";
    } else {
        file_text =
            "Nakagawa couldn't check a build lock, so no files were removed. If no build is "
            "running, delete this lock file, then try again.";
        folder_text =
            "Nakagawa couldn't check a build lock in this folder, so no files were removed. If "
            "no build is running, delete the build-package lock files in it, then try again.";
    }
    bool name_file = scan->problem_is_file && details && strlen(scan->problem_path) < details_size;
    snprintf(out, size, "%s", name_file ? file_text : folder_text);
    if (details && details_size)
        snprintf(details, details_size, "%s",
                 name_file || !scan->problem_is_file ? scan->problem_path : scan->locks_dir);
}

/* A build lock whose entry the listing would not open: a link (Python's open follows it,
   and probing through it could create or lock a file elsewhere), or an entry whose details
   cannot be read (a locks folder that can be listed but not searched). It may be held, so
   the check fails; never guess that nobody holds it. */
static bool package_build_lock_skipped(const char *name, void *ctx) {
    PackageBuildLockScan *scan = (PackageBuildLockScan *)ctx;
    size_t id_start;
    size_t id_len;
    if (!package_build_lock_name(name, &id_start, &id_len)) return true;
    char path[NK_MAX_PATH];
    int n = snprintf(path, sizeof(path), "%s%c%s", scan->locks_dir,
                     nk_platform_path_separator(), name);
    bool fits = n >= 0 && (size_t)n < sizeof(path);
    package_build_lock_problem(scan, PACKAGE_LOCK_SCAN_NOT_EXAMINED,
                               fits ? path : scan->locks_dir, fits);
    return true;
}

static bool package_build_lock_visit(const char *name, bool is_dir, void *ctx) {
    PackageBuildLockScan *scan = (PackageBuildLockScan *)ctx;
    size_t id_start;
    size_t id_len;
    /* A folder of that name cannot be opened as a lock file, by Python either. */
    if (is_dir || !package_build_lock_name(name, &id_start, &id_len)) return true;
    char path[NK_MAX_PATH];
    int n = snprintf(path, sizeof(path), "%s%c%s", scan->locks_dir,
                     nk_platform_path_separator(), name);
    if (n < 0 || (size_t)n >= sizeof(path)) {
        package_build_lock_problem(scan, PACKAGE_LOCK_SCAN_OPEN_FAILED, scan->locks_dir, false);
        return true;
    }
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    if (s_lock_probe_hook) s_lock_probe_hook(path, s_lock_probe_hook_ctx);
#endif
    /* Open existing only: the probe never makes a lock file. */
    NkFileLockFailure failure;
    if (nk_platform_file_lock_probe_existing(path, &failure)) {
        /* Nobody holds it: a finished or crashed build left the file, and the OS
           released its lock with its process. */
        return true;
    }
    if (failure != NK_FILE_LOCK_HELD) {
        /* It cannot be opened or tested, so it may still be held by a build: the check
           fails, and the scan goes on in case another lock is held. That includes a name
           listed above and gone now: a POSIX build keeps its lock on a file unlinked under
           it, so a missing name proves nothing. The next try no longer lists it. */
        package_build_lock_problem(scan, PACKAGE_LOCK_SCAN_OPEN_FAILED, path, true);
        return true;
    }
    scan->held = true;
    bool plain = id_len < sizeof(scan->disc_id);
    for (size_t i = 0; plain && i < id_len; i++) {
        char ch = name[id_start + i];
        if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
        plain = (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9');
        scan->disc_id[i] = ch;
    }
    scan->disc_id[plain ? id_len : 0] = '\0';
    return false;
}

static PackageBuildLockScan package_build_scan_locks(const char *data_root) {
    PackageBuildLockScan scan = {0};
    int n = snprintf(scan.locks_dir, sizeof(scan.locks_dir), "%s%clocks", data_root,
                     nk_platform_path_separator());
    if (n < 0 || (size_t)n >= sizeof(scan.locks_dir)) {
        package_build_lock_problem(&scan, PACKAGE_LOCK_SCAN_LIST_FAILED, data_root, false);
    } else if (!nk_platform_list_dir_report_skipped(scan.locks_dir, package_build_lock_visit,
                                                   package_build_lock_skipped, &scan) &&
               !scan.held && !nk_platform_path_missing(scan.locks_dir)) {
        /* An incomplete listing may miss a held lock. No folder means no build has run. */
        package_build_lock_problem(&scan, PACKAGE_LOCK_SCAN_LIST_FAILED, scan.locks_dir, false);
    }
    return scan;
}

/* ---- The packed tools of the Windows ZIP (#4266) ------------------------- */

#define UNPACK_LOCK "unpack-tools.lock"
#define UNPACK_LIST_HEAD "nakagawa-unpack-list 1 "
#define UNPACK_LIST_MAX_BYTES (8u * 1024u * 1024u)
/* The digits of the list's SHA-256 that name its folder: few, since they lengthen every path. */
#define UNPACK_NAME_DIGITS 12u
/* Files are put on the disk this many at a time, side by side: one after the other each waits
   for the drive. They stay open until then, so it is far below the 512 streams of the Windows C
   library and the 256 descriptors a macOS program starts with. */
#define UNPACK_SYNC_FILES 64u
#define UNPACK_SYNC_THREADS 8u
/* What a file takes on the drive beyond its size, at most: the rest of its last cluster. */
#define UNPACK_CLUSTER_BYTES 4096u

static const char k_unpack_action[] = "unpack the build tools";
static const char *const k_unpack_archives[] = {"source.zip", "prereqs/build-tools.zip"};

typedef struct {
    const char *path;   /* "source/..." or "prereqs/...", in the list's text */
    char *sha256;       /* 64 lowercase hex digits, there too */
    uint64_t size;
    bool written;
} UnpackFile;

/* A folder of the unpacked tree: the first `length` bytes of a file's path. */
typedef struct {
    size_t file;
    size_t length;
} UnpackFolder;

typedef struct {
    char *text;
    UnpackFile *files;              /* in ascending order of their paths */
    size_t count;
    UnpackFolder *folders;          /* each once, before the ones in it */
    size_t folder_count;
    uint64_t total_bytes;
    char identity[4][65];
    char name[UNPACK_NAME_DIGITS + 1u];
    char package_root[NK_MAX_PATH]; /* the folder that holds bin/, source/ and prereqs/ */
} UnpackList;

/* The folder that holds bin/, source/ and prereqs/: the bundle's parent. */
static bool unpack_package_root(const char *install_root, char *out, size_t out_size) {
    if (!package_builder_bundled_prerequisites_root(install_root, out, out_size)) return false;
    size_t len = strlen(out);
    while (len && out[len - 1u] != '/' && out[len - 1u] != '\\') len--;
    out[len ? len - 1u : 0u] = '\0';
    return len > 1u;
}

static void unpack_list_free(UnpackList *list) {
    free(list->text);
    free(list->files);
    free(list->folders);
    memset(list, 0, sizeof(*list));
}

bool package_builder_tools_packed(const char *install_root) {
    char prereqs[NK_MAX_PATH];
    return package_builder_bundled_prerequisites_root(install_root, prereqs, sizeof(prereqs)) &&
           bundle_is_packed(prereqs);
}

/* 64 lowercase hex digits and `end` after them. */
static bool unpack_digest(const char *text, char end) {
    for (size_t i = 0; i < 64u; i++) {
        if (!((text[i] >= '0' && text[i] <= '9') || (text[i] >= 'a' && text[i] <= 'f'))) return false;
    }
    return text[64] == end;
}

static bool unpack_add_folders(UnpackList *list, size_t file) {
    const char *path = list->files[file].path;
    const char *before = file ? list->files[file - 1u].path : "";
    size_t same = 0;
    while (path[same] && path[same] == before[same]) same++;
    for (size_t i = same; path[i]; i++) {
        if (path[i] != '/') continue;
        if ((list->folder_count & 63u) == 0u) {
            UnpackFolder *more = (UnpackFolder *)realloc(
                list->folders, (list->folder_count + 64u) * sizeof(*more));
            if (!more) return false;
            list->folders = more;
        }
        list->folders[list->folder_count].file = file;
        list->folders[list->folder_count++].length = i;
    }
    return true;
}

/* The rows of the list: "<sha256> <size> <path>", in ascending order. NULL, or the detail of the
   refusal. */
static const char *unpack_list_rows(UnpackList *list, char *text, size_t lines) {
    list->files = (UnpackFile *)calloc(lines, sizeof(*list->files));
    if (!list->files) return "there is not enough memory for the unpack list";
    while (*text) {
        char *end = strchr(text, '\n');
        char *stop = NULL;
        if (!end || end - text < 68 || !unpack_digest(text, ' ') ||
            !isdigit((unsigned char)text[65])) return "a line of the unpack list is malformed";
        *end = '\0';
        UnpackFile *file = &list->files[list->count];
        errno = 0;
        file->size = strtoull(text + 65, &stop, 10);
        file->sha256 = text;
        file->path = stop + 1;
        text[64] = '\0';
        if (errno != 0 || *stop != ' ' || !relative_path_plain(file->path) ||
            (strncmp(file->path, "source/", 7) != 0 && strncmp(file->path, "prereqs/", 8) != 0) ||
            (list->count && strcmp(list->files[list->count - 1u].path, file->path) >= 0) ||
            file->size > UINT64_MAX - list->total_bytes) {
            return "a line of the unpack list is malformed";
        }
        list->total_bytes += file->size;
        if (!unpack_add_folders(list, list->count++)) {
            return "there is not enough memory for the unpack list";
        }
        text = end + 1;
    }
    return list->count ? NULL : "the unpack list names no file";
}

static bool unpack_list_load(const char *install_root, UnpackList *list, char *error,
                             size_t error_size) {
    char path[NK_MAX_PATH];
    unsigned char *contents = NULL;
    size_t size = 0;
    memset(list, 0, sizeof(*list));
    if (!unpack_package_root(install_root, list->package_root, sizeof(list->package_root)) ||
        !bundle_join(path, sizeof(path), list->package_root, "prereqs/" UNPACK_LIST) ||
        nk_read_file_bounded(path, UNPACK_LIST_MAX_BYTES, &contents, &size) != NK_READ_FILE_OK) {
        (void)bundle_invalid(error, error_size, "the unpack list could not be read", UNPACK_LIST);
        return false;
    }
    list->text = (char *)contents;
    NkSha256 hash;
    uint8_t digest[32];
    nk_sha256_init(&hash);
    nk_sha256_update(&hash, contents, size);
    nk_sha256_finish(&hash, digest);
    for (size_t i = 0; i < UNPACK_NAME_DIGITS; i++) {
        list->name[i] = "0123456789abcdef"[(digest[i / 2u] >> (i % 2u ? 0 : 4)) & 15u];
    }
    const size_t head = sizeof(UNPACK_LIST_HEAD) - 1u;
    const char *detail = "the unpack list is damaged";
    if (strlen(list->text) == size && size > head + 4u * 65u &&
        memcmp(list->text, UNPACK_LIST_HEAD, head) == 0) {
        size_t lines = 0;
        bool whole = true;
        for (size_t i = 0; i < 4u; i++) {
            const char *part = list->text + head + i * 65u;
            whole = whole && unpack_digest(part, i < 3u ? ' ' : '\n');
            memcpy(list->identity[i], part, 64u);
        }
        for (const char *at = list->text; (at = strchr(at, '\n')) != NULL; at++) lines++;
        if (whole) detail = unpack_list_rows(list, list->text + head + 4u * 65u, lines);
    }
    if (!detail) return true;
    (void)bundle_invalid(error, error_size, detail, UNPACK_LIST);
    unpack_list_free(list);
    return false;
}

bool package_builder_packed_build_identity(const char *install_root, char out[4][65]) {
    UnpackList list;
    if (!package_builder_tools_packed(install_root) || !unpack_list_load(install_root, &list, NULL, 0u)) {
        return false;
    }
    memcpy(out, list.identity, sizeof(list.identity));
    unpack_list_free(&list);
    return true;
}

/* <data_root>/tools/<name><suffix> */
static bool unpack_folder(char *out, size_t out_size, const char *data_root, const char *name,
                          const char *suffix) {
    char sep = nk_platform_path_separator();
    int n = snprintf(out, out_size, "%s%ctools%c%s%s", data_root, sep, sep, name, suffix);
    return n > 0 && (size_t)n < out_size;
}

/* The compiler's part of the tools, which a problem report does without. */
#define UNPACK_COMPILER "prereqs/msys64/"

/* Whether the unpacked folder has every file with its size, or with `report` every one that a problem
   report uses. When a file is not there, *gone names it. */
static bool unpack_whole(const char *folder, const UnpackList *list, bool report, const char **gone) {
    char path[NK_MAX_PATH];
    if (!nk_platform_dir_exists(folder)) return false;
    for (size_t i = 0; i < list->count; i++) {
        const UnpackFile *file = &list->files[i];
        if (report && strncmp(file->path, UNPACK_COMPILER, sizeof(UNPACK_COMPILER) - 1u) == 0) continue;
        int64_t size = bundle_join(path, sizeof(path), folder, file->path)
            ? nk_platform_get_file_size(path) : -1;
        /* On Windows a folder reports size 0, so only an empty file needs the type check. */
        if (size < 0 || (uint64_t)size != file->size ||
            (size == 0 && !nk_platform_file_exists(path))) {
            if (gone) *gone = file->path;
            return false;
        }
    }
    return true;
}

PackageUnpackState package_builder_tools_root(const char *install_root, const char *data_root,
                                              char *out_root, size_t out_size,
                                              char *error, size_t error_size) {
    char folder[NK_MAX_PATH];
    UnpackList list;
    if (error && error_size) error[0] = '\0';
    if (out_root && out_size) out_root[0] = '\0';
    if (!package_builder_tools_packed(install_root)) {
        if (install_root) safe_str_copy(out_root, out_size, install_root);
        return PACKAGE_UNPACK_NONE;
    }
    if (!unpack_list_load(install_root, &list, error, error_size)) return PACKAGE_UNPACK_INVALID;
    PackageUnpackState state = PACKAGE_UNPACK_NEEDED;
    const char *gone = NULL;
    if (data_root && data_root[0] && unpack_folder(folder, sizeof(folder), data_root, list.name, "") &&
        unpack_whole(folder, &list, false, &gone) &&
        bundle_join(out_root, out_size, folder, "source")) {
        state = PACKAGE_UNPACK_READY;
    }
    /* Not the release's fault, so not with its advice: the next build unpacks them again. */
    if (gone && error && error_size) {
        char path[NK_MAX_PATH];
        snprintf(error, error_size, "A file of the unpacked build tools is gone: %s",
                 bundle_join(path, sizeof(path), folder, gone) ? path : gone);
    }
    unpack_list_free(&list);
    return state;
}

bool package_builder_report_root(const char *install_root, const char *data_root, char *out_root,
                                 size_t out_size) {
    char folder[NK_MAX_PATH];
    UnpackList list;
    if (!out_root || !out_size) return false;
    out_root[0] = '\0';
    if (!package_builder_tools_packed(install_root)) {
        if (install_root) safe_str_copy(out_root, out_size, install_root);
        return true;
    }
    if (!unpack_list_load(install_root, &list, NULL, 0u)) return false;
    const bool there = data_root && data_root[0] &&
                       unpack_folder(folder, sizeof(folder), data_root, list.name, "") &&
                       unpack_whole(folder, &list, true, NULL) &&
                       bundle_join(out_root, out_size, folder, "source");
    if (!there) out_root[0] = '\0';
    unpack_list_free(&list);
    return there;
}

typedef struct {
    UnpackList *list;
    PackageUnpackProgress progress;
    void *context;
    char part[NK_MAX_PATH];              /* the folder written to, <name>.part */
    FILE *unsynced[UNPACK_SYNC_FILES];   /* files written, open until they are on the disk */
    size_t unsynced_count;
    size_t first_folder;                 /* of the folders being put on the disk */
    int sync_errors[UNPACK_SYNC_FILES];  /* by slot, as sync_failed */
    bool sync_failed[UNPACK_SYNC_FILES];
    uint64_t done_bytes;
    PackageUnpackResult result;
    char *code;
    size_t code_size;
    char *message;
    size_t message_size;
} UnpackJob;

static bool unpack_fail(UnpackJob *job, int os_error) {
    job->result = PACKAGE_UNPACK_FAILED;
    prereq_storage_failure(os_error, k_unpack_action, "DISK_WRITE_FAILED", job->code,
                           job->code_size, job->message, job->message_size);
    return false;
}

/* A failure found without a system call: errno's name for it, in the host's own code. */
static bool unpack_fail_errno(UnpackJob *job, int error) {
    nk_platform_clear_stream_error();
    errno = error;
    return unpack_fail(job, nk_platform_last_stream_error());
}

static bool unpack_fail_package(UnpackJob *job, const char *detail, const char *subject) {
    job->result = PACKAGE_UNPACK_FAILED;
    if (job->code && job->code_size) snprintf(job->code, job->code_size, "PREREQUISITE_BUNDLE_INVALID");
    (void)bundle_invalid(job->message, job->message_size, detail, subject);
    return false;
}

static bool unpack_go_on(UnpackJob *job) {
    if (!job->progress || job->progress(job->context, job->done_bytes, job->list->total_bytes)) return true;
    job->result = PACKAGE_UNPACK_STOPPED;
    return false;
}

/* Puts a written file on the disk, then closes it. It is not closed before: a virus scanner can
   hold a closed file without sharing it for writing, and it could not be opened again. */
static void unpack_sync_file(void *ctx, size_t slot) {
    UnpackJob *job = (UnpackJob *)ctx;
    FILE *file = job->unsynced[slot];
    nk_platform_clear_stream_error();
    bool synced = package_builder_unpack_flush(file);
    if (!synced) {
        /* Windows gives the reason of a refused flush as its own last error, never in errno. */
        const int error = nk_platform_last_stream_error();
        job->sync_errors[slot] = error ? error : nk_platform_last_os_error();
    }
    if (fclose(file) != 0 && synced) {
        job->sync_errors[slot] = nk_platform_last_stream_error();
        synced = false;
    }
    job->sync_failed[slot] = !synced;
}

static bool unpack_sync(UnpackJob *job, size_t count, void (*sync)(void *ctx, size_t slot)) {
    (void)nk_platform_run_slots(count, UNPACK_SYNC_THREADS, sync, job);
    for (size_t i = 0; i < count; i++) {
        if (job->sync_failed[i]) return unpack_fail(job, job->sync_errors[i]);
    }
    return true;
}

static bool unpack_sync_files(UnpackJob *job) {
    const size_t count = job->unsynced_count;
    job->unsynced_count = 0;
    return unpack_sync(job, count, unpack_sync_file);
}

/* What a stop or a failure left open. Windows removes no file that is. */
static void unpack_close_files(UnpackJob *job) {
    while (job->unsynced_count > 0u) (void)fclose(job->unsynced[--job->unsynced_count]);
}

/* Whether these are the bytes the list names. */
static bool unpack_listed(const UnpackFile *file, const unsigned char *data, size_t size) {
    char text[65];
    NkSha256 hash;
    uint8_t digest[32];
    if (size != file->size) return false;
    nk_sha256_init(&hash);
    nk_sha256_update(&hash, data, size);
    nk_sha256_finish(&hash, digest);
    for (size_t i = 0; i < sizeof(digest); i++) snprintf(text + i * 2u, 3u, "%02x", digest[i]);
    return strcmp(text, file->sha256) == 0;
}

/* A listed file's bytes, wherever they were read: they go to the disk only when they are the
   ones the list names. */
static bool unpack_put(UnpackJob *job, UnpackFile *file, const unsigned char *data, size_t size) {
    char path[NK_MAX_PATH];
    if (size != file->size) return unpack_fail_package(job, "a file has the wrong size", file->path);
    if (!unpack_listed(file, data, size)) {
        return unpack_fail_package(job, "a file is not the one the release holds", file->path);
    }
    if (!bundle_join(path, sizeof(path), job->part, file->path) ||
        nk_platform_path_exceeds_limit(path, false)) {
        job->result = PACKAGE_UNPACK_FAILED;
        prereq_path_too_long(job->code, job->code_size, job->message, job->message_size);
        return false;
    }
    nk_platform_clear_stream_error();
    FILE *out = nk_fopen_utf8(path, "wb");
    /* Flushed here, so a full disk is found at the file it stops. */
    if (!out || fwrite(data, 1u, size, out) != size || fflush(out) != 0) {
        const int error = nk_platform_last_stream_error();
        if (out) (void)fclose(out);
        return unpack_fail(job, error);
    }
    file->written = true;
    job->done_bytes += size;
    job->unsynced[job->unsynced_count++] = out;
    if (job->unsynced_count == UNPACK_SYNC_FILES && !unpack_sync_files(job)) return false;
    return unpack_go_on(job);
}

static int unpack_compare(const void *key, const void *entry) {
    return strcmp((const char *)key, ((const UnpackFile *)entry)->path);
}

static bool unpack_archive(UnpackJob *job, const char *name) {
    char path[NK_MAX_PATH];
    NkZipReadOptions options = {NK_ZIP_READ_MAX_ENTRIES, job->list->total_bytes, true, false};
    NkZipReader *reader = NULL;
    NkZipError error;
    if (!bundle_join(path, sizeof(path), job->list->package_root, name) ||
        nk_zip_reader_open_file_with(&reader, path, &options, &error) != NK_ZIP_OK) {
        return unpack_fail_package(job, "an archive could not be opened", name);
    }
    bool ok = true;
    for (size_t i = 0; ok && i < nk_zip_reader_count(reader); i++) {
        NkZipEntryInfo entry;
        ok = nk_zip_reader_entry(reader, i, &entry);
        UnpackFile *file = ok ? (UnpackFile *)bsearch(entry.name, job->list->files, job->list->count,
                                                      sizeof(UnpackFile), unpack_compare) : NULL;
        if (!file || file->written) {
            ok = unpack_fail_package(job, "an archive holds a file the unpack list does not name", name);
            break;
        }
        unsigned char *data = (unsigned char *)malloc((size_t)entry.size + 1u);
        if (!data) {
            ok = unpack_fail_errno(job, ENOMEM);
        } else if (nk_zip_reader_read(reader, i, data, entry.size, &error) != NK_ZIP_OK) {
            ok = unpack_fail_package(job, "an archive is damaged", name);
        } else {
            ok = unpack_put(job, file, data, entry.size);
        }
        free(data);
    }
    nk_zip_reader_close(reader);
    return ok;
}

/* One of the player's fonts, its music or its disc list, which the ZIP holds once, in bin/assets.
   A ZIP extracted over an older release finds that one's copy in source/assets: the list decides. */
static bool unpack_from_bin(const UnpackJob *job, const UnpackFile *file, const char *own, char *out,
                            size_t out_size) {
    static const char assets[] = "source/assets/";
    char relative[NK_MAX_PATH];
    unsigned char *data = NULL;
    size_t size = 0;
    if (strncmp(file->path, assets, sizeof(assets) - 1u) != 0) return false;
    int n = snprintf(relative, sizeof(relative), "bin/assets/%s", file->path + sizeof(assets) - 1u);
    if (n < 0 || (size_t)n >= sizeof(relative) ||
        !bundle_join(out, out_size, job->list->package_root, relative) ||
        !nk_platform_file_exists(out)) return false;
    bool listed = file->size < SIZE_MAX &&
                  nk_read_file_bounded(own, (size_t)file->size + 1u, &data, &size) == NK_READ_FILE_OK &&
                  unpack_listed(file, data, size);
    free(data);
    return !listed;
}

/* The files the ZIP holds outside its archives: the licence texts, the pages a reader can open and
   what the library reads itself. */
static bool unpack_copy(UnpackJob *job, UnpackFile *file) {
    char own[NK_MAX_PATH];
    char bin[NK_MAX_PATH];
    unsigned char *data = NULL;
    size_t size = 0;
    if (!bundle_join(own, sizeof(own), job->list->package_root, file->path)) {
        return unpack_fail_package(job, "a file path is too long", file->path);
    }
    const char *path = unpack_from_bin(job, file, own, bin, sizeof(bin)) ? bin : own;
    NkReadFileStatus status = file->size < SIZE_MAX
        ? nk_read_file_bounded(path, (size_t)file->size + 1u, &data, &size) : NK_READ_FILE_TOO_LARGE;
    if (status == NK_READ_FILE_OUT_OF_MEMORY) return unpack_fail_errno(job, ENOMEM);
    if (status == NK_READ_FILE_OPEN_FAILED || status == NK_READ_FILE_READ_FAILED) {
        return unpack_fail_package(job, "a file is missing or cannot be read", file->path);
    }
    if (status != NK_READ_FILE_OK) return unpack_fail_package(job, "a file has the wrong size", file->path);
    bool ok = unpack_put(job, file, data, size);
    free(data);
    return ok;
}

static bool unpack_folder_path(const UnpackJob *job, size_t index, char *out, size_t out_size) {
    const UnpackFolder *folder = &job->list->folders[index];
    char relative[NK_MAX_PATH];
    if (folder->length >= sizeof(relative)) return false;
    memcpy(relative, job->list->files[folder->file].path, folder->length);
    relative[folder->length] = '\0';
    return bundle_join(out, out_size, job->part, relative);
}

static void unpack_sync_folder(void *ctx, size_t slot) {
    UnpackJob *job = (UnpackJob *)ctx;
    char path[NK_MAX_PATH];
    job->sync_failed[slot] = !unpack_folder_path(job, job->first_folder + slot, path, sizeof(path)) ||
                             !nk_platform_sync_dir(path);
    if (job->sync_failed[slot]) job->sync_errors[slot] = nk_platform_last_os_error();
}

/* Every file of the list into the .part folder, checked and on the disk. */
static bool unpack_tree(UnpackJob *job) {
    char path[NK_MAX_PATH];
    if (!nk_platform_mkdir_p(job->part)) return unpack_fail(job, nk_platform_last_os_error());
    for (size_t i = 0; i < job->list->folder_count; i++) {
        if (!unpack_folder_path(job, i, path, sizeof(path)) || nk_platform_path_exceeds_limit(path, true)) {
            job->result = PACKAGE_UNPACK_FAILED;
            prereq_path_too_long(job->code, job->code_size, job->message, job->message_size);
            return false;
        }
        if (!nk_platform_mkdir_p(path)) return unpack_fail(job, nk_platform_last_os_error());
    }
    for (size_t i = 0; i < sizeof(k_unpack_archives) / sizeof(k_unpack_archives[0]); i++) {
        if (!unpack_archive(job, k_unpack_archives[i])) return false;
    }
    for (size_t i = 0; i < job->list->count; i++) {
        if (!job->list->files[i].written && !unpack_copy(job, &job->list->files[i])) return false;
    }
    if (!unpack_sync_files(job)) return false;
    for (size_t left = job->list->folder_count; left > 0u;) {
        const size_t count = left < UNPACK_SYNC_FILES ? left : UNPACK_SYNC_FILES;
        left -= count;
        job->first_folder = left;
        if (!unpack_sync(job, count, unpack_sync_folder)) return false;
    }
    if (!nk_platform_sync_dir(job->part)) return unpack_fail(job, nk_platform_last_os_error());
    return unpack_go_on(job);
}

/* The entries of <data_root>/tools this file made: <name>, <name>.part, <name>.old. */
typedef struct {
    char names[64][UNPACK_NAME_DIGITS + 6u];
    size_t count;
} UnpackEntries;

static bool unpack_entry(const char *name, bool is_dir, void *ctx) {
    UnpackEntries *entries = (UnpackEntries *)ctx;
    size_t digits = strspn(name, "0123456789abcdef");
    const char *suffix = name + digits;
    if (is_dir && digits == UNPACK_NAME_DIGITS &&
        (!suffix[0] || strcmp(suffix, ".part") == 0 || strcmp(suffix, ".old") == 0)) {
        safe_str_copy(entries->names[entries->count], sizeof(entries->names[0]), name);
        entries->count++;
    }
    return entries->count < sizeof(entries->names) / sizeof(entries->names[0]);
}

static size_t unpack_entries(const char *data_root, UnpackEntries *entries) {
    char tools[NK_MAX_PATH];
    memset(entries, 0, sizeof(*entries));
    if (bundle_join(tools, sizeof(tools), data_root, "tools")) {
        (void)nk_platform_list_dir(tools, unpack_entry, entries);
    }
    return entries->count;
}

/* Removes what a stopped or crashed unpack left, and with `others` the folders of other releases
   than `keep`. Those lose their name first: on Windows a folder in use cannot be renamed and
   stays whole. False when something is still there; it goes next time. The caller holds the
   unpack lock. */
static bool unpack_clean(const char *data_root, const char *keep, bool others) {
    char path[NK_MAX_PATH];
    char old[NK_MAX_PATH];
    UnpackEntries entries;
    bool clean = true;
    for (size_t i = 0, count = unpack_entries(data_root, &entries); i < count; i++) {
        const char *name = entries.names[i];
        if (!unpack_folder(path, sizeof(path), data_root, name, "")) {
            clean = false;
        } else if (name[UNPACK_NAME_DIGITS] != '\0') {
            clean = bootstrap_remove_tree(path) && clean;
        } else if (others && strcmp(name, keep) != 0) {
            clean = unpack_folder(old, sizeof(old), data_root, name, ".old") &&
                    bootstrap_remove_tree(old) && nk_rename_utf8(path, old) == 0 &&
                    bootstrap_remove_tree(old) && clean;
        }
    }
    return clean;
}

/* The folders of other releases go, while no build runs that may use one. */
static void unpack_drop_others(const UnpackJob *job, const char *data_root) {
    PackageBuildLockScan scan = package_build_scan_locks(data_root);
    if (!scan.held && scan.problem == PACKAGE_LOCK_SCAN_CLEAR)
        (void)unpack_clean(data_root, job->list->name, true);
}

static bool unpack_has_room(const UnpackJob *job, const char *tools) {
    uint64_t available = 0;
    uint64_t needed = job->list->total_bytes +
        (uint64_t)(job->list->count + job->list->folder_count) * UNPACK_CLUSTER_BYTES;
    return !package_builder_unpack_free_space(tools, &available) || available >= needed;
}

static void unpack_locked(UnpackJob *job, const char *data_root, const char *tools) {
    char folder[NK_MAX_PATH];
    if (!unpack_folder(folder, sizeof(folder), data_root, job->list->name, "") ||
        !unpack_folder(job->part, sizeof(job->part), data_root, job->list->name, ".part")) {
        job->result = PACKAGE_UNPACK_FAILED;
        prereq_path_too_long(job->code, job->code_size, job->message, job->message_size);
        return;
    }
    /* Another window finished it while this one waited. */
    if (unpack_whole(folder, job->list, false, NULL)) return;
    (void)unpack_clean(data_root, job->list->name, false);
    bool room = unpack_has_room(job, tools);
    if (!room) {
        /* On a full drive they make room now, and not once this release is whole. */
        unpack_drop_others(job, data_root);
        room = unpack_has_room(job, tools);
    }
    if (!room) {
        (void)unpack_fail_errno(job, ENOSPC);
        return;
    }
    if (!bootstrap_remove_tree(job->part)) {
        (void)unpack_fail(job, nk_platform_last_os_error());
        return;
    }
    if (unpack_tree(job) && !package_builder_replace_tree(job->part, folder)) {
        (void)unpack_fail(job, nk_platform_last_os_error());
    }
    if (job->result != PACKAGE_UNPACK_DONE) {
        unpack_close_files(job);
        (void)bootstrap_remove_tree(job->part);
        return;
    }
    (void)nk_platform_sync_dir(tools);
    unpack_drop_others(job, data_root);
}

PackageUnpackResult package_builder_unpack_tools(const char *install_root, const char *data_root,
                                                 PackageUnpackProgress progress, void *context,
                                                 char *error_code, size_t error_code_size,
                                                 char *error_message, size_t error_message_size) {
    char tools[NK_MAX_PATH];
    char locks[NK_MAX_PATH];
    char lock_path[NK_MAX_PATH];
    UnpackList list;
    NkFileLock lock;
    if (error_code && error_code_size) error_code[0] = '\0';
    if (error_message && error_message_size) error_message[0] = '\0';
    memset(&lock, 0, sizeof(lock));
    UnpackJob *job = (UnpackJob *)calloc(1u, sizeof(*job));
    if (!job) return PACKAGE_UNPACK_FAILED;
    job->list = &list;
    job->progress = progress;
    job->context = context;
    job->code = error_code;
    job->code_size = error_code_size;
    job->message = error_message;
    job->message_size = error_message_size;
    if (!unpack_list_load(install_root, &list, error_message, error_message_size)) {
        if (error_code && error_code_size) snprintf(error_code, error_code_size, "PREREQUISITE_BUNDLE_INVALID");
        free(job);
        return PACKAGE_UNPACK_FAILED;
    }
    if (!data_root || !data_root[0]) {
        (void)unpack_fail_errno(job, ENOENT); /* never a folder at the drive's root */
    } else if (!prereq_make_folder(tools, sizeof(tools), data_root, "tools", k_unpack_action, error_code,
                            error_code_size, error_message, error_message_size) ||
        !prereq_make_folder(locks, sizeof(locks), data_root, "locks", k_unpack_action, error_code,
                            error_code_size, error_message, error_message_size)) {
        job->result = PACKAGE_UNPACK_FAILED;
    } else if (!bundle_join(lock_path, sizeof(lock_path), locks, UNPACK_LOCK)) {
        job->result = PACKAGE_UNPACK_FAILED;
        prereq_path_too_long(error_code, error_code_size, error_message, error_message_size);
    } else {
        /* A second window waits here, and its Cancel still works. */
        while (!nk_platform_file_lock_acquire(&lock, lock_path, 200u)) {
            if (lock.failure != NK_FILE_LOCK_HELD) {
                (void)unpack_fail(job, nk_platform_last_os_error());
                break;
            }
            if (!unpack_go_on(job)) break;
        }
        if (job->result == PACKAGE_UNPACK_DONE) {
            unpack_locked(job, data_root, tools);
            nk_platform_file_lock_release(&lock);
        }
    }
    PackageUnpackResult result = job->result;
    unpack_list_free(&list);
    free(job);
    return result;
}

/* Every unpacked folder, for Remove build tools. False while another window unpacks. */
static bool unpack_remove(const char *data_root) {
    char path[NK_MAX_PATH];
    UnpackEntries entries;
    NkFileLock lock;
    if (unpack_entries(data_root, &entries) == 0u) return true;
    memset(&lock, 0, sizeof(lock));
    if (!bundle_join(path, sizeof(path), data_root, "locks/" UNPACK_LOCK) ||
        !nk_platform_file_lock_acquire(&lock, path, 0u)) return false;
    bool removed = unpack_clean(data_root, "", true);
    nk_platform_file_lock_release(&lock);
    if (removed && bundle_join(path, sizeof(path), data_root, "tools")) {
        (void)nk_platform_remove_empty_dir(path);
    }
    return removed;
}

bool package_builder_remove_downloaded_tools(const char *data_root,
                                            char *error_code, size_t error_code_size,
                                            char *error_message, size_t error_message_size,
                                            char *details, size_t details_size) {
    if (error_code && error_code_size) error_code[0] = '\0';
    if (error_message && error_message_size) error_message[0] = '\0';
    if (details && details_size) details[0] = '\0';
    if (!data_root || !data_root[0]) {
        if (error_code && error_code_size) snprintf(error_code, error_code_size, "DATA_DIR_UNAVAILABLE");
        if (error_message && error_message_size) snprintf(error_message, error_message_size,
            "The app-data folder is unavailable. No files were removed.");
        return false;
    }
    char path[NK_MAX_PATH];
    char sep = nk_platform_path_separator();
    int n = snprintf(path, sizeof(path), "%s%cprerequisites", data_root, sep);
    if (n < 0 || (size_t)n >= sizeof(path)) {
        if (error_code && error_code_size) snprintf(error_code, error_code_size, "PATH_TOO_LONG");
        if (error_message && error_message_size) snprintf(error_message, error_message_size,
            "The downloaded build-tools path is too long. No files were removed.");
        return false;
    }
    /* No download folder: nothing to remove, and the player is told so rather than that
       tools were removed (#4798). A link of that name, even one whose folder is gone, is
       not missing here. The tools a packed ZIP unpacked count too (#4266). */
    uint64_t entry_size = 0;
    UnpackEntries unpacked;
    if (nk_platform_inspect_entry(path, &entry_size) == NK_ENTRY_MISSING &&
        unpack_entries(data_root, &unpacked) == 0u) {
        if (error_code && error_code_size)
            snprintf(error_code, error_code_size, "TOOLS_NOT_DOWNLOADED");
        return true;
    }
    if (error_message && error_message_size && bootstrap_path_is_link(path)) {
        /* Resolve only the top-level link, for display before its name disappears.
           Never pass the resolved folder to the remover. */
        char folder[NK_MAX_PATH];
        if (nk_platform_real_path(path, folder, sizeof(folder))) {
            snprintf(error_message, error_message_size,
                     "Only the link was removed. The build tools are still in %s", folder);
        } else {
            snprintf(error_message, error_message_size,
                     "Only the link was removed. Nakagawa couldn't find the build tools folder.");
        }
    }
    PackageBuildLockScan scan = package_build_scan_locks(data_root);
    /* What the probe measured is that something holds the lock, not who: a package build
       holds it while it runs, so one may be running, and the card says no more. */
    if (scan.held) {
        if (error_code && error_code_size) snprintf(error_code, error_code_size, "TOOLS_IN_USE");
        if (error_message && error_message_size) {
            if (scan.disc_id[0]) {
                snprintf(error_message, error_message_size,
                    "The build lock for %s is held, so a package build may be running in "
                    "another Nakagawa window or command. No files were removed. Wait for that "
                    "build to finish, or close that window or command, then remove the build "
                    "tools.",
                    scan.disc_id);
            } else {
                snprintf(error_message, error_message_size,
                    "A build lock is held, so a package build may be running in another "
                    "Nakagawa window or command. No files were removed. Wait for that build "
                    "to finish, or close that window or command, then remove the build tools.");
            }
        }
        return false;
    }
    /* Refused until the entry can be checked: say which one, and what the player can do. */
    if (scan.problem != PACKAGE_LOCK_SCAN_CLEAR) {
        if (error_code && error_code_size) snprintf(error_code, error_code_size, "TOOLS_REMOVE_FAILED");
        if (error_message && error_message_size) {
            package_build_lock_card(&scan, error_message, error_message_size, details, details_size);
        }
        return false;
    }
    if (!bootstrap_remove_tree(path) || !unpack_remove(data_root)) {
        if (error_code && error_code_size) snprintf(error_code, error_code_size, "TOOLS_REMOVE_FAILED");
        if (error_message && error_message_size) snprintf(error_message, error_message_size,
            "Some downloaded tools could not be removed. Close any program that is using them, then try again.");
        return false;
    }
    return true;
}

bool package_builder_clear_shared_library_cache(const char *data_root,
                                                char *error_code, size_t error_code_size,
                                                char *error_message, size_t error_message_size) {
    if (error_code && error_code_size) error_code[0] = '\0';
    if (error_message && error_message_size) error_message[0] = '\0';
    if (!data_root || !data_root[0]) {
        if (error_code && error_code_size) snprintf(error_code, error_code_size, "DATA_DIR_UNAVAILABLE");
        if (error_message && error_message_size) snprintf(error_message, error_message_size,
            "The app-data folder is unavailable. No files were removed.");
        return false;
    }
    char path[NK_MAX_PATH];
    char sep = nk_platform_path_separator();
    int n = snprintf(path, sizeof(path), "%s%ccache%cshared-libraries", data_root, sep, sep);
    if (n < 0 || (size_t)n >= sizeof(path)) {
        if (error_code && error_code_size) snprintf(error_code, error_code_size, "PATH_TOO_LONG");
        if (error_message && error_message_size) snprintf(error_message, error_message_size,
            "The shared library cache path is too long. No files were removed.");
        return false;
    }
    if (!bootstrap_remove_tree(path)) {
        if (error_code && error_code_size) snprintf(error_code, error_code_size, "CACHE_CLEAR_FAILED");
        if (error_message && error_message_size) snprintf(error_message, error_message_size,
            "Some shared libraries could not be removed. Wait for any build to finish, then retry.");
        return false;
    }
    return true;
}

bool package_builder_bootstrap_python_start(
    PackageBootstrapSession *session, const PackagePrerequisite *python_item,
    const char *data_root) {
#if defined(_WIN32) || defined(_WIN64)
    if (!session || !python_item || !data_root || !data_root[0] ||
        strcmp(python_item->id, "cpython-embed-amd64") != 0 ||
        !python_item->filename[0] || strchr(python_item->filename, '/') ||
        strchr(python_item->filename, '\\') || strcmp(python_item->filename, ".") == 0 ||
        strcmp(python_item->filename, "..") == 0) return false;
    /* The session belongs to its worker until the worker is joined: one still running
       keeps writing into it and into python.pending, so a second install is refused
       rather than started over it. One that has finished is joined here, so its handle
       is not lost. */
    if (session->thread_handle) {
        if (InterlockedCompareExchange((volatile LONG *)&session->done, 0, 0) == 0) return false;
        package_builder_bootstrap_python_close(session);
    }
    memset(session, 0, sizeof(*session));
    session->item = *python_item;
    int n = snprintf(session->prerequisites_root, sizeof(session->prerequisites_root),
                     "%s\\prerequisites", data_root);
    if (n < 0 || (size_t)n >= sizeof(session->prerequisites_root)) return false;
    n = snprintf(session->staging_path, sizeof(session->staging_path),
                 "%s\\python.pending", session->prerequisites_root);
    if (n < 0 || (size_t)n >= sizeof(session->staging_path)) return false;
    n = snprintf(session->python_path, sizeof(session->python_path),
                 "%s\\python\\python.exe", session->prerequisites_root);
    if (n < 0 || (size_t)n >= sizeof(session->python_path)) return false;
    session->http_cancel = package_http_cancel_create();
    if (!session->http_cancel) return false;
    HANDLE thread = CreateThread(NULL, 0, bootstrap_python_thread, session, 0, NULL);
    if (!thread) {
        package_http_cancel_destroy(session->http_cancel);
        session->http_cancel = NULL;
        return false;
    }
    session->thread_handle = thread;
    return true;
#else
    (void)session; (void)python_item; (void)data_root;
    return false;
#endif
}

bool package_builder_bootstrap_python_poll(PackageBootstrapSession *session,
                                          uint64_t *received_bytes,
                                          bool *finished, bool *succeeded,
                                          char *error_code, size_t error_code_size,
                                          char *error_message, size_t error_message_size) {
    if (!session) return false;
#if defined(_WIN32) || defined(_WIN64)
    if (received_bytes) *received_bytes = (uint64_t)InterlockedCompareExchange64(
        (volatile LONG64 *)&session->received_bytes, 0, 0);
    bool is_done = InterlockedCompareExchange((volatile LONG *)&session->done, 0, 0) != 0;
    if (finished) *finished = is_done;
    if (succeeded) *succeeded = is_done && session->succeeded;
    /* The worker writes its result strings just before it publishes done, so they are
     * read only after done is seen; reading them earlier raced with those writes. */
    if (error_code && error_code_size) {
        snprintf(error_code, error_code_size, "%s", is_done ? session->error_code : "");
    }
    if (error_message && error_message_size) {
        snprintf(error_message, error_message_size, "%s", is_done ? session->error_message : "");
    }
    return true;
#else
    if (received_bytes) *received_bytes = 0;
    if (finished) *finished = true;
    if (succeeded) *succeeded = false;
    if (error_code && error_code_size) snprintf(error_code, error_code_size, "PLATFORM_UNSUPPORTED");
    if (error_message && error_message_size) snprintf(error_message, error_message_size,
        "Downloading the build tools works on 64-bit Windows only.");
    return false;
#endif
}

void package_builder_bootstrap_python_cancel(PackageBootstrapSession *session) {
#if defined(_WIN32) || defined(_WIN64)
    if (!session) return;
    InterlockedExchange((volatile LONG *)&session->cancel_requested, 1);
    /* Also ends a request that waits for the network: its thread sees this within
       NK_WINHTTP_WAIT_MS. NULL before a start and after a close, where it does nothing. */
    package_http_cancel(session->http_cancel);
#else
    (void)session;
#endif
}

void package_builder_bootstrap_python_close(PackageBootstrapSession *session) {
#if defined(_WIN32) || defined(_WIN64)
    if (!session || !session->thread_handle) return;
    WaitForSingleObject((HANDLE)session->thread_handle, INFINITE);
    CloseHandle((HANDLE)session->thread_handle);
    session->thread_handle = NULL;
    package_http_cancel_destroy(session->http_cancel); /* its only user has ended */
    session->http_cancel = NULL;
#else
    (void)session;
#endif
}

NkResult package_builder_start_prerequisite_fetch(
    PackageBuildSession *session, const char *python_path, const char *cli_path,
    const char *data_root, const char *log_dir, bool bootstrapped_python) {
    if (!session || !python_path || !cli_path || !data_root || !data_root[0]) return NK_ERROR_GENERIC;
    /* The session owns its child and progress files, as in package_builder_start: a
     * start on a running session would orphan that child. */
    if (package_builder_is_alive(session)) return NK_ERROR_ALREADY_EXISTS;
    if (nk_offline()) return NK_ERROR_GENERIC;   /* the child downloads */
    (void)bootstrapped_python;
    session->current_stage = PACKAGE_BUILD_STAGE_IDLE;
    session->current_stage_name[0] = '\0';
    session->current_message[0] = '\0';
    session->failure_boundary[0] = '\0';
    session->current_item_id[0] = '\0';
    session->failure_code[0] = '\0';
    session->item_received_bytes = 0;
    session->item_total_bytes = 0;
    session->total_received_bytes = 0;
    session->total_bytes = 0;
    session->prerequisite_install_complete = false;
    session->output_line_count = 0;
    session->output_line_head = 0;
    session->is_building = false;
    session->is_complete = false;
    session->is_failed = false;
    session->is_cancelled = false;
    session->exit_code = -1;
    char source_root[NK_MAX_PATH];
    char manifest_path[NK_MAX_PATH];
    char prereq_root[NK_MAX_PATH];
    PackagePrerequisiteList list;
    char manifest_error[256] = "";
    if (!source_root_for_cli(cli_path, source_root, sizeof(source_root)) ||
        !package_builder_load_prerequisites(cli_path, &list, manifest_error, sizeof(manifest_error))) {
        safe_str_copy(session->failure_code, sizeof(session->failure_code), "PREREQUISITE_MANIFEST_INVALID");
        safe_str_copy(session->failure_boundary, sizeof(session->failure_boundary),
                      manifest_error[0] ? manifest_error : "The list of build tools to download is unavailable.");
        return NK_ERROR_IO;
    }
    int n = snprintf(manifest_path, sizeof(manifest_path), "%s%cassets%cprereq_manifest.json",
                     source_root, nk_platform_path_separator(), nk_platform_path_separator());
    if (n < 0 || (size_t)n >= sizeof(manifest_path)) return NK_ERROR_GENERIC;
    if (!prereq_make_folder(prereq_root, sizeof(prereq_root), data_root, "prerequisites",
                            "make a folder for the build tools", session->failure_code,
                            sizeof(session->failure_code), session->failure_boundary,
                            sizeof(session->failure_boundary))) {
        return NK_ERROR_IO;
    }
    n = snprintf(session->progress_file_path, sizeof(session->progress_file_path),
                 "%s%cinstall-progress.jsonl", prereq_root, nk_platform_path_separator());
    if (n < 0 || (size_t)n >= sizeof(session->progress_file_path)) return NK_ERROR_GENERIC;
    n = snprintf(session->cancel_file_path, sizeof(session->cancel_file_path),
                 "%s%cinstall-cancel.signal", prereq_root, nk_platform_path_separator());
    if (n < 0 || (size_t)n >= sizeof(session->cancel_file_path)) return NK_ERROR_GENERIC;
    const char *ldir = (log_dir && log_dir[0]) ? log_dir : prereq_root;
    if (!nk_platform_mkdir_p(ldir)) return NK_ERROR_IO;
    n = snprintf(session->log_file_path, sizeof(session->log_file_path),
                 "%s%cprerequisite-fetch.log", ldir, nk_platform_path_separator());
    if (n < 0 || (size_t)n >= sizeof(session->log_file_path)) return NK_ERROR_GENERIC;
    nk_remove_utf8(session->progress_file_path);
    nk_remove_utf8(session->cancel_file_path);
    nk_remove_utf8(session->log_file_path);
    session->progress_file_offset = 0;

    uint64_t progress_base = 0;
    char base_env[80];
    char total_env[80];
    char source_env[NK_MAX_PATH + 40];
    char manifest_env[NK_MAX_PATH + 40];
    char data_env[NK_MAX_PATH + 40];
    char progress_env[NK_MAX_PATH + 40];
    char cancel_env[NK_MAX_PATH + 40];
    char offline_env[NK_OFFLINE_FILE_MAX + 32u];
    snprintf(base_env, sizeof(base_env), "NK_PREREQ_PROGRESS_BASE=%llu",
             (unsigned long long)progress_base);
    snprintf(total_env, sizeof(total_env), "NK_PREREQ_TOTAL_BYTES=%llu",
             (unsigned long long)list.total_bytes);
    snprintf(source_env, sizeof(source_env), "NK_PREREQ_SOURCE_ROOT=%s", source_root);
    snprintf(manifest_env, sizeof(manifest_env), "NK_PREREQ_MANIFEST=%s", manifest_path);
    snprintf(data_env, sizeof(data_env), "NK_PREREQ_DATA_ROOT=%s", data_root);
    snprintf(progress_env, sizeof(progress_env), "NK_PREREQ_PROGRESS_FILE=%s", session->progress_file_path);
    snprintf(cancel_env, sizeof(cancel_env), "NK_PREREQ_CANCEL_FILE=%s", session->cancel_file_path);
    snprintf(offline_env, sizeof(offline_env), "SR_OFFLINE_FILE=%s", nk_offline_file());
    const char *envp[] = {
        base_env, total_env, source_env, manifest_env, data_env, progress_env, cancel_env, offline_env, NULL
    };
    const char *code =
        "import os,runpy,sys; "
        "sys.path.insert(0,os.environ['NK_PREREQ_SOURCE_ROOT']); "
        "sys.argv=['tools.nk_core.prereq_fetcher','--manifest',os.environ['NK_PREREQ_MANIFEST'],"
        "'--data-root',os.environ['NK_PREREQ_DATA_ROOT'],'--progress-file',os.environ['NK_PREREQ_PROGRESS_FILE'],"
        "'--cancel-file',os.environ['NK_PREREQ_CANCEL_FILE'],'--progress-base',os.environ['NK_PREREQ_PROGRESS_BASE'],"
        "'--total-bytes',os.environ['NK_PREREQ_TOTAL_BYTES']]; "
        "runpy.run_module('tools.nk_core.prereq_fetcher',run_name='__main__')";
    const char *argv[] = { python_path, "-c", code, NULL };
    if (!nk_platform_spawn_tool(python_path, argv, envp, source_root,
                                session->log_file_path, &session->process)) {
        NkSpawnBlockReport block;
        if (nk_launch_describe_spawn_block(session->process.spawn_error,
                                           "the build tools' Python", "build tools",
                                           python_path, &block)) {
            safe_str_copy(session->failure_code, sizeof(session->failure_code), block.code);
            safe_str_copy(session->failure_boundary, sizeof(session->failure_boundary),
                          block.message);
            fprintf(stderr, "[BUILD] %s: %s\n", block.code, block.details);
            return NK_ERROR_PROCESS_SPAWN;
        }
        safe_str_copy(session->failure_code, sizeof(session->failure_code), "SPAWN_FAILED");
        safe_str_copy(session->failure_boundary, sizeof(session->failure_boundary),
                      "Couldn't start the build tools download.");
        return NK_ERROR_PROCESS_SPAWN;
    }
    session->current_stage = PACKAGE_BUILD_STAGE_PREFLIGHT;
    safe_str_copy(session->current_stage_name, sizeof(session->current_stage_name), "preflight");
    safe_str_copy(session->current_message, sizeof(session->current_message), "Preparing the build tools…");
    /* The outcome fields were cleared at the top, and only the failure returns
     * before this point change them. */
    session->is_building = true;
    session->start_time_ms = 0;
    return NK_OK;
}

void package_builder_request_prerequisite_cancel(
    PackageBuildSession *session, const char *cancel_file_path) {
    if (!session || !session->is_building) return;
    const char *path = cancel_file_path && cancel_file_path[0]
        ? cancel_file_path : session->cancel_file_path;
    if (!path || !path[0]) return;
    FILE *cancel = nk_fopen_utf8(path, "wb");
    if (cancel) {
        fputs("cancel\n", cancel);
        fclose(cancel);
    }
}

static inline void safe_str_copy(char *dest, size_t dest_size, const char *src) {
    (void)nk_shared_text_copy(dest, dest_size, src, NK_SHARED_TEXT_COPY_TRUNCATE);
}

static const char *skip_whitespace(const char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    return s;
}

/* Copies an event's stage or status name into its field: whole when it fits, else its
   longest start that ends at a character, so a cut name never ends inside a UTF-8 character
   (the output line and the Build screen show it as written). */
static void copy_event_name(char *dest, size_t dest_size, const char *src) {
    size_t len = strlen(src);
    if (dest_size == 0u) return;
    if (len >= dest_size) {
        len = dest_size - 1u;
        while (len > 0u && ((unsigned char)src[len] & 0xC0u) == 0x80u) --len;
    }
    memcpy(dest, src, len);
    dest[len] = '\0';
}

/* nk_json ends a string value at a decoded U+0000 (nk_json.h), so a stage written
   "compile\u0000future" reads as "compile", a name the parser knows, a status "PASS\u0000x"
   as "PASS", and a message "START\u0000TAIL" as "START" with nothing to show it was cut
   (#4876). The progress object text[0..len) is read again with each \u0000 escape made
   \u0001, so a value that held a NUL reads longer there. A line with no such escape, as
   every line nk_cli.py writes, is not read again (NULL). *unread is set when the copy
   could not be made or read: then every value counts as cut, so none is taken for whole. */
static NkJsonNode *progress_read_past_nul(const char *text, size_t len, bool *unread) {
    char *again = NULL;
    *unread = false;
    for (size_t i = 0; i < len; ++i) {
        if (text[i] != '\\') continue;
        if (i + 5u < len && memcmp(text + i + 1u, "u0000", 5u) == 0) {
            if (again == NULL) {
                again = (char *)malloc(len);
                if (again == NULL) {
                    *unread = true;
                    return NULL;
                }
                memcpy(again, text, len);
            }
            again[i + 5u] = '1';
        }
        ++i; /* the escaped character: "\\u0000" is a backslash, then text */
    }
    if (again == NULL) return NULL;
    char err_buf[128];
    NkJsonNode *root = nk_json_parse(again, len, err_buf, sizeof(err_buf));
    free(again);
    if (root == NULL) *unread = true;
    return root;
}

/* Whether the string at key held a NUL: value is what the parser read there, again the
   object read past its NULs (progress_read_past_nul). */
static bool progress_value_held_nul(const NkJsonNode *again, bool unread, const char *key,
                                    const char *value) {
    if (unread) return true;
    if (again == NULL) return false;
    const char *whole = nk_json_get_string(nk_json_obj_get(again, key));
    return whole == NULL || value == NULL || strcmp(whole, value) != 0;
}

/* Copies an event's message, ending it with the "…" of a cut text when the message
   held a NUL (#4876): the reason, the output line and the Build screen then show that
   the rest is missing, as they do for a message too long for its field. */
static void copy_event_message(char *dest, size_t dest_size, const char *src, bool held_nul) {
    static const char more[] = "\xE2\x80\xA6";
    if (!package_builder_copy_text(dest, dest_size, src) || !held_nul ||
        dest_size < sizeof(more)) {
        return;
    }
    size_t len = strlen(dest);
    if (len > dest_size - sizeof(more)) {
        len = dest_size - sizeof(more);
        while (len > 0u && ((unsigned char)dest[len] & 0xC0u) == 0x80u) --len;
    }
    memcpy(dest + len, more, sizeof(more));
}

bool package_builder_parse_progress_line(
    const char *line,
    size_t line_len,
    PackageProgressEvent *out_event
) {
    if (!line || line_len == 0 || !out_event) return false;
    memset(out_event, 0, sizeof(*out_event));

    const char *start = skip_whitespace(line);
    if (*start != '{') return false;

    const char *end = line + line_len;
    while (end > start && isspace((unsigned char)*(end - 1))) {
        end--;
    }
    size_t trimmed_len = (size_t)(end - start);
    if (trimmed_len < 2 || start[trimmed_len - 1] != '}') return false;

    char err_buf[128];
    NkJsonNode *root = nk_json_parse(start, trimmed_len, err_buf, sizeof(err_buf));
    if (!root || !nk_json_is_object(root)) {
        if (root) nk_json_free(root);
        return false;
    }

    NkJsonNode *n_event = nk_json_obj_get(root, "event");
    const char *event_name = nk_json_get_string(n_event);
    if (event_name && strcmp(event_name, "download-progress") == 0) {
        NkJsonNode *n_item = nk_json_obj_get(root, "item_id");
        NkJsonNode *n_received = nk_json_obj_get(root, "received_bytes");
        NkJsonNode *n_expected = nk_json_obj_get(root, "expected_bytes");
        NkJsonNode *n_total_received = nk_json_obj_get(root, "total_received_bytes");
        NkJsonNode *n_total = nk_json_obj_get(root, "total_bytes");
        int64_t received = 0, expected = 0, total_received = 0, total = 0;
        const char *item_id = nk_json_get_string(n_item);
        if (!item_id || !nk_json_get_int64(n_received, &received) || received < 0 ||
            !nk_json_get_int64(n_expected, &expected) || expected < 0 ||
            !nk_json_get_int64(n_total_received, &total_received) || total_received < 0 ||
            !nk_json_get_int64(n_total, &total) || total < 0) {
            nk_json_free(root);
            return false;
        }
        safe_str_copy(out_event->item_id, sizeof(out_event->item_id), item_id);
        out_event->item_received_bytes = (uint64_t)received;
        out_event->item_total_bytes = (uint64_t)expected;
        out_event->total_received_bytes = (uint64_t)total_received;
        out_event->total_bytes = (uint64_t)total;
        snprintf(out_event->stage, sizeof(out_event->stage), "preflight");
        snprintf(out_event->status, sizeof(out_event->status), "RUNNING");
        snprintf(out_event->message, sizeof(out_event->message),
                 "Downloading %s (%llu / %llu bytes)", item_id,
                 (unsigned long long)received, (unsigned long long)expected);
        out_event->stage_enum = PACKAGE_BUILD_STAGE_PREFLIGHT;
        out_event->status_enum = PACKAGE_PROGRESS_STATUS_RUNNING;
        nk_json_free(root);
        return true;
    }
    if (event_name && strcmp(event_name, "install-complete") == 0) {
        /* The end of the build tools' download, which comes before any build: it is no
           package PASS, so a session that ran the fetch is never taken for a finished
           package build (prerequisite_install_complete carries it instead). */
        snprintf(out_event->stage, sizeof(out_event->stage), "preflight");
        snprintf(out_event->status, sizeof(out_event->status), "PASS");
        snprintf(out_event->message, sizeof(out_event->message), "Build tools installed.");
        out_event->stage_enum = PACKAGE_BUILD_STAGE_PREFLIGHT;
        out_event->status_enum = PACKAGE_PROGRESS_STATUS_PASS;
        out_event->install_complete = true;
        nk_json_free(root);
        return true;
    }
    if (event_name && strcmp(event_name, "install-failed") == 0) {
        NkJsonNode *n_code = nk_json_obj_get(root, "code");
        NkJsonNode *n_message = nk_json_obj_get(root, "message");
        const char *code = nk_json_get_string(n_code);
        const char *message = nk_json_get_string(n_message);
        if (!code || !message) {
            nk_json_free(root);
            return false;
        }
        bool unread = false;
        NkJsonNode *again = progress_read_past_nul(start, trimmed_len, &unread);
        const bool message_held_nul = progress_value_held_nul(again, unread, "message", message);
        if (again) nk_json_free(again);
        safe_str_copy(out_event->error_code, sizeof(out_event->error_code), code);
        copy_event_message(out_event->message, sizeof(out_event->message), message,
                           message_held_nul);
        snprintf(out_event->stage, sizeof(out_event->stage), "preflight");
        snprintf(out_event->status, sizeof(out_event->status), "FAIL");
        out_event->stage_enum = PACKAGE_BUILD_STAGE_PREFLIGHT;
        out_event->status_enum = PACKAGE_PROGRESS_STATUS_FAIL;
        nk_json_free(root);
        return true;
    }

    NkJsonNode *n_stage = nk_json_obj_get(root, "stage");
    NkJsonNode *n_status = nk_json_obj_get(root, "status");
    NkJsonNode *n_message = nk_json_obj_get(root, "message");

    if (!n_stage || !nk_json_is_string(n_stage) ||
        !n_status || !nk_json_is_string(n_status) ||
        !n_message || !nk_json_is_string(n_message)) {
        nk_json_free(root);
        return false;
    }

    bool unread = false;
    NkJsonNode *again = progress_read_past_nul(start, trimmed_len, &unread);
    const bool stage_held_nul =
        progress_value_held_nul(again, unread, "stage", nk_json_get_string(n_stage));
    const bool status_held_nul =
        progress_value_held_nul(again, unread, "status", nk_json_get_string(n_status));
    const bool message_held_nul =
        progress_value_held_nul(again, unread, "message", nk_json_get_string(n_message));
    if (again) nk_json_free(again);
    copy_event_name(out_event->stage, sizeof(out_event->stage), nk_json_get_string(n_stage));
    copy_event_name(out_event->status, sizeof(out_event->status), nk_json_get_string(n_status));
    copy_event_message(out_event->message, sizeof(out_event->message),
                       nk_json_get_string(n_message), message_held_nul);
    {
        /* Optional compile part count; a malformed or inconsistent pair is ignored,
           leaving the event without a count rather than refusing the line. */
        int64_t completed = 0, total = 0;
        if (nk_json_get_int64(nk_json_obj_get(root, "completed"), &completed) &&
            nk_json_get_int64(nk_json_obj_get(root, "total"), &total) &&
            total > 0 && total <= (int64_t)UINT32_MAX && completed >= 0 && completed <= total) {
            out_event->parts_completed = (uint32_t)completed;
            out_event->parts_total = (uint32_t)total;
        }
        const char *notice = nk_json_get_string(nk_json_obj_get(root, "notice"));
        if (notice) safe_str_copy(out_event->notice, sizeof(out_event->notice), notice);
        const char *speed = nk_json_get_string(nk_json_obj_get(root, "speed"));
        if (speed) safe_str_copy(out_event->speed, sizeof(out_event->speed), speed);
        /* A failure's typed code (nk_cli.py writes "code" on a FAIL event only): the one
           place a code is read from, never the words of the message (#4202). */
        const char *code = nk_json_get_string(nk_json_obj_get(root, "code"));
        if (code && strcmp(out_event->status, "FAIL") == 0) {
            safe_str_copy(out_event->error_code, sizeof(out_event->error_code), code);
        }
    }
    nk_json_free(root);

    /* Map stage string to enum: a stage that held a NUL is no name the parser knows,
       whatever it reads as before the NUL. */
    out_event->stage_enum = stage_held_nul
        ? PACKAGE_BUILD_STAGE_IDLE
        : package_builder_stage_named(out_event->stage, strlen(out_event->stage));

    /* Map status string to enum (a status that held a NUL is none of them) */
    if (status_held_nul) {
        out_event->status_enum = PACKAGE_PROGRESS_STATUS_UNKNOWN;
    } else if (strcmp(out_event->status, "START") == 0) {
        out_event->status_enum = PACKAGE_PROGRESS_STATUS_START;
    } else if (strcmp(out_event->status, "RUNNING") == 0) {
        out_event->status_enum = PACKAGE_PROGRESS_STATUS_RUNNING;
    } else if (strcmp(out_event->status, "PASS") == 0) {
        out_event->status_enum = PACKAGE_PROGRESS_STATUS_PASS;
    } else if (strcmp(out_event->status, "FAIL") == 0) {
        out_event->status_enum = PACKAGE_PROGRESS_STATUS_FAIL;
    } else {
        out_event->status_enum = PACKAGE_PROGRESS_STATUS_UNKNOWN;
    }

    return true;
}

void package_builder_init_session(
    PackageBuildSession *session,
    const char *disc_id,
    const char *title_name
) {
    if (!session) return;
    memset(session, 0, sizeof(*session));
    session->session_generation = ++s_package_build_session_generation;
    if (session->session_generation == 0) {
        session->session_generation = ++s_package_build_session_generation;
    }
    safe_str_copy(session->disc_id, sizeof(session->disc_id), disc_id);
    safe_str_copy(session->title_name, sizeof(session->title_name), title_name);
    session->current_stage = PACKAGE_BUILD_STAGE_IDLE;
    safe_str_copy(session->current_stage_name, sizeof(session->current_stage_name), "idle");
}

void package_builder_begin_disc_check(PackageBuildSession *session) {
    if (!session || package_builder_is_alive(session)) return;
    session->is_building = true;
    session->checking_disc = true;
    session->current_stage = PACKAGE_BUILD_STAGE_PREFLIGHT;
    safe_str_copy(session->current_stage_name, sizeof(session->current_stage_name), "preflight");
}

void package_builder_end_disc_check(PackageBuildSession *session) {
    if (!session || !session->checking_disc) return;
    session->is_building = false;
    session->checking_disc = false;
    session->current_stage = PACKAGE_BUILD_STAGE_IDLE;
    safe_str_copy(session->current_stage_name, sizeof(session->current_stage_name), "idle");
}

/* Appends line with its mark: sentence_at is where its sentence starts. A marked line whose
   sentence did not fit whole, or is empty, is kept unmarked. */
static void add_marked_output_line(PackageBuildSession *session, const char *line,
                                   PackageBuildLineMark mark, size_t sentence_at) {
    if (!session || !line) return;
    int slot = (session->output_line_head + session->output_line_count) % PACKAGE_BUILD_MAX_OUTPUT_LINES;
    if (session->output_line_count < PACKAGE_BUILD_MAX_OUTPUT_LINES) {
        session->output_line_count++;
    } else {
        session->output_line_head = (session->output_line_head + 1) % PACKAGE_BUILD_MAX_OUTPUT_LINES;
    }
    bool whole = package_builder_copy_text(session->output_lines[slot], PACKAGE_BUILD_LINE_LEN,
                                           line);
    if (!whole || sentence_at >= strlen(session->output_lines[slot])) {
        mark = PACKAGE_BUILD_LINE_RAW;
    }
    session->output_marks[slot] = mark;
    session->output_sentence_at[slot] = mark == PACKAGE_BUILD_LINE_RAW ? 0u : sentence_at;
}

void package_builder_add_output_line(
    PackageBuildSession *session,
    const char *line
) {
    add_marked_output_line(session, line, PACKAGE_BUILD_LINE_RAW, 0u);
}

const char *package_builder_get_output_line(
    const PackageBuildSession *session,
    int index
) {
    if (!session || index < 0 || index >= session->output_line_count) return "";
    int slot = (session->output_line_head + index) % PACKAGE_BUILD_MAX_OUTPUT_LINES;
    return session->output_lines[slot];
}

PackageBuildLineMark package_builder_get_output_mark(
    const PackageBuildSession *session,
    int index,
    const char **sentence
) {
    if (sentence) *sentence = NULL;
    if (!session || index < 0 || index >= session->output_line_count) return PACKAGE_BUILD_LINE_RAW;
    int slot = (session->output_line_head + index) % PACKAGE_BUILD_MAX_OUTPUT_LINES;
    PackageBuildLineMark mark = session->output_marks[slot];
    if (mark == PACKAGE_BUILD_LINE_RAW) return PACKAGE_BUILD_LINE_RAW;
    if (sentence) *sentence = session->output_lines[slot] + session->output_sentence_at[slot];
    return mark;
}

float package_builder_compile_fraction(const PackageBuildSession *session) {
    if (!session || session->parts_total == 0 ||
        session->current_stage != PACKAGE_BUILD_STAGE_COMPILE) {
        return -1.0f;
    }
    return (float)session->parts_completed / (float)session->parts_total;
}

const char *package_builder_speed_line(const PackageBuildSession *session) {
    if (!session || !session->is_building || session->speed_line[0] == '\0') return NULL;
    return session->speed_line;
}

static const struct {
    const char *key;
    const char *name;
} kBuildSpeeds[PACKAGE_BUILD_SPEED_COUNT] = {
    [PACKAGE_BUILD_SPEED_BALANCED] = {"balanced", "Balanced"},
    [PACKAGE_BUILD_SPEED_BACKGROUND] = {"background", "Background"},
    [PACKAGE_BUILD_SPEED_FASTEST] = {"fastest", "Fastest"},
};

static PackageBuildSpeed build_speed_or_default(PackageBuildSpeed speed) {
    return (int)speed >= 0 && speed < PACKAGE_BUILD_SPEED_COUNT ? speed
                                                                : PACKAGE_BUILD_SPEED_BALANCED;
}

const char *package_build_speed_key(PackageBuildSpeed speed) {
    return kBuildSpeeds[build_speed_or_default(speed)].key;
}

const char *package_build_speed_name(PackageBuildSpeed speed) {
    return kBuildSpeeds[build_speed_or_default(speed)].name;
}

bool package_build_speed_from_key(const char *key, PackageBuildSpeed *out) {
    if (!key || !out) return false;
    for (int i = 0; i < PACKAGE_BUILD_SPEED_COUNT; ++i) {
        if (strcmp(key, kBuildSpeeds[i].key) == 0) {
            *out = (PackageBuildSpeed)i;
            return true;
        }
    }
    return false;
}

PackageBuildSpeed package_build_speed_next(PackageBuildSpeed speed) {
    switch (build_speed_or_default(speed)) {
    case PACKAGE_BUILD_SPEED_BACKGROUND: return PACKAGE_BUILD_SPEED_BALANCED;
    case PACKAGE_BUILD_SPEED_BALANCED: return PACKAGE_BUILD_SPEED_FASTEST;
    default: return PACKAGE_BUILD_SPEED_BACKGROUND;
    }
}

NkProcessPriority package_build_speed_priority(PackageBuildSpeed speed) {
    return build_speed_or_default(speed) == PACKAGE_BUILD_SPEED_BACKGROUND
        ? NK_PROCESS_PRIORITY_LOW : NK_PROCESS_PRIORITY_NORMAL;
}

const char *package_builder_compile_notice(const PackageBuildSession *session) {
    if (!session || session->compile_notice[0] == '\0' ||
        session->current_stage != PACKAGE_BUILD_STAGE_COMPILE) {
        return NULL;
    }
    return session->compile_notice;
}

/* An output line has room for "[", the stage, "] ", the status, ": ", the message and the NUL
   (each field's size counts its own NUL): fails to compile if an event field outgrows it. */
typedef char package_build_line_holds_an_event[
    PACKAGE_BUILD_LINE_LEN >= sizeof(((PackageProgressEvent *)0)->stage) +
                              sizeof(((PackageProgressEvent *)0)->status) +
                              sizeof(((PackageProgressEvent *)0)->message) + 3u ? 1 : -1];

void package_builder_apply_event(
    PackageBuildSession *session,
    const PackageProgressEvent *event
) {
    if (!session || !event) return;

    /* A recorded failure is the session's outcome, and its stage says where the build
       failed: the card (a preflight refusal is "Build not started") and Copy details read
       it. The child still runs after its FAIL event, and its card waits for it to end
       (#4202), so a later event that is no failure does not move the stage; a later FAIL
       replaces the failure with its own stage, reason and code. */
    const bool keeps_failed_stage =
        session->is_failed && event->status_enum != PACKAGE_PROGRESS_STATUS_FAIL;
    if (event->stage[0] && !keeps_failed_stage) {
        safe_str_copy(session->current_stage_name, sizeof(session->current_stage_name), event->stage);
        session->current_stage = event->stage_enum;
    }
    /* The live message keeps the failure's words too (#4674): a later "Package ready."
       would contradict the failed stage until the card replaces the Build screen. */
    if (event->message[0] && !keeps_failed_stage) {
        package_builder_copy_text(session->current_message, sizeof(session->current_message),
                                  event->message);
    }
    if (event->item_id[0]) {
        safe_str_copy(session->current_item_id, sizeof(session->current_item_id), event->item_id);
        session->item_received_bytes = event->item_received_bytes;
        session->item_total_bytes = event->item_total_bytes;
        session->total_received_bytes = event->total_received_bytes;
        session->total_bytes = event->total_bytes;
    }
    if (event->error_code[0]) safe_str_copy(session->failure_code, sizeof(session->failure_code), event->error_code);
    if (event->speed[0]) safe_str_copy(session->speed_line, sizeof(session->speed_line), event->speed);
    if (event->install_complete) session->prerequisite_install_complete = true;
    if (event->parts_total > 0) {
        session->parts_completed = event->parts_completed;
        session->parts_total = event->parts_total;
        safe_str_copy(session->compile_notice, sizeof(session->compile_notice), event->notice);
    } else if (event->stage_enum == PACKAGE_BUILD_STAGE_COMPILE &&
               event->status_enum == PACKAGE_PROGRESS_STATUS_START) {
        /* A new compile phase has not counted its parts yet. */
        session->parts_completed = 0;
        session->parts_total = 0;
        session->compile_notice[0] = '\0';
    }

    /* A part count arrives once per finished object, on a RUNNING compile line (nk_cli.py's
       compile progress); the card's bar and message show it, so it would only push the
       meaningful lines out of the log. Any other line that carries a count, a warning, a
       failure or a stage the parser does not name (#4876), is still a line of the log. */
    if (event->parts_total == 0 || event->status_enum != PACKAGE_PROGRESS_STATUS_RUNNING ||
        event->stage_enum != PACKAGE_BUILD_STAGE_COMPILE) {
        /* The whole event: PACKAGE_BUILD_LINE_LEN holds the longest message an event
           carries, so no reason is cut here (nor split inside a character). The line is
           marked from the event itself, never read back from its text: only a stage the
           parser names, starting, passing or failing with a message, is a step shown
           with a mark; any other event (an unknown stage, one whose name holds "] ")
           stays as it is written. */
        char line_buf[PACKAGE_BUILD_LINE_LEN];
        PackageBuildLineMark mark = PACKAGE_BUILD_LINE_RAW;
        int prefix = snprintf(line_buf, sizeof(line_buf), "[%.31s] %.31s: ",
                              event->stage, event->status);
        if (prefix < 0) prefix = 0;
        (void)snprintf(line_buf + prefix, sizeof(line_buf) - (size_t)prefix, "%.*s",
                       (int)(sizeof(event->message) - 1u), event->message);
        if (event->stage_enum != PACKAGE_BUILD_STAGE_IDLE &&
            package_builder_stage_named(event->stage, strlen(event->stage)) == event->stage_enum &&
            event->message[0] != '\0' && event->message[0] != ' ' && event->message[0] != '\t') {
            if (event->status_enum == PACKAGE_PROGRESS_STATUS_START) {
                mark = PACKAGE_BUILD_LINE_STARTED;
            } else if (event->status_enum == PACKAGE_PROGRESS_STATUS_PASS) {
                mark = PACKAGE_BUILD_LINE_PASSED;
            } else if (event->status_enum == PACKAGE_PROGRESS_STATUS_FAIL) {
                mark = PACKAGE_BUILD_LINE_FAILED;
            }
        }
        add_marked_output_line(session, line_buf, mark, (size_t)prefix);
    }

    if (event->status_enum == PACKAGE_PROGRESS_STATUS_FAIL) {
        session->current_stage = PACKAGE_BUILD_STAGE_FAILED;
        session->is_failed = true;
        package_builder_copy_text(session->failure_boundary, sizeof(session->failure_boundary),
                                  event->message);
        /* The failure that ended the build names its own code, or none. */
        safe_str_copy(session->failure_code, sizeof(session->failure_code), event->error_code);
    } else if (!keeps_failed_stage && event->stage_enum == PACKAGE_BUILD_STAGE_PACKAGE &&
               event->status_enum == PACKAGE_PROGRESS_STATUS_PASS) {
        session->current_stage = PACKAGE_BUILD_STAGE_COMPLETE;
        session->is_complete = true;
    }
}

/* The most bytes an environment value takes as UTF-8: Windows allows 32767 UTF-16 units. */
#define BUILDER_ENV_UTF8_MAX (32767u * 3u + 1u)

/* Environment variable `name` as UTF-8, for the caller to free; NULL when it is unset, empty or
 * not text. The narrow getenv gives code-page bytes on Windows, which every file and process
 * function here refuses, so a PATH folder named after an account called José stopped every
 * build (#5558). */
static char *builder_env(const char *name) {
    char *value = (char *)malloc(BUILDER_ENV_UTF8_MAX);
    if (!value) return NULL;
    if (nk_platform_env_utf8(name, value, BUILDER_ENV_UTF8_MAX) != 1 || !value[0]) {
        free(value);
        return NULL;
    }
    return value;
}

/* Called with each "<PATH entry>/<name>" candidate; true ends the walk. */
typedef bool (*PathCandidateFn)(const char *candidate, void *context);

/* The one PATH walk: every entry in order, each name in order, until accept takes a
 * candidate. A PATH entry too long for a candidate path cannot name a usable tool. A
 * relative entry (".", "tools", an empty one on POSIX) is skipped: it names a folder
 * under whatever working directory the player was started from (a shortcut, a file
 * association, a terminal), so a program planted there would run (#3749), as the
 * working directory is never searched for tools/nk_cli.py either. */
static bool walk_path_candidates(const char *const *names, size_t name_count,
                                 PathCandidateFn accept, void *context) {
    char *path_env = builder_env("PATH");
    const char sep = nk_platform_path_list_separator();
    char *dir = path_env;
    bool accepted = false;
    while (dir && !accepted) {
        char *next = strchr(dir, sep);
        if (next) *next++ = '\0';
        if (nk_platform_path_is_absolute(dir) && strlen(dir) < NK_MAX_PATH) {
            for (size_t i = 0; i < name_count && !accepted; i++) {
                char candidate[NK_MAX_PATH * 2];
                int written = snprintf(candidate, sizeof(candidate), "%.*s%c%s",
                                       NK_MAX_PATH - 1, dir,
                                       nk_platform_path_separator(), names[i]);
                accepted = written > 0 && (size_t)written < sizeof(candidate) &&
                           accept(candidate, context);
            }
        }
        dir = next;
    }
    free(path_env);
    return accepted;
}

typedef struct {
    char *out_path;
    size_t out_size;
    bool only_315;
    PackagePythonCheck *check; /* what the Python search found out; NULL for any other tool */
} PathScanOutput;

static bool accept_existing_candidate(const char *candidate, void *context) {
    PathScanOutput *out = (PathScanOutput *)context;
    if (!nk_platform_file_exists(candidate)) return false;
    if (!nk_platform_absolute_path(candidate, out->out_path, out->out_size)) {
        safe_str_copy(out->out_path, out->out_size, candidate);
    }
    return true;
}

/* Scan PATH for the first of names that exists as a file. Shared by the
 * interpreter and toolchain lookups: both must see exactly the PATH a spawned
 * build child would see, with no hidden fallback location. */
static bool scan_path_for_names(const char *const *names, size_t name_count,
                                char *out_path, size_t out_size) {
    PathScanOutput out = { out_path, out_size, false, NULL };
    return walk_path_candidates(names, name_count, accept_existing_candidate, &out);
}

/* The native test build sets a shorter bound: its hung-wrapper case then proves the
 * same bounded wait, termination and rejection without waiting out the production
 * bound twice on every run. Product builds keep the default. */
#ifndef PYTHON_VERSION_PROBE_TIMEOUT_MS
#define PYTHON_VERSION_PROBE_TIMEOUT_MS 10000
#endif

/* Keeps what the search says when no candidate works: a block over a wrong version over nothing
 * there, and the first of each, as candidates come in the order the build would use them. */
static void note_python_refusal(PackagePythonCheck *check, PackagePythonStatus status,
                                int spawn_error, const char *path) {
    if (status <= check->status) return;
    check->status = status;
    check->spawn_error = spawn_error;
    safe_str_copy(check->path, sizeof(check->path), path);
}

/* A PATH entry is only a usable Python if it can execute the same version
 * probe used by the package builder. Launch it directly (never through a
 * shell), and bound the wait so Store aliases or broken wrappers cannot hang
 * package discovery. The bound is generous because a real interpreter's first
 * start on a cold machine can spend seconds in antivirus scanning, and a false
 * rejection sends the user to an unneeded download; the Store alias fails at
 * once, so the bound only matters for a hung wrapper. A refusal is noted in check. */
static bool python_candidate_runs_required_version(const char *executable_path,
                                                   bool only_315, PackagePythonCheck *check) {
    static const char *probe_315 =
        "import sys, sysconfig; sys.exit(sys.implementation.name != 'cpython' or "
        "sysconfig.get_platform().startswith('mingw') or "
        "sys.version_info[:2] != (3, 15))";
    static const char *probe_314_or_315 =
        "import sys, sysconfig; sys.exit(sys.implementation.name != 'cpython' or "
        "sysconfig.get_platform().startswith('mingw') or "
        "not ((3, 14) <= sys.version_info[:2] <= (3, 15)))";
    const char *probe = only_315 ? probe_315 : probe_314_or_315;
    NkProcessHandle process = {0};
    char log_path[NK_MAX_PATH];
    /* -I: -c alone looks for modules in the current folder first, so a sysconfig.py there would run.
     * Not on Android, where the app's own Python finds its library through PYTHONHOME, which -I
     * ignores. */
    const char *isolated[] = { executable_path, "-I", "-c", probe, NULL };
    const char *plain[] = { executable_path, "-c", probe, NULL };
    const char *const *argv = nk_platform_host_kind() == NK_HOST_ANDROID ? plain : isolated;
    if (!executable_path || !executable_path[0]) return false;
    if (!package_builder_developer_log_path(log_path, sizeof(log_path)) ||
        !nk_platform_spawn_tool(executable_path, argv, NULL, NULL,
                                log_path, &process)) {
        const bool blocked = nk_platform_spawn_block(process.spawn_error) != NK_SPAWN_BLOCK_NONE;
        note_python_refusal(check, blocked ? PACKAGE_PYTHON_BLOCKED : PACKAGE_PYTHON_WRONG_VERSION,
                            process.spawn_error, executable_path);
        return false;
    }

    int exit_code = nk_platform_wait_process(&process,
                                             PYTHON_VERSION_PROBE_TIMEOUT_MS);
    if (exit_code < 0 && process.is_active) {
        nk_platform_terminate_process(&process);
    }
    nk_platform_close_process(&process);
    if (exit_code != 0) {
        note_python_refusal(check, PACKAGE_PYTHON_WRONG_VERSION, 0, executable_path);
    }
    return exit_code == 0;
}

static bool accept_python_candidate(const char *candidate, bool only_315,
                                    char *out_path, size_t out_size, PackagePythonCheck *check) {
    char resolved[NK_MAX_PATH * 2];
    if (!candidate || !candidate[0] || !out_path || out_size == 0 ||
        !nk_platform_file_exists(candidate)) {
        return false;
    }
    if (!nk_platform_absolute_path(candidate, resolved, sizeof(resolved))) {
        size_t candidate_len = strlen(candidate);
        if (candidate_len >= sizeof(resolved)) return false;
        memcpy(resolved, candidate, candidate_len + 1);
    }
    if (!python_candidate_runs_required_version(resolved, only_315, check)) return false;
    size_t resolved_len = strlen(resolved);
    if (resolved_len >= out_size) return false;
    memcpy(out_path, resolved, resolved_len + 1);
    return true;
}

static bool accept_python_path_candidate(const char *candidate, void *context) {
    PathScanOutput *out = (PathScanOutput *)context;
    return accept_python_candidate(candidate, out->only_315, out->out_path, out->out_size,
                                   out->check);
}

/* Unlike the file-existence scan above, Python discovery keeps walking PATH after an
 * unusable entry (including the Windows Store alias). */
static bool scan_path_for_python(bool only_315, char *out_path, size_t out_size,
                                 PackagePythonCheck *check) {
#if defined(_WIN32) || defined(_WIN64)
    static const char *const kNames315[] = { "python3.exe", "python.exe" };
    static const char *const kNamesAny[] = { "python3.exe", "python.exe" };
#else
    /* Linux distributions install each CPython beside the others under its versioned
     * name (deadsnakes on Ubuntu, Fedora, Arch, Debian), and python3 is often an
     * older one, so each pass also looks for the name of the version it accepts. */
    static const char *const kNames315[] = { "python3.15", "python3", "python" };
    static const char *const kNamesAny[] = { "python3.14", "python3", "python" };
#endif
    PathScanOutput out = { out_path, out_size, only_315, check };
    return walk_path_candidates(only_315 ? kNames315 : kNamesAny,
                                only_315 ? sizeof(kNames315) / sizeof(kNames315[0])
                                         : sizeof(kNamesAny) / sizeof(kNamesAny[0]),
                                accept_python_path_candidate, &out);
}

/* The PYTHON value. On a host whose paths use '/' (POSIX), a bare name (no '/')
 * is looked up on PATH, as a shell would run it; a value with a '/' is a path.
 * Windows reads the value as a path, as before. Both are version-probed. */
static bool accept_python_env_value(const char *value, char *out_path, size_t out_size,
                                    PackagePythonCheck *check) {
    if (nk_platform_path_separator() == '/' && !strchr(value, '/')) {
        const char *const names[] = { value };
        PathScanOutput out = { out_path, out_size, false, check };
        return walk_path_candidates(names, 1, accept_python_path_candidate, &out);
    }
    return accept_python_candidate(value, false, out_path, out_size, check);
}

/* One search over PYTHON, the MSYS2 locations, PATH and the POSIX fallbacks,
 * accepting only CPython 3.15 when only_315 is set. */
static bool find_python_pass(bool only_315, char *out_path, size_t out_size,
                             PackagePythonCheck *check) {
    bool ignore_external_python = false;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    /* Let player regression tests model a clean account on a tool-equipped host. */
    const char *isolate_python = getenv("NAKAGAWA_PLAYER_UI_TEST_NO_HOST_PYTHON");
    ignore_external_python = isolate_python && strcmp(isolate_python, "1") == 0;
#endif

    /* 1. Check PYTHON environment variable. An explicit choice wins over the
     * 3.15-first search, so it accepts 3.14 as well. */
    char *env_py = ignore_external_python ? NULL : builder_env("PYTHON");
    const bool env_py_accepted =
        env_py && accept_python_env_value(env_py, out_path, out_size, check);
    free(env_py);
    if (env_py_accepted) return true;

#if defined(_WIN32) || defined(_WIN64)
    /* 2. Check standard MSYS2 UCRT64 toolchain locations */
    static const char *kWinCandidates[] = {
        "C:\\msys64\\ucrt64\\bin\\python3.exe",
        "C:\\msys64\\ucrt64\\bin\\python.exe",
        "C:/msys64/ucrt64/bin/python3.exe",
        "C:/msys64/ucrt64/bin/python.exe"
    };
    for (size_t i = 0; !ignore_external_python &&
                        i < sizeof(kWinCandidates) / sizeof(kWinCandidates[0]); i++) {
        if (accept_python_candidate(kWinCandidates[i], only_315, out_path, out_size, check)) {
            return true;
        }
    }
#endif

    /* 3. Scan PATH (POSIX: the pass's versioned name, then python3 / python) */
    if (scan_path_for_python(only_315, out_path, out_size, check)) return true;

#if !defined(_WIN32) && !defined(_WIN64)
    /* The same names as the PATH scan, in the usual system folders. */
    static const char *kPosix315[] = {
        "/usr/bin/python3.15",
        "/usr/local/bin/python3.15",
        "/usr/bin/python3",
        "/usr/local/bin/python3",
        "/usr/bin/python"
    };
    static const char *kPosixAny[] = {
        "/usr/bin/python3.14",
        "/usr/local/bin/python3.14",
        "/usr/bin/python3",
        "/usr/local/bin/python3",
        "/usr/bin/python"
    };
    static const char *kMac315[] = {
        "/opt/homebrew/bin/python3.15",
        "/usr/local/bin/python3.15",
        "/opt/homebrew/bin/python3",
        "/usr/local/bin/python3",
        "/usr/bin/python3"
    };
    static const char *kMacAny[] = {
        "/opt/homebrew/bin/python3.14",
        "/usr/local/bin/python3.14",
        "/opt/homebrew/bin/python3",
        "/usr/local/bin/python3",
        "/usr/bin/python3"
    };
    const bool is_macos = nk_platform_host_kind() == NK_HOST_MACOS;
    const char *const *kPosixCandidates = is_macos
        ? (only_315 ? kMac315 : kMacAny)
        : (only_315 ? kPosix315 : kPosixAny);
    const size_t posix_count = is_macos
        ? (only_315 ? sizeof(kMac315) / sizeof(kMac315[0])
                    : sizeof(kMacAny) / sizeof(kMacAny[0]))
        : (only_315 ? sizeof(kPosix315) / sizeof(kPosix315[0])
                    : sizeof(kPosixAny) / sizeof(kPosixAny[0]));
    for (size_t i = 0; !ignore_external_python && i < posix_count; i++) {
        if (accept_python_candidate(kPosixCandidates[i], only_315, out_path, out_size, check)) {
            return true;
        }
    }
#endif

    return false;
}

/* A host with a bundled tool folder (Android: the app's native library folder,
 * nk_platform_get_tool_dir) runs only the programs in it (nk_platform_spawn_tool),
 * so the one Python a package build can use there is the app's own CPython 3.15
 * launcher in that folder. PYTHON, PATH and the per-user prerequisites are not
 * searched: nothing they name could start. */
#define PACKAGE_BUILDER_BUNDLED_PYTHON "libnk_python.so"

static bool find_bundled_python(const char *tool_dir, char *out_path, size_t out_size,
                                PackagePythonCheck *check) {
    char candidate[NK_MAX_PATH + sizeof(PACKAGE_BUILDER_BUNDLED_PYTHON) + 1];
    int n = snprintf(candidate, sizeof(candidate), "%s/%s", tool_dir,
                     PACKAGE_BUILDER_BUNDLED_PYTHON);
    return n > 0 && (size_t)n < sizeof(candidate) &&
           accept_python_candidate(candidate, true, out_path, out_size, check);
}

/* package_builder_find_python's search, adding what refused its candidates to check. */
static bool find_host_python(char *out_path, size_t out_size, PackagePythonCheck *check) {
    char tool_dir[NK_MAX_PATH];
    if (nk_platform_get_tool_dir(tool_dir, sizeof(tool_dir))) {
        return find_bundled_python(tool_dir, out_path, out_size, check);
    }

    /* CPython 3.15 is the documented default, so search every location for it
     * first. A 3.14 interpreter is accepted only when no runnable 3.15 exists;
     * otherwise an MSYS2 3.14 earlier on PATH would win over the 3.15 install. */
    if (find_python_pass(true, out_path, out_size, check)) return true;
    return find_python_pass(false, out_path, out_size, check);
}

static void python_check_begin(PackagePythonCheck *check) {
    memset(check, 0, sizeof(*check));
    check->status = PACKAGE_PYTHON_MISSING;
}

bool package_builder_find_python(char *out_path, size_t out_size) {
    PackagePythonCheck check;
    if (!out_path || out_size == 0) return false;
    out_path[0] = '\0';
    python_check_begin(&check);
    return find_host_python(out_path, out_size, &check);
}

/* "<root>/<relative>" into out; false when it does not fit. */
static bool device_tool_join(char *out, size_t out_size, const char *root, const char *relative) {
    int n = snprintf(out, out_size, "%s/%s", root, relative);
    return n > 0 && (size_t)n < out_size;
}

static bool device_tool_file(char *out, size_t out_size, const char *root, const char *relative) {
    return device_tool_join(out, out_size, root, relative) && nk_platform_file_exists(out);
}

bool package_builder_device_tools_at(const char *tool_dir, const char *toolchain_dir,
                                     PackageDeviceTools *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (!tool_dir || !tool_dir[0] || !toolchain_dir || !toolchain_dir[0]) return false;
    /* clang and lld are started by libnk_cc.so and libnk_ld.so from the same folder, so a
       toolchain without them is no toolchain, however complete the rest is. */
    static const char *const kPrograms[] = {
        "libnk_clang.so", "libnk_lld.so", "libnk_ld.so", "libSDL3.so",
    };
    char scratch[NK_MAX_PATH];
    for (size_t i = 0; i < sizeof(kPrograms) / sizeof(kPrograms[0]); i++) {
        if (!device_tool_file(scratch, sizeof(scratch), tool_dir, kPrograms[i])) return false;
    }
    static const char *const kFolders[] = { "sysroot", "clang-resource", "python" };
    for (size_t i = 0; i < sizeof(kFolders) / sizeof(kFolders[0]); i++) {
        if (!device_tool_join(scratch, sizeof(scratch), toolchain_dir, kFolders[i]) ||
            !nk_platform_dir_exists(scratch)) return false;
    }
    PackageDeviceTools tools;
    memset(&tools, 0, sizeof(tools));
    bool ok =
        device_tool_file(tools.python_path, sizeof(tools.python_path), tool_dir,
                         PACKAGE_BUILDER_BUNDLED_PYTHON) &&
        device_tool_file(tools.cc_path, sizeof(tools.cc_path), tool_dir, "libnk_cc.so") &&
        device_tool_file(tools.make_path, sizeof(tools.make_path), tool_dir, "libnk_make.so") &&
        device_tool_file(tools.cli_path, sizeof(tools.cli_path), toolchain_dir,
                         "build-tree/source/tools/nk_cli.py") &&
        device_tool_join(tools.sdl3_include, sizeof(tools.sdl3_include), toolchain_dir,
                         "sdl3-include") &&
        device_tool_file(scratch, sizeof(scratch), tools.sdl3_include, "SDL3/SDL_version.h") &&
        device_tool_file(scratch, sizeof(scratch), tools.sdl3_include, "SDL3_ttf/SDL_ttf.h") &&
        device_tool_file(scratch, sizeof(scratch), tools.sdl3_include,
                         "SDL3_ttf/SDL_textengine.h");
    if (!ok || strlen(tool_dir) >= sizeof(tools.sdl3_libdir)) return false;
    memcpy(tools.sdl3_libdir, tool_dir, strlen(tool_dir) + 1);
    *out = tools;
    return true;
}

bool package_builder_device_tools(PackageDeviceTools *out) {
    if (out) memset(out, 0, sizeof(*out));
    char tool_dir[NK_MAX_PATH];
    if (!nk_platform_get_tool_dir(tool_dir, sizeof(tool_dir))) return false;
    return package_builder_device_tools_at(tool_dir, getenv(PACKAGE_DEVICE_TOOLCHAIN_ENV), out);
}

PackageBuildHere package_builder_build_here(NkHostKind host, const char *tool_dir,
                                            const char *toolchain_dir) {
    if (host != NK_HOST_ANDROID) return PACKAGE_BUILD_HERE_YES;
    if (!tool_dir || !tool_dir[0]) return PACKAGE_BUILD_HERE_UNKNOWN;
    PackageDeviceTools tools;
    return package_builder_device_tools_at(tool_dir, toolchain_dir, &tools)
               ? PACKAGE_BUILD_HERE_YES
               : PACKAGE_BUILD_HERE_NO;
}

bool package_builder_build_available_here(void) {
    const NkHostKind host = nk_platform_host_kind();
    if (host != NK_HOST_ANDROID) return true;
    /* Asked by every frame of a screen that offers a build. A found answer is kept: the files
       do not change while the player runs. A lookup that failed is tried again next time.
       Two threads that ask at once find the same. */
    static atomic_int answer = PACKAGE_BUILD_HERE_UNKNOWN;
    int known = atomic_load(&answer);
    if (known == PACKAGE_BUILD_HERE_UNKNOWN) {
        char tool_dir[NK_MAX_PATH];
        if (!nk_platform_get_tool_dir(tool_dir, sizeof(tool_dir))) tool_dir[0] = '\0';
        known = package_builder_build_here(host, tool_dir,
                                           getenv(PACKAGE_DEVICE_TOOLCHAIN_ENV));
        atomic_store(&answer, known);
    }
    return known == PACKAGE_BUILD_HERE_YES;
}

/* Append "<root>/<rel>" unless root is empty, the slots are full or the path does not fit. */
static void cli_add_rooted(char out[][NK_MAX_PATH], int *count, int max_out,
                           const char *root, const char *rel) {
    if (!root || !root[0] || *count >= max_out) return;
    size_t len = strlen(root);
    bool has_sep = root[len - 1] == '/' || root[len - 1] == '\\';
    int written = snprintf(out[*count], NK_MAX_PATH, "%s%s%s", root, has_sep ? "" : "/", rel);
    if (written > 0 && written < NK_MAX_PATH) (*count)++;
}

int package_builder_cli_candidate_paths(
    const char *install_root,
    const char *override_root,
    char out[][NK_MAX_PATH],
    int max_out
) {
    if (!out || max_out <= 0) return 0;
    int count = 0;

    /* 1. Explicit override wins (NK_INSTALL_ROOT: the folder containing tools/). */
    cli_add_rooted(out, &count, max_out, override_root, "tools/nk_cli.py");
    /* 2. The executable's own folder: a checkout runs as <checkout>/build/, a
     *    packaged player may carry tools/ beside nakagawa_player.exe. */
    cli_add_rooted(out, &count, max_out, install_root, "tools/nk_cli.py");
    /* 3. One level above the executable: <checkout>/build/../tools. */
    cli_add_rooted(out, &count, max_out, install_root, "../tools/nk_cli.py");
    /* 4. The documented v0.0.1 release layout: bin/ beside source/, and the
     *    public source export carries tools/nk_cli.py. */
    cli_add_rooted(out, &count, max_out, install_root, "../source/tools/nk_cli.py");
    /* The working directory is never searched: the player is started from shortcuts,
     * file associations and terminals in any folder, and a tools/nk_cli.py planted
     * there would run as Python code (audit 2026-11-17, like the DLL search
     * hardening in main). */
    return count;
}

bool package_builder_find_cli(const char *install_root, char *out_path, size_t out_size) {
    if (!out_path || out_size == 0) return false;
    out_path[0] = '\0';

    char *override_root = builder_env("NK_INSTALL_ROOT");
    char candidates[PACKAGE_BUILDER_CLI_MAX_CANDIDATES][NK_MAX_PATH];
    int count = package_builder_cli_candidate_paths(
        install_root, override_root, candidates, PACKAGE_BUILDER_CLI_MAX_CANDIDATES);
    free(override_root);
    for (int i = 0; i < count; i++) {
        if (nk_platform_file_exists(candidates[i])) {
            if (nk_platform_absolute_path(candidates[i], out_path, out_size)) return true;
            safe_str_copy(out_path, out_size, candidates[i]);
            return true;
        }
    }
    return false;
}

bool package_builder_find_shipped_cli(const char *install_root, char *out_path, size_t out_size) {
    char package[NK_MAX_PATH];
    if (package_builder_find_cli(install_root, out_path, out_size)) return true;
    return out_path && out_size && package_builder_tools_packed(install_root) &&
           unpack_package_root(install_root, package, sizeof(package)) &&
           bundle_join(out_path, out_size, package, "source/tools/nk_cli.py");
}

void package_builder_describe_cli_not_found(const char *install_root,
                                            char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    /* Trim a trailing separator so the shown locations read cleanly. */
    char root[NK_MAX_PATH];
    if (install_root && install_root[0]) {
        safe_str_copy(root, sizeof(root), install_root);
        size_t len = strlen(root);
        while (len > 1 && (root[len - 1] == '/' || root[len - 1] == '\\')) {
            root[--len] = '\0';
        }
    } else {
        safe_str_copy(root, sizeof(root), "the player folder");
    }
    snprintf(out, out_size,
             "tools/nk_cli.py was not found. Searched, in order: the NK_INSTALL_ROOT "
             "environment variable, %s/tools, %s/../tools, %s/../source/tools (the "
             "release layout). Fix: run the player built in a Nakagawa Recomp source "
             "checkout (its build folder), keep a tools folder beside "
             "nakagawa_player.exe, or set NK_INSTALL_ROOT to the folder that contains "
             "tools/ (for example the release's source folder).",
             root, root, root);
}

bool package_builder_find_tool(const char *name, char *out_path, size_t out_size) {
    if (!name || !name[0] || !out_path || out_size == 0) return false;
    out_path[0] = '\0';

#if defined(_WIN32) || defined(_WIN64)
    char exe_name[NK_MAX_PATH + 8];
    const char *names[2];
    size_t name_count;
    if (strlen(name) > 4 && strcmp(name + strlen(name) - 4, ".exe") == 0) {
        names[0] = name;
        name_count = 1;
    } else {
        snprintf(exe_name, sizeof(exe_name), "%s.exe", name);
        names[0] = exe_name;
        names[1] = name;
        name_count = 2;
    }
#else
    const char *names[2];
    size_t name_count;
    if (nk_platform_host_kind() == NK_HOST_MACOS && strcmp(name, "make") == 0) {
        /* macOS ships GNU Make 3.81 as /usr/bin/make; Homebrew installs GNU Make 4+ as gmake. */
        names[0] = "gmake";
        names[1] = "make";
        name_count = 2;
    } else if (nk_platform_host_kind() == NK_HOST_MACOS && strcmp(name, "gcc") == 0) {
        names[0] = "gcc";
        names[1] = "clang";
        name_count = 2;
    } else {
        names[0] = name;
        name_count = 1;
    }
#endif
    return scan_path_for_names(names, name_count, out_path, out_size);
}

static bool builder_resolve_toolchain_bin(const char *prerequisites_root,
                                          const char *data_root,
                                          const char *path_env,
                                          const char *msys_hint,
                                          const char *msys_default_prefix,
                                          char *out, size_t out_size, bool *downloaded,
                                          bool *download_path_not_one_entry);

bool package_builder_find_tool_in_root(const char *name, const char *data_root,
                                       char *out_path, size_t out_size) {
    if (out_path && out_size) out_path[0] = '\0';
#if defined(_WIN32) || defined(_WIN64)
    if (name && name[0] && data_root && data_root[0] && out_path && out_size) {
        char executable[NK_MAX_PATH];
        int n = snprintf(executable, sizeof(executable),
                         "%s%cprerequisites%cmsys64%cucrt64%cbin%c%s.exe", data_root,
                         nk_platform_path_separator(), nk_platform_path_separator(),
                         nk_platform_path_separator(), nk_platform_path_separator(),
                         nk_platform_path_separator(), name);
        /* #4205: a data folder whose path has the PATH list separator (';') cannot
           be one PATH entry, so the build resolver never selects its download and
           the child cannot run it. Do not count its tools as available here; the
           lookups below still find a developer toolchain to fall back on. */
        if (n > 0 && (size_t)n < sizeof(executable) && nk_platform_file_exists(executable) &&
            strchr(executable, nk_platform_path_list_separator()) == NULL) {
            if (nk_platform_absolute_path(executable, out_path, out_size)) return true;
            safe_str_copy(out_path, out_size, executable);
            return true;
        }
    }
    /* #4714: with no usable download, the build puts a system MSYS2 UCRT64 bin first on
       PATH, found on PATH, through MSYS_PATH or at the default install, so a tool there is
       one the build runs. The same lookup the build makes, so the two agree. */
    if (name && name[0] && out_path && out_size) {
        char bin[NK_MAX_PATH];
        char executable[NK_MAX_PATH];
        bool downloaded = false;
        char *path_env = builder_env("PATH");
        char *msys_hint = builder_env("MSYS_PATH");
        const bool resolved = builder_resolve_toolchain_bin(
            NULL, data_root, path_env, msys_hint, package_builder_msys_default_prefix, bin,
            sizeof(bin), &downloaded, NULL);
        free(path_env);
        free(msys_hint);
        if (resolved && !downloaded) {
            int n = snprintf(executable, sizeof(executable), "%s%c%s.exe", bin,
                             nk_platform_path_separator(), name);
            if (n > 0 && (size_t)n < sizeof(executable) && nk_platform_file_exists(executable)) {
                if (nk_platform_absolute_path(executable, out_path, out_size)) return true;
                safe_str_copy(out_path, out_size, executable);
                return true;
            }
        }
    }
#else
    /* Nothing is ever downloaded into the per-user root here, and the build
       child gets no PATH entry for it (package_builder_start adds one only for
       the Windows download), so a tool found there would be one the build
       cannot run. */
    (void)data_root;
#endif
    return package_builder_find_tool(name, out_path, out_size);
}

const char *package_builder_make_tool_name(void) {
#if defined(_WIN32) || defined(_WIN64)
    return "mingw32-make";
#else
    return "make";
#endif
}

#ifdef NK_PLAYER_STATE_TEST_SEAMS
bool package_builder_test_download_available;
#endif

bool package_builder_toolchain_download_available(void) {
#if defined(_WIN32) || defined(_WIN64)
    return true;
#elif defined(NK_PLAYER_STATE_TEST_SEAMS)
    return package_builder_test_download_available;
#else
    return false;
#endif
}

bool package_builder_system_read_only(void) {
    return nk_platform_host_kind() == NK_HOST_LINUX && package_builder_folder_read_only("/usr");
}

#if defined(_WIN32) || defined(_WIN64)
#define PACKAGE_BUNDLE_EXE ".exe"
#else
#define PACKAGE_BUNDLE_EXE ""
#endif

static bool bundled_tool_path(const char *bundle_root, const char *relative,
                              char *out_path, size_t out_size) {
    char candidate[NK_MAX_PATH];
    if (!bundle_join(candidate, sizeof(candidate), bundle_root, relative) ||
        !nk_platform_file_exists(candidate) || strlen(candidate) >= out_size) return false;
    memcpy(out_path, candidate, strlen(candidate) + 1);
    return true;
}

bool package_builder_release_install(const char *install_root) {
    char beside[2][NK_MAX_PATH];
    int count = 0;
    if (!package_builder_toolchain_download_available() || !install_root || !install_root[0]) {
        return false;
    }
    cli_add_rooted(beside, &count, 2, install_root, "../source/tools/nk_cli.py");
    cli_add_rooted(beside, &count, 2, install_root, "../source.zip"); /* a ZIP that holds it packed (#4266) */
    return (count > 0 && nk_platform_file_exists(beside[0])) ||
           (count > 1 && nk_platform_file_exists(beside[1]));
}

static bool find_python_in_root(const char *install_root, const char *data_root,
                                char *out_path, size_t out_size, PackagePythonCheck *check) {
    char candidate[NK_MAX_PATH];
    char tool_dir[NK_MAX_PATH];
    /* 1. The release's own pinned CPython in prereqs/ beside bin/ (#1285). A host with a
     * bundled tool folder (Android) runs only the programs in it, so the release tree never
     * applies there, as in package_builder_resolve_bundled_tools. */
    if (!nk_platform_get_tool_dir(tool_dir, sizeof(tool_dir)) && install_root && install_root[0] &&
        package_builder_bundled_prerequisites_root(install_root, candidate, sizeof(candidate)) &&
        nk_platform_dir_exists(candidate)) {
        char python[NK_MAX_PATH];
        if (bundled_tool_path(candidate, "python/python" PACKAGE_BUNDLE_EXE, python,
                              sizeof(python)) &&
            accept_python_candidate(python, true, out_path, out_size, check)) {
            return true;
        }
    }
    /* 2. The pinned CPython the player downloaded into its own data folder. */
    if (data_root && data_root[0]) {
        int n = snprintf(candidate, sizeof(candidate), "%s%cprerequisites%cpython%cpython.exe",
                         data_root, nk_platform_path_separator(),
                         nk_platform_path_separator(), nk_platform_path_separator());
        if (n > 0 && (size_t)n < sizeof(candidate) &&
            accept_python_candidate(candidate, true, out_path, out_size, check)) {
            return true;
        }
    }
    /* 3. A release install stops here (#3749): PYTHON, the system MSYS2 folder and PATH
     * are not its own, and even the version probe would start what they name. */
    if (package_builder_release_install(install_root)) return false;
    return find_host_python(out_path, out_size, check);
}

PackagePythonStatus package_builder_check_python_in_root(const char *install_root,
                                                         const char *data_root, char *out_path,
                                                         size_t out_size,
                                                         PackagePythonCheck *check) {
    python_check_begin(check);
    if (!out_path || out_size == 0) return check->status;
    out_path[0] = '\0';
    if (find_python_in_root(install_root, data_root, out_path, out_size, check)) {
        memset(check, 0, sizeof(*check));   /* the first that works wins over any refusal */
    }
    return check->status;
}

bool package_builder_find_python_in_root(const char *install_root, const char *data_root,
                                        char *out_path, size_t out_size) {
    PackagePythonCheck check;
    return package_builder_check_python_in_root(install_root, data_root, out_path, out_size,
                                                &check) == PACKAGE_PYTHON_OK;
}

PackageBundleStatus package_builder_resolve_bundled_tools(const char *install_root,
                                                          const char *cli_path,
                                                          PackageBundledTools *out) {
    if (!out) return PACKAGE_BUNDLE_ABSENT;
    memset(out, 0, sizeof(*out));
    /* A host with a bundled tool folder (Android) runs only the programs in it, so a
       release zip's prereqs/ tree cannot apply there: the app's own folder is its bundle,
       and package_builder_find_python looks there. */
    char tool_dir[NK_MAX_PATH];
    if (nk_platform_get_tool_dir(tool_dir, sizeof(tool_dir)) ||
        !package_builder_bundled_prerequisites_root(install_root, out->root, sizeof(out->root)) ||
        !nk_platform_dir_exists(out->root)) {
        out->root[0] = '\0';
        out->status = PACKAGE_BUNDLE_ABSENT;
        return out->status;
    }
    PackagePrerequisiteList *pinned = (PackagePrerequisiteList *)malloc(sizeof(*pinned));
    char manifest_error[256] = "";
    if (!pinned || !package_builder_load_prerequisites(cli_path, pinned, manifest_error,
                                                       sizeof(manifest_error))) {
        snprintf(out->error, sizeof(out->error),
                 "PREREQUISITE_BUNDLE_INVALID: the bundle cannot be checked without the pinned manifest. %s",
                 manifest_error[0] ? manifest_error : "Out of memory.");
        free(pinned);
        out->status = PACKAGE_BUNDLE_INVALID;
        return out->status;
    }
    out->status = package_builder_check_bundled_prerequisites(out->root, pinned, out->error,
                                                              sizeof(out->error));
    free(pinned);
    if (out->status != PACKAGE_BUNDLE_VALID) return out->status;

    char python_candidate[NK_MAX_PATH];
    char vulkan_file[NK_MAX_PATH];
    if (!bundled_tool_path(out->root, PACKAGE_GCC_PATH PACKAGE_BUNDLE_EXE,
                           out->gcc_path, sizeof(out->gcc_path))) {
        out->status = bundle_invalid(out->error, sizeof(out->error), "the bundled compiler is missing",
                                     PACKAGE_GCC_PATH PACKAGE_BUNDLE_EXE);
    } else if (!bundled_tool_path(out->root, PACKAGE_MAKE_PATH PACKAGE_BUNDLE_EXE,
                                  out->make_path, sizeof(out->make_path))) {
        out->status = bundle_invalid(out->error, sizeof(out->error), "the bundled make is missing",
                                     PACKAGE_MAKE_PATH PACKAGE_BUNDLE_EXE);
    } else if (!bundled_tool_path(out->root, PACKAGE_BUNDLE_VULKAN_HEADER, vulkan_file,
                                  sizeof(vulkan_file))) {
        /* A bundle build compiles and links against the bundle's Vulkan alone
           (package_builder_start pins VULKAN_SDK to it, #4199), so a bundle without
           it is refused here, by name, before any build starts. */
        out->status = bundle_invalid(out->error, sizeof(out->error),
                                     "the bundled Vulkan headers are missing",
                                     PACKAGE_BUNDLE_VULKAN_HEADER);
    } else if (!bundled_tool_path(out->root, PACKAGE_BUNDLE_VULKAN_IMPORT_LIB, vulkan_file,
                                  sizeof(vulkan_file))) {
        out->status = bundle_invalid(out->error, sizeof(out->error),
                                     "the bundled Vulkan loader import library is missing",
                                     PACKAGE_BUNDLE_VULKAN_IMPORT_LIB);
    } else if (!bundled_tool_path(out->root, "python/python" PACKAGE_BUNDLE_EXE,
                                  python_candidate, sizeof(python_candidate)) ||
               !accept_python_candidate(python_candidate, true, out->python_path,
                                        sizeof(out->python_path), &out->python_check)) {
        /* The pinned runtime is CPython 3.15; the same bounded probe as for an
           installed download decides whether it runs on this machine. */
        out->status = bundle_invalid(out->error, sizeof(out->error),
                                     "the bundled CPython 3.15 is missing or did not run",
                                     "python/python" PACKAGE_BUNDLE_EXE);
    }
    if (out->status != PACKAGE_BUNDLE_VALID) {
        out->python_path[0] = out->gcc_path[0] = out->make_path[0] = '\0';
    }
    return out->status;
}

bool package_builder_toolchain_missing(
    bool have_python, bool have_gcc, bool have_make, bool system_read_only,
    char *out_tool, size_t out_tool_size,
    char *out_message, size_t out_message_size
) {
    const char *tool = NULL;
    const char *fix = NULL;
    const char *make_tool = package_builder_make_tool_name();
    /* Where the missing tool was looked for; the same card text on every host but Android. */
    const char *where = "on PATH";
#if defined(_WIN32) || defined(_WIN64)
    const char *python_fix =
        "Install CPython 3.15 or 3.14 (see docs/SETUP.md) or set the PYTHON environment "
        "variable to the interpreter.";
    const char *gcc_fix =
        "Install the MSYS2 UCRT64 toolchain (mingw-w64-ucrt-x86_64-gcc) and put "
        "its bin directory on PATH.";
    const char *make_fix =
        "Install the MSYS2 UCRT64 toolchain (mingw-w64-ucrt-x86_64-make) and put "
        "its bin directory on PATH.";
    const char *source =
        "Use the player's build tools download prompt to install the Windows build tools.";
    const char *python_path_where = where;
#else
    const char *python_path_where = "on PATH (as python3.15, python3.14, python3 or python)";
    const char *python_fix =
        "Install CPython 3.15 or 3.14 (on Ubuntu 24.04, python3.15 from the deadsnakes PPA; "
        "see docs/LINUX_DEVELOPMENT.md) or set the PYTHON environment variable to the "
        "interpreter.";
    const char *gcc_fix =
        "Install GCC from your distribution's packages (on Ubuntu, build-essential) so that "
        "gcc is on PATH.";
    const char *make_fix =
        "Install GNU Make from your distribution's packages (on Ubuntu, build-essential) so "
        "that make is on PATH.";
    const char *source =
        "Nakagawa downloads build tools only on Windows; here it uses the ones your system "
        "provides.";
#endif
    if (system_read_only && nk_platform_host_kind() == NK_HOST_LINUX) {
        /* Ubuntu 24.04 is the oldest system the Linux archive supports, so what is built
           there needs no newer glibc than the system outside the container has. */
        python_fix = gcc_fix = make_fix =
            "This system's own files are read-only, so the usual package install does not work "
            "here. Build in a "
            "container instead: distrobox create --name nakagawa --image "
            "docker.io/library/ubuntu:24.04, then distrobox enter nakagawa.";
        source =
            "The other steps are in docs/SETUP.md, \"Build games on a read-only system\".";
    }
    /* Android text is chosen at run time (nk_platform_host_kind), so it compiles on every host. */
    const char *python_where = python_path_where;
    if (nk_platform_host_kind() == NK_HOST_ANDROID) {
        /* package_builder_find_python looks only for the app's own libnk_python.so in the
           native library folder here (PYTHON and PATH are not searched), and the app ships
           no CPython, compiler or make; gcc and make are still looked up on PATH. */
        python_fix =
            "Android runs only the programs an app ships in its native library folder, and "
            "this build of the app ships no CPython 3.15 there. PYTHON and PATH are not "
            "searched for it.";
        gcc_fix =
            "This build of the app ships no compiler, and Android has no package to install "
            "one from. gcc is looked for on PATH only.";
        make_fix =
            "This build of the app ships no make, and Android has no package to install one "
            "from. make is looked for on PATH only.";
        source =
            "Nakagawa downloads build tools only on Windows.";
        python_where = "in the app's native library folder (libnk_python.so)";
    }
    if (!have_python) {
        tool = "python";
        fix = python_fix;
        where = python_where;
    } else if (!have_gcc) {
        tool = "gcc";
        fix = gcc_fix;
    } else if (!have_make) {
        tool = make_tool;
        fix = make_fix;
    }
    if (!tool) {
        if (out_tool && out_tool_size) out_tool[0] = '\0';
        if (out_message && out_message_size) out_message[0] = '\0';
        return false;
    }
    if (out_tool && out_tool_size) snprintf(out_tool, out_tool_size, "%s", tool);
    if (out_message && out_message_size) {
        snprintf(out_message, out_message_size,
                 "BUILD_TOOLCHAIN_MISSING: %s was not found %s. The package build "
                 "runs python, gcc and %s, so it cannot start. %s %s",
                 tool, where, make_tool, fix, source);
    }
    return true;
}

/* ---- Build child PATH (#2278) ---------------------------------------------
 * Python, make and gcc must all come from one UCRT64 toolchain. A stray MinGW
 * (a Chocolatey one, say) ahead of MSYS2 on the user's PATH would otherwise win
 * for gcc while python still came from the MSYS2 fallback list. */

static bool builder_is_separator(char c) { return c == '/' || c == '\\'; }

static char builder_ascii_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

/* The last path component of dir, ignoring trailing separators. */
static const char *builder_last_component(const char *dir, size_t *len_out) {
    size_t end = strlen(dir);
    while (end > 0 && builder_is_separator(dir[end - 1])) end--;
    size_t begin = end;
    while (begin > 0 && !builder_is_separator(dir[begin - 1])) begin--;
    *len_out = end - begin;
    return dir + begin;
}

/* Whether dir's last component equals name (lower case), ignoring case. */
static bool builder_component_is(const char *dir, const char *name) {
    size_t len = 0;
    const char *last = builder_last_component(dir, &len);
    if (len != strlen(name)) return false;
    for (size_t i = 0; i < len; i++) {
        if (builder_ascii_lower(last[i]) != name[i]) return false;
    }
    return true;
}

/* Copy dir without its last component and trailing separators. False when
 * nothing is left or it does not fit. */
static bool builder_parent_dir(const char *dir, char *out, size_t out_size) {
    size_t len = 0;
    const char *last = builder_last_component(dir, &len);
    size_t keep = (size_t)(last - dir);
    while (keep > 0 && builder_is_separator(dir[keep - 1])) keep--;
    if (keep == 0 || keep >= out_size) return false;
    memcpy(out, dir, keep);
    out[keep] = '\0';
    return true;
}

/* A system UCRT64 prefix: bin/gcc.exe plus include/SDL3/SDL.h, the pair
 * sdl3-check needs from one toolchain. The headers tell a complete MSYS2 UCRT64
 * install from a bare MinGW; sdl3-check still validates the rest. */
static bool builder_ucrt64_prefix_usable(const char *prefix, char *bin_out, size_t bin_size) {
    char gcc[NK_MAX_PATH * 2];
    char header[NK_MAX_PATH * 2];
    const char sep = nk_platform_path_separator();
    int bin_len = snprintf(bin_out, bin_size, "%s%cbin", prefix, sep);
    if (bin_len < 0 || (size_t)bin_len >= bin_size) return false;
    int g = snprintf(gcc, sizeof(gcc), "%s%cgcc.exe", bin_out, sep);
    int h = snprintf(header, sizeof(header), "%s%cinclude%cSDL3%cSDL.h", prefix, sep, sep, sep);
    return g > 0 && (size_t)g < sizeof(gcc) && h > 0 && (size_t)h < sizeof(header) &&
           nk_platform_file_exists(gcc) && nk_platform_file_exists(header);
}

/* hint is a UCRT64 prefix or its bin folder. */
static bool builder_ucrt64_from_hint(const char *hint, char *bin_out, size_t bin_size) {
    if (!hint || !hint[0] || strlen(hint) >= NK_MAX_PATH) return false;
    char prefix[NK_MAX_PATH];
    if (builder_component_is(hint, "bin")) {
        if (!builder_parent_dir(hint, prefix, sizeof(prefix))) return false;
    } else {
        safe_str_copy(prefix, sizeof(prefix), hint);
    }
    return builder_ucrt64_prefix_usable(prefix, bin_out, bin_size);
}

/* A tool-root bin (bundle or download) counts when its gcc.exe exists. */
static bool builder_root_bin_has_gcc(const char *bin) {
    char gcc[NK_MAX_PATH * 2];
    int n = snprintf(gcc, sizeof(gcc), "%s%cgcc.exe", bin, nk_platform_path_separator());
    return n > 0 && (size_t)n < sizeof(gcc) && nk_platform_file_exists(gcc);
}

/* Report the download choice from the same lookup that selects gcc. */
static bool builder_resolve_toolchain_bin(const char *prerequisites_root,
                                          const char *data_root,
                                          const char *path_env,
                                          const char *msys_hint,
                                          const char *msys_default_prefix,
                                          char *out, size_t out_size, bool *downloaded,
                                          bool *download_path_not_one_entry) {
    if (downloaded) *downloaded = false;
    if (download_path_not_one_entry) *download_path_not_one_entry = false;
    if (!out || out_size == 0) return false;
    out[0] = '\0';

    char bin[NK_MAX_PATH];
    const char sep = nk_platform_path_separator();
    if (prerequisites_root && prerequisites_root[0]) {
        /* A verified release bundle (#1285) alone decides: a bundle without its
           gcc is not quietly swapped for another toolchain. */
        int n = snprintf(bin, sizeof(bin), "%s%cmsys64%cucrt64%cbin", prerequisites_root, sep,
                         sep, sep);
        if (n <= 0 || (size_t)n >= sizeof(bin) || !builder_root_bin_has_gcc(bin)) return false;
    } else {
        bool found = false;
        if (data_root && data_root[0]) {
            int n = snprintf(bin, sizeof(bin), "%s%cprerequisites%cmsys64%cucrt64%cbin",
                             data_root, sep, sep, sep, sep);
            found = n > 0 && (size_t)n < sizeof(bin) && builder_root_bin_has_gcc(bin);
            if (found && strchr(bin, nk_platform_path_list_separator()) != NULL) {
                /* A path with the list separator cannot be one PATH entry: the child
                   would get two entries and could mix this toolchain with another. */
                found = false;
                if (download_path_not_one_entry) *download_path_not_one_entry = true;
            }
            if (downloaded) *downloaded = found;
        }
        /* A system MSYS2 UCRT64 install: a UCRT64 gcc already on PATH, then an
           explicit hint, then the default prefix, the order nk_doctor_checks.py
           uses. The PATH test is stricter than the doctor's: the doctor accepts
           any resolved gcc path containing "ucrt64", while this needs a bin folder
           whose parent folder is named exactly ucrt64. */
        if (!found && path_env && path_env[0]) {
            const char list_sep = nk_platform_path_list_separator();
            const char *entry = path_env;
            while (!found && entry && *entry) {
                const char *next = strchr(entry, list_sep);
                size_t len = next ? (size_t)(next - entry) : strlen(entry);
                char dir[NK_MAX_PATH];
                char parent[NK_MAX_PATH];
                if (len > 0 && len < sizeof(dir)) {
                    memcpy(dir, entry, len);
                    dir[len] = '\0';
                    found = builder_component_is(dir, "bin") &&
                            builder_parent_dir(dir, parent, sizeof(parent)) &&
                            builder_component_is(parent, "ucrt64") &&
                            builder_ucrt64_prefix_usable(parent, bin, sizeof(bin));
                }
                entry = next ? next + 1 : NULL;
            }
        }
        if (!found) {
            found = builder_ucrt64_from_hint(msys_hint, bin, sizeof(bin)) ||
                    builder_ucrt64_from_hint(msys_default_prefix, bin, sizeof(bin));
        }
        if (!found) return false;
    }
    if (strlen(bin) >= out_size) return false;
    safe_str_copy(out, out_size, bin);
    return true;
}

bool package_builder_resolve_toolchain_bin(const char *prerequisites_root,
                                           const char *data_root,
                                           const char *path_env,
                                           const char *msys_hint,
                                           const char *msys_default_prefix,
                                           char *out, size_t out_size) {
    return builder_resolve_toolchain_bin(prerequisites_root, data_root, path_env, msys_hint,
                                         msys_default_prefix, out, out_size, NULL, NULL);
}

/* Whether the per-user download's bin folder contains the PATH list separator (';'), so the
   resolver rejects a toolchain there as not one PATH entry (#4205). Downloaded or not: the
   player's preflight refuses before the build starts, and before it offers a download the
   build could not use (#4713), when no other toolchain is where the build looks. */
bool package_builder_download_path_not_one_entry(const char *data_root) {
    /* Only a host with the per-user download (Windows) can have downloaded tools. */
    if (!package_builder_toolchain_download_available()) return false;
    if (!data_root || !data_root[0]) return false;
    char bin[NK_MAX_PATH];
    const char sep = nk_platform_path_separator();
    int n = snprintf(bin, sizeof(bin), "%s%cprerequisites%cmsys64%cucrt64%cbin",
                     data_root, sep, sep, sep, sep);
    return n > 0 && (size_t)n < sizeof(bin) &&
           strchr(bin, nk_platform_path_list_separator()) != NULL;
}

bool package_builder_compose_build_path(const char *toolchain_bin, const char *path_env,
                                        char *out, size_t out_size) {
    if (!out || out_size == 0) return false;
    out[0] = '\0';
    if (!toolchain_bin || !toolchain_bin[0]) return false;
    const char list_sep = nk_platform_path_list_separator();
    int n = (path_env && path_env[0])
        ? snprintf(out, out_size, "%s%c%s", toolchain_bin, list_sep, path_env)
        : snprintf(out, out_size, "%s", toolchain_bin);
    if (n <= 0 || (size_t)n >= out_size) {
        out[0] = '\0';
        return false;
    }
    return true;
}

/* "<name>=<value>" into out; false when the value is empty or the entry does not fit. */
static bool device_environment_entry(char *out, size_t out_size, const char *name,
                                     const char *value) {
    if (!value || !value[0]) return false;
    int n = snprintf(out, out_size, "%s=%s", name, value);
    return n > 0 && (size_t)n < out_size;
}

/* Every new build attempt starts from a clean run state. A session is
 * reusable, so a previous run's clock and outcome flags must not survive into
 * the next start: the poll clock latches on start_time_ms == 0, and a stale
 * value would report the previous build's elapsed time. */
static void package_builder_reset_run_state(PackageBuildSession *session) {
    session->is_complete = false;
    session->is_failed = false;
    session->is_cancelled = false;
    session->exit_code = -1;
    session->start_time_ms = 0;
    session->elapsed_ms = 0;
    session->disk_free_measured = false;
    session->disk_nearly_full = false;
    session->disk_free_bytes = 0u;
    /* Why the previous run ended is not this run's reason (#4202): a kept reason
       stopped the new run's own fallback from being written. */
    session->failure_boundary[0] = '\0';
    session->failure_code[0] = '\0';
    session->prerequisite_install_complete = false;
}

/* Whether Make builds in this folder itself. For a path with a space or a special character, and
   for a long one, title_codegen_plan.py uses another folder (_make_unsafe, _too_long_for_make). */
static bool package_folder_suits_make(const char *path) {
    if (strlen(path) + 85u >= 260u) return false;
    for (const unsigned char *c = (const unsigned char *)path; *c; c++) {
        if (nk_platform_is_path_separator((char)*c)) continue;
        if (*c <= ' ' || *c >= 0x80u || strchr("$%#&|<>^',\";`()=[]{}*?\\", *c)) return false;
    }
    return true;
}

/* Make, the compiler and Python run in their own processes, so check the longest names they use
   before any of them starts. In the package cache (nk_core/package_cache.py, 16 hex digits) that is
   the stamp of the title's settings (mk/title_config.mk). A package that was built in another folder
   is first copied to a new one beside its own (_promote_package in title_codegen_plan.py).
   The longest name of a tool download has 145 characters below the data folder. */
const char *package_builder_path_problem(const char *root, const char *disc_id) {
    char build[NK_MAX_PATH * 2], stamp[NK_MAX_PATH * 2], tool[NK_MAX_PATH * 2];
    int n = snprintf(build, sizeof(build), "%s/cache/packages/%s/entries/0000000000000000/package",
                     root, disc_id);
    const char *folder = package_folder_suits_make(build) ? "package" : ".package.staging-00000000";
    int longest = snprintf(stamp, sizeof(stamp),
                           "%s/cache/packages/%s/entries/0000000000000000/%s/.title-config-%064d",
                           root, disc_id, folder, 0);
    int download = snprintf(tool, sizeof(tool), "%s/%0144d", root, 0);
    if (n < 0 || longest < 0 || (size_t)longest >= sizeof(stamp) ||
        download < 0 || (size_t)download >= sizeof(tool) ||
        nk_platform_external_path_too_long(build, true) ||
        nk_platform_external_path_too_long(stamp, false) ||
        nk_platform_external_path_too_long(tool, false))
        return "The path to your data folder is too long to build a game. "
               "Use a shorter one, such as C:\\Nakagawa.";
    return NULL;
}

NkResult package_builder_start(
    PackageBuildSession *session,
    const char *python_path,
    const char *cli_path,
    const char *user_data_root,
    const char *log_dir
) {
    if (!session) {
        return NK_ERROR_GENERIC;
    }
    /* A running session owns its process handle and progress files. Refuse
       before reset_run_state or path setup can replace that live state; a
       cancelled build that has not ended still owns its handle. */
    if (package_builder_is_alive(session)) return NK_ERROR_ALREADY_EXISTS;
    if (!python_path || !cli_path || !session->disc_id[0]) return NK_ERROR_GENERIC;

    /* Reset before anything can fail, so a reused session never reports the
     * previous build's elapsed time or outcome. */
    package_builder_reset_run_state(session);

    const char *ldir = (log_dir && log_dir[0]) ? log_dir : ".";
    const char *root = user_data_root && *user_data_root ? user_data_root : ldir;
    const char *problem = package_builder_path_problem(root, session->disc_id);
    /* A build for Android has its own log, so the PC build's log for the disc stays. A build
       on the device itself is that device's own package and keeps the ordinary log name. */
    const bool on_device = session->device.cc_path[0] != '\0';
    const bool android = !on_device && session->android_apk_path[0] != '\0';
    int progress = snprintf(session->progress_file_path, sizeof(session->progress_file_path),
                            "%s%cbuild_%s%s_progress.jsonl", ldir, nk_platform_path_separator(),
                            session->disc_id, android ? "_android" : "");
    if (problem || progress < 0 || (size_t)progress >= sizeof(session->progress_file_path)) {
        session->progress_file_path[0] = session->log_file_path[0] = '\0';
        session->is_failed = true;
        session->current_stage = PACKAGE_BUILD_STAGE_FAILED;
        if (!problem) problem = nk_platform_host_kind() == NK_HOST_WINDOWS
            ? "The path to the log folder is too long. Use a shorter data folder, such as C:\\Nakagawa."
            : "The path to the log folder is too long. Use a shorter data folder.";
        safe_str_copy(session->failure_boundary, sizeof(session->failure_boundary), problem);
        return NK_ERROR_PATH_TOO_LONG;
    }
    nk_platform_mkdir_p(ldir);
    snprintf(session->log_file_path, sizeof(session->log_file_path),
             "%s%cbuild_%s%s.log", ldir, nk_platform_path_separator(), session->disc_id,
             android ? "_android" : "");

    nk_remove_utf8(session->progress_file_path);
    nk_remove_utf8(session->log_file_path);
    session->progress_file_offset = 0;
    /* nk_cli.py writes the build and the package under the user data root; with none
       given, the logs folder stands in for its drive. */
    safe_str_copy(session->data_volume_path, sizeof(session->data_volume_path),
                  user_data_root && user_data_root[0] ? user_data_root : ldir);

    /* At most 10 fixed, 2 for the data root, 1 for shared libraries, 1 for an idle player,
       2 enhancement flags, 4 Android arguments, 2 for the image and the NULL. */
    const char *argv[24];
    int argc = 0;
    argv[argc++] = python_path;
    argv[argc++] = cli_path;
    argv[argc++] = "build-package";
    argv[argc++] = session->disc_id;
    argv[argc++] = "--build-speed";
    argv[argc++] = package_build_speed_key(session->build_speed);
    if (session->idle_player && session->build_speed == PACKAGE_BUILD_SPEED_BALANCED &&
        user_data_root && user_data_root[0]) {
        PackageBuildLockScan scan = package_build_scan_locks(user_data_root);
        if (!scan.held && scan.problem == PACKAGE_LOCK_SCAN_CLEAR) argv[argc++] = "--idle-player";
    }
    argv[argc++] = "--progress-json";
    argv[argc++] = session->progress_file_path;
    argv[argc++] = "--log-file";
    argv[argc++] = session->log_file_path;

    if (user_data_root && user_data_root[0]) {
        argv[argc++] = "--user-data-root";
        argv[argc++] = user_data_root;
    }
    if (session->no_shared_libraries) argv[argc++] = "--no-shared-libraries";
    /* The enhanced build: nk_cli.py reads the package at
       <user data>/enhancements/<disc id>-60hz.json, else the published one the source tree
       ships at assets/enhancements/<disc id>-60hz.json, and writes
       packages/<disc_id>-enhanced-<id>, never the authentic package. --ace-cull adds the
       title's <disc id>-cull.json the same way: beside the timing package, the build is
       packages/<disc_id>-enhanced-<timing id>+<hook id>, and alone it is the build's one
       package (docs/ENHANCEMENT_CONTRACT.md section 9.9). */
    if (android) {
        argv[argc++] = "--target";
        argv[argc++] = "android";
        argv[argc++] = "--android-apk";
        argv[argc++] = session->android_apk_path;
    }
    if (session->enhancement_package_id[0]) {
        if (!session->enhancement_hook_only) argv[argc++] = "--experimental-60hz";
        if (session->enhancement_hook_only || strchr(session->enhancement_package_id, '+')) {
            argv[argc++] = "--ace-cull";
        }
    }
    if (session->iso_path[0]) {
        argv[argc++] = "--iso-path";
        argv[argc++] = session->iso_path;
    }
    argv[argc] = NULL;

    char *path_environment = NULL; /* "PATH=" and the child's PATH */
    /* "VULKAN_SDK=" + the bundle root (shorter than NK_MAX_PATH) + the UCRT64 prefix. */
    char vulkan_environment[NK_MAX_PATH + 64];
    /* PATH, two Vulkan entries, and with a renamed build (#3395) its two
       settings (the Makefile reads NK_APP_NAME and NK_APP_ID: the games it builds are this
       application's windows; removed for a build for or on Android), or on the device its
       five tool entries, then the terminator. */
    const char *envp[12] = { NULL };
    int envc = 0;
    /* A build on the device (#4900): the app's own compiler, make and SDL3, which nk_cli.py
       and the Makefile read from these variables (title_codegen_plan.py takes NK_MAKE for
       make). The child inherits PYTHONHOME and NK_ANDROID_TOOLCHAIN_DIR from the app. */
    char device_cc[NK_MAX_PATH + 8];
    char device_make[NK_MAX_PATH + 16];
    char device_sdl3_include[NK_MAX_PATH + 32];
    char device_sdl3_ttf_include[NK_MAX_PATH + 32];
    char device_sdl3_libdir[NK_MAX_PATH + 32];
    if (on_device) {
        if (!device_environment_entry(device_cc, sizeof(device_cc), "CC",
                                      session->device.cc_path) ||
            !device_environment_entry(device_make, sizeof(device_make), "NK_MAKE",
                                      session->device.make_path) ||
            !device_environment_entry(device_sdl3_include, sizeof(device_sdl3_include),
                                      "ANDROID_SDL3_INCLUDE", session->device.sdl3_include) ||
            !device_environment_entry(device_sdl3_ttf_include, sizeof(device_sdl3_ttf_include),
                                      "ANDROID_SDL3_TTF_INCLUDE", session->device.sdl3_include) ||
            !device_environment_entry(device_sdl3_libdir, sizeof(device_sdl3_libdir),
                                      "ANDROID_SDL3_LIBDIR", session->device.sdl3_libdir)) {
            session->is_failed = true;
            session->current_stage = PACKAGE_BUILD_STAGE_FAILED;
            safe_str_copy(session->failure_boundary, sizeof(session->failure_boundary),
                          "The path of this app's build tools is too long, so the build did not "
                          "start. Use Copy details to report it.");
            return NK_ERROR_GENERIC;
        }
        envp[envc++] = device_cc;
        envp[envc++] = device_make;
        envp[envc++] = device_sdl3_include;
        envp[envc++] = device_sdl3_ttf_include;
        envp[envc++] = device_sdl3_libdir;
    }
    char toolchain_bin[NK_MAX_PATH];
    char *msys_hint = NULL;
    const char *msys_default = NULL;
#if defined(_WIN32) || defined(_WIN64)
    /* The system MSYS2 UCRT64 candidates, in the order the resolver tries them:
       a UCRT64 bin already on PATH, then an explicit MSYS_PATH, then the default
       install (docs/SETUP.md, "PATH order"). */
    msys_hint = builder_env("MSYS_PATH");
    msys_default = package_builder_msys_default_prefix;
#endif
    char *old_path = builder_env("PATH");
    bool downloaded;
    bool download_path_not_one_entry = false;
    bool toolchain_selected = false;
    char download_prefix[NK_MAX_PATH] = "";
    if (!on_device &&
        builder_resolve_toolchain_bin(session->prerequisites_root, user_data_root,
                                      old_path, msys_hint, msys_default,
                                      toolchain_bin, sizeof(toolchain_bin), &downloaded,
                                      &download_path_not_one_entry)) {
        static const char prefix[] = "PATH=";
        const size_t skip = sizeof(prefix) - 1u;
        /* The prefix, the separator between the two and the terminator. */
        const size_t size = skip + strlen(toolchain_bin) + (old_path ? strlen(old_path) : 0u) + 2u;
        path_environment = (char *)malloc(size);
        if (path_environment) memcpy(path_environment, prefix, skip);
        if (path_environment &&
            package_builder_compose_build_path(toolchain_bin, old_path, path_environment + skip,
                                               size - skip)) {
            envp[envc++] = path_environment;
            toolchain_selected = true;
            if (downloaded && package_builder_toolchain_download_available()) {
                /* The selected bin ends in ucrt64/bin and fits in NK_MAX_PATH. */
                builder_parent_dir(toolchain_bin, download_prefix, sizeof(download_prefix));
            }
        }
    }
    free(old_path);
    free(msys_hint);
    /* The fallback note only when another toolchain was selected: with nothing to fall
       back on there is no developer toolchain in use, and the note must not say so.
       It also says how to make the downloaded tools usable again (#4205). */
    if (download_path_not_one_entry && toolchain_selected) {
        package_builder_add_output_line(session,
            "[build] NOTE: the data folder's path contains ';', so the downloaded build tools "
            "cannot be one PATH entry; using the developer's tools. To use the download "
            "again, move the data folder to a path without ';' (or use portable mode), then "
            "build again.");
    }

    /* A verified bundle (#4199) or the Windows download put first on PATH (#4205)
       supplies its own Vulkan headers and loader, even in a source checkout.
       Pin Make's SDK discovery and remove the alternate path read by DLL staging. */
    if (session->prerequisites_root[0] || download_prefix[0]) {
        const char sep = nk_platform_path_separator();
        int written = download_prefix[0]
            ? snprintf(vulkan_environment, sizeof(vulkan_environment),
                       "VULKAN_SDK=%s", download_prefix)
            : snprintf(vulkan_environment, sizeof(vulkan_environment),
                       "VULKAN_SDK=%s%cmsys64%cucrt64", session->prerequisites_root, sep, sep);
        if (written <= 0 || (size_t)written >= sizeof(vulkan_environment)) {
            free(path_environment);
            session->is_failed = true;
            session->current_stage = PACKAGE_BUILD_STAGE_FAILED;
            safe_str_copy(session->failure_boundary, sizeof(session->failure_boundary),
                          "The bundled build tools' folder path is too long. Extract the "
                          "download again into a short folder path.");
            return NK_ERROR_GENERIC;
        }
        envp[envc++] = vulkan_environment;
        envp[envc++] = "VK_SDK_PATH"; /* no '=': removed from the child's environment */
    }

#ifdef NK_APP_IDENTITY_RENAMED
    /* The Android app's identity is its Gradle project's, and the Makefile refuses the two
       for Android (APP_IDENTITY_UNSUPPORTED_TARGET), so that build gets neither (#5956). */
    if (android || on_device) {
        envp[envc++] = "NK_APP_NAME"; /* no '=': removed, as above */
        envp[envc++] = "NK_APP_ID";
    } else {
        envp[envc++] = "NK_APP_NAME=" NK_APP_NAME;
        envp[envc++] = "NK_APP_ID=" NK_APP_USER_MODEL_ID;
    }
#endif

    /* Background starts the whole build tree low: Python, Make and every compiler
       inherit the child's priority. On Android the tool-folder rule still applies. */
    bool spawned = nk_platform_spawn_tool_at_priority(
        python_path,
        argv,
        envp[0] ? envp : NULL,
        NULL,
        session->log_file_path,
        package_build_speed_priority(session->build_speed),
        &session->process
    );
    free(path_environment);

    if (!spawned) {
        session->is_building = false;
        session->is_failed = true;
        session->current_stage = PACKAGE_BUILD_STAGE_FAILED;
        safe_str_copy(session->failure_boundary, sizeof(session->failure_boundary),
                      "Couldn't start the build. Try again, and use Copy details if it keeps happening.");
        return NK_ERROR_PROCESS_SPAWN;
    }

    /* package_builder_reset_run_state cleared the outcome and the clock above, and
     * only the failure returns before this point change them. */
    session->is_building = true;
    session->current_stage = PACKAGE_BUILD_STAGE_PREFLIGHT;
    safe_str_copy(session->current_stage_name, sizeof(session->current_stage_name), "preflight");
    safe_str_copy(session->current_message, sizeof(session->current_message), "Starting package build…");
    snprintf(session->speed_line, sizeof(session->speed_line), "Build speed: %s",
             package_build_speed_name(session->build_speed));

    /* The player's own line, so the Build screen shows it as a step that starts. */
    char spawn_msg[PACKAGE_BUILD_LINE_LEN];
    static const char spawn_prefix[] = "[build] START: ";
    snprintf(spawn_msg, sizeof(spawn_msg), "%sBuilding package for %s", spawn_prefix,
             session->disc_id);
    add_marked_output_line(session, spawn_msg, PACKAGE_BUILD_LINE_STARTED,
                           sizeof(spawn_prefix) - 1u);

    return NK_OK;
}

/* The longest progress JSON line the reader parses. */
#define PACKAGE_PROGRESS_LINE_MAX ((size_t)256u * 1024u)

static void read_new_progress_lines(PackageBuildSession *session) {
    if (!session || !session->progress_file_path[0]) return;
    FILE *f = nk_fopen_utf8(session->progress_file_path, "rb");
    if (!f) return;

    if (session->progress_file_offset > 0) {
        if (fseek(f, (long)session->progress_file_offset, SEEK_SET) != 0) {
            fclose(f);
            return;
        }
    }

    /* A line is read whole, in chunks, into a buffer that grows up to
     * PACKAGE_PROGRESS_LINE_MAX. A fixed 1 KiB buffer took a longer line (a FAIL with a
     * long detail) for an incomplete one and stopped on it at every poll, so that event
     * and every later one were lost. Over the cap, plain text keeps its head and a JSON
     * record is skipped. Only a line not yet ended by '\n' is read again later. */
    size_t cap = 1024u;
    char *line = (char *)malloc(cap);
    if (!line) {
        fclose(f);
        return;
    }
    for (;;) {
        char chunk[1024];
        size_t len = 0;
        bool too_long = false;
        bool ended = false;
        line[0] = '\0';
        while (fgets(chunk, sizeof(chunk), f)) {
            size_t n = strlen(chunk);
            if (!too_long) {
                if (n >= PACKAGE_PROGRESS_LINE_MAX - len) {
                    too_long = true;
                } else {
                    if (len + n + 1u > cap) {
                        size_t want = cap;
                        while (want < len + n + 1u) want *= 2u;
                        if (want > PACKAGE_PROGRESS_LINE_MAX) want = PACKAGE_PROGRESS_LINE_MAX;
                        char *grown = (char *)realloc(line, want);
                        if (!grown) {
                            free(line);
                            fseek(f, (long)session->progress_file_offset, SEEK_SET);
                            fclose(f);
                            return;
                        }
                        line = grown;
                        cap = want;
                    }
                    memcpy(line + len, chunk, n + 1u);
                    len += n;
                }
            }
            if (n > 0 && chunk[n - 1] == '\n') {
                ended = true;
                break;
            }
        }
        if (!ended) {
            /* Incomplete line: rewind to before this partial read */
            fseek(f, (long)session->progress_file_offset, SEEK_SET);
            break;
        }
        session->progress_file_offset = ftell(f);
        if (too_long) {
            /* Never parse part of a structured event as if it were complete. Plain text
               uses the same UTF-8-aware shortening as other raw output. */
            const char *first = skip_whitespace(line);
            const bool show_head = *first != '\0' && *first != '{';
            if (show_head) package_builder_add_output_line(session, line);
            char note[PACKAGE_BUILD_LINE_LEN];
            snprintf(note, sizeof(note), show_head
                     ? "[build] NOTE: PROGRESS_LINE_TOO_LONG: the rest of a progress line over %u bytes was skipped."
                     : "[build] NOTE: PROGRESS_LINE_TOO_LONG: a progress line over %u bytes was skipped.",
                     (unsigned)PACKAGE_PROGRESS_LINE_MAX);
            package_builder_add_output_line(session, note);
            continue;
        }
        PackageProgressEvent ev;
        if (package_builder_parse_progress_line(line, len, &ev)) {
            package_builder_apply_event(session, &ev);
        }
    }
    free(line);
    fclose(f);
}

/* A cancelled build that had not ended: reap it once it has, without waiting. */
static void package_builder_reap_stopped(PackageBuildSession *session, uint64_t now_ms) {
    if (nk_platform_is_process_running(&session->process)) {
        if (session->stop_pending_since_ms == 0u)
            session->stop_pending_since_ms = now_ms ? now_ms : 1u;
        session->stop_overdue = now_ms >= session->stop_pending_since_ms &&
            now_ms - session->stop_pending_since_ms >= PACKAGE_BUILD_STOP_OVERDUE_MS;
        return;
    }
    (void)nk_platform_wait_process(&session->process, 0);
    nk_platform_close_process(&session->process);
    session->stop_pending = false;
    session->stop_overdue = false;
    package_builder_add_output_line(session, "[build] CANCEL: the stopped build process has ended");
}

/* When a build fails, the free space of the drive it writes to is measured once
   (#4202). The card shows a low measurement as a fact on a line of its own, never as
   the reason: low space says the drive is nearly full, not why the build stopped. */
static void package_builder_measure_disk_at_failure(PackageBuildSession *session) {
    session->disk_free_measured = false;
    session->disk_nearly_full = false;
    session->disk_free_bytes = 0u;
    uint64_t free_bytes = 0u;
    if (!session->data_volume_path[0] ||
        !nk_platform_available_disk_bytes(session->data_volume_path, &free_bytes)) return;
    uint64_t limit = session->disk_full_limit_bytes ? session->disk_full_limit_bytes
                                                    : PACKAGE_BUILD_DISK_FULL_LIMIT_BYTES;
    session->disk_free_measured = true;
    session->disk_free_bytes = free_bytes;
    session->disk_nearly_full = free_bytes < limit;
}

static void poll_build_exit(PackageBuildSession *session) {
    /* No child yet: nothing to reap. A child another caller's wait already reaped
       (is_active cleared, the handle still open) has exited, and ends the session
       below like any other exit; returning here left is_building set for good. */
    if (!session->process.is_active && !session->process.native_handle) {
        return;
    }

    bool running = session->process.is_active &&
                   nk_platform_is_process_running(&session->process);
    if (!running) {
        session->exit_code = nk_platform_wait_process(&session->process, 0);
        session->is_building = false;
        nk_platform_close_process(&session->process);

        /* Read any remaining flushed lines */
        read_new_progress_lines(session);

        if (session->exit_code != 0) {
            /* The package PASS line comes before the child has finished (nk_cli.py still
               records the title's input identity), so a failed exit after it is a failed
               build: complete means the PASS line and a clean exit. */
            session->is_complete = false;
            session->prerequisite_install_complete = false;
            session->is_failed = true;
            if (session->current_stage != PACKAGE_BUILD_STAGE_FAILED) {
                session->current_stage = PACKAGE_BUILD_STAGE_FAILED;
            }
            if (!session->failure_boundary[0]) {
                /* Only a progress event gives a reason. The log stays the place to read
                   what happened: whatever it says, nothing is taken from it here. The
                   drive's free space is no reason either: it is measured below and the
                   card shows it on a line of its own. */
                const char *stage = session->current_stage_name;
                const char *stage_name = stage[0] && strcmp(stage, "idle") != 0 ? stage : "the build";
                snprintf(session->failure_boundary, sizeof(session->failure_boundary),
                         "The build helper ended unexpectedly during %s (exit %d).",
                         stage_name, session->exit_code);
            }
        } else if (!session->is_complete && !session->prerequisite_install_complete &&
                   !session->is_failed) {
            /* A clean exit is a result only when the child reported the package
             * PASS, or the build tools' install-complete. Without it nothing was
             * verified, so the session ends here as a failure instead of waiting
             * in the building state forever. */
            session->is_failed = true;
            session->current_stage = PACKAGE_BUILD_STAGE_FAILED;
            safe_str_copy(session->failure_boundary, sizeof(session->failure_boundary),
                          "The build process ended without confirming a package. "
                          "Check the build log.");
        }
        /* Every failed end is measured here, once the child has exited, in the same
           call that ends the session: no caller sees it ended before its measurement. */
        if (session->is_failed) package_builder_measure_disk_at_failure(session);
    }
}

void package_builder_poll(PackageBuildSession *session, uint64_t current_time_ms) {
    if (!session) return;
    if (session->stop_pending) {
        package_builder_reap_stopped(session, current_time_ms);
        return;
    }
    if (!session->is_building) return;

    /* The clock starts at the first poll of a running build: the start routines
     * reset start_time_ms to 0 and nothing else set it, so Elapsed stayed 0.0 s. */
    if (session->start_time_ms == 0) {
        session->start_time_ms = current_time_ms ? current_time_ms : 1u;
        session->elapsed_ms = 0;
    }
    if (current_time_ms >= session->start_time_ms) {
        session->elapsed_ms = (uint32_t)(current_time_ms - session->start_time_ms);
    }

    package_builder_refresh(session);
}

void package_builder_refresh(PackageBuildSession *session) {
    if (!session || !session->is_building) return;
    read_new_progress_lines(session);
    poll_build_exit(session);
}

bool package_builder_is_alive(const PackageBuildSession *session) {
    return session && (session->is_building || session->stop_pending);
}

void package_builder_cancel(PackageBuildSession *session) {
    if (!session || !session->is_building) return;
    /* Input precedes the frame poll. A child that already exited owns its
       result, including any final progress lines we have not read yet. */
    poll_build_exit(session);
    if (session->is_building) {
        const bool had_child = !session->checking_disc;
        session->checking_disc = false;
        /* Terminate waits a bounded time for the build to end (nk_platform.h), so a
           cancelled build is not still writing once its caller goes on or the player
           exits. The wait runs on the caller's thread, the UI thread for Cancel; a
           killed process normally ends in milliseconds. A build still running after
           it is reported, never hidden. */
        if (had_child) nk_platform_terminate_process(&session->process);
        if (session->process.is_active) {
            fprintf(stderr, "[BUILD] Cancel: the build process had not ended after it was "
                            "stopped; it may still be writing\n");
            package_builder_add_output_line(
                session, "[build] CANCEL: the build process had not ended after it was stopped");
            /* Keep the handle: package_builder_poll reaps it once it ends, and the
               build tools stay in use until then (#4456). */
            session->stop_pending = true;
            session->stop_pending_since_ms = 0u;
            session->stop_overdue = false;
        } else {
            nk_platform_close_process(&session->process);
        }
        session->is_building = false;
        session->is_complete = false;
        session->is_cancelled = true;
        /* A build that had already reported its failure keeps it (#4202): Cancel only
           stopped a child that was still ending, so the failed stage and message stay
           for the card and Copy details, as when the child ends on its own. */
        if (!session->is_failed) {
            session->current_stage = PACKAGE_BUILD_STAGE_CANCELLED;
            safe_str_copy(session->current_stage_name, sizeof(session->current_stage_name),
                          "cancelled");
            safe_str_copy(session->current_message, sizeof(session->current_message),
                          "Build canceled.");
        }
        if (had_child)
            package_builder_add_output_line(session, "[build] CANCEL: Process terminated by user");
        /* A build that had already reported its failure still shows it: measured here
           too, as when it ends on its own. */
        if (session->is_failed) package_builder_measure_disk_at_failure(session);
    }
}

void package_builder_stop_prerequisite_fetch(PackageBuildSession *session) {
    if (!session || !session->is_building) return;
    package_builder_request_prerequisite_cancel(session, session->cancel_file_path);
    /* Returns as soon as the child ends; the refresh then takes its result. */
    (void)nk_platform_wait_process(&session->process, PACKAGE_PREREQUISITE_STOP_GRACE_MS);
    package_builder_refresh(session);
    package_builder_cancel(session);
}

void package_builder_host_state(const PackageBuildSession *session, PackageBuildHostState *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!session || !session->is_building) return;
    out->running = true;
    out->process_id = session->process.process_id;
    out->percent = -1;
    if (session->parts_total > 0u) {
        uint32_t done = session->parts_completed < session->parts_total
                            ? session->parts_completed : session->parts_total;
        out->percent = (int)(((uint64_t)done * 100u) / session->parts_total);
    }
    safe_str_copy(out->title, sizeof(out->title), session->title_name);
}

bool package_builder_host_state_changed(const PackageBuildHostState *before,
                                        const PackageBuildHostState *now) {
    if (!before || !now) return before != now;
    return before->running != now->running || before->percent != now->percent ||
           before->process_id != now->process_id || strcmp(before->title, now->title) != 0;
}
