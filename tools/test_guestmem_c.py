#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Behavioral + wiring coverage for the guest-memory bounds contract (issue #15).

Layer 1 (behavioral): compile and run ``tests/native/guestmem_selftest.c`` — real
assertions, including an overflow differential fuzz over the full 32-bit range —
against the helpers in ``src/rt/recomp.h``.

Layer 2 (wiring/consistency): source checks that the span helpers delegate to the
overflow-safe ``sr_inrange_n`` (never naive ``addr + size`` arithmetic) and that
the arena bound the selftest references matches the header, so the two cannot
silently drift.
"""

import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
RT = ROOT / "src" / "rt"
SELFTEST_C = ROOT / "tests" / "native" / "guestmem_selftest.c"
RECOMP_H = (RT / "recomp.h").read_text(encoding="utf-8")
CC = shutil.which("gcc") or shutil.which("cc") or shutil.which("clang")


def _body(src: str, name: str) -> str:
    """Return the brace-matched body of the first definition of `name`."""
    match = re.search(rf"\b{name}\s*\([^)]*\)\s*\{{", src)
    if not match:
        raise AssertionError(f"{name} not found in recomp.h")
    start = match.end() - 1
    depth = 0
    for pos in range(start, len(src)):
        if src[pos] == "{":
            depth += 1
        elif src[pos] == "}":
            depth -= 1
            if depth == 0:
                return src[start:pos + 1]
    raise AssertionError(f"{name} has no closing brace")


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
class TestGuestmemSelftestC(unittest.TestCase):
    compile_flags: tuple[str, ...] = ()

    @classmethod
    def setUpClass(cls):
        assert CC is not None
        cls.tmp = tempfile.mkdtemp(prefix="guestmemc_")
        cls.exe = os.path.join(cls.tmp, "guestmem_selftest.exe")
        result = subprocess.run(
            [CC, "-std=c11", "-O0", "-Wall", "-Wextra", "-Werror",
             *cls.compile_flags, f"-I{RT}", "-o", cls.exe, str(SELFTEST_C)],
            capture_output=True, text=True,
        )
        if result.returncode != 0:
            raise AssertionError("guestmem_selftest.c did not compile:\n" + result.stderr)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def test_behavioral_assertions_pass(self):
        result = subprocess.run([self.exe], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("guestmem selftest: OK", result.stdout)


class TestCompactGuestmemSelftestC(TestGuestmemSelftestC):
    compile_flags = ("-DSR_LITE_COMPACT_MEMORY",)

    def test_invalid_direct_read_stops(self):
        result = subprocess.run([self.exe, "--invalid-direct-read"], capture_output=True, text=True)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("LITE_GUEST_ADDRESS_OUT_OF_RANGE addr=0x0a000000", result.stderr)


class TestCompactFlatImageGuestmemSelftestC(TestGuestmemSelftestC):
    compile_flags = ("-DSR_LITE_COMPACT_MEMORY", "-DSR_LITE_FLAT_IMAGE_BYTES=0x15000")


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
class TestCompactGuestmemRuntimeC(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        directory = tempfile.TemporaryDirectory(prefix="compact_guestmem_")
        cls.addClassCleanup(directory.cleanup)
        root = Path(directory.name)
        cls.exe = root / "compact_guestmem.exe"
        source = root / "compact_guestmem.c"
        source.write_text(r"""
#include "recomp.h"

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    if (!strcmp(argv[1], "reset")) {
        /* Before init, even an aligned launcher arena of the right flat size is refused. */
        uint8_t *flat = malloc(0x0c000000u);
        if (!flat) return 2;
        if (sr_mem_adopt_arena(flat, 0x0c000000u) ||
            sr_mem_adopt_arena(flat, SR_GUEST_ARENA_SIZE)) {
            fputs("compact runtime adopted a flat arena\n", stderr);
            return 1;
        }
        free(flat);
        sr_mem_init();
        if (!sr_guest_fill(0x08000000u, 0xa1u, 0x02000000u) ||
            !sr_guest_fill(0x04000000u, 0xb2u, 0x00200000u) ||
            !sr_guest_fill(0x00010000u, 0xc3u, 0x00004000u)) return 1;
        for (size_t i = 0; i < 0x02204000u; i++) {
            uint8_t expected = i < 0x02000000u ? 0xa1u : i < 0x02200000u ? 0xb2u : 0xc3u;
            if (g_mem[i] != expected) return 1;
        }
        sr_mem_reset();
        for (size_t i = 0; i < 0x02204000u; i++) {
            if (g_mem[i]) {
                fprintf(stderr, "nonzero backing byte after reset at %zu\n", i);
                return 1;
            }
        }
        puts("all three memory windows cleared");
        return 0;
    }
    sr_mem_init();
    if (!strcmp(argv[1], "load")) return sr_r8(0x0a000000u);
    if (!strcmp(argv[1], "store")) {
        sr_w32(0x00013ffeu, 0x3456789au);
        return 0;
    }
    return 2;
}
""", encoding="utf-8")
        assert CC is not None
        result = subprocess.run(
            # MinGW emits PE .refptr sections for unused runtime services. Eliminate
            # those callers before emitting the object that the final linker sees.
            # recomp.c resets the exec-span registry that guest_interp.c keeps.
            [CC, "-O2", *(["-flto"] if sys.platform == "win32" else []),
             "-DSR_LITE_COMPACT_MEMORY", "-ffunction-sections", "-fdata-sections",
             "-Wl,-dead_strip" if sys.platform == "darwin" else "-Wl,--gc-sections",
             f"-I{RT}", f"-I{ROOT / 'src' / 'core'}", str(source), str(RT / "recomp.c"),
             str(RT / "guest_interp.c"), str(RT / "cpu_lle.c"), str(RT / "domain_mode.c"),
             str(RT / "harness_stubs.c"), str(RT / "flight_recorder.c"),
             "-lm", "-o", str(cls.exe)],
            capture_output=True, text=True,
        )
        if result.returncode:
            raise AssertionError("compact runtime fixture did not compile:\n" + result.stderr)

    def test_reset_and_arena_adoption(self):
        result = subprocess.run([self.exe, "reset"], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("all three memory windows cleared", result.stdout)

    def test_invalid_scalar_load_and_store_stop(self):
        for operation, address in (("load", "0x0a000000"), ("store", "0x00013ffe")):
            with self.subTest(operation=operation):
                result = subprocess.run([self.exe, operation], capture_output=True, text=True)
                self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                self.assertIn(f"LITE_GUEST_ADDRESS_OUT_OF_RANGE {operation} addr={address}", result.stderr)


class TestSpanHelperWiring(unittest.TestCase):
    def test_span_helpers_delegate_to_overflow_safe_check(self):
        for name in ("sr_guest_span_readable_at", "sr_guest_span_writable_at"):
            body = _body(RECOMP_H, name)
            self.assertIn("sr_inrange_n", body,
                          f"{name} must delegate to the overflow-safe sr_inrange_n")
            self.assertNotRegex(body, r"addr\s*\+\s*size",
                                f"{name} must not use naive addr+size arithmetic")

    def test_span_predicates_tag_the_refused_caller(self):
        # #1049: call sites keep the short names, and the boundary report names
        # the function that asked for the span.
        for name in ("sr_guest_span_readable", "sr_guest_span_writable",
                     "sr_guest_span_readable_current"):
            self.assertRegex(
                RECOMP_H,
                rf"#define {name}\(addr, size\) \\\s*{name}_at\(\(addr\), \(size\), __func__\)",
            )
        report = _body(RECOMP_H, "sr_guest_span_report_vram_mirror_boundary")
        self.assertIn("(caller: %s)", report)

    def test_mirror_copy_helpers_split_at_the_measured_runs(self):
        # #1049: one host pointer covers one aligned 64-byte block of the
        # 0x04200000 view and one aligned 32-byte block of the 0x04600000 view.
        self.assertIn("#define SR_VRAM_MIRROR_XOR_RUN    0x40u", RECOMP_H)
        self.assertIn("#define SR_VRAM_MIRROR_ROTATE_RUN 0x20u", RECOMP_H)
        for name in ("sr_guest_copy_in", "sr_guest_copy_out", "sr_guest_fill"):
            body = _body(RECOMP_H, name)
            self.assertIn("sr_inrange_n", body)
            self.assertIn("sr_guest_host_run", body)
        memmove = _body(RECOMP_H, "sr_guest_memmove")
        self.assertIn("sr_guest_copy_in(staged, src, size)", memmove)
        self.assertIn("sr_guest_copy_out(dst, staged, size)", memmove)

    def test_checked_arith_helpers_exist(self):
        self.assertIn("sr_size_add_ok", RECOMP_H)
        self.assertIn("sr_size_mul_ok", RECOMP_H)

    def test_prefix_helper_is_present_and_overflow_safe(self):
        body = _body(RECOMP_H, "sr_guest_span_prefix")
        self.assertIn("SR_PHYS(addr)", body)
        self.assertIn("SR_GUEST_RAM_END - phys", body)
        self.assertNotRegex(body, r"addr\s*\+\s*size")
        self.assertIn("sr_guest_span_prefix(ARENA_END - 16u, 17u)", SELFTEST_C.read_text(encoding="utf-8"))

    def test_rect_helpers_use_checked_geometry_and_complete_spans(self):
        geometry = _body(RECOMP_H, "sr_guest_rect_geometry")
        self.assertIn("sr_size_mul_ok", geometry)
        self.assertIn("sr_size_add_ok", geometry)
        self.assertNotRegex(geometry, r"base\s*\+\s*first_offset")
        readable = _body(RECOMP_H, "sr_guest_rect_readable")
        writable = _body(RECOMP_H, "sr_guest_rect_writable")
        self.assertIn("sr_guest_rect_geometry", readable)
        self.assertIn("sr_guest_span_readable(span.first, span.total_bytes)", readable)
        self.assertIn("sr_guest_rect_geometry", writable)
        self.assertIn("sr_guest_span_writable(span.first, span.total_bytes)", writable)

    @unittest.skipUnless(CC, "TOOLCHAIN_MISSING: needs a C compiler")
    def test_arena_bound_matches_selftest_reference(self):
        # #6278 and #6282. The ordinary partition still has a 64 MiB backing.
        for mib, end in ((32, 0x0C000000), (64, 0x0C000000), (76, 0x0CC00000)):
            with self.subTest(mib=mib), tempfile.TemporaryDirectory() as tmp:
                exe = Path(tmp) / "span.exe"
                subprocess.run([CC, f"-DSR_GAME_RAM_MIB={mib}", f"-I{RT}", f"-I{ROOT / 'src/core'}",
                                "-o", exe, "-xc", "-"], input=f"""
#include "recomp.h"
#include "nk_platform.h"
int main(void) {{
    return NK_GUEST_MEMORY_ARENA_SIZE({mib}) != {end} || SR_GUEST_ARENA_SIZE != {end} ||
           !sr_inrange_n({end} - 4, 4) || sr_inrange_n({end} - 3, 4);
}}
""", text=True, check=True)
                subprocess.run([exe], check=True)


if __name__ == "__main__":
    unittest.main()
