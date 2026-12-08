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


# The five store-instrument states sr_store_plain once read one by one (#3978): each one's C
# type, the bit of g_sr_store_armed (debug.h) it keeps, the header that owns it and its
# setter. Each state is read by a name that is not an lvalue, so no write through that name
# compiles. Its storage (the name plus STORAGE) is named only by its definitions, by its
# owning header's declaration and read name, and by its setter, which notes the bit.
STORE_STATES = {
    "g_sr_store_context_pc": (
        "uint32_t", "SR_STORE_ARMED_CONTEXT", "src/rt/debug.h", "sr_set_store_context_pc"),
    "g_sr_last_writer_enabled": (
        "int", "SR_STORE_ARMED_LAST_WRITER", "src/rt/debug.h", "sr_set_last_writer_enabled"),
    "g_sr_mem_watch_count": (
        "int", "SR_STORE_ARMED_MEM_WATCH", "src/rt/debug.h", "sr_set_mem_watch_count"),
    "g_sr_heap_watch": ("int", "SR_STORE_ARMED_HEAP_WATCH", "src/rt/recomp.h", "sr_set_heap_watch"),
    "g_sr_watch_enabled": (
        "int", "SR_STORE_ARMED_SR_WATCH", "src/rt/flight_recorder.h", "sr_set_watch_enabled"),
}
STORAGE = "_storage"
_NOTE_DEFINITION = "static inline void sr_store_armed_note(uint32_t bit, int armed) {"
_ARMED_DEFINE = re.compile(r"^\s*atomic_uint_least32_t\s+g_sr_store_armed\s*;")


def _setter_block(name):
    ctype, bit, _, setter = STORE_STATES[name]
    return [
        f"static inline void {setter}({ctype} value) {{",
        f"    {name}{STORAGE} = value;",
        f"    sr_store_armed_note({bit}, value != 0);",
        "}",
    ]


def store_state_findings(rel, lines):
    """Each line of one source that names a state's storage, or that redefines a state's read
    name, other than the shapes STORE_STATES allows; in src/, also each call of
    sr_store_armed_note outside a setter. A missing or altered setter is a finding too."""
    findings = []
    allowed = set()
    stripped = [line.rstrip() for line in lines]
    for name, (ctype, _, owner, setter) in STORE_STATES.items():
        if rel != owner:
            continue
        block = _setter_block(name)
        starts = [i for i in range(len(stripped)) if stripped[i:i + len(block)] == block]
        if len(starts) != 1:
            findings.append(f"{rel}: {len(starts)} copies of the setter {setter}, want 1")
            continue
        allowed.update((starts[0] + 1, starts[0] + 2))
        storage = name + STORAGE
        shapes = (re.compile(rf"extern {ctype} {storage};(?:\s*/\*[^*]*\*/)?"),
                  re.compile(rf"#define {name} \(\({ctype}\){storage}\)"))
        for shape in shapes:
            matches = [i for i, line in enumerate(stripped) if shape.fullmatch(line)]
            if len(matches) != 1:
                findings.append(f"{rel}: {len(matches)} lines of the form {shape.pattern}")
            allowed.update(matches)
    for name, (ctype, _, owner, _) in STORE_STATES.items():
        storage = re.compile(rf"\b{name}{STORAGE}\b")
        definition = re.compile(rf"\s*{ctype}\s+{name}{STORAGE}(?:\s*=\s*0[uU]?)?\s*;\s*")
        rename = re.compile(rf"\s*#\s*(?:define|undef)\s+{name}\b.*")
        for i, line in enumerate(stripped):
            if i in allowed:
                continue
            if storage.search(line) and not definition.fullmatch(line):
                findings.append(f"{rel}:{i + 1}: names {name}{STORAGE}: {line.strip()}")
            elif rename.fullmatch(line):
                findings.append(f"{rel}:{i + 1}: redefines {name}: {line.strip()}")
    if rel.startswith("src/"):
        for i, line in enumerate(stripped):
            if ("sr_store_armed_note(" in line and i not in allowed
                    and not (rel == "src/rt/debug.h" and line == _NOTE_DEFINITION)):
                findings.append(f"{rel}:{i + 1}: notes a bit outside a setter: {line.strip()}")
    return findings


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
        if "g_sr_" in text or "sr_store_armed_note" in text:
            yield rel, text.splitlines()


# Every way a C source can write a variable: each is a finding when it names a storage, and
# fails to compile when it names the read name. {N} is the name, {T} its type.
WRITE_FORMS = {
    "plain assignment": ["{N} = 1;"],
    "compound assignment": ["{N} |= 1;"],
    "postfix increment": ["{N}++;"],
    "prefix decrement": ["--{N};"],
    "address taken": ["{T} *p = &{N};", "*p = 1;"],
    "address passed out": ["probe_sink(&{N});"],
    "write through a macro": ["#define PROBE_ARM_{K}() {N} = 1", "PROBE_ARM_{K}();"],
    "guarded on one line": ["if (x) {N} = 1;"],
    "else branch on one line": ["if (!x) (void)0; else {N} = 1;"],
    "second operand of a comma": ["x = 0, {N} = 1;"],
}


def _form_lines(form, name, ctype, key):
    return [line.replace("{N}", name).replace("{T}", ctype).replace("{K}", str(key))
            for line in WRITE_FORMS[form]]


class StoreArmedWordTests(unittest.TestCase):
    """The inline store path reads only g_sr_store_armed, so a state written without noting
    its bit leaves an armed watch missing every generated store."""

    def test_each_state_is_written_only_by_its_setter(self):
        findings = []
        for rel, lines in _store_armed_sources():
            findings.extend(store_state_findings(rel, lines))
        self.assertEqual(findings, [], "store instrument states outside their setters")

    def test_the_lint_flags_every_write_form_on_a_storage(self):
        for key, name in enumerate(STORE_STATES):
            for form in WRITE_FORMS:
                with self.subTest(state=name, form=form):
                    lines = ["void probe(int x) {"]
                    lines += ["    " + line for line in _form_lines(form, name + STORAGE, STORE_STATES[name][0], key)]
                    lines.append("}")
                    self.assertNotEqual(store_state_findings("src/rt/probe.c", lines), [])
                    self.assertNotEqual(store_state_findings("tests/native/probe.c", lines), [])

    def test_the_lint_flags_a_setter_that_notes_another_bit_or_a_stray_note(self):
        debug_h = (ROOT / "src/rt/debug.h").read_text(encoding="utf-8").splitlines()
        self.assertEqual(store_state_findings("src/rt/debug.h", debug_h), [])
        swapped = [line.replace("(SR_STORE_ARMED_CONTEXT, value", "(SR_STORE_ARMED_MEM_WATCH, value")
                   for line in debug_h]
        self.assertNotEqual(swapped, debug_h)
        self.assertNotEqual(store_state_findings("src/rt/debug.h", swapped), [])
        stray = ["void f(void) {", "    sr_store_armed_note(SR_STORE_ARMED_HEAP_WATCH, 0);", "}"]
        self.assertNotEqual(store_state_findings("src/rt/recomp.c", stray), [])
        redefined = ["#undef g_sr_heap_watch", "extern int g_sr_heap_watch;"]
        self.assertNotEqual(store_state_findings("src/rt/recomp.c", redefined), [])
        for name, (ctype, *_) in STORE_STATES.items():
            for good in (f"{ctype} {name}{STORAGE} = 0;", f"{ctype} {name}{STORAGE};",
                         f"    if ({name} != 0) return;"):
                self.assertEqual(store_state_findings("tests/native/probe.c", [good]), [], good)
            armed_at_start = f"{ctype} {name}{STORAGE} = 1;"
            self.assertNotEqual(store_state_findings("tests/native/probe.c", [armed_at_start]), [])

    @unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
    def test_no_write_through_a_read_name_compiles(self):
        assert CC is not None
        header = ['#include "recomp.h"', "void probe_sink(void *p);"]
        reads = header + ["int probe_reads(void);", "int probe_reads(void) {",
                          "    int sum = 0;"]
        for name, (_, _, _, setter) in STORE_STATES.items():
            reads.append(f"    sum += (int)({name} != 0);")
            reads.append(f"    {setter}(0);")
        reads += ["    return sum;", "}"]
        writes = list(header)
        expected = {}
        for key, (name, form) in enumerate(
                (name, form) for name in STORE_STATES for form in WRITE_FORMS):
            writes += [f"void probe_{key}(int x);", f"void probe_{key}(int x) {{", "    (void)x;"]
            first = len(writes) + 1
            writes += ["    " + line for line in _form_lines(form, name, STORE_STATES[name][0], key)]
            expected[(name, form)] = set(range(first, len(writes) + 1))
            writes.append("}")
        with tempfile.TemporaryDirectory(prefix="store_state_writes_") as tmp:
            results = {}
            for label, source in (("reads", reads), ("writes", writes)):
                path = Path(tmp) / f"{label}.c"
                path.write_text("\n".join(source) + "\n", encoding="utf-8")
                results[label] = subprocess.run(
                    [CC, "-std=c11", "-fsyntax-only", "-fmax-errors=0",
                     "-DSR_FLIGHT_RECORDER_LINKED", f"-I{RT}", os.fspath(path)],
                    capture_output=True, text=True, timeout=120,
                )
        error_lines = {int(m.group(1)) for m in
                       re.finditer(r"writes\.c:(\d+):\d+: error:", results["writes"].stderr)}
        compiled = [f"{name}: {form}" for (name, form), lines in expected.items()
                    if not lines & error_lines]
        self.assertEqual(compiled, [], "writes through a state's read name that compiled")
        self.assertEqual(results["reads"].returncode, 0, results["reads"].stderr)

    def test_the_word_is_defined_wherever_its_instruments_are(self):
        """Each stub set that stands in for debug.c defines the word beside the watch count,
        so every program that links the store accessors resolves it. A harness that links
        flight_recorder.c without them (tools/test_trace_window_probe.py) defines the word
        alone."""
        count = re.compile(r"^\s*int\s+g_sr_mem_watch_count" + STORAGE + r"\b")
        mismatched = []
        for rel, lines in _store_armed_sources():
            counts = sum(1 for line in lines if count.match(line))
            armed = sum(1 for line in lines if _ARMED_DEFINE.match(line))
            if armed != counts and not (counts == 0 and armed == 1):
                mismatched.append(f"{rel}: {counts} watch-count, {armed} armed-word definitions")
        self.assertEqual(mismatched, [])


if __name__ == "__main__":
    unittest.main()
