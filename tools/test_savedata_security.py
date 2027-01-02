# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Production-path regressions for the bounded savedata security successor.

The C harness includes the real src/rt/savedata.c and drives
sr_savedata_execute(), while the POSIX seam cases also exercise the new
descriptor-relative open primitive directly.  Fixtures are synthetic and
confined to a temporary directory; no title input or private asset is used.
"""

import functools
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

try:
    import scratch_dir
except ModuleNotFoundError:
    from tools import scratch_dir

ROOT = Path(__file__).resolve().parent.parent
SAVEDATA_C = ROOT / "src" / "rt" / "savedata.c"
SEAM_H = ROOT / "src" / "rt" / "vfs_contained.h"
CC = shutil.which("gcc") or shutil.which("cc") or shutil.which("clang")
POSIX_PROFILE = [] if os.name == "nt" else ["-D_POSIX_C_SOURCE=200809L"]

# The production write stages each member in a temporary created exclusively
# through the contained seam and renames it into place only once the whole SAVE
# is staged and journaled (issue #1387).  The by-name mutant swaps only that
# open for a path fopen, so the rest of the function still compiles and the
# mutant fails for its semantic reason: the write-order case sees no exclusive,
# no-follow create.
WRITE_OPEN_BLOCK = (
    "    FILE *f = NULL;\n"
    "    if (sr_cd_open_file(&d->root, d->rel, name, SR_CD_FILE_READ_WRITE_NEW, &f) != SR_CD_OK || !f)\n"
    "        return 0;\n"
)
UNSAFE_WRITE_OPEN = (
    "    char upath[PATH_MAX];\n"
    "    if (!path_join(upath, sizeof(upath), d->dir, name)) return 0;\n"
    "    FILE *f = fopen(upath, \"wb\");\n"
    "    if (!f) return 0;\n"
)


# Shared by the two host harnesses. The test runs in a temporary directory with
# two synthetic saves. Only SLOT00's lookup fails.
LISTDELETE_CASES = r"""
#if defined(_WIN32) || (defined(LOAD_LOOKUP_FAULT) && defined(SR_CD_BACKEND_POSIX_AT))
#define DELETE_SLOT "ms-listdelete/PSP/SAVEDATA/ULUS99999SLOT00"
static void delete_lookup_fault(int on) {
#ifdef _WIN32
    if (on) {
        CHECK(rename(DELETE_SLOT, "held") == 0, "hold SLOT00 aside");
        FILE *file = fopen(DELETE_SLOT, "wb");
        CHECK(file != NULL, "obstruct SLOT00");
        if (file) fclose(file);
    } else {
        CHECK(remove(DELETE_SLOT) == 0 && rename("held", DELETE_SLOT) == 0, "restore SLOT00");
    }
#else
    g_load_lookup_fault = on;
#endif
}

static void select_delete(const char *name) {
#ifdef _WIN32
    _putenv_s("SR_SAVEDATA_LIST_SELECT", name);
#else
    setenv("SR_SAVEDATA_LIST_SELECT", name, 1);
#endif
}

static void check_listdelete_lookup(void) {
    uint8_t block[0x600], list[3 * SAVEDATA_LIST_ENTRY];
    SaveListEntry rows[2];
    uint32_t mode = 0, result;
    int focus = -1;
    sr_w32(PARAM + SDP_mode, SD_LISTDELETE);
    set_guest_string(PARAM + SDP_gameName, "ULUS99999");
    set_guest_string(PARAM + SDP_saveName, "SLOT00");
    sr_w32(PARAM + SDP_dataBuf, DATA);
    sr_w32(PARAM + SDP_dataBufSize, 8u);
    set_guest_string(DATA, "SENTINEL");
    delete_lookup_fault(1);
    select_delete("");
    CHECK(sr_savedata_execute(PARAM) == 0x80110345u, "list-less LISTDELETE keeps its lookup error");
    CHECK(sr_savedata_list_rows(PARAM, sizeof(block), &mode, rows, 2, &focus) == 1 &&
              !strcmp(rows[0].name, "SLOT00") && !strcmp(rows[0].when, "Unavailable"),
          "LISTDELETE window without a list shows the unavailable saveName");
    CHECK(sr_savedata_execute_list_choice(PARAM, sizeof(block), NULL) == 1u, "LISTDELETE window cancel");
    select_delete("CANCEL");
    CHECK(sr_savedata_execute(PARAM) == 1u, "list-less LISTDELETE honors an explicit cancel");
    sr_w32(PARAM + SDP_saveNameList, LIST_NAMES);
    select_delete("SLOT00");
    CHECK(sr_savedata_execute(PARAM) == 0x80110345u, "LISTDELETE empty list refuses unavailable saveName");
    set_guest_string(LIST_NAMES, "MISSING");
    CHECK(sr_savedata_execute(PARAM) == 0x80110347u, "LISTDELETE missing save returns no data");
#ifndef _WIN32
    /* Only the POSIX fault leaves a directory for "<>" to find. */
    set_guest_string(LIST_NAMES, "<>");
    CHECK(sr_savedata_execute(PARAM) == 0x80110345u, "LISTDELETE refuses unavailable first directory");
#endif
    set_guest_string(LIST_NAMES, "SLOT00");
    result = sr_savedata_execute(PARAM);
    CHECK(result == 0x80110345u, "LISTDELETE inaccessible singleton returns access error (0x%08x)", result);
    set_guest_string(LIST_NAMES + SAVEDATA_LIST_ENTRY, "SLOT01");
    memcpy(block, SR_HOST(PARAM), sizeof(block));
    memcpy(list, SR_HOST(LIST_NAMES), sizeof(list));
    result = sr_savedata_execute(PARAM);
    CHECK(result == 0x80110345u, "LISTDELETE inaccessible choice in mixed list (0x%08x)", result);
    select_delete("");
    CHECK(sr_savedata_execute(PARAM) == 1u, "LISTDELETE without a choice cancels");

    int count = sr_savedata_list_rows(PARAM, sizeof(block), &mode, rows, 2, &focus);
    CHECK(count == 2 && mode == SD_LISTDELETE && focus == 0 && !strcmp(rows[0].name, "SLOT00") &&
              rows[0].exists && !strcmp(rows[0].when, "Unavailable") && !rows[0].title[0] &&
              rows[1].exists && !strcmp(rows[1].name, "SLOT01"),
          "LISTDELETE shows unavailable SLOT00 before healthy SLOT01 (%d rows)", count);
    sr_w8(LIST_NAMES, 'X');
    CHECK(sr_savedata_execute_list_choice(PARAM, sizeof(block), "SLOT00") == 1u,
          "LISTDELETE changed list cancels before refusing an unavailable choice");
    sr_w8(LIST_NAMES, 'S');

    /* A newly accessible save was still unavailable in the list the person confirmed. */
    sr_savedata_list_rows(PARAM, sizeof(block), &mode, rows, 2, &focus);
    delete_lookup_fault(0);
    result = sr_savedata_execute_list_choice(PARAM, sizeof(block), "SLOT00");
    CHECK(result == 0x80110345u, "LISTDELETE refuses a recovered unavailable row (0x%08x)", result);
    CHECK(!memcmp(block, SR_HOST(PARAM), sizeof(block)) && !memcmp(list, SR_HOST(LIST_NAMES), sizeof(list)) &&
              !memcmp(SR_HOST(DATA), "SENTINEL", 8u), "LISTDELETE refusals leave guest bytes unchanged");

    /* A fresh list sees the save. Its lookup may still fail before the delete. */
    count = sr_savedata_list_rows(PARAM, sizeof(block), &mode, rows, 2, &focus);
    CHECK(count == 2 && strcmp(rows[0].when, "Unavailable"), "LISTDELETE reopened row is available");
    delete_lookup_fault(1);
    CHECK(sr_savedata_execute_list_choice(PARAM, sizeof(block), "SLOT00") == 0x80110345u,
          "LISTDELETE rechecks a previously available row");
    select_delete("SLOT01");
    CHECK(sr_savedata_execute(PARAM) == 0, "LISTDELETE can still delete the healthy sibling");
    delete_lookup_fault(0);
}
#endif
"""


SECURITY_HARNESS = r"""
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <unistd.h>

#include "recomp.h"

uint8_t *g_mem;
CpuState *s_cpu;
int g_sr_heap_watch_storage;
int g_hle_depth;
static int g_oor;
void sr_oor(uint32_t a, uint32_t v, int s) { (void)a; (void)v; (void)s; g_oor++; }
void sr_heap_note_write(uint32_t a, uint32_t w, uint32_t v, uint32_t p)
    { (void)a; (void)w; (void)v; (void)p; }
void sr_heap_note_bulk_write(uint32_t a, uint32_t w, uint32_t p)
    { (void)a; (void)w; (void)p; }
/* The calling guest thread: 0 (none) except in the preemption cases, which name an owner. */
static uint32_t g_pp_uid;
uint32_t sched_current_uid(void) { return g_pp_uid; }
uint32_t sr_get_ge_status(void) { return 0; }
/* src/rt/hle.c supplies the host Memory Stick free space; these cases do not size it. */
/* 1 GiB free, the Memory Stick in pspautotests utility/savedata/getsize.expected (2ed7c9c5). */
int sr_hle_memstick_free_bytes(uint64_t *free_bytes) { *free_bytes = 0x40000000ull; return 1; }
/* src/rt/hle_io.c checks a new save file against the Memory Stick card (#3745); these cases
 * do not fill the card, so every file fits. */
int io_memstick_card_admits(uint64_t old_end, uint64_t new_end, uint64_t *need_clusters,
                            uint64_t *free_clusters) {
    (void)old_end; (void)new_end;
    if (need_clusters) *need_clusters = 0;
    if (free_clusters) *free_clusters = 0;
    return 1;
}
void io_memstick_changed(void) {}
/* src/rt/hle.c supplies the host clock and the console time zone for save times: a fixed
 * 2001-09-09 01:46:40 UTC and UTC here. */
uint64_t sr_savedata_stamp_tick(void) { return 62135596800000000ull + 1000000000ull * 1000000ull; }
int32_t sr_savedata_console_offset_minutes(void) { return 0; }
/* src/rt/replay_checkpoint.c gates user-file writes while a save state loads (#2146); no load
 * runs here. */
void sr_savestate_user_write(const char *what) { (void)what; }
/* src/rt/gui.c says a refused save in a short in-game toast (#4850, #4948); nothing is drawn
 * here. */
void gui_toast(const char *head, const char *text) { (void)head; (void)text; }
/* src/rt/sched.c supplies the preemption timer's flag, its edge inside a long call and the
 * driver's stop check (#1296). The stub stands for the stronger thread that edge runs: it notes,
 * the first time, what the SAVE had published by then, keeps that thread due again when
 * g_pp_rearm is set, and at call g_pp_act_at does what g_pp_act names: start another savedata
 * operation, end another thread and then start one, or end the saving thread (its coroutine
 * never resumes: longjmp). */
#include <setjmp.h>
#include <sys/file.h>
atomic_int_least32_t sr_preempt_due;
int (*sr_sched_stop_requested)(void);
uint32_t sr_savedata_execute(uint32_t param);
uint32_t sr_savedata_release_thread(uint32_t thread_uid);
int sr_savedata_stop_deferred(uint64_t now_us);
enum { PP_NONE, PP_REENTER, PP_END_OTHER, PP_END_THREAD, PP_STOP_WINDOW };
static int g_pp_calls, g_pp_rearm, g_pp_first_probe = -1, g_pp_act = PP_NONE, g_pp_act_at;
static int (*g_pp_probe)(void);
static uint32_t g_pp_reenter_result, g_pp_release_result, g_pp_running_release = 0xdeadbeefu;
static int g_pp_deferred[3] = {-1, -1, -1};
static jmp_buf g_pp_end;
static void (*g_pp_before_end)(void);
void sched_preempt_point(void) {
    atomic_store_explicit(&sr_preempt_due, g_pp_rearm, memory_order_relaxed);
    if (g_pp_calls++ == 0 && g_pp_probe) g_pp_first_probe = g_pp_probe();
    if (g_pp_act == PP_NONE || g_pp_calls != g_pp_act_at) return;
    if (g_pp_act == PP_END_OTHER) g_pp_release_result = sr_savedata_release_thread(g_pp_uid + 1u);
    if (g_pp_act == PP_REENTER || g_pp_act == PP_END_OTHER)
        g_pp_reenter_result = sr_savedata_execute(0x08800000u);
    if (g_pp_act == PP_STOP_WINDOW) {
        g_pp_deferred[0] = sr_savedata_stop_deferred(1000000u);
        g_pp_deferred[1] = sr_savedata_stop_deferred(5999999u);
        g_pp_deferred[2] = sr_savedata_stop_deferred(6000000u);
    }
    if (g_pp_act == PP_END_THREAD) {
        if (g_pp_before_end) g_pp_before_end();
        g_pp_release_result = sr_savedata_release_thread(g_pp_uid);
        longjmp(g_pp_end, 1);
    }
}
static int pp_stopping(void) { return 1; }
/* The driver's stop check runs inside a SAVE point before the SAVE parks: the owner's end
 * reported there, while its operation is still running, must change nothing. */
static int pp_owner_ends_while_running(void) {
    if (g_pp_running_release == 0xdeadbeefu) g_pp_running_release = sr_savedata_release_thread(g_pp_uid);
    return 0;
}

#ifdef ORDER_INSTRUMENTED
static int g_write_open_count;
static int g_write_open_trunc;
static int g_write_fstat_seen;
static int g_write_nonregular_reported;
static int g_write_ftruncate_count;
static int g_write_bad_order;
static int g_force_nonregular;
static int g_fail_fstat;
static int g_fail_ftruncate;
static int g_fail_fdopen;
static int g_fail_fdopen_any;   /* every fdopen fails: a SAVE's staging open */
static int g_write_pending;
static int g_write_fd = -1;
static int g_write_fd_close_count;
static int g_create_count;      /* openat calls that may create a file */
static int g_create_unsafe;     /* ... without O_EXCL and O_NOFOLLOW, or with O_TRUNC */

int __real_openat(int dirfd, const char *path, int flags, ...);
int __wrap_openat(int dirfd, const char *path, int flags, ...) {
    mode_t mode = 0;
    int result;
    if (flags & O_CREAT) {
        g_create_count++;
        if (!(flags & O_EXCL) || !(flags & O_NOFOLLOW) || (flags & O_TRUNC)) g_create_unsafe++;
    }
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, mode_t);
        va_end(ap);
        result = __real_openat(dirfd, path, flags, mode);
    } else {
        result = __real_openat(dirfd, path, flags);
    }
    if ((flags & O_WRONLY) && !(flags & O_DIRECTORY)) {
        g_write_open_count++;
        if (flags & O_TRUNC) g_write_open_trunc++;
        g_write_fstat_seen = 0;
        g_write_nonregular_reported = 0;
        g_write_pending = 1;
        g_write_fd = result;
    }
    return result;
}

int __real_fstat(int fd, struct stat *st);
int __wrap_fstat(int fd, struct stat *st) {
    if (g_fail_fstat && g_write_pending) {
        errno = EIO;
        return -1;
    }
    int result = __real_fstat(fd, st);
    if (result == 0 && g_write_pending) {
        g_write_fstat_seen = 1;
        if (g_force_nonregular) {
            st->st_mode = (st->st_mode & ~S_IFMT) | S_IFDIR;
            g_write_nonregular_reported = 1;
        }
    }
    return result;
}

int __real_ftruncate(int fd, off_t length);
int __wrap_ftruncate(int fd, off_t length) {
    if (g_write_pending) {
        if (!g_write_fstat_seen || g_write_nonregular_reported) g_write_bad_order++;
        g_write_ftruncate_count++;
    }
    if (g_fail_ftruncate) {
        errno = EIO;
        return -1;
    }
    return __real_ftruncate(fd, length);
}

FILE *__real_fdopen(int fd, const char *mode);
FILE *__wrap_fdopen(int fd, const char *mode) {
    if ((g_fail_fdopen && g_write_pending && fd == g_write_fd) || g_fail_fdopen_any) {
        errno = EIO;
        return NULL;
    }
    return __real_fdopen(fd, mode);
}

int __real_close(int fd);
int __wrap_close(int fd) {
    if (g_write_pending && fd == g_write_fd) {
        g_write_fd_close_count++;
        g_write_fd = -1;
    }
    return __real_close(fd);
}

static void order_reset(void) {
    g_write_open_count = 0;
    g_write_open_trunc = 0;
    g_write_fstat_seen = 0;
    g_write_nonregular_reported = 0;
    g_write_ftruncate_count = 0;
    g_write_bad_order = 0;
    g_force_nonregular = 0;
    g_fail_fstat = 0;
    g_fail_ftruncate = 0;
    g_fail_fdopen = 0;
    g_write_pending = 0;
    g_write_fd = -1;
    g_write_fd_close_count = 0;
    g_create_count = 0;
    g_create_unsafe = 0;
}
#else
static void order_reset(void) { }
#endif

#ifdef INJECT_INSTRUMENTED
/* Issue #1387 failure injection.  Every host operation a SAVE performs on its
 * way to publishing a member -- creating a temporary, writing, flushing,
 * syncing and closing it, renaming it into place -- is numbered in call order;
 * g_inject_at = k makes the k-th one fail ('r' marks a rename).  A failed
 * write first writes half of its bytes, as a full disk does. */
static int g_inject_at, g_inject_ops;
static char g_inject_kind;
static int inject_now(char kind) {
    if (++g_inject_ops != g_inject_at) return 0;
    g_inject_kind = kind;
    return 1;
}

int __real_openat(int dirfd, const char *path, int flags, ...);
int __wrap_openat(int dirfd, const char *path, int flags, ...) {
    if (!(flags & O_CREAT)) return __real_openat(dirfd, path, flags);
    va_list ap;
    va_start(ap, flags);
    mode_t mode = va_arg(ap, mode_t);
    va_end(ap);
    if (inject_now('o')) { errno = ENOSPC; return -1; }
    return __real_openat(dirfd, path, flags, mode);
}

size_t __real_fwrite(const void *p, size_t size, size_t n, FILE *f);
size_t __wrap_fwrite(const void *p, size_t size, size_t n, FILE *f) {
    if (inject_now('w')) {
        size_t half = __real_fwrite(p, size, n / 2u, f);
        errno = ENOSPC;
        return half;
    }
    return __real_fwrite(p, size, n, f);
}

int __real_fflush(FILE *f);
int __wrap_fflush(FILE *f) {
    if (inject_now('f')) { errno = ENOSPC; return EOF; }
    return __real_fflush(f);
}

/* The sync itself is not performed: nothing in this process can observe durability (no
 * power is cut), and about 2,000 real syncs made the run take 35-45 s on an idle WSL host
 * and pass its 60 s limit on a loaded CI runner (2026-10-31). The descriptor is still
 * checked, so a sync of a closed or invalid one fails as the real call would. */
int __wrap_fsync(int fd) {
    if (inject_now('s')) { errno = EIO; return -1; }
    return fcntl(fd, F_GETFD) == -1 ? -1 : 0;
}

int __real_fclose(FILE *f);
int __wrap_fclose(FILE *f) {
    int result = __real_fclose(f);
    if (inject_now('c')) { errno = EIO; return EOF; }
    return result;
}

/* g_inject_effect: the injected rename or unlink takes effect and then reports EIO, as a
 * call interrupted after the file system acted does. */
static int g_inject_effect;
int __real_renameat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath);
int __wrap_renameat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath) {
    if (inject_now('r')) {
        if (g_inject_effect) (void)__real_renameat(olddirfd, oldpath, newdirfd, newpath);
        errno = EIO;
        return -1;
    }
    return __real_renameat(olddirfd, oldpath, newdirfd, newpath);
}

int __real_unlinkat(int dirfd, const char *path, int flags);
int __wrap_unlinkat(int dirfd, const char *path, int flags) {
    if (inject_now('u')) {
        if (g_inject_effect) (void)__real_unlinkat(dirfd, path, flags);
        errno = EIO;
        return -1;
    }
    return __real_unlinkat(dirfd, path, flags);
}

int __real_futimens(int fd, const struct timespec times[2]);
int __wrap_futimens(int fd, const struct timespec times[2]) {
    if (inject_now('t')) { errno = EPERM; return -1; }
    return __real_futimens(fd, times);
}
#endif

#if (defined(SR_CD_TEST_FAT) || defined(SFO_ALLOC_CASES)) && !defined(SR_HLE_THREAD_SELFTEST)
/* The FAT cases drive savedata.c's own fault seam (sd_fault) to stop a SAVE at each step; the
 * PARAM.SFO allocation cases drive its allocation ceiling (sr_savedata_test_alloc_limit). */
#define SR_HLE_THREAD_SELFTEST 1
#endif
#if defined(LOAD_LOOKUP_FAULT) && !defined(_WIN32)
/* Refuse all lookups of SLOT00, or just the first one, independent of the runner's uid. */
static int g_load_lookup_fault, g_load_lookup_once;
/* Refuse every open of the file with this name, as for one another program holds (#5893). */
static const char *g_load_file_fault;
int __real_openat(int dirfd, const char *path, int flags, ...);
int __wrap_openat(int dirfd, const char *path, int flags, ...) {
    if (g_load_file_fault && !(flags & O_DIRECTORY) && !strcmp(path, g_load_file_fault)) {
        errno = EACCES;
        return -1;
    }
    if ((g_load_lookup_fault || g_load_lookup_once) && (flags & O_DIRECTORY) &&
        !strcmp(path, "ULUS99999SLOT00")) {
        g_load_lookup_once = 0;
        errno = EACCES;
        return -1;
    }
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode_t mode = va_arg(ap, mode_t);
        va_end(ap);
        return __real_openat(dirfd, path, flags, mode);
    }
    return __real_openat(dirfd, path, flags);
}
#endif
#include "savedata.c"

/* No GE in this harness: the VRAM coherence hooks the guest accessors call are inert. */
volatile int g_sr_vram_read_pending;
void sr_ge_vram_read_prepare(uint32_t addr, uint32_t width) { (void)addr; (void)width; }
void sr_ge_vram_write_prepare(uint32_t addr, uint32_t width) { (void)addr; (void)width; }
void sr_ge_vram_write_commit(uint32_t addr, uint32_t width) { (void)addr; (void)width; }

#define PARAM 0x08800000u
#define DATA 0x08900000u
#define SIZE_INFO 0x08a00000u
#define SEC_ENTRIES 0x08a10000u
#define NORM_ENTRIES 0x08a11000u
#define LIST_NAMES 0x08a20000u
#define ARENA 0x0c000000u

static int g_fail;
#define CHECK(c, ...) do { if (!(c)) { g_fail++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static void set_guest_string(uint32_t addr, const char *s) {
    size_t n = strlen(s) + 1u;
    for (size_t i = 0; i < n; i++) sr_w8(addr + (uint32_t)i, (uint8_t)s[i]);
}

static void reset_guest(void) {
    memset(g_mem - 0x08000000u, 0, ARENA);
    g_oor = 0;
}

static void set_save_request(const char *root, uint32_t mode, const char *file) {
    setenv("SR_MEMSTICK", root, 1);
    reset_guest();
    sr_w32(PARAM + SDP_mode, mode);
    set_guest_string(PARAM + SDP_gameName, "ULUS99999");
    set_guest_string(PARAM + SDP_saveName, "SLOT00");
    set_guest_string(PARAM + SDP_fileName, file);
    sr_w32(PARAM + SDP_dataBuf, DATA);
}

static uint32_t run_save(const char *root, const char *file, const char *data) {
    size_t n = strlen(data);
    set_save_request(root, SD_SAVE, file);
    sr_w32(PARAM + SDP_dataSize, (uint32_t)n);
    for (size_t i = 0; i < n; i++) sr_w8(DATA + (uint32_t)i, (uint8_t)data[i]);
    return sr_savedata_execute(PARAM);
}

static uint32_t run_load(const char *root, const char *file, char *out, size_t cap) {
    set_save_request(root, SD_LOAD, file);
    sr_w32(PARAM + SDP_dataBufSize, (uint32_t)cap);
    uint32_t result = sr_savedata_execute(PARAM);
    uint32_t n = MEM_R32(PARAM + SDP_dataSize);
    if (out && cap > 0) {
        if (n >= cap) n = (uint32_t)cap - 1u;
        for (uint32_t i = 0; i < n; i++) out[i] = (char)MEM_R8(DATA + i);
        out[n] = '\0';
    }
    return result;
}

static int make_dir(const char *path) {
    return mkdir(path, 0700) == 0 || errno == EEXIST;
}

static int is_dir(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static int exists_no_follow(const char *path) {
    struct stat st;
    return lstat(path, &st) == 0;
}

/* Issue #1387: how many ".nakagawa-stage-<n>" temporaries a save directory holds. */
static int stage_files_in(const char *dir) {
    DIR *d = opendir(dir);
    int n = 0;
    if (!d) return -1;
    struct dirent *de;
    while ((de = readdir(d)) != NULL)
        if (!strncmp(de->d_name, ".nakagawa-stage-", 16)) n++;
    closedir(d);
    return n;
}

static int write_file(const char *path, const char *data) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return 0;
    size_t n = strlen(data);
    int ok = write(fd, data, n) == (ssize_t)n;
    close(fd);
    return ok;
}

static int read_file(const char *path, char *out, size_t cap) {
    int fd = open(path, O_RDONLY);
    if (fd < 0 || cap == 0) { if (fd >= 0) close(fd); return 0; }
    ssize_t n = read(fd, out, cap - 1u);
    close(fd);
    if (n < 0) return 0;
    out[n] = '\0';
    return 1;
}

static int make_savedata_tree(const char *root) {
    char p[512];
    if (!make_dir(root)) return 0;
    snprintf(p, sizeof(p), "%s/PSP", root); if (!make_dir(p)) return 0;
    snprintf(p, sizeof(p), "%s/PSP/SAVEDATA", root); if (!make_dir(p)) return 0;
    snprintf(p, sizeof(p), "%s/PSP/SAVEDATA/ULUS99999SLOT00", root);
    return make_dir(p);
}

typedef struct SwapFileCtx {
    char file[512], moved[512], target[512];
    int fired;
} SwapFileCtx;

static void swap_final_file(void *opaque) {
    SwapFileCtx *ctx = (SwapFileCtx *)opaque;
    ctx->fired = 1;
    (void)rename(ctx->file, ctx->moved);
    (void)symlink(ctx->target, ctx->file);
}

static void check_open_cases(const char *base) {
#if defined(SR_CD_BACKEND_POSIX_AT)
    char root[512], path[512], outside[512], target[512], inroot[512], inroot_link[512], fifo[512], content[64];
    char seed[512], seed_slot[600];

    /* Ordinary SAVE then LOAD: the production path still works. */
    snprintf(root, sizeof(root), "%s/normal", base);
    CHECK(run_save(root, "DATA.BIN", "GOOD") == 0, "ordinary SAVE must succeed");
    snprintf(path, sizeof(path), "%s/PSP/SAVEDATA/ULUS99999SLOT00/DATA.BIN", root);
    CHECK(read_file(path, content, sizeof(content)) && !strcmp(content, "GOOD"),
          "ordinary SAVE must remain in-root");
    memset(content, 0, sizeof(content));
    CHECK(run_load(root, "DATA.BIN", content, sizeof(content)) == 0 && !strcmp(content, "GOOD"),
          "ordinary LOAD must read the in-root file");

    /* Final symlink: the data file is a guest-named leaf and must not follow it. */
    snprintf(root, sizeof(root), "%s/final", base);
    snprintf(outside, sizeof(outside), "%s/final-outside", base);
    CHECK(make_savedata_tree(root) && make_dir(outside), "final-link fixture");
    /* A whole save first, so the save has its PARAM.SFO: a save without one is reported as
     * damaged before its data file is opened (pspautotests loadbroken), and the LOAD below
     * must reach the data file's open to prove that open does not follow the link. */
    CHECK(run_save(root, "SEED.BIN", "SEED") == 0, "final-link fixture SAVE writes PARAM.SFO");
    snprintf(target, sizeof(target), "%s/target.bin", outside);
    snprintf(path, sizeof(path), "%s/PSP/SAVEDATA/ULUS99999SLOT00/DATA.BIN", root);
    CHECK(write_file(target, "OUTSIDE") && symlink(target, path) == 0, "final-link setup");
    CHECK(run_save(root, "DATA.BIN", "ATTACK") != 0, "final symlink SAVE must fail closed");
    CHECK(read_file(target, content, sizeof(content)) && !strcmp(content, "OUTSIDE"),
          "final symlink SAVE must not modify outside target");
    memset(content, 0, sizeof(content));
    CHECK(run_load(root, "DATA.BIN", content, sizeof(content)) != 0 && !strcmp(content, ""),
          "final symlink LOAD must fail closed");

    /* An in-root final symlink is still a link object, not a direct regular
     * save member.  The explicit no-follow policy must reject it too. */
    snprintf(inroot, sizeof(inroot), "%s/PSP/SAVEDATA/ULUS99999SLOT00/inroot-target.bin", root);
    snprintf(inroot_link, sizeof(inroot_link), "%s/PSP/SAVEDATA/ULUS99999SLOT00/INROOT.LNK", root);
    CHECK(write_file(inroot, "INROOT") && symlink(inroot, inroot_link) == 0,
          "in-root-link setup");
    CHECK(run_save(root, "INROOT.LNK", "ATTACK") != 0,
          "in-root final symlink SAVE must fail closed");
    CHECK(read_file(inroot, content, sizeof(content)) && !strcmp(content, "INROOT"),
          "in-root final symlink SAVE must not modify its target");

    /* A directory is not a regular save member and must fail closed. */
    snprintf(path, sizeof(path), "%s/PSP/SAVEDATA/ULUS99999SLOT00/DIRECTORY", root);
    CHECK(make_dir(path), "directory setup");
    CHECK(run_save(root, "DIRECTORY", "ATTACK") != 0,
          "directory SAVE must fail closed");

    /* A special-file final member must not turn regular-file qualification
     * into a blocking FIFO open. */
    snprintf(fifo, sizeof(fifo), "%s/PSP/SAVEDATA/ULUS99999SLOT00/FIFO", root);
    CHECK(mkfifo(fifo, 0600) == 0, "FIFO setup");
    CHECK(run_save(root, "FIFO", "ATTACK") != 0,
          "special-file SAVE must fail closed without a reader");

    /* Intermediate symlink: preparation itself must not create below the link. */
    snprintf(root, sizeof(root), "%s/intermediate", base);
    snprintf(outside, sizeof(outside), "%s/intermediate-outside", base);
    snprintf(path, sizeof(path), "%s/PSP", root);
    CHECK(make_dir(root) && make_dir(path) && make_dir(outside), "intermediate fixture");
    snprintf(target, sizeof(target), "%s/SAVEDATA", outside);
    CHECK(make_dir(target), "intermediate target");
    snprintf(path, sizeof(path), "%s/PSP/SAVEDATA", root);
    CHECK(symlink(target, path) == 0, "intermediate-link setup");
    CHECK(run_save(root, "DATA.BIN", "ATTACK") != 0, "intermediate symlink SAVE must fail closed");
    snprintf(path, sizeof(path), "%s/ULUS99999SLOT00/DATA.BIN", target);
    CHECK(!exists_no_follow(path), "intermediate symlink SAVE must not create outside data");
    /* A whole save behind the link (made in its own tree, then moved there), so the LOAD below
     * would succeed if its directory walk followed the link. The contained directory check
     * refuses the link before PARAM.SFO or the data file is looked at; without the save behind
     * it, the check would pass whatever LOAD did. */
    snprintf(seed, sizeof(seed), "%s/intermediate-seed", base);
    CHECK(make_savedata_tree(seed) && run_save(seed, "DATA.BIN", "OUTSIDE") == 0,
          "intermediate-link seed SAVE");
    snprintf(seed_slot, sizeof(seed_slot), "%s/PSP/SAVEDATA/ULUS99999SLOT00", seed);
    snprintf(path, sizeof(path), "%s/ULUS99999SLOT00", target);
    CHECK(rename(seed_slot, path) == 0, "intermediate-link seed moved behind the link");
    memset(content, 0, sizeof(content));
    CHECK(run_load(root, "DATA.BIN", content, sizeof(content)) != 0 &&
              memcmp(content, "OUTSIDE", 7) != 0,
          "intermediate symlink LOAD must fail closed");

    /* An operator-configured root symlink remains valid: only below-root
     * guest-named components receive the no-follow policy. */
    snprintf(outside, sizeof(outside), "%s/root-target", base);
    snprintf(root, sizeof(root), "%s/root-alias", base);
    CHECK(make_savedata_tree(outside) && symlink(outside, root) == 0, "root-link setup");
    CHECK(run_save(root, "DATA.BIN", "ROOT") == 0, "configured root symlink must remain usable");
    snprintf(path, sizeof(path), "%s/PSP/SAVEDATA/ULUS99999SLOT00/DATA.BIN", outside);
    CHECK(read_file(path, content, sizeof(content)) && !strcmp(content, "ROOT"),
          "configured root symlink must bind to its target");

    /* POSIX host filenames retain their own policy; no Win32 trailing-dot rule
     * is imported into the descriptor seam. */
    sr_cd_root bound;
    CHECK(sr_cd_root_open(outside, &bound) == SR_CD_OK, "open root for POSIX-name case");
    FILE *stream = NULL;
    CHECK(sr_cd_open_file(&bound, "PSP/SAVEDATA/ULUS99999SLOT00", "ordinary. ",
                          SR_CD_FILE_WRITE_TRUNCATE, &stream) == SR_CD_OK && stream,
          "ordinary POSIX filename must be accepted");
    if (stream) { fputs("ODD", stream); fclose(stream); }
    stream = NULL;
    CHECK(sr_cd_open_file(&bound, "PSP/SAVEDATA/ULUS99999SLOT00", "ordinary. ",
                          SR_CD_FILE_READ, &stream) == SR_CD_OK && stream,
          "ordinary POSIX filename must remain readable");
    if (stream) {
        memset(content, 0, sizeof(content));
        fgets(content, sizeof(content), stream);
        CHECK(!strcmp(content, "ODD"), "ordinary POSIX filename content must round-trip");
        fclose(stream);
    }
    sr_cd_root_close(&bound);

    /* Symlinked parent directory: replacing the save slot directory (ULUS99999SLOT00)
     * with a symlink to an outside directory must fail closed on SAVE and leave
     * earlier valid saves intact once restored. */
    snprintf(root, sizeof(root), "%s/symparent", base);
    snprintf(outside, sizeof(outside), "%s/symparent-outside", base);
    CHECK(make_savedata_tree(root) && make_dir(outside), "symparent fixture");
    snprintf(path, sizeof(path), "%s/PSP/SAVEDATA/ULUS99999SLOT00/DATA.BIN", root);
    CHECK(run_save(root, "DATA.BIN", "VALID_PREVIOUS") == 0, "earlier valid save must succeed");
    CHECK(read_file(path, content, sizeof(content)) && !strcmp(content, "VALID_PREVIOUS"),
          "earlier valid save must be written in-root");

    char slot_dir[512], slot_bak[512], outside_file[512];
    snprintf(slot_dir, sizeof(slot_dir), "%s/PSP/SAVEDATA/ULUS99999SLOT00", root);
    snprintf(slot_bak, sizeof(slot_bak), "%s/PSP/SAVEDATA/ULUS99999SLOT00_BAK", root);
    snprintf(target, sizeof(target), "%s/target_slot", outside);
    CHECK(make_dir(target), "symparent target dir setup");
    snprintf(outside_file, sizeof(outside_file), "%s/DATA.BIN", target);
    CHECK(write_file(outside_file, "OUTSIDE_INITIAL"), "outside file setup");

    CHECK(rename(slot_dir, slot_bak) == 0, "backup valid slot dir");
    CHECK(symlink(target, slot_dir) == 0, "symlink slot dir to outside target");

    CHECK(run_save(root, "DATA.BIN", "ATTACK") != 0,
          "SAVE through symlinked parent directory must fail closed");
    CHECK(read_file(outside_file, content, sizeof(content)) && !strcmp(content, "OUTSIDE_INITIAL"),
          "symlinked parent SAVE must not modify outside target file");

    CHECK(unlink(slot_dir) == 0 && rename(slot_bak, slot_dir) == 0, "restore valid slot dir");
    memset(content, 0, sizeof(content));
    CHECK(run_load(root, "DATA.BIN", content, sizeof(content)) == 0 && !strcmp(content, "VALID_PREVIOUS"),
          "earlier valid save must remain intact");

    /* Reserved DOS device name: attempted save using a reserved name (NUL, CON)
     * must fail closed without modifying earlier valid saves. */
    snprintf(root, sizeof(root), "%s/reserved", base);
    CHECK(run_save(root, "DATA.BIN", "VALID_PREVIOUS") == 0, "reserved test initial save");
    CHECK(run_save(root, "NUL", "ATTACK") != 0, "reserved name NUL SAVE must fail closed");
    CHECK(run_save(root, "CON", "ATTACK") != 0, "reserved name CON SAVE must fail closed");
    memset(content, 0, sizeof(content));
    CHECK(run_load(root, "DATA.BIN", content, sizeof(content)) == 0 && !strcmp(content, "VALID_PREVIOUS"),
          "earlier valid save must remain intact after reserved name attempt");

#if defined(SR_CD_TEST_HOOKS)
    /* Deterministic replacement after validation: the hook swaps the final
     * name for an outside symlink immediately before openat(). */
    snprintf(root, sizeof(root), "%s/race", base);
    snprintf(outside, sizeof(outside), "%s/race-outside", base);
    CHECK(make_savedata_tree(root) && make_dir(outside), "race fixture");
    SwapFileCtx ctx;
    snprintf(ctx.file, sizeof(ctx.file), "%s/PSP/SAVEDATA/ULUS99999SLOT00/DATA.BIN", root);
    snprintf(ctx.moved, sizeof(ctx.moved), "%s/PSP/SAVEDATA/ULUS99999SLOT00/DATA.old", root);
    snprintf(ctx.target, sizeof(ctx.target), "%s/target.bin", outside);
    CHECK(write_file(ctx.file, "INSIDE") && write_file(ctx.target, "OUTSIDE"), "race file setup");
    CHECK(sr_cd_root_open(root, &bound) == SR_CD_OK, "open root for race case");
    sr_cd_test_hooks_clear();
    sr_cd_test_hook_set(SR_CD_HOOK_BEFORE_FILE_OPEN, swap_final_file, &ctx);
    stream = NULL;
    sr_cd_status race = sr_cd_open_file(&bound, "PSP/SAVEDATA/ULUS99999SLOT00", "DATA.BIN",
                                        SR_CD_FILE_READ, &stream);
    sr_cd_test_hooks_clear();
    CHECK(ctx.fired == 1 && race != SR_CD_OK && !stream,
          "replacement after validation must be rejected by the final open");
    CHECK(read_file(ctx.target, content, sizeof(content)) && !strcmp(content, "OUTSIDE"),
          "replacement race must not read outside target");
    sr_cd_root_close(&bound);
#endif
#else
    (void)base;
    printf("SKIP: POSIX savedata cases require the POSIX descriptor backend\n");
#endif
}

static void check_write_order_cases(const char *base) {
#if defined(SR_CD_BACKEND_POSIX_AT) && defined(ORDER_INSTRUMENTED)
    char root[512], path[512], content[64];
    snprintf(root, sizeof(root), "%s/order", base);
    CHECK(make_savedata_tree(root), "write-order fixture");
    snprintf(path, sizeof(path), "%s/PSP/SAVEDATA/ULUS99999SLOT00/DATA.BIN", root);

    /* Issue #1387: a SAVE never opens a published member for writing. Every file it creates
     * (each staged member and the journal) is created exclusively, without following a link
     * and without O_TRUNC, so nothing planted at a name is ever opened or truncated. */
    CHECK(write_file(path, "OLD-TRAILING-CONTENT"), "existing regular-file setup");
    order_reset();
    CHECK(run_save(root, "DATA.BIN", "NEW") == 0, "existing regular-file SAVE must succeed");
    CHECK(g_create_count >= 3 && g_create_unsafe == 0,
          "every file a SAVE creates is created with O_EXCL and O_NOFOLLOW, never O_TRUNC "
          "(%d creates, %d unsafe)", g_create_count, g_create_unsafe);
    CHECK(g_write_open_trunc == 0 && g_write_ftruncate_count == 0,
          "a SAVE neither truncates nor opens a file with O_TRUNC");
    CHECK(read_file(path, content, sizeof(content)) && !strcmp(content, "NEW"),
          "existing regular file must receive exact replacement bytes");

    /* Creation of a missing regular file remains successful. */
    char create_root[512], create_path[512];
    snprintf(create_root, sizeof(create_root), "%s/order-create", base);
    CHECK(run_save(create_root, "NEW.BIN", "CREATED") == 0,
          "missing regular file SAVE must create successfully");
    snprintf(create_path, sizeof(create_path),
             "%s/PSP/SAVEDATA/ULUS99999SLOT00/NEW.BIN", create_root);
    CHECK(read_file(create_path, content, sizeof(content)) && !strcmp(content, "CREATED"),
          "created regular file must contain exact bytes");

    /* The seam's truncating open (the sceIo route): an existing regular file is opened
     * without O_TRUNC and truncated only after the regular-file check. */
    sr_cd_root bound;
    FILE *stream = NULL;
    CHECK(sr_cd_root_open(root, &bound) == SR_CD_OK, "open root for the truncating-open cases");
    CHECK(write_file(path, "OLD-TRAILING-CONTENT"), "truncating-open setup");
    order_reset();
    CHECK(sr_cd_open_file(&bound, "PSP/SAVEDATA/ULUS99999SLOT00", "DATA.BIN",
                          SR_CD_FILE_WRITE_TRUNCATE, &stream) == SR_CD_OK && stream,
          "the truncating open of a regular file succeeds");
    if (stream) { fputs("NEW", stream); fclose(stream); stream = NULL; }
    CHECK(g_write_open_count == 1 && g_write_open_trunc == 0,
          "the truncating open must not request O_TRUNC");
    CHECK(g_write_ftruncate_count == 1 && g_write_bad_order == 0,
          "the truncating open must fstat before its post-validation ftruncate");
    CHECK(read_file(path, content, sizeof(content)) && !strcmp(content, "NEW"),
          "the truncated file must hold exactly the new bytes");

    /* If fstat reports a non-regular final object, no truncation may occur before the type
     * decision and the old contents must remain. */
    CHECK(write_file(path, "KEEP"), "non-regular validation setup");
    order_reset();
    g_force_nonregular = 1;
    CHECK(sr_cd_open_file(&bound, "PSP/SAVEDATA/ULUS99999SLOT00", "DATA.BIN",
                          SR_CD_FILE_WRITE_TRUNCATE, &stream) != SR_CD_OK && !stream,
          "forced non-regular final object must fail closed");
    CHECK(g_write_ftruncate_count == 0 && g_write_bad_order == 0,
          "non-regular final object must not be truncated");
    CHECK(read_file(path, content, sizeof(content)) && !strcmp(content, "KEEP"),
          "non-regular rejection must preserve the existing file");

    /* An fstat failure must close the acquired descriptor before reporting failure, and must
     * not reach the post-validation truncate. */
    order_reset();
    g_fail_fstat = 1;
    CHECK(sr_cd_open_file(&bound, "PSP/SAVEDATA/ULUS99999SLOT00", "DATA.BIN",
                          SR_CD_FILE_WRITE_TRUNCATE, &stream) != SR_CD_OK && !stream,
          "fstat failure must fail the open");
    CHECK(g_write_ftruncate_count == 0 && g_write_fd_close_count == 1,
          "fstat failure must close the descriptor without truncating");
    CHECK(read_file(path, content, sizeof(content)) && !strcmp(content, "KEEP"),
          "fstat failure must preserve the existing file");

    /* Ftruncate failure must close the descriptor and report failure; the injected failure
     * occurs before the real truncate, preserving data. */
    order_reset();
    g_fail_ftruncate = 1;
    CHECK(sr_cd_open_file(&bound, "PSP/SAVEDATA/ULUS99999SLOT00", "DATA.BIN",
                          SR_CD_FILE_WRITE_TRUNCATE, &stream) != SR_CD_OK && !stream,
          "ftruncate failure must fail the open");
    CHECK(g_write_ftruncate_count == 1 && g_write_bad_order == 0 &&
              g_write_fd_close_count == 1,
          "ftruncate failure must validate first and close the descriptor");
    CHECK(read_file(path, content, sizeof(content)) && !strcmp(content, "KEEP"),
          "ftruncate failure must not modify the existing file");

    /* fdopen failure occurs after the descriptor has been validated and truncated; the
     * untransferred descriptor still must be closed and the open must report failure. */
    order_reset();
    g_fail_fdopen = 1;
    CHECK(sr_cd_open_file(&bound, "PSP/SAVEDATA/ULUS99999SLOT00", "DATA.BIN",
                          SR_CD_FILE_WRITE_TRUNCATE, &stream) != SR_CD_OK && !stream,
          "fdopen failure must fail the open");
    CHECK(g_write_fd_close_count == 1, "fdopen failure must close the untransferred descriptor");
    order_reset();
    sr_cd_root_close(&bound);

    /* A SAVE whose staging write cannot be opened (fdopen fails on its exclusive create)
     * fails, keeps the previous save and leaves no temporary behind. */
    CHECK(write_file(path, "KEEP"), "staging-failure setup");
    order_reset();
    g_fail_fdopen_any = 1;
    CHECK(run_save(root, "DATA.BIN", "ATTACK") != 0, "a SAVE whose staging open fails must fail");
    g_fail_fdopen_any = 0;
    CHECK(read_file(path, content, sizeof(content)) && !strcmp(content, "KEEP"),
          "a failed SAVE must keep the previous save intact");
    char slot[512];
    snprintf(slot, sizeof(slot), "%s/PSP/SAVEDATA/ULUS99999SLOT00", root);
    CHECK(stage_files_in(slot) == 0, "a failed SAVE must not leave its temporary file behind");
#else
    (void)base;
    printf("SKIP: write-order instrumentation requires the POSIX descriptor backend\n");
#endif
}

/* Issue #1387: first save, overwrite, failed saves and oversized load over the
 * production entry point.  A SAVE stages every member in a temporary and only
 * then renames the temporaries over the members, the data file last; a load
 * whose data does not fit the guest buffer is refused instead of cut short. */
static uint32_t run_oversized_load(const char *root, uint32_t mode, uint32_t cap) {
    set_save_request(root, mode, "DATA.BIN");
    for (uint32_t i = 0; i < 16u; i++) sr_w8(DATA + i, 0xEE);
    sr_w32(PARAM + SDP_dataBufSize, cap);
    sr_w32(PARAM + SDP_dataSize, 0x1234u);
    return sr_savedata_execute(PARAM);
}

static int guest_data_untouched(void) {
    for (uint32_t i = 0; i < 16u; i++)
        if (MEM_R8(DATA + i) != 0xEE) return 0;
    return 1;
}

#define MSDATA 0x08a30000u
static int file_contains(const char *path, const char *needle) {
    char buf[8192];
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    ssize_t n = read(fd, buf, sizeof(buf));
    close(fd);
    size_t len = strlen(needle);
    for (ssize_t i = 0; n > 0 && (size_t)i + len <= (size_t)n; i++)
        if (!memcmp(buf + i, needle, len)) return 1;
    return 0;
}

static uint32_t sizes_used_kb(const char *root) {
    set_save_request(root, SD_SIZES, "");
    sr_w32(PARAM + SDP_msData, MSDATA);
    set_guest_string(MSDATA + 0, "ULUS99999");
    set_guest_string(MSDATA + 16, "SLOT00");
    (void)sr_savedata_execute(PARAM);
    return MEM_R32(MSDATA + 40);
}

static void check_atomic_cases(const char *base) {
#if defined(SR_CD_BACKEND_POSIX_AT)
    char root[512], slot[512], path[600], stale0[600], stale5[600], content[64];
    snprintf(root, sizeof(root), "%s/atomic", base);
    snprintf(slot, sizeof(slot), "%s/PSP/SAVEDATA/ULUS99999SLOT00", root);
    snprintf(path, sizeof(path), "%s/DATA.BIN", slot);
    snprintf(stale0, sizeof(stale0), "%s/.nakagawa-stage-0", slot);
    snprintf(stale5, sizeof(stale5), "%s/.nakagawa-stage-5", slot);

    /* First save and overwrite publish whole files and leave no temporary. */
    CHECK(run_save(root, "DATA.BIN", "FIRST-SAVE-LONG") == 0, "first SAVE must succeed");
    CHECK(read_file(path, content, sizeof(content)) && !strcmp(content, "FIRST-SAVE-LONG"),
          "first SAVE must publish its bytes");
    CHECK(run_save(root, "DATA.BIN", "SECOND") == 0, "overwrite SAVE must succeed");
    CHECK(read_file(path, content, sizeof(content)) && !strcmp(content, "SECOND"),
          "overwrite SAVE must replace the whole file");
    CHECK(stage_files_in(slot) == 0, "a completed SAVE must not leave a temporary file");

    /* Temporaries an interrupted run left behind are never reported and are
     * removed by the next SAVE, which publishes exactly its own bytes. */
    uint32_t used = sizes_used_kb(root);
    CHECK(write_file(stale0, "STALE-TEMPORARY-CONTENT") && write_file(stale5, "STALE"),
          "stale temporary setup");
    CHECK(sizes_used_kb(root) == used, "SIZES must not count stale temporaries (%u KB, then %u KB)",
          (unsigned)used, (unsigned)sizes_used_kb(root));
    CHECK(run_save(root, "DATA.BIN", "THIRD") == 0, "SAVE over stale temporaries must succeed");
    CHECK(read_file(path, content, sizeof(content)) && !strcmp(content, "THIRD"),
          "SAVE over a stale temporary must publish exactly its own bytes");
    CHECK(stage_files_in(slot) == 0, "the stale temporaries must be removed");

    /* A temporary that cannot be created (a directory planted at the name the
     * PARAM.SFO stage uses) fails the SAVE after the data file was staged; the
     * staged data is discarded and the published save is untouched. */
    char planted[600];
    snprintf(planted, sizeof(planted), "%s/.nakagawa-stage-1", slot);
    CHECK(make_dir(planted), "planted temporary directory setup");
    CHECK(run_save(root, "DATA.BIN", "ATTACK") != 0,
          "a SAVE whose PARAM.SFO cannot be staged must fail");
    CHECK(read_file(path, content, sizeof(content)) && !strcmp(content, "THIRD"),
          "a SAVE that failed while staging must keep the previous data file");
    CHECK(stage_files_in(slot) == 1, "only the planted directory may remain");
    CHECK(rmdir(planted) == 0 && run_save(root, "DATA.BIN", "THIRD") == 0,
          "the SAVE succeeds once the name is free");

    /* A data file named like a member the SAVE writes itself (PARAM.SFO, in any case) would
     * be replaced by that member in the same SAVE: the game's bytes would be lost while the
     * SAVE reported success. It is refused with SAVE_PARAM and nothing changes. */
    char sfo[600];
    snprintf(sfo, sizeof(sfo), "%s/PARAM.SFO", slot);
    CHECK(run_save(root, "PARAM.SFO", "DATA-NAMED-LIKE-THE-SFO") == 0x80110388u,
          "a data file named PARAM.SFO must be refused with SAVE_PARAM");
    CHECK(run_save(root, "param.sfo", "DATA-NAMED-LIKE-THE-SFO") == 0x80110388u,
          "a data file named param.sfo must be refused with SAVE_PARAM");
    CHECK(file_contains(sfo, "PSF") && !file_contains(sfo, "DATA-NAMED-LIKE-THE-SFO"),
          "the refused SAVE must leave PARAM.SFO as it was");
    CHECK(stage_files_in(slot) == 0, "a refused SAVE must not leave a temporary");

    /* A buffer that fits exactly still loads. */
    memset(content, 0, sizeof(content));
    CHECK(run_load(root, "DATA.BIN", content, 6) == 0 && MEM_R32(PARAM + SDP_dataSize) == 5u,
          "a LOAD whose buffer holds the whole file must succeed");

    /* Oversized data: LOAD and READDATA both report LOAD_DATA_BROKEN, as
     * PPSSPP does, write no guest data bytes and report no data size. */
    uint32_t result = run_oversized_load(root, SD_LOAD, 4u);
    CHECK(result == 0x80110306u, "oversized LOAD must report 0x80110306, got 0x%08x",
          (unsigned)result);
    CHECK(guest_data_untouched(), "oversized LOAD must not write a truncated prefix");
    CHECK(MEM_R32(PARAM + SDP_dataSize) == 0u, "oversized LOAD must report no data size");
    result = run_oversized_load(root, SD_READDATA, 4u);
    CHECK(result == 0x80110306u, "oversized READDATA must report 0x80110306, got 0x%08x",
          (unsigned)result);
    CHECK(guest_data_untouched(), "oversized READDATA must not write a truncated prefix");
    CHECK(MEM_R32(PARAM + SDP_dataSize) == 0u, "oversized READDATA must report no data size");
    CHECK(read_file(path, content, sizeof(content)) && !strcmp(content, "THIRD"),
          "an oversized LOAD must leave the save untouched");
#else
    (void)base;
    printf("SKIP: atomic savedata cases require the POSIX descriptor backend\n");
#endif
}

/* #1296: a SAVE is one HLE call that makes about one durable host write per member and per
 * journal step, so a thread that came due during it waited for the whole SAVE. It now runs
 * between those writes, before the SAVE publishes. While the SAVE is parked, that thread
 * cannot reach the SAVE's lock or directory, a stop waits for it, and ending the saving
 * thread releases what the SAVE held. */
#if defined(SR_CD_BACKEND_POSIX_AT)
static char g_pp_path[600];
static int pp_published(void) {   /* 1 when the data file already holds the second SAVE's bytes */
    char content[64];
    return read_file(g_pp_path, content, sizeof(content)) && !strcmp(content, "SECOND-SAVE");
}
#endif

#if defined(SR_CD_BACKEND_POSIX_AT)
/* What a SAVE over an encrypted save holds while it is parked (#2577). */
static void pp_holds_encrypted_save(void) {
    s_sd_crypt.mode = 5;
    s_sd_crypt.file = (uint8_t *)calloc(1, 16);
    memset(s_sd_crypt.key, 0x5a, sizeof(s_sd_crypt.key));
}
#endif

static void check_preempt_cases(const char *base) {
#if defined(SR_CD_BACKEND_POSIX_AT)
    char root[512];
    snprintf(root, sizeof(root), "%s/preempt", base);
    snprintf(g_pp_path, sizeof(g_pp_path), "%s/PSP/SAVEDATA/ULUS99999SLOT00/DATA.BIN", root);
    g_pp_uid = 0x101u;   /* the saving thread; 0x102 is another one */
    CHECK(run_save(root, "DATA.BIN", "FIRST-SAVE") == 0, "the first SAVE must succeed");
    CHECK(g_pp_calls == 0, "with no thread due a SAVE hands the CPU to nobody (%d)", g_pp_calls);

    /* A stronger thread is due as the SAVE begins: it runs inside the call, before the data
     * file is published, not once the whole SAVE has returned. */
    g_pp_probe = pp_published;
    atomic_store_explicit(&sr_preempt_due, 1, memory_order_relaxed);
    CHECK(run_save(root, "DATA.BIN", "SECOND-SAVE") == 0, "a SAVE with a thread due must succeed");
    CHECK(g_pp_calls == 1, "the due thread must run once inside the SAVE, ran %d times", g_pp_calls);
    CHECK(g_pp_first_probe == 0, "the due thread must run before the SAVE publishes its data file");
    CHECK(pp_published(), "the SAVE must still publish its bytes");

    /* A thread due again after every step: one point before each member's staging write, one
     * before the journal, one before each member is published (2 members: data, PARAM.SFO), one
     * before the commit and one before the cleanup. */
    g_pp_calls = 0;
    g_pp_probe = NULL;
    g_pp_rearm = 1;
    atomic_store_explicit(&sr_preempt_due, 1, memory_order_relaxed);
    CHECK(run_save(root, "DATA.BIN", "THIRD-SAVE") == 0, "a SAVE with a thread always due must succeed");
    g_pp_rearm = 0;
    atomic_store_explicit(&sr_preempt_due, 0, memory_order_relaxed);
    CHECK(g_pp_calls == 7, "a two-member SAVE must hand the CPU over at 7 points, did at %d", g_pp_calls);

    /* The thread that runs inside the SAVE starts another savedata operation: it is refused,
     * and the parked SAVE still publishes its own bytes. */
    g_pp_calls = 0;
    g_pp_act = PP_REENTER;
    g_pp_act_at = 1;
    g_pp_reenter_result = 0;
    atomic_store_explicit(&sr_preempt_due, 1, memory_order_relaxed);
    CHECK(run_save(root, "DATA.BIN", "FOURTH-SAVE") == 0, "the parked SAVE must still succeed");
    CHECK(g_pp_reenter_result == ERR_SAVE_ACCESS_ERROR_UNMEASURED,
          "a savedata call while a SAVE is parked must be refused (0x%08x)", g_pp_reenter_result);
    {
        char content[64];
        CHECK(read_file(g_pp_path, content, sizeof(content)) && !strcmp(content, "FOURTH-SAVE"),
              "the parked SAVE must publish its bytes after the refusal");
    }

    /* Only the owner's parked SAVE is released. The owner's end reported while its operation
     * runs (the stop check, before the SAVE parks) and another thread's end while it is parked
     * leave it in flight: a savedata call is still refused, and the SAVE publishes. Point 3, so
     * a release that wrongly frees the SAVE's state shows as these checks failing, not as a
     * double free of the PARAM.SFO bytes. */
    g_pp_calls = 0;
    g_pp_act = PP_END_OTHER;
    g_pp_act_at = 3;   /* before the journal: the PARAM.SFO bytes are already freed */
    g_pp_reenter_result = 0;
    g_pp_release_result = 0xdeadbeefu;
    g_pp_running_release = 0xdeadbeefu;
    sr_sched_stop_requested = pp_owner_ends_while_running;
    g_pp_rearm = 1;
    atomic_store_explicit(&sr_preempt_due, 1, memory_order_relaxed);
    CHECK(run_save(root, "DATA.BIN", "FOURTH-SAVE-B") == 0, "a SAVE whose owner was named while running must succeed");
    g_pp_rearm = 0;
    atomic_store_explicit(&sr_preempt_due, 0, memory_order_relaxed);
    sr_sched_stop_requested = NULL;
    g_pp_act = PP_NONE;
    CHECK(g_pp_running_release == 0u,
          "the owner's end while its SAVE runs, not parked, must release nothing (0x%08x)", g_pp_running_release);
    CHECK(g_pp_release_result == 0u,
          "another thread's end must not release the parked SAVE (0x%08x)", g_pp_release_result);
    CHECK(g_pp_reenter_result == ERR_SAVE_ACCESS_ERROR_UNMEASURED,
          "after another thread's end a savedata call must still be refused (0x%08x)", g_pp_reenter_result);
    {
        char content[64];
        CHECK(read_file(g_pp_path, content, sizeof(content)) && !strcmp(content, "FOURTH-SAVE-B"),
              "the SAVE must publish its bytes after another thread's end");
    }
    fflush(stdout);

    /* A stop that comes while the SAVE is parked waits for it, within its window; with the stop
     * already due, the SAVE keeps the CPU to the end. */
    g_pp_calls = 0;
    g_pp_act = PP_STOP_WINDOW;
    g_pp_act_at = 1;
    atomic_store_explicit(&sr_preempt_due, 1, memory_order_relaxed);
    CHECK(sr_savedata_stop_deferred(0) == 0, "no SAVE is parked, so a stop must not wait");
    CHECK(run_save(root, "DATA.BIN", "FIFTH-SAVE") == 0, "a SAVE parked under a stop must succeed");
    CHECK(g_pp_deferred[0] == 1 && g_pp_deferred[1] == 1 && g_pp_deferred[2] == 0,
          "a stop must wait for a parked SAVE for 5 s of guest time (%d %d %d)",
          g_pp_deferred[0], g_pp_deferred[1], g_pp_deferred[2]);
    CHECK(sr_savedata_stop_deferred(7000000u) == 0, "a finished SAVE must not hold a stop");
    g_pp_calls = 0;
    g_pp_act = PP_NONE;
    sr_sched_stop_requested = pp_stopping;
    atomic_store_explicit(&sr_preempt_due, 1, memory_order_relaxed);
    CHECK(run_save(root, "DATA.BIN", "SIXTH-SAVE") == 0, "a SAVE under a due stop must succeed");
    CHECK(g_pp_calls == 0, "a SAVE must not hand the CPU over once a stop is due, did at %d", g_pp_calls);
    sr_sched_stop_requested = NULL;
    atomic_store_explicit(&sr_preempt_due, 0, memory_order_relaxed);

    /* The saving thread ends while parked after its journal is written (point 4: before the
     * first publish). Its lock is released, the next call rolls the SAVE back from the
     * journal, and a new SAVE succeeds. */
    g_pp_calls = 0;
    g_pp_act = PP_END_THREAD;
    g_pp_act_at = 4;
    g_pp_before_end = pp_holds_encrypted_save;
    g_pp_rearm = 1;
    atomic_store_explicit(&sr_preempt_due, 1, memory_order_relaxed);
    if (!setjmp(g_pp_end)) {
        (void)run_save(root, "DATA.BIN", "ENDED-SAVE");
        CHECK(0, "the SAVE must have been abandoned at its fourth point");
    }
    g_pp_rearm = 0;
    g_pp_act = PP_NONE;
    atomic_store_explicit(&sr_preempt_due, 0, memory_order_relaxed);
    CHECK(g_pp_release_result == ERR_SAVE_ACCESS_ERROR_UNMEASURED,
          "releasing the ended thread's SAVE must report its access error (0x%08x)", g_pp_release_result);
    CHECK(!s_sd_crypt.mode && !s_sd_crypt.file && !s_sd_crypt.key[0],
          "the ended thread's SAVE must leave no encrypted save open, and no key");
    {
        char sdroot[600];
        snprintf(sdroot, sizeof(sdroot), "%s/PSP/SAVEDATA", root);
        const int fd = open(sdroot, O_RDONLY | O_DIRECTORY);
        CHECK(fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) == 0,
              "the ended thread's SAVE must not keep the save data locked");
        if (fd >= 0) close(fd);
        char loaded[64];
        CHECK(run_load(root, "DATA.BIN", loaded, sizeof(loaded)) == 0 && !strcmp(loaded, "SIXTH-SAVE"),
              "the next call must roll the ended SAVE back (loaded '%s')", loaded);
        CHECK(run_save(root, "DATA.BIN", "SEVENTH-SAVE") == 0 && run_load(root, "DATA.BIN", loaded, sizeof(loaded)) == 0 &&
              !strcmp(loaded, "SEVENTH-SAVE"), "a SAVE after the ended one must succeed");
    }
#else
    (void)base;
    printf("SKIP: preemption savedata cases require the POSIX descriptor backend\n");
#endif
}

#if defined(INJECT_INSTRUMENTED)
#define BLOBS 0x08b00000u
#define SAVE_MEMBERS 6
/* The five members a full SAVE stages besides PARAM.SFO, and the
 * PspUtilitySavedataFileData block each blob comes from (0: the data file). */
static const char *const k_member[SAVE_MEMBERS - 1] = {
    "DATA.BIN", "ICON0.PNG", "ICON1.PMF", "PIC1.PNG", "SND0.AT3"
};
static const uint32_t k_member_fd[SAVE_MEMBERS - 1] = {
    0, SDP_icon0, SDP_icon1, SDP_pic1, SDP_snd0
};

/* A SAVE of all six members.  Member i holds "<tag>-<name>"; PARAM.SFO
 * carries <tag> as its SAVEDATA_TITLE. */
static uint32_t run_full_save(const char *root, const char *tag) {
    char text[64];
    set_save_request(root, SD_SAVE, "DATA.BIN");
    set_guest_string(PARAM + SDP_sfoSaveTitle, tag);
    for (int i = 0; i < SAVE_MEMBERS - 1; i++) {
        int n = snprintf(text, sizeof(text), "%s-%s", tag, k_member[i]);
        uint32_t addr = i == 0 ? DATA : BLOBS + (uint32_t)i * 0x100u;
        for (int j = 0; j < n; j++) sr_w8(addr + (uint32_t)j, (uint8_t)text[j]);
        if (i == 0) {
            sr_w32(PARAM + SDP_dataSize, (uint32_t)n);
        } else {
            sr_w32(PARAM + k_member_fd[i] + 0, addr);
            sr_w32(PARAM + k_member_fd[i] + 4, 0x100u);
            sr_w32(PARAM + k_member_fd[i] + 8, (uint32_t)n);
        }
    }
    return sr_savedata_execute(PARAM);
}

/* Member i (0-4 as k_member, 5 = PARAM.SFO): 1 = whole old version (tag
 * OLDSAVE), 2 = whole new version (tag NEWSAVE), 0 = torn or missing. */
static int member_state(const char *slot, int i) {
    char path[600], content[64], expect[64];
    if (i == SAVE_MEMBERS - 1) {
        snprintf(path, sizeof(path), "%s/PARAM.SFO", slot);
        return file_contains(path, "OLDSAVE") ? 1 : file_contains(path, "NEWSAVE") ? 2 : 0;
    }
    snprintf(path, sizeof(path), "%s/%s", slot, k_member[i]);
    if (!read_file(path, content, sizeof(content))) return 0;
    snprintf(expect, sizeof(expect), "OLDSAVE-%s", k_member[i]);
    if (!strcmp(content, expect)) return 1;
    snprintf(expect, sizeof(expect), "NEWSAVE-%s", k_member[i]);
    return !strcmp(content, expect) ? 2 : 0;
}
#endif

/* Bookkeeping files still under a live name: stage, prev, journal or commit. */
static int live_bookkeeping_in(const char *dir) {
    DIR *d = opendir(dir);
    int n = 0;
    if (!d) return -1;
    struct dirent *de;
    while ((de = readdir(d)) != NULL)
        if (!strncmp(de->d_name, ".nakagawa-stage-", 16) || !strncmp(de->d_name, ".nakagawa-prev-", 15) ||
            !strcmp(de->d_name, ".nakagawa-journal") || !strcmp(de->d_name, ".nakagawa-commit"))
            n++;
    closedir(d);
    return n;
}

/* Issue #1387 failure injection: every host operation of a six-member SAVE over a complete
 * previous save is failed in turn, once plainly and once taking effect before it reports the
 * failure. The next operation (a LOAD) settles the directory; then the save is whole: the
 * previous one when the SAVE reported failure, the new one when it reported success, never a
 * mix, and no bookkeeping file is left under a live name. */
static void check_inject_cases(const char *base) {
#if defined(SR_CD_BACKEND_POSIX_AT) && defined(INJECT_INSTRUMENTED)
    char root[512], slot[512];
    snprintf(root, sizeof(root), "%s/inject", base);
    snprintf(slot, sizeof(slot), "%s/PSP/SAVEDATA/ULUS99999SLOT00", root);
    g_inject_at = 0;
    g_inject_ops = 0;
    CHECK(run_full_save(root, "OLDSAVE") == 0, "the previous SAVE must succeed");
    g_inject_ops = 0;
    CHECK(run_full_save(root, "NEWSAVE") == 0, "an uninjected SAVE over it must succeed");
    int total = g_inject_ops;
    /* Six staged members and the journal (create, write, flush, sync, close each), a directory
     * sync, twelve renames, a sync, the commit rename and a sync, then the cleanup. */
    CHECK(total >= 7 * 5 + 1 + 12 + 1 + 1 + 1,
          "a six-member SAVE must perform at least 51 injectable operations, got %d", total);
    g_inject_ops = 0;
    CHECK(run_full_save(root, "OLDSAVE") == 0, "the previous save is restored");
    for (int effect = 0; effect < 2; effect++) {
        for (int k = 1; k <= total; k++) {
            g_inject_ops = 0;
            g_inject_kind = 0;
            g_inject_effect = effect;
            g_inject_at = k;
            uint32_t r = run_full_save(root, "NEWSAVE");
            g_inject_at = 0;
            g_inject_effect = 0;
            char kind = g_inject_kind ? g_inject_kind : '?';
            CHECK(g_inject_kind != 0, "operation %d must be reached", k);
            CHECK(r == 0 || r == 0x80110385u || r == 0x80110383u,
                  "failure %d (%c%s) must succeed or fail with ACCESS_ERROR/NOSPACE, got 0x%08x",
                  k, kind, effect ? ", effective" : "", (unsigned)r);
            char content[64];
            uint32_t loaded = run_load(root, "DATA.BIN", content, sizeof(content));
            CHECK(loaded == 0, "failure %d (%c): the next LOAD must settle the directory (0x%08x)",
                  k, kind, (unsigned)loaded);
            for (int i = 0; i < SAVE_MEMBERS; i++)
                CHECK(member_state(slot, i) == (r == 0 ? 2 : 1),
                      "failure %d (%c%s, result 0x%08x) must leave member %d of the %s save whole",
                      k, kind, effect ? ", effective" : "", (unsigned)r, i, r == 0 ? "new" : "previous");
            CHECK(live_bookkeeping_in(slot) == 0, "failure %d (%c) must leave no live bookkeeping file",
                  k, kind);
            g_inject_ops = 0;
            CHECK(run_full_save(root, "OLDSAVE") == 0, "restoring the previous save after %d", k);
        }
    }
    CHECK(run_full_save(root, "NEWSAVE") == 0, "an uninjected SAVE must succeed");
    for (int i = 0; i < SAVE_MEMBERS; i++)
        CHECK(member_state(slot, i) == 2, "an uninjected SAVE must publish member %d", i);
    CHECK(stage_files_in(slot) == 0 && live_bookkeeping_in(slot) == 0,
          "an uninjected SAVE must leave no temporary");
#else
    (void)base;
    printf("SKIP: failure injection requires the instrumented POSIX descriptor backend\n");
#endif
}

static void set_size_entry(uint32_t base, uint32_t index, uint64_t size) {
    uint32_t entry = base + index * SAVEDATA_SIZE_ENTRY_BYTES;
    sr_w32(entry + 0, (uint32_t)size);
    sr_w32(entry + 4, (uint32_t)(size >> 32));
}

static uint32_t run_getsize(uint32_t si, uint32_t n_sec, uint32_t n_norm,
                            uint32_t p_sec, uint32_t p_norm) {
    sr_w32(PARAM + SDP_mode, SD_GETSIZE);
    sr_w32(PARAM + SDP_sizeInfo, si);
    if (si != 0x0bffffd0u) {
        sr_w32(si + 0, n_sec);
        sr_w32(si + 4, n_norm);
        sr_w32(si + 8, p_sec);
        sr_w32(si + 12, p_norm);
    }
    return sr_savedata_execute(PARAM);
}

/* GETSIZE reports RW_NO_DATA beside its figures when the save is missing, so a request the
 * bounds checks must refuse is one that returned neither success nor that. */
#define GETSIZE_NO_DATA 0x80110327u
static int getsize_refused(uint32_t result) {
    return result != 0 && result != GETSIZE_NO_DATA;
}

static void check_getsize_cases(void) {
    uint32_t result;

    /* G1: a normal zero-count request remains a no-op calculation. No save exists here, so it
     * reports RW_NO_DATA beside the figures. */
    reset_guest();
    result = run_getsize(SIZE_INFO, 0, 0, 0, 0);
    CHECK(result == GETSIZE_NO_DATA && MEM_R32(SIZE_INFO + 36) == 0 && MEM_R32(SIZE_INFO + 48) == 0,
          "normal zero-count GETSIZE needs nothing more (neededKB and overwriteKB stay 0)");

    /* G1: normal small request and the existing cluster model. */
    reset_guest();
    set_size_entry(SEC_ENTRIES, 0, 0x400);
    set_size_entry(NORM_ENTRIES, 0, 0x100);
    result = run_getsize(SIZE_INFO, 1, 1, SEC_ENTRIES, NORM_ENTRIES);
    CHECK(result == GETSIZE_NO_DATA, "normal GETSIZE must complete its calculation");
    CHECK(MEM_R32(SIZE_INFO + 16) == CLUSTER && MEM_R32(SIZE_INFO + 36) == 0,
          "normal GETSIZE that fits reports 32 KiB sectors and no shortfall");

    /* G2: both arrays at the maintained 99-entry ceiling. */
    reset_guest();
    for (uint32_t i = 0; i < SAVEDATA_MAX_FILE_ENTRIES; i++) {
        set_size_entry(SEC_ENTRIES, i, 1);
        set_size_entry(NORM_ENTRIES, i, 1);
    }
    result = run_getsize(SIZE_INFO, SAVEDATA_MAX_FILE_ENTRIES,
                         SAVEDATA_MAX_FILE_ENTRIES, SEC_ENTRIES, NORM_ENTRIES);
    CHECK(result == GETSIZE_NO_DATA && g_oor == 0, "largest legitimate GETSIZE must complete without OOR");

    /* G3/G4/G5: one-past, huge unsigned, and negative signed counts reject
     * before any entry is read or output is changed. */
    reset_guest();
    sr_w32(PARAM + SDP_mode, SD_GETSIZE);
    sr_w32(PARAM + SDP_sizeInfo, SIZE_INFO);
    sr_w32(SIZE_INFO + 0, SAVEDATA_MAX_FILE_ENTRIES + 1u);
    sr_w32(SIZE_INFO + 8, SEC_ENTRIES);
    sr_w32(SIZE_INFO + 16, 0xdeadbeefu);
    result = sr_savedata_execute(PARAM);
    CHECK(getsize_refused(result) && MEM_R32(SIZE_INFO + 16) == 0xdeadbeefu && g_oor == 0,
          "one-past GETSIZE count must fail before output");

    reset_guest();
    result = run_getsize(SIZE_INFO, UINT32_MAX, 0, SEC_ENTRIES, 0);
    CHECK(getsize_refused(result) && g_oor == 0, "huge unsigned GETSIZE count must fail pre-loop");
    reset_guest();
    result = run_getsize(SIZE_INFO, 0, UINT32_MAX, 0, NORM_ENTRIES);
    CHECK(getsize_refused(result) && g_oor == 0, "negative signed GETSIZE count must fail pre-loop");

    /* G6: 2^29 * 24 overflows uint32_t, even though the raw count is positive. */
    reset_guest();
    result = run_getsize(SIZE_INFO, 0x20000000u, 0, SEC_ENTRIES, 0);
    CHECK(getsize_refused(result) && g_oor == 0, "count-times-entry overflow must fail pre-loop");

    /* G7: a count with no readable entry span must not be iterated. */
    reset_guest();
    result = run_getsize(SIZE_INFO, 1, 0, 0x0bfffff0u, 0);
    CHECK(getsize_refused(result) && g_oor == 0, "too-small entry span must fail pre-loop");

    /* G8: the nested output object itself is a 60-byte read/write span. */
    reset_guest();
    result = run_getsize(0x0bffffd0u, 0, 0, 0, 0);
    CHECK(getsize_refused(result) && g_oor == 0, "too-small output span must fail before scalar writes");

    /* Checked rounding/accumulation also refuses a forged u64 size. */
    reset_guest();
    set_size_entry(SEC_ENTRIES, 0, UINT64_MAX);
    result = run_getsize(SIZE_INFO, 1, 0, SEC_ENTRIES, 0);
    CHECK(getsize_refused(result) && g_oor == 0, "u64 size rounding overflow must fail closed");

    /* Existing null-sizeInfo compatibility remains success/no-op. */
    reset_guest();
    result = run_getsize(0, 0, 0, 0, 0);
    CHECK(result == 0 && g_oor == 0, "null sizeInfo must remain a no-op");
}

/* The Memory Stick root as the documented default spells it ("memstick/"), and a DELETE or
 * ERASE the host refuses part way. */
static uint32_t run_mode(const char *root, uint32_t mode, const char *file) {
    set_save_request(root, mode, file);
    return sr_savedata_execute(PARAM);
}

static void check_edge_cases(const char *base) {
#if defined(SR_CD_BACKEND_POSIX_AT)
    char root[512], slot[600], sub[700], data[700], content[64];

    /* A root with a trailing separator: the save directory joins without a second one, and
     * every operation still finds it under the root. */
    snprintf(root, sizeof(root), "%s/trailing/", base);
    CHECK(run_save(root, "DATA.BIN", "TRAILING") == 0,
          "a SAVE under a root that ends in '/' must succeed");
    snprintf(data, sizeof(data), "%sPSP/SAVEDATA/ULUS99999SLOT00/DATA.BIN", root);
    CHECK(read_file(data, content, sizeof(content)) && !strcmp(content, "TRAILING"),
          "the SAVE under a root that ends in '/' must publish its bytes");
    memset(content, 0, sizeof(content));
    CHECK(run_load(root, "DATA.BIN", content, sizeof(content)) == 0 && !strcmp(content, "TRAILING"),
          "a LOAD under a root that ends in '/' must read the save back");

    /* A DELETE the host cannot finish (a folder inside the save directory) leaves the save on
     * disk: an access error, never "no save data". DELETEDATA reports its family's code. */
    snprintf(root, sizeof(root), "%s/delete", base);
    snprintf(slot, sizeof(slot), "%s/PSP/SAVEDATA/ULUS99999SLOT00", root);
    snprintf(sub, sizeof(sub), "%s/SUBDIR", slot);
    CHECK(run_save(root, "DATA.BIN", "KEEP") == 0 && make_dir(sub), "DELETE fixture");
    uint32_t result = run_mode(root, SD_DELETE, "DATA.BIN");
    CHECK(result == 0x80110345u, "a DELETE the host cannot finish is DELETE_ACCESS_ERROR, got 0x%08x",
          (unsigned)result);
    result = run_mode(root, SD_DELETEDATA, "DATA.BIN");
    CHECK(result == 0x80110321u, "a DELETEDATA the host cannot finish is RW_NO_MEMSTICK, got 0x%08x",
          (unsigned)result);
    CHECK(is_dir(slot), "the save directory a failed DELETE leaves is still there");

    /* An ERASE whose file the host refuses to remove keeps it: an access error, never "no
     * save data". The refusal is a read-only save directory, which root writes anyway: skipped.
     * The DELETE case above needs no guard: unlinkat refuses its folder, and AT_REMOVEDIR the
     * non-empty save directory, whatever the uid. */
    if (geteuid() != 0) {
        snprintf(root, sizeof(root), "%s/erase", base);
        snprintf(slot, sizeof(slot), "%s/PSP/SAVEDATA/ULUS99999SLOT00", root);
        snprintf(data, sizeof(data), "%s/DATA.BIN", slot);
        CHECK(run_save(root, "DATA.BIN", "KEEP") == 0 && chmod(slot, 0500) == 0, "ERASE fixture");
        result = run_mode(root, SD_ERASE, "DATA.BIN");
        CHECK(chmod(slot, 0700) == 0, "ERASE fixture cleanup");
        CHECK(result == 0x80110321u, "an ERASE the host refuses is RW_NO_MEMSTICK, got 0x%08x",
              (unsigned)result);
        CHECK(read_file(data, content, sizeof(content)) && !strcmp(content, "KEEP"),
              "the file a refused ERASE names is kept");
    } else {
        printf("SKIP: read-only-directory ERASE fixture does not apply to root\n");
    }
#else
    (void)base;
    printf("SKIP: savedata edge cases require the POSIX descriptor backend\n");
#endif
}

/* A save appears while the in-window list is open. The person chose an empty
 * row and never confirmed replacing that save, even if the recheck fails. */
static void check_listsave_recheck(const char *root) {
#if defined(LOAD_LOOKUP_FAULT) && defined(SR_CD_BACKEND_POSIX_AT)
    char slot[600], held[600];
    snprintf(slot, sizeof(slot), "%s/PSP/SAVEDATA/ULUS99999SLOT00", root);
    snprintf(held, sizeof(held), "%s/held", root);
    unsetenv("SR_SAVEDATA_LIST_SELECT");
    CHECK(run_save(root, "DATA.BIN", "ORIGINAL") == 0, "create the intervening save");
    CHECK(rename(slot, held) == 0, "leave SLOT00 empty until the list opens");
    set_save_request(root, SD_SAVE, "DATA.BIN");
    set_guest_string(PARAM + SDP_saveName, "SLOT01");
    sr_w32(PARAM + SDP_dataSize, sizeof("SECOND") - 1u);
    set_guest_string(DATA, "SECOND");
    CHECK(sr_savedata_execute(PARAM) == 0, "save the other row SLOT01");

    set_save_request(root, SD_LISTSAVE, "DATA.BIN");
    sr_w32(PARAM + SDP_dataSize, sizeof("NEWDATA") - 1u);
    set_guest_string(DATA, "NEWDATA");
    sr_w32(PARAM + SDP_saveNameList, LIST_NAMES);
    set_guest_string(LIST_NAMES, "SLOT00");
    set_guest_string(LIST_NAMES + SAVEDATA_LIST_ENTRY, "SLOT01");
    SaveListEntry rows[2];
    uint32_t mode = 0;
    int focus = -1;
    /* A reserved member stops SAVE before its own directory lookup. Only
     * the list confirmation can consume this first fault. */
    set_guest_string(PARAM + SDP_fileName, "PARAM.SFO");
    CHECK(sr_savedata_list_rows(PARAM, 0x600u, &mode, rows, 2, &focus) == 2 &&
              !rows[0].exists, "open the empty row for the confirmation check");
    g_load_lookup_once = 1;
    CHECK(sr_savedata_execute_list_choice(PARAM, 0x600u, "SLOT00") == 0x80110388u,
          "the reserved member must stop SAVE before its directory lookup");
    CHECK(!g_load_lookup_once, "LISTSAVE skipped the confirmation lookup");

    set_guest_string(PARAM + SDP_fileName, "DATA.BIN");
    int count = sr_savedata_list_rows(PARAM, 0x600u, &mode, rows, 2, &focus);
    CHECK(mode == SD_LISTSAVE && count == 2 &&
              !strcmp(rows[0].name, "SLOT00") && !rows[0].exists &&
              !strcmp(rows[1].name, "SLOT01") && rows[1].exists,
          "LISTSAVE must show SLOT00 empty and SLOT01 occupied (%d rows)", count);
    CHECK(rename(held, slot) == 0, "restore SLOT00 while the list is open");
    g_load_lookup_once = 1;
    uint32_t result = sr_savedata_execute_list_choice(PARAM, 0x600u, "SLOT00");
    CHECK(!g_load_lookup_once, "expected a failed SLOT00 recheck");
    CHECK(result == 0, "LISTSAVE must publish the new save (0x%08x)", result);
#else
    (void)root;
    printf("SKIP: LISTSAVE recheck requires the POSIX descriptor backend\n");
#endif
}

static void check_load_lookup_cases(const char *base) {
#if defined(LOAD_LOOKUP_FAULT) && defined(SR_CD_BACKEND_POSIX_AT)
    static const uint32_t modes[] = { SD_LOAD, SD_AUTOLOAD, SD_LISTLOAD, SD_READDATA };
    static const char *const names[] = { "LOAD", "AUTOLOAD", "LISTLOAD", "READDATA" };
    char root[512], slot[600], held[620], data[700], content[64];
    snprintf(root, sizeof(root), "%s/load-lookup", base);
    snprintf(slot, sizeof(slot), "%s/PSP/SAVEDATA/ULUS99999SLOT00", root);
    snprintf(held, sizeof(held), "%s.held", slot);
    snprintf(data, sizeof(data), "%s/DATA.BIN", slot);
    CHECK(run_save(root, "DATA.BIN", "ORIGINAL") == 0, "LOAD lookup fixture saves bytes");
    for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
        uint32_t result;
        set_save_request(root, modes[i], "DATA.BIN");
        sr_w32(PARAM + SDP_dataBufSize, 64u);
        sr_w32(PARAM + SDP_dataSize, 0x12345678u);
        for (int j = 0; j < 16; j++) sr_w8(DATA + (uint32_t)j, 0xa5u);
        g_load_lookup_fault = 1;
        result = sr_savedata_execute(PARAM);
        g_load_lookup_fault = 0;
        /* A game's "no save" branch would offer to create a replacement. */
        const int would_offer_save = result == (modes[i] == SD_READDATA ? 0x80110327u
                                                                  : 0x80110307u);
        CHECK(result == (modes[i] == SD_READDATA ? 0x80110321u : 0x80110305u),
              "%s inaccessible lookup must return access error (0x%08x)", names[i], result);
        CHECK(!would_offer_save, "%s inaccessible lookup must not offer a replacement SAVE", names[i]);
        int guest_unchanged = MEM_R32(PARAM + SDP_dataSize) == 0x12345678u;
        for (int j = 0; j < 16; j++) guest_unchanged &= MEM_R8(DATA + (uint32_t)j) == 0xa5u;
        CHECK(guest_unchanged,
              "%s inaccessible lookup leaves guest bytes unchanged", names[i]);
        CHECK(read_file(data, content, sizeof(content)) && !strcmp(content, "ORIGINAL"),
              "%s inaccessible lookup keeps save bytes", names[i]);

        CHECK(rename(slot, held) == 0, "%s absent fixture moves save aside", names[i]);
        set_save_request(root, modes[i], "DATA.BIN");
        sr_w32(PARAM + SDP_dataBufSize, 64u);
        sr_w32(PARAM + SDP_dataSize, 0x12345678u);
        sr_w8(DATA, 0xa5u);
        result = sr_savedata_execute(PARAM);
        CHECK(result == (modes[i] == SD_READDATA ? 0x80110327u : 0x80110307u),
              "%s absent save must return no data (0x%08x)", names[i], result);
        CHECK(MEM_R32(PARAM + SDP_dataSize) == 0x12345678u && MEM_R8(DATA) == 0xa5u,
              "%s absent save leaves guest bytes unchanged", names[i]);
        CHECK(rename(held, slot) == 0, "%s recovery fixture restores save", names[i]);

        set_save_request(root, modes[i], "DATA.BIN");
        sr_w32(PARAM + SDP_dataBufSize, 64u);
        result = sr_savedata_execute(PARAM);
        CHECK(result == 0 && MEM_R32(PARAM + SDP_dataSize) == 8u &&
                  MEM_R8(DATA) == 'O' && MEM_R8(DATA + 7u) == 'L',
              "%s recovered lookup loads original bytes (0x%08x)", names[i], result);
        CHECK(read_file(data, content, sizeof(content)) && !strcmp(content, "ORIGINAL"),
              "%s recovered lookup keeps save bytes", names[i]);
    }

    /* #5893: a file that is there but cannot be opened (EACCES) is an access error, never a
     * missing save or a damaged one, and nothing is read. A file that is gone (ENOENT) stays
     * missing. An empty fileName reads PARAM.SFO alone, and a NULL dataBuf only looks for the data
     * file. */
    for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
        static const struct { const char *held, *file; int buffer; } held_files[] = {
            { "DATA.BIN", "DATA.BIN", 1 }, { "DATA.BIN", "DATA.BIN", 0 },
            { "PARAM.SFO", "DATA.BIN", 1 }, { "PARAM.SFO", "", 1 } };
        const uint32_t access = modes[i] == SD_READDATA ? 0x80110321u : 0x80110305u;
        for (size_t j = 0; j < sizeof(held_files) / sizeof(held_files[0]); j++) {
            set_save_request(root, modes[i], held_files[j].file);
            if (held_files[j].buffer) sr_w32(PARAM + SDP_dataBufSize, 64u);
            else sr_w32(PARAM + SDP_dataBuf, 0u);
            set_guest_string(DATA, "SENTINEL");
            g_load_file_fault = held_files[j].held;
            uint32_t result = sr_savedata_execute(PARAM);
            g_load_file_fault = NULL;
            CHECK(result == access, "%s whose %s cannot be opened must return access error (case %u, 0x%08x)",
                  names[i], held_files[j].held, (unsigned)j, result);
            CHECK(!memcmp(SR_HOST(DATA), "SENTINEL", 8u) && read_file(data, content, sizeof(content)) &&
                      !strcmp(content, "ORIGINAL"),
                  "%s whose %s cannot be opened reads nothing and keeps the save", names[i],
                  held_files[j].held);
            result = sr_savedata_execute(PARAM);
            CHECK(result == 0, "%s loads once %s can be opened again (0x%08x)", names[i],
                  held_files[j].held, result);
        }
        for (int buffer = 0; buffer < 2; buffer++) {
            set_save_request(root, modes[i], "NOFILE.BIN");
            if (buffer) sr_w32(PARAM + SDP_dataBufSize, 64u);
            else sr_w32(PARAM + SDP_dataBuf, 0u);
            uint32_t result = sr_savedata_execute(PARAM);
            CHECK(result == (modes[i] == SD_READDATA ? 0x80110329u : 0x80110309u),
                  "%s of a data file that is not there stays missing (0x%08x)", names[i], result);
        }
    }
    {
        /* A PARAM.SFO that is short stays a damaged save. */
        char sfo[700];
        snprintf(sfo, sizeof(sfo), "%s/PARAM.SFO", slot);
        snprintf(held, sizeof(held), "%s/PARAM.held", root);
        CHECK(rename(sfo, held) == 0 && write_file(sfo, "short"), "a short PARAM.SFO is planted");
        uint32_t result = run_load(root, "DATA.BIN", content, sizeof(content));
        CHECK(result == 0x80110306u, "LOAD beside a short PARAM.SFO stays damaged (0x%08x)", result);
        CHECK(rename(held, sfo) == 0, "the whole PARAM.SFO is put back");
        snprintf(held, sizeof(held), "%s.held", slot);
        /* The held PARAM.SFO protects the save: it may be an encrypted one. */
        g_load_file_fault = "PARAM.SFO";
        result = run_save(root, "DATA.BIN", "ATTACK");
        CHECK(result == 0x80110385u, "SAVE over a PARAM.SFO that cannot be opened is refused (0x%08x)", result);
        result = run_mode(root, SD_DELETE, "DATA.BIN");
        g_load_file_fault = NULL;
        CHECK(result == 0x80110345u && read_file(data, content, sizeof(content)) &&
                  !strcmp(content, "ORIGINAL"),
              "DELETE of a save whose PARAM.SFO cannot be opened is refused (0x%08x)", result);
    }

    /* An explicit LISTLOAD entry must remain selectable when its lookup is unknown. Other
     * present entries remain selectable by focus/name. */
    set_save_request(root, SD_SAVE, "DATA.BIN");
    set_guest_string(PARAM + SDP_saveName, "SLOT01");
    sr_w32(PARAM + SDP_dataSize, 6u);
    set_guest_string(DATA, "SECOND");
    CHECK(sr_savedata_execute(PARAM) == 0, "explicit LISTLOAD second save fixture");
    set_save_request(root, SD_LISTLOAD, "DATA.BIN");
    sr_w32(PARAM + SDP_dataBufSize, 64u);
    sr_w32(PARAM + SDP_dataSize, 8u);
    set_guest_string(DATA, "SENTINEL");
    sr_w32(PARAM + SDP_saveNameList, LIST_NAMES);
    set_guest_string(LIST_NAMES, "SLOT00");
    g_load_lookup_fault = 1;
    uint32_t result = sr_savedata_execute(PARAM);
    g_load_lookup_fault = 0;
    CHECK(result == 0x80110305u,
          "LISTLOAD explicit inaccessible entry returns access error (0x%08x)", result);
    CHECK(MEM_R32(PARAM + SDP_dataSize) == 8u && !memcmp(SR_HOST(DATA), "SENTINEL", 8u),
          "LISTLOAD explicit inaccessible entry leaves guest bytes unchanged");
    CHECK(read_file(data, content, sizeof(content)) && !strcmp(content, "ORIGINAL"),
          "LISTLOAD explicit inaccessible entry keeps save bytes");

    CHECK(rename(slot, held) == 0, "LISTLOAD explicit absent fixture moves save aside");
    set_save_request(root, SD_LISTLOAD, "DATA.BIN");
    sr_w32(PARAM + SDP_dataBufSize, 64u);
    sr_w32(PARAM + SDP_dataSize, 8u);
    set_guest_string(DATA, "SENTINEL");
    sr_w32(PARAM + SDP_saveNameList, LIST_NAMES);
    set_guest_string(LIST_NAMES, "SLOT00");
    result = sr_savedata_execute(PARAM);
    CHECK(result == 0x80110307u && MEM_R32(PARAM + SDP_dataSize) == 8u &&
                  !memcmp(SR_HOST(DATA), "SENTINEL", 8u),
          "LISTLOAD explicit absent entry returns no data without changing guest bytes (0x%08x)", result);
    CHECK(rename(held, slot) == 0, "LISTLOAD explicit recovery restores save");
    result = sr_savedata_execute(PARAM);
    CHECK(result == 0 && MEM_R32(PARAM + SDP_dataSize) == 8u &&
                  !memcmp(SR_HOST(DATA), "ORIGINAL", 8u),
          "LISTLOAD explicit recovered entry loads original bytes (0x%08x)", result);

    set_save_request(root, SD_LISTLOAD, "DATA.BIN");
    set_guest_string(PARAM + SDP_saveName, "SLOT01");
    sr_w32(PARAM + SDP_dataBufSize, 64u);
    sr_w32(PARAM + SDP_saveNameList, LIST_NAMES);
    set_guest_string(LIST_NAMES, "SLOT00");
    set_guest_string(LIST_NAMES + SAVEDATA_LIST_ENTRY, "SLOT01");
    g_load_lookup_fault = 1;
    result = sr_savedata_execute(PARAM);
    g_load_lookup_fault = 0;
    CHECK(result == 0 && MEM_R32(PARAM + SDP_dataSize) == 6u &&
                  !memcmp(SR_HOST(DATA), "SECOND", 6u),
          "LISTLOAD explicit selection of another present entry still loads it (0x%08x)", result);
#else
    (void)base;
    printf("SKIP: LOAD lookup fault requires the POSIX descriptor backend\n");
#endif
}

/* #4164, the other modes: under the same descriptor fault on SLOT00, a "<>" LISTLOAD, LIST,
 * SIZES and GETSIZE answer with their access error and leave the game's blocks as they were; a
 * list row that cannot be looked up is never an empty row, for the in-window list's label or
 * for a LISTSAVE focus. SLOT01 stays healthy throughout. */
#define LOOKUP_IDLIST 0x08a30000u
#define LOOKUP_ENTRIES 0x08a31000u
#define LOOKUP_MSDATA 0x08a32000u
static void check_listing_lookup_cases(const char *base) {
#if defined(LOAD_LOOKUP_FAULT) && defined(SR_CD_BACKEND_POSIX_AT)
    char root[512], data[700], empty_row[700], content[64];
    snprintf(root, sizeof(root), "%s/listing-lookup", base);
    snprintf(data, sizeof(data), "%s/PSP/SAVEDATA/ULUS99999SLOT00/DATA.BIN", root);
    snprintf(empty_row, sizeof(empty_row), "%s/PSP/SAVEDATA/ULUS99999SLOT02/DATA.BIN", root);
    CHECK(run_save(root, "DATA.BIN", "ORIGINAL") == 0, "listing lookup fixture saves SLOT00");
    set_save_request(root, SD_SAVE, "DATA.BIN");
    set_guest_string(PARAM + SDP_saveName, "SLOT01");
    sr_w32(PARAM + SDP_dataSize, 6u);
    set_guest_string(DATA, "SECOND");
    CHECK(sr_savedata_execute(PARAM) == 0, "listing lookup fixture saves SLOT01");

    /* LISTLOAD "<>" stands for the game's first save in sorted order, SLOT00. */
    set_save_request(root, SD_LISTLOAD, "DATA.BIN");
    set_guest_string(PARAM + SDP_saveName, "");
    sr_w32(PARAM + SDP_dataBufSize, 64u);
    sr_w32(PARAM + SDP_dataSize, 8u);
    set_guest_string(DATA, "SENTINEL");
    sr_w32(PARAM + SDP_saveNameList, LIST_NAMES);
    set_guest_string(LIST_NAMES, "<>");
    g_load_lookup_fault = 1;
    uint32_t result = sr_savedata_execute(PARAM);
    g_load_lookup_fault = 0;
    CHECK(result == 0x80110305u, "LISTLOAD \"<>\" inaccessible entry returns access error (0x%08x)",
          result);
    CHECK(MEM_R32(PARAM + SDP_dataSize) == 8u && !memcmp(SR_HOST(DATA), "SENTINEL", 8u),
          "LISTLOAD \"<>\" inaccessible entry leaves guest bytes unchanged");
    result = sr_savedata_execute(PARAM);
    CHECK(result == 0 && !memcmp(SR_HOST(DATA), "ORIGINAL", 8u),
          "LISTLOAD \"<>\" recovered entry loads the original bytes (0x%08x)", result);

    /* The in-window list's rows: a row that cannot be looked up is not an empty one. */
    set_save_request(root, SD_LISTLOAD, "DATA.BIN");
    sr_w32(PARAM + SDP_saveNameList, LIST_NAMES);
    set_guest_string(LIST_NAMES, "SLOT00");
    set_guest_string(LIST_NAMES + SAVEDATA_LIST_ENTRY, "SLOT01");
    SaveListEntry rows[4];
    uint32_t list_mode = 0;
    int focus = -1;
    g_load_lookup_fault = 1;
    int count = sr_savedata_list_rows(PARAM, 0x600u, &list_mode, rows, 4, &focus);
    g_load_lookup_fault = 0;
    CHECK(count == 2 && !strcmp(rows[0].name, "SLOT00") && rows[0].exists &&
              !strcmp(rows[0].when, "Unavailable") && rows[1].exists,
          "in-window LISTLOAD row that cannot be looked up is shown as unavailable, not empty "
          "(%d rows, exists %d, when '%s')", count, count > 0 ? rows[0].exists : -1,
          count > 0 ? rows[0].when : "");

    /* A plain file sorts between the two saves. It cannot hide either one,
     * but an inaccessible save must still prevent a partial LIST. */
    char stray[700];
    snprintf(stray, sizeof(stray), "%s/PSP/SAVEDATA/ULUS99999SLOT00A", root);
    CHECK(write_file(stray, "STRAY"), "create a plain file beside the saves");
    set_save_request(root, SD_LIST, "");
    sr_w32(PARAM + SDP_idList, LOOKUP_IDLIST);
    sr_w32(LOOKUP_IDLIST + 0u, 3u);
    sr_w32(LOOKUP_IDLIST + 4u, 0xa5a5a5a5u);
    sr_w32(LOOKUP_IDLIST + 8u, LOOKUP_ENTRIES);
    uint8_t untouched[3 * SAVEDATA_IDLIST_ENTRY];
    memset(untouched, 0xa5, sizeof(untouched));
    memcpy(SR_HOST(LOOKUP_ENTRIES), untouched, sizeof(untouched));
    g_load_lookup_fault = 1;
    result = sr_savedata_execute(PARAM);
    g_load_lookup_fault = 0;
    CHECK(result == 0x80110305u && MEM_R32(LOOKUP_IDLIST + 4u) == 0xa5a5a5a5u &&
              !memcmp(SR_HOST(LOOKUP_ENTRIES), untouched, sizeof(untouched)),
          "LIST with an inaccessible save returns access error, idList unchanged (0x%08x, %u rows)",
          result, (unsigned)MEM_R32(LOOKUP_IDLIST + 4u));
    result = sr_savedata_execute(PARAM);
    CHECK(result == 0 && MEM_R32(LOOKUP_IDLIST + 4u) == 2u &&
              !memcmp(SR_HOST(LOOKUP_ENTRIES + 52u), "SLOT00", 7u) &&
              !memcmp(SR_HOST(LOOKUP_ENTRIES + SAVEDATA_IDLIST_ENTRY + 52u), "SLOT01", 7u) &&
              !memcmp(SR_HOST(LOOKUP_ENTRIES + 2u * SAVEDATA_IDLIST_ENTRY), untouched,
                      SAVEDATA_IDLIST_ENTRY),
          "LIST skips a plain file and lists both saves (0x%08x, %u rows)", result,
          (unsigned)MEM_R32(LOOKUP_IDLIST + 4u));
    CHECK(read_file(stray, content, sizeof(content)) && !strcmp(content, "STRAY"),
          "LIST leaves the plain file intact");
    CHECK(unlink(stray) == 0 && mkfifo(stray, 0600) == 0, "replace the plain file with a FIFO");
    sr_w32(LOOKUP_IDLIST + 4u, 0xa5a5a5a5u);
    memcpy(SR_HOST(LOOKUP_ENTRIES), untouched, sizeof(untouched));
    result = sr_savedata_execute(PARAM);
    CHECK(result == 0x80110305u && MEM_R32(LOOKUP_IDLIST + 4u) == 0xa5a5a5a5u &&
              !memcmp(SR_HOST(LOOKUP_ENTRIES), untouched, sizeof(untouched)),
          "LIST must not treat a FIFO as a regular file (0x%08x)", result);
    CHECK(unlink(stray) == 0, "remove the FIFO");

    /* SIZES: SIZES_ACCESS_ERROR, never SIZES_NO_DATA ("a brand-new save"). */
    set_save_request(root, SD_SIZES, "DATA.BIN");
    sr_w32(PARAM + SDP_msData, LOOKUP_MSDATA);
    set_guest_string(LOOKUP_MSDATA, "ULUS99999");
    set_guest_string(LOOKUP_MSDATA + 16u, "SLOT00");
    sr_w32(LOOKUP_MSDATA + 36u, 0xa5a5a5a5u);
    g_load_lookup_fault = 1;
    result = sr_savedata_execute(PARAM);
    g_load_lookup_fault = 0;
    CHECK(result == 0x801103c5u && MEM_R32(LOOKUP_MSDATA + 36u) == 0xa5a5a5a5u,
          "SIZES of an inaccessible save returns access error, msData unchanged (0x%08x)", result);
    result = sr_savedata_execute(PARAM);
    CHECK(result == 0 && MEM_R32(LOOKUP_MSDATA + 36u) != 0xa5a5a5a5u &&
              MEM_R32(LOOKUP_MSDATA + 36u) != 0,
          "SIZES recovered lookup reports the save's size (0x%08x)", result);

    /* GETSIZE: the family's access error, never RW_NO_DATA ("no save yet"). */
    set_save_request(root, SD_GETSIZE, "DATA.BIN");
    sr_w32(PARAM + SDP_sizeInfo, SIZE_INFO);
    sr_w32(SIZE_INFO + 16u, 0xa5a5a5a5u);
    g_load_lookup_fault = 1;
    result = sr_savedata_execute(PARAM);
    g_load_lookup_fault = 0;
    CHECK(result == 0x80110321u && MEM_R32(SIZE_INFO + 16u) == 0xa5a5a5a5u,
          "GETSIZE of an inaccessible save returns access error, sizeInfo unchanged (0x%08x)",
          result);
    result = sr_savedata_execute(PARAM);
    CHECK(result == 0 && MEM_R32(SIZE_INFO + 16u) != 0xa5a5a5a5u,
          "GETSIZE recovered lookup reports the save (0x%08x)", result);

    /* LISTSAVE: the first-empty focus passes over the row that cannot be looked up. */
    set_save_request(root, SD_LISTSAVE, "DATA.BIN");
    sr_w32(PARAM + SDP_dataSize, 7u);
    set_guest_string(DATA, "NEWDATA");
    sr_w32(PARAM + SDP_saveNameList, LIST_NAMES);
    set_guest_string(LIST_NAMES, "SLOT00");
    set_guest_string(LIST_NAMES + SAVEDATA_LIST_ENTRY, "SLOT02");
    sr_w32(PARAM + SDP_focus, FOCUS_FIRSTEMPTY);
    g_load_lookup_fault = 1;
    result = sr_savedata_execute(PARAM);
    g_load_lookup_fault = 0;
    CHECK(result == 0 && read_file(empty_row, content, sizeof(content)) &&
              !strcmp(content, "NEWDATA"),
          "LISTSAVE first-empty focus saves to the empty row, not the inaccessible one (0x%08x)",
          result);
    CHECK(read_file(data, content, sizeof(content)) && !strcmp(content, "ORIGINAL"),
          "LISTSAVE first-empty focus keeps the inaccessible save's bytes");

    /* A LISTSAVE that lands on that row keeps the version it would replace (stderr). */
    sr_w32(PARAM + SDP_focus, FOCUS_NAME);
    g_load_lookup_fault = 1;
    result = sr_savedata_execute(PARAM);
    g_load_lookup_fault = 0;
    CHECK(read_file(data, content, sizeof(content)) && !strcmp(content, "ORIGINAL"),
          "LISTSAVE onto the inaccessible row keeps its bytes (0x%08x)", result);

    /* #5893: the lookup fails only while the in-window list opens. The person saves to the row
     * shown as unavailable, and the save it replaces is kept as a copy. */
    char kept[760];
    snprintf(kept, sizeof(kept), "%s/PSP/SAVEDATA/ULUS99999SLOT00/.nakagawa-kept-replaced-DATA.BIN", root);
    CHECK(!exists_no_follow(kept), "no copy is kept before the choice");
    g_load_lookup_fault = 1;
    count = sr_savedata_list_rows(PARAM, 0x600u, &list_mode, rows, 4, &focus);
    g_load_lookup_fault = 0;
    CHECK(count == 2 && list_mode == SD_LISTSAVE && !strcmp(rows[0].when, "Unavailable"),
          "LISTSAVE shows SLOT00 as unavailable (%d rows)", count);
    result = sr_savedata_execute_list_choice(PARAM, 0x600u, "SLOT00");
    CHECK(result == 0 && read_file(data, content, sizeof(content)) && !strcmp(content, "NEWDATA"),
          "LISTSAVE onto the row shown as unavailable saves (0x%08x)", result);
    CHECK(read_file(kept, content, sizeof(content)) && !strcmp(content, "ORIGINAL"),
          "the save behind the row shown as unavailable is kept as a copy");
#else
    (void)base;
    printf("SKIP: listing lookup fault requires the POSIX descriptor backend\n");
#endif
}

/* Guest-controlled bounds (audit 2026-11-17): a fileName that fills its 13-byte field, SIZES
 * sizes near 4 GiB, a LIST entry that is a link out of the Memory Stick, and a PARAM.SFO larger
 * than 4 GiB. */
#define BOUNDS_USED 0x08b00000u
#define BOUNDS_IDLIST 0x08b01000u
#define BOUNDS_ENTRIES 0x08b02000u
static void check_bounds_cases(const char *base) {
#if defined(SR_CD_BACKEND_POSIX_AT)
    char root[512], slot[600], path[700], outside[512], link[700];

    /* fileName is char[13]: a name that fills the field and is followed by non-zero padding
     * names the 13-byte file, not one that runs into the padding. */
    snprintf(root, sizeof(root), "%s/name13", base);
    snprintf(slot, sizeof(slot), "%s/PSP/SAVEDATA/ULUS99999SLOT00", root);
    set_save_request(root, SD_SAVE, "ABCDEFGHI.BIN");
    sr_w8(PARAM + SDP_fileName + 13u, 'X');
    sr_w8(PARAM + SDP_fileName + 14u, 'Y');
    sr_w32(PARAM + SDP_dataSize, 4u);
    for (uint32_t i = 0; i < 4u; i++) sr_w8(DATA + i, (uint8_t)"NAME"[i]);
    uint32_t result = sr_savedata_execute(PARAM);
    CHECK(result == 0, "a SAVE whose fileName fills its field must succeed, got 0x%08x",
          (unsigned)result);
    snprintf(path, sizeof(path), "%s/ABCDEFGHI.BIN", slot);
    CHECK(exists_no_follow(path), "the SAVE must write the 13-byte name the field holds");
    snprintf(path, sizeof(path), "%s/ABCDEFGHI.BINXY", slot);
    CHECK(!exists_no_follow(path), "the SAVE must not take the padding after fileName");

    /* SIZES rounds each guest size to clusters without wrapping: a data size just under 4 GiB
     * needs 0x20000 clusters, plus the directory record and the SFO. */
    set_save_request(root, SD_SIZES, "DATA.BIN");
    sr_w32(PARAM + SDP_dataSize, 0xFFFF9000u);
    sr_w32(PARAM + SDP_usedData, BOUNDS_USED);
    result = sr_savedata_execute(PARAM);
    CHECK(result == 0, "SIZES with only usedData must succeed, got 0x%08x", (unsigned)result);
    CHECK(MEM_R32(BOUNDS_USED + 0) == 0x20002u && MEM_R32(BOUNDS_USED + 4) == 0x400040u &&
              MEM_R32(BOUNDS_USED + 16) == 0x400040u,
          "SIZES usedData for a 0xFFFF9000-byte save must be 0x20002 clusters, 0x400040 KB "
          "(got 0x%x clusters, 0x%x KB)", (unsigned)MEM_R32(BOUNDS_USED + 0),
          (unsigned)MEM_R32(BOUNDS_USED + 4));

    /* LIST: a game-prefixed entry that is a link to a folder outside the Memory Stick is no
     * save, so it is not listed beside the real one. */
    snprintf(root, sizeof(root), "%s/listlink", base);
    snprintf(outside, sizeof(outside), "%s/outside-dir", base);
    snprintf(link, sizeof(link), "%s/PSP/SAVEDATA/ULUS99999LINK", root);
    CHECK(run_save(root, "DATA.BIN", "REAL") == 0 && make_dir(outside) &&
              symlink(outside, link) == 0,
          "LIST link fixture");
    set_save_request(root, SD_LIST, "");
    sr_w32(PARAM + SDP_idList, BOUNDS_IDLIST);
    sr_w32(BOUNDS_IDLIST + 0u, 4u);
    sr_w32(BOUNDS_IDLIST + 8u, BOUNDS_ENTRIES);
    result = sr_savedata_execute(PARAM);
    CHECK(result == 0 && MEM_R32(BOUNDS_IDLIST + 4u) == 1u &&
              MEM_R8(BOUNDS_ENTRIES + 52u) == 'S',
          "LIST must list only the contained save, not the link out (0x%08x, %u rows)",
          (unsigned)result, (unsigned)MEM_R32(BOUNDS_IDLIST + 4u));

    /* A PARAM.SFO larger than 4 GiB whose first bytes are a whole SFO is not read as that
     * prefix (sparse: no disk space is used). */
    snprintf(root, sizeof(root), "%s/bigsfo", base);
    snprintf(slot, sizeof(slot), "%s/PSP/SAVEDATA/ULUS99999SLOT00", root);
    snprintf(path, sizeof(path), "%s/PARAM.SFO", slot);
    struct stat st;
    CHECK(run_save(root, "DATA.BIN", "BIG") == 0 && stat(path, &st) == 0 &&
              truncate(path, (off_t)0x100000000ll + st.st_size) == 0,
          "large PARAM.SFO fixture");
    setenv("SR_MEMSTICK", root, 1);
    uint32_t sfo_n = 0;
    uint8_t *sfo = NULL;
    CHECK(sfo_read(slot, &sfo, &sfo_n) == 1 && sfo == NULL,
          "a PARAM.SFO larger than 4 GiB must be refused, not read as %u bytes",
          (unsigned)sfo_n);
    free(sfo);
#else
    (void)base;
    printf("SKIP: savedata bounds cases require the POSIX descriptor backend\n");
#endif
}

/* #4163: sfo_read allocates exactly the PARAM.SFO's size. With the allocation ceiling at the
 * file's size the read succeeds; one byte below it the host has no memory for the read, which is
 * reported as such (0), never as a damaged save and never as a read into a smaller buffer. */
static void check_sfo_alloc_cases(const char *base) {
#if defined(SR_CD_BACKEND_POSIX_AT) && defined(SFO_ALLOC_CASES)
    char root[512], slot[600], path[700];
    snprintf(root, sizeof(root), "%s/sfoalloc", base);
    snprintf(slot, sizeof(slot), "%s/PSP/SAVEDATA/ULUS99999SLOT00", root);
    snprintf(path, sizeof(path), "%s/PARAM.SFO", slot);
    struct stat st;
    if (!(run_save(root, "DATA.BIN", "SIZE") == 0 && stat(path, &st) == 0 && st.st_size > 1 &&
          st.st_size < (1 << 20))) {
        CHECK(0, "PARAM.SFO allocation fixture");
        return;
    }
    setenv("SR_MEMSTICK", root, 1);
    const size_t bytes = (size_t)st.st_size;
    uint32_t n = 0;
    uint8_t *sfo = NULL;
    /* A request of any other size is refused before a byte is read into it, and recorded: a
     * mutant that asks for the wrong size never reads the file into a buffer of that size. */
    sr_savedata_test_alloc_expect(bytes);
    sr_savedata_test_alloc_limit(bytes);
    CHECK(sfo_read(slot, &sfo, &n) == 1 && sfo != NULL && n == (uint32_t)bytes,
          "a PARAM.SFO read must fit a buffer of exactly the file's size (%zu bytes)", bytes);
    CHECK(sr_savedata_test_alloc_last() == bytes && sr_savedata_test_alloc_unexpected() == 0u,
          "a PARAM.SFO read must ask the host for exactly the file's size (asked %zu of %zu bytes)",
          sr_savedata_test_alloc_last(), bytes);
    free(sfo);
    sfo = NULL;
    sr_savedata_test_alloc_expect(bytes);
    sr_savedata_test_alloc_limit(bytes - 1u);
    CHECK(sfo_read(slot, &sfo, &n) == 0 && sfo == NULL,
          "a PARAM.SFO read must not fit a buffer one byte smaller than the file (%zu bytes)", bytes);
    CHECK(sr_savedata_test_alloc_last() == bytes && sr_savedata_test_alloc_unexpected() == 0u,
          "a PARAM.SFO read one byte short of memory must still ask for exactly the file's size "
          "(asked %zu of %zu bytes)", sr_savedata_test_alloc_last(), bytes);
    free(sfo);
    sr_savedata_test_alloc_expect(0u);
    sr_savedata_test_alloc_limit(SIZE_MAX);
#else
    (void)base;
    printf("SKIP: PARAM.SFO allocation cases require the POSIX descriptor backend\n");
#endif
}

static void check_unsupported_host(void) {
    reset_guest();
    sr_w32(PARAM + SDP_mode, SD_SAVE);
    sr_w32(PARAM + SDP_gameName, 0);
    CHECK(sr_savedata_execute(PARAM) != 0, "unsupported host must fail closed");
}

#ifdef SR_CD_TEST_FAT
static void check_fat_savedata(const char *root) {
    char load[128];
    CHECK(make_dir(root), "FAT stick root");
    CHECK(run_save(root, "DATA.BIN", "FIRST") == 0, "FAT initial SAVE");
    CHECK(run_save(root, "DATA.BIN", "SECOND") == 0, "FAT overwrite SAVE");
    set_save_request(root, SD_LIST, "");
    sr_w32(PARAM + SDP_idList, BOUNDS_IDLIST);
    sr_w32(BOUNDS_IDLIST + 0u, 4u);
    sr_w32(BOUNDS_IDLIST + 8u, BOUNDS_ENTRIES);
    CHECK(sr_savedata_execute(PARAM) == 0 && MEM_R32(BOUNDS_IDLIST + 4u) == 1u,
          "FAT LIST finds the committed save");
    CHECK(run_load(root, "DATA.BIN", load, sizeof(load)) == 0 && !strcmp(load, "SECOND"),
          "FAT LOAD returns committed payload");
    CHECK(run_mode(root, SD_DELETE, "DATA.BIN") == 0, "FAT DELETE");
    CHECK(run_load(root, "DATA.BIN", load, sizeof(load)) != 0, "FAT LOAD after DELETE is absent");
}

#define FAT_NAMES 0x08a20000u
#define FAT_SLOT "/PSP/SAVEDATA/ULUS99999SLOT00"

/* An automatic LISTSAVE of `data` onto the listed row SLOT00. */
static uint32_t run_fat_listsave(const char *root, const char *data) {
    size_t n = strlen(data);
    set_save_request(root, SD_LISTSAVE, "DATA.BIN");
    set_guest_string(FAT_NAMES, "SLOT00");
    sr_w32(PARAM + SDP_saveNameList, FAT_NAMES);
    sr_w32(PARAM + SDP_dataSize, (uint32_t)n);
    for (size_t i = 0; i < n; i++) sr_w8(DATA + (uint32_t)i, (uint8_t)data[i]);
    return sr_savedata_execute(PARAM);
}

/* Names in `dir` starting with `prefix`. */
static int fat_count(const char *dir, const char *prefix) {
    DIR *d = opendir(dir);
    if (!d) return -1;
    int n = 0;
    for (struct dirent *e; (e = readdir(d)) != NULL; )
        n += !strncmp(e->d_name, prefix, strlen(prefix));
    closedir(d);
    return n;
}

static int fat_read(const char *path, char *out, size_t cap) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    size_t n = fread(out, 1, cap - 1u, f);
    fclose(f);
    out[n] = '\0';
    return 1;
}

/* Automatic list overwrites keep what the PC keeps on SDMC too: the first version they replaced
 * and the newest three (#6008), not one more copy per save. */
static void check_fat_list_overwrites(const char *root) {
    char slot[1200], kept[1300], text[32];
    snprintf(slot, sizeof(slot), "%s" FAT_SLOT, root);
    snprintf(kept, sizeof(kept), "%s/.nakagawa-kept-replaced-DATA.BIN", slot);
    CHECK(make_dir(root), "FAT stick root");
    unsetenv("SR_SAVEDATA_LIST_SELECT");
    CHECK(run_save(root, "DATA.BIN", "ONE") == 0, "FAT SAVE before the list overwrites");
    static const char *const again[] = { "UNO", "DOS", "TRES", "CUATRO", "CINCO" };
    for (size_t i = 0; i < sizeof(again) / sizeof(again[0]); i++)
        CHECK(run_fat_listsave(root, again[i]) == 0, "FAT automatic LISTSAVE %s", again[i]);
    CHECK(run_load(root, "DATA.BIN", text, sizeof(text)) == 0 && !strcmp(text, "CINCO"),
          "FAT LOAD after the list overwrites returns the last one (%s)", text);
    CHECK(fat_read(kept, text, sizeof(text)) && !strcmp(text, "ONE"),
          "FAT keeps the first version a list overwrite replaced (%s)", text);
    snprintf(kept, sizeof(kept), "%s/.nakagawa-kept-replaced.5-DATA.BIN", slot);
    CHECK(fat_read(kept, text, sizeof(text)) && !strcmp(text, "CUATRO"),
          "FAT keeps the version just before the last list overwrite (%s)", text);
    CHECK(fat_count(slot, ".nakagawa-kept-") == 8 && fat_count(slot, ".nakagawa-kept-replaced") == 8 &&
              fat_count(slot, ".nakagawa-kept-replaced.2-") == 0,
          "FAT list overwrites keep four replaced copies of both members (%d kept, %d replaced)",
          fat_count(slot, ".nakagawa-kept-"), fat_count(slot, ".nakagawa-kept-replaced"));
}

/* The save lock: a second operation while one holds it is refused, and runs once it is free. */
static void check_fat_lock(const char *root) {
    char text[32];
    CHECK(make_dir(root), "FAT stick root");
    CHECK(run_save(root, "DATA.BIN", "LOCKED") == 0, "FAT SAVE before the lock");
    const int held = savedata_lock(1);
    CHECK(held == SD_LOCK_HELD, "FAT savedata lock is taken (%d)", held);
    CHECK(run_save(root, "DATA.BIN", "BLOCKED") != 0, "FAT SAVE while the lock is held is refused");
    savedata_unlock(held);
    CHECK(run_load(root, "DATA.BIN", text, sizeof(text)) == 0 && !strcmp(text, "LOCKED"),
          "FAT refused SAVE changed nothing (%s)", text);
    CHECK(run_save(root, "DATA.BIN", "FREE") == 0, "FAT SAVE after the lock is released");
}

/* A SAVE stopped at each of its steps (the step fails, or it and every later step fail, as when
 * the console loses power): the next LOAD recovers the previous save whole, or the new one when
 * the commit was reached, and leaves no bookkeeping file. Recovery of an uncommitted SAVE puts
 * the previous member back over the new one through the FAT replacing rename. */
static void check_fat_rollback(const char *root) {
    char slot[1200], text[32];
    snprintf(slot, sizeof(slot), "%s" FAT_SLOT, root);
    CHECK(make_dir(root), "FAT stick root");
    CHECK(run_save(root, "DATA.BIN", "OLD") == 0, "FAT SAVE before the faults");
    sr_savedata_test_fault(SD_FAULT_ONCE, 1 << 30);
    CHECK(run_save(root, "DATA.BIN", "NEW") == 0, "FAT counted SAVE");
    const int total = sr_savedata_test_fault_ops();
    sr_savedata_test_fault(SD_FAULT_OFF, 0);
    CHECK(total >= 8, "FAT SAVE takes several host steps (%d)", total);
    static const int modes[] = { SD_FAULT_ONCE, SD_FAULT_FROM };
    int restored = 0;
    for (size_t m = 0; m < 2; m++) {
        for (int k = 1; k <= total; k++) {
            CHECK(run_save(root, "DATA.BIN", "OLD") == 0, "FAT previous save before step %d", k);
            sr_savedata_test_fault(modes[m], k);
            const uint32_t r = run_save(root, "DATA.BIN", "NEW");
            sr_savedata_test_fault(SD_FAULT_OFF, 0);
            const int recovered = r != 0 && fat_count(slot, ".nakagawa-prev-") > 0;
            const uint32_t l = run_load(root, "DATA.BIN", text, sizeof(text));
            CHECK(l == 0 && !strcmp(text, r ? "OLD" : "NEW"),
                  "FAT step %d (mode %d): SAVE 0x%08x, then LOAD 0x%08x reads %s", k, modes[m],
                  (unsigned)r, (unsigned)l, text);
            const int live = fat_count(slot, ".nakagawa-stage-") + fat_count(slot, ".nakagawa-prev-") +
                             fat_count(slot, ".nakagawa-journal") + fat_count(slot, ".nakagawa-commit");
            CHECK(live == 0, "FAT step %d (mode %d) leaves %d bookkeeping files", k, modes[m], live);
            restored += recovered && l == 0;
        }
    }
    CHECK(restored > 0, "FAT recovery restored a previous member over a new one at least once");
}
#endif

""" + LISTDELETE_CASES + r"""
#if defined(LOAD_LOOKUP_FAULT) && defined(SR_CD_BACKEND_POSIX_AT)
/* The selector and the window both return a name, so a later occurrence cannot authorize
 * deleting the first unavailable row. A healthy repeated name still gives two choices. */
static void check_repeated_delete(int window) {
    sr_w32(PARAM + SDP_mode, SD_LISTDELETE);
    set_guest_string(PARAM + SDP_gameName, "ULUS99999");
    sr_w32(PARAM + SDP_saveNameList, LIST_NAMES);
    g_load_lookup_once = 1;
    for (int healthy = 0; healthy <= 1; healthy++) {
        const char *name = healthy ? "SLOT01" : "SLOT00";
        set_guest_string(LIST_NAMES, name);
        set_guest_string(LIST_NAMES + SAVEDATA_LIST_ENTRY, name);
        select_delete(window ? "" : name);
        uint32_t result;
        if (window) {
            SaveListEntry rows[2];
            uint32_t mode = 0;
            int focus = -1;
            int count = sr_savedata_list_rows(PARAM, 0x600u, &mode, rows, 2, &focus);
            CHECK(count == 2, "LISTDELETE keeps both occurrences of %s", name);
            for (int i = 0; i < count; i++) {
                int unavailable = !strcmp(rows[i].when, "Unavailable");
                CHECK(!strcmp(rows[i].name, name) && rows[i].exists && unavailable == !healthy,
                      "LISTDELETE occurrence %d of %s shows the expected state", i, name);
            }
            result = sr_savedata_execute_list_choice(PARAM, 0x600u, name);
        } else {
            result = sr_savedata_execute(PARAM);
        }
        CHECK(!g_load_lookup_once && result == (healthy ? 0u : 0x80110345u),
              "LISTDELETE repeated %s after one failed lookup (0x%08x)", name, result);
    }
}
#endif

int main(int argc, char **argv) {
    if (argc < 2 || argc > 3) return 2;
    uint8_t *arena = (uint8_t *)calloc(1, ARENA);
    if (!arena) return 2;
    g_mem = arena + 0x08000000u;
#ifdef SR_CD_TEST_FAT
    if (!strcmp(argv[1], "fat") && argc == 3) check_fat_savedata(argv[2]);
    else if (!strcmp(argv[1], "fat-list") && argc == 3) check_fat_list_overwrites(argv[2]);
    else if (!strcmp(argv[1], "fat-lock") && argc == 3) check_fat_lock(argv[2]);
    else if (!strcmp(argv[1], "fat-rollback") && argc == 3) check_fat_rollback(argv[2]);
    else
#endif
    if (!strcmp(argv[1], "open") && argc == 3) check_open_cases(argv[2]);
    else if (!strcmp(argv[1], "listsave-recheck") && argc == 3) check_listsave_recheck(argv[2]);
    else if (!strcmp(argv[1], "order") && argc == 3) check_write_order_cases(argv[2]);
    else if (!strcmp(argv[1], "atomic") && argc == 3) check_atomic_cases(argv[2]);
    else if (!strcmp(argv[1], "preempt") && argc == 3) check_preempt_cases(argv[2]);
    else if (!strcmp(argv[1], "inject") && argc == 3) check_inject_cases(argv[2]);
    else if (!strcmp(argv[1], "edges") && argc == 3) check_edge_cases(argv[2]);
    else if (!strcmp(argv[1], "load-lookup") && argc == 3) check_load_lookup_cases(argv[2]);
    else if (!strcmp(argv[1], "listing-lookup") && argc == 3) check_listing_lookup_cases(argv[2]);
#if defined(LOAD_LOOKUP_FAULT) && defined(SR_CD_BACKEND_POSIX_AT)
    else if (!strcmp(argv[1], "listdelete-lookup")) check_listdelete_lookup();
    else if (!strcmp(argv[1], "repeat-selector")) check_repeated_delete(0);
    else if (!strcmp(argv[1], "repeat-window")) check_repeated_delete(1);
#endif
    else if (!strcmp(argv[1], "bounds") && argc == 3) check_bounds_cases(argv[2]);
    else if (!strcmp(argv[1], "sfoalloc") && argc == 3) check_sfo_alloc_cases(argv[2]);
    else if (!strcmp(argv[1], "getsize")) check_getsize_cases();
    else if (!strcmp(argv[1], "unsupported")) check_unsupported_host();
    else { free(arena); return 2; }
    printf(g_fail ? "security_selftest: %d FAILURE(S)\n" : "security_selftest: OK\n", g_fail);
    free(arena);
    return g_fail ? 1 : 0;
}
"""


# The Windows host's own cases, over the real src/rt/savedata.c: a Memory Stick root with
# characters outside ASCII (a user name in the per-user path the launcher sets reaches the
# narrow CRT environment in the ANSI code page), a root with a trailing separator, a DELETE or
# ERASE the host refuses part way, and mkdirs given a path shorter than the root. The scratch
# folder is the current directory.
WINDOWS_HARNESS = r"""
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef NTDDI_VERSION
#define NTDDI_VERSION 0x0A000007
#endif
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "recomp.h"
uint8_t *g_mem;
CpuState *s_cpu;
int g_sr_heap_watch_storage;
int g_hle_depth;
volatile int g_sr_vram_read_pending;
void sr_oor(uint32_t a, uint32_t v, int s) { (void)a; (void)v; (void)s; }
void sr_ge_vram_read_prepare(uint32_t address, uint32_t bytes) { (void)address; (void)bytes; }
void sr_ge_vram_write_prepare(uint32_t address, uint32_t bytes) { (void)address; (void)bytes; }
void sr_ge_vram_write_commit(uint32_t address, uint32_t bytes) { (void)address; (void)bytes; }
void sr_heap_note_write(uint32_t a, uint32_t w, uint32_t v, uint32_t p)
    { (void)a; (void)w; (void)v; (void)p; }
void sr_heap_note_bulk_write(uint32_t a, uint32_t w, uint32_t p)
    { (void)a; (void)w; (void)p; }
uint32_t sched_current_uid(void) { return 0; }
uint32_t sr_get_ge_status(void) { return 0; }
atomic_int_least32_t sr_preempt_due;
int (*sr_sched_stop_requested)(void);
void sched_preempt_point(void) {}
int sr_hle_memstick_free_bytes(uint64_t *free_bytes) { *free_bytes = 0x40000000ull; return 1; }
/* src/rt/hle_io.c checks a new save file against the Memory Stick card (#3745); these cases
 * do not fill the card, so every file fits. */
int io_memstick_card_admits(uint64_t old_end, uint64_t new_end, uint64_t *need_clusters,
                            uint64_t *free_clusters) {
    (void)old_end; (void)new_end;
    if (need_clusters) *need_clusters = 0;
    if (free_clusters) *free_clusters = 0;
    return 1;
}
void io_memstick_changed(void) {}
uint64_t sr_savedata_stamp_tick(void) { return 62135596800000000ull + 1000000000ull * 1000000ull; }
int32_t sr_savedata_console_offset_minutes(void) { return 0; }
/* src/rt/replay_checkpoint.c gates user-file writes while a save state loads (#2146); no load
 * runs here. */
void sr_savestate_user_write(const char *what) { (void)what; }
/* src/rt/gui.c says a refused save in a short in-game toast (#4850, #4948); nothing is drawn
 * here. */
void gui_toast(const char *head, const char *text) { (void)head; (void)text; }

/* LIST can ignore a plain file only if its attributes can be read. */
static const wchar_t *denied_attributes;
static DWORD listing_attributes(const wchar_t *path) {
    if (denied_attributes && !wcscmp(path, denied_attributes)) {
        denied_attributes = NULL;  /* A retry would see the file. */
        SetLastError(ERROR_ACCESS_DENIED);
        return INVALID_FILE_ATTRIBUTES;
    }
    return GetFileAttributesW(path);
}
#define GetFileAttributesW listing_attributes
#include "savedata.c"
#undef GetFileAttributesW

#define PARAM 0x08800000u
#define DATA 0x08900000u
#define IDLIST 0x08a00000u
#define ENTRIES 0x08a01000u
#define LIST_NAMES 0x08a20000u
#define SIZE_INFO 0x08a30000u
#define MS_DATA 0x08a31000u
#define ARENA 0x0c000000u

static int g_fail;
#define CHECK(c, ...) do { if (!(c)) { g_fail++; printf("FAIL: "); printf(__VA_ARGS__); \
                                       printf("\n"); } } while (0)

static wchar_t g_base[MAX_PATH];

static void set_guest_string(uint32_t addr, const char *s) {
    for (size_t i = 0; i <= strlen(s); i++) sr_w8(addr + (uint32_t)i, (uint8_t)s[i]);
}

/* As the launcher's child sees it: the wide environment holds the path, and the CRT's narrow
 * copy holds it in the ANSI code page. */
static void set_root(const wchar_t *leaf, wchar_t *out, size_t cap) {
    _snwprintf(out, cap, L"%ls\\%ls", g_base, leaf);
    out[cap - 1] = 0;
    _wputenv_s(L"SR_MEMSTICK", out);
}

static uint32_t run_mode(uint32_t mode, const char *file, const char *data) {
    memset(g_mem - 0x08000000u, 0, ARENA);
    sr_w32(PARAM + SDP_mode, mode);
    set_guest_string(PARAM + SDP_gameName, "ULUS99999");
    set_guest_string(PARAM + SDP_saveName, "SLOT00");
    set_guest_string(PARAM + SDP_fileName, file);
    sr_w32(PARAM + SDP_dataBuf, DATA);
    sr_w32(PARAM + SDP_dataBufSize, 64u);
    if (data) {
        sr_w32(PARAM + SDP_dataSize, (uint32_t)strlen(data));
        for (size_t i = 0; i < strlen(data); i++) sr_w8(DATA + (uint32_t)i, (uint8_t)data[i]);
    }
    return sr_savedata_execute(PARAM);
}

static uint32_t run_explicit_listload(const char *choice, int two_entries) {
    memset(g_mem - 0x08000000u, 0, ARENA);
    sr_w32(PARAM + SDP_mode, SD_LISTLOAD);
    set_guest_string(PARAM + SDP_gameName, "ULUS99999");
    set_guest_string(PARAM + SDP_saveName, choice);
    set_guest_string(PARAM + SDP_fileName, "DATA.BIN");
    sr_w32(PARAM + SDP_dataBuf, DATA);
    sr_w32(PARAM + SDP_dataBufSize, 64u);
    sr_w32(PARAM + SDP_dataSize, 8u);
    set_guest_string(DATA, "SENTINEL");
    sr_w32(PARAM + SDP_saveNameList, LIST_NAMES);
    set_guest_string(LIST_NAMES, "SLOT00");
    if (two_entries) set_guest_string(LIST_NAMES + SAVEDATA_LIST_ENTRY, "SLOT01");
    return sr_savedata_execute(PARAM);
}

static int read_wide(const wchar_t *path, char *out, size_t cap) {
    FILE *f = _wfopen(path, L"rb");
    if (!f) return 0;
    size_t n = fread(out, 1, cap - 1, f);
    out[n] = 0;
    fclose(f);
    return 1;
}

/* Windows host paths (#6050), using the same synthetic save as the Unicode case. */
static void check_long_root(void) {
    wchar_t root[800];
    _snwprintf(root, 800, L"\\\\?\\%ls", g_base);
    while (wcslen(root) < 560u) {
        wcscat(root, L"\\abcdefghijklmnopqrstuvwxyz");
        CHECK(CreateDirectoryW(root, NULL), "create the long parent");
    }
    _wputenv_s(L"SR_MEMSTICK", root + 4);
    wchar_t *wide = sr_vfs_utf8_to_wide_slashes(ms_root(), NULL);
    CHECK(wide && !wcscmp(root, wide), "keep the whole root");
    free(wide);
    CHECK(run_mode(SD_SAVE, "DATA.BIN", "LONG") == 0, "save under a long root");
    CHECK(run_mode(SD_LOAD, "DATA.BIN", NULL) == 0 && MEM_R32(PARAM + SDP_dataSize) == 4u &&
          MEM_R8(DATA) == 'L', "load from a long root");
    char **names = NULL;
    size_t count = 0;
    CHECK(savedata_sorted_names(ms_root(), &names, &count) && count == 1 && !strcmp(names[0], "PSP"),
          "list the save root itself");
    free_names(names, count);
    CHECK(run_mode(SD_DELETE, "DATA.BIN", NULL) == 0, "delete under a long root");

    wchar_t invalid[SR_MS0_ROOT_WIDE_MAX + 1];
    wmemset(invalid, L'x', SR_MS0_ROOT_WIDE_MAX);
    invalid[SR_MS0_ROOT_WIDE_MAX] = 0;
    CHECK(!_wputenv_s(L"SR_MEMSTICK", invalid), "set an overlong root");
    CHECK(!strcmp(ms_root(), "<SR_MEMSTICK unusable>"), "refuse the whole root");
}

static void check_unicode_root(void) {
    wchar_t root[MAX_PATH], file[MAX_PATH];
    char content[64];
    /* An e with an acute accent (in the ANSI code page of Western systems) and two CJK
     * characters (in none of them). */
    set_root(L"ms-José-中文", root, MAX_PATH);
    CHECK(run_mode(SD_SAVE, "DATA.BIN", "UNICODE-SAVE") == 0,
          "a SAVE under a root outside ASCII must succeed");
    _snwprintf(file, MAX_PATH, L"%ls\\PSP\\SAVEDATA\\ULUS99999SLOT00\\DATA.BIN", root);
    file[MAX_PATH - 1] = 0;
    CHECK(read_wide(file, content, sizeof(content)) && !strcmp(content, "UNICODE-SAVE"),
          "the SAVE must land in the configured root, not another folder");
    CHECK(run_mode(SD_SAVE, "DATA.BIN", "SECOND") == 0, "an overwrite under that root must succeed");
    CHECK(run_mode(SD_LOAD, "DATA.BIN", NULL) == 0 && MEM_R32(PARAM + SDP_dataSize) == 6u &&
              MEM_R8(DATA) == 'S',
          "a LOAD under that root must read the save back");
    memset(g_mem - 0x08000000u, 0, ARENA);
    sr_w32(PARAM + SDP_mode, SD_LIST);
    set_guest_string(PARAM + SDP_gameName, "ULUS99999");
    sr_w32(PARAM + SDP_idList, IDLIST);
    sr_w32(IDLIST + 0u, 4u);
    sr_w32(IDLIST + 8u, ENTRIES);
    CHECK(sr_savedata_execute(PARAM) == 0 && MEM_R32(IDLIST + 4u) == 1u &&
              MEM_R8(ENTRIES + 52u) == 'S',
          "a LIST under that root must find the save (%u rows)", (unsigned)MEM_R32(IDLIST + 4u));
    CHECK(run_mode(SD_DELETE, "DATA.BIN", NULL) == 0, "a DELETE under that root must succeed");
    CHECK(_waccess(file, 0) != 0, "the DELETE must remove the save");
}

static void check_trailing_separator_root(void) {
    wchar_t root[MAX_PATH];
    set_root(L"ms-trailing\\", root, MAX_PATH);
    CHECK(run_mode(SD_SAVE, "DATA.BIN", "TRAILING") == 0,
          "a SAVE under a root that ends in a separator must succeed");
    CHECK(run_mode(SD_LOAD, "DATA.BIN", NULL) == 0 && MEM_R8(DATA) == 'T',
          "a LOAD under a root that ends in a separator must read the save back");
}

static void check_load_lookup_windows(void) {
    static const uint32_t modes[] = { SD_LOAD, SD_AUTOLOAD, SD_LISTLOAD, SD_READDATA };
    static const char *const names[] = { "LOAD", "AUTOLOAD", "LISTLOAD", "READDATA" };
    wchar_t root[MAX_PATH], slot[MAX_PATH], held[MAX_PATH], data[MAX_PATH];
    char content[64];
    set_root(L"ms-load-lookup", root, MAX_PATH);
    CHECK(run_mode(SD_SAVE, "DATA.BIN", "ORIGINAL") == 0, "Windows LOAD lookup fixture");
    _snwprintf(slot, MAX_PATH, L"%ls\\PSP\\SAVEDATA\\ULUS99999SLOT00", root);
    _snwprintf(held, MAX_PATH, L"%ls.held", slot);
    _snwprintf(data, MAX_PATH, L"%ls\\DATA.BIN", held);
    slot[MAX_PATH - 1] = held[MAX_PATH - 1] = data[MAX_PATH - 1] = 0;
    CHECK(MoveFileW(slot, held), "Windows LOAD lookup fixture moves the save aside");
    for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
        /* A file at the save-directory name makes its state unknown. The original save stays
         * in held until the obstruction is removed. */
        FILE *blocker = _wfopen(slot, L"wb");
        CHECK(blocker != NULL, "%s Windows obstruction exists", names[i]);
        if (blocker) fclose(blocker);
        uint32_t result = run_mode(modes[i], "DATA.BIN", "SENTINEL");
        CHECK(result == (modes[i] == SD_READDATA ? 0x80110321u : 0x80110305u),
              "%s Windows inaccessible lookup returns access error (0x%08x)", names[i], result);
        CHECK(result != (modes[i] == SD_READDATA ? 0x80110327u : 0x80110307u),
              "%s Windows inaccessible lookup must not offer a replacement SAVE", names[i]);
        int guest_unchanged = MEM_R32(PARAM + SDP_dataSize) == 8u;
        for (int j = 0; j < 8; j++) guest_unchanged &= MEM_R8(DATA + (uint32_t)j) == "SENTINEL"[j];
        CHECK(guest_unchanged, "%s Windows inaccessible lookup leaves guest bytes unchanged", names[i]);
        CHECK(read_wide(data, content, sizeof(content)) && !strcmp(content, "ORIGINAL"),
              "%s Windows inaccessible lookup keeps save bytes", names[i]);
        CHECK(DeleteFileW(slot), "%s Windows obstruction is removed", names[i]);

        result = run_mode(modes[i], "DATA.BIN", "SENTINEL");
        CHECK(result == (modes[i] == SD_READDATA ? 0x80110327u : 0x80110307u),
              "%s Windows absent save returns no data (0x%08x)", names[i], result);
        CHECK(MEM_R32(PARAM + SDP_dataSize) == 8u && MEM_R8(DATA) == 'S',
              "%s Windows absent save leaves guest bytes unchanged", names[i]);
        CHECK(read_wide(data, content, sizeof(content)) && !strcmp(content, "ORIGINAL"),
              "%s Windows absent save keeps save bytes", names[i]);
    }
    CHECK(MoveFileW(held, slot), "Windows LOAD lookup fixture restores the save");
    _snwprintf(data, MAX_PATH, L"%ls\\DATA.BIN", slot);
    data[MAX_PATH - 1] = 0;
    for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
        uint32_t result = run_mode(modes[i], "DATA.BIN", NULL);
        CHECK(result == 0 && MEM_R32(PARAM + SDP_dataSize) == 8u &&
                  MEM_R8(DATA) == 'O' && MEM_R8(DATA + 7u) == 'L',
              "%s Windows recovered lookup loads original bytes (0x%08x)", names[i], result);
        CHECK(read_wide(data, content, sizeof(content)) && !strcmp(content, "ORIGINAL"),
              "%s Windows recovered lookup keeps save bytes", names[i]);
    }

    /* #5893: another program holds the data file, then PARAM.SFO, open with no sharing. */
    for (size_t i = 0; i < 2u * sizeof(modes) / sizeof(modes[0]); i++) {
        const uint32_t held_mode = modes[i / 2u];
        const wchar_t *member = i % 2u ? L"PARAM.SFO" : L"DATA.BIN";
        wchar_t file[MAX_PATH];
        _snwprintf(file, MAX_PATH, L"%ls\\%ls", slot, member);
        file[MAX_PATH - 1] = 0;
        HANDLE holder = CreateFileW(file, GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
        CHECK(holder != INVALID_HANDLE_VALUE, "%s Windows holds %ls", names[i / 2u], member);
        uint32_t result = run_mode(held_mode, "DATA.BIN", "SENTINEL");
        CHECK(result == (held_mode == SD_READDATA ? 0x80110321u : 0x80110305u) &&
                  !memcmp(SR_HOST(DATA), "SENTINEL", 8u),
              "%s Windows with %ls held returns access error (0x%08x)", names[i / 2u], member, result);
        if (holder != INVALID_HANDLE_VALUE) CloseHandle(holder);
        result = run_mode(held_mode, "NOFILE.BIN", NULL);
        CHECK(result == (held_mode == SD_READDATA ? 0x80110329u : 0x80110309u),
              "%s Windows data file that is not there stays missing (0x%08x)", names[i / 2u], result);
        CHECK(run_mode(held_mode, "DATA.BIN", NULL) == 0, "%s Windows loads once %ls is released",
              names[i / 2u], member);
    }

    /* A second, healthy save proves an inaccessible explicit entry need not eclipse another
     * row the game selected. */
    memset(g_mem - 0x08000000u, 0, ARENA);
    sr_w32(PARAM + SDP_mode, SD_SAVE);
    set_guest_string(PARAM + SDP_gameName, "ULUS99999");
    set_guest_string(PARAM + SDP_saveName, "SLOT01");
    set_guest_string(PARAM + SDP_fileName, "DATA.BIN");
    sr_w32(PARAM + SDP_dataBuf, DATA);
    sr_w32(PARAM + SDP_dataSize, 6u);
    set_guest_string(DATA, "SECOND");
    CHECK(sr_savedata_execute(PARAM) == 0, "Windows explicit LISTLOAD second save fixture");
    CHECK(MoveFileW(slot, held), "Windows explicit LISTLOAD moves the first save aside");
    _snwprintf(data, MAX_PATH, L"%ls\\DATA.BIN", held);
    data[MAX_PATH - 1] = 0;
    FILE *blocker = _wfopen(slot, L"wb");
    CHECK(blocker != NULL, "Windows explicit LISTLOAD obstruction exists");
    if (blocker) fclose(blocker);
    uint32_t result = run_explicit_listload("SLOT00", 0);
    CHECK(result == 0x80110305u,
          "Windows LISTLOAD explicit inaccessible entry returns access error (0x%08x)", result);
    CHECK(MEM_R32(PARAM + SDP_dataSize) == 8u && !memcmp(SR_HOST(DATA), "SENTINEL", 8u),
          "Windows LISTLOAD explicit inaccessible entry leaves guest bytes unchanged");
    CHECK(read_wide(data, content, sizeof(content)) && !strcmp(content, "ORIGINAL"),
          "Windows LISTLOAD explicit inaccessible entry keeps save bytes");

    result = run_explicit_listload("SLOT01", 1);
    CHECK(result == 0 && MEM_R32(PARAM + SDP_dataSize) == 6u &&
                  !memcmp(SR_HOST(DATA), "SECOND", 6u),
          "Windows LISTLOAD explicit selection of another present entry loads it (0x%08x)", result);
    CHECK(DeleteFileW(slot), "Windows explicit LISTLOAD obstruction is removed");
    result = run_explicit_listload("SLOT00", 0);
    CHECK(result == 0x80110307u && MEM_R32(PARAM + SDP_dataSize) == 8u &&
                  !memcmp(SR_HOST(DATA), "SENTINEL", 8u),
          "Windows LISTLOAD explicit absent entry returns no data unchanged (0x%08x)", result);
    CHECK(MoveFileW(held, slot), "Windows explicit LISTLOAD restores the first save");
    result = run_explicit_listload("SLOT00", 0);
    CHECK(result == 0 && MEM_R32(PARAM + SDP_dataSize) == 8u &&
                  !memcmp(SR_HOST(DATA), "ORIGINAL", 8u),
          "Windows LISTLOAD explicit recovered entry loads original bytes (0x%08x)", result);
}

/* A request for SLOT00's game with every other field zero; the caller adds its own fields. */
static void begin_request(uint32_t mode, const char *save) {
    memset(g_mem - 0x08000000u, 0, ARENA);
    sr_w32(PARAM + SDP_mode, mode);
    set_guest_string(PARAM + SDP_gameName, "ULUS99999");
    set_guest_string(PARAM + SDP_saveName, save);
    set_guest_string(PARAM + SDP_fileName, "DATA.BIN");
    sr_w32(PARAM + SDP_dataBuf, DATA);
    sr_w32(PARAM + SDP_dataBufSize, 64u);
}

static uint32_t save_slot(const char *save, const char *data) {
    begin_request(SD_SAVE, save);
    sr_w32(PARAM + SDP_dataSize, (uint32_t)strlen(data));
    set_guest_string(DATA, data);
    return sr_savedata_execute(PARAM);
}

static void begin_list(uint32_t mode, const char *first, const char *second) {
    begin_request(mode, "SLOT00");
    sr_w32(PARAM + SDP_saveNameList, LIST_NAMES);
    set_guest_string(LIST_NAMES, first);
    if (second) set_guest_string(LIST_NAMES + SAVEDATA_LIST_ENTRY, second);
}

/* #4164, the other modes, with a file at SLOT00's name and SLOT01 healthy. LIST refuses a
 * failed attribute lookup but skips a confirmed file. SIZES and GETSIZE still report access
 * errors. A row that cannot be looked up is never an empty row, for the in-window list's
 * label or for a LISTSAVE focus. A "<>" LISTLOAD finds only directories, so its case uses
 * ms-listing-junction, which the test prepares: SLOT00 there is a junction to a folder outside the
 * Memory Stick, a directory the listing finds and the contained lookup refuses. */
static void check_listing_lookup_windows(void) {
    wchar_t root[MAX_PATH], slot[MAX_PATH], held[MAX_PATH], data[MAX_PATH], empty_row[MAX_PATH];
    char content[64];
    set_root(L"ms-listing-lookup", root, MAX_PATH);
    CHECK(save_slot("SLOT00", "ORIGINAL") == 0 && save_slot("SLOT01", "SECOND") == 0,
          "Windows listing lookup fixture");
    _snwprintf(slot, MAX_PATH, L"%ls\\PSP\\SAVEDATA\\ULUS99999SLOT00", root);
    _snwprintf(held, MAX_PATH, L"%ls\\PSP\\SAVEDATA\\ULUS99999EARLY", root);
    _snwprintf(data, MAX_PATH, L"%ls\\DATA.BIN", held);
    _snwprintf(empty_row, MAX_PATH, L"%ls\\PSP\\SAVEDATA\\ULUS99999SLOT02\\DATA.BIN", root);
    slot[MAX_PATH - 1] = held[MAX_PATH - 1] = data[MAX_PATH - 1] = empty_row[MAX_PATH - 1] = 0;
    CHECK(MoveFileW(slot, held), "Windows listing lookup fixture moves the save aside");
    FILE *blocker = _wfopen(slot, L"wb");
    CHECK(blocker != NULL, "Windows listing lookup obstruction exists");
    if (blocker) fclose(blocker);

    begin_list(SD_LISTLOAD, "SLOT00", "SLOT01");
    SaveListEntry rows[4];
    uint32_t list_mode = 0;
    int focus = -1;
    int count = sr_savedata_list_rows(PARAM, 0x600u, &list_mode, rows, 4, &focus);
    CHECK(count == 2 && !strcmp(rows[0].name, "SLOT00") && rows[0].exists &&
              !strcmp(rows[0].when, "Unavailable") && rows[1].exists,
          "Windows in-window LISTLOAD row that cannot be looked up is shown as unavailable, not "
          "empty (%d rows, exists %d, when '%s')", count, count > 0 ? rows[0].exists : -1,
          count > 0 ? rows[0].when : "");

    begin_request(SD_LIST, "");
    sr_w32(PARAM + SDP_idList, IDLIST);
    sr_w32(IDLIST + 0u, 3u);
    sr_w32(IDLIST + 4u, 0xa5a5a5a5u);
    sr_w32(IDLIST + 8u, ENTRIES);
    uint8_t untouched[3 * SAVEDATA_IDLIST_ENTRY];
    memset(untouched, 0xa5, sizeof(untouched));
    memcpy(SR_HOST(ENTRIES), untouched, sizeof(untouched));
    denied_attributes = slot;
    uint32_t result = sr_savedata_execute(PARAM);
    CHECK(!denied_attributes, "Windows LIST reached the failed attribute lookup");
    denied_attributes = NULL;
    CHECK(result == 0x80110305u && MEM_R32(IDLIST + 4u) == 0xa5a5a5a5u &&
              !memcmp(SR_HOST(ENTRIES), untouched, sizeof(untouched)),
          "Windows LIST with an inaccessible save returns access error, idList unchanged "
          "(0x%08x, %u rows)", result, (unsigned)MEM_R32(IDLIST + 4u));
    result = sr_savedata_execute(PARAM);
    CHECK(result == 0 && MEM_R32(IDLIST + 4u) == 2u &&
              !memcmp(SR_HOST(ENTRIES + 52u), "EARLY", 6u) &&
              !memcmp(SR_HOST(ENTRIES + SAVEDATA_IDLIST_ENTRY + 52u), "SLOT01", 7u) &&
              !memcmp(SR_HOST(ENTRIES + 2u * SAVEDATA_IDLIST_ENTRY), untouched,
                      SAVEDATA_IDLIST_ENTRY),
          "Windows LIST skips a plain file and lists both saves (0x%08x, %u rows)",
          result, (unsigned)MEM_R32(IDLIST + 4u));

    begin_request(SD_SIZES, "SLOT00");
    sr_w32(PARAM + SDP_msData, MS_DATA);
    set_guest_string(MS_DATA, "ULUS99999");
    set_guest_string(MS_DATA + 16u, "SLOT00");
    sr_w32(MS_DATA + 36u, 0xa5a5a5a5u);
    result = sr_savedata_execute(PARAM);
    CHECK(result == 0x801103c5u && MEM_R32(MS_DATA + 36u) == 0xa5a5a5a5u,
          "Windows SIZES of an inaccessible save returns access error, msData unchanged (0x%08x)",
          result);

    begin_request(SD_GETSIZE, "SLOT00");
    sr_w32(PARAM + SDP_sizeInfo, SIZE_INFO);
    sr_w32(SIZE_INFO + 16u, 0xa5a5a5a5u);
    result = sr_savedata_execute(PARAM);
    CHECK(result == 0x80110321u && MEM_R32(SIZE_INFO + 16u) == 0xa5a5a5a5u,
          "Windows GETSIZE of an inaccessible save returns access error, sizeInfo unchanged "
          "(0x%08x)", result);

    begin_list(SD_LISTSAVE, "SLOT00", "SLOT02");
    sr_w32(PARAM + SDP_dataSize, 7u);
    set_guest_string(DATA, "NEWDATA");
    sr_w32(PARAM + SDP_focus, FOCUS_FIRSTEMPTY);
    result = sr_savedata_execute(PARAM);
    CHECK(result == 0 && read_wide(empty_row, content, sizeof(content)) &&
              !strcmp(content, "NEWDATA"),
          "Windows LISTSAVE first-empty focus saves to the empty row, not the inaccessible one "
          "(0x%08x)", result);
    sr_w32(PARAM + SDP_focus, FOCUS_NAME);
    result = sr_savedata_execute(PARAM);
    CHECK(read_wide(data, content, sizeof(content)) && !strcmp(content, "ORIGINAL"),
          "Windows LISTSAVE onto the inaccessible row keeps the save's bytes (0x%08x)", result);
    CHECK(DeleteFileW(slot), "Windows listing lookup obstruction is removed");
    CHECK(MoveFileW(held, slot), "Windows listing lookup fixture restores the save");

    begin_request(SD_LIST, "");
    sr_w32(PARAM + SDP_idList, IDLIST);
    sr_w32(IDLIST + 0u, 8u);
    sr_w32(IDLIST + 8u, ENTRIES);
    result = sr_savedata_execute(PARAM);
    CHECK(result == 0 && MEM_R32(IDLIST + 4u) == 3u,
          "Windows LIST recovered lookup lists every save (0x%08x, %u rows)", result,
          (unsigned)MEM_R32(IDLIST + 4u));

    set_root(L"ms-listing-junction", root, MAX_PATH);
    CHECK(save_slot("SLOT01", "SECOND") == 0, "Windows junction fixture saves SLOT01");
    begin_list(SD_LISTLOAD, "<>", NULL);
    set_guest_string(PARAM + SDP_saveName, "");
    sr_w32(PARAM + SDP_dataSize, 8u);
    set_guest_string(DATA, "SENTINEL");
    result = sr_savedata_execute(PARAM);
    CHECK(result == 0x80110305u,
          "Windows LISTLOAD \"<>\" inaccessible entry returns access error (0x%08x)", result);
    CHECK(MEM_R32(PARAM + SDP_dataSize) == 8u && !memcmp(SR_HOST(DATA), "SENTINEL", 8u),
          "Windows LISTLOAD \"<>\" inaccessible entry leaves guest bytes unchanged");
    /* LIST still leaves a link out of the Memory Stick out, and lists the real save. */
    begin_request(SD_LIST, "");
    sr_w32(PARAM + SDP_idList, IDLIST);
    sr_w32(IDLIST + 0u, 8u);
    sr_w32(IDLIST + 8u, ENTRIES);
    result = sr_savedata_execute(PARAM);
    CHECK(result == 0 && MEM_R32(IDLIST + 4u) == 1u && !memcmp(SR_HOST(ENTRIES + 52u), "SLOT01", 7u),
          "Windows LIST leaves the junction out and lists the real save (0x%08x, %u rows)", result,
          (unsigned)MEM_R32(IDLIST + 4u));
}

/* LIST may report an absent SAVEDATA folder as empty. It must leave the
 * caller's count and both output rows alone if the stick cannot be read. */
static void check_list_root_windows(void) {
    static const struct { const wchar_t *leaf; int refused; } cases[] = {
        {L"fresh", 0}, {L"no-savedata", 0}, {L"empty", 0}, {L"missing-parent\\stick", 1},
        {L"file-root", 1}, {L"file-psp", 1}, {L"file-savedata", 1},
    };
    wchar_t root[MAX_PATH];
    uint8_t sentinel[2 * 72];
    memset(sentinel, 0xa5, sizeof(sentinel));
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        set_root(cases[i].leaf, root, MAX_PATH);
        begin_request(SD_LIST, "");
        sr_w32(PARAM + SDP_idList, IDLIST);
        sr_w32(IDLIST, 2u);
        sr_w32(IDLIST + 4u, 0xa5a5a5a5u);
        sr_w32(IDLIST + 8u, ENTRIES);
        memcpy(SR_HOST(ENTRIES), sentinel, sizeof(sentinel));
        uint32_t result = sr_savedata_execute(PARAM);
        CHECK(result == (cases[i].refused ? 0x80110305u : 0u) &&
                  MEM_R32(IDLIST + 4u) == (cases[i].refused ? 0xa5a5a5a5u : 0u) &&
                  !memcmp(SR_HOST(ENTRIES), sentinel, sizeof(sentinel)),
              "Windows LIST root %ls (result 0x%08x, count %u)", cases[i].leaf, result,
              (unsigned)MEM_R32(IDLIST + 4u));
    }
    /* A successful retry must still be able to return actual entries. */
    set_root(L"empty", root, MAX_PATH);
    CHECK(save_slot("SLOT00", "RECOVERED") == 0, "Windows LIST recovery fixture");
    begin_request(SD_LIST, "");
    sr_w32(PARAM + SDP_idList, IDLIST);
    sr_w32(IDLIST, 2u);
    sr_w32(IDLIST + 8u, ENTRIES);
    uint32_t result = sr_savedata_execute(PARAM);
    CHECK(result == 0 && MEM_R32(IDLIST + 4u) == 1u && !memcmp(SR_HOST(ENTRIES + 52u), "SLOT00", 7u),
          "Windows LIST recovers after root error (0x%08x)", result);
}

static void check_refused_deletions(void) {
    wchar_t root[MAX_PATH], path[MAX_PATH];
    char content[64];
    set_root(L"ms-delete", root, MAX_PATH);
    CHECK(run_mode(SD_SAVE, "DATA.BIN", "KEEP") == 0, "DELETE fixture");
    _snwprintf(path, MAX_PATH, L"%ls\\PSP\\SAVEDATA\\ULUS99999SLOT00\\SUBDIR", root);
    path[MAX_PATH - 1] = 0;
    CHECK(CreateDirectoryW(path, NULL), "DELETE fixture folder");
    uint32_t result = run_mode(SD_DELETE, "DATA.BIN", NULL);
    CHECK(result == 0x80110345u, "a DELETE the host cannot finish is DELETE_ACCESS_ERROR, got 0x%08x",
          (unsigned)result);
    result = run_mode(SD_DELETEDATA, "DATA.BIN", NULL);
    CHECK(result == 0x80110321u, "a DELETEDATA the host cannot finish is RW_NO_MEMSTICK, got 0x%08x",
          (unsigned)result);
    CHECK(GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES, "a failed DELETE keeps the save");

    set_root(L"ms-erase", root, MAX_PATH);
    CHECK(run_mode(SD_SAVE, "DATA.BIN", "KEEP") == 0, "ERASE fixture");
    _snwprintf(path, MAX_PATH, L"%ls\\PSP\\SAVEDATA\\ULUS99999SLOT00\\DATA.BIN", root);
    path[MAX_PATH - 1] = 0;
    /* Another program holds the file without delete sharing, so the host refuses the deletion. */
    HANDLE held = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    CHECK(held != INVALID_HANDLE_VALUE, "ERASE fixture handle");
    result = run_mode(SD_ERASE, "DATA.BIN", NULL);
    if (held != INVALID_HANDLE_VALUE) CloseHandle(held);
    CHECK(result == 0x80110321u, "an ERASE the host refuses is RW_NO_MEMSTICK, got 0x%08x",
          (unsigned)result);
    CHECK(read_wide(path, content, sizeof(content)) && !strcmp(content, "KEEP"),
          "the file a refused ERASE names is kept");
}

/* mkdirs given a path shorter than the root, ending right before an inaccessible page: it must
 * refuse the path without reading past its terminator. */
static void check_mkdirs_short_path(void) {
    wchar_t root[MAX_PATH];
    set_root(L"ms-mkdirs-root-longer-than-the-path", root, MAX_PATH);
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    uint8_t *pages = (uint8_t *)VirtualAlloc(NULL, 2u * si.dwPageSize, MEM_RESERVE | MEM_COMMIT,
                                             PAGE_READWRITE);
    DWORD old = 0;
    CHECK(pages && VirtualProtect(pages + si.dwPageSize, si.dwPageSize, PAGE_NOACCESS, &old),
          "guard page fixture");
    if (!pages) return;
    char *shortp = (char *)pages + si.dwPageSize - 2u;
    shortp[0] = 'x';
    shortp[1] = '\0';
    CHECK(mkdirs(shortp) == 0, "mkdirs must refuse a path that does not start with the root");
    VirtualFree(pages, 0, MEM_RELEASE);
}

""" + LISTDELETE_CASES + r"""
int main(int argc, char **argv) {
    if (argc != 2) return 2;
    uint8_t *arena = (uint8_t *)calloc(1, ARENA);
    if (!arena) return 2;
    g_mem = arena + 0x08000000u;
    if (!GetCurrentDirectoryW(MAX_PATH, g_base)) return 2;
    if (!strcmp(argv[1], "unicode")) check_unicode_root();
    else if (!strcmp(argv[1], "long")) check_long_root();
    else if (!strcmp(argv[1], "trailing")) check_trailing_separator_root();
    else if (!strcmp(argv[1], "list-root")) check_list_root_windows();
    else if (!strcmp(argv[1], "load-lookup")) check_load_lookup_windows();
    else if (!strcmp(argv[1], "listing-lookup")) check_listing_lookup_windows();
    else if (!strcmp(argv[1], "listdelete-lookup")) check_listdelete_lookup();
    else if (!strcmp(argv[1], "deletions")) check_refused_deletions();
    else if (!strcmp(argv[1], "mkdirs")) check_mkdirs_short_path();
    else { free(arena); return 2; }
    printf(g_fail ? "windows_selftest: %d FAILURE(S)\n" : "windows_selftest: OK\n", g_fail);
    free(arena);
    return g_fail ? 1 : 0;
}
"""


#: What savedata.c reads an encrypted save with (#2577): PGD_CRYPTO_SRCS and the reader under it.
SAVECRYPT_SOURCES = tuple(
    ROOT / "src" / "core" / (name + ".c")
    for name in ("nk_psp_savecrypt", "nk_psp_crypto", "nk_psp_keystore", "nk_psp_builtin_keys", "nk_psp_aes",
                 "nk_psp_sha1", "nk_psp_ec", "nk_psp_kirk", "nk_psp_amctrl", "nk_json"))


@functools.lru_cache(maxsize=1)
def _savecrypt_objects():
    """SAVECRYPT_SOURCES as objects, compiled once: every harness here and each mutant links them."""
    held = scratch_dir.TemporaryDirectory(prefix="savecrypt_objects_")
    build = subprocess.run([CC, "-std=gnu11", "-O1", "-I", str(ROOT / "src" / "core"), "-c",
                            *map(str, SAVECRYPT_SOURCES)], capture_output=True, text=True, cwd=held.name)
    if build.returncode != 0:
        raise AssertionError("the encrypted save reader failed to build:\n" + build.stderr[-5000:])
    return held, tuple(str(Path(held.name) / (source.stem + ".o")) for source in SAVECRYPT_SOURCES)


def savecrypt_objects():
    return _savecrypt_objects()[1]


def _build_windows(tmp, savedata_override=None):
    harness = Path(tmp) / "savedata_windows_selftest.c"
    harness.write_text(WINDOWS_HARNESS, encoding="utf-8", newline="\n")
    if savedata_override is not None:
        (Path(tmp) / "savedata.c").write_text(savedata_override, encoding="utf-8", newline="\n")
    exe = Path(tmp) / "savedata_windows_selftest.exe"
    rt = ROOT / "src" / "rt"
    build = subprocess.run(
        [CC, "-std=c11", "-O1", "-I", str(tmp), "-I", str(rt), "-I", str(ROOT / "src" / "core"),
         "-o", str(exe), str(harness), str(ROOT / "src" / "core" / "nk_shared_helpers.c"),
         *savecrypt_objects(), str(rt / "debug.c"), str(rt / "watchpoints_file.c")],
        capture_output=True, text=True)
    if build.returncode != 0:
        raise AssertionError("savedata Windows harness failed to build:\n" + build.stderr[-5000:])
    return str(exe)


def _build(tmp, savedata_override=None, seam_override=None, hooks=False,
           unsupported=False, order=False, inject=False, fat=False, sfo_alloc=False,
           load_lookup=False):
    harness = Path(tmp) / "savedata_security_selftest.c"
    harness.write_text(SECURITY_HARNESS, encoding="utf-8", newline="\n")
    if savedata_override is not None:
        (Path(tmp) / "savedata.c").write_text(savedata_override, encoding="utf-8", newline="\n")
    if seam_override is not None:
        (Path(tmp) / "vfs_contained.h").write_text(seam_override, encoding="utf-8", newline="\n")
    exe = Path(tmp) / ("savedata_security_selftest.exe" if os.name == "nt" else "savedata_security_selftest")
    rt = ROOT / "src" / "rt"
    flags = [CC, "-std=c11", "-O1"] + POSIX_PROFILE
    if fat:
        flags.append("-DSR_CD_TEST_FAT")
    if hooks:
        flags.append("-DSR_CD_TEST_HOOKS")
    if sfo_alloc:
        flags.append("-DSFO_ALLOC_CASES")
    if os.environ.get("NK_SAVEDATA_SANITIZE") == "1":
        # A one-off proof that no case or mutant reaches its assertion through undefined behaviour:
        # with ASAN_OPTIONS/UBSAN_OPTIONS exit codes other than 1, a sanitizer report is FAILED(n),
        # never a kill.
        flags += ["-fsanitize=address,undefined", "-fno-sanitize-recover=undefined",
                  "-fno-omit-frame-pointer"]
    if order:
        flags += ["-DORDER_INSTRUMENTED", "-Wl,--wrap=openat", "-Wl,--wrap=fstat",
                  "-Wl,--wrap=ftruncate", "-Wl,--wrap=fdopen", "-Wl,--wrap=close"]
    if inject:
        flags += ["-DINJECT_INSTRUMENTED"] + [
            "-Wl,--wrap=" + name
            for name in ("openat", "fwrite", "fflush", "fsync", "fclose", "renameat",
                         "unlinkat", "futimens")]
    if load_lookup:
        flags += ["-DLOAD_LOOKUP_FAULT", "-Wl,--wrap=openat"]
    if unsupported:
        flags += ["-DSR_CD_FORCE_UNSUPPORTED_BACKEND", "-DSR_CD_ALLOW_UNSUPPORTED_HOST"]
    flags += ["-I", str(tmp), "-I", str(rt), "-I", str(ROOT / "src" / "core"),
              "-o", str(exe), str(harness), str(ROOT / "src" / "core" / "nk_shared_helpers.c"),
              *savecrypt_objects(), str(rt / "debug.c"), str(rt / "watchpoints_file.c")]
    build = subprocess.run(flags, capture_output=True, text=True)
    if build.returncode != 0:
        raise AssertionError("savedata security harness failed to build:\n" + build.stderr[-5000:])
    return str(exe)


def _run(exe, *args, timeout=10):
    try:
        return subprocess.run([exe, *args], capture_output=True, text=True, timeout=timeout)
    except subprocess.TimeoutExpired:
        return None


def _assert_listing_lookup_logged(test, stderr):
    """Each mode of the listing lookup cases names the save it could not look up (#4164), and
    the LISTSAVE focus rows are the ones the cases expect."""
    for line in ("savedata: LOAD LISTLOAD PSP/SAVEDATA/ULUS99999SLOT00 lookup failed",
                 "savedata: list row PSP/SAVEDATA/ULUS99999SLOT00 lookup failed",
                 "savedata: LIST refused: PSP/SAVEDATA/ULUS99999SLOT00 lookup failed",
                 "savedata: SIZES PSP/SAVEDATA/ULUS99999SLOT00 lookup failed",
                 "savedata: GETSIZE PSP/SAVEDATA/ULUS99999SLOT00 lookup failed",
                 "savedata: LISTSAVE list of 2 rows, focus 7: selects row 1 'SLOT02'",
                 "savedata: LISTSAVE list of 2 rows, focus 0: selects row 0 'SLOT00'; "
                 "the save it replaces is kept"):
        test.assertIn(line, stderr)


# A mutant runs the same harness as the production cases, with a budget that a loaded runner cannot
# spuriously exceed; the slowest mutant (an unbounded, wrapping GETSIZE count) needs a few seconds.
MUTANT_TIMEOUT = 60


def _mutant_outcome(run, expected):
    """Classify one mutant run; only ``KILLED`` is a kill (AGENTS.md section 6).

    A kill is the harness's own failure exit (1) with the CHECK message the mutant exists to trip.
    A timeout, a crash, a setup exit (2) or a failure for another reason proves nothing about the
    defect the mutant injects, so each is reported as itself and fails the matrix.
    """
    if run is None:
        return "TIMEOUT"
    if run.returncode == 0:
        return "SURVIVED"
    if run.returncode != 1:
        return f"FAILED({run.returncode})"
    if "FAIL: " + expected not in run.stdout:
        return "WRONG_REASON"
    return "KILLED"


class TestMutantOutcome(unittest.TestCase):
    """Only the harness's failure exit with the named CHECK counts as a kill."""

    @staticmethod
    def _proc(returncode, stdout=""):
        return subprocess.CompletedProcess(["harness"], returncode, stdout, "")

    def test_only_the_named_check_failure_is_a_kill(self):
        expected = "final symlink LOAD must fail closed"
        failed = "FAIL: final symlink LOAD must fail closed\nsecurity_selftest: 1 FAILURE(S)\n"
        self.assertEqual(_mutant_outcome(self._proc(1, failed), expected), "KILLED")
        self.assertEqual(_mutant_outcome(None, expected), "TIMEOUT")
        self.assertEqual(_mutant_outcome(self._proc(0, "security_selftest: OK\n"), expected), "SURVIVED")
        self.assertEqual(_mutant_outcome(self._proc(-11), expected), "FAILED(-11)")
        self.assertEqual(_mutant_outcome(self._proc(2), expected), "FAILED(2)")
        other = "FAIL: ordinary SAVE must succeed\nsecurity_selftest: 1 FAILURE(S)\n"
        self.assertEqual(_mutant_outcome(self._proc(1, other), expected), "WRONG_REASON")


class TestSavedataSecurityShape(unittest.TestCase):
    # Every savedata function that opens a file: its marker and the text that follows it.
    STORAGE_OPENS = (("static int sd_write_new", "/* Rename `from` to `to`"),
                     ("static int sd_content", "/* Create `name` exclusively"),
                     ("static int host_read_file", "/* One regular file's size"),
                     ("static int host_file_stat", "/* A whole regular file read"),
                     ("static int host_read_whole", "static int cmp_names"))

    def test_posix_storage_uses_the_contained_descriptor_open(self):
        text = SAVEDATA_C.read_text(encoding="utf-8")
        for marker, end in self.STORAGE_OPENS:
            code = text[text.index(marker):text.index(end, text.index(marker))]
            posix = code.split("SR_CD_BACKEND_POSIX_AT", 1)[1]
            self.assertIn("sr_cd_open_file", posix, marker)
            self.assertNotIn("fopen(", posix, marker)
        posix = SEAM_H.read_text(encoding="utf-8")
        self.assertIn("openat", posix)
        self.assertIn("O_NOFOLLOW", posix)
        self.assertIn("fdopen", posix)

    def test_getsize_preflights_nested_output_and_entry_spans(self):
        text = SAVEDATA_C.read_text(encoding="utf-8")
        start = text.index("static int validate_getsize_entries")
        code = text[start:text.index("/* ---- list selection (#1387)", start)]
        self.assertIn("SAVEDATA_SIZE_INFO_BYTES", code)
        self.assertIn("sr_guest_span_readable(si", code)
        self.assertIn("sr_guest_span_writable(si", code)
        self.assertIn("validate_getsize_entries", code)
        self.assertIn("sr_size_mul_ok", code)
        self.assertNotIn("pSec + i * 24u", code)
        self.assertNotIn("pNorm + i * 24u", code)

    def test_windows_storage_branch_keeps_verified_handle_path(self):
        text = SAVEDATA_C.read_text(encoding="utf-8")
        for marker, end in self.STORAGE_OPENS:
            code = text[text.index(marker):text.index(end, text.index(marker))]
            windows = code.split("#ifdef _WIN32", 1)[1].split("#el", 1)[0]
            self.assertTrue("sr_vfs_open_contained_utf8" in windows or "sd_win_open(" in windows, marker)
            self.assertNotIn("fopen(", windows, marker)
        # sd_win_open is the transaction's own verified open: OPEN -> HANDLE -> FINAL PATH VERIFY,
        # through the opener it shares with the Memory Stick VFS (src/rt/vfs_path.h).
        start = text.index("static int sd_win_open")
        opener = text[start:text.index("static int sd_win_not_found", start)]
        self.assertIn("sr_vfs_open_verified_wide(", opener)
        self.assertIn("d->canonical_root", opener)
        vfs_path = (ROOT / "src" / "rt" / "vfs_path.h").read_text(encoding="utf-8")
        start = vfs_path.index("static inline HANDLE sr_vfs_open_verified_wide")
        shared = vfs_path[start:vfs_path.index("\n}\n", start)]
        self.assertIn("CreateFileW(", shared)
        self.assertIn("sr_vfs_handle_is_contained(h, canonical_root)", shared)
        self.assertIn("nNumberOfLinks != 1", shared)


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
class TestSavedataSecurityProduction(unittest.TestCase):
    @unittest.skipIf(os.name == "nt", "FAT adapter uses the POSIX fixture filesystem")
    def test_fat_save_list_load_and_delete(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = _build(tmp, fat=True)
            result = _run(exe, "fat", str(Path(tmp) / "stick"))
            self.assertIsNotNone(result)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("SAVEDATA_SD_METADATA_NOT_DURABLE", result.stderr)

    @unittest.skipIf(os.name == "nt", "FAT adapter uses the POSIX fixture filesystem")
    def test_fat_list_overwrites_lock_and_rollback(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = _build(tmp, fat=True)
            for case in ("fat-list", "fat-lock", "fat-rollback"):
                with self.subTest(case=case):
                    result = _run(exe, case, str(Path(tmp) / case), timeout=MUTANT_TIMEOUT)
                    self.assertIsNotNone(result, case + " timed out")
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr[-4000:])
                    self.assertIn("security_selftest: OK", result.stdout)

    @unittest.skipIf(os.name == "nt", "the one-shot openat fault runs in the WSL POSIX lane")
    def test_listsave_keeps_the_intervening_save_when_confirmation_lookup_fails(self):
        with scratch_dir.TemporaryDirectory(prefix="savedata_listsave_") as tmp:
            exe = _build(tmp, load_lookup=True)
            root = Path(tmp) / "stick"
            run = _run(exe, "listsave-recheck", str(root))
            self.assertIsNotNone(run, "LISTSAVE recheck timed out")
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertNotIn("SKIP", run.stdout)
            saves = root / "PSP" / "SAVEDATA"
            slot = saves / "ULUS99999SLOT00"
            kept = ".nakagawa-kept-replaced-DATA.BIN"
            self.assertEqual((slot / "DATA.BIN").read_bytes(), b"NEWDATA")
            self.assertEqual((saves / "ULUS99999SLOT01" / "DATA.BIN").read_bytes(), b"SECOND")
            self.assertTrue((slot / kept).is_file(), "LISTSAVE lost the intervening save")
            self.assertEqual((slot / kept).read_bytes(), b"ORIGINAL")
            self.assertIn(f"as {kept} (the version a save replaced that nobody was shown)", run.stderr)

    @unittest.skipIf(os.name == "nt", "POSIX descriptor cases run in the WSL POSIX lane")
    def test_posix_open_and_symlink_regressions(self):
        with scratch_dir.TemporaryDirectory(prefix="savedata_open_") as tmp:
            exe = _build(tmp, hooks=True)
            run = _run(exe, "open", tmp)
            self.assertIsNotNone(run, "POSIX open selftest timed out")
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("security_selftest: OK", run.stdout)

    @unittest.skipIf(os.name == "nt", "write-order instrumentation runs in the WSL POSIX lane")
    def test_write_order_regressions(self):
        with scratch_dir.TemporaryDirectory(prefix="savedata_order_") as tmp:
            exe = _build(tmp, order=True)
            run = _run(exe, "order", tmp)
            self.assertIsNotNone(run, "write-order selftest timed out")
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("security_selftest: OK", run.stdout)

    @unittest.skipIf(os.name == "nt", "atomic-save production harness runs in the WSL POSIX lane")
    def test_atomic_save_and_oversized_load_regressions(self):
        with scratch_dir.TemporaryDirectory(prefix="savedata_atomic_") as tmp:
            exe = _build(tmp)
            run = _run(exe, "atomic", tmp)
            self.assertIsNotNone(run, "atomic-save selftest timed out")
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("security_selftest: OK", run.stdout)

    @unittest.skipIf(os.name == "nt", "the preemption SAVE harness runs in the WSL POSIX lane")
    def test_a_thread_due_during_a_save_runs_before_the_save_publishes(self):
        """Also: no re-entry while parked, a stop waits for it, an ended thread frees it."""
        with scratch_dir.TemporaryDirectory(prefix="savedata_preempt_") as tmp:
            exe = _build(tmp)
            run = _run(exe, "preempt", tmp)
            self.assertIsNotNone(run, "preemption SAVE selftest timed out")
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("security_selftest: OK", run.stdout)
            self.assertNotIn("SKIP", run.stdout)
            # A held stop and its expiry are named, once each (the stop-window cell).
            held = "savedata: the stop waits for a SAVE parked at a preemption point, up to 5000000 us"
            expired = "savedata: the stop window passed with the SAVE still parked"
            self.assertEqual(run.stderr.count(held), 1, run.stderr)
            self.assertEqual(run.stderr.count(expired), 1, run.stderr)
            self.assertEqual(run.stderr.count("savedata: guest thread 0x101 ended inside a SAVE"), 1,
                             run.stderr)

    @unittest.skipIf(os.name == "nt", "failure injection runs in the WSL POSIX lane")
    def test_every_failed_save_operation_keeps_the_previous_save(self):
        with scratch_dir.TemporaryDirectory(prefix="savedata_inject_") as tmp:
            exe = _build(tmp, inject=True)
            run = _run(exe, "inject", tmp, timeout=60)
            self.assertIsNotNone(run, "failure-injection selftest timed out")
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("security_selftest: OK", run.stdout)
            self.assertNotIn("SKIP", run.stdout)

    @unittest.skipIf(os.name == "nt", "the POSIX savedata edge cases run in the WSL POSIX lane")
    def test_trailing_separator_root_and_refused_deletions(self):
        """A root spelled "memstick/" still saves; a DELETE or ERASE the host refuses is an
        access error, never "no save data"."""
        with scratch_dir.TemporaryDirectory(prefix="savedata_edges_") as tmp:
            exe = _build(tmp)
            run = _run(exe, "edges", tmp)
            self.assertIsNotNone(run, "savedata edge-case selftest timed out")
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("security_selftest: OK", run.stdout)
            # A read-only save directory does not stop root, so under root the refused ERASE is
            # the harness's one named skip, recorded here as a skipped subtest.
            as_root = os.geteuid() == 0
            erase_skip = "SKIP: read-only-directory ERASE fixture does not apply to root"
            self.assertEqual([line for line in run.stdout.splitlines() if "SKIP" in line],
                             [erase_skip] if as_root else [], run.stdout)
            # Each refused deletion is reported without SR_DLGLOG.
            backend = "[posix-descriptor-relative] failed"
            self.assertIn("savedata: DELETE PSP/SAVEDATA/ULUS99999SLOT00 " + backend, run.stderr)
            with self.subTest("refused ERASE"):
                if as_root:
                    self.skipTest(erase_skip)
                self.assertIn("savedata: ERASE PSP/SAVEDATA/ULUS99999SLOT00/DATA.BIN " + backend,
                              run.stderr)

    @unittest.skipIf(os.name == "nt", "the descriptor lookup fault runs in the WSL POSIX lane")
    def test_load_family_distinguishes_absent_from_inaccessible_and_recovers(self):
        with scratch_dir.TemporaryDirectory(prefix="savedata_load_lookup_") as tmp:
            exe = _build(tmp, load_lookup=True)
            run = _run(exe, "load-lookup", tmp)
            self.assertIsNotNone(run, "LOAD lookup selftest timed out")
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("security_selftest: OK", run.stdout)
            for mode in ("LOAD", "AUTOLOAD", "LISTLOAD", "READDATA"):
                self.assertIn("savedata: LOAD " + mode + " PSP/SAVEDATA/ULUS99999SLOT00 "
                              "lookup failed", run.stderr)
            self.assertGreaterEqual(run.stderr.count("savedata: LOAD LISTLOAD "
                                                     "PSP/SAVEDATA/ULUS99999SLOT00 lookup failed"), 2)

    @unittest.skipIf(os.name == "nt", "the descriptor lookup fault runs in the WSL POSIX lane")
    def test_listing_modes_never_report_an_inaccessible_save_as_absent(self):
        """#4164: a "<>" LISTLOAD, LIST, SIZES, GETSIZE and the LISTSAVE and in-window list rows
        treat a save whose lookup fails as unavailable, never as absent or empty."""
        with scratch_dir.TemporaryDirectory(prefix="savedata_listing_lookup_") as tmp:
            exe = _build(tmp, load_lookup=True)
            run = _run(exe, "listing-lookup", tmp)
            self.assertIsNotNone(run, "listing lookup selftest timed out")
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("security_selftest: OK", run.stdout)
            self.assertNotIn("SKIP", run.stdout)
            _assert_listing_lookup_logged(self, run.stderr)

    def _run_listdelete_case(self, exe, root, case):
        saves = root / "PSP" / "SAVEDATA"
        first, second = saves / "ULUS99999SLOT00", saves / "ULUS99999SLOT01"
        for slot, data in ((first, b"ORIGINAL"), (second, b"SECOND")):
            slot.mkdir(parents=True)
            (slot / "DATA.BIN").write_bytes(data)
        run = subprocess.run([exe, case], cwd=root.parent, capture_output=True, text=True,
                             env=dict(os.environ, SR_MEMSTICK=str(root)), timeout=30)
        self.assertTrue((first / "DATA.BIN").is_file(), run.stdout + run.stderr)
        self.assertEqual((first / "DATA.BIN").read_bytes(), b"ORIGINAL")
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        self.assertFalse(second.exists())
        return run

    def test_listdelete_keeps_but_refuses_an_unavailable_row(self):
        with scratch_dir.TemporaryDirectory(prefix="savedata_listdelete_") as tmp:
            exe = _build_windows(tmp) if os.name == "nt" else _build(tmp, load_lookup=True)
            run = self._run_listdelete_case(exe, Path(tmp) / "ms-listdelete", "listdelete-lookup")
            refusal = "LISTDELETE refused: PSP/SAVEDATA/ULUS99999SLOT00 was unavailable"
            self.assertGreaterEqual(run.stderr.count(refusal), 5, run.stderr)

    @unittest.skipIf(os.name == "nt", "the one-shot descriptor lookup fault runs in the WSL POSIX lane")
    def test_listdelete_repeated_name_after_one_failed_lookup(self):
        with scratch_dir.TemporaryDirectory(prefix="savedata_repeat_") as tmp:
            exe = _build(tmp, load_lookup=True)
            for case in ("repeat-selector", "repeat-window"):
                with self.subTest(case=case):
                    self._run_listdelete_case(exe, Path(tmp) / case, case)

    @unittest.skipIf(os.name == "nt", "the POSIX savedata bounds cases run in the WSL POSIX lane")
    def test_guest_bounds_name_sizes_list_links_and_large_sfo(self):
        """fileName stops at its 13-byte field, SIZES does not wrap near 4 GiB, LIST leaves out a
        link to a folder outside the Memory Stick, and a PARAM.SFO over 4 GiB is refused."""
        with scratch_dir.TemporaryDirectory(prefix="savedata_bounds_") as tmp:
            exe = _build(tmp)
            run = _run(exe, "bounds", tmp)
            self.assertIsNotNone(run, "savedata bounds selftest timed out")
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("security_selftest: OK", run.stdout)
            self.assertNotIn("SKIP", run.stdout)

    @unittest.skipIf(os.name == "nt", "the POSIX PARAM.SFO allocation cases run in the WSL POSIX lane")
    def test_sfo_read_allocates_exactly_the_file_size(self):
        """#4163: the PARAM.SFO buffer is the file's own size: a heap whose largest block is that
        size reads it, and a heap one byte short reports no memory instead of a smaller read."""
        with scratch_dir.TemporaryDirectory(prefix="savedata_sfoalloc_") as tmp:
            exe = _build(tmp, sfo_alloc=True)
            run = _run(exe, "sfoalloc", tmp)
            self.assertIsNotNone(run, "savedata PARAM.SFO allocation selftest timed out")
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("security_selftest: OK", run.stdout)
            self.assertNotIn("SKIP", run.stdout)

    @unittest.skipIf(os.name == "nt", "GETSIZE production harness runs in the WSL POSIX lane")
    def test_getsize_regressions(self):
        with scratch_dir.TemporaryDirectory(prefix="savedata_getsize_") as tmp:
            exe = _build(tmp)
            run = _run(exe, "getsize")
            self.assertIsNotNone(run, "bounded GETSIZE selftest timed out")
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("security_selftest: OK", run.stdout)

    @unittest.skipIf(os.name == "nt", "unsupported POSIX-host build runs in the WSL lane")
    def test_unsupported_host_is_explicitly_fail_closed(self):
        with scratch_dir.TemporaryDirectory(prefix="savedata_unsupported_") as tmp:
            exe = _build(tmp, unsupported=True)
            run = _run(exe, "unsupported")
            self.assertIsNotNone(run)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("security_selftest: OK", run.stdout)

    def _run_windows_case(self, case, setup=None):
        with scratch_dir.TemporaryDirectory(prefix="savedata_windows_") as tmp:
            exe = _build_windows(tmp)
            if setup is not None:
                setup(Path(tmp))
            try:
                run = subprocess.run([exe, case], capture_output=True, text=True, cwd=tmp,
                                     timeout=30)
            except subprocess.TimeoutExpired:
                self.fail("savedata Windows selftest timed out: " + case)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("windows_selftest: OK", run.stdout)
            return run

    @unittest.skipUnless(os.name == "nt", "the Windows host cases run on Windows")
    def test_windows_root_outside_ascii_saves_loads_lists_and_deletes(self):
        """SR_MEMSTICK is read from the wide environment and every listing and status call
        takes the UTF-8 root through the wide API."""
        self._run_windows_case("unicode")

    @unittest.skipUnless(os.name == "nt", "the Windows host cases run on Windows")
    def test_windows_long_root(self):
        run = self._run_windows_case("long")
        self.assertIn("SR_MEMSTICK: the Memory Stick folder cannot be used", run.stderr)

    @unittest.skipUnless(os.name == "nt", "the Windows host cases run on Windows")
    def test_windows_root_with_trailing_separator(self):
        self._run_windows_case("trailing")

    @unittest.skipUnless(os.name == "nt", "the Windows host cases run on Windows")
    def test_windows_load_family_distinguishes_absent_from_obstructed_and_recovers(self):
        run = self._run_windows_case("load-lookup")
        for mode in ("LOAD", "AUTOLOAD", "LISTLOAD", "READDATA"):
            self.assertIn("savedata: LOAD " + mode + " PSP/SAVEDATA/ULUS99999SLOT00 "
                          "lookup failed", run.stderr)
        self.assertGreaterEqual(run.stderr.count("savedata: LOAD LISTLOAD "
                                                "PSP/SAVEDATA/ULUS99999SLOT00 lookup failed"), 2)

    @unittest.skipUnless(os.name == "nt", "the Windows host cases run on Windows")
    def test_windows_listing_modes_never_report_an_inaccessible_save_as_absent(self):
        def junction_root(tmp):
            # ms-listing-junction: SLOT00 is a junction to a folder outside the Memory Stick.
            import _winapi  # Windows only; a junction needs no privilege, unlike a symbolic link

            outside = tmp / "outside-save"
            outside.mkdir()
            (outside / "DATA.BIN").write_bytes(b"OUTSIDE")
            savedata = tmp / "ms-listing-junction" / "PSP" / "SAVEDATA"
            savedata.mkdir(parents=True)
            _winapi.CreateJunction(str(outside), str(savedata / "ULUS99999SLOT00"))  # type: ignore[attr-defined,unused-ignore]

        run = self._run_windows_case("listing-lookup", junction_root)
        _assert_listing_lookup_logged(self, run.stderr)

    @unittest.skipUnless(os.name == "nt", "the Windows host cases run on Windows")
    def test_windows_list_distinguishes_missing_from_unusable_root(self):
        def layout(tmp):
            (tmp / "no-savedata" / "PSP").mkdir(parents=True)
            (tmp / "empty" / "PSP" / "SAVEDATA").mkdir(parents=True)
            for name in ("file-root", "file-psp/PSP", "file-savedata/PSP/SAVEDATA"):
                path = tmp / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(b"ordinary file")

        run = self._run_windows_case("list-root", layout)
        self.assertEqual(run.stderr.count("savedata: LIST refused:"), 4)
        self.assertEqual(run.stderr.count("could not resolve the Memory Stick folder"), 2)
        self.assertIn("could not resolve the save folder", run.stderr)

    @unittest.skipUnless(os.name == "nt", "the Windows host cases run on Windows")
    def test_windows_refused_deletions_are_access_errors(self):
        run = self._run_windows_case("deletions")
        backend = "[windows-verified-handle] failed"
        self.assertIn("savedata: DELETE PSP/SAVEDATA/ULUS99999SLOT00 " + backend, run.stderr)
        self.assertIn("savedata: ERASE PSP/SAVEDATA/ULUS99999SLOT00/DATA.BIN " + backend,
                      run.stderr)

    @unittest.skipUnless(os.name == "nt", "the Windows host cases run on Windows")
    def test_windows_mkdirs_refuses_a_short_path_before_reading_past_it(self):
        self._run_windows_case("mkdirs")

    def test_load_bearing_mutants_are_killed(self):
        if os.name == "nt":
            self.skipTest("mutant matrix is executed in the WSL POSIX lane")
        original_savedata = SAVEDATA_C.read_text(encoding="utf-8")
        original_seam = SEAM_H.read_text(encoding="utf-8")
        read_block = (
            "    char rel[SR_CD_REL_MAX];\n"
            "    if (!savedata_root_relative(dir, rel, sizeof(rel))) return 0;\n"
            "    sr_cd_root root;\n"
            "    if (sr_cd_root_open(ms_root(), &root) != SR_CD_OK) return 0;\n"
            "    FILE *f = NULL;\n"
            "    sr_cd_status st = sr_cd_open_file(&root, rel, name, SR_CD_FILE_READ, &f);\n"
            "    sr_cd_root_close(&root);\n"
            "    if (st != SR_CD_OK || !f) return 0;\n"
        )
        unsafe_read = (
            "    char path[PATH_MAX];\n"
            "    if (!path_join(path, sizeof(path), dir, name)) return 0;\n"
            "    FILE *f = fopen(path, \"rb\");\n"
            "    if (!f) return 0;\n"
        )
        # host_read_whole (the whole-file read LOAD and PARAM.SFO use) names its failure result.
        whole_block = (
            read_block.replace("return 0;", "return HOST_READ_FAILED;", 1)
            .replace("return 0;", "return HOST_READ_NO_ACCESS;")
            .replace("    if (st != SR_CD_OK", "    if (st == SR_CD_NOT_FOUND) return HOST_READ_NOT_FOUND;\n"
                     "    if (st != SR_CD_OK"))
        unsafe_whole = unsafe_read.replace("return 0;", "return HOST_READ_NO_ACCESS;")
        write_block = WRITE_OPEN_BLOCK
        unsafe_write = UNSAFE_WRITE_OPEN
        self.assertIn(write_block, original_savedata)
        self.assertIn(read_block, original_savedata)
        self.assertIn(whole_block, original_savedata)

        getsize_guard = (
            "if (!span || count > SAVEDATA_MAX_FILE_ENTRIES ||\n"
            "        !sr_size_mul_ok(count, SAVEDATA_SIZE_ENTRY_BYTES, span)) {"
        )
        self.assertIn(getsize_guard, original_savedata)
        # The POSIX PARAM.SFO allocation (#4163): exactly the file's size.
        sfo_alloc = "else if (alloc_out && !(data = (uint8_t *)sd_alloc(*size))) result = HOST_READ_NO_MEMORY;"
        self.assertEqual(original_savedata.count(sfo_alloc), 1)
        # Each mutant names the CHECK it must trip: a failure for any other reason is not a kill.
        # The two allocation mutants are killed by the recorded request size: the test allocator
        # refuses a request of the wrong size before anything is read, so neither mutant reads the
        # file into a buffer smaller than the file.
        mutants = [
            ("sfo-alloc-plus-one", original_savedata.replace(
                sfo_alloc, sfo_alloc.replace("sd_alloc(*size)", "sd_alloc(*size + 1u)"), 1),
             original_seam, "sfoalloc", "a PARAM.SFO read must ask the host for exactly the file's size"),
            ("sfo-alloc-minus-one", original_savedata.replace(
                sfo_alloc, sfo_alloc.replace("sd_alloc(*size)", "sd_alloc(*size - 1u)"), 1),
             original_seam, "sfoalloc", "a PARAM.SFO read must ask the host for exactly the file's size"),
            ("path-fopen", original_savedata.replace(write_block, unsafe_write, 1)
             .replace(read_block, unsafe_read).replace(whole_block, unsafe_whole), original_seam, "open",
             "final symlink LOAD must fail closed"),
            ("final-no-follow", original_savedata, original_seam.replace(
                "int flags = O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;",
                "int flags = O_CLOEXEC | O_NONBLOCK;", 1), "open",
             "replacement after validation must be rejected by the final open"),
            ("intermediate-no-follow", original_savedata, original_seam.replace(
                "return openat(parent, comp, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);",
                "return openat(parent, comp, O_RDONLY | O_DIRECTORY | O_CLOEXEC);", 1), "open",
             "intermediate symlink SAVE must fail closed"),
            ("getsize-bound", original_savedata.replace(
                getsize_guard,
                "if (!span || !sr_size_mul_ok(count, SAVEDATA_SIZE_ENTRY_BYTES, span)) {", 1),
             original_seam, "getsize", "one-past GETSIZE count must fail before output"),
            # The span is still written, as a wrapping product: dropping the checked multiply
            # must not leave it uninitialised, or the mutant exercises undefined behaviour instead.
            ("getsize-overflow", original_savedata.replace(
                getsize_guard,
                "if (!span || (*span = count * SAVEDATA_SIZE_ENTRY_BYTES, 0)) {", 1),
             original_seam, "getsize", "count-times-entry overflow must fail pre-loop"),
            ("getsize-span-order", original_savedata.replace(
                "if (!sr_guest_span_readable(si, SAVEDATA_SIZE_INFO_BYTES) ||\n"
                "        !sr_guest_span_writable(si, SAVEDATA_SIZE_INFO_BYTES)) return 0x80110381u;",
                "/* nested output span validation removed */", 1), original_seam, "getsize",
             "too-small output span must fail before scalar writes"),
        ]

        outcomes = {}
        for name, savedata, seam, mode, expected in mutants:
            with scratch_dir.TemporaryDirectory(prefix="savedata_mutant_") as tmp:
                exe = _build(tmp, savedata_override=savedata, seam_override=seam,
                             hooks=(mode == "open"), sfo_alloc=(mode == "sfoalloc"))
                run = _run(exe, mode, tmp, timeout=MUTANT_TIMEOUT)
                outcomes[name] = _mutant_outcome(run, expected)
        self.assertEqual(outcomes, {name: "KILLED" for name, *_ in mutants},
                         "savedata security mutants not killed for their stated reason")

    @unittest.skipIf(os.name == "nt", "write-order mutant matrix runs in the WSL POSIX lane")
    def test_write_order_mutants_are_killed(self):
        original_savedata = SAVEDATA_C.read_text(encoding="utf-8")
        original_seam = SEAM_H.read_text(encoding="utf-8")
        ftruncate_block = (
            "    if (mode == SR_CD_FILE_WRITE_TRUNCATE && ftruncate(fd, 0) != 0) {\n"
            "        close(fd);\n"
            "        return SR_CD_IO_ERROR;\n"
            "    }\n"
        )
        regular_check = (
            "    if (!S_ISREG(info.st_mode)) {\n"
            "        close(fd);\n"
            "        return SR_CD_NOT_CONTAINED;\n"
            "    }\n"
        )
        self.assertEqual(original_seam.count(regular_check), 1)
        self.assertEqual(original_seam.count(ftruncate_block), 1)
        self.assertLess(original_seam.index(regular_check), original_seam.index(ftruncate_block))

        write_block = WRITE_OPEN_BLOCK
        unsafe_write = UNSAFE_WRITE_OPEN
        self.assertIn(write_block, original_savedata)

        # Each mutant names the CHECK it must trip: a failure for any other reason is not a kill.
        mutants = [
            ("O_TRUNC", original_seam.replace(
                "        flags |= O_WRONLY | O_CREAT;\n",
                "        flags |= O_WRONLY | O_CREAT | O_TRUNC;\n", 1),
             original_savedata, "order", True, "the truncating open must not request O_TRUNC"),
            ("NO_FTRUNCATE", original_seam.replace(
                ftruncate_block, "    /* post-validation ftruncate removed */\n", 1),
             original_savedata, "order", True, "the truncated file must hold exactly the new bytes"),
            ("EARLY_FTRUNCATE", original_seam.replace(
                ftruncate_block, "", 1).replace(regular_check, ftruncate_block + regular_check, 1),
             original_savedata, "order", True, "non-regular final object must not be truncated"),
            ("FINAL_SYMLINK", original_seam.replace(
                "int flags = O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;",
                "int flags = O_CLOEXEC | O_NONBLOCK;", 1),
             original_savedata, "open", False,
             "replacement after validation must be rejected by the final open"),
            # A path fopen of the staging file: the write-order case requires every file a
            # SAVE creates to be an exclusive, no-follow openat.
            ("PATH_FOPEN", original_seam,
             original_savedata.replace(write_block, unsafe_write, 1), "order", True,
             "every file a SAVE creates is created with O_EXCL and O_NOFOLLOW, never O_TRUNC"),
        ]

        outcomes = {}
        for name, seam, savedata, mode, instrumented, expected in mutants:
            with scratch_dir.TemporaryDirectory(prefix="savedata_order_mutant_") as tmp:
                exe = _build(tmp, savedata_override=savedata, seam_override=seam,
                             hooks=(mode == "open"), order=instrumented)
                run = _run(exe, mode, tmp, timeout=MUTANT_TIMEOUT)
                outcomes[name] = _mutant_outcome(run, expected)
        self.assertEqual(outcomes, {name: "KILLED" for name, *_ in mutants},
                         "savedata write-order mutants not killed for their stated reason")


if __name__ == "__main__":
    unittest.main()
