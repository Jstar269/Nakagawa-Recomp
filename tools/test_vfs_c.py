# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Host-neutral VFS path joining regression test (issue #19).

Proves that:
1. Executable selftest (tests/native/vfs_selftest.c) passes cleanly, exercising all path
   join edge cases (trailing slashes, device prefix stripping, traversal prevention,
   overflow limits).
2. Joining root="fs" and guest="ms0:/PSP/SAVEDATA" produces "fs/PSP/SAVEDATA" or
   "fs\\PSP\\SAVEDATA", never "fsPSP...".
"""

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
SELFTEST_C = ROOT / "tests" / "native" / "vfs_selftest.c"
CC = shutil.which("gcc") or shutil.which("cc") or shutil.which("clang")
#: A gate that exists to run these selftests (the Win32 containment step in CI) sets
#: NK_REQUIRE_CC=1, so a compiler missing from PATH fails the run instead of skipping it.
REQUIRE_CC = os.environ.get("NK_REQUIRE_CC") == "1"


def _require_compiler() -> None:
    if CC is None:
        raise AssertionError("NK_REQUIRE_CC=1 but no C compiler (gcc, cc or clang) is on PATH")


@unittest.skipUnless(CC or REQUIRE_CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
class TestVfsSelftestC(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        _require_compiler()
        cls.tmp = tempfile.mkdtemp(prefix="vfsc_")
        # A class cleanup runs even when setUpClass raises (a compile failure), unlike
        # tearDownClass, so the scratch folder never outlives the run.
        cls.addClassCleanup(shutil.rmtree, cls.tmp, ignore_errors=True)
        cls.exe = os.path.join(cls.tmp, "vfs_selftest.exe")
        result = subprocess.run(
            [
                CC,
                "-std=c11",
                "-O0",
                "-Wall",
                "-Wextra",
                "-Werror",
                f"-I{ROOT / 'src' / 'rt'}",
                "-o",
                cls.exe,
                str(SELFTEST_C),
            ],
            capture_output=True,
            text=True,
        )
        if result.returncode != 0:
            raise AssertionError("vfs_selftest.c did not compile:\n" + result.stderr)

    def test_vfs_path_join_invariants_hold(self):
        result = subprocess.run([self.exe], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("vfs selftest: OK", result.stdout)


def _both_endian16(value: int) -> bytes:
    return value.to_bytes(2, "little") + value.to_bytes(2, "big")


def _both_endian32(value: int) -> bytes:
    return value.to_bytes(4, "little") + value.to_bytes(4, "big")


def _dir_record(name: bytes, extent_lba: int, size_bytes: int, is_dir: bool) -> bytes:
    rec = bytearray(33 + len(name))
    rec[1] = 0
    rec[2:10] = _both_endian32(extent_lba)
    rec[10:18] = _both_endian32(size_bytes)
    rec[25] = 0x02 if is_dir else 0x00
    rec[28:32] = _both_endian16(1)
    rec[32] = len(name)
    rec[33 : 33 + len(name)] = name
    if len(rec) % 2:
        rec.append(0)
    rec[0] = len(rec)
    return bytes(rec)


def create_synthetic_vfs_iso(path: Path) -> None:
    sector_size = 2048
    num_sectors = 1024
    data = bytearray(num_sectors * sector_size)

    # Sector 16: PVD
    pvd_off = 16 * sector_size
    data[pvd_off] = 0x01
    data[pvd_off + 1 : pvd_off + 6] = b"CD001"
    data[pvd_off + 6] = 0x01
    vol_id = "VFS_TEST_DISC"
    data[pvd_off + 40 : pvd_off + 40 + len(vol_id)] = vol_id.encode("latin-1")

    # File contents
    eboot_off = 37 * sector_size
    data[eboot_off : eboot_off + 4096] = b"\xAA" * 4096

    data_off = 39 * sector_size
    data[data_off : data_off + 1000] = b"\x55" * 1000

    sfo_off = 32 * sector_size
    data[sfo_off : sfo_off + 256] = b"\x33" * 256

    tail_off = 1023 * sector_size
    data[tail_off : tail_off + 2048] = b"\x77" * 2048

    # Directories
    root_entries = (
        _dir_record(bytes([0]), 33, sector_size, True)
        + _dir_record(bytes([1]), 33, sector_size, True)
        + _dir_record(b"PSP_GAME", 34, sector_size, True)
    )
    data[33 * sector_size : 33 * sector_size + len(root_entries)] = root_entries

    psp_game_entries = (
        _dir_record(bytes([0]), 34, sector_size, True)
        + _dir_record(bytes([1]), 33, sector_size, True)
        + _dir_record(b"PARAM.SFO;1", 32, 256, False)
        + _dir_record(b"SYSDIR", 35, sector_size, True)
        + _dir_record(b"USRDIR", 36, sector_size, True)
    )
    data[34 * sector_size : 34 * sector_size + len(psp_game_entries)] = psp_game_entries

    sysdir_entries = (
        _dir_record(bytes([0]), 35, sector_size, True)
        + _dir_record(bytes([1]), 34, sector_size, True)
        + _dir_record(b"EBOOT.BIN;1", 37, 4096, False)
    )
    data[35 * sector_size : 35 * sector_size + len(sysdir_entries)] = sysdir_entries

    usrdir_entries = (
        _dir_record(bytes([0]), 36, sector_size, True)
        + _dir_record(bytes([1]), 34, sector_size, True)
        + _dir_record(b"DATA.BIN;1", 39, 1000, False)
        + _dir_record(b"TAIL.BIN;1", 1023, 2048, False)
        + _dir_record(b"BADDIR", 40, sector_size, True)
    )
    data[36 * sector_size : 36 * sector_size + len(usrdir_entries)] = usrdir_entries

    # A directory whose third record is malformed (a length below the 34-byte minimum), with a
    # well-formed record after it: its listing must fail, not end early as if complete.
    malformed = bytearray(20)
    malformed[0] = len(malformed)
    baddir_entries = (
        _dir_record(bytes([0]), 40, sector_size, True)
        + _dir_record(bytes([1]), 36, sector_size, True)
        + _dir_record(b"GOOD.BIN;1", 39, 1000, False)
        + bytes(malformed)
        + _dir_record(b"LATE.BIN;1", 39, 1000, False)
    )
    data[40 * sector_size : 40 * sector_size + len(baddir_entries)] = baddir_entries

    data[pvd_off + 156 : pvd_off + 156 + 34] = _dir_record(bytes([0]), 33, sector_size, True)[:34]
    path.write_bytes(data)


def _susp(tag, body):
    return tag + bytes((4 + len(body), 1)) + body


def _extended_record(name, lba, size, flags=0, system=b""):
    rec = bytearray(_dir_record(name, lba, size, bool(flags & 2)))
    rec[25] = flags
    rec.extend(system)
    rec.extend(bytes(len(rec) % 2))
    rec[0] = len(rec)
    return rec


def _ce(lba, offset, length):
    return _susp(b"CE", b"".join(map(_both_endian32, (lba, offset, length))))


def _extension_disc(*, alternate=None, continuation=None, tail=None, link=None):
    """Two trees in different orders, a split NM and a split file with a gap."""
    data = bytearray(40 * 2048)

    def put(sector, contents, offset=0):
        pos = sector * 2048 + offset
        data[pos:pos + len(contents)] = contents

    for sector, kind, root in [(16, 1, 20), (17, 2, 21), (18, 255, None)]:
        put(sector, bytes((kind,)) + b"CD001\x01")
        if root:
            put(sector, _both_endian16(1), 124)
            put(sector, _dir_record(b"\0", root, 2048, True), 156)
    put(17, b"%/E", 88)
    sp = _susp(b"SP", b"\xbe\xef\0") + _susp(b"ER", b"\x0a\0\0\x01RRIP_1991A")
    if continuation is None:
        continuation = _susp(b"NM", b"\0name.txt") + _susp(b"ST", b"")
    put(26, continuation, 13)
    nm = _susp(b"ZZ", b"unknown") + _susp(b"NM", b"\x01long ") + _ce(26, 13, len(continuation))
    # SL parent and literal components. The target must never be opened.
    if link is None:
        link = _susp(b"SL", b"\0\x04\0\0\x06escape")
    if tail is None:
        tail = _extended_record(b"MULTI.BIN;1", 34, 4)
    put(20, _extended_record(b"\0", 20, 2048, 2, sp)
        + _dir_record(b"\1", 20, 2048, True)
        + _extended_record(b"MULTI.BIN;1", 30, 2048, 128) + tail
        + _extended_record(b"SHORT.TXT;1", 31, 3, system=nm)
        + _extended_record(b"LINK.;1", 0, 0, system=link)
        + _dir_record(b"SUB", 22, 2048, True))
    put(21, _dir_record("Sub".encode("utf-16-be"), 23, 2048, True)
        + _dir_record("multi.bin".encode("utf-16-be"), 35, 3, False))
    put(22, _dir_record(b"CAFE_1.TXT;1", 32, 5, False))
    if alternate is None:
        alternate = "Caf\u00e9 \U0001f34e.txt;1".encode("utf-16-be")
    put(23, _dir_record(alternate, 32, 5, False))
    put(30, b"A" * 2048)
    put(31, b"raw")
    put(32, b"apple")
    put(34, b"tail")
    put(35, b"bad")
    return data


ISO_HARNESS_C = r"""#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include "iso.h"

/* Observe the production reader's allocations and inject short host reads
 * at a particular image offset without depending on host file sharing. */
static unsigned reallocations;
static long short_at = -1;
static int read_error;

static void *count_realloc(void *p, size_t size) {
    reallocations++;
    return realloc(p, size);
}

static size_t image_read(void *dst, size_t size, size_t count, FILE *f) {
    if (short_at >= 0 && ftell(f) == short_at && count > 2) count = 2;
    return fread(dst, size, count, f);
}

#define realloc count_realloc
#define fread image_read
#define ferror(f) ((read_error && ftell(f) == short_at + 2) || ferror(f))
#include "iso_public.c"
#include "iso_dir_walk.c"
#include "iso_mods.c"
#undef ferror
#undef fread
#undef realloc

#if defined(_WIN32) || defined(_WIN64)
#include <windows.h>
static DWORD WINAPI worker_func(LPVOID arg) {
    (void)arg;
    uint8_t buf[256];
    for (int i = 0; i < 500; i++) {
        int got = iso_read(32, 0, buf, 256);
        if (got != 256 || buf[0] != 0x33 || buf[255] != 0x33) return 1;
        got = iso_read(37, 100, buf, 200);
        if (got != 200 || buf[0] != 0xAA || buf[199] != 0xAA) return 1;
    }
    return 0;
}
static int run_concurrency(void) {
    HANDLE th[8];
    for (int i = 0; i < 8; i++) {
        th[i] = CreateThread(NULL, 0, worker_func, NULL, 0, NULL);
        if (!th[i]) return 1;
    }
    WaitForMultipleObjects(8, th, TRUE, INFINITE);
    DWORD code;
    for (int i = 0; i < 8; i++) {
        GetExitCodeThread(th[i], &code);
        CloseHandle(th[i]);
        if (code != 0) return 1;
    }
    return 0;
}
#else
#include <pthread.h>
static void *worker_func(void *arg) {
    (void)arg;
    uint8_t buf[256];
    for (int i = 0; i < 500; i++) {
        int got = iso_read(32, 0, buf, 256);
        if (got != 256 || buf[0] != 0x33 || buf[255] != 0x33) return (void *)(intptr_t)1;
        got = iso_read(37, 100, buf, 200);
        if (got != 200 || buf[0] != 0xAA || buf[199] != 0xAA) return (void *)(intptr_t)1;
    }
    return NULL;
}
static int run_concurrency(void) {
    pthread_t th[8];
    for (int i = 0; i < 8; i++) {
        if (pthread_create(&th[i], NULL, worker_func, NULL) != 0) return 1;
    }
    void *res;
    for (int i = 0; i < 8; i++) {
        pthread_join(th[i], &res);
        if (res != NULL) return 1;
    }
    return 0;
}
#endif

static void set_env_iso(const char *val) {
#if defined(_WIN32) || defined(_WIN64)
    char buf[2048];
    snprintf(buf, sizeof(buf), "PSP_ISO=%s", val ? val : "");
    _putenv(buf);
    SetEnvironmentVariableA("PSP_ISO", val ? val : "");
#else
    if (val && val[0]) setenv("PSP_ISO", val, 1);
    else unsetenv("PSP_ISO");
#endif
}

#define CHECK(test) do { if (!(test)) { fprintf(stderr, "FAIL: %s\n", #test); return 1; } } while (0)

/* An overlay that writes one byte: the third of sector 34. */
static void mark_tail(uint64_t at, uint8_t *dst, uint32_t bytes) {
    const uint64_t want = 34u * 2048u + 2u;
    if (at <= want && want - at < bytes) dst[want - at] = 'X';
}

static int extensions(const char *path, const char *mode, const char *plain) {
    set_env_iso(path);
    IsoDirEntry e;
    uint32_t token, size, lba, sectors;
    char data[12];
    const char *apple = "Caf\xc3\xa9 \xf0\x9f\x8d\x8e.txt";
    if (!strcmp(mode, "ce-io")) {
        short_at = 26 * 2048 + 13;
        CHECK(iso_list("", 0, &e) == -1);
        short_at = -1;
        CHECK(iso_lookup("long name.txt", &lba, &size) == 0 && lba == 31);
        return 0;
    }
    /* A failed read of the long names is no damage: the next try finds them. */
    if (!strcmp(mode, "long-io")) {
        short_at = 21 * 2048;
        CHECK(iso_list("", 0, &e) == -1);
        short_at = -1;
        CHECK(iso_list("SUB", 0, &e) == 1 && !strcmp(e.name, apple));
        return 0;
    }
    if (!strcmp(mode, "short") || !strcmp(mode, "error")) {
        CHECK(iso_lookup("MULTI.BIN", &token, &size) == 0 && size == 2052);
        short_at = 34 * 2048;
        read_error = !strcmp(mode, "error");
        if (read_error) {
            CHECK(iso_read(34, 0, data, 4) == -1);
            CHECK(iso_read(token, 2045, data, 7) == -1);
        } else {
            CHECK(iso_read(34, 0, data, 4) == 2 && !memcmp(data, "ta", 2));
            memset(data, '?', sizeof(data));
            CHECK(iso_read(token, 2045, data, 7) == 5 && !memcmp(data, "AAAta?", 6));
            short_at = 30 * 2048;
            char full[2052];
            CHECK(iso_read(token, 0, full, sizeof(full)) == 2);
        }
        short_at = -1;
        read_error = 0;
        CHECK(iso_read(token, 2045, data, 10) == 7 && !memcmp(data, "AAAtail", 7));
        CHECK(iso_read(token, 2052, data, 1) == 0);
        return 0;
    }
    if (!strcmp(mode, "many")) {
        reallocations = 0;
        CHECK(iso_lookup("MULTI.BIN", &token, &size) == 0 && size == 32 * 2048 + 4);
        CHECK(iso_read(token, size - 5, data, 5) == 5 && !memcmp(data, "Atail", 5));
        /* Six doublings suffice for 33 sections. Allow directory and token growth too. */
        CHECK(reallocations <= 12);
        return 0;
    }
    if (strcmp(mode, "plain") == 0) {
        CHECK(iso_list("", 0, &e) == 1 && !strcmp(e.name, "PSP_GAME"));
        CHECK(iso_lookup("PSP_GAME/PARAM.SFO", &lba, &size) == 0 && lba == 32 && size == 256);
        uint8_t sfo[256];
        CHECK(iso_read(lba, 0, sfo, sizeof(sfo)) == 256);
        for (size_t i = 0; i < sizeof(sfo); i++) CHECK(sfo[i] == 0x33);
        return 0;
    }
    if (strcmp(mode, "ambiguous") == 0) {
        CHECK(iso_list("", 1, &e) == -1);
        CHECK(iso_lookup("beta.txt", &lba, &size) == 0 && lba == 32);
        return 0;
    }
    if (strcmp(mode, "collision") == 0) {
        CHECK(iso_lookup("beta.txt", &lba, &size) == 0 && lba == 32 && size == 5);
        unsigned seen = 0;
        for (int i = 0; i < 2; i++) {
            CHECK(iso_list("", i, &e) == 1);
            CHECK(iso_lookup(e.name, &lba, &size) == 0 && lba == e.lba && size == e.size);
            CHECK(size <= sizeof(data) && iso_read(lba, 0, data, size) == (int)size);
            if (lba == 31) {
                CHECK(!strcmp(e.name, "ALPHA.TXT") && size == 3 && !memcmp(data, "raw", 3));
                seen |= 1;
            } else {
                CHECK(lba == 32 && !strcmp(e.name, "gamma.txt") && size == 5 && !memcmp(data, "apple", 5));
                seen |= 2;
            }
        }
        CHECK(seen == 3 && iso_list("", 2, &e) == 0);
        return 0;
    }
    if (strcmp(mode, "reject") == 0) {
        CHECK(iso_list("", 0, &e) == -1);
        CHECK(iso_list("", 0, &e) == -1);
        CHECK(iso_lookup("MULTI.BIN", &lba, &size) == ISO_LOOKUP_FAILED);   /* not "no such file" */
        return 0;
    }
    /* One long name, or the whole list of them, can't be used (#5901): the file has its plain
     * name, and everything else reads as before. */
    if (strcmp(mode, "badname") == 0 || strcmp(mode, "badlink") == 0 || strcmp(mode, "primary") == 0 ||
        strcmp(mode, "badlong") == 0) {
        int long_sub = strcmp(mode, "badlong") == 0; /* SUB's own long names are sound */
        int short_plain = strcmp(plain, "rr") == 0;
        int link = strcmp(mode, "badlink") == 0;
        CHECK(iso_lookup("MULTI.BIN", &token, &size) == 0 && size == 2052);
        CHECK(iso_read(token, 2045, data, 7) == 7 && !memcmp(data, "AAAtail", 7));
        CHECK(iso_list("", 1, &e) == 1 && !strcmp(e.name, short_plain ? "SHORT.TXT" : "long name.txt"));
        CHECK(!e.is_symlink == !link);
        CHECK(iso_lookup("long name.txt", &lba, &size) == (short_plain ? -1 : 0));
        CHECK(iso_lookup("SHORT.TXT", &lba, &size) == (link ? ISO_LOOKUP_FAILED : 0));
        if (!link) CHECK(lba == 31 && iso_read(lba, 0, data, 3) == 3 && !memcmp(data, "raw", 3));
        CHECK(iso_list("", 2, &e) == 1 && e.is_symlink && iso_lookup("LINK", &lba, &size) == ISO_LOOKUP_FAILED);
        CHECK(iso_list("", 3, &e) == 1 && !strcmp(e.name, "SUB") && iso_list("", 4, &e) == 0);
        CHECK(iso_list("SUB", 0, &e) == 1 && !strcmp(e.name, short_plain || long_sub ? apple : "CAFE_1.TXT"));
        CHECK(iso_list("SUB", 1, &e) == 0);
        CHECK(iso_lookup("SUB/CAFE_1.TXT", &lba, &size) == 0 && lba == 32 && size == 5);
        CHECK(iso_lookup("ghost.txt", &lba, &size) == ISO_LOOKUP_ABSENT);
        return 0;
    }
    /* SUB holds the plain folder DEEP, whose sector a long name of the root gives for SUB. */
    if (strcmp(mode, "deep") == 0) {
        CHECK(iso_lookup("SUB/DEEP/X.BIN", &lba, &size) == 0 && lba == 31 && size == 3);
        CHECK(iso_list("SUB/DEEP", 0, &e) == 1 && !strcmp(e.name, "X.BIN"));
        return 0;
    }
    /* A folder that only the long names have, and whose list is damaged. */
    if (strcmp(mode, "longonly") == 0) {
        CHECK(iso_lookup("MULTI.BIN", &lba, &size) == 0 && iso_is_folder("SUB"));
        CHECK(iso_list("Extra", 0, &e) == -1 && iso_lookup("Extra/X.BIN", &lba, &size) == ISO_LOOKUP_FAILED);
        return 0;
    }
    if (strcmp(mode, "longloop") == 0) {
        CHECK(iso_is_folder("Extra") && !iso_is_folder("Extra/Loop"));
        CHECK(iso_list("Extra", 0, &e) == 1 && iso_list("Extra/Loop", 0, &e) == -1);
        return 0;
    }
    if (strcmp(mode, "cycle") == 0) {
        CHECK(iso_lookup("MULTI.BIN", &lba, &size) == 0);
        CHECK(!iso_is_folder("SUB") && iso_list("SUB", 0, &e) == -1);
        return 0;
    }
    /* A damaged entry costs itself only (#5901): it isn't listed, and its name opens nothing, not
     * the long names' file of that name either. */
    if (strcmp(mode, "damaged") == 0 || strcmp(mode, "damaged-short") == 0 ||
        strcmp(mode, "damaged-sub") == 0) {
        const char *gone = !mode[7] ? "MULTI.BIN" : mode[9] == 'h' ? "SHORT.TXT" : "SUB";
        const char *const names[] = {"MULTI.BIN", "SHORT.TXT", "SUB"};
        CHECK(iso_lookup(gone, &lba, &size) == ISO_LOOKUP_FAILED && !iso_is_folder(gone));
        for (unsigned i = 0; i < 2; i++)
            CHECK(!strcmp(names[i], gone) || iso_lookup(names[i], &lba, &size) == 0);
        CHECK(!strcmp(gone, "SUB") || iso_lookup("SUB/CAFE_1.TXT", &lba, &size) == 0);
        for (unsigned i = 0; i < 3; i++) {
            CHECK(iso_list("", i, &e) == 1 && strcasecmp(e.name, gone));
            CHECK(strcmp(gone, "SHORT.TXT") || strcmp(e.name, "long name.txt"));
        }
        CHECK(iso_list("", 3, &e) == 0);
        return 0;
    }
    /* 40 folders of one file each: folders read before are kept, up to a bound, until the image
     * changes (#5928). Reads are counted in bytes of directories. */
    if (strcmp(mode, "folders") == 0) {
        char name[32];
        CHECK(iso_lookup("F00/X.BIN", &lba, &size) == 0 && iso_lookup("F01/X.BIN", &lba, &size) == 0);
        uint64_t read = nk_iso_reader_directory_bytes_read(s_reader);
        CHECK(read == 3 * 2048);
        for (int i = 0; i < 20; i++) {
            snprintf(name, sizeof(name), "F%02d/X.BIN", i % 2);
            CHECK(iso_lookup(name, &lba, &size) == 0 && size == (uint32_t)(i % 2 + 1));
            CHECK(iso_list(i % 2 ? "F00" : "F01", 0, &e) == 1 && e.size == (uint32_t)(2 - i % 2));
        }
        CHECK(nk_iso_reader_directory_bytes_read(s_reader) == read);
        for (int i = 0; i < 40; i++) {
            snprintf(name, sizeof(name), "F%02d/X.BIN", i);
            CHECK(iso_lookup(name, &lba, &size) == 0 && size == (uint32_t)(i + 1));
        }
        size_t kept = 0;
        for (size_t i = 0; i < ISO_KEPT_FOLDERS; i++) kept += s_folders[i].used != 0;
        CHECK(kept == ISO_KEPT_FOLDERS);
        for (size_t i = 0; i < ISO_KEPT_FOLDERS; i++) CHECK(s_folders[i].dir.capacity == s_folders[i].dir.count);
        /* The root and the folders used last stay; the one used longest ago is read again. */
        read = nk_iso_reader_directory_bytes_read(s_reader);
        CHECK(read == 41 * 2048);
        CHECK(iso_lookup("F39/X.BIN", &lba, &size) == 0 && iso_lookup("F10/X.BIN", &lba, &size) == 0);
        CHECK(nk_iso_reader_directory_bytes_read(s_reader) == read);
        CHECK(iso_lookup("F00/X.BIN", &lba, &size) == 0 && size == 1);
        CHECK(nk_iso_reader_directory_bytes_read(s_reader) == read + 2048);
        /* A big folder makes room by its entries, not by its number. */
        IsoFolder *place = iso_folder_place(ISO_KEPT_ENTRIES - 1);
        kept = 0;
        for (size_t i = 0; i < ISO_KEPT_FOLDERS; i++) kept += s_folders[i].dir.count;
        CHECK(place && !place->used && kept <= 1);
        CHECK(iso_folder_place(ISO_KEPT_ENTRIES + 1) != NULL);
        CHECK(iso_lookup("F00/X.BIN", &lba, &size) == 0);
        set_env_iso(plain);
        CHECK(iso_init() == 0 && !s_folder);
        for (size_t i = 0; i < ISO_KEPT_FOLDERS; i++)
            CHECK(!s_folders[i].used && !s_folders[i].dir.members && !s_folders[i].path[0]);
        CHECK(iso_lookup("F00/X.BIN", &lba, &size) == ISO_LOOKUP_ABSENT);
        return 0;
    }
    CHECK(iso_init() == 0 && iso_sector_count(&sectors) == 0 && sectors == 40);
    if (strcmp(mode, "three") == 0) {
        CHECK(iso_lookup("MULTI.BIN", &token, &size) == 0 && size == 4100);
        CHECK(iso_physical_lba(token) == 30);
        CHECK(iso_list("", 0, &e) == 1 && e.size == 4100 && e.lba == 30);
        char full[4100];
        CHECK(iso_read(token, 0, full, sizeof(full)) == 4100);
        for (int i = 0; i < 2048; i++) CHECK(full[i] == 'A' && full[2048 + i] == 'B');
        CHECK(!memcmp(full + 4096, "tail", 4));
        /* The overlay is asked in disc positions, a split file's later parts included. */
        iso_set_overlay(mark_tail);
        CHECK(iso_read(token, 0, full, sizeof(full)) == 4100);
        CHECK(!memcmp(full + 4095, "BtaXl", 5));
        CHECK(iso_read(34, 0, data, 4) == 4 && !memcmp(data, "taXl", 4));
        iso_set_overlay(NULL);
        CHECK(iso_read(34, 0, data, 4) == 4 && !memcmp(data, "tail", 4));
        CHECK(iso_lookup("LINK", &lba, &size) == ISO_LOOKUP_FAILED);
        return 0;
    }
    CHECK(iso_lookup("disc0:/multi.bin", &token, &size) == 0 && size == 2052);
    CHECK(iso_physical_lba(token) == 30);
    CHECK(iso_list("", 0, &e) == 1 && !strcmp(e.name, "MULTI.BIN") && e.size == 2052 && e.lba == 30);
    CHECK(iso_list("", 1, &e) == 1 && !strcmp(e.name, "long name.txt"));
    CHECK(iso_lookup("long name.txt", &lba, &size) == 0 && lba == 31 && size == 3);
    CHECK(iso_lookup("SHORT.TXT;1", &lba, &size) == 0 && lba == 31);
    CHECK(iso_list("", 2, &e) == 1 && e.is_symlink && !e.is_dir && !strcmp(e.name, "LINK"));
    CHECK(iso_lookup("LINK", &lba, &size) == ISO_LOOKUP_FAILED && iso_list("LINK", 0, &e) == -1);
    CHECK(iso_list("", 3, &e) == 1 && !strcmp(e.name, "SUB") && e.is_dir);
    CHECK(iso_list("", 4, &e) == 0);
    CHECK(iso_list("sub", 0, &e) == 1 && !strcmp(e.name, apple) && e.lba == 32);
    char name[128];
    snprintf(name, sizeof(name), "disc0:/SUB/%s", apple);
    CHECK(iso_lookup(name, &lba, &size) == 0 && size == 5);
    CHECK(iso_read(lba, 0, data, 5) == 5 && !memcmp(data, "apple", 5));
    CHECK(iso_lookup("sub/cafe_1.txt", &lba, &size) == 0 && lba == 32);
    CHECK(iso_read(token, 2045, data, 10) == 7 && !memcmp(data, "AAAtail", 7));
    CHECK(iso_read(token, 2049, data, 3) == 3 && !memcmp(data, "ail", 3));
    CHECK(iso_read(token, 2052, data, 1) == 0);
    CHECK(iso_lookup("disc0:/sce_lbn1e_size803", &lba, &size) == 0 && lba == 30);
    CHECK(iso_read(lba, 2048, data, 3) == 3 && !memcmp(data, "raw", 3));
    CHECK(iso_lookup("disc0:/sce_lbnFFFFFFFF_size1", &lba, &size) == -1);
    /* A raw range that starts on the last sector and runs past the end opens, and its read ends
     * at the end of the image (#5928). One that starts there does not open. */
    char last[4096];
    CHECK(iso_lookup("disc0:/sce_lbn27_size1000", &lba, &size) == 0 && lba == 39 && size == 0x1000);
    CHECK(iso_read(lba, 0, last, size) == 2048 && iso_read(lba, 2048, last, 1) == 0);
    CHECK(iso_lookup("disc0:/sce_lbn27_sizeFFFFFFFF", &lba, &size) == 0 && size == UINT32_MAX);
    CHECK(iso_read(lba, UINT32_MAX - 1, last, 1) == 0);
    CHECK(iso_lookup("disc0:/sce_lbn28_size1", &lba, &size) == -1);
    CHECK(iso_lookup("MULTI.BIN", &lba, &size) == 0 && lba == token);
    set_env_iso(plain);
    CHECK(iso_init() == 0 && iso_sector_count(&sectors) == 0 && sectors == 1024);
    CHECK(iso_list("", 0, &e) == 1 && !strcmp(e.name, "PSP_GAME"));
    CHECK(iso_read(token, 0, data, 1) <= 0);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 4) return extensions(argv[1], argv[2], argv[3]);
    if (argc < 2) {
        fprintf(stderr, "usage: %s <iso_path>\n", argv[0]);
        return 1;
    }
    const char *iso_path = argv[1];

    /* Test 1: Unset / empty PSP_ISO -> iso_init fails */
    set_env_iso("");
    if (iso_init() == 0) {
        fprintf(stderr, "FAIL: iso_init should fail when PSP_ISO is empty\n");
        return 1;
    }

    /* Test 2: Invalid file -> iso_init fails */
    set_env_iso("nonexistent_file_path.iso");
    if (iso_init() == 0) {
        fprintf(stderr, "FAIL: iso_init should fail with nonexistent file\n");
        return 1;
    }

    /* Test 2b: no image configured. A sector-extent name has no image to name sectors of, so it
     * must be not-found and must leave the out-parameters untouched. */
    {
        uint32_t no_lba = 0xFFFFFFFFu, no_sz = 0xFFFFFFFFu;
        set_env_iso("");
        if (iso_lookup("disc0:/sce_lbn0x25_size0x1000", &no_lba, &no_sz) != -1 ||
            no_lba != 0xFFFFFFFFu || no_sz != 0xFFFFFFFFu) {
            fprintf(stderr, "FAIL: sector-extent name with PSP_ISO unset should be not-found\n");
            return 1;
        }
        /* An image that can't be opened says nothing about a file, but nothing about another device either. */
        set_env_iso("nonexistent_file_path.iso");
        if (iso_lookup("disc0:/sce_lbn0x25_size0x1000", &no_lba, &no_sz) != ISO_LOOKUP_FAILED ||
            iso_lookup("disc0:/PSP_GAME/USRDIR/MPEG.PRX", &no_lba, &no_sz) != ISO_LOOKUP_FAILED ||
            iso_lookup("flash0:/kd/mpeg.prx", &no_lba, &no_sz) != ISO_LOOKUP_ABSENT ||
            no_lba != 0xFFFFFFFFu || no_sz != 0xFFFFFFFFu) {
            fprintf(stderr, "FAIL: a lookup with an image that can't be opened should fail, not miss\n");
            return 1;
        }
    }

    /* Test 3: Valid file -> iso_init succeeds */
    set_env_iso(iso_path);
    if (iso_init() != 0) {
        fprintf(stderr, "FAIL: iso_init failed for valid ISO\n");
        return 1;
    }

    /* Test 4: iso_lookup */
    uint32_t lba = 0, sz = 0;
    if (iso_lookup("disc0:/PSP_GAME/SYSDIR/EBOOT.BIN", &lba, &sz) != 0 || lba != 37 || sz != 4096) {
        fprintf(stderr, "FAIL: lookup EBOOT.BIN got lba=%u sz=%u\n", (unsigned)lba, (unsigned)sz);
        return 1;
    }
    if (iso_lookup("disc0:/psp_game/sysdir/eboot.bin", &lba, &sz) != 0 || lba != 37 || sz != 4096) {
        fprintf(stderr, "FAIL: case-insensitive lookup failed\n");
        return 1;
    }
    if (iso_lookup("disc0:/PSP_GAME/SYSDIR/EBOOT.BIN;1", &lba, &sz) != 0 || lba != 37 || sz != 4096) {
        fprintf(stderr, "FAIL: lookup with ;1 failed\n");
        return 1;
    }
    if (iso_lookup("umd0:/PSP_GAME/SYSDIR/EBOOT.BIN", &lba, &sz) != 0 ||
        iso_lookup("umd:PSP_GAME/SYSDIR/EBOOT.BIN", &lba, &sz) != 0 ||
        iso_lookup("./PSP_GAME/SYSDIR/EBOOT.BIN", &lba, &sz) != 0 ||
        iso_lookup("PSP_GAME/SYSDIR/EBOOT.BIN", &lba, &sz) != 0) {
        fprintf(stderr, "FAIL: lookup with alternative prefix failed\n");
        return 1;
    }
    /* The disc answers only for its own devices, in any case. A Memory Stick, host or flash
     * name is not a disc file even when the rest of it is one, so the caller's own device
     * answers it (sceIoGetstat, sceIoOpen and sceIoChstat fall through to the Memory Stick). */
    if (iso_lookup("DISC0:/PSP_GAME/SYSDIR/EBOOT.BIN", &lba, &sz) != 0 || lba != 37 ||
        iso_lookup("umd1:/PSP_GAME/SYSDIR/EBOOT.BIN", &lba, &sz) != 0 || lba != 37) {
        fprintf(stderr, "FAIL: disc device names in any case should resolve\n");
        return 1;
    }
    {
        static const char *const foreign[] = {
            "ms0:/PSP_GAME/SYSDIR/EBOOT.BIN",
            "ms0:/sce_lbn0x25_size0x1000",
            "MS0:/PSP_GAME/PARAM.SFO",
            "host0:/PSP_GAME/SYSDIR/EBOOT.BIN",
            "flash0:/PSP_GAME/SYSDIR/EBOOT.BIN",
            "disc1:/PSP_GAME/SYSDIR/EBOOT.BIN",
            "PSP_GAME/SYSDIR:EBOOT.BIN",
        };
        for (size_t i = 0; i < sizeof(foreign) / sizeof(foreign[0]); i++) {
            uint32_t f_lba = 0xFFFFFFFFu, f_sz = 0xFFFFFFFFu;
            if (iso_lookup(foreign[i], &f_lba, &f_sz) != -1 ||
                f_lba != 0xFFFFFFFFu || f_sz != 0xFFFFFFFFu) {
                fprintf(stderr, "FAIL: '%s' is not on the disc device but resolved\n", foreign[i]);
                return 1;
            }
        }
        IsoDirEntry fde;
        if (iso_list("ms0:/PSP_GAME", 0, &fde) != -1 || iso_list("ms0:/", 0, &fde) != -1) {
            fprintf(stderr, "FAIL: a Memory Stick directory should not list the disc\n");
            return 1;
        }
    }

    if (iso_lookup("disc0:/PSP_GAME/SYSDIR/MISSING.PRX", &lba, &sz) != ISO_LOOKUP_ABSENT ||
        iso_lookup("disc0:/NONE/SYSDIR/EBOOT.BIN", &lba, &sz) != ISO_LOOKUP_ABSENT) {
        fprintf(stderr, "FAIL: a missing file should be absent\n");
        return 1;
    }
    if (iso_lookup("disc0:/PSP_GAME", &lba, &sz) == 0 ||
        iso_lookup("disc0:/PSP_GAME/", &lba, &sz) == 0 ||
        iso_lookup("disc0:/", &lba, &sz) == 0) {
        fprintf(stderr, "FAIL: directory lookup should fail\n");
        return 1;
    }
    /* A folder is told from a file, a name that is not there and another device's name, also with
     * a slash at the end, and the root is one (#5890). */
    {
        static const char *const folders[] = {
            "disc0:/PSP_GAME", "disc0:/PSP_GAME/", "umd1:/psp_game/sysdir//", "disc0:/",
        };
        static const char *const others[] = {
            "disc0:/PSP_GAME/PARAM.SFO", "disc0:/PSP_GAME/PARAM.SFO/", "disc0:/NONE",
            "disc0:/PSP_GAME/NONE/", "disc0:/PSP_GAME/..", "ms0:/PSP_GAME", "ms0:/",
        };
        for (size_t i = 0; i < sizeof(folders) / sizeof(folders[0]); i++) {
            if (!iso_is_folder(folders[i])) {
                fprintf(stderr, "FAIL: %s is a folder on the disc\n", folders[i]);
                return 1;
            }
        }
        for (size_t i = 0; i < sizeof(others) / sizeof(others[0]); i++) {
            if (iso_is_folder(others[i])) {
                fprintf(stderr, "FAIL: %s is no folder on the disc\n", others[i]);
                return 1;
            }
        }
    }
    if (iso_lookup("disc0:/PSP_GAME/SYSDIR/EBOOT.BIN/", &lba, &sz) == 0) {
        fprintf(stderr, "FAIL: trailing slash on file lookup should fail\n");
        return 1;
    }
    if (iso_lookup("disc0:/PSP_GAME/../PSP_GAME/SYSDIR/EBOOT.BIN", &lba, &sz) == 0) {
        fprintf(stderr, "FAIL: path traversal should fail\n");
        return 1;
    }

    /* Test 4b: sector-extent names. The title builds "sce_lbn0x<LBN>_size0x<SIZE>" from the
     * start LBN that sceIoGetstat reports. EBOOT.BIN starts at sector 37 with size 0x1000.
     * The image from Test 3 is open here; the no-image case is Test 2b. */
    if (iso_lookup("disc0:/sce_lbn0x25_size0x1000", &lba, &sz) != 0 || lba != 37 || sz != 0x1000) {
        fprintf(stderr, "FAIL: sector-extent name should resolve to its LBN and size\n");
        return 1;
    }
    /* Either "0x" may be left out: a title writes "sce_lbn<LBN>_size0x<SIZE>". */
    {
        static const char *const spellings[] = {
            "disc0:/sce_lbn25_size1000", "disc0:/sce_lbn025_size0x1000",
            "disc0:/sce_lbn0x25_size1000",
        };
        for (size_t i = 0; i < sizeof(spellings) / sizeof(spellings[0]); i++) {
            lba = sz = 0;
            if (iso_lookup(spellings[i], &lba, &sz) != 0 || lba != 37 || sz != 0x1000) {
                fprintf(stderr, "FAIL: sector-extent spelling %s should resolve\n", spellings[i]);
                return 1;
            }
        }
    }
    /* A module is declared under one spelling, whichever one the title loads it by. */
    {
        static const char *const spellings[] = {
            "disc0:/sce_lbn25_size1000", "disc0:/sce_lbn025_size0x1000",
            "umd0:/sce_lbn0x25_size1000", "disc0:/sce_lbn0X25_size0x1000",
        };
        char extent[64];
        for (size_t i = 0; i < sizeof(spellings) / sizeof(spellings[0]); i++) {
            int named = iso_sector_extent_path(spellings[i], extent, sizeof(extent));
            if (i == 3 ? named : !named || strcmp(extent, "disc0:/sce_lbn0x25_size0x1000") != 0) {
                fprintf(stderr, "FAIL: sector-extent spelling %s\n", spellings[i]);
                return 1;
            }
        }
        if (iso_sector_extent_path("ms0:/sce_lbn0x25_size0x1000", extent, sizeof(extent)) ||
            iso_sector_extent_path("disc0:/PSP_GAME/SYSDIR/EBOOT.BIN", extent, sizeof(extent)) ||
            iso_sector_extent_path("disc0:/sce_lbn0x25_size0x1000", extent, 8)) {
            fprintf(stderr, "FAIL: only a disc sector extent that fits has a spelling\n");
            return 1;
        }
    }
    if (iso_lookup("disc0:/sce_lbn0x25", &lba, &sz) == 0 ||
        iso_lookup("disc0:/sce_lbn0x_size0x1000", &lba, &sz) == 0 ||
        iso_lookup("disc0:/sce_lbn0x25_size0x0", &lba, &sz) == 0 ||
        iso_lookup("disc0:/sce_lbn0x25_size0x1000x", &lba, &sz) == 0 ||
        iso_lookup("disc0:/sce_lbn0x25_size0x1000/", &lba, &sz) == 0 ||
        iso_lookup("disc0:/sce_lbn0x123456789_size0x1", &lba, &sz) == 0 ||
        iso_lookup("disc0:/sce_lbn_size0x1000", &lba, &sz) == 0 ||
        iso_lookup("disc0:/sce_lbn25_size", &lba, &sz) == 0 ||
        iso_lookup("disc0:/sce_lbnx25_size1000", &lba, &sz) == 0) {
        fprintf(stderr, "FAIL: malformed sector-extent name should not resolve\n");
        return 1;
    }

    /* Test 5: iso_physical_lba */
    if (iso_physical_lba(37) != 37 || iso_physical_lba(1023) != 1023) {
        fprintf(stderr, "FAIL: iso_physical_lba mismatch\n");
        return 1;
    }

    /* Test 6: iso_read & seek & EOF & partial read */
    uint8_t read_buf[4096];
    int got = iso_read(37, 0, read_buf, 4096);
    if (got != 4096) {
        fprintf(stderr, "FAIL: iso_read got %d, expected 4096\n", got);
        return 1;
    }
    for (int i = 0; i < 4096; i++) {
        if (read_buf[i] != 0xAA) {
            fprintf(stderr, "FAIL: iso_read byte mismatch at %d\n", i);
            return 1;
        }
    }
    got = iso_read(37, 2048, read_buf, 512);
    if (got != 512 || read_buf[0] != 0xAA || read_buf[511] != 0xAA) {
        fprintf(stderr, "FAIL: offset read failed\n");
        return 1;
    }
    if (iso_read(37, 0, read_buf, 0) != 0) {
        fprintf(stderr, "FAIL: zero length read should return 0\n");
        return 1;
    }
    got = iso_read(1024, 0, read_buf, 100);
    if (got != 0) {
        fprintf(stderr, "FAIL: read at/past EOF should return 0, got %d\n", got);
        return 1;
    }
    got = iso_read(1023, 2000, read_buf, 100);
    if (got != 48) {
        fprintf(stderr, "FAIL: partial read at EOF should return 48, got %d\n", got);
        return 1;
    }
    for (int i = 0; i < 48; i++) {
        if (read_buf[i] != 0x77) {
            fprintf(stderr, "FAIL: partial read content mismatch at %d\n", i);
            return 1;
        }
    }

    /* Test 7: iso_list */
    IsoDirEntry de;
    int r = iso_list("disc0:/", 0, &de);
    if (r != 1 || strcmp(de.name, "PSP_GAME") != 0 || !de.is_dir || de.lba != 34) {
        fprintf(stderr, "FAIL: root iso_list index 0: r=%d name='%s' is_dir=%d lba=%u\n",
                r, de.name, de.is_dir, (unsigned)de.lba);
        return 1;
    }
    if (iso_list("disc0:/", 1, &de) != 0) {
        fprintf(stderr, "FAIL: root iso_list index 1 should return 0 (EOF)\n");
        return 1;
    }
    if (iso_list("disc0:/PSP_GAME", 0, &de) != 1 || strcmp(de.name, "PARAM.SFO") != 0 || de.is_dir || de.size != 256 || de.lba != 32) {
        fprintf(stderr, "FAIL: PSP_GAME entry 0 mismatch\n");
        return 1;
    }
    if (iso_list("disc0:/PSP_GAME", 1, &de) != 1 || strcmp(de.name, "SYSDIR") != 0 || !de.is_dir || de.lba != 35) {
        fprintf(stderr, "FAIL: PSP_GAME entry 1 mismatch\n");
        return 1;
    }
    if (iso_list("disc0:/PSP_GAME", 2, &de) != 1 || strcmp(de.name, "USRDIR") != 0 || !de.is_dir || de.lba != 36) {
        fprintf(stderr, "FAIL: PSP_GAME entry 2 mismatch\n");
        return 1;
    }
    if (iso_list("disc0:/PSP_GAME", 3, &de) != 0) {
        fprintf(stderr, "FAIL: PSP_GAME entry 3 should return 0\n");
        return 1;
    }
    if (iso_list("disc0:/PSP_GAME/PARAM.SFO", 0, &de) != -1) {
        fprintf(stderr, "FAIL: iso_list on regular file should return -1\n");
        return 1;
    }
    if (iso_list("disc0:/NONEXISTENT_DIR", 0, &de) != -1) {
        fprintf(stderr, "FAIL: iso_list on nonexistent dir should return -1\n");
        return 1;
    }

    /* Test 7b: a malformed record fails the listing at every index, every time: no short
     * listing is served (or cached) as if the directory ended there. */
    for (int attempt = 0; attempt < 2; attempt++) {
        if (iso_list("disc0:/PSP_GAME/USRDIR/BADDIR", 0, &de) != -1 ||
            iso_list("disc0:/PSP_GAME/USRDIR/BADDIR", 1, &de) != -1) {
            fprintf(stderr, "FAIL: a directory with a malformed record should fail its listing\n");
            return 1;
        }
    }
    /* A well-formed directory still lists after the failed one. */
    if (iso_list("disc0:/PSP_GAME", 0, &de) != 1 || strcmp(de.name, "PARAM.SFO") != 0) {
        fprintf(stderr, "FAIL: a good listing after a malformed one mismatched\n");
        return 1;
    }

    /* Test 7c: an open image is kept; PSP_ISO is read again only by iso_init(). */
    {
        uint8_t keep[16];
        set_env_iso("nonexistent_file_path.iso");
        if (iso_read(32, 0, keep, sizeof(keep)) != (int)sizeof(keep) || keep[0] != 0x33 ||
            iso_lookup("disc0:/PSP_GAME/SYSDIR/EBOOT.BIN", &lba, &sz) != 0 || lba != 37) {
            fprintf(stderr, "FAIL: the open image should be kept while PSP_ISO is not re-read\n");
            return 1;
        }
        if (iso_init() == 0 || iso_read(32, 0, keep, sizeof(keep)) != -1) {
            fprintf(stderr, "FAIL: iso_init should re-read PSP_ISO and drop the old image\n");
            return 1;
        }
        set_env_iso(iso_path);
        if (iso_init() != 0 || iso_read(32, 0, keep, sizeof(keep)) != (int)sizeof(keep)) {
            fprintf(stderr, "FAIL: iso_init should reopen the image PSP_ISO names\n");
            return 1;
        }
    }

    /* Test 8: Multithreaded concurrent reads */
    if (run_concurrency() != 0) {
        fprintf(stderr, "FAIL: multithreaded concurrent read test failed\n");
        return 1;
    }

    /* Test 9: a PSP_ISO longer than the reader takes is refused by name, never truncated
     * (a truncated copy never matches the variable again, so every call would reopen). */
    {
        static char long_path[1101];
        memset(long_path, 'a', sizeof(long_path) - 5u);
        memcpy(long_path + sizeof(long_path) - 5u, ".iso", 5u);
        set_env_iso(long_path);
        uint32_t l_lba = 0, l_sz = 0;
        if (iso_init() == 0 || iso_lookup("disc0:/PSP_GAME/SYSDIR/EBOOT.BIN", &l_lba, &l_sz) != -1) {
            fprintf(stderr, "FAIL: an over-long PSP_ISO should open no image\n");
            return 1;
        }
    }

#if defined(_WIN32) || defined(_WIN64)
    /* Test 10: a PSP_ISO that names a Windows device is refused by name and opens nothing
     * (#3337). Each spelling names this test's own image (iso_path is absolute), so a missing
     * refusal opens it through the device namespace instead of failing. */
    {
        static const char *const prefixes[] = { "\\\\.\\", "\\??\\", "//./" };
        char device_iso[1024];
        for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
            int written = snprintf(device_iso, sizeof(device_iso), "%s%s", prefixes[i], iso_path);
            if (written < 0 || (size_t)written >= sizeof(device_iso)) {
                fprintf(stderr, "FAIL: the device spelling of the test image does not fit\n");
                return 1;
            }
            set_env_iso(device_iso);
            uint32_t d_lba = 0, d_sz = 0;
            if (iso_init() == 0 ||
                iso_lookup("disc0:/PSP_GAME/SYSDIR/EBOOT.BIN", &d_lba, &d_sz) != ISO_LOOKUP_FAILED) {
                fprintf(stderr, "FAIL: a PSP_ISO naming a device should open no image: %s\n",
                        device_iso);
                return 1;
            }
        }
        set_env_iso(iso_path);
        if (iso_init() != 0) {
            fprintf(stderr, "FAIL: the image's own path should open after a device refusal\n");
            return 1;
        }
    }
#endif

    printf("iso_vfs_test: OK\n");
    return 0;
}
"""


@unittest.skipUnless(CC or REQUIRE_CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
class TestPublicIsoVfsC(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        _require_compiler()
        cls.tmp = tempfile.mkdtemp(prefix="isovfsc_")
        cls.addClassCleanup(shutil.rmtree, cls.tmp, ignore_errors=True)
        cls.iso_path = Path(cls.tmp) / "vfs_test.iso"
        create_synthetic_vfs_iso(cls.iso_path)

        cls.test_c = Path(cls.tmp) / "iso_test_harness.c"
        cls.test_c.write_text(ISO_HARNESS_C, encoding="utf-8")

        cls.exe = os.path.join(cls.tmp, "iso_vfs_test.exe")
        cmd = [
            CC,
            "-std=c11",
            "-O0",
            "-Wall",
            "-Wextra",
            "-Werror",
            f"-I{ROOT / 'src' / 'rt'}",
            "-o",
            cls.exe,
            str(cls.test_c),
            str(ROOT / "src" / "core" / "nk_shared_helpers.c"),
            str(ROOT / "src" / "rt" / "perf.c"),
        ]
        result = subprocess.run(cmd, capture_output=True, text=True)
        if result.returncode != 0:
            raise AssertionError("iso_test_harness did not compile:\n" + result.stderr)

    def run_image(self, data, mode, note, plain=None):
        path = Path(self.tmp) / "extensions.iso"
        path.write_bytes(data)
        result = subprocess.run([self.exe, str(path), mode, plain or str(self.iso_path)],
                                capture_output=True, timeout=15)
        self.assertEqual(result.returncode, 0, result.stderr)
        if note is None:
            self.assertEqual(result.stderr, b"")
        else:
            self.assertIn(note.encode(), result.stderr)
        if mode == "short":
            self.assertNotIn(b"ISO_EXTENT_READ", result.stderr)
        return result.stderr

    def test_plain_system_use(self):
        for system in (b"SPECIAL DATA", b"SP", b"SP\x07\x01\xbe\xef",
                       b"SP\x08\x01\xbe\xef\0\0", b"SP\x07\x02\xbe\xef\0",
                       b"SP\x07\x01\xbe\xee\0", bytes(14) + b"SPECIAL DATA"):
            with self.subTest(system=system):
                data = bytearray(self.iso_path.read_bytes())
                root = 33 * 2048
                entries = (_extended_record(b"\0", 33, 2048, 2, system)
                           + _dir_record(b"\1", 33, 2048, True)
                           + _dir_record(b"PSP_GAME", 34, 2048, True))
                data[root:root + len(entries)] = entries
                self.run_image(data, "plain", None)
        # A real SP still makes malformed fields after it fatal.
        data = _extension_disc()
        data[20 * 2048 + 34 + 7 + 2] = 3  # invalid ER length
        self.run_image(data, "reject", "ISO_MALFORMED_SUSP")

    def test_rock_ridge_name_collision(self):
        alpha = _extended_record(b"ALPHA.TXT;1", 31, 3, system=_susp(b"NM", b"\0beta.txt"))
        beta = _extended_record(b"BETA.TXT;1", 32, 5, system=_susp(b"NM", b"\0gamma.txt"))
        raw = _extended_record(b"ALPHA.TXT;1", 31, 3, system=_susp(b"NM", b"\0sce_lbn20_size5"))
        duplicate = _dir_record(b"ALPHA.TXT;2", 35, 3, False)
        for case, records in [("first", alpha + beta), ("last", beta + alpha),
                              ("sector", raw + beta), ("duplicate", duplicate + alpha + beta)]:
            with self.subTest(case=case):
                data = _extension_disc()
                data[17 * 2048] = 255  # primary tree only
                entries = (_extended_record(b"\0", 20, 2048, 2, _susp(b"SP", b"\xbe\xef\0"))
                           + _dir_record(b"\1", 20, 2048, True) + records)
                data[20 * 2048:21 * 2048] = entries.ljust(2048, b"\0")
                if case == "duplicate":
                    self.run_image(data, "ambiguous", "ISO_AMBIGUOUS_NAME")
                else:
                    self.run_image(data, "collision", "ISO_EXTENSIONS")

    def test_split_volume_sequence(self):
        one, two = _both_endian16(1), _both_endian16(2)
        mixed = one[:2] + two[2:]
        for descriptor, first, last in [(one, mixed, mixed), (one, two, two), (one, one, two),
                                        (mixed, one, one), (bytes(4), bytes(4), bytes(4)),
                                        (two, two, two)]:
            with self.subTest(descriptor=descriptor, first=first, last=last):
                data = _extension_disc()
                for sector in (16, 17):
                    data[sector * 2048 + 124:sector * 2048 + 128] = descriptor
                pos = 20 * 2048
                for sequence in (first, last):
                    pos = data.index(b"MULTI.BIN;1", pos) - 33
                    data[pos + 28:pos + 32] = sequence
                    pos += data[pos]
                if descriptor == first == last == two:
                    self.run_image(data, "read", "ISO_SYMLINK_REFUSED")
                else:
                    self.run_image(data, "damaged", "ISO_MULTI_EXTENT")

    def test_extension_reads(self):
        self.run_image(_extension_disc(), "read", "ISO_SYMLINK_REFUSED")
        # An enhanced descriptor can precede the Joliet one.
        data = _extension_disc()
        data[18 * 2048:20 * 2048] = data[17 * 2048:19 * 2048]
        data[17 * 2048 + 6] = 2
        data[17 * 2048 + 88:17 * 2048 + 91] = bytes(3)
        self.run_image(data, "read", "ISO_SYMLINK_REFUSED")
        # Two disjoint continuation areas in one sector are not a cycle.
        end = _susp(b"NM", b"\0name.txt")
        data = _extension_disc(continuation=_ce(26, 70, len(end)))
        start = 26 * 2048 + 70
        data[start:start + len(end)] = end
        self.run_image(data, "read", "ISO_SYMLINK_REFUSED")

    def test_damaged_joliet_descriptors_leave_the_plain_names(self):
        def disc(offset, value):
            data = _extension_disc()
            data[17 * 2048 + offset] = value
            return data

        for offset, value, note in [(90, ord("X"), "ISO_MALFORMED_DESCRIPTOR"),
                                    (162, 1, "ISO_JOLIET_ROOT"), (6, 0, "ISO_MALFORMED_DESCRIPTOR"),
                                    (1, 0, "ISO_MALFORMED_DESCRIPTOR")]:
            with self.subTest(offset=offset):
                self.run_image(disc(offset, value), "primary", note)
        data = _extension_disc()
        data[18 * 2048:18 * 2048 + 7] = bytes(7)
        self.run_image(data, "primary", "ISO_MALFORMED_DESCRIPTOR")

    def test_continuation_budget(self):
        end = _susp(b"NM", b"\0name.txt")
        for hops in (40, 41):
            with self.subTest(hops=hops):
                # Pack disjoint areas in reverse order after the initial pointer.
                data = _extension_disc(continuation=_ce(26, 13 + 28 * (hops - 1), 28))
                field = end
                for i in range(1, hops):
                    offset = 13 + 28 * i
                    pos = 26 * 2048 + offset
                    data[pos:pos + len(field)] = field
                    field = _ce(26, offset, len(field))
                if hops == 40:
                    self.run_image(data, "read", "ISO_SYMLINK_REFUSED")
                else:
                    self.run_image(data, "reject", "ISO_SUSP_CHAIN_TOO_LONG")
        # A single in-range area over the directory limit, even with an early ST.
        data = _extension_disc()
        pos = data.index(_ce(26, 13, len(end) + 4))
        data[pos:pos + 28] = _ce(40, 0, 512 * 1024 + 1)
        data.extend((end + _susp(b"ST", b"")).ljust(512 * 1024 + 1, b"\0"))
        self.run_image(data, "reject", "ISO_SUSP_CHAIN_TOO_LONG")

    def test_continuation_read_failure(self):
        self.run_image(_extension_disc(), "ce-io", "ISO_CE_READ")

    def test_long_name_read_failure(self):
        self.run_image(_extension_disc(), "long-io", "ISO_DIRECTORY_READ")

    def test_section_growth(self):
        tail = (_extended_record(b"MULTI.BIN;1", 30, 2048, 128) * 31
                + _extended_record(b"MULTI.BIN;1", 34, 4))
        self.run_image(_extension_disc(tail=tail), "many", "ISO_EXTENSIONS")

    def test_read_folders_are_kept_and_bounded(self):
        data = _extension_disc() + bytes(41 * 2048)
        data[17 * 2048] = 255  # primary tree only
        root = b"".join(_dir_record(b"F%02d" % i, 40 + i, 2048, True) for i in range(40))
        data[20 * 2048:21 * 2048] = root.ljust(2048, b"\0")
        for i in range(40):
            record = _dir_record(b"X.BIN;1", 30, i + 1, False)
            data[(40 + i) * 2048:(40 + i) * 2048 + len(record)] = record
        self.run_image(data, "folders", None)

    def test_split_short_read(self):
        self.run_image(_extension_disc(), "short", "ISO_EXTENSIONS")

    def test_extent_read_error(self):
        self.run_image(_extension_disc(), "error", "ISO_EXTENT_READ")

    def test_sections_across_directory_sectors(self):
        # Continue the chain after a sector's zero padding. Move the second
        # tree's root so the primary directory has room for the extra sector.
        middle = _extended_record(b"MULTI.BIN;1", 33, 2048, 128)
        data = _extension_disc(tail=middle + _extended_record(b"MULTI.BIN;1", 34, 4))
        data[24 * 2048:25 * 2048] = data[21 * 2048:22 * 2048]
        data[17 * 2048 + 158:17 * 2048 + 166] = _both_endian32(24)
        data[16 * 2048 + 166:16 * 2048 + 174] = _both_endian32(4096)
        data[20 * 2048 + 10:20 * 2048 + 18] = _both_endian32(4096)
        cut = data.index(middle, 20 * 2048)
        data[21 * 2048:22 * 2048] = data[cut:21 * 2048].ljust(2048, b"\0")
        data[cut:21 * 2048] = bytes(21 * 2048 - cut)
        data[33 * 2048:34 * 2048] = b"B" * 2048
        self.run_image(data, "three", "ISO_SYMLINK_REFUSED")

    def test_a_bad_long_name_leaves_the_plain_name(self):
        for name in [b"\0a\xff", b"\xd8\0", b"\xdc\0", b"\xd8\0\0x",
                     *[s.encode("utf-16-be") for s in ("a\0b", "a/b", "..", "a\\b", "ms0:x", "a*?")]]:
            with self.subTest(joliet=name):
                self.run_image(_extension_disc(alternate=name), "badname", "ISO_JOLIET_NAME")
        long = _susp(b"NM", b"\x01" + b"x" * 200) + _susp(b"NM", b"\0" + b"y" * 200)
        for name in [_susp(b"NM", b"\0/x"), _susp(b"NM", b"\0x\0y"), _susp(b"NM", b"\0\xc0\xaf"), long]:
            with self.subTest(rock_ridge=name[:12]):
                self.run_image(_extension_disc(continuation=name), "badname", "ISO_RR_NAME", "rr")
                # A link stays one, also when the field that says so follows the bad name.
                link = name + _susp(b"SL", b"\0\0\x01x")
                self.run_image(_extension_disc(continuation=link), "badlink", "ISO_SYMLINK_REFUSED", "rr")

    def test_a_damaged_entry_leaves_the_rest_of_its_folder(self):
        final = _extended_record(b"MULTI.BIN;1", 34, 4)
        for tail in [b"", _extended_record(b"MULTI.BIN;2", 34, 4),
                     _extended_record(b"MULTI.BIN;1", 34, 4, 2), _extended_record(b"MULTI.BIN;1", 40, 1),
                     # The sections after a damaged one are no file of their own.
                     _extended_record(b"MULTI.BIN;1", 30, 2047, 128) + final,
                     _extended_record(b"MULTI.BIN;1", 41, 2048, 128) + final,
                     # Nor are they behind another record.
                     _dir_record(b"\1", 20, 2048, True) + final,
                     # A later section with a long name that the first one doesn't have.
                     _extended_record(b"MULTI.BIN;1", 34, 4, system=_susp(b"NM", b"\0other.bin"))]:
            with self.subTest(tail=bytes(tail)):
                self.run_image(_extension_disc(tail=tail), "damaged", "ISO_MULTI_EXTENT")
        self.run_image(_extension_disc()[:34 * 2048 + 3], "damaged", "ISO_MULTI_EXTENT")
        for name, mode in [(b"SHORT.TXT;1", "damaged-short"), (b"SUB", "damaged-sub")]:
            for offset, note in [(6, "ISO_EXTENT_RANGE"), (10, "ISO_EXTENT_RANGE")]:
                with self.subTest(name=name, offset=offset):
                    data = _extension_disc()
                    data[data.index(name, 20 * 2048) - 33 + offset] ^= 1
                    self.run_image(data, mode, note)
        data = _extension_disc()
        pos = data.index(b"SUB", 20 * 2048) - 33
        data[pos + 10:pos + 18] = bytes(8)
        self.run_image(data, "damaged-sub", "ISO_DIRECTORY_RANGE")
        # A split file that is the folder's last record and has no last section.
        first = _extended_record(b"MULTI.BIN;1", 30, 2048, 128)
        root = _extension_disc(tail=b"")[20 * 2048:21 * 2048].replace(first, b"")
        end = root.index(b"SUB") + 3
        data = _extension_disc()
        data[20 * 2048:21 * 2048] = (root[:end] + first).ljust(2048, b"\0")
        self.run_image(data, "damaged", "ISO_MULTI_EXTENT")

    def test_a_split_file_over_4_gib_is_damaged(self):
        # 4096 sections of 1 MiB, all the same sectors, and 4 bytes: the 32-bit sum would be 4.
        section = _extended_record(b"MULTI.BIN;1", 140, 1 << 20, 128)
        sectors = [bytes(section) * 46] * 89 + [bytes(section) * 2 + bytes(_extended_record(b"MULTI.BIN;1", 34, 4))]
        data = _extension_disc(tail=b"")
        head = data.index(b"MULTI.BIN;1", 20 * 2048) - 33
        after = data[head + len(_extended_record(b"MULTI.BIN;1", 30, 2048, 128)):21 * 2048]
        root = data[20 * 2048:head].ljust(2048, b"\0")
        root += b"".join(s.ljust(2048, b"\0") for s in sectors) + after.ljust(2048, b"\0")
        size = _both_endian32(len(root))
        root[2:10], root[10:18] = _both_endian32(40), size
        data[16 * 2048 + 158:16 * 2048 + 174] = _both_endian32(40) + size
        self.assertLessEqual(40 * 2048 + len(root), 140 * 2048)
        data = (data + root).ljust(140 * 2048 + (1 << 20), b"\0")
        self.run_image(data, "damaged", "ISO_MULTI_EXTENT")

    def test_a_bad_long_name_leaves_the_split_file(self):
        bad = _susp(b"NM", b"\0/x")
        # In each section, or in the first one only.
        for later in (bad, _susp(b"NM", b"\0x")):
            with self.subTest(later=later):
                data = _extension_disc(tail=_extended_record(b"MULTI.BIN;1", 34, 4, system=later))
                root = data[20 * 2048:21 * 2048].replace(_extended_record(b"MULTI.BIN;1", 30, 2048, 128),
                                                         _extended_record(b"MULTI.BIN;1", 30, 2048, 128, bad))
                data[20 * 2048:21 * 2048] = root[:2048]
                self.run_image(data, "badlong", "ISO_RR_NAME")

    def test_a_damaged_list_of_long_names_leaves_the_plain_names(self):
        note = b"ISO_MALFORMED_DIRECTORY: disc folder '%s': its list of long file names is damaged; its plain names are used"
        joliet_multi = 21 * 2048 + 40  # the second record of the Joliet root
        for offset, value in [(21 * 2048, b"\x0a"), (21 * 2048, b"\xff" * 2048), (joliet_multi, b"\x0a")]:
            with self.subTest(offset=offset, bytes=len(value)):
                data = _extension_disc()
                self.assertIn(data[joliet_multi], range(34, 64))
                data[offset:offset + len(value)] = value
                self.assertEqual(self.run_image(data, "primary", "").count(note % b""), 1)
        data = _extension_disc()
        data[23 * 2048] = 10
        self.assertEqual(self.run_image(data, "primary", "").count(note % b"SUB"), 1)
        # The same damage in the plain list still refuses the folder.
        data = _extension_disc()
        data[20 * 2048] = 10
        self.assertNotIn(b"plain names are used", self.run_image(data, "reject", "ISO_MALFORMED_DIRECTORY"))

    def test_a_cycle_of_long_names_leaves_the_plain_names(self):
        def disc(joliet_sub):
            data = _extension_disc()
            data[21 * 2048 + 2:21 * 2048 + 10] = _both_endian32(joliet_sub)
            return data

        note = b"ISO_DIRECTORY_CYCLE: disc folder 'SUB': its list of long file names is damaged; its plain names are used"
        for sector in (21, 20):  # the root's long names, and its plain ones
            with self.subTest(sector=sector):
                self.assertEqual(self.run_image(disc(sector), "primary", "").count(note), 1)
        # A long name that leads to a plain folder further down costs nothing there.
        data = disc(24)
        data[22 * 2048:23 * 2048] = _dir_record(b"DEEP", 24, 2048, True).ljust(2048, b"\0")
        data[24 * 2048:25 * 2048] = _dir_record(b"X.BIN;1", 31, 3, False).ljust(2048, b"\0")
        self.assertNotIn(b"ISO_DIRECTORY_CYCLE", self.run_image(data, "deep", "ISO_JOLIET_NAME"))
        # A cycle in the plain folders is still refused.
        data = _extension_disc()
        pos = data.index(b"SUB", 20 * 2048) - 33
        data[pos + 2:pos + 10] = _both_endian32(20)
        self.assertNotIn(b"plain names are used", self.run_image(data, "cycle", "ISO_DIRECTORY_CYCLE"))

    def test_a_folder_only_the_long_names_have_needs_a_sound_list(self):
        utf16 = "utf-16-be"
        root = (_dir_record("Extra".encode(utf16), 24, 2048, True) + _dir_record("Sub".encode(utf16), 23, 2048, True))
        data = _extension_disc()
        data[21 * 2048:22 * 2048] = root.ljust(2048, b"\0")
        data[24 * 2048] = 10
        self.assertNotIn(b"plain names are used", self.run_image(data, "longonly", "ISO_MALFORMED_DIRECTORY"))
        loop = _dir_record("Loop".encode(utf16), 21, 2048, True)
        data[21 * 2048:22 * 2048] = root.ljust(2048, b"\0")
        data[24 * 2048:24 * 2048 + len(loop)] = loop
        self.assertNotIn(b"plain names are used", self.run_image(data, "longloop", "ISO_DIRECTORY_CYCLE"))

    def test_a_damaged_long_entry_costs_only_its_long_name(self):
        def entry(name, *args):
            return _extended_record(name.encode("utf-16-be"), *args)

        sub, last = entry("Sub", 23, 2048, 2), entry("ghost.txt", 34, 4)
        first = entry("ghost.txt", 30, 2048, 128)
        for case, records, note in [
            ("extent", entry("ghost.txt", 41, 3), "ISO_EXTENT_RANGE"),
            ("no last section", first, "ISO_MULTI_EXTENT"),
            ("no last section, not last", first + entry("other.txt", 41, 3), "ISO_MULTI_EXTENT"),
            ("bad section", first + entry("ghost.txt", 41, 4), "ISO_MULTI_EXTENT"),
            ("bad first section", entry("ghost.txt", 30, 2047, 128) + last, "ISO_MULTI_EXTENT"),
            ("bad name between", first + entry("a*b", 31, 3) + last, "ISO_MULTI_EXTENT"),
            ("file between", first + entry("multi.bin", 35, 3) + last, "ISO_MULTI_EXTENT"),
        ]:
            with self.subTest(case=case):
                data = _extension_disc()
                data[21 * 2048:22 * 2048] = (sub + records).ljust(2048, b"\0")
                stderr = self.run_image(data, "badlong", note)
                self.assertIn(b"damaged entries in its long names: ", stderr)
                self.assertIn(b"these long names aren't used", stderr)

    def test_malformed_extensions(self):
        for options, note in [
            (dict(continuation=_ce(26, 13, 28)), "ISO_CE_CYCLE"),
            (dict(continuation=_ce(26, 12, 2)), "ISO_CE_CYCLE"),
            (dict(continuation=_ce(26, 40, 2)), "ISO_CE_CYCLE"),
            (dict(continuation=_ce(39, 2047, 12)), "ISO_CE_RANGE"),
            (dict(continuation=_ce(25, 2048, 28)), "ISO_CE_RANGE"),
            (dict(continuation=b"NM\x10\x01\0x"), "ISO_MALFORMED_SUSP"),
            (dict(continuation=_susp(b"NM", b"\x01x")), "ISO_MALFORMED_SUSP"),
            (dict(link=_susp(b"SL", b"\0\0\x08x")), "ISO_MALFORMED_SUSP"),
        ]:
            with self.subTest(options=options):
                self.run_image(_extension_disc(**options), "reject", note)

    def test_public_iso_vfs_contract(self):
        result = subprocess.run([self.exe, str(self.iso_path)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("iso_vfs_test: OK", result.stdout)
        # Both refusals are named where a person reading the log can see them.
        self.assertIn(
            "ISO_MALFORMED_DIRECTORY: directory 'PSP_GAME/USRDIR/BADDIR' has a malformed record",
            result.stderr,
        )
        self.assertEqual(result.stderr.count("ISO_PATH_TOO_LONG: PSP_ISO is 1100 bytes"), 1,
                         result.stderr)
        # A PSP_ISO naming a Windows device (Test 10, Windows only) is named once, however
        # many times it is refused.
        self.assertEqual(
            result.stderr.count("DISC_PATH_IS_DEVICE: PSP_ISO names a Windows device"),
            1 if sys.platform == "win32" else 0, result.stderr)


class TestSelftestHarness(unittest.TestCase):
    """The two selftest classes fail loudly where a gate needs them, and clean up after a failure."""

    def _run_without_compiler(self, require: bool) -> subprocess.CompletedProcess:
        env = {key: value for key, value in os.environ.items() if key != "NK_REQUIRE_CC"}
        if require:
            env["NK_REQUIRE_CC"] = "1"
        with tempfile.TemporaryDirectory() as empty:
            env["PATH"] = empty
            env["PYTHONPATH"] = str(ROOT / "tools")
            return subprocess.run(
                [sys.executable, "-m", "unittest", "test_vfs_c.TestVfsSelftestC",
                 "test_vfs_c.TestPublicIsoVfsC"],
                cwd=empty, env=env, capture_output=True, text=True, timeout=120)

    def test_required_compiler_missing_fails_instead_of_skipping(self):
        skipped = self._run_without_compiler(require=False)
        self.assertEqual(skipped.returncode, 0, skipped.stdout + skipped.stderr)
        expected = sum(unittest.defaultTestLoader.loadTestsFromTestCase(cls).countTestCases()
                       for cls in (TestVfsSelftestC, TestPublicIsoVfsC))
        self.assertIn(f"skipped={expected}", skipped.stderr)
        required = self._run_without_compiler(require=True)
        self.assertNotEqual(required.returncode, 0, required.stdout + required.stderr)
        self.assertIn("NK_REQUIRE_CC=1 but no C compiler", required.stderr)
        self.assertNotIn("skipped", required.stderr)

    def test_a_compile_failure_leaves_no_scratch_folder(self):
        for base in (TestVfsSelftestC, TestPublicIsoVfsC):
            probe = type(base.__name__ + "Probe", (base,), {})
            with self.subTest(selftest=base.__name__):
                # The interpreter is not a C compiler, so the compile step fails for certain.
                with mock.patch(f"{__name__}.CC", sys.executable):
                    with self.assertRaises(AssertionError):
                        probe.setUpClass()
                scratch = Path(probe.tmp)
                self.assertTrue(scratch.is_dir(), "setUpClass made no scratch folder")
                probe.doClassCleanups()
                self.assertFalse(scratch.exists(), f"{scratch.name} outlived the failed setUpClass")


if __name__ == "__main__":
    unittest.main()
