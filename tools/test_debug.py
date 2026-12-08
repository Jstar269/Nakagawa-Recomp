#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Behavioral checks for runtime debug watchpoints."""

import os
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parent.parent
RT = ROOT / "src" / "rt"
CC = shutil.which("gcc") or shutil.which("cc") or shutil.which("clang")


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
class TestDebugC(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        assert CC is not None
        cls.tmp = Path(tempfile.mkdtemp(prefix="debugwatch_"))
        cls.exe = cls.tmp / "debug_selftest.exe"
        result = subprocess.run(
            # debug.c depends on the derived watchpoints.json parser;
            # the harness compiles the real implementation.
            [CC, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
             f"-I{RT}", "-o", os.fspath(cls.exe),
             os.fspath(ROOT / "tests" / "native" / "debug_selftest.c"), os.fspath(RT / "debug.c"),
             os.fspath(RT / "watchpoints_file.c")],
            capture_output=True, text=True,
        )
        if result.returncode != 0:
            raise AssertionError("debug selftest did not compile:\n" + result.stderr)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def test_value_watch_matches_dynamic_address(self):
        result = subprocess.run(
            [os.fspath(self.exe)], cwd=self.tmp, capture_output=True, text=True,
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("debug value watch selftest: OK", result.stdout)
        self.assertEqual(result.stderr.count("MEM_VALUE_WATCH[PANEL_X0]"), 1)
        self.assertIn("addr=0x0a123404 val=0x440b4000 pc=0x00001234", result.stderr)
        self.assertEqual(result.stderr.count("MEM_WATCH_CONTEXT pc="), 1)
        self.assertIn("pc=0x00001234 hit=1 last_yield_pc=0x00005678", result.stderr)
        self.assertIn("r17=0x09abcdef", result.stderr)
        self.assertIn("f22=0x440b4000", result.stderr)
        # SR_STORE_CONTEXT_LIMIT=2 with three matching stores: exactly two snapshots,
        # each with its memory words.
        self.assertEqual(result.stderr.count("STORE_CONTEXT pc="), 2)
        for hit in (1, 2):
            self.assertIn(
                f"pc=0x00005678 hit={hit} addr=0x09000000 width=4 val=0x43110000",
                result.stderr,
            )
        self.assertNotIn("pc=0x00005678 hit=3", result.stderr)
        self.assertEqual(
            result.stderr.count(
                "STORE_CONTEXT_MEM r16+0x00000024 base=0x08000024 "
                "w0=0x00000001 w1=0x00000005 w2=0x00000002"
            ),
            2,
        )

    def test_each_setter_keeps_its_store_armed_bit(self):
        """#3978: a generated store takes the inline path while the armed word is zero, so
        every watch setter keeps its instrument's bit equal to its state."""
        env = {k: v for k, v in os.environ.items() if not k.startswith("SR_")}
        result = subprocess.run(
            [os.fspath(self.exe), "armed"], cwd=self.tmp, capture_output=True, text=True,
            env=env, timeout=60,
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("store armed selftest: OK", result.stdout)

    def test_redirected_diagnostics_arrive_whole_without_a_flush(self):
        """#1296: the Windows C runtime wrote a redirected unbuffered stderr one byte per
        system call, on the thread that printed. The selftest points stderr at a pipe and
        requires three printed lines to arrive complete without an explicit flush; on
        Windows the pipe keeps write boundaries and at most one write per call passes."""
        result = subprocess.run(
            [os.fspath(self.exe), "streams"], cwd=self.tmp, capture_output=True, text=True,
            timeout=60,
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("debug streams selftest: OK", result.stdout)

    def test_abort_keeps_buffered_diagnostics(self):
        """A buffered diagnostic stream still delivers what it holds when abort() ends the
        process (assert() ends it the same way)."""
        result = subprocess.run(
            [os.fspath(self.exe), "streams-abort"], cwd=self.tmp, capture_output=True,
            text=True, timeout=60,
        )
        self.assertNotEqual(result.returncode, 0, "abort() must still end the process")
        self.assertIn("DEBUG_STREAMS_ABORT_MARKER", result.stderr)


# The five store-instrument states sr_store_plain once read one by one, and the bit of
# g_sr_store_armed (debug.h, #3978) each now keeps.
STORE_ARMED_BITS = {
    "g_sr_store_context_pc": "SR_STORE_ARMED_CONTEXT",
    "g_sr_last_writer_enabled": "SR_STORE_ARMED_LAST_WRITER",
    "g_sr_mem_watch_count": "SR_STORE_ARMED_MEM_WATCH",
    "g_sr_heap_watch": "SR_STORE_ARMED_HEAP_WATCH",
    "g_sr_watch_enabled": "SR_STORE_ARMED_SR_WATCH",
}
_STATE = "|".join(STORE_ARMED_BITS)
# An assignment inside a function body: indented, not a declaration.
_ASSIGN = re.compile(rf"^\s+(?:\+\+|--)?({_STATE})\s*(?:=(?!=)|\+\+|--|[-+|&^]=)")
_DEFINE = re.compile(rf"^\s*(?:static\s+)?(?:volatile\s+)?(?:int|uint32_t)\s+({_STATE})\b")
_ARMED_DEFINE = re.compile(r"^\s*atomic_uint_least32_t\s+g_sr_store_armed\s*;")


def _store_armed_sources():
    tracked = subprocess.run(
        ["git", "ls-files", "--", "src", "tests", "tools"], cwd=ROOT, capture_output=True,
        text=True, check=True,
    ).stdout.split()
    for rel in tracked:
        if rel.startswith("src/rt/h264_ffmpeg_sub/") or Path(rel).suffix not in (
            ".c", ".h", ".cpp", ".py"
        ):
            continue
        text = (ROOT / rel).read_text(encoding="utf-8", errors="replace")
        if "g_sr_" in text:
            yield rel, text.splitlines()


class StoreArmedWordTests(unittest.TestCase):
    """The inline store path reads only g_sr_store_armed, so a state change that does not
    note its bit leaves an armed watch missing every generated store."""

    def test_every_state_change_notes_its_bit(self):
        missing = []
        for rel, lines in _store_armed_sources():
            if rel == "tools/test_debug.py":
                continue
            for i, line in enumerate(lines):
                m = _ASSIGN.match(line)
                if not m:
                    continue
                note = f"sr_store_armed_note({STORE_ARMED_BITS[m.group(1)]},"
                if not any(note in after for after in lines[i + 1:i + 3]):
                    missing.append(f"{rel}:{i + 1}: {line.strip()}")
        self.assertEqual(missing, [], "state changes without their sr_store_armed_note")

    def test_the_lint_sees_a_change_without_its_note(self):
        self.assertIsNotNone(_ASSIGN.match("    g_sr_heap_watch = 1;"))
        self.assertIsNotNone(_ASSIGN.match("        g_sr_mem_watch_count++;"))
        self.assertIsNone(_ASSIGN.match("int g_sr_heap_watch = 0;"))
        self.assertIsNone(_ASSIGN.match("    if (g_sr_heap_watch == 1) return;"))

    def test_the_word_is_defined_wherever_its_instruments_are(self):
        """Each stub set that stands in for debug.c defines the word beside the watch count,
        so every program that links the store accessors resolves it. A harness that links
        flight_recorder.c without them (tools/test_trace_window_probe.py) defines the word
        alone."""
        mismatched = []
        for rel, lines in _store_armed_sources():
            counts = sum(
                1 for line in lines
                if (m := _DEFINE.match(line)) and m.group(1) == "g_sr_mem_watch_count"
            )
            armed = sum(1 for line in lines if _ARMED_DEFINE.match(line))
            if armed != counts and not (counts == 0 and armed == 1):
                mismatched.append(f"{rel}: {counts} watch-count, {armed} armed-word definitions")
        self.assertEqual(mismatched, [])


if __name__ == "__main__":
    unittest.main()
