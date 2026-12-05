// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

#include "vfs_path.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failed = 0;

#define ASSERT_STR_EQ(actual, expected) \
    if (strcmp(actual, expected) != 0) { \
        fprintf(stderr, "FAIL L%d: got '%s', expected '%s'\n", __LINE__, actual, expected); \
        g_failed = 1; \
    }

#define ASSERT_INT_EQ(actual, expected) \
    if ((actual) != (expected)) { \
        fprintf(stderr, "FAIL L%d: got %d, expected %d\n", __LINE__, (int)(actual), (int)(expected)); \
        g_failed = 1; \
    }

#ifdef _WIN32
/* Test 22's tree under ROOT, innermost first. Every name is one the test creates; a
 * name it never created is simply absent, so each removal may fail harmlessly. */
static void remove_mkdir_fixture(const char *root) {
    static const char *const owned[] = {
        "PSP\\SAVEDATA\\UCUS98701DATA00", "PSP\\SAVEDATA", "PSP"
    };
    char path[700];
    snprintf(path, sizeof(path), "%s\\PSP\\SAVEDATA\\NOTADIR", root);
    DeleteFileA(path);
    for (size_t i = 0; i < sizeof(owned) / sizeof(owned[0]); ++i) {
        snprintf(path, sizeof(path), "%s\\%s", root, owned[i]);
        RemoveDirectoryA(path);
    }
    RemoveDirectoryA(root);
}
#endif

int main(void) {
    char out[512];
    int len;

    /* Test 1: Standard join root="fs", guest="ms0:/PSP/SAVEDATA" (sep='\\') */
    len = sr_vfs_host_dir_path("fs", "ms0:/PSP/SAVEDATA", out, sizeof(out), '\\');
    ASSERT_INT_EQ(len, 15);
    ASSERT_STR_EQ(out, "fs\\PSP\\SAVEDATA");

    /* Test 2: Standard join root="fs", guest="ms0:/PSP/SAVEDATA" (sep='/') */
    len = sr_vfs_host_dir_path("fs", "ms0:/PSP/SAVEDATA", out, sizeof(out), '/');
    ASSERT_INT_EQ(len, 15);
    ASSERT_STR_EQ(out, "fs/PSP/SAVEDATA");

    /* Test 3: Root with trailing slash root="fs/", guest="ms0:/PSP/SAVEDATA" */
    len = sr_vfs_host_dir_path("fs/", "ms0:/PSP/SAVEDATA", out, sizeof(out), '/');
    ASSERT_INT_EQ(len, 15);
    ASSERT_STR_EQ(out, "fs/PSP/SAVEDATA");

    /* Test 4: Root with trailing backslash root="fs\\", guest="ms0:\\PSP\\SAVEDATA" */
    len = sr_vfs_host_dir_path("fs\\", "ms0:\\PSP\\SAVEDATA", out, sizeof(out), '\\');
    ASSERT_INT_EQ(len, 15);
    ASSERT_STR_EQ(out, "fs\\PSP\\SAVEDATA");

    /* Test 5: Root without trailing slash, guest with root specifier only "ms0:/" */
    len = sr_vfs_host_dir_path("fs", "ms0:/", out, sizeof(out), '/');
    ASSERT_INT_EQ(len, 2);
    ASSERT_STR_EQ(out, "fs");

    /* Test 6: Guest without device prefix "PSP/SAVEDATA" */
    len = sr_vfs_host_dir_path("fs", "PSP/SAVEDATA", out, sizeof(out), '/');
    ASSERT_INT_EQ(len, 15);
    ASSERT_STR_EQ(out, "fs/PSP/SAVEDATA");

    /* Test 7: Rejection of traversal "ms0:/PSP/../SAVEDATA" */
    len = sr_vfs_host_dir_path("fs", "ms0:/PSP/../SAVEDATA", out, sizeof(out), '/');
    ASSERT_INT_EQ(len, 0);

    /* Test 8: Buffer size overflow limit (15 chars + NUL needs 16 bytes; buffer of 15 fails) */
    len = sr_vfs_host_dir_path("fs", "ms0:/PSP/SAVEDATA", out, 15, '/');
    ASSERT_INT_EQ(len, 0);

    /* --- ".." must reject a path *component*, not an arbitrary substring (#127 review) --- */

    /* Test 9: leading ".." component (after device/slash strip) is traversal -> reject */
    len = sr_vfs_host_dir_path("fs", "ms0:/../PSP", out, sizeof(out), '/');
    ASSERT_INT_EQ(len, 0);

    /* Test 10: trailing ".." component -> reject */
    len = sr_vfs_host_dir_path("fs", "ms0:/PSP/..", out, sizeof(out), '/');
    ASSERT_INT_EQ(len, 0);

    /* Test 11: ".." component reached via backslashes -> reject */
    len = sr_vfs_host_dir_path("fs", "ms0:\\PSP\\..\\X", out, sizeof(out), '\\');
    ASSERT_INT_EQ(len, 0);

    /* Test 12: ".." embedded in a filename is NOT traversal -> accept */
    len = sr_vfs_host_dir_path("fs", "ms0:/PSP/foo..bar", out, sizeof(out), '/');
    ASSERT_INT_EQ(len, 15);
    ASSERT_STR_EQ(out, "fs/PSP/foo..bar");

    /* Test 13: three dots is an ordinary component -> accept */
    len = sr_vfs_host_dir_path("fs", "ms0:/PSP/.../file", out, sizeof(out), '/');
    ASSERT_INT_EQ(len, 15);
    ASSERT_STR_EQ(out, "fs/PSP/.../file");

    /* Test 14: a dotfile ".hidden" is not traversal -> accept */
    len = sr_vfs_host_dir_path("fs", "ms0:/PSP/.hidden", out, sizeof(out), '/');
    ASSERT_INT_EQ(len, 14);
    ASSERT_STR_EQ(out, "fs/PSP/.hidden");

    /* Test 15: a filename that merely starts with ".." -> accept */
    len = sr_vfs_host_dir_path("fs", "ms0:/..bashrc", out, sizeof(out), '/');
    ASSERT_INT_EQ(len, 11);
    ASSERT_STR_EQ(out, "fs/..bashrc");

    /* Test 16: a root-only result must not inspect poisoned bytes beyond the
     * returned length. The canary also proves the helper respected max. */
    struct {
        char out[32];
        unsigned char canary[16];
    } poisoned;
    memset(&poisoned, 0xA5, sizeof(poisoned));
    poisoned.out[3] = '.';
    poisoned.out[4] = '.';
    poisoned.out[5] = '\\';
    len = sr_vfs_host_dir_path("fs", "ms0:/", poisoned.out,
                               sizeof(poisoned.out), '\\');
    ASSERT_INT_EQ(len, 2);
    ASSERT_STR_EQ(poisoned.out, "fs");
    ASSERT_INT_EQ((unsigned char)poisoned.out[3], (unsigned char)'.');
    ASSERT_INT_EQ((unsigned char)poisoned.out[4], (unsigned char)'.');
    for (size_t i = 0; i < sizeof(poisoned.canary); i++) {
        if (poisoned.canary[i] != 0xA5) {
            fprintf(stderr, "FAIL L%d: output overran canary at %zu\n", __LINE__, i);
            g_failed = 1;
            break;
        }
    }

    /* ---- hostile-path containment matrix (security lane) ----
     * Both host-path mappings must keep every guest-controlled string inside
     * the root: sr_vfs_host_dir_path (read-only enumeration) rejects ".."
     * components; sr_vfs_host_flat_path (writable storage) flattens each
     * input into exactly one filename and rejects the directory references
     * "", "." and "..". The checkers below re-derive the invariant from the
     * OUTPUT so a broken mapping fails the test, not just a changed fixture. */

    static const char *flat_contained[] = {
        "../..", "..\\..", "../../etc/passwd", "..\\..\\Windows\\System32\\evil.exe",
        "C:/Windows/System32/evil.exe", "C:\\Windows\\System32", "/etc/passwd",
        "\\etc\\passwd", "//server/share", "\\\\server\\share",
        "\\\\.\\PhysicalDrive0", "\\\\?\\C:\\foo",
        "ms0:/PSP/../x", "ms0:..", "ms0:.", "foo:bar", "foo bar",
        "a/b\\c:d e", "*", "?", "<", ">", "\"", "|", "~",
        "ms0:/PSP/SAVEDATA", "data/menu/text/x.to", "disc0:/PSP_GAME/USRDIR/x.dat",
        "\xd0\xbf\xd1\x83\xd1\x82\xd1\x8c/\xd1\x84\xd0\xb0\xd0\xb9\xd0\xbb",
        "foo.", "foo ", "CON", "NUL", "...", ".hidden", "..bashrc", "a..b",
        "012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789"
    };
    for (size_t i = 0; i < sizeof(flat_contained) / sizeof(flat_contained[0]); i++) {
        len = sr_vfs_host_flat_path("fs", flat_contained[i], out, sizeof(out));
        ASSERT_INT_EQ(len > 0, 1);
        if (len > 0) {
            if (len < 3 || (strncmp(out, "fs/", 3) != 0 && strncmp(out, "fs\\", 3) != 0)) {
                fprintf(stderr, "FAIL L%d: '%s' -> '%s' escapes the root\n",
                        __LINE__, flat_contained[i], out);
                g_failed = 1;
            }
            for (size_t pos = len >= 3 ? 3u : (size_t)len; pos < (size_t)len; pos++) {
                if (out[pos] == '/' || out[pos] == '\\' || out[pos] == ':') {
                    fprintf(stderr, "FAIL L%d: '%s' -> '%s' contains a path metacharacter\n",
                            __LINE__, flat_contained[i], out);
                    g_failed = 1;
                    break;
                }
            }
        }
    }

    /* The three directory-reference forms are rejected outright. */
    len = sr_vfs_host_flat_path("fs", "", out, sizeof(out));
    ASSERT_INT_EQ(len, 0);
    len = sr_vfs_host_flat_path("fs", ".", out, sizeof(out));
    ASSERT_INT_EQ(len, 0);
    len = sr_vfs_host_flat_path("fs", "..", out, sizeof(out));
    ASSERT_INT_EQ(len, 0);

    /* Exact mapping contract (byte-for-byte, same as hle.c's old inline loop). */
    len = sr_vfs_host_flat_path("fs", "ms0:/PSP/SAVEDATA", out, sizeof(out));
    ASSERT_INT_EQ(len, 20);
    ASSERT_STR_EQ(out, "fs/ms0__PSP_SAVEDATA");
    len = sr_vfs_host_flat_path("fs", "foo:bar", out, sizeof(out));
    ASSERT_INT_EQ(len, 10);
    ASSERT_STR_EQ(out, "fs/foo_bar");
    len = sr_vfs_host_flat_path("fs", "a b", out, sizeof(out));
    ASSERT_INT_EQ(len, 6);
    ASSERT_STR_EQ(out, "fs/a_b");
    len = sr_vfs_host_flat_path("fs", "C:/x", out, sizeof(out));
    ASSERT_INT_EQ(len, 7);
    ASSERT_STR_EQ(out, "fs/C__x");
    len = sr_vfs_host_flat_path("fs/", "x", out, sizeof(out));
    ASSERT_INT_EQ(len, 4);
    ASSERT_STR_EQ(out, "fs/x");
    len = sr_vfs_host_flat_path("fs", "a b", out, 5);
    ASSERT_INT_EQ(len, 0);

    /* sr_vfs_host_dir_path: hostile device/UNC/wildcard/Unicode inputs must
     * either be rejected ("..") or produce a result that stays under root. */
    static const char *dir_hostile[] = {
        "../..", "../../x", "C:/Windows", "C:\\Windows", "\\\\.\\PhysicalDrive0",
        "\\\\server\\share", "//etc/passwd", "C:", "ms0:C:/x", "ms0:foo:bar",
        "ms0:a*b", "ms0:a?b", "ms0:/PSP/../x", "ms0:/a/..", "ms0:..\\x", "ms0:.",
        "\xd0\xbf\xd1\x83\xd1\x82\xd1\x8c/\xd1\x84\xd0\xb0\xd0\xb9\xd0\xbb",
        "a\\b/c", "ms0:/", "ms0:"
    };
    for (size_t i = 0; i < sizeof(dir_hostile) / sizeof(dir_hostile[0]); i++) {
        len = sr_vfs_host_dir_path("fs", dir_hostile[i], out, sizeof(out), '\\');
        if (len == 0) continue;
        if (strcmp(out, "fs") != 0 && strncmp(out, "fs\\", 3) != 0) {
            fprintf(stderr, "FAIL L%d: '%s' -> '%s' escapes the root\n",
                    __LINE__, dir_hostile[i], out);
            g_failed = 1;
        }
        for (size_t pos = len >= 3 ? 3u : (size_t)len; pos < (size_t)len; ) {
            size_t start = pos;
            while (pos < (size_t)len && out[pos] != '\\') pos++;
            if (pos - start == 2u && out[start] == '.' && out[start + 1] == '.') {
                fprintf(stderr, "FAIL L%d: '%s' -> '%s' contains a '..' component\n",
                        __LINE__, dir_hostile[i], out);
                g_failed = 1;
                break;
            }
            if (pos < (size_t)len) pos++;
        }
    }

    /* Test 17: DOS reserved-device detector (F114-5 edge semantics). */
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("NUL", 3), 1);
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("CON", 3), 1);
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("PRN", 3), 1);
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("AUX", 3), 1);
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("COM1", 4), 1);
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("com5", 4), 1);
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("LPT9", 4), 1);
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("CONIN$", 6), 1);
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("conin$", 6), 1);
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("CONIN$.txt", 10), 1);
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("CONIN$ ", 7), 1);
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("CONOUT$", 7), 1);
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("conout$.bin", 11), 1);
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("CONOUT$  ", 9), 1);
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("nul.txt", 7), 1);   /* extension is stripped by Win32 */
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("CON.BIN", 7), 1);
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("NULL", 4), 0);      /* superset: ordinary name */
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("CONSOLE", 7), 0);
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("COMMON", 6), 0);
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("COM0", 4), 0);      /* never a reserved base */
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("LPT0", 4), 0);
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("NU", 2), 0);
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("DATA.BIN", 8), 0);

    /* Test 17b: trailing spaces before the extension are not part of the device base.
     * Positives fail on the pre-fix predicate: it cut the base at the first dot but did
     * not trim spaces, so "NUL " and "CON  " passed as ordinary names. Negatives are
     * over-refusal guards for the trim: they pass before and after the fix, and a trim
     * that reached past the real base would fail them. A component made only of spaces
     * and dots is an empty base, not a device. */
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("NUL ", 4), 1);
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("nul .txt", 8), 1);  /* space before the dot */
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("CON  ", 5), 1);
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("NULL ", 5), 0);     /* superset, trailing space */
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("COM10.", 6), 0);    /* superset, trailing dot */
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("COM0 ", 5), 0);     /* zero base, trailing space */
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name(" NUL", 4), 0);      /* leading space is kept */
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("   ", 3), 0);      /* spaces only: empty base */
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name(" . ", 3), 0);       /* spaces and dots only */
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("..", 2), 0);
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("", 0), 0);
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name(NULL, 3), 0);

    /* Test 17c: Win32 also reads COM and LPT followed by a superscript one, two or three
     * (U+00B9, U+00B2, U+00B3) as device names, as Microsoft's file-naming rules list. In
     * UTF-8 each superscript is two bytes, so the base is five bytes long; the pre-fix
     * detector only knew the four-byte ASCII forms and passed these as ordinary names.
     * Other superscripts and look-alike Latin-1 bytes stay ordinary names. */
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("COM\xC2\xB9", 5), 1);
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("com\xC2\xB2", 5), 1);
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("COM\xC2\xB3.txt", 9), 1);
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("LPT\xC2\xB9", 5), 1);
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("lpt\xC2\xB2 ", 6), 1);
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("LPT\xC2\xB3", 5), 1);
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("COM\xC2\xB4", 5), 0);       /* acute accent */
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("COM\xC2\xB0", 5), 0);       /* degree sign */
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("COM\xE2\x81\xB4", 6), 0);   /* superscript four */
    ASSERT_INT_EQ(sr_vfs_is_dos_device_name("AUX\xC2\xB9", 5), 0);
    ASSERT_INT_EQ(sr_vfs_is_safe_component("COM\xC2\xB9", 5), 0);
    len = sr_ms0_resolve("fs", "ms0:/PSP/LPT\xC2\xB2/x", out, sizeof(out), '/');
    ASSERT_INT_EQ(len, 0);
#ifdef _WIN32
    /* Test 17d: measured on this host. Every name that GetFullPathNameW maps into the
     * device namespace ("\\.\") on its own must be refused by the detector. */
    {
        static const wchar_t *const device_probe[] = {
            L"NUL", L"COM1", L"LPT1", L"COM\x00b9", L"COM\x00b2", L"COM\x00b3",
            L"LPT\x00b9", L"LPT\x00b2", L"LPT\x00b3"
        };
        for (size_t i = 0; i < sizeof(device_probe) / sizeof(device_probe[0]); i++) {
            wchar_t full[MAX_PATH];
            char utf8[64];
            DWORD n = GetFullPathNameW(device_probe[i], MAX_PATH, full, NULL);
            if (n == 0 || n >= MAX_PATH || wcsncmp(full, L"\\\\.\\", 4) != 0) continue;
            int un = WideCharToMultiByte(CP_UTF8, 0, device_probe[i], -1, utf8,
                                         (int)sizeof(utf8), NULL, NULL);
            ASSERT_INT_EQ(un > 1, 1);
            if (un > 1 && !sr_vfs_is_dos_device_name(utf8, (size_t)un - 1u)) {
                fprintf(stderr, "FAIL L%d: Win32 maps probe %u to a device; the detector passed it\n",
                        __LINE__, (unsigned)i);
                g_failed = 1;
            }
        }
    }
#endif

    /* Test 18:safe-component validator (savedata filenames). */
    ASSERT_INT_EQ(sr_vfs_is_safe_component("DATA.BIN", 8), 1);
    ASSERT_INT_EQ(sr_vfs_is_safe_component("PARAM.SFO", 9), 1);
    ASSERT_INT_EQ(sr_vfs_is_safe_component("UCUS98701", 9), 1);
    ASSERT_INT_EQ(sr_vfs_is_safe_component("0001", 4), 1);
    ASSERT_INT_EQ(sr_vfs_is_safe_component("file..bak", 9), 1);   /* embedded dots stay legal */
    ASSERT_INT_EQ(sr_vfs_is_safe_component("...", 3), 0);         /* trailing dot aliases */
    ASSERT_INT_EQ(sr_vfs_is_safe_component("..", 2), 0);
    ASSERT_INT_EQ(sr_vfs_is_safe_component(".", 1), 0);
    ASSERT_INT_EQ(sr_vfs_is_safe_component("", 0), 0);
    ASSERT_INT_EQ(sr_vfs_is_safe_component(NULL, 5), 0);
    ASSERT_INT_EQ(sr_vfs_is_safe_component("a/b", 3), 0);
    ASSERT_INT_EQ(sr_vfs_is_safe_component("a\\b", 3), 0);
    ASSERT_INT_EQ(sr_vfs_is_safe_component("a:b", 3), 0);         /* ADS stream syntax */
    ASSERT_INT_EQ(sr_vfs_is_safe_component("a*b", 3), 0);
    ASSERT_INT_EQ(sr_vfs_is_safe_component("a?b", 3), 0);
    ASSERT_INT_EQ(sr_vfs_is_safe_component("a<b", 3), 0);
    ASSERT_INT_EQ(sr_vfs_is_safe_component("a|b", 3), 0);
    ASSERT_INT_EQ(sr_vfs_is_safe_component("a\"b", 3), 0);
    ASSERT_INT_EQ(sr_vfs_is_safe_component("a\x01""b", 3), 0);    /* control byte */
    ASSERT_INT_EQ(sr_vfs_is_safe_component("trailing_dot.", 13), 0);
    ASSERT_INT_EQ(sr_vfs_is_safe_component("trailing_space ", 15), 0);
    ASSERT_INT_EQ(sr_vfs_is_safe_component("NUL", 3), 0);
    ASSERT_INT_EQ(sr_vfs_is_safe_component("CON", 3), 0);
    ASSERT_INT_EQ(sr_vfs_is_safe_component("NUL.txt", 7), 0);

    /* Test 19: dir_path rejection of ADS, devices, wildcards, control bytes. */
    len = sr_vfs_host_dir_path("fs", "ms0:/PSP/DATA.BIN:stream", out, sizeof(out), '/');
    ASSERT_INT_EQ(len, 0);
    len = sr_vfs_host_dir_path("fs", "ms0:/PSP/NUL", out, sizeof(out), '/');
    ASSERT_INT_EQ(len, 0);
    len = sr_vfs_host_dir_path("fs", "ms0:/PSP/com4/x.dat", out, sizeof(out), '/');
    ASSERT_INT_EQ(len, 0);
    len = sr_vfs_host_dir_path("fs", "ms0:/PSP/wildcard*name", out, sizeof(out), '/');
    ASSERT_INT_EQ(len, 0);
    len = sr_vfs_host_dir_path("fs", "ms0:/PSP/a<b", out, sizeof(out), '/');
    ASSERT_INT_EQ(len, 0);
    /* Test 19b: the ms0 resolve that sceIo* and savedata share (sr_ms0_resolve, the helper
     * host_path_alloc calls) refuses a trailing-space device-equivalent component and keeps
     * superset names ordinary. "NUL." is not listed: the pre-fix join already refused it.
     * Host-neutral: the join applies the same rule on every host. */
    len = sr_ms0_resolve("fs", "ms0:/PSP/NUL ", out, sizeof(out), '\\');
    ASSERT_INT_EQ(len, 0);
    len = sr_ms0_resolve("fs", "ms0:/PSP/nul .txt", out, sizeof(out), '\\');
    ASSERT_INT_EQ(len, 0);
    /* This case was "NULL " (a superset name with a trailing space); since #3423 Windows
     * refuses the trailing space alone (Test 19d), so the superset case here is "NULL.txt",
     * which resolves on every host. Test 17b pins the device rule on "NULL " directly. */
    len = sr_ms0_resolve("fs", "ms0:/PSP/NULL.txt", out, sizeof(out), '\\');
    ASSERT_INT_EQ(len > 0, 1);
    if (len > 0) {
        ASSERT_STR_EQ(out, "fs\\PSP\\NULL.txt");
    }
    /* Test 19c: once the device prefix is gone, any other ':' is ADS syntax inside a
     * component and is refused. sr_ms0_resolve strips "ms0:" itself; the pre-fix join then
     * stripped again up to the next ':', so "ms0:/PSP/SAVEDATA/DATA.BIN:stream" became
     * "<root>/stream", a root-level file the guest never named. */
    len = sr_ms0_resolve("memstick", "ms0:/PSP/SAVEDATA/DATA.BIN:stream", out, sizeof(out), '/');
    ASSERT_INT_EQ(len, 0);
    len = sr_ms0_resolve("r", "ms0:/PSP/X:Y", out, sizeof(out), '/');
    ASSERT_INT_EQ(len, 0);
    len = sr_ms0_resolve("r", "ms0:/X:Y", out, sizeof(out), '/');
    ASSERT_INT_EQ(len, 0);
    len = sr_ms0_resolve("r", "fatms0:/PSP/GAME/a:b/c", out, sizeof(out), '/');
    ASSERT_INT_EQ(len, 0);
    len = sr_vfs_host_dir_path("root", "dir/a:b", out, sizeof(out), '/');
    ASSERT_INT_EQ(len, 0);
    len = sr_vfs_host_join_rel("root", "X:Y", out, sizeof(out), '/');
    ASSERT_INT_EQ(len, 0);
    /* The device prefix itself (a ':' before the first separator) is still stripped. */
    len = sr_vfs_host_dir_path("root", "ms0:dir/x", out, sizeof(out), '/');
    ASSERT_INT_EQ(len > 0, 1);
    if (len > 0) {
        ASSERT_STR_EQ(out, "root/dir/x");
    }
    len = sr_ms0_resolve("r", "ms0:/PSP/SAVEDATA/DATA.BIN", out, sizeof(out), '/');
    ASSERT_INT_EQ(len > 0, 1);
    if (len > 0) {
        ASSERT_STR_EQ(out, "r/PSP/SAVEDATA/DATA.BIN");
    }

    /* Test 19d (#3423): a Memory Stick component ending in '.' or ' ' has two Windows host
     * forms ("\\?\...\X." keeps the tail, the classic form strips it to "X"), so sceIoMkdir
     * and sceIoRename made entries sceIoOpen, sceIoRemove and sceIoRmdir could not reach.
     * On Windows the resolve every sceIo* and savedata path shares refuses it, final or
     * not, as sr_vfs_is_safe_component does. A POSIX host stores such a name as itself on
     * every operation (the contained layer's host rule), so there it still resolves. */
    {
        static const char *const ms0_tail_refused[] = {
            "ms0:/PSP/SAVEDATA/X.", "ms0:/PSP/SAVEDATA/X ", "ms0:/PSP/SAVEDATA/X./DATA.BIN",
            "ms0:/PSP/SAVEDATA/X /DATA.BIN", "ms0:/PSP/SAVEDATA/DATA.BIN.", "ms0:/PSP/...",
            "ms0:/PSP/X. /Y", "ms0:\\PSP\\X.\\Y", "fatms0:/PSP/X.", "PSP/X ",
        };
        for (size_t i = 0; i < sizeof(ms0_tail_refused) / sizeof(ms0_tail_refused[0]); ++i) {
            len = sr_ms0_resolve("r", ms0_tail_refused[i], out, sizeof(out), '\\');
#ifdef _WIN32
            if (len != 0) {
                fprintf(stderr, "FAIL 19d: '%s' resolved on Windows\n", ms0_tail_refused[i]);
                g_failed = 1;
            }
#else
            if (len <= 0) {
                fprintf(stderr, "FAIL 19d: '%s' refused on a POSIX host\n", ms0_tail_refused[i]);
                g_failed = 1;
            }
#endif
        }
        static const char *const ms0_tail_kept[][2] = {
            {"ms0:/PSP/X.Y", "r/PSP/X.Y"},
            {"ms0:/PSP/.hidden", "r/PSP/.hidden"},
            {"ms0:/PSP/a..b", "r/PSP/a..b"},
            {"ms0:/PSP/a b", "r/PSP/a b"},
            {"ms0:/PSP/SAVEDATA/", "r/PSP/SAVEDATA"},
            {"ms0:/PSP/./X", "r/PSP/./X"},
        };
        for (size_t i = 0; i < sizeof(ms0_tail_kept) / sizeof(ms0_tail_kept[0]); ++i) {
            len = sr_ms0_resolve("r", ms0_tail_kept[i][0], out, sizeof(out), '/');
            if (len <= 0 || strcmp(out, ms0_tail_kept[i][1]) != 0) {
                fprintf(stderr, "FAIL 19d: '%s' -> %d '%s', expected '%s'\n",
                        ms0_tail_kept[i][0], len, len > 0 ? out : "",
                        ms0_tail_kept[i][1]);
                g_failed = 1;
            }
        }
        ASSERT_INT_EQ(sr_vfs_rel_has_aliasing_tail("X."), 1);
        ASSERT_INT_EQ(sr_vfs_rel_has_aliasing_tail("X "), 1);
        ASSERT_INT_EQ(sr_vfs_rel_has_aliasing_tail("X.Y"), 0);
        ASSERT_INT_EQ(sr_vfs_rel_has_aliasing_tail(".hidden"), 0);
        ASSERT_INT_EQ(sr_vfs_rel_has_aliasing_tail("a..b"), 0);
        ASSERT_INT_EQ(sr_vfs_rel_has_aliasing_tail("."), 0);
        ASSERT_INT_EQ(sr_vfs_rel_has_aliasing_tail(""), 0);
        /* The helper itself on every host: each component of a multi-component path, with
         * either separator, the components "." alone excepted and "..", ". " and " " kept as
         * tails. On a POSIX host the resolve cases above cannot pin these. */
        ASSERT_INT_EQ(sr_vfs_rel_has_aliasing_tail("PSP/SAVEDATA/X./DATA.BIN"), 1);
        ASSERT_INT_EQ(sr_vfs_rel_has_aliasing_tail("PSP/X /Y"), 1);
        ASSERT_INT_EQ(sr_vfs_rel_has_aliasing_tail("PSP\\X.\\Y"), 1);
        ASSERT_INT_EQ(sr_vfs_rel_has_aliasing_tail("PSP/a/b\\c/X ."), 1);
        ASSERT_INT_EQ(sr_vfs_rel_has_aliasing_tail("PSP//X."), 1);
        ASSERT_INT_EQ(sr_vfs_rel_has_aliasing_tail("PSP/../X"), 1);
        ASSERT_INT_EQ(sr_vfs_rel_has_aliasing_tail("PSP/. /X"), 1);
        ASSERT_INT_EQ(sr_vfs_rel_has_aliasing_tail("PSP/ /X"), 1);
        ASSERT_INT_EQ(sr_vfs_rel_has_aliasing_tail("PSP/./X"), 0);
        ASSERT_INT_EQ(sr_vfs_rel_has_aliasing_tail("PSP\\.\\X.Y"), 0);
        ASSERT_INT_EQ(sr_vfs_rel_has_aliasing_tail("PSP/SAVEDATA/"), 0);
        ASSERT_INT_EQ(sr_vfs_rel_has_aliasing_tail(NULL), 0);
    }

    /* Repeated separators must collapse rather than smuggle an UNC prefix. */
    len = sr_vfs_host_dir_path("fs", "ms0://PSP//SAVEDATA", out, sizeof(out), '\\');
    ASSERT_INT_EQ(len > 0, 1);
    if (len > 0) {
        ASSERT_STR_EQ(out, "fs\\PSP\\SAVEDATA");
        if (strstr(out, "\\\\") != NULL) {
            fprintf(stderr, "FAIL L%d: doubled separator survived: '%s'\n", __LINE__, out);
            g_failed = 1;
        }
    }

#ifdef _WIN32
    /* Test 20: Win32 handle-based containment primitives. Everything below
     * runs against source-owned temp trees; no private input is involved. */
    {
        char temp_dir[MAX_PATH];
        GetTempPathA(MAX_PATH, temp_dir);
        char test_root[512], test_sub[1024], sibling[512];
        snprintf(test_root, sizeof(test_root), "%snk_vfs_root_%lu", temp_dir,
                 (unsigned long)GetCurrentProcessId());
        snprintf(test_sub, sizeof(test_sub), "%s\\sub", test_root);
        snprintf(sibling, sizeof(sibling), "%snk_vfs_out_%lu", temp_dir,
                 (unsigned long)GetCurrentProcessId());
        CreateDirectoryA(test_root, NULL);
        CreateDirectoryA(test_sub, NULL);
        CreateDirectoryA(sibling, NULL);

        wchar_t canonical[MAX_PATH * 2];
        int canon_ok = sr_vfs_canonical_root(test_root, canonical, sizeof(canonical)/sizeof(wchar_t));
        ASSERT_INT_EQ(canon_ok, 1);
        if (canon_ok) {
            ASSERT_INT_EQ(sr_vfs_dir_is_contained(test_sub, canonical), 1);
            ASSERT_INT_EQ(sr_vfs_dir_is_contained(test_root, canonical), 1);
            /* The temp PARENT is outside the root. */
            ASSERT_INT_EQ(sr_vfs_dir_is_contained(temp_dir, canonical), 0);
            /* Component-boundary discipline: a sibling sharing the root's name
             * as a leading run ("rootX") must not prefix-match into containment. */
            char sib_prefix[600];
            snprintf(sib_prefix, sizeof(sib_prefix), "%sx", test_root);
            CreateDirectoryA(sib_prefix, NULL);
            ASSERT_INT_EQ(sr_vfs_dir_is_contained(sib_prefix, canonical), 0);
            RemoveDirectoryA(sib_prefix);
        }

        /* Test 21: junction escape. A junction inside the root pointing OUTSIDE
         * resolves to its target under an open handle and MUST be rejected.
         * This is the exact behavior old PR #114 demonstrated on unpatched
         * builds; here it is pinned as a permanent hostile fixture. */
        {
            char outside_file[600], junction[600], cmd[1400];
            FILE *f;
            DWORD attrs;
            snprintf(outside_file, sizeof(outside_file), "%s\\secret.txt", sibling);
            f = fopen(outside_file, "wb");
            if (!f) {
                fprintf(stderr, "FAIL L%d: cannot create outside fixture\n", __LINE__);
                g_failed = 1;
            } else {
                fputs("outside", f);
                fclose(f);
            }
            snprintf(junction, sizeof(junction), "%s\\link", test_root);
            snprintf(cmd, sizeof(cmd), "cmd /c mklink /J \"%s\" \"%s\"", junction, sibling);
            int made = system(cmd) == 0 &&
                       (GetFileAttributesA(junction) & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
            ASSERT_INT_EQ(made, 1);
            if (made) {
                /* Following the link lands outside: refuse. */
                ASSERT_INT_EQ(sr_vfs_dir_is_contained(junction, canonical), 0);
                /* A file THROUGH the link is refused too. */
                char through[800];
                snprintf(through, sizeof(through), "%s\\secret.txt", junction);
                HANDLE h;
                ASSERT_INT_EQ(sr_vfs_open_contained_utf8(through, GENERIC_READ, 0,
                                                         OPEN_EXISTING, canonical, &h), 0);
                /* Creating, truncating or opening for write THROUGH the link is
                 * refused before anything happens outside: the outside file keeps
                 * its bytes and no new outside file appears. */
                {
                    static const DWORD mutating[] = {CREATE_ALWAYS, TRUNCATE_EXISTING,
                                                     OPEN_ALWAYS, CREATE_NEW};
                    char fresh[800], fresh_outside[700];
                    snprintf(fresh, sizeof(fresh), "%s\\fresh.txt", junction);
                    snprintf(fresh_outside, sizeof(fresh_outside), "%s\\fresh.txt", sibling);
                    for (size_t m = 0; m < sizeof(mutating) / sizeof(mutating[0]); ++m) {
                        const char *target = mutating[m] == CREATE_NEW ? fresh : through;
                        ASSERT_INT_EQ(sr_vfs_open_contained_utf8(target, GENERIC_READ | GENERIC_WRITE, 0,
                                                                 mutating[m], canonical, &h), 0);
                        WIN32_FILE_ATTRIBUTE_DATA kept;
                        ASSERT_INT_EQ(GetFileAttributesExA(outside_file, GetFileExInfoStandard, &kept) &&
                                      kept.nFileSizeLow == 7u && kept.nFileSizeHigh == 0u, 1);
                        ASSERT_INT_EQ(GetFileAttributesA(fresh_outside) == INVALID_FILE_ATTRIBUTES, 1);
                        if (GetFileAttributesA(fresh_outside) != INVALID_FILE_ATTRIBUTES)
                            DeleteFileA(fresh_outside);
                    }
                    /* A normal file beside the link is created, written and truncated. */
                    char beside[700];
                    snprintf(beside, sizeof(beside), "%s\\beside.txt", test_root);
                    ASSERT_INT_EQ(sr_vfs_open_contained_utf8(beside, GENERIC_READ | GENERIC_WRITE, 0,
                                                             CREATE_NEW, canonical, &h), 1);
                    if (h) CloseHandle(h);
                    h = NULL;
                    ASSERT_INT_EQ(sr_vfs_open_contained_utf8(beside, GENERIC_READ | GENERIC_WRITE, 0,
                                                             CREATE_ALWAYS, canonical, &h), 1);
                    if (h) CloseHandle(h);
                    h = NULL;
                    ASSERT_INT_EQ(sr_vfs_open_contained_utf8(beside, GENERIC_READ | GENERIC_WRITE, 0,
                                                             TRUNCATE_EXISTING, canonical, &h), 1);
                    if (h) CloseHandle(h);
                    h = NULL;
                    DeleteFileA(beside);
                    /* The junction itself as the leaf (a folder link) is refused too. */
                    ASSERT_INT_EQ(sr_vfs_open_contained_utf8(junction, GENERIC_READ | GENERIC_WRITE, 0,
                                                             OPEN_ALWAYS, canonical, &h), 0);
                }
                /* mkdirs whose OWNED TAIL passes through a pre-planted link
                 * must fail closed AND must not create anything beyond it
                 * anywhere (F114-2). Plant the junction as the FIRST owned
                 * component so the walk hits it before creating anything. */
                char deep[900], deep_check[1100], psp_link[600];
                snprintf(psp_link, sizeof(psp_link), "%s\\PSP", test_root);
                snprintf(cmd, sizeof(cmd), "cmd /c mklink /J \"%s\" \"%s\"", psp_link, sibling);
                int made_psp = system(cmd) == 0 &&
                               (GetFileAttributesA(psp_link) & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
                ASSERT_INT_EQ(made_psp, 1);
                if (made_psp) {
                    snprintf(deep_check, sizeof(deep_check), "%s\\SAVEDATA", sibling);
                    ASSERT_INT_EQ(sr_vfs_mkdirs_contained("PSP\\SAVEDATA\\deep", canonical), 0);
                    attrs = GetFileAttributesA(deep_check);
                    ASSERT_INT_EQ(attrs == INVALID_FILE_ATTRIBUTES, 1);
                    snprintf(deep, sizeof(deep), "%s\\SAVEDATA", psp_link);
                    attrs = GetFileAttributesA(deep);
                    ASSERT_INT_EQ(attrs == INVALID_FILE_ATTRIBUTES, 1);
                    RemoveDirectoryA(psp_link);
                }
                /* Deleting the outside file BY NAME through the junction is
                 * refused; the target survives byte-for-byte (F114-1). */
                int was_dir = 0;
                ASSERT_INT_EQ(sr_vfs_delete_contained_leaf(through, canonical, &was_dir), 0);
                ASSERT_INT_EQ(was_dir, 0);
                f = fopen(outside_file, "rb");
                ASSERT_INT_EQ(f != NULL, 1);
                if (f) fclose(f);
                RemoveDirectoryA(junction);
            }

            /* Test 21b: a hard link inside the root to the outside file. Its final path
             * is the name inside the root, so only the link count gives it away: every
             * open that can change data is refused before anything is truncated, and the
             * outside file keeps its bytes. Reading through it still works. */
            {
                static const DWORD dispositions[] = {CREATE_ALWAYS, TRUNCATE_EXISTING,
                                                     OPEN_ALWAYS, OPEN_EXISTING};
                char hard[700];
                HANDLE h = NULL;
                snprintf(hard, sizeof(hard), "%s\\hard.txt", test_root);
                int linked = CreateHardLinkA(hard, outside_file, NULL) != 0;
                ASSERT_INT_EQ(linked, 1);
                if (linked) {
                    for (size_t m = 0; m < sizeof(dispositions) / sizeof(dispositions[0]); ++m) {
                        h = NULL;
                        ASSERT_INT_EQ(sr_vfs_open_contained_utf8(hard, GENERIC_READ | GENERIC_WRITE, 0,
                                                                 dispositions[m], canonical, &h), 0);
                        if (h) CloseHandle(h);
                        h = NULL;
                        ASSERT_INT_EQ(sr_vfs_open_contained_utf8(hard, FILE_APPEND_DATA, 0,
                                                                 dispositions[m], canonical, &h), 0);
                        if (h) CloseHandle(h);
                        WIN32_FILE_ATTRIBUTE_DATA kept;
                        ASSERT_INT_EQ(GetFileAttributesExA(outside_file, GetFileExInfoStandard, &kept) &&
                                      kept.nFileSizeLow == 7u && kept.nFileSizeHigh == 0u, 1);
                    }
                    h = NULL;
                    ASSERT_INT_EQ(sr_vfs_open_contained_utf8(hard, GENERIC_READ, 0, OPEN_EXISTING,
                                                             canonical, &h), 1);
                    if (h) CloseHandle(h);
                    DeleteFileA(hard);
                }
            }

            /* Test 22: ordered creation happy path -- every level created and
             * verified under a fresh root; nothing above the root appears. */
            {
                wchar_t canonical2[MAX_PATH * 2];
                char root2[512];
                snprintf(root2, sizeof(root2), "%snk_vfs_mkdir_%lu", temp_dir,
                         (unsigned long)GetCurrentProcessId());
                /* A recycled PID can find an earlier run's tree: start from nothing so
                 * the happy path proves every level was created, not merely present. */
                remove_mkdir_fixture(root2);
                ASSERT_INT_EQ(GetFileAttributesA(root2) == INVALID_FILE_ATTRIBUTES, 1);
                ASSERT_INT_EQ(sr_vfs_canonical_root(root2, canonical2,
                                                    sizeof(canonical2)/sizeof(wchar_t)), 1);
                char tree[900], above[700];
                snprintf(tree, sizeof(tree), "%s\\PSP\\SAVEDATA\\UCUS98701DATA00", root2);
                ASSERT_INT_EQ(sr_vfs_mkdirs_contained("PSP\\SAVEDATA\\UCUS98701DATA00",
                                                      canonical2), 1);
                ASSERT_INT_EQ(sr_vfs_dir_is_contained(tree, canonical2), 1);
                /* A ".." segment is an owned-tail escape: refused outright. */
                snprintf(above, sizeof(above), "%s\\..\\nk_vfs_escape_%lu", root2,
                         (unsigned long)GetCurrentProcessId());
                ASSERT_INT_EQ(sr_vfs_mkdirs_contained("..\\nk_vfs_escape_x", canonical2), 0);
                attrs = GetFileAttributesA(above);
                ASSERT_INT_EQ(attrs == INVALID_FILE_ATTRIBUTES, 1);
                /* A component with trailing-dot aliasing is refused outright. */
                char aliased[900];
                snprintf(aliased, sizeof(aliased), "%s\\bad.\\x", root2);
                ASSERT_INT_EQ(sr_vfs_mkdirs_contained("bad.\\x", canonical2), 0);
                attrs = GetFileAttributesA(aliased);
                ASSERT_INT_EQ(attrs == INVALID_FILE_ATTRIBUTES, 1);
                /* Reserved device component refused. */
                snprintf(aliased, sizeof(aliased), "%s\\NUL\\x", root2);
                ASSERT_INT_EQ(sr_vfs_mkdirs_contained("NUL\\x", canonical2), 0);
                /* A final component that already exists as a regular file is not a folder:
                 * refused, as the POSIX sr_cd_mkdirs refuses it. The pre-fix walk only
                 * checked containment, which a file passes, and reported success. */
                char as_file[900];
                snprintf(as_file, sizeof(as_file), "%s\\PSP\\SAVEDATA\\NOTADIR", root2);
                FILE *ff = fopen(as_file, "wb");
                ASSERT_INT_EQ(ff != NULL, 1);
                if (ff) fclose(ff);
                ASSERT_INT_EQ(sr_vfs_mkdirs_contained("PSP\\SAVEDATA\\NOTADIR", canonical2), 0);
                attrs = GetFileAttributesA(as_file);
                ASSERT_INT_EQ(attrs != INVALID_FILE_ATTRIBUTES &&
                              (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0, 1);
                DeleteFileA(as_file);
                remove_mkdir_fixture(root2);
                ASSERT_INT_EQ(GetFileAttributesA(root2) == INVALID_FILE_ATTRIBUTES, 1);
            }

            /* Test 23: delete-by-handle semantics inside the root. */
            {
                char inner[700];
                FILE *f2;
                snprintf(inner, sizeof(inner), "%s\\sub\\data.bin", test_root);
                f2 = fopen(inner, "wb");
                if (!f2) {
                    fprintf(stderr, "FAIL L%d: cannot create inner fixture\n", __LINE__);
                    g_failed = 1;
                } else {
                    fputs("data", f2);
                    fclose(f2);
                }
                int was_dir = -1;
                ASSERT_INT_EQ(sr_vfs_delete_contained_leaf(inner, canonical, &was_dir), 1);
                ASSERT_INT_EQ(was_dir, 0);
                ASSERT_INT_EQ(GetFileAttributesA(inner) == INVALID_FILE_ATTRIBUTES, 1);
                /* Directory entry: refused, left in place. */
                was_dir = -1;
                ASSERT_INT_EQ(sr_vfs_delete_contained_leaf(test_sub, canonical, &was_dir), 0);
                ASSERT_INT_EQ(was_dir, 1);
                ASSERT_INT_EQ(GetFileAttributesA(test_sub) != INVALID_FILE_ATTRIBUTES, 1);
                /* Outside leaf: refused, survives. */
                char out_leaf[700];
                snprintf(out_leaf, sizeof(out_leaf), "%s\\z.txt", sibling);
                f2 = fopen(out_leaf, "wb");
                if (f2) fclose(f2);
                was_dir = -1;
                ASSERT_INT_EQ(sr_vfs_delete_contained_leaf(out_leaf, canonical, &was_dir), 0);
                ASSERT_INT_EQ(GetFileAttributesA(out_leaf) != INVALID_FILE_ATTRIBUTES, 1);
                /* A file another handle still holds (shared for delete, as the guest's own
                 * open file or an indexer holds it) loses its name as soon as the delete
                 * returns, so the same name can be created again at once. The pre-fix
                 * build never compiled the POSIX-semantics disposition, and the legacy
                 * one leaves the name delete-pending until the last handle closes: the
                 * create then fails with ERROR_ACCESS_DENIED. */
                char held[700];
                snprintf(held, sizeof(held), "%s\\held.bin", test_root);
                f2 = fopen(held, "wb");
                ASSERT_INT_EQ(f2 != NULL, 1);
                if (f2) {
                    fputs("held", f2);
                    fclose(f2);
                }
                HANDLE holder = CreateFileA(held, GENERIC_READ,
                                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                            NULL, OPEN_EXISTING, 0, NULL);
                ASSERT_INT_EQ(holder != INVALID_HANDLE_VALUE, 1);
                was_dir = -1;
                ASSERT_INT_EQ(sr_vfs_delete_contained_leaf(held, canonical, &was_dir), 1);
                ASSERT_INT_EQ(was_dir, 0);
                HANDLE again = CreateFileA(held, GENERIC_WRITE, 0, NULL, CREATE_NEW, 0, NULL);
                ASSERT_INT_EQ(again != INVALID_HANDLE_VALUE, 1);
                if (again != INVALID_HANDLE_VALUE) CloseHandle(again);
                if (holder != INVALID_HANDLE_VALUE) CloseHandle(holder);
                DeleteFileA(held);
            }
        }

        /* The outside fixtures stay in the sibling until here (secret.txt from Test 21,
         * z.txt from Test 23, fresh.txt only if a refused create leaked one); remove them
         * first so the sibling itself can go. */
        {
            static const char *const outside_leaves[] = {"secret.txt", "z.txt", "fresh.txt"};
            char leaf_path[700];
            for (size_t i = 0; i < sizeof(outside_leaves) / sizeof(outside_leaves[0]); ++i) {
                snprintf(leaf_path, sizeof(leaf_path), "%s\\%s", sibling, outside_leaves[i]);
                DeleteFileA(leaf_path);
            }
        }
        RemoveDirectoryA(test_sub);
        RemoveDirectoryA(test_root);
        RemoveDirectoryA(sibling);
        ASSERT_INT_EQ(GetFileAttributesA(test_root) == INVALID_FILE_ATTRIBUTES, 1);
        ASSERT_INT_EQ(GetFileAttributesA(sibling) == INVALID_FILE_ATTRIBUTES, 1);
    }
#endif

    if (g_failed) {
        fprintf(stderr, "vfs_selftest: FAILED\n");
        return 1;
    }

    printf("vfs selftest: OK\n");
    return 0;
}
