// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors
// Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
// Modified by Nakagawa Recomp contributors, 2026-08-11.
// See NOTICE.md for upstream lineage and modification provenance.
// Derived from PPSSPP (https://github.com/hrydgard/ppsspp), GPL-2.0-or-later
// Copyright (c) 2012- PPSSPP Project and contributors

/* File I/O: sceIo (IoFileMgrForUser) over the game image, the memory stick and host data.
 * Extracted from hle.c on 2026-10-31 (#307). */

#if defined(__linux__) && !defined(__ANDROID__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE /* statx birth time when the host provides it */
#endif
#include "hle_internal.h"
#include "state_direct.h" /* direct save states: files and the disc (#2146) */
#include "vfpu_tables.h" /* sr_vfpu_sha256: the runtime's SHA-256 */
#include "replay_checkpoint.h" /* sr_savestate_user_write (#2146) */
#include "../core/nk_shared_helpers.h"
#include "nk_iso.h"
#include "nk_memstick_layout.h" /* the card's size, shared with the launcher (#5716) */
#include "../ui/nk_ui_text.h"
#include <stddef.h> /* offsetof (FILE_RENAME_INFO, #3743) */

typedef struct HleDevctlRefusal {
    struct HleDevctlRefusal *next;
    uint32_t command;
    char device[];
} HleDevctlRefusal;
static HleDevctlRefusal *s_hle_devctl_refusals;
static int s_io_statlog_enabled = -1;
#ifdef SR_HLE_THREAD_SELFTEST
static unsigned s_io_statlog_env_reads; /* times io_statlog_on() consulted the environment */
#endif

static int io_statlog_on(void) {
#ifdef SR_HLE_THREAD_SELFTEST
    if (s_io_statlog_enabled < 0) s_io_statlog_env_reads++;
#endif
    return hle_env_switch(&s_io_statlog_enabled, "SR_STATLOG");
}

/* SR_IOLOG is asked on every file read, raw UMD read and Dopen, so it is cached like
 * SR_STATLOG (#1296). */
static int s_io_iolog_enabled = -1;
#ifdef SR_HLE_THREAD_SELFTEST
static unsigned s_io_iolog_env_reads; /* times io_iolog_on() consulted the environment */
#endif

static int io_iolog_on(void) {
#ifdef SR_HLE_THREAD_SELFTEST
    if (s_io_iolog_enabled < 0) s_io_iolog_env_reads++;
#endif
    return hle_env_switch(&s_io_iolog_enabled, "SR_IOLOG");
}

#ifdef SR_HLE_THREAD_SELFTEST
static atomic_uint s_hle_devctl_refusal_log_count;
void sr_hle_test_io_statlog_switch_reset(void) { s_io_statlog_enabled = -1; s_io_statlog_env_reads = 0; }
unsigned sr_hle_test_io_statlog_env_reads(void) { return s_io_statlog_env_reads; }
void sr_hle_test_io_iolog_switch_reset(void) { s_io_iolog_enabled = -1; s_io_iolog_env_reads = 0; }
unsigned sr_hle_test_io_iolog_env_reads(void) { return s_io_iolog_env_reads; }
#endif

static int hle_devctl_refusal_first(const char *device, uint32_t command) {
    size_t device_len = strlen(device);
    if (device_len > SIZE_MAX - sizeof(HleDevctlRefusal) - 1u) return 1;
    hle_lock();
    for (HleDevctlRefusal *entry = s_hle_devctl_refusals; entry; entry = entry->next) {
        if (entry->command == command && strcmp(entry->device, device) == 0) {
            hle_unlock();
            return 0;
        }
    }
    HleDevctlRefusal *entry = (HleDevctlRefusal *)malloc(
        sizeof(*entry) + device_len + 1u);
    if (!entry) {
        hle_unlock();
        return 1;
    }
    entry->command = command;
    memcpy(entry->device, device, device_len + 1u);
    entry->next = s_hle_devctl_refusals;
    s_hle_devctl_refusals = entry;
    hle_unlock();
    return 1;
}

static void hle_mark_dynamic_unsupported(HleEntry *entry, uint32_t error) {
    if (!entry) return;
    atomic_store_explicit(&entry->unimplemented_error, error, memory_order_release);
    if (!atomic_exchange_explicit(&entry->unsupported_state, 1u, memory_order_acq_rel))
        hle_register_unsupported_summary();
}

static void hle_note_devctl_refusal(const char *device, uint32_t command,
                                   uint32_t error) {
    if (hle_devctl_refusal_first(device, command)) {
        nk_guest_log(
                "HLE: sceIoDevctl refused device '%s' command 0x%08x -> 0x%08x; in the works (#341)\n",
                device, command, error);
#ifdef SR_HLE_THREAD_SELFTEST
        atomic_fetch_add_explicit(&s_hle_devctl_refusal_log_count, 1u,
                                  memory_order_relaxed);
#endif
    }
    hle_mark_dynamic_unsupported(hle_find(0x54f5fb11u), error);
}

/* The three helpers below name no host primitive: the unified Memory Stick
 * root resolution, the byte-path join and the directory-root resolution are
 * the same work on every host, so they are compiled once and shared. */
char *sr_utf8_join_alloc(const char *left, const char *right, char separator) {
    return nk_shared_path_join_alloc(left, right, separator,
                                     NK_SHARED_PATH_JOIN_IF_BOTH_NONEMPTY, 0u);
}

static char *host_dir_path_alloc(const char *guest) {
    if (!guest) return NULL;
    const char *root = sr_ms0_root();
#ifdef SR_CD_BACKEND_3DS
    if (sr_cd_fat_ensure_root(root) != SR_CD_OK) return NULL;
#else
    if (!sr_ensure_directory_utf8(root)) return NULL;
#endif
    size_t root_len = strlen(root), guest_len = strlen(guest);
    if (root_len > SIZE_MAX - 2u || guest_len > SIZE_MAX - root_len - 2u) return NULL;
    size_t cap = root_len + guest_len + 2u;
    char *out = (char *)malloc(cap);
    if (!out) return NULL;
    if (!sr_ms0_resolve(root, guest, out, cap, SR_HOST_PATH_SEP)) {
        free(out);
        return NULL;
    }
    return out;
}

static void hle_dirfd_release_descriptor(uint32_t fd) {
    if (fd >= sizeof(s_fds) / sizeof(s_fds[0])) return;
    hle_dirfd_clear(&s_dirfds[fd]);
    if (s_fds[fd].used && s_fds[fd].kind == FD_KIND_DIRECTORY)
        hle_fd_release(&s_fds[fd], 0);
}

static int hle_fd_is_directory(uint32_t fd) {
    return fd < (uint32_t)(sizeof(s_fds) / sizeof(s_fds[0])) &&
           s_fds[fd].used && s_fds[fd].kind == FD_KIND_DIRECTORY &&
           s_dirfds[fd].used;
}

static int hle_fd_is_std(uint32_t fd) {
    return fd < (uint32_t)(sizeof(s_fds) / sizeof(s_fds[0])) &&
           s_fds[fd].used && s_fds[fd].kind == FD_KIND_STD;
}

/* The UMD block device. A read-only descriptor for "umd0:", "umd1:" or "umd:" addresses the
 * disc image in 2048-byte sectors (PSP-UMDRAW-001 captured cells, docs/HARDWARE_ORACLE.md):
 * sceIoLseek and sceIoLseek32 return the new position in sectors, SEEK_END is relative to the
 * last sector, and sceIoRead takes and returns a count of sectors and advances the position by
 * it. A position below zero or past the last sector is refused with 0x8001b003 and leaves the
 * position where it was (the edge, one and two sectors past the last, SEEK_END +1 and SEEK_SET
 * 0x100000000, measured on a PSP-3000 by PSP-IO-EOF-002 umd-eof-raw-seek-past); a zero count is refused with 0x80010016. Two cases stay at a named
 * boundary because no capture covers them: a read that would cross the last sector, and every
 * data operation while no disc image is open. The console wrote a whole request even past the
 * end of a smaller buffer; the runtime refuses a destination that is not writable guest memory. */
#define IO_UMD_SECTOR_BYTES 2048u

/* The asynchronous request queue serves the UMD block device while a disc image is open: one
 * captured sceIoReadAsync of a raw UMD descriptor returned 0, its immediate sceIoPollAsync 1
 * (still pending) and its sceIoWaitAsync 0 with the sector count as the result
 * (PSP-UMDRAW-001). A queued read or seek completes through the same sector-unit device calls
 * as the synchronous ones, so its result and refusals are theirs. Every other raw descriptor,
 * and the UMD with no image, keeps its named boundary. */
static uint32_t hle_io_raw_async_fd_boundary(uint32_t fd, IoRawDeviceBoundary operation,
                                             const char *api) {
    if (hle_fd_is_raw_umd(fd)) return 0u;
    return hle_io_raw_fd_boundary(fd, operation, api);
}

static int io_iso_read(uint32_t lba, uint32_t offset, void *dst, uint32_t bytes);

static uint32_t hle_io_raw_umd_read(uint32_t fd, uint32_t dst, uint32_t sectors) {
    Fd *f = &s_fds[fd];
    if (sectors == 0u) return 0x80010016u;
    if (sectors > UINT32_MAX / IO_UMD_SECTOR_BYTES ||
        !sr_guest_span_writable(dst, sectors * IO_UMD_SECTOR_BYTES))
        return 0x80010016u;
    /* PSP-IO-EOF-002 (PSP-3000 6.61, 2026-11-04): a read that starts at the last sector and asks
     * for two returns 1 and copies that one sector; the position is then one past the last
     * sector, where a further read answers 0x80210002 and a SEEK_CUR 0 is refused. */
    if (f->off >= f->size) return IO_UMD_READ_AT_END;
    if (sectors > f->size - f->off) sectors = f->size - f->off;
    const uint32_t bytes = sectors * IO_UMD_SECTOR_BYTES;
    uint8_t tmp[4096];
    for (uint32_t done = 0; done < bytes;) {
        uint32_t n = bytes - done;
        if (n > sizeof(tmp)) n = (uint32_t)sizeof(tmp);
        if (io_iso_read(f->off, done, tmp, n) != (int)n) return 0x80010005u;
        for (uint32_t k = 0; k < n; k++) MEM_W8(dst + done + k, tmp[k]);
        done += n;
    }
    if (io_iolog_on())
        fprintf(stderr, "Read vbl=%u fd=%u sector=%u sectors=%u dst=0x%08x\n",
                s_vcount_fwd, fd, f->off, sectors, dst);
    f->off += sectors;
    return sectors;
}

/* Merge the loose folder the guest calls `key`, found as sceIoGetstat finds it. */
#ifdef _WIN32
static int data_loose_merge_dir(const char *key, SrVfsDirList *list, int *found_out) {
    if (found_out) *found_out = 0;
    if (!s_data_root_utf8 || !list) return -1;
    char *path = NULL;
    const int found = data_loose_folder_find(key, &path, NULL);
    if (found != SR_DATA_FOLDER_FOUND) return found == SR_DATA_FOLDER_MISSING ? 0 : -1;
    wchar_t *wide = NULL;
    wchar_t *pattern = NULL;
    if (!sr_wide_path_alloc(path, &wide) || !sr_wide_join_alloc(wide, L"*", &pattern)) {
        free(wide);
        free(pattern);
        free(path);
        return -1;
    }
    if (found_out) *found_out = 1;
    WIN32_FIND_DATAW child;
    HANDLE handle = FindFirstFileW(pattern, &child);
    free(pattern);
    free(wide);
    free(path);
    if (handle == INVALID_HANDLE_VALUE) {
        DWORD error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND ? 0 : -1;
    }
    int result = 0;
    for (;;) {
        if (!(child.cFileName[0] == L'.' &&
              (child.cFileName[1] == L'\0' ||
               (child.cFileName[1] == L'.' && child.cFileName[2] == L'\0')))) {
            char *name = NULL;
            if (!sr_wide_to_utf8_alloc(child.cFileName, &name)) {
                result = -1;
            } else {
                int variant = -1;
                if (!sr_archive_variant_from_name(name, &variant)) {
                    if (child.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
                        result = -1;
                    } else {
                        char disc[SR_VFS_HOST_NAME_CAP];
                        int is_dir = (child.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                        uint64_t size = is_dir ? 0u : (((uint64_t)child.nFileSizeHigh << 32) |
                                                         child.nFileSizeLow);
                        if (!is_dir && size > UINT32_MAX) {
                            list->skipped++;
                        } else if (!sr_vfs_dirlist_merge(list, sr_vfs_disc_name_from_host(name, disc),
                                                         is_dir, size)) {
                            result = -1;
                        }
                    }
                }
                free(name);
            }
        }
        if (result != 0) break;
        if (!FindNextFileW(handle, &child)) {
            if (GetLastError() != ERROR_NO_MORE_FILES) result = -1;
            break;
        }
    }
    FindClose(handle);
    return result;
}
#else /* !_WIN32: the same merge over opendir/readdir -------------------------- */
static int data_loose_merge_dir(const char *key, SrVfsDirList *list, int *found_out) {
    if (found_out) *found_out = 0;
    if (!s_data_root_utf8 || !list) return -1;
    char *path = NULL;
    int fd = -1;
    const int found = data_loose_folder_find(key, &path, &fd);
    if (found != SR_DATA_FOLDER_FOUND) return found == SR_DATA_FOLDER_MISSING ? 0 : -1;
    if (found_out) *found_out = 1;
#ifdef SR_CD_BACKEND_3DS
    DIR *dir = opendir(path);
#else
    DIR *dir = fdopendir(fd);   /* the folder that was checked, not its name again */
    if (!dir) close(fd);
#endif
    if (!dir) {
        free(path);
        return -1;
    }
    int result = 0;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            if (errno != 0) result = -1;
            break;
        }
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        int variant = -1;
        if (!sr_archive_variant_from_name(entry->d_name, &variant)) {
            char disc_buffer[SR_VFS_HOST_NAME_CAP];
            const char *disc = sr_vfs_disc_name_from_host(entry->d_name, disc_buffer);
            struct stat cst;
#ifdef SR_CD_BACKEND_3DS
            char *child = sr_utf8_join_alloc(path, entry->d_name, '/');
            const int child_ok = child && lstat(child, &cst) == 0;
            free(child);
#else
            const int child_ok = fstatat(dirfd(dir), entry->d_name, &cst, AT_SYMLINK_NOFOLLOW) == 0;
#endif
            if (!child_ok || S_ISLNK(cst.st_mode) ||
                !(S_ISDIR(cst.st_mode) || S_ISREG(cst.st_mode))) {
                result = -1;
            } else if (S_ISDIR(cst.st_mode)) {
                if (!sr_vfs_dirlist_merge(list, disc, 1, 0u)) result = -1;
            } else if ((uint64_t)cst.st_size > UINT32_MAX) {
                list->skipped++;
            } else if (!sr_vfs_dirlist_merge(list, disc, 0, (uint64_t)cst.st_size)) {
                result = -1;
            }
        }
        if (result != 0) break;
    }
    closedir(dir);
    free(path);
    return result;
}
#endif /* _WIN32 */

/* A path on a device the game unassigned keeps its NO_SUCH_DEVICE (io_guest_path); the
 * handlers that answer one fixed code for every other unusable path answer that code. */
static uint32_t io_path_error(uint32_t rc, uint32_t fallback) {
    return rc == HLE_KERNEL_ERROR_NO_SUCH_DEVICE ? rc : fallback;
}

#ifdef SR_HLE_THREAD_SELFTEST
/* A bounded regular-file write and a refused seek, scoped to one test descriptor. */
static uint32_t s_test_write_fd = UINT32_MAX;
static uint32_t s_test_write_limit;
static int s_test_write_refuse_seek;

void sr_hle_test_io_write_fault(uint32_t fd, uint32_t limit, int refuse_seek) {
    s_test_write_fd = fd;
    s_test_write_limit = limit;
    s_test_write_refuse_seek = refuse_seek;
}
#endif

static int io_seek_for_write(uint32_t fd, FILE *host, uint32_t offset) {
#ifdef SR_HLE_THREAD_SELFTEST
    if (fd == s_test_write_fd && s_test_write_refuse_seek) return -1;
#else
    (void)fd;
#endif
    return io_host_seek(host, offset);
}

static uint32_t io_write_guest_prefix(uint32_t fd, FILE *host,
                                      uint32_t src, uint32_t count) {
#ifndef SR_HLE_THREAD_SELFTEST
    (void)fd;
#endif
    uint8_t tmp[4096];
    uint32_t done = 0;
    while (done < count) {
        uint32_t n = count - done; if (n > sizeof(tmp)) n = sizeof(tmp);
        for (uint32_t k = 0; k < n; k++) tmp[k] = (uint8_t)MEM_R8(src + done + k);
        uint32_t request = n;
#ifdef SR_HLE_THREAD_SELFTEST
        if (fd == s_test_write_fd && request > s_test_write_limit) request = s_test_write_limit;
#endif
        uint32_t wrote = (uint32_t)fwrite(tmp, 1, request, host);
        done += wrote;
        if (wrote < n) break;
    }
    return done;
}

static uint32_t h_IoOpen(CpuState *s) {
    char path[512];
    uint32_t rc = io_guest_path(A0, path, sizeof(path));
    if (rc != 0u) return rc;
    return h_io_open_path(path, A1, -1);
}

static uint32_t io_memstick_write_admitted(const char *guest, uint64_t old_end, uint64_t new_end);

/* Writable append streams have no deferred output buffer, so a host error
 * after a prefix leaves a precise count and a suffix the guest can retry. */
static uint32_t io_write_append(Fd *f, uint32_t fd, uint32_t offset,
                                uint32_t src, uint32_t count) {
    if (count == 0u) return 0u;
    if (io_seek_for_write(fd, f->host, offset) != 0) return 0x80010005u;
    clearerr(f->host);
    uint32_t done = io_write_guest_prefix(fd, f->host, src, count);
    clearerr(f->host);
    if (done == 0u) return 0x80010005u;
    f->off = f->size = offset + done;
    return done;
}

uint32_t h_IoWrite(CpuState *s) {
    /* a0=fd, a1=src, a2=count. Returns bytes written. */
    uint32_t fd = hle_io_guest_fd(A0), src = A1, count = A2;
    /* PSP-HLE-STDIO-001 measures a write through the Stdout and the Stderr handle, in the XMB
     * and in the game context alike (a one-byte write returns 1). UNMEASURED: a write through
     * the Stdin handle, which has no result to keep and stops at a named boundary; a count above
     * one byte, which returns the count. */
    if (hle_std_handle_stream(A0) == 0)
        return hle_io_std_handle_boundary(IO_STD_UNMEASURED_WRITE_STDIN, "sceIoWrite", 0);
    if (fd >= (uint32_t)(sizeof(s_fds) / sizeof(s_fds[0])) || !s_fds[fd].used)
        return SCE_ERROR_KERNEL_BAD_FILE_DESCRIPTOR;
    Fd *f = &s_fds[fd];
    if (io_async_busy(fd)) return SCE_ERROR_KERNEL_ASYNC_BUSY;
    if (hle_fd_is_std(fd)) {                          /* std streams: dump to stderr */
        uint8_t buf[1024]; uint32_t n = count < sizeof(buf) ? count : sizeof(buf) - 1;
        for (uint32_t k = 0; k < n; k++) buf[k] = (uint8_t)MEM_R8(src + k);
        buf[n] = 0;
        if (hle_log_on()) {
            nk_guest_log("SCETYPEWRITE[%u]: %s\n", fd, (char*)buf);
            fflush(stderr);
        }
        return count;
    }
    uint32_t raw_error = hle_io_raw_fd_boundary(fd, IO_RAW_BOUNDARY_WRITE, "sceIoWrite");
    if (raw_error != 0u) return raw_error;
    if (f->kind != FD_KIND_FILE) return SCE_ERROR_KERNEL_BAD_FILE_DESCRIPTOR;
    if (f->flash0) return sr_flash0_font_refuse_write(f->guest_path, "write through a font descriptor");
    if (!f->host) return 0x80010013;                 /* read-only (ISO) fd: not writable */
    /* A write through a Memory Stick (ms0: or fatms0:) descriptor opened without write access
     * answers the manager's bad-descriptor error and leaves the file unchanged
     * (PSP-HLE-IO-SEEK-001 io-seek-ms-write-rdonly, measured on a PSP-3000). sceIoWriteAsync on
     * an idle descriptor refuses at submission (PSP-HLE-IO-SEEK-002, PSP-HLE-IO-OPEN-001). */
    if (!f->writable && (sr_ms0_device_path(f->guest_path) || io_is_exdata(f->guest_path)))
        return SCE_ERROR_KERNEL_BAD_FILE_DESCRIPTOR;
    /* A PSP_O_APPEND write lands at the end of the file, wherever the position was (the host
     * stream is opened to append), so the descriptor's position and size follow it there:
     * after the write the position is the new end and the bytes read back through the
     * descriptor. PPSSPP's sceIoWrite seeks an append descriptor to its end before each write
     * in the same way (PPSSPP-derived, not PSP-measured). Publish that offset only on progress. */
    uint32_t write_at = f->off;
    if (f->append && !sr_stream_size_u32(f->host, &write_at)) return 0x80010005u;
    if (count > UINT32_MAX - write_at) {
        /* A seek may leave the position anywhere in 32 bits; a write that would carry it
         * past them stops at the same boundary as such a seek (#1380). */
        static atomic_flag reported = ATOMIC_FLAG_INIT;
        if (!atomic_flag_test_and_set_explicit(&reported, memory_order_acq_rel))
            fprintf(stderr,
                    "SEMANTIC_BOUNDARY: IO_WRITE_OUT_OF_RANGE: sceIoWrite beyond the "
                    "descriptor's 32-bit position is not supported yet (0x80010086)\n");
        return 0x80010086u;
    }
    /* The source must lie in guest memory whole, as sceIoWriteAsync's submission requires:
     * a byte past the arena reads back as zero, so the loop below would store zeros in the
     * file and report the full count. Any view will do, because the loop reads byte by byte. */
    if (count != 0u && !sr_inrange_n(src, count)) return 0x80010016u;
    /* A write that grows a Memory Stick file must fit the card (#3745).
     * The host size is the file's end before this write, below any gap PSP_O_TRUNC brings back.
     * A zero-count write stores no payload, but on a descriptor PSP_O_TRUNC cut it still brings
     * the cut bytes back up to the position (io_restore_truncated_gap below), so it is admitted
     * to that end as well. */
    const int restores_gap = count == 0u && !f->append && f->truncated_bytes != NULL;
    if ((count != 0u || restores_gap) && f->writable &&
        sr_ms0_classify(f->guest_path, NULL) == SR_MS0_OWNED) {
        uint32_t end = 0;
        if (!sr_stream_size_u32(f->host, &end)) return 0x80010005u;
        const uint64_t grow_to = count != 0u ? (uint64_t)write_at + count
                                 : write_at < f->truncated_size ? write_at : f->truncated_size;
        const uint32_t card_rc = io_memstick_write_admitted(f->guest_path, end, grow_to);
        if (card_rc != 0u) return card_rc;
    }
    if (f->append) return io_write_append(f, fd, write_at, src, count);
    if (f->truncated_bytes && !io_restore_truncated_gap(f)) return 0x80010005u;
    if (io_seek_for_write(fd, f->host, f->off) != 0) return 0x80010005u;  /* host I/O error */
    clearerr(f->host);   /* an earlier read's error is not this write's */
    uint32_t done = io_write_guest_prefix(fd, f->host, src, count);
    /* Buffered streams keep the flush-error rule. Count only the actual accepted
     * prefix for an ordinary writable stream configured unbuffered at open. */
    if (!f->write_counted && (fflush(f->host) != 0 || ferror(f->host))) {
        clearerr(f->host);
        return 0x80010005u;
    }
    clearerr(f->host);
    if (f->write_counted && count != 0u && done == 0u) return 0x80010005u;
    /* A handle keeps its own length, as on a PSP-3000 (measured 2027-01-01, #6407). A PSP also makes it the
     * file's length at each write and at close, so a handle with an older end cuts the file. Not done here,
     * on purpose: the file never shrinks, which protects the player's save. */
    f->off += done; if (f->off > f->size) f->size = f->off;
    return done;
}
/* The stored bytes of a protected file (#4908, #5124): its own disc member, or for a PSP-EDAT on
 * the Memory Stick its host file. source is the descriptor's Fd; offset counts from the file's
 * start. Returns the bytes read, short only at the end, or -1. */
int hle_io_pgd_read_at(void *source, uint32_t offset, uint8_t *dst, uint32_t len) {
    Fd *f = (Fd *)source;
    if (!f || !dst || len > (uint32_t)INT32_MAX) return -1;
    if (f->host) {
        if (io_host_seek(f->host, offset) != 0) return -1;
        clearerr(f->host);
        size_t got = fread(dst, 1, len, f->host);
        int failed = ferror(f->host);
        clearerr(f->host);
        return failed ? -1 : (int)got;
    }
    return iso_read(f->lba, offset, dst, len);
}

static uint32_t io_read_payload(CpuState *s) {
    /* a0=fd, a1=dst, a2=count. Returns bytes read. */
    uint32_t fd = A0, dst = A1, count = A2;
    /* A standard handle reads as its stream did before the handles were told apart. No PSP
     * cell measures a read through any of them, a read from Stdin least of all (the probe does
     * not run one): the answer below is the runtime's earlier one, not a PSP result. */
    fd = hle_io_guest_fd(fd);
    if (fd < 3 && s_fds[fd].used && s_fds[fd].kind == FD_KIND_STD)
        return 0x80010009; /* baseline behavior preserved for standard streams */
    if (hle_fd_is_raw_umd(fd)) {
        if (io_async_busy(fd)) return SCE_ERROR_KERNEL_ASYNC_BUSY;
        return hle_io_raw_umd_read(fd, dst, count);
    }
    uint32_t raw_error = hle_io_raw_fd_boundary(fd, IO_RAW_BOUNDARY_READ, "sceIoRead");
    if (raw_error != 0u) return raw_error;
    if (!hle_fd_is_file(fd)) return SCE_ERROR_KERNEL_BAD_FILE_DESCRIPTOR;
    Fd *f = &s_fds[fd];
    if (io_async_busy(fd)) return SCE_ERROR_KERNEL_ASYNC_BUSY;
    uint64_t perf_started = sr_perf_now_ns();
    if (f->enhancement_data) {
        if (f->off >= f->size || count == 0u) return 0u;
        if (count > f->size - f->off) count = f->size - f->off;
        if (!sr_guest_span_writable_any_view(dst, count)) return 0x80010016u;
        for (uint32_t i = 0; i < count; i++) MEM_W8(dst + i, f->enhancement_data[f->off + i]);
        f->off += count;
        return count;
    }
    if (f->archive_vfs) {
        if (f->off >= f->size || count == 0u) return 0u;
        if (count > f->size - f->off) count = f->size - f->off;
        if (!sr_guest_span_writable_any_view(dst, count)) return 0x80010016u;
        uint8_t tmp[4096];
        uint32_t done = 0;
        SrArchiveFile archive_file = {
            f->archive_mount, f->archive_entry, f->size, -1
        };
        while (done < count) {
            uint32_t amount = count - done;
            if (amount > sizeof(tmp)) amount = (uint32_t)sizeof(tmp);
            size_t got = 0;
            NkResult result = sr_archive_vfs_read(
                f->archive_vfs, &archive_file, f->off + done, tmp, amount, &got);
            if (result != NK_OK || got == 0u || got > amount) {
                fprintf(stderr, "host_data: XB member read failed for fd=%u (%d)\n",
                        fd, (int)result);
                return 0x80010005u;
            }
            for (uint32_t i = 0; i < got; i++) MEM_W8(dst + done + i, tmp[i]);
            done += (uint32_t)got;
        }
        f->off += done;
        if (perf_started)
            sr_perf_storage_read(SR_PERF_STORAGE_VFS, done, perf_started, done == count);
        return done;
    }
    if (f->pgd) {
        /* Decrypt-on-read: f->off/f->size are the logical (decrypted) view; the
         * ciphertext comes from the original ISO member at physical offsets. */
        if (f->off >= f->size || count == 0u) return 0u;
        /* #3428: the clamp subtracts so a large count cannot wrap past it, the whole guest
         * destination is checked before any byte is written, and a backend that reports
         * block size 0 is a named I/O error, never a division by zero. */
        if (count > f->size - f->off) count = f->size - f->off;
        if (!sr_guest_span_writable_any_view(dst, count)) return 0x80010016u;
        uint32_t bs = sr_pgd_block_size(f->pgd), done = 0;
        if (bs == 0u) {
            fprintf(stderr, "sceIoRead: PGD backend reports block size 0 for fd=%u\n", fd);
            return 0x80010005u;
        }
        while (done < count) {
            uint32_t L = f->off + done, bidx = L / bs, boff = L % bs;
            const uint8_t *blk = sr_pgd_block(f->pgd, hle_io_pgd_read_at, f, bidx);
            uint32_t blen = sr_pgd_block_len(f->pgd, bidx);
            if (!blk || boff >= blen) {
                /* #4939: the game gets the I/O error (SCE_KERNEL_ERROR_ERRNO_IO_ERROR, PPSSPP
                 * Core/HLE/ErrorCodes.h) and the position stays where the read began, even when
                 * earlier blocks of this read reached its buffer; no partial count is returned.
                 * Said once per run, by name in the log and on screen. */
                static atomic_flag noted = ATOMIC_FLAG_INIT;
                if (!atomic_flag_test_and_set_explicit(&noted, memory_order_relaxed)) {
                    fprintf(stderr, "SEMANTIC_BOUNDARY: PGD_BLOCK_READ_FAILED: sceIoRead "
                            "(0x80010005)\n");
                    gui_toast(NK_UI_STR(RUNTIME_TOAST_DISC_READ), NK_UI_STR(RUNTIME_TOAST_DISC_READ_TEXT));
                }
                return 0x80010005u;
            }
            uint32_t n = blen - boff; if (n > count - done) n = count - done;
            if (!sr_guest_copy_out(dst + done, blk + boff, n)) return 0x80010016u;
            done += n;
        }
        f->off += done;
        if (perf_started) sr_perf_storage_read(SR_PERF_STORAGE_VFS, done, perf_started, done == count);
        return done;
    }
    if (f->off >= f->size) return 0u;
    if (count > f->size - f->off) count = f->size - f->off;
    if (!sr_guest_span_writable_any_view(dst, count)) return 0x80010016u;
    /* Read in chunks straight into guest memory, from the host file or the ISO. */
    uint8_t tmp[4096];
    uint32_t done = 0;
    if (f->host && io_host_seek(f->host, f->off) != 0) return 0x80010005u;
    if (f->host) clearerr(f->host);   /* an earlier write's error is not this read's */
    while (done < count) {
        uint32_t n = count - done; if (n > sizeof(tmp)) n = sizeof(tmp);
        if (f->host) { size_t got = fread(tmp, 1, n, f->host); if (got < n) n = (uint32_t)got; }
        else {
            int got = io_iso_read(f->lba, f->off + done, tmp, n);
            if (got < 0) return 0x80010005u;
            n = (uint32_t)got;
        }
        for (uint32_t k = 0; k < n; k++) MEM_W8(dst + done + k, tmp[k]);
        done += n;
        if (n == 0) break;
    }
    /* fread stops short both at the end of the file and on a host error; only the first is
     * the end of the guest's file. A failed host read answers the host I/O error with the
     * position unchanged, never a short count the guest takes for the end. */
    if (f->host && ferror(f->host)) {
        clearerr(f->host);
        return 0x80010005u;
    }
    if (f->host && perf_started)
        sr_perf_storage_read(SR_PERF_STORAGE_VFS, done, perf_started, done == count);
    f->off += done;
    if (io_iolog_on()) {
        static int n = 0;
        if (n++ < 4000)
            fprintf(stderr, "Read vbl=%u fd=%u off=%u size=%u dst=0x%08x -> %u\n",
                    s_vcount_fwd, fd, f->off - done, count, dst, done);
    }
    return done;
}

uint32_t io_read_now(CpuState *s) {
    const uint32_t fd = A0;
    const uint32_t result = io_read_payload(s);
    /* Both synchronous and asynchronous reads publish their completed
     * bytes here. Requests, EOF, failures and other devices are not loads. */
    if (result && !(result & 0x80000000u) &&
        fd < sizeof(s_fds) / sizeof(s_fds[0]) && s_fds[fd].on_umd)
        sched_auto_load_disc_read();
    return result;
}

/* The UMD drive's read time (#1296, #2361). On a PSP a thread that reads from the disc waits
 * while the drive transfers, and every other thread runs meanwhile: a game's sound thread keeps
 * feeding its output through a load. Here the read itself is a host call that took no guest
 * time, so the reading thread never waited, and a title that loads on its main thread held the
 * CPU from one read to the next.
 *
 * So a read of a file of the disc parks its thread for the time the drive takes
 * (hle_io_umd_read_us): the call returns that long after it was made. The wait is in guest
 * time, so it is the same under the deterministic clock, and it ends like any other timed wait.
 * Each read's drive time is its own: two threads reading at once do not wait out one another's
 * (their host reads, below, do run one after the other on the one worker).
 *
 * In a paced run the host's own read is kept off the scheduler's thread as well (#2361): a
 * first read of a disc image on a USB hard disk held that thread, and with it every guest
 * thread, for 341 to 604 ms. The bytes the read will need are fetched from the disc image by
 * the scheduler's host worker (io_disc_fetch_start, sched_host_work_*) while the reading
 * thread waits: the drive's minimum first, which every read waits anyway, then looking again
 * every IO_DISC_FETCH_POLL_US while the host is still reading. Then the read itself runs unchanged,
 * served from the fetched bytes (io_iso_read), and the rest of the drive's time, if the host was
 * quicker than the drive, is waited out. A block-device read that will be
 * refused (a zero count, a destination that cannot take every sector asked for) is not
 * fetched: it is refused at once, as without a fetch. So the read's results and refusals are the
 * same call's either way, and whatever another thread did to the descriptor while the host read
 * is what the read finds: a span it no longer covers is read directly, as an unfetched read is. Under
 * the turbo and deterministic clocks the host read stays on the scheduler's thread, so guest
 * time does not depend on the host. Only a read of the disc image itself is fetched ahead (a
 * disc file's extent or the block device); a file the runtime serves in the disc's place from
 * the host is still read directly.
 *
 * SYNTHETIC, not measured on a PSP (docs/HARDWARE_ORACLE.md: no UMD read or seek time is
 * measured): the time is the public behaviour reference's low estimate, PPSSPP
 * Core/HLE/sceIo.cpp __IoReadDelayUs (revision 45a5e3b7223c), 100 bytes per microsecond and
 * never under 100 microseconds, with no seek and no spin-up time. That is far faster than a
 * real drive: it adds about 10 ms of guest time for each MiB read and 100 us for each call,
 * which a host that reads faster than that now waits out. Taken from that reference too: a
 * read that returns 0 bytes waits the minimum, a refused one does not wait. UNMEASURED: the
 * drive's rate, seek and spin-up, whether two readers queue, the reader's wait type as another
 * thread sees it, and a read made with dispatch or interrupts disabled, which keeps today's
 * call that returns at once, as does a read outside a guest thread. A queued read
 * (sceIoReadAsync) completes on the request queue's own synthetic schedule, not this one. */
#define IO_UMD_READ_BYTES_PER_US 100u
#define IO_UMD_READ_MIN_US 100u
/* How often a reader looks again while the host is still reading its bytes (a runtime choice,
 * not the drive's): short against a display period, long enough that a stronger reader does not
 * end the weaker threads' slices more than 2000 times a second. */
#define IO_DISC_FETCH_POLL_US 500u

uint32_t hle_io_umd_read_us(uint64_t bytes) {
    const uint64_t us = bytes / IO_UMD_READ_BYTES_PER_US;
    if (us < IO_UMD_READ_MIN_US) return IO_UMD_READ_MIN_US;
    return us > UINT32_MAX ? UINT32_MAX : (uint32_t)us;
}

/* Bytes of the disc image fetched ahead for one read, on the host worker. */
typedef struct {
    uint32_t lba, offset, bytes;   /* the span asked for, in iso_read's terms */
    uint32_t got;                  /* how much of it the host read (the worker's, until done) */
    uint32_t owner_uid;            /* the waiting thread */
    SrHostWork *work;
    uint8_t data[];
} IoDiscFetch;

enum { IO_DISC_FETCH_CHUNK = 65536, IO_DISC_FETCH_MAX = 16 };
/* Fetches in flight, so one whose thread ends while it waits can be abandoned. */
static IoDiscFetch *s_io_disc_fetches[IO_DISC_FETCH_MAX];
/* The fetch the read now running is served from; NULL outside that call. */
static const IoDiscFetch *s_io_disc_serving;

/* The worker's side: the host read, in chunks, so a read the scheduler's thread makes for itself
 * meanwhile waits for one chunk at most (iso_read serialises its callers). */
static void io_disc_fetch_run(void *ctx) {
    IoDiscFetch *fetch = (IoDiscFetch *)ctx;
    uint32_t got = 0u;
    while (got < fetch->bytes) {
        uint32_t n = fetch->bytes - got;
        if (n > IO_DISC_FETCH_CHUNK) n = IO_DISC_FETCH_CHUNK;
        const int r = iso_read(fetch->lba, fetch->offset + got, fetch->data + got, n);
        if (r <= 0) break;
        got += (uint32_t)r;
        if ((uint32_t)r < n) break;
    }
    fetch->got = got;
}

static void io_disc_fetch_drop(void *ctx) { free(ctx); }

/* The span of the disc image a read of `count` to `dst` on `fd` would ask iso_read for, or 0
 * when nothing is to be fetched ahead: the read is not one of the disc image, or it would
 * transfer nothing, or it will be refused. For the block device that is hle_io_raw_umd_read's
 * own test, in its order: the whole count asked for, before it is cut to the disc. For a
 * file, a destination that leaves guest memory is not fetched for (no host read of a
 * guest-chosen size is made for one) and the read goes on as before, piece by piece.
 * io_read_now decides the read's result; this only looks. */
static int io_disc_read_span(uint32_t fd, uint32_t dst, uint32_t count, uint32_t *lba,
                             uint32_t *offset, uint32_t *bytes) {
    if (fd >= (uint32_t)(sizeof(s_fds) / sizeof(s_fds[0])) || !s_fds[fd].used) return 0;
    const Fd *f = &s_fds[fd];
    if (io_async_busy(fd) || count == 0u) return 0;
    if (f->kind == FD_KIND_RAW_DEVICE && f->raw_umd) {
        if (count > UINT32_MAX / IO_UMD_SECTOR_BYTES ||
            !sr_guest_span_writable(dst, count * IO_UMD_SECTOR_BYTES))
            return 0;
        if (f->off >= f->size) return 0;
        if (count > f->size - f->off) count = f->size - f->off;
        *lba = f->off;
        *offset = 0u;
        *bytes = count * IO_UMD_SECTOR_BYTES;
        return 1;
    }
    if (f->off >= f->size) return 0;
    if (f->kind != FD_KIND_FILE || f->host || f->flash0 || f->archive_vfs || f->pgd ||
        f->enhancement_data)
        return 0;
    if (count > f->size - f->off) count = f->size - f->off;
    *lba = f->lba;
    *offset = f->off;
    *bytes = count;
    /* Any view of guest memory will do: the file loop writes byte by byte, so a span through a
     * VRAM mirror is a read that works, and asking the bulk-pointer question would report it. */
    return sr_guest_span_writable_any_view(dst, count);
}

static IoDiscFetch *io_disc_fetch_start(uint32_t fd, uint32_t dst, uint32_t count) {
    uint32_t lba, offset, bytes;
    if (!io_disc_read_span(fd, dst, count, &lba, &offset, &bytes)) return NULL;
    int slot = 0;
    while (slot < IO_DISC_FETCH_MAX && s_io_disc_fetches[slot]) slot++;
    if (slot == IO_DISC_FETCH_MAX) return NULL;
    IoDiscFetch *fetch = (IoDiscFetch *)malloc(sizeof(*fetch) + bytes);
    if (!fetch) return NULL;
    fetch->lba = lba;
    fetch->offset = offset;
    fetch->bytes = bytes;
    fetch->got = 0u;
    fetch->owner_uid = sched_current_uid();
    fetch->work = sched_host_work_submit(io_disc_fetch_run, io_disc_fetch_drop, fetch);
    if (!fetch->work) {
        free(fetch);
        return NULL;
    }
    s_io_disc_fetches[slot] = fetch;
    return fetch;
}

static void io_disc_fetch_forget(const IoDiscFetch *fetch) {
    for (int i = 0; i < IO_DISC_FETCH_MAX; i++)
        if (s_io_disc_fetches[i] == fetch) s_io_disc_fetches[i] = NULL;
}

#ifdef SR_HLE_THREAD_SELFTEST
/* Fetches no reader has finished or abandoned yet. */
int sr_hle_test_io_disc_fetches_in_flight(void) {
    int n = 0;
    for (int i = 0; i < IO_DISC_FETCH_MAX; i++) n += s_io_disc_fetches[i] != NULL;
    return n;
}
#endif

/* A thread ended (sr_hle_release_thread_resources): the fetch it was waiting for has no reader
 * left. The worker may still be inside the host read, so the bytes go when that returns. */
void hle_io_release_thread(uint32_t thread_uid) {
    for (int i = 0; i < IO_DISC_FETCH_MAX; i++) {
        IoDiscFetch *fetch = s_io_disc_fetches[i];
        if (!fetch || fetch->owner_uid != thread_uid) continue;
        s_io_disc_fetches[i] = NULL;
        sched_host_work_abandon(fetch->work);
    }
}

/* Mods of the disc's files (iso_mods.c, #6047), before the game's first instruction: the image
 * opens here when mods are asked for, so their files are checked before anything is read, and
 * the player learns why one is not used. Without SR_MODS nothing happens, and the image opens at the
 * game's first use of it as before. */
void sr_mods_start(void) {
    const char *asked = getenv("SR_MODS");
    if (!asked || !asked[0] || iso_init() != 0) return;
    IsoModsState mods;
    iso_mods_state(&mods);
    char text[192];
    if (mods.off == ISO_MODS_OFF_ONLINE) {
        gui_toast(SR_MODS_OFF_HEAD, NK_UI_STR(RUNTIME_MODS_OFF_ONLINE));
    } else if (mods.off == ISO_MODS_OFF_RECORDING) {
        gui_toast(SR_MODS_OFF_HEAD, NK_UI_STR(RUNTIME_MODS_OFF_RECORDING));
    } else if (mods.off == ISO_MODS_OFF_STATES) {
        gui_toast(SR_MODS_OFF_HEAD, NK_UI_STR(RUNTIME_MODS_OFF_STATES));
    } else if (mods.off == ISO_MODS_OFF_NO_FOLDER) {
        gui_toast(SR_MODS_OFF_HEAD, NK_UI_STR(RUNTIME_MODS_OFF_NO_FOLDER));
    } else if (mods.off) {
        gui_toast(SR_MODS_OFF_HEAD, NK_UI_STR(RUNTIME_MODS_OFF_CHECK));
    } else if (mods.failed) {
        gui_toast(SR_MODS_OFF_HEAD, NK_UI_STR(RUNTIME_MODS_OFF_UNREAD));
    } else if (mods.left_out > 1u) {
        snprintf(text, sizeof(text), NK_UI_STR(RUNTIME_MODS_LEFT_OUT_FORMAT), mods.left_out);
        gui_toast(NK_UI_STR(RUNTIME_MODS_LEFT_OUT_HEAD), text);
    } else if (mods.left_out) {
        /* A reason is short; a folder's name can be any length. */
        if (strlen(mods.first_left_out) > 60u) snprintf(text, sizeof(text), "%s.", mods.first_reason);
        else snprintf(text, sizeof(text), "%.60s: %s.", mods.first_left_out, mods.first_reason);
        gui_toast(NK_UI_STR(RUNTIME_MOD_LEFT_OUT_HEAD), text);
    }
}

/* A read that failed because a mod's file is not the one the game started with. */
static void io_mod_lost_note(void) {
    char mod[256], text[192];
    if (!iso_mods_lost(mod)) return;
    snprintf(text, sizeof(text), NK_UI_STR(RUNTIME_MOD_LOST_FORMAT),
             strlen(mod) > 60u ? NK_UI_STR(RUNTIME_MOD_UNNAMED) : mod);
    gui_toast(NK_UI_STR(RUNTIME_MOD_LOST_HEAD), text);
}

/* iso_read for the read loops above: from the bytes fetched ahead when they cover the request. */
static int io_iso_read(uint32_t lba, uint32_t offset, void *dst, uint32_t bytes) {
    const IoDiscFetch *fetch = s_io_disc_serving;
    if (fetch && lba == fetch->lba && offset >= fetch->offset &&
        bytes <= fetch->got && offset - fetch->offset <= fetch->got - bytes) {
        memcpy(dst, fetch->data + (offset - fetch->offset), bytes);
        return (int)bytes;
    }
    const int got = iso_read(lba, offset, dst, bytes);
    if (got < 0) io_mod_lost_note();
    return got;
}

/* Only a guest thread on its own coroutine, with interrupts and dispatch enabled, can wait. */
static int io_read_caller_can_wait(void) {
    return sched_guest_thread_running() && sched_wait_permitted();
}

uint32_t h_IoRead(CpuState *s) {
    const uint32_t fd = hle_io_guest_fd(A0);
    const int on_umd = fd < (uint32_t)(sizeof(s_fds) / sizeof(s_fds[0])) && s_fds[fd].used &&
                       s_fds[fd].on_umd;
    if (!on_umd || !io_read_caller_can_wait()) return io_read_now(s);
    sched_vtime_refresh();
    const uint64_t started = sched_vtime_us();
    IoDiscFetch *fetch = sched_host_work_usable() ? io_disc_fetch_start(fd, A1, A2) : NULL;
    uint64_t host_ns = 0u;
    if (fetch) {
        sched_delay_current(IO_UMD_READ_MIN_US);
        while (!sched_host_work_done(fetch->work)) sched_delay_current(IO_DISC_FETCH_POLL_US);
        io_disc_fetch_forget(fetch);
        host_ns = sched_host_work_finish(fetch->work);
        s_io_disc_serving = fetch;
    }
    /* The descriptor as it is now: another thread may have closed and reopened it meanwhile. */
    const int sectors = s_fds[fd].used && s_fds[fd].raw_umd;   /* the block device counts sectors */
    const uint32_t result = io_read_now(s);   /* cannot wait: nothing else is served from the fetch */
    if (fetch) {
        s_io_disc_serving = NULL;
        const uint64_t now_ns = sr_perf_now_ns();
        if (now_ns)
            sr_perf_storage_read(SR_PERF_STORAGE_ISO, fetch->got,
                                 now_ns > host_ns ? now_ns - host_ns : 1u,
                                 fetch->got == fetch->bytes);
        free(fetch);
    }
    if (result & 0x80000000u) return result;
    const uint64_t drive_us = hle_io_umd_read_us(
        (uint64_t)result * (sectors ? IO_UMD_SECTOR_BYTES : 1u));
    sched_vtime_refresh();   /* a paced run: the host time the read itself took counts as waited */
    const uint64_t waited_us = sched_vtime_us() - started;
    if (waited_us < drive_us) sched_delay_parked(drive_us - waited_us, SR_PARK_IO_READ, result, started);
    if (sr_perf_windows_enabled) sr_perf_window_note_umd_us(started, sched_vtime_us());
    return result;
}
/* A direct save state put the thread back into the drive's time, which has just ended. */
uint32_t hle_io_read_restored(void) {
    uint64_t words[SR_PARK_WORDS], result;
    uint32_t released;
    sched_parked_words(words);
    (void)sched_finish_parked_delay(&result, &released);
    if (sr_perf_windows_enabled) sr_perf_window_note_umd_us(words[1], sched_vtime_us());
    return (uint32_t)result;
}
/* sceIoLseek32 and sceIoLseek32Async's completion: the same checks and the same seek rule. */
static uint32_t io_lseek32(CpuState *s, int synchronous) {
    /* a0=fd, a1=offset, a2=whence. Returns new position (32-bit). */
    uint32_t fd = hle_io_guest_fd(A0); int32_t off = (int32_t)A1; uint32_t whence = A2;
    if (fd < 3 && s_fds[fd].used && s_fds[fd].kind == FD_KIND_STD)
        return 0x80010009; /* baseline behavior preserved for standard streams */
    if (hle_fd_is_raw_umd(fd)) {
        if (io_async_busy(fd)) return SCE_ERROR_KERNEL_ASYNC_BUSY;
        uint32_t position = 0;
        uint32_t rc = hle_io_raw_umd_seek(&s_fds[fd], off, whence, &position);
        return rc != 0u ? rc : position;
    }
    uint32_t raw_error = hle_io_raw_fd_boundary(fd, IO_RAW_BOUNDARY_LSEEK32,
                                               "sceIoLseek32");
    if (raw_error != 0u) return raw_error;
    if (!hle_fd_is_file(fd)) return SCE_ERROR_KERNEL_BAD_FILE_DESCRIPTOR;
    if (whence >= 3u) return SCE_ERROR_KERNEL_INVALID_ARGUMENT;
    Fd *f = &s_fds[fd];
    if (io_async_busy(fd)) return SCE_ERROR_KERNEL_ASYNC_BUSY;
    uint32_t position = 0;
    uint32_t refused = io_seek_destination(f, off, whence,
                                           synchronous ? "sceIoLseek32" : "sceIoLseek32Async",
                                           &position, NULL);
    if (refused != 0u) return refused;
    f->off = position;
    return f->off;
}
uint32_t h_IoLseek32(CpuState *s) { return io_lseek32(s, 1); }
uint32_t io_lseek32_async_complete(CpuState *s) { return io_lseek32(s, 0); }
static uint32_t h_IoLseek(CpuState *s) {
    /* a0=fd, a2/a3=aligned 64-bit offset (a1 is skipped), t0=whence.
     * Returns the 64-bit position in v0:v1. */
    uint32_t fd = hle_io_guest_fd(A0);
    if (fd < 3 && s_fds[fd].used && s_fds[fd].kind == FD_KIND_STD) {
        s->r[3] = 0;
        return 0x80010009; /* baseline behavior preserved for standard streams */
    }
    if (hle_fd_is_raw_umd(fd)) {
        if (io_async_busy(fd)) {
            s->r[3] = 0xffffffffu;
            return SCE_ERROR_KERNEL_ASYNC_BUSY;
        }
        uint32_t position = 0;
        uint32_t rc = hle_io_raw_umd_seek(&s_fds[fd], (int64_t)(((uint64_t)A3 << 32) | A2),
                                          stack_arg(s, 0), &position);
        s->r[3] = rc != 0u ? 0xffffffffu : 0u;
        return rc != 0u ? rc : position;
    }
    uint32_t raw_error = hle_io_raw_fd_boundary(fd, IO_RAW_BOUNDARY_LSEEK64,
                                               "sceIoLseek");
    if (raw_error != 0u) { s->r[3] = 0xffffffffu; return raw_error; }
    if (!hle_fd_is_file(fd)) { s->r[3] = 0xFFFFFFFF; return SCE_ERROR_KERNEL_BAD_FILE_DESCRIPTOR; }
    int64_t off = (int64_t)(((uint64_t)A3 << 32) | A2);
    uint32_t whence = stack_arg(s, 0);
    if (io_async_busy(fd)) {
        s->r[3] = 0xFFFFFFFF;
        return SCE_ERROR_KERNEL_ASYNC_BUSY;
    }
    if (whence >= 3u) { s->r[3] = 0xFFFFFFFF; return SCE_ERROR_KERNEL_INVALID_ARGUMENT; }
    Fd *f = &s_fds[fd];
    uint32_t position = 0, error_high = 0xffffffffu;
    uint32_t refused = io_seek_destination(f, off, whence, "sceIoLseek", &position, &error_high);
    if (refused != 0u) { s->r[3] = error_high; return refused; }
    f->off = position;
    s->r[3] = 0;
    return position;
}
static uint32_t h_IoIoctl(CpuState *s) {
    /* a0=fd, a1=cmd, a2=indata, a3=inlen, t0=outdata, t1=outlen */
    return h_io_ioctl_args(hle_io_guest_fd(A0), A1, A2, A3, stack_arg(s, 0), stack_arg(s, 1));
}
static uint32_t h_IoClose(CpuState *s) {
    uint32_t fd = hle_io_guest_fd(A0);
    if (fd >= (uint32_t)(sizeof(s_fds) / sizeof(s_fds[0])) || !s_fds[fd].used)
        return SCE_ERROR_KERNEL_BAD_FILE_DESCRIPTOR;
    if (s_fds[fd].kind == FD_KIND_DIRECTORY || s_fds[fd].kind == FD_KIND_FAILED_OPEN)
        return SCE_ERROR_KERNEL_BAD_FILE_DESCRIPTOR;
    if (io_async_busy(fd))
        return SCE_ERROR_KERNEL_ASYNC_BUSY;
    /* PSP-HLE-STDIO-001 (docs/HARDWARE_ORACLE.md, PSP-3000): in both measured launch contexts
     * closing the Stdout handle is refused and closes nothing; a later write still returns its
     * count and sceKernelStdout returns the same handle. The error is the game context's
     * (HLE_STD_CLOSE_REFUSED_GAME_CONTEXT, hle_internal.h); the XMB launches answered
     * 0x800200D1. The descriptor number 1 answers as the Stdout handle does, as before.
     * UNMEASURED in either context: closing the Stdin or the Stderr handle, which answers the
     * Stdout refusal (hle_io_std_handle_close_refusal); closing descriptor 0 or 2 by its number,
     * which keeps the result it had before; sceIoCloseAsync of a standard handle
     * (h_IoCloseAsync). */
    if (s_fds[fd].kind == FD_KIND_STD && s_fds[fd].std_stream == 1u)
        return HLE_STD_CLOSE_REFUSED_GAME_CONTEXT;
    if (hle_std_handle_stream(A0) >= 0)
        return hle_io_std_handle_close_refusal(hle_std_handle_stream(A0));
    hle_fd_release(&s_fds[fd], s_fds[fd].kind == FD_KIND_STD);
    s_closed_res[fd] = 0;
    return 0;
}

static int ms0_stat_contained(const char *path, SrVfsDirEntry *entry, uint32_t *error);
static int stick_stat(const char *path, SrVfsDirEntry *entry, uint32_t *error, int exdata);

/* PPSSPP-derived, not PSP-measured. hrydgard/ppsspp 0dfe44b313d0b2c54d5ec82a7502b4b6492f6910,
 * g_HDRemasters and MountFileSystems. Use the mounted disc for identification.
 * Only the three Sora editions share their IDs with PSP releases. */
static const char *s_hd_disc;
static int s_exdata_missing;

static void io_identify_hd_disc(void) {
    uint32_t lba, size;
    ge_hd_double_uv = 0;
    s_hd_disc = NULL;
    s_exdata_missing = 0;
    if (iso_lookup("disc0:/PSP_GAME/PARAM.SFO", &lba, &size) || size < 20 || size > 65536) return;
    NkIsoMetadata meta = {0};
    uint8_t *sfo = malloc(size);
    int valid = sfo && iso_read(lba, 0, sfo, size) == (int)size && nk_iso_parse_sfo_buffer(sfo, size, &meta);
    free(sfo);
    if (!valid) return;
    const char *marker = NULL;
    const char *id = nk_iso_hd_candidate(meta.disc_id, &marker);
    if (!id) return;
    if (marker) {
        /* PPSSPP PSPLoaders.cpp at 4f87cb7ac3a5a818ffbe026c3a9509a02e77e9bc. */
        char text[4096];
        size_t n = strlen(marker);
        if (iso_lookup("disc0:/UMD_DATA.BIN", &lba, &size) || size < n || size > sizeof text ||
            iso_read(lba, 0, text, size) != (int)size) return;
        size_t i = 0;
        while (i <= size - n && memcmp(text + i, marker, n)) ++i;
        if (i > size - n) return;
    }
    s_hd_disc = id;
    ge_hd_double_uv = marker || !strcmp(id, "NPJB40002");
    fprintf(stderr, "HD disc %s: 16-bit UV scale %d (PPSSPP-derived, not PSP-measured)\n",
            id, ge_hd_double_uv ? 2 : 1);
}

#ifdef _WIN32
/* Bind the literal subfolder of the canonical stick. Canonicalizing the subfolder itself
 * would trust a junction to a different game. */
static int stick_root(wchar_t *root, int exdata) {
    if (!sr_vfs_canonical_root(sr_ms0_root(), root, SR_VFS_WIDE_CAP)) return 0;
    if (!exdata) return 1;
    size_t n = wcslen(root);
    if (n + 18 > SR_VFS_WIDE_CAP) return 0;
    return swprintf(root + n, SR_VFS_WIDE_CAP - n, L"EXDATA\\%hs\\", s_hd_disc) == 17;
}
#endif

/* Keep this device out of the disc, archives and legacy save import even on a miss. */
static uint32_t exdata_path(const char *path, char out[SR_CD_REL_MAX]) {
    if (!s_hd_disc) return HLE_KERNEL_ERROR_NO_SUCH_DEVICE;
    int n = snprintf(out, SR_CD_REL_MAX, "ms0:/EXDATA/%s", s_hd_disc);
    SrVfsDirEntry entry = {0};
    uint32_t error = 0;
    if (stick_stat(out, &entry, &error, 1) != 1 || !entry.is_dir) {
        if (!s_exdata_missing)
            fprintf(stderr, "exdata0: missing or inaccessible EXDATA/%s\n", s_hd_disc);
        s_exdata_missing = 1;
        return HLE_KERNEL_ERROR_NO_SUCH_DEVICE;
    }
    const char *tail = path + 8;
    if (*tail == '/' || *tail == '\\') tail++;
    if (!*tail) return 0;
    if (strchr(tail, ':') || strlen(tail) >= SR_CD_REL_MAX - (size_t)n - 1) return 0x80010016u;
    out[n++] = '/';
    while (*tail) {
        out[n++] = *tail == '\\' ? '/' : *tail;
        tail++;
    }
    if (out[n - 1] == '/') n--;
    out[n] = 0;
    return sr_cd_rel_is_acceptable(out + 5) ? 0 : 0x80010016u;
}

uint32_t hle_exdata_open(const char *path, uint32_t flags, int slot) {
    char mapped[SR_CD_REL_MAX];
    uint32_t rc = exdata_path(path, mapped);
    if (rc) return rc;
    if ((flags & 0x0703u) != 1u) return 0x8001000du;
    if (slot < 0) slot = hle_fd_allocate();
    if (slot < 3 || slot >= (int)(sizeof s_fds / sizeof s_fds[0])) return SCE_ERROR_KERNEL_TOO_MANY_OPEN_FILES;
#ifdef _WIN32
    wchar_t root[SR_VFS_WIDE_CAP];
    char *hp = host_path_alloc(mapped);
    FILE *fp = hp ? ms0_fopen_utf8(hp, L"rb") : NULL;
    free(hp);
    if (fp) {
        HANDLE file = (HANDLE)_get_osfhandle(_fileno(fp));
        BY_HANDLE_FILE_INFORMATION info;
        if (!stick_root(root, 1) || !sr_vfs_handle_is_contained(file, root) ||
            !GetFileInformationByHandle(file, &info) || info.nNumberOfLinks != 1) {
            fclose(fp);
            return 0x80010002u;
        }
    }
#else
    sr_cd_status status;
    FILE *fp = ms0_fopen_guest_utf8(mapped, L"rb", MS0_OPEN_EXISTING, &status);
#ifdef SR_CD_BACKEND_POSIX_AT
    /* An ordinary Memory Stick read allows hard links. EXDATA cannot trust their other names. */
    struct stat info;
    if (fp && (fstat(fileno(fp), &info) || info.st_nlink != 1)) {
        fclose(fp);
        return 0x80010002u;
    }
#endif
#endif
    if (!fp) return 0x80010002u;
    uint32_t size;
    if (!sr_stream_size_u32(fp, &size)) { fclose(fp); return 0x80010005u; }
    Fd *f = &s_fds[slot];
    memset(f, 0, sizeof(*f));
    f->kind = FD_KIND_FILE;
    f->used = 1;
    f->host = fp;
    f->size = size;
    snprintf(f->guest_path, sizeof f->guest_path, "%s", path);
    s_closed_res[slot] = 0;
    s_closed_async_state[slot] = IO_ASYNC_IDLE;
    return (uint32_t)slot;
}

#ifdef _WIN32
static int64_t ms0_file_seconds(FILETIME time) {
    uint64_t ticks = ((uint64_t)time.dwHighDateTime << 32) | time.dwLowDateTime;
    return (int64_t)(ticks / 10000000u) - 11644473600LL;
}

static void ms0_windows_metadata(SrVfsDirEntry *entry, DWORD attr, FILETIME created,
                                 FILETIME accessed, FILETIME modified) {
    entry->attributes = attr & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN);
    entry->created = ms0_file_seconds(created);
    entry->accessed = ms0_file_seconds(accessed);
    entry->modified = ms0_file_seconds(modified);
}
#elif defined(SR_CD_BACKEND_POSIX_AT) || defined(SR_CD_BACKEND_3DS)
static void ms0_posix_metadata(SrVfsDirEntry *entry, const struct stat *info,
                               int parent, const char *leaf) {
    entry->attributes = (info->st_mode & 0222) ? 0u : 1u;
    entry->accessed = info->st_atime;
    entry->modified = info->st_mtime;
    /* POSIX ctime is the last inode change. Use mtime if there is no birth time. */
    entry->created = info->st_mtime;
#if defined(SR_CD_BACKEND_POSIX_AT) && defined(__linux__)
    if (!S_ISREG(info->st_mode) && !S_ISDIR(info->st_mode)) return;
    int fd = openat(parent, leaf, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return;
    struct stat bound;
    if (!fstat(fd, &bound) && bound.st_dev == info->st_dev && bound.st_ino == info->st_ino) {
        int64_t created;
        uint8_t hidden;
        if (fgetxattr(fd, SR_CD_HIDDEN, &hidden, sizeof(hidden)) == sizeof(hidden) && hidden)
            entry->attributes |= 2u;
        if (fgetxattr(fd, SR_CD_CREATED, &created, sizeof(created)) == sizeof(created))
            entry->created = created;
#if defined(STATX_BTIME) && defined(AT_EMPTY_PATH) && !defined(__ANDROID__)
        else {
            struct statx birth;
            if (!statx(fd, "", AT_EMPTY_PATH, STATX_BTIME, &birth) && (birth.stx_mask & STATX_BTIME))
                entry->created = birth.stx_btime.tv_sec;
        }
#endif
    }
    close(fd);
#else
    (void)parent;
    (void)leaf;
#endif
}
#endif

/* The same FAT fields go to SceIoStat and SceIoDirent. Leave st_private to the caller. */
static void ms0_stat_write(uint32_t st, const SrVfsDirEntry *entry) {
    uint32_t permissions = entry->attributes & 1u ? 0555u : 0777u;
    MEM_W32(st, (entry->is_dir ? 0x1000u : 0x2000u) | permissions);
    MEM_W32(st + 4u, (entry->is_dir ? 0x10u : 0x20u) | entry->attributes);
    MEM_W32(st + 8u, (uint32_t)entry->size);
    MEM_W32(st + 12u, (uint32_t)(entry->size >> 32));
    rtc_write_file_time(st + 0x10u, entry->created, 0);
    rtc_write_file_time(st + 0x20u, entry->accessed, 1);
    rtc_write_file_time(st + 0x30u, entry->modified, 0);
}

/* Classify the initial FindFirstFileW result for an existing, contained host
 * directory.  An empty directory reports ERROR_FILE_NOT_FOUND for the `*`
 * pattern and is still an existing directory; every other initial failure is
 * an incomplete listing and must stay fail-closed. */
#ifdef _WIN32
static uint32_t vfs_overlay_initial_find_error(unsigned long error, int *found) {
    if (found) *found = 0;
    if (error == ERROR_FILE_NOT_FOUND) {
        if (found) *found = 1;
        return 0;
    }
    return 0x80010005u; /* SCE_KERNEL_ERROR_ERRNO_IO */
}
#elif defined(SR_CD_BACKEND_POSIX_AT) || defined(SR_CD_BACKEND_3DS)
/* The contained overlay listing. The directory is reached through the contained seam's
 * descriptor walk from the bound Memory Stick root, the walk every POSIX ms0: open
 * already takes: each component is opened with O_NOFOLLOW, so a link on the way is
 * refused where the Win32 arm refuses a directory resolving outside the root. The
 * listing reads that same descriptor, so no path is resolved twice. */
static uint32_t vfs_overlay_merge_dir_posix(const char *guest_path, SrVfsDirList *list,
                                            int *found) {
    char trimmed[SR_CD_REL_MAX + 16u], rel[SR_CD_REL_MAX];
    const char *tail = NULL;
    size_t n = strlen(guest_path);
    if (n >= sizeof(trimmed)) return 0;
    memcpy(trimmed, guest_path, n + 1u);
    /* A trailing separator names the same directory, as the Win32 host path does. */
    while (n > 0u && (trimmed[n - 1u] == '/' || trimmed[n - 1u] == '\\')) trimmed[--n] = '\0';
    if (sr_ms0_classify(trimmed, &tail) != SR_MS0_OWNED || !tail) return 0;
    while (*tail == '/' || *tail == '\\') tail++;
    if (*tail == '\0') rel[0] = '\0'; /* the root itself */
    else if (ms0_posix_guest_relpath(trimmed, rel, sizeof(rel)) != SR_CD_OK) return 0;
    sr_cd_root root;
    if (ms0_posix_root_open(&root) != SR_CD_OK) return 0;
    DIR *dir = NULL;
#ifdef SR_CD_BACKEND_3DS
    sr_cd_status st = sr_cd_fat_opendir(&root, rel, &dir);
    if (st != SR_CD_OK) {
        sr_cd_root_close(&root);
        if (st == SR_CD_NOT_FOUND) return 0;
        nk_guest_log("sceIoDopen: contained directory %s refused (%s)\n",
                guest_path, sr_cd_status_name(st));
        return sr_cd_psp_error(st);
    }
#else
    int dir_fd = -1;
    sr_cd_status st = sr_cd__at_walk(root.fd, rel, &dir_fd);
    sr_cd_root_close(&root);
    if (st == SR_CD_NOT_FOUND) return 0;
    if (st != SR_CD_OK) {
        nk_guest_log("sceIoDopen: refusing '%s': no directory reachable without a link "
                        "inside the configured Memory Stick root (%s)\n",
                guest_path, sr_cd_status_name(st));
        fflush(stderr);
        return 0x80010014u; /* SCE_KERNEL_ERROR_ERRNO_NOT_A_DIRECTORY, as on Win32 */
    }
    dir = fdopendir(dir_fd);
    if (!dir) {
        close(dir_fd);
        return 0x80010005u; /* SCE_KERNEL_ERROR_ERRNO_IO */
    }
#endif
    *found = 1;
    uint32_t rc = 0;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            if (errno != 0) {
                nk_guest_log("sceIoDopen: host enumeration of '%s' ended early (errno=%d); "
                                "refusing a short listing\n", guest_path, errno);
                rc = 0x80010005u;
            }
            break;
        }
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        struct stat child;
#ifdef SR_CD_BACKEND_3DS
        char child_rel[SR_CD_REL_MAX];
        if (!sr_cd_entry_name_is_acceptable(entry->d_name, strlen(entry->d_name))) {
            nk_guest_log("sceIoDopen: host name '%s' in '%s' is not a contained Memory Stick "
                            "name; skipping one entry\n", entry->d_name, guest_path);
            list->skipped++;
            continue;
        }
        sr_cd_status child_st = sr_cd__fat_leaf_rel(rel, entry->d_name, child_rel);
        if (child_st == SR_CD_OK) child_st = sr_cd_fat_stat(&root, child_rel, &child);
        if (child_st == SR_CD_NOT_FOUND) continue;
        if (child_st != SR_CD_OK) { rc = sr_cd_psp_error(child_st); break; }
#else
        if (fstatat(dirfd(dir), entry->d_name, &child, AT_SYMLINK_NOFOLLOW) != 0) {
            if (errno == ENOENT) continue; /* removed since readdir named it */
            nk_guest_log("sceIoDopen: host child of '%s' cannot be classified (errno=%d); "
                            "refusing a short listing\n", guest_path, errno);
            rc = 0x80010005u;
            break;
        }
#endif
        int is_dir = S_ISDIR(child.st_mode);
        size_t before = list->count;
        if (!is_dir && (uint64_t)child.st_size > UINT32_MAX) {
            nk_guest_log("sceIoDopen: host file '%s' exceeds the guest size limit; "
                            "skipping one entry\n", entry->d_name);
            list->skipped++;
        } else if (!sr_vfs_dirlist_merge(list, entry->d_name, is_dir,
                                         is_dir ? 0u : (uint64_t)child.st_size)) {
            rc = 0x80010008u; /* SCE_KERNEL_ERROR_NO_MEMORY */
            break;
        } else if (list->count > before) {
#ifdef SR_CD_BACKEND_3DS
            ms0_posix_metadata(&list->entries[before], &child, -1, NULL);
#else
            ms0_posix_metadata(&list->entries[before], &child, dirfd(dir), entry->d_name);
#endif
        }
    }
    closedir(dir);
#ifdef SR_CD_BACKEND_3DS
    sr_cd_root_close(&root);
#endif
    return rc;
}
#endif

/* Merge the writable host overlay's children for `guest_path` into `list`.
 *
 * `*found` reports whether the overlay actually has this directory; the return
 * value is 0 on success or a PSP error when the overlay has the directory but
 * it cannot be enumerated safely.  Containment stays fail-closed AND loud: a
 * host directory whose final path resolves outside the unified Memory Stick
 * root's canonical root is refused here and the refusal is the caller's
 * answer, so a planted junction can never be quietly papered over by the
 * index leg.  A missing unified-root directory that still exists as a
 * hierarchical tree under legacy SR_FSDIR is reported as a refused migration
 * (found stays 0) rather than silently listed from the old root.
 *
 * A single child the guest namespace cannot represent (an overlong name, or a
 * size the guest's 32-bit stat field cannot carry) is skipped and counted, not
 * escalated: one malformed entry must not destroy an otherwise-valid
 * directory.  A truncated enumeration IS escalated, because a short listing
 * the guest believes is complete is a correctness failure. */
static uint32_t vfs_overlay_merge_dir(const char *guest_path, SrVfsDirList *list, int *found, int exdata) {
    (void)exdata;
    *found = 0;
    char *hp = host_dir_path_alloc(guest_path);
    if (!hp) return 0;
    wchar_t *root = NULL;
    wchar_t *pattern = NULL;
    uint32_t rc = 0;
    if (sr_wide_path_alloc(hp, &root) && sr_wide_join_alloc(root, L"*", &pattern)) {
#ifdef _WIN32
        /* Canonical containment root is the unified Memory Stick root (issue
         * #334), not the legacy flat SR_FSDIR. SR_FSDIR remains only as the
         * legacy hierarchical-dir migration source checked below. */
        wchar_t canonical_ms[SR_VFS_WIDE_CAP];
        int ms_ok = stick_root(canonical_ms, exdata);

        HANDLE h_dir = CreateFileW(root, FILE_READ_ATTRIBUTES,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
        if (h_dir != INVALID_HANDLE_VALUE) {
            int contained = ms_ok && sr_vfs_handle_is_contained(h_dir, canonical_ms);
            CloseHandle(h_dir);
            if (!contained) {
                nk_guest_log(
                        "sceIoDopen: refusing '%s': host directory resolves outside the "
                        "configured Memory Stick root\n", guest_path);
                fflush(stderr);
                rc = 0x80010014u; /* SCE_KERNEL_ERROR_ERRNO_NOT_A_DIRECTORY */
            } else {
                WIN32_FIND_DATAW fd;
                HANDLE h_find = FindFirstFileW(pattern, &fd);
                if (h_find != INVALID_HANDLE_VALUE) {
                    *found = 1;
                    BOOL more = TRUE;
                    while (more && rc == 0) {
                        int dot = fd.cFileName[0] == L'.' &&
                                  (fd.cFileName[1] == L'\0' ||
                                   (fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0'));
                        if (!dot) {
                            int is_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                            char *child = NULL;
                            if (!sr_wide_to_utf8_alloc(fd.cFileName, &child)) {
                                nk_guest_log(
                                        "sceIoDopen: host child name is not convertible in '%s'; "
                                        "skipping one entry\n", guest_path);
                                list->skipped++;
                            } else if (!is_dir && fd.nFileSizeHigh != 0u) {
                                nk_guest_log(
                                        "sceIoDopen: host file '%s' exceeds the guest size limit; "
                                        "skipping one entry\n", child);
                                list->skipped++;
                                free(child);
                            } else {
                                size_t before = list->count;
                                if (!sr_vfs_dirlist_merge(list, child, is_dir,
                                                          is_dir ? 0u : (uint64_t)fd.nFileSizeLow))
                                    rc = 0x80010008u; /* SCE_KERNEL_ERROR_NO_MEMORY */
                                else if (list->count > before)
                                    ms0_windows_metadata(&list->entries[before], fd.dwFileAttributes,
                                                         fd.ftCreationTime, fd.ftLastAccessTime,
                                                         fd.ftLastWriteTime);
                                free(child);
                            }
                        }
                        if (rc == 0) more = FindNextFileW(h_find, &fd);
                    }
                    DWORD last_err = GetLastError();
                    FindClose(h_find);
                    if (rc == 0 && !more && last_err != ERROR_NO_MORE_FILES) {
                        nk_guest_log(
                                "sceIoDopen: host enumeration of '%s' ended early (error=%lu); "
                                "refusing a short listing\n", guest_path, last_err);
                        rc = 0x80010005u;
                    }
                } else {
                    DWORD first_error = GetLastError();
                    rc = vfs_overlay_initial_find_error(first_error, found);
                    if (rc != 0) {
                        nk_guest_log(
                                "sceIoDopen: initial host enumeration of '%s' failed "
                                "(error=%lu); refusing a short listing\n",
                                guest_path, (unsigned long)first_error);
                    }
                }
            }
        } else {
            DWORD open_err = GetLastError();
            if (open_err == ERROR_FILE_NOT_FOUND || open_err == ERROR_PATH_NOT_FOUND) {
                /* Unified-root directory missing: if the same relative path
                 * still exists as a hierarchical tree under legacy SR_FSDIR,
                 * log the refused migration once per attempt. *found stays 0
                 * so the guest sees not-found, never a silent dual-root list. */
                char *configured_fs = NULL;
                int configured_fs_present = 0;
                sr_utf8_env_alloc(L"SR_FSDIR", &configured_fs, &configured_fs_present);
                const char *fs_dir = configured_fs_present && configured_fs[0]
                                         ? configured_fs
                                         : "fs";
                const char *rel = NULL;
                if (sr_ms0_classify(guest_path, &rel) == SR_MS0_OWNED && rel) {
                    while (*rel == '/' || *rel == '\\') rel++;
                    if (*rel) {
                        size_t fs_len = strlen(fs_dir), rel_len = strlen(rel);
                        if (fs_len <= SIZE_MAX - rel_len - 2u) {
                            size_t lcap = fs_len + rel_len + 2u;
                            char *legacy = (char *)malloc(lcap);
                            if (legacy &&
                                sr_vfs_host_join_rel(fs_dir, rel, legacy, lcap, '\\') > 0) {
                                wchar_t *wlegacy = NULL;
                                if (sr_wide_path_alloc(legacy, &wlegacy)) {
                                    DWORD lattrs = GetFileAttributesW(wlegacy);
                                    if (lattrs != INVALID_FILE_ATTRIBUTES &&
                                        (lattrs & FILE_ATTRIBUTE_DIRECTORY)) {
                                        nk_guest_log(
                                                "sceIoDopen: '%s' exists under legacy SR_FSDIR "
                                                "but not the unified Memory Stick root; "
                                                "automatic migration is refused\n",
                                                guest_path);
                                        fflush(stderr);
                                    }
                                    free(wlegacy);
                                }
                            }
                            free(legacy);
                        }
                    }
                }
                free(configured_fs);
            }
        }
#elif defined(SR_CD_BACKEND_POSIX_AT) || defined(SR_CD_BACKEND_3DS)
        rc = vfs_overlay_merge_dir_posix(guest_path, list, found);
#else
        fprintf(stderr, "sceIoDopen: %s\n", sr_cd_backend_name());
        rc = sr_cd_psp_error(SR_CD_UNSUPPORTED_HOST);
#endif
    }
    free(pattern);
    free(root);
    free(hp);
    return rc;
}

/* Insert the FAT entries ahead of even names that sort before ".". Resolve the
 * parent by shortening the guest name, never by walking ".." on the host. */
static uint32_t ms0_dot_entries(const char *path, SrVfsDirList *list) {
    char folder[512];
    size_t n = strlen(path);
    if (n >= sizeof(folder)) return 0x80010024u;
    memcpy(folder, path, n + 1u);
    /* io_guest_path resolved the dots already and can only leave one slash at the end. */
    if (n && folder[n - 1u] == '/') folder[n - 1u] = '\0';
    const char *tail;
    if (sr_ms0_classify(folder, &tail) != SR_MS0_OWNED) return 0;
    if (*tail == '/') tail++;
    if (!*tail) return 0;
    if (!sr_vfs_dirlist_reserve(list, list->count + 2u)) return 0x80010008u;
    SrVfsDirEntry *dots = list->entries;
    memmove(dots + 2, dots, list->count * sizeof(*dots));
    list->count += 2u;
    memset(dots, 0, 2u * sizeof(*dots));
    for (int i = 0; i < 2; i++) {
        uint32_t error = 0;
        if (ms0_stat_contained(*folder ? folder : "ms0:", &dots[i], &error) <= 0)
            return error ? error : 0x80010002u;
        strcpy(dots[i].name, i ? ".." : ".");
        if (!i) {
            const char *slash = strrchr(tail, '/');
            folder[(slash ? slash : tail) - folder] = '\0';
        }
    }
    return 0;
}

static uint32_t h_io_dopen_path(const char *path) {
    if (!path) return 0x80010016u;
    if (io_iolog_on()) nk_guest_log("HLE_IoDopen: path='%s'\n", path);
    char mapped[SR_CD_REL_MAX];
    int exdata = io_is_exdata(path);
    if (exdata) {
        uint32_t rc = exdata_path(path, mapped);
        if (rc) return rc;
    } else if (!io_path_device_known(path)) return HLE_KERNEL_ERROR_NO_SUCH_DEVICE;
    if (io_path_equals_ci(path, "disc0:")) return 0x80010016u;
    IoRawDevicePath raw_device = io_raw_device_path(path);
    if (raw_device != IO_RAW_DEVICE_NONE) {
        if ((raw_device == IO_RAW_DEVICE_UMD0 && io_path_equals_ci(path, "umd0:")) ||
            (raw_device == IO_RAW_DEVICE_UMD1 && io_path_equals_ci(path, "umd1:")) ||
            (raw_device == IO_RAW_DEVICE_UMD_ALIAS && io_path_equals_ci(path, "umd:")))
            return 0x80020325u;
        return hle_io_raw_device_boundary(IO_RAW_BOUNDARY_DOPEN,
                                          "sceIoDopen", path, UINT32_MAX);
    }
    int fd = hle_fd_allocate();
    if (fd < 0) return SCE_ERROR_KERNEL_TOO_MANY_OPEN_FILES;
    uint32_t i = (uint32_t)fd;
    DirFd *d = &s_dirfds[i];
    memset(d, 0, sizeof(*d));
    d->used = 1; d->index = 0;
    memset(&s_fds[i], 0, sizeof(s_fds[i]));
    s_fds[i].used = 1;
    s_fds[i].kind = FD_KIND_DIRECTORY;
    s_closed_res[i] = 0;
    s_closed_async_state[i] = IO_ASYNC_IDLE;
    d->path = sr_asset_index_strdup(path);
    if (!d->path) { hle_dirfd_release_descriptor(i); return 0x80010014u; }
    if (sr_flash0_font_is_device_path(path)) {
        /* flash0: listings are materialized here like the merged namespace,
         * so Dread and Dclose need no device-specific code. */
        Flash0Sources sources;
        flash0_font_sources(&sources);
        sr_vfs_dirlist_init(&d->list);
        uint32_t font_dir_rc = sr_flash0_font_list_dir(path, &sources, &d->list);
        if (font_dir_rc != 0u) {
            hle_dirfd_release_descriptor(i);
            return font_dir_rc;
        }
        return i;
    }
    if (exdata) {
        int found;
        sr_vfs_dirlist_init(&d->list);
        uint32_t rc = vfs_overlay_merge_dir(mapped, &d->list, &found, 1);
        if (rc || !found) {
            hle_dirfd_release_descriptor(i);
            return rc ? rc : 0x80010002u;
        }
        sr_vfs_dirlist_sort(&d->list);
        return i;
    }
    int device_path = io_path_is_disc_device(path);
    int iso_first_result = -1;
    IsoDirEntry iso_first = {0};
    if (device_path) {
        iso_first_result = iso_list(path, 0, &iso_first);
        if (iso_first_result < 0) {
            uint32_t iso_lba = 0, iso_size = 0;
            /* A file on the ISO must not be shadowed by the extracted
             * directory index merely because its directory probe failed. */
            if (iso_lookup(path, &iso_lba, &iso_size) == 0) {
                hle_dirfd_release_descriptor(i);
                return 0x80010014u; /* SCE_KERNEL_ERROR_ERRNO_NOT_A_DIRECTORY */
            }
        }
    }
    /* One guest namespace, three possible sources, materialized here
     * so a listing the guest walks cannot change mid-walk.  An ISO
     * directory is the source sceIoOpen resolves first; the writable
     * overlay and then the extracted-data index fill in names the ISO
     * does not provide.  A missing ISO directory still reaches the
     * same overlay/index fallback below. */
    sr_vfs_dirlist_init(&d->list);

    if (iso_first_result >= 0) {
        d->list.exists = 1;
        for (uint32_t iso_index = 0;; iso_index++) {
            IsoDirEntry entry;
            int iso_result;
            if (iso_index == 0u) {
                entry = iso_first;
                iso_result = iso_first_result;
            } else {
                iso_result = iso_list(path, iso_index, &entry);
            }
            if (iso_result == 0) break;
            if (iso_result < 0) {
                hle_dirfd_release_descriptor(i);
                return 0x80010005u; /* SCE_KERNEL_ERROR_ERRNO_IO */
            }
            if (!sr_vfs_dirlist_merge_lba(
                    &d->list, entry.name, entry.is_dir,
                    entry.is_dir ? 0u : (uint64_t)entry.size,
                    entry.lba)) {
                hle_dirfd_release_descriptor(i);
                return 0x80010008u; /* SCE_KERNEL_ERROR_NO_MEMORY */
            }
            if (iso_index == UINT32_MAX) {
                hle_dirfd_release_descriptor(i);
                return 0x80010005u; /* SCE_KERNEL_ERROR_ERRNO_IO */
            }
        }
    }

    int overlay_found = 0;
    uint32_t overlay_rc = vfs_overlay_merge_dir(path, &d->list, &overlay_found, 0);
    if (overlay_rc != 0) {
        hle_dirfd_release_descriptor(i);
        return overlay_rc;
    }
    if (overlay_found) d->list.exists = 1;

    int wanted_variant = -2;
    /* The unpacked files and archives are the disc's: no Memory Stick folder lists them (#5928). */
    char *norm_key = sr_ms0_device_path(path) ? NULL : data_normalize_guest_key(path, &wanted_variant);
    if (norm_key) {
        if (s_data_archive_mode && data_archive_guest_path_allowed(path)) {
            int loose_found = 0;
            if (data_loose_merge_dir(norm_key, &d->list, &loose_found) != 0) {
                free(norm_key);
                hle_dirfd_release_descriptor(i);
                return 0x80010005u;
            }
            if (loose_found) d->list.exists = 1;
            if (sr_asset_index_list_dir(&s_data_index, norm_key,
                                        wanted_variant, &d->list) < 0) {
                free(norm_key);
                hle_dirfd_release_descriptor(i);
                return 0x80010008u;
            }
            if (sr_archive_vfs_list_dir(&s_archive_vfs, norm_key,
                                        wanted_variant, &d->list) < 0) {
                free(norm_key);
                hle_dirfd_release_descriptor(i);
                return 0x80010008u;
            }
        } else if (atomic_load_explicit(&s_data_state, memory_order_acquire) ==
                   SR_DATA_STATE_READY) {
            if (sr_asset_index_list_dir(&s_data_index, norm_key,
                                        wanted_variant, &d->list) < 0) {
                free(norm_key);
                hle_dirfd_release_descriptor(i);
                return 0x80010008u;
            }
        }
        free(norm_key);
    }

    /* ABSENT and EMPTY are different answers. Only a directory no
     * source has is a not-found; a directory that exists with no
     * representable children opens and reads back zero entries. */
    if (!d->list.exists) {
        hle_dirfd_release_descriptor(i);
        /* On the Memory Stick a missing folder is ENOENT: PSPAutotests
         * tests/io/directory/directory.expected, recorded on a PSP (#5973). Elsewhere no record
         * covers it, or a name that is a file in an archive, and the answer stays ENOTDIR. */
        return sr_ms0_device_path(path) ? 0x80010002u : 0x80010014u;
    }
    if (d->list.skipped != 0u) {
        nk_guest_log(
                "sceIoDopen: '%s' listing omits %zu entry/entries the guest "
                "namespace cannot represent\n", path, d->list.skipped);
    }
    sr_vfs_dirlist_sort(&d->list);
    if (overlay_found) {
        uint32_t error = ms0_dot_entries(path, &d->list);
        if (error) { hle_dirfd_release_descriptor(i); return error; }
    }
    return i;
}

static uint32_t h_IoDopen(CpuState *s) {
    char path[512];
    uint32_t rc = io_guest_path(A0, path, sizeof(path));
    return rc != 0u ? rc : h_io_dopen_path(path);
}

static uint32_t h_IoDread(CpuState *s) {
    uint32_t fd = A0, de = A1;
    uint32_t raw_error = hle_io_raw_fd_boundary(fd, IO_RAW_BOUNDARY_DREAD,
                                                "sceIoDread");
    if (raw_error != 0u) return raw_error;
    if (!hle_fd_is_directory(fd)) return SCE_ERROR_KERNEL_BAD_FILE_DESCRIPTOR;
    DirFd *d = &s_dirfds[fd];
    if (!de) return 0x80010009u; /* preserve baseline behavior for null pointer */
    if (d->index >= d->list.count) {
        if (!sr_guest_span_writable(de, 0x59u)) return 0x80010016u;
        MEM_W8(de + 0x58u, 0);
        return 0;
    }
    if (!sr_guest_span_writable(de, 0x158u)) return 0x80010016u;
    const SrVfsDirEntry *ve = &d->list.entries[d->index++];
    /* Clear d_stat and d_name only. The caller sets d_private at 0x158 once per loop. */
    for (uint32_t i = 0; i < 0x158u; i++) MEM_W8(de + i, 0);
    if (sr_ms0_classify(d->path, NULL) == SR_MS0_OWNED) {
        ms0_stat_write(de, ve);
    } else {
        MEM_W32(de, (ve->is_dir ? 0x1000u : 0x2000u) | 0x0124u);
        MEM_W32(de + 4u, ve->is_dir ? 0x0010u : 0x0020u);
        MEM_W32(de + 8u, (uint32_t)ve->size);
    }
    MEM_W32(de + 0x40u, ve->lba);
    for (uint32_t i = 0; ve->name[i]; i++) MEM_W8(de + 0x58u + i, (uint8_t)ve->name[i]);
    return 1;
}

static uint32_t h_IoDclose(CpuState *s) {
    uint32_t fd = A0;
    uint32_t raw_error = hle_io_raw_fd_boundary(fd, IO_RAW_BOUNDARY_DCLOSE,
                                                "sceIoDclose");
    if (raw_error != 0u) return raw_error;
    if (!hle_fd_is_directory(fd)) return SCE_ERROR_KERNEL_BAD_FILE_DESCRIPTOR;
    hle_dirfd_release_descriptor(fd);
    return 0;
}
/* PSPSDK's SceDevctlCmd contains a pointer to SceDevInf for SCE_PR_GETDEV
 * (0x02425818); its five words are maxClusters, freeClusters, maxSectors,
 * sectorSize, and sectorCount. The host root is the unified Memory Stick
 * root (issue #334) shared with ordinary sceIo* ms0: operations and savedata. */
#ifdef _WIN32
static int io_memstick_host_capacity(uint32_t info[5]) {
    char *host_root = host_dir_path_alloc("");
    wchar_t *host_root_wide = NULL;
    int path_ok = host_root && sr_wide_path_alloc(host_root, &host_root_wide);
    free(host_root);
    if (!path_ok) {
        free(host_root_wide);
        return 0;
    }

    DWORD sectors_per_cluster = 0, bytes_per_sector = 0;
    DWORD free_clusters = 0, total_clusters = 0;
    BOOL queried = GetDiskFreeSpaceW(host_root_wide, &sectors_per_cluster,
                                     &bytes_per_sector, &free_clusters,
                                     &total_clusters);
    free(host_root_wide);
    if (!queried || !sectors_per_cluster || !bytes_per_sector || !total_clusters ||
        sectors_per_cluster > INT32_MAX || bytes_per_sector > INT32_MAX)
        return 0;

    uint64_t cluster_bytes = (uint64_t)sectors_per_cluster * bytes_per_sector;
    if (!cluster_bytes) return 0;
    /* PSP-visible arithmetic is commonly 32-bit. Limit the reported volume to
     * the largest byte capacity those consumers can represent without wrap. */
    uint64_t max_clusters = total_clusters;
    uint64_t max_psp_clusters = UINT32_MAX / cluster_bytes;
    if (max_clusters > max_psp_clusters) max_clusters = max_psp_clusters;
    uint64_t available_clusters = free_clusters;
    if (available_clusters > max_clusters) available_clusters = max_clusters;
    uint64_t max_sectors = max_clusters * sectors_per_cluster;
    if (max_sectors > UINT32_MAX) return 0;

    info[0] = (uint32_t)max_clusters;
    info[1] = (uint32_t)available_clusters;
    info[2] = (uint32_t)max_sectors;
    info[3] = bytes_per_sector;
    info[4] = sectors_per_cluster;
    return 1;
}
#else /* !_WIN32: the same PSP-visible volume numbers from statvfs() ----------- */
static int io_memstick_host_capacity(uint32_t info[5]) {
    struct statvfs vfs;
#ifdef SR_CD_BACKEND_3DS
    sr_cd_root root;
    if (ms0_posix_root_open(&root) != SR_CD_OK) return 0;
    int queried = sr_cd_fat_space(&root, &vfs) == SR_CD_OK;
    sr_cd_root_close(&root);
    if (queried && (vfs.f_flag & ST_RDONLY)) vfs.f_bfree = vfs.f_bavail = 0;
#else
    char *host_root = host_dir_path_alloc("");
    int queried = host_root && statvfs(host_root, &vfs) == 0;
    free(host_root);
#endif
    if (!queried) return 0;
    /* statvfs reports fragment size; POSIX.1-2008 exposes no sector size, so
     * the PSP per-sector field carries the host fragment and the cluster
     * count is expressed in those same fragments. The PSP-visible clamp
     * below is the one that matters: a 32-bit consumer must not wrap. */
    uint32_t bytes_per_sector = vfs.f_frsize ? (uint32_t)vfs.f_frsize : (uint32_t)vfs.f_bsize;
    uint32_t sectors_per_cluster = 1u;
    if (!bytes_per_sector) return 0;
    uint64_t max_clusters = vfs.f_blocks;
    uint64_t max_psp_clusters = UINT32_MAX / (uint64_t)bytes_per_sector;
    if (max_clusters > max_psp_clusters) max_clusters = max_psp_clusters;
    uint64_t available_clusters = vfs.f_bavail < vfs.f_bfree ? vfs.f_bavail : vfs.f_bfree;
    if (available_clusters > max_clusters) available_clusters = max_clusters;
    uint64_t max_sectors = max_clusters * sectors_per_cluster;
    if (max_sectors > UINT32_MAX) return 0;
    info[0] = (uint32_t)max_clusters;
    info[1] = (uint32_t)available_clusters;
    info[2] = (uint32_t)max_sectors;
    info[3] = bytes_per_sector;
    info[4] = sectors_per_cluster;
    return 1;
}
#endif /* _WIN32 */

/* The Memory Stick card (#2161, #3745).
 *
 * The card holds 32 GiB, less the clusters the files under the Memory Stick folder occupy. All
 * games share the folder (#2744), so it must hold more than one game's files (#5615). It is the
 * write limit: a write that would grow the files past what the card has free is refused with the
 * PSP's no-space error and a named MEMSTICK_FULL line (io_memstick_card_admits), so a title
 * cannot fill the host drive through the Memory Stick (#3745).
 *
 * What the guest is told is a smaller card: 65535 clusters of 32 KiB (2 GiB less one cluster) in
 * 512-byte sectors. A title that multiplies the devctl words into a signed 32-bit byte count must
 * not read the size or the free space as negative (#3363). Its free space is the shown card's
 * size less what the files occupy, so a save the guest writes uses space, until 512 MiB are in
 * use. From there it stays at 1.5 GiB, room for any one game's saves or data install, while the
 * card has that much free, and then it is what the card really has free. It is never more than a
 * write can still use (io_memstick_effective_free bounds both). It comes from a walk of the
 * folder: a new one, or the last one while that is less than 2 seconds old and the game has
 * changed nothing since (io_memstick_shown_free).
 *
 * The sizes and the cluster are project-chosen, not measured from a console or taken from a FAT
 * format (32 KiB is the unit the savedata size calls count in). A PSP does report a large card's
 * real size (#3363), so showing a smaller one is a compatibility choice.
 *
 * The host volume's size and free space are host inputs: two machines, or one machine at two
 * moments, would tell the guest different numbers, and a title that checks free space before
 * saving can branch on them. Under the deterministic clock (SR_DETERMINISTIC_CLOCK=1) the free
 * space is therefore a function of the folder's contents alone, and every question walks: an older
 * walk's age would be host time. Without it, a host volume with
 * less room than the card has free reports its own smaller figure, so a nearly full host disk is
 * not hidden. A host disk that is really full still fails the write with a host error: nothing
 * here turns a failed write into success. */
#define IO_VIRTUAL_MS_SECTOR_BYTES 512u
#define IO_VIRTUAL_MS_SECTORS_PER_CLUSTER 64u
#define IO_VIRTUAL_MS_CLUSTERS NK_MEMSTICK_CLUSTERS   /* the card: 32 GiB */
#define IO_VIRTUAL_MS_SHOWN_CLUSTERS 65535u    /* what the guest sees: 2 GiB - 32 KiB, below 2^31 bytes */
#define IO_VIRTUAL_MS_SHOWN_FREE_FLOOR 49152u  /* 1.5 GiB */
#define IO_VIRTUAL_MS_CLUSTER_BYTES (IO_VIRTUAL_MS_SECTOR_BYTES * IO_VIRTUAL_MS_SECTORS_PER_CLUSTER)
#if IO_VIRTUAL_MS_CLUSTER_BYTES != NK_MEMSTICK_CLUSTER_BYTES
#error "The Saves page counts the card in other clusters than the runtime"
#endif
/* sceIoWrite past the card: the PSP's errno form of ENOSPC, 0x80010000 | 28, as 0x80010005 is
 * EIO (PPSSPP Core/HLE/ErrorCodes.h at 35d5a3a1 names it
 * SCE_KERNEL_ERROR_ERRNO_DEVICE_NO_FREE_SPACE). That a PSP's sceIoWrite answers it for a full
 * Memory Stick is UNMEASURED. */
#define IO_ERRNO_NO_FREE_SPACE 0x8001001cu

#ifdef SR_HLE_THREAD_SELFTEST
/* Test-only seam: a smaller card, so a test can fill it without writing 32 GiB. 0 (the
 * default) is the real card. */
static uint32_t s_test_card_clusters;
void sr_hle_test_set_memstick_card_clusters(uint32_t clusters) {
    s_test_card_clusters = clusters;
    io_memstick_changed();
}
/* Test-only seam: clusters in use besides the folder's files, for a file system on which a test
 * cannot make a large file without using the disk. */
static uint32_t s_test_card_used;
void sr_hle_test_set_memstick_used_clusters(uint32_t clusters) {
    s_test_card_used = clusters;
    io_memstick_changed();
}
#endif

static uint32_t io_memstick_card_clusters(void) {
#ifdef SR_HLE_THREAD_SELFTEST
    if (s_test_card_clusters) return s_test_card_clusters;
#endif
    return IO_VIRTUAL_MS_CLUSTERS;
}

/* Adds the clusters of every regular file under `dir` (a host path); links are not followed, so
 * the walk ends and has no depth cap. A stick folder that cannot be read returns 0: the
 * caller then reports the query as failed, which the guest sees as a host I/O error rather than a
 * guessed figure. A folder inside it that cannot be read to its end counts for what was read, and
 * is named once: one such folder must not refuse every save.
 *
 * A file or folder that vanishes during the walk, as another program's temporary files do, counts
 * for nothing (#5630).
 *
 * The walk costs one directory read per folder, and on Windows one open per file. Several capacity
 * queries in a row share one (io_memstick_shown_free); a write uses the running figure below. */
#ifdef SR_HLE_THREAD_SELFTEST
/* Test-only seam: runs once, after the walk has listed an entry of the stick folder and before it
 * looks at it. */
static void (*s_test_walk_hook)(void);
void sr_hle_test_set_memstick_walk_hook(void (*hook)(void)) { s_test_walk_hook = hook; }
static void io_virtual_ms_listed(void) {
    void (*hook)(void) = s_test_walk_hook;
    s_test_walk_hook = NULL;
    if (hook) hook();
}
#else
static void io_virtual_ms_listed(void) {}
#endif
/* Names a folder the walk left out, once per folder and for the first 32 of them. */
static void io_virtual_ms_skipped(const char *dir) {
    static char *named[32];
    static unsigned count;
    for (unsigned i = 0; i < count; i++)
        if (!strcmp(named[i], dir)) return;
    if (count == sizeof(named) / sizeof(named[0])) return;
    const size_t size = strlen(dir) + 1u;
    char *copy = (char *)malloc(size);
    if (!copy) return;
    memcpy(copy, dir, size);
    named[count++] = copy;
    fprintf(stderr, "HLE: the Memory Stick folder \"%s\" could not be read; its files do not count "
                    "toward the card's used space\n", dir);
}
#ifdef SR_HLE_THREAD_SELFTEST
/* Test-only seam: a folder whose host path ends in this name cannot be listed, as one that belongs
 * to another account. */
static const char *s_test_unlistable;
void sr_hle_test_set_memstick_unlistable(const char *name) { s_test_unlistable = name; }
static int io_virtual_ms_unlistable(const char *dir) {
    const size_t n = strlen(dir), tail = s_test_unlistable ? strlen(s_test_unlistable) : 0u;
    return tail > 0u && n >= tail && !strcmp(dir + n - tail, s_test_unlistable);
}
#else
static int io_virtual_ms_unlistable(const char *dir) { (void)dir; return 0; }
#endif
#ifdef _WIN32
/* The size of the file `name` in `dir` as the file itself has it. The size a directory listing
 * gives lags a file that is still open for writing (NTFS brings the entry up to date when the
 * handle closes), so a file the guest is writing would count fewer clusters than it holds and a
 * write past the card would be admitted (#3745). Leaves `*size` (the listing's) when the file
 * cannot be opened, and makes it 0 when the file is gone. */
static void io_virtual_ms_open_file_size(const char *dir, const wchar_t *name, uint64_t *size) {
    wchar_t *wide = NULL, *path = NULL;
    if (sr_wide_path_alloc(dir, &wide) && sr_wide_join_alloc(wide, name, &path)) {
        HANDLE file = CreateFileW(path, FILE_READ_ATTRIBUTES,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        LARGE_INTEGER bytes;
        if (file != INVALID_HANDLE_VALUE) {
            if (GetFileSizeEx(file, &bytes) && bytes.QuadPart >= 0) *size = (uint64_t)bytes.QuadPart;
            CloseHandle(file);
        } else if (GetLastError() == ERROR_FILE_NOT_FOUND) {
            *size = 0;
        }
    }
    free(wide);
    free(path);
}

static int io_virtual_ms_walk(const char *dir, uint64_t *clusters) {
    wchar_t *wide = NULL, *pattern = NULL;
    if (io_virtual_ms_unlistable(dir)) return 0;
    if (!sr_wide_path_alloc(dir, &wide) || !sr_wide_join_alloc(wide, L"*", &pattern)) {
        free(wide);
        free(pattern);
        return 0;
    }
    free(wide);
    WIN32_FIND_DATAW child;
    HANDLE handle = FindFirstFileW(pattern, &child);
    free(pattern);
    if (handle == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND;
    const uint64_t cluster_bytes = (uint64_t)IO_VIRTUAL_MS_SECTOR_BYTES *
                                   IO_VIRTUAL_MS_SECTORS_PER_CLUSTER;
    int ok = 1;
    do {
        if (child.cFileName[0] == L'.' &&
            (child.cFileName[1] == L'\0' ||
             (child.cFileName[1] == L'.' && child.cFileName[2] == L'\0')))
            continue;
        if (child.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
        io_virtual_ms_listed();
        if (child.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            char *name = NULL, *sub = NULL;
            if (!sr_wide_to_utf8_alloc(child.cFileName, &name) ||
                !(sub = sr_utf8_join_alloc(dir, name, SR_HOST_PATH_SEP)))
                ok = 0;
            else if (!io_virtual_ms_walk(sub, clusters) && !nk_platform_path_missing(sub))
                io_virtual_ms_skipped(sub);
            free(name);
            free(sub);
        } else {
            uint64_t size = ((uint64_t)child.nFileSizeHigh << 32) | child.nFileSizeLow;
            io_virtual_ms_open_file_size(dir, child.cFileName, &size);
            *clusters += (size + cluster_bytes - 1u) / cluster_bytes;
        }
    } while (ok && FindNextFileW(handle, &child));
    if (ok && GetLastError() != ERROR_NO_MORE_FILES && GetLastError() != ERROR_SUCCESS) ok = 0;
    FindClose(handle);
    return ok;
}
#else
static int io_virtual_ms_walk(const char *dir, uint64_t *clusters) {
    DIR *d = io_virtual_ms_unlistable(dir) ? NULL : opendir(dir);
    if (!d) return 0;
    const uint64_t cluster_bytes = (uint64_t)IO_VIRTUAL_MS_SECTOR_BYTES *
                                   IO_VIRTUAL_MS_SECTORS_PER_CLUSTER;
    int ok = 1;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(d);
        if (!entry) {
            if (errno != 0) ok = 0;
            break;
        }
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        char *child = sr_utf8_join_alloc(dir, entry->d_name, '/');
        struct stat st;
        io_virtual_ms_listed();
        if (!child || lstat(child, &st) != 0) {
            if (!child || errno != ENOENT) ok = 0;
        } else if (S_ISDIR(st.st_mode)) {
            if (!io_virtual_ms_walk(child, clusters) && !nk_platform_path_missing(child))
                io_virtual_ms_skipped(child);
        } else if (S_ISREG(st.st_mode)) {
            *clusters += ((uint64_t)st.st_size + cluster_bytes - 1u) / cluster_bytes;
        }
        free(child);
        if (!ok) break;
    }
    closedir(d);
    return ok;
}
#endif

/* The card's free clusters: its size less what the folder's files occupy. 0 when the folder
 * cannot be read, which the caller answers as a host I/O error rather than a guessed figure. */
static int io_memstick_card_free(uint64_t *free_clusters) {
    char *host_root = host_dir_path_alloc("");
    uint64_t used = 0;
    int ok = host_root && io_virtual_ms_walk(host_root, &used);
    free(host_root);
    if (!ok) {
        fprintf(stderr, "HLE: the Memory Stick folder could not be read to compute the card's "
                        "used space; answering a host I/O error\n");
        return 0;
    }
#ifdef SR_HLE_THREAD_SELFTEST
    used += s_test_card_used;
#endif
    const uint32_t clusters = io_memstick_card_clusters();
    *free_clusters = used < clusters ? clusters - used : 0u;
    return 1;
}

#ifdef SR_HLE_THREAD_SELFTEST
/* Test-only seam: stands in for the host volume query, so a test can give the same run two
 * different host free-space values. NULL (the default) measures the real host volume. */
static const uint32_t *s_test_host_capacity;
void sr_hle_test_set_host_capacity(const uint32_t info[5]) {
    static uint32_t held[5];
    if (info) memcpy(held, info, sizeof(held));
    s_test_host_capacity = info ? held : NULL;
}
/* Test-only seam: nonzero makes the host volume query fail, as an unreadable volume would. */
static int s_test_host_query_fails;
void sr_hle_test_fail_host_query(int fails) { s_test_host_query_fails = fails; }
#endif

static int io_memstick_host_query(uint32_t info[5]) {
#ifdef SR_HLE_THREAD_SELFTEST
    if (s_test_host_query_fails) return 0;
    if (s_test_host_capacity) {
        memcpy(info, s_test_host_capacity, 5u * sizeof(uint32_t));
        return 1;
    }
#endif
    return io_memstick_host_capacity(info);
}

/* The card's free clusters as a long write follows them, so that it does not walk the folder for
 * every cluster (#5630): the last walk's figure less every growth admitted since. The runtime's
 * own deletes, truncations and failed writes are not added back, so without other programs it is
 * never more than a walk would find, and it only ever admits: a write it has no room for walks
 * again before it is refused. Another program's files count from the next walk, at most
 * IO_MS_RUNNING_MS later. The host volume's own free space is asked every time.
 *
 * The figure a guest is told must be a walk's own (#5892): `exact` holds from the walk until the
 * game changes what the files occupy, and such a figure answers a capacity query for
 * IO_MS_SHOWN_MS, after which another program's files count. */
#define IO_MS_RUNNING_MS 30000u   /* 30 s of host time */
#define IO_MS_SHOWN_MS 2000u      /* 2 s of host time */
static struct {
    int valid;
    int exact;
    uint64_t free_clusters;
    uint64_t walked_ms;
    char root[1024];   /* the folder walked; a longer path is walked every time */
} s_ms_running;

static void io_memstick_running_start(uint64_t free_clusters) {
    const char *root = sr_ms0_root();
    s_ms_running.valid = root && strlen(root) < sizeof(s_ms_running.root);
    if (!s_ms_running.valid) return;
    memcpy(s_ms_running.root, root, strlen(root) + 1u);
    s_ms_running.exact = 1;
    s_ms_running.free_clusters = free_clusters;
    s_ms_running.walked_ms = sr_host_monotonic_ms();
}

void io_memstick_changed(void) { s_ms_running.exact = 0; }

static int io_memstick_running_free(uint64_t need, uint64_t *free_clusters) {
    const char *root = sr_ms0_root();
    if (!s_ms_running.valid || need > s_ms_running.free_clusters || !root ||
        strcmp(root, s_ms_running.root) != 0 ||
        sr_host_monotonic_ms() - s_ms_running.walked_ms >= IO_MS_RUNNING_MS)
        return 0;
    *free_clusters = s_ms_running.free_clusters;
    return 1;
}

/* The last walk's figure for a guest's question. 0 when a new walk must answer it; under the
 * deterministic clock always, so that no answer depends on the host's time. */
static int io_memstick_shown_free(uint64_t *free_clusters) {
    return s_ms_running.exact && !sched_clock_deterministic() &&
           sr_host_monotonic_ms() - s_ms_running.walked_ms < IO_MS_SHOWN_MS &&
           io_memstick_running_free(0u, free_clusters);
}

#ifdef SR_HLE_THREAD_SELFTEST
/* Test-only seams: how many walks of the folder have started, the running figure (0 when there is
 * none), a walk's own figure that leaves it alone, and a running figure that is due again in
 * `ms` milliseconds. */
static uint32_t s_test_card_walks;
uint32_t sr_hle_test_memstick_walks(void) { return s_test_card_walks; }
int sr_hle_test_memstick_running(uint64_t *free_clusters) {
    return io_memstick_running_free(0u, free_clusters);
}
int sr_hle_test_memstick_walked(uint64_t *free_clusters) {
    return io_memstick_card_free(free_clusters);
}
void sr_hle_test_memstick_running_due(uint32_t ms) {
    s_ms_running.walked_ms = sr_host_monotonic_ms() - IO_MS_RUNNING_MS + ms;
}
#endif

/* The free clusters a write that needs `need` more may use: the card's, and without the
 * deterministic clock no more than the host volume has free, in whole card clusters. `shown`,
 * unless NULL, is the figure the guest is told, never more (the rule is above, "The Memory Stick
 * card"). 0 when the folder or the host volume cannot be read (named on
 * stderr). */
static int io_memstick_effective_free(uint64_t need, uint64_t *free_clusters, uint32_t *shown) {
    if (!(shown ? io_memstick_shown_free(free_clusters)
                : io_memstick_running_free(need, free_clusters))) {
        s_ms_running.valid = 0;
#ifdef SR_HLE_THREAD_SELFTEST
        s_test_card_walks++;
#endif
        if (!io_memstick_card_free(free_clusters)) return 0;
        io_memstick_running_start(*free_clusters);
    }
    const uint64_t used = io_memstick_card_clusters() - *free_clusters;
    if (!sched_clock_deterministic()) {
        uint32_t host[5];
        if (!io_memstick_host_query(host)) {
            fprintf(stderr, "HLE: the host volume of the Memory Stick folder could not be "
                            "queried for its free space; answering a host I/O error\n");
            return 0;
        }
        const uint64_t host_free = (uint64_t)host[1] * host[3] * host[4] /
                                   IO_VIRTUAL_MS_CLUSTER_BYTES;
        if (host_free < *free_clusters) *free_clusters = host_free;
    }
    if (shown) {
        uint64_t tell = used < IO_VIRTUAL_MS_SHOWN_CLUSTERS - IO_VIRTUAL_MS_SHOWN_FREE_FLOOR
                            ? IO_VIRTUAL_MS_SHOWN_CLUSTERS - used
                            : IO_VIRTUAL_MS_SHOWN_FREE_FLOOR;
        if (tell > *free_clusters) tell = *free_clusters;
        *shown = (uint32_t)tell;
    }
    return 1;
}

int io_memstick_capacity(uint32_t info[5]) {
    uint64_t free_clusters = 0;
    uint32_t shown = 0;
    if (!io_memstick_effective_free(0u, &free_clusters, &shown)) return 0;
    uint32_t clusters = io_memstick_card_clusters();
    if (clusters > IO_VIRTUAL_MS_SHOWN_CLUSTERS) clusters = IO_VIRTUAL_MS_SHOWN_CLUSTERS;
    info[0] = clusters;
    info[1] = shown;
    info[2] = clusters * IO_VIRTUAL_MS_SECTORS_PER_CLUSTER;
    info[3] = IO_VIRTUAL_MS_SECTOR_BYTES;
    info[4] = IO_VIRTUAL_MS_SECTORS_PER_CLUSTER;
    return 1;
}

int io_memstick_card_admits(uint64_t old_end, uint64_t new_end, uint64_t *need_clusters,
                            uint64_t *free_clusters) {
    const uint64_t cluster = IO_VIRTUAL_MS_CLUSTER_BYTES;
    const uint64_t need = new_end > old_end
                              ? (new_end + cluster - 1u) / cluster - (old_end + cluster - 1u) / cluster
                              : 0u;
    uint64_t avail = 0;
    if (need_clusters) *need_clusters = need;
    if (free_clusters) *free_clusters = 0;
    if (need == 0u) return 1;
    if (!io_memstick_effective_free(need, &avail, NULL)) return -1;
    if (free_clusters) *free_clusters = avail;
    if (need > avail) return 0;
    s_ms_running.free_clusters -= need;
    io_memstick_changed();
    return 1;
}

/* sceIoWrite growing a Memory Stick file from old_end to new_end bytes: 0 when the card holds
 * it, else the error the guest gets, after a named line. Nothing has been written yet. */
static uint32_t io_memstick_write_admitted(const char *guest, uint64_t old_end, uint64_t new_end) {
    uint64_t need = 0, avail = 0;
    const int fits = io_memstick_card_admits(old_end, new_end, &need, &avail);
    if (fits > 0) return 0u;
    if (fits < 0) return 0x80010005u;   /* the folder could not be read: named above */
    nk_guest_log("HLE: MEMSTICK_FULL: sceIoWrite to %s would grow it to %llu bytes, which "
                    "needs %llu more 32 KiB clusters; the card has %llu free: answering "
                    "0x%08x (no free space), nothing written\n",
            guest, (unsigned long long)new_end, (unsigned long long)need,
            (unsigned long long)avail, IO_ERRNO_NO_FREE_SPACE);
    return IO_ERRNO_NO_FREE_SPACE;
}

static uint32_t h_IoDevctl(CpuState *s) {
    enum {
        IO_DEVCTL_GET_CAPACITY = 0x02425818u,
        IO_DEVCTL_CHECK_INSERTED = 0x02025806u,
        IO_DEVCTL_CHECK_READY = 0x02025801u,
        IO_DEVCTL_CHECK_MEDIUM = 0x02425823u,
        IO_DEVCTL_REGISTER_CALLBACK = 0x02415821u,
        IO_DEVCTL_UNREGISTER_CALLBACK = 0x02415822u,
        IO_DEVCTL_MSCM_REGISTER_CALLBACK = 0x02015804u,
        IO_DEVCTL_MSCM_UNREGISTER_CALLBACK = 0x02015805u,
        IO_DEVCTL_ERROR_UNSUPPORTED = 0x80010086u,
        IO_DEVCTL_ERROR_INVALID_ARGUMENT = 0x80010016u,
        IO_DEVCTL_ERROR_IO = 0x80010005u,
        IO_DEVCTL_UMD_DISC_TYPE = 0x01F20001u,
        IO_DEVCTL_UMD_PREPARE_CACHE = 0x01F100A4u,
        IO_UMD_TYPE_GAME = 0x10u
    };
    char device[128];
    uint32_t outdata = s->r[8], outlen = s->r[9];
    if (!A0 || !guest_cstr(A0, device, (int)sizeof(device)))
        return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
    const uint32_t device_rc = hle_io_assign_path_check(device);
    if (device_rc != 0u) return device_rc;
    const IoRawDevicePath raw_device = io_raw_device_path(device);
    uint32_t umd_sectors = 0u;
    /* Two UMD drive commands a title issues before reading the disc, served while a disc
     * image is open (behaviour reference: PPSSPP Core/HLE/sceIo.cpp sceIoDevctl):
     *  - 0x01F20001, the disc type: the output is eight aligned writable bytes and the type
     *    goes to its second word. It is PSP_UMD_TYPE_GAME, the type sceUmdGetDiscInfo reports
     *    and the only medium this runtime serves.
     *  - 0x01F100A4, prepare data in the drive cache: a four-byte argument naming the data.
     *    The runtime has no drive cache and serves every read from the image when it is
     *    made, so the command completes at once with nothing to do.
     * Any other command, a malformed call or the drive with no image keeps the named
     * boundary below. */
    if ((raw_device == IO_RAW_DEVICE_UMD0 || raw_device == IO_RAW_DEVICE_UMD1 ||
         raw_device == IO_RAW_DEVICE_UMD_ALIAS) &&
        iso_sector_count(&umd_sectors) == 0 && umd_sectors != 0u) {
        if (A1 == IO_DEVCTL_UMD_DISC_TYPE && (outdata & 3u) == 0u && outlen >= 8u &&
            sr_guest_span_writable(outdata, 8u)) {
            MEM_W32(outdata + 4u, IO_UMD_TYPE_GAME);
            return 0;
        }
        if (A1 == IO_DEVCTL_UMD_PREPARE_CACHE && A3 >= 4u && sr_guest_span_readable(A2, 4u))
            return 0;
    }
    if (raw_device != IO_RAW_DEVICE_NONE) {
        /* Name the command too: the raw-device boundary line does not carry it. */
        hle_note_devctl_refusal(device, A1, IO_DEVCTL_ERROR_UNSUPPORTED);
        return hle_io_raw_device_boundary(IO_RAW_BOUNDARY_DEVCTL,
                                          "sceIoDevctl", device, UINT32_MAX);
    }
    int is_memstick = strcmp(device, "ms0:") == 0 ||
                      strcmp(device, "fatms0:") == 0 ||
                      strcmp(device, "mscmhc0:") == 0 ||
                      strcmp(device, "memstick:") == 0;
    if (!is_memstick) {
        if (!io_path_device_known(device)) return HLE_KERNEL_ERROR_NO_SUCH_DEVICE;
        hle_note_devctl_refusal(device, A1, IO_DEVCTL_ERROR_UNSUPPORTED);
        return IO_DEVCTL_ERROR_UNSUPPORTED;
    }

    switch (A1) {
        case IO_DEVCTL_GET_CAPACITY: {
            if (A3 < 4u || A3 > INT32_MAX) return IO_DEVCTL_ERROR_INVALID_ARGUMENT;
            if (!A2 || !sr_guest_span_readable(A2, 4u))
                return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
            uint32_t info_addr = MEM_R32(A2);
            if (!info_addr || !sr_guest_span_writable(info_addr, 20u))
                return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
            uint32_t info[5];
            if (!io_memstick_capacity(info)) return IO_DEVCTL_ERROR_IO;
            for (uint32_t i = 0; i < 5u; i++) MEM_W32(info_addr + i * 4u, info[i]);
            return 0;
        }
        /* 0x02425823 is the fatms0: medium check games make before saving or
         * loading ("is a Memory Stick inserted?"). PPSSPP's sceIo.cpp answers it
         * with 1 while its Memory Stick is inserted, which this runtime's always
         * is; refusing it told games there was no Memory Stick (#341). */
        case IO_DEVCTL_CHECK_INSERTED:
        case IO_DEVCTL_CHECK_MEDIUM:
        case IO_DEVCTL_CHECK_READY: {
            if (outlen < 4u || outlen > INT32_MAX)
                return IO_DEVCTL_ERROR_INVALID_ARGUMENT;
            if (!outdata || !sr_guest_span_writable(outdata, 4u))
                return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
            MEM_W32(outdata, A1 == IO_DEVCTL_CHECK_READY ? 4u : 1u);
            return 0;
        }
        case IO_DEVCTL_REGISTER_CALLBACK:
        case IO_DEVCTL_UNREGISTER_CALLBACK:
        case IO_DEVCTL_MSCM_REGISTER_CALLBACK:
        case IO_DEVCTL_MSCM_UNREGISTER_CALLBACK: {
            if (A3 < 4u || A3 > INT32_MAX) return IO_DEVCTL_ERROR_INVALID_ARGUMENT;
            if (!A2 || !sr_guest_span_readable(A2, 4u))
                return SCE_KERNEL_ERROR_ILLEGAL_ADDR;
            uint32_t callback_uid = MEM_R32(A2);
            if (A1 == IO_DEVCTL_UNREGISTER_CALLBACK ||
                A1 == IO_DEVCTL_MSCM_UNREGISTER_CALLBACK)
                return memstick_callback_remove_first(callback_uid)
                           ? 0u : IO_DEVCTL_ERROR_INVALID_ARGUMENT;
            if (sr_callback_find_in_table(callback_uid) < 0 ||
                s_memstick_callback_count >= MEMSTICK_CALLBACK_MAX)
                return IO_DEVCTL_ERROR_INVALID_ARGUMENT;
            s_memstick_callbacks[s_memstick_callback_count++] = callback_uid;
            /* The runtime's Memory Stick is always inserted and assigned (the
             * inserted query above answers 1), so registering queues one
             * notification with argument 1 (inserted). sr_callback_notify only
             * marks it pending and wakes the owner; the body runs on the owning
             * thread at its next callback point. No later insert or eject event
             * exists in this runtime. */
            return sr_callback_notify(callback_uid, 1u);
        }
        default:
            hle_note_devctl_refusal(device, A1, IO_DEVCTL_ERROR_UNSUPPORTED);
            return IO_DEVCTL_ERROR_UNSUPPORTED;
    }
}

/* Asynchronous file requests wait in per-descriptor state. The runtime has no
 * host I/O worker, so one due request is completed at each later HLE import;
 * WaitAsync completes its target immediately because the guest explicitly
 * requested a wait. The deterministic two-import delay is synthetic policy,
 * not a measured PSP scheduling interval. */
static uint32_t io_async_submit(uint32_t fd, IoAsyncOp op, uint32_t a1,
                                uint32_t a2, uint32_t a3,
                                uint32_t stack0, uint32_t stack1) {
    const int raw_umd_queued = hle_fd_is_raw_umd(fd) &&
        (op == IO_ASYNC_OPEN || op == IO_ASYNC_READ || op == IO_ASYNC_LSEEK32 ||
         op == IO_ASYNC_LSEEK64 || op == IO_ASYNC_CLOSE);
    if (hle_fd_is_raw_device(fd) && !raw_umd_queued) {
        switch (op) {
        case IO_ASYNC_READ:
            return hle_io_raw_fd_boundary(fd, IO_RAW_BOUNDARY_READ_ASYNC,
                                          "sceIoReadAsync");
        case IO_ASYNC_WRITE:
            return hle_io_raw_fd_boundary(fd, IO_RAW_BOUNDARY_WRITE_ASYNC,
                                          "sceIoWriteAsync");
        case IO_ASYNC_LSEEK32:
            return hle_io_raw_fd_boundary(fd, IO_RAW_BOUNDARY_LSEEK32_ASYNC,
                                          "sceIoLseek32Async");
        case IO_ASYNC_LSEEK64:
            return hle_io_raw_fd_boundary(fd, IO_RAW_BOUNDARY_LSEEK64_ASYNC,
                                          "sceIoLseekAsync");
        case IO_ASYNC_IOCTL:
            return hle_io_raw_fd_boundary(fd, IO_RAW_BOUNDARY_IOCTL_ASYNC,
                                          "sceIoIoctlAsync");
        case IO_ASYNC_CLOSE:
            return hle_io_raw_fd_boundary(fd, IO_RAW_BOUNDARY_CLOSE_ASYNC,
                                          "sceIoCloseAsync");
        default:
            return hle_io_raw_device_boundary(IO_RAW_BOUNDARY_ASYNC_STATUS,
                                              "asynchronous I/O", NULL, fd);
        }
    }
    if (fd >= sizeof(s_fds) / sizeof(s_fds[0]) || !s_fds[fd].used ||
        (s_fds[fd].kind != FD_KIND_FILE && !raw_umd_queued &&
         !(s_fds[fd].kind == FD_KIND_FAILED_OPEN && op == IO_ASYNC_OPEN) &&
         !(s_fds[fd].kind == FD_KIND_STD &&
           (op == IO_ASYNC_WRITE || op == IO_ASYNC_CLOSE))))
        return SCE_ERROR_KERNEL_BAD_FILE_DESCRIPTOR;
    IoAsyncRequest *request = &s_fds[fd].async;
    if (io_async_busy(fd)) return SCE_ERROR_KERNEL_ASYNC_BUSY;
    int32_t priority = request->priority;
    uint32_t callback_uid = request->callback_uid;
    uint32_t callback_arg = request->callback_arg;
    memset(request, 0, sizeof(*request));
    request->state = IO_ASYNC_PENDING;
    s_io_async_pending++;
    request->op = op;
    request->submitted_epoch = s_io_dispatch_epoch;
    request->sequence = ++s_io_async_sequence;
    request->priority = priority;
    request->callback_uid = callback_uid;
    request->callback_arg = callback_arg;
    request->a1 = a1;
    request->a2 = a2;
    request->a3 = a3;
    request->stack0 = stack0;
    request->stack1 = stack1;
    s_closed_async_state[fd] = IO_ASYNC_IDLE;
    return 0u;
}

static uint32_t h_IoOpenAsync(CpuState *s) {
    char path[512];
    uint32_t rc = io_guest_path(A0, path, sizeof(path));
    if (rc != 0u) return rc;
    /* The UMD block device ("umd0:", "umd1:", "umd:") opens through the same request queue:
     * the I/O manager hands an asynchronous open to the descriptor's async thread, which runs
     * the device open sceIoOpen runs (uOFW src/kd/iofilemgr/iofilemgr.c, sceIoOpenAsync and
     * do_open; behaviour only, no code copied), so its flag refusal is sceIoOpen's and the
     * descriptor is the raw UMD sceIoOpen returns. Other raw devices keep their boundary. */
    if (io_raw_device_path(path) == IO_RAW_DEVICE_MSSTOR0P1)
        return hle_io_raw_device_boundary(IO_RAW_BOUNDARY_OPEN_ASYNC,
                                          "sceIoOpenAsync", path, UINT32_MAX);
    /* The host lookup runs now so the call can return the PSP-visible fd, but the
     * open itself stays a pending request on that fd, completed by the dispatch
     * tick like every other asynchronous request. A game registers the completion
     * callback with sceIoSetAsyncCallback on the returned fd, after this call;
     * completing here left nothing to notify, so a loader that waits for that
     * callback waited forever (#308). PPSSPP's sceIoOpenAsync likewise returns
     * the fd and completes the open on its async I/O thread, notifying the
     * callback then. */
    if (!io_is_exdata(path) && !io_path_device_known(path)) return HLE_KERNEL_ERROR_NO_SUCH_DEVICE;
    uint32_t fd = h_io_open_path(path, A1, -1);
    if ((fd == 0x80010002u || fd == 0x80010016u || fd == 0x80010015u) &&
        sr_ms0_device_path(path) && io_memstick_open_denied(path, 0))
        fd = 0x8001000du;
    /* PSP-HLE-IO-NAMES-001. A failed open owns a slot but has no file to read or write.
     * Keep manager errors and unsupported device operations at submission. */
    if (fd == 0x80010002u || fd == 0x8001000du || fd == 0x80010011u) {
        int slot = hle_fd_allocate();
        if (slot < 0) return SCE_ERROR_KERNEL_TOO_MANY_OPEN_FILES;
        Fd *entry = &s_fds[slot];
        memset(entry, 0, sizeof(*entry));
        entry->used = 1;
        entry->kind = FD_KIND_FAILED_OPEN;
        rc = io_async_submit((uint32_t)slot, IO_ASYNC_OPEN, fd, 0u, 0u, 0u, 0u);
        if (rc) hle_fd_release(entry, 0);
        return rc ? rc : (uint32_t)slot;
    }
    if (fd < sizeof(s_fds) / sizeof(s_fds[0]) && s_fds[fd].used &&
        ((hle_fd_is_raw_device(fd) && !hle_fd_is_raw_umd(fd)) ||
         io_async_submit(fd, IO_ASYNC_OPEN, fd, 0u, 0u, 0u, 0u) != 0u)) {
        /* A descriptor kind the request queue does not hold (the UMD with no disc image
         * open, as for sceIoOpen) completes at once. */
        s_fds[fd].async.state = IO_ASYNC_COMPLETE;
        s_fds[fd].async.op = IO_ASYNC_NONE;
        s_fds[fd].async.result = (int64_t)(int32_t)fd;
        s_fds[fd].async_res = (int64_t)(int32_t)fd;
    }
    return fd;
}

static uint32_t h_IoReadAsync(CpuState *s) {
    uint32_t fd = hle_io_guest_fd(A0);
    if (fd >= sizeof(s_fds) / sizeof(s_fds[0]))
        return SCE_ERROR_KERNEL_BAD_FILE_DESCRIPTOR;
    if (!s_fds[fd].used)
        return io_async_busy(fd) ?
               SCE_ERROR_KERNEL_ASYNC_BUSY : SCE_ERROR_KERNEL_BAD_FILE_DESCRIPTOR;
    uint32_t raw_error = hle_io_raw_async_fd_boundary(
        fd, IO_RAW_BOUNDARY_READ_ASYNC, "sceIoReadAsync");
    if (raw_error != 0u) return raw_error;
    if (s_fds[fd].kind == FD_KIND_STD) return 0x80010009u;
    if (hle_fd_is_raw_umd(fd)) {
        /* The I/O manager queues the request and its worker runs the device read, so the
         * device's refusals (a zero count, a destination that cannot hold every requested
         * sector, a read past the last sector) come back as the request's result, not from
         * the submission (uOFW src/kd/iofilemgr/iofilemgr.c do_read: async requests are
         * handed to the descriptor's async thread before df_read runs). The count is
         * sectors; the completion checks the whole destination span before any copy. */
        return io_async_submit(fd, IO_ASYNC_READ, A1, A2, 0u, 0u, 0u);
    }
    if (A2 != 0u && !sr_guest_span_writable(A1, A2)) return 0x80010016u;
    return io_async_submit(fd, IO_ASYNC_READ, A1, A2, 0u, 0u, 0u);
}

static uint32_t h_IoWriteAsync(CpuState *s) {
    uint32_t fd = hle_io_guest_fd(A0);
    /* As sceIoWrite: no PSP cell covers a write through the Stdin handle. UNMEASURED too, and
     * kept: a queued write through the Stdout or the Stderr handle completes as sceIoWrite. */
    if (hle_std_handle_stream(A0) == 0)
        return hle_io_std_handle_boundary(IO_STD_UNMEASURED_WRITE_ASYNC_STDIN,
                                          "sceIoWriteAsync", 0);
    if (fd >= sizeof(s_fds) / sizeof(s_fds[0]))
        return SCE_ERROR_KERNEL_BAD_FILE_DESCRIPTOR;
    if (!s_fds[fd].used)
        return io_async_busy(fd) ?
               SCE_ERROR_KERNEL_ASYNC_BUSY : SCE_ERROR_KERNEL_BAD_FILE_DESCRIPTOR;
    uint32_t raw_error = hle_io_raw_fd_boundary(
        fd, IO_RAW_BOUNDARY_WRITE_ASYNC, "sceIoWriteAsync");
    if (raw_error != 0u) return raw_error;
    /* On an idle PSP_O_RDONLY Memory Stick descriptor the PSP returns 0x80020323 at once and
     * queues nothing (ms0: PSP-HLE-IO-SEEK-002 io-edge-ms-write-async; fatms0:
     * PSP-HLE-IO-OPEN-001 io-write-async-fat). With a request pending (unmeasured) the busy
     * answer below comes first, as for sceIoWrite. A PSP answers the same on PSPLink's host0:
     * (io-write-async-host); here host0: only names extracted disc files, so it queues the write
     * like any other device, a known difference. */
    if (s_fds[fd].kind == FD_KIND_FILE && !s_fds[fd].writable &&
        !io_async_busy(fd) && (sr_ms0_device_path(s_fds[fd].guest_path) || io_is_exdata(s_fds[fd].guest_path)))
        return 0x80020323u;
    if (A2 != 0u && !sr_guest_span_readable(A1, A2)) return 0x80010016u;
    return io_async_submit(fd, IO_ASYNC_WRITE, A1, A2, 0u, 0u, 0u);
}

static uint32_t h_IoLseekAsync(CpuState *s) {
    uint32_t fd = hle_io_guest_fd(A0);
    if (fd >= sizeof(s_fds) / sizeof(s_fds[0]) || !s_fds[fd].used)
        return SCE_ERROR_KERNEL_BAD_FILE_DESCRIPTOR;
    if (io_async_busy(fd)) return SCE_ERROR_KERNEL_ASYNC_BUSY;
    uint32_t raw_error = hle_io_raw_async_fd_boundary(
        fd, IO_RAW_BOUNDARY_LSEEK64_ASYNC, "sceIoLseekAsync");
    if (raw_error != 0u) return raw_error;
    return io_async_submit(fd, IO_ASYNC_LSEEK64, A2, A3, 0u, stack_arg(s, 0), 0u);
}

static uint32_t h_IoLseek32Async(CpuState *s) {
    return io_async_submit(hle_io_guest_fd(A0), IO_ASYNC_LSEEK32, A1, A2, 0u, 0u, 0u);
}

static uint32_t h_IoIoctlAsync(CpuState *s) {
    uint32_t fd = hle_io_guest_fd(A0), in = A2, inlen = A3;
    if (fd >= sizeof(s_fds) / sizeof(s_fds[0]) || !s_fds[fd].used)
        return SCE_ERROR_KERNEL_BAD_FILE_DESCRIPTOR;
    if (io_async_busy(fd)) return SCE_ERROR_KERNEL_ASYNC_BUSY;
    uint32_t raw_error = hle_io_raw_fd_boundary(
        fd, IO_RAW_BOUNDARY_IOCTL_ASYNC, "sceIoIoctlAsync");
    if (raw_error != 0u) return raw_error;
    uint32_t out = stack_arg(s, 0), outlen = stack_arg(s, 1);
    if (inlen != 0u && !sr_guest_span_readable(in, inlen)) return 0x80010016u;
    if (outlen != 0u && !sr_guest_span_writable(out, outlen)) return 0x80010016u;
    return io_async_submit(fd, IO_ASYNC_IOCTL, A1, in, inlen, out, outlen);
}

static uint32_t io_async_query(uint32_t fd, uint32_t result_addr, int wait,
                               IoRawDeviceBoundary raw_boundary, const char *api) {
    fd = hle_io_guest_fd(fd);   /* the argument of the guest: a standard handle names its stream */
    uint32_t raw_error = hle_io_raw_async_fd_boundary(fd, raw_boundary, api);
    if (raw_error != 0u) return raw_error;
    if (fd >= sizeof(s_fds) / sizeof(s_fds[0]))
        return SCE_ERROR_KERNEL_BAD_FILE_DESCRIPTOR;
    if (result_addr != 0u && !sr_guest_span_writable(result_addr, 8u))
        return 0x80010016u;
    if (!s_fds[fd].used && s_closed_async_state[fd] == IO_ASYNC_IDLE)
        return SCE_ERROR_KERNEL_BAD_FILE_DESCRIPTOR;
    IoAsyncState *state = (s_fds[fd].used ||
                           s_fds[fd].async.state != IO_ASYNC_IDLE) ?
                          &s_fds[fd].async.state : &s_closed_async_state[fd];
    if (*state == IO_ASYNC_IDLE) return SCE_ERROR_KERNEL_NO_ASYNC;
    if (*state == IO_ASYNC_PENDING) {
        if (!wait) return 1u;
        uint32_t rc = io_async_complete_fd(fd);
        if (rc != 0u) return rc;
        state = (s_fds[fd].used || s_fds[fd].async.state != IO_ASYNC_IDLE) ?
                &s_fds[fd].async.state : &s_closed_async_state[fd];
    }
    int64_t result = (s_fds[fd].used || s_fds[fd].async.state != IO_ASYNC_IDLE) ?
                     s_fds[fd].async.result : s_closed_res[fd];
    if (result_addr != 0u) {
        MEM_W32(result_addr, (uint32_t)result);
        MEM_W32(result_addr + 4u, (uint32_t)((uint64_t)result >> 32));
    }
    *state = IO_ASYNC_IDLE;
    if (s_fds[fd].kind == FD_KIND_FAILED_OPEN) hle_fd_release(&s_fds[fd], 0);
    if (!s_fds[fd].used) s_closed_res[fd] = 0;
    return 0u;
}

static uint32_t h_IoWaitAsync(CpuState *s) {
    if (hle_log_on())
        fprintf(stderr, "HLE: IoWaitAsync fd=0x%x (from 0x%x)\n", A0, sched_current_uid());
    return io_async_query(A0, A1, 1, IO_RAW_BOUNDARY_ASYNC_STATUS, "sceIoWaitAsync");
}

static uint32_t h_IoPollAsync(CpuState *s) {
    return io_async_query(A0, A1, 0, IO_RAW_BOUNDARY_ASYNC_STATUS, "sceIoPollAsync");
}

static uint32_t h_IoGetAsyncStat(CpuState *s) {
    return io_async_query(A0, A2, A1 == 0u, IO_RAW_BOUNDARY_ASYNC_STATUS,
                          "sceIoGetAsyncStat");
}

static uint32_t h_IoWaitAsyncCB(CpuState *s) {
    uint32_t rc = io_async_query(A0, A1, 1, IO_RAW_BOUNDARY_ASYNC_STATUS,
                                 "sceIoWaitAsyncCB");
    if (rc == 0u && sr_thread_has_pending_callbacks(sched_current_uid()))
        sr_thread_dispatch_callbacks();
    return rc;
}

static uint32_t h_IoChangeAsyncPriority(CpuState *s) {
    uint32_t fd = hle_io_guest_fd(A0);
    if (fd >= sizeof(s_fds) / sizeof(s_fds[0]) || !s_fds[fd].used)
        return SCE_ERROR_KERNEL_BAD_FILE_DESCRIPTOR;
    uint32_t raw_error = hle_io_raw_async_fd_boundary(
        fd, IO_RAW_BOUNDARY_ASYNC_PRIORITY, "sceIoChangeAsyncPriority");
    if (raw_error != 0u) return raw_error;
    s_fds[fd].async.priority = (int32_t)A1;
    return 0u;
}

static uint32_t h_IoSetAsyncCallback(CpuState *s) {
    uint32_t fd = hle_io_guest_fd(A0), callback = A1;
    if (fd >= sizeof(s_fds) / sizeof(s_fds[0]) || !s_fds[fd].used)
        return SCE_ERROR_KERNEL_BAD_FILE_DESCRIPTOR;
    uint32_t raw_error = hle_io_raw_async_fd_boundary(
        fd, IO_RAW_BOUNDARY_ASYNC_CALLBACK, "sceIoSetAsyncCallback");
    if (raw_error != 0u) return raw_error;
    if (callback != 0u && !sr_callback_is_valid(callback)) return 0x800201a1u;
    s_fds[fd].async.callback_uid = callback;
    s_fds[fd].async.callback_arg = A2;
    return 0u;
}

static uint32_t h_IoCloseAsync(CpuState *s) {
    /* PSP-HLE-STDIO-001 measures only the synchronous close of Stdout, which closes nothing in
     * either launch context.
     * UNMEASURED: sceIoCloseAsync of a standard handle. Queueing a close that then succeeds
     * would invent a result, so it stops at a named boundary and nothing is queued or closed.
     * Descriptor 0, 1 or 2 named by its number keeps the queued close it had before. */
    const int std_stream = hle_std_handle_stream(A0);
    if (std_stream >= 0)
        return hle_io_std_handle_boundary(IO_STD_UNMEASURED_CLOSE_ASYNC, "sceIoCloseAsync",
                                          std_stream);
    return io_async_submit(A0, IO_ASYNC_CLOSE, 0u, 0u, 0u, 0u, 0u);
}

static uint32_t h_IoSync(CpuState *s) {
    char device[64];
    if (!guest_cstr(A0, device, sizeof(device))) return 0x80010016u;
    const uint32_t device_rc = hle_io_assign_path_check(device);
    if (device_rc != 0u) return device_rc;
    if (A1 != 0u) {
        fprintf(stderr,
                "SEMANTIC_BOUNDARY: IO_SYNC_ARGUMENT: nonzero sceIoSync unk "
                "values are not supported yet (0x80010086)\n");
        return 0x80010086u;
    }
    size_t device_len = strlen(device);
    if (!((device_len == 4u && sr_vfs_strnicmp(device, "ms0:", 4u) == 0) ||
          (device_len == 7u && sr_vfs_strnicmp(device, "fatms0:", 7u) == 0) ||
          (device_len == 7u && sr_vfs_strnicmp(device, "msfat0:", 7u) == 0))) {
        fprintf(stderr,
                "SEMANTIC_BOUNDARY: IO_SYNC_DEVICE: sceIoSync supports the Memory Stick "
                "device only; this device is not supported yet (0x80010086)\n");
        return 0x80010086u;
    }
    for (uint32_t fd = 3u; fd < sizeof(s_fds) / sizeof(s_fds[0]); fd++) {
        Fd *file = &s_fds[fd];
        if (file->host && file->async.state == IO_ASYNC_PENDING)
            (void)io_async_complete_fd(fd);
    }
    for (size_t fd = 3u; fd < sizeof(s_fds) / sizeof(s_fds[0]); fd++) {
        Fd *file = &s_fds[fd];
        if (!file->used || !file->host || !file->writable) continue;
        if (fflush(file->host) != 0 || !sreg_sync_file(file->host)) return 0x80010005u;
    }
    return 0u;
}
/* Parent directory of a host path (last separator). Returns 0 if no parent. */
#ifdef _WIN32
static int ms0_parent_path(const char *host_path, char *out, size_t cap) {
    if (!host_path || !out || cap == 0) return 0;
    const char *slash = strrchr(host_path, '\\');
    const char *slash_fwd = strrchr(host_path, '/');
    if (slash_fwd && (!slash || slash_fwd > slash)) slash = slash_fwd;
    if (!slash) return 0;
    size_t n = (size_t)(slash - host_path);
    if (n == 0 || n + 1u > cap) return 0;
    memcpy(out, host_path, n);
    out[n] = '\0';
    return 1;
}
#endif /* _WIN32 */

/* Parent must exist, be a directory, and stay inside the canonical ms root.
 * Missing parent -> not-found; non-directory parent -> is-a-directory;
 * outside root -> illegal path. Residual TOCTOU: containment is a by-path
 * check immediately before the subsequent Create/Move/Delete. */
#ifdef _WIN32
static uint32_t ms0_parent_contained_check(const char *hp, const wchar_t *canonical) {
    char parent[512];
    if (!ms0_parent_path(hp, parent, sizeof(parent))) return 0x80010005u;
    wchar_t *wp = NULL;
    if (!sr_wide_path_alloc(parent, &wp)) return 0x80010005u;
    DWORD attrs = GetFileAttributesW(wp);
    free(wp);
    if (attrs == INVALID_FILE_ATTRIBUTES) return 0x80010002u;
    if (!(attrs & FILE_ATTRIBUTE_DIRECTORY)) return 0x80010015u;
    if (!sr_vfs_dir_is_contained(parent, canonical)) return 0x80010016u;
    return 0;
}

/* The Windows rename itself (#3743), done after the by-name checks in h_IoRename, which only
 * classify the guest error. Two objects are pinned by open handles whose final paths must lie
 * inside the Memory Stick root:
 *   - the source, opened without following a link at its own name (a link there is renamed as
 *     itself, as MoveFileExW did); the folders above it are walked once, at this open;
 *   - the destination's folder, opened through links like every folder above the source (a link
 *     inside the root that stays inside it keeps working; where it really lands is checked).
 * The rename then goes through the source handle to a bare leaf name relative to the folder
 * handle, so no folder of either path is resolved by name after its handle is checked. Only the
 * leaf itself is looked up, inside the pinned folder; anything there already, a link included, is
 * kept and refuses the rename (ReplaceIfExists is off, #5620).
 *
 * Win32 SetFileInformationByHandle rewrites a rename's name into a full path and refuses a
 * RootDirectory with ERROR_INVALID_PARAMETER, so the rename calls ntdll's NtSetInformationFile
 * (class FileRenameInformation), resolved at run time. Without it the rename is refused with
 * 0x80010005 and a note; there is no fallback to a rename by path. The structures below are the
 * documented FILE_RENAME_INFORMATION and IO_STATUS_BLOCK layouts, declared here so no driver kit
 * header is needed; only the native class number 10 is ever passed, never a Win32
 * FILE_INFO_BY_HANDLE_CLASS value.
 *
 * The guarantee above is the Windows kernel's. Under a Windows API layer on another system
 * (Wine) the same calls run with that layer's semantics; nothing here detects or refuses it,
 * because the handle route there is no weaker than the by-name rename it replaces, and this code
 * claims no handle guarantee for it. */
typedef struct Ms0NtIoStatusBlock {
    union {
        LONG Status;
        PVOID Pointer;
    } u;
    ULONG_PTR Information;
} Ms0NtIoStatusBlock;
typedef struct Ms0NtRenameInformation {
    BOOLEAN ReplaceIfExists;
    HANDLE RootDirectory;
    ULONG FileNameLength; /* bytes, without a terminator */
    WCHAR FileName[1];
} Ms0NtRenameInformation;
#if defined(_WIN64)
_Static_assert(offsetof(Ms0NtRenameInformation, RootDirectory) == 8 &&
                   offsetof(Ms0NtRenameInformation, FileNameLength) == 16 &&
                   offsetof(Ms0NtRenameInformation, FileName) == 20 &&
                   sizeof(Ms0NtRenameInformation) == 24,
               "FILE_RENAME_INFORMATION x64 layout");
_Static_assert(sizeof(Ms0NtIoStatusBlock) == 16, "IO_STATUS_BLOCK x64 layout");
#endif
typedef LONG(NTAPI *Ms0NtSetInformationFileFn)(HANDLE, Ms0NtIoStatusBlock *, PVOID, ULONG, int);
#define MS0_NT_FILE_RENAME_INFORMATION 10
#define MS0_NT_STATUS_PENDING ((LONG)0x00000103L)
#define MS0_NT_STATUS_NO_SUCH_FILE ((LONG)0xC000000FL)
#define MS0_NT_STATUS_OBJECT_NAME_NOT_FOUND ((LONG)0xC0000034L)
#define MS0_NT_STATUS_OBJECT_NAME_COLLISION ((LONG)0xC0000035L)
#define MS0_NT_STATUS_OBJECT_PATH_NOT_FOUND ((LONG)0xC000003AL)

static uint32_t ms0_rename_win32_error(DWORD err) {
    return (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) ? 0x80010002u : 0x80010005u;
}

static uint32_t ms0_rename_nt_status(LONG status) {
    if (status == MS0_NT_STATUS_OBJECT_NAME_COLLISION) return 0x80010011u;
    return (status == MS0_NT_STATUS_NO_SUCH_FILE || status == MS0_NT_STATUS_OBJECT_NAME_NOT_FOUND ||
            status == MS0_NT_STATUS_OBJECT_PATH_NOT_FOUND) ? 0x80010002u : 0x80010005u;
}

/* Renames given up on because their end could not be awaited; each one's name buffer and status
 * block stay allocated (ms0_rename_nt). At the bound no further rename is started, so a guest that
 * repeats one keeps a few hundred KiB at most (#4487). */
#define MS0_RENAMES_KEPT_MAX 4u
static unsigned s_ms0_renames_kept;

#ifdef SR_HLE_THREAD_SELFTEST
/* Test-only faults (#4487): the native call stays pending and its wait fails; the 1-based
 * final-path check whose name grows between its two queries (1 the source, 2 the destination's
 * folder; 0 none); and the leaf check's scratch buffer cannot be allocated. */
static int s_test_rename_wait_fails;
static int s_test_rename_grow_check;
static int s_test_rename_checks;
static int s_test_rename_leaf_alloc_fails;
void sr_hle_test_rename_faults(int wait_fails, int grow_check, int leaf_alloc_fails) {
    s_test_rename_wait_fails = wait_fails;
    s_test_rename_grow_check = grow_check;
    s_test_rename_checks = 0;
    s_test_rename_leaf_alloc_fails = leaf_alloc_fails;
}
unsigned sr_hle_test_renames_kept(int reset) {
    unsigned kept = s_ms0_renames_kept;
    if (reset) s_ms0_renames_kept = 0;
    return kept;
}
#endif

/* The leaf handed to the native call must be one plain component under the same policy every
 * guest path component already passes (sr_vfs_is_safe_component: not empty, "." or "..", no
 * separator, colon, wildcard, redirect or control character, no trailing dot or space, no
 * reserved device name). The guest path was checked already; this repeats it on the exact
 * name the kernel will see. Returns 1 for a name the policy accepts, 0 for one it refuses (an
 * unconvertible name included) and -1 when the host could not allocate the check's scratch
 * buffer, which says nothing about the name. */
static int ms0_rename_leaf_ok(const wchar_t *leaf) {
    if (!leaf || !leaf[0]) return 0;
    int need = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, leaf, -1, NULL, 0, NULL, NULL);
    if (need <= 1) return 0;
    char *utf8 = NULL;
#ifdef SR_HLE_THREAD_SELFTEST
    if (!s_test_rename_leaf_alloc_fails)
#endif
        utf8 = (char *)malloc((size_t)need);
    if (!utf8) return -1;
    int ok = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, leaf, -1, utf8, need, NULL, NULL) == need &&
             sr_vfs_is_safe_component(utf8, (size_t)need - 1u);
    free(utf8);
    return ok;
}
#ifdef SR_HLE_THREAD_SELFTEST
int sr_hle_test_rename_leaf_ok(const wchar_t *leaf) { return ms0_rename_leaf_ok(leaf); }
#endif

/* Where an open handle's final path lies: 1 inside the root, 0 outside, -1 when it cannot be
 * told (the query failed, the host could not allocate, or the name changed length between the
 * two queries), which is not "outside". The compare is sr_vfs_handle_is_contained's: the
 * canonical root ends in '\\', so a prefix match aligns on a component boundary, and the root
 * itself is its name without that separator.
 *
 * The buffer is sized from the length the API reports: a legal name inside an extended-length
 * root can resolve past MAX_PATH * 2 units (a 250-byte leaf under a long root does), and a
 * fixed buffer refused such a source although MoveFileExW moved it. The bound is the longest
 * NT path, 32767 units plus the terminator. */
#define MS0_RENAME_FINAL_PATH_MAX 32768u
static int ms0_rename_handle_where(HANDLE h, const wchar_t *canonical_root) {
    const DWORD flags = FILE_NAME_NORMALIZED | VOLUME_NAME_DOS;
    size_t root_len = canonical_root ? wcslen(canonical_root) : 0u;
    if (root_len == 0 || canonical_root[root_len - 1u] != L'\\') return -1;
    wchar_t probe[1];
    /* Too small for any name: the call answers the needed size, terminator included. */
    const DWORD need = GetFinalPathNameByHandleW(h, probe, 1u, flags);
    if (need <= 1u || need > MS0_RENAME_FINAL_PATH_MAX) return -1;
    wchar_t *final_path = (wchar_t *)malloc((size_t)need * sizeof(wchar_t));
    if (!final_path) return -1;
    DWORD len = GetFinalPathNameByHandleW(h, final_path, need, flags);
#ifdef SR_HLE_THREAD_SELFTEST
    if (++s_test_rename_checks == s_test_rename_grow_check) len = need + 8u;
#endif
    int where;
    if (len == 0 || len >= need)
        where = -1; /* failed, or the name grew between the two queries */
    else if (len == root_len - 1u)
        where = _wcsnicmp(final_path, canonical_root, len) == 0;
    else if (len < root_len)
        where = 0;
    else
        where = _wcsnicmp(final_path, canonical_root, root_len) == 0;
    free(final_path);
    return where;
}

static uint32_t ms0_rename_where_error(int where) {
    return where < 0 ? 0x80010005u : 0x80010016u;
}

/* Renames the source handle to `leaf` inside the folder handle `dir`. */
static uint32_t ms0_rename_nt(HANDLE src, HANDLE dir, const wchar_t *leaf) {
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    Ms0NtSetInformationFileFn set_info =
        ntdll ? (Ms0NtSetInformationFileFn)(void (*)(void))GetProcAddress(ntdll, "NtSetInformationFile")
              : NULL;
    if (!set_info) {
        fprintf(stderr, "sceIoRename: ntdll NtSetInformationFile is unavailable; the rename is "
                        "refused (0x80010005), never done by path\n");
        return 0x80010005u;
    }
    if (s_ms0_renames_kept >= MS0_RENAMES_KEPT_MAX) {
        fprintf(stderr, "sceIoRename: RENAME_WAIT_FAILED: the end of %u earlier renames could not be "
                        "awaited; no further rename is started (0x80010005)\n", s_ms0_renames_kept);
        return 0x80010005u;
    }
    const size_t name_chars = wcslen(leaf);
    const size_t head = offsetof(Ms0NtRenameInformation, FileName);
    if (name_chars == 0 || name_chars > ((size_t)ULONG_MAX - head) / sizeof(WCHAR) - 1u)
        return 0x80010005u;
    const size_t name_bytes = name_chars * sizeof(WCHAR);
    const size_t total = head + name_bytes + sizeof(WCHAR);
    if (total < sizeof(Ms0NtRenameInformation)) return 0x80010005u;
    Ms0NtRenameInformation *ri = (Ms0NtRenameInformation *)calloc(1, total);
    if (!ri) return 0x80010005u;
    ri->ReplaceIfExists = FALSE;   /* a PSP never replaces: a name taken since the check is refused too */
    ri->RootDirectory = dir;
    ri->FileNameLength = (ULONG)name_bytes;
    memcpy(ri->FileName, leaf, name_bytes);
    Ms0NtIoStatusBlock *iosb = (Ms0NtIoStatusBlock *)calloc(1, sizeof(*iosb));
    if (!iosb) {
        free(ri);
        return 0x80010005u;
    }
    LONG status = MS0_NT_STATUS_PENDING;
#ifdef SR_HLE_THREAD_SELFTEST
    if (!s_test_rename_wait_fails)
#endif
        status = set_info(src, iosb, ri, (ULONG)total, MS0_NT_FILE_RENAME_INFORMATION);
    if (status == MS0_NT_STATUS_PENDING) {
        /* Neither half is expected: the source was opened without FILE_FLAG_OVERLAPPED, so the
         * kernel ends the call before it returns, and an endless wait on a handle opened with
         * SYNCHRONIZE fails only when the handle itself is broken. If the call pends all the
         * same, wait on the handle and take the status block's result. */
        DWORD waited = WAIT_FAILED;
#ifdef SR_HLE_THREAD_SELFTEST
        if (!s_test_rename_wait_fails)
#endif
            waited = WaitForSingleObject(src, INFINITE);
        status = waited == WAIT_OBJECT_0 ? iosb->u.Status : MS0_NT_STATUS_PENDING;
        if (status == MS0_NT_STATUS_PENDING) {
            /* The kernel may still hold the buffer and the status block, and nothing will tell
             * when it lets go: they are not freed or trusted, but counted. */
            s_ms0_renames_kept++;
            fprintf(stderr, "sceIoRename: RENAME_WAIT_FAILED: the rename's end could not be awaited "
                            "(wait=%lu); 0x80010005, its buffers stay allocated (%u of %u)\n",
                    waited, s_ms0_renames_kept, MS0_RENAMES_KEPT_MAX);
            return 0x80010005u;
        }
    }
    free(iosb);
    free(ri);
    return status >= 0 ? 0u : ms0_rename_nt_status(status);
}

static uint32_t ms0_rename_by_handle(const wchar_t *w_old, const wchar_t *w_new,
                                     const wchar_t *canonical) {
    wchar_t *dst_dir = NULL, *dst_name = NULL;
    if (!sr_wide_parent_alloc(w_new, &dst_dir) || !sr_wide_basename_alloc(w_new, &dst_name)) {
        free(dst_dir);
        free(dst_name);
        return 0x80010005u;
    }
    const int leaf_ok = ms0_rename_leaf_ok(dst_name);
    if (leaf_ok != 1) {
        free(dst_dir);
        free(dst_name);
        /* A refused name is the guest's illegal path; a host allocation failure is not. */
        return leaf_ok < 0 ? 0x80010005u : 0x80010016u;
    }
    size_t dir_len = wcslen(dst_dir);
    if (dir_len > 1u && dst_dir[dir_len - 1u] == L'\\' && dst_dir[dir_len - 2u] != L':')
        dst_dir[dir_len - 1u] = L'\0';
    uint32_t rc = 0;
    HANDLE dir = INVALID_HANDLE_VALUE;
    HANDLE src = CreateFileW(w_old, DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                             OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS,
                             NULL);
    /* The source keeps full sharing, as MoveFileExW's own open did: a guest descriptor or any
     * other handle the runtime holds on the file stays usable, and the rename succeeds for a
     * file the guest holds open. The handle pins the object, so a concurrent rename of it by
     * someone else cannot redirect this one. */
    int where = 1;
    if (src == INVALID_HANDLE_VALUE) {
        rc = ms0_rename_win32_error(GetLastError());
    } else if ((where = ms0_rename_handle_where(src, canonical)) != 1) {
        rc = ms0_rename_where_error(where);
    } else {
        /* The folder handle needs no DELETE (the kernel's own open of the target folder could
         * then conflict with it) and withholds delete sharing, so the folder cannot be renamed
         * or removed while it is the rename's root; it stays open until the call completes. */
        dir = CreateFileW(dst_dir, FILE_TRAVERSE | FILE_READ_ATTRIBUTES,
                          FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                          OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
        BY_HANDLE_FILE_INFORMATION info;
        if (dir == INVALID_HANDLE_VALUE)
            rc = ms0_rename_win32_error(GetLastError());
        else if ((where = ms0_rename_handle_where(dir, canonical)) != 1)
            rc = ms0_rename_where_error(where);
        else if (!GetFileInformationByHandle(dir, &info))
            rc = 0x80010005u;
        else if (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
            rc = 0x80010015u;
    }
    if (rc == 0) rc = ms0_rename_nt(src, dir, dst_name);
    if (dir != INVALID_HANDLE_VALUE) CloseHandle(dir);
    if (src != INVALID_HANDLE_VALUE) CloseHandle(src);
    free(dst_dir);
    free(dst_name);
    return rc;
}
#endif /* _WIN32 */

#define IO_ERROR_CROSS_DEVICE 0x80020322u
#define IO_ERROR_ACCESS 0x8001000du

/* Whether the path names a device this runtime knows a PSP to have, by its name without the unit
 * number; a path without a device counts too. Two records answer for a name that is no device
 * (PSPAutotests io/file/file.expected "Bad device", PSP-HLE-IO-NAMES-001 io-openasync-device);
 * none covers a write to the other devices named here, so they keep the answers they had. */
int io_path_device_known(const char *path) {
    static const char *const names[] = {
        "ms", "fatms", "msfat", "msstor", "disc", "umd", "isofs", "flash", "flashfat", "lflash",
        "host", "usbhost", "irda", "tty",
    };
    if (!path) return 0;
    const size_t device = strcspn(path, ":/\\");
    if (device == 0u || path[device] != ':') return 1;
    const size_t stem = strcspn(path, "0123456789:");
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (strlen(names[i]) == stem && sr_vfs_strnicmp(path, names[i], stem) == 0) return 1;
    return 0;
}

/* Where a PSP's sceIoRename puts `old_guest` when the game gives the new name `given`: in its own
 * folder, under the last part of that name, whatever folder it names, one that is not there included
 * (PSP-HLE-IO-NAMES-001 io-rename-*, #5620). The current directory plays no part in it either, so
 * `given` is the game's own text. Another device is 0x80020322, and fatms0: is the same one as ms0:.
 * Not measured, and refused here with 0x80010016 on every host: a source on another device, a source
 * or a new name whose last part is empty (a separator at its end), and a second colon in either name.
 * Only the device's colon ends anything: a name is never cut at another one.
 * 0 with the target's path in `target`, else the refusal. */
static uint32_t io_rename_target(const char *old_guest, const char *given, char *target, size_t size) {
    const char *leaf, *name;   /* first what follows the device, then the last part of it */
    if (sr_ms0_classify(old_guest, &leaf) != SR_MS0_OWNED) return 0x80010016u;
    if (sr_ms0_classify(given, &name) != SR_MS0_OWNED)
        return io_path_device_known(given) ? IO_ERROR_CROSS_DEVICE : 0x80010016u;
    /* PSPAutotests io/file/rename.expected records ms0 to host0 and wildcards in either name. */
    if (strpbrk(old_guest, "*?") || strpbrk(given, "*?")) return 0x80010016u;
    if (strchr(leaf, ':') || strchr(name, ':')) return 0x80010016u;
    for (const char *c = leaf; *c; c++) if (*c == '/' || *c == '\\') leaf = c + 1;
    for (const char *c = name; *c; c++) if (*c == '/' || *c == '\\') name = c + 1;
    const int n = snprintf(target, size, "%.*s%s", (int)(leaf - old_guest), old_guest, name);
    return *leaf && *name && n > 0 && (size_t)n < size ? 0u : 0x80010016u;
}

/* The next part of a path, past separators and "." parts: a PSP and Windows read DIR/./F as DIR/F
 * (#5619). */
static const char *io_path_next_part(const char *path) {
    for (;;) {
        path += strspn(path, "/\\");
        if (path[0] != '.' || strcspn(path, "/\\") != 1u) return path;
        path++;
    }
}

/* What is left of Memory Stick path `path` after `name`, compared by component without regard to
 * letter case: "" when both name one object, the rest when `path` lies below `name`, else NULL. */
static const char *io_memstick_below(const char *path, const char *name) {
    if (sr_ms0_classify(path, &path) != SR_MS0_OWNED || sr_ms0_classify(name, &name) != SR_MS0_OWNED)
        return NULL;
    for (;;) {
        path = io_path_next_part(path);
        name = io_path_next_part(name);
        const size_t len = strcspn(name, "/\\");
        if (len == 0u) return path;
        if (strcspn(path, "/\\") != len || sr_vfs_strnicmp(path, name, len) != 0) return NULL;
        path += len;
        name += len;
    }
}

#ifdef SR_HLE_THREAD_SELFTEST
/* Test the comparison with paths that have not gone through io_guest_path. */
const char *sr_hle_test_io_memstick_below(const char *path, const char *name) {
    return io_memstick_below(path, name);
}
#endif

/* An open descriptor on a file of the Memory Stick folder, its asynchronous open or close still
 * pending or not, whatever it was opened for. */
static int io_fd_on_memstick(const Fd *f) {
    return f->used && f->kind == FD_KIND_FILE && f->host && !f->flash0 && !f->on_umd &&
           f->guest_path[0] && sr_ms0_classify(f->guest_path, NULL) == SR_MS0_OWNED;
}

#ifdef SR_CD_BACKEND_POSIX_AT
/* Two paths equal but for letter case are one file, unless the folder holds both spellings. */
static int io_memstick_one_object(const char *a, const char *b) {
    char rel[SR_CD_REL_MAX], spelled[2][SR_CD_REL_MAX];
    const char *const guest[2] = {a, b};
    sr_cd_root root;
    if (ms0_posix_root_open(&root) != SR_CD_OK) return 0;
    int found = 1;
    for (int i = 0; i < 2 && found; i++)
        found = ms0_posix_guest_relpath(guest[i], rel, sizeof(rel)) == SR_CD_OK &&
                sr_cd_spell(&root, rel, spelled[i]) == SR_CD_OK;
    sr_cd_root_close(&root);
    return found && strcmp(spelled[0], spelled[1]) == 0;
}
#else
static int io_memstick_one_object(const char *a, const char *b) {
    (void)a;
    (void)b;
    return 1;
}
#endif

int io_memstick_has_writer(const char *folder) {
    for (size_t fd = 0; fd < sizeof(s_fds) / sizeof(s_fds[0]); fd++) {
        const Fd *f = &s_fds[fd];
        if (f->writable && io_fd_on_memstick(f) && io_memstick_below(f->guest_path, folder))
            return 1;
    }
    return 0;
}

/* Whether the game itself has the file open. The descriptor table decides, never the host: POSIX
 * deletes an open file, and Windows refuses one that any program holds. */
static int io_memstick_file_is_open(const char *guest) {
    for (size_t fd = 0; fd < sizeof(s_fds) / sizeof(s_fds[0]); fd++) {
        if (!io_fd_on_memstick(&s_fds[fd])) continue;
        const char *rest = io_memstick_below(s_fds[fd].guest_path, guest);
        if (rest && !*rest && io_memstick_one_object(s_fds[fd].guest_path, guest)) return 1;
    }
    return 0;
}

/* After a rename of old_guest to new_rel (from the root of the Memory Stick): the descriptors on
 * that file, or on files below that folder, stay open and answer to the new path from now on. */
static void io_memstick_follow_rename(const char *old_guest, const char *new_rel) {
    new_rel += strspn(new_rel, "/\\");
    for (size_t fd = 0; fd < sizeof(s_fds) / sizeof(s_fds[0]); fd++) {
        Fd *f = &s_fds[fd];
        const char *rest = io_fd_on_memstick(f) ? io_memstick_below(f->guest_path, old_guest) : NULL;
        if (!rest) continue;
        const char *colon = strchr(f->guest_path, ':');
        const int device = colon ? (int)(colon - f->guest_path) : 0;
        char moved[sizeof(f->guest_path)];
        const int n = snprintf(moved, sizeof(moved), "%.*s%s%s%s%s", device, f->guest_path,
                               colon ? ":/" : "", new_rel, *rest ? "/" : "", rest);
        if (n > 0 && (size_t)n < sizeof(moved)) memcpy(f->guest_path, moved, (size_t)n + 1u);
        else nk_guest_log("sceIoRename: the new path of an open file is too long to record; a later "
                          "sceIoRemove of it is not refused\n");
    }
}

/* After a rename that worked, on every host: what was at `old_guest` is at `new_guest` now, the
 * name it got (io_rename_target). */
static void io_renamed(const char *old_guest, const char *new_guest) {
    io_memstick_changed();
    sr_saves_claims_renamed(old_guest, new_guest);
}

/* sceIoRename(oldname, newname), for files and folders alike, as a PSP-3000 answered
 * (PSP-HLE-IO-NAMES-001 io-rename-*, #5620; PSPAutotests io/file/rename and io/file/file record the
 * same): the object gets the last part of the new name inside its own folder (io_rename_target). A
 * name taken there, its own included and in any case, is 0x80010011 and both stay; a source that is
 * not there is 0x80010002; another device is 0x80020322. Both given names wrong at once, a colon or
 * an empty last part in either and a new name with ".." are not measured. The object resolves beneath the unified
 * Memory Stick root, never the disc: POSIX uses the descriptor-relative rename in vfs_contained.h;
 * Windows keeps its verified-root by-name checks, then renames the pinned source inside its pinned
 * folder (ms0_rename_by_handle). A source on another device and traversal in its path fail closed
 * with EINVAL (0x80010016). */
#ifdef _WIN32
#ifdef SR_HLE_THREAD_SELFTEST
/* Test-only seam (#3743): runs once the by-name checks have passed and before the rename
 * touches the file system, so a test can swap a folder for a link in that window. */
static void (*s_test_rename_after_check)(void *);
static void *s_test_rename_after_check_ctx;
void sr_hle_test_set_rename_after_check(void (*hook)(void *), void *ctx) {
    s_test_rename_after_check = hook;
    s_test_rename_after_check_ctx = ctx;
}
#endif
static uint32_t h_IoRename(CpuState *s) {
    sr_savestate_user_write("sceIoRename");
    char oldpath[256], newpath[256];
    uint32_t path_rc = io_guest_path(A0, oldpath, sizeof(oldpath));
    if (path_rc == 0u) path_rc = io_guest_path(A1, newpath, sizeof(newpath));
    if (path_rc != 0u)
        return io_path_error(path_rc, 0x80010016u);
    char given[256], target[sizeof(oldpath) + sizeof(given)];
    if (!guest_cstr(A1, given, (int)sizeof(given))) return 0x80010016u;
    if (sr_flash0_font_is_device_path(oldpath) || sr_flash0_font_is_device_path(given))
        return sr_flash0_font_refuse_write(sr_flash0_font_is_device_path(oldpath) ? oldpath : given,
                                           "rename");
    const uint32_t refused = io_rename_target(oldpath, given, target, sizeof(target));
    if (refused) return refused;
    char *old_hp = host_path_alloc(oldpath);
    char *new_hp = host_path_alloc(target);
    if (!old_hp || !new_hp) {
        free(old_hp);
        free(new_hp);
        return 0x80010016u;
    }
    wchar_t canonical[SR_VFS_WIDE_CAP];
    if (!sr_vfs_canonical_root(sr_ms0_root(), canonical,
                               sizeof(canonical) / sizeof(wchar_t))) {
        free(old_hp);
        free(new_hp);
        return 0x80010005u;
    }
    uint32_t rc = ms0_parent_contained_check(old_hp, canonical);
    if (rc == 0) rc = ms0_parent_contained_check(new_hp, canonical);
    if (rc != 0) {
        free(old_hp);
        free(new_hp);
        return rc;
    }
    wchar_t *w_old = NULL, *w_new = NULL;
    if (!sr_wide_path_alloc(old_hp, &w_old) || !sr_wide_path_alloc(new_hp, &w_new)) {
        free(w_old);
        free(w_new);
        free(old_hp);
        free(new_hp);
        return 0x80010005u;
    }
    /* A name that is taken, by a file or a folder and its own name in any case included, is refused; a
     * source that is not there answers for itself below. */
    if (GetFileAttributesW(w_new) != INVALID_FILE_ATTRIBUTES &&
        GetFileAttributesW(w_old) != INVALID_FILE_ATTRIBUTES) {
        free(w_old);
        free(w_new);
        free(old_hp);
        free(new_hp);
        return 0x80010011u;
    }
    /* The checks above classify the guest error. ms0_rename_by_handle then pins the source and
     * the destination's folder by handle and checks where each really is, so a folder swapped
     * for a link after these checks is refused (0x80010016), never followed. There is no copy
     * fallback: like the POSIX renameat leg, the move is a rename or nothing. */
#ifdef SR_HLE_THREAD_SELFTEST
    if (s_test_rename_after_check) s_test_rename_after_check(s_test_rename_after_check_ctx);
#endif
    uint32_t moved = ms0_rename_by_handle(w_old, w_new, canonical);
    if (moved == 0u) {
        const char *new_rel = NULL;
        if (sr_ms0_classify(target, &new_rel) == SR_MS0_OWNED)
            io_memstick_follow_rename(oldpath, new_rel);
        io_renamed(oldpath, target);   /* the name it got, not the one it asked for */
    }
    free(w_old);
    free(w_new);
    free(old_hp);
    free(new_hp);
    return moved;
}
#endif /* _WIN32 */

/* sceIoMkdir(path): create the final component under the unified Memory Stick
 * root. Unknown device -> 0x80020321 (file.expected, "Bad device");
 * foreign/traversal -> EINVAL; missing parent -> ENOENT; already exists
 * -> EEXIST; CreateDirectoryW failure -> EIO. Intermediate components are not
 * created (PSP mkdir does not create parents). */
#ifdef _WIN32
static uint32_t h_IoMkdir(CpuState *s) {
    sr_savestate_user_write("sceIoMkdir");
    char path[256];
    uint32_t path_rc = io_guest_path(A0, path, sizeof(path));
    if (path_rc != 0u)
        return io_path_error(path_rc, 0x80010016u);
    if (sr_flash0_font_is_device_path(path)) return sr_flash0_font_refuse_write(path, "mkdir");
    if (!io_path_device_known(path)) return HLE_KERNEL_ERROR_NO_SUCH_DEVICE;
    char *hp = host_path_alloc(path);
    if (!hp) return 0x80010016u;
    wchar_t canonical[SR_VFS_WIDE_CAP];
    if (!sr_vfs_canonical_root(sr_ms0_root(), canonical,
                               sizeof(canonical) / sizeof(wchar_t))) {
        free(hp);
        return 0x80010005u;
    }
    uint32_t prc = ms0_parent_contained_check(hp, canonical);
    if (prc != 0) {
        free(hp);
        return prc;
    }
    wchar_t *wh = NULL;
    if (!sr_wide_path_alloc(hp, &wh)) {
        free(hp);
        return 0x80010005u;
    }
    DWORD attrs = GetFileAttributesW(wh);
    if (attrs != INVALID_FILE_ATTRIBUTES) {
        free(wh);
        free(hp);
        return 0x80010011u; /* EEXIST */
    }
    BOOL made = CreateDirectoryW(wh, NULL);
    DWORD err = made ? ERROR_SUCCESS : GetLastError();
    free(wh);
    free(hp);
    if (made) return 0;
    if (err == ERROR_ALREADY_EXISTS) return 0x80010011u;
    return 0x80010005u;
}
#endif /* _WIN32 */

#ifndef _WIN32
static uint32_t h_IoRename(CpuState *s) {
    sr_savestate_user_write("sceIoRename");
    char old_guest[256], new_guest[256], given[256], target[sizeof(old_guest) + sizeof(given)];
    char old_rel[SR_CD_REL_MAX], new_rel[SR_CD_REL_MAX];
    uint32_t path_rc = io_guest_path(A0, old_guest, sizeof(old_guest));
    if (path_rc == 0u) path_rc = io_guest_path(A1, new_guest, sizeof(new_guest));
    if (path_rc != 0u)
        return io_path_error(path_rc, ms0_posix_psp_error(SR_CD_INVALID_PATH));
    if (!guest_cstr(A1, given, (int)sizeof(given))) return ms0_posix_psp_error(SR_CD_INVALID_PATH);
    if (sr_flash0_font_is_device_path(old_guest) || sr_flash0_font_is_device_path(given))
        return sr_flash0_font_refuse_write(sr_flash0_font_is_device_path(old_guest) ? old_guest : given,
                                           "rename");
    const uint32_t refused = io_rename_target(old_guest, given, target, sizeof(target));
    if (refused) return refused;
    sr_cd_status st = ms0_posix_guest_relpath(old_guest, old_rel, sizeof(old_rel));
    if (st == SR_CD_OK) st = ms0_posix_guest_relpath(target, new_rel, sizeof(new_rel));
    if (st != SR_CD_OK) return ms0_posix_psp_error(st);

    sr_cd_root root;
    st = ms0_posix_root_open(&root);
    if (st == SR_CD_OK) {
        const char *slash = strrchr(new_rel, '/');
        st = sr_cd_rename_leaf(&root, old_rel, slash ? slash + 1 : new_rel);
        sr_cd_root_close(&root);
        if (st == SR_CD_OK) io_memstick_follow_rename(old_guest, new_rel);
    }
    if (st == SR_CD_OK) io_renamed(old_guest, target);   /* the name it got, not the one it asked for */
    return ms0_posix_psp_error(st);
}

static uint32_t h_IoMkdir(CpuState *s) {
    sr_savestate_user_write("sceIoMkdir");
    char guest[256], rel[SR_CD_REL_MAX];
    uint32_t path_rc = io_guest_path(A0, guest, sizeof(guest));
    if (path_rc != 0u)
        return io_path_error(path_rc, ms0_posix_psp_error(SR_CD_INVALID_PATH));
    if (sr_flash0_font_is_device_path(guest)) return sr_flash0_font_refuse_write(guest, "mkdir");
    if (!io_path_device_known(guest)) return HLE_KERNEL_ERROR_NO_SUCH_DEVICE;
    sr_cd_status st = ms0_posix_guest_relpath(guest, rel, sizeof(rel));
    if (st != SR_CD_OK) return ms0_posix_psp_error(st);

    sr_cd_root root;
    st = ms0_posix_root_open(&root);
    if (st == SR_CD_OK) {
        st = sr_cd_mkdir_leaf(&root, rel);
        sr_cd_root_close(&root);
    }
    return ms0_posix_psp_error(st);
}
#endif /* !_WIN32 */

/* sceIoRemove(path): delete one regular file under the unified Memory Stick
 * root through the contained-delete seam. Foreign/traversal -> EINVAL;
 * missing -> ENOENT; delete failure -> EIO. As PSPAutotests recorded on a PSP
 * (io/file/file.expected, "Remove"): a directory, and a file the game has open,
 * which stays, -> 0x8001000d; an unknown device -> 0x80020321. */
#ifdef _WIN32
static uint32_t h_IoRemove(CpuState *s) {
    sr_savestate_user_write("sceIoRemove");
    char path[256];
    uint32_t path_rc = io_guest_path(A0, path, sizeof(path));
    if (path_rc != 0u)
        return io_path_error(path_rc, 0x80010016u);
    if (sr_flash0_font_is_device_path(path)) return sr_flash0_font_refuse_write(path, "remove");
    if (!io_path_device_known(path)) return HLE_KERNEL_ERROR_NO_SUCH_DEVICE;
    char *hp = host_path_alloc(path);
    if (!hp) return 0x80010016u;
    wchar_t canonical[SR_VFS_WIDE_CAP];
    if (!sr_vfs_canonical_root(sr_ms0_root(), canonical,
                               sizeof(canonical) / sizeof(wchar_t))) {
        free(hp);
        return 0x80010005u;
    }
    wchar_t *wh = NULL;
    if (!sr_wide_path_alloc(hp, &wh)) {
        free(hp);
        return 0x80010005u;
    }
    DWORD attrs = GetFileAttributesW(wh);
    free(wh);
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        free(hp);
        return 0x80010002u;
    }
    if ((attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_READONLY)) || io_memstick_file_is_open(path)) {
        free(hp);
        return IO_ERROR_ACCESS;
    }
    int was_dir = 0;
    int ok = sr_vfs_delete_contained_leaf(hp, canonical, &was_dir);
    io_memstick_changed();
    free(hp);
    return ok ? 0 : 0x80010005u;
}
#endif /* _WIN32 */

#ifndef _WIN32
static uint32_t h_IoRemove(CpuState *s) {
    sr_savestate_user_write("sceIoRemove");
    char guest[256], rel[SR_CD_REL_MAX];
    uint32_t path_rc = io_guest_path(A0, guest, sizeof(guest));
    if (path_rc != 0u)
        return io_path_error(path_rc, ms0_posix_psp_error(SR_CD_INVALID_PATH));
    if (sr_flash0_font_is_device_path(guest)) return sr_flash0_font_refuse_write(guest, "remove");
    if (!io_path_device_known(guest)) return HLE_KERNEL_ERROR_NO_SUCH_DEVICE;
    sr_cd_status st = ms0_posix_guest_relpath(guest, rel, sizeof(rel));
    if (st != SR_CD_OK) return ms0_posix_psp_error(st);
    if (io_memstick_file_is_open(guest)) return IO_ERROR_ACCESS;

    sr_cd_root root;
    st = ms0_posix_root_open(&root);
    if (st == SR_CD_OK) {
#ifdef SR_CD_BACKEND_POSIX_AT
        st = sr_cd_delete_file_ex(&root, rel, 1);
#else
        st = sr_cd_delete_file(&root, rel);
#endif
        sr_cd_root_close(&root);
    }
    io_memstick_changed();
    return st == SR_CD_IS_DIRECTORY ? IO_ERROR_ACCESS : ms0_posix_psp_error(st);
}
#endif /* !_WIN32 */

/* sceIoRmdir(path): remove one empty directory. As recorded (file.expected, "Rmdir"): a
 * directory that is not empty, and a file, -> 0x8001000d; an unknown device -> 0x80020321. */
static uint32_t h_IoRmdir(CpuState *s) {
    sr_savestate_user_write("sceIoRmdir");
    char guest[512], rel[SR_CD_REL_MAX];
    uint32_t rc = io_guest_path(A0, guest, sizeof(guest));
    if (rc != 0u) return rc;
    if (sr_flash0_font_is_device_path(guest)) return sr_flash0_font_refuse_write(guest, "rmdir");
    if (!io_path_device_known(guest)) return HLE_KERNEL_ERROR_NO_SUCH_DEVICE;
    sr_cd_status status = sr_cd_ms0_guest_relpath(guest, rel, sizeof(rel));
    if (status != SR_CD_OK) return sr_cd_psp_error(status);
    sr_cd_root root;
    status = sr_cd_root_open(sr_ms0_root(), &root);
    if (status == SR_CD_OK) {
        status = sr_cd_remove_dir_empty(&root, rel);
        sr_cd_root_close(&root);
    }
    if (status == SR_CD_NOT_EMPTY || status == SR_CD_NOT_A_DIRECTORY) return IO_ERROR_ACCESS;
    return sr_cd_psp_error(status);
}

static uint32_t h_IoChdir(CpuState *s) {
    char path[512];
    uint32_t rc = io_guest_path_mode(A0, path, sizeof(path), true);
    if (rc != 0u) return rc;
    uint32_t dirfd = h_io_dopen_path(path);
    if (!hle_fd_is_directory(dirfd))
        return dirfd;
    /* The open only proved the directory exists; its descriptor goes straight back. */
    hle_dirfd_release_descriptor(dirfd);
    IoCwd *cwd = io_cwd_find(sched_current_uid(), 1);
    if (!cwd) return 0x8001000cu;
    size_t len = strlen(path);
    if (len >= sizeof(cwd->path)) return 0x80010024u;
    memcpy(cwd->path, path, len + 1u);
    return 0u;
}

#define IO_MODE_TYPE_MASK 0x0000f000u
#define IO_MODE_REGULAR 0x00002000u
#define IO_MODE_DIRECTORY 0x00001000u

static uint32_t h_IoChstat(CpuState *s) {
    sr_savestate_user_write("sceIoChstat");
    char guest[512], rel[SR_CD_REL_MAX];
    uint32_t rc = io_guest_path(A0, guest, sizeof(guest));
    if (rc != 0u) return rc;
    if (sr_flash0_font_is_device_path(guest))
        return sr_flash0_font_refuse_write(guest, "change attributes");
    uint32_t bits = A2;
    /* PSP-HLE-IO-NAMES-001: size alone checks the file but leaves it unchanged. */
    const int size_only = bits == 4u && sr_ms0_device_path(guest);
    if (!size_only && (bits & ~(SR_CD_MODE | SR_CD_ATTR | SR_CD_CREATED_TIME |
                               SR_CD_ACCESS_TIME | SR_CD_MODIFIED_TIME))) {
        fprintf(stderr, "SEMANTIC_BOUNDARY: sceIoChstat unsupported fields 0x%x (0x80010086)\n", bits);
        return 0x80010086u;
    }
    if (bits == 0u) return 0u;
    uint32_t span = bits & SR_CD_MODIFIED_TIME ? 0x40u : bits & SR_CD_ACCESS_TIME ? 0x30u :
                    bits & SR_CD_CREATED_TIME ? 0x20u : size_only ? 0x10u :
                    bits & SR_CD_ATTR ? 8u : 4u;
    if (!A1 || !sr_guest_span_readable(A1, span)) return 0x80010016u;
    sr_cd_changes change = {0};
    change.fields = size_only ? 0u : bits;
    if (bits & SR_CD_MODE) {
        change.mode = MEM_R32(A1);
        uint32_t type = change.mode & IO_MODE_TYPE_MASK;
        if (type && type != IO_MODE_REGULAR && type != IO_MODE_DIRECTORY) return 0x80010016u;
    }
    if (bits & SR_CD_ATTR) {
        change.attr = MEM_R32(A1 + 4u);
        if (change.attr & ~0x33u) return 0x80010016u;
        change.mode &= ~0222u;
        if (!(change.attr & 1u)) change.mode |= 0222u;
    }
    /* PSP-HLE-IO-NAMES-001: the last-used date survives a change of all three dates. */
    if ((bits & SR_CD_CREATED_TIME) && !rtc_read_file_time(A1 + 0x10u, &change.created))
        return 0x80010016u;
    if ((bits & SR_CD_MODIFIED_TIME) && !rtc_read_file_time(A1 + 0x30u, &change.modified))
        return 0x80010016u;
    uint32_t lba, size;
    if (iso_lookup(guest, &lba, &size) == 0) return 0x8001001eu;
    sr_cd_status status = sr_cd_ms0_guest_relpath(guest, rel, sizeof(rel));
    if (status != SR_CD_OK) return sr_cd_psp_error(status);
    sr_cd_root root;
    status = sr_cd_root_open(sr_ms0_root(), &root);
    if (status == SR_CD_OK) {
        status = sr_cd_chstat(&root, rel, &change);
        sr_cd_root_close(&root);
    }
    return sr_cd_psp_error(status);
}

#ifdef SR_HLE_THREAD_SELFTEST
/* The focused native HLE harness exposes the small IoFileMgr slice under its
 * production handlers without widening the ThreadMan-only registry used by
 * that executable.  The wrappers and identity probe are test-build-only. */
void hle_register_iofilemgr_handlers(void);
uint32_t sr_hle_test_io_open(CpuState *s) { return h_IoOpen(s); }
/* The calling thread's current directory, without asking whether a disc that holds it is there. */
int sr_hle_test_io_set_cwd(const char *path) {
    IoCwd *cwd = io_cwd_find(sched_current_uid(), 1);
    return cwd && (size_t)snprintf(cwd->path, sizeof(cwd->path), "%s", path) < sizeof(cwd->path);
}
uint32_t sr_hle_test_io_read(CpuState *s) { return h_IoRead(s); }
uint32_t sr_hle_test_io_write(CpuState *s) { return h_IoWrite(s); }
uint32_t sr_hle_test_io_lseek(CpuState *s) { return h_IoLseek(s); }
uint32_t sr_hle_test_io_lseek32(CpuState *s) { return h_IoLseek32(s); }
uint32_t sr_hle_test_io_dopen(CpuState *s) { return h_IoDopen(s); }
uint32_t sr_hle_test_io_dread(CpuState *s) { return h_IoDread(s); }
uint32_t sr_hle_test_io_dclose(CpuState *s) { return h_IoDclose(s); }
#ifdef _WIN32 /* the classifier maps FindFirstFileW's error codes and exists on Win32 only */
uint32_t sr_hle_test_vfs_initial_find_error(unsigned long error, int *found) {
    return vfs_overlay_initial_find_error(error, found);
}
#endif
uint32_t sr_hle_test_io_ioctl(CpuState *s) { return h_IoIoctl(s); }
void sr_hle_test_register_iofilemgr(void) { hle_register_iofilemgr_handlers(); }
uint32_t sr_hle_test_io_devctl_refusal_log_count(void) {
    return atomic_load_explicit(&s_hle_devctl_refusal_log_count,
                                memory_order_acquire);
}
uint32_t sr_hle_test_io_close(CpuState *s) { return h_IoClose(s); }
uint32_t sr_hle_test_io_open_async(CpuState *s) { return h_IoOpenAsync(s); }
uint32_t sr_hle_test_io_close_async(CpuState *s) { return h_IoCloseAsync(s); }
uint32_t sr_hle_test_io_write_async(CpuState *s) { return h_IoWriteAsync(s); }
uint32_t sr_hle_test_io_read_async(CpuState *s) { return h_IoReadAsync(s); }
uint32_t sr_hle_test_io_lseek_async(CpuState *s) { return h_IoLseekAsync(s); }
uint32_t sr_hle_test_io_lseek32_async(CpuState *s) { return h_IoLseek32Async(s); }
uint32_t sr_hle_test_io_ioctl_async(CpuState *s) { return h_IoIoctlAsync(s); }
uint32_t sr_hle_test_io_wait_async(CpuState *s) { return h_IoWaitAsync(s); }
uint32_t sr_hle_test_io_poll_async(CpuState *s) { return h_IoPollAsync(s); }
uint32_t sr_hle_test_io_get_async_stat(CpuState *s) { return h_IoGetAsyncStat(s); }
uint32_t sr_hle_test_io_chdir(CpuState *s) { return h_IoChdir(s); }
uint32_t sr_hle_test_io_rmdir(CpuState *s) { return h_IoRmdir(s); }
uint32_t sr_hle_test_io_chstat(CpuState *s) { return h_IoChstat(s); }
uint32_t sr_hle_test_io_sync(CpuState *s) { return h_IoSync(s); }
uint32_t sr_hle_test_io_change_async_priority(CpuState *s) {
    return h_IoChangeAsyncPriority(s);
}
uint32_t sr_hle_test_io_set_async_callback(CpuState *s) {
    return h_IoSetAsyncCallback(s);
}
uint32_t sr_hle_test_io_rename(CpuState *s) { return h_IoRename(s); }
uint32_t sr_hle_test_io_mkdir(CpuState *s) { return h_IoMkdir(s); }
uint32_t sr_hle_test_io_remove(CpuState *s) { return h_IoRemove(s); }
/* #3428: the backend supplies an empty view to exercise the zero-divisor
 * guard. The descriptor owns it, as it owns a real one: closing it frees the view (#4939). */
int sr_hle_test_io_pgd_view(uint32_t guest_fd, uint32_t size, uint32_t off) {
    uint32_t fd = hle_io_guest_fd(guest_fd);
    if (!hle_fd_is_file(fd)) return 0;
    Fd *f = &s_fds[fd];
    if (f->pgd) return 0;
    f->pgd = sr_pgd_test_zero_view();
    if (!f->pgd) return 0;
    f->size = size;
    f->off = off;
    return 1;
}
#endif
/* A regular file in the data-file shape: mode 0x2124 (regular, r-x), attr 0x0005, the size, and
 * st_private[0] (+0x40) the physical UMD start LBN of a disc file, 0 for a host-backed one. */
static int data_stat_write(uint32_t st, uint64_t size, uint32_t lbn) {
    if (!st || size > UINT32_MAX) return 0;
    for (int i = 0; i < 0x58; i++) MEM_W8(st + (uint32_t)i, 0);
    MEM_W32(st + 0, 0x2000u | 0x0124u);
    MEM_W32(st + 4, 0x0004u | 0x0001u);
    MEM_W32(st + 8, (uint32_t)size);
    MEM_W32(st + 0x40, lbn);
    return 1;
}

/* A folder in the shape sceIoDread gives it on every device but the Memory Stick: mode 0x1124,
 * attr 0x0010 and zero for the size, the dates and the start sector. */
static int data_folder_stat_write(uint32_t st) {
    if (!st) return 0;
    for (uint32_t i = 0; i < 0x58u; i++) MEM_W8(st + i, 0);
    MEM_W32(st + 0, 0x1000u | 0x0124u);
    MEM_W32(st + 4, 0x0010u);
    return 1;
}

/* The ms0 leg of sceIoGetstat: what is at `path` under the unified Memory Stick root, reached
 * without passing through a link. The object named is described itself, so a link at the leaf
 * is reported as the link and its target is never looked at. 1: found, entry filled;
 * 0: nothing there, and the caller goes on to the data lookups; -1: the path passes through a
 * link inside the Memory Stick and is refused with *error. */
static int ms0_stat_contained(const char *path, SrVfsDirEntry *entry, uint32_t *error) {
    return stick_stat(path, entry, error, 0);
}

static int stick_stat(const char *path, SrVfsDirEntry *entry, uint32_t *error, int exdata) {
#ifdef _WIN32
    /* The verified open sceIoOpen uses: the handle's final path must lie inside the root, so
     * a junction or symlink above the leaf that leads outside fails the open, which reads as
     * nothing there (Windows refuses an open through such a link as not found). The leaf is
     * opened as itself (FILE_FLAG_OPEN_REPARSE_POINT); the root itself, which the operator may
     * have configured as a link, is opened the way the root is bound. */
    (void)error;
    const char *tail = NULL;
    if (sr_ms0_classify(path, &tail) != SR_MS0_OWNED || !tail) return 0;
    while (*tail == '/' || *tail == '\\') tail++;
    wchar_t canonical[SR_VFS_WIDE_CAP];
    char *hp = host_path_alloc(path);
    wchar_t *wh = NULL;
    int found = 0;
    if (hp && stick_root(canonical, exdata) &&
        sr_wide_path_alloc(hp, &wh)) {
        DWORD err = 0;
        HANDLE h = sr_vfs_open_verified_wide(
            wh, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            FILE_FLAG_BACKUP_SEMANTICS | (*tail ? FILE_FLAG_OPEN_REPARSE_POINT : 0u),
            OPEN_EXISTING, canonical, &err);
        if (h != INVALID_HANDLE_VALUE) {
            BY_HANDLE_FILE_INFORMATION info;
            if (GetFileInformationByHandle(h, &info) &&
                !(exdata && (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) &&
                (!exdata || (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || info.nNumberOfLinks == 1)) {
                entry->is_dir = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                entry->size = entry->is_dir ? 0u : ((uint64_t)info.nFileSizeHigh << 32) | info.nFileSizeLow;
                ms0_windows_metadata(entry, info.dwFileAttributes, info.ftCreationTime,
                                     info.ftLastAccessTime, info.ftLastWriteTime);
                found = 1;
            }
            CloseHandle(h);
        }
    }
    free(wh);
    free(hp);
    return found;
#elif defined(SR_CD_BACKEND_POSIX_AT) || defined(SR_CD_BACKEND_3DS)
    /* Descriptor-relative, as sceIoDopen: every directory on the way is opened with
     * O_NOFOLLOW from the bound root, and the leaf is read with AT_SYMLINK_NOFOLLOW. */
    char trimmed[SR_CD_REL_MAX + 16u], rel[SR_CD_REL_MAX], parent[SR_CD_REL_MAX];
    char leaf[SR_CD_NAME_MAX];
    const char *tail = NULL;
    size_t n = strlen(path);
    if (n >= sizeof(trimmed)) return 0;
    memcpy(trimmed, path, n + 1u);
    while (n > 0u && (trimmed[n - 1u] == '/' || trimmed[n - 1u] == '\\')) trimmed[--n] = '\0';
    if (sr_ms0_classify(trimmed, &tail) != SR_MS0_OWNED || !tail) return 0;
    while (*tail == '/' || *tail == '\\') tail++;
    const int is_root = *tail == '\0';
    if (!is_root && (ms0_posix_guest_relpath(trimmed, rel, sizeof(rel)) != SR_CD_OK ||
                     !sr_cd_rel_split(rel, parent, sizeof(parent), leaf, sizeof(leaf))))
        return 0;
    sr_cd_root root;
    if (ms0_posix_root_open(&root) != SR_CD_OK) return 0;
    struct stat info;
    sr_cd_status st = SR_CD_OK;
#ifdef SR_CD_BACKEND_3DS
    st = sr_cd_fat_stat(&root, is_root ? "" : rel, &info);
    if (st == SR_CD_OK) ms0_posix_metadata(entry, &info, -1, NULL);
#else
    if (is_root) {
        if (fstat(root.fd, &info) != 0) st = SR_CD_IO_ERROR;
        else ms0_posix_metadata(entry, &info, root.fd, ".");
    } else {
        int dir_fd = -1;
        st = sr_cd__at_walk(root.fd, parent, &dir_fd);
        if (st == SR_CD_OK) {
            if (fstatat(dir_fd, leaf, &info, AT_SYMLINK_NOFOLLOW) != 0 &&
                !(sr_cd__at_respell(dir_fd, leaf) &&
                  fstatat(dir_fd, leaf, &info, AT_SYMLINK_NOFOLLOW) == 0))
                st = errno == ENOENT ? SR_CD_NOT_FOUND : SR_CD_IO_ERROR;
            else ms0_posix_metadata(entry, &info, dir_fd, leaf);
            close(dir_fd);
        }
    }
#endif
    sr_cd_root_close(&root);
#ifdef SR_CD_BACKEND_3DS
    if (st != SR_CD_OK && st != SR_CD_NOT_FOUND) { *error = sr_cd_psp_error(st); return -1; }
#endif
    if (st == SR_CD_NOT_CONTAINED) {
        nk_guest_log("sceIoGetstat: refusing '%s': it is reachable only through a link "
                        "inside the configured Memory Stick root\n", path);
        fflush(stderr);
        *error = sr_cd_psp_error(st);
        return -1;
    }
    if (st != SR_CD_OK) return 0;
    if (exdata && !S_ISDIR(info.st_mode) && !S_ISREG(info.st_mode)) return 0;
#ifdef SR_CD_BACKEND_POSIX_AT
    if (exdata && S_ISREG(info.st_mode) && info.st_nlink != 1) return 0;
#endif
    entry->is_dir = S_ISDIR(info.st_mode);
    entry->size = S_ISREG(info.st_mode) ? (uint64_t)info.st_size : 0u;
    return 1;
#else
    (void)entry;
    if (sr_ms0_classify(path, NULL) != SR_MS0_OWNED) return 0;
    fprintf(stderr, "sceIoGetstat: %s\n", sr_cd_backend_name());
    *error = sr_cd_psp_error(SR_CD_UNSUPPORTED_HOST);
    return -1;
#endif
}

/* A host open can refuse a folder or a read-only file with different errors. */
int io_memstick_open_denied(const char *path, int writing) {
    SrVfsDirEntry entry = {0};
    uint32_t error;
    return ms0_stat_contained(path, &entry, &error) > 0 &&
           (entry.is_dir || (writing && (entry.attributes & 1u)));
}

/* sceIoGetstat for flash0: (read-only font device). A served font reports its size as a
 * regular file; flash0:/font reports as a directory. */
static uint32_t h_io_getstat_flash0(const char *path, uint32_t st) {
    Flash0Sources sources;
    uint32_t font_size = 0;
    int font_is_dir = 0;
    flash0_font_sources(&sources);
    uint32_t rc = sr_flash0_font_stat(path, &sources, &font_size, &font_is_dir);
    if (rc != 0u) return rc;
    if (font_is_dir) return data_folder_stat_write(st) ? 0u : 0x80010005u;
    return data_stat_write(st, font_size, 0u) ? 0u : 0x80010005u;
}

/* sceIoGetstat for a folder on the disc (#5890): 1 when `path` is one and its stat was written.
 * The fields are the ones sceIoDread writes for the same folder: mode 0x1124, attr 0x0010 and
 * zero for the size, the dates and the start sector. No PSP record covers a disc folder's stat, one
 * named with a slash at the end, or the disc's root. For the Memory Stick's top folder a PSP
 * answers 0x80010016 instead (PSPAutotests io/stat). "disc0:" without a slash is not the root
 * here, as in sceIoDopen. */
static int io_getstat_disc_folder(const char *path, uint32_t st) {
    if (!strchr(path, ':') || io_path_equals_ci(path, "disc0:") || !iso_is_folder(path)) return 0;
    for (uint32_t i = 0; i < 0x58u; i++) MEM_W8(st + i, 0);
    MEM_W32(st + 0x00u, 0x1000u | 0x0124u);
    MEM_W32(st + 0x04u, 0x0010u);
    return 1;
}

static uint32_t h_IoGetstat(CpuState *s) {
    /* a0=path, a1=SceIoStat*. SceIoStat layout: mode(+0), attr(+4), size(+8,64-bit),
     * ctime(+0x10), atime(+0x20), mtime(+0x30), st_private[6](+0x40). For UMD files PPSSPP
     * fills st_private[0] (+0x40) with the file's starting LBN; the game reads that to build
     * a raw "sce_lbn0x<LBN>" path. Omitting it made the game read garbage and fetch the wrong
     * sector (e.g. REGFILE.CDI at LBN 0x5f20 was read as 0x80). */
    char path[256];
    uint32_t path_rc = io_guest_path(A0, path, sizeof(path));
    if (path_rc == 0x80010002u) return path_rc;  /* Above the device root (#5619). */
    if (path_rc != 0u)
        return io_path_error(path_rc, 0x80010016u);
    if (io_is_exdata(path)) {
        char mapped[SR_CD_REL_MAX];
        uint32_t rc = exdata_path(path, mapped);
        if (rc) return rc;
        SrVfsDirEntry entry = {0};
        if (stick_stat(mapped, &entry, &rc, 1) != 1) return rc ? rc : 0x80010002u;
        if (!sr_guest_span_writable(A1, 0x58u)) return 0x80010016u;
        return (entry.is_dir ? data_folder_stat_write(A1) : data_stat_write(A1, entry.size, 0)) ? 0 : 0x80010016u;
    }
    if (!io_path_device_known(path)) return HLE_KERNEL_ERROR_NO_SUCH_DEVICE;
    if (io_raw_device_path(path) != IO_RAW_DEVICE_NONE)
        return hle_io_raw_device_boundary(IO_RAW_BOUNDARY_GETSTAT,
                                          "sceIoGetstat", path, UINT32_MAX);
    if (sr_flash0_font_is_device_path(path)) return h_io_getstat_flash0(path, A1);
    uint32_t lba, size, st = A1;
    if (iso_lookup(path, &lba, &size) != 0) {
        /* Host-backed path under the unified Memory Stick root (ordinary ms0:
         * sceIoGetstat). Foreign devices fail closed here and fall through. */
        SrVfsDirEntry ms_entry = {0};
        uint32_t refused = 0;
        /* Looked up without the slash at the end, which Windows takes for a missing file. */
        char ms0_path[sizeof(path)];
        size_t ms0_length = strlen(path);
        memcpy(ms0_path, path, ms0_length + 1u);
        while (ms0_length > 0u && path[ms0_length - 1u] == '/') ms0_path[--ms0_length] = '\0';
        const int ms0 = ms0_stat_contained(ms0_path, &ms_entry, &refused);
        if (ms0 < 0) return refused;
        /* A PSP answers EINVAL for the Memory Stick's top folder (stat.expected, "the volume root")
         * and for a folder or file named with a slash at the end (PSP-3000, #5619 and #5622; on
         * fatms0: inferred). A missing name with such a slash is unmeasured and stays not found. */
        if (ms0 > 0 && sr_ms0_device_path(path) &&
            (path[ms0_length] || ms0_path[ms0_length - 1u] == ':'))
            return 0x80010016u;
        if (ms0 > 0) {
            if (io_statlog_on())
                nk_guest_log("Getstat(%s) -> ms0 host size=0x%llx dir=%d\n",
                             path, (unsigned long long)ms_entry.size, ms_entry.is_dir);
            if (!st || !sr_guest_span_writable(st, 0x40u)) return 0x80010016u;
            ms0_stat_write(st, &ms_entry);
            return 0;
        }
        if (io_getstat_disc_folder(path, st)) return 0;
        /* One archive key serves both the loose-file and the archive lookups. */
        char *key = NULL;
        int wanted_variant = -2;
        if (s_data_archive_mode && data_archive_guest_path_allowed(path))
            key = data_normalize_guest_key(path, &wanted_variant);
        /* A folder that only the unpacked files or the archives have, asked for before the file
         * lookups, which refuse one (#5928). */
        const int folder = data_guest_folder(path);
        if (folder != 0) {
            free(key);
            if (folder < 0 || !data_folder_stat_write(st)) return 0x80010005u;
            return 0u;
        }
        if (key) {
            FILE *loose = NULL;
            uint32_t loose_size = 0;
            int loose_result = data_loose_file_open(key, &loose, &loose_size);
            if (loose_result < 0) {
                free(key);
                return 0x80010005u;
            }
            if (loose_result > 0) {
                if (loose) fclose(loose);
                free(key);
                return data_stat_write(st, loose_size, 0u) ? 0u : 0x80010005u;
            }
        }
        /* Not on the ISO -- try the extracted-XB data-root (graphical/text data the game
         * expects to read from paths like "data/menu/text/<X>.to", which are packed inside
         * XB archives on the real ISO; dev workflow extracts them onto a host tree). */
        const SrAssetIndexEntry *entry = host_data_lookup(path);
        if (entry) {
            free(key);
            uint32_t actual_size = 0;
            int refused = 0;
            if (!data_indexed_file_open(entry, NULL, &actual_size, &refused)) {
                if (refused) {
                    data_indexed_refusal_log(path, refused);
                    return 0x80010005;
                }
                nk_guest_log("host_data: indexed asset stat failed for %s (errno=%d)\n",
                        path, errno);
                return 0x80010002;
            }
            if (io_statlog_on())
                nk_guest_log("Getstat(%s) -> data-root %s size=0x%x\n", path,
                        entry->host, (unsigned)actual_size);
            (void)data_stat_write(st, actual_size, 0u);
            return 0;
        }
        if (key) {
            SrArchiveFile archive_file;
            if (sr_archive_vfs_lookup(&s_archive_vfs, key, wanted_variant, &archive_file)) {
                free(key);
                return data_stat_write(st, archive_file.size, 0u) ? 0u : 0x80010005u;
            }
            free(key);
        }
        if (io_statlog_on()) nk_guest_log("Getstat(%s) -> NOT FOUND\n", path);
        return 0x80010002;
    }
    if (io_statlog_on()) nk_guest_log("Getstat(%s) -> lba=0x%x size=0x%x\n", path, lba, size);
    (void)data_stat_write(st, size, iso_physical_lba(lba));
    return 0;
}

#ifdef SR_HLE_THREAD_SELFTEST
uint32_t sr_hle_test_io_getstat(CpuState *s) { return h_IoGetstat(s); }
#endif

/* sceIoAssign / sceIoUnassign (IoFileMgrForUser 0xb2a628c1 / 0x6d08a871).
 *
 * On a PSP these edit iofilemgr's alias table: an alias name such as "ms0" names a
 * filesystem device ("fatms0:") mounted on a block device ("msstor0p1:"). The checks
 * follow uofw's iofilemgr.c (github.com/uofw/uofw 28306bb5, src/kd/iofilemgr/iofilemgr.c),
 * read as a behaviour reference: user pointers with the kernel bit and a dynamic buffer
 * whose address, end or size has it are SCE_ERROR_KERNEL_ILLEGAL_ADDR; a NULL alias, or a
 * filesystem without a block device, is NO_SUCH_DEVICE; an alias name already in the table
 * (compared case-insensitively) is ALIAS_USED; a name without a ':' within 31 characters is
 * NO_SUCH_DEVICE; unassigning a name that is not in the table is NO_SUCH_DEVICE.
 *
 * The runtime has no driver layer to mount on, and its device namespace is fixed: the VFS
 * serves "ms0:" and "fatms0:" as the Memory Stick's FAT filesystem and "disc0:" as the UMD's
 * ISO filesystem from boot. The table starts with the two boot aliases (ms0 and disc0). An
 * assign is honoured only for the one mount the VFS serves under a name that is not already
 * an alias: "fatms0:" on "msstor0p1:" through "fatms0:" read/write, with no mount argument,
 * which is what WipEout Pure's Memory Stick insert handler asks for. Any other assign, and
 * unassigning a boot alias the VFS keeps serving, would need the VFS to change what a device
 * name means; those stop at a named SEMANTIC_BOUNDARY with 0x80010086, never a success.
 *
 * Unassigning the game-made alias unmounts it, as uofw's sceIoUnassign does (df_umount): from
 * then until the next assign, every path on "fatms0:" that a sceIo call resolves
 * (io_guest_path), and the device name given to sceIoDevctl or sceIoSync, fails with
 * NO_SUCH_DEVICE and a log line. On a PSP the name then falls through to the fatms driver,
 * whose own answer for an unmounted unit is not measured; NO_SUCH_DEVICE is iofilemgr's
 * answer for a device name that resolves to nothing. Also not measured, and left as they
 * are here: what the driver returns when a game mounts its unit again, whether the unmount
 * takes "ms0:" (which shares the unit) with it, and what happens to descriptors opened
 * before the unassign. Every call, refused or not, logs one line: they are rare (once per
 * Memory Stick event). */
#define IO_ASSIGN_ALIAS_USED     0x80020326u  /* SCE_ERROR_KERNEL_ALIAS_USED */
#define IO_ASSIGN_UNSUPPORTED    0x80010086u  /* the IO semantic-boundary error */
enum {
    IO_ASSIGN_MODE_RDWR = 0,                  /* IOASSIGN_RDWR */
    IO_ASSIGN_NAME_MAX = 31,                  /* uofw: an alias name is shorter than 31 bytes */
    /* ms0, disc0 and fatms0 are the only names that can enter the table, so it never fills. */
    IO_ASSIGN_MAX_ALIASES = 4,
};

typedef enum {
    IO_ASSIGN_FREE = 0,
    IO_ASSIGN_MOUNTED,
    IO_ASSIGN_UNMOUNTED,                      /* unassigned by the game: paths on it fail */
} IoAssignState;

typedef struct {
    char name[IO_ASSIGN_NAME_MAX + 1];        /* without the ':' */
    IoAssignState state;
    bool boot;                                /* served by the VFS from boot */
} IoAssignAlias;

static IoAssignAlias s_io_aliases[IO_ASSIGN_MAX_ALIASES];
static bool s_io_aliases_ready;

static IoAssignAlias *io_assign_lookup(const char *name, IoAssignState state) {
    size_t len = strlen(name);
    for (size_t i = 0; i < IO_ASSIGN_MAX_ALIASES; i++) {
        IoAssignAlias *a = &s_io_aliases[i];
        if (a->state == state && strlen(a->name) == len &&
            sr_vfs_strnicmp(a->name, name, len) == 0)
            return a;
    }
    return NULL;
}

/* Mounts `name`, reusing its slot when the game unassigned it earlier. */
static void io_assign_mount(const char *name, bool boot) {
    IoAssignAlias *slot = io_assign_lookup(name, IO_ASSIGN_UNMOUNTED);
    if (!slot) slot = io_assign_lookup("", IO_ASSIGN_FREE);
    if (!slot) return;   /* unreachable: see IO_ASSIGN_MAX_ALIASES */
    snprintf(slot->name, sizeof(slot->name), "%s", name);
    slot->state = IO_ASSIGN_MOUNTED;
    slot->boot = boot;
}

/* Called from hle_fd_init with the rest of the IoFileMgr state. */
void hle_io_assign_reset(void) {
    memset(s_io_aliases, 0, sizeof(s_io_aliases));
    io_assign_mount("ms0", true);
    io_assign_mount("disc0", true);
    s_io_aliases_ready = true;
}

static void io_assign_ensure(void) {
    if (!s_io_aliases_ready) hle_io_assign_reset();
}

/* The alias name of a device string: leading spaces skipped, up to the ':'. Returns false
 * when there is no ':' within IO_ASSIGN_NAME_MAX bytes. */
static bool io_assign_alias_name(const char *dev, char out[IO_ASSIGN_NAME_MAX + 1]) {
    while (*dev == ' ') dev++;
    const char *colon = strchr(dev, ':');
    if (!colon || colon - dev >= IO_ASSIGN_NAME_MAX) return false;
    memcpy(out, dev, (size_t)(colon - dev));
    out[colon - dev] = '\0';
    return true;
}

uint32_t hle_io_assign_path_check(const char *path) {
    char name[IO_ASSIGN_NAME_MAX + 1];
    if (!path || !s_io_aliases_ready || !io_assign_alias_name(path, name)) return 0u;
    if (!io_assign_lookup(name, IO_ASSIGN_UNMOUNTED)) return 0u;
    nk_guest_log("IO_ASSIGN: \"%s\" -> 0x%08x (%s: was unassigned by sceIoUnassign, so its "
            "mount is gone)\n", path, HLE_KERNEL_ERROR_NO_SUCH_DEVICE, name);
    return HLE_KERNEL_ERROR_NO_SUCH_DEVICE;
}

static bool io_assign_device_is(const char *dev, const char *want) {
    while (*dev == ' ') dev++;
    size_t len = strlen(want);
    return strlen(dev) == len && sr_vfs_strnicmp(dev, want, len) == 0;
}

/* The one assign the VFS can honour: "fatms0:" on the Memory Stick's block device through
 * its FAT filesystem, read/write, with no mount argument (not modelled). "ms0" would be the
 * same mount, but it is a boot alias and so is ALIAS_USED before this is asked. */
static bool io_assign_is_memstick_mount(const char *name, const char *block, const char *fs,
                                        int32_t mode, uint32_t arg) {
    return strlen(name) == 6u && sr_vfs_strnicmp(name, "fatms0", 6u) == 0 &&
           io_assign_device_is(block, "msstor0p1:") && io_assign_device_is(fs, "fatms0:") &&
           mode == IO_ASSIGN_MODE_RDWR && arg == 0u;
}

/* A user-mode pointer argument: the kernel bit is ILLEGAL_ADDR (uofw pspK1PtrOk), and so is
 * a non-NULL string the runtime cannot read. */
static bool io_assign_user_cstr(uint32_t addr, char *out, int max, uint32_t *error) {
    out[0] = '\0';
    if (addr & 0x80000000u) {
        *error = HLE_KERNEL_ERROR_ILLEGAL_ADDR;
        return false;
    }
    if (addr == 0u) return true;
    if (!sr_guest_span_readable(addr, 1u)) {
        *error = HLE_KERNEL_ERROR_ILLEGAL_ADDR;
        return false;
    }
    /* A string with no terminator in reach is not a device name the PSP would accept. */
    if (!guest_cstr(addr, out, max)) {
        *error = HLE_KERNEL_ERROR_NO_SUCH_DEVICE;
        return false;
    }
    return true;
}

static const char *io_assign_cstr_why(uint32_t error, const char *what) {
    static char why[96];
    snprintf(why, sizeof(why), error == HLE_KERNEL_ERROR_ILLEGAL_ADDR
                 ? "the %s pointer is not readable user memory"
                 : "the %s has no terminator within 64 bytes", what);
    return why;
}

static uint32_t io_assign_refuse(const char *call, uint32_t rc, const char *why) {
    nk_guest_log("IO_ASSIGN: %s -> 0x%08x (%s)\n", call, rc, why);
    return rc;
}

static uint32_t h_IoAssign(CpuState *s) {
    /* int sceIoAssign(const char *dev1, const char *dev2, const char *dev3, int mode,
     *                 void *unk1, long unk2): arguments 5 and 6 arrive in t0 and t1. */
    const uint32_t dev_addr = A0, block_addr = A1, fs_addr = A2;
    const int32_t mode = (int32_t)A3;
    const uint32_t arg = stack_arg(s, 0), arg_size = stack_arg(s, 1);
    char dev[64], block[64], fs[64], call[320];
    uint32_t error = 0u;
    io_assign_ensure();
    snprintf(call, sizeof(call), "sceIoAssign(0x%08x, 0x%08x, 0x%08x, mode=%d, arg=0x%08x, "
             "size=%u)", dev_addr, block_addr, fs_addr, (int)mode, arg, arg_size);
    if ((((arg + arg_size) | arg | arg_size) & 0x80000000u) != 0u ||
        (arg != 0u && arg_size != 0u && !sr_guest_span_readable(arg, arg_size)))
        return io_assign_refuse(call, HLE_KERNEL_ERROR_ILLEGAL_ADDR,
                                "the mount argument buffer is not readable user memory");
    /* Pointer checks first, as uofw does, so an illegal pointer wins over a NULL one. */
    bool dev_ok = io_assign_user_cstr(dev_addr, dev, (int)sizeof(dev), &error);
    if (!dev_ok && error == HLE_KERNEL_ERROR_ILLEGAL_ADDR)
        return io_assign_refuse(call, error, io_assign_cstr_why(error, "alias name"));
    bool block_ok = io_assign_user_cstr(block_addr, block, (int)sizeof(block), &error);
    if (!block_ok && error == HLE_KERNEL_ERROR_ILLEGAL_ADDR)
        return io_assign_refuse(call, error, io_assign_cstr_why(error, "block device"));
    bool fs_ok = io_assign_user_cstr(fs_addr, fs, (int)sizeof(fs), &error);
    if (!fs_ok && error == HLE_KERNEL_ERROR_ILLEGAL_ADDR)
        return io_assign_refuse(call, error, io_assign_cstr_why(error, "filesystem"));
    if (dev_addr == 0u)
        return io_assign_refuse(call, HLE_KERNEL_ERROR_NO_SUCH_DEVICE, "no alias name");
    if (block_addr == 0u && fs_addr != 0u)
        return io_assign_refuse(call, HLE_KERNEL_ERROR_NO_SUCH_DEVICE,
                                "a filesystem without a block device");
    if (!dev_ok || !block_ok || !fs_ok)
        return io_assign_refuse(call, HLE_KERNEL_ERROR_NO_SUCH_DEVICE,
                                io_assign_cstr_why(error, "device name"));
    snprintf(call, sizeof(call), "sceIoAssign(\"%s\", \"%s\", \"%s\", mode=%d, arg=0x%08x, "
             "size=%u)", dev, block_addr ? block : "(null)", fs_addr ? fs : "(null)",
             (int)mode, arg, arg_size);

    char name[IO_ASSIGN_NAME_MAX + 1];
    bool named = io_assign_alias_name(dev, name);
    if (named && io_assign_lookup(name, IO_ASSIGN_MOUNTED))
        return io_assign_refuse(call, IO_ASSIGN_ALIAS_USED, "alias in use");
    if (!named)
        return io_assign_refuse(call, HLE_KERNEL_ERROR_NO_SUCH_DEVICE,
                                "the alias name has no ':' within 31 characters");
    if (block_addr == 0u || !io_assign_is_memstick_mount(name, block, fs, mode, arg)) {
        nk_guest_log("SEMANTIC_BOUNDARY: IO_ASSIGN: %s would need the VFS to serve a mount "
                "it does not; not supported yet (0x80010086)\n", call);
        return IO_ASSIGN_UNSUPPORTED;
    }
    io_assign_mount(name, false);
    nk_guest_log("IO_ASSIGN: %s -> 0 (alias %s: is the VFS Memory Stick)\n", call, name);
    return 0u;
}

static uint32_t h_IoUnassign(CpuState *s) {
    /* int sceIoUnassign(const char *dev) */
    char dev[64], name[IO_ASSIGN_NAME_MAX + 1], call[96];
    uint32_t error = 0u;
    io_assign_ensure();
    snprintf(call, sizeof(call), "sceIoUnassign(0x%08x)", A0);
    if (!io_assign_user_cstr(A0, dev, (int)sizeof(dev), &error))
        return io_assign_refuse(call, error, io_assign_cstr_why(error, "alias name"));
    if (A0 == 0u) return io_assign_refuse(call, HLE_KERNEL_ERROR_NO_SUCH_DEVICE, "no alias name");
    snprintf(call, sizeof(call), "sceIoUnassign(\"%s\")", dev);
    if (!io_assign_alias_name(dev, name))
        return io_assign_refuse(call, HLE_KERNEL_ERROR_NO_SUCH_DEVICE,
                                "the alias name has no ':' within 31 characters");
    IoAssignAlias *alias = io_assign_lookup(name, IO_ASSIGN_MOUNTED);
    if (!alias) return io_assign_refuse(call, HLE_KERNEL_ERROR_NO_SUCH_DEVICE, "no such alias");
    if (alias->boot) {
        nk_guest_log("SEMANTIC_BOUNDARY: IO_ASSIGN: %s would remove a device the VFS keeps "
                "serving; not supported yet (0x80010086)\n", call);
        return IO_ASSIGN_UNSUPPORTED;
    }
    alias->state = IO_ASSIGN_UNMOUNTED;
    nk_guest_log("IO_ASSIGN: %s -> 0 (%s: is unmounted; paths on it are NO_SUCH_DEVICE until "
            "it is assigned again)\n", call, alias->name);
    return 0u;
}

/* ---- direct save states (state_direct.h) ---- */

int hle_io_state_quiet(char *why, size_t cap) {
    for (int i = 0; i < IO_DISC_FETCH_MAX; i++) {
        if (!s_io_disc_fetches[i]) continue;
        snprintf(why, cap, "files: thread 0x%x waits for a disc read of the host", s_io_disc_fetches[i]->owner_uid);
        return 0;
    }
    for (size_t fd = 0; fd < sizeof(s_fds) / sizeof(s_fds[0]); fd++) {
        const Fd *f = &s_fds[fd];
        const char *what = s_dirfds[fd].used || f->kind == FD_KIND_DIRECTORY ? "a directory listing" :
                           !f->used ? NULL : f->pgd ? "an encrypted file (PGD)" :
                           f->flash0 ? NULL : f->archive_vfs ? "a file of a data archive" :
                           f->enhancement_data ? "a file of an enhancement" :
                           f->host || f->truncated_bytes ? "a file of the host" : NULL;
        if (!what) continue;
        snprintf(why, cap, "files: descriptor %u is %s, still open: %s", (unsigned)fd, what,
                 f->guest_path[0] ? f->guest_path : s_dirfds[fd].path ? s_dirfds[fd].path : "?");
        return 0;
    }
    return 1;
}


/* SHA-256 of an open host file. Each read of the guest finds its place itself (Fd.off). */
static int io_host_file_digest(const Fd *f, uint8_t digest[32]) {
    uint8_t *bytes = f->host && f->size <= 32u * 1024u * 1024u ? (uint8_t *)malloc(f->size ? f->size : 1u) : NULL;
    const int whole = bytes && io_host_seek(f->host, 0u) == 0 && fread(bytes, 1, f->size, f->host) == f->size;
    if (whole) sr_vfpu_sha256(bytes, f->size, digest);
    free(bytes);
    return whole;
}

/* A descriptor of a flash0: font: read only, one of the fonts installed here, found again by its name. */
static void io_font_fd_state_walk(SrStateIo *io, size_t fd) {
    Fd v = s_fds[fd];
    uint8_t digest[32] = {0}, held[32];
    v.host = NULL;
    SR_STATE_FIELD(io, v);
    if (io->loading && !io->failed) {
        Flash0Sources sources;
        uint32_t size = 0u;
        if (v.pgd || v.archive_vfs || v.enhancement_data || v.truncated_bytes || v.kind != FD_KIND_FILE || v.writable ||
            !v.used || (uint32_t)v.async.state > IO_ASYNC_COMPLETE || v.off > v.size ||
            memchr(v.guest_path, 0, sizeof v.guest_path) == NULL) {
            sr_state_fail(io, "descriptor %u is not one of a font file", (unsigned)fd);
            return;
        }
        flash0_font_sources(&sources);
        if (sr_flash0_font_open(v.guest_path, 1u, &sources, &v.host, &size) != 0u || size != v.size) {
            if (v.host) fclose(v.host);
            sr_state_fail(io, "the open font %s is not installed here", v.guest_path);
            return;
        }
        if (s_fds[fd].used) hle_fd_release(&s_fds[fd], 0);
        s_fds[fd] = v;
    }
    if (io->failed) return;
    if (!io_host_file_digest(&s_fds[fd], digest)) {
        sr_state_fail(io, "the open font %s cannot be read", s_fds[fd].guest_path);
        return;
    }
    memcpy(held, digest, sizeof held);
    sr_state_bytes(io, held, sizeof held);
    if (!io->failed && memcmp(held, digest, sizeof held) != 0)
        sr_state_fail(io, "the open font %s is another one here", s_fds[fd].guest_path);
}

/* A descriptor of a disc file. Where the file lies is looked up again on the disc of this process. */
static void io_fd_state_walk(SrStateIo *io, size_t fd) {
    uint8_t font = s_fds[fd].used && s_fds[fd].flash0;
    SR_STATE_FIELD(io, font);
    if (!io->failed && font) {
        io_font_fd_state_walk(io, fd);
        return;
    }
    Fd v = s_fds[fd];
    if (v.used && v.kind == FD_KIND_FILE) v.lba = iso_physical_lba(v.lba);
    SR_STATE_FIELD(io, v);
    if (io->failed || !io->loading) return;
    if (v.host || v.pgd || v.archive_vfs || v.enhancement_data || v.truncated_bytes || v.flash0 ||
        (uint32_t)v.async.state > IO_ASYNC_COMPLETE || v.kind == FD_KIND_DIRECTORY ||
        memchr(v.guest_path, 0, sizeof v.guest_path) == NULL) {
        sr_state_fail(io, "descriptor %u is not one a state holds", (unsigned)fd);
        return;
    }
    if (v.used && v.kind == FD_KIND_FILE) {
        uint32_t lba = 0u, size = 0u;
        if (iso_lookup(v.guest_path, &lba, &size) != 0 || size != v.size || iso_physical_lba(lba) != v.lba) {
            sr_state_fail(io, "the open file %s is not where it was on this disc", v.guest_path);
            return;
        }
        v.lba = lba;
    }
    if (s_fds[fd].used) hle_fd_release(&s_fds[fd], 0);
    s_fds[fd] = v;
}

void hle_io_state_walk(SrStateIo *io) {
    static const uint8_t none[32];
    uint8_t disc[32], mark[32];
    int ready = iso_digest(io->loading ? ISO_FINISH : ISO_CACHED, disc);
    if (ready != 1) {
        sr_state_fail(io, "%s", ready ? "cannot read the disc image" : "disc image digest pending");
        return;
    }
    memcpy(mark, disc, sizeof mark);
    SR_STATE_FIELD(io, mark);
    if (!io->failed && memcmp(mark, disc, sizeof mark) != 0) {
        sr_state_fail(io, memcmp(disc, none, sizeof disc) != 0 ? "the disc image is not the one the state was taken with" :
                                 "the disc image the state was taken with is not open");
        return;
    }
    for (size_t fd = 0; fd < sizeof(s_fds) / sizeof(s_fds[0]) && !io->failed; fd++) io_fd_state_walk(io, fd);
    SR_STATE_FIELD(io, s_closed_res);
    SR_STATE_FIELD(io, s_closed_async_state);
    SR_STATE_FIELD(io, s_io_async_sequence);
    SR_STATE_FIELD(io, s_io_cwds);
    for (size_t i = 0; i < sizeof(s_io_cwds) / sizeof(s_io_cwds[0]) && !io->failed; i++)
        if (memchr(s_io_cwds[i].path, 0, sizeof(s_io_cwds[i].path)) == NULL)
            sr_state_fail(io, "a working directory's name does not end");
    if (io->loading && !io->failed) {   /* the descriptors say it: no import looks for a request it does not count */
        s_io_async_pending = 0u;
        for (size_t fd = 0; fd < sizeof(s_fds) / sizeof(s_fds[0]); fd++)
            s_io_async_pending += s_fds[fd].async.state == IO_ASYNC_PENDING;
    }
    io_assign_ensure();
    SR_STATE_FIELD(io, s_io_aliases);
    for (size_t i = 0; i < IO_ASSIGN_MAX_ALIASES && !io->failed; i++)
        if (memchr(s_io_aliases[i].name, 0, sizeof(s_io_aliases[i].name)) == NULL)
            sr_state_fail(io, "an assigned name does not end");
    SR_STATE_FIELD(io, s_memstick_callbacks);
    SR_STATE_FIELD(io, s_memstick_callback_count);
    if (!io->failed && s_memstick_callback_count > MEMSTICK_CALLBACK_MAX)
        sr_state_fail(io, "%u Memory Stick callbacks", s_memstick_callback_count);
}

/* PPSSPP-derived, not PSP-measured. hrydgard/ppsspp 5116eb3416142fde2efa8252701d5e893cb9bbe8,
 * sceIo.cpp, sceIoGetDevType, sceIoCancel and sceIoGetFdList. Use this runtime's
 * live slots. In particular, a closed standard stream is not an open file. */
static int io_open_fd(uint32_t fd) {
    return fd < sizeof s_fds / sizeof s_fds[0] && s_fds[fd].used &&
           s_fds[fd].kind != FD_KIND_FAILED_OPEN && s_fds[fd].kind != FD_KIND_DIRECTORY;
}

static uint32_t h_IoGetDevType(CpuState *s) {
    static int noted;
    if (!noted) {
        noted = 1;
        fprintf(stderr, "HLE: PPSSPP-derived, not PSP-measured: sceIoGetDevType uses file and block types\n");
    }
    if (!io_open_fd(A0)) return SCE_ERROR_KERNEL_BAD_FILE_DESCRIPTOR;
    return s_fds[A0].raw_umd ? 4u : 0x10u;
}

static uint32_t h_IoCancel(CpuState *s) {
    static int noted;
    if (!noted) {
        noted = 1;
        fprintf(stderr, "HLE: PPSSPP-derived, not PSP-measured: sceIoCancel cannot cancel file operations\n");
    }
    return io_open_fd(A0) ? 0x80020325u : SCE_ERROR_KERNEL_BAD_FILE_DESCRIPTOR;
}

static uint32_t h_IoGetFdList(CpuState *s) {
    static int noted;
    if (!noted) {
        noted = 1;
        fprintf(stderr, "HLE: PPSSPP-derived, not PSP-measured: sceIoGetFdList lists open files in order\n");
    }
    uint32_t open[sizeof s_fds / sizeof s_fds[0]], count = 0;
    for (uint32_t fd = 0; fd < sizeof s_fds / sizeof s_fds[0]; ++fd)
        if (io_open_fd(fd)) open[count++] = fd;
    uint32_t n = A1 < count ? A1 : count;
    if ((int32_t)A1 < 0 || ((A0 | A2) & 0x80000000u) ||
        (n && (!A0 || !sr_guest_span_writable(A0, 4 * n))) || (A2 && !sr_guest_span_writable(A2, 4u)))
        return hle_unmodelled_stop("sceIoGetFdList", "cannot write the list or count");
    for (uint32_t i = 0; i < n; ++i) MEM_W32(A0 + 4 * i, open[i]);
    if (A2) MEM_W32(A2, count);
    return n;
}

static int s_iofilemgr_handlers_registered;

void hle_register_iofilemgr_handlers(void) {
    io_identify_hd_disc();
    if (s_iofilemgr_handlers_registered) return;
    s_iofilemgr_handlers_registered = 1;
    sr_hle_register(0x08bd7374u, "sceIoGetDevType", h_IoGetDevType);
    sr_hle_register(0xe8bc6571u, "sceIoCancel", h_IoCancel);
    sr_hle_register(0x5c2be2ccu, "sceIoGetFdList", h_IoGetFdList);
    sr_hle_register(0x109f50bc, "sceIoOpen", h_IoOpen);
    sr_hle_register(0x779103a0, "sceIoRename", h_IoRename);
    sr_hle_register(0x68963324, "sceIoLseek32", h_IoLseek32);
    sr_hle_register(0x27eb27b8, "sceIoLseek", h_IoLseek);
    sr_hle_register(0x63632449, "sceIoIoctl", h_IoIoctl);
    sr_hle_register(0x810c4bc3, "sceIoClose", h_IoClose);
    sr_hle_register(0xace946e8, "sceIoGetstat", h_IoGetstat);
    sr_hle_register(0xb29ddf9c, "sceIoDopen", h_IoDopen);
    sr_hle_register(0xe3eb004c, "sceIoDread", h_IoDread);
    sr_hle_register(0xeb092469, "sceIoDclose", h_IoDclose);
    sr_hle_register(0x89aa9906, "sceIoOpenAsync", h_IoOpenAsync);
    sr_hle_register(0xa0b5a7c2, "sceIoReadAsync", h_IoReadAsync);
    sr_hle_register(0x71b19e77, "sceIoLseekAsync", h_IoLseekAsync);
    sr_hle_register(0x3251ea56, "sceIoPollAsync", h_IoPollAsync);
    sr_hle_register(0xff5940b6, "sceIoCloseAsync", h_IoCloseAsync);
    sr_hle_register(0x0facab19, "sceIoWriteAsync", h_IoWriteAsync);
    sr_hle_register(0x1117c65f, "sceIoRmdir", h_IoRmdir);
    sr_hle_register(0x55f4717d, "sceIoChdir", h_IoChdir);
    sr_hle_register(0xb293727f, "sceIoChangeAsyncPriority", h_IoChangeAsyncPriority);
    sr_hle_register(0x1b385d8f, "sceIoLseek32Async", h_IoLseek32Async);
    sr_hle_register(0xab96437f, "sceIoSync", h_IoSync);
    sr_hle_register(0xb8a740f4, "sceIoChstat", h_IoChstat);
    sr_hle_register(0xe95a012b, "sceIoIoctlAsync", h_IoIoctlAsync);
    sr_hle_register(0xcb05f8d6, "sceIoGetAsyncStat", h_IoGetAsyncStat);
    sr_hle_register(0xa12a0514, "sceIoSetAsyncCallback", h_IoSetAsyncCallback);
    sr_hle_register(0x54f5fb11, "sceIoDevctl", h_IoDevctl);
    sr_hle_register(0x06a70004, "sceIoMkdir", h_IoMkdir);
    sr_hle_register(0xf27a9c51, "sceIoRemove", h_IoRemove);
    sr_hle_register(0xb2a628c1, "sceIoAssign", h_IoAssign);
    sr_hle_register(0x6d08a871, "sceIoUnassign", h_IoUnassign);
}

/* Registration runs of the shared helpers in hle.c (#307). Each holds one run of this file's
 * registrations, in their order, and is called from the helper where the run stood. */

/* From hle_register_wait_conformance_handlers(). */
void hle_register_wait_conformance_io(void) {
    sr_hle_register(0x6a638d83, "sceIoRead", h_IoRead);
    sr_hle_register(0x42ec03ac, "sceIoWrite", h_IoWrite);
    sr_hle_register(0xe23eec33, "sceIoWaitAsync", h_IoWaitAsync);
    sr_hle_register(0x35dbd746, "sceIoWaitAsyncCB", h_IoWaitAsyncCB);
}
