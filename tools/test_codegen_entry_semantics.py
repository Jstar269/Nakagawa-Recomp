# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""End-to-end regressions for callable versus resume-entry codegen semantics.

The fixture is an owned, synthetic ELF32/MIPS executable.  Its callable owner
allocates a 0x70-byte frame and then reaches an interior entry which restores
that frame and returns.  Entering the interior PC directly therefore models a
real indirect resume with the owner's frame already active.
"""

from __future__ import annotations

import hashlib
from io import StringIO
import os
from pathlib import Path
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from types import SimpleNamespace
from typing import Any, ClassVar
import unittest
import unittest.mock


ROOT = Path(__file__).resolve().parent.parent
CODEGEN = ROOT / "tools" / "codegen.py"
CC = shutil.which("gcc")
sys.path.insert(0, str(ROOT / "tools"))
import analyze  # noqa: E402
import codegen  # noqa: E402
import entry_frame_balance  # noqa: E402
import scratch_dir  # noqa: E402
from makefile_text import read_makefile  # noqa: E402

OWNER = 0x00021AC0
RESUME = 0x00021C78
ADJACENT = 0x00021C88
TINY_LEAF = 0x00021C98
INDIRECT_CALLER = 0x00021CA0
TAIL_SOURCE = 0x00021CC0
TAIL_TARGET = 0x00021CD0
CALLER_SP = 0x00001000
FRAME_SIZE = 0x70


# The #855 TAIL transfer protocol, as the stand-in recomp.h below declares it and the
# stand-in harnesses implement it: the same slot, drain and first-restore-wins rule as
# src/rt/recomp.h and src/rt/guest_interp.c, with the stand-in dispatch() running a
# computed target to completion. The header also stands in for the entry host-stack check
# of bodies that make direct calls (#855): these harnesses run no scheduler or guest fiber,
# where the production check has nothing to bound either. A computed jr/jalr to 0 stops the
# run, as sr_null_code_pointer does (#1375).
_TAIL_PROTOCOL_HEADER = """\
#define SR_CODE_POINTER(s, target, transfer_pc) \\
    do { (void)(s); (void)(transfer_pc); if ((target) == 0u) __builtin_trap(); } while (0)
typedef void (*TestBodyFn)(CpuState *);
int sr_aot_return_boundary_begin(CpuState *s, uint32_t resume_pc,
                                 uint32_t call_pc, uint32_t has_resume_pc);
int sr_aot_return_boundary_end(CpuState *s);
#define SR_AOT_RETURN_CAPTURE(s, target) ((void)(s), (void)(target))
void sr_tail_record(CpuState *s, uint32_t target, TestBodyFn fn,
                    uint32_t restore_sp, uint32_t owes_restore);
void sr_tail_drain(CpuState *s);
#define SR_TAIL_DRAIN(s) sr_tail_drain(s)
#define SR_HOST_STACK_CHECK(entry) ((void)(entry))
"""
_TAIL_PROTOCOL_IMPL = """\
int sr_aot_return_boundary_begin(CpuState *s, uint32_t resume_pc,
                                 uint32_t call_pc, uint32_t has_resume_pc) {
    (void)s; (void)resume_pc; (void)call_pc; (void)has_resume_pc; return 0;
}
int sr_aot_return_boundary_end(CpuState *s) {
    (void)s; return 0;
}
static struct {
    TestBodyFn fn; CpuState *state; uint32_t target, restore_sp; int pending, owes;
} test_tail;
void sr_tail_record(CpuState *s, uint32_t target, TestBodyFn fn,
                    uint32_t restore_sp, uint32_t owes_restore) {
    if (test_tail.pending) abort();
    test_tail.fn = fn; test_tail.state = s; test_tail.target = target;
    test_tail.restore_sp = restore_sp; test_tail.owes = owes_restore != 0u;
    test_tail.pending = 1;
}
void sr_tail_drain(CpuState *s) {
    uint32_t chain_sp = 0u;
    int restores = 0;
    while (test_tail.pending) {
        TestBodyFn fn = test_tail.fn;
        uint32_t target = test_tail.target;
        if (test_tail.state != s) abort();
        if (test_tail.owes && !restores) { chain_sp = test_tail.restore_sp; restores = 1; }
        test_tail.pending = 0;
        if (fn) fn(s); else dispatch(s, target);
    }
    if (restores) s->r[29] = chain_sp;
}
"""


def _synthetic_elf(
    words: dict[int, int],
    entry: int,
    pointers=(),
    e_type: int = 2,
    reloc_section: int | None = None,
) -> bytes:
    """Build a minimal ELF32/MIPS with executable .text and pointer-bearing .data.

    `e_type` selects the ELF class (default ET_EXEC). `reloc_section`, when
    given, adds an empty relocation section of that section type (SHT_REL=9
    for the -Wl,-q PSPDEV form, or SHT_PSP_RELA=0x700000a0), which is the
    signal that the input still needs rebasing at a nonzero base.
    """
    lo = min(words)
    hi = max(words) + 4
    text_size = hi - lo
    data_addr = (hi + 0xFF) & ~0xFF
    segment = bytearray(data_addr - lo + 4 * len(pointers))
    for addr, word in words.items():
        struct.pack_into("<I", segment, addr - lo, word & 0xFFFFFFFF)
    for index, pointer in enumerate(pointers):
        struct.pack_into("<I", segment, data_addr - lo + index * 4, pointer)

    data_off = 0x100
    shstr = b"\0.text\0.data\0.shstrtab\0"
    shstr_off = data_off + len(segment)
    shoff = (shstr_off + len(shstr) + 3) & ~3
    section_count = 4 if reloc_section is None else 5
    total = shoff + section_count * 40
    blob = bytearray(total)
    ident = b"\x7fELF" + bytes([1, 1, 1, 0]) + b"\0" * 8
    blob[:52] = ident + struct.pack(
        "<HHIIIIIHHHHHH",
        e_type, 8, 1, entry, 52, shoff, 0x50001000,
        52, 32, 1, 40, section_count, 3,
    )
    blob[52:84] = struct.pack(
        "<8I", 1, data_off, lo, lo, len(segment), len(segment), 7, 0x1000
    )
    blob[data_off:data_off + len(segment)] = segment
    blob[shstr_off:shstr_off + len(shstr)] = shstr
    sections = [
        (0, 0, 0, 0, 0, 0, 0, 0, 0, 0),
        (1, 1, 6, lo, data_off, text_size, 0, 0, 4, 0),
        (7, 1, 3, data_addr, data_off + data_addr - lo, 4 * len(pointers), 0, 0, 4, 0),
        (13, 3, 0, 0, shstr_off, len(shstr), 0, 0, 1, 0),
    ]
    if reloc_section is not None:
        sections.append((0, reloc_section, 8, 0, data_off, 0, 0, 0, 0, 0))
    for index, section in enumerate(sections):
        struct.pack_into("<10I", blob, shoff + index * 40, *section)
    return bytes(blob)


def _fixture_words() -> dict[int, int]:
    words = {
        OWNER: 0x27BDFF90,       # addiu sp, sp, -0x70
        OWNER + 4: 0xAFBF006C,   # sw ra, 0x6c(sp)
        OWNER + 8: 0x0C000000 | ((ADJACENT >> 2) & 0x03FFFFFF), # jal adjacent
        OWNER + 12: 0x00000000,  # nop
        RESUME: 0x8FBF006C,      # lw ra, 0x6c(sp)
        RESUME + 4: 0x27BD0070,  # addiu sp, sp, 0x70
        RESUME + 8: 0x03E00008,  # jr ra
        RESUME + 12: 0x00000000, # nop
        ADJACENT: 0x27BDFFF0,       # addiu sp, sp, -0x10
        ADJACENT + 4: 0x24020007,   # addiu v0, zero, 7
        ADJACENT + 8: 0x03E00008,   # jr ra
        ADJACENT + 12: 0x27BD0010,  # addiu sp, sp, 0x10
        TINY_LEAF: 0x03E00008,      # jr ra
        TINY_LEAF + 4: 0x00801021,  # addu v0, a0, zero
        INDIRECT_CALLER: 0x27BDFFF0,
        INDIRECT_CALLER + 4: 0xAFBF000C,
        INDIRECT_CALLER + 8: 0x3C190002,  # lui t9, 2
        INDIRECT_CALLER + 12: 0x37391C98, # ori t9, t9, 0x1c98
        INDIRECT_CALLER + 16: 0x0320F809, # jalr ra, t9
        INDIRECT_CALLER + 20: 0x24040009, # addiu a0, zero, 9
        INDIRECT_CALLER + 24: 0x8FBF000C,
        INDIRECT_CALLER + 28: 0x03E00008,
        INDIRECT_CALLER + 32: 0x27BD0010,
        TAIL_SOURCE: 0x3C190002,       # lui t9, 2
        TAIL_SOURCE + 4: 0x37391CD0,   # ori t9, t9, 0x1cd0
        TAIL_SOURCE + 8: 0x03200008,   # jr t9 (non-linking tail transfer)
        TAIL_SOURCE + 12: 0x00000000,
        TAIL_TARGET: 0x2402000B,       # addiu v0, zero, 11
        TAIL_TARGET + 4: 0x03E00008,
        TAIL_TARGET + 8: 0x00000000,
    }
    # Owned padding is deliberately executable so the owner's natural path
    # reaches the same resume region without introducing another boundary.
    for addr in range(OWNER + 16, RESUME, 4):
        words[addr] = 0
    return words


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: gcc is required for the generated-C execution regression")
class EntrySemanticsPipelineTests(unittest.TestCase):
    def test_indirect_resume_preserves_guest_epilogue_sp(self):
        assert CC is not None
        with scratch_dir.TemporaryDirectory(prefix="entry_semantics_") as tmp:
            work = Path(tmp)
            elf = work / "entry_semantics.elf"
            generated = work / "entry_semantics.c"
            elf.write_bytes(_synthetic_elf(
                _fixture_words(), OWNER,
                pointers=(TINY_LEAF, INDIRECT_CALLER, TAIL_SOURCE, TAIL_TARGET),
            ))

            env = dict(os.environ)
            result = subprocess.run(
                [sys.executable, str(CODEGEN), str(elf), str(generated), "--profile=hst"],
                cwd=ROOT, env=env, capture_output=True, text=True,
            )
            self.assertEqual(result.returncode, 0, result.stderr + result.stdout)

            generated_chunks = "\n".join(
                path.read_text(encoding="ascii")
                for path in sorted(work.glob("entry_semantics_*.c"))
            )
            owner_start = generated_chunks.index(f"void f_{OWNER:08x}")
            owner_end = generated_chunks.index("\nvoid ", owner_start + 1)
            owner_body = generated_chunks[owner_start:owner_end]
            self.assertIn(f"0x{RESUME:08x}u", owner_body)
            self.assertNotIn(f"r_{RESUME:08x}(s)", owner_body)

            resume_start = generated_chunks.index(f"void r_{RESUME:08x}")
            resume_end = generated_chunks.index("\nvoid ", resume_start + 1)
            resume_body = generated_chunks[resume_start:resume_end]
            self.assertNotIn("_sp_entry", resume_body)
            self.assertIn(
                f"sr_register(0x{RESUME:08x}u, r_{RESUME:08x});",
                generated_chunks,
            )

            (work / "recomp.h").write_text(
                """\
#ifndef TEST_RECOMP_H
#define TEST_RECOMP_H
#include <stdint.h>
#define SR_CPUSTATE_ABI_VERSION 3u
typedef struct CpuState { uint32_t r[32]; uint32_t pc; } CpuState;
uint32_t test_mem_r32(uint32_t addr);
void test_mem_w32(uint32_t addr, uint32_t value);
#define MEM_R32(a) test_mem_r32((uint32_t)(a))
#define MEM_W32(a, v) test_mem_w32((uint32_t)(a), (uint32_t)(v))
#define MEM_W32_PC(a, v, pc) test_mem_w32((uint32_t)(a), (uint32_t)(v))
#define SR_YIELD(s, pc) ((void)0)
#define sr_begin(s, pc, op) ((void)0)
#define sr_note_stack_return(s) ((void)0)
#define sr_note_pc_read(s, link) ((void)0)
#define sr_end(s, addr, size) ((void)0)
void dispatch(CpuState *s, uint32_t target);
void dispatch_call(CpuState *s, uint32_t target, uint32_t resume_pc);
int dispatch_call_checked(CpuState *s, uint32_t target, uint32_t resume_pc);
void sr_register(uint32_t addr, void (*fn)(CpuState *));
void sr_exec_span_reset(void);
int sr_exec_span_register(uint32_t start, uint32_t end);
void sr_raw_syscall(CpuState *s, uint32_t code, uint32_t pc);
void sr_hle_call(CpuState *s, uint32_t nid);
void sr_syscall(CpuState *s, uint32_t nid);
void sr_unimplemented(uint32_t addr, const char *reason);
""" + _TAIL_PROTOCOL_HEADER + """#endif
""",
                encoding="ascii",
            )
            (work / "harness.c").write_text(
                f"""\
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "entry_semantics_funcs.h"
{_TAIL_PROTOCOL_IMPL}
static uint32_t mem[0x2000 / 4];
uint32_t test_mem_r32(uint32_t addr) {{ return mem[(addr & 0x1fffu) / 4u]; }}
void test_mem_w32(uint32_t addr, uint32_t value) {{ mem[(addr & 0x1fffu) / 4u] = value; }}
void sr_register(uint32_t addr, void (*fn)(CpuState *)) {{ (void)addr; (void)fn; }}
void sr_exec_span_reset(void) {{}}
int sr_exec_span_register(uint32_t start, uint32_t end) {{ (void)start; (void)end; return 1; }}
void sr_raw_syscall(CpuState *s, uint32_t code, uint32_t pc) {{ (void)s; (void)code; (void)pc; }}
void sr_hle_call(CpuState *s, uint32_t nid) {{ (void)s; (void)nid; }}
void sr_syscall(CpuState *s, uint32_t nid) {{ (void)s; (void)nid; }}
void sr_unimplemented(uint32_t addr, const char *reason) {{ (void)addr; (void)reason; abort(); }}
void dispatch(CpuState *s, uint32_t target) {{
    if (target == 0x{RESUME:08x}u) {{ r_{RESUME:08x}(s); sr_tail_drain(s); return; }}
    if (target == 0x{TINY_LEAF:08x}u) {{ f_{TINY_LEAF:08x}(s); sr_tail_drain(s); return; }}
    if (target == 0x{TAIL_TARGET:08x}u) {{ f_{TAIL_TARGET:08x}(s); sr_tail_drain(s); return; }}
    abort();
}}
void dispatch_call(CpuState *s, uint32_t target, uint32_t resume_pc) {{
    (void)resume_pc;
    dispatch(s, target);
}}
/* A generated call site's checked form: these stand-ins never abandon a caller. */
int dispatch_call_checked(CpuState *s, uint32_t target, uint32_t resume_pc) {{
    dispatch_call(s, target, resume_pc);
    return 0;
}}

int main(void) {{
    CpuState resumed = {{0}};
    resumed.r[29] = 0x{CALLER_SP - FRAME_SIZE:08x}u;
    test_mem_w32(0x{CALLER_SP - 4:08x}u, 0x12345678u);
    r_{RESUME:08x}(&resumed); sr_tail_drain(&resumed);

    CpuState called = {{0}};
    called.r[29] = 0x{CALLER_SP:08x}u;
    called.r[31] = 0x12345678u;
    f_{OWNER:08x}(&called); sr_tail_drain(&called);

    CpuState adjacent = {{0}};
    adjacent.r[29] = 0x{CALLER_SP:08x}u;
    f_{ADJACENT:08x}(&adjacent); sr_tail_drain(&adjacent);

    CpuState leaf = {{0}};
    leaf.r[4] = 5u;
    leaf.r[29] = 0x{CALLER_SP:08x}u;
    f_{TINY_LEAF:08x}(&leaf); sr_tail_drain(&leaf);

    CpuState indirect = {{0}};
    indirect.r[29] = 0x{CALLER_SP:08x}u;
    indirect.r[31] = 0x12345678u;
    f_{INDIRECT_CALLER:08x}(&indirect); sr_tail_drain(&indirect);

    CpuState tail = {{0}};
    tail.r[29] = 0x{CALLER_SP:08x}u;
    tail.r[31] = 0x12345678u;
    f_{TAIL_SOURCE:08x}(&tail); sr_tail_drain(&tail);

    printf("resume_sp=0x%08x owner_sp=0x%08x indirect_v0=%u tail_v0=%u\\n",
           resumed.r[29], called.r[29], indirect.r[2], tail.r[2]);
    return resumed.r[29] == 0x{CALLER_SP:08x}u
        && called.r[29] == 0x{CALLER_SP:08x}u
        && adjacent.r[29] == 0x{CALLER_SP:08x}u && adjacent.r[2] == 7u
        && leaf.r[29] == 0x{CALLER_SP:08x}u && leaf.r[2] == 5u
        && indirect.r[29] == 0x{CALLER_SP:08x}u && indirect.r[2] == 9u
        && tail.r[29] == 0x{CALLER_SP:08x}u && tail.r[2] == 11u ? 0 : 1;
}}
""",
                encoding="ascii",
            )
            chunks = sorted(work.glob("entry_semantics_*.c"))
            exe = work / "entry_semantics.exe"
            compiled = subprocess.run(
                [CC, "-std=c11", "-O0", "-I", str(work), str(work / "harness.c"),
                 str(generated), *(str(path) for path in chunks), "-lm", "-o", str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(compiled.returncode, 0, compiled.stderr + compiled.stdout)
            ran = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(ran.returncode, 0, ran.stderr + ran.stdout)
            self.assertIn(
                "resume_sp=0x00001000 owner_sp=0x00001000 indirect_v0=9 tail_v0=11",
                ran.stdout,
            )

    def test_direct_j_resume_dispatch_preserves_live_guest_sp(self):
        """The generalized direct-j rule reaches the real resume host entry.

        The owner jumps directly to its shared epilogue.  The analyzer must
        retain that target as an ``r_`` entry (not an ``f_`` boundary), and an
        indirect dispatch into it must let the guest epilogue restore the live
        frame rather than applying a synthetic entry-SP restore.
        """
        assert CC is not None
        owner = 0x00001000
        resume = 0x00001010
        caller_sp = 0x00001000
        frame = 0x20
        words = {
            owner: 0x27BDFFE0,             # addiu sp, sp, -0x20
            owner + 4: 0xAFAF001C,         # sw ra, 0x1c(sp)
            owner + 8: 0x08000404,         # j 0x1010
            owner + 12: 0x00000000,        # delay slot
            resume: 0x8FAF001C,            # lw ra, 0x1c(sp)
            resume + 4: 0x27BD0020,        # addiu sp, sp, 0x20
            resume + 8: 0x03E00008,        # jr ra
            resume + 12: 0x00000000,
        }
        with scratch_dir.TemporaryDirectory(prefix="direct_j_semantics_") as tmp:
            work = Path(tmp)
            elf = work / "direct_j_semantics.elf"
            generated = work / "direct_j_semantics.c"
            elf.write_bytes(_synthetic_elf(words, owner))
            env = dict(os.environ)
            result = subprocess.run(
                [sys.executable, str(CODEGEN), str(elf), str(generated), "--profile=hst"],
                cwd=ROOT, env=env, capture_output=True, text=True,
            )
            self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
            chunks = "\n".join(
                path.read_text(encoding="ascii")
                for path in sorted(work.glob("direct_j_semantics_*.c"))
            )
            self.assertIn(f"void r_{resume:08x}(CpuState *s)", chunks)
            self.assertNotIn(f"void f_{resume:08x}(CpuState *s)", chunks)
            self.assertIn(f"L_{resume:08x}:", chunks)
            self.assertNotIn(f"r_{resume:08x}(s);", chunks)
            resume_start = chunks.index(f"void r_{resume:08x}")
            resume_end = chunks.index("\nvoid ", resume_start + 1)
            self.assertNotIn("_sp_entry", chunks[resume_start:resume_end])
            self.assertIn(
                f"sr_register(0x{resume:08x}u, r_{resume:08x});", chunks
            )

            (work / "recomp.h").write_text(
                """\
#ifndef TEST_RECOMP_H
#define TEST_RECOMP_H
#include <stdint.h>
#define SR_CPUSTATE_ABI_VERSION 3u
typedef struct CpuState { uint32_t r[32]; uint32_t pc; } CpuState;
uint32_t test_mem_r32(uint32_t addr);
void test_mem_w32(uint32_t addr, uint32_t value);
#define MEM_R32(a) test_mem_r32((uint32_t)(a))
#define MEM_W32(a, v) test_mem_w32((uint32_t)(a), (uint32_t)(v))
#define MEM_W32_PC(a, v, pc) test_mem_w32((uint32_t)(a), (uint32_t)(v))
#define SR_YIELD(s, pc) ((void)0)
#define sr_begin(s, pc, op) ((void)0)
#define sr_note_stack_return(s) ((void)0)
#define sr_note_pc_read(s, link) ((void)0)
#define sr_end(s, addr, size) ((void)0)
void dispatch(CpuState *s, uint32_t target);
void sr_register(uint32_t addr, void (*fn)(CpuState *));
void sr_exec_span_reset(void);
int sr_exec_span_register(uint32_t start, uint32_t end);
void sr_raw_syscall(CpuState *s, uint32_t code, uint32_t pc);
void sr_hle_call(CpuState *s, uint32_t nid);
void sr_syscall(CpuState *s, uint32_t nid);
void sr_unimplemented(uint32_t addr, const char *reason);
""" + _TAIL_PROTOCOL_HEADER + """#endif
""",
                encoding="ascii",
            )
            (work / "harness.c").write_text(
                f"""\
#include <stdint.h>
#include <stdlib.h>
#include "direct_j_semantics_funcs.h"
{_TAIL_PROTOCOL_IMPL}static uint32_t mem[0x2000 / 4];
uint32_t test_mem_r32(uint32_t addr) {{ return mem[(addr & 0x1fffu) / 4u]; }}
void test_mem_w32(uint32_t addr, uint32_t value) {{ mem[(addr & 0x1fffu) / 4u] = value; }}
void sr_register(uint32_t addr, void (*fn)(CpuState *)) {{ (void)addr; (void)fn; }}
void sr_exec_span_reset(void) {{}}
int sr_exec_span_register(uint32_t start, uint32_t end) {{ (void)start; (void)end; return 1; }}
void sr_raw_syscall(CpuState *s, uint32_t code, uint32_t pc) {{ (void)s; (void)code; (void)pc; }}
void sr_hle_call(CpuState *s, uint32_t nid) {{ (void)s; (void)nid; }}
void sr_syscall(CpuState *s, uint32_t nid) {{ (void)s; (void)nid; }}
void sr_unimplemented(uint32_t addr, const char *reason) {{ (void)addr; (void)reason; abort(); }}
void dispatch(CpuState *s, uint32_t target) {{
    if (target == 0x{resume:08x}u) {{ r_{resume:08x}(s); sr_tail_drain(s); return; }}
    abort();
}}
int main(void) {{
    CpuState state = {{0}};
    state.r[29] = 0x{caller_sp - frame:08x}u;
    test_mem_w32(0x{caller_sp - 4:08x}u, 0x12345678u);
    dispatch(&state, 0x{resume:08x}u);
    return state.r[29] == 0x{caller_sp:08x}u ? 0 : 1;
}}
""",
                encoding="ascii",
            )
            compiled = subprocess.run(
                [CC, "-std=c11", "-O0", "-I", str(work), str(work / "harness.c"),
                 str(generated), *(str(path) for path in sorted(work.glob("direct_j_semantics_*.c"))),
                 "-lm", "-o", str(work / "direct_j_semantics.exe")],
                capture_output=True, text=True,
            )
            self.assertEqual(compiled.returncode, 0, compiled.stderr + compiled.stdout)
            ran = subprocess.run([str(work / "direct_j_semantics.exe")], capture_output=True, text=True)
            self.assertEqual(ran.returncode, 0, ran.stderr + ran.stdout)

    def test_direct_j_to_known_entry_is_tail_after_this_adjustment_slot(self):
        owner = 0x00001000
        target = 0x00001010
        words = {
            owner: (0x02 << 26) | ((target >> 2) & 0x03FFFFFF),  # j target
            owner + 4: 0x2484FFE0,                              # addiu a0,a0,-32
            owner + 8: 0x03E00008,                              # unreachable return
            owner + 12: 0x00000000,
            target: 0x00801021,                                 # addu v0,a0,zero
            target + 4: 0x03E00008,
            target + 8: 0x00000000,
        }
        with scratch_dir.TemporaryDirectory(prefix="known_j_tail_") as tmp:
            path = Path(tmp) / "known_j_tail.elf"
            path.write_bytes(_synthetic_elf(words, owner))
            elf = analyze.Elf(os.fspath(path))
            starts, ranges = analyze.analyze(elf)
            self.assertIn(target, starts, "the direct-j callee must be an analyzer-owned entry")
            body = "\n".join(codegen.emit_function(elf, owner, ranges, starts))
            slot = body.find("s->r[4] =")
            tail = body.find(f"sr_tail_record(s, 0x{target:08x}u,")
            self.assertGreaterEqual(slot, 0, body)
            self.assertGreaterEqual(tail, 0, body)
            self.assertLess(slot, tail, "the this-adjustment delay slot must run before the TAIL record")
            self.assertNotIn(f"goto L_{target:08x}", body,
                             "a known function entry must not be treated as an intra-function label")

    def test_untranslated_regimm_words_in_a_body_that_loads_sp_are_walked(self):
        """REGIMM words codegen does not translate, in a body that loads $sp (#2373).

        The frame walk (_sp_exit_walk) runs only for a body that loads $sp, or writes it from
        registers (#3576). It steps every
        word is_control() does not call a transfer, and every delay slot, through _frame_step,
        which asks _gpr_writes what the word writes. A trap or a transfer in a slot
        must still stop by name. A linking likely branch in its own right now runs.
        """
        owner = 0x00001000
        load_sp = (0x23 << 26) | (29 << 21) | (29 << 16) | 0x10        # lw sp,0x10(sp)
        cases = {
            "tlti a1,0x7253": ({owner + 4: 0x04AA7253, owner + 8: load_sp,
                                owner + 12: 0x03E00008, owner + 16: 0x00000000},
                               r"opcode 0x01 at 0x00001004"),
            "bgezall zero": ({owner + 4: 0x04130002, owner + 8: load_sp,
                              owner + 12: 0x03E00008, owner + 16: 0x00000000},
                             None),
            "bgezall zero in a jr slot": ({owner + 4: load_sp, owner + 8: 0x03E00008,
                                           owner + 12: 0x04130002},
                                          r"control in delay slot at 0x0000100c"),
        }
        for name, (body, refusal) in cases.items():
            words = {owner: 0x27BDFFE0, **body}                         # addiu sp,sp,-0x20
            with self.subTest(name), scratch_dir.TemporaryDirectory(prefix="sp_regimm_") as tmp:
                path = Path(tmp) / "sp_regimm.elf"
                path.write_bytes(_synthetic_elf(words, owner))
                elf = analyze.Elf(os.fspath(path))
                starts, ranges = analyze.analyze(elf)
                self.assertIn(owner, starts)
                if refusal is None:
                    self.assertIn("if (_c)", "\n".join(codegen.emit_function(elf, owner, ranges, starts)))
                else:
                    with self.assertRaisesRegex(codegen.Unsupported, refusal):
                        codegen.emit_function(elf, owner, ranges, starts)

    def test_an_unsupported_body_leaves_no_sp_load_checks_behind(self):
        """An Unsupported raised mid-body clears the body's run-time $sp checks (#1935).

        F loads $sp from its frame below where it was, a load the frame walk does not own, so
        its emission checks the load (_sp_load_check). delay_slot_lines reads that set from
        callers outside emit_function too (form_sweep, the codegen unit tests); a set left
        over from a failed body would wrap their slot in a check naming `_sp_entry` and
        `_sp_kept`, which only emit_function declares.
        """
        owner, target = 0x00001000, 0x00001020
        load = (0x23 << 26) | (29 << 21) | (29 << 16) | 0x10           # lw sp,0x10(sp)

        def words(refused: bool) -> dict[int, int]:
            return {
                owner: 0x27BDFFE0,                                      # addiu sp,sp,-0x20
                owner + 4: 0x27B8FFC0,                                  # addiu t8,sp,-0x40
                owner + 8: 0xAFB80010,                                  # sw t8,0x10(sp)
                # srl with a nonzero rs field, which codegen refuses (or a plain nop)
                owner + 12: 0x00401082 if refused else 0x00000000,
                owner + 16: (0x02 << 26) | ((target >> 2) & 0x03FFFFFF),  # j target
                owner + 20: load,
                owner + 24: 0x00000000,
                owner + 28: 0x00000000,
                target: 0x03E00008,                                     # jr ra
                target + 4: 0x00000000,
                target + 8: (0x03 << 26) | ((target >> 2) & 0x03FFFFFF),  # jal target
                target + 12: 0x00000000,
            }

        for refused in (False, True):
            with self.subTest(refused=refused), \
                    scratch_dir.TemporaryDirectory(prefix="sp_checks_") as tmp:
                path = Path(tmp) / "sp_checks.elf"
                path.write_bytes(_synthetic_elf(words(refused), owner))
                elf = analyze.Elf(os.fspath(path))
                starts, ranges = analyze.analyze(elf)
                if not refused:
                    body = "\n".join(codegen.emit_function(elf, owner, ranges, starts))
                    self.assertIn("_sp_kept = SR_TAIL_RELEASES;", body, "the control: F checks its load")
                else:
                    with self.assertRaises(codegen.Unsupported):
                        codegen.emit_function(elf, owner, ranges, starts)
                self.assertEqual(codegen._BODY_SP_CHECKS, set())
                slot = "\n".join(codegen.delay_slot_lines(owner + 20, load, owner + 16))
                self.assertNotIn("_sp_kept", slot)

    def test_variadic_argument_save_stub_is_an_ordinary_analyzed_function(self):
        owner = 0x00001000
        words = {owner: 0x27BDFFE0}  # addiu sp,sp,-32
        for index, register in enumerate(range(4, 12)):
            words[owner + 4 + 4 * index] = (
                (0x2B << 26) | (29 << 21) | (register << 16) | (index * 4)
            )
        words[owner + 36] = 0x03E00008               # jr ra
        words[owner + 40] = 0x27BD0020               # addiu sp,sp,32

        with scratch_dir.TemporaryDirectory(prefix="variadic_save_entry_") as tmp:
            path = Path(tmp) / "variadic_save.elf"
            path.write_bytes(_synthetic_elf(words, owner))
            elf = analyze.Elf(os.fspath(path))
            starts, ranges = analyze.analyze(elf)
            self.assertIn(owner, starts)
            self.assertTrue(analyze.in_ranges(owner, ranges))
            body = "\n".join(codegen.emit_function(elf, owner, ranges, starts))
            self.assertEqual(body.count("MEM_W32_PC("), 8, body)
            for offset in range(0, 32, 4):
                self.assertIn(f"s->r[29] + 0x{offset:08x}u", body)

    def test_omitted_direct_j_target_reaches_runtime_dispatch(self):
        """An omitted direct-j target must not be absorbed into its AOT caller.

        The dead ``jal`` is only a discovery anchor: it makes the target a valid
        ``--omit-aot`` address without making it reachable from the tested owner.
        The owner itself uses a direct tail ``j``.  The generated caller is compiled
        and executed against a small dispatch seam, so a source-shape-only omission
        cannot pass if the target's body is silently inlined.
        """
        assert CC is not None
        owner = 0x00001000
        anchor = 0x00001008
        target = 0x00001040
        with scratch_dir.TemporaryDirectory(prefix="direct_j_omission_") as tmp:
            work = Path(tmp)
            elf = work / "direct_j_omission.elf"
            generated = work / "direct_j_omission.c"
            words = {
                owner: 0x08000410,       # j target
                owner + 4: 0x24030011,   # delay slot: v1 = 0x11
                anchor: 0x0C000410,      # dead jal target: discovery anchor only
                anchor + 4: 0x24000000,
                target: 0x24020022,      # addiu v0, zero, 0x22
                target + 4: 0x03E00008,  # jr ra
                target + 8: 0x24630044,  # return delay: v1 += 0x44
            }
            elf.write_bytes(_synthetic_elf(words, owner))
            env = dict(os.environ)
            result = subprocess.run(
                [sys.executable, str(CODEGEN), str(elf), str(generated),
                 "--profile=hst", "--funcs-per-chunk=1",
                 f"--omit-aot=0x{target:08x}"],
                cwd=ROOT, env=env, capture_output=True, text=True,
            )
            self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
            generated_text = generated.read_text(encoding="ascii") + "\n".join(
                path.read_text(encoding="ascii")
                for path in sorted(work.glob("direct_j_omission_[0-9]*.c"))
            )
            self.assertNotIn(f"void f_{target:08x}(CpuState *s)", generated_text)
            self.assertIn(
                f"{{ uint32_t _t = 0x{target:08x}u; sr_tail_record(s, _t, NULL,",
                generated_text,
            )

            (work / "recomp.h").write_text(
                """\
#ifndef TEST_RECOMP_H
#define TEST_RECOMP_H
#include <stdint.h>
#define SR_CPUSTATE_ABI_VERSION 3u
typedef struct CpuState { uint32_t r[32]; uint32_t pc; } CpuState;
uint32_t test_mem_r32(uint32_t addr);
void test_mem_w32(uint32_t addr, uint32_t value);
#define MEM_R32(a) test_mem_r32((uint32_t)(a))
#define MEM_W32(a, v) test_mem_w32((uint32_t)(a), (uint32_t)(v))
#define MEM_W32_PC(a, v, pc) test_mem_w32((uint32_t)(a), (uint32_t)(v))
#define SR_YIELD(s, pc) ((void)0)
#define sr_begin(s, pc, op) ((void)0)
#define sr_note_stack_return(s) ((void)0)
#define sr_note_pc_read(s, link) ((void)0)
#define sr_end(s, addr, size) ((void)0)
void dispatch(CpuState *s, uint32_t target);
void dispatch_call(CpuState *s, uint32_t target, uint32_t resume_pc);
int dispatch_call_checked(CpuState *s, uint32_t target, uint32_t resume_pc);
void sr_register(uint32_t addr, void (*fn)(CpuState *));
void sr_exec_span_reset(void);
int sr_exec_span_register(uint32_t start, uint32_t end);
void sr_raw_syscall(CpuState *s, uint32_t code, uint32_t pc);
void sr_hle_call(CpuState *s, uint32_t nid);
void sr_syscall(CpuState *s, uint32_t nid);
void sr_unimplemented(uint32_t addr, const char *reason);
""" + _TAIL_PROTOCOL_HEADER + """#endif
""",
                encoding="ascii",
            )
            (work / "harness.c").write_text(
                f"""\
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "direct_j_omission_funcs.h"
{_TAIL_PROTOCOL_IMPL}
static int dispatch_hits = 0;
uint32_t test_mem_r32(uint32_t addr) {{ (void)addr; return 0u; }}
void test_mem_w32(uint32_t addr, uint32_t value) {{ (void)addr; (void)value; }}
void sr_register(uint32_t addr, void (*fn)(CpuState *)) {{ (void)addr; (void)fn; }}
void sr_exec_span_reset(void) {{}}
int sr_exec_span_register(uint32_t start, uint32_t end) {{ (void)start; (void)end; return 1; }}
void sr_raw_syscall(CpuState *s, uint32_t code, uint32_t pc) {{ (void)s; (void)code; (void)pc; abort(); }}
void sr_hle_call(CpuState *s, uint32_t nid) {{ (void)s; (void)nid; abort(); }}
void sr_syscall(CpuState *s, uint32_t nid) {{ (void)s; (void)nid; abort(); }}
void sr_unimplemented(uint32_t addr, const char *reason) {{ (void)addr; (void)reason; abort(); }}
static void dispatch_target(CpuState *s, uint32_t actual) {{
    if (actual != 0x{target:08x}u) abort();
    dispatch_hits++;
    s->r[2] = 0x22u;
    s->r[3] += 0x44u;
    s->pc = s->r[31];
}}
void dispatch(CpuState *s, uint32_t actual) {{ dispatch_target(s, actual); }}
void dispatch_call(CpuState *s, uint32_t actual, uint32_t resume_pc) {{
    (void)resume_pc;
    dispatch_target(s, actual);
}}
/* A generated call site's checked form: these stand-ins never abandon a caller. */
int dispatch_call_checked(CpuState *s, uint32_t target, uint32_t resume_pc) {{
    dispatch_call(s, target, resume_pc);
    return 0;
}}

int main(void) {{
    CpuState state = {{0}};
    state.r[31] = 0x12345678u;
    f_{owner:08x}(&state); sr_tail_drain(&state);
    printf("dispatch_hits=%d v0=0x%08x v1=0x%08x\\n",
           dispatch_hits, state.r[2], state.r[3]);
    return dispatch_hits == 1 && state.r[2] == 0x22u && state.r[3] == 0x55u ? 0 : 1;
}}
""",
                encoding="ascii",
            )
            chunks = sorted(work.glob("direct_j_omission_[0-9]*.c"))
            exe = work / "direct_j_omission.exe"
            compiled = subprocess.run(
                [CC, "-std=c11", "-O0", "-I", str(work), str(work / "harness.c"),
                 str(generated), *(str(path) for path in chunks),
                 "-lm", "-o", str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(compiled.returncode, 0, compiled.stderr + compiled.stdout)
            ran = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(ran.returncode, 0, ran.stderr + ran.stdout)
            self.assertIn("dispatch_hits=1 v0=0x00000022 v1=0x00000055", ran.stdout)


    def test_direct_branch_resume_dispatch_preserves_live_guest_sp(self):
        """The conditional-branch rule reaches the real resume host entry.

        The fixture reproduces the shape the private audit actually finds: an
        **outlined shared epilogue** -- a bare ``jr $ra`` whose delay slot
        releases the owner's frame -- sitting immediately after an unconditional
        ``b`` and entered by a forward conditional branch from inside the owner.

        That shape matters because ``analyze()`` promotes it to a *high
        confidence* function start (``b`` followed by ``jr $ra`` two slots on),
        so before this slice it was emitted as a standalone ``f_`` callable with
        the entry-SP contract, which is exactly the #51 defect.  There is no
        ``j`` anywhere in the fixture, so the direct-``j`` rule contributes
        nothing and only the branch rule can produce this result.
        """
        assert CC is not None
        owner = 0x00001000
        resume = 0x0000101C
        caller_sp = 0x00001000
        frame = 0x20
        words = {
            owner: 0x27BDFFE0,             # addiu sp, sp, -0x20
            owner + 4: 0xAFBF001C,         # sw ra, 0x1c(sp)
            owner + 8: 0x8FBF001C,         # lw ra, 0x1c(sp)
            owner + 12: 0x14800003,        # bne a0, zero, +3 -> resume (forward)
            owner + 16: 0x00000000,        # delay slot
            owner + 20: 0x10000001,        # b +1 -> resume (no fall-through)
            owner + 24: 0x00000000,        # delay slot
            resume: 0x03E00008,            # jr ra          <- the shared epilogue
            resume + 4: 0x27BD0020,        # addiu sp, sp, 0x20 (in the delay slot)
        }
        with scratch_dir.TemporaryDirectory(prefix="direct_branch_semantics_") as tmp:
            work = Path(tmp)
            elf = work / "direct_branch_semantics.elf"
            generated = work / "direct_branch_semantics.c"
            elf.write_bytes(_synthetic_elf(words, owner))
            env = dict(os.environ)
            result = subprocess.run(
                [sys.executable, str(CODEGEN), str(elf), str(generated), "--profile=hst"],
                cwd=ROOT, env=env, capture_output=True, text=True,
            )
            self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
            chunks = "\n".join(
                path.read_text(encoding="ascii")
                for path in sorted(work.glob("direct_branch_semantics_*.c"))
            )
            self.assertIn(f"void r_{resume:08x}(CpuState *s)", chunks)
            self.assertNotIn(f"void f_{resume:08x}(CpuState *s)", chunks)
            # The owner keeps the region native instead of calling out to it.
            self.assertIn(f"L_{resume:08x}:", chunks)
            self.assertNotIn(f"r_{resume:08x}(s);", chunks)
            resume_start = chunks.index(f"void r_{resume:08x}")
            resume_end = chunks.index("\nvoid ", resume_start + 1)
            self.assertNotIn("_sp_entry", chunks[resume_start:resume_end])
            # `resumable != unregistered`.
            self.assertIn(
                f"sr_register(0x{resume:08x}u, r_{resume:08x});", chunks
            )

            (work / "recomp.h").write_text(
                """\
#ifndef TEST_RECOMP_H
#define TEST_RECOMP_H
#include <stdint.h>
#define SR_CPUSTATE_ABI_VERSION 3u
typedef struct CpuState { uint32_t r[32]; uint32_t pc; } CpuState;
uint32_t test_mem_r32(uint32_t addr);
void test_mem_w32(uint32_t addr, uint32_t value);
#define MEM_R32(a) test_mem_r32((uint32_t)(a))
#define MEM_W32(a, v) test_mem_w32((uint32_t)(a), (uint32_t)(v))
#define MEM_W32_PC(a, v, pc) test_mem_w32((uint32_t)(a), (uint32_t)(v))
#define SR_YIELD(s, pc) ((void)0)
#define sr_begin(s, pc, op) ((void)0)
#define sr_note_stack_return(s) ((void)0)
#define sr_note_pc_read(s, link) ((void)0)
#define sr_end(s, addr, size) ((void)0)
void dispatch(CpuState *s, uint32_t target);
void sr_register(uint32_t addr, void (*fn)(CpuState *));
void sr_exec_span_reset(void);
int sr_exec_span_register(uint32_t start, uint32_t end);
void sr_raw_syscall(CpuState *s, uint32_t code, uint32_t pc);
void sr_hle_call(CpuState *s, uint32_t nid);
void sr_syscall(CpuState *s, uint32_t nid);
void sr_unimplemented(uint32_t addr, const char *reason);
""" + _TAIL_PROTOCOL_HEADER + """#endif
""",
                encoding="ascii",
            )
            (work / "harness.c").write_text(
                f"""\
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "direct_branch_semantics_funcs.h"
{_TAIL_PROTOCOL_IMPL}static uint32_t mem[0x2000 / 4];
uint32_t test_mem_r32(uint32_t addr) {{ return mem[(addr & 0x1fffu) / 4u]; }}
void test_mem_w32(uint32_t addr, uint32_t value) {{ mem[(addr & 0x1fffu) / 4u] = value; }}
void sr_register(uint32_t addr, void (*fn)(CpuState *)) {{ (void)addr; (void)fn; }}
void sr_exec_span_reset(void) {{}}
int sr_exec_span_register(uint32_t start, uint32_t end) {{ (void)start; (void)end; return 1; }}
void sr_raw_syscall(CpuState *s, uint32_t code, uint32_t pc) {{ (void)s; (void)code; (void)pc; }}
void sr_hle_call(CpuState *s, uint32_t nid) {{ (void)s; (void)nid; }}
void sr_syscall(CpuState *s, uint32_t nid) {{ (void)s; (void)nid; }}
void sr_unimplemented(uint32_t addr, const char *reason) {{ (void)addr; (void)reason; abort(); }}
void dispatch(CpuState *s, uint32_t target) {{
    if (target == 0x{resume:08x}u) {{ r_{resume:08x}(s); sr_tail_drain(s); return; }}
    abort();
}}
int main(void) {{
    /* Resume dispatched from outside the owner, with the owner's frame live. */
    CpuState resumed = {{0}};
    resumed.r[29] = 0x{caller_sp - frame:08x}u;
    dispatch(&resumed, 0x{resume:08x}u);

    /* The owner's own native path through the same region still balances. */
    CpuState native = {{0}};
    native.r[29] = 0x{caller_sp:08x}u;
    f_{owner:08x}(&native); sr_tail_drain(&native);

    printf("resume_sp=0x%08x owner_sp=0x%08x\\n", resumed.r[29], native.r[29]);
    return resumed.r[29] == 0x{caller_sp:08x}u
        && native.r[29] == 0x{caller_sp:08x}u ? 0 : 1;
}}
""",
                encoding="ascii",
            )
            compiled = subprocess.run(
                [CC, "-std=c11", "-O0", "-I", str(work), str(work / "harness.c"),
                 str(generated),
                 *(str(path) for path in sorted(work.glob("direct_branch_semantics_*.c"))),
                 "-lm", "-o", str(work / "direct_branch_semantics.exe")],
                capture_output=True, text=True,
            )
            self.assertEqual(compiled.returncode, 0, compiled.stderr + compiled.stdout)
            ran = subprocess.run(
                [str(work / "direct_branch_semantics.exe")],
                capture_output=True, text=True,
            )
            self.assertEqual(ran.returncode, 0, ran.stderr + ran.stdout)
            self.assertIn(
                "resume_sp=0x00001000 owner_sp=0x00001000", ran.stdout
            )


class BalOverInlineDataTests(unittest.TestCase):
    """#3585: `bal` (bgezal $zero) is always taken. One that is no call, because its target
    releases a frame it never allocated, jumps over inline data its target reads through $ra:
    no walker may continue at the link, or the data becomes body code. A data word that does
    not decode then turned the whole body into an sr_unimplemented stub, and in an image
    without relocation evidence the analyzer withdrew the function as non-code."""

    ENTRY, F = 0x00001000, 0x00001010
    TARGET = F + 0x18
    DATA = (F + 0x10, F + 0x14)

    def _words(self) -> dict[int, int]:
        return {
            self.ENTRY: 0x0C000000 | (self.F >> 2),  # jal F
            self.ENTRY + 0x04: 0x00000000,
            self.ENTRY + 0x08: 0x03E00008,           # jr ra
            self.ENTRY + 0x0C: 0x00000000,
            self.F + 0x00: 0x27BDFFF0,               # addiu sp,sp,-16
            self.F + 0x04: 0xAFBF000C,               # sw    ra,12(sp)
            self.F + 0x08: 0x04110003,               # bal   TARGET: $ra -> the inline data
            self.F + 0x0C: 0x00000000,               # nop (delay slot)
            self.F + 0x10: 0x00000001,               # .word 1: reserved SPECIAL function 0x01
            self.F + 0x14: 0x00000002,               # .word 2
            self.TARGET + 0x00: 0x8FE20000,          # lw    v0,0(ra)
            self.TARGET + 0x04: 0x8FBF000C,          # lw    ra,12(sp)
            self.TARGET + 0x08: 0x03E00008,          # jr    ra
            self.TARGET + 0x0C: 0x27BD0010,          # addiu sp,sp,16 (delay slot)
        }

    def test_no_walker_owns_the_data_after_a_bal_that_is_a_jump(self):
        f, target, data = self.F, self.TARGET, set(self.DATA)
        code = {f, f + 4, f + 8, f + 12, target, target + 4, target + 8, target + 12}
        with scratch_dir.TemporaryDirectory(prefix="bal_over_data_") as tmp:
            path = Path(tmp) / "bal_over_data.elf"
            path.write_bytes(_synthetic_elf(self._words(), self.ENTRY))
            elf = analyze.Elf(os.fspath(path))
            starts, ranges = analyze.analyze(elf)
            bal = self._words()[f + 8]
            self.assertFalse(codegen.is_linked_call(elf, f + 8, bal, ranges))
            # The analyzer's body walk (_BodyWalk) judged the data word reserved and withdrew F.
            self.assertIn(f, starts, "a body whose data is not walked as code holds no reserved word")
            covered: set[int] = set()
            analyze.trace_function(elf, f, ranges, covered, set(), set())
            self.assertEqual(covered, code, "analyze.trace_function")
            profile = entry_frame_balance.profile_entry(elf, f, ranges)
            # The profile steps a delay slot with its transfer, so a slot has no depth of its own.
            self.assertEqual(set(profile.depths), code - {f + 12, target + 12},
                             "entry_frame_balance profile walk")
            self.assertEqual(profile.return_deltas, frozenset({0}))
            insns, labels, _ = codegen.function_flow(elf, f, ranges, starts)
            self.assertEqual(insns, code, "codegen.function_flow")
            self.assertEqual(labels, {target})
            body = "\n".join(codegen.emit_function(elf, f, ranges, starts))
            self.assertIn(f"if (_c) {{ goto L_{target:08x}; }} }}", body)
            for word in sorted(data):
                self.assertNotIn(f"sr_begin(s, 0x{word:08x}u", body)
            self.assertTrue(entry_frame_balance.linked_branch_is_jump(elf, f + 8, bal, ranges))

    def test_a_target_of_unknown_role_keeps_the_fall_through_and_its_named_stop(self):
        # Fail closed: the target writes $sp in a way the frame walk does not model, so its
        # role is indeterminate and the `bal` stays a call (the o32 default). Its link stays
        # code, and the data word there is refused by name instead of dropped unseen.
        owner = 0x00001000
        words = {
            owner + 0x00: 0x27BDFFF0,  # addiu sp,sp,-16
            owner + 0x04: 0xAFBF000C,  # sw    ra,12(sp)
            owner + 0x08: 0x04110003,  # bal   +0x18
            owner + 0x0C: 0x00000000,
            owner + 0x10: 0x00000001,  # reserved SPECIAL function 0x01
            owner + 0x14: 0x00000002,
            owner + 0x18: 0x8FE20000,  # lw    v0,0(ra)
            owner + 0x1C: 0x8FBF000C,  # lw    ra,12(sp)
            owner + 0x20: 0x03E00008,  # jr    ra
            owner + 0x24: 0x03A3E821,  # addu  sp,sp,v1: an $sp write no walk models
        }
        with scratch_dir.TemporaryDirectory(prefix="bal_unknown_role_") as tmp:
            path = Path(tmp) / "bal_unknown_role.elf"
            path.write_bytes(_synthetic_elf(words, owner))
            elf = analyze.Elf(os.fspath(path))
            starts, ranges = analyze.analyze(elf)
            self.assertEqual(entry_frame_balance.linked_target_role(elf, owner + 0x18, ranges),
                             entry_frame_balance.INDETERMINATE)
            self.assertTrue(codegen.is_linked_call(elf, owner + 8, words[owner + 8], ranges))
            covered: set[int] = set()
            analyze.trace_function(elf, owner, ranges, covered, set(), set())
            self.assertIn(owner + 0x10, covered)
            insns, _, _ = codegen.function_flow(elf, owner, ranges, starts)
            self.assertIn(owner + 0x10, insns)
            with self.assertRaisesRegex(codegen.Unsupported, "SPECIAL funct 0x01 at 0x00001010"):
                codegen.emit_function(elf, owner, ranges, starts)
            self.assertFalse(entry_frame_balance.linked_branch_is_jump(
                elf, owner + 8, words[owner + 8], ranges))

    def test_the_frame_walk_follows_a_jump_with_a_link_after_its_link_write(self):
        """codegen's frame walk (_sp_exit_walk) treated every linking branch as a call: it
        never reached the target of one that is a jump, and it stepped the delay slot with the
        $ra the branch had just replaced, so a copy of the link looked like a copy of $sp."""
        h = 0x00001000
        target = h + 0x20
        conditional = {
            h + 0x00: 0x27BDFFF0,  # addiu  sp,sp,-16
            h + 0x04: 0xAFBD0008,  # sw     sp,8(sp): the frame saves its $sp
            h + 0x08: 0x03A0F821,  # addu   ra,sp,zero: $ra holds a copy of $sp
            h + 0x0C: 0x04900004,  # bltzal a0,target: no call (the target releases the frame)
            h + 0x10: 0x03E0F021,  # addu   fp,ra,zero (slot): $fp is the link, not $sp
            h + 0x14: 0x8FDD0008,  # lw     sp,8(fp): a load from no known frame slot
            h + 0x18: 0x03E00008,  # jr     ra
            h + 0x1C: 0x00000000,
            target + 0x0: 0x03E00008,  # jr  ra
            target + 0x4: 0x27BD0010,  # addiu sp,sp,16
        }
        always = {
            h + 0x00: 0x27BDFFF0,  # addiu sp,sp,-16
            h + 0x04: 0x10800008,  # beqz  a0,load
            h + 0x08: 0x00000000,
            h + 0x0C: 0x04110003,  # bal   jump (h + 0x1c): always taken, no call
            h + 0x10: 0x00000000,
            h + 0x14: 0x24424000,  # inline data
            h + 0x18: 0x24424000,  # inline data
            h + 0x1C: 0x03E00008,  # jump: jr ra
            h + 0x20: 0x27BD0010,  # addiu sp,sp,16
            h + 0x24: 0x00000000,
            h + 0x28: 0x8CBD0000,  # load: lw sp,0(a1)
            h + 0x2C: 0x03E00008,  # jr    ra
            h + 0x30: 0x00000000,
        }
        cases = (
            ("bltzal", conditional, (h + 0x18,), (h + 0x18, target), (h + 0x14,)),
            ("bal", always, (h + 0x2C,), (h + 0x1C, h + 0x2C), (h + 0x28,)),
        )
        for name, words, guest, exits, foreign in cases:
            with self.subTest(name):
                elf = _MapElf(words)
                ranges = [(h, max(words) + 4)]
                body = "\n".join(codegen.emit_function(elf, h, ranges, {h}))
                self.assertIn("_sp_kept = SR_TAIL_RELEASES;", body, "the load is checked")
                insns, labels, _ = codegen.function_flow(elf, h, ranges, {h})
                self.assertEqual(
                    codegen._sp_exit_walk(elf, h, insns, labels, ranges=ranges),
                    (frozenset(guest), frozenset(exits), frozenset(foreign)))


class _MapElf:
    """Words by address, read as the walks read an image."""

    def __init__(self, words: dict[int, int]) -> None:
        self.words = words

    def read_at_vaddr(self, addr: int, size: int) -> bytes | None:
        if size != 4 or addr not in self.words:
            return None
        return self.words[addr].to_bytes(4, "little")


class FrameWalkEdgeTests(unittest.TestCase):
    """The edges by which a body leaves for code it also holds (#5991), and the writes of $sp that
    may bring it back to a frame it left (#5961, #5992)."""

    F, J = 0x1000, 0x1018
    _LOAD_SP, _JR_RA = 0x8C9D0000, 0x03E00008      # lw sp,0(a0); jr ra

    def _join(self, *way: int) -> tuple[_MapElf, list[tuple[int, int]]]:
        """F loads $sp and branches to J, an entry, which it also reaches by ``way``."""
        words = [self._LOAD_SP, 0x14A00004, 0, *way]              # bne a1,zero,J
        assert self.F + 4 * len(words) == self.J, "the fixture's labels moved"
        words += [self._JR_RA, 0]
        return (_MapElf({self.F + 4 * i: word for i, word in enumerate(words)}),
                [(self.F, self.F + 4 * len(words))])

    def _exits(self, elf, ranges, known, *, edges):
        insns, labels, continuations = codegen.function_flow(elf, self.F, ranges, known)
        self.assertIn(self.J, insns, "the branch carries F into J's code")
        found = codegen._BodyEdges(labels, continuations, known, {}) if edges else None
        guest, exits, _foreign = codegen._sp_exit_walk(elf, self.F, insns, labels, ranges=ranges,
                                                       edges=found)
        self.assertEqual(guest, exits, "every exit follows the load")
        return exits

    def test_a_transfer_to_an_entry_the_body_holds_is_an_exit(self) -> None:
        jump = 0x08000000 | self.J >> 2
        jal_f = 0x0C000000 | self.F >> 2
        at = self.F + 0xC
        for name, way, exit_ in (
                ("j", (jump, 0, 0), at),
                # Running on into J names the exit after J, apart from J's own exit there.
                ("a word", (0, 0, 0), ~self.J),
                ("a call", (0, jal_f, 0), ~self.J)):
            with self.subTest(name):
                elf, ranges = self._join(*way)
                self.assertEqual(self._exits(elf, ranges, {self.F, self.J}, edges=True),
                                 {exit_, self.J})
                self.assertEqual(self._exits(elf, ranges, {self.F, self.J}, edges=False), {self.J})
                body = "\n".join(codegen.emit_function(elf, self.F, ranges, {self.F, self.J}))
                record = next(line for line in body.split("\n") if f"0x{self.J:08x}u, f_" in line)
                self.assertIn("_sp_named, _sp_kept);", record, "the record carries the load's verdict")
                # J is no entry here, so the body goes on inside it and only J's return leaves.
                self.assertEqual(self._exits(elf, ranges, {self.F}, edges=True), {self.J})

    def test_only_a_write_the_body_can_still_hand_on_after_may_bring_it_back(self) -> None:
        load, move = 0x8FDD0010, 0x03C0E821                       # lw sp,16(fp); move sp,fp
        jump = 0x08000000 | 0x1100 >> 2                           # j to another entry
        for name, words, checked in (
                # The epilogue of a piece of a function with an alloca, as real code has it.
                ("returns", [load, move, self._JR_RA, 0], False),
                ("hands on", [load, move, jump, 0], True),
                # A context switch: the computed jump leaves the body and never comes back to L.
                ("a switch", [0x10A00001, 0, load, 0x00C00008, 0], False)):     # L: lw sp; jr a2
            with self.subTest(name):
                elf = _MapElf({self.F + 4 * i: word for i, word in enumerate(words)})
                body = "\n".join(codegen.emit_function(
                    elf, self.F, [(self.F, self.F + 4 * len(words))], {self.F, 0x1100}))
                self.assertIn("_sp_kept = SR_TAIL_RELEASES;", body, "the load is checked")
                self.assertEqual("sr_sp_set_away(" in body, checked)
                self.assertEqual("_sp_left" in body, checked)

    def test_a_likely_call_that_is_not_taken_skips_its_slot(self) -> None:
        """bltzall and bgezall (#5706) run their slot only on the way that calls. $sp saved there is
        not in the frame on the other way, so the load after the call may bring the guest's own."""
        leaf = self.F + 0x1C
        for name, form, guest_owned in (("bltzall", 0x12, True), ("bgezall", 0x13, True),
                                        ("bltzal", 0x10, False), ("bgezal", 0x11, False)):
            with self.subTest(name):
                call = 1 << 26 | 4 << 21 | form << 16 | (leaf - self.F - 0xC) >> 2
                words = (0x27BDFFF0, 0x03A0F021, call, 0xAFDD0000,    # addiu sp,sp,-16; move fp,sp; sw sp,0(fp)
                         0x8FDD0000, self._JR_RA, 0, self._JR_RA, 0)                    # lw sp,0(fp)
                elf = _MapElf({self.F + 4 * i: word for i, word in enumerate(words)})
                ranges = [(self.F, self.F + 4 * len(words))]
                insns, labels, _ = codegen.function_flow(elf, self.F, ranges, {self.F, leaf})
                guest, exits, loads = codegen._sp_exit_walk(elf, self.F, insns, labels, ranges=ranges)
                self.assertEqual(exits, {self.F + 0x14})
                self.assertEqual(guest, exits if guest_owned else set())
                self.assertEqual(loads, {self.F + 0x10} if guest_owned else set())


class FrameStoreOverlapTests(unittest.TestCase):
    """A partial VFPU store must forget every saved-SP slot it can overwrite (#3628)."""

    def test_left_and_right_quad_stores_forget_opposite_sides_of_the_address(self):
        slots = {offset: offset for offset in range(0, 36, 4)}
        for word, kept in (
            (0xF7C0000C, {16, 20, 24, 28, 32}),  # svl.q C000,12(fp)
            (0xF7C0000E, {0, 4, 8, 28, 32}),    # svr.q C000,12(fp)
        ):
            with self.subTest(word=f"{word:08x}"):
                _, after = codegen._frame_step(word, {30: 0}, slots)
                self.assertEqual(set(after), kept)
        self.assertEqual(slots, {offset: offset for offset in range(0, 36, 4)})

    def test_vfpu_store_register_bits_are_not_part_of_the_signed_displacement(self):
        slots = {offset & 0xFFFFFFFF: offset for offset in range(-16, 24, 4)}
        cases = (
            (0x3A, (0, 1, 2, 3), {0}),              # sv.s
            (0x3D, (0, 1), {-12, -8, -4, 0}),      # svl.q
            (0x3D, (2, 3), {0, 4, 8, 12}),         # svr.q
            (0x3E, (0, 1, 2, 3), {0, 4, 8, 12}),   # sv.q
        )
        for opcode, flags, erased in cases:
            for flag in flags:
                with self.subTest(opcode=opcode, flag=flag):
                    # $fp is entry-SP + 4; the encoded displacement is -4 plus flag bits.
                    word = (opcode << 26) | (30 << 21) | 0xFFFC | flag
                    _, after = codegen._frame_step(word, {30: 4}, slots)
                    self.assertEqual(set(after), set(slots) - {x & 0xFFFFFFFF for x in erased})

    def test_a_scalar_overwrite_forgets_only_its_own_saved_word(self):
        slots = {0xFFFFFFFC: -4, 0: 0, 4: 4}
        _, after = codegen._frame_step(0xAFC80000, {30: 0}, slots)  # sw t0,0(fp)
        self.assertEqual(after, {0xFFFFFFFC: -4, 4: 4})

    def test_quad_span_overlap_is_conservative_for_an_unknown_entry_alignment(self):
        # The entry may be only word-aligned. At entry+0, a left store can reach entry-12;
        # at entry+12, a right store can reach entry+24. Neither may assume alignment 16.
        for word, slots, kept in (
            (0xF7C00000, {0xFFFFFFF4: 0, 4: 4}, {4: 4}),
            (0xF7C0000E, {8: 8, 24: 24}, {8: 8}),
        ):
            with self.subTest(word=f"{word:08x}"):
                _, after = codegen._frame_step(word, {30: 0}, slots)
                self.assertEqual(after, kept)

    def test_overwritten_slot_makes_the_following_sp_load_guest_owned(self):
        for store, foreign in ((0xF7C0000C, True), (0xF7C0000E, False), (0xAFC80000, True)):
            words = {
                0x1000: 0x27BDFFF0,  # addiu sp,sp,-16
                0x1004: 0x03A0F021,  # move fp,sp
                0x1008: 0xAFDD0000,  # sw sp,0(fp)
                0x100C: store,
                0x1010: 0x8FDD0000,  # lw sp,0(fp)
                0x1014: 0x03E00008,  # jr ra
                0x1018: 0,
            }
            elf, ranges = _MapElf(words), [(0x1000, 0x101C)]
            with self.subTest(store=f"{store:08x}"):
                insns, labels, _ = codegen.function_flow(elf, 0x1000, ranges, {0x1000})
                guest, exits, loads = codegen._sp_exit_walk(
                    elf, 0x1000, insns, labels, ranges=ranges)
                self.assertEqual(exits, {0x1014})
                self.assertEqual(guest, {0x1014} if foreign else set())
                self.assertEqual(loads, {0x1010} if foreign else set())

    @unittest.skipUnless(CC, "TOOLCHAIN_MISSING: gcc is required for the generated-C regression")
    def test_partial_store_then_sp_reload_keeps_the_value_written_by_the_guest(self):
        from test_dispatch_call_boundary import (
            SELFTEST, _PROBE_SP, _build_depth_probe, _probe_program, _run_depth_probe,
        )

        changed_sp = _PROBE_SP + 0x100
        cases = (
            ("left", 0xF7C0000C, changed_sp, changed_sp),
            ("right", 0xF7C0000E, _PROBE_SP - 16, _PROBE_SP),
            ("scalar", 0xAFC80000, changed_sp, changed_sp),
        )
        for name, store, saved_word, returned_sp in cases:
            with self.subTest(name), scratch_dir.TemporaryDirectory(prefix="frame_store_") as tmp:
                work = Path(tmp)
                # The dispatch harness normally stubs VFPU. This cell executes the production
                # decoder as well as the generated body, so the overwrite is an observed store.
                (work / SELFTEST.name).write_text(
                    '#define sr_vfpu_interp unused_dispatch_vfpu_stub\n'
                    f'#include "{SELFTEST.as_posix()}"\n'
                    '#undef sr_vfpu_interp\n'
                    '#include "vfpu_interp.c"\n', encoding="utf-8")
                words = _probe_program([
                    0x3C080000 | (changed_sp >> 16),     # lui t0,high(changed_sp)
                    0x35080000 | (changed_sp & 0xFFFF),  # ori t0,t0,low(changed_sp)
                    0x48E80000, 0x48E80020,             # mtv t0,S000; mtv t0,S010
                    0x48E80040, 0x48E80060,             # mtv t0,S020; mtv t0,S030
                    0x27BDFFF0, 0x03A0F021,             # addiu sp,-16; move fp,sp
                    0xAFDD0000, store,                  # sw sp,0(fp); overwrite
                    0x8FDD0000, 0x03E00008,             # lw sp,0(fp); jr ra
                    0x8FC20000,                         # slot: report the saved word in v0
                ])
                exe, build_output = _build_depth_probe(words, work)
                self.assertIsNotNone(exe, build_output)
                assert exe is not None
                rc, output, fields = _run_depth_probe(exe, 0)
                self.assertEqual(rc, 0, output)
                self.assertEqual(fields.get("v0"), saved_word, output)
                self.assertEqual(fields.get("v1"), returned_sp, output)
                self.assertEqual(fields.get("interp"), 0, output)


_WALK_BASE = 0x08900000


class _WalkElf:
    """A flat run of words from _WALK_BASE, read as the frame walk reads an image."""

    def __init__(self, words: list[int]) -> None:
        self.words = words

    def read_at_vaddr(self, addr: int, size: int) -> bytes | None:
        index = (addr - _WALK_BASE) >> 2
        if size != 4 or addr & 3 or index < 0 or index >= len(self.words):
            return None
        return self.words[index].to_bytes(4, "little")


def _stock_sp_exit_walk(elf, start, insns, labels):
    """_sp_exit_walk as it was before the fan-out skip, kept verbatim as the reference, with
    the register-sourced $sp writes of #3576 (_HELD_SP, and their run-time checks) and the
    two-step loads of #3700 added as the walk has them, and the `subu sp, sp, reg` of a
    register known negative on every path, found by a first pass as the walk's is (#3858,
    review of #3873)."""
    read32, rt = codegen.read32, codegen.rt
    explicit_sp_write = any(
        ((w := read32(elf, addr)) or 0) >> 26 == 0x23 and rt(w) == 29
        or codegen._writes_sp_from_registers(w)
        for addr in insns
    )
    may_raise = codegen._may_raise_sp_by_a_known_register(elf, insns)
    if not (explicit_sp_write or may_raise
            or any(codegen._moves_into_sp(read32(elf, addr)) for addr in insns)):
        return frozenset(), frozenset(), frozenset()
    known: tuple = ({}, {})
    if may_raise:
        known = _stock_sp_walk_pass(elf, start, insns, labels, None)[3]
    guest, exits, foreign = _stock_sp_walk_pass(elf, start, insns, labels, known)[:3]
    if not (explicit_sp_write or may_raise or foreign):
        return frozenset(), frozenset(), frozenset()
    return guest, exits, foreign


def _stock_sp_walk_pass(elf, start, insns, labels, known):
    """One pass of _stock_sp_exit_walk, as codegen._sp_walk_pass is one of the walk's."""
    read32, rs, rd = codegen.read32, codegen.rs, codegen.rd
    own_sp, held_sp = codegen._OWN_SP, codegen._HELD_SP
    found: tuple = ({}, {})

    def fixed(which, addr, regs):
        if known is None:
            found[which][addr] = {k: v for k, v in regs.items() if k >= codegen._KNOWN}
            return None
        return known[which].get(addr, {})

    states: dict = {}
    work: list = []
    guest: set = set()
    exits: set = set()
    foreign: set = set()

    def leave(addr, regs):
        exits.add(addr)
        if own_sp not in regs or held_sp not in regs:
            guest.add(addr)

    def reach(addr, regs, slots, exit_at=None):
        if addr not in insns:
            leave(addr if exit_at is None else exit_at, regs)
            return
        old = states.get(addr)
        if old is not None:
            regs = {k: v for k, v in regs.items() if old[0].get(k) == v}
            slots = {k: v for k, v in slots.items() if old[1].get(k) == v}
            if (regs, slots) == old:
                return
        states[addr] = (regs, slots)
        work.append(addr)

    reach(start, {29: 0, own_sp: 0, held_sp: 0}, {})
    while work:
        addr = work.pop()
        regs, slots = states[addr]
        w = read32(elf, addr)
        if w is None or codegen.is_eret(w):
            continue
        if not codegen.is_control(w):
            before = fixed(0, addr, regs)
            if (codegen._loads_foreign_sp(w, regs, slots)
                    or codegen._writes_sp_from_registers(w, before)):
                foreign.add(addr)
            reach(addr + 4, *codegen._frame_step(w, regs, slots, before))
            continue
        op, fn = w >> 26, w & 0x3F
        link_reg = 31 if op == 3 or codegen.is_link(w) else 0
        if op == 0 and fn == 0x09:
            link_reg = rd(w)
        if link_reg and codegen._LOADED + link_reg in regs:
            regs = {reg: offset for reg, offset in regs.items()
                    if reg != codegen._LOADED + link_reg}
        slot = read32(elf, addr + 4)
        before = fixed(1, addr, regs)
        if (codegen._loads_foreign_sp(slot, regs, slots)
                or codegen._writes_sp_from_registers(slot, before)):
            foreign.add(addr + 4)
        after = (codegen._frame_step(slot, regs, slots, before) if slot is not None
                 else (regs, slots))
        if op == 2:
            reach(codegen.jump_target(addr, w), *after, exit_at=addr)
        elif (op == 0 and fn in (0x08, 0x09) and (fn == 0x08 or rd(w) == 0)):
            leave(addr, after[0])
            if rs(w) != 31:
                for label in labels:
                    reach(label, *after)
        elif op == 3 or (op == 0 and fn == 0x09) or codegen.is_link(w):
            kept = {k: v for k, v in after[0].items()
                    if k in codegen._CALL_SAVED_GPRS or k in (own_sp, held_sp)
                    or k - codegen._LOADED in codegen._CALL_SAVED_GPRS}
            reach(addr + 8, kept, after[1])
        else:
            reach(codegen.branch_target(addr, w), *after, exit_at=addr)
            reach(addr + 8, *((regs, slots) if codegen.is_likely(w) else after))
    return frozenset(guest), frozenset(exits), frozenset(foreign), found


def _beq_words(src: int, dst: int, rs_reg: int = 9, rt_reg: int = 10) -> int:
    """beq rs, rt from word index src to word index dst."""
    return (4 << 26) | (rs_reg << 21) | (rt_reg << 16) | ((dst - src - 1) & 0xFFFF)


_WALK_FILLER = (
    0x25080001,  # addiu t0, t0, 1
    0xAFB00010,  # sw s0, 16(sp)
    0x8FB00010,  # lw s0, 16(sp)
    0x03A0F021,  # addu fp, sp, zero
    0x27BDFFF0,  # addiu sp, sp, -16
    0x27BD0010,  # addiu sp, sp, 16
    0xAFBD0008,  # sw sp, 8(sp)
    0x00000000,  # nop
    0x00851021,  # addu v0, a0, a1
    0x8C880000,  # lw t0, 0(a0)
)


def _walk_span(elf: _WalkElf) -> list[tuple[int, int]]:
    """The one span of a _WalkElf body, as function_flow and the frame walk read it."""
    return [(_WALK_BASE, _WALK_BASE + 4 * len(elf.words))]


def _walk_flow(words: list[int]):
    elf = _WalkElf(words)
    span = _walk_span(elf)
    with codegen.options_scope(region_split_threshold=None) as options:
        insns, labels, _ = codegen.function_flow(elf, _WALK_BASE, span, {_WALK_BASE},
                                                 options=options)
    return elf, insns, labels


_ORDER_EXAMPLE = [
    0x27BDFFE0,                     # 0  addiu sp, sp, -32
    0x03A0F021,                     # 1  addu  fp, sp, zero
    0xAFDD0008,                     # 2  sw    sp, 8(fp)
    _beq_words(3, 10), 0,           # 3  beq   t1, t2, Q
    0x03A02021,                     # 5  P: addu a0, sp, zero
    0xA0880008,                     # 6  S: sb   t0, 8(a0)
    0x8FDD0008,                     # 7  T: lw   sp, 8(fp)
    0x03E00008, 0,                  # 8  jr ra; nop
    _beq_words(10, 6, 0, 0), 0,     # 10 Q: b S
]


class StackCensusWrapperTests(unittest.TestCase):
    def test_indexed_census_wrapping_preserves_each_generated_body(self):
        addresses = (0xF0000100, 0xF0000200)
        bodies = [f"void f_{addr:08x}(CpuState *s) {{\n    s->r[29] = 0u;\n}}"
                  for addr in addresses]
        wrapped = codegen.wrap_stack_census_functions(bodies, addresses, {})
        for addr, text in zip(addresses, wrapped, strict=True):
            with self.subTest(address=f"0x{addr:08x}"):
                self.assertIn(
                    f"static void _sr_stack_census_body_{addr:08x}(CpuState *s) {{", text)
                self.assertEqual(text.count(f"void f_{addr:08x}(CpuState *s) {{"), 1)
                self.assertIn("s->r[29] = 0u;", text)
                self.assertIn(f"sr_stack_census_enter(0x{addr:08x}u);", text)

    def test_runtime_module_sp_load_does_not_hide_primary_stack_census_entry(self):
        address = 0x1000
        words = {
            address: (0x23 << 26) | (4 << 21) | (29 << 16),  # lw sp, 0(a0)
            address + 4: 0x03E00008,                          # jr ra
            address + 8: 0,
        }

        class FixedElf:
            def read_at_vaddr(self, at, size):
                word = words.get(at)
                return word.to_bytes(4, "little") if size == 4 and word is not None else None

        previous_space = codegen.ADDRESS_SPACE
        previous_guest_entries = set(codegen.GUEST_SP_ENTRIES)
        try:
            codegen.GUEST_SP_ENTRIES.clear()
            codegen.ADDRESS_SPACE = codegen.AddressSpace("sr_test_module_base", "m0")
            codegen.emit_function(
                FixedElf(), address, [(address, address + 12)], {address}, stack_census=True,
            )
            primary = f"void f_{address:08x}(CpuState *s) {{ return; }}"
            codegen.ADDRESS_SPACE = codegen.AddressSpace()
            wrapped = codegen.wrap_stack_census_functions([primary], [address], {})
            self.assertIn(f"sr_stack_census_enter(0x{address:08x}u);", wrapped[0])
        finally:
            codegen.ADDRESS_SPACE = previous_space
            codegen.GUEST_SP_ENTRIES.clear()
            codegen.GUEST_SP_ENTRIES.update(previous_guest_entries)

    def test_guest_sp_body_is_counted_unwrapped_not_expected(self):
        # A body that loads $sp (GUEST_SP_ENTRIES) is never wrapped, so no census enter can
        # observe it: listing it among the expected entries kept unobserved above zero even
        # when the workload ran it. It is counted apart, and a resume owner is in neither set.
        previous_guest_entries = set(codegen.GUEST_SP_ENTRIES)
        try:
            codegen.GUEST_SP_ENTRIES.clear()
            codegen.GUEST_SP_ENTRIES.add(0x2000)
            emitted = [0x3000, 0x1000, 0x2000, 0x1000]
            resume_owners = {0x3000: 0x1000}
            wrapped, unwrapped = codegen.stack_census_partition(emitted, resume_owners)
            self.assertEqual(wrapped, [0x1000])
            self.assertEqual(unwrapped, [0x2000])
            bodies = [f"void f_{addr:08x}(CpuState *s) {{\n    s->r[29] = 0u;\n}}"
                      for addr in (0x1000, 0x2000)]
            texts = codegen.wrap_stack_census_functions(bodies, emitted, resume_owners)
            self.assertIn("sr_stack_census_enter(0x00001000u);", texts[0])
            self.assertNotIn("sr_stack_census_enter", texts[1])
        finally:
            codegen.GUEST_SP_ENTRIES.clear()
            codegen.GUEST_SP_ENTRIES.update(previous_guest_entries)

    def test_indexed_census_wrapper_output_stays_byte_identical(self):
        bodies = [
            "void f_00001000(CpuState *s) {\n    s->r[29] = 0u;\n}",
            "void f_00002000(CpuState *s) {\n    s->r[29] = 4u;\n}",
        ]
        previous_guest_entries = set(codegen.GUEST_SP_ENTRIES)
        try:
            codegen.GUEST_SP_ENTRIES.clear()
            wrapped = codegen.wrap_stack_census_functions(bodies, [0x1000, 0x2000], {})
        finally:
            codegen.GUEST_SP_ENTRIES.clear()
            codegen.GUEST_SP_ENTRIES.update(previous_guest_entries)
        digest = hashlib.sha256("\n".join(wrapped).encode("ascii")).hexdigest()
        self.assertEqual(digest, "87b8d258e217201ee93d23869ec1b33980d513ba7a0106ef820a57853fd02092")


class SpExitWalkFanOutTests(unittest.TestCase):
    """The frame walk sends the state at a computed jump to every label of the body (#2373).

    Done at every computed jump, that costs (computed jumps) x (labels) per body: a runtime
    module whose bodies hold 267k instructions, 28k labels and 1k computed jumps did not
    finish code generation in 90 minutes. A fan-out whose state holds every fact of the
    states already sent to all labels changes no label, so the walk skips it; every state,
    push and verdict stays as it was.
    """

    @staticmethod
    def _blocks_body(blocks: int, seed: int) -> list[int]:
        """Ten-word blocks ending in a beq within reach or, every fifteenth, a computed
        jr t0; one lw sp, so the walk runs."""
        rng = random.Random(seed)
        words: list[int] = []
        for b in range(blocks):
            for _ in range(8):
                words.append(rng.choice(_WALK_FILLER))
            at = len(words)
            if b % 15 == 14:
                words += [0x01000008, 0]  # jr t0; nop
            else:
                lo, hi = max(0, b - 300), min(blocks - 1, b + 300)
                words += [_beq_words(at, rng.randint(lo, hi) * 10), 0]
        words[11] = 0x8C9D0000  # lw sp, 0(a0)
        words += [0x03E00008, 0]  # jr ra; nop
        return words

    def test_unreadable_instruction_inside_translated_span_is_unsupported(self):
        start = _WALK_BASE
        with self.assertRaisesRegex(codegen.Unsupported, "unreadable instruction word"):
            codegen.emit_function(
                _WalkElf([0]), start, [(start, start + 8)], {start},
                options=codegen.CodegenOptions(region_split_threshold=None),
            )

    def test_the_walk_is_linear_in_the_body(self):
        elf, insns, labels = _walk_flow(self._blocks_body(2200, 2200))
        jumps = sum(1 for a in insns if codegen.read32(elf, a) == 0x01000008)
        self.assertEqual((len(insns), len(labels), jumps), (20922, 1276, 146))
        work: dict[str, int] = {}
        result = codegen._sp_exit_walk(elf, _WALK_BASE, insns, labels, work,
                                       ranges=_walk_span(elf))
        # Without the skip all 146 computed jumps fan out, 186,296 reach calls.
        self.assertLessEqual(work["fanouts"], 2, work)
        self.assertLessEqual(work["reach"], 3 * len(insns), work)
        # On this body the walk serves each computed jump once.
        self.assertEqual(work["fanouts"] + work["skipped"], jumps, work)
        self.assertEqual(result, _stock_sp_exit_walk(elf, _WALK_BASE, insns, labels))

    @staticmethod
    def _shared_tail_exits(size: int) -> list[int]:
        # Two writes of $sp, then `size` plain words that every later exit shares, with a loop back
        # over them. Each of the size / 8 exits is a `jr t0` that a branch may skip.
        words = [0x8C9D0000, 0x8C9D0004] + [0x25080001] * size  # lw sp twice, addiu t0
        words += [_beq_words(len(words), 2), 0]
        for _ in range(size // 8):
            at = len(words)
            words += [_beq_words(at, at + 4), 0, 0x01000008, 0]
        return words + [0x03E00008, 0x8C9D0008]  # jr ra with another lw sp

    def test_tail_exits_share_the_backward_walk(self):
        """#3462: the search for the writes that a TAIL transfer can follow (docs/ARCHITECTURE.md,
        Coming back to a frame) looks up each word's predecessors once. It looked up those of every
        word found so far in each round: 12,601,862 for the 6,150 words of the larger body here. The
        lookups are counted in the mapping itself, whoever makes them."""
        class Counted(dict[int, set[int]]):
            lookups = 0

            def get(self, *args: Any) -> Any:
                Counted.lookups += 1
                return super().get(*args)

            def __getitem__(self, key: int) -> set[int]:
                Counted.lookups += 1
                return super().__getitem__(key)

        search = codegen._words_leading_to
        for size in (512, 4096):
            with self.subTest(size=size), unittest.mock.patch.object(
                    codegen, "_words_leading_to",
                    lambda words, follows: search(words, Counted(follows))):
                elf, insns, labels = _walk_flow(self._shared_tail_exits(size))
                notes = codegen._SpNotes()
                Counted.lookups = 0
                _, exits, _, _ = codegen._sp_walk_pass(
                    elf, _WALK_BASE, insns, labels, _walk_span(elf), ({}, {}), None, notes,
                    exact=True)
                self.assertEqual(len(exits), size // 8 + 1)
                self.assertEqual(notes.again, {_WALK_BASE + 4})
                self.assertGreaterEqual(Counted.lookups, size)
                self.assertLessEqual(Counted.lookups, len(insns))

    def test_the_walk_gives_the_stock_verdicts(self):
        rng = random.Random(20261112)
        walked = 0
        for _ in range(3000):
            size = rng.randint(4, 60)
            words: list[int] = []
            for i in range(size):
                r = rng.random()
                if r < 0.45:
                    words.append(rng.choice(_WALK_FILLER))
                elif r < 0.55:
                    words.append(rng.choice([0x01000008, 0x00800008, 0x03E00008, 0x00800009,
                                             0x0080F809, 0x8C9D0000, 0x8FDD0008, 0xAFDD0008,
                                             0x8FBD0008]))
                elif r < 0.70:
                    words.append(_beq_words(i, rng.randint(0, size)))
                elif r < 0.75:
                    words.append((20 << 26) | (9 << 21) | (10 << 16)
                                 | ((rng.randint(0, size) - i - 1) & 0xFFFF))  # beql
                elif r < 0.80:
                    words.append((2 << 26) | (((_WALK_BASE >> 2) + rng.randint(0, size))
                                              & 0x3FFFFFF))  # j
                elif r < 0.84:
                    words.append((3 << 26) | ((_WALK_BASE >> 2) & 0x3FFFFFF))  # jal
                else:
                    words.append(rng.getrandbits(32))
            elf = _WalkElf(words)
            every = [_WALK_BASE + 4 * i for i in range(size)]
            insns = (set(every) if rng.random() < 0.5
                     else set(rng.sample(every, max(1, size * 3 // 4))))
            start = min(insns)
            pool = every + [_WALK_BASE + 4 * size + 8, _WALK_BASE - 8]
            labels = set(rng.sample(pool, rng.randint(0, min(len(pool), 12))))
            stock = _stock_sp_exit_walk(elf, start, insns, labels)
            walked += bool(stock[1])
            with self.subTest(words=[f"{w:08x}" for w in words]):
                self.assertEqual(codegen._sp_exit_walk(elf, start, insns, labels,
                                                       ranges=_walk_span(elf)), stock)
        self.assertGreater(walked, 1000, "most random bodies must reach the walk itself")

    def test_a_fact_lost_between_fan_outs_is_fanned_out_again(self):
        """The second jr's state lacks a fact the first one sent to every label: a frame slot
        (the sw $s0 over the saved $sp), or a register value ($fp moved). Both are a fact
        of hub missing from the new state, so the second fan-out runs and the reload of $sp
        at label 8 becomes foreign, as it is for the previous walk."""
        slot_lost = [
            0x27BDFFE0,  # 0  addiu sp, sp, -32
            0x03A0F021,  # 1  addu  fp, sp, zero
            0xAFDD0008,  # 2  sw    sp, 8(fp)
            0x01000008,  # 3  jr    t0
            0x00000000,  # 4  nop
            0xAFD00008,  # 5  sw    s0, 8(fp): the saved $sp is overwritten
            0x01000008,  # 6  jr    t0
            0x00000000,  # 7  nop
            0x8FDD0008,  # 8  lw    sp, 8(fp)
            0x03E00008,  # 9  jr    ra
            0x00000000,  # 10 nop
        ]
        value_moved = list(slot_lost)
        value_moved[5] = 0x27BEFFF0  # 5  addiu fp, fp, -16: $fp is known, at another offset
        for name, words in (("slot", slot_lost), ("value", value_moved)):
            elf = _WalkElf(words)
            insns = {_WALK_BASE + 4 * i for i in range(len(words))}
            labels = {_WALK_BASE + 20, _WALK_BASE + 32}
            with self.subTest(name):
                result = codegen._sp_exit_walk(elf, _WALK_BASE, insns, labels,
                                               ranges=_walk_span(elf))
                self.assertEqual(result, _stock_sp_exit_walk(elf, _WALK_BASE, insns, labels))
                self.assertEqual(tuple([(a - _WALK_BASE) // 4 for a in sorted(part)]
                                       for part in result), ([9], [3, 6, 9], [8]))

    def test_an_order_dependent_body_keeps_its_stock_verdict(self):
        """A store through a register a join forgot misses the frame, so the verdict depends
        on the order the walk serves its worklist in; the skip keeps that order."""
        elf, insns, labels = _walk_flow(_ORDER_EXAMPLE)
        result = codegen._sp_exit_walk(elf, _WALK_BASE, insns, labels, ranges=_walk_span(elf))
        self.assertEqual(result, _stock_sp_exit_walk(elf, _WALK_BASE, insns, labels))
        guest, exits, foreign = ([(a - _WALK_BASE) // 4 for a in sorted(part)]
                                 for part in result)
        self.assertEqual((guest, exits, foreign), ([8], [8, 12], [7]))


def _j_word(index: int, op: int = 2) -> int:
    """j (or, with op 3, jal) to word ``index`` of a _WalkElf body."""
    return (op << 26) | (((_WALK_BASE >> 2) + index) & 0x3FFFFFF)


def _restore_set(target: set[int], before: set[int]) -> None:
    """Put a module-level set back as a test found it."""
    target.clear()
    target.update(before)


def _restore_totals(target: dict[str, int], before: dict[str, int]) -> None:
    """Put a module-level table of run totals back as a test found it."""
    target.clear()
    target.update(before)


class RegisterSpWriteExitTests(unittest.TestCase):
    """An exit after `addu sp, sp, reg` leaves $sp as the guest set it (#3576).

    GCC's MIPS eh_return epilogue adds the unwinder's stack adjustment in $v1 to $sp in the
    delay slot of its `jr ra`. Restoring the entry $sp at that exit undid the adjustment. A
    sum or difference of two registers written to $sp makes the exits it reaches the guest's,
    as a $sp load does (#1935), until the body writes $sp a known value or `move sp, reg`
    again, as an alloca's epilogue does, so such a body keeps its restore. Each such write is
    checked when it runs, as such a load is (_sp_load_check): the third set of the walk. An
    alloca's `subu sp, sp, reg` is no such write: it only lowers $sp inside the frame, so it
    is an ordinary adjustment, and a census build keeps wrapping its body (review of #3589).
    """

    _ADDU_SP_SP_V1 = 0x03A3E821  # addu sp, sp, v1
    _ADD_SP_SP_V1 = 0x03A3E820   # add  sp, sp, v1
    _SUBU_SP_SP_V1 = 0x03A3E823  # subu sp, sp, v1, an alloca's shape

    @staticmethod
    def _walk(words: list[int]) -> list[list[int]]:
        elf, insns, labels = _walk_flow(words)
        return [[(a - _WALK_BASE) // 4 for a in sorted(part)]
                for part in codegen._sp_exit_walk(elf, _WALK_BASE, insns, labels,
                                                  ranges=_walk_span(elf))]

    def test_an_exit_after_a_register_sp_write_keeps_the_guest_sp(self):
        """The issue's body: the exit returns with no restore, and the entry is the guest's."""
        owner = 0x00001000
        for name, write in (("addu", self._ADDU_SP_SP_V1), ("add", self._ADD_SP_SP_V1)):
            words = {
                owner: 0x27BDFFF0,       # addiu sp, sp, -16
                owner + 4: 0x27BD0010,   # addiu sp, sp, 16
                owner + 8: 0x03E00008,   # jr ra
                owner + 12: write,       # the stack adjustment, in the delay slot
            }
            previous_guest_entries = set(codegen.GUEST_SP_ENTRIES)
            try:
                codegen.GUEST_SP_ENTRIES.clear()
                with self.subTest(name), \
                        scratch_dir.TemporaryDirectory(prefix="sp_register_") as tmp:
                    path = Path(tmp) / "sp_register.elf"
                    path.write_bytes(_synthetic_elf(words, owner))
                    elf = analyze.Elf(os.fspath(path))
                    starts, ranges = analyze.analyze(elf)
                    body = "\n".join(codegen.emit_function(elf, owner, ranges, starts))
                    slot = body.index(f"sr_begin(s, 0x{owner + 12:08x}u, 0x{write:08x}u);")
                    after = [line.strip() for line in body[slot:].split("\n")[1:4]]
                    # The write is checked when it runs (_sp_load_check), as a move by a
                    # register: it leaves the frame only at or above the entry $sp. Then the
                    # exit returns with the verdict and no restore.
                    self.assertEqual(after[0], "if (s->r[29] >= _sp_entry) "
                                               "{ _sp_kept = SR_TAIL_RELEASES;", body)
                    self.assertEqual(after[2], "sr_tail_note_exit(_sp_kept, _sp_named); return; }",
                                     body)
                    self.assertNotIn("s->r[29] = _sp_entry; return;", body)
                    self.assertEqual(codegen.GUEST_SP_ENTRIES, {owner})
            finally:
                _restore_set(codegen.GUEST_SP_ENTRIES, previous_guest_entries)

    def test_a_move_by_a_register_is_checked_on_its_own_terms(self):
        """Third review of #3589: `addu sp, sp, reg` (either operand order, or `add`) moves $sp
        by a register, so a move down is an alloca by a negative size and stays in the frame;
        it leaves only at or above the entry $sp. A write of $sp from two other registers is a
        switch to wherever they point and keeps a load's full verdict."""
        cases = (
            ("addu sp, sp, v1", 0x03A3E821, True),
            ("addu sp, v1, sp", 0x007DE821, True),
            ("add sp, sp, v1", 0x03A3E820, True),
            ("addu sp, a0, a1", 0x0085E821, False),
            ("subu sp, a0, a1", 0x0085E823, False),
        )
        for name, word, adjust in cases:
            with self.subTest(name):
                self.assertTrue(codegen._writes_sp_from_registers(word))
                self.assertEqual(codegen._adjusts_sp_by_register(word), adjust)
                text = codegen._sp_load_check("LINE", adjust=codegen._adjusts_sp_by_register(word))
                if adjust:
                    self.assertIn("if (s->r[29] >= _sp_entry) {", text)
                    self.assertIn("sr_tail_release_bound(_sp_named, s->r[29], s->r[29])", text)
                    self.assertNotIn("_sp_load", text)
                else:
                    self.assertIn("if (s->r[29] < _sp_load || s->r[29] >= _sp_entry) {", text)
        self.assertFalse(codegen._adjusts_sp_by_register(0x03A2E823))   # subu sp, sp, v0

    def test_only_the_exits_the_write_reaches_are_the_guests(self):
        """The other path writes no $sp at all and makes a call before its exit: that exit
        keeps the restore."""
        words = [
            _beq_words(0, 4, 4, 0),     # 0 beq   a0, zero, 4
            0x00000000,                 # 1 nop
            0x03E00008,                 # 2 jr    ra
            self._ADDU_SP_SP_V1,        # 3 addu  sp, sp, v1
            0x0320F809,                 # 4 jalr  t9
            0x00000000,                 # 5 nop
            0x03E00008,                 # 6 jr    ra
            0x00000000,                 # 7 nop
        ]
        self.assertEqual(self._walk(words), [[2], [2, 6], [3]])

    def test_a_sum_into_another_register_keeps_the_restore(self):
        """Only a write to $sp hands $sp to the guest: `addu v0, a0, a1` and `subu v0, a0, a1`
        are ordinary words, so the exit keeps its restore and neither is checked (review of
        #3589, mutants MC and MC2). The register write of $sp makes the walk run, and the sums
        sit after `move sp, fp`, where nothing but them could drop the held restore."""
        words = [
            0x27BDFFE0,                 # 0 addiu sp, sp, -32
            0x03A0F021,                 # 1 addu  fp, sp, zero
            0x03A2E821,                 # 2 addu  sp, sp, v0
            0x03C0E821,                 # 3 addu  sp, fp, zero
            0x27BD0020,                 # 4 addiu sp, sp, 32
            0x00851023,                 # 5 subu  v0, a0, a1
            0x03E00008,                 # 6 jr    ra
            0x00851021,                 # 7 addu  v0, a0, a1, in the delay slot
        ]
        self.assertEqual(self._walk(words), [[], [6], [2]])

    def test_move_sp_from_an_unknown_fp_gives_the_contract_back(self):
        """A piece of a function moves $sp by a register sum, then frees through the $fp its
        head bound: $sp is not a known offset after `move sp, fp`, but the move keeps the
        contract, as it did before."""
        words = [
            0x03A2E821,                 # 0 addu  sp, sp, v0
            0x03C0E821,                 # 1 addu  sp, fp, zero
            0x8FBF001C,                 # 2 lw    ra, 28(sp)
            0x03E00008,                 # 3 jr    ra
            0x27BD0020,                 # 4 addiu sp, sp, 32
        ]
        self.assertEqual(self._walk(words), [[], [3], [0]])

    def test_an_alloca_freed_through_fp_keeps_the_restore(self):
        """`subu sp, sp, v0` allocates; `move sp, fp` frees it. The alloca is an ordinary
        adjustment, not a register write of $sp, so the walk does not run and the body is an
        ordinary one: no exit is the guest's, and nothing is checked (review of #3589)."""
        words = [
            0x27BDFFE0,                 # 0  addiu sp, sp, -32
            0x03A0F021,                 # 1  addu  fp, sp, zero
            0x03A2E823,                 # 2  subu  sp, sp, v0
            0x0320F809,                 # 3  jalr  t9
            0x00000000,                 # 4  nop
            0x03C0E821,                 # 5  addu  sp, fp, zero
            0x0320F809,                 # 6  jalr  t9
            0x00000000,                 # 7  nop
            0x03E00008,                 # 8  jr    ra
            0x27BD0020,                 # 9  addiu sp, sp, 32
        ]
        self.assertEqual(self._walk(words), [[], [], []])
        start = _WALK_BASE
        elf = _WalkElf(words)
        previous_guest_entries = set(codegen.GUEST_SP_ENTRIES)
        try:
            codegen.GUEST_SP_ENTRIES.clear()
            body = "\n".join(codegen.emit_function(
                elf, start, [(start, start + 4 * len(words))], {start},
                options=codegen.CodegenOptions(region_split_threshold=None)))
            self.assertIn("s->r[29] = _sp_entry; return;", body)
            self.assertNotIn("_sp_kept", body)
            self.assertNotIn("_sp_load", body)
            self.assertEqual(codegen.GUEST_SP_ENTRIES, set())
        finally:
            _restore_set(codegen.GUEST_SP_ENTRIES, previous_guest_entries)

    def _emit(self, words: list[int]) -> tuple[str, set[int]]:
        start = _WALK_BASE
        elf = _WalkElf(words)
        previous_guest_entries = set(codegen.GUEST_SP_ENTRIES)
        try:
            codegen.GUEST_SP_ENTRIES.clear()
            body = "\n".join(codegen.emit_function(
                elf, start, [(start, start + 4 * len(words))], {start},
                options=codegen.CodegenOptions(region_split_threshold=None)))
            return body, set(codegen.GUEST_SP_ENTRIES)
        finally:
            _restore_set(codegen.GUEST_SP_ENTRIES, previous_guest_entries)

    def test_the_issues_body_with_an_alloca_subu_keeps_the_restore(self):
        """`subu sp, sp, v1` (or `sub`) where the issue has `addu`: an alloca's shape, so the
        exit restores the entry $sp as before #3576, and nothing is checked."""
        for name, write in (("subu", self._SUBU_SP_SP_V1), ("sub", 0x03A3E822)):
            with self.subTest(name):
                words = [
                    0x27BDFFF0,         # 0 addiu sp, sp, -16
                    0x27BD0010,         # 1 addiu sp, sp, 16
                    0x03E00008,         # 2 jr    ra
                    write,              # 3 subu  sp, sp, v1 or sub sp, sp, v1
                ]
                self.assertEqual(self._walk(words), [[], [], []])
                body, guest = self._emit(words)
                self.assertIn("s->r[29] = _sp_entry; return;", body)
                self.assertNotIn("_sp_load", body)
                self.assertEqual(guest, set())

    def test_a_subu_of_a_register_known_negative_is_a_register_write(self):
        """#3858: `subu sp, sp, t8` with t8 known to be negative moves $sp up, as the issue's
        `addu` does, so the exit it reaches is the guest's and the subu is checked as a load
        is. The walk knows t8 from `addiu`, from `lui`/`ori`, and through a move."""
        subu_t8, subu_t9 = 0x03B8E823, 0x03B9E823   # subu sp, sp, t8 / t9
        cases = {
            "addiu": [0x2418FFA0, 0x00000000, subu_t8],             # addiu t8, zero, -0x60
            "lui/ori": [0x3C18FFFF, 0x3718FFA0, subu_t8],           # lui t8; ori t8, t8, ..
            "move": [0x2418FFA0, 0x0300C821, subu_t9],              # ..; addu t9, t8, zero
            "sub": [0x2418FFA0, 0x00000000, 0x03B8E822],            # ..; sub sp, sp, t8
        }
        for name, (first, second, write) in cases.items():
            with self.subTest(name):
                words = [
                    0x27BDFFF0,         # 0 addiu sp, sp, -16
                    first,              # 1
                    second,             # 2
                    0x03E00008,         # 3 jr    ra
                    write,              # 4 the subu, in the delay slot
                ]
                self.assertEqual(self._walk(words), [[3], [3], [4]])
                body, guest = self._emit(words)
                self.assertIn("if (s->r[29] < _sp_load || s->r[29] >= _sp_entry) {", body)
                self.assertNotIn("s->r[29] = _sp_entry; return;", body)
                self.assertEqual(guest, {_WALK_BASE})

    def test_a_subu_of_a_register_not_known_negative_stays_an_alloca(self):
        """#3858: a subu whose register the walk does not know to be negative on every path is
        an alloca, as before: known positive, overwritten by a value the walk does not know,
        negative on one path only, forgotten across a call, or $ra's, written by the link of
        a `bal` that is no call. The walk runs, since the body starts a known value, and finds
        no exit of the guest's, and nothing is checked."""
        subu_t8, subu_ra = 0x03B8E823, 0x03BFE823             # subu sp, sp, t8 / ra
        cases = {
            "positive": ([0x24180060, 0x00000000, 0x00000000], subu_t8),  # addiu t8, zero, 0x60
            "overwritten": ([0x2418FFA0, 0x8C980000, 0x00000000], subu_t8),  # ..; lw t8, 0(a0)
            "one path": ([_beq_words(0, 3, 4, 0), 0x00000000, 0x2418FFA0], subu_t8),
            "call": ([0x2418FFA0, 0x0320F809, 0x00000000], subu_t8),      # ..; jalr t9; nop
            "link": ([0x241FFFA0, 0x04110001, 0x00000000], subu_ra),      # addiu ra; bal .+8
        }
        for name, (head, write) in cases.items():
            with self.subTest(name):
                words = [*head, 0x03E00008, write]                      # jr ra; the subu
                exit_at = 3
                self.assertEqual(self._walk(words), [[], [exit_at], []])
                body, guest = self._emit(words)
                self.assertNotIn("_sp_load", body)
                self.assertNotIn("_sp_kept", body)
                self.assertEqual(guest, set())

    def test_a_subu_at_a_join_is_decided_on_every_path(self):
        """#3858, review of #3873: a branch whose two paths join at the subu, in the slot of
        `jr ra` or as a word before it. The subu raises $sp only when both paths give its
        register the same negative value; when one gives a positive or unknown one it is an
        alloca, whichever path the walk reaches the join by first (the fall-through comes first
        from the worklist)."""
        nop, jr_ra, subu_t8 = 0x00000000, 0x03E00008, 0x03B8E823
        neg, pos, load = 0x2418FFA0, 0x24180060, 0x8C980000  # addiu t8, -0x60 / 0x60; lw t8
        cases = {
            "unknown when taken": (neg, load, False),
            "positive when taken": (neg, pos, False),
            "unknown on the fall-through": (load, neg, False),
            "negative on both": (neg, neg, True),
        }
        forms = {
            # beq t1, t2 to the taken path; the fall-through's t8; jr ra; subu sp, sp, t8;
            # the taken path's t8; b to the jr.
            "slot": (lambda fall, taken: [_beq_words(0, 5), nop, fall, jr_ra, subu_t8,
                                          taken, _beq_words(6, 3, 0, 0), nop],
                     3, [3, 8], 4),
            # The same with the subu a word of its own before the jr, and the b to the subu.
            "word": (lambda fall, taken: [_beq_words(0, 6), nop, fall, subu_t8, jr_ra, nop,
                                          taken, _beq_words(7, 3, 0, 0), nop],
                     4, [4, 9], 3),
        }
        for form, (build, exit_at, exits, write_at) in forms.items():
            for name, (fall, taken, checked) in cases.items():
                with self.subTest(form=form, case=name):
                    words = build(fall, taken)
                    self.assertEqual(self._walk(words), [
                        [exit_at] if checked else [], exits, [write_at] if checked else []])
                    body, entries = self._emit(words)
                    self.assertEqual("_sp_load" in body, checked)
                    self.assertEqual(entries, {_WALK_BASE} if checked else set())

    def test_a_subu_in_a_slot_a_branch_also_reaches_is_decided_both_ways(self):
        """#3858, review of #3873: the subu is the slot of `jalr t9` and the target of a later
        branch. It is one address, checked or not as a whole, so it raises $sp only when t8
        holds the same negative value both ways: run as the slot (before the call) and reached
        by the branch (after it, which forgets t8 unless the body sets it again)."""
        nop, jr_ra, jalr_t9, subu_t8 = 0x00000000, 0x03E00008, 0x0320F809, 0x03B8E823
        neg = 0x2418FFA0                                       # addiu t8, zero, -0x60
        cases = {
            "forgotten by the call": ([neg, jalr_t9, subu_t8, _beq_words(3, 2, 4, 0), nop,
                                       jr_ra, nop], [], [5], []),
            "set again after it": ([neg, jalr_t9, subu_t8, neg, _beq_words(4, 2, 4, 0), nop,
                                    jr_ra, nop], [6], [6], [2]),
        }
        for name, (words, guest, exits, foreign) in cases.items():
            with self.subTest(name):
                self.assertEqual(self._walk(words), [guest, exits, foreign])
                body, entries = self._emit(words)
                self.assertEqual("_sp_load" in body, bool(foreign))
                self.assertEqual(entries, {_WALK_BASE} if foreign else set())

    def test_a_slot_of_the_frame_is_read_through_any_register(self):
        """A copy of $sp that the body saved in its frame is a known value when it comes back, whichever
        register the load goes through (#6201). Moved into $sp it stays in the frame, so the exit keeps its
        restore. A word that the body never stored there is another stack's."""
        for name, load, own in (("through s1", 0x8E250010, True),            # lw a1, 16(s1)
                                ("through sp", 0x8FA50010, True),            # lw a1, 16(sp)
                                ("another word", 0x8E250014, False)):        # lw a1, 20(s1)
            words = [
                0x27BDFFE0,         # 0 addiu sp, sp, -32
                0x03A08821,         # 1 addu  s1, sp, zero
                0xAFB10010,         # 2 sw    s1, 16(sp)
                load,               # 3
                0x00A0E821,         # 4 addu  sp, a1, zero
                0x03E00008,         # 5 jr    ra
                0x27BD0020,         # 6 addiu sp, sp, 32
            ]
            with self.subTest(name):
                self.assertEqual(self._walk(words), [[], [], []] if own else [[5], [5], [4]])
                body, guest = self._emit(words)
                self.assertEqual("s->r[29] = _sp_entry; return;" in body, own)
                self.assertEqual(guest, set() if own else {_WALK_BASE})

    def test_a_known_value_after_a_register_write_gives_the_contract_back(self):
        """After a register write of $sp, a write of a known offset from the entry $sp gives
        the contract back, as `move sp, reg` does: a reload of the saved $sp from the frame's
        own slot (the #1935 free), or `addiu sp, fp, imm` with $fp known. The exit keeps its
        restore (review of #3589 at 6cbb327, mutant R9)."""
        reload = [
            0x27BDFFE0,                 # 0 addiu sp, sp, -32
            0x03A0F021,                 # 1 addu  fp, sp, zero
            0xAFDD0008,                 # 2 sw    sp, 8(fp)
            0x03A2E821,                 # 3 addu  sp, sp, v0
            0x0320F809,                 # 4 jalr  t9
            0x00000000,                 # 5 nop
            0x8FDD0008,                 # 6 lw    sp, 8(fp)
            0x03E00008,                 # 7 jr    ra
            0x27BD0020,                 # 8 addiu sp, sp, 32
        ]
        through_fp = [
            0x27BDFFE0,                 # 0 addiu sp, sp, -32
            0x03A0F021,                 # 1 addu  fp, sp, zero
            0x03A2E821,                 # 2 addu  sp, sp, v0
            0x27DD0000,                 # 3 addiu sp, fp, 0
            0x03E00008,                 # 4 jr    ra
            0x27BD0020,                 # 5 addiu sp, sp, 32
        ]
        for name, words, walk in (("reload", reload, [[], [7], [3]]),
                                  ("through-fp", through_fp, [[], [4], [2]])):
            with self.subTest(name):
                self.assertEqual(self._walk(words), walk)
                body, guest = self._emit(words)
                self.assertIn("s->r[29] = _sp_entry; return;", body)
                self.assertNotIn("sr_tail_note_exit", body)
                self.assertEqual(guest, set())

    # Whether an instruction gives $sp a new value, worked out by hand from the fields of its encoding
    # (#6201, MIPS32 Volume II and Allegrex's own forms). Neither classifier made these answers, so a fault
    # that both share shows here.
    NEW_SP = {
        0x7CBDF804: "ins sp, a1, 0, 32", 0x7CBDD804: "ins sp, a1, 0, 28", 0x7CBD5904: "ins sp, a1, 4, 8",
        0x7FBDF804: "ins sp, sp, 0, 32", 0x7C1DF804: "ins sp, zero, 0, 32", 0x7C1D8004: "ins sp, zero, 0, 17",
        0x7C1D3904: "ins sp, zero, 4, 4", 0x7CBDF800: "ext sp, a1, 0, 32", 0x7FBD3900: "ext sp, sp, 4, 8",
        0x7C05E8A0: "wsbh sp, a1", 0x7C05E8E0: "wsbw sp, a1", 0x7C1DE8E0: "wsbw sp, sp",
        0x7C05EC20: "seb sp, a1", 0x7C05EE20: "seh sp, a1", 0x7C05ED20: "bitrev sp, a1",
        0x8FBD0010: "lw sp, 16(sp)", 0x8CBD0010: "lw sp, 16(a1)", 0xC3BD0010: "ll sp, 16(sp)",
        0xE0BD0010: "sc sp, 16(a1)", 0x8BBD0013: "lwl sp, 19(sp)", 0x9BBD0010: "lwr sp, 16(sp)",
        0x88BD0013: "lwl sp, 19(a1)", 0x98BD0011: "lwr sp, 17(a1)", 0x83BD0000: "lb sp, 0(sp)",
        0x87BD0000: "lh sp, 0(sp)", 0x93BD0000: "lbu sp, 0(sp)", 0x97BD0000: "lhu sp, 0(sp)",
        0x24BD0000: "addiu sp, a1, 0", 0x20BD0000: "addi sp, a1, 0", 0x37BD0020: "ori sp, sp, 32",
        0x34BD0000: "ori sp, a1, 0", 0x33BDFFF0: "andi sp, sp, 0xfff0", 0x3BBD0020: "xori sp, sp, 32",
        0x2BBD0000: "slti sp, sp, 0", 0x2FBD0000: "sltiu sp, sp, 0", 0x3C1D09FF: "lui sp, 0x9ff",
        0x00A0E821: "addu sp, a1, zero", 0x00A6E821: "addu sp, a1, a2", 0x00A6E820: "add sp, a1, a2",
        0x00BDE823: "subu sp, a1, sp", 0x00BDE822: "sub sp, a1, sp", 0x00A6E824: "and sp, a1, a2",
        0x03A5E825: "or sp, sp, a1", 0x00A0E825: "or sp, a1, zero", 0x00BDE826: "xor sp, a1, sp",
        0x03A5E827: "nor sp, sp, a1", 0x003DE902: "rotr sp, sp, 4", 0x0005E800: "sll sp, a1, 0",
        0x0005E902: "srl sp, a1, 4", 0x0005E903: "sra sp, a1, 4", 0x00BDE804: "sllv sp, sp, a1",
        0x00BDE806: "srlv sp, sp, a1", 0x00BDE846: "rotrv sp, sp, a1", 0x00BDE807: "srav sp, sp, a1",
        0x00A6E80A: "movz sp, a1, a2", 0x00BDE80B: "movn sp, a1, sp", 0x0000E810: "mfhi sp",
        0x0000E812: "mflo sp", 0x00A0E816: "clz sp, a1", 0x00A0E817: "clo sp, a1",
        0x00A6E82A: "slt sp, a1, a2", 0x00A6E82B: "sltu sp, a1, a2", 0x03A5E82C: "max sp, sp, a1",
        0x00BDE82D: "min sp, a1, sp", 0x441D6000: "mfc1 sp, f12", 0x445DF800: "cfc1 sp, $31",
        0x487D0000: "mfv sp, S000", 0x487D0080: "mfvc sp, $128", 0x401D7000: "mfc0 sp, EPC",
    }
    SAME_SP = {
        # The adjustments of a frame, by name.
        0x27BDFFE0: "addiu sp, sp, -32", 0x23BDFFE0: "addi sp, sp, -32", 0x03A5E821: "addu sp, sp, a1",
        0x00BDE821: "addu sp, a1, sp", 0x03A5E820: "add sp, sp, a1", 0x00BDE820: "add sp, a1, sp",
        0x03A5E823: "subu sp, sp, a1", 0x03A5E822: "sub sp, sp, a1", 0x03A5E824: "and sp, sp, a1",
        0x00BDE824: "and sp, a1, sp", 0x001DE900: "sll sp, sp, 4", 0x001DE902: "srl sp, sp, 4",
        0x001DE903: "sra sp, sp, 4", 0x7C1D2804: "ins sp, zero, 0, 6", 0x7C1D7804: "ins sp, zero, 0, 16",
        # Another destination, or none. Some hold 29 in a field that names no general register they write.
        0x00000000: "nop", 0x7FA5F804: "ins a1, sp, 0, 32", 0x7CC5E804: "ins a1, a2, 0, 30",
        0x7FA5E800: "ext a1, sp, 0, 30", 0x7C1D28E0: "wsbw a1, sp", 0x8FA50010: "lw a1, 16(sp)",
        0xACBD0010: "sw sp, 16(a1)", 0xA8BD0013: "swl sp, 19(a1)", 0xB8BD0010: "swr sp, 16(a1)",
        0xC7BD0010: "lwc1 f29, 16(sp)", 0xE7BD0010: "swc1 f29, 16(sp)", 0xCBBD0010: "lv.s, 16(sp)",
        0xDBBD0010: "lv.q, 16(sp)", 0xBFBD0000: "cache 29, 0(sp)", 0x27A5FFE0: "addiu a1, sp, -32",
        0x14BD0000: "bne a1, sp", 0x03BD2821: "addu a1, sp, sp", 0x03A0E811: "mthi sp", 0x03A0E813: "mtlo sp",
        0x03BDE818: "mult sp, sp", 0x03BDE819: "multu sp, sp", 0x03BDE81A: "div sp, sp", 0x03BDE81B: "divu sp, sp",
        0x03BDE81C: "madd sp, sp", 0x03BDE81D: "maddu sp, sp", 0x03BDE82E: "msub sp, sp",
        0x03BDE82F: "msubu sp, sp", 0x0000E80C: "syscall", 0x0000E80D: "break", 0x0000E80F: "sync",
        0x449D6000: "mtc1 sp, f12", 0x44DDF800: "ctc1 sp, $31", 0x461D6000: "add.s f0, f12, f29",
        0x48FD0000: "mtv sp, S000", 0x48FD0080: "mtvc sp, $128", 0x409D7000: "mtc0 sp, EPC",
    }

    def _in_c(self, words: list[int]) -> list[list[int]]:
        """What src/rt/recomp.h says of each word: sr_copy_source, whether that is a move of another register
        into $sp, and sr_replaces_sp."""
        assert CC is not None
        with scratch_dir.TemporaryDirectory(prefix="copies_") as tmp:
            source, exe = Path(tmp) / "copies.c", Path(tmp) / "copies.exe"
            source.write_text(
                '#include "recomp.h"\n#include <stdio.h>\nint main(void) {\n    unsigned word;\n'
                '    while (scanf("%x", &word) == 1) {\n        uint32_t dest = 0u;\n'
                "        const uint32_t from = sr_copy_source(word, &dest);\n"
                '        printf("%u %d %d\\n", from, from != 0u && from != 29u && dest == 29u, sr_replaces_sp(word));\n'
                "    }\n    return 0;\n}\n", encoding="ascii")
            compiled = subprocess.run(
                [CC, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-I", str(ROOT / "src" / "rt"),
                 "-I", str(ROOT / "src" / "core"), str(source), "-o", str(exe)],
                capture_output=True, text=True)
            self.assertEqual(compiled.returncode, 0, compiled.stderr)
            run = subprocess.run([str(exe)], input="\n".join(f"{word:x}" for word in words),
                                 capture_output=True, text=True, check=True)
        found = [[int(field) for field in line.split()] for line in run.stdout.splitlines()]
        self.assertEqual(len(found), len(words))
        return found

    def test_generated_code_knows_every_new_stack_pointer(self):
        self.assertEqual([name for word, name in self.NEW_SP.items() if not codegen._replaces_sp(word)], [])
        self.assertEqual([name for word, name in self.SAME_SP.items() if codegen._replaces_sp(word)], [])

    @unittest.skipUnless(CC, "TOOLCHAIN_MISSING: gcc is required to compile the rule in src/rt/recomp.h")
    def test_the_interpreter_knows_every_new_stack_pointer(self):
        for table, expected in ((self.NEW_SP, 1), (self.SAME_SP, 0)):
            found = self._in_c(list(table))
            self.assertEqual([name for name, (_, _, sets) in zip(table.values(), found, strict=True)
                              if sets != expected], [])

    @unittest.skipUnless(CC, "TOOLCHAIN_MISSING: gcc is required to compile the rule in src/rt/recomp.h")
    def test_both_tiers_read_the_same_words_as_copies(self):
        """codegen's _copy_source, _moves_into_sp and _replaces_sp answer as sr_copy_source and sr_replaces_sp
        do for the interpreter, over every opcode and function with $zero, $sp and other registers."""
        registers = (0, 1, 5, 29)
        words = [op << 26 | rs << 21 | rt << 16 | low
                 for op in range(64) for rs in (*registers, 2, 3, 7) for rt in registers
                 for low in ((rd << 11 | sa << 6 | fn for rd in registers for sa in (0, 1) for fn in range(64))
                             if op in (0, 0x1F) else (0, 4, 0x20, 0x8000, 0xFFFF))]
        # ins: both ends of its field decide, so every pair of them.
        words += [0x7C1D0004 | rs << 21 | last << 11 | first << 6
                  for rs in (0, 5) for last in range(32) for first in range(32)]
        expected = [[codegen._copy_source(word), int(codegen._moves_into_sp(word)), int(codegen._replaces_sp(word))]
                    for word in words]
        found = self._in_c(words)
        self.assertEqual([(hex(w), e, f) for w, e, f in zip(words, expected, found, strict=True) if e != f], [])
        self.assertIn([5, 1, 1], expected)


class _StraddlingRelocations:
    """A relocatable module's model with one relocation site at ``at`` (a byte address)."""

    relocatable = True

    def __init__(self, at: int) -> None:
        self.at = at

    def site(self, address: int):
        return SimpleNamespace(kind="lo16", constant=0) if address == self.at else None


class RefusedBodyFrameWalkTests(unittest.TestCase):
    """A body that emission is certain to refuse is not walked (#3462).

    One module had 772 entries whose bodies each held the same 265k words and the same
    transfer in a delay slot: each entry ran the frame walk over its body, and emission then
    refused the body at that word, so every walk's answer was thrown away. Emission refuses
    such a body whatever the walk answers, so it gives the same refusal without it.
    """

    def setUp(self) -> None:
        previous = codegen.ADDRESS_SPACE
        self.addCleanup(setattr, codegen, "ADDRESS_SPACE", previous)
        self.addCleanup(_restore_set, codegen.GUEST_SP_ENTRIES, set(codegen.GUEST_SP_ENTRIES))
        for table in self._STATS:
            self.addCleanup(_restore_totals, table, dict(table))

    _STATS = (codegen.PROMOTION_STATS, codegen.SV_STATS, codegen.STATE_RESUME_STATS)

    @classmethod
    def _emission(cls, elf, start, span, known, options, regions=None):
        """What emit_function gives: its text, or the refusal or stop it raised, whether the
        entry joined GUEST_SP_ENTRIES, and what it added to the run's totals (PROMOTION_STATS,
        which the CODEGEN_PROMOTION line prints, SV_STATS and STATE_RESUME_STATS), all of
        which outlive a refusal."""
        codegen.GUEST_SP_ENTRIES.clear()
        for table in cls._STATS:
            for key in table:
                table[key] = 0
        try:
            result = ("text", tuple(codegen.emit_function(elf, start, span, known,
                                                          options=options, regions=regions)))
        except Exception as exc:  # every stop must match, not only Unsupported
            result = (type(exc).__name__, str(exc))
        return (result, start in codegen.GUEST_SP_ENTRIES,
                tuple(tuple(sorted(table.items())) for table in cls._STATS))

    def _module_entries(self, slot_word=True):
        """Six entries that each branch into one shared region (ten-word blocks with labels,
        computed jumps and a `lw sp`) and then to a shared `jr ra` holding a `j` in its delay
        slot, or, without slot_word, ending the image so that its delay slot cannot be read."""
        region = SpExitWalkFanOutTests._blocks_body(300, 3462)
        tail = 48 + len(region)
        entries, words = [], []
        for _ in range(6):
            at = len(words)
            entries.append(_WALK_BASE + 4 * at)
            words += [0x27BDFFF0, _beq_words(at + 1, 48), 0,  # addiu sp,-16; beq -> region; nop
                      0x27BD0010, _beq_words(at + 4, tail, 0, 0), 0,  # addiu sp,16; b tail; nop
                      0, 0]
        words += region + [0x03E00008]                       # tail: jr ra
        if slot_word:
            words.append(_j_word(0))                         # j (in the slot)
        slot = _WALK_BASE + 4 * (len(words) - 1 if slot_word else len(words))
        span = [(_WALK_BASE, _WALK_BASE + 4 * len(words))]
        return _WalkElf(words), entries, span, slot

    def test_shared_region_walks(self):
        """Count words read for the shared refusal in #3462, not elapsed time.
        The slot refusal is the project's rule in _delay_slot_word_lines (spec 3.4).
        """
        count = 80
        words = []
        entries = []
        for _ in range(count):
            entries.append(_WALK_BASE + 4 * len(words))
            words += [0x27BDFFF0, _beq_words(len(words) + 1, count * 4, 0, 0), 0, 0]
        for _ in range(256):
            words += [0x25080001, _beq_words(len(words) + 1, len(words)), 0, 0]
        words += [0x8C9D0000, 0x03E00008, _j_word(0)]
        image = {_WALK_BASE + 4 * i: w for i, w in enumerate(words)}
        reads = 0
        read = codegen.read32

        def counted(elf, addr):
            nonlocal reads
            reads += 1
            return read(elf, addr)

        elf = analyze.Elf(_synthetic_elf(image, entries[0]))
        check = codegen.emitter_seed_check(
            elf, options=codegen.CodegenOptions(region_split_threshold=512))
        with unittest.mock.patch.object(codegen, "read32", counted):
            results = check(entries, analyze.exec_ranges(elf))
        reason = f"control in delay slot at 0x{max(image):08x}"
        self.assertEqual(results, dict.fromkeys(entries, reason))
        self.assertLess(reads, 12 * len(words))

    def test_shared_region_preserves_each_entry(self):
        """Compare with separate walks of the #3462 fixture, including a different
        frame and a word that refuses before the shared slot."""
        options = codegen.CodegenOptions(region_split_threshold=512)
        for refused in (False, True):
            elf, entries, span, _ = self._module_entries()
            if refused:
                elf.words[8] = 0x00401082  # srl with a nonzero rs
            else:
                elf.words[-1] = 0
                elf.words[8 * (len(entries) - 1)] = 0x27BDFFE0  # addiu sp,-32
            known = set(entries)
            regions = codegen._Regions()
            separate = [self._emission(elf, a, span, known, options) for a in entries]
            with unittest.mock.patch.object(codegen, "_sp_exit_walk", wraps=codegen._sp_exit_walk) as walk:
                shared = [self._emission(elf, a, span, known, options, regions) for a in entries]
                self.assertEqual(shared, separate)
                self.assertEqual(walk.call_count, 0 if refused else 2)
            if refused:
                self.assertNotEqual(separate[0][0], separate[1][0])
            else:
                self.assertTrue(all(result[0][0] == "text" for result in separate))

    def test_entries_refused_at_one_word_are_never_walked(self):
        elf, entries, span, slot = self._module_entries()
        codegen.ADDRESS_SPACE = codegen.AddressSpace("sr_test_module_base", "m0")
        walked = []
        stock_walk = codegen._sp_exit_walk

        def counting_walk(*args, **kwargs):
            walked.append(args[1])
            return stock_walk(*args, **kwargs)

        options = codegen.CodegenOptions()
        refusal = ("Unsupported", f"control in delay slot at 0x{slot:08x}")
        with unittest.mock.patch.object(codegen, "_sp_exit_walk", counting_walk):
            outcomes = [self._emission(elf, e, span, set(entries), options) for e in entries]
            self.assertEqual([outcome[:2] for outcome in outcomes],
                             [(refusal, False)] * len(entries))
            # Before #3462 each entry walked its body: 6 walks, every answer thrown away.
            self.assertEqual(walked, [])
            # With the walk, emission refuses the same way, at the same word.
            with unittest.mock.patch.object(codegen, "_frame_walk_discarded",
                                            lambda *_args: False):
                walked_outcomes = [self._emission(elf, e, span, set(entries), options)
                                   for e in entries]
            self.assertEqual(walked_outcomes, outcomes)
            self.assertEqual(walked, entries)

    def test_entries_refused_at_an_unreadable_delay_slot_are_never_walked(self):
        """The other refusal _frame_walk_discarded foresees: the shared `jr ra` is the image's
        last word, so its delay slot cannot be read and emission refuses every body there."""
        elf, entries, span, slot = self._module_entries(slot_word=False)
        codegen.ADDRESS_SPACE = codegen.AddressSpace("sr_test_module_base", "m0")
        walked = []
        stock_walk = codegen._sp_exit_walk

        def counting_walk(*args, **kwargs):
            walked.append(args[1])
            return stock_walk(*args, **kwargs)

        options = codegen.CodegenOptions()
        refusal = ("Unsupported", f"unreadable delay slot at 0x{slot:08x}")
        with unittest.mock.patch.object(codegen, "_sp_exit_walk", counting_walk):
            outcomes = [self._emission(elf, e, span, set(entries), options) for e in entries]
            self.assertEqual([outcome[:2] for outcome in outcomes],
                             [(refusal, False)] * len(entries))
            self.assertEqual(walked, [])
            with unittest.mock.patch.object(codegen, "_frame_walk_discarded",
                                            lambda *_args: False):
                walked_outcomes = [self._emission(elf, e, span, set(entries), options)
                                   for e in entries]
            self.assertEqual(walked_outcomes, outcomes)
            self.assertEqual(walked, entries)

    def test_executable_entries_refused_at_one_word_are_never_walked(self):
        """The main executable's half of #3462: hundreds of its entries reach one large region
        and stop at the same unsupported opcode or reserved word there. The stack census counts
        a refused entry too, so it keeps the walk."""
        walked = []
        stock_walk = codegen._sp_exit_walk

        def counting_walk(*args, **kwargs):
            walked.append(args[1])
            return stock_walk(*args, **kwargs)

        options = codegen.CodegenOptions()
        for name, word, reason in (("unsupported opcode", 0x4C000000, "opcode 0x13"),
                                   ("reserved word", 0x00000005, "SPECIAL funct 0x05")):
            elf, entries, span, _slot = self._module_entries()
            at = _WALK_BASE + 4 * (len(elf.words) - 1)
            elf.words[-1] = word                        # the slot of the shared `jr ra`
            refusal = ("Unsupported", f"{reason} at 0x{at:08x}")
            with self.subTest(name), \
                    unittest.mock.patch.object(codegen, "_sp_exit_walk", counting_walk):
                walked.clear()
                outcomes = [self._emission(elf, e, span, set(entries), options)
                            for e in entries]
                self.assertEqual(walked, [])
                self.assertEqual([outcome[:2] for outcome in outcomes],
                                 [(refusal, False)] * len(entries))
                with unittest.mock.patch.object(codegen, "_frame_walk_discarded",
                                                lambda *_args: False):
                    self.assertEqual([self._emission(elf, e, span, set(entries), options)
                                      for e in entries], outcomes)
                self.assertEqual(walked, entries)
                walked.clear()
                codegen.GUEST_SP_ENTRIES.clear()
                for entry in entries:
                    with self.assertRaisesRegex(codegen.Unsupported, reason):
                        codegen.emit_function(elf, entry, span, set(entries), options=options,
                                              stack_census=True)
                self.assertEqual(walked, entries)
                self.assertEqual(codegen.GUEST_SP_ENTRIES, set(entries))

    def test_a_word_judged_untranslatable_is_refused_in_line_and_as_a_slot(self):
        """_word_never_translates answers from tables; the emitter must refuse every word it
        judges, in both places a body emits one, with and without the LLE CPU."""
        rng = random.Random(3462)
        words = [(op << 26) | rng.getrandbits(26) for op in range(64) for _ in range(24)]
        words += [(rng.getrandbits(20) << 6) | funct for funct in range(64) for _ in range(6)]
        words += [(1 << 26) | (rng.getrandbits(5) << 21) | (rt << 16) | rng.getrandbits(16)
                  for rt in range(32) for _ in range(6)]
        for lle_cpu in (False, True):
            options = codegen.CodegenOptions(lle_cpu=lle_cpu)
            judged = [w for w in words if not codegen.is_control(w)
                      and codegen._word_never_translates(w, options)]
            self.assertGreater(len(judged), 400)
            for word in judged:
                with self.subTest(word=f"{word:08x}", lle_cpu=lle_cpu):
                    with self.assertRaises(codegen.Unsupported):
                        codegen.normal_line(0x1000, word, options=options)
                    with self.assertRaises(codegen.Unsupported):
                        codegen.delay_slot_lines(0x1004, word, 0x1000, options=options)

    def test_a_relocation_the_walk_refuses_first_keeps_the_walk(self):
        """The walk refuses the relocation of a `jal .+8` the moment it meets it, in its own
        order: here before emission would reach the transfer in a delay slot at word 4. The
        `jal` moves through many words, so the body's words come in many orders: the answer
        must not depend on whether the refused word or the `jal` is met first."""
        for at in range(6, 60):
            words = [_beq_words(0, at), 0, 0x8C9D0000, 0x03E00008, _j_word(0)] + [0] * (at - 5)
            words += [_j_word(at + 2, op=3), 0, 0x03E00008, 0]   # jal .+8 (reads the PC)
            elf = _WalkElf(words)
            span = [(_WALK_BASE, _WALK_BASE + 4 * len(words))]
            jal = _WALK_BASE + 4 * at
            codegen.ADDRESS_SPACE = codegen.AddressSpace(
                "sr_test_module_base", "m0", relocations=_StraddlingRelocations(jal + 2))
            refusal = f"relocation straddles the instruction at 0x{jal:08x}"
            with self.subTest(jal_word=at):
                outcome = self._emission(elf, _WALK_BASE, span, {_WALK_BASE},
                                         codegen.CodegenOptions())
                self.assertEqual(outcome[:2], (("Unsupported", refusal), False))

    def test_a_relocation_refused_after_an_untranslatable_word_keeps_the_walk(self):
        """The same for a word that never translates: it stands before the `jal .+8`, so
        emission alone would name that word, but the walk names the relocation first."""
        for name, word in (("unsupported opcode", 0x4C000000), ("reserved word", 0x00000005)):
            words = [0, 0, 0x8C9D0000, word, 0, 0, _j_word(8, op=3), 0, 0x03E00008, 0]
            jal = _WALK_BASE + 4 * 6                                 # jal .+8 (reads the PC)
            codegen.ADDRESS_SPACE = codegen.AddressSpace(
                "sr_test_module_base", "m0", relocations=_StraddlingRelocations(jal + 2))
            refusal = f"relocation straddles the instruction at 0x{jal:08x}"
            with self.subTest(name):
                outcome = self._emission(_WalkElf(words), _WALK_BASE,
                                         [(_WALK_BASE, _WALK_BASE + 4 * len(words))],
                                         {_WALK_BASE}, codegen.CodegenOptions())
                self.assertEqual(outcome[:2], (("Unsupported", refusal), False))

    def test_shared_region_before_calling_entries(self):
        """The #3462 cache must keep the earlier code and check the host stack only for callers."""
        # The branch also makes the callee a local label in the unsplit walk.
        words = [_beq_words(0, 4), 0, 0x03E00008, 0, 0x03E00008, 0, 0, 0,
                 _j_word(0), 0, 0, 0, _j_word(0), 0, 0, 0,
                 _j_word(4, 3), 0, _j_word(0), 0,
                 0x0511FFEF, 0, _j_word(0), 0]  # bgezal t0, word 4
        elf = _WalkElf(words)
        known = {_WALK_BASE + 4 * i for i in (4, 8, 12, 16, 20)}
        options = codegen.CodegenOptions(region_split_threshold=None)
        regions = codegen._Regions()
        for start in sorted(known):
            with self.subTest(start=hex(start)):
                args = elf, start, _walk_span(elf), known, options
                expected = self._emission(*args)
                self.assertEqual(expected[0][0], "text")
                self.assertEqual(self._emission(*args, regions), expected)

    def test_shared_region_keeps_each_heads_own_sp_writes(self):
        """The #3462 cache may not give a head the checks of an equal head elsewhere (#5992), nor
        one that runs on into another entry the answer of one that falls off its span (#5991)."""
        move_s1, move_fp, lw_sp, jr_ra = 0x0220E821, 0x03C0E821, 0x8C9D0000, 0x03E00008
        above = [[move_s1, _beq_words(at + 1, 8, 0, 0), 0, 0] for at in (0, 4)]
        ends = [[move_s1, _beq_words(at + 1, 12), 0, move_fp, *rest]
                for at, rest in ((0, (0, 0)), (6, (jr_ra, 0)))]
        # The branch's target loads $sp and comes back by a move, or loads it and returns.
        for name, words, starts, gap in (
                ("the head goes above its frame", [*above[0], *above[1], lw_sp, move_fp, _j_word(8), 0],
                 (0, 4, 8), None),
                ("the head runs on", [*ends[0], *ends[1], lw_sp, jr_ra, 0, 0], (0, 6, 10), (4, 6))):
            elf = _WalkElf(words)
            spans = _walk_span(elf)
            if gap is not None:
                spans = [(_WALK_BASE, _WALK_BASE + 4 * gap[0]), (_WALK_BASE + 4 * gap[1], spans[0][1])]
            regions, options = codegen._Regions(), codegen.CodegenOptions()
            for word in starts[:2]:
                with self.subTest(name, entry=word):
                    args = elf, _WALK_BASE + 4 * word, spans, {_WALK_BASE + 4 * w for w in starts}, options
                    expected = self._emission(*args)
                    self.assertEqual(self._emission(*args, regions), expected)
            self.assertIn("sr_sp_set_away(", "".join(expected[0][1]), "the last head has a check")

    def test_interleaved_region_preserves_address_order(self):
        """A pseudo-direct jump can land between unaligned head words (#3462 review)."""
        for base, slot in ((0x08900000, 0), (0x08100000, 0x00401082)):
            with self.subTest(base=base):
                start = base + 1
                words = {
                    start: 0x27BDFFF0,
                    start + 4: 0x08000000 | ((base + 4) >> 2),
                    start + 8: slot,
                    base + 16: 0x03E00008,
                    base + 20: 0,
                }
                elf = analyze.Elf(_synthetic_elf(words, base + 16))
                spans = analyze.exec_ranges(elf)
                known = {start, base + 16}
                opts = codegen.CodegenOptions()
                args = elf, start, spans, known, opts
                self.assertEqual(self._emission(*args, regions=codegen._Regions()), self._emission(*args))

    def test_random_shared_regions(self):
        """The ordinary #3462 walk is the reference for flow, C and refusals."""
        rng = random.Random(3462)
        transfers = (0x01000008, 0x03E00008, 0x00800009, 0x0080F809)  # jr, jr ra, jalr zero, jalr ra
        stack = (0x8C9D0000, 0x8FBD0008, 0x27BDFFF0, 0x27BD0010, 0x0080E821)
        for case in range(320):
            size = rng.randint(22, 36)
            words = []
            for i in range(size - 2):
                target = rng.randrange(size)
                branch = _beq_words(i, target)
                words.append(rng.choice((
                    *_WALK_FILLER, *stack, *transfers, 0x00401082,  # reserved srl
                    branch, branch | (16 << 26),  # beq, beql
                    0x05110000 | (size - 3 - i),  # bgezal to the leaf
                    _j_word(target), _j_word(target, 3),
                )))
            words += [0x03E00008, 0]

            # Put matching heads on opposite sides of a common target. Vary one
            # head too, so a cached frame or refusal can be wrong for its peer.
            last = size - 5
            target = rng.randrange(6, last - 2)
            if case % 2:
                head = [rng.choice(stack), _j_word(target), 0]
                words[:3] = words[last:last + 3] = head
                if case % 4 == 1:
                    words[last] = rng.choice(stack)
            elf = _WalkElf(words)
            spans = _walk_span(elf)
            if case % 3 == 0:
                gap = _WALK_BASE + 4 * rng.randrange(3, last)
                spans = [(_WALK_BASE, gap), (gap + 4, spans[0][1])]
            known = {_WALK_BASE + 4 * i for i in (0, last, size - 2, *rng.sample(range(size), 3))}
            options = codegen.CodegenOptions(region_split_threshold=rng.choice((None, 0, 8, 16)))
            for reverse in (False, True):
                flows, emissions = codegen._Regions(), codegen._Regions()
                for start in sorted(known, reverse=reverse):
                    with self.subTest(case=case, reverse=reverse, start=hex(start)):
                        args = elf, start, spans, known
                        insns, labels, edges = codegen.function_flow(*args, options=options, regions=flows)
                        self.assertEqual((set(insns), labels, edges),
                                         codegen.function_flow(*args, options=options))
                        self.assertEqual(self._emission(*args, options, emissions),
                                         self._emission(*args, options))

    def test_every_body_gets_the_emitters_own_answer(self):
        """Random bodies, in the primary image and in a runtime-placed module, with and
        without register promotion: the text, the refusal or stop, GUEST_SP_ENTRIES and the
        run's totals are the same as with the walk run every time."""
        rng = random.Random(3462)
        decided = {"discarded": 0, "kept": 0}
        stock_decision = codegen._frame_walk_discarded

        def counting_decision(*args):
            answer = stock_decision(*args)
            decided["discarded" if answer else "kept"] += 1
            return answer

        transfers = [0x01000008, 0x00800008, 0x03E00008, 0x00800009, 0x0080F809,
                     _j_word(2), _j_word(5, op=3), 0x42000018]
        sp_words = [0x8C9D0000, 0x8FDD0008, 0xAFDD0008, 0x8FBD0008, 0x27BDFFE0, 0x03A0F021]
        spaces = [codegen.AddressSpace(), codegen.AddressSpace("sr_test_module_base", "m0")]
        refused = promoted_refusals = 0
        for _ in range(1500):
            size = rng.randint(4, 40)
            words: list[int] = []
            for i in range(size):
                r = rng.random()
                if r < 0.45:
                    words.append(rng.choice(_WALK_FILLER))
                elif r < 0.60:
                    words.append(rng.choice(transfers))
                elif r < 0.70:
                    words.append(rng.choice(sp_words))
                elif r < 0.85:
                    words.append(_beq_words(i, rng.randint(0, size)))
                elif r < 0.90:
                    words.append((20 << 26) | (9 << 21) | (10 << 16)
                                 | ((rng.randint(0, size) - i - 1) & 0xFFFF))  # beql
                else:
                    words.append(rng.getrandbits(32))
            elf = _WalkElf(words)
            span = [(_WALK_BASE, _WALK_BASE + 4 * size)]
            known = {_WALK_BASE} | {_WALK_BASE + 4 * rng.randrange(size)
                                    for _ in range(rng.randint(0, 2))}
            options = codegen.CodegenOptions(promote_registers=rng.random() < 0.3)
            for space in spaces:
                codegen.ADDRESS_SPACE = space
                with self.subTest(words=[f"{w:08x}" for w in words],
                                  module=space.runtime_module,
                                  promote=options.promote_registers):
                    with unittest.mock.patch.object(codegen, "_frame_walk_discarded",
                                                    counting_decision):
                        fast = self._emission(elf, _WALK_BASE, span, known, options)
                    with unittest.mock.patch.object(codegen, "_frame_walk_discarded",
                                                    lambda *_args: False):
                        walked = self._emission(elf, _WALK_BASE, span, known, options)
                    self.assertEqual(fast, walked)
                    refused += fast[0][0] != "text"
                    # A refused module body that promotion worked on before the refusal: its
                    # PROMOTION_STATS outlive the refusal.
                    promotion = fast[2][0]
                    promoted_refusals += (space.runtime_module and fast[0][0] != "text"
                                          and any(count for _, count in promotion))
        # The bodies exercise both answers, many refusals, and refusals after promotion.
        self.assertGreater(decided["discarded"], 150, decided)
        self.assertGreater(decided["kept"], 1000, decided)
        self.assertGreater(refused, 500)
        self.assertGreater(promoted_refusals, 50)


def _minimal_elf_path(words, entry, *, e_type=2, reloc_section=None):
    path = Path(tempfile.mkdtemp(prefix="elf_routing_")) / "input.elf"
    path.write_bytes(_synthetic_elf(words, entry, e_type=e_type, reloc_section=reloc_section))
    return path


class ElfRebaseRoutingTests(unittest.TestCase):
    """Only supported relocatable classes are routed through prxload.Prx.

    The Prx rebase/relocate path understands PRX-format ELFs (ET_SCE_PRX),
    relocatable ELFs (ET_REL), and executables that still carry relocation
    sections (SHT_REL/SHT_RELA or the PSP types) at a nonzero base -- the
    -Wl,-q PSPDEV ET_EXEC fixture form included. Ordinary ET_EXEC/ET_DYN ELFs
    without relocation sections at a nonzero base must keep their legacy
    as-is behavior: no Prx instance, no address rebasing.
    """

    def _load(self, *, e_type=2, reloc_section=None, base=None):
        path = _minimal_elf_path(
            _fixture_words(), OWNER, e_type=e_type, reloc_section=reloc_section
        )
        try:
            return analyze.Elf(str(path), base)
        finally:
            shutil.rmtree(path.parent)

    def test_et_exec_nonzero_base_not_routed(self):
        elf = self._load(e_type=analyze.ET_EXEC, base=0x08800000)
        self.assertIsNone(elf.reloc)
        self.assertEqual(elf.entry, OWNER)

    def test_et_dyn_nonzero_base_not_routed(self):
        elf = self._load(e_type=3, base=0x08800000)
        self.assertIsNone(elf.reloc)
        self.assertEqual(elf.entry, OWNER)

    def test_et_exec_zero_base_not_routed(self):
        elf = self._load(e_type=analyze.ET_EXEC, base=0)
        self.assertIsNone(elf.reloc)
        self.assertEqual(elf.entry, OWNER)

    def test_et_exec_no_base_not_routed(self):
        elf = self._load(e_type=analyze.ET_EXEC, base=None)
        self.assertIsNone(elf.reloc)
        self.assertEqual(elf.entry, OWNER)

    def test_et_exec_with_rel_sections_nonzero_base_routed(self):
        elf = self._load(
            e_type=analyze.ET_EXEC, reloc_section=analyze.SHT_REL, base=0x08800000
        )
        self.assertIsNotNone(elf.reloc)
        self.assertEqual(elf.reloc.lo, 0x08800000)
        self.assertEqual(elf.entry, (OWNER + 0x08800000) & 0xFFFFFFFF)

    def test_et_exec_with_psp_relocs_nonzero_base_routed(self):
        elf = self._load(
            e_type=analyze.ET_EXEC, reloc_section=analyze.SHT_PSP_RELA, base=0x08800000
        )
        self.assertIsNotNone(elf.reloc)
        self.assertEqual(elf.reloc.lo, 0x08800000)

    def test_fixed_exec_at_its_own_load_address_not_rebased_again(self):
        # A retail fixed-address ET_EXEC keeps empty .rel.* sections, and the
        # generic profile names its lowest PT_LOAD address as the base. Its
        # addresses already are guest addresses (prxload._image_address_bias).
        lowest = min(_fixture_words())
        elf = self._load(
            e_type=analyze.ET_EXEC, reloc_section=analyze.SHT_PSP_RELA, base=lowest
        )
        self.assertIsNone(elf.reloc)
        self.assertEqual(elf.entry, OWNER)
        self.assertEqual(elf.read_at_vaddr(OWNER, 4), struct.pack("<I", 0x27BDFF90))

    def test_et_rel_with_psp_relocs_nonzero_base_routed(self):
        elf = self._load(e_type=analyze.ET_REL, reloc_section=analyze.SHT_REL, base=0x08800000)
        self.assertIsNotNone(elf.reloc)
        self.assertEqual(elf.reloc.lo, 0x08800000)

    def test_et_exec_with_rel_sections_zero_base_not_routed(self):
        elf = self._load(e_type=analyze.ET_EXEC, reloc_section=analyze.SHT_REL, base=0)
        self.assertIsNone(elf.reloc)
        self.assertEqual(elf.entry, OWNER)

    def test_et_scp_prx_nonzero_base_routed(self):
        elf = self._load(e_type=analyze.ET_SCE_PRX, base=0x08800000)
        self.assertIsNotNone(elf.reloc)
        self.assertEqual(elf.reloc.lo, 0x08800000)

    def test_et_scp_prx_zero_base_routed(self):
        elf = self._load(e_type=analyze.ET_SCE_PRX, base=0)
        self.assertIsNotNone(elf.reloc)
        self.assertEqual(elf.reloc.lo, 0)


class EntryCatalogInvariantTests(unittest.TestCase):
    def test_dual_role_entry_stops_instead_of_guessing(self):
        with self.assertRaisesRegex(RuntimeError, "DUAL-ROLE ENTRY DETECTED"):
            codegen.build_entry_catalog(
                {OWNER, RESUME}, [(OWNER, RESUME + 0x10)], profile="hst"
            )

    def test_conflicting_resume_owner_stops_instead_of_letting_the_last_slice_win(self):
        """The two slices cross-check each other rather than overwrite.

        An address reached both by a direct ``j`` and by a direct branch is
        audited twice, by two independent owner searches -- one windowed, one
        exact.  On the private image they agree on every shared address, which
        is the point of running both.  If they ever disagree, the later slice
        must not silently replace the earlier owner, because one of the two
        derivations is then wrong and the resume body would be generated
        against the wrong frame.
        """
        owner = 0x08800000
        other = 0x08800040
        resume = 0x08800010
        ranges = [(owner, owner + 0x100)]
        candidate = entry_frame_balance.DirectBranchCandidate(
            addr=resume, sources=((owner + 8, "cond"),),
            role=entry_frame_balance.CONTINUATION,
            classification=entry_frame_balance.CONTINUATION,
            owners=(other,), continuation_delta=0x20,
            contradictions=(), reason="synthetic",
        )
        with unittest.mock.patch.object(
            entry_frame_balance, "audit_direct_j_candidates",
            return_value=(entry_frame_balance.DirectJumpCandidate(
                addr=resume, sources=(owner + 8,),
                role=entry_frame_balance.CONTINUATION,
                classification=entry_frame_balance.CONTINUATION,
                owners=(owner,), continuation_delta=0x20, reason="synthetic",
            ),),
        ), unittest.mock.patch.object(
            entry_frame_balance, "audit_direct_branch_candidates",
            return_value=(candidate,),
        ):
            with self.assertRaisesRegex(RuntimeError, "CONFLICTING RESUME OWNER"):
                codegen.build_entry_catalog(
                    {owner, resume, other}, ranges, profile="none",
                    elf=object(),
                )

    def test_agreeing_slices_leave_one_resume_entry_with_both_provenances(self):
        """The same address proved twice keeps one owner and both tags."""
        owner = 0x08800000
        resume = 0x08800010
        ranges = [(owner, owner + 0x100)]
        with unittest.mock.patch.object(
            entry_frame_balance, "audit_direct_j_candidates",
            return_value=(entry_frame_balance.DirectJumpCandidate(
                addr=resume, sources=(owner + 8,),
                role=entry_frame_balance.CONTINUATION,
                classification=entry_frame_balance.CONTINUATION,
                owners=(owner,), continuation_delta=0x20, reason="synthetic",
            ),),
        ), unittest.mock.patch.object(
            entry_frame_balance, "audit_direct_branch_candidates",
            return_value=(entry_frame_balance.DirectBranchCandidate(
                addr=resume, sources=((owner + 12, "cond"),),
                role=entry_frame_balance.CONTINUATION,
                classification=entry_frame_balance.CONTINUATION,
                owners=(owner,), continuation_delta=0x20,
                contradictions=(), reason="synthetic",
            ),),
        ):
            catalog = codegen.build_entry_catalog(
                {owner, resume}, ranges, profile="none", elf=object(),
            )
        entry = catalog[resume]
        self.assertTrue(entry.resumable)
        self.assertFalse(entry.callable)
        self.assertEqual(entry.owner, owner)
        self.assertIn("direct-j", entry.provenance)
        self.assertIn("direct-branch", entry.provenance)

    def test_profile_none_returns_catalog_without_hst_entries(self):
        catalog = codegen.build_entry_catalog(
            {0x08800000, 0x08800010}, [(0x08800000, 0x08800100)], profile="none"
        )
        self.assertIn(0x08800000, catalog)
        self.assertIn(0x08800010, catalog)
        self.assertNotIn("hst-profile", catalog[0x08800000].provenance)


class DelaySlotAddressTakenEntryTests(unittest.TestCase):
    """An `la` finished in a delay slot keeps its target a callable entry.

    The image holds three functions. `registrar` hands a callee a pointer to `target`.
    `owner` opens a 0x20 frame and reaches `target` by one direct edge. `target` is `jr ra`
    with that frame's release in its delay slot: the stack signature of a continuation.

    With no pointer to it, the continuation audits make `target` the owner's resume (`r_`,
    no entry-`$sp` contract). A pointer means an indirect dispatch may enter it with a
    contract the audits cannot see, so it stays a callable entry (`f_`). Compilers put the
    low half of that `la` in the delay slot of the call it is an argument of; the audits'
    evidence census (`analyze.code_pointer_evidence`) dropped its high halves one word
    early, at the transfer, and so made a resume of a target the analyzer's own sweep had
    made an entry from that very `la`.

    Evidence tier: production path (`codegen.main`, both profiles) on a synthetic image.
    """

    REGISTRAR = 0x00001000
    OWNER = 0x00001028
    TARGET = 0x00001038
    SINK = 0x00001048
    LUI_A1 = 0x3C050000                              # lui a1, 0
    ADDIU_A1_TARGET = 0x24A50000 | TARGET            # addiu a1, a1, target
    ORI_A1_TARGET = 0x34A50000 | TARGET              # ori a1, a1, target
    JAL_SINK = 0x0C000000 | (SINK >> 2)
    J_SINK = 0x08000000 | (SINK >> 2)
    JALR_T9 = 0x0320F809                             # jalr ra, t9
    BNE_A0_OVER = 0x14800002                         # bne a0, zero, +2 (inside registrar)

    @classmethod
    def words(cls, before=(0, 0), transfer=JAL_SINK, slot=0, after=0, edge="j"):
        """The image, by the five words of `registrar` around its transfer and `owner`'s edge."""
        to_target = (0x08000000 | (cls.TARGET >> 2)) if edge == "j" else 0x14800001
        return {
            cls.REGISTRAR: 0x27BDFFF0,       # addiu sp, sp, -0x10
            cls.REGISTRAR + 4: 0xAFBF0000,   # sw ra, 0(sp)
            cls.REGISTRAR + 8: before[0],
            cls.REGISTRAR + 12: before[1],
            cls.REGISTRAR + 16: transfer,
            cls.REGISTRAR + 20: slot,        # its delay slot
            cls.REGISTRAR + 24: after,
            cls.REGISTRAR + 28: 0x8FBF0000,  # lw ra, 0(sp)
            cls.REGISTRAR + 32: 0x03E00008,  # jr ra
            cls.REGISTRAR + 36: 0x27BD0010,  # addiu sp, sp, 0x10
            cls.OWNER: 0x27BDFFE0,           # addiu sp, sp, -0x20
            cls.OWNER + 4: 0x00000000,
            cls.OWNER + 8: to_target,        # j target / bne a0, zero, target
            cls.OWNER + 12: 0x00000000,
            cls.TARGET: 0x03E00008,          # jr ra
            cls.TARGET + 4: 0x27BD0020,      # addiu sp, sp, 0x20
            cls.TARGET + 8: 0x00000000,
            cls.TARGET + 12: 0x00000000,
            cls.SINK: 0x03E00008,            # jr ra
            cls.SINK + 4: 0x00000000,
        }

    def entry_symbols(self, words):
        """The symbols `codegen.main` emits a body for at `target`, under each profile."""
        found = {}
        for profile in ("none", "hst"):
            with scratch_dir.TemporaryDirectory(prefix="slot_la_") as tmp:
                work = Path(tmp)
                elf = work / "slot_la.elf"
                elf.write_bytes(_synthetic_elf(words, self.REGISTRAR))
                result = _codegen_in_process(
                    [str(elf), str(work / "slot_la.c"), f"--profile={profile}"])
                self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
                text = "\n".join(
                    path.read_text(encoding="ascii")
                    for path in sorted(work.glob("slot_la_*.c"))
                )
            symbols = [
                symbol for symbol in (f"f_{self.TARGET:08x}", f"r_{self.TARGET:08x}")
                if f"void {symbol}(CpuState *s)" in text
            ]
            for symbol in symbols:
                self.assertIn(f"sr_register(0x{self.TARGET:08x}u, {symbol});", text)
            found[profile] = symbols
        return found

    def assert_entry(self, words, expected):
        self.assertEqual(self.entry_symbols(words), {"none": expected, "hst": expected})

    CALLABLE: ClassVar[list[str]] = [f"f_{TARGET:08x}"]
    RESUME: ClassVar[list[str]] = [f"r_{TARGET:08x}"]

    def test_low_half_in_a_delay_slot_keeps_the_target_callable(self):
        for name, transfer in (
            ("jal", self.JAL_SINK),
            ("jalr", self.JALR_T9),
            ("j", self.J_SINK),
            ("bne", self.BNE_A0_OVER),
        ):
            for low_name, low in (("addiu", self.ADDIU_A1_TARGET), ("ori", self.ORI_A1_TARGET)):
                with self.subTest(transfer=name, low=low_name):
                    self.assert_entry(
                        self.words(before=(0, self.LUI_A1), transfer=transfer, slot=low),
                        self.CALLABLE,
                    )

    def test_target_entered_by_a_branch_is_an_entry_only_through_the_slot_la(self):
        # Nothing but the owner's branch names the target: it is no entry, the owner's
        # own code. The `la` is what makes it one, so the `la` must also keep it callable.
        self.assert_entry(self.words(edge="branch"), [])
        self.assert_entry(
            self.words(before=(0, self.LUI_A1), slot=self.ADDIU_A1_TARGET, edge="branch"),
            self.CALLABLE,
        )

    def test_the_fixture_is_a_resume_without_the_pointer(self):
        # The control: every other fact the audits need holds, so only the `la` decides.
        self.assert_entry(self.words(), self.RESUME)
        # A high half the slot did not complete is no pointer: the pair is broken after it.
        self.assert_entry(
            self.words(before=(0, self.LUI_A1), after=self.ADDIU_A1_TARGET), self.RESUME)

    def test_la_ahead_of_the_call_keeps_the_target_callable(self):
        self.assert_entry(
            self.words(before=(self.LUI_A1, self.ADDIU_A1_TARGET)), self.CALLABLE)


# A synthetic guest symbol map for the fixture above: names and addresses only, in the
# `name = 0xADDR; // type:func size:0xNN` form tools/codegen.py --symbol-map reads.
OWNER_SIZE = RESUME + 16 - OWNER
DATA_LABEL = 0x00021D00  # the fixture's pointer table (_synthetic_elf's data_addr)
UNEMITTED = 0x00030000
SYMBOL_MAP_TEXT = f"""\
# fixture functions
owner_fn = 0x{OWNER:08x}; // type:func size:0x{OWNER_SIZE:x}
adjacent_fn = 0x{ADJACENT:08x};   # no size: only the start address is named

// splat-style attributes; the data label is not a function
tail_target_fn = 0x{TAIL_TARGET:08x}; // type:func
pointer_table = 0x{DATA_LABEL:08x}; // type:data size:0x10
unemitted_fn = 0x{UNEMITTED:08x}; // type:func size:0x10
"""
MAP_NAMES = ("owner_fn", "adjacent_fn", "tail_target_fn")


def _codegen_in_process(argv: list[str]) -> SimpleNamespace:
    """Run codegen.main unmodified in this process, capturing what it prints."""
    orig_out, orig_err = sys.stdout, sys.stderr
    try:
        sys.stdout, sys.stderr = StringIO(), StringIO()
        returncode = codegen.main(["codegen.py", *argv])
        return SimpleNamespace(returncode=returncode, stdout=sys.stdout.getvalue(),
                               stderr=sys.stderr.getvalue())
    finally:
        sys.stdout, sys.stderr = orig_out, orig_err


def _run_codegen(work: Path, symbol_map_text: str | None) -> SimpleNamespace:
    """Generate the fixture into `work`, with --symbol-map when a map text is given."""
    work.mkdir()
    elf = work / "fixture.elf"
    elf.write_bytes(_synthetic_elf(
        _fixture_words(), OWNER,
        pointers=(TINY_LEAF, INDIRECT_CALLER, TAIL_SOURCE, TAIL_TARGET),
    ))
    argv = [str(elf), str(work / "fixture.c"), "--profile=hst"]
    if symbol_map_text is not None:
        (work / "symbols.txt").write_text(symbol_map_text, encoding="utf-8")
        argv.append(f"--symbol-map={work / 'symbols.txt'}")
    return _codegen_in_process(argv)


def _generated_files(work: Path) -> dict[str, str]:
    return {
        path.name: path.read_text(encoding="ascii")
        for path in sorted(work.iterdir())
        if path.name.startswith("fixture") and path.suffix in (".c", ".h", ".txt")
    }


class SymbolMapPipelineTests(unittest.TestCase):
    """--symbol-map names generated functions and changes nothing else."""

    @classmethod
    def setUpClass(cls):
        cls._tmp = scratch_dir.TemporaryDirectory(prefix="symbol_map_")
        root = Path(cls._tmp.name)
        cls.plain_run = _run_codegen(root / "plain", None)
        cls.named_run = _run_codegen(root / "named", SYMBOL_MAP_TEXT)
        cls.unused_run = _run_codegen(
            root / "unused",
            f"unemitted_fn = 0x{UNEMITTED:08x};\n"
            f"pointer_table = 0x{DATA_LABEL:08x}; // type:data\n")
        for run in (cls.plain_run, cls.named_run, cls.unused_run):
            if run.returncode != 0:
                raise AssertionError(run.stderr + run.stdout)
        cls.named_dir = root / "named"
        cls.plain = _generated_files(root / "plain")
        cls.named = _generated_files(root / "named")
        cls.unused = _generated_files(root / "unused")

    @classmethod
    def tearDownClass(cls):
        cls._tmp.cleanup()

    def _chunks(self, files: dict[str, str]) -> str:
        return "\n".join(text for name, text in files.items()
                         if name.startswith("fixture_") and name[8:-2].isdigit())

    def test_named_entries_carry_their_address_and_name(self):
        chunks = self._chunks(self.named)
        for symbol in (f"f_{OWNER:08x}_owner_fn", f"f_{ADJACENT:08x}_adjacent_fn",
                       f"f_{TAIL_TARGET:08x}_tail_target_fn"):
            with self.subTest(symbol=symbol):
                self.assertIn(f"void {symbol}(CpuState *s) {{", chunks)
                self.assertIn(f"void {symbol}(CpuState *s);", self.named["fixture_funcs.h"])
        # Every reference moved with the definition: no bare spelling is left behind.
        for addr in (OWNER, ADJACENT, TAIL_TARGET):
            with self.subTest(addr=hex(addr)):
                self.assertNotRegex(chunks, rf"\bf_{addr:08x}\b")
        self.assertIn(f"f_{TINY_LEAF:08x}(CpuState *s) {{", chunks)  # unnamed stays as is

    def test_resume_body_takes_its_owners_name(self):
        chunks = self._chunks(self.named)
        self.assertIn(f"void r_{RESUME:08x}_owner_fn(CpuState *s) {{", chunks)
        self.assertIn(f"sr_register(0x{RESUME:08x}u, r_{RESUME:08x}_owner_fn);", chunks)

    def test_registration_file_hands_the_runtime_a_sorted_table(self):
        main = self.named["fixture.c"]
        rows = [f'    {{0x{OWNER:08x}u, 0x{OWNER_SIZE:08x}u, "owner_fn"}},',
                f'    {{0x{ADJACENT:08x}u, 0x00000000u, "adjacent_fn"}},',
                f'    {{0x{TAIL_TARGET:08x}u, 0x00000000u, "tail_target_fn"}},']
        self.assertIn("static const SrGuestSymbol sr_guest_symbol_table[] = {\n"
                      + "\n".join(rows) + "\n};", main)
        self.assertIn("    sr_guest_symbols_register(sr_guest_symbol_table, 3u);", main)
        self.assertNotIn("pointer_table", main)
        self.assertNotIn("unemitted_fn", main)
        self.assertIn("symbol map: 3 of 4 function name(s) name an emitted entry; "
                      "1 resume bodies take their owner's name", self.named_run.stderr)

    def test_names_change_symbol_spellings_and_nothing_else(self):
        # Undo exactly the documented renames and drop the table: the bytes must be
        # the run without a map, file for file.
        names = "|".join(MAP_NAMES)
        self.assertEqual(sorted(self.named), sorted(self.plain))
        for name, text in self.named.items():
            undone = re.sub(rf"\b([fr]_[0-9a-f]{{8}})_(?:{names})\b", r"\1", text)
            if name == "fixture.c":
                undone = re.sub(
                    r"\n\n/\* Guest function names from --symbol-map[^\n]*\n"
                    r"static const SrGuestSymbol sr_guest_symbol_table\[\] = \{\n.*?\n\};",
                    "", undone, flags=re.S)
                undone = undone.replace(
                    "    sr_guest_symbols_register(sr_guest_symbol_table, 3u);\n", "")
            with self.subTest(file=name):
                self.assertEqual(undone, self.plain[name])

    def test_a_map_that_names_no_emitted_entry_changes_no_byte(self):
        self.assertEqual(self.unused, self.plain)
        self.assertIn("symbol map: 0 of 1 function name(s)", self.unused_run.stderr)

    def test_no_map_output_mentions_no_symbol_table(self):
        self.assertNotIn("SrGuestSymbol", "".join(self.plain.values()))
        self.assertNotIn("symbol map:", self.plain_run.stderr)

    @unittest.skipUnless(CC, "TOOLCHAIN_MISSING: gcc is required to compile the table against src/rt/recomp.h")
    def test_runtime_names_a_start_an_offset_and_nothing_outside(self):
        assert CC is not None
        main = self.named["fixture.c"]
        table = re.search(r"static const SrGuestSymbol sr_guest_symbol_table\[\] = "
                          r"\{\n.*?\n\};", main, re.S).group(0)
        harness = self.named_dir / "lookup.c"
        queries = {
            OWNER: "owner_fn",
            RESUME: f"owner_fn+0x{RESUME - OWNER:x}",  # a resume body is inside its owner
            OWNER + OWNER_SIZE - 4: f"owner_fn+0x{OWNER_SIZE - 4:x}",
            OWNER + OWNER_SIZE: "",                  # one past the size is outside
            OWNER - 4: "",                           # below the first entry
            ADJACENT: "adjacent_fn",
            ADJACENT + 4: "",                        # no size: only the start is named
            TAIL_TARGET: "tail_target_fn",
        }
        calls = "\n".join(
            f'    printf("0x%08x=[%s]\\n", 0x{pc:08x}u, sr_guest_symbol_format('
            f"sr_guest_symbol_find(sr_guest_symbol_table, n, 0x{pc:08x}u), 0x{pc:08x}u, "
            f"buf, sizeof buf));" for pc in queries)
        harness.write_text(
            f'#include "recomp.h"\n{table}\nint main(void) {{\n    char buf[64];\n'
            f"    uint32_t n = (uint32_t)(sizeof sr_guest_symbol_table / "
            f"sizeof sr_guest_symbol_table[0]);\n{calls}\n"
            f'    printf("empty=[%s]\\n", sr_guest_symbol_format('
            f"sr_guest_symbol_find(NULL, 0u, 0x{OWNER:08x}u), 0x{OWNER:08x}u, buf, sizeof buf));\n"
            f"    return 0;\n}}\n", encoding="ascii")
        exe = self.named_dir / "lookup.exe"
        compiled = subprocess.run(
            [CC, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-I", str(ROOT / "src" / "rt"),
             "-I", str(ROOT / "src" / "core"), str(harness), "-o", str(exe)],
            capture_output=True, text=True)
        self.assertEqual(compiled.returncode, 0, compiled.stderr)
        # The whole generated registration file also compiles against the real header.
        checked = subprocess.run(
            [CC, "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror", "-I", str(ROOT / "src" / "rt"),
             "-I", str(ROOT / "src" / "core"), "-I", str(self.named_dir), "-c",
             str(self.named_dir / "fixture.c"), "-o", str(self.named_dir / "fixture.o")],
            capture_output=True, text=True)
        self.assertEqual(checked.returncode, 0, checked.stderr)
        ran = subprocess.run([str(exe)], capture_output=True, text=True)
        self.assertEqual(ran.returncode, 0, ran.stderr)
        expected = "".join(f"0x{pc:08x}=[{label}]\n" for pc, label in queries.items())
        self.assertEqual(ran.stdout.replace("\r\n", "\n"), expected + "empty=[]\n")


# Sized functions whose starts are not all entries: an analyzer entry inside one, past its start,
# is named after it with `in_`.
REGION_SIZE = TAIL_SOURCE - TINY_LEAF        # TINY_LEAF .. INDIRECT_CALLER; TAIL_SOURCE is outside
TAIL_REGION = RESUME - 8                     # not an entry; its 0x10 bytes hold only RESUME
CONTAINMENT_MAP_TEXT = f"""\
region_fn = 0x{TINY_LEAF:08x}; // type:func size:0x{REGION_SIZE:x}
tail_region = 0x{TAIL_REGION:08x}; // type:func size:0x10
"""


class SymbolMapContainmentTests(unittest.TestCase):
    """An entry inside a sized map function, past its start, is f_<addr>_in_<name>."""

    inside: ClassVar[dict[str, str]]  # Generated files are shared by the class's tests.

    @classmethod
    def setUpClass(cls):
        cls._tmp = scratch_dir.TemporaryDirectory(prefix="symbol_map_inside_")
        root = Path(cls._tmp.name)
        cls.plain_run = _run_codegen(root / "plain", None)
        cls.inside_run = _run_codegen(root / "inside", CONTAINMENT_MAP_TEXT)
        for run in (cls.plain_run, cls.inside_run):
            if run.returncode != 0:
                raise AssertionError(run.stderr + run.stdout)
        cls.plain = _generated_files(root / "plain")
        cls.inside = _generated_files(root / "inside")

    @classmethod
    def tearDownClass(cls):
        cls._tmp.cleanup()

    def _chunks(self) -> str:
        return "\n".join(text for name, text in self.inside.items()
                         if name.startswith("fixture_") and name[8:-2].isdigit())

    def test_entries_inside_take_the_function_name(self):
        chunks = self._chunks()
        self.assertIn(f"void f_{TINY_LEAF:08x}_region_fn(CpuState *s) {{", chunks)
        self.assertIn(f"void f_{INDIRECT_CALLER:08x}_in_region_fn(CpuState *s) {{", chunks)
        self.assertIn(f"sr_register(0x{INDIRECT_CALLER:08x}u, f_{INDIRECT_CALLER:08x}_in_region_fn);",
                      chunks)
        # A resume body whose owner has no name takes the sized function it lies in.
        self.assertIn(f"void r_{RESUME:08x}_in_tail_region(CpuState *s) {{", chunks)
        # One past the size, and an entry no sized function holds, keep their addresses.
        self.assertIn(f"void f_{TAIL_SOURCE:08x}(CpuState *s) {{", chunks)
        self.assertIn(f"void f_{OWNER:08x}(CpuState *s) {{", chunks)
        self.assertIn("symbol map: 1 of 2 function name(s) name an emitted entry; 0 resume bodies "
                      "take their owner's name; 2 entries inside a named function take its name",
                      self.inside_run.stderr)

    def test_a_function_holding_an_entry_joins_the_runtime_table(self):
        # tail_region's own start is no entry, but the runtime must still name RESUME.
        main = self.inside["fixture.c"]
        self.assertIn(f'    {{0x{TAIL_REGION:08x}u, 0x00000010u, "tail_region"}},\n'
                      f'    {{0x{TINY_LEAF:08x}u, 0x{REGION_SIZE:08x}u, "region_fn"}},\n}};', main)
        self.assertIn("    sr_guest_symbols_register(sr_guest_symbol_table, 2u);", main)

    def test_names_change_symbol_spellings_and_nothing_else(self):
        self.assertEqual(sorted(self.inside), sorted(self.plain))
        for name, text in self.inside.items():
            undone = re.sub(r"\b([fr]_[0-9a-f]{8})_(?:in_)?(?:region_fn|tail_region)\b", r"\1", text)
            if name == "fixture.c":
                undone = re.sub(
                    r"\n\n/\* Guest function names from --symbol-map[^\n]*\n"
                    r"static const SrGuestSymbol sr_guest_symbol_table\[\] = \{\n.*?\n\};",
                    "", undone, flags=re.S)
                undone = undone.replace(
                    "    sr_guest_symbols_register(sr_guest_symbol_table, 2u);\n", "")
            with self.subTest(file=name):
                self.assertEqual(undone, self.plain[name])


class SymbolMapFileTests(unittest.TestCase):
    """The map format: ld symbol assignments, comments, and refusals with a line number."""

    def _load(self, text: str):
        with scratch_dir.TemporaryDirectory(prefix="symbol_map_file_") as tmp:
            path = Path(tmp) / "map.txt"
            path.write_text(text, encoding="utf-8")
            return codegen.load_symbol_map(str(path))

    def test_reads_names_sizes_and_comments(self):
        self.assertEqual(self._load(SYMBOL_MAP_TEXT), {
            OWNER: ("owner_fn", OWNER_SIZE),
            ADJACENT: ("adjacent_fn", 0),
            TAIL_TARGET: ("tail_target_fn", 0),
            UNEMITTED: ("unemitted_fn", 0x10),
        })

    def test_repeating_an_entry_is_harmless(self):
        line = "dup_fn = 0x00001000; // size:0x8\n"
        self.assertEqual(self._load(line + line), {0x1000: ("dup_fn", 8)})

    def test_refusals_name_the_line(self):
        cases = {
            "not an assignment": "ok_fn = 0x10;\nwhat is this\n",
            "decimal address": "ok_fn = 4096;\n",
            "missing semicolon": "ok_fn = 0x10\n",
            "name with a dot": "ok.fn = 0x10;\n",
            "wide address": "ok_fn = 0x100000000;\n",
            "two names, one address": "a_fn = 0x10;\nb_fn = 0x10;\n",
            "two sizes, one address": "a_fn = 0x10; // size:0x4\na_fn = 0x10; // size:0x8\n",
            "bad size": "a_fn = 0x10; // size:big\n",
            "zero size": "a_fn = 0x10; // size:0\n",
            "size past 4 GiB": "a_fn = 0xfffffff0; // size:0x20\n",
        }
        for label, text in cases.items():
            with self.subTest(case=label):
                with self.assertRaises(codegen.SymbolMapError) as caught:
                    self._load(text)
                self.assertRegex(str(caught.exception), r"map\.txt:\d+: ")

    def test_digest_reader_preserves_newlines_and_raw_bytes(self):
        with scratch_dir.TemporaryDirectory(prefix="symbol_map_digest_") as tmp:
            path = Path(tmp) / "map.txt"
            raw = b"# comment\r\nfirst = 0x10;\r// comment\nlast = 0x20;"
            path.write_bytes(raw)
            expected = {0x10: ("first", 0), 0x20: ("last", 0)}
            self.assertEqual(codegen.load_symbol_map(path), expected)
            self.assertEqual(codegen._load_symbol_map_with_digest(path),
                             (expected, hashlib.sha256(raw).hexdigest()))

            path.write_bytes(raw + b"\rbad line")
            with self.assertRaises(codegen.SymbolMapError) as original:
                codegen.load_symbol_map(path)
            with self.assertRaises(codegen.SymbolMapError) as observed:
                codegen._load_symbol_map_with_digest(path)
            self.assertEqual(str(original.exception), str(observed.exception))
            self.assertIn("map.txt:5:", str(observed.exception))

    def test_command_line_refuses_a_bad_map_before_the_analysis(self):
        with scratch_dir.TemporaryDirectory(prefix="symbol_map_cli_") as tmp:
            bad = Path(tmp) / "bad.txt"
            bad.write_text("not a symbol line\n", encoding="utf-8")
            elf = Path(tmp) / "fixture.elf"
            elf.write_bytes(_synthetic_elf(_fixture_words(), OWNER))
            result = _codegen_in_process([str(elf), str(Path(tmp) / "out.c"), f"--symbol-map={bad}"])
            self.assertFalse((Path(tmp) / "out.c").exists())
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertNotIn("SCANNING RANGES", result.stdout)
        self.assertIn("codegen: symbol map: ", result.stderr)
        self.assertIn("bad.txt:1: ", result.stderr)

    def test_a_name_may_not_spell_a_generator_owned_symbol(self):
        # The HST main-loop stub keeps the translated body as f_000468c8_real.
        renames = codegen.symbol_map_renames({0x000468C8: ("real", 0)}, [0x000468C8], {})
        self.assertEqual(renames, {"f_000468c8": "f_000468c8_real"})
        texts = ["void f_000468c8_real(CpuState *s) {", "f_000468c8(s);"]
        self.assertEqual(codegen.symbol_map_collisions(renames, texts), ["f_000468c8_real"])
        self.assertEqual(codegen.symbol_map_collisions({"f_000468c8": "f_000468c8_loop"}, texts), [])

    def test_makefile_passes_the_map_and_regenerates_when_it_changes(self):
        makefile = read_makefile(ROOT)
        self.assertIn("SYMBOL_MAP_ARG := --symbol-map=$(SYMBOL_MAP)", makefile)
        self.assertIn("SYMBOL_MAP_PROFILE_LINE := $(NEWLINE)SYMBOL_MAP=$(SYMBOL_MAP)", makefile)
        rule = re.search(r"^\$\(BUILD_DIR\)/\$\(GAME_NAME\)_recomp\.c: ([^\n]*)\n\t\$\(CODEGEN_RUN\)$",
                         makefile, re.M)
        run = re.search(r"^CODEGEN_RUN = ([^\n]*)", makefile, re.M)
        self.assertIsNotNone(rule)
        self.assertIsNotNone(run)
        self.assertIn("$(SYMBOL_MAP)", rule.group(1).split())
        self.assertIn("$(SYMBOL_MAP_ARG)", run.group(1).split())
        entries = re.search(r"^export NK_CODEGEN_PROFILE_ENTRIES := ([^\n]*)", makefile, re.M)
        self.assertIn("$(SYMBOL_MAP_PROFILE_LINE)", entries.group(1))


# --- a varargs formatter at the address of the retired native sprintf bridge (#363) ----------

_ZERO, _V0, _A0, _A1, _A2, _A3, _T0, _T1, _T2, _T3 = 0, 2, 4, 5, 6, 7, 8, 9, 10, 11
_T4, _T5, _T6, _T7, _S0, _T8, _T9, _SP, _RA = 12, 13, 14, 15, 16, 24, 25, 29, 31


def _itype(op: int, rs: int, rt: int, imm: int) -> int:
    return (op << 26) | (rs << 21) | (rt << 16) | (imm & 0xFFFF)


def _rtype(rs: int, rt: int, rd: int, funct: int, shamt: int = 0) -> int:
    return (rs << 21) | (rt << 16) | (rd << 11) | (shamt << 6) | funct


def _addiu(rt, rs, imm): return _itype(0x09, rs, rt, imm)
def _sltiu(rt, rs, imm): return _itype(0x0B, rs, rt, imm)
def _andi(rt, rs, imm): return _itype(0x0C, rs, rt, imm)
def _lw(rt, offset, rs): return _itype(0x23, rs, rt, offset)
def _lbu(rt, offset, rs): return _itype(0x24, rs, rt, offset)
def _sb(rt, offset, rs): return _itype(0x28, rs, rt, offset)
def _sw(rt, offset, rs): return _itype(0x2B, rs, rt, offset)
def _addu(rd, rs, rt): return _rtype(rs, rt, rd, 0x21)
def _subu(rd, rs, rt): return _rtype(rs, rt, rd, 0x23)
def _and(rd, rs, rt): return _rtype(rs, rt, rd, 0x24)
def _sll(rd, rt, shamt): return _rtype(0, rt, rd, 0x00, shamt)
def _jr(rs): return _rtype(rs, 0, 0, 0x08)


# The label forms take the address map at assembly time.
def _beq(rs, rt, label): return lambda pc, at: _itype(0x04, rs, rt, (at[label] - pc - 4) >> 2)
def _jal(label): return lambda pc, at: (0x03 << 26) | ((at[label] >> 2) & 0x03FFFFFF)
def _lui_hi(rt, label): return lambda pc, at: _itype(0x0F, 0, rt, at[label] >> 16)
def _ori_lo(rt, rs, label): return lambda pc, at: _itype(0x0D, rs, rt, at[label] & 0xFFFF)


def _assemble(base: int, program: list, at: dict[str, int]) -> dict[int, int]:
    """Lay `program` (words, label-taking callables, and label names) out from `base`."""
    pc = base
    for item in program:
        if isinstance(item, str):
            at[item] = pc
        else:
            pc += 4
    words, pc = {}, base
    for item in program:
        if isinstance(item, str):
            continue
        words[pc] = item(pc, at) if callable(item) else item
        pc += 4
    return words


#: The address where --profile=hst emitted a native sprintf in place of the guest's own.
FORMATTER = 0x000143B0
#: An address the HST profile used to seed as a callable entry, until #363 retired the six
#: callable seeds. The fixture gave it a leaf of its own so that the seed did not split the
#: formatter's core, and keeps those two words. Nothing in the fixture calls them or takes
#: their address, so they are no entry now: they end the run of padding after the formatter.
FORMATTER_LEAF = 0x00014430
FORMATTER_CORE = 0x00014438
FORMATTER_CASES = (
    "case_char", "case_string", "case_nibble", "case_skip",
    "case_fallthrough", "case_call", "case_wide", "case_stack",
)

# int format(char *dst, const char *fmt, ...), PSP EABI: the variable arguments arrive in
# a2, a3 and t0..t3, the entry spills them to its frame and passes their address on. After
# the core returns, the entry ends the text through the destination it kept in its frame, as
# sprintf does through its stream, so a frame lost across the core's computed transfers
# shows in the text and in $ra.
_FORMATTER_ENTRY = [
    _addiu(_SP, _SP, -0x30),
    _sw(_RA, 0x14, _SP),
    _sw(_A0, 0x0C, _SP),
    _sw(_A2, 0x18, _SP), _sw(_A3, 0x1C, _SP), _sw(_T0, 0x20, _SP),
    _sw(_T1, 0x24, _SP), _sw(_T2, 0x28, _SP), _sw(_T3, 0x2C, _SP),
    _jal("core"),
    _addiu(_A2, _SP, 0x18),
    _lw(_T0, 0x0C, _SP),
    _lw(_RA, 0x14, _SP),
    _addu(_T0, _T0, _V0),
    _sb(_ZERO, 0, _T0),
    _jr(_RA),
    _addiu(_SP, _SP, 0x30),
]
# The core walks the format through a jump table with its frame live. Cases 0–3 store a
# byte, copy a string, print a nibble or skip a word. Case 4 emits '+' and falls through
# to case 2. Case 5 calls a helper with the next argument. Case 6 aligns the cursor and
# consumes a pair of words. Case 7 copies a string from the incoming stack. Literals are
# copied. The caller writes the terminator.
_FORMATTER_CORE = [
    "core",
    _addiu(_SP, _SP, -0x20),
    _sw(_RA, 0x1C, _SP),
    _sw(_S0, 0x18, _SP),
    _sw(_A0, 0x10, _SP),
    _addu(_S0, _A2, _ZERO),
    "loop",
    _lbu(_T4, 0, _A1),
    _addiu(_A1, _A1, 1),
    _beq(_T4, _ZERO, "done"),
    0,
    _addiu(_T5, _T4, -0x30),
    _sltiu(_T6, _T5, len(FORMATTER_CASES)),
    _beq(_T6, _ZERO, "literal"),
    _sll(_T5, _T5, 2),
    _lui_hi(_T6, "table"),
    _ori_lo(_T6, _T6, "table"),
    _addu(_T5, _T5, _T6),
    _lw(_T5, 0, _T5),
    _jr(_T5),
    0,
    "literal",
    _sb(_T4, 0, _A0),
    _beq(_ZERO, _ZERO, "loop"),
    _addiu(_A0, _A0, 1),
    "case_char",
    _lw(_T7, 0, _S0),
    _addiu(_S0, _S0, 4),
    _sb(_T7, 0, _A0),
    _beq(_ZERO, _ZERO, "loop"),
    _addiu(_A0, _A0, 1),
    "case_string",
    _lw(_T7, 0, _S0),
    _addiu(_S0, _S0, 4),
    "copy",
    _lbu(_T8, 0, _T7),
    _beq(_T8, _ZERO, "loop"),
    _addiu(_T7, _T7, 1),
    _sb(_T8, 0, _A0),
    _beq(_ZERO, _ZERO, "copy"),
    _addiu(_A0, _A0, 1),
    "case_fallthrough",
    _addiu(_T7, _ZERO, 0x2B),
    _sb(_T7, 0, _A0),
    _addiu(_A0, _A0, 1),
    "fallthrough_edge",
    0,
    0,
    "case_nibble",
    _lw(_T7, 0, _S0),
    _addiu(_S0, _S0, 4),
    _andi(_T7, _T7, 15),
    _addiu(_T7, _T7, 0x41),
    _sb(_T7, 0, _A0),
    _beq(_ZERO, _ZERO, "loop"),
    _addiu(_A0, _A0, 1),
    "case_skip",
    _beq(_ZERO, _ZERO, "loop"),
    _addiu(_S0, _S0, 4),
    "case_call",
    _sw(_A0, 0x08, _SP),
    _sw(_A1, 0x0C, _SP),
    _lw(_A0, 0, _S0),
    "nested_call",
    _jal("case_helper"),
    _addiu(_S0, _S0, 4),
    _lw(_A0, 0x08, _SP),
    _lw(_A1, 0x0C, _SP),
    _sb(_V0, 0, _A0),
    _beq(_ZERO, _ZERO, "loop"),
    _addiu(_A0, _A0, 1),
    "case_wide",
    _addiu(_T8, _ZERO, -8),
    "align_add",
    _addiu(_S0, _S0, 7),
    "align_mask",
    _and(_S0, _S0, _T8),
    _lw(_T7, 0, _S0),
    _lw(_T8, 4, _S0),
    _sb(_T7, 0, _A0),
    _sb(_T8, 1, _A0),
    _addiu(_S0, _S0, 8),
    _beq(_ZERO, _ZERO, "loop"),
    _addiu(_A0, _A0, 2),
    "case_stack",
    "stack_load",
    _lw(_T7, 0, _S0),
    _beq(_ZERO, _ZERO, "copy"),
    _addiu(_S0, _S0, 4),
    "done",
    _lw(_T9, 0x10, _SP),
    _subu(_V0, _A0, _T9),
    _lw(_RA, 0x1C, _SP),
    _lw(_S0, 0x18, _SP),
    _jr(_RA),
    _addiu(_SP, _SP, 0x20),
    "case_helper",
    _lui_hi(_T8, "helper_word"),
    _ori_lo(_T8, _T8, "helper_word"),
    _sw(_A0, 0, _T8),
    _addiu(_V0, _A0, 1),
    _jr(_RA),
    _addiu(_A1, _ZERO, -1),  # a caller-saved register the case must restore
]


def _formatter_fixture(mutant: str | None = None) -> tuple[dict[int, int], dict[str, int]]:
    """The formatter's words and labels, with optional test-only guest instruction faults."""
    at = {"core": FORMATTER_CORE, "table": 0, "helper_word": _FORMATTER_HELPER_WORD}
    words: dict[int, int] = {}
    for _ in range(2):   # the second pass sees the table's address
        words = _assemble(FORMATTER, _FORMATTER_ENTRY, at)
        words.update({FORMATTER_LEAF: _jr(_RA), FORMATTER_LEAF + 4: _addu(_V0, _ZERO, _ZERO)})
        words.update(_assemble(FORMATTER_CORE, _FORMATTER_CORE, at))
        for addr in range(FORMATTER, max(words), 4):
            words.setdefault(addr, 0)
        at["table"] = (max(words) + 4 + 0xFF) & ~0xFF
    if mutant is not None:
        variants = {
            "fallthrough": {"fallthrough_edge": _beq(_ZERO, _ZERO, "loop")},
            "nested_call": {"nested_call": _addiu(_V0, _ZERO, 0x58)},
            "stack_varargs": {"stack_load": _lw(_T7, 4, _S0)},
            "aligned_pair": {"align_add": 0, "align_mask": 0},
        }
        for label, value in variants[mutant].items():
            words[at[label]] = value(at[label], at) if callable(value) else value
    return words, at


_FORMATTER_RECOMP_H = """\
#ifndef TEST_RECOMP_H
#define TEST_RECOMP_H
#include <stdint.h>
#define SR_CPUSTATE_ABI_VERSION 3u
typedef struct CpuState { uint32_t r[32]; uint32_t pc; } CpuState;
uint32_t test_mem_r8(uint32_t addr);
uint32_t test_mem_r32(uint32_t addr);
void test_mem_w8(uint32_t addr, uint32_t value);
void test_mem_w32(uint32_t addr, uint32_t value);
#define MEM_R8(a) test_mem_r8((uint32_t)(a))
#define MEM_R32(a) test_mem_r32((uint32_t)(a))
#define MEM_W8_PC(a, v, pc) test_mem_w8((uint32_t)(a), (uint32_t)(v))
#define MEM_W32_PC(a, v, pc) test_mem_w32((uint32_t)(a), (uint32_t)(v))
#define SR_YIELD(s, pc) ((void)0)
#define sr_begin(s, pc, op) ((void)0)
#define sr_note_stack_return(s) ((void)0)
#define sr_note_pc_read(s, link) ((void)0)
#define sr_end(s, addr, size) ((void)0)
void dispatch(CpuState *s, uint32_t target);
void dispatch_call(CpuState *s, uint32_t target, uint32_t resume_pc);
int dispatch_call_checked(CpuState *s, uint32_t target, uint32_t resume_pc);
void sr_register(uint32_t addr, void (*fn)(CpuState *));
void sr_register_all(void);
void sr_exec_span_reset(void);
int sr_exec_span_register(uint32_t start, uint32_t end);
void sr_raw_syscall(CpuState *s, uint32_t code, uint32_t pc);
void sr_hle_call(CpuState *s, uint32_t nid);
void sr_syscall(CpuState *s, uint32_t nid);
void sr_unimplemented(uint32_t addr, const char *reason);
""" + _TAIL_PROTOCOL_HEADER + """#endif
"""

_FORMATTER_DST = 0x0001D000
_FORMATTER_TEXT = 0x0001E000
_FORMATTER_STACK = 0x0001F000
_FORMATTER_HELPER_WORD = _FORMATTER_DST + 0x100


def _formatter_outcome(case: str, text: str, helper_word: int = 0) -> str:
    return (f"{case}: out=[{text}] ret={len(text)} sp=0x0001f000 ra=0x12345678 "
            f"s0=0x5a5a5a5a helper=0x{helper_word:08x} terminator=00 guard=7e")


_FORMATTER_OUTCOMES = {
    "original": _formatter_outcome("original", "Aserve|q|L|set|match"),
    "fallthrough": _formatter_outcome("fallthrough", "+L|E"),
    "nested_call": _formatter_outcome("nested_call", "R|s", 0x51),
    "stack_varargs": _formatter_outcome("stack_varargs", "abcdef|stack|Z"),
    "aligned_pair": _formatter_outcome("aligned_pair", "abcdefg|LH|z"),
}
_FORMATTER_MUTANT_OUTCOMES = {
    "fallthrough": _formatter_outcome("fallthrough", "+|L"),
    "nested_call": _formatter_outcome("nested_call", "X|s"),
    "stack_varargs": _formatter_outcome("stack_varargs", "abcdef|decoy|Z"),
    "aligned_pair": _formatter_outcome("aligned_pair", "abcdefg|pL|H"),
}


def _executing_harness_support(funcs_header: str) -> str:
    """The C every executing fixture's harness starts with: 128 KiB of guest memory behind
    the stand-in recomp.h's accessors, the TAIL protocol, and a dispatch() that runs what the
    generated registration recorded. `funcs_header` is the generated `<name>_funcs.h`."""
    return f'#include "{funcs_header}"\n' + _EXECUTING_HARNESS_SUPPORT


_EXECUTING_HARNESS_SUPPORT = """\
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
""" + _TAIL_PROTOCOL_IMPL + """
static uint8_t mem[0x20000];
static uint8_t *at(uint32_t addr, uint32_t size) {
    if (addr > sizeof mem - size) abort();
    return mem + addr;
}
uint32_t test_mem_r8(uint32_t addr) { return *at(addr, 1u); }
void test_mem_w8(uint32_t addr, uint32_t value) { *at(addr, 1u) = (uint8_t)value; }
uint32_t test_mem_r32(uint32_t addr) {
    const uint8_t *p = at(addr, 4u);
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
void test_mem_w32(uint32_t addr, uint32_t value) {
    uint8_t *p = at(addr, 4u);
    p[0] = (uint8_t)value; p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16); p[3] = (uint8_t)(value >> 24);
}
/* dispatch() runs what the generated registration recorded, as the runtime's does. */
static struct { uint32_t addr; void (*fn)(CpuState *); } registered[32];
static unsigned registered_count;
void sr_register(uint32_t addr, void (*fn)(CpuState *)) {
    if (registered_count == 32u) abort();
    registered[registered_count].addr = addr;
    registered[registered_count++].fn = fn;
}
void sr_exec_span_reset(void) {}
int sr_exec_span_register(uint32_t start, uint32_t end) { (void)start; (void)end; return 1; }
void sr_raw_syscall(CpuState *s, uint32_t code, uint32_t pc) { (void)s; (void)code; (void)pc; }
void sr_hle_call(CpuState *s, uint32_t nid) { (void)s; (void)nid; }
void sr_syscall(CpuState *s, uint32_t nid) { (void)s; (void)nid; }
void sr_unimplemented(uint32_t addr, const char *reason) { (void)addr; (void)reason; abort(); }
void dispatch(CpuState *s, uint32_t target) {
    for (unsigned i = 0; i < registered_count; i++) {
        if (registered[i].addr == target) { registered[i].fn(s); sr_tail_drain(s); return; }
    }
    abort();
}
void dispatch_call(CpuState *s, uint32_t target, uint32_t resume_pc) {
    (void)resume_pc;
    dispatch(s, target);
}
int dispatch_call_checked(CpuState *s, uint32_t target, uint32_t resume_pc) {
    dispatch_call(s, target, resume_pc);
    return 0;
}
"""


def _formatter_harness(at: dict[str, int]) -> str:
    table = "\n".join(
        f"    test_mem_w32(0x{at['table'] + 4 * index:08x}u, 0x{at[label]:08x}u);"
        for index, label in enumerate(FORMATTER_CASES))
    return f"""\
{_executing_harness_support("formatter_funcs.h")}
static uint32_t put(uint32_t addr, const char *text) {{
    memcpy(at(addr, (uint32_t)strlen(text) + 1u), text, strlen(text) + 1u);
    return addr;
}}

static void run_case(const char *name, const char *format,
                     const uint32_t args[6], const uint32_t stack[5]) {{
    CpuState cpu = {{0}};
    memset(at(0x{_FORMATTER_DST:08x}u, 64u), '~', 64u);
    test_mem_w8(0x{_FORMATTER_DST+64:08x}u, 0u);
    test_mem_w32(0x{_FORMATTER_HELPER_WORD:08x}u, 0u);
    cpu.r[4] = 0x{_FORMATTER_DST:08x}u;
    cpu.r[5] = put(0x{_FORMATTER_TEXT:08x}u, format);
    for (unsigned i = 0; i < 6u; ++i) cpu.r[6u+i] = args[i];
    for (unsigned i = 0; i < 5u; ++i)
        test_mem_w32(0x{_FORMATTER_STACK:08x}u + 4u*i, stack[i]);
    cpu.r[16] = 0x5a5a5a5au;
    cpu.r[29] = 0x{_FORMATTER_STACK:08x}u;
    cpu.r[31] = 0x12345678u;
    f_{FORMATTER:08x}(&cpu); sr_tail_drain(&cpu);
    if (cpu.r[2] >= 63u) abort();
    printf("%s: out=[%s] ret=%u sp=0x%08x ra=0x%08x s0=0x%08x "
           "helper=0x%08x terminator=%02x guard=%02x\\n", name,
           (const char *)at(0x{_FORMATTER_DST:08x}u, 64u), cpu.r[2], cpu.r[29], cpu.r[31],
           cpu.r[16], test_mem_r32(0x{_FORMATTER_HELPER_WORD:08x}u),
           test_mem_r8(0x{_FORMATTER_DST:08x}u + cpu.r[2]),
           test_mem_r8(0x{_FORMATTER_DST:08x}u + cpu.r[2] + 1u));
}}

int main(void) {{
    sr_register_all();
{table}
    const uint32_t no_stack[5] = {{0}};
    const uint32_t original[6] = {{
        put(0x{_FORMATTER_TEXT + 0x40:08x}u, "serve"), 0x171u, 0x2bu, 0xdeadbeefu,
        put(0x{_FORMATTER_TEXT + 0x80:08x}u, "set"),
        put(0x{_FORMATTER_TEXT + 0xc0:08x}u, "match"),
    }};
    const uint32_t fallthrough[6] = {{0xBu, 4u}};
    const uint32_t nested_call[6] = {{0x51u, 's'}};
    const uint32_t letters[6] = {{'a', 'b', 'c', 'd', 'e', 'f'}};
    const uint32_t stack_varargs[5] = {{
        put(0x{_FORMATTER_TEXT + 0x100:08x}u, "stack"),
        put(0x{_FORMATTER_TEXT + 0x140:08x}u, "decoy"), 'Z',
    }};
    /* After g, the cursor points at padding. The pair starts at the next 8-byte boundary. */
    const uint32_t aligned_pair[5] = {{'g', 'p', 'L', 'H', 'z'}};
    run_case("original", "A1|0|2|31|1", original, no_stack);
    run_case("fallthrough", "4|2", fallthrough, no_stack);
    run_case("nested_call", "5|0", nested_call, no_stack);
    run_case("stack_varargs", "000000|7|30", letters, stack_varargs);
    run_case("aligned_pair", "0000000|6|0", letters, aligned_pair);
    return 0;
}}
"""


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: gcc is required for the generated-C execution regression")
class FormatterAtRetiredSprintfBridgeTests(unittest.TestCase):
    """The function at 0x000143b0 runs its own instructions under every profile (#363).

    --profile=hst used to emit a native sprintf there in place of the title's own, recorded
    as hiding a formatter that corrupted %s arguments. This fixture is a formatter of the
    same shape at that address: the entry spills the PSP EABI variable arguments (a2, a3,
    t0..t3) to its frame, and the core picks each conversion through a jump table inside
    its loop while its own frame is live, so every conversion is a computed transfer that
    owes the core's frame, and the entry then reads its own frame again. It fails while the
    profile emits anything but the guest's words there, and if the text, its terminator, the
    return value, $ra or a callee-saved register come back wrong. Separate rows cover
    lexical fall-through, a nested call, caller-stack arguments after the register spills,
    and an aligned pair after a padding word. The generated entry
    rebalances $sp itself on every exit, so a lost frame shows in the terminator and $ra,
    not in $sp. The drain is this harness's stand-in, so the fixture checks the generated
    code, not the runtime's own drain (src/rt/guest_interp.c)."""

    def _run(self, profile: str, work: Path, mutant: str | None = None) -> tuple[str, list[str]]:
        assert CC is not None
        words, at = _formatter_fixture(mutant)
        elf = work / "formatter.elf"
        generated = work / "formatter.c"
        elf.write_bytes(_synthetic_elf(
            words, FORMATTER, pointers=tuple(at[label] for label in FORMATTER_CASES)))
        result = subprocess.run(
            [sys.executable, str(CODEGEN), str(elf), str(generated), f"--profile={profile}"],
            cwd=ROOT, capture_output=True, text=True,
        )
        self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
        chunks = sorted(work.glob("formatter_*.c"))
        text = "\n".join(path.read_text(encoding="ascii") for path in chunks)
        start = text.index(f"void f_{FORMATTER:08x}(CpuState *s)")
        body = text[start:text.index("\nvoid ", start + 1)]
        self.assertNotIn("custom stub", body,
                         f"profile={profile} emits a hand-written body at 0x{FORMATTER:08x}")
        self.assertIn(f"sr_begin(s, 0x{FORMATTER:08x}u, 0x{words[FORMATTER]:08x}u)", body,
                      f"profile={profile} does not translate the guest's first word")
        self.assertIn(f"f_{FORMATTER_CORE:08x}(s)", body, "the entry does not call its core")
        (work / "recomp.h").write_text(_FORMATTER_RECOMP_H, encoding="ascii")
        (work / "harness.c").write_text(_formatter_harness(at), encoding="ascii")
        exe = work / "formatter.exe"
        compiled = subprocess.run(
            [CC, "-std=c11", "-O0", "-I", str(work), str(work / "harness.c"),
             str(generated), *(str(path) for path in chunks), "-lm", "-o", str(exe)],
            capture_output=True, text=True,
        )
        self.assertEqual(compiled.returncode, 0, compiled.stderr + compiled.stdout)
        ran = subprocess.run([str(exe)], capture_output=True, text=True)
        self.assertEqual(ran.returncode, 0, ran.stderr + ran.stdout)
        return body, ran.stdout.splitlines()

    def test_the_guest_formatter_runs_and_formats_under_both_profiles(self):
        bodies = {}
        for profile in ("hst", "none"):
            with self.subTest(profile=profile), \
                    scratch_dir.TemporaryDirectory(prefix="formatter_") as tmp:
                bodies[profile], outcome = self._run(profile, Path(tmp))
                self.assertEqual(outcome, list(_FORMATTER_OUTCOMES.values()))
        self.assertEqual(bodies.get("hst"), bodies.get("none"),
                         "the formatter's entry diverged between profiles")

    def test_each_compiled_guest_fault_changes_only_its_regression_witness(self):
        for profile in ("hst", "none"):
            for mutant, expected in _FORMATTER_MUTANT_OUTCOMES.items():
                with self.subTest(profile=profile, mutant=mutant), \
                        scratch_dir.TemporaryDirectory(prefix="formatter_mutant_") as tmp:
                    _, outcome = self._run(profile, Path(tmp), mutant)
                    # A real semantic mismatch is required from a successful executable.
                    self.assertNotEqual(expected, _FORMATTER_OUTCOMES[mutant])
                    self.assertEqual(outcome, [
                        expected if case == mutant else result
                        for case, result in _FORMATTER_OUTCOMES.items()
                    ])

if __name__ == "__main__":
    unittest.main()
