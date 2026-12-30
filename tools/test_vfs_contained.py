# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Executable evidence for the host-neutral contained-delete seam.

tests/native/vfs_contained_selftest.c builds synthetic hostile fixtures in a
temporary directory and asserts the containment contract against whichever
backend this host selects. This harness compiles and runs it three ways:

1. the host's real backend (Windows verified-handle, or POSIX
   descriptor-relative);
2. the same source with SR_CD_FORCE_UNSUPPORTED_BACKEND, proving the
   fail-closed backend refuses every entry point and destroys nothing;
3. under a strict-ISO feature profile, proving the seam still reaches a real
   backend rather than silently degrading (the #error is what makes a
   degradation impossible to miss).

No retail or game input is involved and nothing outside the process's own
temporary directory is touched.
"""

import os
from pathlib import Path
import shutil
import subprocess
import sys
import unittest

# `python -m unittest tools.test_vfs_contained` runs from the repository root,
# where tools/ is not on sys.path yet.
sys.path.insert(0, str(Path(__file__).resolve().parent))
import hle_sources  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
SELFTEST_C = ROOT / "tests" / "native" / "vfs_contained_selftest.c"
SEAM_H = ROOT / "src" / "rt" / "vfs_contained.h"
CC = shutil.which("gcc") or shutil.which("cc") or shutil.which("clang")
RT = str(ROOT / "src" / "rt")

# -std=c11 is strict ISO; on glibc that hides the POSIX.1-2008 declarations the
# seam needs, so a POSIX build states its feature profile. Windows needs none.
POSIX_PROFILE = [] if os.name == "nt" else ["-D_POSIX_C_SOURCE=200809L"]


def _compile(tmpdir, name, extra_flags=(), std="c11"):
    exe = os.path.join(tmpdir, name + (".exe" if os.name == "nt" else ""))
    cmd = [CC, "-std=" + std, "-O1", "-Wall", "-Wextra", "-Werror", "-I", RT]
    cmd += list(extra_flags)
    cmd += ["-o", exe, str(SELFTEST_C)]
    build = subprocess.run(cmd, capture_output=True, text=True)
    if build.returncode != 0:
        raise AssertionError(
            "vfs_contained_selftest.c did not compile ({}):\n{}".format(
                " ".join(extra_flags) or "default", build.stderr[-4000:]))
    return exe


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
class TestContainedDeleteSelftest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        import tempfile
        cls.tmp = tempfile.mkdtemp(prefix="vfscd_")

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def _run(self, exe):
        run = subprocess.run([exe], capture_output=True, text=True)
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        self.assertIn("vfs_contained selftest: OK", run.stdout)
        return run.stdout

    def test_hostile_fixtures_pass_on_this_host_backend(self):
        exe = _compile(self.tmp, "vfscd_native", list(POSIX_PROFILE) + ["-DSR_CD_TEST_HOOKS"])
        out = self._run(exe)
        self.assertIn("contained=1",
                      "this host must select a real containment backend:\n" + out)
        # A run that quietly skipped every hostile case would look like a pass.
        # Report what actually executed so a skipped matrix stays visible.
        if "backend=windows-verified-handle" in out:
            expected_checks = 256  # +6: invalid UTF-8 leaf refusal (Windows only); +10: device-name grammar;
            # +7: a writable mode clears a lone READONLY attribute (Windows only)
        elif "backend=posix-descriptor-relative" in out:
            # +10 device-name grammar; +4 root-level open; +21 open-existence modes (#1380);
            # includes the Linux guest path and file-operation matrix; +48: every write mode
            # through a leaf symlink, a folder symlink and a hard link to an outside file;
            # +14: sceIoChstat models the FAT read-only attribute (POSIX only)
            # +63: names that differ only in letter case, and folder renames (#5623)
            # +50: twelve sets of names, so that the host's own order cannot agree by chance
            expected_checks = 536
        else:
            self.fail("selftest did not identify a supported containment backend:\n" + out)
        self.assertIn(f": {expected_checks} checks, 0 skipped hostile case(s)", out)
        sys.stderr.write("\n[vfs_contained] " + out.strip().replace("\n", "\n[vfs_contained] ") + "\n")

    def test_unsupported_host_refuses_every_entry_point(self):
        exe = _compile(self.tmp, "vfscd_unsup",
                       list(POSIX_PROFILE) + ["-DSR_CD_FORCE_UNSUPPORTED_BACKEND"])
        out = self._run(exe)
        self.assertIn("backend=unsupported", out)
        self.assertIn("contained=0", out)

    @unittest.skipIf(os.name == "nt", "FAT adapter exercises the POSIX test filesystem")
    def test_3ds_fat_backend_containment(self):
        exe = _compile(self.tmp, "vfscd_3ds", POSIX_PROFILE + ["-DSR_CD_TEST_FAT"])
        out = self._run(exe)
        self.assertIn("backend=3ds-fat-sdmc contained=1", out)
        self.assertIn("FAT operations checked", out)

    @unittest.skipIf(os.name == "nt", "FAT adapter exercises the POSIX test filesystem")
    def test_3ds_fresh_card_answers_free_space_and_paths(self):
        # hle_io.c and hle_host.c's own text, built over the FAT backend: on a card with no
        # Memory Stick folder yet, the free-space count and a Memory Stick path make the
        # folder first, as the PC does, instead of answering a host I/O error.
        free_space = hle_sources.function_text("static int io_memstick_card_free(uint64_t *free_clusters) {")
        dir_path = hle_sources.function_text("static char *host_dir_path_alloc(const char *guest) {")
        file_path = hle_sources.function_text("char *host_path_alloc(const char *guest) {")
        source = Path(self.tmp) / "fresh_card.c"
        source.write_text(r'''
#define SR_CD_TEST_FAT 1
#include "vfs_contained.h"
#include <dirent.h>
#include <stdint.h>
#include <stdlib.h>
#define SR_HOST_PATH_SEP '/'
/* The PC's folder creation must not be what makes the folder here. */
__attribute__((unused)) static int sr_ensure_directory_utf8(const char *path) { (void)path; return 0; }
static uint32_t io_memstick_card_clusters(void) { return 1000u; }
/* The walk needs the folder to exist, as io_virtual_ms_walk's opendir does; it counts 7 used. */
static int io_virtual_ms_walk(const char *dir, uint64_t *clusters) {
    DIR *d = opendir(dir);
    if (!d) return 0;
    closedir(d);
    *clusters += 7u;
    return 1;
}
''' + dir_path + "\n" + free_space + "\n" + file_path + r'''
int main(int argc, char **argv) {
    if (argc != 3) return 2;
    if (setenv("SR_MEMSTICK", argv[1], 1) != 0) return 2;
    if (!strcmp(argv[2], "free")) {
        uint64_t free_clusters = 0;
        if (!io_memstick_card_free(&free_clusters) || free_clusters != 993u) {
            printf("FRESH_CARD_FREE_FAILED %llu\n", (unsigned long long)free_clusters);
            return 1;
        }
    } else {
        char *path = host_path_alloc("PSP/SAVEDATA");
        if (!path) { puts("FRESH_CARD_PATH_FAILED"); return 1; }
        free(path);
    }
    puts("FRESH_CARD_OK");
    return 0;
}
''', encoding="utf-8", newline="\n")
        exe = Path(self.tmp) / "fresh_card"
        build = subprocess.run(
            [CC, "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror", "-I", RT, *POSIX_PROFILE,
             "-o", str(exe), str(source)], capture_output=True, text=True)
        self.assertEqual(build.returncode, 0, build.stderr[-4000:])
        card = Path(self.tmp) / "card"
        for name in ("free", "path"):
            stick = card / name / "3ds" / "nakagawa-lite" / "TEST01234" / "ms0"
            self.assertFalse(stick.exists())
            run = subprocess.run([str(exe), str(stick), name], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("FRESH_CARD_OK", run.stdout)
            self.assertTrue(stick.is_dir())
        blocked = card / "blocked"
        blocked.write_bytes(b"")
        run = subprocess.run([str(exe), str(blocked / "ms0"), "free"], capture_output=True, text=True)
        self.assertEqual(run.returncode, 1, run.stdout + run.stderr)
        self.assertIn("FRESH_CARD_FREE_FAILED", run.stdout)
        self.assertIn("could not be read to compute the card's used space", run.stderr)

    @unittest.skipIf(os.name == "nt", "drive-colon fixture uses a POSIX host directory")
    def test_3ds_platform_limits_sd_output_to_its_own_directory(self):
        # The SDK builds the same source for ARM. Here two directory names stand
        # in for the mounted devoptabs, so the file operations run on a real FS.
        import tempfile
        with tempfile.TemporaryDirectory(dir=self.tmp) as tmp:
            root = Path(tmp)
            (root / "sdmc:").mkdir()
            (root / "romfs:").mkdir()
            (root / "romfs:/sample").write_bytes(b"rom")
            (root / "sdmc:/outside").write_bytes(b"keep")
            source = root / "platform.c"
            source.write_text(r'''
#include "nk_platform.h"
#include <errno.h>
#include <string.h>

int main(void) {
    char logs[128];
    if (!nk_platform_get_path(NK_PATH_LOGS, logs, sizeof(logs)) ||
        strcmp(logs, "sdmc:/3ds/nakagawa-lite/logs") != 0 ||
        !nk_platform_dir_exists(logs)) return 1;
    if (!nk_platform_file_exists("romfs:/sample") ||
        nk_platform_get_file_size("romfs:/sample") != 3) return 2;
    if (nk_remove_utf8("sdmc:/3ds/nakagawa-lite/../../outside") == 0 ||
        nk_remove_utf8("sdmc:/outside") == 0 ||
        nk_remove_utf8("romfs:/sample") == 0) return 3;
    if (nk_platform_mkdir_p_private("sdmc:/private") || errno != ENOTSUP ||
        nk_platform_fopen_private("sdmc:/private.txt", "wb") || errno != ENOTSUP) return 4;
    const char *from = "sdmc:/3ds/nakagawa-lite/logs/one.txt";
    const char *to = "sdmc:/3ds/nakagawa-lite/logs/two.txt";
    FILE *f = fopen(from, "wb");
    if (!f || fclose(f) != 0 || nk_rename_utf8(from, to) != 0 || nk_remove_utf8(to) != 0)
        return 5;
    /* The debug commands' log asks for its folder. Failing before: the program did not link. */
    if (!nk_platform_mkdir_p("sdmc:/3ds/nakagawa-lite/one/two") ||
        !nk_platform_mkdir_p("sdmc:/3ds/nakagawa-lite/one/two") ||
        nk_platform_mkdir_p("sdmc:/3ds/nakagawa-lite/../three") || nk_platform_mkdir_p("logs"))
        return 6;
    return 0;
}
''', encoding="utf-8")
            exe = root / "platform"
            subprocess.run([CC, "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                            "-I", str(ROOT / "src/core"), str(source),
                            str(ROOT / "src/core/nk_platform_n3ds.c"), "-o", str(exe)],
                           check=True)
            subprocess.run([str(exe)], cwd=root, check=True)
            self.assertEqual((root / "sdmc:/outside").read_bytes(), b"keep")
            self.assertEqual((root / "romfs:/sample").read_bytes(), b"rom")
            self.assertTrue((root / "sdmc:/3ds/nakagawa-lite/one/two").is_dir())
            self.assertFalse((root / "logs").exists())

    def test_strict_iso_build_still_reaches_a_real_backend(self):
        """A feature-profile mistake must not silently demote containment.

        Two halves of the documented contract, both checked here:

        - Included FIRST (as savedata.c includes it), the seam selects its own
          POSIX.1-2008 feature profile, so even a strict -std=c11 build gets the
          descriptor-relative backend.
        - Included LATE, after a system header has already fixed the profile,
          the seam cannot recover -- and stops the build with its #error instead
          of quietly falling back to pathname deletion. Loud, never quiet."""
        exe = _compile(self.tmp, "vfscd_strict", std="c11")
        out = self._run(exe)
        self.assertIn("contained=1", out,
                      "a strict-ISO build must still reach a real backend")
        if os.name != "nt":
            self.assertIn("backend=posix-descriptor-relative", out)

        late = os.path.join(self.tmp, "late_include.c")
        with open(late, "w", encoding="utf-8", newline="\n") as handle:
            handle.write('#include <stdio.h>\n'
                         '#include "vfs_contained.h"\n'
                         'int main(void) { return sr_cd_backend_is_contained() ? 0 : 1; }\n')
        bare = subprocess.run([CC, "-std=c11", "-I", RT, "-fsyntax-only", late],
                              capture_output=True, text=True)
        if os.name == "nt":
            # Windows selects its backend from _WIN32 alone, so include order
            # cannot demote it and there is nothing for the #error to catch.
            self.assertEqual(bare.returncode, 0, bare.stderr[-2000:])
            return
        self.assertNotEqual(bare.returncode, 0,
                            "a POSIX build that includes the seam too late must FAIL, not degrade")
        self.assertIn("no contained-delete backend", bare.stderr)

    def test_savedata_includes_the_seam_before_any_system_header(self):
        """The include-order contract above is only honoured if savedata.c
        actually follows it, so pin that too."""
        text = (ROOT / "src" / "rt" / "savedata.c").read_text(encoding="utf-8")
        seam = text.index('#include "vfs_contained.h"')
        for other in ('#include "recomp.h"', "#include <dirent.h>", "#include <stdio.h>",
                      "#include <sys/stat.h>"):
            self.assertLess(seam, text.index(other),
                            "vfs_contained.h must be included before " + other)


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
class TestSeamPortability(unittest.TestCase):
    """The seam must stay buildable for hosts this machine cannot execute.

    macOS and the BSDs are not available here, so their execution is NOT
    claimed. What is checked is the property that would break portability
    silently: the POSIX backend must depend only on POSIX.1-2008 primitives,
    never on a Linux-only one."""

    LINUX_ONLY = ("openat2", "RENAME_NOREPLACE", "statx", "AT_EMPTY_PATH",
                  "O_PATH", "SYS_openat2", "__NR_", "memfd_create")

    def test_posix_backend_uses_no_linux_only_primitive(self):
        text = SEAM_H.read_text(encoding="utf-8")
        for name in self.LINUX_ONLY:
            self.assertNotIn(name, text,
                             f"the POSIX backend must not depend on the Linux-only {name!r}; "
                             "a Linux-specific route may only ever be an optional enhancement")

    def test_posix_backend_uses_only_posix_2008_primitives(self):
        """Every primitive the backend calls is POSIX.1-2008, so macOS and the
        BSDs compile the same code path even though they are not executed here."""
        text = SEAM_H.read_text(encoding="utf-8")
        posix_2008 = ("openat", "fdopendir", "unlinkat", "fstatat", "AT_REMOVEDIR",
                      "AT_SYMLINK_NOFOLLOW", "O_DIRECTORY", "O_NOFOLLOW")
        for name in posix_2008:
            self.assertIn(name, text, f"{name} is expected in the POSIX backend")
        self.assertIn("_POSIX_C_SOURCE 200809L", text,
                      "the required feature profile must be stated in the header itself")
        self.assertIn("defined(O_DIRECTORY)", text,
                      "backend selection must be a capability probe, not a platform guess")

    def test_windows_chstat_preserves_missing_path_errors(self):
        # #5622. Check the verified open even on hosts without Windows.
        seam = SEAM_H.read_text(encoding="utf-8")
        chstat = seam.split("sr_cd_chstat(", 1)[1].split("\n}", 1)[0]
        self.assertIn("sr_vfs_open_verified_wide(", chstat)
        self.assertIn("ERROR_FILE_NOT_FOUND", chstat)
        self.assertIn("ERROR_PATH_NOT_FOUND", chstat)
        self.assertIn("SR_CD_NOT_FOUND", chstat)

    def test_linux_guest_file_io_uses_the_containment_seam(self):
        hle = hle_sources.text()
        self.assertIn("ms0_fopen_guest_utf8(path, mode, existence, &open_status)", hle)
        self.assertIn("sr_cd_rename_leaf(&root, old_rel, slash ? slash + 1 : new_rel)", hle)
        self.assertIn("sr_cd_mkdir_leaf(&root, rel)", hle)
        self.assertIn("sr_cd_delete_file_ex(&root, rel, 1)", hle)
        self.assertIn("return sr_cd_psp_error(status);", hle)


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
class TestIsoVfsContained(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        import tempfile
        import sys
        sys.path.insert(0, str(ROOT / "tools"))
        from test_vfs_c import create_synthetic_vfs_iso
        cls.tmp = tempfile.mkdtemp(prefix="isocont_")
        cls.iso = Path(cls.tmp) / "contained.iso"
        create_synthetic_vfs_iso(cls.iso)

        cls.c_src = Path(cls.tmp) / "iso_containment_test.c"
        cls.c_src.write_text(r"""#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "iso.h"

#if defined(_WIN32) || defined(_WIN64)
#include <windows.h>
#endif

static void set_env_iso(const char *val) {
#if defined(_WIN32) || defined(_WIN64)
    char buf[1024];
    snprintf(buf, sizeof(buf), "PSP_ISO=%s", val ? val : "");
    _putenv(buf);
    SetEnvironmentVariableA("PSP_ISO", val ? val : "");
#else
    if (val && val[0]) setenv("PSP_ISO", val, 1);
    else unsetenv("PSP_ISO");
#endif
}

int main(int argc, char **argv) {
    if (argc < 2) return 1;
    set_env_iso(argv[1]);
    if (iso_init() != 0) return 1;

    uint32_t lba = 0, sz = 0;
    IsoDirEntry de;

    /* Valid lookups work: these are the files the traversals below reach
     * if '..' is resolved, so each refusal comes from the '..' rule. */
    if (iso_lookup("disc0:/PSP_GAME/SYSDIR/EBOOT.BIN", &lba, &sz) != 0) return 1;
    if (iso_lookup("disc0:/PSP_GAME/PARAM.SFO", &lba, &sz) != 0) return 1;
    if (iso_lookup("disc0:\\PSP_GAME\\SYSDIR\\EBOOT.BIN", &lba, &sz) != 0) return 1;

    /* Containment tests: all parent traversals must be refused */
    const char *bad_lookups[] = {
        "disc0:/..",
        "disc0:/../",
        "disc0:/../etc/passwd",
        "disc0:/PSP_GAME/..",
        "disc0:/PSP_GAME/../",
        "disc0:/PSP_GAME/../PSP_GAME/SYSDIR/EBOOT.BIN",
        "disc0:/PSP_GAME/SYSDIR/../../EBOOT.BIN",
        "disc0:/PSP_GAME/USRDIR/../../..",
        "disc0:\\..\\EBOOT.BIN",
        "disc0:/PSP_GAME\\..\\SYSDIR\\EBOOT.BIN",
        /* These name existing files if '..' is honoured. */
        "disc0:/PSP_GAME/USRDIR/../SYSDIR/EBOOT.BIN",
        "disc0:/PSP_GAME/SYSDIR/../PARAM.SFO",
        "disc0:/PSP_GAME\\USRDIR\\..\\SYSDIR\\EBOOT.BIN",
        "disc0:\\PSP_GAME\\SYSDIR\\..\\PARAM.SFO",
        NULL
    };
    for (int i = 0; bad_lookups[i]; i++) {
        if (iso_lookup(bad_lookups[i], &lba, &sz) == 0) {
            fprintf(stderr, "FAIL: containment breached on lookup: %s\n", bad_lookups[i]);
            return 2;
        }
    }

    const char *bad_lists[] = {
        "disc0:/..",
        "disc0:/../",
        "disc0:/PSP_GAME/..",
        "disc0:/PSP_GAME/../../",
        "disc0:\\..",
        NULL
    };
    for (int i = 0; bad_lists[i]; i++) {
        if (iso_list(bad_lists[i], 0, &de) != -1) {
            fprintf(stderr, "FAIL: containment breached on list: %s\n", bad_lists[i]);
            return 3;
        }
    }

    printf("iso containment: OK\n");
    return 0;
}
""", encoding="utf-8")

        cls.exe = os.path.join(cls.tmp, "iso_containment_test.exe")
        cmd = [
            CC, "-std=c11", "-O0", "-Wall", "-Wextra", "-Werror",
            f"-I{RT}", "-o", cls.exe, str(cls.c_src), str(ROOT / "src" / "rt" / "iso_public.c"),
            str(ROOT / "src" / "rt" / "iso_dir_walk.c"), str(ROOT / "src" / "rt" / "iso_mods.c"),
            str(ROOT / "src" / "core" / "nk_shared_helpers.c"), str(ROOT / "src" / "rt" / "perf.c")
        ]
        result = subprocess.run(cmd, capture_output=True, text=True)
        if result.returncode != 0:
            raise AssertionError("iso_containment_test did not compile:\n" + result.stderr)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def test_iso_vfs_containment_enforced(self):
        run = subprocess.run([self.exe, str(self.iso)], capture_output=True, text=True)
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        self.assertIn("iso containment: OK", run.stdout)


if __name__ == "__main__":
    unittest.main()
