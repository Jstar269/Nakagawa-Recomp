# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Code a game installs at run time: captures, and their translation (#1933).

A run stopped by a call into code no translation covers writes a capture of the RAM around the
target (``SR_CODE_CAPTURE``). These tests pin what the build makes of one, on synthetic captures:

* the file format round-trips, and a malformed capture is refused by name;
* captures that overlap and agree make one image; captures whose bytes differ stay apart;
* an image converts to an ELF type 0xFFA8 overlay at its own address;
* only a title with a known slot or a call into a gap can prove extra entries;
* the translation's identity is the words it translated: data beside the code does not change
  it, a different code word does, so a capture whose bytes differ is never bound;
* ``codegen.py --code-capture`` emits and registers the descriptor, and refuses a bad capture.

The end-to-end proof that the runtime writes the capture and binds the translation only over the
same bytes is the native ``code-capture-selftest``.
"""

from __future__ import annotations

import contextlib
import io
import shutil
import subprocess
import struct
import sys
import tempfile
import unittest
from pathlib import Path
from typing import BinaryIO
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import analyze as analyzer
import code_capture
import codegen
from analyze import Elf, analyze, exec_ranges, in_ranges
from test_codegen_runtime_modules import TEXT_VADDR, _elf, _text

LOAD = 0x09C1B000
TARGET = LOAD + 0x780
LEAF = TARGET + 0x20
DATA = TARGET + 0x100            # a prologue-shaped word the game keeps beside its code
WINDOW = 0x1000
CALLER_PC, RA = 0x08804010, 0x08804018

ROUTINE = {
    TARGET + 0x00: 0x27BDFFF0,                              # addiu sp, sp, -16
    TARGET + 0x04: 0xAFBF0000,                              # sw    ra, 0(sp)
    TARGET + 0x08: 0x0C000000 | ((LEAF >> 2) & 0x03FFFFFF),  # jal   leaf
    TARGET + 0x0C: 0x24040005,                              # addiu a0, zero, 5
    TARGET + 0x10: 0x8FBF0000,                              # lw    ra, 0(sp)
    TARGET + 0x14: 0x03E00008,                              # jr    ra
    TARGET + 0x18: 0x27BD0010,                              # addiu sp, sp, 16
    LEAF + 0x00: 0x24820030,                                # addiu v0, a0, 0x30
    LEAF + 0x04: 0x03E00008,                                # jr    ra
    LEAF + 0x08: 0x00000000,                                # nop
}
CODE_END = LEAF + 0x0C


def window(edits=None, load=LOAD, size=WINDOW):
    data = bytearray(size)
    words = dict(ROUTINE)
    words[DATA] = 0x27BDFFE0                                # addiu sp, sp, -32, as data
    words.update(edits or {})
    for address, word in words.items():
        if load <= address < load + size:
            struct.pack_into("<I", data, address - load, word)
    return bytes(data)


def capture(edits=None, target=TARGET, load=LOAD, size=WINDOW, source="synthetic"):
    return code_capture.Capture(load, target, CALLER_PC, RA, window(edits, load, size), source)


def translate(image, index=0):
    with contextlib.redirect_stderr(io.StringIO()) as err:
        module = codegen.translate_code_capture(index, image)
    return module, err.getvalue()


def resident_digest(module, memory, load=LOAD):
    """The digest the runtime computes over ``memory`` at the module's check ranges."""
    words = b"".join(memory[lo - load:hi - load] for lo, hi in module.overlay_check_spans)
    return len(words), codegen.fnv1a64(words)


class CaptureFile(unittest.TestCase):
    def test_a_capture_round_trips(self):
        original = capture()
        blob = code_capture.capture_bytes(original)
        self.assertEqual(blob[:8], b"NKCODE01")
        self.assertEqual(struct.unpack_from("<6I", blob, 8),
                         (LOAD, WINDOW, TARGET, CALLER_PC, RA, 0))
        self.assertEqual(code_capture.parse_capture(blob, "synthetic"), original)
        self.assertEqual(code_capture.capture_file_name(original),
                         f"code_capture_{TARGET:08x}_{codegen.fnv1a64(original.data):016x}.nkcap")

    def test_the_digest_matches_the_runtime_vectors(self):
        # The runtime names a capture with sr_module_code_fnv1a64; codegen identifies code
        # with fnv1a64. The two must agree (FNV-1a 64-bit test vectors).
        for data, digest in ((b"", 0xCBF29CE484222325), (b"a", 0xAF63DC4C8601EC8C),
                             (b"foobar", 0x85944171F73967E8)):
            self.assertEqual(code_capture.fnv1a64(data), digest)
            self.assertEqual(codegen.fnv1a64(data), digest)

    def test_naming_a_capture_does_not_load_the_code_generator(self):
        # `code_capture.py info` only names captures; it must not import all of codegen to hash.
        probe = ("import sys; sys.path.insert(0, sys.argv[1]); import code_capture; "
                 "image = code_capture.CaptureImage(0x08900000, bytearray(b'foobar')); "
                 "print(image.name, code_capture.FIXED_OVERLAY_ELF_TYPE, 'codegen' in sys.modules)")
        result = subprocess.run([sys.executable, "-c", probe, str(ROOT / "tools")],
                                capture_output=True, text=True, check=True)
        self.assertEqual(result.stdout.split(),
                         ["code_capture_08900000_85944171f73967e8", str(analyzer.FIXED_OVERLAY_ELF_TYPE), "False"])

    def test_a_malformed_capture_is_refused_by_name(self):
        good = bytearray(code_capture.capture_bytes(capture()))
        cases = {
            "short": bytes(good[:20]),
            "magic": b"NKCODE02" + bytes(good[8:]),
            "reserved": bytes(good[:28]) + struct.pack("<I", 1) + bytes(good[32:]),
            "size": bytes(good[:-4]),
            "unaligned target": bytes(good[:16]) + struct.pack("<I", TARGET + 2) + bytes(good[20:]),
            "target outside": bytes(good[:16]) + struct.pack("<I", LOAD + WINDOW) + bytes(good[20:]),
            "empty": code_capture.HEADER.pack(code_capture.MAGIC, LOAD, 0, LOAD, 0, 0, 0),
        }
        for label, blob in cases.items():
            with self.subTest(label), self.assertRaises(code_capture.CaptureError) as caught:
                code_capture.parse_capture(blob, "bad.nkcap")
            self.assertIn("bad.nkcap", str(caught.exception))

    def test_a_folder_stands_for_its_captures_in_name_order(self):
        folder = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, folder, True)
        for name in ("b.nkcap", "a.NKCAP", "notes.txt"):
            (folder / name).write_bytes(code_capture.capture_bytes(capture()))
        self.assertEqual([p.name for p in code_capture.capture_paths([folder])],
                         ["a.NKCAP", "b.nkcap"])
        with self.assertRaises(code_capture.CaptureError):
            code_capture.capture_paths([folder / "missing.nkcap"])

    def test_read_captures_enforces_size_limit_and_bounded_read_size(self):
        original = capture()
        blob = code_capture.capture_bytes(original)
        exact = len(blob)
        folder = Path(tempfile.mkdtemp(prefix="code_capture_bound_"))
        self.addCleanup(shutil.rmtree, folder, True)
        cap_file = folder / "sample.nkcap"
        cap_file.write_bytes(blob)

        requested: list[int] = []
        real_open = Path.open

        class RecordingHandle:
            def __init__(self, inner: BinaryIO) -> None:
                self._inner: BinaryIO = inner

            def read(self, size: int = -1) -> bytes:
                requested.append(size)
                return self._inner.read(size)

            def __enter__(self):
                return self

            def __exit__(self, *exc):
                return self._inner.__exit__(*exc)

        def wrapped_open(path_self: Path, mode: str = "r", *args, **kwargs):
            handle = real_open(path_self, mode, *args, **kwargs)
            if path_self.resolve() == cap_file.resolve() and "b" in mode:
                return RecordingHandle(handle)
            return handle

        with mock.patch.object(code_capture, "MAX_CAPTURE_BYTES", exact), \
                mock.patch.object(Path, "open", wrapped_open):
            loaded = code_capture.read_captures([cap_file])
        self.assertEqual(len(loaded), 1)
        self.assertEqual(loaded[0].data, original.data)
        self.assertEqual(requested, [exact + 1])

        requested.clear()
        with mock.patch.object(code_capture, "MAX_CAPTURE_BYTES", exact - 1), \
                mock.patch.object(Path, "open", wrapped_open):
            with self.assertRaisesRegex(code_capture.CaptureError, "exceeds the .* code capture limit"):
                code_capture.read_captures([cap_file])
            stderr = io.StringIO()
            with contextlib.redirect_stderr(stderr):
                rc = code_capture.main(["info", str(cap_file)])
            self.assertEqual(rc, 2)
            self.assertIn("exceeds the", stderr.getvalue())
        self.assertEqual(requested, [exact, exact])

    def test_oversize_capture_over_64mib_refused_without_patching_limit(self) -> None:
        folder = Path(tempfile.mkdtemp(prefix="code_capture_64mib_"))
        self.addCleanup(shutil.rmtree, folder, True)
        cap_file = folder / "huge.nkcap"
        with cap_file.open("wb") as handle:
            chunk = b"\x00" * (1024 * 1024)
            for _ in range(64):
                handle.write(chunk)
            handle.write(b"\x00" * (code_capture.HEADER.size + 1))
        with self.assertRaisesRegex(code_capture.CaptureError, "exceeds the .* code capture limit"):
            code_capture.read_captures([cap_file])


class CaptureImages(unittest.TestCase):
    def test_overlapping_captures_that_agree_make_one_image(self):
        low = capture(load=LOAD, size=0x800, target=TARGET)
        high = capture(load=LOAD + 0x400, size=0x800, target=LEAF)
        images = code_capture.group_captures([high, low])
        self.assertEqual(len(images), 1)
        image = images[0]
        self.assertEqual((image.load, image.end), (LOAD, LOAD + 0xC00))
        self.assertEqual(image.targets, {TARGET, LEAF})
        self.assertEqual(bytes(image.data), window(size=0xC00))

    def test_captures_whose_bytes_differ_stay_apart(self):
        same = capture()
        other = capture({LEAF: 0x24820031})
        images = code_capture.group_captures([same, other, capture(source="again")])
        self.assertEqual(len(images), 2)
        self.assertEqual(sorted(len(image.sources) for image in images), [1, 2])
        self.assertEqual(len({image.name for image in images}), 2, "each image has its own name")

    def test_disjoint_captures_stay_apart(self):
        images = code_capture.group_captures([
            capture(load=LOAD, size=0x100, target=LOAD),
            capture(load=LOAD + 0x100, size=0x100, target=LOAD + 0x100)])
        self.assertEqual(len(images), 2)

    def test_an_image_is_a_fixed_address_overlay_at_its_own_address(self):
        image = code_capture.group_captures([capture()])[0]
        elf = code_capture.image_overlay_elf(image)
        self.assertTrue(analyzer.is_fixed_overlay(elf))
        self.assertEqual(analyzer.fixed_overlay_segment(elf), (LOAD, 84, WINDOW, WINDOW))
        self.assertEqual(elf[84:], bytes(image.data))


class CaptureTranslation(unittest.TestCase):
    def test_only_entries_seed_an_image_of_captured_memory(self):
        # The window's prologue-shaped data word seeds an ordinary fixed overlay's analysis;
        # with the captured target as the only seed, only the routine's code is traced.
        image = code_capture.group_captures([capture()])[0]
        elf = Elf(analyzer.code_overlay_elf(code_capture.image_overlay_elf(image)))
        ranges = exec_ranges(elf)
        plain, _ = analyze(elf, mixed_code_data=True)
        seeded, owned = analyze(elf, mixed_code_data=True, entries={TARGET})
        self.assertIn(DATA, {a for a in plain if in_ranges(a, ranges)})
        self.assertEqual({a for a in seeded if in_ranges(a, ranges)}, {TARGET, LEAF})

    def test_the_translation_is_the_code_its_targets_reach(self):
        module, err = translate(code_capture.group_captures([capture()])[0])
        self.assertIsNone(module.unsupported_reason, err)
        self.assertEqual(dict(module.functions), {TARGET: 7, LEAF: 3})
        self.assertEqual(module.spans, [(TARGET, TARGET + 0x1C), (LEAF, CODE_END)])
        self.assertEqual(module.overlay_check_spans, ((TARGET, TARGET + 0x1C), (LEAF, CODE_END)))
        self.assertEqual((module.link_low, module.link_high, module.relocatable),
                         (TARGET, CODE_END, False), "the range is the code, not the window")
        self.assertNotIn("has no translation", err)
        descriptor = "\n".join(codegen.runtime_module_descriptor_lines(module))
        self.assertIn(f"0x{TARGET:08x}u, 0x{CODE_END:08x}u, 0x4u, 0u,", descriptor)
        self.assertIn(f"0x{module.overlay_check_len:08x}u, 0x{module.overlay_check_fnv1a64:016x}ull",
                      descriptor)

    def test_a_capture_whose_bytes_differ_is_not_bound(self):
        # The runtime binds the translation only while memory digests to its identity
        # (overlay_spans_resident). Data beside the code is not part of it; code is.
        module, _ = translate(code_capture.group_captures([capture()])[0])
        own = (module.overlay_check_len, module.overlay_check_fnv1a64)
        self.assertEqual(resident_digest(module, window()), own)
        self.assertEqual(resident_digest(module, window({DATA: 0x13572468, DATA + 4: 7})), own,
                         "data beside the code does not change the identity")
        for address in (TARGET, TARGET + 0x0C, LEAF):
            changed = window({address: ROUTINE[address] ^ 1})
            self.assertNotEqual(resident_digest(module, changed), own,
                                f"a different word at 0x{address:08x} is not the same code")
        other, _ = translate(code_capture.group_captures([capture({LEAF: 0x24820031})])[0], 1)
        self.assertNotEqual((other.overlay_check_len, other.overlay_check_fnv1a64), own)
        self.assertNotEqual(other.name, module.name)

    def test_a_target_without_a_translation_is_named(self):
        # A target on a word the emitter refuses (COP3) gets no body; the build says so. Its
        # trace runs on through the zeros after it, and none of that is identity, so none of
        # it is executable authority or inside the bound range: a call there stops as
        # target-not-executable and is captured again.
        dead = TARGET + 0x200
        images = code_capture.group_captures(
            [capture({dead: 0x4C000000}, target=dead), capture({dead: 0x4C000000})])
        self.assertEqual(len(images), 1)
        module, err = translate(images[0])
        self.assertIn(f"captured target 0x{dead:08x} has no translation", err)
        self.assertEqual([a for a, _ in module.stubbed], [dead])
        self.assertEqual(dict(module.functions), {TARGET: 7, LEAF: 3})
        self.assertEqual(len(module.texts), 2)
        self.assertEqual(module.spans, list(module.overlay_check_spans))
        self.assertEqual(module.spans, [(TARGET, TARGET + 0x1C), (LEAF, CODE_END)])
        self.assertEqual((module.link_low, module.link_high), (TARGET, CODE_END))
        for word in (dead, dead + 4, dead + 0x100, LOAD + WINDOW - 4):
            self.assertFalse(in_ranges(word, module.spans), f"0x{word:08x} has no authority")

    def _assert_unit_compiles_with_named_stub(self, edits, dead):
        image = code_capture.group_captures([capture(edits)])[0]
        module, err = translate(image)
        self.assertIsNone(module.unsupported_reason, err)
        self.assertTrue(any(address == dead for address, _reason in module.stubbed))

        compiler = shutil.which("gcc")
        self.assertIsNotNone(compiler, "the code capture regression requires the configured C compiler")
        with tempfile.TemporaryDirectory(prefix="code_capture_compile_") as directory:
            source = Path(directory) / "capture.c"
            source.write_text(code_capture.unit_text([module]), encoding="ascii")
            result = subprocess.run(
                [compiler, "-std=c11", "-Werror=implicit-function-declaration", "-fsyntax-only",
                 "-I", str(ROOT / "src" / "rt"), str(source)],
                capture_output=True, text=True, check=False,
            )
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_a_kept_body_with_untranslatable_known_callee_compiles_a_named_stub(self):
        dead = TARGET + 0x200
        jal_dead = 0x0C000000 | ((dead >> 2) & 0x03FFFFFF)
        self._assert_unit_compiles_with_named_stub({TARGET + 0x08: jal_dead,
                                                    dead: 0x4C000000}, dead)

    def test_a_kept_body_tail_transferring_to_untranslatable_callee_compiles_a_named_stub(self):
        # The only reference is a tail transfer: `j leaf` passes the stub's symbol to
        # sr_tail_record as a value, with no `(` after it, and nothing calls it with jal.
        # The leaf is a known function (its prologue) whose body stops at an unsupported word.
        j_leaf = 0x08000000 | ((LEAF >> 2) & 0x03FFFFFF)
        self._assert_unit_compiles_with_named_stub({TARGET + 0x08: 0x00000000,
                                                    TARGET + 0x14: j_leaf,
                                                    LEAF + 0x00: 0x27BDFFF0,
                                                    LEAF + 0x04: 0x4C000000}, LEAF)

    def test_executable_authority_is_exactly_the_identity(self):
        # Every word the interpreter may run inside a bound capture is a word the runtime
        # checked against the capture before binding it.
        for edits, targets in (({}, {TARGET}), ({TARGET + 0x200: 0x4C000000},
                                                {TARGET, TARGET + 0x200})):
            image = code_capture.group_captures(
                [capture(edits, target=target) for target in sorted(targets)])[0]
            module, _ = translate(image)
            with self.subTest(targets=sorted(targets)):
                self.assertEqual(module.spans, list(module.overlay_check_spans))
                self.assertLessEqual(module.link_low, module.spans[0][0])
                self.assertEqual(module.link_high, module.spans[-1][1])

    def test_an_image_with_no_code_gets_a_named_descriptor(self):
        dead = TARGET + 0x200
        module, err = translate(code_capture.group_captures(
            [capture({dead: 0x4C000000}, target=dead)])[0])
        self.assertEqual(module.unsupported_reason,
                         "code overlay has no translated code to identify it")
        self.assertEqual(module.overlay_check_spans, ())
        self.assertIn(f"captured target 0x{dead:08x} has no translation", err)

    def test_the_unit_registers_every_image(self):
        images = code_capture.group_captures([capture(), capture({LEAF: 0x24820031})])
        with contextlib.redirect_stderr(io.StringIO()):
            modules = code_capture.translate_images(images)
        text = code_capture.unit_text(modules)
        self.assertIn("void sr_register_code_captures(void) {\n"
                      "    sr_module_code_register(&sr_m0_code);\n"
                      "    sr_module_code_register(&sr_m1_code);\n}", text)
        for module in modules:
            self.assertIn(f"void m{module.index}_{TARGET:08x}(CpuState *s) {{", text)


class CodegenCodeCaptureOption(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.root, True)
        self.elf = self.root / "main.elf"
        self.elf.write_bytes(_elf(_text()))

    def run_codegen(self, *options, out_dir=None):
        out_c = (out_dir or self.root) / "game_recomp.c"
        with contextlib.redirect_stdout(io.StringIO()), \
                contextlib.redirect_stderr(io.StringIO()) as err:
            status = codegen.main(["codegen.py", str(self.elf), str(out_c), *options])
        return status, err.getvalue(), out_c

    def piece_main(self, *calls, slots=(WINDOW, WINDOW // 2)):
        # #6296 records PT_NULL pieces at a shared address. The jump and return
        # slots follow docs/ARCHITECTURE.md (current execution contract).
        text = bytearray(_text())
        for i, addr in enumerate(calls):
            struct.pack_into("<II", text, 8 * i, 0x0C000000 | (addr >> 2), 0)
        struct.pack_into("<II", text, 8 * len(calls), 0x03E00008, 0)
        blob = bytearray(_elf(text))
        struct.pack_into("<H", blob, 44, 2 + len(slots))
        for i, size in enumerate(slots):
            struct.pack_into("<8I", blob, 52 + 32 * (2 + i), 0, 0, LOAD, 0, 0, size, 5, 4)
        self.elf.write_bytes(blob)

    def build_pieces(self, *pieces):
        for i, piece in enumerate(pieces):
            (self.root / f"{i}.nkcap").write_bytes(code_capture.capture_bytes(piece))
        status, err, out = self.run_codegen(f"--code-capture={self.root}")
        self.assertEqual(status, 0, err)
        chunks = "".join(p.read_text("ascii") for p in self.root.glob("game_recomp_*.c"))
        return out.read_text("ascii"), chunks, err

    def test_shared_slot(self):
        self.piece_main()
        main, _, _ = self.build_pieces()
        self.assertIn("sr_code_capture_slots_register(sr_capture_slots, 1u)", main)
        self.assertIn(f"{{ 0x{LOAD:08x}u, 0x{LOAD + WINDOW:08x}u }}", main)
        for field, value in ((0, 4), (2, LOAD + 1), (2, 0x04000000), (4, 4),
                             (5, 0), (5, 7), (5, 0x04000000), (5, 0xFFFFFFFC)):
            with self.subTest(field=field, value=value):
                self.piece_main(slots=(WINDOW,))
                blob = bytearray(self.elf.read_bytes())
                struct.pack_into("<I", blob, 52 + 64 + 4 * field, value)
                self.elf.write_bytes(blob)
                self.assertNotIn("sr_capture_slots", self.build_pieces()[0])

    def test_one_stop_per_piece(self):
        # Same place and one stop per version. Only the second entry is
        # called directly by main. The third is in a table beside the first.
        direct, method, table = DATA + 16, DATA + 32, DATA + 80
        self.piece_main(direct, DATA)
        pieces = []
        for i in range(2):
            pieces.append(capture({direct: 0x27BDFFF0, direct + 4: 0x24020001 + i,
                                   direct + 8: 0x03E00008, direct + 12: 0x27BD0010,
                                   method: 0x03E00008, method + 4: 0x34020010 + i,
                                   table: TARGET, table + 4: method}))
            main, chunks, err = self.build_pieces(*pieces)
            self.assertEqual(main.count("sr_module_code_register("), i + 1)
            for j in range(i + 1):
                for addr in (TARGET, LEAF, direct, method):
                    self.assertIn(f"void m{j}_{addr:08x}(CpuState *s) {{", chunks, err)
                for addr in (DATA, table):
                    self.assertNotIn(f"void m{j}_{addr:08x}(", chunks)
            self.assertIn("4 functions", err)

    def test_two_rounds_in_dispatch(self):
        # Use the real writer, generated registration and dispatch (#6296).
        from test_miss_seeds import RUNTIME_SOURCES

        self.piece_main(DATA + 16)
        runtime = ROOT / "src" / "rt"
        subprocess.run([sys.executable, "tools/title_runtime_config.py",
                        "--output", str(self.root / "sr_title_config.h")], cwd=ROOT, check=True)
        driver = r"""
#define main capture_selftest_main
#include "tests/native/code_capture_selftest.c"
#undef main
void sr_main_module_register(const SrMainModuleRecord *record) { (void)record; }
void sr_register_all(void);
int main(void) {
    guest_setup();
    sr_register_all();
    set_capture_folder(".");
    for (unsigned i = 0; i < 2; i++) {
        install_routine(LEAF_ADDIU, 42u);
        MEM_W32(CAPTURE_DATA + 16, 0x03e00008u);
        MEM_W32(CAPTURE_DATA + 20, 0x24020001u + i);
        MEM_W32(CAPTURE_DATA + 32, 0x03e00008u);
        MEM_W32(CAPTURE_DATA + 36, 0x24020011u + i);
        MEM_W32(CAPTURE_DATA + 64, CAPTURE_TARGET);
        MEM_W32(CAPTURE_DATA + 68, CAPTURE_DATA + 32);
        sr_module_code_sync_overlays(0u, 0xffffffffu);
        Call first = call_routine();
        if (first.result == SR_GUEST_INTERP_NOT_EXECUTABLE && s_code_capture_last[0]) return 10 + i;
        if (first.result < 0 || first.v0 != 0x35u) return 1;
        Call direct = call_at(CAPTURE_DATA + 16), method = call_at(CAPTURE_DATA + 32);
        if (direct.result < 0 || direct.v0 != 1 + i || method.result < 0 || method.v0 != 17 + i)
            return 2;
    }
    if (call_at(CAPTURE_DATA + 64).result != SR_GUEST_INTERP_NOT_EXECUTABLE) return 3;
    set_capture_folder(NULL);
    MEM_W32(CAPTURE_DATA + 36, 0u);
    sr_module_code_sync_overlays(0u, 0xffffffffu);
    return call_routine().result == SR_GUEST_INTERP_NOT_EXECUTABLE ? 0 : 4;
}
"""
        exe = self.root / "run.exe"
        for expected in (10, 11, 0):
            self.build_pieces()
            build = subprocess.run(
                ["gcc", "-O0", "-DSR_PUBLIC_SAFE", "-DSR_FLIGHT_RECORDER_LINKED",
                 "-I.", "-Isrc/rt", "-Isrc/core", f"-I{self.root}", "-o", exe, "-x", "c", "-",
                 *self.root.glob("game_recomp*.c"), *(runtime / s for s in RUNTIME_SOURCES), "-lm"],
                cwd=ROOT, input=driver, capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stderr)
            run = subprocess.run([exe], cwd=self.root, capture_output=True, text=True)
            self.assertEqual(run.returncode, expected, run.stderr)
            self.assertIn("SEMANTIC_BOUNDARY: target-not-executable", run.stderr)
        # Even a later stop beside a bound capture records the whole slot.
        saved = code_capture.read_captures([self.root])
        self.assertCountEqual([c.target for c in saved], [TARGET, TARGET, DATA + 64])
        for c in saved:
            self.assertEqual((c.load, c.end), (LOAD, LOAD + WINDOW))

    def test_a_longer_capture_keeps_what_the_shorter_one_could_run(self):
        # The short capture ends before EXTRA, so it does not say that EXTRA was in memory with it.
        from test_miss_seeds import RUNTIME_SOURCES

        extra = TARGET + 0x2C0
        subprocess.run([sys.executable, "tools/title_runtime_config.py",
                        "--output", str(self.root / "sr_title_config.h")], cwd=ROOT, check=True)
        driver = f"#define EXTRA 0x{extra:08x}u" + r"""
#define main capture_selftest_main
#include "tests/native/code_capture_selftest.c"
#undef main
void sr_main_module_register(const SrMainModuleRecord *record) { (void)record; }
void sr_register_all(void);
int main(void) {
    guest_setup();
    sr_register_all();
    for (unsigned i = 0; i < 4; i++) {
        install_routine(LEAF_ADDIU, 42u);
        MEM_W32(EXTRA, i & 1u ? 0x03e00008u : 0u);
        MEM_W32(EXTRA + 4u, 0x24020007u);
        sr_module_code_sync_overlays(0u, 0xffffffffu);
        Call first = call_routine(), second = call_at(EXTRA);
        if (first.result < 0 || first.v0 != 0x35u) return 10 + i;
        if (i & 1u ? second.result < 0 || second.v0 != 7u
                   : second.result != SR_GUEST_INTERP_NOT_EXECUTABLE) return 20 + i;
    }
    return 0;
}
"""
        words = {extra: 0x03E00008, extra + 4: 0x24020007}
        # Windows that agree byte for byte, then two of one slot whose data differ (#6296).
        for slots, data in (((), {}), ((WINDOW,), {DATA: 1})):
            with self.subTest(slots=slots):
                self.piece_main(slots=slots)
                pieces = capture(size=0x900), capture(words | data, target=extra)
                main, _, _ = self.build_pieces(*pieces)
                self.assertEqual(main.count("sr_module_code_register("), 2)
                exe = self.root / "run.exe"
                build = subprocess.run(
                    ["gcc", "-O0", "-DSR_PUBLIC_SAFE", "-DSR_FLIGHT_RECORDER_LINKED",
                     "-I.", "-Isrc/rt", "-Isrc/core", f"-I{self.root}", "-o", exe, "-x", "c", "-",
                     *self.root.glob("game_recomp*.c"), *(ROOT / "src/rt" / s for s in RUNTIME_SOURCES), "-lm"],
                    cwd=ROOT, input=driver, capture_output=True, text=True)
                self.assertEqual(build.returncode, 0, build.stderr)
                run = subprocess.run([exe], cwd=self.root, capture_output=True, text=True)
                self.assertEqual(run.returncode, 0, run.stderr)
                self.assertNotIn("CODE_OVERLAY_BIND_FAILED", run.stderr)

    def test_the_capture_that_proves_most_code_runs(self):
        # Two captures disagree about EXTRA and prove nothing of it. The third has a table that does, so
        # its translation covers all that the first one covers, and more.
        extra, table = DATA + 16, DATA + 64
        self.piece_main(slots=(WINDOW,))
        words = {extra: 0x03E00008, extra + 4: 0x24020001}
        main, _, _ = self.build_pieces(capture(words), capture(words | {extra + 4: 0x24020002}),
                                       capture(words | {table: TARGET, table + 4: extra}))
        self.assertEqual(main.count("sr_module_code_register("), 2)
        driver = f"#define EXTRA 0x{extra:08x}u" + r"""
#define main capture_selftest_main
#include "tests/native/code_capture_selftest.c"
#undef main
void sr_main_module_register(const SrMainModuleRecord *record) { (void)record; }
void sr_register_all(void);
int main(void) {
    guest_setup();
    sr_register_all();
    for (unsigned i = 0; i < 4; i++) {
        install_routine(LEAF_ADDIU, 42u);
        MEM_W32(EXTRA, 0x03e00008u);
        MEM_W32(EXTRA + 4u, i & 1u ? 0x24020001u : 0x24020002u);
        sr_module_code_sync_overlays(0u, 0xffffffffu);
        Call first = call_routine(), second = call_at(EXTRA);
        if (first.result < 0 || first.v0 != 0x35u) return 10 + i;
        if (i & 1u ? second.result < 0 || second.v0 != 1u
                   : second.result != SR_GUEST_INTERP_NOT_EXECUTABLE) return 20 + i;
    }
    return 0;
}
"""
        self.run_pieces(driver)

    def test_recordings_need_no_name_prefix(self):
        names = property(lambda image: f"piece_{code_capture.fnv1a64(image.data):016x}")
        with mock.patch.object(code_capture.CaptureImage, "name", names):
            self.check_gap()

    def test_a_routine_in_a_gap_stays_callable(self):
        self.check_gap()

    def check_gap(self):
        # #6296 and docs/ARCHITECTURE.md, Current execution contract. The two
        # recordings disagree on data. Neither proves the other's code.
        extra, leaf = DATA + 16, DATA + 96
        self.piece_main(slots=(WINDOW,))
        first = capture({extra: 0x03E00008, extra + 4: 0x24020007}, target=extra)
        second = capture({DATA: 1, TARGET + 8: 0x0C000000 | (leaf >> 2),
                          leaf: ROUTINE[LEAF], leaf + 4: 0x03E00008})
        main, _, _ = self.build_pieces(first, second)
        self.assertEqual(main.count("sr_module_code_register("), 2)
        self.run_pieces(f"#define EXTRA 0x{extra:08x}u\n#define FAR_LEAF 0x{leaf:08x}u" + r"""
#define main capture_selftest_main
#include "tests/native/code_capture_selftest.c"
#undef main
void sr_main_module_register(const SrMainModuleRecord *record) { (void)record; }
void sr_register_all(void);
int main(void) {
    guest_setup();
    sr_register_all();
    MEM_W32(EXTRA + 4u, 0x24020007u);
    install_routine(LEAF_ADDIU, 1u);
    MEM_W32(CAPTURE_TARGET + 8u, 0x0c000000u | (FAR_LEAF >> 2));
    MEM_W32(FAR_LEAF + 4u, 0x03e00008u);
    /* A, both, A, B, both. The gap must work in either binding order. */
    for (unsigned i = 0; i < 5; i++) {
        MEM_W32(EXTRA, i == 3 ? 0u : 0x03e00008u);
        MEM_W32(FAR_LEAF, i == 0 || i == 2 ? 0u : LEAF_ADDIU);
        sr_module_code_sync_overlays(0u, 0xffffffffu);
        if (i != 3) {
            Call a = call_at(EXTRA);
            if (a.result < 0 || a.v0 != 7u) return 10 + i;
        }
        if (i != 0 && i != 2) {
            Call b = call_routine();
            if (b.result < 0 || b.v0 != 0x35u) return 20 + i;
        }
        if (i == 1) sr_stale_register_word(EXTRA, 0x03e00008u);
        if (i == 2 && !sr_stale_entry_count()) return 30;
    }
    return 0;
}
""")

    def test_program_keeps_its_code_until_unload(self):
        # Project dispatch contract (docs/ARCHITECTURE.md). The platform
        # ladder's mix has four words and no relocations.
        from test_codegen_runtime_modules import ladder

        spec = ladder.OVERLAYS[0]
        prx = ladder.build_overlay_prx(spec)
        offset = ladder.OVERLAY_MIX_OFF
        mix = Elf(prx).read_at_vaddr(offset, 16)
        piece = code_capture.Capture(TARGET, TARGET, CALLER_PC, RA, mix, "synthetic")
        (self.root / "mix.nkcap").write_bytes(code_capture.capture_bytes(piece))
        words = ", ".join(hex(w) for w in struct.unpack("<4I", mix))
        for name in ("demo.prx", "code_capture_demo.prx"):
            with self.subTest(name=name):
                path = self.root / name
                path.write_bytes(prx)
                status, err, _ = self.run_codegen(f"--extra-elf={path}@runtime", f"--code-capture={self.root}")
                self.assertEqual(status, 0, err)
                self.run_pieces(f"static const unsigned mix[] = {{{words}}};\n#define OFFSET {offset}\n" + r"""
#define main capture_selftest_main
#include "tests/native/code_capture_selftest.c"
#undef main
void sr_main_module_register(const SrMainModuleRecord *record) { (void)record; }
void sr_register_all(void);
int main(void) {
    guest_setup();
    sr_register_all();
    const SrModuleCode *program = sr_module_code_at(0);
    for (unsigned i = 0; i < 4; i++) MEM_W32(CAPTURE_TARGET + 4*i, mix[i]);
    for (unsigned i = 0; i < 2; i++) {
        if (sr_module_code_bind(program, CAPTURE_TARGET - OFFSET, NULL) != SR_MODULE_BIND_OK) return 1;
        RecompFn original = sr_module_code_lookup(CAPTURE_TARGET, NULL);
        CHECK(original != NULL, "missing mix");
        sr_stale_register_word(CAPTURE_TARGET, mix[0]);
        CHECK(sr_stale_entry_count(), "missing stale check");
        for (unsigned j = 0; j < 3; j++) {
            if (j == 2) {
                MEM_W32(CAPTURE_TARGET, 0u);
                CHECK(!sr_module_code_sync_overlays(0, 0xffffffffu), "missing recording bound");
                MEM_W32(CAPTURE_TARGET, mix[0]);
            }
            CHECK(!sr_module_code_sync_overlays(0, 0xffffffffu), "capture bound over PRX");
            CHECK(sr_module_code_lookup(CAPTURE_TARGET, NULL) == original, "mix changed");
        }
        sr_module_code_unbind(program);
        CHECK(!sr_module_code_lookup(CAPTURE_TARGET, NULL), "mix survived unload");
        CHECK(!sr_stale_entry_count(), "stale check survived unload");
    }
    return g_failures;
}
""", overlaps=4)

    def run_pieces(self, driver, overlaps=0):
        from test_miss_seeds import RUNTIME_SOURCES

        subprocess.run([sys.executable, "tools/title_runtime_config.py",
                        "--output", str(self.root / "sr_title_config.h")], cwd=ROOT, check=True)
        exe = self.root / "run.exe"
        build = subprocess.run(
            ["gcc", "-O0", "-DSR_PUBLIC_SAFE", "-DSR_FLIGHT_RECORDER_LINKED",
             "-I.", "-Isrc/rt", "-Isrc/core", f"-I{self.root}", "-o", exe, "-x", "c", "-",
             *self.root.glob("*.c"), *(ROOT / "src/rt" / s for s in RUNTIME_SOURCES), "-lm"],
            cwd=ROOT, input=driver, capture_output=True, text=True)
        self.assertEqual(build.returncode, 0, build.stderr)
        run = subprocess.run([exe], cwd=self.root, capture_output=True, text=True)
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertEqual(run.stderr.count("CODE_OVERLAY_BIND_FAILED"), overlaps, run.stderr)
        self.assertEqual(run.stderr.count("image-overlap"), overlaps, run.stderr)

    def test_a_refused_target_is_not_counted_as_translated(self):
        self.piece_main(DATA + 16)
        words = {DATA + 16: 0x03E00008, TARGET: 0x68000000}
        _, _, err = self.build_pieces(capture(words))
        self.assertIn("translated 2 functions", err)  # the leaf that the target calls, and DATA + 16

    def test_extra_frame_needs_a_complete_body(self):
        addr = LOAD + WINDOW - 20
        self.piece_main(addr)
        words = {addr: 0x27BDFFF0, addr + 12: 0x03E00008, addr + 16: 0x27BD0010}
        for case, change in (("valid", {}), ("no frame", {addr: 0x24020001}),
                             ("no release", {addr + 16: 0}), ("reserved", {addr + 4: 0x68000000}),
                             ("no return", {addr + 12: 0}), ("branch out", {addr + 4: 0x10800010}),
                             ("jump in slot", {addr + 4: 0x10800001, addr + 8: 0x03E00008}),
                             ("reserved in slot", {addr + 4: 0x10800001, addr + 8: 0x68000000}),
                             ("unsaved return", {addr + 4: 0x8FBF0000}),
                             ("wrong save", {addr + 4: 0xAFBF0004, addr + 8: 0x8FBF0000}),
                             ("outside frame", {addr + 4: 0xAFBF7FFC, addr + 8: 0x8FBF7FFC}),
                             ("save after load", {addr + 4: 0x8FBF0000, addr + 8: 0xAFBF0000}),
                             ("lost return", {addr + 4: 0x241F0000}),
                             ("lost return in slot", {addr + 4: 0x10800001, addr + 8: 0x241F0000}),
                             ("return from elsewhere", {addr + 4: 0x8C9F0000})):
            with self.subTest(case=case):
                _, chunks, _ = self.build_pieces(capture(words | change))
                self.assertEqual(f"void m0_{addr:08x}(" in chunks, not change)

    def test_return_slot_for_direct_entries_and_table_neighbours(self):
        # System V MIPS ABI, Stack Frame. MIPS32 Vol. II, stores and coprocessor
        # moves. Allegrex vector stores follow PSP-A3-12/13 and codegen._frame_step.
        leaf, table, call = DATA + 16, DATA + 64, 0x0C000000 | (TARGET >> 2)
        for direct in (True, False):
            addr = LOAD + WINDOW - 36 if direct else TARGET
            self.piece_main(*([addr] if direct else []))
            words = {addr: 0x27BDFFF0, addr + 4: 0xAFBF0008, addr + 8: 0, addr + 12: 0,
                     addr + 16: 0x8FBF0008, addr + 20: 0x03E00008, addr + 24: 0x27BD0010}
            if not direct:
                words.update({table: TARGET, table + 4: leaf, leaf: 0x03E00008})
            for case, edits, valid in (
                    ("saved", {}, True),
                    ("adjacent", {8: 0xAFA00004}, True),
                    ("after reload", {12: 0x8FBF0008, 16: 0xAFA00008}, True),
                    ("back edge", {8: 0x8FBF0008, 12: 0x1480FFFE, 16: 0xAFA00008}, False),
                    ("moved stack", {8: 0x27BDFFF8, 12: 0xAFA00010, 16: 0x27BD0008,
                                     20: 0x8FBF0008, 24: 0x03E00008, 28: 0x27BD0010}, False),
                    ("frame", {0: 0x27BDFFF1, 24: 0x27BD000F}, False),
                    ("four-byte alignment", {0: 0x27BDFFF4, 24: 0x27BD000C}, False),
                    ("slot", {4: 0xAFBF0006, 16: 0x8FBF0006}, False),
                    ("sw", {8: 0xAFA00008}, False),
                    ("sb", {8: 0xA3A0000B}, False),
                    ("sh", {8: 0xA7A0000A}, False),
                    ("swl", {8: 0xABA0000B}, False),
                    ("swr", {8: 0xBBA00009}, False),
                    ("sc", {8: 0xE3A20008}, False),
                    ("swc1", {8: 0xE7A00008}, False),
                    ("sv.s", {8: 0xEBA00009}, False),
                    ("sv.q", {8: 0xFBA00000}, False),
                    ("svl.q", {8: 0xF7A0000C}, False),
                    ("svr.q", {8: 0xF7A00002}, False),
                    ("through a pointer", {8: 0xAC800000}, True),
                    # A register made from $sp is a pointer whose place is known.
                    ("pointer to the slot", {8: 0x27A80008, 12: 0xAD000000}, False),
                    ("pointer beside the slot", {8: 0x27A80008, 12: 0xAD00FFFC}, True),
                    ("copy of the stack pointer", {8: 0x03A04021, 12: 0xAD000008}, False),
                    ("copy of a pointer", {8: 0x27A80004, 12: 0x01004825, 16: 0xAD200004, 20: 0x8FBF0008,
                                           24: 0x03E00008, 28: 0x27BD0010}, False),
                    ("pointer that is replaced", {8: 0x27A80008, 12: 0x8C880000, 16: 0xAD000000, 20: 0x8FBF0008,
                                                  24: 0x03E00008, 28: 0x27BD0010}, True),
                    ("pointer on one path", {8: 0x10800002, 12: 0x03A04025, 16: 0x27A80008, 20: 0xAD000000,
                                             24: 0x8FBF0008, 28: 0x03E00008, 32: 0x27BD0010}, False),
                    ("pointer set at the end of a loop", {8: 0xAD000000, 12: 0x1480FFFE, 16: 0x27A80008, 20: 0x8FBF0008,
                                                          24: 0x03E00008, 28: 0x27BD0010}, False),
                    ("pointer moved by a loop", {8: 0x27A80000, 12: 0xAD000000, 16: 0x1480FFFE, 20: 0x25080004,
                                                 24: 0x8FBF0008, 28: 0x03E00008, 32: 0x27BD0010}, True),
                    # A call puts its own way back into $ra, before its delay slot runs.
                    ("call", {8: call}, True),
                    ("call, no reload", {8: call, 16: 0}, False),
                    ("call by register, no reload", {8: 0x0080F809, 16: 0}, False),
                    ("call by register, other link", {8: 0x00801009, 16: 0}, True),
                    ("branch with a link, no reload", {8: 0x04910001, 16: 0}, False),
                    ("reload before the call", {8: 0x8FBF0008, 12: call, 16: 0}, False),
                    ("reload on one path", {8: call, 16: 0x10800001, 20: 0, 24: 0x8FBF0008, 28: 0x03E00008,
                                            32: 0x27BD0010}, True),
                    ("reload skipped on one path", {8: call, 16: 0x10800002, 20: 0, 24: 0x8FBF0008, 28: 0x03E00008,
                                                    32: 0x27BD0010}, False),
                    ("reload in the call's delay slot", {8: call, 12: 0x8FBF0008}, False),
                    ("reload in a linking branch's slot", {8: 0x04910001, 12: 0x8FBF0008}, False),
                    ("branch slot", {8: 0x10800001, 12: 0xAFA00008}, False),
                    ("mfc0", {8: 0x401F6000, 16: 0}, False),
                    ("mfv", {8: 0x487F0000, 16: 0}, False),
                    ("mfvc", {8: 0x487F0080, 16: 0}, False),
                    ("unknown write", {8: 0x60000000}, False)):
                with self.subTest(direct=direct, case=case):
                    piece = capture(words | {addr + k: v for k, v in edits.items()})
                    _, chunks, _ = self.build_pieces(piece)
                    self.assertEqual(f"void m0_{addr if direct else leaf:08x}(" in chunks, valid)

    def test_a_direct_call_cannot_split_an_epilogue(self):
        self.piece_main(LEAF + 4)
        self.assertNotIn(f"void m0_{LEAF + 4:08x}(", self.build_pieces(capture())[1])

    def test_a_new_frame_calls_another_method(self):
        frame, leaf = DATA + 16, DATA + 64
        self.piece_main(frame)
        words = {frame: 0x27BDFFF0, frame + 4: 0xAFBF0000, frame + 8: 0x0C000000 | (leaf >> 2),
                 frame + 16: 0x8FBF0000, frame + 20: 0x03E00008, frame + 24: 0x27BD0010}
        for word in (0x03E00008, 0x68000000):
            with self.subTest(word=word):
                _, chunks, _ = self.build_pieces(capture(words | {leaf: word}))
                self.assertIn(f"void m0_{frame:08x}(", chunks)
                self.assertEqual(f"void m0_{leaf:08x}(" in chunks, word == 0x03E00008)

    def test_play_review_checks_the_same_slot_without_miss_seeds(self):
        import nk_cli

        disc = "ULUS99998"
        self.piece_main(DATA + 16)
        cache = self.root / "cache" / "packages" / disc
        cache.mkdir(parents=True)
        (cache / "manifest.json").write_text('{"executable":{"base":%d}}' % TEXT_VADDR)
        shutil.copyfile(self.elf, cache / "selected.elf")
        folder = nk_cli.bringup_capture_dir(self.root, disc)
        folder.mkdir(parents=True)
        for data in (1, 2):
            piece = capture({DATA: data, DATA + 16: 0x03E00008})
            (folder / code_capture.capture_file_name(piece)).write_bytes(code_capture.capture_bytes(piece))
        with mock.patch.object(codegen, "capture_outcomes", wraps=codegen.capture_outcomes) as review:
            nk_cli._review_play(self.root, disc)
        review.assert_called_once()
        self.assertIn(DATA + 16, dict(review.call_args.args[1].functions))
        self.assertTrue((folder.parent / "rebuild").is_file())

    def test_three_snapshots_must_agree_on_later_code(self):
        self.piece_main()
        addr = DATA + 16
        words = {addr: 0x03E00008, addr + 4: 0x24020001}
        main, _, _ = self.build_pieces(capture(words), capture(words | {addr + 4: 0x24020002}),
                                       capture(words | {DATA: 1}, target=addr))
        self.assertEqual(main.count("sr_module_code_register("), 2)

    def test_table_needs_a_known_neighbour_and_complete_body(self):
        self.piece_main()
        leaf, table = DATA + 16, DATA + 64
        good = {table: TARGET, table + 4: leaf, leaf: 0x03E00008, leaf + 4: 0}
        for case, fault in (("valid", {}), ("unknown", {table: DATA}), ("isolated", {table: 0}),
                            ("unaligned", {table + 4: leaf + 1}), ("no return", {leaf: 0}),
                            ("reserved", {leaf + 4: 0x68000000}), ("jump", {leaf + 4: 0x03E00008}),
                            ("refused neighbour", {TARGET: 0x68000000}),
                            ("neighbour refused by emitter", {TARGET: 0x40000008}),
                            ("call refused by emitter", {TARGET + 8: 0x40000008}),
                            ("slot refused by emitter", {TARGET + 12: 0x40000008}),
                            ("neighbour refused later", {TARGET + 4: 0x68000000}),
                            ("release", {leaf + 4: 0x27BD0010})):
            with self.subTest(case=case):
                _, chunks, err = self.build_pieces(capture(good | fault))
                if "by emitter" in case:
                    self.assertIn(f"captured target 0x{TARGET:08x} has no translation", err)
                self.assertEqual(f"void m0_{leaf:08x}(" in chunks, not fault)

    def test_paired_table_checks_both_zero_words(self):
        self.piece_main()
        leaf, table = DATA + 16, DATA + 64
        words = {leaf: 0x03E00008, table: leaf, table + 8: TARGET}
        for offset in (None, 4, 12):
            with self.subTest(offset=offset):
                fault = {} if offset is None else {table + offset: 1}
                _, chunks, _ = self.build_pieces(capture(words | fault))
                self.assertEqual(f"void m0_{leaf:08x}(" in chunks, not fault)

    def test_merge_compares_both_bodies_in_overlapping_windows(self):
        self.piece_main()
        other = DATA + 16
        words = {other: 0x03E00008, other + 4: 0x24020001}
        for change, count in (({DATA: 1}, 1), ({LEAF: 0x24820031}, 2), ({other + 4: 0}, 2)):
            with self.subTest(change=change):
                main, chunks, _ = self.build_pieces(
                    capture(words, size=0xA00), capture(words | change, target=other,
                                                       load=LOAD + 4, size=WINDOW - 4))
                self.assertEqual(main.count("sr_module_code_register("), count)
                self.assertIn(f"void m{count - 1}_{other:08x}(", chunks)
                self.assertIn(f"void m0_{TARGET:08x}(", chunks)

    def test_changed_table_does_not_lose_a_proven_method(self):
        self.piece_main()
        addr = DATA + 16
        words = {addr: 0x03E00008, addr + 4: 0x24020001}
        main, chunks, _ = self.build_pieces(
            capture(words), capture(words | {DATA + 64: TARGET, DATA + 68: addr}))
        self.assertEqual(main.count("sr_module_code_register("), 1)
        self.assertIn(f"void m0_{addr:08x}(", chunks)

    def test_jump_in_a_delay_slot_is_no_call(self):
        addr = DATA + 16
        for offset in (0, 4):
            with self.subTest(offset=offset):
                self.piece_main()
                blob = bytearray(self.elf.read_bytes())
                struct.pack_into("<I", blob, Elf(blob).segments[0]["off"] + offset,
                                 0x08000000 | (addr >> 2))
                self.elf.write_bytes(blob)
                _, chunks, _ = self.build_pieces(capture({addr: 0x03E00008}))
                self.assertEqual(f"void m0_{addr:08x}(" in chunks, offset == 0)

    def test_gap_needs_a_traced_call(self):
        # #6296, Chinatown Wars. A gap alone tells us nothing about its contents.
        base = 0x08804400
        for target in (base + 8, base + 32):
            with self.subTest(target=target):
                self.piece_main(target, slots=())
                piece = code_capture.Capture(base, base, CALLER_PC, RA,
                                             struct.pack("<4I", 0x03E00008, 0, 0x03E00008, 0))
                main, chunks, _ = self.build_pieces(piece)
                self.assertNotIn("sr_capture_slots", main)
                self.assertEqual("void m0_08804408(" in chunks, target == base + 8)

    def test_codegen_translates_and_registers_a_capture_folder(self):
        folder = self.root / "captures"
        folder.mkdir()
        (folder / "one.nkcap").write_bytes(code_capture.capture_bytes(capture()))
        status, err, out_c = self.run_codegen(f"--code-capture={folder}")
        self.assertEqual(status, 0, err)
        main_c = out_c.read_text(encoding="ascii")
        name = code_capture.group_captures([capture()])[0].name
        self.assertIn(f'"{name}"', main_c)
        self.assertIn("    sr_module_code_register(&sr_m0_code);", main_c)
        chunks = "".join(p.read_text(encoding="ascii")
                         for p in self.root.glob("game_recomp_*.c"))
        self.assertIn(f"void m0_{TARGET:08x}(CpuState *s) {{", chunks)
        self.assertNotIn(f"sr_register(0x{TARGET:08x}u", chunks,
                         "a capture is reached through its descriptor only")

    def test_without_captures_the_output_is_unchanged(self):
        # With no capture, the emitted main file and every chunk are byte-equal
        # to a run given an empty capture folder: the option adds nothing.
        empty = self.root / "empty-captures"
        empty.mkdir()
        outputs = []
        for label, options in (("plain", ()), ("empty", (f"--code-capture={empty}",))):
            out_dir = self.root / label
            out_dir.mkdir()
            status, err, out_c = self.run_codegen(*options, out_dir=out_dir)
            self.assertEqual(status, 0, err)
            self.assertNotIn("code_capture_", out_c.read_text(encoding="ascii"))
            files = {path.name: path.read_bytes()
                     for path in sorted(out_dir.glob("game_recomp*.c"))}
            self.assertIn("game_recomp.c", files)
            self.assertTrue(any(name != "game_recomp.c" for name in files), files.keys())
            outputs.append(files)
        self.assertEqual(outputs[0].keys(), outputs[1].keys())
        for name in outputs[0]:
            self.assertEqual(outputs[0][name], outputs[1][name], name)

    def test_codegen_refuses_a_malformed_capture(self):
        bad = self.root / "bad.nkcap"
        bad.write_bytes(b"NKCODE01" + bytes(4))
        status, err, _ = self.run_codegen(f"--code-capture={bad}")
        self.assertEqual(status, 2)
        self.assertIn("codegen: bad.nkcap: shorter than the 32-byte header", err)


if __name__ == "__main__":
    unittest.main()
