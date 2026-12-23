# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Exercise the HLE selftest's permission probes and summary on synthetic entries."""

import os
from pathlib import Path
import shutil
import subprocess
import unittest

from tools import scratch_dir


SOURCE = Path(__file__).resolve().parents[1] / "tests/native/hle_thread_selftest.c"

# Simulate a mount that accepts chmod but leaves both fixtures readable, even
# when the test runner itself is an ordinary user on a mode-enforcing volume.
SHIMS = r"""
#define _POSIX_C_SOURCE 200809L
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *scenario;
/* "drvfs" models a WSL Windows-drive mount: a mode set through a handle denies access only
 * while that handle is open, and closing it brings the old mode back. */
static int locked_fd = -1;
static mode_t locked_mode;
/* The probes change modes through a handle (fchmod), never by name. */
static int test_fchmod(int fd, mode_t mode) {
    if (!strcmp(scenario, "drvfs")) {
        if (!mode) {
            struct stat st;
            if (fstat(fd, &st) != 0) return -1;
            locked_mode = st.st_mode & 07777;
            locked_fd = fd;
        } else if (fd == locked_fd) {
            locked_fd = -1;
        }
        return fchmod(fd, mode);
    }
    /* "leak": the mode change is ineffective and the confirmation's restoration fails. */
    if (!strcmp(scenario, "leak") && (mode == 0700 || mode == 0600)) {
        errno = EIO;
        return -1;
    }
    return mode ? fchmod(fd, mode) : 0;
}
static int test_close(int fd) {
    if (fd == locked_fd) {
        locked_fd = -1;
        (void)fchmod(fd, locked_mode);
    }
    return close(fd);
}
static FILE *test_fopen(const char *path, const char *mode) {
    if (!strcmp(scenario, "io") && !strcmp(path, "overlay")) {
        errno = EIO;
        return NULL;
    }
    return fopen(path, mode);
}
static char *test_mkdtemp(char *name) {
    if (!strcmp(scenario, "setup") && strstr(name, "overlay.")) {
        errno = EIO;
        return NULL;
    }
    return mkdtemp(name);
}
#define fchmod test_fchmod
#define close test_close
#define fopen test_fopen
#define mkdtemp test_mkdtemp
"""

DRIVER = """
int main(int argc, char **argv) {
    if (argc != 2) return 2;
    scenario = argv[1];
    if (sdt_lock_fixture("slot", 1)) return 3;
    if (sdt_lock_fixture("overlay", 0)) return 4;
    if (!strcmp(scenario, "leak")) {
        for (int fd = 3; fd < 64; fd++)
            if (fcntl(fd, F_GETFD) != -1) return 5;   /* a handle the helpers left open */
    }
"""


@unittest.skipUnless(os.name == "posix", "POSIX mode-bit fixtures")
class PermissionProbes(unittest.TestCase):
    def test_named_skips_and_errors(self):
        cc = shutil.which("gcc") or shutil.which("cc") or shutil.which("clang")
        if not cc:
            self.skipTest("TOOLCHAIN_MISSING: requires a C compiler")
        source = SOURCE.read_text(encoding="utf-8")
        probes = source[source.index("static int s_checks;") : source.index("static void title_hle_write_cstr(")]
        start = source.rindex('    fprintf(stderr, "hle_thread_selftest: %d checks')
        summary = source[start : source.index("    free(g_mem_base);", start)]
        with scratch_dir.TemporaryDirectory() as tmp:
            root = Path(tmp)
            program = root / "probe"
            harness = SHIMS + probes + DRIVER + summary + "    return s_failures ? 1 : 0;\n}\n"
            subprocess.run(
                [cc, "-std=c11", "-x", "c", "-", "-o", str(program)],
                input=harness,
                text=True,
                cwd=root,
                check=True,
                timeout=30,
            )
            (root / "slot").mkdir()
            (root / "overlay").write_bytes(b"overlay")
            stale = root / "slot.nk-modeprobe"
            stale.mkdir()
            (stale / "marker").write_bytes(b"keep")
            entries = set(root.rglob("*"))
            for scenario, failure in (
                ("readable", None),
                ("drvfs", None),
                ("leak", "the independent mode probe could not be set up, read or removed"),
                ("setup", "the independent mode probe could not be set up"),
                ("io", "opening the unreadable overlay fails with EACCES or EPERM"),
            ):
                with self.subTest(scenario=scenario):
                    if scenario == "drvfs" and os.geteuid() == 0:
                        continue   # root reads a mode 0 entry, so the model cannot deny access
                    run = subprocess.run([str(program), scenario], cwd=root, capture_output=True, text=True, timeout=10)
                    self.assertEqual(run.returncode, int(failure is not None), run.stderr)
                    if scenario == "leak":   # a failed restoration is an error and leaves no handle open
                        self.assertIn("FAIL: " + failure, run.stderr)
                        continue
                    lines = run.stderr.splitlines()
                    skips = [line for line in lines if line.startswith("SKIP:")]
                    self.assertEqual(len(skips), 1 if failure else 2, lines)
                    self.assertIn("unreadable-directory save fixture", skips[0])
                    if failure:
                        self.assertIn("FAIL: " + failure, run.stderr)
                    else:
                        self.assertIn("the unreadable-overlay case", skips[1])
                    self.assertTrue(lines[-1].endswith(f", {len(skips)} skipped (#3619)"), lines)
                    self.assertEqual(set(root.rglob("*")), entries)
                    self.assertEqual((stale / "marker").read_bytes(), b"keep")
                    self.assertEqual((root / "overlay").read_bytes(), b"overlay")


if __name__ == "__main__":
    unittest.main()
