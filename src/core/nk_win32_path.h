/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#ifndef NK_WIN32_PATH_H
#define NK_WIN32_PATH_H

#include <windows.h>
#include <stdbool.h>
#include <stdlib.h>
#include <wchar.h>

/* The standalone VFS and tools also use this without linking the player.
 * GetFullPathNameW resolves relative names and dot segments before the prefix
 * turns off Win32 path parsing. Leave short names alone except for tree walks,
 * which can grow past the limit as they descend. */
static inline bool nk_win32_extend(wchar_t *path, size_t cap, bool tree) {
    for (wchar_t *p = path; *p; ++p) if (*p == L'/') *p = L'\\';
    if (wcsncmp(path, L"\\\\?\\", 4) == 0) return true;
    DWORD need = GetFullPathNameW(path, 0, NULL, NULL);
    if (!need) return false;
    if (!tree && need <= MAX_PATH - 12u && wcslen(path) < MAX_PATH - 12u) return true;
    if (need > cap) {
        SetLastError(ERROR_FILENAME_EXCED_RANGE);
        return false;
    }
    wchar_t *full = (wchar_t *)malloc(need * sizeof(*full));
    if (!full) return false;
    DWORD n = GetFullPathNameW(path, need, full, NULL);
    if (!n || n >= need || wcsncmp(full, L"\\\\.\\", 4) == 0) {
        free(full);
        return false;
    }
    bool unc = full[0] == L'\\' && full[1] == L'\\';
    if (n + (unc ? 6u : 4u) >= cap) {
        free(full);
        SetLastError(ERROR_FILENAME_EXCED_RANGE);
        return false;
    }
    wcscpy(path, unc ? L"\\\\?\\UNC\\" : L"\\\\?\\");
    wcscat(path, full + (unc ? 2 : 0));
    free(full);
    return true;
}

static inline bool nk_win32_path(const char *path, wchar_t *wide, size_t cap) {
    return path && *path && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1,
                                                wide, (int)cap) > 0 &&
           nk_win32_extend(wide, cap, false);
}

#endif
