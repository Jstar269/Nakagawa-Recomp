/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#ifndef NATIVE_TEST_ISOLATION_H
#define NATIVE_TEST_ISOLATION_H

#include "nk_platform.h"
#include "nk_types.h"
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NATIVE_TEST_PATH_MAX 1024

/* Creates a per-run temporary root named by tag and process id, arranges for
 * removal at exit via atexit. Must be called before any fixture is written. */
void native_test_create_root(const char *tag);

/* Points per-user environment variables (LOCALAPPDATA/APPDATA on Windows,
 * XDG variables and HOME on POSIX) into the temporary root created by
 * native_test_create_root. */
void native_test_isolate_user_data_roots(void);

/* Guard: fails when the per-user cache root resolves outside the temporary
 * root. Call after native_test_isolate_user_data_roots. */
void native_test_assert_cache_root_isolated(void);

/* Guard: fails when the per-user config root resolves outside the temporary
 * root. Call after native_test_isolate_user_data_roots. */
void native_test_assert_config_root_isolated(void);

/* Captures the real config paths before isolation, for later verification that
 * the real config directories were not touched: the settings folder the
 * production resolver names (on Windows LOCALAPPDATA read as UTF-8, then the
 * Known Folder, then APPDATA), and on Linux and macOS the settings folders of
 * both data layouts (#324, nk_data_migrate.h), the one in use first. */
void native_test_capture_real_config_probe(void);

/* Captures again from the current environment, replacing the earlier capture.
 * Only the guard's own test uses it, after pointing HOME and the XDG variables
 * at a stand-in profile. */
void native_test_recapture_real_config_probe(void);

/* Whether every captured real config directory is as it was at the capture;
 * when not, problem names what changed. */
bool native_test_real_config_unchanged(char *problem, size_t problem_size);

/* Verifies the real config directories were not modified during the test run,
 * and aborts naming the change when one was. A directory absent before must
 * still be absent; one present before must hold the same files and folders, by
 * relative name and content (a rewrite that keeps the size and timestamp is a
 * change). Links are compared by name and never followed. */
void native_test_assert_real_config_untouched(void);

/* Returns the path to the temporary root created for this run. */
const char *native_test_get_root(void);

/* Returns the real config probe path captured before isolation: the settings
 * folder of the layout in use, or "" when none could be named. */
const char *native_test_get_real_config_probe(void);

/* Returns the index-th captured real config path (0 is the layout in use, 1 the
 * other layout's on Linux and macOS), or "" past the last. */
const char *native_test_get_real_config_probe_at(size_t index);

/* Returns true when child lies within parent directory. */
bool native_test_path_within(const char *child, const char *parent);

/* Removes a directory tree without following links. Returns true on success,
 * or false on failure with an error diagnostic written to stderr. */
bool native_test_remove_tree(const char *path);

/* Helper to set or clear (value == NULL or empty "") an environment variable.
 * When clearing, removes the variable from both CRT (getenv) and Win32
 * (GetEnvironmentVariableW) environments on Windows, or via unsetenv on POSIX. */
void native_test_set_env(const char *name, const char *value);

#if defined(NK_PLATFORM_HAS_STOP_TEST_SEAM)
/* Makes a running child one that nk_platform_terminate_process cannot end, as a program the
 * system itself cannot end. The backend's own seam does it (nk_platform_test_set_unstoppable):
 * the handle stays the child's own, and every end the backend would ask of or force on the
 * child is left out. real keeps a copy of the handle as it was. One at a time. Only in a build
 * whose platform file has the seam. */
void native_test_make_unstoppable(NkProcessHandle *process, NkProcessHandle *real);

/* Undoes native_test_make_unstoppable: the child, still running, can be ended again. */
void native_test_make_stoppable(NkProcessHandle *process, const NkProcessHandle *real);
#endif

#ifdef __cplusplus
}
#endif

#endif /* NATIVE_TEST_ISOLATION_H */
