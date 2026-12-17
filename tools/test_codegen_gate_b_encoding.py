# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2025-2026 the psp-recomp authors
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Regression tests for Gate B ISA purity: every Allegrex instruction-under-test
must be emitted as a raw PSP word, and the compiled ELF must contain no accidental
generic MIPS32 SPECIAL2 arithmetic encodings.

2026-07-19. The previous Gate B design relied on `-march=24kc` to choose Allegrex
encodings. That is wrong: generic MIPS32 SPECIAL2 uses different funct values for
madd-family and clz/clo. This module verifies that the synthetic Gate B design
uses explicit raw .word encodings and that the compiled ELF matches.
"""

import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
if str(REPO / "tools") not in sys.path:
    sys.path.insert(0, str(REPO / "tools"))

import codegen
import scratch_dir
GCC = shutil.which("gcc") or shutil.which("cc")


def gen_microtest(out_c, extra=2, groups=None):
    # A fresh checkout has no build/ yet (CI creates it only after this suite runs).
    Path(out_c).parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(
        [sys.executable, str(REPO / "tools" / "gen_microtest.py"),
         str(out_c), str(extra), "--groups", groups or "allegrex"],
        check=True, cwd=REPO,
    )


def compile_elf(src, out_elf, march="r4000"):
    subprocess.run(
        ["mipsel-linux-gnu-gcc", "-nostdlib", "-static", "-Ttext=0x08900000",
         f"-march={march}", "-mabi=32", "-Ibuild", "-o", str(out_elf), str(src)],
        check=True, cwd=REPO,
    )


def find_symbol_address(elf_path, sym_name):
    import struct
    from analyze import Elf
    elf = Elf(elf_path)
    symtab = elf.sec(".symtab")
    strtab = elf.sec(".strtab")
    if not symtab or not strtab:
        return None
    d = elf.data
    for i in range(symtab["size"] // symtab["entsz"]):
        o = symtab["off"] + i * symtab["entsz"]
        st_name, st_value, st_size, st_info, st_other, st_shndx = struct.unpack("<IIIBBH", d[o:o + 16])
        e = strtab["off"] + st_name
        name = d[e:d.find(b"\x00", e)].decode("ascii", "replace")
        if name == sym_name:
            return st_value
    return None


def read_text_section(elf):
    """Return the raw .text bytes from a MIPS ELF.

    objcopy does not write to stdout for "-": it creates a literal file named
    "-" and the pipe stays empty, which made every word-scanning audit below
    iterate over zero instructions. Extract to a real temp file instead.
    """
    with tempfile.TemporaryDirectory(prefix="gateb_text_") as tmp:
        out = Path(tmp) / "text.bin"
        subprocess.run(
            ["mipsel-linux-gnu-objcopy", "-O", "binary", "-j", ".text", str(elf), str(out)],
            check=True, capture_output=True, cwd=REPO,
        )
        return out.read_bytes()


def disassemble_words(data):
    """Yield (pc, word) for each 4-byte instruction in the raw .text."""
    for i in range(0, len(data) - 3, 4):
        pc = 0x08900000 + i
        word = int.from_bytes(data[i:i+4], "little")
        yield pc, word


def _special3(rs, rt, rd, sa, funct):
    """An Allegrex SPECIAL3 (opcode 0x1F) R-type word built from its fields."""
    return (0x1F << 26) | (rs << 21) | (rt << 16) | (rd << 11) | (sa << 6) | funct


# The (pos, size) pairs gen_microtest emits for ext ($t1 <- $t0) and ins
# ($t2 <- $t1).
GATE_B_EXT_FIELDS = ((0, 8), (4, 8), (8, 16), (0, 32), (16, 16), (3, 5), (12, 8), (20, 4))
GATE_B_INS_FIELDS = ((0, 8), (8, 8), (4, 12), (0, 1), (8, 4), (16, 8), (24, 4))

# Generic MIPS32 SPECIAL2 (opcode 0x1C) functs that must never stand in for an
# Allegrex SPECIAL instruction in the Gate B ELF.
GENERIC_SPECIAL2_MULTIPLY_FUNCTS = frozenset({0x00, 0x01, 0x02, 0x04, 0x05})
GENERIC_SPECIAL2_COUNT_FUNCTS = frozenset({0x20, 0x21})


def _field_mask(pos, size):
    return ((1 << size) - 1) << pos


class TestAllegrexEncoderHelpers(unittest.TestCase):
    """The raw words Gate B emits, built from their documented fields, decode
    through codegen to the operation and registers the field layout names."""

    def _stmt(self, word):
        stmt, _, _ = codegen.effect(0x08900000, word)
        return stmt

    def test_max_min_opcode0_funct2C_2D(self):
        self.assertEqual(
            self._stmt(0x0109502C),
            "s->r[10] = ({int32_t _x=(int32_t)s->r[8],_y=(int32_t)s->r[9]; "
            "(uint32_t)(_x>_y?_x:_y);});",
        )
        self.assertEqual(
            self._stmt(0x0109502D),
            "s->r[10] = ({int32_t _x=(int32_t)s->r[8],_y=(int32_t)s->r[9]; "
            "(uint32_t)(_x<_y?_x:_y);});",
        )

    def test_ext_rd_field_is_size_minus_1(self):
        for pos, size in GATE_B_EXT_FIELDS:
            with self.subTest(pos=pos, size=size):
                word = _special3(8, 9, size - 1, pos, 0x00)
                self.assertEqual(
                    self._stmt(word),
                    f"s->r[9] = ((s->r[8] >> {pos}) & 0x{(1 << size) - 1:x}u);",
                )

    def test_ins_msb_field_is_pos_plus_size_minus_1(self):
        for pos, size in GATE_B_INS_FIELDS:
            with self.subTest(pos=pos, size=size):
                word = _special3(9, 10, pos + size - 1, pos, 0x04)
                mask = _field_mask(pos, size)
                self.assertEqual(
                    self._stmt(word),
                    f"s->r[10] = ((s->r[10] & ~0x{mask:x}u) | "
                    f"((s->r[9] << {pos}) & 0x{mask:x}u));",
                )

    def test_bshfl_sub_ops_decode_to_their_operation(self):
        cases = (
            (0x02, 10, "s->r[10] = (((s->r[8] & 0x00FF00FFu) << 8) | "
                       "((s->r[8] >> 8) & 0x00FF00FFu));"),  # wsbh
            (0x03, 11, "s->r[11] = (((s->r[8] & 0x000000FFu) << 24) | "
                       "((s->r[8] & 0x0000FF00u) << 8) | ((s->r[8] & 0x00FF0000u) >> 8) | "
                       "((s->r[8] & 0xFF000000u) >> 24));"),  # wsbw
            (0x10, 12, "s->r[12] = ((uint32_t)(int32_t)(int8_t)s->r[8]);"),  # seb
            (0x18, 13, "s->r[13] = ((uint32_t)(int32_t)(int16_t)s->r[8]);"),  # seh
            (0x14, 14, "s->r[14] = sr_bitrev(s->r[8]);"),  # bitrev
        )
        for sub, rd, expected in cases:
            with self.subTest(sub=sub):
                self.assertEqual(self._stmt(_special3(0, 8, rd, sub, 0x20)), expected)


class TestGateBSourceUsesRawWords(unittest.TestCase):
    """The generated Gate B C source must contain .word for every Allegrex-specific
    instruction-under-test and must not contain assembler mnemonics for them."""

    @classmethod
    def setUpClass(cls):
        cls._tmp = tempfile.TemporaryDirectory(prefix="nk_gate_b_src_")
        cls.src = Path(cls._tmp.name) / "microtest_b_isa_check.c"
        gen_microtest(cls.src, 2, "allegrex")
        cls.text = cls.src.read_text(encoding="ascii")

    @classmethod
    def tearDownClass(cls):
        if hasattr(cls, "_tmp") and cls._tmp is not None:
            cls._tmp.cleanup()

    def _assert_no_assembler_mnemonics(self, mnemonics):
        for m in mnemonics:
            self.assertNotIn(m, self.text,
                             f"Gate B source contains assembler mnemonic '{m}' instead of raw .word")

    def test_madd_family_are_raw_words(self):
        self.assertIn(".word 0x014B001C", self.text)
        self.assertIn(".word 0x014B001D", self.text)
        self.assertIn(".word 0x014B002E", self.text)
        self.assertIn(".word 0x014B002F", self.text)
        self._assert_no_assembler_mnemonics(["madd", "maddu", "msub", "msubu"])

    def test_clz_clo_are_raw_words(self):
        self.assertIn(".word 0x01005016", self.text)
        self.assertIn(".word 0x01005017", self.text)
        self._assert_no_assembler_mnemonics(["clz", "clo"])

    def test_ext_ins_are_raw_words(self):
        for pos, size in GATE_B_EXT_FIELDS:
            word = _special3(8, 9, size - 1, pos, 0x00)
            self.assertIn(f".word 0x{word:08X}", self.text, ("ext", pos, size))
        for pos, size in GATE_B_INS_FIELDS:
            word = _special3(9, 10, pos + size - 1, pos, 0x04)
            self.assertIn(f".word 0x{word:08X}", self.text, ("ins", pos, size))
        self._assert_no_assembler_mnemonics(["ext ", "ins "])

    def test_bitbyte_ops_are_raw_words(self):
        self.assertIn(".word 0x7C0850A0", self.text) # wsbh
        self.assertIn(".word 0x7C0858E0", self.text) # wsbw
        self.assertIn(".word 0x7C086420", self.text) # seb
        self.assertIn(".word 0x7C086E20", self.text) # seh
        self.assertIn(".word 0x7C087520", self.text) # bitrev
        self._assert_no_assembler_mnemonics(["wsbh", "wsbw", "seb", "seh", "bitrev"])

    def test_max_min_are_raw_words(self):
        self.assertIn(".word 0x0109502C", self.text)
        self.assertIn(".word 0x0109502D", self.text)
        self._assert_no_assembler_mnemonics(["max ", "min "])


class TestGateBElfEncodingAudit(unittest.TestCase):
    """Compiled Gate B ELF must contain the expected raw PSP Allegrex words and
    must NOT contain generic MIPS32 SPECIAL2 arithmetic encodings for instructions
    that are supposed to be Allegrex SPECIAL."""

    @classmethod
    def setUpClass(cls):
        if not _HAS_MIPS_GCC:
            raise unittest.SkipTest("mipsel-linux-gnu-gcc not available")
        cls._tmp = tempfile.TemporaryDirectory(prefix="nk_gate_b_elf_")
        cls.src = Path(cls._tmp.name) / "microtest_b_audit.c"
        cls.elf = Path(cls._tmp.name) / "microtest_b_audit.elf"
        gen_microtest(cls.src, 2, "allegrex")
        compile_elf(cls.src, cls.elf, march="r4000")
        cls.text_data = read_text_section(cls.elf)

    @classmethod
    def tearDownClass(cls):
        if hasattr(cls, "_tmp") and cls._tmp is not None:
            cls._tmp.cleanup()

    def _collect_words(self):
        words = []
        for pc, w in disassemble_words(self.text_data):
            words.append((pc, w))
        return words

    def test_madd_is_special_not_special2(self):
        for _, w in self._collect_words():
            if (w >> 26) == 0x00 and (w & 0x3F) == 0x1C:
                return  # found correct PSP madd
        self.fail("No Allegrex madd (opcode=0, funct=0x1C) found in Gate B ELF")

    def _assert_no_special2(self, functs):
        for pc, w in self._collect_words():
            if (w >> 26) & 0x3F == 0x1C and w & 0x3F in functs:
                self.fail(f"Found generic SPECIAL2 word 0x{w:08x} (funct=0x{w & 0x3F:02x}) "
                          f"at pc=0x{pc:08x}")

    def test_no_generic_special2_madd(self):
        # madd, maddu, mul, msub, msubu on any registers.
        self._assert_no_special2(GENERIC_SPECIAL2_MULTIPLY_FUNCTS)

    def test_no_generic_special2_clz(self):
        # clz and clo on any registers.
        self._assert_no_special2(GENERIC_SPECIAL2_COUNT_FUNCTS)

    def test_termination_is_explicit_syscall(self):
        exit_stub_addr = find_symbol_address(self.elf, "exit_stub")
        if exit_stub_addr is None:
            self.fail("Could not find 'exit_stub' symbol in Gate B ELF")
        
        words_dict = {pc: w for pc, w in self._collect_words()}
        
        found_syscall = False
        found_pc = None
        found_w = None
        for offset in range(0, 16, 4):
            pc = exit_stub_addr + offset
            w = words_dict.get(pc)
            if w is not None:
                if (w >> 26) == 0 and (w & 0x3F) == 0x0C:
                    found_syscall = True
                    found_pc = pc
                    found_w = w
                    break
        
        self.assertTrue(found_syscall, f"No syscall instruction found in exit_stub at 0x{exit_stub_addr:08x}")
        code = (found_w >> 6) & 0xFFFFF
        self.assertEqual(code, 0x210c, f"exit syscall in exit_stub at 0x{found_pc:08x} has code 0x{code:x}, want 0x210c")


class TestSyscallTranslation(unittest.TestCase):
    """Codegen-only: needs no MIPS cross toolchain."""

    def test_syscall_translations_are_not_collapsed(self):
        # syscall 0x123 -> op = (0x123 << 6) | 0x0C = 0x48CC
        stmt1, _, _ = codegen.effect(0, 0x48CC)
        # syscall 0x456 -> op = (0x456 << 6) | 0x0C = 0x1158C
        stmt2, _, _ = codegen.effect(0, 0x1158C)
        # Match the code argument only: sr_raw_syscall also takes the pc.
        self.assertIn("sr_raw_syscall(s, 291u", stmt1)   # 0x123 = 291
        self.assertIn("sr_raw_syscall(s, 1110u", stmt2)  # 0x456 = 1110
        self.assertNotEqual(stmt1, stmt2)


class TestGateBForgedBranchEncoding(unittest.TestCase):
    """The static gate must refuse invalid branch encodings (e.g. forged rt field
    on blez/bgtz/blezl/bgtzl) even at immediate-field signed edges."""

    def test_static_gate_refuses_forged_branch_encoding_at_signed_edge(self):
        import analyze
        # 0x18218000: blez with rs=1, rt=1 (invalid/forged non-zero rt), imm=0x8000 (-32768)
        forged_blez = 0x18218000
        self.assertIsNone(analyze.branch_target(0x08900000, forged_blez))
        self.assertFalse(codegen.is_cond_branch(forged_blez))
        with self.assertRaises(codegen.Unsupported):
            codegen.effect(0x08900000, forged_blez)


class TestReversedInsField(unittest.TestCase):
    def test_ins_with_msb_below_lsb_is_unsupported_not_a_crash(self):
        # ins rt=2, rs=3, msb=3, lsb=8: msb < lsb is UNPREDICTABLE in MIPS32 Release 2.
        word = (0x1F << 26) | (3 << 21) | (2 << 16) | (3 << 11) | (8 << 6) | 0x04
        with self.assertRaisesRegex(codegen.Unsupported, "INS with msb 3 below lsb 8"):
            codegen.effect(0x08900000, word)
        # The single-bit form (msb == lsb) still translates.
        single = (0x1F << 26) | (3 << 21) | (2 << 16) | (8 << 11) | (8 << 6) | 0x04
        stmt, _, _ = codegen.effect(0x08900000, single)
        self.assertIn("0x100u", stmt)


class TestAllegrexSemantics(unittest.TestCase):
    """Semantic verification of generated Allegrex instruction C code via host GCC."""

    def _run_snippet(self, stmt, init_regs, opt="-O0"):
        src = """
#include <stdint.h>
#include <stdio.h>
struct CpuState { uint32_t r[32]; };
int main(void) {
    struct CpuState state = {0};
"""
        for reg, val in init_regs.items():
            src += f"    state.r[{reg}] = 0x{val:08x}u;\n"
        src += f"    {stmt}\n"
        src += """    return 0;
}
"""
        with scratch_dir.TemporaryDirectory() as td:
            c_path = Path(td) / "snippet.c"
            exe_path = Path(td) / ("snippet.exe" if sys.platform == "win32" else "snippet")
            c_path.write_text(src)
            subprocess.run([GCC, opt, "-std=c11", "-o", str(exe_path), str(c_path)],
                            check=True, capture_output=True, text=True)
            subprocess.run([str(exe_path)], check=True, capture_output=True, text=True)

    def _run_snippet_printf(self, stmt, init_regs, fmt_expr, opt="-O0", print_reg=10):
        src = """
#include <stdint.h>
#include <stdio.h>
struct CpuState { uint32_t r[32]; };
int main(void) {
    struct CpuState state = {0};
    struct CpuState *s = &state;
"""
        for reg, val in init_regs.items():
            src += f"    s->r[{reg}] = 0x{val & 0xFFFFFFFF:08x}u;\n"
        src += f"    {stmt}\n"
        src += f'    printf("{fmt_expr}\\n", s->r[{print_reg}]);\n'
        src += """    return 0;
}
"""
        with scratch_dir.TemporaryDirectory() as td:
            c_path = Path(td) / "snippet.c"
            exe_path = Path(td) / ("snippet.exe" if sys.platform == "win32" else "snippet")
            c_path.write_text(src)
            result = subprocess.run([GCC, opt, "-std=c11", "-o", str(exe_path), str(c_path)],
                            capture_output=True, text=True)
            if result.returncode != 0:
                self.fail(f"gcc failed: {result.stderr}\nGenerated source:\n{src}")
            out = subprocess.run([str(exe_path)], capture_output=True, text=True, check=True)
            return out.stdout.strip()

    @unittest.skipUnless(GCC, "TOOLCHAIN_MISSING: no host C compiler on PATH")
    def test_max_signed_semantics(self):
        cases = [
            (0, 1, 1), (-1, 0, 0), (0x80000000, 0x7FFFFFFF, 0x7FFFFFFF),
            (5, -3, 5), (7, 7, 7), (0xFFFFFFFF, 0x00000001, 1),
        ]
        for a, b, expected in cases:
            with self.subTest(a=f"0x{a:08x}", b=f"0x{b:08x}"):
                stmt, _, _ = codegen.effect(0, (0 << 26) | (8 << 21) | (9 << 16) | (10 << 11) | (0 << 6) | 0x2C)
                got = self._run_snippet_printf(stmt, {8: a, 9: b}, "%u", print_reg=10)
                self.assertEqual(int(got), expected)

    @unittest.skipUnless(GCC, "TOOLCHAIN_MISSING: no host C compiler on PATH")
    def test_min_signed_semantics(self):
        cases = [
            (0, 1, 0), (-1, 0, -1), (0x80000000, 0x7FFFFFFF, -2147483648),
            (5, -3, -3), (7, 7, 7), (0xFFFFFFFF, 0x00000001, -1),
        ]
        for a, b, expected in cases:
            with self.subTest(a=f"0x{a:08x}", b=f"0x{b:08x}"):
                stmt, _, _ = codegen.effect(0, (0 << 26) | (8 << 21) | (9 << 16) | (10 << 11) | (0 << 6) | 0x2D)
                got = self._run_snippet_printf(stmt, {8: a, 9: b}, "%d", print_reg=10)
                self.assertEqual(int(got), expected)

    @unittest.skipUnless(GCC, "TOOLCHAIN_MISSING: no host C compiler on PATH")
    def test_ext_nonzero_positions(self):
        for pos, size, expected in [(4, 8, 0x67), (8, 16, 0x3456), (12, 8, 0x45)]:
            with self.subTest(pos=pos, size=size):
                stmt, _, _ = codegen.effect(0, (0x1F << 26) | (8 << 21) | (9 << 16) | ((size - 1) << 11) | (pos << 6) | 0x00)
                got = self._run_snippet_printf(stmt, {8: 0x12345678}, "%08x", print_reg=9)
                self.assertEqual(int(got, 16), expected)

    @unittest.skipUnless(GCC, "TOOLCHAIN_MISSING: no host C compiler on PATH")
    def test_ins_nonzero_positions(self):
        cases = [
            (8, 8, 0x1234ABCD, 0x12345678, 0x1234CD78),
            (4, 12, 0x1234ABCD, 0x12345678, 0x1234BCD8),
            (0, 8, 0x1234ABCD, 0x12345678, 0x123456CD),
            # Insert A5 in bits 5..12. Keep the set bits on both sides.
            (5, 8, 0xFF00FFA5, 0xA5A55A5B, 0xA5A554BB),
        ]
        for pos, size, source, dest, expected in cases:
            with self.subTest(pos=pos, size=size):
                msb = pos + size - 1
                stmt, _, _ = codegen.effect(0, (0x1F << 26) | (9 << 21) | (10 << 16) | (msb << 11) | (pos << 6) | 0x04)
                got = self._run_snippet_printf(stmt, {9: source, 10: dest}, "%08x", print_reg=10)
                self.assertEqual(int(got, 16), expected)


def _check_mips_gcc():
    try:
        subprocess.run(
            ["mipsel-linux-gnu-gcc", "--version"],
            check=True, capture_output=True, cwd=REPO,
        )
        return True
    except (FileNotFoundError, subprocess.CalledProcessError):
        return False


_HAS_MIPS_GCC = _check_mips_gcc()


if __name__ == "__main__":
    unittest.main()
