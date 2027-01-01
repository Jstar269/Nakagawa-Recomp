/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#if defined(_WIN32) || defined(_WIN64)

#define _CRT_RAND_S /* rand_s, for nk_platform_random_bytes */

#include <errno.h>
#define NK_PLATFORM_MOVE_WAIT
#include "nk_platform.h"
#if defined(NK_PLAYER_STATE_TEST_SEAMS)
#include "nk_launch.h"
#endif
#include "nk_data_migrate.h"
#include "nk_shared_helpers.h"
#include "nk_types.h"
#include "nk_win32_path.h"
#include <sddl.h>
#include <wincred.h>
#include <shellapi.h>
#include <shlobj.h>
#include <tlhelp32.h>   /* the process list: what a stopped program started outside its job */
#include <objbase.h>
#include <roapi.h>
#include <winstring.h>
#include <windows.gaming.input.h>
#include <ctype.h>
#include <fcntl.h>
#include <io.h>
#include <process.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

/* The first list can be empty. Keep the factory alive between reads, but get a
   fresh view every time. Only the thread running the event loop uses it. */
static HMODULE s_combase;
static void (WINAPI *s_ro_uninitialize)(void);
static __x_ABI_CWindows_CGaming_CInput_CIRawGameControllerStatics *s_controllers;

void nk_platform_close_controllers(void) {
    if (s_controllers) s_controllers->lpVtbl->Release(s_controllers);
    if (s_ro_uninitialize) s_ro_uninitialize();
    if (s_combase) FreeLibrary(s_combase);
    s_controllers = NULL;
    s_ro_uninitialize = NULL;
    s_combase = NULL;
}

/* Load WinRT only when needed so a host without it can still start. */
static bool nk_platform_combase_export(const char *name, void *out, size_t size) {
    FARPROC proc = GetProcAddress(s_combase, name);
    if (!proc || size != sizeof(proc)) return false;
    memcpy(out, &proc, size);
    return true;
}

static bool nk_platform_open_controllers(void) {
    /* IID_IRawGameControllerStatics from windows.gaming.input.h. */
    static const IID iid = {0xeb8d0792, 0xe95a, 0x4b19,
                            {0xaf, 0xc7, 0x0a, 0x59, 0xf8, 0xbf, 0x75, 0x9e}};
    static const WCHAR class_name[] = L"Windows.Gaming.Input.RawGameController";
    HRESULT (WINAPI *init)(RO_INIT_TYPE);
    void (WINAPI *uninit)(void);
    HRESULT (WINAPI *factory)(HSTRING, REFIID, void **);
    HRESULT (WINAPI *reference)(PCWSTR, UINT32, HSTRING_HEADER *, HSTRING *);
    HSTRING_HEADER header;
    HSTRING name = NULL;
    if (s_combase) return s_controllers != NULL;
    s_combase = LoadLibraryExW(L"combase.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!s_combase ||
        !nk_platform_combase_export("RoInitialize", &init, sizeof(init)) ||
        !nk_platform_combase_export("RoUninitialize", &uninit, sizeof(uninit)) ||
        !nk_platform_combase_export("RoGetActivationFactory", &factory, sizeof(factory)) ||
        !nk_platform_combase_export("WindowsCreateStringReference", &reference, sizeof(reference)))
        return false;
    /* Keep SDL's apartment and balance only our own initialization. */
    HRESULT result = init(RO_INIT_SINGLETHREADED);
    if (result == RPC_E_CHANGED_MODE) result = init(RO_INIT_MULTITHREADED);
    if (FAILED(result)) return false;
    s_ro_uninitialize = uninit;
    return SUCCEEDED(reference(class_name, ARRAYSIZE(class_name) - 1, &header, &name)) &&
           SUCCEEDED(factory(name, &iid, (void **)&s_controllers)) && s_controllers;
}

size_t nk_platform_controller_ids(uint16_t *vendors, uint16_t *products, size_t cap) {
    __FIVectorView_1_Windows__CGaming__CInput__CRawGameController *list = NULL;
    unsigned count = 0;
    if (!vendors || !products || !cap || !nk_platform_open_controllers()) return 0;
    if (FAILED(s_controllers->lpVtbl->get_RawGameControllers(s_controllers, &list)) || !list)
        return 0;
    /* A missing entry could be a second Microsoft pad. Never use a partial list. */
    if (FAILED(list->lpVtbl->get_Size(list, &count)) || count > cap) count = 0;
    for (unsigned i = 0; i < count; ++i) {
        __x_ABI_CWindows_CGaming_CInput_CIRawGameController *pad = NULL;
        if (FAILED(list->lpVtbl->GetAt(list, i, &pad)) || !pad) {
            count = 0;
            break;
        }
        if (FAILED(pad->lpVtbl->get_HardwareVendorId(pad, &vendors[i])) ||
            FAILED(pad->lpVtbl->get_HardwareProductId(pad, &products[i]))) count = 0;
        pad->lpVtbl->Release(pad);
    }
    list->lpVtbl->Release(list);
    return count;
}

int nk_fseek64(FILE *f, int64_t offset, int whence) {
    return _fseeki64(f, offset, whence);
}

uint64_t nk_platform_skip_file_hole(FILE *file, uint64_t offset, uint64_t end) {
    (void)file;
    (void)end;
    return offset;
}

int64_t nk_ftell64(FILE *f) {
    return _ftelli64(f);
}

char nk_platform_path_separator(void) {
    return '\\';
}

char nk_platform_path_list_separator(void) {
    return ';';
}

bool nk_platform_paths_fold_case(void) {
    return true;
}

/* Bounded UTF-8 -> UTF-16 conversion */
static bool utf8_to_wide(const char *utf8, WCHAR *out_wide, size_t max_wide_chars) {
    if (!utf8 || !out_wide || max_wide_chars == 0) return false;
    int res = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, -1, out_wide, (int)max_wide_chars);
    if (res <= 0) {
        out_wide[0] = L'\0';
        return false;
    }
    return true;
}

int nk_platform_compare_file_names(const char *a, const char *b) {
    WCHAR wide_a[NK_PLATFORM_FILE_NAME_UNITS];
    WCHAR wide_b[NK_PLATFORM_FILE_NAME_UNITS];
    bool a_wide = utf8_to_wide(a, wide_a, NK_PLATFORM_FILE_NAME_UNITS);
    bool b_wide = utf8_to_wide(b, wide_b, NK_PLATFORM_FILE_NAME_UNITS);
    if (a_wide != b_wide) return a_wide ? -1 : 1;
    if (a_wide) {
        int order = CompareStringOrdinal(wide_a, -1, wide_b, -1, TRUE);
        if (order != 0) return order - CSTR_EQUAL;
    }
    return strcmp(a, b);
}

/* Bounded UTF-16 -> UTF-8 conversion; unpaired surrogates are refused. */
static bool wide_to_utf8(const WCHAR *wide, char *out_utf8, size_t max_utf8_bytes) {
    if (!wide || !out_utf8 || max_utf8_bytes == 0) return false;
    int res = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, -1, out_utf8,
                                  (int)max_utf8_bytes, NULL, NULL);
    if (res <= 0) {
        out_utf8[0] = '\0';
        return false;
    }
    return true;
}

#if defined(NK_PLAYER_STATE_TEST_SEAMS)
/* Keep the refusal tests for a file system that cannot take long names. */
static bool classic_limits;
void nk_platform_test_classic_limits(bool on) { classic_limits = on; }
#endif

static bool file_path(const char *path, WCHAR *wide, size_t cap) {
#if defined(NK_PLAYER_STATE_TEST_SEAMS)
    if (classic_limits && nk_platform_path_exceeds_limit(path, false)) {
        SetLastError(ERROR_FILENAME_EXCED_RANGE);
        return false;
    }
#endif
    return nk_win32_path(path, wide, cap);
}

int nk_remove_utf8(const char *path) {
    if (!path || !*path) return -1;
    WCHAR wpath[32768];
    if (!file_path(path, wpath, sizeof(wpath) / sizeof(wpath[0]))) return -1;
    return DeleteFileW(wpath) ? 0 : -1;
}

int nk_rename_utf8(const char *from, const char *to) {
    if (!from || !*from || !to || !*to) return -1;
    WCHAR wfrom[32768];
    WCHAR wto[32768];
    if (!file_path(from, wfrom, sizeof(wfrom) / sizeof(wfrom[0])) ||
        !file_path(to, wto, sizeof(wto) / sizeof(wto[0]))) return -1;
    return MoveFileExW(wfrom, wto,
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) ? 0 : -1;
}

int nk_rename_noreplace_utf8(const char *from, const char *to) {
    if (!from || !*from || !to || !*to) return -1;
    WCHAR wfrom[32768];
    WCHAR wto[32768];
    if (!file_path(from, wfrom, sizeof(wfrom) / sizeof(wfrom[0])) ||
        !file_path(to, wto, sizeof(wto) / sizeof(wto[0]))) return -1;
    if (MoveFileExW(wfrom, wto, MOVEFILE_WRITE_THROUGH)) return 0;
    const DWORD error = GetLastError();
    return error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS ? 1 : -1;
}

#if defined(NK_PLAYER_STATE_TEST_SEAMS)
bool (*g_nk_platform_test_move_held)(const char *from, const char *to, uint64_t now_ms);
uint64_t g_nk_platform_test_move_clock_ms;
#endif

static atomic_bool s_move_waits_ended;

void nk_platform_end_move_waits(bool end) { atomic_store(&s_move_waits_ended, end); }

static bool move_waits_ended(void) { return atomic_load(&s_move_waits_ended); }

static uint64_t move_clock_ms(void) {
#if defined(NK_PLAYER_STATE_TEST_SEAMS)
    if (g_nk_platform_test_move_held) return g_nk_platform_test_move_clock_ms;
#endif
    return GetTickCount64();
}

#if defined(NK_PLAYER_STATE_TEST_SEAMS)
static void move_refused_as_held(void) {
    errno = EACCES;
    SetLastError(ERROR_SHARING_VIOLATION);
}
#endif

static int move_try(const char *from, const char *to, int (*move)(const char *, const char *), bool *held) {
    SetLastError(ERROR_SUCCESS);
    const int moved = move(from, to);
    *held = moved == -1 && nk_platform_os_error_is_held((int)GetLastError());
    return moved;
}

/* No program that works needs this long. */
#define MOVE_WAIT_MS 3000u

int nk_rename_wait_utf8(const char *from, const char *to) {
    NkMoveWait wait = {MOVE_WAIT_MS, false};
    return move_wait(from, to, nk_rename_noreplace_utf8, &wait);
}

int nk_replace_wait_utf8(const char *from, const char *to) {
    NkMoveWait wait = {MOVE_WAIT_MS, false};
    return nk_replace_within_utf8(from, to, &wait);
}

int nk_replace_within_utf8(const char *from, const char *to, NkMoveWait *wait) {
    return move_wait(from, to, nk_rename_utf8, wait);
}

int nk_rename_locked_within_utf8(const char *from, const char *to, NkMoveWait *wait) {
    return move_wait(from, to, nk_rename_noreplace_locked_utf8, wait);
}

bool nk_platform_file_exists(const char *path) {
    if (!path || !*path) return false;
    WCHAR wpath[32768];
    if (!file_path(path, wpath, sizeof(wpath) / sizeof(WCHAR))) return false;
    DWORD attrs = GetFileAttributesW(wpath);
    if (attrs == INVALID_FILE_ATTRIBUTES) return false;
    return !(attrs & FILE_ATTRIBUTE_DIRECTORY);
}

bool nk_platform_dir_exists(const char *path) {
    if (!path || !*path) return false;
    WCHAR wpath[32768];
    if (!file_path(path, wpath, sizeof(wpath) / sizeof(WCHAR))) return false;
    DWORD attrs = GetFileAttributesW(wpath);
    if (attrs == INVALID_FILE_ATTRIBUTES) return false;
    return (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

bool nk_platform_dir_usable(const char *path) {
    return nk_platform_dir_exists(path);
}

bool nk_platform_path_missing(const char *path) {
    if (!path || !*path) return false;
    WCHAR wpath[32768];
    if (!nk_win32_path(path, wpath, sizeof(wpath) / sizeof(WCHAR))) return false;
    if (GetFileAttributesW(wpath) != INVALID_FILE_ATTRIBUTES) return false;
    DWORD error = GetLastError();
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}

int nk_rename_noreplace_locked_utf8(const char *from, const char *to) {
    return nk_rename_noreplace_utf8(from, to);
}

bool nk_platform_available_disk_bytes(const char *path, uint64_t *available) {
    WCHAR wide[32768];
    ULARGE_INTEGER free_bytes;
    if (!path || !available || !file_path(path, wide, sizeof(wide) / sizeof(wide[0])) ||
        !GetDiskFreeSpaceExW(wide, &free_bytes, NULL, NULL)) return false;
    *available = (uint64_t)free_bytes.QuadPart;
    return true;
}

NkAwake nk_platform_keep_awake(bool on) {
    /* No ES_DISPLAY_REQUIRED: the screen may go dark. ES_CONTINUOUS alone takes the request back. */
    const bool done =
        SetThreadExecutionState(on ? ES_CONTINUOUS | ES_SYSTEM_REQUIRED : ES_CONTINUOUS) != 0;
    return done == on ? NK_AWAKE_YES : NK_AWAKE_NO;
}

#define TREE_PATH_CAP 32768u

/* A tree walk keeps one path buffer: each level appends "\name", works on it
 * and cuts it back, so a deep tree costs a find record per level, not a path. */
typedef struct {
    WCHAR *path;
    size_t length;
} TreePath;

static bool tree_path_push(TreePath *tree, const WCHAR *name, size_t *saved) {
    size_t name_length = wcslen(name);
    if (tree->length + 1u + name_length >= TREE_PATH_CAP) return false;
    *saved = tree->length;
    tree->path[tree->length++] = L'\\';
    memcpy(tree->path + tree->length, name, (name_length + 1u) * sizeof(WCHAR));
    tree->length += name_length;
    return true;
}

static void tree_path_pop(TreePath *tree, size_t saved) {
    tree->length = saved;
    tree->path[saved] = L'\0';
}

static bool tree_path_extend(TreePath *tree) {
    if (!nk_win32_extend(tree->path, TREE_PATH_CAP, true)) return false;
    tree->length = wcslen(tree->path);
    while (tree->length > 7u && tree->path[tree->length - 1u] == L'\\') {
        tree->path[--tree->length] = L'\0';
    }
    return true;
}

static bool tree_name_is_dot(const WCHAR *name) {
    return wcscmp(name, L".") == 0 || wcscmp(name, L"..") == 0;
}

/* Lists the directory at tree->path; GetLastError() holds the failure. */
static HANDLE tree_find_first(TreePath *tree, WIN32_FIND_DATAW *data) {
    size_t saved;
    if (!tree_path_push(tree, L"*", &saved)) {
        SetLastError(ERROR_FILENAME_EXCED_RANGE);
        return INVALID_HANDLE_VALUE;
    }
    HANDLE find = FindFirstFileW(tree->path, data);
    DWORD error = GetLastError();
    tree_path_pop(tree, saved);
    SetLastError(error);
    return find;
}

/* Only "no such file" and "no such path" say a name is absent; access denied, a refused name
   and a lost device leave it unknown. */
static NkEntryKind inspect_error_kind(DWORD error) {
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND
        ? NK_ENTRY_MISSING : NK_ENTRY_UNKNOWN;
}

static NkEntryKind inspect_entry_wide(const WCHAR *path, uint64_t *size) {
    WIN32_FILE_ATTRIBUTE_DATA info;
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &info))
        return inspect_error_kind(GetLastError());
    if (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) return NK_ENTRY_OTHER;
    if (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return NK_ENTRY_DIRECTORY;
    *size = ((uint64_t)info.nFileSizeHigh << 32) | info.nFileSizeLow;
    return NK_ENTRY_FILE;
}

NkEntryKind nk_platform_inspect_entry(const char *path, uint64_t *size) {
    WCHAR wide[32768];
    if (!path || !*path || !size || !nk_win32_path(path, wide, 32768)) return NK_ENTRY_UNKNOWN;
    return inspect_entry_wide(wide, size);
}

/* Opening for attributes alone follows a junction or link to what it names and reads no
   data; backup semantics let the open name a folder. */
NkEntryKind nk_platform_inspect_target(const char *path, uint64_t *size) {
    WCHAR wide[32768];
    if (!path || !*path || !size || !nk_win32_path(path, wide, 32768)) return NK_ENTRY_UNKNOWN;
    HANDLE handle = CreateFileW(wide, FILE_READ_ATTRIBUTES,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                                OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    const DWORD error = GetLastError();
    if (handle == INVALID_HANDLE_VALUE) return inspect_error_kind(error);
    BY_HANDLE_FILE_INFORMATION info;
    BOOL ok = GetFileInformationByHandle(handle, &info);
    CloseHandle(handle);
    if (!ok) return NK_ENTRY_UNKNOWN;
    if (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return NK_ENTRY_DIRECTORY;
    *size = ((uint64_t)info.nFileSizeHigh << 32) | info.nFileSizeLow;
    return NK_ENTRY_FILE;
}

typedef struct {
    NkRemoveStepFn step;
    void *ctx;
} RemoveSteps;

/* The deletion's own result, then whether the caller wants to go on. */
static bool remove_stepped(BOOL deleted, const RemoveSteps *steps) {
    return deleted && (!steps->step || steps->step(steps->ctx));
}

static bool tree_remove_at(TreePath *tree, void *ctx) {
    const RemoveSteps *steps = (const RemoveSteps *)ctx;
    DWORD attributes = GetFileAttributesW(tree->path);
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        DWORD error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
    }
    if (attributes & FILE_ATTRIBUTE_READONLY) {
        (void)SetFileAttributesW(tree->path, attributes & ~(DWORD)FILE_ATTRIBUTE_READONLY);
    }
    /* A junction or directory symlink goes as itself; its target stays. */
    if (attributes & FILE_ATTRIBUTE_REPARSE_POINT) {
        return remove_stepped((attributes & FILE_ATTRIBUTE_DIRECTORY)
                                  ? RemoveDirectoryW(tree->path) : DeleteFileW(tree->path),
                              steps);
    }
    if (!(attributes & FILE_ATTRIBUTE_DIRECTORY))
        return remove_stepped(DeleteFileW(tree->path), steps);
    /* Subfolders first, then the files beside them: a removal that stops in a
       subfolder keeps this folder's own files, such as the package cache's
       ownership marker, so what is left is still recognised. */
    for (int pass = 0; pass < 2; ++pass) {
        WIN32_FIND_DATAW data;
        HANDLE find = tree_find_first(tree, &data);
        if (find == INVALID_HANDLE_VALUE) continue;
        bool ok = true;
        do {
            size_t saved;
            bool directory = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            if (tree_name_is_dot(data.cFileName)) continue;
            if (directory != (pass == 0)) continue;
            if (!tree_path_push(tree, data.cFileName, &saved)) {
                ok = false;
                break;
            }
            ok = tree_remove_at(tree, ctx);
            tree_path_pop(tree, saved);
        } while (ok && FindNextFileW(find, &data));
        FindClose(find);
        if (!ok) return false;
    }
    return remove_stepped(RemoveDirectoryW(tree->path), steps);
}

/* Runs fn on path, or with skip_child set on each top-level child but that one. */
static bool tree_walk_top(const char *path, const char *skip_child,
                          bool (*fn)(TreePath *, void *), void *ctx, bool *kept) {
    if (kept) *kept = false;
    if (!path || !*path) return false;
    TreePath tree;
    tree.path = (WCHAR *)malloc(TREE_PATH_CAP * sizeof(WCHAR));
    if (!tree.path) return false;
    bool ok = utf8_to_wide(path, tree.path, TREE_PATH_CAP);
    if (ok) {
        tree.length = wcslen(tree.path);
        ok = tree_path_extend(&tree);
    }
    if (ok) {
        DWORD attributes = GetFileAttributesW(tree.path);
        WCHAR wskip[1024];
        if (!skip_child || attributes == INVALID_FILE_ATTRIBUTES ||
            !(attributes & FILE_ATTRIBUTE_DIRECTORY) ||
            (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
            ok = fn(&tree, ctx);
        } else if (!utf8_to_wide(skip_child, wskip, sizeof(wskip) / sizeof(wskip[0]))) {
            ok = false;
        } else {
            WIN32_FIND_DATAW data;
            HANDLE find = tree_find_first(&tree, &data);
            if (find == INVALID_HANDLE_VALUE) {
                ok = GetLastError() == ERROR_FILE_NOT_FOUND;
            } else {
                do {
                    size_t saved;
                    if (tree_name_is_dot(data.cFileName)) continue;
                    if (_wcsicmp(data.cFileName, wskip) == 0) {
                        if (kept) *kept = true;
                        continue;
                    }
                    if (!tree_path_push(&tree, data.cFileName, &saved)) {
                        ok = false;
                        break;
                    }
                    ok = fn(&tree, ctx);
                    tree_path_pop(&tree, saved);
                } while (ok && FindNextFileW(find, &data));
                FindClose(find);
            }
        }
    }
    free(tree.path);
    return ok;
}

bool nk_platform_remove_tree_steps(const char *path, const char *skip_child,
                                   NkRemoveStepFn step, void *ctx) {
    RemoveSteps steps = {step, ctx};
    bool kept = false;
    if (!tree_walk_top(path, skip_child, tree_remove_at, &steps, &kept)) return false;
    if (!skip_child || kept) return true;
    /* Nothing was kept: the emptied directory goes too. */
    return tree_walk_top(path, NULL, tree_remove_at, &steps, NULL);
}

bool nk_platform_remove_tree(const char *path, const char *skip_child) {
    return nk_platform_remove_tree_steps(path, skip_child, NULL, NULL);
}

bool nk_platform_remove_empty_dir(const char *path) {
    WCHAR wpath[32768];
    DWORD attributes;
    if (!path || !*path || !file_path(path, wpath, sizeof(wpath) / sizeof(wpath[0]))) {
        return false;
    }
    attributes = GetFileAttributesW(wpath);
    /* A link is not this directory: RemoveDirectoryW would remove the link, which
       POSIX rmdir refuses, so it is refused here too. */
    if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY) ||
        (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        return false;
    }
    return RemoveDirectoryW(wpath) != 0;
}

#if defined(NK_PLAYER_STATE_TEST_SEAMS)
static char s_test_broken_listing[256];

void nk_platform_test_break_listing(const char *folder_name) {
    snprintf(s_test_broken_listing, sizeof(s_test_broken_listing), "%s",
             folder_name ? folder_name : "");
}

static bool test_listing_breaks(const char *dir, size_t listed) {
    const char *name = strrchr(dir, '\\');
    if (!listed || !s_test_broken_listing[0] || !name ||
        strcmp(name + 1, s_test_broken_listing) != 0) return false;
    SetLastError(ERROR_READ_FAULT);
    return true;
}
#endif

/* FindNextFileW: false at the end with ERROR_NO_MORE_FILES, or with the read error. */
static bool listing_next(HANDLE find, WIN32_FIND_DATAW *data, const char *dir, size_t listed) {
#if defined(NK_PLAYER_STATE_TEST_SEAMS)
    if (test_listing_breaks(dir, listed)) return false;
#else
    (void)dir;
    (void)listed;
#endif
    return FindNextFileW(find, data) != 0;
}

bool nk_platform_list_files(const char *dir, NkDirFileFn fn, void *ctx) {
    if (!dir || !*dir || !fn) return false;
    char pattern[32768];
    int written = snprintf(pattern, sizeof(pattern), "%s\\*", dir);
    if (written < 0 || (size_t)written >= sizeof(pattern)) return false;
    WCHAR wpattern[32768];
    if (!file_path(pattern, wpattern, sizeof(wpattern) / sizeof(WCHAR))) return false;
    WIN32_FIND_DATAW data;
    HANDLE find = FindFirstFileW(wpattern, &data);
    if (find == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND;
    bool stopped = false;
    size_t listed = 0u;
    do {
        if (data.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) continue;
        ++listed;
        char name[1024];
        if (!wide_to_utf8(data.cFileName, name, sizeof(name))) continue;
        stopped = !fn(name, ctx);
    } while (!stopped && listing_next(find, &data, dir, listed));
    const bool whole = stopped || GetLastError() == ERROR_NO_MORE_FILES;
    FindClose(find);
    return whole;
}

/* Count or report skipped entries only for strict walks. */
static bool win32_list_dir(const char *dir, NkDirEntryFn fn, void *ctx, size_t *skipped,
                          NkDirFileFn skipped_name) {
    if (!dir || !*dir || !fn) return false;
    /* Extended-length buffers stay off the stack: a caller walking a tree may
       hold several of its own frames. */
    enum { WIDE_PATTERN_CHARS = 32768 };
    /* A cloud file that is not on this computer: reading it would download it. */
    const DWORD cloud = FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_OPEN |
                        FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS;
    const bool strict = skipped || skipped_name;
    char *pattern = (char *)malloc(WIDE_PATTERN_CHARS);
    WCHAR *wpattern = (WCHAR *)malloc(sizeof(WCHAR) * WIDE_PATTERN_CHARS);
    bool ok = false;
    if (skipped) *skipped = 0;
    if (pattern && wpattern) {
        int written = snprintf(pattern, WIDE_PATTERN_CHARS, "%s\\*", dir);
        if (written > 0 && written < WIDE_PATTERN_CHARS &&
            file_path(pattern, wpattern, WIDE_PATTERN_CHARS)) {
            WIN32_FIND_DATAW data;
            HANDLE find = FindFirstFileW(wpattern, &data);
            if (find == INVALID_HANDLE_VALUE) {
                ok = GetLastError() == ERROR_FILE_NOT_FOUND;
            } else {
                bool stopped = false;
                size_t listed = 0u;
                ok = true;
                do {
                    if (wcscmp(data.cFileName, L".") == 0 ||
                        wcscmp(data.cFileName, L"..") == 0) continue;
                    ++listed;
                    const bool usable = !(data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
                                        (!strict || !(data.dwFileAttributes & cloud));
                    if (!usable) {
                        if (skipped) ++*skipped;
                        if (!skipped_name) continue;
                    }
                    char name[1024];
                    if (!wide_to_utf8(data.cFileName, name, sizeof(name))) {
                        if (skipped_name) {
                            ok = false;
                            stopped = true;
                            break;
                        }
                        if (skipped) ++*skipped;
                        continue;
                    }
                    const bool keep_walking = usable
                        ? fn(name, (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0, ctx)
                        : skipped_name(name, ctx);
                    if (!keep_walking) {
                        stopped = true;
                        break;
                    }
                } while (listing_next(find, &data, dir, listed));
                if (strict && !stopped && GetLastError() != ERROR_NO_MORE_FILES) ok = false;
                FindClose(find);
            }
        }
    }
    free(pattern);
    free(wpattern);
    return ok;
}

bool nk_platform_list_dir(const char *dir, NkDirEntryFn fn, void *ctx) {
    return win32_list_dir(dir, fn, ctx, NULL, NULL);
}

bool nk_platform_list_dir_counted(const char *dir, NkDirEntryFn fn, void *ctx,
                                  size_t *skipped) {
    size_t none = 0;
    return win32_list_dir(dir, fn, ctx, skipped ? skipped : &none, NULL);
}

bool nk_platform_list_dir_report_skipped(const char *dir, NkDirEntryFn fn,
                                        NkDirFileFn skipped_name, void *ctx) {
    return skipped_name && win32_list_dir(dir, fn, ctx, NULL, skipped_name);
}

/* The reparse tags a sized listing reports as a link. Any other tag, such as a
   cloud file's, is an entry the listing cannot size. */
static bool reparse_tag_is_link(DWORD tag) {
    return tag == IO_REPARSE_TAG_SYMLINK || tag == IO_REPARSE_TAG_MOUNT_POINT;
}

#if defined(NK_PLAYER_STATE_TEST_SEAMS)
static bool s_test_no_file_ids;

void nk_platform_test_set_no_file_ids(bool refuse) {
    s_test_no_file_ids = refuse;
}
#endif

static BOOL listing_read(HANDLE folder, FILE_INFO_BY_HANDLE_CLASS level, void *out, DWORD size) {
#if defined(NK_PLAYER_STATE_TEST_SEAMS)
    if (s_test_no_file_ids && level != FileFullDirectoryInfo &&
        level != FileFullDirectoryRestartInfo) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
#endif
    return GetFileInformationByHandleEx(folder, level, out, size);
}

/* What a file system answers a listing level it does not have with. */
static bool listing_level_missing(DWORD error) {
    return error == ERROR_INVALID_PARAMETER || error == ERROR_NOT_SUPPORTED ||
           error == ERROR_INVALID_LEVEL || error == ERROR_INVALID_FUNCTION;
}

/* One folder handle returns names, sizes, attributes and file IDs in batches, so
   the walk makes no call per file. */
bool nk_platform_list_dir_sized(const char *dir, NkDirSizedFn fn, NkDirFileFn skipped_name,
                                void *ctx) {
    enum { LISTING_BYTES = 64 * 1024 };
    const DWORD cloud = FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_OPEN |
                        FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS;
    TreePath tree = {NULL, 0u};
    HANDLE handle = INVALID_HANDLE_VALUE;
    BY_HANDLE_FILE_INFORMATION folder;
    unsigned char *listing;
    bool ok = false;
    if (!dir || !*dir || !fn || !skipped_name) return false;
    tree.path = (WCHAR *)malloc(TREE_PATH_CAP * sizeof(WCHAR));
    listing = (unsigned char *)malloc(LISTING_BYTES);
    if (tree.path && listing && utf8_to_wide(dir, tree.path, TREE_PATH_CAP)) {
        tree.length = wcslen(tree.path);
        /* The folder itself: a link in its place is not listed through. */
        if (tree_path_extend(&tree)) {
            handle = CreateFileW(tree.path, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                                 OPEN_EXISTING,
                                 FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
        }
    }
    if (handle != INVALID_HANDLE_VALUE && GetFileInformationByHandle(handle, &folder)) {
        /* 128-bit file IDs (ReFS needs them); a file system without that level
           gives NTFS's 64-bit IDs, and one without file IDs gives names and sizes. */
        FILE_INFO_BY_HANDLE_CLASS level = FileIdExtdDirectoryInfo;
        bool extended = true, plain = false, first = true, stopped = false;
        ok = true;
        while (!stopped) {
            if (!listing_read(handle, level, listing, LISTING_BYTES)) {
                DWORD error = GetLastError();
                if (error == ERROR_NO_MORE_FILES || (first && error == ERROR_FILE_NOT_FOUND)) break;
                if (first && !plain && listing_level_missing(error)) {
                    plain = !extended;
                    extended = false;
                    level = plain ? FileFullDirectoryRestartInfo : FileIdBothDirectoryRestartInfo;
                    continue;
                }
                ok = false;
                break;
            }
            first = false;
            if (!extended) level = plain ? FileFullDirectoryInfo : FileIdBothDirectoryInfo;
            for (size_t offset = 0u; offset < LISTING_BYTES;) {
                const unsigned char *at = listing + offset;
                DWORD next, attributes, name_bytes, tag;
                LONGLONG end;
                const WCHAR *wide;
                NkDirSizedEntry entry;
                char name[1024];
                memset(&entry, 0, sizeof(entry));
                if (extended) {
                    const FILE_ID_EXTD_DIR_INFO *info = (const FILE_ID_EXTD_DIR_INFO *)at;
                    next = info->NextEntryOffset;
                    attributes = info->FileAttributes;
                    name_bytes = info->FileNameLength;
                    tag = info->ReparsePointTag;
                    end = info->EndOfFile.QuadPart;
                    entry.written = (uint64_t)info->LastWriteTime.QuadPart;
                    entry.changed = (uint64_t)info->ChangeTime.QuadPart;
                    wide = info->FileName;
                    memcpy(&entry.id_low, info->FileId.Identifier, 8u);
                    memcpy(&entry.id_high, info->FileId.Identifier + 8, 8u);
                } else if (plain) {
                    const FILE_FULL_DIR_INFO *info = (const FILE_FULL_DIR_INFO *)at;
                    next = info->NextEntryOffset;
                    attributes = info->FileAttributes;
                    name_bytes = info->FileNameLength;
                    /* EaSize holds the reparse tag here too (MS-FSCC 2.4.14). */
                    tag = info->EaSize;
                    end = info->EndOfFile.QuadPart;
                    wide = info->FileName;
                } else {
                    const FILE_ID_BOTH_DIR_INFO *info = (const FILE_ID_BOTH_DIR_INFO *)at;
                    next = info->NextEntryOffset;
                    attributes = info->FileAttributes;
                    name_bytes = info->FileNameLength;
                    /* EaSize holds the reparse tag of a reparse point (MS-FSCC 2.4.17). */
                    tag = info->EaSize;
                    end = info->EndOfFile.QuadPart;
                    entry.written = (uint64_t)info->LastWriteTime.QuadPart;
                    entry.changed = (uint64_t)info->ChangeTime.QuadPart;
                    wide = info->FileName;
                    entry.id_low = (uint64_t)info->FileId.QuadPart;
                }
                int units = (int)(name_bytes / sizeof(WCHAR));
                int written = units > 0 ? WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide,
                                                              units, name, (int)sizeof(name) - 1,
                                                              NULL, NULL)
                                        : 0;
                /* Windows allows a name with half a UTF-16 pair, which has no UTF-8 form and so
                   no path here: the entry is one the listing cannot size, its bad half shown as
                   U+FFFD. */
                const bool usable = written > 0;
                if (!usable && units > 0) {
                    written = WideCharToMultiByte(CP_UTF8, 0, wide, units, name,
                                                  (int)sizeof(name) - 1, NULL, NULL);
                }
                if (written <= 0) {
                    ok = false;
                    stopped = true;
                    break;
                }
                name[written] = '\0';
                if (strcmp(name, ".") != 0 && strcmp(name, "..") != 0) {
                    bool sized = true;
                    entry.name = name;
                    if (!usable) {
                        sized = false;
                    } else if (attributes & FILE_ATTRIBUTE_REPARSE_POINT) {
                        sized = reparse_tag_is_link(tag);
                        entry.kind = NK_DIR_ENTRY_LINK;
                        entry.id_low = entry.id_high = 0u;
                    } else if (attributes & cloud) {
                        sized = false;
                    } else if (attributes & FILE_ATTRIBUTE_DIRECTORY) {
                        entry.kind = NK_DIR_ENTRY_DIR;
                        entry.id_low = entry.id_high = 0u;
                    } else {
                        entry.kind = NK_DIR_ENTRY_FILE;
                        if (entry.id_low | entry.id_high) entry.volume = folder.dwVolumeSerialNumber;
                    }
                    if (entry.kind != NK_DIR_ENTRY_DIR) entry.bytes = end > 0 ? (uint64_t)end : 0u;
                    if (!(sized ? fn(&entry, ctx) : skipped_name(name, ctx))) {
                        stopped = true;
                        break;
                    }
#if defined(NK_PLAYER_STATE_TEST_SEAMS)
                    if (test_listing_breaks(dir, 1u)) {
                        ok = false;
                        stopped = true;
                        break;
                    }
#endif
                }
                if (next == 0u) break;
                offset += next;
            }
        }
    }
    if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
    free(listing);
    free(tree.path);
    return ok;
}

/* One walk of nk_platform_tree_tally: the folder it is in as an extended-length
   UTF-8 path, cut back after each level. */
typedef struct {
    NkTreeTally *tally;
    char *path;
    size_t cap, top_length;
    WCHAR *wide; /* a file's path, to ask for its number of names */
    const char *skip_child;
    uint32_t walk;
    bool ok;
} TreeTallyWalk;

/* A sum past 64 bits fails the walk: every total made of these names then fits too. */
static bool tree_tally_add(NkTreeTally *tally, const NkTreeName *name) {
    if (tally->stop && tally->stop(tally->stop_ctx)) return false;
    if (name->bytes > UINT64_MAX - tally->name_bytes) return false;
    if (tally->count == tally->capacity) {
        size_t capacity = tally->capacity ? tally->capacity * 2u : 256u;
        NkTreeName *grown = (NkTreeName *)realloc(tally->names, capacity * sizeof(*grown));
        if (!grown) return false;
        tally->names = grown;
        tally->capacity = capacity;
    }
    tally->names[tally->count++] = *name;
    tally->name_bytes += name->bytes;
    return true;
}

/* An entry the listing cannot size adds no bytes. */
static bool tree_tally_skipped(const char *name, void *ctx) {
    (void)name;
    ((TreeTallyWalk *)ctx)->tally->unsized++;
    return true;
}

/* The listing carries no number of names, so the file at w->path is asked for it.
   False, with *links unchanged, when the file cannot be opened for that. */
static bool tree_tally_links(TreeTallyWalk *w, uint32_t *links) {
    BY_HANDLE_FILE_INFORMATION info;
    HANDLE handle;
    BOOL ok;
    if (!file_path(w->path, w->wide, TREE_PATH_CAP)) return false;
    handle = CreateFileW(w->wide, FILE_READ_ATTRIBUTES,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                         OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                         NULL);
    if (handle == INVALID_HANDLE_VALUE) return false;
    ok = GetFileInformationByHandle(handle, &info);
    CloseHandle(handle);
    if (ok) *links = info.nNumberOfLinks;
    return ok != 0;
}

/* A file that is a walk's top has no listing to give its identity: the same volume and file ID
   (128 bits where the file system has them) come from the file. It keeps none, and counts as a
   file of its own, when it cannot be opened. */
static void tree_tally_identify(const WCHAR *path, NkTreeName *name) {
    BY_HANDLE_FILE_INFORMATION info;
    FILE_ID_INFO id;
    HANDLE handle = CreateFileW(path, FILE_READ_ATTRIBUTES,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                                OPEN_EXISTING,
                                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (handle == INVALID_HANDLE_VALUE) return;
    if (GetFileInformationByHandle(handle, &info)) {
        name->id_low = ((uint64_t)info.nFileIndexHigh << 32) | info.nFileIndexLow;
        if (GetFileInformationByHandleEx(handle, FileIdInfo, &id, sizeof(id))) {
            memcpy(&name->id_low, id.FileId.Identifier, 8u);
            memcpy(&name->id_high, id.FileId.Identifier + 8, 8u);
        }
        if (name->id_low | name->id_high) name->volume = info.dwVolumeSerialNumber;
        name->links = info.nNumberOfLinks;
    }
    CloseHandle(handle);
}

static bool tree_tally_entry(const NkDirSizedEntry *entry, void *ctx) {
    TreeTallyWalk *w = (TreeTallyWalk *)ctx;
    size_t length = strlen(w->path);
    int n;
    if (entry->kind == NK_DIR_ENTRY_LINK ||
        (length == w->top_length && w->skip_child && _stricmp(entry->name, w->skip_child) == 0))
        return true;
    n = snprintf(w->path + length, w->cap - length, "\\%s", entry->name);
    if (n <= 0 || (size_t)n >= w->cap - length) {
        w->ok = false;
    } else if (entry->kind == NK_DIR_ENTRY_DIR) {
        w->ok = nk_platform_list_dir_sized(w->path, tree_tally_entry, tree_tally_skipped, w) &&
                w->ok;
    } else {
        NkTreeName name = {entry->volume, entry->id_high, entry->id_low, entry->bytes, 0u, w->walk};
        /* A file that cannot be opened for its number of names (one another program is
           deleting, or one gone since the listing) keeps 0, not known, and counts as the
           listing sized it, as if every name it has were in the walks. Failing the walk
           instead would count nothing of the whole folder for that one file. */
        if (w->tally->want_links) (void)tree_tally_links(w, &name.links);
        w->ok = tree_tally_add(w->tally, &name);
    }
    w->path[length] = '\0';
    return w->ok;
}

/* The walk keeps the extended-length form of path, so a tree deeper than MAX_PATH
   is listed and its files opened. */
bool nk_platform_tree_tally(NkTreeTally *tally, const char *path, const char *skip_child,
                            uint32_t walk) {
    TreePath tree = {NULL, 0u};
    TreeTallyWalk w;
    uint64_t size = 0u, name_bytes;
    NkEntryKind kind = NK_ENTRY_UNKNOWN;
    size_t count, unsized;
    bool ok = false;
    if (!tally || !path || !*path || walk >= 32u) return false;
    count = tally->count;
    unsized = tally->unsized;
    name_bytes = tally->name_bytes;
    memset(&w, 0, sizeof(w));
    w.cap = TREE_PATH_CAP * 3u;
    tree.path = (WCHAR *)malloc(TREE_PATH_CAP * sizeof(WCHAR));
    if (tree.path && utf8_to_wide(path, tree.path, TREE_PATH_CAP)) {
        tree.length = wcslen(tree.path);
        if (tree_path_extend(&tree)) kind = inspect_entry_wide(tree.path, &size);
    }
    if (kind == NK_ENTRY_FILE) {
        NkTreeName name = {0u, 0u, 0u, size, 0u, walk};
        if (tally->want_links) tree_tally_identify(tree.path, &name);
        ok = tree_tally_add(tally, &name);
    } else if (kind == NK_ENTRY_DIRECTORY) {
        w.tally = tally;
        w.skip_child = skip_child;
        w.walk = walk;
        w.ok = true;
        w.path = (char *)malloc(w.cap);
        w.wide = (WCHAR *)malloc(TREE_PATH_CAP * sizeof(WCHAR));
        ok = w.path && w.wide && wide_to_utf8(tree.path, w.path, w.cap);
        if (ok) {
            w.top_length = strlen(w.path);
            ok = nk_platform_list_dir_sized(w.path, tree_tally_entry, tree_tally_skipped, &w) &&
                 w.ok;
        }
    } else {
        ok = kind != NK_ENTRY_UNKNOWN;
    }
    free(w.path);
    free(w.wide);
    free(tree.path);
    if (!ok) {
        tally->count = count;
        tally->unsized = unsized;
        tally->name_bytes = name_bytes;
    }
    return ok;
}

static bool tree_name_identified(const NkTreeName *name) {
    return (name->volume | name->id_high | name->id_low) != 0u;
}

static int tree_name_order(const void *a, const void *b) {
    const NkTreeName *x = (const NkTreeName *)a, *y = (const NkTreeName *)b;
    if (x->volume != y->volume) return x->volume < y->volume ? -1 : 1;
    if (x->id_high != y->id_high) return x->id_high < y->id_high ? -1 : 1;
    if (x->id_low != y->id_low) return x->id_low < y->id_low ? -1 : 1;
    return 0;
}

/* The names of one file sort next to each other. A name with no identity is a
   file of its own. */
void nk_platform_tree_tally_files(NkTreeTally *tally, NkTreeFileFn fn, void *ctx) {
    if (!tally || !fn) return;
    if (tally->count > 1u) qsort(tally->names, tally->count, sizeof(*tally->names), tree_name_order);
    for (size_t i = 0u; i < tally->count;) {
        const NkTreeName *file = &tally->names[i];
        uint32_t walks = 0u, names = 0u, links = 0u;
        do {
            walks |= 1u << tally->names[i].walk;
            if (tally->names[i].links > links) links = tally->names[i].links;
            ++names;
            ++i;
        } while (i < tally->count && tree_name_identified(file) &&
                 tree_name_order(file, &tally->names[i]) == 0);
        fn(file->bytes, walks, links == 0u || names >= links, ctx);
    }
}

void nk_platform_tree_tally_free(NkTreeTally *tally) {
    if (!tally) return;
    free(tally->names);
    memset(tally, 0, sizeof(*tally));
}

static void tree_size_file(uint64_t bytes, uint32_t walks, bool every_name, void *ctx) {
    (void)walks;
    (void)every_name;
    *(uint64_t *)ctx += bytes;
}

bool nk_platform_tree_size(const char *path, const char *skip_child, uint64_t *out_bytes) {
    NkTreeTally tally;
    bool ok;
    if (!out_bytes) return false;
    *out_bytes = 0;
    memset(&tally, 0, sizeof(tally));
    ok = nk_platform_tree_tally(&tally, path, skip_child, 0u);
    if (ok) nk_platform_tree_tally_files(&tally, tree_size_file, out_bytes);
    nk_platform_tree_tally_free(&tally);
    return ok;
}

bool nk_platform_sync_file(FILE *f) {
    /* A flush that failed before this one emptied the buffer, so only ferror still knows of it. */
    if (!f || fflush(f) != 0 || ferror(f)) return false;
    intptr_t os = _get_osfhandle(_fileno(f));
    if (os == -1) return false;
    return FlushFileBuffers((HANDLE)os) != 0;
}

bool nk_platform_random_bytes(void *out, size_t n) {
    unsigned char *bytes = (unsigned char *)out;
    if (!out && n) return false;
    for (size_t i = 0; i < n; i++) {
        unsigned int r = 0;
        if (rand_s(&r) != 0) return false;
        bytes[i] = (unsigned char)r;
    }
    return true;
}

/* FlushFileBuffers answers one of these when the file system has no flush for a directory,
   as fsync answers EINVAL on POSIX. Any other error is a flush that failed. Measured on
   Windows 11 (#5447): NTFS flushes, a folder of an SMB share answers ERROR_INVALID_FUNCTION. */
static bool win32_directory_flush_unsupported(DWORD error) {
    return error == ERROR_INVALID_FUNCTION || error == ERROR_NOT_SUPPORTED ||
           error == ERROR_INVALID_PARAMETER;
}

bool nk_platform_win32_sync_dir_with(const char *dir, int (__stdcall *flush)(void *handle)) {
    WCHAR wdir[32768];
    if (!dir || !*dir || !file_path(dir, wdir, sizeof(wdir) / sizeof(wdir[0]))) return false;
    /* The directory handle needs write access for FlushFileBuffers. */
    HANDLE handle = CreateFileW(wdir, FILE_ADD_FILE | FILE_READ_ATTRIBUTES,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                                OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (handle == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info;
    bool synced = GetFileInformationByHandle(handle, &info) &&
                  (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
                  (flush(handle) != 0 ||
                   win32_directory_flush_unsupported(GetLastError()));
    CloseHandle(handle);
    return synced;
}

bool nk_platform_sync_dir(const char *dir) {
    return nk_platform_win32_sync_dir_with(dir, FlushFileBuffers);
}

/* Stops a card reader with no card raising a system dialog while the calling thread works on
 * drives: it answers "not ready" instead. quiet_drive_errors_end puts the old mode back. */
static BOOL quiet_drive_errors_begin(DWORD *previous_mode) {
    *previous_mode = 0;
    return SetThreadErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX, previous_mode);
}

static void quiet_drive_errors_end(BOOL mode_set, DWORD previous_mode) {
    if (mode_set) SetThreadErrorMode(previous_mode, NULL);
}

/* The drive type of a volume root (a drive letter's root, a share's root or a mounted-folder
 * root), asked with no system dialog. The drive scan below and nk_platform_volume_info both ask here. */
static UINT drive_type_quiet(const WCHAR *volume_root) {
    DWORD previous_mode;
    const BOOL mode_set = quiet_drive_errors_begin(&previous_mode);
    const UINT type = GetDriveTypeW(volume_root);
    quiet_drive_errors_end(mode_set, previous_mode);
    return type;
}

NkVolumeKind nk_platform_volume_kind_from_drive_type(unsigned int drive_type) {
    switch (drive_type) {
        case DRIVE_FIXED:
        case DRIVE_RAMDISK:   return NK_VOLUME_FIXED;
        case DRIVE_REMOVABLE: return NK_VOLUME_REMOVABLE;
        case DRIVE_REMOTE:    return NK_VOLUME_REMOTE;
        default:              return NK_VOLUME_OTHER; /* CD-ROM, unknown, no root */
    }
}

void nk_platform_list_drive_roots(NkDirFileFn fn, void *ctx) {
    if (!fn) return;
    const DWORD drives = GetLogicalDrives();
    DWORD previous_mode;
    const BOOL mode_set = quiet_drive_errors_begin(&previous_mode);
    for (int letter = 0; letter < 26; letter++) {
        if ((drives & (1ul << letter)) == 0) continue;
        const WCHAR wroot[4] = { (WCHAR)(L'A' + letter), L':', L'\\', 0 };
        const UINT type = drive_type_quiet(wroot);
        if (type != DRIVE_REMOVABLE && type != DRIVE_FIXED) continue;
        const char root[4] = { (char)('A' + letter), ':', '\\', 0 };
        if (!fn(root, ctx)) break;
    }
    quiet_drive_errors_end(mode_set, previous_mode);
}

int64_t nk_platform_get_file_size(const char *path) {
    if (!path) return -1;
    WCHAR wpath[32768];
    if (!file_path(path, wpath, sizeof(wpath) / sizeof(WCHAR))) return -1;
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(wpath, GetFileExInfoStandard, &fad)) {
        return -1;
    }
    LARGE_INTEGER size;
    size.LowPart = fad.nFileSizeLow;
    size.HighPart = (LONG)fad.nFileSizeHigh;
    return (int64_t)size.QuadPart;
}

bool nk_platform_mkdir_p(const char *dir_path) {
    if (!dir_path || !*dir_path) return false;
    WCHAR wpath[32768];
#if defined(NK_PLAYER_STATE_TEST_SEAMS)
    if (classic_limits && nk_platform_path_exceeds_limit(dir_path, true)) return false;
#endif
    if (!file_path(dir_path, wpath, sizeof(wpath) / sizeof(WCHAR))) return false;

    /* The first missing folder that could not be made is why the rest could not. A prefix
       that is no folder, such as the server of a network path, fails too: a folder found or
       made below it shows that it was not the cause. */
    DWORD cause = ERROR_SUCCESS;
    WCHAR *start = wpath;
    if (wcsncmp(start, L"\\\\?\\", 4) == 0) start += 4;
    if ((start != wpath && wcsncmp(start, L"UNC\\", 4) == 0) ||
        (start == wpath && wcsncmp(start, L"\\\\", 2) == 0)) {
        /* Neither the server nor the share is a folder we can create. */
        start += start == wpath ? 2 : 4;
        for (unsigned part = 0; part < 2; ++part) {
            start += wcscspn(start, L"\\");
            if (*start) ++start;
        }
    }
    for (WCHAR *p = start; *p; p++) {
        if (*p == L'/' || *p == L'\\') {
            WCHAR orig = *p;
            *p = L'\0';
            size_t sublen = wcslen(wpath);
            if (sublen > 2 && wpath[sublen - 1] != L':') {
                DWORD failed = CreateDirectoryW(wpath, NULL) ? ERROR_SUCCESS : GetLastError();
                if (failed == ERROR_SUCCESS || failed == ERROR_ALREADY_EXISTS ||
                    GetFileAttributesW(wpath) != INVALID_FILE_ATTRIBUTES) {
                    cause = ERROR_SUCCESS;
                } else if (cause == ERROR_SUCCESS) {
                    cause = failed;
                }
            }
            *p = orig;
        }
    }
    if (!CreateDirectoryW(wpath, NULL) && cause == ERROR_SUCCESS) cause = GetLastError();
    DWORD attrs = GetFileAttributesW(wpath);
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)) return true;
    if (cause != ERROR_SUCCESS) SetLastError(cause);
    return false;
}

/* RtlAreLongPathsEnabled (Windows 10 1607 and later) is true only when both the
 * process manifest and the system allow paths past MAX_PATH. */
static bool win32_long_paths_enabled(void) {
    typedef BOOLEAN (WINAPI *LongPathsEnabledFn)(void);
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (!ntdll) return false;
    FARPROC proc = GetProcAddress(ntdll, "RtlAreLongPathsEnabled");
    if (!proc) return false;
    LongPathsEnabledFn enabled;
    memcpy(&enabled, &proc, sizeof(enabled));
    return enabled() != 0;
}

bool nk_platform_external_path_too_long(const char *path, bool build) {
    WCHAR wide[32768];
    if (!path || !*path || (!build && win32_long_paths_enabled())) return false;
    if (!utf8_to_wide(path, wide, 32768)) return true;
    DWORD need = GetFullPathNameW(wide, 0, NULL, NULL);
    return !need || need > (build ? MAX_PATH - 12u : MAX_PATH);
}

bool nk_platform_path_exceeds_limit(const char *path, bool is_directory) {
    if (!path || !*path) return false;
    WCHAR wide[32768];
#if defined(NK_PLAYER_STATE_TEST_SEAMS)
    if (classic_limits && strncmp(path, "\\\\?\\", 4) != 0 && utf8_to_wide(path, wide, 32768))
        return GetFullPathNameW(wide, 0, NULL, NULL) > (is_directory ? MAX_PATH - 12u : MAX_PATH);
#endif
    (void)is_directory;
    if (!nk_win32_path(path, wide, 32768))
        return GetLastError() == ERROR_FILENAME_EXCED_RANGE ||
               GetLastError() == ERROR_INSUFFICIENT_BUFFER;
    return false;
}

bool nk_platform_mkdir_p_private(const char *dir_path) {
    /* Application-data directories inherit the per-user ACL established by
     * Windows. Keep the same wide-character path handling as mkdir_p so a
     * UTF-8 title path cannot fall back to the ANSI filesystem APIs. */
    return nk_platform_mkdir_p(dir_path);
}

int nk_platform_mkdir_exclusive_private(const char *dir_path) {
    if (!dir_path || !*dir_path) return -1;
    WCHAR wpath[32768];
#if defined(NK_PLAYER_STATE_TEST_SEAMS)
    if (classic_limits && nk_platform_path_exceeds_limit(dir_path, true)) return -1;
#endif
    if (!file_path(dir_path, wpath, sizeof(wpath) / sizeof(wpath[0]))) return -1;
    if (CreateDirectoryW(wpath, NULL)) return 0;
    return GetLastError() == ERROR_ALREADY_EXISTS ? 1 : -1;
}

FILE *nk_platform_fopen_private(const char *path, const char *mode) {
    if (!path || !mode || mode[0] != 'w' || strchr(mode, '+') != NULL) return NULL;
    WCHAR wpath[32768];
    WCHAR wmode[32];
    if (!file_path(path, wpath, sizeof(wpath) / sizeof(wpath[0])) ||
        !utf8_to_wide(mode, wmode, sizeof(wmode) / sizeof(wmode[0]))) return NULL;
    if (!strchr(mode, 'x')) return _wfopen(wpath, wmode);
    /* CREATE_NEW, not the CRT's "x": an older msvcrt.dll refuses that mode letter. It fails
       when a file already answers to the name, by its long name, its 8.3 short name or any
       letter case of either. */
    HANDLE handle = CreateFileW(wpath, GENERIC_WRITE, 0, NULL, CREATE_NEW,
                                FILE_ATTRIBUTE_NORMAL, NULL);
    if (handle == INVALID_HANDLE_VALUE) {
        DWORD why = GetLastError();
        errno = why == ERROR_FILE_EXISTS || why == ERROR_ALREADY_EXISTS     ? EEXIST
                : why == ERROR_ACCESS_DENIED                                ? EACCES
                : why == ERROR_FILE_NOT_FOUND || why == ERROR_PATH_NOT_FOUND ? ENOENT
                                                                          : EIO;
        return NULL;
    }
    int fd = _open_osfhandle((intptr_t)handle, _O_WRONLY | _O_BINARY);
    if (fd < 0) {
        CloseHandle(handle);
        return NULL;
    }
    FILE *file = _fdopen(fd, "wb");
    if (!file) _close(fd);
    return file;
}

/* RtlGetVersion reports the real version; GetVersionEx reports what the program's manifest
   allows. It is read from ntdll, which every process has loaded. */
typedef LONG(WINAPI *NkRtlGetVersion)(OSVERSIONINFOW *);

bool nk_platform_os_description(char *out, size_t out_size) {
    if (!out || out_size == 0u) return false;
    out[0] = '\0';
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    NkRtlGetVersion get_version =
        ntdll ? (NkRtlGetVersion)(void (*)(void))GetProcAddress(ntdll, "RtlGetVersion") : NULL;
    OSVERSIONINFOW info;
    memset(&info, 0, sizeof(info));
    info.dwOSVersionInfoSize = sizeof(info);
    if (!get_version || get_version(&info) != 0) return false;
    const int written = snprintf(out, out_size, "Windows %lu.%lu.%lu",
                                 (unsigned long)info.dwMajorVersion,
                                 (unsigned long)info.dwMinorVersion,
                                 (unsigned long)info.dwBuildNumber);
    if (written <= 0 || (size_t)written >= out_size) {
        out[0] = '\0';
        return false;
    }
    return true;
}

bool nk_platform_credential_store_available(void) {
    return true;
}

bool nk_platform_credential_read(const char *target, char *username, size_t username_size,
                                char *secret, size_t secret_size) {
    if (username && username_size) username[0] = '\0';
    if (secret && secret_size) secret[0] = '\0';
    if (!target || !username || username_size == 0u || !secret || secret_size < 2u) return false;
    WCHAR wtarget[512];
    if (!utf8_to_wide(target, wtarget, sizeof(wtarget) / sizeof(wtarget[0]))) return false;
    PCREDENTIALW credential = NULL;
    if (!CredReadW(wtarget, CRED_TYPE_GENERIC, 0u, &credential) || !credential) return false;

    const size_t blob_size = credential->CredentialBlobSize;
    bool ok = credential->CredentialBlob && blob_size > 0u && blob_size < secret_size &&
              memchr(credential->CredentialBlob, '\0', blob_size) == NULL &&
              credential->UserName &&
              wide_to_utf8(credential->UserName, username, username_size);
    if (ok) {
        memcpy(secret, credential->CredentialBlob, blob_size);
        secret[blob_size] = '\0';
    } else {
        username[0] = '\0';
        secret[0] = '\0';
    }
    CredFree(credential);
    return ok;
}

bool nk_platform_credential_write(const char *target, const char *username, const char *secret) {
    if (!target || !username || !username[0] || !secret || !secret[0]) return false;
    const size_t secret_size = strlen(secret);
    if (secret_size > CRED_MAX_CREDENTIAL_BLOB_SIZE || secret_size > UINT32_MAX) return false;
    WCHAR wtarget[512];
    WCHAR wusername[512];
    if (!utf8_to_wide(target, wtarget, sizeof(wtarget) / sizeof(wtarget[0])) ||
        !utf8_to_wide(username, wusername, sizeof(wusername) / sizeof(wusername[0]))) return false;
    CREDENTIALW credential;
    memset(&credential, 0, sizeof credential);
    credential.Type = CRED_TYPE_GENERIC;
    credential.TargetName = wtarget;
    credential.UserName = wusername;
    credential.CredentialBlobSize = (DWORD)secret_size;
    credential.CredentialBlob = (LPBYTE)secret;
    credential.Persist = CRED_PERSIST_LOCAL_MACHINE;
    return CredWriteW(&credential, 0u) != 0;
}

bool nk_platform_credential_delete(const char *target) {
    if (!target || !target[0]) return false;
    WCHAR wtarget[512];
    if (!utf8_to_wide(target, wtarget, sizeof(wtarget) / sizeof(wtarget[0]))) return false;
    if (CredDeleteW(wtarget, CRED_TYPE_GENERIC, 0u)) return true;
    return GetLastError() == ERROR_NOT_FOUND;
}

static bool guest_memory_channel_names(const char *name, char *frame, size_t frame_size,
                                      char *ack, size_t ack_size,
                                      char *stop, size_t stop_size) {
    if (!name || !name[0] || !frame || !ack || !stop) return false;
    int frame_len = snprintf(frame, frame_size, "%s.frame", name);
    int ack_len = snprintf(ack, ack_size, "%s.ack", name);
    int stop_len = snprintf(stop, stop_size, "%s.stop", name);
    return frame_len > 0 && (size_t)frame_len < frame_size &&
           ack_len > 0 && (size_t)ack_len < ack_size &&
           stop_len > 0 && (size_t)stop_len < stop_size;
}

static bool guest_memory_channel_size(size_t arena_size, SIZE_T *view_size) {
    if (!view_size || arena_size == 0u ||
        arena_size > SIZE_MAX - NK_GUEST_MEMORY_CHANNEL_CONTROL_BYTES) return false;
    const size_t total = arena_size + NK_GUEST_MEMORY_CHANNEL_CONTROL_BYTES;
    *view_size = (SIZE_T)total;
    return (size_t)*view_size == total;
}

/* The channel's section is the game's whole memory and its events pace every frame. The default
 * descriptor lets any process of this user open them, and its implicit label forbids a lower
 * integrity level only to write: such a process could read the arena. These objects allow this
 * user alone, and their label forbids a lower level to read or write. LocalFree the result. */
static PSECURITY_DESCRIPTOR guest_memory_channel_security(void) {
    HANDLE token = NULL;
    union {
        TOKEN_USER user;
        BYTE bytes[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
    } user;
    union {
        TOKEN_MANDATORY_LABEL label;
        BYTE bytes[sizeof(TOKEN_MANDATORY_LABEL) + SECURITY_MAX_SID_SIZE];
    } level;
    DWORD got = 0u;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return NULL;
    const bool queried =
        GetTokenInformation(token, TokenUser, &user, sizeof user, &got) &&
        GetTokenInformation(token, TokenIntegrityLevel, &level, sizeof level, &got);
    CloseHandle(token);
    if (!queried) return NULL;
    LPWSTR user_sid = NULL, level_sid = NULL;
    PSECURITY_DESCRIPTOR descriptor = NULL;
    if (ConvertSidToStringSidW(user.user.User.Sid, &user_sid) &&
        ConvertSidToStringSidW(level.label.Label.Sid, &level_sid)) {
        WCHAR sddl[512];
        const int length = swprintf(sddl, sizeof sddl / sizeof sddl[0],
                                    L"D:P(A;;GA;;;%ls)S:(ML;;NWNR;;;%ls)", user_sid, level_sid);
        if (length <= 0 || (size_t)length >= sizeof sddl / sizeof sddl[0] ||
            !ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1,
                                                                  &descriptor, NULL))
            descriptor = NULL;
    }
    if (user_sid) LocalFree(user_sid);
    if (level_sid) LocalFree(level_sid);
    return descriptor;
}

/* A name another process made first is not this channel's: it could release or stall frames. */
static HANDLE guest_memory_channel_new_event(SECURITY_ATTRIBUTES *security, BOOL manual_reset,
                                             const WCHAR *name) {
    SetLastError(ERROR_SUCCESS);
    HANDLE event = CreateEventW(security, manual_reset, FALSE, name);
    if (event && GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(event);
        return NULL;
    }
    return event;
}

static bool guest_memory_channel_open_events(NkGuestMemoryChannel *channel,
                                             const char *name, SECURITY_ATTRIBUTES *create) {
    char frame_name[256], ack_name[256], stop_name[256];
    WCHAR frame_wide[256], ack_wide[256], stop_wide[256];
    if (!guest_memory_channel_names(name, frame_name, sizeof frame_name,
                                    ack_name, sizeof ack_name,
                                    stop_name, sizeof stop_name) ||
        !utf8_to_wide(frame_name, frame_wide, sizeof frame_wide / sizeof frame_wide[0]) ||
        !utf8_to_wide(ack_name, ack_wide, sizeof ack_wide / sizeof ack_wide[0]) ||
        !utf8_to_wide(stop_name, stop_wide, sizeof stop_wide / sizeof stop_wide[0])) {
        return false;
    }
    if (create) {
        channel->frame_event = guest_memory_channel_new_event(create, FALSE, frame_wide);
        channel->ack_event = guest_memory_channel_new_event(create, FALSE, ack_wide);
        channel->stop_event = guest_memory_channel_new_event(create, TRUE, stop_wide);
    } else {
        channel->frame_event = OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, frame_wide);
        channel->ack_event = OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, ack_wide);
        channel->stop_event = OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, stop_wide);
    }
    return channel->frame_event && channel->ack_event && channel->stop_event;
}

bool nk_platform_guest_memory_channel_create(NkGuestMemoryChannel *channel,
                                             const char *name, size_t arena_size) {
    if (!channel) return false;
    memset(channel, 0, sizeof(*channel));
    SIZE_T view_size = 0;
    WCHAR wide_name[256];
    if (!name || strlen(name) >= sizeof channel->name ||
        !guest_memory_channel_size(arena_size, &view_size) ||
        !utf8_to_wide(name, wide_name, sizeof wide_name / sizeof wide_name[0])) return false;

    SECURITY_ATTRIBUTES security;
    memset(&security, 0, sizeof security);
    security.nLength = sizeof security;
    security.lpSecurityDescriptor = guest_memory_channel_security();
    security.bInheritHandle = FALSE;
    if (!security.lpSecurityDescriptor) return false;
    SetLastError(ERROR_SUCCESS);
    HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, &security, PAGE_READWRITE,
                                        (DWORD)((uint64_t)view_size >> 32),
                                        (DWORD)(uint64_t)view_size, wide_name);
    if (!mapping || GetLastError() == ERROR_ALREADY_EXISTS) {
        if (mapping) CloseHandle(mapping);
        LocalFree(security.lpSecurityDescriptor);
        return false;
    }
    channel->mapping_handle = mapping;
    channel->view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, view_size);
    if (!channel->view) {
        LocalFree(security.lpSecurityDescriptor);
        nk_platform_guest_memory_channel_close(channel);
        return false;
    }
    channel->control = (NkGuestMemoryChannelControl *)channel->view;
    channel->arena = (uint8_t *)channel->view + NK_GUEST_MEMORY_CHANNEL_CONTROL_BYTES;
    channel->arena_size = arena_size;
    channel->owner = true;
    snprintf(channel->name, sizeof channel->name, "%s", name);
    memset(channel->view, 0, NK_GUEST_MEMORY_CHANNEL_CONTROL_BYTES);
    (void)InterlockedExchange((volatile LONG *)&channel->control->notification_ring_slots,
                              (LONG)NK_GUEST_MEMORY_NOTIFICATION_RING);
    (void)InterlockedExchange((volatile LONG *)&channel->control->owner_pid,
                              (LONG)GetCurrentProcessId());
    const bool events = guest_memory_channel_open_events(channel, name, &security);
    LocalFree(security.lpSecurityDescriptor);
    if (!events) {
        nk_platform_guest_memory_channel_close(channel);
        return false;
    }
    return true;
}

bool nk_platform_guest_memory_channel_open(NkGuestMemoryChannel *channel,
                                           const char *name, size_t arena_size) {
    if (!channel) return false;
    memset(channel, 0, sizeof(*channel));
    SIZE_T view_size = 0;
    WCHAR wide_name[256];
    if (!name || strlen(name) >= sizeof channel->name ||
        !guest_memory_channel_size(arena_size, &view_size) ||
        !utf8_to_wide(name, wide_name, sizeof wide_name / sizeof wide_name[0])) return false;
    HANDLE mapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, wide_name);
    if (!mapping) return false;
    channel->mapping_handle = mapping;
    channel->view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, view_size);
    if (!channel->view) {
        nk_platform_guest_memory_channel_close(channel);
        return false;
    }
    channel->control = (NkGuestMemoryChannelControl *)channel->view;
    channel->arena = (uint8_t *)channel->view + NK_GUEST_MEMORY_CHANNEL_CONTROL_BYTES;
    channel->arena_size = arena_size;
    snprintf(channel->name, sizeof channel->name, "%s", name);
    LONG owner_pid = InterlockedCompareExchange(
        (volatile LONG *)&channel->control->owner_pid, 0, 0);
    if (owner_pid <= 0) {
        nk_platform_guest_memory_channel_close(channel);
        return false;
    }
    channel->owner_process = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)owner_pid);
    if (!channel->owner_process) {
        nk_platform_guest_memory_channel_close(channel);
        return false;
    }
    if (!guest_memory_channel_open_events(channel, name, NULL)) {
        nk_platform_guest_memory_channel_close(channel);
        return false;
    }
    (void)InterlockedExchange((volatile LONG *)&channel->control->runtime_pid,
                              (LONG)GetCurrentProcessId());
    return true;
}

int nk_platform_guest_memory_channel_wait_frame(NkGuestMemoryChannel *channel) {
    if (!channel || !channel->frame_event || !channel->stop_event) return -1;
    HANDLE handles[2] = {(HANDLE)channel->stop_event, (HANDLE)channel->frame_event};
    DWORD result = WaitForMultipleObjects(2u, handles, FALSE, INFINITE);
    if (result == WAIT_OBJECT_0) return 0;
    if (result == WAIT_OBJECT_0 + 1u) return 1;
    return -1;
}

bool nk_platform_guest_memory_channel_ack_frame(NkGuestMemoryChannel *channel) {
    return channel && channel->ack_event && SetEvent((HANDLE)channel->ack_event) != 0;
}

static DWORD WINAPI guest_memory_channel_service_main(LPVOID parameter) {
    NkGuestMemoryChannel *channel = (NkGuestMemoryChannel *)parameter;
    LONG ended = 0;
    for (;;) {
        const int frame = nk_platform_guest_memory_channel_wait_frame(channel);
        if (frame <= 0) {
            ended = frame;
            break;
        }
        channel->service_frame(channel->service_context);
        if (!nk_platform_guest_memory_channel_ack_frame(channel)) {
            ended = -1;
            break;
        }
    }
    /* An OS failure here must not leave the runtime waiting for an acknowledgement. */
    if (ended < 0) nk_platform_guest_memory_channel_stop(channel);
    (void)InterlockedExchange((volatile LONG *)&channel->service_state, ended);
    return 0u;
}

bool nk_platform_guest_memory_channel_serve(NkGuestMemoryChannel *channel,
                                            void (*frame)(void *context), void *context) {
    if (!channel || !frame || !channel->owner || !channel->frame_event ||
        !channel->ack_event || !channel->stop_event || channel->service_thread) return false;
    channel->service_frame = frame;
    channel->service_context = context;
    (void)InterlockedExchange((volatile LONG *)&channel->service_state, 1);
    HANDLE thread = CreateThread(NULL, 0u, guest_memory_channel_service_main, channel, 0u, NULL);
    if (!thread) {
        (void)InterlockedExchange((volatile LONG *)&channel->service_state, 0);
        channel->service_frame = NULL;
        channel->service_context = NULL;
        return false;
    }
    channel->service_thread = thread;
    return true;
}

int nk_platform_guest_memory_channel_serving(NkGuestMemoryChannel *channel) {
    if (!channel || !channel->service_thread) return 0;
    return (int)InterlockedCompareExchange((volatile LONG *)&channel->service_state, 0, 0);
}

bool nk_platform_guest_memory_channel_runtime_attached(const NkGuestMemoryChannel *channel) {
    if (!channel || !channel->control) return false;
    return InterlockedCompareExchange((volatile LONG *)&channel->control->runtime_pid, 0, 0) != 0;
}

bool nk_platform_guest_memory_channel_sync_vblank(NkGuestMemoryChannel *channel) {
    if (!channel || !channel->frame_event || !channel->ack_event || !channel->stop_event ||
        !SetEvent((HANDLE)channel->frame_event)) return false;
    HANDLE handles[3] = {(HANDLE)channel->stop_event, (HANDLE)channel->ack_event,
                         (HANDLE)channel->owner_process};
    const DWORD count = channel->owner_process ? 3u : 2u;
    DWORD result = WaitForMultipleObjects(count, handles, FALSE, INFINITE);
    return result == WAIT_OBJECT_0 + 1u;
}

void nk_platform_guest_memory_channel_stop(NkGuestMemoryChannel *channel) {
    if (!channel) return;
    if (channel->stop_event) (void)SetEvent((HANDLE)channel->stop_event);
    if (channel->ack_event) (void)SetEvent((HANDLE)channel->ack_event);
}

void nk_platform_guest_memory_channel_close(NkGuestMemoryChannel *channel) {
    if (!channel) return;
    if (channel->service_thread) {
        /* The thread reads the arena inside frame(): it ends before the view goes. */
        nk_platform_guest_memory_channel_stop(channel);
        (void)WaitForSingleObject((HANDLE)channel->service_thread, INFINITE);
        CloseHandle((HANDLE)channel->service_thread);
    }
    if (channel->view) UnmapViewOfFile(channel->view);
    if (channel->mapping_handle) CloseHandle((HANDLE)channel->mapping_handle);
    if (channel->owner_process) CloseHandle((HANDLE)channel->owner_process);
    if (channel->frame_event) CloseHandle((HANDLE)channel->frame_event);
    if (channel->ack_event) CloseHandle((HANDLE)channel->ack_event);
    if (channel->stop_event) CloseHandle((HANDLE)channel->stop_event);
    memset(channel, 0, sizeof(*channel));
}

bool nk_platform_guest_memory_channel_notify(NkGuestMemoryChannel *channel, const char *text) {
    if (!channel || !channel->control || !text ||
        strlen(text) >= sizeof channel->control->notification) return false;
    NkGuestMemoryChannelControl *control = channel->control;
    /* One writer, the player: message n goes to its ring slot before n is published. */
    const uint32_t next = (uint32_t)InterlockedCompareExchange(
                              (volatile LONG *)&control->notification_sequence, 0, 0) + 1u;
    snprintf(control->notification_ring[next % NK_GUEST_MEMORY_NOTIFICATION_RING],
             sizeof control->notification_ring[0], "%s", text);
    snprintf(control->notification, sizeof control->notification, "%s", text);
    MemoryBarrier();
    (void)InterlockedIncrement((volatile LONG *)&channel->control->notification_sequence);
    return true;
}

bool nk_platform_guest_memory_channel_read_notification(NkGuestMemoryChannel *channel,
                                                        uint32_t *seen_sequence,
                                                        char *text, size_t text_size) {
    if (!channel || !channel->control || !seen_sequence || !text || text_size == 0u) return false;
    NkGuestMemoryChannelControl *control = channel->control;
    const uint32_t before = (uint32_t)InterlockedCompareExchange(
        (volatile LONG *)&control->notification_sequence, 0, 0);
    if (before == *seen_sequence) return false;
    const bool ring = InterlockedCompareExchange(
        (volatile LONG *)&control->notification_ring_slots, 0, 0) ==
        (LONG)NK_GUEST_MEMORY_NOTIFICATION_RING;
    /* The oldest unread message the ring still holds, or the newest from a player without it.
     * The player writes message n + RING into the slot of message n while the sequence still
     * reads n + RING - 1, so at sequence s only messages s - RING + 2 to s are whole. */
    uint32_t wanted = before;
    if (ring) {
        wanted = *seen_sequence + 1u;
        if (before - wanted >= NK_GUEST_MEMORY_NOTIFICATION_RING - 1u)
            wanted = before - (NK_GUEST_MEMORY_NOTIFICATION_RING - 2u);
    }
    char copy[NK_GUEST_MEMORY_NOTIFICATION_MAX];
    memcpy(copy, ring ? control->notification_ring[wanted % NK_GUEST_MEMORY_NOTIFICATION_RING]
                      : control->notification, sizeof copy);
    MemoryBarrier();
    const uint32_t after = (uint32_t)InterlockedCompareExchange(
        (volatile LONG *)&control->notification_sequence, 0, 0);
    /* Written over while it was copied: the next call reads again. */
    if (ring ? after - wanted >= NK_GUEST_MEMORY_NOTIFICATION_RING - 1u : before != after)
        return false;
    copy[sizeof copy - 1u] = 0;
    snprintf(text, text_size, "%s", copy);
    *seen_sequence = wanted;
    return true;
}

bool nk_platform_file_lock_acquire(NkFileLock *lock, const char *path, unsigned timeout_ms) {
    if (!lock) return false;
    memset(lock, 0, sizeof(*lock));
    lock->fd = -1;
    WCHAR wpath[32768];
    lock->failure = NK_FILE_LOCK_IO;
    if (!path || !*path || !file_path(path, wpath, sizeof(wpath) / sizeof(wpath[0]))) {
        return false;
    }
    /* Shared opens: the other holders open the same file while this one is open. A holder
       may delete the file before it releases it (FILE_SHARE_DELETE): while that delete is
       pending the open fails, and a lock taken on a file deleted meanwhile is dropped and
       the name opened again, so two holders never lock two different files of one name. */
    ULONGLONG start = GetTickCount64();
    HANDLE handle = INVALID_HANDLE_VALUE;
    for (;;) {
        if (handle == INVALID_HANDLE_VALUE) {
            handle = CreateFileW(wpath, GENERIC_READ | GENERIC_WRITE,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                                 OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            if (handle == INVALID_HANDLE_VALUE) return false;
        }
        OVERLAPPED at_zero;
        memset(&at_zero, 0, sizeof(at_zero));
        if (LockFileEx(handle, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0,
                       &at_zero)) {
            FILE_STANDARD_INFO standard;
            if (GetFileInformationByHandleEx(handle, FileStandardInfo, &standard,
                                             sizeof(standard)) &&
                (standard.DeletePending || standard.NumberOfLinks == 0)) {
                UnlockFileEx(handle, 0, 1, 0, &at_zero);
                CloseHandle(handle);
                handle = INVALID_HANDLE_VALUE;
                /* Another holder deleted the file while this one waited: the lock was in use
                   for the whole wait, not a file that cannot be locked. */
                if (GetTickCount64() - start >= timeout_ms) {
                    lock->failure = NK_FILE_LOCK_HELD;
                    return false;
                }
                continue;
            }
            break;
        }
        const DWORD error = GetLastError();
        if (error != ERROR_LOCK_VIOLATION || GetTickCount64() - start >= timeout_ms) {
            CloseHandle(handle);
            if (error == ERROR_LOCK_VIOLATION) lock->failure = NK_FILE_LOCK_HELD;
            return false;
        }
        Sleep(50);
    }
    lock->native_handle = handle;
    lock->held = true;
    lock->failure = NK_FILE_LOCK_OK;
    return true;
}

bool nk_platform_file_lock_probe_existing(const char *path, NkFileLockFailure *failure) {
    NkFileLockFailure unused;
    if (!failure) failure = &unused;
    *failure = NK_FILE_LOCK_IO;
    WCHAR wpath[32768];
    if (!path || !*path || !file_path(path, wpath, sizeof(wpath) / sizeof(wpath[0]))) {
        return false;
    }
    /* Inspect the opened entry itself. A missing name or a reparse point cannot
       confirm that this build lock is free. */
    HANDLE handle = CreateFileW(wpath, GENERIC_READ | GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                                OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (handle == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(handle, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0 ||
        GetFileType(handle) != FILE_TYPE_DISK) {
        CloseHandle(handle);
        return false;
    }
    OVERLAPPED at_zero;
    memset(&at_zero, 0, sizeof(at_zero));
    if (!LockFileEx(handle, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0,
                    &at_zero)) {
        if (GetLastError() == ERROR_LOCK_VIOLATION) *failure = NK_FILE_LOCK_HELD;
        CloseHandle(handle);
        return false;
    }
    FILE_STANDARD_INFO standard;
    bool same = GetFileInformationByHandleEx(handle, FileStandardInfo, &standard,
                                             sizeof(standard)) &&
                !standard.DeletePending && standard.NumberOfLinks != 0;
    UnlockFileEx(handle, 0, 1, 0, &at_zero);
    CloseHandle(handle);
    if (!same) return false;
    *failure = NK_FILE_LOCK_OK;
    return true;
}

void nk_platform_file_lock_release(NkFileLock *lock) {
    if (!lock || !lock->held) return;
    OVERLAPPED at_zero;
    memset(&at_zero, 0, sizeof(at_zero));
    UnlockFileEx((HANDLE)lock->native_handle, 0, 1, 0, &at_zero);
    CloseHandle((HANDLE)lock->native_handle);
    lock->native_handle = NULL;
    lock->held = false;
}

/* Nothing inherits the handle here: dropping it releases the lock. */
void nk_platform_file_lock_drop(NkFileLock *lock) {
    nk_platform_file_lock_release(lock);
}

void nk_platform_sleep_ms(unsigned ms) {
    Sleep(ms < 1000u ? ms : 999u);
}

/* FNV-1a over the name as Windows compares paths: ASCII case folded, '/' read as '\\', and
   trailing separators dropped. */
static unsigned long long single_instance_hash(const char *name) {
    unsigned long long hash = 1469598103934665603ull;
    size_t length = strlen(name);
    while (length > 1u && (name[length - 1u] == '\\' || name[length - 1u] == '/')) --length;
    for (size_t i = 0; i < length; ++i) {
        unsigned char c = (unsigned char)name[i];
        if (c == '/') c = '\\';
        else if (c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
        hash ^= c;
        hash *= 1099511628211ull;
    }
    return hash;
}

NkInstanceResult nk_platform_single_instance_acquire(NkSingleInstance *instance,
                                                     const char *name) {
    if (!instance) return NK_INSTANCE_UNAVAILABLE;
    memset(instance, 0, sizeof(*instance));
    if (!name || !*name) return NK_INSTANCE_UNAVAILABLE;
    char narrow[96];
    WCHAR mutex_name[96];
    WCHAR mapping_name[96];
    unsigned long long hash = single_instance_hash(name);
    (void)snprintf(narrow, sizeof(narrow), "Local\\NakagawaRecomp.Instance.%016llx", hash);
    if (!utf8_to_wide(narrow, mutex_name, sizeof(mutex_name) / sizeof(mutex_name[0]))) {
        return NK_INSTANCE_UNAVAILABLE;
    }
    (void)snprintf(narrow, sizeof(narrow), "Local\\NakagawaRecomp.Instance.%016llx.owner", hash);
    if (!utf8_to_wide(narrow, mapping_name, sizeof(mapping_name) / sizeof(mapping_name[0]))) {
        return NK_INSTANCE_UNAVAILABLE;
    }
    HANDLE mutex = CreateMutexW(NULL, FALSE, mutex_name);
    if (!mutex) return NK_INSTANCE_UNAVAILABLE;
    DWORD wait = WaitForSingleObject(mutex, 0);
    /* The owner's process ID; a fresh page reads 0 until the holder writes it. */
    HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0,
                                        (DWORD)sizeof(LONG), mapping_name);
    if (wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED) {
        /* WAIT_ABANDONED: the last holder ended without releasing it, as a crash does. The
           mutex is this thread's now, so a crashed launcher never blocks the next start. */
        if (mapping) {
            LONG *owner = (LONG *)MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, sizeof(LONG));
            if (owner) {
                InterlockedExchange(owner, (LONG)GetCurrentProcessId());
                UnmapViewOfFile(owner);
            }
        }
        instance->mutex = mutex;
        instance->mapping = mapping;
        instance->held = true;
        return NK_INSTANCE_ACQUIRED;
    }
    NkInstanceResult result = NK_INSTANCE_UNAVAILABLE;
    if (wait == WAIT_TIMEOUT) {
        result = NK_INSTANCE_RUNNING;
        if (mapping) {
            /* A plain aligned read: an interlocked one writes, and this view is read-only. */
            const volatile LONG *owner =
                (const volatile LONG *)MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, sizeof(LONG));
            if (owner) {
                instance->owner_pid = (int)*owner;
                UnmapViewOfFile((LPCVOID)owner);
            }
        }
    }
    if (mapping) CloseHandle(mapping);
    CloseHandle(mutex);
    return result;
}

void nk_platform_single_instance_release(NkSingleInstance *instance) {
    if (!instance) return;
    if (instance->held && instance->mutex) ReleaseMutex((HANDLE)instance->mutex);
    if (instance->mapping) CloseHandle((HANDLE)instance->mapping);
    if (instance->mutex) CloseHandle((HANDLE)instance->mutex);
    memset(instance, 0, sizeof(*instance));
}

/* Reads an environment variable through the wide API as UTF-8. The narrow CRT
 * getenv() yields active-code-page bytes, which strict UTF-8 path consumers refuse. */
static bool env_get_utf8(const WCHAR *name, char *out_utf8, size_t max_utf8_bytes) {
    WCHAR wvalue[32768];
    DWORD n = GetEnvironmentVariableW(name, wvalue, (DWORD)(sizeof(wvalue) / sizeof(WCHAR)));
    if (n == 0 || n >= sizeof(wvalue) / sizeof(WCHAR)) return false;
    return wide_to_utf8(wvalue, out_utf8, max_utf8_bytes);
}

bool nk_platform_resolve_windows_data_base(
    const char *known_local_app_data,
    const char *local_app_data,
    const char *roaming_app_data,
    char *out_base,
    size_t max_len
) {
    if (!out_base || max_len == 0) return false;
    /* An explicit LOCALAPPDATA wins so launchers, tests and the Python tools
     * (which read the same variable) agree on one root; the Known Folder
     * covers processes started without it. */
    const char *base = local_app_data && local_app_data[0]
        ? local_app_data
        : (known_local_app_data && known_local_app_data[0]
            ? known_local_app_data
            : (roaming_app_data && roaming_app_data[0] ? roaming_app_data : NULL));
    if (!base) return false;
    size_t length = strlen(base);
    if (length >= max_len) return false;
    memcpy(out_base, base, length + 1);
    return true;
}

static bool known_local_app_data_utf8(char *out_path, size_t max_len) {
    if (!out_path || max_len == 0) return false;
    out_path[0] = '\0';
    PWSTR wide_path = NULL;
    HRESULT result = SHGetKnownFolderPath(
        &FOLDERID_LocalAppData, KF_FLAG_DEFAULT, NULL, &wide_path);
    bool resolved = SUCCEEDED(result) && wide_path &&
        wide_to_utf8(wide_path, out_path, max_len);
    if (wide_path) CoTaskMemFree(wide_path);
    return resolved;
}

bool nk_platform_get_desktop_dir(char *out_path, size_t max_len) {
    if (!out_path || max_len == 0) return false;
    out_path[0] = '\0';
    PWSTR wide_path = NULL;
    HRESULT result = SHGetKnownFolderPath(&FOLDERID_Desktop, KF_FLAG_DEFAULT, NULL, &wide_path);
    bool resolved = SUCCEEDED(result) && wide_path &&
        wide_to_utf8(wide_path, out_path, max_len) && nk_platform_dir_exists(out_path);
    if (wide_path) CoTaskMemFree(wide_path);
    if (!resolved) out_path[0] = '\0';
    return resolved;
}

bool nk_platform_get_personal_dir(NkPersonalDir which, char *out_path, size_t max_len) {
    static const KNOWNFOLDERID *const folders[NK_PERSONAL_COUNT] = {
        &FOLDERID_Documents, &FOLDERID_Downloads, &FOLDERID_Music, &FOLDERID_Pictures,
        &FOLDERID_Videos, &FOLDERID_Desktop
    };
    if (!out_path || max_len == 0) return false;
    out_path[0] = '\0';
    if ((unsigned)which >= (unsigned)NK_PERSONAL_COUNT) return false;
    PWSTR wide_path = NULL;
    HRESULT result = SHGetKnownFolderPath(folders[which], KF_FLAG_DEFAULT, NULL, &wide_path);
    bool resolved = SUCCEEDED(result) && wide_path &&
        wide_to_utf8(wide_path, out_path, max_len) && nk_platform_dir_exists(out_path);
    if (wide_path) CoTaskMemFree(wide_path);
    if (!resolved) out_path[0] = '\0';
    return resolved;
}

static bool get_windows_data_base(char *out_base, size_t max_len) {
    char known_local_app_data[32768] = "";
    char local_app_data[32768] = "";
    char roaming_app_data[32768] = "";
    (void)known_local_app_data_utf8(known_local_app_data,
                                    sizeof(known_local_app_data));
    (void)env_get_utf8(L"LOCALAPPDATA", local_app_data,
                       sizeof(local_app_data));
    (void)env_get_utf8(L"APPDATA", roaming_app_data,
                       sizeof(roaming_app_data));
    if (nk_platform_resolve_windows_data_base(
            known_local_app_data, local_app_data, roaming_app_data,
            out_base, max_len)) {
        return true;
    }
    static bool reported_unavailable = false;
    if (!reported_unavailable) {
        reported_unavailable = true;
        fprintf(stderr,
            "DATA_DIR_UNAVAILABLE: LOCALAPPDATA is unset and Windows could not resolve "
            "FOLDERID_LocalAppData or APPDATA. USERPROFILE alone is not a data directory.\n");
    }
    return false;
}

static char s_app_data_dir_override[NK_MAX_PATH];

bool nk_platform_set_app_data_dir_override(const char *path) {
    if (!path || !path[0]) {
        s_app_data_dir_override[0] = '\0';
        return true;
    }
    size_t length = strlen(path);
    if (length >= sizeof(s_app_data_dir_override)) return false;
    memcpy(s_app_data_dir_override, path, length + 1u);
    return true;
}

/* With an override, every per-user folder of this process is in it: the data
   folder is the override itself, and settings, cache, logs and saves are its
   config, cache, logs and saves folders. A player opened on another data root
   then never reads or writes the default profile's settings or saves. */
static bool resolve_override_path(NkPathType type, char sep, char *out_path, size_t max_len) {
    const char *leaf = NULL;
    switch (type) {
        case NK_PATH_DATA:   leaf = NULL; break;
        case NK_PATH_CONFIG: leaf = "config"; break;
        case NK_PATH_CACHE:  leaf = "cache"; break;
        case NK_PATH_LOGS:   leaf = "logs"; break;
        case NK_PATH_SAVES:  leaf = "saves"; break;
        default: return false;
    }
    int written = leaf
        ? snprintf(out_path, max_len, "%s%c%s", s_app_data_dir_override, sep, leaf)
        : snprintf(out_path, max_len, "%s", s_app_data_dir_override);
    return written > 0 && (size_t)written < max_len;
}

static bool resolve_windows_path(NkPathType type, char *out_path,
                                 size_t max_len) {
    if (!out_path || max_len == 0) return false;
    if (s_app_data_dir_override[0]) {
        return resolve_override_path(type, '\\', out_path, max_len);
    }
    char base[32768];
    if (!get_windows_data_base(base, sizeof(base))) return false;

    const char *subdir = "data";
    switch (type) {
        case NK_PATH_CONFIG: subdir = "config"; break;
        case NK_PATH_DATA:   subdir = "data"; break;
        case NK_PATH_CACHE:  subdir = "cache"; break;
        case NK_PATH_LOGS:   subdir = "logs"; break;
        case NK_PATH_SAVES:  subdir = "saves"; break;
        default:             subdir = "data"; break;
    }

    int written = snprintf(out_path, max_len, "%s\\" NK_APP_DATA_FOLDER "\\%s", base, subdir);
    return written > 0 && (size_t)written < max_len;
}

bool nk_platform_get_path(NkPathType type, char *out_path, size_t max_len) {
    if (!resolve_windows_path(type, out_path, max_len)) return false;
    (void)nk_platform_mkdir_p(out_path);
    return true;
}

bool nk_platform_resolve_app_data_dir(char *out_path, size_t max_len) {
    return resolve_windows_path(NK_PATH_DATA, out_path, max_len);
}

bool nk_platform_resolve_path(NkPathType type, char *out_path, size_t max_len) {
    return resolve_windows_path(type, out_path, max_len);
}

/* Windows has one layout, %LOCALAPPDATA%\Nakagawa, so there is nothing to decide (#324). */
bool nk_platform_user_data_layout(struct NkUserDataLayout *out) {
    if (out) memset(out, 0, sizeof(*out));
    return false;
}

bool nk_platform_get_executable_path(char *out_path, size_t max_len) {
    if (!out_path || max_len == 0) return false;
    out_path[0] = '\0';
    WCHAR wide_path[32768];
    DWORD length = GetModuleFileNameW(NULL, wide_path,
                                      (DWORD)(sizeof(wide_path) / sizeof(wide_path[0])));
    if (length == 0 || length >= sizeof(wide_path) / sizeof(wide_path[0]) ||
        !wide_to_utf8(wide_path, out_path, max_len)) {
        out_path[0] = '\0';
        return false;
    }
    return true;
}

bool nk_platform_get_app_data_dir(char *out_path, size_t max_len) {
    return nk_platform_get_path(NK_PATH_DATA, out_path, max_len);
}

bool nk_platform_get_legacy_app_data_dir(char *out_path, size_t max_len) {
    if (!out_path || max_len == 0) return false;
    char profile[32768];
    if (!env_get_utf8(L"USERPROFILE", profile, sizeof(profile))) return false;
    int written = snprintf(out_path, max_len, "%s\\" NK_APP_DATA_FOLDER "\\data", profile);
    return written > 0 && (size_t)written < max_len;
}

/* Appends one argument to a Windows command line, escaped by the Microsoft CRT rules.
 * False when it does not fit whole: a cut argument (or a lost closing quote, which
 * shifts every later one) must fail the spawn, never start the child with another argv. */
static bool append_escaped_arg(char *buf, size_t buf_len, const char *arg) {
    if (!buf || buf_len == 0 || !arg) return false;

    size_t cur_len = strlen(buf);
    if (cur_len > 0) {
        if (cur_len + 1 >= buf_len) return false;
        buf[cur_len++] = ' ';
        buf[cur_len] = '\0';
    }

    /* Check if argument needs quoting according to Windows rules:
     * Empty string, spaces, tabs, newlines, or double quotes require quoting. */
    bool needs_quotes = (*arg == '\0');
    for (const char *p = arg; *p; p++) {
        if (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\v' || *p == '\"') {
            needs_quotes = true;
            break;
        }
    }

    if (!needs_quotes) {
        size_t arg_len = strlen(arg);
        if (arg_len >= buf_len - cur_len) return false;
        memcpy(buf + cur_len, arg, arg_len + 1);
        return true;
    }

    if (cur_len + 1 >= buf_len) return false;
    buf[cur_len++] = '\"';

    const char *p = arg;
    while (*p) {
        size_t num_backslashes = 0;
        while (*p == '\\') {
            num_backslashes++;
            p++;
        }

        if (*p == '\"') {
            /* 2N + 1 backslashes before quote */
            if (2 * num_backslashes + 2 >= buf_len - cur_len) return false;
            for (size_t i = 0; i < 2 * num_backslashes + 1; i++) {
                buf[cur_len++] = '\\';
            }
            buf[cur_len++] = '\"';
            p++;
        } else if (*p == '\0') {
            /* 2N backslashes before closing quote */
            if (2 * num_backslashes >= buf_len - cur_len) return false;
            for (size_t i = 0; i < 2 * num_backslashes; i++) {
                buf[cur_len++] = '\\';
            }
            break;
        } else {
            /* N backslashes before normal character */
            if (num_backslashes + 1 >= buf_len - cur_len) return false;
            for (size_t i = 0; i < num_backslashes; i++) {
                buf[cur_len++] = '\\';
            }
            buf[cur_len++] = *p;
            p++;
        }
    }

    if (cur_len + 1 >= buf_len) return false;
    buf[cur_len++] = '\"';
    buf[cur_len] = '\0';
    return true;
}

typedef struct {
    WCHAR *str;
    size_t key_len;
} WEnvVar;

static int env_var_cmp(const void *a, const void *b) {
    const WEnvVar *va = (const WEnvVar *)a;
    const WEnvVar *vb = (const WEnvVar *)b;
    return _wcsicmp(va->str, vb->str);
}

static WCHAR *build_controlled_unicode_environment(const char * const *envp) {
    LPWCH parent_env = GetEnvironmentStringsW();
    if (!parent_env) return NULL;

    size_t capacity = 512;
    WEnvVar *vars = (WEnvVar *)malloc(capacity * sizeof(WEnvVar));
    if (!vars) {
        FreeEnvironmentStringsW(parent_env);
        return NULL;
    }
    size_t count = 0;
    bool failed = false;

    for (LPCWCH p = parent_env; *p; p += wcslen(p) + 1) {
        if (*p == L'=') continue;
        LPCWCH eq = wcschr(p, L'=');
        size_t klen = eq ? (size_t)(eq - p) : wcslen(p);

        if (count >= capacity) {
            capacity *= 2;
            WEnvVar *new_vars = (WEnvVar *)realloc(vars, capacity * sizeof(WEnvVar));
            if (!new_vars) { failed = true; break; }
            vars = new_vars;
        }

        vars[count].str = _wcsdup(p);
        vars[count].key_len = klen;
        if (!vars[count].str) { failed = true; break; }
        count++;
    }
    FreeEnvironmentStringsW(parent_env);

    if (envp && !failed) {
        for (int i = 0; envp[i]; i++) {
            /* Size each entry from its own length: a PATH with a toolchain folder
             * prepended can run to the 32767-character variable limit. A requested
             * variable that cannot be represented must not silently fall back to
             * the parent's value. */
            int wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, envp[i], -1, NULL, 0);
            if (wlen <= 0) {
                failed = true;
                break;
            }
            WCHAR *witem = (WCHAR *)malloc((size_t)wlen * sizeof(WCHAR));
            if (!witem) {
                failed = true;
                break;
            }
            if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, envp[i], -1, witem, wlen) != wlen) {
                free(witem);
                failed = true;
                break;
            }

            WCHAR *eq = wcschr(witem, L'=');
            size_t klen = eq ? (size_t)(eq - witem) : wcslen(witem);

            int found_idx = -1;
            for (size_t j = 0; j < count; j++) {
                if (vars[j].key_len == klen && _wcsnicmp(vars[j].str, witem, klen) == 0) {
                    found_idx = (int)j;
                    break;
                }
            }

            if (!eq) {
                /* An entry without '=' requests removal of the variable from the child's environment. */
                if (found_idx >= 0) {
                    free(vars[found_idx].str);
                    vars[found_idx] = vars[count - 1];
                    count--;
                }
                free(witem);
                continue;
            }

            /* The converted entry becomes the stored string. */
            WCHAR *dup = witem;
            if (found_idx >= 0) {
                free(vars[found_idx].str);
                vars[found_idx].str = dup;
                vars[found_idx].key_len = klen;
            } else {
                if (count >= capacity) {
                    capacity *= 2;
                    WEnvVar *new_vars = (WEnvVar *)realloc(vars, capacity * sizeof(WEnvVar));
                    if (!new_vars) { free(dup); failed = true; break; }
                    vars = new_vars;
                }
                vars[count].str = dup;
                vars[count].key_len = klen;
                count++;
            }
        }
    }

    if (failed) {
        for (size_t i = 0; i < count; i++) free(vars[i].str);
        free(vars);
        return NULL;
    }

    qsort(vars, count, sizeof(WEnvVar), env_var_cmp);

    size_t total_wchars = 1;
    for (size_t i = 0; i < count; i++) {
        if (vars[i].str) {
            total_wchars += wcslen(vars[i].str) + 1;
        }
    }

    WCHAR *block = (WCHAR *)malloc(total_wchars * sizeof(WCHAR));
    if (block) {
        WCHAR *dest = block;
        for (size_t i = 0; i < count; i++) {
            if (vars[i].str) {
                size_t len = wcslen(vars[i].str);
                memcpy(dest, vars[i].str, len * sizeof(WCHAR));
                dest += len;
                *dest++ = L'\0';
            }
        }
        *dest = L'\0';
    }

    for (size_t i = 0; i < count; i++) {
        free(vars[i].str);
    }
    free(vars);

    return block;
}

bool nk_platform_spawn_process(
    const char *executable_path,
    const char * const *argv,
    const char * const *envp,
    const char *working_directory,
    const char *output_log_path,
    NkProcessHandle *out_process
) {
    return nk_platform_spawn_process_at_priority(executable_path, argv, envp,
                                                 working_directory, output_log_path,
                                                 NK_PROCESS_PRIORITY_NORMAL, out_process);
}

bool nk_platform_process_priority(const NkProcessHandle *process, NkProcessPriority *out) {
    if (!process || !process->is_active || !process->native_handle || !out) return false;
    DWORD priority_class = GetPriorityClass((HANDLE)process->native_handle);
    if (priority_class == 0) return false;
    *out = priority_class == BELOW_NORMAL_PRIORITY_CLASS || priority_class == IDLE_PRIORITY_CLASS
        ? NK_PROCESS_PRIORITY_LOW : NK_PROCESS_PRIORITY_NORMAL;
    return true;
}

/* The launcher's LockFileEx handle holds the stick; the child runs in its kill-on-close job, so
   a launcher that ends takes the game and the lock with it. */
bool nk_platform_spawn_locked_process(const char *executable_path,
                                      const char *const *argv, const char *const *envp,
                                      const char *working_directory, const char *output_log_path,
                                      const NkFileLock *lock, NkProcessHandle *out_process) {
    return lock && lock->held &&
           nk_platform_spawn_process(executable_path, argv, envp, working_directory,
                                     output_log_path, out_process);
}

/* The game dies with the launcher's job, and the lock with the launcher (nk_platform.h). */
bool nk_platform_title_holds_launch_lock(void) {
    return true;
}

/* The spawn itself. relay_write, when not NULL, is the inheritable write end of a relayed
   game's output pipe (nk_platform_spawn_relayed_process): the child's stdout and stderr, in
   place of output_log_path. The caller keeps and closes it. */
static bool win32_spawn_child(
    const char *executable_path,
    const char * const *argv,
    const char * const *envp,
    const char *working_directory,
    const char *output_log_path,
    HANDLE relay_write,
    NkProcessPriority priority,
    NkProcessHandle *out_process
) {
    if (!executable_path || !out_process) return false;
    memset(out_process, 0, sizeof(*out_process));

    WCHAR wexec[32768];
    if (!utf8_to_wide(executable_path, wexec, sizeof(wexec) / sizeof(WCHAR))) {
        return false;
    }

    char cmd_line[32768];
    cmd_line[0] = '\0';

    bool cmd_fits = true;
    if (argv && argv[0]) {
        for (int i = 0; argv[i] && cmd_fits; i++) {
            cmd_fits = append_escaped_arg(cmd_line, sizeof(cmd_line), argv[i]);
        }
    } else {
        cmd_fits = append_escaped_arg(cmd_line, sizeof(cmd_line), executable_path);
    }

    /* CreateProcessW takes at most 32767 UTF-16 units, the terminating NUL included;
       a line that does not fit fails here with the code CreateProcessW gives for it. */
    WCHAR wcmd[32768];
    if (!cmd_fits) {
        out_process->spawn_error = ERROR_FILENAME_EXCED_RANGE;
        return false;
    }
    if (!utf8_to_wide(cmd_line, wcmd, 32767u)) {
        if (GetLastError() == ERROR_INSUFFICIENT_BUFFER)
            out_process->spawn_error = ERROR_FILENAME_EXCED_RANGE;
        return false;
    }

    WCHAR wwd_buf[32768];
    WCHAR *wwd = NULL;
    if (working_directory && *working_directory) {
        /* Never launch in the parent's directory in place of a rejected one. */
        if (!utf8_to_wide(working_directory, wwd_buf, sizeof(wwd_buf) / sizeof(WCHAR))) {
            return false;
        }
        wwd = wwd_buf;
    }

    /* A NULL block would make CreateProcessW inherit the parent environment. */
    WCHAR *wenv_block = build_controlled_unicode_environment(envp);
    if (!wenv_block) return false;

    SECURITY_ATTRIBUTES handle_security;
    memset(&handle_security, 0, sizeof(handle_security));
    handle_security.nLength = sizeof(handle_security);
    handle_security.bInheritHandle = TRUE;

    HANDLE h_null = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE,
                                &handle_security, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL, NULL);
    if (h_null == INVALID_HANDLE_VALUE) {
        free(wenv_block);
        return false;
    }

    HANDLE h_output = h_null;
    if (relay_write) {
        h_output = relay_write;
    } else if (output_log_path && output_log_path[0]) {
        WCHAR wlog[32768];
        if (!file_path(output_log_path, wlog,
                          sizeof(wlog) / sizeof(WCHAR))) {
            CloseHandle(h_null);
            free(wenv_block);
            return false;
        }
        /* Append-only, as O_APPEND on POSIX: with FILE_WRITE_DATA (part of
           GENERIC_WRITE) granted, a write lands at the handle's own offset, which
           starts at 0 and trails what other writers (the runtime's fopen("ab") on
           the same boot-event file) append, so it would overwrite their lines. */
        h_output = CreateFileW(wlog, FILE_APPEND_DATA | SYNCHRONIZE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               &handle_security, OPEN_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL, NULL);
        if (h_output == INVALID_HANDLE_VALUE) {
            CloseHandle(h_null);
            free(wenv_block);
            return false;
        }
    }

    HANDLE inherited_handles[2] = { h_null, h_output };
    DWORD inherited_handle_count = h_output == h_null ? 1u : 2u;
    SIZE_T attribute_list_size = 0;
    (void)InitializeProcThreadAttributeList(NULL, 1, 0, &attribute_list_size);
    if (attribute_list_size == 0) {
        if (h_output != h_null && h_output != relay_write) CloseHandle(h_output);
        CloseHandle(h_null);
        free(wenv_block);
        return false;
    }
    LPPROC_THREAD_ATTRIBUTE_LIST attribute_list =
        (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(attribute_list_size);
    if (!attribute_list ||
        !InitializeProcThreadAttributeList(attribute_list, 1, 0,
                                           &attribute_list_size)) {
        free(attribute_list);
        if (h_output != h_null && h_output != relay_write) CloseHandle(h_output);
        CloseHandle(h_null);
        free(wenv_block);
        return false;
    }
    if (!UpdateProcThreadAttribute(attribute_list, 0,
                                   PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                   inherited_handles,
                                   inherited_handle_count * sizeof(HANDLE),
                                   NULL, NULL)) {
        DeleteProcThreadAttributeList(attribute_list);
        free(attribute_list);
        if (h_output != h_null && h_output != relay_write) CloseHandle(h_output);
        CloseHandle(h_null);
        free(wenv_block);
        return false;
    }

    DWORD creation_flags = CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED |
                           CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT;
    /* The class is set at creation, so the child never runs at normal priority, and the
       processes it starts inherit it: a below-normal creator's children default to its
       class. A creator already below normal or idle passes its own class on instead, so
       a low child is never raised above it. Normal leaves the flag out, as before. */
    if (priority == NK_PROCESS_PRIORITY_LOW) {
        DWORD own_class = GetPriorityClass(GetCurrentProcess());
        if (own_class != IDLE_PRIORITY_CLASS && own_class != BELOW_NORMAL_PRIORITY_CLASS) {
            creation_flags |= BELOW_NORMAL_PRIORITY_CLASS;
        }
    }

    STARTUPINFOEXW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = h_null;
    si.StartupInfo.hStdOutput = h_output;
    si.StartupInfo.hStdError = h_output;
    si.lpAttributeList = attribute_list;
    memset(&pi, 0, sizeof(pi));

    BOOL success = CreateProcessW(
        wexec,
        wcmd,
        NULL,
        NULL,
        TRUE,
        creation_flags,
        wenv_block,
        wwd,
        &si.StartupInfo,
        &pi
    );
    /* Read the refusal before the cleanup below can reset the thread's last
       error: a security product's block reaches the player only as this code. */
    DWORD create_error = success ? ERROR_SUCCESS : GetLastError();

    DeleteProcThreadAttributeList(attribute_list);
    free(attribute_list);
    if (h_output != h_null && h_output != relay_write) CloseHandle(h_output);
    CloseHandle(h_null);

    if (wenv_block) {
        free(wenv_block);
    }

    if (!success) {
        out_process->spawn_error = (int)create_error;
        return false;
    }

    HANDLE hJob = CreateJobObjectW(NULL, NULL);
    if (!hJob) {
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return false;
    }

    JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli;
    memset(&jeli, 0, sizeof(jeli));
    jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(hJob, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli)) ||
        !AssignProcessToJobObject(hJob, pi.hProcess)) {
        CloseHandle(hJob);
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return false;
    }

    /* Let this user-launched child claim the foreground when its window opens.
       The grant needs the launcher to be the foreground process now, which it
       is only while its own window keeps responding (#1298). */
    AllowSetForegroundWindow(pi.dwProcessId);
    /* The child was created suspended. If its thread cannot be resumed it
       never runs a single instruction, yet its handle still reads as running:
       the player would report a started game that never starts (#1290). */
    if (ResumeThread(pi.hThread) == (DWORD)-1) {
        DWORD error = GetLastError();
        fprintf(stderr, "[PLATFORM] ResumeThread failed for process %lu (error %lu); "
                        "the process was stopped\n",
                (unsigned long)pi.dwProcessId, (unsigned long)error);
        TerminateJobObject(hJob, 1);
        CloseHandle(hJob);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return false;
    }
    CloseHandle(pi.hThread);
    out_process->native_handle = (void *)pi.hProcess;
    out_process->job_handle = (void *)hJob;
    out_process->process_id = (int)pi.dwProcessId;
    out_process->is_active = true;
    return true;
}

bool nk_platform_spawn_process_at_priority(
    const char *executable_path,
    const char * const *argv,
    const char * const *envp,
    const char *working_directory,
    const char *output_log_path,
    NkProcessPriority priority,
    NkProcessHandle *out_process
) {
    return win32_spawn_child(executable_path, argv, envp, working_directory, output_log_path,
                             NULL, priority, out_process);
}

#ifndef ERROR_SYSTEM_INTEGRITY_POLICY_VIOLATION
#define ERROR_SYSTEM_INTEGRITY_POLICY_VIOLATION 4551L
#endif

NkSpawnBlock nk_platform_spawn_block(int os_error) {
    switch ((DWORD)os_error) {
        case ERROR_ACCESS_DENIED:
            return NK_SPAWN_BLOCK_ACCESS_DENIED;
        case ERROR_VIRUS_INFECTED:
        case ERROR_VIRUS_DELETED:
            return NK_SPAWN_BLOCK_THREAT;
        case ERROR_ACCESS_DISABLED_BY_POLICY:
        case ERROR_ACCESS_DISABLED_NO_SAFER_UI_BY_POLICY:
        case ERROR_SYSTEM_INTEGRITY_POLICY_VIOLATION:
            return NK_SPAWN_BLOCK_POLICY;
        default:
            return NK_SPAWN_BLOCK_NONE;
    }
}

bool nk_platform_describe_os_error(int os_error, char *out, size_t out_size) {
    if (!out || out_size == 0) return false;
    out[0] = '\0';
    if (os_error == 0) return false;
    WCHAR text[512];
    DWORD length = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                                  NULL, (DWORD)os_error, 0, text,
                                  (DWORD)(sizeof(text) / sizeof(text[0])), NULL);
    while (length > 0 && (text[length - 1] == L'\r' || text[length - 1] == L'\n' ||
                          text[length - 1] == L' ')) {
        text[--length] = L'\0';
    }
    if (length == 0 || !wide_to_utf8(text, out, out_size)) {
        out[0] = '\0';
        return false;
    }
    return true;
}

/* Windows runs any tool program the way it runs any other (nk_platform.h). */
bool nk_platform_spawn_tool(const char *executable_path, const char * const *argv,
                            const char * const *envp, const char *working_directory,
                            const char *output_log_path, NkProcessHandle *out_process) {
    return nk_platform_spawn_tool_at_priority(executable_path, argv, envp, working_directory,
                                              output_log_path, NK_PROCESS_PRIORITY_NORMAL,
                                              out_process);
}

bool nk_platform_spawn_tool_at_priority(const char *executable_path, const char * const *argv,
                                        const char * const *envp, const char *working_directory,
                                        const char *output_log_path, NkProcessPriority priority,
                                        NkProcessHandle *out_process) {
#if defined(NK_PLAYER_STATE_TEST_SEAMS)
    if (executable_path && out_process && !nk_launch_test_spawn_allowed(executable_path)) {
        memset(out_process, 0, sizeof(*out_process));
        out_process->spawn_error = nk_launch_test_spawn_error(ERROR_ACCESS_DENIED);
        return false;
    }
#endif
    return nk_platform_spawn_process_at_priority(executable_path, argv, envp, working_directory,
                                                 output_log_path, priority, out_process);
}

/* The desktop finds its tools on PATH or in the prerequisites folder, not in one bundled folder. */
bool nk_platform_get_tool_dir(char *out_path, size_t max_len) {
    if (out_path && max_len) out_path[0] = '\0';
    return false;
}

/* The desktop installs its bundled files beside the program, not in an unpacked folder. */
bool nk_platform_get_bundled_files_dir(char *out_path, size_t max_len) {
    if (out_path && max_len) out_path[0] = '\0';
    return false;
}

/* No bundled tool folder, so no program is in one. */
bool nk_platform_path_is_tool_in_dir(const char *dir, const char *path) {
    (void)dir;
    (void)path;
    return false;
}

static void win32_process_force_again(NkProcessHandle *process);

bool nk_platform_is_process_running(NkProcessHandle *process) {
    if (!process || !process->native_handle || !process->is_active) return false;
    DWORD res = WaitForSingleObject((HANDLE)process->native_handle, 0);
    if (res == WAIT_TIMEOUT) {
        win32_process_force_again(process);
        return true;
    }
    process->is_active = false;
    return false;
}

typedef struct {
    DWORD process_id;
    HWND window;
} NkProcessWindowSearch;

static BOOL CALLBACK nk_find_process_window(HWND window, LPARAM data) {
    NkProcessWindowSearch *search = (NkProcessWindowSearch *)data;
    DWORD owner = 0;
    GetWindowThreadProcessId(window, &owner);
    if (owner != search->process_id || !IsWindowVisible(window) ||
        GetWindow(window, GW_OWNER) != NULL) {
        return TRUE;
    }
    search->window = window;
    return FALSE;
}

bool nk_platform_bring_process_window_to_front(const NkProcessHandle *process) {
    if (!process || !process->is_active || process->process_id <= 0) return false;
    NkProcessWindowSearch search = {(DWORD)process->process_id, NULL};
    EnumWindows(nk_find_process_window, (LPARAM)&search);
    if (!search.window) return false;
    if (GetForegroundWindow() == search.window) return true;
    if (IsIconic(search.window)) ShowWindow(search.window, SW_RESTORE);
    return SetForegroundWindow(search.window) != 0;
}

int nk_platform_wait_process(NkProcessHandle *process, int timeout_ms) {
    if (!process || !process->native_handle) return -1;
    DWORD wait_dur = (timeout_ms < 0) ? INFINITE : (DWORD)timeout_ms;
    DWORD res = WaitForSingleObject((HANDLE)process->native_handle, wait_dur);
    if (res == WAIT_OBJECT_0) {
        DWORD exit_code = 0;
        GetExitCodeProcess((HANDLE)process->native_handle, &exit_code);
        process->is_active = false;
        return (int)exit_code;
    }
    return -1;
}

#define NK_FINAL_PATH_CHARS 32768u

/* Wide, as every other path call here: the system code page cannot hold every UTF-8 path
   (a Japanese folder name on a code page 1252 system, or any non-ASCII one past 932). */
bool nk_platform_absolute_path(const char *path, char *out_path, size_t max_len) {
    if (!path || !*path || !out_path || max_len == 0) return false;
    WCHAR *wpath = (WCHAR *)malloc(2u * NK_FINAL_PATH_CHARS * sizeof(WCHAR));
    if (!wpath || !utf8_to_wide(path, wpath, NK_FINAL_PATH_CHARS)) {
        free(wpath);
        return false;
    }
    WCHAR *full = wpath + NK_FINAL_PATH_CHARS;
    DWORD written = GetFullPathNameW(wpath, NK_FINAL_PATH_CHARS, full, NULL);
    bool ok = written > 0 && written < NK_FINAL_PATH_CHARS && wide_to_utf8(full, out_path, max_len);
    free(wpath);
    return ok;
}

bool nk_platform_real_path(const char *path, char *out_path, size_t max_len) {
    if (!path || !*path || !out_path || max_len == 0) return false;
    WCHAR *wpath = (WCHAR *)malloc(NK_FINAL_PATH_CHARS * sizeof(WCHAR));
    if (!wpath || !file_path(path, wpath, NK_FINAL_PATH_CHARS)) {
        free(wpath);
        return false;
    }
    HANDLE handle = CreateFileW(wpath, FILE_READ_ATTRIBUTES,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                                OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    free(wpath);
    if (handle == INVALID_HANDLE_VALUE) return false;
    WCHAR *final_path = (WCHAR *)malloc(NK_FINAL_PATH_CHARS * sizeof(WCHAR));
    DWORD length = final_path == NULL ? 0 :
        GetFinalPathNameByHandleW(handle, final_path, NK_FINAL_PATH_CHARS,
                                  FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    CloseHandle(handle);
    bool ok = length > 0 && length < NK_FINAL_PATH_CHARS;
    if (ok) {
        WCHAR *start = final_path;
        if (wcsncmp(start, L"\\\\?\\UNC\\", 8) == 0) {
            start += 6; /* a share: the prefix becomes the two leading separators */
            start[0] = L'\\';
        } else if (wcsncmp(start, L"\\\\?\\", 4) == 0) {
            start += 4;
        }
        ok = wide_to_utf8(start, out_path, max_len);
    }
    free(final_path);
    return ok;
}

bool nk_platform_volume_info(const char *path, NkVolumeKind *kind, bool *is_volume_root,
                             char *resolved, size_t resolved_size) {
    if (!path || !*path || !kind || !is_volume_root || !resolved || resolved_size == 0) {
        return false;
    }
    DWORD previous_mode;
    const BOOL mode_set = quiet_drive_errors_begin(&previous_mode);
    char *real = (char *)malloc(NK_FINAL_PATH_CHARS * 3u);
    WCHAR *wreal = (WCHAR *)malloc(NK_FINAL_PATH_CHARS * sizeof(WCHAR));
    WCHAR *volume = (WCHAR *)malloc(NK_FINAL_PATH_CHARS * sizeof(WCHAR));
    bool ok = real && wreal && volume &&
              nk_platform_real_path(path, real, NK_FINAL_PATH_CHARS * 3u) &&
              strlen(real) < resolved_size &&
              file_path(real, wreal, NK_FINAL_PATH_CHARS) &&
              GetVolumePathNameW(wreal, volume, NK_FINAL_PATH_CHARS);
    if (ok) {
        /* GetVolumePathNameW ends the root with a separator (a drive letter's or a share's root); the
           resolved folder is that root when it differs only by that last separator. */
        size_t real_len = wcslen(wreal);
        size_t volume_len = wcslen(volume);
        while (real_len > 0 && (wreal[real_len - 1] == L'\\' || wreal[real_len - 1] == L'/')) {
            real_len--;
        }
        while (volume_len > 0 &&
               (volume[volume_len - 1] == L'\\' || volume[volume_len - 1] == L'/')) {
            volume_len--;
        }
        *is_volume_root = real_len == volume_len &&
                          CompareStringOrdinal(wreal, (int)real_len, volume, (int)volume_len,
                                               TRUE) == CSTR_EQUAL;
        *kind = nk_platform_volume_kind_from_drive_type(drive_type_quiet(volume));
        memcpy(resolved, real, strlen(real) + 1u);
    }
    free(volume);
    free(wreal);
    free(real);
    quiet_drive_errors_end(mode_set, previous_mode);
    return ok;
}

#ifndef FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS
#define FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS 0x00400000
#endif

static FILE *open_regular_file_sharing(const char *path, DWORD share) {
    if (!path || !*path) return NULL;
    WCHAR *wpath = (WCHAR *)malloc(NK_FINAL_PATH_CHARS * sizeof(WCHAR));
    if (!wpath || !file_path(path, wpath, NK_FINAL_PATH_CHARS)) {
        free(wpath);
        return NULL;
    }
    HANDLE handle = CreateFileW(wpath, GENERIC_READ, share, NULL, OPEN_EXISTING,
                                FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    free(wpath);
    if (handle == INVALID_HANDLE_VALUE) return NULL;
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(handle, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY |
                                  FILE_ATTRIBUTE_DEVICE | FILE_ATTRIBUTE_OFFLINE |
                                  FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS)) != 0 ||
        GetFileType(handle) != FILE_TYPE_DISK) {
        CloseHandle(handle);
        return NULL;
    }
    int fd = _open_osfhandle((intptr_t)handle, _O_RDONLY | _O_BINARY);
    if (fd < 0) {
        CloseHandle(handle);
        return NULL;
    }
    FILE *file = _fdopen(fd, "rb");
    if (!file) _close(fd);
    return file;
}

FILE *nk_platform_open_regular_file(const char *path) {
    return open_regular_file_sharing(path, FILE_SHARE_READ);
}

FILE *nk_platform_open_regular_file_shared(const char *path) {
    return open_regular_file_sharing(path, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE);
}

bool nk_platform_file_write_time(FILE *file, NkFileWriteTime *out) {
    if (!file || !out) return false;
    const intptr_t raw = _get_osfhandle(_fileno(file));
    if (raw == -1) return false;
    FILETIME modified;
    if (!GetFileTime((HANDLE)raw, NULL, NULL, &modified)) return false;
    const uint64_t ticks = ((uint64_t)modified.dwHighDateTime << 32) | modified.dwLowDateTime;
    out->seconds = (int64_t)(ticks / 10000000u) - INT64_C(11644473600);
    out->nanoseconds = (uint32_t)(ticks % 10000000u) * 100u;
    return true;
}

bool nk_platform_set_file_write_time(FILE *file, NkFileWriteTime when) {
    if (!file || when.seconds < -INT64_C(11644473600) || fflush(file) != 0) return false;
    const intptr_t raw = _get_osfhandle(_fileno(file));
    if (raw == -1) return false;
    const uint64_t ticks = (uint64_t)(when.seconds + INT64_C(11644473600)) * 10000000u +
                           when.nanoseconds / 100u;
    const FILETIME modified = {(DWORD)(ticks & 0xffffffffu), (DWORD)(ticks >> 32)};
    return SetFileTime((HANDLE)raw, NULL, NULL, &modified) != 0;
}

FILE *nk_platform_open_read_deny_writes(const char *path, bool *opened_shared) {
    if (opened_shared) *opened_shared = false;
    if (!path || !*path) {
        errno = EINVAL;
        return NULL;
    }
    WCHAR *wpath = (WCHAR *)malloc(NK_FINAL_PATH_CHARS * sizeof(WCHAR));
    if (!wpath || !file_path(path, wpath, NK_FINAL_PATH_CHARS)) {
        free(wpath);
        errno = EINVAL;
        return NULL;
    }
    /* FILE_SHARE_READ alone: other readers open it, writers and deleters are refused. */
    HANDLE handle = CreateFileW(wpath, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL, NULL);
    if (handle == INVALID_HANDLE_VALUE) {
        DWORD why = GetLastError();
        /* Another program has it open for writing: read it shared, as any reader does. */
        FILE *shared = why == ERROR_SHARING_VIOLATION ? _wfopen(wpath, L"rb") : NULL;
        free(wpath);
        if (shared && opened_shared) *opened_shared = true;
        if (!shared) {
            /* The CRT would call a sharing violation EACCES too; only a refusal of this
               account's access is. */
            errno = why == ERROR_ACCESS_DENIED                                ? EACCES
                    : why == ERROR_SHARING_VIOLATION                          ? EBUSY
                    : why == ERROR_FILE_NOT_FOUND || why == ERROR_PATH_NOT_FOUND ? ENOENT
                                                                              : EIO;
        }
        return shared;
    }
    free(wpath);
    int fd = _open_osfhandle((intptr_t)handle, _O_RDONLY | _O_BINARY);
    if (fd < 0) {
        CloseHandle(handle);
        return NULL;
    }
    FILE *file = _fdopen(fd, "rb");
    if (!file) _close(fd);
    return file;
}

void nk_platform_file_change_identity(const char *path, uint64_t *changed, uint64_t *volume,
                                      uint64_t *file_id) {
    if (changed) *changed = 0;
    if (volume) *volume = 0;
    if (file_id) *file_id = 0;
    if (!path || !*path) return;
    WCHAR *wpath = (WCHAR *)malloc(NK_FINAL_PATH_CHARS * sizeof(WCHAR));
    if (!wpath || !file_path(path, wpath, NK_FINAL_PATH_CHARS)) {
        free(wpath);
        return;
    }
    /* Attributes only, every sharing allowed: never in the way of a hold or of
       another program's open. */
    HANDLE handle = CreateFileW(wpath, FILE_READ_ATTRIBUTES,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                                OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    free(wpath);
    if (handle == INVALID_HANDLE_VALUE) return;
    FILE_BASIC_INFO basic;
    BY_HANDLE_FILE_INFORMATION info;
    if (changed && GetFileInformationByHandleEx(handle, FileBasicInfo, &basic, sizeof(basic)) &&
        basic.ChangeTime.QuadPart > 0) {
        *changed = (uint64_t)basic.ChangeTime.QuadPart;
    }
    if (GetFileInformationByHandle(handle, &info)) {
        if (volume) *volume = info.dwVolumeSerialNumber;
        if (file_id) *file_id = ((uint64_t)info.nFileIndexHigh << 32) | info.nFileIndexLow;
    }
    CloseHandle(handle);
}

bool nk_platform_file_clock_past(uint64_t changed) {
    for (int pauses = 0; pauses <= 100; pauses++) {
        FILETIME stamp;
        /* The clock NTFS stamps a change with, in the same 100 ns units. */
        GetSystemTimeAsFileTime(&stamp);
        const uint64_t now = ((uint64_t)stamp.dwHighDateTime << 32) | stamp.dwLowDateTime;
        if (now > changed) return true;
        if (changed - now > 1000000u) return false;
        Sleep(1);
    }
    return false;
}

#if defined(NK_PLATFORM_HAS_STOP_TEST_SEAM)
static int s_test_unstoppable;

void nk_platform_test_set_unstoppable(int process_id) {
    s_test_unstoppable = process_id;
}
#endif

/* Whether a test has named this child as one the host does not end (nk_platform.h). */
static bool win32_process_end_left_out(const NkProcessHandle *process) {
#if defined(NK_PLATFORM_HAS_STOP_TEST_SEAM)
    return s_test_unstoppable > 0 && s_test_unstoppable == process->process_id;
#else
    (void)process;
    return false;
#endif
}

/* ---- What a stop reaches ---------------------------------------------------------------------
 *
 * Windows has no request to end a program that a program without a window must honour, so a
 * stop is the forced close at once, as it always was here. It goes to
 *   - the job: the game was put in it before its first instruction ran, so it holds the game
 *     and every process the game started, whatever started them in between and whether the
 *     one that started them still runs;
 *   - the process itself, through the handle that follows it. A handle that may not end it
 *     (ERROR_ACCESS_DENIED) is opened again by the process's number, with that right, once
 *     the process that has the number was created at the same instant as the handle's: the
 *     same process, never a later owner of the number;
 *   - the processes it started outside the job, and theirs (a handle that has no job; a
 *     process that started others before it was put in the job): win32_process_kin.
 * None of it needs the program's help: a program whose window does not answer, one that is
 * suspended and one that waits in the system's own crash dialog end the same way. */

static bool win32_process_created(HANDLE process, FILETIME *created) {
    FILETIME exited, kernel, user;
    return GetProcessTimes(process, created, &exited, &kernel, &user) != 0;
}

/* The process by its number, with the right to end it. NULL unless the process that has the
   number now is the one the handle follows: the creation times are the same. */
static HANDLE win32_process_reopen(const NkProcessHandle *process) {
    FILETIME ours, theirs;
    if (process->process_id <= 0 ||
        !win32_process_created((HANDLE)process->native_handle, &ours)) return NULL;
    HANDLE again = OpenProcess(PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                               (DWORD)process->process_id);
    if (!again) return NULL;
    if (!win32_process_created(again, &theirs) || CompareFileTime(&ours, &theirs) != 0) {
        CloseHandle(again);
        return NULL;
    }
    return again;
}

/* The forced close itself, without a wait and without a look at the process list: the job
   and the process. */
static void win32_process_force(NkProcessHandle *process) {
    if (win32_process_end_left_out(process)) return;
    if (process->job_handle) TerminateJobObject((HANDLE)process->job_handle, 1);
    HANDLE own = (HANDLE)process->native_handle;
    if (!own || TerminateProcess(own, 1) || GetLastError() != ERROR_ACCESS_DENIED) return;
    /* Refused: the handle may not end it, or it is ending already. */
    if (WaitForSingleObject(own, 0) != WAIT_TIMEOUT) return;
    HANDLE again = win32_process_reopen(process);
    if (!again) return;
    TerminateProcess(again, 1);
    CloseHandle(again);
}

/* A process the stopped one started, or one of theirs. */
typedef struct {
    DWORD id;
    HANDLE handle;
    FILETIME created;
    bool confirmed;
} Win32Kin;

#define WIN32_KIN_MAX 64u
#define WIN32_KIN_ROUNDS 8

/* Opens the processes the stopped one started, and theirs, with the right to end them, and
   returns how many. A process list names a process's parent by number only, and a number is
   given out again once its process is gone, so a process counts only when
   - its parent is the stopped process or one already held here: an open handle keeps its
     process's number from being given out, so that number names the parent itself;
   - it was created no earlier than that parent; and
   - a list read after its own handle was opened still names it with that parent: from the
     open on, its number is its own too.
   One or more passes over the process list, so only a stop that waits anyway calls it. */
static size_t win32_process_kin(const NkProcessHandle *process, Win32Kin *kin, size_t capacity) {
    FILETIME root_created;
    const DWORD root = (DWORD)process->process_id, self = GetCurrentProcessId();
    size_t count = 0;
    /* The number is the stopped process's own only as its handle says so. */
    if (process->process_id <= 0 || !process->native_handle ||
        GetProcessId((HANDLE)process->native_handle) != root ||
        !win32_process_created((HANDLE)process->native_handle, &root_created)) return 0;
    for (int round = 0; round < WIN32_KIN_ROUNDS; round++) {
        HANDLE list = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (list == INVALID_HANDLE_VALUE) break;
        bool changed = false;
        PROCESSENTRY32W entry;
        memset(&entry, 0, sizeof(entry));
        entry.dwSize = sizeof(entry);
        for (BOOL more = Process32FirstW(list, &entry); more; more = Process32NextW(list, &entry)) {
            const DWORD id = entry.th32ProcessID;
            if (id == 0 || id == root || id == self) continue;
            const FILETIME *parent_created = entry.th32ParentProcessID == root ? &root_created : NULL;
            Win32Kin *held = NULL;
            for (size_t i = 0; i < count; i++) {
                if (kin[i].confirmed && kin[i].id == entry.th32ParentProcessID) {
                    parent_created = &kin[i].created;
                }
                if (kin[i].id == id) held = &kin[i];
            }
            if (!parent_created) continue;
            if (held) {
                if (!held->confirmed && CompareFileTime(&held->created, parent_created) >= 0) {
                    held->confirmed = true;
                    changed = true;
                }
                continue;
            }
            if (count == capacity) continue;
            HANDLE opened = OpenProcess(PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION,
                                        FALSE, id);
            if (!opened) continue;
            if (!win32_process_created(opened, &kin[count].created)) {
                CloseHandle(opened);
                continue;
            }
            kin[count].id = id;
            kin[count].handle = opened;
            kin[count].confirmed = false;
            count++;
            changed = true;
        }
        CloseHandle(list);
        if (!changed) break;
    }
    size_t kept = 0;
    for (size_t i = 0; i < count; i++) {
        if (kin[i].confirmed) kin[kept++] = kin[i];
        else CloseHandle(kin[i].handle);
    }
    return kept;
}

/* The forced close again, for a process that was asked to end and that the look just before
   this call still saw running. About once a second, and never with a wait (nk_platform.h).
   The job and the process go by their handles, which name them whatever their numbers. */
static void win32_process_force_again(NkProcessHandle *process) {
    if (!process->stop_requested) return;
    const uint64_t now = (uint64_t)GetTickCount64();
    if (now - process->stop_forced_ms < NK_PLATFORM_FORCE_AGAIN_MS) return;
    process->stop_forced_ms = now;
    win32_process_force(process);
}

void nk_platform_terminate_process(NkProcessHandle *process) {
    if (!process) return;
    /* From here on a look that still sees the process forces its end again. */
    process->stop_requested = true;
    if (!win32_process_end_left_out(process)) {
        /* Held before anything ends, while the list still shows who started whom. */
        Win32Kin kin[WIN32_KIN_MAX];
        const size_t kin_count = win32_process_kin(process, kin, WIN32_KIN_MAX);
        win32_process_force(process);
        for (size_t i = 0; i < kin_count; i++) {
            TerminateProcess(kin[i].handle, 1);   /* one the job held is ending already */
            CloseHandle(kin[i].handle);
        }
    }
    if (process->native_handle) {
        /* TerminateProcess only starts the end; wait for it, as the POSIX backend reaps
           its child, so the caller never goes on while it may still be writing. */
        if (WaitForSingleObject((HANDLE)process->native_handle,
                                NK_PLATFORM_TERMINATE_WAIT_MS) != WAIT_OBJECT_0) {
            process->is_active = true;
            /* The next forced close is a second after this wait, not after its start. */
            process->stop_forced_ms = (uint64_t)GetTickCount64();
            return;
        }
    }
    process->is_active = false;
}

void nk_platform_close_process(NkProcessHandle *process) {
    if (!process) return;
    if (process->job_handle) {
        CloseHandle((HANDLE)process->job_handle);
        process->job_handle = NULL;
    }
    if (process->native_handle) {
        CloseHandle((HANDLE)process->native_handle);
        process->native_handle = NULL;
    }
    process->process_id = 0;
    process->is_active = false;
    process->has_cached_exit = false;
    process->cached_exit_code = 0;
    process->stop_requested = false;
    process->stop_forced_ms = 0u;
}

bool nk_platform_local_time_zone(int *standard_minutes, bool *daylight_now) {
    TIME_ZONE_INFORMATION zone;
    DWORD id;
    if (!standard_minutes || !daylight_now) return false;
    id = GetTimeZoneInformation(&zone);
    if (id == TIME_ZONE_ID_INVALID) return false;
    /* Bias is minutes to add to local time for UTC, so east of UTC is negative. */
    *standard_minutes = -(int)(zone.Bias + zone.StandardBias);
    *daylight_now = id == TIME_ZONE_ID_DAYLIGHT;
    return true;
}

bool nk_platform_prefers_reduced_motion(void) {
    BOOL animate = TRUE;
    if (!SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animate, 0)) return false;
    return !animate;
}

bool nk_platform_high_contrast(void) {
    HIGHCONTRASTW contrast;
    memset(&contrast, 0, sizeof(contrast));
    contrast.cbSize = sizeof(contrast);
    if (!SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0)) return false;
    return (contrast.dwFlags & HCF_HIGHCONTRASTON) != 0;
}

bool nk_platform_connection_may_charge(void) {
    return false;
}

/* ---- Host seam (nk_platform.h) ----------------------------------------------------------- */

bool nk_platform_can_front_process_windows(void) {
    return true;
}

const char *nk_platform_android_package_inbox(void) {
    return NULL;
}

#if defined(NK_PLAYER_STATE_TEST_SEAMS) || defined(NK_PLAYER_UI_REGRESSION_TEST)
static int s_test_host_kind = -1;
static int s_test_device_form = -1;

void nk_platform_test_set_host_kind(NkHostKind host) {
    s_test_host_kind = (int)host;
}

void nk_platform_test_set_device_form(int form) {
    s_test_device_form = form;
}
#endif

NkHostKind nk_platform_host_kind(void) {
#if defined(NK_PLAYER_STATE_TEST_SEAMS) || defined(NK_PLAYER_UI_REGRESSION_TEST)
    if (s_test_host_kind >= 0) return (NkHostKind)s_test_host_kind;
#endif
    return NK_HOST_WINDOWS;
}

bool nk_platform_folder_is_read_only(const char *path) {
    (void)path;
    return false;
}

NkDeviceForm nk_platform_device_form(void) {
#if defined(NK_PLAYER_STATE_TEST_SEAMS) || defined(NK_PLAYER_UI_REGRESSION_TEST)
    if (s_test_device_form >= 0) return (NkDeviceForm)s_test_device_form;
#endif
    static int form = -1;
    if (form < 0) {
        NkDeviceFacts facts = {NK_HOST_WINDOWS, NULL, NULL, getenv("SteamDeck"), NULL};
        form = nk_device_form_from(&facts);
    }
    return (NkDeviceForm)form;
}

bool nk_platform_is_path_separator(char c) {
    return c == '\\' || c == '/';
}

bool nk_platform_path_is_absolute(const char *path) {
    if (path == NULL || path[0] == '\0') return false;
    return (((path[0] >= 'A' && path[0] <= 'Z') || (path[0] >= 'a' && path[0] <= 'z')) &&
            path[1] == ':' && nk_platform_is_path_separator(path[2])) ||
           (nk_platform_is_path_separator(path[0]) && nk_platform_is_path_separator(path[1]));
}

/* The rule is nk_shared_path_is_device's, so the readers linked without this backend (the
   disc reader in nk_iso.c) refuse the same paths (#3337). */
bool nk_platform_path_is_device(const char *path) {
    return nk_shared_path_is_device(path);
}

bool nk_platform_path_chars_equal(char a, char b) {
    if (a == '/') a = '\\';
    if (b == '/') b = '\\';
    return tolower((unsigned char)a) == tolower((unsigned char)b);
}

/* The variable's current value in UTF-8 in `slot`, or NULL when unset, empty or not
   valid UTF-16. Read through the wide environment like every other path here: the
   narrow getenv gives code-page bytes, which a UTF-8 reader (the redaction of the
   profile path and user name, the personal-folder checks) never matches. The slot is
   rewritten only when the value changed, under `lock`, so a caller holding the
   pointer keeps a stable string, as getenv's is until the variable changes. */
static const char *env_value_utf8_slot(const WCHAR *name, char *slot, size_t slot_size,
                                       SRWLOCK *lock) {
    char *fresh = (char *)malloc(slot_size);
    if (!fresh) return NULL;
    bool have = env_get_utf8(name, fresh, slot_size);
    const char *result = NULL;
    AcquireSRWLockExclusive(lock);
    if (have) {
        if (strcmp(slot, fresh) != 0) memcpy(slot, fresh, strlen(fresh) + 1);
        result = slot;
    }
    ReleaseSRWLockExclusive(lock);
    free(fresh);
    return result;
}

/* 32767 UTF-16 units, the variable limit, are at most three UTF-8 bytes each. */
#define NK_ENV_UTF8_SLOT (32767u * 3u + 1u)

const char *nk_platform_env_home_dir(void) {
    static char slot[NK_ENV_UTF8_SLOT];
    static SRWLOCK lock = SRWLOCK_INIT;
    return env_value_utf8_slot(L"USERPROFILE", slot, sizeof(slot), &lock);
}

const char *nk_platform_env_user_name(void) {
    static char slot[NK_ENV_UTF8_SLOT];
    static SRWLOCK lock = SRWLOCK_INIT;
    return env_value_utf8_slot(L"USERNAME", slot, sizeof(slot), &lock);
}

int nk_platform_env_utf8(const char *name, char *out, size_t cap) {
    WCHAR wname[128];
    WCHAR probe[1];
    if (!out || cap == 0) return -1;
    out[0] = '\0';
    if (!name || !utf8_to_wide(name, wname, sizeof(wname) / sizeof(wname[0]))) return -1;
    SetLastError(ERROR_SUCCESS);
    if (GetEnvironmentVariableW(wname, probe, 1) == 0)
        return GetLastError() == ERROR_ENVVAR_NOT_FOUND ? 0 : 1;   /* unset, or set and empty */
    return env_get_utf8(wname, out, cap) ? 1 : -1;
}

bool nk_platform_machine_name_utf8(char *out, size_t cap) {
    WCHAR name[MAX_COMPUTERNAME_LENGTH + 1];
    DWORD len = (DWORD)(sizeof(name) / sizeof(name[0]));
    if (!out || cap == 0) return false;
    out[0] = '\0';
    if (!GetComputerNameW(name, &len) || len == 0) return false;
    return wide_to_utf8(name, out, cap);
}

unsigned long nk_platform_process_id(void) {
    return (unsigned long)_getpid();
}

bool nk_platform_local_pipe_supported(void) {
    return true;
}

bool nk_platform_local_pipe_open(NkLocalPipe *pipe, const char *name) {
    if (!pipe) return false;
    memset(pipe, 0, sizeof(*pipe));
    if (!name || !*name || strchr(name, '\\') || strchr(name, '/')) return false;
    char narrow[128];
    WCHAR wide[128];
    int n = snprintf(narrow, sizeof(narrow), "\\\\.\\pipe\\%s", name);
    if (n <= 0 || (size_t)n >= sizeof(narrow) ||
        !utf8_to_wide(narrow, wide, sizeof(wide) / sizeof(wide[0]))) {
        return false;
    }
    /* Identification level only: whatever program serves the pipe (any local process could
       create it first) may learn who connected but can never impersonate this user. */
    HANDLE handle = CreateFileW(wide, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
                                FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT |
                                    SECURITY_IDENTIFICATION,
                                NULL);
    if (handle == INVALID_HANDLE_VALUE) return false;
    pipe->handle = handle;
    pipe->open = true;
    return true;
}

/* One overlapped transfer that gives up after timeout_ms, cancelling what is left. */
static bool local_pipe_transfer(HANDLE handle, bool writing, void *data, DWORD len,
                                unsigned timeout_ms, DWORD *done) {
    OVERLAPPED ov;
    memset(&ov, 0, sizeof(ov));
    ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!ov.hEvent) return false;
    *done = 0;
    BOOL ok = writing ? WriteFile(handle, data, len, NULL, &ov)
                      : ReadFile(handle, data, len, NULL, &ov);
    bool result = false;
    if (ok || GetLastError() == ERROR_IO_PENDING) {
        if (WaitForSingleObject(ov.hEvent, timeout_ms) == WAIT_OBJECT_0) {
            result = GetOverlappedResult(handle, &ov, done, FALSE) != 0;
        } else {
            (void)CancelIoEx(handle, &ov);
            (void)GetOverlappedResult(handle, &ov, done, TRUE);
        }
    }
    CloseHandle(ov.hEvent);
    return result;
}

bool nk_platform_local_pipe_write(NkLocalPipe *pipe, const void *data, size_t len,
                                  unsigned timeout_ms) {
    if (!pipe || !pipe->open || !data || len == 0 || len > 0x7fffffffu) return false;
    DWORD done = 0;
    return local_pipe_transfer((HANDLE)pipe->handle, true, (void *)data, (DWORD)len,
                               timeout_ms, &done) &&
           done == (DWORD)len;
}

long nk_platform_local_pipe_read(NkLocalPipe *pipe, void *buf, size_t cap) {
    if (!pipe || !pipe->open || !buf || cap == 0) return -1;
    DWORD avail = 0;
    if (!PeekNamedPipe((HANDLE)pipe->handle, NULL, 0, NULL, &avail, NULL)) return -1;
    if (avail == 0) return 0;
    DWORD want = avail < cap ? avail : (DWORD)(cap > 0x7fffffffu ? 0x7fffffffu : cap);
    DWORD done = 0;
    /* The bytes are already in the pipe, so this completes at once; the bound only keeps a
       misbehaving server from holding the caller. */
    if (!local_pipe_transfer((HANDLE)pipe->handle, false, buf, want, 1000u, &done)) return -1;
    return (long)done;
}

void nk_platform_local_pipe_close(NkLocalPipe *pipe) {
    if (!pipe) return;
    if (pipe->open && pipe->handle) CloseHandle((HANDLE)pipe->handle);
    pipe->handle = NULL;
    pipe->open = false;
}

int nk_platform_last_os_error(void) {
    return (int)GetLastError();
}

void nk_platform_set_last_os_error(int os_error) {
    SetLastError((DWORD)os_error);
}

void nk_platform_clear_stream_error(void) {
    errno = 0;
    (void)_set_doserrno(0);
}

int nk_platform_last_stream_error(void) {
    /* The CRT sets only errno for a write that stored nothing. */
    if (errno == ENOSPC) return ERROR_DISK_FULL;
    unsigned long os_error = 0;
    (void)_get_doserrno(&os_error);
    return (int)os_error;
}

bool nk_platform_os_error_is_disk_full(int os_error) {
    /* The last is a network drive's, for a share with a limit for each user. */
    return os_error == ERROR_DISK_FULL || os_error == ERROR_HANDLE_DISK_FULL ||
           os_error == ERROR_DISK_QUOTA_EXCEEDED;
}

bool nk_platform_os_error_is_path_too_long(int os_error) {
    return os_error == ERROR_FILENAME_EXCED_RANGE;
}

bool nk_platform_os_error_is_held(int os_error) {
    return os_error == ERROR_SHARING_VIOLATION || os_error == ERROR_LOCK_VIOLATION ||
           os_error == ERROR_ACCESS_DENIED;
}

bool nk_platform_os_error_is_open_elsewhere(int os_error) {
    return os_error == ERROR_SHARING_VIOLATION || os_error == ERROR_LOCK_VIOLATION;
}

void nk_platform_pause(unsigned int milliseconds) {
    Sleep(milliseconds);
}

bool nk_platform_os_error_is_denied(int os_error) {
    return os_error == ERROR_ACCESS_DENIED || os_error == ERROR_WRITE_PROTECT;
}

static bool system_font_file_exists(const char *path) {
    FILE *f = nk_fopen_utf8(path, "rb");
    if (!f) return false;
    fclose(f);
    return true;
}

bool nk_platform_find_system_ui_font(char *out_path, size_t out_len) {
    if (!out_path || out_len == 0) return false;
    /* Check user-provided open-source fonts first (the fonts sibling of the
     * canonical per-user data root), followed by Windows system fonts (%WINDIR%\Fonts\).
     * Open-source font guidelines:
     * - Native UI & Setup Wizard: Inter, Roboto Flex, Rubik (SIL OFL)
     * - In-Game HUD: M PLUS Rounded 1c, Rubik, Nunito (SIL OFL)
     * - Japanese Text: Kosugi Maru, Zen Maru Gothic (SIL OFL) */
    static const char *kOpenSourceFiles[] = {
        "Inter-Regular.ttf", "Inter.ttf",
        "RobotoFlex-Regular.ttf", "Roboto-Regular.ttf",
        "Rubik-Regular.ttf", "Rubik.ttf",
        "MPLUSRounded1c-Regular.ttf", "Nunito-Regular.ttf",
        "KosugiMaru-Regular.ttf",
        NULL
    };
    char data_root[NK_MAX_PATH];
    char app_fonts_root[NK_MAX_PATH];
    bool have_app_fonts_root = false;
    if (nk_platform_resolve_app_data_dir(data_root, sizeof(data_root))) {
        /* Windows keeps data under <vendor>/data, so fonts sit beside it in <vendor>/fonts. */
        char *leaf = strrchr(data_root, '\\');
        if (leaf && strcmp(leaf + 1, "data") == 0) *leaf = '\0';
        int written = snprintf(app_fonts_root, sizeof(app_fonts_root), "%s\\fonts", data_root);
        have_app_fonts_root = written > 0 && (size_t)written < sizeof(app_fonts_root);
    }
    if (have_app_fonts_root) {
        for (int i = 0; kOpenSourceFiles[i]; i++) {
            snprintf(out_path, out_len, "%s\\%s", app_fonts_root, kOpenSourceFiles[i]);
            if (system_font_file_exists(out_path)) return true;
        }
    }

    const char *windir = getenv("WINDIR");
    char base[NK_MAX_PATH];
    if (windir && *windir) {
        snprintf(base, sizeof(base), "%s", windir);
    } else {
        snprintf(base, sizeof(base), "C:\\Windows");
    }
    for (int i = 0; kOpenSourceFiles[i]; i++) {
        snprintf(out_path, out_len, "%s\\Fonts\\%s", base, kOpenSourceFiles[i]);
        if (system_font_file_exists(out_path)) return true;
    }

    static const char *kFiles[] = { "segoeui.ttf", "tahoma.ttf", "arial.ttf", NULL };
    for (int i = 0; kFiles[i]; i++) {
        snprintf(out_path, out_len, "%s\\Fonts\\%s", base, kFiles[i]);
        if (system_font_file_exists(out_path)) return true;
    }
    return false;
}

bool nk_platform_harden_library_search(void) {
    return SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_DEFAULT_DIRS) != 0;
}

bool nk_platform_init_utf8_main(int *argc, char ***argv) {
    if (!argc || !argv) return false;
    SetConsoleOutputCP(CP_UTF8);
    int wargc = 0;
    LPWSTR *wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    if (!wargv) return false;
    /* argv[argc] is NULL, as C requires of main's own array. */
    char **u8_argv = (char **)calloc((size_t)wargc + 1u, sizeof(char *));
    if (!u8_argv) {
        LocalFree(wargv);
        return false;
    }
    for (int i = 0; i < wargc; i++) {
        int len = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, NULL, 0, NULL, NULL);
        u8_argv[i] = len > 0 ? (char *)malloc((size_t)len) : NULL;
        if (!u8_argv[i] ||
            WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, u8_argv[i], len, NULL, NULL) <= 0) {
            for (int j = 0; j <= i; j++) free(u8_argv[j]);
            free(u8_argv);
            LocalFree(wargv);
            return false;
        }
    }
    LocalFree(wargv);
    *argc = wargc;
    *argv = u8_argv;
    return true;
}

/* The Windows player is a GUI-subsystem program (-mwindows, CMake WIN32_EXECUTABLE), so a
 * double-click starts with no console window. A process that already has standard handles, one
 * started from cmd, PowerShell or Git Bash, keeps them. Without handles, the streams go to the
 * parent terminal's console when there is one, and otherwise to the fallback file in the logs
 * folder under the player's data folder. */
static void attach_standard_streams(const char *fallback_log_name) {
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (out != NULL && out != INVALID_HANDLE_VALUE) return;

    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        SetConsoleOutputCP(CP_UTF8);
        (void)freopen("CONOUT$", "w", stdout);
        (void)freopen("CONOUT$", "w", stderr);
        return;
    }

    char dir[NK_MAX_PATH];
    char path[NK_MAX_PATH];
    if (!fallback_log_name || !fallback_log_name[0] ||
        !nk_platform_get_path(NK_PATH_LOGS, dir, sizeof(dir)) || !nk_platform_mkdir_p(dir) ||
        snprintf(path, sizeof(path), "%s\\%s", dir, fallback_log_name) >= (int)sizeof(path)) {
        return;
    }
    /* The streams themselves are reopened on the file. A GUI process started
       without standard handles has stdout and stderr bound to no descriptor
       (_fileno returns -2), so pointing descriptors 1 and 2 at the file with
       _dup2 left both streams writing nowhere and the file empty. Each run
       starts the file afresh, unless another process still writes to it: opening
       it without sharing writes then fails before anything is erased, and this
       run's lines go after the other's (#5590). Both streams append, so their
       lines interleave in order instead of overwriting each other. */
    WCHAR wpath[32768];
    if (!file_path(path, wpath, sizeof(wpath) / sizeof(wpath[0]))) return;
    HANDLE fresh = CreateFileW(wpath, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (fresh != INVALID_HANDLE_VALUE) CloseHandle(fresh);
    else if (GetLastError() != ERROR_SHARING_VIOLATION) return;
    if (!_wfreopen(wpath, L"ab", stdout)) {
        /* Another start at the same moment may hold the file as `fresh` did above, which refuses
           this writer: that handle is gone a moment later. */
        Sleep(50);
        if (!_wfreopen(wpath, L"ab", stdout)) return;
    }
    if (!_wfreopen(wpath, L"ab", stderr)) return;
    /* Code that writes to the process's standard handles rather than the CRT
       streams reaches the same file. */
    SetStdHandle(STD_OUTPUT_HANDLE, (HANDLE)_get_osfhandle(_fileno(stdout)));
    SetStdHandle(STD_ERROR_HANDLE, (HANDLE)_get_osfhandle(_fileno(stderr)));
}

void nk_platform_setup_standard_streams(const char *fallback_log_name) {
    attach_standard_streams(fallback_log_name);
    /* The Windows CRT has no line buffering: _IOLBF is full buffering, so a file or pipe got
       nothing until 4 KiB had piled up or the program exited, and player-output.txt stayed
       empty while the player ran (#1303). Unbuffered, each printf reaches it at once. */
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
}

/* `path` with ".<n>" before its extension (from the last '.' of its last component, unless
   that component starts with it), else at its end. Either separator ends a component. */
static bool numbered_log_path(const char *path, unsigned n, char *out, size_t out_size) {
    const char *leaf = path;
    for (const char *c = path; *c; c++) {
        if (*c == '/' || *c == '\\') leaf = c + 1;
    }
    const char *dot = strrchr(leaf, '.');
    if (dot == leaf) dot = NULL;
    size_t stem = dot ? (size_t)(dot - path) : strlen(path);
    int written = snprintf(out, out_size, "%.*s.%u%s", (int)stem, path, n, dot ? dot : "");
    return written > 0 && (size_t)written < out_size;
}

bool nk_platform_rotate_log_files(const char *path, unsigned keep) {
    char from[NK_MAX_PATH];
    char to[NK_MAX_PATH];
    bool ok = true;
    if (!path || !path[0] || strlen(path) >= NK_MAX_PATH) return false;
    if (keep == 0u) return !nk_platform_file_exists(path) || nk_remove_utf8(path) == 0;
    if (!numbered_log_path(path, keep, to, sizeof(to))) return false;
    if (nk_platform_file_exists(to) && nk_remove_utf8(to) != 0) ok = false;
    for (unsigned n = keep; n > 1u; n--) {
        if (!numbered_log_path(path, n - 1u, from, sizeof(from)) ||
            !numbered_log_path(path, n, to, sizeof(to))) {
            return false;
        }
        if (nk_platform_file_exists(from) && nk_rename_utf8(from, to) != 0) ok = false;
    }
    if (!numbered_log_path(path, 1u, to, sizeof(to))) return false;
    if (nk_platform_file_exists(path) && nk_rename_utf8(path, to) != 0) ok = false;
    return ok;
}

/* Below this many files a thread costs more than it saves. */
#define FILE_OPEN_PARALLEL_MIN 32u
#define RUN_SLOTS_THREADS_MAX 16u

size_t nk_platform_file_open_threads(size_t count, size_t most) {
    if (count < FILE_OPEN_PARALLEL_MIN) return 1u;
    size_t threads = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    if (threads > count / 4u) threads = count / 4u;
    if (threads > most) threads = most;
    return threads > 1u ? threads : 1u;
}

typedef struct {
    size_t count;
    void (*run)(void *ctx, size_t slot);
    void *ctx;
    volatile LONG64 next;
} RunSlotsJob;

static void run_slots_drain(RunSlotsJob *job) {
    for (;;) {
        ULONG64 slot = (ULONG64)(InterlockedIncrement64(&job->next) - 1);
        if (slot >= job->count) return;
        job->run(job->ctx, (size_t)slot);
    }
}

static unsigned __stdcall run_slots_worker(void *arg) {
    run_slots_drain((RunSlotsJob *)arg);
    return 0u;
}

size_t nk_platform_run_slots(size_t count, size_t threads, void (*run)(void *ctx, size_t slot),
                             void *ctx) {
    HANDLE started[RUN_SLOTS_THREADS_MAX];
    size_t started_count = 0;
    RunSlotsJob job = { count, run, ctx, 0 };
    if (threads > RUN_SLOTS_THREADS_MAX) threads = RUN_SLOTS_THREADS_MAX;
    while (started_count + 1u < threads) {
        /* _beginthreadex, not CreateThread: the slots run C runtime file and allocation code. */
        uintptr_t handle = _beginthreadex(NULL, 0u, run_slots_worker, &job, 0u, NULL);
        if (!handle) break;
        started[started_count++] = (HANDLE)handle;
    }
    run_slots_drain(&job);
    if (started_count) WaitForMultipleObjects((DWORD)started_count, started, TRUE, INFINITE);
    for (size_t i = 0; i < started_count; i++) CloseHandle(started[i]);
    return started_count;
}

/* Android only: a Windows process gets its environment from the process that started it. */
bool nk_platform_android_import_environment(void *jni_env) {
    (void)jni_env;
    return true;
}

/* Nothing to prepare on Windows: the player and runtime start as ordinary processes. */
bool nk_platform_host_startup(const char *log_tag) {
    (void)log_tag;
    return true;
}

void nk_platform_host_shutdown(void) {}

/* ---- A game's output through its launcher (#3750) ---------------------------------------- */

bool nk_platform_can_relay_game_output(void) {
    return true;
}

/* An overlapped named pipe: the launcher's end can be read with a timeout, which an anonymous
   pipe cannot. The child's end is an ordinary synchronous handle, as a CRT expects. */
struct NkOutputPipe {
    HANDLE read_end;
    HANDLE event;
};

static volatile LONG s_output_pipe_serial;

bool nk_platform_spawn_relayed_process(const char *executable_path,
                                       const char *const *argv, const char *const *envp,
                                       const char *working_directory, const NkFileLock *lock,
                                       NkOutputPipe **out_pipe, NkProcessHandle *out_process) {
    if (out_pipe) *out_pipe = NULL;
    if (!executable_path || !out_pipe || !out_process) return false;
    memset(out_process, 0, sizeof(*out_process));
    if (lock && !lock->held) return false;
    NkOutputPipe *pipe = (NkOutputPipe *)calloc(1u, sizeof(*pipe));
    if (!pipe) {
        out_process->spawn_error = ERROR_NOT_ENOUGH_MEMORY;
        return false;
    }
    WCHAR name[128];
    _snwprintf(name, sizeof(name) / sizeof(name[0]),
               L"\\\\.\\pipe\\nakagawa-game-output-%lu-%ld-%llu",
               (unsigned long)GetCurrentProcessId(),
               (long)InterlockedIncrement(&s_output_pipe_serial),
               (unsigned long long)GetTickCount64());
    name[sizeof(name) / sizeof(name[0]) - 1u] = L'\0';
    /* One instance, local clients only, created first by this process: no other process can
       open it in place of the child, and a name another process took fails here. */
    pipe->read_end = CreateNamedPipeW(name,
                                      PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED |
                                          FILE_FLAG_FIRST_PIPE_INSTANCE,
                                      PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT |
                                          PIPE_REJECT_REMOTE_CLIENTS,
                                      1u, 0u, 65536u, 0u, NULL);
    if (pipe->read_end == INVALID_HANDLE_VALUE) {
        out_process->spawn_error = (int)GetLastError();
        free(pipe);
        return false;
    }
    pipe->event = CreateEventW(NULL, TRUE, FALSE, NULL);
    SECURITY_ATTRIBUTES inherit;
    memset(&inherit, 0, sizeof(inherit));
    inherit.nLength = sizeof(inherit);
    inherit.bInheritHandle = TRUE;
    HANDLE write_end = pipe->event
        ? CreateFileW(name, GENERIC_WRITE, 0u, &inherit, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                      NULL)
        : INVALID_HANDLE_VALUE;
    if (write_end == INVALID_HANDLE_VALUE) {
        out_process->spawn_error = (int)GetLastError();
        nk_platform_output_pipe_close(pipe);
        return false;
    }
    /* The child end is open, so the pipe is already connected: the call only confirms it. */
    if (!ConnectNamedPipe(pipe->read_end, NULL) && GetLastError() != ERROR_PIPE_CONNECTED) {
        out_process->spawn_error = (int)GetLastError();
        CloseHandle(write_end);
        nk_platform_output_pipe_close(pipe);
        return false;
    }
    bool ok = win32_spawn_child(executable_path, argv, envp, working_directory, NULL, write_end,
                                NK_PROCESS_PRIORITY_NORMAL, out_process);
    /* Only the child keeps a write end: the read sees end of file once it and the processes
       it started (all in its job) have closed theirs. */
    CloseHandle(write_end);
    if (!ok) {
        int error = out_process->spawn_error;
        nk_platform_output_pipe_close(pipe);
        out_process->spawn_error = error;
        return false;
    }
    *out_pipe = pipe;
    return true;
}

long nk_platform_output_pipe_read(NkOutputPipe *pipe, void *buffer, size_t capacity,
                                  unsigned timeout_ms, int *os_error) {
    if (os_error) *os_error = 0;
    if (!pipe || !buffer || capacity == 0u) {
        if (os_error) *os_error = ERROR_INVALID_PARAMETER;
        return NK_OUTPUT_PIPE_ERROR;
    }
    DWORD want = capacity > 0x40000000u ? 0x40000000u : (DWORD)capacity;
    OVERLAPPED overlapped;
    memset(&overlapped, 0, sizeof(overlapped));
    overlapped.hEvent = pipe->event;
    ResetEvent(pipe->event);
    DWORD got = 0;
    if (!ReadFile(pipe->read_end, buffer, want, &got, &overlapped)) {
        DWORD error = GetLastError();
        if (error == ERROR_BROKEN_PIPE) return 0;
        if (error != ERROR_IO_PENDING) {
            if (os_error) *os_error = (int)error;
            return NK_OUTPUT_PIPE_ERROR;
        }
        DWORD waited = WaitForSingleObject(pipe->event, timeout_ms);
        if (waited != WAIT_OBJECT_0) {
            /* Nothing yet: cancel the read, then take what it may still have finished with. */
            (void)CancelIoEx(pipe->read_end, &overlapped);
        }
        if (!GetOverlappedResult(pipe->read_end, &overlapped, &got, TRUE)) {
            error = GetLastError();
            if (error == ERROR_BROKEN_PIPE) return 0;
            if (error == ERROR_OPERATION_ABORTED) return NK_OUTPUT_PIPE_TIMEOUT;
            if (os_error) *os_error = (int)error;
            return NK_OUTPUT_PIPE_ERROR;
        }
    }
    /* A byte pipe completes a read only with data; zero bytes is no data yet. */
    return got > 0u ? (long)got : NK_OUTPUT_PIPE_TIMEOUT;
}

void nk_platform_output_pipe_close(NkOutputPipe *pipe) {
    if (!pipe) return;
    if (pipe->read_end && pipe->read_end != INVALID_HANDLE_VALUE) CloseHandle(pipe->read_end);
    if (pipe->event) CloseHandle(pipe->event);
    free(pipe);
}

struct NkThread {
    HANDLE handle;
    void (*fn)(void *argument);
    void *argument;
};

static DWORD WINAPI win32_thread_main(LPVOID parameter) {
    NkThread *thread = (NkThread *)parameter;
    thread->fn(thread->argument);
    return 0u;
}

bool nk_platform_thread_start(NkThread **out_thread, void (*fn)(void *argument), void *argument) {
    if (!out_thread) return false;
    *out_thread = NULL;
    if (!fn) return false;
    NkThread *thread = (NkThread *)calloc(1u, sizeof(*thread));
    if (!thread) return false;
    thread->fn = fn;
    thread->argument = argument;
    thread->handle = CreateThread(NULL, 0u, win32_thread_main, thread, 0u, NULL);
    if (!thread->handle) {
        free(thread);
        return false;
    }
    *out_thread = thread;
    return true;
}

void nk_platform_thread_join(NkThread *thread) {
    if (!thread) return;
    (void)WaitForSingleObject(thread->handle, INFINITE);
    CloseHandle(thread->handle);
    free(thread);
}

struct NkMutex {
    CRITICAL_SECTION section;
};

NkMutex *nk_platform_mutex_create(void) {
    NkMutex *mutex = (NkMutex *)calloc(1u, sizeof(*mutex));
    if (mutex) InitializeCriticalSection(&mutex->section);
    return mutex;
}

void nk_platform_mutex_lock(NkMutex *mutex) {
    EnterCriticalSection(&mutex->section);
}

void nk_platform_mutex_unlock(NkMutex *mutex) {
    LeaveCriticalSection(&mutex->section);
}

void nk_platform_mutex_destroy(NkMutex *mutex) {
    if (!mutex) return;
    DeleteCriticalSection(&mutex->section);
    free(mutex);
}

FILE *nk_platform_run_file_open(const char *path) {
    WCHAR wpath[32768];
    if (!path || !path[0] || !file_path(path, wpath, sizeof(wpath) / sizeof(wpath[0]))) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return NULL;
    }
    /* Read and write sharing, never delete sharing: a later launcher's clean-up
       (nk_platform_remove_left_behind_file) cannot open it for deletion while this is open. */
    HANDLE handle = CreateFileW(wpath, GENERIC_READ | GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (handle == INVALID_HANDLE_VALUE) return NULL;
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(handle, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0) {
        DWORD error = GetLastError();
        CloseHandle(handle);
        SetLastError(error != ERROR_SUCCESS ? error : ERROR_CANT_ACCESS_FILE);
        return NULL;
    }
    int fd = _open_osfhandle((intptr_t)handle, _O_RDWR | _O_BINARY);
    if (fd < 0) {
        CloseHandle(handle);
        SetLastError(ERROR_TOO_MANY_OPEN_FILES);
        return NULL;
    }
    FILE *file = _fdopen(fd, "r+b");
    if (!file) {
        _close(fd);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }
    return file;
}

bool nk_platform_file_truncate(FILE *file, uint64_t size) {
    if (!file || size > (uint64_t)INT64_MAX || fflush(file) != 0) return false;
    return _chsize_s(_fileno(file), (__int64)size) == 0;
}

bool nk_platform_process_id_running(int process_id) {
    if (process_id <= 0) return false;
    HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)process_id);
    if (!process) {
        /* A process that exists but refuses this caller is still running. */
        return GetLastError() == ERROR_ACCESS_DENIED;
    }
    DWORD waited = WaitForSingleObject(process, 0u);
    CloseHandle(process);
    return waited == WAIT_TIMEOUT;
}

NkLeftBehindResult nk_platform_remove_left_behind_file(const char *path) {
    WCHAR wpath[32768];
    if (!path || !path[0] || !file_path(path, wpath, sizeof(wpath) / sizeof(wpath[0]))) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return NK_LEFT_BEHIND_FAILED;
    }
    /* The link itself, never its target, and no folder (no FILE_FLAG_BACKUP_SEMANTICS). */
    HANDLE handle = CreateFileW(wpath, DELETE | FILE_READ_ATTRIBUTES,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                                OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (handle == INVALID_HANDLE_VALUE) {
        DWORD error = GetLastError();
        if (error == ERROR_SHARING_VIOLATION) return NK_LEFT_BEHIND_HELD;
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
            return NK_LEFT_BEHIND_GONE;
        if (error == ERROR_ACCESS_DENIED) {
            DWORD attributes = GetFileAttributesW(wpath);
            if (attributes != INVALID_FILE_ATTRIBUTES &&
                (attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0)
                return NK_LEFT_BEHIND_NOT_PLAIN;
            SetLastError(error);
        }
        return NK_LEFT_BEHIND_FAILED;
    }
    FILE_ATTRIBUTE_TAG_INFO tag;
    if (!GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &tag, sizeof(tag))) {
        DWORD error = GetLastError();
        CloseHandle(handle);
        SetLastError(error);
        return NK_LEFT_BEHIND_FAILED;
    }
    if ((tag.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0) {
        CloseHandle(handle);
        return NK_LEFT_BEHIND_NOT_PLAIN;
    }
    FILE_DISPOSITION_INFO disposition;
    disposition.DeleteFile = TRUE;
    BOOL removed = SetFileInformationByHandle(handle, FileDispositionInfo, &disposition,
                                              sizeof(disposition));
    DWORD error = removed ? ERROR_SUCCESS : GetLastError();
    CloseHandle(handle);
    if (!removed) {
        SetLastError(error);
        return NK_LEFT_BEHIND_FAILED;
    }
    return NK_LEFT_BEHIND_REMOVED;
}

bool nk_platform_sjis_to_host_path(const char *member, char *out_path, size_t out_size) {
    if (!member || !out_path || out_size == 0) return false;
    int wide_count = MultiByteToWideChar(932, MB_ERR_INVALID_CHARS, member, -1, NULL, 0);
    if (wide_count <= 0) return false;
    WCHAR *wide = (WCHAR *)malloc((size_t)wide_count * sizeof(*wide));
    if (!wide) return false;
    bool okay = MultiByteToWideChar(932, MB_ERR_INVALID_CHARS, member, -1, wide, wide_count) ==
                wide_count;
    if (okay) {
        int utf8_count = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, -1, NULL, 0,
                                             NULL, NULL);
        if (utf8_count <= 0 || (size_t)utf8_count > out_size) {
            okay = false;
        } else {
            okay = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, -1, out_path,
                                       utf8_count, NULL, NULL) == utf8_count;
        }
    }
    free(wide);
    return okay;
}

#endif /* _WIN32 */
